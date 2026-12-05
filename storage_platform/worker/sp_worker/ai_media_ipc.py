"""AI 预览解码子进程的数据-only IPC（JSON + base64）。

父进程与解码子进程之间不传 pickle：结果文件的内容来自子进程，若父进程直接
`pickle.load` 就会在父进程执行子进程可控的对象重建代码，抵消“把解码放进独立进程”
的收益。这里改用带 schema 版本的 JSON 文档，字节字段用 base64，父进程按已知 dataclass
字段逐个校验并重建，只接受有限类型与大小。

本模块只描述数据，不启动进程、不联网。所有路径由父进程在 owner-only 工作目录内生成；
读取端用 `O_NOFOLLOW` 并拒绝非普通文件与超限大小。
"""

from __future__ import annotations

import base64
import json
import os
import stat
from pathlib import Path
from typing import Any, Dict, List, Optional, Tuple

from . import ai_prompts as prompts
from . import ai_responses_protocol as protocol
from . import ai_window_media as media

k_ipc_schema_version = 1
k_err_ipc_invalid = "ai_media_ipc_invalid"
# 单个字段/整体文档的保守上限；真实结果由调用方的物料化边界决定，这里只防内存炸弹。
k_max_ipc_document_bytes = 32 * 1024 * 1024
k_max_ipc_frames = 256
k_max_ipc_mapping_items = 512
k_max_ipc_string_chars = 4096


def _b64_encode(data: bytes) -> str:
    return base64.b64encode(bytes(data)).decode("ascii")


def _b64_decode(value: Any) -> bytes:
    if not isinstance(value, str):
        raise ValueError(k_err_ipc_invalid)
    try:
        return base64.b64decode(value.encode("ascii"), validate=True)
    except (ValueError, UnicodeEncodeError) as exc:
        raise ValueError(k_err_ipc_invalid) from exc


def _require_int(value: Any, *, minimum: int = 0) -> int:
    if not isinstance(value, int) or isinstance(value, bool) or value < minimum:
        raise ValueError(k_err_ipc_invalid)
    return value


def _require_optional_int(value: Any) -> Optional[int]:
    if value is None:
        return None
    return _require_int(value)


def _require_str(value: Any, *, max_chars: int = k_max_ipc_string_chars) -> str:
    if not isinstance(value, str) or len(value) > max_chars:
        raise ValueError(k_err_ipc_invalid)
    return value


def _require_mapping(value: Any) -> Dict[str, Any]:
    if not isinstance(value, dict) or len(value) > k_max_ipc_mapping_items:
        raise ValueError(k_err_ipc_invalid)
    out: Dict[str, Any] = {}
    for key, item in value.items():
        if not isinstance(key, str) or len(key) > k_max_ipc_string_chars:
            raise ValueError(k_err_ipc_invalid)
        if isinstance(item, (str, int, float, bool)) or item is None:
            out[key] = item
        elif isinstance(item, list) and len(item) <= k_max_ipc_mapping_items:
            out[key] = list(item)
        else:
            raise ValueError(k_err_ipc_invalid)
    return out


def _manifest_to_json(item: media.ManifestFile) -> Dict[str, Any]:
    return {
        "path": item.path,
        "local_path": item.local_path,
        "sha256": item.sha256,
        "size_bytes": int(item.size_bytes),
    }


def _manifest_from_json(value: Any) -> media.ManifestFile:
    if not isinstance(value, dict):
        raise ValueError(k_err_ipc_invalid)
    return media.ManifestFile(
        path=_require_str(value.get("path")),
        local_path=_require_str(value.get("local_path")),
        sha256=_require_str(value.get("sha256")),
        size_bytes=_require_int(value.get("size_bytes")),
    )


def encode_request(method: str, request: Any) -> Dict[str, Any]:
    """把物料化请求编码为 JSON 文档（父进程 -> 子进程）。"""
    v_files = [_manifest_to_json(item) for item in request.manifest_files]
    js_common = {
        "work_root": str(request.work_root),
        "manifest_files": v_files,
        "episode_index": int(request.episode_index),
        "window_start_us": int(request.window_start_us),
        "window_end_us": int(request.window_end_us),
        "max_image_edge": int(request.max_image_edge),
        "jpeg_quality": int(request.jpeg_quality),
        "task_id": request.task_id,
        "window_id": request.window_id,
        "source_package_id": request.source_package_id,
        "source_version": int(request.source_version),
        "raw_digest": request.raw_digest,
        "max_decoded_frames": int(request.max_decoded_frames),
        "max_video_bytes": int(request.max_video_bytes),
        "decode_timeout_ms": int(request.decode_timeout_ms),
        "preview_index_path": request.preview_index_path,
    }
    if method == "single":
        if not isinstance(request, media.MaterializeRequest):
            raise ValueError(k_err_ipc_invalid)
        js_common.update({
            "camera_key": request.camera_key,
            "sample_period_us": int(request.sample_period_us),
            "max_output_frames": int(request.max_output_frames),
            "allow_camera_tail_us": int(request.allow_camera_tail_us),
            "pts_tolerance_us": int(request.pts_tolerance_us),
        })
    elif method == "sync":
        if not isinstance(request, media.SyncMaterializeRequest):
            raise ValueError(k_err_ipc_invalid)
        js_common.update({
            "camera_keys": list(request.camera_keys),
            "segment_spans_us": [list(pair) for pair in request.segment_spans_us],
            "max_triplets": int(request.max_triplets),
            "pts_tolerance_us": int(request.pts_tolerance_us),
            "skew_tolerance_us": int(request.skew_tolerance_us),
        })
    else:
        raise ValueError(k_err_ipc_invalid)
    return {"schema": k_ipc_schema_version, "method": method, "request": js_common}


def decode_request(payload: Any) -> Tuple[str, Any]:
    """从 JSON 文档重建请求；字段缺失/类型不符一律拒绝。"""
    if not isinstance(payload, dict) or payload.get("schema") != k_ipc_schema_version:
        raise ValueError(k_err_ipc_invalid)
    str_method = payload.get("method")
    js = payload.get("request")
    if not isinstance(js, dict):
        raise ValueError(k_err_ipc_invalid)
    if not isinstance(js.get("manifest_files"), list):
        raise ValueError(k_err_ipc_invalid)
    v_files = tuple(_manifest_from_json(item) for item in js["manifest_files"])
    map_common = {
        "work_root": Path(_require_str(js.get("work_root"))),
        "manifest_files": v_files,
        "episode_index": _require_int(js.get("episode_index")),
        "window_start_us": _require_int(js.get("window_start_us")),
        "window_end_us": _require_int(js.get("window_end_us")),
        "max_image_edge": _require_int(js.get("max_image_edge")),
        "jpeg_quality": _require_int(js.get("jpeg_quality")),
        "task_id": _require_str(js.get("task_id")),
        "window_id": _require_str(js.get("window_id")),
        "source_package_id": _require_str(js.get("source_package_id")),
        "source_version": _require_int(js.get("source_version")),
        "raw_digest": _require_str(js.get("raw_digest")),
        "max_decoded_frames": _require_int(js.get("max_decoded_frames")),
        "max_video_bytes": _require_int(js.get("max_video_bytes")),
        "decode_timeout_ms": _require_int(js.get("decode_timeout_ms")),
        "preview_index_path": _require_str(js.get("preview_index_path")),
    }
    if str_method == "single":
        map_common.update({
            "camera_key": _require_str(js.get("camera_key")),
            "sample_period_us": _require_int(js.get("sample_period_us")),
            "max_output_frames": _require_int(js.get("max_output_frames")),
            "allow_camera_tail_us": _require_int(js.get("allow_camera_tail_us")),
            "pts_tolerance_us": _require_int(js.get("pts_tolerance_us")),
        })
        return str_method, media.MaterializeRequest(**map_common)
    if str_method == "sync":
        v_cameras = js.get("camera_keys")
        v_spans = js.get("segment_spans_us")
        if not isinstance(v_cameras, list) or not isinstance(v_spans, list):
            raise ValueError(k_err_ipc_invalid)
        map_common.update({
            "camera_keys": tuple(_require_str(item) for item in v_cameras),
            "segment_spans_us": tuple(
                (_require_int(pair[0]), _require_int(pair[1]))
                for pair in v_spans if isinstance(pair, list) and len(pair) == 2),
            "max_triplets": _require_int(js.get("max_triplets")),
            "pts_tolerance_us": _require_int(js.get("pts_tolerance_us")),
            "skew_tolerance_us": _require_int(js.get("skew_tolerance_us")),
        })
        if len(map_common["segment_spans_us"]) != len(v_spans):
            raise ValueError(k_err_ipc_invalid)
        return str_method, media.SyncMaterializeRequest(**map_common)
    raise ValueError(k_err_ipc_invalid)


def _frame_to_json(frame: media.MediaFrame) -> Dict[str, Any]:
    return {
        "evidence_id": frame.evidence_id,
        "camera_key": frame.camera_key,
        "source_frame_index": int(frame.source_frame_index),
        "source_time_us": int(frame.source_time_us),
        "media_pts_us": int(frame.media_pts_us),
        "jpeg": _b64_encode(frame.jpeg_bytes),
        "jpeg_sha256": frame.jpeg_sha256,
        "width": int(frame.width),
        "height": int(frame.height),
        "sample_time_us": frame.sample_time_us,
    }


def _frame_from_json(value: Any) -> media.MediaFrame:
    if not isinstance(value, dict):
        raise ValueError(k_err_ipc_invalid)
    return media.MediaFrame(
        evidence_id=_require_str(value.get("evidence_id")),
        camera_key=_require_str(value.get("camera_key")),
        source_frame_index=_require_int(value.get("source_frame_index")),
        source_time_us=_require_int(value.get("source_time_us")),
        media_pts_us=_require_int(value.get("media_pts_us")),
        jpeg_bytes=_b64_decode(value.get("jpeg")),
        jpeg_sha256=_require_str(value.get("jpeg_sha256")),
        width=_require_int(value.get("width")),
        height=_require_int(value.get("height")),
        sample_time_us=_require_optional_int(value.get("sample_time_us")),
    )


def _part_to_json(part: prompts.EvidencePart) -> Dict[str, Any]:
    if isinstance(part.content, protocol.InputImage):
        js_content = {"kind": "image", "jpeg": _b64_encode(part.content.jpeg_bytes)}
    elif isinstance(part.content, protocol.InputText):
        js_content = {"kind": "text", "text": part.content.text}
    else:
        raise ValueError(k_err_ipc_invalid)
    return {"evidence_id": part.evidence_id, "modality": part.modality,
            "content": js_content}


def _part_from_json(value: Any) -> prompts.EvidencePart:
    if not isinstance(value, dict) or not isinstance(value.get("content"), dict):
        raise ValueError(k_err_ipc_invalid)
    js_content = value["content"]
    if js_content.get("kind") == "image":
        content: Any = protocol.InputImage(jpeg_bytes=_b64_decode(js_content.get("jpeg")))
    elif js_content.get("kind") == "text":
        content = protocol.InputText(text=_require_str(js_content.get("text")))
    else:
        raise ValueError(k_err_ipc_invalid)
    return prompts.EvidencePart(
        evidence_id=_require_str(value.get("evidence_id")),
        modality=_require_str(value.get("modality")),
        content=content,
    )


def _sequence_from_json(value: Any, fn_item, *, max_items: int = k_max_ipc_frames
                        ) -> tuple:
    if not isinstance(value, list) or len(value) > max_items:
        raise ValueError(k_err_ipc_invalid)
    return tuple(fn_item(item) for item in value)


def _mappings_from_json(value: Any) -> tuple:
    if not isinstance(value, list) or len(value) > k_max_ipc_frames:
        raise ValueError(k_err_ipc_invalid)
    return tuple(_require_mapping(item) for item in value)


def encode_result(result: Any) -> Dict[str, Any]:
    """把物料化结果编码为 JSON 文档（子进程 -> 父进程）。"""
    v_frames = [_frame_to_json(frame) for frame in result.frames]
    v_parts = [_part_to_json(part) for part in result.evidence_parts]
    js_result = {
        "episode_index": int(result.episode_index),
        "window_start_us": int(result.window_start_us),
        "window_end_us": int(result.window_end_us),
        "episode_duration_us": int(result.episode_duration_us),
        "frames": v_frames,
        "evidence": [dict(item) for item in result.evidence],
        "evidence_parts": v_parts,
        "gaps": [dict(item) for item in result.gaps],
        "extractor_version": result.extractor_version,
        "codec_versions": {str(k): str(v) for k, v in result.codec_versions.items()},
        "total_jpeg_bytes": int(result.total_jpeg_bytes),
    }
    if isinstance(result, media.MaterializeResult):
        return {"schema": k_ipc_schema_version, "kind": "single",
                "result": {**js_result, "camera_key": result.camera_key}}
    if isinstance(result, media.SyncMaterializeResult):
        return {"schema": k_ipc_schema_version, "kind": "sync",
                "result": {**js_result,
                           "camera_keys": list(result.camera_keys),
                           "target_times_us": [int(v) for v in result.target_times_us]}}
    raise ValueError(k_err_ipc_invalid)


def decode_result(payload: Any) -> Any:
    """从子进程 JSON 结果重建物料化结果；只接受已知 dataclass 字段与有限类型。"""
    if not isinstance(payload, dict) or payload.get("schema") != k_ipc_schema_version:
        raise ValueError(k_err_ipc_invalid)
    str_kind = payload.get("kind")
    js = payload.get("result")
    if not isinstance(js, dict):
        raise ValueError(k_err_ipc_invalid)
    v_frames = _sequence_from_json(js.get("frames"), _frame_from_json)
    v_evidence = _mappings_from_json(js.get("evidence"))
    v_parts = _sequence_from_json(js.get("evidence_parts"), _part_from_json)
    v_gaps = _mappings_from_json(js.get("gaps"))
    js_codecs = js.get("codec_versions")
    if not isinstance(js_codecs, dict):
        raise ValueError(k_err_ipc_invalid)
    map_codecs = {_require_str(k): _require_str(v)
                  for k, v in js_codecs.items()}
    map_common = {
        "episode_index": _require_int(js.get("episode_index")),
        "window_start_us": _require_int(js.get("window_start_us")),
        "window_end_us": _require_int(js.get("window_end_us")),
        "episode_duration_us": _require_int(js.get("episode_duration_us")),
        "frames": v_frames,
        "evidence": v_evidence,
        "evidence_parts": v_parts,
        "gaps": v_gaps,
        "extractor_version": _require_str(js.get("extractor_version")),
        "codec_versions": map_codecs,
        "total_jpeg_bytes": _require_int(js.get("total_jpeg_bytes")),
    }
    if str_kind == "single":
        return media.MaterializeResult(
            **map_common, camera_key=_require_str(js.get("camera_key")))
    if str_kind == "sync":
        v_cameras = js.get("camera_keys")
        v_targets = js.get("target_times_us")
        if not isinstance(v_cameras, list) or not isinstance(v_targets, list):
            raise ValueError(k_err_ipc_invalid)
        return media.SyncMaterializeResult(
            **map_common,
            camera_keys=tuple(_require_str(item) for item in v_cameras),
            target_times_us=tuple(_require_int(item) for item in v_targets))
    raise ValueError(k_err_ipc_invalid)


def read_document(path_document: str, n_max_bytes: int = k_max_ipc_document_bytes
                  ) -> Any:
    """以 nofollow + 非阻塞打开 + 普通文件 + 大小上限读取 JSON 文档。

    `O_NONBLOCK` 必须出现在 `fstat` 之前：若子进程把结果路径换成 FIFO，阻塞式
    `os.open(O_RDONLY)` 会在父进程里永远等写端，根本到不了“拒绝非普通文件”。
    """
    flags = (os.O_RDONLY | getattr(os, "O_NOFOLLOW", 0)
             | getattr(os, "O_NONBLOCK", 0))
    try:
        fd = os.open(path_document, flags)
    except OSError as exc:
        raise ValueError(k_err_ipc_invalid) from exc
    try:
        st = os.fstat(fd)
        if not stat.S_ISREG(st.st_mode) or st.st_size > n_max_bytes:
            raise ValueError(k_err_ipc_invalid)
        chunks: List[bytes] = []
        n_total = 0
        while True:
            chunk = os.read(fd, 65536)
            if not chunk:
                break
            n_total += len(chunk)
            if n_total > n_max_bytes:
                raise ValueError(k_err_ipc_invalid)
            chunks.append(chunk)
    finally:
        os.close(fd)
    try:
        return json.loads(b"".join(chunks).decode("utf-8"))
    except (UnicodeDecodeError, json.JSONDecodeError) as exc:
        raise ValueError(k_err_ipc_invalid) from exc


def write_document(path_document: str, payload: Any) -> None:
    """以 owner-only 权限原子写出 JSON 文档。"""
    str_tmp = path_document + ".tmp"
    data = json.dumps(payload, ensure_ascii=False, separators=(",", ":")).encode("utf-8")
    if len(data) > k_max_ipc_document_bytes:
        raise ValueError(k_err_ipc_invalid)
    fd = os.open(str_tmp, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
    try:
        with os.fdopen(fd, "wb") as file_out:
            file_out.write(data)
    except OSError:
        try:
            os.unlink(str_tmp)
        except OSError:
            pass
        raise
    os.replace(str_tmp, path_document)


__all__ = [
    "decode_request",
    "decode_result",
    "encode_request",
    "encode_result",
    "k_err_ipc_invalid",
    "k_ipc_schema_version",
    "read_document",
    "write_document",
]
