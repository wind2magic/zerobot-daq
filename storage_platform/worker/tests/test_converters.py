"""jsonl-compact 转换器单元测试。"""

from __future__ import annotations

import json
import os
import shutil
import sys
from pathlib import Path

import pytest

k_repo_root = Path(__file__).resolve().parents[2]
for str_path in (str(k_repo_root / "python"), str(k_repo_root / "worker")):
    if str_path not in sys.path:
        sys.path.insert(0, str_path)

from sp_worker.converters import (ConverterError, JsonlCompactConverter, LeRobotV3PreviewConverter,
                                  _camera_key, _command_version, _dataset_root,
                                  _module_version, _video_prefix_for,
                                  encode_preview_index, episode_tasks,
                                  frame_timestamps_us_from_seconds, options_rows,
                                  preview_index_max_bytes, task_registry_rows,
                                  read_frame_timestamps_seconds, select_required_inputs,
                                  get_converter)
from sp_worker.hdf5_lerobot import (Hdf5ConversionError, build_episode_map,
                                    collect_output_entries, sha256_tree,
                                    verify_platform_shape)
from sp_worker.hdf5_profile import (Hdf5ProfileError, check_stream_lengths,
                                    detect_recorder_profile, frame_time_ms, frame_time_us,
                                    gripper_from_feedback,
                                    gripper_from_grip, read_episode_metadata, split_state_16,
                                    timeline_stats, validate_gripper_range)


def test_compacts_jsonl_and_carries_others(tmp_path):
    path_input = tmp_path / "input"
    path_output = tmp_path / "output"
    (path_input / "annotations").mkdir(parents=True)
    (path_input / "raw").mkdir(parents=True)
    (path_input / "annotations" / "labels.jsonl").write_text(
        '{"b": 1, "a": "中文"}\n\n{"x": [1, 2]}\n', encoding="utf-8")
    (path_input / "raw" / "session.mcap").write_bytes(b"raw")

    converter = JsonlCompactConverter()
    v_output = converter.convert(
        [{"path": "raw/session.mcap", "role": "raw", "blob_id": "0" * 32},
         {"path": "annotations/labels.jsonl", "role": "annotation", "blob_id": "1" * 32}],
        path_input, path_output, {})

    assert len(v_output) == 2
    js_raw = next(e for e in v_output if e["role"] == "raw")
    assert js_raw["source"] == "carry" and js_raw["blob_id"] == "0" * 32
    js_converted = next(e for e in v_output if e["source"] == "converted")
    assert js_converted["path"] == "annotations/labels.jsonl"
    # 紧凑输出:去空白、保序、UTF-8 不转义
    assert (path_output / "annotations" / "labels.jsonl").read_text(encoding="utf-8") == \
        '{"b":1,"a":"中文"}\n{"x":[1,2]}\n'


def test_invalid_json_line_fails_with_path(tmp_path):
    path_input = tmp_path / "in"
    path_output = tmp_path / "out"
    path_input.mkdir()
    (path_input / "bad.jsonl").write_text('{"a": 1}\nnot-json\n', encoding="utf-8")
    (path_input / "raw.bin").write_bytes(b"r")

    with pytest.raises(ConverterError, match="bad.jsonl"):
        JsonlCompactConverter().convert(
            [{"path": "raw.bin", "role": "raw", "blob_id": "0" * 32},
             {"path": "bad.jsonl", "role": "annotation", "blob_id": "1" * 32}],
            path_input, path_output, {})


def test_no_jsonl_inputs_is_a_clear_error(tmp_path):
    path_input = tmp_path / "in"
    path_output = tmp_path / "out"
    path_input.mkdir()
    (path_input / "raw.bin").write_bytes(b"r")
    with pytest.raises(ConverterError, match="没有 .jsonl"):
        JsonlCompactConverter().convert(
            [{"path": "raw.bin", "role": "raw", "blob_id": "0" * 32}],
            path_input, path_output, {})


def test_registry_lookup():
    assert get_converter("jsonl-compact").version == "1.0.0"
    assert get_converter("lerobot-v3-preview").name == "lerobot-v3-preview"
    with pytest.raises(ConverterError):
        get_converter("no-such-converter")


# ---- lerobot-v3-preview（docs/lerobot-annotation-design.md §3）----

def _lerobot_entries():
    return [
        {"path": "ds/meta/info.json", "role": "raw", "blob_id": "1" * 32},
        {"path": "ds/meta/episodes/chunk-000/file-000.parquet", "role": "raw",
         "blob_id": "2" * 32},
        {"path": "ds/data/chunk-000/file-000.parquet", "role": "raw", "blob_id": "3" * 32},
        {"path": "ds/videos/cam0/chunk-000/file-000.mp4", "role": "raw", "blob_id": "4" * 32},
        {"path": "ds/other/notes.txt", "role": "raw", "blob_id": "5" * 32},
    ]


def test_camera_key_is_stable_and_safe():
    assert _camera_key("observation.images.top") == "observation_images_top"
    assert _camera_key("wrist/cam") == "wrist_cam"
    assert _camera_key("...") == "camera"


def test_dataset_root_detection():
    assert _dataset_root(_lerobot_entries()) == "ds/"
    # 多个根 → None（不猜测）。
    v_multi = _lerobot_entries() + [
        {"path": "other/meta/info.json", "role": "raw", "blob_id": "6" * 32}]
    assert _dataset_root(v_multi) is None


def test_select_required_inputs_skips_unneeded_raw():
    v_required = select_required_inputs(_lerobot_entries(), {})
    # 只选 info.json + episodes/data parquet + videos mp4；other/notes.txt 不下载。
    assert "ds/meta/info.json" in v_required
    assert "ds/data/chunk-000/file-000.parquet" in v_required
    assert "ds/videos/cam0/chunk-000/file-000.mp4" in v_required
    assert "ds/other/notes.txt" not in v_required


def test_preview_converter_requires_lerobot_library(tmp_path, monkeypatch):
    # 无官方解析库/ffmpeg 时必须明确失败，不静默降级、不猜测 v2 布局。
    import importlib.util

    find_spec = importlib.util.find_spec
    monkeypatch.setattr(importlib.util, "find_spec",
                        lambda name, *args, **kwargs: None if name == "lerobot" else
                        find_spec(name, *args, **kwargs))
    path_input = tmp_path / "in"
    (path_input / "ds" / "meta").mkdir(parents=True)
    (path_input / "ds" / "meta" / "info.json").write_text(
        '{"codebase_version":"v3.0","fps":30,'
        '"features":{"observation.images.cam0":{"dtype":"video"}}}', encoding="utf-8")
    with pytest.raises(ConverterError, match="缺少 LeRobot v3 解析库"):
        LeRobotV3PreviewConverter().convert(
            _lerobot_entries(), path_input, tmp_path / "out",
            {"source_package_id": "a" * 32, "source_version": 1, "raw_digest": "b" * 64})


def test_preview_converter_rejects_v2(tmp_path):
    path_input = tmp_path / "in"
    (path_input / "meta").mkdir(parents=True)
    (path_input / "meta" / "info.json").write_text(
        '{"codebase_version":"v2.1","fps":30,'
        '"features":{"observation.images.cam0":{"dtype":"video"}}}', encoding="utf-8")
    v_v2 = [{"path": "meta/info.json", "role": "raw", "blob_id": "1" * 32}]
    with pytest.raises(ConverterError, match="v3"):
        LeRobotV3PreviewConverter().convert(v_v2, path_input, tmp_path / "out", {})


def test_converter_child_redirects_third_party_caches(tmp_path, monkeypatch):
    """沙箱关闭 HOME；HF/datasets/lerobot 的默认缓存必须落到可写的任务目录。

    回归：预览转换在 Landlock 内写 `~/.cache/huggingface/datasets/*.lock` 时 EACCES，
    即使调用者拥有平台管理员角色也无法绕过（权限在平台层，沙箱在进程层）。
    """
    from sp_worker import converter_child

    monkeypatch.setenv("HF_HOME", "/nonexistent-should-be-overridden")
    for str_key in ("XDG_CACHE_HOME", "HF_DATASETS_CACHE", "HF_HUB_CACHE", "HF_LEROBOT_HOME"):
        monkeypatch.delenv(str_key, raising=False)
    converter_child.redirect_caches(tmp_path)
    path_cache = tmp_path / "cache"
    assert os.environ["XDG_CACHE_HOME"] == str(path_cache)
    assert os.environ["HF_HOME"] == str(path_cache / "huggingface")
    assert os.environ["HF_DATASETS_CACHE"] == str(path_cache / "huggingface" / "datasets")
    assert os.environ["HF_HUB_CACHE"] == str(path_cache / "huggingface" / "hub")
    assert Path(os.environ["HF_LEROBOT_HOME"]).is_dir()


def test_options_rows_unifies_shapes():
    assert options_rows(None) == []
    assert options_rows([{"length": 3}, {"length": 4}]) == [{"length": 3}, {"length": 4}]
    # {column: {index: value}} / {column: [values]} 形态都归一为行列表。
    v_rows = options_rows({"length": [2, 5], "videos/cam0/chunk_index": [0, 0]})
    assert v_rows == [{"length": 2, "videos/cam0/chunk_index": 0},
                      {"length": 5, "videos/cam0/chunk_index": 0}]


def test_options_rows_accepts_hf_dataset():
    """回归：`ds.meta.episodes` 是 HuggingFace `datasets.Dataset`。

    它既不是 dict，`to_dict()` 也不接受 `orient`；旧实现会落到"episodes 元数据形态
    不受支持"，让整条标注准备流程失败（真实数据实测）。这里用最小替身验证归一。
    """

    class _FakeDataFrame:
        def __init__(self, js_columns):
            self._js = js_columns

        def to_dict(self, orient=None):
            assert orient == "records"
            n_rows = len(next(iter(self._js.values())))
            return [{k: v[i] for k, v in self._js.items()} for i in range(n_rows)]

    class _FakeHfDataset:
        def to_dict(self):  # HF 形态：不接受 orient
            return {"length": [2, 5]}

        def to_pandas(self):
            return _FakeDataFrame({"length": [2, 5]})

    assert options_rows(_FakeHfDataset()) == [{"length": 2}, {"length": 5}]


def test_select_required_inputs_covers_whole_meta_dir():
    """回归：整份 `meta/` 都必须下载。

    LeRobot 的 `LeRobotDatasetMetadata._load_metadata()` 除 `meta/info.json` 外还要读
    `meta/tasks.parquet` 与 `meta/stats.json`；缺任一个都会回退到 HuggingFace Hub
    （离线/内网环境 SSL 失败），实测表现为标注准备任务直接 FAILED。
    """
    v_entries = _lerobot_entries() + [
        {"path": "ds/meta/tasks.parquet", "role": "raw", "blob_id": "7" * 32},
        {"path": "ds/meta/stats.json", "role": "raw", "blob_id": "8" * 32},
    ]
    v_required = select_required_inputs(v_entries, {})
    assert "ds/meta/tasks.parquet" in v_required
    assert "ds/meta/stats.json" in v_required


def test_video_prefix_supports_full_feature_key_and_bare_key():
    """回归：真实 v3 的视频目录是完整特征键，旧式裸相机键也要兼容。"""
    js_full = {"length": 5,
               "videos/observation.images.cam0_rgb/chunk_index": 0,
               "videos/observation.images.cam0_rgb/file_index": 0}
    assert _video_prefix_for(js_full, "cam0_rgb") == (
        "observation.images.cam0_rgb", "videos/observation.images.cam0_rgb/")
    js_bare = {"length": 5, "videos/cam0/chunk_index": 0, "videos/cam0/file_index": 0}
    assert _video_prefix_for(js_bare, "cam0") == ("cam0", "videos/cam0/")


def test_version_helpers_are_safe():
    """索引要记录解析库与 FFmpeg 版本（§3.1）：取不到时返回空串，绝不因此抛错。"""
    assert _module_version("no-such-module-xyz") == ""
    assert _module_version("pytest") != ""
    assert _command_version("/nonexistent/binary") == ""
    if shutil.which("ffmpeg"):
        assert _command_version("ffmpeg") != ""


def test_frame_timestamps_use_real_values_with_arbitrary_base():
    """§3.1：帧时间戳取真实值（秒）并归一到 episode 起点，与 fps 合成无关。"""
    v_us = frame_timestamps_us_from_seconds([10.0, 10.0333, 10.0667], 0, 3, 30.0)
    assert v_us == [0, 33300, 66700]


def test_frame_timestamps_reject_anomalies():
    """§3.1：数量不符/非有限/乱序或重复/越界都必须以明确原因失败（不静默重排）。"""
    with pytest.raises(ConverterError):
        frame_timestamps_us_from_seconds([0.0, 0.1], 0, 3, 30.0)
    with pytest.raises(ConverterError):
        frame_timestamps_us_from_seconds([0.0, float("nan")], 0, 2, 30.0)
    with pytest.raises(ConverterError):
        frame_timestamps_us_from_seconds([0.0, 0.1, 0.1], 0, 3, 30.0)
    with pytest.raises(ConverterError):
        frame_timestamps_us_from_seconds([0.0, 0.2, 0.1], 0, 3, 30.0)
    with pytest.raises(ConverterError):
        frame_timestamps_us_from_seconds([0.0, 0.0333, 5.0], 0, 3, 30.0)


# ---- c6：预览索引的 task 文本与 episode 元数据（方案 §11.8 前置项 6）----

def test_task_registry_rows_normalizes_shapes():
    # 列字典（pandas/HF 归一）/ 字符串列表 / 行列表 / {index: 文本} 都必须归一为同一映射。
    assert task_registry_rows(None) == {}
    assert task_registry_rows([]) == {}
    assert task_registry_rows(["a", "b"]) == {0: "a", 1: "b"}
    assert task_registry_rows({"task_index": [0, 1], "task": ["a", "b"]}) == {0: "a", 1: "b"}
    assert task_registry_rows([{"task_index": 3, "task": "c"}]) == {3: "c"}
    assert task_registry_rows({0: "z"}) == {0: "z"}
    # 采集器 recorder-v0 不写任务文本：空表 → 空映射（不阻断）。
    assert task_registry_rows({"task_index": [], "task": []}) == {}


def test_episode_tasks_resolution_and_pending():
    js_registry = {0: "把方块放进盒子", 2: "开门"}
    # episode 行自带 tasks 优先。
    assert episode_tasks({"episode_index": 0, "tasks": ["甲", "乙"]}, js_registry) == \
        (None, "甲", ["甲", "乙"])
    # 行内为空但给了 task_index → 回退注册表文本。
    assert episode_tasks({"episode_index": 1, "tasks": [], "task_index": 2}, js_registry) == \
        (2, "开门", ["开门"])
    # 采集端未写任务文本 → 三个字段显式表示"待补齐"，不得伪造成空串。
    assert episode_tasks({"episode_index": 2, "tasks": []}, js_registry) == (None, None, [])
    assert episode_tasks({}, {}) == (None, None, [])
    # 字节与 numpy 风格序列都要能吃下。
    assert episode_tasks({"tasks": [b"b1"]}, {}) == (None, "b1", ["b1"])
    assert episode_tasks({"tasks": "single"}, {}) == (None, "single", ["single"])


def test_read_frame_timestamps_requires_index_range():
    """§3.1：episodes 元数据缺全局帧区间时以明确原因失败，不猜布局。"""

    class _StubDs:
        hf_dataset = []

    with pytest.raises(ConverterError):
        read_frame_timestamps_seconds(_StubDs(), {}, 0, 5)


def test_preview_index_size_limit(monkeypatch):
    """预览索引生成侧必须有大小上限，且上限可由环境变量配置。"""
    js_index = {"schema_version": 1, "episodes": [{"episode_index": 0, "duration_us": 10}]}
    str_json = encode_preview_index(js_index)
    assert json.loads(str_json) == js_index

    # 显式上限：超过即拒绝，错误信息带上实际字节数。
    with pytest.raises(ConverterError) as exc_info:
        encode_preview_index(js_index, n_max_bytes=8)
    assert "预览索引超出上限" in str(exc_info.value)

    # 环境变量上限（默认 8 MiB，这里收紧到 16 字节）。
    monkeypatch.setenv("SP_PREVIEW_INDEX_MAX_BYTES", "16")
    assert preview_index_max_bytes() == 16
    with pytest.raises(ConverterError):
        encode_preview_index(js_index)

    # 非整数/非正值必须显式失败，不能静默退回默认值（否则上限形同虚设）。
    monkeypatch.setenv("SP_PREVIEW_INDEX_MAX_BYTES", "8MiB")
    with pytest.raises(ConverterError):
        preview_index_max_bytes()
    monkeypatch.setenv("SP_PREVIEW_INDEX_MAX_BYTES", "0")
    with pytest.raises(ConverterError):
        preview_index_max_bytes()


# ---------------------------------------------------------------- 阶段 0（HDF5 内转）

k_sample_hdf5 = k_repo_root / "data" / "episode_386.hdf5"
# 真实样本不入库（data/ 被 .gitignore 忽略），干净检出用合成 fixture 覆盖同样的断言；
# fixture 由 scripts/make_hdf5_fixture.py 生成（CI 在缺真实样本时也会生成）。
k_fixture_hdf5 = (k_repo_root / "python" / "tests" / "fixtures" / "hdf5"
                  / "episode_386_synthetic.hdf5")


def _sample_hdf5_path() -> Path:
    """有真实样本用真实样本，否则用合成 fixture；两者都没有才跳过。"""
    if k_sample_hdf5.is_file():
        return k_sample_hdf5
    if k_fixture_hdf5.is_file():
        return k_fixture_hdf5
    pytest.skip(f"缺少样本 {k_sample_hdf5}（可运行 scripts/make_hdf5_fixture.py 生成合成 fixture）")


def _open_sample():
    h5py = pytest.importorskip("h5py")
    return h5py.File(_sample_hdf5_path(), "r")


def test_hdf5_profile_detects_recorder_v0_force_without_fps_grid():
    """0-2/0-3/0-4：版本按结构标记分支；帧时间轴来自替代源，**不得**等于 fps 网格。"""
    np = pytest.importorskip("numpy")
    with _open_sample() as handle:
        str_version, str_source = detect_recorder_profile(handle)
        assert str_version == "recorder-v0-force", str_version
        assert str_source == "structure", str_source

        n_frames, v_warnings = check_stream_lengths(handle)
        assert n_frames == 478
        assert v_warnings == [], v_warnings

        arr_ms, js_prov = frame_time_ms(handle, str_version, n_frames)
        assert js_prov["time_axis"] == "non_canonical"
        assert js_prov["substitute_source"] == ["observations/force_sensor_time_ms",
                                                "observations/force_sensor_age_ms"]
        assert "force_sensor_age_ms" in js_prov["substitute_note"]
        assert 15.0 <= js_prov["error_bound_ms"] <= 25.0, js_prov["error_bound_ms"]

        arr_us = frame_time_us(arr_ms)
        assert np.all(np.diff(arr_us) > 0), "帧时间轴必须严格递增"
        assert arr_us[0] == 0

        js_stats = timeline_stats(arr_ms, 30.0)
        assert js_stats["frames"] == 478
        # §4.2 实测口径：跨度 15.949 s、等效 29.908 Hz、与 33.333 ms 网格最大**间隔**偏差 25.7 ms
        assert js_stats["span_seconds"] == pytest.approx(15.949, abs=0.005)
        assert js_stats["effective_hz"] == pytest.approx(29.908, abs=0.01)
        assert js_stats["max_interval_deviation_ms"] == pytest.approx(25.7, abs=0.3)
        assert js_stats["min_gap_ms"] >= 14.0 and js_stats["max_gap_ms"] <= 60.0
        assert js_stats["max_deviation_ms"] > 50.0, js_stats["max_deviation_ms"]
        arr_ideal_us = np.round(np.arange(n_frames) * (1_000_000.0 / 30.0)).astype(np.int64)
        assert not np.array_equal(arr_us, arr_ideal_us), "禁止按 fps 重建时间轴"

        from sp_worker.hdf5_profile import PROFILES
        assert PROFILES[str_version]["align_key"] is None

        js_meta = read_episode_metadata(handle)
        assert js_meta["result_raw"] == "success"
        assert js_meta["sim"] is False
        assert js_meta["fps"] == 30.0
        assert js_meta["outcome_source"] == "recorder"


def test_hdf5_profile_state16_split_and_cr1_gripper():
    """0-1 前置：16 维顺序与 CR1 夹爪映射（1 = 张开），样本闭合平台明显 > 0。"""
    np = pytest.importorskip("numpy")
    arr_state = np.arange(32, dtype=np.float64).reshape(2, 16)
    js_split = split_state_16(arr_state)
    assert js_split["left_arm"].shape == (2, 7)
    assert js_split["right_arm"].shape == (2, 7)
    assert list(js_split["left_gripper"]) == [7.0, 23.0]
    assert list(js_split["right_gripper"]) == [15.0, 31.0]

    assert np.allclose(gripper_from_feedback(np.array([0.0, 250.0, 1000.0, 5000.0])),
                       np.array([1.0, 0.75, 0.0, 0.0]))
    assert np.allclose(gripper_from_grip(np.array([0.0, 1.0, 2.0])), np.array([1.0, 0.0, 0.0]))

    with _open_sample() as handle:
        arr_qpos = np.asarray(handle["observations/qpos"][:], dtype=np.float64)
        js_qpos = split_state_16(arr_qpos)
        v_warnings = validate_gripper_range(js_qpos, "qpos")
        assert len(v_warnings) == 2
        # 方案 §4.0 实测：两次闭合停在 0.407 / 0.377，全程未回到 0 ⇒ 两次都夹到了物体
        assert float(np.min(js_qpos["left_gripper"])) == pytest.approx(0.407, abs=0.005)
        assert float(np.min(js_qpos["right_gripper"])) == pytest.approx(0.377, abs=0.005)
        assert float(np.max(js_qpos["left_gripper"])) == pytest.approx(1.0, abs=1e-6)
        arr_action = np.asarray(handle["actions"][:], dtype=np.float64)
        js_action = split_state_16(arr_action)
        assert set(np.unique(js_action["left_gripper"])) <= {0.0, 1.0}


def test_instruction_source_label_is_task_parameters():
    """任务文本来源是转换任务 parameters，而不是工位 sidecar（来源审计不得失真）。"""
    from sp_worker.hdf5_lerobot import instruction_source_label

    assert instruction_source_label("把红色杯子放到盒子里") == "task_parameters"
    assert instruction_source_label("") is None
    assert instruction_source_label(None) is None


def test_frame_time_ms_records_actual_state_misalignment(tmp_path):
    """声明 offset 全 0、实际 state 时戳晚 1000ms → 必须被记录并告警（不得只信声明）。"""
    h5py = pytest.importorskip("h5py")
    np = pytest.importorskip("numpy")
    from sp_worker.hdf5_profile import frame_time_ms

    path_h5 = tmp_path / "state_offset.hdf5"
    n_len = 8
    with h5py.File(path_h5, "w") as handle:
        arr_ms = np.arange(n_len, dtype=np.float64) * 33.0
        handle.create_dataset("observations/timestamps", data=arr_ms)
        handle.create_dataset("observations/state_timestamps", data=arr_ms + 1000.0)
        handle.create_dataset("observations/state_time_offset_ms", data=np.zeros(n_len))
    with h5py.File(path_h5, "r") as handle:
        arr_out, js_prov = frame_time_ms(handle, "contract-v1", n_len)
    assert arr_out.shape[0] == n_len
    js_derived = js_prov["derived_state_offset_ms"]
    assert js_derived["max_abs"] == pytest.approx(1000.0, abs=1e-6)
    assert js_derived.get("exceeds_window") is True
    v_warnings = js_prov.get("warnings") or []
    assert any("实际偏差超出同步窗" in str(w) for w in v_warnings), v_warnings
    assert any("不一致" in str(w) for w in v_warnings), v_warnings


def test_hdf5_profile_rejects_unknown_version(tmp_path):
    """无法判定版本即阻断（§4.0「禁止按列名猜测」）。"""
    h5py = pytest.importorskip("h5py")
    np = pytest.importorskip("numpy")
    path_bad = tmp_path / "unknown.hdf5"
    with h5py.File(path_bad, "w") as handle:
        handle.create_dataset("observations/qpos", data=np.zeros((4, 16)))
        handle.create_dataset("actions", data=np.zeros((4, 16)))
    with h5py.File(path_bad, "r") as handle:
        with pytest.raises(Hdf5ProfileError) as exc_info:
            detect_recorder_profile(handle)
        assert "无法判定采集器版本" in str(exc_info.value)


def test_hdf5_profile_stream_length_mismatch_is_blocking(tmp_path):
    """必需流长度不一致 = 阻断级（§3.0）；不得用 min() 悄悄截断。"""
    h5py = pytest.importorskip("h5py")
    np = pytest.importorskip("numpy")
    path_bad = tmp_path / "mismatch.hdf5"
    with h5py.File(path_bad, "w") as handle:
        handle.attrs["recorder_version"] = "recorder-v0"
        handle.create_dataset("observations/qpos", data=np.zeros((5, 16)))
        handle.create_dataset("actions", data=np.zeros((4, 16)))
        handle.create_dataset("observations/timestamps",
                              data=np.arange(5, dtype=np.float64) * 33.3)
    with h5py.File(path_bad, "r") as handle:
        str_version, str_source = detect_recorder_profile(handle)
        assert (str_version, str_source) == ("recorder-v0", "attribute")
        with pytest.raises(Hdf5ProfileError) as exc_info:
            check_stream_lengths(handle)
        assert "长度不一致" in str(exc_info.value)


def test_hdf5_lerobot_episode_map_is_fixed():
    """0-5：HDF5 → episode_index 映射固定（顺序无关、重跑一致），非法映射即阻断。"""
    v_entries = [{"path": "b/episode_2.hdf5", "role": "raw", "blob_id": "b"},
                 {"path": "a/episode_10.hdf5", "role": "raw", "blob_id": "a"}]
    v_map = build_episode_map(v_entries)
    assert [item["episode_index"] for item in v_map] == [0, 1]
    assert [item["hdf5_episode"] for item in v_map] == ["episode_10", "episode_2"]
    assert build_episode_map(list(reversed(v_entries))) == v_map, "映射必须与输入顺序无关"

    v_explicit = build_episode_map(v_entries, {"episode_map": {"a/episode_10.hdf5": 1,
                                                               "b/episode_2.hdf5": 0}})
    assert [item["episode_index"] for item in v_explicit] == [0, 1]
    with pytest.raises(Hdf5ConversionError):
        build_episode_map(v_entries, {"episode_map": {"a/episode_10.hdf5": 1,
                                                      "b/episode_2.hdf5": 1}})
    with pytest.raises(Hdf5ConversionError):
        build_episode_map(v_entries, {"episode_map": {"a/episode_10.hdf5": 2,
                                                      "b/episode_2.hdf5": 0}})
    with pytest.raises(Hdf5ConversionError):
        build_episode_map([{"path": "x.h5", "role": "auxiliary", "blob_id": "z"}])


def test_hdf5_lerobot_digest_and_shape_selfcheck(tmp_path):
    """0-5/0-6：产物内容摘要稳定；结构自检能挡住不满足平台要求的树。"""
    assert sha256_tree(tmp_path)[0] == sha256_tree(tmp_path)[0]
    assert any("meta/info.json" in item for item in verify_platform_shape(tmp_path))

    for str_rel in ("meta/episodes/chunk-000/file-000.parquet",
                    "data/chunk-000/file-000.parquet",
                    "videos/base_0_rgb/chunk-000/file-000.mp4"):
        path_file = tmp_path / str_rel
        path_file.parent.mkdir(parents=True, exist_ok=True)
        path_file.write_bytes(b"payload")
    (tmp_path / "meta/info.json").write_text(json.dumps({"codebase_version": "v3.0"}),
                                             encoding="utf-8")
    assert verify_platform_shape(tmp_path) == []

    path_bad = tmp_path / "videos" / "bad camera" / "chunk-000" / "file-000.mp4"
    path_bad.parent.mkdir(parents=True, exist_ok=True)
    path_bad.write_bytes(b"payload")
    assert any("非法相机键" in item for item in verify_platform_shape(tmp_path))
    assert any(item["path"] == "meta/info.json" for item in sha256_tree(tmp_path)[1])


def test_hdf5_lerobot_converter_roles_and_blocks(tmp_path, monkeypatch):
    """0-1/0-6：无 HDF5 输入即阻断；产物角色 = LeRobot 文件 raw / 报告 auxiliary / HDF5 carry。"""
    import sp_worker.converters as mod

    with pytest.raises(mod.ConverterError):
        mod.Hdf5ToLerobotV3Converter().convert(
            [{"path": "annotations/x.jsonl", "role": "annotation", "blob_id": "z"}],
            tmp_path, tmp_path / "out", {})

    path_out = tmp_path / "out"

    def _stub(path_input_dir, path_output_dir, js_parameters, v_entries):
        for str_rel in ("meta/episodes/chunk-000/file-000.parquet",
                        "data/chunk-000/file-000.parquet",
                        "videos/base_0_rgb/chunk-000/file-000.mp4"):
            path_file = path_output_dir / str_rel
            path_file.parent.mkdir(parents=True, exist_ok=True)
            path_file.write_bytes(b"payload")
        (path_output_dir / "meta/info.json").write_text(
            json.dumps({"codebase_version": "v3.0"}), encoding="utf-8")
        path_report = path_output_dir / "conversion/report.json"
        path_report.parent.mkdir(parents=True, exist_ok=True)
        path_report.write_text("{}", encoding="utf-8")
        return {"stub": True}

    monkeypatch.setattr(mod, "convert_hdf5_to_lerobot_v3", _stub)
    v_out = mod.Hdf5ToLerobotV3Converter().convert(
        [{"path": "hdf5/episode_386.hdf5", "role": "raw", "blob_id": "blob-1"}],
        tmp_path / "in", path_out, {})
    js_roles = {str(item["path"]): item["role"] for item in v_out}
    assert js_roles["meta/info.json"] == "raw", js_roles
    assert js_roles["meta/episodes/chunk-000/file-000.parquet"] == "raw"
    assert js_roles["videos/base_0_rgb/chunk-000/file-000.mp4"] == "raw"
    assert js_roles["conversion/report.json"] == "auxiliary"
    assert js_roles["hdf5/episode_386.hdf5"] == "raw"
    js_carry = next(item for item in v_out if item["path"] == "hdf5/episode_386.hdf5")
    assert js_carry["source"] == "carry" and js_carry["blob_id"] == "blob-1"
    assert all(str(item["path"]) != "hdf5/episode_386.hdf5" or item["role"] == "raw"
               for item in v_out)


def test_hdf5_lerobot_converter_blocks_on_stream_mismatch(tmp_path):
    """0-6：阻断级问题（必需流长度不一致）→ ConverterError，任务 FAILED 且不发布版本。"""
    import sp_worker.converters as mod

    h5py = pytest.importorskip("h5py")
    np = pytest.importorskip("numpy")
    path_in = tmp_path / "in" / "hdf5"
    path_in.mkdir(parents=True)
    with h5py.File(path_in / "episode_386.hdf5", "w") as handle:
        handle.attrs["recorder_version"] = "recorder-v0"
        handle.create_dataset("observations/qpos", data=np.zeros((5, 16)))
        handle.create_dataset("actions", data=np.zeros((4, 16)))
        handle.create_dataset("observations/timestamps", data=np.arange(5) * 33.3)
        handle.create_dataset("observations/images/cam_d435", data=np.zeros((5, 4)))

    with pytest.raises(mod.ConverterError) as exc_info:
        mod.Hdf5ToLerobotV3Converter().convert(
            [{"path": "hdf5/episode_386.hdf5", "role": "raw", "blob_id": "b"}],
            tmp_path / "in", tmp_path / "out", {})
    assert "长度不一致" in str(exc_info.value), str(exc_info.value)
    assert not (tmp_path / "out" / "meta" / "info.json").exists(), "阻断后不得留下可发布产物"


def test_frame_timestamps_accept_real_jitter_beyond_fps_grid():
    """§4.2 回归：真实采样间隔不等于 1/fps，末帧超出 (n-1)/fps 必须接受。

    本项目 E2E 曾因末帧 15.949 s > 按 fps 推算的 15.900 s 让预览准备 FAILED；
    修复后只校验量级（中位间隔）与荒谬间隔（>4 倍标称）。
    """
    v_us = frame_timestamps_us_from_seconds([0.0, 0.037, 0.070, 0.104], 0, 4, 30.0)
    assert v_us == [0, 37000, 70000, 104000]
    # 等间隔但整体速率偏离标称（如 29.908 Hz 等效）也必须接受
    v_slow = [n_i * (1.0 / 29.9) for n_i in range(6)]
    assert frame_timestamps_us_from_seconds(v_slow, 0, 6, 30.0)[0] == 0
    with pytest.raises(ConverterError):
        frame_timestamps_us_from_seconds([0.0, 0.037, 5.0], 0, 3, 30.0)


def test_qc_converter_rejects_non_internal_package(tmp_path):
    """B-1 §7.0：QC 输入必须带转换报告（内转产物），缺报告即阻断。"""
    import sp_worker.converters as mod

    # 有唯一数据集根，但无 conversion/report.json → 不是内转产生的包。
    path_in = tmp_path / "in"
    (path_in / "meta").mkdir(parents=True)
    (path_in / "meta/info.json").write_text(json.dumps({"codebase_version": "v3.0"}),
                                            encoding="utf-8")
    v_entries = [{"path": "meta/info.json", "role": "raw", "blob_id": "b"}]
    with pytest.raises(mod.ConverterError) as exc_info:
        mod.LeRobotEventQcConverter().convert(v_entries, path_in, tmp_path / "out", {})
    assert "转换报告" in str(exc_info.value), str(exc_info.value)


def test_qc_converter_requires_both_digests(tmp_path):
    """B-1 §7.0：转换报告缺 hdf5_digest/lerobot_digest → 视为未标准化，阻断。"""
    import sp_worker.converters as mod

    path_in = tmp_path / "in"
    (path_in / "meta").mkdir(parents=True)
    (path_in / "meta/info.json").write_text(json.dumps({"codebase_version": "v3.0"}),
                                            encoding="utf-8")
    (path_in / "conversion").mkdir(parents=True)
    (path_in / "conversion/report.json").write_text(
        json.dumps({"provenance": {"hdf5_digest": "h"}}), encoding="utf-8")
    v_entries = [{"path": "meta/info.json", "role": "raw", "blob_id": "b"},
                 {"path": "conversion/report.json", "role": "auxiliary", "blob_id": "r"}]
    with pytest.raises(mod.ConverterError) as exc_info:
        mod.LeRobotEventQcConverter().convert(v_entries, path_in, tmp_path / "out", {})
    assert "digest" in str(exc_info.value)


def test_qc_converter_emits_qc_package(tmp_path):
    """B-1/B-3：合格输入 → QC 派生包（meta/info.json carry + qc/index.json + 逐 episode 报告）。"""
    import sp_worker.converters as mod

    path_in = tmp_path / "in"
    (path_in / "meta").mkdir(parents=True)
    (path_in / "meta/info.json").write_text(json.dumps({"codebase_version": "v3.0", "fps": 30}),
                                            encoding="utf-8")
    (path_in / "conversion").mkdir(parents=True)
    (path_in / "conversion/report.json").write_text(
        json.dumps({"provenance": {"hdf5_digest": "h", "lerobot_digest": "l",
                                   "recorder_profile": "recorder-v0-force", "fps": 30}}),
        encoding="utf-8")
    pandas = pytest.importorskip("pandas")
    (path_in / "data/chunk-000").mkdir(parents=True)
    (path_in / "meta/episodes/chunk-000").mkdir(parents=True)
    pandas.DataFrame([{"episode_index": 0, "length": 3, "dataset_from_index": 0,
                       "dataset_to_index": 3,
                       "data/chunk_index": 0, "data/file_index": 0}]).to_parquet(
        path_in / "meta/episodes/chunk-000/file-000.parquet")
    pandas.DataFrame([{"index": i, "frame_index": i, "episode_index": 0,
                       "timestamp": i / 30.0,
                       "observation.state": [0.0] * 16, "action": [0.0] * 16}
                      for i in range(3)]).to_parquet(
        path_in / "data/chunk-000/file-000.parquet")

    v_entries = [{"path": "meta/info.json", "role": "raw", "blob_id": "b"},
                 {"path": "conversion/report.json", "role": "auxiliary", "blob_id": "r"}]
    v_out = mod.LeRobotEventQcConverter().convert(
        v_entries, path_in, tmp_path / "out",
        {"source_package_id": "pkg", "source_version": 1, "review_snapshots": {"0": []}})
    js_roles = {item["path"]: item["role"] for item in v_out}
    assert js_roles["meta/info.json"] == "raw"
    assert js_roles["qc/index.json"] == "auxiliary"
    assert js_roles["qc/episodes/000000.json"] == "auxiliary"
    assert js_roles["qc/reviews/000000.jsonl"] == "auxiliary"
    # C-3：QC 包同时产出抽检与置信区间报表（§10.2）。
    assert js_roles["qc/sampling.json"] == "auxiliary"
    js_sampling = json.loads((tmp_path / "out/qc/sampling.json").read_text(encoding="utf-8"))
    assert js_sampling["schema_version"] == 1
    assert set(js_sampling) >= {"stage", "ratios", "pools", "audited", "errors", "acceptance",
                               "selected", "blind", "adjust_basis", "layers", "episodes"}
    js_index = json.loads((tmp_path / "out/qc/index.json").read_text(encoding="utf-8"))
    assert js_index["source"]["package_id"] == "pkg"
    assert js_index["episodes"][0]["episode_index"] == 0
    # 报表的池计数与索引判定一致。
    map_pools = {"PASS": "pass", "REJECT": "reject", "REVIEW": "review"}
    for str_decision, str_pool in map_pools.items():
        assert js_sampling["pools"][str_pool] == sum(
            1 for js_row in js_index["episodes"] if js_row["decision"] == str_decision)


def test_qc_converter_requires_own_version(tmp_path):
    """QC 转换器实例没有 version：入口即失败，不产出无执行身份的报告。

    Note:
        `execution.converter_version` 参与服务端三方核对（任务参数、结果包
        `converted_by` 标签、报告），空版本既不能回落上游转换报告版本，也不能
        以空串通过；失败发生在读取数据集根与转换报告之前。
    """
    import sp_worker.converters as mod

    class _NoVersion(mod.LeRobotEventQcConverter):
        version = ""

    path_in = tmp_path / "in"
    with pytest.raises(mod.ConverterError, match="version"):
        _NoVersion().convert([], path_in, tmp_path / "out", {})
    # 正常工作流实例声明了版本，可通过该闸门（后续因缺少数据集根而失败，错误不同）。
    assert mod.LeRobotEventQcConverter.version
    with pytest.raises(mod.ConverterError) as exc_info:
        mod.LeRobotEventQcConverter().convert([], path_in, tmp_path / "out", {})
    assert "数据集根" in str(exc_info.value)


def test_qc_converter_downloads_conversion_report():
    """回归：QC 转换器必须把 conversion/report.json 列入必需下载（否则沙箱内读不到报告）。"""
    import sp_worker.converters as mod

    v_entries = [{"path": "meta/info.json", "role": "raw"},
                 {"path": "data/chunk-000/file-000.parquet", "role": "raw"},
                 {"path": "conversion/report.json", "role": "auxiliary"},
                 {"path": "annotations/lerobot_events/v2/episode-000000.jsonl",
                  "role": "annotation"}]
    v_paths = mod.LeRobotEventQcConverter().required_input_paths(v_entries, {})
    assert "conversion/report.json" in v_paths, v_paths
    assert "annotations/lerobot_events/v2/episode-000000.jsonl" in v_paths, v_paths
