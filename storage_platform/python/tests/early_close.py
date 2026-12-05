"""早退/早拒答连接的字节级取证：造请求、分批写正文、按 Content-Length 收响应。

放在非 test_ 前缀模块里（与 raw_http.py 同约定）：避免被 pytest 收集，也避免用例之间
跨 test 模块 import 时触发对方的模块级 gate。

明文与 TLS 用例共用同一套字节操作，差别只在注入的 connect 函数：明文用
socket.create_connection，TLS 用已握手的 ssl.SSLSocket（握手失败按读错误记录）。
"""

from __future__ import annotations

import json
import socket
import ssl
import time

# 重复轮数：单轮在未修复时也可能"侥幸"读到完整响应（响应段与 RST 抢跑），因此按
# 题面要求重复 N>=30 轮，用"0 失败"而不是"单次成功"作判据。
k_repeat = 30
# 正文大小与分批：明显大于一个响应段，且小于排空字节预算（64 KiB），使"客户端能把
# 正文写完"成为确定判据；分批 + 间隔让服务端的早退确实发生在写正文期间。
k_body_bytes = 48 * 1024
k_batch_bytes = 4 * 1024
k_batch_pause_seconds = 0.004
# 单轮读/写超时：失败必须是"传输层 RST/截断"，不能是"用例自己等太久"。
k_socket_timeout_seconds = 15.0
# 排空时间预算在服务端是 2 s；这里留足余量，只用来断言"有界"而非精确耗时。
k_bounded_close_seconds = 8.0


def head(str_target: str, map_headers: dict, n_content_length: int) -> bytes:
    str_head = (f"POST {str_target} HTTP/1.1\r\n"
                f"Host: t\r\n"
                f"Content-Type: application/json\r\n"
                f"Content-Length: {n_content_length}\r\n")
    for str_name, str_value in map_headers.items():
        str_head += f"{str_name}: {str_value}\r\n"
    return (str_head + "\r\n").encode("latin-1")


def connect_plain(str_host: str, n_port: int) -> socket.socket:
    """明文连接。"""
    return socket.create_connection((str_host, n_port), timeout=k_socket_timeout_seconds)


def connect_tls(str_host: str, n_port: int) -> ssl.SSLSocket:
    """自签证书的 TLS 连接（测试夹具保证证书只用于回环）。"""
    ctx = ssl.create_default_context()
    ctx.check_hostname = False
    ctx.verify_mode = ssl.CERT_NONE
    raw = socket.create_connection((str_host, n_port), timeout=k_socket_timeout_seconds)
    return ctx.wrap_socket(raw, server_hostname=str_host)


def read_head(sock) -> tuple[int, dict, bytes]:
    by_buf = b""
    while b"\r\n\r\n" not in by_buf:
        by_chunk = sock.recv(65536)
        if not by_chunk:
            raise AssertionError(f"服务端在响应头完整之前关闭连接（已收 {len(by_buf)} 字节）")
        by_buf += by_chunk
    by_head, _, by_rest = by_buf.partition(b"\r\n\r\n")
    v_lines = by_head.split(b"\r\n")
    str_status_line = v_lines[0].decode("latin-1")
    if not str_status_line.startswith("HTTP/1.1 "):
        raise AssertionError(f"状态行不是 HTTP 响应：{str_status_line[:120]!r}")
    map_headers: dict = {}
    for by_line in v_lines[1:]:
        str_name, _, str_value = by_line.decode("latin-1").partition(":")
        map_headers[str_name.strip().lower()] = str_value.strip()
    return int(str_status_line.split(" ")[1]), map_headers, by_rest


def read_body(sock, by_buf: bytes, n_length: int) -> bytes:
    while len(by_buf) < n_length:
        by_chunk = sock.recv(65536)
        if not by_chunk:
            break
        by_buf += by_chunk
    return by_buf[:n_length]


def round_trip(fn_connect, by_head: bytes, by_body: bytes) -> dict:
    """一笔早退/早拒答请求：先写请求头，再分批写正文（写失败即记录并停止），随后读响应。

    返回本次观察到的传输层事实。**不把写失败当噪声忽略**：它正是缺陷的一半表现
    （服务端在对端仍写正文时就 RST 了连接）。
    """
    res: dict = {"str_write_error": None, "n_written": 0, "n_status": None,
                 "map_headers": {}, "by_body": b"", "str_read_error": None}
    sock = fn_connect()
    try:
        try:
            sock.sendall(by_head)
        except OSError as exc:
            res["str_write_error"] = f"请求头写入失败 {type(exc).__name__}: {exc}"
            return res
        for n_offset in range(0, len(by_body), k_batch_bytes):
            by_slice = by_body[n_offset:n_offset + k_batch_bytes]
            try:
                sock.sendall(by_slice)
            except OSError as exc:
                res["str_write_error"] = f"{type(exc).__name__}: {exc}"
                break
            res["n_written"] += len(by_slice)
            time.sleep(k_batch_pause_seconds)
        try:
            n_status, map_headers, by_rest = read_head(sock)
            n_length = int(map_headers.get("content-length", "0"))
            res["n_status"] = n_status
            res["map_headers"] = map_headers
            res["by_body"] = read_body(sock, by_rest, n_length)
        except OSError as exc:
            res["str_read_error"] = f"{type(exc).__name__}: {exc}"
        except AssertionError as exc:
            res["str_read_error"] = str(exc)
    finally:
        try:
            sock.close()
        except OSError:
            pass
    return res


def round_problems(res: dict, n_expected_status: int, str_expected_code: str) -> list:
    """单轮判据：正文写入未被中断 + 响应按 Content-Length 完整 + 正文是完整 JSON 错误体。"""
    v_problems = []
    if res["str_write_error"] is not None:
        v_problems.append(
            f"写正文被服务端中断（已写 {res['n_written']}/{k_body_bytes} 字节）："
            f"{res['str_write_error']}")
    if res["str_read_error"] is not None:
        v_problems.append(f"读响应失败：{res['str_read_error']}")
        return v_problems
    if res["n_status"] != n_expected_status:
        v_problems.append(f"状态码 {res['n_status']} != {n_expected_status}")
    n_length = int(res["map_headers"].get("content-length", "0"))
    if len(res["by_body"]) != n_length:
        v_problems.append(f"响应体被截断：收到 {len(res['by_body'])}/{n_length} 字节")
        return v_problems
    try:
        js_body = json.loads(res["by_body"])
    except ValueError as exc:
        v_problems.append(f"响应体不是完整 JSON：{exc}")
        return v_problems
    str_code = js_body.get("error", {}).get("code") if isinstance(js_body, dict) else None
    if str_code != str_expected_code:
        v_problems.append(f"错误码 {str_code!r} != {str_expected_code!r}："
                          f"{str(js_body)[:120]}")
    return v_problems


def assert_rounds_clean(v_failures: list, str_case: str, n_expected_status: int) -> None:
    assert not v_failures, (
        f"{str_case}：{k_repeat} 轮共 {len(v_failures)} 条判据失败——完整 "
        f"{n_expected_status} 响应没有稳定送到客户端（正文写入被中断 / 响应体被截断 / "
        f"错误码不符）。前几条：\n" + "\n".join(v_failures[:6]))
