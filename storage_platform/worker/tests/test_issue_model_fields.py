"""问题结构化字段（评审 P2.7）与各规则填充的单元测试。

覆盖：
- `QcIssue` 新增 stream/camera/measure/threshold/evidence_ids/attribution 的输出与缺省；
  measure/threshold 的 `{value, unit}` 形态与取值校验；attribution 枚举。
- `apply_rule_semantics` 不覆盖产生方显式写入的字段。
- 时间轴、相机、关节、夹爪、事件与基础检查的典型问题都带定位/测量/阈值/归因。
- schema=1 报告的 issues 字段集合不变（不出现新键）。
"""

from __future__ import annotations

import json
from pathlib import Path

import numpy as np
import pytest

from qc.event_qc.issue import (QcIssue, apply_rule_semantics, k_attribution_derived,
                               k_attribution_raw)
from qc.mm import camera, event, gripper_rules, joint_gripper, joint_rules, time_axis
from qc.report import mm_report

k_legacy_issue_keys = {
    "rule", "severity", "reason", "event_id", "event_type", "s_event",
    "jump_to_us", "window_us", "arm",
}


def _semantic_keys(js_issue):
    """取结构化字段（缺失为 None）。"""
    return {str_key: js_issue.get(str_key) for str_key in
            ("stream", "camera", "measure", "threshold", "evidence_ids",
             "attribution")}


# ------------------------------------------------------------- 字段模型

def test_structured_fields_are_omitted_when_unset():
    """未设置时不写新键：旧 schema=1 问题字段集合不变。"""
    js_json = QcIssue("R14", "P2", "缺失必需事件").to_json()
    assert js_json == {"rule": "R14", "severity": "P2", "reason": "缺失必需事件"}


def test_structured_fields_emit_when_set():
    """显式设置的定位/测量/证据/归因字段原样写出。"""
    js_issue = QcIssue(
        "MM-T02", "P2", "缺口", stream="time_axis", camera=None,
        measure={"value": 1000, "unit": "us"},
        threshold={"value": 100000, "unit": "us"},
        evidence_ids=["ev-1"], attribution=k_attribution_raw)
    js_json = js_issue.to_json()
    assert js_json["stream"] == "time_axis"
    assert js_json["measure"] == {"value": 1000, "unit": "us"}
    assert js_json["threshold"] == {"value": 100000, "unit": "us"}
    assert js_json["evidence_ids"] == ["ev-1"]
    assert js_json["attribution"] == "raw"
    assert "camera" not in js_json


def test_measure_threshold_normalize_and_copy():
    """measure 缺 value 补 None，unit 必填；对象副本与入参互不影响。"""
    js_measure = {"unit": "us"}
    js_issue = QcIssue("R14", "P2", "x", measure=js_measure,
                       threshold={"value": "0..1", "unit": "1"})
    js_json = js_issue.to_json()
    assert js_json["measure"] == {"value": None, "unit": "us"}
    assert js_json["threshold"] == {"value": "0..1", "unit": "1"}
    js_measure["unit"] = "ms"
    assert js_issue.measure == {"value": None, "unit": "us"}


@pytest.mark.parametrize("js_kwargs", [
    {"measure": [1]},
    {"measure": {"value": 1}},
    {"measure": {"value": 1, "unit": ""}},
    {"measure": {"value": 1, "unit": 3}},
    {"measure": {"value": 1, "unit": "us", "extra": 1}},
    {"measure": {"value": float("nan"), "unit": "us"}},
    {"measure": {"value": float("inf"), "unit": "us"}},
    {"measure": {"value": True, "unit": "count"}},
    {"measure": {"value": [1], "unit": "count"}},
    {"threshold": {"value": 1, "unit": 3}},
    {"stream": ""},
    {"stream": 3},
    {"camera": 5},
    {"attribution": "maybe"},
    {"evidence_ids": "e1"},
    {"evidence_ids": [1]},
])
def test_structured_field_validation(js_kwargs):
    """类型/枚举/单位非法立即 ValueError，不把脏字段写进报告。"""
    with pytest.raises(ValueError):
        QcIssue("R14", "P2", "x", **js_kwargs)


def test_apply_rule_semantics_keeps_explicit_structured_fields():
    """合并规则语义只补缺失的 category/must_handle，不覆盖显式字段。"""
    js_issue = {"rule": "MM-T02", "severity": "P2", "reason": "缺口",
                "stream": "time_axis",
                "measure": {"value": 1000, "unit": "us"},
                "threshold": {"value": 100000, "unit": "us"},
                "attribution": "raw", "category": "time"}
    js_out = apply_rule_semantics(js_issue)
    assert js_out["stream"] == "time_axis"
    assert js_out["measure"] == {"value": 1000, "unit": "us"}
    assert js_out["threshold"] == {"value": 100000, "unit": "us"}
    assert js_out["attribution"] == "raw"
    assert js_out["category"] == "time"
    assert js_out["must_handle"] is True
    assert "hard_reject" not in js_out


# --------------------------------------------------------------- 时间轴

def test_time_axis_issues_have_location_and_units():
    """MM-T02 缺口带间隔/阈值（us）；MM-T01 硬损坏带原始值（us）。"""
    js_result = time_axis.check_time_axis(
        np.asarray([0, 20_000, 1_020_000], dtype=np.int64), 20_000)
    js_gap = [js for js in js_result["issues"] if js.rule == "MM-T02"][0].to_json()
    assert js_gap["stream"] == "time_axis"
    assert js_gap["attribution"] == k_attribution_raw
    assert js_gap["measure"]["unit"] == "us"
    assert js_gap["threshold"]["unit"] == "us"

    js_hard = time_axis.check_time_axis(
        np.asarray([0, 0, 20_000], dtype=np.int64), 20_000)
    js_dup = [js for js in js_hard["issues"] if js.rule == "MM-T01"][0].to_json()
    assert js_dup["stream"] == "time_axis"
    assert js_dup["attribution"] == k_attribution_raw
    assert js_dup["measure"] == {"value": 0, "unit": "us"}
    assert js_dup["threshold"] == {"value": 0, "unit": "us"}


# ---------------------------------------------------------------- 相机

def _camera_state(n_frames=16, n_interval_us=33_300):
    """构造重复画面的相机状态（不解码视频）。"""
    js_state = camera._CameraState({"role": "head", "feature": "f"},
                                   0, n_interval_us * n_frames,
                                   Path("x.mp4"), "x.mp4")
    js_state.v_pts = [n_index * n_interval_us for n_index in range(n_frames)]
    js_state.v_duplicate = [False] + [True] * (n_frames - 1)
    js_state.v_dark_ratio = [0.0] * n_frames
    js_state.v_bright_ratio = [0.0] * n_frames
    js_state.n_retained_frames = n_frames
    js_state.n_last_pts = js_state.v_pts[-1]
    camera._analyze_state(js_state)
    return js_state


def test_camera_issue_has_stream_camera_and_derived_attribution():
    """相机问题定位到 cameras/<role>，派生产物归因，测量/阈值带单位。"""
    js_issue = [js for js in _camera_state().v_issues
                if js.rule == "MM-C02"][0].to_json()
    assert js_issue["stream"] == "cameras/head"
    assert js_issue["camera"] == "head"
    assert js_issue["attribution"] == k_attribution_derived
    assert js_issue["measure"]["unit"] == "us"
    assert js_issue["threshold"] == {"value": 500_000, "unit": "us"}


# ------------------------------------------------------------ 关节规则

def _joint_config():
    """左右各两关节的最小冻结配置（限位与阈值均已确认）。"""
    v_indices, v_names = [0, 1], ["j1", "j2"]
    js_side_thr = {"confirmed": True, "velocity_max": 10.0,
                   "acceleration_max": 100.0, "follow_error_max": 0.05}
    return {
        "layout": {"arms": {"left": {
            "recorded": {"column": "observation.state",
                         "indices": v_indices, "joint_names": v_names},
            "command": {"column": "action",
                        "indices": v_indices, "joint_names": v_names}}}},
        "robot": {"arms": {"left": {"joints": [
            {"name": str_name, "type": "revolute", "input_unit": "rad",
             "limits": {"min": -3.0, "max": 3.0, "confirmed": True}}
            for str_name in v_names]}}},
        "thresholds": {"arms": {"left": {"joints": {
            str_name: dict(js_side_thr) for str_name in v_names}}}},
    }


def _joint_frames(v_left):
    """构造逐帧 state/action（左臂前两关节）。"""
    v_out = []
    for n_index, v_pair in enumerate(v_left):
        v_state = [0.0] * 16
        v_state[0], v_state[1] = v_pair
        v_out.append({"timestamp": n_index * 0.01,
                      "observation.state": v_state,
                      "action": list(v_state)})
    return v_out


def _joint_times(n_frames):
    return [n_index * 10_000 for n_index in range(n_frames)]


def test_joint_issues_have_stream_measure_and_threshold():
    """越限与跳变分别带 arm/<side>、实测值与同单位阈值。"""
    v_frames = _joint_frames([(0.0, 0.0), (3.5, 0.0)])
    js_out = joint_rules.check_joint_rules(
        v_frames, _joint_times(2), _joint_config())
    js_limit = [js for js in js_out["issues"] if js.rule == "MM-J02"][0].to_json()
    assert js_limit["stream"] == "arm/left"
    assert js_limit["attribution"] == k_attribution_raw
    assert js_limit["measure"] == {"value": 3.5, "unit": "rad"}
    assert js_limit["threshold"] == {"value": "-3..3", "unit": "rad"}

    v_frames = _joint_frames([(0.0, 0.0), (0.5, 0.0)])
    js_out = joint_rules.check_joint_rules(
        v_frames, _joint_times(2), _joint_config())
    js_jump = [js for js in js_out["issues"] if js.rule == "MM-J03"][0].to_json()
    assert js_jump["stream"] == "arm/left"
    assert js_jump["measure"]["unit"] == "rad/s"
    assert js_jump["threshold"]["unit"] == "rad/s"


# ------------------------------------------------------------ 夹爪规则

def _gripper_config():
    """左侧夹爪：0 闭合 1 张开，跟随阈值已确认。"""
    return {
        "layout": {"grippers": {"left": {
            "recorded": {"column": "observation.state", "indices": [7],
                         "joint_names": ["gripper"]},
            "command": {"column": "action", "indices": [7],
                        "joint_names": ["gripper"]},
            "normalization": {"closed_value": 0.0, "open_value": 1000.0}}}},
        "thresholds": {"grippers": {"left": {
            "confirmed": True, "follow_error": 0.1}}},
    }


def test_gripper_follow_issue_has_normalized_units():
    """夹爪跟随差用内部归一化单位 1，阈值同单位。"""
    v_frames = [{"timestamp": 0.0, "observation.state": [0.0] * 8 + [0.0] * 8,
                 "action": [0.0] * 7 + [1000.0] + [0.0] * 8}]
    js_out = gripper_rules.check_gripper_rules(
        v_frames, [0], _gripper_config(), {"gripper_feedback_source": "feedback"})
    assert len(js_out["issues"]) == 1
    js_issue = js_out["issues"][0].to_json()
    assert js_issue["stream"] == "gripper/left"
    assert js_issue["attribution"] == k_attribution_raw
    assert js_issue["measure"] == {"value": 1.0, "unit": "1"}
    assert js_issue["threshold"] == {"value": 0.1, "unit": "1"}


# ------------------------------------------------------------ 事件规则

def test_event_issue_has_stream_and_raw_attribution():
    """事件问题定位到 event，归因 raw；无测量时不写 measure/threshold。"""
    js_labels = [{"label_id": "L1", "name": "L1", "event_kind": "interval",
                  "start_definition": "", "end_definition": "",
                  "arm_requirement": "required"}]
    js_out = event.check_event_basics(
        {"events": [{"event_id": "e1", "label_id": "L1", "kind": "interval",
                     "start_us": 0, "end_us": 1000, "attrs": {}}]},
        [], 1_000_000, {"L1": "GRASP"}, js_labels)
    js_issue = [js for js in js_out["issues"]
                if "需要手臂信息" in js.reason][0].to_json()
    assert js_issue["stream"] == "event"
    assert js_issue["attribution"] == k_attribution_raw
    assert "measure" not in js_issue
    assert "threshold" not in js_issue


# ------------------------------------------- 基础检查 J01/G01 与 schema=1

def test_joint_gripper_issues_have_stream_and_counts():
    """J01/G01 问题带流定位与计数单位；越界另有 [0,1] 阈值。"""
    v_frames = []
    for n_index in range(3):
        v_state = [0.0] * 16
        v_state[7] = 1.5 if n_index == 1 else 1.0
        if n_index == 2:
            v_state[0] = float("nan")
        v_frames.append({"index": n_index, "timestamp": n_index / 30.0,
                         "observation.state": v_state,
                         "action": list(v_state)})
    js_out = joint_gripper.check_joint_gripper(v_frames, None)
    js_j01 = [js for js in js_out["issues"] if js.rule == "MM-J01"][0].to_json()
    assert js_j01["stream"] == "arm/left"
    assert js_j01["attribution"] == k_attribution_raw
    assert js_j01["measure"] == {"value": 1, "unit": "count"}
    js_g01 = [js for js in js_out["issues"]
              if js.rule == "MM-G01" and "超出" in js.reason][0].to_json()
    assert js_g01["stream"] == "gripper/left"
    assert js_g01["measure"] == {"value": 1, "unit": "count"}
    assert js_g01["threshold"] == {"value": "[0,1]", "unit": "1"}


def test_schema1_issue_keys_unchanged():
    """schema=1 报告 issues 不出现结构化字段（旧字段集合逐键不变）。"""
    from qc.io import schema
    from qc.pipeline import run_episode_qc
    from qc.profile.robot_profile import build_robot_profile

    v_frames = []
    for n_index in range(10):
        v_state = [0.0] * 16
        v_frames.append({"index": n_index, "frame_index": n_index,
                         "timestamp": n_index / 30.0,
                         "observation.state": v_state,
                         "action": list(v_state)})
    v_frames[5]["timestamp"] = v_frames[4]["timestamp"]  # 触发 R15/REJECT
    js_out = run_episode_qc(
        {"episode_index": 0, "duration_us": 1_000_000,
         "annotation": {"episode": {"outcome": "success",
                                    "instruction": {"text": "plug"}},
                        "events": []},
         "annotation_digest": "a" * 64},
        {}, schema.default_template(), build_robot_profile("recorder-v0-force"),
        {}, {"provenance": {"recorder_profile": "recorder-v0-force"}}, v_frames)
    assert js_out["schema_version"] == 1
    assert js_out["issues"]
    for js_issue in js_out["issues"]:
        assert set(js_issue) <= k_legacy_issue_keys, js_issue
        for str_key in ("stream", "camera", "measure", "threshold",
                        "evidence_ids", "attribution"):
            assert str_key not in js_issue, (str_key, js_issue)


def test_v2_report_keeps_structured_issue_fields():
    """v2 报告构建与规则语义合并后，结构化字段仍完整保留。"""
    import test_mm_report as mm_helpers

    from qc.config_contract import config_digest
    from qc.io import schema
    from qc.pipeline import run_episode_qc_v2

    js_config = {"config_contract_version": "1",
                 "time": {"streams": {"state": {"expected_rate_hz": 30.0}},
                          "alignment": {"reference_stream": "state"}}}
    js_episode = mm_helpers._episode_input()
    js_episode["config_digest"] = config_digest(js_config)
    js_report = mm_helpers._converter_report()
    js_profile = mm_helpers.build_robot_profile("recorder-v0-force", js_report)
    js_out = run_episode_qc_v2(
        js_episode, {}, schema.default_template(), js_profile, {}, js_report,
        mm_helpers._frames(n_gap_at=15),
        js_parameters={"quality_config": js_config,
                       "quality_config_digest": config_digest(js_config)})
    # 区间合并把“缺口 + 掉帧”合成一条 MM-T02：内联保留首条（按窗口起点）字段。
    assert js_out["issues_merged"] is True
    js_gap = next(js for js in js_out["issues"] if js["rule"] == "MM-T02")
    assert js_gap["stream"] == "time_axis"
    assert js_gap["attribution"] == k_attribution_raw
    assert js_gap["merged_count"] >= 2
    assert js_gap["threshold"]["unit"] in ("us", "%")
    # 报告构建不改变字段形状；原始明细（缺口，measure.unit=us）保留在分块附件。
    map_att = {js_attachment["path"]: js_attachment
               for js_attachment in js_out["_attachments"]}
    v_details = []
    for js_part in js_out["issues_ref"]["parts"]:
        v_details.extend(json.loads(map_att[js_part["path"]]["text"])["issues"])
    js_gap_detail = next(js for js in v_details
                         if js["rule"] == "MM-T02"
                         and js.get("measure", {}).get("unit") == "us")
    assert js_gap_detail["window_us"] == [466667, 1500000]
    js_cov = [js for js in js_out["coverage"]
              if js["stream"] == "time_axis" and js["rule"] == "MM-T02"]
    assert js_cov
    assert mm_report.k_schema_version == js_out["schema_version"]
