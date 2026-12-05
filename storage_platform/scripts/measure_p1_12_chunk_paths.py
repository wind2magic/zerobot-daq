#!/usr/bin/env python3
"""P1-12 取证：冷块首读放大 + 装配内存峰值实测。

背景（修复计划 P1-12）：`kChunkSize = 256 MiB`，对象首次读取某块时
`readObjectCached` 调 `ChunkStore::openVerifiedResult` 对**整块**做 SHA-256 校验
（之后进程内已校验缓存命中）；因此一次 1KB Range 的冷块首读要读+哈希整块。计划要求
先量化再决定是否立项分段校验。本脚本用 `posix_fadvise(DONTNEED)` 逐出块文件页缓存 +
重启服务（清空进程内已校验缓存）构造冷块，测 1KB Range 首读与同进程第二次读取的时延；
另可选跑 4×1GB 并发上传，采样服务端 RSS 峰值与 `sp_upload_assembly_bytes`。

运行（普通用户即可；/tmp 需 ≥5GB 空闲用于装配内存模式）：

    python3 scripts/measure_p1_12_chunk_paths.py --mode range
    python3 scripts/measure_p1_12_chunk_paths.py --mode assembly

输出为 JSON（--out 可选）与人类可读摘要；结论由 Lead 写入 docs/store-design.md 变更记录。
"""

from __future__ import annotations

import argparse
import hashlib
import http.client
import json
import os
import shutil
import signal
import socket
import subprocess
import sys
import threading
import time
from pathlib import Path

k_project = "a" * 32
k_token = "b" * 64
k_nodes = ["node-1"]


def repo_root() -> Path:
    return Path(__file__).resolve().parents[1]


def server_bin() -> Path:
    path_env = os.environ.get("SP_BENCH_BIN")
    if path_env:
        return Path(path_env).resolve()
    for str_candidate in ("build/storage-server", "build-grpc/storage-server"):
        path_bin = repo_root() / str_candidate
        if path_bin.is_file():
            return path_bin
    sys.exit("找不到 storage-server：先 cmake --build build -j")


def free_port() -> int:
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        return int(sock.getsockname()[1])


def child_env(path_root: Path, str_part_size: str) -> dict:
    env = dict(os.environ)
    env.update(
        {
            "STORAGE_ROOT": str(path_root),
            "AUTH_LEGACY_TOKEN_MODE": "shadow",
            "NODE_ID": "node-1",
            "CLUSTER_ID": "p1-12",
            "CLUSTER_NODES": "node-1",
            "LISTEN_ADDRESS": "127.0.0.1",
            "PART_SIZE": str_part_size,
            "UPLOAD_TTL_DAYS": "1",
        }
    )
    return env


class Server:
    def __init__(self, path_root: Path, n_port: int, str_part_size: str) -> None:
        self.path_root = path_root
        self.n_port = n_port
        self.str_part_size = str_part_size
        self.proc: subprocess.Popen | None = None

    def bootstrap(self) -> None:
        self.path_root.mkdir(parents=True, exist_ok=True)
        env = dict(child_env(self.path_root, self.str_part_size), SP_BOOTSTRAP_TOKEN=k_token)
        for v_args in (
            ["bootstrap-project", "p1-12-demo", "--id", k_project],
            ["bootstrap-token", k_project, "--write"],
        ):
            subprocess.run(
                [str(server_bin()), *v_args], env=env, check=True, capture_output=True
            )

    def start(self) -> None:
        path_log = self.path_root / "node.log"
        env = dict(child_env(self.path_root, self.str_part_size))
        env.update({"PORT": str(self.n_port), "LOG_PATH": str(path_log)})
        self.proc = subprocess.Popen(
            [str(server_bin())],
            env=env,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.STDOUT,
        )
        self.wait_ready()

    def wait_ready(self, d_timeout: float = 30.0) -> None:
        tp_end = time.monotonic() + d_timeout
        while time.monotonic() < tp_end:
            try:
                code, _ = self.request("GET", "/health/ready", by_body=None)
                if code == 200:
                    return
            except (ConnectionError, OSError):
                pass
            time.sleep(0.1)
        raise RuntimeError("server 未在期限内 ready")

    def stop(self) -> None:
        if self.proc is None:
            return
        self.proc.send_signal(signal.SIGTERM)
        try:
            self.proc.wait(timeout=10)
        except subprocess.TimeoutExpired:
            self.proc.kill()
            self.proc.wait(timeout=5)
        self.proc = None

    def request(
        self,
        str_method: str,
        str_path: str,
        by_body: bytes | None,
        map_headers: dict | None = None,
        n_timeout: float = 600.0,
    ) -> tuple[int, bytes]:
        conn = http.client.HTTPConnection("127.0.0.1", self.n_port, timeout=n_timeout)
        headers = {"Authorization": f"Bearer {k_token}"}
        if map_headers:
            headers.update(map_headers)
        try:
            conn.request(str_method, str_path, body=by_body, headers=headers)
            res = conn.getresponse()
            return res.status, res.read()
        finally:
            conn.close()

    def upload_single_part(self, n_size: int, by_data: bytes, str_sha: str) -> dict:
        js_body = json.dumps({"size": n_size, "sha256": str_sha}).encode()
        code, by_res = self.request(
            "POST",
            "/v1/uploads",
            js_body,
            {"Content-Type": "application/json", "Idempotency-Key": "p1-12-create"},
        )
        if code != 201:
            raise RuntimeError(f"createUpload {code}: {by_res[:200]!r}")
        js_up = json.loads(by_res)
        if int(js_up["part_size"]) < n_size:
            raise RuntimeError(
                f"服务端 part_size={js_up['part_size']} < 本次数据 {n_size}；"
                "需以 --part-size 大于数据大小的服务端配置重启（本脚本已按参数启动）"
            )
        str_upload_id = js_up["upload_id"]
        code, by_res = self.request(
            "PUT",
            f"/v1/uploads/{str_upload_id}/parts/0",
            by_data,
            {"X-Content-SHA256": str_sha, "Content-Type": "application/octet-stream"},
        )
        if code != 200:
            raise RuntimeError(f"putPart {code}: {by_res[:200]!r}")
        code, by_res = self.request(
            "POST",
            f"/v1/uploads/{str_upload_id}/complete",
            b"{}",
            {"Content-Type": "application/json"},
        )
        if code != 200:
            raise RuntimeError(f"complete {code}: {by_res[:200]!r}")
        return json.loads(by_res)


def chunk_path(path_root: Path, str_chunk_id: str) -> Path:
    return (
        path_root
        / "chunks"
        / str_chunk_id[0:2]
        / str_chunk_id[2:4]
        / f"{str_chunk_id}.chunk"
    )


def evict_pages(path_file: Path) -> None:
    """把块文件页缓存逐出（普通用户可对自有文件使用 DONTNEED）。"""
    fd = os.open(path_file, os.O_RDONLY)
    try:
        os.posix_fadvise(fd, 0, 0, os.POSIX_FADV_DONTNEED)
    finally:
        os.close(fd)


def read_range(server: Server, str_blob_id: str, n_bytes: int) -> tuple[float, int]:
    tp_start = time.perf_counter()
    code, by_res = server.request(
        "GET", f"/v1/blobs/{str_blob_id}", None, {"Range": f"bytes=0-{n_bytes - 1}"}
    )
    d_elapsed = time.perf_counter() - tp_start
    if code != 206:
        raise RuntimeError(f"range GET {code}: {by_res[:200]!r}")
    return d_elapsed, len(by_res)


def measure_range(d_data_mb: int, n_rounds: int, path_base: Path) -> dict:
    n_size = d_data_mb * 1024 * 1024
    by_data = hashlib.sha256(b"p1-12-seed").digest() * (n_size // 32)
    str_sha = hashlib.sha256(by_data).hexdigest()
    path_root = path_base / "range"
    shutil.rmtree(path_root, ignore_errors=True)
    n_port = free_port()
    str_part = str(max(n_size, 1 << 20))
    server = Server(path_root, n_port, str_part)
    server.bootstrap()
    try:
        server.start()
        js_blob = server.upload_single_part(n_size, by_data, str_sha)
        str_blob_id = js_blob["blob_id"]
        str_chunk_id = hashlib.sha256(by_data).hexdigest()
        path_chunk = chunk_path(path_root, str_chunk_id)
        if not path_chunk.is_file():
            raise RuntimeError(f"未找到块文件 {path_chunk}")
        # 预热一次，排除首次 HTTP/TLS/路由初始化的固定开销；随后每轮都逐出页缓存 +
        # 重启服务，构造"冷块首读"。
        read_range(server, str_blob_id, 1024)
        v_cold: list[float] = []
        for _ in range(n_rounds):
            server.stop()
            evict_pages(path_chunk)
            server.start()
            d_cold, n_got = read_range(server, str_blob_id, 1024)
            v_cold.append(d_cold)
        d_warm_first = read_range(server, str_blob_id, 1024)[0]
        d_warm_second = read_range(server, str_blob_id, 1024)[0]
        v_cold.sort()
        return {
            "mode": "range",
            "chunk_bytes": len(by_data),
            "range_bytes": 1024,
            "cold_rounds": n_rounds,
            "cold_ms": [round(x * 1000, 3) for x in v_cold],
            "cold_p50_ms": round(v_cold[len(v_cold) // 2] * 1000, 3),
            "cold_max_ms": round(max(v_cold) * 1000, 3),
            "warm_first_ms": round(d_warm_first * 1000, 3),
            "warm_second_ms": round(d_warm_second * 1000, 3),
        }
    finally:
        server.stop()


def read_rss_kb(pid: int) -> int:
    try:
        for str_line in Path(f"/proc/{pid}/status").read_text().splitlines():
            if str_line.startswith("VmRSS:"):
                return int(str_line.split()[1])
    except FileNotFoundError:
        pass
    return 0


def measure_assembly(n_uploads: int, d_mb_each: int, path_base: Path) -> dict:
    n_size = d_mb_each * 1024 * 1024
    path_root = path_base / "assembly"
    shutil.rmtree(path_root, ignore_errors=True)
    n_port = free_port()
    server = Server(path_root, n_port, str(64 << 20))
    server.bootstrap()
    dict_result: dict = {"mode": "assembly", "uploads": n_uploads, "mb_each": d_mb_each}
    try:
        server.start()
        n_pid = server.proc.pid if server.proc is not None else 0
        n_rss_base = read_rss_kb(n_pid)
        n_rss_peak = n_rss_base
        b_stop = threading.Event()

        def sample() -> None:
            nonlocal n_rss_peak
            while not b_stop.is_set():
                n_rss_peak = max(n_rss_peak, read_rss_kb(n_pid))
                time.sleep(0.05)

        th_sample = threading.Thread(target=sample, daemon=True)
        th_sample.start()
        v_errors: list[str] = []
        d_begin = time.monotonic()

        def upload_one(n_index: int) -> None:
            try:
                by_data = hashlib.sha256(f"upload-{n_index}".encode()).digest() * (
                    n_size // 32
                )
                str_sha = hashlib.sha256(by_data).hexdigest()
                js_body = json.dumps({"size": n_size, "sha256": str_sha}).encode()
                code, by_res = server.request(
                    "POST",
                    "/v1/uploads",
                    js_body,
                    {
                        "Content-Type": "application/json",
                        "Idempotency-Key": f"p1-12-asm-{n_index}",
                    },
                )
                if code != 201:
                    raise RuntimeError(f"create {code}: {by_res[:120]!r}")
                js_up = json.loads(by_res)
                str_upload_id = js_up["upload_id"]
                n_part_size = int(js_up["part_size"])
                n_offset = 0
                n_number = 0
                while n_offset < n_size:
                    n_len = min(n_part_size, n_size - n_offset)
                    by_part = by_data[n_offset : n_offset + n_len]
                    code, by_res = server.request(
                        "PUT",
                        f"/v1/uploads/{str_upload_id}/parts/{n_number}",
                        by_part,
                        {
                            "X-Content-SHA256": hashlib.sha256(by_part).hexdigest(),
                            "Content-Type": "application/octet-stream",
                        },
                    )
                    if code != 200:
                        raise RuntimeError(f"part {code}: {by_res[:120]!r}")
                    n_offset += n_len
                    n_number += 1
                code, by_res = server.request(
                    "POST",
                    f"/v1/uploads/{str_upload_id}/complete",
                    b"{}",
                    {"Content-Type": "application/json"},
                )
                if code != 200:
                    raise RuntimeError(f"complete {code}: {by_res[:120]!r}")
            except Exception as e:  # noqa: BLE001 - 实测脚本汇总错误
                v_errors.append(f"upload-{n_index}: {e}")

        v_threads = [
            threading.Thread(target=upload_one, args=(i,), daemon=True)
            for i in range(n_uploads)
        ]
        for th in v_threads:
            th.start()
        for th in v_threads:
            th.join()
        b_stop.set()
        th_sample.join(timeout=2)
        dict_result.update(
            {
                "elapsed_s": round(time.monotonic() - d_begin, 2),
                "rss_base_mb": round(n_rss_base / 1024, 1),
                "rss_peak_mb": round(n_rss_peak / 1024, 1),
                "rss_delta_mb": round((n_rss_peak - n_rss_base) / 1024, 1),
                "errors": v_errors,
            }
        )
        return dict_result
    finally:
        server.stop()


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--mode", choices=["range", "assembly", "all"], default="range")
    parser.add_argument("--data-mb", type=int, default=256, help="冷块读模式的块大小")
    parser.add_argument("--rounds", type=int, default=5, help="冷块读模式的重启/逐出轮数")
    parser.add_argument("--uploads", type=int, default=4, help="装配内存模式的并发上传数")
    parser.add_argument("--mb-each", type=int, default=1024, help="装配内存模式每个上传的 MB")
    parser.add_argument("--root", default="/tmp/sp-p1-12", help="临时根目录")
    parser.add_argument("--out", default="", help="JSON 输出路径")
    args = parser.parse_args()
    path_base = Path(args.root)
    path_base.mkdir(parents=True, exist_ok=True)
    dict_result: dict = {}
    if args.mode in ("range", "all"):
        dict_result["range"] = measure_range(args.data_mb, args.rounds, path_base)
        print("range:", json.dumps(dict_result["range"], ensure_ascii=False))
    if args.mode in ("assembly", "all"):
        dict_result["assembly"] = measure_assembly(args.uploads, args.mb_each, path_base)
        print("assembly:", json.dumps(dict_result["assembly"], ensure_ascii=False))
    if args.out:
        Path(args.out).write_text(json.dumps(dict_result, indent=2, ensure_ascii=False))
        print("结果写入", args.out)
    return 0


if __name__ == "__main__":
    sys.exit(main())
