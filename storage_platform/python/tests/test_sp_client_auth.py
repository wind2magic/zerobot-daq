"""SDK 登录/登出调用语义（批次 5 §7.2，验收矩阵 B5-6.7-04）。

覆盖：login 遇 429/503 不做通用重试（只打一次）；logout 同样不重试；logout 无论
服务端结果如何都清除本地令牌——401 视为已完成，5xx/网络错误仍向调用方传播但本地
凭据同样清除。
"""

from __future__ import annotations

import pytest

from sp_client.errors import SpConcurrencyLimitError, SpUnavailableError


def test_login_does_not_retry_on_429(fake_server, make_client):
    """429 只尝试一次：凭据请求不得被退避放大成多次认证。"""

    client = make_client(fake_server)
    fake_server.state.add_failure("POST", r"^/v1/auth/login$", 429, n_times=10,
                                  opt_retry_after="0")
    with pytest.raises(SpConcurrencyLimitError):
        client.login("alice", "pw-12345678")
    v_logins = fake_server.state.find_requests("POST", r"^/v1/auth/login$")
    assert len(v_logins) == 1
    # 失败不保存新会话：令牌仍是构造时传入的旧值，不是任何 login 返回值。
    assert client.m_opt_token == "test-token"


def test_login_does_not_retry_on_503(fake_server, make_client):
    client = make_client(fake_server)
    fake_server.state.add_failure("POST", r"^/v1/auth/login$", 503, n_times=10)
    with pytest.raises(SpUnavailableError):
        client.login("alice", "pw-12345678")
    assert len(fake_server.state.find_requests("POST", r"^/v1/auth/login$")) == 1


def test_login_success_stores_session(fake_server, make_client):
    client = make_client(fake_server)
    js_body = client.login("alice", "pw-12345678")
    assert js_body["session_token"]
    assert client.m_opt_token == js_body["session_token"]
    assert client.m_transport.m_opt_token == js_body["session_token"]


def test_logout_does_not_retry_and_clears_local(fake_server, make_client):
    """logout 成功：不重试，且清除本地令牌与 transport Token。"""

    client = make_client(fake_server)
    client.login("alice", "pw-12345678")
    client.logout()
    assert client.m_opt_token is None
    assert client.m_transport.m_opt_token is None
    assert len(fake_server.state.find_requests("POST", r"^/v1/auth/logout$")) == 1


def test_logout_401_treated_as_done_and_clears_local(fake_server, make_client):
    """logout 收到 401（会话已失效）：视为登出完成，不抛异常，仍清除本地。"""

    client = make_client(fake_server)
    client.login("alice", "pw-12345678")
    fake_server.state.add_failure("POST", r"^/v1/auth/logout$", 401, n_times=10)
    client.logout()  # 不抛
    assert client.m_opt_token is None
    assert client.m_transport.m_opt_token is None
    assert len(fake_server.state.find_requests("POST", r"^/v1/auth/logout$")) == 1


def test_logout_5xx_propagates_but_clears_local(fake_server, make_client):
    """logout 遇到 503：错误仍传播，但本地凭据一律清除，不留下失效会话。"""

    client = make_client(fake_server)
    client.login("alice", "pw-12345678")
    fake_server.state.add_failure("POST", r"^/v1/auth/logout$", 503, n_times=10)
    with pytest.raises(SpUnavailableError):
        client.logout()
    assert client.m_opt_token is None
    assert client.m_transport.m_opt_token is None
    # 503 不重试：只打一次。
    assert len(fake_server.state.find_requests("POST", r"^/v1/auth/logout$")) == 1


def test_logout_no_session_still_clears(fake_server, make_client):
    """未登录（无令牌）时调用 logout：401 视为完成并保持本地为空。"""

    client = make_client(fake_server)
    client.logout()
    assert client.m_opt_token is None
