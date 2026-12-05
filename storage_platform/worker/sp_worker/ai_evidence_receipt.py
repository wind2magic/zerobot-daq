"""AI 窗口证据收据的纯 proof builder（无网络/无调度/非权威）。

本模块把一次已接受的 `MaterializeResult`、已准备好的 `PreparedPromptWindow` 和
后端最终提供的固定引用，折叠成一个小型、闭键、只含整数/字符串的 evidence
manifest，并计算两个摘要：

1. `request_digest`：调用方给出的**实际 HTTP 请求体字节**的 SHA-256。模块只哈希，
   不保存、不构造、不代理请求；因此不包含图片、data URL 或凭据。
2. `evidence_digest`：闭键 manifest 经项目 `qc.config_contract.canonical_json`
   （与后端 `canonicalJson` 对齐）后的 UTF-8 SHA-256。

边界：
- 只复用 `MaterializeResult` 的真实逐帧 `source_frame_index`、`source_time_us`、
  `media_pts_us`、JPEG SHA-256、宽高；不接受调用方另报这些值。
- 固定引用（source/preview/index/camera 的版本、Manifest/Blob 摘要）由后端最终
  提供；本模块只校验形状与一致性，不从本地路径或文件名推断身份。
- 不使用 `prepared.prompt.evidence` 之外的帧顺序：manifest 的 `frames` 按现有
  `ai_prompts` projector 的 `part_ordinal` 顺序排列；每张 `EvidencePart` 的
  `InputImage` 字节必须等于对应帧 JPEG 且 SHA-256 等于 manifest 声明值。
- manifest 不包含原始图片、data URL、本地路径、相对路径、URL、令牌或会话；
  身份字符串拒绝 `/`、`\\`、`:`、`?`、`#` 与 `..`。
- `request_wire` 不是任意字节：省略 `profile` 时必须是官方
  `build_structured_request_body` 的紧凑 Responses 形状，并逐项校验闭键、
  instructions/context/schema、证据 part 顺序与每张 InputImage 的完整 data URL/
  JPEG 字节；给出显式 `profile` 时，必须与共享
  `executor.build_prepared_request_body(profile, prepared)` 独立重建的字节完全
  一致，协议绝不从 provider/正文推断。两种路径都先用 `_validate_prepared`
  校验实际证据帧字节/身份/顺序。model/max_output_tokens/temperature 仍参与
  request SHA，但不属于证据身份。
- 本模块不是准入/权威：服务端仍须独立校验 begin-call、materialization 清单和
  result 引用；这里不调用任何 begin/result API，也不做 Worker 调度。
"""

from __future__ import annotations

import base64
import hashlib
import json
import math
import re
from collections.abc import Mapping, Sequence
from dataclasses import dataclass
from typing import Any, Dict, List, Optional, Tuple

from qc.config_contract import canonical_json

from . import ai_prompts as prompts
from . import ai_responses_protocol as protocol
from . import ai_window_executor as executor
from . import ai_window_result as validator
from .ai_window_media import (
    MaterializeResult,
    SyncMaterializeResult,
    k_sync_max_triplets,
    k_sync_pts_tolerance_us,
)

k_manifest_schema_version = 1
k_manifest_schema_version_v2 = 2
k_max_request_wire_bytes = protocol.k_max_payload_bytes

k_err_invalid_input = "ai_evidence_receipt_invalid_input"
k_err_pinned_ref = "ai_evidence_receipt_pinned_ref_invalid"
k_err_request_wire = "ai_evidence_receipt_request_wire_invalid"
k_err_evidence_mismatch = "ai_evidence_receipt_evidence_mismatch"
k_err_missing_part = "ai_evidence_receipt_missing_part"
k_err_extra_part = "ai_evidence_receipt_extra_part"
k_err_order = "ai_evidence_receipt_order_mismatch"
k_err_sha = "ai_evidence_receipt_jpeg_sha_mismatch"
k_err_frame_mismatch = "ai_evidence_receipt_frame_mismatch"
k_err_window = "ai_evidence_receipt_frame_outside_window"
k_err_manifest = "ai_evidence_receipt_manifest_invalid"

_MANIFEST_KEYS = frozenset({
    "schema_version", "task_id", "task_kind", "prompt_task_kind",
    "episode_id", "window",
    "source", "preview", "preview_index", "camera", "frame_count", "frames",
    "extractor_version",
})
_FRAME_KEYS = frozenset({
    "evidence_id", "part_ordinal", "source_frame_index", "source_time_us",
    "media_pts_us", "jpeg_sha256", "width", "height",
})
_WINDOW_KEYS = frozenset({"start_us", "end_us"})
_SOURCE_KEYS = frozenset({"package_id", "version", "manifest_digest"})
_PREVIEW_KEYS = frozenset({"package_id", "version", "manifest_digest"})
_INDEX_KEYS = frozenset({"blob_id", "sha256"})
_CAMERA_KEYS = frozenset({"camera_key", "preview_blob_id", "preview_sha256"})
# 同步三路 manifest schema_version=2：`camera` 换成有序 `cameras` 数组，逐帧增加
# `camera_key` 与统一目标 `sample_time_us`。旧 schema_version=1 的闭键/形状不变。
_MANIFEST_V2_KEYS = frozenset({
    "schema_version", "task_id", "task_kind", "prompt_task_kind",
    "episode_id", "window",
    "source", "preview", "preview_index", "cameras", "frame_count", "frames",
    "extractor_version",
})
_FRAME_V2_KEYS = frozenset({
    "evidence_id", "part_ordinal", "camera_key", "sample_time_us",
    "source_frame_index", "source_time_us", "media_pts_us", "jpeg_sha256",
    "width", "height",
})
_SYNC_CAMERA_KEYS = frozenset({
    "camera_key", "preview_blob_id", "preview_sha256",
})
_k_re_id = re.compile(r"^[0-9a-f]{32}$")
_k_re_digest = re.compile(r"^[0-9a-f]{64}$")
_k_re_blob = re.compile(r"^(?:[0-9a-f]{32}|[0-9a-f]{64})$")
_k_re_episode = re.compile(r"^(?:0|[1-9][0-9]*)$")
_k_forbidden_identity = frozenset({"/", "\\", ":", "?", "#"})


class AiEvidenceReceiptError(RuntimeError):
    """typed、静态文案错误；不携带输入值/摘要/正文。"""

    def __init__(self, code: str) -> None:
        super().__init__(code)
        self.code = code


def _fail(code: str) -> None:
    raise AiEvidenceReceiptError(code)


def _is_int(value: Any) -> bool:
    return (isinstance(value, int) and not isinstance(value, bool)
            and 0 <= value <= 9_007_199_254_740_991)


def _is_positive_int(value: Any) -> bool:
    return _is_int(value) and value > 0


def _is_id(value: Any) -> bool:
    return isinstance(value, str) and _k_re_id.fullmatch(value) is not None


def _is_digest(value: Any) -> bool:
    return isinstance(value, str) and _k_re_digest.fullmatch(value) is not None


def _is_blob_id(value: Any) -> bool:
    return isinstance(value, str) and _k_re_blob.fullmatch(value) is not None


def _is_identity_text(value: Any, n_max: int = 128) -> bool:
    return (isinstance(value, str) and 1 <= len(value) <= n_max
            and all(0x20 <= ord(ch) <= 0x7E for ch in value)
            and not any(ch in value for ch in _k_forbidden_identity)
            and ".." not in value and "://" not in value)


def _is_text(value: Any, n_max: int = 128) -> bool:
    return (isinstance(value, str) and 1 <= len(value) <= n_max
            and all(0x20 <= ord(ch) <= 0x7E for ch in value))


@dataclass(frozen=True)
class PinnedSourceRef:
    package_id: str
    version: int
    manifest_digest: str


@dataclass(frozen=True)
class PinnedPreviewRef:
    package_id: str
    version: int
    manifest_digest: str


@dataclass(frozen=True)
class PinnedIndexRef:
    blob_id: str
    sha256: str


@dataclass(frozen=True)
class PinnedCameraRef:
    camera_key: str
    preview_blob_id: str
    preview_sha256: str


@dataclass(frozen=True)
class PinnedEvidenceRefs:
    source: PinnedSourceRef
    preview: PinnedPreviewRef
    index: PinnedIndexRef
    camera: PinnedCameraRef


@dataclass(frozen=True)
class PinnedSyncEvidenceRefs:
    """同步三路证据引用的冻结身份；`cameras` 按平台授权顺序恰好三项。"""

    source: PinnedSourceRef
    preview: PinnedPreviewRef
    index: PinnedIndexRef
    cameras: Tuple[PinnedCameraRef, ...]


@dataclass(frozen=True)
class EvidenceReceipt:
    """双摘要 proof；`manifest` 可安全序列化，不含图片/路径/URL/凭据。"""

    manifest: Mapping[str, Any]
    evidence_digest: str
    request_digest: str


def _validate_pinned(pinned: PinnedEvidenceRefs) -> None:
    if not isinstance(pinned, PinnedEvidenceRefs) or \
            not isinstance(pinned.source, PinnedSourceRef) or \
            not isinstance(pinned.preview, PinnedPreviewRef) or \
            not isinstance(pinned.index, PinnedIndexRef) or \
            not isinstance(pinned.camera, PinnedCameraRef):
        _fail(k_err_pinned_ref)
    if not _is_identity_text(pinned.source.package_id) or \
            not _is_positive_int(pinned.source.version) or \
            not _is_digest(pinned.source.manifest_digest):
        _fail(k_err_pinned_ref)
    if not _is_identity_text(pinned.preview.package_id) or \
            not _is_positive_int(pinned.preview.version) or \
            not _is_digest(pinned.preview.manifest_digest):
        _fail(k_err_pinned_ref)
    if not _is_blob_id(pinned.index.blob_id) or \
            not _is_digest(pinned.index.sha256):
        _fail(k_err_pinned_ref)
    if not _is_identity_text(pinned.camera.camera_key, 64) or \
            not _is_blob_id(pinned.camera.preview_blob_id) or \
            not _is_digest(pinned.camera.preview_sha256):
        _fail(k_err_pinned_ref)


def _validate_pinned_sync(pinned: PinnedSyncEvidenceRefs) -> None:
    if not isinstance(pinned, PinnedSyncEvidenceRefs) or \
            not isinstance(pinned.source, PinnedSourceRef) or \
            not isinstance(pinned.preview, PinnedPreviewRef) or \
            not isinstance(pinned.index, PinnedIndexRef):
        _fail(k_err_pinned_ref)
    if not _is_identity_text(pinned.source.package_id) or \
            not _is_positive_int(pinned.source.version) or \
            not _is_digest(pinned.source.manifest_digest):
        _fail(k_err_pinned_ref)
    if not _is_identity_text(pinned.preview.package_id) or \
            not _is_positive_int(pinned.preview.version) or \
            not _is_digest(pinned.preview.manifest_digest):
        _fail(k_err_pinned_ref)
    if not _is_blob_id(pinned.index.blob_id) or \
            not _is_digest(pinned.index.sha256):
        _fail(k_err_pinned_ref)
    if isinstance(pinned.cameras, (str, bytes)) or \
            not isinstance(pinned.cameras, Tuple) or \
            len(pinned.cameras) != 3:
        _fail(k_err_pinned_ref)
    set_keys = set()
    for camera in pinned.cameras:
        if not isinstance(camera, PinnedCameraRef) or \
                not _is_identity_text(camera.camera_key, 64) or \
                not _is_blob_id(camera.preview_blob_id) or \
                not _is_digest(camera.preview_sha256):
            _fail(k_err_pinned_ref)
        if camera.camera_key in set_keys:
            _fail(k_err_pinned_ref)
        set_keys.add(camera.camera_key)


def _frame_bytes(frame: Any) -> bytes:
    data = getattr(frame, "jpeg_bytes", None)
    if not isinstance(data, (bytes, bytearray, memoryview)):
        _fail(k_err_frame_mismatch)
    return bytes(data)


def _evidence_map(result: MaterializeResult) -> Dict[str, Any]:
    map_out: Dict[str, Any] = {}
    for frame in result.frames:
        str_id = getattr(frame, "evidence_id", None)
        if not _is_id(str_id) or str_id in map_out:
            _fail(k_err_evidence_mismatch)
        map_out[str_id] = frame
    return map_out


def _validate_result_evidence(result: MaterializeResult,
                              map_frames: Mapping[str, Any]) -> None:
    if not isinstance(result.evidence, Sequence) or \
            len(result.evidence) != len(result.frames):
        _fail(k_err_evidence_mismatch)
    set_seen = set()
    for js_evidence in result.evidence:
        if not isinstance(js_evidence, Mapping):
            _fail(k_err_evidence_mismatch)
        str_id = js_evidence.get("evidence_id")
        if not _is_id(str_id) or str_id in set_seen or str_id not in map_frames:
            _fail(k_err_evidence_mismatch)
        if js_evidence.get("modality") != "frame" or \
                js_evidence.get("time_us") != map_frames[str_id].source_time_us:
            _fail(k_err_evidence_mismatch)
        set_seen.add(str_id)


def _validate_prepared(result: MaterializeResult,
                       prepared: executor.PreparedPromptWindow,
                       pinned: PinnedEvidenceRefs) -> List[Tuple[Any, Any, Any]]:
    if not isinstance(prepared, executor.PreparedPromptWindow) or \
            not isinstance(prepared.prompt, prompts.PromptBundle):
        _fail(k_err_invalid_input)
    if not _is_id(prepared.task_id) or not _is_id(prepared.window_id):
        _fail(k_err_invalid_input)
    if not isinstance(prepared.episode_id, str) or \
            _k_re_episode.fullmatch(prepared.episode_id) is None:
        _fail(k_err_invalid_input)
    if not _is_int(prepared.window_start_us) or \
            not _is_int(prepared.window_end_us) or \
            prepared.window_start_us >= prepared.window_end_us:
        _fail(k_err_invalid_input)
    if result.episode_index != int(prepared.episode_id) or \
            result.window_start_us != prepared.window_start_us or \
            result.window_end_us != prepared.window_end_us:
        _fail(k_err_invalid_input)
    if not isinstance(result.extractor_version, str) or \
            not _is_text(result.extractor_version):
        _fail(k_err_invalid_input)
    if result.camera_key != pinned.camera.camera_key:
        _fail(k_err_pinned_ref)
    if not isinstance(prepared.prompt.task_kind, str) or \
            not _is_text(prepared.prompt.task_kind, 64):
        _fail(k_err_invalid_input)
    if prepared.task_kind == validator.k_task_annotation:
        if prepared.prompt.task_kind != validator.k_task_annotation:
            _fail(k_err_invalid_input)
    elif prepared.task_kind == validator.k_task_qc:
        if prepared.prompt.task_kind != prompts.k_task_qc_review:
            _fail(k_err_invalid_input)
    else:
        _fail(k_err_invalid_input)
    if not isinstance(prepared.prompt.evidence, tuple) or \
            not prepared.prompt.evidence:
        _fail(k_err_invalid_input)
    if isinstance(prepared.evidence_parts, (str, bytes)) or \
            not isinstance(prepared.evidence_parts, Sequence):
        _fail(k_err_invalid_input)

    map_frames = _evidence_map(result)
    _validate_result_evidence(result, map_frames)
    if len(prepared.prompt.evidence) > len(map_frames):
        _fail(k_err_missing_part)
    if len(prepared.prompt.evidence) < len(map_frames):
        _fail(k_err_extra_part)
    if len(prepared.evidence_parts) != len(prepared.prompt.evidence):
        _fail(k_err_evidence_mismatch)

    lst_out: List[Tuple[Any, Any, Any]] = []
    set_ids = set()
    for n_index, descriptor in enumerate(prepared.prompt.evidence, start=1):
        if not isinstance(descriptor, prompts.EvidenceDescriptor):
            _fail(k_err_evidence_mismatch)
        str_id = descriptor.evidence_id
        if not _is_id(str_id) or str_id in set_ids:
            _fail(k_err_order)
        set_ids.add(str_id)
        if descriptor.modality != "frame":
            _fail(k_err_evidence_mismatch)
        if descriptor.part_ordinal != n_index:
            _fail(k_err_order)
        if not _is_int(descriptor.time_us):
            _fail(k_err_invalid_input)
        if not prepared.window_start_us <= descriptor.time_us < \
                prepared.window_end_us:
            _fail(k_err_window)
        if str_id not in map_frames:
            _fail(k_err_missing_part)
        frame = map_frames[str_id]
        if frame.camera_key != pinned.camera.camera_key or \
                frame.source_time_us != descriptor.time_us:
            _fail(k_err_frame_mismatch)
        if not _is_int(frame.source_frame_index) or \
                not _is_int(frame.media_pts_us) or \
                not _is_positive_int(frame.width) or \
                not _is_positive_int(frame.height) or \
                not _is_digest(frame.jpeg_sha256):
            _fail(k_err_frame_mismatch)
        part = prepared.evidence_parts[n_index - 1]
        if not isinstance(part, prompts.EvidencePart) or \
                part.evidence_id != str_id or part.modality != "frame" or \
                not isinstance(part.content, protocol.InputImage):
            _fail(k_err_order)
        data = bytes(part.content.jpeg_bytes)
        if hashlib.sha256(data).hexdigest() != frame.jpeg_sha256:
            _fail(k_err_sha)
        if data != _frame_bytes(frame):
            _fail(k_err_sha)
        lst_out.append((descriptor, frame, part))
    if len(set_ids) != len(map_frames):
        _fail(k_err_extra_part)
    return lst_out


def _is_integer_only_json(value: Any) -> bool:
    if value is None:
        return False
    if isinstance(value, bool):
        return False
    if isinstance(value, int):
        return True
    if isinstance(value, str):
        return True
    if isinstance(value, (list, tuple)):
        return all(_is_integer_only_json(item) for item in value)
    if isinstance(value, dict):
        return all(isinstance(key, str) and _is_integer_only_json(item)
                   for key, item in value.items())
    return False


def _validate_manifest(manifest: Mapping[str, Any]) -> None:
    if not isinstance(manifest, Mapping) or set(manifest.keys()) != _MANIFEST_KEYS:
        _fail(k_err_manifest)
    if not _is_integer_only_json(manifest):
        _fail(k_err_manifest)
    if manifest["schema_version"] != k_manifest_schema_version:
        _fail(k_err_manifest)
    for str_field, set_keys in (
        ("window", _WINDOW_KEYS),
        ("source", _SOURCE_KEYS),
        ("preview", _PREVIEW_KEYS),
        ("preview_index", _INDEX_KEYS),
        ("camera", _CAMERA_KEYS),
    ):
        if not isinstance(manifest[str_field], dict) or \
                set(manifest[str_field].keys()) != set_keys:
            _fail(k_err_manifest)
    if not isinstance(manifest["frames"], list) or \
            manifest["frame_count"] != len(manifest["frames"]):
        _fail(k_err_manifest)
    for js_frame in manifest["frames"]:
        if not isinstance(js_frame, dict) or set(js_frame.keys()) != _FRAME_KEYS:
            _fail(k_err_manifest)


def _assert_no_forbidden_text(str_canonical: str) -> None:
    str_lower = str_canonical.lower()
    for str_forbidden in ("data:image", "base64,", "http://", "https://",
                          "file://", "/", "\\", ".."):
        if str_forbidden in str_lower:
            _fail(k_err_manifest)


def _no_duplicate_object(pairs: Sequence[tuple[str, Any]]) -> Dict[str, Any]:
    js_out: Dict[str, Any] = {}
    for str_key, value in pairs:
        if str_key in js_out:
            raise ValueError("duplicate key")
        js_out[str_key] = value
    return js_out


def _validate_request_wire(
    request_wire: bytes,
    prepared: executor.PreparedPromptWindow,
    lst_validated: Sequence[tuple[Any, Any, Any]],
) -> None:
    """确认 wire 是官方 Responses 形状且绑定同一 Prompt/证据顺序。"""
    try:
        str_wire = request_wire.decode("utf-8")
        js = json.loads(str_wire, object_pairs_hook=_no_duplicate_object)
    except (UnicodeDecodeError, ValueError, TypeError, RecursionError):
        _fail(k_err_request_wire)
    if not isinstance(js, dict):
        _fail(k_err_request_wire)
    try:
        b_reserialized = json.dumps(
            js, ensure_ascii=False, separators=(",", ":"),
            allow_nan=False).encode("utf-8")
    except (TypeError, ValueError, UnicodeEncodeError, RecursionError):
        _fail(k_err_request_wire)
    if b_reserialized != request_wire:
        _fail(k_err_request_wire)
    v_keys = list(js.keys())
    if v_keys not in (
        ["model", "stream", "store", "instructions", "input",
         "max_output_tokens", "text"],
        ["model", "stream", "store", "instructions", "input",
         "max_output_tokens", "text", "temperature"],
    ):
        _fail(k_err_request_wire)
    str_model = js.get("model")
    if not isinstance(str_model, str) or not 1 <= len(str_model) <= 128 or             any(not 0x20 <= ord(ch) <= 0x7E for ch in str_model):
        _fail(k_err_request_wire)
    if js.get("stream") is not False or js.get("store") is not False:
        _fail(k_err_request_wire)
    if js.get("instructions") != prepared.prompt.instructions:
        _fail(k_err_request_wire)
    if not _is_int(js.get("max_output_tokens")) or             not 1 <= js["max_output_tokens"] <= protocol.k_max_output_tokens:
        _fail(k_err_request_wire)
    if "temperature" in js:
        f_temp = js["temperature"]
        if isinstance(f_temp, bool) or not isinstance(f_temp, (int, float)) or                 not math.isfinite(float(f_temp)) or not 0 <= float(f_temp) <= 2:
            _fail(k_err_request_wire)

    js_text = js.get("text")
    if not isinstance(js_text, dict) or set(js_text.keys()) != {"format"}:
        _fail(k_err_request_wire)
    js_format = js_text.get("format")
    if not isinstance(js_format, dict) or             set(js_format.keys()) != {"type", "name", "strict", "schema"}:
        _fail(k_err_request_wire)
    if js_format.get("type") != "json_schema" or             js_format.get("name") != prepared.prompt.schema_name or             js_format.get("strict") is not True or             js_format.get("schema") != prepared.prompt.json_schema:
        _fail(k_err_request_wire)

    js_input = js.get("input")
    if not isinstance(js_input, list) or len(js_input) != 1 or             not isinstance(js_input[0], dict) or             set(js_input[0].keys()) != {"role", "content"} or             js_input[0].get("role") != "user":
        _fail(k_err_request_wire)
    lst_content = js_input[0].get("content")
    if not isinstance(lst_content, list) or             len(lst_content) != 1 + len(lst_validated):
        _fail(k_err_request_wire)
    js_text_part = lst_content[0]
    if not isinstance(js_text_part, dict) or             set(js_text_part.keys()) != {"type", "text"} or             js_text_part.get("type") != "input_text" or             js_text_part.get("text") != prepared.prompt.user_text:
        _fail(k_err_request_wire)
    for js_part, (_descriptor, frame, part) in zip(
            lst_content[1:], lst_validated):
        if not isinstance(js_part, dict) or                 set(js_part.keys()) != {"type", "image_url", "detail"} or                 js_part.get("type") != "input_image" or                 js_part.get("detail") != "low":
            _fail(k_err_request_wire)
        data = bytes(part.content.jpeg_bytes)
        str_expected_url = "data:image/jpeg;base64," +             base64.b64encode(data).decode("ascii")
        if js_part.get("image_url") != str_expected_url:
            _fail(k_err_request_wire)
        if data != _frame_bytes(frame) or                 hashlib.sha256(data).hexdigest() != frame.jpeg_sha256:
            _fail(k_err_request_wire)


def _expected_request_wire(
    prepared: executor.PreparedPromptWindow,
    profile: executor.FrozenPromptProfile,
) -> bytes:
    """用显式 profile 独立重建官方 wire；不读取 provider/正文推断协议。"""
    if not isinstance(profile, executor.FrozenPromptProfile):
        _fail(k_err_request_wire)
    try:
        b_expected = executor.build_prepared_request_body(profile, prepared)
    except Exception:
        _fail(k_err_request_wire)
    if not isinstance(b_expected, (bytes, bytearray, memoryview)):
        _fail(k_err_request_wire)
    return bytes(b_expected)


def _validate_request_wire_against_profile(
    request_wire: bytes,
    prepared: executor.PreparedPromptWindow,
    profile: executor.FrozenPromptProfile,
) -> None:
    """要求实际 wire 与显式 profile 独立重建的 wire 字节完全一致。"""
    if _expected_request_wire(prepared, profile) != request_wire:
        _fail(k_err_request_wire)


def _validate_sync_prepared(
    result: SyncMaterializeResult,
    prepared: executor.PreparedPromptWindow,
    pinned: PinnedSyncEvidenceRefs,
) -> List[Tuple[Any, Any, Any]]:
    """校验三路同步结果与 Prompt/parts 的逐帧、三连组、相机顺序一致。"""
    if not isinstance(prepared, executor.PreparedPromptWindow) or \
            not isinstance(prepared.prompt, prompts.PromptBundle):
        _fail(k_err_invalid_input)
    if not _is_id(prepared.task_id) or not _is_id(prepared.window_id):
        _fail(k_err_invalid_input)
    if not isinstance(prepared.episode_id, str) or \
            _k_re_episode.fullmatch(prepared.episode_id) is None:
        _fail(k_err_invalid_input)
    if not _is_int(prepared.window_start_us) or \
            not _is_int(prepared.window_end_us) or \
            prepared.window_start_us >= prepared.window_end_us:
        _fail(k_err_invalid_input)
    if result.episode_index != int(prepared.episode_id) or \
            result.window_start_us != prepared.window_start_us or \
            result.window_end_us != prepared.window_end_us:
        _fail(k_err_invalid_input)
    if tuple(result.camera_keys) != tuple(
            camera.camera_key for camera in pinned.cameras):
        _fail(k_err_pinned_ref)
    if not isinstance(result.extractor_version, str) or \
            not _is_text(result.extractor_version):
        _fail(k_err_invalid_input)
    if prepared.task_kind != validator.k_task_qc or \
            prepared.prompt.task_kind != prompts.k_task_qc_review:
        _fail(k_err_invalid_input)
    if not isinstance(prepared.prompt.evidence, tuple) or \
            not prepared.prompt.evidence:
        _fail(k_err_invalid_input)
    if isinstance(prepared.evidence_parts, (str, bytes)) or \
            not isinstance(prepared.evidence_parts, Sequence):
        _fail(k_err_invalid_input)

    map_frames = _evidence_map(result)
    _validate_result_evidence(result, map_frames)
    if len(prepared.prompt.evidence) != len(map_frames) or \
            len(prepared.evidence_parts) != len(map_frames):
        _fail(k_err_evidence_mismatch)
    if len(map_frames) % 3 != 0:
        _fail(k_err_evidence_mismatch)
    if len(map_frames) > k_sync_max_triplets * 3:
        _fail(k_err_evidence_mismatch)

    lst_out: List[Tuple[Any, Any, Any]] = []
    set_ids = set()
    for n_index, descriptor in enumerate(prepared.prompt.evidence, start=1):
        if not isinstance(descriptor, prompts.EvidenceDescriptor):
            _fail(k_err_evidence_mismatch)
        str_id = descriptor.evidence_id
        if not _is_id(str_id) or str_id in set_ids:
            _fail(k_err_order)
        set_ids.add(str_id)
        if descriptor.modality != "frame":
            _fail(k_err_evidence_mismatch)
        if descriptor.part_ordinal != n_index:
            _fail(k_err_order)
        if not _is_int(descriptor.time_us) or \
                not _is_int(descriptor.sample_time_us):
            _fail(k_err_invalid_input)
        if not prepared.window_start_us <= descriptor.time_us < \
                prepared.window_end_us:
            _fail(k_err_window)
        if not prepared.window_start_us <= descriptor.sample_time_us < \
                prepared.window_end_us:
            _fail(k_err_window)
        if str_id not in map_frames:
            _fail(k_err_missing_part)
        frame = map_frames[str_id]
        if frame.camera_key != descriptor.camera_key or \
                frame.sample_time_us != descriptor.sample_time_us or \
                frame.source_time_us != descriptor.time_us:
            _fail(k_err_frame_mismatch)
        if abs(frame.source_time_us - frame.sample_time_us) > \
                k_sync_pts_tolerance_us:
            _fail(k_err_frame_mismatch)
        if not _is_int(frame.source_frame_index) or \
                not _is_int(frame.media_pts_us) or \
                not _is_positive_int(frame.width) or \
                not _is_positive_int(frame.height) or \
                not _is_digest(frame.jpeg_sha256):
            _fail(k_err_frame_mismatch)
        part = prepared.evidence_parts[n_index - 1]
        if not isinstance(part, prompts.EvidencePart) or \
                part.evidence_id != str_id or part.modality != "frame" or \
                not isinstance(part.content, protocol.InputImage):
            _fail(k_err_order)
        data = bytes(part.content.jpeg_bytes)
        if hashlib.sha256(data).hexdigest() != frame.jpeg_sha256:
            _fail(k_err_sha)
        if data != _frame_bytes(frame):
            _fail(k_err_sha)
        lst_out.append((descriptor, frame, part))
    if len(set_ids) != len(map_frames):
        _fail(k_err_extra_part)

    # 三连组：同一目标时间、组内严格按授权相机顺序、part_ordinal 连续。
    n_prev_time = -1
    for n_group in range(0, len(lst_out), 3):
        group = lst_out[n_group:n_group + 3]
        set_times = {item[0].sample_time_us for item in group}
        if len(set_times) != 1:
            _fail(k_err_order)
        n_group_time = group[0][0].sample_time_us
        if n_group_time <= n_prev_time:
            _fail(k_err_order)
        n_prev_time = n_group_time
        v_group_sources = [item[1].source_time_us for item in group]
        if max(v_group_sources) - min(v_group_sources) > \
                k_sync_pts_tolerance_us:
            _fail(k_err_order)
        for n_slot, (descriptor, _frame, _part) in enumerate(group):
            if descriptor.camera_key != \
                    pinned.cameras[n_slot].camera_key:
                _fail(k_err_order)
    return lst_out


def _validate_sync_manifest(manifest: Mapping[str, Any]) -> None:
    if not isinstance(manifest, Mapping) or \
            set(manifest.keys()) != _MANIFEST_V2_KEYS:
        _fail(k_err_manifest)
    if not _is_integer_only_json(manifest):
        _fail(k_err_manifest)
    if manifest["schema_version"] != k_manifest_schema_version_v2:
        _fail(k_err_manifest)
    for str_field, set_keys in (
        ("window", _WINDOW_KEYS),
        ("source", _SOURCE_KEYS),
        ("preview", _PREVIEW_KEYS),
        ("preview_index", _INDEX_KEYS),
    ):
        if not isinstance(manifest[str_field], dict) or \
                set(manifest[str_field].keys()) != set_keys:
            _fail(k_err_manifest)
    if not isinstance(manifest["cameras"], list) or \
            len(manifest["cameras"]) != 3:
        _fail(k_err_manifest)
    for js_camera in manifest["cameras"]:
        if not isinstance(js_camera, dict) or \
                set(js_camera.keys()) != _SYNC_CAMERA_KEYS:
            _fail(k_err_manifest)
    if not isinstance(manifest["frames"], list) or \
            manifest["frame_count"] != len(manifest["frames"]) or \
            manifest["frame_count"] % 3 != 0:
        _fail(k_err_manifest)
    for js_frame in manifest["frames"]:
        if not isinstance(js_frame, dict) or \
                set(js_frame.keys()) != _FRAME_V2_KEYS:
            _fail(k_err_manifest)


def build_sync_evidence_receipt(
    result: SyncMaterializeResult,
    prepared: executor.PreparedPromptWindow,
    pinned: PinnedSyncEvidenceRefs,
    request_wire: bytes,
    *,
    profile: Optional[executor.FrozenPromptProfile] = None,
) -> EvidenceReceipt:
    """构造 schema_version=2 的三路同步 evidence manifest 与双摘要。"""
    _validate_pinned_sync(pinned)
    if not isinstance(result, SyncMaterializeResult):
        _fail(k_err_invalid_input)
    if not isinstance(request_wire, (bytes, bytearray, memoryview)):
        _fail(k_err_request_wire)
    wire = bytes(request_wire)
    if not wire or len(wire) > k_max_request_wire_bytes:
        _fail(k_err_request_wire)

    lst_validated = _validate_sync_prepared(result, prepared, pinned)
    if profile is None:
        _validate_request_wire(wire, prepared, lst_validated)
    else:
        _validate_request_wire_against_profile(wire, prepared, profile)
    v_frames: List[Dict[str, Any]] = []
    for descriptor, frame, _part in lst_validated:
        v_frames.append({
            "evidence_id": descriptor.evidence_id,
            "part_ordinal": descriptor.part_ordinal,
            "camera_key": descriptor.camera_key,
            "sample_time_us": descriptor.sample_time_us,
            "source_frame_index": frame.source_frame_index,
            "source_time_us": frame.source_time_us,
            "media_pts_us": frame.media_pts_us,
            "jpeg_sha256": frame.jpeg_sha256,
            "width": frame.width,
            "height": frame.height,
        })

    manifest: Dict[str, Any] = {
        "schema_version": k_manifest_schema_version_v2,
        "task_id": prepared.task_id,
        "task_kind": prepared.task_kind,
        "prompt_task_kind": prepared.prompt.task_kind,
        "episode_id": prepared.episode_id,
        "window": {
            "start_us": prepared.window_start_us,
            "end_us": prepared.window_end_us,
        },
        "source": {
            "package_id": pinned.source.package_id,
            "version": pinned.source.version,
            "manifest_digest": pinned.source.manifest_digest,
        },
        "preview": {
            "package_id": pinned.preview.package_id,
            "version": pinned.preview.version,
            "manifest_digest": pinned.preview.manifest_digest,
        },
        "preview_index": {
            "blob_id": pinned.index.blob_id,
            "sha256": pinned.index.sha256,
        },
        "cameras": [
            {
                "camera_key": camera.camera_key,
                "preview_blob_id": camera.preview_blob_id,
                "preview_sha256": camera.preview_sha256,
            }
            for camera in pinned.cameras
        ],
        "frame_count": len(v_frames),
        "frames": v_frames,
        "extractor_version": result.extractor_version,
    }
    _validate_sync_manifest(manifest)
    try:
        str_canonical = canonical_json(manifest)
    except (TypeError, ValueError, UnicodeError) as exc:
        raise AiEvidenceReceiptError(k_err_manifest) from exc
    _assert_no_forbidden_text(str_canonical)
    return EvidenceReceipt(
        manifest=manifest,
        evidence_digest=hashlib.sha256(str_canonical.encode("utf-8")).hexdigest(),
        request_digest=hashlib.sha256(wire).hexdigest(),
    )


def build_evidence_receipt(
    result: MaterializeResult,
    prepared: executor.PreparedPromptWindow,
    pinned: PinnedEvidenceRefs,
    request_wire: bytes,
    *,
    profile: Optional[executor.FrozenPromptProfile] = None,
) -> EvidenceReceipt:
    """构造闭键 evidence manifest 与双摘要。

    Args:
        result: 已接受的单路物料化结果；逐帧元数据与 JPEG SHA 是唯一来源。
        prepared: 已准备 Prompt/EvidencePart；其 `prompt.evidence` 是冻结 projector
            顺序（`part_ordinal`）。
        pinned: 后端最终提供的 source/preview/index/camera 版本与摘要。
        request_wire: 实际 HTTP 请求体字节；只取 SHA-256，不保存正文。
        profile: 可选的显式冻结 profile。给出时，用共享
            `executor.build_prepared_request_body` 独立重建期望 wire 并做字节
            完全一致比较；协议只由 profile 显式选择，绝不从 provider 或正文推断。
            省略时保持既有严格 Responses wire 校验。

    Returns:
        `EvidenceReceipt(manifest, evidence_digest, request_digest)`。

    Raises:
        AiEvidenceReceiptError: 任何身份/顺序/字节/SHA/窗口/引用不一致。
    """
    _validate_pinned(pinned)
    if not isinstance(result, MaterializeResult):
        _fail(k_err_invalid_input)
    if not isinstance(request_wire, (bytes, bytearray, memoryview)):
        _fail(k_err_request_wire)
    wire = bytes(request_wire)
    if not wire or len(wire) > k_max_request_wire_bytes:
        _fail(k_err_request_wire)

    lst_validated = _validate_prepared(result, prepared, pinned)
    # `_validate_prepared` 已按协议无关方式校验实际证据帧字节/身份/顺序。
    if profile is None:
        _validate_request_wire(wire, prepared, lst_validated)
    else:
        _validate_request_wire_against_profile(wire, prepared, profile)
    v_frames: List[Dict[str, Any]] = []
    for descriptor, frame, _part in lst_validated:
        v_frames.append({
            "evidence_id": descriptor.evidence_id,
            "part_ordinal": descriptor.part_ordinal,
            "source_frame_index": frame.source_frame_index,
            "source_time_us": frame.source_time_us,
            "media_pts_us": frame.media_pts_us,
            "jpeg_sha256": frame.jpeg_sha256,
            "width": frame.width,
            "height": frame.height,
        })

    manifest: Dict[str, Any] = {
        "schema_version": k_manifest_schema_version,
        "task_id": prepared.task_id,
        "task_kind": prepared.task_kind,
        "prompt_task_kind": prepared.prompt.task_kind,
        "episode_id": prepared.episode_id,
        "window": {
            "start_us": prepared.window_start_us,
            "end_us": prepared.window_end_us,
        },
        "source": {
            "package_id": pinned.source.package_id,
            "version": pinned.source.version,
            "manifest_digest": pinned.source.manifest_digest,
        },
        "preview": {
            "package_id": pinned.preview.package_id,
            "version": pinned.preview.version,
            "manifest_digest": pinned.preview.manifest_digest,
        },
        "preview_index": {
            "blob_id": pinned.index.blob_id,
            "sha256": pinned.index.sha256,
        },
        "camera": {
            "camera_key": pinned.camera.camera_key,
            "preview_blob_id": pinned.camera.preview_blob_id,
            "preview_sha256": pinned.camera.preview_sha256,
        },
        "frame_count": len(v_frames),
        "frames": v_frames,
        "extractor_version": result.extractor_version,
    }
    _validate_manifest(manifest)
    try:
        str_canonical = canonical_json(manifest)
    except (TypeError, ValueError, UnicodeError) as exc:
        raise AiEvidenceReceiptError(k_err_manifest) from exc
    _assert_no_forbidden_text(str_canonical)
    return EvidenceReceipt(
        manifest=manifest,
        evidence_digest=hashlib.sha256(str_canonical.encode("utf-8")).hexdigest(),
        request_digest=hashlib.sha256(wire).hexdigest(),
    )


__all__ = [
    "AiEvidenceReceiptError",
    "EvidenceReceipt",
    "PinnedCameraRef",
    "PinnedEvidenceRefs",
    "PinnedIndexRef",
    "PinnedPreviewRef",
    "PinnedSourceRef",
    "PinnedSyncEvidenceRefs",
    "build_evidence_receipt",
    "build_sync_evidence_receipt",
    "k_err_evidence_mismatch",
    "k_err_extra_part",
    "k_err_frame_mismatch",
    "k_err_invalid_input",
    "k_err_manifest",
    "k_err_missing_part",
    "k_err_order",
    "k_err_pinned_ref",
    "k_err_request_wire",
    "k_err_sha",
    "k_err_window",
    "k_manifest_schema_version",
    "k_manifest_schema_version_v2",
]
