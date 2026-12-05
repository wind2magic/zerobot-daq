"""accept 资源耗尽退避与日志限频（批次 5 §6.1-03，开发设计 §2.3）。

判据（规格里的验收标准）：
  1. EMFILE/ENFILE/ENOBUFS/ENOMEM 一律走**可中断退避 100ms**，不是空转的 continue——
     用 RLIMIT_NOFILE 把服务进程的真实 fd 预算压在启动后基数之上，逼出 accept 的
     EMFILE，再比较 3 秒内的进程 CPU 时间：空转时会随线程数线性增长，退避时接近 0。
  2. 同类日志**每 5 秒全实例最多一条**（附累计抑制次数），否则洪泛会写到数据盘。
  3. 退避必须可被 stop 唤醒：SIGTERM 后进程在秒级内退出。

真实二进制用例（缺 storage-server 时按仓库约定跳过）。
"""

from __future__ import annotations

import os
import resource
import shutil
import signal
import socket
import subprocess
import sys
import time
import uuid
from pathlib import Path

import requests

import sp_server

sp_server.server_bin_or_skip()

# 服务启动后占用 28 个 fd（实测：RocksDB/Raft/锁文件/监听/wake 管道）。把上限压在
# 40 只留十来个连接槽，再用 80 条空闲连接占满，即可在**不占满全部连接线程**的前提下
# 让仍在 poll 监听 fd 的线程走到 accept 并拿到 EMFILE。
k_nofile_limit = 40
k_nclients = 80
k_window_seconds = 3.0


def _rstrip_slash(str_text: str) -> str:
    return str_text.rstrip("/")


def _read_cpu_seconds(n_pid: int) -> float:
    """进程（含全部线程）累计 CPU 秒数：utime + stime。"""
    str_stat = Path(f"/proc/{n_pid}/stat").read_text(encoding="utf-8")
    v_fields = str_stat[str_stat.rindex(")") + 2:].split()
    # rindex(")") 之后依次是 state(0) ... utime=11, stime=12（proc(5) 字段 14/15）。
    n_utime = int(v_fields[11])
    n_stime = int(v_fields[12])
    return (n_utime + n_stime) / os.sysconf("SC_CLK_TCK")


def test_accept_resource_exhaustion_backs_off_and_rate_limits_log(tmp_path):
    path_root = tmp_path / "accept-backoff-storage"
    path_root.mkdir()
    n_port = sp_server.free_port()
    path_log = tmp_path / "server.log"
    map_env = dict(os.environ)
    map_env.update({
        "STORAGE_ROOT": str(path_root),
        "NODE_ID": "node-1",
        "CLUSTER_NODES": "node-1",
        "LISTEN_ADDRESS": "127.0.0.1",
        "PORT": str(n_port),
        "LOG_PATH": str(path_log),
        "AUTH_LEGACY_TOKEN_MODE": "shadow",
        # 连接线程数与单 IP 上限必须远大于 fd 预算：否则先撞上的是业务拒绝路径
        # （ip_connection_limit），不会走到 accept 的 EMFILE。
        "CONNECTION_LIMIT": "64",
        "MAX_CONNECTIONS_PER_IP": "4096",
    })

    def _limit_fds() -> None:
        resource.setrlimit(resource.RLIMIT_NOFILE, (k_nofile_limit, k_nofile_limit))

    path_stderr = tmp_path / "server.stderr.log"
    h_stderr = open(path_stderr, "w")
    proc = subprocess.Popen([str(sp_server.server_bin())], env=map_env, stdout=h_stderr,
                            stderr=subprocess.STDOUT, preexec_fn=_limit_fds)
    n_pid = proc.pid
    str_endpoint = f"http://127.0.0.1:{n_port}"
    v_socks: list[socket.socket] = []
    try:
        tp_deadline = time.monotonic() + 60.0
        b_ready = False
        while time.monotonic() < tp_deadline:
            if proc.poll() is not None:
                raise AssertionError(
                    f"storage-server 提前退出 code={proc.returncode}: "
                    f"{path_stderr.read_text(encoding='utf-8', errors='replace')[-2000:]}")
            try:
                if requests.get(f"{str_endpoint}/health/ready", timeout=1).status_code == 200:
                    b_ready = True
                    break
            except requests.RequestException:
                time.sleep(0.2)
        assert b_ready, "storage-server 未就绪"

        # fd 预算必须有意义：启动基数已占满上限时用例没有逼出 EMFILE 的余量。
        n_base_fds = len(os.listdir(f"/proc/{n_pid}/fd"))
        assert n_base_fds < k_nofile_limit - 4, \
            f"启动后已占用 {n_base_fds} 个 fd（上限 {k_nofile_limit}），无法制造 EMFILE"

        for _ in range(k_nclients):
            try:
                sock = socket.create_connection(("127.0.0.1", n_port), timeout=2)
            except OSError:
                break
            v_socks.append(sock)
        assert len(v_socks) >= n_base_fds, f"仅建立 {len(v_socks)} 条连接，未占满 fd 预算"

        # 等 accept 真的失败：日志出现 http.accept_failed（限频保证窗口内最多一条）。
        tp_deadline = time.monotonic() + 15.0
        while time.monotonic() < tp_deadline:
            if "http.accept_failed" in path_log.read_text(encoding="utf-8", errors="replace"):
                break
            time.sleep(0.1)
        str_log = path_log.read_text(encoding="utf-8", errors="replace")
        assert "http.accept_failed" in str_log, \
            f"未逼出 accept 资源耗尽（fd 上限={k_nofile_limit}，连接数={len(v_socks)}）"

        # 判据 1：3 秒内的进程 CPU 时间必须接近 0（空转的 64 线程会线性增长）。
        time.sleep(0.3)
        d_cpu_before = _read_cpu_seconds(n_pid)
        time.sleep(k_window_seconds)
        d_cpu_after = _read_cpu_seconds(n_pid)
        d_cpu_used = d_cpu_after - d_cpu_before
        assert d_cpu_used < 1.0, \
            f"accept 资源耗尽期间 {k_window_seconds}s 内消耗 {d_cpu_used:.2f}s CPU，疑似无退避空转"

        # 判据 2：5 秒窗口内同类日志最多一条。
        str_log = path_log.read_text(encoding="utf-8", errors="replace")
        n_accept_lines = str_log.count('"http.accept_failed"')
        assert n_accept_lines <= 1, f"accept 失败日志未限频：{n_accept_lines} 条"

        # 判据 3：退避可被 stop 唤醒——SIGTERM 后秒级退出（不退化为 10 秒强杀）。
        for sock in v_socks:
            sock.close()
        v_socks.clear()
        tp_started = time.monotonic()
        proc.send_signal(signal.SIGTERM)
        try:
            proc.wait(timeout=10)
        except subprocess.TimeoutExpired:
            raise AssertionError("SIGTERM 后 10 秒内未退出，accept 退避未被 stop 唤醒")
        d_stop_seconds = time.monotonic() - tp_started
        assert d_stop_seconds < 8.0, f"停止耗时 {d_stop_seconds:.1f}s，退避未被唤醒"
    finally:
        for sock in v_socks:
            sock.close()
        if proc.poll() is None:
            sp_server.terminate(proc)
        h_stderr.close()
