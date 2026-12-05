"""登录并发许可的占用时机（批次 5 §6.2-01，开发设计 §3.1）。

判据：许可必须在**完整读取、尺寸/结构验证完的正文之后**、Argon2 验证之前取得；
未授权正文的接收期不得占用 WEB_LOGIN_CONCURRENCY（默认 8）。

构造：WEB_LOGIN_CONCURRENCY=1，一条慢客户端只发送登录请求头与正文前缀（不发送剩余
正文，服务端阻塞在正文读取），随后另一个客户端发起正常登录——它必须拿到许可返回
200，而不是 429 concurrency_limit。

需要已编译的 storage-server；未满足时跳过。
"""

from __future__ import annotations

import socket
import time
import uuid

import requests

import sp_server

sp_server.server_bin_or_skip()

k_password = "login-permit-timing-password"


def _open_slow_login_body(str_host: str, n_port: int) -> socket.socket:
    """发送登录请求头 + 正文前缀后保持打开：服务端阻塞在正文读取，许可不得被占用。"""
    sock = socket.create_connection((str_host, n_port), timeout=10)
    str_head = (
        f"POST /v1/auth/login HTTP/1.1\r\n"
        f"Host: {str_host}:{n_port}\r\n"
        f"Content-Type: application/json\r\n"
        f"Content-Length: 4096\r\n"
        f"\r\n"
    )
    sock.sendall(str_head.encode("ascii") + b'{"username":"slow-client","password":"x"')
    return sock


def test_slow_login_body_does_not_hold_login_permit(tmp_path):
    path_root = tmp_path / "login-permit-storage"
    path_root.mkdir()
    str_suffix = uuid.uuid4().hex[:8]
    str_user = f"login-permit-{str_suffix}"
    str_project = sp_server.create_project(f"login-permit-project-{str_suffix}", path_root)
    sp_server.create_user(str_user, k_password, [(str_project, True)], path_root)

    proc, str_endpoint = sp_server.launch_server(
        path_root,
        map_extra_env={"WEB_LOGIN_CONCURRENCY": "1", "WEB_LOGIN_RATE_LIMIT_COUNT": "1000"},
        str_log_tag="sp-login-permit")
    n_port = int(str_endpoint.rsplit(":", 1)[1])
    sock_slow = None
    try:
        sock_slow = _open_slow_login_body("127.0.0.1", n_port)
        # 慢客户端必须已把请求头交给服务端（否则断言的是"还没开始处理"）。
        time.sleep(1.5)
        res_login = requests.post(f"{str_endpoint}/v1/auth/login", timeout=120,
                                  json={"username": str_user, "password": k_password,
                                        "client": "program"})
        assert res_login.status_code == 200, \
            f"慢正文占用了登录许可：{res_login.status_code} {res_login.text}"
        assert res_login.json()["session_token"], res_login.text
    finally:
        if sock_slow is not None:
            sock_slow.close()
        sp_server.terminate(proc)
