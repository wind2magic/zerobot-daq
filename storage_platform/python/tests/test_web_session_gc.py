"""web-session 过期/撤销回收（docs/ui-username-password-auth-design.md §8）。

已撤销（登出）的会话由 Leader 经 Raft 立即回收；已过期会话超过
`WEB_SESSION_GC_GRACE_SECONDS` 宽限期后回收。回收成功的条数计入
`sp_web_sessions_swept_total`（本用例以此作为"提交确实发生"的证据），
且回收后旧 Cookie/令牌一律 401（会话无效），不再有活会话。

需要已编译的 storage-server；未满足时跳过。
"""

from __future__ import annotations

import time
import types
import uuid

import pytest
import requests as rq

from tests import sp_server


# 模块级 gate：缺二进制时跳过；SP_TEST_SERVER_BIN 配错或 SP_REQUIRE_SERVER_BIN=1
#   时为硬错误（语义见 sp_server.server_bin_or_skip）。
sp_server.server_bin_or_skip()

k_password = "web-session-gc-password"


def _swept_total(str_endpoint: str) -> float:
    """读 /metrics 里的 sp_web_sessions_swept_total（回环且未设 METRICS_TOKEN 时可读）。"""
    res = rq.get(f"{str_endpoint}/metrics", timeout=30)
    assert res.status_code == 200, res.text
    for str_line in res.text.splitlines():
        if str_line.startswith("sp_web_sessions_swept_total"):
            return float(str_line.rsplit(" ", 1)[-1])
    return 0.0


@pytest.fixture(scope="module")
def server(tmp_path_factory):
    path_root = tmp_path_factory.mktemp("storage-wsgc")
    str_suffix = uuid.uuid4().hex[:8]
    str_project = sp_server.create_project(f"wsgc-{str_suffix}", path_root)
    str_user = f"wsgc-user-{str_suffix}"
    sp_server.create_user(str_user, k_password, [(str_project, True)], path_root)
    proc, str_endpoint = sp_server.launch_server(
        path_root,
        # 维护循环 1 秒一次，让回收在用例内可观察。
        map_extra_env={"EXPIRE_SWEEP_SECONDS": "1"},
        str_log_tag="sp-wsgc-server")
    try:
        yield types.SimpleNamespace(endpoint=str_endpoint, root=path_root,
                                    project=str_project, user=str_user)
    finally:
        sp_server.terminate(proc)


def test_revoked_session_is_swept_and_rejected(server):
    res_login = rq.post(f"{server.endpoint}/v1/auth/login", timeout=30,
                        json={"username": server.user, "password": k_password,
                              "client": "program"})
    assert res_login.status_code == 200, res_login.text
    str_session = res_login.json()["session_token"]
    hdr = {"Authorization": f"Bearer {str_session}"}
    res_before = rq.get(f"{server.endpoint}/v1/auth/session", headers=hdr, timeout=30)
    assert res_before.status_code == 200, res_before.text

    n_before = _swept_total(server.endpoint)
    res_logout = rq.post(f"{server.endpoint}/v1/auth/logout", headers=hdr, json={},
                            timeout=30)
    assert res_logout.status_code == 204, res_logout.text

    n_after = n_before
    for _ in range(30):
        time.sleep(0.5)
        n_after = _swept_total(server.endpoint)
        if n_after > n_before:
            break
    assert n_after > n_before, (
        f"撤销的会话未被回收：sp_web_sessions_swept_total 仍为 {n_after}")

    res_after = rq.get(f"{server.endpoint}/v1/auth/session", headers=hdr, timeout=30)
    assert res_after.status_code == 401, res_after.text
    assert res_after.json()["error"]["code"] == "unauthorized", res_after.text

    # 判别性断言：记录确实被删掉了——若 apply 未生效，扫描每轮都会再次命中并计数；
    # 已删除记录不会被重复计数，因此随后几轮计数器必须保持不变。
    time.sleep(3)
    assert _swept_total(server.endpoint) == n_after, (
        "会话记录仍在状态机：回收计数持续增长")
