"""AI 窗口模型结果的纯校验器（Worker 侧，首版）。

只校验解析后的 `model_annotation` / `model_qc` 形状与调用方冻结的上下文：

- envelope 闭键、`schema_version=1`、task_kind/episode_id/window_id 精确匹配；
- items/limitations 数量与枚举，空 items 是合法“模型无候选”，不是错误；
- 标注 item 的 kind、可选的按 kind 标签白名单、attrs、时间与证据；每条建议都
  必须带非空自由文本 `note`（clip 自身的标签），`label_id` 可以省略；
- QC item 的 category/severity、`known_rule_ids` 或精确 `AI:<category>`；
- 时间使用源 Episode 绝对微秒：两端同时为 null，或落在真实窗口内；
- `evidence_ids` 非空、唯一、32hex，并在本窗已物料化证据白名单内；
- 置信度为有限数或 null，不按阈值准入。

本模块不生成正式 suggestion/finding ID，不修改调用方对象，不联网、不调用模型；
通过校验只表示线格式与已冻结上下文一致，服务端仍须独立做摘要、引用闭包和
事务级复核。错误只带稳定 code、静态安全文案和可选 item 下标，不回显字段值。
"""

from __future__ import annotations

import math
import re
from collections.abc import Collection, Mapping
from typing import Any, Dict, List, Optional, Set

# 任务类型与枚举；与 docs/contracts/ai-v1.schema.json 保持一致。
k_task_annotation = "ANNOTATION_CANDIDATE"
k_task_qc = "QC_ADVISORY"

k_annotation_kinds = frozenset({"interval", "point"})
k_qc_categories = frozenset({
    "ANNOTATION_BOUNDARY",
    "LABEL_SEMANTICS",
    "VISUAL_QUALITY",
    "SIGNAL_CONSISTENCY",
    "INPUT_LIMITATION",
})
k_qc_severities = frozenset({"INFO", "P1", "P2", "P3"})
k_limitations = frozenset({
    "SPARSE_FRAMES",
    "OCCLUSION",
    "STATE_UNKNOWN",
    "ACTION_UNKNOWN",
    "TIME_UNCERTAIN",
})
k_arms = frozenset({"left", "right", "both"})

# Schema 与设计文档中的首版硬上限。
k_max_items = 500
k_max_evidence_ids_per_item = 128
k_max_limitations = 5
k_max_text_chars = 2048
# 标注 note 是自由文本字幕；按 UTF-8 字节而非字符计数（与后端一致）。
k_max_note_bytes = 512
k_max_rule_id_chars = 128
k_max_object_id_chars = 64
k_max_safe_integer = 9007199254740991
# 2 MiB JSONL 下的保守总引用预算；逐项 128 之外再限制整窗累计。
k_max_total_evidence_refs = 32768

k_envelope_keys = frozenset({
    "schema_version", "task_kind", "episode_id", "window_id", "items",
    "limitations",
})
k_annotation_item_keys = frozenset({
    "kind", "label_id", "start_us", "end_us", "attrs", "evidence_ids",
    "rationale", "confidence", "note",
})
# `label_id` 只是可选的预设标签引用；每条建议都必须有自由文本 `note`。
k_annotation_item_required_keys = k_annotation_item_keys - {"label_id"}
k_qc_item_keys = frozenset({
    "category", "severity", "rule_id", "start_us", "end_us", "evidence_ids",
    "message", "recommendation", "confidence",
})
k_attrs_keys = frozenset({"arm", "object_id"})

_k_re_id = re.compile(r"[0-9a-f]{32}")
_k_re_episode_id = re.compile(r"0|[1-9][0-9]*")
_k_re_object_id = re.compile(r"[A-Za-z0-9_.:-]{1,64}")

# 稳定、可供调用方分支的错误码。
k_err_invalid_result = "ai_invalid_result"
k_err_identity = "ai_result_identity"
k_err_time = "ai_result_time"
k_err_label = "ai_result_label"
k_err_evidence = "ai_result_evidence"
k_err_rule = "ai_result_rule"
k_err_note = "ai_result_note"
k_err_limit = "ai_capacity_exceeded"


class AiWindowResultError(Exception):
    """纯校验错误：稳定 code + 静态安全文案 + 可选 item 下标。

    Attributes:
        code: 稳定错误码。
        message: 静态文案；不回显模型字段值、证据、标签或时间。
        item_index: 出错 item 的下标；envelope 级错误为 None。
    """

    def __init__(self, code: str, message: str,
                 item_index: Optional[int] = None) -> None:
        self.code = code
        self.message = message
        self.item_index = item_index
        str_suffix = "" if item_index is None else f" (item_index={item_index})"
        super().__init__(f"{code}: {message}{str_suffix}")


def _fail(code: str, message: str,
          item_index: Optional[int] = None) -> AiWindowResultError:
    """构造统一错误；调用处用 `raise ... from None`。"""
    return AiWindowResultError(code, message, item_index)


def _is_safe_int(value: Any) -> bool:
    """非 bool、0..±(2^53-1) 的整数。"""
    return (isinstance(value, int) and not isinstance(value, bool)
            and 0 <= value <= k_max_safe_integer)


def _is_id(value: Any) -> bool:
    """32 位小写十六进制 ID。"""
    return isinstance(value, str) and _k_re_id.fullmatch(value) is not None


def _is_episode_id(value: Any) -> bool:
    """无前导零的十进制 Episode 索引字符串。"""
    return (isinstance(value, str)
            and _k_re_episode_id.fullmatch(value) is not None)


def _is_valid_utf8(value: str) -> bool:
    """拒绝孤立代理项等无法编码为 UTF-8 的字符串。"""
    try:
        value.encode("utf-8")
    except UnicodeEncodeError:
        return False
    return True


def _require_text(value: Any, n_min: int, n_max: int,
                  item_index: Optional[int], str_name: str) -> str:
    """校验字符串类型、长度与 UTF-8。"""
    if not isinstance(value, str) or not n_min <= len(value) <= n_max:
        raise _fail(k_err_invalid_result, f"{str_name} is invalid", item_index)
    if not _is_valid_utf8(value):
        raise _fail(k_err_invalid_result, f"{str_name} is invalid", item_index)
    return value


def _validate_note(value: Any, item_index: int) -> None:
    """校验标注 note：非空字符串、合法 UTF-8、<=512 字节。

    与后端事件 note 校验一致：不拒绝控制字符（例如换行）。只校验、不改写：
    不裁剪、不截断、不做替换；任何违规都 fail closed。
    """
    if not isinstance(value, str):
        raise _fail(k_err_note, "note is not a string", item_index)
    if not _is_valid_utf8(value):
        raise _fail(k_err_note, "note is not valid UTF-8", item_index)
    if not value.strip():
        raise _fail(k_err_note, "note is empty", item_index)
    if len(value.encode("utf-8")) > k_max_note_bytes:
        raise _fail(k_err_note, "note is too long", item_index)


def _require_confidence(value: Any, item_index: Optional[int]) -> None:
    """置信度必须是 [0,1] 有限数或 null。"""
    if value is None:
        return
    if isinstance(value, bool) or not isinstance(value, (int, float)):
        raise _fail(k_err_invalid_result, "confidence is invalid", item_index)
    if isinstance(value, float) and not math.isfinite(value):
        raise _fail(k_err_invalid_result, "confidence is invalid", item_index)
    if not 0 <= value <= 1:
        raise _fail(k_err_invalid_result, "confidence is invalid", item_index)


def _validate_limitations(js_limitations: Any) -> None:
    """校验 limitations：有限枚举、去重、最多 5 项。"""
    if not isinstance(js_limitations, list):
        raise _fail(k_err_invalid_result, "limitations is not a list")
    if len(js_limitations) > k_max_limitations:
        raise _fail(k_err_limit, "too many limitations")
    set_seen: Set[str] = set()
    for str_limitation in js_limitations:
        if not isinstance(str_limitation, str) or \
                str_limitation not in k_limitations:
            raise _fail(k_err_invalid_result, "limitation is not known")
        if str_limitation in set_seen:
            raise _fail(k_err_invalid_result, "duplicate limitation")
        set_seen.add(str_limitation)


def _validate_times(js_item: Mapping[str, Any], str_kind: Optional[str],
                    n_window_start_us: int, n_window_end_us: int,
                    item_index: int) -> None:
    """校验源 Episode 绝对微秒的时间语义，不换算单位。

    标注按声明的 `point`/`interval` 校验；QC 没有 kind，按起点是否等于终点
    接受点或区间，但都必须落在 `[window_start_us, window_end_us)` 内，
    区间右端可恰好等于窗口右边界。
    """
    start_us = js_item["start_us"]
    end_us = js_item["end_us"]
    if (start_us is None) != (end_us is None):
        raise _fail(k_err_time, "only one of start_us/end_us is null",
                    item_index)
    if start_us is None:
        # 标注候选可展示但不可 ACCEPT；QC 表示整窗问题。均不改写为 0。
        return
    if not _is_safe_int(start_us) or not _is_safe_int(end_us):
        raise _fail(k_err_time, "time is not a safe integer", item_index)
    if start_us < n_window_start_us or end_us > n_window_end_us:
        raise _fail(k_err_time, "time is outside the window", item_index)
    if str_kind == "point":
        if start_us != end_us:
            raise _fail(k_err_time, "point start_us must equal end_us",
                        item_index)
        if not start_us < n_window_end_us:
            raise _fail(k_err_time, "point is not before the window end",
                        item_index)
    elif str_kind == "interval":
        # 区间为 [start,end)，end 可以恰好等于窗口右边界。
        if not start_us < end_us:
            raise _fail(k_err_time, "interval start_us must be before end_us",
                        item_index)
    else:
        # QC 没有 kind：等值视为点，否则按区间；两者都不得越过窗口右开边界。
        if start_us == end_us:
            if not start_us < n_window_end_us:
                raise _fail(k_err_time, "point is not before the window end",
                            item_index)
        elif not start_us < end_us:
            raise _fail(k_err_time,
                        "interval start_us must be before end_us", item_index)


def _validate_evidence_ids(js_evidence_ids: Any,
                           set_allowed_evidence: frozenset,
                           item_index: int) -> int:
    """校验本项证据引用并返回本项引用数。"""
    if not isinstance(js_evidence_ids, list):
        raise _fail(k_err_invalid_result, "evidence_ids is not a list",
                    item_index)
    if not js_evidence_ids:
        raise _fail(k_err_evidence, "evidence_ids is empty", item_index)
    if len(js_evidence_ids) > k_max_evidence_ids_per_item:
        raise _fail(k_err_limit, "too many evidence_ids in one item",
                    item_index)
    set_seen: Set[str] = set()
    for str_evidence_id in js_evidence_ids:
        if not _is_id(str_evidence_id):
            raise _fail(k_err_evidence, "evidence_id is not a 32hex ID",
                        item_index)
        if str_evidence_id in set_seen:
            raise _fail(k_err_evidence, "duplicate evidence_id", item_index)
        set_seen.add(str_evidence_id)
        if str_evidence_id not in set_allowed_evidence:
            raise _fail(k_err_evidence,
                        "evidence_id is not in the materialized allowlist",
                        item_index)
    return len(js_evidence_ids)


def _validate_attrs(js_attrs: Any, item_index: int) -> None:
    """校验标注 attrs 的闭键、arm 枚举与 object_id 约束。"""
    if not isinstance(js_attrs, Mapping):
        raise _fail(k_err_invalid_result, "attrs is not an object", item_index)
    if set(js_attrs.keys()) != k_attrs_keys:
        raise _fail(k_err_invalid_result, "attrs has unknown or missing keys",
                    item_index)
    arm = js_attrs["arm"]
    if arm is not None and (not isinstance(arm, str) or arm not in k_arms):
        raise _fail(k_err_invalid_result, "attrs.arm is invalid", item_index)
    object_id = js_attrs["object_id"]
    if object_id is not None and (
            not isinstance(object_id, str)
            or _k_re_object_id.fullmatch(object_id) is None):
        raise _fail(k_err_invalid_result, "attrs.object_id is invalid",
                    item_index)


def _validate_annotation_item(
    js_item: Mapping[str, Any],
    map_allowed_labels: Mapping[str, frozenset],
    set_allowed_evidence: frozenset,
    n_window_start_us: int,
    n_window_end_us: int,
    item_index: int,
) -> int:
    """校验一个 ANNOTATION_CANDIDATE item，返回证据引用数。

    `label_id` 可选：空白名单时建议只带自由文本 `note`。若出现 `label_id`，
    仍按该 kind 的冻结白名单逐项校验；`note` 对每条建议都必须存在且非空。
    """
    set_keys = set(js_item.keys())
    if set_keys - k_annotation_item_keys:
        raise _fail(k_err_invalid_result,
                    "annotation item has unknown keys", item_index)
    if "note" not in js_item:
        # 既没有 label_id 也没有 note 的建议无法使用；先给出稳定的 note 错误码。
        raise _fail(k_err_note, "note is missing", item_index)
    if not k_annotation_item_required_keys <= set_keys:
        raise _fail(k_err_invalid_result,
                    "annotation item has missing keys", item_index)
    str_kind = js_item["kind"]
    if not isinstance(str_kind, str) or str_kind not in k_annotation_kinds:
        raise _fail(k_err_invalid_result, "kind is invalid", item_index)
    if "label_id" in js_item:
        str_label_id = js_item["label_id"]
        if not _is_id(str_label_id):
            raise _fail(k_err_label, "label_id is not a 32hex ID", item_index)
        if str_label_id not in map_allowed_labels[str_kind]:
            raise _fail(k_err_label,
                        "label_id is not allowed for this item kind",
                        item_index)
    _validate_times(js_item, str_kind, n_window_start_us, n_window_end_us,
                    item_index)
    _validate_attrs(js_item["attrs"], item_index)
    n_evidence_count = _validate_evidence_ids(
        js_item["evidence_ids"], set_allowed_evidence, item_index)
    rationale = js_item["rationale"]
    if rationale is not None:
        _require_text(rationale, 1, k_max_text_chars, item_index, "rationale")
    _validate_note(js_item["note"], item_index)
    _require_confidence(js_item["confidence"], item_index)
    return n_evidence_count


def _validate_qc_item(
    js_item: Mapping[str, Any],
    set_known_rule_ids: frozenset,
    set_allowed_evidence: frozenset,
    n_window_start_us: int,
    n_window_end_us: int,
    item_index: int,
) -> int:
    """校验一个 QC_ADVISORY item，返回证据引用数。"""
    if set(js_item.keys()) != k_qc_item_keys:
        raise _fail(k_err_invalid_result,
                    "QC item has unknown or missing keys", item_index)
    str_category = js_item["category"]
    if not isinstance(str_category, str) or str_category not in k_qc_categories:
        raise _fail(k_err_invalid_result, "category is invalid", item_index)
    str_severity = js_item["severity"]
    if not isinstance(str_severity, str) or \
            str_severity not in k_qc_severities:
        raise _fail(k_err_invalid_result, "severity is invalid", item_index)
    str_rule_id = js_item["rule_id"]
    _require_text(str_rule_id, 1, k_max_rule_id_chars, item_index, "rule_id")
    if str_rule_id not in set_known_rule_ids and \
            str_rule_id != "AI:" + str_category:
        raise _fail(k_err_rule,
                    "rule_id is not known and not AI:<category>", item_index)
    _validate_times(js_item, None, n_window_start_us, n_window_end_us,
                    item_index)
    n_evidence_count = _validate_evidence_ids(
        js_item["evidence_ids"], set_allowed_evidence, item_index)
    _require_text(js_item["message"], 1, k_max_text_chars, item_index, "message")
    _require_text(js_item["recommendation"], 1, k_max_text_chars, item_index,
                  "recommendation")
    _require_confidence(js_item["confidence"], item_index)
    return n_evidence_count


def _prepare_allowed_labels(
    allowed_labels: Optional[Mapping[str, Collection[str]]],
) -> Dict[str, frozenset]:
    """把按 kind 的标签白名单冻结成集合；None 视为空白名单。"""
    if allowed_labels is None:
        return {str_kind: frozenset()
                for str_kind in k_annotation_kinds}
    if not isinstance(allowed_labels, Mapping):
        raise _fail(k_err_invalid_result, "allowed_labels is not an object")
    map_out: Dict[str, frozenset] = {}
    for str_kind in k_annotation_kinds:
        values = allowed_labels.get(str_kind, ())
        if isinstance(values, (str, bytes)):
            raise _fail(k_err_invalid_result, "allowed_labels is invalid")
        try:
            map_out[str_kind] = frozenset(values)
        except TypeError:
            raise _fail(k_err_invalid_result,
                        "allowed_labels is invalid") from None
    return map_out


def _prepare_known_rules(
    known_rule_ids: Collection[str],
) -> frozenset:
    """冻结已知规则 ID 集合。"""
    if known_rule_ids is None:
        return frozenset()
    if isinstance(known_rule_ids, (str, bytes)):
        raise _fail(k_err_invalid_result, "known_rule_ids is invalid")
    try:
        return frozenset(known_rule_ids)
    except TypeError:
        raise _fail(k_err_invalid_result,
                    "known_rule_ids is invalid") from None


def _prepare_evidence_allowlist(
    allowed_evidence_ids: Collection[str],
) -> frozenset:
    """冻结本窗真实物料化证据 ID 白名单。"""
    if isinstance(allowed_evidence_ids, (str, bytes)):
        raise _fail(k_err_invalid_result, "allowed_evidence_ids is invalid")
    try:
        return frozenset(allowed_evidence_ids)
    except TypeError:
        raise _fail(k_err_invalid_result,
                    "allowed_evidence_ids is invalid") from None


def validate_window_result(
    result: Mapping[str, Any],
    *,
    task_kind: str,
    episode_id: str,
    window_id: str,
    window_start_us: int,
    window_end_us: int,
    allowed_evidence_ids: Collection[str],
    allowed_labels: Optional[Mapping[str, Collection[str]]] = None,
    known_rule_ids: Collection[str] = (),
    max_total_evidence_refs: int = k_max_total_evidence_refs,
) -> Dict[str, Any]:
    """校验解析后的 AI 窗口结果并返回 plain dict。

    Args:
        result: codec 解析出的 `model_annotation` / `model_qc` JSON 对象。
        task_kind: 调用方冻结的任务类型。
        episode_id: 冻结的 Episode 十进制索引字符串。
        window_id: 冻结的 32hex 窗口 ID。
        window_start_us: 本窗真实起点（源 Episode 微秒，含）。
        window_end_us: 本窗真实终点（源 Episode 微秒，不含）。
        allowed_evidence_ids: 本窗实际物料化证据 ID 白名单。
        allowed_labels: 标注按 `interval`/`point` 的标签白名单；QC 可省略。
        known_rule_ids: QC 已输入规则 ID；`AI:<category>` 另按精确拼接允许。
        max_total_evidence_refs: 整窗证据引用总数上限，只能向下调到硬顶以内。

    Returns:
        校验通过的 plain `dict`；不生成正式 ID，不修改 `result`。

    Raises:
        AiWindowResultError: 形状、身份、时间、标签、证据、规则或限额失败。
            空 `items` 合法返回，不转成错误。
    """
    # 先校验调用方冻结上下文，避免用坏上下文做后续判断。
    if task_kind not in (k_task_annotation, k_task_qc):
        raise _fail(k_err_invalid_result, "unsupported task_kind")
    if not _is_episode_id(episode_id):
        raise _fail(k_err_invalid_result, "episode_id is invalid")
    if not _is_id(window_id):
        raise _fail(k_err_invalid_result, "window_id is invalid")
    if not _is_safe_int(window_start_us) or not _is_safe_int(window_end_us) \
            or window_start_us >= window_end_us:
        raise _fail(k_err_invalid_result, "window interval is invalid")
    if isinstance(max_total_evidence_refs, bool) or \
            not isinstance(max_total_evidence_refs, int) or \
            not 1 <= max_total_evidence_refs <= k_max_total_evidence_refs:
        raise _fail(k_err_invalid_result,
                    "max_total_evidence_refs is out of range")

    set_allowed_evidence = _prepare_evidence_allowlist(allowed_evidence_ids)
    if task_kind == k_task_annotation:
        map_allowed_labels = _prepare_allowed_labels(allowed_labels)
        set_known_rule_ids = frozenset()
    else:
        map_allowed_labels = {
            str_kind: frozenset() for str_kind in k_annotation_kinds}
        set_known_rule_ids = _prepare_known_rules(known_rule_ids)

    if not isinstance(result, Mapping):
        raise _fail(k_err_invalid_result, "result is not an object")
    if set(result.keys()) != k_envelope_keys:
        raise _fail(k_err_invalid_result,
                    "result has unknown or missing envelope keys")

    if not isinstance(result["schema_version"], int) or \
            isinstance(result["schema_version"], bool) or \
            result["schema_version"] != 1:
        raise _fail(k_err_invalid_result, "schema_version is invalid")

    js_task_kind = result["task_kind"]
    if not isinstance(js_task_kind, str):
        raise _fail(k_err_invalid_result, "task_kind is not a string")
    if js_task_kind != task_kind:
        raise _fail(k_err_identity, "task_kind does not match the frozen value")

    js_episode_id = result["episode_id"]
    if not isinstance(js_episode_id, str):
        raise _fail(k_err_invalid_result, "episode_id is not a string")
    if js_episode_id != episode_id:
        raise _fail(k_err_identity,
                    "episode_id does not match the frozen value")

    js_window_id = result["window_id"]
    if not isinstance(js_window_id, str):
        raise _fail(k_err_invalid_result, "window_id is not a string")
    if js_window_id != window_id:
        raise _fail(k_err_identity, "window_id does not match the frozen value")

    js_items = result["items"]
    if not isinstance(js_items, list):
        raise _fail(k_err_invalid_result, "items is not a list")
    if len(js_items) > k_max_items:
        raise _fail(k_err_limit, "too many items")
    _validate_limitations(result["limitations"])

    n_total_evidence_refs = 0
    for n_index, js_item in enumerate(js_items):
        if not isinstance(js_item, Mapping):
            raise _fail(k_err_invalid_result, "item is not an object", n_index)
        if task_kind == k_task_annotation:
            n_evidence_count = _validate_annotation_item(
                js_item, map_allowed_labels, set_allowed_evidence,
                window_start_us, window_end_us, n_index)
        else:
            n_evidence_count = _validate_qc_item(
                js_item, set_known_rule_ids, set_allowed_evidence,
                window_start_us, window_end_us, n_index)
        n_total_evidence_refs += n_evidence_count
        if n_total_evidence_refs > max_total_evidence_refs:
            raise _fail(k_err_limit,
                        "too many evidence references in the result", n_index)

    return dict(result)


__all__ = [
    "AiWindowResultError",
    "k_annotation_kinds",
    "k_annotation_item_keys",
    "k_annotation_item_required_keys",
    "k_attrs_keys",
    "k_envelope_keys",
    "k_err_evidence",
    "k_err_identity",
    "k_err_invalid_result",
    "k_err_label",
    "k_err_limit",
    "k_err_note",
    "k_err_rule",
    "k_err_time",
    "k_limitations",
    "k_max_evidence_ids_per_item",
    "k_max_items",
    "k_max_limitations",
    "k_max_note_bytes",
    "k_max_object_id_chars",
    "k_max_rule_id_chars",
    "k_max_safe_integer",
    "k_max_text_chars",
    "k_max_total_evidence_refs",
    "k_qc_categories",
    "k_qc_item_keys",
    "k_qc_severities",
    "k_task_annotation",
    "k_task_qc",
    "validate_window_result",
]
