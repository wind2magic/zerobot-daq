#!/usr/bin/env python3
"""bundle 体积预算门禁：入口（entry / index）chunk 未压缩字节不得超过预算。

为什么需要它：Vite 默认把首次渲染要执行的全部模块打进一个入口 chunk，体积增长没有人
复核。整改文档（P1-9 ④）要求「bundle 预算断言（index chunk ≤300KB 或分包后按 entry）」，
判据取自评审实测的 290,473 B 单 chunk——超过 300 KiB 就是这个数值继续上涨的信号。

口径与边界：
- 只量**入口**：`index.html` 里 `<script src>` 引用的 JS（`<link rel="modulepreload">`
  是懒加载分包，不计入，代码分割（P1-10）正是指望它们变小）；
  `index.html` 缺失或没有 script 时退回按文件名匹配 `index-*.js`。
- 量**未压缩**字节（文件大小），不是 gzip/brotli 后的大小：CI 与本地对同一产物用同一
  口径，不依赖压缩实现版本。
- 预算是一条硬上限，不是目标。超限即非零退出并打印实际大小与超出量。

判别性自测（造超限产物必须失败，不需要真实构建）：

    mkdir -p /tmp/budget-negative/assets
    head -c 400000 /dev/zero > /tmp/budget-negative/assets/index-deadbeef.js
    python3 scripts/check_bundle_budget.py --root /tmp/budget-negative --limit-bytes 307200
    # 退出码 1，打印 400000 B 与超出量

    python3 scripts/check_bundle_budget.py --root web/dist              # 真实产物：按 300 KiB 判定
    python3 scripts/check_bundle_budget.py --root web/dist --limit-bytes 1000   # 同样必须失败

退出码：0＝预算内；1＝超预算；2＝用法/环境错误（产物缺失、找不到入口）。
"""

from __future__ import annotations

import argparse
import re
import sys
from pathlib import Path

k_default_limit_bytes = 300 * 1024  # 300 KiB = 307,200 B（P1-9 ④）
k_repo_root = Path(__file__).resolve().parents[1]


def _resolve_asset_dir(path_root: Path) -> Path | None:
    """产物目录可能是 dist/（含 assets/）或是 assets/ 本身。"""
    path_assets = path_root / "assets"
    if path_assets.is_dir():
        return path_assets
    if path_root.is_dir():
        return path_root
    return None


def _entries_from_html(path_html: Path) -> list[Path]:
    """`index.html` 的 `<script src>` 才是首屏要执行的入口 JS；modulepreload 不算。"""
    str_html = path_html.read_text(encoding="utf-8", errors="replace")
    v_out: list[Path] = []
    for m in re.finditer(r"<script\b[^>]*\bsrc\s*=\s*[\"']([^\"']+)[\"']", str_html, re.I):
        str_src = m.group(1)
        if not str_src.endswith(".js"):
            continue
        # 构建产物用相对路径（/assets/... 或 ./assets/...），去掉前导 / 后按 dist 根解析。
        path_js = (path_html.parent / str_src.lstrip("/")).resolve()
        v_out.append(path_js)
    return v_out


def _human(n_bytes: int) -> str:
    return f"{n_bytes} B（{n_bytes / 1024:.1f} KiB）"


def _err(str_msg: str) -> None:
    """错误写 stderr；先 flush stdout，重定向到日志时行序才与执行顺序一致。"""
    sys.stdout.flush()
    print(str_msg, file=sys.stderr)


def main(v_argv: list[str]) -> int:
    parser = argparse.ArgumentParser(
        description="入口 chunk 未压缩字节预算门禁（P1-9 ④）")
    parser.add_argument(
        "--root", default=str(k_repo_root / "web" / "dist"),
        help="构建产物目录（含 assets/ 或直接是 assets/）；默认 web/dist")
    parser.add_argument(
        "--limit-bytes", type=int, default=k_default_limit_bytes,
        help=f"单个入口 chunk 的未压缩字节上限（默认 {k_default_limit_bytes}，即 300 KiB）")
    js_args = parser.parse_args(v_argv[1:])

    if js_args.limit_bytes <= 0:
        _err(f"错误：--limit-bytes 必须为正数，实际 {js_args.limit_bytes}")
        return 2

    path_root = Path(js_args.root).resolve()
    path_assets = _resolve_asset_dir(path_root)
    if path_assets is None:
        _err(f"错误：产物目录不存在：{path_root}（先跑 cd web && npm run build）")
        return 2

    path_html = path_root / "index.html"
    v_entry: list[tuple[Path, str]] = []
    if path_html.is_file():
        for path_js in _entries_from_html(path_html):
            if path_js.is_file():
                v_entry.append((path_js, "index.html"))
    if not v_entry:
        # 退回文件名口径：Vite 的入口 chunk 名为 index-<hash>.js。
        for path_js in sorted(path_assets.glob("index-*.js")):
            v_entry.append((path_js, "index-*.js"))

    # 同一文件可能被两种口径同时命中，按路径去重。
    map_entry: dict[Path, str] = {}
    for path_js, str_src in v_entry:
        map_entry.setdefault(path_js, str_src)

    if not map_entry:
        _err(f"错误：{path_assets} 下找不到入口 chunk（index.html 无 script、"
             f"也没有 index-*.js）")
        return 2

    v_all_js = sorted(path_assets.glob("*.js"))
    print(f"bundle 预算：入口 chunk ≤ {_human(js_args.limit_bytes)}（未压缩字节）；"
          f"产物 {path_assets}")
    print(f"  入口 {len(map_entry)} 个 / assets 下 JS chunk {len(v_all_js)} 个")

    n_over = 0
    for path_js in sorted(map_entry):
        n_size = path_js.stat().st_size
        str_name = path_js.relative_to(path_assets).as_posix()
        n_pct = n_size * 100.0 / js_args.limit_bytes
        if n_size > js_args.limit_bytes:
            n_over += 1
            _err(f"  超限 {str_name}：{_human(n_size)}，超出 "
                 f"{_human(n_size - js_args.limit_bytes)}（{n_pct:.1f}% 预算）"
                 f"  [{map_entry[path_js]}]")
        else:
            print(f"  OK   {str_name}：{_human(n_size)}，占预算 {n_pct:.1f}%"
                  f"  [{map_entry[path_js]}]")

    # 非入口 chunk 只报告不判定：它们随代码分割（P1-10）变化，不属于本条判据。
    if v_all_js:
        path_largest = max(v_all_js, key=lambda p: p.stat().st_size)
        if path_largest not in map_entry:
            print(f"  参考：最大非入口 chunk {path_largest.name}："
                  f"{_human(path_largest.stat().st_size)}")

    if n_over > 0:
        _err(f"失败：{n_over} 个入口 chunk 超出预算 {_human(js_args.limit_bytes)}"
             "（P1-9 ④；先做代码分割/瘦身，不要直接放宽预算）")
        return 1
    print(f"通过：{len(map_entry)} 个入口 chunk 均在预算内")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
