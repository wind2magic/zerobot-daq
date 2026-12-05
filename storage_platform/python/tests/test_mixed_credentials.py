"""Cookie 与程序会话混合凭据的解析（批次 5 §6.2-04，开发设计 §3.2）。

判据：分别解析 Cookie 与 Bearer；有效 Cookie 优先；Cookie 无效（含过期）而程序会话有效
时用 Bearer 且不要求 CSRF；两者都有效且用户或原会话项目不同才 401 auth_ambiguous；
两者都无效时不接受会话凭据。

需要已编译的 storage-server；未满足时跳过。
"""

from __future__ import annotations

import uuid

import pytest
import requests as rq

import sp_server

sp_server.server_bin_or_skip()

k_password = "mixed-credential-password"


def _program_session(str_endpoint: str, str_username: str, str_project: str) -> dict:
    res = rq.post(f"{str_endpoint}/v1/auth/login", timeout=30,
                  json={"username": str_username, "password": k_password, "client": "program"})
    assert res.status_code == 200, res.text
    str_session = res.json()["session_token"]
    res_project = rq.post(f"{str_endpoint}/v1/auth/project", timeout=30,
                          headers={"Authorization": f"Bearer {str_session}"},
                          json={"project_id": str_project})
    assert res_project.status_code == 200, res_project.text
    return {"Authorization": f"Bearer {str_session}"}


def _browser_session(str_endpoint: str, str_username: str, str_project: str) -> tuple[dict, str]:
    res_login = rq.post(f"{str_endpoint}/v1/auth/login", timeout=30,
                        json={"username": str_username, "password": k_password,
                              "client": "browser"})
    assert res_login.status_code == 200, res_login.text
    map_cookie = {"Cookie": res_login.headers["Set-Cookie"].split(";", 1)[0]}
    str_csrf = res_login.json()["csrf_token"]
    res_select = rq.post(f"{str_endpoint}/v1/auth/project", timeout=30,
                         headers={**map_cookie, "X-CSRF-Token": str_csrf},
                         json={"project_id": str_project})
    assert res_select.status_code == 200, res_select.text
    return map_cookie, res_select.json().get("csrf_token", str_csrf)


@pytest.fixture(scope="module")
def server(tmp_path_factory):
    path_root = tmp_path_factory.mktemp("storage-mixed-cred")
    str_suffix = uuid.uuid4().hex[:8]
    str_proj_a = sp_server.create_project(f"mixed-a-{str_suffix}", path_root)
    str_proj_b = sp_server.create_project(f"mixed-b-{str_suffix}", path_root)
    str_user_a = f"mixed-a-{str_suffix}"
    str_user_b = f"mixed-b-{str_suffix}"
    sp_server.create_user(str_user_a, k_password, [(str_proj_a, True)], path_root)
    sp_server.create_user(str_user_b, k_password, [(str_proj_b, True)], path_root)
    proc, str_endpoint = sp_server.launch_server(
        path_root,
        map_extra_env={"AUTH_LEGACY_TOKEN_MODE": "reject", "WEB_LOGIN_RATE_LIMIT_COUNT": "1000"},
        str_log_tag="sp-mixed-cred")
    yield {"endpoint": str_endpoint, "project": str_proj_a, "project_b": str_proj_b,
           "user_a": str_user_a, "user_b": str_user_b}
    sp_server.terminate(proc)


def test_stale_cookie_falls_back_to_program_session(server):
    """Cookie 失效（未知会话）而程序会话有效：必须用 Bearer，不再整体 401。"""
    h_program = _program_session(server["endpoint"], server["user_a"], server["project"])
    res = rq.get(f"{server['endpoint']}/v1/packages", timeout=30,
                 headers={**h_program, "Cookie": "sp_web_session=deadbeefdeadbeef"})
    assert res.status_code == 200, res.text


def test_valid_cookie_with_valid_program_session_uses_cookie(server):
    """两者都有效且身份/项目一致：无歧义，走 Cookie（写请求仍需 CSRF）。"""
    h_program = _program_session(server["endpoint"], server["user_a"], server["project"])
    map_cookie, _ = _browser_session(server["endpoint"], server["user_a"], server["project"])
    res_get = rq.get(f"{server['endpoint']}/v1/packages", timeout=30,
                     headers={**h_program, **map_cookie})
    assert res_get.status_code == 200, res_get.text
    res_post = rq.post(f"{server['endpoint']}/v1/packages", timeout=30,
                       headers={**h_program, **map_cookie, "Idempotency-Key": uuid.uuid4().hex},
                       json={})
    assert res_post.status_code == 403, res_post.text
    assert res_post.json()["error"]["code"] == "csrf_failed", res_post.text


def test_ambiguous_credentials_are_rejected(server):
    """两个有效凭据属于不同用户：401 auth_ambiguous（不能静默择一）。"""
    h_program = _program_session(server["endpoint"], server["user_b"], server["project_b"])
    map_cookie, _ = _browser_session(server["endpoint"], server["user_a"], server["project"])
    res = rq.get(f"{server['endpoint']}/v1/packages", timeout=30,
                 headers={**h_program, **map_cookie})
    assert res.status_code == 401, res.text
    assert res.json()["error"]["code"] == "auth_ambiguous", res.text


def test_both_credentials_invalid_is_unauthorized(server):
    """两条凭据都无效：401 unauthorized（reject 模式下不接受旧 Token 回退）。"""
    res = rq.get(f"{server['endpoint']}/v1/packages", timeout=30,
                 headers={"Cookie": "sp_web_session=deadbeefdeadbeef",
                          "Authorization": "Bearer " + "ab" * 32})
    assert res.status_code == 401, res.text
    assert res.json()["error"]["code"] == "unauthorized", res.text

