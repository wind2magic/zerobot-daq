"""自动化事件 QC 包入口。

QC 以 Worker 转换任务运行（转换器 `lerobot-event-qc`）：经公开 API 读取已发布的
LeRobot 派生包 raw 与标注 JSONL，产出独立的 QC 派生包。

- 覆盖方案 V2.1 §7–§8、§11.2–§11.4、§11.7 阶段 B。
- 源包只读：不推进源包版本，也不改写源包 raw 与标注。
- 依赖限定标准库加 numpy；LeRobot/pandas 只在真正读数据集时按需导入，
  `worker/tests/test_qc.py` 因此能在没有 LeRobot 的环境里覆盖规则与判定。
- 子包划分（§11.7）：io/ loader·schema；profile/ 机器人档案·信号映射·标定；
  sync/ 同步；features/ gripper·proprio·ee_motion·object_motion·vision；
  event_qc/ structure·temporal·physical·semantics·fsm·completeness；scoring/ 评分；
  decision/ 判定；report/ json_report·html_report；mm/ 新版 MM-* 规则；
  顶层 `config_contract` 负责配置契约 v1 的规范化摘要、冻结校验与字段访问；
  顶层 `evidence` 负责事件证据窗口与夹爪候选附件的文本、摘要与报告索引；
  顶层 `issues_chunk` 在问题集合超过阈值时写分块附件，报告只留 `issues_ref`。
"""

from __future__ import annotations

__all__ = ["pipeline"]
