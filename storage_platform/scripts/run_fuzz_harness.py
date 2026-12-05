#!/usr/bin/env python3
"""驱动 sp-fuzz-harness：固定 corpus + 确定性变异，逐个目标跑并汇总退出码。

本机只有 g++（没有 clang/libFuzzer），所以 harness 里自带确定性变异驱动；
这个脚本负责按目标调度、注入 sanitizer 运行选项、给每次调用加超时（死循环会
被判定为失败而不是挂住 CI），最后输出报告。

示例：
    python3 scripts/run_fuzz_harness.py --binary build-fuzz/sp-fuzz-harness --seconds 20
    python3 scripts/run_fuzz_harness.py --build-dir build-fuzz --seeds-only
    python3 scripts/run_fuzz_harness.py --all --seconds 30 --iterations 100000

退出码：0 全部通过；1 有目标失败/超时/构建失败；2 用法错误。
"""

from __future__ import annotations

import argparse
import os
import subprocess
import sys
import time
from pathlib import Path

# sanitizer 运行期选项：ASan 泄漏/越界立即失败，UBSan 打印栈；都不吞错。
SANITIZER_ENV = {
    "ASAN_OPTIONS": "detect_leaks=1:abort_on_error=1:strict_string_checks=1:"
                    "detect_stack_use_after_return=1",
    "UBSAN_OPTIONS": "print_stacktrace=1:halt_on_error=1",
    "LSAN_OPTIONS": "exitcode=23",
}


def parse_args(argv: list[str]) -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        description="运行后端 fuzz/畸形输入 harness（固定 corpus + 确定性变异）")
    parser.add_argument("--binary", type=Path, default=None,
                        help="sp-fuzz-harness 可执行文件路径")
    parser.add_argument("--build-dir", type=Path, default=Path("build-fuzz"),
                        help="构建目录（默认 build-fuzz；用于定位/构建二进制）")
    parser.add_argument("--build", action="store_true",
                        help="运行前先 cmake --build <build-dir> --target sp-fuzz-harness")
    parser.add_argument("--target", action="append", default=[], metavar="NAME",
                        help="只跑指定目标（可重复）")
    parser.add_argument("--all", action="store_true", help="跑全部目标（默认）")
    parser.add_argument("--iterations", type=int, default=20000,
                        help="每个目标的变异次数上限（默认 20000）")
    parser.add_argument("--seconds", type=float, default=20.0,
                        help="每个目标的最长变异时间（默认 20 秒）")
    parser.add_argument("--seed", type=int, default=20261026, help="变异随机种子")
    parser.add_argument("--corpus-dir", type=Path, default=None,
                        help="corpus 根目录（默认用二进制内置路径）")
    parser.add_argument("--seeds-only", action="store_true",
                        help="只跑固定 corpus，不做变异")
    parser.add_argument("--timeout", type=float, default=900.0,
                        help="单次调用的硬超时秒数（默认 900，超时判定失败）")
    parser.add_argument("--quiet", action="store_true", help="只打印汇总")
    return parser.parse_args(argv)


def fail(str_message: str) -> int:
    print(f"[fuzz-runner] 错误: {str_message}", file=sys.stderr)
    return 2


def resolve_binary(args: argparse.Namespace) -> Path:
    if args.binary is not None:
        return args.binary
    return args.build_dir / "sp-fuzz-harness"


def build_harness(args: argparse.Namespace, binary: Path) -> bool:
    cmd = ["cmake", "--build", str(args.build_dir), "--target", "sp-fuzz-harness", "-j"]
    print(f"[fuzz-runner] 构建: {' '.join(cmd)}", flush=True)
    res = subprocess.run(cmd, capture_output=True, text=True)
    if res.returncode != 0:
        print(res.stdout, file=sys.stderr)
        print(res.stderr, file=sys.stderr)
        return False
    target = binary if binary.exists() else args.build_dir / "sp-fuzz-harness"
    print(f"[fuzz-runner] 构建完成: {target}", flush=True)
    return True


def list_targets(binary: Path, env: dict[str, str], str_timeout: float) -> list[tuple[str, str]]:
    res = subprocess.run([str(binary), "--list-targets"], capture_output=True, text=True,
                         env=env, timeout=str_timeout)
    if res.returncode != 0:
        raise RuntimeError(f"--list-targets 失败（exit {res.returncode}）: {res.stderr}")
    targets: list[tuple[str, str]] = []
    for line in res.stdout.splitlines():
        parts = line.split(None, 1)
        if len(parts) == 2:
            targets.append((parts[0], parts[1]))
    return targets


def main(argv: list[str]) -> int:
    args = parse_args(argv)
    binary = resolve_binary(args)
    if not binary.is_file():
        if args.build:
            if not build_harness(args, binary):
                return 1
            binary = args.binary or (args.build_dir / "sp-fuzz-harness")
        if not binary.is_file():
            return fail(f"找不到 harness 可执行文件: {binary}（先构建或用 --build）")

    env = dict(os.environ)
    env.update(SANITIZER_ENV)

    try:
        all_targets = list_targets(binary, env, args.timeout)
    except (RuntimeError, subprocess.TimeoutExpired) as error:
        print(f"[fuzz-runner] 错误: {error}", file=sys.stderr)
        return 1
    if not all_targets:
        return fail("harness 没有报告任何目标")

    known = {name for name, _ in all_targets}
    if args.target and not args.all:
        unknown = sorted(set(args.target) - known)
        if unknown:
            return fail(f"未知目标: {', '.join(unknown)}（可用: {', '.join(sorted(known))}）")
        selected = [(name, desc) for name, desc in all_targets if name in set(args.target)]
    else:
        selected = all_targets

    print(f"[fuzz-runner] 二进制: {binary}")
    print(f"[fuzz-runner] 目标: {', '.join(name for name, _ in selected)}")
    print(f"[fuzz-runner] 参数: iterations={args.iterations} seconds={args.seconds} "
          f"seed={args.seed} seeds_only={args.seeds_only}")
    print(f"[fuzz-runner] sanitizer 环境: {SANITIZER_ENV['ASAN_OPTIONS']}")
    print()

    results: list[tuple[str, int, float, str]] = []
    for name, _desc in selected:
        cmd = [str(binary), "--target", name,
               "--iterations", str(args.iterations),
               "--seconds", str(args.seconds),
               "--seed", str(args.seed)]
        if args.corpus_dir is not None:
            cmd += ["--corpus", str(args.corpus_dir)]
        if args.seeds_only:
            cmd += ["--seeds-only"]
        if not args.quiet:
            print(f"[fuzz-runner] {' '.join(cmd)}", flush=True)
        time_begin = time.monotonic()
        try:
            res = subprocess.run(cmd, capture_output=True, text=True, env=env,
                                 timeout=args.timeout)
            code = res.returncode
            output = (res.stdout + res.stderr).strip()
        except subprocess.TimeoutExpired:
            code = 124
            output = f"超时（{args.timeout}s）——疑似死循环"
        elapsed = time.monotonic() - time_begin
        results.append((name, code, elapsed, output))
        if output and not args.quiet:
            for line in output.splitlines():
                print(f"    {line}")
        print(f"[fuzz-runner] {name}: exit={code} elapsed={elapsed:.1f}s", flush=True)

    print()
    print("=== fuzz harness 汇总 ===")
    n_failed = 0
    for name, code, elapsed, _output in results:
        status = "PASS" if code == 0 else "FAIL"
        if code != 0:
            n_failed += 1
        print(f"  {name:<16} {status:<4} exit={code:<3} elapsed={elapsed:6.1f}s")
    print(f"  合计: {len(results) - n_failed}/{len(results)} 通过")
    if n_failed:
        print("RESULT: FAIL")
        return 1
    print("RESULT: PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
