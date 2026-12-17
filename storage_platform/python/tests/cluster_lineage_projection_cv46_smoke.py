#!/usr/bin/env python3
"""CV46 disjoint 运行期验收（真实本地进程；opt-in，不被 pytest 自动收集）。

目的（只补 planner fixture 覆盖不到的生产路径）：

1. 用 Membership live `command_version` 预检二进制；全部 <46 时 **NOT_EXECUTED**
   （exit 2），旧重建路径跑通也不得计为通过。
2. 用既有 package/import HTTP 夹具制造真实冲突，并执行 public ``REJECT_ALL``。
3. 在关闭前抓固定查询报告/导出基线（old query evidence）；关闭后抓 pinned/当前报告，
   固定 `REJECT_ALL` 的精确 `valid_to_seq`。
4. 调用实际 public ``POST /v1/admin/lineage/rebuilds`` **两次**；使用既有
   `kind: REBUILD` 接口，不同 Idempotency-Key 要求不同 maintenance ID、progress/终态。
   第一次前后用 `sp_commands_max_version` 证明 <46 → >=46。重建后：
   - pinned 旧视图保留精确关闭 `valid_to_seq`，当前查询看不到已关闭边；
   - closure waterline 新查询为负；
   - 旧查询报告/导出仍可读且稳定字段与 `report_sha256` 不变；
   - 旧查询边的 evidence 仍可 GET。
5. 停当前 Leader，新 Leader/同盘继续读取旧查询/导出和 evidence，再拉起旧 Leader
   follower，三节点一致。

运行前提：

    SP_TEST_SERVER_BIN=/abs/path/storage-server \
      python3 python/tests/cluster_lineage_projection_cv46_smoke.py

不新增/不信任任何 invented lineage capability 字段。preflight 用 Membership live
`command_version`：所有节点 ≥46 才继续；全部低于 46 → NOT_EXECUTED。实际非 legacy 证明用
`/metrics` 的 `sp_commands_max_version`：第一次 public rebuild 前必须存在且 <46，完成后
所有在跑节点必须 ≥46，否则本 opt-in gate 直接失败（exit 1）。

maintenance task 继续使用既有 JSON 契约（`kind: REBUILD`/现有字段），不要求新 kind、
active/building 或 capability 字段。两次 rebuild 用不同 Idempotency-Key，必须得到不同
maintenance ID，并观测 progress/终态。
"""

from __future__ import annotations

import hashlib
import json
import os
import shutil
import sys
import tempfile
import time
import traceback
from pathlib import Path

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

import cluster_membership_smoke as cm  # noqa: E402
import cluster_lineage_failover_smoke as fl  # noqa: E402

k_cv46 = 46
k_metric_max_version = "sp_commands_max_version"
k_max_wait_seconds = 180.0


class SmokeError(RuntimeError):
    """已执行断言失败；退出码 1。"""


class NotExecutedError(RuntimeError):
    """缺少 CV46 现场/二进制；退出码 2，绝不当作通过。"""


def _pass(str_message: str) -> None:
    print(f"PASS: {str_message}")


def _preflight_membership_cv(cluster, n_required: int = k_cv46) -> None:
    """用 Membership live command_version 预检二进制；全部低于要求即 NOT_EXECUTED。"""
    map_cv = {}
    for str_node in cm.k_nodes:
        js = cluster.probe_membership(str_node)
        n_cv = js.get("command_version") if isinstance(js, dict) else None
        map_cv[str_node] = n_cv if isinstance(n_cv, int) and not isinstance(n_cv, bool) else None
    v_known = [n_cv for n_cv in map_cv.values() if n_cv is not None]
    if not v_known:
        raise NotExecutedError("Membership 未返回可读 command_version")
    if len(v_known) != len(cm.k_nodes):
        raise SmokeError(f"Membership command_version 不完整: {map_cv!r}")
    if all(n_cv < n_required for n_cv in v_known):
        raise NotExecutedError(
            f"Membership live command_version 全部 < {n_required}，不是 CV46 二进制: {map_cv!r}")
    if any(n_cv < n_required for n_cv in v_known):
        raise SmokeError(
            f"Membership command_version 混合，存在 < {n_required} 的节点: {map_cv!r}")
    _pass(f"Membership 预检：三节点 live command_version={map_cv}，均 >= {n_required}")


def _metric_max_version(cluster, str_node: str):
    n_value = cluster.metric(str_node, k_metric_max_version)
    if n_value is None:
        return None
    try:
        return int(n_value)
    except (TypeError, ValueError):
        return None


def _assert_metric_below(cluster, v_nodes, n_limit: int, str_label: str,
                         n_timeout: float = 10.0) -> None:
    tp_deadline = time.monotonic() + float(n_timeout)
    map_values = {}
    while time.monotonic() < tp_deadline:
        map_values = {str_node: _metric_max_version(cluster, str_node)
                      for str_node in v_nodes}
        if all(n_value is not None for n_value in map_values.values()):
            break
        time.sleep(0.3)
    if any(n_value is None for n_value in map_values.values()):
        raise SmokeError(
            f"{str_label}: {k_metric_max_version} 缺失: {map_values!r}；"
            "显式 opt-in gate 不通过")
    if any(n_value >= n_limit for n_value in map_values.values()):
        raise SmokeError(
            f"{str_label}: {k_metric_max_version} 已 >= {n_limit}（{map_values!r}）；"
            "无法证明是本轮第一次 CV46 应用")
    _pass(f"{str_label}: {k_metric_max_version} 存在且 < {n_limit}（{map_values}）")


def _wait_metric_at_least(cluster, v_nodes, n_required: int, n_timeout: float = 60.0,
                          str_label: str = "") -> None:
    tp_deadline = time.monotonic() + float(n_timeout)
    map_last = {}
    while time.monotonic() < tp_deadline:
        map_last = {str_node: _metric_max_version(cluster, str_node) for str_node in v_nodes}
        if all(n_value is not None and n_value >= n_required
               for n_value in map_last.values()):
            _pass(f"{str_label}: {k_metric_max_version} 达到 >= {n_required}（{map_last}）")
            return
        time.sleep(0.3)
    raise SmokeError(
        f"{str_label}: {k_metric_max_version} 未在 {n_timeout:g}s 内达到 >= {n_required}；"
        f"最后一次 {map_last!r}；显式 opt-in gate 不通过")


def _sha(str_text: str) -> str:
    return hashlib.sha256(str_text.encode("utf-8")).hexdigest()


def _training_variant(str_tag: str, str_run_id: str, str_ckpt_run_id: str,
                      str_ckpt_digest: str, str_snapshot_id: str):
    js_training_run = fl._mk_training_run_payload(
        str_run_id, "attempt-000", str_snapshot_id,
        _sha(f"snapshot:{str_snapshot_id}"), _sha(f"config:{str_tag}"),
        str_ckpt_run_id, "attempt-000", 10, str_ckpt_digest)
    js_checkpoint = {
        "schema_version": 1,
        "run_id": str_ckpt_run_id,
        "attempt_id": "attempt-000",
        "step": 10,
        "inventory_file": "inventories/cv46-checkpoint.json",
        "inventory_sha256": str_ckpt_digest,
    }
    return js_training_run, js_checkpoint


def _submit_import(cluster, map_headers, str_node: str, js_body: dict,
                   str_key: str) -> dict:
    st, js = cm.http_request(
        "POST", cluster.http_url(str_node, "/v1/lineage/imports"), js_body,
        {**map_headers, "Idempotency-Key": str_key}, timeout=60)
    if st != 202:
        raise SmokeError(f"import create HTTP {st}: {js!r}")
    if not isinstance(js, dict) or not js.get("import_id"):
        raise SmokeError(f"import create 缺少 import_id: {js!r}")
    return fl._poll_import(cluster, map_headers, js["import_id"], str_node)


def _publish_conflicting_imports(cluster, map_headers, str_node: str,
                                 str_run_id: str, str_ckpt_run_id: str,
                                 str_ckpt_digest: str):
    """同一 training_run identity 的两个 payload → 一个 OPEN conflict。"""
    str_tag = "cv46-conflict"
    js_train_a, js_ckpt = _training_variant(
        str_tag, str_run_id, str_ckpt_run_id, str_ckpt_digest, "snapshot-cv46-a")
    js_body_a = fl._build_seed_package(
        cluster, map_headers, str_tag, f"robot/cv46/{str_tag}/attempt-001",
        str_node, js_training_run=js_train_a, js_checkpoint=js_ckpt)
    js_task_a = _submit_import(cluster, map_headers, str_node, js_body_a,
                               "cv46-import-conflict-a")
    fl._assert_import_succeeded(cluster, map_headers, js_task_a["import_id"], str_node)
    _pass(f"第一个 training_run 导入 SUCCEEDED（import={js_task_a['import_id']}）")

    js_train_b, js_ckpt_b = _training_variant(
        str_tag, str_run_id, str_ckpt_run_id, str_ckpt_digest, "snapshot-cv46-b")
    js_body_b = fl._build_seed_package(
        cluster, map_headers, str_tag, f"robot/cv46/{str_tag}/attempt-001",
        str_node, js_training_run=js_train_b, js_checkpoint=js_ckpt_b)
    js_task_b = _submit_import(cluster, map_headers, str_node, js_body_b,
                               "cv46-import-conflict-b")
    if js_task_b.get("state") != "PARTIAL":
        raise SmokeError(f"第二个导入未成为 PARTIAL: {js_task_b!r}")
    n_conflict = (js_task_b.get("current_counts") or {}).get("conflict")
    if n_conflict != 1:
        raise SmokeError(f"第二个导入 conflict 计数不是 1: {js_task_b!r}")
    _pass(f"第二个 training_run 导入 PARTIAL/conflict=1（import={js_task_b['import_id']}）")


def _get_open_conflict(cluster, map_headers, str_node: str) -> dict:
    st, js = cm.http_request(
        "GET", cluster.http_url(str_node, "/v1/lineage/conflicts?state=OPEN"),
        map_headers=map_headers, timeout=10)
    if st != 200 or not isinstance(js, dict):
        raise SmokeError(f"conflicts list HTTP {st}: {js!r}")
    v_items = [js_item for js_item in (js.get("items") or [])
               if isinstance(js_item, dict) and js_item.get("state") == "OPEN"]
    if len(v_items) != 1:
        raise SmokeError(f"要求恰好 1 个 OPEN conflict，实际 {len(v_items)}: {v_items!r}")
    js_conflict = v_items[0]
    if not isinstance(js_conflict.get("variants"), list) or len(js_conflict["variants"]) != 2:
        raise SmokeError(f"conflict variants 不是 2 条: {js_conflict!r}")
    return js_conflict


def _resolve_reject_all(cluster, map_headers, str_node: str, js_conflict: dict) -> None:
    st, js = cm.http_request(
        "POST",
        cluster.http_url(str_node,
                         f"/v1/lineage/conflicts/{js_conflict['conflict_id']}/resolve"),
        {"expected_revision": js_conflict["revision"],
         "decision": "REJECT_ALL",
         "selected_record_sha256": None,
         "reason": "CV46 acceptance: reject both variants"},
        {**map_headers, "Idempotency-Key": "cv46-reject-all"},
        timeout=30)
    if st != 200 or not isinstance(js, dict) or js.get("state") != "RESOLVED":
        raise SmokeError(f"REJECT_ALL 失败 HTTP {st}: {js!r}")
    _pass(f"REJECT_ALL 已提交（conflict={js_conflict['conflict_id']}）")


def _assert_edge_absent(js_report: dict, str_type: str, str_from: str,
                        str_to: str, str_label: str) -> None:
    js_edge = fl._find_edge(js_report, str_type, str_from, str_to)
    if js_edge is not None:
        raise SmokeError(f"{str_label}: 已关闭边仍然可见: {js_edge!r}")


def _assert_evidence_readable(cluster, map_headers, str_node: str,
                              v_evidence_ids) -> None:
    for str_evidence in v_evidence_ids:
        st, js = cm.http_request(
            "GET", cluster.http_url(str_node, f"/v1/lineage/evidence/{str_evidence}"),
            map_headers=map_headers, timeout=10)
        if st != 200 or not isinstance(js, dict):
            raise SmokeError(f"evidence {str_evidence} HTTP {st}: {js!r}")
        if js.get("evidence_id") != str_evidence:
            raise SmokeError(f"evidence {str_evidence} 身份漂移: {js!r}")


def _fresh_pinned_trace(cluster, map_headers, str_node: str, js_root: dict,
                        n_as_of: int, str_idempotency_key: str,
                        str_label: str) -> dict:
    """POST 一个全新的、固定 as_of 的 trace；返回完整分页合成报告。

    不比较 query_id/report_sha/observed_at：同一秒内相同报告字节可能得到相同 query_id。
    这里只比较服务端返回的 as_of、语义边 id 与边有效区间。
    """
    st, by_first = cm.http_request(
        "POST", cluster.http_url(str_node, "/v1/lineage/trace"),
        {"root": js_root, "as_of_registration_seq": int(n_as_of)},
        {**map_headers, "Idempotency-Key": str_idempotency_key},
        timeout=30, b_binary=True)
    if st != 200:
        raise SmokeError(f"{str_label}: fresh pinned trace HTTP {st}: {by_first!r}")
    try:
        js_first = json.loads(bytes(by_first).decode("utf-8")) if by_first else {}
    except (TypeError, UnicodeDecodeError, json.JSONDecodeError) as exc:
        raise SmokeError(f"{str_label}: fresh pinned trace 响应不是合法 JSON: {exc}") from exc
    if not isinstance(js_first, dict) or not js_first.get("query_id"):
        raise SmokeError(f"{str_label}: fresh pinned trace 缺少 query_id: {js_first!r}")
    if js_first.get("as_of_registration_seq") != int(n_as_of):
        raise SmokeError(
            f"{str_label}: 服务端 as_of={js_first.get('as_of_registration_seq')!r} "
            f"不是请求固定的 {n_as_of}")
    map_rows, js_meta = fl._read_all_report_pages(
        cluster, map_headers, str_node, js_first["query_id"], fl.k_post_query_limit)
    fl._assert_post_meta_aligned(js_first, js_meta, str_label)
    fl._assert_pages_complete(map_rows, js_meta, str_label)
    fl._assert_root_aligned(js_first, map_rows, js_root, "trace")
    js_full = dict(js_first)
    for str_key in fl.k_page_row_keys:
        js_full[str_key] = map_rows[str_key]
    js_full["counts"] = js_meta.get("counts")
    js_full["has_next_page"] = False
    js_full["next_cursor"] = None
    return js_full


def _assert_edge_active_at(js_report: dict, str_type: str, str_from: str, str_to: str,
                           n_as_of: int, js_pre_edge: dict, str_label: str,
                           n_expected_valid_to=None) -> dict:
    js_edge = fl._find_edge(js_report, str_type, str_from, str_to)
    if js_edge is None:
        raise SmokeError(f"{str_label}: pinned as_of={n_as_of} 看不到历史 {str_type} 边")
    str_pre_relation = js_pre_edge.get("relation_id")
    if isinstance(str_pre_relation, str) and str_pre_relation:
        if js_edge.get("relation_id") != str_pre_relation:
            raise SmokeError(
                f"{str_label}: relation_id 漂移 "
                f"{js_edge.get('relation_id')!r} != {str_pre_relation!r}")
    elif js_edge.get("relation_id") != js_pre_edge.get("relation_id"):
        raise SmokeError(f"{str_label}: relation_id 不一致: {js_edge!r} vs {js_pre_edge!r}")
    n_valid_from = js_edge.get("valid_from_seq")
    if n_valid_from is not None:
        if not isinstance(n_valid_from, int) or isinstance(n_valid_from, bool):
            raise SmokeError(f"{str_label}: valid_from_seq 类型非法: {js_edge!r}")
        if n_valid_from > int(n_as_of):
            raise SmokeError(
                f"{str_label}: pinned as_of={n_as_of} 处边尚未生效 "
                f"(valid_from_seq={n_valid_from})")
    n_valid_to = js_edge.get("valid_to_seq")
    if n_expected_valid_to is not None:
        if not isinstance(n_valid_to, int) or isinstance(n_valid_to, bool):
            raise SmokeError(
                f"{str_label}: 要求 valid_to_seq={n_expected_valid_to}，"
                f"但报告为 {n_valid_to!r}: {js_edge!r}")
        if n_valid_to != int(n_expected_valid_to):
            raise SmokeError(
                f"{str_label}: 关闭水位漂移 {n_valid_to!r} != {n_expected_valid_to!r}")
    if n_valid_to is not None:
        if not isinstance(n_valid_to, int) or isinstance(n_valid_to, bool):
            raise SmokeError(f"{str_label}: valid_to_seq 类型非法: {js_edge!r}")
        if n_valid_to <= int(n_as_of):
            raise SmokeError(
                f"{str_label}: pinned as_of={n_as_of} 处边已关闭 "
                f"(valid_to_seq={n_valid_to})")
    if "valid_from_seq" not in js_edge or "valid_to_seq" not in js_edge:
        raise SmokeError(f"{str_label}: 报告边缺少有效区间字段: {js_edge!r}")
    if "valid_from_seq" in js_pre_edge and (
            js_edge.get("valid_from_seq") != js_pre_edge.get("valid_from_seq")):
        raise SmokeError(
            f"{str_label}: valid_from_seq 语义漂移 "
            f"{js_edge.get('valid_from_seq')!r} != {js_pre_edge.get('valid_from_seq')!r}")
    v_pre_evidence = sorted(js_pre_edge.get("evidence_ids") or [])
    v_evidence = sorted(js_edge.get("evidence_ids") or [])
    if v_pre_evidence and v_evidence != v_pre_evidence:
        raise SmokeError(
            f"{str_label}: evidence_ids 语义漂移 {v_evidence!r} != {v_pre_evidence!r}")
    return js_edge


def _run_public_rebuild(cluster, map_headers, str_node: str,
                        str_idempotency_key: str) -> dict:
    st, js = cm.http_request(
        "POST", cluster.http_url(str_node, "/v1/admin/lineage/rebuilds"),
        {"project_id": cm.k_project},
        {**map_headers, "Idempotency-Key": str_idempotency_key},
        timeout=120)
    if st not in (200, 202) or not isinstance(js, dict):
        raise SmokeError(f"public rebuild HTTP {st}: {js!r}")
    str_task_id = js.get("maintenance_id")
    if not isinstance(str_task_id, str) or len(str_task_id) != 32:
        raise SmokeError(f"public rebuild 缺少 maintenance_id: {js!r}")
    if js.get("kind") != "REBUILD":
        raise SmokeError(
            f"public rebuild 既有契约 kind 不是 REBUILD: {js.get('kind')!r}")
    tp_deadline = time.monotonic() + k_max_wait_seconds
    js_last = js
    while time.monotonic() < tp_deadline:
        st, js_last = cm.http_request(
            "GET", cluster.http_url(str_node,
                                    f"/v1/admin/lineage/rebuilds/{str_task_id}"),
            map_headers=map_headers, timeout=10)
        if st != 200 or not isinstance(js_last, dict):
            raise SmokeError(f"public rebuild status HTTP {st}: {js_last!r}")
        str_state = js_last.get("state")
        if str_state == "COMPLETE":
            n_revision = js_last.get("revision")
            n_processed = js_last.get("processed")
            if (not isinstance(n_revision, int) or isinstance(n_revision, bool) or
                    n_revision < 1):
                raise SmokeError(
                    f"public rebuild {str_task_id} 缺少合法 revision: {js_last!r}")
            if (not isinstance(n_processed, int) or isinstance(n_processed, bool) or
                    n_processed < 0):
                raise SmokeError(
                    f"public rebuild {str_task_id} 缺少合法 processed: {js_last!r}")
            _pass(f"public rebuild {str_task_id} COMPLETE"
                  f"（revision={n_revision}, processed={n_processed}）")
            return js_last
        if str_state in ("FAILED", "PARTIAL", "CANCELED"):
            raise SmokeError(f"public rebuild {str_task_id} 终态 {str_state}: {js_last!r}")
        time.sleep(0.3)
    raise SmokeError(f"public rebuild {str_task_id} 在 {k_max_wait_seconds:g}s 内未 COMPLETE")


def _assert_old_query_readable(cluster, map_headers, v_nodes,
                               js_report_baseline: dict, js_export_baseline: dict,
                               str_label: str) -> None:
    fl._compare_history_report(cluster, map_headers, js_report_baseline, v_nodes)
    fl._compare_export_against_baseline(
        cluster, map_headers, v_nodes, js_report_baseline["query_id"],
        js_export_baseline)
    _pass(f"{str_label}: 旧查询 report/export 在 {list(v_nodes)} 稳定可读")


def _wait_consistent_bound_headers(cluster, map_headers, v_nodes,
                                   n_timeout: float = 60.0,
                                   n_poll: float = 0.3) -> dict:
    """与 ``fl._wait_consistent`` 同一共识判据，但显式绑定本夹具的 program 会话。

    ``cluster_lineage_failover_smoke`` 的 ``_wait_consistent`` 通过模块级
    ``k_headers`` 读 capability；其默认空字典会让本夹具的换主只读检查 401。这里不修改
    对方模块的全局状态，只用同一 ``Authorization`` 发起 GET，再复用其
    ``_validate_consensus`` 的字段/一致性校验。
    """
    if not map_headers.get("Authorization"):
        raise SmokeError("换主一致性检查缺少 program Authorization")
    tp_deadline = time.monotonic() + float(n_timeout)
    map_last = {}
    str_why = "未发起轮询（超时窗口为 0）"
    while time.monotonic() < tp_deadline:
        map_last = {
            str_node: cm.http_request(
                "GET", cluster.http_url(str_node, "/v1/lineage/capability"),
                map_headers=map_headers, timeout=10)
            for str_node in v_nodes
        }
        try:
            return fl._validate_consensus(map_last)
        except ValueError as exc:
            str_why = str(exc)
            time.sleep(n_poll)
    raise fl.ConsistencyError(
        f"{n_timeout:g}s 内 {list(v_nodes)} 的 capability 未达到一致：{str_why}；"
        f"最后一次原始响应: {map_last!r}")


def _run_failover_reads(cluster, map_headers, js_baselines) -> str:
    str_leader = fl._leader_of(cluster, cm.k_nodes)
    if not str_leader:
        raise SmokeError("无法识别当前 Leader")
    cluster.stop(str_leader)
    v_rest = [str_node for str_node in cm.k_nodes if str_node != str_leader]
    if not cluster.wait_ready(v_rest, 120):
        raise SmokeError("停 Leader 后剩余节点未就绪")
    str_new_leader = cluster.wait_leader(v_rest, 90)
    if not str_new_leader or str_new_leader == str_leader:
        raise SmokeError(f"未真正换主（旧={str_leader}，新={str_new_leader!r}）")
    _wait_consistent_bound_headers(cluster, map_headers, v_rest)
    _pass(f"新 Leader={str_new_leader}，旧 Leader={str_leader} 离线")
    for js_pair in js_baselines:
        _assert_old_query_readable(cluster, map_headers, v_rest,
                                   js_pair[0], js_pair[1], "换主后")

    cluster.start(str_leader)
    if not cluster.wait_ready([str_leader], 120):
        raise SmokeError("旧 Leader 未重新就绪")
    str_leader_after = cluster.wait_leader(cm.k_nodes, 90)
    if str_leader_after != str_new_leader:
        raise SmokeError(
            f"旧 Leader 回归后 Leader 变为 {str_leader_after!r}（原新 Leader {str_new_leader!r}）")
    _wait_consistent_bound_headers(cluster, map_headers, cm.k_nodes)
    _preflight_membership_cv(cluster)
    _pass(f"旧 Leader {str_leader} 已作为 follower 回归，Leader 仍为 {str_new_leader}")
    for js_pair in js_baselines:
        _assert_old_query_readable(cluster, map_headers, cm.k_nodes,
                                   js_pair[0], js_pair[1], "旧 Leader 回归后")
    return str_new_leader


def main() -> int:
    str_bin = fl._resolve_bin_or_exit()
    if str_bin is None:
        return 2

    path_root = Path(tempfile.mkdtemp(prefix="sp-lineage-cv46-"))
    cluster = None
    b_ok = False
    b_not_executed = False
    try:
        cluster = cm.Cluster(path_root, str_bin)
        cluster.bootstrap_all()
        fl._bootstrap_user(cluster)
        cluster.start_all()
        if not cluster.wait_ready(cm.k_nodes, 120):
            raise SmokeError("三节点未就绪")
        str_active = cluster.wait_leader(cm.k_nodes, 90)
        if not str_active:
            raise SmokeError("未选出 Leader")
        map_headers = fl._login(cluster, str_active)

        _preflight_membership_cv(cluster)
        fl._enable_lineage(cluster, map_headers, str_active)
        _pass("lineage 已启用（Membership CV preflight 通过后才进入写入）")

        str_run_id = f"run-cv46-{int(time.time_ns()) % 10**12}"
        str_ckpt_run_id = f"base-{str_run_id}"
        str_ckpt_digest = _sha(f"checkpoint:{str_run_id}")
        _publish_conflicting_imports(cluster, map_headers, str_active,
                                     str_run_id, str_ckpt_run_id, str_ckpt_digest)
        js_conflict = _get_open_conflict(cluster, map_headers, str_active)
        _pass(f"OPEN conflict={js_conflict['conflict_id']} variants=2")

        # 关闭前的固定查询/导出基线。这是"旧 query evidence"。
        js_run_root = {"kind": "run", "id": str_run_id}
        js_ckpt_ref = {"kind": "checkpoint", "run_id": str_ckpt_run_id,
                       "attempt_id": "attempt-000", "step": 10,
                       "digest": str_ckpt_digest}
        js_pre = fl._create_trace_report(cluster, map_headers, js_run_root, str_active)
        str_run_node = fl._root_node_id(js_pre)
        str_ckpt_node = fl._node_id_by_ref(js_pre, js_ckpt_ref)
        if not str_ckpt_node:
            raise SmokeError("关闭前查询缺少 checkpoint 端节点")
        js_edge = fl._assert_edge_present(js_pre, "initialized_from",
                                          str_run_node, str_ckpt_node, "REJECT_ALL 前")
        v_evidence = js_edge.get("evidence_ids") or []
        n_pinned_as_of = int(js_pre.get("as_of_registration_seq") or 0)
        if n_pinned_as_of <= 0:
            raise SmokeError(f"关闭前查询缺少有效 as_of: {js_pre!r}")
        pre_report = fl._snapshot_history_report(cluster, map_headers,
                                                 js_pre["query_id"], str_active)
        pre_export = fl._snapshot_export_baseline(cluster, map_headers,
                                                  str_active, js_pre["query_id"])
        _pass(f"关闭前旧查询 query_id={js_pre['query_id']} as_of={n_pinned_as_of} "
              f"含 initialized_from 边")

        _resolve_reject_all(cluster, map_headers, str_active, js_conflict)

        js_closed_pinned = _fresh_pinned_trace(
            cluster, map_headers, str_active, js_run_root, n_pinned_as_of,
            "cv46-pinned-at-close", "REJECT_ALL 后 pinned")
        js_closed_pinned_edge = _assert_edge_active_at(
            js_closed_pinned, "initialized_from", str_run_node, str_ckpt_node,
            n_pinned_as_of, js_edge, "REJECT_ALL 后 pinned")
        n_closed_valid_to = js_closed_pinned_edge.get("valid_to_seq")
        if (not isinstance(n_closed_valid_to, int) or isinstance(n_closed_valid_to, bool) or
                n_closed_valid_to <= n_pinned_as_of):
            raise SmokeError(
                f"REJECT_ALL 后 pinned 视图缺少有效关闭水位: "
                f"valid_to_seq={n_closed_valid_to!r}, as_of={n_pinned_as_of}")
        _pass(f"REJECT_ALL 后 pinned 视图固定关闭水位 valid_to_seq={n_closed_valid_to}")

        js_closed = fl._create_trace_report(cluster, map_headers, js_run_root, str_active)
        _assert_edge_absent(js_closed, "initialized_from", str_run_node,
                            str_ckpt_node, "REJECT_ALL 后当前查询")
        closed_report = fl._snapshot_history_report(cluster, map_headers,
                                                    js_closed["query_id"], str_active)
        closed_export = fl._snapshot_export_baseline(cluster, map_headers,
                                                     str_active, js_closed["query_id"])
        _pass("REJECT_ALL 后当前查询已看不到该边，closed 报告已固定")

        # 实际 public rebuild 两次；metric 证明第一次应用的是 CV46 命令。
        _assert_metric_below(cluster, cm.k_nodes, k_cv46, "第一次 public rebuild 前")
        js_rebuild_1 = _run_public_rebuild(cluster, map_headers, str_active,
                                           "cv46-public-rebuild-1")
        _wait_metric_at_least(cluster, cm.k_nodes, k_cv46, 60.0,
                              "第一次 public rebuild 后")
        js_pinned_1 = _fresh_pinned_trace(
            cluster, map_headers, str_active, js_run_root, n_pinned_as_of,
            "cv46-pinned-after-rebuild-1", "第一次 rebuild 后 pinned")
        _assert_edge_active_at(js_pinned_1, "initialized_from", str_run_node,
                               str_ckpt_node, n_pinned_as_of, js_edge,
                               "第一次 rebuild 后 pinned", n_closed_valid_to)
        js_now_1 = fl._create_trace_report(cluster, map_headers, js_run_root, str_active)
        _assert_edge_absent(js_now_1, "initialized_from", str_run_node,
                            str_ckpt_node, "第一次 rebuild 后")
        _assert_old_query_readable(cluster, map_headers, cm.k_nodes,
                                   pre_report, pre_export, "第一次 rebuild 后")
        _assert_old_query_readable(cluster, map_headers, cm.k_nodes,
                                   closed_report, closed_export, "第一次 rebuild 后")
        _assert_evidence_readable(cluster, map_headers, str_active, v_evidence)
        _pass("第一次 public rebuild 后：closed 边仍关闭，旧 query/export/evidence 可读")

        js_rebuild_2 = _run_public_rebuild(cluster, map_headers, str_active,
                                           "cv46-public-rebuild-2")
        if js_rebuild_1.get("maintenance_id") == js_rebuild_2.get("maintenance_id"):
            raise SmokeError("两次 public rebuild 返回同一 task id，不是两次实际重建")
        js_pinned_2 = _fresh_pinned_trace(
            cluster, map_headers, str_active, js_run_root, n_pinned_as_of,
            "cv46-pinned-after-rebuild-2", "第二次 rebuild 后 pinned")
        _assert_edge_active_at(js_pinned_2, "initialized_from", str_run_node,
                               str_ckpt_node, n_pinned_as_of, js_edge,
                               "第二次 rebuild 后 pinned", n_closed_valid_to)
        js_waterline = _fresh_pinned_trace(
            cluster, map_headers, str_active, js_run_root, n_closed_valid_to,
            "cv46-closure-waterline", "closure waterline")
        _assert_edge_absent(js_waterline, "initialized_from", str_run_node,
                            str_ckpt_node, "closure waterline")
        _pass(f"closure waterline as_of={n_closed_valid_to} 的新鲜查询已看不到边")
        js_now_2 = fl._create_trace_report(cluster, map_headers, js_run_root, str_active)
        _assert_edge_absent(js_now_2, "initialized_from", str_run_node,
                            str_ckpt_node, "第二次 rebuild 后")
        _assert_old_query_readable(cluster, map_headers, cm.k_nodes,
                                   pre_report, pre_export, "第二次 rebuild 后")
        _assert_old_query_readable(cluster, map_headers, cm.k_nodes,
                                   closed_report, closed_export, "第二次 rebuild 后")
        _assert_evidence_readable(cluster, map_headers, str_active, v_evidence)
        _pass("第二次 public rebuild 后：closed 边仍关闭，旧 query/export/evidence 可读")

        str_new_leader = _run_failover_reads(
            cluster, map_headers, [(pre_report, pre_export),
                                   (closed_report, closed_export)])
        js_pinned_after = _fresh_pinned_trace(
            cluster, map_headers, str_new_leader, js_run_root, n_pinned_as_of,
            "cv46-pinned-after-failover", "换主后 pinned")
        _assert_edge_active_at(js_pinned_after, "initialized_from", str_run_node,
                               str_ckpt_node, n_pinned_as_of, js_edge,
                               "换主后 pinned", n_closed_valid_to)
        js_waterline_after = _fresh_pinned_trace(
            cluster, map_headers, str_new_leader, js_run_root, n_closed_valid_to,
            "cv46-closure-waterline-after-failover", "换主后 closure waterline")
        _assert_edge_absent(js_waterline_after, "initialized_from", str_run_node,
                            str_ckpt_node, "换主后 closure waterline")
        js_now_after = fl._create_trace_report(cluster, map_headers, js_run_root,
                                               str_new_leader)
        _assert_edge_absent(js_now_after, "initialized_from", str_run_node,
                            str_ckpt_node, "换主后当前查询")
        _assert_evidence_readable(cluster, map_headers, str_new_leader, v_evidence)
        _pass("换主/同盘重启后旧 query evidence 仍可读，新投影仍需保留 pinned 历史")
        b_ok = True
        return 0
    except NotExecutedError as exc:
        b_not_executed = True
        print(f"NOT_EXECUTED: {exc}", file=sys.stderr)
        return 2
    except Exception as exc:  # noqa: BLE001
        print(f"FAIL: {exc}", file=sys.stderr)
        traceback.print_exc()
        if cluster is not None:
            fl._retain_dir(path_root)
        return 1
    finally:
        if cluster is not None:
            try:
                cluster.stop_all()
            except Exception:  # noqa: BLE001
                pass
        if b_ok or b_not_executed:
            shutil.rmtree(path_root, ignore_errors=True)
        else:
            print(f"现场保留: {path_root}")


if __name__ == "__main__":
    sys.exit(main())
