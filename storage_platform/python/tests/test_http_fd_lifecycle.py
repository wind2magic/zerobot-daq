"""P0-6 回归：HTTP 连接出错时 fd 被关闭两次（src/http/server.cpp）。

缺陷：`serveConnection` 内 Transport 析构已关闭连接 fd，异常继续传出后
`connectionLoop` 的 catch 再执行 `::close(hFd)`。两次 close 之间 fd 号可能被
其它线程复用（另一个连接、请求体溢写文件、RocksDB 文件），第二次 close 会关掉
别人的 fd，可能造成数据损坏。

触发：客户端发送 **超过 32KiB 且不含 CRLFCRLF** 的请求头后立即 RST——431 响应的
`writeAll` 在修复前不在 try 内，写失败抛出的异常一路逃出 `serveConnection`，
落到 `connectionLoop` 的 catch 里触发第二次 close。

判别性断言：攻击期间与之后日志里不得出现 `http.connection_error`——它是"异常
逃出 serveConnection"的唯一可见痕迹，即双 close 的上游。修复前每次攻击约 90%
命中该事件（实测 300 次攻击 270+ 次），修复后必须为 0 条；同时服务进程保持存活、
能继续处理请求，连接 fd 数无增长（软断言，容许少量抖动）。

手工复现步骤（若未来自动化因环境时序不再稳定）：
1. 编译并指定二进制：
   `cmake --build build && SP_TEST_SERVER_BIN=$PWD/build/storage-server \\
      python3 -m pytest python/tests/test_http_fd_lifecycle.py -q`
2. 纯手工攻击片段（服务启动参数参照 `python/tests/sp_server.py::launch_server`，
   注意记录 LOG_PATH 指向的日志文件）：
     s = socket.create_connection((host, port), timeout=5)
     s.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))
     s.sendall(b"X" * (128 * 1024))
     s.close()
3. 查看 LOG_PATH 日志：修复前出现
   `{"event":"http.connection_error", ..., "error":"写入连接失败"}`；
   修复后该事件为 0 条，且 `/health/live` 仍返回 200。
"""

from __future__ import annotations

import os
import socket
import struct
import time
from pathlib import Path

import requests

from sp_server import launch_server, server_bin_or_skip, terminate

# 模块级 gate：缺二进制时跳过；SP_TEST_SERVER_BIN 配错或 SP_REQUIRE_SERVER_BIN=1
#   时为硬错误（语义见 sp_server.server_bin_or_skip）。
server_bin_or_skip()

k_oversized_head_bytes = 128 * 1024  # 远超 kMaxHeadBytes(32KiB)，且不含 CRLFCRLF
k_attack_rounds = 200                # 修复前单次命中率 ~90%+，200 次必现


def _attack_head_then_rst(str_host: str, n_port: int, n_bytes: int = k_oversized_head_bytes) -> None:
    """发送超长请求头后立即以 RST 断开（SO_LINGER 0），复现 431 写失败。"""
    with socket.create_connection((str_host, n_port), timeout=5) as sock:
        # l_onoff=1, l_linger=0：close 时发 RST 而非 FIN，服务端写响应必然失败。
        sock.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))
        try:
            sock.sendall(b"X" * n_bytes)
        except OSError:
            # 服务端可能已判定超长并关闭；RST 语义已达成，无需重试。
            pass


def _count_log_event(path_log: Path, str_event: str) -> int:
    return path_log.read_text(encoding="utf-8", errors="replace").count(str_event)


def _fd_count(n_pid: int) -> int:
    """进程打开的 fd 数（Linux /proc）；与攻击前对比只做软断言。"""
    return len(os.listdir(f"/proc/{n_pid}/fd"))


def _parse_host_port(str_endpoint: str) -> tuple[str, int]:
    str_host, str_port = str_endpoint.replace("http://", "").split(":")
    return str_host, int(str_port)


def test_oversized_head_then_rst_keeps_server_alive(tmp_path):
    """超长头 + RST 攻击后：无异常逃出（日志 0 条 connection_error）、进程存活、可继续服务。

    这正是 P0-6 的判别点：若 431 的 writeAll 抛出的异常逃出 serveConnection，
    connectionLoop 会对已被 Transport 关闭的 fd 再 close 一次，且日志必出现
    http.connection_error；修复后该事件应为 0。
    """
    path_log = tmp_path / "server.log"
    path_root = tmp_path / "root"
    path_root.mkdir()
    proc, str_endpoint = launch_server(
        path_root,
        map_extra_env={"LOG_PATH": str(path_log)},
        str_log_tag="sp-fd-lifecycle")
    try:
        str_host, n_port = _parse_host_port(str_endpoint)
        assert requests.get(f"{str_endpoint}/health/live", timeout=5).status_code == 200

        n_errors_before = _count_log_event(path_log, "http.connection_error")
        n_fd_before = _fd_count(proc.pid)

        # 攻击期间穿插真实请求：若 RST 路径误关了其它连接的 fd，健康检查会失败。
        v_failures: list[str] = []
        for n_round in range(k_attack_rounds):
            _attack_head_then_rst(str_host, n_port)
            if n_round % 20 == 0:
                try:
                    res = requests.get(f"{str_endpoint}/health/live", timeout=5)
                    if res.status_code != 200:
                        v_failures.append(f"轮 {n_round}: 状态 {res.status_code}")
                except requests.RequestException as pError:
                    v_failures.append(f"轮 {n_round}: {pError!r}")
        assert not v_failures, f"攻击期间正常请求失败：{v_failures[:5]}"

        # 连接回收有延迟，等子进程把 fd 归还后再比对。
        time.sleep(1.0)
        n_errors_after = _count_log_event(path_log, "http.connection_error")
        n_fd_after = _fd_count(proc.pid)

        assert proc.poll() is None, (
            f"攻击后服务进程已退出（code={proc.returncode}），日志：{path_log}")
        res = requests.get(f"{str_endpoint}/health/live", timeout=5)
        assert res.status_code == 200, res.text

        # 判别性断言：异常不得逃出 serveConnection（修复前该事件几乎每次攻击必现）。
        assert n_errors_after == n_errors_before, (
            f"日志出现 http.connection_error {n_errors_after - n_errors_before} 条，"
            f"异常逃出了 serveConnection（fd 可能被二次 close）：{path_log}")
        # 软断言：fd 数允许少量抖动（维护线程等），但不得随攻击次数增长（泄漏迹象）。
        assert n_fd_after <= n_fd_before + 8, (
            f"fd 数疑似泄漏：攻击前 {n_fd_before}，攻击后 {n_fd_after}")
    finally:
        terminate(proc)


def test_oversized_head_gets_431_response(tmp_path):
    """协议行为不变：正常客户端（不复位）仍收到 431 与 Connection: close。"""
    path_root = tmp_path / "root"
    path_root.mkdir()
    proc, str_endpoint = launch_server(
        path_root, str_log_tag="sp-fd-431")
    try:
        str_host, n_port = _parse_host_port(str_endpoint)
        with socket.create_connection((str_host, n_port), timeout=5) as sock:
            sock.sendall(b"X" * (48 * 1024))
            sock.settimeout(5)
            by_response = b""
            while True:
                try:
                    by_chunk = sock.recv(4096)
                except (ConnectionResetError, socket.timeout):
                    break
                if not by_chunk:
                    break
                by_response += by_chunk
        assert b"431 Request Header Fields Too Large" in by_response, by_response[:200]
        assert b"Connection: close" in by_response
    finally:
        terminate(proc)
