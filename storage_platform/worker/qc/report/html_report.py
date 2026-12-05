"""HTML 报告入口：复用 `json_report` 的渲染函数，不单独存放模板。

- 当前只渲染 episode 判定表；数值曲线未实现。
- 渲染结果是完整 HTML 文本，由调用方按 `qc/report.html` 写入 QC 包。
"""

from __future__ import annotations

from .json_report import render_html, write_html

__all__ = ["render_html", "write_html"]
