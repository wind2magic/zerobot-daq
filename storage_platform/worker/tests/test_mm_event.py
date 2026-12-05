"""MM-E01 事件基础合法性与冻结标签定义测试（实施计划 §6.4）。

判别点：
- 瞬时事件（start=end）与空事件集合合法；
- 时间越界、负时长、重复 ID、字段类型错误必须出问题；
- 事件重叠、缺六阶段、无物体一致性检查——新规则不得沿这些旧约束报错；
- 冻结配置 `labels[]` 的 `arm_requirement` / `allowed_arms` 才约束手臂字段，
  未确认或未配置时保持未知；`event_kind` 与时间关系不作为错误。
"""

from __future__ import annotations

import pytest

from qc.config_contract import config_digest
from qc.io import schema
from qc.mm.event import check_event_basics
from qc.pipeline import run_episode_qc_v2


def _event(event_id="e1", label="L1", start=0, end=1000, arm=None):
    js_event = {"event_id": event_id, "label_id": label, "kind": "interval",
                "start_us": start, "end_us": end, "attrs": {}}
    if arm is not None:
        js_event["attrs"]["arm"] = arm
    return js_event


def _label(label_id="L1", kind="interval", requirement="required",
           allowed=None):
    """构造冻结配置里的一条标签定义。"""
    js_label = {"label_id": label_id, "name": label_id, "event_kind": kind,
                "start_definition": "开始定义", "end_definition": "结束定义",
                "arm_requirement": requirement}
    if allowed is not None:
        js_label["allowed_arms"] = list(allowed)
    return js_label


def _check(events, duration=1_000_000, bindings=None, labels=None):
    js_annotation = {"events": events}
    return check_event_basics(js_annotation, [], duration,
                              bindings if bindings is not None else {"L1": "GRASP"},
                              labels)


def test_instant_event_is_legal():
    out = _check([_event(start=5000, end=5000)])
    assert out["issues"] == []
    assert out["coverage"]["execution"] == "completed"
    assert out["coverage"]["result"] == "clear"


def test_empty_event_set_is_legal():
    out = _check([])
    assert out["issues"] == []
    assert out["coverage"]["sample_count"] == 0
    assert out["coverage"]["reason"] == "已提交空事件集"


def test_negative_duration_is_finding():
    out = _check([_event(start=9000, end=1000)])
    assert [js.rule for js in out["issues"]] == ["MM-E01"]
    assert "时长为负" in out["issues"][0].reason
    assert out["coverage"]["result"] == "finding"


def test_out_of_range_is_finding():
    out = _check([_event(start=0, end=2_000_000)])
    assert any("超出本集时间范围" in js.reason for js in out["issues"])


def test_duplicate_event_id_is_finding():
    out = _check([_event(event_id="dup"), _event(event_id="dup", start=2000, end=3000)])
    assert any("事件 ID 重复" in js.reason for js in out["issues"])


def test_bad_start_type_is_finding():
    js_event = _event()
    js_event["start_us"] = "1000"
    out = _check([js_event])
    assert any("整数微秒" in js.reason for js in out["issues"])


def test_overlap_and_missing_six_stages_are_not_issues():
    # 两类事件时间重叠、没有任何阶段序列、没有物体一致性：新规则不报这些。
    out = _check([
        {"event_id": "a", "label_id": "L1", "kind": "interval",
         "start_us": 0, "end_us": 5000, "attrs": {}},
        {"event_id": "b", "label_id": "L1", "kind": "interval",
         "start_us": 3000, "end_us": 8000, "attrs": {}},
    ])
    assert out["issues"] == []


def test_unmapped_label_is_semantics_issue():
    out = _check([_event(label="unknown-label")], bindings={"L1": "GRASP"})
    v_rules = [(js.rule, js.category) for js in out["issues"]]
    assert ("MM-E01", "semantics") in v_rules
    js_issue = out["issues"][0]
    assert js_issue.must_handle is True
    assert js_issue.acceptable_limitation is False
    assert js_issue.training_impact == "blocks"


def test_arm_value_must_be_known_when_present():
    out = _check([_event(arm="middle")])
    assert any("arm 取值非法" in js.reason for js in out["issues"])


# ------------------------------------- 冻结标签定义：手臂要求与允许范围

def test_required_arm_missing_is_p2_issue():
    """required 标签缺手臂：P2 复核问题，覆盖记 finding。"""
    out = _check([_event(arm=None)], labels=[_label(requirement="required")])
    v_issues = [js for js in out["issues"] if "需要手臂信息" in js.reason]
    assert len(v_issues) == 1
    js_issue = v_issues[0]
    assert js_issue.rule == "MM-E01"
    assert js_issue.severity == "P2"
    assert js_issue.category == "event"
    assert js_issue.must_handle is True
    assert js_issue.acceptable_limitation is False
    assert "事件 e1" in js_issue.reason
    assert out["coverage"]["result"] == "finding"
    assert out["stats"]["arm_required_missing_count"] == 1


def test_required_arm_present_is_clear():
    out = _check([_event(arm="left")], labels=[_label(requirement="required")])
    assert out["issues"] == []
    assert out["stats"]["arm_required_missing_count"] == 0


@pytest.mark.parametrize("str_requirement", ["optional", "none"])
def test_optional_and_none_do_not_require_arm(str_requirement):
    """optional / none：缺手臂不报错，也不要求补任何字段。"""
    out = _check([_event(arm=None)],
                 labels=[_label(requirement=str_requirement)])
    assert out["issues"] == []


def test_empty_arm_string_counts_as_missing_for_required():
    """空字符串按“未提供”处理；required 时仍报缺手臂。"""
    out = _check([_event(arm="")], labels=[_label(requirement="required")])
    assert any("需要手臂信息" in js.reason for js in out["issues"])


def test_allowed_arms_violation_is_issue():
    """allowed_arms 只允许 left 时，right 记问题且原因列出允许值。"""
    out = _check([_event(arm="right")],
                 labels=[_label(requirement="optional", allowed=["left"])])
    v_issues = [js for js in out["issues"] if "不在允许范围" in js.reason]
    assert len(v_issues) == 1
    assert "right" in v_issues[0].reason
    assert "left" in v_issues[0].reason
    assert v_issues[0].category == "event"
    assert out["stats"]["arm_not_allowed_count"] == 1


def test_allowed_arm_present_is_clear():
    out = _check([_event(arm="left")],
                 labels=[_label(requirement="optional", allowed=["left"])])
    assert out["issues"] == []


def test_invalid_arm_value_is_not_double_reported():
    """非法臂值只由基础合法性报一次，不额外报缺少/不允许。"""
    out = _check([_event(arm="middle")],
                 labels=[_label(requirement="required", allowed=["left"])])
    v_arm = [js for js in out["issues"] if "arm" in js.reason]
    assert len(v_arm) == 1
    assert "取值非法" in v_arm[0].reason


def test_label_outside_config_is_semantics_issue():
    """配置 labels 非空时，未出现在配置里的 label 记语义覆盖不足。"""
    out = _check([_event(label="L2")], bindings={"L1": "GRASP", "L2": "PLACE"},
                 labels=[_label("L1")])
    v_semantics = [js for js in out["issues"] if js.category == "semantics"]
    assert len(v_semantics) == 1
    assert "L2" in v_semantics[0].reason
    assert out["stats"]["unmapped_label_count"] == 1
    assert out["insufficient"] is True


def test_contract_zero_keeps_binding_behavior():
    """未提供配置 labels（契约 0）：保持原行为，不因缺 arm 报错。"""
    out = _check([_event(arm=None)], labels=None)
    assert out["issues"] == []
    assert out["stats"]["arm_required_missing_count"] == 0
    # 空列表同样按契约 0 处理。
    out = _check([_event(arm=None)], labels=[])
    assert out["issues"] == []
    # 未绑定标签仍按 map_bindings 报语义不足。
    out = _check([_event(label="unknown-label")], labels=[])
    assert any(js.category == "semantics" for js in out["issues"])


def test_event_kind_time_relation_is_not_an_error():
    """instant 带时长、interval 瞬时都不报错，只在 stats 计数。"""
    out = _check(
        [_event(event_id="e1", label="L1", start=0, end=1000),
         _event(event_id="e2", label="L2", start=500, end=500)],
        bindings={"L1": "GRASP", "L2": "PLACE"},
        labels=[_label("L1", kind="instant", requirement="optional"),
                _label("L2", kind="interval", requirement="optional")])
    assert out["issues"] == []
    assert out["stats"]["kind_time_mismatch_count"] == 2


def test_missing_event_kind_is_not_guessed():
    """配置标签缺 event_kind：不猜类型，也不因此报问题（但不算语义覆盖）。"""
    js_label = _label()
    js_label.pop("event_kind")
    out = _check([_event(arm="left", start=0, end=1000)], labels=[js_label])
    assert not any("event_kind" in js.reason for js in out["issues"])
    assert any(js.category == "semantics" for js in out["issues"])


def test_start_end_definitions_do_not_affect_judgment():
    """start/end 定义不参与判定：非空、缺失都按同一合法性规则。"""
    js_full = _label()
    js_bare = _label()
    js_bare.pop("start_definition")
    js_bare.pop("end_definition")
    v_events = [_event(arm="left", start=5000, end=5000)]
    assert _check(v_events, labels=[js_full])["issues"] == \
        _check(v_events, labels=[js_bare])["issues"]


# ------------------------------------------------- v2 报告接线

def _v2_config(v_labels):
    """最小可校验配置：只提供 labels（其余检查由各模块记 insufficient）。"""
    return {"config_contract_version": "1",
            "mode": "annotated_multimodal_v1",
            "rules_version": "qc_v2.0",
            "extractor_version": "fx_v1.3",
            "report_schema_version": "2",
            "mapping_version": "m1",
            "labels": list(v_labels)}


def _run_v2_with_config(js_config, v_events):
    """用独立配置跑单集 v2 入口，返回报告。"""
    import test_mm_report as mm_helpers

    js_report = mm_helpers._converter_report()
    js_profile = mm_helpers.build_robot_profile("recorder-v0-force", js_report)
    js_episode = mm_helpers._episode_input()
    js_episode["annotation"]["events"] = v_events
    js_episode["config_digest"] = config_digest(js_config)
    js_params = {"quality_config": js_config,
                 "quality_config_digest": config_digest(js_config)}
    return run_episode_qc_v2(js_episode, {}, schema.default_template(),
                             js_profile, {}, js_report,
                             mm_helpers._frames(), js_parameters=js_params)


def test_v2_report_reports_arm_requirement_and_allowed_arms():
    """v2 报告里 required 缺手臂与 allowed_arms 违反都进 issues，判 REVIEW。"""
    js_config = _v2_config([
        _label("L1", requirement="required", allowed=["left"]),
        _label("L2", requirement="optional", allowed=["left"]),
    ])
    js_out = _run_v2_with_config(js_config, [
        _event(event_id="e1", label="L1", arm=None),
        _event(event_id="e2", label="L2", arm="right", start=2000, end=3000),
    ])
    v_mm = [js for js in js_out["issues"] if js["rule"] == "MM-E01"]
    assert any("需要手臂信息但未提供" in js["reason"] for js in v_mm)
    assert any("不在允许范围" in js["reason"] for js in v_mm)
    assert js_out["decision"] == "REVIEW"
    # 事件定义已随配置冻结：不再声称“未配置”，但仍保留人工确认与证据窗口说明。
    v_codes = [js["code"] for js in js_out["limitations"]]
    assert "mm_event_definitions_configured" in v_codes
    assert "mm_event_definitions_not_configured" not in v_codes


def test_v2_report_without_config_labels_keeps_legacy_limitation():
    """契约 0：v2 报告仍标事件定义未配置，且不因缺手臂报问题。"""
    import test_mm_report as mm_helpers

    js_report = mm_helpers._converter_report()
    js_profile = mm_helpers.build_robot_profile("recorder-v0-force", js_report)
    js_episode = mm_helpers._episode_input()
    js_episode["annotation"]["events"] = [_event(arm=None)]
    js_out = run_episode_qc_v2(js_episode, {}, schema.default_template(),
                               js_profile, {}, js_report, mm_helpers._frames())
    v_mm = [js for js in js_out["issues"] if js["rule"] == "MM-E01"]
    assert not any("需要手臂信息" in js["reason"] for js in v_mm)
    v_codes = [js["code"] for js in js_out["limitations"]]
    assert "mm_event_definitions_not_configured" in v_codes
