"""接入层安全测试：TLS 握手总时长上限与 CORS 允许来源（§8）。

需要已编译的 storage-server（分布式引擎，无需数据库）；用自签证书启用 TLS。
"""

from __future__ import annotations

import os
import socket
import ssl
import subprocess
import time

import pytest
import requests
import urllib3

# 自签证书仅用于测试环境：关闭校验告警噪音（不影响生产配置）。
urllib3.disable_warnings(urllib3.exceptions.InsecureRequestWarning)

from sp_server import (server_bin_or_skip, launch_server, terminate,
                       create_project, issue_token)

# 模块级 gate：缺二进制时跳过；SP_TEST_SERVER_BIN 配错或 SP_REQUIRE_SERVER_BIN=1
#   时为硬错误（语义见 sp_server.server_bin_or_skip）。
server_bin_or_skip()

k_allowed_origin = "https://ui.example.com"


@pytest.fixture(scope="module")
def tls_server(tmp_path_factory):
    """自签证书 + 1 秒握手超时 + CORS 允许来源的 TLS 服务端。"""
    path_cert = tmp_path_factory.mktemp("tls") / "cert.pem"
    path_key = tmp_path_factory.mktemp("tls") / "key.pem"
    subprocess.run(
        ["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes",
         "-keyout", str(path_key), "-out", str(path_cert), "-days", "2",
         "-subj", "/CN=127.0.0.1"],
        check=True, capture_output=True)

    path_root = tmp_path_factory.mktemp("tls-root")
    # 引导须在服务启动前完成（引擎持有 RocksDB 锁）。
    str_project = create_project("tls-cors", path_root)
    str_token = issue_token(str_project, path_root, b_write=True)
    proc, str_endpoint = launch_server(
        path_root,
        map_extra_env={"TLS_CERT": str(path_cert), "TLS_KEY": str(path_key),
                       "HANDSHAKE_TIMEOUT_SECONDS": "1",
                       "CORS_ALLOWED_ORIGIN": k_allowed_origin},
        str_log_tag="sp-tls", b_tls=True)
    try:
        yield {"endpoint": str_endpoint, "token": str_token,
               "origin": k_allowed_origin}
    finally:
        terminate(proc)


def _headers(str_token: str) -> dict:
    return {"Authorization": f"Bearer {str_token}"}


def test_tls_health_and_upload_download_roundtrip(tls_server):
    """TLS 全链路：健康检查 + 创建上传 → 分片 → 完成 → 下载校验（verify=False 仅测试自签）。"""
    import hashlib
    str_endpoint = tls_server["endpoint"]
    str_token = tls_server["token"]
    res = requests.get(f"{str_endpoint}/health/live", verify=False, timeout=10)
    assert res.status_code == 200

    by_data = os.urandom(64_000)
    res = requests.post(
        f"{str_endpoint}/v1/uploads",
        headers={**_headers(str_token), "Idempotency-Key": "tls-roundtrip"},
        json={"size": len(by_data), "sha256": hashlib.sha256(by_data).hexdigest()},
        verify=False, timeout=10)
    assert res.status_code == 201, res.text
    str_upload = res.json()["upload_id"]

    res = requests.put(
        f"{str_endpoint}/v1/uploads/{str_upload}/parts/0",
        headers={**_headers(str_token),
                 "X-Content-SHA256": hashlib.sha256(by_data).hexdigest()},
        data=by_data, verify=False, timeout=30)
    assert res.status_code == 200, res.text

    res = requests.post(f"{str_endpoint}/v1/uploads/{str_upload}/complete",
                        headers=_headers(str_token), json={}, verify=False, timeout=30)
    assert res.status_code == 200, res.text
    str_blob = res.json()["blob_id"]

    res = requests.get(f"{str_endpoint}/v1/blobs/{str_blob}",
                       headers=_headers(str_token), verify=False, timeout=30)
    assert res.status_code == 200 and res.content == by_data


def test_idle_tcp_closed_within_handshake_timeout(tls_server):
    """建立 TCP 后不发握手数据：连接须在握手超时内被关闭，不长期占用线程。"""
    str_host, str_port = tls_server["endpoint"].replace("https://", "").split(":")
    tp_start = time.monotonic()
    with socket.create_connection((str_host, int(str_port)), timeout=5) as sock:
        sock.settimeout(6)
        try:
            by_data = sock.recv(1024)
            b_closed = by_data == b""
        except (ConnectionResetError, socket.timeout):
            b_closed = True  # 复位或超时关闭均视为释放
    n_elapsed = time.monotonic() - tp_start
    assert b_closed, "服务端未关闭空闲 TLS 连接"
    assert n_elapsed < 5.0, f"空闲连接存活 {n_elapsed:.1f}s，超过握手超时(1s)+余量"


def test_garbage_handshake_rejected_quickly(tls_server):
    """非 TLS 垃圾字节：握手立即失败并关闭，不挂起。"""
    str_host, str_port = tls_server["endpoint"].replace("https://", "").split(":")
    tp_start = time.monotonic()
    with socket.create_connection((str_host, int(str_port)), timeout=5) as sock:
        sock.settimeout(6)
        sock.sendall(b"GET / HTTP/1.1\r\nHost: x\r\n\r\n")
        try:
            by_data = sock.recv(1024)
            b_closed = by_data == b""
        except (ConnectionResetError, ssl.SSLError, socket.timeout):
            b_closed = True
    assert b_closed and time.monotonic() - tp_start < 5.0


def test_cors_preflight_allowed(tls_server):
    """允许来源的预检：204 + 回显 Origin + 方法/头/缓存期。"""
    res = requests.options(
        f"{tls_server['endpoint']}/v1/packages",
        headers={"Origin": tls_server["origin"],
                 "Access-Control-Request-Method": "POST",
                 "Access-Control-Request-Headers": "x-project-id, x-user-id, x-csrf-token, idempotency-key"},
        verify=False, timeout=10)
    assert res.status_code == 204
    assert res.headers.get("Access-Control-Allow-Origin") == tls_server["origin"]
    assert "POST" in res.headers.get("Access-Control-Allow-Methods", "")
    assert "Idempotency-Key" in res.headers.get("Access-Control-Allow-Headers", "")
    assert "Range" in res.headers.get("Access-Control-Allow-Headers", "")
    assert "If-Range" in res.headers.get("Access-Control-Allow-Headers", "")
    assert "X-Content-SHA256" in res.headers.get("Access-Control-Allow-Headers", "")
    for str_header in ("X-Project-ID", "X-User-ID", "X-CSRF-Token"):
        assert str_header in res.headers.get("Access-Control-Allow-Headers", "")
    assert res.headers.get("Access-Control-Max-Age") == "600"


def test_cors_preflight_disallowed_origin(tls_server):
    """不允许来源的预检：204 但不带 Allow-Origin（由浏览器拦截）。"""
    res = requests.options(
        f"{tls_server['endpoint']}/v1/packages",
        headers={"Origin": "https://evil.example",
                 "Access-Control-Request-Method": "POST"},
        verify=False, timeout=10)
    assert res.status_code == 204
    assert "Access-Control-Allow-Origin" not in res.headers
    assert res.headers.get("Vary") == "Origin"


def test_cors_response_headers_on_actual_request(tls_server):
    """实际请求：允许来源的响应带 Allow-Origin 与 Expose-Headers；其余不带。"""
    str_url = f"{tls_server['endpoint']}/health/live"

    res = requests.get(str_url, headers={"Origin": tls_server["origin"]},
                       verify=False, timeout=10)
    assert res.headers.get("Access-Control-Allow-Origin") == tls_server["origin"]
    set_exposed = {str_header.strip().lower() for str_header in
                   res.headers.get("Access-Control-Expose-Headers", "").split(",")}
    assert {"x-request-id", "content-length", "content-range", "etag",
            "x-content-sha256", "accept-ranges", "retry-after"} <= set_exposed

    res = requests.get(str_url, headers={"Origin": "https://evil.example"},
                       verify=False, timeout=10)
    assert "Access-Control-Allow-Origin" not in res.headers

    res = requests.get(str_url, verify=False, timeout=10)
    assert "Access-Control-Allow-Origin" not in res.headers
