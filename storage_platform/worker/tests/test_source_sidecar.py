"""HDF5→LeRobot 转换器对线上反馈元数据辅助证据的携带与核对。"""

from __future__ import annotations

import hashlib
import json
from pathlib import Path

import pytest

import sp_worker.converters as mod


def _sha(by_data: bytes) -> str:
    return hashlib.sha256(by_data).hexdigest()


def _write_conversion_tree(path_out: Path, str_hdf5_sha: str, n_hdf5_size: int) -> None:
    """写出满足平台形状的最小产物树与转换报告（不依赖 LeRobot/ffmpeg）。"""

    for str_rel in ("meta/episodes/chunk-000/file-000.parquet",
                    "data/chunk-000/file-000.parquet",
                    "videos/base_0_rgb/chunk-000/file-000.mp4"):
        path_file = path_out / str_rel
        path_file.parent.mkdir(parents=True, exist_ok=True)
        path_file.write_bytes(b"payload")
    (path_out / "meta/info.json").write_text(
        json.dumps({"codebase_version": "v3.0"}), encoding="utf-8")
    path_report = path_out / "conversion/report.json"
    path_report.parent.mkdir(parents=True, exist_ok=True)
    path_report.write_text(json.dumps({
        "converter": {"name": "hdf5-to-lerobot-v3", "version": "1.0.0"},
        "source": {"hdf5_path": "hdf5/episode_386.hdf5",
                   "hdf5_digest": str_hdf5_sha, "hdf5_size": n_hdf5_size},
        "provenance": {"hdf5_digest": str_hdf5_sha,
                       "lerobot_digest": "l" * 64,
                       "lerobot_content_digest": "c" * 64},
    }), encoding="utf-8")


def _install_stub(monkeypatch, str_hdf5_sha: str, n_hdf5_size: int) -> None:
    def _stub(path_input_dir, path_output_dir, js_parameters, v_entries):
        _write_conversion_tree(Path(path_output_dir), str_hdf5_sha, n_hdf5_size)
        return {"stub": True}

    monkeypatch.setattr(mod, "convert_hdf5_to_lerobot_v3", _stub)


def _write_sidecar(path_input: Path, js_sidecar: dict) -> tuple[str, int]:
    path_file = path_input / mod.k_source_metadata_path
    path_file.parent.mkdir(parents=True, exist_ok=True)
    by_data = (json.dumps(js_sidecar, ensure_ascii=False, sort_keys=True,
                          separators=(",", ":")) + "\n").encode("utf-8")
    path_file.write_bytes(by_data)
    return _sha(by_data), len(by_data)


def _sidecar_payload(str_hdf5_sha: str, n_hdf5_size: int) -> dict:
    return {
        "schema_version": mod.k_source_metadata_schema_version,
        "kind": "online_feedback_source",
        "episode_id": "robot-1/batch-1/attempt-1",
        "raw": {"path": "hdf5/episode_386.hdf5", "sha256": str_hdf5_sha,
                "size_bytes": n_hdf5_size},
        "producer": {"component": "online-feedback", "version": "1"},
        "verification": {"status": "producer_declared", "platform_confirmed": False},
        "metadata": {"episode_id": "robot-1/batch-1/attempt-1",
                     "robot_id": "robot-1", "recording_status": "saved",
                     "ended_at": "2026-11-27T09:01:00Z"},
    }


def _marker_payload(str_hdf5_sha: str,
                    str_episode: str = "robot-1/batch-1/attempt-1") -> dict:
    return {
        "schema_version": mod.k_online_feedback_marker_schema_version,
        "kind": "online_feedback_raw",
        "episode_id": str_episode,
        "raw_sha256": str_hdf5_sha,
    }


def _marker(str_hdf5_sha: str,
            str_episode: str = "robot-1/batch-1/attempt-1") -> dict:
    return {mod.k_online_feedback_marker_key:
            _marker_payload(str_hdf5_sha, str_episode)}


def _entries(str_sidecar_sha: str, n_sidecar_size: int,
             by_hdf5: bytes = b"hdf5-bytes") -> list[dict]:
    return [
        {"path": "hdf5/episode_386.hdf5", "role": "raw", "blob_id": "blob-hdf5",
         "sha256": _sha(by_hdf5), "size": len(by_hdf5)},
        {"path": mod.k_source_metadata_path, "role": "auxiliary",
         "blob_id": "blob-sidecar", "sha256": str_sidecar_sha,
         "size": n_sidecar_size},
    ]


def test_converter_carries_verified_source_metadata_only(monkeypatch, tmp_path):
    """侧车按 carry/auxiliary 携带；报告记录固定路径+摘要，producer 声明不升级。"""

    by_hdf5 = b"hdf5-bytes"
    str_hdf5_sha = _sha(by_hdf5)
    path_input = tmp_path / "in"
    (path_input / "hdf5").mkdir(parents=True)
    (path_input / "hdf5/episode_386.hdf5").write_bytes(by_hdf5)
    str_sidecar_sha, n_sidecar_size = _write_sidecar(
        path_input, _sidecar_payload(str_hdf5_sha, len(by_hdf5)))
    _install_stub(monkeypatch, str_hdf5_sha, len(by_hdf5))

    converter = mod.Hdf5ToLerobotV3Converter()
    v_entries = _entries(str_sidecar_sha, n_sidecar_size)
    js_params = _marker(str_hdf5_sha)
    assert converter.required_input_paths(v_entries, js_params) == [
        "hdf5/episode_386.hdf5", mod.k_source_metadata_path]
    v_out = converter.convert(v_entries, path_input, tmp_path / "out", js_params)

    js_carry = next(item for item in v_out
                    if item["path"] == mod.k_source_metadata_path)
    assert js_carry["source"] == "carry", js_carry
    assert js_carry["role"] == "auxiliary", js_carry
    assert js_carry["blob_id"] == "blob-sidecar", js_carry
    assert js_carry["source_path"] == mod.k_source_metadata_path, js_carry
    # 原始 HDF5 仍按既有方式 carry 为 raw，辅助证据不改变数据集根/角色。
    assert any(item["path"] == "hdf5/episode_386.hdf5"
               and item["role"] == "raw" and item["source"] == "carry"
               for item in v_out), v_out

    js_report = json.loads(
        (tmp_path / "out/conversion/report.json").read_text(encoding="utf-8"))
    assert js_report["source_metadata"] == {
        "path": mod.k_source_metadata_path,
        "sha256": str_sidecar_sha,
        "size_bytes": n_sidecar_size,
        "episode_id": "robot-1/batch-1/attempt-1",
        "raw": {"path": "hdf5/episode_386.hdf5", "sha256": str_hdf5_sha},
        "verification": "producer_declared",
    }, js_report["source_metadata"]
    # 报告原有转换摘要不被辅助证据改写。
    assert js_report["provenance"]["lerobot_digest"] == "l" * 64
    assert js_report["provenance"]["hdf5_digest"] == str_hdf5_sha


def test_converter_legacy_without_sidecar_keeps_report_shape(monkeypatch, tmp_path):
    """旧包没有预留辅助条目时行为不变：只携带 HDF5，报告不新增 source_metadata。"""

    by_hdf5 = b"hdf5-bytes"
    str_hdf5_sha = _sha(by_hdf5)
    path_input = tmp_path / "in"
    (path_input / "hdf5").mkdir(parents=True)
    (path_input / "hdf5/episode_386.hdf5").write_bytes(by_hdf5)
    _install_stub(monkeypatch, str_hdf5_sha, len(by_hdf5))

    converter = mod.Hdf5ToLerobotV3Converter()
    v_entries = [{"path": "hdf5/episode_386.hdf5", "role": "raw",
                  "blob_id": "blob-hdf5", "sha256": str_hdf5_sha,
                  "size": len(by_hdf5)}]
    assert converter.required_input_paths(v_entries, {}) == [
        "hdf5/episode_386.hdf5"]
    v_out = converter.convert(v_entries, path_input, tmp_path / "out", {})
    assert not any(item["path"] == mod.k_source_metadata_path for item in v_out)
    js_report = json.loads(
        (tmp_path / "out/conversion/report.json").read_text(encoding="utf-8"))
    assert "source_metadata" not in js_report, js_report


def test_converter_without_marker_ignores_reserved_path(monkeypatch, tmp_path):
    """没有源包标签时，历史包哪怕在保留路径放了 auxiliary 也不得被当作侧车。"""

    by_hdf5 = b"hdf5-bytes"
    str_hdf5_sha = _sha(by_hdf5)
    path_input = tmp_path / "in"
    (path_input / "hdf5").mkdir(parents=True)
    (path_input / "hdf5/episode_386.hdf5").write_bytes(by_hdf5)
    str_sidecar_sha, n_sidecar_size = _write_sidecar(
        path_input, _sidecar_payload(str_hdf5_sha, len(by_hdf5)))
    _install_stub(monkeypatch, str_hdf5_sha, len(by_hdf5))

    converter = mod.Hdf5ToLerobotV3Converter()
    v_entries = _entries(str_sidecar_sha, n_sidecar_size)
    assert converter.required_input_paths(v_entries, {}) == [
        "hdf5/episode_386.hdf5"]
    v_out = converter.convert(v_entries, path_input, tmp_path / "out", {})
    assert not any(item["path"] == mod.k_source_metadata_path for item in v_out)
    js_report = json.loads(
        (tmp_path / "out/conversion/report.json").read_text(encoding="utf-8"))
    assert "source_metadata" not in js_report, js_report


def test_converter_without_marker_ignores_reserved_role_raw(monkeypatch, tmp_path):
    """历史包的保留路径即使 role=raw 也只是普通条目，不触发侧车校验。"""

    by_hdf5 = b"hdf5-bytes"
    str_hdf5_sha = _sha(by_hdf5)
    path_input = tmp_path / "in"
    (path_input / "hdf5").mkdir(parents=True)
    (path_input / "hdf5/episode_386.hdf5").write_bytes(by_hdf5)
    str_sidecar_sha, n_sidecar_size = _write_sidecar(
        path_input, _sidecar_payload(str_hdf5_sha, len(by_hdf5)))
    _install_stub(monkeypatch, str_hdf5_sha, len(by_hdf5))

    v_entries = _entries(str_sidecar_sha, n_sidecar_size)
    v_entries[1]["role"] = "raw"
    converter = mod.Hdf5ToLerobotV3Converter()
    assert converter.required_input_paths(v_entries, {}) == [
        "hdf5/episode_386.hdf5"]
    v_out = converter.convert(v_entries, path_input, tmp_path / "out", {})
    assert not any(item["path"] == mod.k_source_metadata_path for item in v_out)


def test_converter_marker_requires_sidecar_entry(monkeypatch, tmp_path):
    """显式线上反馈标记存在但侧车条目缺失时 fail closed，不退化为旧路径。"""

    by_hdf5 = b"hdf5-bytes"
    str_hdf5_sha = _sha(by_hdf5)
    path_input = tmp_path / "in"
    (path_input / "hdf5").mkdir(parents=True)
    (path_input / "hdf5/episode_386.hdf5").write_bytes(by_hdf5)
    _install_stub(monkeypatch, str_hdf5_sha, len(by_hdf5))

    v_entries = [{"path": "hdf5/episode_386.hdf5", "role": "raw",
                  "blob_id": "blob-hdf5", "sha256": str_hdf5_sha,
                  "size": len(by_hdf5)}]
    converter = mod.Hdf5ToLerobotV3Converter()
    with pytest.raises(mod.ConverterError, match="缺少"):
        converter.required_input_paths(v_entries, _marker(str_hdf5_sha))
    with pytest.raises(mod.ConverterError, match="缺少"):
        converter.convert(v_entries, path_input, tmp_path / "out",
                          _marker(str_hdf5_sha))


def test_converter_marker_episode_must_match_sidecar(monkeypatch, tmp_path):
    """标记里的 episode_id 与侧车不一致时 fail closed。"""

    by_hdf5 = b"hdf5-bytes"
    str_hdf5_sha = _sha(by_hdf5)
    path_input = tmp_path / "in"
    (path_input / "hdf5").mkdir(parents=True)
    (path_input / "hdf5/episode_386.hdf5").write_bytes(by_hdf5)
    str_sidecar_sha, n_sidecar_size = _write_sidecar(
        path_input, _sidecar_payload(str_hdf5_sha, len(by_hdf5)))
    _install_stub(monkeypatch, str_hdf5_sha, len(by_hdf5))

    with pytest.raises(mod.ConverterError, match="episode_id"):
        mod.Hdf5ToLerobotV3Converter().convert(
            _entries(str_sidecar_sha, n_sidecar_size), path_input,
            tmp_path / "out", _marker(str_hdf5_sha, "other/episode"))


def test_runner_marker_only_from_source_manifest_tags():
    """任务参数里的同名字段必须被丢弃；标记只来自源 Manifest 标签。"""

    from types import SimpleNamespace

    from sp_worker.runner import (internal_source_parameters,
                                  online_feedback_source_marker)

    js_request = {
        "online_feedback_source": _marker_payload("f" * 64, "spoofed"),
        "other": 1,
    }
    js_info_empty = SimpleNamespace(opt_manifest={"metadata": {"tags": {}}})
    assert online_feedback_source_marker(js_info_empty) is None
    assert internal_source_parameters(js_request, js_info_empty) == {"other": 1}

    js_info = SimpleNamespace(opt_manifest={"metadata": {"tags": {
        "kind": "online_feedback_raw",
        "online_feedback_source_schema": "1",
        "online_feedback_episode_id": "robot-1/batch-1/attempt-1",
        "online_feedback_raw_sha256": "a" * 64,
    }}})
    assert internal_source_parameters(js_request, js_info) == {
        "other": 1,
        "online_feedback_source": _marker_payload("a" * 64),
    }


def test_runner_p0_tags_without_schema_do_not_opt_in():
    """P0 的 kind/episode/raw 三标签没有 sidecar，也没有 schema 标签，不得 opt in。"""

    from types import SimpleNamespace

    from sp_worker.runner import (internal_source_parameters,
                                  online_feedback_source_marker)

    js_info = SimpleNamespace(opt_manifest={"metadata": {"tags": {
        "kind": "online_feedback_raw",
        "online_feedback_episode_id": "robot-1/batch-1/attempt-1",
        "online_feedback_raw_sha256": "a" * 64,
        "transfer_id": "transfer-p0",
    }}})
    assert online_feedback_source_marker(js_info) is None
    js_request = {"online_feedback_source": _marker_payload("f" * 64), "other": 1}
    assert internal_source_parameters(js_request, js_info) == {"other": 1}


def test_converter_carries_fixture_hdf5_sidecar(monkeypatch, tmp_path):
    """用仓库合成 HDF5 fixture 的字节核对侧车 raw 身份（不依赖 LeRobot 运行）。"""

    path_fixture = (Path(__file__).resolve().parents[2] / "python" / "tests"
                    / "fixtures" / "hdf5" / "episode_386_synthetic.hdf5")
    if not path_fixture.is_file():
        pytest.skip("缺少合成 HDF5 fixture")
    by_hdf5 = path_fixture.read_bytes()
    str_hdf5_sha = _sha(by_hdf5)
    path_input = tmp_path / "in"
    (path_input / "hdf5").mkdir(parents=True)
    (path_input / "hdf5/episode_386.hdf5").write_bytes(by_hdf5)
    str_sidecar_sha, n_sidecar_size = _write_sidecar(
        path_input, _sidecar_payload(str_hdf5_sha, len(by_hdf5)))
    _install_stub(monkeypatch, str_hdf5_sha, len(by_hdf5))

    v_out = mod.Hdf5ToLerobotV3Converter().convert(
        _entries(str_sidecar_sha, n_sidecar_size, by_hdf5), path_input,
        tmp_path / "out", _marker(str_hdf5_sha))
    assert any(item["path"] == mod.k_source_metadata_path
               and item["role"] == "auxiliary"
               and item["blob_id"] == "blob-sidecar"
               for item in v_out), v_out
    js_report = json.loads(
        (tmp_path / "out/conversion/report.json").read_text(encoding="utf-8"))
    assert js_report["source_metadata"]["raw"]["sha256"] == str_hdf5_sha
    assert js_report["source_metadata"]["sha256"] == str_sidecar_sha


@pytest.mark.parametrize("js_patch", [
    {"raw": {"path": "hdf5/episode_386.hdf5", "sha256": "0" * 64,
             "size_bytes": len(b"hdf5-bytes")}},
    {"raw": {"path": "hdf5/episode_386.hdf5", "sha256": _sha(b"hdf5-bytes"),
             "size_bytes": len(b"hdf5-bytes") + 1}},
    {"raw": {"path": "hdf5/other.hdf5", "sha256": _sha(b"hdf5-bytes"),
             "size_bytes": len(b"hdf5-bytes")}},
])
def test_converter_rejects_wrong_hdf5_pin_or_size(monkeypatch, tmp_path, js_patch):
    """侧车声明的 HDF5 路径/SHA/大小必须与本次转换输入精确一致。"""

    by_hdf5 = b"hdf5-bytes"
    str_hdf5_sha = _sha(by_hdf5)
    path_input = tmp_path / "in"
    (path_input / "hdf5").mkdir(parents=True)
    (path_input / "hdf5/episode_386.hdf5").write_bytes(by_hdf5)
    js_payload = _sidecar_payload(str_hdf5_sha, len(by_hdf5))
    js_payload.update(js_patch)
    str_sidecar_sha, n_sidecar_size = _write_sidecar(path_input, js_payload)
    _install_stub(monkeypatch, str_hdf5_sha, len(by_hdf5))

    with pytest.raises(mod.ConverterError, match="线上元数据侧车"):
        mod.Hdf5ToLerobotV3Converter().convert(
            _entries(str_sidecar_sha, n_sidecar_size), path_input,
            tmp_path / "out", _marker(str_hdf5_sha))


def test_converter_rejects_sidecar_bytes_that_do_not_match_manifest(
        monkeypatch, tmp_path):
    """侧车字节摘要/大小与输入 Manifest 不一致时阻断，不携带被替换的证据。"""

    by_hdf5 = b"hdf5-bytes"
    str_hdf5_sha = _sha(by_hdf5)
    path_input = tmp_path / "in"
    (path_input / "hdf5").mkdir(parents=True)
    (path_input / "hdf5/episode_386.hdf5").write_bytes(by_hdf5)
    str_sidecar_sha, n_sidecar_size = _write_sidecar(
        path_input, _sidecar_payload(str_hdf5_sha, len(by_hdf5)))
    _install_stub(monkeypatch, str_hdf5_sha, len(by_hdf5))

    v_entries = _entries("f" * 64, n_sidecar_size)
    with pytest.raises(mod.ConverterError, match="线上元数据侧车摘要"):
        mod.Hdf5ToLerobotV3Converter().convert(
            v_entries, path_input, tmp_path / "out", _marker(str_hdf5_sha))

    v_entries = _entries(str_sidecar_sha, n_sidecar_size + 1)
    with pytest.raises(mod.ConverterError, match="线上元数据侧车大小"):
        mod.Hdf5ToLerobotV3Converter().convert(
            v_entries, path_input, tmp_path / "out", _marker(str_hdf5_sha))


@pytest.mark.parametrize("js_entry_patch", [
    {"sha256": None},
    {"sha256": ""},
    {"sha256": "A" * 64},
    {"sha256": "g" * 64},
    {"size": None},
    {"size": 0},
    {"size": -1},
    {"size": True},
    {"size": "12"},
    {"size": mod.k_source_metadata_max_bytes + 1},
], ids=[
    "sha-missing", "sha-empty", "sha-uppercase", "sha-nonhex",
    "size-missing", "size-zero", "size-negative", "size-bool",
    "size-string", "size-over-limit",
])
def test_converter_rejects_bad_manifest_sidecar_identity(
        monkeypatch, tmp_path, js_entry_patch):
    """用户可上传的预留路径必须有原始 Manifest 的正整数受限大小与 SHA256。"""

    by_hdf5 = b"hdf5-bytes"
    str_hdf5_sha = _sha(by_hdf5)
    path_input = tmp_path / "in"
    (path_input / "hdf5").mkdir(parents=True)
    (path_input / "hdf5/episode_386.hdf5").write_bytes(by_hdf5)
    str_sidecar_sha, n_sidecar_size = _write_sidecar(
        path_input, _sidecar_payload(str_hdf5_sha, len(by_hdf5)))
    _install_stub(monkeypatch, str_hdf5_sha, len(by_hdf5))

    v_entries = _entries(str_sidecar_sha, n_sidecar_size)
    v_entries[1].update(js_entry_patch)
    with pytest.raises(mod.ConverterError, match="线上元数据侧车"):
        mod.Hdf5ToLerobotV3Converter().convert(
            v_entries, path_input, tmp_path / "out", _marker(str_hdf5_sha))


@pytest.mark.parametrize("n_schema", [True, False, "1", 1.0, None, 2],
                         ids=["bool-true", "bool-false", "string",
                              "float", "missing", "unsupported"])
def test_converter_rejects_non_integer_schema(monkeypatch, tmp_path, n_schema):
    """schema_version 必须是整数 1；True == 1 不能绕过类型检查。"""

    by_hdf5 = b"hdf5-bytes"
    str_hdf5_sha = _sha(by_hdf5)
    path_input = tmp_path / "in"
    (path_input / "hdf5").mkdir(parents=True)
    (path_input / "hdf5/episode_386.hdf5").write_bytes(by_hdf5)
    js_payload = _sidecar_payload(str_hdf5_sha, len(by_hdf5))
    js_payload["schema_version"] = n_schema
    str_sidecar_sha, n_sidecar_size = _write_sidecar(path_input, js_payload)
    _install_stub(monkeypatch, str_hdf5_sha, len(by_hdf5))

    with pytest.raises(mod.ConverterError, match="schema_version"):
        mod.Hdf5ToLerobotV3Converter().convert(
            _entries(str_sidecar_sha, n_sidecar_size), path_input,
            tmp_path / "out", _marker(str_hdf5_sha))


@pytest.mark.parametrize("n_raw_size", [None, True, False, "12", 0, -1],
                         ids=["missing", "bool-true", "bool-false", "string",
                              "zero", "negative"])
def test_converter_requires_positive_pinned_raw_size(
        monkeypatch, tmp_path, n_raw_size):
    """侧车必须显式声明正整数 raw.size_bytes，且不能靠类型转换蒙混。"""

    by_hdf5 = b"hdf5-bytes"
    str_hdf5_sha = _sha(by_hdf5)
    path_input = tmp_path / "in"
    (path_input / "hdf5").mkdir(parents=True)
    (path_input / "hdf5/episode_386.hdf5").write_bytes(by_hdf5)
    js_payload = _sidecar_payload(str_hdf5_sha, len(by_hdf5))
    js_payload["raw"]["size_bytes"] = n_raw_size
    str_sidecar_sha, n_sidecar_size = _write_sidecar(path_input, js_payload)
    _install_stub(monkeypatch, str_hdf5_sha, len(by_hdf5))

    with pytest.raises(mod.ConverterError, match="raw.size_bytes"):
        mod.Hdf5ToLerobotV3Converter().convert(
            _entries(str_sidecar_sha, n_sidecar_size), path_input,
            tmp_path / "out", _marker(str_hdf5_sha))


def test_converter_caps_sidecar_read_before_parsing(monkeypatch, tmp_path):
    """即使 Manifest 大小合法，实际文件增长也不能让 read 无界占用内存。"""

    by_hdf5 = b"hdf5-bytes"
    str_hdf5_sha = _sha(by_hdf5)
    path_input = tmp_path / "in"
    (path_input / "hdf5").mkdir(parents=True)
    (path_input / "hdf5/episode_386.hdf5").write_bytes(by_hdf5)
    str_sidecar_sha, n_sidecar_size = _write_sidecar(
        path_input, _sidecar_payload(str_hdf5_sha, len(by_hdf5)))
    monkeypatch.setattr(mod, "k_source_metadata_max_bytes", 64)
    assert n_sidecar_size > 64
    _install_stub(monkeypatch, str_hdf5_sha, len(by_hdf5))

    # Manifest 声称 60 字节（合法），磁盘文件实际超过上限：读取时即截止。
    v_entries = _entries(str_sidecar_sha, 60)
    with pytest.raises(mod.ConverterError, match="超过上限"):
        mod.Hdf5ToLerobotV3Converter().convert(
            v_entries, path_input, tmp_path / "out", _marker(str_hdf5_sha))


def test_converter_rejects_hdf5_manifest_identity_mismatch(
        monkeypatch, tmp_path):
    """侧车存在时，HDF5 Manifest 条目也必须有合法 SHA 且大小与侧车一致。"""

    by_hdf5 = b"hdf5-bytes"
    str_hdf5_sha = _sha(by_hdf5)
    path_input = tmp_path / "in"
    (path_input / "hdf5").mkdir(parents=True)
    (path_input / "hdf5/episode_386.hdf5").write_bytes(by_hdf5)
    str_sidecar_sha, n_sidecar_size = _write_sidecar(
        path_input, _sidecar_payload(str_hdf5_sha, len(by_hdf5)))
    _install_stub(monkeypatch, str_hdf5_sha, len(by_hdf5))

    v_entries = _entries(str_sidecar_sha, n_sidecar_size)
    v_entries[0]["sha256"] = None
    with pytest.raises(mod.ConverterError, match="HDF5 缺少合法 sha256"):
        mod.Hdf5ToLerobotV3Converter().convert(
            v_entries, path_input, tmp_path / "out", _marker(str_hdf5_sha))

    v_entries = _entries(str_sidecar_sha, n_sidecar_size)
    v_entries[0]["size"] = len(by_hdf5) + 1
    with pytest.raises(mod.ConverterError, match="HDF5 大小与侧车声明"):
        mod.Hdf5ToLerobotV3Converter().convert(
            v_entries, path_input, tmp_path / "out", _marker(str_hdf5_sha))
