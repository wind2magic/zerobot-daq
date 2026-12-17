"""AI 媒体 -> Prompt -> Prepared executor 的离线端到端夹具。

只生成一个极小的本地 H.264 片段并读取真实 `previews/index.json` 形状；不联网、
不读密钥、不调用模型、不启动服务。目的是验证：

- 真实预览 PTS -> `EvidencePart` 媒体绑定按 `ai_prompts` 的冻结顺序进入 wire；
- annotation v1 与独立的 `QC_SEGMENT_REVIEW` v2 两条 Prompt 路径；
- `execute_prepared_window` 的 fresh grant、唯一 sender、摘要与结果校验；
- wrong digest / 无帧 / 不支持证据时零发送，grant 重放不产生第二次 send。
"""

from __future__ import annotations

import base64
import dataclasses
import hashlib
import json
import shutil
import subprocess
import sys
import uuid
from pathlib import Path
from typing import Any, Dict, List, Optional, Sequence

import pytest

k_repo_root = Path(__file__).resolve().parents[2]
for str_path in (str(k_repo_root / "python"), str(k_repo_root / "worker")):
    if str_path not in sys.path:
        sys.path.insert(0, str_path)

from sp_worker import ai_prompts as prompts
from sp_worker import ai_responses_protocol as protocol
from sp_worker import ai_window_executor as executor
from sp_worker import ai_window_media as media
from sp_worker import ai_window_result as validator

k_task_id = "1" * 32
k_window_id = "2" * 32
k_label_id = "9" * 32
k_qc_event_1 = "a" * 32
k_qc_event_2 = "b" * 32
k_call_key = "c" * 32
k_model = "gpt-4o-mini"
k_camera = "front"
k_episode = 7
k_video_rel = "previews/episodes/000007/front.mp4"
k_index_rel = "previews/index.json"
k_frame_times = [0, 100_000, 200_000, 300_000, 400_000, 500_000, 600_000, 700_000]
k_camera_duration = 800_000
k_window_start = 200_000
k_window_end = 600_000
k_jpeg_prefix = "data:image/jpeg;base64,"


def _sha256(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def _make_clip(path_video: Path) -> None:
    path_video.parent.mkdir(parents=True, exist_ok=True)
    if shutil.which("ffmpeg") is None or shutil.which("ffprobe") is None:
        pytest.skip("ffmpeg and ffprobe are required for media integration tests")
    subprocess.run(
        [
            "ffmpeg", "-y", "-loglevel", "error",
            "-f", "lavfi", "-i", "testsrc=size=320x240:rate=10:duration=0.8",
            "-c:v", "libx264", "-pix_fmt", "yuv420p",
            "-movflags", "+faststart", str(path_video),
        ],
        check=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
    )


def _write_env(path_root: Path) -> List[media.ManifestFile]:
    path_video = path_root / k_video_rel
    _make_clip(path_video)
    js_index = {
        "schema_version": 1,
        "source": {
            "package_id": "pkg-source",
            "version": 3,
            "raw_digest": "d" * 64,
        },
        "converter": {"name": "lerobot-v3-preview", "version": "1.0.0"},
        "cameras": [k_camera],
        "episodes": [{
            "episode_index": k_episode,
            "frame_count": len(k_frame_times),
            "duration_us": k_frame_times[-1],
            "frame_timestamps_us": list(k_frame_times),
            "camera_durations_us": {k_camera: k_camera_duration},
            "cameras": {k_camera: k_video_rel},
        }],
    }
    path_index = path_root / k_index_rel
    path_index.parent.mkdir(parents=True, exist_ok=True)
    path_index.write_bytes(json.dumps(js_index, sort_keys=True).encode("utf-8"))
    v_files: List[media.ManifestFile] = []
    for str_rel in (k_index_rel, k_video_rel):
        path_file = path_root / str_rel
        data = path_file.read_bytes()
        v_files.append(media.ManifestFile(
            path=str_rel,
            local_path=str_rel,
            sha256=_sha256(data),
            size_bytes=len(data),
        ))
    return v_files


def _request(path_root: Path, v_manifest: Sequence[media.ManifestFile], *,
             n_start: int = k_window_start,
             n_end: int = k_window_end) -> media.MaterializeRequest:
    return media.MaterializeRequest(
        work_root=path_root,
        manifest_files=tuple(v_manifest),
        episode_index=k_episode,
        camera_key=k_camera,
        window_start_us=n_start,
        window_end_us=n_end,
        sample_period_us=150_000,
        max_image_edge=224,
        jpeg_quality=80,
        task_id=k_task_id,
        window_id=k_window_id,
        source_package_id="pkg-source",
        source_version=3,
        raw_digest="d" * 64,
    )


@pytest.fixture(scope="module")
def media_env() -> tuple[Path, List[media.ManifestFile], media.MaterializeResult]:
    path_root = Path("/tmp/opencode") / f"sp-ai-media-execution-{uuid.uuid4().hex}"
    path_root.mkdir(parents=True, exist_ok=False)
    try:
        v_manifest = _write_env(path_root)
        result = media.materialize_preview_segment(_request(path_root, v_manifest))
        yield path_root, v_manifest, result
    finally:
        shutil.rmtree(path_root, ignore_errors=True)


class _GrantBegin:
    """记录 begin-call，返回本次 fresh grant；可注入错误摘要。"""

    def __init__(self, *, str_digest: Optional[str] = None) -> None:
        self.calls: List[tuple[str, str, str, str]] = []
        self.str_digest = str_digest

    def __call__(self, task_id: str, window_id: str,
                 request_digest: str, call_key: str) -> executor.GrantReceipt:
        self.calls.append((task_id, window_id, request_digest, call_key))
        return executor.GrantReceipt(
            granted=True,
            task_id=task_id,
            window_id=window_id,
            request_digest=self.str_digest or request_digest,
            permit_id=call_key,
        )


class _ReplayBegin(_GrantBegin):
    """第一次 fresh grant；第二次返回旧 permit，模拟同一 grant 重放。"""

    def __call__(self, task_id: str, window_id: str,
                 request_digest: str, call_key: str) -> executor.GrantReceipt:
        self.calls.append((task_id, window_id, request_digest, call_key))
        if len(self.calls) == 1:
            return executor.GrantReceipt(
                granted=True,
                task_id=task_id,
                window_id=window_id,
                request_digest=request_digest,
                permit_id=call_key,
            )
        return executor.GrantReceipt(
            granted=True,
            task_id=task_id,
            window_id=window_id,
            request_digest=request_digest,
            permit_id="f" * 32,
        )


class _RecordSend:
    """记录唯一 sender 调用并返回一条完成 wire。"""

    def __init__(self, response: bytes) -> None:
        self.calls: List[tuple[executor.GrantReceipt, bytes]] = []
        self.response = response

    def __call__(self, receipt: executor.GrantReceipt,
                 request_body: bytes) -> bytes:
        self.calls.append((receipt, request_body))
        return self.response


def _wire_from_model(js_model: Dict[str, Any]) -> bytes:
    return json.dumps({
        "id": "resp-fake",
        "object": "response",
        "status": "completed",
        "model": k_model,
        "incomplete_details": None,
        "output": [{
            "id": "msg-fake",
            "type": "message",
            "status": "completed",
            "role": "assistant",
            "content": [{
                "type": "output_text",
                "text": json.dumps(js_model, ensure_ascii=False),
                "annotations": [],
            }],
        }],
        "usage": None,
    }).encode("utf-8")


def _profile() -> executor.FrozenPromptProfile:
    return executor.FrozenPromptProfile(
        model=k_model,
        expected_response_model=k_model,
        max_output_tokens=1024,
    )


def _annotation_prepared(result: media.MaterializeResult):
    allowed_labels = {"interval": {k_label_id}, "point": ()}
    bundle = prompts.build_annotation_prompt(
        episode_id=str(k_episode),
        window_id=k_window_id,
        window_start_us=k_window_start,
        window_end_us=k_window_end,
        allowed_labels=allowed_labels,
        evidence=result.evidence,
        allowed_arms=("left", "right", "both"),
        label_names={k_label_id: "pick"},
    )
    return executor.PreparedPromptWindow(
        task_id=k_task_id,
        task_kind=validator.k_task_annotation,
        episode_id=str(k_episode),
        window_id=k_window_id,
        window_start_us=k_window_start,
        window_end_us=k_window_end,
        prompt=bundle,
        evidence_parts=result.evidence_parts,
        allowed_labels=allowed_labels,
    )


def _qc_prepared(result: media.MaterializeResult):
    js_segment_1 = {
        "event_id": k_qc_event_1,
        "kind": "interval",
        "label_id": k_label_id,
        "label_name": "pick",
        "start_us": 220_000,
        "end_us": 300_000,
    }
    js_segment_2 = {
        "event_id": k_qc_event_2,
        "kind": "interval",
        "label_id": k_label_id,
        "label_name": "pick",
        "start_us": 350_000,
        "end_us": 500_000,
    }
    bundle = prompts.build_qc_review_prompt(
        episode_id=str(k_episode),
        window_id=k_window_id,
        window_start_us=k_window_start,
        window_end_us=k_window_end,
        segments=[js_segment_1, js_segment_2],
        evidence=result.evidence,
        rule_findings=(),
        input_gaps=(),
    )
    return executor.PreparedPromptWindow(
        task_id=k_task_id,
        task_kind=validator.k_task_qc,
        episode_id=str(k_episode),
        window_id=k_window_id,
        window_start_us=k_window_start,
        window_end_us=k_window_end,
        prompt=bundle,
        evidence_parts=result.evidence_parts,
        expected_event_ids={k_qc_event_1, k_qc_event_2},
    )


def _annotation_model(result: media.MaterializeResult) -> Dict[str, Any]:
    str_evidence = result.frames[0].evidence_id
    return {
        "schema_version": prompts.k_schema_version_annotation,
        "task_kind": validator.k_task_annotation,
        "episode_id": str(k_episode),
        "window_id": k_window_id,
        "items": [{
            "kind": "interval",
            "label_id": k_label_id,
            "start_us": 250_000,
            "end_us": 500_000,
            "attrs": {"arm": "left", "object_id": None},
            "evidence_ids": [str_evidence],
            "rationale": "合成片段中的抓取候选。",
            "confidence": 0.8,
            "note": "机械臂接近并抓取目标物体。",
        }],
        "limitations": [],
    }


def _qc_model(result: media.MaterializeResult) -> Dict[str, Any]:
    str_evidence = result.frames[0].evidence_id
    return {
        "schema_version": prompts.k_schema_version_qc_review,
        "task_kind": prompts.k_task_qc_review,
        "episode_id": str(k_episode),
        "window_id": k_window_id,
        "items": [
            {
                "event_id": k_qc_event_1,
                "status": prompts.k_status_supported,
                "conclusion": "现有片段与证据一致。",
                "evidence_ids": [str_evidence],
                "recommendation": None,
                "confidence": 0.8,
            },
            {
                "event_id": k_qc_event_2,
                "status": prompts.k_status_supported,
                "conclusion": "现有片段与证据一致。",
                "evidence_ids": [str_evidence],
                "recommendation": None,
                "confidence": 0.8,
            },
        ],
        "limitations": [],
    }


def _assert_wire_images(js_wire: Dict[str, Any],
                        prepared: executor.PreparedPromptWindow,
                        result: media.MaterializeResult) -> None:
    """wire 图像严格按 bundle.evidence 顺序，并逐张对应真实源帧时间。"""
    lst_content = js_wire["input"][0]["content"]
    assert lst_content[0] == {
        "type": "input_text", "text": prepared.prompt.user_text}
    assert len(lst_content) == 1 + len(prepared.prompt.evidence)
    map_frames = {frame.evidence_id: frame for frame in result.frames}
    v_ids = [descriptor.evidence_id for descriptor in prepared.prompt.evidence]
    assert v_ids == sorted(v_ids)
    for js_part, descriptor in zip(lst_content[1:], prepared.prompt.evidence):
        assert js_part["type"] == "input_image"
        assert js_part["detail"] == "low"
        assert js_part["image_url"].startswith(k_jpeg_prefix)
        data = base64.b64decode(js_part["image_url"][len(k_jpeg_prefix):])
        frame = map_frames[descriptor.evidence_id]
        assert _sha256(data) == frame.jpeg_sha256
        assert descriptor.time_us == frame.source_time_us
        assert k_window_start <= descriptor.time_us < k_window_end


def test_annotation_media_prompt_executor_end_to_end(
        media_env: tuple[Path, List[media.ManifestFile], media.MaterializeResult]) -> None:
    _path_root, _v_manifest, result = media_env
    prepared = _annotation_prepared(result)
    js_model = _annotation_model(result)
    begin = _GrantBegin()
    send = _RecordSend(_wire_from_model(js_model))

    outcome = executor.execute_prepared_window(
        profile=_profile(), prepared=prepared, begin_call=begin, send=send,
        call_key=k_call_key)

    assert outcome.success is True
    assert outcome.result == js_model
    assert outcome.model == k_model
    assert len(begin.calls) == 1
    assert len(send.calls) == 1
    assert outcome.request_digest == _sha256(send.calls[0][1])
    assert begin.calls[0] == (
        k_task_id, k_window_id, _sha256(send.calls[0][1]), k_call_key)

    js_wire = json.loads(send.calls[0][1])
    assert js_wire["text"]["format"]["name"] == prompts.k_schema_name_annotation
    _assert_wire_images(js_wire, prepared, result)

    js_item = outcome.result["items"][0]
    assert js_item["label_id"] == k_label_id
    assert js_item["attrs"]["arm"] == "left"
    assert k_window_start <= js_item["start_us"] < js_item["end_us"] <=\
        k_window_end
    assert js_item["evidence_ids"] == [result.frames[0].evidence_id]


def test_qc_two_segments_media_prompt_executor_end_to_end(
        media_env: tuple[Path, List[media.ManifestFile], media.MaterializeResult]) -> None:
    _path_root, _v_manifest, result = media_env
    prepared = _qc_prepared(result)
    js_model = _qc_model(result)
    begin = _GrantBegin()
    send = _RecordSend(_wire_from_model(js_model))

    outcome = executor.execute_prepared_window(
        profile=_profile(), prepared=prepared, begin_call=begin, send=send,
        call_key=k_call_key)

    assert outcome.success is True
    assert outcome.result == js_model
    assert len(begin.calls) == 1
    assert len(send.calls) == 1
    js_wire = json.loads(send.calls[0][1])
    assert js_wire["text"]["format"]["name"] == prompts.k_schema_name_qc_review
    _assert_wire_images(js_wire, prepared, result)

    lst_items = outcome.result["items"]
    assert [js_item["event_id"] for js_item in lst_items] == [
        k_qc_event_1, k_qc_event_2]
    assert len({js_item["event_id"] for js_item in lst_items}) == 2
    set_evidence = {tuple(js_item["evidence_ids"]) for js_item in lst_items}
    assert set_evidence == {(result.frames[0].evidence_id,)}
    assert all(js_item["status"] == prompts.k_status_supported
               for js_item in lst_items)


def test_wrong_digest_and_unsupported_evidence_send_nothing(
        media_env: tuple[Path, List[media.ManifestFile], media.MaterializeResult]) -> None:
    _path_root, _v_manifest, result = media_env
    prepared = _annotation_prepared(result)
    js_model = _annotation_model(result)

    begin_bad_digest = _GrantBegin(str_digest="0" * 64)
    send_bad_digest = _RecordSend(_wire_from_model(js_model))
    outcome_bad_digest = executor.execute_prepared_window(
        profile=_profile(), prepared=prepared,
        begin_call=begin_bad_digest, send=send_bad_digest, call_key=k_call_key)
    assert outcome_bad_digest.code == executor.k_code_grant_mismatch
    assert len(begin_bad_digest.calls) == 1
    assert send_bad_digest.calls == []

    lst_bad_parts = list(prepared.evidence_parts)
    lst_bad_parts[0] = prompts.EvidencePart(
        lst_bad_parts[0].evidence_id, "frame",
        protocol.InputText("not an image"))
    prepared_bad = dataclasses.replace(
        prepared, evidence_parts=lst_bad_parts)
    begin_unsupported = _GrantBegin()
    send_unsupported = _RecordSend(_wire_from_model(js_model))
    outcome_unsupported = executor.execute_prepared_window(
        profile=_profile(), prepared=prepared_bad,
        begin_call=begin_unsupported, send=send_unsupported,
        call_key=k_call_key)
    assert outcome_unsupported.code == prompts.k_err_wire_evidence
    assert begin_unsupported.calls == []
    assert send_unsupported.calls == []


def test_no_frame_never_calls_executor(
        media_env: tuple[Path, List[media.ManifestFile], media.MaterializeResult]) -> None:
    path_root, v_manifest, _result = media_env
    begin = _GrantBegin()
    send = _RecordSend(b"{}")
    with pytest.raises(media.AiWindowMediaError) as exc:
        media.materialize_preview_segment(
            _request(path_root, v_manifest, n_start=50_000, n_end=90_000))
    assert exc.value.code == media.k_err_window_gap
    assert begin.calls == []
    assert send.calls == []


def test_grant_replay_does_not_send_twice(
        media_env: tuple[Path, List[media.ManifestFile], media.MaterializeResult]) -> None:
    _path_root, _v_manifest, result = media_env
    prepared = _annotation_prepared(result)
    js_model = _annotation_model(result)
    begin = _ReplayBegin()
    send = _RecordSend(_wire_from_model(js_model))

    first = executor.execute_prepared_window(
        profile=_profile(), prepared=prepared, begin_call=begin, send=send,
        call_key=k_call_key)
    second = executor.execute_prepared_window(
        profile=_profile(), prepared=prepared, begin_call=begin, send=send,
        call_key=k_call_key)

    assert first.success is True
    assert second.code == executor.k_code_grant_replay
    assert len(begin.calls) == 2
    assert len(send.calls) == 1
