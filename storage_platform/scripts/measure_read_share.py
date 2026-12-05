#!/usr/bin/env python3
"""从同一进程起止 Prometheus 文本计算业务 GET/HEAD 请求占比；计数器重置报错。"""
from __future__ import annotations
import argparse
import json
import math
import re
from pathlib import Path


def counts(str_text: str) -> dict[str, float]:
    result: dict[str, float] = {}
    for line in str_text.splitlines():
        match = re.fullmatch(r'sp_requests_total\{(.*)\}\s+([0-9.eE+\-]+)', line)
        if not match:
            continue
        route = re.search(r'(?:^|,)\s*route="([^"\\]*)"', match[1])
        status = re.search(r'(?:^|,)\s*status="([0-9]{3})"', match[1])
        if route and status and "/v1/" in route[1]:
            value = float(match[2])
            if not math.isfinite(value) or value < 0:
                raise ValueError("业务计数器非法")
            key = route[1] + "\0" + status[1]
            if key in result:
                raise ValueError("重复业务序列；须逐实例采样")
            result[key] = value
    return result


def read_share(str_before: str, str_after: str) -> dict:
    first, last = counts(str_before), counts(str_after)
    if not first or not last:
        raise ValueError("缺少业务请求样本；不能推断读占比")
    if set(first) - set(last):
        raise ValueError("序列消失；进程重启或采样目标变化")
    series_delta = {key: count - first.get(key, 0) for key, count in last.items()}
    if any(value < 0 for value in series_delta.values()):
        raise ValueError("计数器重置；须重新采集同一进程窗口")
    delta: dict[str, float] = {}
    for key, value in series_delta.items():
        route = key.split("\0", 1)[0]
        delta[route] = delta.get(route, 0) + value
    total = sum(delta.values())
    if total <= 0:
        raise ValueError("窗口没有业务请求")
    reads = sum(value for route, value in delta.items() if route.startswith(("GET ", "HEAD ")))
    return {"requests": total, "reads": reads, "read_ratio": reads / total, "by_route": delta,
            "lease_read_review_triggered": reads / total > .6}


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("before", type=Path)
    parser.add_argument("after", type=Path)
    parser.add_argument("--out", type=Path, required=True)
    args = parser.parse_args()
    args.out.write_text(json.dumps(read_share(args.before.read_text(), args.after.read_text()), indent=2) + "\n")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
