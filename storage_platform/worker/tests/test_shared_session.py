"""任务面与数据面共用同一个会话来源。

这些用例走**真实 HTTP**：FakeStorageServer 的授权门默认关闭，用例显式打开它，
于是"旧会话过期 → 401 → 续期并重放"由真实授权校验证明，而不是只断言令牌属性。
"""

from __future__ import annotations

import threading
from typing import Optional

import pytest

from fake_server import FakeStorageServer
from sp_client.client import StorageClient
from sp_client.errors import SpSessionExpiredError
from sp_worker.session import SessionManager

k_project = "p" * 32


def _login_token(server: FakeStorageServer) -> str:
    """真实登录 + 绑定项目，返回会话令牌。"""
    client = StorageClient(server.endpoint, str_project=k_project)
    try:
        js_body = client.login("user", "password")
        client.select_project(k_project)
        return str(js_body["session_token"])
    finally:
        client.close()


def _make_manager(server: FakeStorageServer, str_token: str = "") -> SessionManager:
    return SessionManager(server.endpoint, str_token, k_project,
                          fn_login=lambda: _login_token(server))


# ================================================================ 会话对象语义


def test_refresh_without_login_callback_keeps_static_token():
    """未配置登录回调（静态 API Token 场景）：保持原行为，不做任何续期。"""
    manager = SessionManager("http://127.0.0.1:1", "static-token", k_project)
    assert manager.token() == "static-token"
    assert manager.refresh("static-token") == ""
    assert manager.token() == "static-token"


def test_refresh_failure_keeps_old_token_and_counts():
    """登录失败：保留旧令牌、返回空串（调用方保留 401 语义），且不递归刷新。"""
    def fn_login() -> str:
        raise RuntimeError("login boom")

    manager = SessionManager("http://127.0.0.1:1", "old-token", k_project,
                             fn_login=fn_login)
    assert manager.refresh("old-token") == ""
    assert manager.token() == "old-token"
    assert manager.n_refresh_failures == 1


def test_concurrent_refresh_logs_in_once(fake_server):
    """同一旧令牌的并发 401：只允许登录一次，其余线程等待后复用新令牌。"""
    fake_server.state.b_require_auth = True
    str_initial = _login_token(fake_server)
    n_before = fake_server.state.n_logins
    manager = _make_manager(fake_server, str_initial)
    fake_server.state.expire_sessions()
    v_tokens: list[str] = []
    barrier = threading.Barrier(8)

    def fn_worker() -> None:
        barrier.wait(timeout=30)
        v_tokens.append(manager.refresh(str_initial))

    v_threads = [threading.Thread(target=fn_worker) for _ in range(8)]
    for thread in v_threads:
        thread.start()
    for thread in v_threads:
        thread.join(timeout=30)

    assert fake_server.state.n_logins - n_before == 1, "并发 401 只允许登录一次"
    assert len(v_tokens) == 8 and all(v_tokens), v_tokens
    assert len(set(v_tokens)) == 1, v_tokens


def test_refresh_reuses_new_token_without_relogin(fake_server):
    """令牌已被别的请求换掉：拿着旧令牌来的请求直接复用，不再登录。"""
    fake_server.state.b_require_auth = True
    str_old = _login_token(fake_server)
    n_before = fake_server.state.n_logins
    manager = _make_manager(fake_server, str_old)
    str_new = manager.refresh(str_old)
    assert str_new and str_new != str_old
    assert fake_server.state.n_logins == n_before + 1
    assert manager.refresh(str_old) == str_new
    assert fake_server.state.n_logins == n_before + 1, "旧令牌已被换掉时不得重复登录"


# ================================================================ 数据面 401 重放


def test_storage_client_refreshes_and_replays_once(fake_server):
    """数据面 401：按失败请求使用的令牌续期，并带新令牌重放一次。"""
    fake_server.state.b_require_auth = True
    str_old = _login_token(fake_server)
    fake_server.state.expire_sessions()
    manager = _make_manager(fake_server, str_old)
    n_before = fake_server.state.n_logins
    client = StorageClient(fake_server.endpoint, str_old, str_project=k_project,
                           opt_token_provider=manager.token,
                           opt_token_refresher=manager.refresh)
    try:
        client.list_packages()
    finally:
        client.close()
    assert fake_server.state.n_logins == n_before + 1


def test_refresh_failure_does_not_loop(fake_server):
    """续期失败：保留 401，refresher 只被调用一次，不无限重试。"""
    fake_server.state.b_require_auth = True
    v_refresh: list = []

    def fn_refresh(opt_used_token) -> str:
        v_refresh.append(opt_used_token)
        return ""

    client = StorageClient(fake_server.endpoint, "stale-token", str_project=k_project,
                           opt_token_provider=lambda: "stale-token",
                           opt_token_refresher=fn_refresh)
    try:
        with pytest.raises(SpSessionExpiredError):
            client.list_packages()
    finally:
        client.close()
    assert v_refresh == ["stale-token"]


def test_current_token_provider_is_read_per_request(fake_server):
    """provider 每个请求现取：令牌换了以后无需重建客户端。"""
    fake_server.state.b_require_auth = True
    v_state = {"token": "stale-token"}
    client = StorageClient(fake_server.endpoint, "stale-token", str_project=k_project,
                           opt_token_provider=lambda: v_state["token"])
    try:
        with pytest.raises(SpSessionExpiredError):
            client.list_packages()
        v_state["token"] = _login_token(fake_server)
        client.list_packages()
    finally:
        client.close()


# ================================================================ 上传重放（正文重建）


def test_upload_part_replay_rebuilds_body(fake_server, tmp_path):
    """分片上传遇到 401：续期后重放必须重建请求体（服务端校验长度与 sha）。"""
    fake_server.state.b_require_auth = True
    str_old = _login_token(fake_server)
    manager = _make_manager(fake_server, str_old)
    fake_server.state.expire_sessions()
    fake_server.state.add_failure("PUT", r"/v1/uploads/[0-9a-f]{32}/parts/0", 401,
                                  n_times=1, opt_code="session_expired")
    path_file = tmp_path / "blob.bin"
    path_file.write_bytes(bytes(range(100)))
    client = StorageClient(fake_server.endpoint, str_old, str_project=k_project,
                           opt_token_provider=manager.token,
                           opt_token_refresher=manager.refresh,
                           path_state_dir=str(tmp_path / "state"))
    try:
        ref = client.upload_file(path_file, b_resume=False)
    finally:
        client.close()
    assert ref.n_size == 100
    v_parts = [n for (_str_upload, n) in fake_server.state.v_part_puts]
    assert v_parts == [0, 1], v_parts
