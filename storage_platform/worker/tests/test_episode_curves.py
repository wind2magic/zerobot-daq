"""整集审核曲线 sidecar（schema=1）：时间轴、系列、缺口与预算契约。"""

from __future__ import annotations

import hashlib
import json
import sys
from pathlib import Path

import pytest

k_repo_root = Path(__file__).resolve().parents[2]
for str_path in (str(k_repo_root / "worker"), str(k_repo_root / "worker" / "tests")):
    if str_path not in sys.path:
        sys.path.insert(0, str_path)

from qc import evidence
from qc.mm import time_axis


class _ArrowScalar:
    """模拟 Arrow 标量：数值通过 as_py() 返回。"""

    def __init__(self, value):
        self._value = value

    def as_py(self):
        return self._value


class _OrderedValues:
    """模拟 Arrow 有序数组：只提供 len 与下标访问。"""

    def __init__(self, values):
        self._values = list(values)

    def __len__(self):
        return len(self._values)

    def __getitem__(self, index):
        return self._values[index]


class _OverflowScalar:
    """模拟无法转 float 的异常数值（应被防御性丢弃为 null）。"""

    def __float__(self):
        raise OverflowError("outside float range")


def _config(b_streams: bool = True) -> dict:
    js_stream = {"timestamp_column": "timestamp", "unit": "s",
                 "clock_domain": "host_monotonic" if b_streams else "",
                 "timestamp_kind": "recorded" if b_streams else "",
                 "expected_rate_hz": 10.0}
    return {
        "config_contract_version": "1",
        "mode": "annotated_multimodal_v1",
        "time": {
            "streams": {"state": js_stream},
            "alignment": {"reference_stream": "state" if b_streams else "",
                          "transform": {"scale": 1.0, "offset_us": 0},
                          "confirmed": True},
        },
        "layout": {
            "arms": {
                "left": {
                    "recorded": {"column": "observation.state",
                                 "indices": [0, 1], "joint_names": ["l1", "l2"]},
                    "command": {"column": "action",
                                "indices": [0, 1], "joint_names": ["lc1", "lc2"]},
                },
                "right": {
                    "recorded": {"column": "observation.state",
                                 "indices": [8, 9], "joint_names": ["r1", "r2"]},
                    "command": {"column": "action",
                                "indices": [8, 9], "joint_names": ["rc1", "rc2"]},
                },
            },
            "grippers": {
                "left": {"recorded": {"column": "observation.state",
                                      "indices": [7],
                                      "joint_names": ["left_gripper"]},
                         "command": {"column": "action", "indices": [7],
                                     "joint_names": ["left_gripper_cmd"]}},
                "right": {"recorded": {"column": "observation.state",
                                       "indices": [15],
                                       "joint_names": ["right_gripper"]},
                          "command": {"column": "action", "indices": [15],
                                      "joint_names": ["right_gripper_cmd"]}},
            },
        },
    }


def _frames(n_count: int = 4, v_ts=None, b_missing_left: bool = False) -> list:
    if v_ts is None:
        v_ts = [n_index * 0.1 for n_index in range(n_count)]
    v_frames = []
    for n_index, f_ts in enumerate(v_ts):
        v_state = [0.0] * 16
        v_state[0], v_state[1] = float(n_index), float(n_index) + 0.5
        v_state[8], v_state[9] = 10.0 + n_index, 10.5 + n_index
        v_state[7], v_state[15] = 1.0, 0.25
        if b_missing_left and n_index == 0:
            v_state[0] = None
        v_action = [100.0 + n_index, 101.0 + n_index] + [0.0] * 6
        v_action += [108.0 + n_index, 109.0 + n_index] + [0.0] * 5
        v_action += [11.0, 22.0]
        v_frames.append({"timestamp": f_ts, "observation.state": v_state,
                         "action": v_action})
    return v_frames


def _times(v_frames) -> list:
    return [int(round(float(js_row["timestamp"]) * 1_000_000.0))
            for js_row in v_frames]


def _axis(v_times, opt_expected=100_000) -> list:
    return time_axis.check_time_axis(v_times, opt_expected)["coverage"]


def _episode(n_episode: int = 0) -> dict:
    return {"episode_index": n_episode}


def _build(v_frames=None, v_times=None, js_config=None, v_coverage=None) -> dict:
    v_frames = _frames() if v_frames is None else v_frames
    v_times = _times(v_frames) if v_times is None else v_times
    js_config = _config() if js_config is None else js_config
    v_coverage = _axis(v_times) if v_coverage is None else v_coverage
    return evidence.build_episode_curves(
        _episode(), js_config, v_frames, v_times, v_coverage)


def _payload(js_out: dict) -> dict:
    return json.loads(js_out["attachments"][0]["text"])


def _assert_unavailable(js_out: dict, str_reason: str) -> None:
    assert js_out["attachments"] == [] and js_out["curves_ref"] is None
    assert js_out["curves_unavailable_reason"] == str_reason


def test_nonzero_origin_both_sides_roles_and_exact_bytes():
    v_frames = _frames(4, v_ts=[10.0, 10.1, 10.2, 10.3])
    v_times = [int(v_value)
               for v_value in time_axis.frame_times_us_tolerant(v_frames)]
    assert v_times == [0, 100_000, 200_000, 300_000]
    js_out = _build(v_frames, v_times, v_coverage=_axis(v_times))

    assert js_out["curves_unavailable_reason"] is None
    js_ref = js_out["curves_ref"]
    js_attachment = js_out["attachments"][0]
    assert js_ref == {"path": "qc/episodes/000000.curves.json",
                      "sha256": js_attachment["sha256"],
                      "size": js_attachment["size"], "schema_version": 1}
    by_text = js_attachment["text"].encode("utf-8")
    assert hashlib.sha256(by_text).hexdigest() == js_ref["sha256"]
    assert len(by_text) == js_attachment["size"] == js_ref["size"]

    js_body = _payload(js_out)
    assert set(js_body) == {"schema_version", "episode_index", "timebase",
                            "t_us", "gaps_us", "series"}
    assert js_body["schema_version"] == 1 and js_body["episode_index"] == 0
    assert js_body["timebase"] == {"unit": "us", "clock_domain": "host_monotonic",
                                   "timestamp_kind": "recorded",
                                   "reference_stream": "state"}
    assert js_body["t_us"] == v_times and js_body["gaps_us"] == []
    assert len(js_body["series"]) == 8
    assert {js_item["stream"] for js_item in js_body["series"]} == set(
        evidence.k_curve_streams)
    map_series = {(js_item["stream"], js_item["kind"]): js_item
                  for js_item in js_body["series"]}
    assert set(map_series) == {(str_stream, str_kind)
                               for str_stream in evidence.k_curve_streams
                               for str_kind in evidence.k_curve_kinds}
    js_left = map_series[("arm/left", "recorded")]
    assert js_left["dims"] == ["l1", "l2"]
    assert js_left["values"][0] == [0.0, 0.5]
    assert map_series[("arm/left", "command")]["values"][0] == [100.0, 101.0]
    for js_item in js_body["series"]:
        assert 1 <= len(js_item["dims"]) <= evidence.k_max_curves_dims
        assert len(set(js_item["dims"])) == len(js_item["dims"])
        assert len(js_item["values"]) == len(v_times)
        assert all(len(v_row) == len(js_item["dims"])
                   for v_row in js_item["values"])
    assert js_attachment["text"] == evidence.evidence_text(js_body)


def test_gaps_verified_empty_known_and_unknown():
    v_frames = _frames(4, v_ts=[0.0, 0.1, 0.2, 0.3])
    v_times = _times(v_frames)
    assert _payload(_build(v_frames, v_times, v_coverage=_axis(v_times)))["gaps_us"] == []

    js_unknown = _build(v_frames, v_times,
                        v_coverage=_axis(v_times, opt_expected=None))
    assert _payload(js_unknown)["gaps_us"] is None

    v_gap_times = [0, 100_000, 500_000, 600_000]
    js_gap_frames = _frames(4, v_ts=[f_value / 1_000_000.0 for f_value in v_gap_times])
    js_gap = _payload(_build(js_gap_frames, v_gap_times,
                             v_coverage=_axis(v_gap_times)))
    assert js_gap["gaps_us"] == [[100_000, 500_000]]


def test_invalid_time_and_sample_count_reasons():
    v_frames = _frames(3)
    for v_times in ([0, 100_000, 100_000], [0, 100_000, 50_000],
                    [0, float("inf"), 200_000], [0, 100_000.5, 200_000],
                    [0, evidence.k_js_max_safe_integer + 1],
                    [1_000, 2_000], [0, -1]):
        _assert_unavailable(_build(v_frames, v_times, v_coverage=[]),
                            evidence.k_curves_reason_time_axis)
    for v_times in ([], [0]):
        _assert_unavailable(_build(v_frames[:len(v_times)], v_times, v_coverage=[]),
                            evidence.k_curves_reason_insufficient)
    v_times = _times(v_frames)
    _assert_unavailable(_build(v_frames, v_times + [400_000], v_coverage=[]),
                        evidence.k_curves_reason_time_axis)
    _assert_unavailable(
        _build(v_frames, v_times, v_coverage=[{"stream": "time_axis",
                                               "rule": "MM-T02",
                                               "gaps_us": [],
                                               "sample_count": 99}]),
        evidence.k_curves_reason_time_axis)


def test_timebase_missing_and_no_streams():
    v_frames = _frames(3)
    v_times = _times(v_frames)
    _assert_unavailable(_build(v_frames, v_times, js_config=_config(False),
                               v_coverage=_axis(v_times)),
                        evidence.k_curves_reason_timebase)
    js_empty = _config()
    js_empty["layout"] = {}
    _assert_unavailable(_build(v_frames, v_times, js_config=js_empty,
                               v_coverage=_axis(v_times)),
                        evidence.k_curves_reason_no_streams)
    v_bare = [{"timestamp": js_row["timestamp"]} for js_row in v_frames]
    _assert_unavailable(_build(v_bare, v_times, v_coverage=_axis(v_times)),
                        evidence.k_curves_reason_no_streams)


def test_partial_missing_values_are_null_and_empty_streams_omitted():
    v_frames = _frames(3, b_missing_left=True)
    v_times = _times(v_frames)
    js_payload = _payload(_build(v_frames, v_times, v_coverage=_axis(v_times)))
    js_left = next(js_item for js_item in js_payload["series"]
                   if js_item["stream"] == "arm/left" and js_item["kind"] == "recorded")
    assert js_left["values"][0] == [None, 0.5]
    assert js_left["values"][1] == [1.0, 1.5]

    js_right_only = _config()
    js_right_only["layout"]["arms"] = {"right":
        js_right_only["layout"]["arms"]["right"]}
    js_right_only["layout"]["grippers"] = {}
    js_payload = _payload(_build(v_frames, v_times, js_config=js_right_only,
                                 v_coverage=_axis(v_times)))
    assert {js_item["stream"] for js_item in js_payload["series"]} == {"arm/right"}


def test_row_values_keep_available_dims_and_reject_text_and_bool():
    v_frames = [
        {"timestamp": 0.0, "observation.state": [0.25]},
        {"timestamp": 0.1, "observation.state": ["0.5", True]},
        {"timestamp": 0.2, "observation.state": [1.0, 2.0]},
        {"timestamp": 0.3,
         "observation.state": _OrderedValues([_ArrowScalar(3.0), _ArrowScalar(4.0)])},
        {"timestamp": 0.4, "observation.state": "0.5"},
        {"timestamp": 0.5, "observation.state": [float("inf"), _OverflowScalar()]},
    ]
    v_times = _times(v_frames)
    js_config = _config()
    js_config["layout"] = {"arms": {"left": {"recorded": {
        "column": "observation.state", "indices": [0, 1],
        "joint_names": ["l1", "l2"]}}}, "grippers": {}}
    js_payload = _payload(_build(v_frames, v_times, js_config=js_config,
                                 v_coverage=_axis(v_times)))
    assert len(js_payload["series"]) == 1
    assert js_payload["series"][0]["values"] == [
        [0.25, None], [None, None], [1.0, 2.0], [3.0, 4.0], [None, None],
        [None, None]]


def test_missing_or_duplicate_names_use_deterministic_ordinals():
    v_frames = _frames(3)
    v_times = _times(v_frames)
    js_config = _config()
    js_config["layout"]["arms"]["left"]["recorded"].pop("joint_names")
    js_payload = _payload(_build(v_frames, v_times, js_config=js_config,
                                 v_coverage=_axis(v_times)))
    js_left = next(js_item for js_item in js_payload["series"]
                   if js_item["stream"] == "arm/left" and js_item["kind"] == "recorded")
    assert js_left["dims"] == ["channel_0", "channel_1"]

    js_config["layout"]["arms"]["left"]["recorded"]["joint_names"] = ["l1", "l1"]
    js_payload = _payload(_build(v_frames, v_times, js_config=js_config,
                                 v_coverage=_axis(v_times)))
    js_left = next(js_item for js_item in js_payload["series"]
                   if js_item["stream"] == "arm/left" and js_item["kind"] == "recorded")
    assert js_left["dims"] == ["l1", "channel_1"]


def test_fallback_names_stay_unique_when_both_candidates_are_used():
    v_frames = _frames(3)
    v_times = _times(v_frames)
    js_config = _config()
    js_config["layout"] = {"arms": {"left": {"recorded": {
        "column": "observation.state", "indices": [0, 1, 5],
        "joint_names": ["channel_5", "channel_5_2"]}}}, "grippers": {}}
    js_payload = _payload(_build(v_frames, v_times, js_config=js_config,
                                 v_coverage=_axis(v_times)))
    assert js_payload["series"][0]["dims"] == [
        "channel_5", "channel_5_2", "channel_5_2_1"]


def test_budget_boundary_returns_no_attachment(monkeypatch):
    v_frames = _frames(6)
    v_times = _times(v_frames)
    js_full = _build(v_frames, v_times, v_coverage=_axis(v_times))
    n_size = js_full["curves_ref"]["size"]

    monkeypatch.setattr(evidence, "k_max_curves_bytes", n_size)
    assert _build(v_frames, v_times, v_coverage=_axis(v_times))["curves_ref"]
    monkeypatch.setattr(evidence, "k_max_curves_bytes", n_size - 1)
    _assert_unavailable(_build(v_frames, v_times, v_coverage=_axis(v_times)),
                        evidence.k_curves_reason_budget)

    monkeypatch.setattr(evidence, "k_max_curves_bytes", 100)
    _assert_unavailable(_build(v_frames, v_times, v_coverage=_axis(v_times)),
                        evidence.k_curves_reason_budget)


def test_package_report_carries_curves_ref_and_index_unchanged(tmp_path, monkeypatch):
    import test_qc_package_schema2 as package_helpers
    from qc import pipeline as pipeline_mod
    from sp_worker import converters

    def _clear(*_args, **_kwargs):
        return {"issues": [], "coverage": [], "candidates": [], "stats": {}}

    monkeypatch.setattr(pipeline_mod.mm_camera, "check_cameras", _clear)
    monkeypatch.setattr(pipeline_mod.mm_joint_rules, "check_joint_rules", _clear)
    monkeypatch.setattr(pipeline_mod.mm_gripper_rules, "check_gripper_rules", _clear)
    path_root = tmp_path / "ds-curves"
    js_report = package_helpers._write_package(path_root)
    js_out = package_helpers._run(
        path_root, js_report, package_helpers._params_with_full_config())
    js_rep = js_out["reports"][0]
    js_ref = js_rep["curves_ref"]
    assert "curves_unavailable_reason" not in js_rep
    js_attachment = next(js_item for js_item in js_out["attachments"]
                         if js_item["path"] == js_ref["path"])
    by_text = js_attachment["text"].encode("utf-8")
    assert hashlib.sha256(by_text).hexdigest() == js_ref["sha256"]
    assert len(by_text) == js_ref["size"] == js_attachment["size"]
    assert js_rep["decision"] == "PASS"
    converters._verify_attachment_refs(
        js_out["reports"],
        {js_item["path"]: js_item for js_item in js_out["attachments"]})
    assert "curves_ref" not in js_out["index"]
    assert "curves_unavailable_reason" not in js_out["index"]


def test_package_reports_unavailable_reason_without_sidecar(tmp_path):
    import test_qc_package_schema2 as package_helpers

    path_root = tmp_path / "ds-curves-unavailable"
    js_report = package_helpers._write_package(path_root)
    js_out = package_helpers._run(path_root, js_report, package_helpers._params())
    js_rep = js_out["reports"][0]
    assert js_rep["curves_unavailable_reason"] == "timebase_unavailable"
    assert "curves_ref" not in js_rep
    assert not any(js_item["path"].endswith(".curves.json")
                   for js_item in js_out["attachments"])
    assert "curves_ref" not in js_out["index"]
    assert "curves_unavailable_reason" not in js_out["index"]


def _curve_attachment() -> dict:
    str_text = '{"schema_version":1}\n'
    by_text = str_text.encode("utf-8")
    return {"path": "qc/episodes/000000.curves.json", "text": str_text,
            "sha256": hashlib.sha256(by_text).hexdigest(), "size": len(by_text)}


def test_converter_curves_ref_existing_exact_attachment_and_legacy_reason():
    from sp_worker import converters

    js_attachment = _curve_attachment()
    js_ref = {"path": js_attachment["path"], "sha256": js_attachment["sha256"],
              "size": js_attachment["size"], "schema_version": 1}
    js_rep = {"issues": [], "evidence_index": [], "curves_ref": js_ref}
    map_attachments = {js_attachment["path"]: js_attachment}
    converters._verify_attachment_refs([js_rep], map_attachments)
    converters._verify_attachment_refs(
        [{"issues": [], "curves_unavailable_reason": "timebase_unavailable"}], {})
    converters._verify_attachment_refs([{"issues": []}], {})

    with pytest.raises(converters.ConverterError, match="未写出"):
        converters._verify_attachment_refs([js_rep], {})
    for str_field, value in (("sha256", "0" * 64), ("size", js_ref["size"] + 1)):
        js_bad = dict(js_ref, **{str_field: value})
        with pytest.raises(converters.ConverterError, match="摘要不一致"):
            converters._verify_attachment_refs(
                [{"issues": [], "curves_ref": js_bad}], map_attachments)
    with pytest.raises(converters.ConverterError, match="必须是对象"):
        converters._verify_attachment_refs(
            [{"issues": [], "curves_ref": "not-an-object"}], map_attachments)
    with pytest.raises(converters.ConverterError, match="不能同时出现"):
        converters._verify_attachment_refs(
            [{"issues": [], "curves_ref": js_ref,
              "curves_unavailable_reason": "no_streams"}], map_attachments)
