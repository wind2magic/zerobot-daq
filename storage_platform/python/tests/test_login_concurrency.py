"""登录并发上限（§8.4）：`WEB_LOGIN_CONCURRENCY` 超限返回 429 `concurrency_limit` + Retry-After。

每次登录约占 64 MiB，并发不受控时可打满内存；本用例把上限设为 1 并同时发起多个登录，
断言至少有一个被拒且带 `Retry-After: 1`。

需要已编译的 storage-server；未满足时跳过。
"""

from __future__ import annotations

import threading
import uuid
from concurrent.futures import ThreadPoolExecutor
import requests

import sp_server


# 模块级 gate：缺二进制时跳过；SP_TEST_SERVER_BIN 配错或 SP_REQUIRE_SERVER_BIN=1
#   时为硬错误（语义见 sp_server.server_bin_or_skip）。
sp_server.server_bin_or_skip()

k_password = "login-concurrency-password"


def test_login_concurrency_limit(tmp_path):
    path_root = tmp_path / "login-conc-storage"
    path_root.mkdir()
    str_suffix = uuid.uuid4().hex[:8]
    str_user = f"login-conc-{str_suffix}"
    str_project = sp_server.create_project(f"login-conc-project-{str_suffix}", path_root)
    sp_server.create_user(str_user, k_password, [(str_project, True)], path_root)

    proc, str_endpoint = sp_server.launch_server(
        path_root,
        map_extra_env={"WEB_LOGIN_CONCURRENCY": "1", "WEB_LOGIN_RATE_LIMIT_COUNT": "1000"},
        str_log_tag="sp-login-conc")
    n_workers = 6
    barrier = threading.Barrier(n_workers)

    def _login(_n):
        barrier.wait(timeout=30)
        return requests.post(f"{str_endpoint}/v1/auth/login", timeout=120,
                             json={"username": str_user, "password": k_password,
                                   "client": "program"})

    try:
        with ThreadPoolExecutor(max_workers=n_workers) as pool:
            v_res = list(pool.map(_login, range(n_workers)))
    finally:
        sp_server.terminate(proc)

    v_codes = sorted(res.status_code for res in v_res)
    assert 200 in v_codes, v_codes
    v_limited = [res for res in v_res if res.status_code == 429]
    assert v_limited, f"未触发登录并发上限: {v_codes}"
    for res in v_limited:
        assert res.json()["error"]["code"] == "concurrency_limit", res.text
        assert res.headers.get("Retry-After") == "1", res.headers
