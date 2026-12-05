"""三态判定层：问题、事件分与完整性错误折算成 PASS/REVIEW/REJECT。

- REJECT 只来自数据完整性；事件与物理证据冲突走 REVIEW（方案 §8.2/§8.3）。
- 判定入口是 `decision.decide`；本文件只做包声明，不导出符号。
"""

from __future__ import annotations
