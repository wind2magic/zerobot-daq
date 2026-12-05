#!/usr/bin/env python3
"""专用三节点目录上的随机 kill/pause 与外部故障钩子；默认 72h，结果含成功应答历史校验。

partition/clock/capacity 钩子必须在隔离网络/时间/文件系统中成对 apply/heal。
钩子 JSON 为 {"partition": {"apply": [argv...], "heal": [argv...]}, ...}，不经 shell。
只给已由本工具创建的子进程发信号；不会向既有服务或宿主机修改网络/时钟/容量。
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import random
import signal
import subprocess
import tempfile
import time
import threading
import urllib.request
from datetime import datetime, timezone
from collections import Counter
from contextlib import contextmanager
from pathlib import Path

from failover_rto_drill import Node, free_port, http_request, k_nodes, k_token, resolve_bin, upload_small
from bench_write_path import parse_prom_value


def is_timeout(error: Exception) -> bool:
    return isinstance(error, TimeoutError) or isinstance(getattr(error, 'reason', None), TimeoutError)


def verify(node_target: Node, js_record: dict, retries: list | None = None) -> None:
    deadline = time.monotonic() + 60
    while True:
        code, data = http_request("GET", node_target.base_url() + "/v1/blobs/" + js_record["blob_id"],
            map_headers={"Authorization": f"Bearer {k_token}"}, b_binary=True, n_timeout=10)
        if code == 200 and hashlib.sha256(data).hexdigest() == js_record["sha256"]:
            return
        # 仅最终恢复屏障等待 metadata catch-up；故障期间读、404、错误摘要均立即失败。
        if retries is not None and code == 503 and time.monotonic() < deadline:
            try:
                error = json.loads(data).get("error", {})
            except (ValueError, AttributeError):
                error = {}
            if error.get("code") == "service_unavailable":
                retries.append({"node": node_target.str_node, "blob_id": js_record["blob_id"],
                                "status": code, "error": error})
                time.sleep(.2)
                continue
        raise RuntimeError(f"已成功应答对象读取或摘要失败: status={code}")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--duration", type=float, default=72 * 3600)
    parser.add_argument("--interval", type=float, default=30)
    parser.add_argument("--hold", type=float, default=3)
    parser.add_argument("--seed", type=int, default=20261021)
    parser.add_argument("--faults", default="kill,pause")
    parser.add_argument("--hooks", type=Path)
    parser.add_argument("--out", type=Path, required=True)
    args = parser.parse_args()
    if args.duration <= 0 or args.interval <= 0 or args.hold < 0:
        parser.error("时长/周期必须为正；hold 不得为负")
    faults = args.faults.split(",")
    hooks = json.loads(args.hooks.read_text()) if args.hooks else {}
    for fault in faults:
        if fault not in {"kill", "pause", "partition", "clock", "capacity"}:
            parser.error("未知故障类型")
        if fault not in {"kill", "pause"}:
            for phase in ("apply", "heal"):
                argv = hooks.get(fault, {}).get(phase)
                if not isinstance(argv, list) or not argv or not all(isinstance(arg, str) for arg in argv):
                    parser.error(f"{fault} 缺少 argv 形式的 {phase} 钩子")
    rng = random.Random(args.seed)
    root = Path(tempfile.mkdtemp(prefix="sp-chaos-"))
    ports = [(free_port(), free_port()) for _ in k_nodes]
    endpoints = ",".join(f"{name}=127.0.0.1:{rpc}" for name, (_, rpc) in zip(k_nodes, ports))
    nodes = [Node(name, root / name, http, rpc, endpoints, resolve_bin())
             for name, (http, rpc) in zip(k_nodes, ports)]
    acknowledged = []
    history = []
    lock = threading.Lock()
    stop_monitor = threading.Event()
    request_stats = {"count": 0, "max_seconds": 0.0, "timeouts": 0, "errors": 0}
    monitoring = {name: {"samples": 0, "metrics_samples": 0,
                        "apply_halted_max": 0, "apply_lag_max": 0,
                        "not_ready_max_seconds": 0.0, "errors": 0}
                  for name in k_nodes}
    final_nodes = {}
    read_retries = []
    counters = {"write_attempts": 0, "acknowledged": 0, "verified": 0}
    fault_counts = Counter()
    started = time.monotonic()
    result = {"status": "running", "seed": args.seed, "root": str(root), "faults": faults,
              "started_at": datetime.now(timezone.utc).isoformat(),
              "binary": str(resolve_bin()),
              "binary_sha256": hashlib.sha256(resolve_bin().read_bytes()).hexdigest(),
              "history": history, "acknowledged": acknowledged,
              "schema": 2, "counters": counters, "fault_counts": fault_counts,
              "requests": request_stats, "monitoring": monitoring, "final_nodes": final_nodes,
              "final_catchup_retries": read_retries,
              "scope": "不可变 blob 成功应答不丢与摘要检查；不是通用寄存器线性一致性证明"}
    def checkpoint():
        args.out.parent.mkdir(parents=True, exist_ok=True)
        result["elapsed_seconds"] = time.monotonic() - started
        temporary = args.out.with_suffix(args.out.suffix + '.tmp')
        with lock:
            temporary.write_text(json.dumps(result, indent=2) + '\n')
        temporary.replace(args.out)
    original_urlopen = urllib.request.urlopen

    @contextmanager
    def observed_urlopen(*v_args, **map_kwargs):
        begin = time.monotonic()
        try:
            with original_urlopen(*v_args, **map_kwargs) as response:
                yield response
        except Exception as error:
            with lock:
                request_stats["errors"] += 1
                request_stats["timeouts"] += int(is_timeout(error))
            raise
        finally:
            with lock:
                request_stats["count"] += 1
                request_stats["max_seconds"] = max(request_stats["max_seconds"], time.monotonic() - begin)

    def sample(node):
        code, _ = http_request("GET", node.base_url() + "/health/ready", n_timeout=2)
        status, raw = http_request("GET", node.base_url() + "/metrics", b_binary=True, n_timeout=2)
        if status != 200:
            raise RuntimeError(f"{node.str_node} metrics HTTP {status}")
        text = raw.decode()
        lag = parse_prom_value(text, "sp_raft_apply_lag")
        if lag is None:
            raise RuntimeError(f"{node.str_node} 缺少 sp_raft_apply_lag")
        # sp_apply_halted 仅在 apply halt 时创建；未出现表示未触发该锁存告警。
        halted = parse_prom_value(text, "sp_apply_halted") or 0
        stats = monitoring[node.str_node]
        with lock:
            stats["metrics_samples"] += 1
            stats["apply_lag_max"] = max(stats["apply_lag_max"], lag)
            stats["apply_halted_max"] = max(stats["apply_halted_max"], halted)
        (node.path_root / "metrics-final.prom").write_text(text)
        return {"ready": code == 200, "apply_lag": lag, "apply_halted": halted}

    def monitor():
        not_ready_since = {}
        with (root / "monitor.jsonl").open("w") as output:
            while not stop_monitor.is_set():
                for node in nodes:
                    stats = monitoring[node.str_node]
                    now = time.monotonic()
                    record = {"node": node.str_node, "elapsed": now - started}
                    try:
                        record.update(sample(node))
                    except Exception as error:
                        record.update(ready=False, error=str(error))
                        stats["errors"] += 1
                    stats["samples"] += 1
                    if record["ready"]:
                        not_ready_since.pop(node.str_node, None)
                    else:
                        since = not_ready_since.setdefault(node.str_node, now)
                        stats["not_ready_max_seconds"] = max(stats["not_ready_max_seconds"], time.monotonic() - since)
                    output.write(json.dumps(record) + "\n")
                output.flush()
                stop_monitor.wait(1)

    monitor_thread = threading.Thread(target=monitor, daemon=True)
    def event(str_kind: str, **map_fields) -> None:
        history.append({"elapsed": time.monotonic() - started, "event": str_kind, **map_fields})
    def healthy(opt_excluded: Node | None = None) -> list[Node]:
        return [node for node in nodes if node is not opt_excluded and node.proc is not None and node.proc.poll() is None and node.ready()]
    def hook(str_fault: str, str_phase: str, node_victim: Node) -> None:
        env = dict(os.environ, SP_CHAOS_ROOT=str(root), SP_CHAOS_NODE=node_victim.str_node,
                   SP_CHAOS_PID=str(node_victim.proc.pid if node_victim.proc else 0))
        subprocess.run(hooks[str_fault][str_phase], env=env, check=True, timeout=30,
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    try:
        urllib.request.urlopen = observed_urlopen
        for node in nodes:
            node.path_root.mkdir(parents=True)
            node.bootstrap()
            node.launch()
        deadline = time.monotonic() + 60
        while len(healthy()) != 3:
            if time.monotonic() > deadline:
                raise RuntimeError("三节点 readiness 超时")
            time.sleep(.5)
        monitor_thread.start()
        while time.monotonic() - started < args.duration:
            candidates = healthy()
            if not candidates:
                raise RuntimeError("没有就绪节点")
            counters["write_attempts"] += 1
            uploaded = upload_small(rng.choice(candidates), f"chaos-{args.seed}-{len(acknowledged)}")
            record = {"blob_id": uploaded["blob_id"], "sha256": hashlib.sha256(uploaded["data"]).hexdigest()}
            acknowledged.append(record)
            counters["acknowledged"] += 1
            event("write_ack", **record)
            victim, fault = rng.choice(nodes), rng.choice(faults)
            fault_counts[fault] += 1
            event("fault_begin", node=victim.str_node, fault=fault)
            checkpoint()
            try:
                if fault == "kill":
                    victim.kill()
                elif fault == "pause":
                    victim.proc.send_signal(signal.SIGSTOP)
                else:
                    hook(fault, "apply", victim)
                time.sleep(args.hold)
                survivors = healthy(victim)
                if not survivors:
                    raise RuntimeError("单故障后没有就绪幸存节点")
                # 此处读失败直接失败，不用重试掩盖读到错误内容；故障恢复时间另由 RTO 演练量化。
                verify(rng.choice(survivors), rng.choice(acknowledged))
            finally:
                if fault == "kill":
                    victim.launch()
                elif fault == "pause":
                    victim.proc.send_signal(signal.SIGCONT)
                else:
                    hook(fault, "heal", victim)
                event("fault_healed", node=victim.str_node, fault=fault)
            deadline = time.monotonic() + 60
            while len(healthy()) != 3:
                if time.monotonic() > deadline:
                    raise RuntimeError("故障恢复 readiness 超时")
                time.sleep(.5)
            time.sleep(min(args.interval, max(0, args.duration - (time.monotonic() - started))))
        stop_monitor.set()
        monitor_thread.join(timeout=15)
        if monitor_thread.is_alive():
            raise RuntimeError("监控线程未能退出")
        for node in nodes:
            final = sample(node)
            digest = hashlib.sha256()
            for record in acknowledged:
                verify(node, record, read_retries)
                counters["verified"] += 1
                digest.update((record["blob_id"] + ':' + record["sha256"] + '\n').encode())
            final.update(sample(node), verified=len(acknowledged), summary_sha256=digest.hexdigest())
            final_nodes[node.str_node] = final
            if not final["ready"] or final["apply_halted"] or final["apply_lag"] != 0:
                raise RuntimeError(f"最终节点不健康: {node.str_node}: {final}")
        if any(item["apply_halted_max"] or item["not_ready_max_seconds"] > 60 for item in monitoring.values()):
            raise RuntimeError("检测到 apply halted 或超过 60 秒 not ready")
        result["status"] = "passed"
    except Exception as error:
        result["status"] = "failed"
        result["failure_type"] = type(error).__name__
        result["failure"] = str(error)
    finally:
        stop_monitor.set()
        if monitor_thread.ident is not None:
            monitor_thread.join(timeout=15)
        urllib.request.urlopen = original_urlopen
        for node in nodes:
            if node.proc is not None and node.proc.poll() is None:
                node.proc.send_signal(signal.SIGCONT)
            node.stop()
        result["elapsed_seconds"] = time.monotonic() - started
        checkpoint()
    return int(result["status"] != "passed")


if __name__ == "__main__":
    raise SystemExit(main())
