#!/usr/bin/env python3
"""只检查新增源码行中的评审编号；不为历史编号制造全仓改名。"""
from __future__ import annotations

import argparse
import re
import subprocess


def added_numbered_comments(str_diff: str) -> list[str]:
    v_bad = []
    str_path = ""
    for str_line in str_diff.splitlines():
        if str_line.startswith("+++ b/"):
            str_path = str_line[6:]
        elif str_line.startswith("+") and re.search(r"评审\s+(?:[A-Z]+\d|P[0-3][-－]\d)", str_line[1:]):
            v_bad.append(f"{str_path}: {str_line[1:]}")
    return v_bad


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--base", help="CI 比较基点；缺省检查 HEAD 之后的工作区改动")
    args = parser.parse_args()
    v_cmd = ["git", "diff", "--no-ext-diff", "--unified=0"]
    if args.base:
        v_cmd += [args.base, "HEAD"]
    else:
        v_cmd += ["HEAD"]
    v_cmd += ["--", "src/"]
    str_diff = subprocess.run(v_cmd, check=True, capture_output=True, text=True).stdout
    v_bad = added_numbered_comments(str_diff)
    for str_line in v_bad:
        print(str_line)
    return int(bool(v_bad))


if __name__ == "__main__":
    raise SystemExit(main())
