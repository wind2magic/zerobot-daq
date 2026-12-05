"""事件分与展示分（方案 §8.1、§8.3）。

- `S_event = Σ_c w_c·S_c / Σ_c w_c`（c 只取可用类别）在 `event_qc/physical.py` 计算。
- 本模块汇总五类报告分（结构/时间/物理/逻辑/完整性，0–100），只用于展示与统计。
- 判定只看门限与核心事件最差项（§8.3），不看报告分。
"""

from __future__ import annotations

from typing import Any, Dict, List, Optional


def report_scores(v_issues: List[Any], v_event_scores: List[Dict[str, Any]],
                  n_events: int) -> Dict[str, int]:
    """算五类报告分（0–100），仅用于展示。

    Args:
        v_issues: 本轮问题列表，按规则码前缀归类。
        v_event_scores: 逐事件评分；本函数当前未使用，保留以对齐调用方。
        n_events: 事件数；本函数当前未使用，保留以对齐调用方。

    Returns:
        五类分值的字典，每类为 100 减去命中条数的 10 倍，下限 0。

    Note:
        扣分权重是工程初值，按金标集校准；本函数不参与判定。
    """
    def _penalize(str_layer_rule_prefixes) -> int:
        """按规则码前缀统计命中条数并扣分。

        Args:
            str_layer_rule_prefixes: 该层的规则码前缀集合。

        Returns:
            100 减去命中条数的 10 倍，下限 0。
        """
        n_hits = sum(1 for js in v_issues
                     if str(js.rule)[:3] in str_layer_rule_prefixes)
        return max(0, 100 - 10 * n_hits)

    # 各层规则码（R01–R04 结构、R05–R08 时间、R10–R13/R17 物理、R09/R19/R22/R24 逻辑、
    # R14/R18/R20/R23 完整性）。
    n_structure = _penalize(("R01", "R02", "R03", "R04", "R08"))
    n_temporal = _penalize(("R05", "R06", "R07"))
    n_physical = _penalize(("R10", "R11", "R12", "R13", "R17"))
    n_logic = _penalize(("R09", "R19", "R22", "R24"))
    n_complete = _penalize(("R14", "R18", "R20", "R23"))
    return {"structure": n_structure, "temporal": n_temporal, "physical": n_physical,
            "logic": n_logic, "completeness": n_complete}


def min_core_score(v_event_scores: List[Dict[str, Any]]) -> Optional[float]:
    """取核心事件的最小事件分（§8.3）。

    Args:
        v_event_scores: 逐事件评分行，需带 `core`、`available` 与 `s_event`。

    Returns:
        核心事件的最小 `s_event`；完全没有核心事件时返回 None。

    Note:
        有核心事件却拿不到可用分时按 0.0 计：最不确定，必然触发 `< 0.85` 的 REVIEW。
        过滤后返回 None 会让门槛被静默跳过，零证据也能 PASS。
        None 只在完全没有核心事件时返回，对应 §11.2 的 `score: null`。
    """
    v_core = [js for js in v_event_scores if js.get("core")]
    if not v_core:
        return None
    v_scored = [float(js["s_event"]) for js in v_core
                if js.get("available") and js.get("s_event") is not None]
    if len(v_scored) < len(v_core):
        return 0.0
    return min(v_scored)
