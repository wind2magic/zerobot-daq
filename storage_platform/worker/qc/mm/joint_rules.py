"""关节规则 MM-J02..MM-J04（方案 §6.3、配置契约 §2.3/§2.4/§2.6）。

- 左右臂分别检查：列映射、关节名与单位只来自冻结配置，不读旧 profile 的硬编码列。
- 限位、环绕与运动阈值只在配置 `confirmed=true` 时使用；未确认的检查记
  `insufficient/unknown`，不能当作通过，也不产生猜测阈值下的问题。
- 速度与加速度按真实 `frame_times_us` 计算；NaN 与重复时间戳跳过并计数，不插值，
  也不跨缺口重建时间。
- 跟随偏差按 `follow_delay_ms` 允许延迟对齐（在允许窗口内取最小偏差）；`duration_ms`
  表示持续偏差的最短时长，缺省不猜。
- 不输出抓持成功或评分结论，不做左右平均：问题只描述可定位的越限/跳变/跟随事实。
- 问题带 `stream="arm/<side>"`、`measure`（越限值/速度/加速度/跟随差，按关节单位
  或 /s、/s²）与同单位 `threshold`，归因 `raw`。
"""

from __future__ import annotations

import math
from typing import Any, Dict, List, Optional, Sequence, Tuple

import numpy as np

from .. import config_contract
from ..event_qc.issue import P2, QcIssue, k_category_arm
from ..report import mm_report

k_rule_range = "MM-J02"
k_rule_jump = "MM-J03"
k_rule_follow = "MM-J04"
k_side_values = ("left", "right")

# 关节问题一律是复核项：不是原始数据硬损坏，也不允许用可接受限制换取批准。
k_issue_marks: Dict[str, Any] = {
    "category": k_category_arm,
    "hard_reject": False,
    "must_handle": True,
    "acceptable_limitation": False,
}


def _object_of(js_value: Any) -> Dict[str, Any]:
    """取对象字段；缺失或类型不符返回空字典，不推断内容。"""
    return dict(js_value) if isinstance(js_value, dict) else {}


def _opt_number(js_value: Any) -> Optional[float]:
    """取有限数值；布尔、非数值与非有限值都返回 None，不当 0 使用。"""
    if isinstance(js_value, bool):
        return None
    try:
        f_value = float(js_value)
    except (TypeError, ValueError):
        return None
    return f_value if math.isfinite(f_value) else None


def _opt_non_negative_int(js_value: Any) -> Optional[int]:
    """取非负整数（契约里的时长/次数）；布尔与小数不当作整数接受。"""
    if isinstance(js_value, bool) or not isinstance(js_value, int):
        return None
    return js_value if js_value >= 0 else None


def _time_axis(frame_times_us: Any, n_frames: int
               ) -> Tuple[Optional[np.ndarray], str]:
    """把逐帧时间轴归一为有限浮点微秒数组。

    Args:
        frame_times_us: 调用方给的逐帧时间戳（整数微秒）。
        n_frames: 帧数。

    Returns:
        `(数组, 原因)`：数组为 None 时原因是 `time_axis_unavailable` 的补充说明；
        长度不符、非有限值或非单调递增都视为不可用，不重建时间。

    Note:
        时间轴只用于按真实间隔计算速度/加速度；不可用时对应检查记 insufficient，
        不按标称 FPS 估算。
    """
    if frame_times_us is None:
        return None, "缺少 frame_times_us"
    try:
        arr = np.asarray(frame_times_us, dtype=np.float64).reshape(-1)
    except (TypeError, ValueError):
        return None, "frame_times_us 不是数值序列"
    if arr.size != n_frames:
        return None, f"时间轴 {arr.size} 个与帧数 {n_frames} 不一致"
    if arr.size and not bool(np.all(np.isfinite(arr))):
        return None, "时间轴含非有限值"
    if arr.size > 1 and bool(np.any(np.diff(arr) <= 0)):
        return None, "时间轴未严格递增"
    return arr, ""


def _column_map(js_map: Any) -> Optional[Tuple[str, List[int], List[str]]]:
    """校验列映射 `{column, indices, joint_names}`；不合法返回 None。

    Note:
        只认配置声明的映射：缺列、索引非递增或名字数量不符都按“该侧未配置”处理，
        不按列名或位置猜关节顺序。
    """
    js_map = _object_of(js_map)
    str_column = js_map.get("column")
    v_indices = js_map.get("indices")
    v_names = js_map.get("joint_names")
    if not isinstance(str_column, str) or not str_column:
        return None
    if not isinstance(v_indices, list) or not v_indices:
        return None
    if not isinstance(v_names, list) or len(v_names) != len(v_indices):
        return None
    v_checked: List[int] = []
    for v_index in v_indices:
        if isinstance(v_index, bool) or not isinstance(v_index, int) or v_index < 0:
            return None
        if v_checked and v_index <= v_checked[-1]:
            return None
        v_checked.append(v_index)
    v_names_out: List[str] = []
    for v_name in v_names:
        if not isinstance(v_name, str) or not v_name:
            return None
        v_names_out.append(v_name)
    return str_column, v_checked, v_names_out


def _series(v_frames: Sequence[Dict[str, Any]], str_column: str,
            v_indices: Sequence[int]) -> np.ndarray:
    """按列映射取 `(帧数, 关节数)` 矩阵；缺列或缺值的帧填 NaN，不补 0。

    Note:
        NaN 由 MM-J01 报告（缺值/非有限），本模块只跳过相关差值计算并在 stats 计数，
        不重复产生问题。
    """
    n_need = int(v_indices[-1]) + 1
    v_rows: List[np.ndarray] = []
    for js_row in v_frames or ():
        arr_row = np.full(len(v_indices), np.nan, dtype=np.float64)
        v_value = js_row.get(str_column) if isinstance(js_row, dict) else None
        if v_value is not None:
            try:
                arr_raw = np.asarray(v_value, dtype=np.float64).reshape(-1)
            except (TypeError, ValueError):
                arr_raw = np.zeros((0,), dtype=np.float64)
            if arr_raw.size >= n_need:
                arr_row = arr_raw[list(v_indices)]
        v_rows.append(arr_row)
    if not v_rows:
        return np.zeros((0, len(v_indices)), dtype=np.float64)
    return np.asarray(v_rows, dtype=np.float64)


def _coverage(str_side: str, str_rule: str, str_execution: str, str_result: str,
              arr_times: Optional[np.ndarray], arr_values: Optional[np.ndarray],
              str_reason: str) -> Dict[str, Any]:
    """构造一条关节覆盖项；区间与样本数只报实测值。"""
    opt_start = None
    opt_end = None
    opt_count = None
    if arr_times is not None and arr_times.size:
        opt_start = int(np.rint(float(arr_times[0])))
        opt_end = int(np.rint(float(arr_times[-1])))
    if arr_values is not None:
        opt_count = int(arr_values.shape[0])
    return mm_report.make_coverage_item(
        f"arm/{str_side}", str_rule, str_execution, str_result,
        opt_start, opt_end, None, opt_count, str_reason)


def _wrap_period(js_joint: Dict[str, Any],
                 js_limits: Dict[str, Any]) -> Optional[float]:
    """取确已确认的环绕周期；未声明、未确认或限位不可用时返回 None。

    Note:
        `wrap` 缺省表示该关节不环绕；已声明但未确认时无法判断跨边界差值，
        必须当作未知，不能用限位范围代替确认。
    """
    js_wrap = _object_of(js_joint.get("wrap"))
    if not js_wrap:
        return None
    if js_wrap.get("confirmed") is not True:
        return None
    if js_wrap.get("value") is not True:
        return None
    # 环绕周期由限位范围决定：限位未确认时周期同样不可信。
    if js_limits.get("confirmed") is not True:
        return None
    f_min = _opt_number(js_limits.get("min"))
    f_max = _opt_number(js_limits.get("max"))
    if f_min is None or f_max is None or f_max <= f_min:
        return None
    return f_max - f_min


def _wrap_values(arr_value: np.ndarray, f_period: float,
                 f_min: float) -> np.ndarray:
    """把角度按限位周期归一到 `[min, max)`；只对有限值计算。"""
    return np.mod(arr_value - f_min, f_period) + f_min


def _wrap_unknown(js_joint: Dict[str, Any],
                  js_limits: Dict[str, Any]) -> bool:
    """环绕已声明为开启但缺少已确认限位：跨边界差值无法判断，相关检查跳过。"""
    js_wrap = _object_of(js_joint.get("wrap"))
    if js_wrap.get("confirmed") is not True or js_wrap.get("value") is not True:
        return False
    return _wrap_period(js_joint, js_limits) is None


def _wrap_delta(f_delta: float, f_period: float) -> float:
    """角度差值取最短路径；避免 ±π 边界被误判成跳变。"""
    return (f_delta + f_period / 2.0) % f_period - f_period / 2.0


def _unit_text(js_joint: Dict[str, Any]) -> str:
    """关节单位文本：只取配置声明，缺失时留空，不猜 rad。"""
    v_unit = js_joint.get("input_unit")
    return f" {v_unit}" if isinstance(v_unit, str) and v_unit else ""


def _unit_name(js_joint: Dict[str, Any]) -> str:
    """关节单位名（结构化字段用）：配置未声明时写 unknown，不猜 rad。"""
    v_unit = js_joint.get("input_unit")
    return v_unit if isinstance(v_unit, str) and v_unit else "unknown"


def _joints_by_name(js_robot_arm: Dict[str, Any]) -> Dict[str, Dict[str, Any]]:
    """把 `robot.arms.<side>.joints` 归一为 `name → 关节对象`。"""
    map_out: Dict[str, Dict[str, Any]] = {}
    v_joints = js_robot_arm.get("joints")
    if not isinstance(v_joints, list):
        return map_out
    for js_joint in v_joints:
        if not isinstance(js_joint, dict):
            continue
        v_name = js_joint.get("name")
        if isinstance(v_name, str) and v_name and v_name not in map_out:
            map_out[v_name] = dict(js_joint)
    return map_out


def _arm_threshold_map(js_side_thresholds: Dict[str, Any],
                       b_has_joint_named_joints: bool = False
                       ) -> Dict[str, Dict[str, Any]]:
    """把单侧关节阈值归一为 `joint name → 阈值对象`。

    规范形状是 `{"joints": {<joint>: {...}}}`；历史配置直接平铺 `{<joint>: {...}}`。
    两种形状都执行，形状判定与引擎侧一致：

    - `joints` 下的值全是对象：规范包装；
    - 全是标量：这是名为 `joints` 的关节自己的阈值对象，按平铺解释；
    - 混合对象与标量：形状不明确，引擎侧已拒绝，这里返回空映射，不猜；
    - 空 `"joints": {}`：robot 未声明同名关节时是空包装，否则按平铺阈值处理
      （空阈值对象缺少 confirmed，后续按未确认处理）。
    """
    js_side = _object_of(js_side_thresholds)
    if "joints" in js_side:
        js_value = js_side["joints"]
        if isinstance(js_value, dict):
            v_object_flags = [isinstance(js_item, dict)
                              for js_item in js_value.values()]
            if v_object_flags:
                if all(v_object_flags):
                    return {str(str_name): _object_of(js_item)
                            for str_name, js_item in js_value.items()}
                if any(v_object_flags):
                    return {}
                # 全部是标量：joints 是关节名，继续按平铺解释。
            elif not b_has_joint_named_joints:
                return {}
    return {str(str_name): _object_of(js_item)
            for str_name, js_item in js_side.items()
            if isinstance(js_item, dict)}


def _range_issues(str_side: str, v_names: Sequence[str],
                   map_joints: Dict[str, Dict[str, Any]],
                   arr_values: np.ndarray, arr_times: Optional[np.ndarray],
                   v_issues: List[QcIssue]) -> Tuple[bool, bool, str]:
    """MM-J02：按已确认限位检查范围；返回 `(有发现, 有跳过, 跳过原因)`。"""
    b_finding = False
    b_skipped = False
    str_skip_reason = ""
    for n_col, str_name in enumerate(v_names):
        js_joint = map_joints.get(str_name, {})
        js_limits = _object_of(js_joint.get("limits"))
        f_min = _opt_number(js_limits.get("min"))
        f_max = _opt_number(js_limits.get("max"))
        if js_limits.get("confirmed") is not True or f_min is None \
                or f_max is None or f_max <= f_min:
            b_skipped = True
            str_skip_reason = str_skip_reason or "limits_unconfirmed"
            continue
        js_wrap = _object_of(js_joint.get("wrap"))
        if js_wrap and js_wrap.get("confirmed") is not True:
            # 环绕约定未确认：跨边界值无法判断是否越限，整列跳过。
            b_skipped = True
            str_skip_reason = "wrap_unconfirmed"
            continue
        arr_col = arr_values[:, n_col]
        arr_mask = np.isfinite(arr_col)
        if not bool(arr_mask.any()):
            # 该关节整列缺测：由 MM-J01 报缺值，这里记未核验，不当通过。
            b_skipped = True
            str_skip_reason = str_skip_reason or "joint_data_missing"
            continue
        arr_valid = arr_col[arr_mask]
        f_period = _wrap_period(js_joint, js_limits)
        if f_period is not None:
            arr_valid = _wrap_values(arr_valid, f_period, f_min)
        arr_bad = (arr_valid < f_min) | (arr_valid > f_max)
        if not bool(arr_bad.any()):
            continue
        b_finding = True
        v_pos = np.nonzero(arr_mask)[0][arr_bad]
        n_first = int(v_pos[0])
        n_last = int(v_pos[-1])
        opt_jump = None
        opt_window = None
        if arr_times is not None:
            opt_jump = int(np.rint(float(arr_times[n_first])))
            opt_window = [int(np.rint(float(arr_times[n_first]))),
                          int(np.rint(float(arr_times[n_last])))]
        str_unit = _unit_text(js_joint)
        f_worst = float(arr_valid[arr_bad][0])
        v_issues.append(QcIssue(
            k_rule_range, P2,
            f"{str_side} 臂关节 {str_name} 越限：{f_worst:.4g}{str_unit} 不在 "
            f"[{f_min:.4g}, {f_max:.4g}]{str_unit} 内（{len(v_pos)} 帧）",
            jump_to_us=opt_jump, window_us=opt_window, **k_issue_marks,
            stream=f"arm/{str_side}", attribution="raw",
            measure={"value": f_worst, "unit": _unit_name(js_joint)},
            threshold={"value": f"{f_min:g}..{f_max:g}",
                       "unit": _unit_name(js_joint)}))
    return b_finding, b_skipped, str_skip_reason


def _motion_values(arr_values: np.ndarray, arr_times: np.ndarray,
                   opt_period: Optional[float]
                   ) -> Tuple[List[Tuple[int, float]], List[Tuple[int, float]]]:
    """按真实相邻帧间隔算 |速度| 与 |加速度|。

    Returns:
        `([(帧号, 速度), ...], [(帧号, 加速度), ...])`；NaN 或非正间隔的样本跳过。

    Note:
        速度取相邻帧位移/间隔，加速度取相邻速度差/该段间隔；不插值、不跨缺口重建，
        间隔取自调用方给的实测时间轴。
    """
    v_velocity: List[Tuple[int, float]] = []
    for n_idx in range(1, arr_values.shape[0]):
        f_prev = float(arr_values[n_idx - 1])
        f_cur = float(arr_values[n_idx])
        f_dt = (float(arr_times[n_idx]) - float(arr_times[n_idx - 1])) / 1e6
        if not (math.isfinite(f_prev) and math.isfinite(f_cur)) or f_dt <= 0.0:
            continue
        f_delta = f_cur - f_prev
        if opt_period is not None:
            f_delta = _wrap_delta(f_delta, opt_period)
        v_velocity.append((n_idx, abs(f_delta) / f_dt))
    v_acceleration: List[Tuple[int, float]] = []
    for n_pos in range(1, len(v_velocity)):
        n_idx, f_velocity = v_velocity[n_pos]
        n_prev_idx, f_prev_velocity = v_velocity[n_pos - 1]
        if n_idx != n_prev_idx + 1:
            # 相邻速度之间隔着缺测/跳过的间隔：不跨缺口算加速度。
            continue
        f_dt = (float(arr_times[n_idx]) - float(arr_times[n_prev_idx])) / 1e6
        if f_dt <= 0.0:
            continue
        v_acceleration.append((n_idx, abs(f_velocity - f_prev_velocity) / f_dt))
    return v_velocity, v_acceleration


def _jump_issues(str_side: str, v_names: Sequence[str],
                 map_joints: Dict[str, Dict[str, Any]],
                 map_thresholds: Dict[str, Dict[str, Any]],
                 arr_values: np.ndarray, arr_times: np.ndarray,
                 v_issues: List[QcIssue]) -> Dict[str, Any]:
    """MM-J03：按已确认运动阈值检查跳变。

    Returns:
        `{finding, checked, missing_thresholds, skip_reason}`：`checked` 是实际比较过
        的关节数；`missing_thresholds` 是阈值未确认的关节数；`skip_reason` 是其他
        跳过原因（环绕约定或列缺测），用于覆盖项说明为什么没核验。
    """
    b_finding = False
    n_checked = 0
    n_missing = 0
    str_skip_reason = ""
    for n_col, str_name in enumerate(v_names):
        js_thr = _object_of(map_thresholds.get(str_name))
        if js_thr.get("confirmed") is not True:
            n_missing += 1
            continue
        f_velocity_max = _opt_number(js_thr.get("velocity_max"))
        f_accel_max = _opt_number(js_thr.get("acceleration_max"))
        if f_velocity_max is None and f_accel_max is None:
            n_missing += 1
            continue
        js_joint = map_joints.get(str_name, {})
        js_limits = _object_of(js_joint.get("limits"))
        if _wrap_unknown(js_joint, js_limits):
            str_skip_reason = str_skip_reason or "wrap_unconfirmed"
            continue
        if not bool(np.isfinite(arr_values[:, n_col]).any()):
            str_skip_reason = str_skip_reason or "joint_data_missing"
            continue
        n_checked += 1
        f_period = _wrap_period(js_joint, js_limits)
        v_velocity, v_accel = _motion_values(
            arr_values[:, n_col], arr_times, f_period)
        str_unit = _unit_text(js_joint)
        str_unit_name = _unit_name(js_joint)
        f_v_max = max((f for _n, f in v_velocity), default=None)
        f_a_max = max((f for _n, f in v_accel), default=None)
        # 速度与加速度分开出问题：两者测量值/单位不同，合在一条里会丢结构化信息。
        v_bad_velocity = ([n for n, f in v_velocity if f > f_velocity_max]
                          if f_velocity_max is not None and f_v_max is not None
                          and f_v_max > f_velocity_max else [])
        v_bad_accel = ([n for n, f in v_accel if f > f_accel_max]
                       if f_accel_max is not None and f_a_max is not None
                       and f_a_max > f_accel_max else [])
        if not v_bad_velocity and not v_bad_accel:
            continue
        b_finding = True
        for v_bad_pos, str_quantity, f_measured, f_limit, str_suffix in (
                (v_bad_velocity, "速度", f_v_max, f_velocity_max, "/s"),
                (v_bad_accel, "加速度", f_a_max, f_accel_max, "/s²")):
            if not v_bad_pos:
                continue
            n_first = min(v_bad_pos)
            n_last = max(v_bad_pos)
            v_issues.append(QcIssue(
                k_rule_jump, P2,
                f"{str_side} 臂关节 {str_name} 跳变：{str_quantity} "
                f"{f_measured:.4g}{str_unit}{str_suffix} > 阈值 "
                f"{f_limit:.4g}{str_unit}{str_suffix}",
                jump_to_us=int(np.rint(float(arr_times[n_first]))),
                window_us=[int(np.rint(float(arr_times[n_first]))),
                           int(np.rint(float(arr_times[n_last])))],
                **k_issue_marks, stream=f"arm/{str_side}", attribution="raw",
                measure={"value": f_measured,
                         "unit": f"{str_unit_name}{str_suffix}"},
                threshold={"value": f_limit,
                           "unit": f"{str_unit_name}{str_suffix}"}))
    return {"finding": b_finding, "checked": n_checked,
            "missing_thresholds": n_missing,
            "skip_reason": str_skip_reason}


def _follow_errors(arr_recorded: np.ndarray, arr_command: np.ndarray,
                   arr_times: np.ndarray, f_delay_us: float,
                   opt_period: Optional[float]) -> np.ndarray:
    """按允许延迟窗口对齐后的逐帧跟随偏差（NaN 表示不可比）。

    Note:
        对每个记录帧，在 `[t - 允许延迟, t]` 的命令样本里取绝对偏差最小值；
        允许延迟为 0 时退化为同帧比较。窗口内所有命令值都是 NaN 时记 NaN，
        不插值、不补值。
    """
    n_count = arr_recorded.size
    arr_error = np.full(n_count, np.nan, dtype=np.float64)
    if f_delay_us <= 0.0:
        v_left = np.arange(n_count)
    else:
        v_left = np.searchsorted(arr_times, arr_times - f_delay_us, side="left")
    for n_idx in range(n_count):
        f_recorded = float(arr_recorded[n_idx])
        if not math.isfinite(f_recorded):
            continue
        n_start = int(min(max(int(v_left[n_idx]), 0), n_idx))
        v_seg = arr_command[n_start:n_idx + 1]
        v_seg = v_seg[np.isfinite(v_seg)]
        if v_seg.size == 0:
            continue
        v_diff = v_seg - f_recorded
        if opt_period is not None:
            v_diff = (v_diff + opt_period / 2.0) % opt_period - opt_period / 2.0
        arr_error[n_idx] = float(np.min(np.abs(v_diff)))
    return arr_error


def _follow_issues(str_side: str, v_names: Sequence[str],
                   map_joints: Dict[str, Dict[str, Any]],
                   map_thresholds: Dict[str, Dict[str, Any]],
                   arr_recorded: np.ndarray, arr_command: np.ndarray,
                   arr_times: np.ndarray,
                   v_issues: List[QcIssue]) -> Dict[str, Any]:
    """MM-J04：按已确认跟随阈值检查偏差。

    Returns:
        `{finding, checked, missing_thresholds, skip_reason}`，含义同 MM-J03。
    """
    b_finding = False
    n_checked = 0
    n_missing = 0
    str_skip_reason = ""
    for n_col, str_name in enumerate(v_names):
        js_thr = _object_of(map_thresholds.get(str_name))
        f_error_max = _opt_number(js_thr.get("follow_error_max"))
        if js_thr.get("confirmed") is not True or f_error_max is None:
            n_missing += 1
            continue
        js_joint = map_joints.get(str_name, {})
        js_limits = _object_of(js_joint.get("limits"))
        if _wrap_unknown(js_joint, js_limits):
            str_skip_reason = str_skip_reason or "wrap_unconfirmed"
            continue
        if not bool(np.isfinite(arr_recorded[:, n_col]).any()) \
                or not bool(np.isfinite(arr_command[:, n_col]).any()):
            str_skip_reason = str_skip_reason or "joint_data_missing"
            continue
        n_checked += 1
        opt_delay_ms = _opt_number(js_thr.get("follow_delay_ms"))
        f_delay_us = (opt_delay_ms or 0.0) * 1000.0
        opt_duration_ms = _opt_non_negative_int(js_thr.get("duration_ms"))
        f_period = _wrap_period(js_joint, js_limits)
        arr_error = _follow_errors(arr_recorded[:, n_col],
                                   arr_command[:, n_col], arr_times,
                                   f_delay_us, f_period)
        v_bad = np.isfinite(arr_error) & (arr_error > f_error_max)
        if not bool(v_bad.any()):
            continue
        v_pos = np.nonzero(v_bad)[0]
        if opt_duration_ms is not None:
            # 只在持续偏差达到配置时长时才报告；单帧尖峰不算“持续偏差”。
            v_pos = _sustained_positions(v_pos, arr_times, opt_duration_ms)
            if v_pos.size == 0:
                continue
        b_finding = True
        str_unit = _unit_text(js_joint)
        f_max = float(np.max(arr_error[v_bad]))
        n_first = int(v_pos[0])
        n_last = int(v_pos[-1])
        str_delay = (f"延迟 {opt_delay_ms:g}ms 对齐"
                     if opt_delay_ms is not None else "同帧比较")
        v_issues.append(QcIssue(
            k_rule_follow, P2,
            f"{str_side} 臂关节 {str_name} 跟随偏差 {f_max:.4g}{str_unit} > "
            f"阈值 {f_error_max:.4g}{str_unit}（{int(v_pos.size)} 帧，{str_delay}）",
            jump_to_us=int(np.rint(float(arr_times[n_first]))),
            window_us=[int(np.rint(float(arr_times[n_first]))),
                       int(np.rint(float(arr_times[n_last])))],
            **k_issue_marks, stream=f"arm/{str_side}", attribution="raw",
            measure={"value": f_max, "unit": _unit_name(js_joint)},
            threshold={"value": f_error_max, "unit": _unit_name(js_joint)}))
    return {"finding": b_finding, "checked": n_checked,
            "missing_thresholds": n_missing,
            "skip_reason": str_skip_reason}


def _sustained_positions(v_pos: np.ndarray, arr_times: np.ndarray,
                         n_duration_ms: int) -> np.ndarray:
    """筛出持续达到配置时长的连续越限位置。

    连续越限段的时长按首末时间戳之差计算；不足配置时长（含单帧）的段不计入。
    """
    if v_pos.size == 0:
        return v_pos
    f_need_us = float(n_duration_ms) * 1000.0
    v_keep: List[int] = []
    n_run_start = 0
    for n_pos in range(1, v_pos.size + 1):
        b_break = (n_pos == v_pos.size
                   or int(v_pos[n_pos]) != int(v_pos[n_pos - 1]) + 1)
        if not b_break:
            continue
        n_first = int(v_pos[n_run_start])
        n_last = int(v_pos[n_pos - 1])
        if float(arr_times[n_last]) - float(arr_times[n_first]) >= f_need_us:
            v_keep.extend(range(n_run_start, n_pos))
        n_run_start = n_pos
    return np.asarray([int(v_pos[n_idx]) for n_idx in v_keep], dtype=np.int64)


def _check_side(str_side: str, v_frames: Sequence[Dict[str, Any]],
                opt_times: Optional[np.ndarray],
                js_side_layout: Dict[str, Any], js_robot_arm: Dict[str, Any],
                js_side_thresholds: Dict[str, Any]
                ) -> Tuple[List[QcIssue], List[Dict[str, Any]], Dict[str, Any]]:
    """检查单侧手臂，返回 `(issues, coverage, stats)`。"""
    n_frames = len(v_frames or [])
    v_issues: List[QcIssue] = []
    v_coverage: List[Dict[str, Any]] = []
    js_stats: Dict[str, Any] = {"sample_count": n_frames, "nan_count": 0,
                                "zero_dt_count": 0, "joints": {}}
    if not js_side_layout:
        v_coverage += [
            _coverage(str_side, str_rule, mm_report.k_execution_insufficient,
                      mm_report.k_result_unknown, opt_times, None,
                      "arm_layout_missing")
            for str_rule in (k_rule_range, k_rule_jump, k_rule_follow)]
        return v_issues, v_coverage, js_stats
    opt_map = _column_map(js_side_layout.get("recorded"))
    if opt_map is None:
        v_coverage += [
            _coverage(str_side, str_rule, mm_report.k_execution_insufficient,
                      mm_report.k_result_unknown, opt_times, None,
                      "arm_layout_missing")
            for str_rule in (k_rule_range, k_rule_jump, k_rule_follow)]
        return v_issues, v_coverage, js_stats
    str_column, v_indices, v_names = opt_map
    arr_recorded = _series(v_frames, str_column, v_indices)
    js_stats["sample_count"] = int(arr_recorded.shape[0])
    js_stats["nan_count"] = int(np.count_nonzero(~np.isfinite(arr_recorded)))
    if opt_times is not None and opt_times.size > 1:
        js_stats["zero_dt_count"] = int(np.count_nonzero(np.diff(opt_times) <= 0))
    if arr_recorded.shape[0] == 0 \
            or not bool(np.isfinite(arr_recorded).any()):
        v_coverage += [
            _coverage(str_side, str_rule, mm_report.k_execution_insufficient,
                      mm_report.k_result_unknown, opt_times, arr_recorded,
                      "joint_data_missing")
            for str_rule in (k_rule_range, k_rule_jump, k_rule_follow)]
        return v_issues, v_coverage, js_stats
    map_joints = _joints_by_name(js_robot_arm)
    map_thresholds = _arm_threshold_map(js_side_thresholds,
                                       "joints" in map_joints)
    for str_name in v_names:
        js_joint = map_joints.get(str_name, {})
        js_stats["joints"][str_name] = {
            "unit": (js_joint.get("input_unit")
                     if isinstance(js_joint.get("input_unit"), str) else ""),
            "max_abs_velocity": None,
            "max_abs_acceleration": None,
            "max_follow_error": None,
        }
    # MM-J02：范围/限位。
    n_issue_start = len(v_issues)
    b_range_finding, b_range_skipped, str_range_reason = _range_issues(
        str_side, v_names, map_joints, arr_recorded, opt_times, v_issues)
    if b_range_finding:
        v_coverage.append(_coverage(
            str_side, k_rule_range, mm_report.k_execution_completed,
            mm_report.k_result_finding, opt_times, arr_recorded,
            f"joint_limit_violations={len(v_issues) - n_issue_start}"))
    elif b_range_skipped:
        v_coverage.append(_coverage(
            str_side, k_rule_range, mm_report.k_execution_insufficient,
            mm_report.k_result_unknown, opt_times, arr_recorded,
            str_range_reason))
    else:
        v_coverage.append(_coverage(
            str_side, k_rule_range, mm_report.k_execution_completed,
            mm_report.k_result_clear, opt_times, arr_recorded, ""))
    # MM-J03：跳变（速度/加速度）。时间轴不可用时不能按标称 FPS 估算。
    if opt_times is None:
        v_coverage.append(_coverage(
            str_side, k_rule_jump, mm_report.k_execution_insufficient,
            mm_report.k_result_unknown, opt_times, arr_recorded,
            "time_axis_unavailable"))
    else:
        n_issue_start = len(v_issues)
        js_jump = _jump_issues(
            str_side, v_names, map_joints, map_thresholds, arr_recorded,
            opt_times, v_issues)
        _fill_motion_stats(js_stats, v_names, map_joints, map_thresholds,
                            arr_recorded, opt_times)
        if js_jump["finding"]:
            v_coverage.append(_coverage(
                str_side, k_rule_jump, mm_report.k_execution_completed,
                mm_report.k_result_finding, opt_times, arr_recorded,
                f"joint_jump_violations={len(v_issues) - n_issue_start}"))
        elif js_jump["checked"] == 0 \
                and js_jump["missing_thresholds"] == len(v_names):
            v_coverage.append(_coverage(
                str_side, k_rule_jump, mm_report.k_execution_insufficient,
                mm_report.k_result_unknown, opt_times, arr_recorded,
                "joint_thresholds_unconfirmed"))
        elif js_jump["skip_reason"]:
            v_coverage.append(_coverage(
                str_side, k_rule_jump, mm_report.k_execution_insufficient,
                mm_report.k_result_unknown, opt_times, arr_recorded,
                js_jump["skip_reason"]))
        elif js_jump["missing_thresholds"]:
            v_coverage.append(_coverage(
                str_side, k_rule_jump, mm_report.k_execution_completed,
                mm_report.k_result_unknown, opt_times, arr_recorded,
                "joint_thresholds_partial"))
        else:
            v_coverage.append(_coverage(
                str_side, k_rule_jump, mm_report.k_execution_completed,
                mm_report.k_result_clear, opt_times, arr_recorded, ""))
    # MM-J04：跟随偏差。需要 recorded 与 command 都配置，且阈值已确认。
    opt_command = _column_map(js_side_layout.get("command"))
    if opt_command is None:
        v_coverage.append(_coverage(
            str_side, k_rule_follow, mm_report.k_execution_insufficient,
            mm_report.k_result_unknown, opt_times, arr_recorded,
            "command_layout_missing"))
    elif opt_times is None:
        v_coverage.append(_coverage(
            str_side, k_rule_follow, mm_report.k_execution_insufficient,
            mm_report.k_result_unknown, opt_times, arr_recorded,
            "time_axis_unavailable"))
    else:
        arr_command = _series(v_frames, opt_command[0], opt_command[1])
        if arr_command.shape[0] != arr_recorded.shape[0] \
                or arr_command.shape[1] != arr_recorded.shape[1]:
            v_coverage.append(_coverage(
                str_side, k_rule_follow, mm_report.k_execution_insufficient,
                mm_report.k_result_unknown, opt_times, arr_recorded,
                "command_layout_mismatch"))
        elif not bool(np.isfinite(arr_command).any()):
            v_coverage.append(_coverage(
                str_side, k_rule_follow, mm_report.k_execution_insufficient,
                mm_report.k_result_unknown, opt_times, arr_recorded,
                "command_data_missing"))
        else:
            js_follow = _follow_issues(
                str_side, v_names, map_joints, map_thresholds,
                arr_recorded, arr_command, opt_times, v_issues)
            _fill_follow_stats(js_stats, v_names, map_joints, map_thresholds,
                               arr_recorded, arr_command, opt_times)
            if js_follow["finding"]:
                v_coverage.append(_coverage(
                    str_side, k_rule_follow, mm_report.k_execution_completed,
                    mm_report.k_result_finding, opt_times, arr_recorded,
                    "joint_follow_violations"))
            elif js_follow["checked"] == 0 \
                    and js_follow["missing_thresholds"] == len(v_names):
                v_coverage.append(_coverage(
                    str_side, k_rule_follow, mm_report.k_execution_insufficient,
                    mm_report.k_result_unknown, opt_times, arr_recorded,
                    "follow_unconfirmed"))
            elif js_follow["skip_reason"]:
                v_coverage.append(_coverage(
                    str_side, k_rule_follow, mm_report.k_execution_insufficient,
                    mm_report.k_result_unknown, opt_times, arr_recorded,
                    js_follow["skip_reason"]))
            elif js_follow["missing_thresholds"]:
                v_coverage.append(_coverage(
                    str_side, k_rule_follow, mm_report.k_execution_completed,
                    mm_report.k_result_unknown, opt_times, arr_recorded,
                    "follow_partial"))
            else:
                v_coverage.append(_coverage(
                    str_side, k_rule_follow, mm_report.k_execution_completed,
                    mm_report.k_result_clear, opt_times, arr_recorded, ""))
    return v_issues, v_coverage, js_stats


def _fill_motion_stats(js_stats: Dict[str, Any], v_names: Sequence[str],
                       map_joints: Dict[str, Dict[str, Any]],
                       map_thresholds: Dict[str, Dict[str, Any]],
                       arr_recorded: np.ndarray,
                       arr_times: np.ndarray) -> None:
    """把实测速度/加速度极值写进 stats（单位见关节 input_unit）。"""
    for n_col, str_name in enumerate(v_names):
        js_joint = map_joints.get(str_name, {})
        f_period = _wrap_period(js_joint, _object_of(js_joint.get("limits")))
        v_velocity, v_accel = _motion_values(
            arr_recorded[:, n_col], arr_times, f_period)
        js_row = js_stats["joints"].setdefault(str_name, {})
        js_row["max_abs_velocity"] = max((f for _n, f in v_velocity),
                                         default=None)
        js_row["max_abs_acceleration"] = max((f for _n, f in v_accel),
                                             default=None)


def _fill_follow_stats(js_stats: Dict[str, Any], v_names: Sequence[str],
                       map_joints: Dict[str, Dict[str, Any]],
                       map_thresholds: Dict[str, Dict[str, Any]],
                       arr_recorded: np.ndarray, arr_command: np.ndarray,
                       arr_times: np.ndarray) -> None:
    """把对齐后的最大跟随偏差写进 stats。"""
    for n_col, str_name in enumerate(v_names):
        js_thr = _object_of(map_thresholds.get(str_name))
        opt_delay_ms = _opt_number(js_thr.get("follow_delay_ms"))
        js_joint = map_joints.get(str_name, {})
        f_period = _wrap_period(js_joint, _object_of(js_joint.get("limits")))
        arr_error = _follow_errors(arr_recorded[:, n_col],
                                   arr_command[:, n_col], arr_times,
                                   (opt_delay_ms or 0.0) * 1000.0, f_period)
        js_row = js_stats["joints"].setdefault(str_name, {})
        js_row["max_follow_error"] = (float(np.nanmax(arr_error))
                                      if bool(np.isfinite(arr_error).any())
                                      else None)


def check_joint_rules(v_frames: Sequence[Dict[str, Any]],
                      frame_times_us: Any, js_config: Any,
                      map_bindings: Optional[Dict[str, str]] = None
                      ) -> Dict[str, Any]:
    """检查左右臂的 MM-J02 范围、MM-J03 跳变与 MM-J04 跟随。

    Args:
        v_frames: 逐帧数据；每帧按配置的 `layout.arms.<side>.recorded.column`
            取列，并按 `indices` 取关节分量。
        frame_times_us: 逐帧实测时间戳（整数微秒），用于按真实间隔算速度与加速度。
        js_config: 已校验的冻结配置正文（契约 v1）；缺失 `layout.arms` 时全部记
            insufficient，不按旧 profile 的硬编码列检查。
        map_bindings: 事件绑定表；关节规则不使用，保留形参以对齐调用方。

    Returns:
        `{"issues", "coverage", "stats"}`：
        - issues：`QcIssue` 列表（未序列化），每条带 category=arm 等语义标记。
        - coverage：每侧三条覆盖项（MM-J02/MM-J03/MM-J04），形状与
          `mm_report.make_coverage_item` 一致。
        - stats：实测极值与跳过计数（NaN、不可比帧），单位见关节 `input_unit`。

    Raises:
        无：配置缺失或未确认以 insufficient 表达，不抛异常。

    Note:
        - 只有 `confirmed=true` 的限位/环绕/阈值参与判定；未确认的项不产生问题。
        - 具体发现优先于未知：已确认项命中越限时给出 finding，其余未确认项仍记在
          coverage 原因里。
        - 左右独立：配置声明了手臂但没有该侧时记 `not_applicable`/`arm_not_configured`
          （单臂机型不产生训练阻断）；整份配置没有 `layout.arms` 时才是
          `insufficient`/`arm_layout_missing`。
    """
    js_layout = config_contract.layout_of(js_config)
    js_thresholds = config_contract.thresholds_of(js_config)
    js_robot = _object_of((js_config if isinstance(js_config, dict) else {})
                          .get("robot"))
    js_arms_layout = _object_of(js_layout.get("arms"))
    js_robot_arms = _object_of(js_robot.get("arms"))
    js_arm_thresholds = _object_of(js_thresholds.get("arms"))
    n_frames = len(v_frames or ())
    opt_times, str_time_reason = _time_axis(frame_times_us, n_frames)
    v_issues: List[QcIssue] = []
    v_coverage: List[Dict[str, Any]] = []
    js_stats: Dict[str, Any] = {"time_axis": ("ok" if opt_times is not None
                                              else str_time_reason),
                                "sides": {}}
    b_any_arm_layout = bool(js_arms_layout)
    for str_side in k_side_values:
        if b_any_arm_layout and not _object_of(js_arms_layout.get(str_side)):
            # 配置声明了手臂但没有该侧：单臂机型按“不适用”处理，不产生训练阻断；
            # 只有整份配置都没有 layout.arms 时才是“配置缺失”（insufficient）。
            v_coverage += [
                _coverage(str_side, str_rule,
                          mm_report.k_execution_not_applicable,
                          mm_report.k_result_unknown, opt_times, None,
                          "arm_not_configured")
                for str_rule in (k_rule_range, k_rule_jump, k_rule_follow)]
            js_stats["sides"][str_side] = {
                "sample_count": 0, "nan_count": 0, "zero_dt_count": 0,
                "joints": {}, "not_applicable": True}
            continue
        v_side_issues, v_side_coverage, js_side_stats = _check_side(
            str_side, v_frames, opt_times,
            _object_of(js_arms_layout.get(str_side)),
            _object_of(js_robot_arms.get(str_side)),
            _object_of(js_arm_thresholds.get(str_side)))
        v_issues += v_side_issues
        v_coverage += v_side_coverage
        js_stats["sides"][str_side] = js_side_stats
    return {"issues": v_issues, "coverage": v_coverage, "stats": js_stats}
