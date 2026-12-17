"""AI evidence receipt proof builder 的离线 golden/真实片段测试。

固定 JPEG 的 golden 用例锁定闭键字段名与 canonical digest；真实生成片段用例走
ai_window_media -> ai_prompts -> ai_evidence_receipt。不联网、不读密钥、不调用
begin/result API、不启动服务。
"""

from __future__ import annotations

import dataclasses
import hashlib
import json
import shutil
import subprocess
import sys
import uuid
from pathlib import Path
from typing import Any, Dict, List, Sequence

import pytest

k_repo_root = Path(__file__).resolve().parents[2]
for str_path in (str(k_repo_root / "python"), str(k_repo_root / "worker")):
    if str_path not in sys.path:
        sys.path.insert(0, str_path)

from qc.config_contract import canonical_json

from sp_worker import ai_chat_completions_protocol as chat_protocol
from sp_worker import ai_evidence_receipt as receipt
from sp_worker import ai_prompts as prompts
from sp_worker import ai_responses_protocol as protocol
from sp_worker import ai_window_executor as executor
from sp_worker import ai_window_media as media
from sp_worker import ai_window_result as validator

k_task_id = "1" * 32
k_window_id = "2" * 32
k_label_id = "9" * 32
k_evidence_id = "8" * 32
k_episode = "7"
k_jpeg = b"\xff\xd8\xff\xd9"
k_jpeg_sha = hashlib.sha256(k_jpeg).hexdigest()
k_golden_canonical = (
    '{"camera":{"camera_key":"front","preview_blob_id":'
    '"ffffffffffffffffffffffffffffffff","preview_sha256":'
    '"dddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddd"},'
    '"episode_id":"7","extractor_version":"ai-materializer@1.0.0",'
    '"frame_count":1,"frames":[{"evidence_id":'
    '"88888888888888888888888888888888","height":12,"jpeg_sha256":'
    '"32461d5bd1773012acef0ba15636752949bd7c2ce50f9172159d9f56cf0dd9af",'
    '"media_pts_us":500000,"part_ordinal":1,"source_frame_index":1,'
    '"source_time_us":500000,"width":16}],"preview":{"manifest_digest":'
    '"bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb",'
    '"package_id":"pkg-preview","version":4},"preview_index":{"blob_id":'
    '"eeeeeeeeeeeeeeeeeeeeeeeeeeeeeeee","sha256":'
    '"cccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccc"},'
    '"prompt_task_kind":"ANNOTATION_CANDIDATE","schema_version":1,'
    '"source":{"manifest_digest":'
    '"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa",'
    '"package_id":"pkg-source","version":3},'
    '"task_id":"11111111111111111111111111111111",'
    '"task_kind":"ANNOTATION_CANDIDATE",'
    '"window":{"end_us":1000000,"start_us":0}}'
)
k_golden_evidence_digest = (
    "f2f6ead1e45d2fe1a336288e7ddc4ed45ed3dd27ae4237dfe817b6b63a0cc3df")
k_golden_request_digest = (
    # 标注请求体在提示词/结果 schema 加入 `note` 后发生变化；此摘要随之更新。
    # Pass 3 再次变化：label_id 变为可选、规则 3 改为自由文本 clip 标签与整窗切分。
    "a6f298c4d968d8a70714509e3cab712295c9dde327e5d622aef39e93537b5c89")


def _pinned() -> receipt.PinnedEvidenceRefs:
    return receipt.PinnedEvidenceRefs(
        source=receipt.PinnedSourceRef("pkg-source", 3, "a" * 64),
        preview=receipt.PinnedPreviewRef("pkg-preview", 4, "b" * 64),
        index=receipt.PinnedIndexRef("e" * 32, "c" * 64),
        camera=receipt.PinnedCameraRef("front", "f" * 32, "d" * 64),
    )


def _fixed_result_and_prepared():
    evidence = [{
        "evidence_id": k_evidence_id,
        "modality": "frame",
        "time_us": 500_000,
        "locator": "camera:front/frame:1",
    }]
    bundle = prompts.build_annotation_prompt(
        episode_id=k_episode,
        window_id=k_window_id,
        window_start_us=0,
        window_end_us=1_000_000,
        allowed_labels={"interval": {k_label_id}, "point": ()},
        evidence=evidence,
        allowed_arms=("left", "right", "both"),
        label_names={k_label_id: "pick"},
    )
    part = prompts.EvidencePart(
        k_evidence_id, "frame", protocol.InputImage(k_jpeg))
    prepared = executor.PreparedPromptWindow(
        task_id=k_task_id,
        task_kind=validator.k_task_annotation,
        episode_id=k_episode,
        window_id=k_window_id,
        window_start_us=0,
        window_end_us=1_000_000,
        prompt=bundle,
        evidence_parts=[part],
        allowed_labels={"interval": {k_label_id}, "point": ()},
    )
    frame = media.MediaFrame(
        evidence_id=k_evidence_id,
        camera_key="front",
        source_frame_index=1,
        source_time_us=500_000,
        media_pts_us=500_000,
        jpeg_bytes=k_jpeg,
        jpeg_sha256=k_jpeg_sha,
        width=16,
        height=12,
    )
    result = media.MaterializeResult(
        episode_index=7,
        camera_key="front",
        window_start_us=0,
        window_end_us=1_000_000,
        episode_duration_us=1_000_000,
        frames=(frame,),
        evidence=(evidence[0],),
        evidence_parts=(part,),
        gaps=(),
        extractor_version="ai-materializer@1.0.0",
        codec_versions={},
        total_jpeg_bytes=len(k_jpeg),
    )
    return result, prepared, frame, part


def _valid_wire(prepared: executor.PreparedPromptWindow) -> bytes:
    return prompts.build_structured_request_body(
        prepared.prompt, model="gpt-4o-mini",
        evidence_parts=prepared.evidence_parts)


def test_golden_manifest_and_dual_digests() -> None:
    result, prepared, _frame, _part = _fixed_result_and_prepared()
    wire = _valid_wire(prepared)
    built = receipt.build_evidence_receipt(
        result, prepared, _pinned(), wire)

    assert canonical_json(built.manifest) == k_golden_canonical
    assert built.evidence_digest == k_golden_evidence_digest
    assert built.evidence_digest == hashlib.sha256(
        k_golden_canonical.encode("utf-8")).hexdigest()
    assert built.request_digest == k_golden_request_digest
    assert built.request_digest == hashlib.sha256(wire).hexdigest()
    assert set(built.manifest) == {
        "schema_version", "task_id", "task_kind", "prompt_task_kind",
        "episode_id", "window", "source", "preview", "preview_index",
        "camera", "frame_count", "frames", "extractor_version",
    }
    assert set(built.manifest["frames"][0]) == {
        "evidence_id", "part_ordinal", "source_frame_index", "source_time_us",
        "media_pts_us", "jpeg_sha256", "width", "height",
    }
    assert k_jpeg not in k_golden_canonical.encode("utf-8")
    assert k_jpeg not in repr(built).encode("utf-8")
    assert wire not in repr(built).encode("utf-8")
    assert "data:image" not in k_golden_canonical
    assert "http" not in k_golden_canonical
    assert "/" not in k_golden_canonical


def test_missing_and_mismatched_evidence_fail_closed() -> None:
    result, prepared, frame, part = _fixed_result_and_prepared()
    wire = _valid_wire(prepared)

    with pytest.raises(receipt.AiEvidenceReceiptError) as exc_missing:
        receipt.build_evidence_receipt(
            dataclasses.replace(result, frames=(), evidence=()),
            prepared, _pinned(), wire)
    assert exc_missing.value.code == receipt.k_err_missing_part

    with pytest.raises(receipt.AiEvidenceReceiptError) as exc_part_missing:
        receipt.build_evidence_receipt(
            result, dataclasses.replace(prepared, evidence_parts=[]),
            _pinned(), wire)
    assert exc_part_missing.value.code == receipt.k_err_evidence_mismatch

    bad_part = prompts.EvidencePart(
        k_evidence_id, "frame", protocol.InputImage(b"not-the-jpeg"))
    with pytest.raises(receipt.AiEvidenceReceiptError) as exc_sha:
        receipt.build_evidence_receipt(
            result,
            dataclasses.replace(prepared, evidence_parts=[bad_part]),
            _pinned(), wire)
    assert exc_sha.value.code == receipt.k_err_sha

    wrong_id = prompts.EvidencePart(
        "f" * 32, "frame", protocol.InputImage(k_jpeg))
    with pytest.raises(receipt.AiEvidenceReceiptError) as exc_order:
        receipt.build_evidence_receipt(
            result,
            dataclasses.replace(prepared, evidence_parts=[wrong_id]),
            _pinned(), wire)
    assert exc_order.value.code == receipt.k_err_order

    with pytest.raises(receipt.AiEvidenceReceiptError) as exc_window:
        receipt.build_evidence_receipt(
            dataclasses.replace(result, window_start_us=600_000),
            dataclasses.replace(prepared, window_start_us=600_000),
            _pinned(), wire)
    assert exc_window.value.code == receipt.k_err_window

    frame_extra = dataclasses.replace(
        frame, evidence_id="f" * 32, jpeg_bytes=k_jpeg,
        jpeg_sha256=k_jpeg_sha)
    result_extra = dataclasses.replace(
        result, frames=(frame, frame_extra),
        evidence=(result.evidence[0], {
            "evidence_id": "f" * 32,
            "modality": "frame",
            "time_us": frame.source_time_us,
        }))
    with pytest.raises(receipt.AiEvidenceReceiptError) as exc_extra:
        receipt.build_evidence_receipt(
            result_extra, prepared, _pinned(), wire)
    assert exc_extra.value.code == receipt.k_err_extra_part

    with pytest.raises(receipt.AiEvidenceReceiptError) as exc_camera:
        receipt.build_evidence_receipt(
            dataclasses.replace(result, camera_key="other"),
            prepared, _pinned(), wire)
    assert exc_camera.value.code == receipt.k_err_pinned_ref

    with pytest.raises(receipt.AiEvidenceReceiptError) as exc_ref:
        receipt.build_evidence_receipt(
            result, prepared,
            dataclasses.replace(_pinned(), source=receipt.PinnedSourceRef(
                "pkg-source", 3, "x")),
            wire)
    assert exc_ref.value.code == receipt.k_err_pinned_ref

    with pytest.raises(receipt.AiEvidenceReceiptError) as exc_wire:
        receipt.build_evidence_receipt(
            result, prepared, _pinned(), b"")
    assert exc_wire.value.code == receipt.k_err_request_wire


def _make_clip(path_video: Path) -> None:
    path_video.parent.mkdir(parents=True, exist_ok=True)
    if shutil.which("ffmpeg") is None or shutil.which("ffprobe") is None:
        pytest.skip("ffmpeg and ffprobe are required for real clip receipt test")
    subprocess.run(
        [
            "ffmpeg", "-y", "-loglevel", "error",
            "-f", "lavfi", "-i", "testsrc=size=320x240:rate=10:duration=0.8",
            "-c:v", "libx264", "-pix_fmt", "yuv420p",
            "-movflags", "+faststart", str(path_video),
        ],
        check=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
    )


def _real_env() -> tuple[Path, List[media.ManifestFile], media.MaterializeResult]:
    path_root = Path("/tmp/opencode") / f"sp-ai-evidence-receipt-{uuid.uuid4().hex}"
    path_root.mkdir(parents=True, exist_ok=False)
    try:
        str_video = "previews/episodes/000007/front.mp4"
        str_index = "previews/index.json"
        path_video = path_root / str_video
        _make_clip(path_video)
        v_times = [0, 100_000, 200_000, 300_000, 400_000, 500_000,
                   600_000, 700_000]
        js_index = {
            "schema_version": 1,
            "source": {"package_id": "pkg-source", "version": 3,
                       "raw_digest": "d" * 64},
            "cameras": ["front"],
            "episodes": [{
                "episode_index": 7,
                "frame_count": len(v_times),
                "duration_us": v_times[-1],
                "frame_timestamps_us": v_times,
                "camera_durations_us": {"front": 800_000},
                "cameras": {"front": str_video},
            }],
        }
        path_index = path_root / str_index
        path_index.parent.mkdir(parents=True, exist_ok=True)
        path_index.write_bytes(json.dumps(js_index, sort_keys=True).encode("utf-8"))
        v_manifest: List[media.ManifestFile] = []
        for str_rel in (str_index, str_video):
            path_file = path_root / str_rel
            data = path_file.read_bytes()
            v_manifest.append(media.ManifestFile(
                path=str_rel, local_path=str_rel,
                sha256=hashlib.sha256(data).hexdigest(),
                size_bytes=len(data)))
        result = media.materialize_preview_segment(media.MaterializeRequest(
            work_root=path_root,
            manifest_files=tuple(v_manifest),
            episode_index=7,
            camera_key="front",
            window_start_us=200_000,
            window_end_us=600_000,
            sample_period_us=150_000,
            max_image_edge=224,
            jpeg_quality=80,
            task_id=k_task_id,
            window_id=k_window_id,
            source_package_id="pkg-source",
            source_version=3,
            raw_digest="d" * 64,
        ))
        return path_root, v_manifest, result
    except Exception:
        shutil.rmtree(path_root, ignore_errors=True)
        raise


def test_real_clip_receipt_real_hashes_and_order() -> None:
    path_root, _v_manifest, result = _real_env()
    try:
        bundle = prompts.build_annotation_prompt(
            episode_id="7",
            window_id=k_window_id,
            window_start_us=200_000,
            window_end_us=600_000,
            allowed_labels={"interval": {k_label_id}, "point": ()},
            evidence=result.evidence,
            allowed_arms=("left", "right", "both"),
            label_names={k_label_id: "pick"},
        )
        prepared = executor.PreparedPromptWindow(
            task_id=k_task_id,
            task_kind=validator.k_task_annotation,
            episode_id="7",
            window_id=k_window_id,
            window_start_us=200_000,
            window_end_us=600_000,
            prompt=bundle,
            evidence_parts=result.evidence_parts,
            allowed_labels={"interval": {k_label_id}, "point": ()},
        )
        request_wire = prompts.build_structured_request_body(
            bundle, model="gpt-4o-mini", evidence_parts=result.evidence_parts)
        pinned = receipt.PinnedEvidenceRefs(
            source=receipt.PinnedSourceRef("pkg-source", 3, "a" * 64),
            preview=receipt.PinnedPreviewRef("pkg-preview", 4, "b" * 64),
            index=receipt.PinnedIndexRef("e" * 32, "c" * 64),
            camera=receipt.PinnedCameraRef("front", "f" * 32, "d" * 64),
        )
        built = receipt.build_evidence_receipt(
            result, prepared, pinned, request_wire)
        again = receipt.build_evidence_receipt(
            result, prepared, pinned, request_wire)

        assert built.manifest["frame_count"] == len(result.frames)
        assert built.manifest["frames"] == [
            {
                "evidence_id": frame.evidence_id,
                "part_ordinal": n_index + 1,
                "source_frame_index": frame.source_frame_index,
                "source_time_us": frame.source_time_us,
                "media_pts_us": frame.media_pts_us,
                "jpeg_sha256": frame.jpeg_sha256,
                "width": frame.width,
                "height": frame.height,
            }
            for n_index, frame in enumerate(sorted(
                result.frames, key=lambda item: item.evidence_id))
        ]
        assert built.evidence_digest == again.evidence_digest
        assert built.request_digest == again.request_digest
        assert built.request_digest == hashlib.sha256(request_wire).hexdigest()
        assert built.evidence_digest == hashlib.sha256(
            canonical_json(built.manifest).encode("utf-8")).hexdigest()
        for js_frame, frame in zip(
                built.manifest["frames"],
                sorted(result.frames, key=lambda item: item.evidence_id)):
            assert js_frame["jpeg_sha256"] == frame.jpeg_sha256
            assert hashlib.sha256(frame.jpeg_bytes).hexdigest() == \
                js_frame["jpeg_sha256"]
        str_canonical = canonical_json(built.manifest)
        assert k_jpeg not in str_canonical.encode("utf-8")
        assert "data:image" not in str_canonical
        assert "http://" not in str_canonical
        assert "https://" not in str_canonical
        assert "/tmp/" not in str_canonical
        assert "front.mp4" not in str_canonical
    finally:
        shutil.rmtree(path_root, ignore_errors=True)


def _two_frame_fixture():
    jpeg_1 = b"\xff\xd8\xff\xd9"
    jpeg_2 = b"\xff\xd8\xff\xda"
    sha_1 = hashlib.sha256(jpeg_1).hexdigest()
    sha_2 = hashlib.sha256(jpeg_2).hexdigest()
    id_1 = "7" * 32
    id_2 = "8" * 32
    evidence = [
        {"evidence_id": id_1, "modality": "frame", "time_us": 300_000,
         "locator": "camera:front/frame:1"},
        {"evidence_id": id_2, "modality": "frame", "time_us": 500_000,
         "locator": "camera:front/frame:2"},
    ]
    bundle = prompts.build_annotation_prompt(
        episode_id=k_episode,
        window_id=k_window_id,
        window_start_us=0,
        window_end_us=1_000_000,
        allowed_labels={"interval": {k_label_id}, "point": ()},
        evidence=evidence,
        allowed_arms=("left", "right", "both"),
        label_names={k_label_id: "pick"},
    )
    parts = [
        prompts.EvidencePart(id_1, "frame", protocol.InputImage(jpeg_1)),
        prompts.EvidencePart(id_2, "frame", protocol.InputImage(jpeg_2)),
    ]
    prepared = executor.PreparedPromptWindow(
        task_id=k_task_id,
        task_kind=validator.k_task_annotation,
        episode_id=k_episode,
        window_id=k_window_id,
        window_start_us=0,
        window_end_us=1_000_000,
        prompt=bundle,
        evidence_parts=parts,
        allowed_labels={"interval": {k_label_id}, "point": ()},
    )
    frame_1 = media.MediaFrame(
        evidence_id=id_1, camera_key="front", source_frame_index=1,
        source_time_us=300_000, media_pts_us=300_000, jpeg_bytes=jpeg_1,
        jpeg_sha256=sha_1, width=16, height=12)
    frame_2 = media.MediaFrame(
        evidence_id=id_2, camera_key="front", source_frame_index=2,
        source_time_us=500_000, media_pts_us=500_000, jpeg_bytes=jpeg_2,
        jpeg_sha256=sha_2, width=16, height=12)
    result = media.MaterializeResult(
        episode_index=7, camera_key="front", window_start_us=0,
        window_end_us=1_000_000, episode_duration_us=1_000_000,
        frames=(frame_1, frame_2),
        evidence=(evidence[0], evidence[1]),
        evidence_parts=tuple(parts), gaps=(),
        extractor_version="ai-materializer@1.0.0",
        codec_versions={}, total_jpeg_bytes=len(jpeg_1) + len(jpeg_2))
    wire = _valid_wire(prepared)
    return result, prepared, wire


def _reserialize(js_wire: Dict[str, Any]) -> bytes:
    return json.dumps(
        js_wire, ensure_ascii=False, separators=(",", ":")).encode("utf-8")


def test_request_wire_must_match_prepared_evidence() -> None:
    result, prepared, wire = _two_frame_fixture()
    built = receipt.build_evidence_receipt(result, prepared, _pinned(), wire)
    js_wire = json.loads(wire)
    lst_content = js_wire["input"][0]["content"]
    assert len(lst_content) == 3

    # 同一形状但替换了第一张图。
    js_changed = json.loads(wire)
    lst_changed = js_changed["input"][0]["content"]
    lst_changed[1]["image_url"] = lst_changed[2]["image_url"]
    with pytest.raises(receipt.AiEvidenceReceiptError) as exc_image:
        receipt.build_evidence_receipt(
            result, prepared, _pinned(), _reserialize(js_changed))
    assert exc_image.value.code == receipt.k_err_request_wire

    # 同一形状但交换了 image part 顺序。
    js_swapped = json.loads(wire)
    lst_swapped = js_swapped["input"][0]["content"]
    lst_swapped[1], lst_swapped[2] = lst_swapped[2], lst_swapped[1]
    with pytest.raises(receipt.AiEvidenceReceiptError) as exc_swap:
        receipt.build_evidence_receipt(
            result, prepared, _pinned(), _reserialize(js_swapped))
    assert exc_swap.value.code == receipt.k_err_request_wire

    # 同一形状但少了一张图。
    js_missing = json.loads(wire)
    js_missing["input"][0]["content"] = \
        js_missing["input"][0]["content"][:2]
    with pytest.raises(receipt.AiEvidenceReceiptError) as exc_missing_image:
        receipt.build_evidence_receipt(
            result, prepared, _pinned(), _reserialize(js_missing))
    assert exc_missing_image.value.code == receipt.k_err_request_wire

    unchanged = receipt.build_evidence_receipt(
        result, prepared, _pinned(), wire)
    assert unchanged.evidence_digest == built.evidence_digest
    assert unchanged.request_digest == built.request_digest


def test_qc_task_kind_and_prompt_task_kind_are_explicit() -> None:
    result, _annotation_prepared, _frame, part = _fixed_result_and_prepared()
    evidence = [{
        "evidence_id": k_evidence_id,
        "modality": "frame",
        "time_us": 500_000,
        "locator": "camera:front/frame:1",
    }]
    bundle = prompts.build_qc_review_prompt(
        episode_id=k_episode,
        window_id=k_window_id,
        window_start_us=0,
        window_end_us=1_000_000,
        segments=[{
            "event_id": "a" * 32,
            "kind": "interval",
            "label_id": k_label_id,
            "label_name": "pick",
            "start_us": 100_000,
            "end_us": 900_000,
        }],
        evidence=evidence,
        rule_findings=(),
        input_gaps=(),
    )
    prepared = executor.PreparedPromptWindow(
        task_id=k_task_id,
        task_kind=validator.k_task_qc,
        episode_id=k_episode,
        window_id=k_window_id,
        window_start_us=0,
        window_end_us=1_000_000,
        prompt=bundle,
        evidence_parts=[part],
        expected_event_ids={"a" * 32},
    )
    wire = _valid_wire(prepared)
    built = receipt.build_evidence_receipt(
        result, prepared, _pinned(), wire)
    assert built.manifest["task_kind"] == validator.k_task_qc == "QC_ADVISORY"
    assert built.manifest["prompt_task_kind"] == \
        prompts.k_task_qc_review == "QC_SEGMENT_REVIEW"
    assert built.evidence_digest == hashlib.sha256(
        canonical_json(built.manifest).encode("utf-8")).hexdigest()

    bad = dataclasses.replace(
        prepared, prompt=_annotation_prepared.prompt)
    with pytest.raises(receipt.AiEvidenceReceiptError) as exc_map:
        receipt.build_evidence_receipt(result, bad, _pinned(), wire)
    assert exc_map.value.code == receipt.k_err_invalid_input


def _profile(*, str_protocol: str = executor.k_protocol_responses,
             model: str = "gpt-4o-mini",
             max_output_tokens: int = 4096
             ) -> executor.FrozenPromptProfile:
    return executor.FrozenPromptProfile(
        model=model, expected_response_model=model,
        max_output_tokens=max_output_tokens, protocol=str_protocol)


def _chat_wire(prepared: executor.PreparedPromptWindow,
               model: str = "gpt-4o-mini") -> bytes:
    """独立用协议构造器重建 prompt_json Chat wire（含可信 Schema 指令）。"""
    return chat_protocol.build_chat_completions_request(
        prepared.prompt, model=model,
        evidence_parts=prepared.evidence_parts,
        system_instructions=prompts.build_prompt_json_instructions(
            prepared.prompt.instructions, prepared.prompt.json_schema))


def test_explicit_profile_is_bytes_exact_and_never_infers_protocol() -> None:
    result, prepared, _frame, _part = _fixed_result_and_prepared()
    responses_wire = prompts.build_structured_request_body(
        prepared.prompt, model="gpt-4o-mini",
        evidence_parts=prepared.evidence_parts)
    chat_wire = _chat_wire(prepared)

    built_responses = receipt.build_evidence_receipt(
        result, prepared, _pinned(), responses_wire, profile=_profile())
    built_chat = receipt.build_evidence_receipt(
        result, prepared, _pinned(), chat_wire,
        profile=_profile(str_protocol=chat_protocol.k_protocol))

    assert built_responses.request_digest == hashlib.sha256(
        responses_wire).hexdigest()
    assert built_chat.request_digest == hashlib.sha256(
        chat_wire).hexdigest()
    assert built_responses.evidence_digest == built_chat.evidence_digest

    # 显式 profile 与 wire 的实际协议不一致：字节比较拒绝，不回退/推断。
    with pytest.raises(receipt.AiEvidenceReceiptError) as exc_cross:
        receipt.build_evidence_receipt(
            result, prepared, _pinned(), chat_wire, profile=_profile())
    assert exc_cross.value.code == receipt.k_err_request_wire

    with pytest.raises(receipt.AiEvidenceReceiptError) as exc_cross_rev:
        receipt.build_evidence_receipt(
            result, prepared, _pinned(), responses_wire,
            profile=_profile(str_protocol=chat_protocol.k_protocol))
    assert exc_cross_rev.value.code == receipt.k_err_request_wire

    # 省略 profile 保持既有严格 Responses 校验：Chat wire 仍被拒绝。
    with pytest.raises(receipt.AiEvidenceReceiptError) as exc_legacy:
        receipt.build_evidence_receipt(
            result, prepared, _pinned(), chat_wire)
    assert exc_legacy.value.code == receipt.k_err_request_wire


def test_explicit_profile_rejects_any_wire_byte_change() -> None:
    result, prepared, _frame, _part = _fixed_result_and_prepared()
    chat_wire = _chat_wire(prepared)
    chat_profile = _profile(str_protocol=chat_protocol.k_protocol)

    built = receipt.build_evidence_receipt(
        result, prepared, _pinned(), chat_wire, profile=chat_profile)
    assert built.request_digest == hashlib.sha256(chat_wire).hexdigest()

    tampered = bytearray(chat_wire)
    tampered[chat_wire.index(b"gpt-4o-mini")] = ord("G")
    with pytest.raises(receipt.AiEvidenceReceiptError) as exc_model:
        receipt.build_evidence_receipt(
            result, prepared, _pinned(), bytes(tampered),
            profile=chat_profile)
    assert exc_model.value.code == receipt.k_err_request_wire

    # 同形状但替换内联图片字节：仍必须与独立重建的 wire 完全一致。
    js_wire = json.loads(chat_wire)
    js_wire["messages"][1]["content"][1]["image_url"]["url"] = \
        "data:image/jpeg;base64,AAAA"
    with pytest.raises(receipt.AiEvidenceReceiptError) as exc_image:
        receipt.build_evidence_receipt(
            result, prepared, _pinned(), _reserialize(js_wire),
            profile=chat_profile)
    assert exc_image.value.code == receipt.k_err_request_wire

    legacy_profile = _profile()
    with pytest.raises(receipt.AiEvidenceReceiptError) as exc_wrong_type:
        receipt.build_evidence_receipt(
            result, prepared, _pinned(), chat_wire,
            profile=object())
    assert exc_wrong_type.value.code == receipt.k_err_request_wire
    assert legacy_profile.protocol == executor.k_protocol_responses
