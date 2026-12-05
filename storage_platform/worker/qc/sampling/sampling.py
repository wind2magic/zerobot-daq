"""抽检与置信区间报表（C-3，方案 §9.5/§10.2/§10.3）。

- 抽样比例：PASS 5%、REJECT 20%，冷启动全量；新机器人或高风险 10%–20%/30%，
  规则变更后 20%。
- 分层抽样按（任务 × 机器人 × 操作员）分层，并对 `S_event` 贴近阈值的样本过采样。
- Wilson 置信上界：`(p̂ + z²/2n + z·√(p̂(1−p̂)/n + z²/4n²)) / (1 + z²/n)`；
  0 错误时退化为 `3.84/(n+3.84)`，即 z=1.96 的上界。
- 盲审 10%：对随机 10% 的审核任务隐藏自动证据（§9.5）。
- `adjust_basis` 记录（§9.5）；训练边界模型只用 `visual`。
"""

from __future__ import annotations

import math
import random
from typing import Any, Dict, List, Optional

# 抽检比例初值（§10.2）。
k_sampling_pass_ratio = 0.05
k_sampling_reject_ratio = 0.20
k_sampling_pass_coldstart = 1.0
k_sampling_reject_coldstart = 1.0
k_coldstart_episodes = 100
k_blind_audit_ratio = 0.10
# S_event 贴近阈值的过采样窗（§10.2）。
k_threshold_pass = 0.85
k_threshold_conflict = 0.65
k_threshold_window = 0.05
# Wilson 置信水平（95% → z=1.96）。
k_z_95 = 1.96


def wilson_upper_bound(n_errors: int, n_total: int, f_z: float = k_z_95) -> Optional[float]:
    """算错误率的 Wilson 95% 置信上界（§10.2）。

    Args:
        n_errors: 审核发现的错误数。
        n_total: 审核样本数。
        f_z: 置信水平对应的 z 值，默认对应 95%。

    Returns:
        上界；`n_total` 为 0 时返回 None（没有样本就没有上界）。
    """
    if n_total <= 0:
        return None
    p = n_errors / n_total
    f_z2 = f_z * f_z
    f_denom = 1.0 + f_z2 / n_total
    f_center = p + f_z2 / (2 * n_total)
    f_spread = f_z * math.sqrt(p * (1 - p) / n_total + f_z2 / (4 * n_total * n_total))
    return (f_center + f_spread) / f_denom


def sampling_ratio(str_decision: str, n_pool_size: int) -> float:
    """按判定与是否冷启动返回抽检比例（§10.2 表）。

    Args:
        str_decision: 判定结果。
        n_pool_size: 该判定的样本总量，用于判定是否冷启动。

    Returns:
        0–1 的比例；REVIEW 恒为 1，全部进人工队列。
    """
    b_cold = n_pool_size < k_coldstart_episodes
    if str_decision == "PASS":
        return k_sampling_pass_coldstart if b_cold else k_sampling_pass_ratio
    if str_decision == "REJECT":
        return k_sampling_reject_coldstart if b_cold else k_sampling_reject_ratio
    return 1.0  # REVIEW 全部进人工队列


def is_near_threshold(opt_s_event: Optional[float]) -> bool:
    """判断 `S_event` 是否贴近阈值，用于过采样（§10.2）。

    Args:
        opt_s_event: 核心事件最差分；None 表示无可用分。

    Returns:
        True 表示落在 PASS 阈值或冲突阈值的窗口内。
    """
    if opt_s_event is None:
        return False
    return (abs(opt_s_event - k_threshold_pass) <= k_threshold_window
            or abs(opt_s_event - k_threshold_conflict) <= k_threshold_window)


def stratify(v_episodes: List[Dict[str, Any]]) -> Dict[str, List[Dict[str, Any]]]:
    """按（任务 × 机器人 × 操作员）分层（§10.2）。

    Args:
        v_episodes: episode 行；缺字段按 `unknown` 补齐。

    Returns:
        层键到 episode 列表的映射。
    """
    map_out: Dict[str, List[Dict[str, Any]]] = {}
    for js_ep in v_episodes:
        str_key = "|".join([str(js_ep.get("task") or "unknown"),
                            str(js_ep.get("robot") or "unknown"),
                            str(js_ep.get("operator") or "unknown")])
        map_out.setdefault(str_key, []).append(js_ep)
    return map_out


def select_sample(v_episodes: List[Dict[str, Any]], str_decision: str,
                  n_pool_size: int, f_ratio_override: Optional[float] = None) -> List[Dict[str, Any]]:
    """分层加过采样抽检：每层按比例取样，贴近阈值的样本优先（§10.2）。

    Args:
        v_episodes: 候选 episode 行。
        str_decision: 判定结果，决定默认比例。
        n_pool_size: 该判定的样本总量。
        f_ratio_override: 覆盖比例；None 时按判定取默认值。

    Returns:
        被选中的 episode 行。

    Note:
        选择结果是确定性的（按是否近阈值与 episode_index 排序），随机性由调用方在更大
        画布上实现，报表因此可复现。
    """
    f_ratio = f_ratio_override if f_ratio_override is not None else sampling_ratio(
        str_decision, n_pool_size)
    v_selected: List[Dict[str, Any]] = []
    for str_layer, v_layer in stratify(v_episodes).items():
        # 近阈值样本最容易漏检，排前面才能保证比例不足时也被抽中。
        v_sorted = sorted(v_layer, key=lambda js: (not is_near_threshold(js.get("s_event")),
                                                   js.get("episode_index", 0)))
        n_take = int(round(len(v_sorted) * f_ratio))
        if n_take == 0 and f_ratio > 0:
            n_take = 1  # 每层至少抽 1（非零比例时）
        v_selected.extend(v_sorted[:n_take])
    return v_selected


def blind_audit_flags(n_count: int, f_ratio: float = k_blind_audit_ratio,
                      n_seed: int = 0) -> List[bool]:
    """标记哪些审核任务做盲审：随机取 ratio 比例，至少 1 条（§9.5）。

    Args:
        n_count: 本轮审核任务数。
        f_ratio: 盲审比例。
        n_seed: 随机种子，通常由本批内容摘要派生。

    Returns:
        与任务等长的布尔列表，True 表示该任务隐藏自动证据。

    Note:
        不用固定步长：固定步长让"哪些任务会被盲审"可预测，评审者可据此绕过盲审。
        随机顺序由 seed 派生，同一 seed 可复现，便于对账。
    """
    if n_count <= 0:
        return []
    n_blind = max(1, int(round(n_count * f_ratio))) if f_ratio > 0 else 0
    n_blind = min(n_blind, n_count)
    v_out = [False] * n_count
    if n_blind == 0:
        return v_out
    v_order = list(range(n_count))
    random.Random(n_seed).shuffle(v_order)
    for n_index in v_order[:n_blind]:
        v_out[n_index] = True
    return v_out


def build_sampling_report(v_pass: List[Dict[str, Any]], v_reject: List[Dict[str, Any]],
                          n_audited_pass: int, n_errors_in_pass: int,
                          n_audited_reject: int, n_errors_in_reject: int) -> Dict[str, Any]:
    """构造抽检报表，给出漏检率与误杀率的 Wilson 上界（§10.2）。

    Args:
        v_pass: PASS 池。
        v_reject: REJECT 池。
        n_audited_pass: PASS 已审核数。
        n_errors_in_pass: PASS 审核发现的错误数。
        n_audited_reject: REJECT 已审核数。
        n_errors_in_reject: REJECT 审核发现的错误数。

    Returns:
        报表字典：池大小、审核数、错误数与两个上界，另附分层计数。
    """
    f_miss_upper = wilson_upper_bound(n_errors_in_pass, n_audited_pass)
    f_kill_upper = wilson_upper_bound(n_errors_in_reject, n_audited_reject)
    return {
        "pass_pool": len(v_pass),
        "reject_pool": len(v_reject),
        "pass_audited": n_audited_pass,
        "reject_audited": n_audited_reject,
        "pass_errors": n_errors_in_pass,
        "reject_errors": n_errors_in_reject,
        "miss_rate_upper_95": f_miss_upper,
        "false_kill_rate_upper_95": f_kill_upper,
        "blind_ratio": k_blind_audit_ratio,
        "layers": {k: len(v) for k, v in stratify(v_pass + v_reject).items()},
    }
