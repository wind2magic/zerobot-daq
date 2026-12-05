"""Episode 三态判定：PASS / REVIEW / REJECT（方案 §8.2、§8.3）。

- REJECT 只来自数据完整性：时间戳损坏、关键传感器流缺失、视频损坏、掉帧或同步超限。
- 事件与物理证据冲突不直接 REJECT：可能是标注错、跟踪失败或阈值不准（§8.2）。
- ambiguous 结果不允许 PASS，强制 REVIEW（§8.3、§8.4）。
- 优先级 P0 物理冲突 > P1 边界严重 > P2 其余；同级按 QC 分升序，越不确定越先审（§9.5）。
"""

from __future__ import annotations

from typing import Any, Dict, List, Optional

from ..event_qc.issue import P0, P1, P2, severity_rank

k_decision_pass = "PASS"
k_decision_review = "REVIEW"
k_decision_reject = "REJECT"

# 提示级规则：生成处即标“提示、不阻断”（R20 未绑定标签、R23 任务指令待补齐），因此不进
# REVIEW 前缀集合：只在判定结果里单列 `hints`，不把 episode 从 PASS 降级。
k_rule_hint_prefixes = ("R20", "R23")
# R21 过期（标注/本体/规则/profile 摘要不匹配）：重跑前视为 REVIEW（§8.5）。
# R01–R04、R08 是结构类规则，命中即 REVIEW。采集端与上游契约允许它们真实出现（重复事件、
# 互斥重叠、时长异常），漏进前缀集合会让只命中它们的 episode 被判 PASS。
# R15（传感器同步/掉帧）按 §8.5 分两支：严重超限写进 `v_integrity`，由完整性分支直接
# REJECT；临界（3%–10% 掉帧等）以 R15 issue 进入本集合走 REVIEW，并在报告里留依据。
# 两支不混：严重问题不生成 issue，临界问题不进 integrity。`decide` 先判 integrity，
# 因此临界 issue 只有在没有硬错误时才会走到 REVIEW 分支。
k_rule_review_prefixes = ("R01", "R02", "R03", "R04", "R05", "R06", "R07", "R08",
                          "R09", "R10", "R11", "R12", "R13", "R14", "R15", "R16",
                          "R17", "R18", "R19", "R21", "R22", "R24")
# R15 同时是 REJECT 规则码（严重超限的完整性硬错误，§8.5）：它与 R15 的 REVIEW 支走不同
# 输入通道（`v_integrity` vs `v_issues`），不是重复归属。
k_rules_reject = ("R15",)


def has_integrity_error(v_integrity: List[str]) -> bool:
    """完整性硬错误列表是否非空；非空即 REJECT（§8.3）。

    Args:
        v_integrity: 完整性错误的文字说明。

    Returns:
        列表非空为 True。空列表表示没有硬错误，是否 REVIEW/PASS 由后续分支决定。
    """
    return bool(v_integrity)


def prioritize(v_issues: List[Any]) -> List[Any]:
    """按严重度、再按事件分升序排序问题。

    Args:
        v_issues: `QcIssue` 列表。

    Returns:
        新列表，不修改入参。

    Note:
        同级按 `s_event` 升序，分数越低越先审；`s_event` 缺失按 1.0 排在同级末尾（§9.5）。
    """
    return sorted(v_issues, key=lambda js: (severity_rank(js.severity),
                                            js.s_event if js.s_event is not None else 1.0))


def decide(v_issues: List[Any], v_event_scores: List[Dict[str, Any]],
           str_outcome: Optional[str], v_integrity: List[str],
           opt_min_core: Optional[float], b_stale: bool = False) -> Dict[str, Any]:
    """按 §8.3 流程图给出 episode 的三态判定与原因。

    Args:
        v_issues: QC 问题列表；按规则码前缀分成提示级与 REVIEW 级。
        v_event_scores: 逐事件评分。保留形参：核心事件最差分已由调用方算成
            `opt_min_core`，本函数不再遍历。
        str_outcome: 标注结果；`ambiguous` 不允许 PASS。
        v_integrity: 完整性硬错误；非空即 REJECT。
        opt_min_core: 核心事件最差 `S_event`（0–1），None 表示无核心事件可评。
        b_stale: QC 结论过期标记，为真时按 R21 追加一条 REVIEW 原因。

    Returns:
        `{decision, priority, reasons, hints}`。`hints` 为提示级原因，不影响判定；
        REVIEW 分支的 `reasons` 按 `prioritize` 排序，REJECT 分支为完整性错误原文。

    Note:
        先判完整性再判标注类问题，因此临界 R15 issue 只有在没有硬错误时才进入 REVIEW；
        REJECT 分支的 priority 固定 P2，P0 只表示物理冲突（§9.5）。
    """
    # 提示级问题单列（不影响判定；§5.3/§7.9 的"提示不阻断"）。
    v_hints = [js.reason for js in v_issues
               if str(js.rule)[:3] in k_rule_hint_prefixes]
    if has_integrity_error(v_integrity):
        # REJECT 走隔离池分支（方案 §8.3 流程图），不在 P0/P1/P2 的物理/边界分级里：
        # P0 只表示物理冲突（§9.5），完整性硬错误按 P2 排在同级。
        return {"decision": k_decision_reject, "priority": P2,
                "reasons": list(v_integrity), "hints": v_hints}

    # 标注类问题（边界/FSM/完整性/重叠/证据不足/结果缺失/绑定缺失/QC 过期）。
    v_review = [js for js in v_issues
                if str(js.rule)[:3] in k_rule_review_prefixes]
    # R21 过期或显式 stale → 视为 REVIEW（重跑前）。
    if b_stale:
        v_review = v_review + [type("I", (), {"rule": "R21", "severity": P2,
                                              "reason": "QC 结论过期，需重跑",
                                              "s_event": None})()]
    if v_review:
        str_priority = P2
        # P0：物理冲突（R10–R13 且 S_event < 0.65，已在 issue 里标 P0）。
        if any(js.severity == P0 for js in v_review):
            str_priority = P0
        elif any(js.severity == P1 for js in v_review):
            str_priority = P1
        return {"decision": k_decision_review, "priority": str_priority,
                "reasons": [js.reason for js in prioritize(v_review)], "hints": v_hints}

    # 无标注类问题：所有核心事件 S_event ≥ 0.85？
    if opt_min_core is not None and opt_min_core < 0.85:
        return {"decision": k_decision_review, "priority": P2,
                "reasons": [f"核心事件最差分 {opt_min_core:.2f} < 0.85"], "hints": v_hints}

    # 结果 = ambiguous 不允许 PASS（§8.3/§8.4）。
    if str_outcome == "ambiguous":
        # ambiguous 不由 R18 规则码产生，此分支单独强制 REVIEW。
        return {"decision": k_decision_review, "priority": P2,
                "reasons": ["结果为 ambiguous，不允许 PASS"], "hints": v_hints}

    return {"decision": k_decision_pass, "priority": P2, "reasons": [], "hints": v_hints}
