#!/usr/bin/env python3
"""P0 采集工作流 cv16 → cv22 的**真实发布探针**实现（由 upgrade_matrix 调用）。

设计边界：

- 真实二进制、真实三节点回环、真实 HTTP；所有节点根目录/端口都在独立 tmp 现场。
- 旧/新二进制身份、旧/新命令版本、基线提交都由调用方钉住并写进产物，不做回退猜测。
- 只观察**已提交**事实：逐节点 Membership RPC、`/metrics` 水位、停机 `inspect-state`、
  Leader 的日志事件与 proposal 计数。不把 capability/404/参数校验当成负向证据。
- 混合版本只构造**真实且可恢复**的中间态：2 台新 + 1 台旧（旧节点可能被停掉以让新
  节点取得领导权）。在 cv17+ 从未提交的前提下，旧节点随后换新二进制可以重放并入列；
  不伪造“旧节点已重开 cv22 状态后再回列”的假状态。
- 快照安装只在 victim **首次回执/AL 写入之前**冻结时使用；安装证据 = Leader 收到
  InstallSnapshot 成功应答 + victim 离线边界严格低于源导出边界 + victim 本地
  `snapshot_index/snapshot_term/last_applied`；事件本身没有 term，不能读应答 term。
- 回执/AL 恰好一次：固定 origin/artifact，新 Idempotency-Key 重放仍返回同一
  `record_seq`，AL qualified_count 保持 1，只新增一条 recollection 记录。
- 输出在写盘前统一脱敏；失败/阻塞阶段如实记录，不静默跳过。
"""

from __future__ import annotations

import hashlib
import json
import os
import shutil
import sys
import time
import uuid
from pathlib import Path
from types import SimpleNamespace

import upgrade_matrix as matrix

k_collection_route = "/v1/collection-tasks"


# ---------------------------------------------------------------------------
# 测试夹具导入（只复用已实证的真实 HTTP 流程，不启动 pytest 服务）
# ---------------------------------------------------------------------------

def _import_tests(path_current: Path):
    """把 python/tests 加入 sys.path，并让 sp_server 的模块级门控看到当前二进制。"""
    str_tests = str(matrix.tests_dir())
    if str_tests not in sys.path:
        sys.path.insert(0, str_tests)
    for path_extra in (matrix.repo_root() / "python", matrix.repo_root() / "worker"):
        if path_extra.is_dir() and str(path_extra) not in sys.path:
            sys.path.insert(0, str(path_extra))
    str_previous = os.environ.get("SP_TEST_SERVER_BIN")
    os.environ["SP_TEST_SERVER_BIN"] = str(path_current)
    try:
        import test_collection_attribution as attribution  # noqa: PLC0415
        import test_collection_handover as handover  # noqa: PLC0415
        import test_collection_plan_feedback as plan_feedback  # noqa: PLC0415
        import test_collection_revisions as revisions  # noqa: PLC0415
        import test_collection_tasks as tasks  # noqa: PLC0415
        import sp_client.client as sp_client  # noqa: PLC0415
    finally:
        if str_previous is None:
            os.environ.pop("SP_TEST_SERVER_BIN", None)
        else:
            os.environ["SP_TEST_SERVER_BIN"] = str_previous
    return SimpleNamespace(attribution=attribution, handover=handover,
                           plan_feedback=plan_feedback, revisions=revisions,
                           tasks=tasks, StorageClient=sp_client.StorageClient)


def _server_view(js_cluster, str_node: str, path_root: Path, map_headers: dict,
                 str_label: str) -> SimpleNamespace:
    obj = SimpleNamespace(root=path_root,
                          endpoint=js_cluster.http_url(str_node, "").rstrip("/"),
                          project=matrix.k_project, token=matrix.k_token,
                          label=str_label)
    obj.headers = map_headers
    obj.reader = map_headers
    obj.other = map_headers
    return obj


def _client(helpers, server):
    return helpers.StorageClient(server.endpoint, server.token,
                                 str_project=server.project,
                                 path_state_dir=server.root / ("client-" + uuid.uuid4().hex))


# ---------------------------------------------------------------------------
# 通用证据
# ---------------------------------------------------------------------------

def _stage(js_evidence: dict, str_name: str, str_status: str, str_reason: str = "",
           **js_more) -> None:
    js_evidence.setdefault("stages", {})[str_name] = {
        "status": str_status, "reason": str_reason, **js_more}


def _require(b_condition, str_message: str) -> None:
    if not b_condition:
        raise AssertionError(str_message)


def _sha_file(path_bin: Path) -> str:
    with Path(path_bin).open("rb") as h_file:
        return hashlib.file_digest(h_file, "sha256").hexdigest()


def _node_binary(js_cluster, str_node: str) -> dict:
    return matrix.binary_identity(js_cluster.map_binary[str_node])


def _smoke_for(js_cluster):
    """复用 cluster_membership_smoke 的 h2c/protobuf 工具，但把 CLUSTER_ID 对齐本现场。"""
    smoke = js_cluster._smoke()
    smoke.k_cluster_id = matrix.k_cluster_id
    return smoke


def _membership_or_none(js_cluster, str_node: str):
    smoke = _smoke_for(js_cluster)
    by_res = js_cluster._rpc_unary(
        str_node, "/sp.rpc.ControlService/Membership", smoke.pb_membership(str_node))
    if by_res is None:
        return None
    js_report = smoke.pb_membership_nodes(by_res)
    # proto3 默认值：未发生配置变更时 8/9 合法省略，按 0 解释。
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


def _membership(js_cluster, str_node: str) -> dict:
    """真实 Membership RPC：除 voters/leader/cv 外还解析 conf/committed 索引。"""
    js_report = _membership_or_none(js_cluster, str_node)
    _require(js_report is not None, f"{str_node}: Membership RPC 不可达")
    return js_report


def _wait_ready(js_cluster, v_nodes: list[str], n_timeout: float = 180.0) -> None:
    _require(js_cluster.wait_ready(v_nodes, n_timeout),
             f"节点未就绪：{[(node, js_cluster.ready(node)) for node in v_nodes]}")


def _wait_leader(js_cluster, v_nodes: list[str], n_timeout: float = 90.0) -> str:
    str_leader = js_cluster.wait_leader(v_nodes, n_timeout)
    _require(str_leader is not None, f"未选出唯一 Leader：{v_nodes}")
    return str_leader


def _wait_stable_leader(js_cluster, n_timeout: float = 120.0) -> str:
    """等同一 Leader 与同一 sp_raft_term 连续两次采样一致。"""
    tp_deadline = time.monotonic() + n_timeout
    str_last_leader = ""
    n_last_term = None
    while time.monotonic() < tp_deadline:
        str_leader = _wait_leader(js_cluster, matrix.k_nodes)
        n_term = _metric_counter(js_cluster, str_leader, "sp_raft_term")
        if n_term is not None and str_leader == str_last_leader and n_term == n_last_term:
            return str_leader
        str_last_leader, n_last_term = str_leader, n_term
        time.sleep(0.6)
    raise AssertionError(f"Leader/term 未稳定：{str_last_leader}/{n_last_term}")


def _wait_applied(js_cluster, str_node: str, n_target: int,
                  n_timeout: float = 90.0) -> None:
    tp_deadline = time.monotonic() + n_timeout
    while time.monotonic() < tp_deadline:
        n_applied = _metric_counter(js_cluster, str_node, "sp_raft_applied_index")
        if n_applied is not None and n_applied >= n_target:
            return
        time.sleep(0.3)
    raise AssertionError(f"{str_node}: applied 未追到 {n_target}："
                         f"{_metric_counter(js_cluster, str_node, 'sp_raft_applied_index')}")


def _swap_binary(js_cluster, str_node: str, path_bin: Path,
                 map_node_extra: dict | None = None) -> None:
    js_cluster.stop(str_node)
    js_cluster.map_binary[str_node] = Path(path_bin)
    if map_node_extra:
        js_cluster.m_map_node_extra[str_node] = dict(map_node_extra)
    js_cluster.start(str_node)


def _wait_all_command_version(js_cluster, v_nodes: list[str], n_version: int,
                              n_timeout: float = 120.0) -> None:
    tp_deadline = time.monotonic() + n_timeout
    while time.monotonic() < tp_deadline:
        map_report = {str_node: _membership_or_none(js_cluster, str_node)
                      for str_node in v_nodes if js_cluster.alive(str_node)}
        if (len(map_report) == len(v_nodes)
                and all(js_report is not None
                        and js_report.get("command_version") == n_version
                        for js_report in map_report.values())):
            return
        time.sleep(0.5)
    raise AssertionError(f"节点未全部达到命令版本 {n_version}："
                         + json.dumps({node: _membership_or_none(js_cluster, node)
                                       for node in v_nodes}, ensure_ascii=False))


def _watermark(js_cluster, v_nodes: list[str]) -> dict:
    return js_cluster.watermark_report(v_nodes)


def _node_identity_report(js_cluster, v_nodes: list[str]) -> dict:
    map_nodes = {}
    for str_node in v_nodes:
        js_identity = _node_binary(js_cluster, str_node)
        js_membership = _membership(js_cluster, str_node)
        map_nodes[str_node] = {
            "binary_sha256": js_identity["sha256"],
            "binary_path": js_identity["path"],
            "command_version": js_membership.get("command_version", 0),
            "watermark": matrix._as_int(
                js_cluster.metric(str_node, "sp_commands_max_version")),
            "membership": js_membership,
        }
    return map_nodes


def _membership_report(js_cluster, v_nodes: list[str]) -> dict:
    map_report = {}
    for str_node in v_nodes:
        js_report = _membership(js_cluster, str_node)
        map_report[str_node] = {
            "voters": list(js_report.get("voters") or []),
            "learners": list(js_report.get("learners") or []),
            "leader_id": js_report.get("leader_id", ""),
            "command_version": js_report.get("command_version", 0),
            "conf_index": js_report.get("conf_index", 0),
            "committed_conf_index": js_report.get("committed_conf_index", 0),
        }
    v_voters = [tuple(sorted(js_report["voters"])) for js_report in map_report.values()]
    v_learners = [tuple(sorted(js_report["learners"])) for js_report in map_report.values()]
    v_conf = [js_report.get("conf_index") for js_report in map_report.values()]
    v_committed = [js_report.get("committed_conf_index")
                   for js_report in map_report.values()]
    return {"per_node": map_report,
            "voters": list(v_voters[0]) if v_voters else [],
            "learners": list(v_learners[0]) if v_learners else [],
            "conf_index": v_conf[0] if v_conf else None,
            "committed_conf_index": v_committed[0] if v_committed else None,
            "agree": (bool(v_voters) and len(set(v_voters)) == 1
                      and len(set(v_learners)) == 1),
            "leaders": sorted({js_report.get("leader_id", "")
                               for js_report in map_report.values()})}


def _all_log_events(js_cluster, str_node: str) -> list[dict]:
    return _events_since(js_cluster, str_node, 0)


def _latest_export_after(js_cluster, str_node: str, n_commit_floor: int):
    """该节点日志历史中 index 严格大于回执提交的最新快照导出事件。"""
    js_best = None
    for js_event in _all_log_events(js_cluster, str_node):
        if js_event.get("event") not in matrix.k_snapshot_export_events:
            continue
        n_index = js_event.get("index")
        n_term = js_event.get("term")
        if (not isinstance(n_index, int) or not isinstance(n_term, int)
                or n_index <= n_commit_floor or n_term <= 0):
            continue
        if js_best is None or n_index > js_best["index"]:
            js_best = js_event
    return js_best


def _log_offset(js_cluster, str_node: str) -> int:
    path_log = js_cluster.m_path_root / f"{str_node}.log"
    return path_log.stat().st_size if path_log.exists() else 0


def _events_since(js_cluster, str_node: str, n_offset: int) -> list[dict]:
    path_log = js_cluster.m_path_root / f"{str_node}.log"
    if not path_log.exists():
        return []
    by_new = path_log.read_bytes()[n_offset:]
    v_events = []
    for by_line in by_new.splitlines():
        str_line = by_line.decode(errors="replace").strip()
        if not str_line.startswith("{"):
            continue
        try:
            js_event = json.loads(str_line)
        except json.JSONDecodeError:
            continue
        if isinstance(js_event, dict):
            v_events.append(js_event)
    return v_events


def _metric_counter(js_cluster, str_node: str, str_metric: str):
    n_value = js_cluster.metric(str_node, str_metric)
    return int(n_value) if isinstance(n_value, float) else None


def _settled_gauge(js_cluster, str_node: str, str_gauge: str, n_wait: float = 2.2):
    """度量由网关刷新循环维护；跨一个刷新窗口取两次较大值，避免读到陈旧 ≥。"""
    n_first = _metric_counter(js_cluster, str_node, str_gauge)
    time.sleep(n_wait)
    n_second = _metric_counter(js_cluster, str_node, str_gauge)
    v_values = [value for value in (n_first, n_second) if value is not None]
    return max(v_values) if v_values else None


def _wait_counter_quiescent(js_cluster, str_node: str, n_window: float = 2.0,
                            n_timeout: float = 30.0, n_stable_required: int = 2):
    """等 proposal 计数连续多个窗口不再变化，排除换主 no-op/后台维护 append。"""
    tp_deadline = time.monotonic() + n_timeout
    n_last = _metric_counter(js_cluster, str_node, matrix.k_propose_appended_metric)
    n_stable = 0
    while time.monotonic() < tp_deadline:
        time.sleep(n_window)
        n_now = _metric_counter(js_cluster, str_node, matrix.k_propose_appended_metric)
        if n_now is not None and n_now == n_last:
            n_stable += 1
            if n_stable >= n_stable_required:
                return n_now
        else:
            n_stable = 0
        n_last = n_now
    return n_last


# ---------------------------------------------------------------------------
# 准备：旧集群 + AL 计划（cv16 可执行）
# ---------------------------------------------------------------------------

def _enable_quality_workflow(js_cluster, str_leader: str, map_headers: dict) -> None:
    n_status, js_body = js_cluster.request(
        str_leader, "POST", "/v1/admin/features/quality-workflow", {},
        {**map_headers, "Idempotency-Key": uuid.uuid4().hex}, timeout=30)
    _require(n_status == 200 and js_body.get("enabled") is True,
             f"启用 cv=7 命令失败 status={n_status} {js_body}")


def _login_on(js_cluster, str_node: str, n_timeout: float = 60.0) -> dict:
    """在**指定节点**建立管理员会话并选择项目，避免跨节点会话项目视图未就绪。"""
    tp_deadline = time.monotonic() + n_timeout
    while time.monotonic() < tp_deadline:
        n_status, js_login = js_cluster.request(
            str_node, "POST", "/v1/auth/login",
            {"username": matrix.k_admin, "password": matrix.k_password,
             "client": "program"}, timeout=10)
        if n_status == 200 and js_login.get("session_token"):
            map_auth = {"Authorization": "Bearer " + js_login["session_token"]}
            n_status, js_select = js_cluster.request(
                str_node, "POST", "/v1/auth/project",
                {"project_id": matrix.k_project}, map_auth, timeout=10)
            if n_status == 200:
                return map_auth
        time.sleep(0.5)
    raise AssertionError(f"{str_node}: 管理员会话未建立（bootstrap-user 未提交或登录被拒）")


def _create_label(js_cluster, str_leader: str, map_headers: dict) -> str:
    n_status, js_body = js_cluster.request(
        str_leader, "PUT", "/v1/annotation-labels",
        {"expected_revision": 0,
         "labels": [{"name": "抓住", "color": "#123456", "active": True}]},
        map_headers, timeout=30)
    _require(n_status == 200 and js_body.get("labels"),
             f"创建标注标签失败 status={n_status} {js_body}")
    return js_body["labels"][0]["label_id"]


def _prepare_plan_on_cv16(helpers, server, path_root: Path):
    """在 cv16 旧集群创建并确认 AL 计划；**不读取新才有 plan_ref 字段**。"""
    js_pf = helpers.plan_feedback
    with _client(helpers, server) as client:
        artifacts = js_pf._fixture_evidence(client, path_root / "al-bundles")
        report = js_pf._al_write(
            server, "feedback", "feedback",
            {"artifact": artifacts["evaluation-feedback.json"],
             "review_reason": "核对固定数据范围、模型与指标口径"}, 201)
        inventory = js_pf._al_write(
            server, "inventories", "inventory",
            {"artifact": artifacts["inventory.json"],
             "review_reason": "核对采集来源、训练消费清单及验证隔离"}, 201)
        group = {"task_id": "pick_cup", "scene_id": "table_01",
                 "assessment": {"kind": "weak", "reason": "核对当前场景关节误差"},
                 "priority_order": 1, "annotation_quota": 0,
                 "recollection_target": 1}
        payload = {"expected_revision": 0,
                   "inventory_id": inventory["inventory_id"],
                   "feedback_refs": [{"feedback_id": report["feedback_id"],
                                      "revision": report["revision"]}],
                   "groups": [group]}
        draft = js_pf._al_write(server, "plans", "plan", payload, 201)
        confirmed = js_pf._al_write(
            server, f"plans/{draft['plan_id']}/confirm", "confirm",
            {"expected_revision": 1, "reason": "核对名单及固定条目，线下交接"}, 200)
        return draft["plan_id"], payload, confirmed["confirmation"]["at"]


def _plan_ref_on_new_leader(helpers, server, str_plan_id: str) -> dict:
    """升级后由新 Leader 的 GET 投影取回精确 plan_ref（旧 cv16 没有该字段）。"""
    js_projection = helpers.plan_feedback._plan(
        server.endpoint, server.headers, str_plan_id, 1)
    js_ref = js_projection.get("plan_ref")
    _require(isinstance(js_ref, dict)
             and js_ref.get("plan_id") == str_plan_id
             and int(js_ref.get("revision", 0)) > 0
             and isinstance(js_ref.get("sha256"), str)
             and len(js_ref["sha256"]) == 64,
             f"新 Leader 未返回精确 plan_ref：{js_projection}")
    return js_ref


# ---------------------------------------------------------------------------
# 阶段：all-old-cv16
# ---------------------------------------------------------------------------

def stage_all_old(js_evidence: dict, js_cluster, helpers, path_root: Path) -> tuple:
    js_cluster.bootstrap_all()
    js_cluster.bootstrap_admin("node-1")
    js_cluster.start_all()
    _wait_ready(js_cluster, matrix.k_nodes)
    str_leader = _wait_leader(js_cluster, matrix.k_nodes)
    _wait_all_command_version(js_cluster, matrix.k_nodes, matrix.k_collection_old_cv)
    map_headers = _login_on(js_cluster, str_leader)
    _enable_quality_workflow(js_cluster, str_leader, map_headers)
    _require(js_cluster.wait_watermark(matrix.k_nodes, matrix.k_quality_workflow_cv, 90),
             f"旧集群 cv=7 水位未收敛：{_watermark(js_cluster, matrix.k_nodes)}")
    str_label = _create_label(js_cluster, str_leader, map_headers)
    server = _server_view(js_cluster, str_leader, path_root, map_headers, str_label)
    str_plan_id, _plan_payload, str_confirmed_at = _prepare_plan_on_cv16(
        helpers, server, path_root)
    # 计划准备会推进/分散各节点已应用水位；等一次全等再取身份证据。
    _require(js_cluster.wait_watermark(matrix.k_nodes, 1, 90),
             f"旧集群水位未收敛：{_watermark(js_cluster, matrix.k_nodes)}")
    map_nodes = _node_identity_report(js_cluster, matrix.k_nodes)
    v_watermarks = [js_node.get("watermark") for js_node in map_nodes.values()]
    js_report = _membership_report(js_cluster, matrix.k_nodes)
    js_evidence["old_cluster"] = {
        "nodes": map_nodes,
        "membership_agree": bool(js_report["agree"]),
        "leader": str_leader,
        "watermark_all_equal": (None not in v_watermarks and len(set(v_watermarks)) == 1),
        "plan": {"plan_id": str_plan_id, "revision": 1,
                 "confirmed_at": str_confirmed_at,
                 "plan_ref_deferred_to_new_leader": True},
    }
    _require(bool(js_report["agree"]), f"旧集群成员视图不一致：{js_report}")
    _require(all(js_node["command_version"] == matrix.k_collection_old_cv
                 for js_node in map_nodes.values()),
             f"旧集群命令版本不是 {matrix.k_collection_old_cv}：{map_nodes}")
    _stage(js_evidence, "all-old-cv16", "settled")
    return (server, map_headers, str_leader, str_label, str_plan_id,
            str_confirmed_at)


# ---------------------------------------------------------------------------
# 阶段：mixed-cv17-rejected
# ---------------------------------------------------------------------------

def _wait_catchup(js_cluster, str_node: str, str_leader: str) -> None:
    """等节点真实追平 Leader 的提交索引；不写业务来“证明”追平。"""
    n_commit = _settled_gauge(js_cluster, str_leader, "sp_raft_commit_index")
    _require(n_commit is not None, f"{str_leader}: 读不到 commit_index")
    _wait_applied(js_cluster, str_node, n_commit)


def _stabilize_new_leader(js_cluster, str_keep_old: str) -> str:
    """若保留的旧 follower 成为 Leader，短暂停它以选出新 Leader，随后立即重启。

    停机窗口内不提交任何 cv>=5 写入（不绕过全票版本门控），也不重启无关节点。
    """
    str_leader = _wait_leader(js_cluster, matrix.k_nodes)
    for _attempt in range(3):
        if str_leader != str_keep_old:
            return str_leader
        js_cluster.stop(str_keep_old)
        v_alive = [node for node in matrix.k_nodes if js_cluster.alive(node)]
        _wait_ready(js_cluster, v_alive)
        str_leader = _wait_leader(js_cluster, v_alive)
        js_cluster.start(str_keep_old)
        _wait_ready(js_cluster, matrix.k_nodes)
        str_leader = _wait_leader(js_cluster, matrix.k_nodes)
    _require(str_leader != str_keep_old,
             "保留的旧 cv16 follower 反复赢回领导权，混合在线现场不成立")
    return str_leader


def _wait_collection_capability(js_cluster, path_root: Path, str_label: str,
                                str_key: str, n_timeout: float = 90.0):
    """在**当前 Leader** 上等该能力为 true，并返回 Leader/会话/视图。

    capability 的 cv>=20 分支在 Leader 上按 peer 版本表判定；follower 只有本地
    已应用水位，可能在 cv19 后仍对 cv20 返回 false。因此必须重新定位 Leader，
    不能复用可能已降级的旧 endpoint。
    """
    tp_deadline = time.monotonic() + n_timeout
    js_body = {}
    while time.monotonic() < tp_deadline:
        str_leader = _wait_leader(js_cluster, matrix.k_nodes)
        map_headers = _login_on(js_cluster, str_leader)
        n_status, js_body = js_cluster.request(
            str_leader, "GET", "/v1/collection-tasks/capability", None,
            map_headers, timeout=15)
        if n_status == 200 and js_body.get(str_key) is True:
            return (str_leader, map_headers,
                    _server_view(js_cluster, str_leader, path_root, map_headers,
                                 str_label))
        time.sleep(0.5)
    raise AssertionError(f"采集能力 {str_key} 未在 {n_timeout:g}s 内刷新为 true："
                         f"{js_body}")


def _collection_listing(js_cluster, str_leader: str, map_headers: dict) -> dict:
    n_status, js_body = js_cluster.request(
        str_leader, "GET", "/v1/collection-tasks", None, map_headers, timeout=30)
    if n_status != 200:
        _sess_status, js_session = js_cluster.request(
            str_leader, "GET", "/v1/auth/session", None, map_headers, timeout=10)
        _require(False, f"采集任务列表读取失败 status={n_status} {js_body} "
                        f"session_status={_sess_status} session={js_session}")
    v_items = js_body.get("items") if isinstance(js_body, dict) else None
    v_items = v_items if isinstance(v_items, list) else []
    return {"count": len(v_items),
            "ids": sorted(js_item.get("collection_task_id", "")
                          for js_item in v_items if isinstance(js_item, dict))}


def stage_mixed(js_evidence: dict, js_cluster, helpers, path_old: Path,
                path_new: Path, map_headers: dict) -> str:
    str_old_leader = js_evidence["old_cluster"]["leader"]
    v_old_followers = [node for node in matrix.k_nodes if node != str_old_leader]
    _require(len(v_old_followers) == 2, f"旧成员拓扑异常：{js_evidence['old_cluster']}")
    str_keep_old = v_old_followers[0]      # 保留为 cv16 的在线 follower
    str_roll_first = v_old_followers[1]    # 先滚这一台旧 follower

    # 1) 先滚一台旧 follower；三节点始终在线，等真实追平后再继续。
    _swap_binary(js_cluster, str_roll_first, path_new)
    _wait_ready(js_cluster, matrix.k_nodes)
    str_leader = _wait_leader(js_cluster, matrix.k_nodes)
    _wait_catchup(js_cluster, str_roll_first, str_leader)

    # 2) 再滚旧 Leader；若保留的旧 follower 借选举成为 Leader，短暂停它换新 Leader
    #    后立即以 cv16 重启，全程不提交 cv>=5 写入。
    _swap_binary(js_cluster, str_old_leader, path_new)
    _wait_ready(js_cluster, matrix.k_nodes)
    str_leader = _wait_leader(js_cluster, matrix.k_nodes)
    _wait_catchup(js_cluster, str_old_leader, str_leader)
    str_leader = _stabilize_new_leader(js_cluster, str_keep_old)
    _wait_ready(js_cluster, matrix.k_nodes)
    str_leader = _wait_leader(js_cluster, matrix.k_nodes)
    _require(str_leader != str_keep_old, "混合在线 Leader 仍是旧 cv16 节点")

    # 3) 等真实 Membership 收敛：三节点全在线、已提交投票集完整、旧节点 cv16、
    #    唯一新 Leader、任期两次采样稳定。
    tp_deadline = time.monotonic() + 120.0
    js_stable = {}
    while time.monotonic() < tp_deadline:
        try:
            js_report = _membership_report(js_cluster, matrix.k_nodes)
        except AssertionError:
            time.sleep(0.5)
            continue
        v_leaders = js_report.get("leaders") or []
        js_keep = (js_report.get("per_node") or {}).get(str_keep_old) or {}
        js_leader = ((js_report.get("per_node") or {}).get(v_leaders[0]) or {}
                     if len(v_leaders) == 1 else {})
        if (js_report.get("agree")
                and sorted(js_report.get("voters") or []) == sorted(matrix.k_nodes)
                and js_keep.get("command_version") == matrix.k_collection_old_cv
                and len(v_leaders) == 1
                and v_leaders[0] != str_keep_old
                and js_leader.get("command_version") == matrix.k_collection_new_cv):
            time.sleep(0.6)
            try:
                js_again = _membership_report(js_cluster, matrix.k_nodes)
            except AssertionError:
                time.sleep(0.5)
                continue
            if ((js_again.get("leaders") or []) == v_leaders
                    and (js_again.get("per_node") or {}).get(
                        str_keep_old, {}).get("command_version")
                    == matrix.k_collection_old_cv):
                str_leader = v_leaders[0]
                js_stable = js_again
                break
        time.sleep(0.5)
    v_stable_leaders = js_stable.get("leaders") or []
    _require(js_stable.get("agree")
             and sorted(js_stable.get("voters") or []) == sorted(matrix.k_nodes)
             and (js_stable.get("per_node") or {}).get(str_keep_old, {}).get(
                 "command_version") == matrix.k_collection_old_cv
             and len(v_stable_leaders) == 1
             and v_stable_leaders[0] != str_keep_old
             and (js_stable.get("per_node") or {}).get(
                 v_stable_leaders[0], {}).get("command_version")
             == matrix.k_collection_new_cv,
             f"混合在线稳定成员集不成立：{js_stable or js_report}")
    str_leader = v_stable_leaders[0]
    map_headers = _login_on(js_cluster, str_leader)

    js_identity = _node_identity_report(js_cluster, matrix.k_nodes)
    n_conf_before = js_stable.get("conf_index")
    n_committed_before = js_stable.get("committed_conf_index")
    _require(n_conf_before is not None and n_conf_before == n_committed_before,
             f"混合阶段成员配置未提交：{js_stable}")
    js_listing_before = _collection_listing(js_cluster, str_leader, map_headers)

    # 4) 认证读控制：每个已认证请求都会提交一帧 touch_web_session（文档化开销）。
    #    用同 auth 的只读 CT GET 观察精确 +1。
    n_counter_auth_before = _wait_counter_quiescent(
        js_cluster, str_leader, n_stable_required=5, n_timeout=60.0)
    js_listing_before = _collection_listing(js_cluster, str_leader, map_headers)
    n_counter_auth_after = _settled_gauge(
        js_cluster, str_leader, matrix.k_propose_appended_metric)
    _require(None not in (n_counter_auth_before, n_counter_auth_after),
             "认证读控制前后计数不可读")
    n_auth_only_delta = n_counter_auth_after - n_counter_auth_before

    # 5) 允许的低版本普通写：认证 touch + 恰好一条业务 append = +2。
    n_counter_write_before = _wait_counter_quiescent(
        js_cluster, str_leader, n_stable_required=5, n_timeout=60.0)
    _post_baseline_write(js_cluster, str_leader, map_headers, uuid.uuid4().hex)
    n_counter_write_after = _settled_gauge(
        js_cluster, str_leader, matrix.k_propose_appended_metric)
    _require(None not in (n_counter_write_before, n_counter_write_after),
             "普通写控制前后计数不可读")
    n_write_raw_delta = n_counter_write_after - n_counter_write_before
    n_write_business_delta = n_write_raw_delta - n_auth_only_delta

    # 6) 精确采集拒绝：同 auth 的有效 cv17 create 只应产生认证 touch（+1），
    #    业务 append = 0；同时 Leader/term/列表/成员配置都不变。
    n_counter_reject_before = _wait_counter_quiescent(
        js_cluster, str_leader, n_stable_required=5, n_timeout=60.0)
    n_term_before = _settled_gauge(js_cluster, str_leader, "sp_raft_term")
    _require(n_term_before is not None and n_term_before > 0,
             f"混合阶段 Leader term 非正：{n_term_before!r}")
    n_status, js_body = js_cluster.request(
        str_leader, "POST", k_collection_route, dict(helpers.tasks._DEMAND),
        {**map_headers, "Idempotency-Key": uuid.uuid4().hex}, timeout=30)
    n_counter_reject_after = _settled_gauge(
        js_cluster, str_leader, matrix.k_propose_appended_metric)
    _require(n_counter_reject_after is not None, "拒绝后计数不可读")
    n_reject_raw_delta = n_counter_reject_after - n_counter_reject_before
    n_business_append_delta = n_reject_raw_delta - n_auth_only_delta
    n_term_after = _settled_gauge(js_cluster, str_leader, "sp_raft_term")
    str_leader_after = _wait_leader(js_cluster, matrix.k_nodes)
    str_code = (js_body.get("error", {}).get("code")
                if isinstance(js_body, dict) else None)
    _require(not (200 <= n_status <= 299),
             f"混合 cv17 create 被错误接受 status={n_status} body={js_body}")
    js_report_after = _membership_report(js_cluster, matrix.k_nodes)
    js_listing_after = _collection_listing(js_cluster, str_leader, map_headers)
    n_conf_after = js_report_after.get("conf_index")
    n_committed_after = js_report_after.get("committed_conf_index")

    js_evidence["mixed"] = {
        "voters": sorted(js_stable.get("voters") or []),
        "learners": js_stable.get("learners") or [],
        "node_versions": {str_node: js_node["command_version"]
                          for str_node, js_node in js_identity.items()},
        "node_identities": js_identity,
        "leader": str_leader,
        "leader_command_version": js_identity.get(str_leader, {}).get(
            "command_version"),
        "leader_term": n_term_after,
        "old_member": str_keep_old,
        "old_member_online": js_cluster.alive(str_keep_old),
        "all_three_live": all(js_cluster.alive(node) for node in matrix.k_nodes),
        "old_member_membership": (js_stable.get("per_node") or {}).get(
            str_keep_old, {}),
        "rejection": {"rejected": n_status not in (200, 201, 204, 404),
                      "status": n_status, "code": str_code,
                      "responses": [(n_status, str_code)]},
        "no_append": {"metric": matrix.k_propose_appended_metric,
                      "leader": str_leader,
                      "term_before": n_term_before, "term_after": n_term_after,
                      "before": n_counter_reject_before,
                      "after": n_counter_reject_after,
                      "auth_only_delta": n_auth_only_delta,
                      "business_write_raw_delta": n_write_raw_delta,
                      "business_write_business_delta": n_write_business_delta,
                      "rejected_raw_delta": n_reject_raw_delta,
                      "business_append_delta": n_business_append_delta},
        "no_promote": {"conf_index_before": n_conf_before,
                       "conf_index_after": n_conf_after,
                       "committed_conf_index_before": n_committed_before,
                       "committed_conf_index_after": n_committed_after},
        "no_mutation": {"listing_before": js_listing_before,
                        "listing_after": js_listing_after,
                        "listing_unchanged": js_listing_before == js_listing_after},
    }
    _require(str_code == "cluster_version_too_old",
             f"混合 cv17 create 未得到业务拒绝：{n_status} {js_body}")
    _require(n_term_before is not None and n_term_before > 0
             and n_term_before == n_term_after,
             f"混合阶段 term 不稳定：{n_term_before}->{n_term_after}")
    _require(str_leader_after == str_leader,
             f"混合拒绝前后 Leader 变化：{str_leader}->{str_leader_after}")
    _require(n_auth_only_delta == 1,
             f"认证只读控制的 append 增量不是 +1：{n_auth_only_delta}")
    _require(n_write_raw_delta == 2 and n_write_business_delta == 1,
             f"普通写控制增量不是 +2（业务 +1）：raw={n_write_raw_delta} "
             f"business={n_write_business_delta}")
    _require(n_reject_raw_delta == 1,
             f"被拒 create 的认证+业务 raw 增量不是 +1：{n_reject_raw_delta}")
    _require(n_business_append_delta == 0,
             f"被拒 cv17 create 仍有业务 append：{n_business_append_delta}")
    _require(n_conf_before == n_conf_after
             == n_committed_before == n_committed_after,
             f"混合阶段成员配置发生变化（疑似 promote）：{js_evidence['mixed']['no_promote']}")
    _require(js_listing_before == js_listing_after,
             f"被拒绝的 cv17 create 改动了任务列表：{js_evidence['mixed']['no_mutation']}")
    _require(all(js_cluster.alive(node) for node in matrix.k_nodes),
             "混合阶段结束时三节点未全部在线")
    _stage(js_evidence, "mixed-cv17-rejected", "settled")
    return str_leader


# ---------------------------------------------------------------------------
# 阶段：complete-upgrade
# ---------------------------------------------------------------------------

def stage_complete_upgrade(js_evidence: dict, js_cluster, path_new: Path) -> str:
    path_new = Path(path_new).resolve()
    for str_node in matrix.k_nodes:
        if (not js_cluster.alive(str_node)
                or Path(js_cluster.map_binary[str_node]).resolve() != path_new):
            _swap_binary(js_cluster, str_node, path_new)
        else:
            js_cluster.map_binary[str_node] = path_new
    _wait_ready(js_cluster, matrix.k_nodes)
    str_leader = _wait_leader(js_cluster, matrix.k_nodes)
    _wait_all_command_version(js_cluster, matrix.k_nodes, matrix.k_collection_new_cv)
    js_report = _membership_report(js_cluster, matrix.k_nodes)
    js_evidence["all_new"] = {
        "nodes": _node_identity_report(js_cluster, matrix.k_nodes),
        "membership_agree": bool(js_report["agree"]),
        "leader": str_leader,
    }
    _require(js_report["agree"], f"全量升级后成员视图不一致：{js_report}")
    _stage(js_evidence, "complete-upgrade", "settled")
    return str_leader


# ---------------------------------------------------------------------------
# 阶段：cv17..22 真实写入
# ---------------------------------------------------------------------------

def _post_package(js_cluster, str_leader: str, map_headers: dict,
                  str_key: str, n_timeout: float = 60.0) -> None:
    tp_deadline = time.monotonic() + n_timeout
    while True:
        n_status, js_body = js_cluster.request(
            str_leader, "POST", "/v1/packages", {},
            {**map_headers, "Idempotency-Key": str_key}, timeout=30)
        if n_status == 201:
            return
        if n_status == 503 and time.monotonic() < tp_deadline:
            time.sleep(0.3)
            continue
        raise AssertionError(f"普通包写入失败 status={n_status} {js_body}")


def _post_baseline_write(js_cluster, str_leader: str, map_headers: dict,
                         str_key: str, n_timeout: float = 60.0) -> None:
    """cv1 普通写（只建上传，不完成）：离线成员按 0 票也不影响基线门控。

    用于“旧节点离线时让新 Leader 的日志严格领先旧盘”，避免旧节点回来靠
    等长日志赢回选举；不要用 cv7 的 /v1/packages 代替（会被全票门控拒绝）。
    """
    by_data = b"cvc-log-advance-" + uuid.uuid4().hex.encode()
    str_sha = hashlib.sha256(by_data).hexdigest()
    tp_deadline = time.monotonic() + n_timeout
    while True:
        n_status, js_body = js_cluster.request(
            str_leader, "POST", "/v1/uploads",
            {"size": len(by_data), "sha256": str_sha},
            {**map_headers, "Idempotency-Key": str_key}, timeout=30)
        if n_status in (200, 201):
            return
        if n_status == 503 and time.monotonic() < tp_deadline:
            time.sleep(0.3)
            continue
        raise AssertionError(f"基线普通写失败 status={n_status} {js_body}")


def stage_writes(js_evidence: dict, js_cluster, helpers, path_root: Path,
                 server, map_headers: dict, str_leader: str,
                 str_plan_id: str, js_plan_ref: dict,
                 str_confirmed_at: str) -> dict:
    js_tasks = helpers.tasks
    js_revisions = helpers.revisions
    js_writes: dict = {}

    # cv17：普通任务 create/confirm/assign。
    js_task = js_tasks._assignment(server, "cvc-cv17-task")
    _require(js_task.get("status") == "in_progress", f"cv17 任务状态异常：{js_task}")
    js_writes["cv17"] = {"operation": "collection_task_v1",
                         "status": 201,
                         "record_id": js_task["collection_task_id"],
                         "state_version": js_task["state_version"]}

    # cv18：不可变修订 draft + 用**当前 active 详情**的 state_version 激活。
    js_rev_task = js_tasks._post(server, "", js_tasks._DEMAND, n_status=201,
                                 str_key="cvc-cv18-task")
    js_rev_task = js_tasks._act(server, js_rev_task, "confirm")
    js_draft = js_revisions._revise(server, js_rev_task, instruction="抓住红色杯子")
    _require(js_draft.get("revision") == 2, f"cv18 修订未创建：{js_draft}")
    js_active = js_revisions._get(server, f"/{js_rev_task['collection_task_id']}")
    js_activated = js_revisions._activate(server, js_active, 2)
    _require(js_activated.get("revision") == 2, f"cv18 修订未激活：{js_activated}")
    js_writes["cv18"] = {"operation": "collection_task_v2", "status": 200,
                         "record_id": js_activated["collection_task_id"],
                         "revision": 2}

    # cv19：由 cv16 已准备的确认计划派生的 sourced create + 结项回执。
    js_source = {"kind": "active_learning", "plan_ref": js_plan_ref}
    js_sourced = helpers.plan_feedback._assign_sourced_task(
        server, "cvc-cv19-sourced", js_source)
    js_writes["cv19"] = {
        "operation": "collection_task_plan_v1", "status": 201,
        "record_id": js_sourced["collection_task_id"],
        "source_plan_sha256": js_plan_ref.get("sha256", ""),
        "source_plan_prepared_on_cv16": True,
        "plan_id": str_plan_id, "revision": int(js_plan_ref.get("revision", 0)),
    }
    str_batch = "cvc-batch-" + uuid.uuid4().hex[:12]
    with _client(helpers, server) as client:
        js_sourced, js_facts, js_closure = helpers.plan_feedback._admit_episode(
            server, client, js_sourced, path_root / "cv19", str_batch, str_confirmed_at)
    js_writes["cv19"]["closure_id"] = js_closure["closure_id"]
    js_writes["cv19"]["batch_id"] = str_batch
    js_writes["cv19"]["episode_id"] = js_facts["episode_id"]

    # cv20：注册未保存 episode 的归属差异 hold（cv20）。
    str_leader, map_headers, server = _wait_collection_capability(
        js_cluster, path_root, server.label, "attribution_enabled")
    js_attr_task = js_tasks._assignment(server, "cvc-cv20-task")
    js_order = js_attr_task["orders"][0]
    js_attr_task = helpers.attribution._register_episode(
        server, path_root / "cv20", js_attr_task, js_order,
        "cvc-attribution-episode", batch="cvc-attribution-batch")
    js_hold = helpers.attribution._post_difference(server, js_attr_task, {
        "expected_state_version": js_attr_task["state_version"],
        "record_id": "cvc-attribution-hold",
        "subject": {"kind": "registered_episode_pin",
                    "episode_id": "cvc-attribution-episode"},
        "review": {"decision": "hold", "reason": "核对归属差异"},
    }, str_key="cvc-attribution-hold")
    js_writes["cv20"] = {"operation": "collection_task_attribution_v1",
                         "status": 200,
                         "record_id": js_hold["event"]["record_id"]}

    # cv21：在已结项且有合格 episode 的 sourced 任务上走真实 resolve/credit overlay
    str_leader, map_headers, server = _wait_collection_capability(
        js_cluster, path_root, server.label, "attribution_resolve_enabled")
    # （与 test_collection_attribution.py:276–304 同一流程）。
    js_sourced = js_tasks._act(server, js_sourced, "reopen", reason="目标变更，安排等效归属")
    js_revised = js_revisions._revise(server, js_sourced, target_count=2)
    _require(js_revised.get("revision") == 2, f"cv21 前修订未创建：{js_revised}")
    js_r1_active = js_revisions._get(server, f"/{js_sourced['collection_task_id']}")
    js_activated = js_revisions._activate(server, js_r1_active, 2)
    _require(js_activated.get("revision") == 2, f"cv21 前修订未激活：{js_activated}")
    js_r2 = js_revisions._get(server, f"/{js_sourced['collection_task_id']}")
    js_r1 = js_revisions._get(server, f"/{js_sourced['collection_task_id']}",
                              revision=1)
    js_order = js_sourced["orders"][0]
    js_corrected = helpers.attribution._post_correction(server, js_r2, {
        "expected_state_version": js_r2["state_version"],
        "record_id": "cvc-attribution-resolve",
        "subject": {"kind": "registered_episode_pin",
                    "episode_id": js_facts["episode_id"]},
        "review": {"decision": "resolve",
                   "reason": "同一任务范围仅目标数量变化，保留原实际执行归属",
                   "resolved_task_ref": js_r1["ref"],
                   "resolved_order_ref": js_order["ref"],
                   "credit_task_ref": js_r2["ref"]},
    }, str_key="cvc-attribution-resolve")
    _require(js_corrected["event"]["review"]["decision"] == "resolve",
             f"cv21 纠正未生效：{js_corrected}")
    js_writes["cv21"] = {"operation": "collection_task_attribution_v2",
                         "status": 200,
                         "record_id": js_corrected["event"]["record_id"]}

    # cv22：回流事件中的 reported_done 汇总。
    str_leader, map_headers, server = _wait_collection_capability(
        js_cluster, path_root, server.label, "order_report_enabled")
    js_report_task = js_tasks._assignment(server, "cvc-cv22-task")
    js_report_order = js_report_task["orders"][0]
    str_outbound = "cvc-outbound-report"
    js_outbound = helpers.handover._issue(server, js_report_task, js_report_order,
                                          str_outbound)
    js_event = helpers.handover._reported_done_event(
        js_report_order, "cvc-recorder/reported-done/1", 2,
        matrix.now_iso(), attempts=2, saved=1, coverage="partial")
    js_attempt = js_tasks._attempt(js_report_task, js_report_order,
                                   "cvc-report-episode", "cvc-report-batch",
                                   str_status="not_saved")
    with _client(helpers, server) as client:
        js_artifact = helpers.handover._publish_return(
            client, path_root / "cv22-return", js_outbound, "cvc-return-report",
            [js_attempt], event=js_event)
        js_return = js_tasks._post(
            server, f"/{js_report_task['collection_task_id']}/returns",
            {"artifact": js_artifact})
    js_observed = js_tasks._get(server, f"/{js_report_task['collection_task_id']}")
    js_row = js_observed["orders"][0]
    _require(js_row.get("reported_attempt_count") == 2
             and js_row.get("reported_saved_count") == 1
             and js_row.get("coverage") == "partial",
             f"cv22 reported_done 未投影：{js_row}")
    _require(js_return.get("execution_events", [{}])[0].get("status") == "accepted",
             f"cv22 reported_done 事件未接受：{js_return}")
    js_writes["cv22"] = {"operation": "collection_task_order_report_v1",
                         "status": 200,
                         "record_id": js_row.get("report_record_id", ""),
                         "reported_attempt_count": 2,
                         "reported_saved_count": 1,
                         "coverage": "partial"}

    js_evidence["writes"] = js_writes
    # 水位必须由真实应用推进到 22，且全节点一致。
    _require(js_cluster.wait_watermark(matrix.k_nodes, matrix.k_collection_new_cv, 180),
             f"cv22 水位未收敛：{_watermark(js_cluster, matrix.k_nodes)}")
    _wait_all_command_version(js_cluster, matrix.k_nodes, matrix.k_collection_new_cv)
    js_new_report = _membership_report(js_cluster, matrix.k_nodes)
    js_evidence["all_new"] = {
        "nodes": _node_identity_report(js_cluster, matrix.k_nodes),
        "membership_agree": bool(js_new_report["agree"]),
        "leader": str_leader,
        "watermark": _watermark(js_cluster, matrix.k_nodes),
    }
    _stage(js_evidence, "all-new-cv17-22-writes", "settled")
    return {"task": js_sourced, "closure": js_closure, "batch": str_batch,
            "facts": js_facts, "plan_id": str_plan_id,
            "plan_ref": js_plan_ref}


# ---------------------------------------------------------------------------
# 阶段：feedback-exactly-once + snapshot-install
# ---------------------------------------------------------------------------

def _feedback_retry(helpers, server, str_task_id: str, str_closure_id: str,
                    str_key: str, js_body: dict, n_timeout: float = 90.0):
    """同一幂等键重试 503 未就绪；成功或确定性拒绝原样返回。"""
    tp_deadline = time.monotonic() + n_timeout
    while True:
        res = helpers.plan_feedback._feedback(
            server, str_task_id, str_closure_id, str_key, js_body)
        if res.status_code in (200, 201):
            return res
        try:
            str_code = res.json().get("error", {}).get("code", "")
        except ValueError:
            str_code = ""
        if (res.status_code == 503
                and str_code in ("service_unavailable", "database_unavailable")
                and time.monotonic() < tp_deadline):
            time.sleep(0.3)
            continue
        return res


def _feedback_body(js_template: dict) -> dict:
    return {"batch_id": js_template["batch_id"],
            "artifact": js_template["artifact"],
            "reason": "按不可变结项批次回填主动学习复采结果"}


def _plan_progress(helpers, server, str_plan_id: str) -> dict:
    js_plan = helpers.plan_feedback._plan(server.endpoint, server.headers,
                                          str_plan_id, 1)
    return js_plan


def _prepare_feedback_body(helpers, server, path_root: Path, str_task_id: str,
                          str_closure_id: str, str_batch: str):
    """模板发布为**五字段固定包引用**；此步在冻结 victim 之前完成。"""
    js_template_res = helpers.plan_feedback._template(
        server, str_task_id, str_closure_id, str_batch)
    _require(js_template_res.status_code == 200,
             f"plan-feedback template 失败 {js_template_res.status_code}: "
             f"{js_template_res.text[:300]}")
    js_template = js_template_res.json()
    by_artifact = json.dumps(
        js_template["artifact"], sort_keys=True, separators=(",", ":"),
        ensure_ascii=False).encode("utf-8")
    with _client(helpers, server) as client:
        full, _relative = helpers.plan_feedback._fixed_bundle(
            client, path_root / "plan-feedback-template",
            {"plan-feedback.json": by_artifact}, "plan-feedback.json")
    js_artifact = full["plan-feedback.json"]
    _require(isinstance(js_artifact, dict)
             and js_artifact.get("package_id")
             and int(js_artifact.get("version", 0)) > 0
             and isinstance(js_artifact.get("sha256"), str)
             and len(js_artifact["sha256"]) == 64,
             f"反馈 artifact 不是固定包引用：{js_artifact}")
    return ({"batch_id": str_batch, "artifact": js_artifact,
             "reason": "按不可变结项批次回填主动学习复采结果"}, js_artifact)


def _restart_with_snapshot_maintenance(js_cluster) -> None:
    """混合计数测量需要低后台噪声（EXPIRE_SWEEP=3600），但该周期也驱动 snapshot 域。"""
    js_cluster.m_map_extra["EXPIRE_SWEEP_SECONDS"] = "2"
    js_cluster.stop_all()
    js_cluster.start_all()
    _wait_ready(js_cluster, matrix.k_nodes)
    _wait_stable_leader(js_cluster)


def stage_feedback_and_snapshot(js_evidence: dict, js_cluster, helpers, path_root: Path,
                                server, map_headers: dict, str_leader: str,
                                js_ctx: dict) -> None:
    # 以当前真实 Leader 为准重建视图；前面阶段可能触发过换主。
    str_leader = _wait_leader(js_cluster, matrix.k_nodes)
    map_headers = _login_on(js_cluster, str_leader)
    server = _server_view(js_cluster, str_leader, path_root, map_headers, server.label)
    js_task = js_ctx["task"]
    js_closure = js_ctx["closure"]
    str_batch = js_ctx["batch"]
    str_task_id = js_task["collection_task_id"]
    str_closure_id = js_closure["closure_id"]
    str_plan_id = js_ctx["plan_id"]

    js_before = _plan_progress(helpers, server, str_plan_id)
    n_records_before = len([js_record for js_record in js_before.get("records", [])
                            if isinstance(js_record, dict)])
    _require(js_before["recollection_progress"][0]["qualified_count"] == 0,
             f"冻结 victim 前 qualified_count 非 0：{js_before['recollection_progress']}")
    n_commit_before = _settled_gauge(js_cluster, str_leader, "sp_raft_commit_index")
    _require(n_commit_before is not None, "读不到 Leader commit_index")

    js_body, js_artifact = _prepare_feedback_body(
        helpers, server, path_root, str_task_id, str_closure_id, str_batch)
    str_artifact_sha = js_artifact["sha256"]

    # 1) 回执**之前**保存一个真实冷副本：停 follower → 整盘复制到新私有根 →
    #    inspect 其精确边界 → 立刻用原盘重启 live follower。此后回执/压缩时三节点全在线。
    # 1) 回执前为**两个 follower 都**保存真实冷副本。之后无论谁成为 Leader，
    #    stale 重启都可选择一个当前 follower，避免 victim 恰是 Leader 的死锁。
    v_stale_candidates = [node for node in matrix.k_nodes if node != str_leader]
    _require(len(v_stale_candidates) == 2, "回执前 follower 数不是 2")
    map_stale_roots = {}
    map_stale_raft = {}
    map_live_roots = {}
    for str_candidate in v_stale_candidates:
        path_live_root = Path(js_cluster.m_map_root[str_candidate])
        path_stale_root = path_root / f"stale-victim-root-{str_candidate}"
        if path_stale_root.exists():
            shutil.rmtree(path_stale_root)
        js_cluster.stop(str_candidate)
        shutil.copytree(path_live_root, path_stale_root)
        js_cluster.m_map_root[str_candidate] = path_stale_root
        js_victim_state = js_cluster.inspect_state(str_candidate)
        js_raft = js_victim_state.get("raft_log") or {}
        n_last = js_raft.get("last_index")
        _require(isinstance(n_last, int), f"{str_candidate}: 冷副本 last_index 不可读")
        map_stale_roots[str_candidate] = path_stale_root
        map_stale_raft[str_candidate] = js_raft
        map_live_roots[str_candidate] = path_live_root
        js_cluster.m_map_root[str_candidate] = path_live_root
        js_cluster.start(str_candidate)
        _wait_ready(js_cluster, matrix.k_nodes)
    str_leader = _wait_stable_leader(js_cluster)
    map_headers = _login_on(js_cluster, str_leader)
    server = _server_view(js_cluster, str_leader, path_root, map_headers, server.label)

    # 2) 三节点全在线时做唯一的回执写；先读模板/固定包引用已在冻结前完成。
    js_first_res = _feedback_retry(
        helpers, server, str_task_id, str_closure_id, "cvc-feedback-first", js_body)
    _require(js_first_res.status_code in (200, 201),
             f"plan-feedback 首次写入失败 {js_first_res.status_code}: "
             f"{js_first_res.text[:300]}")
    js_first = js_first_res.json()
    n_record_seq = int(js_first["record_seq"])
    js_first_receipt_res = helpers.plan_feedback._receipt(
        server, str_task_id, str_closure_id, str_batch)
    _require(js_first_receipt_res.status_code == 200,
             f"首次回执不可读 {js_first_receipt_res.status_code}: "
             f"{js_first_receipt_res.text[:300]}")
    js_first_receipt = js_first_receipt_res.json()
    _require(int(js_first_receipt.get("record_seq", 0)) == n_record_seq,
             f"首次回执 record_seq 不一致：{js_first_receipt}")
    n_commit_receipt = _settled_gauge(js_cluster, str_leader, "sp_raft_commit_index")
    n_applied_receipt = _settled_gauge(js_cluster, str_leader, "sp_raft_applied_index")
    _require(n_commit_receipt is not None and n_commit_receipt >= n_commit_before,
             f"回执后 commit_index 异常：{n_commit_before}->{n_commit_receipt}")
    _require(n_applied_receipt is not None and n_applied_receipt >= n_commit_before,
             f"回执后 applied_index 异常：{n_applied_receipt!r}")
    js_after = _plan_progress(helpers, server, str_plan_id)
    _require(js_after["recollection_progress"][0]["historical_qualified_count"] == 1,
             f"首次反馈未计入合格：{js_after['recollection_progress']}")
    _require(js_after["recollection_progress"][0]["qualified_count"] == 1,
             f"首次反馈 qualified_count 非 1：{js_after['recollection_progress']}")
    js_record = next((js_item for js_item in js_after.get("records", [])
                      if int(js_item.get("seq", 0)) == n_record_seq), {})
    js_origin = js_record.get("collection_feedback_origin", {})
    _require(js_origin.get("collection_task_id") == str_task_id
             and js_origin.get("closure_id") == str_closure_id
             and js_origin.get("collection_batch_id") == str_batch,
             f"AL 记录 origin 不固定：{js_origin}")

    # 3) 三节点全在线压缩。除了当前 Leader，两个**剩余 voter**都必须已有严格越过
    #    回执提交的快照导出，避免 stale 重启后 Leader 漂移到没有覆盖边界的节点。
    v_remaining = list(matrix.k_nodes)
    map_remaining_exports = {}
    n_fill = 0
    tp_deadline = time.monotonic() + 300.0
    while time.monotonic() < tp_deadline and n_fill < 1200:
        str_current = _wait_leader(js_cluster, matrix.k_nodes)
        _post_baseline_write(js_cluster, str_current, map_headers,
                             uuid.uuid4().hex)
        n_fill += 1
        if n_fill == 1 or n_fill % 20 == 0:
            map_remaining_exports = {
                node: _latest_export_after(js_cluster, node, n_commit_receipt)
                for node in v_remaining}
            if all(js_export is not None
                   for js_export in map_remaining_exports.values()):
                break
    _require(all(js_export is not None
                 for js_export in map_remaining_exports.values()),
             f"{n_fill} 条填充后两个剩余 voter 未同时拥有越过回执提交 "
             f"{n_commit_receipt} 的导出：{map_remaining_exports}")
    str_leader = _wait_stable_leader(js_cluster)
    n_leader_applied_after = _settled_gauge(
        js_cluster, str_leader, "sp_raft_applied_index")
    n_leader_commit_after = _settled_gauge(
        js_cluster, str_leader, "sp_raft_commit_index")
    _require(n_leader_applied_after is not None and n_leader_commit_after is not None,
             "填充后 Leader applied/commit 不可读")

    # 4) 停掉已追平的 live follower，切到**回执前冷副本**私有根重启；live 原盘保留。
    #    在切换前记录**全部 peer 的日志偏移**；之后只认这些偏移之后的 fresh ACK，
    #    不把 offset 重置为 0，也不要求已停止节点给出更高导出。
    str_leader = _wait_stable_leader(js_cluster)
    v_current_followers = [node for node in v_stale_candidates
                           if node != str_leader]
    if not v_current_followers:
        v_current_followers = [node for node in matrix.k_nodes
                               if node != str_leader]
    str_victim = v_current_followers[0]
    path_stale_root = map_stale_roots[str_victim]
    js_raft = map_stale_raft[str_victim]
    n_victim_last = js_raft.get("last_index")
    _require(isinstance(n_victim_last, int), "冷副本 last_index 不可读")
    _require(n_victim_last < n_commit_receipt,
             f"冷副本边界未严格低于回执提交：last={n_victim_last!r} "
             f"receipt_commit={n_commit_receipt!r}")
    map_offsets_before_stale = {
        node: _log_offset(js_cluster, node) for node in matrix.k_nodes}
    js_cluster.stop(str_victim)
    js_cluster.m_map_root[str_victim] = path_stale_root
    js_cluster.m_map_node_extra[str_victim] = {
        "SNAPSHOT_THRESHOLD": "10000000", "SNAPSHOT_MIN_INTERVAL_MS": "3600000"}
    js_cluster.start(str_victim)
    js_install = None
    tp_deadline = time.monotonic() + 240.0
    while time.monotonic() < tp_deadline:
        for str_node in matrix.k_nodes:
            for js_event in _events_since(
                    js_cluster, str_node, map_offsets_before_stale[str_node]):
                if (js_event.get("event") == matrix.k_snapshot_install_event
                        and js_event.get("peer") == str_victim
                        and isinstance(js_event.get("snapshot_index"), int)
                        and js_event["snapshot_index"] > n_commit_receipt
                        and js_event["snapshot_index"] > n_victim_last):
                    js_install = js_event
                    break
            if js_install is not None:
                break
        if js_install is not None:
            break
        time.sleep(0.3)
    _require(js_install is not None,
             f"未等到 peer={str_victim}、index>{n_commit_receipt} 且 "
             f">{n_victim_last} 的 fresh 安装应答")
    _require(isinstance(js_install.get("chunked"), bool),
             f"安装应答缺少合法 chunked：{js_install}")
    str_sender = js_install.get("node_id", "")
    _require(str_sender in matrix.k_nodes and str_sender != str_victim,
             f"安装应答发送者非法：{js_install}")
    n_install_index = js_install.get("snapshot_index")
    v_sender_exports = [
        js_event for js_event in _all_log_events(js_cluster, str_sender)
        if (js_event.get("event") in matrix.k_snapshot_export_events
            and js_event.get("index") == n_install_index
            and isinstance(js_event.get("term"), int) and js_event["term"] > 0)]
    _require(v_sender_exports,
             f"发送者 {str_sender} 没有与 ACK index={n_install_index} 精确匹配的"
             f"导出历史")
    js_export = v_sender_exports[-1]
    n_sender_applied = _settled_gauge(
        js_cluster, str_sender, "sp_raft_applied_index")
    _require(n_sender_applied is not None and n_sender_applied >= n_install_index,
             f"发送者 applied 未到安装边界：{n_sender_applied!r}/{n_install_index}")
    _wait_ready(js_cluster, [str_victim], 240)

    # 5) 冷副本本地视图：直连 follower，CT/AL 都走 ensureFreshRead → 本地已应用。
    js_victim_view = _server_view(js_cluster, str_victim, path_root, map_headers,
                                  server.label)
    js_local_receipt_res = helpers.plan_feedback._receipt(
        js_victim_view, str_task_id, str_closure_id, str_batch)
    _require(js_local_receipt_res.status_code == 200,
             f"冷副本本地回执不可读 {js_local_receipt_res.status_code}: "
             f"{js_local_receipt_res.text[:300]}")
    js_local_receipt = js_local_receipt_res.json()
    _require(int(js_local_receipt.get("record_seq", 0)) == n_record_seq,
             f"冷副本本地回执 record_seq 不一致：{js_local_receipt}")
    js_local_plan = _plan_progress(helpers, js_victim_view, str_plan_id)
    _require(js_local_plan["recollection_progress"][0]["qualified_count"] == 1,
             f"冷副本本地 AL qualified_count 非 1："
             f"{js_local_plan['recollection_progress']}")
    b_local_artifact = (js_local_receipt.get("artifact") == js_artifact
                        and js_local_receipt.get("artifact_sha256") == str_artifact_sha)

    # 6) 冷副本停机持久边界：snapshot_index/term 必须与源导出术语义一致。
    js_cluster.stop(str_victim)
    js_victim_after_state = js_cluster.inspect_state(str_victim)
    js_after_raft = js_victim_after_state.get("raft_log") or {}
    n_snapshot_index = js_after_raft.get("snapshot_index")
    n_snapshot_term = js_after_raft.get("snapshot_term")
    n_last_applied = js_after_raft.get("last_applied")
    _require(n_snapshot_index == n_install_index,
             f"冷副本 snapshot_index 与 ACK 不一致：{n_snapshot_index!r}/"
             f"{n_install_index!r}")
    _require(n_snapshot_term == js_export.get("term"),
             f"冷副本 snapshot_term 与发送者导出 term 不一致：{n_snapshot_term!r} vs "
             f"{js_export.get('term')!r}")
    _require(n_install_index > n_commit_receipt and n_install_index > n_victim_last,
             f"安装边界未严格越过回执/冷副本：ack={n_install_index!r} "
             f"receipt={n_commit_receipt!r} stale={n_victim_last!r}")
    _require(isinstance(n_last_applied, int) and n_last_applied >= n_snapshot_index,
             f"冷副本 last_applied 未达到快照边界：{n_last_applied!r}/"
             f"{n_snapshot_index!r}")
    js_cluster.start(str_victim)
    _wait_ready(js_cluster, matrix.k_nodes)
    _wait_leader(js_cluster, matrix.k_nodes)

    # 7) 三节点全在线重放：新幂等键仍返回同一 record_seq，只一条 recollection。
    js_replay_res = _feedback_retry(
        helpers, server, str_task_id, str_closure_id, "cvc-feedback-replay", js_body)
    _require(js_replay_res.status_code in (200, 201),
             f"plan-feedback 重放失败 {js_replay_res.status_code}: "
             f"{js_replay_res.text[:300]}")
    js_replay = js_replay_res.json()
    _require(int(js_replay["record_seq"]) == n_record_seq,
             f"重放 record_seq 漂移：{js_replay['record_seq']} vs {n_record_seq}")
    js_replay_receipt_res = helpers.plan_feedback._receipt(
        server, str_task_id, str_closure_id, str_batch)
    _require(js_replay_receipt_res.status_code == 200,
             f"重放回执不可读 {js_replay_receipt_res.status_code}: "
             f"{js_replay_receipt_res.text[:300]}")
    js_replay_receipt = js_replay_receipt_res.json()
    js_plan_replay = _plan_progress(helpers, server, str_plan_id)
    v_recollection = [js_item for js_item in js_plan_replay.get("records", [])
                      if js_item.get("kind") == "recollection"]
    _require(len(v_recollection) == 1,
             f"重放后 recollection 记录数={len(v_recollection)}")
    _require(js_plan_replay["recollection_progress"][0]["qualified_count"] == 1,
             f"重放后 qualified_count 非 1：{js_plan_replay['recollection_progress']}")
    _require(len([js_item for js_item in js_plan_replay.get("records", [])
                  if isinstance(js_item, dict)]) == n_records_before + 1,
             "重放后 AL 账本行数不是 +1")
    js_replay_origin = next(
        js_item.get("collection_feedback_origin", {})
        for js_item in js_plan_replay.get("records", [])
        if int(js_item.get("seq", 0)) == n_record_seq)

    b_same_origin = (
        js_first_receipt.get("collection_task_id")
        == js_replay_receipt.get("collection_task_id") == str_task_id
        and js_first_receipt.get("closure_id")
        == js_replay_receipt.get("closure_id") == str_closure_id
        and js_first_receipt.get("batch_id")
        == js_replay_receipt.get("batch_id") == str_batch
        and js_replay_origin.get("collection_task_id") == str_task_id
        and js_replay_origin.get("closure_id") == str_closure_id
        and js_replay_origin.get("collection_batch_id") == str_batch)
    b_same_artifact = (
        js_first_receipt.get("artifact") == js_artifact
        and js_replay_receipt.get("artifact") == js_artifact
        and js_first_receipt.get("artifact_sha256") == str_artifact_sha
        and js_replay_receipt.get("artifact_sha256") == str_artifact_sha)
    _require(b_same_origin, "重放回执 origin 漂移")
    _require(b_same_artifact, "重放回执 artifact 固定包引用未保持")
    _require(b_local_artifact, "冷副本本地回执 artifact 固定包引用不一致")

    js_evidence["feedback"] = {
        "record_seq": n_record_seq,
        "plan_id": str_plan_id,
        "revision": int(js_ctx["plan_ref"].get("revision", 1)),
        "origin": {"collection_task_id": js_first_receipt.get("collection_task_id"),
                   "collection_task_revision":
                       js_first_receipt.get("collection_task_revision"),
                   "closure_id": js_first_receipt.get("closure_id"),
                   "collection_batch_id": js_first_receipt.get("batch_id"),
                   "episode_id": js_ctx["facts"]["episode_id"]},
        "artifact": js_artifact,
        "artifact_sha256": str_artifact_sha,
        "qualified_count_before": 0,
        "qualified_count_after": 1,
        "replay": {"new_idempotency_key": True,
                   "record_seq": int(js_replay["record_seq"]),
                   "qualified_count": 1,
                   "recollection_records": len(v_recollection),
                   "same_origin": b_same_origin,
                   "same_artifact_sha256": b_same_artifact,
                   "first_receipt_artifact_sha256":
                       js_first_receipt.get("artifact_sha256"),
                   "replay_receipt_artifact_sha256":
                       js_replay_receipt.get("artifact_sha256")},
        "ledger": {"records_before": n_records_before,
                   "records_after": len([js_item for js_item in
                                         js_plan_replay.get("records", [])
                                         if isinstance(js_item, dict)]),
                   "duplicate_credit": False},
    }
    js_evidence["snapshot"] = {
        "victim": str_victim,
        "frozen_before_receipt": True,
        "cold_copy": {"copied_before_receipt": True,
                      "live_root_preserved": str(map_live_roots[str_victim]),
                      "stale_root": str(path_stale_root)},
        "source_export": {"event": js_export.get("event"),
                          "index": js_export.get("index"),
                          "term": js_export.get("term")},
        "receipt_commit_index": n_commit_receipt,
        "leader_applied_at_receipt": n_applied_receipt,
        "leader_applied_after_fill": n_leader_applied_after,
        "sender_applied_after_install": n_sender_applied,
        "leader_commit_after_fill": n_leader_commit_after,
        "victim_offline": {"last_index": n_victim_last,
                           "last_applied": js_raft.get("last_applied"),
                           "snapshot_index": js_raft.get("snapshot_index"),
                           "snapshot_term": js_raft.get("snapshot_term"),
                           "strictly_below": True},
        "install_ack": {"event": js_install.get("event"),
                        "node_id": str_sender,
                        "peer": js_install.get("peer"),
                        "snapshot_index": n_install_index,
                        "chunked": js_install.get("chunked")},
        "victim_after": {"snapshot_index": n_snapshot_index,
                         "snapshot_term": n_snapshot_term,
                         "last_applied": n_last_applied,
                         "local_receipt_readable": True,
                         "local_qualified_count": 1,
                         "local_artifact_matches": b_local_artifact},
        "term_matches_source_export": n_snapshot_term == js_export.get("term"),
        "self_export_disabled": True,
        "fill_commands": n_fill,
    }
    _stage(js_evidence, "feedback-exactly-once", "settled")
    _stage(js_evidence, "snapshot-install", "settled")


# ---------------------------------------------------------------------------
# 阶段：failover-restart
# ---------------------------------------------------------------------------

def stage_failover_restart(js_evidence: dict, js_cluster, helpers, path_root: Path,
                           server, map_headers: dict) -> None:
    js_feedback = js_evidence.get("feedback") or {}
    str_task_id = js_feedback.get("origin", {}).get("collection_task_id", "")
    str_closure_id = js_feedback.get("origin", {}).get("closure_id", "")
    str_batch = js_feedback.get("origin", {}).get("collection_batch_id", "")
    js_artifact = js_feedback.get("artifact")
    str_artifact_sha = js_feedback.get("artifact_sha256")
    _require(isinstance(js_artifact, dict) and bool(str_artifact_sha),
             f"failover 阶段缺少固定 artifact 证据：{js_feedback}")

    # 1) 证明旧 Leader 停机时已选出新 Leader；此窗口内不做任何 cv>=5 业务写。
    str_leader_before = _wait_leader(js_cluster, matrix.k_nodes)
    js_cluster.stop(str_leader_before)
    v_active = [node for node in matrix.k_nodes if node != str_leader_before]
    _wait_ready(js_cluster, v_active)
    str_leader_after = _wait_leader(js_cluster, v_active)
    _require(str_leader_after != str_leader_before, "换主后 Leader 未变化")
    n_term_down = _settled_gauge(js_cluster, str_leader_after, "sp_raft_term")
    _require(n_term_down is not None and n_term_down > 0,
             f"旧 Leader 停机时新 Leader term 非正：{n_term_down!r}")
    js_report_down = _membership_report(js_cluster, v_active)
    _require((js_report_down.get("leaders") or []) == [str_leader_after],
             f"旧 Leader 停机时成员视图 Leader 不一致：{js_report_down}")

    # 2) 恢复旧成员后再做已授权的新业务写；旧成员不得抢回领导权。
    js_cluster.start(str_leader_before)
    _wait_ready(js_cluster, matrix.k_nodes)
    str_leader_final = _wait_leader(js_cluster, matrix.k_nodes)
    _require(str_leader_final == str_leader_after,
             f"恢复旧成员后领导权被抢回：{str_leader_after}->{str_leader_final}")
    map_headers_final = _login_on(js_cluster, str_leader_final)
    server_final = _server_view(js_cluster, str_leader_final, path_root,
                                map_headers_final, server.label)

    # 3) 新 Leader 上以新幂等键重放同一固定产物，并核对 AL 账本/基数与回执。
    # 同一闭包/批次的固定内容必须连 reason 一并逐字节一致，否则会 409
    # record_conflict（reason 属于内容摘要）。
    js_body = {"batch_id": str_batch, "artifact": js_artifact,
               "reason": "按不可变结项批次回填主动学习复采结果"}
    js_replay_new_res = _feedback_retry(
        helpers, server_final, str_task_id, str_closure_id, "cvc-failover-replay",
        js_body)
    _require(js_replay_new_res.status_code in (200, 201),
             f"新 Leader 重放失败 {js_replay_new_res.status_code}: "
             f"{js_replay_new_res.text[:300]}")
    js_replay_new = js_replay_new_res.json()
    _require(int(js_replay_new.get("record_seq", 0)) == js_feedback.get("record_seq"),
             f"新 Leader 重放 record_seq 漂移：{js_replay_new}")
    js_new_receipt_res = helpers.plan_feedback._receipt(
        server_final, str_task_id, str_closure_id, str_batch)
    _require(js_new_receipt_res.status_code == 200,
             f"新 Leader 回执不可读 {js_new_receipt_res.status_code}: "
             f"{js_new_receipt_res.text[:300]}")
    js_new_receipt = js_new_receipt_res.json()
    js_new_plan = _plan_progress(helpers, server_final, js_feedback.get("plan_id", ""))
    v_new_recollection = [js_item for js_item in js_new_plan.get("records", [])
                          if js_item.get("kind") == "recollection"]
    b_new_receipt = (int(js_new_receipt.get("record_seq", 0))
                     == js_feedback.get("record_seq")
                     and js_new_receipt.get("artifact") == js_artifact
                     and js_new_receipt.get("artifact_sha256") == str_artifact_sha)
    b_new_ledger = (len([js_item for js_item in js_new_plan.get("records", [])
                         if isinstance(js_item, dict)])
                    == (js_feedback.get("ledger") or {}).get("records_after")
                    and len(v_new_recollection) == 1
                    and js_new_plan["recollection_progress"][0]["qualified_count"] == 1)
    _require(b_new_receipt, f"新 Leader 回执未保持固定 artifact/record_seq：{js_new_receipt}")
    _require(b_new_ledger, f"新 Leader AL 账本/基数漂移：{js_new_plan.get('recollection_progress')}")

    # 4) 三节点在线时做新业务写并验证 3 副本；随后整组重启验证持久化。
    v_objects = js_cluster.write_objects(map_headers_final, str_leader_final, 1,
                                         "cvc-failover")
    v_objects = js_cluster.verify_objects(map_headers_final, v_objects, matrix.k_nodes)
    _require(all(js_object.get("replicas_verified") == 3
                 for js_object in v_objects),
             f"换主后新业务写未达到 3 副本：{v_objects}")

    js_cluster.stop_all()
    js_cluster.start_all()
    _wait_ready(js_cluster, matrix.k_nodes)
    str_leader_restart = _wait_leader(js_cluster, matrix.k_nodes)
    map_headers_restart = _login_on(js_cluster, str_leader_restart)
    server_restart = _server_view(js_cluster, str_leader_restart, path_root,
                                  map_headers_restart, server.label)
    v_all = js_cluster.verify_objects(map_headers_restart, v_objects, matrix.k_nodes)
    _require(all(js_object.get("replicas_verified") == 3 for js_object in v_all),
             f"重启后对象未达到 3 副本：{v_all}")
    b_watermark = js_cluster.wait_watermark(matrix.k_nodes,
                                            matrix.k_collection_new_cv, 90)
    _require(b_watermark, f"重启后 cv22 水位未保留：{_watermark(js_cluster, matrix.k_nodes)}")
    js_restart_receipt = helpers.plan_feedback._receipt(
        server_restart, str_task_id, str_closure_id, str_batch)
    _require(js_restart_receipt.status_code == 200
             and int(js_restart_receipt.json().get("record_seq", 0))
             == js_feedback.get("record_seq")
             and js_restart_receipt.json().get("artifact") == js_artifact
             and js_restart_receipt.json().get("artifact_sha256") == str_artifact_sha,
             f"重启后回执不可读/漂移：{js_restart_receipt.status_code} "
             f"{js_restart_receipt.text[:300]}")

    js_evidence["failover"] = {
        "leader_before": str_leader_before,
        "leader_after": str_leader_after,
        "leader_final": str_leader_final,
        "leader_down_term": n_term_down,
        "new_leader_replay": {
            "record_seq": int(js_replay_new.get("record_seq", 0)),
            "receipt_artifact_matches": b_new_receipt,
            "ledger_cardinality_matches": b_new_ledger,
            "recollection_records": len(v_new_recollection),
            "qualified_count": 1},
        "post_failover_write": {"blob_id": v_objects[0]["blob_id"],
                                "acknowledged": True,
                                "replicas_verified": 3},
        "restart": {"all_ready": True,
                    "watermark": matrix.k_collection_new_cv,
                    "receipt_readable": True,
                    "objects_readable": True},
    }
    _stage(js_evidence, "failover-restart", "settled")


# ---------------------------------------------------------------------------
# 阶段：旧二进制拒绝重开 cv22 持久状态（可选）
# ---------------------------------------------------------------------------

def stage_old_reopen(js_evidence: dict, js_cluster, path_old: Path,
                     path_root: Path) -> None:
    js_cluster.stop_all()
    path_source = js_cluster.m_map_root["node-1"]
    path_old_root = path_root / "cv22-old-reopen"
    path_copy = path_old_root / "node-1"
    if path_old_root.exists():
        shutil.rmtree(path_old_root)
    path_copy.parent.mkdir(parents=True, exist_ok=True)
    shutil.copytree(path_source, path_copy)
    js_old_cluster = matrix.ProbeCluster(
        path_old_root, {"node-1": path_old}, ["node-1"],
        map_extra_env={"SNAPSHOT_THRESHOLD": "10000000"},
        b_isolate_audit_log=True)
    try:
        js_old_cluster.start("node-1")
        tp_deadline = time.monotonic() + 60.0
        n_ready_status = 0
        v_events: list = []
        while time.monotonic() < tp_deadline:
            n_ready_status, _ = js_old_cluster.ready("node-1")
            v_events = [js_event for js_event in js_old_cluster.log_events("node-1")
                        if js_event.get("event") == "engine.command_version_rejected"]
            if not js_old_cluster.alive("node-1") or v_events:
                break
            time.sleep(0.3)
        js_event = v_events[0] if v_events else {}
        b_rejected = bool(js_event) and (
            js_event.get("required_command_version") == matrix.k_collection_new_cv
            and js_event.get("supported_command_version") == matrix.k_collection_old_cv)
        js_evidence["old_reopen"] = {
            "rejected": b_rejected,
            "alive": js_old_cluster.alive("node-1"),
            "ready_status": n_ready_status,
            "required_command_version": js_event.get("required_command_version"),
            "supported_command_version": js_event.get("supported_command_version"),
            "startup_event": js_event,
        }
        _require(b_rejected,
                 f"旧 cv16 二进制未明确拒绝 cv22 持久状态：{v_events[:3]}")
        _stage(js_evidence, "old-cv16-reopen-rejected", "settled")
    finally:
        js_old_cluster.close()


# ---------------------------------------------------------------------------
# 入口
# ---------------------------------------------------------------------------

def run(js_evidence: dict, args) -> None:
    js_evidence["scope"] = "collection-cv-upgrade"
    path_old = Path(args.old_bin).resolve()
    path_new = Path(args.current_bin).resolve()
    js_old = matrix.binary_identity(path_old)
    js_new = matrix.binary_identity(path_new)
    _require(js_old["sha256"] != js_new["sha256"],
             "新旧二进制内容相同，不能作为采集工作流跨版本探针")
    n_old_cv = int(getattr(args, "old_command_version", 0) or 0)
    str_baseline = (getattr(args, "baseline_commit", "") or "").strip()
    str_candidate = (getattr(args, "candidate_sha256", "") or "").strip().lower()
    _require(matrix._is_full_hex(str_baseline, 40),
             "缺少显式候选源码提交（--baseline-commit 完整 40 位）；不得回退到 git HEAD")
    _require(matrix._is_full_hex(str_candidate, 64),
             "缺少显式候选二进制 SHA（--candidate-sha256 完整 64 位）")
    _require(js_new["sha256"] == str_candidate,
             f"候选二进制实际 SHA 与钉住值不符：{js_new['sha256']} vs {str_candidate}")
    _require(n_old_cv == matrix.k_collection_old_cv,
             f"旧二进制命令版本必须显式钉住为 {matrix.k_collection_old_cv}：{n_old_cv!r}")
    js_evidence.update(
        scope="collection-cv-upgrade",
        baseline_commit=str_baseline,
        candidate_sha256=str_candidate,
        binaries={"old": {**js_old, "command_version": n_old_cv},
                  "new": {**js_new, "command_version": matrix.k_collection_new_cv}},
        stages={}, credentials_redacted=True)
    path_root = matrix._prepare_root(args.root)
    helpers = _import_tests(path_new)
    js_cluster = matrix.ProbeCluster(
        path_root, {str_node: path_old for str_node in matrix.k_nodes},
        list(matrix.k_nodes),
        map_extra_env={**matrix.k_snapshot_env, "EXPIRE_SWEEP_SECONDS": "3600"},
        b_seed_bootstrap=True, b_isolate_audit_log=True)
    str_stage = "all-old-cv16"
    try:
        (server, map_headers, str_leader, str_label, str_plan_id,
         str_confirmed_at) = stage_all_old(
            js_evidence, js_cluster, helpers, path_root)
        str_stage = "mixed-cv17-rejected"
        stage_mixed(js_evidence, js_cluster, helpers, path_old, path_new,
                    map_headers)
        str_stage = "complete-upgrade"
        stage_complete_upgrade(js_evidence, js_cluster, path_new)
        # 全量升级后先等 Leader/term 稳定，再建立会话并取回精确 plan_ref。
        str_leader = _wait_stable_leader(js_cluster)
        map_headers = _login_on(js_cluster, str_leader)
        server = _server_view(js_cluster, str_leader, path_root, map_headers, str_label)
        js_plan_ref = _plan_ref_on_new_leader(helpers, server, str_plan_id)
        js_evidence["old_cluster"]["plan"]["sha256"] = js_plan_ref["sha256"]
        js_evidence["old_cluster"]["plan"]["revision"] = int(js_plan_ref["revision"])
        js_evidence["cv19_source_plan"] = {
            "plan_id": str_plan_id, "revision": int(js_plan_ref["revision"]),
            "sha256": js_plan_ref["sha256"],
            "retrieved_from": "all-new-leader"}
        str_stage = "all-new-cv17-22-writes"
        js_ctx = stage_writes(js_evidence, js_cluster, helpers, path_root, server,
                              map_headers, str_leader, str_plan_id, js_plan_ref,
                              str_confirmed_at)
        str_stage = "feedback-exactly-once"
        _restart_with_snapshot_maintenance(js_cluster)
        stage_feedback_and_snapshot(js_evidence, js_cluster, helpers, path_root,
                                    server, map_headers, str_leader, js_ctx)
        str_stage = "failover-restart"
        stage_failover_restart(js_evidence, js_cluster, helpers, path_root, server,
                               map_headers)
        # 可选阶段：旧二进制拒绝重开。失败不伪造 settled。
        try:
            stage_old_reopen(js_evidence, js_cluster, path_old, path_root)
        except Exception as errorException:  # noqa: BLE001 - 可选阶段如实记录
            _stage(js_evidence, "old-cv16-reopen-rejected", "blocked",
                   f"{type(errorException).__name__}: {errorException}")
    except Exception as errorException:
        if _stage_status(js_evidence, str_stage) != "settled":
            _stage(js_evidence, str_stage, "blocked",
                   f"{type(errorException).__name__}: {errorException}")
        raise
    finally:
        js_cluster.close()


def _stage_status(js_evidence: dict, str_name: str) -> str:
    js_stage = (js_evidence.get("stages") or {}).get(str_name) or {}
    return js_stage.get("status", "")
