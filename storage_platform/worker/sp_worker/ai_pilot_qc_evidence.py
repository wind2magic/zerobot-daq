"""试点 QC 证据门：对单相机 JPEG 的已校验结果做确定性、存储内降级。

背景与边界
----------
- 隔离一次性试点只能发送单路相机的 JPEG 帧，没有独立的分离/动作证据；模型对
  某个固定 lifting 标签给出 `SUPPORTED` 时，Worker 不能把它当作独立确认，必须
  留给人工复核补足。
- 本模块只处理**已经通过** `ai_prompts.validate_qc_review_result` /
  `ai_window_result.validate_window_result` 的 `QC_SEGMENT_REVIEW` v2 结果，且只
  命中精确冻结试点 lifting `label_id` 对应的 segment：
    * 仅 `status == SUPPORTED` 降级为 `INSUFFICIENT_EVIDENCE`；
    * `confidence` 清空为 `None`；
    * `conclusion` / `recommendation` 替换为固定中文门控文案；
    * `event_id` 与 `evidence_ids` 原样保留（视频链接仍可回看）；
    * `PROBLEM`、`INSUFFICIENT_EVIDENCE`、其它标签与 item 顺序都不变。
- 不按模型散文/语言/关键词匹配，不调用模型，不联网，不重试，不做 schema 修复。
  输入不满足已校验 QC reviewed 结果的最小结构时抛 typed 错误，绝不“修好”后返回。
- 无命中时原样返回（同一 dict）；有改动时返回新 dict，绝不修改输入对象。
"""

from __future__ import annotations

import re
from collections.abc import Mapping
from typing import Any, Dict

from . import ai_prompts as prompts
from . import ai_task_plan as task_plan

# 冻结试点 lifting 标签；只有这个精确 32hex ID 会触发降级。
K_PILOT_LIFT_LABEL_ID = "2ac6085cde793ba3afceed59f115cbd4"

# 固定、简洁的中文门控文案：说明是系统证据门，而不是模型改判。
K_DOWNGRADE_CONCLUSION = (
    "系统证据门控：只提供单相机 JPEG，缺少独立分离证据，"
    "无法独立确认该举升片段，需人工核验。"
)
K_DOWNGRADE_RECOMMENDATION = (
    "请人工复核该举升片段的时间边界、标签语义与动作后再决定。"
)

k_err_invalid_input = "ai_pilot_qc_evidence_invalid_input"

_k_re_id = re.compile(r"[0-9a-f]{32}")


class AiPilotQcEvidenceError(Exception):
    """试点证据门的 typed、静态错误；不携带结果字段值。"""

    def __init__(self, code: str) -> None:
        super().__init__(code)
        self.code = code


def _is_id(value: Any) -> bool:
    return isinstance(value, str) and _k_re_id.fullmatch(value) is not None


def _target_event_ids(plan: task_plan.ExecutionPlan) -> frozenset:
    """从已冻结计划恢复命中试点 lifting 标签的 event_id 集合。

    只有 `QC_ADVISORY` 计划会携带 `qc_segments`；标注计划没有命中项。
    """
    if not isinstance(plan, task_plan.ExecutionPlan):
        raise AiPilotQcEvidenceError(k_err_invalid_input)
    if plan.task_kind != task_plan.k_task_qc:
        return frozenset()
    set_out = set()
    for segment in plan.qc_segments:
        if not isinstance(segment, task_plan.QcSegment):
            raise AiPilotQcEvidenceError(k_err_invalid_input)
        if segment.label_id == K_PILOT_LIFT_LABEL_ID:
            set_out.add(segment.event_id)
    return frozenset(set_out)


def _validate_envelope(result: Mapping[str, Any]) -> None:
    """只做本门需要的最小结构复核，不重复语义校验器的全部规则。"""
    if not isinstance(result, Mapping) or \
            set(result.keys()) != prompts.k_envelope_keys:
        raise AiPilotQcEvidenceError(k_err_invalid_input)
    if type(result.get("schema_version")) is not int or \
            result.get("schema_version") != prompts.k_schema_version_qc_review:
        raise AiPilotQcEvidenceError(k_err_invalid_input)
    if result.get("task_kind") != prompts.k_task_qc_review:
        raise AiPilotQcEvidenceError(k_err_invalid_input)
    if not isinstance(result.get("items"), list):
        raise AiPilotQcEvidenceError(k_err_invalid_input)


def _downgrade_item(js_item: Mapping[str, Any]) -> Dict[str, Any]:
    """把单个命中且 `SUPPORTED` 的 item 转为 `INSUFFICIENT_EVIDENCE`。"""
    if set(js_item.keys()) != prompts.k_qc_review_item_keys:
        raise AiPilotQcEvidenceError(k_err_invalid_input)
    if not _is_id(js_item.get("event_id")):
        raise AiPilotQcEvidenceError(k_err_invalid_input)
    str_status = js_item.get("status")
    if not isinstance(str_status, str) or \
            str_status not in prompts.k_qc_review_statuses:
        raise AiPilotQcEvidenceError(k_err_invalid_input)
    lst_evidence_ids = js_item.get("evidence_ids")
    if not isinstance(lst_evidence_ids, list) or not lst_evidence_ids:
        raise AiPilotQcEvidenceError(k_err_invalid_input)
    set_seen = set()
    for str_evidence_id in lst_evidence_ids:
        if not _is_id(str_evidence_id) or str_evidence_id in set_seen:
            raise AiPilotQcEvidenceError(k_err_invalid_input)
        set_seen.add(str_evidence_id)
    js_out = dict(js_item)
    js_out["status"] = prompts.k_status_insufficient_evidence
    js_out["confidence"] = None
    js_out["conclusion"] = K_DOWNGRADE_CONCLUSION
    js_out["recommendation"] = K_DOWNGRADE_RECOMMENDATION
    return js_out


def apply_pilot_qc_evidence_gate(
    plan: task_plan.ExecutionPlan,
    result: Mapping[str, Any],
) -> dict:
    """对已校验 QC reviewed 结果应用试点证据门。

    Args:
        plan: 已解析/复核的冻结执行计划；`qc_segments` 的 `event_id`/`label_id`
            用来精确恢复试点 lifting 片段，不读取其它可变状态。
        result: 已通过语义校验的 `QC_SEGMENT_REVIEW` v2 结果（需为 Mapping）。

    Returns:
        无命中时返回原 `dict`（若输入已是 dict）或等值副本；有降级时返回新的
        `dict`。只替换命中 `SUPPORTED` item 的 status/confidence/conclusion/
        recommendation，`event_id`/`evidence_ids`/顺序/其它 item 保持不变。

    Raises:
        AiPilotQcEvidenceError: 计划类型/结构不合法，或输入结果不满足已校验
            QC reviewed 结果的最小结构；不做任何“修复”。
    """
    set_target = _target_event_ids(plan)
    if not set_target:
        return result if isinstance(result, dict) else dict(result)
    _validate_envelope(result)
    if result.get("window_id") != plan.window_id or \
            result.get("episode_id") != plan.episode_id:
        raise AiPilotQcEvidenceError(k_err_invalid_input)
    lst_items = result["items"]
    lst_out = []
    b_changed = False
    for js_item in lst_items:
        if not isinstance(js_item, Mapping) or \
                set(js_item.keys()) != prompts.k_qc_review_item_keys:
            raise AiPilotQcEvidenceError(k_err_invalid_input)
        str_event_id = js_item.get("event_id")
        str_status = js_item.get("status")
        if not _is_id(str_event_id) or \
                not isinstance(str_status, str) or \
                str_status not in prompts.k_qc_review_statuses:
            raise AiPilotQcEvidenceError(k_err_invalid_input)
        if str_event_id in set_target and \
                str_status == prompts.k_status_supported:
            lst_out.append(_downgrade_item(js_item))
            b_changed = True
        else:
            lst_out.append(js_item)
    if not b_changed:
        return result if isinstance(result, dict) else dict(result)
    js_out = dict(result)
    js_out["items"] = lst_out
    return js_out


__all__ = [
    "AiPilotQcEvidenceError",
    "K_DOWNGRADE_CONCLUSION",
    "K_DOWNGRADE_RECOMMENDATION",
    "K_PILOT_LIFT_LABEL_ID",
    "apply_pilot_qc_evidence_gate",
    "k_err_invalid_input",
]
