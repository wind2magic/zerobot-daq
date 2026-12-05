"""事件层规则：结构、时间、物理、语义、FSM 与完整性。

- 只处理已解析的事件与特征，不读数据集；阈值由 `qc_rule_version` 固定。
"""

from __future__ import annotations
