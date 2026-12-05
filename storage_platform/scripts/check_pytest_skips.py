#!/usr/bin/env python3
"""CI 跳过预算门禁：只允许基线内已知的 skip。

`docs/release-acceptance.md` 要求“必需测试无非预期 skip”。pytest 的 `-q` 只显示
计数，本脚本读取 `--junitxml` 的机器可读结果，把每条 skip 的 `文件::用例名` 与
`python/tests/skip_baseline.txt` 比对：

- 出现基线外的 skip → 非零退出（新增未预期 skip 让 CI 红）；
- 基线条目本次未跳过 → 仅警告（环境差异可能导致条目不出现，不阻塞合入）。

基线文件一行一个 key，`#` 开头为注释。
"""

from __future__ import annotations

import sys
import xml.etree.ElementTree as ET
from pathlib import Path


def _key(testcase: ET.Element) -> str:
    str_file = (testcase.get("file") or testcase.get("classname") or "").replace("\\", "/")
    if str_file.startswith("./"):
        str_file = str_file[2:]
    str_name = testcase.get("name") or ""
    return f"{str_file}::{str_name}"


def _read_baseline(path_baseline: Path) -> set[str]:
    if not path_baseline.is_file():
        return set()
    set_out: set[str] = set()
    for str_line in path_baseline.read_text(encoding="utf-8").splitlines():
        str_line = str_line.strip()
        if not str_line or str_line.startswith("#"):
            continue
        set_out.add(str_line)
    return set_out


def main(v_argv: list[str]) -> int:
    if len(v_argv) != 3:
        print("用法: check_pytest_skips.py <junit.xml> <baseline.txt>", file=sys.stderr)
        return 2
    path_xml = Path(v_argv[1])
    path_baseline = Path(v_argv[2])
    if not path_xml.is_file():
        print(f"错误：JUnit 报告不存在：{path_xml}", file=sys.stderr)
        return 2

    set_baseline = _read_baseline(path_baseline)
    set_actual: set[str] = set()
    map_reason: dict[str, str] = {}
    for testcase in ET.parse(path_xml).iter("testcase"):
        opt_skip = testcase.find("skipped")
        if opt_skip is None:
            continue
        str_message = (opt_skip.get("message") or "").strip()
        # 收集阶段的伪 skip（__init__.py 无测试）不是用例跳过，不纳入预算。
        if str_message == "collection skipped":
            continue
        # 模块级故障注入 gate：主 pytest 运行按设计不设置 SP_FAILPOINT_TEST，
        # 该模块单独在 build-fp 作业中执行（见 .github/workflows/ci.yml）。
        if "SP_FAILPOINT_TEST" in str_message:
            continue
        str_key = _key(testcase)
        set_actual.add(str_key)
        map_reason[str_key] = str_message

    v_unexpected = sorted(set_actual - set_baseline)
    v_stale = sorted(set_baseline - set_actual)

    print(f"跳过用例：{len(set_actual)}（基线 {len(set_baseline)}）")
    for str_key in sorted(set_actual):
        print(f"  SKIP {str_key}: {map_reason.get(str_key, '')}")
    if v_stale:
        print("警告：基线中以下条目本次未跳过（环境差异或已修复，可清理）：")
        for str_key in v_stale:
            print(f"  STALE {str_key}")
    if v_unexpected:
        print("错误：出现未列入基线的 skip：", file=sys.stderr)
        for str_key in v_unexpected:
            print(f"  UNEXPECTED {str_key}: {map_reason.get(str_key, '')}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
