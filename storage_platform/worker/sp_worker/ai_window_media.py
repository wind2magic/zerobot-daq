"""单集单路预览片段的离线、确定性物料化（无网络/无服务/无模型）。

边界与依据
----------
- 输入只来自调用方显式提供的已下载 Manifest 条目：`previews/index.json` 与目标相机
  预览 MP4。每条都要有相对路径、本地路径、SHA-256 与字节数；本地路径必须落在
  `work_root` 内，拒绝 URL、绝对路径、`..`、符号链接逃逸与清单外文件。
- 预览合同来自 `worker/sp_worker/converters.py::LeRobotV3PreviewConverter`：
  每集每路一个 H.264/yuv420p 片段，`-reset_timestamps 1` 从 0 开始；索引里有
  `frame_timestamps_us`（源 Episode 相对微秒，首帧为 0）、`duration_us`、
  `camera_durations_us` 与 `cameras`。本模块只支持这一合同。
- 集时间轴以索引的 `frame_timestamps_us` 为准（设计 §6.2）；实际媒体 PTS 只通过
  本地 ffprobe 读取（`-protocol_whitelist file,pipe`），并逐帧与索引时间比对。
  **没有 OpenCV PTS 回退、没有 fps 回退、没有按帧号重建、没有把首帧偏移静默归零。**
  索引缺失首帧 0 原点、PTS 缺失/倒退/与索引时间超差都返回 typed 错误。
- 只支持单路相机。多路相机必须由上层逐路调用再合并；本模块不伪造跨相机全局映射。
  相机在索引中缺失、窗口超出该路 `camera_durations_us`、窗口内没有任何真实帧都
  返回可区分错误，不生成黑帧/上一帧/其它视角。
- 采样：以 `window_start_us + n*sample_period_us` 为栅格，从真实帧时间轴选最近帧，
  等距取较早帧；同一真实帧只发送一次。帧按真实时间/索引升序返回；证据描述符与
  `EvidencePart` 按 `evidence_id` 排序，以匹配 `ai_prompts` 的冻结顺序。
- JPEG：OpenCV 等比缩小（不放大）到 `max_image_edge`，RGB 内容编码为 JPEG，无 EXIF；
  记录实际解码器/编码器版本与 JPEG SHA-256。相同版本/相同帧得到相同字节。
- 所有 ID 都是 32 位小写十六进制；`evidence_id` 由 task/window/camera/帧时间/JPEG
  摘要确定性派生。本模块不联网、不读密钥、不启动服务、不写现有转换器。
- ffprobe 是必需的本地预检/时间轴读取器；不做 OpenCV PTS 或 fps 回退。ffprobe 先读
  有界流元数据，再流式读取逐帧 PTS，超出硬上限即终止子进程。源分辨率/像素数、字节数、
  帧数和输出帧数都有模块级硬上限，调用参数不能把上限抬高。
- `decode_timeout_ms` 是协作式检查，不是硬实时截止：`cv2.read()` 本身无法被 Python
  超时中断。生产 Worker 必须在沙箱外层按 deadline 终止整个子进程/进程组；本模块的
  in-process kill 只覆盖自己启动的 ffprobe 子进程。

本模块只实现核心离线物料化；服务端 materialization 清单、上传、begin-call 和模型
调用不在范围内。
"""

from __future__ import annotations

import hashlib
import json
import math
import os
import re
import selectors
import signal
import subprocess
import time
from bisect import bisect_left
from collections.abc import Mapping, Sequence
from dataclasses import dataclass
from pathlib import Path
from typing import Any, Dict, List, Optional, Tuple

import cv2
import numpy as np

from . import ai_prompts as prompts
from . import ai_responses_protocol as protocol

k_extractor_version = "ai-materializer@1.0.0"

k_err_invalid_request = "ai_media_invalid_request"
k_err_manifest_duplicate = "ai_media_manifest_duplicate"
k_err_path_invalid = "ai_media_path_invalid"
k_err_path_escape = "ai_media_path_escape"
k_err_input_missing = "ai_media_input_missing"
k_err_input_size = "ai_media_input_size_mismatch"
k_err_input_hash = "ai_media_input_hash_mismatch"
k_err_index_missing = "ai_media_preview_index_missing"
k_err_index_corrupt = "ai_media_preview_index_corrupt"
k_err_index_source_mismatch = "ai_media_preview_source_mismatch"
k_err_episode_missing = "ai_media_episode_missing"
k_err_episode_duplicate = "ai_media_episode_duplicate"
k_err_camera_missing = "ai_media_camera_missing"
k_err_camera_gap = "ai_media_camera_gap"
k_err_window_invalid = "ai_media_window_invalid"
k_err_missing_frame_time_origin = "ai_media_missing_frame_time_origin"
k_err_frame_timestamps_invalid = "ai_media_frame_timestamps_invalid"
k_err_frame_count_mismatch = "ai_media_frame_count_mismatch"
k_err_missing_media_pts = "ai_media_missing_media_pts"
k_err_probe_unavailable = "ai_media_probe_unavailable"
k_err_probe_too_large = "ai_media_probe_output_too_large"
k_err_probe_corrupt = "ai_media_probe_output_invalid"
k_err_source_dimension = "ai_media_source_dimension_exceeded"
k_err_source_pixels = "ai_media_source_pixels_exceeded"
k_err_unsupported_codec = "ai_media_unsupported_codec"
k_err_unsupported_pix_fmt = "ai_media_unsupported_pix_fmt"
k_err_media_pts_not_increasing = "ai_media_media_pts_not_increasing"
k_err_media_pts_mismatch = "ai_media_media_pts_mismatch"
k_err_decode_open_failed = "ai_media_decode_open_failed"
k_err_decode_timeout = "ai_media_decode_timeout"
k_err_decode_frame_limit = "ai_media_decode_frame_limit"
k_err_window_gap = "ai_media_window_gap"
k_err_evidence_capacity = "ai_media_evidence_capacity_exceeded"
k_err_jpeg_encode_failed = "ai_media_jpeg_encode_failed"
# 同步三路整集 QC：共享时间轴、逐路 PTS 与跨相机偏斜、覆盖与三连组上限。
k_err_sync_cameras = "ai_media_sync_cameras_invalid"
k_err_sync_capacity = "ai_media_sync_capacity_exceeded"
k_err_sync_coverage = "ai_media_sync_coverage_incomplete"
k_err_sync_pts = "ai_media_sync_pts_invalid"
k_err_sync_skew = "ai_media_sync_skew_exceeded"
k_err_sync_tail = "ai_media_sync_camera_tail"

k_max_index_bytes = 8 * 1024 * 1024
k_max_probe_stdout_bytes = 64 * 1024
k_max_probe_line_bytes = 4096
k_max_camera_key_chars = 64
k_max_locator_chars = prompts.k_max_locator_chars
k_min_window_us = 1
k_max_window_us = 60 * 1_000_000
# 正式整集 QC 的名义相机尾部：只允许极小 metadata 尾部，且不超过一个观测帧间隔。
k_max_camera_tail_us = 50_000
k_min_sample_period_us = 100_000
k_max_sample_period_us = 10_000_000
k_min_image_edge = 224
k_max_image_edge = 1280
k_min_jpeg_quality = 50
k_max_jpeg_quality = 95
k_default_pts_tolerance_us = 100_000
# 同步三路整集 QC 的冻结同步预算：每个目标时间容差与跨相机偏斜都 <=50ms。
k_sync_pts_tolerance_us = 50_000
k_sync_skew_tolerance_us = 50_000
k_sync_max_triplets = 20
k_sync_max_cameras = 3
k_sync_max_episode_us = 20_000_000
# 剩余三连组槽位的确定性补采样：仅当相邻已选样本时间差 >1s 时二分最大间隙。
k_sync_fill_gap_us = 1_000_000
k_hard_max_source_dimension = 4096
k_hard_max_source_pixels = 3840 * 2160
k_hard_max_video_bytes = 512 * 1024 * 1024
k_hard_max_decoded_frames = 200_000
k_hard_max_output_frames = protocol.k_max_images
k_hard_max_decode_timeout_ms = 120_000
k_hard_max_pts_tolerance_us = 1_000_000

_k_re_id = re.compile(r"^[0-9a-f]{32}$")
_k_re_sha256 = re.compile(r"^[0-9a-f]{64}$")
_k_preview_index_path = "previews/index.json"
_k_preview_index_schema_version = 1


class AiWindowMediaError(Exception):
    """带稳定 code 的物料化错误；message 只含静态说明，不回显不可信正文。"""

    def __init__(self, code: str, message: str):
        super().__init__(f"{code}: {message}")
        self.code = code
        self.message = message


def _fail(code: str, message: str) -> None:
    raise AiWindowMediaError(code, message)


def _is_int(value: Any) -> bool:
    return isinstance(value, int) and not isinstance(value, bool)


def _is_safe_int(value: Any) -> bool:
    return _is_int(value) and 0 <= value <= protocol.k_max_safe_integer


def _require_id(value: Any, str_name: str) -> str:
    if not isinstance(value, str) or _k_re_id.fullmatch(value) is None:
        _fail(k_err_invalid_request, f"{str_name} must be 32 lowercase hex")
    return value


def _require_sha256(value: Any, str_name: str) -> str:
    if not isinstance(value, str) or _k_re_sha256.fullmatch(value) is None:
        _fail(k_err_invalid_request, f"{str_name} must be 64 lowercase hex")
    return value


@dataclass(frozen=True)
class ManifestFile:
    """已下载的可信 Manifest 条目；本地路径必须位于 work_root 内。"""

    path: str
    local_path: str
    sha256: str
    size_bytes: int


@dataclass(frozen=True)
class MaterializeRequest:
    """一个冻结窗口、单路相机的物料化请求。"""

    work_root: Path
    manifest_files: Sequence[ManifestFile]
    episode_index: int
    camera_key: str
    window_start_us: int
    window_end_us: int
    sample_period_us: int
    max_image_edge: int
    jpeg_quality: int
    task_id: str
    window_id: str
    source_package_id: str
    source_version: int
    raw_digest: str
    max_output_frames: int = protocol.k_max_images
    # 仅正式整集 QC 使用：窗口尾部允许的名义相机缺口上限；0 保持原有严格行为。
    allow_camera_tail_us: int = 0
    max_decoded_frames: int = 200_000
    max_video_bytes: int = 512 * 1024 * 1024
    decode_timeout_ms: int = 30_000
    pts_tolerance_us: int = k_default_pts_tolerance_us
    preview_index_path: str = _k_preview_index_path


@dataclass(frozen=True)
class MediaFrame:
    """一个实际解码并编码后的窗口帧。"""

    evidence_id: str
    camera_key: str
    source_frame_index: int
    source_time_us: int
    media_pts_us: int
    jpeg_bytes: bytes
    jpeg_sha256: str
    width: int
    height: int
    # 同步三路扩展：三连组共享的目标时间。旧单路物料化保持 None。
    sample_time_us: Optional[int] = None


@dataclass(frozen=True)
class MaterializeResult:
    """单路物料化结果；`evidence`/`evidence_parts` 已按 evidence_id 排序。"""

    episode_index: int
    camera_key: str
    window_start_us: int
    window_end_us: int
    episode_duration_us: int
    frames: Tuple[MediaFrame, ...]
    evidence: Tuple[Mapping[str, Any], ...]
    evidence_parts: Tuple[prompts.EvidencePart, ...]
    gaps: Tuple[Mapping[str, Any], ...]
    extractor_version: str
    codec_versions: Mapping[str, str]
    total_jpeg_bytes: int


@dataclass(frozen=True)
class SyncMaterializeRequest:
    """整个 episode 的三路同步物料化请求（claim schema v3 专用）。

    `camera_keys` 必须恰好是三个不同的相机键，顺序与平台授权的 `cameras` 数组
    完全一致。`segment_spans_us` 是既有固定 segment 的 `(start_us,end_us)` 时间对
    （point segment 两者相等）；每个 segment 至少要选到一个真实源帧。整集窗口为
    `[0,end_us)`；end 是 duration，天然 exclusive，允许 point 事件落在 0。
    """

    work_root: Path
    manifest_files: Sequence[ManifestFile]
    episode_index: int
    camera_keys: Tuple[str, ...]
    window_start_us: int
    window_end_us: int
    segment_spans_us: Tuple[Tuple[int, int], ...]
    max_image_edge: int
    jpeg_quality: int
    task_id: str
    window_id: str
    source_package_id: str
    source_version: int
    raw_digest: str
    max_triplets: int = k_sync_max_triplets
    pts_tolerance_us: int = k_sync_pts_tolerance_us
    skew_tolerance_us: int = k_sync_skew_tolerance_us
    max_decoded_frames: int = 200_000
    max_video_bytes: int = 512 * 1024 * 1024
    decode_timeout_ms: int = 30_000
    preview_index_path: str = _k_preview_index_path


@dataclass(frozen=True)
class SyncMaterializeResult:
    """三路同步物料化结果；frames/evidence 按时间升序、组内按授权相机顺序。"""

    episode_index: int
    camera_keys: Tuple[str, ...]
    window_start_us: int
    window_end_us: int
    episode_duration_us: int
    frames: Tuple[MediaFrame, ...]
    evidence: Tuple[Mapping[str, Any], ...]
    evidence_parts: Tuple[prompts.EvidencePart, ...]
    target_times_us: Tuple[int, ...]
    gaps: Tuple[Mapping[str, Any], ...]
    extractor_version: str
    codec_versions: Mapping[str, str]
    total_jpeg_bytes: int

    @property
    def triplet_count(self) -> int:
        return len(self.target_times_us)


def _resolve_manifest_path(str_path: str, str_local_path: str, path_root: Path) -> Path:
    """校验 Manifest 相对路径与本地路径，拒绝 URL/穿越/符号链接逃逸。"""
    if not isinstance(str_path, str) or not str_path or "\x00" in str_path:
        _fail(k_err_path_invalid, "manifest path is empty or contains NUL")
    if "://" in str_path or str_path.startswith(("http:", "https:", "file:")):
        _fail(k_err_path_invalid, "manifest path must not be a URL")
    if str_path.startswith("/") or str_path.startswith("\\"):
        _fail(k_err_path_invalid, "manifest path must be relative")
    v_parts = str_path.split("/")
    if any(part in ("", ".", "..") for part in v_parts):
        _fail(k_err_path_invalid, "manifest path contains traversal or empty segment")
    if not isinstance(str_local_path, str) or not str_local_path:
        _fail(k_err_path_invalid, "local_path is empty")
    path_candidate = Path(str_local_path)
    if not path_candidate.is_absolute():
        path_candidate = path_root / path_candidate
    try:
        path_resolved = path_candidate.resolve(strict=True)
    except (OSError, RuntimeError) as exc:
        raise AiWindowMediaError(
            k_err_input_missing, "local input file cannot be resolved") from exc
    if path_candidate.is_symlink():
        _fail(k_err_path_invalid, "local input must not be a symlink")
    try:
        path_resolved.relative_to(path_root)
    except ValueError as exc:
        raise AiWindowMediaError(
            k_err_path_escape, "local input escapes work_root") from exc
    if not path_resolved.is_file():
        _fail(k_err_input_missing, "local input is not a regular file")
    return path_resolved


def _hash_file(path_file: Path, n_max_bytes: int) -> Tuple[str, int]:
    """流式校验大小与 SHA-256；超限在读取前拒绝。"""
    try:
        n_size = path_file.stat().st_size
    except OSError as exc:
        raise AiWindowMediaError(k_err_input_missing,
                                 "input file stat failed") from exc
    if n_size > n_max_bytes:
        _fail(k_err_input_size, "input file exceeds configured byte limit")
    h_digest = hashlib.sha256()
    try:
        with path_file.open("rb") as file_in:
            for chunk in iter(lambda: file_in.read(1024 * 1024), b""):
                h_digest.update(chunk)
    except OSError as exc:
        raise AiWindowMediaError(k_err_input_missing,
                                 "input file read failed") from exc
    return h_digest.hexdigest(), n_size


def _build_manifest(
    v_files: Sequence[ManifestFile], path_root: Path
) -> Dict[str, Tuple[ManifestFile, Path]]:
    if isinstance(v_files, (str, bytes)) or not isinstance(v_files, Sequence):
        _fail(k_err_invalid_request, "manifest_files must be a sequence")
    if not v_files:
        _fail(k_err_invalid_request, "manifest_files is empty")
    map_out: Dict[str, Tuple[ManifestFile, Path]] = {}
    for item in v_files:
        if not isinstance(item, ManifestFile):
            _fail(k_err_invalid_request, "manifest entry must be ManifestFile")
        if item.path in map_out:
            _fail(k_err_manifest_duplicate, "manifest path is duplicated")
        _require_sha256(item.sha256, "manifest sha256")
        if not _is_safe_int(item.size_bytes):
            _fail(k_err_invalid_request, "manifest size_bytes is invalid")
        path_local = _resolve_manifest_path(item.path, item.local_path, path_root)
        map_out[item.path] = (item, path_local)
    return map_out


def _verify_manifest_file(
    item: ManifestFile, path_local: Path, n_max_bytes: int
) -> None:
    str_sha, n_size = _hash_file(path_local, n_max_bytes)
    if n_size != item.size_bytes:
        _fail(k_err_input_size, "manifest size does not match local file")
    if str_sha != item.sha256:
        _fail(k_err_input_hash, "manifest sha256 does not match local file")


def _read_verified_bytes(
    item: ManifestFile, path_local: Path, n_max_bytes: int
) -> bytes:
    _verify_manifest_file(item, path_local, n_max_bytes)
    try:
        return path_local.read_bytes()
    except OSError as exc:
        raise AiWindowMediaError(k_err_input_missing,
                                 "verified input read failed") from exc


def _parse_index(str_bytes: bytes) -> Mapping[str, Any]:
    try:
        js_index = json.loads(str_bytes.decode("utf-8"))
    except (UnicodeDecodeError, ValueError) as exc:
        raise AiWindowMediaError(
            k_err_index_corrupt, "preview index is not valid JSON") from exc
    if not isinstance(js_index, dict):
        _fail(k_err_index_corrupt, "preview index must be an object")
    if js_index.get("schema_version") != _k_preview_index_schema_version:
        _fail(k_err_index_corrupt, "unsupported preview index schema_version")
    return js_index


def _find_episode(js_index: Mapping[str, Any], n_episode: int) -> Mapping[str, Any]:
    v_episodes = js_index.get("episodes")
    if not isinstance(v_episodes, list):
        _fail(k_err_index_corrupt, "preview index episodes is invalid")
    v_matched = [item for item in v_episodes
                 if isinstance(item, dict) and item.get("episode_index") == n_episode]
    if not v_matched:
        _fail(k_err_episode_missing, "target episode is not in preview index")
    if len(v_matched) > 1:
        _fail(k_err_episode_duplicate, "target episode is duplicated in preview index")
    return v_matched[0]


def _episode_timestamps(js_episode: Mapping[str, Any]) -> Tuple[List[int], int]:
    n_frame_count = js_episode.get("frame_count")
    if not _is_safe_int(n_frame_count) or n_frame_count <= 0:
        _fail(k_err_frame_timestamps_invalid, "frame_count is invalid")
    v_raw = js_episode.get("frame_timestamps_us")
    if not isinstance(v_raw, list):
        _fail(k_err_missing_frame_time_origin,
              "preview index has no frame_timestamps_us origin")
    if len(v_raw) != n_frame_count:
        _fail(k_err_frame_timestamps_invalid,
              "frame_timestamps_us length does not match frame_count")
    v_times: List[int] = []
    n_prev = -1
    for n_index, value in enumerate(v_raw):
        if not _is_safe_int(value):
            _fail(k_err_frame_timestamps_invalid,
                  "frame_timestamps_us contains a non-integer")
        if n_index == 0:
            if value != 0:
                _fail(k_err_missing_frame_time_origin,
                      "frame_timestamps_us must start at zero")
        elif value <= n_prev:
            _fail(k_err_frame_timestamps_invalid,
                  "frame_timestamps_us must strictly increase")
        n_prev = value
        v_times.append(value)
    n_duration = js_episode.get("duration_us")
    if not _is_safe_int(n_duration) or n_duration <= 0:
        _fail(k_err_frame_timestamps_invalid, "duration_us is invalid")
    if n_duration != v_times[-1]:
        _fail(k_err_frame_timestamps_invalid,
              "duration_us must equal the last frame timestamp")
    return v_times, n_duration


def _camera_relative_path(js_episode: Mapping[str, Any], str_camera: str) -> str:
    js_cameras = js_episode.get("cameras")
    if not isinstance(js_cameras, dict):
        _fail(k_err_camera_missing, "preview index cameras is invalid")
    if str_camera not in js_cameras:
        _fail(k_err_camera_missing, "requested camera is not in preview index")
    str_rel = js_cameras.get(str_camera)
    if not isinstance(str_rel, str) or not str_rel:
        _fail(k_err_camera_missing, "requested camera has no preview path")
    return str_rel


def _camera_duration(js_episode: Mapping[str, Any], str_camera: str) -> Optional[int]:
    js_durations = js_episode.get("camera_durations_us")
    if not isinstance(js_durations, dict) or str_camera not in js_durations:
        return None
    n_value = js_durations.get(str_camera)
    if not _is_safe_int(n_value) or n_value <= 0:
        _fail(k_err_frame_timestamps_invalid, "camera duration is invalid")
    return n_value


def _ffprobe_local_cmd(path_video: Path, str_entries: str,
                       str_output: str) -> List[str]:
    """本地文件/管道协议白名单；不接受任意 ffprobe 输入协议。"""
    return [
        "ffprobe", "-v", "error",
        "-protocol_whitelist", "file,pipe",
        "-select_streams", "v:0",
        "-show_entries", str_entries,
        "-of", str_output,
        str(path_video),
    ]


# ffprobe 的进程组拓扑：独立使用本模块时 ffprobe 自建 session（原有行为，超时可
# killpg 自己的组）；在被父 Worker 用硬截止监管的解码子进程内，ffprobe 必须留在解码
# 子进程的进程组里，父进程才能按组把解码器与它派生的 ffprobe 一起清理。
_b_probe_detached_session = True


def enter_supervised_decoder_process() -> None:
    """由解码子进程入口调用：ffprobe 不再自建 session，改随解码子进程的组清理。

    这是显式的进程拓扑模式，不是安全沙箱声明。只在受父 Worker 硬截止监管的
    `ai_media_child` 中调用；直接使用 `ai_window_media` 的离线调用方保持默认的
    独立 ffprobe 进程组与原有超时行为。
    """
    global _b_probe_detached_session
    _b_probe_detached_session = False


def _kill_probe(proc: subprocess.Popen) -> None:
    """终止本次 ffprobe；仅用于本模块自己启动的子进程。

    Note:
        默认（独立 session）按 ffprobe 自己的进程组 killpg，保留原有超时语义；在
        受监管的解码子进程里只杀直接 ffprobe，绝不能 killpg——否则会把解码子进程
        自己所在的组（也就是自己）一起杀掉。该模式下的组级清理由父 Worker 负责。
    """
    if _b_probe_detached_session:
        try:
            os.killpg(os.getpgid(proc.pid), signal.SIGKILL)
        except (ProcessLookupError, PermissionError):
            pass
        except OSError:
            try:
                proc.kill()
            except OSError:
                pass
    else:
        try:
            proc.kill()
        except OSError:
            pass
    try:
        proc.wait(timeout=1.0)
    except (subprocess.TimeoutExpired, OSError):
        pass


def _run_bounded_stdout(v_cmd: Sequence[str], n_max_bytes: int,
                        f_deadline: float) -> bytes:
    """有界捕获本地 ffprobe stdout；stderr 丢弃，超限/超时终止进程组。"""
    if f_deadline - time.monotonic() <= 0:
        _fail(k_err_decode_timeout, "probe deadline already exceeded")
    try:
        proc = subprocess.Popen(
            list(v_cmd), stdin=subprocess.DEVNULL,
            stdout=subprocess.PIPE, stderr=subprocess.DEVNULL,
            start_new_session=_b_probe_detached_session,
        )
    except FileNotFoundError as exc:
        raise AiWindowMediaError(
            k_err_probe_unavailable, "ffprobe is not installed") from exc
    except OSError as exc:
        raise AiWindowMediaError(
            k_err_probe_unavailable, "ffprobe cannot be started") from exc
    buf = bytearray()
    selector = selectors.DefaultSelector()
    selector.register(proc.stdout, selectors.EVENT_READ)
    b_ok = False
    try:
        while True:
            f_remaining = f_deadline - time.monotonic()
            if f_remaining <= 0:
                _fail(k_err_decode_timeout, "ffprobe metadata deadline exceeded")
            v_events = selector.select(f_remaining)
            if not v_events:
                _fail(k_err_decode_timeout, "ffprobe metadata deadline exceeded")
            chunk = os.read(proc.stdout.fileno(), 64 * 1024)
            if not chunk:
                break
            buf.extend(chunk)
            if len(buf) > n_max_bytes:
                _fail(k_err_probe_too_large, "ffprobe metadata output exceeds limit")
        f_remaining = max(0.0, f_deadline - time.monotonic())
        n_return = proc.wait(timeout=f_remaining)
        if n_return != 0:
            _fail(k_err_probe_corrupt, "ffprobe metadata failed")
        b_ok = True
        return bytes(buf)
    except subprocess.TimeoutExpired as exc:
        raise AiWindowMediaError(
            k_err_decode_timeout, "ffprobe metadata deadline exceeded") from exc
    finally:
        selector.close()
        if not b_ok:
            _kill_probe(proc)
        try:
            proc.stdout.close()
        except OSError:
            pass


def _probe_stream_info(path_video: Path,
                       f_deadline: float) -> Mapping[str, Any]:
    """读取有界流元数据；用于在帧分配/解码前检查分辨率与声明帧数。"""
    str_raw = _run_bounded_stdout(
        _ffprobe_local_cmd(
            path_video,
            "stream=codec_name,width,height,pix_fmt,nb_frames",
            "json",
        ),
        k_max_probe_stdout_bytes,
        f_deadline,
    )
    try:
        js_probe = json.loads(str_raw.decode("utf-8"))
    except (UnicodeDecodeError, ValueError) as exc:
        raise AiWindowMediaError(
            k_err_probe_corrupt, "ffprobe stream metadata is not JSON") from exc
    v_streams = js_probe.get("streams")
    if not isinstance(v_streams, list) or len(v_streams) != 1:
        _fail(k_err_probe_corrupt, "ffprobe must return exactly one video stream")
    js_stream = v_streams[0]
    if not isinstance(js_stream, dict):
        _fail(k_err_probe_corrupt, "ffprobe video stream is invalid")
    return js_stream


def _append_probe_pts(v_pts: List[int], str_line: bytes) -> None:
    try:
        str_value = str_line.decode("ascii").strip().split(",", 1)[0]
        f_seconds = float(str_value)
    except (UnicodeDecodeError, ValueError) as exc:
        raise AiWindowMediaError(
            k_err_missing_media_pts, "ffprobe frame PTS is missing") from exc
    if not math.isfinite(f_seconds) or f_seconds < 0:
        _fail(k_err_missing_media_pts, "ffprobe frame PTS is invalid")
    n_pts = int(round(f_seconds * 1_000_000.0))
    if v_pts and n_pts <= v_pts[-1]:
        _fail(k_err_media_pts_not_increasing,
              "ffprobe media PTS is not strictly increasing")
    v_pts.append(n_pts)


def _probe_frame_pts_us(path_video: Path, f_deadline: float,
                        n_max_frames: int) -> List[int]:
    """流式读取逐帧 PTS；超过帧数/行长/总时限即终止，不把整份输出读入内存。"""
    if f_deadline - time.monotonic() <= 0:
        _fail(k_err_decode_timeout, "frame PTS probe deadline already exceeded")
    v_cmd = [
        "ffprobe", "-v", "error",
        "-protocol_whitelist", "file,pipe",
        "-select_streams", "v:0",
        "-show_entries", "frame=best_effort_timestamp_time",
        "-of", "default=noprint_wrappers=1:nokey=1",
        str(path_video),
    ]
    try:
        proc = subprocess.Popen(
            v_cmd, stdin=subprocess.DEVNULL,
            stdout=subprocess.PIPE, stderr=subprocess.DEVNULL,
            start_new_session=_b_probe_detached_session,
        )
    except FileNotFoundError as exc:
        raise AiWindowMediaError(
            k_err_probe_unavailable, "ffprobe is not installed") from exc
    except OSError as exc:
        raise AiWindowMediaError(
            k_err_probe_unavailable, "ffprobe cannot be started") from exc
    v_pts: List[int] = []
    buf = bytearray()
    selector = selectors.DefaultSelector()
    selector.register(proc.stdout, selectors.EVENT_READ)
    b_ok = False
    try:
        while True:
            f_remaining = f_deadline - time.monotonic()
            if f_remaining <= 0:
                _fail(k_err_decode_timeout, "frame PTS probe deadline exceeded")
            v_events = selector.select(f_remaining)
            if not v_events:
                _fail(k_err_decode_timeout, "frame PTS probe deadline exceeded")
            chunk = os.read(proc.stdout.fileno(), 64 * 1024)
            if not chunk:
                break
            buf.extend(chunk)
            while True:
                n_pos = buf.find(b"\n")
                if n_pos < 0:
                    break
                str_line = bytes(buf[:n_pos])
                del buf[:n_pos + 1]
                if str_line.strip():
                    _append_probe_pts(v_pts, str_line)
                if len(v_pts) > n_max_frames:
                    _fail(k_err_decode_frame_limit,
                          "ffprobe frame count exceeds hard cap")
            if len(buf) > k_max_probe_line_bytes:
                _fail(k_err_probe_too_large, "ffprobe frame PTS line exceeds limit")
        if buf.strip():
            _append_probe_pts(v_pts, bytes(buf))
        if len(v_pts) > n_max_frames:
            _fail(k_err_decode_frame_limit, "ffprobe frame count exceeds hard cap")
        f_remaining = max(0.0, f_deadline - time.monotonic())
        n_return = proc.wait(timeout=f_remaining)
        if n_return != 0:
            _fail(k_err_probe_corrupt, "ffprobe frame PTS failed")
        if not v_pts:
            _fail(k_err_missing_media_pts, "ffprobe returned no frames")
        b_ok = True
        return v_pts
    except subprocess.TimeoutExpired as exc:
        raise AiWindowMediaError(
            k_err_decode_timeout, "frame PTS probe deadline exceeded") from exc
    finally:
        selector.close()
        if not b_ok:
            _kill_probe(proc)
        try:
            proc.stdout.close()
        except OSError:
            pass


def _sample_frame_indices(
    v_times: Sequence[int],
    n_start_us: int,
    n_end_us: int,
    n_sample_period_us: int,
    n_max_frames: int,
) -> List[int]:
    n_first = bisect_left(v_times, n_start_us)
    n_last = bisect_left(v_times, n_end_us)
    if n_first >= n_last:
        _fail(k_err_window_gap, "window contains no real frame")
    set_selected = set()
    n_grid = n_start_us
    while n_grid < n_end_us:
        n_pos = bisect_left(v_times, n_grid, n_first, n_last)
        v_candidates = []
        if n_pos < n_last:
            v_candidates.append(n_pos)
        if n_pos > n_first:
            v_candidates.append(n_pos - 1)
        if not v_candidates:
            _fail(k_err_window_gap, "sampling grid has no real frame")
        n_best = min(v_candidates,
                     key=lambda n_idx: (abs(v_times[n_idx] - n_grid), v_times[n_idx]))
        set_selected.add(n_best)
        n_grid += n_sample_period_us
    if len(set_selected) > n_max_frames:
        _fail(k_err_evidence_capacity,
              "sampled frame count exceeds max_output_frames")
    return sorted(set_selected)


def _resize_bgr(frame: np.ndarray, n_max_edge: int) -> np.ndarray:
    if not hasattr(frame, "shape") or len(frame.shape) < 2:
        _fail(k_err_jpeg_encode_failed, "decoded frame shape is invalid")
    n_height, n_width = int(frame.shape[0]), int(frame.shape[1])
    if n_height <= 0 or n_width <= 0:
        _fail(k_err_jpeg_encode_failed, "decoded frame is empty")
    n_long = max(n_height, n_width)
    if n_long <= n_max_edge:
        return frame
    f_scale = float(n_max_edge) / float(n_long)
    n_new_w = max(1, int(round(n_width * f_scale)))
    n_new_h = max(1, int(round(n_height * f_scale)))
    return cv2.resize(frame, (n_new_w, n_new_h), interpolation=cv2.INTER_AREA)


def _encode_jpeg(frame_bgr: np.ndarray, n_quality: int) -> Tuple[bytes, int, int]:
    n_height, n_width = int(frame_bgr.shape[0]), int(frame_bgr.shape[1])
    try:
        b_ok, arr_buf = cv2.imencode(
            ".jpg", frame_bgr,
            [int(cv2.IMWRITE_JPEG_QUALITY), int(n_quality)],
        )
    except cv2.error as exc:
        raise AiWindowMediaError(
            k_err_jpeg_encode_failed, "JPEG encoding failed") from exc
    if not b_ok:
        _fail(k_err_jpeg_encode_failed, "JPEG encoding failed")
    return arr_buf.tobytes(), n_width, n_height


def _evidence_id(
    str_task_id: str,
    str_window_id: str,
    str_camera: str,
    n_frame_index: int,
    n_source_time_us: int,
    n_media_pts_us: int,
    str_jpeg_sha256: str,
) -> str:
    str_material = (
        f"{str_task_id}|{str_window_id}|{str_camera}|{n_frame_index}|"
        f"{n_source_time_us}|{n_media_pts_us}|{str_jpeg_sha256}"
    )
    return hashlib.sha256(str_material.encode("utf-8")).hexdigest()[:32]


def _locator(str_camera: str, n_frame_index: int, n_source_time_us: int,
             n_media_pts_us: int) -> str:
    str_value = (f"camera={str_camera};frame={n_frame_index};"
                 f"time_us={n_source_time_us};pts_us={n_media_pts_us}")
    if len(str_value) > k_max_locator_chars:
        _fail(k_err_invalid_request,
              "evidence locator exceeds ai_prompts locator limit")
    return str_value


def materialize_preview_segment(request: MaterializeRequest) -> MaterializeResult:
    """按冻结窗口物料化单路预览片段；失败抛 `AiWindowMediaError`。"""
    if not isinstance(request, MaterializeRequest):
        _fail(k_err_invalid_request, "request must be MaterializeRequest")
    if not isinstance(request.work_root, Path):
        _fail(k_err_invalid_request, "work_root must be a Path")
    try:
        path_root = request.work_root.resolve(strict=True)
    except (OSError, RuntimeError) as exc:
        raise AiWindowMediaError(
            k_err_invalid_request, "work_root cannot be resolved") from exc
    if not path_root.is_dir():
        _fail(k_err_invalid_request, "work_root is not a directory")
    _require_id(request.task_id, "task_id")
    _require_id(request.window_id, "window_id")
    if not isinstance(request.source_package_id, str) or not request.source_package_id:
        _fail(k_err_invalid_request, "source_package_id is empty")
    if len(request.source_package_id) > 256:
        _fail(k_err_invalid_request, "source_package_id is too long")
    if not _is_safe_int(request.source_version) or request.source_version <= 0:
        _fail(k_err_invalid_request, "source_version is invalid")
    _require_sha256(request.raw_digest, "raw_digest")
    if not _is_safe_int(request.episode_index):
        _fail(k_err_invalid_request, "episode_index is invalid")
    if not isinstance(request.camera_key, str) or not request.camera_key:
        _fail(k_err_invalid_request, "camera_key is empty")
    if any(ord(ch) < 0x20 or ord(ch) == 0x7F for ch in request.camera_key):
        _fail(k_err_invalid_request, "camera_key contains control characters")
    if len(request.camera_key) > k_max_camera_key_chars:
        _fail(k_err_invalid_request,
              "camera_key is too long for a single-camera materialization")
    if not _is_safe_int(request.window_start_us) or \
            not _is_safe_int(request.window_end_us) or \
            request.window_start_us >= request.window_end_us:
        _fail(k_err_window_invalid, "window start/end is invalid")
    if request.window_end_us - request.window_start_us > k_max_window_us:
        _fail(k_err_window_invalid, "window exceeds maximum duration")
    if not _is_safe_int(request.sample_period_us) or \
            not k_min_sample_period_us <= request.sample_period_us <= \
            k_max_sample_period_us:
        _fail(k_err_invalid_request, "sample_period_us is out of range")
    if not _is_safe_int(request.max_image_edge) or \
            not k_min_image_edge <= request.max_image_edge <= k_max_image_edge:
        _fail(k_err_invalid_request, "max_image_edge is out of range")
    if not _is_safe_int(request.jpeg_quality) or \
            not k_min_jpeg_quality <= request.jpeg_quality <= k_max_jpeg_quality:
        _fail(k_err_invalid_request, "jpeg_quality is out of range")
    if not _is_safe_int(request.max_output_frames) or \
            not 1 <= request.max_output_frames <= k_hard_max_output_frames:
        _fail(k_err_invalid_request, "max_output_frames is out of range")
    if not _is_safe_int(request.allow_camera_tail_us) or \
            not 0 <= request.allow_camera_tail_us <= k_max_camera_tail_us:
        _fail(k_err_invalid_request, "allow_camera_tail_us is out of range")
    if not _is_safe_int(request.max_decoded_frames) or \
            not 0 < request.max_decoded_frames <= k_hard_max_decoded_frames:
        _fail(k_err_invalid_request, "max_decoded_frames is out of range")
    if not _is_safe_int(request.max_video_bytes) or \
            not 0 < request.max_video_bytes <= k_hard_max_video_bytes:
        _fail(k_err_invalid_request, "max_video_bytes is out of range")
    if not _is_safe_int(request.decode_timeout_ms) or \
            not 0 < request.decode_timeout_ms <= k_hard_max_decode_timeout_ms:
        _fail(k_err_invalid_request, "decode_timeout_ms is out of range")
    if not _is_safe_int(request.pts_tolerance_us) or \
            not 0 <= request.pts_tolerance_us <= k_hard_max_pts_tolerance_us:
        _fail(k_err_invalid_request, "pts_tolerance_us is out of range")

    map_manifest = _build_manifest(request.manifest_files, path_root)
    if request.preview_index_path not in map_manifest:
        _fail(k_err_index_missing, "preview index is not in the manifest")
    item_index, path_index = map_manifest[request.preview_index_path]
    str_index_bytes = _read_verified_bytes(item_index, path_index, k_max_index_bytes)
    js_index = _parse_index(str_index_bytes)
    js_source = js_index.get("source")
    if not isinstance(js_source, dict):
        _fail(k_err_index_source_mismatch, "preview index source is invalid")
    if js_source.get("package_id") != request.source_package_id or \
            js_source.get("version") != request.source_version or \
            js_source.get("raw_digest") != request.raw_digest:
        _fail(k_err_index_source_mismatch,
              "preview index source does not match the frozen request")
    js_episode = _find_episode(js_index, request.episode_index)
    v_times, n_episode_duration = _episode_timestamps(js_episode)
    if len(v_times) > request.max_decoded_frames:
        _fail(k_err_decode_frame_limit,
              "declared frame count exceeds max_decoded_frames")
    if request.window_end_us > n_episode_duration:
        _fail(k_err_window_invalid, "window exceeds episode duration")
    str_camera_path = _camera_relative_path(js_episode, request.camera_key)
    n_camera_duration = _camera_duration(js_episode, request.camera_key)
    n_grid_end_us = request.window_end_us
    if n_camera_duration is not None:
        n_tail_us = request.window_end_us - n_camera_duration
        if n_tail_us > 0:
            # 只允许正式整集 QC 显式声明的极小名义尾部；0 时保持原有严格拒绝。
            if n_tail_us > request.allow_camera_tail_us:
                _fail(k_err_camera_gap,
                      "window exceeds this camera's preview duration")
            if len(v_times) < 2:
                _fail(k_err_camera_gap,
                      "camera tail has no observed frame interval budget")
            n_interval_us = v_times[-1] - v_times[-2]
            if n_interval_us <= 0 or n_tail_us > n_interval_us:
                _fail(k_err_camera_gap,
                      "camera tail exceeds one observed frame interval")
            n_grid_end_us = n_camera_duration
        else:
            n_grid_end_us = min(request.window_end_us, n_camera_duration)
    if str_camera_path not in map_manifest:
        _fail(k_err_input_missing, "camera preview is not in the manifest")
    item_video, path_video = map_manifest[str_camera_path]
    _verify_manifest_file(item_video, path_video, request.max_video_bytes)

    v_selected = _sample_frame_indices(
        v_times, request.window_start_us, n_grid_end_us,
        request.sample_period_us, request.max_output_frames)
    map_selected = {n_idx: n_pos for n_pos, n_idx in enumerate(v_selected)}

    f_deadline = time.monotonic() + (request.decode_timeout_ms / 1000.0)
    js_stream = _probe_stream_info(path_video, f_deadline)
    n_width = js_stream.get("width")
    n_height = js_stream.get("height")
    if not _is_safe_int(n_width) or not _is_safe_int(n_height) or \
            n_width <= 0 or n_height <= 0:
        _fail(k_err_probe_corrupt, "ffprobe stream dimensions are invalid")
    if n_width > k_hard_max_source_dimension or \
            n_height > k_hard_max_source_dimension:
        _fail(k_err_source_dimension,
              "source video dimension exceeds hard cap")
    if n_width * n_height > k_hard_max_source_pixels:
        _fail(k_err_source_pixels,
              "source video pixel count exceeds hard cap")
    if js_stream.get("codec_name") != "h264":
        _fail(k_err_unsupported_codec,
              "only local H.264 preview clips are supported")
    if js_stream.get("pix_fmt") != "yuv420p":
        _fail(k_err_unsupported_pix_fmt,
              "only yuv420p preview clips are supported")
    str_declared_frames = "" if js_stream.get("nb_frames") is None else \
        str(js_stream.get("nb_frames")).strip()
    if str_declared_frames not in {"", "N/A", "N/A?", "0"}:
        try:
            n_declared = int(str_declared_frames)
        except (TypeError, ValueError) as exc:
            raise AiWindowMediaError(
                k_err_probe_corrupt, "ffprobe nb_frames is invalid") from exc
        if n_declared <= 0:
            _fail(k_err_probe_corrupt, "ffprobe nb_frames is not positive")
        if n_declared > request.max_decoded_frames:
            _fail(k_err_decode_frame_limit,
                  "declared media frame count exceeds hard cap")
        if n_declared != len(v_times):
            _fail(k_err_frame_count_mismatch,
                  "declared media frame count does not match preview index")
    v_pts = _probe_frame_pts_us(path_video, f_deadline,
                                request.max_decoded_frames)
    if len(v_pts) != len(v_times):
        _fail(k_err_frame_count_mismatch,
              "media frame count does not match preview index")
    cap = cv2.VideoCapture(str(path_video))
    if not cap.isOpened():
        cap.release()
        _fail(k_err_decode_open_failed, "video decoder cannot open preview")
    v_frames: List[Optional[np.ndarray]] = [None] * len(v_selected)
    v_frame_pts: List[int] = [0] * len(v_selected)
    n_ordinal = 0
    try:
        while True:
            if time.monotonic() > f_deadline:
                _fail(k_err_decode_timeout, "decoder deadline exceeded")
            b_ok, frame = cap.read()
            if not b_ok:
                break
            if n_ordinal >= len(v_times):
                _fail(k_err_frame_count_mismatch,
                      "video has more frames than preview index")
            n_pts = v_pts[n_ordinal]
            if abs(n_pts - v_times[n_ordinal]) > request.pts_tolerance_us:
                _fail(k_err_media_pts_mismatch,
                      "media PTS does not match the episode frame timeline")
            n_pos = map_selected.get(n_ordinal)
            if n_pos is not None:
                v_frames[n_pos] = frame
                v_frame_pts[n_pos] = n_pts
            n_ordinal += 1
            if n_ordinal > request.max_decoded_frames:
                _fail(k_err_decode_frame_limit,
                      "decoded frame count exceeds max_decoded_frames")
    finally:
        cap.release()
    if n_ordinal != len(v_times):
        _fail(k_err_frame_count_mismatch,
              "decoded frame count does not match preview index")
    v_out_frames: List[MediaFrame] = []
    set_ids = set()
    for n_pos, n_idx in enumerate(v_selected):
        if time.monotonic() > f_deadline:
            _fail(k_err_decode_timeout, "decoder/encoder deadline exceeded")
        frame = v_frames[n_pos]
        if frame is None:
            _fail(k_err_window_gap, "selected frame was not decoded")
        frame_resized = _resize_bgr(frame, request.max_image_edge)
        jpeg_bytes, n_width, n_height = _encode_jpeg(
            frame_resized, request.jpeg_quality)
        str_jpeg_sha = hashlib.sha256(jpeg_bytes).hexdigest()
        n_time_us = v_times[n_idx]
        n_pts_us = v_frame_pts[n_pos]
        str_evidence = _evidence_id(
            request.task_id, request.window_id, request.camera_key,
            n_idx, n_time_us, n_pts_us, str_jpeg_sha)
        if str_evidence in set_ids:
            _fail(k_err_invalid_request, "evidence_id collision")
        set_ids.add(str_evidence)
        v_out_frames.append(MediaFrame(
            evidence_id=str_evidence,
            camera_key=request.camera_key,
            source_frame_index=n_idx,
            source_time_us=n_time_us,
            media_pts_us=n_pts_us,
            jpeg_bytes=jpeg_bytes,
            jpeg_sha256=str_jpeg_sha,
            width=n_width,
            height=n_height,
        ))
    if not v_out_frames:
        _fail(k_err_window_gap, "no materialized frame in window")

    v_sorted_frames = sorted(v_out_frames, key=lambda item: item.evidence_id)
    v_evidence: List[Mapping[str, Any]] = []
    v_parts: List[prompts.EvidencePart] = []
    for frame in v_sorted_frames:
        str_locator = _locator(
            frame.camera_key, frame.source_frame_index,
            frame.source_time_us, frame.media_pts_us)
        v_evidence.append({
            "evidence_id": frame.evidence_id,
            "modality": "frame",
            "time_us": frame.source_time_us,
            "locator": str_locator,
        })
        v_parts.append(prompts.EvidencePart(
            evidence_id=frame.evidence_id,
            modality="frame",
            content=protocol.InputImage(frame.jpeg_bytes),
        ))
    # 显式让 ai_prompts 冻结同一清单，提前拒绝格式/顺序问题。
    try:
        prompts.build_annotation_prompt(
            episode_id=str(request.episode_index),
            window_id=request.window_id,
            window_start_us=request.window_start_us,
            window_end_us=request.window_end_us,
            allowed_labels={"interval": {"9" * 32}, "point": ()},
            evidence=v_evidence,
            label_names={"9" * 32: "validation"},
        )
    except prompts.AiPromptError as exc:
        raise AiWindowMediaError(
            k_err_invalid_request,
            f"evidence manifest rejected by ai_prompts: {exc.code}") from exc

    v_codec: Dict[str, str] = {
        "decoder": "opencv-python",
        "opencv": str(cv2.__version__),
        "numpy": str(np.__version__),
        "pts_source": "ffprobe",
    }
    return MaterializeResult(
        episode_index=request.episode_index,
        camera_key=request.camera_key,
        window_start_us=request.window_start_us,
        window_end_us=request.window_end_us,
        episode_duration_us=n_episode_duration,
        frames=tuple(v_out_frames),
        evidence=tuple(v_evidence),
        evidence_parts=tuple(v_parts),
        gaps=(),
        extractor_version=k_extractor_version,
        codec_versions=v_codec,
        total_jpeg_bytes=sum(len(frame.jpeg_bytes) for frame in v_out_frames),
    )


def _select_sync_target_indices(
    v_times: Sequence[int],
    n_start_us: int,
    n_end_us: int,
    v_spans: Sequence[Tuple[int, int]],
    n_tolerance_us: int,
    n_max_targets: int,
) -> Tuple[Tuple[int, int], ...]:
    """从共享权威帧轴上选真实帧目标：必需覆盖 + 最大间隙确定性补采样。

    返回按 `sample_time_us` 升序、严格去重的 `(frame_index, sample_time_us)`：

    - 起点取 `>= start` 的第一个真实帧；终点取 `< end` 的最后一个真实帧。
    - point segment（start==end）选最接近该源时间的真实帧（偏差 <= tolerance），
      但三连组的目标采样时间必须精确等于 point 时刻，以满足服务端 point 覆盖。
    - interval segment 优先取区间内真实帧；区间短到没有整帧时，允许取与任一
      端点的偏差 <= tolerance 的真实帧，采样时间使用该真实帧时间。
    - 必需样本之后，若仍有三连组槽位，按 sample_time 最大间隙二分插入真实帧；
      相邻样本差 <=1s 或无未选真实帧时停止。只增不减，绝不因预算丢弃必需样本。
    """
    n_first = bisect_left(v_times, n_start_us)
    n_last = bisect_left(v_times, n_end_us) - 1
    if n_first >= len(v_times) or v_times[n_first] >= n_end_us or \
            n_first > n_last or n_last < 0:
        _fail(k_err_window_gap, "sync window has no real frame")
    map_sample_time: Dict[int, int] = {}

    def _add_target(n_idx: int, n_sample_time_us: int) -> None:
        n_existing = map_sample_time.get(n_sample_time_us)
        if n_existing is None:
            map_sample_time[n_sample_time_us] = n_idx
        elif v_times[n_idx] == n_sample_time_us and \
                v_times[n_existing] != n_sample_time_us:
            # 同一采样时刻优先绑定真实帧时间恰好等于它的索引。
            map_sample_time[n_sample_time_us] = n_idx

    _add_target(n_first, v_times[n_first])
    _add_target(n_last, v_times[n_last])
    for tpl_span in v_spans:
        if not isinstance(tpl_span, tuple) or len(tpl_span) != 2:
            _fail(k_err_invalid_request, "segment span is invalid")
        n_seg_start, n_seg_end = tpl_span
        if not _is_safe_int(n_seg_start) or not _is_safe_int(n_seg_end) or \
                not n_start_us <= n_seg_start <= n_seg_end <= n_end_us:
            _fail(k_err_sync_coverage, "segment span is outside the window")
        if n_seg_start == n_seg_end:
            # point 事件必须严格位于 end-exclusive 窗口内；start=0 合法。
            if n_seg_start >= n_end_us:
                _fail(k_err_sync_coverage, "point event is not before duration")
            n_pos = bisect_left(v_times, n_seg_start)
            v_candidates = []
            if n_pos < len(v_times):
                v_candidates.append(n_pos)
            if n_pos > 0:
                v_candidates.append(n_pos - 1)
            if not v_candidates:
                _fail(k_err_sync_coverage, "point event has no candidate frame")
            n_best = min(
                v_candidates,
                key=lambda n_i: (abs(v_times[n_i] - n_seg_start), v_times[n_i]))
            if not n_start_us <= v_times[n_best] < n_end_us:
                _fail(k_err_sync_coverage, "point frame is outside the window")
            if abs(v_times[n_best] - n_seg_start) > n_tolerance_us:
                _fail(k_err_sync_coverage,
                      "point event has no frame within tolerance")
            _add_target(n_best, n_seg_start)
            continue
        n_lo = bisect_left(v_times, n_seg_start)
        n_hi = bisect_left(v_times, n_seg_end)
        if n_lo < n_hi:
            n_mid = (n_seg_start + n_seg_end) // 2
            n_pos = bisect_left(v_times, n_mid, n_lo, n_hi)
            v_candidates = []
            if n_pos < n_hi:
                v_candidates.append(n_pos)
            if n_pos > n_lo:
                v_candidates.append(n_pos - 1)
            n_best = min(
                v_candidates,
                key=lambda n_i: (abs(v_times[n_i] - n_mid), v_times[n_i]))
            # 普通区间内存在真实帧时必须直接加入其最近采样，绝不能依赖后续
            # 间隙补采样来“碰巧”覆盖该 segment。
            _add_target(n_best, v_times[n_best])
            continue
        else:
            n_pos = bisect_left(v_times, n_seg_start)
            v_candidates = []
            if n_pos < len(v_times):
                v_candidates.append(n_pos)
            if n_pos > 0:
                v_candidates.append(n_pos - 1)
            if not v_candidates:
                _fail(k_err_sync_coverage,
                      "short segment has no candidate frame")
            n_best = min(
                v_candidates,
                key=lambda n_i: (
                    min(abs(v_times[n_i] - n_seg_start),
                        abs(v_times[n_i] - n_seg_end)),
                    v_times[n_i]))
            # 区间内没有真实帧：仍可用最近真实帧，但目标采样时间必须落在
            # [start,end) 内（服务端 interval 覆盖语义），且真实帧偏离 <= 容差。
            n_sample_time = min(max(v_times[n_best], n_seg_start),
                                n_seg_end - 1)
            if abs(v_times[n_best] - n_sample_time) > n_tolerance_us:
                _fail(k_err_sync_coverage,
                      "short segment has no frame within tolerance")
            if not n_start_us <= n_sample_time < n_end_us:
                _fail(k_err_sync_coverage,
                      "short segment sample is outside the window")
            _add_target(n_best, n_sample_time)
            continue
    if len(map_sample_time) > n_max_targets:
        _fail(k_err_sync_capacity,
              "sync sample groups exceed max_triplets")

    # 用剩余槽位按最大 sample-time 间隙确定性补采样；同一最大间隙取最左。
    while len(map_sample_time) < n_max_targets:
        v_samples = sorted(map_sample_time)
        n_best_gap = -1
        n_best_idx: Optional[int] = None
        n_best_sample: Optional[int] = None
        for n_left, n_right in zip(v_samples, v_samples[1:]):
            n_gap = n_right - n_left
            if n_gap <= k_sync_fill_gap_us:
                continue
            n_mid = (n_left + n_right) // 2
            n_left_idx = map_sample_time[n_left]
            n_right_idx = map_sample_time[n_right]
            n_lo = min(n_left_idx, n_right_idx) + 1
            n_hi = max(n_left_idx, n_right_idx)
            n_candidate_best: Optional[int] = None
            for n_i in range(n_lo, n_hi):
                n_time = v_times[n_i]
                if not n_left < n_time < n_right:
                    continue
                if n_time in map_sample_time:
                    continue
                if n_candidate_best is None or \
                        abs(n_time - n_mid) < \
                        abs(v_times[n_candidate_best] - n_mid) or \
                        (abs(n_time - n_mid) ==
                         abs(v_times[n_candidate_best] - n_mid) and
                         n_time < v_times[n_candidate_best]):
                    n_candidate_best = n_i
            if n_candidate_best is None:
                continue
            if n_gap > n_best_gap:
                n_best_gap = n_gap
                n_best_idx = n_candidate_best
                n_best_sample = v_times[n_candidate_best]
        if n_best_idx is None or n_best_sample is None:
            break
        map_sample_time[n_best_sample] = n_best_idx
    return tuple((n_idx, n_sample)
                 for n_sample, n_idx in sorted(map_sample_time.items()))


def _validate_sync_stream_pts(
    v_pts: Sequence[int],
    v_times: Sequence[int],
    n_tolerance_us: int,
) -> None:
    """逐帧要求单路真实 PTS 与共享权威源时间轴一致（<= tolerance）。"""
    if len(v_pts) != len(v_times):
        _fail(k_err_frame_count_mismatch,
              "media frame count does not match the shared preview axis")
    n_prev = -1
    for n_index, n_pts in enumerate(v_pts):
        if n_pts <= n_prev:
            _fail(k_err_media_pts_not_increasing,
                  "media PTS is not strictly increasing")
        n_prev = n_pts
        if abs(n_pts - v_times[n_index]) > n_tolerance_us:
            _fail(k_err_sync_pts,
                  "media PTS deviates from the shared preview axis")


def _decode_sync_selected(
    path_video: Path,
    v_times: Sequence[int],
    v_media_pts: Sequence[int],
    v_selected: Sequence[int],
    n_tolerance_us: int,
    n_max_frames: int,
    f_deadline: float,
) -> Tuple[List[int], List[np.ndarray]]:
    """解码单路视频并收集选中帧；返回实际 per-camera PTS，逐帧核对共享轴。"""
    cap = cv2.VideoCapture(str(path_video))
    if not cap.isOpened():
        cap.release()
        _fail(k_err_decode_open_failed, "video decoder cannot open preview")
    map_selected = {n_idx: n_pos for n_pos, n_idx in enumerate(v_selected)}
    v_frames: List[Optional[np.ndarray]] = [None] * len(v_selected)
    v_pts_selected: List[int] = [0] * len(v_selected)
    n_ordinal = 0
    try:
        while True:
            if time.monotonic() > f_deadline:
                _fail(k_err_decode_timeout, "decoder deadline exceeded")
            b_ok, frame = cap.read()
            if not b_ok:
                break
            if n_ordinal >= len(v_times):
                _fail(k_err_frame_count_mismatch,
                      "video has more frames than the shared preview axis")
            # 逐帧用该路真实 PTS 对共享轴复核；绝不把共享时间冒充该路 PTS。
            if abs(v_media_pts[n_ordinal] - v_times[n_ordinal]) > \
                    n_tolerance_us:
                _fail(k_err_sync_pts,
                      "media PTS deviates from the shared preview axis")
            n_pos = map_selected.get(n_ordinal)
            if n_pos is not None:
                v_frames[n_pos] = frame
                v_pts_selected[n_pos] = v_media_pts[n_ordinal]
            n_ordinal += 1
            if n_ordinal > n_max_frames:
                _fail(k_err_decode_frame_limit,
                      "decoded frame count exceeds max_decoded_frames")
    finally:
        cap.release()
    if n_ordinal != len(v_times):
        _fail(k_err_frame_count_mismatch,
              "decoded frame count does not match the shared preview axis")
    for n_pos in range(len(v_selected)):
        if v_frames[n_pos] is None:
            _fail(k_err_window_gap, "selected sync frame was not decoded")
    return v_pts_selected, [frame for frame in v_frames if frame is not None]


def materialize_sync_preview_segments(
    request: SyncMaterializeRequest,
) -> SyncMaterializeResult:
    """按整集共享时间轴物料化三路同步帧组；任何缺口/PTS/偏斜都失败关闭。"""
    if not isinstance(request, SyncMaterializeRequest):
        _fail(k_err_invalid_request, "request must be SyncMaterializeRequest")
    if not isinstance(request.work_root, Path):
        _fail(k_err_invalid_request, "work_root must be a Path")
    try:
        path_root = request.work_root.resolve(strict=True)
    except (OSError, RuntimeError) as exc:
        raise AiWindowMediaError(
            k_err_invalid_request, "work_root cannot be resolved") from exc
    if not path_root.is_dir():
        _fail(k_err_invalid_request, "work_root is not a directory")
    _require_id(request.task_id, "task_id")
    _require_id(request.window_id, "window_id")
    if not isinstance(request.source_package_id, str) or \
            not request.source_package_id:
        _fail(k_err_invalid_request, "source_package_id is empty")
    if not _is_safe_int(request.source_version) or request.source_version <= 0:
        _fail(k_err_invalid_request, "source_version is invalid")
    _require_sha256(request.raw_digest, "raw_digest")
    if not _is_safe_int(request.episode_index):
        _fail(k_err_invalid_request, "episode_index is invalid")
    if isinstance(request.camera_keys, (str, bytes)) or \
            not isinstance(request.camera_keys, Sequence) or \
            len(request.camera_keys) != k_sync_max_cameras:
        _fail(k_err_sync_cameras, "sync requires exactly three camera keys")
    set_cameras = set()
    for str_camera in request.camera_keys:
        if not isinstance(str_camera, str) or not str_camera or \
                len(str_camera) > k_max_camera_key_chars or \
                any(ord(ch) < 0x20 or ord(ch) == 0x7F for ch in str_camera):
            _fail(k_err_sync_cameras, "sync camera key is invalid")
        if str_camera in set_cameras:
            _fail(k_err_sync_cameras, "sync camera keys must be distinct")
        set_cameras.add(str_camera)
    if not _is_safe_int(request.window_start_us) or \
            not _is_safe_int(request.window_end_us) or \
            request.window_start_us != 0 or \
            request.window_start_us >= request.window_end_us or \
            request.window_end_us > k_sync_max_episode_us:
        _fail(k_err_window_invalid, "sync window must be the whole [0,duration)")
    if not _is_safe_int(request.max_image_edge) or \
            not k_min_image_edge <= request.max_image_edge <= k_max_image_edge:
        _fail(k_err_invalid_request, "max_image_edge is out of range")
    if not _is_safe_int(request.jpeg_quality) or \
            not k_min_jpeg_quality <= request.jpeg_quality <= k_max_jpeg_quality:
        _fail(k_err_invalid_request, "jpeg_quality is out of range")
    if not _is_safe_int(request.max_triplets) or \
            not 1 <= request.max_triplets <= k_sync_max_triplets:
        _fail(k_err_invalid_request, "max_triplets is out of range")
    if not _is_safe_int(request.pts_tolerance_us) or \
            not 0 <= request.pts_tolerance_us <= \
            k_sync_pts_tolerance_us:
        _fail(k_err_invalid_request, "pts_tolerance_us is out of range")
    if not _is_safe_int(request.skew_tolerance_us) or \
            not 0 <= request.skew_tolerance_us <= k_sync_skew_tolerance_us:
        _fail(k_err_invalid_request, "skew_tolerance_us is out of range")
    if not _is_safe_int(request.max_decoded_frames) or \
            not 0 < request.max_decoded_frames <= k_hard_max_decoded_frames:
        _fail(k_err_invalid_request, "max_decoded_frames is out of range")
    if not _is_safe_int(request.max_video_bytes) or \
            not 0 < request.max_video_bytes <= k_hard_max_video_bytes:
        _fail(k_err_invalid_request, "max_video_bytes is out of range")
    if not _is_safe_int(request.decode_timeout_ms) or \
            not 0 < request.decode_timeout_ms <= k_hard_max_decode_timeout_ms:
        _fail(k_err_invalid_request, "decode_timeout_ms is out of range")

    map_manifest = _build_manifest(request.manifest_files, path_root)
    if request.preview_index_path not in map_manifest:
        _fail(k_err_index_missing, "preview index is not in the manifest")
    item_index, path_index = map_manifest[request.preview_index_path]
    str_index_bytes = _read_verified_bytes(item_index, path_index, k_max_index_bytes)
    js_index = _parse_index(str_index_bytes)
    js_source = js_index.get("source")
    if not isinstance(js_source, dict):
        _fail(k_err_index_source_mismatch, "preview index source is invalid")
    if js_source.get("package_id") != request.source_package_id or \
            js_source.get("version") != request.source_version or \
            js_source.get("raw_digest") != request.raw_digest:
        _fail(k_err_index_source_mismatch,
              "preview index source does not match the frozen request")
    js_episode = _find_episode(js_index, request.episode_index)
    v_times, n_episode_duration = _episode_timestamps(js_episode)
    if len(v_times) > request.max_decoded_frames:
        _fail(k_err_decode_frame_limit,
              "declared frame count exceeds max_decoded_frames")
    if request.window_end_us > n_episode_duration:
        _fail(k_err_sync_tail, "window exceeds the episode duration")

    v_spans = tuple(
        (int(n_start), int(n_end))
        for n_start, n_end in request.segment_spans_us)
    v_camera_path: List[Path] = []
    # 名义相机尾部：真实转换元数据可能比索引 duration 略短。只在尾部不超过
    # min(50ms, 最后一个观测帧间隔)、没有冻结 segment 伸入名义缺口、且三路仍
    # 具备完整共享帧数与有效 PTS 时接受；选择端点收缩到最早声明结束，真实短尾/
    # 缺帧仍硬拒绝。
    n_effective_end_us = request.window_end_us
    n_tail_budget_us = 0
    if len(v_times) >= 2:
        n_last_interval_us = v_times[-1] - v_times[-2]
        if n_last_interval_us > 0:
            n_tail_budget_us = min(k_max_camera_tail_us, n_last_interval_us)
    for str_camera in request.camera_keys:
        str_rel = _camera_relative_path(js_episode, str_camera)
        n_camera_duration = _camera_duration(js_episode, str_camera)
        if n_camera_duration is not None and \
                n_camera_duration < request.window_end_us:
            n_tail_us = request.window_end_us - n_camera_duration
            if n_tail_budget_us <= 0 or n_tail_us > n_tail_budget_us:
                _fail(k_err_sync_tail,
                      "camera preview has a genuine short tail")
            for tpl_span in v_spans:
                if tpl_span[1] > n_camera_duration:
                    _fail(k_err_sync_tail,
                          "frozen segment extends into the nominal camera tail")
            n_effective_end_us = min(n_effective_end_us, n_camera_duration)
        if str_rel not in map_manifest:
            _fail(k_err_input_missing, "camera preview is not in the manifest")
        item_video, path_video = map_manifest[str_rel]
        _verify_manifest_file(item_video, path_video, request.max_video_bytes)
        v_camera_path.append(path_video)

    v_targets = _select_sync_target_indices(
        v_times, request.window_start_us, n_effective_end_us, v_spans,
        request.pts_tolerance_us, request.max_triplets)
    if len(v_targets) * len(request.camera_keys) > k_hard_max_output_frames:
        _fail(k_err_sync_capacity,
              "sync output frames exceed the hard image cap")
    v_unique_indices = tuple(sorted({n_idx for n_idx, _ in v_targets}))
    map_target_pos = {n_idx: n_pos
                      for n_pos, n_idx in enumerate(v_unique_indices)}

    f_deadline = time.monotonic() + (request.decode_timeout_ms / 1000.0)
    v_camera_pts: List[List[int]] = []
    for path_video in v_camera_path:
        js_stream = _probe_stream_info(path_video, f_deadline)
        n_width = js_stream.get("width")
        n_height = js_stream.get("height")
        if not _is_safe_int(n_width) or not _is_safe_int(n_height) or \
                n_width <= 0 or n_height <= 0:
            _fail(k_err_probe_corrupt, "ffprobe stream dimensions are invalid")
        if n_width > k_hard_max_source_dimension or \
                n_height > k_hard_max_source_dimension:
            _fail(k_err_source_dimension,
                  "source video dimension exceeds hard cap")
        if n_width * n_height > k_hard_max_source_pixels:
            _fail(k_err_source_pixels,
                  "source video pixel count exceeds hard cap")
        if js_stream.get("codec_name") != "h264":
            _fail(k_err_unsupported_codec,
                  "only local H.264 preview clips are supported")
        if js_stream.get("pix_fmt") != "yuv420p":
            _fail(k_err_unsupported_pix_fmt,
                  "only yuv420p preview clips are supported")
        str_declared_frames = "" if js_stream.get("nb_frames") is None else \
            str(js_stream.get("nb_frames")).strip()
        if str_declared_frames not in {"", "N/A", "N/A?", "0"}:
            try:
                n_declared = int(str_declared_frames)
            except (TypeError, ValueError) as exc:
                raise AiWindowMediaError(
                    k_err_probe_corrupt, "ffprobe nb_frames is invalid") from exc
            if n_declared != len(v_times):
                _fail(k_err_frame_count_mismatch,
                      "declared media frame count does not match preview index")
        v_pts = _probe_frame_pts_us(
            path_video, f_deadline, request.max_decoded_frames)
        _validate_sync_stream_pts(
            v_pts, v_times, request.pts_tolerance_us)
        v_camera_pts.append(v_pts)

    # 同一目标时间的三路 PTS 偏斜必须 <= 50ms，否则说明并非共享时基。
    for n_idx in v_unique_indices:
        v_group_pts = [v_pts[n_idx] for v_pts in v_camera_pts]
        if max(v_group_pts) - min(v_group_pts) > request.skew_tolerance_us:
            _fail(k_err_sync_skew,
                  "cross-camera PTS skew exceeds the sync tolerance")
        if abs(v_times[n_idx] - v_group_pts[0]) > request.pts_tolerance_us:
            _fail(k_err_sync_pts,
                  "selected sync frame deviates from the shared axis")

    v_decoded: List[Tuple[List[int], List[np.ndarray]]] = []
    for n_camera_pos, path_video in enumerate(v_camera_path):
        v_decoded.append(_decode_sync_selected(
            path_video, v_times, v_camera_pts[n_camera_pos],
            v_unique_indices, request.pts_tolerance_us,
            request.max_decoded_frames, f_deadline))

    v_out_frames: List[MediaFrame] = []
    v_evidence: List[Mapping[str, Any]] = []
    v_parts: List[prompts.EvidencePart] = []
    set_ids = set()
    for n_idx, n_sample_time_us in v_targets:
        n_pos = map_target_pos[n_idx]
        n_source_time_us = v_times[n_idx]
        v_group_pts = [v_pts[n_idx] for v_pts in v_camera_pts]
        if max(v_group_pts) - min(v_group_pts) > request.skew_tolerance_us:
            _fail(k_err_sync_skew,
                  "cross-camera PTS skew exceeds the sync tolerance")
        for n_camera_pos, str_camera in enumerate(request.camera_keys):
            v_sel_pts, v_frames = v_decoded[n_camera_pos]
            frame = v_frames[n_pos]
            n_pts_us = v_sel_pts[n_pos]
            if abs(n_pts_us - n_source_time_us) > request.pts_tolerance_us:
                _fail(k_err_sync_pts,
                      "selected camera PTS deviates from the shared axis")
            frame_resized = _resize_bgr(frame, request.max_image_edge)
            jpeg_bytes, n_width, n_height = _encode_jpeg(
                frame_resized, request.jpeg_quality)
            str_jpeg_sha = hashlib.sha256(jpeg_bytes).hexdigest()
            str_evidence = _evidence_id(
                request.task_id, request.window_id, str_camera,
                n_idx, n_sample_time_us, n_pts_us, str_jpeg_sha)
            if str_evidence in set_ids:
                _fail(k_err_invalid_request, "evidence_id collision")
            set_ids.add(str_evidence)
            out_frame = MediaFrame(
                evidence_id=str_evidence,
                camera_key=str_camera,
                source_frame_index=n_idx,
                source_time_us=n_source_time_us,
                media_pts_us=n_pts_us,
                jpeg_bytes=jpeg_bytes,
                jpeg_sha256=str_jpeg_sha,
                width=n_width,
                height=n_height,
                sample_time_us=n_sample_time_us,
            )
            v_out_frames.append(out_frame)
            v_evidence.append({
                "evidence_id": str_evidence,
                "modality": "frame",
                "time_us": n_source_time_us,
                "locator": _locator(
                    str_camera, n_idx, n_source_time_us, n_pts_us),
                "camera_key": str_camera,
                "sample_time_us": n_sample_time_us,
            })
            v_parts.append(prompts.EvidencePart(
                evidence_id=str_evidence,
                modality="frame",
                content=protocol.InputImage(jpeg_bytes),
            ))
    if not v_out_frames:
        _fail(k_err_window_gap, "no materialized sync frame")

    v_codec: Dict[str, str] = {
        "decoder": "opencv-python",
        "opencv": str(cv2.__version__),
        "numpy": str(np.__version__),
        "pts_source": "ffprobe",
    }
    return SyncMaterializeResult(
        episode_index=request.episode_index,
        camera_keys=tuple(request.camera_keys),
        window_start_us=request.window_start_us,
        window_end_us=request.window_end_us,
        episode_duration_us=n_episode_duration,
        frames=tuple(v_out_frames),
        evidence=tuple(v_evidence),
        evidence_parts=tuple(v_parts),
        target_times_us=tuple(n_sample for _, n_sample in v_targets),
        gaps=(),
        extractor_version=k_extractor_version,
        codec_versions=v_codec,
        total_jpeg_bytes=sum(len(frame.jpeg_bytes) for frame in v_out_frames),
    )
