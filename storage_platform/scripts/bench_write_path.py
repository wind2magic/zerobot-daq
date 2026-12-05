#!/usr/bin/env python3
"""写路径压测：P0-1 判据 1–4 的本地执行器（3 节点 + 单 peer 延迟注入）。

用法（需要**启用节点 RPC** 的构建，否则三节点会退化为单节点并告警）：

    python3 scripts/bench_write_path.py --duration 300 --out /tmp/bench-baseline.json
    SP_RPC_BENCH_DELAY_MS=200 SP_RPC_BENCH_DELAY_PEERS=node-2 \\
        python3 scripts/bench_write_path.py --duration 300

测量口径：
- 写 = 一次对象上传（默认 1 KiB，可通过 --payload-bytes 轮转大小）的
  **客户端端到端耗时**（含重试前的首次尝试；失败单独计数，不混入分位数）。
- 每个并发档位（默认 1/4/16/64）各跑 `--duration` 秒；吞吐 = 成功次数 / 时长。
- 同时从 Leader 的 /metrics 采：`sp_raft_apply_lag`（全程 max 与末值）、
  `sp_raft_term`（起止差，判据 4 要求为 0）、按 peer 的复制 P99（若该 peer 有样本，
  需要用 `--delay-*` 或应用层注入产生慢 peer 才会明显）。
- 单 peer 延迟注入经 `NodeRpcTransport` 的压测缝实现（`SP_RPC_BENCH_DELAY_MS` +
  `SP_RPC_BENCH_DELAY_PEERS`，见 src/engine/rpc.cpp）：本机没有 root，`tc qdisc netem`
  不可用；该注入等价于在发往指定 peer 的复制 RPC 前 sleep，即 RTT 增加 2×delay。
  注入属于**压测专用**行为，生产不设置这两个变量。

判据对照（docs/2026-10-21-multi-role-review-remediation-plan.md P0-1）：
- 判据 1：`--delay-ms 200 --delay-peers node-2` 下，改前 P99 ≈ 200ms+，改后 <50ms；
- 判据 2：无注入时改后吞吐不低于改前（期望 ≥1.3×）；
- 判据 3：`apply_lag` 不随负载单调增长，5 分钟窗口 max < 1000 且末值 < 100；
- 判据 4：全程 `sp_raft_term` 增量为 0（无多余选举）。
本脚本只负责采集与打印，不做"通过/失败"裁决——数字写进提交信息由评审对账。
"""

from __future__ import annotations

import argparse
import hashlib
import http.client
import json
import os
import re
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import threading
import time
import urllib.request
import platform
import uuid
from datetime import datetime, timezone
from pathlib import Path

k_nodes = ["node-1", "node-2", "node-3"]
k_project = "a" * 32
k_token = "b" * 64
k_part_bytes = 1024


def bench_env() -> dict:
    """压测子进程的环境：自定义 gRPC 工具链需要动态库搜索路径。

    SP_BENCH_LD_LIBRARY_PATH 显式覆盖；否则若本机存在 ~/opt/sp-grpc/lib（仓库文档的
    自建 gRPC 位置）就追加进去。CI 上该目录不存在，行为不变。
    """
    env = dict(os.environ)
    for name in list(env):
        if name.lower().endswith('_proxy'):
            env.pop(name)
    env['NO_PROXY'] = env['no_proxy'] = '*'
    str_extra = os.environ.get("SP_BENCH_LD_LIBRARY_PATH", "")
    if not str_extra:
        path_local = Path.home() / "opt" / "sp-grpc" / "lib"
        if path_local.is_dir():
            str_extra = str(path_local)
    if str_extra:
        env["LD_LIBRARY_PATH"] = str_extra + (":" + env["LD_LIBRARY_PATH"]
                                              if env.get("LD_LIBRARY_PATH") else "")
    return env


def free_port() -> int:
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        return int(sock.getsockname()[1])


def sample_clocks() -> dict:
    sample = {'monotonic': time.monotonic(), 'wall_time': time.time()}
    if hasattr(time, 'CLOCK_BOOTTIME'):
        sample['boottime'] = time.clock_gettime(time.CLOCK_BOOTTIME)
    return sample


def summarize_clocks(samples: list[dict]) -> dict:
    """仅提供执行条件证据；时钟跳变绝不豁免业务失败或改写门禁。"""
    summary = {'samples': len(samples), 'max_sample_gap_sec': 0.0,
               'max_wall_discontinuity_sec': 0.0,
               'max_suspend_gap_sec': None, 'discontinuities': []}
    for before, after in zip(samples, samples[1:]):
        elapsed = after['monotonic'] - before['monotonic']
        wall_jump = after['wall_time'] - before['wall_time'] - elapsed
        summary['max_sample_gap_sec'] = max(summary['max_sample_gap_sec'], elapsed)
        summary['max_wall_discontinuity_sec'] = max(
            summary['max_wall_discontinuity_sec'], abs(wall_jump))
        anomaly = {'monotonic': after['monotonic'],
                   'wall_discontinuity_sec': wall_jump}
        suspend_gap = 0.0
        if 'boottime' in before and 'boottime' in after:
            suspend_gap = after['boottime'] - before['boottime'] - elapsed
            summary['max_suspend_gap_sec'] = max(
                summary['max_suspend_gap_sec'] or 0.0, suspend_gap)
            anomaly['suspend_gap_sec'] = suspend_gap
        if abs(wall_jump) > 1.0 or suspend_gap > 1.0:
            summary['discontinuities'].append(anomaly)
    return summary


def resolve_bin() -> Path:
    """默认取启用节点 RPC 的构建；可用 SP_BENCH_BIN 覆盖。"""
    str_env = os.environ.get("SP_BENCH_BIN")
    if str_env:
        path_bin = Path(str_env).resolve()
        if not path_bin.is_file():
            sys.exit(f"SP_BENCH_BIN 不存在：{path_bin}")
        return path_bin
    for str_candidate in ("build-grpc/storage-server", "build/storage-server"):
        path_bin = (Path(__file__).resolve().parents[1] / str_candidate).resolve()
        if path_bin.is_file():
            return path_bin
    sys.exit("找不到 storage-server；先构建 build-grpc/ 或设置 SP_BENCH_BIN")


def parse_prom_value(str_text: str, str_name: str) -> float | None:
    for str_line in str_text.splitlines():
        if str_line.startswith(str_name + " "):
            return float(str_line.split()[1])
    return None


def parse_histogram_sum_count(str_text: str, str_name: str,
                              str_labels: str) -> tuple[float, float] | None:
    """汇总匹配序列的 (sum, count)；均值不受桶边界（5ms 起）饱和影响。"""
    d_sum = None
    d_count = None
    # 无标签直方图渲染为 `name_sum <v>`（无花括号），有标签则为 `name_sum{...} <v>`。
    str_sum_prefix = str_name + "_sum"
    str_count_prefix = str_name + "_count"
    for str_line in str_text.splitlines():
        if not str_line.startswith(str_sum_prefix):
            if str_line.startswith(str_count_prefix):
                str_rest = str_line[len(str_count_prefix):]
                if (str_rest.startswith("{") or str_rest.startswith(" ")) and (
                        not str_labels or str_labels in str_line):
                    d_count = (d_count or 0.0) + float(str_line.split()[-1])
            continue
        # 避免把 `_count`/其它前缀误判为 sum：前缀后必须是空格或 '{'。
        str_rest = str_line[len(str_sum_prefix):]
        if not (str_rest.startswith("{") or str_rest.startswith(" ")):
            continue
        if not str_labels or str_labels in str_line:
            d_sum = (d_sum or 0.0) + float(str_line.split()[-1])
    if d_sum is None or d_count is None or d_count <= 0:
        return None
    return d_sum, d_count


def parse_histogram_quantile(str_text: str, str_name: str, str_labels: str,
                             d_quantile: float) -> float | None:
    """按 Prometheus histogram_quantile 的定义从桶计数插值（route/peer 用精确标签匹配）。"""
    map_buckets: dict[float, float] = {}
    d_count = None
    str_prefix = str_name + "_bucket{"
    for str_line in str_text.splitlines():
        if not str_line.startswith(str_prefix):
            continue
        if str_labels and str_labels not in str_line:
            continue
        m_le = re.search(r'le="([^"]+)"', str_line)
        if not m_le:
            continue
        str_le = m_le.group(1)
        d_le = float("inf") if str_le == "+Inf" else float(str_le)
        map_buckets[d_le] = map_buckets.get(d_le, 0.0) + float(str_line.split()[-1])
    if not map_buckets:
        return None
    d_count = map_buckets.get(float("inf"))
    if d_count is None or d_count <= 0:
        return None
    d_rank = d_quantile * d_count
    v_sorted = sorted(map_buckets.items())
    d_prev_le = 0.0
    d_prev_cum = 0.0
    for d_le, d_cum in v_sorted:
        if d_cum >= d_rank:
            if d_le == float("inf"):
                return d_prev_le
            d_span = d_le - d_prev_le
            d_rank_in_bucket = d_rank - d_prev_cum
            d_bucket_count = d_cum - d_prev_cum
            if d_bucket_count <= 0:
                return d_le
            return d_prev_le + d_span * (d_rank_in_bucket / d_bucket_count)
        d_prev_le = d_le
        d_prev_cum = d_cum
    return None  # +Inf 桶必然存在；走到这里说明桶数据不完整，按"无分位数"处理。


class Node:
    def __init__(self, str_node: str, path_root: Path, path_bin: Path, n_http: int,
                 n_rpc: int, str_endpoints: str, str_delay_ms: int,
                 str_delay_peers: str):
        self.str_node = str_node
        self.path_root = path_root
        self.path_bin = path_bin
        self.n_http = n_http
        self.n_rpc = n_rpc
        self.str_endpoints = str_endpoints
        self.str_delay_ms = str_delay_ms
        self.str_delay_peers = str_delay_peers
        self.proc: subprocess.Popen | None = None

    def bootstrap(self) -> None:
        self.path_root.mkdir(parents=True, exist_ok=True)
        env = dict(bench_env(), STORAGE_ROOT=str(self.path_root), SP_BOOTSTRAP_TOKEN=k_token)
        for v_args in (["bootstrap-project", "bench-demo", "--id", k_project],
                       ["bootstrap-token", k_project, "--write"]):
            subprocess.run([str(self.path_bin), *v_args], env=env, check=True,
                           capture_output=True)

    def launch(self, path_log: Path) -> None:
        env = dict(
            bench_env(),
            STORAGE_ROOT=str(self.path_root),
            AUTH_LEGACY_TOKEN_MODE="shadow",
            NODE_ID=self.str_node,
            CLUSTER_ID="sp-bench",
            CLUSTER_NODES=",".join(k_nodes),
            CLUSTER_NODE_ENDPOINTS=self.str_endpoints,
            NODE_RPC_ADDRESS="127.0.0.1",
            NODE_RPC_PORT=str(self.n_rpc),
            LISTEN_ADDRESS="127.0.0.1",
            PORT=str(self.n_http),
            LOG_PATH=str(path_log),
            # 压测期让维护循环高频运行（判据 3/4 观察 apply_lag 与任期）。
            EXPIRE_SWEEP_SECONDS="2",
            GC_GRACE_SECONDS="2",
            METRICS_REFRESH_SECONDS="1",
            # 压测连接与上传许可都要高于并发档位，否则测到的是限流而不是写路径
            # （UPLOAD_CONCURRENCY 默认 4、MAX_CONNECTIONS_PER_IP 默认 48）。
            UPLOAD_CONCURRENCY="256",
            DOWNLOAD_CONCURRENCY="256",
            CONNECTION_LIMIT="512",
            MAX_CONNECTIONS_PER_IP="0",
        )
        if self.str_delay_ms and str(self.str_delay_ms) != "0":
            env["SP_RPC_BENCH_DELAY_MS"] = self.str_delay_ms
            env["SP_RPC_BENCH_DELAY_PEERS"] = self.str_delay_peers
        self.runtime_config = {key: env[key] for key in (
            'UPLOAD_CONCURRENCY', 'DOWNLOAD_CONCURRENCY', 'CONNECTION_LIMIT',
            'MAX_CONNECTIONS_PER_IP', 'METRICS_REFRESH_SECONDS',
            'PART_SIZE', 'MIN_FREE_RATIO', 'WRITE_QUORUM_TIMEOUT_MS') if key in env}
        # gRPC/运行库的诊断不经过 LOG_PATH；保留它们，避免连接失效只剩 optional 空值。
        with path_log.with_suffix('.stderr').open('ab') as output:
            self.proc = subprocess.Popen([str(self.path_bin)], env=env,
                                         stdout=output, stderr=subprocess.STDOUT)

    def endpoint(self) -> str:
        return f"http://127.0.0.1:{self.n_http}"

    def stop(self) -> None:
        if self.proc is None:
            return
        self.proc.send_signal(signal.SIGTERM)
        try:
            self.proc.wait(timeout=20)
        except subprocess.TimeoutExpired:
            self.proc.kill()
            self.proc.wait(timeout=5)
        self.proc = None

    def ready(self, timeout: float = 40.0) -> bool:
        tp_deadline = time.monotonic() + timeout
        while time.monotonic() < tp_deadline:
            try:
                with urllib.request.urlopen(self.endpoint() + "/health/ready", timeout=1) as res:
                    if res.status == 200:
                        return True
            except Exception:
                time.sleep(0.3)
        return False

    def metrics(self) -> str:
        with urllib.request.urlopen(self.endpoint() + "/metrics", timeout=10) as res:
            return res.read().decode("utf-8", "replace")


def do_write(conn: http.client.HTTPConnection, str_token: str, by_data: bytes,
             str_sha: str, n_seq: int, evidence: list | None = None,
             part_size: int | None = None) -> tuple[bool, int, str]:
    """Upload using negotiated part boundaries; verify the final acknowledgement."""
    str_key = f"bench-{n_seq}-{os.getpid()}-{threading.get_ident()}"
    by_body = json.dumps({"size": len(by_data), "sha256": str_sha}).encode()
    conn.request("POST", "/v1/uploads", body=by_body, headers={
        "Authorization": f"Bearer {str_token}",
        "Content-Type": "application/json",
        "Idempotency-Key": str_key,
    })
    res = conn.getresponse()
    by_resp = res.read()
    capture_response(evidence, res, by_resp, 'POST /v1/uploads')
    if res.status != 201:
        return False, res.status, _error_code(by_resp)
    try:
        str_upload_id = json.loads(by_resp)["upload_id"]
    except Exception:
        return False, res.status, "bad_body"
    n_part_size = part_size or len(by_data)
    for n_part, n_offset in enumerate(range(0, len(by_data), n_part_size)):
        by_part = by_data[n_offset:n_offset + n_part_size]
        conn.request("PUT", f"/v1/uploads/{str_upload_id}/parts/{n_part}", body=by_part, headers={
            "Authorization": f"Bearer {str_token}",
            "X-Content-SHA256": hashlib.sha256(by_part).hexdigest(),
        })
        res = conn.getresponse()
        by_resp = res.read()
        capture_response(evidence, res, by_resp, 'PUT /v1/uploads/{id}/parts/{number}')
        if res.status != 200:
            return False, res.status, _error_code(by_resp)
    conn.request("POST", f"/v1/uploads/{str_upload_id}/complete", body=b"{}", headers={
        "Authorization": f"Bearer {str_token}",
        "Content-Type": "application/json",
    })
    res = conn.getresponse()
    by_resp = res.read()
    capture_response(evidence, res, by_resp, 'POST /v1/uploads/{id}/complete')
    if res.status != 200:
        return False, res.status, _error_code(by_resp)
    try:
        complete = json.loads(by_resp)
        if (not isinstance(complete.get('blob_id'), str) or not complete['blob_id']
                or complete.get('size') != len(by_data) or complete.get('sha256') != str_sha):
            raise ValueError('upload completion size/SHA256/blob_id mismatch')
    except (ValueError, TypeError, AttributeError) as error:
        if evidence is not None:
            evidence.append({'route': 'POST /v1/uploads/{id}/complete', 'status': 200,
                             'code': 'invalid_acknowledgement', 'detail': str(error)})
        return False, 200, 'invalid_acknowledgement'
    if evidence is not None:
        evidence[-1].update(acknowledged={"blob_id": complete["blob_id"],
            "size": len(by_data), "sha256": str_sha,
            "parts": (len(by_data) + n_part_size - 1) // n_part_size})
    return True, 200, ""


def audit_acknowledged(endpoints: dict[str, str], str_token: str,
                       acknowledged: list[dict], evidence_file=None) -> dict:
    """Read every accepted object in full on every node; never retry bad bytes."""
    result = {"objects": len(acknowledged), "checked": 0, "failed": 0,
              "bytes": 0, "nodes": {}, "multipart_objects": sum(
                  item["parts"] > 1 for item in acknowledged)}
    for node, endpoint in endpoints.items():
        state = {"checked": 0, "failed": 0, "bytes": 0}
        conn = http.client.HTTPConnection(endpoint.split("://", 1)[1], timeout=30)
        try:
            for item in acknowledged:
                records = []
                record = {"phase": "acknowledged_object_audit", "node": node, **item}
                try:
                    conn.request("GET", f"/v1/blobs/{item['blob_id']}", headers={
                        "Authorization": f"Bearer {str_token}"})
                    res = conn.getresponse()
                    body = res.read()
                    capture_response(records, res, body, "GET /v1/blobs/{id}")
                    record.update(records[-1], actual_bytes=len(body),
                                  actual_sha256=hashlib.sha256(body).hexdigest())
                    passed = (res.status == 200 and len(body) == item["size"]
                              and record["actual_sha256"] == item["sha256"])
                    if res.status == 200 and not passed:
                        record["code"] = "read_integrity_mismatch"
                except Exception as error:
                    record.update(status=0, code="transport", detail=str(error))
                    passed = False
                    conn.close()
                    conn = http.client.HTTPConnection(endpoint.split("://", 1)[1], timeout=30)
                record["passed"] = passed
                state["checked"] += 1
                state["failed"] += int(not passed)
                state["bytes"] += item["size"] if passed else 0
                write_response_evidence(evidence_file, [record])
        finally:
            conn.close()
        result["nodes"][node] = state
        for key in ("checked", "failed", "bytes"):
            result[key] += state[key]
    result["complete"] = bool(endpoints) and bool(acknowledged) and result["failed"] == 0 and result["checked"] == len(acknowledged) * len(endpoints)
    return result


def _error_code(by_body: bytes) -> str:
    try:
        js_error = json.loads(by_body).get("error", {})
        str_code = str(js_error.get("code", ""))
        if os.environ.get("SP_BENCH_DEBUG"):
            return str_code + " " + str(js_error.get("message", ""))[:80]
        return str_code
    except Exception:
        return ""


_response_evidence_lock = threading.Lock()


def write_response_evidence(output, records: list[dict]) -> None:
    if output is None or not records:
        return
    # 读探针与上传线程共享同一个 TextIO，不能分别只保护各自的统计锁。
    text = ''.join(json.dumps(record) + '\n' for record in records)
    with _response_evidence_lock:
        output.write(text)
        output.flush()


def capture_response(evidence: list | None, response, body: bytes, route: str) -> None:
    if evidence is None:
        return
    record = {"route": route, "status": response.status,
              "request_id": response.getheader("X-Request-ID"),
              "retry_after": response.getheader("Retry-After")}
    if response.status >= 400:
        record["body"] = body.decode("utf-8", "replace")
        try:
            error = json.loads(body).get("error", {})
            record.update(code=error.get("code"), detail=error.get("detail"),
                          message=error.get("message"),
                          request_id=record["request_id"] or error.get("request_id"))
        except (ValueError, AttributeError):
            record["code"] = "bad_body"
    evidence.append(record)


def failure_class(status: int, code: str, retry_after: str | None) -> str:
    if status == 503 and code == "service_unavailable":
        try:
            if retry_after is not None and float(retry_after) > 0:
                return "backpressure_candidate"
        except (TypeError, ValueError):
            pass
        return "service_unavailable_unqualified"
    if code == "database_unavailable":
        return "database_unavailable"
    return "transport" if status == 0 else "other"


def run_level(endpoint: str, str_token: str, n_concurrency: int, d_duration: float,
              by_data: bytes, str_sha: str, list_samples: list[float],
              list_failures: list[int], n_seq_start: int,
              evidence_file=None, diagnostics: dict | None = None,
              payload_bytes: list[int] | None = None, part_size: int | None = None,
              acknowledged: list[dict] | None = None) -> tuple[int, int, dict]:
    """跑一个并发档位；返回 (成功数, 失败数)。样本写入 list_samples（毫秒）。"""
    b_stop = threading.Event()
    n_ok = [0]
    n_fail = [0]
    dict_status: dict[str, int] = {}
    classes: dict[str, int] = {}
    sizes = payload_bytes or [k_part_bytes]
    by_size: dict[int, dict] = {}
    mtx = threading.Lock()

    def worker(n_worker: int) -> None:
        str_host = endpoint.split("://", 1)[1]
        conn = http.client.HTTPConnection(str_host, timeout=30)
        n_seq = n_seq_start + n_worker
        n_iteration = 0
        while not b_stop.is_set():
            # 唯一内容：按大小重复并截断 sha256(序号)。相同内容会让所有写命中同一个
            # chunk id，并发写同一块会争抢代际预约（压测伪影，不是写路径的并发表现）。
            n_size = sizes[(n_worker + n_iteration) % len(sizes)]
            n_iteration += 1
            by_write = (hashlib.sha256(str(n_seq).encode()).digest() * ((n_size + 31) // 32))[:n_size]
            str_write_sha = hashlib.sha256(by_write).hexdigest()
            tp_start = time.monotonic()
            responses = []
            try:
                if part_size is None:
                    b_ok, n_status, str_code = do_write(conn, str_token, by_write,
                                                        str_write_sha, n_seq, responses)
                else:
                    b_ok, n_status, str_code = do_write(conn, str_token, by_write,
                        str_write_sha, n_seq, responses, part_size=part_size)
            except Exception as error:
                b_ok, n_status, str_code = False, 0, "transport"
                responses.append({"status": 0, "code": "transport",
                                  "route": "upload (transport stage unavailable)",
                                  "exception": type(error).__name__, "detail": str(error)})
                try:
                    conn.close()
                except Exception:
                    pass
                conn = http.client.HTTPConnection(str_host, timeout=30)
            d_ms = (time.monotonic() - tp_start) * 1000.0
            n_seq += 10000
            with mtx:
                if evidence_file is not None:
                    for response in responses:
                        response.update(concurrency=n_concurrency, worker=n_worker,
                                        upload_elapsed_ms=d_ms, monotonic=time.monotonic(), payload_bytes=n_size)
                    write_response_evidence(evidence_file, responses)
                if b_ok:
                    if acknowledged is not None:
                        acknowledged.append(responses[-1]["acknowledged"])
                    list_samples.append(d_ms)
                    n_ok[0] += 1
                else:
                    n_fail[0] += 1
                    dict_status[f"{n_status} {str_code}"] = dict_status.get(
                        f"{n_status} {str_code}", 0) + 1
                    final_response = responses[-1] if responses else {}
                    category = failure_class(n_status, final_response.get('code') or str_code,
                                             final_response.get('retry_after'))
                    classes[category] = classes.get(category, 0) + 1
                sample = by_size.setdefault(n_size, {"ok": 0, "failed": 0, "samples": []})
                sample["ok" if b_ok else "failed"] += 1
                if b_ok:
                    sample["samples"].append(d_ms)
        conn.close()

    v_threads = [threading.Thread(target=worker, args=(i,), daemon=True)
                 for i in range(n_concurrency)]
    for thread in v_threads:
        thread.start()
    try:
        time.sleep(d_duration)
    finally:
        # Ctrl-C 仍须先收束写线程；否则 main 的文件上下文先退出，后台线程随后
        # 写入已关闭的 responses.jsonl，既丢现场又以次生异常掩盖原始中断。
        b_stop.set()
        for thread in v_threads:
            thread.join(timeout=35)
    if any(thread.is_alive() for thread in v_threads):
        raise RuntimeError("写线程未在截止时间退出，拒绝发布不完整结果")
    if evidence_file is not None:
        evidence_file.flush()
    if diagnostics is not None:
        diagnostics.update(failure_classes=classes, attempts=n_ok[0] + n_fail[0],
                           failure_rate=n_fail[0] / max(1, n_ok[0] + n_fail[0]))
        diagnostics["payloads"] = {str(size): {"ok": sample["ok"], "failed": sample["failed"],
            "p50_ms": percentile(sample["samples"], .50), "p99_ms": percentile(sample["samples"], .99)}
            for size, sample in by_size.items()}
    list_failures.append(n_fail[0])
    return n_ok[0], n_fail[0], dict(sorted(dict_status.items(), key=lambda kv: -kv[1]))


def upload_probe_blob(endpoint: str, str_token: str) -> str | None:
    """上传一个 1KiB 探针对象，返回 blob_id（读探针用它打读路径）。"""
    by_data = hashlib.sha256(b"read-probe").digest() * 32
    str_sha = hashlib.sha256(by_data).hexdigest()
    str_host = endpoint.split("://", 1)[1]
    conn = http.client.HTTPConnection(str_host, timeout=30)
    try:
        conn.request("POST", "/v1/uploads",
                     body=json.dumps({"size": len(by_data), "sha256": str_sha}),
                     headers={"Authorization": f"Bearer {str_token}",
                              "Content-Type": "application/json",
                              "Idempotency-Key": f"read-probe-{time.time_ns()}"})
        res = conn.getresponse()
        js_up = json.loads(res.read())
        if res.status != 201:
            return None
        str_upload = js_up["upload_id"]
        conn.request("PUT", f"/v1/uploads/{str_upload}/parts/0", body=by_data,
                     headers={"Authorization": f"Bearer {str_token}",
                              "X-Content-SHA256": str_sha,
                              "Content-Type": "application/octet-stream"})
        res = conn.getresponse()
        res.read()
        if res.status != 200:
            return None
        conn.request("POST", f"/v1/uploads/{str_upload}/complete", body=b"{}",
                     headers={"Authorization": f"Bearer {str_token}",
                              "Content-Type": "application/json"})
        res = conn.getresponse()
        js_blob = json.loads(res.read())
        return js_blob.get("blob_id") if res.status == 200 else None
    except Exception:
        return None
    finally:
        conn.close()


def probe_readers(endpoint: str, str_blob_id: str, n_threads: int,
                  b_stop: threading.Event, evidence_file=None) -> tuple[list[float], list[int], list[int], list[threading.Thread]]:
    """启动 n_threads 个读线程；返回样本、计数和线程句柄，调用方负责停止并 join。"""
    list_samples: list[float] = []
    n_ok = [0]
    n_fail = [0]
    mtx = threading.Lock()
    str_host = endpoint.split("://", 1)[1]
    by_expected = hashlib.sha256(b"read-probe").digest() * 32

    def worker() -> None:
        conn = http.client.HTTPConnection(str_host, timeout=10)
        while not b_stop.is_set():
            tp_start = time.monotonic()
            evidence = []
            try:
                conn.request("GET", f"/v1/blobs/{str_blob_id}", headers={
                    "Authorization": f"Bearer {k_token}", "Range": "bytes=0-1023"})
                res = conn.getresponse()
                by_body = res.read()
                b_ok = res.status == 206 and by_body == by_expected
                if not b_ok:
                    capture_response(evidence, res, by_body, 'GET /v1/blobs/{id}')
                    if res.status == 206:
                        evidence[-1].update(code='read_integrity_mismatch',
                                            actual_bytes=len(by_body))
            except Exception as error:
                b_ok = False
                evidence.append({'route': 'GET /v1/blobs/{id}', 'status': 0,
                                 'code': type(error).__name__, 'detail': str(error)})
                try:
                    conn.close()
                except Exception:
                    pass
                conn = http.client.HTTPConnection(str_host, timeout=10)
            d_ms = (time.monotonic() - tp_start) * 1000.0
            with mtx:
                if b_ok:
                    list_samples.append(d_ms)
                    n_ok[0] += 1
                else:
                    n_fail[0] += 1
                if evidence_file is not None:
                    for record in evidence:
                        record.update(monotonic=time.monotonic(), read_elapsed_ms=d_ms)
                    write_response_evidence(evidence_file, evidence)
        conn.close()

    v_threads = [threading.Thread(target=worker, daemon=True) for _ in range(n_threads)]
    for thread in v_threads:
        thread.start()
    return list_samples, n_ok, n_fail, v_threads


def stop_probe_readers(b_stop: threading.Event, v_threads: list[threading.Thread]) -> None:
    """停止一组读探针并等待其连接退出，避免基线与负载阶段重叠。"""
    b_stop.set()
    tp_deadline = time.monotonic() + 12
    for thread in v_threads:
        thread.join(timeout=max(0, tp_deadline - time.monotonic()))
    if any(thread.is_alive() for thread in v_threads):
        raise RuntimeError("读探针未在期限内退出，拒绝继续采样重叠窗口")


def percentile(list_values: list[float], d_quantile: float) -> float | None:
    if not list_values:
        return None
    v_sorted = sorted(list_values)
    n_index = min(len(v_sorted) - 1, max(0, int(round(d_quantile * (len(v_sorted) - 1)))))
    return v_sorted[n_index]


def main() -> int:
    parser = argparse.ArgumentParser(description="写路径压测（P0-1）")
    parser.add_argument("--duration", type=float, default=300.0, help="每档位时长（秒）")
    parser.add_argument("--concurrency", default="1,4,16,64", help="并发档位，逗号分隔")
    parser.add_argument("--out", default="", help="结果 JSON 输出路径")
    parser.add_argument("--delay-ms", default=os.environ.get("SP_RPC_BENCH_DELAY_MS", "0"),
                        help="单 peer 应用层复制延迟（毫秒，0=关闭）")
    parser.add_argument("--delay-peers", default=os.environ.get("SP_RPC_BENCH_DELAY_PEERS", ""),
                        help="受延迟影响的 peer（逗号分隔，如 node-2）")
    parser.add_argument("--read-probe", type=int, default=0,
                        help="每档位并发的 1KiB Range 读探针线程数（0=关闭；P1-5 取证）")
    parser.add_argument("--read-probe-idle-sec", type=float, default=2.0,
                        help="每档位开始前的纯读基线时长（秒）")
    parser.add_argument("--payload-bytes", default="1024",
                        help="上传大小列表（字节，轮转；默认 1024，最大 64 MiB）")
    parser.add_argument("--audit-acknowledged", action="store_true",
                        help="负载结束后逐节点全文读取所有成功确认的对象并校验大小和 SHA256")
    parser.add_argument("--root", default=os.environ.get("SP_BENCH_ROOT", ""),
                        help="数据根目录（默认 mkdtemp）")
    args = parser.parse_args()
    # urllib 的回环探针与 http.client 使用同一条直连路径。
    urllib.request.install_opener(urllib.request.build_opener(urllib.request.ProxyHandler({})))
    if args.duration <= 0:
        parser.error('--duration 必须为正')
    try:
        sizes = [int(value) for value in args.payload_bytes.split(',')]
        if not sizes or any(size < 1 or size > 64 << 20 for size in sizes) or len(set(sizes)) != len(sizes):
            raise ValueError()
    except ValueError:
        parser.error('--payload-bytes 必须为互不重复的 1 到 67108864 字节整数')
    try:
        levels = [int(value) for value in args.concurrency.split(',')]
        if not levels or any(value < 1 for value in levels) or len(set(levels)) != len(levels):
            raise ValueError()
    except ValueError:
        parser.error('--concurrency 必须为互不重复的正整数')

    path_bin = resolve_bin()
    path_root = Path(args.root) if args.root else Path(tempfile.mkdtemp(prefix="sp-bench-"))
    if path_root.exists() and any(path_root.iterdir()):
        shutil.rmtree(path_root)
    path_root.mkdir(parents=True, exist_ok=True)

    map_rpc = {n: free_port() for n in k_nodes}
    map_http = {n: free_port() for n in k_nodes}
    str_endpoints = ",".join(f"{n}=127.0.0.1:{map_rpc[n]}" for n in k_nodes)

    dict_nodes: dict[str, Node] = {}
    for str_node in k_nodes:
        dict_nodes[str_node] = Node(str_node, path_root / "data" / str_node, path_bin,
                                    map_http[str_node], map_rpc[str_node], str_endpoints,
                                    args.delay_ms, args.delay_peers)
        dict_nodes[str_node].bootstrap()

    v_levels = [int(x) for x in args.concurrency.split(",") if x.strip()]
    by_data = hashlib.sha256(b"x").digest() * (k_part_bytes // 32)
    str_sha = hashlib.sha256(by_data).hexdigest()

    dict_summary: dict = {
        "binary": str(path_bin),
        "root": str(path_root),
        "duration_sec": args.duration,
        "delay_ms": int(args.delay_ms) if str(args.delay_ms).isdigit() else 0,
        "delay_peers": args.delay_peers,
        "levels": [],
        "apply_lag": {},
        "term": {},
        "leader": "",
        "schema": 2,
        "run_id": uuid.uuid4().hex,
        "started_at": datetime.now(timezone.utc).isoformat(),
        "environment": {"platform": platform.platform(), "cpu_count": os.cpu_count(),
                        "binary_sha256": hashlib.sha256(path_bin.read_bytes()).hexdigest(),
                        "commit": subprocess.check_output(['git', 'rev-parse', 'HEAD'], cwd=Path(__file__).resolve().parents[1], text=True).strip(),
                        "meminfo": Path('/proc/meminfo').read_text(),
                        "mountinfo": Path('/proc/self/mountinfo').read_text(),
                        "config": {name: value for name, value in bench_env().items()
                                   if name in {'PART_SIZE', 'REPLICATION_FACTOR', 'SP_RPC_BENCH_DELAY_MS', 'SP_RPC_BENCH_DELAY_PEERS'}},
                        "topology": str_endpoints},
        "evidence": {"responses": str(path_root / 'responses.jsonl'),
                     "telemetry": str(path_root / 'telemetry.jsonl')},
    }
    list_failures: list[int] = []
    stop_monitor = threading.Event()
    telemetry_errors = []
    clock_samples = []
    lag_samples = []
    node_observations = {name: {'samples': 0, 'max': {}, 'first': {}, 'last': {}} for name in k_nodes}
    def monitor():
        with (path_root / 'telemetry.jsonl').open('w') as output:
            while not stop_monitor.is_set():
                for name, node in dict_nodes.items():
                    record = {'monotonic': time.monotonic(), 'node': name}
                    try:
                        text = node.metrics()
                        record['metrics'] = text
                        lag = parse_prom_value(text, 'sp_raft_apply_lag')
                        if lag is None:
                            raise ValueError('缺少 sp_raft_apply_lag')
                        lag_samples.append(lag)
                        observations = node_observations[name]
                        for metric in ('sp_raft_apply_lag', 'sp_file_queue_length', 'sp_file_queue_capacity',
                                       'sp_write_budget_reserved_bytes', 'sp_write_budget_sample_valid',
                                       'sp_write_rejected_capacity_total', 'sp_db_unavailable_total'):
                            value = parse_prom_value(text, metric)
                            if value is None or (metric == 'sp_write_budget_sample_valid' and value != 1):
                                raise ValueError(f'指标缺失或无效: {metric}={value}')
                            observations['max'][metric] = max(observations['max'].get(metric, value), value)
                            observations['first'].setdefault(metric, value)
                            observations['last'][metric] = value
                        observations['samples'] += 1
                    except Exception as error:
                        record['error'] = str(error)
                        telemetry_errors.append({'node': name, 'error': str(error)})
                    output.write(json.dumps(record) + '\n')
                clock_sample = sample_clocks()
                clock_samples.append(clock_sample)
                output.write(json.dumps({**clock_sample,
                    'diskstats': Path('/proc/diskstats').read_text()}) + '\n')
                output.flush()
                stop_monitor.wait(1)
    monitor_thread = threading.Thread(target=monitor, daemon=True)
    response_file = (path_root / 'responses.jsonl').open('w')
    try:
        for str_node in k_nodes:
            dict_nodes[str_node].launch(path_root / f"{str_node}.out")
        b_ready = all(dict_nodes[n].ready() for n in k_nodes)
        if not b_ready:
            print("FAIL 三节点未全部就绪（需启用节点 RPC 的构建）", file=sys.stderr)
            return 2

        # Leader = /health/ready 200 且 /metrics 里 sp_raft_is_leader==1 的节点。
        str_leader = ""
        tp_deadline = time.monotonic() + 20
        while time.monotonic() < tp_deadline and not str_leader:
            for str_node in k_nodes:
                try:
                    d_leader = parse_prom_value(dict_nodes[str_node].metrics(),
                                                "sp_raft_is_leader")
                    if d_leader == 1:
                        str_leader = str_node
                        break
                except Exception:
                    pass
            if not str_leader:
                time.sleep(0.5)
        if not str_leader:
            print("FAIL 未找到 Leader", file=sys.stderr)
            return 2
        dict_summary["leader"] = str_leader
        node_leader = dict_nodes[str_leader]
        with urllib.request.urlopen(urllib.request.Request(node_leader.endpoint() + '/v1/uploads/options',
                headers={'Authorization': f'Bearer {k_token}'}), timeout=10) as response:
            dict_summary['environment']['upload_options'] = json.loads(response.read())
        dict_summary['environment']['replica_nodes'] = list(k_nodes)
        negotiated_part_size = dict_summary['environment']['upload_options']['part_size']
        acknowledged = [] if args.audit_acknowledged else None
        dict_summary['environment']['acknowledged_object_audit'] = args.audit_acknowledged
        if sizes != [k_part_bytes] or args.read_probe:
            dict_summary['environment']['mixed_workload'] = {
                'payload_bytes': sizes, 'read_probe_threads': args.read_probe}
        dict_summary['environment']['server_config'] = node_leader.runtime_config
        dict_summary['environment']['source_diff_sha256'] = hashlib.sha256(subprocess.check_output(
            ['git', 'diff', '--binary', 'HEAD', '--', 'src', 'CMakeLists.txt'], cwd=Path(__file__).resolve().parents[1])).hexdigest()
        monitor_thread.start()
        print(f"三节点就绪，Leader={str_leader}，二进制={path_bin}，根={path_root}")

        str_probe_blob = ""
        if args.read_probe > 0:
            str_probe_blob = upload_probe_blob(node_leader.endpoint(), k_token) or ""
            if not str_probe_blob:
                print("FAIL 读探针对象上传失败", file=sys.stderr)
                return 2
            print(f"读探针对象={str_probe_blob[:16]}…（{args.read_probe} 线程/档位）")
        d_term_start = parse_prom_value(node_leader.metrics(), "sp_raft_term") or 0.0
        d_lag_max = 0.0
        d_lag_last = 0.0
        n_seq = 1000
        for n_concurrency in v_levels:
            dict_read_probe: dict = {}
            b_probe_stop = threading.Event()
            list_probe_base: list[float] = []
            list_probe_load: list[float] = []
            n_probe_ok = [0]
            n_probe_fail = [0]
            if str_probe_blob:
                b_base_stop = threading.Event()
                list_probe_base, n_base_ok, n_base_fail, v_base_threads = probe_readers(
                    node_leader.endpoint(), str_probe_blob, args.read_probe, b_base_stop, response_file)
                time.sleep(args.read_probe_idle_sec)
                stop_probe_readers(b_base_stop, v_base_threads)
                list_probe_load, n_probe_ok, n_probe_fail, v_load_threads = probe_readers(
                    node_leader.endpoint(), str_probe_blob, args.read_probe, b_probe_stop, response_file)
            list_samples: list[float] = []
            diagnostics = {}
            tp_start = time.monotonic()
            n_ok, n_fail, dict_status = run_level(
                node_leader.endpoint(), k_token, n_concurrency, args.duration, by_data,
                str_sha, list_samples, list_failures, n_seq, response_file, diagnostics, sizes,
                negotiated_part_size, acknowledged)
            d_elapsed = max(time.monotonic() - tp_start, 1e-6)
            if str_probe_blob:
                stop_probe_readers(b_probe_stop, v_load_threads)
                dict_read_probe = {
                    "threads": args.read_probe,
                    "baseline_p50_ms": percentile(list_probe_base, 0.50),
                    "baseline_p99_ms": percentile(list_probe_base, 0.99),
                    "baseline_ok": n_base_ok[0],
                    "baseline_fail": n_base_fail[0],
                    "under_load_p50_ms": percentile(list_probe_load, 0.50),
                    "under_load_p99_ms": percentile(list_probe_load, 0.99),
                    "under_load_ok": n_probe_ok[0],
                    "under_load_fail": n_probe_fail[0],
                }
            n_seq += 1000000
            d_lag_now = parse_prom_value(node_leader.metrics(), "sp_raft_apply_lag") or 0.0
            d_lag_max = max(d_lag_max, d_lag_now)
            d_lag_last = d_lag_now
            dict_level = {
                "concurrency": n_concurrency,
                "ok": n_ok,
                "failed": n_fail,
                "ops_per_sec": round(n_ok / d_elapsed, 2),
                "p50_ms": percentile(list_samples, 0.50),
                "p99_ms": percentile(list_samples, 0.99),
                "p999_ms": percentile(list_samples, 0.999),
                "apply_lag": d_lag_now,
                "failure_status": dict_status,
                "read_probe": dict_read_probe,
                **diagnostics,
            }
            dict_summary["levels"].append(dict_level)
            print(f"并发 {n_concurrency:3d}: ok={n_ok} fail={n_fail} "
                  f"ops/s={dict_level['ops_per_sec']:.1f} "
                  f"p50={dict_level['p50_ms']} p99={dict_level['p99_ms']} "
                  f"apply_lag={d_lag_now} 失败={dict_status}")
            if dict_read_probe:
                print(f"  读探针: 基线 p50={dict_read_probe['baseline_p50_ms']} "
                      f"p99={dict_read_probe['baseline_p99_ms']} | 写并发下 "
                      f"p50={dict_read_probe['under_load_p50_ms']} "
                      f"p99={dict_read_probe['under_load_p99_ms']} "
                      f"(ok={dict_read_probe['under_load_ok']} "
                      f"fail={dict_read_probe['under_load_fail']})")
            # 档位之间采样 apply_lag，避免只看档位末值漏掉峰值。
            for _ in range(3):
                d_lag_extra = parse_prom_value(node_leader.metrics(), "sp_raft_apply_lag") or 0.0
                d_lag_max = max(d_lag_max, d_lag_extra)
                time.sleep(0.3)

        if acknowledged is not None:
            dict_summary['integrity_audit'] = audit_acknowledged(
                {name: node.endpoint() for name, node in dict_nodes.items()},
                k_token, acknowledged, response_file)
            dict_summary['integrity_audit']['acknowledged_count_matches'] = len(acknowledged) == sum(
                level['ok'] for level in dict_summary['levels'])
        d_term_end = parse_prom_value(node_leader.metrics(), "sp_raft_term") or 0.0
        stop_monitor.set()
        monitor_thread.join(timeout=35)
        if monitor_thread.is_alive():
            raise RuntimeError('性能监控线程未退出')
        dict_summary["telemetry_errors"] = telemetry_errors
        dict_summary['clock_observation'] = summarize_clocks(clock_samples)
        dict_summary['node_observations'] = node_observations
        # 在节点仍运行时做最终屏障，不能把进程正常退出当作集群恢复证据。
        final_nodes = {}
        deadline = time.monotonic() + 20
        while time.monotonic() < deadline:
            for name, node in dict_nodes.items():
                try:
                    ready = node.ready(timeout=0.5)
                    metrics = node.metrics()
                    lag = parse_prom_value(metrics, 'sp_raft_apply_lag')
                    if lag is None:
                        raise ValueError('缺少 sp_raft_apply_lag')
                    halted = parse_prom_value(metrics, 'sp_apply_halted')
                    final_nodes[name] = {'ready': ready, 'apply_lag': lag,
                                         'apply_halted': 0 if halted is None else halted}
                except Exception as error:
                    final_nodes[name] = {'ready': False, 'error': str(error)}
            if all(state['ready'] and state.get('apply_lag') == 0
                   and state.get('apply_halted') == 0 for state in final_nodes.values()):
                break
            time.sleep(0.25)
        dict_summary['final_nodes'] = final_nodes
        if len(final_nodes) != len(k_nodes) or any(
                not state['ready'] or state.get('apply_lag') != 0
                or state.get('apply_halted') != 0 for state in final_nodes.values()):
            telemetry_errors.append({'phase': 'final_recovery', 'nodes': final_nodes})
        dict_summary["apply_lag"] = {"max": max([d_lag_max, *lag_samples]), "last": d_lag_last,
                                     "samples": len(lag_samples)}
        dict_summary["term"] = {"start": d_term_start, "end": d_term_end,
                                "delta": d_term_end - d_term_start}
        # 服务端直方图（与客户端样本互为印证；route 模板按 /v1/uploads 或 blob 路由取）。
        str_metrics = node_leader.metrics()
        dict_summary["server_write_route_p99_ms"] = {}
        set_routes = set(re.findall(
            r'sp_request_duration_seconds_count\{route="([^"]+)"', str_metrics))
        for str_route in sorted(set_routes):
            if "upload" not in str_route:
                continue
            d_p99 = parse_histogram_quantile(
                str_metrics, "sp_request_duration_seconds",
                f'route="{str_route}"', 0.99)
            if d_p99 is not None:
                dict_summary["server_write_route_p99_ms"][str_route] = round(d_p99 * 1000, 3)
        dict_summary["replicate_p99_ms"] = {}
        for str_peer in k_nodes:
            d_p99 = parse_histogram_quantile(
                str_metrics, "sp_raft_replicate_duration_seconds",
                f'peer="{str_peer}"', 0.99)
            if d_p99 is not None:
                dict_summary["replicate_p99_ms"][str_peer] = round(d_p99 * 1000, 3)
        # 持久化阶段耗时（P0-1 步骤 4 组提交评估）：apply / last_applied 落盘的可分解
        # 证据；锁持有按 site 分（append/apply/propose/rpc/snapshot）。
        dict_summary["raft_phase_ms"] = {}
        for str_metric, str_key, str_labels in (
                ("sp_raft_apply_duration_seconds", "apply", ""),
                ("sp_raft_last_applied_sync_seconds", "last_applied_sync", ""),
                ("sp_raft_propose_to_commit_seconds", "propose_to_commit", ""),
                ("sp_raft_propose_append_duration_seconds", "append_queue_and_sync", ""),
                ("sp_raft_log_persist_seconds", "log_append_sync", 'phase="append"'),
                ("sp_raft_log_persist_seconds", "commit_sync", 'phase="commit"'),
                ("sp_raft_log_persist_seconds", "term_vote_sync", 'phase="term_vote"')):
            d_p50 = parse_histogram_quantile(str_metrics, str_metric, str_labels, 0.5)
            d_p99 = parse_histogram_quantile(str_metrics, str_metric, str_labels, 0.99)
            opt_stats = parse_histogram_sum_count(str_metrics, str_metric, str_labels)
            if d_p50 is not None:
                dict_entry = {"p50": round(d_p50 * 1000, 3), "p99": round(d_p99 * 1000, 3)}
                if opt_stats is not None:
                    dict_entry["mean_ms"] = round(opt_stats[0] / opt_stats[1] * 1000, 3)
                    dict_entry["count"] = int(opt_stats[1])
                dict_summary["raft_phase_ms"][str_key] = dict_entry
        dict_summary["raft_lock_hold_p99_ms"] = {}
        set_sites = set(re.findall(
            r'sp_raft_lock_hold_seconds_count\{site="([^"]+)"\}', str_metrics))
        for str_site in sorted(set_sites):
            d_p99 = parse_histogram_quantile(
                str_metrics, "sp_raft_lock_hold_seconds", f'site="{str_site}"', 0.99)
            if d_p99 is not None:
                dict_entry = {"p99": round(d_p99 * 1000, 3)}
                opt_stats = parse_histogram_sum_count(
                    str_metrics, "sp_raft_lock_hold_seconds", f'site="{str_site}"')
                if opt_stats is not None:
                    dict_entry["mean_ms"] = round(opt_stats[0] / opt_stats[1] * 1000, 3)
                    dict_entry["count"] = int(opt_stats[1])
                dict_summary["raft_lock_hold_p99_ms"][str_site] = dict_entry

        print("apply_lag:", dict_summary["apply_lag"], "term:", dict_summary["term"])
        print("server p99:", dict_summary["server_write_route_p99_ms"])
        print("replicate p99:", dict_summary["replicate_p99_ms"])
        print("raft phase ms:", dict_summary["raft_phase_ms"])
        print("lock hold p99:", dict_summary["raft_lock_hold_p99_ms"])
        opt_state = parse_histogram_sum_count(
            str_metrics, "sp_metastate_mutex_wait_seconds", "")
        if opt_state is not None:
            dict_summary["metastate_lock_wait"] = {
                "mean_ms": round(opt_state[0] / opt_state[1] * 1000, 3),
                "count": int(opt_state[1]),
                "p99_ms": (round(parse_histogram_quantile(
                    str_metrics, "sp_metastate_mutex_wait_seconds", "", 0.99) * 1000, 3)
                    if parse_histogram_quantile(
                        str_metrics, "sp_metastate_mutex_wait_seconds", "", 0.99) is not None
                    else None),
            }
            print("metastate wait:", dict_summary["metastate_lock_wait"])
        # 锁等待（P0-1 步骤 4 评估串行化成本）：C64 下 propose 等锁若显著增长，
        # 说明 append/commit 的锁内串行化是吞吐瓶颈（组提交的适用信号）。
        dict_summary["raft_lock_wait_ms"] = {}
        for str_site in sorted(set_sites):
            d_p50 = parse_histogram_quantile(
                str_metrics, "sp_raft_lock_wait_seconds", f'site="{str_site}"', 0.5)
            d_p99 = parse_histogram_quantile(
                str_metrics, "sp_raft_lock_wait_seconds", f'site="{str_site}"', 0.99)
            opt_stats = parse_histogram_sum_count(
                str_metrics, "sp_raft_lock_wait_seconds", f'site="{str_site}"')
            if d_p99 is None:
                continue
            dict_entry = {"p50": round(d_p50 * 1000, 3) if d_p50 is not None else None,
                          "p99": round(d_p99 * 1000, 3)}
            if opt_stats is not None:
                dict_entry["mean_ms"] = round(opt_stats[0] / opt_stats[1] * 1000, 3)
            dict_summary["raft_lock_wait_ms"][str_site] = dict_entry
        print("lock wait:", dict_summary["raft_lock_wait_ms"])
        if args.out:
            Path(args.out).write_text(json.dumps(dict_summary, indent=2, ensure_ascii=False),
                                      encoding="utf-8")
            print("结果写入", args.out)
        if args.audit_acknowledged:
            audit = dict_summary['integrity_audit']
            if not audit['complete'] or not audit['acknowledged_count_matches']:
                return 1
        return 0
    finally:
        stop_monitor.set()
        if monitor_thread.ident is not None:
            monitor_thread.join(timeout=35)
        response_file.close()
        for str_node in k_nodes:
            try:
                dict_nodes[str_node].stop()
            except Exception:
                pass


if __name__ == "__main__":
    sys.exit(main())
