#!/usr/bin/env python3
"""统一定向运行本轮补齐的前端/后端测试程序。

用途：新增测试分散在 pytest、C++ fuzz harness 与 8 个 Chromium 冒烟里；CI 的
分 job 运行方式不适合本地一次性验收。本脚本按固定顺序串行执行，避免多个浏览器/
编译进程互相抢资源，并在结尾给出 PASS/FAIL 清单与 JSON 汇总。

不替代 CI：fuzz 只跑短时定向变异；nightly_drills/io_fault 的真实集群演练不在这里
自动执行（它们有自己的前置与耗时）。

用法：
  python3 scripts/run_gap_tests.py                 # 全部（浏览器串行）
  python3 scripts/run_gap_tests.py --only backend  # 只跑 pytest + fuzz
  python3 scripts/run_gap_tests.py --only frontend
  python3 scripts/run_gap_tests.py --record-only   # 性能只记录，不门禁
  python3 scripts/run_gap_tests.py --require-browsers  # Firefox/WebKit 缺失即失败
  python3 scripts/run_gap_tests.py --json-out /tmp/gap.json

退出码：0 全部执行且通过；1 任一步失败；2 用法/前置错误；3 有显式 SKIP（默认仍算
部分通过，但会打印 SKIP；--strict-skips 时改为 1）。
"""

from __future__ import annotations

import argparse
import json
import subprocess
import sys
import time
from pathlib import Path

kRepo = Path(__file__).resolve().parents[1]
kWeb = kRepo / "web"


def _run(name: str, argv: list[str], cwd: Path, timeout: int) -> dict:
    print(f"\n=== {name} ===")
    print("$ " + " ".join(argv), flush=True)
    started = time.monotonic()
    try:
        res = subprocess.run(argv, cwd=str(cwd), text=True, capture_output=True,
                             timeout=timeout)
        rc = res.returncode
        out = res.stdout
        err = res.stderr
    except subprocess.TimeoutExpired as exc:
        rc = 124
        out = exc.stdout or ""
        err = (exc.stderr or "") + f"\n超时（{timeout}s）"
    elapsed = round(time.monotonic() - started, 1)
    tail = (out + err).strip().splitlines()[-12:]
    for line in tail:
        print("  " + line)
    print(f"  -> exit={rc} elapsed={elapsed}s")
    return {
        "name": name, "argv": argv, "cwd": str(cwd), "exit": rc,
        "elapsed_s": elapsed,
        "stdout_tail": out.strip().splitlines()[-20:],
        "stderr_tail": err.strip().splitlines()[-20:],
    }


def _backend(args: argparse.Namespace) -> list[dict]:
    steps = []
    pytest_files = [
        "python/tests/test_nightly_drills.py",
        "python/tests/test_perf_gate.py",
        "python/tests/test_io_fault_drill.py",
        "python/tests/test_api_schema_contract.py",
        "python/tests/test_upgrade_matrix.py",
    ]
    steps.append(_run("backend:new-pytest", [sys.executable, "-m", "pytest", *pytest_files,
                                             "-q"], kRepo, 180))
    if args.skip_fuzz:
        steps.append({"name": "backend:fuzz", "exit": 0, "skipped": True,
                      "reason": "--skip-fuzz"})
    else:
        bin_fuzz = kRepo / "build-fuzz" / "sp-fuzz-harness"
        if not bin_fuzz.is_file():
            steps.append({"name": "backend:fuzz", "exit": 2, "skipped": True,
                          "reason": f"缺少 {bin_fuzz}；先 configure/build build-fuzz"})
        else:
            steps.append(_run("backend:fuzz", [
                sys.executable, str(kRepo / "scripts/run_fuzz_harness.py"),
                "--binary", str(bin_fuzz), "--seconds", "5", "--iterations", "2000",
            ], kRepo, 180))
    return steps


def _frontend(args: argparse.Namespace) -> list[dict]:
    smokes = [
        ("real-backend", "smoke_real_backend.mjs", []),
        ("folder-resume", "smoke_folder_resume.mjs", []),
        ("network-faults", "smoke_network_faults.mjs", []),
        ("a11y-audit", "smoke_a11y_audit.mjs", []),
        ("visual-layout", "smoke_visual_layout.mjs", []),
        ("cross-browser", "smoke_cross_browser.mjs",
         (["--require"] if args.require_browsers else [])),
        ("component-forms", "smoke_component_forms.mjs", []),
        ("perf-memory", "smoke_perf_memory.mjs",
         (["--record-only"] if args.record_only else [])),
        ("real-annotation", "smoke_real_annotation.mjs", []),
        ("visual-pixels", "smoke_visual_pixels.mjs", []),
        ("real-conversions", "smoke_real_conversions.mjs", []),
    ]
    steps = []
    for name, file, extra in smokes:
        path = kWeb / file
        if not path.is_file():
            steps.append({"name": f"frontend:{name}", "exit": 2, "skipped": True,
                          "reason": f"缺少 {path}"})
            continue
        steps.append(_run(f"frontend:{name}", ["node", file, *extra], kWeb,
                          args.browser_timeout))
    return steps


def main(v_argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--only", choices=["all", "backend", "frontend"], default="all")
    parser.add_argument("--skip-fuzz", action="store_true")
    parser.add_argument("--record-only", action="store_true",
                        help="smoke_perf_memory 只记录原始值")
    parser.add_argument("--require-browsers", action="store_true",
                        help="把 Firefox/WebKit 缺失视为失败")
    parser.add_argument("--strict-skips", action="store_true",
                        help="任何 SKIP 都返回非零")
    parser.add_argument("--browser-timeout", type=int, default=900)
    parser.add_argument("--json-out", default="")
    args = parser.parse_args(v_argv)

    if not (kWeb / "node_modules").is_dir():
        print("错误：web/node_modules 不存在，先 cd web && npm ci", file=sys.stderr)
        return 2
    steps: list[dict] = []
    if args.only in ("all", "backend"):
        steps += _backend(args)
    if args.only in ("all", "frontend"):
        steps += _frontend(args)

    failed = [s for s in steps if s.get("exit", 1) != 0 and not s.get("skipped")]
    skipped = [s for s in steps if s.get("skipped")]
    print("\n=== 汇总 ===")
    for s in steps:
        mark = "SKIP" if s.get("skipped") else ("PASS" if s.get("exit") == 0 else "FAIL")
        detail = s.get("reason", "")
        print(f"  {mark:4} {s['name']}" + (f"（{detail}）" if detail else ""))
    print(f"  合计：{len(steps)} 步，失败 {len(failed)}，跳过 {len(skipped)}")

    if args.json_out:
        Path(args.json_out).write_text(
            json.dumps({"steps": steps, "failed": len(failed), "skipped": len(skipped)},
                       ensure_ascii=False, indent=2), encoding="utf-8")
        print(f"  JSON：{args.json_out}")
    if failed:
        return 1
    if skipped and args.strict_skips:
        return 1
    return 3 if skipped else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
