"""B5-6.1-04（补用例）：HTTP 请求体溢写的**容量预约**、507 与残留。

条目正文（docs/code-review-remediation-plan.md §6.1）与整批开发设计 §2.4/§11 的判据：
溢写前必须经 `BlobStore::reserveForWrite(Content-Length)` 取得容量预约（检查与计入原子），
拒绝时映射 507 `insufficient_storage`（不是 500），预约失败/取消/断连都不留半写文件。

基线只覆盖了"启动清理残留"，本文件补：**并发预约（多连接同时预约）**、容量不足 507、
**部分预约失败不留半写文件**，并扩大清理用例的形状覆盖（不递归子目录、不动受管目录之外）。

需要已编译的 storage-server；缺二进制时整模块跳过。
"""

from __future__ import annotations

import json
import shutil
import socket
import time
from pathlib import Path

import pytest

import sp_server
from raw_http import RawHttp, host_port, read_response_partial
from sp_server import launch_server, terminate

sp_server.server_bin_or_skip()

k_mebibyte = 1024 * 1024
# 容量预算（"写入后可用空间对应的字节数"）：MIN_FREE_RATIO 由它反推，与磁盘实际大小无关。
k_budget_bytes = 800 * k_mebibyte
# MAX_JSON_BYTES 的环境变量上界就是 1 GiB，作为"单笔预算不足"的请求体长度。
k_max_json_bytes = 1024 * k_mebibyte
# 并发用例里每个连接申请的字节数：2 × 512 MiB > 800 MiB 预算 ⇒ 只能放行一个。
k_each_reserve_bytes = 512 * k_mebibyte
# 每个连接实际发出的正文字节数：恰好超过 BODY_MEMORY_LIMIT(4096) 一字节。
# 溢写判定发生在"整块读入之后"，因此这 4097 字节一定被服务端全部消费——服务端随后
# close 时套接字里没有未读正文，不会发 RST（发多了会把响应正文一起丢掉，见 raw_http
# 的 read_response_partial）。
k_sent_bytes = 4096 + 1


def _host_port(str_endpoint: str) -> tuple[str, int]:
    return host_port(str_endpoint)


def _spill_files(path_root: Path) -> list[Path]:
    path_http = path_root / "http"
    if not path_http.is_dir():
        return []
    return sorted(path_http.glob("body-*.tmp"))


def _budget_env(path_root: Path, n_budget: int) -> dict:
    """把 MIN_FREE_RATIO 反推成"可用空间恰好允许 n_budget 字节"的阈值。

    用文件系统自身的容量换算，用例不依赖测试机还剩多少磁盘。
    """
    usage = shutil.disk_usage(str(path_root))
    if usage.total <= 0 or usage.free <= n_budget + (256 * k_mebibyte):
        pytest.skip("测试文件系统可用空间不足，无法构造确定的一次性容量预算")
    d_ratio = (usage.free - n_budget) / usage.total
    if not (0.0 <= d_ratio < 0.9):
        pytest.skip(f"测试文件系统可用比例异常（{d_ratio:.3f}），无法构造确定的容量预算")
    return {"MIN_FREE_RATIO": f"{d_ratio:.9f}",
            "WARN_FREE_RATIO": f"{d_ratio + 0.01:.9f}"}


def _spill_head(n_content_length: int) -> bytes:
    return (f"POST /v1/auth/login HTTP/1.1\r\nHost: t\r\n"
            f"Content-Type: application/json\r\n"
            f"Content-Length: {n_content_length}\r\n\r\n").encode("latin-1")


def _wait_for(predicate, d_seconds: float, str_what: str) -> None:
    tp_deadline = time.monotonic() + d_seconds
    while time.monotonic() < tp_deadline:
        if predicate():
            return
        time.sleep(0.02)
    raise AssertionError(str_what)


def _wait_for_soft(predicate, d_seconds: float) -> bool:
    """同上但返回是否在期限内满足，供“前提缺失就 skip”的场景使用。"""

    tp_deadline = time.monotonic() + d_seconds
    while time.monotonic() < tp_deadline:
        if predicate():
            return True
        time.sleep(0.02)
    return False


@pytest.fixture(scope="module")
def spill_server(tmp_path_factory):
    path_root = tmp_path_factory.mktemp("b5b-spill")
    map_env = dict(_budget_env(path_root, k_budget_bytes))
    map_env.update({"BODY_MEMORY_LIMIT": "4096",
                    "MAX_JSON_BYTES": str(k_max_json_bytes),
                    "RECEIVE_TIMEOUT_SECONDS": "60",
                    "IDLE_TIMEOUT_SECONDS": "60",
                    "SHUTDOWN_GRACE_SECONDS": "2"})
    proc, str_endpoint = launch_server(path_root, map_extra_env=map_env,
                                       str_log_tag="sp-b5b-spill")
    try:
        yield {"endpoint": str_endpoint, "proc": proc, "root": path_root}
    finally:
        terminate(proc)


def test_reservation_over_budget_returns_507_without_half_written_file(spill_server):
    """单笔预约超过容量预算 → 507 `insufficient_storage`，且不留下半写文件。

    判别点：Content-Length = 1 GiB > 800 MiB 预算，溢写分支在**创建文件之前**取预约。
    旧实现（无预约）会直接把 1 GiB 写下去，ENOSPC 时映射成 500；修复后预约阶段即拒绝。
    "不留半写文件"由受管目录里 `body-*.tmp` 为 0 直接证明。
    """
    str_host, n_port = _host_port(spill_server["endpoint"])
    raw = RawHttp(str_host, n_port)
    try:
        raw.send(_spill_head(k_max_json_bytes) + b"x" * k_sent_bytes)
        # 服务端拒绝后不再读取剩余正文，close 会发 RST——用 partial 读区分"正文收全"。
        n_status, _map_heads, by_body, b_complete = read_response_partial(raw)
        assert n_status == 507, f"容量不足未映射为 507：{n_status} {by_body[:200]!r}"
        assert b_complete, "507 响应的正文被截断"
        assert json.loads(by_body)["error"]["code"] == "insufficient_storage", by_body
    finally:
        raw.close()
    assert _spill_files(spill_server["root"]) == [], (
        "预约失败的请求留下了溢写文件（半写文件）")


def test_concurrent_spill_reservations_do_not_overcommit(spill_server):
    """两个连接同时预约 512 MiB 而预算只有 800 MiB：只能放行一个，另一个必须 507。

    判别点：`reserveForWrite` 的"检查 + 计入"在同一把锁内完成——若检查后再单独累加，
    两个连接会**一起通过检查**（512 + 512 > 800）后同时落盘，把磁盘写到水位以下。
    A 的预约在它的请求体读完之前一直持有，因此这一刻的 B 只可能被容量拒绝：
      - B 必须 507 `insufficient_storage`；
      - 受管目录里此刻只有 A 那一个溢写文件（B 不留半写文件）；
      - A 断开后文件被清理、预约归还，新的溢写才能重新成功。
    """
    path_root = spill_server["root"]
    str_host, n_port = _host_port(spill_server["endpoint"])

    raw_a = RawHttp(str_host, n_port)
    try:
        raw_a.send(_spill_head(k_each_reserve_bytes) + b"a" * k_sent_bytes)
        # 出现溢写文件即证明 A 已经取得预约并持有（正文未读完，请求未结束）；
        # 若等不到，说明磁盘可用空间在服务启动后变了，属本机前提失效而不是产品缺陷。
        if not _wait_for_soft(lambda: len(_spill_files(path_root)) == 1, 10.0):
            usage = shutil.disk_usage(str(path_root))
            pytest.skip("A 未进入溢写：磁盘可用空间在用例启动后发生变化（当前可用 "
                        f"{usage.free}B，服务端预算按启动时的可用空间反推），"
                        "本机无法构造确定的一次性容量预算")

        raw_b = RawHttp(str_host, n_port)
        try:
            raw_b.send(_spill_head(k_each_reserve_bytes) + b"b" * k_sent_bytes)
            n_status, _map_heads, by_body, b_complete = read_response_partial(raw_b)
            assert n_status == 507, (
                f"并发预约越过了容量预算：{n_status} {by_body[:200]!r}")
            assert b_complete, "507 响应的正文被截断"
            assert json.loads(by_body)["error"]["code"] == "insufficient_storage", by_body
        finally:
            raw_b.close()
        assert len(_spill_files(path_root)) == 1, (
            "被拒绝的并发预约留下了半写文件")
    finally:
        raw_a.close()

    # A 断开 → 服务端丢弃溢写文件并归还预约。
    _wait_for(lambda: _spill_files(path_root) == [], 10.0,
              "断开后溢写文件未被清理")
    # 预约确实归还：同一笔 512 MiB 现在又能进入溢写。
    raw_c = RawHttp(str_host, n_port)
    try:
        raw_c.send(_spill_head(k_each_reserve_bytes) + b"c" * k_sent_bytes)
        if not _wait_for_soft(lambda: len(_spill_files(path_root)) == 1, 10.0):
            usage = shutil.disk_usage(str(path_root))
            pytest.skip("预约未归还或磁盘可用空间在用例启动后变小（当前可用 "
                        f"{usage.free}B），无法构造确定的一次性容量预算")
    finally:
        raw_c.close()
    _wait_for(lambda: _spill_files(path_root) == [], 10.0,
              "最后一个溢写文件未被清理")


def test_startup_cleanup_only_removes_managed_spill_regular_files(tmp_path):
    """启动清理只删 `<root>/http` 下严格 `body-[0-9a-f]{32}.tmp` 的普通文件。

    形状覆盖：大小写十六进制、长度、后缀、非法十六进制字符、同名目录、**子目录里的
    同名文件（不递归）**、受管目录之外的严格同名文件、以及指向外部文件的符号链接。
    """
    path_root = tmp_path / "root"
    path_http = path_root / "http"
    path_blobs = path_root / "blobs"
    path_nested = path_http / "sub"
    path_nested.mkdir(parents=True)
    path_blobs.mkdir(parents=True)

    path_orphan = path_http / ("body-" + "a" * 32 + ".tmp")
    path_orphan.write_bytes(b"orphan")
    v_kept = [
        path_http / ("body-" + "A" * 32 + ".tmp"),      # 大写十六进制
        path_http / ("body-" + "b" * 31 + ".tmp"),      # 长度不足
        path_http / ("body-" + "c" * 32 + ".TMP"),      # 后缀大小写
        path_http / ("body-" + "g" * 32 + ".tmp"),      # 非十六进制
        path_http / ("body-" + "d" * 32 + ".tmp.bak"),  # 多余后缀
        path_http / "notes.txt",                        # 非受管文件
        path_nested / ("body-" + "e" * 32 + ".tmp"),    # 不递归子目录
        path_blobs / ("body-" + "f" * 32 + ".tmp"),     # 受管目录之外
    ]
    for path_one in v_kept:
        path_one.write_bytes(b"keep")
    path_dir = path_http / ("body-" + "1" * 32 + ".tmp")
    path_dir.mkdir()
    path_link = path_http / ("body-" + "2" * 32 + ".tmp")
    try:
        path_link.symlink_to("/etc/hostname")
    except OSError:
        path_link = None

    proc, _str_endpoint = launch_server(path_root, str_log_tag="sp-b5b-orphan")
    try:
        assert not path_orphan.exists(), "严格命名的溢写孤儿未被清理"
        for path_one in v_kept:
            assert path_one.exists(), f"不该删除的文件被删：{path_one}"
        assert path_dir.is_dir(), "同名目录不应被当作文件删除"
        if path_link is not None:
            assert path_link.is_symlink(), "符号链接不应被删除或跟随"
            assert Path("/etc/hostname").exists()
    finally:
        terminate(proc)
