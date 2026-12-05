"""T23：审核复检写入在原 Leader 提交后进程死亡，复检请求在新 Leader 幂等重放。

取证边界（只读，不改生产）：
- 三节点真实 Raft 现场，账号在开跑前按 admin + 项目写入，再复制初始现场；
- 用 `seed_awaiting_review(..., v_events=[], b_curves=True)` 造出旧审核依据，
  并通过公开 review lease/action 写下旧 ACCEPT（空事件依据）；
- 第一次 recheck 只经过本地一次性转发器：转发器把原始请求交给原 Leader，完整读走
  上游 200 响应正文后，**不向客户端写任何字节**；客户端只跑一次且禁用重试；
- SIGKILL 原 Leader，等幸存节点选出不同 Leader。按当前 cv>=5 全票门控，缺一个
  voter 时同 key 再次提交必须得到 503 `cluster_version_too_old`，且状态/历史/任务
  不变；这不是重放成功；
- 同根重启原 Leader，断言新 PID、三节点全部 ready、读取收敛，并正向等到 3/3
  Membership 命令版本能力上报；此后才向**实际当前 Leader** 重放同一份原始请求字节
  （同 Idempotency-Key、同用户会话），断言返回首次 200 原文且无新任务/动作/代次。
- 不在丢失 quorum 成员的窗口里声称重放成功；不重试写请求。

运行需要真实三节点二进制与节点 RPC；`SP_REQUIRE_SERVER_BIN=1` 时缺失或未链接
gRPC 必须硬失败，不能 skip。证据 JSON 写入 pytest 临时目录，不含 headers/auth/key。
"""

from __future__ import annotations

import hashlib
import http.client
import json
import os
import re
import shutil
import signal
import socket
import subprocess
import threading
import time
import types
import uuid
from pathlib import Path

import pytest

import cluster_membership_smoke as smoke
import qc_multimodal_flow as multimodal
import sp_server

k_password = "t23-recheck-pw-01"
k_admin = "t23-recheck-admin"
k_empty_basis = "已逐帧查看完整 episode，确认没有任何可标注事件"
k_recheck_reason = "T23 failover idempotency"


# ---------------------------------------------------------------------------
# 环境门：二进制的节点 RPC 能力必须和实际运行一致
# ---------------------------------------------------------------------------


def _server_bin_with_required_rpc() -> Path:
    path_bin = sp_server.server_bin_or_skip()
    try:
        res = subprocess.run(["ldd", str(path_bin)], capture_output=True, text=True,
                             timeout=30)
    except (OSError, subprocess.SubprocessError):
        if os.environ.get("SP_REQUIRE_SERVER_BIN") == "1":
            raise AssertionError(f"SP_REQUIRE_SERVER_BIN=1 但无法检查节点 RPC：{path_bin}")
        return path_bin
    if res.returncode == 0 and "libgrpc" not in res.stdout:
        str_message = f"{path_bin} 未链接 libgrpc，不能运行三节点 RPC 用例"
        if os.environ.get("SP_REQUIRE_SERVER_BIN") == "1":
            raise AssertionError(str_message)
        pytest.skip(str_message)
    return path_bin


# ---------------------------------------------------------------------------
# 小型 HTTP/1.1 读写器：原文请求必须逐字节可重放
# ---------------------------------------------------------------------------


def _header_map(by_head: bytes) -> dict[str, str]:
    v_lines = by_head.split(b"\r\n")
    map_out: dict[str, str] = {}
    for by_line in v_lines[1:]:
        if not by_line:
            continue
        str_key, _, str_value = by_line.partition(b":")
        map_out[str_key.strip().lower().decode("latin1")] = \
            str_value.strip().decode("latin1")
    return map_out


def _read_http_response(sock: socket.socket) -> tuple[int, bytes]:
    """用 stdlib HTTPResponse 完整读走上游正文；调用方持有并关闭 socket。"""
    response = http.client.HTTPResponse(sock, method="POST")
    response.begin()
    try:
        by_body = response.read()
    finally:
        response.close()
    return int(response.status), by_body


def _read_http_request(sock: socket.socket) -> bytes:
    """原样保存客户端请求字节（请求头/正文都不重排），供逐字节重放。"""
    # 同一个缓冲流同时读取头和正文，保留与最后一个头字段一起到达的正文。
    with sock.makefile("rb") as stream:
        by_head = bytearray()
        while True:
            by_line = stream.readline(65537 - len(by_head))
            by_head.extend(by_line)
            if len(by_head) > 65536 or not by_line.endswith(b"\r\n"):
                raise ValueError("本地转发请求头不完整或过长")
            if by_line == b"\r\n":
                break
        n_length = int(_header_map(bytes(by_head))["content-length"])
        if not 0 <= n_length <= 1024 * 1024:
            raise ValueError("本地转发请求正文长度不合法")
        by_body = stream.read(n_length)
        if len(by_body) != n_length:
            raise EOFError("本地转发请求正文不完整")
        return bytes(by_head) + by_body


def _build_raw_request(str_path: str, str_host: str, str_authorization: str,
                       str_idempotency_key: str, js_body: dict) -> bytes:
    by_body = json.dumps(js_body, ensure_ascii=False, separators=(",", ":")).encode()
    v_lines = [
        f"POST {str_path} HTTP/1.1",
        f"Host: {str_host}",
        f"Authorization: {str_authorization}",
        f"Idempotency-Key: {str_idempotency_key}",
        "Content-Type: application/json",
        f"Content-Length: {len(by_body)}",
        "Connection: close",
    ]
    return ("\r\n".join(v_lines) + "\r\n\r\n").encode() + by_body


class _OneShotForwarder:
    """只接受一次、只转发一个精确路由；上游 200 正文读完后绝不给客户端回字节。"""

    def __init__(self, str_upstream_host: str, n_upstream_port: int, str_expected_path: str):
        self.m_str_upstream_host = str_upstream_host
        self.m_n_upstream_port = n_upstream_port
        self.m_str_expected_path = str_expected_path
        self.m_sock = socket.socket()
        self.m_sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.m_sock.bind(("127.0.0.1", 0))
        self.m_sock.listen(1)
        self.m_sock.settimeout(30)
        self.m_n_port = int(self.m_sock.getsockname()[1])
        self.m_thread = threading.Thread(target=self._serve, daemon=True)
        self.request: bytes | None = None
        self.oracle_status: int | None = None
        self.oracle_body: bytes | None = None
        self.error: BaseException | None = None
        self.n_requests = 0

    def start(self) -> None:
        self.m_thread.start()

    def wait(self, n_timeout: float = 30.0) -> None:
        self.m_thread.join(n_timeout)
        if self.m_thread.is_alive():
            raise AssertionError("一次性转发器未在期限内结束")

    def close(self) -> None:
        try:
            self.m_sock.close()
        except OSError:
            pass

    def _serve(self) -> None:
        conn = None
        try:
            conn, _ = self.m_sock.accept()
            conn.settimeout(30)
            by_request = _read_http_request(conn)
            self.request = by_request
            self.n_requests += 1
            by_first = by_request.split(b"\r\n", 1)[0]
            v_parts = by_first.split(b" ")
            if len(v_parts) < 2 or v_parts[0] != b"POST" \
                    or v_parts[1].decode("latin1") != self.m_str_expected_path:
                raise AssertionError("转发器收到非精确目标路由："
                                     f"{by_first.decode('latin1')}")
            upstream = socket.create_connection(
                (self.m_str_upstream_host, self.m_n_upstream_port), timeout=30)
            try:
                upstream.sendall(by_request)
                self.oracle_status, self.oracle_body = _read_http_response(upstream)
            finally:
                upstream.close()
            # 刻意不向 conn 写任何字节。
        except BaseException as exc:  # noqa: BLE001 - 取证后由用例统一断言
            self.error = exc
        finally:
            if conn is not None:
                try:
                    conn.close()
                except OSError:
                    pass
            try:
                self.m_sock.close()
            except OSError:
                pass


def _send_expect_no_response(n_port: int, by_request: bytes) -> None:
    """客户端只发一次；读到 EOF/重置且没有响应字节才通过。"""
    sock = socket.create_connection(("127.0.0.1", n_port), timeout=15)
    sock.settimeout(30)
    try:
        sock.sendall(by_request)
        by_seen = b""
        try:
            while True:
                by_chunk = sock.recv(4096)
                if not by_chunk:
                    break
                by_seen += by_chunk
                if by_seen:
                    break
        except (ConnectionResetError, BrokenPipeError):
            pass
        assert by_seen == b"", f"转发器返回了响应字节：{by_seen[:80]!r}"
    finally:
        sock.close()


def _post_raw_direct(n_port: int, by_request: bytes, n_timeout: float = 60.0):
    sock = socket.create_connection(("127.0.0.1", n_port), timeout=n_timeout)
    sock.settimeout(n_timeout)
    try:
        sock.sendall(by_request)
        return _read_http_response(sock)
    finally:
        sock.close()


# ---------------------------------------------------------------------------
# 业务读取（全部经公开 API；只在确有必要时重试读取）
# ---------------------------------------------------------------------------


def _get_json(cluster, str_node: str, str_path: str, headers: dict,
              n_expected: int = 200) -> dict:
    n_status, js_body = cluster.request(str_node, "GET", str_path, None, headers,
                                        timeout=30)
    assert n_status == n_expected, (str_path, n_status, js_body)
    return js_body


def _get_bytes(cluster, str_node: str, str_blob: str, headers: dict) -> bytes:
    n_status, by_body = cluster.request(str_node, "GET", f"/v1/blobs/{str_blob}",
                                        None, headers, timeout=60, b_binary=True)
    assert n_status == 200, (str_blob, n_status)
    return by_body


def _wait_get_json(cluster, str_node: str, str_path: str, headers: dict,
                   fn_ok, n_timeout: float = 30.0, str_what: str = "读取") -> dict:
    tp_end = time.monotonic() + n_timeout
    js_last = {}
    while time.monotonic() < tp_end:
        n_status, js_last = cluster.request(str_node, "GET", str_path, None, headers,
                                            timeout=10)
        if n_status == 200 and fn_ok(js_last):
            return js_last
        time.sleep(0.2)
    raise AssertionError(f"{str_what} 未在 {n_timeout}s 内满足：{json.dumps(js_last, ensure_ascii=False)[:800]}")


def _entry(info: dict, str_path: str) -> dict:
    for js_entry in (info.get("manifest") or {}).get("entries", []):
        if js_entry.get("path") == str_path:
            return js_entry
    raise AssertionError(f"版本缺少 {str_path}")


def _read_qc_identity(cluster, str_node: str, headers: dict, js_qc_ref: dict) -> dict:
    str_pkg = js_qc_ref["package_id"]
    n_ver = int(js_qc_ref["version"])
    js_info = _get_json(cluster, str_node,
                        f"/v1/packages/{str_pkg}/versions/{n_ver}", headers)
    entry_report = _entry(js_info, "qc/episodes/000000.json")
    by_report = _get_bytes(cluster, str_node, entry_report["blob_id"], headers)
    assert hashlib.sha256(by_report).hexdigest() == js_qc_ref["report_sha256"], js_qc_ref
    js_report = json.loads(by_report)
    js_curves_ref = js_report.get("curves_ref") or {}
    entry_curves = _entry(js_info, js_curves_ref.get("path", ""))
    by_curves = _get_bytes(cluster, str_node, entry_curves["blob_id"], headers)
    assert hashlib.sha256(by_curves).hexdigest() == js_curves_ref.get("sha256")
    assert len(by_curves) == int(js_curves_ref.get("size"))
    js_curves = json.loads(by_curves)
    entry_index = _entry(js_info, "qc/index.json")
    by_index = _get_bytes(cluster, str_node, entry_index["blob_id"], headers)
    js_inputs = js_report.get("inputs") or {}
    str_annotation_digest = str(
        ((js_inputs.get("annotation") or {}).get("digest")) or "")
    assert str_annotation_digest, js_inputs
    str_frozen_annotation = str(js_qc_ref.get("annotation_digest") or "")
    if str_frozen_annotation:
        assert str_annotation_digest == str_frozen_annotation, (
            "schema2 report inputs.annotation.digest 必须等于流转冻结的标注摘要",
            str_annotation_digest, str_frozen_annotation)
    return {
        "qc_package": str_pkg,
        "qc_version": n_ver,
        "report_sha256": hashlib.sha256(by_report).hexdigest(),
        "report_bytes": len(by_report),
        "curves_ref": js_curves_ref,
        "curves_sha256": hashlib.sha256(by_curves).hexdigest(),
        "curves_bytes": len(by_curves),
        "curves_t_us": len(js_curves.get("t_us") or []),
        "curves_gaps": js_curves.get("gaps_us"),
        "index_sha256": hashlib.sha256(by_index).hexdigest(),
        "index_bytes": len(by_index),
        "annotation_digest": str_annotation_digest,
        "annotation_version": int(
            ((js_inputs.get("annotation") or {}).get("version")) or 0),
    }


def _wait_metric(cluster, str_node: str, str_metric: str,
                 n_timeout: float = 20.0) -> float:
    tp_end = time.monotonic() + n_timeout
    while time.monotonic() < tp_end:
        js_metrics = cluster.metrics(str_node)
        if str_metric in js_metrics:
            return float(js_metrics[str_metric])
        time.sleep(0.2)
    raise AssertionError(f"{str_node} 缺少指标 {str_metric}")


def _assert_metric_stable(cluster, str_node: str, str_metric: str,
                          n_expected: float, n_observe: float = 2.0) -> list[float]:
    """在有界观察窗内反复只读采样，任何增加立即失败；不做固定无目的 sleep。"""
    tp_end = time.monotonic() + n_observe
    v_samples: list[float] = []
    while time.monotonic() < tp_end:
        n_value = _wait_metric(cluster, str_node, str_metric)
        v_samples.append(n_value)
        assert n_value == n_expected, (
            f"{str_node} {str_metric} 在只读观察窗内变化",
            n_expected, n_value, v_samples)
        time.sleep(0.1)
    return v_samples


def _wait_command_version_all(cluster, v_nodes, n_min_version: int,
                              n_timeout: float = 60.0) -> dict:
    """等**全部**投票成员通过 Membership 上报至少 n_min_version。

    当前产品文档/实现规定 cv>=5 的提交门控要求全部 voter 已上报不小于命令版本的
    能力；因此恢复后必须正向等到 3/3 上报，不能把缺一票当成可写。
    """
    tp_end = time.monotonic() + n_timeout
    map_last: dict[str, int] = {}
    while time.monotonic() < tp_end:
        map_last = {}
        for str_node in v_nodes:
            js_membership = cluster.probe_membership(str_node)
            if js_membership is not None:
                map_last[str_node] = int(js_membership.get("command_version") or 0)
        if len(map_last) == len(v_nodes) and all(
                n_value >= n_min_version for n_value in map_last.values()):
            return map_last
        time.sleep(0.25)
    raise AssertionError(
        f"全部成员命令版本未达 >= {n_min_version}：{map_last}")


def _sanitize(str_text: str) -> str:
    str_out = re.sub(r"Bearer\s+[^\s\"',}]+", "Bearer [redacted]", str(str_text))
    str_out = re.sub(r"(?i)(idempotency-key\s*:\s*)\S+", r"\1[redacted]", str_out)
    return str_out.replace(k_password, "[redacted]")[:800]


# ---------------------------------------------------------------------------
# 用例
# ---------------------------------------------------------------------------


def test_recheck_committed_before_leader_kill_replays_once(tmp_path):
    path_bin = _server_bin_with_required_rpc()
    cluster = smoke.Cluster(tmp_path / "cluster", path_bin)
    evidence = {
        "test": "t23-quality-recheck-failover",
        "complete": False,
        "phase": "bootstrap",
        "phases": {},
        "limits": {
            "scope": ("one committed recheck; expected 503 while one voter is dead; "
                      "one exact replay after same-root restart and 3/3 readiness"),
            "headers_or_keys_recorded": False,
            "retry_loop": False,
            "human_qc_truth": "not evaluated",
        },
    }
    str_current_phase = "bootstrap"

    def record(str_phase: str, **js_fields) -> None:
        nonlocal str_current_phase
        str_current_phase = str_phase
        evidence["phase"] = str_phase
        evidence["phases"][str_phase] = js_fields

    try:
        # 初始现场：项目/令牌由 Cluster 建；账号在同一 seed 根上建好后复制到各节点，
        # 保证三节点开局是同一份已提交账号/项目状态。之后不再做任何快照/复制。
        cluster.bootstrap_all()
        path_seed = cluster.m_map_root[smoke.k_nodes[0]]
        sp_server.bootstrap_user(k_admin, k_password, [(smoke.k_project, True)],
                                 path_seed, b_admin=True)
        for str_node in smoke.k_nodes[1:]:
            shutil.copytree(path_seed, cluster.m_map_root[str_node], dirs_exist_ok=True)
        cluster.start_all()
        assert cluster.wait_ready(smoke.k_nodes), "三节点未全部 ready"
        str_leader = cluster.wait_leader(smoke.k_nodes)
        assert str_leader is not None, "未选出统一 Leader"
        record("cluster_ready", leader=str_leader,
               processes={n: p.pid for n, p in cluster.m_map_proc.items()})

        path_root = cluster.m_map_root[str_leader]
        server = types.SimpleNamespace(
            endpoint=cluster.http_url(str_leader, ""), root=path_root,
            project=smoke.k_project)
        headers = multimodal.login(server, k_admin, k_password)
        headers["X-Project-ID"] = smoke.k_project

        # 1) 真实流转夹具：空事件 + 曲线，保留旧 report/curves 的真实 identity。
        fixture = multimodal.seed_awaiting_review(server, headers, v_events=[],
                                                  b_curves=True)
        str_pkg = fixture["package_id"]
        js_flow = multimodal.flow(server, headers, str_pkg)
        assert js_flow["state"] == "AWAITING_REVIEW", js_flow
        old_qc_ref = js_flow["qc_ref"]
        old_qc = _read_qc_identity(cluster, str_leader, headers, old_qc_ref)
        old_config_id = js_flow["quality_config_id"]
        old_config = _get_json(
            cluster, str_leader,
            f"/v1/admin/quality/project-configs/{old_config_id}", headers)
        record("seeded", package_id=str_pkg, state=js_flow["state"],
               generation=js_flow["generation"], revision=js_flow["revision"],
               task_id=js_flow["task_id"], qc=old_qc,
               config_id=old_config_id, config_digest=old_config.get("config_digest"))

        # 2) 公开 review lease/action ACCEPT（空事件依据）。
        n_status, js_claim = cluster.request(
            str_leader, "POST",
            f"/v1/packages/{str_pkg}/annotation/episodes/0/claim",
            {"purpose": "review"}, headers)
        assert n_status == 201, (n_status, js_claim)
        js_flow = multimodal.flow(server, headers, str_pkg)
        js_review_request = {
            "lease_token": js_claim["lease_token"],
            "decision": "ACCEPT",
            "reason": "T23 old review",
            "expected_revision": js_flow["revision"],
            "round": js_flow["round"],
            "generation": js_flow["generation"],
            "qc_ref": js_flow["qc_ref"],
            "empty_event_basis": k_empty_basis,
            "event_confirmations": [],
        }
        n_status, js_review_resp = cluster.request(
            str_leader, "POST",
            f"/v1/quality/packages/{str_pkg}/episodes/0/actions/review",
            js_review_request,
            {**headers, "Idempotency-Key": f"t23-review-{uuid.uuid4().hex}"})
        assert n_status == 200, (n_status, js_review_resp)
        js_flow = multimodal.flow(server, headers, str_pkg)
        assert js_flow["state"] == "APPROVED", js_flow
        old_review = js_flow["review"]
        assert old_review["decision"] == "ACCEPT"
        assert old_review["empty_event_basis"] == k_empty_basis
        old_reviews = _get_json(
            cluster, str_leader,
            f"/v1/packages/{str_pkg}/annotation/episodes/0/reviews", headers)
        assert any(js_item.get("review_id") == old_review["review_id"]
                   for js_item in old_reviews.get("items") or []), old_reviews
        record("old_review_accepted", review_id=old_review["review_id"],
               review_seq=old_review.get("review_seq"), state=js_flow["state"],
               generation=js_flow["generation"], revision=js_flow["revision"])

        # 3) 独立推导 recheck 的代次与任务 ID；首次请求前必须是 404。
        str_submission = js_flow["submission_id"]
        n_new_generation = int(js_flow["generation"]) + 1
        str_expected_task = hashlib.sha256(
            f"{str_submission}/qc/{n_new_generation}/1".encode()).hexdigest()[:32]
        str_next_generation_task = hashlib.sha256(
            f"{str_submission}/qc/{n_new_generation + 1}/1".encode()).hexdigest()[:32]
        n_status, _ = cluster.request(
            str_leader, "GET", f"/v1/conversions/{str_expected_task}", None, headers)
        assert n_status == 404, f"recheck 任务应尚未存在：{n_status}"
        n_status, _ = cluster.request(
            str_leader, "GET", f"/v1/conversions/{str_next_generation_task}", None, headers)
        assert n_status == 404
        old_round = int(js_flow["round"])
        old_revision = int(js_flow["revision"])

        # 4) 一次性转发器：首个 recheck 的真实提交发生，但客户端收不到响应。
        str_recheck_path = (f"/v1/quality/packages/{str_pkg}"
                            f"/episodes/0/actions/recheck")
        js_recheck_body = {
            "expected_revision": old_revision,
            "round": old_round,
            "qc_ref": old_qc_ref,
            "reason": k_recheck_reason,
        }
        str_idem_key = f"t23-recheck-{uuid.uuid4().hex}"
        by_replay = _build_raw_request(
            str_recheck_path, f"127.0.0.1:{cluster.m_map_http[str_leader]}",
            headers["Authorization"], str_idem_key, js_recheck_body)
        forwarder = _OneShotForwarder("127.0.0.1", cluster.m_map_http[str_leader],
                                      str_recheck_path)
        forwarder.start()
        try:
            _send_expect_no_response(forwarder.m_n_port, by_replay)
            forwarder.wait()
        finally:
            forwarder.close()
        assert forwarder.error is None, _sanitize(str(forwarder.error))
        assert forwarder.n_requests == 1, forwarder.n_requests
        assert forwarder.request == by_replay, "转发器收到的不是同一份原始请求"
        assert forwarder.oracle_status == 200, forwarder.oracle_status
        assert forwarder.oracle_body is not None
        js_oracle = json.loads(forwarder.oracle_body)
        assert js_oracle.get("task_id") == str_expected_task, js_oracle
        assert js_oracle.get("generation") == n_new_generation, js_oracle
        assert js_oracle.get("revision") == old_revision + 1, js_oracle
        record("first_request_dropped",
               request_sha256=hashlib.sha256(by_replay).hexdigest(),
               request_bytes=len(by_replay),
               idempotency_key_sha256=hashlib.sha256(str_idem_key.encode()).hexdigest(),
               oracle_status=forwarder.oracle_status,
               oracle_body_sha256=hashlib.sha256(forwarder.oracle_body).hexdigest(),
               oracle_body_bytes=len(forwarder.oracle_body),
               oracle_task_id=js_oracle.get("task_id"),
               oracle_generation=js_oracle.get("generation"),
               oracle_revision=js_oracle.get("revision"),
               oracle_round=js_oracle.get("round"),
               client_response_bytes=0)

        # 5) 首次响应仍是 ground truth：从原 Leader 读取已提交的 flow/task 水印。
        js_flow_committed = _wait_get_json(
            cluster, str_leader, f"/v1/quality/packages/{str_pkg}/episodes/0",
            headers, lambda js: js.get("task_id") == str_expected_task,
            n_timeout=30, str_what="原 Leader 提交后的 flow")
        assert js_flow_committed["state"] == "QC_QUEUED", js_flow_committed
        assert int(js_flow_committed["generation"]) == n_new_generation
        assert int(js_flow_committed["revision"]) == old_revision + 1
        assert int(js_flow_committed["attempt"]) == 1
        assert int(js_flow_committed["round"]) == old_round
        assert js_flow_committed["previous_review"]["review_id"] == old_review["review_id"]
        js_task_committed = _get_json(
            cluster, str_leader, f"/v1/conversions/{str_expected_task}", headers)
        assert js_task_committed["state"] == "QUEUED", js_task_committed
        js_old_task_committed = _get_json(
            cluster, str_leader, f"/v1/conversions/{fixture['task_id']}", headers)
        assert js_old_task_committed["state"] == "SUCCEEDED", js_old_task_committed
        js_history_committed = _get_json(
            cluster, str_leader, f"/v1/quality/packages/{str_pkg}/episodes/0/history",
            headers)
        record("committed_prekill",
               leader=str_leader, generation=n_new_generation,
               revision=old_revision + 1, attempt=1, round=old_round,
               task_id=str_expected_task, task_state=js_task_committed["state"],
               history_items=len(js_history_committed.get("items") or []),
               history_actions=len(js_history_committed.get("actions") or []))

        # 6) 只 SIGKILL 原 Leader PID。杀之前立即实证“当前 Leader 仍是该 victim”，
        #    避免把瞬时换主后的新 Leader/Follower 误杀。
        str_leader_before_kill = cluster.wait_leader(smoke.k_nodes, n_timeout=30)
        assert str_leader_before_kill == str_leader, (
            "SIGKILL 前 Leader 已变化，不能杀非 victim", str_leader_before_kill, str_leader)
        n_leader_pid = cluster.m_map_proc[str_leader].pid
        os.kill(n_leader_pid, signal.SIGKILL)
        record("victim_confirmed_before_kill", leader=str_leader,
               pid=n_leader_pid, confirmed=True)
        cluster.stop(str_leader)
        v_survivors = [n for n in smoke.k_nodes if n != str_leader]
        str_new_leader = cluster.wait_leader(v_survivors, n_timeout=90)
        assert str_new_leader is not None and str_new_leader != str_leader
        js_flow_after_failover = _wait_get_json(
            cluster, str_new_leader, f"/v1/quality/packages/{str_pkg}/episodes/0",
            headers,
            lambda js: js.get("task_id") == str_expected_task
            and int(js.get("generation") or 0) == n_new_generation,
            n_timeout=60, str_what="新 Leader 应用后的 flow")
        assert js_flow_after_failover == js_flow_committed, \
            (js_flow_after_failover, js_flow_committed)
        js_task_after_failover = _get_json(
            cluster, str_new_leader, f"/v1/conversions/{str_expected_task}", headers)
        assert js_task_after_failover == js_task_committed
        js_history_before_replay = _get_json(
            cluster, str_new_leader,
            f"/v1/quality/packages/{str_pkg}/episodes/0/history", headers)
        assert js_history_before_replay == js_history_committed
        js_reviews_after_failover = _get_json(
            cluster, str_new_leader,
            f"/v1/packages/{str_pkg}/annotation/episodes/0/reviews", headers)
        assert any(js_item.get("review_id") == old_review["review_id"]
                   for js_item in js_reviews_after_failover.get("items") or [])
        js_config_after_failover = _get_json(
            cluster, str_new_leader,
            f"/v1/admin/quality/project-configs/{old_config_id}", headers)
        assert js_config_after_failover == old_config
        old_qc_after_failover = _read_qc_identity(cluster, str_new_leader, headers,
                                                  old_qc_ref)
        assert old_qc_after_failover == old_qc
        n_status, _ = cluster.request(
            str_new_leader, "GET", f"/v1/conversions/{str_expected_task}", None, headers)
        assert n_status == 200
        record("new_leader_ready", old_leader=str_leader, new_leader=str_new_leader,
               generation=n_new_generation, revision=old_revision + 1,
               task_id=str_expected_task, old_qc=old_qc_after_failover,
               old_review_id=old_review["review_id"],
               config_id=old_config_id)

        # 7) 成员缺口下的同 key 尝试：按当前文档的 cv>=5 全票门控，必须是
        #    503 cluster_version_too_old；这不是重放成功，也不得改变任何状态。
        js_new_membership = cluster.probe_membership(str_new_leader)
        assert js_new_membership is not None, "新 Leader Membership 不可读"
        n_min_command_version = int(js_new_membership.get("command_version") or 0)
        assert n_min_command_version > 0, js_new_membership
        map_survivor_versions = {}
        for str_node in v_survivors:
            js_survivor = cluster.probe_membership(str_node)
            if js_survivor is not None:
                map_survivor_versions[str_node] = int(
                    js_survivor.get("command_version") or 0)
        n_metric_offline_before = _wait_metric(
            cluster, str_new_leader, "sp_quality_recheck_total")
        n_offline_status, by_offline_body = _post_raw_direct(
            cluster.m_map_http[str_new_leader], by_replay)
        try:
            js_offline = json.loads(by_offline_body)
        except ValueError:
            js_offline = {}
        str_offline_code = (js_offline.get("error") or {}).get("code") \
            if isinstance(js_offline, dict) else None
        n_metric_offline_after = _wait_metric(
            cluster, str_new_leader, "sp_quality_recheck_total")
        record("offline_same_key_rejected",
               node=str_new_leader, status=n_offline_status,
               body_sha256=hashlib.sha256(by_offline_body).hexdigest(),
               body_bytes=len(by_offline_body),
               error_code=str_offline_code,
               error_message=_sanitize(str((js_offline.get("error") or {})
                                          .get("message", "")))
               if isinstance(js_offline, dict) else "",
               peer_command_versions=map_survivor_versions,
               min_command_version=n_min_command_version,
               metric_before=n_metric_offline_before,
               metric_after=n_metric_offline_after)
        assert n_offline_status == 503, (n_offline_status, _sanitize(
            by_offline_body[:400].decode(errors="replace")))
        assert str_offline_code == "cluster_version_too_old", js_offline
        v_offline_metric_samples = _assert_metric_stable(
            cluster, str_new_leader, "sp_quality_recheck_total",
            n_metric_offline_before, n_observe=1.0)
        record("offline_metric_stable", samples=len(v_offline_metric_samples),
               value=n_metric_offline_before)
        js_flow_after_offline = _get_json(
            cluster, str_new_leader, f"/v1/quality/packages/{str_pkg}/episodes/0",
            headers)
        assert js_flow_after_offline == js_flow_after_failover, \
            "缺员 503 不得改变 flow"
        js_task_after_offline = _get_json(
            cluster, str_new_leader, f"/v1/conversions/{str_expected_task}", headers)
        assert js_task_after_offline == js_task_after_failover
        js_history_after_offline = _get_json(
            cluster, str_new_leader,
            f"/v1/quality/packages/{str_pkg}/episodes/0/history", headers)
        assert js_history_after_offline == js_history_before_replay, \
            "缺员 503 不得追加历史动作"
        n_status, _ = cluster.request(
            str_new_leader, "GET", f"/v1/conversions/{str_next_generation_task}",
            None, headers)
        assert n_status == 404, "缺员 503 不得创建下一代任务"
        old_qc_after_offline = _read_qc_identity(cluster, str_new_leader, headers,
                                                 old_qc_ref)
        assert old_qc_after_offline == old_qc
        record("offline_state_verified",
               flow_unchanged=js_flow_after_offline == js_flow_after_failover,
               task_unchanged=js_task_after_offline == js_task_after_failover,
               task_state=js_task_after_offline["state"],
               history_unchanged=js_history_after_offline == js_history_before_replay,
               history_actions=len(js_history_after_offline.get("actions") or []),
               next_generation_task_status=n_status,
               generation=n_new_generation, revision=old_revision + 1,
               old_qc=old_qc_after_offline)

        # 8) 原 Leader 同根目录重启：PID 必须不同，三节点全部 ready、读收敛，
        #    并正向等到全部成员上报命令版本能力。
        n_old_pid = n_leader_pid
        cluster.start(str_leader)
        assert cluster.wait_ready(smoke.k_nodes, n_timeout=90), \
            "重启原 Leader 后三节点未全部 ready"
        n_restart_pid = cluster.m_map_proc[str_leader].pid
        assert n_restart_pid != n_old_pid, (n_old_pid, n_restart_pid)
        str_any_leader = cluster.wait_leader(smoke.k_nodes, n_timeout=90)
        assert str_any_leader is not None, "恢复后未选出统一 Leader"
        map_flow_after_restart = {}
        map_task_state_after_restart = {}
        for str_node in smoke.k_nodes:
            map_flow_after_restart[str_node] = _wait_get_json(
                cluster, str_node, f"/v1/quality/packages/{str_pkg}/episodes/0",
                headers,
                lambda js: js.get("task_id") == str_expected_task
                and int(js.get("generation") or 0) == n_new_generation,
                n_timeout=90, str_what=f"{str_node} 恢复后的 flow")
            assert map_flow_after_restart[str_node] == js_flow_after_failover, \
                (str_node, map_flow_after_restart[str_node], js_flow_after_failover)
            js_task_after_restart = _get_json(
                cluster, str_node, f"/v1/conversions/{str_expected_task}", headers)
            assert js_task_after_restart == js_task_after_failover
            map_task_state_after_restart[str_node] = js_task_after_restart["state"]
        js_membership_leader = cluster.probe_membership(str_any_leader)
        assert js_membership_leader is not None, "恢复后 Leader Membership 不可读"
        n_restored_min_version = int(
            js_membership_leader.get("command_version") or 0)
        assert n_restored_min_version > 0, js_membership_leader
        # 公开 API 没有 Leader 的 peer-version replica table 只读出口；以全体
        # voter 的 Membership 能力上报 + ready/read convergence 作为正向证据，
        # 不加固定 sleep，也不假设 intrinsic 上报等于 Leader 内部表。
        map_restored_versions = _wait_command_version_all(
            cluster, smoke.k_nodes, n_restored_min_version)
        # 以重放前的实际当前 Leader 为准；全成员已恢复后再做一次稳定读。
        str_any_leader = cluster.wait_leader(smoke.k_nodes, n_timeout=30)
        assert str_any_leader is not None, "恢复后当前 Leader 不可读"
        n_metric_restored_before = _wait_metric(
            cluster, str_any_leader, "sp_quality_recheck_total")
        record("all_members_restored",
               node=str_leader, old_pid=n_old_pid, new_pid=n_restart_pid,
               current_leader=str_any_leader,
               command_versions=map_restored_versions,
               min_command_version=n_restored_min_version,
               task_states=map_task_state_after_restart,
               generation=n_new_generation, revision=old_revision + 1,
               task_id=str_expected_task)

        # 9) 全票恢复后，同一原始字节/同一 key/同一 actor 只发一次。读取已证明
        #    3/3 能力上报，因此这里不再用写重试兜底。
        n_restored_status, by_restored_body = _post_raw_direct(
            cluster.m_map_http[str_any_leader], by_replay)
        try:
            js_restored_replay = json.loads(by_restored_body)
        except ValueError:
            js_restored_replay = {}
        record("restored_replay_attempt", leader=str_any_leader,
               status=n_restored_status,
               body_sha256=hashlib.sha256(by_restored_body).hexdigest(),
               body_bytes=len(by_restored_body),
               error_code=(js_restored_replay.get("error") or {}).get("code")
               if isinstance(js_restored_replay, dict) else None,
               metrics_before=n_metric_restored_before)
        assert n_restored_status == 200, (n_restored_status, _sanitize(
            by_restored_body[:400].decode(errors="replace")))
        assert by_restored_body == forwarder.oracle_body, \
            "恢复后重放必须逐字节返回首次 200 正文"
        assert js_restored_replay.get("task_id") == str_expected_task, js_restored_replay
        v_restored_metric_samples = _assert_metric_stable(
            cluster, str_any_leader, "sp_quality_recheck_total",
            n_metric_restored_before, n_observe=2.0)
        js_flow_after_restored_replay = _get_json(
            cluster, str_any_leader,
            f"/v1/quality/packages/{str_pkg}/episodes/0", headers)
        assert js_flow_after_restored_replay == js_flow_after_failover, \
            "恢复后幂等重放不得改变 flow"
        js_task_after_restored_replay = _get_json(
            cluster, str_any_leader, f"/v1/conversions/{str_expected_task}", headers)
        assert js_task_after_restored_replay == js_task_after_failover
        js_history_after_restored_replay = _get_json(
            cluster, str_any_leader,
            f"/v1/quality/packages/{str_pkg}/episodes/0/history", headers)
        assert js_history_after_restored_replay == js_history_before_replay, \
            "恢复后幂等重放不得追加历史动作"
        n_status, _ = cluster.request(
            str_any_leader, "GET", f"/v1/conversions/{str_next_generation_task}",
            None, headers)
        assert n_status == 404, "恢复后幂等重放不得创建下一代任务"
        js_config_after_restored = _get_json(
            cluster, str_any_leader,
            f"/v1/admin/quality/project-configs/{old_config_id}", headers)
        assert js_config_after_restored == old_config
        old_qc_after_restored = _read_qc_identity(
            cluster, str_any_leader, headers, old_qc_ref)
        assert old_qc_after_restored == old_qc
        record("restored_replay_idempotent",
               leader=str_any_leader,
               replay_status=n_restored_status,
               replay_body_sha256=hashlib.sha256(by_restored_body).hexdigest(),
               replay_body_bytes=len(by_restored_body),
               replay_identical=True,
               metric_before=n_metric_restored_before,
               metric_samples=len(v_restored_metric_samples),
               metric_value=n_metric_restored_before,
               flow_unchanged=js_flow_after_restored_replay == js_flow_after_failover,
               task_unchanged=js_task_after_restored_replay == js_task_after_failover,
               task_state=js_task_after_restored_replay["state"],
               history_unchanged=js_history_after_restored_replay == js_history_before_replay,
               history_items=len(js_history_after_restored_replay.get("items") or []),
               history_actions=len(js_history_after_restored_replay.get("actions") or []),
               next_generation_task_status=n_status,
               old_qc=old_qc_after_restored)
        evidence["complete"] = True
    except BaseException as exc:
        evidence["failure"] = {
            "phase": str_current_phase,
            "type": type(exc).__name__,
            "message": _sanitize(str(exc)),
        }
        raise
    finally:
        try:
            cluster.stop_all()
            evidence["cleanup"] = {"stopped": True}
        except BaseException as exc:  # noqa: BLE001 - 记录清理失败但不覆盖原异常
            evidence["cleanup"] = {"stopped": False,
                                   "error": f"{type(exc).__name__}: {_sanitize(str(exc))}"}
        (tmp_path / "t23-recheck-failover.json").write_text(
            json.dumps(evidence, ensure_ascii=False, indent=2) + "\n",
            encoding="utf-8")
