"""事件序列（FSM）与语义一致性规则。

- 覆盖 R09、R14、R18–R24（方案 §7.8/§7.9、§8.5）。
- FSM 违规属于标注问题，判 REVIEW；回环与重试不拒绝（§5.4）。
- 含恢复行为的失败/重试数据有价值，不能只因多一次重抓就判失败。
- 本模块只产出 QcIssue；规则码到判定的映射在 decision 层。
"""

from __future__ import annotations

from typing import Any, Dict, List, Optional

from .issue import P2, QcIssue

# 结果四值（§6.3/§11.1）。
k_outcomes = {"success", "partial_success", "failure", "ambiguous", None}
# 失败原因受控词表（§6.3）。
k_failure_reasons = {
    "missed_grasp", "slip", "wrong_object", "wrong_place", "collision", "occlusion",
    "out_of_reach", "planning_error", "operator_error", "hardware_error", "unknown",
}


def _event_order(v_events: List[Dict[str, Any]]) -> List[Dict[str, Any]]:
    """抽出阶段事件并按 (start_us, end_us) 升序排列，供 FSM 转移检查使用。

    Args:
        v_events: 已解析的 QC 事件。

    Returns:
        只含 APPROACH/GRASP/LIFT/TRANSPORT/PLACE/RELEASE 的事件；缺时间戳按 0 参与排序。
    """
    v_phase = [e for e in v_events if e.get("event_type") in
               ("APPROACH", "GRASP", "LIFT", "TRANSPORT", "PLACE", "RELEASE")]
    v_phase.sort(key=lambda e: (int(e.get("start_us") or 0), int(e.get("end_us") or 0)))
    return v_phase


def check_sequence(v_events: List[Dict[str, Any]], js_template: Dict[str, Any]) -> List[QcIssue]:
    """R09：FSM 非法转移与重抓次数超限，按臂分别检查（§7.8）。

    Args:
        v_events: 已解析的 QC 事件。
        js_template: 任务模板，取 `allowed_transitions` 与 `max_attempts`。

    Returns:
        R09 问题列表；上一状态未登记转移、或 `max_attempts` 未给正数时，对应分支不判。
    """
    v_issues: List[QcIssue] = []
    map_trans = js_template.get("allowed_transitions") or {}
    map_max = js_template.get("max_attempts") or {}
    # 双臂各自成序列：跨臂相邻事件不构成一次状态转移。
    map_arms: Dict[str, List[Dict[str, Any]]] = {}
    for js_ev in _event_order(v_events):
        map_arms.setdefault(str(js_ev.get("arm") or "both"), []).append(js_ev)
    for str_arm, v_seq in map_arms.items():
        for i in range(1, len(v_seq)):
            str_prev = str(v_seq[i - 1].get("event_type"))
            str_cur = str(v_seq[i].get("event_type"))
            v_allowed = map_trans.get(str_prev)
            if v_allowed is not None and str_cur not in v_allowed:
                v_issues.append(QcIssue(
                    "R09", P2, f"非法状态转移 {str_prev} → {str_cur}",
                    event_id=v_seq[i].get("event_id"), event_type=str_cur, arm=str_arm,
                    jump_to_us=int(v_seq[i].get("start_us") or 0)))
        # 上限为 0 表示模板未登记重抓上限，此时不判超限。
        n_grasp = sum(1 for e in v_seq if e.get("event_type") == "GRASP")
        n_limit = int(map_max.get("GRASP") or 0)
        if n_limit > 0 and n_grasp > n_limit:
            v_issues.append(QcIssue(
                "R09", P2, f"重抓次数 {n_grasp} 超过上限 {n_limit}", event_type="GRASP",
                arm=str_arm))
    return v_issues


def check_completeness(v_events: List[Dict[str, Any]], js_template: Dict[str, Any],
                       js_episode: Optional[Dict[str, Any]]) -> List[QcIssue]:
    """R14 必需事件缺失、R18 结果字段不完整、R23 任务指令缺位（提示级）。

    Args:
        v_events: 已解析的 QC 事件。
        js_template: 任务模板，`required` 列出必需的事件类型。
        js_episode: 标注的 episode 记录；允许为 None。

    Returns:
        R14/R18/R23 问题列表；R23 为提示级，不改变判定。
    """
    v_issues: List[QcIssue] = []
    set_types = {str(e.get("event_type")) for e in v_events}
    v_required = list(js_template.get("required") or [])
    v_missing = [t for t in v_required if t not in set_types]
    # 已提交空集按缺失全部必需事件处理，不能当作"无事件可查"放行（§7.9）。
    if v_missing:
        v_issues.append(QcIssue("R14", P2, "缺失必需事件：" + ", ".join(v_missing),
                                jump_to_us=0))
    js_episode = js_episode or {}
    str_outcome = js_episode.get("outcome")
    v_failures = js_episode.get("failures") or []
    # 失败/部分成功却无 failures[] 无法追责，与 outcome 缺失同级处理。
    if str_outcome in (None, "null"):
        v_issues.append(QcIssue("R18", P2, "outcome 缺失（标注设计要求必填）"))
    elif str_outcome in ("failure", "partial_success") and not v_failures:
        v_issues.append(QcIssue("R18", P2, "结果为失败/部分成功但缺少 failures[]"))
    # instruction 为空只占位提示（R23），不阻断本集判定。
    js_instr = js_episode.get("instruction")
    str_text = (js_instr or {}).get("text") if isinstance(js_instr, dict) else None
    if not str_text:
        v_issues.append(QcIssue("R23", P2, "任务指令待采集端补齐（instruction_pending）"))
    return v_issues


def check_semantics(v_events: List[Dict[str, Any]], js_episode: Optional[Dict[str, Any]],
                    map_bindings: Dict[str, str], js_template: Dict[str, Any]) -> List[QcIssue]:
    """R20 未绑定标签、R22 抓放链 object_id 不一致、R19 阶段事件未归属子任务。

    Args:
        v_events: 已解析的 QC 事件。
        js_episode: 标注的 episode 记录；本函数当前未使用，保留以对齐调用方。
        map_bindings: label_id 到事件类型的绑定表。
        js_template: 任务模板；本函数当前未使用，保留以对齐调用方。

    Returns:
        R20/R22/R19 问题列表，均为提示或可选级。
    """
    v_issues: List[QcIssue] = []
    # 绑定表可能滞后于标注，未绑定 label_id 只提示，不阻断（§5.3）。
    for js_ev in v_events:
        str_label = js_ev.get("label_id")
        if str_label and str_label not in map_bindings:
            v_issues.append(QcIssue("R20", P2, f"未绑定的 label_id：{str_label}",
                                    event_id=js_ev.get("event_id")))
    # 抓放链跨多个 object_id，说明标注指向了不同物体，链本身可疑。
    v_object_ids = [e.get("object_id") for e in v_events
                    if e.get("event_type") in ("GRASP", "LIFT", "TRANSPORT", "PLACE", "RELEASE")
                    and e.get("object_id")]
    if len(set(v_object_ids)) > 1:
        v_issues.append(QcIssue("R22", P2,
                                "同一抓放链上的 object_id 不一致：" + ", ".join(sorted(set(v_object_ids)))))
    # 未落在任何 SUBTASK 区间内的阶段事件无法归属子任务（§7.9）。
    v_subtasks = [e for e in v_events if e.get("event_type") == "SUBTASK"]
    if v_subtasks:
        for js_ev in v_events:
            if js_ev.get("event_type") not in ("APPROACH", "GRASP", "LIFT", "TRANSPORT",
                                               "PLACE", "RELEASE"):
                continue
            b_inside = any(int(s.get("start_us") or 0) <= int(js_ev.get("start_us") or 0)
                           and int(js_ev.get("end_us") or 0) <= int(s.get("end_us") or 0)
                           for s in v_subtasks)
            if not b_inside:
                v_issues.append(QcIssue("R19", P2, "阶段事件不在任何 SUBTASK 内",
                                        event_id=js_ev.get("event_id"),
                                        event_type=js_ev.get("event_type")))
    return v_issues


def check_collection_mode(js_episode: Optional[Dict[str, Any]],
                          js_report: Dict[str, Any]) -> List[QcIssue]:
    """R24：`collection_mode` 与 `control_mode` 统计自相矛盾（§8.5）。

    Args:
        js_episode: 标注的 episode 记录；允许为 None。
        js_report: 内转报告，读 `provenance.control_mode_summary` 与控制模式声明。

    Returns:
        R24 问题列表；未声明 `collection_mode` 时返回空列表。

    Note:
        当前采集器 `control_mode` 恒 1、`gate` 恒 0（§4.0），不能据单帧推断控制模式：
        声明 hil_intervention 却整集恒值、或声明 teleop_only 却出现 0，都算矛盾。
    """
    js_prov = js_report.get("provenance") or {}
    js_control = js_prov.get("control_mode_summary") or {}
    str_collection = (js_episode or {}).get("collection_mode") or js_prov.get("collection_mode")
    if not str_collection:
        return []
    v_issues: List[QcIssue] = []
    b_constant = bool(js_control.get("constant"))
    if str_collection == "hil_intervention" and b_constant:
        v_issues.append(QcIssue("R24", P2,
                                "声明 hil_intervention 但 control_mode 整集恒值（先查采集侧声明）"))
    if str_collection == "teleop_only" and js_control.get("has_zero"):
        v_issues.append(QcIssue("R24", P2, "声明 teleop_only 但 control_mode 出现 0"))
    return v_issues
