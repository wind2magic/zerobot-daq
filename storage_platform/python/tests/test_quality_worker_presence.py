"""T23 follow-up：QC Worker presence advisory 的真实三节点 HTTP 回归。

只观察、不改变 claim 行为：三个独立本机节点通过公开 HTTP 轮询 claim（无任务=204），
再读 GET /v1/quality/capability 的 worker_presence 字段，核对：
- idle 204 也计入 observed；同一 (project, worker_id) 去重并采用最近一次声明；
- 缺声明/不兼容声明计入 observed 但不计入 compatible；
- follower 的 worker_presence counts 为 null，且 follower 本地 claim 不进入 Leader 观测；
- project 作用域；failover 后新 Leader 从空 registry 开始；
- 条目上限/超大声明导致计数不完整时 counts 为 null；
- 既有 worker_readiness 仍固定 unknown。

测试只使用临时 loopback 根、动态端口和本地子进程，不触碰真实录制、外部网络或生产。
"""

from __future__ import annotations

import os
import shutil
import subprocess
import time
import types
import uuid
from pathlib import Path

import pytest

import cluster_membership_smoke as smoke
import qc_multimodal_flow as multimodal
import sp_server

if os.environ.get("SP_QC_WORKER_PRESENCE_TEST", "").strip().lower() not in {
        "1", "true", "yes", "on"}:
    pytest.skip("未设置 SP_QC_WORKER_PRESENCE_TEST=1：三节点 Worker presence 回归需显式 opt-in",
                allow_module_level=True)
if os.environ.get("STORAGE_FAILPOINT", ""):
    raise RuntimeError("Worker presence 回归禁止 STORAGE_FAILPOINT")
try:
    k_bin = sp_server.server_bin()
except FileNotFoundError as exc:
    raise RuntimeError(f"SP_QC_WORKER_PRESENCE_TEST=1 但服务端二进制缺失：{exc}") from exc

k_password = "t23-presence-pw-01"
k_admin = "t23-presence-admin"
k_project_b = "b" * 32
k_readiness = {"known": False, "reason": "worker_registry_unavailable",
               "compatible_workers": None}
k_presence_keys = {"scope", "source", "self_reported", "authoritative",
                   "window_seconds", "observed_workers", "compatible_workers"}


def _view(cluster, str_node: str, path_root: Path):
    return types.SimpleNamespace(endpoint=cluster.http_url(str_node, ""),
                                 root=Path(path_root), project=smoke.k_project)


def _capability(cluster, str_node: str, headers: dict,
                str_project: str | None = None) -> dict:
    map_headers = dict(headers)
    if str_project is not None:
        map_headers["X-Project-ID"] = str_project
    n_status, js_body = cluster.request(
        str_node, "GET", "/v1/quality/capability", None, map_headers, timeout=30)
    assert n_status == 200, (str_node, n_status, js_body)
    assert js_body.get("worker_readiness") == k_readiness, js_body
    js_presence = js_body.get("worker_presence")
    assert isinstance(js_presence, dict), js_body
    assert set(js_presence) == k_presence_keys, js_presence
    assert js_presence.get("scope") == "leader_local", js_presence
    assert js_presence.get("source") == "claim_poll", js_presence
    assert js_presence.get("self_reported") is True, js_presence
    assert js_presence.get("authoritative") is False, js_presence
    assert js_presence.get("window_seconds") == 300, js_presence
    return js_presence


def _capability_wait(cluster, str_node: str, headers: dict,
                     str_project: str | None = None,
                     n_timeout: float = 30.0) -> dict:
    tp_end = time.monotonic() + n_timeout
    js_last: dict = {}
    while time.monotonic() < tp_end:
        try:
            js_last = _capability(cluster, str_node, headers, str_project)
            return js_last
        except AssertionError:
            time.sleep(0.2)
    raise AssertionError(f"{str_node} capability 未稳定：{js_last}")


def _select_project(cluster, str_node: str, headers: dict, str_project: str) -> None:
    """把现有 program 会话切到指定项目；X-Project-ID 与 session 选择同时更新。"""
    map_headers = {k: v for k, v in headers.items() if k.lower() != "x-project-id"}
    n_status, js_body = cluster.request(
        str_node, "POST", "/v1/auth/project", {"project_id": str_project},
        map_headers, timeout=30)
    assert n_status == 200, (str_node, str_project, n_status, js_body)
    headers["X-Project-ID"] = str_project


def _claim(cluster, str_node: str, headers: dict, str_worker: str,
           js_capabilities: dict | None = None,
           str_project: str | None = None) -> int:
    map_headers = dict(headers)
    if str_project is not None:
        map_headers["X-Project-ID"] = str_project
    js_body: dict = {"worker_id": str_worker}
    if js_capabilities is not None:
        js_body["capabilities"] = js_capabilities
    n_status, _js = cluster.request(
        str_node, "POST", "/v1/conversions/claim", js_body, map_headers, timeout=30)
    return n_status


def _set_activation(cluster, str_node: str, headers: dict, str_project: str,
                    js_record: dict, b_enabled: bool) -> dict:
    map_headers = {**headers, "X-Project-ID": str_project,
                   "Idempotency-Key": f"presence-activation-{uuid.uuid4().hex}"}
    n_status, js_current = cluster.request(
        str_node, "GET", "/v1/admin/quality/activation", None, map_headers, timeout=30)
    assert n_status == 200, js_current
    n_status, js_activation = cluster.request(
        str_node, "POST", "/v1/admin/quality/activation",
        {"expected_revision": js_current.get("revision", 0), "enabled": b_enabled,
         "config_id": js_record["config_id"], "config_digest": js_record["config_digest"]},
        map_headers, timeout=30)
    assert n_status == 200, js_activation
    return js_activation


def _matching_capabilities(js_config: dict) -> dict:
    return {
        "converters": [{"name": "lerobot-event-qc", "version": "0.4.0"}],
        "modes": [js_config["mode"]],
        "report_schema_versions": [js_config["report_schema_version"]],
        "qc_rule_versions": [js_config["rules_version"]],
        "extractor_versions": [js_config["extractor_version"]],
        "config_contract_versions": [js_config.get("config_contract_version", "0")],
    }


def test_quality_worker_presence_http(tmp_path):
    cluster = smoke.Cluster(
        tmp_path / "cluster", k_bin,
        map_extra_env={"METRICS_REFRESH_SECONDS": "1"})
    try:
        # 同一离线引导现场 + admin；复制到另外两个节点以允许任一节点登录。
        cluster.bootstrap_all()
        path_seed = cluster.m_map_root[smoke.k_nodes[0]]
        # 项目 B 也必须离线播种到同一引导现场；在线 admin 只能访问已存在的项目记录。
        subprocess.run(
            [str(k_bin), "bootstrap-project", "t23-presence-project-b",
             "--id", k_project_b],
            env=dict(os.environ, STORAGE_ROOT=str(path_seed)),
            check=True, capture_output=True, text=True)
        sp_server.bootstrap_user(
            k_admin, k_password,
            [(smoke.k_project, True), (k_project_b, True)],
            path_seed, b_admin=True)
        for str_node in smoke.k_nodes[1:]:
            shutil.copytree(path_seed, cluster.m_map_root[str_node], dirs_exist_ok=True)
        cluster.start_all()
        assert cluster.wait_ready(smoke.k_nodes, 120), "三节点未全部 ready"
        str_leader = cluster.wait_leader(smoke.k_nodes, 90)
        assert str_leader is not None, "三节点未选出统一 Leader"
        pids = {n: p.pid for n, p in cluster.m_map_proc.items()}
        assert len(set(pids.values())) == 3, pids

        view = _view(cluster, str_leader, tmp_path / "seed-work")
        Path(view.root).mkdir(parents=True, exist_ok=True)
        headers = multimodal.login(view, k_admin, k_password)
        headers["X-Project-ID"] = smoke.k_project

        # 有效活动配置：compatible 才有可比较的要求集合。
        js_config = multimodal.project_config()
        js_record = multimodal.create_project_config(view, headers, js_config)
        multimodal.activate(view, headers, js_record)
        js_caps = _matching_capabilities(js_config)

        js_presence = _capability_wait(cluster, str_leader, headers)
        assert js_presence["observed_workers"] == 0, js_presence
        assert js_presence["compatible_workers"] == 0, js_presence

        # idle 204 claim 也计入 observed。
        assert _claim(cluster, str_leader, headers, "presence-idle") == 204
        js_presence = _capability(cluster, str_leader, headers)
        assert js_presence["observed_workers"] == 1, js_presence
        assert js_presence["compatible_workers"] == 0, js_presence

        # 同一 worker 去重；最近一次声明生效（匹配→legacy→匹配）。
        assert _claim(cluster, str_leader, headers, "presence-idle", js_caps) == 204
        js_presence = _capability(cluster, str_leader, headers)
        assert js_presence["observed_workers"] == 1, js_presence
        assert js_presence["compatible_workers"] == 1, js_presence
        assert _claim(cluster, str_leader, headers, "presence-idle") == 204
        js_presence = _capability(cluster, str_leader, headers)
        assert js_presence["observed_workers"] == 1, js_presence
        assert js_presence["compatible_workers"] == 0, js_presence
        assert _claim(cluster, str_leader, headers, "presence-idle", js_caps) == 204
        js_presence = _capability(cluster, str_leader, headers)
        assert js_presence["compatible_workers"] == 1, js_presence

        # 已观测到 Worker，但配置暂停后不声称这些 Worker 当前兼容可用。
        js_paused = _set_activation(cluster, str_leader, headers, smoke.k_project,
                                    js_record, False)
        assert js_paused["enabled"] is False, js_paused
        js_presence = _capability(cluster, str_leader, headers)
        assert js_presence["observed_workers"] == 1, js_presence
        assert js_presence["compatible_workers"] is None, js_presence
        js_active = _set_activation(cluster, str_leader, headers, smoke.k_project,
                                    js_record, True)
        assert js_active["enabled"] is True, js_active
        js_presence = _capability(cluster, str_leader, headers)
        assert js_presence["observed_workers"] == 1 and \
            js_presence["compatible_workers"] == 1, js_presence

        # 缺声明与不兼容声明：observed 增加，compatible 不增加。
        assert _claim(cluster, str_leader, headers, "presence-missing") == 204
        js_wrong = dict(js_caps)
        js_wrong["modes"] = ["ANNOTATED_MULTIMODAL_V1"]
        assert _claim(cluster, str_leader, headers, "presence-wrong", js_wrong) == 204
        js_presence = _capability(cluster, str_leader, headers)
        assert js_presence["observed_workers"] == 3, js_presence
        assert js_presence["compatible_workers"] == 1, js_presence

        # Follower：advisory 为 null；直连 follower 的 claim 不进入 Leader 观测。
        str_follower = next(n for n in smoke.k_nodes if n != str_leader)
        js_follower = _capability(cluster, str_follower, headers)
        assert js_follower["observed_workers"] is None, js_follower
        assert js_follower["compatible_workers"] is None, js_follower
        assert _claim(cluster, str_follower, headers, "presence-follower") == 204
        js_follower = _capability(cluster, str_follower, headers)
        assert js_follower["observed_workers"] is None, js_follower
        js_presence = _capability(cluster, str_leader, headers)
        assert js_presence["observed_workers"] == 3, js_presence

        # 项目作用域：项目 B 的观测不混入项目 A；会话必须显式切到 B，再切回 A。
        _select_project(cluster, str_leader, headers, k_project_b)
        assert _claim(cluster, str_leader, headers,
                      "presence-project-b") == 204
        js_b = _capability(cluster, str_leader, headers)
        assert js_b["observed_workers"] == 1, js_b
        assert js_b["compatible_workers"] is None, js_b
        _select_project(cluster, str_leader, headers, smoke.k_project)
        js_presence = _capability(cluster, str_leader, headers)
        assert js_presence["observed_workers"] == 3, js_presence

        # 超大声明：无法可靠判定兼容性，observed/compatible 都必须为 null。
        js_oversize = {"qc_rule_versions": ["x" * 128 for _ in range(128)]}
        assert _claim(cluster, str_leader, headers, "presence-oversize",
                      js_oversize) == 204
        js_presence = _capability(cluster, str_leader, headers)
        assert js_presence["observed_workers"] is None, js_presence
        assert js_presence["compatible_workers"] is None, js_presence

        # Failover：新 Leader 的 registry 从空开始，不继承旧 Leader 观测。
        cluster.stop(str_leader)
        v_survivors = [n for n in smoke.k_nodes if n != str_leader]
        assert cluster.wait_ready(v_survivors, 120), "failover 后存活节点未 ready"
        str_new_leader = cluster.wait_leader(v_survivors, 90)
        assert str_new_leader is not None, "failover 后未选出 Leader"
        view_new = _view(cluster, str_new_leader, tmp_path / "new-leader-work")
        Path(view_new.root).mkdir(parents=True, exist_ok=True)
        headers_new = multimodal.login(view_new, k_admin, k_password)
        headers_new["X-Project-ID"] = smoke.k_project
        tp_end = time.monotonic() + 30.0
        js_presence: dict = {}
        while time.monotonic() < tp_end:
            js_presence = _capability(cluster, str_new_leader, headers_new)
            if js_presence.get("observed_workers") == 0 and \
                    js_presence.get("compatible_workers") == 0:
                break
            time.sleep(0.2)
        assert js_presence.get("observed_workers") == 0, js_presence
        assert js_presence.get("compatible_workers") == 0, js_presence
        assert _claim(cluster, str_new_leader, headers_new,
                      "presence-after-failover", js_caps) == 204
        js_presence = _capability(cluster, str_new_leader, headers_new)
        assert js_presence["observed_workers"] == 1, js_presence
        assert js_presence["compatible_workers"] == 1, js_presence

        # 条目上限：超过 256 个活跃观测后，计数保持 null 而不是残缺数。
        for n_index in range(300):
            assert _claim(cluster, str_new_leader, headers_new,
                          f"presence-fill-{n_index}") == 204
        js_presence = _capability(cluster, str_new_leader, headers_new)
        assert js_presence["observed_workers"] is None, js_presence
        assert js_presence["compatible_workers"] is None, js_presence
    finally:
        cluster.stop_all()
