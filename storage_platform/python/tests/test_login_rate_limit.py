"""§8.3 登录限流的双维度行为（H2 回归）。

回归点：登录限流的 **IP 维度曾只写不读**——限流只按用户名判定，未认证请求可以
轮换用户名绕过 10 次/分钟的限制，并在状态机里留下永久键。本用例把上限压到
2/min，分别验证两个维度都能独立触发 429。
"""

from __future__ import annotations

import sys
from pathlib import Path

import pytest
import requests

k_tests_root = Path(__file__).resolve().parent
if str(k_tests_root) not in sys.path:
    sys.path.insert(0, str(k_tests_root))

import sp_server  # noqa: E402
from sp_server import launch_server, terminate  # noqa: E402

# 模块级 gate：缺二进制时跳过；SP_TEST_SERVER_BIN 配错或 SP_REQUIRE_SERVER_BIN=1
#   时为硬错误（语义见 sp_server.server_bin_or_skip）。
sp_server.server_bin_or_skip()


@pytest.fixture()
def limited_server(tmp_path_factory):
    """上限 2/min 的独立服务端（默认 10/min 太慢，且会与其它用例互相干扰）。"""
    path_root = tmp_path_factory.mktemp("rate-limit")
    proc, str_endpoint = launch_server(
        path_root,
        map_extra_env={"WEB_LOGIN_RATE_LIMIT": "2/min"},
        str_log_tag="sp-rate-limit",
    )
    yield str_endpoint
    terminate(proc)


def _login_once(str_endpoint: str, str_username: str) -> int:
    """一次注定失败的登录，返回状态码（用户不存在也计入维度）。"""
    res = requests.post(
        f"{str_endpoint}/v1/auth/login",
        timeout=30,
        json={"username": str_username, "password": "wrong-password-1", "client": "program"},
    )
    return res.status_code


def test_username_dimension_limits_repeated_failures(limited_server):
    """同一用户名连续失败达到上限 → 429。"""
    assert _login_once(limited_server, "same-user") == 401
    assert _login_once(limited_server, "same-user") == 401
    assert _login_once(limited_server, "same-user") == 429, "同一用户名的第 3 次尝试应被限流"


def test_ip_dimension_limits_across_usernames(limited_server):
    """用户名逐次变化（绕开用户名维度）时，IP 维度必须独立触发 429。"""
    assert _login_once(limited_server, "ip-u1") == 401
    assert _login_once(limited_server, "ip-u2") == 401
    assert _login_once(limited_server, "ip-u3") == 429, "同一来源的第 3 次尝试应被限流（IP 维度）"


def test_429_body_carries_error_code(limited_server):
    """429 是标准错误体（客户端按 code 判定），不是裸连接层拒绝。"""
    _login_once(limited_server, "shape-u1")
    _login_once(limited_server, "shape-u2")
    res = requests.post(
        f"{limited_server}/v1/auth/login",
        timeout=30,
        json={"username": "shape-u3", "password": "wrong-password-1", "client": "program"},
    )
    assert res.status_code == 429
    assert res.json().get("error", {}).get("code") == "rate_limited"


def test_concurrent_attempts_cannot_bypass_limit(limited_server):
    """并发爆破：8 个同时到达的失败登录，真正被处理的不能超过上限。

    回归点：限流曾经是 Leader 侧"先检查后递增"——并发请求会全部落在同一次
    递增之前而一起通过（8 个 401），限制形同虚设。现在自增与超限判定都在 apply
    内原子完成（超限不落盘），因此最多只有 limit 次被真正处理。
    """
    from concurrent.futures import ThreadPoolExecutor

    with ThreadPoolExecutor(max_workers=8) as executor:
        v_codes = list(executor.map(lambda _n: _login_once(limited_server, "race-user"),
                                    range(8)))
    n_handled = v_codes.count(401)
    assert n_handled <= 2, f"并发尝试绕过了 2/min 的限制：{v_codes}"
    assert n_handled + v_codes.count(429) == 8, f"出现 401/429 之外的响应：{v_codes}"
