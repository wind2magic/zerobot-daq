"""物体运动特征（V 类证据，方案 §7.3/§7.4）。

物体位姿来源优先级：仿真/动捕真值 → 相机检测加跟踪（需外参）→ 无。

- 采集端不提供外参与物体真值（§15.2 第 5 项），该类证据当前一律不可用。
- 不可用不等于 0 分：该事件按其余可用类别重新归一化（§7.3）。
- 接入检测/跟踪后在本模块实现，判定口径不变。
"""

from __future__ import annotations

from typing import Any, Dict, List


def object_motion_features(v_frames: List[Dict[str, Any]], js_profile: Dict[str, Any]) -> Dict[str, Any]:
    """物体运动特征；无外参且无物体真值时恒返回不可用。

    Args:
        v_frames: 逐帧数据；本实现不读取，接入检测/跟踪后使用。
        js_profile: 机器人档案，`calibration_present` 决定不可用原因。

    Returns:
        特征字典：`available` 恒为 False，`reason` 区分缺标定与缺检测器，
        `positions` 与 `displacement` 为 None。

    Note:
        V 类不可用时由上层重新归一化权重，调用方不得把 None 当 0 分。
    """
    b_calib = bool(js_profile.get("calibration_present"))
    return {
        "available": False,  # 无物体真值；接入检测+外参后才可用
        "reason": "no_object_ground_truth_and_no_calibration" if not b_calib
                  else "detector_not_configured",
        "positions": None,
        "displacement": None,
    }
