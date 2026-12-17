#!/usr/bin/env python3
"""CV47 report-Blob real-process acceptance（opt-in，不被 pytest 自动收集）。

只验证报告 Blob Phase A/Phase B 的运行期可观测行为，不修改共享源码：

1. Membership live `command_version` 必须全部 >=47；否则 NOT_EXECUTED。
2. 固定 gate 路由必须存在；缺失即 NOT_EXECUTED，旧路径通过不算证据。
3. gate 关闭时先创建并读取一份 legacy 报告。
4. 启用 Phase A report-blob gate 后创建新的 Phase A 报告；用真实节点磁盘上的
   `chunks/<id[0:2]>/<id[2:4]>/<chunk_id>.chunk` 与 `.chunk.gen` 证明每节点副本/代际，
   并用文件正文 SHA-256 等于 chunk_id 证明落盘的是该报告字节。
5. 同 Idempotency-Key 在节点重启/换主后重放：query_id/report_sha/blob_id/磁盘文件集合不变；
   不新开 ID。
6. 逻辑 purge：GET/export 410；原始 chunk 文件与 tag 仍在（Phase A hold 保护）。
7. Phase B 前置：retire gate 在 chunk_gc_v2 未启用时启用必须 409；gate 关闭期间报告
   物理文件不得被删除。
8. chunk_gc_v2（停机 helper 在 follower 的 RaftLog 入队固定 CV3 命令）+ Phase A gate +
   retire gate 都满足后，维护循环自动精确 retirement：只删除该报告的原始 chunk 文件/tag；
   另一份报告仍可读，证据仍 GET 200。
9. 正常二进制容量闸门（无 failpoint）：只给一个 follower 重启时注入测试用
   `MIN_FREE_RATIO`/`WARN_FREE_RATIO`，三节点仍 live 但该目标拒绝写，形成 2 副本
   durable quorum；用停机 helper 读 chunk record，断言权威副本集 == 实际文件持有者。
   再把第二个 follower 也设为容量不足，使仅 Leader 可写并断言 trace 返回 507；恢复两个
   follower 后用同一 Idempotency-Key 重试并再次重放，证明没有换身份绕过失败。
   注意：生产 `envRatio` 只接受 [0,1)，`MIN_FREE_RATIO=1` 会在启动期被拒；脚本取
   “当前空闲比例 + 1%（上限 0.999999）”并令 `WARN_FREE_RATIO` 相等（两者必须
   min <= warn）。若磁盘空闲比例高到无法用 <1 造失败，显式 SKIP，不伪造。
   正常三 voter fixture 必须显式给出恰好 3 个 frozen target（R1 hold 断言）；不足/超出都
   NOT_EXECUTED，不把 quorum/507 前提缺失静默降级成 skip。2 副本报告在 retire gate 打开后
   purge 仍应保留（hold 目标三 voter、fresh 副本只有 2 个，retirement 必须拒绝）。
   唯一保留的 SKIP 是纯环境边界（磁盘几乎全空，<1 的 MIN_FREE_RATIO 无法让写入越过阈值），
   以 `EXOGENOUS_ENV:` 前缀单独记录。

已核对的公开契约（2026-12-07）：

- `POST /v1/admin/lineage/report-blob-gate/enable`  body `{}` 或
  `{"expected":{"mode":"absent"|"exact","value":"..."}}`；响应含 `gate.enabled`。
- `POST /v1/admin/lineage/report-blob-retire-gate/enable` 同形；但**本树尚未注册该路由**，
  且 apply 前置要求 chunk_gc_v2 已启用。缺失即 NOT_EXECUTED。
- Phase B 没有公开 retire 端点：`reclaimOrphans` 在 retire gate 打开后提交
  `lineage_report_blob_retire_scan`，自动扫描 PURGED 候选并精确 retirement。因此本脚本
  用“文件在 gate 关闭期间保留、gate + chunk_gc 打开后文件消失”作为行为证据。
- chunk_gc_v2 在本树只有固定 CV3 命令 `enable_chunk_gc_v2`，没有公开/CLI 激活入口，也
  **不为 smoke 新增路由**。脚本通过 `SP_TEST_CV47_HELPER_BIN` 指定的停机 helper，在
  单个 follower 的现有 `RaftLog` 里用 `nextAdminQueueSeq()`/`putAdminQueueEntry()` 入队
  同一条命令；节点重启后由正常 admin queue 消费器提交。之后在停机、已追平的 follower 上
  用 helper 读取 marker 确认，缺失 helper 即 NOT_EXECUTED。
- `GET /v1/lineage/capability` 与 `GET /v1/admin/features` 都不暴露 reports 配额；脚本
  不为 smoke 新增 quota 路由。它用同一个停机 helper 在已追平 follower 的只读 MetaState 上
  读取 canonical `lineage/quota/<seg(project)>`。缺失 helper 即 NOT_EXECUTED。
- `adopted`/`gc_eligible` 是内部 owner 字段，公开面没有对应读出；脚本只断言可观测的
  保护行为（重启后报告仍可读、文件仍在、证据仍 200），不声称观察到 adopted=true。
- Placement pause（本脚本尚未接入）：最小真实变体是停机上用现有
  `bootstrap-topology --action placement-migrate` 入队 `placement_begin`，把
  `state` 置为 `RUNNING`；`lineage_report_blob` 对 PLANNING/RUNNING/RETIRING 返回
  `placement_write_paused`（只影响报告 Blob 写）。无 fp 时迁移会在一两个维护周期内自动
  advance，窗口很短；确定性配对 fp 用现有 `placement_after_advance_commit`（手动迁移）
  或 `placement_auto_after_start_commit`（自动计划）在状态已提交后停进程，重启后
  `state=RUNNING` 即可稳定复现。该变体未加入本 smoke，避免把普通容量 quorum/507 与
  placement pause 混在一起。

运行（`SP_TEST_CV47_HELPER_BIN` 指向 `BUILD_TESTING` 下的 `cv47_accept_helper` 目标
（链接 `sp_core`）构建出的 helper；helper 必须在节点停机时运行）：

    SP_TEST_SERVER_BIN=/abs/path/storage-server \
    SP_TEST_CV47_HELPER_BIN=/abs/path/cv47_accept_helper \
      python3 python/tests/cluster_lineage_report_blob_cv47_smoke.py

    # 只跑纯函数/文件 helper 自测，不需要二进制、helper 或集群：
    python3 python/tests/cluster_lineage_report_blob_cv47_smoke.py --self-test

退出码：0 已执行的断言全部通过（SKIP 会逐条打印）；1 执行失败；2 未执行（不得当通过）。
"""

from __future__ import annotations

import hashlib
import json
import os
import shutil
import subprocess
import sys
import tempfile
import time
import traceback
from pathlib import Path

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

import cluster_membership_smoke as cm  # noqa: E402
import cluster_lineage_failover_smoke as fl  # noqa: E402

k_cv47 = 47
k_min_durable_replicas = 2
k_gate_path = "/v1/admin/lineage/report-blob-gate/enable"
k_retire_gate_path = "/v1/admin/lineage/report-blob-retire-gate/enable"
k_helper_env = "SP_TEST_CV47_HELPER_BIN"
k_capacity_env_keys = ("MIN_FREE_RATIO", "WARN_FREE_RATIO")
# 报告 Blob 的副本数来自编译期 `kReplicaCount`（include/engine/types.h），当前=3；
# 运行期没有 REPLICA_COUNT 环境变量。这里把“正常三 voter + 三 frozen target”显式断言，
# 避免在默认值漂移时把 2 副本成功/507 误判成环境 skip。
k_expected_voters = 3
k_expected_frozen_targets = 3

k_wait_ready = 120.0
k_wait_leader = 90.0
k_wait_gc = 120.0
# 容量限制靠重启进程注入，会触发真实选举；把“受限节点是 follower、Leader 在健康集合内”
# 作为可恢复的前置拓扑，而不是依赖一次选举恰好落在期望节点上。
k_topology_recovery_attempts = 3
k_topology_recovery_timeout = 60.0
k_topology_poll_interval = 0.25

k_skips: list[str] = []


class SmokeError(RuntimeError):
    """Executed failure; exit 1."""


class NotExecutedError(RuntimeError):
    """Missing binary/version/route/evidence affordance; exit 2."""


def _pass(str_message: str) -> None:
    print(f"PASS: {str_message}")


def _skip(str_message: str) -> None:
    str_line = f"SKIP: {str_message}"
    print(str_line)
    k_skips.append(str_message)


def _env(name: str) -> str:
    return os.environ.get(name, "").strip()


# ---------------------------------------------------------------------------
# 纯判定函数（可自测）
# ---------------------------------------------------------------------------


def _membership_decision(map_cv: dict, n_required: int) -> str:
    """Membership command_version 预检结论：missing/incomplete/not_executed/mixed/ok。"""
    v_known = [n_cv for n_cv in map_cv.values()
               if isinstance(n_cv, int) and not isinstance(n_cv, bool)]
    if not v_known:
        return "missing"
    if len(v_known) != len(map_cv):
        return "incomplete"
    if all(n_cv < n_required for n_cv in v_known):
        return "not_executed"
    if any(n_cv < n_required for n_cv in v_known):
        return "mixed"
    return "ok"


def _route_present_from_status(n_status: int) -> bool:
    """GET 探测结论：只有 404 表示路径未注册；405 表示路径存在但仅接受 POST。"""
    return n_status != 404


def _helper_argv(str_helper: str, str_mode: str, str_root: str,
                 v_extra=()) -> list[str]:
    return [str_helper, str_mode, str_root, *v_extra]


def _derive_blob_id(str_project: str, str_query_id: str, str_report_sha: str) -> str:
    return hashlib.sha256(
        ("sp-lineage-report-blob-id-v1|" + str_project + "|" + str_query_id + "|" +
         str_report_sha).encode("utf-8")).hexdigest()[:32]


def _chunk_relpath(str_chunk_id: str) -> str:
    return f"chunks/{str_chunk_id[:2]}/{str_chunk_id[2:4]}/{str_chunk_id}.chunk"


def _read_tag_file(path_tag: Path) -> int | None:
    if not path_tag.is_file():
        return None
    try:
        str_text = path_tag.read_text(encoding="ascii").strip()
    except OSError:
        return None
    if not str_text.isdigit():
        return None
    n_value = int(str_text)
    return n_value if n_value > 0 else None


# ---------------------------------------------------------------------------
# HTTP / 集群 helper
# ---------------------------------------------------------------------------


def _post(cluster, map_headers, str_node: str, str_path: str, js_body,
          str_idempotency_key: str, n_timeout: float = 30.0):
    return cm.http_request(
        "POST", cluster.http_url(str_node, str_path), js_body,
        {**map_headers, "Idempotency-Key": str_idempotency_key}, timeout=n_timeout)


def _get(cluster, map_headers, str_node: str, str_path: str, n_timeout: float = 30.0):
    return cm.http_request(
        "GET", cluster.http_url(str_node, str_path),
        map_headers=map_headers, timeout=n_timeout)


def _leader(cluster, v_nodes=None) -> str:
    str_leader = cluster.wait_leader(v_nodes or cm.k_nodes, k_wait_leader)
    if not str_leader:
        raise SmokeError(f"未选出 Leader: {v_nodes or cm.k_nodes}")
    return str_leader


def _wait_status(cluster, map_headers, str_node: str, str_path: str, n_want: int,
                 n_timeout: float = 15.0):
    """轮询到指定状态码，用于吸收 Raft apply/读水位短暂的 503/旧状态。"""
    tp_deadline = time.monotonic() + n_timeout
    n_last = None
    js_last = None
    while time.monotonic() < tp_deadline:
        n_last, js_last = _get(cluster, map_headers, str_node, str_path)
        if n_last == n_want:
            return n_last, js_last
        time.sleep(0.3)
    return n_last, js_last


def _route_exists(cluster, map_headers, str_node: str, str_path: str) -> bool:
    # 只用 GET 探测：已注册的 POST-only 路由返回 405；未知路径返回 404。避免用带副作用的
    # POST 探针去触碰 gate/retire 路由。
    n_status, _ = _get(cluster, map_headers, str_node, str_path, n_timeout=10)
    return _route_present_from_status(n_status)


def _find_route(cluster, map_headers, str_node: str, v_paths, str_env_name: str) -> str | None:
    str_override = _env(str_env_name)
    if str_override:
        v_paths = (str_override,)
    for str_path in v_paths:
        if _route_exists(cluster, map_headers, str_node, str_path):
            return str_path
    return None


def _require_route(cluster, map_headers, str_node: str, v_paths, str_env_name: str,
                   str_label: str) -> str:
    str_path = _find_route(cluster, map_headers, str_node, v_paths, str_env_name)
    if str_path is None:
        raise NotExecutedError(
            f"缺少 {str_label} 路由（探测 {list(v_paths)}；可用 {str_env_name} 显式指定）；"
            "旧路径通过不算 CV47 证据")
    return str_path


def _membership_preflight(cluster) -> None:
    map_cv = {}
    for str_node in cm.k_nodes:
        js = cluster.probe_membership(str_node)
        n_cv = js.get("command_version") if isinstance(js, dict) else None
        map_cv[str_node] = n_cv if isinstance(n_cv, int) and not isinstance(n_cv, bool) else None
    str_decision = _membership_decision(map_cv, k_cv47)
    if str_decision == "missing":
        raise NotExecutedError("Membership 未返回可读 command_version")
    if str_decision == "incomplete":
        raise SmokeError(f"Membership command_version 不完整: {map_cv!r}")
    if str_decision == "not_executed":
        raise NotExecutedError(
            f"Membership live command_version 全部 < {k_cv47}，不是 CV47 二进制: {map_cv!r}")
    if str_decision == "mixed":
        raise SmokeError(f"Membership command_version 混合，存在 < {k_cv47} 的节点: {map_cv!r}")
    _pass(f"Membership preflight CV>={k_cv47}: {map_cv}")


def _assert_three_voter_topology(cluster) -> None:
    """正常三 voter fixture 的显式断言；不是环境 skip。

    `kReplicaCount` 是编译期常量（当前 3），没有运行期 REPLICA_COUNT。若 voter 集合不是
    恰好三个节点，本用例的“2 副本 quorum + 1 副本 507”前提就不成立，必须在任何业务
    写入前 NOT_EXECUTED。
    """
    if len(cm.k_nodes) != k_expected_voters:
        raise NotExecutedError(
            f"fixture 不是 {k_expected_voters} 节点: {cm.k_nodes!r}")
    js = cluster.probe_membership(cm.k_nodes[0])
    v_voters = js.get("voters") if isinstance(js, dict) else None
    if not isinstance(v_voters, list) or sorted(v_voters) != sorted(cm.k_nodes):
        raise NotExecutedError(
            f"正常三 voter 拓扑不成立: voters={v_voters!r} expected={sorted(cm.k_nodes)}")
    _pass(f"三 voter 拓扑: {sorted(v_voters)}")


def _wait_capability_consistent(cluster, map_headers, v_nodes, n_timeout: float = 60.0):
    tp_deadline = time.monotonic() + n_timeout
    str_last = "未发起轮询"
    while time.monotonic() < tp_deadline:
        map_resp = {str_node: _get(cluster, map_headers, str_node,
                                   "/v1/lineage/capability", n_timeout=10)
                    for str_node in v_nodes}
        try:
            return fl._validate_consensus(map_resp)
        except ValueError as exc:
            str_last = str(exc)
            time.sleep(0.3)
    raise SmokeError(f"{list(v_nodes)} capability 未一致: {str_last}")


# ---------------------------------------------------------------------------
# Gate / chunk-GC / quota affordance
# ---------------------------------------------------------------------------


def _retire_gate_body():
    str_override = _env("SP_TEST_CV47_RETIRE_GATE_BODY")
    if not str_override:
        return {}
    try:
        return json.loads(str_override)
    except json.JSONDecodeError as exc:
        raise NotExecutedError(
            f"SP_TEST_CV47_RETIRE_GATE_BODY 不是合法 JSON: {exc}") from exc


def _enable_gate(cluster, map_headers, str_node: str, str_path: str,
                 str_key: str, js_body=None) -> dict:
    if js_body is None:
        js_body = {}
    n_status, js = _post(cluster, map_headers, str_node, str_path, js_body, str_key)
    if n_status not in (200, 202):
        raise SmokeError(f"{str_path} 启用失败 HTTP {n_status}: {js!r}")
    b_enabled = None
    if isinstance(js, dict):
        if isinstance(js.get("gate"), dict):
            b_enabled = js["gate"].get("enabled")
        elif "enabled" in js:
            b_enabled = js.get("enabled")
        else:
            # 兼容各功能标记路由的响应外形（如 {report_blob_retire_v1:{enabled:true}}）。
            for js_value in js.values():
                if isinstance(js_value, dict) and js_value.get("enabled") is True:
                    b_enabled = True
                    break
    if b_enabled is not True:
        raise SmokeError(f"{str_path} 响应没有 enabled=true: {js!r}")
    _pass(f"启用 {str_path}")
    return js if isinstance(js, dict) else {}


def _try_enable_retire_gate_before_chunk_gc(cluster, map_headers, str_node: str,
                                            str_path: str) -> dict:
    n_status, js = _post(cluster, map_headers, str_node, str_path,
                         _retire_gate_body(), "cv47-retire-gate-before-chunk-gc")
    if n_status == 409:
        _pass(f"chunk_gc_v2 未启用时 retire gate 启用被拒绝（409: {js!r}）")
        return js if isinstance(js, dict) else {}
    if n_status in (200, 202):
        raise SmokeError(
            f"{str_path} 在 chunk_gc_v2 未启用时仍启用成功；Phase B 前置契约被绕过: {js!r}")
    raise SmokeError(f"{str_path} 前置拒绝状态异常 HTTP {n_status}: {js!r}")


def _helper_bin() -> str:
    str_path = _env(k_helper_env)
    if not str_path:
        raise NotExecutedError(
            f"未设置 {k_helper_env}：Phase B 需要停机 helper 在现有 RaftLog 入队 "
            "enable_chunk_gc_v2，并在停机 follower 上只读 quota；不得新增生产路由")
    str_abs = os.path.abspath(str_path)
    if not os.path.isfile(str_abs) or not os.access(str_abs, os.X_OK):
        raise NotExecutedError(
            f"{k_helper_env} 指向的 helper 不存在或不可执行：{str_abs}")
    return str_abs


def _run_helper(str_helper: str, cluster, str_node: str, str_mode: str,
                v_extra=()) -> dict:
    str_root = str(cluster.m_map_root[str_node])
    argv = _helper_argv(str_helper, str_mode, str_root, v_extra)
    try:
        res = subprocess.run(argv, capture_output=True, text=True, timeout=120)
    except (OSError, subprocess.SubprocessError) as exc:
        raise SmokeError(f"helper {str_mode} 执行失败: {exc}") from exc
    str_stdout = res.stdout.strip()
    try:
        js = json.loads(str_stdout) if str_stdout else {}
    except json.JSONDecodeError as exc:
        raise SmokeError(
            f"helper {str_mode} 输出不是 JSON: {str_stdout!r} stderr={res.stderr!r}") from exc
    if res.returncode != 0 or not isinstance(js, dict) or js.get("ok") is not True:
        raise SmokeError(
            f"helper {str_mode} 失败 rc={res.returncode} out={js!r} stderr={res.stderr!r}")
    return js


def _assert_all_running(cluster) -> None:
    v_down = [str_node for str_node in cm.k_nodes if not cluster.alive(str_node)]
    if v_down:
        raise SmokeError(f"helper 停机取证前必须三节点都在跑；当前离线: {v_down}")


def _pick_follower(cluster, str_leader: str, v_exclude=()) -> str:
    v_followers = [str_node for str_node in cm.k_nodes
                   if str_node != str_leader and str_node not in v_exclude]
    if not v_followers:
        raise SmokeError(f"没有可用 follower（leader={str_leader}, exclude={list(v_exclude)}）")
    return v_followers[0]


def _wait_node_caught_up(cluster, map_headers, str_node: str, str_leader: str,
                         n_timeout: float = 30.0) -> None:
    """等到 follower 的 registration_seq/index_watermark 与 Leader 一致。"""
    tp_deadline = time.monotonic() + n_timeout
    str_last = "未采样"
    while time.monotonic() < tp_deadline:
        n_status_leader, js_leader = _get(cluster, map_headers, str_leader,
                                          "/v1/lineage/capability", n_timeout=10)
        n_status_node, js_node = _get(cluster, map_headers, str_node,
                                      "/v1/lineage/capability", n_timeout=10)
        if n_status_leader == 200 and n_status_node == 200 and \
                isinstance(js_leader, dict) and isinstance(js_node, dict):
            v_keys = ("registration_seq", "index_watermark")
            if all(js_node.get(str_key) == js_leader.get(str_key) for str_key in v_keys):
                return
            str_last = f"leader={ {k: js_leader.get(k) for k in v_keys} } " \
                       f"node={ {k: js_node.get(k) for k in v_keys} }"
        else:
            str_last = f"capability HTTP leader={n_status_leader} node={n_status_node}"
        time.sleep(0.3)
    raise SmokeError(f"{str_node} 未追平 Leader {str_leader}: {str_last}")


def _stop_run_start(cluster, str_node: str, str_helper: str, str_mode: str,
                    v_extra=(), n_timeout: float = 60.0) -> dict:
    """停一个节点 → 在停机根上跑 helper → 原目录重启。调用方保证同时只停一个。"""
    _assert_all_running(cluster)
    cluster.stop(str_node)
    try:
        js = _run_helper(str_helper, cluster, str_node, str_mode, v_extra)
    finally:
        cluster.start(str_node)
        if not cluster.wait_ready([str_node], n_timeout):
            raise SmokeError(f"helper 停机取证后 {str_node} 未重新就绪")
    return js


def _enable_gc_v2_via_helper(cluster, map_headers, str_helper: str,
                             str_leader: str) -> None:
    str_node = _pick_follower(cluster, str_leader)
    _wait_node_caught_up(cluster, map_headers, str_node, str_leader)
    js = _stop_run_start(cluster, str_node, str_helper, "enable-gc-v2")
    _pass(f"已在停机 follower {str_node} 的 RaftLog 入队 enable_chunk_gc_v2 "
          f"(seq={js.get('seq')})")
    if not cluster.wait_ready(cm.k_nodes, k_wait_ready):
        raise SmokeError("入队 enable_chunk_gc_v2 后节点未就绪")
    _leader(cluster)

    # 重启后由正常 admin queue 消费器提交；在停机、已追平的 follower 上确认 marker。
    tp_deadline = time.monotonic() + 60.0
    str_last = "未确认"
    while time.monotonic() < tp_deadline:
        if not cluster.wait_ready(cm.k_nodes, 30):
            raise SmokeError("等待 admin queue 消费时节点未就绪")
        str_leader = _leader(cluster)
        str_check = _pick_follower(cluster, str_leader)
        try:
            _wait_node_caught_up(cluster, map_headers, str_check, str_leader)
            js_status = _stop_run_start(cluster, str_check, str_helper, "gc-v2-status")
        except SmokeError as exc:
            str_last = str(exc)
            time.sleep(0.5)
            continue
        if js_status.get("chunk_gc_v2_enabled") is True:
            _pass(f"停机 follower {str_check} 只读确认 chunk_gc_v2 marker 已生效")
            return
        str_last = f"marker 尚未生效: {js_status!r}"
        time.sleep(0.5)
    raise SmokeError(f"enable_chunk_gc_v2 入队后 60s 内未在停机 follower 上确认 marker: "
                     f"{str_last}")


def _sample_report_quota(cluster, map_headers, str_helper: str, str_leader: str,
                         str_project: str, str_expected_query: str | None = None,
                         n_expected_status: int | None = None, v_preferred=()):
    """在停机、已追平的 follower 的只读 MetaState 上采样 canonical reports 计数。

    `v_preferred` 通常是报告 chunk 的持有节点：GET 报告页要本地读 blob，选非持有
    follower 会把“本机没有副本”误判成报告不可读。
    """
    _assert_all_running(cluster)
    v_followers = [str_node for str_node in cm.k_nodes if str_node != str_leader]
    if not v_followers:
        raise SmokeError(f"没有可停机的 follower（leader={str_leader}）")
    v_preferred_followers = [str_node for str_node in v_preferred
                             if str_node in v_followers]
    v_order = v_preferred_followers + [str_node for str_node in v_followers
                                       if str_node not in v_preferred_followers]
    str_node = v_order[0]
    _wait_node_caught_up(cluster, map_headers, str_node, str_leader)
    if str_expected_query is not None and n_expected_status is not None:
        # 必须先在目标 follower 上读到期望状态，证明它已 apply 报告/清理，再停机取配额。
        n_status, js = _wait_status(
            cluster, map_headers, str_node,
            f"/v1/lineage/queries/{str_expected_query}", n_expected_status, 30.0)
        if n_status != n_expected_status:
            raise SmokeError(
                f"配额采样前 {str_node} 未达到报告 {str_expected_query} 的期望状态 "
                f"{n_expected_status}: HTTP {n_status} {js!r}")
    js = _stop_run_start(cluster, str_node, str_helper, "report-quota", [str_project])
    n_reports = js.get("reports")
    if not isinstance(n_reports, int) or isinstance(n_reports, bool) or n_reports < 0:
        raise SmokeError(f"helper report-quota 返回非法 reports: {js!r}")
    _pass(f"停机 follower {str_node} canonical quota reports={n_reports} "
          f"(present={js.get('present')})")
    return n_reports


# ---------------------------------------------------------------------------
# 容量/durable quorum 取证（正常二进制，无 failpoint）
# ---------------------------------------------------------------------------


def _capacity_ratio_for_root(path_root: Path) -> str | None:
    """选一个 <1 且高于当前空闲比例的本机 MIN_FREE_RATIO，用现有容量闸门造 507。

    注意：生产配置 `envRatio` 只接受 [0,1)，`MIN_FREE_RATIO=1` 会被启动期拒绝；因此这里
    用“当前 free_ratio + 1%，上限 0.999999”并使 `WARN_FREE_RATIO` 与之相等。
    """
    try:
        js_usage = shutil.disk_usage(str(path_root))
    except OSError:
        return None
    if js_usage.total <= 0:
        return None
    d_free = js_usage.free / js_usage.total
    d_ratio = min(0.999999, d_free + 0.01)
    if d_ratio <= d_free or d_ratio >= 1.0:
        return None
    return f"{d_ratio:.6f}"


def _restart_with_env(cluster, str_node: str, map_env: dict,
                      b_wait_ready: bool = True) -> None:
    """只给本次启动的节点加环境；start 返回后立刻从父 map 删除，后续节点不受影响。

    目标节点允许已停机（串行恢复路径），但另外两个 voter 必须都在跑：
    任一时刻最多一个节点离线。`b_wait_ready=False` 只做 env+start，就绪判定交给
    调用方在统一恢复循环里处理。
    """
    v_down = [str_node_other for str_node_other in cm.k_nodes
              if str_node_other != str_node and not cluster.alive(str_node_other)]
    if v_down:
        raise SmokeError(
            f"带测试环境重启 {str_node} 前其它 voter 必须都在跑；离线: {v_down}")
    if cluster.alive(str_node):
        cluster.stop(str_node)
    try:
        cluster.m_map_extra.update(map_env)
        cluster.start(str_node)
    finally:
        for str_key in map_env:
            cluster.m_map_extra.pop(str_key, None)
    if b_wait_ready and not cluster.wait_ready([str_node], k_wait_ready):
        raise SmokeError(f"带测试环境重启 {str_node} 后未就绪")


def _restart_clean(cluster, str_node: str) -> None:
    # 不要求三节点都在跑：失败清理时目标可能已被停下。只保证本次启动不带测试容量环境。
    for str_key in k_capacity_env_keys:
        cluster.m_map_extra.pop(str_key, None)
    if cluster.alive(str_node):
        cluster.stop(str_node)
    cluster.start(str_node)
    if not cluster.wait_ready([str_node], k_wait_ready):
        raise SmokeError(f"恢复 {str_node} 后未就绪")


def _membership_leader(cluster) -> tuple[str | None, dict]:
    """只读 Membership：三 voter 都 live，每份上报的 voters 恰为预期三 ID、
    leader_id 属于该集合，且三份 leader_id 一致非空。"""
    set_expected = set(cm.k_nodes)
    map_report: dict = {}
    v_reported: list[str] = []
    b_valid = True
    for str_node in cm.k_nodes:
        if not cluster.alive(str_node):
            map_report[str_node] = "dead"
            b_valid = False
            continue
        js = cluster.probe_membership(str_node)
        if not isinstance(js, dict):
            map_report[str_node] = "unreadable"
            b_valid = False
            continue
        str_leader = str(js.get("leader_id") or "")
        v_voters = js.get("voters")
        map_report[str_node] = {
            "leader_id": str_leader,
            "command_version": js.get("command_version"),
            "voters": v_voters,
        }
        if (not isinstance(v_voters, list)
                or sorted(str(v_voter) for v_voter in v_voters)
                != sorted(set_expected)):
            map_report[str_node]["voters_ok"] = False
            b_valid = False
        if str_leader not in set_expected:
            map_report[str_node]["leader_in_voters"] = False
            b_valid = False
        v_reported.append(str_leader)
    if (b_valid and len(v_reported) == len(cm.k_nodes)
            and all(v_reported) and len(set(v_reported)) == 1):
        return v_reported[0], map_report
    return None, map_report


def _assert_three_voters_live_ready(cluster, str_label: str,
                                    n_timeout: float = k_wait_ready) -> None:
    """三 voter 必须同时 live 且 ready；缺员现场直接失败。"""
    _assert_all_running(cluster)
    if not cluster.wait_ready(cm.k_nodes, n_timeout):
        raise SmokeError(f"{str_label}: 三 voter 未全部 ready")


def _read_leader_term(cluster, str_label: str) -> tuple[str, int]:
    """记录当前唯一 Leader 与其任期；用于拒绝测量窗口内的换主/换代。"""
    str_leader, map_report = _membership_leader(cluster)
    if str_leader is None:
        raise SmokeError(
            f"{str_label}: Membership 未给出一致 Leader: {map_report!r}")
    n_term = cluster.probe_term(str_leader)
    if (not isinstance(n_term, int) or isinstance(n_term, bool)
            or n_term <= 0):
        raise SmokeError(
            f"{str_label}: Leader {str_leader} 任期必须是正数，实际 {n_term!r}")
    return str_leader, n_term


def _assert_leader_term_unchanged(str_label: str, tpl_before: tuple[str, int],
                                  tpl_after: tuple[str, int],
                                  v_restricted: list[str]) -> None:
    """测量请求前后必须同一 Leader/任期；变化即失败，不重放求绿。"""
    if tpl_after != tpl_before:
        raise SmokeError(
            f"{str_label}: Leader/任期在测量窗口内变化，拒绝把结果当证据: "
            f"before={tpl_before!r} after={tpl_after!r} "
            f"restricted={sorted(v_restricted)}")


def _ensure_healthy_leader(cluster, v_restricted: list[str],
                           map_env_by_node: dict[str, dict], str_label: str,
                           n_attempts: int = k_topology_recovery_attempts,
                           n_timeout: float = k_topology_recovery_timeout
                           ) -> tuple[str, int]:
    """确保三 voter live/ready，且唯一 Leader 不在容量受限集合内。

    只有一个单调恢复截止时间，覆盖 readiness/共识/任期采样/是否开始恢复；可传超时的
    调用只拿剩余预算。既有 Membership RPC 可能在轮询窗口结束后才返回，因此每一步返回
    后都复查截止时间，不宣称能取消在途调用；截止后绝不再发测量 POST。
    受限节点当选 Leader 时最多做 n_attempts 次**真实串行 bounce**：只停该受限
    Leader → 其余两个 voter 选出 Leader → 用同一限制重启（重启本身不受截止时间豁免，
    但不等待就绪）。非恢复轮询不消耗 bounce；最后一次 bounce 仍会在剩余预算内被观测
    一次。任何时刻只停一个节点，不改变 voter/learner 配置、不加 hook/failpoint。
    """
    set_restricted = set(v_restricted)
    v_healthy = [str_node for str_node in cm.k_nodes
                 if str_node not in set_restricted]
    if not v_healthy:
        raise SmokeError(f"{str_label}: 受限集合覆盖全部 voter，没有健康 Leader 可选")
    tp_deadline = time.monotonic() + n_timeout
    n_bounces = 0
    map_last: dict = {}

    def _expired(str_phase: str) -> None:
        raise SmokeError(
            f"{str_label}: 恢复预算 {n_timeout:.0f}s 已耗尽（{str_phase}）；"
            f"bounces={n_bounces}/{n_attempts} restricted={sorted(v_restricted)} "
            f"last={map_last!r}")

    while True:
        if tp_deadline - time.monotonic() <= 0:
            _expired("before_membership_probe")
        str_leader, map_last = _membership_leader(cluster)
        if (str_leader is not None and str_leader in v_healthy
                and all(cluster.alive(str_node) for str_node in cm.k_nodes)):
            n_left = tp_deadline - time.monotonic()
            if n_left <= 0:
                _expired("before_readiness_gate")
            if cluster.wait_ready(cm.k_nodes, n_left):
                if tp_deadline - time.monotonic() <= 0:
                    _expired("after_readiness_gate")
                n_term = cluster.probe_term(str_leader)
                if tp_deadline - time.monotonic() <= 0:
                    _expired("after_term_probe")
                if (not isinstance(n_term, int) or isinstance(n_term, bool)
                        or n_term <= 0):
                    raise SmokeError(
                        f"{str_label}: 健康 Leader {str_leader} 任期必须是正数，"
                        f"实际 {n_term!r}")
                _pass(f"{str_label}: 三 voter live/ready，Leader={str_leader} "
                      f"term={n_term} 不在受限集合 {sorted(v_restricted)}")
                return str_leader, n_term
        if tp_deadline - time.monotonic() <= 0:
            _expired("after_readiness_consensus_probe")
        if str_leader is None:
            # 等一个唯一 Leader；不消耗 bounce，返回值不直接采信，下一轮重新验收。
            cluster.wait_leader(
                cm.k_nodes,
                min(k_wait_leader, max(0.0, tp_deadline - time.monotonic())))
            time.sleep(k_topology_poll_interval)
            continue
        if str_leader not in set_restricted:
            # 健康 Leader 但尚未 ready：短等待后重验，不停机、不消耗 bounce。
            n_left = tp_deadline - time.monotonic()
            if n_left <= 0:
                _expired("before_healthy_readiness_retry")
            cluster.wait_ready(cm.k_nodes, min(5.0, n_left))
            continue
        if n_bounces >= n_attempts:
            raise SmokeError(
                f"{str_label}: 已用完 {n_attempts} 次串行 bounce，仍未建立健康 Leader；"
                f"restricted={sorted(v_restricted)} last={map_last!r}")
        n_bounces += 1
        print(f"CV47 topology: {str_label}: 受限 Leader {str_leader} 已当选，"
              f"串行停/启恢复 (bounce {n_bounces}/{n_attempts})")
        v_survivors = [str_node for str_node in cm.k_nodes
                       if str_node != str_leader]
        try:
            cluster.stop(str_leader)
            n_left = tp_deadline - time.monotonic()
            if n_left > 0:
                cluster.wait_leader(v_survivors, min(k_wait_leader, n_left))
        finally:
            # 强制同限制重启：即使预算已耗尽也必须重新拉起；随后不再 POST。
            _restart_with_env(cluster, str_leader,
                              map_env_by_node[str_leader],
                              b_wait_ready=False)
        # 最后一次 bounce 的结果会在循环顶部被观测一次（若预算尚余）。


def _read_chunk_record(cluster, map_headers, str_helper: str, str_node: str,
                       str_leader: str, str_chunk_id: str,
                       str_query_id: str | None = None) -> dict:
    _wait_node_caught_up(cluster, map_headers, str_node, str_leader)
    if str_query_id is not None:
        # 报告 GET 200 证明 publish batch（含 chunk-commit/owner/hold）已在该节点 apply；
        # 仅凭 registration_seq 不能证明块记录已落。
        n_status, js_page = _wait_status(
            cluster, map_headers, str_node,
            f"/v1/lineage/queries/{str_query_id}", 200, 30.0)
        if n_status != 200:
            raise SmokeError(
                f"chunk-record 前 {str_node} 未能读取报告 {str_query_id}: "
                f"HTTP {n_status} {js_page!r}")
    js = _stop_run_start(cluster, str_node, str_helper, "chunk-record", [str_chunk_id])
    v_replicas = js.get("replicas")
    if not isinstance(v_replicas, list) or \
            any(not isinstance(str_replica, str) for str_replica in v_replicas):
        raise SmokeError(f"helper chunk-record 返回非法 replicas: {js!r}")
    if js.get("sha256") != str_chunk_id:
        raise SmokeError(f"chunk record sha256 与 chunk_id 不符: {js!r}")
    if js.get("state") != "COMMITTED":
        raise SmokeError(f"chunk record 状态不是 COMMITTED: {js!r}")
    return js


def _read_hold_targets(cluster, map_headers, str_helper: str, str_node: str,
                       str_leader: str, str_blob_id: str,
                       str_query_id: str | None = None) -> dict:
    _wait_node_caught_up(cluster, map_headers, str_node, str_leader)
    if str_query_id is not None:
        n_status, js_page = _wait_status(
            cluster, map_headers, str_node,
            f"/v1/lineage/queries/{str_query_id}", 200, 30.0)
        if n_status != 200:
            raise SmokeError(
                f"hold-targets 前 {str_node} 未能读取报告 {str_query_id}: "
                f"HTTP {n_status} {js_page!r}")
    js = _stop_run_start(cluster, str_node, str_helper, "hold-targets", [str_blob_id])
    v_targets = js.get("target_replicas")
    if not isinstance(v_targets, list) or \
            any(not isinstance(str_target, str) for str_target in v_targets):
        raise SmokeError(f"helper hold-targets 返回非法 target_replicas: {js!r}")
    return js


def _assert_frozen_targets_three(cluster, map_headers, str_helper: str,
                                 js_report: dict, str_label: str) -> dict:
    """报告 hold 的 frozen targets 必须恰好是三个 voter；否则不是本用例的拓扑。"""
    str_leader = _leader(cluster)
    v_followers = [str_node for str_node in sorted(js_report["files"])
                   if str_node != str_leader]
    if not v_followers:
        raise NotExecutedError(
            f"{str_label}: 报告副本只在 Leader {str_leader}，无法在 follower 读 hold target")
    js_hold = _read_hold_targets(
        cluster, map_headers, str_helper, v_followers[0], str_leader,
        js_report["blob_id"], str_query_id=js_report["query_id"])
    v_targets = js_hold["target_replicas"]
    if (len(v_targets) != k_expected_frozen_targets or
            sorted(v_targets) != sorted(cm.k_nodes)):
        raise NotExecutedError(
            f"{str_label}: frozen targets {v_targets!r} != {k_expected_frozen_targets} "
            f"voters {sorted(cm.k_nodes)}；正常三 voter fixture 不应跳过 quorum/507")
    _pass(f"{str_label}: frozen targets 恰好为三 voter {sorted(v_targets)}")
    return js_hold


def _submit_trace(cluster, map_headers, str_node: str, js_root: dict,
                  str_key: str):
    n_status, by_body = cm.http_request(
        "POST", cluster.http_url(str_node, "/v1/lineage/trace"), {"root": js_root},
        {**map_headers, "Idempotency-Key": str_key}, timeout=60, b_binary=True)
    try:
        js = _parse_json_bytes(by_body, "trace POST")
    except SmokeError:
        js = {"raw": bytes(by_body).decode("utf-8", errors="replace")}
    return n_status, js


def _exercise_quorum_and_507(cluster, map_headers, str_helper: str,
                             path_root: Path):
    """2 副本 quorum 成功 + 单副本 507 + 恢复后同键重试；返回 2 副本报告（或 None）。

    - 容量限制通过重启注入，会触发真实选举；因此把“受限节点必须是 follower、Leader
      必须在健康集合内”作为**前置拓扑**显式建立（必要时串行停/启受限 Leader）。
    - 三个 voter 必须同时 live/ready，且 Membership 一致指向健康 Leader 才继续测量。
    - 记录并在请求前后核对 Leader/任期；测量窗口内换主或换代即失败，不重放求绿。
    - 用 helper 在停机、已追平的**健康 follower** 读 chunk record，断言权威副本集
      == 实际文件持有者。
    - 507 后恢复两个 follower，用同一个 Idempotency-Key 重试并再次重放。
    """
    str_leader = _leader(cluster)
    str_ratio = _capacity_ratio_for_root(path_root)
    if str_ratio is None:
        # 纯环境边界：磁盘几乎全空，任何 <1 的 MIN_FREE_RATIO 都无法让写入越过阈值。
        # 与主拓扑/产品断言分开记录，不能把 quorum/507 的其它失败也降级成 skip。
        _skip("EXOGENOUS_ENV: 当前磁盘空闲比例过高，无法用 [0,1) 的 MIN_FREE_RATIO "
              "强制容量失败")
        return None
    map_env = {"MIN_FREE_RATIO": str_ratio, "WARN_FREE_RATIO": str_ratio}
    # 种子必须在健康节点上先导入；此时尚未注入任何容量限制。种子本身是写，可能换主，
    # 所以导入后再确定 topology。
    js_q_root = _seed_root(cluster, map_headers, str_leader, "cv47q")
    js_507_root = _seed_root(cluster, map_headers, str_leader, "cv47507")
    str_leader = _leader(cluster)

    v_restricted: list[str] = []
    map_env_by_node: dict[str, dict] = {}
    try:
        # 1) 单受限 voter：受限节点必须是 follower，另外两个（含 Leader）是物理持有者。
        str_f1 = _pick_follower(cluster, str_leader)
        v_restricted.append(str_f1)
        map_env_by_node[str_f1] = dict(map_env)
        _restart_with_env(cluster, str_f1, map_env_by_node[str_f1])
        str_leader, n_term = _ensure_healthy_leader(
            cluster, v_restricted, map_env_by_node, f"单受限 {str_f1}")

        js_q = _create_report(cluster, map_headers, str_leader, js_q_root,
                              "cv47-quorum-r1")
        tpl_after = _read_leader_term(cluster, "2 副本 quorum 测量后")
        _assert_leader_term_unchanged(
            "2 副本 quorum", (str_leader, n_term), tpl_after, v_restricted)
        v_expected_holders = sorted(str_node for str_node in cm.k_nodes
                                    if str_node != str_f1)
        if (sorted(js_q["files"]) != v_expected_holders
                or str_f1 in js_q["files"]):
            raise SmokeError(
                f"2 副本 quorum 预期失败: holders={sorted(js_q['files'])} "
                f"expected={v_expected_holders} restricted={str_f1} "
                f"leader={str_leader} term={n_term}")

        # 2) 用健康 follower 做既有离线 chunk-record 证明；不重启当前 Leader。
        str_record = _pick_follower(cluster, str_leader,
                                    v_exclude=tuple(v_restricted))
        js_record = _read_chunk_record(cluster, map_headers, str_helper,
                                       str_record, str_leader,
                                       js_q["report_sha256"],
                                       str_query_id=js_q["query_id"])
        if sorted(js_record["replicas"]) != sorted(js_q["files"]):
            raise SmokeError(
                f"chunk record replicas {js_record['replicas']!r} != 实际文件 holders "
                f"{sorted(js_q['files'])}")
        v_generations = {js_file["tag"] for js_file in js_q["files"].values()}
        if v_generations != {js_record["generation"]}:
            raise SmokeError(
                f"chunk generation 不一致: record={js_record['generation']!r} "
                f"files={sorted(v_generations)}")
        v_lengths = {js_file["size"] for js_file in js_q["files"].values()}
        if v_lengths != {js_record["length"]}:
            raise SmokeError(
                f"chunk length 不一致: record={js_record['length']!r} "
                f"files={sorted(v_lengths)}")
        _assert_files_present(js_q["files"], "chunk-record 读取后 R_q")
        _pass(f"2 副本 quorum: holders={sorted(js_q['files'])}，受限节点 {str_f1} 无文件；"
              f"chunk record 副本集/代际/长度与实际一致")

        # 3) 读记录会重启该健康 follower：重新确认三 voter 共识后再限制第二个 voter。
        _assert_three_voters_live_ready(cluster, "第二次容量限制前")
        str_leader, n_term = _ensure_healthy_leader(
            cluster, v_restricted, map_env_by_node, "第二次容量限制前")
        v_candidates = [str_node for str_node in cm.k_nodes
                        if str_node not in set(v_restricted)
                        and str_node != str_leader]
        if len(v_candidates) != 1:
            raise SmokeError(
                f"第二次容量限制无法确定唯一健康 follower: leader={str_leader} "
                f"restricted={sorted(v_restricted)} candidates={v_candidates}")
        str_f2 = v_candidates[0]
        v_restricted.append(str_f2)
        map_env_by_node[str_f2] = dict(map_env)
        _restart_with_env(cluster, str_f2, map_env_by_node[str_f2])
        # 双受限：唯一健康 voter 必须是 Leader，否则 507 可能是受限 Leader 的本地拒绝。
        str_leader, n_term = _ensure_healthy_leader(
            cluster, v_restricted, map_env_by_node,
            f"双受限 {sorted(v_restricted)}")

        n_status, js_err = _submit_trace(cluster, map_headers, str_leader,
                                         js_507_root, "cv47507-attempt-1")
        tpl_after = _read_leader_term(cluster, "单副本 507 测量后")
        _assert_leader_term_unchanged(
            "单副本 507", (str_leader, n_term), tpl_after, v_restricted)
        str_code = None
        if isinstance(js_err, dict) and isinstance(js_err.get("error"), dict):
            str_code = js_err["error"].get("code")
        if n_status != 507:
            raise SmokeError(
                f"仅健康 Leader 可写时 trace 未返回 507: HTTP {n_status} "
                f"{js_err!r} leader={str_leader} term={n_term} "
                f"restricted={sorted(v_restricted)}")
        if str_code != "insufficient_storage":
            raise SmokeError(
                f"507 错误码必须精确为 insufficient_storage（缺失/异码即失败）: "
                f"{js_err!r} leader={str_leader} term={n_term} "
                f"restricted={sorted(v_restricted)}")
        _pass(f"两个 follower 容量受限、健康 Leader={str_leader} term={n_term} "
              f"live 时 trace 返回 507 (insufficient_storage)；"
              f"restricted={sorted(v_restricted)}")
    finally:
        for str_node in v_restricted:
            _restart_clean(cluster, str_node)
        if v_restricted:
            if not cluster.wait_ready(cm.k_nodes, k_wait_ready):
                raise SmokeError("恢复 quorum/507 实验节点后未全部就绪")
            _leader(cluster)
            _wait_capability_consistent(cluster, map_headers, cm.k_nodes)

    # 恢复后同键重试；再重放一次，证明失败尝试没有留下会换身份的半成品。
    str_leader = _leader(cluster)
    js_507 = _create_report(cluster, map_headers, str_leader, js_507_root,
                            "cv47507-attempt-1")
    _replay_report(cluster, map_headers, str_leader, js_507_root,
                   "cv47507-attempt-1", js_507)
    _assert_files_present(js_507["files"], "507 后同键重试")
    _pass(f"恢复两个 follower 后同键重试成功且冻结重放稳定，"
          f"query_id={js_507['query_id']} holders={sorted(js_507['files'])}")
    return js_q


# ---------------------------------------------------------------------------
# 报告 / 磁盘证据
# ---------------------------------------------------------------------------


def _seed_root(cluster, map_headers, str_node: str, str_tag: str) -> dict:
    fl._seed_lineage(cluster, map_headers, str_tag, str_node)
    return {"kind": "episode", "id": f"robot/failover/{str_tag}/attempt-001"}


def _seed_run_root(cluster, map_headers, str_node: str, str_tag: str):
    """用正常导入 API 建 run→checkpoint 边，返回 `(trace 根, training_run 的真实 evidence_id)`。

    复用 failover fixture 的既有导入路径：training_run 的 `initialization` 产出
    `initialized_from`（run→checkpoint）；同包再导入 checkpoint 事实把端点升为 KNOWN，
    导出遍历才能带上该边及其 evidence_ids。只提交真实记录，不新增/伪造节点或边。
    """
    str_run_id = f"cv47-run-{str_tag}-{int(time.time_ns()) % 10**9}"
    str_ckpt_run_id = f"base-{str_run_id}"
    str_ckpt_digest = hashlib.sha256(f"cv47-checkpoint-{str_tag}".encode()).hexdigest()
    js_training_run = fl._mk_training_run_payload(
        str_run_id, "attempt-001", f"snapshot-{str_tag}",
        hashlib.sha256(f"cv47-snapshot-{str_tag}".encode()).hexdigest(),
        hashlib.sha256(f"cv47-config-{str_tag}".encode()).hexdigest(),
        str_ckpt_run_id, "attempt-000", 10, str_ckpt_digest)
    js_checkpoint = {"schema_version": 1, "run_id": str_ckpt_run_id,
                     "attempt_id": "attempt-000", "step": 10,
                     "inventory_file": f"inventories/{str_tag}-checkpoint.json",
                     "inventory_sha256": str_ckpt_digest}
    _js_seed, v_items = fl._seed_lineage(
        cluster, map_headers, str_tag, str_node,
        js_training_run=js_training_run, js_checkpoint=js_checkpoint)
    str_evidence = fl._training_run_item_evidence_id(
        v_items, "training_run", f"{str_run_id}/{str_tag}/training/r1")
    return {"kind": "run", "id": str_run_id}, str_evidence


def _parse_json_bytes(by_body, str_label: str) -> dict:
    try:
        js = json.loads(bytes(by_body).decode("utf-8")) if by_body else {}
    except (TypeError, UnicodeDecodeError, json.JSONDecodeError) as exc:
        raise SmokeError(f"{str_label} 不是合法 JSON: {exc}") from exc
    if not isinstance(js, dict):
        raise SmokeError(f"{str_label} 不是 JSON 对象: {js!r}")
    return js


def _create_report(cluster, map_headers, str_node: str, js_root: dict,
                   str_idempotency_key: str,
                   b_require_phase_a_chunks: bool = True) -> dict:
    """提交 trace 查询，返回身份 + 磁盘副本 + 导出正文（含 evidence_ids）。

    POST 同键重放返回既有身份；导出从持有报告 chunk 的节点读取，避免把“本机没有副本”
    误判成报告丢失。`b_require_phase_a_chunks=False` 用于 gate 关闭时的 legacy 报告：
    它不走 Phase A 单块布局，只要求可读，不把 legacy 存储误判成 CV47 失败。
    """
    tp_deadline = time.monotonic() + 60.0
    js_post = None
    while time.monotonic() < tp_deadline:
        n_status, by_body = cm.http_request(
            "POST", cluster.http_url(str_node, "/v1/lineage/trace"), {"root": js_root},
            {**map_headers, "Idempotency-Key": str_idempotency_key},
            timeout=60, b_binary=True)
        if n_status == 200:
            js_post = _parse_json_bytes(by_body, "trace POST")
            break
        if n_status == 503:
            time.sleep(0.3)
            continue
        raise SmokeError(f"trace POST HTTP {n_status}: {by_body!r}")
    if js_post is None:
        raise SmokeError("trace POST 在 60s 内持续 503（元数据未跟上 Leader）")
    str_query_id = js_post.get("query_id")
    str_report_sha = js_post.get("report_sha256")
    if not isinstance(str_query_id, str) or len(str_query_id) != 32:
        raise SmokeError(f"trace POST 缺少 32hex query_id: {js_post!r}")
    if not isinstance(str_report_sha, str) or len(str_report_sha) != 64:
        raise SmokeError(f"trace POST 缺少 64hex report_sha256: {js_post!r}")

    if b_require_phase_a_chunks:
        map_files = _wait_report_chunks(cluster, str_report_sha)
    else:
        map_files = {}
    js_export = _export_from_chunk_holder(cluster, map_headers, map_files,
                                          str_query_id, str_report_sha)
    js_report = js_export.get("report")
    if not isinstance(js_report, dict):
        raise SmokeError(f"导出缺少 report 对象: {js_export!r}")
    v_evidence = sorted({
        str_evidence
        for str_collection in ("nodes", "edges", "impacts")
        for js_row in js_report.get(str_collection, [])
        if isinstance(js_row, dict)
        for str_evidence in js_row.get("evidence_ids", [])
        if isinstance(str_evidence, str)
    })
    return {
        "query_id": str_query_id,
        "report_sha256": str_report_sha,
        "blob_id": _derive_blob_id(cm.k_project, str_query_id, str_report_sha),
        "files": map_files,
        "evidence_ids": v_evidence,
        "report": js_report,
    }


def _wait_report_chunks(cluster, str_report_sha: str) -> dict:
    tp_deadline = time.monotonic() + 30.0
    str_last = "未扫描"
    while time.monotonic() < tp_deadline:
        try:
            map_files = _scan_report_chunks(cluster, str_report_sha)
        except SmokeError as exc:
            str_last = str(exc)
            time.sleep(0.3)
            continue
        if len(map_files) >= k_min_durable_replicas:
            return map_files
        str_last = f"只找到 {len(map_files)} 个节点副本: {sorted(map_files)}"
        time.sleep(0.3)
    raise SmokeError(f"报告 {str_report_sha} 的物理副本不足: {str_last}")


def _scan_report_chunks(cluster, str_report_sha: str) -> dict:
    """按正文 SHA-256 找报告 chunk；同时验证路径名、正文摘要与正代际 tag。"""
    map_files = {}
    for str_node in cm.k_nodes:
        path_chunks = cluster.m_map_root[str_node] / "chunks"
        if not path_chunks.is_dir():
            continue
        for path_file in path_chunks.rglob("*.chunk"):
            try:
                by_body = path_file.read_bytes()
            except OSError:
                continue
            str_sha = hashlib.sha256(by_body).hexdigest()
            if str_sha != str_report_sha:
                continue
            str_chunk_id = path_file.name[:-len(".chunk")]
            if str_chunk_id != str_sha:
                raise SmokeError(
                    f"{str_node}: chunk 路径名 {str_chunk_id} 与正文摘要 {str_sha} 不符")
            n_tag = _read_tag_file(Path(str(path_file) + ".gen"))
            if n_tag is None:
                raise SmokeError(f"{str_node}: chunk {str_chunk_id} 缺少正代际 tag")
            map_files[str_node] = {
                "chunk_id": str_chunk_id,
                "path": path_file,
                "tag": n_tag,
                "sha": str_sha,
                "size": len(by_body),
            }
            break
    return map_files


def _export_from_chunk_holder(cluster, map_headers, map_files: dict,
                              str_query_id: str, str_report_sha: str) -> dict:
    v_nodes = sorted(map_files) + [str_node for str_node in cm.k_nodes
                                   if str_node not in map_files]
    js_last = None
    for str_node in v_nodes:
        n_status, js_export = _get(
            cluster, map_headers, str_node,
            f"/v1/lineage/queries/{str_query_id}/export?format=json")
        js_last = js_export
        if n_status != 200 or not isinstance(js_export, dict):
            continue
        if js_export.get("report_sha256") != str_report_sha:
            raise SmokeError(
                f"{str_node}: 导出 report_sha256 不符 {js_export.get('report_sha256')!r} "
                f"!= {str_report_sha!r}")
        js_report = js_export.get("report")
        if not isinstance(js_report, dict) or js_report.get("query_id") != str_query_id:
            raise SmokeError(f"{str_node}: 导出 report/query_id 不符: {js_export!r}")
        return js_export
    raise SmokeError(f"报告 {str_query_id} 在持有 chunk 的节点上均不可导出: {js_last!r}")


def _assert_files_present(map_files: dict, str_label: str) -> None:
    for str_node, js_file in map_files.items():
        path_file = js_file["path"]
        if not path_file.is_file():
            raise SmokeError(f"{str_label}: {str_node} 缺少物理文件 {path_file}")
        if path_file.stat().st_size != js_file["size"]:
            raise SmokeError(
                f"{str_label}: {str_node} 文件大小漂移 "
                f"{path_file.stat().st_size} != {js_file['size']}")
        if hashlib.sha256(path_file.read_bytes()).hexdigest() != js_file["sha"]:
            raise SmokeError(f"{str_label}: {str_node} 文件正文摘要漂移")
        n_tag = _read_tag_file(Path(str(path_file) + ".gen"))
        if n_tag != js_file["tag"]:
            raise SmokeError(
                f"{str_label}: {str_node} tag {n_tag!r} != {js_file['tag']!r}")


def _assert_files_absent(map_files: dict, str_label: str) -> None:
    for str_node, js_file in map_files.items():
        path_file = js_file["path"]
        if path_file.exists():
            raise SmokeError(f"{str_label}: {str_node} 原始文件仍存在 {path_file}")
        if Path(str(path_file) + ".gen").exists():
            raise SmokeError(f"{str_label}: {str_node} 原始 tag 仍存在")


def _wait_files_absent(map_files: dict, str_label: str,
                       n_timeout: float = k_wait_gc) -> None:
    tp_deadline = time.monotonic() + n_timeout
    while time.monotonic() < tp_deadline:
        try:
            _assert_files_absent(map_files, str_label)
            return
        except SmokeError:
            time.sleep(0.3)
    # 超时再跑一次，把具体未消失的节点/路径带进错误。
    _assert_files_absent(map_files, str_label)
    raise SmokeError(f"{str_label}: 原始 chunk 文件在 {n_timeout:g}s 内未删除")


def _assert_files_persist(map_files: dict, str_label: str, n_seconds: float = 8.0) -> None:
    tp_deadline = time.monotonic() + n_seconds
    while time.monotonic() < tp_deadline:
        _assert_files_present(map_files, str_label)
        time.sleep(0.5)


def _chunk_snapshot(cluster) -> dict:
    map_snapshot = {}
    for str_node in cm.k_nodes:
        set_ids = set()
        path_chunks = cluster.m_map_root[str_node] / "chunks"
        if path_chunks.is_dir():
            for path_file in path_chunks.rglob("*.chunk"):
                set_ids.add(path_file.name[:-len(".chunk")])
        map_snapshot[str_node] = frozenset(set_ids)
    return map_snapshot


def _assert_no_chunk_changes(map_before: dict, map_after: dict, str_label: str) -> None:
    for str_node in cm.k_nodes:
        set_before = map_before.get(str_node, frozenset())
        set_after = map_after.get(str_node, frozenset())
        if set_before == set_after:
            continue
        v_added = sorted(set_after - set_before)
        v_removed = sorted(set_before - set_after)
        raise SmokeError(
            f"{str_label}: {str_node} chunk 集合变化 added={v_added} removed={v_removed}")


def _first_readable(cluster, map_headers, v_nodes, str_path: str,
                    fn_accept=None):
    """按 v_nodes 顺序读；返回 (node, js) 或抛出带最后响应的错误。"""
    js_last = None
    n_last = None
    for str_node in v_nodes:
        n_status, js = _get(cluster, map_headers, str_node, str_path)
        js_last, n_last = js, n_status
        if n_status != 200 or not isinstance(js, dict):
            continue
        if fn_accept is None or fn_accept(js):
            return str_node, js
    raise SmokeError(f"{str_path} 在 {list(v_nodes)} 均不可读: HTTP {n_last} {js_last!r}")


def _assert_evidence_readable(cluster, map_headers, v_nodes, v_evidence) -> None:
    if not v_evidence:
        raise SmokeError("报告没有 evidence_ids：R1 fixture 必须包含已导入的真实证据")
    for str_evidence in v_evidence:
        _first_readable(
            cluster, map_headers, v_nodes, f"/v1/lineage/evidence/{str_evidence}",
            fn_accept=lambda js, str_want=str_evidence:
            js.get("evidence_id") == str_want)
    _pass(f"报告 evidence 仍可读（{len(v_evidence)} 条）")


def _purge_report(cluster, map_headers, str_node: str, str_query_id: str,
                  str_key: str) -> None:
    n_status, js_page = _wait_status(
        cluster, map_headers, str_node, f"/v1/lineage/queries/{str_query_id}", 200)
    if n_status != 200 or not isinstance(js_page, dict):
        raise SmokeError(f"purge 前 GET {str_query_id} HTTP {n_status}: {js_page!r}")
    n_revision = js_page.get("revision")
    if not isinstance(n_revision, int) or isinstance(n_revision, bool) or n_revision < 1:
        raise SmokeError(f"purge 前报告 revision 非法: {js_page!r}")
    n_status, js = _post(cluster, map_headers, str_node,
                         f"/v1/lineage/queries/{str_query_id}/purge",
                         {"expected_revision": n_revision, "reason": "CV47 acceptance"},
                         str_key)
    if n_status not in (200, 202):
        raise SmokeError(f"purge HTTP {n_status}: {js!r}")
    for str_suffix, str_label in (("", "GET"), ("/export?format=json", "export")):
        n_status, js = _wait_status(
            cluster, map_headers, str_node,
            f"/v1/lineage/queries/{str_query_id}{str_suffix}", 410)
        if n_status != 410:
            raise SmokeError(f"purge 后 {str_label} 不是 410: {n_status} {js!r}")
    _pass(f"purge {str_query_id}: GET/export 410")


# ---------------------------------------------------------------------------
# 重启/换主后冻结重放
# ---------------------------------------------------------------------------


def _replay_report(cluster, map_headers, str_node: str, js_root: dict,
                   str_key: str, js_baseline: dict) -> dict:
    tp_deadline = time.monotonic() + 60.0
    js_post = None
    while time.monotonic() < tp_deadline:
        n_status, by_body = cm.http_request(
            "POST", cluster.http_url(str_node, "/v1/lineage/trace"), {"root": js_root},
            {**map_headers, "Idempotency-Key": str_key}, timeout=60, b_binary=True)
        if n_status == 200:
            js_post = _parse_json_bytes(by_body, "trace replay POST")
            break
        if n_status == 503:
            time.sleep(0.3)
            continue
        raise SmokeError(f"重放 trace POST HTTP {n_status}: {by_body!r}")
    if js_post is None:
        raise SmokeError("重放 trace POST 在 60s 内持续 503")
    str_query_id = js_post.get("query_id")
    str_report_sha = js_post.get("report_sha256")
    if (str_query_id != js_baseline["query_id"] or
            str_report_sha != js_baseline["report_sha256"]):
        raise SmokeError(
            f"冻结重放生成了新身份: query_id={str_query_id!r} report_sha={str_report_sha!r} "
            f"(baseline {js_baseline['query_id']!r}/{js_baseline['report_sha256']!r})")
    if _derive_blob_id(cm.k_project, str_query_id, str_report_sha) != js_baseline["blob_id"]:
        raise SmokeError("冻结重放的 blob_id 与基线不一致")
    _pass("同 Idempotency-Key 冻结重放保持 query_id/report_sha/blob_id，不新开 ID")
    return js_post


def _restart_and_replay(cluster, map_headers, js_root: dict, str_key: str,
                        js_baseline: dict) -> None:
    str_leader = _leader(cluster)
    set_holders = set(js_baseline["files"])
    b_all_hold = set_holders == set(cm.k_nodes)
    map_before = _chunk_snapshot(cluster)

    if str_leader in set_holders:
        if b_all_hold:
            # 三个节点都有副本：换主后新 Leader 必然仍持有报告 chunk。
            cluster.stop(str_leader)
            v_rest = [str_node for str_node in cm.k_nodes if str_node != str_leader]
            if not cluster.wait_ready(v_rest, k_wait_ready):
                raise SmokeError("停 Leader 后剩余节点未就绪")
            str_replay = _leader(cluster, v_rest)
            _replay_report(cluster, map_headers, str_replay, js_root, str_key, js_baseline)
            cluster.start(str_leader)
            if not cluster.wait_ready(cm.k_nodes, k_wait_ready):
                raise SmokeError("旧 Leader 回归后节点未就绪")
            _leader(cluster)
            _pass(f"重启/换主（{str_leader} -> {str_replay}）后冻结重放通过")
        else:
            # 只有部分节点持有 chunk：重启一个不持有 chunk 的 follower，避免把唯一副本
            # 停机；重放仍发给持有 chunk 的当前 Leader。
            v_candidates = [str_node for str_node in cm.k_nodes
                            if str_node != str_leader and str_node not in set_holders]
            if not v_candidates:
                v_candidates = [str_node for str_node in cm.k_nodes if str_node != str_leader]
            str_restart = v_candidates[0]
            cluster.stop(str_restart)
            cluster.start(str_restart)
            if not cluster.wait_ready(cm.k_nodes, k_wait_ready):
                raise SmokeError(f"重启 {str_restart} 后节点未就绪")
            str_replay = _leader(cluster)
            if str_replay not in set_holders:
                raise SmokeError(
                    f"重启 follower 后 Leader 变为不持有报告 chunk 的 {str_replay}，"
                    "无法在不读远端的前提下验证冻结重放")
            _replay_report(cluster, map_headers, str_replay, js_root, str_key, js_baseline)
            _pass(f"重启节点 {str_restart} 后冻结重放通过（Leader {str_replay} 持有 chunk）")
    else:
        # 当前 Leader 不持有报告 chunk：其余两节点必然都是持有者（副本数 >=2），换主后
        # 新 Leader 一定持有 chunk。
        cluster.stop(str_leader)
        v_rest = [str_node for str_node in cm.k_nodes if str_node != str_leader]
        if not cluster.wait_ready(v_rest, k_wait_ready):
            raise SmokeError("停 Leader 后剩余节点未就绪")
        str_replay = _leader(cluster, v_rest)
        if str_replay not in set_holders:
            raise SmokeError(
                f"换主后新 Leader {str_replay} 不持有报告 chunk，无法在不读远端的前提下验证冻结重放")
        _replay_report(cluster, map_headers, str_replay, js_root, str_key, js_baseline)
        cluster.start(str_leader)
        if not cluster.wait_ready(cm.k_nodes, k_wait_ready):
            raise SmokeError("旧 Leader 回归后节点未就绪")
        _leader(cluster)
        _pass(f"重启/换主（{str_leader} -> {str_replay}）后冻结重放通过")

    _wait_capability_consistent(cluster, map_headers, cm.k_nodes)
    map_after = _chunk_snapshot(cluster)
    _assert_no_chunk_changes(map_before, map_after, "冻结重放后")
    _assert_files_present(js_baseline["files"], "冻结重放后")
    _pass("冻结重放后物理 chunk 文件集合与代际不变")


# ---------------------------------------------------------------------------
# 自测
# ---------------------------------------------------------------------------


def _run_self_tests() -> int:
    _pass("self-test: membership decision")
    assert _membership_decision({}, 47) == "missing"
    assert _membership_decision({"node-1": None}, 47) == "missing"
    assert _membership_decision({"node-1": 47, "node-2": None}, 47) == "incomplete"
    assert _membership_decision({"node-1": 46, "node-2": 46}, 47) == "not_executed"
    assert _membership_decision({"node-1": 47, "node-2": 46}, 47) == "mixed"
    assert _membership_decision({"node-1": 47, "node-2": 48}, 47) == "ok"

    _pass("self-test: route presence")
    assert _route_present_from_status(404) is False
    assert _route_present_from_status(405) is True
    assert _route_present_from_status(200) is True
    assert _route_present_from_status(401) is True

    _pass("self-test: helper argv shape")
    assert _helper_argv("/h", "report-quota", "/r", ["a" * 32]) == [
        "/h", "report-quota", "/r", "a" * 32]
    assert _helper_argv("/h", "enable-gc-v2", "/r", []) == [
        "/h", "enable-gc-v2", "/r"]

    _pass("self-test: capacity ratio is allowed")
    path_ratio = Path(tempfile.mkdtemp(prefix="sp-cv47-ratio-"))
    try:
        str_ratio = _capacity_ratio_for_root(path_ratio)
        if str_ratio is not None:
            assert 0.0 <= float(str_ratio) < 1.0
            assert len(str_ratio.split(".")) == 2
    finally:
        shutil.rmtree(path_ratio, ignore_errors=True)

    _pass("self-test: blob id / chunk path")
    str_blob = _derive_blob_id("a" * 32, "b" * 32, "c" * 64)
    assert len(str_blob) == 32 and str_blob == str_blob.lower()
    assert str_blob == _derive_blob_id("a" * 32, "b" * 32, "c" * 64)
    assert str_blob != _derive_blob_id("a" * 32, "b" * 32, "d" * 64)
    str_chunk = "0123456789abcdef" * 4
    assert _chunk_relpath(str_chunk) == f"chunks/01/23/{str_chunk}.chunk"

    _pass("self-test: chunk tag reader")
    path_root = Path(tempfile.mkdtemp(prefix="sp-cv47-selftest-"))
    try:
        path_file = path_root / "chunk.bin"
        path_file.write_bytes(b"x")
        assert _read_tag_file(Path(str(path_file) + ".gen")) is None
        Path(str(path_file) + ".gen").write_text("7\n", encoding="ascii")
        assert _read_tag_file(Path(str(path_file) + ".gen")) == 7
        Path(str(path_file) + ".gen").write_text("0", encoding="ascii")
        assert _read_tag_file(Path(str(path_file) + ".gen")) is None
        Path(str(path_file) + ".gen").write_text("garbage", encoding="ascii")
        assert _read_tag_file(Path(str(path_file) + ".gen")) is None
    finally:
        shutil.rmtree(path_root, ignore_errors=True)

    print("SELF-TEST OK")
    return 0


# ---------------------------------------------------------------------------
# main
# ---------------------------------------------------------------------------


def main() -> int:
    if "--self-test" in sys.argv[1:]:
        return _run_self_tests()

    str_bin = fl._resolve_bin_or_exit()
    if str_bin is None:
        return 2
    path_root = Path(tempfile.mkdtemp(prefix="sp-lineage-cv47-"))
    cluster = None
    b_ok = False
    b_not_executed = False
    try:
        # helper 是 Phase B 的硬依赖；在拉起集群前先判定，缺失即 NOT_EXECUTED。
        str_helper = _helper_bin()
        cluster = cm.Cluster(path_root, str_bin,
                             {"EXPIRE_SWEEP_SECONDS": "2", "GC_GRACE_SECONDS": "2"})
        cluster.bootstrap_all()
        fl._bootstrap_user(cluster)
        cluster.start_all()
        if not cluster.wait_ready(cm.k_nodes, k_wait_ready):
            raise SmokeError("三节点未就绪")
        str_leader = _leader(cluster)
        map_headers = fl._login(cluster, str_leader)

        _membership_preflight(cluster)
        _assert_three_voter_topology(cluster)

        # 路由/证据 affordance 必须在做任何业务写入前判定；缺失即 NOT_EXECUTED。
        str_gate_path = _require_route(
            cluster, map_headers, str_leader, (k_gate_path,),
            "SP_TEST_CV47_REPORT_BLOB_GATE_PATH", "Phase A report-blob gate")
        str_retire_gate_path = _require_route(
            cluster, map_headers, str_leader, (k_retire_gate_path,),
            "SP_TEST_CV47_RETIRE_GATE_PATH", "Phase B retire gate")

        fl._enable_lineage(cluster, map_headers, _leader(cluster))
        _pass("lineage 已启用")
        str_leader = _leader(cluster)
        _pass(f"preflight OK（gate={str_gate_path} retire_gate={str_retire_gate_path} "
              f"helper={str_helper}）")

        # 1) gate 关闭时的 legacy 报告。
        js_legacy_root = _seed_root(cluster, map_headers, str_leader, "legacy")
        js_legacy = _create_report(cluster, map_headers, str_leader, js_legacy_root,
                                   "cv47-legacy-report-1",
                                   b_require_phase_a_chunks=False)
        _pass(f"legacy 报告可读 query_id={js_legacy['query_id']}")

        # 2) 启用 Phase A gate，创建 fresh Phase A 报告。
        str_leader = _leader(cluster)
        _enable_gate(cluster, map_headers, str_leader, str_gate_path,
                     "cv47-report-blob-gate-enable")
        js_r1_root, str_r1_evidence = _seed_run_root(cluster, map_headers, str_leader,
                                                     "cv47a")
        js_r1 = _create_report(cluster, map_headers, str_leader, js_r1_root,
                               "cv47-phasea-r1")
        _pass(f"Phase A R1 query_id={js_r1['query_id']} blob={js_r1['blob_id']} "
              f"物理副本节点={sorted(js_r1['files'])}")
        # R1 必须带上导入回执里那条 training_run 的真实 evidence_id；缺失即失败，
        # 不能把 absence 降级成 SKIP 或换成伪造行。
        if str_r1_evidence not in js_r1["evidence_ids"]:
            raise SmokeError(
                f"R1 导出未包含导入的真实 evidence_id={str_r1_evidence}："
                f"{js_r1['evidence_ids']}")
        _pass(f"Phase A R1 含真实导入证据 evidence_id={str_r1_evidence}")
        # 正常三 voter 的显式冻结目标断言：不足/超出三目标都 NOT_EXECUTED，不能把
        # quorum/507 前提缺失静默降级成 skip。
        _assert_frozen_targets_three(cluster, map_headers, str_helper, js_r1,
                                     "Phase A R1")

        # 3) 同 key 重启/换主后重放，不新开 ID。
        _restart_and_replay(cluster, map_headers, js_r1_root, "cv47-phasea-r1", js_r1)

        # 第二份 Phase A 报告：用于证明精确 retirement 不波及其它报告。
        str_leader = _leader(cluster)
        js_r2_root = _seed_root(cluster, map_headers, str_leader, "cv47b")
        js_r2 = _create_report(cluster, map_headers, str_leader, js_r2_root,
                               "cv47-phasea-r2")
        _pass(f"Phase A R2 query_id={js_r2['query_id']} blob={js_r2['blob_id']}")

        # 3b) 正常二进制上的 durable quorum / 507 取证；结束后恢复全部健康，再做主线 retire。
        _assert_all_running(cluster)
        js_q_quorum = _exercise_quorum_and_507(cluster, map_headers, str_helper,
                                               path_root)
        _assert_all_running(cluster)
        _assert_files_present(js_r1["files"], "quorum/507 实验后 R1")
        _assert_files_present(js_r2["files"], "quorum/507 实验后 R2")

        # 4) 逻辑 purge：410；配额下降；物理文件仍保留（Phase A hold 保护）。
        # 采样前先在目标 follower 上读到 R2 可读，证明报告发布已 apply，再停机读 canonical
        # quota；保证“报告已回复 + fresh read/apply”之后才取配额样本。
        str_leader = _leader(cluster)
        n_quota_before = _sample_report_quota(
            cluster, map_headers, str_helper, str_leader, cm.k_project,
            str_expected_query=js_r2["query_id"], n_expected_status=200,
            v_preferred=sorted(js_r2["files"]))
        if n_quota_before <= 0:
            raise SmokeError(f"purge 前 canonical quota 非正: {n_quota_before}")
        _purge_report(cluster, map_headers, str_leader, js_r1["query_id"],
                      "cv47-purge-r1")
        _assert_files_present(js_r1["files"], "purge 后 R1")
        _pass("逻辑 purge 后 R1 原始 chunk 文件/tag 仍保留")
        str_leader = _leader(cluster)
        n_quota_after = n_quota_before
        for n_attempt in range(3):
            # 先在 follower 上读到 410，证明清理已 apply，再停机读同一 canonical key。
            n_quota_after = _sample_report_quota(
                cluster, map_headers, str_helper, str_leader, cm.k_project,
                str_expected_query=js_r1["query_id"], n_expected_status=410,
                v_preferred=sorted(js_r1["files"]))
            if n_quota_after < n_quota_before:
                break
            time.sleep(0.5)
        if n_quota_after >= n_quota_before:
            raise SmokeError(
                f"purge 后 canonical quota 未下降: {n_quota_before} -> {n_quota_after}")
        _pass(f"purge 后 canonical quota 下降 {n_quota_before} -> {n_quota_after}")
        for str_label, js_other in (("R2", js_r2), ("legacy", js_legacy)):
            v_read_nodes = sorted(js_other["files"]) + [str_node for str_node in cm.k_nodes
                                                        if str_node not in js_other["files"]]
            _first_readable(cluster, map_headers, v_read_nodes,
                            f"/v1/lineage/queries/{js_other['query_id']}",
                            fn_accept=lambda js: js.get("query_id") is not None)
            _pass(f"R1 purge 后 {str_label} 仍可读")

        # 5) Phase B 前置：retire gate 未开期间，维护循环不得删除 R1 物理文件。
        _assert_files_persist(js_r1["files"], "retire gate 未开期间 R1", n_seconds=8.0)
        _pass("retire gate 未开期间 R1 物理文件持续保留")

        # retire gate 在 chunk_gc_v2 未启用时启用必须 409，且不得产生永久 gate。
        str_leader = _leader(cluster)
        _try_enable_retire_gate_before_chunk_gc(cluster, map_headers, str_leader,
                                                str_retire_gate_path)
        _assert_files_present(js_r1["files"], "retire gate 前置拒绝后 R1")

        # 6) 通过停机 helper 入队固定 CV3 命令；重启后 admin queue 正常提交并确认 marker。
        str_leader = _leader(cluster)
        _enable_gc_v2_via_helper(cluster, map_headers, str_helper, str_leader)
        str_leader = _leader(cluster)
        _enable_gate(cluster, map_headers, str_leader, str_retire_gate_path,
                     "cv47-report-blob-retire-gate-enable", _retire_gate_body())
        _wait_files_absent(js_r1["files"], "自动 retirement 后 R1")
        _pass("chunk_gc_v2 + 两个 gate 后 R1 原始物理文件/tag 已被精确 retirement")

        # R2/legacy 不受影响；R1 evidence 仍可读（protection-only/adopted 行为只从
        # 可读性取证，不断言内部 adopted 字段）。
        _assert_files_present(js_r2["files"], "R1 retirement 后 R2")
        for str_label, js_other in (("R2", js_r2), ("legacy", js_legacy)):
            v_read_nodes = sorted(js_other["files"]) + [str_node for str_node in cm.k_nodes
                                                        if str_node not in js_other["files"]]
            _first_readable(cluster, map_headers, v_read_nodes,
                            f"/v1/lineage/queries/{js_other['query_id']}",
                            fn_accept=lambda js: js.get("query_id") is not None)
            _pass(f"R1 retirement 后 {str_label} 仍可读")
        n_status, js_page = _get(cluster, map_headers, str_leader,
                                 f"/v1/lineage/queries/{js_r1['query_id']}")
        if n_status != 410:
            raise SmokeError(f"retirement 后 R1 不是 410: HTTP {n_status} {js_page!r}")
        v_evidence_nodes = sorted(js_r1["files"]) + [str_node for str_node in cm.k_nodes
                                                     if str_node not in js_r1["files"]]
        if str_r1_evidence not in js_r1["evidence_ids"]:
            raise SmokeError(f"R1 evidence 集合缺少导入回执 ID {str_r1_evidence}")
        _assert_evidence_readable(cluster, map_headers, v_evidence_nodes,
                                  js_r1["evidence_ids"])
        _pass("R2/legacy 与 R1 evidence 保持可读；retirement 只影响 R1")

        # 7) 可选：2 副本 quorum 报告 purge 后仍保留——hold 目标有 3 个，但只有 2 个
        #    fresh proof；retire scan 必须拒绝，不能在缺第三目标证明时物理删除。
        if js_q_quorum is not None:
            str_leader = _leader(cluster)
            v_hold_followers = [str_node for str_node in sorted(js_q_quorum["files"])
                                if str_node != str_leader]
            str_hold_node = (v_hold_followers[0] if v_hold_followers
                             else _pick_follower(cluster, str_leader))
            js_hold = _read_hold_targets(cluster, map_headers, str_helper,
                                         str_hold_node, str_leader,
                                         js_q_quorum["blob_id"],
                                         str_query_id=js_q_quorum["query_id"])
            v_hold_targets = js_hold["target_replicas"]
            if (len(v_hold_targets) != k_expected_frozen_targets or
                    sorted(v_hold_targets) != sorted(cm.k_nodes)):
                raise SmokeError(
                    f"quorum 报告的 hold 目标 {v_hold_targets!r} != "
                    f"{k_expected_frozen_targets} voters {sorted(cm.k_nodes)}；"
                    "正常三 voter 拓扑不应出现该结果")
            if not set(js_q_quorum["files"]).issubset(set(v_hold_targets)):
                raise SmokeError(
                    f"实际文件 holders {sorted(js_q_quorum['files'])} 不在 hold 目标 "
                    f"{v_hold_targets!r} 内")
            _purge_report(cluster, map_headers, str_leader,
                          js_q_quorum["query_id"], "cv47-purge-quorum")
            _assert_files_present(js_q_quorum["files"], "quorum 报告 purge 后")
            _assert_files_persist(js_q_quorum["files"],
                                  "缺完整 fresh proof 的 quorum 报告", n_seconds=8.0)
            _pass("2 副本 quorum 报告 purge 后仍保留（hold 目标三 voter 多于 2 个 fresh 副本，"
                  "retirement 拒绝）")

        # 文件消失早于 retire completion 复制提交。用已停止 Leader 的权威记录核对
        # 同一代确实标成 RETIRED，并且对应 GC 待办已清除。
        str_leader = _leader(cluster)
        cluster.stop_all()
        js_retire = _run_helper(str_helper, cluster, str_leader, "retire-status",
                                [js_r1["blob_id"]])
        if (js_retire.get("query_id") != js_r1["query_id"] or
                {(js_retire.get("chunk_id"), js_retire.get("generation"))} != {
                    (js_file["chunk_id"], js_file["tag"]) for js_file in js_r1["files"].values()
                } or sorted(js_retire.get("targets", [])) != sorted(cm.k_nodes) or
                js_retire.get("owner_state") != "RETIRED" or
                js_retire.get("retire_state") != "RETIRED" or
                js_retire.get("pending") is not False):
            raise SmokeError(f"R1 精确代次未完成退役: {js_retire!r}")
        _pass("停机 Leader 确认 R1 原代次和三目标均已退役，GC 待办已清除")

        if k_skips:
            print(f"SUMMARY: 已完成，{len(k_skips)} 项 SKIP（未验证）：")
            for str_reason in k_skips:
                print(f"  - {str_reason}")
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
