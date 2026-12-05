#!/usr/bin/env python3
"""性能基线门禁：包装既有压测/采样脚本，记录基线 JSON 并在 --gate 下做阈值比较。

背景：scripts/bench_write_path.py、scripts/measure_http_concurrency.py、
scripts/measure_read_share.py 只产出数字，没有"和上次比是否退化"的判据——CI 里跑完
看一眼就过去了，退化无法拦住。本脚本是它们外面的一层**门禁**，不复制压测实现：

  --record-only   运行（或从 --result 读取）压测结果，写入候选基线 JSON；
  --gate          读取同一份基线，与本次结果逐指标比较：相对容差（--tolerance，默认
                  0.25）之外判失败；--thresholds 可再加绝对上下限。

没有基线时只记录（--record-only）；--gate 缺基线是**明确失败**（exit 2 并给出生成
命令），不会退化成"没有基线就算通过"。

指标方向（K_DIRECTIONS）按语义固定：延迟/失败率/apply_lag 越小越好，吞吐/成功数/
样本数越大越好；无法判定方向的指标（如 read_ratio 是工作负载属性）只记录不门禁。
写路径失败数仅记录，失败率分项门禁；候选须经三次独立稳定采样接受才可用于比较。
基线里存在、本次结果缺失的指标判**失败**：指标消失不能当作没退化。

`--result PROBE=PATH` 让门禁消费压测作业上传的 JSON 产物，不必在本机重跑压测
（CI 里压测与门禁可以分 job）；`--dry-run` 只打印将执行的命令，exit 0。

用法：

    # 记录基线（本机跑压测）
    SP_TEST_SERVER_BIN=$PWD/build-grpc/storage-server \\
        python3 scripts/perf_gate.py --record-only --baseline perf_baseline.json \\
        --duration 60 --concurrency 1,4,16 --report /tmp/perf_record.json

    # 门禁：消费压测作业的产物，不重跑
    python3 scripts/perf_gate.py --gate --baseline perf_baseline.json \\
        --result write-path=/tmp/bench_write_path.json --report /tmp/perf_gate.json

退出码：0 通过/记录完成；1 有回归或压测失败；2 参数或前置条件错误（含 gate 缺基线）。
"""

from __future__ import annotations

import argparse
import json
import math
import os
import re
import shlex
import shutil
import sys
import tempfile
import hashlib
from dataclasses import dataclass
from datetime import datetime, timezone
from pathlib import Path

# 复用夜间编排里的子进程入口（超时杀整个进程组）与服务端二进制解析，避免两份实现漂移。
from nightly_drills import (direct_loopback_env, repo_root, resolve_server_bin,
                             run_command, scripts_dir)

k_exit_pass = 0
k_exit_fail = 1
k_exit_usage = 2
k_epsilon = 1e-9


# ---------------------------------------------------------------------------
# 指标方向与提取
# ---------------------------------------------------------------------------

# 指标名 → "lower"（越小越好）/ "higher"（越大越好）/ "info"（只记录，不门禁）。
K_DIRECTIONS: dict[str, str] = {
    # 写路径（bench_write_path.py）
    "max_p99_ms": "lower",
    "max_p50_ms": "lower",
    "min_ops_per_sec": "higher",
    "failed_total": "info",
    "failure_rate": "lower",
    "hard_failure_rate": "lower",
    "attempts_total": "info",
    "read_failure_rate": "lower",
    "read_attempts_total": "info",
    "apply_lag_max": "lower",
    # HTTP 并发（measure_http_concurrency.py）
    "baseline_p99_seconds": "lower",
    "baseline_ops_per_sec": "higher",
    "baseline_success_total": "higher",
    "baseline_failures_total": "lower",
    "saturated_p99_seconds": "lower",
    "saturated_ops_per_sec": "higher",
    # 读占比（measure_read_share.py）
    "requests": "higher",
    "reads": "info",
    "read_ratio": "info",
}

k_level_pattern = re.compile(r"^level_c(\d+)_(p99_ms|p50_ms|ops_per_sec|failed|failure_rate|hard_failure_rate)$")
k_lower_level_metrics = frozenset({"p99_ms", "p50_ms", "failure_rate", "hard_failure_rate"})


def direction_for(str_metric: str) -> str:
    if str_metric in K_DIRECTIONS:
        return K_DIRECTIONS[str_metric]
    match = k_level_pattern.match(str_metric)
    if match:
        if match.group(2) == 'failed':
            return 'info'
        return "lower" if match.group(2) in k_lower_level_metrics else "higher"
    return "info"


def is_known_metric(str_metric: str) -> bool:
    return str_metric in K_DIRECTIONS or k_level_pattern.match(str_metric) is not None


def _number(js_data: dict, str_key: str, str_ctx: str) -> float:
    value = js_data.get(str_key)
    if isinstance(value, bool) or not isinstance(value, (int, float)):
        raise ValueError(f"{str_ctx} 缺少数值字段 {str_key}（结果格式不匹配或压测未跑完）")
    d_value = float(value)
    if not math.isfinite(d_value) or d_value < 0:
        raise ValueError(f"{str_ctx} 的 {str_key} 非法：{d_value!r}")
    return d_value


def metrics_write_path(js_data: dict) -> tuple[dict[str, float], dict]:
    """从 bench_write_path 的 JSON 提取可门禁指标（同时保留逐档位指标）。"""
    v_levels = js_data.get("levels")
    if not isinstance(v_levels, list) or not v_levels:
        raise ValueError("写路径结果缺少非空 levels（压测未跑完或脚本输出格式不匹配）")
    map_out: dict[str, float] = {}
    d_max_p99 = 0.0
    d_max_p50 = 0.0
    d_min_ops: float | None = None
    d_failed = 0.0
    total_attempts = 0.0
    total_hard = 0.0
    v_concurrency: list[int] = []
    for js_level in v_levels:
        if not isinstance(js_level, dict):
            raise ValueError("写路径结果 levels[] 不是对象")
        concurrency = _number(js_level, "concurrency", "levels[]")
        n_concurrency = int(concurrency)
        if n_concurrency < 1 or concurrency != n_concurrency or n_concurrency in v_concurrency:
            raise ValueError('写路径并发档位必须为不重复的正整数')
        v_concurrency.append(n_concurrency)
        str_ctx = f"levels[c{n_concurrency}]"
        d_p99 = _number(js_level, "p99_ms", str_ctx)
        d_p50 = _number(js_level, "p50_ms", str_ctx)
        d_ops = _number(js_level, "ops_per_sec", str_ctx)
        d_fail = _number(js_level, "failed", str_ctx)
        ok = _number(js_level, "ok", str_ctx)
        if ok != int(ok) or d_fail != int(d_fail):
            raise ValueError(f'{str_ctx} ok/failed 必须为整数')
        attempts = ok + d_fail
        if attempts <= 0:
            raise ValueError(f'{str_ctx} 没有请求，不能建立基线')
        classes = js_level.get('failure_classes', {})
        if not isinstance(classes, dict) or any(isinstance(n, bool) or not isinstance(n, int) or n < 0 for n in classes.values()):
            raise ValueError(f'{str_ctx} failure_classes 非法')
        if sum(classes.values()) > d_fail:
            raise ValueError(f'{str_ctx} 失败分类数超过 failed')
        # Retry-After 仅证明可重试；未证明队列有界与客户端退避前，不豁免任何失败。
        qualification = js_data.get('backpressure_qualification', {})
        qualified = (isinstance(qualification, dict)
                     and qualification.get('queue_bounded') is True
                     and qualification.get('client_backoff_verified') is True
                     and isinstance(qualification.get('reviewed_by'), str)
                     and bool(qualification['reviewed_by'].strip())
                     and isinstance(qualification.get('evidence'), list)
                     and bool(qualification['evidence'])
                     and all(isinstance(value, str) and value.strip() for value in qualification['evidence']))
        hard = d_fail - (classes.get('backpressure_candidate', 0) if qualified else 0)
        map_out[f'level_c{n_concurrency}_failure_rate'] = d_fail / attempts
        map_out[f'level_c{n_concurrency}_hard_failure_rate'] = hard / attempts
        total_attempts += attempts
        total_hard += hard
        map_out[f"level_c{n_concurrency}_p99_ms"] = d_p99
        map_out[f"level_c{n_concurrency}_p50_ms"] = d_p50
        map_out[f"level_c{n_concurrency}_ops_per_sec"] = d_ops
        map_out[f"level_c{n_concurrency}_failed"] = d_fail
        d_max_p99 = max(d_max_p99, d_p99)
        d_max_p50 = max(d_max_p50, d_p50)
        d_min_ops = d_ops if d_min_ops is None else min(d_min_ops, d_ops)
        d_failed += d_fail
    map_out["max_p99_ms"] = d_max_p99
    map_out["max_p50_ms"] = d_max_p50
    map_out["min_ops_per_sec"] = 0.0 if d_min_ops is None else d_min_ops
    map_out["failed_total"] = d_failed
    map_out['attempts_total'] = total_attempts
    map_out['failure_rate'] = d_failed / total_attempts
    map_out['hard_failure_rate'] = total_hard / total_attempts
    js_lag = js_data.get("apply_lag")
    if isinstance(js_lag, dict) and isinstance(js_lag.get("max"), (int, float)):
        map_out["apply_lag_max"] = float(js_lag["max"])
    environment_data = js_data.get('environment', {})
    if not isinstance(environment_data, dict):
        raise ValueError('写路径 environment 必须为对象')
    mixed = environment_data.get('mixed_workload', {})
    if not isinstance(mixed, dict):
        raise ValueError('mixed_workload 必须为对象')
    require_reads = bool(mixed.get('read_probe_threads'))
    read_attempts = 0.0
    read_failures = 0.0
    for level in v_levels:
        probe = level.get('read_probe')
        if not probe:
            if require_reads:
                raise ValueError('混合负载缺少要求的 read_probe')
            continue
        if not isinstance(probe, dict):
            raise ValueError('read_probe 必须为对象')
        for phase in ('baseline', 'under_load'):
            ok = _number(probe, f'{phase}_ok', 'read_probe')
            failed = _number(probe, f'{phase}_fail', 'read_probe')
            if ok != int(ok) or failed != int(failed) or ok + failed <= 0:
                raise ValueError('read_probe 请求计数必须为整数且至少有一次请求')
            read_attempts += ok + failed
            read_failures += failed
    if read_attempts:
        map_out['read_attempts_total'] = read_attempts
        map_out['read_failure_rate'] = read_failures / read_attempts
    workload = {key: environment_data.get(key) for key in
                ('upload_options', 'replica_nodes', 'server_config')}
    if 'mixed_workload' in environment_data:
        workload['mixed_workload'] = environment_data['mixed_workload']
    return map_out, {"duration_sec": js_data.get("duration_sec"),
                     "concurrency": v_concurrency,
                     "workload": workload,
                     "failure_policy": 'only reviewed Retry-After backpressure may be exempt',
                     "failure_classes": {str(level['concurrency']): level.get('failure_classes', {}) for level in v_levels}}


def metrics_http_concurrency(js_data: dict) -> tuple[dict[str, float], dict]:
    js_baseline = js_data.get("baseline")
    if not isinstance(js_baseline, dict):
        raise ValueError("HTTP 并发结果缺少 baseline 对象")
    map_out = {
        "baseline_p99_seconds": _number(js_baseline, "p99_seconds", "baseline"),
        "baseline_ops_per_sec": _number(js_baseline, "ops_per_second", "baseline"),
        "baseline_success_total": _number(js_baseline, "success", "baseline"),
    }
    js_failures = js_baseline.get("failures")
    if isinstance(js_failures, dict):
        map_out["baseline_failures_total"] = float(sum(
            float(n_count) for n_count in js_failures.values()
            if isinstance(n_count, (int, float)) and not isinstance(n_count, bool)))
    js_saturated = js_data.get("saturated")
    if isinstance(js_saturated, dict) and isinstance(js_saturated.get("p99_seconds"), (int, float)):
        map_out["saturated_p99_seconds"] = float(js_saturated["p99_seconds"])
        if isinstance(js_saturated.get("ops_per_second"), (int, float)):
            map_out["saturated_ops_per_sec"] = float(js_saturated["ops_per_second"])
    return map_out, {"concurrency": js_baseline.get("concurrency"),
                     "duration_sec": js_baseline.get("wall_seconds")}


def metrics_read_share(js_data: dict) -> tuple[dict[str, float], dict]:
    map_out = {
        "requests": _number(js_data, "requests", "read-share"),
        "reads": _number(js_data, "reads", "read-share"),
        "read_ratio": _number(js_data, "read_ratio", "read-share"),
    }
    return map_out, {}


@dataclass(frozen=True)
class ProbeSpec:
    str_name: str
    str_script: str
    str_title: str
    v_requires: tuple[str, ...]
    n_timeout: float
    fn_metrics: object

    def extract(self, js_data: dict) -> tuple[dict[str, float], dict]:
        return self.fn_metrics(js_data)  # type: ignore[operator]


K_PROBES: dict[str, ProbeSpec] = {
    "write-path": ProbeSpec("write-path", "bench_write_path.py", "写路径压测",
                            ("server-bin",), 3600.0, metrics_write_path),
    "http-concurrency": ProbeSpec("http-concurrency", "measure_http_concurrency.py",
                                  "HTTP 并发/慢连接采样", ("endpoint",), 900.0,
                                  metrics_http_concurrency),
    "read-share": ProbeSpec("read-share", "measure_read_share.py", "读写占比采样",
                            ("metrics-pair",), 120.0, metrics_read_share),
}

K_NEED_TEXT = {
    "server-bin": "storage-server 二进制（SP_TEST_SERVER_BIN 或 build-grpc/build）",
    "endpoint": "--endpoint（measure_http_concurrency 的采样端点）",
    "metrics-pair": "--metrics-before 与 --metrics-after（同一进程窗口的两份 Prometheus 文本）",
}


# ---------------------------------------------------------------------------
# 前置条件与命令构造
# ---------------------------------------------------------------------------

def parse_result_args(v_items: list[str], parser: argparse.ArgumentParser) -> dict[str, str]:
    map_result: dict[str, str] = {}
    for str_item in v_items:
        if "=" not in str_item:
            parser.error(f"--result 需要 PROBE=PATH：{str_item}")
        str_name, str_path = str_item.split("=", 1)
        str_name = str_name.strip()
        if str_name not in K_PROBES:
            parser.error(f"--result 未知 probe：{str_name}（可用：{','.join(K_PROBES)}）")
        if not str_path.strip():
            parser.error(f"--result 路径为空：{str_item}")
        map_result[str_name] = str_path.strip()
    return map_result


def probe_unavailable_reason(str_name: str, args: argparse.Namespace) -> str:
    """返回该 probe 无法运行的原因；可运行返回空串。--result 已给结果时无需其它前置。"""
    if args.result.get(str_name):
        path_result = Path(args.result[str_name])
        if not path_result.is_file():
            return f"--result 指定的结果文件不存在：{path_result}"
        return ""
    spec = K_PROBES[str_name]
    for str_need in spec.v_requires:
        if str_need == "server-bin":
            path_bin, str_reason = resolve_server_bin()
            if path_bin is None:
                return str_reason
        elif str_need == "endpoint" and not args.endpoint:
            return f"需要 {K_NEED_TEXT['endpoint']}"
        elif str_need == "metrics-pair" and not (args.metrics_before and args.metrics_after):
            return f"需要 {K_NEED_TEXT['metrics-pair']}"
    return ""


def build_probe_argv(str_name: str, args: argparse.Namespace, path_out: Path) -> list[str]:
    v_argv = [sys.executable, str(scripts_dir() / K_PROBES[str_name].str_script)]
    if str_name == "write-path":
        v_argv += ["--duration", str(args.duration),
                   "--concurrency", args.concurrency,
                   "--out", str(path_out)]
    elif str_name == "http-concurrency":
        v_argv += ["--endpoint", args.endpoint,
                   "--path", args.path,
                   "--duration", str(args.duration),
                   "--concurrency", str(args.http_concurrency),
                   "--out", str(path_out)]
    elif str_name == "read-share":
        v_argv += [args.metrics_before, args.metrics_after, "--out", str(path_out)]
    else:  # pragma: no cover - 选步阶段已挡住未知名字
        raise ValueError(str_name)
    return v_argv


def read_json(path_file: Path, str_what: str) -> dict:
    if not path_file.is_file():
        raise ValueError(f"{str_what} 不存在：{path_file}")
    try:
        js_data = json.loads(path_file.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError) as error:
        raise ValueError(f"{str_what} 不可读：{path_file}（{error}）") from error
    if not isinstance(js_data, dict):
        raise ValueError(f"{str_what} 不是 JSON 对象：{path_file}")
    return js_data


def load_probe(str_name: str, args: argparse.Namespace, path_work: Path) -> dict:
    """取得 probe 的原始结果：--result 文件，或运行压测脚本产出文件。"""
    spec = K_PROBES[str_name]
    if args.result.get(str_name):
        path_result = Path(args.result[str_name])
        return {"probe": str_name, "source": "--result", "result_path": str(path_result),
                "argv": [], "elapsed_seconds": 0.0,
                "raw": read_json(path_result, f"{str_name} 结果")}
    path_result = path_work / f"{str_name}.json"
    v_argv = build_probe_argv(str_name, args, path_result)
    # 所有本地 probe 都访问回环服务；不要让宿主代理把连接失败改写成 502，
    # 否则失败分布和延迟会随开发机代理配置漂移。
    result = run_command(v_argv, spec.n_timeout, repo_root(), direct_loopback_env())
    if result.b_timed_out:
        raise ValueError(f"{str_name} 压测超时（{spec.n_timeout:.0f}s）")
    if result.n_code != 0:
        raise ValueError(f"{str_name} 压测非零退出 {result.n_code}："
                         f"{(result.str_stderr or result.str_stdout)[-600:]}")
    return {"probe": str_name, "source": "executed", "result_path": str(path_result),
            "argv": v_argv, "elapsed_seconds": round(result.d_elapsed, 3),
            "raw": read_json(path_result, f"{str_name} 结果")}


# ---------------------------------------------------------------------------
# 基线读写
# ---------------------------------------------------------------------------

K_BASELINE_SCHEMA = 1


def load_baseline(path_baseline: Path) -> dict:
    js_data = read_json(path_baseline, "基线")
    if js_data.get("tool") != "perf_gate":
        raise ValueError(f"不是 perf_gate 基线（tool={js_data.get('tool')!r}）：{path_baseline}")
    if not isinstance(js_data.get("probes"), dict):
        raise ValueError(f"基线缺少 probes 对象：{path_baseline}")
    for name, probe in js_data['probes'].items():
        if not isinstance(probe, dict) or not isinstance(probe.get('metrics'), dict):
            raise ValueError(f'基线 probe {name} 缺少 metrics 对象')
        acceptance = probe.get('acceptance', {})
        if (not isinstance(acceptance, dict) or not isinstance(acceptance.get('runs', []), list)
                or not isinstance(acceptance.get('run_ids', []), list)):
            raise ValueError(f'基线 probe {name} acceptance 格式非法')
    return js_data


def environment() -> dict:
    return {"hostname": os.uname().nodename if hasattr(os, "uname") else "",
            "python": sys.version.split()[0], "cwd": str(repo_root())}


def record_probe(js_baseline: dict, js_loaded: dict, map_metrics: dict,
                 map_params: dict) -> None:
    js_baseline["probes"][js_loaded["probe"]] = {
        "recorded_at": datetime.now(timezone.utc).isoformat(timespec="seconds"),
        "source": js_loaded["source"],
        "result_path": js_loaded["result_path"],
        "argv": js_loaded["argv"],
        "params": map_params,
        "metrics": map_metrics,
        "result_sha256": result_digest(js_loaded['raw']),
        "result_run_id": js_loaded['raw'].get('run_id'),
        "acceptance": {"status": "candidate", "runs": [],
                       "reason": "需三次独立稳定运行与人工接受；record-only 不是已接受基线"},
    }


def result_digest(raw: dict) -> str:
    return hashlib.sha256(json.dumps(raw, sort_keys=True, separators=(',', ':'), allow_nan=False).encode()).hexdigest()


# ---------------------------------------------------------------------------
# 比较
# ---------------------------------------------------------------------------

def load_thresholds(path_thresholds: str) -> dict:
    if not path_thresholds:
        return {}
    js_data = read_json(Path(path_thresholds), "阈值文件")
    if not isinstance(js_data, dict):
        raise ValueError("阈值文件必须是 JSON 对象")
    for str_probe, js_rules in js_data.items():
        if str_probe not in K_PROBES:
            raise ValueError(f"阈值文件里的 probe 未知：{str_probe}")
        if not isinstance(js_rules, dict):
            raise ValueError(f"阈值文件 {str_probe} 必须是对象")
        for str_metric, js_rule in js_rules.items():
            if not is_known_metric(str_metric):
                raise ValueError(f"阈值文件指标未知（拼写错误不会静默生效）：{str_metric}")
            if not isinstance(js_rule, dict) or not ({"max", "min"} & set(js_rule)):
                raise ValueError(f"阈值 {str_probe}.{str_metric} 需要 max 或 min")
            for str_bound in ("max", "min"):
                if str_bound in js_rule and not isinstance(js_rule[str_bound], (int, float)):
                    raise ValueError(f"阈值 {str_probe}.{str_metric}.{str_bound} 非数值")
    return js_data


def compare_against_baseline(str_probe: str, map_baseline: dict, map_current: dict,
                             d_tolerance: float) -> list[dict]:
    v_entries: list[dict] = []
    for str_metric in sorted(map_baseline):
        d_base = float(map_baseline[str_metric])
        str_direction = direction_for(str_metric)
        js_entry = {"probe": str_probe, "metric": str_metric, "baseline": d_base,
                    "current": None, "direction": str_direction, "gated": True,
                    "tolerance": d_tolerance, "limit": None, "ok": True, "reason": ""}
        if str_direction == "info":
            js_entry["gated"] = False
            js_entry["reason"] = "方向不明（工作负载属性），只记录不门禁"
        if str_metric not in map_current:
            js_entry["ok"] = False
            js_entry["reason"] = "当前结果缺少该指标：指标消失不能当作没退化"
            v_entries.append(js_entry)
            continue
        d_current = float(map_current[str_metric])
        js_entry["current"] = d_current
        if str_direction == "lower":
            d_limit = d_base * (1.0 + d_tolerance)
            js_entry["limit"] = round(d_limit, 6)
            js_entry["ok"] = d_current <= d_limit + k_epsilon
        elif str_direction == "higher":
            d_limit = d_base * (1.0 - d_tolerance)
            js_entry["limit"] = round(d_limit, 6)
            js_entry["ok"] = d_current >= d_limit - k_epsilon
        if not js_entry["ok"]:
            js_entry["reason"] = (f"超出容差：当前 {d_current} / 基线 {d_base} "
                                  f"/ 限值 {js_entry['limit']}")
        v_entries.append(js_entry)
    return v_entries


def compare_thresholds(str_probe: str, map_current: dict, js_rules: dict) -> list[dict]:
    v_entries: list[dict] = []
    for str_metric in sorted(js_rules):
        js_rule = js_rules[str_metric]
        js_entry = {"probe": str_probe, "metric": f"threshold:{str_metric}",
                    "baseline": None, "current": None, "direction": "absolute",
                    "gated": True, "tolerance": 0.0, "limit": None, "ok": True, "reason": ""}
        if str_metric not in map_current:
            js_entry["ok"] = False
            js_entry["reason"] = "当前结果缺少该指标，无法校验绝对阈值"
            v_entries.append(js_entry)
            continue
        d_current = float(map_current[str_metric])
        js_entry["current"] = d_current
        for str_bound, str_op in (("max", "<="), ("min", ">=")):
            if str_bound not in js_rule:
                continue
            d_bound = float(js_rule[str_bound])
            js_entry["limit"] = d_bound
            js_entry["ok"] = (d_current <= d_bound + k_epsilon if str_bound == "max"
                              else d_current >= d_bound - k_epsilon)
            if not js_entry["ok"]:
                js_entry["reason"] = (f"绝对阈值不满足：当前 {d_current} 需 {str_op} {d_bound}")
        v_entries.append(js_entry)
    return v_entries


def print_entries(str_probe: str, v_entries: list[dict]) -> None:
    for js_entry in v_entries:
        str_tag = "PASS" if js_entry["ok"] else "FAIL"
        str_gate = "" if js_entry["gated"] else "（不门禁）"
        str_current = js_entry["current"] if js_entry["current"] is not None else "缺失"
        str_limit = js_entry["limit"] if js_entry["limit"] is not None else "-"
        print(f"  {str_tag} [{str_probe}] {js_entry['metric']}: "
              f"baseline={js_entry['baseline']} current={str_current} "
              f"limit={str_limit} {js_entry['direction']}{str_gate}"
              + (f"  {js_entry['reason']}" if js_entry["reason"] and not js_entry["ok"] else ""),
              flush=True)


# ---------------------------------------------------------------------------
# 模式
# ---------------------------------------------------------------------------

def select_probes(args: argparse.Namespace, parser: argparse.ArgumentParser) -> tuple[list[str], dict]:
    v_explicit: list[str] = []
    for str_item in args.probe:
        for str_name in str_item.split(","):
            str_name = str_name.strip()
            if not str_name:
                continue
            if str_name not in K_PROBES:
                parser.error(f"--probe 未知：{str_name}（可用：{','.join(K_PROBES)}）")
            if str_name not in v_explicit:
                v_explicit.append(str_name)
    map_not_selected: dict[str, str] = {}
    if v_explicit:
        return v_explicit, map_not_selected
    # 未显式选择：只跑"由本次参数隐含"的 probe，避免为了记录一个 --result/--metrics 的
    # 结果而顺带启动一个没人要求的 300s 写路径压测（那会真的起三节点）。
    v_implied: list[str] = []
    for str_name in K_PROBES:
        if args.result.get(str_name):
            v_implied.append(str_name)
    if args.endpoint and "http-concurrency" not in v_implied:
        v_implied.append("http-concurrency")
    if args.metrics_before and args.metrics_after and "read-share" not in v_implied:
        v_implied.append("read-share")
    if not v_implied:
        # 完全没给参数时才默认写路径压测（唯一的"跑一次压测"入口）。
        v_implied = ["write-path"]
    v_selected: list[str] = []
    for str_name in K_PROBES:
        if str_name not in v_implied:
            map_not_selected[str_name] = ("未由本次参数隐含（用 --probe 显式选择）")
            continue
        str_reason = probe_unavailable_reason(str_name, args)
        if str_reason:
            map_not_selected[str_name] = str_reason
        else:
            v_selected.append(str_name)
    return v_selected, map_not_selected


def _new_report(args: argparse.Namespace, str_mode: str) -> dict:
    return {"tool": "perf_gate", "schema": K_BASELINE_SCHEMA, "mode": str_mode,
            "started_at": datetime.now(timezone.utc).isoformat(timespec="seconds"),
            "finished_at": "", "dry_run": bool(args.dry_run),
            "baseline": args.baseline, "tolerance": float(args.tolerance),
            "environment": environment(), "probes": [], "not_selected": {},
            "recorded": {}, "unavailable": {}, "violations": [], "outcome": "not_run"}


def write_report(js_report: dict, args: argparse.Namespace) -> None:
    js_report["finished_at"] = datetime.now(timezone.utc).isoformat(timespec="seconds")
    if args.report:
        path_report = Path(args.report)
        if path_report.parent and not path_report.parent.exists():
            path_report.parent.mkdir(parents=True, exist_ok=True)
        path_report.write_text(json.dumps(js_report, ensure_ascii=False, indent=2) + "\n",
                               encoding="utf-8")
        print(f"报告写入 {path_report}")
    else:
        print(json.dumps(js_report, ensure_ascii=False, indent=2))


def run_record(args: argparse.Namespace, v_probes: list[str], map_not_selected: dict,
               path_work: Path, parser: argparse.ArgumentParser) -> int:
    js_report = _new_report(args, "record")
    js_report["not_selected"] = map_not_selected
    path_baseline = Path(args.baseline)
    if path_baseline.exists() and not args.replace_baseline:
        try:
            js_baseline = load_baseline(path_baseline)
        except ValueError as error:
            print(f"警告：既有基线不可用，改为新建（{error}）", file=sys.stderr)
            js_baseline = {"tool": "perf_gate", "schema": K_BASELINE_SCHEMA,
                           "created_at": datetime.now(timezone.utc).isoformat(timespec="seconds"),
                           "environment": environment(), "probes": {}}
    else:
        js_baseline = {"tool": "perf_gate", "schema": K_BASELINE_SCHEMA,
                       "created_at": datetime.now(timezone.utc).isoformat(timespec="seconds"),
                       "environment": environment(), "probes": {}}
    js_baseline["environment"] = environment()
    js_baseline["updated_at"] = datetime.now(timezone.utc).isoformat(timespec="seconds")

    n_recorded = 0
    b_failed = False
    for str_name in v_probes:
        str_reason = probe_unavailable_reason(str_name, args)
        if str_reason:
            js_report["unavailable"][str_name] = str_reason
            print(f"UNAVAILABLE [{str_name}] {str_reason}", file=sys.stderr, flush=True)
            continue
        try:
            js_loaded = load_probe(str_name, args, path_work)
            map_metrics, map_params = K_PROBES[str_name].extract(js_loaded["raw"])
        except ValueError as error:
            b_failed = True
            js_report["probes"].append({"probe": str_name, "status": "failed",
                                        "failure": str(error)})
            print(f"FAIL [{str_name}] {error}", file=sys.stderr, flush=True)
            continue
        record_probe(js_baseline, js_loaded, map_metrics, map_params)
        js_report["recorded"][str_name] = js_baseline["probes"][str_name]
        js_report["probes"].append({"probe": str_name, "status": "recorded",
                                    "source": js_loaded["source"],
                                    "result_path": js_loaded["result_path"],
                                    "metrics": map_metrics})
        n_recorded += 1
        print(f"RECORDED [{str_name}] {len(map_metrics)} 个指标 "
              f"（来源 {js_loaded['source']}）", flush=True)
    if n_recorded:
        path_baseline.parent.mkdir(parents=True, exist_ok=True)
        path_baseline.write_text(json.dumps(js_baseline, ensure_ascii=False, indent=2) + "\n",
                                 encoding="utf-8")
        print(f"基线写入 {path_baseline}（{n_recorded} 个 probe）")
    if b_failed:
        js_report["outcome"] = "failed"
        write_report(js_report, args)
        return k_exit_fail
    if n_recorded == 0:
        js_report["outcome"] = "unavailable"
        js_report["skip_reason"] = ("没有任何 probe 可运行；--record-only 不会用空指标冒充"
                                   "记录成功")
        print(f"错误：{js_report['skip_reason']}", file=sys.stderr)
        write_report(js_report, args)
        return k_exit_usage
    if js_report["unavailable"]:
        # 显式选中的 probe 缺前置 → 记录不完整，按前置错误退出（不当作通过）。
        js_report["outcome"] = "unavailable"
        print("错误：显式选择的 probe 缺少前置条件，基线不完整："
              + json.dumps(js_report["unavailable"], ensure_ascii=False), file=sys.stderr)
        write_report(js_report, args)
        return k_exit_usage
    js_report["outcome"] = "recorded"
    write_report(js_report, args)
    return k_exit_pass


def run_gate(args: argparse.Namespace, v_probes: list[str], map_not_selected: dict,
             path_work: Path) -> int:
    js_report = _new_report(args, "gate")
    js_report["not_selected"] = map_not_selected
    path_baseline = Path(args.baseline)
    if not path_baseline.is_file():
        print(f"错误：--gate 需要基线文件：{path_baseline}\n"
              f"      先记录基线：python3 scripts/perf_gate.py --record-only "
              f"--baseline {path_baseline} ...（没有基线不能当通过）", file=sys.stderr)
        js_report["outcome"] = "no_baseline"
        js_report["skip_reason"] = f"缺基线文件：{path_baseline}"
        write_report(js_report, args)
        return k_exit_usage
    try:
        js_baseline = load_baseline(path_baseline)
        js_thresholds = load_thresholds(args.thresholds)
    except ValueError as error:
        print(f"错误：{error}", file=sys.stderr)
        js_report["outcome"] = "bad_config"
        js_report["skip_reason"] = str(error)
        write_report(js_report, args)
        return k_exit_usage
    map_baseline_probes: dict = js_baseline["probes"]
    if not map_baseline_probes:
        print(f"错误：基线里没有任何 probe：{path_baseline}", file=sys.stderr)
        js_report["outcome"] = "no_baseline"
        js_report["skip_reason"] = "基线 probes 为空"
        write_report(js_report, args)
        return k_exit_usage
    v_extra = [str_name for str_name in v_probes if str_name not in map_baseline_probes]
    for str_name in v_extra:
        print(f"警告：基线里没有 [{str_name}]，本次不门禁该项（需要先记录基线）",
              file=sys.stderr)
        js_report["not_selected"][str_name] = "基线中没有该 probe，跳过门禁"

    for str_name, js_base_probe in sorted(map_baseline_probes.items()):
        if str_name not in K_PROBES:
            print(f"警告：基线里有未知 probe [{str_name}]，跳过", file=sys.stderr)
            continue
        str_reason = probe_unavailable_reason(str_name, args)
        if str_reason:
            print(f"错误：门禁需要的 [{str_name}] 不可用：{str_reason}", file=sys.stderr)
            js_report["unavailable"][str_name] = str_reason
            js_report["outcome"] = "unavailable"
            write_report(js_report, args)
            return k_exit_usage
        try:
            js_loaded = load_probe(str_name, args, path_work)
            map_metrics, map_params = K_PROBES[str_name].extract(js_loaded["raw"])
        except ValueError as error:
            print(f"FAIL [{str_name}] {error}", file=sys.stderr, flush=True)
            js_report["probes"].append({"probe": str_name, "status": "failed",
                                        "failure": str(error)})
            js_report["violations"].append({"probe": str_name, "failure": str(error)})
            continue
        map_base_metrics = js_base_probe.get("metrics") or {}
        policy_start = len(js_report['violations'])
        if str_name == 'write-path' and any(name not in map_base_metrics for name in ('failure_rate', 'hard_failure_rate')):
            js_report['violations'].append({'probe': str_name, 'metric': 'baseline_failure_rates',
                                           'reason': '旧基线缺少失败率语义，需要重新采样接受'})
        acceptance = js_base_probe.get('acceptance', {})
        runs = acceptance.get('runs', [])
        if str_name == 'write-path' and (acceptance.get('status') != 'accepted' or not isinstance(runs, list) or len(runs) < 3
                or not all(isinstance(value, str) and re.fullmatch('[0-9a-f]{64}', value) for value in runs)
                or len(set(str(value) for value in runs)) != len(runs)):
            js_report['violations'].append({'probe': str_name, 'metric': 'baseline_acceptance',
                                           'reason': '基线尚未由至少三次独立稳定运行接受'})
        digest = result_digest(js_loaded['raw'])
        run_id = js_loaded['raw'].get('run_id')
        run_ids = acceptance.get('run_ids', [])
        if run_id and (not isinstance(run_ids, list) or len(run_ids) < 3
                       or not all(isinstance(value, str) and re.fullmatch('[0-9a-f]{32}', value) for value in run_ids)
                       or len(set(run_ids)) != len(run_ids)):
            js_report['violations'].append({'probe': str_name, 'metric': 'baseline_run_identity',
                                           'reason': '基线缺少三次独立运行的 run_ids'})
        if digest == js_base_probe.get('result_sha256') or digest in runs or (run_id
                and (run_id == js_base_probe.get('result_run_id') or run_id in run_ids)):
            js_report['violations'].append({'probe': str_name, 'metric': 'independent_result',
                                           'reason': '当前结果与基线采样相同，不能自比较'})
        if map_metrics.get('hard_failure_rate', 0) > 0:
            js_report['violations'].append({'probe': str_name, 'metric': 'hard_failure_rate',
                                           'current': map_metrics['hard_failure_rate'],
                                           'reason': '存在未获资格豁免的失败；database_unavailable 始终为硬失败'})
        if map_base_metrics.get('hard_failure_rate', 0) > 0:
            js_report['violations'].append({'probe': str_name, 'metric': 'baseline_hard_failure_rate',
                                           'reason': '基线包含硬失败，不能接受为性能基线'})
        if map_metrics.get('read_failure_rate', 0) > 0 or map_base_metrics.get('read_failure_rate', 0) > 0:
            js_report['violations'].append({'probe': str_name, 'metric': 'read_failure_rate',
                                           'reason': '当前结果或基线存在读探针失败，不能以写入成功掩盖读完整性错误'})
        if js_loaded['raw'].get('telemetry_errors'):
            js_report['violations'].append({'probe': str_name, 'metric': 'telemetry_complete',
                                           'reason': '负载窗口指标采集失败，不能视为完整性能证据'})
        base_params = js_base_probe.get('params') or {}
        for name in ('duration_sec', 'concurrency', 'workload'):
            if base_params.get(name) != map_params.get(name):
                js_report['violations'].append({'probe': str_name, 'metric': f'workload:{name}',
                                               'reason': '当前工作负载与基线不一致'})
        policy_entries = [{'probe': str_name, 'baseline': None, 'current': None,
                           'direction': 'policy', 'gated': True, 'tolerance': 0,
                           'limit': None, 'ok': False, **entry}
                          for entry in js_report['violations'][policy_start:]]
        del js_report['violations'][policy_start:]
        v_entries = policy_entries + compare_against_baseline(str_name, map_base_metrics, map_metrics,
                                                             args.tolerance)
        v_entries += compare_thresholds(str_name, map_metrics,
                                        js_thresholds.get(str_name, {}))
        v_bad = [js_entry for js_entry in v_entries if not js_entry["ok"]]
        js_report["probes"].append({"probe": str_name, "status": "ok" if not v_bad else "violated",
                                    "source": js_loaded["source"],
                                    "result_path": js_loaded["result_path"],
                                    "params": map_params,
                                    "baseline_params": js_base_probe.get("params"),
                                    "entries": v_entries})
        js_report["violations"] += v_bad
        print(f"{'PASS' if not v_bad else 'FAIL'} [{str_name}] "
              f"{len(v_entries)} 项检查，违规 {len(v_bad)}", flush=True)
        print_entries(str_name, v_entries)
    js_report["outcome"] = "passed" if not js_report["violations"] else "failed"
    print(f"门禁结果：{js_report['outcome']}（违规 {len(js_report['violations'])}）")
    write_report(js_report, args)
    return k_exit_pass if js_report["outcome"] == "passed" else k_exit_fail


# ---------------------------------------------------------------------------
# 入口
# ---------------------------------------------------------------------------

def parse_args(v_argv: list[str] | None = None) -> tuple[argparse.Namespace, argparse.ArgumentParser]:
    parser = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    map_mode = parser.add_mutually_exclusive_group(required=True)
    map_mode.add_argument("--record-only", action="store_true",
                          help="只记录基线，不做门禁")
    map_mode.add_argument("--gate", action="store_true",
                          help="与基线比较；缺基线是明确失败（exit 2）")
    parser.add_argument("--baseline", required=True, help="基线 JSON 路径（记录写入/门禁读取）")
    parser.add_argument("--probe", action="append", default=[], metavar="NAME[,NAME]",
                        help=f"显式选择 probe（可重复；可用：{','.join(K_PROBES)}）")
    parser.add_argument("--result", action="append", default=[], metavar="PROBE=PATH",
                        help="直接读取已有结果 JSON（不重跑压测），可重复")
    parser.add_argument("--report", default="", help="本次记录/门禁报告 JSON 路径")
    parser.add_argument("--thresholds", default="",
                        help='绝对阈值 JSON，如 {"write-path": {"max_p99_ms": {"max": 500}}}')
    parser.add_argument("--tolerance", type=float, default=0.25,
                        help="相对容差（默认 0.25 = 允许退化 25%%）")
    parser.add_argument("--duration", type=float, default=60.0, help="每个 probe 采样时长（秒）")
    parser.add_argument("--concurrency", default="1,4,16,64",
                        help="写路径并发档位（逗号分隔，透传 --concurrency）")
    parser.add_argument("--http-concurrency", type=int, default=200,
                        help="HTTP 并发 probe 的并发数")
    parser.add_argument("--endpoint", default="", help="HTTP 并发 probe 的端点")
    parser.add_argument("--path", default="/health/live", help="HTTP 并发 probe 的路径")
    parser.add_argument("--metrics-before", default="", help="读占比 probe 的 before 指标文件")
    parser.add_argument("--metrics-after", default="", help="读占比 probe 的 after 指标文件")
    parser.add_argument("--replace-baseline", action="store_true",
                        help="记录时丢弃既有基线（默认合并/覆盖同名 probe）")
    parser.add_argument("--dry-run", action="store_true",
                        help="只打印将执行/读取的内容，exit 0（不写文件、不跑压测）")
    parser.add_argument("--work-dir", default="", help="压测产物目录（缺省 mkdtemp）")
    parser.add_argument("--keep-work", action="store_true", help="保留压测产物目录")
    args = parser.parse_args(v_argv)
    if args.tolerance < 0:
        parser.error("--tolerance 不得为负")
    if args.duration <= 0:
        parser.error("--duration 必须为正")
    if not args.concurrency.strip():
        parser.error("--concurrency 不得为空")
    args.result = parse_result_args(args.result, parser)
    return args, parser


def main(v_argv: list[str] | None = None) -> int:
    args, parser = parse_args(v_argv)
    v_probes, map_not_selected = select_probes(args, parser)
    if not v_probes:
        print("错误：没有可运行的 probe："
              + json.dumps(map_not_selected, ensure_ascii=False)
              + f"\n      显式选择用 --probe {'/'.join(K_PROBES)}，并补齐对应前置条件。",
              file=sys.stderr)
        return k_exit_usage

    b_created_work = False
    if args.work_dir:
        path_work = Path(args.work_dir)
        if not args.dry_run:
            path_work.mkdir(parents=True, exist_ok=True)
    elif args.dry_run:
        path_work = Path(tempfile.gettempdir()) / "sp-perf-gate-dry-run"
    else:
        path_work = Path(tempfile.mkdtemp(prefix="sp-perf-gate-"))
        b_created_work = True
    try:
        if args.dry_run:
            str_mode = "record" if args.record_only else "gate"
            print(f"perf_gate dry-run（{str_mode}）：{len(v_probes)} 个 probe，"
                  f"基线 {args.baseline}")
            for str_name in v_probes:
                str_reason = probe_unavailable_reason(str_name, args)
                if args.result.get(str_name):
                    print(f"  [{str_name}] 读取结果 {args.result[str_name]}")
                else:
                    print(f"  [{str_name}] " + shlex.join(build_probe_argv(str_name, args, path_work / f"{str_name}.json")))
                if str_reason:
                    print(f"     前置缺失（真实运行会失败）：{str_reason}")
            if map_not_selected:
                print("  未选中：" + json.dumps(map_not_selected, ensure_ascii=False))
            if args.record_only:
                print(f"  -> 记录到 {args.baseline}（dry-run 不写文件）")
            else:
                print(f"  -> 与 {args.baseline} 比较（dry-run 不读不写）")
            print("dry-run：未执行压测、未写任何文件（exit 0）。")
            return k_exit_pass
        if args.record_only:
            return run_record(args, v_probes, map_not_selected, path_work, parser)
        return run_gate(args, v_probes, map_not_selected, path_work)
    finally:
        if (args.keep_work or args.work_dir) and not args.dry_run:
            print(f"保留产物目录 {path_work}")
        elif b_created_work:
            shutil.rmtree(path_work, ignore_errors=True)


if __name__ == "__main__":
    raise SystemExit(main())
