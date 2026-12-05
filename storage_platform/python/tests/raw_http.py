"""原始套接字 HTTP 客户端：接入层用例共用（批次 5 §2 的流水线/停止/溢写/TLS 用例）。

放在非 test_ 前缀模块里：避免被 pytest 收集，也避免用例之间跨 test 模块 import 时
触发对方的模块级 gate。这里不做 HEAD 特判、不隐藏滞留字节——用例要按服务端真实行为
判断"连接是否被关闭""余量是否被丢弃"。
"""

from __future__ import annotations

import socket


def host_port(str_endpoint: str) -> tuple[str, int]:
    """从 http(s)://host:port 取出 (host, port)。"""
    str_host, str_port = (str_endpoint.replace("http://", "")
                          .replace("https://", "").split(":"))
    return str_host, int(str_port)


class RawHttp:
    """最小原始客户端：完全按字节判断响应边界与连接关闭。"""

    def __init__(self, str_host: str, n_port: int, n_timeout: float = 15.0) -> None:
        self.m_sock = socket.create_connection((str_host, n_port), timeout=n_timeout)
        self.m_by_buf = b""

    def close(self) -> None:
        self.m_sock.close()

    def send(self, by_data: bytes) -> None:
        self.m_sock.sendall(by_data)

    def send_request(self, str_head: str, by_body: bytes = b"") -> None:
        self.send(str_head.encode("latin-1") + by_body)

    def _recv_more(self) -> bytes:
        by_chunk = self.m_sock.recv(65536)
        if not by_chunk:
            raise AssertionError("连接被服务端关闭，响应不完整")
        self.m_by_buf += by_chunk
        return by_chunk

    def read_head(self) -> tuple[int, str, dict[str, str]]:
        while b"\r\n\r\n" not in self.m_by_buf:
            self._recv_more()
        by_head, _, by_rest = self.m_by_buf.partition(b"\r\n\r\n")
        self.m_by_buf = by_rest
        v_lines = by_head.split(b"\r\n")
        str_status_line = v_lines[0].decode("latin-1")
        assert str_status_line.startswith("HTTP/1.1 "), (
            f"状态行不是 HTTP 响应：{str_status_line[:120]!r}")
        n_status = int(str_status_line.split(" ")[1])
        map_headers: dict[str, str] = {}
        for by_line in v_lines[1:]:
            str_name, _, str_value = by_line.decode("latin-1").partition(":")
            map_headers[str_name.strip().lower()] = str_value.strip()
        return n_status, str_status_line, map_headers

    def read_body(self, n_length: int) -> bytes:
        while len(self.m_by_buf) < n_length:
            self._recv_more()
        by_body, self.m_by_buf = self.m_by_buf[:n_length], self.m_by_buf[n_length:]
        return by_body

    def read_all_until_close(self, n_timeout: float = 8.0) -> bytes:
        """读到 EOF（或超时）为止，返回已收字节。"""
        self.m_sock.settimeout(n_timeout)
        try:
            while True:
                by_chunk = self.m_sock.recv(65536)
                if not by_chunk:
                    break
                self.m_by_buf += by_chunk
        except (socket.timeout, ConnectionResetError):
            pass
        return self.m_by_buf


def read_response(raw: RawHttp) -> tuple[int, dict[str, str], bytes]:
    """读一条完整响应（头 + Content-Length 正文），返回 (status, headers, body)。"""
    n_status, _str_line, map_heads = raw.read_head()
    n_length = int(map_heads.get("content-length", "0"))
    return n_status, map_heads, raw.read_body(n_length)


def read_response_partial(raw: RawHttp) -> tuple[int, dict[str, str], bytes, bool]:
    """读一条响应；返回 (status, headers, body, complete)。

    对端在正文写完后仍有**未读请求正文**时，close 会发 RST（合法行为：服务端拒绝
    溢写后不再读取剩余正文）。这里把 RST 当作"响应已结束"而不是失败，但用 complete
    区分"正文收全"与"被 RST 截断"，调用方不得默认忽略这个差别。
    """
    n_status, _str_line, map_heads = raw.read_head()
    n_length = int(map_heads.get("content-length", "0"))
    while len(raw.m_by_buf) < n_length:
        try:
            raw._recv_more()  # noqa: SLF001 —— 同模块内的最小客户端，共用同一缓冲
        except (ConnectionResetError, AssertionError):
            break
    by_body = raw.m_by_buf[:n_length]
    raw.m_by_buf = raw.m_by_buf[n_length:]
    return n_status, map_heads, by_body, len(by_body) == n_length


def read_full_or_closed(str_host: str, n_port: int, by_request: bytes,
                        n_timeout: float = 10.0) -> tuple[bool, bytes]:
    """一次性连接：发请求，读到 EOF/超时。返回 (是否收到过任何字节, 收到的字节)。

    用于"停止后不再服务"这类只关心"有没有响应"的断言：收不到字节与收到半条响应
    必须能区分开。
    """
    with socket.create_connection((str_host, n_port), timeout=n_timeout) as sock:
        try:
            sock.sendall(by_request)
        except OSError:
            return False, b""
        sock.settimeout(n_timeout)
        by_all = b""
        while True:
            try:
                by_chunk = sock.recv(65536)
            except (socket.timeout, ConnectionResetError):
                break
            if not by_chunk:
                break
            by_all += by_chunk
        return bool(by_all), by_all
