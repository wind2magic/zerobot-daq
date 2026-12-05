#!/usr/bin/env python3
"""P2 三节点真实发布探针：旧 cv23 → 新 cv24/cv25（血缘维护族 + 原始反馈预留）。

设计边界（与 Orchestrator / fixer lane 约定一致）：

- 只复用 `scripts/upgrade_matrix.py` 的 `ProbeCluster`（回环多进程、真实 Raft、真实
  HTTP、真实 Membership RPC）；不修改 P0 矩阵、采集探针或任何既有阶段。
- 不猜测候选：旧二进制、新二进制、双方摘要与各自实际广播的命令版本都写进产物；
  前置缺失 exit 2，不把“没跑”记成通过。
- 只观察已提交事实：Membership RPC 的逐节点 `command_version`、`/metrics` 的
  `sp_commands_max_version` 水位、`sp_raft_propose_appended_entries_total` 的
  “认证 touch / 业务 append” 差值、报告 GET 的可见性、预留重放返回的固定 pin。
- 混合拓扑固定为 **2 新 + 1 旧且旧节点在线仍是 voter**、新节点当 Leader。旧 voter
  存在时 cv24 清理与 cv25 预留都必须被 `cluster_version_too_old` 拒绝（HTTP 503），
  且不得产生业务 append 或可见状态变化；先申请、后升级再提交的写入必须仍可完成。
- 全量新节点后两类写入必须被接纳；固定 pin 经受换主与整组重启；旧二进制在已抬高
  水位的目录上重启必须拒绝服务（不得静默按旧语义继续）。
- 产物统一脱敏，不写令牌、密码、会话或 Authorization。

场景（`--mode full`）：

  1. all-old          三台旧 cv23：认证、真实旧数据（发布包 + 血缘报告）、cv23 广播
  2. mixed            2 新 + 1 旧在线 voter、新 Leader：拒绝 cv24 报告清理与 cv25 预留
  3. all-new          三台新：两类写入被接纳（报告墓碑 410、预留 pin 发布）
  4. failover-restart 固定 pin 经受换主与整组重启
  5. old-restart      旧 cv23 二进制在已抬高水位的新目录上启动必须拒绝
  6. legacy-report    旧报告在新集群换主/重启后仍按原固定正文可读

`--mode baseline-old` 只跑第 1 步（允许在候选未定时做旧基线）；`--mode plan`
只打印计划。完整模式必须同时给出 `--old-bin`、`--new-bin`；cv25 路由默认取当前
权威入口 `POST /v1/feedback/episodes/reserve`，可用 `--feedback-route` 覆盖以适配去重
侧的最终形状。

用法：

    python3 scripts/p2_upgrade_probe.py --mode plan
    python3 scripts/p2_upgrade_probe.py --mode baseline-old --old-bin /path/old \\
        --root /tmp/p2-probe --out /tmp/p2-probe/evidence.json
    python3 scripts/p2_upgrade_probe.py --mode full --old-bin /path/old \\
        --new-bin /path/new --root /tmp/p2-probe --out /tmp/p2-probe/evidence.json

退出码：0 通过；1 判据失败；2 参数/前置/契约缺失。
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import shutil
import sys
import tempfile
import time
import uuid
from pathlib import Path
from types import SimpleNamespace

# 作为脚本运行时 sys.path[0] 已是 scripts/；作为模块被测试导入时补上，保证
# `upgrade_matrix` 的唯一实现被复用，而不是复制一份。
_str_scripts = str(Path(__file__).resolve().parent)
if _str_scripts not in sys.path:
    sys.path.insert(0, _str_scripts)

import upgrade_matrix as matrix

k_probe = "p2-cv24-cv25"
k_nodes = list(matrix.k_nodes)
k_old_cv = 23
k_cv24 = 24
k_cv25 = 25
k_maintenance_code = "cluster_version_too_old"
k_propose_metric = matrix.k_propose_appended_metric
k_report_prefix = "/v1/lineage/queries/"
k_purge_suffix = "/purge"
k_feedback_route = "/v1/feedback/episodes/reserve"
# 稳定、补齐前导零的机械 episode 身份；数值 attempt 才进入规范身份键。
k_feedback_episode_id = "robot-p2/batch-p2/attempt-000001"
k_feedback_raw = (b"P2 online feedback raw fixture\n" * 64)
k_feedback_raw_path = "raw/episode_000001.hdf5"
k_feedback_transfer_id = "transfer-p2-probe-0001"


# ---------------------------------------------------------------------------
# 纯函数（可单测，不启动服务）
# ---------------------------------------------------------------------------

def stable_report_body(js_page) -> dict:
    """去掉 GET 时动态重算的 overlay 时间，只比较固定报告正文。"""
    js_out = json.loads(json.dumps(js_page))
    js_overlay = js_out.get("availability_overlay")
    if isinstance(js_overlay, dict):
        js_overlay.pop("checked_at", None)
    return js_out


def stable_report_sha256(js_page) -> str:
    by_body = json.dumps(stable_report_body(js_page), ensure_ascii=False,
                         sort_keys=True, separators=(",", ":")).encode()
    return hashlib.sha256(by_body).hexdigest()


def refusal_ok(n_status: int, js_body, str_expected_code: str,
               n_expected_status: int | None = None) -> tuple[bool, str]:
    """混合拓扑拒绝：非 2xx、错误码精确匹配；可选状态码也要匹配。"""
    if 200 <= n_status <= 299:
        return False, f"被错误接受 status={n_status} body={js_body}"
    str_code = ""
    if isinstance(js_body, dict):
        str_code = (js_body.get("error") or {}).get("code", "")
    if str_code != str_expected_code:
        return False, (f"拒绝码不是 {str_expected_code}: status={n_status} "
                       f"code={str_code or '<none>'} body={js_body}")
    if n_expected_status is not None and n_status != n_expected_status:
        return False, (f"拒绝状态不是 {n_expected_status}: status={n_status} "
                       f"code={str_code}")
    return True, f"status={n_status} code={str_code}"


def append_split(n_before, n_after, n_auth_only):
    """把原始 propose 追加增量拆成认证 touch 与业务 append（不可读时返回 None）。"""
    if None in (n_before, n_after, n_auth_only):
        return None
    n_raw = int(n_after) - int(n_before)
    return {"raw": n_raw, "auth_touch": int(n_auth_only),
            "business": n_raw - int(n_auth_only)}


def claim_verdict(js_split, b_independent_no_state: bool) -> tuple[bool, str]:
    """cv25 混合拒绝判据：业务 append=0，或独立无状态证据。"""
    if js_split is not None:
        if js_split["business"] == 0:
            return True, f"业务 append=0（auth_touch={js_split['auth_touch']}）"
        return False, f"出现业务 append：{js_split}"
    if b_independent_no_state:
        return True, "计数不可读，但升级后首次预留是全新 pin（无混合残留）"
    return False, "既无精确 append 差值，也无独立无状态证据"


def feedback_fixture(by_raw: bytes = k_feedback_raw) -> dict:
    """与 `feedback_reservation.h::parseReservation` 对齐的预留请求。"""
    str_sha = hashlib.sha256(by_raw).hexdigest()
    return {
        "episode_id": k_feedback_episode_id,
        "robot_id": "robot-p2",
        "collection_batch_id": "batch-p2",
        "attempt_index": 1,
        "raw_sha256": str_sha,
        "size_bytes": len(by_raw),
        "raw_path": k_feedback_raw_path,
        "transfer_id": k_feedback_transfer_id,
        "tags": {"kind": "online_feedback_raw",
                 "online_feedback_episode_id": k_feedback_episode_id,
                 "online_feedback_raw_sha256": str_sha,
                 "transfer_id": k_feedback_transfer_id},
    }


def pin_matches(js_expected: dict, js_feedback: dict) -> tuple[bool, str]:
    """固定反馈 pin 必须逐项匹配已发布事实：包、版本、manifest 摘要、状态、claimed。"""
    for str_key in ("package_id", "version", "manifest_digest"):
        if not js_expected.get(str_key):
            return False, f"期望 pin 缺少 {str_key}"
        if js_feedback.get(str_key) != js_expected.get(str_key):
            return False, (f"{str_key} 变化：{js_feedback.get(str_key)!r} != "
                           f"{js_expected.get(str_key)!r}")
    if js_feedback.get("state") != "published":
        return False, f"state 不是 published：{js_feedback.get('state')!r}"
    if js_feedback.get("claimed") is not True:
        return False, f"重放未 claimed=true：{js_feedback.get('claimed')!r}"
    return True, ""


def conflict_ok(n_status: int, js_body,
                str_expected_code: str = "feedback_episode_conflict") -> tuple[bool, str]:
    """同 episode 身份不同字节必须 409 + feedback_episode_conflict。"""
    str_code = ""
    if isinstance(js_body, dict):
        str_code = (js_body.get("error") or {}).get("code", "")
    if n_status != 409:
        return False, f"状态不是 409：status={n_status} code={str_code or '<none>'}"
    if str_code != str_expected_code:
        return False, f"冲突码不是 {str_expected_code}：{str_code or '<none>'}"
    return True, f"status=409 code={str_code}"


# 旧 cv23 二进制启动时实际写的是 `engine.command_version_rejected`；去重/主线若改名
# `engine.command_version_incompatible`，按同一结构化字段接受。两者都不是文本猜测：
# 必须同时命中事件名、required_command_version 与 supported_command_version。
k_version_refusal_events = ("engine.command_version_incompatible",
                            "engine.command_version_rejected")


def version_refusal_evidence(v_events, n_required: int,
                             n_supported: int) -> dict:
    """在启动日志中精确匹配版本拒绝事件；不按 "version/watermark" 等宽泛词命中。"""
    v_events = v_events if isinstance(v_events, list) else []
    for js_event in v_events:
        if not isinstance(js_event, dict):
            continue
        str_name = str(js_event.get("event", ""))
        if str_name not in k_version_refusal_events:
            continue
        if (js_event.get("required_command_version") == n_required
                and js_event.get("supported_command_version") == n_supported):
            return {"observed": True, "event": str_name,
                    "required_command_version": n_required,
                    "supported_command_version": n_supported,
                    "phase": js_event.get("phase")}
    return {"observed": False,
            "accepted_events": list(k_version_refusal_events),
            "expected_required": n_required,
            "expected_supported": n_supported}


def sanitize_evidence(js_value, str_key: str = ""):
    """递归脱敏：令牌/密码/会话/Authorization 一律替换，不写进发布报告。"""
    v_secret_keys = ("token", "password", "authorization", "session_token",
                     "secret", "cookie", "credential")
    if isinstance(js_value, dict):
        map_out = {}
        for str_name, value in js_value.items():
            str_lower = str_name.lower()
            if any(str_secret in str_lower for str_secret in v_secret_keys):
                map_out[str_name] = "<redacted>"
            else:
                map_out[str_name] = sanitize_evidence(value, str_name)
        return map_out
    if isinstance(js_value, list):
        return [sanitize_evidence(value) for value in js_value]
    return js_value


def build_plan(js_contract: dict) -> list[dict]:
    """稳定的阶段顺序；完整模式与 baseline 模式共用。"""
    v_plan = [
        {"name": "all-old", "requires": ["old-bin"], "checks":
         ["cv23 广播", "管理员认证", "真实旧数据发布 + 报告"]},
        {"name": "mixed", "requires": ["old-bin", "new-bin"], "checks":
         ["旧 voter 在线", "新 Leader", "cv24 清理被拒（503）且无业务 append",
          "cv25 预留被拒（503）且无业务 append/无残留 pin"]},
        {"name": "all-new", "requires": ["new-bin"], "checks":
         ["cv24 清理接纳（410）", "cv25 预留接纳并发布固定 pin"]},
        {"name": "failover-restart", "requires": ["new-bin"], "checks":
         ["固定 pin 换主后不变", "整组重启后不变"]},
        {"name": "old-restart", "requires": ["old-bin", "new-bin"], "checks":
         ["旧二进制拒绝高于 cv23 的持久水位"]},
        {"name": "legacy-report", "requires": ["old-bin", "new-bin"], "checks":
         ["旧报告正文在新集群换主/重启后仍一致"]},
    ]
    if js_contract.get("mode") == "baseline-old":
        return v_plan[:1]
    return v_plan


def contract_missing(js_contract: dict) -> list[str]:
    v_missing: list[str] = []
    if js_contract.get("mode") == "full":
        for str_key, str_label in (("new_bin", "--new-bin"),
                                   ("feedback_route", "--feedback-route")):
            if not js_contract.get(str_key):
                v_missing.append(f"完整模式必须提供 {str_label}")
    return v_missing


# ---------------------------------------------------------------------------
# 现场辅助（复用 ProbeCluster；与 collection 探针同构但不共享状态）
# ---------------------------------------------------------------------------

def _require(b_condition, str_message: str) -> None:
    if not b_condition:
        raise AssertionError(str_message)


def _stage(js_evidence: dict, str_name: str, str_status: str,
           str_reason: str = "", **js_more) -> None:
    js_evidence.setdefault("stages", {})[str_name] = {
        "status": str_status, "reason": str_reason, **js_more}


def _import_tests(path_current: Path):
    str_tests = str(matrix.tests_dir())
    if str_tests not in sys.path:
        sys.path.insert(0, str_tests)
    for path_extra in (matrix.repo_root() / "python",
                       matrix.repo_root() / "worker"):
        if path_extra.is_dir() and str(path_extra) not in sys.path:
            sys.path.insert(0, str(path_extra))
    str_previous = os.environ.get("SP_TEST_SERVER_BIN")
    os.environ["SP_TEST_SERVER_BIN"] = str(path_current)
    try:
        import test_lineage_http as lineage_http  # noqa: PLC0415
        import sp_client.client as sp_client  # noqa: PLC0415
        import sp_client.manifest as sp_manifest  # noqa: PLC0415
    finally:
        if str_previous is None:
            os.environ.pop("SP_TEST_SERVER_BIN", None)
        else:
            os.environ["SP_TEST_SERVER_BIN"] = str_previous
    return SimpleNamespace(lineage_http=lineage_http,
                           StorageClient=sp_client.StorageClient,
                           build_manifest=sp_manifest.build_manifest)


def _server_view(js_cluster, str_node: str, path_root: Path, map_headers: dict):
    return SimpleNamespace(root=path_root,
                           endpoint=js_cluster.http_url(str_node, "").rstrip("/"),
                           project=matrix.k_project,
                           headers=map_headers)


def _sha_file(path_bin: Path) -> str:
    with Path(path_bin).open("rb") as h_file:
        return hashlib.file_digest(h_file, "sha256").hexdigest()


def _binary_report(path_bin: Path) -> dict:
    return {"path": str(path_bin), "sha256": _sha_file(path_bin),
            "mtime": int(Path(path_bin).stat().st_mtime)}


def _metric_int(js_cluster, str_node: str, str_metric: str):
    n_value = js_cluster.metric(str_node, str_metric)
    return int(n_value) if isinstance(n_value, float) else None


def _settled_gauge(js_cluster, str_node: str, str_gauge: str,
                   n_wait: float = 2.2):
    n_first = _metric_int(js_cluster, str_node, str_gauge)
    time.sleep(n_wait)
    n_second = _metric_int(js_cluster, str_node, str_gauge)
    v_values = [value for value in (n_first, n_second) if value is not None]
    return max(v_values) if v_values else None


def _wait_counter_quiescent(js_cluster, str_node: str, n_window: float = 1.5,
                            n_timeout: float = 45.0,
                            n_stable_required: int = 3):
    tp_deadline = time.monotonic() + n_timeout
    n_last = _metric_int(js_cluster, str_node, k_propose_metric)
    n_stable = 0
    while time.monotonic() < tp_deadline:
        time.sleep(n_window)
        n_now = _metric_int(js_cluster, str_node, k_propose_metric)
        if n_now is not None and n_now == n_last:
            n_stable += 1
            if n_stable >= n_stable_required:
                return n_now
        else:
            n_stable = 0
        n_last = n_now
    return n_last


def _login_on(js_cluster, str_node: str, n_timeout: float = 90.0) -> dict:
    tp_deadline = time.monotonic() + n_timeout
    while time.monotonic() < tp_deadline:
        n_status, js_login = js_cluster.request(
            str_node, "POST", "/v1/auth/login",
            {"username": matrix.k_admin, "password": matrix.k_password,
             "client": "program"}, timeout=10)
        if n_status == 200 and js_login.get("session_token"):
            map_auth = {"Authorization": "Bearer " + js_login["session_token"]}
            n_status, _ = js_cluster.request(
                str_node, "POST", "/v1/auth/project",
                {"project_id": matrix.k_project}, map_auth, timeout=10)
            if n_status == 200:
                return map_auth
        time.sleep(0.5)
    raise AssertionError(f"{str_node}: 管理员会话未建立")


def _wait_leader(js_cluster, v_nodes: list[str], n_timeout: float = 90.0) -> str:
    str_leader = js_cluster.wait_leader(v_nodes, n_timeout)
    _require(str_leader is not None, f"未选出唯一 Leader：{v_nodes}")
    return str_leader


def _membership(js_cluster, str_node: str) -> dict | None:
    smoke = js_cluster._smoke()
    # Membership 的 RequestHeader 带 CLUSTER_ID；现场用矩阵集群号，探针必须对齐，
    # 否则服务端按 Trailers-Only 拒绝（表现为“RPC 不可达”）。
    smoke.k_cluster_id = matrix.k_cluster_id
    by_res = js_cluster._rpc_unary(
        str_node, "/sp.rpc.ControlService/Membership", smoke.pb_membership(str_node))
    if by_res is None:
        return None
    js_report = smoke.pb_membership_nodes(by_res)
    js_report.setdefault("voters", [])
    js_report.setdefault("learners", [])
    js_report.setdefault("conf_index", 0)
    js_report.setdefault("committed_conf_index", 0)
    js_report.setdefault("term", 0)
    for n_field, n_wire, value in smoke.pb_parse(by_res):
        if n_wire == 0 and n_field == 1:
            js_report["term"] = value
        elif n_wire == 0 and n_field == 8:
            js_report["conf_index"] = value
        elif n_wire == 0 and n_field == 9:
            js_report["committed_conf_index"] = value
    return js_report


def voter_set_consensus(v_voter_sets) -> dict:
    """逐节点 voter 集必须完全相同；返回 (agree, consensus, union)。

    不能把各节点的 voter 取并集后当成“集群 voter 集”：某节点漏报/多报成员会被并集
    掩盖，混合升级的“旧 voter 仍在线”判据就会失真。
    """
    v_tuples = [tuple(sorted(set(v_set or []))) for v_set in v_voter_sets]
    b_agree = bool(v_tuples) and len(set(v_tuples)) == 1
    v_union = sorted({str_node for v_set in v_tuples for str_node in v_set})
    return {"agree": b_agree,
            "consensus": list(v_tuples[0]) if b_agree else [],
            "union": v_union}


def _membership_report(js_cluster, v_nodes: list[str]) -> dict:
    map_nodes = {}
    for str_node in v_nodes:
        if js_cluster.alive(str_node):
            map_nodes[str_node] = _membership(js_cluster, str_node)
    v_leaders = sorted({str((js_node or {}).get("leader_id", ""))
                        for js_node in map_nodes.values()
                        if (js_node or {}).get("leader_id")})
    # 每个节点各自报出的 voter 集必须逐节点完全一致；不能把各节点 voter 取并集后
    # 再当成“集群 voter 集”，否则某节点漏报/多报成员会被并集掩盖。
    map_voter_sets = {
        str_node: tuple(sorted(set((js_node or {}).get("voters") or [])))
        for str_node, js_node in map_nodes.items()
    }
    js_consensus = voter_set_consensus(list(map_voter_sets.values()))
    b_voters_agree = js_consensus["agree"]
    b_leaders_agree = (len(v_leaders) == 1
                       and all((js_node or {}).get("leader_id") == v_leaders[0]
                               for js_node in map_nodes.values()))
    return {"per_node": map_nodes, "leaders": v_leaders,
            "per_node_voters": {str_node: list(v_set)
                                for str_node, v_set in map_voter_sets.items()},
            "voters": (js_consensus["consensus"] if b_voters_agree
                       else js_consensus["union"]),
            "voters_agree": b_voters_agree,
            "agree": all(js_cluster.alive(node) for node in v_nodes)
            and len(map_nodes) == len(v_nodes)
            and b_leaders_agree and b_voters_agree}


def _wait_all_command_version(js_cluster, v_nodes: list[str], n_version: int,
                              n_timeout: float = 120.0) -> dict:
    tp_deadline = time.monotonic() + n_timeout
    while time.monotonic() < tp_deadline:
        map_report = {str_node: _membership(js_cluster, str_node)
                      for str_node in v_nodes if js_cluster.alive(str_node)}
        if (len(map_report) == len(v_nodes)
                and all(js_report is not None
                        and js_report.get("command_version") == n_version
                        for js_report in map_report.values())):
            return map_report
        time.sleep(0.5)
    raise AssertionError(
        f"节点未全部达到命令版本 {n_version}："
        + json.dumps({node: _membership(js_cluster, node) for node in v_nodes},
                     ensure_ascii=False))


def _swap_binary(js_cluster, str_node: str, path_bin: Path) -> None:
    js_cluster.stop(str_node)
    js_cluster.map_binary[str_node] = Path(path_bin)
    js_cluster.start(str_node)


def _stabilize_new_leader(js_cluster, str_keep_old: str,
                          n_timeout: float = 90.0) -> str:
    """若保留的旧 follower 成为 Leader，短暂停它换新 Leader 后立即重启。"""
    tp_deadline = time.monotonic() + n_timeout
    str_leader = _wait_leader(js_cluster, k_nodes)
    for _attempt in range(4):
        if str_leader != str_keep_old:
            return str_leader
        js_cluster.stop(str_keep_old)
        v_alive = [node for node in k_nodes if js_cluster.alive(node)]
        _require(js_cluster.wait_ready(v_alive, 60), "停旧节点后其余节点未就绪")
        str_leader = _wait_leader(js_cluster, v_alive)
        js_cluster.start(str_keep_old)
        _require(js_cluster.wait_ready(k_nodes, 90), "旧节点重启后未就绪")
        str_leader = _wait_leader(js_cluster, k_nodes)
        if time.monotonic() >= tp_deadline:
            break
    _require(str_leader != str_keep_old,
             "旧 voter 反复赢回领导权，混合在线现场不成立")
    return str_leader


def _wait_catchup(js_cluster, str_node: str, str_leader: str) -> None:
    n_commit = _metric_int(js_cluster, str_leader, "sp_raft_commit_index")
    _require(n_commit is not None, f"{str_leader}: 读不到 commit_index")
    tp_deadline = time.monotonic() + 90.0
    while time.monotonic() < tp_deadline:
        n_applied = _metric_int(js_cluster, str_node, "sp_raft_applied_index")
        if n_applied is not None and n_applied >= n_commit:
            return
        time.sleep(0.3)
    raise AssertionError(f"{str_node}: applied 未追到 {n_commit}")


def _wait_stable_leader_term(js_cluster, n_timeout: float = 120.0):
    """等同一 Leader 与同一 term 连续两次采样一致；返回 (leader, term)。"""
    tp_deadline = time.monotonic() + n_timeout
    str_last, n_last = None, None
    while time.monotonic() < tp_deadline:
        str_leader = _wait_leader(js_cluster, k_nodes)
        n_term = _metric_int(js_cluster, str_leader, "sp_raft_term")
        if (str_leader == str_last and n_term is not None
                and n_term == n_last):
            return str_leader, n_term
        str_last, n_last = str_leader, n_term
        time.sleep(0.7)
    raise AssertionError(
        f"Leader/term 未稳定：{str_last}/{n_last}")


def _raft_point(js_cluster, v_nodes: list[str]) -> dict:
    """一次采样各 voter 的 term/commit/applied/水位/本机追加计数。"""
    time.sleep(1.3)
    return {
        str_node: {
            "term": _metric_int(js_cluster, str_node, "sp_raft_term"),
            "commit_index": _metric_int(js_cluster, str_node, "sp_raft_commit_index"),
            "applied_index": _metric_int(js_cluster, str_node, "sp_raft_applied_index"),
            "watermark": _metric_int(js_cluster, str_node, "sp_commands_max_version"),
            "propose_appended": _metric_int(js_cluster, str_node, k_propose_metric),
        }
        for str_node in v_nodes
    }


def _leader_counter_delta(js_before: dict, js_after: dict,
                          str_leader: str) -> tuple[bool, str]:
    """只读实际 Leader 的本机追加计数；不跨副本相加，也不把认证 touch 当业务。"""
    n_before = (js_before.get(str_leader) or {}).get("propose_appended")
    n_after = (js_after.get(str_leader) or {}).get("propose_appended")
    if n_before is None or n_after is None:
        return False, f"{str_leader}: propose_appended 不可读 {n_before}->{n_after}"
    if n_after <= n_before:
        return False, f"{str_leader}: propose_appended 未前进 {n_before}->{n_after}"
    return True, f"{str_leader}: propose_appended {n_before}->{n_after}"


def _raft_point_advanced(js_before: dict, js_after: dict) -> tuple[bool, str]:
    """每个 voter 的 applied/commit 都必须前进（已提交事实，非本地计数器）。"""
    v_bad = []
    for str_node in sorted(js_before):
        js_old = js_before[str_node]
        js_new = js_after.get(str_node) or {}
        n_applied_old, n_applied_new = js_old.get("applied_index"), js_new.get("applied_index")
        n_commit_old, n_commit_new = js_old.get("commit_index"), js_new.get("commit_index")
        if None in (n_applied_old, n_applied_new, n_commit_old, n_commit_new):
            v_bad.append(f"{str_node}: 计数不可读 {js_old}->{js_new}")
        elif n_applied_new <= n_applied_old or n_commit_new <= n_commit_old:
            v_bad.append(f"{str_node}: applied {n_applied_old}->{n_applied_new} "
                         f"commit {n_commit_old}->{n_commit_new}")
    return (not v_bad), "; ".join(v_bad)


def _auth_only_delta(js_cluster, str_leader: str, map_headers: dict) -> int:
    """同 auth 的只读 GET 只应产生一帧会话 touch。"""
    n_before = _wait_counter_quiescent(js_cluster, str_leader)
    n_status, _ = js_cluster.request(
        str_leader, "GET", "/v1/lineage/capability", None, map_headers, timeout=15)
    _require(n_status == 200, f"认证只读 capability 失败 status={n_status}")
    n_after = _settled_gauge(js_cluster, str_leader, k_propose_metric)
    _require(n_before is not None and n_after is not None,
             "认证只读控制前后计数不可读")
    return int(n_after) - int(n_before)


# ---------------------------------------------------------------------------
# 真实旧数据
# ---------------------------------------------------------------------------

def _enable_lineage(js_cluster, str_leader: str, map_headers: dict) -> None:
    n_status, js_body = js_cluster.request(
        str_leader, "POST", "/v1/admin/features/lineage",
        {"enabled": True, "expected_revision": 0},
        {**map_headers, "Idempotency-Key": uuid.uuid4().hex}, timeout=30)
    _require(n_status == 200 and js_body.get("enabled") is True,
             f"启用血缘失败 status={n_status} {js_body}")


def _publish_and_reports(js_cluster, helpers, str_leader: str,
                         path_root: Path, map_headers: dict) -> dict:
    """真实发布一个固定包，并生成两份可区分报告。

    trace 与 impact 的固定根相同但方向不同，因此 query_id/正文必须不同；不能在同一秒
    用同一入口生成两份“报告”，否则会命中同一固定报告，后续“清理目标/保留旧报告”
    的判据会塌缩成一份。
    """
    server = _server_view(js_cluster, str_leader, path_root, map_headers)
    (str_pkg, n_version, str_digest,
     str_index_sha, str_manifest_sha) = helpers.lineage_http._publish_import_package(server)
    v_reports = []
    js_root = {"kind": "package", "id": str_pkg, "version": n_version,
               "digest": str_digest}
    for str_label, str_route in (("legacy", "/v1/lineage/trace"),
                                 ("purge-target", "/v1/lineage/impact")):
        str_key = f"p2-report-{str_label}-{uuid.uuid4().hex}"
        n_status, js_body = js_cluster.request(
            str_leader, "POST", str_route, {"root": js_root},
            {**map_headers, "Idempotency-Key": str_key}, timeout=60)
        _require(n_status == 200, f"{str_label} 报告创建失败 status={n_status} {js_body}")
        str_query = js_body.get("query_id", "")
        _require(len(str_query) == 32, f"{str_label} query_id 非法：{js_body}")
        n_get, js_get = js_cluster.request(
            str_leader, "GET", k_report_prefix + str_query, None, map_headers, timeout=30)
        _require(n_get == 200, f"{str_label} 报告读取失败 status={n_get} {js_get}")
        v_reports.append({"label": str_label, "route": str_route,
                          "query_id": str_query,
                          "revision": js_get.get("revision", 0),
                          "stable_sha256": stable_report_sha256(js_get)})
    _require(len({item["query_id"] for item in v_reports}) == 2,
             f"legacy 与 purge-target 命中同一固定报告：{v_reports}")
    return {"package_id": str_pkg, "version": n_version,
            "manifest_digest": str_digest, "index_sha256": str_index_sha,
            "manifest_sha256": str_manifest_sha, "reports": v_reports}


def _report_state(js_cluster, str_leader: str, str_query: str,
                  map_headers: dict) -> dict:
    n_status, js_body = js_cluster.request(
        str_leader, "GET", k_report_prefix + str_query, None, map_headers, timeout=30)
    js_out = {"status": n_status}
    if n_status == 200:
        js_out["stable_sha256"] = stable_report_sha256(js_body)
        js_out["revision"] = js_body.get("revision", 0)
    elif isinstance(js_body, dict):
        js_out["code"] = (js_body.get("error") or {}).get("code", "")
    return js_out


def _purge_report(js_cluster, str_leader: str, str_query: str, n_revision: int,
                  map_headers: dict, str_reason: str) -> tuple[int, dict]:
    return js_cluster.request(
        str_leader, "POST", k_report_prefix + str_query + k_purge_suffix,
        {"expected_revision": n_revision, "reason": str_reason},
        {**map_headers, "Idempotency-Key": uuid.uuid4().hex}, timeout=30)


def _reserve_feedback(js_cluster, str_leader: str, map_headers: dict,
                      str_route: str, js_body: dict) -> tuple[int, dict]:
    # 路由是权威幂等入口，不依赖 Idempotency-Key；仍带唯一键覆盖发布实现。
    return js_cluster.request(
        str_leader, "POST", str_route, js_body,
        {**map_headers, "Idempotency-Key": uuid.uuid4().hex}, timeout=30)


def _publish_reserved_pin(js_cluster, helpers, str_leader: str, path_root: Path,
                          map_headers: dict, js_pin: dict, js_fixture: dict,
                          str_route: str) -> dict:
    """按预留响应走普通上传 → set_manifest → publish，并核对已发布固定 pin。"""
    server = _server_view(js_cluster, str_leader, path_root, map_headers)
    path_tmp = Path(path_root) / "feedback-raw"
    path_tmp.mkdir(parents=True, exist_ok=True)
    path_raw = path_tmp / "episode_000001.hdf5"
    path_raw.write_bytes(k_feedback_raw)
    with helpers.StorageClient(
            server.endpoint,
            server.headers["Authorization"].split(" ", 1)[1],
            str_project=server.project) as client:
        obj_blob = client.upload_file(path_raw)
        js_manifest = helpers.build_manifest(
            [{"path": js_fixture["raw_path"], "role": "raw",
              "blob_id": obj_blob.str_blob_id}],
            opt_device="robot-p2", opt_task="batch-p2",
            opt_tags=dict(js_fixture["tags"]))
        res_manifest = client.set_manifest(
            js_pin["package_id"], js_pin["version"], js_manifest)
        client.publish_version(js_pin["package_id"], js_pin["version"],
                               res_manifest.str_manifest_digest)
    str_path_version = (f"/v1/packages/{js_pin['package_id']}"
                        f"/versions/{js_pin['version']}")
    n_ver, js_version = js_cluster.request(
        str_leader, "GET", str_path_version, None, map_headers, timeout=30)
    v_entries = (((js_version or {}).get("manifest") or {}).get("entries") or [])
    js_raw = next((entry for entry in v_entries
                   if isinstance(entry, dict) and entry.get("role") == "raw"), {})
    str_blob_id = js_raw.get("blob_id", "")
    n_blob, by_blob = (0, b"")
    if str_blob_id:
        n_blob, by_blob = js_cluster.request_raw(
            str_leader, "GET", "/v1/blobs/" + str_blob_id, None, map_headers,
            timeout=30)
    str_blob_sha = hashlib.sha256(by_blob).hexdigest() if n_blob == 200 else ""
    n_replay, js_replay = _reserve_feedback(
        js_cluster, str_leader, map_headers, str_route, js_fixture)
    js_check = {
        "version_get_status": n_ver,
        "version_state": (js_version or {}).get("state"),
        "version_manifest_digest": (js_version or {}).get("manifest_digest"),
        "expected_manifest_digest": res_manifest.str_manifest_digest,
        "raw_path": js_raw.get("path"),
        "raw_declared_sha256": js_raw.get("sha256"),
        "raw_declared_size": js_raw.get("size"),
        "blob_id": str_blob_id,
        "blob_get_status": n_blob,
        "blob_actual_sha256": str_blob_sha,
        "replay_status": n_replay,
        "replay": js_replay,
    }
    js_check["ok"] = bool(
        n_ver == 200
        and js_check["version_state"] == "PUBLISHED"
        and js_check["version_manifest_digest"] == js_check["expected_manifest_digest"]
        and js_check["raw_path"] == js_fixture["raw_path"]
        and js_check["raw_declared_sha256"] == js_fixture["raw_sha256"]
        and js_check["raw_declared_size"] == js_fixture["size_bytes"]
        and n_blob == 200
        and str_blob_sha == js_fixture["raw_sha256"]
        and n_replay == 200
        and (js_replay or {}).get("claimed") is True
        and (js_replay or {}).get("state") == "published"
        and (js_replay or {}).get("package_id") == js_pin["package_id"]
        and (js_replay or {}).get("version") == js_pin["version"]
        and (js_replay or {}).get("manifest_digest")
        == js_check["expected_manifest_digest"])
    return js_check


# ---------------------------------------------------------------------------
# 阶段
# ---------------------------------------------------------------------------

def stage_all_old(js_evidence: dict, js_cluster, helpers, path_root: Path) -> dict:
    _require(js_cluster.wait_ready(k_nodes, 120), "旧集群未就绪")
    _wait_leader(js_cluster, k_nodes)
    _wait_all_command_version(js_cluster, k_nodes, k_old_cv)
    # 换主/追版本期间 Leader 可能变化；测量与请求必须落在当前 Leader 上。
    str_leader = _wait_leader(js_cluster, k_nodes)
    map_headers = _login_on(js_cluster, str_leader)
    js_membership = _membership_report(js_cluster, k_nodes)
    _require(js_membership["agree"], f"旧集群成员视图不一致：{js_membership}")
    _require(sorted(js_membership["voters"]) == sorted(k_nodes),
             f"旧集群 voter 集异常：{js_membership}")
    _enable_lineage(js_cluster, str_leader, map_headers)
    js_data = _publish_and_reports(js_cluster, helpers, str_leader, path_root,
                                   map_headers)
    n_cap, js_capability = js_cluster.request(
        str_leader, "GET", "/v1/lineage/capability", None, map_headers, timeout=30)
    _require(n_cap == 200, f"血缘能力读取失败 status={n_cap}")
    js_evidence["all_old"] = {
        "leader": str_leader,
        "binaries": {node: _binary_report(js_cluster.map_binary[node])
                     for node in k_nodes},
        "membership": js_membership,
        "command_version": (js_membership["per_node"].get(str_leader) or {}).get(
            "command_version"),
        "lineage_command_version": js_capability.get("command_version"),
        "real_old_data": js_data,
    }
    _require(js_evidence["all_old"]["command_version"] == k_old_cv,
             f"旧二进制广播版本不是 cv{k_old_cv}：{js_evidence['all_old']}")
    _stage(js_evidence, "all-old", "settled", reports=js_data["reports"])
    return {"leader": str_leader, "headers": map_headers, "data": js_data}


def stage_mixed(js_evidence: dict, js_cluster, path_old: Path, path_new: Path,
                js_old: dict, js_contract: dict) -> dict:
    str_old_leader = js_old["leader"]
    v_old_followers = [node for node in k_nodes if node != str_old_leader]
    _require(len(v_old_followers) == 2, f"旧拓扑异常：{js_old}")
    str_keep_old = v_old_followers[0]
    str_roll_first = v_old_followers[1]

    _swap_binary(js_cluster, str_roll_first, path_new)
    _require(js_cluster.wait_ready(k_nodes, 120), "滚第一台新节点后未就绪")
    str_leader = _wait_leader(js_cluster, k_nodes)
    _wait_catchup(js_cluster, str_roll_first, str_leader)

    _swap_binary(js_cluster, str_old_leader, path_new)
    _require(js_cluster.wait_ready(k_nodes, 120), "滚旧 Leader 后未就绪")
    str_leader = _wait_leader(js_cluster, k_nodes)
    _wait_catchup(js_cluster, str_old_leader, str_leader)
    str_leader = _stabilize_new_leader(js_cluster, str_keep_old)
    _require(js_cluster.wait_ready(k_nodes, 120), "稳定新 Leader 后集群未就绪")
    str_leader = _wait_leader(js_cluster, k_nodes)
    _require(str_leader != str_keep_old, "混合在线 Leader 仍是旧节点")

    tp_deadline = time.monotonic() + 120.0
    js_stable = {}
    js_report = {}
    while time.monotonic() < tp_deadline:
        js_report = _membership_report(js_cluster, k_nodes)
        v_leaders = js_report.get("leaders") or []
        js_keep = (js_report.get("per_node") or {}).get(str_keep_old) or {}
        js_leader = ((js_report.get("per_node") or {}).get(v_leaders[0]) or {}
                     if len(v_leaders) == 1 else {})
        if (js_report.get("agree")
                and sorted(js_report.get("voters") or []) == sorted(k_nodes)
                and js_keep.get("command_version") == k_old_cv
                and len(v_leaders) == 1
                and v_leaders[0] != str_keep_old
                and (js_leader.get("command_version") or 0) >= k_cv24):
            time.sleep(0.6)
            js_again = _membership_report(js_cluster, k_nodes)
            if ((js_again.get("leaders") or []) == v_leaders
                    and (js_again.get("per_node") or {}).get(
                        str_keep_old, {}).get("command_version") == k_old_cv):
                js_stable = js_again
                break
        time.sleep(0.5)
    v_leaders = js_stable.get("leaders") or []
    _require(js_stable.get("agree")
             and sorted(js_stable.get("voters") or []) == sorted(k_nodes)
             and (js_stable.get("per_node") or {}).get(
                 str_keep_old, {}).get("command_version") == k_old_cv
             and len(v_leaders) == 1 and v_leaders[0] != str_keep_old
             and (js_stable.get("per_node") or {}).get(
                 v_leaders[0], {}).get("command_version") >= k_cv24,
             f"混合在线稳定成员集不成立：{js_stable or js_report}")
    str_leader = v_leaders[0]
    map_headers = _login_on(js_cluster, str_leader)

    v_reports = js_old["data"]["reports"]
    js_purge_target = next(item for item in v_reports
                           if item["label"] == "purge-target")
    js_legacy = next(item for item in v_reports if item["label"] == "legacy")
    js_legacy_before = _report_state(js_cluster, str_leader,
                                     js_legacy["query_id"], map_headers)
    n_auth_only = _auth_only_delta(js_cluster, str_leader, map_headers)
    _require(n_auth_only == 1,
             f"认证只读控制的 append 增量不是 +1：{n_auth_only}")

    # --- cv24 报告清理：混合在线必须 503 cluster_version_too_old 且不可见 ---
    n_before = _wait_counter_quiescent(js_cluster, str_leader)
    n_term_before = _settled_gauge(js_cluster, str_leader, "sp_raft_term")
    n_status, js_body = _purge_report(
        js_cluster, str_leader, js_purge_target["query_id"],
        js_purge_target.get("revision", 0), map_headers, "p2 upgrade probe")
    n_after = _settled_gauge(js_cluster, str_leader, k_propose_metric)
    n_term_after = _settled_gauge(js_cluster, str_leader, "sp_raft_term")
    js_split_purge = append_split(n_before, n_after, n_auth_only)
    b_purge_refused, str_purge_detail = refusal_ok(
        n_status, js_body, js_contract.get("maintenance_code", k_maintenance_code),
        503)
    js_after_purge = _report_state(js_cluster, str_leader,
                                   js_purge_target["query_id"], map_headers)

    # --- cv25 原始反馈预留：503、无业务 append、无残留 pin ---
    js_fixture = js_contract["feedback_fixture"]
    n_before_claim = _wait_counter_quiescent(js_cluster, str_leader)
    n_claim_status, js_claim_body = _reserve_feedback(
        js_cluster, str_leader, map_headers,
        js_contract.get("feedback_route", k_feedback_route), js_fixture)
    n_after_claim = _settled_gauge(js_cluster, str_leader, k_propose_metric)
    js_split_claim = append_split(n_before_claim, n_after_claim, n_auth_only)
    b_claim_refused, str_claim_detail = refusal_ok(
        n_claim_status, js_claim_body,
        js_contract.get("maintenance_code", k_maintenance_code), 503)
    b_independent_no_state = (n_claim_status == 503
                              and not (js_claim_body or {}).get("package_id"))
    b_claim_ok, str_claim_evidence = claim_verdict(
        js_split_claim, b_independent_no_state)

    js_mixed = {
        "voters": sorted(js_stable.get("voters") or []),
        "leader": str_leader,
        "leader_command_version": (js_stable["per_node"].get(str_leader) or {}).get(
            "command_version"),
        "old_member": str_keep_old,
        "old_member_online": js_cluster.alive(str_keep_old),
        "old_member_command_version": (js_stable["per_node"].get(
            str_keep_old) or {}).get("command_version"),
        "all_three_live": all(js_cluster.alive(node) for node in k_nodes),
        "purge": {
            "query_id": js_purge_target["query_id"],
            "status": n_status,
            "code": ((js_body.get("error") or {}).get("code", "")
                     if isinstance(js_body, dict) else ""),
            "refused": b_purge_refused,
            "detail": str_purge_detail,
            "append_split": js_split_purge,
            "report_after": js_after_purge,
            "report_still_visible": js_after_purge.get("status") == 200,
            "term_before": n_term_before,
            "term_after": n_term_after,
        },
        "claim": {
            "route": js_contract.get("feedback_route", k_feedback_route),
            "status": n_claim_status,
            "body_code": ((js_claim_body.get("error") or {}).get("code", "")
                          if isinstance(js_claim_body, dict) else ""),
            "body_claimed": (js_claim_body or {}).get("claimed"),
            "body_package_id": (js_claim_body or {}).get("package_id"),
            "refused": b_claim_refused,
            "detail": str_claim_detail,
            "append_split": js_split_claim,
            "no_business_effect": b_claim_ok,
            "evidence": str_claim_evidence,
        },
        "legacy_report_before": js_legacy_before,
    }
    js_evidence["mixed"] = js_mixed

    _require(b_purge_refused, f"混合 cv24 报告清理未被精确拒绝：{str_purge_detail}")
    _require(js_split_purge is not None and js_split_purge["business"] == 0,
             f"被拒 cv24 清理仍有业务 append：{js_split_purge}")
    _require(js_after_purge.get("status") == 200,
             f"被拒 cv24 清理改动了可见报告：{js_after_purge}")
    _require(n_term_before == n_term_after,
             f"混合清理期间 term 变化：{n_term_before}->{n_term_after}")
    _require(b_claim_refused, f"混合 cv25 预留未被精确拒绝：{str_claim_detail}")
    _require(b_claim_ok, f"混合 cv25 预留无精确无状态证据：{str_claim_evidence}")
    _require(all(js_cluster.alive(node) for node in k_nodes),
             "混合阶段结束时三节点未全部在线")
    _stage(js_evidence, "mixed", "settled")
    return {"leader": str_leader, "headers": map_headers}


def stage_all_new(js_evidence: dict, js_cluster, helpers, path_root: Path,
                  path_new: Path, js_new_version: int, js_old: dict,
                  js_contract: dict) -> dict:
    for str_node in k_nodes:
        if (not js_cluster.alive(str_node)
                or Path(js_cluster.map_binary[str_node]).resolve()
                != Path(path_new).resolve()):
            _swap_binary(js_cluster, str_node, path_new)
        else:
            js_cluster.map_binary[str_node] = path_new
    _require(js_cluster.wait_ready(k_nodes, 120), "全量升级后集群未就绪")
    _wait_leader(js_cluster, k_nodes)
    _wait_all_command_version(js_cluster, k_nodes, js_new_version)
    # 滚最后一台旧 voter 可能触发换主；等真实的 Leader/term 连续稳定后再测量。
    # 不能在“曾被选为 Leader”的节点上读本机 propose 计数：它会转发给新 Leader，
    # 本机计数保持 0（run 的 node-1 term3 -> node-2 term4 即此现场）。
    str_leader, n_term = _wait_stable_leader_term(js_cluster)
    map_headers = _login_on(js_cluster, str_leader)
    _require(_membership_report(js_cluster, k_nodes)["agree"],
             "全量升级后成员视图不一致")

    js_purge_target = next(item for item in js_old["data"]["reports"]
                           if item["label"] == "purge-target")
    js_legacy = next(item for item in js_old["data"]["reports"]
                     if item["label"] == "legacy")
    # 正例必须同时满足：逐 voter 的 applied/commit 真实前进、实际 Leader 本机
    # propose 计数前进（不跨副本求和、不把转发节点当 Leader）、以及 purge 后 cv24 /
    # reserve 后 cv25 的精确水位。二者互补，任一缺失都不算“已提交”。
    js_point_start = _raft_point(js_cluster, k_nodes)
    n_status, js_body = _purge_report(
        js_cluster, str_leader, js_purge_target["query_id"],
        js_purge_target.get("revision", 0), map_headers, "p2 upgrade probe")
    str_leader_purge, n_term_purge = _wait_stable_leader_term(js_cluster)
    b_wm24 = js_cluster.wait_watermark(k_nodes, k_cv24, 60.0)
    js_watermark_purge = js_cluster.watermark_report(k_nodes)
    js_point_purge = _raft_point(js_cluster, k_nodes)
    js_after_purge = _report_state(js_cluster, str_leader_purge,
                                   js_purge_target["query_id"], map_headers)
    js_legacy_now = _report_state(js_cluster, str_leader_purge,
                                  js_legacy["query_id"], map_headers)
    b_purge_advanced, str_purge_advanced = _raft_point_advanced(
        js_point_start, js_point_purge)
    b_purge_counter, str_purge_counter = _leader_counter_delta(
        js_point_start, js_point_purge, str_leader)
    b_purge_role_stable = (str_leader_purge == str_leader
                           and n_term_purge == n_term)
    _require(b_purge_role_stable,
             f"purge 期间 Leader/term 变化：{str_leader}/{n_term} -> "
             f"{str_leader_purge}/{n_term_purge}；按 role change 失败，不重试猜测")

    # cv25：首次预留必须全新（201/claimed=false），证明混合阶段没有残留 pin。
    js_fixture = js_contract["feedback_fixture"]
    n_claim_status, js_claim_body = _reserve_feedback(
        js_cluster, str_leader_purge, map_headers,
        js_contract.get("feedback_route", k_feedback_route), js_fixture)
    b_fresh = (n_claim_status == 201
               and (js_claim_body or {}).get("claimed") is False
               and (js_claim_body or {}).get("state") == "reserved")
    js_pin = {str_key: (js_claim_body or {}).get(str_key)
              for str_key in ("episode_id", "package_id", "version", "raw_path",
                              "raw_sha256", "size_bytes", "state", "claimed",
                              "manifest_digest")}
    js_publish = None
    if b_fresh:
        js_publish = _publish_reserved_pin(
            js_cluster, helpers, str_leader_purge, path_root, map_headers,
            js_claim_body, js_fixture,
            js_contract.get("feedback_route", k_feedback_route))
        js_pin["published_pin"] = js_publish
        # 预留响应里的 manifest_digest 在 reserved 阶段为 null；固定 pin 的权威摘要
        # 以发布后的版本为准，后续换主/重启必须逐项比对它。
        js_pin["manifest_digest"] = js_publish.get("version_manifest_digest")

    str_route = js_contract.get("feedback_route", k_feedback_route)
    _require(js_cluster.wait_ready(k_nodes, 120), "全量升级后节点未全部就绪")
    b_watermark = js_cluster.wait_watermark(k_nodes, k_cv25, 60.0)
    js_watermark = js_cluster.watermark_report(k_nodes)
    js_point_reserve = _raft_point(js_cluster, k_nodes)
    str_leader_reserve, n_term_reserve = _wait_stable_leader_term(js_cluster)
    b_reserve_advanced, str_reserve_advanced = _raft_point_advanced(
        js_point_purge, js_point_reserve)
    b_reserve_counter, str_reserve_counter = _leader_counter_delta(
        js_point_purge, js_point_reserve, str_leader)
    b_reserve_role_stable = (str_leader_reserve == str_leader
                             and n_term_reserve == n_term)
    js_term = {
        str_node: [js_point_start.get(str_node, {}).get("term"),
                   js_point_purge.get(str_node, {}).get("term"),
                   js_point_reserve.get(str_node, {}).get("term")]
        for str_node in k_nodes
    }
    js_evidence["all_new"] = {
        "leader": str_leader,
        "leader_after_purge": str_leader_purge,
        "leader_after_reserve": str_leader_reserve,
        "command_version": js_new_version,
        "ready_all": js_cluster.wait_ready(k_nodes, 5),
        "watermark": js_watermark,
        "term": js_term,
        "leader_term": {"start": n_term, "after_purge": n_term_purge,
                        "after_reserve": n_term_reserve},
        "role_stable": {"purge": b_purge_role_stable,
                        "reserve": b_reserve_role_stable},
        "raft_points": {"start": js_point_start,
                        "after_purge": js_point_purge,
                        "after_reserve": js_point_reserve},
        "purge": {"status": n_status,
                  "body_code": ((js_body.get("error") or {}).get("code", "")
                                if isinstance(js_body, dict) else ""),
                  "report_after": js_after_purge,
                  "watermark": js_watermark_purge,
                  "raft_advanced": b_purge_advanced,
                  "raft_detail": str_purge_advanced,
                  "leader_counter_ok": b_purge_counter,
                  "leader_counter_detail": str_purge_counter},
        "claim": {"route": str_route,
                  "status": n_claim_status,
                  "claimed": (js_claim_body or {}).get("claimed"),
                  "fresh": b_fresh,
                  "pin": js_pin,
                  "watermark": js_watermark,
                  "raft_advanced": b_reserve_advanced,
                  "raft_detail": str_reserve_advanced,
                  "leader_counter_ok": b_reserve_counter,
                  "leader_counter_detail": str_reserve_counter},
        "legacy_report_after": js_legacy_now,
    }
    _require(200 <= n_status <= 299,
             f"全量新节点拒绝 cv24 清理：status={n_status} {js_body}")
    _require(js_after_purge.get("status") == 410,
             f"cv24 清理未产生可见墓碑：{js_after_purge}")
    _require(b_wm24 and js_watermark_purge.get("all_equal")
             and js_watermark_purge.get("value") == k_cv24,
             f"purge 后各 voter 已应用水位不是恰好 cv{k_cv24}："
             f"{js_watermark_purge}")
    _require(b_purge_advanced,
             f"purge 后并非每个 voter 的 applied/commit 都前进："
             f"{str_purge_advanced}")
    _require(b_purge_counter,
             f"purge 后实际 Leader 的本机 propose 计数未前进：{str_purge_counter}")
    _require(b_fresh,
             f"cv25 首次预留不是全新 pin（疑似混合阶段残留）："
             f"status={n_claim_status} body={js_claim_body}")
    _require(b_watermark and js_watermark.get("all_equal")
             and js_watermark.get("value") == k_cv25,
             f"预留后各 voter 已应用水位不是恰好 cv{k_cv25}：{js_watermark}")
    _require(b_reserve_advanced,
             f"预留后并非每个 voter 的 applied/commit 都前进："
             f"{str_reserve_advanced}")
    _require(b_reserve_counter,
             f"预留后实际 Leader 的本机 propose 计数未前进：{str_reserve_counter}")
    _require(b_reserve_role_stable,
             f"预留期间 Leader/term 变化：{str_leader}/{n_term} -> "
             f"{str_leader_reserve}/{n_term_reserve}；按 role change 失败")
    _require(js_publish is not None and js_publish.get("ok") is True,
             f"预留 pin 未按普通发布路径落地或核对失败：{js_publish}")
    _require(str_leader_purge == str_leader and str_leader_reserve == str_leader,
             f"全量正例期间 Leader 变化：{str_leader}->{str_leader_purge}"
             f"->{str_leader_reserve}")
    _require(js_legacy_now.get("status") == 200
             and js_legacy_now.get("stable_sha256")
             == js_legacy["stable_sha256"],
             f"清理目标之外旧报告正文变化：{js_legacy_now}")
    _stage(js_evidence, "all-new", "settled")
    return {"leader": str_leader, "headers": map_headers, "pin": js_pin,
            "watermark": js_watermark}


def _restart_all(js_cluster) -> None:
    for str_node in k_nodes:
        js_cluster.stop(str_node)
    for str_node in k_nodes:
        js_cluster.start(str_node)
    _require(js_cluster.wait_ready(k_nodes, 180), "整组重启后集群未就绪")


def stage_failover_restart(js_evidence: dict, js_cluster, js_old: dict,
                           js_pin: dict, js_contract: dict) -> None:
    js_purge_target = next(item for item in js_old["data"]["reports"]
                           if item["label"] == "purge-target")
    js_legacy = next(item for item in js_old["data"]["reports"]
                     if item["label"] == "legacy")

    def _pins() -> dict:
        str_leader = _wait_leader(js_cluster, k_nodes)
        map_headers = _login_on(js_cluster, str_leader)
        n_status, js_body = _reserve_feedback(
            js_cluster, str_leader, map_headers,
            js_contract.get("feedback_route", k_feedback_route),
            js_contract["feedback_fixture"])
        return {
            "leader": str_leader,
            "legacy": _report_state(js_cluster, str_leader,
                                    js_legacy["query_id"], map_headers),
            "purged": _report_state(js_cluster, str_leader,
                                    js_purge_target["query_id"], map_headers),
            "feedback_status": n_status,
            "feedback": {str_key: (js_body or {}).get(str_key)
                         for str_key in ("episode_id", "package_id", "version",
                                         "state", "claimed", "manifest_digest")},
        }

    def _conflict_probe() -> dict:
        """换主/重启后：同身份不同原始字节必须 409 冲突，且原固定 pin 不变。"""
        str_leader = _wait_leader(js_cluster, k_nodes)
        map_headers = _login_on(js_cluster, str_leader)
        js_bad_fixture = feedback_fixture(b"p2-incompatible-raw-bytes")
        n_conflict, js_conflict = _reserve_feedback(
            js_cluster, str_leader, map_headers,
            js_contract.get("feedback_route", k_feedback_route), js_bad_fixture)
        n_replay, js_replay = _reserve_feedback(
            js_cluster, str_leader, map_headers,
            js_contract.get("feedback_route", k_feedback_route),
            js_contract["feedback_fixture"])
        return {
            "leader": str_leader,
            "incompatible_sha256": js_bad_fixture["raw_sha256"],
            "status": n_conflict,
            "body_code": ((js_conflict.get("error") or {}).get("code", "")
                          if isinstance(js_conflict, dict) else ""),
            "body_package_id": (js_conflict or {}).get("package_id"),
            "replay_status": n_replay,
            "replay": {str_key: (js_replay or {}).get(str_key)
                       for str_key in ("episode_id", "package_id", "version",
                                       "state", "claimed", "manifest_digest")},
        }

    js_before = _pins()
    _require(js_before["legacy"].get("status") == 200
             and js_before["legacy"].get("stable_sha256")
             == js_legacy["stable_sha256"], f"换主前旧报告已不一致：{js_before}")

    str_old_leader = js_before["leader"]
    v_survivors = [node for node in k_nodes if node != str_old_leader]
    js_cluster.stop(str_old_leader)
    _require(js_cluster.wait_ready(v_survivors, 120), "停 Leader 后存活节点未就绪")
    str_new_leader = _wait_leader(js_cluster, v_survivors)
    js_cluster.start(str_old_leader)
    _require(js_cluster.wait_ready(k_nodes, 180), "原 Leader 重启后集群未就绪")
    js_after_failover = _pins()
    js_conflict_failover = _conflict_probe()

    _restart_all(js_cluster)
    js_after_restart = _pins()
    js_conflict_restart = _conflict_probe()

    js_evidence["failover_restart"] = {
        "before": js_before,
        "new_leader": str_new_leader,
        "failover": js_after_failover,
        "after_restart": js_after_restart,
        "conflict_after_failover": js_conflict_failover,
        "conflict_after_restart": js_conflict_restart,
        "expected_pin": {str_key: js_pin.get(str_key)
                         for str_key in ("package_id", "version",
                                         "manifest_digest")},
    }
    _require(bool(js_pin.get("manifest_digest")),
             f"all-new 未记录已发布 manifest_digest：{js_pin.get('published_pin')}")
    for str_phase, js_pins in (("failover", js_after_failover),
                               ("restart", js_after_restart)):
        _require(js_pins["legacy"].get("status") == 200
                 and js_pins["legacy"].get("stable_sha256")
                 == js_legacy["stable_sha256"],
                 f"{str_phase} 后旧报告固定正文不成立：{js_pins}")
        _require(js_pins["purged"].get("status") == 410,
                 f"{str_phase} 后清理墓碑丢失：{js_pins}")
        _require(js_pins["feedback_status"] == 200,
                 f"{str_phase} 后反馈重放失败：{js_pins}")
        b_pin_ok, str_pin_detail = pin_matches(js_pin, js_pins["feedback"])
        _require(b_pin_ok,
                 f"{str_phase} 后反馈固定 pin（含 manifest_digest）变化："
                 f"{str_pin_detail} {js_pins}")
    for str_phase, js_conflict in (("failover", js_conflict_failover),
                                   ("restart", js_conflict_restart)):
        b_conflict_ok, str_conflict_detail = conflict_ok(
            js_conflict["status"], {"error": {"code": js_conflict["body_code"]}})
        _require(b_conflict_ok,
                 f"{str_phase} 后不同字节未得到 409 冲突：{js_conflict}")
        _require(not js_conflict.get("body_package_id"),
                 f"{str_phase} 后冲突请求泄漏了新包：{js_conflict}")
        _require(js_conflict["replay_status"] == 200,
                 f"{str_phase} 冲突后原 pin 重放失败：{js_conflict}")
        b_pin_ok, str_pin_detail = pin_matches(js_pin, js_conflict["replay"])
        _require(b_pin_ok,
                 f"{str_phase} 冲突后原固定 pin 变化：{str_pin_detail} {js_conflict}")
    _stage(js_evidence, "failover-restart", "settled")


def stage_old_restart(js_evidence: dict, js_cluster, path_old: Path,
                      js_all_new_watermark: dict) -> None:
    # 旧二进制必须面对**已经观测到的 cv25 全量水位**；不能只凭重启时刻的 >=24 采样。
    _require(js_all_new_watermark.get("all_equal")
             and js_all_new_watermark.get("value") == k_cv25,
             f"all-new 阶段未确认各 voter 恰好 cv{k_cv25}："
             f"{js_all_new_watermark}")
    # 重启/换主后水位由应用循环推进；先等各 voter 追平，不把即时采样当成停滞。
    js_cluster.wait_watermark(k_nodes, k_cv25, 60.0)
    js_watermark = js_cluster.watermark_report(k_nodes)
    _require(js_watermark.get("all_equal")
             and js_watermark.get("value") == k_cv25,
             f"重启前水位不是各 voter 恰好 cv{k_cv25}：{js_watermark}")
    str_victim = next(node for node in k_nodes
                      if node != _wait_leader(js_cluster, k_nodes))
    str_peer = next(node for node in k_nodes if node != str_victim)
    js_cluster.stop(str_victim)
    js_cluster.map_binary[str_victim] = Path(path_old)
    path_log = js_cluster.m_path_root / f"{str_victim}.log"
    n_offset = path_log.stat().st_size if path_log.exists() else 0
    js_cluster.start(str_victim)
    tp_deadline = time.monotonic() + 45.0
    b_refused = False
    while time.monotonic() < tp_deadline:
        if not js_cluster.alive(str_victim):
            b_refused = True
            break
        if js_cluster.ready(str_victim)[0] == 200:
            break
        time.sleep(0.5)
    v_events = []
    if path_log.exists():
        for by_line in path_log.read_bytes()[n_offset:].splitlines():
            try:
                js_event = json.loads(by_line.decode(errors="replace"))
            except ValueError:
                continue
            v_events.append(js_event)
    js_refusal = version_refusal_evidence(v_events, k_cv25, k_old_cv)
    js_evidence["old_restart"] = {
        "victim": str_victim,
        "watermark": js_watermark,
        "all_new_watermark": js_all_new_watermark,
        "binary": _binary_report(Path(path_old)),
        "refused": b_refused,
        "readiness": js_cluster.ready(str_victim)[0],
        "log_tail": v_events[-8:],
        "version_refusal": js_refusal,
        "watermark_refusal_observed": js_refusal["observed"],
    }
    _require(b_refused or js_cluster.ready(str_victim)[0] != 200,
             f"旧二进制在 cv>{k_old_cv} 水位上仍就绪：{js_evidence['old_restart']}")
    _require(js_refusal["observed"],
             f"旧二进制拒绝日志未命中结构化版本事件 "
             f"(required={k_cv25} supported={k_old_cv})："
             f"{js_evidence['old_restart']}")
    if js_cluster.alive(str_victim):
        js_cluster.stop(str_victim)
    js_cluster.map_binary[str_victim] = js_cluster.map_binary[str_peer]
    js_cluster.start(str_victim)
    _require(js_cluster.wait_ready(k_nodes, 120), "恢复新二进制后集群未就绪")
    _stage(js_evidence, "old-restart", "settled")


def stage_legacy_report(js_evidence: dict, js_cluster, js_old: dict) -> None:
    str_leader = _wait_leader(js_cluster, k_nodes)
    map_headers = _login_on(js_cluster, str_leader)
    js_legacy = next(item for item in js_old["data"]["reports"]
                     if item["label"] == "legacy")
    js_now = _report_state(js_cluster, str_leader, js_legacy["query_id"],
                           map_headers)
    js_evidence["legacy_report"] = {"query_id": js_legacy["query_id"],
                                    "expected_sha256": js_legacy["stable_sha256"],
                                    "observed": js_now}
    _require(js_now.get("status") == 200, f"旧报告在新集群不可读：{js_now}")
    _require(js_now.get("stable_sha256") == js_legacy["stable_sha256"],
             f"旧报告固定正文变化：{js_now}")
    _stage(js_evidence, "legacy-report", "settled")


# ---------------------------------------------------------------------------
# 编排
# ---------------------------------------------------------------------------

def _snapshot_env() -> dict:
    return {"SNAPSHOT_THRESHOLD": "100", "SNAPSHOT_MIN_INTERVAL_MS": "1000",
            "SNAPSHOT_SEND_FORMAT": "3"}


def _fresh_root(path_root: Path) -> Path:
    """创建缺失根或接受空目录；已有非空目录一律拒绝，绝不删除调用方数据。

    只允许探针使用全新/空目录：错误地把仓库子目录或任意已有目录传给 --root 时，
    必须 fail closed，而不是 rmtree 掉其中的用户/证据文件。
    """
    path_root = Path(path_root).resolve()
    if path_root in (Path("/"), Path.home(), matrix.repo_root()):
        raise RuntimeError(f"拒绝使用危险根目录：{path_root}")
    if path_root.exists():
        if not path_root.is_dir():
            raise RuntimeError(f"探针根必须是目录：{path_root}")
        if any(path_root.iterdir()):
            raise RuntimeError(
                f"拒绝在非空根目录上启动探针：{path_root}；请使用新目录或空目录，"
                f"探针不会删除已有内容")
    else:
        path_root.mkdir(parents=True, exist_ok=True)
    return path_root


def _probe_new_command_version(path_new: Path) -> int:
    """运行期实测候选广播版本：不读源码常量，避免与二进制不一致。

    必须用多节点现场：单节点启动不会监听 node RPC（Membership 不可达），这是
    本仓库运行时的既有形状，不是候选缺陷。三节点回环与正式探针同一配置。
    """
    path_root = Path(tempfile.mkdtemp(prefix="p2-version-"))
    js_cluster = matrix.ProbeCluster(
        path_root, {node: Path(path_new) for node in k_nodes}, k_nodes,
        b_seed_bootstrap=True)
    try:
        js_cluster.bootstrap_all()
        js_cluster.start_all()
        _require(js_cluster.wait_ready(k_nodes, 120), "候选版本探测集群未就绪")
        str_leader = _wait_leader(js_cluster, k_nodes)
        js_report = _membership_report(js_cluster, k_nodes)
        _require(js_report["agree"],
                 f"候选版本探测集群成员视图不一致：{js_report}")
        js_membership = js_report["per_node"].get(str_leader) or {}
        return int(js_membership.get("command_version", 0))
    finally:
        js_cluster.close()
        shutil.rmtree(path_root, ignore_errors=True)


def _contract_from_args(args: argparse.Namespace) -> dict:
    return {"mode": args.mode,
            "old_bin": args.old_bin or "",
            "new_bin": args.new_bin or "",
            "feedback_route": args.feedback_route or k_feedback_route,
            "maintenance_code": args.maintenance_code or k_maintenance_code,
            "feedback_fixture": feedback_fixture()}


def run_baseline_old(js_evidence: dict, args: argparse.Namespace) -> None:
    path_old = Path(args.old_bin).resolve()
    path_root = _fresh_root(Path(args.root))
    helpers = _import_tests(path_old)
    js_cluster = matrix.ProbeCluster(
        path_root, {node: path_old for node in k_nodes}, k_nodes,
        b_seed_bootstrap=True, map_extra_env=_snapshot_env())
    try:
        js_cluster.bootstrap_all()
        js_cluster.bootstrap_admin("node-1")
        js_cluster.start_all()
        stage_all_old(js_evidence, js_cluster, helpers, path_root)
    finally:
        js_cluster.close()


def run_full(js_evidence: dict, args: argparse.Namespace) -> None:
    path_old = Path(args.old_bin).resolve()
    path_new = Path(args.new_bin).resolve()
    path_root = _fresh_root(Path(args.root))
    helpers = _import_tests(path_new)
    js_contract = _contract_from_args(args)
    js_cluster = matrix.ProbeCluster(
        path_root, {node: path_old for node in k_nodes}, k_nodes,
        b_seed_bootstrap=True, map_extra_env=_snapshot_env())
    try:
        js_cluster.bootstrap_all()
        js_cluster.bootstrap_admin("node-1")
        js_cluster.start_all()

        js_old = stage_all_old(js_evidence, js_cluster, helpers, path_root)
        js_new_version = _probe_new_command_version(path_new)
        js_evidence["binaries"] = {"old": _binary_report(path_old),
                                   "new": _binary_report(path_new),
                                   "new_command_version": js_new_version}
        _require(js_new_version >= k_cv25,
                 f"候选新二进制最高版本 {js_new_version} 未覆盖 cv{k_cv25}")

        stage_mixed(js_evidence, js_cluster, path_old, path_new, js_old,
                    js_contract)
        js_new = stage_all_new(js_evidence, js_cluster, helpers, path_root,
                               path_new, js_new_version, js_old, js_contract)
        stage_failover_restart(js_evidence, js_cluster, js_old, js_new["pin"],
                               js_contract)
        stage_old_restart(js_evidence, js_cluster, path_old,
                          js_new["watermark"])
        stage_legacy_report(js_evidence, js_cluster, js_old)
    finally:
        js_cluster.close()


def parse_args(v_argv: list[str] | None = None) -> argparse.Namespace:
    obj = argparse.ArgumentParser(description="P2 cv24/cv25 三节点发布探针")
    obj.add_argument("--mode", choices=("plan", "baseline-old", "full"),
                     default="plan")
    obj.add_argument("--old-bin", default="")
    obj.add_argument("--new-bin", default="")
    obj.add_argument("--root", default="")
    obj.add_argument("--out", default="")
    obj.add_argument("--feedback-route", default=k_feedback_route)
    obj.add_argument("--maintenance-code", default=k_maintenance_code)
    obj.add_argument("--plan", action="store_true",
                     help="仅打印阶段计划（同 --mode plan）")
    return obj.parse_args(v_argv)


def main(v_argv: list[str] | None = None) -> int:
    args = parse_args(v_argv)
    if args.plan:
        args.mode = "plan"
    js_contract = _contract_from_args(args)
    if args.mode == "plan":
        print(json.dumps({"probe": k_probe, "plan": build_plan(js_contract),
                          "contract": {str_key: value for str_key, value in
                                       js_contract.items()
                                       if str_key != "feedback_fixture"}},
                         ensure_ascii=False, indent=2))
        return 0
    v_missing = contract_missing(js_contract)
    if args.mode == "baseline-old" and not args.old_bin:
        v_missing.append("baseline-old 必须提供 --old-bin")
    if not args.out:
        v_missing.append("必须提供 --out")
    if not args.root:
        v_missing.append("必须提供 --root")
    if v_missing:
        for str_missing in v_missing:
            print(f"错误：{str_missing}", file=sys.stderr)
        return 2
    js_evidence = {"probe": k_probe, "mode": args.mode,
                   "started_at": matrix.now_iso(),
                   "plan": build_plan(js_contract),
                   "contract": {str_key: value for str_key, value in
                                js_contract.items()
                                if str_key != "feedback_fixture"},
                   "fixture": feedback_fixture()}
    n_code = 0
    try:
        if args.mode == "baseline-old":
            run_baseline_old(js_evidence, args)
        else:
            run_full(js_evidence, args)
        js_evidence["passed"] = True
    except Exception as errorException:  # noqa: BLE001 - 失败必须写进产物
        js_evidence.update(passed=False,
                           error=f"{type(errorException).__name__}: {errorException}")
        n_code = 1
    js_evidence["finished_at"] = matrix.now_iso()
    js_evidence = sanitize_evidence(js_evidence)
    path_out = Path(args.out)
    path_out.parent.mkdir(parents=True, exist_ok=True)
    path_out.write_text(json.dumps(js_evidence, ensure_ascii=False, indent=2) + "\n",
                        encoding="utf-8")
    print(json.dumps({str_key: js_evidence.get(str_key)
                      for str_key in ("probe", "mode", "passed", "error")},
                     ensure_ascii=False))
    return n_code


if __name__ == "__main__":
    raise SystemExit(main())
