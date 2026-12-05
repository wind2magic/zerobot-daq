"""报告层：QC 索引、单 episode 报告、HTML 与抽检报表的序列化。

- 旧 schema=1 报告字段与路径以方案 §11.2/§11.3 为准，由 `json_report` 写出。
- 新版 schema=2 多模态报告模型与逐流覆盖在 `mm_report`，由 `pipeline` 的 v2 入口使用。
- 本文件只做包声明；抽检报表在 `sampling_report`。
"""

from __future__ import annotations
