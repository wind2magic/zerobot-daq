"""已下载预览 Manifest 条目的离线、严格绑定校验（无网络/无当前版本）。

本模块只做一件事：把调用方**已经下载到本地**的预览 Manifest 条目与冻结的
`ExecutionPlan` 绑定核对，返回一个可信的 `PreviewBundle` 供物料化/窗口构造使用。

边界与不变量
------------
- 输入只有两部分：
  1. 调用方显式提供的 `PinnedPreviewManifest`：已下载预览包的 package_id/
     version/manifest_digest，以及该版本 Manifest 的 `PinnedManifestEntry` 序列
     （相对 Manifest 路径、本地路径、Blob ID、SHA-256、字节数）；
  2. `ai_task_plan.ExecutionPlan` 里冻结的 source/preview/index/camera 身份与
     `workspace_raw_digest`。
- 不读取当前版本、不查询服务端、不猜测最新包、不做网络请求、不读密钥，也不
  修改输入对象或本地文件。包身份只来自调用方已经下载并声明的
  `PinnedPreviewManifest`，不会从 `previews/index.json` 内容反推版本身份。
- 接受前先要求 `PinnedPreviewManifest.package_id/version/manifest_digest` 与
  `plan.preview` 逐字一致；随后每个条目都必须：相对 Manifest 路径为安全 POSIX
  路径、本地路径解析后落在 `work_root` 内、最终组件不是符号链接、是普通文件、
  字节数与 SHA-256 与条目声明完全一致；重复路径或重复 Blob ID 一律拒绝。
- 索引条目必须精确是 `previews/index.json`，且其 Blob ID/SHA-256 分别等于
  `plan.preview_index.blob_id/sha256`；索引 JSON 必须 `schema_version=1`，其
  `source.package_id`/`raw_digest` 必须与 `plan.source` 和
  `plan.workspace_raw_digest` 逐字一致，`source.version` 必须等于
  `plan.preview_source_version`（预览生成时的源版本，可能不同于后来承载标注的
  `plan.source.version`）；目标 Episode 恰好出现一次且 `duration_us` 覆盖冻结窗口。
- 目标 Episode 的 `cameras[camera_key]` 必须指向 Manifest 中恰好一个条目，且该
  条目的 Blob ID/SHA-256 分别等于 `plan.camera.preview_blob_id/preview_sha256`。
- 全程只使用计划里的冻结身份；不会用“当前版本”或任何调用方未提供的值替换。
- 错误只带稳定机器 code，不携带路径、摘要或响应正文。
"""

from __future__ import annotations

import hashlib
import json
import re
from collections.abc import Mapping, Sequence
from dataclasses import dataclass
from pathlib import Path
from typing import Any, Dict, Tuple

from . import ai_task_plan as task_plan

k_preview_index_path = "previews/index.json"
k_index_schema_version = 1
k_max_index_bytes = 8 * 1024 * 1024
k_max_manifest_file_bytes = 512 * 1024 * 1024
k_max_path_chars = 512

k_err_invalid_request = "ai_preview_bundle_invalid_request"
k_err_manifest = "ai_preview_bundle_manifest_invalid"
k_err_path = "ai_preview_bundle_path_invalid"
k_err_path_escape = "ai_preview_bundle_path_escape"
k_err_missing = "ai_preview_bundle_input_missing"
k_err_size = "ai_preview_bundle_size_mismatch"
k_err_hash = "ai_preview_bundle_hash_mismatch"
k_err_index = "ai_preview_bundle_index_invalid"
k_err_index_source = "ai_preview_bundle_index_source_mismatch"
k_err_episode = "ai_preview_bundle_episode_invalid"
k_err_camera = "ai_preview_bundle_camera_mismatch"
k_err_pin = "ai_preview_bundle_pinned_ref_mismatch"
k_err_preview_manifest = "ai_preview_bundle_preview_manifest_invalid"
k_err_preview_manifest_mismatch = \
    "ai_preview_bundle_preview_manifest_mismatch"
k_err_capacity = "ai_preview_bundle_capacity_exceeded"

_k_re_id = re.compile(r"[0-9a-f]{32}")
_k_re_blob = re.compile(r"(?:[0-9a-f]{32}|[0-9a-f]{64})")
_k_re_digest = re.compile(r"[0-9a-f]{64}")
_k_re_episode = re.compile(r"(?:0|[1-9][0-9]*)")
_k_index_source_keys = frozenset({"package_id", "version", "raw_digest"})
_k_max_safe_integer = 9_007_199_254_740_991


class AiPreviewBundleError(Exception):
    """typed、静态文案错误；不携带路径/摘要/输入值。"""

    def __init__(self, code: str) -> None:
        super().__init__(code)
        self.code = code


def _fail(code: str) -> None:
    raise AiPreviewBundleError(code)


def _is_int(value: Any) -> bool:
    return isinstance(value, int) and not isinstance(value, bool)


def _is_safe_int(value: Any) -> bool:
    return _is_int(value) and 0 <= value <= _k_max_safe_integer


def _is_positive_int(value: Any) -> bool:
    return _is_int(value) and value > 0


def _is_identity_text(value: Any, n_max: int = 128) -> bool:
    """有限可见 ASCII 身份；拒绝路径/URL/查询字符与父目录片段。"""
    return (isinstance(value, str) and 1 <= len(value) <= n_max
            and all(0x20 <= ord(ch) <= 0x7E for ch in value)
            and not any(ch in value for ch in ("/", "\\", ":", "?", "#"))
            and ".." not in value and "://" not in value)


def _is_blob_id(value: Any) -> bool:
    return isinstance(value, str) and _k_re_blob.fullmatch(value) is not None


def _is_digest(value: Any) -> bool:
    return isinstance(value, str) and _k_re_digest.fullmatch(value) is not None


def _is_episode_id(value: Any) -> bool:
    return (isinstance(value, str)
            and _k_re_episode.fullmatch(value) is not None)


def _is_safe_relative_path(value: Any, n_max: int = k_max_path_chars) -> bool:
    """可打印 ASCII 相对 POSIX 路径；无绝对前缀、空段或父目录段。"""
    if not isinstance(value, str) or not 1 <= len(value) <= n_max:
        return False
    if any(not 0x20 <= ord(ch) <= 0x7E for ch in value):
        return False
    if value.startswith("/") or value.startswith("\\"):
        return False
    if "\\" in value or "://" in value or "\x00" in value:
        return False
    return all(part not in ("", ".", "..") for part in value.split("/"))


@dataclass(frozen=True)
class PinnedManifestEntry:
    """调用方已下载的单个 Manifest 条目；身份/字节都由调用方声明显式给出。"""

    path: str
    local_path: str
    blob_id: str
    sha256: str
    size_bytes: int


@dataclass(frozen=True)
class PinnedPreviewManifest:
    """已下载预览包的冻结版本身份与 Manifest 条目。

    这些字段由调用方从已下载的预览版本 Manifest 显式提供；本模块不会从
    `previews/index.json` 内容或“当前版本”反推。
    """

    package_id: str
    version: int
    manifest_digest: str
    entries: Sequence[PinnedManifestEntry]


@dataclass(frozen=True)
class PreviewBundleRequest:
    """一次预览绑定校验的输入：冻结计划 + 已下载预览 Manifest。"""

    work_root: Path
    preview_manifest: PinnedPreviewManifest
    plan: task_plan.ExecutionPlan


@dataclass(frozen=True)
class PreviewBundle:
    """已通过本地字节/身份校验的最小预览包。"""

    plan: task_plan.ExecutionPlan
    preview_manifest: PinnedPreviewManifest
    index_entry: PinnedManifestEntry
    camera_entry: PinnedManifestEntry
    index_bytes: bytes
    episode_index: int
    episode_duration_us: int
    camera_path: str


def _resolve_local_path(str_local: str, path_root: Path) -> Path:
    """把本地路径解析到 work_root 内；拒绝符号链接最终组件与逃逸。"""
    if not isinstance(str_local, str) or not str_local:
        _fail(k_err_path)
    path_candidate = Path(str_local)
    if not path_candidate.is_absolute():
        path_candidate = path_root / path_candidate
    try:
        path_resolved = path_candidate.resolve(strict=True)
    except (OSError, RuntimeError) as exc:
        raise AiPreviewBundleError(k_err_missing) from exc
    if path_candidate.is_symlink():
        _fail(k_err_path)
    try:
        path_resolved.relative_to(path_root)
    except ValueError as exc:
        raise AiPreviewBundleError(k_err_path_escape) from exc
    if not path_resolved.is_file():
        _fail(k_err_missing)
    return path_resolved


def _hash_file(path_file: Path) -> Tuple[str, int]:
    """流式读取 SHA-256 与字节数；超出模块硬上限直接拒绝。"""
    try:
        n_size = path_file.stat().st_size
    except OSError as exc:
        raise AiPreviewBundleError(k_err_missing) from exc
    if n_size > k_max_manifest_file_bytes:
        _fail(k_err_capacity)
    h_digest = hashlib.sha256()
    try:
        with path_file.open("rb") as file_in:
            for chunk in iter(lambda: file_in.read(1024 * 1024), b""):
                h_digest.update(chunk)
    except OSError as exc:
        raise AiPreviewBundleError(k_err_missing) from exc
    return h_digest.hexdigest(), n_size


def _build_entries(
    v_entries: Sequence[PinnedManifestEntry], path_root: Path
) -> Dict[str, Tuple[PinnedManifestEntry, Path]]:
    if isinstance(v_entries, (str, bytes)) or \
            not isinstance(v_entries, Sequence):
        _fail(k_err_invalid_request)
    if not v_entries:
        _fail(k_err_invalid_request)
    map_out: Dict[str, Tuple[PinnedManifestEntry, Path]] = {}
    set_blobs = set()
    for item in v_entries:
        if not isinstance(item, PinnedManifestEntry):
            _fail(k_err_invalid_request)
        if not _is_safe_relative_path(item.path):
            _fail(k_err_path)
        if not _is_blob_id(item.blob_id):
            _fail(k_err_manifest)
        if not _is_digest(item.sha256):
            _fail(k_err_manifest)
        if not _is_safe_int(item.size_bytes):
            _fail(k_err_manifest)
        if item.path in map_out or item.blob_id in set_blobs:
            _fail(k_err_manifest)
        path_local = _resolve_local_path(item.local_path, path_root)
        str_sha, n_size = _hash_file(path_local)
        if n_size != item.size_bytes:
            _fail(k_err_size)
        if str_sha != item.sha256:
            _fail(k_err_hash)
        set_blobs.add(item.blob_id)
        map_out[item.path] = (item, path_local)
    return map_out


def _no_duplicate_keys(pairs: Sequence[tuple[str, Any]]) -> Dict[str, Any]:
    js_out: Dict[str, Any] = {}
    for str_key, value in pairs:
        if str_key in js_out:
            raise ValueError("duplicate key")
        js_out[str_key] = value
    return js_out


def _parse_index(str_bytes: bytes) -> Mapping[str, Any]:
    if len(str_bytes) > k_max_index_bytes:
        _fail(k_err_capacity)
    try:
        js_index = json.loads(str_bytes.decode("utf-8"),
                              object_pairs_hook=_no_duplicate_keys)
    except (UnicodeDecodeError, ValueError, RecursionError) as exc:
        raise AiPreviewBundleError(k_err_index) from exc
    if not isinstance(js_index, dict):
        _fail(k_err_index)
    n_schema_version = js_index.get("schema_version")
    if not _is_int(n_schema_version) or \
            n_schema_version != k_index_schema_version:
        _fail(k_err_index)
    return js_index


def _verify_index_source(js_index: Mapping[str, Any],
                         plan: task_plan.ExecutionPlan) -> None:
    js_source = js_index.get("source")
    if not isinstance(js_source, Mapping) or \
            set(js_source.keys()) != _k_index_source_keys:
        _fail(k_err_index_source)
    n_source_version = js_source.get("version")
    if not _is_int(n_source_version) or \
            n_source_version != plan.preview_source_version or \
            js_source.get("package_id") != plan.source.package_id or \
            js_source.get("raw_digest") != plan.workspace_raw_digest:
        _fail(k_err_index_source)


def _find_episode(js_index: Mapping[str, Any],
                  n_episode: int) -> Mapping[str, Any]:
    v_episodes = js_index.get("episodes")
    if not isinstance(v_episodes, list):
        _fail(k_err_index)
    v_matched = [item for item in v_episodes
                 if isinstance(item, dict)
                 and _is_int(item.get("episode_index"))
                 and item.get("episode_index") == n_episode]
    if not v_matched:
        _fail(k_err_episode)
    if len(v_matched) > 1:
        _fail(k_err_episode)
    return v_matched[0]


def _selected_camera_path(js_episode: Mapping[str, Any],
                          str_camera_key: str) -> str:
    js_cameras = js_episode.get("cameras")
    if not isinstance(js_cameras, Mapping) or str_camera_key not in js_cameras:
        _fail(k_err_camera)
    str_camera_path = js_cameras.get(str_camera_key)
    if not _is_safe_relative_path(str_camera_path):
        _fail(k_err_camera)
    return str_camera_path


def _require_preview_manifest(
    preview_manifest: Any, plan: task_plan.ExecutionPlan
) -> PinnedPreviewManifest:
    """校验已下载预览 Manifest 的形状，并要求与冻结 preview pin 精确一致。"""
    if not isinstance(preview_manifest, PinnedPreviewManifest):
        _fail(k_err_invalid_request)
    if not _is_identity_text(preview_manifest.package_id):
        _fail(k_err_preview_manifest)
    if not _is_positive_int(preview_manifest.version):
        _fail(k_err_preview_manifest)
    if not _is_digest(preview_manifest.manifest_digest):
        _fail(k_err_preview_manifest)
    if isinstance(preview_manifest.entries, (str, bytes)) or \
            not isinstance(preview_manifest.entries, Sequence) or \
            not preview_manifest.entries:
        _fail(k_err_preview_manifest)
    if preview_manifest.package_id != plan.preview.package_id or \
            preview_manifest.version != plan.preview.version or \
            preview_manifest.manifest_digest != plan.preview.manifest_digest:
        _fail(k_err_preview_manifest_mismatch)
    return preview_manifest


def load_preview_bundle(request: PreviewBundleRequest) -> PreviewBundle:
    """校验已下载预览 Manifest 并返回与冻结计划精确绑定的 `PreviewBundle`。

    Args:
        request: `work_root`、已下载 `PinnedPreviewManifest` 与冻结
            `ExecutionPlan`。预览包身份只来自该 Manifest，不从索引内容反推。

    Returns:
        通过包身份、路径、字节数、SHA-256、索引来源、单相机和 Blob 绑定校验的
        bundle。

    Raises:
        AiPreviewBundleError: 任何形状、包身份、路径、字节、索引来源、Episode 或
            pin 不一致；code 稳定且不携带输入值。
    """
    if not isinstance(request, PreviewBundleRequest):
        _fail(k_err_invalid_request)
    if not isinstance(request.plan, task_plan.ExecutionPlan):
        _fail(k_err_invalid_request)
    if not isinstance(request.work_root, Path):
        _fail(k_err_invalid_request)
    preview_manifest = _require_preview_manifest(
        request.preview_manifest, request.plan)
    try:
        path_root = request.work_root.resolve(strict=True)
    except (OSError, RuntimeError) as exc:
        raise AiPreviewBundleError(k_err_invalid_request) from exc
    if not path_root.is_dir():
        _fail(k_err_invalid_request)

    plan = request.plan
    if not _is_episode_id(plan.episode_id):
        _fail(k_err_invalid_request)
    n_episode = int(plan.episode_id)

    map_entries = _build_entries(preview_manifest.entries, path_root)

    if k_preview_index_path not in map_entries:
        _fail(k_err_missing)
    item_index, path_index = map_entries[k_preview_index_path]
    if item_index.blob_id != plan.preview_index.blob_id:
        _fail(k_err_pin)
    if item_index.sha256 != plan.preview_index.sha256:
        _fail(k_err_pin)
    try:
        str_index_bytes = path_index.read_bytes()
    except OSError as exc:
        raise AiPreviewBundleError(k_err_missing) from exc
    if len(str_index_bytes) != item_index.size_bytes:
        _fail(k_err_size)
    if hashlib.sha256(str_index_bytes).hexdigest() != item_index.sha256:
        _fail(k_err_hash)
    js_index = _parse_index(str_index_bytes)
    _verify_index_source(js_index, plan)

    js_episode = _find_episode(js_index, n_episode)
    n_duration_us = js_episode.get("duration_us")
    if not _is_safe_int(n_duration_us) or n_duration_us <= 0:
        _fail(k_err_episode)
    if plan.end_us > n_duration_us:
        _fail(k_err_episode)

    str_camera_path = _selected_camera_path(
        js_episode, plan.camera.camera_key)
    if str_camera_path not in map_entries:
        _fail(k_err_missing)
    item_camera, _path_camera = map_entries[str_camera_path]
    if item_camera.blob_id != plan.camera.preview_blob_id:
        _fail(k_err_pin)
    if item_camera.sha256 != plan.camera.preview_sha256:
        _fail(k_err_pin)
    if str_camera_path == k_preview_index_path:
        _fail(k_err_camera)

    return PreviewBundle(
        plan=plan,
        preview_manifest=preview_manifest,
        index_entry=item_index,
        camera_entry=item_camera,
        index_bytes=str_index_bytes,
        episode_index=n_episode,
        episode_duration_us=n_duration_us,
        camera_path=str_camera_path,
    )


__all__ = [
    "AiPreviewBundleError",
    "PinnedManifestEntry",
    "PinnedPreviewManifest",
    "PreviewBundle",
    "PreviewBundleRequest",
    "k_err_camera",
    "k_err_capacity",
    "k_err_episode",
    "k_err_hash",
    "k_err_index",
    "k_err_index_source",
    "k_err_invalid_request",
    "k_err_manifest",
    "k_err_missing",
    "k_err_path",
    "k_err_path_escape",
    "k_err_pin",
    "k_err_preview_manifest",
    "k_err_preview_manifest_mismatch",
    "k_err_size",
    "k_index_schema_version",
    "k_max_index_bytes",
    "k_max_manifest_file_bytes",
    "k_preview_index_path",
    "load_preview_bundle",
]
