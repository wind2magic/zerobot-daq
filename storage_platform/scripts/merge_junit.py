#!/usr/bin/env python3
"""把多个 pytest junit 分片合并成单份，供 scripts/check_pytest_skips.py 使用。

并行跑用例时每个分片各写一个 junit；跳过预算检查器只吃单份文件，因此需要合并。
合并不是文本拼接：以 <testsuites> 为根逐个挂载分片的 <testsuite>，保留每条 <testcase>
的 file/classname/name 与 <skipped>/<failure> 子树——检查器按这些字段做基线比对。
"""

from __future__ import annotations

import sys
import xml.etree.ElementTree as ET
from pathlib import Path


def main(argv: list[str]) -> int:
    if len(argv) < 3:
        print("用法: merge_junit.py <输出文件> <分片1.xml> [分片2.xml ...]", file=sys.stderr)
        return 2
    path_out = Path(argv[1])
    v_in = [Path(x) for x in argv[2:]]
    root = ET.Element("testsuites")
    n_tests = 0
    n_fail = 0
    n_skip = 0
    for path_xml in v_in:
        if not path_xml.exists():
            # 缺分片必须报错：静默跳过会让"少跑一批用例"看起来像通过。
            print(f"错误：分片不存在 {path_xml}", file=sys.stderr)
            return 3
        tree = ET.parse(path_xml)
        elem_root = tree.getroot()
        v_suites = [elem_root] if elem_root.tag == "testsuite" else list(elem_root.findall("testsuite"))
        for suite in v_suites:
            root.append(suite)
            for case in suite.iter("testcase"):
                n_tests += 1
                if case.find("failure") is not None or case.find("error") is not None:
                    n_fail += 1
                if case.find("skipped") is not None:
                    n_skip += 1
    ET.ElementTree(root).write(path_out, encoding="utf-8", xml_declaration=True)
    print(f"合并 {len(v_in)} 个分片 -> {path_out}：用例 {n_tests}，失败 {n_fail}，跳过 {n_skip}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv))
