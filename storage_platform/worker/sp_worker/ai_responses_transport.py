"""OpenAI Responses / Chat Completions HTTPS 传输。

把调用方构造好的请求字节，经一条新建 TLS 连接发送到官方根下的固定路径：
Responses 为 `https://api.openai.com/v1/responses`，Chat Completions 为
`https://api.openai.com/v1/chat/completions`；默认仍是官方 OpenAI。调用方也可
经显式 `approved_base_url` 可信绑定选择唯一获批的第三方兼容根
`https://api.r4.codes/v1`，但绝不会自动回退到默认端点，也不能指定任意路径。

响应读取使用标准库 `http.client.HTTPResponse`：状态行、头部、`Content-Length`
和 chunked 由标准库解析；本模块只提供一个很小的、每次 `recv` 前重设剩余时间的
总 deadline reader，并在读正文时执行体积上限。不另造 HTTP 协议解析器。

首版边界：

- 默认只接受协议层规范化后的官方根；经显式 `approved_base_url` 可信绑定可
  批准精确 `https://api.r4.codes/v1`。任何其它 origin 都被拒绝，`api_key` 只
  发往该次选定的绑定端点；每次只发一个 POST，不跟随重定向、不读环境代理、
  不发 Cookie、不自动重试（429/5xx/套接字失败也一样）。
- 发送前解析并校验全部 DNS 地址，任一非全局单播即拒绝；只连接已校验的数字
  地址，TLS SNI/证书主机名与 `Host` 使用选定绑定的 canonical host（官方或
  获批替代），使用默认系统信任且不可关闭校验。上下文由
  `SSLContext(PROTOCOL_TLS_CLIENT)` + `load_default_certs(SERVER_AUTH)` 构造，
  **不继承 `SSLKEYLOGFILE`**，不会输出 TLS 会话密钥。
- DNS 之后连接、TLS、发送、读取共享同一总 deadline，每段重算剩余；DNS 返回
  后预算已耗尽则不再建连或发送。请求/响应均有显式字节上限；非 2xx 不回传
  provider 正文，异常文本不含正文或密钥。
- 标准库对已接收字节的解析是有界 CPU 处理（`_MAXLINE`/`_MAXHEADERS`），不额外
  阻塞网络；若需连 CPU 解析也可中断，应在 Worker 监督层处理，而不是重写协议。

**尚未接入任何服务，当前 NOT LIVE-ENABLED。** `socket.getaddrinfo` 本身不可
中断，其阻塞时延不受 `timeout_s` 约束，只有返回后才检查总预算；端点仅限官方
`api.openai.com` 与显式获批的 `api.r4.codes`，设计中的 PRIVATE 内网端点/
自定义 CA/`allowed_cidrs` 尚未实现。本模块也不实现 `begin-call` 授权、预算
扣记、`previous_call` 或调用幂等。

公开入口的预期调用方只有后续获批的 AI Worker 任务执行路径；库构造、导入和
测试都不得触发真实发送。
"""

from __future__ import annotations

import email.errors
import http.client
import ipaddress
import math
import os
import socket
import ssl
import stat
import time
from dataclasses import dataclass
from typing import List, Optional, Tuple, Union
from urllib.parse import urlsplit

from . import ai_responses_protocol as protocol

# 外部配置里的协议字面量；与纯协议层保持一致。
k_protocol = protocol.k_protocol
# 官方根与固定调用路径：主机、端口、路径都不从输入拼接。
k_default_base_url = protocol.k_default_base_url
k_approved_r4codes_base_url = protocol.k_approved_r4codes_base_url
k_host = "api.openai.com"
k_port = 443
k_responses_path = "/v1/responses"
k_chat_completions_path = "/v1/chat/completions"
# 唯一允许的两个内部固定路径；公开入口不接受路径参数。
k_allowed_request_paths = (k_responses_path, k_chat_completions_path)

# 可调用的时间/字节边界（首版冻结范围）。
k_default_timeout_s = 120.0
k_min_timeout_s = 1.0
k_max_timeout_s = 120.0
k_default_max_response_bytes = protocol.k_max_response_bytes
k_default_max_request_bytes = protocol.k_max_payload_bytes
k_max_api_key_chars = 512
k_default_api_key_file_bytes = 8192
k_max_api_key_file_bytes = 65536

# socket 读取分块；每次 recv 前按剩余 deadline 重设超时。
k_io_chunk_bytes = 64 * 1024

# 结构错误码；调用方按 code 分支，不解析文案。
k_err_invalid_base_url = "invalid_base_url"
k_err_invalid_request = "invalid_request"
k_err_capacity_exceeded = "ai_capacity_exceeded"
k_err_invalid_api_key = "ai_transport_invalid_api_key"
k_err_api_key_file = "ai_transport_api_key_file_invalid"
k_err_api_key_file_unsafe = "ai_transport_api_key_file_unsafe"
k_err_api_key_file_unreadable = "ai_transport_api_key_file_unreadable"
k_err_api_key_file_too_large = "ai_transport_api_key_file_too_large"
k_err_dns = "ai_transport_dns_failed"
k_err_dns_non_global = "ai_transport_dns_non_global"
k_err_tls = "ai_transport_tls_failed"
k_err_connect = "ai_transport_connect_failed"
k_err_timeout = "ai_transport_timeout"
k_err_send = "ai_transport_send_failed"
k_err_read = "ai_transport_read_failed"
k_err_http_status = "response_http_status"
k_err_redirect = "ai_transport_redirect_forbidden"
k_err_streaming = "ai_transport_streaming_forbidden"
k_err_content_type = "ai_transport_unsupported_content_type"
k_err_content_encoding = "ai_transport_unsupported_content_encoding"
k_err_response_malformed = "ai_transport_response_malformed"
k_err_response_truncated = "ai_transport_response_truncated"
k_err_response_too_large = "ai_transport_response_too_large"

# 结果是否可能已在远端生效：上层据此决定能否自动重试。
k_outcome_not_sent = "not_sent"
k_outcome_unknown = "unknown"
k_outcome_response = "response"

# 正式启用标记：保持 False，直到解析 deadline 与端点策略被补齐。
k_live_enabled = False


class ResponsesTransportError(Exception):
    """传输层结构错误：固定 code + 安全文案。

    Attributes:
        code: 稳定错误码，调用方据此分支。
        message: 固定安全文案；不含 provider 正文、密钥、请求头或地址。
        http_status: 已收到 HTTP 状态时有值，否则为 None。
        outcome: `not_sent` / `unknown` / `response`，用于判断能否安全重试。
    """

    def __init__(self, code: str, message: str, *,
                 http_status: Optional[int] = None,
                 outcome: str = k_outcome_not_sent) -> None:
        self.code = code
        self.message = message
        self.http_status = http_status
        self.outcome = outcome
        super().__init__(f"{code}: {message}")


@dataclass(frozen=True)
class ResponsesHttpResult:
    """2xx 响应的原始字节，仅交给纯协议解析器。

    Attributes:
        http_status: 实际 HTTP 状态（2xx）。
        body: 原始响应体字节；chunked 已由标准库解码，未做其它处理。
        content_type: 规范化后的基础 Content-Type；缺失时为 None。
        elapsed_s: 本次调用的单调耗时（秒）。
    """

    http_status: int
    body: bytes
    content_type: Optional[str]
    elapsed_s: float


def _error(code: str, message: str, *,
           http_status: Optional[int] = None,
           outcome: str = k_outcome_not_sent) -> ResponsesTransportError:
    """构造统一错误；调用处一律 `raise ... from None`。"""
    return ResponsesTransportError(code, message,
                                   http_status=http_status, outcome=outcome)


def _clock() -> float:
    """单调钟封装；测试可替换以模拟 deadline。"""
    return time.monotonic()


def _remaining(tp_deadline: float, str_outcome: str) -> float:
    """返回剩余秒数；预算已耗尽即按阶段分类抛出超时。"""
    f_remaining = tp_deadline - _clock()
    if f_remaining <= 0.0:
        raise _error(k_err_timeout, "transport deadline elapsed",
                     outcome=str_outcome)
    return f_remaining


# ---------------------------------------------------------------------------
# 输入校验
# ---------------------------------------------------------------------------

def _resolve_endpoint(base_url: Optional[str],
                      approved_base_url: Optional[str],
                      str_path: str = k_responses_path) -> protocol.ApprovedEndpoint:
    """Resolve the selected trusted endpoint and re-check its exact origin/path."""
    if str_path not in k_allowed_request_paths:
        raise _error(k_err_invalid_request, "request path is not approved")
    if approved_base_url is not None:
        if base_url is not None:
            raise _error(k_err_invalid_base_url,
                         "base URL and approved base URL must not both be set")
        try:
            endpoint = protocol.resolve_approved_endpoint(approved_base_url)
        except protocol.ResponsesProtocolError:
            raise _error(k_err_invalid_base_url,
                         "base URL is not a trusted approved endpoint") from None
    else:
        try:
            str_root = protocol.normalize_base_url(base_url)
        except protocol.ResponsesProtocolError:
            raise _error(k_err_invalid_base_url,
                         "base URL is not the approved canonical root") from None
        if str_root != protocol.k_default_base_url:
            raise _error(k_err_invalid_base_url,
                         "base URL is not the approved canonical root")
        endpoint = protocol.k_official_endpoint

    # Defense-in-depth: the trusted constant must still build exactly one
    # canonical fixed-path URL with no smuggling components.
    split = urlsplit(endpoint.base_url + str_path[len("/v1"):])
    if (split.scheme != "https" or split.hostname != endpoint.host
            or split.port not in (None, endpoint.port)
            or split.path != str_path
            or split.query or split.fragment
            or split.username is not None or split.password is not None):
        raise _error(k_err_invalid_base_url,
                     "approved endpoint does not resolve to the expected origin and path")
    return endpoint


def _validate_request_body(request_body: Union[bytes, bytearray, memoryview],
                           n_max: int) -> bytes:
    """请求体必须是有限、非空的字节串；先查声明字节数再复制。"""
    if isinstance(request_body, memoryview):
        n_nbytes = request_body.nbytes
    elif isinstance(request_body, (bytes, bytearray)):
        n_nbytes = len(request_body)
    else:
        raise _error(k_err_invalid_request, "request body must be bytes")
    if not n_nbytes:
        raise _error(k_err_invalid_request, "request body must not be empty")
    if n_nbytes > n_max:
        raise _error(k_err_capacity_exceeded,
                     "encoded request exceeds payload limit")
    try:
        b_body = bytes(request_body)
    except (TypeError, ValueError):
        raise _error(k_err_invalid_request,
                     "request body is not a contiguous byte buffer") from None
    if len(b_body) > n_max:
        raise _error(k_err_capacity_exceeded,
                     "encoded request exceeds payload limit")
    return b_body


def _validate_api_key(api_key: object,
                      str_code: str = k_err_invalid_api_key) -> str:
    """只接受可安全放进单个请求头的可见 ASCII 密钥。"""
    if not isinstance(api_key, str) or not api_key:
        raise _error(str_code, "api key must be a non-empty string")
    if len(api_key) > k_max_api_key_chars:
        raise _error(str_code, "api key exceeds its length limit")
    if any(ord(ch) < 0x21 or ord(ch) > 0x7E for ch in api_key):
        raise _error(str_code,
                     "api key must contain only visible ASCII without spaces")
    return api_key


def _validate_timeout(timeout_s: object) -> float:
    """超时必须是 1..120 秒的有限数；先比较范围再转 float。"""
    if isinstance(timeout_s, bool) or not isinstance(timeout_s, (int, float)):
        raise _error(k_err_invalid_request, "timeout must be a number")
    # 超大 int 直接 float() 会 OverflowError；先做范围比较（int/float 比较安全）。
    if not k_min_timeout_s <= timeout_s <= k_max_timeout_s:
        raise _error(k_err_invalid_request, "timeout is out of range")
    return float(timeout_s)


def _validate_bounded_int(str_name: str, value: object,
                          n_min: int, n_max: int) -> int:
    """范围内整数；bool 不算整数。"""
    if isinstance(value, bool) or not isinstance(value, int):
        raise _error(k_err_invalid_request, f"{str_name} must be an integer")
    if not n_min <= value <= n_max:
        raise _error(k_err_invalid_request, f"{str_name} is out of range")
    return value


# ---------------------------------------------------------------------------
# DNS 校验与 TCP/TLS 建连
# ---------------------------------------------------------------------------

def _is_global_ip(str_ip: object) -> bool:
    """只接受全局单播地址；IPv4 映射地址按内层 IPv4 判断。"""
    if not isinstance(str_ip, str) or not str_ip:
        return False
    # getaddrinfo 对 IPv6 链路本地可能带 scope id；判断地址本体即可。
    str_base = str_ip.split("%", 1)[0]
    try:
        ip_addr = ipaddress.ip_address(str_base)
    except ValueError:
        return False
    if isinstance(ip_addr, ipaddress.IPv6Address) and ip_addr.ipv4_mapped is not None:
        ip_addr = ip_addr.ipv4_mapped
    if (ip_addr.is_private or ip_addr.is_loopback or ip_addr.is_link_local
            or ip_addr.is_multicast or ip_addr.is_reserved
            or ip_addr.is_unspecified
            or getattr(ip_addr, "is_site_local", False)):
        return False
    return bool(ip_addr.is_global)


def _validate_resolved_addresses(
    entries: List[Tuple[int, int, int, str, int]],
) -> List[Tuple[int, int, int, str, int]]:
    """拒绝任何非全局地址；只要混入一个私网地址就整次失败。"""
    if not entries:
        raise _error(k_err_dns, "DNS resolution returned no addresses")
    lst_out: List[Tuple[int, int, int, str, int]] = []
    set_seen: set = set()
    for entry in entries:
        if not isinstance(entry, tuple) or len(entry) != 5:
            raise _error(k_err_dns, "DNS resolution returned a malformed address")
        n_family, n_socktype, n_proto, str_ip, n_port = entry
        if n_family not in (socket.AF_INET, socket.AF_INET6):
            raise _error(k_err_dns, "DNS resolution returned an unsupported family")
        if not isinstance(n_port, int) or isinstance(n_port, bool):
            raise _error(k_err_dns, "DNS resolution returned a malformed port")
        if not _is_global_ip(str_ip):
            raise _error(k_err_dns_non_global,
                         "DNS resolution returned a non-global address")
        if str_ip not in set_seen:
            set_seen.add(str_ip)
            lst_out.append(entry)
    if not lst_out:
        raise _error(k_err_dns, "DNS resolution returned no usable addresses")
    return lst_out


def _resolve_addresses(str_host: str, n_port: int) -> List[Tuple[int, int, int, str, int]]:
    """解析全部地址并逐个校验；任何私网/混合结果都拒绝。

    Note:
        `getaddrinfo` 本身不可中断，本函数无法在解析中途应用 deadline；调用方
        只能在返回后检查总预算。该限制使模块保持 NOT LIVE-ENABLED。
    """
    try:
        lst_infos = socket.getaddrinfo(
            str_host, n_port, family=socket.AF_UNSPEC,
            type=socket.SOCK_STREAM, proto=socket.IPPROTO_TCP)
    except (socket.gaierror, OSError):
        raise _error(k_err_dns, "DNS resolution failed") from None
    lst_entries: List[Tuple[int, int, int, str, int]] = []
    for n_family, n_socktype, n_proto, _canon, sockaddr in lst_infos:
        if n_family not in (socket.AF_INET, socket.AF_INET6):
            continue
        try:
            str_ip = str(sockaddr[0])
            n_sock_port = int(sockaddr[1])
        except (IndexError, TypeError, ValueError):
            raise _error(k_err_dns,
                         "DNS resolution returned a malformed address") from None
        lst_entries.append((n_family, n_socktype, n_proto, str_ip, n_sock_port))
    return _validate_resolved_addresses(lst_entries)


def _open_tcp(n_family: int, n_socktype: int, n_proto: int,
              str_ip: str, n_port: int, f_timeout: float) -> socket.socket:
    """连接已校验的数字地址；不再次解析主机名。"""
    sock = socket.socket(n_family, n_socktype, n_proto)
    try:
        sock.settimeout(f_timeout)
        sock.connect((str_ip, n_port))
    except BaseException:
        sock.close()
        raise
    return sock


def _make_ssl_context() -> ssl.SSLContext:
    """默认系统信任 + 强制证书/主机名校验；不继承 SSLKEYLOGFILE。"""
    context = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
    context.check_hostname = True
    context.verify_mode = ssl.CERT_REQUIRED
    context.load_default_certs(ssl.Purpose.SERVER_AUTH)
    return context


def _wrap_tls(sock: socket.socket, context: ssl.SSLContext,
              str_host: str, f_timeout: float) -> socket.socket:
    """保留 SNI/证书主机名为官方主机，连接仍落在已校验的数字 IP 上。"""
    sock.settimeout(f_timeout)
    tls_sock = context.wrap_socket(sock, server_hostname=str_host)
    tls_sock.settimeout(f_timeout)
    return tls_sock


# ---------------------------------------------------------------------------
# 请求编码与有界响应读取
# ---------------------------------------------------------------------------

def _build_http_request(str_api_key: str, b_body: bytes,
                        str_host: str, str_path: str) -> bytes:
    """构造唯一一次 POST 请求；Host/path 来自已校验的可信端点。"""
    lst_head = [
        b"POST " + str_path.encode("ascii") + b" HTTP/1.1",
        b"Host: " + str_host.encode("ascii"),
        b"Authorization: Bearer " + str_api_key.encode("ascii"),
        b"Content-Type: application/json",
        b"Accept: application/json",
        b"Accept-Encoding: identity",
        b"Content-Length: " + str(len(b_body)).encode("ascii"),
        b"Connection: close",
    ]
    return b"\r\n".join(lst_head) + b"\r\n\r\n" + b_body


class _DeadlineReader:
    """供 `http.client.HTTPResponse` 使用的最小 socket 字节 reader。

    每次底层 `recv` 前都用剩余总 deadline 重设 socket 超时，因此头部、chunk
    边界和正文读取共享同一绝对预算。这里只做字节缓冲，不做 HTTP 协议解析。
    """

    def __init__(self, sock: socket.socket, tp_deadline: float) -> None:
        self._sock = sock
        self._tp_deadline = tp_deadline
        self._buf = bytearray()
        self._b_eof = False
        self._b_closed = False

    def _fill(self) -> bool:
        if self._b_eof or self._b_closed:
            return False
        f_remaining = self._tp_deadline - _clock()
        if f_remaining <= 0.0:
            raise _error(k_err_timeout, "transport read timed out",
                         outcome=k_outcome_unknown)
        try:
            self._sock.settimeout(f_remaining)
            b_chunk = self._sock.recv(k_io_chunk_bytes)
        except socket.timeout:
            raise _error(k_err_timeout, "transport read timed out",
                         outcome=k_outcome_unknown) from None
        except OSError:
            raise _error(k_err_read, "transport read failed",
                         outcome=k_outcome_unknown) from None
        if not b_chunk:
            self._b_eof = True
            return False
        self._buf.extend(b_chunk)
        return True

    def read(self, n_count: int = -1) -> bytes:
        """读至多/恰好 n_count 字节；负值读到 EOF（调用方须自行限界）。"""
        if self._b_closed:
            return b""
        if n_count is None or n_count < 0:
            while self._fill():
                pass
            b_out = bytes(self._buf)
            self._buf.clear()
            return b_out
        while len(self._buf) < n_count and self._fill():
            pass
        b_out = bytes(self._buf[:n_count])
        del self._buf[:n_count]
        return b_out

    def readline(self, n_limit: int = -1) -> bytes:
        """读到 `\\n` 或 n_limit；保留换行，供标准库剥离 CRLF。"""
        if self._b_closed:
            return b""
        n_max = None if n_limit is None or n_limit < 0 else n_limit
        while True:
            n_idx = self._buf.find(b"\n")
            if n_idx >= 0:
                n_end = n_idx + 1
                if n_max is not None and n_end > n_max:
                    n_end = n_max
                b_out = bytes(self._buf[:n_end])
                del self._buf[:n_end]
                return b_out
            if n_max is not None and len(self._buf) >= n_max:
                b_out = bytes(self._buf[:n_max])
                del self._buf[:n_max]
                return b_out
            if not self._fill():
                b_out = bytes(self._buf)
                self._buf.clear()
                return b_out

    def readinto(self, b_buffer) -> int:
        """填充调用方缓冲区，供标准库的 readinto 路径使用。"""
        b_data = self.read(len(b_buffer))
        n_len = len(b_data)
        b_buffer[:n_len] = b_data
        return n_len

    def flush(self) -> None:
        """HTTPResponse.close() 会调用；只读 reader 没有可刷新内容。"""
        return None

    def close(self) -> None:
        if self._b_closed:
            return
        self._b_closed = True
        try:
            self._sock.close()
        except OSError:
            pass


class _ResponseSocket:
    """只暴露 `makefile` 的 socket 适配器；HTTPResponse 只读不写。"""

    def __init__(self, sock: socket.socket, tp_deadline: float) -> None:
        self._sock = sock
        self._tp_deadline = tp_deadline

    def makefile(self, mode: str, *args, **kwargs) -> _DeadlineReader:
        return _DeadlineReader(self._sock, self._tp_deadline)


def _validate_response_framing(response: http.client.HTTPResponse,
                               n_limit: int) -> Optional[int]:
    """拒绝 TE/CL 矛盾与超限 CL；返回声明的正文长度（chunked/close 为 None）。"""
    lst_te = response.msg.get_all("Transfer-Encoding") or []
    lst_cl = response.msg.get_all("Content-Length") or []
    if lst_te and lst_cl:
        raise _error(k_err_response_malformed,
                     "response has both transfer-encoding and content-length",
                     outcome=k_outcome_response)
    if lst_te:
        str_joined = ",".join(str(v).strip() for v in lst_te).lower()
        if str_joined != "chunked":
            raise _error(k_err_content_encoding,
                         "response transfer-encoding is not supported",
                         outcome=k_outcome_response)
        return None
    if not lst_cl:
        return None
    lst_values = [str(v).strip() for v in lst_cl]
    if len(set(lst_values)) != 1:
        raise _error(k_err_response_malformed,
                     "response content-length is inconsistent",
                     outcome=k_outcome_response)
    str_length = lst_values[0]
    if not str_length.isascii() or not str_length.isdigit():
        raise _error(k_err_response_malformed,
                     "response content-length is invalid",
                     outcome=k_outcome_response)
    try:
        n_length = int(str_length, 10)
    except ValueError:
        raise _error(k_err_response_malformed,
                     "response content-length is invalid",
                     outcome=k_outcome_response) from None
    if n_length > n_limit:
        raise _error(k_err_response_too_large, "response exceeds byte limit",
                     outcome=k_outcome_response)
    return n_length


def _validate_content_headers(
    response: http.client.HTTPResponse,
) -> Optional[str]:
    """拒绝流式/非 JSON/压缩正文；返回基础 Content-Type。"""
    lst_type = response.msg.get_all("Content-Type") or []
    if len(lst_type) > 1:
        raise _error(k_err_response_malformed,
                     "response has multiple content-type headers",
                     outcome=k_outcome_response)
    str_content_type: Optional[str] = None
    if lst_type:
        str_content_type = str(lst_type[0]).split(";", 1)[0].strip().lower()
        if str_content_type == "text/event-stream":
            raise _error(k_err_streaming,
                         "streaming responses are not accepted",
                         outcome=k_outcome_response)
        if str_content_type != "application/json":
            raise _error(k_err_content_type,
                         "response content-type is not application/json",
                         outcome=k_outcome_response)
    lst_encoding = response.msg.get_all("Content-Encoding") or []
    if len(lst_encoding) > 1:
        raise _error(k_err_response_malformed,
                     "response has multiple content-encoding headers",
                     outcome=k_outcome_response)
    if lst_encoding:
        str_encoding = str(lst_encoding[0]).strip().lower()
        if str_encoding not in ("", "identity"):
            raise _error(k_err_content_encoding,
                         "response content-encoding is not supported",
                         outcome=k_outcome_response)
    return str_content_type


def _read_response(sock: socket.socket, n_max_response_bytes: int,
                   tp_deadline: float) -> Tuple[int, Optional[str], bytes]:
    """用标准库 HTTPResponse 读取一个响应；只对 2xx 返回正文。"""
    response = http.client.HTTPResponse(_ResponseSocket(sock, tp_deadline))
    try:
        try:
            response.begin()
        except ResponsesTransportError:
            raise
        except http.client.RemoteDisconnected:
            raise _error(k_err_response_truncated,
                         "response connection closed before status",
                         outcome=k_outcome_unknown) from None
        except (http.client.LineTooLong, http.client.BadStatusLine,
                http.client.HTTPException, email.errors.MessageError):
            raise _error(k_err_response_malformed,
                         "response headers are invalid",
                         outcome=k_outcome_response) from None
        except socket.timeout:
            raise _error(k_err_timeout, "transport read timed out",
                         outcome=k_outcome_unknown) from None
        except OSError:
            raise _error(k_err_read, "transport read failed",
                         outcome=k_outcome_unknown) from None

        n_status = response.status
        if 300 <= n_status <= 399:
            raise _error(k_err_redirect, "redirects are not followed",
                         http_status=n_status, outcome=k_outcome_response)
        if not 200 <= n_status <= 299:
            raise _error(k_err_http_status,
                         "response HTTP status is not successful",
                         http_status=n_status, outcome=k_outcome_response)

        n_expected = _validate_response_framing(response, n_max_response_bytes)
        str_content_type = _validate_content_headers(response)

        b_out = bytearray()
        try:
            while True:
                b_chunk = response.read(k_io_chunk_bytes)
                if not b_chunk:
                    break
                if len(b_out) + len(b_chunk) > n_max_response_bytes:
                    raise _error(k_err_response_too_large,
                                 "response exceeds byte limit",
                                 outcome=k_outcome_response)
                b_out += b_chunk
        except ResponsesTransportError:
            raise
        except http.client.IncompleteRead:
            raise _error(k_err_response_truncated,
                         "response body ended early",
                         outcome=k_outcome_unknown) from None
        except (http.client.LineTooLong, http.client.HTTPException,
                email.errors.MessageError):
            raise _error(k_err_response_malformed,
                         "response body is malformed",
                         outcome=k_outcome_response) from None
        except socket.timeout:
            raise _error(k_err_timeout, "transport read timed out",
                         outcome=k_outcome_unknown) from None
        except OSError:
            raise _error(k_err_read, "transport read failed",
                         outcome=k_outcome_unknown) from None

        if n_expected is not None and len(b_out) < n_expected:
            raise _error(k_err_response_truncated,
                         "response body ended early",
                         outcome=k_outcome_unknown)
        return n_status, str_content_type, bytes(b_out)
    finally:
        try:
            response.close()
        except OSError:
            pass


# ---------------------------------------------------------------------------
# 公开入口
# ---------------------------------------------------------------------------

def _send_pinned_request(
    *,
    api_key: str,
    request_body: Union[bytes, bytearray, memoryview],
    base_url: Optional[str],
    approved_base_url: Optional[str],
    timeout_s: float,
    max_request_bytes: int,
    max_response_bytes: int,
    str_path: str,
) -> ResponsesHttpResult:
    """共享的一次性 POST 核心；路径只来自模块内固定常量。

    `str_path` 是私有参数，只允许 `k_responses_path` 或
    `k_chat_completions_path`；公开入口不暴露路径注入能力。
    """
    endpoint = _resolve_endpoint(base_url, approved_base_url, str_path)
    n_request_limit = _validate_bounded_int(
        "max_request_bytes", max_request_bytes, 1, k_default_max_request_bytes)
    n_response_limit = _validate_bounded_int(
        "max_response_bytes", max_response_bytes, 1, k_default_max_response_bytes)
    b_request_body = _validate_request_body(request_body, n_request_limit)
    str_api_key = _validate_api_key(api_key)
    f_timeout = _validate_timeout(timeout_s)

    b_request = _build_http_request(
        str_api_key, b_request_body, endpoint.host, str_path)

    # 总预算覆盖 DNS；解析本身不可中断，只能在返回后检查是否已耗尽。
    tp_start = _clock()
    tp_deadline = tp_start + f_timeout
    lst_entries = _resolve_addresses(endpoint.host, endpoint.port)
    n_family, n_socktype, n_proto, str_ip, n_port = lst_entries[0]

    raw_sock: Optional[socket.socket] = None
    tls_sock: Optional[socket.socket] = None
    try:
        f_remaining = _remaining(tp_deadline, k_outcome_not_sent)
        try:
            raw_sock = _open_tcp(
                n_family, n_socktype, n_proto, str_ip, n_port, f_remaining)
        except socket.timeout:
            raise _error(k_err_timeout, "transport connect timed out",
                         outcome=k_outcome_not_sent) from None
        except OSError:
            raise _error(k_err_connect, "transport connect failed",
                         outcome=k_outcome_not_sent) from None

        f_remaining = _remaining(tp_deadline, k_outcome_not_sent)
        try:
            context = _make_ssl_context()
            tls_sock = _wrap_tls(raw_sock, context, endpoint.host, f_remaining)
        except ssl.SSLCertVerificationError:
            raise _error(k_err_tls, "TLS certificate verification failed",
                         outcome=k_outcome_not_sent) from None
        except ssl.SSLError:
            raise _error(k_err_tls, "TLS handshake failed",
                         outcome=k_outcome_not_sent) from None
        except socket.timeout:
            raise _error(k_err_timeout, "TLS handshake timed out",
                         outcome=k_outcome_not_sent) from None
        except OSError:
            raise _error(k_err_tls, "TLS handshake failed",
                         outcome=k_outcome_not_sent) from None

        n_sent = 0
        try:
            while n_sent < len(b_request):
                f_remaining = _remaining(
                    tp_deadline,
                    k_outcome_unknown if n_sent else k_outcome_not_sent)
                tls_sock.settimeout(f_remaining)
                n_written = tls_sock.send(b_request[n_sent:])
                if n_written <= 0:
                    raise OSError("socket send returned no progress")
                n_sent += n_written
        except socket.timeout:
            raise _error(k_err_timeout, "transport send timed out",
                         outcome=k_outcome_unknown) from None
        except OSError:
            raise _error(k_err_send, "transport send failed",
                         outcome=k_outcome_unknown) from None

        n_status, str_content_type, b_body = _read_response(
            tls_sock, n_response_limit, tp_deadline)
        f_elapsed = max(0.0, _clock() - tp_start)
        return ResponsesHttpResult(
            http_status=n_status,
            body=b_body,
            content_type=str_content_type,
            elapsed_s=f_elapsed,
        )
    finally:
        for sock in (tls_sock, raw_sock):
            if sock is not None:
                try:
                    sock.close()
                except OSError:
                    pass


def send_responses_request(
    *,
    api_key: str,
    request_body: Union[bytes, bytearray, memoryview],
    base_url: Optional[str] = None,
    approved_base_url: Optional[str] = None,
    timeout_s: float = k_default_timeout_s,
    max_request_bytes: int = k_default_max_request_bytes,
    max_response_bytes: int = k_default_max_response_bytes,
) -> ResponsesHttpResult:
    """执行唯一一次选定可信端点的 Responses POST，返回 2xx 原始响应字节。

    预期调用方是后续获批的 AI Worker 任务执行路径（在 `begin-call` 授权后）。
    本函数不读取平台状态、不写日志、不打印、不落盘，也不自动重试或回退端点。

    Args:
        api_key: `Authorization: Bearer` 的值；只接受可见 ASCII；必须来自与
            端点绑定相同的可信 Profile。
        request_body: 纯协议层构造的 UTF-8 JSON 请求字节。
        base_url: 官方根或其等价写法；None 使用默认官方根。不能与
            `approved_base_url` 同时设置。
        approved_base_url: 显式可信绑定；None 使用官方默认。当前只接受精确
            `https://api.openai.com/v1` 或 `https://api.r4.codes/v1`。该失败
            不会回退到默认端点，也不会把 key 发往其它 host。
        timeout_s: DNS 之后的建连/发送/读取总预算（1..120 秒）。
        max_request_bytes: 请求体上限，不超过协议层 32 MiB 硬上限。
        max_response_bytes: 响应体上限，不超过协议层 2 MiB 硬上限。

    Returns:
        `ResponsesHttpResult`；只含 2xx 状态、原始正文和基础 Content-Type。

    Raises:
        ResponsesTransportError: 参数、DNS、TLS、连接、超时、非 2xx、重定向、
            流式/非 JSON、超限、截断或畸形响应。错误文本不含正文或密钥。
    """
    return _send_pinned_request(
        api_key=api_key,
        request_body=request_body,
        base_url=base_url,
        approved_base_url=approved_base_url,
        timeout_s=timeout_s,
        max_request_bytes=max_request_bytes,
        max_response_bytes=max_response_bytes,
        str_path=k_responses_path,
    )


def send_chat_completions_request(
    *,
    api_key: str,
    request_body: Union[bytes, bytearray, memoryview],
    base_url: Optional[str] = None,
    approved_base_url: Optional[str] = None,
    timeout_s: float = k_default_timeout_s,
    max_request_bytes: int = k_default_max_request_bytes,
    max_response_bytes: int = k_default_max_response_bytes,
) -> ResponsesHttpResult:
    """执行唯一一次选定可信端点的 Chat Completions POST。

    与 `send_responses_request` 共用同一条 TLS/DNS/deadline 实现和完全相同的
    安全约束；唯一差别是固定路径 `/v1/chat/completions`。公开入口不接受路径
    参数，调用方无法改变 origin、Host、SNI 或路径。

    Args:
        api_key: `Authorization: Bearer` 的值；只接受可见 ASCII；必须来自与
            端点绑定相同的可信 Profile。
        request_body: 调用方构造的 UTF-8 JSON 请求字节。
        base_url: 官方根或其等价写法；None 使用默认官方根。不能与
            `approved_base_url` 同时设置。
        approved_base_url: 显式可信绑定；None 使用官方默认。当前只接受精确
            `https://api.openai.com/v1` 或 `https://api.r4.codes/v1`。该失败
            不会回退到默认端点，也不会把 key 发往其它 host。
        timeout_s: DNS 之后的建连/发送/读取总预算（1..120 秒）。
        max_request_bytes: 请求体上限，不超过协议层 32 MiB 硬上限。
        max_response_bytes: 响应体上限，不超过协议层 2 MiB 硬上限。

    Returns:
        `ResponsesHttpResult`；只含 2xx 状态、原始正文和基础 Content-Type。

    Raises:
        ResponsesTransportError: 参数、DNS、TLS、连接、超时、非 2xx、重定向、
            流式/非 JSON、超限、截断或畸形响应。错误文本不含正文或密钥。
    """
    return _send_pinned_request(
        api_key=api_key,
        request_body=request_body,
        base_url=base_url,
        approved_base_url=approved_base_url,
        timeout_s=timeout_s,
        max_request_bytes=max_request_bytes,
        max_response_bytes=max_response_bytes,
        str_path=k_chat_completions_path,
    )


# ---------------------------------------------------------------------------
# 本地密钥文件辅助
# ---------------------------------------------------------------------------

def load_api_key_from_file(path: object,
                           max_bytes: int = k_default_api_key_file_bytes) -> str:
    """从属主独占的本地常规文件读取 API key。

    只接受当前用户拥有、权限恰为 0400 或 0600 的常规文件；拒绝符号链接、
    FIFO、目录、设备、超大文件和任何非 UTF-8/带控制字符的内容。密钥不经
    命令行参数、环境变量、网络或日志传递；错误文本不回显文件内容。

    Args:
        path: 本地文件路径（str/bytes/PathLike）。
        max_bytes: 允许读取的最大字节数（1..65536）。

    Returns:
        去掉单个尾部换行后的密钥字符串。

    Raises:
        ResponsesTransportError: 路径、文件类型、属主、权限、大小或内容不合法。
    """
    n_limit = _validate_bounded_int(
        "max_bytes", max_bytes, 1, k_max_api_key_file_bytes)
    try:
        str_path = os.fsdecode(os.fspath(path))
    except (TypeError, ValueError):
        raise _error(k_err_api_key_file, "api key path is invalid") from None
    if not str_path:
        raise _error(k_err_api_key_file, "api key path must not be empty")

    # 先做 lstat 预检，避免对 FIFO 以 O_RDONLY 阻塞；真正的类型/属主/权限
    # 权威判断仍来自打开后的 fstat。
    try:
        st_link = os.lstat(str_path)
    except OSError:
        raise _error(k_err_api_key_file_unreadable,
                     "api key file cannot be inspected") from None
    if stat.S_ISLNK(st_link.st_mode):
        raise _error(k_err_api_key_file_unsafe,
                     "api key file must not be a symbolic link")
    if not stat.S_ISREG(st_link.st_mode):
        raise _error(k_err_api_key_file_unsafe,
                     "api key file must be a regular file")

    n_flags = (os.O_RDONLY | getattr(os, "O_NOFOLLOW", 0)
               | getattr(os, "O_CLOEXEC", 0) | getattr(os, "O_NONBLOCK", 0))
    try:
        n_fd = os.open(str_path, n_flags)
    except OSError:
        raise _error(k_err_api_key_file_unreadable,
                     "api key file cannot be opened") from None
    try:
        try:
            st_file = os.fstat(n_fd)
        except OSError:
            raise _error(k_err_api_key_file_unreadable,
                         "api key file cannot be inspected") from None
        if not stat.S_ISREG(st_file.st_mode):
            raise _error(k_err_api_key_file_unsafe,
                         "api key file must be a regular file")
        if st_file.st_uid != os.geteuid():
            raise _error(k_err_api_key_file_unsafe,
                         "api key file must be owned by the current user")
        if stat.S_IMODE(st_file.st_mode) not in (0o400, 0o600):
            raise _error(k_err_api_key_file_unsafe,
                         "api key file permissions must be 0400 or 0600")
        try:
            b_data = _read_bounded_fd(n_fd, n_limit)
        except OSError:
            raise _error(k_err_api_key_file_unreadable,
                         "api key file cannot be read") from None
    finally:
        try:
            os.close(n_fd)
        except OSError:
            pass

    if len(b_data) > n_limit:
        raise _error(k_err_api_key_file_too_large,
                     "api key file exceeds its size limit")
    try:
        str_text = b_data.decode("utf-8")
    except UnicodeDecodeError:
        raise _error(k_err_api_key_file, "api key file is not valid UTF-8") from None
    if str_text.endswith("\r\n"):
        str_text = str_text[:-2]
    elif str_text.endswith("\n") or str_text.endswith("\r"):
        str_text = str_text[:-1]
    return _validate_api_key(str_text, k_err_api_key_file)


def _read_bounded_fd(n_fd: int, n_limit: int) -> bytes:
    """从文件描述符读取至多 n_limit+1 字节，用于区分刚好与超限。"""
    b_out = bytearray()
    while len(b_out) <= n_limit:
        n_want = min(4096, (n_limit + 1) - len(b_out))
        b_chunk = os.read(n_fd, n_want)
        if not b_chunk:
            break
        b_out += b_chunk
    return bytes(b_out)


__all__ = [
    "ResponsesHttpResult",
    "ResponsesTransportError",
    "k_approved_r4codes_base_url",
    "k_chat_completions_path",
    "k_default_api_key_file_bytes",
    "k_default_base_url",
    "k_default_max_request_bytes",
    "k_default_max_response_bytes",
    "k_default_timeout_s",
    "k_err_api_key_file",
    "k_err_api_key_file_too_large",
    "k_err_api_key_file_unreadable",
    "k_err_api_key_file_unsafe",
    "k_err_capacity_exceeded",
    "k_err_connect",
    "k_err_content_encoding",
    "k_err_content_type",
    "k_err_dns",
    "k_err_dns_non_global",
    "k_err_http_status",
    "k_err_invalid_api_key",
    "k_err_invalid_base_url",
    "k_err_invalid_request",
    "k_err_read",
    "k_err_redirect",
    "k_err_response_malformed",
    "k_err_response_too_large",
    "k_err_response_truncated",
    "k_err_send",
    "k_err_streaming",
    "k_err_timeout",
    "k_err_tls",
    "k_host",
    "k_live_enabled",
    "k_max_api_key_file_bytes",
    "k_outcome_not_sent",
    "k_outcome_response",
    "k_outcome_unknown",
    "k_protocol",
    "k_responses_path",
    "load_api_key_from_file",
    "send_chat_completions_request",
    "send_responses_request",
]
