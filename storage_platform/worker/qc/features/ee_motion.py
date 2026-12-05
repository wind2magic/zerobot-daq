"""末端运动特征入口（P 类证据，方案 §7.4），实现在 `proprio`。

- 末端位姿只能用采集端同一套 URDF 复算，本模块不自带运动学实现。
- URDF 或求解器缺失时沿用 `proprio` 的判定：P 类证据不可用，不返回 0 分。
"""

from __future__ import annotations

from typing import Any, Dict, List

from .proprio import ee_motion_features

__all__ = ["ee_motion_features", "extract_ee_features"]


def extract_ee_features(v_frames: List[Dict[str, Any]], js_profile: Dict[str, Any]) -> Dict[str, Any]:
    """按 profile 复算双侧末端位置与速度。

    Args:
        v_frames: 逐帧记录，需含 `observation.state`（16 维）。
        js_profile: robot profile；`ee.urdf_available` 为假时结果全部不可用。

    Returns:
        `proprio.ee_motion_features` 的原样结果：`{urdf_available, available, left, right}`，
        每侧含 `positions` / `speed`，不可用时为 None。

    Note:
        P 类证据只做复算与透传，是否计入 `S_event` 由物理一致性检查按可用类别决定。
    """
    return ee_motion_features(v_frames, js_profile)
