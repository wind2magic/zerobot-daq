"""夹爪规则 MM-G02..MM-G04（方案 §6.3、配置契约 §2.3/§2.6）。

- 左右侧分别处理：列映射与归一化只来自冻结配置；内部统一 0 闭合、1 张开，
  越界值不裁剪（范围问题由 MM-G01 负责），只在 stats 计数。
- 来源只认转换报告 provenance 的显式声明；取不到记 `insufficient/unknown`，
  不按曲线相等或字段名推断。
- 开合/保持/反复变化只提取候选区间：用滞回判状态、最小保持时长筛保持段；
  候选仅供人工与证据使用，不产生“抓取成功”结论，也不做左右平均或自动选最近一次。
- 跟随比较只在来源显式为 `feedback`、两侧都可映射且阈值已确认时进行；其它来源
  记 insufficient，不输出跟随问题或极值。
- 问题带 `stream="gripper/<side>"`、`measure`/`threshold`（归一化开度，单位 `1`）
  与 `attribution="raw"`；候选仍只是人工证据，不是问题。
"""

from __future__ import annotations

import math
from typing import Any, Dict, List, Optional, Sequence, Tuple

import numpy as np

from .. import config_contract
from ..event_qc.issue import P2, QcIssue, k_category_gripper
from ..report import mm_report
from .joint_gripper import declared_gripper_source

k_rule_source = "MM-G02"
k_rule_candidates = "MM-G03"
k_rule_follow = "MM-G04"
k_side_values = ("left", "right")
k_source_feedback = "feedback"
k_source_unknown = "unknown"
k_candidate_kinds = ("open", "close", "hold", "oscillation")

# 夹爪问题一律是复核项：不是原始数据硬损坏，也不允许用可接受限制换取批准。
k_issue_marks: Dict[str, Any] = {
    "category": k_category_gripper,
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
    """取非负整数（次数/时长）；布尔与小数不当作整数接受。"""
    if isinstance(js_value, bool) or not isinstance(js_value, int):
        return None
    return js_value if js_value >= 0 else None


def _time_axis(frame_times_us: Any, n_frames: int
               ) -> Tuple[Optional[np.ndarray], str]:
    """把逐帧时间轴归一为有限浮点微秒数组；不可用时返回 `(None, 原因)`。

    Note:
        候选区间与跟随窗口必须用真实时间戳；缺失、长度不符、非有限或非严格递增
        都按不可用处理，不按标称 FPS 估算。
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


def _column_map(js_map: Any) -> Optional[Tuple[str, int, str]]:
    """校验夹爪列映射；返回 `(列名, 原始下标, 名称)`，不合法返回 None。

    Note:
        夹爪开度是标量：`indices` 必须恰好一项。多下标视为映射不明确，不猜用哪一个。
    """
    js_map = _object_of(js_map)
    str_column = js_map.get("column")
    v_indices = js_map.get("indices")
    v_names = js_map.get("joint_names")
    if not isinstance(str_column, str) or not str_column:
        return None
    if not isinstance(v_indices, list) or len(v_indices) != 1:
        return None
    if not isinstance(v_names, list) or len(v_names) != 1:
        return None
    n_index = v_indices[0]
    if isinstance(n_index, bool) or not isinstance(n_index, int) or n_index < 0:
        return None
    str_name = v_names[0]
    if not isinstance(str_name, str) or not str_name:
        return None
    return str_column, n_index, str_name


def _raw_series(v_frames: Sequence[Dict[str, Any]], str_column: str,
                n_index: int) -> np.ndarray:
    """取原始标量序列；缺列或缺值的帧填 NaN，不补 0、不裁剪。"""
    v_out: List[float] = []
    for js_row in v_frames or ():
        f_value = float("nan")
        v_value = js_row.get(str_column) if isinstance(js_row, dict) else None
        if v_value is not None:
            try:
                arr_raw = np.asarray(v_value, dtype=np.float64).reshape(-1)
            except (TypeError, ValueError):
                arr_raw = np.zeros((0,), dtype=np.float64)
            if arr_raw.size > n_index:
                f_value = float(arr_raw[n_index])
        v_out.append(f_value)
    return np.asarray(v_out, dtype=np.float64)


def _normalization(js_norm: Any) -> Optional[Tuple[float, float]]:
    """校验归一化配置：`(closed_value, open_value)` 有限且不相等，否则 None。"""
    js_norm = _object_of(js_norm)
    f_closed = _opt_number(js_norm.get("closed_value"))
    f_open = _opt_number(js_norm.get("open_value"))
    if f_closed is None or f_open is None or f_closed == f_open:
        return None
    return f_closed, f_open


def _normalize(arr_raw: np.ndarray, f_closed: float, f_open: float) -> np.ndarray:
    """线性映射为内部 0 闭合、1 张开；越界值保留原值，不裁剪。"""
    return (arr_raw - f_closed) / (f_open - f_closed)


def _coverage(str_side: str, str_rule: str, str_execution: str, str_result: str,
              opt_times: Optional[np.ndarray], opt_values: Optional[np.ndarray],
              str_reason: str) -> Dict[str, Any]:
    """构造一条夹爪覆盖项；区间与样本数只报实测值。"""
    opt_start = None
    opt_end = None
    opt_count = None
    if opt_times is not None and opt_times.size:
        opt_start = int(np.rint(float(opt_times[0])))
        opt_end = int(np.rint(float(opt_times[-1])))
    if opt_values is not None:
        opt_count = int(opt_values.size)
    return mm_report.make_coverage_item(
        f"gripper/{str_side}", str_rule, str_execution, str_result,
        opt_start, opt_end, None, opt_count, str_reason)


def _states(arr_value: np.ndarray, f_hysteresis: float) -> List[str]:
    """按滞回阈值把开度判成 `open` / `closed` / `unknown`。

    Note:
        - 以 0.5 为中心：`>= 0.5 + h/2` 才判张开，`<= 0.5 - h/2` 才判闭合；
          中间带保持上一状态，避免在阈值附近反复抖动。
        - NaN 或落在中间带且尚无状态时记 unknown；unknown 会打断候选区间，
          不跨缺值拼接。
    """
    f_half = max(f_hysteresis, 0.0) / 2.0
    f_high = 0.5 + f_half
    f_low = 0.5 - f_half
    b_strict = f_hysteresis <= 0.0
    v_states: List[str] = []
    str_state = "unknown"
    for f_value in arr_value:
        f_cur = float(f_value)
        if not math.isfinite(f_cur):
            str_state = "unknown"
            v_states.append(str_state)
            continue
        b_open = f_cur > f_high if b_strict else f_cur >= f_high
        b_closed = f_cur < f_low if b_strict else f_cur <= f_low
        if str_state == "open":
            if b_closed:
                str_state = "closed"
        elif str_state == "closed":
            if b_open:
                str_state = "open"
        elif b_open:
            str_state = "open"
        elif b_closed:
            str_state = "closed"
        v_states.append(str_state)
    return v_states


def _transitions(v_states: Sequence[str]) -> List[Tuple[int, int, str]]:
    """取相邻已知状态之间的切换：`(前一帧, 当前帧, 新状态)`。"""
    v_out: List[Tuple[int, int, str]] = []
    for n_idx in range(1, len(v_states)):
        str_prev = v_states[n_idx - 1]
        str_cur = v_states[n_idx]
        if str_prev in ("open", "closed") and str_cur in ("open", "closed") \
                and str_prev != str_cur:
            v_out.append((n_idx - 1, n_idx, str_cur))
    return v_out


def _state_runs(v_states: Sequence[str]) -> List[Tuple[int, int, str]]:
    """取同状态连续区间 `(起, 止, 状态)`；unknown 自成一个区间。"""
    v_runs: List[Tuple[int, int, str]] = []
    n_start = 0
    for n_idx in range(1, len(v_states)):
        if v_states[n_idx] != v_states[n_start]:
            v_runs.append((n_start, n_idx - 1, v_states[n_start]))
            n_start = n_idx
    if v_states:
        v_runs.append((n_start, len(v_states) - 1, v_states[n_start]))
    return v_runs


def _candidate(str_side: str, str_kind: str, arr_times: np.ndarray,
               arr_value: np.ndarray, n_start: int, n_end: int) -> Dict[str, Any]:
    """构造一条候选区间；边界微秒取实测时间戳。"""
    return {
        "side": str_side,
        "kind": str_kind,
        "range_us": [int(np.rint(float(arr_times[n_start]))),
                     int(np.rint(float(arr_times[n_end])))],
        "from_value": float(arr_value[n_start]),
        "to_value": float(arr_value[n_end]),
    }


def _hold_candidates(str_side: str, v_states: Sequence[str],
                     arr_value: np.ndarray, arr_times: np.ndarray,
                     f_change_delta: float, n_min_hold_ms: int
                     ) -> List[Dict[str, Any]]:
    """在已知状态区间内按 `change_delta` + `min_hold_ms` 提取保持候选。

    Note:
        稳定段按实测间隔计时；时长不足或只有单帧的段不产生候选。两个参数都必须
        由配置确认，缺任一就不提取保持候选，不用默认值代替。
    """
    v_out: List[Dict[str, Any]] = []
    for n_run_start, n_run_end, str_state in _state_runs(v_states):
        if str_state not in ("open", "closed"):
            continue
        n_pos = n_run_start
        while n_pos <= n_run_end:
            n_stop = n_pos
            f_min = f_max = float(arr_value[n_pos])
            while n_stop + 1 <= n_run_end:
                f_next = float(arr_value[n_stop + 1])
                f_lo = min(f_min, f_next)
                f_hi = max(f_max, f_next)
                if f_hi - f_lo > f_change_delta:
                    break
                f_min, f_max = f_lo, f_hi
                n_stop += 1
            if n_stop > n_pos:
                f_hold_ms = (float(arr_times[n_stop])
                             - float(arr_times[n_pos])) / 1000.0
                if f_hold_ms >= float(n_min_hold_ms):
                    v_out.append(_candidate(str_side, "hold", arr_times,
                                            arr_value, n_pos, n_stop))
            n_pos = n_stop + 1
    return v_out


def _oscillation_candidate(str_side: str,
                           v_transitions: Sequence[Tuple[int, int, str]],
                           arr_value: np.ndarray, arr_times: np.ndarray,
                           n_min_count: int) -> Optional[Dict[str, Any]]:
    """切换次数达到阈值时给出一条反复变化候选（整段一次）。

    Note:
        候选覆盖首个到最后一个切换；它只说明记录值在反复变化，不代表真实夹爪动作。
    """
    if n_min_count < 2 or len(v_transitions) < n_min_count:
        return None
    n_first = int(v_transitions[0][0])
    n_last = int(v_transitions[-1][1])
    return _candidate(str_side, "oscillation", arr_times, arr_value,
                      n_first, n_last)


def _candidates(str_side: str, arr_value: np.ndarray, arr_times: np.ndarray,
                js_thresholds: Dict[str, Any]
                ) -> Tuple[List[Dict[str, Any]], List[str]]:
    """提取 MM-G03 候选，返回 `(候选列表, 未启用的候选类别)`。

    Note:
        滞回参数缺省按 0（无滞回，0.5 为界）处理；保持候选要同时有 `change_delta`
        与 `min_hold_ms`，反复变化候选要有 `oscillation_count`；缺字段就不提取该类
        候选，不补默认阈值。
    """
    f_hysteresis = _opt_number(js_thresholds.get("hysteresis")) or 0.0
    v_states = _states(arr_value, f_hysteresis)
    v_transitions = _transitions(v_states)
    v_candidates: List[Dict[str, Any]] = []
    v_disabled: List[str] = []
    for n_prev, n_cur, str_state in v_transitions:
        str_kind = "open" if str_state == "open" else "close"
        v_candidates.append(_candidate(str_side, str_kind, arr_times,
                                       arr_value, n_prev, n_cur))
    f_change_delta = _opt_number(js_thresholds.get("change_delta"))
    n_min_hold_ms = _opt_non_negative_int(js_thresholds.get("min_hold_ms"))
    if f_change_delta is not None and n_min_hold_ms is not None:
        v_candidates += _hold_candidates(
            str_side, v_states, arr_value, arr_times,
            f_change_delta, n_min_hold_ms)
    else:
        v_disabled.append("hold")
    n_oscillation = _opt_non_negative_int(js_thresholds.get("oscillation_count"))
    if n_oscillation is None:
        v_disabled.append("oscillation")
    else:
        js_osc = _oscillation_candidate(
            str_side, v_transitions, arr_value, arr_times, n_oscillation)
        if js_osc is not None:
            v_candidates.append(js_osc)
    v_candidates.sort(key=lambda js_item: (js_item["range_us"][0],
                                           k_candidate_kinds.index(
                                               js_item["kind"])))
    return v_candidates, v_disabled


def _follow_errors(arr_recorded: np.ndarray,
                   arr_command: np.ndarray) -> np.ndarray:
    """同帧比较归一化后的记录值与指令值；NaN 保持 NaN，不插值。"""
    return np.abs(arr_recorded - arr_command)


def _check_side(str_side: str, v_frames: Sequence[Dict[str, Any]],
                opt_times: Optional[np.ndarray], js_side_layout: Dict[str, Any],
                js_side_thresholds: Dict[str, Any],
                js_provenance: Optional[Dict[str, Any]]
                ) -> Tuple[List[QcIssue], List[Dict[str, Any]],
                           List[Dict[str, Any]], Dict[str, Any]]:
    """检查单侧夹爪，返回 `(issues, coverage, candidates, stats)`。"""
    v_issues: List[QcIssue] = []
    v_coverage: List[Dict[str, Any]] = []
    v_candidates: List[Dict[str, Any]] = []
    js_stats: Dict[str, Any] = {
        "sample_count": 0, "nan_count": 0, "out_of_range_count": 0,
        "source": k_source_unknown,
        "candidates": {str_kind: 0 for str_kind in k_candidate_kinds},
        "max_follow_error": None,
    }
    if not js_side_layout:
        v_coverage += [
            _coverage(str_side, str_rule, mm_report.k_execution_insufficient,
                      mm_report.k_result_unknown, opt_times, None,
                      "gripper_layout_missing")
            for str_rule in (k_rule_source, k_rule_candidates, k_rule_follow)]
        return v_issues, v_coverage, v_candidates, js_stats
    str_source = declared_gripper_source(js_provenance, str_side)
    js_stats["source"] = str_source
    # MM-G02：来源只认 provenance 显式声明。
    if str_source == k_source_unknown:
        v_coverage.append(_coverage(
            str_side, k_rule_source, mm_report.k_execution_insufficient,
            mm_report.k_result_unknown, opt_times, None,
            "feedback_source_unknown"))
    else:
        v_coverage.append(_coverage(
            str_side, k_rule_source, mm_report.k_execution_completed,
            mm_report.k_result_clear, opt_times, None,
            f"source={str_source}"))
    opt_map = _column_map(js_side_layout.get("recorded"))
    opt_norm = _normalization(js_side_layout.get("normalization"))
    if opt_map is None:
        v_coverage += [
            _coverage(str_side, str_rule, mm_report.k_execution_insufficient,
                      mm_report.k_result_unknown, opt_times, None,
                      "gripper_layout_missing")
            for str_rule in (k_rule_candidates, k_rule_follow)]
        return v_issues, v_coverage, v_candidates, js_stats
    arr_raw = _raw_series(v_frames, opt_map[0], opt_map[1])
    js_stats["sample_count"] = int(arr_raw.size)
    js_stats["nan_count"] = int(np.count_nonzero(~np.isfinite(arr_raw)))
    if opt_norm is None:
        v_coverage += [
            _coverage(str_side, str_rule, mm_report.k_execution_insufficient,
                      mm_report.k_result_unknown, opt_times, arr_raw,
                      "normalization_invalid")
            for str_rule in (k_rule_candidates, k_rule_follow)]
        return v_issues, v_coverage, v_candidates, js_stats
    arr_norm = _normalize(arr_raw, opt_norm[0], opt_norm[1])
    arr_finite = np.isfinite(arr_norm)
    # 越界不裁剪：交给 MM-G01 报范围问题，这里只计数。
    js_stats["out_of_range_count"] = int(np.count_nonzero(
        arr_finite & ((arr_norm < 0.0) | (arr_norm > 1.0))))
    if not bool(arr_finite.any()):
        v_coverage += [
            _coverage(str_side, str_rule, mm_report.k_execution_insufficient,
                      mm_report.k_result_unknown, opt_times, arr_norm,
                      "gripper_data_missing")
            for str_rule in (k_rule_candidates, k_rule_follow)]
        return v_issues, v_coverage, v_candidates, js_stats
    # MM-G03：开合/保持/反复变化候选。阈值必须已确认，否则不猜也不产生候选。
    js_thresholds = _object_of(js_side_thresholds)
    if js_thresholds.get("confirmed") is not True:
        v_coverage.append(_coverage(
            str_side, k_rule_candidates, mm_report.k_execution_insufficient,
            mm_report.k_result_unknown, opt_times, arr_norm,
            "gripper_thresholds_unconfirmed"))
    elif opt_times is None:
        v_coverage.append(_coverage(
            str_side, k_rule_candidates, mm_report.k_execution_insufficient,
            mm_report.k_result_unknown, opt_times, arr_norm,
            "time_axis_unavailable"))
    else:
        v_candidates, v_disabled = _candidates(
            str_side, arr_norm, opt_times, js_thresholds)
        map_kind = {str_kind: 0 for str_kind in k_candidate_kinds}
        for js_item in v_candidates:
            map_kind[js_item["kind"]] += 1
        js_stats["candidates"] = map_kind
        str_prefix = ("记录值变化（来源未知）；"
                      if str_source == k_source_unknown else "")
        str_disabled = (f"；未配置：{','.join(v_disabled)}"
                        if v_disabled else "")
        v_coverage.append(_coverage(
            str_side, k_rule_candidates, mm_report.k_execution_completed,
            mm_report.k_result_clear, opt_times, arr_norm,
            f"{str_prefix}candidates={len(v_candidates)}"
            f"（open={map_kind['open']},close={map_kind['close']},"
            f"hold={map_kind['hold']},oscillation={map_kind['oscillation']}）"
            f"{str_disabled}"))
    # MM-G04：只有显式 feedback 才是独立实际反馈；其它来源不比较。
    opt_command = _column_map(js_side_layout.get("command"))
    if str_source != k_source_feedback:
        str_follow_reason = (
            "gripper_follow_source_unknown"
            if str_source == k_source_unknown
            else "gripper_follow_source_not_feedback")
        v_coverage.append(_coverage(
            str_side, k_rule_follow, mm_report.k_execution_insufficient,
            mm_report.k_result_unknown, opt_times, arr_norm,
            str_follow_reason))
    elif opt_command is None:
        v_coverage.append(_coverage(
            str_side, k_rule_follow, mm_report.k_execution_insufficient,
            mm_report.k_result_unknown, opt_times, arr_norm,
            "command_layout_missing"))
    elif opt_times is None:
        v_coverage.append(_coverage(
            str_side, k_rule_follow, mm_report.k_execution_insufficient,
            mm_report.k_result_unknown, opt_times, arr_norm,
            "time_axis_unavailable"))
    elif js_thresholds.get("confirmed") is not True \
            or _opt_number(js_thresholds.get("follow_error")) is None:
        v_coverage.append(_coverage(
            str_side, k_rule_follow, mm_report.k_execution_insufficient,
            mm_report.k_result_unknown, opt_times, arr_norm,
            "gripper_follow_unconfirmed"))
    else:
        arr_raw_command = _raw_series(v_frames, opt_command[0], opt_command[1])
        arr_command = _normalize(arr_raw_command, opt_norm[0], opt_norm[1])
        if not bool(np.isfinite(arr_command).any()):
            v_coverage.append(_coverage(
                str_side, k_rule_follow, mm_report.k_execution_insufficient,
                mm_report.k_result_unknown, opt_times, arr_norm,
                "command_data_missing"))
        else:
            f_error_max = _opt_number(js_thresholds.get("follow_error"))
            arr_error = _follow_errors(arr_norm, arr_command)
            v_valid = np.isfinite(arr_error)
            if bool(v_valid.any()):
                js_stats["max_follow_error"] = float(np.max(arr_error[v_valid]))
            v_bad = v_valid & (arr_error > f_error_max)
            if bool(v_bad.any()):
                v_pos = np.nonzero(v_bad)[0]
                n_first = int(v_pos[0])
                n_last = int(v_pos[-1])
                f_max_error = float(np.max(arr_error[v_bad]))
                v_issues.append(QcIssue(
                    k_rule_follow, P2,
                    f"{str_side} 夹爪跟随偏差 {f_max_error:.4g} "
                    f"> 阈值 {f_error_max:.4g}（{int(v_bad.sum())} 帧，"
                    f"同帧比较；来源：{str_source}）",
                    jump_to_us=int(np.rint(float(opt_times[n_first]))),
                    window_us=[int(np.rint(float(opt_times[n_first]))),
                               int(np.rint(float(opt_times[n_last])))],
                    **k_issue_marks, stream=f"gripper/{str_side}",
                    attribution="raw",
                    measure={"value": f_max_error, "unit": "1"},
                    threshold={"value": f_error_max, "unit": "1"}))
                v_coverage.append(_coverage(
                    str_side, k_rule_follow, mm_report.k_execution_completed,
                    mm_report.k_result_finding, opt_times, arr_norm,
                    "gripper_follow_violations"))
            else:
                v_coverage.append(_coverage(
                    str_side, k_rule_follow, mm_report.k_execution_completed,
                    mm_report.k_result_clear, opt_times, arr_norm, ""))
    return v_issues, v_coverage, v_candidates, js_stats


def check_gripper_rules(v_frames: Sequence[Dict[str, Any]],
                        frame_times_us: Any, js_config: Any,
                        js_provenance: Optional[Dict[str, Any]] = None
                        ) -> Dict[str, Any]:
    """检查左右夹爪的 MM-G02 来源、MM-G03 开合候选与 MM-G04 跟随。

    Args:
        v_frames: 逐帧数据；按配置 `layout.grippers.<side>.recorded.column/indices`
            取原始开度，按 `normalization` 线性映射为内部 0 闭合、1 张开。
        frame_times_us: 逐帧实测时间戳（整数微秒），用于候选区间与问题定位。
        js_config: 已校验的冻结配置正文（契约 v1）；缺失 `layout.grippers` 时全部
            记 insufficient，不按旧 profile 的硬编码列检查。
        js_provenance: 转换报告的 provenance；只从这里读夹爪开度来源声明，
            不按曲线形状推断。None 时来源记 unknown。

    Returns:
        `{"issues", "coverage", "candidates", "stats"}`：
        - issues：`QcIssue` 列表（未序列化），带 category=gripper 等语义标记。
        - coverage：每侧三条覆盖项（MM-G02/MM-G03/MM-G04），形状与
          `mm_report.make_coverage_item` 一致。
        - candidates：开合/保持/反复变化候选，元素
          `{side, kind, range_us, from_value, to_value}`（内部 0 闭合/1 张开）。
        - stats：来源、跳过计数与实测跟随极值。

    Raises:
        无：配置缺失或未确认以 insufficient 表达，不抛异常。

    Note:
        - 候选只是人工核对线索：不产生抓取成功分，不自动选最近一次开合，也不做
          左右平均。
        - 未确认的阈值不产生候选；未知来源的候选标注“记录值变化”，不称为真实
          夹爪动作。
        - MM-G04 只在来源显式为 `feedback` 时比较；`command_filled`、unknown 或
          非法声明记 insufficient，不产生跟随问题或 `max_follow_error`。
        - 原始值越界不裁剪，范围问题留给 MM-G01，这里只在 stats 计数。
        - 配置声明了夹爪但没有该侧时记 `not_applicable`/`gripper_not_configured`；
          整份配置没有 `layout.grippers` 时才是 `insufficient`。
    """
    js_layout = config_contract.layout_of(js_config)
    js_thresholds = config_contract.thresholds_of(js_config)
    js_grippers_layout = _object_of(js_layout.get("grippers"))
    js_gripper_thresholds = _object_of(js_thresholds.get("grippers"))
    if not isinstance(js_provenance, dict):
        js_provenance = None
    n_frames = len(v_frames or ())
    opt_times, str_time_reason = _time_axis(frame_times_us, n_frames)
    v_issues: List[QcIssue] = []
    v_coverage: List[Dict[str, Any]] = []
    v_candidates: List[Dict[str, Any]] = []
    js_stats: Dict[str, Any] = {"time_axis": ("ok" if opt_times is not None
                                              else str_time_reason),
                                "sides": {}}
    b_any_gripper_layout = bool(js_grippers_layout)
    for str_side in k_side_values:
        if b_any_gripper_layout \
                and not _object_of(js_grippers_layout.get(str_side)):
            # 与 MM-J01/G01 同口径：未声明的侧按“不适用”，不产生训练阻断。
            v_coverage += [
                _coverage(str_side, str_rule,
                          mm_report.k_execution_not_applicable,
                          mm_report.k_result_unknown, opt_times, None,
                          "gripper_not_configured")
                for str_rule in (k_rule_source, k_rule_candidates, k_rule_follow)]
            js_stats["sides"][str_side] = {
                "sample_count": 0, "nan_count": 0, "out_of_range_count": 0,
                "source": k_source_unknown,
                "candidates": {str_kind: 0 for str_kind in k_candidate_kinds},
                "max_follow_error": None, "not_applicable": True}
            continue
        v_side_issues, v_side_coverage, v_side_candidates, js_side_stats = (
            _check_side(str_side, v_frames, opt_times,
                        _object_of(js_grippers_layout.get(str_side)),
                        _object_of(js_gripper_thresholds.get(str_side)),
                        js_provenance))
        v_issues += v_side_issues
        v_coverage += v_side_coverage
        v_candidates += v_side_candidates
        js_stats["sides"][str_side] = js_side_stats
    return {"issues": v_issues, "coverage": v_coverage,
            "candidates": v_candidates, "stats": js_stats}
