"""审计日志的用户名指纹必须不可逆（code-review-remediation-plan §3.14）。

回归点：`shortFingerprint(normalizeUsername(...))` 只截取前 8 个字符，**没有哈希**。
8 字符以内的用户名（或用户误把口令填进用户名框时的口令前 8 位）被原样写进
`auth.login` / `auth.locked` / `auth.rate_limited` 审计，违反设计文档 §8.5 与
AGENTS.md「令牌/口令不得出现在日志」。

本用例只断言**日志内容**：
- 审计行不得含用户名原文的任何前缀（短名整体、长名的 8 字符前缀）；
- 指纹必须稳定：同一用户名两次登录得到同一指纹；
- 指纹必须是 8 位小写十六进制（不可逆短标识），而非用户名片段。
"""

from __future__ import annotations

import json
import types
import uuid
from pathlib import Path

import pytest
import requests as rq

import sp_server


# 模块级 gate：缺二进制时跳过；SP_TEST_SERVER_BIN 配错或 SP_REQUIRE_SERVER_BIN=1
#   时为硬错误（语义见 sp_server.server_bin_or_skip）。
sp_server.server_bin_or_skip()

k_password = "audit-fingerprint-password-1"
# 短用户名（≤ 8 字符）：旧实现会把整串写进审计。含非十六进制字符（'p'/'w'），
# 因此它不可能偶然出现在任何 sha256/request-id 摘要里，断言不依赖运气。
k_short_name = "pw12345"
# 长用户名：旧实现只泄漏前 8 字符（"audit-na"）。
k_long_name = "audit-name-long-1"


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


def _login(str_endpoint: str, str_username: str, str_password: str) -> rq.Response:
    return rq.post(f"{str_endpoint}/v1/auth/login", timeout=60,
                   json={"username": str_username, "password": str_password,
                         "client": "program"})


def _is_short_digest(str_value) -> bool:
    return (isinstance(str_value, str) and len(str_value) == 8 and
            all(cChar in "0123456789abcdef" for cChar in str_value))


def _new_rows(path_audit: Path, n_offset: int) -> list:
    """只取调用方记录偏移之后新写入的审计行，避免用例之间互相干扰。"""
    return _read_audit(path_audit)[n_offset:]


@pytest.fixture(scope="module")
def server(tmp_path_factory):
    path_root = tmp_path_factory.mktemp("storage-audit-fingerprint")
    path_audit = path_root / "audit.jsonl"
    str_suffix = uuid.uuid4().hex[:8]
    str_project = sp_server.create_project(f"fp-{str_suffix}", path_root)
    # 短名账号：覆盖成功登录审计（成功路径同样写用户名指纹）。
    str_short_user = "s3cret1"
    sp_server.create_user(str_short_user, k_password, [(str_project, True)], path_root)
    # 锁定用例的账号（连续失败 6 次触发锁定）。
    str_lock_user = "lockme-1"
    sp_server.create_user(str_lock_user, k_password, [(str_project, True)], path_root)
    proc, str_endpoint = sp_server.launch_server(
        path_root,
        map_extra_env={"AUTH_LEGACY_TOKEN_MODE": "reject",
                       "AUDIT_LOG_PATH": str(path_audit),
                       # 抬高端口以免锁定用例的 6 次失败撞上 IP 维度限流。
                       "WEB_LOGIN_RATE_LIMIT_COUNT": "1000"},
        str_log_tag="sp-audit-fingerprint-server")
    try:
        yield types.SimpleNamespace(endpoint=str_endpoint, root=path_root, audit=path_audit,
                                    project=str_project, short_user=str_short_user,
                                    lock_user=str_lock_user)
    finally:
        sp_server.terminate(proc)


def test_failed_login_audit_does_not_leak_username_prefix(server):
    """失败登录的审计不得含用户名原文；短名与长名的 8 字符前缀都不能出现。"""
    n_offset = len(_read_audit(server.audit))
    assert _login(server.endpoint, k_short_name, "wrong-password-999").status_code == 401
    assert _login(server.endpoint, k_long_name, "wrong-password-999").status_code == 401

    v_rows = _new_rows(server.audit, n_offset)
    v_failure = [row for row in v_rows
                 if row.get("event") == "auth.login" and row.get("result") == "failure"]
    assert len(v_failure) == 2, v_failure

    str_all = json.dumps(v_rows, ensure_ascii=False)
    # 短名整串是旧实现直接写入的内容；长名前 8 字符同理。
    assert k_short_name not in str_all, "审计泄漏了 8 字符以内的用户名原文"
    assert k_long_name[:8] not in str_all, "审计泄漏了用户名原文的 8 字符前缀"
    assert k_long_name not in str_all, "审计泄漏了用户名原文"

    for row in v_failure:
        assert _is_short_digest(row.get("username")), (
            f"用户名指纹应为 8 位小写十六进制摘要，实际: {row.get('username')!r}")
        assert row.get("reason") == "bad_credentials", row


def test_username_fingerprint_is_stable(server):
    """同一用户名两次失败登录得到同一指纹；不同用户名得到不同指纹。"""
    n_offset = len(_read_audit(server.audit))
    assert _login(server.endpoint, k_long_name, "wrong-password-999").status_code == 401
    assert _login(server.endpoint, k_long_name, "wrong-password-999").status_code == 401
    assert _login(server.endpoint, k_short_name, "wrong-password-999").status_code == 401

    v_failure = [row for row in _new_rows(server.audit, n_offset)
                 if row.get("event") == "auth.login" and row.get("result") == "failure"]
    assert len(v_failure) == 3, v_failure
    v_fp = [row.get("username") for row in v_failure]
    assert all(_is_short_digest(str_fp) for str_fp in v_fp), v_fp
    assert v_fp[0] == v_fp[1], f"同一用户名的指纹必须稳定: {v_fp}"
    assert v_fp[2] != v_fp[0], f"不同用户名不应得到同一指纹: {v_fp}"


def test_success_login_audit_does_not_leak_short_username(server):
    """成功登录审计（auth.login ok）同样只写指纹，不写短用户名原文。"""
    n_offset = len(_read_audit(server.audit))
    res_login = _login(server.endpoint, server.short_user, k_password)
    assert res_login.status_code == 200, res_login.text

    v_ok = [row for row in _new_rows(server.audit, n_offset)
            if row.get("event") == "auth.login" and row.get("result") == "ok"]
    assert v_ok, "成功登录未写审计"
    str_all = json.dumps(v_ok, ensure_ascii=False)
    assert server.short_user not in str_all, "成功登录审计泄漏了短用户名原文"
    assert _is_short_digest(v_ok[0].get("username")), v_ok[0]


def test_locked_audit_does_not_leak_username_prefix(server):
    """auth.locked 审计（与失败审计共用指纹字段）不得泄漏用户名前缀。"""
    n_offset = len(_read_audit(server.audit))
    # 连续失败 6 次触发锁定，第 7 次得到 reason=locked。
    for _ in range(6):
        assert _login(server.endpoint, server.lock_user, "wrong-password-999").status_code == 401
    assert _login(server.endpoint, server.lock_user, "wrong-password-999").status_code == 401

    v_rows = _new_rows(server.audit, n_offset)
    v_locked = [row for row in v_rows if row.get("event") == "auth.locked"]
    assert v_locked, "未写入 auth.locked 审计"
    str_all = json.dumps(v_rows, ensure_ascii=False)
    assert server.lock_user not in str_all, "auth.locked 审计泄漏了用户名原文"
    assert server.lock_user[:8] not in str_all, "auth.locked 审计泄漏了用户名前缀"
    for row in v_locked:
        assert _is_short_digest(row.get("username")), (
            f"auth.locked 的用户名指纹应为 8 位小写十六进制摘要: {row.get('username')!r}")


@pytest.fixture(scope="module")
def rate_limited_server(tmp_path_factory):
    """1 次/分钟的独立服务端：第 2 次尝试必然得到 429（IP 维度）。"""
    path_root = tmp_path_factory.mktemp("storage-audit-rate-limited")
    path_audit = path_root / "audit.jsonl"
    proc, str_endpoint = sp_server.launch_server(
        path_root,
        map_extra_env={"AUDIT_LOG_PATH": str(path_audit),
                       "WEB_LOGIN_RATE_LIMIT": "1/min"},
        str_log_tag="sp-audit-rate-limited-server")
    try:
        yield types.SimpleNamespace(endpoint=str_endpoint, audit=path_audit)
    finally:
        sp_server.terminate(proc)


def test_rate_limited_audit_does_not_leak_username_prefix(rate_limited_server):
    """auth.rate_limited 审计不得泄漏用户名前缀（用户名换用短串）。"""
    assert _login(rate_limited_server.endpoint, k_short_name,
                  "wrong-password-999").status_code == 401
    res_limited = _login(rate_limited_server.endpoint, "rluser-2", "wrong-password-999")
    assert res_limited.status_code == 429, res_limited.text

    v_rows = _read_audit(rate_limited_server.audit)
    v_limited = [row for row in v_rows if row.get("event") == "auth.rate_limited"]
    assert v_limited, "未写入 auth.rate_limited 审计"
    str_all = json.dumps(v_rows, ensure_ascii=False)
    assert k_short_name not in str_all, "auth.rate_limited 审计泄漏了短用户名原文"
    assert "rluser-2" not in str_all, "auth.rate_limited 审计泄漏了短用户名原文"
    for row in v_limited:
        assert _is_short_digest(row.get("username")), (
            f"auth.rate_limited 的用户名指纹应为 8 位小写十六进制摘要: {row.get('username')!r}")
