"""§8.5 认证审计：登录/失败原因/锁定/限流/登出/CSRF 失败/越权/旧 Token 都要留痕。

审计写到 `AUDIT_LOG_PATH`（JSONL）。本用例只断言**事件与字段**，并确认审计里
不出现用户名原文、口令、Cookie 或 CSRF 值。
"""

from __future__ import annotations

import json
import os
import subprocess
import types
import uuid
from pathlib import Path

import pytest
import requests as rq

from tests import sp_server


# 模块级 gate：缺二进制时跳过；SP_TEST_SERVER_BIN 配错或 SP_REQUIRE_SERVER_BIN=1
#   时为硬错误（语义见 sp_server.server_bin_or_skip）。
sp_server.server_bin_or_skip()

k_password = "audit-test-password"


def _read_audit(path_audit: Path) -> list:
    if not path_audit.is_file():
        return []
    v_rows = []
    for str_line in path_audit.read_text(encoding="utf-8").splitlines():
        str_line = str_line.strip()
        if not str_line:
            continue
        try:
            v_rows.append(json.loads(str_line))
        except json.JSONDecodeError:
            continue
    return v_rows


def _events(v_rows: list, str_event: str) -> list:
    return [row for row in v_rows if row.get("event") == str_event]


@pytest.fixture(scope="module")
def server(tmp_path_factory):
    path_root = tmp_path_factory.mktemp("storage-audit")
    path_audit = path_root / "audit.jsonl"
    str_suffix = uuid.uuid4().hex[:8]
    str_project = sp_server.create_project(f"audit-{str_suffix}", path_root)
    str_user = f"audit-user-{str_suffix}"
    sp_server.create_user(str_user, k_password, [(str_project, True)], path_root)
    # 第二个账号：锁定用例会把第一个账号锁 15 分钟，浏览器/CSRF 场景必须用未被锁的账号。
    str_user2 = f"audit-user2-{str_suffix}"
    sp_server.create_user(str_user2, k_password, [(str_project, True)], path_root)
    str_user3 = f"audit-user3-{str_suffix}"
    sp_server.create_user(str_user3, k_password, [(str_project, True)], path_root)
    str_legacy = sp_server.create_project(f"audit-legacy-{str_suffix}", path_root)
    str_legacy_token = sp_server.issue_token(str_legacy, path_root, b_write=True)
    proc, str_endpoint = sp_server.launch_server(
        path_root,
        map_extra_env={"AUTH_LEGACY_TOKEN_MODE": "reject",
                       "AUDIT_LOG_PATH": str(path_audit),
                       "WEB_LOGIN_RATE_LIMIT_COUNT": "1000"},
        str_log_tag="sp-audit-server")
    try:
        yield types.SimpleNamespace(endpoint=str_endpoint, root=path_root, audit=path_audit,
                                    project=str_project, user=str_user, user2=str_user2,
                                    user3=str_user3,
                                    legacy=str_legacy_token)
    finally:
        sp_server.terminate(proc)


def _login(str_endpoint: str, str_username: str, str_password: str, str_client="program"):
    return rq.post(f"{str_endpoint}/v1/auth/login", timeout=60,
                   json={"username": str_username, "password": str_password,
                         "client": str_client})


def test_auth_events_are_audited(server):
    # 1) 登录成功
    res_ok = _login(server.endpoint, server.user, k_password)
    assert res_ok.status_code == 200, res_ok.text
    str_session = res_ok.json()["session_token"]
    hdr = {"Authorization": f"Bearer {str_session}"}

    # 2) 连续失败到锁定（第 6 次失败触发锁定，第 7 次才是 reason=locked）
    for _ in range(6):
        assert _login(server.endpoint, server.user, "wrong-password-999").status_code == 401
    assert _login(server.endpoint, server.user, "wrong-password-999").status_code == 401

    # 3) 登出
    assert rq.post(f"{server.endpoint}/v1/auth/logout", headers=hdr, json={},
                   timeout=30).status_code == 204

    # 4) 旧项目 Token（reject 模式）
    assert rq.get(f"{server.endpoint}/v1/packages", timeout=30,
                  headers={"Authorization": f"Bearer {server.legacy}"}).status_code == 401

    # 5) 用户绑定检查：传输请求不得使用其它用户的登录 Cookie
    res_browser = _login(server.endpoint, server.user2, k_password, str_client="browser")
    assert res_browser.status_code == 200, res_browser.text
    str_csrf = res_browser.json()["csrf_token"]
    hdr_cookie = {"Cookie": res_browser.headers["Set-Cookie"].split(";", 1)[0]}
    res_select = rq.post(f"{server.endpoint}/v1/auth/project", timeout=30,
                         headers={**hdr_cookie, "X-CSRF-Token": str_csrf},
                         json={"project_id": server.project})
    assert res_select.status_code == 200, res_select.text
    str_csrf = res_select.json().get("csrf_token", str_csrf)
    res_forbidden = rq.get(f"{server.endpoint}/v1/packages", timeout=30,
                           headers={**hdr_cookie, "X-Project-ID": server.project,
                                    "X-User-ID": "another-user"})
    assert res_forbidden.status_code == 403, res_forbidden.text

    # 6) CSRF 失败：带错误的 X-CSRF-Token 写请求
    res_csrf = rq.post(f"{server.endpoint}/v1/auth/project", timeout=30,
                       headers={**hdr_cookie, "X-CSRF-Token": "not-the-token"},
                       json={"project_id": server.project})
    assert res_csrf.status_code == 403, res_csrf.text

    v_rows = _read_audit(server.audit)
    assert v_rows, "审计未写入 AUDIT_LOG_PATH"

    v_login = _events(v_rows, "auth.login")
    assert any(row.get("result") == "ok" for row in v_login), v_login
    assert any(row.get("result") == "failure" for row in v_login), v_login
    v_failure = [row for row in v_login if row.get("result") == "failure"][0]
    assert v_failure.get("reason") == "bad_credentials", v_failure
    assert v_failure.get("username"), "失败审计缺少用户名指纹"
    assert v_failure.get("client") == "program"
    assert v_failure.get("request_id")
    assert v_failure.get("client_ip")
    assert v_failure.get("ts"), "审计缺少时间戳"

    v_locked = _events(v_rows, "auth.locked")
    assert v_locked and v_locked[0].get("reason") == "locked", v_locked

    v_logout = _events(v_rows, "auth.logout")
    assert v_logout and v_logout[0].get("result") == "ok", v_logout
    assert v_logout[0].get("session"), "登出审计缺少会话指纹"

    v_legacy = _events(v_rows, "auth.legacy_token")
    assert any(row.get("mode") == "reject" for row in v_legacy), v_legacy

    v_forbidden = _events(v_rows, "auth.forbidden")
    assert v_forbidden and v_forbidden[0].get("result") == "denied", v_forbidden

    v_csrf = _events(v_rows, "auth.csrf_failed")
    assert v_csrf and v_csrf[0].get("reason") == "mismatch", v_csrf

    # 审计绝不写用户名原文、口令、Cookie 或 CSRF 值。
    str_all = json.dumps(v_rows, ensure_ascii=False)
    assert server.user not in str_all, "审计泄漏了用户名原文"
    assert server.user2 not in str_all, "审计泄漏了用户名原文"
    assert k_password not in str_all, "审计泄漏了口令"
    assert "wrong-password-999" not in str_all, "审计泄漏了尝试的口令"
    assert "sp_web_session" not in str_all and "X-CSRF-Token" not in str_all


def test_ambiguous_credentials_and_offline_audit(server):
    """§8.5：Cookie 与程序会话身份不一致要留痕；离线引导操作写本地审计日志。"""
    res_browser = _login(server.endpoint, server.user2, k_password, str_client="browser")
    assert res_browser.status_code == 200, res_browser.text
    hdr_cookie = {"Cookie": res_browser.headers["Set-Cookie"].split(";", 1)[0]}
    res_prog = _login(server.endpoint, server.user3, k_password)
    assert res_prog.status_code == 200, res_prog.text
    str_prog = res_prog.json()["session_token"]

    res_amb = rq.get(f"{server.endpoint}/v1/auth/session", timeout=30,
                     headers={**hdr_cookie, "Authorization": f"Bearer {str_prog}"})
    assert res_amb.status_code == 401, res_amb.text
    assert res_amb.json()["error"]["code"] == "auth_ambiguous", res_amb.text

    v_rows = _read_audit(server.audit)
    v_amb = _events(v_rows, "auth.ambiguous")
    assert v_amb and v_amb[0].get("result") == "failure", v_amb
    assert v_amb[0].get("session"), "ambiguous 审计缺少会话指纹"

    v_select = _events(v_rows, "auth.project_select")
    assert any(row.get("result") == "ok" for row in v_select), v_select
    assert any(row.get("project_id") == server.project for row in v_select), v_select

    # 离线引导（bootstrap-*）写本地审计：操作名 + 参数 + 操作者（OS 用户）。
    v_offline = _read_audit(server.root / "bootstrap-audit.jsonl")
    assert v_offline, "离线引导未写本地审计"
    assert any(row.get("op") == "bootstrap-user" for row in v_offline), v_offline[:3]
    assert all(row.get("oper") for row in v_offline), "离线审计缺少操作者"
    assert all("exit_code" in row for row in v_offline), "离线审计缺少退出码"
    str_offline = json.dumps(v_offline, ensure_ascii=False)
    assert k_password not in str_offline, "离线审计泄漏了口令"


def test_bootstrap_token_audit_redacted(tmp_path):
    """bootstrap-token 审计日志不含明文令牌（--token 已废弃但不落盘）。"""
    str_plain = "plaintext_token_value_" + uuid.uuid4().hex
    path_root = tmp_path / "audit-redact"
    path_root.mkdir()
    res = subprocess.run(
        [str(sp_server.server_bin()), "bootstrap-token", "0" * 32,
         "--token", str_plain],
        env={**os.environ, "STORAGE_ROOT": str(path_root)},
        capture_output=True, text=True, timeout=120)
    # --token 硬失败，但审计仍要留痕且必须脱敏。
    assert res.returncode == 2, res.stderr
    path_audit = path_root / "bootstrap-audit.jsonl"
    assert path_audit.is_file(), "bootstrap 审计未写入"
    str_audit = path_audit.read_text(encoding="utf-8")
    assert str_plain not in str_audit, "审计泄漏了明文令牌"
    assert "[redacted]" in str_audit, str_audit
