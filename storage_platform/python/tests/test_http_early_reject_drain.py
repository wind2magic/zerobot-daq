"""早拒答（读正文之前就拒绝）后关闭连接导致 RST、响应丢失的回归（HTTP 接入层）。

**缺陷现象**：服务端在**读取请求体之前**就拒绝（401/403/413/429），写出响应后因
`bKeepAlive=false` 直接 close。此时客户端仍在写正文，套接字接收队列里留着未读数据，
内核在 close 时向对端发 RST；RST 会把尚未被客户端读走的响应段丢弃，客户端于是看到
`ConnectionResetError`/`ChunkedEncodingError` 或响应体被截断——即使服务端确实写出了
401（既有证据：未改动的 `test_admin_authorization_gate` 单独重复 4 次能复现 1 次）。

**修复判据**（逐条对应题面要求，本文件一次跑齐）：

1. 客户端分批写满整个正文期间**不出现写错误**：服务端在 close 之前先半关写再排空，
   客户端因此能把请求体写完（未修复时对端 RST，写正文必然被中断）。
2. 响应按 `Content-Length` **完整**收到，且正文是完整 JSON（未修复时正文段被 RST 丢弃）。
3. 正文已被完整读取的 keep-alive 连接**照旧复用**：修复不得波及正常路径。
4. 客户端只发头、不发正文时，连接在**有界时间**内关闭：排空受时间预算约束，
   不被 Slowloris 拖住。

覆盖：401（未知令牌 / 旧项目令牌）与 403（非管理员会话）两种早拒答响应。
请求体只用 `Content-Length`（接入层不支持 chunked 请求体：`parseRequestHead` 只认
`content-length`）。

TLS 连接不在本文件覆盖范围：接入层对 TLS 维持原有收尾（见
`Transport::drainBeforeClose` 的 TLS 实现说明）。

需要已编译的 storage-server；缺二进制时整模块跳过（与既有 HTTP 测试同约定）。
"""

from __future__ import annotations

import json
import socket
import time
import uuid

import pytest
import requests

import sp_server
from raw_http import host_port

# 模块级 gate：缺二进制时跳过；SP_TEST_SERVER_BIN 配错或 SP_REQUIRE_SERVER_BIN=1
#   时为硬错误（语义见 sp_server.server_bin_or_skip）。
sp_server.server_bin_or_skip()

k_user_password = "early-reject-drain-password"
# 重复轮数：单轮在未修复时也可能"侥幸"读到完整响应（响应段与 RST 抢跑），
# 因此按题面要求重复 N>=30 轮，用"0 失败"而不是"单次成功"作判据。
k_repeat = 30
# 正文大小与分批：明显大于一个响应段，且小于排空字节预算（64 KiB），使"客户端能把
# 正文写完"成为确定判据；分批 + 间隔让服务端的拒绝确实发生在写正文期间。
k_body_bytes = 48 * 1024
k_batch_bytes = 4 * 1024
k_batch_pause_seconds = 0.004
# 单轮读超时：失败必须是"传输层 RST/截断"，不能是"用例自己等太久"。
k_socket_timeout_seconds = 15.0
# 排空时间预算在服务端是 2 s；这里留足余量，只用来断言"有界"而非精确耗时。
k_bounded_close_seconds = 8.0


def _head(str_target: str, map_headers: dict, n_content_length: int) -> bytes:
    str_head = (f"POST {str_target} HTTP/1.1\r\n"
                f"Host: t\r\n"
                f"Content-Type: application/json\r\n"
                f"Content-Length: {n_content_length}\r\n")
    for str_name, str_value in map_headers.items():
        str_head += f"{str_name}: {str_value}\r\n"
    return (str_head + "\r\n").encode("latin-1")


def _read_head(sock: socket.socket) -> tuple[int, dict, bytes]:
    by_buf = b""
    while b"\r\n\r\n" not in by_buf:
        by_chunk = sock.recv(65536)
        if not by_chunk:
            raise AssertionError(f"服务端在响应头完整之前关闭连接（已收 {len(by_buf)} 字节）")
        by_buf += by_chunk
    by_head, _, by_rest = by_buf.partition(b"\r\n\r\n")
    v_lines = by_head.split(b"\r\n")
    str_status_line = v_lines[0].decode("latin-1")
    assert str_status_line.startswith("HTTP/1.1 "), (
        f"状态行不是 HTTP 响应：{str_status_line[:120]!r}")
    map_headers: dict = {}
    for by_line in v_lines[1:]:
        str_name, _, str_value = by_line.decode("latin-1").partition(":")
        map_headers[str_name.strip().lower()] = str_value.strip()
    return int(str_status_line.split(" ")[1]), map_headers, by_rest


def _read_body(sock: socket.socket, by_buf: bytes, n_length: int) -> bytes:
    while len(by_buf) < n_length:
        by_chunk = sock.recv(65536)
        if not by_chunk:
            break
        by_buf += by_chunk
    return by_buf[:n_length]


def _early_reject_round(str_host: str, n_port: int, by_head: bytes,
                        by_body: bytes) -> dict:
    """一笔早拒答请求：先写头，再分批写正文（写失败即记录并停止），随后读响应。

    返回本次观察到的传输层事实。**不把写失败当噪声忽略**：它正是缺陷的一半表现
    （服务端在对端仍写正文时就 RST 了连接）。
    """
    res: dict = {"str_write_error": None, "n_written": 0, "n_status": None,
                 "map_headers": {}, "by_body": b"", "str_read_error": None}
    with socket.create_connection((str_host, n_port),
                                  timeout=k_socket_timeout_seconds) as sock:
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
            n_status, map_headers, by_rest = _read_head(sock)
            n_length = int(map_headers.get("content-length", "0"))
            res["n_status"] = n_status
            res["map_headers"] = map_headers
            res["by_body"] = _read_body(sock, by_rest, n_length)
        except OSError as exc:
            res["str_read_error"] = f"{type(exc).__name__}: {exc}"
    return res


def _round_problems(res: dict, n_expected_status: int) -> list:
    """单轮判据：正文写入未被中断 + 响应按 Content-Length 完整 + 正文是完整 JSON。"""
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
    if "error" not in js_body:
        v_problems.append(f"响应体缺 error 字段：{str(js_body)[:120]}")
    return v_problems


def _assert_rounds_clean(v_failures: list, str_case: str, n_expected_status: int) -> None:
    assert not v_failures, (
        f"{str_case}：{k_repeat} 轮共 {len(v_failures)} 条判据失败——完整 "
        f"{n_expected_status} 响应没有稳定送到客户端（正文写入被中断 / 响应体被截断）。"
        f"前几条：\n" + "\n".join(v_failures[:6]))


@pytest.fixture(scope="module")
def drain_server(tmp_path_factory):
    """启动服务端：一个可写项目令牌 + 一个非管理员用户（403 用）。

    引导子命令（bootstrap-*）必须在服务启动**之前**完成：服务运行期间引擎持有
    RocksDB LOCK，同目录再开会失败。
    """
    path_root = tmp_path_factory.mktemp("early-reject-drain")
    str_suffix = uuid.uuid4().hex[:8]
    str_project = sp_server.create_project(f"drain-{str_suffix}", path_root)
    str_legacy_token = sp_server.issue_token(str_project, path_root, b_write=True)
    str_user = f"drain-plain-{str_suffix}"
    sp_server.create_user(str_user, k_user_password, [(str_project, True)], path_root,
                          b_admin=False)
    proc, str_endpoint = sp_server.launch_server(
        path_root,
        map_extra_env={"RECEIVE_TIMEOUT_SECONDS": "60",
                       "IDLE_TIMEOUT_SECONDS": "60",
                       "SHUTDOWN_GRACE_SECONDS": "2"},
        str_log_tag="sp-early-reject-drain")
    try:
        res_login = requests.post(f"{str_endpoint}/v1/auth/login", timeout=30,
                                  json={"username": str_user, "password": k_user_password,
                                        "client": "program"})
        assert res_login.status_code == 200, res_login.text
        yield {"endpoint": str_endpoint, "proc": proc, "root": path_root,
               "legacy_token": str_legacy_token,
               "session_token": res_login.json()["session_token"]}
    finally:
        sp_server.terminate(proc)


def test_401_unknown_token_keeps_response_and_body_write(drain_server):
    """未知令牌 → 401 早拒答：正文写满不被中断，响应完整收到（30 轮 0 失败）。"""
    str_host, n_port = host_port(drain_server["endpoint"])
    by_body = b"x" * k_body_bytes
    by_head = _head("/v1/admin/projects", {"Authorization": "Bearer unknown-token"},
                    k_body_bytes)
    v_failures = []
    for n_index in range(k_repeat):
        res = _early_reject_round(str_host, n_port, by_head, by_body)
        v_failures += [f"#{n_index}: {str_problem}"
                       for str_problem in _round_problems(res, 401)]
    _assert_rounds_clean(v_failures, "401（未知令牌）", 401)


def test_401_legacy_project_token_keeps_response_and_body_write(drain_server):
    """旧项目令牌打管理端点 → 401（既有 test_admin_authorization_gate 的同一条路径）。"""
    str_host, n_port = host_port(drain_server["endpoint"])
    by_body = b"x" * k_body_bytes
    by_head = _head("/v1/admin/projects",
                    {"Authorization": f"Bearer {drain_server['legacy_token']}"},
                    k_body_bytes)
    v_failures = []
    for n_index in range(k_repeat):
        res = _early_reject_round(str_host, n_port, by_head, by_body)
        v_failures += [f"#{n_index}: {str_problem}"
                       for str_problem in _round_problems(res, 401)]
    _assert_rounds_clean(v_failures, "401（旧项目令牌）", 401)


def test_403_non_admin_session_keeps_response_and_body_write(drain_server):
    """非管理员会话 → 403 早拒答：同一条路径，响应同样是完整 JSON 错误体。"""
    str_host, n_port = host_port(drain_server["endpoint"])
    by_body = b"x" * k_body_bytes
    by_head = _head("/v1/admin/projects",
                    {"Authorization": f"Bearer {drain_server['session_token']}"},
                    k_body_bytes)
    v_failures = []
    for n_index in range(k_repeat):
        res = _early_reject_round(str_host, n_port, by_head, by_body)
        v_failures += [f"#{n_index}: {str_problem}"
                       for str_problem in _round_problems(res, 403)]
    _assert_rounds_clean(v_failures, "403（非管理员会话）", 403)


def test_complete_body_keeps_connection_reusable(drain_server):
    """正文被完整读取的连接照旧 keep-alive：排空只作用于"没读完正文"的关闭路径。"""
    str_host, n_port = host_port(drain_server["endpoint"])
    by_body = b"{}"
    by_head = _head("/v1/packages",
                    {"Authorization": f"Bearer {drain_server['legacy_token']}",
                     "Idempotency-Key": f"drain-keepalive-{uuid.uuid4().hex}"},
                    len(by_body))
    with socket.create_connection((str_host, n_port),
                                  timeout=k_socket_timeout_seconds) as sock:
        sock.sendall(by_head + by_body)
        n_status, map_headers, by_rest = _read_head(sock)
        n_length = int(map_headers.get("content-length", "0"))
        by_response = _read_body(sock, by_rest, n_length)
        assert n_status in (200, 201), (
            f"建包状态码异常：{n_status}，正文 {by_response[:200]!r}")
        assert len(by_response) == n_length, "建包响应体被截断"
        assert map_headers.get("connection") == "keep-alive", (
            f"正文已读完的连接不应被关闭：Connection={map_headers.get('connection')!r}")
        # 同一条连接上第二条请求必须得到响应；若关闭路径误触发排空/关闭，这里读不到。
        sock.sendall(b"GET /health/ready HTTP/1.1\r\nHost: t\r\n\r\n")
        n_status2, map_headers2, _by_rest2 = _read_head(sock)
        assert n_status2 == 200, (
            f"keep-alive 连接上的第二条请求失败：{n_status2} {map_headers2}")


def _active_connections(str_endpoint: str) -> int:
    """从 /metrics 取当前活动连接数（回环来源免令牌）。"""
    res_metrics = requests.get(f"{str_endpoint}/metrics", timeout=10)
    assert res_metrics.status_code == 200, res_metrics.text
    for str_line in res_metrics.text.splitlines():
        if str_line.startswith("sp_active_connections "):
            return int(float(str_line.split(" ", 1)[1]))
    raise AssertionError("指标输出里没有 sp_active_connections")


def test_drain_is_bounded_when_client_sends_no_body(drain_server):
    """客户端只发头不发正文：服务端必须在有界时间内松开连接（排空不得无限等待）。

    判别点在**服务端侧**：读完响应后客户端仍持有连接且一个正文字节都不发，
    因此只看"客户端收到 EOF"无法区分"服务端已 close"与"服务端只是半关写"。
    这里改用 /metrics 的 sp_active_connections 观察服务端何时真正释放连接：
    排空若无时间预算，该计数会一直被这条连接占住。
    """
    str_host, n_port = host_port(drain_server["endpoint"])
    str_endpoint = drain_server["endpoint"]
    # 基线取三次的最小值：/metrics 请求本身也占一个活动连接，且瞬时连接只可能让
    # 采样偏大；取最小值才不会把"基线偏高"误判成"排空已释放"。
    n_baseline = min(_active_connections(str_endpoint) for _ in range(3))
    n_declared = 1 << 20  # 声明 1 MiB 正文，实际一字节不发
    by_head = _head("/v1/admin/projects", {"Authorization": "Bearer unknown-token"},
                    n_declared)
    tp_start = time.monotonic()
    with socket.create_connection((str_host, n_port),
                                  timeout=k_socket_timeout_seconds) as sock:
        sock.sendall(by_head)
        n_status, map_headers, by_rest = _read_head(sock)
        assert n_status == 401, f"只发头也应得到 401，实际 {n_status}"
        assert map_headers.get("connection") == "close", (
            f"早拒答响应应声明关闭：Connection={map_headers.get('connection')!r}")
        n_length = int(map_headers.get("content-length", "0"))
        by_response = _read_body(sock, by_rest, n_length)
        assert len(by_response) == n_length, (
            f"响应体被截断：{len(by_response)}/{n_length} 字节")
        # 客户端继续持有连接、不发正文：服务端必须自己按预算松手。
        # （/metrics 请求自身也占一个活动连接，因此阈值取基线与基线+1 之间。）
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
