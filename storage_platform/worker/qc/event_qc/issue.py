"""QC 问题对象与严重度排序（方案 §8.5 规则字典、§11.3 报告 `issues[]`）。

- 每条问题带规则码、严重度与证据时间段，供审核界面跳转（§9.4）。
- 值为 None 的字段不写进 JSON：报告里不出现空键，下游按“缺键即无此信息”处理。
- 严重度决定审核队列优先级，排序口径见 `decision.prioritize`（§9.5）。

新版问题语义（实施计划 §7.2/§8.1）：类别、是否硬拒绝、是否必须处理、是否允许接受
限制、训练影响与待确认事实都是可选字段，只有被显式标记的问题才写进 JSON。旧 schema=1
报告因此保持原字段集合，不会因为类里多了字段而出现空键。
"""

from __future__ import annotations

import math
from dataclasses import dataclass
from typing import Any, Dict, List, Optional, Tuple

# 严重度（影响审核队列优先级，§9.5）。
P0 = "P0"  # 物理冲突
P1 = "P1"  # 边界严重
P2 = "P2"  # 其余

# 问题类别（§7.2“规则 ID、类别”）：按问题来源划分，不按严重度划分。
k_category_integrity = "integrity"
k_category_camera = "camera"
k_category_arm = "arm"
k_category_gripper = "gripper"
k_category_event = "event"
k_category_semantics = "semantics"
k_category_time = "time"
k_category_values = (
    k_category_integrity,
    k_category_camera,
    k_category_arm,
    k_category_gripper,
    k_category_event,
    k_category_semantics,
    k_category_time,
)

# 问题归因（评审 P2.7）：raw=原始输入事实，derived=派生产物事实，
# unknown=无法判断来源；读取失败不得标 derived。
k_attribution_raw = "raw"
k_attribution_derived = "derived"
k_attribution_unknown = "unknown"
k_attribution_values = (k_attribution_raw, k_attribution_derived,
                        k_attribution_unknown)

# 训练影响：none 表示可接受限制后仍可交付，blocks 表示阻断训练用途（§8.2）。
k_training_impact_none = "none"
k_training_impact_blocks = "blocks"
k_training_impact_values = (k_training_impact_none, k_training_impact_blocks)

# 规则码 → (类别, 是否必须人工处理)。
#
# - 提示级 R20/R23 不阻断判定，必须处理为 False（与 `decision.k_rule_hint_prefixes`
#   同源）；其余 REVIEW 级规则必须处理才能通过。
# - 类别按规则所属层划分：结构/序列/完整性/物理/证据→event，绑定/语义/采集→semantics，
#   边界与时长→time，数据完整性→integrity。
# - 这里不推断是否硬拒绝或允许接受限制：同一条 R15 既可能是硬损坏，也可能只是临界掉帧。
k_rule_semantics: Dict[str, Tuple[str, bool]] = {
    "R01": (k_category_event, True),
    "R02": (k_category_event, True),
    "R03": (k_category_event, True),
    "R04": (k_category_event, True),
    "R06": (k_category_time, True),
    "R07": (k_category_time, True),
    "R08": (k_category_event, True),
    "R09": (k_category_event, True),
    "R10": (k_category_event, True),
    "R11": (k_category_event, True),
    "R12": (k_category_event, True),
    "R13": (k_category_event, True),
    "R14": (k_category_event, True),
    "R15": (k_category_integrity, True),
    "R16": (k_category_semantics, True),
    "R17": (k_category_event, True),
    "R18": (k_category_semantics, True),
    "R19": (k_category_event, True),
    "R20": (k_category_semantics, False),
    "R21": (k_category_semantics, True),
    "R22": (k_category_semantics, True),
    "R23": (k_category_semantics, False),
    "R24": (k_category_semantics, True),
    "MM-T01": (k_category_time, True),
    "MM-T02": (k_category_time, True),
}


def _normalize_metric(js_value: Any, str_name: str) -> Optional[Dict[str, Any]]:
    """校验测量值/阈值对象 `{value, unit}`，返回规范化副本。

    Args:
        js_value: None 或 `{"value": number|str|None, "unit": str}`。
        str_name: 字段名，用于错误信息。

    Returns:
        `{"value": ..., "unit": ...}` 或 None。

    Raises:
        ValueError: 不是对象、含未知键、`unit` 不是非空字符串，或 `value` 不是
            有限数/字符串/None。
    """
    if js_value is None:
        return None
    if not isinstance(js_value, dict):
        raise ValueError(f"{str_name} 必须是对象或 None：{js_value!r}")
    set_unknown = set(js_value) - {"value", "unit"}
    if set_unknown:
        raise ValueError(f"{str_name} 含未知字段：{sorted(set_unknown)}")
    str_unit = js_value.get("unit")
    if not isinstance(str_unit, str) or not str_unit:
        raise ValueError(f"{str_name}.unit 必须是非空字符串：{str_unit!r}")
    v_value = js_value.get("value")
    if v_value is not None and not isinstance(v_value, str):
        if isinstance(v_value, bool) or not isinstance(v_value, (int, float)) \
                or not math.isfinite(float(v_value)):
            raise ValueError(
                f"{str_name}.value 必须是有限数、字符串或 None：{v_value!r}")
    return {"value": v_value, "unit": str_unit}


@dataclass
class QcIssue:
    """一条 QC 问题。

    `s_event` 为 0–1 的事件分，缺失表示该问题不依赖分数；`jump_to_us` 与 `window_us`
    是微秒时间点与 `[起, 止]` 窗口，供界面定位；`arm` 取 `left` / `right` / `both`，
    缺省表示不区分臂。

    `category` 等问题语义字段（§7.2）缺省为 None：未标记的问题不写 JSON 新键，
    旧报告逐字节兼容。`hard_reject` 只对已证实的原始数据硬损坏为 True；
    `acceptable_limitation` 只对后端允许人工接受限制的局部问题为 True。

    结构化定位与测量字段（评审 P2.7）：`stream` 定位到流（如 `cameras/head`、
    `arm/left`、`time_axis`、`event`），`camera` 只用于相机问题；`measure` /
    `threshold` 是 `{value, unit}`（单位必须显式）；`evidence_ids` 引用证据附件；
    `attribution` 区分原始/派生归因。以上都缺省为 None，不写进旧报告。
    """

    rule: str
    severity: str
    reason: str
    event_id: Optional[str] = None
    event_type: Optional[str] = None
    s_event: Optional[float] = None
    jump_to_us: Optional[int] = None
    window_us: Optional[List[int]] = None
    arm: Optional[str] = None
    category: Optional[str] = None
    hard_reject: Optional[bool] = None
    must_handle: Optional[bool] = None
    acceptable_limitation: Optional[bool] = None
    training_impact: Optional[str] = None
    unknown_facts: Optional[List[str]] = None
    pending_confirmation: Optional[List[str]] = None
    stream: Optional[str] = None
    camera: Optional[str] = None
    measure: Optional[Dict[str, Any]] = None
    threshold: Optional[Dict[str, Any]] = None
    evidence_ids: Optional[List[str]] = None
    attribution: Optional[str] = None

    def __post_init__(self) -> None:
        """校验可选语义字段的取值与类型；非法值立即失败，不写进报告。"""
        if self.category is not None and self.category not in k_category_values:
            raise ValueError(f"category 取值非法：{self.category!r}")
        if self.training_impact is not None \
                and self.training_impact not in k_training_impact_values:
            raise ValueError(f"training_impact 取值非法：{self.training_impact!r}")
        for str_name in ("hard_reject", "must_handle", "acceptable_limitation"):
            v_value = getattr(self, str_name)
            if v_value is not None and not isinstance(v_value, bool):
                raise ValueError(f"{str_name} 必须是布尔值或 None：{v_value!r}")
        for str_name in ("unknown_facts", "pending_confirmation"):
            v_value = getattr(self, str_name)
            if v_value is None:
                continue
            if isinstance(v_value, (str, bytes)) \
                    or not isinstance(v_value, (list, tuple)):
                raise ValueError(f"{str_name} 必须是字符串列表或 None：{v_value!r}")
            for str_item in v_value:
                if not isinstance(str_item, str):
                    raise ValueError(f"{str_name} 每项必须是字符串：{str_item!r}")
            setattr(self, str_name, list(v_value))
        # 结构化定位/测量字段（评审 P2.7）：只校验，不补默认值。
        for str_name in ("stream", "camera"):
            v_value = getattr(self, str_name)
            if v_value is not None and (not isinstance(v_value, str) or not v_value):
                raise ValueError(
                    f"{str_name} 必须是非空字符串或 None：{v_value!r}")
        for str_name in ("measure", "threshold"):
            setattr(self, str_name,
                    _normalize_metric(getattr(self, str_name), str_name))
        if self.attribution is not None \
                and self.attribution not in k_attribution_values:
            raise ValueError(f"attribution 取值非法：{self.attribution!r}")
        if self.evidence_ids is not None:
            if isinstance(self.evidence_ids, (str, bytes)) \
                    or not isinstance(self.evidence_ids, (list, tuple)):
                raise ValueError(
                    f"evidence_ids 必须是字符串列表或 None：{self.evidence_ids!r}")
            for str_item in self.evidence_ids:
                if not isinstance(str_item, str):
                    raise ValueError(
                        f"evidence_ids 每项必须是字符串：{str_item!r}")
            self.evidence_ids = list(self.evidence_ids)

    def to_json(self) -> Dict[str, Any]:
        """转成报告里的 `issues[]` 元素；None 字段整键省略。"""
        js_out: Dict[str, Any] = {"rule": self.rule, "severity": self.severity,
                                  "reason": self.reason}
        if self.event_id is not None:
            js_out["event_id"] = self.event_id
        if self.event_type is not None:
            js_out["event_type"] = self.event_type
        if self.s_event is not None:
            js_out["s_event"] = self.s_event
        if self.jump_to_us is not None:
            js_out["jump_to_us"] = self.jump_to_us
        if self.window_us is not None:
            js_out["window_us"] = self.window_us
        if self.arm is not None:
            js_out["arm"] = self.arm
        # 语义字段只在显式设置时输出：False 也要写（“明确不允许”与“未标注”不同）。
        for str_field in ("category", "hard_reject", "must_handle",
                          "acceptable_limitation", "training_impact"):
            v_value = getattr(self, str_field)
            if v_value is not None:
                js_out[str_field] = v_value
        for str_field in ("unknown_facts", "pending_confirmation"):
            v_value = getattr(self, str_field)
            if v_value is not None:
                js_out[str_field] = list(v_value)
        # 结构化定位/测量字段：同样只在显式设置时输出，旧报告不出现新键。
        for str_field in ("stream", "camera"):
            v_value = getattr(self, str_field)
            if v_value is not None:
                js_out[str_field] = v_value
        for str_field in ("measure", "threshold"):
            v_value = getattr(self, str_field)
            if v_value is not None:
                js_out[str_field] = dict(v_value)
        if self.evidence_ids is not None:
            js_out["evidence_ids"] = list(self.evidence_ids)
        if self.attribution is not None:
            js_out["attribution"] = self.attribution
        return js_out


def rule_semantics(str_rule: str) -> Dict[str, Any]:
    """按规则码给出问题语义 `{category, must_handle}`；未登记规则返回空字典。

    Args:
        str_rule: 规则码，如 `R14`、`MM-T01`。

    Returns:
        语义字典；未知规则码不猜类别，返回 `{}`（缺口由规则登记处补，而不是默认值）。
    """
    str_key = str(str_rule or "")
    if not str_key.startswith("MM-"):
        str_key = str_key[:3]
    opt_item = k_rule_semantics.get(str_key)
    if opt_item is None:
        return {}
    return {"category": opt_item[0], "must_handle": opt_item[1]}


def apply_rule_semantics(js_issue: Dict[str, Any]) -> Dict[str, Any]:
    """给已序列化的问题补齐规则语义；问题已显式标注的字段不覆盖。

    Args:
        js_issue: `QcIssue.to_json()` 形状的问题字典。

    Returns:
        新字典：补齐 `category` 与 `must_handle`。是否硬拒绝、是否允许接受限制由产生方
        按证据决定，不能从规则码推断，因此本函数不写这两项。
    """
    js_out = dict(js_issue)
    for str_key, v_value in rule_semantics(
            str(js_out.get("rule") or "")).items():
        if str_key not in js_out:
            js_out[str_key] = v_value
    return js_out


def severity_rank(str_severity: str) -> int:
    """严重度排序键：P0 → 0，P1 → 1，P2 → 2。

    Args:
        str_severity: 严重度字符串。

    Returns:
        0–2 的排序键。

    Note:
        未知取值返回 3 而不是抛错：旧报告或新规则码里的严重度不该让排序失败，
        排在最后也不会插到 P0 之前。
    """
    return {P0: 0, P1: 1, P2: 2}.get(str_severity, 3)
