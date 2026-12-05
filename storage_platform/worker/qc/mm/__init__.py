"""新版多模态 QC 的 MM-* 规则实现（实施计划 §6）。

本包只放纯函数：输入是已加载的实测数据或已下载的输入文件，不联网、不写报告。
- `time_axis`：MM-T01/T02 时间轴有效性与连续性。
- `camera`：MM-C01..C04 相机解码、重复画面与极暗/极亮检查。
- `event` / `joint_gripper`：事件与关节/夹爪规则。
未实现的 MM 规则由报告 `limitations` 标注，不冒充已检查。
"""

from __future__ import annotations

__all__ = ["camera", "event", "joint_gripper", "time_axis"]
