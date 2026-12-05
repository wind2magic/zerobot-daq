"""本体与末端运动特征（P 类证据，方案 §7.3/§7.4）。

- HDF5 里只有 16 维关节，没有末端位姿（§7.2）；末端量必须用采集端同一套 URDF 与同一
  frame（`L_ee`/`R_ee` = wrists + 0.15 m 工具偏置）复算。
- URDF 不在数据内，也可能不在 QC 主机上：缺失时 P 类证据判不可用（§7.3），不退化为用
  关节角冒充末端位姿。
- 缺失统一用 None 表达；调用方按可用类别重新归一化，G 类证据不受影响。
"""

from __future__ import annotations

import importlib.util
from typing import Any, Dict, List, Optional

import numpy as np

from ..profile.robot_profile import k_left_arm, k_right_arm


def joint_series(v_frames: List[Dict[str, Any]], str_side: str) -> Optional[np.ndarray]:
    """取某侧 7 个关节的位置序列。

    Args:
        v_frames: 逐帧记录。
        str_side: `left` 或 `right`；其余取值按右臂处理。

    Returns:
        `(帧数, 7)` 的 float64 数组，取自 `observation.state` 的 `[0,7)`（左）或
        `[8,15)`（右）。

    Note:
        任一帧的 state 短于该侧上界即整列返回 None，不做部分帧截断。
    """
    n_lo, n_hi = k_left_arm if str_side == "left" else k_right_arm
    v_out: List[List[float]] = []
    for js_row in v_frames:
        v_state = js_row.get("observation.state")
        if v_state is None or len(v_state) < n_hi:
            return None
        v_out.append([float(x) for x in v_state[n_lo:n_hi]])
    return np.asarray(v_out, dtype=np.float64) if v_out else None


def ee_pose_available(js_profile: Dict[str, Any]) -> bool:
    """profile 是否声明末端位姿可用。

    Args:
        js_profile: robot profile。

    Returns:
        `ee.urdf_available` 为真时为 True；缺 profile、缺该键或值为假时为 False。
    """
    return bool((js_profile.get("ee") or {}).get("urdf_available"))


# 末端位姿（URDF 正向运动学）求解器尚未接入，本环境一律按不可用处理：P 类证据不计入
# 独立证据类别。接入同源 URDF/frame/工具偏置复算后置 True。
k_proprio_scorer_available = False


def ee_trajectory(v_frames: List[Dict[str, Any]], str_side: str,
                  js_profile: Dict[str, Any]) -> Optional[np.ndarray]:
    """复算某侧末端位置轨迹；本环境缺求解器，恒返回 None。

    Args:
        v_frames: 逐帧记录。
        str_side: `left` 或 `right`。
        js_profile: robot profile，需 `ee.urdf_available` 为真。

    Returns:
        可用时是 `(帧数, 3)` 的位置数组；URDF 缺失、关节序列缺失或未装 pinocchio 时
        返回 None，调用方按 P 类不可用重新归一化（§7.3）。

    Note:
        三种缺失都返回 None 而不降级成关节角：用关节角冒充末端会让物理一致性判定
        建立在错的数据上。
    """
    if not ee_pose_available(js_profile):
        return None
    v_joints = joint_series(v_frames, str_side)
    if v_joints is None:
        return None
    # 正向运动学需要 pinocchio + 采集端同源 URDF；缺失时不静默降级。
    if importlib.util.find_spec("pinocchio") is None:
        return None
    return None  # 求解实现待接入采集端模型（阶段 D）；当前按不可用处理。


def ee_motion_features(v_frames: List[Dict[str, Any]], js_profile: Dict[str, Any]) -> Dict[str, Any]:
    """汇总末端运动：双侧位置轨迹与逐帧位移范数。

    Args:
        v_frames: 逐帧记录。
        js_profile: robot profile。

    Returns:
        `{urdf_available, available, left, right}`；每侧 `{available, positions, speed}`，
        不可用时 `positions` 与 `speed` 为 None。

    Note:
        `speed` 是相邻帧位置差的 L2 范数，单位是米/帧，未除以采样间隔；换算成 m/s 由
        使用方按 fps 处理。帧数少于 2 时该侧判不可用。
    """
    js_out: Dict[str, Any] = {"urdf_available": ee_pose_available(js_profile),
                              "available": False}
    for str_side in ("left", "right"):
        arr = ee_trajectory(v_frames, str_side, js_profile)
        if arr is None or arr.shape[0] < 2:
            js_out[str_side] = {"available": False, "positions": None, "speed": None}
            continue
        v_speed = np.linalg.norm(np.diff(arr, axis=0), axis=1)
        js_out[str_side] = {"available": True, "positions": arr, "speed": v_speed}
        js_out["available"] = True
    return js_out


def joint_motion_features(v_frames: List[Dict[str, Any]]) -> Dict[str, Any]:
    """汇总关节自身运动；无 URDF 时仍可用。

    Args:
        v_frames: 逐帧记录。

    Returns:
        `{left, right}`，每侧 `{available, speed}`；不可用时只有 `{"available": False}`。

    Note:
        `speed` 是关节角相邻帧差的 L2 范数，单位是弧度/帧，未除以采样间隔。它是
        “本体在动”的代理，不是末端量，只用于边界时段的运动确认。
    """
    js_out: Dict[str, Any] = {}
    for str_side in ("left", "right"):
        v_joints = joint_series(v_frames, str_side)
        if v_joints is None or v_joints.shape[0] < 2:
            js_out[str_side] = {"available": False}
            continue
        v_norm = np.linalg.norm(np.diff(v_joints, axis=0), axis=1)
        js_out[str_side] = {"available": True, "speed": v_norm}
    return js_out
