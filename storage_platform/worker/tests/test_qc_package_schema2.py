"""包级质检的 schema=2 接线测试（新旧两条路径）。

覆盖：
- 任务带 `quality_mode`：索引与逐集报告同为 schema=2，identity/inputs/configuration
  非空且与任务冻结值或转换上下文同源；coverage 含时间轴与三类流；decision 与 issues
  自洽。
- 任务不带 `quality_mode`：仍写 schema=1，索引与报告的字段集合与旧输出一致。
- 缺 raw_digest / annotation_digest：明确失败，不伪造摘要。
- PASS（全部覆盖 completed/clear 且无问题）与 REJECT（MM-T01 时间轴硬损坏）各一例。
- 转换器按参数里的模式把整条链路接到 schema=2。
- 模式与报告格式在昂贵读帧之前定稿：显式 schema 只准 1/2，新版模式只准 2（缺 schema
  的兼容任务不降级成 1），未知模式失败，旧任务（无 quality_mode）缺 schema 按 1 走。
- `execution.converter_version` 只取 QC 转换器自身版本，缺失留空串，不回落上游版本。
"""

from __future__ import annotations

import hashlib
import json
import sys
from pathlib import Path

import pytest

k_repo_root = Path(__file__).resolve().parents[2]
for str_path in (str(k_repo_root / "python"), str(k_repo_root / "worker")):
    if str_path not in sys.path:
        sys.path.insert(0, str_path)

from qc.config_contract import config_digest
from qc.pipeline import QcError, run_qc_package
from qc.report.json_report import (k_qc_index_schema_version,
                                   k_qc_index_schema_version_v2)

k_annotation_digest = "a" * 64
k_raw_digest = "r" * 64
k_lerobot_digest = "l" * 64
k_derived_digest = "d" * 64
k_config_digest = "c" * 64
k_annotation_path = "annotations/lerobot_events/v2/episode-000000.jsonl"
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
k_schema2_index_fields = (
    "mode",
    "identity",
    "inputs",
    "configuration",
    "execution",
    "coverage",
    "decision",
    "issues",
    "evidence_index",
    "limitations",
    "training_blockers",
)
k_schema1_index_keys = {
    "schema_version", "source", "ontology_version", "binding_digest",
    "template_versions", "qc_rule_version", "extractor_version",
    "robot_profile_version", "calibration_version", "worker", "episodes",
    "robot_profile_digest", "effective_config",
}
k_schema1_report_keys = {
    "schema_version", "episode_index", "annotation_digest", "decision", "priority",
    "scores", "events", "issues", "_s_event", "_reasons", "_hints",
}


# ---------------------------------------------------------------- fixtures

def _state16(n_left_gripper=1.0, n_right_gripper=1.0):
    """构造 16 维 state：左右臂关节全 0，夹爪分别取给定值。"""
    v_state = [0.0] * 16
    v_state[7] = n_left_gripper
    v_state[15] = n_right_gripper
    return v_state


def _write_package(path_root: Path, v_ts=None):
    """在 `path_root` 写最小 LeRobot v3 包、标注 JSONL 与转换报告。

    Args:
        path_root: 输入包根目录。
        v_ts: 逐帧时间戳（秒）；None 用 30fps 均匀网格。

    Returns:
        转换报告对象；与写进 `conversion/report.json` 的内容一致。

    Note:
        转换报告登记三路相机与特征表，包级 QC 据此把相机覆盖记为已完成；
        不登记时相机只能记 insufficient，无法构造 PASS。
    """
    pandas = pytest.importorskip("pandas")
    if v_ts is None:
        v_ts = [n_index / 30.0 for n_index in range(30)]
    (path_root / "meta/episodes/chunk-000").mkdir(parents=True)
    (path_root / "data/chunk-000").mkdir(parents=True)
    (path_root / "meta/info.json").write_text(
        json.dumps({"codebase_version": "v3.0", "fps": 30}), encoding="utf-8")
    js_report = {
        "converter": {"name": "hdf5_lerobot", "version": "test-converter"},
        "provenance": {
            "hdf5_digest": "h" * 64,
            "lerobot_digest": k_lerobot_digest,
            "recorder_profile": "recorder-v0-force",
            "fps": 30.0,
            "camera_features": dict(k_camera_features),
            "features": {str_feature: {"dtype": "video"}
                         for str_feature in k_camera_features.values()},
        },
    }
    (path_root / "conversion").mkdir(parents=True)
    (path_root / "conversion/report.json").write_text(
        json.dumps(js_report), encoding="utf-8")
    pandas.DataFrame([{"episode_index": 0, "length": len(v_ts),
                       "dataset_from_index": 0, "dataset_to_index": len(v_ts),
                       "data/chunk_index": 0, "data/file_index": 0}]).to_parquet(
        path_root / "meta/episodes/chunk-000/file-000.parquet")
    v_rows = []
    for n_index, f_ts in enumerate(v_ts):
        v_state = _state16(1.0 if n_index < 5 else 0.4)
        v_rows.append({"index": n_index, "frame_index": n_index, "episode_index": 0,
                       "timestamp": f_ts, "observation.state": v_state,
                       "action": v_state})
    pandas.DataFrame(v_rows).to_parquet(path_root / "data/chunk-000/file-000.parquet")
    (path_root / "annotations/lerobot_events/v2").mkdir(parents=True)
    v_lines = [json.dumps({"schema_version": 2, "record": "episode",
                           "episode_index": 0, "outcome": "success",
                           "instruction": {"text": "plug"}})]
    (path_root / k_annotation_path).write_text("\n".join(v_lines) + "\n",
                                               encoding="utf-8")
    return js_report


def _entries():
    """输入版本清单条目：raw / 辅助 / 标注，标注条目带提交摘要。"""
    return [
        {"path": "meta/info.json", "role": "raw", "blob_id": "blob-info"},
        {"path": "data/chunk-000/file-000.parquet", "role": "raw",
         "blob_id": "blob-data"},
        {"path": "conversion/report.json", "role": "auxiliary", "blob_id": "blob-report"},
        {"path": k_annotation_path, "role": "annotation", "blob_id": "blob-ann",
         "sha256": k_annotation_digest},
    ]


def _params(b_mm=True):
    """构造任务参数；新版模式附加 runner 注入的顶层冻结字段。"""
    js_params = {
        "bindings": {"bindings": []},
        "qc_config_version": "quality_workflow_defaults_v1",
        "robot_profile_version": "robot02_v3",
        "template_versions": {"pick_place_single_arm": "tpl_v1"},
        "episodes": [0],
        "workflow_round": 1,
        "annotation_digest": k_annotation_digest,
        "submission_id": "sub-1",
        "qc_rule_version": "qc_v2.0",
        "extractor_version": "fx_v1.3",
        "ontology_version": "event_v2.0",
        "source_package_id": "pkg-1",
        "source_version": 3,
        "manifest_digest": "m" * 64,
        "derived_version": 3,
        "derived_digest": k_derived_digest,
        "raw_digest": k_raw_digest,
        # 模板不要求必需事件：本组夹具没有事件，仍能覆盖 PASS 路径。
        "template": {"template": "pick_place_single_arm",
                     "template_version": "tpl_v1", "required": [],
                     "optional": [], "allowed_transitions": {},
                     "max_attempts": {}, "exclusive_scope": "per_arm"},
    }
    if b_mm:
        js_params.update({
            "quality_mode": "annotated_multimodal_v1",
            "quality_config_id": "cfg-1",
            "quality_config_digest": k_config_digest,
            "quality_report_schema_version": "2",
            "quality_generation": 1,
            "quality_attempt": 1,
            "project_id": "proj-1",
            "task_id": "task-1",
            "worker_version": "0.1.0",
        })
    return js_params


def _run(path_root: Path, js_report, js_params, v_entries=None):
    """按任务参数里的冻结模式跑整包 QC。

    Note:
        不显式传 `str_quality_mode`：任务顶层字段由 runner 并入参数，转换器再把它交给
        管线；这里按同一路径验证参数驱动的模式选择。
    """
    return run_qc_package(
        path_root, "", v_entries if v_entries is not None else _entries(),
        js_params, js_report)


def _coverage_map(js_report):
    """把覆盖项按 (stream, rule) 索引。"""
    return {(js_item["stream"], js_item["rule"]): js_item
            for js_item in js_report["coverage"]}


def _raw_mapping_digest(v_entries):
    """按服务端口径重算 raw 条目 path→blob_id 映射摘要。"""
    js_raw = {str(js_entry["path"]): str(js_entry["blob_id"])
              for js_entry in v_entries if js_entry.get("role") == "raw"}
    str_canonical = json.dumps(js_raw, ensure_ascii=False, sort_keys=True,
                               separators=(",", ":"))
    return hashlib.sha256(str_canonical.encode("utf-8")).hexdigest()


# ------------------------------------------------- schema=2：PASS 与字段契约

def test_package_schema2_pass_index_and_report(tmp_path, monkeypatch):
    """PASS：索引与报告同为 schema=2，身份/输入/覆盖/判定自洽。

    Note:
        本夹具没有视频计划与已确认阈值；规则模块的真实输出是 unknown/insufficient。
        这里把它们替换成“无发现”，只验证 schema=2 的 PASS 聚合与索引/报告一致性。
    """
    from qc import pipeline as pipeline_mod

    def _clear(*_args, **_kwargs):
        return {"issues": [], "coverage": [], "candidates": [], "stats": {}}

    monkeypatch.setattr(pipeline_mod.mm_camera, "check_cameras", _clear)
    monkeypatch.setattr(pipeline_mod.mm_joint_rules, "check_joint_rules", _clear)
    monkeypatch.setattr(pipeline_mod.mm_gripper_rules, "check_gripper_rules", _clear)
    path_root = tmp_path / "ds"
    js_report = _write_package(path_root)
    js_out = _run(path_root, js_report, _params_with_full_config())
    js_index = js_out["index"]
    js_rep = js_out["reports"][0]

    assert js_index["schema_version"] == k_qc_index_schema_version_v2 == 2
    assert js_rep["schema_version"] == 2
    assert js_index["mode"] == js_rep["mode"] == "annotated_multimodal_v1"

    # 旧读取方仍按原键读取 source/版本与 episodes 行。
    for str_key in k_schema1_index_keys - {"schema_version"}:
        assert str_key in js_index, str_key
    assert js_index["source"]["package_id"] == "pkg-1"
    assert js_index["source"]["version"] == 3
    assert js_index["source"]["manifest_digest"] == "m" * 64
    js_row = js_index["episodes"][0]
    assert js_row["episode_index"] == 0
    assert js_row["decision"] == js_rep["decision"] == "PASS"
    assert js_row["annotation_digest"] == k_annotation_digest
    assert js_row["priority"] in ("P0", "P1", "P2")
    assert js_row["outcome"] == "success"

    # identity：服务端逐项核验的八项都非空。
    for str_field in ("project_id", "package_id", "episode_index", "submission_id",
                      "round", "generation", "attempt", "task_id"):
        assert js_rep["identity"][str_field] not in ("", None), str_field
        assert js_index["identity"][str_field] == js_rep["identity"][str_field]
    assert js_index["identity"]["episode_indices"] == [0]

    # inputs：三组版本与摘要非空，且与任务冻结值/转换报告同源。
    for str_group in ("raw", "derived", "annotation"):
        assert js_rep["inputs"][str_group]["version"] not in ("", None), str_group
        assert js_rep["inputs"][str_group]["digest"] not in ("", None), str_group
    assert js_rep["inputs"]["raw"] == {"version": 3, "digest": k_raw_digest}
    assert js_rep["inputs"]["derived"]["version"] == 3
    # 派生摘要取任务冻结的清单摘要，不取转换报告 provenance 的内容摘要。
    assert js_rep["inputs"]["derived"]["digest"] == k_derived_digest
    assert js_rep["inputs"]["derived"]["digest"] != k_lerobot_digest
    assert js_rep["inputs"]["annotation"] == {"version": 3,
                                              "digest": k_annotation_digest}
    assert js_index["inputs"] == js_rep["inputs"]

    # configuration：任务冻结的配置引用 + 本 Worker 实际执行的规则版本。
    assert js_index["configuration"]["config_id"] == "cfg-1"
    assert js_index["configuration"]["config_digest"] == \
        config_digest(_full_v1_config())
    assert js_rep["configuration"]["mode"] == "annotated_multimodal_v1"
    assert js_rep["configuration"]["qc_rule_version"] == "qc_v2.0"
    assert js_rep["configuration"]["extractor_version"] == "fx_v1.3"

    # execution：报告与索引都写 completed；converter_version 只认 QC 自身版本，
    # 未传入时留空串，既不取上游转换报告里的版本，也不编造默认值。
    assert js_index["execution"] == {
        "status": "completed", "worker_version": "0.1.0",
        "converter_version": ""}
    assert js_rep["execution"] == js_index["execution"]

    # coverage：时间轴两条 + 关节/夹爪 J01/G01，且全部 completed/clear。
    map_cov = _coverage_map(js_rep)
    for str_side in ("left", "right"):
        assert (f"arm/{str_side}", "MM-J01") in map_cov
        assert (f"gripper/{str_side}", "MM-G01") in map_cov
    for str_rule in ("MM-T01", "MM-T02"):
        assert ("time_axis", str_rule) in map_cov, str_rule
    # 不再有 MM-I02 声明覆盖（相机规则覆盖被夹具清空）。
    assert not any(str_rule == "MM-I02" for _js_stream, str_rule in map_cov)
    assert all(js_item["execution"] == "completed" and js_item["result"] == "clear"
               for js_item in js_rep["coverage"])
    assert js_rep["issues"] == []
    assert js_rep["training_blockers"] == []

    # 包级 coverage 是逐集逐流行，stream/rule 与报告一致。
    assert len(js_index["coverage"]) == len(js_rep["coverage"])
    assert {(js_item["stream"], js_item["rule"])
            for js_item in js_index["coverage"]} == set(map_cov)
    assert all(js_item["episode_index"] == 0 for js_item in js_index["coverage"])
    assert js_index["issues"] == []
    assert js_index["limitations"]
    assert js_index["evidence_index"] == []
    js_summary = js_index["issue_summaries"]
    assert len(js_summary) == 1
    assert js_summary[0]["count"] == 0
    assert js_summary[0]["must_handle_count"] == 0
    assert js_summary[0]["counts"] == {
        "version": 1, "review_rows": 0, "must_handle_rows": 0,
        "detail_rows": 0}


def test_package_derived_digest_absent_stays_empty_not_provenance(tmp_path):
    """任务没有冻结派生摘要/清单摘要：报告与索引留空，绝不拿内容摘要顶替。"""
    path_root = tmp_path / "ds-no-derived-digest"
    js_report = _write_package(path_root)
    js_params = _params_with_full_config()
    js_params.pop("derived_digest")
    js_params.pop("manifest_digest")
    js_out = _run(path_root, js_report, js_params)
    js_expect = {"version": 3, "digest": ""}
    assert js_out["reports"][0]["inputs"]["derived"] == js_expect
    assert js_out["index"]["inputs"]["derived"] == js_expect
    assert js_expect["digest"] != k_lerobot_digest


def test_package_derived_manifest_fallback_only_for_same_bound_version(tmp_path):
    """缺冻结摘要时，只有派生/源版本同一才用该版本 manifest_digest。"""
    path_root = tmp_path / "ds-derived-manifest-fallback"
    js_report = _write_package(path_root)

    js_params = _params_with_full_config()
    js_params.pop("derived_digest")
    js_out = _run(path_root, js_report, js_params)
    assert js_out["reports"][0]["inputs"]["derived"] == {
        "version": 3, "digest": "m" * 64}
    assert js_out["index"]["inputs"]["derived"]["digest"] == "m" * 64

    js_params = _params_with_full_config()
    js_params.pop("derived_digest")
    js_params["derived_version"] = 2
    js_out = _run(path_root, js_report, js_params)
    assert js_out["reports"][0]["inputs"]["derived"] == {
        "version": 2, "digest": ""}
    assert js_out["index"]["inputs"]["derived"]["digest"] == ""


def test_v2_inputs_prefers_frozen_parameters_over_provenance_content():
    """直接 v2 调用：任务冻结 derived_digest 优先于转换报告内容摘要。"""
    from qc.pipeline import _v2_inputs

    js_episode = {"source_version": 3, "annotation_version": 3,
                  "raw_digest": k_raw_digest,
                  "annotation_digest": k_annotation_digest}
    js_report = {"provenance": {"lerobot_digest": k_lerobot_digest}}
    js_inputs = _v2_inputs(js_episode, js_report, {
        "derived_version": 2, "derived_digest": k_derived_digest})
    assert js_inputs["derived"] == {"version": 2, "digest": k_derived_digest}
    assert js_inputs["derived"]["digest"] != k_lerobot_digest

    js_inputs = _v2_inputs(js_episode, js_report, {})
    assert js_inputs["derived"] == {"version": 3, "digest": ""}


def test_package_schema2_reject_on_time_axis_hard_violation(tmp_path):
    """REJECT：时间戳倒退由 MM-T01 定位，报告与索引都必须带正式问题。"""
    v_ts = [n_index / 30.0 for n_index in range(30)]
    v_ts[10] = v_ts[9] - 0.01
    path_root = tmp_path / "ds-bad-time"
    js_report = _write_package(path_root, v_ts=v_ts)
    js_out = _run(path_root, js_report, _params())
    js_rep = js_out["reports"][0]
    map_cov = _coverage_map(js_rep)

    assert js_rep["decision"] == "REJECT"
    assert js_out["index"]["decision"] == "REJECT"
    assert js_rep["issues"], "REJECT 报告必须有正式问题依据"
    assert any(js_issue["rule"] == "MM-T01" for js_issue in js_rep["issues"])
    assert map_cov[("time_axis", "MM-T01")]["result"] == "finding"
    assert js_rep["execution"]["status"] == "completed"
    # 包级索引只保留逐集计数与 issues_ref，不再汇总完整问题。
    assert js_out["index"]["issues"] == []
    js_summary = js_out["index"]["issue_summaries"]
    assert js_summary and js_summary[0]["episode_index"] == 0
    assert js_summary[0]["count"] >= 1
    assert js_summary[0]["must_handle_count"] >= 1
    assert js_summary[0]["counts"] == {
        "version": 1,
        "review_rows": len(js_rep["issues"]),
        "must_handle_rows": sum(1 for js_issue in js_rep["issues"]
                                if js_issue.get("must_handle", True)),
        "detail_rows": js_summary[0]["count"]}
    assert js_summary[0]["issues_ref"] is None


def test_package_schema2_raw_digest_from_conversion_context(tmp_path):
    """任务没给 raw_digest 时按清单条目重算，不用空串或占位值。"""
    path_root = tmp_path / "ds-no-task-digest"
    js_report = _write_package(path_root)
    js_params = _params()
    js_params.pop("raw_digest")
    js_out = _run(path_root, js_report, js_params)

    str_expect = _raw_mapping_digest(_entries())
    assert js_out["reports"][0]["inputs"]["raw"]["digest"] == str_expect
    assert js_out["index"]["source"]["raw_digest"] == str_expect
    assert js_out["index"]["inputs"]["raw"]["digest"] == str_expect


# ------------------------------------------------------- schema=2：缺摘要失败

def test_package_schema2_missing_annotation_digest_fails(tmp_path):
    """任务没有 annotation_digest：明确失败，不用条目摘要冒充提交摘要。"""
    path_root = tmp_path / "ds-no-ann-digest"
    js_report = _write_package(path_root)
    js_params = _params()
    js_params.pop("annotation_digest")
    with pytest.raises(QcError) as exc_info:
        _run(path_root, js_report, js_params)
    assert "annotation_digest" in str(exc_info.value)


def test_package_schema2_missing_raw_digest_fails(tmp_path):
    """任务与转换上下文都取不到 raw_digest：失败而不是编造摘要。"""
    path_root = tmp_path / "ds-no-raw-digest"
    js_report = _write_package(path_root)
    js_params = _params()
    js_params.pop("raw_digest")
    # 清单里没有带 blob_id 的 raw 条目：无法按服务端口径重算原始映射摘要。
    v_entries = [
        {"path": "meta/info.json", "role": "raw"},
        {"path": "conversion/report.json", "role": "auxiliary", "blob_id": "blob-report"},
        {"path": k_annotation_path, "role": "annotation", "blob_id": "blob-ann",
         "sha256": k_annotation_digest},
    ]
    with pytest.raises(QcError) as exc_info:
        _run(path_root, js_report, js_params, v_entries=v_entries)
    assert "原始输入摘要" in str(exc_info.value)


def test_package_schema2_entry_digest_mismatch_fails(tmp_path):
    """清单条目标注摘要与任务提交摘要不一致：读到的不是本次提交的标注。"""
    path_root = tmp_path / "ds-ann-mismatch"
    js_report = _write_package(path_root)
    v_entries = _entries()
    v_entries[-1]["sha256"] = "b" * 64
    with pytest.raises(QcError) as exc_info:
        _run(path_root, js_report, _params(), v_entries=v_entries)
    assert "标注条目摘要" in str(exc_info.value)


def test_package_schema2_rejects_unknown_mode(tmp_path):
    """未知模式不能当作 schema=1 静默放行，也不能产出半份 schema=2 产物。"""
    path_root = tmp_path / "ds-unknown-mode"
    js_report = _write_package(path_root)
    with pytest.raises(QcError) as exc_info:
        run_qc_package(path_root, "", _entries(), _params(), js_report,
                       str_quality_mode="legacy_v1")
    assert "不支持的新版质检模式" in str(exc_info.value)


# ------------------------------------- 模式与格式版本：读帧之前 failfast

def _frozen_mm_params(**kwargs):
    """新版任务参数：身份、输入摘要与冻结配置齐全，可走到读帧之后。"""
    js_params = _params_with_full_config()
    js_params.pop("episodes", None)
    js_params.update(kwargs)
    return js_params


@pytest.fixture()
def _unread_frames(monkeypatch):
    """把输入层替换成失败桩，证明失败发生在任何帧读取之前。

    Note:
        只桩住 `qc.pipeline.loader` 上的五个入口：任一被调用即让用例失败，
        因此用例断言的是“在昂贵读取之前已失败”，不是“之后恰好也失败”。
    """
    from qc import pipeline as pipeline_mod

    def _boom(*_args, **_kwargs):
        raise AssertionError("不应在模式/格式定稿之前读帧或列目录")

    for str_name in ("load_info", "read_episode_meta", "find_annotation_entries",
                     "load_episode_annotations", "iter_episode_frames"):
        monkeypatch.setattr(pipeline_mod.loader, str_name, _boom)


@pytest.mark.parametrize("v_schema", ["1", "3", "0", "2.0", "two", True])
def test_package_mm_schema_only_two(tmp_path, _unread_frames, v_schema):
    """annotated_multimodal_v1 显式 schema 只准 2：1/3/0/浮点/字符串/布尔都在读帧前失败。"""
    path_root = tmp_path / "ds-mm-bad-schema"
    js_params = _frozen_mm_params(quality_report_schema_version=v_schema)
    with pytest.raises(QcError, match="报告格式版本"):
        run_qc_package(path_root, "", _entries(), js_params, {})


def test_package_mm_missing_schema_continues_as_two(tmp_path, monkeypatch):
    """annotated_multimodal_v1 缺 schema：存量兼容任务按 2 继续，不先默认 1 再拒。

    Note:
        输入层用桩取代 parquet（无 pandas 也可跑）：本用例只验证格式版本定稿与产物版本，
        不关心帧内容。
    """
    from qc import pipeline as pipeline_mod

    _stub_legacy_loader(monkeypatch, pipeline_mod)
    path_root = tmp_path / "ds-mm-compat"
    js_report = {"provenance": {"hdf5_digest": "h" * 64, "lerobot_digest": k_lerobot_digest,
                                "recorder_profile": "recorder-v0-force"}}
    js_params = _frozen_mm_params()
    js_params.pop("quality_report_schema_version")
    js_out = run_qc_package(path_root, "", _entries(), js_params, js_report)
    assert js_out["index"]["schema_version"] == k_qc_index_schema_version_v2 == 2
    assert js_out["reports"][0]["schema_version"] == 2
    assert "quality_report_schema_version" not in js_params


def test_package_mm_empty_schema_value_also_continues_as_two(tmp_path):
    """空串与缺失同义：新版模式同样按 2 继续。"""
    from qc import pipeline as pipeline_mod

    assert pipeline_mod._quality_schema_of(
        {"quality_report_schema_version": ""}, "annotated_multimodal_v1") == "2"
    assert pipeline_mod._quality_schema_of({}, "annotated_multimodal_v1") == "2"
    assert pipeline_mod._quality_schema_of(
        {"quality_report_schema_version": "2"}, "annotated_multimodal_v1") == "2"


def test_package_unknown_mode_field_fails_before_reading_frames(tmp_path, _unread_frames):
    """模式来自任务参数时同样在读帧前失败：未知模式不静默按 schema=1 执行。"""
    path_root = tmp_path / "ds-bad-mode"
    js_params = _frozen_mm_params(quality_mode="legacy_v1")
    with pytest.raises(QcError, match="不支持的新版质检模式"):
        run_qc_package(path_root, "", _entries(), js_params, {})


def _stub_legacy_loader(monkeypatch, pipeline_mod) -> None:
    """用内存帧取代 parquet 输入层：只验证模式/格式定稿与产物版本。"""

    loader = pipeline_mod.loader
    monkeypatch.setattr(loader, "load_info", lambda *_a, **_k: {})
    monkeypatch.setattr(loader, "read_episode_meta",
                        lambda *_a, **_k: {0: {"length": 2}})
    monkeypatch.setattr(loader, "find_annotation_entries",
                        lambda *_a, **_k: {0: {"path": k_annotation_path,
                                               "role": "annotation",
                                               "sha256": k_annotation_digest}})
    monkeypatch.setattr(loader, "load_episode_annotations",
                        lambda *_a, **_k: {"episode": {"outcome": "success"},
                                           "events": []})

    def _frames(*_args, **_kwargs):
        v_state = [0.0] * 16
        yield 0, [
            {"index": n_index, "frame_index": n_index, "episode_index": 0,
             "timestamp": n_index / 30.0, "observation.state": list(v_state),
             "action": list(v_state)}
            for n_index in range(2)]

    monkeypatch.setattr(loader, "iter_episode_frames", _frames)


def test_package_legacy_mode_missing_schema_defaults_to_one(tmp_path, monkeypatch):
    """旧任务（无 quality_mode）缺 schema 走 1：索引与报告都是 schema=1。"""
    from qc import pipeline as pipeline_mod

    _stub_legacy_loader(monkeypatch, pipeline_mod)
    path_root = tmp_path / "ds-legacy-fake"
    js_params = {"bindings": {"bindings": []}, "episodes": [0],
                 "qc_config_version": "quality_workflow_defaults_v1",
                 "robot_profile_version": "robot02_v3",
                 "template_versions": {"pick_place_single_arm": "tpl_v1"},
                 "source_package_id": "pkg-1", "source_version": 3}
    js_out = run_qc_package(path_root, "", _entries(), js_params,
                            {"provenance": {"recorder_profile": "recorder-v0-force"}})

    assert js_out["index"]["schema_version"] == k_qc_index_schema_version == 1
    assert js_out["reports"][0]["schema_version"] == 1
    assert "quality_mode" not in js_params


def test_package_legacy_mode_explicit_schema_values():
    """旧任务显式 1/2 照实采用；其它值与布尔一律失败，不产出第三个版本。"""
    from qc import pipeline as pipeline_mod

    # 旧流程：缺省 1、显式 1 通过；显式 2/3/布尔一律失败，不冒充 schema=2 正文。
    assert pipeline_mod._quality_schema_of({}, "") == "1"
    assert pipeline_mod._quality_schema_of(
        {"quality_report_schema_version": "1"}, "") == "1"
    for v_bad in ("2", "3", True, "two", 2.0):
        with pytest.raises(QcError, match="报告格式版本"):
            pipeline_mod._quality_schema_of(
                {"quality_report_schema_version": v_bad}, "")
    # 新版模式：缺省 2（兼容任务）、显式 2 通过、显式 1/3 失败。
    assert pipeline_mod._quality_schema_of({}, "annotated_multimodal_v1") == "2"
    assert pipeline_mod._quality_schema_of(
        {"quality_report_schema_version": "2"}, "annotated_multimodal_v1") == "2"
    for v_bad in ("1", "3", True):
        with pytest.raises(QcError, match="报告格式版本"):
            pipeline_mod._quality_schema_of(
                {"quality_report_schema_version": v_bad}, "annotated_multimodal_v1")


# ------------------------------------- 配置契约 v1：摘要校验与报告配置版本


def _full_v1_config():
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
                                  "expected_rate_hz": 30.0}},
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


def _params_with_full_config():
    """新版任务参数 + 合法冻结配置正文与摘要。"""
    return _params_with_config(_full_v1_config())


def _params_with_config(js_config):
    """在新版任务参数上附加冻结配置正文与真实摘要。"""
    js_params = _params()
    js_params["quality_config"] = js_config
    js_params["quality_config_digest"] = config_digest(js_config)
    return js_params


def _limitation_codes(js_body):
    """取报告或索引 limitations 的 code 列表。"""
    return [js_item.get("code") for js_item in js_body.get("limitations") or ()]


def test_package_schema2_verified_config_records_contract_version(tmp_path):
    """正文与摘要一致：报告与索引的 configuration 记录契约版本 1。"""
    path_root = tmp_path / "ds"
    js_report = _write_package(path_root)
    js_config = {"config_contract_version": "1",
                 "mode": "annotated_multimodal_v1"}
    js_out = _run(path_root, js_report, _params_with_config(js_config))
    js_rep = js_out["reports"][0]
    js_index = js_out["index"]

    assert js_rep["configuration"]["config_contract_version"] == "1"
    assert js_index["configuration"]["config_contract_version"] == "1"
    assert "config_body_missing" not in _limitation_codes(js_rep)
    assert "config_body_missing" not in _limitation_codes(js_index)
    assert js_rep["configuration"]["config_digest"] == config_digest(js_config)


def test_package_schema2_legacy_task_reports_contract_zero(tmp_path):
    """任务没有冻结正文：按契约 0 执行，报告与索引都标明正文缺失。"""
    path_root = tmp_path / "ds"
    js_report = _write_package(path_root)
    js_out = _run(path_root, js_report, _params())
    js_rep = js_out["reports"][0]
    js_index = js_out["index"]

    assert js_rep["configuration"]["config_contract_version"] == "0"
    assert js_index["configuration"]["config_contract_version"] == "0"
    assert "config_body_missing" in _limitation_codes(js_rep)
    assert "config_body_missing" in _limitation_codes(js_index)


def test_package_schema2_config_digest_mismatch_fails(tmp_path):
    """冻结正文摘要不符：包级质检在写产物前失败，不回退默认配置。"""
    path_root = tmp_path / "ds"
    js_report = _write_package(path_root)
    js_params = _params_with_config({"config_contract_version": "1"})
    js_params["quality_config_digest"] = "f" * 64

    with pytest.raises(QcError, match="quality_config 摘要不符"):
        _run(path_root, js_report, js_params)


def test_package_schema2_config_over_size_fails(tmp_path):
    """正文超过 128 KiB：按摘要校验失败处理，任务失败。"""
    from qc import config_contract as cc

    path_root = tmp_path / "ds"
    js_report = _write_package(path_root)
    js_base = {"config_contract_version": "1", "pad": ""}
    n_pad = cc.k_config_size_limit_bytes - cc.config_size_bytes(js_base) + 1
    js_params = _params_with_config(
        {"config_contract_version": "1", "pad": "x" * n_pad})

    with pytest.raises(QcError, match="quality_config 摘要不符"):
        _run(path_root, js_report, js_params)


def test_package_schema2_gripper_source_follows_provenance(tmp_path):
    """夹爪来源只取转换报告 provenance，左 feedback / 右侧未知。"""
    path_root = tmp_path / "ds"
    js_report = _write_package(path_root)
    js_report["provenance"]["gripper_feedback_source"] = {"left": "feedback"}
    js_out = _run(path_root, js_report, _params_with_full_config())
    map_cov = _coverage_map(js_out["reports"][0])

    assert "来源：feedback" in map_cov[("gripper/left", "MM-G01")]["reason"]
    assert "来源：unknown" in map_cov[("gripper/right", "MM-G01")]["reason"]


# ------------------------------------- converter 版本：只认 QC 自身版本

def test_package_report_converter_version_is_qc_own_not_upstream(tmp_path):
    """报告与索引的 converter_version 取 QC 转换器自身版本，不等上游转换器版本。"""
    path_root = tmp_path / "ds-qc-version"
    js_report = _write_package(path_root)
    assert js_report["converter"]["version"] == "test-converter"
    js_out = run_qc_package(
        path_root, "", _entries(), _params_with_config({"config_contract_version": "1"}),
        js_report, str_converter_version="qc-own-7.1")
    map_cov = _coverage_map(js_out["reports"][0])

    assert js_out["reports"][0]["execution"]["converter_version"] == "qc-own-7.1"
    assert js_out["index"]["execution"]["converter_version"] == "qc-own-7.1"
    assert "test-converter" != js_out["reports"][0]["execution"]["converter_version"]
    # 上游版本仍随 provenance 携带，只是不作为 QC 的执行身份。
    assert map_cov


def test_package_converter_version_missing_stays_empty(tmp_path):
    """未给出 QC 转换器版本：留空串表示未知，不回落到上游 converter.version。"""
    path_root = tmp_path / "ds-no-qc-version"
    js_report = _write_package(path_root)
    js_out = run_qc_package(
        path_root, "", _entries(), _params_with_config({"config_contract_version": "1"}),
        js_report)
    js_rep = js_out["reports"][0]

    assert js_rep["execution"]["converter_version"] == ""
    assert js_out["index"]["execution"]["converter_version"] == ""
    assert js_rep["execution"]["converter_version"] != js_report["converter"]["version"]
