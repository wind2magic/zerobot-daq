"""`ai_preview_bundle` 的离线校验测试：路径、字节、索引来源与 pin 精确绑定。

全部只写本地临时文件；不联网、不读密钥、不调用模型、不接触真实项目数据。
"""

from __future__ import annotations

import dataclasses
import hashlib
import json
import os
import sys
from pathlib import Path
from types import SimpleNamespace

import pytest

k_repo_root = Path(__file__).resolve().parents[2]
for str_path in (str(k_repo_root / "python"), str(k_repo_root / "worker")):
    if str_path not in sys.path:
        sys.path.insert(0, str_path)

from sp_worker import ai_preview_bundle as bundle
from sp_worker import ai_task_plan as plan

k_task_id = "1" * 32
k_window_id = "2" * 32
k_label_id = "9" * 32
k_index_blob = "1" * 32
k_camera_blob = "2" * 32
k_annotation_blob = "3" * 32
k_source_digest = "a" * 64
k_preview_digest = "b" * 64
k_raw_digest = "d" * 64
k_model = "gpt-4o-mini"
k_episode = 7
k_index_rel = "previews/index.json"
k_camera_rel = f"previews/episodes/000007/front.mp4"
k_camera_bytes = b"fake-mp4-bytes-0123456789"


def _sha(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def _snapshot(index_sha: str, camera_sha: str) -> dict:
    return {
        "task_id": k_task_id,
        "window_id": k_window_id,
        "task_kind": plan.k_task_annotation,
        "episode_id": str(k_episode),
        "start_us": 200_000,
        "end_us": 600_000,
        "source": {
            "package_id": "pkg-source",
            "version": 3,
            "manifest_digest": k_source_digest,
        },
        "preview": {
            "package_id": "pkg-preview",
            "version": 4,
            "manifest_digest": k_preview_digest,
        },
        "preview_source_version": 1,
        "preview_index": {"blob_id": k_index_blob, "sha256": index_sha},
        "camera": {
            "camera_key": "front",
            "preview_blob_id": k_camera_blob,
            "preview_sha256": camera_sha,
        },
        "input_manifest_digest": "1" * 64,
        "workspace_raw_digest": k_raw_digest,
        "model_profile": {
            "protocol": "responses",
            "output_mode": "prompt_json",
            "base_url": "https://api.openai.com/v1",
            "model": k_model,
            "expected_response_model": k_model,
            "max_output_tokens": 1024,
            "temperature": None,
            "chat_token_field": "max_tokens",
        },
        "labels": {"interval": [k_label_id], "point": []},
        "label_names": {k_label_id: "pick"},
        "arms": ["left", "right", "both"],
        "qc_segments": [],
        "qc_annotation": None,
    }


def _index_json() -> dict:
    return {
        "schema_version": 1,
        "source": {
            "package_id": "pkg-source",
            "version": 1,
            "raw_digest": k_raw_digest,
        },
        "converter": {"name": "lerobot-v3-preview", "version": "1.0.0"},
        "cameras": ["front"],
        "episodes": [{
            "episode_index": k_episode,
            "frame_count": 2,
            "duration_us": 800_000,
            "frame_timestamps_us": [0, 800_000],
            "camera_durations_us": {"front": 800_000},
            "cameras": {"front": k_camera_rel},
        }],
    }


def _make_env(tmp_path: Path, *, index_mutator=None) -> SimpleNamespace:
    js_index = _index_json()
    if index_mutator is not None:
        index_mutator(js_index)
    index_bytes = json.dumps(js_index, sort_keys=True).encode("utf-8")
    path_index = tmp_path / k_index_rel
    path_index.parent.mkdir(parents=True, exist_ok=True)
    path_index.write_bytes(index_bytes)
    path_camera = tmp_path / k_camera_rel
    path_camera.parent.mkdir(parents=True, exist_ok=True)
    path_camera.write_bytes(k_camera_bytes)
    entries = [
        bundle.PinnedManifestEntry(
            path=k_index_rel,
            local_path=k_index_rel,
            blob_id=k_index_blob,
            sha256=_sha(index_bytes),
            size_bytes=len(index_bytes),
        ),
        bundle.PinnedManifestEntry(
            path=k_camera_rel,
            local_path=k_camera_rel,
            blob_id=k_camera_blob,
            sha256=_sha(k_camera_bytes),
            size_bytes=len(k_camera_bytes),
        ),
    ]
    plan_obj = plan.parse_execution_snapshot(
        _snapshot(_sha(index_bytes), _sha(k_camera_bytes)))
    preview_manifest = bundle.PinnedPreviewManifest(
        package_id=plan_obj.preview.package_id,
        version=plan_obj.preview.version,
        manifest_digest=plan_obj.preview.manifest_digest,
        entries=tuple(entries),
    )
    return SimpleNamespace(
        root=tmp_path,
        plan=plan_obj,
        entries=entries,
        preview_manifest=preview_manifest,
        index_bytes=index_bytes,
    )


def _request(env: SimpleNamespace, entries=None,
             preview_manifest=None) -> bundle.PreviewBundleRequest:
    manifest = preview_manifest if preview_manifest is not None \
        else env.preview_manifest
    if entries is not None:
        manifest = dataclasses.replace(manifest, entries=tuple(entries))
    return bundle.PreviewBundleRequest(
        work_root=env.root,
        preview_manifest=manifest,
        plan=env.plan,
    )


def _replace_entry(entries, n_index: int, **kwargs):
    lst = list(entries)
    lst[n_index] = dataclasses.replace(lst[n_index], **kwargs)
    return lst


def _expect(env: SimpleNamespace, code: str, entries=None,
            preview_manifest=None) -> None:
    with pytest.raises(bundle.AiPreviewBundleError) as exc:
        bundle.load_preview_bundle(
            _request(env, entries, preview_manifest))
    assert exc.value.code == code


def test_loads_exact_pinned_bundle(tmp_path: Path) -> None:
    env = _make_env(tmp_path)
    assert env.plan.source.version == 3
    assert env.plan.preview_source_version == 1
    loaded = bundle.load_preview_bundle(_request(env))
    assert loaded.plan is env.plan
    assert loaded.preview_manifest is env.preview_manifest
    assert loaded.index_bytes == env.index_bytes
    assert loaded.index_entry == env.entries[0]
    assert loaded.camera_entry == env.entries[1]
    assert loaded.episode_index == k_episode
    assert loaded.episode_duration_us == 800_000
    assert loaded.camera_path == k_camera_rel


def test_accepts_absolute_local_path_inside_root(tmp_path: Path) -> None:
    env = _make_env(tmp_path)
    entries = [
        dataclasses.replace(env.entries[0],
                            local_path=str(tmp_path / k_index_rel)),
        dataclasses.replace(env.entries[1],
                            local_path=str(tmp_path / k_camera_rel)),
    ]
    loaded = bundle.load_preview_bundle(_request(env, entries))
    assert loaded.camera_path == k_camera_rel


def test_rejects_unknown_entry_type_and_empty_list(tmp_path: Path) -> None:
    env = _make_env(tmp_path)
    _expect(env, bundle.k_err_invalid_request,
            entries=list(env.entries) + ["extra"])
    _expect(env, bundle.k_err_preview_manifest, entries=[])
    with pytest.raises(bundle.AiPreviewBundleError) as exc:
        bundle.load_preview_bundle(object())
    assert exc.value.code == bundle.k_err_invalid_request


def test_rejects_pinned_index_mismatch(tmp_path: Path) -> None:
    env = _make_env(tmp_path)
    env.plan = dataclasses.replace(
        env.plan,
        preview_index=dataclasses.replace(
            env.plan.preview_index, sha256="0" * 64))
    _expect(env, bundle.k_err_pin)


@pytest.mark.parametrize("str_field,value", [
    ("package_id", "pkg-other"),
    ("version", 5),
    ("manifest_digest", "0" * 64),
])
def test_rejects_preview_manifest_mismatch_against_plan(
        tmp_path: Path, str_field: str, value) -> None:
    env = _make_env(tmp_path)
    manifest = dataclasses.replace(env.preview_manifest, **{str_field: value})
    _expect(env, bundle.k_err_preview_manifest_mismatch,
            preview_manifest=manifest)


@pytest.mark.parametrize("str_field,value", [
    ("package_id", ""),
    ("package_id", "pkg/other"),
    ("version", 0),
    ("version", True),
    ("manifest_digest", "Z" * 64),
    ("manifest_digest", "0" * 63),
])
def test_rejects_malformed_preview_manifest(
        tmp_path: Path, str_field: str, value) -> None:
    env = _make_env(tmp_path)
    manifest = dataclasses.replace(env.preview_manifest, **{str_field: value})
    _expect(env, bundle.k_err_preview_manifest, preview_manifest=manifest)


def test_preview_manifest_mismatch_is_checked_before_local_files(
        tmp_path: Path) -> None:
    env = _make_env(tmp_path)
    manifest = dataclasses.replace(
        env.preview_manifest, version=env.preview_manifest.version + 1,
        entries=(bundle.PinnedManifestEntry(
            path=k_index_rel, local_path="missing-index.json",
            blob_id=k_index_blob, sha256="0" * 64, size_bytes=1),))
    _expect(env, bundle.k_err_preview_manifest_mismatch,
            preview_manifest=manifest)


def test_rejects_non_manifest_request_field(tmp_path: Path) -> None:
    env = _make_env(tmp_path)
    with pytest.raises(bundle.AiPreviewBundleError) as exc:
        bundle.load_preview_bundle(bundle.PreviewBundleRequest(
            work_root=env.root, preview_manifest={}, plan=env.plan))
    assert exc.value.code == bundle.k_err_invalid_request


def test_manifest_entries_must_be_non_empty_sequence(tmp_path: Path) -> None:
    env = _make_env(tmp_path)
    manifest = dataclasses.replace(env.preview_manifest, entries=())
    _expect(env, bundle.k_err_preview_manifest,
            preview_manifest=manifest)
    manifest = dataclasses.replace(
        env.preview_manifest, entries=k_index_rel)
    _expect(env, bundle.k_err_preview_manifest,
            preview_manifest=manifest)


def test_rejects_pinned_camera_mismatch(tmp_path: Path) -> None:
    env = _make_env(tmp_path)
    env.plan = dataclasses.replace(
        env.plan,
        camera=dataclasses.replace(
            env.plan.camera, preview_sha256="0" * 64))
    _expect(env, bundle.k_err_pin)


def test_rejects_index_source_mismatch(tmp_path: Path) -> None:
    def mutate(js: dict) -> None:
        js["source"]["package_id"] = "other-package"

    env = _make_env(tmp_path, index_mutator=mutate)
    _expect(env, bundle.k_err_index_source)


def test_rejects_index_source_version_and_raw_digest(tmp_path: Path) -> None:
    def mutate_version(js: dict) -> None:
        js["source"]["version"] = 4

    env_version = _make_env(tmp_path / "version", index_mutator=mutate_version)
    _expect(env_version, bundle.k_err_index_source)

    def mutate_raw(js: dict) -> None:
        js["source"]["raw_digest"] = "e" * 64

    env_raw = _make_env(tmp_path / "raw", index_mutator=mutate_raw)
    _expect(env_raw, bundle.k_err_index_source)


def test_index_source_version_must_match_preview_source_version(
        tmp_path: Path) -> None:
    """预览可由 raw 相同的 v1 生成，而 admitted source 已是 v3。"""

    def admitted_version(js: dict) -> None:
        js["source"]["version"] = 3

    env = _make_env(tmp_path, index_mutator=admitted_version)
    assert env.plan.source.version == 3
    assert env.plan.preview_source_version == 1
    _expect(env, bundle.k_err_index_source)

    def preview_version(js: dict) -> None:
        js["source"]["version"] = 2

    env_preview = _make_env(tmp_path / "preview", index_mutator=preview_version)
    _expect(env_preview, bundle.k_err_index_source)


def test_rejects_duplicate_path_or_blob(tmp_path: Path) -> None:
    env = _make_env(tmp_path)
    _expect(env, bundle.k_err_manifest,
            entries=_replace_entry(env.entries, 1, path=k_index_rel))
    _expect(env, bundle.k_err_manifest,
            entries=_replace_entry(env.entries, 1, blob_id=k_index_blob))


def test_rejects_local_hash_and_size_mismatch(tmp_path: Path) -> None:
    env = _make_env(tmp_path)
    _expect(env, bundle.k_err_hash,
            entries=_replace_entry(env.entries, 1, sha256="0" * 64))
    _expect(env, bundle.k_err_size,
            entries=_replace_entry(
                env.entries, 1, size_bytes=len(k_camera_bytes) + 1))


def test_rejects_manifest_path_traversal(tmp_path: Path) -> None:
    env = _make_env(tmp_path)
    _expect(env, bundle.k_err_path,
            entries=_replace_entry(env.entries, 1, path="../evil.mp4"))
    _expect(env, bundle.k_err_path,
            entries=_replace_entry(env.entries, 1, path="/abs.mp4"))


def test_rejects_local_path_escape(tmp_path: Path) -> None:
    env = _make_env(tmp_path)
    path_outside = tmp_path.parent / f"outside-{tmp_path.name}.bin"
    path_outside.write_bytes(k_camera_bytes)
    try:
        _expect(env, bundle.k_err_path_escape,
                entries=_replace_entry(
                    env.entries, 1,
                    local_path=f"../{path_outside.name}"))
    finally:
        path_outside.unlink(missing_ok=True)


def test_rejects_final_symlink(tmp_path: Path) -> None:
    env = _make_env(tmp_path)
    path_link = tmp_path / "camera-link.mp4"
    os.symlink(tmp_path / k_camera_rel, path_link)
    _expect(env, bundle.k_err_path,
            entries=_replace_entry(
                env.entries, 1, local_path="camera-link.mp4"))


def test_rejects_parent_directory_symlink_escape(tmp_path: Path) -> None:
    env = _make_env(tmp_path)
    path_outside_dir = tmp_path.parent / f"outside-dir-{tmp_path.name}"
    path_outside_dir.mkdir()
    path_outside_file = path_outside_dir / "front.mp4"
    path_outside_file.write_bytes(k_camera_bytes)
    try:
        os.symlink(path_outside_dir, tmp_path / "dirlink")
        _expect(env, bundle.k_err_path_escape,
                entries=_replace_entry(
                    env.entries, 1, local_path="dirlink/front.mp4"))
    finally:
        path_outside_file.unlink(missing_ok=True)
        path_outside_dir.rmdir()


def test_rejects_index_path_not_the_frozen_contract(tmp_path: Path) -> None:
    env = _make_env(tmp_path)
    _expect(env, bundle.k_err_missing,
            entries=_replace_entry(
                env.entries, 0, path="preview/index.json"))


def test_rejects_corrupt_index_json(tmp_path: Path) -> None:
    env = _make_env(tmp_path)
    bad_bytes = b"not-json"
    path_index = tmp_path / k_index_rel
    path_index.write_bytes(bad_bytes)
    env.plan = dataclasses.replace(
        env.plan,
        preview_index=dataclasses.replace(
            env.plan.preview_index, sha256=_sha(bad_bytes)))
    entries = _replace_entry(
        env.entries, 0,
        sha256=_sha(bad_bytes), size_bytes=len(bad_bytes))
    _expect(env, bundle.k_err_index, entries=entries)


def test_rejects_unsupported_index_schema(tmp_path: Path) -> None:
    def mutate(js: dict) -> None:
        js["schema_version"] = 2

    env = _make_env(tmp_path, index_mutator=mutate)
    _expect(env, bundle.k_err_index)

    def mutate_bool(js: dict) -> None:
        js["schema_version"] = True

    env_bool = _make_env(tmp_path / "bool", index_mutator=mutate_bool)
    _expect(env_bool, bundle.k_err_index)


def test_rejects_missing_or_duplicate_episode(tmp_path: Path) -> None:
    def remove(js: dict) -> None:
        js["episodes"] = []

    env_missing = _make_env(tmp_path / "missing", index_mutator=remove)
    _expect(env_missing, bundle.k_err_episode)

    def duplicate(js: dict) -> None:
        js["episodes"].append(dict(js["episodes"][0]))

    env_dup = _make_env(tmp_path / "duplicate", index_mutator=duplicate)
    _expect(env_dup, bundle.k_err_episode)


def test_rejects_episode_duration_shorter_than_window(tmp_path: Path) -> None:
    def mutate(js: dict) -> None:
        js["episodes"][0]["duration_us"] = 500_000

    env = _make_env(tmp_path, index_mutator=mutate)
    _expect(env, bundle.k_err_episode)


def test_rejects_missing_camera_and_unknown_camera_path(tmp_path: Path) -> None:
    def remove_camera(js: dict) -> None:
        del js["episodes"][0]["cameras"]["front"]

    env_missing = _make_env(tmp_path / "missing", index_mutator=remove_camera)
    _expect(env_missing, bundle.k_err_camera)

    def other_path(js: dict) -> None:
        js["episodes"][0]["cameras"]["front"] = \
            "previews/episodes/000007/side.mp4"

    env_other = _make_env(tmp_path / "other", index_mutator=other_path)
    _expect(env_other, bundle.k_err_missing)


def test_rejects_camera_blob_pin_mismatch(tmp_path: Path) -> None:
    env = _make_env(tmp_path)
    _expect(env, bundle.k_err_pin,
            entries=_replace_entry(env.entries, 1, blob_id="9" * 32))


def test_error_text_is_secret_free(tmp_path: Path) -> None:
    env = _make_env(tmp_path)
    entries = _replace_entry(env.entries, 1, sha256="Z" * 64)
    with pytest.raises(bundle.AiPreviewBundleError) as exc:
        bundle.load_preview_bundle(_request(env, entries))
    assert "Z" * 64 not in str(exc.value)
    assert exc.value.code == bundle.k_err_manifest
