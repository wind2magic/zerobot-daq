"""时间轴有效性与连续性检查（MM-T01 / MM-T02）的单元与集成测试。

覆盖实施计划 §6.1 的口径：
- 非有限、重复、倒退属于必要时间列损坏：P1 + hard_violation（可 REJECT）。
- 有可信预期频率时按 `max(3 × 预期间隔, 100ms)` 判缺口；持续低频只提示。
- 无可信频率时只报实测分布与不足原因，不产生阈值问题，`gaps_us` 保持未核验。
- `run_episode_qc_v2` 并入时间轴问题与硬损坏判定；schema=1 输出不受影响。
"""

from __future__ import annotations

import sys
from pathlib import Path

import numpy as np
import pytest

k_repo_root = Path(__file__).resolve().parents[2]
for str_path in (str(k_repo_root / "python"), str(k_repo_root / "worker")):
    if str_path not in sys.path:
        sys.path.insert(0, str_path)

from qc import pipeline
from qc.io import schema
from qc.mm import time_axis
from qc.config_contract import config_digest
from qc.pipeline import run_episode_qc, run_episode_qc_v2
from qc.profile.robot_profile import build_robot_profile
from qc.report import mm_report

k_camera_features = {
    "cam_d435": "observation.images.base_0_rgb",
    "cam_d405_left": "observation.images.left_wrist_0_rgb",
    "cam_d405_right": "observation.images.right_wrist_0_rgb",
}
k_interval_us = 20_000  # 50fps：整数间隔，避免微秒取整干扰断言


# ---------------------------------------------------------------- helpers

def _arr(v_us) -> np.ndarray:
    """把整数微秒序列转成数组。"""
    return np.asarray(v_us, dtype=np.int64)


def _coverage_map(js_result):
    """按 (stream, rule) 索引覆盖项。"""
    return {(js_item["stream"], js_item["rule"]): js_item
            for js_item in js_result["coverage"]}


def _time_coverage(js_result):
    """取时间轴的两条覆盖项 `(MM-T01, MM-T02)`。"""
    map_cov = _coverage_map(js_result)
    return (map_cov[(time_axis.k_stream_time_axis, time_axis.k_rule_time_validity)],
            map_cov[(time_axis.k_stream_time_axis, time_axis.k_rule_time_continuity)])


k_legacy_issue_keys = {
    "rule", "severity", "reason", "event_id", "event_type", "s_event",
    "jump_to_us", "window_us", "arm",
}
k_semantic_issue_keys = ("category", "hard_reject", "must_handle",
                         "acceptable_limitation", "training_impact")


def _semantic_marks(js_issue):
    """取问题的语义标记字段（缺失为 None），便于整组断言。"""
    return {str_key: js_issue.get(str_key) for str_key in k_semantic_issue_keys}


def _state16():
    """构造 16 维 state：左右臂 7 关节全 0，夹爪取张开值。"""
    v_state = [0.0] * 16
    v_state[7] = 1.0
    v_state[15] = 1.0
    return v_state


def _frames(n_len=30, dup_at=None, backward_at=None, gap_at=None, gap_us=1_000_000):
    """构造逐帧数据；可制造重复、倒退与实测缺口。

    Args:
        n_len: 帧数。
        dup_at: 该帧时间戳改写成上一帧的值（重复）。
        backward_at: 该帧时间戳改写成更早的值（倒退）。
        gap_at: 该帧及之后整体后移 `gap_us`（实测缺口）。
        gap_us: 缺口时长（微秒）。
    """
    v_frames = []
    for n_idx in range(n_len):
        f_sec = n_idx / 30.0
        if gap_at is not None and n_idx >= gap_at:
            f_sec += gap_us / 1e6
        if dup_at is not None and n_idx == dup_at:
            f_sec = (n_idx - 1) / 30.0
        if backward_at is not None and n_idx == backward_at:
            f_sec = (n_idx - 2) / 30.0
        js_row = {"index": n_idx, "frame_index": n_idx, "timestamp": f_sec,
                  "observation.state": _state16(), "action": _state16()}
        for str_feature in k_camera_features.values():
            js_row[str_feature] = "frame"
        v_frames.append(js_row)
    return v_frames


def _converter_report():
    """构造登记了三路相机的内转报告（fps=30 作为可信预期频率来源）。"""
    return {
        "converter": {"name": "hdf5_lerobot", "version": "test-converter"},
        "provenance": {
            "recorder_profile": "recorder-v0-force",
            "fps": 30.0,
            "camera_features": dict(k_camera_features),
            "features": {str_feature: {"dtype": "video"}
                         for str_feature in k_camera_features.values()},
        },
    }


def _episode_input():
    """构造最小 episode 输入：成功结果、空事件集、标注摘要齐全。"""
    return {
        "episode_index": 0,
        "duration_us": 1_000_000,
        "worker_version": "test-worker",
        "annotation": {
            "episode": {"outcome": "success", "instruction": {"text": "plug"}},
            "events": [],
        },
        "annotation_digest": "a" * 64,
    }


def _time_config(f_rate_hz=30.0) -> dict:
    """最小时间配置：只登记参考流与预期频率。"""
    return {
        "config_contract_version": "1",
        "mode": "annotated_multimodal_v1",
        "time": {
            "streams": {"state": {"expected_rate_hz": f_rate_hz,
                                  "unit": "s",
                                  "clock_domain": "host_monotonic",
                                  "timestamp_kind": "recorded"}},
            "alignment": {"reference_stream": "state"},
        },
    }


def _frozen_params(js_config) -> dict:
    """带正确摘要的任务参数。"""
    return {"quality_config": js_config,
            "quality_config_digest": config_digest(js_config)}


def _run_v2(js_report, v_frames, js_profile=None, js_parameters=None):
    """按固定输入跑 v2 入口，返回 schema=2 报告。"""
    if js_profile is None:
        js_profile = build_robot_profile("recorder-v0-force", js_report)
    return run_episode_qc_v2(_episode_input(), {}, schema.default_template(),
                             js_profile, {}, js_report, v_frames,
                             js_parameters=js_parameters)


# ------------------------------------------------- MM-T01：有效性与单调性

def test_mm_t01_non_finite_is_p1_hard_violation():
    """非有限时间戳（NaN）定位到帧号并置 hard_violation。"""
    arr = _arr([0, k_interval_us, 2 * k_interval_us, 3 * k_interval_us])
    arr = arr.astype(np.float64)
    arr[2] = np.nan
    js_result = time_axis.check_time_axis(arr, k_interval_us)
    assert js_result["hard_violation"] is True
    v_issues = [js for js in js_result["issues"] if js.rule == "MM-T01"]
    assert v_issues, "非有限时间戳必须产生 MM-T01 问题"
    assert all(js.severity == "P1" for js in v_issues)
    assert any("第 2" in js.reason and "有限" in js.reason for js in v_issues)
    js_t01, js_t02 = _time_coverage(js_result)
    assert js_t01["execution"] == "completed"
    assert js_t01["result"] == "finding"
    # 时间轴已损坏时不核验连续性，避免用坏顺序算出的间隔产生假缺口。
    assert js_t02["execution"] == "insufficient"
    assert js_t02["result"] == "unknown"
    assert js_t02["gaps_us"] is None
    js_json = v_issues[0].to_json()
    assert _semantic_marks(js_json) == {
        "category": "time", "hard_reject": True, "must_handle": True,
        "acceptable_limitation": False, "training_impact": "blocks"}
    assert js_json["stream"] == "time_axis"
    assert js_json["attribution"] == "raw"
    assert js_json["measure"] == {"value": 1, "unit": "count"}


@pytest.mark.parametrize("v_us, str_keyword", [
    ([0, k_interval_us, k_interval_us, 3 * k_interval_us], "重复"),
    ([0, 2 * k_interval_us, k_interval_us, 3 * k_interval_us], "倒退"),
])
def test_mm_t01_duplicate_and_backward_are_p1_hard(v_us, str_keyword):
    """重复与倒退都记 P1、带前后值与窗口，并置 hard_violation。"""
    js_result = time_axis.check_time_axis(_arr(v_us), k_interval_us)
    assert js_result["hard_violation"] is True
    v_issues = [js for js in js_result["issues"] if js.rule == "MM-T01"]
    assert len(v_issues) == 1
    js_issue = v_issues[0]
    assert js_issue.severity == "P1"
    assert str_keyword in js_issue.reason
    assert js_issue.window_us == [int(v_us[1]), int(v_us[2])]
    assert js_issue.jump_to_us == int(v_us[2])
    js_t01, _js_t02 = _time_coverage(js_result)
    assert (js_t01["execution"], js_t01["result"]) == ("completed", "finding")
    assert js_t01["gaps_us"] is None
    js_json = js_issue.to_json()
    assert _semantic_marks(js_json) == {
        "category": "time", "hard_reject": True, "must_handle": True,
        "acceptable_limitation": False, "training_impact": "blocks"}
    assert js_json["stream"] == "time_axis"
    assert js_json["attribution"] == "raw"
    assert js_json["measure"]["unit"] == "us"
    assert js_json["threshold"] == {"value": 0, "unit": "us"}


def test_mm_t01_empty_array_is_insufficient_not_hard():
    """空数组不是硬损坏：两条覆盖都记 insufficient/unknown 并给出原因。"""
    for v_input in (np.zeros((0,), dtype=np.int64), None):
        js_result = time_axis.check_time_axis(v_input)
        assert js_result["hard_violation"] is False
        assert js_result["issues"] == []
        js_t01, js_t02 = _time_coverage(js_result)
        for js_item in (js_t01, js_t02):
            assert js_item["execution"] == "insufficient"
            assert js_item["result"] == "unknown"
            assert js_item["sample_count"] == 0
            assert "无可用帧时间戳" in js_item["reason"]


# ------------------------------------------- MM-T02：正常、缺口与低频

def test_time_axis_regular_intervals_are_clear():
    """等间隔实测时间轴：两项覆盖 completed/clear、无问题、区间与样本数齐全。"""
    arr = _arr([n_idx * k_interval_us for n_idx in range(30)])
    js_result = time_axis.check_time_axis(arr, k_interval_us)
    assert js_result["issues"] == []
    assert js_result["hard_violation"] is False
    js_t01, js_t02 = _time_coverage(js_result)
    assert (js_t01["execution"], js_t01["result"]) == ("completed", "clear")
    assert (js_t02["execution"], js_t02["result"]) == ("completed", "clear")
    assert js_t01["valid_start_us"] == 0
    assert js_t01["valid_end_us"] == 29 * k_interval_us
    assert js_t01["sample_count"] == 30
    assert js_t01["gaps_us"] is None  # 缺口归属 MM-T02，不在有效性项里重复
    assert js_t02["gaps_us"] == []
    assert js_t02["sample_count"] == 30
    assert js_result["stats"]["p50_us"] == pytest.approx(k_interval_us)
    assert js_result["stats"]["p95_us"] == pytest.approx(k_interval_us)
    assert js_result["stats"]["max_us"] == pytest.approx(k_interval_us)
    assert js_result["stats"]["gap_count"] == 0


def test_time_axis_large_gap_is_finding_with_window():
    """有可信预期频率时大缺口记 MM-T02 finding，gaps_us 与 window_us 按实测值。"""
    v_us = [n_idx * k_interval_us for n_idx in range(20)]
    v_us = [n_us + (1_000_000 if n_idx >= 10 else 0)
            for n_idx, n_us in enumerate(v_us)]
    js_result = time_axis.check_time_axis(_arr(v_us), k_interval_us)
    assert js_result["hard_violation"] is False
    js_t01, js_t02 = _time_coverage(js_result)
    assert (js_t01["execution"], js_t01["result"]) == ("completed", "clear")
    assert (js_t02["execution"], js_t02["result"]) == ("completed", "finding")
    assert js_t02["gaps_us"] == [[9 * k_interval_us, 10 * k_interval_us + 1_000_000]]
    v_issues = [js for js in js_result["issues"] if js.rule == "MM-T02"]
    js_issue = next(js for js in v_issues if "超过阈值" in js.reason)
    assert js_issue.severity == "P2"
    assert js_issue.window_us == [9 * k_interval_us, 10 * k_interval_us + 1_000_000]
    assert "100000µs" in js_issue.reason  # 阈值取 max(3 × 预期, 100ms)
    # 1 秒缺口同时触发掉帧率提示：两条都只是 P2 提示。
    assert all(js.severity == "P2" for js in v_issues)
    js_json = js_issue.to_json()
    assert _semantic_marks(js_json) == {
        "category": "time", "hard_reject": False, "must_handle": False,
        "acceptable_limitation": True, "training_impact": "none"}
    assert js_json["stream"] == "time_axis"
    assert js_json["attribution"] == "raw"
    assert js_json["measure"]["unit"] == "us"
    assert js_json["threshold"]["unit"] == "us"
    assert js_result["stats"]["gap_count"] == 1


def test_time_axis_gap_threshold_floor_is_100ms():
    """阈值下限是 100ms：10ms 预期频率下 90ms 不算缺口，120ms 才算。"""
    js_result = time_axis.check_time_axis(_arr([0, 90_000, 210_000]), 10_000)
    assert js_result["stats"]["threshold_us"] == pytest.approx(100_000)
    _js_t01, js_t02 = _time_coverage(js_result)
    assert js_t02["gaps_us"] == [[90_000, 210_000]]
    assert js_t02["result"] == "finding"


def test_time_axis_without_expected_frequency_reports_distribution():
    """无可信频率：不产生阈值问题，gaps_us 保持未核验，只报实测分布。"""
    v_us = [0, 30_000, 60_000, 1_060_000]
    js_result = time_axis.check_time_axis(_arr(v_us))
    assert js_result["issues"] == []
    assert js_result["hard_violation"] is False
    js_t01, js_t02 = _time_coverage(js_result)
    # 时间列本身有效：有效性项照常 clear，只有连续性无法核验。
    assert (js_t01["execution"], js_t01["result"]) == ("completed", "clear")
    assert (js_t02["execution"], js_t02["result"]) == ("insufficient", "unknown")
    assert js_t02["gaps_us"] is None
    assert "无可信预期频率" in js_t02["reason"]
    assert "p50=30000µs" in js_t02["reason"]
    assert "最大=1000000µs" in js_t02["reason"]
    assert js_result["stats"]["sample_count"] == 4
    assert js_result["stats"]["interval_count"] == 3
    assert js_result["stats"]["p50_us"] == pytest.approx(30_000)
    assert js_result["stats"]["max_us"] == pytest.approx(1_000_000)
    assert js_result["stats"]["gap_count"] is None
    assert js_result["stats"]["threshold_us"] is None


def test_time_axis_sustained_low_rate_is_finding_not_hard():
    """超过 10% 的间隔大于 2 倍预期：追加 MM-T02 提示，但不置 hard_violation。"""
    v_us = [0]
    for _n_idx in range(10):
        v_us.append(v_us[-1] + k_interval_us)
    v_us.append(v_us[-1] + 100_000)
    v_us.append(v_us[-1] + 100_000)
    js_result = time_axis.check_time_axis(_arr(v_us), k_interval_us)
    assert js_result["hard_violation"] is False
    js_t01, js_t02 = _time_coverage(js_result)
    assert (js_t01["execution"], js_t01["result"]) == ("completed", "clear")
    assert js_t02["result"] == "finding"
    # 100ms 间隔没有超过阈值（严格大于才算缺口），只有低频提示。
    assert js_t02["gaps_us"] == []
    v_issues = [js for js in js_result["issues"] if js.rule == "MM-T02"]
    js_slow = next(js for js in v_issues if "持续低频" in js.reason)
    assert js_slow.severity == "P2"
    js_json = js_slow.to_json()
    assert _semantic_marks(js_json) == {
        "category": "time", "hard_reject": False, "must_handle": False,
        "acceptable_limitation": True, "training_impact": "none"}
    assert js_json["stream"] == "time_axis"
    assert js_json["measure"]["unit"] == "%"
    assert js_json["threshold"] == {"value": 10.0, "unit": "%"}
    assert js_result["stats"]["slow_fraction"] == pytest.approx(2 / 12)


def test_expected_interval_missing_is_not_defaulted():
    """只认冻结配置的 expected_rate_hz：profile/默认 FPS 都不回退。"""
    assert pipeline._v2_time_settings({})["expected_interval_us"] is None
    js_profile_only = {"sampling": {"fps": 50.0}}
    assert pipeline._v2_time_settings(js_profile_only)["expected_interval_us"] is None
    js_config = {"time": {
        "streams": {"state": {"expected_rate_hz": 50.0}},
        "alignment": {"reference_stream": "state"},
    }}
    js_settings = pipeline._v2_time_settings(js_config)
    assert js_settings["expected_interval_us"] == pytest.approx(20_000.0)
    assert js_settings["expected_rate_hz"] == pytest.approx(50.0)
    js_bad = {"time": {
        "streams": {"state": {"expected_rate_hz": 0}},
        "alignment": {"reference_stream": "state"},
    }}
    assert pipeline._v2_time_settings(js_bad)["expected_interval_us"] is None


# ------------------------------------------------ v2 入口集成与 schema=1

def test_run_episode_qc_v2_reports_time_axis_issues():
    """时间轴损坏只产生 MM-T01 与对应 finding，不再带入旧同步层的 R15。"""
    js_out = _run_v2(_converter_report(), _frames(dup_at=10))
    v_rules = [js_issue["rule"] for js_issue in js_out["issues"]]
    assert "MM-T01" in v_rules
    assert "R15" not in v_rules
    js_t01, js_t02 = _time_coverage(js_out)
    assert (js_t01["execution"], js_t01["result"]) == ("completed", "finding")
    assert (js_t02["execution"], js_t02["result"]) == ("insufficient", "unknown")
    assert js_out["decision"] == "REJECT"
    assert "stream_insufficient:time_axis" in js_out["training_blockers"]
    js_mm = next(js for js in js_out["issues"] if js["rule"] == "MM-T01")
    assert _semantic_marks(js_mm) == {
        "category": "time", "hard_reject": True, "must_handle": True,
        "acceptable_limitation": False, "training_impact": "blocks"}


def test_run_episode_qc_v2_reject_from_time_axis_hard_violation():
    """REJECT 只由 MM-T01 的 hard_violation 触发（不再调用旧同步层）。"""
    js_out = _run_v2(_converter_report(), _frames(backward_at=10))
    assert js_out["decision"] == "REJECT"
    assert "已证实的原始数据硬损坏" in js_out["decision_reasons"]
    js_t01, _js_t02 = _time_coverage(js_out)
    assert js_t01["result"] == "finding"
    assert any(js_issue["rule"] == "MM-T01" for js_issue in js_out["issues"])


def test_run_episode_qc_v2_without_trusted_frequency_stays_unknown():
    """profile 没有采样率：连续性记 insufficient/unknown 并进训练阻断，不产生阈值问题。"""
    js_report = _converter_report()
    js_profile = build_robot_profile("recorder-v0-force", js_report)
    js_profile["sampling"] = {}
    js_out = _run_v2(js_report, _frames(), js_profile)
    js_t02 = _time_coverage(js_out)[1]
    assert (js_t02["execution"], js_t02["result"]) == ("insufficient", "unknown")
    assert js_t02["gaps_us"] is None
    assert "无可信预期频率" in js_t02["reason"]
    assert "stream_insufficient:time_axis" in js_out["training_blockers"]
    assert not any(js_issue["rule"] == "MM-T02" for js_issue in js_out["issues"])
    assert js_out["decision"] == "REVIEW"


def test_run_episode_qc_v2_does_not_change_schema1_output():
    """schema=1 输出不变：v2 只读复用，不写回时间轴结论。"""
    js_report = _converter_report()
    js_profile = build_robot_profile("recorder-v0-force", js_report)
    v_frames = _frames(gap_at=15)
    js_v1 = run_episode_qc(_episode_input(), {}, schema.default_template(),
                           js_profile, {}, js_report, v_frames)
    js_v2 = run_episode_qc_v2(_episode_input(), {}, schema.default_template(),
                              js_profile, {}, js_report, v_frames,
                              js_parameters=_frozen_params(_time_config()))
    js_v1_again = run_episode_qc(_episode_input(), {}, schema.default_template(),
                                 js_profile, {}, js_report, v_frames)
    assert js_v1 == js_v1_again  # 纯函数：v2 调用不改变 v1 的输入或结果
    assert js_v1["schema_version"] == 1
    assert "coverage" not in js_v1
    assert not any(str(js_issue.get("rule") or "").startswith("MM-T")
                   for js_issue in js_v1["issues"])
    # 旧 schema=1 的问题不因新字段出现新键（旧报告逐字节兼容）。
    for js_issue in js_v1["issues"]:
        assert set(js_issue) <= k_legacy_issue_keys, js_issue
    assert js_v1["decision"] == "REJECT"  # schema=1 仍按既有 R15 完整性判定
    assert any(js_issue.get("rule") == "R15" for js_issue in js_v1["issues"])
    assert js_v2["schema_version"] == mm_report.k_schema_version
    # v2 不再因旧同步层的掉帧/周期问题拒绝：只有 MM-T02 提示 → REVIEW。
    assert js_v2["decision"] == "REVIEW"
    assert not any(js_issue["rule"] == "R15" for js_issue in js_v2["issues"])
    assert any(js_issue["rule"] == "MM-T02" for js_issue in js_v2["issues"])


def test_run_episode_qc_v2_marks_time_gap_issue_as_acceptable_limitation():
    """MM-T02 缺口在报告里标为 time + 可接受限制，且不阻断训练用途。"""
    js_out = _run_v2(_converter_report(), _frames(gap_at=15),
                     js_parameters=_frozen_params(_time_config()))
    js_mm = next(js for js in js_out["issues"] if js["rule"] == "MM-T02")
    assert _semantic_marks(js_mm) == {
        "category": "time", "hard_reject": False, "must_handle": False,
        "acceptable_limitation": True, "training_impact": "none"}


def test_issue_cap_summary_keeps_hard_marks():
    """超量问题的汇总条同样带硬拒绝标记，不能成为接受限制的漏口。"""
    js_result = time_axis.check_time_axis(np.full(60, np.nan), k_interval_us)
    js_summary = js_result["issues"][-1]
    assert "未逐条列出" in js_summary.reason
    assert _semantic_marks(js_summary.to_json())["hard_reject"] is True
