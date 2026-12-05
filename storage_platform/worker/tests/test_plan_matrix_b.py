"""实施文档 §11.1 行为矩阵中可由现有实现覆盖的回归（T01/T02/T08/T09/T11/T12/T13）。

覆盖范围只限已被实现的设计：
- T01 有事件无标签映射：基础检查完成、语义不足 REVIEW，不报默认六阶段缺失；
- T02 合法空事件集、瞬时事件、标签别名：不误判未提交/负时长；
- T08 时间倒退/重复/缺口：MM-T01/T02 给出问题与来源，不跨缺口插值；
- T09 夹爪持续张开：不产生抓取成功分；
- T11 右侧缺失/双臂异步：双侧分别呈现，不默认左侧、不平均；
- T12 事件外开合/多个候选/无结束证据：候选只在局部窗口保留，不变成事件真值；
- T13 多物体/重抓/交接/重叠：每个事件独立保留，不恢复固定阶段或排他冲突。

未实现项（相机画质、限位等）不在本文件伪造结论。
"""

import json

import numpy as np

from qc.io import schema
from qc.mm.time_axis import check_time_axis
from qc.pipeline import run_episode_qc_v2
from qc.profile.robot_profile import build_robot_profile


def _state16(left_gripper=1.0, right_gripper=1.0):
    v_state = [0.0] * 16
    v_state[7] = left_gripper
    v_state[15] = right_gripper
    return v_state


def _frames(n=30):
    return [{"index": i, "timestamp": i / 30.0,
             "observation.state": _state16(), "action": _state16()}
            for i in range(n)]


def _report():
    return {"converter": {"name": "hdf5_lerobot", "version": "t"},
            "provenance": {"fps": 30.0,
                           "camera_features": {},
                           "features": {}}}


def _episode(events):
    return {"episode_index": 0, "duration_us": 1_000_000,
            "annotation": {"episode": {"outcome": "success"}, "events": events},
            "annotation_digest": "a" * 64}


def _time_config(js_layout=None):
    """最小冻结配置：时间声明 + 可选布局。"""
    return {
        "config_contract_version": "1",
        "mode": "annotated_multimodal_v1",
        "time": {
            "streams": {"state": {"timestamp_column": "timestamp", "unit": "s",
                                  "clock_domain": "host_monotonic",
                                  "timestamp_kind": "recorded",
                                  "expected_rate_hz": 30.0}},
            "alignment": {"reference_stream": "state"},
        },
        "layout": js_layout or {},
    }


def _frozen_params(js_config):
    """带正确摘要的任务参数。"""
    from qc.config_contract import config_digest
    return {"quality_config": js_config,
            "quality_config_digest": config_digest(js_config)}


def _run(events, frames=None, bindings=None, js_parameters=None):
    js_report = _report()
    return run_episode_qc_v2(
        _episode(events), {}, schema.default_template(),
        build_robot_profile("recorder-v0-force", js_report),
        bindings or {}, js_report, frames if frames is not None else _frames(),
        js_parameters=js_parameters)


def _rules(js_out):
    return [js["rule"] for js in js_out["issues"]]


def test_t01_events_without_bindings_review_not_six_stage():
    events = [{"event_id": "e1", "label_id": "unknown", "kind": "interval",
               "start_us": 0, "end_us": 100000, "attrs": {}}]
    js_out = _run(events)
    assert "R14" not in _rules(js_out) and "R16" not in _rules(js_out)
    v_semantics = [js for js in js_out["issues"] if js.get("category") == "semantics"]
    assert v_semantics, js_out["issues"]
    assert js_out["decision"] == "REVIEW"


def test_t02_empty_and_instant_events_are_legal():
    instant = [{"event_id": "e1", "label_id": "L1", "kind": "instant",
                "start_us": 500000, "end_us": 500000, "attrs": {}}]
    js_instant = _run(instant, bindings={"L1": "GRASP"})
    assert not [r for r in _rules(js_instant) if r.startswith("MM-E")]
    js_empty = _run([], bindings={"L1": "GRASP"})
    assert not [r for r in _rules(js_empty) if r.startswith("MM-E")]


def test_t02_label_alias_maps_same_type():
    alias_map = {"label-a": "GRASP", "label-b": "GRASP"}
    events = [{"event_id": "e1", "label_id": "label-a", "kind": "instant",
               "start_us": 0, "end_us": 0, "attrs": {}},
              {"event_id": "e2", "label_id": "label-b", "kind": "instant",
               "start_us": 1000, "end_us": 1000, "attrs": {}}]
    js_out = _run(events, bindings=alias_map)
    assert not [r for r in _rules(js_out) if r.startswith("MM-E")]


def test_t08_time_defects_are_specific_and_no_interpolation():
    v_frames = _frames(10)
    v_frames[5]["timestamp"] = v_frames[4]["timestamp"]  # 重复
    v_frames[6]["timestamp"] = v_frames[4]["timestamp"]  # 倒退
    arr = np.asarray([int(round(js["timestamp"] * 1e6)) for js in v_frames],
                     dtype=np.int64)
    out = check_time_axis(arr, opt_expected_interval_us=33333)
    v_rules = [js.rule for js in out["issues"]]
    assert "MM-T01" in v_rules
    assert out["hard_violation"] is True
    # 硬损坏时 MM-T02 不跨坏点算缺口。
    assert out["coverage"][1]["execution"] == "insufficient"


def test_t08_gap_uses_measured_window_not_fps_rebuild():
    arr = np.asarray([0, 33333, 66666, 400000], dtype=np.int64)
    out = check_time_axis(arr, opt_expected_interval_us=33333)
    v_t02 = [js for js in out["issues"] if js.rule == "MM-T02"]
    assert v_t02 and v_t02[0].window_us == [66666, 400000]
    assert out["coverage"][1]["gaps_us"] == [[66666, 400000]]


def test_t09_gripper_always_open_has_no_success_score():
    v_frames = _frames()  # 两侧夹爪恒为 1.0（张开）
    js_out = _run([], v_frames)
    js_text = str(js_out)
    assert "grab_success" not in js_text and "抓取成功分" not in js_text
    v_gripper = [js for js in js_out["issues"] if js.rule == "MM-G01"]
    assert not v_gripper


def test_t11_missing_right_arm_is_insufficient_not_left_default():
    """配置只声明左侧：右侧记未配置（不适用），不把左臂数据当右臂。"""
    v_frames = []
    for n_idx in range(10):
        js_row = {"index": n_idx, "timestamp": n_idx / 30.0,
                  "observation.state": [0.0] * 8}  # 只有左臂 7 维 + 左夹爪
        v_frames.append(js_row)
    js_config = _time_config({
        "arms": {"left": {"recorded": {
            "column": "observation.state",
            "indices": [0, 1, 2, 3, 4, 5, 6],
            "joint_names": [f"l{i}" for i in range(7)]}}},
        "grippers": {"left": {"recorded": {
            "column": "observation.state", "indices": [7],
            "joint_names": ["left_gripper"]},
            "command": {"column": "observation.state", "indices": [7],
                        "joint_names": ["left_gripper"]},
            "normalization": {"closed_value": 0.0, "open_value": 1.0}}},
    })
    js_out = _run([], v_frames, js_parameters=_frozen_params(js_config))
    cov = {(js["stream"], js["rule"]): js for js in js_out["coverage"]}
    assert cov[("arm/right", "MM-J01")]["execution"] == "not_applicable"
    assert cov[("arm/right", "MM-J01")]["reason"] == "arm_not_configured"
    assert cov[("gripper/right", "MM-G01")]["execution"] == "not_applicable"
    assert cov[("arm/left", "MM-J01")]["execution"] == "completed"
    assert cov[("gripper/left", "MM-G01")]["execution"] == "completed"
    # 未声明的侧是“不适用”：单臂机型不能被判成双侧不完整，也不产生训练阻断。
    assert not any(b.startswith("stream_insufficient:arm/right")
                   for b in js_out["training_blockers"])


def _gripper_pipeline_config() -> dict:
    """证据附件夹具的完整配置 + 已确认夹爪阈值。"""
    import test_evidence_attachments as att
    from qc.config_contract import config_digest

    js_config = att._config()
    for str_side in ("left", "right"):
        js_config["thresholds"]["grippers"][str_side] = {
            "confirmed": True, "hysteresis": 0.2, "change_delta": 0.05,
            "min_hold_ms": 20, "oscillation_count": 4,
            "follow_error": 0.1, "source_ref": "t12-fixture",
        }
    return js_config


def _pipeline_report(js_config: dict, events: list, v_frames: list) -> dict:
    import test_evidence_attachments as att
    from qc.config_contract import config_digest

    js_episode = att._episode(events, n_duration_us=1_200_000)
    js_episode["config_digest"] = config_digest(js_config)
    return att._run_v2_with_events(js_config, js_episode, v_frames), js_episode


def _candidate_rows(js_rep: dict) -> list:
    import test_evidence_attachments as att

    map_attachments = {js_item["path"]: js_item
                       for js_item in js_rep["_attachments"]}
    js_index = att._parse(map_attachments[js_rep["candidates_ref"]["path"]])
    v_out = []
    for js_part in js_index["parts"]:
        v_out.extend(att._parse(map_attachments[js_part["path"]])["candidates"])
    return v_out


def test_t12_event_external_candidates_stay_local_not_event_truth():
    """无事件真值时，开合候选只留在局部候选附件，不生成事件/结局。"""
    import test_evidence_attachments as att

    js_config = _gripper_pipeline_config()
    # 夹爪在事件外反复开合；每帧 100ms，末尾不是集时长。
    v_flags = [1.0, 1.0, 0.0, 0.0, 1.0, 1.0, 0.0, 0.0, 1.0, 1.0, 0.0, 0.0]
    v_frames = att._frames([
        att._state16(f_left=f_flag, f_right=0.0, f_base=n_index * 0.01)
        for n_index, f_flag in enumerate(v_flags)])
    js_rep, js_episode = _pipeline_report(js_config, [], v_frames)

    assert js_episode["annotation"]["events"] == []
    assert "events" not in js_rep
    assert not [js_issue for js_issue in js_rep["issues"]
                if js_issue.get("rule", "").startswith("MM-E")]
    js_ref = js_rep["candidates_ref"]
    v_candidates = _candidate_rows(js_rep)
    assert js_ref["count"] == len(v_candidates) >= 4
    assert {"open", "close"} <= {js_item["kind"] for js_item in v_candidates}
    n_last_frame_us = int(round(v_frames[-1]["timestamp"] * 1_000_000))
    for js_item in v_candidates:
        n_start, n_end = js_item["range_us"]
        assert 0 <= n_start < n_end <= n_last_frame_us
        assert n_end < 1_200_000  # 没有把候选终点补到 episode 末尾
    # 候选附件与报告引用摘要一致；候选不是报告 issues。
    map_attachments = {js_item["path"]: js_item
                       for js_item in js_rep["_attachments"]}
    js_index_attachment = map_attachments[js_ref["path"]]
    assert js_ref["sha256"] == js_index_attachment["sha256"]
    assert js_ref["size"] == js_index_attachment["size"]


def test_t13_overlapping_multi_object_events_are_not_exclusive_or_six_phase():
    """多物体/重抓/交接/重叠事件各自保留，不产生排他冲突或固定阶段要求。"""
    import test_evidence_attachments as att
    from qc.config_contract import config_digest

    js_config = _gripper_pipeline_config()
    str_label = att.k_event_label
    js_config["labels"] = [{
        "label_id": str_label, "name": "抓取",
        "event_kind": "interval", "start_definition": "开始",
        "end_definition": "结束", "arm_requirement": "optional"}]
    events = [
        {"event_id": "cup-grasp-1", "label_id": str_label, "kind": "interval",
         "start_us": 0, "end_us": 200_000,
         "attrs": {"arm": "left", "object_id": "cup"}},
        {"event_id": "cup-grasp-1-repeat", "label_id": str_label,
         "kind": "interval", "start_us": 100_000, "end_us": 300_000,
         "attrs": {"arm": "left", "object_id": "cup"}},
        {"event_id": "box-grasp-overlap", "label_id": str_label,
         "kind": "interval", "start_us": 150_000, "end_us": 350_000,
         "attrs": {"arm": "right", "object_id": "box"}},
        {"event_id": "handoff", "label_id": str_label, "kind": "interval",
         "start_us": 300_000, "end_us": 450_000,
         "attrs": {"arm": "both", "object_id": "box"}},
    ]
    js_episode = att._episode(events, n_duration_us=1_200_000)
    js_episode["config_digest"] = config_digest(js_config)
    js_rep = att._run_v2_with_events(
        js_config, js_episode, att._frames(n_count=12))

    assert js_episode["annotation"]["events"] == events
    assert js_rep["issues"] == []
    v_evidence = js_rep["evidence_index"]
    assert {js_item["event_id"] for js_item in v_evidence} == {
        js_event["event_id"] for js_event in events}
    assert len(v_evidence) == len(events)
    # 相邻/重叠事件各有独立证据窗口，不合并、不补固定阶段。
    map_evidence = {js_item["event_id"]: js_item for js_item in v_evidence}
    assert map_evidence["cup-grasp-1"]["range_us"] == [0, 700_000]
    assert map_evidence["handoff"]["range_us"] == [0, 950_000]
    str_dump = json.dumps(js_rep, ensure_ascii=False)
    for str_forbidden in ("六阶段", "排他", "exclusive_conflict", "R14", "R19"):
        assert str_forbidden not in str_dump
