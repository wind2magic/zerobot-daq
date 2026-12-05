"""AI 窗口媒体物料化的离线测试。

只生成极小的本地 H.264 片段与真实形状的 `previews/index.json`；不联网、不启动
服务、不读取真实语料/模型/密钥。覆盖源 Manifest SHA/尺寸、路径逃逸、相机缺失、
窗口缺口、帧时间原点、媒体 PTS 缺失/不符、解码超时与证据绑定。
"""

from __future__ import annotations

import hashlib
import json
import shutil
import subprocess
import sys
import time
import uuid
from pathlib import Path
from typing import Any, Dict, List, Optional, Sequence

import pytest

k_repo_root = Path(__file__).resolve().parents[2]
for str_path in (str(k_repo_root / "python"), str(k_repo_root / "worker")):
    if str_path not in sys.path:
        sys.path.insert(0, str_path)

from sp_worker import ai_prompts as prompts
from sp_worker import ai_window_media as media

k_task_id = "1" * 32
k_window_id = "2" * 32
k_label_id = "9" * 32
k_camera = "front"
k_episode = 7
k_video_rel = "previews/episodes/000007/front.mp4"
k_index_rel = "previews/index.json"
k_frame_times = [0, 100_000, 200_000, 300_000, 400_000, 500_000, 600_000, 700_000]
k_camera_duration = 800_000


def _sha256(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def _make_root() -> Path:
    path_root = Path("/tmp/opencode") / f"sp-ai-window-media-{uuid.uuid4().hex}"
    path_root.mkdir(parents=True, exist_ok=False)
    return path_root


def _make_clip(path_video: Path, n_frames: int = 8, n_rate: int = 10) -> None:
    path_video.parent.mkdir(parents=True, exist_ok=True)
    if shutil.which("ffmpeg") is None:
        pytest.skip("ffmpeg is required for media materialization tests")
    v_cmd = [
        "ffmpeg", "-y", "-loglevel", "error",
        "-f", "lavfi", "-i",
        f"testsrc=size=320x240:rate={n_rate}:duration={n_frames / n_rate:.3f}",
        "-c:v", "libx264", "-pix_fmt", "yuv420p",
        "-movflags", "+faststart", str(path_video),
    ]
    subprocess.run(v_cmd, check=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE)


def _index_json(
    v_frame_times: Sequence[int],
    *,
    n_frame_count: Optional[int] = None,
    n_duration_us: Optional[int] = None,
    str_camera_path: str = k_video_rel,
    b_camera_present: bool = True,
    n_camera_duration: Optional[int] = k_camera_duration,
) -> Dict[str, Any]:
    v_times = list(v_frame_times)
    n_count = n_frame_count if n_frame_count is not None else len(v_times)
    n_duration = n_duration_us if n_duration_us is not None else v_times[-1]
    js_cameras = {k_camera: str_camera_path} if b_camera_present else {}
    js_cam_durations = ({k_camera: n_camera_duration}
                        if n_camera_duration is not None and b_camera_present
                        else {})
    return {
        "schema_version": 1,
        "source": {
            "package_id": "pkg-source",
            "version": 3,
            "raw_digest": "d" * 64,
        },
        "converter": {"name": "lerobot-v3-preview", "version": "1.0.0"},
        "cameras": [k_camera] if b_camera_present else [],
        "episodes": [{
            "episode_index": k_episode,
            "frame_count": n_count,
            "duration_us": n_duration,
            "frame_timestamps_us": v_times,
            "camera_durations_us": js_cam_durations,
            "cameras": js_cameras,
        }],
    }


def _manifest_file(path_root: Path, str_rel: str,
                   path_local: Optional[Path] = None) -> media.ManifestFile:
    path_real = path_local if path_local is not None else path_root / str_rel
    data = path_real.read_bytes()
    return media.ManifestFile(
        path=str_rel,
        local_path=str(path_real.relative_to(path_root))
        if path_real.is_relative_to(path_root) else str(path_real),
        sha256=_sha256(data),
        size_bytes=len(data),
    )


def _build_env(
    *,
    v_frame_times: Sequence[int] = k_frame_times,
    n_frame_count: Optional[int] = None,
    n_duration_us: Optional[int] = None,
    n_video_frames: int = 8,
    str_camera_path: str = k_video_rel,
    b_camera_present: bool = True,
    n_camera_duration: Optional[int] = k_camera_duration,
    path_local_override: Optional[Path] = None,
) -> tuple[Path, List[media.ManifestFile]]:
    path_root = _make_root()
    path_video = path_root / k_video_rel
    _make_clip(path_video, n_frames=n_video_frames)
    js_index = _index_json(
        v_frame_times,
        n_frame_count=n_frame_count,
        n_duration_us=n_duration_us,
        str_camera_path=str_camera_path,
        b_camera_present=b_camera_present,
        n_camera_duration=n_camera_duration,
    )
    path_index = path_root / k_index_rel
    path_index.parent.mkdir(parents=True, exist_ok=True)
    path_index.write_bytes(json.dumps(js_index, sort_keys=True).encode("utf-8"))
    v_manifest = [
        _manifest_file(path_root, k_index_rel),
        _manifest_file(path_root, str_camera_path, path_local_override),
    ]
    return path_root, v_manifest


def _request(path_root: Path, v_manifest: Sequence[media.ManifestFile],
             **kwargs: Any) -> media.MaterializeRequest:
    js_base = {
        "work_root": path_root,
        "manifest_files": tuple(v_manifest),
        "episode_index": k_episode,
        "camera_key": k_camera,
        "window_start_us": 200_000,
        "window_end_us": 600_000,
        "sample_period_us": 150_000,
        "max_image_edge": 224,
        "jpeg_quality": 80,
        "task_id": k_task_id,
        "window_id": k_window_id,
        "source_package_id": "pkg-source",
        "source_version": 3,
        "raw_digest": "d" * 64,
    }
    js_base.update(kwargs)
    return media.MaterializeRequest(**js_base)


def test_materialize_real_clip_and_bind_evidence() -> None:
    path_root, v_manifest = _build_env()
    try:
        request = _request(path_root, v_manifest)
        result = media.materialize_preview_segment(request)
        assert isinstance(result, media.MaterializeResult)
        assert [frame.source_time_us for frame in result.frames] == [
            200_000, 300_000, 500_000]
        assert [frame.source_frame_index for frame in result.frames] == [2, 3, 5]
        assert [frame.media_pts_us for frame in result.frames] == [
            200_000, 300_000, 500_000]
        assert result.episode_duration_us == 700_000
        assert result.codec_versions["pts_source"] == "ffprobe"
        assert result.extractor_version == media.k_extractor_version
        assert len(result.evidence) == 3
        assert len(result.evidence_parts) == 3
        assert [item["evidence_id"] for item in result.evidence] == sorted(
            item["evidence_id"] for item in result.evidence)
        for js_item, part, frame in zip(result.evidence, result.evidence_parts,
                                        sorted(result.frames,
                                               key=lambda item: item.evidence_id)):
            assert js_item["modality"] == "frame"
            assert js_item["time_us"] == frame.source_time_us
            assert js_item["evidence_id"] == part.evidence_id == frame.evidence_id
            assert part.modality == "frame"
            assert 0 < len(frame.jpeg_bytes) < 1_000_000
            assert frame.jpeg_bytes[:2] == b"\xff\xd8"
            assert len(frame.jpeg_sha256) == 64
            assert max(frame.width, frame.height) == 224
            assert frame.width == 224 and frame.height == 168

        bundle = prompts.build_annotation_prompt(
            episode_id=str(k_episode),
            window_id=k_window_id,
            window_start_us=request.window_start_us,
            window_end_us=request.window_end_us,
            allowed_labels={"interval": {k_label_id}, "point": ()},
            evidence=result.evidence,
            label_names={k_label_id: "pick"},
        )
        body = prompts.build_structured_request_body(
            bundle,
            model="gpt-4o-mini",
            evidence_parts=result.evidence_parts,
        )
        assert body
        assert prompts.EvidencePart in [
            type(part) for part in result.evidence_parts]

        # 同输入同版本必须得到同字节和同 ID。
        again = media.materialize_preview_segment(request)
        assert [frame.jpeg_sha256 for frame in again.frames] == [
            frame.jpeg_sha256 for frame in result.frames]
        assert [item["evidence_id"] for item in again.evidence] == [
            item["evidence_id"] for item in result.evidence]
    finally:
        shutil.rmtree(path_root, ignore_errors=True)


def test_hash_size_and_path_rejections() -> None:
    path_root, v_manifest = _build_env()
    try:
        bad_hash = media.ManifestFile(
            path=v_manifest[1].path,
            local_path=v_manifest[1].local_path,
            sha256="0" * 64,
            size_bytes=v_manifest[1].size_bytes,
        )
        with pytest.raises(media.AiWindowMediaError) as exc_hash:
            media.materialize_preview_segment(
                _request(path_root, [v_manifest[0], bad_hash]))
        assert exc_hash.value.code == media.k_err_input_hash

        bad_size = media.ManifestFile(
            path=v_manifest[1].path,
            local_path=v_manifest[1].local_path,
            sha256=v_manifest[1].sha256,
            size_bytes=v_manifest[1].size_bytes + 1,
        )
        with pytest.raises(media.AiWindowMediaError) as exc_size:
            media.materialize_preview_segment(
                _request(path_root, [v_manifest[0], bad_size]))
        assert exc_size.value.code == media.k_err_input_size

        path_outside = path_root.parent / f"outside-media-{uuid.uuid4().hex}.mp4"
        path_outside.write_bytes(b"not a video")
        try:
            bad_local = media.ManifestFile(
                path=v_manifest[1].path,
                local_path=f"../{path_outside.name}",
                sha256=_sha256(b"not a video"),
                size_bytes=len(b"not a video"),
            )
            with pytest.raises(media.AiWindowMediaError) as exc_path:
                media.materialize_preview_segment(
                    _request(path_root, [v_manifest[0], bad_local]))
            assert exc_path.value.code in {
                media.k_err_path_escape, media.k_err_path_invalid}
        finally:
            path_outside.unlink(missing_ok=True)

        bad_url = media.ManifestFile(
            path="https://example.invalid/front.mp4",
            local_path=v_manifest[1].local_path,
            sha256=v_manifest[1].sha256,
            size_bytes=v_manifest[1].size_bytes,
        )
        with pytest.raises(media.AiWindowMediaError) as exc_url:
            media.materialize_preview_segment(
                _request(path_root, [v_manifest[0], bad_url]))
        assert exc_url.value.code == media.k_err_path_invalid
    finally:
        shutil.rmtree(path_root, ignore_errors=True)


def test_missing_camera_and_gap() -> None:
    path_root, v_manifest = _build_env(b_camera_present=False)
    try:
        with pytest.raises(media.AiWindowMediaError) as exc_camera:
            media.materialize_preview_segment(_request(path_root, v_manifest))
        assert exc_camera.value.code == media.k_err_camera_missing
    finally:
        shutil.rmtree(path_root, ignore_errors=True)

    path_root, v_manifest = _build_env(n_camera_duration=500_000)
    try:
        with pytest.raises(media.AiWindowMediaError) as exc_gap:
            media.materialize_preview_segment(_request(path_root, v_manifest))
        assert exc_gap.value.code == media.k_err_camera_gap
    finally:
        shutil.rmtree(path_root, ignore_errors=True)

    path_root, v_manifest = _build_env()
    try:
        with pytest.raises(media.AiWindowMediaError) as exc_window:
            media.materialize_preview_segment(
                _request(path_root, v_manifest,
                         window_start_us=50_000, window_end_us=90_000))
        assert exc_window.value.code == media.k_err_window_gap
    finally:
        shutil.rmtree(path_root, ignore_errors=True)


def test_invalid_frame_time_origin_and_timeline() -> None:
    path_root, v_manifest = _build_env(
        v_frame_times=[100_000] + k_frame_times[1:])
    try:
        with pytest.raises(media.AiWindowMediaError) as exc_origin:
            media.materialize_preview_segment(_request(path_root, v_manifest))
        assert exc_origin.value.code == media.k_err_missing_frame_time_origin
    finally:
        shutil.rmtree(path_root, ignore_errors=True)

    v_bad_order = [0, 100_000, 100_000, 300_000, 400_000, 500_000, 600_000, 700_000]
    path_root, v_manifest = _build_env(v_frame_times=v_bad_order)
    try:
        with pytest.raises(media.AiWindowMediaError) as exc_order:
            media.materialize_preview_segment(_request(path_root, v_manifest))
        assert exc_order.value.code == media.k_err_frame_timestamps_invalid
    finally:
        shutil.rmtree(path_root, ignore_errors=True)

    path_root, v_manifest = _build_env(n_duration_us=k_frame_times[-1] + 1)
    try:
        with pytest.raises(media.AiWindowMediaError) as exc_duration:
            media.materialize_preview_segment(_request(path_root, v_manifest))
        assert exc_duration.value.code == media.k_err_frame_timestamps_invalid
    finally:
        shutil.rmtree(path_root, ignore_errors=True)


def test_media_pts_mismatch_and_no_fps_fallback() -> None:
    v_shifted = [0, 300_000, 400_000, 500_000, 600_000, 700_000, 800_000, 900_000]
    path_root, v_manifest = _build_env(v_frame_times=v_shifted,
                                       n_duration_us=900_000,
                                       n_camera_duration=1_000_000)
    try:
        with pytest.raises(media.AiWindowMediaError) as exc_pts:
            media.materialize_preview_segment(
                _request(path_root, v_manifest,
                         window_start_us=0, window_end_us=900_000,
                         sample_period_us=100_000))
        assert exc_pts.value.code == media.k_err_media_pts_mismatch
    finally:
        shutil.rmtree(path_root, ignore_errors=True)

    # ffprobe 是必需路径；没有可靠探针时必须 fail closed，不能退回 fps。
    path_root, v_manifest = _build_env()
    try:
        def _missing_probe(*_args: Any, **_kwargs: Any) -> List[int]:
            raise media.AiWindowMediaError(
                media.k_err_probe_unavailable, "ffprobe unavailable")

        original_probe = media._probe_frame_pts_us
        media._probe_frame_pts_us = _missing_probe
        try:
            with pytest.raises(media.AiWindowMediaError) as exc_cv:
                media.materialize_preview_segment(_request(path_root, v_manifest))
            assert exc_cv.value.code == media.k_err_probe_unavailable
        finally:
            media._probe_frame_pts_us = original_probe
    finally:
        shutil.rmtree(path_root, ignore_errors=True)


def test_frame_count_mismatch_and_decode_timeout(monkeypatch: pytest.MonkeyPatch) -> None:
    path_root, v_manifest = _build_env(
        v_frame_times=k_frame_times[:7], n_frame_count=7,
        n_duration_us=k_frame_times[6])
    try:
        with pytest.raises(media.AiWindowMediaError) as exc_count:
            media.materialize_preview_segment(_request(path_root, v_manifest))
        assert exc_count.value.code == media.k_err_frame_count_mismatch
    finally:
        shutil.rmtree(path_root, ignore_errors=True)

    path_root, v_manifest = _build_env()
    try:
        f_fake = [1000.0]

        def _fake_monotonic() -> float:
            f_fake[0] += 100.0
            return f_fake[0]

        monkeypatch.setattr(media.time, "monotonic", _fake_monotonic)
        with pytest.raises(media.AiWindowMediaError) as exc_timeout:
            media.materialize_preview_segment(
                _request(path_root, v_manifest, decode_timeout_ms=1))
        assert exc_timeout.value.code == media.k_err_decode_timeout
    finally:
        shutil.rmtree(path_root, ignore_errors=True)


def test_index_missing_and_manifest_duplicate() -> None:
    path_root, v_manifest = _build_env()
    try:
        with pytest.raises(media.AiWindowMediaError) as exc_index:
            media.materialize_preview_segment(
                _request(path_root, [v_manifest[1]]))
        assert exc_index.value.code == media.k_err_index_missing

        with pytest.raises(media.AiWindowMediaError) as exc_dup:
            media.materialize_preview_segment(
                _request(path_root, [v_manifest[0], v_manifest[0], v_manifest[1]]))
        assert exc_dup.value.code == media.k_err_manifest_duplicate
    finally:
        shutil.rmtree(path_root, ignore_errors=True)


def test_index_source_mismatch() -> None:
    path_root, v_manifest = _build_env()
    try:
        with pytest.raises(media.AiWindowMediaError) as exc_source:
            media.materialize_preview_segment(
                _request(path_root, v_manifest, source_package_id="other-package"))
        assert exc_source.value.code == media.k_err_index_source_mismatch
    finally:
        shutil.rmtree(path_root, ignore_errors=True)


def test_probe_resource_bounds(monkeypatch: pytest.MonkeyPatch) -> None:
    path_root, v_manifest = _build_env()
    try:
        def _set_info(**kwargs: Any) -> None:
            js_info: Dict[str, Any] = {
                "width": 320,
                "height": 240,
                "codec_name": "h264",
                "pix_fmt": "yuv420p",
                "nb_frames": "8",
            }
            js_info.update(kwargs)
            monkeypatch.setattr(
                media, "_probe_stream_info",
                lambda *_args, **_kwargs: js_info)

        _set_info(width=media.k_hard_max_source_dimension + 1)
        with pytest.raises(media.AiWindowMediaError) as exc_dim:
            media.materialize_preview_segment(_request(path_root, v_manifest))
        assert exc_dim.value.code == media.k_err_source_dimension

        _set_info(width=3840, height=3000)
        with pytest.raises(media.AiWindowMediaError) as exc_pixels:
            media.materialize_preview_segment(_request(path_root, v_manifest))
        assert exc_pixels.value.code == media.k_err_source_pixels

        _set_info(codec_name="mjpeg")
        with pytest.raises(media.AiWindowMediaError) as exc_codec:
            media.materialize_preview_segment(_request(path_root, v_manifest))
        assert exc_codec.value.code == media.k_err_unsupported_codec

        _set_info(pix_fmt="rgba")
        with pytest.raises(media.AiWindowMediaError) as exc_pix:
            media.materialize_preview_segment(_request(path_root, v_manifest))
        assert exc_pix.value.code == media.k_err_unsupported_pix_fmt

        _set_info(nb_frames=str(media.k_hard_max_decoded_frames + 1))
        with pytest.raises(media.AiWindowMediaError) as exc_frames:
            media.materialize_preview_segment(_request(path_root, v_manifest))
        assert exc_frames.value.code == media.k_err_decode_frame_limit

        _set_info(nb_frames="7")
        with pytest.raises(media.AiWindowMediaError) as exc_mismatch:
            media.materialize_preview_segment(_request(path_root, v_manifest))
        assert exc_mismatch.value.code == media.k_err_frame_count_mismatch

        # 未知 nb_frames 不放开硬上限：仍走流式逐帧 PTS 与解码帧数上限。
        _set_info(nb_frames="N/A")
        result_unknown = media.materialize_preview_segment(
            _request(path_root, v_manifest))
        assert len(result_unknown.frames) == 3
    finally:
        shutil.rmtree(path_root, ignore_errors=True)


def test_request_caps_cannot_raise_hard_limits() -> None:
    path_root = Path("/tmp/opencode")
    for str_field, n_value in (
        ("max_output_frames", media.k_hard_max_output_frames + 1),
        ("max_decoded_frames", media.k_hard_max_decoded_frames + 1),
        ("max_video_bytes", media.k_hard_max_video_bytes + 1),
        ("decode_timeout_ms", media.k_hard_max_decode_timeout_ms + 1),
        ("pts_tolerance_us", media.k_hard_max_pts_tolerance_us + 1),
    ):
        kwargs: Dict[str, Any] = {str_field: n_value}
        with pytest.raises(media.AiWindowMediaError) as exc_cap:
            media.materialize_preview_segment(
                _request(path_root, (), **kwargs))
        assert exc_cap.value.code == media.k_err_invalid_request


def test_bounded_probe_output() -> None:
    f_deadline = time.monotonic() + 5.0
    with pytest.raises(media.AiWindowMediaError) as exc_probe:
        media._run_bounded_stdout(
            [sys.executable, "-c", "import sys; sys.stdout.write('x' * 1000000)"],
            1024,
            f_deadline,
        )
    assert exc_probe.value.code == media.k_err_probe_too_large
