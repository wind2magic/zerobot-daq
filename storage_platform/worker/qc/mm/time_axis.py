"""时间轴有效性与连续性检查（MM-T01 / MM-T02，实施计划 §6.1）。

- MM-T01 只核验时间列本身：有限、整数微秒、严格递增；命中即视为必要时间列损坏。
- MM-T02 只在有可信预期频率时按阈值判缺口，否则只报告实测分布与不足原因。
- 不按标称 FPS 重建时间、不跨缺口插值，也不计算速度、加速度或延迟。
- 问题带语义标记：硬损坏可硬拒绝；连续性提示可接受限制、不阻断训练用途。
- 问题带 `stream="time_axis"`、`measure`/`threshold`（按时/按百分比带单位）与
  `attribution="raw"`，供审核页直接定位与展示依据。

阈值口径：间隔大于 `max(3 × 预期间隔, 100ms)` 产生连续性提示；100ms 是下限，
不是所有历史数据的硬拒绝门槛。无可信频率时不得用默认周期充当预期频率。
"""

from __future__ import annotations

from typing import Any, Dict, List, Optional, Sequence, Tuple

import numpy as np

from ..event_qc.issue import (P1, P2, QcIssue, k_category_time,
                              k_training_impact_blocks, k_training_impact_none)
from ..report import mm_report

k_stream_time_axis = "time_axis"
k_rule_time_validity = "MM-T01"
k_rule_time_continuity = "MM-T02"

# 连续性阈值：max(3 × 预期间隔, 100ms)，单位微秒。
k_gap_ratio = 3.0
k_gap_floor_us = 100_000
# 持续低频：超过 10% 的间隔大于 2 倍预期间隔；只提示，不据此 REJECT。
k_slow_ratio = 2.0
k_slow_fraction = 0.10
# 单规则最多逐条列出的问题数：整段损坏时不让上千条同类问题撑爆报告。
k_max_issues_per_rule = 20
# 配置给出可信预期频率时的提示阈值：中位间隔相对偏差与掉帧率。只提示，不拒绝。
k_period_tolerance_ratio = 0.25
k_dropout_hint_ratio = 0.03
k_dropout_gap_ratio = 1.5

# 问题语义标记（实施计划 §7.2/§8.1）：MM-T01 硬损坏可硬拒绝且不允许接受限制；
# 非整数微秒与 MM-T02 连续性提示必须人工处理，但可接受限制且不阻断训练用途。
k_marks_mm_t01_hard = {
    "category": k_category_time,
    "hard_reject": True,
    "must_handle": True,
    "acceptable_limitation": False,
    "training_impact": k_training_impact_blocks,
    "stream": k_stream_time_axis,
    "attribution": "raw",
}
k_marks_limited = {
    "category": k_category_time,
    # 非整数微秒与 MM-T02 连续性提示可按规则批量核实；硬损坏仍在 T01 逐条处理。
    "must_handle": False,
    "acceptable_limitation": True,
    "training_impact": k_training_impact_none,
    "stream": k_stream_time_axis,
    "attribution": "raw",
}
k_marks_mm_t02 = dict(k_marks_limited, hard_reject=False)


def _as_us_array(v_input: Any) -> np.ndarray:
    """把入参归一为一维 float64 微秒数组；非数值序列抛 ValueError。"""
    if v_input is None:
        return np.zeros((0,), dtype=np.float64)
    if isinstance(v_input, (str, bytes)):
        raise ValueError(f"帧时间戳必须是数值序列：{v_input!r}")
    try:
        arr = np.asarray(v_input, dtype=np.float64)
    except (TypeError, ValueError) as exc:
        raise ValueError(f"帧时间戳必须是数值序列：{v_input!r}") from exc
    return arr.reshape(-1)


def _trusted_interval_us(opt_value: Any) -> Optional[float]:
    """采信调用方给的预期间隔；None、非正、非有限或非数值都按没有可信频率处理。"""
    if opt_value is None:
        return None
    try:
        f_value = float(opt_value)
    except (TypeError, ValueError):
        return None
    if not np.isfinite(f_value) or f_value <= 0:
        return None
    return f_value


def _format_us(opt_value: Optional[float]) -> str:
    """把微秒值格式化成可读文本；None 显示为未知。"""
    if opt_value is None or not np.isfinite(float(opt_value)):
        return "未知"
    return f"{float(opt_value):.0f}µs"


def _capped_issues(str_rule: str, str_severity: str,
                   v_items: Sequence[Dict[str, Any]], str_label: str,
                   js_flags: Optional[Dict[str, Any]] = None) -> List[QcIssue]:
    """把问题条目物化为 QcIssue；超出上限时追加一条汇总。

    Args:
        str_rule: 规则码。
        str_severity: 严重度，取 `event_qc.issue` 的常量。
        v_items: 每项是 `QcIssue` 的关键字参数（reason 必填）。
        str_label: 汇总文案里的问题类别名。
        js_flags: 同规则问题共用的语义标记（类别、是否必须处理等）。

    Returns:
        问题列表，长度不超过 `k_max_issues_per_rule + 1`。
    """
    js_common = dict(js_flags or {})
    v_out = [QcIssue(str_rule, str_severity, **dict(js_common, **js_item))
             for js_item in v_items[:k_max_issues_per_rule]]
    n_rest = len(v_items) - k_max_issues_per_rule
    if n_rest > 0:
        v_out.append(QcIssue(str_rule, str_severity,
                             f"另有 {n_rest} 处{str_label}未逐条列出",
                             measure={"value": n_rest, "unit": "count"},
                             **js_common))
    return v_out


def _interval_pairs(arr: np.ndarray) -> List[Tuple[int, int]]:
    """取相邻有限帧的实测间隔对；非有限帧打断间隔链，不做跨缺口插值。"""
    v_out: List[Tuple[int, int]] = []
    for n_idx in range(1, int(arr.size)):
        f_prev = float(arr[n_idx - 1])
        f_cur = float(arr[n_idx])
        if not (np.isfinite(f_prev) and np.isfinite(f_cur)):
            continue
        v_out.append((int(np.rint(f_prev)), int(np.rint(f_cur))))
    return v_out


def _percentiles_us(v_intervals: Sequence[Tuple[int, int]]
                    ) -> Tuple[Optional[float], Optional[float],
                               Optional[float], Optional[float]]:
    """实测间隔的分位数与极值 `(p50, p95, min, max)`，单位微秒。"""
    if not v_intervals:
        return None, None, None, None
    arr_dt = np.asarray([n_cur - n_prev for n_prev, n_cur in v_intervals],
                        dtype=np.float64)
    return (float(np.percentile(arr_dt, 50)), float(np.percentile(arr_dt, 95)),
            float(np.min(arr_dt)), float(np.max(arr_dt)))


def _stats_text(n_samples: int, n_intervals: int, f_p50: Optional[float],
                f_p95: Optional[float], f_max: Optional[float]) -> str:
    """无可信频率时的实测分布文本；单位统一写微秒。"""
    return (f"样本 {n_samples} 帧、间隔 {n_intervals} 个、"
            f"p50={_format_us(f_p50)}、p95={_format_us(f_p95)}、"
            f"最大={_format_us(f_max)}")


def frame_times_us_tolerant(v_frames: Sequence[Dict[str, Any]]) -> np.ndarray:
    """宽容提取逐帧时间戳为整数微秒；坏值保留 NaN 供 MM-T01 定位。

    Args:
        v_frames: 逐帧数据，读 `timestamp` 字段（秒）。

    Returns:
        float64 数组，单位微秒，以第一个有限值为基准归零；缺失或非数值帧为 NaN。

    Note:
        - 与 `sync.synchronize.frame_times_us` 的分工：那边遇到坏时间列只给一条无序号
          原因并返回空数组，本函数保留序号与原始值，报告才能定位到具体帧。
        - 秒到微秒按四舍五入取整，与同步层同一口径；不做单调性校验，也不补值。
    """
    v_us: List[float] = []
    for js_row in v_frames or ():
        opt_ts = js_row.get("timestamp") if isinstance(js_row, dict) else None
        try:
            f_us = float(opt_ts) * 1e6
        except (TypeError, ValueError):
            f_us = float("nan")
        v_us.append(f_us)
    arr = np.asarray(v_us, dtype=np.float64)
    arr_finite = np.isfinite(arr)
    # 秒到微秒先取整，否则 1/30s = 33333.333µs 这类换算会被误判成“非整数微秒”。
    if arr.size:
        arr = np.where(arr_finite, np.rint(arr), np.nan)
        arr_finite = np.isfinite(arr)
    if arr.size and bool(arr_finite.any()):
        arr = arr - float(arr[arr_finite][0])
    return arr


def _coverage_item(str_rule: str, str_execution: str, str_result: str,
                   opt_start: Optional[int], opt_end: Optional[int],
                   opt_gaps: Optional[List[List[int]]], opt_sample_count: Optional[int],
                   str_reason: str) -> Dict[str, Any]:
    """按 `mm_report.make_coverage_item` 的固定形状构造时间轴覆盖项。"""
    return mm_report.make_coverage_item(
        k_stream_time_axis, str_rule, str_execution, str_result,
        opt_start, opt_end, opt_gaps, opt_sample_count, str_reason)


def check_time_axis(arr_frame_us: Any,
                    opt_expected_interval_us: Optional[float] = None
                    ) -> Dict[str, Any]:
    """检查实测帧时间轴的 MM-T01 有效性与 MM-T02 连续性。

    Args:
        arr_frame_us: 逐帧时间戳，单位整数微秒（自本集起点计）；接受 list 或数组。
        opt_expected_interval_us: 可信预期间隔（微秒）；None 或非正值表示没有可信频率。
            调用方只能传版本化 profile 等可证实来源，不得用默认周期代替。

    Returns:
        `{"issues", "hard_violation", "coverage", "stats"}`：
        - issues：`QcIssue` 列表（未序列化），先 MM-T01 后 MM-T02。
        - hard_violation：必要时间列是否已损坏（非有限、重复、倒退）。
        - coverage：两条与 `mm_report.make_coverage_item` 同形的覆盖项，
          stream="time_axis"，rule 分别为 MM-T01 / MM-T02。
        - stats：实测间隔统计，单位微秒；`gap_count=None` 表示缺口未核验。

    Raises:
        ValueError: 入参不是数值序列。

    Note:
        - 空数组不算硬损坏：没有样本时只能记 insufficient/unknown，不能据此 REJECT。
        - 时间轴损坏时不核验连续性：MM-T02 记 insufficient/unknown 且 gaps_us=None，
          避免用坏顺序算出的间隔产生假缺口。
        - 非整数微秒只记 P2 提示：它是换算精度问题，不构成原始数据损坏。
        - 有效区间只在全部有限且单调递增时给出；否则区间未知，不跨坏点拼接。
    """
    arr = _as_us_array(arr_frame_us)
    n_total = int(arr.size)
    arr_finite = np.isfinite(arr)
    n_finite = int(np.count_nonzero(arr_finite))
    opt_expected = _trusted_interval_us(opt_expected_interval_us)
    v_intervals = _interval_pairs(arr)

    if n_total == 0:
        str_reason = "无可用帧时间戳"
        return {
            "issues": [],
            "hard_violation": False,
            "coverage": [
                _coverage_item(k_rule_time_validity, mm_report.k_execution_insufficient,
                               mm_report.k_result_unknown, None, None, None, 0,
                               str_reason),
                _coverage_item(k_rule_time_continuity,
                               mm_report.k_execution_insufficient,
                               mm_report.k_result_unknown, None, None, None, 0,
                               str_reason),
            ],
            "stats": _build_stats(n_total, n_finite, v_intervals, opt_expected,
                                  None, None, None),
        }

    # MM-T01：非有限、重复、倒退是硬损坏；非整数微秒只提示。
    v_hard_items: List[Dict[str, Any]] = []
    v_soft_items: List[Dict[str, Any]] = []
    n_non_finite = n_total - n_finite
    for n_idx in range(n_total):
        if not bool(arr_finite[n_idx]):
            v_hard_items.append({
                "reason": f"第 {n_idx} 个帧时间戳不是有限值：{float(arr[n_idx])}",
                "measure": {"value": n_non_finite, "unit": "count"},
            })
    b_monotonic = True
    for n_idx in range(1, n_total):
        f_prev = float(arr[n_idx - 1])
        f_cur = float(arr[n_idx])
        if not (np.isfinite(f_prev) and np.isfinite(f_cur)):
            continue
        if f_cur > f_prev:
            continue
        b_monotonic = False
        str_kind = "重复" if f_cur == f_prev else "倒退"
        n_prev = int(np.rint(f_prev))
        n_cur = int(np.rint(f_cur))
        v_hard_items.append({
            "reason": (f"第 {n_idx} 个帧时间戳{str_kind}：前 {n_prev}µs，"
                       f"当前 {n_cur}µs（必须严格递增）"),
            "jump_to_us": n_cur,
            "window_us": [n_prev, n_cur],
            "measure": {"value": n_cur - n_prev, "unit": "us"},
            "threshold": {"value": 0, "unit": "us"},
        })
    for n_idx in range(n_total):
        if not bool(arr_finite[n_idx]):
            continue
        f_value = float(arr[n_idx])
        f_rounded = float(np.rint(f_value))
        if f_value != f_rounded:
            v_soft_items.append({
                "reason": f"第 {n_idx} 个帧时间戳不是整数微秒：{f_value:.3f}µs",
                "jump_to_us": int(f_rounded),
                "measure": {"value": f_value - f_rounded, "unit": "us"},
            })
    b_hard = bool(v_hard_items)
    v_issues: List[QcIssue] = _capped_issues(
        k_rule_time_validity, P1, v_hard_items, "时间戳损坏",
        k_marks_mm_t01_hard)
    v_issues += _capped_issues(
        k_rule_time_validity, P2, v_soft_items, "非整数微秒时间戳",
        k_marks_limited)

    opt_start, opt_end = _valid_range(arr, b_monotonic, n_finite, n_total)
    if b_hard:
        str_t01_result = mm_report.k_result_finding
        str_t01_reason = (
            f"时间轴损坏：非有限或未严格递增 {len(v_hard_items)} 处"
            + (f"，非整数微秒 {len(v_soft_items)} 处" if v_soft_items else "")
            + "；有效区间未知")
    elif v_soft_items:
        str_t01_result = mm_report.k_result_finding
        str_t01_reason = f"时间戳不是整数微秒 {len(v_soft_items)} 处"
    else:
        str_t01_result = mm_report.k_result_clear
        str_t01_reason = ""
    v_coverage = [_coverage_item(
        k_rule_time_validity, mm_report.k_execution_completed, str_t01_result,
        opt_start, opt_end, None,
        n_finite if b_hard else n_total, str_t01_reason)]

    # MM-T02：连续性只在时间轴有效且有可信预期频率时核验。
    opt_threshold: Optional[float] = None
    opt_slow_fraction: Optional[float] = None
    opt_gap_count: Optional[int] = None
    opt_dropout_ratio: Optional[float] = None
    opt_period_deviation: Optional[float] = None
    if b_hard:
        v_coverage.append(_coverage_item(
            k_rule_time_continuity, mm_report.k_execution_insufficient,
            mm_report.k_result_unknown, opt_start, opt_end, None, n_total,
            "时间轴未通过 MM-T01 有效性检查，连续性未核验"))
    elif n_total < 2:
        v_coverage.append(_coverage_item(
            k_rule_time_continuity, mm_report.k_execution_insufficient,
            mm_report.k_result_unknown, opt_start, opt_end, None, n_total,
            f"样本不足两帧（{n_total} 帧），无可核验间隔"))
    elif opt_expected is None:
        f_p50, f_p95, _f_min, f_max = _percentiles_us(v_intervals)
        v_coverage.append(_coverage_item(
            k_rule_time_continuity, mm_report.k_execution_insufficient,
            mm_report.k_result_unknown, opt_start, opt_end, None, n_total,
            "无可信预期频率，仅报告实测分布："
            + _stats_text(n_total, len(v_intervals), f_p50, f_p95, f_max)))
    else:
        opt_threshold = max(k_gap_ratio * opt_expected, float(k_gap_floor_us))
        v_gaps: List[List[int]] = []
        v_gap_items: List[Dict[str, Any]] = []
        for n_pos, (n_prev, n_cur) in enumerate(v_intervals, start=1):
            n_dt = n_cur - n_prev
            if n_dt <= opt_threshold:
                continue
            v_gaps.append([n_prev, n_cur])
            v_gap_items.append({
                "reason": (f"第 {n_pos} 个间隔 {n_dt}µs 超过阈值 "
                           f"{opt_threshold:.0f}µs（前 {n_prev}µs → 当前 {n_cur}µs）"),
                "window_us": [n_prev, n_cur],
                "measure": {"value": n_dt, "unit": "us"},
                "threshold": {"value": opt_threshold, "unit": "us"},
            })
        n_slow = sum(1 for n_prev, n_cur in v_intervals
                     if (n_cur - n_prev) > k_slow_ratio * opt_expected)
        f_slow_fraction = n_slow / len(v_intervals)
        b_slow = f_slow_fraction > k_slow_fraction
        opt_gap_count = len(v_gaps)
        opt_slow_fraction = f_slow_fraction
        # 周期偏差与掉帧率：只在配置给出可信预期频率时评估，只作 P2 提示。
        f_p50_period = float(np.median([n_cur - n_prev
                                        for n_prev, n_cur in v_intervals]))
        f_period_deviation = (abs(f_p50_period - opt_expected) / opt_expected
                              if opt_expected > 0 else 0.0)
        opt_period_deviation = f_period_deviation
        b_period = f_period_deviation > k_period_tolerance_ratio
        arr_dt = np.asarray([n_cur - n_prev for n_prev, n_cur in v_intervals],
                            dtype=np.float64)
        arr_gap_mask = arr_dt > k_dropout_gap_ratio * opt_expected
        arr_spans = np.maximum(np.rint(arr_dt / opt_expected).astype(np.int64), 1)
        n_missing = int(np.sum((arr_spans - 1)[arr_gap_mask]))
        n_expected = int(n_total + n_missing)
        f_dropout_ratio = n_missing / max(1, n_expected)
        opt_dropout_ratio = f_dropout_ratio
        b_dropout = f_dropout_ratio >= k_dropout_hint_ratio
        v_issues += _capped_issues(
            k_rule_time_continuity, P2, v_gap_items, "连续性缺口",
            k_marks_mm_t02)
        if b_slow:
            v_issues.append(QcIssue(
                k_rule_time_continuity, P2,
                f"持续低频：{n_slow}/{len(v_intervals)} 个间隔"
                f"（{f_slow_fraction:.0%}）超过 2 × 预期 {opt_expected:.0f}µs",
                measure={"value": round(f_slow_fraction * 100.0, 4), "unit": "%"},
                threshold={"value": k_slow_fraction * 100.0, "unit": "%"},
                **k_marks_mm_t02))
        if b_period:
            v_issues.append(QcIssue(
                k_rule_time_continuity, P2,
                f"实测中位间隔 {f_p50_period:.0f}µs 与配置预期 "
                f"{opt_expected:.0f}µs 偏差 {f_period_deviation:.0%}"
                f"（阈值 {k_period_tolerance_ratio:.0%}）",
                window_us=[int(opt_start), int(opt_end)]
                if opt_start is not None and opt_end is not None else None,
                measure={"value": round(f_period_deviation * 100.0, 4),
                         "unit": "%"},
                threshold={"value": k_period_tolerance_ratio * 100.0,
                           "unit": "%"},
                **k_marks_mm_t02))
        if b_dropout:
            v_issues.append(QcIssue(
                k_rule_time_continuity, P2,
                f"掉帧率 {f_dropout_ratio:.1%}（按配置预期 "
                f"{opt_expected:.0f}µs 估算，提示阈值 {k_dropout_hint_ratio:.0%}）",
                window_us=[int(opt_start), int(opt_end)]
                if opt_start is not None and opt_end is not None else None,
                measure={"value": round(f_dropout_ratio * 100.0, 4), "unit": "%"},
                threshold={"value": k_dropout_hint_ratio * 100.0, "unit": "%"},
                **k_marks_mm_t02))
        b_finding = bool(v_gaps) or b_slow or b_period or b_dropout
        v_reason_parts: List[str] = []
        if v_gaps:
            v_reason_parts.append(f"实测缺口 {len(v_gaps)} 处（阈值 "
                                  f"{opt_threshold:.0f}µs）")
        if b_slow:
            v_reason_parts.append(f"持续低频 {f_slow_fraction:.0%} > 10%")
        if b_period:
            v_reason_parts.append(f"周期偏差 {f_period_deviation:.0%} > "
                                  f"{k_period_tolerance_ratio:.0%}")
        if b_dropout:
            v_reason_parts.append(f"掉帧率 {f_dropout_ratio:.1%} ≥ "
                                  f"{k_dropout_hint_ratio:.0%}")
        str_t02_reason = "；".join(v_reason_parts)
        v_coverage.append(_coverage_item(
            k_rule_time_continuity, mm_report.k_execution_completed,
            mm_report.k_result_finding if b_finding else mm_report.k_result_clear,
            opt_start, opt_end, v_gaps, n_total, str_t02_reason))

    return {
        "issues": v_issues,
        "hard_violation": b_hard,
        "coverage": v_coverage,
        "stats": _build_stats(n_total, n_finite, v_intervals, opt_expected,
                              opt_threshold, opt_slow_fraction, opt_gap_count,
                              opt_dropout_ratio, opt_period_deviation),
    }


def _valid_range(arr: np.ndarray, b_monotonic: bool, n_finite: int,
                 n_total: int) -> Tuple[Optional[int], Optional[int]]:
    """给出有效区间；只有全部有限、单调递增且非负时才返回起止微秒。"""
    if not b_monotonic or n_finite != n_total or n_finite == 0:
        return None, None
    n_start = int(np.rint(float(arr[0])))
    n_end = int(np.rint(float(arr[-1])))
    if n_start < 0 or n_end < n_start:
        return None, None
    return n_start, n_end


def _build_stats(n_total: int, n_finite: int,
                 v_intervals: Sequence[Tuple[int, int]],
                 opt_expected: Optional[float], opt_threshold: Optional[float],
                 opt_slow_fraction: Optional[float],
                 opt_gap_count: Optional[int],
                 opt_dropout_ratio: Optional[float] = None,
                 opt_period_deviation_ratio: Optional[float] = None
                 ) -> Dict[str, Any]:
    """实测间隔统计（微秒）；`gap_count=None` 表示缺口未核验而不是没有缺口。"""
    f_p50, f_p95, f_min, f_max = _percentiles_us(v_intervals)
    return {
        "sample_count": n_total,
        "finite_count": n_finite,
        "interval_count": len(v_intervals),
        "p50_us": f_p50,
        "p95_us": f_p95,
        "min_us": f_min,
        "max_us": f_max,
        "expected_interval_us": opt_expected,
        "threshold_us": opt_threshold,
        "slow_fraction": opt_slow_fraction,
        "gap_count": opt_gap_count,
        "dropout_ratio": opt_dropout_ratio,
        "period_deviation_ratio": opt_period_deviation_ratio,
    }
