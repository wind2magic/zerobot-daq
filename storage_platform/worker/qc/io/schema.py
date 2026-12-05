"""本体绑定与任务模板的输入归一（B-2，方案 §5.3/§5.4）。

- QC 需要稳定的事件类型，平台标签预设是项目级自由文本；二者经绑定表以 `label_id`
  为键衔接：名称可改，ID 不复用。
- 绑定表与任务模板随任务参数下发，其摘要进缓存键（§11.4）。
- 未绑定的 `label_id` 不参与 QC，只按 R20 提示（§5.3）。
- 结构不合法在任务创建前抛 `QcBindingError`，不带着坏绑定开工。
"""

from __future__ import annotations

import hashlib
import json
from typing import Any, Dict, List, Optional

# 阶段事件 + SUBTASK（§5.2）。
k_phase_events = ["APPROACH", "GRASP", "LIFT", "TRANSPORT", "PLACE", "RELEASE", "DONE"]
k_subtask = "SUBTASK"
k_interval_events = {"APPROACH", "GRASP", "LIFT", "TRANSPORT", "PLACE", "RELEASE"}
k_point_events = {"DONE"}


class QcBindingError(RuntimeError):
    """绑定表或任务模板不合法：任务创建前拒绝。"""


def normalize_bindings(js_bindings: Any) -> Dict[str, str]:
    """把绑定表归一为 `{label_id: event_type}`。

    Args:
        js_bindings: `{"bindings": [...]}` 或裸列表；每项含 `label_id`、`event_type`，
            可选 `label_name`。None 视为空绑定。

    Returns:
        `label_id → 事件类型`；`event_type` 统一转大写。

    Raises:
        QcBindingError: 顶层不是列表或对象、某项不是对象、`label_id` 或
            `event_type` 缺失。

    Note:
        同一 `label_id` 出现多次时后者覆盖前者；未绑定的 `label_id` 不会出现在结果里，
        读取侧按 R20 提示（§5.3）。
    """
    v_items: List[Dict[str, Any]]
    if js_bindings is None:
        return {}
    if isinstance(js_bindings, dict):
        v_items = list(js_bindings.get("bindings") or [])
    elif isinstance(js_bindings, list):
        v_items = list(js_bindings)
    else:
        raise QcBindingError("bindings 必须是列表或含 bindings 的对象")
    map_out: Dict[str, str] = {}
    for js_item in v_items:
        if not isinstance(js_item, dict):
            raise QcBindingError("bindings 每项必须是对象")
        str_label = str(js_item.get("label_id") or "")
        str_type = str(js_item.get("event_type") or "").upper()
        if not str_label:
            raise QcBindingError("bindings[].label_id 缺失")
        if not str_type:
            raise QcBindingError(f"bindings[{str_label}].event_type 缺失")
        map_out[str_label] = str_type
    return map_out


def binding_digest(js_bindings: Any) -> str:
    """绑定表的规范摘要，进缓存键（§11.4）。

    Args:
        js_bindings: 同 `normalize_bindings`。

    Returns:
        小写十六进制 SHA-256。

    Raises:
        QcBindingError: 绑定表结构不合法。

    Note:
        先归一再对键排序序列化，因此条目顺序与 `label_name` 不影响摘要。
    """
    js_norm = normalize_bindings(js_bindings)
    str_canonical = json.dumps(js_norm, sort_keys=True, ensure_ascii=False,
                               separators=(",", ":"))
    return hashlib.sha256(str_canonical.encode("utf-8")).hexdigest()


def default_template(str_task: str = "") -> Dict[str, Any]:
    """返回内置的 `pick_place_single_arm` 模板（§5.4）。

    Args:
        str_task: 保留形参：模板目前只有一个，任务名不影响取值。

    Returns:
        模板字典：`required` / `optional` / `exclusive_scope` / `allowed_transitions`
        /** `max_attempts`。`exclusive_scope` 为 `per_arm`，即互斥按臂计算。
    """
    return {
        "template": "pick_place_single_arm",
        "template_version": "tpl_v1",
        "required": ["APPROACH", "GRASP", "LIFT", "TRANSPORT", "PLACE", "RELEASE"],
        "optional": ["DONE", k_subtask],
        "exclusive_scope": "per_arm",
        "allowed_transitions": {
            "APPROACH": ["GRASP"],
            "GRASP": ["LIFT", "APPROACH"],
            "LIFT": ["TRANSPORT", "GRASP"],
            "TRANSPORT": ["PLACE", "GRASP"],
            "PLACE": ["RELEASE", "GRASP"],
            "RELEASE": [],
        },
        "max_attempts": {"GRASP": 3},
    }


def normalize_template(js_template: Any) -> Dict[str, Any]:
    """补齐任务模板的缺省键，已有值原样保留。

    Args:
        js_template: 任务下发的模板；None 或空对象返回内置默认模板。

    Returns:
        含 `template_version` / `required` / `optional` / `allowed_transitions`
        /** `max_attempts` / `exclusive_scope` 的字典。

    Raises:
        QcBindingError: 模板不是对象。

    Note:
        只做 `setdefault`，不校验内容：`required` 与转移表是否自洽由规则层判断。
    """
    if not js_template:
        return default_template()
    if not isinstance(js_template, dict):
        raise QcBindingError("template 必须是对象")
    js_out = dict(js_template)
    js_out.setdefault("template_version", "tpl_v1")
    js_out.setdefault("required", [])
    js_out.setdefault("optional", [])
    js_out.setdefault("allowed_transitions", {})
    js_out.setdefault("max_attempts", {})
    js_out.setdefault("exclusive_scope", "per_arm")
    return js_out


def resolve_event_type(n_label_id: str, map_bindings: Dict[str, str]) -> Optional[str]:
    """`label_id` 对应的事件类型；未绑定返回 None，由调用方按 R20 提示。"""
    return map_bindings.get(str(n_label_id))


def build_label_type_index(js_labels: Any) -> Dict[str, str]:
    """把标签预设归一为 `{label_id: name}`，只用于报告展示，不参与判定。

    Args:
        js_labels: `{"labels": [...]}` 或裸列表；其他类型视为空。

    Returns:
        `label_id → 名称`；缺 `label_id` 的项跳过，缺名称的项记空串。
    """
    map_out: Dict[str, str] = {}
    if isinstance(js_labels, dict):
        v_labels = js_labels.get("labels") or []
    elif isinstance(js_labels, list):
        v_labels = js_labels
    else:
        v_labels = []
    for js_item in v_labels:
        if isinstance(js_item, dict) and js_item.get("label_id"):
            map_out[str(js_item["label_id"])] = str(js_item.get("name") or "")
    return map_out
