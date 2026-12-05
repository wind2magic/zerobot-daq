"""B5-6.1-06（补用例）：stop/宽限/fd 复用（ABA）压力与确定性回归。

条目正文（docs/code-review-remediation-plan.md §6.1）与整批开发设计 §2.3/§11 的判据：
监听 fd 在启动后固定、由所有者在该生命周期结束后关闭；`stop` 只发布停止状态并唤醒，**不**
关闭仍被其它线程使用的 fd；活动连接的"注册/停止检查"与"从注册表移除 + close"分别同锁完成，
关停线程只 `shutdown` 不 `close`，避免关停线程 shutdown 到已被复用编号的 fd（ABA）；宽限用
单调时钟，重复 stop 幂等。既有用例覆盖"空闲连接被 shutdown""下一条 keep-alive 不再处理"，
缺 fd 复用压力用例。

本文件给出两类证据（真实二进制）：
- `test_fd_reuse_churn_under_stop...`：大量连接反复建立/关闭（小线程池 ⇒ fd 编号被快速复用）
  的同时触发 SIGTERM。**任何一条已经开始写出的响应都不允许被截断**（头已发出却收不满
  Content-Length）——那正是"关停路径 shutdown/close 到别人的 fd"的外部表现；同时进程必须
  按宽限干净退出（exit 0）、日志里不得出现 `http.connection_error`。
- `test_fd_count_returns_to_baseline...`：确定性回归——CONNECTION_LIMIT=1 下 400 次连接
  反复复用同一批 fd 编号，全部拿到完整 200 响应，随后 fd 数回到基线（既没有"少 close"的
  泄漏，也没有把别人的 fd 关掉的错乱）。

TSan：把 `SP_TSAN_SERVER=1` 与 TSan 构建的二进制一起用（`-DCMAKE_CXX_FLAGS=-fsanitize=thread`），
用例会额外断言服务端 stderr 里没有 `ThreadSanitizer` 报告（构建命令见模块底部注释）。

需要已编译的 storage-server；缺二进制时整模块跳过。
"""

from __future__ import annotations

import os
import signal
import socket
import threading
import time
from pathlib import Path

import pytest

import sp_server
from sp_server import launch_server, terminate

sp_server.server_bin_or_skip()

k_request = b"GET /health/live HTTP/1.1\r\nHost: t\r\n\r\n"
k_expected_body = b'{"status":"ok"}'


def _probe(str_host: str, n_port: int, d_timeout: float = 5.0) -> tuple[str, bytes]:
    """一次完整请求，分类返回 (kind, 原始字节)。

    kind：
      ok        —— 收到完整响应（状态行 + Content-Length 正文字节齐全）；
      refused   —— 一个字节都没收到就被关闭/拒绝（停止后拒绝新连接是合法行为）；
      truncated —— **已经开始写出**（收到状态行/部分头/部分正文）却没读满 Content-Length；
                   这是 fd 被错误 shutdown/close 的外部特征，必须为 0；
      junk      —— 收到了完整响应但正文不是 /health/live 的预期内容。
    """
    by_all = b""
    try:
        sock = socket.create_connection((str_host, n_port), timeout=d_timeout)
    except OSError:
        return "refused", b""
    try:
        sock.settimeout(d_timeout)
        try:
            sock.sendall(k_request)
        except OSError:
            return "refused", by_all
        while b"\r\n\r\n" not in by_all:
            try:
                by_chunk = sock.recv(65536)
            except (socket.timeout, ConnectionResetError, OSError):
                return ("refused", by_all) if not by_all else ("truncated", by_all)
            if not by_chunk:
                return ("refused", by_all) if not by_all else ("truncated", by_all)
            by_all += by_chunk
        by_head, _, by_rest = by_all.partition(b"\r\n\r\n")
        if not by_head.startswith(b"HTTP/1.1 200"):
            return "junk", by_all
        n_length = 0
        for by_line in by_head.split(b"\r\n")[1:]:
            if by_line.lower().startswith(b"content-length:"):
                n_length = int(by_line.split(b":", 1)[1].strip())
        while len(by_rest) < n_length:
            try:
                by_chunk = sock.recv(65536)
            except (socket.timeout, ConnectionResetError, OSError):
                return "truncated", by_all
            if not by_chunk:
                return "truncated", by_all
            by_rest += by_chunk
        if by_rest[:n_length] != k_expected_body:
            return "junk", by_all
        return "ok", by_all
    finally:
        sock.close()


def _fd_count(n_pid: int) -> int:
    """进程打开的 fd 数（Linux /proc）。"""
    return len(os.listdir(f"/proc/{n_pid}/fd"))


def _assert_no_tsan_report(str_log_tag: str) -> None:
    """TSan 构建下：服务端 stderr 不得出现 ThreadSanitizer 报告（SP_TSAN_SERVER=1 时检查）。"""
    if os.environ.get("SP_TSAN_SERVER") != "1":
        return
    path_stderr = Path(f"/tmp/{str_log_tag}-stderr.log")
    str_text = path_stderr.read_text(encoding="utf-8", errors="replace")
    assert "ThreadSanitizer" not in str_text, (
        f"TSan 报告了数据竞争（{path_stderr}）：\n{str_text[-3000:]}")


def _churn_thread(str_host: str, n_port: int, list_stop: list, map_counts: dict,
                  mtx_counts: threading.Lock) -> None:
    while not list_stop[0]:
        str_kind, _by = _probe(str_host, n_port)
        with mtx_counts:
            map_counts[str_kind] = map_counts.get(str_kind, 0) + 1


@pytest.mark.parametrize("n_round", [0, 1, 2])
def test_fd_reuse_churn_under_stop_never_truncates_responses(tmp_path, n_round):
    """连接churn 与 SIGTERM 并发：已开始的响应不得被截断，进程按宽限干净退出。"""
    str_tag = f"sp-b5b-churn-{n_round}"
    path_root = tmp_path / f"churn{n_round}"
    path_root.mkdir(parents=True, exist_ok=True)
    path_log = path_root / "server.log"
    proc, str_endpoint = launch_server(
        path_root,
        map_extra_env={"CONNECTION_LIMIT": "4",          # 小线程池 ⇒ fd 编号被快速复用
                       "MAX_CONNECTIONS_PER_IP": "0",
                       "IDLE_TIMEOUT_SECONDS": "60",
                       "SHUTDOWN_GRACE_SECONDS": "2",
                       "LOG_PATH": str(path_log)},
        str_log_tag=str_tag)
    str_host, n_port = str_endpoint.replace("http://", "").split(":")
    n_port = int(n_port)
    list_stop = [False]
    map_counts: dict = {}
    mtx_counts = threading.Lock()
    v_threads = [threading.Thread(target=_churn_thread,
                                  args=(str_host, n_port, list_stop, map_counts, mtx_counts),
                                  daemon=True)
                 for _ in range(16)]
    try:
        for thread_one in v_threads:
            thread_one.start()
        # 让 churn 真正跑起来（fd 已经被反复复用）再停止。
        time.sleep(0.2)
        proc.send_signal(signal.SIGTERM)
        n_exit = proc.wait(timeout=20)
    finally:
        list_stop[0] = True
        for thread_one in v_threads:
            thread_one.join(timeout=10)
        terminate(proc)

    assert n_exit == 0, f"停止不是干净退出：exit={n_exit}"
    assert map_counts.get("truncated", 0) == 0, (
        f"有已开始的响应被截断（fd 被错误 shutdown/close 的外部特征）：{map_counts}")
    assert map_counts.get("junk", 0) == 0, f"收到了串味的响应：{map_counts}"
    assert map_counts.get("ok", 0) >= 20, (
        f"停止前负载太小，不足以覆盖 fd 复用：{map_counts}")
    str_log = path_log.read_text(encoding="utf-8", errors="replace")
    assert "http.connection_error" not in str_log, "关停期间出现异常逃出 serveConnection"
    _assert_no_tsan_report(str_tag)


def test_fd_count_returns_to_baseline_after_heavy_connection_reuse(tmp_path):
    """单线程池下 400 次连接复用同一批 fd 编号：响应全部完整，fd 数回到基线。"""
    str_tag = "sp-b5b-fdcount"
    path_root = tmp_path / "fdcount"
    path_root.mkdir(parents=True, exist_ok=True)
    path_log = path_root / "server.log"
    proc, str_endpoint = launch_server(
        path_root,
        map_extra_env={"CONNECTION_LIMIT": "1",          # 连接线程唯一 ⇒ fd 编号复用最集中
                       "IDLE_TIMEOUT_SECONDS": "60",
                       "LOG_PATH": str(path_log)},
        str_log_tag=str_tag)
    str_host, n_port = str_endpoint.replace("http://", "").split(":")
    n_port = int(n_port)
    try:
        # 预热：让懒加载的 fd（日志、RocksDB 后台）先就位，再取基线。
        for _ in range(5):
            assert _probe(str_host, n_port)[0] == "ok"
        time.sleep(0.3)
        n_baseline = _fd_count(proc.pid)

        for n_index in range(400):
            str_kind, _by = _probe(str_host, n_port)
            assert str_kind == "ok", f"第 {n_index} 次连接（fd 复用中）失败：{str_kind}"

        # 连接全部关闭后注册表应清空、fd 归还（允许个位数抖动：后台线程/日志按需打开）。
        tp_deadline = time.monotonic() + 5.0
        n_now = _fd_count(proc.pid)
        while time.monotonic() < tp_deadline and n_now > n_baseline + 8:
            time.sleep(0.1)
            n_now = _fd_count(proc.pid)
        assert n_now <= n_baseline + 8, (
            f"400 次连接后 fd 数从 {n_baseline} 涨到 {n_now}：注册表/连接 fd 泄漏")
        _assert_no_tsan_report(str_tag)
    finally:
        terminate(proc)


# TSan 构建（本机可复现）：
#   export PKG_CONFIG_PATH=$HOME/opt/rocksdb-8.9/lib/pkgconfig
#   cmake -S . -B build-tsan -DCMAKE_BUILD_TYPE=RelWithDebInfo \
#         -DSP_ARGON2_LIBRARY=$HOME/opt/argon2/lib/libargon2.a \
#         -DSP_ARGON2_HEADER=$HOME/opt/argon2/include/argon2.h \
#         -DCMAKE_CXX_FLAGS="-fsanitize=thread -fno-omit-frame-pointer -g" \
#         -DCMAKE_EXE_LINKER_FLAGS="-fsanitize=thread"
#   cmake --build build-tsan -j4 --target storage-server
#   SP_TSAN_SERVER=1 SP_TEST_SERVER_BIN=$PWD/build-tsan/storage-server \
#     python3 -m pytest python/tests/test_http_b5b_stop_fd_reuse.py -q
