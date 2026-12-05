"""多流同步校验（B-2，方案 §7.2 同步窗、§7.6 时间容差）。

- 输入是内转落好的 LeRobot 逐帧数据，帧时间轴来自采集端真实时间戳（§4.2）；本模块
  只做校验与分组，不重建时间轴。
- 同步质量不达标（`|state_time_offset_ms| > 20ms`、掉帧率超限、实际周期与 profile
  声明不符）属于原始数据问题，按 R15 触发 REJECT 或临界 REVIEW（§8.5）。
"""

from __future__ import annotations

from typing import Any, Dict, List, Optional

import numpy as np

from ..profile.robot_profile import k_camera_stall_ms, k_sync_tolerance_ms

# 掉帧率阈值（初始值，按机器人 profile 校准；§8.5 R15）。
k_dropout_ratio_severe = 0.10
k_dropout_ratio_warn = 0.03
# 实际周期与 profile 声明周期的相对偏差上限：超过即"profile 声明的采样周期与实际不符"
# （§7.2 R15）。取中位数而不是逐间隔判定，合法抖动不会误伤；整段 30fps 采成 60fps
# （偏差 50%）必然触发。25% 给采集抖动留余量，同时挡住 2 倍/半速这类整段错配。
k_period_tolerance_ratio = 0.25


def frame_times_us(v_frames: List[Dict[str, Any]]) -> np.ndarray:
    """取逐帧时间戳，换算成自起点计的整数微秒。

    Args:
        v_frames: 逐帧数据，读 `timestamp` 字段（秒）。

    Returns:
        整数微秒数组，首帧归零。

    Raises:
        ValueError: 缺时间戳、非数值、非有限值，或时间不严格递增。

    Note:
        缺失不补 0：补 0 会让整段恒定时间戳看起来像正常数据。合法抖动不在拒绝范围内，
        周期与 profile 的匹配由 `synchronize` 判定。
    """
    if not v_frames:
        return np.zeros((0,), dtype=np.int64)
    v_sec: List[float] = []
    for n_idx, js_row in enumerate(v_frames):
        opt_ts = js_row.get("timestamp")
        if opt_ts is None:
            raise ValueError(f"第 {n_idx} 帧缺少 timestamp（时间轴缺失不能补零）")
        try:
            f_sec = float(opt_ts)
        except (TypeError, ValueError) as exc:
            raise ValueError(
                f"第 {n_idx} 帧 timestamp 不是数值: {opt_ts!r}") from exc
        v_sec.append(f_sec)
    arr = np.asarray(v_sec, dtype=np.float64)
    if np.any(~np.isfinite(arr)):
        raise ValueError("帧时间戳含非有限值（NaN/Inf）")
    if np.any(np.diff(arr) <= 0):
        raise ValueError("帧时间戳必须严格递增（存在重复或倒退）")
    arr_us = np.round(arr * 1e6).astype(np.int64)
    return arr_us - (arr_us[0] if arr_us.size else 0)


def synchronize(v_frames: List[Dict[str, Any]], js_profile: Dict[str, Any],
                js_report: Optional[Dict[str, Any]] = None) -> Dict[str, Any]:
    """构建同步视图：帧时间轴、周期统计、掉帧与同步偏移检查。

    Args:
        v_frames: 逐帧数据。
        js_profile: 机器人档案，取标称采样率。
        js_report: 内转报告，读 `provenance.time_axis` 的同步证据。

    Returns:
        含 `frame_time_us`、`dt_ms`、`dropout`（比例）、`sync`（偏移统计）、
        `integrity`（硬错误列表）与 `warnings` 的字典。

    Note:
        时间轴完整性错误只进 `integrity`，此时返回空时间轴；调用方据此走 REJECT 分支。
    """
    js_report = js_report or {}
    js_out: Dict[str, Any] = {"integrity": [], "warnings": []}
    try:
        arr_us = frame_times_us(v_frames)
    except ValueError as exc:
        js_out["integrity"].append(str(exc))
        js_out["frame_time_us"] = np.zeros((0,), dtype=np.int64)
        return js_out

    js_out["frame_time_us"] = arr_us
    f_fps = float(js_profile.get("sampling", {}).get("fps") or 30.0)
    f_dt_nominal = 1000.0 / f_fps if f_fps else 0.0
    if arr_us.size >= 2:
        arr_dt = np.diff(arr_us) / 1000.0
        f_dt_median = float(np.median(arr_dt))
        js_out["dt_ms"] = {"median": f_dt_median, "max": float(np.max(arr_dt)),
                           "min": float(np.min(arr_dt)), "nominal": f_dt_nominal}
        # 实际周期与 profile 声明的一致性：只判中位数（整段错配），不逐间隔误伤抖动。
        if f_dt_nominal > 0 and \
                abs(f_dt_median - f_dt_nominal) > k_period_tolerance_ratio * f_dt_nominal:
            js_out["integrity"].append(
                f"实际采样周期 {f_dt_median:.2f}ms 与 profile 声明 {f_dt_nominal:.2f}ms "
                f"偏差超过 {k_period_tolerance_ratio:.0%}")
        # 掉帧：按 profile 的标称周期估计每个大间隔内缺失的帧数，再以"缺失帧数 /
        # 期望帧数"计算比例。旧实现每个大间隔只计 1，30 秒空洞（约 900 帧）会被算成
        # 1/99≈1%，远低于 3% 告警线。
        if f_dt_nominal > 0:
            arr_gap = arr_dt > 1.5 * f_dt_nominal
            arr_spans = np.maximum(np.rint(arr_dt / f_dt_nominal).astype(np.int64), 1)
            n_missing = int(np.sum((arr_spans - 1)[arr_gap]))
            n_expected = int(arr_us.size + n_missing)
            js_out["dropout"] = {
                "count": int(np.sum(arr_gap)),
                "missing": n_missing,
                "ratio": n_missing / max(1, n_expected),
                "max_gap_ms": float(np.max(arr_dt)),
            }
        else:
            js_out["dropout"] = {"count": 0, "missing": 0, "ratio": 0.0,
                                 "max_gap_ms": 0.0}
    else:
        js_out["dt_ms"] = {"median": f_dt_nominal, "max": f_dt_nominal,
                           "min": f_dt_nominal, "nominal": f_dt_nominal}
        js_out["dropout"] = {"count": 0, "missing": 0, "ratio": 0.0, "max_gap_ms": 0.0}

    # 同步证据：内转报告里记录的 state_time_offset_ms（缺对齐键的版本无此项）。
    js_time = (js_report.get("provenance") or {}).get("time_axis") or {}
    js_offset = js_time.get("state_time_offset_ms")
    if isinstance(js_offset, dict):
        f_max_abs = float(js_offset.get("max_abs") or 0.0)
        js_out["sync"] = {"max_abs_ms": f_max_abs, "window_ms": k_sync_tolerance_ms}
        if f_max_abs > k_sync_tolerance_ms:
            js_out["integrity"].append(
                f"同步偏移超过采集端窗口：|offset|max={f_max_abs:.1f}ms > {k_sync_tolerance_ms:g}ms")
    else:
        # recorder-v0-force 无对齐键：按替代源重建（§4.2），时间基准待人工确认（R21）。
        js_out["sync"] = {"max_abs_ms": None, "window_ms": k_sync_tolerance_ms,
                          "substitute": True}

    # 实际错位（内转报告 provenance 的 derived_state_offset_ms）同样要过窗：只信声明的
    # state_time_offset_ms 会放过真实一秒错位。超出即 R15 完整性错误。
    js_derived = (js_time.get("derived_state_offset_ms") if isinstance(js_time, dict) else None)
    if isinstance(js_derived, dict):
        f_derived = float(js_derived.get("max_abs") or 0.0)
        js_out["sync"]["derived_max_abs_ms"] = f_derived
        if f_derived > k_sync_tolerance_ms:
            js_out["integrity"].append(
                "实际状态时间戳错位超过同步窗："
                f"|derived|max={f_derived:.1f}ms > {k_sync_tolerance_ms:g}ms")

    # 同步质量不达标 → R15（严重 REJECT / 临界 REVIEW）。
    js_ratio = js_out["dropout"]["ratio"]
    if js_ratio >= k_dropout_ratio_severe:
        js_out["integrity"].append(f"掉帧率超限：{js_ratio:.1%} ≥ {k_dropout_ratio_severe:.0%}")
    elif js_ratio >= k_dropout_ratio_warn:
        js_out["warnings"].append(f"掉帧率偏高：{js_ratio:.1%}")
    return js_out


def camera_stall_suspected(js_camera_durations_us: Dict[str, int], n_episode_us: int) -> List[str]:
    """找出末帧远早于 episode 终点的相机，疑似掉线（§4.0）。

    Args:
        js_camera_durations_us: 相机键到该路时长的映射（微秒）。
        n_episode_us: episode 总时长（微秒）。

    Returns:
        疑似掉线的相机键列表。
    """
    v_out: List[str] = []
    for str_camera, n_dur in (js_camera_durations_us or {}).items():
        if n_episode_us > 0 and (n_episode_us - int(n_dur)) / 1000.0 > k_camera_stall_ms:
            v_out.append(str_camera)
    return v_out
