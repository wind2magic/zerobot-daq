"""B5-6.1-09（补直接用例）：TLS 线程错误队列不被污染 + 重协商被拒。

条目正文（docs/code-review-remediation-plan.md §6.1）与整批开发设计 §2.5 的判据：
每次 SSL_read / SSL_write / SSL_accept 之前必须 `ERR_clear_error()`（OpenSSL 的错误队列是
**线程级**的，上一次失败的残留会让 `SSL_get_error` 返回过期结果，把一次正常调用误判为失败），
上下文必须设置 `SSL_OP_NO_RENEGOTIATION`。既有用例只是"同一连接重复读写不误判"的间接冒烟。

本文件的直接证据：
- `CONNECTION_LIMIT=1`：**同一个连接线程**依次处理坏握手与正常 TLS 会话，才能证明"清空的是
  本线程队列"而不是"碰巧被别的线程清掉"。两种**不同**的坏握手（HTTP 明文 / 版本号错误）交替
  发起，服务端日志里两种失败原因都必须各自出现——若错误队列没清，`SSL_get_error` 会把上一次
  失败的原因报给这一次（ERR_get_error 取的是队首那条陈旧错误）。
- 坏握手之后同一线程继续正常 TLS 会话（多次）必须成功。
- TLS 1.2 客户端发起重协商必须被拒绝（pyOpenSSL 的 `renegotiate()`）：重协商不会完成，连接
  随后不再服务任何 HTTP 响应。

需要已编译的 storage-server 与 openssl 命令行；缺二进制时整模块跳过。
"""

from __future__ import annotations

import select
import socket
import ssl
import subprocess
import time
from pathlib import Path

import pytest

import sp_server
from sp_server import launch_server, terminate

sp_server.server_bin_or_skip()

# 与既有 HTTP 用例同约定：非回环以外的 TLS 配置来自环境。
k_http_plain_poison = b"GET / HTTP/1.1\r\nHost: t\r\n\r\n"   # SSL routines::http request
k_tls_version_poison = b"NOT-A-TLS-HELLO\r\n\r\n"             # SSL routines::wrong version number


def _make_self_signed(path_dir: Path) -> tuple[Path, Path]:
    path_cert = path_dir / "cert.pem"
    path_key = path_dir / "key.pem"
    subprocess.run(
        ["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes",
         "-keyout", str(path_key), "-out", str(path_cert), "-days", "2",
         "-subj", "/CN=127.0.0.1"],
        check=True, capture_output=True)
    return path_cert, path_key


def _tls_get(str_host: str, n_port: int, str_path: str = "/health/live") -> bytes:
    """阻塞式标准库 TLS 客户端：一次请求，返回响应头。"""
    ctx = ssl.create_default_context()
    ctx.check_hostname = False
    ctx.verify_mode = ssl.CERT_NONE
    with socket.create_connection((str_host, n_port), timeout=10) as raw:
        with ctx.wrap_socket(raw, server_hostname=str_host) as tls:
            tls.sendall(f"GET {str_path} HTTP/1.1\r\nHost: t\r\n\r\n".encode("latin-1"))
            by_buf = b""
            while b"\r\n\r\n" not in by_buf:
                by_chunk = tls.recv(4096)
                if not by_chunk:
                    break
                by_buf += by_chunk
            return by_buf


def _send_poison(str_host: str, n_port: int, by_poison: bytes) -> None:
    with socket.create_connection((str_host, n_port), timeout=10) as sock:
        try:
            sock.sendall(by_poison)
        except OSError:
            pass
        # 等到服务端判定握手失败并关闭（EOF 或 RST 都算）。
        sock.settimeout(5)
        try:
            sock.recv(64)
        except (socket.timeout, ConnectionResetError, OSError):
            pass


@pytest.fixture(scope="module")
def tls_server(tmp_path_factory):
    path_root = tmp_path_factory.mktemp("b5b-tls")
    path_log = path_root / "server.log"
    path_cert, path_key = _make_self_signed(path_root)
    proc, str_endpoint = launch_server(
        path_root,
        map_extra_env={"TLS_CERT": str(path_cert), "TLS_KEY": str(path_key),
                       # 单连接线程：坏握手与随后的正常会话必定由**同一个线程**处理，
                       # "本线程错误队列被清"才有判别力（否则可能是别的线程代为清空）。
                       "CONNECTION_LIMIT": "1",
                       "HANDSHAKE_TIMEOUT_SECONDS": "5",
                       "IDLE_TIMEOUT_SECONDS": "30",
                       "LOG_PATH": str(path_log)},
        str_log_tag="sp-b5b-tls", b_tls=True)
    try:
        yield {"endpoint": str_endpoint, "log": path_log}
    finally:
        terminate(proc)


def test_error_queue_is_not_polluted_across_handshake_failures(tls_server):
    """同一连接线程上交替的坏握手不会污染后续调用；两种失败原因各自正确。"""
    str_host, n_port = tls_server["endpoint"].replace("https://", "").split(":")
    n_port = int(n_port)

    # 先记录日志起点，避免把启动期的日志算进来。
    for _ in range(3):
        _send_poison(str_host, n_port, k_http_plain_poison)
        by_ok = _tls_get(str_host, n_port)
        assert by_ok.startswith(b"HTTP/1.1 200"), (
            f"坏握手之后的正常 TLS 会话失败：{by_ok[:80]!r}")

        _send_poison(str_host, n_port, k_tls_version_poison)
        by_ok = _tls_get(str_host, n_port)
        assert by_ok.startswith(b"HTTP/1.1 200"), (
            f"坏握手之后的正常 TLS 会话失败：{by_ok[:80]!r}")

    # 日志必须给出**两种各自正确**的失败原因。若 SSL_accept 前没清错误队列，
    # SSL_get_error 会取到队首残留，把某一种失败报成上一种（或报成"未知 TLS 错误"）。
    v_lines = [str_line for str_line in
               tls_server["log"].read_text(encoding="utf-8", errors="replace").splitlines()
               if "http.tls_handshake_failed" in str_line]
    assert len(v_lines) >= 6, f"坏握手未被逐次记录：{v_lines}"
    n_http_poison = sum(1 for str_line in v_lines if "http request" in str_line)
    n_version_poison = sum(1 for str_line in v_lines if "wrong version number" in str_line)
    assert n_http_poison >= 3, (
        f"HTTP 明文坏握手未报出当前错误（错误队列可能被污染）：{v_lines}")
    assert n_version_poison >= 3, (
        f"版本号坏握手未报出当前错误（错误队列可能被污染）：{v_lines}")
    assert not any("未知 TLS 错误" in str_line for str_line in v_lines), (
        f"记录到空错误队列：{v_lines}")


def _retry_io(conn, fn, *args, d_timeout: float = 8.0):
    """非阻塞 pyOpenSSL 连接的读写重试；到点抛 TimeoutError。"""
    from OpenSSL import SSL

    tp_deadline = time.monotonic() + d_timeout
    while True:
        try:
            return fn(*args)
        except SSL.WantReadError:
            if select.select([conn], [], [], max(0.0, tp_deadline - time.monotonic()))[0] == []:
                raise TimeoutError("TLS 读取等待超时")
        except SSL.WantWriteError:
            if select.select([], [conn], [], max(0.0, tp_deadline - time.monotonic()))[1] == []:
                raise TimeoutError("TLS 写入等待超时")


def test_tls12_client_renegotiation_is_refused(tls_server):
    """TLS 1.2 客户端发起重协商：不完成、连接随后不再服务 HTTP 响应。

    判别点：未设置 `SSL_OP_NO_RENEGOTIATION` 时 OpenSSL 服务端会接受客户端发起的重协商，
    `do_handshake()` 正常返回、连接继续可用；设置后服务端以致命告警拒绝并把连接关掉。
    """
    from OpenSSL import SSL

    str_host, n_port = tls_server["endpoint"].replace("https://", "").split(":")
    n_port = int(n_port)

    ctx = SSL.Context(SSL.TLS_CLIENT_METHOD)
    ctx.set_verify(SSL.VERIFY_NONE, lambda *v_args: True)
    # TLS 1.3 本身没有重协商，必须固定 1.2 才有意义。
    ctx.set_max_proto_version(SSL.TLS1_2_VERSION)
    conn = SSL.Connection(ctx, socket.create_connection((str_host, n_port), timeout=10))
    conn.set_connect_state()
    _retry_io(conn, conn.do_handshake)
    assert conn.get_protocol_version_name() == "TLSv1.2", conn.get_protocol_version_name()

    # 正控制：重协商之前这条连接是健康的（连续两条请求都拿到 200）。
    # 单连接多条请求会共用缓冲，必须按 Content-Length 精确消费正文，否则下一条响应
    # 前面会粘着上一条的正文（keep-alive）。
    by_buf = b""

    def fn_request(str_path: str) -> int:
        nonlocal by_buf
        _retry_io(conn, conn.sendall,
                  f"GET {str_path} HTTP/1.1\r\nHost: t\r\n\r\n".encode("latin-1"))
        while b"\r\n\r\n" not in by_buf:
            by_buf += _retry_io(conn, conn.recv, 4096)
        by_head, _, by_buf = by_buf.partition(b"\r\n\r\n")
        n_status = int(by_head.split(b" ", 2)[1])
        n_length = 0
        for by_line in by_head.split(b"\r\n")[1:]:
            if by_line.lower().startswith(b"content-length:"):
                n_length = int(by_line.split(b":", 1)[1].strip())
        while len(by_buf) < n_length:
            by_buf += _retry_io(conn, conn.recv, 4096)
        by_buf = by_buf[n_length:]
        return n_status

    assert fn_request("/health/live") == 200
    assert fn_request("/health/live") == 200

    conn.renegotiate()
    b_refused = False
    str_detail = ""
    try:
        _retry_io(conn, conn.do_handshake)
    except (SSL.Error, SSL.SysCallError, TimeoutError) as error_renegotiate:
        b_refused = True
        str_detail = f"{type(error_renegotiate).__name__}: {error_renegotiate}"
    assert b_refused, "服务端接受了 TLS 1.2 客户端发起的重协商（SSL_OP_NO_RENEGOTIATION 未生效）"

    # 重协商被拒后该连接不再服务任何 HTTP 响应（服务端已按致命告警关闭）。
    b_another_response = False
    try:
        _retry_io(conn, conn.sendall, b"GET /health/live HTTP/1.1\r\nHost: t\r\n\r\n")
        by_after = _retry_io(conn, conn.recv, 4096)
        b_another_response = by_after.startswith(b"HTTP/1.1 200")
    except (SSL.Error, SSL.SysCallError, TimeoutError, OSError):
        b_another_response = False
    assert not b_another_response, "重协商被拒后连接仍能服务新请求"
    print(f"重协商被拒的证据：{str_detail}")
    conn.close()
