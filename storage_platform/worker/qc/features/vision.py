"""视觉特征（V 类证据，方案 §7.3/§7.2）。

末端–物体距离、物体跟随、物体位移都依赖外参（`calib/current.json`）与检测/跟踪。

- 外参不在数据内（§7.2）；缺标定时 V 类一律判不可用，不降级猜测。
- 本模块当前只给出可用性判定与占位，接入相机检测后在此实现。
"""

from __future__ import annotations

from typing import Any, Dict, List


def vision_features(v_frames: List[Dict[str, Any]], js_profile: Dict[str, Any]) -> Dict[str, Any]:
    """视觉特征；缺标定或缺检测器时恒返回不可用。

    Args:
        v_frames: 逐帧数据；本实现不读取，接入检测后使用。
        js_profile: 机器人档案，`calibration_present` 决定不可用原因。

    Returns:
        特征字典：`available` 恒为 False，`reason` 区分缺标定与缺检测器，
        三项距离/跟随字段为 None。
    """
    b_calib = bool(js_profile.get("calibration_present"))
    return {
        "available": False,
        "reason": "calibration_missing" if not b_calib else "detector_not_configured",
        "ee_object_distance": None,
        "object_follow": None,
        "object_displacement": None,
    }
