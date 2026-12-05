"""schema_version=2 报告模型与逐流覆盖的单元测试（实施计划 §7.1/§7.2）。

覆盖：coverage 值域校验、决策聚合顺序、缺流时的覆盖与训练阻断、
`run_episode_qc_v2` 的最小输入与模式校验。全部纯逻辑，特征层从内存结构构造。
"""

from __future__ import annotations

import sys
from pathlib import Path

import pytest

k_repo_root = Path(__file__).resolve().parents[2]
for str_path in (str(k_repo_root / "python"), str(k_repo_root / "worker")):
    if str_path not in sys.path:
        sys.path.insert(0, str_path)

from qc.decision.decision import k_rule_hint_prefixes, k_rule_review_prefixes
from qc.event_qc.issue import (QcIssue, apply_rule_semantics, k_category_values,
                               rule_semantics)
from qc.config_contract import config_digest
from qc.io import schema
from qc.pipeline import QcError, run_episode_qc, run_episode_qc_v2
from qc.profile.robot_profile import build_robot_profile
from qc.report import mm_report
from qc.report.json_report import k_qc_report_schema_version

k_camera_features = {
    "cam_d435": "observation.images.base_0_rgb",
    "cam_d405_left": "observation.images.left_wrist_0_rgb",
    "cam_d405_right": "observation.images.right_wrist_0_rgb",
}
k_required_streams = (
    "cameras/head",
    "cameras/left_wrist",
    "cameras/right_wrist",
    "arm/left",
    "arm/right",
    "gripper/left",
    "gripper/right",
)


# ---------------------------------------------------------------- helpers

def _state16(n_left_gripper=1.0, n_right_gripper=1.0):
    """构造 16 维 state：左右臂 7 关节全 0，夹爪分别取给定值。"""
    v_state = [0.0] * 16
    v_state[7] = n_left_gripper
    v_state[15] = n_right_gripper
    return v_state


def _frames(n_len=30, b_state=True, n_gap_at=None, f_gap_sec=1.0):
    """构造逐帧数据；`n_gap_at` 之后的时间戳整体后移，制造实测缺口。"""
    v_frames = []
    for n_idx in range(n_len):
        f_ts = n_idx / 30.0
        if n_gap_at is not None and n_idx >= n_gap_at:
            f_ts += f_gap_sec
        js_row = {"index": n_idx, "frame_index": n_idx, "timestamp": f_ts}
        if b_state:
            js_row["observation.state"] = _state16()
            js_row["action"] = _state16()
        v_frames.append(js_row)
    return v_frames


def _converter_report(v_cameras=tuple(k_camera_features)):
    """构造内转报告：只登记指定相机，features 与 camera_features 一致。"""
    js_cameras = {str_cam: k_camera_features[str_cam] for str_cam in v_cameras}
    return {
        "converter": {"name": "hdf5_lerobot", "version": "test-converter"},
        "provenance": {
            "recorder_profile": "recorder-v0-force",
            "fps": 30.0,
            "camera_features": js_cameras,
            "features": {str_feature: {"dtype": "video"}
                         for str_feature in js_cameras.values()},
        },
    }


def _episode_input(n_episode=0):
    """构造最小 episode 输入：成功结果、空事件集、标注摘要齐全。"""
    return {
        "episode_index": n_episode,
        "duration_us": 1_000_000,
        "worker_version": "test-worker",
        "annotation": {
            "episode": {"outcome": "success", "instruction": {"text": "plug"}},
            "events": [],
        },
        "annotation_digest": "a" * 64,
    }


def _run_v2(js_report, v_frames=None, js_episode_input=None, js_parameters=None):
    """按固定 profile 跑 v2 入口，返回报告；js_parameters 覆盖冻结配置来源。"""
    js_report = js_report or {}
    js_profile = build_robot_profile("recorder-v0-force", js_report)
    return run_episode_qc_v2(
        js_episode_input or _episode_input(), {}, schema.default_template(),
        js_profile, {}, js_report, v_frames if v_frames is not None else _frames(),
        js_parameters=js_parameters)


def _v1_config(js_labels=None):
    """最小配置契约 v1 正文；labels 用于事件语义覆盖。"""
    js_config = {"config_contract_version": "1",
                 "mode": "annotated_multimodal_v1"}
    if js_labels is not None:
        js_config["labels"] = js_labels
    return js_config


def _frozen_params(js_config):
    """带正确摘要的任务参数。"""
    return {"quality_config": js_config,
            "quality_config_digest": config_digest(js_config)}



def _full_v1_config(f_rate_hz=30.0):
    """冻结配置：三路相机、双臂/双夹爪列映射与已确认时间声明。"""
    return {
        "config_contract_version": "1",
        "mode": "annotated_multimodal_v1",
        "rules_version": "qc_v2.0",
        "extractor_version": "fx_v1.3",
        "report_schema_version": "2",
        "mapping_version": "m1",
        "labels": [],
        "evidence": {"search_padding_us": 500_000},
        "time": {
            "streams": {"state": {"timestamp_column": "timestamp", "unit": "s",
                                  "clock_domain": "host_monotonic",
                                  "timestamp_kind": "recorded",
                                  "expected_rate_hz": f_rate_hz}},
            "alignment": {"reference_stream": "state",
                          "transform": {"scale": 1.0, "offset_us": 0},
                          "max_error_us": 20000, "confirmed": True,
                          "source_ref": "robot02_v3"},
        },
        "layout": {
            "cameras": [
                {"role": "head",
                 "feature": "observation.images.base_0_rgb",
                 "required": True},
                {"role": "left_wrist",
                 "feature": "observation.images.left_wrist_0_rgb",
                 "required": True},
                {"role": "right_wrist",
                 "feature": "observation.images.right_wrist_0_rgb",
                 "required": True},
            ],
            "arms": {
                "left": {"recorded": {"column": "observation.state",
                                      "indices": [0, 1, 2, 3, 4, 5, 6],
                                      "joint_names": [f"l{i}" for i in range(7)]}},
                "right": {"recorded": {"column": "observation.state",
                                       "indices": [8, 9, 10, 11, 12, 13, 14],
                                       "joint_names": [f"r{i}" for i in range(7)]}},
            },
            "grippers": {
                "left": {"recorded": {"column": "observation.state",
                                      "indices": [7],
                                      "joint_names": ["left_gripper"]},
                         "command": {"column": "action", "indices": [7],
                                     "joint_names": ["left_gripper"]},
                         "normalization": {"closed_value": 0.0,
                                           "open_value": 1.0}},
                "right": {"recorded": {"column": "observation.state",
                                       "indices": [15],
                                       "joint_names": ["right_gripper"]},
                          "command": {"column": "action", "indices": [15],
                                      "joint_names": ["right_gripper"]},
                          "normalization": {"closed_value": 0.0,
                                            "open_value": 1.0}},
            },
        },
        "robot": {},
        "thresholds": {"grippers": {"left": {"confirmed": True},
                                    "right": {"confirmed": True}}},
        "training": {},
    }


def _frozen_full_params(js_config=None):
    """带正确摘要的冻结配置任务参数。"""
    js_config = js_config or _full_v1_config()
    return {"quality_config": js_config,
            "quality_config_digest": config_digest(js_config)}


def _clear_sections(monkeypatch):
    """把相机/关节/夹爪规则替换为空结果，聚焦被测判定路径。"""
    from qc import pipeline as pipeline_mod

    def _clear(*_args, **_kwargs):
        return {"issues": [], "coverage": [], "candidates": [], "stats": {}}

    monkeypatch.setattr(pipeline_mod.mm_camera, "check_cameras", _clear)
    monkeypatch.setattr(pipeline_mod.mm_joint_rules, "check_joint_rules", _clear)
    monkeypatch.setattr(pipeline_mod.mm_gripper_rules, "check_gripper_rules", _clear)
    monkeypatch.setattr(pipeline_mod.mm_joint_gripper, "check_joint_gripper", _clear)

def _episode_with_event(str_label="lbl_grasp"):
    """带一个区间事件的 episode 输入，用于事件语义覆盖断言。"""
    js_input = _episode_input()
    js_input["annotation"] = {
        "episode": {"outcome": "success", "instruction": {"text": "plug"}},
        "events": [{"event_id": "e1", "label_id": str_label, "kind": "interval",
                    "start_us": 0, "end_us": 1000, "attrs": {"arm": "left"}}],
    }
    return js_input


def _mm_e01_issues(js_report):
    """取 MM-E01 语义覆盖不足的问题。"""
    return [js_issue for js_issue in js_report["issues"]
            if js_issue.get("rule") == "MM-E01"
            and "语义覆盖不足" in str(js_issue.get("reason") or "")]


def _coverage_map(js_report):
    """把覆盖项按 (stream, rule) 索引，便于逐项断言。"""
    return {(js_item["stream"], js_item["rule"]): js_item
            for js_item in js_report["coverage"]}


def _item(str_execution="completed", str_result="clear", str_stream="arm/left"):
    """构造一条用于决策聚合的已完成覆盖项。"""
    return mm_report.make_coverage_item(
        str_stream, "MM-I02", str_execution, str_result, 0, 1000, [], 30, "")


# ------------------------------------------------- coverage 值域与数据结构

@pytest.mark.parametrize("str_execution", mm_report.k_execution_values)
@pytest.mark.parametrize("str_result", mm_report.k_result_values)
def test_coverage_item_accepts_contract_values(str_execution, str_result):
    """execution 五值 × result 三值都必须能构造出固定字段的覆盖项。"""
    js_item = mm_report.make_coverage_item(
        "arm/left", "MM-I02", str_execution, str_result, 0, 966667,
        [[1000, 2000]], 30, "reason")
    assert js_item["stream"] == "arm/left"
    assert js_item["rule"] == "MM-I02"
    assert js_item["execution"] == str_execution
    assert js_item["result"] == str_result
    assert js_item["valid_start_us"] == 0
    assert js_item["valid_end_us"] == 966667
    assert js_item["gaps_us"] == [[1000, 2000]]
    assert js_item["sample_count"] == 30
    assert js_item["reason"] == "reason"


def test_coverage_item_rejects_unknown_execution():
    with pytest.raises(ValueError):
        mm_report.make_coverage_item("arm/left", "MM-I02", "done", "clear")


def test_coverage_item_rejects_unknown_result():
    with pytest.raises(ValueError):
        mm_report.make_coverage_item("arm/left", "MM-I02", "completed", "ok")


@pytest.mark.parametrize("str_stream, str_rule", [("", "MM-I02"), ("arm/left", "")])
def test_coverage_item_requires_stream_and_rule(str_stream, str_rule):
    with pytest.raises(ValueError):
        mm_report.make_coverage_item(str_stream, str_rule, "completed", "clear")


def test_coverage_item_rejects_inverted_interval():
    with pytest.raises(ValueError):
        mm_report.make_coverage_item("arm/left", "MM-I02", "completed", "clear",
                                     2000, 1000)


@pytest.mark.parametrize("js_kwargs", [
    {"opt_valid_start_us": -1},
    {"opt_valid_end_us": -1},
    {"opt_sample_count": -1},
    {"opt_sample_count": 1.5},
    {"opt_gaps_us": [[-1, 10]]},
    {"opt_gaps_us": [[10, 10]]},
    {"opt_gaps_us": [[20, 10]]},
    {"opt_gaps_us": [[1, 2, 3]]},
    {"opt_gaps_us": "0-10"},
])
def test_coverage_item_rejects_out_of_range_values(js_kwargs):
    with pytest.raises(ValueError):
        mm_report.make_coverage_item("arm/left", "MM-I02", "completed", "clear",
                                     **js_kwargs)


def test_coverage_item_keeps_unknown_gaps_distinct_from_empty_gaps():
    """None 表示缺口未核验，空列表表示已核验且没有缺口，两者不能合并。"""
    js_unknown = mm_report.make_coverage_item(
        "cameras/head", "MM-I02", "completed", "clear")
    js_clear = mm_report.make_coverage_item(
        "arm/left", "MM-I02", "completed", "clear", 0, 1000, [], 30)
    assert js_unknown["gaps_us"] is None
    assert js_unknown["sample_count"] is None
    assert js_clear["gaps_us"] == []
    assert js_clear["sample_count"] == 30


# ------------------------------------------------------- 决策聚合顺序

def test_aggregate_error_beats_hard_violation():
    """执行失败优先于硬损坏：没有可批准的新机器结论。"""
    str_decision, v_reasons = mm_report.aggregate_decision(
        [_item("error", "unknown")], [], b_hard_violation=True)
    assert str_decision == "QC_FAILED"
    assert v_reasons and "arm/left" in v_reasons[0]


def test_aggregate_not_run_is_qc_failed():
    str_decision, v_reasons = mm_report.aggregate_decision(
        [_item("not_run", "unknown")], [])
    assert str_decision == "QC_FAILED"
    assert v_reasons


def test_aggregate_hard_violation_is_reject():
    str_decision, v_reasons = mm_report.aggregate_decision(
        [_item(), _item(str_stream="arm/right")], [], b_hard_violation=True)
    assert str_decision == "REJECT"
    assert v_reasons == ["已证实的原始数据硬损坏"]


def test_aggregate_insufficient_is_review():
    str_decision, v_reasons = mm_report.aggregate_decision(
        [_item(), _item("insufficient", "unknown", "cameras/head")], [])
    assert str_decision == "REVIEW"
    assert any("cameras/head" in str_reason for str_reason in v_reasons)


def test_aggregate_unknown_result_is_review():
    str_decision, _ = mm_report.aggregate_decision(
        [_item("completed", "unknown", "gripper/right")], [])
    assert str_decision == "REVIEW"


def test_aggregate_coverage_finding_is_review():
    str_decision, v_reasons = mm_report.aggregate_decision(
        [_item("completed", "finding", "time_axis")], [])
    assert str_decision == "REVIEW"
    assert any("复核项" in str_reason for str_reason in v_reasons)


def test_aggregate_blocking_issue_is_review():
    v_issues = [{"rule": "MM-T01", "severity": "P2", "reason": "时间戳倒退"}]
    str_decision, v_reasons = mm_report.aggregate_decision([_item()], v_issues)
    assert str_decision == "REVIEW"
    assert "时间戳倒退" in v_reasons


def test_aggregate_hint_only_issue_stays_pass():
    """提示级规则只提示标注待补齐，不能把全部检查通过的集降级。"""
    v_issues = [{"rule": "R20", "severity": "P2", "reason": "标签未绑定"},
                {"rule": "R23", "severity": "P2", "reason": "指令待补齐"}]
    str_decision, v_reasons = mm_report.aggregate_decision([_item()], v_issues)
    assert str_decision == "PASS"
    assert v_reasons == []


def test_aggregate_unknown_required_is_review():
    str_decision, v_reasons = mm_report.aggregate_decision(
        [_item()], [], v_unknown_required=["calibration"])
    assert str_decision == "REVIEW"
    assert "calibration" in v_reasons[0]


def test_aggregate_all_completed_clear_is_pass():
    str_decision, v_reasons = mm_report.aggregate_decision(
        [_item(), _item(str_stream="arm/right"),
         _item(str_stream="cameras/head")], [])
    assert str_decision == "PASS"
    assert v_reasons == []


def test_aggregate_not_applicable_is_not_a_review_trigger():
    """单臂机型缺右侧部件属于不适用，不能记成关键未知。"""
    str_decision, v_reasons = mm_report.aggregate_decision(
        [_item(), _item("not_applicable", "unknown", "arm/right")], [])
    assert str_decision == "PASS"
    assert v_reasons == []


# ------------------------------------------------------- 报告字段与校验

def test_build_mm_report_fills_minimum_fields():
    js_report = mm_report.build_mm_report(
        {}, {}, {}, {}, [], "PASS", [])
    assert js_report["schema_version"] == 2
    assert js_report["mode"] == mm_report.k_mode_annotated_multimodal_v1
    for str_key in ("identity", "inputs", "configuration", "execution", "coverage",
                    "decision", "decision_reasons", "issues", "evidence_index",
                    "limitations", "training_blockers"):
        assert str_key in js_report
    # 缺失的身份与配置字段保留空串，不填猜测值。
    assert set(js_report["identity"]) == set(mm_report.k_identity_fields)
    assert all(js_report["identity"][str_field] == ""
               for str_field in mm_report.k_identity_fields)
    assert set(js_report["inputs"]) == set(mm_report.k_input_groups)
    for str_group in mm_report.k_input_groups:
        assert js_report["inputs"][str_group]["version"] == ""
        assert js_report["inputs"][str_group]["digest"] == ""
    assert js_report["configuration"]["mode"] == \
        mm_report.k_mode_annotated_multimodal_v1
    assert js_report["execution"]["worker_version"] == ""


def test_build_mm_report_rejects_unknown_decision():
    with pytest.raises(ValueError):
        mm_report.build_mm_report({}, {}, {}, {}, [], "OK", [])


def test_build_mm_report_rejects_mode_conflict():
    with pytest.raises(ValueError):
        mm_report.build_mm_report({}, {}, {"mode": "legacy"}, {}, [], "PASS", [])


def test_build_mm_report_rejects_malformed_issue():
    with pytest.raises(ValueError):
        mm_report.build_mm_report({}, {}, {}, {}, [], "REVIEW",
                                  [{"rule": "R15", "reason": "缺 severity"}])


def test_build_mm_report_rejects_malformed_coverage_item():
    with pytest.raises(ValueError):
        mm_report.build_mm_report({}, {}, {}, {}, [{"stream": "arm/left"}],
                                  "PASS", [])


# ---------------------------------------------- v2 入口：字段、覆盖与阻断

def test_run_episode_qc_v2_minimal_input_returns_schema2():
    js_report = _converter_report()
    js_out = _run_v2(js_report, _frames(),
                     js_parameters=_frozen_full_params())
    assert js_out["schema_version"] == 2
    assert js_out["mode"] == mm_report.k_mode_annotated_multimodal_v1
    assert js_out["decision"] in mm_report.k_decision_values
    assert js_out["execution"]["status"] == "completed"
    # converter_version 只认执行 QC 的转换器版本；直接调用入口没有该上下文时留空串，
    # 不回落到上游转换报告的 converter.version。
    assert js_out["execution"]["converter_version"] == ""
    assert js_out["identity"]["episode_index"] == 0
    assert js_out["identity"]["project_id"] == ""
    assert js_out["configuration"]["mode"] == \
        mm_report.k_mode_annotated_multimodal_v1
    # 覆盖来自冻结配置与规则：双臂/双夹爪由 J01/G01 输出，时间轴 T01/T02；
    # 不再有 MM-I02 声明覆盖。
    map_cov = _coverage_map(js_out)
    for str_stream in ("arm/left", "arm/right", "gripper/left", "gripper/right"):
        assert (str_stream, "MM-J01" if str_stream.startswith("arm/")
                else "MM-G01") in map_cov, str_stream
    assert ("time_axis", "MM-T01") in map_cov
    assert ("time_axis", "MM-T02") in map_cov
    assert not any(js_rule == "MM-I02" for _js_stream, js_rule in map_cov)
    # 相机没有输入计划：MM-C01 记 insufficient，不伪造 clear。
    for str_role in ("head", "left_wrist", "right_wrist"):
        js_camera = map_cov[(f"cameras/{str_role}", "MM-C01")]
        assert js_camera["execution"] == "insufficient"
        assert js_camera["reason"] == "video_plan_missing"
    # 问题元素沿用 QcIssue.to_json() 形状。
    for js_issue in js_out["issues"]:
        assert {"rule", "severity", "reason"} <= set(js_issue)


def test_run_episode_qc_v2_missing_streams_are_insufficient_with_blockers():
    """无冻结配置且无 state 列：J01/G01 与相机全部 insufficient，不得伪 completed。"""
    js_out = _run_v2({"provenance": {"recorder_profile": "recorder-v0-force",
                                     "fps": 30.0}},
                     _frames(b_state=False))
    map_cov = _coverage_map(js_out)
    for str_stream in ("arm/left", "arm/right", "gripper/left", "gripper/right"):
        js_item = next(js_item for (str_name, _js_rule), js_item in map_cov.items()
                       if str_name == str_stream)
        assert js_item["execution"] == "insufficient", (str_stream, js_item)
        assert js_item["result"] == "unknown", (str_stream, js_item)
        assert f"stream_insufficient:{str_stream}" in js_out["training_blockers"]
    assert map_cov[("cameras", "MM-C01")]["reason"] == "config_body_missing"
    assert js_out["decision"] == "REVIEW"
    # 时间轴本身可用：帧时间戳齐全，不能因为其他流缺失而标 error。
    assert map_cov[("time_axis", "MM-T01")]["execution"] == "completed"


def test_run_episode_qc_v2_confirmed_camera_missing_is_training_blocker():
    """配置声明三路相机但计划没有视频：MM-C01 insufficient 并产生训练阻断。"""
    js_params = _frozen_full_params()
    js_params["input_plan"] = {"episode_index": 0, "items": [],
                               "insufficient": []}
    js_out = _run_v2(_converter_report(), _frames(), js_parameters=js_params)
    map_cov = _coverage_map(js_out)
    for str_role in ("head", "left_wrist", "right_wrist"):
        js_camera = map_cov[(f"cameras/{str_role}", "MM-C01")]
        assert js_camera["execution"] == "insufficient"
        assert js_camera["result"] == "unknown"
        assert js_camera["reason"] == "video_plan_missing"
        assert f"stream_insufficient:cameras/{str_role}" in \
            js_out["training_blockers"]


def test_run_episode_qc_v2_records_time_gap_as_coverage_finding():
    """实测缺口进入 MM-T02 的 gaps_us，只触发复核（旧同步层不再 REJECT）。"""
    js_out = _run_v2(_converter_report(), _frames(n_len=30, n_gap_at=15),
                     js_parameters=_frozen_full_params())
    js_t02 = _coverage_map(js_out)[("time_axis", "MM-T02")]
    assert js_t02["execution"] == "completed"
    assert js_t02["result"] == "finding"
    assert js_t02["gaps_us"] == [[466667, 1500000]]
    assert js_out["decision"] == "REVIEW"


def test_run_episode_qc_v2_rejects_unknown_mode():
    js_report = _converter_report()
    js_profile = build_robot_profile("recorder-v0-force", js_report)
    with pytest.raises(ValueError):
        run_episode_qc_v2(_episode_input(), {}, schema.default_template(),
                          js_profile, {}, js_report, _frames(),
                          str_mode="legacy_v1")


def test_run_episode_qc_v2_does_not_change_schema1_output(monkeypatch):
    """schema=1 输出保持不变：v2 只读复用，不能改写 `_reasons`/`_hints`。"""


    from qc import pipeline as pipeline_mod

    def _clear(*_args, **_kwargs):
        return {"issues": [], "coverage": [], "candidates": [], "stats": {}}

    _clear_sections(monkeypatch)
    js_report = _converter_report()
    js_profile = build_robot_profile("recorder-v0-force", js_report)
    v_frames = _frames()
    js_v1 = run_episode_qc(_episode_input(), {}, schema.default_template(),
                           js_profile, {}, js_report, v_frames)
    assert js_v1["schema_version"] == k_qc_report_schema_version == 1
    assert "_reasons" in js_v1
    assert "_hints" in js_v1
    js_v2 = run_episode_qc_v2(_episode_input(), {}, schema.default_template(),
                              js_profile, {}, js_report, v_frames,
                              js_parameters=_frozen_full_params())
    assert js_v2["schema_version"] == 2
    assert "_reasons" not in js_v2
    assert "_hints" not in js_v2
    # 新模式停用旧事件分阈值：v1 因阈值判 REVIEW，v2 只看覆盖/问题/硬损坏。
    assert js_v1["decision"] == "REVIEW"
    assert js_v2["decision"] == "PASS"


# ------------------------------------ 问题语义标记（实施计划 §7.2/§8.1）

k_legacy_issue_keys = {
    "rule", "severity", "reason", "event_id", "event_type", "s_event",
    "jump_to_us", "window_us", "arm",
}


def _semantic_marks(js_issue):
    """取问题里的语义标记字段（缺失为 None），便于整组断言。"""
    return {str_key: js_issue.get(str_key) for str_key in
            ("category", "hard_reject", "must_handle", "acceptable_limitation",
             "training_impact")}


def test_issue_json_omits_unset_semantic_marks():
    """未标记的问题序列化后字段集合与旧模型一致，不出现新键。"""
    js_issue = QcIssue("R14", "P2", "缺失必需事件", jump_to_us=0)
    assert js_issue.to_json() == {"rule": "R14", "severity": "P2",
                                  "reason": "缺失必需事件", "jump_to_us": 0}


def test_issue_json_emits_explicit_false_and_fact_lists():
    """显式 False 与事实列表必须写出：“明确不允许”与“未标注”是两种含义。"""
    js_issue = QcIssue(
        "MM-T02", "P2", "实测缺口", category="time", hard_reject=False,
        must_handle=True, acceptable_limitation=True, training_impact="none",
        unknown_facts=["遮挡期间的抓取细节"],
        pending_confirmation=["缺口是否由丢帧导致"])
    js_json = js_issue.to_json()
    assert js_json["hard_reject"] is False
    assert js_json["acceptable_limitation"] is True
    assert js_json["training_impact"] == "none"
    assert js_json["category"] == "time"
    assert js_json["unknown_facts"] == ["遮挡期间的抓取细节"]
    assert js_json["pending_confirmation"] == ["缺口是否由丢帧导致"]


@pytest.mark.parametrize("js_kwargs", [
    {"category": "hard_reject"},
    {"training_impact": "review"},
    {"must_handle": "yes"},
    {"unknown_facts": "遮挡"},
    {"pending_confirmation": [1]},
])
def test_issue_rejects_invalid_semantic_marks(js_kwargs):
    """取值域之外的标记立即失败，不把拼错的类别写进报告。"""
    with pytest.raises(ValueError):
        QcIssue("R14", "P2", "缺失必需事件", **js_kwargs)


def test_rule_semantics_cover_decision_prefixes():
    """规则语义表覆盖判定用前缀：提示级不必须处理，其余 REVIEW 规则必须处理。"""
    for str_prefix in k_rule_hint_prefixes:
        js_marks = rule_semantics(str_prefix)
        assert js_marks["must_handle"] is False, str_prefix
        assert js_marks["category"] in k_category_values, str_prefix
    for str_prefix in k_rule_review_prefixes:
        # R05 是“边界误差达标”的通过分支，不产生问题。
        if str_prefix == "R05":
            continue
        js_marks = rule_semantics(str_prefix)
        assert js_marks["must_handle"] is True, str_prefix
        assert js_marks["category"] in k_category_values, str_prefix
    assert rule_semantics("MM-T01") == {"category": "time", "must_handle": True}
    assert rule_semantics("NOPE") == {}


def test_apply_rule_semantics_keeps_explicit_marks():
    """显式标记优先于规则默认值；本函数不推断硬拒绝或可接受限制。"""
    js_out = apply_rule_semantics({
        "rule": "R15", "severity": "P2", "reason": "临界掉帧",
        "category": "time", "must_handle": False})
    assert js_out["category"] == "time"
    assert js_out["must_handle"] is False
    assert "hard_reject" not in js_out
    assert "acceptable_limitation" not in js_out
    assert "training_impact" not in js_out


def test_run_episode_qc_v2_hard_reject_only_from_mm_t01():
    """重复时间戳：v1 仍按 R15 REJECT；v2 只由 MM-T01 硬拒绝，不带 R15。"""
    v_frames = _frames()
    v_frames[10]["timestamp"] = v_frames[9]["timestamp"]
    js_report = _converter_report()
    js_profile = build_robot_profile("recorder-v0-force", js_report)
    js_v1 = run_episode_qc(_episode_input(), {}, schema.default_template(),
                           js_profile, {}, js_report, v_frames)
    js_v2 = run_episode_qc_v2(_episode_input(), {}, schema.default_template(),
                              js_profile, {}, js_report, v_frames)
    assert js_v1["issues"]
    for js_issue in js_v1["issues"]:
        assert set(js_issue) <= k_legacy_issue_keys, js_issue
    assert js_v1["decision"] == "REJECT"
    v_rules = [js_issue.get("rule") for js_issue in js_v2["issues"]]
    assert "R15" not in v_rules
    assert js_v2["decision"] == "REJECT"
    js_mm = next(js_issue for js_issue in js_v2["issues"]
                 if js_issue["rule"] == "MM-T01")
    assert _semantic_marks(js_mm) == {
        "category": "time", "hard_reject": True, "must_handle": True,
        "acceptable_limitation": False, "training_impact": "blocks"}


def test_run_episode_qc_v2_sync_dropout_is_hint_not_reject():
    """掉帧/周期偏差：不再内联 R15、不 REJECT；配置确认频率时只出 MM-T02 提示。"""
    v_frames = _frames()
    for n_idx in range(10, len(v_frames)):
        v_frames[n_idx]["timestamp"] += 1.0 / 30.0
    js_out = _run_v2(_converter_report(), v_frames,
                     js_parameters=_frozen_full_params())
    v_r15 = [js_issue for js_issue in js_out["issues"]
             if js_issue.get("rule") == "R15"]
    assert not v_r15
    v_t02 = [js_issue for js_issue in js_out["issues"]
             if js_issue.get("rule") == "MM-T02"]
    assert v_t02
    for js_issue in v_t02:
        assert _semantic_marks(js_issue) == {
            "category": "time", "hard_reject": False, "must_handle": False,
            "acceptable_limitation": True, "training_impact": "none"}
    assert js_out["decision"] == "REVIEW"


def test_run_episode_qc_v2_uses_mm_event_rule_not_legacy_rules():
    """旧 R 规则不进入 schema=2：未绑定标签改由 MM-E01 报语义覆盖不足。"""
    js_episode_input = _episode_input()
    js_episode_input["annotation"]["episode"]["instruction"] = {}
    js_episode_input["annotation"]["events"] = [
        {"event_id": "e1", "label_id": "unbound-label", "kind": "instant",
         "start_us": 1000, "end_us": 1000, "attrs": {}}]
    js_out = _run_v2(_converter_report(), _frames(), js_episode_input)
    v_rules = [js_issue["rule"] for js_issue in js_out["issues"]]
    assert "R14" not in v_rules and "R20" not in v_rules and "R23" not in v_rules
    v_semantics = [js_issue for js_issue in js_out["issues"]
                   if js_issue["rule"] == "MM-E01"
                   and js_issue.get("category") == "semantics"]
    assert v_semantics and v_semantics[0]["must_handle"] is True
    assert v_semantics[0].get("acceptable_limitation") is False
    assert js_out["decision"] == "REVIEW"


def test_v2_does_not_inherit_legacy_score_review(monkeypatch):
    """新模式不沿用旧事件分阈值：规则全部完成且无问题时 v2 判 PASS。"""
    from qc import pipeline as pipeline_mod

    def _clear(*_args, **_kwargs):
        return {"issues": [], "coverage": [], "candidates": [], "stats": {}}

    _clear_sections(monkeypatch)
    monkeypatch.setattr(
        pipeline_mod, "_build_v2_coverage",
        lambda *a, **k: ([
            {"stream": "time_axis", "rule": "MM-T01", "execution": "completed",
             "result": "clear", "sample_count": 2},
            {"stream": "time_axis", "rule": "MM-T02", "execution": "completed",
             "result": "clear", "sample_count": 2},
        ], [], {"issues": [], "hard_violation": False}),
        raising=True)

    js_rep = pipeline_mod.run_episode_qc_v2(
        {"episode_index": 0, "annotation_digest": "a" * 64},
        {}, {}, {}, {}, {}, _frames())
    assert js_rep["decision"] == "PASS"
    assert "核心事件最差分" not in " ".join(js_rep.get("decision_reasons") or [])


# ------------------------------------------- 配置契约 v1（冻结正文与事件语义）

def test_run_episode_qc_v2_config_labels_cover_event_semantics():
    """配置 labels 覆盖事件标签时，MM-E01 不再报未绑定。"""
    js_config = _v1_config([{"label_id": "lbl_grasp", "name": "grasp",
                             "event_kind": "interval"}])
    js_out = _run_v2(_converter_report(), _frames(), _episode_with_event(),
                     js_parameters=_frozen_params(js_config))

    assert _mm_e01_issues(js_out) == []
    assert js_out["configuration"]["config_contract_version"] == "1"
    v_codes = [js_item["code"] for js_item in js_out["limitations"]]
    assert "config_body_missing" not in v_codes


def test_run_episode_qc_v2_uncovered_label_still_reports_semantics():
    """未被配置 labels 覆盖的标签必须仍报语义不足，不能用旧默认规则兜底。"""
    js_config = _v1_config([{"label_id": "lbl_other", "name": "other",
                             "event_kind": "instant"}])
    js_out = _run_v2(_converter_report(), _frames(), _episode_with_event(),
                     js_parameters=_frozen_params(js_config))

    assert _mm_e01_issues(js_out), js_out["issues"]


def test_run_episode_qc_v2_legacy_config_marks_contract_zero():
    """没有冻结正文：报告按契约 0 执行，limitations 标明正文缺失。"""
    js_out = _run_v2(_converter_report(), _frames(),
                     js_parameters={"quality_mode": "annotated_multimodal_v1"})

    assert js_out["configuration"]["config_contract_version"] == "0"
    v_codes = [js_item["code"] for js_item in js_out["limitations"]]
    assert "config_body_missing" in v_codes


def test_run_episode_qc_v2_config_digest_mismatch_raises_qcerror():
    """冻结摘要不符：任务失败，不回退默认配置、不产出报告。"""
    js_config = _v1_config()
    js_params = {"quality_config": js_config,
                 "quality_config_digest": "f" * 64}
    with pytest.raises(QcError, match="quality_config 摘要不符"):
        _run_v2(_converter_report(), _frames(), js_parameters=js_params)


def test_run_episode_qc_v2_config_over_size_raises_qcerror():
    """正文超过 128 KiB：同样按摘要校验失败处理，任务失败。"""
    from qc import config_contract as cc

    js_base = {"config_contract_version": "1", "pad": ""}
    n_pad = cc.k_config_size_limit_bytes - cc.config_size_bytes(js_base) + 1
    js_config = {"config_contract_version": "1", "pad": "x" * n_pad}
    with pytest.raises(QcError, match="quality_config 摘要不符"):
        _run_v2(_converter_report(), _frames(),
                js_parameters=_frozen_params(js_config))


def test_v2_wires_rule_modules_into_report(monkeypatch):
    """相机/关节/夹爪规则的结果必须进入报告覆盖、问题与训练阻断。"""
    from qc import pipeline as pipeline_mod
    from qc.event_qc.issue import QcIssue

    def _fake_camera(*_args, **_kwargs):
        return {"issues": [QcIssue("MM-C01", "P1", "目标段无帧", category="camera",
                                   must_handle=True, acceptable_limitation=False)],
                "coverage": [{"stream": "cameras/head", "rule": "MM-C01",
                              "execution": "insufficient", "result": "unknown",
                              "sample_count": None, "reason": "video_plan_missing"}],
                "stats": {}}

    def _fake_joint(*_args, **_kwargs):
        return {"issues": [], "coverage": [
            {"stream": "arm/left", "rule": "MM-J02", "execution": "insufficient",
             "result": "unknown", "sample_count": 30, "reason": "limits_unconfirmed"}],
            "stats": {}}

    def _fake_gripper(*_args, **_kwargs):
        return {"issues": [], "coverage": [], "candidates": [], "stats": {}}

    monkeypatch.setattr(pipeline_mod.mm_camera, "check_cameras", _fake_camera)
    monkeypatch.setattr(pipeline_mod.mm_joint_rules, "check_joint_rules", _fake_joint)
    monkeypatch.setattr(pipeline_mod.mm_gripper_rules, "check_gripper_rules", _fake_gripper)
    js_out = _run_v2(_converter_report(), _frames())
    map_cov = _coverage_map(js_out)
    assert map_cov[("cameras/head", "MM-C01")]["execution"] == "insufficient"
    assert map_cov[("arm/left", "MM-J02")]["reason"] == "limits_unconfirmed"
    assert any(js["rule"] == "MM-C01" for js in js_out["issues"])
    assert "stream_insufficient:cameras/head" in js_out["training_blockers"]
    assert "stream_insufficient:arm/left" in js_out["training_blockers"]
    assert js_out["decision"] == "REVIEW"
