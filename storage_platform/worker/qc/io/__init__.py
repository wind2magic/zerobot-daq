"""QC 输入层：LeRobot raw 与标注 JSONL 的定位、帧边界解析与流式加载。

- 输入不可用一律抛 QcInputError，不返回部分结果。
"""

from __future__ import annotations
