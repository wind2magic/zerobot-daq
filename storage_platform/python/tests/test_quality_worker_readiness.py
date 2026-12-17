"""P4：QC Worker 就绪登记/心跳的真实三节点 HTTP 验收（要求已接线的新二进制）。

契约来源：`docs/ai-annotation-qc-p1-p2-implementation-status.md` 的 P4 提案
（管理员登记、`POST /v1/quality/worker-heartbeat`、Leader-only 读取与未知原因）。

边界与取证口径：

- 只使用本机 loopback、临时根目录、动态端口和本仓库服务端二进制；不访问外部
  训练/机器人、不写生产、不切换默认、不把本计数用于调度或激活判定。
- 只接受真实、项目绑定的非管理员 program Bearer；管理员只用于登记 GET/PUT 与配置
  激活。Cookie、旧项目 Token、伪造 Bearer 必须被拒绝。
- **opt-in 即要求路由已接线**：本测试在 `SP_QC_WORKER_READINESS_TEST=1` 下先断言
  `GET/PUT /v1/admin/projects/{id}/qc-worker-readiness` 与
  `POST /v1/quality/worker-heartbeat` 都存在；缺任一路由直接失败，不再用 skip 掩盖。
- 旧二进制/未接线基线**不属于本 opt-in pytest**：它必须使用显式指定的历史二进制
  在独立 lane 执行，不能拿当前 opt-in 二进制冒充。本文件不提供旧基线跳过分支。
- 30s/90s/凭据到期等精确边界由现有 C++ 单测用合成时钟覆盖；这里只验证无法在单测
  里复现的集成边界（真实 429、换主、Follower、presence 独立），不为了凑边界做长睡眠。
- 当前 response 细节未冻结的地方只断言文档不变量（字段存在、known/计数的取值范围、
  稳定原因码、代次前进），并尽量把未冻结项留到后续接线时再收紧。
- 心跳成功固定为 `204` 且无正文；顺序按文档验证为解析/白名单 → 无 touch 认证 →
  Leader 判定 → 登记/限流，拒绝路径不追加。
- `sp_raft_propose_appended_entries_total` 用“同名无标签或带标签样本求和”观测；
  第一次被接受的心跳必须使该计数增长，30s 内重复必须使其不增长，二者都是硬断言。

运行（显式 opt-in；二进制的节点 RPC 必须可用）：

    LD_LIBRARY_PATH=/home/user/opt/sp-grpc/lib \
    SP_QC_WORKER_READINESS_TEST=1 \
    SP_TEST_SERVER_BIN=$PWD/tmp/opencode/p0-p4-build/storage-server \
    /tmp/opencode/p0-p4-venv/bin/python -m pytest \
      python/tests/test_quality_worker_readiness.py -q
"""

from __future__ import annotations

import http.client
import json
import os
import shutil
import subprocess
import threading
import time
import types
import uuid
import warnings
from pathlib import Path
from urllib.parse import urlsplit

import pytest
import requests

import cluster_membership_smoke as smoke
import qc_multimodal_flow as multimodal
import sp_server

if os.environ.get("SP_QC_WORKER_READINESS_TEST", "").strip().lower() not in {
        "1", "true", "yes", "on"}:
    pytest.skip("未设置 SP_QC_WORKER_READINESS_TEST=1：P4 就绪登记/心跳回归需显式 opt-in",
                allow_module_level=True)
if os.environ.get("STORAGE_FAILPOINT", ""):
    raise RuntimeError("P4 就绪回归禁止 STORAGE_FAILPOINT")

try:
    k_bin = sp_server.server_bin()
except FileNotFoundError as exc:
    # opt-in 已开启：缺二进制是硬失败，不能静默假装跑过。
    raise RuntimeError(f"SP_QC_WORKER_READINESS_TEST=1 但服务端二进制缺失：{exc}") from exc

# 离线引导命令（bootstrap-user 等）自行从父进程环境取库路径；只在现场准备期间
# 临时补齐 gRPC 运行时，不把该环境变量泄漏给同进程的其它用例。

k_password = "t-p4-readiness-pw-01"
k_admin = "t-p4-readiness-admin"
k_worker_a = "t-p4-readiness-worker-a"
k_worker_b = "t-p4-readiness-worker-b"
k_worker_other = "t-p4-readiness-worker-other"
k_worker_disabled = "t-p4-readiness-worker-disabled"
# 仅用于“缺员时 CV>=5 全员门控”探针的合成账户：登记但从不成功心跳。
k_worker_outage = "t-p4-readiness-worker-outage"
k_project_a = smoke.k_project
k_project_b = "b" * 32

k_presence_keys = {"scope", "source", "self_reported", "authoritative",
                   "window_seconds", "observed_workers", "compatible_workers"}
k_reason_disabled = "worker_readiness_disabled"
k_reason_leader_unresolved = "worker_readiness_leader_unresolved"
k_reason_term_transition = "worker_readiness_term_transition"
k_heartbeat_path = "/v1/quality/worker-heartbeat"
# 鉴权阶段 ensureFreshRead() 的失败关闭拒绝；只让 section 18 的幂等项目授权 PUT
# 按“503 + service_unavailable + 此 message”精确三元组做有界重试。
k_admin_fresh_read_message = "元数据未跟上 Leader，请重试"


# ---------------------------------------------------------------------------
# 现场与读取小工具
# ---------------------------------------------------------------------------


def _require_node_rpc() -> None:
    """三节点换主验收依赖节点 RPC；opt-in 下缺 RPC 是硬失败而不是超时。"""
    map_env = dict(os.environ)
    str_lib = smoke._library_path()
    if str_lib:
        map_env["LD_LIBRARY_PATH"] = str_lib
    try:
        res = subprocess.run(["ldd", str(k_bin)], capture_output=True, text=True,
                             env=map_env, timeout=30)
    except (OSError, subprocess.SubprocessError):
        return
    if res.returncode == 0 and "libgrpc" not in res.stdout:
        raise RuntimeError(f"{k_bin} 未链接 libgrpc，不能运行三节点 P4 验收")


def _view(cluster, str_node: str, path_root: Path,
          str_project: str = k_project_a):
    return types.SimpleNamespace(endpoint=cluster.http_url(str_node, ""),
                                 root=Path(path_root), project=str_project)


def _login_program_unbound(cluster, str_node: str, str_username: str,
                           str_password: str = k_password) -> dict:
    """program 会话但不选择项目：用于验证平台管理员登记不依赖当前项目。"""
    res = requests.post(cluster.http_url(str_node, "/v1/auth/login"), timeout=30,
                        json={"username": str_username, "password": str_password,
                              "client": "program"})
    assert res.status_code == 200, (str_node, res.status_code, res.text[:800])
    js = res.json()
    assert js.get("session_token"), js
    return {"Authorization": "Bearer " + js["session_token"]}


def _browser_login(cluster, str_node: str, str_username: str,
                   str_password: str = k_password) -> tuple[str, str]:
    """浏览器登录并返回手工 Cookie 头与 CSRF；只用于证明 Cookie 身份被拒绝。"""
    res = requests.post(cluster.http_url(str_node, "/v1/auth/login"), timeout=30,
                        json={"username": str_username, "password": str_password,
                              "client": "browser"})
    assert res.status_code == 200, (str_node, res.status_code, res.text[:800])
    js = res.json()
    map_cookies = res.cookies.get_dict()
    assert map_cookies, (str_node, res.headers.get("Set-Cookie"), js)
    return ("; ".join(f"{str_key}={str_value}"
                      for str_key, str_value in map_cookies.items()),
            js.get("csrf_token", ""))


def _capability_raw(cluster, str_node: str, headers: dict,
                    str_project: str = k_project_a) -> dict:
    map_headers = dict(headers)
    map_headers["X-Project-ID"] = str_project
    n_status, js_body = cluster.request(
        str_node, "GET", "/v1/quality/capability", None, map_headers, timeout=30)
    assert n_status == 200, (str_node, n_status, js_body)
    return js_body


def _readiness_of(js_body: dict) -> dict:
    """按文档不变量校验 worker_readiness；不强制未知原因的完整集合。"""
    js = js_body.get("worker_readiness")
    assert isinstance(js, dict), js_body
    assert isinstance(js.get("known"), bool), js
    assert "compatible_workers" in js, js
    compatible = js.get("compatible_workers")
    if js["known"]:
        assert isinstance(compatible, int) and not isinstance(compatible, bool), js
        assert 0 <= compatible <= 16, js
    else:
        assert compatible is None, js
        reason = js.get("reason")
        assert isinstance(reason, str) and reason, js
    return js


def _presence_of(js_body: dict) -> dict:
    js = js_body.get("worker_presence")
    assert isinstance(js, dict), js_body
    assert set(js) == k_presence_keys, js
    assert js.get("scope") == "leader_local", js
    assert js.get("source") == "claim_poll", js
    assert js.get("self_reported") is True, js
    assert js.get("authoritative") is False, js
    assert js.get("window_seconds") == 300, js
    return js


def _wait_readiness(cluster, str_node: str, headers: dict,
                    fn_predicate, str_project: str = k_project_a,
                    n_timeout: float = 30.0) -> dict:
    """轮询 leader 读；选举/读屏障期间的非常态只重试，绝不把 503 当 known。"""
    tp_end = time.monotonic() + n_timeout
    js_last: dict = {}
    n_last_status = 0
    map_headers = {**headers, "X-Project-ID": str_project}
    while time.monotonic() < tp_end:
        n_status, js_body = cluster.request(
            str_node, "GET", "/v1/quality/capability", None, map_headers, timeout=30)
        n_last_status = n_status
        if n_status == 200:
            try:
                js_last = _readiness_of(js_body)
            except AssertionError:
                js_last = {}
            else:
                if fn_predicate(js_last):
                    return js_last
        time.sleep(0.2)
    raise AssertionError(
        f"{str_node} readiness 未达到期望（最后 HTTP {n_last_status}）：{js_last}")


def _claim(cluster, str_node: str, headers: dict, str_worker: str,
           js_capabilities: dict | None = None,
           str_project: str = k_project_a) -> int:
    map_headers = {**headers, "X-Project-ID": str_project}
    js_body: dict = {"worker_id": str_worker}
    if js_capabilities is not None:
        js_body["capabilities"] = js_capabilities
    n_status, _js = cluster.request(
        str_node, "POST", "/v1/conversions/claim", js_body, map_headers, timeout=30)
    return n_status


def _heartbeat_headers(headers: dict) -> dict:
    """Heartbeat accepts exactly one Bearer and no project/user override headers."""
    return {str_key: str_value for str_key, str_value in headers.items()
            if str_key.lower() not in {"x-project-id", "x-user-id"}}


def _raw_heartbeat(cluster, str_node: str, v_headers: list[tuple[str, str]],
                   by_body: bytes) -> tuple[int, dict, bytes]:
    """Raw loopback request for duplicate/empty-header assertions."""
    url = urlsplit(cluster.http_url(str_node, ""))
    conn = http.client.HTTPConnection(url.hostname, url.port, timeout=30)
    try:
        conn.putrequest("POST", k_heartbeat_path, skip_accept_encoding=True)
        for str_name, str_value in v_headers:
            conn.putheader(str_name, str_value)
        conn.putheader("Content-Length", str(len(by_body)))
        conn.endheaders(by_body)
        res = conn.getresponse()
        by_data = res.read()
        map_headers = {str(k).lower(): str(v) for k, v in res.getheaders()}
        return res.status, map_headers, by_data
    finally:
        conn.close()


def _matching_capabilities(js_config: dict) -> dict:
    return {
        "converters": [{"name": "lerobot-event-qc", "version": "0.4.0"}],
        "modes": [js_config["mode"]],
        "report_schema_versions": [js_config["report_schema_version"]],
        "qc_rule_versions": [js_config["rules_version"]],
        "extractor_versions": [js_config["extractor_version"]],
        "config_contract_versions": [js_config.get("config_contract_version", "0")],
    }


# ---------------------------------------------------------------------------
# 管理员登记（GET/PUT）
# ---------------------------------------------------------------------------


def _enroll_path(str_project: str) -> str:
    return f"/v1/admin/projects/{str_project}/qc-worker-readiness"


def _enroll_get_raw(cluster, str_node: str, headers: dict,
                    str_project: str = k_project_a):
    return cluster.request(str_node, "GET", _enroll_path(str_project), None,
                           dict(headers), timeout=30)


def _enroll_put(cluster, str_node: str, headers: dict, n_expected: int,
                b_enabled: bool, v_accounts: list[str], str_project: str = k_project_a,
                str_idem: str | None = None, js_body_extra: dict | None = None):
    map_headers = {**headers, "Idempotency-Key": str_idem or uuid.uuid4().hex}
    js_body = {"expected_generation": n_expected, "enabled": b_enabled,
               "account_ids": list(v_accounts)}
    if js_body_extra:
        js_body.update(js_body_extra)
    return cluster.request(str_node, "PUT", _enroll_path(str_project), js_body,
                           map_headers, timeout=30)


def _probe_enrollment_route(cluster, str_node: str, headers: dict) -> bool:
    """无副作用探针：类型全错的 PUT 正文。

    - 路由不存在：404/405。
    - 路由存在：请求体非法，必须 4xx；具体错误码未冻结，不做过度断言。
    管理员会话本身不合法时直接报错，避免把权限问题误判成“没接线”。
    """
    map_headers = {**headers, "Idempotency-Key": uuid.uuid4().hex}
    js_probe = {"expected_generation": "not-a-number", "enabled": "not-a-bool",
                "account_ids": "not-a-list"}
    n_status, js_body = cluster.request(
        str_node, "PUT", _enroll_path(k_project_a), js_probe, map_headers,
        timeout=30)
    if n_status in (404, 405):
        return False
    if n_status in (401, 403):
        raise AssertionError(f"管理员登记探针被拒：HTTP {n_status} {js_body}")
    # 已知路由上的非法正文必须被拒绝；具体 4xx 码未冻结。
    assert 400 <= n_status < 500, (n_status, js_body)
    return True


def _probe_heartbeat_route(cluster, str_node: str, headers: dict) -> bool:
    """无副作用探针：用真实 program Bearer 打一个类型非法的正文。

    文档顺序是先解析/尺寸/字段白名单，再认证/准入；因此已接线时这里应得到 400，
    而不是 404/405。路由不存在时返回 False，由调用方硬断言失败，绝不 skip。
    """
    n_status, js_body = cluster.request(
        str_node, "POST", k_heartbeat_path, {"capabilities": []},
        _heartbeat_headers(headers), timeout=30)
    if n_status in (404, 405):
        return False
    assert n_status == 400, (n_status, js_body)
    return True


def _read_enrollment(cluster, str_node: str, headers: dict):
    return _enroll_get_raw(cluster, str_node, headers)


def _assert_enrollment(cluster, str_node: str, headers: dict, *,
                       b_enabled: bool, v_accounts: list[str],
                       n_generation: int | None = None,
                       v_forbidden_secrets: tuple[str, ...] = ()) -> dict:
    n_status, js_body = _read_enrollment(cluster, str_node, headers)
    assert n_status == 200, (n_status, js_body)
    assert js_body.get("project_id") == k_project_a, js_body
    assert js_body.get("enabled") is b_enabled, js_body
    v_got = js_body.get("account_ids")
    assert isinstance(v_got, list), js_body
    assert set(v_got) == set(v_accounts), js_body
    assert len(v_got) == len(set(v_got)), js_body
    assert isinstance(js_body.get("generation"), int), js_body
    assert not isinstance(js_body.get("generation"), bool), js_body
    if n_generation is not None:
        assert js_body["generation"] == n_generation, js_body
    # 文档明确 GET 不返回 Bearer、会话摘要或心跳正文。
    str_text = json.dumps(js_body, ensure_ascii=False)
    for str_secret in v_forbidden_secrets:
        assert str_secret not in str_text, js_body
    for str_key in ("bearer", "session_digest", "capabilities", "heartbeat",
                    "heartbeats"):
        assert str_key not in js_body, js_body
    return js_body


# ---------------------------------------------------------------------------
# 模块级三节点现场
# ---------------------------------------------------------------------------


@pytest.fixture(scope="module")
def p4_cluster(tmp_path_factory):
    _require_node_rpc()
    path_base = tmp_path_factory.mktemp("p4-readiness")
    cluster = smoke.Cluster(path_base / "cluster", k_bin,
                            map_extra_env={
                                "METRICS_REFRESH_SECONDS": "1",
                                # 第 18 步要在同一 60s 登录窗口内预热 16 个绑定；
                                # 默认 10/min/维度会挡住同一回环 IP 的第 11 次登录。
                                # 这是测试现场配置，不是新路由/钩子/故障注入。
                                "WEB_LOGIN_RATE_LIMIT": "64/min"})
    try:
        cluster.bootstrap_all()
        path_seed = cluster.m_map_root[smoke.k_nodes[0]]
        subprocess.run(
            [str(k_bin), "bootstrap-project", "p4-readiness-project-b",
             "--id", k_project_b],
            env=smoke._child_env({"STORAGE_ROOT": str(path_seed)}),
            check=True, capture_output=True, text=True)
        str_old_ld = os.environ.get("LD_LIBRARY_PATH")
        str_lib = smoke._library_path()
        b_changed_ld = bool(str_lib)
        if b_changed_ld:
            os.environ["LD_LIBRARY_PATH"] = str_lib
        try:
            map_user_id = {
                "admin": sp_server.bootstrap_user(
                    k_admin, k_password, [(k_project_a, True), (k_project_b, True)],
                    path_seed, b_admin=True),
                "worker_a": sp_server.bootstrap_user(
                    k_worker_a, k_password, [(k_project_a, True)], path_seed),
                "worker_b": sp_server.bootstrap_user(
                    k_worker_b, k_password, [(k_project_a, True)], path_seed),
                "other": sp_server.bootstrap_user(
                    k_worker_other, k_password, [(k_project_b, True)], path_seed),
                "disabled": sp_server.bootstrap_user(
                    k_worker_disabled, k_password, [(k_project_a, True)], path_seed),
                "outage": sp_server.bootstrap_user(
                    k_worker_outage, k_password, [(k_project_a, True)], path_seed),
            }
        finally:
            if b_changed_ld:
                if str_old_ld is None:
                    os.environ.pop("LD_LIBRARY_PATH", None)
                else:
                    os.environ["LD_LIBRARY_PATH"] = str_old_ld
        for str_node in smoke.k_nodes[1:]:
            shutil.copytree(path_seed, cluster.m_map_root[str_node],
                            dirs_exist_ok=True)
        cluster.start_all()
        assert cluster.wait_ready(smoke.k_nodes, 120), "三节点未全部 ready"
        str_leader = cluster.wait_leader(smoke.k_nodes, 90)
        assert str_leader is not None, "三节点未选出统一 Leader"
        pids = {n: p.pid for n, p in cluster.m_map_proc.items()}
        assert len(set(pids.values())) == 3, pids
        yield types.SimpleNamespace(cluster=cluster, leader=str_leader,
                                    user_ids=map_user_id, path_base=path_base)
    finally:
        cluster.stop_all()


# ---------------------------------------------------------------------------
# 完整验收：opt-in 下要求新二进制已接线；缺路由直接失败
# ---------------------------------------------------------------------------


def test_p4_readiness_http(p4_cluster, tmp_path):
    """真实三节点：登记代次/空集、心跳、身份/正文、presence 独立、换主恢复。"""
    cluster = p4_cluster.cluster
    map_user_id = p4_cluster.user_ids
    str_leader = p4_cluster.leader

    view = _view(cluster, str_leader, tmp_path / "p4-work")
    Path(view.root).mkdir(parents=True, exist_ok=True)
    headers_admin = multimodal.login(view, k_admin, k_password)
    headers_admin["X-Project-ID"] = k_project_a
    headers_admin_unbound = _login_program_unbound(cluster, str_leader, k_admin)

    assert _probe_enrollment_route(cluster, str_leader, headers_admin), (
        "SP_QC_WORKER_READINESS_TEST=1 要求管理员登记路由已接线；"
        "旧二进制/未接线路由必须在独立历史二进制 lane 验证，不能在此 skip")

    # 平台管理员：登记入口不要求“当前项目”。下面的首个 PUT 用 unbound 会话完成，
    # 同时把“键不存在 = expected_generation 0、新代次由服务端固定”变成可观测事实。
    # 这里不先 GET：未登记时 GET 可能合法返回 404，不能据此误判为“没接线”。
    n_generation = 0

    # 有效活动配置：兼容能力要求来自真实激活记录，不是测试自算。
    js_config = multimodal.project_config()
    js_record = multimodal.create_project_config(view, headers_admin, js_config)
    multimodal.activate(view, headers_admin, js_record)
    js_caps = _matching_capabilities(js_config)

    view_worker_a = _view(cluster, str_leader, tmp_path / "p4-worker-a")
    Path(view_worker_a.root).mkdir(parents=True, exist_ok=True)
    headers_worker_a = multimodal.login(view_worker_a, k_worker_a, k_password)
    headers_worker_a["X-Project-ID"] = k_project_a
    view_worker_b = _view(cluster, str_leader, tmp_path / "p4-worker-b")
    Path(view_worker_b.root).mkdir(parents=True, exist_ok=True)
    headers_worker_b = multimodal.login(view_worker_b, k_worker_b, k_password)
    headers_worker_b["X-Project-ID"] = k_project_a

    # 两个路由都必须真实存在：心跳探针用真实 program Bearer + 非法正文，
    # 已接线时应先命中字段白名单返回 400，而不是 404/405。
    assert _probe_heartbeat_route(cluster, str_leader, headers_worker_a), (
        "SP_QC_WORKER_READINESS_TEST=1 要求心跳路由已接线；"
        "缺路由必须失败，不能 skip")

    # 非管理员（即使有 data.convert）不能读/写管理员登记。
    n_status, js_body = _enroll_get_raw(
        cluster, str_leader, headers_worker_a)
    assert n_status in (401, 403), (n_status, js_body)
    n_status, js_body = _enroll_put(
        cluster, str_leader, headers_worker_a, n_generation, True, [])
    assert n_status in (401, 403), (n_status, js_body)

    # 1) disabled + 空集：代次前进，读为 unknown(disabled)，不是已知 0。
    n_status, js_body = _enroll_put(
        cluster, str_leader, headers_admin_unbound, n_generation, False, [])
    assert n_status == 200, (n_status, js_body)
    n_generation += 1
    _assert_enrollment(cluster, str_leader, headers_admin_unbound,
                       b_enabled=False, v_accounts=[], n_generation=n_generation,
                       v_forbidden_secrets=(headers_worker_a["Authorization"],))
    js_ready = _wait_readiness(
        cluster, str_leader, headers_admin,
        lambda js: js["known"] is False and js.get("reason") == k_reason_disabled)
    assert js_ready["compatible_workers"] is None, js_ready

    # 2) enabled + 空集：已知 0，与 disabled 明确不同。
    n_status, js_body = _enroll_put(
        cluster, str_leader, headers_admin_unbound, n_generation, True, [])
    assert n_status == 200, (n_status, js_body)
    n_generation += 1
    _assert_enrollment(cluster, str_leader, headers_admin_unbound,
                       b_enabled=True, v_accounts=[], n_generation=n_generation)
    js_ready = _wait_readiness(
        cluster, str_leader, headers_admin,
        lambda js: js["known"] is True and js["compatible_workers"] == 0)

    # 3) 再次 disabled：前进 generation、清空旧心跳，并回到 unknown。
    n_status, js_body = _enroll_put(
        cluster, str_leader, headers_admin_unbound, n_generation, False, [])
    assert n_status == 200, (n_status, js_body)
    n_generation += 1
    _assert_enrollment(cluster, str_leader, headers_admin_unbound,
                       b_enabled=False, v_accounts=[], n_generation=n_generation)
    _wait_readiness(
        cluster, str_leader, headers_admin,
        lambda js: js["known"] is False and js.get("reason") == k_reason_disabled)

    # 4) enabled + 两个真实非管理员账户 + 一个仅用于缺员门控探针的合成账户：
    #    已知 0，直到心跳到达。worker_outage 只登记、从不成功心跳；缺员阶段只发一次
    #    必被拒的心跳，不占用 A/B 的 30s 准入预算。
    v_accounts = [map_user_id["worker_a"], map_user_id["worker_b"],
                  map_user_id["outage"]]
    n_expected_accounts = n_generation
    str_enroll_key = uuid.uuid4().hex
    n_status, js_body = _enroll_put(
        cluster, str_leader, headers_admin_unbound, n_expected_accounts, True,
        v_accounts, str_idem=str_enroll_key)
    assert n_status == 200, (n_status, js_body)
    n_generation += 1
    _assert_enrollment(cluster, str_leader, headers_admin_unbound,
                       b_enabled=True, v_accounts=v_accounts,
                       n_generation=n_generation)
    _wait_readiness(
        cluster, str_leader, headers_admin,
        lambda js: js["known"] is True and js["compatible_workers"] == 0)

    # 5) 幂等重放必须**逐字**复用第 4 步的原请求：同一 Idempotency-Key、
    #    同一 expected_generation、同一目标账户集合；不得用新键或当前代次冒充重放。
    n_status, js_body = _enroll_put(
        cluster, str_leader, headers_admin_unbound, n_expected_accounts, True,
        v_accounts, str_idem=str_enroll_key)
    assert n_status == 200, (n_status, js_body)
    _assert_enrollment(cluster, str_leader, headers_admin_unbound,
                       b_enabled=True, v_accounts=v_accounts,
                       n_generation=n_generation)

    # 6) 登记校验：结构错误 400，账户不合格 4xx，CAS 冲突 409；任一失败都不得改状态。
    n_status, js_body = _enroll_put(
        cluster, str_leader, headers_admin_unbound, n_generation, False,
        [map_user_id["worker_a"]])
    assert n_status == 400, (n_status, js_body)
    n_status, js_body = _enroll_put(
        cluster, str_leader, headers_admin_unbound, n_generation, True,
        [map_user_id["worker_a"], map_user_id["worker_a"]])
    assert n_status == 400, (n_status, js_body)
    n_status, js_body = _enroll_put(
        cluster, str_leader, headers_admin_unbound, n_generation, True, [],
        js_body_extra={"generation": n_generation + 1})
    assert n_status == 400, (n_status, js_body)
    for v_bad_accounts in (
            [map_user_id["admin"]],
            [map_user_id["other"]],
            ["f" * 32],
            ["not-a-32-hex-account"]):
        n_status, js_body = _enroll_put(
            cluster, str_leader, headers_admin_unbound, n_generation, True,
            v_bad_accounts)
        assert 400 <= n_status < 500, (v_bad_accounts, n_status, js_body)
        _assert_enrollment(cluster, str_leader, headers_admin_unbound,
                           b_enabled=True, v_accounts=v_accounts,
                           n_generation=n_generation)
    n_status, js_body = _enroll_put(
        cluster, str_leader, headers_admin_unbound, n_generation - 1, True,
        [map_user_id["worker_a"]])
    assert n_status == 409, (n_status, js_body)
    _assert_enrollment(cluster, str_leader, headers_admin_unbound,
                       b_enabled=True, v_accounts=v_accounts,
                       n_generation=n_generation)

    # 7) 禁用账户不能登记；禁用通过真实管理员写入口完成。
    n_status, js_body = cluster.request(
        str_leader, "PATCH", f"/v1/admin/users/{map_user_id['disabled']}",
        {"disabled": True},
        {**headers_admin, "Idempotency-Key": uuid.uuid4().hex},
        timeout=30)
    assert n_status == 200, (n_status, js_body)
    n_status, js_body = _enroll_put(
        cluster, str_leader, headers_admin_unbound, n_generation, True,
        [map_user_id["disabled"]])
    assert 400 <= n_status < 500, (n_status, js_body)
    _assert_enrollment(cluster, str_leader, headers_admin_unbound,
                       b_enabled=True, v_accounts=v_accounts,
                       n_generation=n_generation)

    # 8) presence 独立：claim poll 只动 worker_presence，不动 readiness。
    assert _claim(cluster, str_leader, headers_worker_a,
                  "p4-claim-a") == 204
    js_capability = _capability_raw(cluster, str_leader, headers_admin)
    js_presence = _presence_of(js_capability)
    assert js_presence.get("observed_workers") == 1, js_presence
    js_ready = _readiness_of(js_capability)
    assert js_ready["known"] is True and js_ready["compatible_workers"] == 0, js_ready

    # 9) 第一条真实心跳：只含 capabilities 的 program Bearer 被接受，计数 1。
    n_appended_pre = _raft_appended_entries(cluster, str_leader)
    res_heartbeat = requests.post(
        cluster.http_url(str_leader, k_heartbeat_path),
        headers=_heartbeat_headers(headers_worker_a),
        json={"capabilities": js_caps}, timeout=30)
    assert res_heartbeat.status_code == 204, (res_heartbeat.status_code,
                                              res_heartbeat.text[:800])
    assert res_heartbeat.content == b"", res_heartbeat.content
    assert "content-type" not in {k.lower() for k in res_heartbeat.headers}, (
        dict(res_heartbeat.headers))
    js_ready = _wait_readiness(
        cluster, str_leader, headers_admin,
        lambda js: js["known"] is True and js["compatible_workers"] == 1)
    js_capability = _capability_raw(cluster, str_leader, headers_admin)
    assert _presence_of(js_capability).get("observed_workers") == 1, js_capability
    # 观测必须真实：被接受的心跳必使 append 条目计数增长；否则下面的“不增长”无意义。
    assert _wait_appended_gt(cluster, str_leader, n_appended_pre), (
        "被接受的心跳没有使 sp_raft_propose_appended_entries_total 增长；"
        "指标观测不可信，禁止把后续 no-append 当成通过")

    # 10) 同账户 30s 内重复：429，且没有新的 Raft append。
    #     指标可能是无标签 `name` 或带标签 `name{...}`；按同名样本求和，绝不按单键猜。
    n_appended_before = _wait_appended_quiet(cluster, str_leader)
    n_status, js_body = cluster.request(
        str_leader, "POST", k_heartbeat_path, {"capabilities": js_caps},
        _heartbeat_headers(headers_worker_a), timeout=30)
    assert n_status == 429, (n_status, js_body)
    time.sleep(0.6)
    n_appended_after = _raft_appended_entries(cluster, str_leader)
    assert n_appended_after == n_appended_before, (
        "30s 内重复心跳不得追加 Raft 条目（也就不得走普通 touch）",
        n_appended_before, n_appended_after)
    js_ready = _readiness_of(
        _capability_raw(cluster, str_leader, headers_admin))
    assert js_ready["known"] is True and js_ready["compatible_workers"] == 1, js_ready

    # 11) 第二个在册账户立即上报：按账户去重，计数 2。
    n_status, js_body = cluster.request(
        str_leader, "POST", k_heartbeat_path, {"capabilities": js_caps},
        _heartbeat_headers(headers_worker_b), timeout=30)
    assert n_status == 204, (n_status, js_body)
    assert js_body == {}, (n_status, js_body)
    _wait_readiness(
        cluster, str_leader, headers_admin,
        lambda js: js["known"] is True and js["compatible_workers"] == 2)
    assert _claim(cluster, str_leader, headers_worker_a,
                  "p4-claim-b") == 204
    js_capability = _capability_raw(cluster, str_leader, headers_admin)
    assert _presence_of(js_capability).get("observed_workers") == 2, js_capability
    assert _readiness_of(js_capability)["compatible_workers"] == 2, js_capability

    # 12) 身份：无 Bearer、伪造 Bearer、Cookie、旧项目 Token 全部拒绝。
    for str_label, map_headers in (
            ("missing", {}),
            ("fake_bearer", {"Authorization": "Bearer " + "e" * 64}),
            ("legacy_token", {"Authorization": "Bearer " + smoke.k_token})):
        n_status, js_body = cluster.request(
            str_leader, "POST", k_heartbeat_path, {"capabilities": js_caps},
            map_headers, timeout=30)
        assert n_status in (401, 403), (str_label, n_status, js_body)
    str_cookie, str_csrf = _browser_login(cluster, str_leader, k_worker_a)
    n_status, js_body = cluster.request(
        str_leader, "POST", k_heartbeat_path, {"capabilities": js_caps},
        {"Cookie": str_cookie, "X-CSRF-Token": str_csrf}, timeout=30)
    assert n_status in (401, 403), (n_status, js_body)

    # Raw cardinality/presence: duplicate Authorization, any Cookie (even unrelated),
    # and even empty forbidden override headers are rejected before auth.
    str_auth = headers_worker_a["Authorization"]
    by_heartbeat = json.dumps({"capabilities": js_caps}).encode()
    n_status, _map_headers, _by_body = _raw_heartbeat(
        cluster, str_leader,
        [("Authorization", str_auth), ("Authorization", str_auth),
         ("Content-Type", "application/json")], by_heartbeat)
    assert n_status == 401, n_status
    n_status, _map_headers, _by_body = _raw_heartbeat(
        cluster, str_leader,
        [("Authorization", str_auth), ("Cookie", "unrelated=1"),
         ("Content-Type", "application/json")], by_heartbeat)
    assert n_status == 401, n_status
    n_status, _map_headers, _by_body = _raw_heartbeat(
        cluster, str_leader,
        [("Authorization", str_auth), ("X-Project-ID", ""),
         ("Content-Type", "application/json")], by_heartbeat)
    assert n_status == 400, n_status
    n_status, _map_headers, _by_body = _raw_heartbeat(
        cluster, str_leader,
        [("Authorization", str_auth), ("X-User-ID", ""),
         ("Content-Type", "application/json")], by_heartbeat)
    assert n_status == 400, n_status

    n_status, js_body = cluster.request(
        str_leader, "POST", k_heartbeat_path, {"capabilities": []},
        {}, timeout=30)
    # Parse/field whitelist precedes authentication: no Bearer + invalid body is 400.
    assert n_status == 400, (n_status, js_body)
    n_status, js_body = cluster.request(
        str_leader, "POST", k_heartbeat_path,
        {"capabilities": {"oversize": "x" * (17 * 1024)}}, {}, timeout=30)
    assert n_status == 400, (n_status, js_body)

    # Exact raw-body boundary: the entire POST body is capped at 16 KiB.
    # Both bodies are valid JSON padded with whitespace; no Bearer is sent.
    by_base = b'{"capabilities":{}}'
    by_exact = by_base + b" " * (16 * 1024 - len(by_base))
    assert len(by_exact) == 16 * 1024
    n_status, _map_headers, _by_body = _raw_heartbeat(
        cluster, str_leader, [("Content-Type", "application/json")], by_exact)
    assert n_status == 401, n_status  # body accepted, then no Bearer
    by_over = by_exact + b" "
    assert len(by_over) == 16 * 1024 + 1
    n_status, _map_headers, _by_body = _raw_heartbeat(
        cluster, str_leader, [("Content-Type", "application/json")], by_over)
    assert n_status == 400, n_status  # raw-body limit before auth

    # 13) 正文白名单：多余字段/非对象/超限/查询串身份一律 400，且不改变已有记录。
    v_bad_bodies = [
        {"capabilities": "not-an-object"},
        {"capabilities": []},
        {"capabilities": {}, "project_id": k_project_b},
        {"capabilities": {}, "user_id": "u" * 32},
        {"capabilities": {}, "account_id": "a" * 32},
        {"capabilities": {}, "worker_id": "w" * 32},
        {"capabilities": {}, "session_digest": "d" * 64},
        {"capabilities": {}, "now_ms": 1},
        {"capabilities": {}, "term": 1},
        {"capabilities": {}, "observed_at": 1},
        {"capabilities": {"oversize": "x" * (17 * 1024)}},
        [],
    ]
    for js_bad in v_bad_bodies:
        n_status, js_body = cluster.request(
            str_leader, "POST", k_heartbeat_path, js_bad,
            _heartbeat_headers(headers_worker_a), timeout=30)
        assert n_status == 400, (js_bad.keys() if isinstance(js_bad, dict) else js_bad,
                                 n_status, js_body)
    n_status, js_body = cluster.request(
        str_leader, "POST", k_heartbeat_path + "?project_id=" + k_project_b,
        {"capabilities": js_caps}, _heartbeat_headers(headers_worker_a), timeout=30)
    assert n_status == 400, (n_status, js_body)
    js_ready = _readiness_of(
        _capability_raw(cluster, str_leader, headers_admin))
    assert js_ready["known"] is True and js_ready["compatible_workers"] == 2, js_ready

    # 14) 未在册账户（只在项目 B 有权限）不能写项目 A 的就绪登记。
    view_other = _view(cluster, str_leader, tmp_path / "p4-other", k_project_b)
    Path(view_other.root).mkdir(parents=True, exist_ok=True)
    headers_other = multimodal.login(view_other, k_worker_other, k_password)
    headers_other["X-Project-ID"] = k_project_b
    n_status, js_body = cluster.request(
        str_leader, "POST", k_heartbeat_path, {"capabilities": js_caps},
        _heartbeat_headers(headers_other), timeout=30)
    assert 400 <= n_status < 500, (n_status, js_body)
    js_ready = _readiness_of(
        _capability_raw(cluster, str_leader, headers_admin))
    assert js_ready["known"] is True and js_ready["compatible_workers"] == 2, js_ready

    # 15) Follower：本地只读为 unknown，不返回上一任期的 known。
    str_follower = next(n for n in smoke.k_nodes if n != str_leader)
    # Ingress order is auth -> Leader: valid body without Bearer is 401 even on a follower,
    # while a valid program Bearer reaches the Leader gate and gets 409 not_leader.
    n_status, js_body = cluster.request(
        str_follower, "POST", k_heartbeat_path, {"capabilities": js_caps},
        {}, timeout=30)
    assert n_status in (401, 403), (n_status, js_body)
    n_status, js_body = cluster.request(
        str_follower, "POST", k_heartbeat_path, {"capabilities": js_caps},
        _heartbeat_headers(headers_worker_a), timeout=30)
    assert n_status in (409, 503), (n_status, js_body)
    js_ready = _readiness_of(
        _capability_raw(cluster, str_follower, headers_admin))
    assert js_ready["known"] is False, js_ready
    assert js_ready["compatible_workers"] is None, js_ready
    assert js_ready.get("reason") == k_reason_leader_unresolved, js_ready

    # 16) 真实换主：旧任期心跳不计数且读为 term_transition；全部重报后恢复 known。
    # 归队可能触发真实重选（任期前进），因此先记录停机前原始任期，用于之后
    # 断言“当前任期严格大于原始任期”，而不是要求归队前后任期相同。
    n_term_original = cluster.probe_term(str_leader)
    assert n_term_original is not None, "停机前旧 Leader 任期不可读"
    cluster.stop(str_leader)
    v_survivors = [n for n in smoke.k_nodes if n != str_leader]
    assert cluster.wait_ready(v_survivors, 120), "failover 后存活节点未 ready"
    str_new_leader = cluster.wait_leader(v_survivors, 90)
    assert str_new_leader is not None, "failover 后未选出 Leader"
    assert str_new_leader != str_leader, (str_new_leader, str_leader)

    view_new = _view(cluster, str_new_leader, tmp_path / "p4-new-leader")
    Path(view_new.root).mkdir(parents=True, exist_ok=True)
    headers_admin_new = multimodal.login(view_new, k_admin, k_password)
    headers_admin_new["X-Project-ID"] = k_project_a
    js_ready = _wait_readiness(
        cluster, str_new_leader, headers_admin_new,
        lambda js: (js["known"] is False and
                    js.get("reason") == k_reason_term_transition),
        n_timeout=60.0)
    assert js_ready["compatible_workers"] is None, js_ready

    # 记录缺员阶段（两存活）的实际任期；归队后的任期必须 >= 它且严格大于原始任期。
    n_term_outage = cluster.probe_term(str_new_leader)
    assert n_term_outage is not None, "缺员阶段新 Leader 任期不可读"
    assert n_term_outage > n_term_original, (
        "新 Leader 任期未超过停机前原始任期", n_term_original, n_term_outage)

    # Phase 1（两存活节点）：旧 Leader 已确定停机，新 Leader 任期健康且尚未归队。
    # - Follower（另一存活节点）本地只读仍必须是 unknown leader_unresolved。
    # - 对新 Leader 发一条真实心跳，必须命中 CV>=5 全员命令版本门控：精确 503
    #   cluster_version_too_old 且零 Raft 追加（3 个 voter 只上报 2 个，缺员不可写）。
    # - 使用独立的合成 worker_outage 账户：它已在初始登记中，但从不成功心跳；这次
    #   被拒的预检会消耗它在 Leader 内存准入里的 30s 记账，不影响 A/B 的预算。
    str_follower_two = next(n for n in v_survivors if n != str_new_leader)
    js_ready = _readiness_of(
        _capability_raw(cluster, str_follower_two, headers_admin_new))
    assert js_ready["known"] is False, js_ready
    assert js_ready["compatible_workers"] is None, js_ready
    assert js_ready.get("reason") == k_reason_leader_unresolved, js_ready

    view_worker_outage = _view(cluster, str_new_leader,
                               tmp_path / "p4-outage-worker")
    Path(view_worker_outage.root).mkdir(parents=True, exist_ok=True)
    headers_worker_outage = multimodal.login(
        view_worker_outage, k_worker_outage, k_password)
    # login 自身会追加低版本命令；先等指标刷新过一轮，再取“拒绝前”基线，
    # 避免把登录产生的追加误判成心跳追加。
    time.sleep(1.2)
    n_appended_before = _wait_appended_quiet(cluster, str_new_leader)
    n_status, _map_headers, by_outage = _raw_heartbeat(
        cluster, str_new_leader,
        [("Authorization", headers_worker_outage["Authorization"]),
         ("Content-Type", "application/json")],
        json.dumps({"capabilities": js_caps}).encode())
    assert n_status == 503, (n_status, by_outage[:400])
    js_outage = json.loads(by_outage)
    assert (js_outage.get("error") or {}).get("code") == "cluster_version_too_old", js_outage
    # 指标刷新周期为 1s；等过一轮再读，确保“零追加”不是采样滞后。
    time.sleep(1.2)
    n_appended_after = _raft_appended_entries(cluster, str_new_leader)
    assert n_appended_after == n_appended_before, (
        "全票版本门控拒绝不得追加 Raft 条目",
        n_appended_before, n_appended_after)

    # Phase 2：旧 Leader 同盘、以 Follower 归队；写入仍由同一非原始 Leader 服务。
    # 归队可能触发一次真实重选：这里“重新采集归队后的任期”，不在 A/B 断言中途
    # 允许再次换任期。只要求当前任期 >= 缺员阶段任期且严格大于原始任期。
    cluster.start(str_leader)
    assert cluster.wait_ready(smoke.k_nodes, 120), "旧 Leader 归队后三节点未全部 ready"
    assert cluster.wait_leader(smoke.k_nodes, 90) == str_new_leader, (
        "旧 Leader 归队后换主了，不能沿用旧任期结论")
    # 只读 Membership：正向等到全部 3 个 voter 都上报 cv48；不加固定 sleep，也不把
    # “Leader 内部 peer 表”当成只读 API 可读。提交侧首判失败时的同步刷新负责内部表。
    _wait_command_version_all(cluster, smoke.k_nodes, 48)
    # 3/3 上报后采集归队 epoch：当前任期 >= 缺员阶段任期且严格 > 原始任期。
    n_term_rejoin = cluster.probe_term(str_new_leader)
    assert n_term_rejoin is not None, "归队后新 Leader 任期不可读"
    assert n_term_rejoin >= n_term_outage, (
        "归队后任期低于缺员阶段任期", n_term_outage, n_term_rejoin)
    assert n_term_rejoin > n_term_original, (
        "归队后任期未严格超过原始任期", n_term_original, n_term_rejoin)
    # 在归队后的实际任期上重新要求 term_transition（旧任期行仍在，A/B 尚未重报）。
    _wait_readiness(
        cluster, str_new_leader, headers_admin_new,
        lambda js: (js["known"] is False and
                    js.get("reason") == k_reason_term_transition))
    # 只记录数值任期；不含任何凭据/令牌。
    print("p4 terms: original=", n_term_original,
          "outage=", n_term_outage, "rejoin=", n_term_rejoin)

    # 只重报一个仍有旧行的在册账户：仍必须 term_transition，不能提前 known。
    view_worker_a_new = _view(cluster, str_new_leader,
                              tmp_path / "p4-new-worker-a")
    Path(view_worker_a_new.root).mkdir(parents=True, exist_ok=True)
    # multimodal.login performs an explicit POST /v1/auth/project to server.project;
    # both new-term program sessions must bind the same intended project A.
    assert view_worker_a_new.project == k_project_a
    headers_worker_a_new = multimodal.login(
        view_worker_a_new, k_worker_a, k_password)
    headers_worker_a_new["X-Project-ID"] = k_project_a
    n_status, js_body = cluster.request(
        str_new_leader, "POST", k_heartbeat_path, {"capabilities": js_caps},
        _heartbeat_headers(headers_worker_a_new), timeout=30)
    assert n_status == 204, (n_status, js_body)
    assert js_body == {}, (n_status, js_body)
    js_ready = _wait_readiness(
        cluster, str_new_leader, headers_admin_new,
        lambda js: (js["known"] is False and
                    js.get("reason") == k_reason_term_transition),
        n_timeout=30.0)
    assert js_ready["compatible_workers"] is None, js_ready

    # 所有仍有旧行的在册账户都重报后才恢复；旧行不计数，当前任期两账户计数 2。
    view_worker_b_new = _view(cluster, str_new_leader,
                              tmp_path / "p4-new-worker-b")
    Path(view_worker_b_new.root).mkdir(parents=True, exist_ok=True)
    assert view_worker_b_new.project == k_project_a
    headers_worker_b_new = multimodal.login(
        view_worker_b_new, k_worker_b, k_password)
    headers_worker_b_new["X-Project-ID"] = k_project_a
    n_status, js_body = cluster.request(
        str_new_leader, "POST", k_heartbeat_path, {"capabilities": js_caps},
        _heartbeat_headers(headers_worker_b_new), timeout=30)
    assert n_status == 204, (n_status, js_body)
    assert js_body == {}, (n_status, js_body)
    # Anchor the report TTL to the last accepted current-term heartbeat. Program/admin
    # sessions keep their normal absolute/idle validity (fixture defaults are far longer
    # than 90s); no re-login, touch or heartbeat happens during the TTL poll.
    tp_new_term_heartbeats = time.monotonic()
    _wait_readiness(
        cluster, str_new_leader, headers_admin_new,
        lambda js: js["known"] is True and js["compatible_workers"] == 2,
        n_timeout=30.0)
    # A/B 写入与 known 2 窗口内任期必须保持归队时采集的值（任期只增），
    # 否则旧任期证据可能被误计/新任期未真正生效。
    n_term_known = cluster.probe_term(str_new_leader)
    assert n_term_known is not None, "known 2 窗口任期不可读"
    assert n_term_known == n_term_rejoin, (
        "A/B 写入/known 2 窗口内任期变化，旧任期证据可能被误计",
        n_term_rejoin, n_term_known)

    # 换主后 Follower（第三个节点）仍为 unknown leader_unresolved。
    str_follower_after = next(n for n in v_survivors
                              if n != str_new_leader)
    js_ready = _readiness_of(
        _capability_raw(cluster, str_follower_after, headers_admin_new))
    assert js_ready["known"] is False, js_ready
    assert js_ready["compatible_workers"] is None, js_ready
    assert js_ready.get("reason") == k_reason_leader_unresolved, js_ready

    # 归队的旧 Leader 现在是 Follower：本地只读仍为 unknown，不返回旧任期的 known。
    js_ready = _readiness_of(
        _capability_raw(cluster, str_leader, headers_admin_new))
    assert js_ready["known"] is False, js_ready
    assert js_ready["compatible_workers"] is None, js_ready
    assert js_ready.get("reason") == k_reason_leader_unresolved, js_ready

    # 17) Real 90s report TTL: after the last accepted current-term heartbeat, with no
    # new heartbeats, the count must become a known 0 (not unknown). One HTTP polling
    # loop, modest cadence, deadline anchored to the successful new-term heartbeats.
    tp_ttl_deadline = tp_new_term_heartbeats + 90.0 + 30.0
    js_ready = {}
    while time.monotonic() < tp_ttl_deadline:
        js_ready = _readiness_of(
            _capability_raw(cluster, str_new_leader, headers_admin_new))
        assert js_ready.get("known") is True, (
            "90s TTL poll must stay known; unknown is a different failure", js_ready)
        if js_ready.get("compatible_workers") == 0:
            break
        time.sleep(1.0)
    assert js_ready.get("known") is True, js_ready
    assert js_ready.get("compatible_workers") == 0, js_ready

    # ------------------------------------------------------------------
    # 18) 两项目 × 8 账户的真实全局准入（同一 Leader，一次性并发首心跳）
    # ------------------------------------------------------------------
    # 设计要点：
    # - 全局令牌桶是 Leader 进程级（burst 8 / refill 4/s），不是每账户、也不是每项目；
    #   每个项目只发 8 条“首心跳”。若存在容量 8 的独立每项目桶，两个项目各 8 条都不会
    #   被限流；因此只要出现任意一条准入 429，就只能由跨项目共享的全局桶解释。
    # - 全部账户在爆发前都未发送过心跳（全新账户），所以首请求 429 也不能用“每账户
    #   30s 重复”解释。
    # - 账号创建/授权/登录/登记全部走正常 API；不新增路由、钩子或故障注入。登录限流
    #   在上面的模块 fixture 里按测试现场需要放宽，不改变任何既有断言。
    # - 不假设成功条数恰好为 8：墙钟 HTTP 期间令牌按 4/s 补充，精确的 8/4 边界由既有
    #   确定性原生 qc-worker-heartbeat-fence-unit 覆盖；这里只要求“至少一条准入 429”。
    n_burst_per_project = 8
    n_burst_total = n_burst_per_project * 2
    v_burst_accounts: list[tuple[str, str, str]] = []
    # section 18 的后续登录/登记/爆发统一钉在这一目标 Leader；仅当项目授权重试
    # 期间经既有 Membership 共识确认发生真实换主时才更新（burst 本身不换主）。
    str_burst_leader = str_new_leader
    for str_project, str_tag in ((k_project_a, "a"), (k_project_b, "b")):
        for n_index in range(n_burst_per_project):
            str_username = f"t-p4-burst-{str_tag}-{n_index}"
            n_status, js_body = cluster.request(
                str_burst_leader, "POST", "/v1/admin/users",
                {"username": str_username, "password": k_password, "admin": False},
                {**headers_admin_new, "Idempotency-Key": uuid.uuid4().hex},
                timeout=30)
            assert n_status == 201, (str_username, n_status, js_body)
            str_user_id = js_body.get("user_id")
            assert isinstance(str_user_id, str) and len(str_user_id) == 32, js_body
            # 同一授权请求只用一个幂等键；只对该请求的 auth fresh-read 精确 503 重试。
            str_burst_leader, n_status, js_body = _admin_grant_project_with_retry(
                cluster, str_burst_leader, str_user_id, str_project,
                {**headers_admin_new, "Idempotency-Key": uuid.uuid4().hex})
            assert n_status == 200, (str_username, n_status, js_body)
            v_burst_accounts.append((str_user_id, str_project, str_username))
    assert len(v_burst_accounts) == n_burst_total, len(v_burst_accounts)

    # 全部绑定在爆发前登录并切到对应项目；登录请求本身不消耗心跳准入令牌。
    map_burst_headers: dict[str, dict] = {}
    map_burst_project: dict[str, str] = {}
    for str_user_id, str_project, str_username in v_burst_accounts:
        view_burst = _view(cluster, str_burst_leader,
                           tmp_path / f"p4-burst-{str_project[-4:]}-{str_username}",
                           str_project)
        Path(view_burst.root).mkdir(parents=True, exist_ok=True)
        map_burst_headers[str_user_id] = multimodal.login(
            view_burst, str_username, k_password)
        map_burst_project[str_user_id] = str_project
    assert len(map_burst_headers) == n_burst_total, len(map_burst_headers)

    # 两个项目各自登记：A 用当前代次 CAS，B 首次登记（expected_generation 0）。
    v_burst_a = [u for u, p, _ in v_burst_accounts if p == k_project_a]
    v_burst_b = [u for u, p, _ in v_burst_accounts if p == k_project_b]
    assert len(v_burst_a) == n_burst_per_project, v_burst_a
    assert len(v_burst_b) == n_burst_per_project, v_burst_b
    n_status, js_body = _enroll_put(
        cluster, str_burst_leader, headers_admin_new, n_generation, True,
        v_burst_a, str_project=k_project_a)
    assert n_status == 200, (n_status, js_body)
    n_generation += 1
    n_status, js_body = _enroll_put(
        cluster, str_burst_leader, headers_admin_new, 0, True,
        v_burst_b, str_project=k_project_b)
    assert n_status == 200, (n_status, js_body)

    # 一次性门控爆发：所有线程就绪后同时发；不重试、不跑背景写。
    barrier = threading.Barrier(n_burst_total)
    map_result: dict[str, tuple[int, dict]] = {}
    map_result_lock = threading.Lock()
    list_thread_errors: list[str] = []

    def _burst_one(str_user_id: str) -> None:
        try:
            barrier.wait(timeout=30)
        except threading.BrokenBarrierError as exc:
            with map_result_lock:
                list_thread_errors.append(f"{str_user_id}: barrier {exc}")
            return
        try:
            n_status, js_body = cluster.request(
                str_burst_leader, "POST", k_heartbeat_path,
                {"capabilities": js_caps},
                _heartbeat_headers(map_burst_headers[str_user_id]), timeout=30)
        except Exception as exc:  # 线程异常集中到主线程统一失败，避免静默漏算
            with map_result_lock:
                list_thread_errors.append(f"{str_user_id}: {exc!r}")
            return
        with map_result_lock:
            map_result[str_user_id] = (n_status, js_body)

    list_threads = [
        threading.Thread(target=_burst_one, args=(str_user_id,),
                         name=f"p4-burst-{str_user_id[:8]}")
        for str_user_id in map_burst_headers]
    for thread in list_threads:
        thread.start()
    for thread in list_threads:
        thread.join(timeout=60)
    assert all(not thread.is_alive() for thread in list_threads), "并发心跳线程未退出"
    assert not list_thread_errors, list_thread_errors
    assert len(map_result) == n_burst_total, (len(map_result), n_burst_total)

    # 分类：成功必须是空 204；至少一条来自“首请求”账户的精确准入 429。
    # 已知竞态：并发下服务端单调采样可能乱序，fence 返回 kClockRegressed →
    # 409「心跳准入失败关闭」。如实分类并告警，不重试、不掩盖。
    map_counts = {k_project_a: {"204": 0, "rate_limited": 0, "clock_409": 0, "other": 0},
                  k_project_b: {"204": 0, "rate_limited": 0, "clock_409": 0, "other": 0}}
    n_rate_limited = 0
    for str_user_id, (n_status, js_body) in map_result.items():
        str_project = map_burst_project[str_user_id]
        str_code = ""
        str_message = ""
        if isinstance(js_body, dict) and isinstance(js_body.get("error"), dict):
            str_code = js_body["error"].get("code", "")
            str_message = js_body["error"].get("message", "")
        if n_status == 204:
            assert js_body == {}, (str_user_id, js_body)
            map_counts[str_project]["204"] += 1
        elif (n_status == 429 and str_code == "rate_limited"
              and str_message == "心跳准入限流"):
            map_counts[str_project]["rate_limited"] += 1
            n_rate_limited += 1
        elif (n_status == 409 and str_code == "conflict"
              and str_message == "心跳准入失败关闭"):
            map_counts[str_project]["clock_409"] += 1
        else:
            map_counts[str_project]["other"] += 1
            assert False, (str_user_id, n_status, js_body)

    n_success = sum(c["204"] for c in map_counts.values())
    n_clock_409 = sum(c["clock_409"] for c in map_counts.values())
    print("p4 burst admission: "
          f"project_a={map_counts[k_project_a]} "
          f"project_b={map_counts[k_project_b]} total={n_burst_total}")
    if n_clock_409:
        warnings.warn(
            f"并发行首心跳出现 {n_clock_409} 条 fence 时钟回退 409（未掩盖，需评审）",
            RuntimeWarning)
    assert n_success >= 1, (
        "全局 burst 8 的 16 条合法首心跳至少应有 1 条被接纳；"
        "全被拒说明现场/认证/登记异常，而不是限流证据", map_counts)
    assert n_rate_limited >= 1, (
        "两项目各 8 条首心跳应耗尽全局 burst 8，至少出现一条准入 429；"
        "若没有，说明全局桶未生效、容量被改大或窗口内补满过快", map_counts)
    assert n_success < n_burst_total, (n_success, n_burst_total, map_counts)


def _raft_appended_entries(cluster, str_node: str) -> int:
    """按同名样本求和 `sp_raft_propose_appended_entries_total`。

    该计数器在部分构建里是无标签 `name`，在另一些构建里是 `name{...}`；只按单一
    键查会把带标签样本漏掉，使“无追加”断言变成空观测。这里对同名无标签与全部带
    标签样本求和；指标不存在直接失败，不返回 None。
    """
    str_name = "sp_raft_propose_appended_entries_total"
    map_metrics = cluster.metrics(str_node)
    n_total = 0
    b_found = False
    for str_key, d_value in map_metrics.items():
        if str_key == str_name or str_key.startswith(str_name + "{"):
            n_total += int(d_value)
            b_found = True
    assert b_found, (
        f"{str_node} 缺少 {str_name}；不能用缺失指标证明“无追加”",
        sorted(map_metrics)[:40])
    return n_total


def _wait_appended_gt(cluster, str_node: str, n_before: int,
                      n_timeout: float = 15.0) -> bool:
    """等到 append 计数严格大于 n_before；用于证明指标真的在观测写入。"""
    tp_end = time.monotonic() + n_timeout
    while time.monotonic() < tp_end:
        if _raft_appended_entries(cluster, str_node) > n_before:
            return True
        time.sleep(0.2)
    return False


def _wait_appended_quiet(cluster, str_node: str, n_timeout: float = 5.0) -> int:
    """等到 append 计数连续稳定，返回稳定值；指标缺失时由 helper 直接失败。"""
    tp_end = time.monotonic() + n_timeout
    n_last = None
    n_quiet = 0
    while time.monotonic() < tp_end:
        n_current = _raft_appended_entries(cluster, str_node)
        if n_current == n_last:
            n_quiet += 1
            if n_quiet >= 3:
                return n_current
        else:
            n_quiet = 0
        n_last = n_current
        time.sleep(0.2)
    assert n_last is not None
    return n_last


def _wait_command_version_all(cluster, v_nodes, n_min_version: int,
                              n_timeout: float = 60.0) -> dict:
    """只读 Membership：等全部节点上报 >= n_min_version（CV>=5 全票门禁）。

    公开 API 没有 Leader 的 peer-version 表只读出口；沿用
    `test_quality_recheck_failover.py::_wait_command_version_all` 的既有先例，
    以全体 voter 的 Membership 能力上报作为恢复的正向证据，不发送写、不重试写。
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


def _is_admin_fresh_read_retryable(n_status: int, js_body) -> bool:
    """仅匹配鉴权 fresh-read 失败关闭的精确三元组：503 + code + message。"""
    if n_status != 503 or not isinstance(js_body, dict):
        return False
    js_error = js_body.get("error")
    return (isinstance(js_error, dict)
            and js_error.get("code") == "service_unavailable"
            and js_error.get("message") == k_admin_fresh_read_message)


def _admin_grant_project_with_retry(cluster, str_leader: str, str_user_id: str,
                                    str_project: str, map_headers: dict, *,
                                    n_attempts: int = 5,
                                    n_budget: float = 20.0):
    """section 18 准备期对管理员项目授权 PUT 做有界、可见的 fresh-read 重试。

    `ensureFreshRead()` 在鉴权阶段、`adminSetUserProject` 变更之前失败关闭；管理写按
    `Idempotency-Key` 幂等，所以复用同一 method/path/body 与同一个键重试不会重复生效。
    只重试精确的 503 + `service_unavailable` + `元数据未跟上 Leader，请重试`：其它
    503（含 `cluster_version_too_old`）、任何非 200、传输异常或重试耗尽都原样上抛/
    返回，绝不产生成功或 skip。

    第一次 PUT 保留原始 30s 超时；第一次命中可重试 503 后才开启**一个**单调恢复预算，
    其剩余时间由后续 Leader 发现、CV 共识确认、退避和后续 PUT 超时共同消耗。既有
    Membership RPC helper 可能在其轮询窗口结束后才返回，因此这里只在启动下一个探测
    阶段/PUT 前复查截止时间，不宣称能精确取消已在途调用。换主时用既有
    `_wait_command_version_all`（3 个存活 voter 均 CV>=48）确认共识后才更新 section 18
    目标 Leader；不存活的节点不会成为新的 burst 目标。并发 burst 本身不重试、也不换主。
    """
    str_path = f"/v1/admin/users/{str_user_id}/projects/{str_project}"
    js_request = {"can_write": True}
    tp_deadline = 0.0

    def _remaining() -> float:
        return tp_deadline - time.monotonic()

    def _fail(str_phase: str, js_last) -> None:
        raise AssertionError(
            "管理员项目授权 fresh-read 恢复未完成："
            f"phase={str_phase} budget={n_budget}s attempts={n_attempts} "
            f"leader={str_leader} user={str_user_id} project={str_project} "
            f"last={js_last}")

    # 第一次尝试保留原始 30s 超时（不计入恢复预算）。
    n_status, js_resp = cluster.request(
        str_leader, "PUT", str_path, js_request, map_headers, timeout=30)
    if not _is_admin_fresh_read_retryable(n_status, js_resp):
        return str_leader, n_status, js_resp
    print("P4 section18: retryable fresh-read 503 on project grant "
          f"user={str_user_id} project={str_project} "
          f"attempt=1/{n_attempts} leader={str_leader}")
    tp_deadline = time.monotonic() + n_budget

    for n_attempt in range(2, n_attempts + 1):
        n_remaining = _remaining()
        if n_remaining <= 0:
            _fail("before_leader_discovery", js_resp)
        print("P4 section18: retry project grant "
              f"user={str_user_id} project={str_project} "
              f"attempt={n_attempt}/{n_attempts} leader={str_leader} "
              f"remaining={n_remaining:.2f}s")
        str_resolved = cluster.wait_leader(smoke.k_nodes, n_remaining)
        # helper 可能在轮询窗口结束后才返回：先复查预算，再启动下一阶段。
        n_remaining = _remaining()
        if str_resolved is None:
            _fail("leader_discovery_no_unique_leader", js_resp)
        if not cluster.alive(str_resolved):
            _fail(f"resolved_leader_not_alive:{str_resolved}", js_resp)
        if n_remaining <= 0:
            _fail("after_leader_discovery", js_resp)
        if str_resolved != str_leader:
            _wait_command_version_all(cluster, smoke.k_nodes, 48,
                                      n_timeout=n_remaining)
            n_remaining = _remaining()
            if n_remaining <= 0:
                _fail("after_cv_consensus", js_resp)
            str_leader = str_resolved
        else:
            time.sleep(min(0.5, max(0.0, n_remaining)))
            n_remaining = _remaining()
            if n_remaining <= 0:
                _fail("after_backoff", js_resp)
        n_status, js_resp = cluster.request(
            str_leader, "PUT", str_path, js_request, map_headers,
            timeout=min(30.0, n_remaining))
        if not _is_admin_fresh_read_retryable(n_status, js_resp):
            return str_leader, n_status, js_resp
        print("P4 section18: retryable fresh-read 503 on project grant "
              f"user={str_user_id} project={str_project} "
              f"attempt={n_attempt}/{n_attempts} leader={str_leader}")
    _fail("attempts_exhausted", js_resp)
