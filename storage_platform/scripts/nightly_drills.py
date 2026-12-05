#!/usr/bin/env python3
"""夜间演练编排：四个三节点演练的统一入口、每步超时、JSON 汇总与 RTO 门禁。

背景：既有演练各自可跑，但没有进入 CI/夜间任务——缺少统一入口、每步超时（挂死的演练
会一直占着 runner）与可机器判读的汇总（RTO 是否超阈值、某步是不是根本没执行）。
本脚本只做编排，不改变四个演练自身的语义：

  chaos          scripts/cluster_chaos.py                    随机 kill/pause 下的读写与摘要校验
  failover-rto   scripts/failover_rto_drill.py              kill Leader → 新 Leader → 写入恢复计时
  rebuild        scripts/rebuild_empty_node_drill.py       空目录节点重建（snapshot/log-only/rebootstrap）
  rotate-certs   scripts/rotate_node_certificates_drill.py  同 CA 换证、双 CA 过渡与旧 CA 拒绝

判据（全部满足才 exit 0）：

  1. 每个被选中的步骤以 0 退出且未超时。失败、超时、缺二进制/工具一律**非零**：
     "0 退出但其实没跑"比失败更危险，因此缺前置条件按失败计，不静默跳过。
  2. 每个步骤的 JSON 产物通过结构校验（chaos 的 status=passed、failover 每轮
     integrity_ok、rotate 的 old_ca_rejected、rebuild 输出 ALL PASS）。只看退出码不够：
     脚本被改成提前 return 0 时，产物校验能把"没验证"暴露出来。
  3. failover 每轮 rto_election_s / rto_write_s 不超过 --rto-threshold-s
     （默认 900s，即 docs/distributed-operations.md §4.1 的 RTO ≤ 15 分钟目标），
     且轮数等于 --rto-rounds（少跑几轮不能冒充通过）。

`--dry-run` 只打印将执行的命令（含超时与前置条件），不启动任何进程，exit 0。

用法：

    python3 scripts/nightly_drills.py --dry-run
    SP_TEST_SERVER_BIN=$PWD/build-grpc/storage-server \\
        python3 scripts/nightly_drills.py --only chaos,failover-rto \\
        --rto-threshold-s 900 --out /tmp/nightly.json

退出码：0 全部通过；1 有步骤失败/超时/RTO 超阈值/缺前置；2 参数错误（argparse）。
"""

from __future__ import annotations

import argparse
import json
import os
import shlex
import shutil
import signal
import subprocess
import sys
import tempfile
import time
from dataclasses import dataclass
from datetime import datetime, timezone
from pathlib import Path

k_exit_pass = 0
k_exit_fail = 1
k_exit_usage = 2
k_tail_chars = 4000


def repo_root() -> Path:
    return Path(__file__).resolve().parents[1]


def scripts_dir() -> Path:
    return Path(__file__).resolve().parent


def direct_loopback_env(map_base: dict | None = None) -> dict:
    """返回不继承宿主代理的本机演练环境。

    Python 的 ``urllib`` 不把 ``127.*`` 当作 ``NO_PROXY`` 通配写法；继承桌面
    代理后，回环服务的连接错误会被代理改写成 502，子演练也会得到失真的失败数。
    同时清理大小写变体和 ALL_PROXY，给标准库与 requests 都设置明确的通配直连。
    """
    env = dict(os.environ if map_base is None else map_base)
    for str_name in (
        "http_proxy", "https_proxy", "all_proxy",
        "HTTP_PROXY", "HTTPS_PROXY", "ALL_PROXY",
    ):
        env.pop(str_name, None)
    env["NO_PROXY"] = "*"
    env["no_proxy"] = "*"
    return env


# ---------------------------------------------------------------------------
# 二进制/工具解析
# ---------------------------------------------------------------------------

def resolve_server_bin() -> tuple[Path | None, str]:
    """按演练脚本的既有优先级解析 storage-server：显式环境变量 → build-grpc → build。

    多节点演练需要启用节点 RPC 的构建，所以这里优先 build-grpc（与
    failover_rto_drill.resolve_bin 一致；`python/tests/sp_server.server_bin` 的默认值
    build/storage-server 是非 RPC 构建的默认位置，不适用于本编排）。
    显式配置无效时**不**回退默认值，否则"指定了 build-grpc"会变成悄悄用了别的二进制。
    """
    str_explicit = os.environ.get("SP_TEST_SERVER_BIN", "")
    if str_explicit:
        path_bin = Path(str_explicit)
        if path_bin.is_file() and os.access(path_bin, os.X_OK):
            return path_bin, ""
        return None, (f"SP_TEST_SERVER_BIN 指向的服务端二进制不可用：{path_bin}"
                      "（显式配置无效时不回退默认路径）")
    for str_rel in ("build-grpc/storage-server", "build/storage-server"):
        path_bin = repo_root() / str_rel
        if path_bin.is_file() and os.access(path_bin, os.X_OK):
            return path_bin, ""
    return None, ("未找到 storage-server：先 cmake --build build（多节点演练需启用节点 RPC "
                  "的 build-grpc），或用 SP_TEST_SERVER_BIN 指定")


def resolve_openssl() -> str:
    return shutil.which("openssl") or ""


# ---------------------------------------------------------------------------
# 步骤定义
# ---------------------------------------------------------------------------

@dataclass(frozen=True)
class StepSpec:
    str_name: str
    str_script: str
    str_title: str
    v_requires: tuple[str, ...]
    n_base_timeout: float


K_SPECS: dict[str, StepSpec] = {
    "chaos": StepSpec("chaos", "cluster_chaos.py", "随机 kill/pause 演练",
                      ("server-bin",), 3600.0),
    "failover-rto": StepSpec("failover-rto", "failover_rto_drill.py", "故障转移 RTO 演练",
                             ("server-bin",), 1800.0),
    "rebuild": StepSpec("rebuild", "rebuild_empty_node_drill.py", "空目录节点重建演练",
                        ("server-bin",), 2700.0),
    "rotate-certs": StepSpec("rotate-certs", "rotate_node_certificates_drill.py",
                             "证书轮换演练", ("server-bin", "openssl"), 1200.0),
}

K_ARTIFACTS: dict[str, str | None] = {
    "chaos": "chaos.json",
    "failover-rto": "failover_rto.json",
    "rebuild": None,
    "rotate-certs": "cert_rotate.json",
}


@dataclass
class CommandResult:
    """子进程结果（测试用 fake 直接构造，不启动真实进程）。"""

    n_code: int
    str_stdout: str
    str_stderr: str
    d_elapsed: float
    b_timed_out: bool = False


def _kill_group(proc: subprocess.Popen) -> None:
    """杀整个进程组：演练会派生 storage-server，只杀父进程会留下孤儿占端口。"""
    try:
        os.killpg(os.getpgid(proc.pid), signal.SIGKILL)
    except (ProcessLookupError, PermissionError):
        try:
            proc.kill()
        except ProcessLookupError:
            pass


def run_command(v_argv: list[str], d_timeout: float, path_cwd: Path,
                map_env: dict) -> CommandResult:
    """运行一个步骤（唯一子进程入口，单元测试替换它）。超时杀整个进程组并标记。"""
    tp_start = time.monotonic()
    proc = subprocess.Popen(
        v_argv, cwd=str(path_cwd), env=map_env, text=True,
        stdout=subprocess.PIPE, stderr=subprocess.PIPE, start_new_session=True)
    try:
        str_out, str_err = proc.communicate(timeout=d_timeout)
        return CommandResult(int(proc.returncode or 0), str_out or "", str_err or "",
                             time.monotonic() - tp_start)
    except subprocess.TimeoutExpired:
        _kill_group(proc)
        try:
            str_out, str_err = proc.communicate(timeout=30)
        except subprocess.TimeoutExpired:
            str_out, str_err = "", ""
        return CommandResult(-9, str_out or "", str_err or "",
                             time.monotonic() - tp_start, b_timed_out=True)


# ---------------------------------------------------------------------------
# 命令构造与产物路径
# ---------------------------------------------------------------------------

def artifact_path(str_name: str, path_work: Path) -> Path | None:
    str_file = K_ARTIFACTS[str_name]
    return path_work / str_file if str_file else None


def step_timeout(str_name: str, args: argparse.Namespace) -> float:
    if str_name in args.step_timeout:
        return float(args.step_timeout[str_name])
    if args.timeout:
        return float(args.timeout)
    if str_name == "chaos":
        # 演练自身按 --chaos-duration 结束；留 10 分钟给三节点启动/追平/收尾。
        return max(900.0, float(args.chaos_duration) + 600.0)
    return K_SPECS[str_name].n_base_timeout


def build_step_argv(str_name: str, args: argparse.Namespace, path_work: Path) -> list[str]:
    v_argv = [sys.executable, str(scripts_dir() / K_SPECS[str_name].str_script)]
    if str_name == "chaos":
        v_argv += ["--out", str(artifact_path(str_name, path_work)),
                   "--duration", str(args.chaos_duration),
                   "--interval", str(args.chaos_interval),
                   "--hold", str(args.chaos_hold),
                   "--seed", str(args.seed)]
    elif str_name == "failover-rto":
        v_argv += ["--rounds", str(args.rto_rounds),
                   "--out", str(artifact_path(str_name, path_work)),
                   "--root", str(path_work / "rto-root")]
    elif str_name == "rebuild":
        v_argv += ["--case", args.rebuild_case]
    elif str_name == "rotate-certs":
        v_argv += ["--root", str(path_work / "cert-cluster"),
                   "--out", str(artifact_path(str_name, path_work))]
    else:  # pragma: no cover - 选步阶段已挡住未知名字
        raise ValueError(str_name)
    return v_argv


# ---------------------------------------------------------------------------
# 产物校验
# ---------------------------------------------------------------------------

def _read_artifact(path_file: Path | None) -> tuple[dict | None, str]:
    if path_file is None:
        return None, "该步骤不产出 JSON 产物"
    if not path_file.is_file():
        return None, f"缺少 JSON 产物：{path_file}"
    try:
        js_data = json.loads(path_file.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError) as error:
        return None, f"JSON 产物不可读：{path_file}（{error}）"
    if not isinstance(js_data, dict):
        return None, f"JSON 产物不是对象：{path_file}"
    return js_data, ""


def _check(v_checks: list[dict], str_name: str, b_ok: bool, str_detail: str) -> None:
    v_checks.append({"name": str_name, "ok": bool(b_ok), "detail": str_detail})


def validate_step(str_name: str, result: CommandResult, path_work: Path,
                  args: argparse.Namespace) -> list[dict]:
    """结构校验：退出码 0 不足以证明真的验证过，逐项检查产物字段。"""
    v_checks: list[dict] = []
    _check(v_checks, "exit_code", result.n_code == 0,
           f"退出码 {result.n_code}")
    if str_name == "rebuild":
        str_stdout = result.str_stdout
        _check(v_checks, "all_pass", "ALL PASS" in str_stdout,
               "输出含 ALL PASS" if "ALL PASS" in str_stdout else "输出缺少 ALL PASS")
        return v_checks
    js_data, str_error = _read_artifact(artifact_path(str_name, path_work))
    if js_data is None:
        _check(v_checks, "artifact", False, str_error)
        return v_checks
    _check(v_checks, "artifact", True, str(artifact_path(str_name, path_work)))
    if str_name == "chaos":
        _check(v_checks, "chaos_status", js_data.get("status") == "passed",
               f"status={js_data.get('status')!r}")
        v_ack = js_data.get("acknowledged")
        _check(v_checks, "acknowledged_writes", isinstance(v_ack, list) and len(v_ack) > 0,
               f"成功应答对象数={len(v_ack) if isinstance(v_ack, list) else 'n/a'}"
               "（0 个说明没有可验证的写入，演练未取证）")
        nodes = js_data.get("final_nodes", {})
        monitoring = js_data.get("monitoring", {})
        counts = js_data.get("counters", {})
        faults = js_data.get("fault_counts", {})
        requests = js_data.get("requests", {})
        counts = counts if isinstance(counts, dict) else {}
        requests = requests if isinstance(requests, dict) else {}
        n_ack = len(v_ack) if isinstance(v_ack, list) else 0
        expected_nodes = {"node-1", "node-2", "node-3"}
        _check(v_checks, "final_nodes", isinstance(nodes, dict) and set(nodes) == expected_nodes
               and all(isinstance(node, dict) and node.get("ready") is True
                       and node.get("apply_halted") == 0 and node.get("apply_lag") == 0
                       and node.get("verified") == n_ack for node in nodes.values()), str(nodes))
        summaries = [node.get("summary_sha256") for node in nodes.values() if isinstance(node, dict)] if isinstance(nodes, dict) else []
        _check(v_checks, "final_summary_consistency", len(summaries) == 3
               and all(isinstance(value, str) and len(value) == 64 for value in summaries)
               and len(set(summaries)) == 1, str(summaries))
        _check(v_checks, "write_verify_counts", counts.get("acknowledged") == n_ack
               and counts.get("write_attempts") == n_ack and counts.get("verified") == n_ack * 3, str(counts))
        _check(v_checks, "fault_evidence", isinstance(faults, dict) and bool(faults)
               and all(isinstance(value, int) and value > 0 for value in faults.values()), str(faults))
        _check(v_checks, "request_evidence", requests.get("count", 0) > 0
               and isinstance(requests.get("max_seconds"), (int, float))
               and isinstance(requests.get("timeouts"), int), str(requests))
        _check(v_checks, "monitoring", isinstance(monitoring, dict) and set(monitoring) == expected_nodes
               and all(isinstance(item, dict) and item.get("metrics_samples", 0) > 0
                       and item.get("apply_halted_max") == 0
                       and isinstance(item.get("apply_lag_max"), (int, float))
                       and item.get("not_ready_max_seconds", float('inf')) <= 60
                       for item in monitoring.values()), str(monitoring))
        return v_checks
    if str_name == "failover-rto":
        v_rounds = js_data.get("rounds")
        _check(v_checks, "rounds_present", isinstance(v_rounds, list) and bool(v_rounds),
               f"轮数={len(v_rounds) if isinstance(v_rounds, list) else 'n/a'}")
        if not isinstance(v_rounds, list):
            return v_checks
        _check(v_checks, "rounds_expected", len(v_rounds) == args.rto_rounds,
               f"实际 {len(v_rounds)} 轮 / 期望 {args.rto_rounds} 轮")
        d_threshold = float(args.rto_threshold_s)
        v_over = [js_round for js_round in v_rounds
                  if float(js_round.get("rto_election_s", 1e18)) > d_threshold
                  or float(js_round.get("rto_write_s", 1e18)) > d_threshold]
        d_max_election = max((float(js_round.get("rto_election_s", 0.0)) for js_round in v_rounds),
                             default=0.0)
        d_max_write = max((float(js_round.get("rto_write_s", 0.0)) for js_round in v_rounds),
                          default=0.0)
        _check(v_checks, "rto_threshold", not v_over,
               f"max(election)={d_max_election:.3f}s max(write)={d_max_write:.3f}s "
               f"阈值={d_threshold:.0f}s"
               + (f"；超阈值轮次={[js_round.get('round') for js_round in v_over]}"
                  if v_over else ""))
        v_broken = [js_round.get("round") for js_round in v_rounds
                    if not js_round.get("integrity_ok")]
        _check(v_checks, "integrity", not v_broken,
               "每轮故障前对象均可完整读回" if not v_broken
               else f"完整性失败轮次={v_broken}")
        return v_checks
    if str_name == "rotate-certs":
        _check(v_checks, "old_ca_rejected", js_data.get("old_ca_rejected") is True,
               f"old_ca_rejected={js_data.get('old_ca_rejected')!r}")
        n_objects = js_data.get("objects")
        _check(v_checks, "objects", isinstance(n_objects, int) and n_objects > 0,
               f"objects={n_objects!r}")
        v_phases = js_data.get("phases")
        _check(v_checks, "phases", isinstance(v_phases, list) and bool(v_phases),
               f"phases={len(v_phases) if isinstance(v_phases, list) else 'n/a'}")
        return v_checks
    return v_checks  # pragma: no cover - 未知步骤不会进入执行


# ---------------------------------------------------------------------------
# 执行
# ---------------------------------------------------------------------------

def _missing_requires(spec: StepSpec, path_bin: Path | None, str_openssl: str,
                      str_bin_reason: str) -> list[str]:
    v_missing: list[str] = []
    for str_need in spec.v_requires:
        if str_need == "server-bin" and path_bin is None:
            v_missing.append(f"storage-server：{str_bin_reason}")
        elif str_need == "openssl" and not str_openssl:
            v_missing.append("openssl：PATH 中找不到（证书轮换演练需要）")
    return v_missing


def run_step(spec: StepSpec, args: argparse.Namespace, path_work: Path, map_env: dict,
             path_bin: Path | None, str_openssl: str, str_bin_reason: str) -> dict:
    d_timeout = step_timeout(spec.str_name, args)
    js_step = {
        "name": spec.str_name,
        "title": spec.str_title,
        "script": str(scripts_dir() / spec.str_script),
        "status": "not_run",
        "timeout_seconds": d_timeout,
        "argv": [],
        "artifact": str(artifact_path(spec.str_name, path_work) or ""),
        "checks": [],
        "returncode": None,
        "elapsed_seconds": 0.0,
        "failure": "",
    }
    v_missing = _missing_requires(spec, path_bin, str_openssl, str_bin_reason)
    if v_missing:
        # 缺前置条件按失败计：夜间任务 0 退出但没跑，等于没有覆盖。
        js_step["status"] = "failed"
        js_step["failure"] = "缺前置条件：" + "；".join(v_missing)
        js_step["checks"] = [{"name": "prerequisites", "ok": False,
                              "detail": js_step["failure"]}]
        return js_step
    v_argv = build_step_argv(spec.str_name, args, path_work)
    js_step["argv"] = v_argv
    try:
        result = run_command(v_argv, d_timeout, repo_root(), map_env)
    except FileNotFoundError as error:
        js_step["status"] = "failed"
        js_step["failure"] = f"无法启动命令：{error}"
        return js_step
    except OSError as error:
        js_step["status"] = "failed"
        js_step["failure"] = f"启动命令失败：{error}"
        return js_step
    js_step["returncode"] = result.n_code
    js_step["elapsed_seconds"] = round(result.d_elapsed, 3)
    js_step["stdout_tail"] = result.str_stdout[-k_tail_chars:]
    js_step["stderr_tail"] = result.str_stderr[-k_tail_chars:]
    if result.b_timed_out:
        js_step["status"] = "timeout"
        js_step["failure"] = (f"步骤超时（{d_timeout:.0f}s），已杀进程组；"
                              f"退出码 {result.n_code}")
        js_step["checks"] = [{"name": "timeout", "ok": False,
                              "detail": js_step["failure"]}]
        return js_step
    v_checks = validate_step(spec.str_name, result, path_work, args)
    js_step["checks"] = v_checks
    if result.n_code != 0:
        js_step["status"] = "failed"
        js_step["failure"] = f"演练进程非零退出：{result.n_code}"
    else:
        v_bad = [js_check for js_check in v_checks if not js_check["ok"]]
        if v_bad:
            js_step["status"] = "failed"
            js_step["failure"] = "；".join(f"{js_check['name']}: {js_check['detail']}"
                                          for js_check in v_bad)
        else:
            js_step["status"] = "passed"
    return js_step


def _new_summary(args: argparse.Namespace) -> dict:
    return {
        "tool": "nightly_drills",
        "schema": 1,
        "started_at": datetime.now(timezone.utc).isoformat(timespec="seconds"),
        "finished_at": "",
        "elapsed_seconds": 0.0,
        "dry_run": bool(args.dry_run),
        "only": [],
        "rto_threshold_s": float(args.rto_threshold_s),
        "rto_rounds": int(args.rto_rounds),
        "work_dir": "",
        "prerequisites": {},
        "steps": [],
        "counts": {"passed": 0, "failed": 0, "timeout": 0, "not_run": 0, "planned": 0},
        "outcome": "not_run",
    }


def _count_steps(js_summary: dict) -> None:
    map_counts = {"passed": 0, "failed": 0, "timeout": 0, "not_run": 0, "planned": 0}
    for js_step in js_summary["steps"]:
        map_counts[js_step["status"]] = map_counts.get(js_step["status"], 0) + 1
    js_summary["counts"] = map_counts


def write_summary(js_summary: dict, args: argparse.Namespace) -> None:
    if args.out:
        path_out = Path(args.out)
        if path_out.parent and not path_out.parent.exists():
            path_out.parent.mkdir(parents=True, exist_ok=True)
        path_out.write_text(json.dumps(js_summary, ensure_ascii=False, indent=2) + "\n",
                            encoding="utf-8")
        print(f"汇总写入 {path_out}")
    else:
        print(json.dumps(js_summary, ensure_ascii=False, indent=2))


def print_step_line(n_index: int, n_total: int, js_step: dict) -> None:
    str_tag = {"passed": "PASS", "failed": "FAIL", "timeout": "TIMEOUT",
               "planned": "PLAN"}.get(js_step["status"], js_step["status"].upper())
    print(f"[{n_index}/{n_total}] {str_tag:7s} {js_step['name']:<12s} "
          f"timeout={js_step['timeout_seconds']:.0f}s"
          + (f" rc={js_step['returncode']}" if js_step.get("returncode") is not None else "")
          + (f" {js_step['failure']}" if js_step.get("failure") else ""), flush=True)


def select_steps(args: argparse.Namespace) -> list[str]:
    if not args.only:
        return list(K_SPECS)
    v_selected: list[str] = []
    for str_item in args.only:
        for str_name in str_item.split(","):
            str_name = str_name.strip()
            if not str_name:
                continue
            if str_name == "all":
                for str_known in K_SPECS:
                    if str_known not in v_selected:
                        v_selected.append(str_known)
                continue
            if str_name not in K_SPECS:
                raise ValueError(f"未知步骤：{str_name}（可用：{','.join(K_SPECS)} 或 all）")
            if str_name not in v_selected:
                v_selected.append(str_name)
    return v_selected


def parse_args(v_argv: list[str] | None = None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--dry-run", action="store_true",
                        help="只打印将执行的命令与前置条件，不启动任何进程（exit 0）")
    parser.add_argument("--list", action="store_true", help="列出步骤名后退出")
    parser.add_argument("--only", action="append", metavar="NAME[,NAME]",
                        help=f"只跑指定步骤（可重复/逗号分隔；可用：{','.join(K_SPECS)}）")
    parser.add_argument("--out", default="", help="JSON 汇总写入路径（缺省打印到 stdout）")
    parser.add_argument("--work-dir", default="",
                        help="演练产物/临时根（缺省 mkdtemp；--dry-run 下不创建）")
    parser.add_argument("--keep-work", action="store_true", help="保留临时工作目录")
    parser.add_argument("--timeout", type=float, default=0.0,
                        help="所有步骤的默认超时秒数（覆盖内置默认值；0=用内置）")
    parser.add_argument("--step-timeout", action="append", default=[], metavar="NAME=SECONDS",
                        help="单步超时覆盖，可重复（如 --step-timeout chaos=2400）")
    parser.add_argument("--rto-threshold-s", type=float, default=900.0,
                        help="故障转移 RTO 上限（秒，默认 900 = 15 分钟）")
    parser.add_argument("--rto-rounds", type=int, default=2,
                        help="故障转移轮数（默认 2，与 failover_rto_drill 默认一致）")
    parser.add_argument("--chaos-duration", type=float, default=1800.0,
                        help="chaos 步骤持续时间（秒，默认 1800；脚本自身默认 72h 不适合夜间）")
    parser.add_argument("--chaos-interval", type=float, default=30.0,
                        help="chaos 故障间隔（秒，默认 30）")
    parser.add_argument("--chaos-hold", type=float, default=3.0,
                        help="chaos 每次故障保持时间（秒，默认 3）")
    parser.add_argument("--seed", type=int, default=20261021, help="chaos 随机种子")
    parser.add_argument("--rebuild-case", default="all",
                        choices=["all", "snapshot", "log-only", "rebootstrap"],
                        help="空目录重建演练场景（默认 all）")
    args = parser.parse_args(v_argv)
    map_step_timeout: dict[str, float] = {}
    for str_item in args.step_timeout:
        if "=" not in str_item:
            parser.error(f"--step-timeout 需要 NAME=SECONDS：{str_item}")
        str_name, str_value = str_item.split("=", 1)
        str_name = str_name.strip()
        if str_name not in K_SPECS:
            parser.error(f"--step-timeout 未知步骤：{str_name}")
        try:
            d_value = float(str_value)
        except ValueError:
            parser.error(f"--step-timeout 秒数非法：{str_item}")
        if d_value <= 0:
            parser.error(f"--step-timeout 必须为正：{str_item}")
        map_step_timeout[str_name] = d_value
    args.step_timeout = map_step_timeout
    for str_name, d_value in (("--timeout", args.timeout),
                              ("--rto-threshold-s", args.rto_threshold_s),
                              ("--chaos-duration", args.chaos_duration)):
        if d_value < 0:
            parser.error(f"{str_name} 不得为负")
    if args.rto_threshold_s <= 0:
        parser.error("--rto-threshold-s 必须为正")
    if args.rto_rounds < 1:
        parser.error("--rto-rounds 必须 ≥ 1")
    if args.chaos_duration <= 0 or args.chaos_interval <= 0 or args.chaos_hold < 0:
        parser.error("chaos 时长/周期必须为正，hold 不得为负")
    return args


def main(v_argv: list[str] | None = None) -> int:
    args = parse_args(v_argv)
    try:
        v_steps = select_steps(args)
    except ValueError as error:
        print(f"错误：{error}", file=sys.stderr)
        return k_exit_usage
    if args.list:
        for str_name in K_SPECS:
            spec = K_SPECS[str_name]
            print(f"{str_name:<12s} {spec.str_script:<40s} 依赖={','.join(spec.v_requires)}")
        return k_exit_pass

    tp_start = time.monotonic()
    js_summary = _new_summary(args)
    js_summary["only"] = v_steps
    path_bin, str_bin_reason = resolve_server_bin()
    str_openssl = resolve_openssl()
    js_summary["prerequisites"] = {
        "server_bin": str(path_bin) if path_bin else "",
        "server_bin_reason": str_bin_reason,
        "openssl": str_openssl,
        "missing": ([f"storage-server：{str_bin_reason}"] if path_bin is None else [])
                   + ([] if str_openssl else ["openssl：PATH 中找不到"]),
    }

    b_created_work = False
    if args.work_dir:
        path_work = Path(args.work_dir)
        if not args.dry_run:
            path_work.mkdir(parents=True, exist_ok=True)
    elif args.dry_run:
        path_work = Path(tempfile.gettempdir()) / "sp-nightly-dry-run"
    else:
        path_work = Path(tempfile.mkdtemp(prefix="sp-nightly-"))
        b_created_work = True
    js_summary["work_dir"] = str(path_work)

    try:
        if args.dry_run:
            print(f"nightly_drills dry-run：{len(v_steps)} 个步骤，工作目录 {path_work}")
            print(f"前置：storage-server={path_bin or '缺失'}  "
                  f"openssl={str_openssl or '缺失'}  "
                  f"RTO 阈值={args.rto_threshold_s:.0f}s")
            for n_index, str_name in enumerate(v_steps, start=1):
                spec = K_SPECS[str_name]
                v_argv = build_step_argv(str_name, args, path_work)
                v_missing = _missing_requires(spec, path_bin, str_openssl, str_bin_reason)
                print(f"[{n_index}/{len(v_steps)}] {str_name}（{spec.str_title}）"
                      f" timeout={step_timeout(str_name, args):.0f}s")
                print(f"      {shlex.join(v_argv)}")
                if v_missing:
                    print(f"      前置缺失（真实运行会失败）：{'；'.join(v_missing)}")
                js_summary["steps"].append({
                    "name": str_name, "title": spec.str_title, "status": "planned",
                    "timeout_seconds": step_timeout(str_name, args),
                    "argv": v_argv,
                    "artifact": str(artifact_path(str_name, path_work) or ""),
                    "checks": [], "returncode": None, "elapsed_seconds": 0.0,
                    "failure": "；".join(v_missing),
                })
            print("dry-run：以上命令均未执行（exit 0）；去掉 --dry-run 才会启动演练。")
            _count_steps(js_summary)
            js_summary["outcome"] = "planned"
            js_summary["elapsed_seconds"] = round(time.monotonic() - tp_start, 3)
            js_summary["finished_at"] = datetime.now(timezone.utc).isoformat(timespec="seconds")
            write_summary(js_summary, args)
            return k_exit_pass

        map_env = direct_loopback_env()
        if path_bin is not None:
            # 让四个子演练用同一个二进制：它们各自解析的优先级虽一致，但显式固定下来
            # 可以避免某一步回退到 build/ 的非 RPC 构建。
            map_env["SP_TEST_SERVER_BIN"] = str(path_bin)
        for n_index, str_name in enumerate(v_steps, start=1):
            js_step = run_step(K_SPECS[str_name], args, path_work, map_env,
                               path_bin, str_openssl, str_bin_reason)
            js_summary["steps"].append(js_step)
            print_step_line(n_index, len(v_steps), js_step)
        _count_steps(js_summary)
        js_summary["outcome"] = ("passed" if js_summary["counts"]["passed"] == len(v_steps)
                                 else "failed")
        js_summary["elapsed_seconds"] = round(time.monotonic() - tp_start, 3)
        js_summary["finished_at"] = datetime.now(timezone.utc).isoformat(timespec="seconds")
        print(f"结果：{js_summary['outcome']} "
              f"（{js_summary['counts']['passed']}/{len(v_steps)} 通过，"
              f"总耗时 {js_summary['elapsed_seconds']:.1f}s）")
        write_summary(js_summary, args)
        return k_exit_pass if js_summary["outcome"] == "passed" else k_exit_fail
    finally:
        if args.dry_run:
            pass
        elif args.keep_work or args.work_dir:
            print(f"保留工作目录 {path_work}")
        elif b_created_work:
            shutil.rmtree(path_work, ignore_errors=True)


if __name__ == "__main__":
    raise SystemExit(main())
