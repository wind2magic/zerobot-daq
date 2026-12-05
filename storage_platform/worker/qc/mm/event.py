"""新版事件合法性检查（MM-E01，方案 §6.4）。

- 只做基础合法性：时间越界、负时长、重复 ID、字段类型；`start=end` 的瞬时事件合法。
- 不要求整集六阶段齐全或固定顺序，不把事件类型重叠当冲突，不做整集物体一致性判断。
- 语义按稳定标签 ID 与冻结定义对应；未覆盖时报告语义覆盖不足，不猜事件含义。
- 冻结配置 `labels[]` 提供手臂要求与允许范围：`required` 缺手臂才报问题，`none` /
  `optional` 不强制；`allowed_arms` 只在手臂值合法时校验。
- `event_kind` 与时间关系不作为错误：契约只说明瞬时事件合法，未要求 start/end 必须
  相等；`start_definition` / `end_definition` 只用于证据与展示，不参与判断。
"""

from __future__ import annotations

from typing import Any, Dict, List, Optional, Sequence

from ..event_qc.issue import (QcIssue, k_attribution_raw, k_category_event,
                              k_category_semantics)

k_rule = "MM-E01"
k_arm_values = ("left", "right", "both")
k_arm_requirements = ("none", "required", "optional")
k_event_kinds = ("instant", "interval")
k_stream_event = "event"

# 事件合法性/手臂要求问题：原始标注事实、复核级；语义覆盖另标 semantics。
k_issue_marks: Dict[str, Any] = {
    "category": k_category_event,
    "hard_reject": False,
    "must_handle": True,
    "acceptable_limitation": False,
    "stream": k_stream_event,
    "attribution": k_attribution_raw,
}


def _is_int(value: Any) -> bool:
    return isinstance(value, int) and not isinstance(value, bool)


def _label_definitions(js_config_labels: Optional[Sequence[Dict[str, Any]]]
                       ) -> Dict[str, Dict[str, Any]]:
    """把冻结配置 `labels[]` 归一为 `label_id → 定义`。

    Note:
        缺少合法 `label_id` 的标签跳过，重复 ID 保留首条：这里不修正配置，
        只按可用定义检查；标签结构是否完整由配置校验负责。
    """
    map_out: Dict[str, Dict[str, Any]] = {}
    for js_label in js_config_labels or ():
        if not isinstance(js_label, dict):
            continue
        str_label_id = js_label.get("label_id")
        if isinstance(str_label_id, str) and str_label_id \
                and str_label_id not in map_out:
            map_out[str_label_id] = dict(js_label)
    return map_out


def _covered_labels(map_labels: Dict[str, Dict[str, Any]],
                    map_bindings: Optional[Dict[str, str]],
                    b_config: bool) -> set:
    """可用标签集合：有配置定义时以配置为准，否则沿用任务绑定表。

    Note:
        配置标签只有在 `event_kind` 非空时才算语义可用：定义不完整的标签不能被当成
        已覆盖，否则事件语义会被放行。
    """
    if not b_config:
        return set((map_bindings or {}).keys())
    return {str_label_id for str_label_id, js_label in map_labels.items()
            if isinstance(js_label.get("event_kind"), str)
            and js_label.get("event_kind")}


def _event_arm(js_attrs: Any) -> Optional[str]:
    """取事件里的合法手臂值；缺失、空值或非法值返回 None。"""
    if not isinstance(js_attrs, dict):
        return None
    v_arm = js_attrs.get("arm")
    if isinstance(v_arm, str) and v_arm.strip() and v_arm in k_arm_values:
        return v_arm
    return None


def _arm_missing(js_attrs: Any) -> bool:
    """事件是否缺少手臂信息；attrs 类型不合法时另行报错，不在这里重复计入。"""
    if js_attrs is None:
        return True
    if not isinstance(js_attrs, dict):
        return False
    v_arm = js_attrs.get("arm")
    return v_arm is None or (isinstance(v_arm, str) and not v_arm.strip())


def _label_issues(js_ev: Dict[str, Any], n_index: int,
                  map_labels: Dict[str, Dict[str, Any]],
                  opt_start_us: Optional[int]) -> List[QcIssue]:
    """按冻结标签定义检查手臂要求与允许范围。

    Args:
        js_ev: 原始事件对象。
        n_index: 事件在原始数组中的下标。
        map_labels: `label_id → 定义`。
        opt_start_us: 事件起点（微秒）；类型不合法时为 None。

    Returns:
        手臂相关的问题；未配置标签定义或事件标签不在配置里时不猜要求，返回空列表。

    Note:
        - `arm_requirement=required` 且手臂缺失才报 P2；`none` / `optional` 不强制。
        - `allowed_arms` 只在手臂值合法（left/right/both）时校验；非法值已由基础
          合法性检查报 P1，不重复计入。
    """
    if not map_labels:
        return []
    str_label_id = js_ev.get("label_id")
    if not isinstance(str_label_id, str) or str_label_id not in map_labels:
        return []
    js_label = map_labels[str_label_id]
    js_attrs = js_ev.get("attrs")
    if js_attrs is not None and not isinstance(js_attrs, dict):
        return []
    str_event_id = js_ev.get("event_id")
    str_ref = (f"事件 {str_event_id}"
               if isinstance(str_event_id, str) and str_event_id
               else f"第 {n_index} 个事件")
    # 带定位：证据回填与前端跳转都依赖 event_id/window_us；事件本身非法时留空。
    str_keep_id = str_event_id if isinstance(str_event_id, str) and str_event_id else None
    opt_start = js_ev.get("start_us")
    opt_end = js_ev.get("end_us")
    opt_window = ([int(opt_start), int(opt_end)]
                  if isinstance(opt_start, int) and not isinstance(opt_start, bool)
                  and isinstance(opt_end, int) and not isinstance(opt_end, bool)
                  and opt_start < opt_end else None)
    v_issues: List[QcIssue] = []
    if js_label.get("arm_requirement") == "required" and _arm_missing(js_attrs):
        v_issues.append(QcIssue(
            k_rule, "P2", f"{str_ref} 需要手臂信息但未提供",
            **k_issue_marks, jump_to_us=opt_start_us, event_id=str_keep_id,
            window_us=opt_window))
    v_allowed = js_label.get("allowed_arms")
    str_arm = _event_arm(js_attrs)
    if isinstance(v_allowed, list) and v_allowed and str_arm is not None \
            and str_arm not in v_allowed:
        v_issues.append(QcIssue(
            k_rule, "P2",
            f"{str_ref} 的手臂 {str_arm} 不在允许范围："
            f"{'、'.join(str(v_value) for v_value in v_allowed)}",
            **k_issue_marks, jump_to_us=opt_start_us, event_id=str_keep_id,
            window_us=opt_window))
    return v_issues


def check_event_basics(js_annotation: Dict[str, Any], v_events: List[Dict[str, Any]],
                       n_duration_us: int, map_bindings: Dict[str, str],
                       js_config_labels: Optional[Sequence[Dict[str, Any]]] = None
                       ) -> Dict[str, Any]:
    """检查事件基础合法性与冻结标签定义，并给出 MM-E01 覆盖。

    Args:
        js_annotation: 已提交标注对象（取原始 `events` 做字段类型校验）。
        v_events: `resolve_events` 解析后的事件，字段类型已被转换，仅用于定位。
        n_duration_us: 本集时长（微秒）；≤0 时不做越界判断。
        map_bindings: label_id 到事件类型的冻结绑定表。
        js_config_labels: 冻结配置的 `labels[]`；None 或空表示契约 0，只按
            `map_bindings` 判断语义覆盖，不检查手臂要求。

    Returns:
        `{"issues": [...], "coverage": {...}, "stats": {...}}`。覆盖项 execution/result
        与 `mm_report.make_coverage_item` 形状一致。

    Note:
        - 字段类型必须在原始事件上判断：`resolve_events` 会把 `start_us` 强转成 int，
          在转换后检查会漏掉字符串/布尔/浮点输入。
        - 配置 `labels` 非空时，未在配置中出现的 label_id 记语义覆盖不足（REVIEW）；
          否则沿用 `map_bindings` 的集合。
        - `event_kind` 与时间关系只计数不报错：`instant` 允许 start≠end，`interval`
          允许 start=end；缺少 `event_kind` 时不猜类型。
        - `start_definition` / `end_definition` 不影响判定，只供证据与人工展示。
    """
    v_raw = list(js_annotation.get("events") or [])
    v_issues: List[QcIssue] = []
    set_ids: Dict[str, int] = {}
    map_labels = _label_definitions(js_config_labels)
    b_config = bool(js_config_labels)
    n_kind_mismatch = 0
    n_arm_required_missing = 0
    n_arm_not_allowed = 0
    for n_index, js_ev in enumerate(v_raw):
        if not isinstance(js_ev, dict):
            v_issues.append(QcIssue(k_rule, "P1", f"第 {n_index} 个事件不是对象",
                                    **k_issue_marks))
            continue
        str_event_id = js_ev.get("event_id")
        if not isinstance(str_event_id, str) or not str_event_id:
            v_issues.append(QcIssue(k_rule, "P1", f"第 {n_index} 个事件缺少合法的 event_id",
                                    **k_issue_marks))
        elif str_event_id in set_ids:
            v_issues.append(QcIssue(k_rule, "P1",
                                    f"事件 ID 重复：{str_event_id}"
                                    f"（第 {set_ids[str_event_id]} 与第 {n_index} 个）",
                                    event_id=str_event_id, **k_issue_marks))
        else:
            set_ids[str_event_id] = n_index
        str_label = js_ev.get("label_id")
        if not isinstance(str_label, str) or not str_label:
            v_issues.append(QcIssue(k_rule, "P1", f"第 {n_index} 个事件缺少合法的 label_id",
                                    **k_issue_marks))
        n_start = js_ev.get("start_us")
        n_end = js_ev.get("end_us")
        if not _is_int(n_start) or not _is_int(n_end):
            v_issues.append(QcIssue(k_rule, "P1",
                                    f"第 {n_index} 个事件的起止时间必须是整数微秒",
                                    **k_issue_marks))
            continue
        if n_end < n_start:
            v_issues.append(QcIssue(k_rule, "P1",
                                    f"事件 {str_event_id or n_index} 时长为负："
                                    f"{n_start} > {n_end}",
                                    **k_issue_marks,
                                    jump_to_us=n_start, window_us=[n_start, n_end]))
        if n_duration_us > 0 and (n_start < 0 or n_end > n_duration_us):
            v_issues.append(QcIssue(k_rule, "P1",
                                    f"事件 {str_event_id or n_index} 超出本集时间范围："
                                    f"[{n_start}, {n_end}] 不在 [0, {n_duration_us}]",
                                    **k_issue_marks,
                                    jump_to_us=max(0, min(n_start, n_duration_us))))
        js_attrs = js_ev.get("attrs")
        if js_attrs is not None and not isinstance(js_attrs, dict):
            v_issues.append(QcIssue(k_rule, "P1",
                                    f"第 {n_index} 个事件的 attrs 必须是对象",
                                    **k_issue_marks))
        elif isinstance(js_attrs, dict) and "arm" in js_attrs and \
                js_attrs.get("arm") not in k_arm_values:
            v_issues.append(QcIssue(k_rule, "P1",
                                    f"第 {n_index} 个事件的 arm 取值非法："
                                    f"{js_attrs.get('arm')!r}",
                                    **k_issue_marks))
        # 冻结标签定义：手臂要求与允许范围（配置为空时不做任何推断）。
        v_label_issues = _label_issues(js_ev, n_index, map_labels, n_start)
        for js_issue in v_label_issues:
            if "需要手臂信息" in js_issue.reason:
                n_arm_required_missing += 1
            else:
                n_arm_not_allowed += 1
        v_issues += v_label_issues
        # event_kind 与时间关系只统计不报错：瞬时事件允许带时长，区间事件允许瞬时。
        js_label_def = (map_labels.get(str_label)
                        if isinstance(str_label, str) else None)
        str_kind = (js_label_def.get("event_kind")
                    if isinstance(js_label_def, dict) else None)
        if str_kind == "instant" and n_end != n_start:
            n_kind_mismatch += 1
        elif str_kind == "interval" and n_end == n_start:
            n_kind_mismatch += 1

    # 语义覆盖：配置 labels 优先；未提供时沿用任务绑定表。未覆盖标签不能判 PASS。
    set_covered = _covered_labels(map_labels, map_bindings, b_config)
    v_labels = [str(js_ev.get("label_id")) for js_ev in v_raw
                if isinstance(js_ev, dict) and isinstance(js_ev.get("label_id"), str)
                and js_ev.get("label_id")]
    v_unmapped = sorted({str_label for str_label in v_labels
                         if str_label not in set_covered})
    if v_labels and (not set_covered or v_unmapped):
        str_detail = "、".join(v_unmapped[:5])
        v_issues.append(QcIssue(
            k_rule, "P2",
            f"语义覆盖不足：{len(v_unmapped) if v_unmapped else len(set(v_labels))} 个标签未绑定"
            f"（{str_detail}）" if str_detail else "语义覆盖不足：没有可用的标签绑定",
            category=k_category_semantics, hard_reject=False, must_handle=True,
            acceptable_limitation=False, training_impact="blocks",
            stream=k_stream_event, attribution=k_attribution_raw,
            measure={"value": len(v_unmapped), "unit": "count"},
            unknown_facts=["事件语义", "事件起止含义"]))

    b_insufficient = bool(v_labels) and (not set_covered or bool(v_unmapped))
    js_coverage = {
        "stream": "event", "rule": k_rule,
        "execution": "completed",
        "result": ("finding" if v_issues else "clear"),
        "sample_count": len(v_raw),
        "reason": ("" if not v_issues else
                   f"{len(v_issues)} 条基础合法性或语义覆盖问题"),
    }
    if not v_raw:
        js_coverage["result"] = "clear"
        js_coverage["reason"] = "已提交空事件集"
    return {"issues": v_issues, "coverage": js_coverage,
            "insufficient": b_insufficient,
            "stats": {"event_count": len(v_raw),
                      "unmapped_label_count": len(v_unmapped),
                      "kind_time_mismatch_count": n_kind_mismatch,
                      "arm_required_missing_count": n_arm_required_missing,
                      "arm_not_allowed_count": n_arm_not_allowed}}
