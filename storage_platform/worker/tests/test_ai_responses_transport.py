"""`openai_response` HTTPS 传输测试：离线伪造 DNS/TCP/TLS，不触网。

重点捍卫低成本、真实低层行为：

- 只向选定可信端点的 `/v1/responses` 发一条 POST。默认是官方 OpenAI；仅
  显式 `approved_base_url` 可选中精确 `https://api.r4.codes/v1`，且不回退。
- DNS 返回任一私网/回环/链路本地/组播/保留/未指定/映射私网地址即整次拒绝。
- TLS 来自默认信任上下文，强制证书与主机名校验，且不继承 `SSLKEYLOGFILE`。
- 总 deadline 覆盖 DNS 之后各段：连接、TLS、发送、读取都重算剩余；DNS 后预算
  耗尽不得建连或发送。
- 响应由标准库 `http.client.HTTPResponse` 解析；本模块只限体积、查边界、关闭。
- 不跟随重定向、不读环境代理、失败不重试，错误不泄漏正文或密钥。
- 本地密钥文件只接受属主 0400/0600 常规文件。
"""

from __future__ import annotations

import os
import socket
import ssl
import sys
from pathlib import Path

import pytest

k_repo_root = Path(__file__).resolve().parents[2]
for str_path in (str(k_repo_root / "python"), str(k_repo_root / "worker")):
    if str_path not in sys.path:
        sys.path.insert(0, str_path)

from sp_worker import ai_responses_protocol as proto
from sp_worker import ai_responses_transport as transport

# 一个公网测试地址，仅作为伪造解析结果；测试不会真的连接。
k_global_ip = "93.184.216.34"


@pytest.fixture(autouse=True)
def _forbid_real_network(monkeypatch):
    """任何遗漏的伪造都会立刻失败，而不是访问真实网络。"""
    def _fail(*args, **kwargs):
        raise AssertionError("offline test attempted real network access")

    monkeypatch.setattr(socket, "getaddrinfo", _fail)
    monkeypatch.setattr(socket, "socket", _fail)


# ---------------------------------------------------------------------------
# 伪造网络与响应
# ---------------------------------------------------------------------------

class _FakeClock:
    """可手动推进的单调钟替身。"""

    def __init__(self, f_start: float = 1000.0) -> None:
        self.now = f_start

    def __call__(self) -> float:
        return self.now

    def advance(self, f_delta: float) -> None:
        self.now += f_delta


class _FakeSocket:
    """记录发送字节、按预置字节流回包的套接字替身。"""

    def __init__(self, net: "_FakeNetwork") -> None:
        self.net = net
        self.closed = False

    def settimeout(self, f_value: float) -> None:
        self.net.timeouts.append(f_value)

    def send(self, b_data: bytes) -> int:
        net = self.net
        if net.send_error is not None:
            raise net.send_error
        if net.send_partial is not None:
            n_take = min(len(b_data), net.send_partial)
            net.sent.extend(b_data[:n_take])
            net.send_partial -= n_take
            raise OSError("simulated partial send")
        net.sent.extend(b_data)
        return len(b_data)

    def recv(self, n_count: int) -> bytes:
        net = self.net
        if net.recv_error is not None:
            raise net.recv_error
        if not net.response:
            return b""
        b_chunk = net.response[:n_count]
        net.response = net.response[n_count:]
        return b_chunk

    def close(self) -> None:
        self.closed = True
        self.net.closed = True


class _FakeTlsContext:
    """记录 SNI，按需抛 TLS 错误或模拟握手耗时。"""

    def __init__(self, net: "_FakeNetwork") -> None:
        self.net = net

    def wrap_socket(self, raw: _FakeSocket,
                    server_hostname: str | None = None) -> _FakeSocket:
        self.net.server_hostnames.append(server_hostname)
        if self.net.clock is not None and self.net.tls_delay:
            self.net.clock.advance(self.net.tls_delay)
        if self.net.tls_error is not None:
            raise self.net.tls_error
        return raw


class _FakeNetwork:
    """集中管理一次调用会触达的 DNS/TCP/TLS 替身。"""

    def __init__(self, clock: _FakeClock | None = None) -> None:
        self.clock = clock
        self.entries = [(
            socket.AF_INET, socket.SOCK_STREAM, socket.IPPROTO_TCP,
            k_global_ip, 443)]
        self.response = b""
        self.resolve_delay = 0.0
        self.connect_delay = 0.0
        self.tls_delay = 0.0
        self.open_error: BaseException | None = None
        self.tls_error: BaseException | None = None
        self.send_error: BaseException | None = None
        self.send_partial: int | None = None
        self.recv_error: BaseException | None = None
        self.resolve_calls: list = []
        self.open_calls: list = []
        self.server_hostnames: list = []
        self.context_calls = 0
        self.timeouts: list = []
        self.sent = bytearray()
        self.closed = False

    def install(self, monkeypatch) -> None:
        monkeypatch.setattr(transport, "_resolve_addresses", self._resolve)
        monkeypatch.setattr(transport, "_open_tcp", self._open)
        monkeypatch.setattr(transport, "_make_ssl_context", self._make_context)
        if self.clock is not None:
            monkeypatch.setattr(transport, "_clock", self.clock)

    def _resolve(self, str_host: str, n_port: int) -> list:
        self.resolve_calls.append((str_host, n_port))
        if self.clock is not None and self.resolve_delay:
            self.clock.advance(self.resolve_delay)
        return transport._validate_resolved_addresses(list(self.entries))

    def _open(self, n_family: int, n_socktype: int, n_proto: int,
              str_ip: str, n_port: int, f_timeout: float) -> _FakeSocket:
        self.open_calls.append(
            (n_family, n_socktype, n_proto, str_ip, n_port, f_timeout))
        if self.open_error is not None:
            raise self.open_error
        sock = _FakeSocket(self)
        sock.settimeout(f_timeout)
        if self.clock is not None and self.connect_delay:
            self.clock.advance(self.connect_delay)
        return sock

    def _make_context(self) -> _FakeTlsContext:
        self.context_calls += 1
        return _FakeTlsContext(self)


def _entry(str_ip: str):
    """构造一条伪造的 getaddrinfo 记录。"""
    n_family = socket.AF_INET6 if ":" in str_ip else socket.AF_INET
    return (n_family, socket.SOCK_STREAM, socket.IPPROTO_TCP, str_ip, 443)


def _raw_response(n_status: int, lst_headers, b_body: bytes = b"") -> bytes:
    """按给定状态/头/正文拼一个 HTTP/1.1 响应。"""
    lst_lines = [f"HTTP/1.1 {n_status} Status"]
    for str_name, str_value in lst_headers:
        lst_lines.append(f"{str_name}: {str_value}")
    return ("\r\n".join(lst_lines) + "\r\n\r\n").encode("latin-1") + b_body


def _json_response(b_body: bytes, n_status: int = 200) -> bytes:
    """带 Content-Type/Length 的 JSON 响应。"""
    return _raw_response(n_status, [
        ("Content-Type", "application/json; charset=utf-8"),
        ("Content-Length", str(len(b_body))),
    ], b_body)


def _send(net: _FakeNetwork, **kwargs) -> transport.ResponsesHttpResult:
    """统一调用参数；测试默认使用明显假密钥。"""
    js_args = {
        "api_key": "sk-test-secret",
        "request_body": b'{"model":"m"}',
    }
    js_args.update(kwargs)
    return transport.send_responses_request(**js_args)


def _send_chat(net: _FakeNetwork, **kwargs) -> transport.ResponsesHttpResult:
    """Chat Completions 入口的调用参数；默认使用明显假密钥。"""
    js_args = {
        "api_key": "sk-test-secret",
        "request_body": b'{"model":"m"}',
    }
    js_args.update(kwargs)
    return transport.send_chat_completions_request(**js_args)


def _error_code(net: _FakeNetwork, **kwargs) -> transport.ResponsesTransportError:
    """执行并断言抛错，返回异常对象。"""
    with pytest.raises(transport.ResponsesTransportError) as exc_info:
        _send(net, **kwargs)
    return exc_info.value


def _chat_error_code(net: _FakeNetwork,
                     **kwargs) -> transport.ResponsesTransportError:
    """Chat 入口执行并断言抛错，返回异常对象。"""
    with pytest.raises(transport.ResponsesTransportError) as exc_info:
        _send_chat(net, **kwargs)
    return exc_info.value


def _request_parts(b_request: bytes):
    """拆出请求头行与正文。"""
    b_head, b_body = b_request.split(b"\r\n\r\n", 1)
    return b_head.split(b"\r\n"), b_body


# ---------------------------------------------------------------------------
# 请求：origin、路径、头、密钥
# ---------------------------------------------------------------------------

def test_sends_one_pinned_canonical_post(monkeypatch):
    """唯一一次 POST 只指向官方 origin/path，密钥只在 Authorization。"""
    net = _FakeNetwork()
    net.response = _json_response(b'{"ok":true}')
    net.install(monkeypatch)

    result = _send(net)

    assert result.http_status == 200
    assert result.body == b'{"ok":true}'
    assert result.content_type == "application/json"
    assert result.elapsed_s >= 0.0
    lst_head, b_body = _request_parts(bytes(net.sent))
    assert lst_head[0] == b"POST /v1/responses HTTP/1.1"
    assert b"Host: api.openai.com" in lst_head
    assert b"Authorization: Bearer sk-test-secret" in lst_head
    assert b"Content-Type: application/json" in lst_head
    assert b"Accept-Encoding: identity" in lst_head
    assert b_body == b'{"model":"m"}'

    # origin/path 不含用户信息、查询或片段；Host 不是数字地址。
    assert b"@" not in lst_head[0]
    assert b"?" not in lst_head[0]
    assert b"#" not in lst_head[0]
    assert b"Host: " + k_global_ip.encode() not in lst_head

    # 不读环境代理、不发 Cookie/Referer，且密钥只出现一次。
    b_lower = bytes(net.sent).lower()
    for b_forbidden in (b"proxy-", b"cookie", b"referer", b"x-forwarded"):
        assert b_forbidden not in b_lower
    assert bytes(net.sent).count(b"sk-test-secret") == 1

    # 只解析并连接一次，且连接的是已校验的数字地址。
    assert net.resolve_calls == [("api.openai.com", 443)]
    assert len(net.open_calls) == 1
    assert net.open_calls[0][3] == k_global_ip
    assert net.open_calls[0][4] == 443
    assert net.server_hostnames == ["api.openai.com"]
    assert net.context_calls == 1
    assert net.closed is True


@pytest.mark.parametrize("str_url", [
    None,
    "https://api.openai.com/v1",
    "https://api.openai.com/v1/",
    "https://api.openai.com:443/v1",
    "https://API.OPENAI.COM/v1/",
])
def test_accepts_canonical_base_url_variants(monkeypatch, str_url):
    """官方根及等价写法都落到同一 origin/path。"""
    net = _FakeNetwork()
    net.response = _json_response(b"{}")
    net.install(monkeypatch)

    _send(net, base_url=str_url)
    lst_head, _ = _request_parts(bytes(net.sent))
    assert lst_head[0] == b"POST /v1/responses HTTP/1.1"
    assert b"Host: api.openai.com" in lst_head


@pytest.mark.parametrize("str_url", [
    "http://api.openai.com/v1",
    "https://api.openai.com.evil.example/v1",
    "https://evil.example/v1",
    "https://api.openai.com/v2",
    "https://api.openai.com",
    "https://api.openai.com/v1/responses",
    "https://api.openai.com:8443/v1",
    "https://user:pass@api.openai.com/v1",
    "https://api.openai.com/v1?x=1",
    "https://api.openai.com/v1#frag",
])
def test_rejects_non_canonical_base_url_before_network(monkeypatch, str_url):
    """非官方根在解析/建连前拒绝。"""
    net = _FakeNetwork()
    net.install(monkeypatch)

    exc = _error_code(net, base_url=str_url)

    assert exc.code == transport.k_err_invalid_base_url
    assert net.resolve_calls == []
    assert net.open_calls == []
    assert net.sent == b""
    assert str_url not in str(exc)


# ---------------------------------------------------------------------------
# 显式可信替代端点：r4.codes
# ---------------------------------------------------------------------------

def test_approved_r4codes_uses_matching_host_sni_and_one_post(monkeypatch):
    """获批端点使用其自身 canonical Host/SNI，且只发一条 /v1/responses。"""
    net = _FakeNetwork()
    net.response = _json_response(b"{}")
    net.install(monkeypatch)

    result = _send(net, approved_base_url=proto.k_approved_r4codes_base_url)

    assert result.http_status == 200
    lst_head, _ = _request_parts(bytes(net.sent))
    assert lst_head[0] == b"POST /v1/responses HTTP/1.1"
    assert b"Host: api.r4.codes" in lst_head
    assert b"Host: api.openai.com" not in lst_head
    assert b"Authorization: Bearer sk-test-secret" in lst_head
    assert bytes(net.sent).count(b"POST /v1/responses") == 1
    assert b"api.openai.com" not in bytes(net.sent)
    assert net.resolve_calls == [("api.r4.codes", 443)]
    assert len(net.open_calls) == 1
    assert net.open_calls[0][3] == k_global_ip
    assert net.server_hostnames == ["api.r4.codes"]


@pytest.mark.parametrize("str_url", [
    "http://api.r4.codes/v1",
    "https://api.r4.codes/v1/",
    "https://api.r4.codes/v2",
    "https://api.r4.codes",
    "https://api.r4.codes/v1/responses",
    "https://api.r4.codes:8443/v1",
    "https://user:pass@api.r4.codes/v1",
    "https://api.r4.codes/v1?x=1",
    "https://api.r4.codes/v1#frag",
    "https://api.r4.codes.evil.example/v1",
    "https://evil.example/v1",
    "https://api.openai.com/v1/",
])
def test_approved_spoofed_url_cannot_receive_key(monkeypatch, str_url):
    """非精确可信根在解析/建连前拒绝，密钥不会发出。"""
    net = _FakeNetwork()
    net.install(monkeypatch)

    exc = _error_code(net, approved_base_url=str_url)

    assert exc.code == transport.k_err_invalid_base_url
    assert exc.outcome == transport.k_outcome_not_sent
    assert net.resolve_calls == []
    assert net.open_calls == []
    assert net.sent == b""
    assert "sk-test-secret" not in str(exc)
    assert str_url not in str(exc)


def test_r4codes_via_unapproved_base_url_cannot_receive_key(monkeypatch):
    """默认 base_url 入口不因新增绑定而接受 r4.codes。"""
    net = _FakeNetwork()
    net.install(monkeypatch)

    exc = _error_code(net, base_url=proto.k_approved_r4codes_base_url)

    assert exc.code == transport.k_err_invalid_base_url
    assert net.resolve_calls == []
    assert net.open_calls == []
    assert net.sent == b""
    assert "sk-test-secret" not in str(exc)


def test_both_base_url_sources_rejected(monkeypatch):
    """官方 base_url 与 approved_base_url 同时给出即歧义拒绝。"""
    net = _FakeNetwork()
    net.install(monkeypatch)

    exc = _error_code(
        net, base_url=proto.k_default_base_url,
        approved_base_url=proto.k_approved_r4codes_base_url)

    assert exc.code == transport.k_err_invalid_base_url
    assert net.resolve_calls == []
    assert net.open_calls == []
    assert net.sent == b""


def test_approved_r4codes_private_dns_cannot_receive_key(monkeypatch):
    """获批主机解析到私网地址时整次拒绝，密钥不会发出。"""
    net = _FakeNetwork()
    net.entries = [_entry("10.0.0.1")]
    net.install(monkeypatch)

    exc = _error_code(net, approved_base_url=proto.k_approved_r4codes_base_url)

    assert exc.code == transport.k_err_dns_non_global
    assert exc.outcome == transport.k_outcome_not_sent
    assert net.open_calls == []
    assert net.sent == b""
    assert "sk-test-secret" not in str(exc)


def test_approved_r4codes_no_fallback_on_429(monkeypatch):
    """获批端点 429 只返回错误，不重试也不回退到官方端点。"""
    net = _FakeNetwork()
    net.response = _json_response(b'{"error":"provider-secret"}', 429)
    net.install(monkeypatch)

    exc = _error_code(net, approved_base_url=proto.k_approved_r4codes_base_url)

    assert exc.code == transport.k_err_http_status
    assert exc.http_status == 429
    assert exc.outcome == transport.k_outcome_response
    assert net.resolve_calls == [("api.r4.codes", 443)]
    assert len(net.open_calls) == 1
    assert bytes(net.sent).count(b"POST /v1/responses") == 1
    assert b"api.openai.com" not in bytes(net.sent)
    assert "provider-secret" not in str(exc)


@pytest.mark.parametrize("b_body, str_expected_code", [
    (b'{"object":"response","status":"completed","model":"actual-model",'
     b'"output":[{"type":"message","status":"completed","role":"assistant",'
     b'"content":[{"type":"output_text","text":"{}"}]}]}',
     proto.k_err_model_mismatch),
    (b'{"object":"response","status":"completed","model":"m",'
     b'"output":[{"type":"message","status":"completed","role":"assistant",'
     b'"content":[{"type":"output_text","text":"not-json"}]}]}',
     proto.k_err_invalid_json),
])
def test_approved_r4codes_parser_rejection_does_not_fallback(
        monkeypatch, b_body, str_expected_code):
    """模型/Schema 解析失败发生在拿到 2xx 之后，不触发端点回退。"""
    net = _FakeNetwork()
    net.response = _json_response(b_body)
    net.install(monkeypatch)

    result = _send(net, approved_base_url=proto.k_approved_r4codes_base_url)
    assert result.http_status == 200

    str_expected_model = (
        "expected-model" if str_expected_code == proto.k_err_model_mismatch
        else "m")
    with pytest.raises(proto.ResponsesProtocolError) as exc_info:
        proto.parse_responses_response(
            result.body, expected_model=str_expected_model)
    assert exc_info.value.code == str_expected_code

    assert len(net.open_calls) == 1
    assert net.resolve_calls == [("api.r4.codes", 443)]
    assert bytes(net.sent).count(b"POST /v1/responses") == 1
    assert b"api.openai.com" not in bytes(net.sent)


# ---------------------------------------------------------------------------
# Chat Completions：固定 /v1/chat/completions，共用同一传输
# ---------------------------------------------------------------------------

def test_chat_completions_sends_one_pinned_post(monkeypatch):
    """唯一一次 POST 精确指向官方 /v1/chat/completions，不碰 Responses 路径。"""
    net = _FakeNetwork()
    net.response = _json_response(b'{"ok":true}')
    net.install(monkeypatch)

    result = _send_chat(net)

    assert result.http_status == 200
    assert result.body == b'{"ok":true}'
    assert result.content_type == "application/json"
    lst_head, b_body = _request_parts(bytes(net.sent))
    assert lst_head[0] == b"POST /v1/chat/completions HTTP/1.1"
    assert b"Host: api.openai.com" in lst_head
    assert b"Authorization: Bearer sk-test-secret" in lst_head
    assert b"Content-Type: application/json" in lst_head
    assert b"Accept-Encoding: identity" in lst_head
    assert b_body == b'{"model":"m"}'

    # 绝不出现 Responses 路径；密钥只出现一次。
    assert b"/v1/responses" not in bytes(net.sent)
    assert bytes(net.sent).count(b"POST ") == 1
    assert bytes(net.sent).count(b"sk-test-secret") == 1

    assert net.resolve_calls == [("api.openai.com", 443)]
    assert len(net.open_calls) == 1
    assert net.open_calls[0][3] == k_global_ip
    assert net.server_hostnames == ["api.openai.com"]
    assert net.context_calls == 1
    assert net.closed is True


def test_chat_completions_approved_r4codes_exact_origin(monkeypatch):
    """获批 r4 绑定使用其自身 Host/SNI，路径仍是精确的 chat completions。"""
    net = _FakeNetwork()
    net.response = _json_response(b"{}")
    net.install(monkeypatch)

    result = _send_chat(net, approved_base_url=proto.k_approved_r4codes_base_url)

    assert result.http_status == 200
    lst_head, _ = _request_parts(bytes(net.sent))
    assert lst_head[0] == b"POST /v1/chat/completions HTTP/1.1"
    assert b"Host: api.r4.codes" in lst_head
    assert b"Host: api.openai.com" not in lst_head
    assert b"Authorization: Bearer sk-test-secret" in lst_head
    assert bytes(net.sent).count(b"POST /v1/chat/completions") == 1
    assert b"api.openai.com" not in bytes(net.sent)
    assert b"/v1/responses" not in bytes(net.sent)
    assert net.resolve_calls == [("api.r4.codes", 443)]
    assert len(net.open_calls) == 1
    assert net.open_calls[0][3] == k_global_ip
    assert net.server_hostnames == ["api.r4.codes"]


@pytest.mark.parametrize("str_url", [
    "http://api.openai.com/v1",
    "https://api.openai.com.evil.example/v1",
    "https://evil.example/v1",
    "https://api.openai.com/v2",
    "https://api.openai.com/v1/responses",
    "https://api.openai.com/v1/chat/completions",
    "https://api.openai.com:8443/v1",
    "https://user:pass@api.openai.com/v1",
    "https://api.openai.com/v1?x=1",
    "https://api.openai.com/v1#frag",
])
def test_chat_completions_rejects_unapproved_base_url_before_network(
        monkeypatch, str_url):
    """任何非官方根变体（含已带路径）都在解析/建连前拒绝。"""
    net = _FakeNetwork()
    net.install(monkeypatch)

    exc = _chat_error_code(net, base_url=str_url)

    assert exc.code == transport.k_err_invalid_base_url
    assert exc.outcome == transport.k_outcome_not_sent
    assert net.resolve_calls == []
    assert net.open_calls == []
    assert net.sent == b""
    assert str_url not in str(exc)


@pytest.mark.parametrize("str_url", [
    "http://api.r4.codes/v1",
    "https://api.r4.codes/v1/",
    "https://api.r4.codes/v1/chat/completions",
    "https://api.r4.codes/v2",
    "https://user:pass@api.r4.codes/v1",
    "https://api.r4.codes.evil.example/v1",
    "https://evil.example/v1",
])
def test_chat_completions_approved_spoof_cannot_receive_key(
        monkeypatch, str_url):
    """非精确获批根同样在发送前拒绝，且不回退到默认端点。"""
    net = _FakeNetwork()
    net.install(monkeypatch)

    exc = _chat_error_code(net, approved_base_url=str_url)

    assert exc.code == transport.k_err_invalid_base_url
    assert exc.outcome == transport.k_outcome_not_sent
    assert net.resolve_calls == []
    assert net.open_calls == []
    assert net.sent == b""
    assert "sk-test-secret" not in str(exc)
    assert str_url not in str(exc)


def test_chat_completions_r4_via_plain_base_url_rejected(monkeypatch):
    """默认 base_url 入口不因 Chat 入口而接受 r4.codes。"""
    net = _FakeNetwork()
    net.install(monkeypatch)

    exc = _chat_error_code(net, base_url=proto.k_approved_r4codes_base_url)

    assert exc.code == transport.k_err_invalid_base_url
    assert net.resolve_calls == []
    assert net.open_calls == []
    assert net.sent == b""


def test_chat_completions_no_fallback_on_429(monkeypatch):
    """Chat 入口 429 只返回错误，不重试也不回退到官方端点。"""
    net = _FakeNetwork()
    net.response = _json_response(b'{"error":"provider-secret"}', 429)
    net.install(monkeypatch)

    exc = _chat_error_code(net, approved_base_url=proto.k_approved_r4codes_base_url)

    assert exc.code == transport.k_err_http_status
    assert exc.http_status == 429
    assert exc.outcome == transport.k_outcome_response
    assert net.resolve_calls == [("api.r4.codes", 443)]
    assert len(net.open_calls) == 1
    assert bytes(net.sent).count(b"POST /v1/chat/completions") == 1
    assert b"api.openai.com" not in bytes(net.sent)
    assert "provider-secret" not in str(exc)


def test_chat_completions_redirect_not_followed(monkeypatch):
    """Chat 入口同样不跟随 3xx、不建第二条连接。"""
    net = _FakeNetwork()
    net.response = _raw_response(302, [
        ("Location", "https://evil.example/steal"),
        ("Content-Length", "0"),
    ])
    net.install(monkeypatch)

    exc = _chat_error_code(net)

    assert exc.code == transport.k_err_redirect
    assert exc.http_status == 302
    assert len(net.open_calls) == 1
    assert "evil.example" not in str(exc)
    assert net.closed is True


def test_public_entry_points_expose_no_path_parameter(monkeypatch):
    """两个公开入口参数完全一致，且都不接受任意路径。"""
    import inspect

    sig_responses = inspect.signature(transport.send_responses_request)
    sig_chat = inspect.signature(transport.send_chat_completions_request)
    assert list(sig_responses.parameters) == list(sig_chat.parameters)
    for str_name in sig_responses.parameters:
        assert "path" not in str_name.lower()
    assert sig_responses.parameters["timeout_s"].default == \
        transport.k_default_timeout_s
    assert sig_chat.parameters["timeout_s"].default == \
        transport.k_default_timeout_s
    assert sig_responses.parameters["max_request_bytes"].default == \
        transport.k_default_max_request_bytes
    assert sig_chat.parameters["max_response_bytes"].default == \
        transport.k_default_max_response_bytes


def test_internal_path_injection_rejected_before_network(monkeypatch):
    """即使是私有核心，也只接受两个固定路径常量。"""
    net = _FakeNetwork()
    net.install(monkeypatch)

    with pytest.raises(transport.ResponsesTransportError) as exc_info:
        transport._send_pinned_request(
            api_key="sk-test-secret",
            request_body=b"{}",
            base_url=None,
            approved_base_url=None,
            timeout_s=transport.k_default_timeout_s,
            max_request_bytes=transport.k_default_max_request_bytes,
            max_response_bytes=transport.k_default_max_response_bytes,
            str_path="/v1/evil",
        )

    assert exc_info.value.code == transport.k_err_invalid_request
    assert net.resolve_calls == []
    assert net.open_calls == []
    assert net.sent == b""


# ---------------------------------------------------------------------------
# 不重试、不跟随重定向、错误不回显正文
# ---------------------------------------------------------------------------

@pytest.mark.parametrize("n_status", [429, 500, 503])
def test_no_retry_on_http_error_and_body_not_exposed(monkeypatch, n_status):
    """429/5xx 只发一次，正文不进入异常。"""
    net = _FakeNetwork()
    net.response = _json_response(b'{"error":"provider-secret-body"}', n_status)
    net.install(monkeypatch)

    exc = _error_code(net)

    assert exc.code == transport.k_err_http_status
    assert exc.http_status == n_status
    assert exc.outcome == transport.k_outcome_response
    assert len(net.open_calls) == 1
    assert bytes(net.sent).count(b"POST /v1/responses") == 1
    assert "provider-secret-body" not in str(exc)
    assert "sk-test-secret" not in str(exc)


@pytest.mark.parametrize("n_status", [301, 302, 307, 308])
def test_redirect_is_rejected_without_follow(monkeypatch, n_status):
    """任何 3xx 都不跟随，也不建立第二条连接。"""
    net = _FakeNetwork()
    net.response = _raw_response(n_status, [
        ("Location", "https://evil.example/steal"),
        ("Content-Length", "0"),
    ])
    net.install(monkeypatch)

    exc = _error_code(net)

    assert exc.code == transport.k_err_redirect
    assert exc.http_status == n_status
    assert exc.outcome == transport.k_outcome_response
    assert len(net.open_calls) == 1
    assert "evil.example" not in str(exc)
    assert net.closed is True


def test_send_and_read_failures_are_unknown_and_not_retried(monkeypatch):
    """发送/读取阶段失败标 unknown，且只尝试一次。"""
    net = _FakeNetwork()
    net.send_error = ConnectionResetError("secret-reset")
    net.install(monkeypatch)
    exc = _error_code(net)
    assert exc.code == transport.k_err_send
    assert exc.outcome == transport.k_outcome_unknown
    assert len(net.open_calls) == 1
    assert "secret-reset" not in str(exc)

    net = _FakeNetwork()
    net.send_partial = 8
    net.install(monkeypatch)
    exc = _error_code(net)
    assert exc.code == transport.k_err_send
    assert exc.outcome == transport.k_outcome_unknown
    assert len(net.sent) == 8
    assert len(net.open_calls) == 1

    net = _FakeNetwork()
    net.recv_error = socket.timeout("x")
    net.install(monkeypatch)
    exc = _error_code(net)
    assert exc.code == transport.k_err_timeout
    assert exc.outcome == transport.k_outcome_unknown
    assert len(net.open_calls) == 1
    assert net.closed is True


def test_connect_timeout_is_not_sent(monkeypatch):
    """TCP 建连超时不在远端产生请求。"""
    net = _FakeNetwork()
    net.open_error = socket.timeout("x")
    net.install(monkeypatch)

    exc = _error_code(net)

    assert exc.code == transport.k_err_timeout
    assert exc.outcome == transport.k_outcome_not_sent
    assert net.sent == b""
    assert len(net.open_calls) == 1


# ---------------------------------------------------------------------------
# DNS：全部地址必须全局单播
# ---------------------------------------------------------------------------

@pytest.mark.parametrize("str_ip", [
    "10.0.0.1",
    "127.0.0.1",
    "169.254.1.1",
    "224.0.0.1",
    "0.0.0.0",
    "240.0.0.1",
    "100.64.0.1",
    "198.18.0.1",
    "192.0.2.1",
    "::1",
    "fe80::1",
    "ff02::1",
    "::",
    "::ffff:10.0.0.1",
])
def test_rejects_non_global_addresses(str_ip):
    """私网/回环/链路本地/组播/保留/未指定/映射私网都拒绝。"""
    with pytest.raises(transport.ResponsesTransportError) as exc_info:
        transport._validate_resolved_addresses([_entry(str_ip)])
    assert exc_info.value.code == transport.k_err_dns_non_global


def test_rejects_mixed_and_accepts_global_dns():
    """同一主机混入私网地址整次拒绝；全全局地址去重放行。"""
    with pytest.raises(transport.ResponsesTransportError) as exc_info:
        transport._validate_resolved_addresses([
            _entry("8.8.8.8"), _entry("10.0.0.1")])
    assert exc_info.value.code == transport.k_err_dns_non_global

    lst_out = transport._validate_resolved_addresses([
        _entry("8.8.8.8"), _entry("8.8.8.8"),
        _entry("2001:4860:4860::8888")])
    assert [entry[3] for entry in lst_out] == [
        "8.8.8.8", "2001:4860:4860::8888"]


def test_empty_dns_is_rejected():
    """没有可用地址即解析失败。"""
    with pytest.raises(transport.ResponsesTransportError) as exc_info:
        transport._validate_resolved_addresses([])
    assert exc_info.value.code == transport.k_err_dns


def test_full_send_rejects_private_resolution_before_connect(monkeypatch):
    """真实发送路径同样在连接前拒绝私网解析。"""
    net = _FakeNetwork()
    net.entries = [_entry("10.0.0.1")]
    net.install(monkeypatch)

    exc = _error_code(net)

    assert exc.code == transport.k_err_dns_non_global
    assert exc.outcome == transport.k_outcome_not_sent
    assert net.open_calls == []
    assert net.sent == b""


# ---------------------------------------------------------------------------
# TLS：默认信任、SNI、失败分类
# ---------------------------------------------------------------------------

def test_tls_context_uses_default_trust_and_verification():
    """默认信任 + 强制证书/主机名校验，并加载系统 CA。"""
    context = transport._make_ssl_context()

    assert isinstance(context, ssl.SSLContext)
    assert context.check_hostname is True
    assert context.verify_mode == ssl.CERT_REQUIRED
    assert context.verify_mode != ssl.CERT_NONE
    assert context.cert_store_stats()["x509_ca"] > 0


def test_tls_context_does_not_inherit_sslkeylogfile(tmp_path, monkeypatch):
    """SSLKEYLOGFILE 不被继承；不建网、不握手、也不创建 keylog 文件。"""
    path_keylog = tmp_path / "tls-secrets.log"
    monkeypatch.setenv("SSLKEYLOGFILE", str(path_keylog))

    context = transport._make_ssl_context()

    assert getattr(context, "keylog_filename", None) is None
    assert not path_keylog.exists()
    assert context.check_hostname is True
    assert context.verify_mode == ssl.CERT_REQUIRED
    assert context.cert_store_stats()["x509_ca"] > 0


def test_tls_failure_is_not_sent_and_hides_detail(monkeypatch):
    """证书失败在建连阶段拒绝，不回显底层异常文本。"""
    net = _FakeNetwork()
    net.tls_error = ssl.SSLCertVerificationError("secret-cert-detail")
    net.install(monkeypatch)

    exc = _error_code(net)

    assert exc.code == transport.k_err_tls
    assert exc.outcome == transport.k_outcome_not_sent
    assert net.sent == b""
    assert "secret-cert-detail" not in str(exc)
    assert net.closed is True


# ---------------------------------------------------------------------------
# 总 deadline：DNS 后每段重算
# ---------------------------------------------------------------------------

def test_dns_exhaustion_prevents_connect_and_send(monkeypatch):
    """DNS 后预算已耗尽：不建连、不发送。"""
    clock = _FakeClock()
    net = _FakeNetwork(clock=clock)
    net.resolve_delay = 200.0
    net.install(monkeypatch)

    exc = _error_code(net, timeout_s=100.0)

    assert exc.code == transport.k_err_timeout
    assert exc.outcome == transport.k_outcome_not_sent
    assert net.open_calls == []
    assert net.sent == b""


def test_connect_and_tls_use_recomputed_remaining(monkeypatch):
    """连接/TLS 使用重算后的剩余时间，而不是各自整份 timeout。"""
    clock = _FakeClock()
    net = _FakeNetwork(clock=clock)
    net.resolve_delay = 30.0
    net.connect_delay = 20.0
    net.response = _json_response(b"{}")
    net.install(monkeypatch)

    result = _send(net, timeout_s=100.0)

    # 握手前的连接预算约 70 秒，TLS 预算约 50 秒；都不是 100 秒。
    assert 69.0 <= net.open_calls[0][5] < 71.0
    assert len(net.timeouts) >= 2
    assert 69.0 <= net.timeouts[0] < 71.0
    assert 49.0 <= net.timeouts[1] < 51.0
    assert net.timeouts[1] < net.timeouts[0]
    assert all(f_value < 100.0 for f_value in net.timeouts)
    # fake clock 显示本次调用总耗时约 50 秒。
    assert 49.0 <= result.elapsed_s < 51.0


def test_tls_exhaustion_prevents_send(monkeypatch):
    """TLS 握手耗尽预算后不再发送任何请求字节。"""
    clock = _FakeClock()
    net = _FakeNetwork(clock=clock)
    net.tls_delay = 200.0
    net.install(monkeypatch)

    exc = _error_code(net, timeout_s=100.0)

    assert exc.code == transport.k_err_timeout
    assert exc.outcome == transport.k_outcome_not_sent
    assert net.sent == b""
    assert len(net.open_calls) == 1


# ---------------------------------------------------------------------------
# 参数：超大 timeout、memoryview 上限、密钥
# ---------------------------------------------------------------------------

@pytest.mark.parametrize("value_timeout", [10 ** 1000, -(10 ** 1000)])
def test_huge_int_timeout_rejected_without_overflow(monkeypatch, value_timeout):
    """超大 int 先比较范围，不能先 float() 触发 OverflowError。"""
    net = _FakeNetwork()
    net.install(monkeypatch)

    exc = _error_code(net, timeout_s=value_timeout)

    assert exc.code == transport.k_err_invalid_request
    assert net.resolve_calls == []


@pytest.mark.parametrize("value_timeout", [
    0,
    0.5,
    120.5,
    float("nan"),
    float("inf"),
    True,
    "120",
])
def test_timeout_range_and_type(monkeypatch, value_timeout):
    """超时必须在 1..120 秒且为有限数。"""
    net = _FakeNetwork()
    net.install(monkeypatch)

    exc = _error_code(net, timeout_s=value_timeout)

    assert exc.code == transport.k_err_invalid_request
    assert net.resolve_calls == []


def test_memoryview_limit_checked_before_copy(monkeypatch):
    """memoryview 先看 .nbytes 上限，超限时不复制。"""
    net = _FakeNetwork()
    net.install(monkeypatch)
    lst_copied = []

    def fn_spy(*args, **kwargs):
        lst_copied.append(1)
        raise AssertionError("copy attempted before size check")

    monkeypatch.setattr(transport, "bytes", fn_spy, raising=False)
    exc = _error_code(
        net, request_body=memoryview(bytearray(100)), max_request_bytes=10)

    assert exc.code == transport.k_err_capacity_exceeded
    assert lst_copied == []
    assert net.resolve_calls == []


@pytest.mark.parametrize("value_body", [b"", bytearray(), memoryview(b""),
                                        "", None])
def test_invalid_request_body_rejected(monkeypatch, value_body):
    """空/非字节请求体在解析前拒绝。"""
    net = _FakeNetwork()
    net.install(monkeypatch)

    exc = _error_code(net, request_body=value_body)

    assert exc.code == transport.k_err_invalid_request
    assert net.resolve_calls == []


@pytest.mark.parametrize("value_key", [
    "",
    "sk key",
    "sk\nkey",
    "sk\r\nkey",
    "sk\u00e9key",
    "a" * 513,
    123,
    None,
])
def test_invalid_api_key_rejected_before_network(monkeypatch, value_key):
    """空/空白/控制/非 ASCII/超长密钥在解析前拒绝。"""
    net = _FakeNetwork()
    net.install(monkeypatch)

    exc = _error_code(net, api_key=value_key)

    assert exc.code == transport.k_err_invalid_api_key
    assert net.resolve_calls == []
    assert net.open_calls == []


# ---------------------------------------------------------------------------
# 响应：标准库 HTTPResponse + 本模块体积/关闭
# ---------------------------------------------------------------------------

def test_chunked_response_is_decoded_by_stdlib(monkeypatch):
    """chunked + 扩展 + trailer 由标准库还原。"""
    net = _FakeNetwork()
    b_body = (b"4;ext=1\r\n{\"a\"\r\n3\r\n:1}\r\n"
              b"0\r\nX-Trailer: x\r\n\r\n")
    net.response = _raw_response(200, [
        ("Content-Type", "application/json"),
        ("Transfer-Encoding", "chunked"),
    ], b_body)
    net.install(monkeypatch)

    result = _send(net)

    assert result.body == b'{"a":1}'
    assert net.closed is True


@pytest.mark.parametrize("str_kind", ["content-length", "chunked", "close"])
def test_response_over_limit_closes(monkeypatch, str_kind):
    """三种 framing 的正文超限都关闭并拒绝。"""
    net = _FakeNetwork()
    if str_kind == "content-length":
        net.response = _raw_response(200, [
            ("Content-Type", "application/json"),
            ("Content-Length", "9999"),
        ])
    elif str_kind == "chunked":
        b_chunk = b"a" * 32
        net.response = _raw_response(200, [
            ("Content-Type", "application/json"),
            ("Transfer-Encoding", "chunked"),
        ], f"{len(b_chunk):x}\r\n".encode() + b_chunk + b"\r\n0\r\n\r\n")
    else:
        net.response = _raw_response(200, [
            ("Content-Type", "application/json"),
        ], b"a" * 32)
    net.install(monkeypatch)

    exc = _error_code(net, max_response_bytes=16)

    assert exc.code == transport.k_err_response_too_large
    assert exc.outcome == transport.k_outcome_response
    assert net.closed is True


def test_truncated_content_length_is_unknown(monkeypatch):
    """声明长度未读满即 EOF 视为截断。"""
    net = _FakeNetwork()
    net.response = (b"HTTP/1.1 200 OK\r\n"
                    b"Content-Type: application/json\r\n"
                    b"Content-Length: 10\r\n\r\n{\"a\"")
    net.install(monkeypatch)

    exc = _error_code(net)

    assert exc.code == transport.k_err_response_truncated
    assert exc.outcome == transport.k_outcome_unknown


def test_truncated_chunked_is_unknown(monkeypatch):
    """chunked 分块未读满即 EOF 视为截断。"""
    net = _FakeNetwork()
    net.response = _raw_response(200, [
        ("Content-Type", "application/json"),
        ("Transfer-Encoding", "chunked"),
    ], b"a\r\nxy")
    net.install(monkeypatch)

    exc = _error_code(net)

    assert exc.code == transport.k_err_response_truncated
    assert exc.outcome == transport.k_outcome_unknown


@pytest.mark.parametrize("b_response", [
    b"NOTHTTP 200 OK\r\n\r\n",
    b"HTTP/1.1 200 OK\r\nContent-Length: 1\r\nContent-Length: 2\r\n\r\nx",
    b"HTTP/1.1 200 OK\r\nContent-Length: 1\r\nTransfer-Encoding: chunked\r\n\r\nx",
    b"HTTP/1.1 200 OK\r\nTransfer-Encoding: gzip\r\n\r\nx",
])
def test_malformed_headers_rejected(monkeypatch, b_response):
    """坏状态行/头/长度矛盾/未知 TE 都结构化拒绝。"""
    net = _FakeNetwork()
    net.response = b_response
    net.install(monkeypatch)

    exc = _error_code(net)

    assert exc.code in (
        transport.k_err_response_malformed,
        transport.k_err_content_encoding,
    )
    assert net.closed is True


def test_remote_disconnect_before_status_is_unknown(monkeypatch):
    """请求已发出但对端未回状态即断开。"""
    net = _FakeNetwork()
    net.response = b""
    net.install(monkeypatch)

    exc = _error_code(net)

    assert exc.code == transport.k_err_response_truncated
    assert exc.outcome == transport.k_outcome_unknown


@pytest.mark.parametrize("lst_headers,str_code", [
    ([("Content-Type", "text/event-stream"),
      ("Content-Length", "0")], transport.k_err_streaming),
    ([("Content-Type", "text/html"),
      ("Content-Length", "2")], transport.k_err_content_type),
    ([("Content-Type", "application/json"),
      ("Content-Encoding", "gzip"),
      ("Content-Length", "2")], transport.k_err_content_encoding),
])
def test_streaming_non_json_and_encoding_rejected(monkeypatch,
                                                  lst_headers, str_code):
    """流式、非 JSON、压缩正文不交给解析器。"""
    net = _FakeNetwork()
    net.response = _raw_response(200, lst_headers, b"{}")
    net.install(monkeypatch)

    exc = _error_code(net)

    assert exc.code == str_code
    assert net.closed is True


# ---------------------------------------------------------------------------
# 本地密钥文件
# ---------------------------------------------------------------------------

def _write_key_file(path: Path, b_data: bytes = b"sk-file-key\n",
                    n_mode: int = 0o400) -> Path:
    """写文件并显式收紧权限。"""
    path.write_bytes(b_data)
    path.chmod(n_mode)
    return path


@pytest.mark.parametrize("n_mode", [0o400, 0o600])
def test_loads_owner_only_key_files(tmp_path, n_mode):
    """0400/0600 的属主常规文件可读，并去掉单个尾部换行。"""
    path = _write_key_file(tmp_path / "key", n_mode=n_mode)
    assert transport.load_api_key_from_file(path) == "sk-file-key"


@pytest.mark.parametrize("b_data", [b"sk-k", b"sk-k\n", b"sk-k\r\n", b"sk-k\r"])
def test_trims_one_trailing_newline(tmp_path, b_data):
    """只去掉一个尾部换行/回车，不处理内部空白。"""
    path = _write_key_file(tmp_path / "key", b_data=b_data)
    assert transport.load_api_key_from_file(path) == "sk-k"


@pytest.mark.parametrize("n_mode", [
    0o644, 0o640, 0o444, 0o660, 0o604, 0o410, 0o601,
])
def test_rejects_insecure_file_modes(tmp_path, n_mode):
    """非属主独占权限拒绝，且不回显内容。"""
    path = _write_key_file(tmp_path / "key", n_mode=n_mode)

    with pytest.raises(transport.ResponsesTransportError) as exc_info:
        transport.load_api_key_from_file(path)

    assert exc_info.value.code == transport.k_err_api_key_file_unsafe
    assert "sk-file-key" not in str(exc_info.value)


def test_rejects_symlink_fifo_and_directory(tmp_path):
    """符号链接、FIFO、目录都不是可接受的密钥文件。"""
    path_target = _write_key_file(tmp_path / "target")
    path_link = tmp_path / "link"
    path_link.symlink_to(path_target)
    with pytest.raises(transport.ResponsesTransportError) as exc_info:
        transport.load_api_key_from_file(path_link)
    assert exc_info.value.code in (
        transport.k_err_api_key_file_unsafe,
        transport.k_err_api_key_file_unreadable,
    )

    path_fifo = tmp_path / "fifo"
    os.mkfifo(path_fifo)
    with pytest.raises(transport.ResponsesTransportError) as exc_info:
        transport.load_api_key_from_file(path_fifo)
    assert exc_info.value.code == transport.k_err_api_key_file_unsafe

    with pytest.raises(transport.ResponsesTransportError) as exc_info:
        transport.load_api_key_from_file(tmp_path)
    assert exc_info.value.code == transport.k_err_api_key_file_unsafe


def test_rejects_oversized_empty_and_invalid_content(tmp_path):
    """超限、空、内部换行、非 UTF-8 内容都拒绝。"""
    path_big = _write_key_file(
        tmp_path / "big",
        b_data=b"a" * (transport.k_default_api_key_file_bytes + 1))
    with pytest.raises(transport.ResponsesTransportError) as exc_info:
        transport.load_api_key_from_file(path_big)
    assert exc_info.value.code == transport.k_err_api_key_file_too_large

    for n_index, b_data in enumerate((b"", b"\n", b"sk\nkey\n", b"\xff\xfe")):
        path = _write_key_file(tmp_path / f"bad{n_index}", b_data=b_data)
        with pytest.raises(transport.ResponsesTransportError) as exc_info:
            transport.load_api_key_from_file(path)
        assert exc_info.value.code == transport.k_err_api_key_file


def test_missing_key_file_is_unreadable(tmp_path):
    """不存在路径按不可读拒绝。"""
    with pytest.raises(transport.ResponsesTransportError) as exc_info:
        transport.load_api_key_from_file(tmp_path / "missing")
    assert exc_info.value.code == transport.k_err_api_key_file_unreadable


# ---------------------------------------------------------------------------
# 未启用状态
# ---------------------------------------------------------------------------

def test_transport_is_not_live_enabled_or_scheduled():
    """本模块未接入服务，也没有 cron/调度入口。"""
    assert transport.k_live_enabled is False
    lst_names = [str_name.lower() for str_name in vars(transport)]
    assert not any("cron" in str_name for str_name in lst_names)
    assert not any("schedul" in str_name for str_name in lst_names)
