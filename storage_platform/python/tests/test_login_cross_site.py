"""登录接口的跨站请求防护（code-review-remediation-plan §3.15）。

回归点：登录不要求 CSRF、Origin 或 Content-Type。攻击页可用 `enctype="text/plain"`
的表单构造出恰好合法的 JSON 正文（表单字段名/值拼成 JSON），把受害者登录进攻击者
账号；此后受害者上传的采集数据进入攻击者的项目。本用例断言：

- Content-Type 不是 application/json（text/plain、表单编码或缺失）一律 4xx；
- `Sec-Fetch-Site: cross-site` 一律 4xx；
- Origin 既不在 CORS 白名单、又不与请求自身同源时一律 4xx；
- 正文是合法 JSON 的 text/plain 攻击请求既不得建立会话，也不得下发会话 Cookie；
- 合法请求（JSON Content-Type + 无 Origin / 白名单 Origin / 同源 Origin）必须成功。

需要已编译的 storage-server；缺二进制时跳过（语义同其它集成用例）。
"""

from __future__ import annotations

import http.client
import json
import types
import uuid
from pathlib import Path
from urllib.parse import urlsplit

import pytest
import requests

import sp_server


# 模块级 gate：缺二进制时跳过；SP_TEST_SERVER_BIN 配错或 SP_REQUIRE_SERVER_BIN=1
#   时为硬错误（语义见 sp_server.server_bin_or_skip）。
sp_server.server_bin_or_skip()

k_password = "cross-site-login-password-1"
k_allowed_origin = "https://ui.example.com"
k_cookie_name = "sp_web_session"


@pytest.fixture(scope="module")
def server(tmp_path_factory):
    """CORS 白名单 + 一个账号；限流抬高以免与其它用例互相干扰。"""
    path_root = tmp_path_factory.mktemp("storage-cross-site-login")
    str_suffix = uuid.uuid4().hex[:8]
    str_project = sp_server.create_project(f"xsrf-{str_suffix}", path_root)
    str_user = f"xsrfuser-{str_suffix}"
    sp_server.create_user(str_user, k_password, [(str_project, True)], path_root)
    proc, str_endpoint = sp_server.launch_server(
        path_root,
        map_extra_env={"CORS_ALLOWED_ORIGIN": k_allowed_origin,
                       "WEB_LOGIN_RATE_LIMIT_COUNT": "1000"},
        str_log_tag="sp-cross-site-login-server")
    try:
        yield types.SimpleNamespace(endpoint=str_endpoint, root=path_root,
                                    project=str_project, user=str_user)
    finally:
        sp_server.terminate(proc)


def _valid_body(str_username: str, str_client: str = "browser") -> str:
    return json.dumps({"username": str_username, "password": k_password,
                       "client": str_client})


def _attack_form_body(str_username: str) -> str:
    """攻击页 `enctype="text/plain"` 表单实际产生的正文（含尾部 CRLF）。

    表单字段名带 JSON 前缀、值带 JSON 后缀，浏览器把 `name=value` 用 `=` 连接、
    行末补 CRLF；这样拼出的正文恰好是合法 JSON（JSON 允许首尾空白）。
    """
    return (f'{{"username":"{str_username}","password":"{k_password}",'
            f'"client":"browser","z":"="}}\r\n')


def _raw_post(server, str_body: str, map_headers: dict) -> tuple[int, dict, str]:
    """按给定头部原样发送请求（requests 无法省略/伪造部分头部）。"""
    v_url = urlsplit(server.endpoint)
    conn = http.client.HTTPConnection(v_url.hostname, v_url.port, timeout=30)
    try:
        conn.request("POST", "/v1/auth/login", body=str_body.encode(),
                     headers={"Content-Length": str(len(str_body.encode())), **map_headers})
        res = conn.getresponse()
        str_text = res.read().decode(errors="replace")
        return res.status, dict(res.getheaders()), str_text
    finally:
        conn.close()


def _assert_rejected(server, res_status: int, map_headers: dict, str_text: str,
                     v_allowed_statuses: tuple):
    assert res_status in v_allowed_statuses, (res_status, str_text)
    assert 400 <= res_status < 500, (res_status, str_text)
    return json.loads(str_text)


def test_login_rejects_text_plain_content_type(server):
    """正文是合法 JSON 的 `Content-Type: text/plain` 登录必须被拒（§3.15 的复现形态）。"""
    str_body = _attack_form_body(server.user)
    # 先确认正文本身是合法 JSON——被拒的原因是 Content-Type，而不是 JSON 解析失败。
    assert json.loads(str_body)["username"] == server.user
    n_status, map_headers, str_text = _raw_post(
        server, str_body,
        {"Content-Type": "text/plain", "Origin": "https://evil.example",
         "Sec-Fetch-Site": "cross-site"})
    js_error = _assert_rejected(server, n_status, map_headers, str_text, (400,))
    assert js_error["error"]["code"] == "invalid_request", js_error
    # 被拒的请求绝不能建立会话：既无会话正文，也不下发会话 Cookie。
    assert k_cookie_name not in str(map_headers.get("Set-Cookie", "")), map_headers


def test_login_rejects_form_urlencoded_content_type(server):
    """表单默认编码 application/x-www-form-urlencoded 同样被拒。"""
    str_body = (_attack_form_body(server.user).rstrip("\r\n") + "&x=y")
    n_status, map_headers, str_text = _raw_post(
        server, str_body,
        {"Content-Type": "application/x-www-form-urlencoded",
         "Origin": "https://evil.example"})
    js_error = _assert_rejected(server, n_status, map_headers, str_text, (400,))
    assert js_error["error"]["code"] == "invalid_request", js_error
    assert k_cookie_name not in str(map_headers.get("Set-Cookie", "")), map_headers


def test_login_rejects_missing_content_type(server):
    """缺少 Content-Type 的登录请求同样被拒（默认按表单处理，不可能是 JSON 语义）。"""
    n_status, map_headers, str_text = _raw_post(server, _valid_body(server.user), {})
    js_error = _assert_rejected(server, n_status, map_headers, str_text, (400,))
    assert js_error["error"]["code"] == "invalid_request", js_error
    assert k_cookie_name not in str(map_headers.get("Set-Cookie", "")), map_headers


def test_login_allows_json_with_charset(server):
    """`application/json; charset=utf-8` 是同一媒体类型的参数形式，必须放行。"""
    res = requests.post(f"{server.endpoint}/v1/auth/login", timeout=30,
                        data=_valid_body(server.user, "program"),
                        headers={"Content-Type": "application/json; charset=utf-8"})
    assert res.status_code == 200, res.text
    assert res.json().get("session_token")


def test_login_rejects_cross_site_sec_fetch_site(server):
    """`Sec-Fetch-Site: cross-site` 即使 Content-Type 正确也必须被拒。"""
    n_status, map_headers, str_text = _raw_post(
        server, _valid_body(server.user),
        {"Content-Type": "application/json", "Sec-Fetch-Site": "cross-site",
         "Origin": "https://evil.example"})
    js_error = _assert_rejected(server, n_status, map_headers, str_text, (403,))
    assert js_error["error"]["code"] == "forbidden", js_error
    assert k_cookie_name not in str(map_headers.get("Set-Cookie", "")), map_headers


def test_login_rejects_origin_outside_whitelist(server):
    """不在 CORS 白名单内的 Origin 被拒（不依赖 Sec-Fetch-Site）。"""
    n_status, map_headers, str_text = _raw_post(
        server, _valid_body(server.user),
        {"Content-Type": "application/json", "Origin": "https://evil.example"})
    js_error = _assert_rejected(server, n_status, map_headers, str_text, (403,))
    assert js_error["error"]["code"] == "forbidden", js_error
    assert k_cookie_name not in str(map_headers.get("Set-Cookie", "")), map_headers


def test_login_rejects_cross_site_form_attack(server):
    """完整攻击形态：text/plain 表单 + 跨站 Origin + cross-site，登录不得发生。"""
    str_body = _attack_form_body(server.user)
    n_status, map_headers, str_text = _raw_post(
        server, str_body,
        {"Content-Type": "text/plain", "Origin": "https://attacker.example",
         "Sec-Fetch-Site": "cross-site", "Sec-Fetch-Mode": "navigate",
         "Sec-Fetch-Dest": "document"})
    assert 400 <= n_status < 500, (n_status, str_text)
    # 受害者的浏览器不应拿到会话 Cookie（getheaders 的键大小写由实现决定，统一查遍）。
    for str_name, str_value in map_headers.items():
        if str_name.lower() == "set-cookie":
            assert k_cookie_name not in str_value, map_headers


def test_login_allows_program_client_without_origin(server):
    """无 Origin 头是非浏览器客户端与部分同源请求的正常形态，必须放行。"""
    res = requests.post(f"{server.endpoint}/v1/auth/login", timeout=30,
                        json={"username": server.user, "password": k_password,
                              "client": "program"})
    assert res.status_code == 200, res.text
    assert res.json().get("session_token")


def test_login_allows_whitelisted_origin(server):
    """白名单内的 Origin（跨域部署的 UI）正常登录。"""
    n_status, map_headers, str_text = _raw_post(
        server, _valid_body(server.user, "program"),
        {"Content-Type": "application/json", "Origin": k_allowed_origin,
         "Sec-Fetch-Site": "cross-site"})
    assert n_status == 200, (n_status, str_text)
    assert json.loads(str_text).get("session_token"), str_text


def test_login_allows_same_origin_with_origin_header(server):
    """同源请求携带 Origin（浏览器对同源 POST 也会发送）必须放行。

    生产同源反代下浏览器登录正是这一形态：Origin 与 Host 相同、且通常不在
    CORS 白名单（同源部署无需配置 CORS）。
    """
    v_url = urlsplit(server.endpoint)
    str_origin = f"http://{v_url.hostname}:{v_url.port}"
    n_status, map_headers, str_text = _raw_post(
        server, _valid_body(server.user, "browser"),
        {"Content-Type": "application/json", "Origin": str_origin,
         "Sec-Fetch-Site": "same-origin"})
    assert n_status == 200, (n_status, str_text)
    # browser 客户端下发会话 Cookie（HttpOnly/SameSite=Strict 语义保持）。
    str_set_cookie = " ".join(str_value for str_name, str_value in map_headers.items()
                              if str_name.lower() == "set-cookie")
    assert k_cookie_name in str_set_cookie, map_headers
    assert "SameSite=Strict" in str_set_cookie, map_headers
