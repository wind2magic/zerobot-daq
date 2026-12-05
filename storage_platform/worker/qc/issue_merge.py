"""把相邻窗口的同类 QC 问题合并成区间问题（问题数量控制）。

- 目标：must_handle 问题极多时（例如上百个相机/关节提示），把同一规则、同一流、
  同一事件、相邻窗口的问题合并成一条区间问题，避免报告被几千条同类问题撑爆，
  同时**不丢失**原始明细：明细仍写进 `qc/issues/**` 分块附件，由 `issues_ref`
  指向，供人工逐条查看。
- 分组键：`(rule, stream, event_id, severity, category, hard_reject,
  must_handle, training_impact, acceptable_limitation)`；没有合法 `window_us`
  的问题不合并、原样返回。
- 组内按 `(start, end, 原下标)` 排序；用 running max end 判定连通
  （`next.start - max(已见 end) <= max_gap_us`），合并为 `[最小 start, 最大 end]`。
  running max 保证包含/相交窗口不会因为只比较“上一个成员 end”而被误分裂。
- 窗口数域与服务端一致：端点必须是 `[0, 2^63-1]` 的微秒值；整数直接取值（不经
  float）、浮点半到偶数取整、负数与布尔/字符串/NaN 一律非法。归一规则不同会让
  服务端复算的投影与报告不一致，整份报告被拒。
- 模板成员是排序首成员（最早时间），输出位置是该组在原列表中最早的成员位置：
  两者可以不同。`merged_count` 为组内审核项条数之和，`reason` 追加“共 N 处”，
  其余结构化字段沿用模板成员；组内 `evidence_ids` 取稳定并集。
- 不跨事件、不跨流、不跨规则合并；未合并问题保持原相对顺序。
- 合并阈值默认 1 秒；纯函数、确定性，不读写文件、不访问网络。

计数口径：
- `merged_count`（投影字段）= 该投影覆盖的审核项条数；吸收条数 =
  `Σ(merged_count - 1)`。
- 原始明细条数 = `details` 长度（写出后即 `issues_ref.count`），三者不互相替代。
"""

from __future__ import annotations

import math
from typing import Any, Dict, List, Optional, Tuple

k_default_max_gap_us = 1_000_000

# 分组键的字段顺序；缺失按空串/None 归一，避免缺字段与显式空值被拆成两组。
#
# - `must_handle` / `training_impact` 必须进键：否则“需要处理/无需处理”或
#   “阻断训练/不阻断”的相邻窗口会被合成一条，投影只能取其中一个值，
#   等于隐藏 must_handle 或吞掉 blocks。
# - 前四个文本字段缺失与 None 都归一为空串（现行口径，生产 JSON 不写 None）；
#   `event_id` 的 None 与空串属不同组。
k_group_fields = ("rule", "stream", "event_id", "severity", "category",
                  "hard_reject", "must_handle", "training_impact",
                  "acceptable_limitation")


# 窗口端点的合法数域：微秒，闭区间 `[0, 2^63-1]`（与引擎 `mergedWindowValue` 的
# int64 上限一致）。超出即视为非法窗口、不参与合并，不做饱和或截断。
k_max_window_us = (1 << 63) - 1


def _round_half_even(f_value: float) -> int:
    """按半到偶数把非负有限浮点取整成整数；先判定边界再转换。

    Args:
        f_value: 非负有限浮点（微秒）。

    Returns:
        取整后的整数；`2^63` 及更大的值返回 `2^63`（调用方按数域上限判非法）。

    Note:
        与引擎 `mergedRoundHalfEven` 同一算法：floor 取整后按余数决定是否进位，
        余数恰为 0.5 时取偶。不用 `round(float)` 的隐式路径，也不用
        `std::nearbyint` 一类随舍入模式变化的结果，保证同一输入在任意节点得到同一值。
    """
    f_floor = float(math.floor(f_value))
    f_remainder = f_value - f_floor
    if f_remainder < 0.5:
        return int(f_floor)
    if f_remainder > 0.5:
        return int(f_floor) + 1
    return int(f_floor) if math.fmod(f_floor, 2.0) == 0.0 else int(f_floor) + 1


def _window_endpoint(opt_value: Any) -> Optional[int]:
    """把一个窗口端点按引擎同口径归一成非负整数微秒；非法返回 None。

    Args:
        opt_value: JSON 反序列化得到的端点值。

    Returns:
        非负整数微秒；非法端点返回 None（该问题不参与合并）。

    Note:
        - 布尔、字符串、null、对象与 NaN/Inf 都非法：引擎侧同样判为非法窗口。
        - 整数直接取值、不先转 float：超过 2^53 的整数转 float 会丢低位，归一后的
          窗口与引擎不同，合法报告会被复算判成不一致。
        - 浮点先拒负值再取整：`-0.4` 是非法端点，不能因为取整后等于 0 就当成 0 微秒。
        - 取整后超出 `[0, 2^63-1]` 或起大于止都非法，与引擎同一个域。
    """
    if isinstance(opt_value, bool):
        return None
    if isinstance(opt_value, int):
        n_value = opt_value
    elif isinstance(opt_value, float):
        if not math.isfinite(opt_value) or opt_value < 0.0:
            return None
        n_value = _round_half_even(opt_value)
    else:
        return None
    if n_value < 0 or n_value > k_max_window_us:
        return None
    return n_value


def _normalize_window(opt_window: Any) -> Optional[Tuple[int, int]]:
    """校验 `window_us` 为合法数域内有序的非负整数区间；不合法返回 None（不合并）。"""
    if not isinstance(opt_window, (list, tuple)) or len(opt_window) != 2:
        return None
    opt_start = _window_endpoint(opt_window[0])
    opt_end = _window_endpoint(opt_window[1])
    if opt_start is None or opt_end is None or opt_end < opt_start:
        return None
    return opt_start, opt_end


def _group_key(js_issue: Dict[str, Any]) -> Tuple[Any, ...]:
    """取分组键；module 级字段缺失统一为 None/空串，布尔保持三态。

    - `rule`/`severity`/`category`/`stream`：缺失与 None 都归一为空串。
    - `event_id`：缺失与 None 归一为 None，与空串属不同组。
    - `hard_reject`/`must_handle`/`acceptable_limitation`：原值取用，不做布尔化，
      因此 True、False、缺省三者互不同组。
    - `training_impact`：原值取用，`none`、`blocks` 与缺省互不同组。
    """
    js_out: List[Any] = []
    for str_field in k_group_fields:
        v_value = js_issue.get(str_field)
        if str_field in ("rule", "severity", "category", "stream"):
            js_out.append("" if v_value is None else str(v_value))
        elif str_field == "event_id":
            js_out.append(None if v_value is None else str(v_value))
        else:
            js_out.append(v_value)
    return tuple(js_out)


def _union_evidence(v_run: List[Dict[str, Any]]) -> Optional[List[str]]:
    """按原列表下标升序、成员内原序取 evidence_ids 的稳定并集。

    Args:
        v_run: 已按 `(start, end, 原下标)` 排序的成员。

    Returns:
        去重后的证据 ID 列表（首次出现保留）；全部成员都没有 `evidence_ids` 时返回
        None，由调用方省略该键（不写空数组，与 `QcIssue.to_json()` 一致）。

    Note:
        不能只沿用模板成员：被吸收成员的证据会因此不可达，审核端无法从投影跳回
        后段证据。并集按原下标排序而不按时间排序，保证同一组在不同输入顺序下
        得到同一结果。
    """
    v_ids: List[str] = []
    set_seen: set = set()
    for js_member in sorted(v_run, key=lambda js_member: js_member["index"]):
        v_own = js_member["issue"].get("evidence_ids")
        if not isinstance(v_own, (list, tuple)):
            continue
        for str_id in v_own:
            str_text = str(str_id)
            if str_text in set_seen:
                continue
            set_seen.add(str_text)
            v_ids.append(str_text)
    return v_ids or None


def _merged_issue(js_first: Dict[str, Any], n_start: int, n_end: int,
                  n_count: int, v_run: List[Dict[str, Any]]) -> Dict[str, Any]:
    """以排序首成员为模板生成合并后的区间问题。

    Args:
        js_first: 排序后的首成员（最早时间），作为字段模板。
        n_start: 组内最小起点。
        n_end: 组内最大终点。
        n_count: 组内审核项条数之和。
        v_run: 整组成员，用于并集证据。

    Note:
        投影只改 `window_us` / `merged_count` / `reason` / `evidence_ids`；其余字段
        沿用模板，组内其余取值相同由分组键保证。
    """
    js_out = dict(js_first)
    js_out["window_us"] = [int(n_start), int(n_end)]
    js_out["merged_count"] = int(n_count)
    str_reason = str(js_first.get("reason") or "")
    js_out["reason"] = f"{str_reason}（共 {n_count} 处）"
    opt_ids = _union_evidence(v_run)
    if opt_ids is not None:
        js_out["evidence_ids"] = opt_ids
    else:
        js_out.pop("evidence_ids", None)
    return js_out


def merge_issue_ranges(v_issues: Any,
                       max_gap_us: float = k_default_max_gap_us
                       ) -> Dict[str, Any]:
    """合并同类相邻窗口问题，保留全部原始明细。

    Args:
        v_issues: 已序列化的问题列表（`QcIssue.to_json()` 形状）。
        max_gap_us: 相邻窗口允许的最大间隔（微秒）；`next.start` 与已见最大 end 之差
            小于等于该值即并入同一区间。默认 1 秒。

    Returns:
        `{"issues": [...], "details": [...], "merged_count": n}`：
        - issues：合并后的报告内联列表；未合并问题原样保留，顺序按该组在原列表中
          最早的成员位置稳定排列。
        - details：全部原始问题（浅拷贝，保持原顺序），供分块附件使用。
        - merged_count：被吸收的审核项条数（`Σ(投影.merged_count - 1)`，0 表示未合并）。
          它不是原始明细条数：明细条数一律取 `len(details)` / `issues_ref.count`。

    Raises:
        ValueError: 问题集合不是数组、元素不是对象、元素已带 `merged_count`，或
            `max_gap_us` 非法。

    Note:
        - 只有窗口合法的问题参与合并；缺窗口/非法窗口的问题原样返回。
        - 输入只能是原始明细。元素带 `merged_count` 说明上游已投影过，再合并会把
          “审核项条数”与“明细条数”两个口径搅在一起，因此直接失败，不提供嵌套开关。
        - 组内按 `(起点, 终点, 原始位置)` 排序后用 running max end 连通，因此输入
          顺序不同但内容相同的集合得到相同区间。
        - 模板成员是排序首成员；输出位置是组内最早成员的位置，两者可以不同。
    """
    if v_issues is None:
        v_details: List[Dict[str, Any]] = []
    elif isinstance(v_issues, (str, bytes)) or not isinstance(v_issues, (list, tuple)):
        raise ValueError(f"问题集合必须是数组：{type(v_issues).__name__}")
    else:
        v_details = []
        for n_idx, js_issue in enumerate(v_issues):
            if not isinstance(js_issue, dict):
                raise ValueError("问题集合含非对象元素，无法合并")
            # 生产明细由 QcIssue.to_json() 产生，不含该键；出现即说明输入已被投影。
            if "merged_count" in js_issue:
                raise ValueError(
                    f"原始明细不能带 merged_count（下标 {n_idx}）：合并只接受未投影的问题")
            v_details.append(dict(js_issue))
    try:
        f_max_gap = float(max_gap_us)
    except (TypeError, ValueError) as exc:
        raise ValueError(f"max_gap_us 必须是数值：{max_gap_us!r}") from exc
    if not math.isfinite(f_max_gap) or f_max_gap < 0:
        raise ValueError(f"max_gap_us 必须是非负有限值：{max_gap_us!r}")

    # 按分组键收集可合并项；无合法窗口的项不参与。
    map_groups: Dict[Tuple[Any, ...], List[Dict[str, Any]]] = {}
    for n_idx, js_issue in enumerate(v_details):
        opt_window = _normalize_window(js_issue.get("window_us"))
        if opt_window is None:
            continue
        js_member = {"index": n_idx, "issue": js_issue,
                     "start": opt_window[0], "end": opt_window[1]}
        map_groups.setdefault(_group_key(js_issue), []).append(js_member)

    map_merged: Dict[int, Dict[str, Any]] = {}
    set_absorbed: set = set()
    for v_members in map_groups.values():
        v_sorted = sorted(v_members,
                          key=lambda js_member: (js_member["start"],
                                                 js_member["end"],
                                                 js_member["index"]))
        # running max end：包含/相交窗口（长窗口包住后面的短窗口）不能只与上一个
        # 成员的 end 比较，否则会被误拆成两段。
        v_runs: List[List[Dict[str, Any]]] = []
        v_current: List[Dict[str, Any]] = [v_sorted[0]]
        n_run_end = v_sorted[0]["end"]
        for js_member in v_sorted[1:]:
            if js_member["start"] - n_run_end <= f_max_gap:
                v_current.append(js_member)
                n_run_end = max(n_run_end, js_member["end"])
            else:
                v_runs.append(v_current)
                v_current = [js_member]
                n_run_end = js_member["end"]
        v_runs.append(v_current)
        for v_run in v_runs:
            if len(v_run) <= 1:
                continue
            # 明细未投影，每组内每条都是 1 个审核项。
            n_count = len(v_run)
            # 模板取时间排序首成员（窗口最早），输出位置取原列表最早成员（最小原
            # ordinal）：两者可以不同，投影锚定在原明细里出现最早的那条上。
            js_first = v_run[0]
            n_anchor = min(js_member["index"] for js_member in v_run)
            map_merged[n_anchor] = _merged_issue(
                js_first["issue"],
                min(js_member["start"] for js_member in v_run),
                max(js_member["end"] for js_member in v_run), n_count, v_run)
            for js_member in v_run:
                if js_member["index"] != n_anchor:
                    set_absorbed.add(js_member["index"])

    v_out: List[Dict[str, Any]] = []
    n_merged_count = 0
    for n_idx, js_issue in enumerate(v_details):
        if n_idx in set_absorbed:
            continue
        if n_idx in map_merged:
            v_out.append(map_merged[n_idx])
            n_merged_count += int(map_merged[n_idx]["merged_count"]) - 1
        else:
            v_out.append(js_issue)
    return {"issues": v_out, "details": v_details,
            "merged_count": n_merged_count}
