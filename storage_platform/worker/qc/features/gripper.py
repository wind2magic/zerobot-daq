"""夹爪与力特征（G/F 类证据，方案 §7.3）。

- CR1 约定（§4.0）：`qpos = 1 - clamp(hand_feedback/1000,0,1)`、
  `action = 1 - clamp(grip,0,1)`；1 = 张开，0 = 闭合。
- 闭合平台明显 >0 即夹到物体，不需要视觉或标定，是 GRASP 的首选证据。
- 力传感器只在 `recorder-v0-force` 存在；缺失时按不可用重新归一化（§7.3），不得当 0 分。
"""

from __future__ import annotations

from typing import Any, Dict, List, Optional

import numpy as np

from ..profile.robot_profile import k_left_gripper, k_right_gripper


def gripper_series(v_frames: List[Dict[str, Any]], str_side: str) -> Optional[np.ndarray]:
    """取某侧夹爪开度序列。

    Args:
        v_frames: 逐帧记录。
        str_side: `left` 或 `right`；其余取值按右臂处理。

    Returns:
        float64 数组，取自 `observation.state` 的第 7 维（左）或第 15 维（右）。

    Note:
        任一帧缺该维、或列表为空时返回 None，表示不可用；不补 0、不截断。
    """
    n_index = k_left_gripper if str_side == "left" else k_right_gripper
    v_out: List[float] = []
    for js_row in v_frames:
        v_state = js_row.get("observation.state")
        if v_state is None or len(v_state) <= n_index:
            return None
        v_out.append(float(v_state[n_index]))
    return np.asarray(v_out, dtype=np.float64) if v_out else None


def gripper_action_series(v_frames: List[Dict[str, Any]], str_side: str) -> Optional[np.ndarray]:
    """取某侧夹爪指令序列（`action` 的第 7 / 15 维）。

    Args:
        v_frames: 逐帧记录。
        str_side: `left` 或 `right`；其余取值按右臂处理。

    Returns:
        float64 数组；任一帧缺该维或列表为空时返回 None。

    Note:
        与 `gripper_series` 分开取：采集端未回传夹爪反馈时 qpos 可能回落到最近的 action，
        两者不是同一列，混用会让开度序列自相矛盾。
    """
    n_index = k_left_gripper if str_side == "left" else k_right_gripper
    v_out: List[float] = []
    for js_row in v_frames:
        v_action = js_row.get("action")
        if v_action is None or len(v_action) <= n_index:
            return None
        v_out.append(float(v_action[n_index]))
    return np.asarray(v_out, dtype=np.float64) if v_out else None


def grasp_platform(qpos: np.ndarray, n_start: int, n_end: int,
                   f_empty_threshold: float = 0.05) -> Dict[str, Any]:
    """GRASP 证据：给出一段区间内夹爪开度的平台值。

    Args:
        qpos: 单侧开度序列，0 = 闭合、1 = 张开。
        n_start: 区间起点帧下标（含）。
        n_end: 区间终点帧下标（不含）。
        f_empty_threshold: 判定夹到物体的平台阈值；默认 0.05 对应空抓闭合值。

    Returns:
        `{available, min, max, closed_plateau, grasped, drop}`；区间为空时只有
        `{"available": False}`。

    Note:
        平台值取区间后半段的均值，即闭合完成后的保持值。CR1 下 0 是空抓全闭，夹到物体后
        停在明显 >0 的位置，因此 `grasped` 判的是平台值大于阈值。
    """
    if qpos is None or n_end <= n_start:
        return {"available": False}
    arr_seg = qpos[n_start:n_end]
    f_min = float(np.min(arr_seg))
    f_max = float(np.max(arr_seg))
    # 闭合平台取区间后半段的均值（闭合完成后保持的平台值）。
    n_mid = n_start + (n_end - n_start) // 2
    f_plateau = float(np.mean(qpos[n_mid:n_end])) if n_end > n_mid else f_min
    return {
        "available": True,
        "min": f_min,
        "max": f_max,
        "closed_plateau": f_plateau,
        "grasped": f_plateau > f_empty_threshold,
        "drop": f_max - f_min,
    }


def force_series(v_frames: List[Dict[str, Any]], str_field: str = "observation.force") -> Optional[np.ndarray]:
    """取逐帧六维力/力矩。

    Args:
        v_frames: 逐帧记录。
        str_field: 首选列名；内转把力写成 LeRobot 列 `observation.force`。

    Returns:
        `(帧数, 6)` 的 float64 数组；该版本无力传感器时返回 None。

    Note:
        回退按帧进行：某帧缺首选列时读旧字段 `force_sensor`，两种都没有才整列判不可用。
    """
    v_out: List[List[float]] = []
    for js_row in v_frames:
        v_val = js_row.get(str_field)
        if v_val is None:
            v_val = js_row.get("force_sensor")
        if v_val is None:
            return None
        v_out.append([float(x) for x in v_val])
    return np.asarray(v_out, dtype=np.float64) if v_out else None


def force_validity(v_frames: List[Dict[str, Any]]) -> Optional[np.ndarray]:
    """取逐帧力传感器偏置有效性标记。

    Args:
        v_frames: 逐帧记录。

    Returns:
        bool 数组；`force_sensor_bias_valid` 与 `observation.force_bias_valid` 都没有时
        返回 None。

    Note:
        标记为 False 的帧表示偏置未生效，力的绝对值不可直接比较；置位语义由物理检查使用。
    """
    v_out: List[bool] = []
    for js_row in v_frames:
        b = js_row.get("force_sensor_bias_valid", js_row.get("observation.force_bias_valid"))
        if b is None:
            return None
        v_out.append(bool(b))
    return np.asarray(v_out, dtype=bool) if v_out else None


def extract_gripper_features(v_frames: List[Dict[str, Any]]) -> Dict[str, Any]:
    """汇总 G/F 类证据：双侧夹爪开度与指令、力序列与有效性。

    Args:
        v_frames: 逐帧记录。

    Returns:
        `{left, right, force}`；每侧为 `{qpos, action}`，`force` 为
        `{series, validity, available}`。不可用的子项是 None 或 False，不填 0。
    """
    js_out: Dict[str, Any] = {}
    for str_side in ("left", "right"):
        js_out[str_side] = {
            "qpos": gripper_series(v_frames, str_side),
            "action": gripper_action_series(v_frames, str_side),
        }
    arr_force = force_series(v_frames)
    js_out["force"] = {"series": arr_force, "validity": force_validity(v_frames),
                       "available": arr_force is not None}
    return js_out
