"""robot profile 注册表：把采集端事实固化为版本化 profile（方案 §7.2）。

- profile 必须从采集代码派生，禁止按列名猜测（§7.2）：信号映射（16 维顺序）、夹爪
  CR1 语义、力/力矩传感器、末端位姿（URDF 与 `L_ee`/`R_ee`）、同步偏移、采样周期、
  相机身份都在本模块固化。
- 采集端权威来源：`~/yc/deep-robotics-teleoperate`（record 分支）的
  `teleoperation_state.hpp`（16 维与夹爪映射）与 `dr2_arm_ik.cpp`（URDF/末端 frame）。
- profile 随 `robot_profile_version` 版本化；与采集器版本不匹配时内转直接拒绝（§7.2），
  不做尽力解释。
- 末端位姿（P 类证据）依赖采集端同一套 URDF：默认
  `deep_robotics_model/DR02/urdf/pro/DR02-pro.urdf`，可被 `DR02_PRO_TELEOP_URDF` 覆盖。
  该文件不在数据内，也不保证在 QC 主机上；缺失时 P 类证据判不可用（§7.3）而不是 0 分，
  也不用关节角凑末端位姿。
"""

from __future__ import annotations

import os
from pathlib import Path
from typing import Any, Dict, Optional

# 16 维状态/动作顺序（权威，§4.0）。
k_state_dim = 16
k_left_arm = (0, 7)          # [0, 7) 左臂 7 关节
k_left_gripper = 7           # 左夹爪
k_right_arm = (8, 15)        # [8, 15) 右臂 7 关节
k_right_gripper = 15         # 右夹爪

# 夹爪 CR1 约定（§4.0）：归一化 0–1，1 = 张开；qpos = 1 - clamp(hand_feedback/1000,0,1)。
k_gripper_feedback_scale = 1000.0

# 同步窗与采样周期（§4.0/§7.2）。
k_sync_tolerance_ms = 20.0
k_camera_stall_ms = 2000.0
k_default_fps = 30.0

# 末端 frame 与工具偏置（§7.2）。
k_ee_frame_left = "L_ee"
k_ee_frame_right = "R_ee"
k_ee_tool_offset_m = 0.15
k_urdf_default_rel = "deep_robotics_model/DR02/urdf/pro/DR02-pro.urdf"
k_urdf_env = "DR02_PRO_TELEOP_URDF"

# 相机身份（采集代码内硬编码，§7.2）：相机名 → 序列号/位置。标定按序列号绑定。
k_camera_identity: Dict[str, Dict[str, str]] = {
    "cam_d435": {"serial": "d435_head", "mount": "head"},
    "cam_d405_left": {"serial": "d405_left_wrist", "mount": "left_wrist"},
    "cam_d405_right": {"serial": "d405_right_wrist", "mount": "right_wrist"},
}

k_robot_profile_version = "robot02_v3"


class QcProfileError(RuntimeError):
    """profile 与采集器版本不匹配或版本未登记：QC 任务创建前拒绝（§7.0/§7.2）。"""


def _signal_map() -> Dict[str, Any]:
    """16 维 state/action 的列语义（§4.0）：左右臂区间、夹爪下标与未纳入的部位。"""
    return {
        "state_dim": k_state_dim,
        "left_arm": list(k_left_arm),
        "left_gripper_index": k_left_gripper,
        "right_arm": list(k_right_arm),
        "right_gripper_index": k_right_gripper,
        # 颈/腰/腿不写入本数据协议。
        "excluded": ["neck", "waist", "legs"],
        "qpos_meaning": "joint_position_measured",
        "action_meaning": "published_filtered_position_target",
    }


def _gripper_semantics() -> Dict[str, Any]:
    """夹爪 CR1 语义（§4.0）：0 闭 1 开、公式、反馈缺失时的回落与空抓闭合值。"""
    return {
        "convention": "CR1",
        "range": [0.0, 1.0],
        "qpos_formula": "1 - clamp(hand_feedback/1000, 0, 1)",
        "action_formula": "1 - clamp(grip, 0, 1)",
        "open_value": 1.0,
        "closed_value": 0.0,
        # 未收到夹爪反馈时 qpos 暂用最近的 action（§4.0）。
        "qpos_fallback": "nearest_action",
        # 空抓闭合值接近 0；闭合平台明显 >0 即夹到物体（§7.3，不需视觉/标定）。
        "empty_grasp_closed_value": 0.0,
    }


def _force_semantics(has_force: bool) -> Dict[str, Any]:
    """力传感器语义：有该版本时为 6 维 100 Hz，否则字段置 None / 0。"""
    return {
        "present": has_force,
        "rate_hz": 100.0 if has_force else None,
        "dims": 6 if has_force else 0,
        "datasets": (["force_sensor_100hz/raw", "force_sensor_100hz/data",
                      "force_sensor_100hz/bias", "force_sensor_100hz/bias_valid",
                      "force_sensor_100hz/time_ms"] if has_force else []),
        "time_field_ms": "force_sensor_time_ms" if has_force else None,
        "age_field_ms": "force_sensor_age_ms" if has_force else None,
        "bias_valid_field": "force_sensor_bias_valid" if has_force else None,
    }


def resolve_urdf() -> Optional[str]:
    """解析采集端 URDF 路径。

    Returns:
        URDF 的绝对路径；环境变量覆盖的文件不存在、或默认位置没有文件时返回 None。

    Note:
        没找到不抛错：末端位姿 P 类证据在特征提取处按不可用处理（§7.3），其它证据类别
        照常可用。环境变量一旦设置就不再回落到默认路径。
    """
    str_env = os.environ.get(k_urdf_env, "").strip()
    if str_env:
        return str_env if Path(str_env).is_file() else None
    # 采集仓库默认位置（不在本机也不影响其他证据类别）。
    str_default = f"/home/{os.environ.get('USER', 'user')}/yc/deep-robotics-teleoperate/{k_urdf_default_rel}"
    return str_default if Path(str_default).is_file() else None


def build_robot_profile(str_recorder_profile: str,
                        js_report: Optional[Dict[str, Any]] = None) -> Dict[str, Any]:
    """按采集器版本派生 robot profile（§7.2）。

    Args:
        str_recorder_profile: 采集器版本名，取值见下；`contract-v1` 与
            `data-contract-v1` 按别名归一为 `recorder-v0-contract-v1`。
        js_report: 内转转换报告；读 `provenance` 里的 `recorder_profile` 与 `fps`。

    Returns:
        可写入 `qc/index.json` 的 profile 字典。

    Raises:
        QcProfileError: 版本未登记，或与转换报告声明的 `recorder_profile` 不一致。

    Note:
        收录版本：`recorder-v0`（无力传感器，时间轴已对齐）、`recorder-v0-force`、
        `recorder-v0-contract-v1`。别名必须归一：不归一会让新契约的正常产物被 QC 拒掉。
        禁止按列名猜测版本，版本表与内转注册表同源。`fps` 缺失时按 30 回落。
    """
    js_report = js_report or {}
    js_prov = js_report.get("provenance") or {}
    map_profile_aliases = {"contract-v1": "recorder-v0-contract-v1",
                           "data-contract-v1": "recorder-v0-contract-v1"}
    str_received = str(str_recorder_profile or "").strip()
    str_recorder_profile = map_profile_aliases.get(str_received, str_received)
    str_declared = str(js_prov.get("recorder_profile") or "").strip()
    str_declared = map_profile_aliases.get(str_declared, str_declared)
    if str_declared and str_declared != str_recorder_profile:
        raise QcProfileError(
            f"profile 与转换报告不一致：报告声明 {str_declared}，QC 收到 {str_recorder_profile}")

    if str_recorder_profile == "recorder-v0":
        b_force, b_align = False, True
    elif str_recorder_profile == "recorder-v0-force":
        b_force, b_align = True, False
    elif str_recorder_profile == "recorder-v0-contract-v1":
        b_force, b_align = True, True
    else:
        raise QcProfileError(f"未登记的采集器版本：{str_recorder_profile}")

    str_urdf = resolve_urdf()
    f_fps = float(js_report.get("provenance", {}).get("fps") or k_default_fps)
    return {
        "robot_profile_version": k_robot_profile_version,
        "recorder_profile": str_recorder_profile,
        "signal_map": _signal_map(),
        "gripper": _gripper_semantics(),
        "force": _force_semantics(b_force),
        "ee": {
            "urdf": str_urdf,
            "urdf_available": str_urdf is not None,
            "urdf_env_override": k_urdf_env,
            "left_frame": k_ee_frame_left,
            "right_frame": k_ee_frame_right,
            "tool_offset_m": k_ee_tool_offset_m,
            # URDF 缺失时 P 类证据不可用（§7.3），不得猜测。
        },
        "sync": {
            "window_ms": k_sync_tolerance_ms,
            "time_axis_canonical": b_align,
            "state_image_match_policy": "nearest_received_publish_timestamp",
        },
        "sampling": {"fps": f_fps, "state_fps": f_fps, "dt_ms": 1000.0 / f_fps if f_fps else 0.0},
        "cameras": {k: dict(v) for k, v in k_camera_identity.items()},
        "calibration_present": False,  # 外参不在数据内；缺失时 V 类判不可用（§7.2）。
    }


def profile_digest(js_profile: Dict[str, Any]) -> str:
    """profile 的内容摘要，用于缓存键与 R21 过期判定（§11.4）。

    Args:
        js_profile: profile 字典。

    Returns:
        小写十六进制 SHA-256；键排序后序列化，与插入顺序无关。
    """
    import hashlib
    import json

    str_canonical = json.dumps(js_profile, sort_keys=True, ensure_ascii=False,
                               separators=(",", ":"))
    return hashlib.sha256(str_canonical.encode("utf-8")).hexdigest()


def require_profile_match(str_recorder_profile: str, js_report: Dict[str, Any]) -> None:
    """校验 profile 与采集器版本一致，供转换器入口调用。

    Args:
        str_recorder_profile: 采集器版本名。
        js_report: 内转转换报告。

    Raises:
        QcProfileError: 版本未登记，或与报告声明不一致（§7.2）。

    Note:
        只复用 `build_robot_profile` 的校验分支，不返回 profile；需要 profile 时直接调用
        那个函数。
    """
    build_robot_profile(str_recorder_profile, js_report)
