#!/usr/bin/env python3
"""并行测试入口的收集辅助。

为什么单独一个过程：主脚本原先从 `pytest --collect-only -q` 的人类可读输出里 `grep` 出
`.py`，两个后果——收集失败（导入错误等，pytest 退出码 2/4）被完全丢弃；模块级 skip 的
文件（如 `test_failpoints.py` 在普通构建下 `pytest.skip(..., allow_module_level=True)`）
**根本不出现在输出里**，于是被静默排除、从未运行。本辅助用机器可读前缀（`SPPFILE`/
`SPSKIP`/`SPNODES`）输出唯一文件清单与节点数，供主脚本显式校验，不再从 traceback /
自然语言文本里猜文件名。

用法：`python3 scripts/_pytest_collect.py <root> [<root> ...]`
退出码：与 pytest 收集一致（0 成功；2 收集错误；4 用法错误；5 无测试）。调用方必须先
校验退出码，非 0 一律判收集失败。
"""

from __future__ import annotations

import glob
import os
import sys

import pytest


class _ManifestCollector:
    def __init__(self) -> None:
        self.file_nodes: dict[str, int] = {}
        self.u64_nodes = 0

    def pytest_collection_finish(self, session) -> None:
        for item in session.items:
            # pytest 7.x 同时提供 item.path（pathlib）与已弃用的 item.fspath。
            obj_path = getattr(item, "path", None)
            str_file = str(obj_path) if obj_path is not None else str(item.fspath)
            # 统一成"相对当前工作目录"的形式，与下方 glob 的产出可比对（item.path 常为绝对）。
            str_file = os.path.relpath(str_file)
            self.file_nodes[str_file] = self.file_nodes.get(str_file, 0) + 1
            self.u64_nodes += 1


def main(v_argv: list[str]) -> int:
    v_roots = v_argv[1:]
    if not v_roots:
        print("用法: _pytest_collect.py <root> [<root> ...]", file=sys.stderr)
        return 4

    collector = _ManifestCollector()
    # pytest 自身的收集摘要会写到 stdout，会污染本脚本的机器可读流；临时把它挪到 stderr。
    opt_saved = sys.stdout
    try:
        sys.stdout = sys.stderr
        n_code = pytest.main(
            [*v_roots, "--collect-only", "-q", "-p", "no:cacheprovider"],
            plugins=[collector],
        )
    finally:
        sys.stdout = opt_saved
    # 收集失败时不打印（可能不完整的）清单，交由主脚本按退出码判失败。
    if n_code != 0:
        return int(n_code)

    for str_file in sorted(collector.file_nodes):
        # SPPFILE<TAB>文件<TAB>节点数
        print(f"SPPFILE\t{str_file}\t{collector.file_nodes[str_file]}")

    # 磁盘上存在、但未贡献任何节点的 test_*.py：模块级 skip 或空文件。显式列出，供主脚本
    # 统计与展示，绝不静默丢弃。
    v_seen = set(collector.file_nodes)
    for str_root in v_roots:
        for str_path in sorted(glob.glob(os.path.join(str_root, "**", "test_*.py"), recursive=True)):
            if str_path not in v_seen:
                print(f"SPSKIP\t{str_path}")

    print(f"SPNODES\t{collector.u64_nodes}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv))
