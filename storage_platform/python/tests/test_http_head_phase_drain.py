"""头部阶段早退（431 头过大 / 头格式错误 / Content-Length 非法）后的有界排空回归。

**缺陷现象**：服务端在**请求行/头部解析阶段**就拒绝（431/400/505）时，写出响应后直接
close。此时客户端通常还在写请求体（甚至还没写完请求头），套接字接收队列里留着未读
数据，内核在 close 时向对端发 RST；RST 会丢掉客户端尚未读走的响应，客户端于是看到
ConnectionResetError / 写正文被中断 / 响应体截断——即使服务端确实写出了 431/400。
这与正文阶段早拒答（401/403，已由 Transport::drainBeforeClose 修复）是同一族问题。

**修复判据**（逐条对应题面要求，本文件一次跑齐）：

1. 客户端分批写满整个正文期间**不出现写错误**：服务端在 close 之前先半关写再排空。
2. 响应按 Content-Length **完整**收到，状态码与错误码与头部阶段拒答一致。
3. 只发头、不发正文时，服务端在**有界时间**内释放连接：排空受同一组上界约束，
   不被 Slowloris 拖住。

覆盖：431（请求头超过 32 KiB）、头格式错误（缺少冒号的头行）、Content-Length 非法
（非整数）。三组各重复 30 轮，0 失败才是判据。

需要已编译的 storage-server；缺二进制时整模块跳过（与既有 HTTP 测试同约定）。
"""

from __future__ import annotations

import socket
import time
import uuid

import pytest
import requests

import sp_server
from early_close import (assert_rounds_clean, connect_plain, k_body_bytes,
                         k_bounded_close_seconds, k_repeat, k_socket_timeout_seconds,
                         read_body, read_head, round_problems, round_trip)
from raw_http import host_port

# 模块级 gate：缺二进制时跳过；SP_TEST_SERVER_BIN 配错或 SP_REQUIRE_SERVER_BIN=1
#   时为硬错误（语义见 sp_server.server_bin_or_skip）。
sp_server.server_bin_or_skip()

# 超过接入层 kMaxHeadBytes（32 KiB）且不含 "\r\n\r\n"：服务端在读完请求头之前就走 431。
k_oversized_head_bytes = 40 * 1024


@pytest.fixture(scope="module")
def head_phase_server(tmp_path_factory):
    """启动服务端：头部阶段的拒答发生在鉴权/路由之前，因此不需要项目与令牌。"""
    path_root = tmp_path_factory.mktemp("head-phase-drain")
    # 仍创建一个项目，确保引擎状态机处于正常可服务状态（引导必须先于服务启动）。
    sp_server.create_project(f"head-drain-{uuid.uuid4().hex[:8]}", path_root)
    proc, str_endpoint = sp_server.launch_server(
        path_root,
        map_extra_env={"RECEIVE_TIMEOUT_SECONDS": "60",
                       "IDLE_TIMEOUT_SECONDS": "60",
                       "SHUTDOWN_GRACE_SECONDS": "2"},
        str_log_tag="sp-head-phase-drain")
    try:
        yield {"endpoint": str_endpoint, "proc": proc, "root": path_root}
    finally:
        sp_server.terminate(proc)


def test_431_oversized_head_keeps_response_and_body_write(head_phase_server):
    """请求头超过 32 KiB → 431 早退：正文写满不被中断，431 响应完整收到（30 轮）。"""
    str_host, n_port = host_port(head_phase_server["endpoint"])
    # 不含 "\r\n\r\n" 的超长头：服务端只会因"头过大"提前退出，不会进入解析。
    by_head = (b"POST /v1/admin/projects HTTP/1.1\r\n"
               b"Host: t\r\n"
               b"Content-Length: " + str(k_body_bytes).encode("latin-1") + b"\r\n"
               b"X-Big: " + b"a" * k_oversized_head_bytes)
    by_body = b"x" * k_body_bytes
    v_failures = []
    for n_index in range(k_repeat):
        res = round_trip(lambda: connect_plain(str_host, n_port), by_head, by_body)
        v_failures += [f"#{n_index}: {str_problem}"
                       for str_problem in round_problems(res, 431, "request_too_large")]
    assert_rounds_clean(v_failures, "431（请求头过大）", 431)


def test_bad_head_format_keeps_response_and_body_write(head_phase_server):
    """头格式错误（缺少冒号的头行）→ 400 早退：同样的排空判据（30 轮）。"""
    str_host, n_port = host_port(head_phase_server["endpoint"])
    by_head = (b"POST /v1/admin/projects HTTP/1.1\r\n"
               b"Host: t\r\n"
               b"BadHeaderWithoutColon\r\n"
               b"Content-Length: " + str(k_body_bytes).encode("latin-1") + b"\r\n\r\n")
    by_body = b"x" * k_body_bytes
    v_failures = []
    for n_index in range(k_repeat):
        res = round_trip(lambda: connect_plain(str_host, n_port), by_head, by_body)
        v_failures += [f"#{n_index}: {str_problem}"
                       for str_problem in round_problems(res, 400, "invalid_request")]
    assert_rounds_clean(v_failures, "400（头格式错误）", 400)


def test_invalid_content_length_keeps_response_and_body_write(head_phase_server):
    """Content-Length 非法（非整数）→ 400 早退：同样的排空判据（30 轮）。"""
    str_host, n_port = host_port(head_phase_server["endpoint"])
    by_head = (b"POST /v1/admin/projects HTTP/1.1\r\n"
               b"Host: t\r\n"
               b"Content-Length: " + str(k_body_bytes).encode("latin-1") + b"x\r\n\r\n")
    by_body = b"x" * k_body_bytes
    v_failures = []
    for n_index in range(k_repeat):
        res = round_trip(lambda: connect_plain(str_host, n_port), by_head, by_body)
        v_failures += [f"#{n_index}: {str_problem}"
                       for str_problem in round_problems(res, 400, "invalid_request")]
    assert_rounds_clean(v_failures, "400（Content-Length 非法）", 400)


def _active_connections(str_endpoint: str) -> int:
    """从 /metrics 取当前活动连接数（回环来源免令牌）。"""
    res_metrics = requests.get(f"{str_endpoint}/metrics", timeout=10)
    assert res_metrics.status_code == 200, res_metrics.text
    for str_line in res_metrics.text.splitlines():
        if str_line.startswith("sp_active_connections "):
            return int(float(str_line.split(" ", 1)[1]))
    raise AssertionError("指标输出里没有 sp_active_connections")


def test_head_phase_drain_is_bounded_when_client_sends_no_body(head_phase_server):
    """客户端只发头不发正文：服务端必须在有界时间内松开连接（排空不得无限等待）。

    头部阶段的早退无法知道是否还有正文，因此排空**无条件**执行——这正是 Slowloris
    放大风险所在，必须由字节与时间两个上界兜住。判别点在服务端侧：读完响应后客户端
    仍持有连接且一个正文字节都不发，只看"客户端收到 EOF"无法区分"服务端已 close"与
    "服务端只是半关写"，因此用 /metrics 的 sp_active_connections 观察服务端何时真正
    释放连接。
    """
    str_host, n_port = host_port(head_phase_server["endpoint"])
    str_endpoint = head_phase_server["endpoint"]
    # 基线取三次的最小值：/metrics 请求本身也占一个活动连接，且瞬时连接只可能让采样
    # 偏大；取最小值才不会把"基线偏高"误判成"排空已释放"。
    n_baseline = min(_active_connections(str_endpoint) for _ in range(3))
    n_declared = 1 << 20  # 声明 1 MiB 正文，实际一字节不发
    by_head = (b"POST /v1/admin/projects HTTP/1.1\r\n"
               b"Host: t\r\n"
               b"BadHeaderWithoutColon\r\n"
               b"Content-Length: " + str(n_declared).encode("latin-1") + b"\r\n\r\n")
    tp_start = time.monotonic()
    with socket.create_connection((str_host, n_port),
                                  timeout=k_socket_timeout_seconds) as sock:
        sock.sendall(by_head)
        n_status, map_headers, by_rest = read_head(sock)
        assert n_status == 400, f"只发头也应得到 400，实际 {n_status}"
        assert map_headers.get("connection") == "close", (
            f"头部阶段早退响应应声明关闭：Connection={map_headers.get('connection')!r}")
        n_length = int(map_headers.get("content-length", "0"))
        by_response = read_body(sock, by_rest, n_length)
        assert len(by_response) == n_length, (
            f"响应体被截断：{len(by_response)}/{n_length} 字节")
        # 客户端继续持有连接、不发正文：服务端必须自己按预算松手。
        n_last = n_baseline + 1
        tp_deadline = tp_start + k_bounded_close_seconds
        while time.monotonic() < tp_deadline:
            n_last = _active_connections(str_endpoint)
            if n_last <= n_baseline:
                break
            time.sleep(0.1)
        d_elapsed = time.monotonic() - tp_start
        assert n_last <= n_baseline, (
            f"连接在 {k_bounded_close_seconds:.0f}s 内没有被服务端释放（活动连接 {n_last}，"
            f"基线 {n_baseline}）：排空没有时间上界")
        assert d_elapsed <= k_bounded_close_seconds, (
            f"释放耗时 {d_elapsed:.2f}s 超过有界预算 {k_bounded_close_seconds:.0f}s")
    # 服务端仍然健康：排空不得把连接线程卡死。
    res_health = requests.get(f"{str_endpoint}/health/ready", timeout=10)
    assert res_health.status_code == 200, res_health.text
