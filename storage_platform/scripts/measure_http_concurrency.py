#!/usr/bin/env python3
"""HTTP 慢连接饱和与 C200 基线采集；只对明确指定的演练端点运行。"""
from __future__ import annotations

import argparse
import concurrent.futures
import json
import os
import socket
import ssl
import time
import urllib.parse
import urllib.request
from pathlib import Path


def percentile(v_values: list[float], d_fraction: float) -> float | None:
    return sorted(v_values)[min(len(v_values) - 1, int((len(v_values) - 1) * d_fraction))] if v_values else None


def measure(str_endpoint: str, str_path: str, n_concurrency: int, d_duration: float) -> dict:
    deadline = time.monotonic() + d_duration
    token = os.environ.get("SP_HTTP_BENCH_TOKEN", "")
    def worker() -> tuple[list[float], dict[str, int]]:
        elapsed, failures = [], {}
        while time.monotonic() < deadline:
            started = time.monotonic()
            try:
                headers = {"Authorization": f"Bearer {token}"} if token else {}
                request = urllib.request.Request(str_endpoint.rstrip("/") + str_path, headers=headers)
                with urllib.request.urlopen(request, timeout=5) as response:
                    response.read()
                elapsed.append(time.monotonic() - started)
            except Exception as error:
                code = str(getattr(error, "code", type(error).__name__))
                failures[code] = failures.get(code, 0) + 1
        return elapsed, failures
    started = time.monotonic()
    with concurrent.futures.ThreadPoolExecutor(max_workers=n_concurrency) as pool:
        results = list(pool.map(lambda _: worker(), range(n_concurrency)))
    elapsed = [value for values, _ in results for value in values]
    failures: dict[str, int] = {}
    for _, errors in results:
        for code, count in errors.items():
            failures[code] = failures.get(code, 0) + count
    wall = time.monotonic() - started
    return {"concurrency": n_concurrency, "success": len(elapsed), "failures": failures,
            "wall_seconds": wall, "ops_per_second": len(elapsed) / wall,
            "p99_seconds": percentile(elapsed, .99), "connection_reuse": False}


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--endpoint", required=True)
    parser.add_argument("--path", default="/health/live")
    parser.add_argument("--duration", type=float, default=30)
    parser.add_argument("--concurrency", type=int, default=200)
    parser.add_argument("--slow-connections", type=int, default=64)
    parser.add_argument("--out", type=Path, required=True)
    args = parser.parse_args()
    url = urllib.parse.urlsplit(args.endpoint)
    if url.scheme not in {"http", "https"} or not url.hostname or url.username or url.password:
        parser.error("endpoint 必须是不含凭据的 HTTP(S) 地址")
    if args.duration <= 0 or not 1 <= args.concurrency <= 4096 or not 0 <= args.slow_connections <= 4096:
        parser.error("并发/时长超出范围")
    result = {"baseline": measure(args.endpoint, args.path, args.concurrency, args.duration)}
    connections = []
    refused = 0
    try:
        for _ in range(args.slow_connections):
            sock = None
            try:
                sock = socket.create_connection((url.hostname, url.port or (443 if url.scheme == "https" else 80)), timeout=2)
                if url.scheme == "https":
                    sock = ssl.create_default_context().wrap_socket(sock, server_hostname=url.hostname)
                sock.sendall(b"GET /health/live HTTP/1.1\r\nHost: drill\r\nX-Slow: ")
                connections.append(sock)
            except OSError:
                if sock is not None:
                    sock.close()
                refused += 1
        result["slow_opened"] = len(connections)
        result["slow_connect_errors"] = refused
        result["saturated"] = measure(args.endpoint, args.path, args.concurrency, args.duration)
    finally:
        for sock in connections:
            sock.close()
    result["limitations"] = "慢连接可能在采样期间被超时回收；另用 wrk 的 keep-alive C200 结果作比较，二者口径不同。"
    args.out.write_text(json.dumps(result, indent=2) + "\n")
    return int(result["baseline"]["success"] == 0)


if __name__ == "__main__":
    raise SystemExit(main())
