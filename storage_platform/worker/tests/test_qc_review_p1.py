"""R1 评审 P1-1/P1-2/P1-3 的 Worker 回归测试。

- P1-1：v2 硬拒绝只来自 MM-T01；旧同步层的偏移/掉帧/周期问题只在配置给出已确认
  频率或容差时作为 MM-T02 提示，未确认时记 unknown/limitation。
- P1-2：覆盖、相机、列映射、预期频率全部来自冻结配置；不再依赖旧 profile/模板/
  全局配置，索引展示字段仍产出。
- P1-3：解码器缺失、文件缺失、打不开统一转 QcError（任务失败）；能打开但提前结束
  记派生产物问题（REVIEW，reason 含 derived_artifact）。
"""

from __future__ import annotations

import sys
from pathlib import Path

import pytest

k_repo_root = Path(__file__).resolve().parents[2]
for str_path in (str(k_repo_root / "python"), str(k_repo_root / "worker"),
                 str(k_repo_root / "worker" / "tests")):
    if str_path not in sys.path:
        sys.path.insert(0, str_path)

import test_mm_report as mmh
from qc.config_contract import config_digest
from qc.pipeline import QcError, run_episode_qc_v2_with_meta, run_qc_package


def _rate_config(f_rate_hz=30.0, opt_max_error_us=20_000, b_confirmed=True):
    """完整冻结配置；按需调整预期频率与对齐容差。"""
    js_config = mmh._full_v1_config(f_rate_hz=f_rate_hz)
    js_alignment = js_config["time"]["alignment"]
    js_alignment["confirmed"] = b_confirmed
    if opt_max_error_us is None:
        js_alignment.pop("max_error_us", None)
    else:
        js_alignment["max_error_us"] = opt_max_error_us
    return js_config


def _run_v2(v_frames=None, js_config=None, js_report=None,
            js_episode=None, js_params_extra=None, b_frozen=True):
    """跑单集 v2 入口，返回报告；b_frozen=False 时模拟旧任务（无配置正文）。"""
    js_frames = v_frames if v_frames is not None else mmh._frames()
    js_report = js_report if js_report is not None else mmh._converter_report()
    js_episode = js_episode if js_episode is not None else mmh._episode_input()
    js_params = None
    if b_frozen:
        js_config = js_config if js_config is not None else _rate_config()
        js_params = {"quality_mode": "annotated_multimodal_v1",
                     "quality_config": js_config,
                     "quality_config_digest": config_digest(js_config)}
        if js_params_extra:
            js_params.update(js_params_extra)
    return run_episode_qc_v2_with_meta(
        js_episode, {}, mmh.schema.default_template(),
        mmh.build_robot_profile("recorder-v0-force", js_report),
        {}, js_report, js_frames, js_parameters=js_params)[0]


def _coverage(js_report, str_stream, str_rule):
    """取指定流/规则的覆盖项。"""
    for js_item in js_report["coverage"]:
        if js_item["stream"] == str_stream and js_item["rule"] == str_rule:
            return js_item
    raise AssertionError(f"缺少覆盖项 {str_stream}/{str_rule}")


def _rules(js_report):
    """取报告里的规则码列表。"""
    return [js_issue.get("rule") for js_issue in js_report["issues"]]


def _dropout_frames(n_missing: int, n_total: int = 40,
                    f_fps: float = 30.0):
    """构造按真实时间戳“掉帧”的帧：在中间跳过 n_missing 个时间槽。"""
    v_frames = []
    n_slot = 0
    n_gap_done = 0
    for n_index in range(n_total):
        if n_index >= 20 and n_gap_done < n_missing:
            n_slot += 1
            n_gap_done += 1
        f_ts = n_slot / f_fps
        js_state = mmh._state16()
        v_frames.append({"index": n_index, "frame_index": n_index,
                         "timestamp": f_ts,
                         "observation.state": js_state, "action": js_state})
        n_slot += 1
    return v_frames


# ------------------------------------------------- P1-1：同步问题只作提示

def test_sync_offset_25ms_is_hint_not_reject():
    """25ms 同步偏移：超过已确认容差 → MM-T02 提示 + REVIEW，不 REJECT。"""
    js_report = mmh._converter_report()
    js_report["provenance"]["time_axis"] = {
        "state_time_offset_ms": {"max_abs": 25.0}}
    js_out = _run_v2(js_report=js_report,
                     js_config=_rate_config(opt_max_error_us=20_000))
    assert js_out["decision"] == "REVIEW"
    v_t02 = [js_issue for js_issue in js_out["issues"]
             if js_issue["rule"] == "MM-T02"
             and "同步偏移" in js_issue["reason"]]
    assert v_t02, js_out["issues"]
    assert _coverage(js_out, "time_axis", "MM-T02")["result"] == "finding"


def test_sync_offset_without_confirmed_alignment_is_unknown():
    """对齐容差未确认：偏移不评估，写 limitation，不产生问题。"""
    js_report = mmh._converter_report()
    js_report["provenance"]["time_axis"] = {
        "state_time_offset_ms": {"max_abs": 25.0}}
    js_out = _run_v2(js_report=js_report,
                     js_config=_rate_config(b_confirmed=False))
    assert not any("同步偏移" in js_issue["reason"]
                   for js_issue in js_out["issues"])
    assert "sync_offset_unconfirmed" in \
        [js_item["code"] for js_item in js_out["limitations"]]


def test_dropout_5pct_with_confirmed_rate_is_review_not_reject():
    """5% 掉帧（配置确认频率）：MM-T02 提示 + REVIEW，不再 REJECT。"""
    v_frames = _dropout_frames(2)
    js_out = _run_v2(v_frames=v_frames, js_config=_rate_config(30.0))
    assert js_out["decision"] == "REVIEW"
    assert "R15" not in _rules(js_out)
    v_t02 = [js_issue for js_issue in js_out["issues"]
             if js_issue["rule"] == "MM-T02"]
    assert any("掉帧率" in js_issue["reason"] for js_issue in v_t02), v_t02
    assert _coverage(js_out, "time_axis", "MM-T02")["result"] == "finding"


def test_period_deviation_with_confirmed_rate_is_hint():
    """实际 60fps、配置声明 30Hz：周期偏差提示 + REVIEW，不 REJECT。"""
    v_frames = []
    for n_index in range(60):
        js_state = mmh._state16()
        v_frames.append({"index": n_index, "frame_index": n_index,
                         "timestamp": n_index / 60.0,
                         "observation.state": js_state, "action": js_state})
    js_out = _run_v2(v_frames=v_frames, js_config=_rate_config(30.0))
    assert js_out["decision"] == "REVIEW"
    v_t02 = [js_issue for js_issue in js_out["issues"]
             if js_issue["rule"] == "MM-T02"]
    assert any("偏差" in js_issue["reason"] for js_issue in v_t02), v_t02
    js_issue = next(js_issue for js_issue in v_t02 if "偏差" in js_issue["reason"])
    assert js_issue.get("acceptable_limitation") is True
    assert js_issue.get("training_impact") == "none"
    assert js_issue.get("hard_reject") is False


def test_dropout_without_confirmed_rate_stays_unknown():
    """配置没有预期频率：掉帧不评估，T02 unknown + limitation，不误报。"""
    js_config = _rate_config(30.0)
    del js_config["time"]["streams"]["state"]["expected_rate_hz"]
    js_out = _run_v2(v_frames=_dropout_frames(2), js_config=js_config)
    js_t02 = _coverage(js_out, "time_axis", "MM-T02")
    assert (js_t02["execution"], js_t02["result"]) == ("insufficient", "unknown")
    assert "expected_rate_not_configured" in \
        [js_item["code"] for js_item in js_out["limitations"]]
    assert not any(js_issue["rule"] == "MM-T02" for js_issue in js_out["issues"])
    assert js_out["decision"] == "REVIEW"


def test_old_sync_severe_dropout_no_longer_rejects():
    """旧同步层会判 REJECT 的严重掉帧：v2 只给 MM-T02 提示，不 REJECT。"""
    js_out = _run_v2(v_frames=_dropout_frames(5), js_config=_rate_config(30.0))
    assert "R15" not in _rules(js_out)
    assert js_out["decision"] == "REVIEW"
    assert any(js_issue["rule"] == "MM-T02" for js_issue in js_out["issues"])


# ------------------------------------------------- P1-2：只依赖冻结配置

def test_missing_config_marks_streams_insufficient_without_profile_fallback():
    """没有冻结配置：即便帧列齐全也不用旧 profile，J01/G01/相机全部 insufficient。"""
    js_out = _run_v2(b_frozen=False)
    assert _coverage(js_out, "arm/left", "MM-J01")["reason"] == "config_body_missing"
    assert _coverage(js_out, "gripper/right", "MM-G01")["reason"] == \
        "config_body_missing"
    assert _coverage(js_out, "cameras", "MM-C01")["reason"] == "config_body_missing"
    assert js_out["decision"] == "REVIEW"
    assert not any(js_issue["rule"] == "MM-I02" for js_issue in js_out["issues"])
    # 覆盖里不能出现旧 profile 生成的 MM-I02 声明项。
    assert not any(js_item["rule"] == "MM-I02" for js_item in js_out["coverage"])


def test_config_without_layout_sections_marks_insufficient():
    """配置存在但缺 cameras/arms/grippers：对应流记 config_body_missing。"""
    js_config = _rate_config()
    js_config["layout"].pop("cameras")
    js_config["layout"].pop("arms")
    js_config["layout"].pop("grippers")
    js_out = _run_v2(js_config=js_config)
    assert _coverage(js_out, "cameras", "MM-C01")["reason"] == "config_body_missing"
    assert _coverage(js_out, "arm/left", "MM-J01")["reason"] == "config_body_missing"
    assert _coverage(js_out, "gripper/right", "MM-G01")["reason"] == \
        "config_body_missing"
    assert not any(js_item["rule"] == "MM-I02" for js_item in js_out["coverage"])
    assert js_out["decision"] == "REVIEW"


def test_config_declares_left_only_right_side_is_not_configured():
    """配置只声明左侧：右侧 J01/G01 记未配置，不用左侧数据顶替。"""
    js_config = _rate_config()
    js_config["layout"]["arms"].pop("right")
    js_config["layout"]["grippers"].pop("right")
    js_out = _run_v2(js_config=js_config)
    assert _coverage(js_out, "arm/left", "MM-J01")["execution"] == "completed"
    assert _coverage(js_out, "arm/right", "MM-J01")["reason"] == "arm_not_configured"
    assert _coverage(js_out, "arm/right", "MM-J01")["execution"] == "not_applicable"
    assert _coverage(js_out, "gripper/right", "MM-G01")["execution"] == "not_applicable"


def test_expected_interval_comes_from_config_not_profile():
    """转换报告声明 30fps，但配置声明 60Hz：按配置判断，不产生周期偏差问题。"""
    v_frames = []
    for n_index in range(60):
        js_state = mmh._state16()
        v_frames.append({"index": n_index, "frame_index": n_index,
                         "timestamp": n_index / 60.0,
                         "observation.state": js_state, "action": js_state})
    js_out = _run_v2(v_frames=v_frames, js_config=_rate_config(60.0))
    assert not any("偏差" in js_issue["reason"] for js_issue in js_out["issues"])


def test_v2_ignores_legacy_rules_and_global_config(tmp_path, monkeypatch):
    """无全局配置/模板也能产出 PASS；不出现旧 R 规则，索引展示分仍在。"""
    import test_qc_package_schema2 as package_helpers
    from qc import pipeline as pipeline_mod

    def _clear(*_args, **_kwargs):
        return {"issues": [], "coverage": [], "candidates": [], "stats": {}}

    monkeypatch.setattr(pipeline_mod.mm_camera, "check_cameras", _clear)
    monkeypatch.setattr(pipeline_mod.mm_joint_rules, "check_joint_rules", _clear)
    monkeypatch.setattr(pipeline_mod.mm_gripper_rules, "check_gripper_rules", _clear)

    path_root = tmp_path / "ds"
    js_report = package_helpers._write_package(path_root)
    js_config = package_helpers._full_v1_config()
    # 不含 qc_config_version / template：模拟全局配置不存在。
    js_params = {
        "quality_mode": "annotated_multimodal_v1",
        "quality_config": js_config,
        "quality_config_digest": config_digest(js_config),
        "quality_config_id": "cfg-1",
        "quality_report_schema_version": "2",
        "project_id": "proj-1",
        "task_id": "task-1",
        "source_package_id": "pkg-1",
        "source_version": 3,
        "manifest_digest": "m" * 64,
        "raw_digest": "r" * 64,
        "annotation_digest": "a" * 64,
        "episodes": [0],
        "workflow_round": 1,
        "submission_id": "sub-1",
        "worker_version": "0.1.0",
        "quality_generation": 1,
        "quality_attempt": 1,
    }
    js_out = run_qc_package(path_root, "", package_helpers._entries(),
                            js_params, js_report)

    js_rep = js_out["reports"][0]
    assert js_rep["decision"] == "PASS", js_rep.get("decision_reasons")
    assert not any(str(js_rule or "").startswith("R")
                   for js_rule in _rules(js_rep))
    js_row = js_out["index"]["episodes"][0]
    assert "priority" in js_row and js_row["priority"] in ("P0", "P1", "P2")
    assert "score" in js_row
    assert js_row["decision"] == "PASS"


# ------------------------------------------------- P1-3：执行失败与派生产物

def _one_camera_config():
    """只声明一路相机的冻结配置，便于聚焦相机失败语义。"""
    js_config = _rate_config()
    js_config["layout"]["cameras"] = [
        {"role": "head", "feature": "observation.images.base_0_rgb",
         "required": True}]
    return js_config


def _camera_episode(path_input: Path):
    """带输入目录与相机计划的逐集输入。"""
    js_episode = mmh._episode_input()
    js_episode["_input_dir"] = str(path_input)
    return js_episode


def test_pipeline_maps_decoder_unavailable_to_qcerror(monkeypatch):
    """cv2 不可用：ValueError 统一转 QcError（任务失败），不降级 insufficient。"""
    import test_mm_camera as camera_helpers
    from qc import pipeline as pipeline_mod

    def _boom(*_args, **_kwargs):
        raise ValueError("video_decoder_unavailable")

    monkeypatch.setattr(pipeline_mod.mm_camera, "check_cameras", _boom)
    with pytest.raises(QcError, match="video_decoder_unavailable"):
        _run_v2(js_config=_one_camera_config())


def test_pipeline_maps_missing_video_to_qcerror(tmp_path):
    """计划条目文件缺失：QcError，不写报告。"""
    js_config = _one_camera_config()
    js_episode = _camera_episode(tmp_path)
    js_params_extra = {"input_plan": {
        "episode_index": 0,
        "items": [{"path": "absent.mp4", "kind": "video",
                   "feature": "observation.images.base_0_rgb",
                   "range_us": [0, 1_000_000], "size": 1, "sha256": "d" * 64}],
        "insufficient": []}}
    with pytest.raises(QcError, match="video_file_missing"):
        _run_v2(js_episode=js_episode, js_config=js_config,
                js_params_extra=js_params_extra)


def test_pipeline_maps_unopenable_video_to_qcerror(tmp_path):
    """文件存在但打不开：QcError，不记相机 finding。"""
    (tmp_path / "broken.mp4").write_bytes(b"not a video" * 100)
    js_config = _one_camera_config()
    js_episode = _camera_episode(tmp_path)
    js_params_extra = {"input_plan": {
        "episode_index": 0,
        "items": [{"path": "broken.mp4", "kind": "video",
                   "feature": "observation.images.base_0_rgb",
                   "range_us": [0, 1_000_000], "size": 1, "sha256": "d" * 64}],
        "insufficient": []}}
    with pytest.raises(QcError, match="video_open_failed"):
        _run_v2(js_episode=js_episode, js_config=js_config,
                js_params_extra=js_params_extra)


def test_truncated_but_openable_video_is_derived_artifact_review(tmp_path):
    """能打开但目标段提前结束：REVIEW + MM-C01 派生产物问题，保留窗口/覆盖。"""
    import test_mm_camera as camera_helpers
    from qc.mm import camera as camera_mod

    path_video = tmp_path / "short.mp4"
    camera_helpers._write_video(path_video, camera_helpers._frames(30, n_seed=1))
    js_config = _one_camera_config()
    js_episode = _camera_episode(tmp_path)
    js_params_extra = {"input_plan": {
        "episode_index": 0,
        "items": [{"path": "short.mp4", "kind": "video",
                   "feature": "observation.images.base_0_rgb",
                   "range_us": [0, 2_000_000], "size": 1, "sha256": "d" * 64}],
        "insufficient": []}}
    js_out = _run_v2(js_episode=js_episode, js_config=js_config,
                     js_params_extra=js_params_extra)

    assert js_out["decision"] == "REVIEW"
    v_camera = [js_issue for js_issue in js_out["issues"]
                if js_issue["rule"] == "MM-C01"]
    assert v_camera, js_out["issues"]
    assert camera_mod.k_reason_derived_artifact in v_camera[0]["reason"]
    js_cov = _coverage(js_out, "cameras/head", "MM-C01")
    assert js_cov["result"] == "finding"
    assert js_cov["valid_start_us"] is not None
    assert js_cov["valid_end_us"] is not None
