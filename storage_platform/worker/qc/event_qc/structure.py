"""结构检查：时间合法、越界、重复与互斥重叠（方案 §7.5、§8.5）。

- 平台在草稿保存/提交时已强制时间合法（422 invalid_annotation），这里只做防御性复核。
- 本模块产出 R01–R04；R08（时长异常）只有 `k_duration_outlier_ratio` 阈值，
  判定尚未接入，`scoring` 侧已按 R08 预留扣分。
- 事件按臂分组：`both` 与历史未标臂的事件同时覆盖左右两臂，不同臂可并行。
"""

from __future__ import annotations

from typing import Any, Dict, List

from .issue import P2, QcIssue

_OK = "ok"
# 时长异常的历史分布阈值（§7.5/§8.5 R08）：冷启动期无历史，用宽松比值触发 REVIEW。
k_duration_outlier_ratio = 5.0


def check_structure(v_events: List[Dict[str, Any]], n_duration_us: int,
                    map_type: Dict[str, str]) -> List[QcIssue]:
    """检查单个 episode 的事件时间结构，返回 R01–R03 问题。

    Args:
        v_events: 解析后的事件，含 `event_type`、`start_us`、`end_us`、`arm`、`kind`。
        n_duration_us: episode 时长（微秒）；<=0 表示未知，跳过越界上界判断。
        map_type: label_id → 事件类型。保留形参：事件类型已在上游写入 `event_type`，
            本模块不再用它做映射。

    Returns:
        `QcIssue` 列表，全部为 P2；无问题返回空列表。

    Note:
        时间缺失按 0 处理，因此缺 `start_us` 的区间事件会命中 R01，而不是被跳过。
    """
    v_issues: List[QcIssue] = []
    for js_ev in v_events:
        n_start = int(js_ev.get("start_us") or 0)
        n_end = int(js_ev.get("end_us") or 0)
        str_kind = str(js_ev.get("kind") or "interval")
        # R01 时间合法（防御性）。
        if str_kind == "interval" and n_start >= n_end:
            v_issues.append(QcIssue("R01", P2, "区间事件 start ≥ end",
                                    event_id=js_ev.get("event_id"), event_type=js_ev.get("event_type")))
        # R02 episode 越界（防御性）。
        if n_start < 0 or (n_duration_us > 0 and n_end > n_duration_us):
            v_issues.append(QcIssue("R02", P2, "事件时间超出 episode 时长",
                                    event_id=js_ev.get("event_id"),
                                    event_type=js_ev.get("event_type")))
    # R03 重复：同类型事件 temporal IoU > 0.8。
    v_issues.extend(_check_duplicates(v_events))
    return v_issues


def _iou(a_lo: int, a_hi: int, b_lo: int, b_hi: int) -> float:
    """两个半开区间的交并比；并集为 0（两个空区间）时返回 0.0。"""
    n_inter = max(0, min(a_hi, b_hi) - max(a_lo, b_lo))
    n_union = max(a_hi, b_hi) - min(a_lo, b_lo)
    return (n_inter / n_union) if n_union > 0 else 0.0


def _arm_scope(str_arm: str | None) -> frozenset[str]:
    """一条事件覆盖的臂集合：`both` 与未标臂都覆盖左右两臂。

    Args:
        str_arm: `left` / `right` / `both` / None。

    Returns:
        覆盖的臂集合。

    Note:
        未标臂与 `both` 不能当成第三个互不相交的分组，否则同一段区间挂在不同臂上时
        既不报重复也不报互斥重叠。
    """
    return frozenset(("left", "right")) if str_arm in (None, "", "both") else frozenset((str_arm,))


def _check_duplicates(v_events: List[Dict[str, Any]]) -> List[QcIssue]:
    """R03：同类型、臂范围相交、时间 IoU > 0.8 的事件对。

    Args:
        v_events: 解析后的事件。

    Returns:
        `QcIssue` 列表；每对只报一次，`event_id` 取较早的那个。

    Note:
        配对前按 `event_type` 过滤：类型不同、缺失或为 `SUBTASK` 的组合直接跳过，
        因此两条重叠的 `SUBTASK` 不报 R03。
    """
    v_issues: List[QcIssue] = []
    for i in range(len(v_events)):
        for j in range(i + 1, len(v_events)):
            a, b = v_events[i], v_events[j]
            if a.get("event_type") != b.get("event_type") or a.get("event_type") in (None, "SUBTASK"):
                continue
            if not (_arm_scope(a.get("arm")) & _arm_scope(b.get("arm"))):
                continue
            if _iou(int(a.get("start_us") or 0), int(a.get("end_us") or 0),
                    int(b.get("start_us") or 0), int(b.get("end_us") or 0)) > 0.8:
                v_issues.append(QcIssue(
                    "R03", P2, "同类型事件时间高度重叠（IoU>0.8）",
                    event_id=a.get("event_id"), event_type=a.get("event_type"),
                    jump_to_us=int(a.get("start_us") or 0)))
    return v_issues


def check_exclusive_overlap(v_events: List[Dict[str, Any]]) -> List[QcIssue]:
    """R04 非法重叠：同一臂内互斥阶段事件的区间相交（§7.5）。

    Args:
        v_events: 解析后的事件；只取 APPROACH / GRASP / LIFT / TRANSPORT / PLACE / RELEASE。

    Returns:
        `QcIssue` 列表，全部为 P2；`arm` 为重叠臂，两臂同时重叠时为 `both`。

    Note:
        `[a,b)` 与 `[b,c)` 紧邻不算相交。互斥范围按臂计算（per_arm），不同臂可并行。
    """
    v_phase = [e for e in v_events if e.get("event_type") in
               ("APPROACH", "GRASP", "LIFT", "TRANSPORT", "PLACE", "RELEASE")]
    v_issues: List[QcIssue] = []
    for i in range(len(v_phase)):
        for j in range(i + 1, len(v_phase)):
            a, b = v_phase[i], v_phase[j]
            set_overlap = _arm_scope(a.get("arm")) & _arm_scope(b.get("arm"))
            if not set_overlap:
                continue
            str_arm = next(iter(set_overlap)) if len(set_overlap) == 1 else "both"
            a_lo, a_hi = int(a.get("start_us") or 0), int(a.get("end_us") or 0)
            b_lo, b_hi = int(b.get("start_us") or 0), int(b.get("end_us") or 0)
            # 相交（非紧邻）。
            if a_lo < b_hi and b_lo < a_hi:
                v_issues.append(QcIssue(
                    "R04", P2, "互斥范围内事件区间相交",
                    event_id=a.get("event_id"), event_type=a.get("event_type"),
                    arm=str_arm, jump_to_us=a_lo))
    return v_issues
