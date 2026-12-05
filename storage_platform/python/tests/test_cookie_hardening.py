"""会话 Cookie 固定防护：__Host- 前缀与重复 Cookie（批次 5 §6.2-09，开发设计 §3.4）。

判据：Cookie 名默认 sp_web_session，可显式配置成 __Host-<后缀>（后缀 [A-Za-z0-9_]{1,32}）；
所有设置/清除都是 Secure、HttpOnly、Path=/、无 Domain、SameSite=Strict；解析时统计配置
名称的出现次数，同名两次即 401 unauthorized（不选第一个或最后一个，也不回退 Bearer 绕过
重复拒绝），未知 Cookie 可忽略。

需要已编译的 storage-server；未满足时跳过。
"""

from __future__ import annotations

import os
import subprocess
import uuid

import pytest
import requests as rq

import sp_server

sp_server.server_bin_or_skip()

k_password = "cookie-hardening-password"
k_host_cookie = "__Host-sp_web_session"


def _browser_login(str_endpoint: str, str_username: str) -> tuple[dict, str]:
    res = rq.post(f"{str_endpoint}/v1/auth/login", timeout=30,
                  json={"username": str_username, "password": k_password,
                        "client": "browser"})
    assert res.status_code == 200, res.text
    str_set_cookie = res.headers["Set-Cookie"]
    map_cookie = {"Cookie": str_set_cookie.split(";", 1)[0]}
    return map_cookie, str_set_cookie


@pytest.fixture()
def server(tmp_path_factory):
    path_root = tmp_path_factory.mktemp("storage-cookie-hard")
    str_suffix = uuid.uuid4().hex[:8]
    str_project = sp_server.create_project(f"cookie-hard-{str_suffix}", path_root)
    str_user = f"cookie-hard-{str_suffix}"
    sp_server.create_user(str_user, k_password, [(str_project, True)], path_root)
    proc, str_endpoint = sp_server.launch_server(
        path_root, map_extra_env={"WEB_LOGIN_RATE_LIMIT_COUNT": "1000"},
        str_log_tag="sp-cookie-hard")
    yield {"endpoint": str_endpoint, "user": str_user, "root": path_root}
    sp_server.terminate(proc)


def test_duplicate_session_cookie_is_rejected(server):
    """同名 Cookie 两次：两种顺序都必须 401，不能择一使用。"""
    map_cookie, _ = _browser_login(server["endpoint"], server["user"])
    str_pair = map_cookie["Cookie"]
    for str_header in (f"{str_pair}; {str_pair}",
                       f"{str_pair}; sp_web_session=deadbeefdeadbeef",
                       f"sp_web_session=deadbeefdeadbeef; {str_pair}"):
        res = rq.get(f"{server['endpoint']}/v1/auth/session", timeout=30,
                     headers={"Cookie": str_header})
        assert res.status_code == 401, (str_header, res.status_code, res.text)
        assert res.json()["error"]["code"] == "unauthorized", res.text


def test_unknown_cookie_is_ignored(server):
    """未知 Cookie 名不影响认证（只有配置名参与解析与重复计数）。"""
    map_cookie, _ = _browser_login(server["endpoint"], server["user"])
    res = rq.get(f"{server['endpoint']}/v1/auth/session", timeout=30,
                 headers={"Cookie": "other=1; " + map_cookie["Cookie"]})
    assert res.status_code == 200, res.text


def test_host_prefix_cookie_name_is_supported(tmp_path):
    """opt-in 的 __Host- 前缀：可配置、Set-Cookie 属性完整、旧名不再认证。"""
    path_root = tmp_path / "storage-host-cookie"
    path_root.mkdir()
    str_suffix = uuid.uuid4().hex[:8]
    str_project = sp_server.create_project(f"host-cookie-{str_suffix}", path_root)
    str_user = f"host-cookie-{str_suffix}"
    sp_server.create_user(str_user, k_password, [(str_project, True)], path_root)
    proc, str_endpoint = sp_server.launch_server(
        path_root,
        map_extra_env={"WEB_AUTH_COOKIE_NAME": k_host_cookie,
                       "WEB_LOGIN_RATE_LIMIT_COUNT": "1000"},
        str_log_tag="sp-host-cookie")
    try:
        map_cookie, str_set_cookie = _browser_login(str_endpoint, str_user)
        assert str_set_cookie.startswith(k_host_cookie + "="), str_set_cookie
        for str_attr in ("Path=/", "HttpOnly", "Secure", "SameSite=Strict"):
            assert str_attr in str_set_cookie, str_set_cookie
        assert "Domain=" not in str_set_cookie, str_set_cookie
        res_ok = rq.get(f"{str_endpoint}/v1/auth/session", timeout=30, headers=map_cookie)
        assert res_ok.status_code == 200, res_ok.text
        # 旧名（无前缀）不再认证：opt-in 切换后必须重新登录，不接受两个名字并存。
        str_value = map_cookie["Cookie"].split("=", 1)[1]
        res_old = rq.get(f"{str_endpoint}/v1/auth/session", timeout=30,
                         headers={"Cookie": f"sp_web_session={str_value}"})
        assert res_old.status_code == 401, res_old.text
    finally:
        sp_server.terminate(proc)


@pytest.mark.parametrize("str_bad_name", ["__Host-", "__Host-" + "a" * 33, "__Host-bad-name"])
def test_invalid_cookie_name_is_refused_at_startup(tmp_path, str_bad_name):
    """非法名称（空前缀后缀/超长/非法字符）必须在启动期拒绝，不静默降级。"""
    path_root = tmp_path / "storage-bad-cookie"
    path_root.mkdir()
    map_env = dict(os.environ)
    map_env.update({"STORAGE_ROOT": str(path_root), "NODE_ID": "node-1",
                    "CLUSTER_NODES": "node-1", "LISTEN_ADDRESS": "127.0.0.1",
                    "PORT": str(sp_server.free_port()),
                    "LOG_PATH": str(tmp_path / "bad.log"),
                    "WEB_AUTH_COOKIE_NAME": str_bad_name})
    res = subprocess.run([str(sp_server.server_bin())], env=map_env, capture_output=True,
                         text=True, timeout=120)
    assert res.returncode != 0, res.stdout + res.stderr
    assert "WEB_AUTH_COOKIE_NAME" in (res.stdout + res.stderr), res.stdout + res.stderr

