"""新版多模态 QC 报告模型与逐流覆盖记录（schema_version=2）。

- 报告字段按 docs/ai-annotation-qc-p1-p2-implementation-plan.md §7.1 固定；模式固定为
  `annotated_multimodal_v1`，旧 schema=1 报告由 `json_report` 继续产出与读取。
- `coverage` 逐检查、逐流记录执行状态、结果、有效区间、缺口、样本数与原因：空 `issues`
  只表示没有发现问题，不能表示所有能力都已检查。
- `aggregate_decision` 按 §7.2 的固定顺序聚合：执行失败 → 硬损坏 → 复核 → 通过。

约束：
- 本模块只做纯数据构造与校验，不读帧、不写文件、不访问网络。
- `execution` 只允许 completed / not_applicable / insufficient / not_run / error。
- `result` 只允许 clear / finding / unknown，取值非法即抛 `ValueError`。
- 问题元素沿用 `event_qc.issue.QcIssue.to_json()` 的字段形状，不新增或改名。
"""

from __future__ import annotations

from typing import Any, Dict, Iterable, List, Optional, Sequence, Tuple

from ..decision.decision import k_rule_hint_prefixes

k_schema_version = 2
k_mode_annotated_multimodal_v1 = "annotated_multimodal_v1"

k_execution_completed = "completed"
k_execution_not_applicable = "not_applicable"
k_execution_insufficient = "insufficient"
k_execution_not_run = "not_run"
k_execution_error = "error"
k_execution_values = (
    k_execution_completed,
    k_execution_not_applicable,
    k_execution_insufficient,
    k_execution_not_run,
    k_execution_error,
)

k_result_clear = "clear"
k_result_finding = "finding"
k_result_unknown = "unknown"
k_result_values = (k_result_clear, k_result_finding, k_result_unknown)

k_decision_pass = "PASS"
k_decision_review = "REVIEW"
k_decision_reject = "REJECT"
k_decision_qc_failed = "QC_FAILED"
k_decision_values = (
    k_decision_pass,
    k_decision_review,
    k_decision_reject,
    k_decision_qc_failed,
)

# 报告最小字段（§7.1）。identity/inputs/configuration/execution 的缺省值统一为空串：
# 缺失表示上游没有给出，不能由 Worker 猜测。
k_identity_fields = (
    "project_id",
    "package_id",
    "episode_index",
    "submission_id",
    "round",
    "generation",
    "attempt",
    "task_id",
)
k_input_groups = ("raw", "derived", "annotation")
k_input_fields = ("version", "digest")
k_configuration_fields = (
    "mode",
    "config_id",
    "config_digest",
    "qc_rule_version",
    "extractor_version",
    "ontology_version",
    "binding_digest",
    "config_contract_version",
    "template_version",
    "robot_profile_version",
    "calibration_version",
)
k_execution_fields = ("status", "worker_version", "converter_version")


def _require_text(str_value: Any, str_name: str) -> str:
    """校验必填文本字段：非空字符串，否则 ValueError。"""
    if not isinstance(str_value, str) or not str_value.strip():
        raise ValueError(f"{str_name} 必须是非空字符串：{str_value!r}")
    return str_value


def _opt_count(opt_value: Any, str_name: str) -> Optional[int]:
    """校验可缺省的非负整数；None 保留为未知，布尔值不当作整数接受。"""
    if opt_value is None:
        return None
    if isinstance(opt_value, bool) or not isinstance(opt_value, int):
        raise ValueError(f"{str_name} 必须是整数或 None：{opt_value!r}")
    if opt_value < 0:
        raise ValueError(f"{str_name} 不能为负：{opt_value}")
    return opt_value


def _normalize_gaps(opt_gaps_us: Any) -> Optional[List[List[int]]]:
    """校验缺口区间：None 表示未核验，列表每项是 `[起, 止)` 的整数微秒。

    Args:
        opt_gaps_us: None、空列表或 `[[起, 止], ...]`。

    Returns:
        新的整数列表；None 原样返回（缺口未核验，不是“没有缺口”）。

    Raises:
        ValueError: 顶层不是列表/元组、某项不是二元组、数值非整数/为负，或起点
            不小于止点。

    Note:
        空列表与 None 语义不同：空列表表示已核验且没有缺口，None 表示没有核验。
    """
    if opt_gaps_us is None:
        return None
    if isinstance(opt_gaps_us, (str, bytes)) or not isinstance(
            opt_gaps_us, (list, tuple)):
        raise ValueError(f"gaps_us 必须是区间列表或 None：{opt_gaps_us!r}")
    v_out: List[List[int]] = []
    for n_idx, v_gap in enumerate(opt_gaps_us):
        if isinstance(v_gap, (str, bytes)) or not isinstance(v_gap, (list, tuple)) \
                or len(v_gap) != 2:
            raise ValueError(f"gaps_us[{n_idx}] 必须是 [起, 止]：{v_gap!r}")
        n_start = _opt_count(v_gap[0], f"gaps_us[{n_idx}][0]")
        n_end = _opt_count(v_gap[1], f"gaps_us[{n_idx}][1]")
        if n_start is None or n_end is None or n_start >= n_end:
            raise ValueError(f"gaps_us[{n_idx}] 起点必须小于止点：{v_gap!r}")
        v_out.append([n_start, n_end])
    return v_out


def make_coverage_item(str_stream: str, str_rule: str, str_execution: str,
                       str_result: str, opt_valid_start_us: Optional[int] = None,
                       opt_valid_end_us: Optional[int] = None,
                       opt_gaps_us: Optional[List[List[int]]] = None,
                       opt_sample_count: Optional[int] = None,
                       str_reason: str = "") -> Dict[str, Any]:
    """构造一条逐流覆盖项（§7.1）。

    Args:
        str_stream: 流标识，如 `cameras/head`、`arm/left`、`gripper/right`。
        str_rule: 产生该状态的规则码，如 `MM-I02`、`MM-T01`。
        str_execution: 执行状态，取值见 `k_execution_values`。
        str_result: 结果，取值见 `k_result_values`。
        opt_valid_start_us: 有效区间起点（微秒，自本集起点计）；None 表示未知。
        opt_valid_end_us: 有效区间止点（微秒，半开）；None 表示未知。
        opt_gaps_us: 已核验的缺口 `[[起, 止), ...]`；None 表示缺口未核验。
        opt_sample_count: 已核验的样本数；None 表示未知。
        str_reason: 状态原因；`completed` 且无异常时可为空串。

    Returns:
        覆盖项字典，键固定为 stream/rule/execution/result/valid_start_us/
        valid_end_us/gaps_us/sample_count/reason。

    Raises:
        ValueError: 执行状态或结果不在值域内，时间/样本数为负，或区间倒置。

    Note:
        `completed` 只表示该检查确实执行，不表示画质或物理规则已覆盖；未执行的 MM
        规则必须写进报告 `limitations`，不能用空 `issues` 表示通过。
    """
    _require_text(str_stream, "stream")
    _require_text(str_rule, "rule")
    if str_execution not in k_execution_values:
        raise ValueError(f"execution 取值非法：{str_execution!r}")
    if str_result not in k_result_values:
        raise ValueError(f"result 取值非法：{str_result!r}")
    n_start = _opt_count(opt_valid_start_us, "valid_start_us")
    n_end = _opt_count(opt_valid_end_us, "valid_end_us")
    if n_start is not None and n_end is not None and n_start > n_end:
        raise ValueError(f"有效区间倒置：{n_start} > {n_end}")
    if not isinstance(str_reason, str):
        raise ValueError(f"reason 必须是字符串：{str_reason!r}")
    return {
        "stream": str_stream,
        "rule": str_rule,
        "execution": str_execution,
        "result": str_result,
        "valid_start_us": n_start,
        "valid_end_us": n_end,
        "gaps_us": _normalize_gaps(opt_gaps_us),
        "sample_count": _opt_count(opt_sample_count, "sample_count"),
        "reason": str_reason,
    }


def _validate_coverage_item(js_item: Any, n_idx: int) -> Dict[str, Any]:
    """校验已构造的覆盖项：字段齐全且取值合法，返回副本。"""
    if not isinstance(js_item, dict):
        raise ValueError(f"coverage[{n_idx}] 必须是对象：{js_item!r}")
    for str_key in ("stream", "rule", "execution", "result"):
        if str_key not in js_item:
            raise ValueError(f"coverage[{n_idx}] 缺少字段：{str_key}")
    if js_item["execution"] not in k_execution_values:
        raise ValueError(
            f"coverage[{n_idx}] execution 取值非法：{js_item['execution']!r}")
    if js_item["result"] not in k_result_values:
        raise ValueError(f"coverage[{n_idx}] result 取值非法：{js_item['result']!r}")
    return dict(js_item)


def _coverage_label(js_item: Dict[str, Any]) -> str:
    """覆盖项的可读定位：`流（规则）`。"""
    return f"{js_item.get('stream')}（{js_item.get('rule')}）"


def _append_reason(v_reasons: List[str], str_reason: str) -> None:
    """追加非空原因；重复原因只保留第一次，保持报告稳定可 diff。"""
    if str_reason and str_reason not in v_reasons:
        v_reasons.append(str_reason)


def aggregate_decision(v_coverage: Sequence[Dict[str, Any]],
                       v_issues: Sequence[Dict[str, Any]] = (),
                       b_hard_violation: bool = False,
                       v_unknown_required: Iterable[str] = ()) -> Tuple[str, List[str]]:
    """按 §7.2 的固定顺序聚合单集结论。

    顺序固定，前一项命中即返回：
    1. 必需检查出现 `error` 或 `not_run`：`QC_FAILED`，不产生可批准的新机器结论。
    2. 已证实的原始数据硬损坏：`REJECT`。
    3. 复核问题、覆盖不足（`insufficient`）、关键未知：`REVIEW`。
    4. 全部必需检查完成且无待处理项：`PASS`。

    Args:
        v_coverage: 覆盖项列表，元素来自 `make_coverage_item`。
        v_issues: 已序列化的问题列表，元素形状同 `QcIssue.to_json()`。
        b_hard_violation: 是否已证实原始数据硬损坏（例如时间轴倒退或非有限值）。
        v_unknown_required: 仍然未知的必需事实名称；非空即 REVIEW。

    Returns:
        `(decision, reasons)`：decision 取值见 `k_decision_values`，reasons 是判定依据
        的原文摘要，PASS 时为空列表。

    Note:
        - 提示级规则（R20/R23）不降判定：它们只提示标注待补齐，不表示检查发现问题。
        - `result=finding` 与 `result=unknown` 都会进入 REVIEW：覆盖项发现异常或无法
          下结论时，不能让空 `issues` 把整集送进 PASS。
        - `not_applicable` 表示该流本不属于本集，不参与复核判定。
    """
    v_cov = list(v_coverage or ())
    v_errors = [js for js in v_cov if js.get("execution") == k_execution_error]
    if v_errors:
        v_reasons = [f"检查执行失败：{_coverage_label(js)}" for js in v_errors]
        return k_decision_qc_failed, v_reasons
    v_not_run = [js for js in v_cov if js.get("execution") == k_execution_not_run]
    if v_not_run:
        v_reasons = [f"检查未执行：{_coverage_label(js)}" for js in v_not_run]
        return k_decision_qc_failed, v_reasons

    if b_hard_violation:
        return k_decision_reject, ["已证实的原始数据硬损坏"]

    v_reasons: List[str] = []
    for js_item in v_cov:
        str_label = _coverage_label(js_item)
        str_execution = js_item.get("execution")
        str_result = js_item.get("result")
        # 不适用表示该流本来不属于本集（例如单臂机型没有右臂），不是关键未知。
        if str_execution == k_execution_not_applicable:
            continue
        if str_execution == k_execution_insufficient:
            _append_reason(v_reasons, f"覆盖不足：{str_label} {js_item.get('reason')}"
                           .rstrip())
        elif str_result == k_result_finding:
            _append_reason(v_reasons, f"复核项：{str_label} {js_item.get('reason')}"
                           .rstrip())
        elif str_result == k_result_unknown:
            _append_reason(v_reasons, f"关键未知：{str_label} {js_item.get('reason')}"
                           .rstrip())
    for js_issue in v_issues or ():
        if str(js_issue.get("rule") or "")[:3] in k_rule_hint_prefixes:
            continue
        _append_reason(v_reasons, str(js_issue.get("reason") or ""))
    for str_unknown in v_unknown_required or ():
        _append_reason(v_reasons, f"关键未知：{str_unknown}")
    if v_reasons:
        return k_decision_review, v_reasons
    return k_decision_pass, []


def _with_defaults(js_value: Any, v_fields: Sequence[str]) -> Dict[str, Any]:
    """把缺省字段补成空串；调用方给的值原样保留（含额外键）。"""
    if js_value is None:
        return {str_field: "" for str_field in v_fields}
    if not isinstance(js_value, dict):
        raise ValueError(f"字段组必须是对象：{js_value!r}")
    js_out = {str_field: "" for str_field in v_fields}
    js_out.update(js_value)
    return js_out


def _normalize_inputs(js_inputs: Any) -> Dict[str, Dict[str, Any]]:
    """归一 inputs：raw/derived/annotation 每组至少含 version 与 digest。"""
    if js_inputs is None:
        js_src: Dict[str, Any] = {}
    elif isinstance(js_inputs, dict):
        js_src = js_inputs
    else:
        raise ValueError(f"inputs 必须是对象：{js_inputs!r}")
    js_out: Dict[str, Dict[str, Any]] = {}
    for str_group in k_input_groups:
        js_out[str_group] = _with_defaults(js_src.get(str_group), k_input_fields)
    return js_out


def _validate_issue(js_issue: Any, n_idx: int) -> Dict[str, Any]:
    """校验问题元素沿用 QcIssue.to_json() 形状：rule/severity/reason 必填。"""
    if not isinstance(js_issue, dict):
        raise ValueError(f"issues[{n_idx}] 必须是对象：{js_issue!r}")
    for str_key in ("rule", "severity", "reason"):
        if str_key not in js_issue:
            raise ValueError(f"issues[{n_idx}] 缺少字段：{str_key}")
    return dict(js_issue)


def _normalize_list(v_value: Any, str_name: str) -> List[Any]:
    """把可缺省列表归一为空列表；非列表报 ValueError。"""
    if v_value is None:
        return []
    if isinstance(v_value, (str, bytes)) or not isinstance(v_value, (list, tuple)):
        raise ValueError(f"{str_name} 必须是列表或 None：{v_value!r}")
    return list(v_value)


def build_mm_report(js_identity: Optional[Dict[str, Any]],
                    js_inputs: Optional[Dict[str, Any]],
                    js_configuration: Optional[Dict[str, Any]],
                    js_execution: Optional[Dict[str, Any]],
                    v_coverage: Sequence[Dict[str, Any]],
                    str_decision: str,
                    v_issues: Sequence[Dict[str, Any]],
                    v_decision_reasons: Optional[Sequence[str]] = None,
                    v_evidence_index: Optional[Sequence[Dict[str, Any]]] = None,
                    v_limitations: Optional[Sequence[Dict[str, Any]]] = None,
                    v_training_blockers: Optional[Sequence[str]] = None
                    ) -> Dict[str, Any]:
    """构造 schema_version=2 的单集报告（§7.1）。

    Args:
        js_identity: 项目、包、集、提交、round、generation、attempt、task；缺项填空题。
        js_inputs: 原始/派生/标注三组版本与摘要；缺组补空字段。
        js_configuration: mode、config_id/digest、规则/提取器/本体/档案版本；缺项空串。
        js_execution: 整体状态、Worker 与 converter 版本；缺项空串。
        v_coverage: 逐检查、逐流的覆盖项。
        str_decision: PASS / REVIEW / REJECT / QC_FAILED。
        v_issues: 完整问题集合，元素形状同 `QcIssue.to_json()`。
        v_decision_reasons: 判定依据摘要；与 `decision` 分开保存，便于审核页展示。
        v_evidence_index: 证据清单及来源引用；本版为空列表。
        v_limitations: 仍未知事实及影响，元素 `{code, detail}`。
        v_training_blockers: 可确定的训练阻断事实，元素为字符串。

    Returns:
        报告字典，顶层字段固定为 schema_version/mode/identity/inputs/configuration/
        execution/coverage/decision/decision_reasons/issues/evidence_index/
        limitations/training_blockers。

    Raises:
        ValueError: 结论取值非法、覆盖项或问题元素不合法、configuration.mode 与
            报告模式冲突。

    Note:
        `decision_reasons` 是 §7.1 最小字段之外的补充：`decision` 保持单个枚举值，
        判定依据单独成列，避免消费者把它误读为问题集合。
    """
    if str_decision not in k_decision_values:
        raise ValueError(f"decision 取值非法：{str_decision!r}")
    js_configuration_out = _with_defaults(js_configuration, k_configuration_fields)
    str_config_mode = js_configuration_out.get("mode")
    if str_config_mode and str_config_mode != k_mode_annotated_multimodal_v1:
        raise ValueError(f"configuration.mode 与报告模式冲突：{str_config_mode!r}")
    js_configuration_out["mode"] = k_mode_annotated_multimodal_v1

    v_coverage_out = [_validate_coverage_item(js_item, n_idx)
                      for n_idx, js_item in enumerate(v_coverage or ())]
    v_issues_out = [_validate_issue(js_issue, n_idx)
                    for n_idx, js_issue in enumerate(v_issues or ())]
    v_evidence_out: List[Dict[str, Any]] = []
    for n_idx, js_item in enumerate(
            _normalize_list(v_evidence_index, "evidence_index")):
        if not isinstance(js_item, dict):
            raise ValueError(f"evidence_index[{n_idx}] 必须是对象：{js_item!r}")
        v_evidence_out.append(dict(js_item))
    v_limitations_out: List[Dict[str, Any]] = []
    for n_idx, js_item in enumerate(_normalize_list(v_limitations, "limitations")):
        if not isinstance(js_item, dict):
            raise ValueError(f"limitations[{n_idx}] 必须是对象：{js_item!r}")
        v_limitations_out.append(dict(js_item))
    v_blockers_out: List[str] = []
    for v_item in _normalize_list(v_training_blockers, "training_blockers"):
        str_item = str(v_item or "").strip()
        if str_item and str_item not in v_blockers_out:
            v_blockers_out.append(str_item)
    return {
        "schema_version": k_schema_version,
        "mode": k_mode_annotated_multimodal_v1,
        "identity": _with_defaults(js_identity, k_identity_fields),
        "inputs": _normalize_inputs(js_inputs),
        "configuration": js_configuration_out,
        "execution": _with_defaults(js_execution, k_execution_fields),
        "coverage": v_coverage_out,
        "decision": str_decision,
        "decision_reasons": [str(v_reason) for v_reason in
                             _normalize_list(v_decision_reasons, "decision_reasons")],
        "issues": v_issues_out,
        "evidence_index": v_evidence_out,
        "limitations": v_limitations_out,
        "training_blockers": v_blockers_out,
    }
