"""质检写命令提交前崩溃 / 提交后丢失响应：review 与 snapshot-freeze 的同根恢复/幂等重放。

两条互不替代的丢失轨迹：

1. 提交前崩溃（failpoint，现有用例）：
   `quality_apply_before_commit:<operation>` 在 Leader 完成预检、`commit()` 之前
   `_exit(86)`（engine_workflow.cpp:759-769, 1532）。命令从未进入 Raft，连接被关闭，
   同根重启后 durable flow/history/snapshot 必须与崩溃前完全一致。
2. 提交后丢失响应（新用例）：
   请求经本地一次性代理转发给真实 storage-server；上游已提交并完整写出 200 正文，
   代理读完正文后**不向客户端写任何字节**。随后 SIGKILL 该测试自有进程，用同一
   数据根启动新进程，读取已提交状态并用同一原始请求字节（同 Idempotency-Key、同
   会话）重放，必须返回首次 200 原文且不产生第二次 review/freeze。

覆盖：
- schema=2 空事件 review：提交后丢失响应、同根重启；GET 当前 flow/历史/审核与 QC
  证据不变，同键重放返回首次 200 原文，审核列表/历史动作不增加。
- snapshot-freeze：三个独立 eligible source 组成草稿后提交后丢失响应；重启后
  revision 恰 +1、导出闭包逐文件与 checksum 精确一致，同键重放不再推进 revision
  或改变导出文件。

边界：单节点 loopback、临时数据根；不新增 failpoint、不改生产；只覆盖提交前崩溃与
提交后丢失响应，不声称覆盖三节点故障切换。代理与原始请求构造复用
`test_quality_recheck_failover.py` 的已取证实现；不读未公开 audit，只验证公开
flow/history/reviews 及 QC 报告/索引/曲线字节。
"""

from __future__ import annotations

import hashlib
import json
import os
import signal
import time
import types
import uuid
from pathlib import Path
from urllib.parse import urlparse

import pytest
import requests

import qc_multimodal_flow as multimodal
import sp_server
from test_quality_recheck_failover import (
    _OneShotForwarder,
    _build_raw_request,
    _post_raw_direct,
    _send_expect_no_response,
)
from test_quality_workflow import (
    _complete_qc,
    _evidence,
    _flow,
    _login,
    _request,
    _review,
    _source,
    _submit,
    k_password,
)

if os.environ.get("SP_FAILPOINT_TEST", "").strip().lower() not in {
        "1", "true", "yes", "on"}:
    pytest.skip("未设置 SP_FAILPOINT_TEST=1：需要 -DSP_ENABLE_FAILPOINTS=ON 构建",
                allow_module_level=True)
k_bin = sp_server.server_bin_or_skip()

k_exit_failpoint = 86
k_point_review = "quality_apply_before_commit:review"
k_point_freeze = "quality_apply_before_commit:snapshot-freeze"
k_empty_basis = "已逐帧查看完整 episode，确认没有任何可标注事件"


def _view(str_endpoint: str, path_root: Path, str_project: str):
    return types.SimpleNamespace(endpoint=str_endpoint, root=Path(path_root),
                                 project=str_project)


def _wait_exit(proc, n_timeout: float = 60.0):
    tp_end = time.monotonic() + n_timeout
    while time.monotonic() < tp_end:
        if proc.poll() is not None:
            return proc.returncode
        time.sleep(0.05)
    return None


def _start_server(path_root: Path, path_work: Path, str_tag: str,
                  map_failpoint: dict | None = None,
                  str_project: str = "") -> tuple[object, str, object]:
    map_env = {"ANNOTATION_LEASE_SECONDS": "600",
               "LOG_PATH": str(path_work / f"{str_tag}.log")}
    if map_failpoint:
        map_env.update(map_failpoint)
    else:
        map_env["STORAGE_FAILPOINT"] = ""
    proc, endpoint = sp_server.launch_distributed_server(
        path_root, map_extra_env=map_env, path_bin=k_bin,
        str_log_tag=f"qc-fp-{str_tag}")
    return proc, endpoint, _view(endpoint, path_work, str_project)


def _bootstrap(path_root: Path, str_name: str, str_user: str):
    path_root.mkdir(parents=True, exist_ok=True)
    str_project = sp_server.bootstrap_project(str_name, path_root)
    sp_server.bootstrap_user(str_user, k_password, [(str_project, True)],
                             path_root, b_admin=True)
    return str_project


def _crash_post(str_endpoint: str, str_path: str, headers: dict,
                js_body: dict, proc) -> None:
    try:
        requests.post(f"{str_endpoint}{str_path}", headers=headers,
                      json=js_body, timeout=10)
    except requests.exceptions.RequestException:
        pass
    else:
        raise AssertionError("故障注入请求未断开连接")
    n_exit = _wait_exit(proc)
    assert n_exit == k_exit_failpoint, (
        f"提交前注入未命中：exit={n_exit}（期望 {k_exit_failpoint}）")


def _endpoint_port(str_endpoint: str) -> int:
    n_port = urlparse(str_endpoint).port
    assert n_port is not None, str_endpoint
    return int(n_port)


def _drop_response_after_commit(str_endpoint: str, str_path: str,
                                headers: dict, str_key: str,
                                js_body: dict) -> tuple[bytes, int, bytes]:
    """把写请求交给一次性代理：上游完整提交并返回 200，客户端收到 0 字节。

    Returns:
        `(原始请求字节, 上游状态, 上游正文)`；调用方随后读取已提交状态并杀掉进程。
    """

    n_port = _endpoint_port(str_endpoint)
    by_request = _build_raw_request(
        str_path, f"127.0.0.1:{n_port}", headers["Authorization"], str_key,
        js_body)
    forwarder = _OneShotForwarder("127.0.0.1", n_port, str_path)
    forwarder.start()
    try:
        _send_expect_no_response(forwarder.m_n_port, by_request)
        forwarder.wait()
    finally:
        forwarder.close()
    assert forwarder.error is None, repr(forwarder.error)
    assert forwarder.n_requests == 1, forwarder.n_requests
    assert forwarder.request == by_request, "代理收到的不是同一份原始请求字节"
    assert forwarder.oracle_status == 200, forwarder.oracle_status
    assert forwarder.oracle_body is not None
    return by_request, int(forwarder.oracle_status), forwarder.oracle_body


def _kill_test_server(proc) -> None:
    """只杀本用例自己启动的进程，模拟提交后进程死亡。"""
    os.kill(proc.pid, signal.SIGKILL)
    proc.wait(timeout=15)


def _qc_evidence(server, headers: dict, js_qc_ref: dict) -> dict:
    """读当前 QC 报告、索引与曲线字节的摘要；用于证明 review 不改 QC 产物。"""

    str_pkg = js_qc_ref["package_id"]
    n_ver = int(js_qc_ref["version"])
    res = requests.get(f"{server.endpoint}/v1/packages/{str_pkg}/versions/{n_ver}",
                       headers=headers, timeout=30)
    assert res.status_code == 200, res.text
    map_entries = {js_entry["path"]: js_entry
                   for js_entry in res.json()["manifest"]["entries"]}

    def fn_blob(str_path: str) -> bytes:
        js_entry = map_entries[str_path]
        res_blob = requests.get(
            f"{server.endpoint}/v1/blobs/{js_entry['blob_id']}",
            headers=headers, timeout=60)
        assert res_blob.status_code == 200, res_blob.text
        return res_blob.content

    by_report = fn_blob("qc/episodes/000000.json")
    by_index = fn_blob("qc/index.json")
    assert hashlib.sha256(by_report).hexdigest() == js_qc_ref["report_sha256"]
    js_out = {
        "report_sha256": hashlib.sha256(by_report).hexdigest(),
        "report_size": len(by_report),
        "index_sha256": hashlib.sha256(by_index).hexdigest(),
        "index_size": len(by_index),
    }
    js_report = json.loads(by_report)
    js_curves_ref = js_report.get("curves_ref")
    if js_curves_ref is not None:
        by_curves = fn_blob(js_curves_ref["path"])
        assert len(by_curves) == int(js_curves_ref["size"])
        assert hashlib.sha256(by_curves).hexdigest() == js_curves_ref["sha256"]
        js_out["curves_sha256"] = hashlib.sha256(by_curves).hexdigest()
        js_out["curves_size"] = len(by_curves)
    return js_out


def _assert_export_closure(js_snapshot: dict, js_export: dict) -> None:
    """校验冻结导出闭包：固定文件齐全、evidence/manifests 之外无额外文件、checksums 逐项吻合。"""

    files = js_export.get("files")
    assert isinstance(files, dict), js_export
    set_core = {"snapshot.json", "splits.json", "instructions.jsonl",
                "transfer.json", "checksums.sha256"}
    assert set_core <= set(files), set(files)
    assert set(files) - set_core == {
        str_path for str_path in files
        if str_path.startswith(("evidence/", "manifests/"))
    }, set(files)
    map_sha: dict[str, str] = {}
    for str_line in files["checksums.sha256"].splitlines():
        str_sha, str_sep, str_path = str_line.partition("  ")
        assert str_sep == "  " and len(str_sha) == 64, str_line
        map_sha[str_path] = str_sha
    assert set(map_sha) == set(files) - {"checksums.sha256"}, map_sha
    for str_path, str_sha in map_sha.items():
        assert hashlib.sha256(files[str_path].encode("utf-8")).hexdigest() == str_sha
    assert hashlib.sha256(files["snapshot.json"].encode("utf-8")).hexdigest() \
        == js_snapshot["manifest_digest"]



def test_review_before_commit_restarts_same_lease_and_replays_once(tmp_path):
    path_root = tmp_path / "review-root"
    path_work = tmp_path / "review-work"
    path_work.mkdir()
    str_project = _bootstrap(path_root, "qc-fp-review", "fp-review-admin")
    proc, str_endpoint, server = _start_server(
        path_root, path_work, "review", {"STORAGE_FAILPOINT": k_point_review},
        str_project)
    try:
        headers = multimodal.login(server, "fp-review-admin", k_password)
        headers["X-Project-ID"] = str_project
        fixture = multimodal.seed_awaiting_review(
            server, headers, v_events=[], b_curves=True)
        str_package = fixture["package_id"]
        js_flow = multimodal.flow(server, headers, str_package)
        assert js_flow["state"] == "AWAITING_REVIEW", js_flow
        assert js_flow["quality_mode"] == "annotated_multimodal_v1", js_flow

        res_claim = requests.post(
            f"{str_endpoint}/v1/packages/{str_package}/annotation/episodes/0/claim",
            headers=headers, json={"purpose": "review"}, timeout=30)
        assert res_claim.status_code == 201, res_claim.text
        js_claim = res_claim.json()
        js_flow_leased = multimodal.flow(server, headers, str_package)
        js_body = {
            "lease_token": js_claim["lease_token"],
            "decision": "ACCEPT",
            "reason": "T23 review before commit",
            "expected_revision": js_flow_leased["revision"],
            "round": js_flow_leased["round"],
            "generation": js_flow_leased["generation"],
            "qc_ref": js_flow_leased["qc_ref"],
            "empty_event_basis": k_empty_basis,
            "event_confirmations": [],
        }
        str_key = f"qc-fp-review-{uuid.uuid4().hex}"
        str_path = f"/v1/quality/packages/{str_package}/episodes/0/actions/review"
        js_history_before = multimodal.history(server, headers, str_package)
        js_reviews_before = _request(
            server, "GET",
            f"/v1/packages/{str_package}/annotation/episodes/0/reviews",
            h=headers).json()
        _crash_post(str_endpoint, str_path,
                    multimodal.write_headers(headers, str_key), js_body, proc)
        proc = None

        proc, str_endpoint, server = _start_server(
            path_root, path_work, "review-recover", str_project=str_project)
        headers = multimodal.login(server, "fp-review-admin", k_password)
        headers["X-Project-ID"] = str_project
        assert multimodal.flow(server, headers, str_package) == js_flow_leased
        assert multimodal.history(server, headers, str_package) == js_history_before
        assert _request(
            server, "GET",
            f"/v1/packages/{str_package}/annotation/episodes/0/reviews",
            h=headers).json() == js_reviews_before

        res_retry = requests.post(
            f"{str_endpoint}{str_path}",
            headers=multimodal.write_headers(headers, str_key),
            json=js_body, timeout=30)
        assert res_retry.status_code == 200, res_retry.text
        js_after = multimodal.flow(server, headers, str_package)
        assert js_after["state"] == "APPROVED", js_after
        assert js_after["review"]["decision"] == "ACCEPT", js_after
        js_history_after = multimodal.history(server, headers, str_package)
        assert js_history_after != js_history_before

        res_replay = requests.post(
            f"{str_endpoint}{str_path}",
            headers=multimodal.write_headers(headers, str_key),
            json=js_body, timeout=30)
        assert res_replay.status_code == 200, res_replay.text
        assert multimodal.flow(server, headers, str_package) == js_after
        assert multimodal.history(server, headers, str_package) == js_history_after
    finally:
        if proc is not None and proc.poll() is None:
            sp_server.terminate(proc)


def _seed_eligible(server, n_count: int = 3):
    arr_packages = []
    for n in range(n_count):
        str_package, _ = _source(server)
        _submit(server, str_package)
        _complete_qc(server, str_package, "REVIEW" if n == 0 else "PASS")
        _review(server, str_package, "ACCEPT")
        _evidence(server, str_package, f"qc-fp-freeze-batch-{n}")
        js_flow = _flow(server, str_package)
        assert js_flow["training"]["eligible"] is True, js_flow
        arr_packages.append(str_package)
    assert len(set(arr_packages)) == n_count
    return arr_packages


def test_snapshot_freeze_before_commit_keeps_draft_then_applies_once(tmp_path):
    path_root = tmp_path / "freeze-root"
    path_work = tmp_path / "freeze-work"
    path_work.mkdir()
    str_project = _bootstrap(path_root, "qc-fp-freeze", "fp-freeze-admin")
    proc, str_endpoint, server = _start_server(
        path_root, path_work, "freeze", {"STORAGE_FAILPOINT": k_point_freeze},
        str_project)
    try:
        server.headers = _login(server, "fp-freeze-admin")
        _request(server, "POST", "/v1/admin/features/quality-workflow", {})
        js_labels = _request(
            server, "PUT", "/v1/annotation-labels",
            {"expected_revision": 0,
             "labels": [{"name": "抓住", "color": "#123456",
                         "active": True}]}).json()
        server.label = js_labels["labels"][0]["label_id"]
        arr_packages = _seed_eligible(server)

        js_draft = _request(
            server, "POST", "/v1/training/snapshots",
            {"name": "qc fault freeze", "members": [
                {"package_id": str_package, "episode_index": 0}
                for str_package in arr_packages]}).json()
        str_snapshot = js_draft["snapshot_id"]
        js_draft = _request(
            server, "GET", f"/v1/training/snapshots/{str_snapshot}").json()
        assert js_draft["state"] == "DRAFT", js_draft
        _request(server, "GET", f"/v1/training/snapshots/{str_snapshot}/export",
                 n_expected=409)

        js_body = {"expected_revision": js_draft["revision"]}
        str_key = f"qc-fp-freeze-{uuid.uuid4().hex}"
        str_path = f"/v1/training/snapshots/{str_snapshot}/freeze"
        _crash_post(str_endpoint, str_path,
                    {**server.headers, "Idempotency-Key": str_key},
                    js_body, proc)
        proc = None

        proc, str_endpoint, server = _start_server(
            path_root, path_work, "freeze-recover", str_project=str_project)
        server.headers = _login(server, "fp-freeze-admin")
        js_after_crash = _request(
            server, "GET", f"/v1/training/snapshots/{str_snapshot}").json()
        assert js_after_crash == js_draft, js_after_crash
        _request(server, "GET", f"/v1/training/snapshots/{str_snapshot}/export",
                 n_expected=409)

        js_frozen = _request(
            server, "POST", str_path, js_body, str_key=str_key).json()
        assert js_frozen["state"] == "FROZEN", js_frozen
        js_frozen_get = _request(
            server, "GET", f"/v1/training/snapshots/{str_snapshot}").json()
        assert js_frozen_get["state"] == "FROZEN", js_frozen_get
        assert js_frozen_get["revision"] == js_draft["revision"] + 1, js_frozen_get
        js_export = _request(
            server, "GET", f"/v1/training/snapshots/{str_snapshot}/export").json()
        assert {"snapshot.json", "splits.json", "instructions.jsonl",
                "checksums.sha256"} <= set(js_export["files"])
        assert any(str_path.startswith("evidence/")
                   for str_path in js_export["files"])

        js_replay = _request(
            server, "POST", str_path, js_body, str_key=str_key).json()
        assert js_replay["state"] == "FROZEN", js_replay
        assert _request(
            server, "GET", f"/v1/training/snapshots/{str_snapshot}").json() == \
            js_frozen_get
        assert _request(
            server, "GET", f"/v1/training/snapshots/{str_snapshot}/export").json() == \
            js_export
    finally:
        if proc is not None and proc.poll() is None:
            sp_server.terminate(proc)


def test_review_post_commit_lost_response_restarts_and_replays_once(tmp_path):
    path_root = tmp_path / "review-post-root"
    path_work = tmp_path / "review-post-work"
    path_work.mkdir()
    str_project = _bootstrap(path_root, "qc-post-review", "post-review-admin")
    proc, str_endpoint, server = _start_server(
        path_root, path_work, "review-post", {}, str_project)
    try:
        headers = multimodal.login(server, "post-review-admin", k_password)
        headers["X-Project-ID"] = str_project
        fixture = multimodal.seed_awaiting_review(
            server, headers, v_events=[], b_curves=True)
        str_package = fixture["package_id"]
        js_flow = multimodal.flow(server, headers, str_package)
        assert js_flow["state"] == "AWAITING_REVIEW", js_flow
        assert js_flow["quality_mode"] == "annotated_multimodal_v1", js_flow
        assert js_flow["quality_report_schema_version"] == "2", js_flow

        res_claim = requests.post(
            f"{str_endpoint}/v1/packages/{str_package}/annotation/episodes/0/claim",
            headers=headers, json={"purpose": "review"}, timeout=30)
        assert res_claim.status_code == 201, res_claim.text
        js_claim = res_claim.json()
        js_flow_leased = multimodal.flow(server, headers, str_package)
        js_body = {
            "lease_token": js_claim["lease_token"],
            "decision": "ACCEPT",
            "reason": "T23 review post-commit lost response",
            "expected_revision": js_flow_leased["revision"],
            "round": js_flow_leased["round"],
            "generation": js_flow_leased["generation"],
            "qc_ref": js_flow_leased["qc_ref"],
            "empty_event_basis": k_empty_basis,
            "event_confirmations": [],
        }
        str_key = f"qc-post-review-{uuid.uuid4().hex}"
        str_path = f"/v1/quality/packages/{str_package}/episodes/0/actions/review"
        js_history_before = multimodal.history(server, headers, str_package)
        js_reviews_before = _request(
            server, "GET",
            f"/v1/packages/{str_package}/annotation/episodes/0/reviews",
            h=headers).json()
        js_qc_before = _qc_evidence(server, headers, js_flow_leased["qc_ref"])
        js_limitations_before = js_flow_leased.get("limitations")

        by_request, n_oracle_status, by_oracle_body = _drop_response_after_commit(
            str_endpoint, str_path, headers, str_key, js_body)

        # 第一次响应已在上游提交；先从原进程读取 ground truth，再 SIGKILL。
        js_flow_committed = multimodal.flow(server, headers, str_package)
        assert js_flow_committed["state"] == "APPROVED", js_flow_committed
        assert js_flow_committed["revision"] == js_flow_leased["revision"] + 1, \
            js_flow_committed
        assert js_flow_committed["review"]["decision"] == "ACCEPT", js_flow_committed
        assert js_flow_committed["qc_ref"] == js_flow_leased["qc_ref"], \
            js_flow_committed
        assert js_flow_committed.get("limitations") == js_limitations_before
        js_history_committed = multimodal.history(server, headers, str_package)
        assert js_history_committed != js_history_before
        js_reviews_committed = _request(
            server, "GET",
            f"/v1/packages/{str_package}/annotation/episodes/0/reviews",
            h=headers).json()
        assert len(js_reviews_committed.get("items") or []) == \
            len(js_reviews_before.get("items") or []) + 1
        js_qc_committed = _qc_evidence(server, headers,
                                       js_flow_committed["qc_ref"])
        assert js_qc_committed == js_qc_before
        js_oracle = json.loads(by_oracle_body)
        assert js_oracle["state"] == "APPROVED", js_oracle
        assert js_oracle["revision"] == js_flow_committed["revision"], js_oracle
        assert js_oracle["review"]["review_id"] == \
            js_flow_committed["review"]["review_id"]

        _kill_test_server(proc)
        proc = None
        proc, str_endpoint, server = _start_server(
            path_root, path_work, "review-post-recover", {}, str_project)

        assert multimodal.flow(server, headers, str_package) == js_flow_committed
        assert multimodal.history(server, headers, str_package) == \
            js_history_committed
        assert _request(
            server, "GET",
            f"/v1/packages/{str_package}/annotation/episodes/0/reviews",
            h=headers).json() == js_reviews_committed
        assert _qc_evidence(server, headers, js_flow_committed["qc_ref"]) == \
            js_qc_committed

        n_status, by_body = _post_raw_direct(_endpoint_port(str_endpoint),
                                             by_request)
        assert n_status == n_oracle_status, (n_status, by_body[:300])
        assert by_body == by_oracle_body, "同键重放正文与首次 200 不一致"

        assert multimodal.flow(server, headers, str_package) == js_flow_committed
        assert multimodal.history(server, headers, str_package) == \
            js_history_committed
        assert _request(
            server, "GET",
            f"/v1/packages/{str_package}/annotation/episodes/0/reviews",
            h=headers).json() == js_reviews_committed
        assert len(js_reviews_committed.get("items") or []) == \
            len(js_reviews_before.get("items") or []) + 1
    finally:
        if proc is not None and proc.poll() is None:
            sp_server.terminate(proc)


def test_snapshot_freeze_post_commit_lost_response_restarts_and_replays_once(tmp_path):
    path_root = tmp_path / "freeze-post-root"
    path_work = tmp_path / "freeze-post-work"
    path_work.mkdir()
    str_project = _bootstrap(path_root, "qc-post-freeze", "post-freeze-admin")
    proc, str_endpoint, server = _start_server(
        path_root, path_work, "freeze-post", {}, str_project)
    try:
        server.headers = _login(server, "post-freeze-admin")
        headers = server.headers
        _request(server, "POST", "/v1/admin/features/quality-workflow", {})
        js_labels = _request(
            server, "PUT", "/v1/annotation-labels",
            {"expected_revision": 0,
             "labels": [{"name": "抓住", "color": "#123456",
                         "active": True}]}).json()
        server.label = js_labels["labels"][0]["label_id"]
        arr_packages = _seed_eligible(server)

        js_draft = _request(
            server, "POST", "/v1/training/snapshots",
            {"name": "qc post-commit freeze", "members": [
                {"package_id": str_package, "episode_index": 0}
                for str_package in arr_packages]}).json()
        str_snapshot = js_draft["snapshot_id"]
        js_draft = _request(
            server, "GET", f"/v1/training/snapshots/{str_snapshot}").json()
        assert js_draft["state"] == "DRAFT", js_draft
        _request(server, "GET", f"/v1/training/snapshots/{str_snapshot}/export",
                 n_expected=409)

        js_body = {"expected_revision": js_draft["revision"]}
        str_key = f"qc-post-freeze-{uuid.uuid4().hex}"
        str_path = f"/v1/training/snapshots/{str_snapshot}/freeze"
        by_request, n_oracle_status, by_oracle_body = _drop_response_after_commit(
            str_endpoint, str_path, server.headers, str_key, js_body)

        js_frozen = _request(
            server, "GET", f"/v1/training/snapshots/{str_snapshot}").json()
        assert js_frozen["state"] == "FROZEN", js_frozen
        assert js_frozen["revision"] == js_draft["revision"] + 1, js_frozen
        js_export = _request(
            server, "GET", f"/v1/training/snapshots/{str_snapshot}/export").json()
        _assert_export_closure(js_frozen, js_export)
        js_oracle = json.loads(by_oracle_body)
        assert js_oracle["state"] == "FROZEN", js_oracle
        assert js_oracle["revision"] == js_frozen["revision"], js_oracle

        _kill_test_server(proc)
        proc = None
        proc, str_endpoint, server = _start_server(
            path_root, path_work, "freeze-post-recover", {}, str_project)
        server.headers = headers

        assert _request(
            server, "GET", f"/v1/training/snapshots/{str_snapshot}").json() == \
            js_frozen
        assert _request(
            server, "GET", f"/v1/training/snapshots/{str_snapshot}/export").json() == \
            js_export

        n_status, by_body = _post_raw_direct(_endpoint_port(str_endpoint),
                                             by_request)
        assert n_status == n_oracle_status, (n_status, by_body[:300])
        assert by_body == by_oracle_body, "同键重放正文与首次 200 不一致"

        assert _request(
            server, "GET", f"/v1/training/snapshots/{str_snapshot}").json() == \
            js_frozen
        assert _request(
            server, "GET", f"/v1/training/snapshots/{str_snapshot}/export").json() == \
            js_export
    finally:
        if proc is not None and proc.poll() is None:
            sp_server.terminate(proc)
