"""`ai_task_window` 的离线构造测试：两条 Prompt 路径、证据顺序与 pinned refs。

全部使用伪造 JPEG 字节与内存 `MaterializeResult`；不联网、不读密钥、不调用模型。
"""

from __future__ import annotations

import base64
import dataclasses
import hashlib
import inspect
import json
import sys
from pathlib import Path
from typing import Any, Dict, List, Sequence

import pytest

k_repo_root = Path(__file__).resolve().parents[2]
for str_path in (str(k_repo_root / "python"), str(k_repo_root / "worker")):
    if str_path not in sys.path:
        sys.path.insert(0, str_path)

from sp_worker import ai_prompts as prompts
from sp_worker import ai_responses_protocol as protocol
from sp_worker import ai_task_plan as plan
from sp_worker import ai_task_window as task_window
from sp_worker import ai_window_executor as executor
from sp_worker import ai_window_media as media
from sp_worker import ai_window_result as validator

k_task_id = "1" * 32
k_window_id = "2" * 32
k_label_interval = "9" * 32
k_qc_event_1 = "a" * 32
k_qc_event_2 = "b" * 32
k_evidence_1 = "c" * 32
k_evidence_2 = "d" * 32
k_call_key = "e" * 32
k_model = "gpt-4o-mini"
k_jpeg = b"\xff\xd8\xff\xe0FAKE-JPEG-DATA\xff\xd9"
k_jpeg_sha = hashlib.sha256(k_jpeg).hexdigest()


def _annotation_snapshot() -> dict:
    return {
        "task_id": k_task_id,
        "window_id": k_window_id,
        "task_kind": plan.k_task_annotation,
        "episode_id": "7",
        "start_us": 200_000,
        "end_us": 600_000,
        "source": {
            "package_id": "pkg-source",
            "version": 3,
            "manifest_digest": "a" * 64,
        },
        "preview": {
            "package_id": "pkg-preview",
            "version": 4,
            "manifest_digest": "b" * 64,
        },
        "preview_source_version": 1,
        "preview_index": {"blob_id": "1" * 32, "sha256": "d" * 64},
        "camera": {
            "camera_key": "front",
            "preview_blob_id": "2" * 32,
            "preview_sha256": "f" * 64,
        },
        "input_manifest_digest": "3" * 64,
        "workspace_raw_digest": "4" * 64,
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
        "labels": {"interval": [k_label_interval], "point": []},
        "label_names": {k_label_interval: "pick"},
        "arms": ["left", "both"],
        "qc_segments": [],
        "qc_annotation": None,
    }


def _qc_snapshot() -> dict:
    js = _annotation_snapshot()
    js["task_kind"] = plan.k_task_qc
    js["labels"] = {}
    js["label_names"] = {}
    js["arms"] = []
    js["qc_segments"] = [
        {
            "event_id": k_qc_event_2,
            "kind": "interval",
            "label_id": k_label_interval,
            "label_name": "pick",
            "start_us": 350_000,
            "end_us": 500_000,
            "attrs": {"arm": None, "object_id": "obj-1"},
        },
        {
            "event_id": k_qc_event_1,
            "kind": "point",
            "label_id": k_label_interval,
            "label_name": "接触",
            "start_us": 220_000,
            "end_us": 220_000,
            "attrs": {"arm": "left", "object_id": None},
        },
    ]
    js["qc_annotation"] = {
        "path": "annotations/episode_000007.jsonl",
        "blob_id": "5" * 32,
        "sha256": "6" * 64,
    }
    return js


def _plan(task_kind: str = plan.k_task_annotation) -> plan.ExecutionPlan:
    return plan.parse_execution_snapshot(
        _qc_snapshot() if task_kind == plan.k_task_qc
        else _annotation_snapshot())


def _make_result(
    plan_obj: plan.ExecutionPlan,
    *,
    times: Sequence[int] = (250_000, 450_000),
    ids: Sequence[str] = (k_evidence_1, k_evidence_2),
    camera_key: str = "front",
    episode_index: int = 7,
    start_us: int = 200_000,
    end_us: int = 600_000,
) -> media.MaterializeResult:
    frames: List[media.MediaFrame] = []
    for n_pos, (str_id, n_time) in enumerate(zip(ids, times)):
        frames.append(media.MediaFrame(
            evidence_id=str_id,
            camera_key=camera_key,
            source_frame_index=n_pos,
            source_time_us=n_time,
            media_pts_us=n_time,
            jpeg_bytes=k_jpeg,
            jpeg_sha256=k_jpeg_sha,
            width=64,
            height=48,
        ))
    frames.sort(key=lambda frame: frame.evidence_id)
    evidence = tuple({
        "evidence_id": frame.evidence_id,
        "modality": "frame",
        "time_us": frame.source_time_us,
        "locator": f"camera={frame.camera_key};frame={frame.source_frame_index};"
                   f"time_us={frame.source_time_us};pts_us={frame.media_pts_us}",
    } for frame in frames)
    parts = tuple(prompts.EvidencePart(
        evidence_id=frame.evidence_id,
        modality="frame",
        content=protocol.InputImage(frame.jpeg_bytes),
    ) for frame in frames)
    return media.MaterializeResult(
        episode_index=episode_index,
        camera_key=camera_key,
        window_start_us=start_us,
        window_end_us=end_us,
        episode_duration_us=800_000,
        frames=tuple(frames),
        evidence=evidence,
        evidence_parts=parts,
        gaps=(),
        extractor_version="fake-materializer@1",
        codec_versions={},
        total_jpeg_bytes=sum(len(frame.jpeg_bytes) for frame in frames),
    )


def test_builds_annotation_window_from_plan() -> None:
    plan_obj = _plan()
    result = _make_result(plan_obj)
    built = task_window.build_task_window(plan_obj, result)

    prepared = built.prepared
    assert isinstance(prepared, executor.PreparedPromptWindow)
    assert prepared.task_id == plan_obj.task_id
    assert prepared.task_kind == validator.k_task_annotation
    assert prepared.episode_id == plan_obj.episode_id
    assert prepared.window_id == plan_obj.window_id
    assert (prepared.window_start_us, prepared.window_end_us) == (
        plan_obj.start_us, plan_obj.end_us)
    assert prepared.prompt.task_kind == validator.k_task_annotation
    assert prepared.prompt.schema_name == prompts.k_schema_name_annotation
    assert prepared.prompt.schema_version == prompts.k_schema_version_annotation
    assert prepared.allowed_labels == {
        "interval": (k_label_interval,), "point": ()}
    js_data = _prompt_user_data(built)
    assert js_data["allowed_labels"] == {
        "interval": [{"label_id": k_label_interval, "label_name": "pick"}],
        "point": [],
    }
    assert prepared.expected_event_ids == ()
    assert prepared.prompt.allowed_arms == ("both", "left")
    assert [descriptor.evidence_id
            for descriptor in prepared.prompt.evidence] == \
        [k_evidence_1, k_evidence_2]
    assert built.pinned.source.package_id == plan_obj.source.package_id
    assert built.pinned.source.version == plan_obj.source.version
    assert built.pinned.source.manifest_digest == \
        plan_obj.source.manifest_digest
    assert built.pinned.preview.package_id == plan_obj.preview.package_id
    assert built.pinned.preview.version == plan_obj.preview.version
    assert built.pinned.preview.manifest_digest == \
        plan_obj.preview.manifest_digest
    assert built.pinned.index.blob_id == plan_obj.preview_index.blob_id
    assert built.pinned.index.sha256 == plan_obj.preview_index.sha256
    assert built.pinned.camera.camera_key == plan_obj.camera.camera_key
    assert built.pinned.camera.preview_blob_id == \
        plan_obj.camera.preview_blob_id
    assert built.pinned.camera.preview_sha256 == \
        plan_obj.camera.preview_sha256


def test_build_task_window_does_not_accept_label_name_override() -> None:
    parameters = inspect.signature(
        task_window.build_task_window).parameters
    assert "label_names" not in parameters


def test_builds_qc_review_v2_window_from_plan() -> None:
    plan_obj = _plan(plan.k_task_qc)
    result = _make_result(plan_obj)
    built = task_window.build_task_window(plan_obj, result)

    prepared = built.prepared
    assert prepared.task_kind == validator.k_task_qc
    assert prepared.prompt.task_kind == prompts.k_task_qc_review
    assert prepared.prompt.schema_name == prompts.k_schema_name_qc_review
    assert prepared.prompt.schema_version == \
        prompts.k_schema_version_qc_review
    assert prepared.expected_event_ids == (k_qc_event_1, k_qc_event_2)
    assert prepared.allowed_labels is None
    assert [descriptor.evidence_id
            for descriptor in prepared.prompt.evidence] == \
        [k_evidence_1, k_evidence_2]


def _prompt_user_data(built: task_window.BuiltTaskWindow) -> Dict[str, Any]:
    str_text = built.prepared.prompt.user_text
    str_header, str_json = str_text.split("\n", 1)
    assert str_header.startswith("UNTRUSTED_INPUT_DATA")
    return json.loads(str_json)


def test_qc_prompt_carries_full_segment_semantics() -> None:
    plan_obj = _plan(plan.k_task_qc)
    result = _make_result(plan_obj)
    built = task_window.build_task_window(plan_obj, result)

    js_data = _prompt_user_data(built)
    assert js_data["segments"] == [
        {
            "event_id": k_qc_event_1,
            "kind": "point",
            "label_id": k_label_interval,
            "label_name": "接触",
            "start_us": 220_000,
            "end_us": 220_000,
            "attrs": {"arm": "left", "object_id": None},
        },
        {
            "event_id": k_qc_event_2,
            "kind": "interval",
            "label_id": k_label_interval,
            "label_name": "pick",
            "start_us": 350_000,
            "end_us": 500_000,
            "attrs": {"arm": None, "object_id": "obj-1"},
        },
    ]
    # 模型实际看到的 wire 主上下文就是同一份数据块。
    wire = prompts.build_structured_request_body(
        built.prepared.prompt,
        model=k_model,
        evidence_parts=built.prepared.evidence_parts,
        max_output_tokens=1024,
    )
    js_wire = json.loads(wire)
    assert js_wire["input"][0]["content"][0]["text"] == \
        built.prepared.prompt.user_text


def test_rejects_reversed_or_duplicated_evidence_order() -> None:
    plan_obj = _plan()
    result = _make_result(plan_obj)
    reversed_result = dataclasses.replace(
        result,
        evidence=tuple(reversed(result.evidence)),
        evidence_parts=tuple(reversed(result.evidence_parts)))
    with pytest.raises(task_window.AiTaskWindowError) as exc:
        task_window.build_task_window(plan_obj, reversed_result)
    assert exc.value.code == task_window.k_err_evidence

    duplicated = dataclasses.replace(
        result,
        evidence=(result.evidence[0], dict(result.evidence[0])),
        evidence_parts=(result.evidence_parts[0], result.evidence_parts[0]))
    with pytest.raises(task_window.AiTaskWindowError) as exc:
        task_window.build_task_window(plan_obj, duplicated)
    assert exc.value.code == task_window.k_err_evidence


def test_rejects_part_id_or_content_mismatch() -> None:
    plan_obj = _plan()
    result = _make_result(plan_obj)
    bad_part = prompts.EvidencePart(
        evidence_id=k_evidence_2, modality="frame",
        content=protocol.InputImage(k_jpeg))
    bad_parts = (bad_part, result.evidence_parts[1])
    with pytest.raises(task_window.AiTaskWindowError) as exc:
        task_window.build_task_window(
            plan_obj, dataclasses.replace(result, evidence_parts=bad_parts))
    assert exc.value.code == task_window.k_err_evidence

    text_part = prompts.EvidencePart(
        evidence_id=k_evidence_1, modality="frame",
        content=protocol.InputText("not an image"))
    text_parts = (text_part, result.evidence_parts[1])
    with pytest.raises(task_window.AiTaskWindowError) as exc:
        task_window.build_task_window(
            plan_obj, dataclasses.replace(result, evidence_parts=text_parts))
    assert exc.value.code == task_window.k_err_evidence


def test_rejects_identity_or_evidence_time_mismatch() -> None:
    plan_obj = _plan()
    for kwargs, code in (
        ({"episode_index": 8}, task_window.k_err_mismatch),
        ({"start_us": 210_000}, task_window.k_err_mismatch),
        ({"end_us": 590_000}, task_window.k_err_mismatch),
        ({"camera_key": "side"}, task_window.k_err_mismatch),
        ({"times": (100_000, 450_000)}, task_window.k_err_evidence),
    ):
        result = _make_result(plan_obj, **kwargs)
        with pytest.raises(task_window.AiTaskWindowError) as exc:
            task_window.build_task_window(plan_obj, result)
        assert exc.value.code == code


def test_rejects_branch_specific_arguments() -> None:
    plan_obj = _plan()
    result = _make_result(plan_obj)
    with pytest.raises(task_window.AiTaskWindowError) as exc:
        task_window.build_task_window(
            plan_obj, result, rule_findings=[{"rule_id": "r1"}])
    assert exc.value.code == task_window.k_err_invalid_input


def test_rejects_unknown_input_gap_via_prompt_dependency() -> None:
    plan_obj = _plan()
    result = _make_result(plan_obj)
    with pytest.raises(task_window.AiTaskWindowError) as exc:
        task_window.build_task_window(
            plan_obj, result, input_gaps=("made_up_gap",))
    assert exc.value.code == task_window.k_err_prompt


def test_rejects_invalid_types() -> None:
    plan_obj = _plan()
    result = _make_result(plan_obj)
    with pytest.raises(task_window.AiTaskWindowError) as exc:
        task_window.build_task_window(object(), result)
    assert exc.value.code == task_window.k_err_invalid_input
    with pytest.raises(task_window.AiTaskWindowError) as exc:
        task_window.build_task_window(plan_obj, object())
    assert exc.value.code == task_window.k_err_invalid_input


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


class _GrantBegin:
    def __call__(self, task_id: str, window_id: str,
                 request_digest: str, call_key: str) -> executor.GrantReceipt:
        return executor.GrantReceipt(
            granted=True, task_id=task_id, window_id=window_id,
            request_digest=request_digest, permit_id=call_key)


class _RecordSend:
    def __init__(self, response: bytes) -> None:
        self.response = response
        self.calls = 0

    def __call__(self, receipt: executor.GrantReceipt,
                 request_body: bytes) -> bytes:
        self.calls += 1
        return self.response


def _profile() -> executor.FrozenPromptProfile:
    return executor.FrozenPromptProfile(
        model=k_model, expected_response_model=k_model,
        max_output_tokens=1024)


def _assert_wire_images(built: task_window.BuiltTaskWindow) -> None:
    wire = prompts.build_structured_request_body(
        built.prepared.prompt,
        model=k_model,
        evidence_parts=built.prepared.evidence_parts,
        max_output_tokens=1024,
    )
    js_wire = json.loads(wire)
    content = js_wire["input"][0]["content"]
    assert content[0] == {
        "type": "input_text", "text": built.prepared.prompt.user_text}
    assert len(content) == 1 + len(built.prepared.evidence_parts)
    for js_part, part in zip(content[1:], built.prepared.evidence_parts):
        assert js_part["type"] == "input_image"
        data = base64.b64decode(
            js_part["image_url"].split(",", 1)[1])
        assert data == part.content.jpeg_bytes


def test_annotation_window_executes_with_fake_provider() -> None:
    plan_obj = _plan()
    result = _make_result(plan_obj)
    built = task_window.build_task_window(plan_obj, result)
    _assert_wire_images(built)

    js_model = {
        "schema_version": prompts.k_schema_version_annotation,
        "task_kind": validator.k_task_annotation,
        "episode_id": plan_obj.episode_id,
        "window_id": plan_obj.window_id,
        "items": [],
        "limitations": [],
    }
    send = _RecordSend(_wire_from_model(js_model))
    outcome = executor.execute_prepared_window(
        profile=_profile(), prepared=built.prepared,
        begin_call=_GrantBegin(), send=send, call_key=k_call_key)
    assert outcome.success is True
    assert outcome.result == js_model
    assert send.calls == 1


def test_qc_review_v2_window_executes_with_fake_provider() -> None:
    plan_obj = _plan(plan.k_task_qc)
    result = _make_result(plan_obj)
    built = task_window.build_task_window(plan_obj, result)
    _assert_wire_images(built)

    js_model = {
        "schema_version": prompts.k_schema_version_qc_review,
        "task_kind": prompts.k_task_qc_review,
        "episode_id": plan_obj.episode_id,
        "window_id": plan_obj.window_id,
        "items": [{
            "event_id": k_qc_event_1,
            "status": prompts.k_status_insufficient_evidence,
            "conclusion": "证据不足。",
            "evidence_ids": [],
            "recommendation": None,
            "confidence": 0.4,
        }, {
            "event_id": k_qc_event_2,
            "status": prompts.k_status_insufficient_evidence,
            "conclusion": "证据不足。",
            "evidence_ids": [],
            "recommendation": None,
            "confidence": 0.4,
        }],
        "limitations": [],
    }
    send = _RecordSend(_wire_from_model(js_model))
    outcome = executor.execute_prepared_window(
        profile=_profile(), prepared=built.prepared,
        begin_call=_GrantBegin(), send=send, call_key=k_call_key)
    assert outcome.success is True
    assert outcome.result == js_model
    assert send.calls == 1
