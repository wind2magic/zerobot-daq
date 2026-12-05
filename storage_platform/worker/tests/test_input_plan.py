"""两阶段输入规划（V2）的单元与集成测试。

覆盖：
- `plan_inputs`：目标集 data parquet、逐路相机视频段与 range、共享 MP4、无配置与
  缺清单条目时的 insufficient。
- `initial_input_paths` 只含元数据/目标标注/转换报告；`select_required_inputs` 旧行为不变。
- `validate_plan`：集号、路径（绝对/`..`/URL/未登记）、大小与摘要、kind、feature、
  range、重复路径、条数与字节预算。
- `plan_limits` 的默认值与非法环境变量。
- `converter_child` 的 plan 模式分发与结果文件。
- `run_planner_in_subprocess` 的真实隔离子进程。
- Runner 端到端：新任务只下载 phase-A + 计划路径，计划写入执行参数；非法计划与
  超预算都按任务失败处理。
"""

from __future__ import annotations

import hashlib
import importlib.util
import json
import sys
from pathlib import Path

import pytest

k_repo_root = Path(__file__).resolve().parents[2]
for str_path in (str(k_repo_root / "python"), str(k_repo_root / "worker")):
    if str_path not in sys.path:
        sys.path.insert(0, str_path)

from sp_worker import input_plan
from sp_worker.converters import (ConverterError, LeRobotEventQcConverter,
                                  select_required_inputs)
from sp_worker.input_plan import InputPlanError, plan_limits, planned_entries, validate_plan

k_feature_head = "observation.images.head_0_rgb"
k_feature_left = "observation.images.left_wrist_0_rgb"
k_feature_right = "observation.images.right_wrist_0_rgb"
k_features = (k_feature_head, k_feature_left, k_feature_right)
k_episode_meta = "meta/episodes/chunk-000/file-000.parquet"
k_data_0 = "data/chunk-000/file-000.parquet"
k_data_1 = "data/chunk-000/file-001.parquet"
k_annotation_0 = "annotations/lerobot_events/v2/episode-000000.jsonl"
k_annotation_1 = "annotations/lerobot_events/v2/episode-000001.jsonl"
k_report = "conversion/report.json"
k_video_0_prefix = "videos/{feature}/chunk-000/file-000.mp4"
k_video_1_prefix = "videos/{feature}/chunk-000/file-001.mp4"


def _video_path(str_feature: str, n_file: int) -> str:
    return f"videos/{str_feature}/chunk-000/file-{n_file:03d}.mp4"


def _quality_config():
    """冻结配置的最小布局：三路相机与各自的视频特征。"""
    return {
        "config_contract_version": "1",
        "mode": "annotated_multimodal_v1",
        "rules_version": "qc_v2.0",
        "extractor_version": "fx_v1.3",
        "report_schema_version": "2",
        "mapping_version": "m1",
        "labels": [],
        "layout": {"cameras": [
            {"role": "head", "feature": k_feature_head, "required": True},
            {"role": "left_wrist", "feature": k_feature_left, "required": True},
            {"role": "right_wrist", "feature": k_feature_right, "required": True},
        ]},
    }


def _feature_dir(str_feature: str, b_legacy_head: bool) -> str:
    """相机的视频目录名：默认用完整特征键，可切换到旧式裸相机键。"""
    if b_legacy_head and str_feature == k_feature_head:
        return str_feature[len("observation.images."):]
    return str_feature


def _build_dataset(path_root: Path, b_legacy_head: bool = False) -> None:
    """写合成 LeRobot v3 目录：两集元数据、data/videos 占位文件与标注。

    Args:
        path_root: 数据集根目录（即转换器的输入根）。
        b_legacy_head: True 时 head 相机用旧式裸相机键目录（`videos/head_0_rgb/`）。

    Note:
        head 相机两集共用 `file-000.mp4`（真实 v3 的共享 MP4），range 各按本集记录；
        left/right 第二集用 `file-001.mp4`，用于验证只下载目标集文件。
    """
    pandas = pytest.importorskip("pandas")
    (path_root / "meta/episodes/chunk-000").mkdir(parents=True)
    (path_root / "meta/info.json").write_text(json.dumps({
        "codebase_version": "v3.0", "fps": 30.0,
        "features": {**{str_feature: {"dtype": "video", "shape": [30, 48, 64, 3]}
                        for str_feature in k_features},
                     "observation.state": {"dtype": "float32", "shape": [16]},
                     "action": {"dtype": "float32", "shape": [16]}},
    }), encoding="utf-8")
    (path_root / k_annotation_0).parent.mkdir(parents=True)
    for str_rel, str_body in ((k_annotation_0, "episode-0\n"), (k_annotation_1, "episode-1\n"),
                              (k_report, "{}\n")):
        path_file = path_root / str_rel
        path_file.parent.mkdir(parents=True, exist_ok=True)
        path_file.write_text(str_body, encoding="utf-8")
    v_rows = []
    for n_episode, n_data_file, head_range in ((0, 0, (0.0, 1.0)), (1, 1, (1.0, 2.0))):
        js_row = {"episode_index": n_episode, "length": 30,
                  "data/chunk_index": 0, "data/file_index": n_data_file}
        for str_feature in k_features:
            if str_feature == k_feature_head:
                n_video_file, d_from, d_to = 0, head_range[0], head_range[1]
            else:
                n_video_file = n_episode
                d_from, d_to = (1.5, 2.5) if n_episode == 0 else (0.0, 1.0)
            str_dir = _feature_dir(str_feature, b_legacy_head)
            js_row[f"videos/{str_dir}/chunk_index"] = 0
            js_row[f"videos/{str_dir}/file_index"] = n_video_file
            js_row[f"videos/{str_dir}/from_timestamp"] = d_from
            js_row[f"videos/{str_dir}/to_timestamp"] = d_to
        v_rows.append(js_row)
    pandas.DataFrame(v_rows).to_parquet(path_root / k_episode_meta)
    v_placeholders = [k_data_0, k_data_1]
    for str_feature in k_features:
        str_dir = _feature_dir(str_feature, b_legacy_head)
        v_placeholders.append(f"videos/{str_dir}/chunk-000/file-000.mp4")
        if str_feature != k_feature_head:
            v_placeholders.append(f"videos/{str_dir}/chunk-000/file-001.mp4")
    for str_rel in v_placeholders:
        path_file = path_root / str_rel
        path_file.parent.mkdir(parents=True, exist_ok=True)
        path_file.write_bytes(f"payload:{str_rel}".encode("utf-8"))


def _entries(path_root: Path):
    """把目录里的文件转成带 size/sha256 的 Manifest 条目。"""
    v_entries = []
    for path_file in sorted(path_root.rglob("*")):
        if not path_file.is_file():
            continue
        str_rel = path_file.relative_to(path_root).as_posix()
        by_body = path_file.read_bytes()
        str_role = "raw"
        if str_rel.startswith("annotations/"):
            str_role = "annotation"
        elif str_rel == k_report:
            str_role = "auxiliary"
        v_entries.append({
            "path": str_rel, "role": str_role,
            "blob_id": hashlib.sha256(str_rel.encode()).hexdigest()[:32],
            "size": len(by_body),
            "sha256": hashlib.sha256(by_body).hexdigest(),
        })
    return v_entries


def _build(tmp_path: Path):
    """构造数据集目录与 Manifest 条目。"""
    path_root = tmp_path / "ds"
    _build_dataset(path_root)
    return path_root, _entries(path_root)


def _plan(path_root: Path, v_entries, js_overrides=None):
    """用冻结配置对目标集 0 规划，返回计划。"""
    js_parameters = {"episodes": [0], "quality_config": _quality_config()}
    js_parameters.update(js_overrides or {})
    return LeRobotEventQcConverter().plan_inputs(v_entries, js_parameters, path_root)


def _copy(js_value):
    """深拷贝 JSON 结构，避免测试间互相修改。"""
    return json.loads(json.dumps(js_value))


def _valid_limits():
    return {"max_items": 64, "max_bytes": 1 << 30, "timeout_seconds": 120.0}


# ------------------------------------------------------------- plan_inputs

def test_plan_inputs_targets_data_and_camera_segments(tmp_path):
    """目标集的 data 与三路相机视频段都按元数据定位，range 为微秒解码窗口。"""
    path_root, v_entries = _build(tmp_path)
    js_plan = _plan(path_root, v_entries)

    assert js_plan["episode_index"] == 0
    assert js_plan["insufficient"] == []
    map_items = {js_item["path"]: js_item for js_item in js_plan["items"]}
    assert set(map_items) == {k_data_0, *(_video_path(f, 0) for f in k_features)}

    js_data = map_items[k_data_0]
    assert js_data["kind"] == "parquet"
    assert js_data["feature"] == ""
    assert js_data["range_us"] is None
    assert js_data["size"] > 0 and len(js_data["sha256"]) == 64

    map_expected = {
        k_feature_head: [0, 1_000_000],
        k_feature_left: [1_500_000, 2_500_000],
        k_feature_right: [1_500_000, 2_500_000],
    }
    for str_feature, v_range in map_expected.items():
        js_item = map_items[_video_path(str_feature, 0)]
        assert js_item["kind"] == "video"
        assert js_item["feature"] == str_feature
        assert js_item["range_us"] == v_range
    # 只规划目标集：第二集独有的 file-001 不在计划里。
    assert not any("/file-001." in str_path for str_path in map_items)


def test_plan_inputs_shared_mp4_appears_once(tmp_path):
    """共享 MP4 按路径只出现一次，range 随目标集变化。"""
    path_root, v_entries = _build(tmp_path)
    v_entries_1 = _copy(v_entries)

    js_plan_0 = _plan(path_root, v_entries)
    js_plan_1 = LeRobotEventQcConverter().plan_inputs(
        v_entries_1, {"episodes": [1], "quality_config": _quality_config()}, path_root)

    v_head_0 = [i for i in js_plan_0["items"] if i["path"] == _video_path(k_feature_head, 0)]
    v_head_1 = [i for i in js_plan_1["items"] if i["path"] == _video_path(k_feature_head, 0)]
    assert len(v_head_0) == 1 and len(v_head_1) == 1
    assert v_head_0[0]["range_us"] == [0, 1_000_000]
    assert v_head_1[0]["range_us"] == [1_000_000, 2_000_000]
    # 目标集 1 的 data 与左右相机换了分片文件。
    map_items_1 = {i["path"]: i for i in js_plan_1["items"]}
    assert k_data_1 in map_items_1
    assert _video_path(k_feature_left, 1) in map_items_1


def test_plan_inputs_supports_legacy_video_directory(tmp_path):
    """旧式视频目录（裸相机键）按 episodes 元数据列兼容解析。"""
    path_root = tmp_path / "ds-legacy"
    _build_dataset(path_root, b_legacy_head=True)
    js_plan = _plan(path_root, _entries(path_root))
    str_legacy = "videos/head_0_rgb/chunk-000/file-000.mp4"
    map_items = {js_item["path"]: js_item for js_item in js_plan["items"]}
    assert str_legacy in map_items
    assert map_items[str_legacy]["feature"] == k_feature_head
    assert map_items[str_legacy]["range_us"] == [0, 1_000_000]


def test_plan_inputs_without_config_marks_cameras_insufficient(tmp_path):
    """无冻结配置（旧契约 0）：只规划 data，逐路相机记 config_body_missing。"""
    path_root, v_entries = _build(tmp_path)
    js_plan = LeRobotEventQcConverter().plan_inputs(
        v_entries, {"episodes": [0]}, path_root)

    assert [js_item["path"] for js_item in js_plan["items"]] == [k_data_0]
    v_insufficient = js_plan["insufficient"]
    assert {js_item["code"] for js_item in v_insufficient} == {"config_body_missing"}
    assert {js_item["stream"] for js_item in v_insufficient} == {
        f"cameras/{str_feature}" for str_feature in k_features}


def test_plan_inputs_missing_manifest_entry_is_insufficient(tmp_path):
    """某路相机视频不在 Manifest：该流 insufficient，其他流继续规划。"""
    path_root, v_entries = _build(tmp_path)
    str_missing = _video_path(k_feature_left, 0)
    v_entries = [js_entry for js_entry in v_entries
                 if js_entry["path"] != str_missing]
    js_plan = _plan(path_root, v_entries)

    map_items = {js_item["path"]: js_item for js_item in js_plan["items"]}
    assert str_missing not in map_items
    assert k_data_0 in map_items
    assert _video_path(k_feature_head, 0) in map_items
    v_left = [js_item for js_item in js_plan["insufficient"]
              if js_item["stream"] == f"cameras/{k_feature_left}"]
    assert v_left and v_left[0]["code"] == "manifest_entry_missing"


def test_plan_inputs_entry_without_digest_is_insufficient(tmp_path):
    """Manifest 条目缺 size/sha256：不编造摘要，该流 insufficient。"""
    path_root, v_entries = _build(tmp_path)
    str_video = _video_path(k_feature_head, 0)
    v_entries = [_copy(js_entry) for js_entry in v_entries]
    for js_entry in v_entries:
        if js_entry["path"] == str_video:
            js_entry.pop("size")
            js_entry.pop("sha256")
    js_plan = _plan(path_root, v_entries)
    assert str_video not in {js_item["path"] for js_item in js_plan["items"]}
    assert any(js_item["code"] == "manifest_metadata_missing"
               for js_item in js_plan["insufficient"])


def test_plan_inputs_requires_single_target_episode(tmp_path):
    """目标集不是恰好一个：规划器直接失败，不做多集猜测。"""
    path_root, v_entries = _build(tmp_path)
    with pytest.raises(ConverterError) as exc_info:
        LeRobotEventQcConverter().plan_inputs(
            v_entries, {"episodes": [0, 1], "quality_config": _quality_config()},
            path_root)
    assert "唯一目标 episode" in str(exc_info.value)


# -------------------------------------------------- phase-A 与旧下载行为

def test_initial_input_paths_excludes_data_and_videos(tmp_path):
    """phase-A 只含 meta/**、目标标注与转换报告，不含 data/**、videos/**。"""
    _, v_entries = _build(tmp_path)
    v_paths = LeRobotEventQcConverter().initial_input_paths(v_entries, {"episodes": [0]})

    assert "meta/info.json" in v_paths
    assert k_episode_meta in v_paths
    assert k_annotation_0 in v_paths
    assert k_report in v_paths
    assert k_annotation_1 not in v_paths  # 只下载目标集标注
    assert not any(str_path.startswith(("data/", "videos/")) for str_path in v_paths)


def test_select_required_inputs_still_covers_data_and_videos(tmp_path):
    """旧任务路径不变：select_required_inputs 仍选中 data/** 与 videos/**。"""
    _, v_entries = _build(tmp_path)
    v_paths = select_required_inputs(v_entries, {})
    assert any(str_path.startswith("data/") for str_path in v_paths)
    assert any(str_path.startswith("videos/") for str_path in v_paths)
    assert "meta/info.json" in v_paths


def test_planner_parameters_drop_execution_only_fields():
    """规划参数不带审核快照等只给执行阶段用的大字段。"""
    from sp_worker.runner import planner_parameters

    js_params = {
        "episodes": [0], "quality_config": _quality_config(),
        "review_snapshots": {"0": [{"review_seq": 1}]},
        "review_snapshot_errors": {"1": "timeout"},
        "annotator_by_episode": {"0": "u1"},
    }
    js_out = planner_parameters(js_params)
    assert js_out["episodes"] == [0]
    assert js_out["quality_config"] == _quality_config()
    for str_key in ("review_snapshots", "review_snapshot_errors",
                    "annotator_by_episode"):
        assert str_key not in js_out


# ---------------------------------------------------------- validate_plan

def test_validate_plan_accepts_planner_output(tmp_path):
    """规划器产出的合法计划通过校验，并能映射回 Manifest 条目。"""
    path_root, v_entries = _build(tmp_path)
    js_plan = _plan(path_root, v_entries)
    validate_plan(v_entries, js_plan, 0, _quality_config(), _valid_limits())
    v_planned = planned_entries(v_entries, js_plan)
    assert {js_entry["path"] for js_entry in v_planned} == {
        js_item["path"] for js_item in js_plan["items"]}


def test_validate_plan_rejects_episode_mismatch(tmp_path):
    path_root, v_entries = _build(tmp_path)
    js_plan = _copy(_plan(path_root, v_entries))
    js_plan["episode_index"] = 1
    with pytest.raises(InputPlanError, match="目标集"):
        validate_plan(v_entries, js_plan, 0, _quality_config(), _valid_limits())


@pytest.mark.parametrize("str_path", [
    "/etc/passwd", "data/../secret.parquet", "https://example.com/a.mp4",
    "data/chunk-999/file-999.parquet",
], ids=["absolute", "dotdot", "url", "unregistered"])
def test_validate_plan_rejects_bad_paths(tmp_path, str_path):
    path_root, v_entries = _build(tmp_path)
    js_plan = _copy(_plan(path_root, v_entries))
    js_plan["items"][0]["path"] = str_path
    with pytest.raises(InputPlanError):
        validate_plan(v_entries, js_plan, 0, _quality_config(), _valid_limits())


@pytest.mark.parametrize("str_field,n_value,str_match", [
    ("size", -1, "size"),
    ("sha256", "0" * 64, "sha256"),
    ("kind", "audio", "kind"),
], ids=["size", "sha", "kind"])
def test_validate_plan_rejects_bad_item_metadata(tmp_path, str_field, n_value, str_match):
    path_root, v_entries = _build(tmp_path)
    js_plan = _copy(_plan(path_root, v_entries))
    js_plan["items"][0][str_field] = n_value
    with pytest.raises(InputPlanError, match=str_match):
        validate_plan(v_entries, js_plan, 0, _quality_config(), _valid_limits())


def test_validate_plan_rejects_size_mismatch(tmp_path):
    path_root, v_entries = _build(tmp_path)
    js_plan = _copy(_plan(path_root, v_entries))
    js_plan["items"][0]["size"] = int(js_plan["items"][0]["size"]) + 1
    with pytest.raises(InputPlanError, match="大小"):
        validate_plan(v_entries, js_plan, 0, _quality_config(), _valid_limits())


def test_validate_plan_rejects_video_feature_not_in_config(tmp_path):
    path_root, v_entries = _build(tmp_path)
    js_plan = _copy(_plan(path_root, v_entries))
    for js_item in js_plan["items"]:
        if js_item["kind"] == "video":
            js_item["feature"] = "observation.images.unknown_0_rgb"
            break
    with pytest.raises(InputPlanError, match="feature"):
        validate_plan(v_entries, js_plan, 0, _quality_config(), _valid_limits())
    # 配置缺失（旧契约 0）时同样不允许任何视频条目。
    with pytest.raises(InputPlanError, match="feature"):
        validate_plan(v_entries, _plan(path_root, v_entries), 0, {}, _valid_limits())


@pytest.mark.parametrize("v_range,str_match", [
    (None, "range_us"),
    ([10, 10], "range_us"),
    ([-1, 10], "range_us"),
], ids=["missing", "empty", "negative"])
def test_validate_plan_rejects_bad_video_range(tmp_path, v_range, str_match):
    path_root, v_entries = _build(tmp_path)
    js_plan = _copy(_plan(path_root, v_entries))
    for js_item in js_plan["items"]:
        if js_item["kind"] == "video":
            js_item["range_us"] = v_range
            break
    with pytest.raises(InputPlanError, match=str_match):
        validate_plan(v_entries, js_plan, 0, _quality_config(), _valid_limits())


def test_validate_plan_rejects_range_on_parquet(tmp_path):
    path_root, v_entries = _build(tmp_path)
    js_plan = _copy(_plan(path_root, v_entries))
    js_plan["items"][0]["range_us"] = [0, 1]
    with pytest.raises(InputPlanError, match="range_us"):
        validate_plan(v_entries, js_plan, 0, _quality_config(), _valid_limits())


def test_validate_plan_rejects_duplicate_paths(tmp_path):
    path_root, v_entries = _build(tmp_path)
    js_plan = _copy(_plan(path_root, v_entries))
    js_plan["items"].append(_copy(js_plan["items"][0]))
    with pytest.raises(InputPlanError, match="重复"):
        validate_plan(v_entries, js_plan, 0, _quality_config(), _valid_limits())


def test_validate_plan_rejects_item_budget(tmp_path):
    path_root, v_entries = _build(tmp_path)
    js_plan = _plan(path_root, v_entries)
    with pytest.raises(InputPlanError, match="条目数"):
        validate_plan(v_entries, js_plan, 0, _quality_config(),
                      {"max_items": 2, "max_bytes": 1 << 30})


def test_validate_plan_rejects_byte_budget(tmp_path):
    path_root, v_entries = _build(tmp_path)
    js_plan = _plan(path_root, v_entries)
    with pytest.raises(InputPlanError, match="字节"):
        validate_plan(v_entries, js_plan, 0, _quality_config(),
                      {"max_items": 64, "max_bytes": 1})


def test_validate_plan_rejects_malformed_insufficient(tmp_path):
    path_root, v_entries = _build(tmp_path)
    js_plan = _copy(_plan(path_root, v_entries))
    js_plan["insufficient"] = [{"stream": "cameras/x"}]
    with pytest.raises(InputPlanError, match="insufficient"):
        validate_plan(v_entries, js_plan, 0, _quality_config(), _valid_limits())


# ------------------------------------------------------------- 限额配置

def test_plan_limits_defaults_and_override():
    """默认值与显式环境变量覆盖；非法值失败而不是回落到默认值。"""
    assert plan_limits({}) == {
        "max_items": input_plan.k_default_max_plan_items,
        "max_bytes": input_plan.k_default_max_download_bytes,
        "timeout_seconds": input_plan.k_default_plan_timeout_seconds,
    }
    js_limits = plan_limits({
        input_plan.k_env_max_plan_items: "8",
        input_plan.k_env_max_download_bytes: "1024",
        input_plan.k_env_plan_timeout_seconds: "3.5",
    })
    assert js_limits == {"max_items": 8, "max_bytes": 1024, "timeout_seconds": 3.5}


@pytest.mark.parametrize("str_name,str_value", [
    (input_plan.k_env_max_plan_items, "0"),
    (input_plan.k_env_max_plan_items, "abc"),
    (input_plan.k_env_max_download_bytes, "-5"),
    (input_plan.k_env_plan_timeout_seconds, "0"),
])
def test_plan_limits_rejects_invalid_values(str_name, str_value):
    with pytest.raises(InputPlanError, match=str_name):
        plan_limits({str_name: str_value})


# ------------------------------------------------- converter_child 分发

def test_converter_child_plan_mode_writes_plan(monkeypatch, tmp_path):
    """plan 模式的参数/结果文件分离，结果写 `{"ok": true, "plan": ...}`。"""
    from sp_worker import converter_child
    from sp_worker.converters import Converter, _REGISTRY

    class _ChildPlanStub(Converter):
        name = "child-plan-stub"
        version = "0"

        def plan_inputs(self, v_entries, js_parameters, path_input_dir):
            return {"episode_index": 0, "items": [], "insufficient": []}

    _REGISTRY[_ChildPlanStub.name] = _ChildPlanStub()
    monkeypatch.setattr(converter_child, "setup_filesystem_sandbox",
                        lambda *args, **kwargs: None)
    monkeypatch.setattr(converter_child, "redirect_caches", lambda path_work: None)
    try:
        path_work = tmp_path / "work"
        path_plan = path_work / "plan"
        path_plan.mkdir(parents=True)
        path_arguments = path_plan / "arguments.json"
        path_result = path_plan / "result.json"
        path_arguments.write_text(json.dumps({
            "mode": "plan", "converter": _ChildPlanStub.name, "spec": None,
            "entries": [], "input_dir": str(path_work / "input"), "parameters": {},
        }), encoding="utf-8")
        n_rc = converter_child.main(
            [str(path_work), str(path_arguments), str(path_result)])
        js_result = json.loads(path_result.read_text(encoding="utf-8"))
        assert n_rc == 0
        assert js_result["ok"] is True
        assert js_result["plan"] == {"episode_index": 0, "items": [], "insufficient": []}
    finally:
        _REGISTRY.pop(_ChildPlanStub.name, None)


def test_converter_child_rejects_unknown_mode_and_escaping_paths(monkeypatch, tmp_path):
    from sp_worker import converter_child
    from sp_worker.converters import Converter, _REGISTRY

    class _ChildModeStub(Converter):
        name = "child-mode-stub"
        version = "0"

    _REGISTRY[_ChildModeStub.name] = _ChildModeStub()
    monkeypatch.setattr(converter_child, "setup_filesystem_sandbox",
                        lambda *args, **kwargs: None)
    monkeypatch.setattr(converter_child, "redirect_caches", lambda path_work: None)
    try:
        path_work = tmp_path / "work"
        path_work.mkdir()
        path_arguments = path_work / "arguments.json"
        path_result = path_work / "result.json"
        path_arguments.write_text(json.dumps({
            "mode": "bogus", "converter": _ChildModeStub.name, "spec": None,
            "entries": [], "input_dir": str(path_work / "input"), "parameters": {},
        }), encoding="utf-8")
        assert converter_child.main(
            [str(path_work), str(path_arguments), str(path_result)]) == 1
        js_result = json.loads(path_result.read_text(encoding="utf-8"))
        assert js_result["ok"] is False and "未知子进程模式" in js_result["error"]

        # 参数/结果文件越出工作目录：用法错误，不读也不写。
        assert converter_child.main([
            str(path_work), str(tmp_path / "outside.json"), str(path_result)]) == 2
    finally:
        _REGISTRY.pop(_ChildModeStub.name, None)


# --------------------------------------------- 真实隔离子进程的规划入口

def test_run_planner_in_subprocess_returns_plan(tmp_path):
    """隔离规划子进程返回计划，参数/结果落在 plan/ 子目录且不与转换文件冲突。"""
    from sp_worker import sandbox

    path_work = tmp_path / "work"
    path_input = path_work / "input"
    _build_dataset(path_input)
    v_entries = _entries(path_input)
    try:
        sandbox.harden_parent_process()
    except sandbox.WorkerSandboxError as exc:
        pytest.skip(f"父进程保护不可用：{exc}")
    try:
        js_plan = sandbox.run_planner_in_subprocess(
            "lerobot-event-qc", v_entries, path_input,
            {"episodes": [0], "quality_config": _quality_config()},
            path_work, d_timeout_seconds=120.0)
    except (sandbox.WorkerSandboxError, FileNotFoundError) as exc:
        pytest.skip(f"隔离子进程不可用：{exc}")

    assert js_plan["episode_index"] == 0
    assert {js_item["path"] for js_item in js_plan["items"]} == {
        k_data_0, *(_video_path(str_feature, 0) for str_feature in k_features)}
    path_plan = path_work / sandbox.k_plan_dirname
    assert (path_plan / sandbox.k_arguments_filename).is_file()
    assert (path_plan / sandbox.k_result_filename).is_file()
    # 规划不写转换用的顶层参数/结果文件，转换阶段不会读到旧计划。
    assert not (path_work / sandbox.k_arguments_filename).exists()
    assert not (path_work / sandbox.k_result_filename).exists()


# ---------------------------------------------------------- Runner 集成

k_project = "p" * 32
k_token = "test-token"


def _load_stub_converter():
    """按文件加载桩转换器类，供父进程注册与子进程按 spec 重建。"""
    path_stub = Path(__file__).parent / "fixtures" / "plan_stub_converter.py"
    spec = importlib.util.spec_from_file_location("plan_stub_converter", path_stub)
    module = importlib.util.module_from_spec(spec)
    # 登记到 sys.modules：converter_spec 通过 sys.modules[cls.__module__].__file__
    # 找模块文件，不登记会让子进程拿不到可加载的插件路径。
    sys.modules["plan_stub_converter"] = module
    spec.loader.exec_module(module)
    return module.PlanStubConverter


@pytest.fixture()
def plan_client(fake_server, tmp_path):
    from sp_client.client import StorageClient

    with StorageClient(fake_server.endpoint, k_token, str_project=k_project,
                       path_state_dir=str(tmp_path / "state")) as client:
        yield client


def _publish_dataset(fake_server, client, path_root: Path):
    """把合成数据集按目录内容发布成一个可转换的输入版本。"""
    from sp_client.manifest import build_manifest

    v_entries = []
    for path_file in sorted(path_root.rglob("*")):
        if not path_file.is_file():
            continue
        str_rel = path_file.relative_to(path_root).as_posix()
        str_blob_id = hashlib.sha256(str_rel.encode()).hexdigest()[:32]
        fake_server.state.blobs[str_blob_id] = path_file.read_bytes()
        str_role = "raw"
        if str_rel.startswith("annotations/"):
            str_role = "annotation"
        elif str_rel == k_report:
            str_role = "auxiliary"
        v_entries.append({"path": str_rel, "role": str_role, "blob_id": str_blob_id})
    pkg = client.create_package()
    ver = client.create_version(pkg.str_package_id, 0)
    res = client.set_manifest(pkg.str_package_id, ver.n_version, build_manifest(v_entries))
    client.publish_version(pkg.str_package_id, ver.n_version, res.str_manifest_digest)
    return pkg.str_package_id, ver.n_version


def _plan_task(fake_server, str_pkg, n_ver, js_parameters=None):
    """建任务并模拟服务端领取，返回任务对象（已带顶层冻结字段）。"""
    str_task = fake_server.state.add_task(
        "plan-stub", str_pkg, n_ver, js_parameters or {"episodes": [0]})
    fake_server.state.set_task_state(str_task, "RUNNING")
    with fake_server.state.mtx:
        fake_server.state.conversions[str_task]["worker_id"] = "w-test"
    js_task = fake_server.state.get_task(str_task)
    js_task["quality_mode"] = "annotated_multimodal_v1"
    js_task["quality_config"] = _quality_config()
    return str_task, js_task


def test_runner_downloads_only_phase_a_and_plan_paths(fake_server, plan_client,
                                                     monkeypatch, tmp_path):
    """新任务只下载 phase-A + 计划条目；计划随参数进入执行阶段。"""
    from sp_client.client import StorageClient
    from sp_worker.converters import _REGISTRY
    from sp_worker.runner import WorkerRunner

    PlanStubConverter = _load_stub_converter()
    _REGISTRY[PlanStubConverter.name] = PlanStubConverter()
    try:
        path_root = tmp_path / "ds"
        _build_dataset(path_root)
        str_pkg, n_ver = _publish_dataset(fake_server, plan_client, path_root)
        str_task, js_task = _plan_task(fake_server, str_pkg, n_ver)

        v_downloaded = []
        fn_original = StorageClient.download_blob

        def _capture(self, str_blob_id, path_local, **kwargs):
            v_downloaded.append(Path(path_local))
            return fn_original(self, str_blob_id, path_local, **kwargs)

        monkeypatch.setattr(StorageClient, "download_blob", _capture)
        runner = WorkerRunner(fake_server.endpoint, k_token, k_project,
                              str_worker_id="w-test", n_poll_seconds=0.2)
        runner._process(js_task)

        js_final = fake_server.state.get_task(str_task)
        assert js_final["state"] == "SUCCEEDED", js_final
        v_rel = sorted(str(path_file).split("/input/", 1)[-1]
                       for path_file in v_downloaded)
        v_expected = sorted([
            "meta/info.json", k_episode_meta, k_annotation_0, k_report,
            k_data_0, _video_path(k_feature_head, 0),
        ])
        assert v_rel == v_expected, v_rel
        assert k_data_1 not in v_rel
        assert _video_path(k_feature_left, 0) not in v_rel

        # 计划写入执行参数，且执行阶段看到的输入文件与下载清单一致。
        js_ver = plan_client.get_version(js_final["result_package_id"],
                                         js_final["result_version"])
        map_entries = {js_entry["path"]: js_entry
                       for js_entry in js_ver.opt_manifest["entries"]}
        js_seen = json.loads(fake_server.state.blobs[
            map_entries["qc/seen.json"]["blob_id"]].decode("utf-8"))
        assert sorted(js_seen["paths"]) == v_rel
        assert js_seen["input_plan"]["episode_index"] == 0
        assert {js_item["path"] for js_item in js_seen["input_plan"]["items"]} == {
            k_data_0, _video_path(k_feature_head, 0)}
    finally:
        _REGISTRY.pop(PlanStubConverter.name, None)


def test_runner_old_task_downloads_all_required_paths(fake_server, plan_client,
                                                     monkeypatch, tmp_path):
    """旧任务（无 quality_mode）保持一次下载：不跑规划器，下载 required_input_paths。"""
    from sp_client.client import StorageClient
    from sp_worker.converters import _REGISTRY
    from sp_worker.runner import WorkerRunner

    PlanStubConverter = _load_stub_converter()
    _REGISTRY[PlanStubConverter.name] = PlanStubConverter()
    try:
        path_root = tmp_path / "ds-old-task"
        _build_dataset(path_root)
        str_pkg, n_ver = _publish_dataset(fake_server, plan_client, path_root)
        str_task = fake_server.state.add_task(
            "plan-stub", str_pkg, n_ver, {"episodes": [0]})
        fake_server.state.set_task_state(str_task, "RUNNING")
        with fake_server.state.mtx:
            fake_server.state.conversions[str_task]["worker_id"] = "w-test"
        js_task = fake_server.state.get_task(str_task)  # 不带 quality_mode

        v_downloaded = []
        fn_original = StorageClient.download_blob

        def _capture(self, str_blob_id, path_local, **kwargs):
            v_downloaded.append(Path(path_local))
            return fn_original(self, str_blob_id, path_local, **kwargs)

        monkeypatch.setattr(StorageClient, "download_blob", _capture)
        WorkerRunner(fake_server.endpoint, k_token, k_project,
                     str_worker_id="w-test")._process(js_task)

        js_final = fake_server.state.get_task(str_task)
        assert js_final["state"] == "SUCCEEDED", js_final
        v_rel = sorted(str(path_file).split("/input/", 1)[-1]
                       for path_file in v_downloaded)
        assert v_rel == sorted(js_entry["path"] for js_entry in _entries(path_root))
        assert k_data_1 in v_rel and _video_path(k_feature_left, 1) in v_rel
        # 旧任务不跑规划器：工作目录里没有 plan/ 子目录。
        path_work = next(path_parent.parent for path_parent in Path(v_downloaded[0]).parents
                         if path_parent.name == "input")
        assert not (path_work / "plan").exists()
    finally:
        _REGISTRY.pop(PlanStubConverter.name, None)


def test_runner_fails_task_on_invalid_plan(fake_server, plan_client, tmp_path):
    """规划结果与目标集不符：任务 FAILED，不发布任何产物。"""
    from sp_worker.converters import _REGISTRY
    from sp_worker.runner import WorkerRunner

    PlanStubConverter = _load_stub_converter()
    _REGISTRY[PlanStubConverter.name] = PlanStubConverter()
    try:
        path_root = tmp_path / "ds-bad-plan"
        _build_dataset(path_root)
        str_pkg, n_ver = _publish_dataset(fake_server, plan_client, path_root)
        str_task, js_task = _plan_task(
            fake_server, str_pkg, n_ver,
            {"episodes": [0], "bad_plan_episode": True})
        n_packages_before = len(fake_server.state.packages)

        WorkerRunner(fake_server.endpoint, k_token, k_project,
                     str_worker_id="w-test")._process(js_task)

        js_final = fake_server.state.get_task(str_task)
        assert js_final["state"] == "FAILED", js_final
        assert "输入计划不合法" in str(js_final["error"])
        assert len(fake_server.state.packages) == n_packages_before
    finally:
        _REGISTRY.pop(PlanStubConverter.name, None)


def test_runner_fails_task_when_download_budget_exceeded(fake_server, plan_client,
                                                         monkeypatch, tmp_path):
    """phase-A 已超预算：任务 FAILED，不下载也不降级全量。"""
    from sp_worker import input_plan
    from sp_worker.converters import _REGISTRY
    from sp_worker.runner import WorkerRunner

    PlanStubConverter = _load_stub_converter()
    _REGISTRY[PlanStubConverter.name] = PlanStubConverter()
    monkeypatch.setenv(input_plan.k_env_max_download_bytes, "1")
    try:
        path_root = tmp_path / "ds-budget"
        _build_dataset(path_root)
        str_pkg, n_ver = _publish_dataset(fake_server, plan_client, path_root)
        str_task, js_task = _plan_task(fake_server, str_pkg, n_ver)
        n_packages_before = len(fake_server.state.packages)

        WorkerRunner(fake_server.endpoint, k_token, k_project,
                     str_worker_id="w-test")._process(js_task)

        js_final = fake_server.state.get_task(str_task)
        assert js_final["state"] == "FAILED", js_final
        assert "预算超限" in str(js_final["error"])
        assert len(fake_server.state.packages) == n_packages_before
    finally:
        _REGISTRY.pop(PlanStubConverter.name, None)
