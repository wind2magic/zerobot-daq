"""TLS 连接上的早拒答（401/403）与头部阶段早退（431/400）后的有界排空回归。

**缺陷现象**：TLS 侧 Transport::drainBeforeClose 在修复前是空实现。早拒答（鉴权在读
正文之前就失败）或头部阶段早退时，服务端写完响应即 close：既没有发 close_notify，也
没有排空对端仍在写的正文记录。内核接收队列里仍有未读数据时 close 会向对端发 RST，
RST 丢掉客户端尚未读走的响应——与明文侧的缺陷同源，只是多了一层 TLS 记录。

**修复判据**（逐条对应题面要求，本文件一次跑齐）：

1. TLS 早拒答（401 未知令牌 / 403 非管理员会话）+ 客户端继续写 48 KiB 正文：正文写入
   不被中断，响应按 Content-Length 完整收到（各 30 轮，0 失败）。
2. TLS 头部阶段早退（431 头过大）+ 继续写正文：同样的排空判据（30 轮）。
3. 正常 TLS 请求的收尾语义不变：正文完整读取的 keep-alive 连接可复用；Connection: close
   的正常请求不被排空拖住（响应到 EOF 远小于排空预算）。
4. 只发头不发正文时，TLS 连接在**有界时间**内被服务端释放（排空受同一组上界约束）。

TLS 排空的状态机：非阻塞 fd 上 SSL_shutdown 发 close_notify（WANT_READ/WRITE 按绝对
截止 poll），随后在 SSL_SENT_SHUTDOWN 之后继续 SSL_read，在有界字节/时间预算内丢弃
对端正文；ZERO_RETURN 视为对端 close_notify，其它 SSL 错误只记录并退出排空。

需要已编译的 storage-server 与 openssl 命令行；缺二进制时整模块跳过。
"""

from __future__ import annotations

import socket
import subprocess
import time
import uuid
from pathlib import Path

import pytest
import requests

import sp_server
from early_close import (assert_rounds_clean, connect_tls, head, k_body_bytes,
                         k_bounded_close_seconds, k_repeat, k_socket_timeout_seconds,
                         read_body, read_head, round_problems, round_trip)
from raw_http import host_port

sp_server.server_bin_or_skip()

k_user_password = "tls-early-reject-password"
k_oversized_head_bytes = 40 * 1024


def _make_self_signed(path_dir: Path) -> tuple[Path, Path]:
    path_cert = path_dir / "cert.pem"
    path_key = path_dir / "key.pem"
    subprocess.run(
        ["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes",
         "-keyout", str(path_key), "-out", str(path_cert), "-days", "2",
         "-subj", "/CN=127.0.0.1"],
        check=True, capture_output=True)
    return path_cert, path_key


@pytest.fixture(scope="module")
def tls_drain_server(tmp_path_factory):
    """TLS 服务端：可写项目令牌 + 非管理员用户（403 用）。引导必须先于服务启动。"""
    path_root = tmp_path_factory.mktemp("tls-early-reject-drain")
    path_cert, path_key = _make_self_signed(path_root)
    str_suffix = uuid.uuid4().hex[:8]
    str_project = sp_server.create_project(f"tls-drain-{str_suffix}", path_root)
    str_legacy_token = sp_server.issue_token(str_project, path_root, b_write=True)
    str_user = f"tls-drain-{str_suffix}"
    sp_server.create_user(str_user, k_user_password, [(str_project, True)], path_root,
                          b_admin=False)
    proc, str_endpoint = sp_server.launch_server(
        path_root,
        map_extra_env={"TLS_CERT": str(path_cert), "TLS_KEY": str(path_key),
                       "RECEIVE_TIMEOUT_SECONDS": "60",
                       "IDLE_TIMEOUT_SECONDS": "60",
                       "SHUTDOWN_GRACE_SECONDS": "2"},
        str_log_tag="sp-tls-early-reject-drain", b_tls=True)
    try:
        res_login = requests.post(f"{str_endpoint}/v1/auth/login", timeout=30, verify=False,
                                  json={"username": str_user, "password": k_user_password,
                                        "client": "program"})
        assert res_login.status_code == 200, res_login.text
        yield {"endpoint": str_endpoint, "proc": proc, "root": path_root,
               "legacy_token": str_legacy_token,
               "session_token": res_login.json()["session_token"]}
    finally:
        sp_server.terminate(proc)


def test_tls_401_unknown_token_keeps_response_and_body_write(tls_drain_server):
    """TLS 未知令牌 → 401 早拒答：正文写满不被中断，响应完整收到（30 轮）。"""
    str_host, n_port = host_port(tls_drain_server["endpoint"])
    by_head = head("/v1/admin/projects", {"Authorization": "Bearer unknown-token"},
                   k_body_bytes)
    by_body = b"x" * k_body_bytes
    v_failures = []
    for n_index in range(k_repeat):
        res = round_trip(lambda: connect_tls(str_host, n_port), by_head, by_body)
        v_failures += [f"#{n_index}: {str_problem}"
                       for str_problem in round_problems(res, 401, "unauthorized")]
    assert_rounds_clean(v_failures, "TLS 401（未知令牌）", 401)


def test_tls_403_non_admin_session_keeps_response_and_body_write(tls_drain_server):
    """TLS 非管理员会话 → 403 早拒答：同一条 TLS 排空路径（30 轮）。"""
    str_host, n_port = host_port(tls_drain_server["endpoint"])
    by_head = head("/v1/admin/projects",
                   {"Authorization": f"Bearer {tls_drain_server['session_token']}"},
                   k_body_bytes)
    by_body = b"x" * k_body_bytes
    v_failures = []
    for n_index in range(k_repeat):
        res = round_trip(lambda: connect_tls(str_host, n_port), by_head, by_body)
        v_failures += [f"#{n_index}: {str_problem}"
                       for str_problem in round_problems(res, 403, "forbidden")]
    assert_rounds_clean(v_failures, "TLS 403（非管理员会话）", 403)


def test_tls_431_oversized_head_keeps_response_and_body_write(tls_drain_server):
    """TLS 请求头超过 32 KiB → 431 早退：TLS 上的头部阶段早退同样走有界排空（30 轮）。"""
    str_host, n_port = host_port(tls_drain_server["endpoint"])
    by_head = (b"POST /v1/admin/projects HTTP/1.1\r\n"
               b"Host: t\r\n"
               b"Content-Length: " + str(k_body_bytes).encode("latin-1") + b"\r\n"
               b"X-Big: " + b"a" * k_oversized_head_bytes)
    by_body = b"x" * k_body_bytes
    v_failures = []
    for n_index in range(k_repeat):
        res = round_trip(lambda: connect_tls(str_host, n_port), by_head, by_body)
        v_failures += [f"#{n_index}: {str_problem}"
                       for str_problem in round_problems(res, 431, "request_too_large")]
    assert_rounds_clean(v_failures, "TLS 431（请求头过大）", 431)


def test_tls_complete_body_keeps_connection_reusable(tls_drain_server):
    """正文被完整读取的 TLS 连接照旧 keep-alive：排空只作用于"没读完正文"的关闭路径。"""
    str_host, n_port = host_port(tls_drain_server["endpoint"])
    by_body = b"{}"
    by_head = head("/v1/packages",
                   {"Authorization": f"Bearer {tls_drain_server['legacy_token']}",
                    "Idempotency-Key": f"tls-drain-keepalive-{uuid.uuid4().hex}"},
                   len(by_body))
    sock = connect_tls(str_host, n_port)
    try:
        sock.sendall(by_head + by_body)
        n_status, map_headers, by_rest = read_head(sock)
        n_length = int(map_headers.get("content-length", "0"))
        by_response = read_body(sock, by_rest, n_length)
        assert n_status in (200, 201), (
            f"建包状态码异常：{n_status}，正文 {by_response[:200]!r}")
        assert len(by_response) == n_length, "建包响应体被截断"
        assert map_headers.get("connection") == "keep-alive", (
            f"正文已读完的连接不应被关闭：Connection={map_headers.get('connection')!r}")
        # 同一条 TLS 连接上的第二条请求必须得到响应；若关闭路径误触发排空/关闭，这里读不到。
        sock.sendall(b"GET /health/ready HTTP/1.1\r\nHost: t\r\n\r\n")
        n_status2, map_headers2, _by_rest2 = read_head(sock)
        assert n_status2 == 200, (
            f"keep-alive 连接上的第二条请求失败：{n_status2} {map_headers2}")
    finally:
        sock.close()


def test_tls_normal_close_is_not_delayed_by_drain(tls_drain_server):
    """正常 TLS 请求（无请求体、Connection: close）的收尾不得多等排空预算。"""
    str_host, n_port = host_port(tls_drain_server["endpoint"])
    sock = connect_tls(str_host, n_port)
    try:
        tp_start = time.monotonic()
        sock.sendall(b"GET /health/live HTTP/1.1\r\nHost: t\r\nConnection: close\r\n\r\n")
        n_status, map_headers, by_rest = read_head(sock)
        n_length = int(map_headers.get("content-length", "0"))
        by_response = read_body(sock, by_rest, n_length)
        assert n_status == 200, f"健康检查失败：{n_status} {by_response[:120]!r}"
        assert len(by_response) == n_length, "健康检查响应体被截断"
        # 服务端在响应后关闭：读到 close_notify（recv 返回空）即证明收尾已完成。
        sock.settimeout(k_socket_timeout_seconds)
        while sock.recv(65536):
            pass
        d_elapsed = time.monotonic() - tp_start
        assert d_elapsed < 1.5, (
            f"正常 TLS 请求的收尾耗时 {d_elapsed:.2f}s：疑似被排空预算拖住"
            f"（排空只应在正文未读完的早退路径触发）")
    finally:
        sock.close()


def _active_connections_tls(str_endpoint: str) -> int:
    """从 TLS /metrics 取当前活动连接数（回环来源免令牌；自签证书跳过校验）。"""
    res_metrics = requests.get(f"{str_endpoint}/metrics", timeout=10, verify=False)
    assert res_metrics.status_code == 200, res_metrics.text
    for str_line in res_metrics.text.splitlines():
        if str_line.startswith("sp_active_connections "):
            return int(float(str_line.split(" ", 1)[1]))
    raise AssertionError("指标输出里没有 sp_active_connections")


def test_tls_drain_is_bounded_when_client_sends_no_body(tls_drain_server):
    """客户端只发头不发正文：TLS 连接也必须在有界时间内松开（TLS 排空同样有上界）。

    只看客户端收到 EOF 无法区分"服务端已 close"与"只是发了 close_notify 仍在排空"，
    因此用 TLS /metrics 的 sp_active_connections 观察服务端何时真正释放连接。
    """
    str_host, n_port = host_port(tls_drain_server["endpoint"])
    str_endpoint = tls_drain_server["endpoint"]
    n_baseline = min(_active_connections_tls(str_endpoint) for _ in range(3))
    n_declared = 1 << 20  # 声明 1 MiB 正文，实际一字节不发
    by_head = (b"POST /v1/admin/projects HTTP/1.1\r\n"
               b"Host: t\r\n"
               b"BadHeaderWithoutColon\r\n"
               b"Content-Length: " + str(n_declared).encode("latin-1") + b"\r\n\r\n")
    tp_start = time.monotonic()
    sock = connect_tls(str_host, n_port)
    try:
        sock.sendall(by_head)
        n_status, map_headers, by_rest = read_head(sock)
        assert n_status == 400, f"只发头也应得到 400，实际 {n_status}"
        assert map_headers.get("connection") == "close", (
            f"头部阶段早退响应应声明关闭：Connection={map_headers.get('connection')!r}")
        n_length = int(map_headers.get("content-length", "0"))
        by_response = read_body(sock, by_rest, n_length)
        assert len(by_response) == n_length, (
            f"响应体被截断：{len(by_response)}/{n_length} 字节")
        n_last = n_baseline + 1
        tp_deadline = tp_start + k_bounded_close_seconds
        while time.monotonic() < tp_deadline:
            n_last = _active_connections_tls(str_endpoint)
            if n_last <= n_baseline:
                break
            time.sleep(0.1)
        d_elapsed = time.monotonic() - tp_start
        assert n_last <= n_baseline, (
            f"TLS 连接在 {k_bounded_close_seconds:.0f}s 内没有被服务端释放（活动连接 {n_last}，"
            f"基线 {n_baseline}）：TLS 排空没有时间上界")
        assert d_elapsed <= k_bounded_close_seconds, (
            f"释放耗时 {d_elapsed:.2f}s 超过有界预算 {k_bounded_close_seconds:.0f}s")
    finally:
        sock.close()
    res_health = requests.get(f"{str_endpoint}/health/ready", timeout=10, verify=False)
    assert res_health.status_code == 200, res_health.text
