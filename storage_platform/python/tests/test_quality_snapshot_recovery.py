"""T23 Q3：真实落后节点经 InstallSnapshot 恢复后，现代 QC 元数据随快照可见。

场景（同一流程覆盖安装协议的两个持久化崩溃边界）：

1. 三个节点用同一份离线引导根启动（固定项目/令牌/管理员账号），全部健康；
2. 在 Leader 上真实 seed modern QC（`annotated_multimodal_v1` + 已发布 schema=2
   报告与 curves sidecar）并完成一次公开 review ACCEPT，记下基线；
3. 选一个非 Leader 作 victim，先停它，再把它的运行目录指向**进程启动前**复制的
   独立陈旧根（只有引导状态，没有 QC）；原运行目录保留，不删除不覆盖；
4. victim 停机期间用既有无副作用命令（`POST /v1/packages`）推进 Leader 日志，只轮询
   **当前 Leader** 的 `engine.raft_snapshot_file`/`engine.raft_snapshot` 导出边界，
   等到该边界越过 post-QC 的 applied 水位与 victim 停机前 applied 水位；其它 survivor
   的本地快照水位不是本次 InstallSnapshot 的实际安装边界，不能参与取最大值；
5. 仅在 victim 启动时注入参数化 failpoint（`snapshot_install_after_raft_record_before_restore`
   或 `snapshot_install_after_restore_before_complete`），要求进程以 86 退出；去掉注入后
   用**同一个陈旧根**重启，据安装标记恢复；
6. 等 victim applied 追到 max(安装边界, Leader commit) 后，在 victim 本地核对
   配置、activation、flow/review/history/qc_ref 与 QC 版本 manifest 引用；Blob 正文
   不在 Raft 快照里，正文只在存活集群 Leader 上复核；
7. 恢复完成后在健康 Leader 上另跑一套独立的 post-recovery QC（新配置/源包/任务/
   flow/history/review/结果 manifest 与正文），证明恢复后的写路径仍可用。

取证边界：
- 只读公开 HTTP/指标/日志；不直读 RocksDB，不修改 claim，不跑外部备份。
- `SP_FAILPOINT_TEST=1` 是硬前置：未设置时在模块级跳过；设置后二进制缺失、未启用
  failpoints 或节点 RPC 不可用都直接失败，不静默 skip。
- 测试验证快照恢复后的元数据与引用，以及恢复后 Leader 上独立 QC 的正文可用；
  不声称曲线/报告正文在 victim 本地存在。
"""

from __future__ import annotations

import hashlib
import json
import os
import shutil
import time
import types
import uuid
from pathlib import Path

import pytest

import cluster_membership_smoke as smoke
import qc_multimodal_flow as multimodal
import sp_server

# 模块级 gate：未 opt-in 时跳过；opt-in 后二进制缺失/不可执行是硬错误。
if os.environ.get("SP_FAILPOINT_TEST", "").strip().lower() not in {
        "1", "true", "yes", "on"}:
    pytest.skip("未设置 SP_FAILPOINT_TEST=1：需要 -DSP_ENABLE_FAILPOINTS=ON 构建",
                allow_module_level=True)
try:
    k_bin = sp_server.server_bin()
except FileNotFoundError as exc:
    raise RuntimeError(f"SP_FAILPOINT_TEST=1 但服务端二进制缺失：{exc}") from exc

k_password = "t23-curves-snapshot-pw-01"
k_admin = "t23-curves-snapshot-admin"
k_empty_basis = "已逐帧查看完整 episode，确认没有任何可标注事件"
k_point_install = "snapshot_install_after_raft_record_before_restore"
k_point_after_restore = "snapshot_install_after_restore_before_complete"
k_exit_failpoint = 86
k_snapshot_events = ("engine.raft_snapshot_file", "engine.raft_snapshot")


def _view(cluster, str_node: str, path_root: Path):
    return types.SimpleNamespace(endpoint=cluster.http_url(str_node, ""),
                                 root=Path(path_root), project=smoke.k_project)


def _entry(js_info: dict, str_path: str) -> dict:
    for js_entry in (js_info.get("manifest") or {}).get("entries", []):
        if js_entry.get("path") == str_path:
            return js_entry
    raise AssertionError(f"QC 版本缺少清单条目：{str_path}")


def _get_json(cluster, str_node: str, str_path: str, headers: dict,
              n_expected: int = 200) -> dict:
    n_status, js_body = cluster.request(str_node, "GET", str_path, None, headers,
                                        timeout=30)
    assert n_status == n_expected, (str_node, str_path, n_status, js_body)
    return js_body


def _get_bytes(cluster, str_node: str, str_blob: str, headers: dict) -> bytes:
    n_status, by_body = cluster.request(
        str_node, "GET", f"/v1/blobs/{str_blob}", None, headers,
        timeout=60, b_binary=True)
    assert n_status == 200, (str_node, str_blob, n_status)
    return by_body


def _wait_get_equal(cluster, str_node: str, str_path: str, headers: dict,
                    js_expect: dict, n_timeout: float = 30.0) -> dict:
    """有界重试读取，直到返回正文与已冻结基线逐字段相等。"""
    tp_end = time.monotonic() + n_timeout
    js_last: dict = {}
    while time.monotonic() < tp_end:
        n_status, js_last = cluster.request(str_node, "GET", str_path, None, headers,
                                            timeout=15)
        if n_status == 200 and js_last == js_expect:
            return js_last
        time.sleep(0.2)
    raise AssertionError(f"{str_node}{str_path} 未恢复到冻结基线："
                         f"{json.dumps(js_last, ensure_ascii=False)[:800]}")


def _wait_metric(cluster, str_node: str, str_metric: str,
                 n_timeout: float = 30.0) -> float:
    tp_end = time.monotonic() + n_timeout
    while time.monotonic() < tp_end:
        js_metrics = cluster.metrics(str_node)
        if str_metric in js_metrics:
            return float(js_metrics[str_metric])
        time.sleep(0.2)
    raise AssertionError(f"{str_node} 缺少指标 {str_metric}")


def _wait_applied_after(cluster, str_node: str, n_after: int,
                        n_timeout: float = 30.0) -> int:
    tp_end = time.monotonic() + n_timeout
    n_last = 0
    while time.monotonic() < tp_end:
        n_last = int(_wait_metric(cluster, str_node, "sp_raft_applied_index", 5))
        if n_last > n_after:
            return n_last
        time.sleep(0.2)
    raise AssertionError(f"{str_node} applied_index 未超过 QC 前水位 {n_after}：{n_last}")


def _snapshot_boundary(js_event: dict):
    if js_event.get("event") not in k_snapshot_events:
        return None
    n_index = js_event.get("index")
    if isinstance(n_index, bool) or not isinstance(n_index, int) or n_index < 0:
        return None
    return n_index


def _wait_exit(proc, n_timeout: float) -> int | None:
    tp_end = time.monotonic() + n_timeout
    while time.monotonic() < tp_end:
        if proc.poll() is not None:
            return proc.returncode
        time.sleep(0.1)
    return None


def _wait_capability_all(cluster, headers: dict) -> None:
    """active 后的 cv=10/activation 必须在三个健康节点都可读。"""
    for str_node in smoke.k_nodes:
        view = _view(cluster, str_node, cluster.m_path_root)
        tp_end = time.monotonic() + 30.0
        js_last: dict = {}
        while time.monotonic() < tp_end:
            try:
                js_last = multimodal.capability(view, headers)
            except Exception:  # noqa: BLE001 - 节点追赶中的瞬时读失败按重试处理
                time.sleep(0.2)
                continue
            if js_last.get("quality_mode") == "annotated_multimodal_v1" \
                    and int(js_last.get("command_version") or 0) >= 10 \
                    and (js_last.get("activation") or {}).get("enabled") is True:
                break
            time.sleep(0.2)
        else:
            raise AssertionError(f"{str_node} 未看到激活后的 cv=10 capability：{js_last}")


def _accept_empty_review(cluster, str_leader: str, headers: dict,
                         str_package: str) -> dict:
    n_status, js_claim = cluster.request(
        str_leader, "POST",
        f"/v1/packages/{str_package}/annotation/episodes/0/claim",
        {"purpose": "review"}, headers)
    assert n_status == 201, (n_status, js_claim)
    view = _view(cluster, str_leader, cluster.m_path_root)
    js_flow = multimodal.flow(view, headers, str_package)
    js_body = {
        "lease_token": js_claim["lease_token"],
        "decision": "ACCEPT",
        "reason": "T23 snapshot recovery baseline review",
        "expected_revision": js_flow["revision"],
        "round": js_flow["round"],
        "generation": js_flow["generation"],
        "qc_ref": js_flow["qc_ref"],
        "empty_event_basis": k_empty_basis,
        "event_confirmations": [],
    }
    n_status, js_resp = cluster.request(
        str_leader, "POST",
        f"/v1/quality/packages/{str_package}/episodes/0/actions/review",
        js_body, {**headers, "Idempotency-Key": f"t23-snapshot-review-{uuid.uuid4().hex}"})
    assert n_status == 200, (n_status, js_resp)
    assert js_resp.get("state") == "APPROVED", js_resp
    assert (js_resp.get("review") or {}).get("decision") == "ACCEPT", js_resp
    return js_resp


def _seed_post_recovery_qc(cluster, str_node: str, headers: dict, str_label: str) -> dict:
    """在健康 Leader 上独立跑一次 post-recovery QC，覆盖 task/config/flow/history/review/manifest/body。

    不复用 victim 的恢复结果，也不调用只能给干净项目用的 seed_awaiting_review：项目已处于
    modern 模式，这里直接使用其下层的公开 HTTP/Worker 夹具，创建**不同**的配置、源包与
    结果包。仅用于证明恢复后 Leader 仍能产生并读回一套独立的 QC 证据。
    """
    view = _view(cluster, str_node, cluster.m_path_root / "post-recovery-qc")
    Path(view.root).mkdir(parents=True, exist_ok=True)
    js_config = multimodal.project_config()
    js_config["rules_version"] = "rules_t23_post"
    js_record = multimodal.create_project_config(view, headers, js_config)
    multimodal.activate(view, headers, js_record)
    js_curves = multimodal.build_curves_fixture(js_config)
    str_source, n_version, _str_manifest = multimodal.publish_source_package(view, headers)
    str_preview, n_preview = multimodal.publish_preview_package(
        view, headers, str_source, n_version,
        opt_frame_timestamps_us=list(js_curves["t_us"]))
    str_prep = multimodal.prepare_annotation(view, headers, str_source, n_version)
    multimodal.complete_preview_task(view, headers, str_prep, str_preview, n_preview)
    js_submitted = multimodal.submit_annotation(view, headers, str_source, str_label,
                                                v_events=[])
    js_flow = js_submitted.get("workflow") or {}
    assert js_flow.get("state") == "QC_QUEUED", js_flow
    str_task = js_flow["task_id"]
    js_task = _get_json(cluster, str_node, f"/v1/conversions/{str_task}", headers)
    from sp_client.client import StorageClient
    with StorageClient(view.endpoint, headers["Authorization"].split(" ", 1)[1],
                       str_project=view.project) as client:
        info = client.get_version(str_source, js_task["source_version"])
        js_source_version = {"package_id": str_source,
                             "version": js_task["source_version"],
                             "manifest_digest": info.opt_manifest_digest}
    str_qc_pkg, n_qc_ver = multimodal.publish_qc_result(
        view, headers, str_source, js_task, js_source_version, js_flow,
        js_record["config_id"], js_record["config_digest"], js_config,
        opt_curves=js_curves)
    js_flow = multimodal.flow(view, headers, str_source)
    assert js_flow.get("state") == "AWAITING_REVIEW", js_flow
    _accept_empty_review(cluster, str_node, headers, str_source)
    js_flow = multimodal.flow(view, headers, str_source)
    assert js_flow.get("state") == "APPROVED", js_flow
    js_history = multimodal.history(view, headers, str_source)
    js_reviews = _get_json(
        cluster, str_node,
        f"/v1/packages/{str_source}/annotation/episodes/0/reviews", headers)
    js_config_read = _get_json(
        cluster, str_node,
        f"/v1/admin/quality/project-configs/{js_record['config_id']}", headers)
    js_activation = _get_json(cluster, str_node, "/v1/admin/quality/activation", headers)
    js_task = _get_json(cluster, str_node, f"/v1/conversions/{str_task}", headers)
    js_info = _get_json(
        cluster, str_node, f"/v1/packages/{str_qc_pkg}/versions/{n_qc_ver}", headers)
    js_curves_ref = multimodal.curves_ref(js_curves)
    str_curves_path = js_curves_ref["path"]
    js_report_entry = _entry(js_info, "qc/episodes/000000.json")
    js_curves_entry = _entry(js_info, str_curves_path)
    js_index_entry = _entry(js_info, "qc/index.json")
    by_report = _get_bytes(cluster, str_node, js_report_entry["blob_id"], headers)
    by_curves = _get_bytes(cluster, str_node, js_curves_entry["blob_id"], headers)
    assert hashlib.sha256(by_report).hexdigest() == js_report_entry["sha256"]
    assert len(by_report) == js_report_entry["size"]
    assert hashlib.sha256(by_curves).hexdigest() == js_curves_ref["sha256"]
    assert len(by_curves) == js_curves_entry["size"]
    return {"source": str_source, "config": js_config_read,
            "config_id": js_record["config_id"],
            "config_digest": js_record["config_digest"],
            "activation": js_activation, "task": js_task, "flow": js_flow,
            "history": js_history, "reviews": js_reviews, "info": js_info,
            "qc_package": str_qc_pkg, "qc_version": n_qc_ver,
            "report_entry": js_report_entry, "curves_entry": js_curves_entry,
            "index_entry": js_index_entry,
            "report_sha256": hashlib.sha256(by_report).hexdigest(),
            "curves_ref": js_curves_ref, "report_bytes": by_report,
            "curves_bytes": by_curves}


def _wait_snapshot_boundary(cluster, v_nodes, n_floor: int,
                            n_timeout: float = 180.0) -> int:
    """用无副作用包创建推进日志；只轮询当前 Leader 的实际快照导出边界。

    非 Leader 的 `engine.raft_snapshot` 只是它自己的本地快照，不一定是 Leader 在
    victim 重启后实际通过 InstallSnapshot 发送的边界。把它们取最大值会把“另一个
    survivor 的本地水位”误当作真实安装边界，导致 clean open 的 snapshot_index 与
    预期不符。这里必须返回当前 Leader 已导出的、>= floor 的边界。
    """
    tp_end = time.monotonic() + n_timeout
    for n_index in range(800):
        if time.monotonic() >= tp_end:
            break
        str_leader = cluster.wait_leader(v_nodes, 10)
        if str_leader:
            n_status, _js = cluster.request(
                str_leader, "POST", "/v1/packages", {},
                {"Authorization": f"Bearer {smoke.k_token}",
                 "Idempotency-Key": f"t23-snapshot-fill-{n_index}"},
                timeout=30)
            if n_status not in (200, 201):
                time.sleep(0.05)
                continue
            for js_event in cluster.log_events(str_leader):
                n_boundary = _snapshot_boundary(js_event)
                if n_boundary is not None and n_boundary >= n_floor:
                    return n_boundary
        time.sleep(0.05)
    raise AssertionError(
        f"在 {n_timeout:g}s 内未观察到 Leader 的 >= {n_floor} 实际快照导出边界")


def _wait_catchup(cluster, str_victim: str, v_survivors,
                  n_boundary: int, n_timeout: float = 120.0) -> int:
    tp_end = time.monotonic() + n_timeout
    n_last = 0
    while time.monotonic() < tp_end:
        n_last = int(cluster.metric(str_victim, "sp_raft_applied_index") or 0)
        n_commit = max(int(cluster.metric(n, "sp_raft_commit_index") or 0)
                       for n in v_survivors)
        if n_last >= max(n_boundary, n_commit) and n_last > 0:
            return n_last
        time.sleep(0.3)
    raise AssertionError(f"{str_victim} 未追上 max(边界 {n_boundary}, Leader commit)："
                         f"applied={n_last}")


def _wait_applied_at_least(cluster, str_node: str, n_target: int,
                           n_timeout: float = 60.0) -> int:
    """有界等到 applied_index >= target；只用于恢复后新写入的追平证据。"""
    tp_end = time.monotonic() + n_timeout
    n_last = 0
    while time.monotonic() < tp_end:
        n_last = int(cluster.metric(str_node, "sp_raft_applied_index") or 0)
        if n_last >= n_target:
            return n_last
        time.sleep(0.2)
    raise AssertionError(f"{str_node} applied_index 未达到 {n_target}：{n_last}")


def _test_root_snapshot(path_root: Path, v_nodes) -> dict[str, Path]:
    map_stale = {n: path_root / f"{n}-pre-qc-stale" for n in v_nodes}
    for str_node in v_nodes:
        shutil.copytree(path_root / str_node, map_stale[str_node])
    return map_stale


@pytest.mark.parametrize("str_failpoint", [
    pytest.param(k_point_install, id="before_restore"),
    pytest.param(k_point_after_restore, id="before_complete"),
])
def test_quality_install_snapshot_recovers_qc_state(tmp_path, str_failpoint: str):
    """覆盖安装记录落盘后与 MetaState 恢复后的两个崩溃边界。

    - before_restore: `raftnode_runtime.cpp:969/1068`，Raft 安装记录已落盘、
      `resumePendingInstallLocked()` 尚未恢复 MetaState；
    - before_complete: `raftnode_runtime.cpp:1379/1423`，MetaState 已恢复、
      `completeSnapshotInstall()` 尚未清完成标记。
    两次都要求 victim 从同一陈旧根退出 86，再在同根无注入启动时于监听前恢复。
    """
    cluster = smoke.Cluster(
        tmp_path / "cluster", k_bin,
        map_extra_env={"SNAPSHOT_THRESHOLD": "100",
                       "SNAPSHOT_MIN_INTERVAL_MS": "1000",
                       "METRICS_REFRESH_SECONDS": "1"})
    # 预启动同一份离线引导现场：项目/令牌由 Cluster 建，账号由 seed 根建好后复制；
    # 再为每个节点保留一份启动前副本，供 victim 停机后换成“从未见过 QC”的独立根。
    cluster.bootstrap_all()
    path_seed = cluster.m_map_root[smoke.k_nodes[0]]
    sp_server.bootstrap_user(k_admin, k_password, [(smoke.k_project, True)],
                             path_seed, b_admin=True)
    for str_node in smoke.k_nodes[1:]:
        shutil.copytree(path_seed, cluster.m_map_root[str_node], dirs_exist_ok=True)
    map_stale = _test_root_snapshot(cluster.m_path_root, smoke.k_nodes)

    try:
        cluster.start_all()
        assert cluster.wait_ready(smoke.k_nodes, 120), "三节点未全部 ready"
        str_leader = cluster.wait_leader(smoke.k_nodes, 90)
        assert str_leader is not None, "三节点未选出统一 Leader"
        n_status, by_metrics = cluster.request(
            str_leader, "GET", "/metrics", None, None, b_binary=True)
        assert n_status == 200 and b"sp_failpoints_enabled 1" in by_metrics, \
            "被测二进制未启用 failpoints"

        view_leader = _view(cluster, str_leader, tmp_path / "seed-work")
        Path(view_leader.root).mkdir(parents=True, exist_ok=True)
        headers = multimodal.login(view_leader, k_admin, k_password)
        headers["X-Project-ID"] = smoke.k_project

        # 1) 三节点健康时真实 seed modern QC（含报告与 curves）并完成 review。
        fixture = multimodal.seed_awaiting_review(
            view_leader, headers, v_events=[], b_curves=True)
        str_package = fixture["package_id"]
        _wait_capability_all(cluster, headers)
        n_applied_before_review = int(_wait_metric(
            cluster, str_leader, "sp_raft_applied_index"))
        _accept_empty_review(cluster, str_leader, headers, str_package)

        js_flow_base = multimodal.flow(view_leader, headers, str_package)
        assert js_flow_base["state"] == "APPROVED", js_flow_base
        js_history_base = multimodal.history(view_leader, headers, str_package)
        js_config_base = _get_json(
            cluster, str_leader,
            f"/v1/admin/quality/project-configs/{fixture['config_id']}", headers)
        js_activation_base = _get_json(
            cluster, str_leader, "/v1/admin/quality/activation", headers)
        js_reviews_base = _get_json(
            cluster, str_leader,
            f"/v1/packages/{str_package}/annotation/episodes/0/reviews", headers)
        js_qc_ref = js_flow_base["qc_ref"]
        js_task_base = _get_json(
            cluster, str_leader,
            f"/v1/conversions/{js_flow_base['task_id']}", headers)
        assert js_task_base.get("task_id") == js_flow_base["task_id"], js_task_base
        assert js_task_base.get("state") == "SUCCEEDED", js_task_base
        assert js_task_base.get("result_package_id") == js_qc_ref["package_id"], js_task_base
        assert int(js_task_base.get("result_version") or 0) == \
            int(js_qc_ref["version"]), js_task_base
        js_task_params = js_task_base.get("parameters") or {}
        str_task_config_id = (js_task_base.get("quality_config_id")
                              or js_task_params.get("quality_config_id") or "")
        str_task_config_digest = (js_task_base.get("quality_config_digest")
                                  or js_task_params.get("quality_config_digest") or "")
        assert str_task_config_id == js_flow_base.get("quality_config_id") == \
            fixture["config_id"], js_task_base
        assert str_task_config_digest == js_flow_base.get("quality_config_digest") == \
            fixture["config_digest"], js_task_base
        js_info_base = _get_json(
            cluster, str_leader,
            f"/v1/packages/{js_qc_ref['package_id']}/versions/{js_qc_ref['version']}",
            headers)
        js_report_entry = _entry(js_info_base, "qc/episodes/000000.json")
        js_curves_entry = _entry(js_info_base, fixture["curves_ref"]["path"])
        js_index_entry = _entry(js_info_base, "qc/index.json")
        assert js_report_entry["sha256"] == js_qc_ref["report_sha256"], js_report_entry
        assert js_curves_entry["sha256"] == fixture["curves_ref"]["sha256"]
        assert js_curves_entry["size"] == fixture["curves_ref"]["size"]
        by_report_base = _get_bytes(cluster, str_leader, js_report_entry["blob_id"],
                                    headers)
        by_curves_base = _get_bytes(cluster, str_leader, js_curves_entry["blob_id"],
                                    headers)
        assert hashlib.sha256(by_report_base).hexdigest() == js_qc_ref["report_sha256"]
        assert len(by_report_base) == js_report_entry["size"]
        assert hashlib.sha256(by_curves_base).hexdigest() == \
            fixture["curves_ref"]["sha256"]
        assert len(by_curves_base) == fixture["curves_ref"]["size"]

        # 2) 记录 post-QC 的 applied 水位；停一个非 Leader victim。
        n_qc_watermark = _wait_applied_after(cluster, str_leader,
                                             n_applied_before_review)
        str_victim = next(n for n in smoke.k_nodes if n != str_leader)
        n_victim_applied = int(_wait_metric(
            cluster, str_victim, "sp_raft_applied_index"))
        cluster.stop(str_victim)
        assert not cluster.alive(str_victim)
        assert (cluster.m_path_root / str_victim).is_dir(), "原运行根不得删除"
        cluster.m_map_root[str_victim] = map_stale[str_victim]

        # 3) victim 停机期间推进快照；只认当前 Leader 的导出边界越过 post-QC 与
        # victim 水位（非 Leader 的本地快照不是实际安装边界）。
        v_survivors = [n for n in smoke.k_nodes if n != str_victim]
        str_leader_after = cluster.wait_leader(v_survivors, 60)
        assert str_leader_after is not None, "victim 停机后多数派失去 Leader"
        n_floor = max(n_qc_watermark, n_victim_applied + 1)
        n_boundary = _wait_snapshot_boundary(cluster, v_survivors, n_floor)

        # 4) 只在 victim 启动时注入 failpoint；陈旧根上必须死在安装边界。
        #
        # 陈旧根复制于 start_all 之前，只有离线引导状态、没有持久化成员配置；替换后
        # 该节点名仍在 m_set_seeded 中，会让这次启动既不首次播种也不带 RAFT_SEED_MODE，
        # 三节点空根被拒（exit=1）。先移除该标记，让 `Cluster.start` 仅对这次空根重建
        # 显式 bootstrap；start 会重新标记，第 5 步同根重启不会再次 bootstrap。
        cluster.m_set_seeded.discard(str_victim)
        try:
            cluster.m_map_extra["STORAGE_FAILPOINT"] = str_failpoint
            cluster.start(str_victim)
            n_exit = _wait_exit(cluster.m_map_proc[str_victim], 90.0)
        finally:
            cluster.m_map_extra.pop("STORAGE_FAILPOINT", None)
        assert n_exit == k_exit_failpoint, (
            f"victim 未在安装边界退出：exit={n_exit}；"
            f"log={cluster.m_path_root / (str_victim + '.log')}")
        cluster.stop(str_victim)

        # 注入启动的现场必须来自独立陈旧根且从零 Raft 边界打开；这是“QC 只能经
        # InstallSnapshot 补上”的位置证据，不依赖之后是否再打一次性恢复事件。
        v_injected_events = cluster.log_events(str_victim)
        v_injected_start = [
            js_event for js_event in v_injected_events
            if js_event.get("event") == "server.starting"
            and js_event.get("root") == str(map_stale[str_victim])]
        assert v_injected_start, (
            f"注入启动未记录陈旧根 {map_stale[str_victim]}："
            f"{[e.get('event') for e in v_injected_events[:8]]}")
        v_injected_open = [
            js_event for js_event in v_injected_events
            if js_event.get("event") == "engine.raftlog_open"]
        assert v_injected_open, "注入启动缺少 engine.raftlog_open"
        js_injected_open = v_injected_open[-1]
        assert js_injected_open.get("snapshot_index") == 0, js_injected_open
        assert js_injected_open.get("last_applied") == 0, js_injected_open
        assert js_injected_open.get("commit_index") == 0, js_injected_open

        # 5) 去掉注入，用同一个陈旧根重启；启动必须在对外服务前从快照恢复。
        cluster.start(str_victim)
        assert cluster.wait_ready([str_victim], 120), "重入恢复后 victim 未就绪"
        n_applied_recovered = _wait_catchup(
            cluster, str_victim, v_survivors, n_boundary)

        v_clean_events = cluster.log_events(str_victim)

        def _positions(str_event: str) -> list[int]:
            return [n_idx for n_idx, js_event in enumerate(v_clean_events)
                    if js_event.get("event") == str_event]

        v_open_pos = _positions("engine.raftlog_open")
        v_start_pos = _positions("engine.raft_start")
        v_rpc_pos = _positions("engine.node_rpc_listen")
        v_http_pos = _positions("http.listen")
        assert v_open_pos and v_start_pos, (
            "干净启动缺少 raftlog_open/raft_start："
            f"{[e.get('event') for e in v_clean_events[:12]]}")
        assert v_rpc_pos and v_http_pos, "干净启动未记录 node RPC/HTTP 监听事件"
        js_clean_open = v_clean_events[v_open_pos[0]]
        js_clean_start = v_clean_events[v_start_pos[0]]
        v_clean_start = [
            js_event for js_event in v_clean_events
            if js_event.get("event") == "server.starting"]
        assert v_clean_start and v_clean_start[-1].get("root") == \
            str(map_stale[str_victim]), (
                "干净启动未复用同一陈旧根：",
                v_clean_start[-1] if v_clean_start else None)
        # 受端直接证据：同一陈旧根注入启动从零边界打开并死在安装 failpoint（上面已
        # 断言）；干净启动持久化的快照边界必须覆盖注入前强制推进的 Leader 导出边界与
        # pre-crash floor。不依赖 Leader 侧 ACK：两个 failpoint 都发生在 RPC 返回前，
        # 干净进程据安装标记完成 pending 也不需要再收到一次 InstallSnapshot。
        assert n_boundary >= n_floor, (n_boundary, n_floor)
        assert js_clean_open.get("snapshot_index", -1) >= n_boundary >= n_floor, \
            (js_clean_open, n_boundary, n_floor)
        assert js_clean_open.get("last_applied", -1) >= n_boundary, js_clean_open
        assert js_clean_open.get("commit_index", -1) >= n_boundary, js_clean_open
        assert js_clean_start.get("commit_index", -1) >= n_boundary, js_clean_start
        assert v_open_pos[0] < v_rpc_pos[0], "快照边界恢复必须早于 node RPC 监听"
        assert v_start_pos[0] < v_rpc_pos[0], "raft_start 必须早于 node RPC 监听"
        assert v_start_pos[0] < v_http_pos[0], "raft_start 必须早于 HTTP 监听"

        # 6) victim 本地核对 Raft 元数据；Blob 正文只在存活 Leader 上读。
        view_victim = _view(cluster, str_victim, map_stale[str_victim])
        js_flow_victim = _wait_get_equal(
            cluster, str_victim,
            f"/v1/quality/packages/{str_package}/episodes/0", headers, js_flow_base)
        assert js_flow_victim["qc_ref"] == js_qc_ref
        _wait_get_equal(
            cluster, str_victim,
            f"/v1/quality/packages/{str_package}/episodes/0/history",
            headers, js_history_base)
        _wait_get_equal(
            cluster, str_victim,
            f"/v1/admin/quality/project-configs/{fixture['config_id']}",
            headers, js_config_base)
        _wait_get_equal(
            cluster, str_victim, "/v1/admin/quality/activation",
            headers, js_activation_base)
        _wait_get_equal(
            cluster, str_victim,
            f"/v1/packages/{str_package}/annotation/episodes/0/reviews",
            headers, js_reviews_base)
        _wait_get_equal(
            cluster, str_victim,
            f"/v1/conversions/{js_flow_base['task_id']}", headers, js_task_base)

        js_info_victim = _get_json(
            cluster, str_victim,
            f"/v1/packages/{js_qc_ref['package_id']}/versions/{js_qc_ref['version']}",
            headers)
        assert js_info_victim.get("manifest_digest") == js_info_base.get("manifest_digest")
        assert _entry(js_info_victim, "qc/episodes/000000.json") == js_report_entry
        assert _entry(js_info_victim, fixture["curves_ref"]["path"]) == js_curves_entry
        assert _entry(js_info_victim, "qc/index.json") == js_index_entry

        # 正文不在快照里：从健康 Leader 复核同一版本的实际 bytes。先要求三节点
        # 全部健康并对同一 Leader 达成一致，不沿用停机期间的旧 Leader ID。
        assert cluster.wait_ready(smoke.k_nodes, 60), "恢复后三节点未全部健康"
        str_live = cluster.wait_leader(smoke.k_nodes, 60)
        assert str_live is not None, "恢复后三节点未对同一 Leader 达成一致"
        assert _get_bytes(cluster, str_live, js_report_entry["blob_id"],
                          headers) == by_report_base
        assert _get_bytes(cluster, str_live, js_curves_entry["blob_id"],
                          headers) == by_curves_base
        assert n_applied_recovered >= n_boundary

        # 恢复后的独立写入证据（不属于 InstallSnapshot 恢复内容）：在健康 Leader 上
        # 另建一套 QC 配置/源包/任务/流转/历史/审核/结果清单，并读取实际正文。
        js_post = _seed_post_recovery_qc(
            cluster, str_live, headers, fixture["label_id"])
        assert js_post["source"] != str_package
        assert js_post["config_id"] != fixture["config_id"]
        assert js_post["config"]["config_id"] == js_post["config_id"]
        assert js_post["config"]["config_digest"] == js_post["config_digest"]
        assert js_post["activation"]["config_id"] == js_post["config_id"]
        assert js_post["task"]["state"] == "SUCCEEDED", js_post["task"]
        assert js_post["task"]["result_package_id"] == js_post["qc_package"]
        assert int(js_post["task"]["result_version"]) == js_post["qc_version"]
        assert js_post["flow"]["state"] == "APPROVED", js_post["flow"]
        assert js_post["flow"]["quality_config_id"] == js_post["config_id"]
        assert js_post["flow"]["qc_ref"]["package_id"] == js_post["qc_package"]
        assert (js_post["flow"].get("review") or {}).get("decision") == "ACCEPT"
        assert js_post["history"]["actions"], js_post["history"]
        assert any((js_item or {}).get("decision") == "ACCEPT"
                   for js_item in js_post["reviews"]["items"]), js_post["reviews"]
        assert js_post["info"].get("manifest_digest")
        assert js_post["report_sha256"] == js_post["report_entry"]["sha256"]
        assert len(js_post["report_bytes"]) == js_post["report_entry"]["size"]
        assert hashlib.sha256(js_post["curves_bytes"]).hexdigest() == \
            js_post["curves_ref"]["sha256"]
        assert len(js_post["curves_bytes"]) == js_post["curves_ref"]["size"]
        assert js_post["report_entry"] == _entry(js_post["info"], "qc/episodes/000000.json")
        assert js_post["curves_entry"] == _entry(js_post["info"],
                                                 js_post["curves_ref"]["path"])

        # 追平证据必须绑定真实业务写，不能用任期切换的 no-op 或可能被转发的 GET：
        # 先等三节点健康且对同一 Leader 达成一致，记录该 Leader 的任期与提交水位；
        # 再发一条新的 package 业务写。写后 Leader 与任期不变时，这条提交才是本次
        # 新增的业务条目，victim applied 达到该提交并明确越过安装边界才算追上 WAL。
        assert cluster.wait_ready(smoke.k_nodes, 60), "恢复后三节点未全部健康"
        str_writer = cluster.wait_leader(smoke.k_nodes, 60)
        assert str_writer is not None, "恢复后三节点未对同一 Leader 达成一致"
        # 指标刷新周期为 1s（METRICS_REFRESH_SECONDS=1）：先让指标追上前面已完成的
        # post-recovery QC 提交，再取基线，后面的 commit 前进才可归因于本条业务写。
        time.sleep(1.2)
        n_term_before = cluster.probe_term(str_writer)
        assert isinstance(n_term_before, int), n_term_before
        n_commit_before = int(
            cluster.metric(str_writer, "sp_raft_commit_index") or 0)
        n_victim_applied_before = int(
            cluster.metric(str_victim, "sp_raft_applied_index") or 0)
        n_status, js_written = cluster.request(
            str_writer, "POST", "/v1/packages", {},
            {**headers, "Idempotency-Key": f"t23-wal-catchup-{uuid.uuid4().hex}"},
            timeout=30)
        assert n_status in (200, 201), (n_status, js_written)
        assert js_written.get("package_id"), js_written
        assert cluster.wait_leader(smoke.k_nodes, 30) == str_writer, \
            "业务写后 Leader 变化，不能把后续 applied 归因于这条写"
        assert cluster.probe_term(str_writer) == n_term_before, \
            "业务写后任期变化，不能排除 no-op 混入本次 applied 前进"
        n_leader_commit = 0
        tp_wal = time.monotonic() + 30.0
        while time.monotonic() < tp_wal:
            n_leader_commit = int(
                cluster.metric(str_writer, "sp_raft_commit_index") or 0)
            if n_leader_commit > n_commit_before:
                break
            time.sleep(0.2)
        assert n_leader_commit > n_commit_before, (
            f"业务写未推进 Leader commit：{n_commit_before} -> {n_leader_commit}")
        assert n_leader_commit > n_boundary, (
            f"业务写后 Leader commit 未越过安装边界 {n_boundary}："
            f"{n_leader_commit}")
        n_applied_after_post = _wait_applied_at_least(
            cluster, str_victim, n_leader_commit, 60.0)
        assert n_applied_after_post > n_victim_applied_before, (
            f"victim applied 未因这条业务写前进：{n_victim_applied_before} -> "
            f"{n_applied_after_post}")
        assert n_applied_after_post > n_boundary, (
            f"victim applied 未明确越过安装边界 {n_boundary}："
            f"{n_applied_after_post}")
        assert n_applied_recovered <= n_applied_after_post, (
            n_applied_recovered, n_applied_after_post)
        _ = view_victim
    finally:
        cluster.stop_all()
