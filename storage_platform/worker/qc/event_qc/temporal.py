"""证据时刻抽取与时间边界判定（方案 §7.4、§7.6）。

- 人工标的是语义边界，机器测的是运动学边界，两者存在系统性偏移。
- 比较对象为 `t_label` 与 `t_evidence + b`；`b` 初值 0，按金标集标定后随
  `qc_rule_version` 一起变更。
- 只消费特征序列，不读数据集；输入不合法一律抛 QcTemporalError。
"""

from __future__ import annotations

from typing import Any, Dict, Optional, Tuple

import numpy as np

# 时间边界容差（§7.6）：τ_pass = max(100ms, 3·Δt_max, 2·σ_sync)；
# τ_severe = max(250ms, 6·Δt_max, 4·σ_sync)。缺 `b` 标定时为 0。
k_tau_pass_floor_ms = 100.0
k_tau_severe_floor_ms = 250.0

# RELEASE 证据规则（§6.1）：语义目标是窗口内首次显著上升的左端采样时刻
# （n_lo + v_inc[0]，与 GRASP 首次下降共用同一 np.diff 左端约定，阈值 1e-6）；
# 最后一次上升是旧算法，只作离线对照。
# - 生产默认仍取 k_release_rule_legacy：金标未验收前不得切换（门槛 G2，无数据不启用）。
# - 换用 first_rise 需先有 release_golden 的 verified 结论，并单独提高 qc_rule_version。
# - 切换时阈值、噪声滤波、偏移 b、平台期与事件窗口都不随之改动。
k_release_rule_first = "first_rise"
k_release_rule_legacy = "legacy_last_rise"
k_release_rule_active = k_release_rule_legacy
k_release_rules = (k_release_rule_first, k_release_rule_legacy)
# 显著性阈值：小于它不计为上升/下降。
k_rise_epsilon = 1e-6


class QcTemporalError(ValueError):
    """时间证据输入不合法：长度不匹配、窗口越界或未知规则。

    静默截断会让证据落在错误帧上，产出看似正常却错误的判定，故一律抛错。
    """


def tolerances_ms(dt_max_ms: float, sigma_sync_ms: float) -> Tuple[float, float]:
    """按采样周期与同步误差算时间边界容差（§7.6）。

    Args:
        dt_max_ms: 采样周期的最大间隔（毫秒）。
        sigma_sync_ms: 同步误差标准差（毫秒）。

    Returns:
        `(τ_pass, τ_severe)`，单位毫秒；两者都取固定下限与实测值的较大者。
    """
    f_pass = max(k_tau_pass_floor_ms, 3.0 * dt_max_ms, 2.0 * sigma_sync_ms)
    f_severe = max(k_tau_severe_floor_ms, 6.0 * dt_max_ms, 4.0 * sigma_sync_ms)
    return f_pass, f_severe


def release_start_index(arr_d: np.ndarray, str_rule: str) -> Optional[int]:
    """返回 RELEASE 证据上升左端在 np.diff 轴上的索引，无上升时为 None。

    Args:
        arr_d: 夹爪开度序列的一阶差分（np.diff 结果）。
        str_rule: 证据规则，取 k_release_rules 之一。

    Returns:
        显著上升的左端索引；无显著上升返回 None。

    Raises:
        QcTemporalError: 规则不在 k_release_rules 内。

    Note:
        first_rise 取首次显著上升（v_inc[0]，§6.1 目标语义）；legacy_last_rise 取最后
        一次，仅作离线对照。
    """
    if str_rule not in k_release_rules:
        raise QcTemporalError(f"未知的 RELEASE 证据规则：{str_rule!r}")
    v_inc = np.where(arr_d > k_rise_epsilon)[0]
    if not v_inc.size:
        return None
    return int(v_inc[0] if str_rule == k_release_rule_first else v_inc[-1])


def evidence_times_ms(arr_gripper: Optional[np.ndarray], n_start: int, n_end: int,
                      arr_frame_us: np.ndarray,
                      str_release_rule: str = k_release_rule_active) -> Dict[str, Any]:
    """从夹爪开度序列抽取 GRASP/RELEASE 的运动学边界（§7.4）。

    Args:
        arr_gripper: 夹爪开度序列；None 表示该臂无此特征。
        n_start: 事件窗口起点帧索引（含）。
        n_end: 事件窗口终点帧索引（不含）。
        arr_frame_us: 逐帧微秒时间戳，长度必须与 arr_gripper 一致。
        str_release_rule: RELEASE 证据规则，默认取生产规则。

    Returns:
        含 `available` 的字典；可用时另给 `grasp_start_us` 与 `release_start_us`，
        窗口内无对应边界时该键不出现。

    Raises:
        QcTemporalError: 时间戳与特征长度不匹配，或窗口越界。
    """
    if arr_gripper is None or arr_frame_us.size == 0:
        return {"available": False}
    # 长度不匹配即输入错误：证据索引同时落在两条轴上，长度不同会让时刻错位。
    if arr_gripper.size != arr_frame_us.size:
        raise QcTemporalError(
            f"时间戳与夹爪特征长度不匹配：frame_us={arr_frame_us.size} qpos={arr_gripper.size}")
    if n_end <= n_start:
        return {"available": False}
    if n_start < 0 or n_end > arr_gripper.size:
        raise QcTemporalError(
            f"事件窗口越界：[{n_start}, {n_end}) 超出帧数 {arr_gripper.size}")
    arr_seg = arr_gripper[n_start:n_end]
    arr_d = np.diff(arr_seg)
    js_out: Dict[str, Any] = {"available": True}
    # 下降起点同样取左端，与 RELEASE 的 np.diff 约定保持一致。
    v_dec = np.where(arr_d < -k_rise_epsilon)[0]
    if v_dec.size:
        n_grasp_start = n_start + int(v_dec[0])
        js_out["grasp_start_us"] = int(arr_frame_us[n_grasp_start])
    # 无上升不给证据：没有上升时不写键，而不是兜底到窗口端点。
    n_release_start = release_start_index(arr_d, str_release_rule)
    if n_release_start is not None:
        js_out["release_start_us"] = int(arr_frame_us[n_start + n_release_start])
    return js_out


def temporal_check(f_label_start_us: int, f_label_end_us: int,
                   f_evidence_start_us: Optional[int], f_evidence_end_us: Optional[int],
                   f_dt_max_ms: float, f_sigma_sync_ms: float,
                   f_b_start_ms: float = 0.0, f_b_end_ms: float = 0.0) -> Dict[str, Any]:
    """判定时间边界偏差，给出有符号误差、temporal_iou 与规则码 R05/R06/R07。

    Args:
        f_label_start_us: 人工标注的事件起点（微秒）。
        f_label_end_us: 人工标注的事件终点（微秒）。
        f_evidence_start_us: 机器证据起点（微秒）；None 表示无证据。
        f_evidence_end_us: 机器证据终点（微秒）；None 时只判起点。
        f_dt_max_ms: 采样周期最大间隔（毫秒）。
        f_sigma_sync_ms: 同步误差标准差（毫秒）。
        f_b_start_ms: 起点标定偏移（毫秒），默认 0。
        f_b_end_ms: 终点标定偏移（毫秒），默认 0。

    Returns:
        含 `available`、两侧容差、有符号误差、`temporal_iou` 与 `rule` 的字典；
        证据缺失时 `available` 为 False，误差与 IoU 均为 None。
    """
    f_pass, f_severe = tolerances_ms(f_dt_max_ms, f_sigma_sync_ms)
    js_out: Dict[str, Any] = {"tau_pass_ms": f_pass, "tau_severe_ms": f_severe,
                              "start_error_ms": None, "end_error_ms": None,
                              "temporal_iou": None, "rule": None}
    if f_evidence_start_us is None:
        js_out["available"] = False
        return js_out
    js_out["available"] = True
    f_err_start = (f_label_start_us - (f_evidence_start_us + f_b_start_ms * 1000.0)) / 1000.0
    js_out["start_error_ms"] = f_err_start
    if f_evidence_end_us is not None:
        f_err_end = (f_label_end_us - (f_evidence_end_us + f_b_end_ms * 1000.0)) / 1000.0
        js_out["end_error_ms"] = f_err_end
        f_max = max(abs(f_err_start), abs(f_err_end))
        # IoU 以区间并集为分母；零长度区间按 0 计，避免除零。
        n_inter = max(0, min(f_label_end_us, f_evidence_end_us) -
                      max(f_label_start_us, f_evidence_start_us))
        n_union = max(f_label_end_us, f_evidence_end_us) - min(f_label_start_us,
                                                               f_evidence_start_us)
        js_out["temporal_iou"] = (n_inter / n_union) if n_union > 0 else 0.0
    else:
        f_max = abs(f_err_start)
    if f_max <= f_pass:
        js_out["rule"] = "R05"
    elif f_max <= f_severe:
        js_out["rule"] = "R06"
    else:
        js_out["rule"] = "R07"
    return js_out
