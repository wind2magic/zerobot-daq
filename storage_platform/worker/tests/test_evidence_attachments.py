"""证据与候选附件的单元与集成测试（契约 v1）。

覆盖：
- 事件窗口 padding 裁剪到集边界、按配置列取左右臂/夹爪真实样本、缺口不插值、
  source_refs 来自输入计划、空事件集合法。
- evidence_id 稳定性与配置摘要敏感性；4 MiB / 16 MiB 上限；附件路径安全。
- 候选 0 条仍写 index、>500 条与按字节分片、索引/分片摘要与 count 自洽。
- pipeline：v2 报告带 evidence_index/candidates_ref，`_attachments` 不出现在最终报告；
  包级聚合 attachments 且引用摘要与附件文本一致。
- 转换器：附件原样写出且登记为 auxiliary/converted；报告引用缺失或不符即失败。
"""

from __future__ import annotations

import hashlib
import json
import sys
from pathlib import Path

import pytest

k_repo_root = Path(__file__).resolve().parents[2]
for str_path in (str(k_repo_root / "python"), str(k_repo_root / "worker"),
                 str(k_repo_root / "worker" / "tests")):
    if str_path not in sys.path:
        sys.path.insert(0, str_path)

from qc import evidence
from qc.config_contract import config_digest
from qc.pipeline import QcError

k_config_digest = "c" * 64
k_manifest_digest = "m" * 64
k_event_label = "a" * 32


# ---------------------------------------------------------------- fixtures

def _config(n_padding_us: int = 500_000, b_confirmed: bool = True) -> dict:
    """构造带布局/时间/证据窗口的契约 v1 配置。"""
    js_thresholds = {}
    if b_confirmed:
        js_thresholds = {"grippers": {
            "left": {"confirmed": True}, "right": {"confirmed": True}}}
    return {
        "config_contract_version": "1",
        "mode": "annotated_multimodal_v1",
        "rules_version": "qc_v2.0",
        "extractor_version": "fx_v1.3",
        "report_schema_version": "2",
        "mapping_version": "m1",
        "labels": [],
        "evidence": {"search_padding_us": n_padding_us},
        "time": {
            "streams": {"state": {"timestamp_column": "timestamp", "unit": "s",
                                  "clock_domain": "host_monotonic",
                                  "timestamp_kind": "recorded"}},
            "alignment": {"reference_stream": "state",
                          "transform": {"scale": 1.0, "offset_us": 0},
                          "max_error_us": 20000, "confirmed": True,
                          "source_ref": "robot02_v3"},
        },
        "layout": {
            "cameras": [{"role": "head",
                         "feature": "observation.images.head_0_rgb",
                         "required": True}],
            "arms": {
                "left": {"recorded": {"column": "observation.state",
                                      "indices": [0, 1],
                                      "joint_names": ["l1", "l2"]}},
                "right": {"recorded": {"column": "observation.state",
                                       "indices": [8, 9],
                                       "joint_names": ["r1", "r2"]}},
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
        "thresholds": js_thresholds,
        "training": {},
    }


def _state16(f_left: float = 1.0, f_right: float = 1.0,
             f_base: float = 0.0) -> list:
    """构造 16 维 state：关节取基准值，夹爪取给定值。"""
    v_state = [f_base] * 16
    v_state[7] = f_left
    v_state[15] = f_right
    return v_state


def _frames(v_states=None, n_count: int = 6) -> list:
    """构造逐帧数据；默认 6 帧递增的关节值。"""
    if v_states is None:
        v_states = [_state16(f_base=n_index * 0.1) for n_index in range(n_count)]
    return [{"timestamp": n_index * 0.1, "observation.state": list(v_state),
             "action": list(v_state)}
            for n_index, v_state in enumerate(v_states)]


def _times(v_frames) -> list:
    """按帧的时间戳生成微秒时间轴。"""
    return [int(round(float(js_row["timestamp"]) * 1_000_000.0))
            for js_row in v_frames]


def _event(str_event_id: str = "e1", n_start: int = 100_000,
           n_end: int = 200_000) -> dict:
    """构造一条已提交事件。"""
    return {"event_id": str_event_id, "label_id": k_event_label,
            "kind": "interval", "start_us": n_start, "end_us": n_end,
            "attrs": {"arm": "left"}}


def _episode(v_events=None, n_duration_us: int = 600_000,
             str_digest: str = k_config_digest,
             str_extractor: str = "fx_v1.3") -> dict:
    """构造逐集输入。"""
    return {
        "episode_index": 0,
        "duration_us": n_duration_us,
        "config_digest": str_digest,
        "extractor_version": str_extractor,
        "package_id": "pkg-1",
        "source_version": 3,
        "manifest_digest": k_manifest_digest,
        "annotation": {"episode": {"outcome": "success"}, "events": v_events or []},
    }


def _plan(v_items=None, n_episode: int = 0) -> dict:
    """构造两阶段输入计划。"""
    return {"episode_index": n_episode,
            "items": v_items if v_items is not None else [{
                "path": "data/chunk-000/file-000.parquet",
                "kind": "parquet", "feature": "", "range_us": None,
                "size": 10, "sha256": "d" * 64}],
            "insufficient": []}


def _parse(js_attachment: dict) -> dict:
    """解析附件文本。"""
    return json.loads(js_attachment["text"])


def _index_by_event(js_out: dict) -> dict:
    """按 event_id 索引 evidence_index。"""
    return {js_item["event_id"]: js_item for js_item in js_out["evidence_index"]}


def _candidate(n_index: int = 0) -> dict:
    """构造一条合法夹爪候选。"""
    return {"side": "left", "kind": "open",
            "range_us": [n_index * 1000, n_index * 1000 + 500],
            "from_value": 1.0, "to_value": 0.0}


# --------------------------------------------------------------- 事件证据

def test_event_window_padding_clamped_to_episode_bounds():
    """窗口按 padding 扩展并裁剪到集边界。"""
    v_frames = _frames(n_count=21)
    v_times = _times(v_frames)
    js_out = evidence.build_event_evidence(
        _episode([_event("a", 100_000, 200_000),
                  _event("b", 1_000_000, 1_100_000),
                  _event("c", 1_800_000, 1_900_000)], n_duration_us=2_000_000),
        _config(n_padding_us=500_000), v_frames, v_times, None, _plan())

    map_index = _index_by_event(js_out)
    assert map_index["a"]["range_us"] == [0, 700_000]
    assert map_index["b"]["range_us"] == [500_000, 1_600_000]
    assert map_index["c"]["range_us"] == [1_300_000, 2_000_000]


def test_event_streams_follow_config_columns_and_keep_gaps():
    """窗口内只取真实帧：左右臂/夹爪按配置列映射，缺口不插值。"""
    v_states = []
    for f_left, f_right, f_l1, f_l2, f_r1 in (
            (1.0, 0.25, 0.1, 0.2, 0.3),
            (0.8, 0.30, 0.2, 0.4, 0.4),
            (0.6, 0.35, 0.4, 0.8, 0.5),
            (0.4, 0.40, 0.5, 1.0, 0.6)):
        v_state = _state16(f_left, f_right)
        v_state[0], v_state[1] = f_l1, f_l2
        v_state[8] = f_r1
        v_states.append(v_state)
    v_frames = [{"timestamp": f_ts, "observation.state": list(v_state),
                 "action": list(v_state)}
                for f_ts, v_state in zip((0.0, 0.1, 0.3, 0.4), v_states)]
    v_times = [0, 100_000, 300_000, 400_000]  # 100ms→300ms 是真实缺口
    js_out = evidence.build_event_evidence(
        _episode([_event("e1", 100_000, 300_000)], n_duration_us=400_000),
        _config(n_padding_us=100_000), v_frames, v_times, None, _plan())

    js_content = _parse(js_out["attachments"][0])
    js_left = js_content["streams"]["arm/left"]
    assert js_left["joint_names"] == ["l1", "l2"]
    assert [js_sample["t_us"] for js_sample in js_left["samples"]] == \
        [0, 100_000, 300_000, 400_000]
    assert [js_sample["values"] for js_sample in js_left["samples"]] == \
        [[0.1, 0.2], [0.2, 0.4], [0.4, 0.8], [0.5, 1.0]]
    # 没有 200ms 的插值帧。
    assert all(js_sample["t_us"] != 200_000 for js_sample in js_left["samples"])
    js_right = js_content["streams"]["arm/right"]
    assert [js_sample["values"] for js_sample in js_right["samples"]] == \
        [[0.3, 0.0], [0.4, 0.0], [0.5, 0.0], [0.6, 0.0]]
    js_gripper_left = js_content["streams"]["gripper/left"]
    assert [js_sample["value"] for js_sample in js_gripper_left["samples"]] == \
        [1.0, 0.8, 0.6, 0.4]
    js_gripper_right = js_content["streams"]["gripper/right"]
    assert [js_sample["value"] for js_sample in js_gripper_right["samples"]] == \
        [0.25, 0.30, 0.35, 0.40]
    assert js_out["evidence_index"][0]["streams"] == [
        "arm/left", "arm/right", "gripper/left", "gripper/right"]


def test_event_streams_missing_mapping_keeps_empty_samples():
    """配置缺某侧映射：该流保留空 samples，不影响其他流。"""
    js_config = _config(n_padding_us=100_000)
    del js_config["layout"]["grippers"]["right"]
    v_frames = _frames(n_count=3)
    js_out = evidence.build_event_evidence(
        _episode([_event("e1", 0, 100_000)], n_duration_us=200_000),
        js_config, v_frames, _times(v_frames), None, _plan())
    js_content = _parse(js_out["attachments"][0])
    assert js_content["streams"]["gripper/right"] == {"samples": []}
    assert js_content["streams"]["gripper/left"]["samples"]
    # 索引登记全部四条流（空的也保留）：服务端要求 streams 非空，
    # 空样本本身表示该流没有取到证据。
    assert js_out["evidence_index"][0]["streams"] == [
        "arm/left", "arm/right", "gripper/left", "gripper/right"]


def test_event_source_refs_from_input_plan():
    """source_refs 取自计划的 parquet 条目；信息缺失时回落到任务来源。"""
    js_plan = _plan([{
        "path": "data/chunk-000/file-000.parquet", "kind": "parquet",
        "feature": "", "range_us": None,
        "package_id": "plan-pkg", "version": 7,
        "manifest_digest": "e" * 64}])
    js_out = evidence.build_event_evidence(
        _episode([_event("e1", 100_000, 200_000)]),
        _config(n_padding_us=100_000), _frames(),
        [0, 100_000, 200_000, 300_000, 400_000, 500_000], None, js_plan)
    js_ref = js_out["evidence_index"][0]["source_refs"][0]
    assert js_ref["package_id"] == "plan-pkg"
    assert js_ref["version"] == 7
    assert js_ref["path"] == "data/chunk-000/file-000.parquet"
    assert js_ref["manifest_digest"] == "e" * 64
    assert js_ref["range_us"] == [0, 300_000]

    js_out_no_plan = evidence.build_event_evidence(
        _episode([_event("e1", 100_000, 200_000)]), _config(), _frames(),
        [0, 100_000, 200_000, 300_000, 400_000, 500_000], None, {})
    assert js_out_no_plan["evidence_index"][0]["source_refs"] == []


def test_event_evidence_empty_events_is_legal():
    """空事件集：不产出附件与索引，也不报错。"""
    js_out = evidence.build_event_evidence(
        _episode([]), _config(), _frames(), _times(_frames()), None, _plan())
    assert js_out == {"attachments": [], "evidence_index": [], "total_bytes": 0,
                      "insufficient": []}


def test_evidence_id_stable_and_config_sensitive():
    """同一事件在同一配置下 ID 稳定；配置摘要或提取器版本变化即不同。"""
    v_frames = _frames()
    v_times = _times(v_frames)
    v_events = [_event("e1", 100_000, 200_000)]
    js_first = evidence.build_event_evidence(
        _episode(v_events), _config(), v_frames, v_times, None, _plan())
    js_second = evidence.build_event_evidence(
        _episode(v_events), _config(), v_frames, v_times, None, _plan())
    str_id = js_first["evidence_index"][0]["evidence_id"]
    assert str_id == js_second["evidence_index"][0]["evidence_id"]
    assert str_id.startswith("e-") and len(str_id) == 26

    js_other_config = evidence.build_event_evidence(
        _episode(v_events, str_digest="f" * 64), _config(), v_frames, v_times,
        None, _plan())
    assert js_other_config["evidence_index"][0]["evidence_id"] != str_id

    js_other_extractor = evidence.build_event_evidence(
        _episode(v_events, str_extractor="fx_v9.9"), _config(), v_frames,
        v_times, None, _plan())
    assert js_other_extractor["evidence_index"][0]["evidence_id"] != str_id


def test_event_evidence_limits(monkeypatch):
    """单文件 > 4 MiB 与合计 > 16 MiB 都失败，不截断、不抽样。"""
    assert evidence.k_max_file_bytes == 4 * 1024 * 1024
    assert evidence.k_max_evidence_total_bytes == 16 * 1024 * 1024
    v_frames = _frames(n_count=4)
    v_times = _times(v_frames)
    js_out = evidence.build_event_evidence(
        _episode([_event("e1", 0, 300_000)]), _config(n_padding_us=0),
        v_frames, v_times, None, _plan())
    n_size = js_out["attachments"][0]["size"]

    monkeypatch.setattr(evidence, "k_max_file_bytes", n_size - 1)
    with pytest.raises(ValueError, match="单文件上限"):
        evidence.build_event_evidence(
            _episode([_event("e1", 0, 300_000)]), _config(n_padding_us=0),
            v_frames, v_times, None, _plan())

    monkeypatch.setattr(evidence, "k_max_file_bytes", 4 * 1024 * 1024)
    monkeypatch.setattr(evidence, "k_max_evidence_total_bytes", n_size + 10)
    with pytest.raises(ValueError, match="合计"):
        evidence.build_event_evidence(
            _episode([_event("e1", 0, 100_000), _event("e2", 100_000, 200_000)]),
            _config(n_padding_us=0), v_frames, v_times, None, _plan())


@pytest.mark.parametrize("str_path", ["/etc/passwd", "../escape.json",
                                      "http://x/y.json", ""])
def test_attachment_path_must_be_package_relative(str_path):
    """附件路径拒绝绝对路径、`..`、URL 与空串。"""
    with pytest.raises(ValueError):
        evidence.safe_attachment_path(str_path)


def test_generated_attachment_paths_are_package_relative():
    """生成的证据/候选路径都在包内且不带 `..`。"""
    v_frames = _frames()
    v_times = _times(v_frames)
    js_out = evidence.build_event_evidence(
        _episode([_event("e1", 0, 100_000)]), _config(), v_frames, v_times,
        None, _plan())
    js_candidates = evidence.build_candidates(_episode(), _config(), [_candidate()])
    for js_attachment in js_out["attachments"] + js_candidates["attachments"]:
        str_path = js_attachment["path"]
        assert not str_path.startswith("/") and ".." not in str_path.split("/")
        assert evidence.safe_attachment_path(str_path) == str_path


# ------------------------------------------------------------------ 候选

def test_candidates_empty_still_writes_index():
    """0 条候选：仍写 index（count=0、parts=[]），candidates_ref 指向它。"""
    js_out = evidence.build_candidates(_episode(), _config(), [])
    assert js_out["candidates_ref"]["path"] == "qc/candidates/000000/index.json"
    assert js_out["candidates_ref"]["count"] == 0
    assert len(js_out["attachments"]) == 1
    js_index = _parse(js_out["attachments"][0])
    assert js_index["count"] == 0 and js_index["parts"] == []
    assert js_index["episode_index"] == 0
    assert js_index["config_digest"] == k_config_digest
    assert js_index["extractor_version"] == "fx_v1.3"
    assert js_out["total_bytes"] == js_out["attachments"][0]["size"]


def test_candidates_split_by_count_and_digests_match():
    """>500 条候选按条数分片；索引/分片摘要、大小与 count 自洽。"""
    v_candidates = [_candidate(n_index) for n_index in range(501)]
    js_out = evidence.build_candidates(_episode(), _config(), v_candidates)
    map_attachments = {js_attachment["path"]: js_attachment
                       for js_attachment in js_out["attachments"]}
    js_index = _parse(map_attachments["qc/candidates/000000/index.json"])
    assert js_index["count"] == 501
    assert [js_part["count"] for js_part in js_index["parts"]] == [500, 1]
    n_total = 0
    for js_part in js_index["parts"]:
        js_attachment = map_attachments[js_part["path"]]
        by_text = js_attachment["text"].encode("utf-8")
        assert js_part["sha256"] == hashlib.sha256(by_text).hexdigest()
        assert js_part["size"] == len(by_text)
        assert js_part["count"] == len(_parse(js_attachment)["candidates"])
        n_total += js_part["count"]
    assert n_total == 501
    js_ref = js_out["candidates_ref"]
    js_index_attachment = map_attachments[js_ref["path"]]
    assert js_ref["sha256"] == js_index_attachment["sha256"]
    assert js_ref["size"] == js_index_attachment["size"]


def test_candidates_split_by_part_bytes(monkeypatch):
    """按字节上限分片：单片不超过 1 MiB（测试缩小上限），候选不丢。"""
    monkeypatch.setattr(evidence, "k_candidates_part_max_bytes", 300)
    v_candidates = [_candidate(n_index) for n_index in range(8)]
    js_out = evidence.build_candidates(_episode(), _config(), v_candidates)
    map_attachments = {js_attachment["path"]: js_attachment
                       for js_attachment in js_out["attachments"]}
    js_index = _parse(map_attachments["qc/candidates/000000/index.json"])
    assert len(js_index["parts"]) >= 2
    n_total = 0
    for js_part in js_index["parts"]:
        assert js_part["size"] <= 300
        n_total += js_part["count"]
    assert n_total == 8
    assert js_index["count"] == 8


@pytest.mark.parametrize("js_bad", [
    {"side": "middle", "kind": "open", "range_us": [0, 1],
     "from_value": 1.0, "to_value": 0.0},
    {"side": "left", "kind": "", "range_us": [0, 1],
     "from_value": 1.0, "to_value": 0.0},
    {"side": "left", "kind": "open", "range_us": [1, 0],
     "from_value": 1.0, "to_value": 0.0},
    {"side": "left", "kind": "open", "range_us": [0, 1],
     "from_value": "x", "to_value": 0.0},
])
def test_candidates_reject_invalid_structure(js_bad):
    """候选结构非法：抛 ValueError，不写半份索引。"""
    with pytest.raises(ValueError):
        evidence.build_candidates(_episode(), _config(), [js_bad])


# ------------------------------------------------------- pipeline 与包级

def _pipeline_config() -> dict:
    """pipeline 用的配置：确认夹爪阈值，frame 用 16 维 state。"""
    return _config(n_padding_us=100_000)


def _pipeline_episode(v_events) -> dict:
    """pipeline 用的逐集输入（含配置摘要）。"""
    js_config = _pipeline_config()
    js_episode = _episode(v_events)
    js_episode["config_digest"] = config_digest(js_config)
    return js_episode, js_config


def _pipeline_params(js_config: dict) -> dict:
    """pipeline 用的任务参数。"""
    return {"quality_mode": "annotated_multimodal_v1",
            "quality_config": js_config,
            "quality_config_digest": config_digest(js_config),
            "config_contract_version": "1",
            "input_plan": _plan()}


def _pipeline_frames(n_count: int = 12) -> list:
    """pipeline 用的帧：夹爪在窗口中段从张开变为闭合，产生一条候选。"""
    v_frames = []
    for n_index in range(n_count):
        f_gripper = 1.0 if n_index < n_count // 2 else 0.0
        v_state = _state16(f_gripper, 0.0, f_base=n_index * 0.01)
        v_frames.append({"timestamp": n_index / 30.0,
                         "observation.state": v_state, "action": list(v_state)})
    return v_frames


def _run_v2_with_events(js_config, js_episode, v_frames):
    """直接调单集 v2 入口，返回报告。"""
    import test_mm_report as mm_report_helpers
    from qc.pipeline import run_episode_qc_v2_with_meta

    js_converter_report = mm_report_helpers._converter_report()
    js_profile = mm_report_helpers.build_robot_profile(
        "recorder-v0-force", js_converter_report)
    return run_episode_qc_v2_with_meta(
        js_episode, {}, mm_report_helpers.schema.default_template(), js_profile,
        {}, js_converter_report, v_frames,
        js_parameters=_pipeline_params(js_config))[0]


def test_pipeline_report_carries_evidence_and_candidates():
    """v2 报告带 evidence_index/candidates_ref 与内部附件，摘要一致。"""
    js_episode, js_config = _pipeline_episode(
        [_event("e1", 100_000, 300_000)])
    js_rep = _run_v2_with_events(js_config, js_episode, _pipeline_frames())

    assert len(js_rep["evidence_index"]) == 1
    js_index = js_rep["evidence_index"][0]
    assert js_index["event_id"] == "e1"
    assert js_index["config_digest"] == js_rep["configuration"]["config_digest"]
    assert js_index["range_us"] == [0, 400_000]
    assert js_index["source_refs"][0]["path"] == \
        "data/chunk-000/file-000.parquet"
    assert js_rep["candidates_ref"]["count"] >= 1
    assert js_rep["candidates_ref"]["path"] == \
        "qc/candidates/000000/index.json"
    # _attachments 是包级内部键，报告正文只留索引。
    v_attachments = js_rep["_attachments"]
    assert v_attachments
    map_attachments = {js_attachment["path"]: js_attachment
                       for js_attachment in v_attachments}
    js_evidence_attachment = map_attachments[js_index["path"]]
    assert js_index["sha256"] == js_evidence_attachment["sha256"]
    assert js_index["size"] == js_evidence_attachment["size"]
    js_candidates_attachment = map_attachments[js_rep["candidates_ref"]["path"]]
    assert js_rep["candidates_ref"]["sha256"] == \
        js_candidates_attachment["sha256"]
    assert js_rep["candidates_ref"]["size"] == js_candidates_attachment["size"]


def test_pipeline_evidence_uses_task_config_digest_when_input_lacks_it():
    """逐集输入没有 config_digest 时，证据从任务参数补冻结摘要，不写空串。"""
    js_episode, js_config = _pipeline_episode([_event("e1", 0, 100_000)])
    del js_episode["config_digest"]
    del js_episode["extractor_version"]
    js_rep = _run_v2_with_events(js_config, js_episode, _pipeline_frames())

    js_index = js_rep["evidence_index"][0]
    assert js_index["config_digest"] == config_digest(js_config)
    assert js_index["extractor_version"] == "fx_v1.3"


def test_pipeline_maps_build_errors_to_qcerror(monkeypatch):
    """builder 抛 ValueError：转成 QcError，不产出半份报告。"""
    js_episode, js_config = _pipeline_episode([_event("e1", 0, 100_000)])

    def _boom(*args, **kwargs):
        raise ValueError("窗口非法")

    monkeypatch.setattr(evidence, "build_event_evidence", _boom)
    with pytest.raises(QcError, match="证据附件不合法"):
        _run_v2_with_events(js_config, js_episode, _pipeline_frames())


def test_package_aggregates_attachments_without_internal_key(tmp_path):
    """包级：attachments 聚合到返回值，报告保留引用且不带 `_attachments`。"""
    import test_qc_package_schema2 as package_helpers

    path_root = tmp_path / "ds"
    js_converter_report = package_helpers._write_package(path_root)
    js_out = package_helpers._run(path_root, js_converter_report,
                                  package_helpers._params())

    assert "attachments" in js_out
    map_attachments = {js_attachment["path"]: js_attachment
                       for js_attachment in js_out["attachments"]}
    assert "qc/candidates/000000/index.json" in map_attachments
    js_rep = js_out["reports"][0]
    assert "_attachments" not in js_rep
    assert js_rep["evidence_index"] == []
    js_ref = js_rep["candidates_ref"]
    assert js_ref["path"] in map_attachments
    assert js_ref["sha256"] == map_attachments[js_ref["path"]]["sha256"]
    assert js_ref["size"] == map_attachments[js_ref["path"]]["size"]
    assert js_ref["count"] == 0


def _converter_params(js_config: dict) -> dict:
    """转换器调用参数：包级夹具的冻结任务字段 + 配置正文与输入计划。"""
    import test_qc_package_schema2 as package_helpers

    js_params = package_helpers._params()
    js_params["quality_config"] = js_config
    js_params["quality_config_digest"] = config_digest(js_config)
    js_params["config_contract_version"] = "1"
    js_params["input_plan"] = _plan()
    return js_params


def _write_package_with_event(path_root: Path):
    """写 schema=2 包级夹具并追加一条已提交事件。"""
    import test_qc_package_schema2 as package_helpers

    js_converter_report = package_helpers._write_package(path_root)
    path_annotation = path_root / package_helpers.k_annotation_path
    v_lines = [
        json.dumps({"schema_version": 2, "record": "event", "episode_index": 0,
                    "event_id": "e1", "kind": "interval",
                    "label_id": k_event_label, "start_us": 100_000,
                    "end_us": 300_000, "attrs": {"arm": "left"}}),
    ]
    path_annotation.write_text(path_annotation.read_text(encoding="utf-8")
                               + "\n".join(v_lines) + "\n", encoding="utf-8")
    return js_converter_report


def test_converter_writes_attachments_with_matching_digests(tmp_path):
    """转换器原样写出附件并登记条目；报告引用与文件摘要一致。"""
    from sp_worker.converters import LeRobotEventQcConverter

    path_in = tmp_path / "in"
    path_out = tmp_path / "out"
    _write_package_with_event(path_in)
    import test_qc_package_schema2 as package_helpers

    v_out = LeRobotEventQcConverter().convert(
        package_helpers._entries(), path_in, path_out,
        _converter_params(_pipeline_config()))

    map_entries = {js_entry["path"]: js_entry for js_entry in v_out}
    js_rep = json.loads((path_out / "qc/episodes/000000.json").read_text(
        encoding="utf-8"))
    assert js_rep["evidence_index"], js_rep.get("issues")
    for js_ref in js_rep["evidence_index"] + [js_rep["candidates_ref"]]:
        str_path = js_ref["path"]
        assert str_path in map_entries
        assert map_entries[str_path]["role"] == "auxiliary"
        assert map_entries[str_path]["source"] == "converted"
        by_body = (path_out / str_path).read_bytes()
        assert hashlib.sha256(by_body).hexdigest() == js_ref["sha256"]
        assert len(by_body) == js_ref["size"]


def test_converter_fails_when_referenced_attachment_missing(monkeypatch, tmp_path):
    """报告引用未写出的附件：ConverterError，不发布半包。"""
    from sp_worker import converters

    path_in = tmp_path / "in"
    path_out = tmp_path / "out"
    _write_package_with_event(path_in)

    def _fake_run_qc_package(*args, **kwargs):
        return {
            "index": {"schema_version": 2},
            "reports": [{
                "identity": {"episode_index": 0}, "issues": [],
                "evidence_index": [{"path": "qc/evidence/0/e-missing.json",
                                    "sha256": "a" * 64, "size": 1}],
            }],
            "episode_rows": [], "sampling_rows": [], "profile": {},
            "attachments": [],
        }

    monkeypatch.setattr("qc.pipeline.run_qc_package", _fake_run_qc_package)
    with pytest.raises(converters.ConverterError, match="附件未写出"):
        converters.LeRobotEventQcConverter().convert(
            package_entries(), path_in, path_out, _converter_params(_pipeline_config()))


def test_converter_fails_when_attachment_text_mismatches_digest(monkeypatch, tmp_path):
    """附件声明摘要与文本不符：程序错误，直接失败不发布。"""
    from sp_worker import converters

    path_in = tmp_path / "in"
    path_out = tmp_path / "out"
    _write_package_with_event(path_in)
    str_text = "{}\n"

    def _fake_run_qc_package(*args, **kwargs):
        return {
            "index": {"schema_version": 2},
            "reports": [{"identity": {"episode_index": 0}, "issues": [],
                         "evidence_index": []}],
            "episode_rows": [], "sampling_rows": [], "profile": {},
            "attachments": [{"path": "qc/evidence/0/e-bad.json",
                             "text": str_text, "sha256": "0" * 64,
                             "size": len(str_text.encode("utf-8"))}],
        }

    monkeypatch.setattr("qc.pipeline.run_qc_package", _fake_run_qc_package)
    with pytest.raises(converters.ConverterError, match="摘要不一致"):
        converters.LeRobotEventQcConverter().convert(
            package_entries(), path_in, path_out, _converter_params(_pipeline_config()))


def package_entries():
    """包级夹具的 Manifest 条目（避免重复导入私有常量）。"""
    import test_qc_package_schema2 as package_helpers

    return package_helpers._entries()


def test_pipeline_backfills_issue_evidence_ids():
    """问题定稿后按事件/窗口回填证据 ID，审核页可从问题定位证据。"""
    js_event = _event("e1", 100_000, 300_000)
    js_event["attrs"] = {}
    js_episode, js_config = _pipeline_episode([js_event])
    # 冻结标签要求手臂：缺 arm 产生带 event_id 的 MM-E01 问题，用于验证回填。
    js_config["labels"] = [{"label_id": k_event_label, "name": "抓取",
                            "event_kind": "interval",
                            "start_definition": "闭合开始",
                            "end_definition": "抬起结束",
                            "arm_requirement": "required",
                            "allowed_arms": ["left", "right"]}]
    js_episode["config_digest"] = config_digest(js_config)
    js_rep = _run_v2_with_events(js_config, js_episode, _pipeline_frames())
    assert js_rep["evidence_index"]
    str_evidence = js_rep["evidence_index"][0]["evidence_id"]
    v_event_issues = [js_issue for js_issue in js_rep["issues"]
                      if js_issue.get("event_id") == "e1"]
    assert v_event_issues
    assert str_evidence in v_event_issues[0].get("evidence_ids", [])
