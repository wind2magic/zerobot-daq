"""AI Worker 平台端口测试：claim/begin-call 契约、executor 集成与安全失败。

全部使用注入的 fake API adapter、fake sender 和纯内存 Prompt；不联网、不读密钥、
不启动服务、不接触真实任务/项目。
"""

from __future__ import annotations

import dataclasses
import hashlib
import inspect
import json
import sys
from pathlib import Path
from typing import Any, Dict, List, Optional, Sequence, Union

import pytest

k_repo_root = Path(__file__).resolve().parents[2]
for str_path in (str(k_repo_root / "python"), str(k_repo_root / "worker")):
    if str_path not in sys.path:
        sys.path.insert(0, str_path)

from sp_worker import ai_chat_completions_protocol as chat_protocol
from sp_worker import ai_evidence_receipt as evidence_receipt
from sp_worker import ai_prompts as prompts
from sp_worker import ai_responses_protocol as protocol
from sp_worker import ai_responses_transport as transport
from sp_worker import ai_window_executor as executor
from sp_worker import ai_window_media as media
from sp_worker import ai_window_result as validator
from sp_worker import ai_worker_port as worker_port

k_project = "project-a"
k_user = "worker-user"
k_session = "e" * 64
k_task = "1" * 32
k_window = "2" * 32
k_lease = "a" * 64
k_lease_token = "f" * 64
k_call_key = "c" * 32
k_call_id = "b" * 32
k_evidence = "8" * 32
k_label = "9" * 32
k_model = "gpt-4o-mini"
k_server_now = 1_000_000
k_lease_expires = 1_300_000

_OMIT = object()


def _scope() -> worker_port.ProgramSessionScope:
    return worker_port.ProgramSessionScope(
        project_id=k_project,
        user_id=k_user,
        session_digest=k_session,
    )


def _claim_grant() -> worker_port.ClaimGrant:
    return worker_port.ClaimGrant(
        project_id=k_project,
        task_id=k_task,
        attempt=1,
        revision=2,
        lease_digest=k_lease,
        lease_expires_ms=k_lease_expires,
        server_now_ms=k_server_now,
        replayed=False,
    )


def _claim_body(*, task_id: str = k_task, attempt: int = 1,
                lease_expires_ms: int = k_lease_expires,
                replayed: bool = False) -> Dict[str, Any]:
    return {
        "task_id": task_id,
        "attempt": attempt,
        "revision": 2,
        "lease_expires_ms": lease_expires_ms,
        "state": "RUNNING",
        "replayed": replayed,
    }


def _begin_body(*, task_id: str = k_task, window_id: str = k_window,
                call_id: str = k_call_key, call_number: int = 1,
                authorized: bool = True, replayed: bool = False) -> Dict[str, Any]:
    return {
        "task_id": task_id,
        "window_id": window_id,
        "call_id": call_id,
        "call_number": call_number,
        "authorized": authorized,
        "revision": 3,
        "replayed": replayed,
    }


def _execution_snapshot(*, task_id: str = k_task) -> Dict[str, Any]:
    return {
        "task_id": task_id,
        "window_id": k_window,
        "task_kind": validator.k_task_annotation,
        "episode_id": "7",
        "start_us": 0,
        "end_us": 1_000_000,
        "source": {
            "package_id": "pkg-source", "version": 3,
            "manifest_digest": "a" * 64,
        },
        "preview": {
            "package_id": "pkg-preview", "version": 4,
            "manifest_digest": "b" * 64,
        },
        "preview_source_version": 1,
        "preview_index": {"blob_id": "e" * 32, "sha256": "c" * 64},
        "camera": {
            "camera_key": "front", "preview_blob_id": "f" * 32,
            "preview_sha256": "d" * 64,
        },
        "input_manifest_digest": "1" * 64,
        "workspace_raw_digest": "2" * 64,
        "model_profile": {
            "protocol": "responses", "output_mode": "prompt_json",
            "base_url": protocol.k_default_base_url, "model": k_model,
            "expected_response_model": k_model, "max_output_tokens": 1024,
            "temperature": None, "chat_token_field": "max_tokens",
        },
        "labels": {"interval": [k_label], "point": []},
        "label_names": {k_label: "pick"},
        "arms": ["left", "right", "both"],
        "qc_segments": [],
        "qc_annotation": None,
    }


def _claim_v2_body(**kwargs: Any) -> Dict[str, Any]:
    body = {
        "schema_version": 2,
        "task_id": k_task,
        "attempt": 1,
        "revision": 2,
        "lease_expires_ms": k_lease_expires,
        "server_now_ms": k_server_now,
        "state": "RUNNING",
        "replayed": False,
        "execution": _execution_snapshot(),
        "lease_token": k_lease_token,
    }
    body.update(kwargs)
    return body


class _FakeAdapter:
    """依次返回预置响应；异常用于模拟网络/适配器失败。"""

    def __init__(self, v_responses: Sequence[Union[worker_port.PlatformHttpResponse,
                                                   Exception]]) -> None:
        self.calls: List[tuple[worker_port.ProgramSessionScope, str, Dict[str, Any]]] = []
        self.responses = list(v_responses)

    def __call__(self, scope: worker_port.ProgramSessionScope, path: str,
                 body: Dict[str, Any]) -> worker_port.PlatformHttpResponse:
        self.calls.append((scope, path, dict(body)))
        if not self.responses:
            raise AssertionError("unexpected platform call")
        item = self.responses.pop(0)
        if isinstance(item, Exception):
            raise item
        return item


def _fresh_claim_adapter(**kwargs: Any) -> _FakeAdapter:
    return _FakeAdapter([
        worker_port.PlatformHttpResponse(200, _claim_body(**kwargs)),
    ])


@dataclasses.dataclass
class _ProofFixture:
    prepared: executor.PreparedPromptWindow
    result: media.MaterializeResult
    pinned: evidence_receipt.PinnedEvidenceRefs
    proof: evidence_receipt.EvidenceReceipt
    wire: bytes


def _proof_fixture() -> _ProofFixture:
    jpeg = b"\xff\xd8\xff\xd9"
    str_sha = hashlib.sha256(jpeg).hexdigest()
    evidence = [{
        "evidence_id": k_evidence,
        "modality": "frame",
        "time_us": 500_000,
        "locator": "camera:front/frame:1",
    }]
    bundle = prompts.build_annotation_prompt(
        episode_id="7", window_id=k_window, window_start_us=0,
        window_end_us=1_000_000,
        allowed_labels={"interval": {k_label}, "point": ()},
        evidence=evidence, allowed_arms=("left", "right", "both"),
        label_names={k_label: "pick"})
    part = prompts.EvidencePart(
        k_evidence, "frame", protocol.InputImage(jpeg))
    prepared = executor.PreparedPromptWindow(
        task_id=k_task, task_kind=validator.k_task_annotation, episode_id="7",
        window_id=k_window, window_start_us=0, window_end_us=1_000_000,
        prompt=bundle, evidence_parts=[part],
        allowed_labels={"interval": {k_label}, "point": ()})
    frame = media.MediaFrame(
        evidence_id=k_evidence, camera_key="front", source_frame_index=1,
        source_time_us=500_000, media_pts_us=500_000, jpeg_bytes=jpeg,
        jpeg_sha256=str_sha, width=16, height=12)
    result = media.MaterializeResult(
        episode_index=7, camera_key="front", window_start_us=0,
        window_end_us=1_000_000, episode_duration_us=1_000_000,
        frames=(frame,), evidence=(evidence[0],), evidence_parts=(part,),
        gaps=(), extractor_version="ai-materializer@1.0.0",
        codec_versions={}, total_jpeg_bytes=len(jpeg))
    pinned = evidence_receipt.PinnedEvidenceRefs(
        source=evidence_receipt.PinnedSourceRef("pkg-source", 3, "a" * 64),
        preview=evidence_receipt.PinnedPreviewRef("pkg-preview", 4, "b" * 64),
        index=evidence_receipt.PinnedIndexRef("e" * 32, "c" * 64),
        camera=evidence_receipt.PinnedCameraRef("front", "f" * 32, "d" * 64))
    wire = prompts.build_structured_request_body(
        bundle, model=k_model, evidence_parts=[part],
        max_output_tokens=1024)
    proof = evidence_receipt.build_evidence_receipt(
        result, prepared, pinned, wire)
    return _ProofFixture(prepared, result, pinned, proof, wire)


def _result_success_body() -> Dict[str, Any]:
    return {
        "task_id": k_task,
        "window_id": k_window,
        "outcome": "SUCCEEDED",
        "window_state": "SUCCEEDED",
        "task_state": "SUCCEEDED",
        "revision": 4,
        "replayed": False,
        "result_digest": "1" * 64,
        "result_ref": {
            "task_id": k_task, "window_id": k_window,
            "result_digest": "1" * 64, "result_key": "result/key",
        },
        "limitations": [],
    }


def _result_failure_body(str_code: str = "ai_transport_error") -> Dict[str, Any]:
    return {
        "task_id": k_task,
        "window_id": k_window,
        "window_state": "RETRYABLE",
        "task_state": "FAILED",
        "revision": 5,
        "replayed": False,
        "error_code": str_code,
    }


def _annotation_model() -> Dict[str, Any]:
    return {
        "schema_version": 1,
        "task_kind": validator.k_task_annotation,
        "episode_id": "7",
        "window_id": k_window,
        "items": [{
            "kind": "interval",
            "label_id": k_label,
            "start_us": 100_000,
            "end_us": 900_000,
            "attrs": {"arm": "left", "object_id": None},
            "evidence_ids": [k_evidence],
            "rationale": "合成候选。",
            "confidence": 0.8,
            "note": "机械臂接近并抓取目标物体。",
        }],
        "limitations": [],
    }


def _qc_prepared() -> tuple[_ProofFixture, executor.PreparedPromptWindow]:
    fixture = _proof_fixture()
    bundle = prompts.build_qc_review_prompt(
        episode_id="7", window_id=k_window, window_start_us=0,
        window_end_us=1_000_000,
        segments=[{
            "event_id": "a" * 32, "kind": "interval", "label_id": k_label,
            "label_name": "pick", "start_us": 100_000, "end_us": 900_000,
        }],
        evidence=[{
            "evidence_id": k_evidence, "modality": "frame",
            "time_us": 500_000, "locator": "camera:front/frame:1",
        }],
        rule_findings=(), input_gaps=())
    prepared = executor.PreparedPromptWindow(
        task_id=k_task, task_kind=validator.k_task_qc, episode_id="7",
        window_id=k_window, window_start_us=0, window_end_us=1_000_000,
        prompt=bundle, evidence_parts=fixture.prepared.evidence_parts,
        expected_event_ids={"a" * 32})
    return fixture, prepared


def _qc_model(*, items=None) -> Dict[str, Any]:
    if items is None:
        items = [{
            "event_id": "a" * 32,
            "status": prompts.k_status_supported,
            "conclusion": "现有片段与证据一致。",
            "evidence_ids": [k_evidence],
            "recommendation": None,
            "confidence": 0.8,
        }]
    return {
        "schema_version": prompts.k_schema_version_qc_review,
        "task_kind": prompts.k_task_qc_review,
        "episode_id": "7", "window_id": k_window,
        "items": items,
        "limitations": [],
    }


def _wire_from_model(js_model: Dict[str, Any], *,
                     top_status: str = "completed",
                     message_status="completed") -> bytes:
    js_message: Dict[str, Any] = {
        "id": "msg-fake",
        "type": "message",
        "role": "assistant",
        "content": [{
            "type": "output_text",
            "text": json.dumps(js_model, ensure_ascii=False),
            "annotations": [],
        }],
    }
    if message_status is not _OMIT:
        js_message["status"] = message_status
    return json.dumps({
        "id": "resp-fake",
        "object": "response",
        "status": top_status,
        "model": k_model,
        "incomplete_details": None,
        "output": [js_message],
        "usage": None,
    }).encode("utf-8")


class _RecordSend:
    def __init__(self, response: bytes) -> None:
        self.calls: List[tuple[executor.GrantReceipt, bytes]] = []
        self.response = response

    def __call__(self, receipt: executor.GrantReceipt,
                 request_body: bytes) -> bytes:
        self.calls.append((receipt, request_body))
        return self.response


class _FakeResponsesTransport:
    """记录实际 transport 调用；返回固定 wire。"""

    def __init__(self, body: bytes = b"") -> None:
        self.calls: List[Dict[str, Any]] = []
        self.body = body

    def send(self, **kwargs):
        self.calls.append(dict(kwargs))
        return transport.ResponsesHttpResult(
            http_status=200, body=self.body,
            content_type="application/json", elapsed_s=0.0)


def _install_pinned_transport(monkeypatch, wire: bytes):
    fake = _FakeResponsesTransport(wire)
    key_calls = []

    def _load(str_path):
        key_calls.append(str_path)
        return "sk-test-fake"

    monkeypatch.setattr(transport, "load_api_key_from_file", _load)
    monkeypatch.setattr(transport, "send_responses_request", fake.send)
    return fake, key_calls


def _profile(*, base_url: str = protocol.k_default_base_url
             ) -> executor.FrozenPromptProfile:
    return executor.FrozenPromptProfile(
        model=k_model, expected_response_model=k_model,
        max_output_tokens=1024, base_url=base_url)


def test_claim_sends_exact_body_and_validates_fresh_response() -> None:
    adapter = _fresh_claim_adapter()
    port = worker_port.AiWorkerPort(_scope(), adapter)
    grant = port.claim(
        k_task, expected_attempt=0, lease_digest=k_lease,
        lease_expires_ms=k_lease_expires, server_now_ms=k_server_now)

    assert len(adapter.calls) == 1
    scope, path, body = adapter.calls[0]
    assert scope is port.m_scope
    assert path == f"/v1/ai-tasks/{k_task}/claim"
    assert body == {
        "expected_attempt": 0,
        "lease_digest": k_lease,
        "lease_expires_ms": k_lease_expires,
    }
    assert grant == worker_port.ClaimGrant(
        project_id=k_project, task_id=k_task, attempt=1, revision=2,
        lease_digest=k_lease, lease_expires_ms=k_lease_expires,
        server_now_ms=k_server_now, replayed=False)
    assert k_lease not in repr(grant)
    assert k_session not in repr(_scope())

    replay_adapter = _fresh_claim_adapter(replayed=True)
    replay_port = worker_port.AiWorkerPort(_scope(), replay_adapter)
    replay_grant = replay_port.claim(
        k_task, expected_attempt=0, lease_digest=k_lease,
        lease_expires_ms=k_lease_expires, server_now_ms=k_server_now)
    assert replay_grant.replayed is True


def test_claim_v2_exact_request_and_fresh_grant() -> None:
    adapter = _FakeAdapter([
        worker_port.PlatformHttpResponse(200, _claim_v2_body()),
    ])
    port = worker_port.AiWorkerPort(_scope(), adapter)
    grant = port.claim_v2(k_task)

    assert len(adapter.calls) == 1
    _scope_seen, path, body = adapter.calls[0]
    assert path == f"/v1/ai-tasks/{k_task}/claim"
    assert body == {"schema_version": 2}
    assert grant.claim == worker_port.ClaimGrant(
        project_id=k_project, task_id=k_task, attempt=1, revision=2,
        lease_digest=hashlib.sha256(
            k_lease_token.encode("ascii")).hexdigest(),
        lease_expires_ms=k_lease_expires, server_now_ms=k_server_now,
        replayed=False)
    assert grant.plan.task_id == k_task
    assert grant.plan.window_id == k_window
    assert k_lease_token not in repr(grant)
    assert grant.claim.lease_digest not in repr(grant.claim)
    assert k_lease_token not in repr(grant.claim)


def test_claim_v2_second_claim_is_local_replay_without_traffic() -> None:
    adapter = _FakeAdapter([
        worker_port.PlatformHttpResponse(200, _claim_v2_body()),
        worker_port.PlatformHttpResponse(200, _claim_v2_body()),
    ])
    port = worker_port.AiWorkerPort(_scope(), adapter)
    port.claim_v2(k_task)
    with pytest.raises(worker_port.AiWorkerPortError) as exc:
        port.claim_v2(k_task)
    assert exc.value.code == worker_port.k_err_claim_replayed
    assert len(adapter.calls) == 1


def test_claim_v2_rejects_malformed_replay_cross_and_stale() -> None:
    cases = [
        ({**_claim_v2_body(), "schema_version": 1},
         worker_port.k_err_claim_response),
        ({**_claim_v2_body(), "schema_version": True},
         worker_port.k_err_claim_response),
        ({**_claim_v2_body(), "extra": True},
         worker_port.k_err_claim_response),
        ({key: value for key, value in _claim_v2_body().items()
          if key != "execution"}, worker_port.k_err_claim_response),
        (_claim_v2_body(task_id="9" * 32), worker_port.k_err_claim_response),
        (_claim_v2_body(attempt=2), worker_port.k_err_claim_response),
        (_claim_v2_body(attempt=True), worker_port.k_err_claim_response),
        (_claim_v2_body(replayed=True), worker_port.k_err_claim_replayed),
        (_claim_v2_body(replayed="false"), worker_port.k_err_claim_response),
        (_claim_v2_body(state="QUEUED"), worker_port.k_err_claim_response),
        (_claim_v2_body(lease_token="a" * 63),
         worker_port.k_err_claim_response),
        (_claim_v2_body(lease_token="A" * 64),
         worker_port.k_err_claim_response),
        (_claim_v2_body(server_now_ms=0),
         worker_port.k_err_claim_response),
        (_claim_v2_body(lease_expires_ms=k_server_now),
         worker_port.k_err_claim_response),
        (_claim_v2_body(
            lease_expires_ms=k_server_now + worker_port.k_max_lease_ms + 1),
         worker_port.k_err_claim_response),
        ({**_claim_v2_body(), "execution": {}},
         worker_port.k_err_claim_response),
        ({**_claim_v2_body(),
          "execution": _execution_snapshot(task_id="9" * 32)},
         worker_port.k_err_claim_response),
    ]
    for js_body, expected in cases:
        adapter = _FakeAdapter([
            worker_port.PlatformHttpResponse(200, js_body),
        ])
        port = worker_port.AiWorkerPort(_scope(), adapter)
        with pytest.raises(worker_port.AiWorkerPortError) as exc:
            port.claim_v2(k_task)
        assert exc.value.code == expected
        assert len(adapter.calls) == 1


def test_claim_v2_rejected_and_ambiguous_never_retry() -> None:
    adapter = _FakeAdapter([
        worker_port.PlatformHttpResponse(409, None),
    ])
    port = worker_port.AiWorkerPort(_scope(), adapter)
    with pytest.raises(worker_port.AiWorkerPortError) as exc_rejected:
        port.claim_v2(k_task)
    assert exc_rejected.value.code == worker_port.k_err_claim_rejected
    assert exc_rejected.value.status == 409
    assert len(adapter.calls) == 1

    adapter = _FakeAdapter([RuntimeError("uncertain " + k_lease_token)])
    port = worker_port.AiWorkerPort(_scope(), adapter)
    with pytest.raises(worker_port.AiWorkerPortError) as exc_ambiguous:
        port.claim_v2(k_task)
    assert exc_ambiguous.value.code == worker_port.k_err_claim_ambiguous
    assert exc_ambiguous.value.possibly_applied is True
    assert k_lease_token not in repr(exc_ambiguous.value)
    assert len(adapter.calls) == 1


def test_claim_rejects_invalid_lease_without_adapter_call() -> None:
    adapter = _fresh_claim_adapter()
    port = worker_port.AiWorkerPort(_scope(), adapter)
    for n_expires, n_now in (
        (k_server_now - 1, k_server_now),
        (k_server_now + worker_port.k_max_lease_ms + 1, k_server_now),
        (k_lease_expires, 0),
    ):
        with pytest.raises(worker_port.AiWorkerPortError) as exc:
            port.claim(k_task, expected_attempt=0, lease_digest=k_lease,
                       lease_expires_ms=n_expires, server_now_ms=n_now)
        assert exc.value.code == worker_port.k_err_claim_request
    assert adapter.calls == []


def test_claim_response_mismatch_and_ambiguous_fail_closed() -> None:
    for js_body in (
        _claim_body(task_id="f" * 32),
        _claim_body(attempt=2),
        _claim_body(lease_expires_ms=k_lease_expires + 1),
        {**_claim_body(), "replayed": "false"},
        {**_claim_body(), "extra": True},
    ):
        adapter = _FakeAdapter([worker_port.PlatformHttpResponse(200, js_body)])
        port = worker_port.AiWorkerPort(_scope(), adapter)
        with pytest.raises(worker_port.AiWorkerPortError) as exc:
            port.claim(k_task, expected_attempt=0, lease_digest=k_lease,
                       lease_expires_ms=k_lease_expires,
                       server_now_ms=k_server_now)
        assert exc.value.code == worker_port.k_err_claim_response
        assert len(adapter.calls) == 1

    adapter = _FakeAdapter([RuntimeError("secret " + k_session + k_lease)])
    port = worker_port.AiWorkerPort(_scope(), adapter)
    with pytest.raises(worker_port.AiWorkerPortError) as exc:
        port.claim(k_task, expected_attempt=0, lease_digest=k_lease,
                   lease_expires_ms=k_lease_expires,
                   server_now_ms=k_server_now)
    assert exc.value.code == worker_port.k_err_claim_ambiguous
    assert exc.value.possibly_applied is True
    assert k_session not in repr(exc.value)
    assert k_lease not in repr(exc.value)
    assert len(adapter.calls) == 1

    adapter = _FakeAdapter([worker_port.PlatformHttpResponse(409, None)])
    port = worker_port.AiWorkerPort(_scope(), adapter)
    with pytest.raises(worker_port.AiWorkerPortError) as exc:
        port.claim(k_task, expected_attempt=0, lease_digest=k_lease,
                   lease_expires_ms=k_lease_expires,
                   server_now_ms=k_server_now)
    assert exc.value.code == worker_port.k_err_claim_rejected
    assert exc.value.status == 409
    assert len(adapter.calls) == 1


def test_begin_call_binds_receipt_to_submitted_digest_and_proof() -> None:
    fixture = _proof_fixture()
    adapter = _FakeAdapter([
        worker_port.PlatformHttpResponse(200, _claim_body()),
        worker_port.PlatformHttpResponse(200, _begin_body()),
    ])
    port = worker_port.AiWorkerPort(_scope(), adapter)
    grant = port.claim(k_task, expected_attempt=0, lease_digest=k_lease,
                       lease_expires_ms=k_lease_expires,
                       server_now_ms=k_server_now)
    receipt = port.begin_call(
        grant, k_window, call_key=k_call_key,
        request_digest=fixture.proof.request_digest,
        evidence_receipt=fixture.proof)

    assert receipt == executor.GrantReceipt(
        granted=True, task_id=k_task, window_id=k_window,
        request_digest=fixture.proof.request_digest, permit_id=k_call_key)
    _scope_seen, path, body = adapter.calls[1]
    assert path == f"/v1/ai-tasks/{k_task}/windows/{k_window}/begin-call"
    assert body == {
        "attempt": 1,
        "lease_digest": k_lease,
        "call_key": k_call_key,
        "request_digest": fixture.proof.request_digest,
        "evidence_digest": fixture.proof.evidence_digest,
        "evidence_manifest": fixture.proof.manifest,
    }
    assert k_lease not in repr(receipt)


def test_begin_call_replay_foreign_malformed_and_new_key_denied() -> None:
    fixture = _proof_fixture()
    adapter = _FakeAdapter([
        worker_port.PlatformHttpResponse(200, _claim_body()),
        worker_port.PlatformHttpResponse(200, _begin_body()),
    ])
    port = worker_port.AiWorkerPort(_scope(), adapter)
    grant = port.claim(k_task, expected_attempt=0, lease_digest=k_lease,
                       lease_expires_ms=k_lease_expires,
                       server_now_ms=k_server_now)
    port.begin_call(grant, k_window, call_key=k_call_key,
                    request_digest=fixture.proof.request_digest,
                    evidence_receipt=fixture.proof)
    with pytest.raises(worker_port.AiWorkerPortError) as exc_replay:
        port.begin_call(grant, k_window, call_key=k_call_key,
                        request_digest=fixture.proof.request_digest,
                        evidence_receipt=fixture.proof)
    assert exc_replay.value.code == worker_port.k_err_begin_replayed
    assert len(adapter.calls) == 2

    for js_bad in (
        _begin_body(authorized=False),
        _begin_body(replayed=True),
        _begin_body(call_number=2),
        _begin_body(task_id="f" * 32),
        _begin_body(window_id="f" * 32),
        _begin_body(call_id="b" * 32),
        {**_begin_body(), "extra": True},
    ):
        adapter = _FakeAdapter([
            worker_port.PlatformHttpResponse(200, _claim_body()),
            worker_port.PlatformHttpResponse(200, js_bad),
        ])
        port = worker_port.AiWorkerPort(_scope(), adapter)
        grant = port.claim(k_task, expected_attempt=0, lease_digest=k_lease,
                           lease_expires_ms=k_lease_expires,
                           server_now_ms=k_server_now)
        with pytest.raises(worker_port.AiWorkerPortError) as exc:
            port.begin_call(grant, k_window, call_key=k_call_key,
                            request_digest=fixture.proof.request_digest,
                            evidence_receipt=fixture.proof)
        assert exc.value.code in {
            worker_port.k_err_begin_replayed,
            worker_port.k_err_begin_response,
        }
        assert len(adapter.calls) == 2


def test_begin_call_ambiguous_never_retries_and_redacts() -> None:
    fixture = _proof_fixture()
    adapter = _FakeAdapter([
        worker_port.PlatformHttpResponse(200, _claim_body()),
        RuntimeError(f"secret {k_lease} {k_call_key} "
                     f"{fixture.proof.request_digest}"),
    ])
    port = worker_port.AiWorkerPort(_scope(), adapter)
    grant = port.claim(k_task, expected_attempt=0, lease_digest=k_lease,
                       lease_expires_ms=k_lease_expires,
                       server_now_ms=k_server_now)
    with pytest.raises(worker_port.AiWorkerPortError) as exc:
        port.begin_call(grant, k_window, call_key=k_call_key,
                        request_digest=fixture.proof.request_digest,
                        evidence_receipt=fixture.proof)
    assert exc.value.code == worker_port.k_err_begin_ambiguous
    assert exc.value.possibly_applied is True
    assert k_lease not in repr(exc.value)
    assert k_call_key not in repr(exc.value)
    assert fixture.proof.request_digest not in repr(exc.value)
    with pytest.raises(worker_port.AiWorkerPortError) as exc_repeat:
        port.begin_call(grant, k_window, call_key=k_call_key,
                        request_digest=fixture.proof.request_digest,
                        evidence_receipt=fixture.proof)
    assert exc_repeat.value.code == worker_port.k_err_begin_replayed
    assert len(adapter.calls) == 2


def test_port_has_no_http_proxy_or_auth_surface() -> None:
    assert not hasattr(worker_port, "requests")
    sig = inspect.signature(worker_port.AiWorkerPort.__init__)
    assert list(sig.parameters) == ["self", "scope", "api_adapter"]


def test_claim_to_fresh_grant_then_real_executor_and_result_once() -> None:
    fixture = _proof_fixture()
    adapter = _FakeAdapter([
        worker_port.PlatformHttpResponse(200, _claim_body()),
        worker_port.PlatformHttpResponse(200, _begin_body()),
        worker_port.PlatformHttpResponse(200, _result_success_body()),
    ])
    port = worker_port.AiWorkerPort(_scope(), adapter)
    grant = port.claim(k_task, expected_attempt=0, lease_digest=k_lease,
                       lease_expires_ms=k_lease_expires,
                       server_now_ms=k_server_now)
    sender = _RecordSend(_wire_from_model(_annotation_model()))

    outcome, result_receipt = worker_port.execute_prepared_window_with_receipt(
        port=port, profile=_profile(), prepared=fixture.prepared,
        result=fixture.result, pinned=fixture.pinned, claim=grant,
        send=sender, call_key=k_call_key)

    assert outcome.success is True
    assert result_receipt is not None
    assert result_receipt.outcome == "SUCCEEDED"
    assert result_receipt.replayed is False
    assert len(adapter.calls) == 3
    assert len(sender.calls) == 1
    receipt, request_body = sender.calls[0]
    assert receipt.request_digest == hashlib.sha256(request_body).hexdigest()
    assert receipt.request_digest == fixture.proof.request_digest
    assert receipt.permit_id == k_call_key
    _scope_seen, path, body = adapter.calls[1]
    assert path == f"/v1/ai-tasks/{k_task}/windows/{k_window}/begin-call"
    assert body == {
        "attempt": 1,
        "lease_digest": k_lease,
        "call_key": k_call_key,
        "request_digest": fixture.proof.request_digest,
        "evidence_digest": fixture.proof.evidence_digest,
        "evidence_manifest": fixture.proof.manifest,
    }
    _scope_seen, path, body = adapter.calls[2]
    assert path == f"/v1/ai-tasks/{k_task}/windows/{k_window}/result"
    assert set(body) == {
        "attempt", "lease_digest", "call_key", "outcome",
        "request_digest", "evidence_digest", "result",
    }
    assert body["outcome"] == "SUCCEEDED"
    assert body["request_digest"] == fixture.proof.request_digest
    assert body["evidence_digest"] == fixture.proof.evidence_digest
    assert body["result"] == outcome.result

    # 同一 key 再执行：本地 begin guard 拒绝，不产生第二次 provider/结果调用。
    repeated, repeated_result = worker_port.execute_prepared_window_with_receipt(
        port=port, profile=_profile(), prepared=fixture.prepared,
        result=fixture.result, pinned=fixture.pinned, claim=grant,
        send=sender, call_key=k_call_key)
    assert repeated.success is False
    assert repeated.code == executor.k_code_begin_call_failed
    assert repeated_result is None
    assert len(adapter.calls) == 3
    assert len(sender.calls) == 1


def test_qc_success_uses_qc_result_schema_and_inline_result_post() -> None:
    fixture = _proof_fixture()
    bundle = prompts.build_qc_review_prompt(
        episode_id="7", window_id=k_window, window_start_us=0,
        window_end_us=1_000_000,
        segments=[{
            "event_id": "a" * 32, "kind": "interval", "label_id": k_label,
            "label_name": "pick", "start_us": 100_000, "end_us": 900_000,
        }],
        evidence=[{
            "evidence_id": k_evidence, "modality": "frame",
            "time_us": 500_000, "locator": "camera:front/frame:1",
        }],
        rule_findings=(), input_gaps=())
    prepared = executor.PreparedPromptWindow(
        task_id=k_task, task_kind=validator.k_task_qc, episode_id="7",
        window_id=k_window, window_start_us=0, window_end_us=1_000_000,
        prompt=bundle, evidence_parts=fixture.prepared.evidence_parts,
        expected_event_ids={"a" * 32})
    js_model = {
        "schema_version": prompts.k_schema_version_qc_review,
        "task_kind": prompts.k_task_qc_review,
        "episode_id": "7", "window_id": k_window,
        "items": [{
            "event_id": "a" * 32,
            "status": prompts.k_status_supported,
            "conclusion": "现有片段与证据一致。",
            "evidence_ids": [k_evidence],
            "recommendation": None,
            "confidence": 0.8,
        }],
        "limitations": [],
    }
    adapter = _FakeAdapter([
        worker_port.PlatformHttpResponse(200, _claim_body()),
        worker_port.PlatformHttpResponse(200, _begin_body()),
        worker_port.PlatformHttpResponse(200, _result_success_body()),
    ])
    port = worker_port.AiWorkerPort(_scope(), adapter)
    grant = port.claim(k_task, expected_attempt=0, lease_digest=k_lease,
                       lease_expires_ms=k_lease_expires,
                       server_now_ms=k_server_now)
    sender = _RecordSend(_wire_from_model(js_model))
    outcome, result_receipt = worker_port.execute_prepared_window_with_receipt(
        port=port, profile=_profile(), prepared=prepared,
        result=fixture.result, pinned=fixture.pinned, claim=grant,
        send=sender, call_key=k_call_key)
    assert outcome.success is True
    assert result_receipt is not None and result_receipt.outcome == "SUCCEEDED"
    assert len(adapter.calls) == 3 and len(sender.calls) == 1
    assert adapter.calls[2][2]["result"] == js_model
    assert adapter.calls[2][2]["result"]["schema_version"] == 2
    begin_manifest = adapter.calls[1][2]["evidence_manifest"]
    assert begin_manifest["task_kind"] == "QC_ADVISORY"
    assert begin_manifest["prompt_task_kind"] == "QC_SEGMENT_REVIEW"


# ---------------------------------------------------------------------------
# 端点同源：官方默认严格、r4 显式固定 sender、无重试/无结果外泄
# ---------------------------------------------------------------------------

def _run_port(*, profile, prepared, fixture, wire, adapter):
    port = worker_port.AiWorkerPort(_scope(), adapter)
    grant = port.claim(k_task, expected_attempt=0, lease_digest=k_lease,
                       lease_expires_ms=k_lease_expires,
                       server_now_ms=k_server_now)
    sender = _RecordSend(wire)
    outcome, result_receipt = worker_port.execute_prepared_window_with_receipt(
        port=port, profile=profile, prepared=prepared,
        result=fixture.result, pinned=fixture.pinned, claim=grant,
        send=sender, call_key=k_call_key)
    return outcome, result_receipt, sender


def test_port_default_official_rejects_missing_message_status_no_result() -> None:
    """默认官方 port 路径拒绝缺失 message.status，且不提交结果。"""
    fixture = _proof_fixture()
    adapter = _FakeAdapter([
        worker_port.PlatformHttpResponse(200, _claim_body()),
        worker_port.PlatformHttpResponse(200, _begin_body()),
    ])
    outcome, receipt, sender = _run_port(
        profile=_profile(), prepared=fixture.prepared, fixture=fixture,
        wire=_wire_from_model(_annotation_model(), message_status=_OMIT),
        adapter=adapter)

    assert outcome.success is False
    assert outcome.code == protocol.k_err_invalid_envelope
    assert receipt is None
    assert len(sender.calls) == 1
    assert len(adapter.calls) == 2
    assert all("/result" not in path for _scope_seen, path, _body in adapter.calls)


def test_port_r4_pinned_sender_accepts_missing_status_and_records_once(
        monkeypatch, tmp_path) -> None:
    """冻结 r4 根 + 具体 pinned sender：走实际 transport 且只提交一次结果。"""
    fixture = _proof_fixture()
    adapter = _FakeAdapter([
        worker_port.PlatformHttpResponse(200, _claim_body()),
        worker_port.PlatformHttpResponse(200, _begin_body()),
        worker_port.PlatformHttpResponse(200, _result_success_body()),
    ])
    wire = _wire_from_model(_annotation_model(), message_status=_OMIT)
    fake, key_calls = _install_pinned_transport(monkeypatch, wire)
    pinned = executor.PinnedResponsesSend(
        base_url=protocol.k_approved_r4codes_base_url,
        key_file=tmp_path / "response-key")
    port = worker_port.AiWorkerPort(_scope(), adapter)
    grant = port.claim(k_task, expected_attempt=0, lease_digest=k_lease,
                       lease_expires_ms=k_lease_expires,
                       server_now_ms=k_server_now)
    outcome, result_receipt = worker_port.execute_prepared_window_with_receipt(
        port=port, profile=_profile(
            base_url=protocol.k_approved_r4codes_base_url),
        prepared=fixture.prepared, result=fixture.result,
        pinned=fixture.pinned, claim=grant, send=pinned, call_key=k_call_key)

    assert outcome.success is True
    assert outcome.result == _annotation_model()
    assert result_receipt is not None
    assert result_receipt.outcome == "SUCCEEDED"
    assert len(fake.calls) == 1
    assert fake.calls[0]["approved_base_url"] == \
        protocol.k_approved_r4codes_base_url
    assert hashlib.sha256(
        fake.calls[0]["request_body"]).hexdigest() == \
        fixture.proof.request_digest
    assert fake.calls[0]["api_key"] == "sk-test-fake"
    assert key_calls == [tmp_path / "response-key"]
    assert len(adapter.calls) == 3
    assert adapter.calls[2][2]["result"] == _annotation_model()


def test_port_r4_explicit_noncompleted_rejected_without_result(
        monkeypatch, tmp_path) -> None:
    """r4 缺失批准不覆盖显式 incomplete 的 message/envelope。"""
    fixture = _proof_fixture()
    pinned = executor.PinnedResponsesSend(
        base_url=protocol.k_approved_r4codes_base_url,
        key_file=tmp_path / "response-key")
    for wire in (
        _wire_from_model(_annotation_model(), message_status="incomplete"),
        _wire_from_model(_annotation_model(), top_status="incomplete",
                         message_status=_OMIT),
    ):
        adapter = _FakeAdapter([
            worker_port.PlatformHttpResponse(200, _claim_body()),
            worker_port.PlatformHttpResponse(200, _begin_body()),
        ])
        fake, _key_calls = _install_pinned_transport(monkeypatch, wire)
        port = worker_port.AiWorkerPort(_scope(), adapter)
        grant = port.claim(k_task, expected_attempt=0, lease_digest=k_lease,
                           lease_expires_ms=k_lease_expires,
                           server_now_ms=k_server_now)
        outcome, result_receipt = \
            worker_port.execute_prepared_window_with_receipt(
                port=port, profile=_profile(
                    base_url=protocol.k_approved_r4codes_base_url),
                prepared=fixture.prepared, result=fixture.result,
                pinned=fixture.pinned, claim=grant, send=pinned,
                call_key=k_call_key)
        assert outcome.success is False
        assert outcome.code == protocol.k_err_incomplete
        assert result_receipt is None
        assert len(fake.calls) == 1
        assert fake.calls[0]["approved_base_url"] == \
            protocol.k_approved_r4codes_base_url
        assert len(adapter.calls) == 2
        assert all("/result" not in path
                   for _scope_seen, path, _body in adapter.calls)


def test_port_r4_invalid_segmentation_rejected_without_result(
        monkeypatch, tmp_path) -> None:
    """r4 只放宽 status；QC 逐段覆盖失败仍不提交结果。"""
    fixture, prepared = _qc_prepared()
    adapter = _FakeAdapter([
        worker_port.PlatformHttpResponse(200, _claim_body()),
        worker_port.PlatformHttpResponse(200, _begin_body()),
    ])
    wire = _wire_from_model(_qc_model(items=[]), message_status=_OMIT)
    fake, key_calls = _install_pinned_transport(monkeypatch, wire)
    pinned = executor.PinnedResponsesSend(
        base_url=protocol.k_approved_r4codes_base_url,
        key_file=tmp_path / "response-key")
    port = worker_port.AiWorkerPort(_scope(), adapter)
    grant = port.claim(k_task, expected_attempt=0, lease_digest=k_lease,
                       lease_expires_ms=k_lease_expires,
                       server_now_ms=k_server_now)
    outcome, result_receipt = worker_port.execute_prepared_window_with_receipt(
        port=port, profile=_profile(
            base_url=protocol.k_approved_r4codes_base_url),
        prepared=prepared, result=fixture.result, pinned=fixture.pinned,
        claim=grant, send=pinned, call_key=k_call_key)

    assert outcome.success is False
    assert outcome.code == prompts.k_err_review_coverage
    assert result_receipt is None
    assert len(fake.calls) == 1
    assert fake.calls[0]["approved_base_url"] == \
        protocol.k_approved_r4codes_base_url
    assert key_calls == [tmp_path / "response-key"]
    assert len(adapter.calls) == 2
    assert all("/result" not in path for _scope_seen, path, _body in adapter.calls)


def test_port_binding_mismatch_never_begins_sends_or_records(
        monkeypatch, tmp_path) -> None:
    """decoder 与具体 pinned sender 端点不一致：只有 claim，无 begin/send/result。"""
    fixture = _proof_fixture()
    for profile_url, send_url in (
        (protocol.k_approved_r4codes_base_url, protocol.k_default_base_url),
        (protocol.k_default_base_url, protocol.k_approved_r4codes_base_url),
    ):
        adapter = _FakeAdapter([
            worker_port.PlatformHttpResponse(200, _claim_body()),
        ])
        fake, _key_calls = _install_pinned_transport(
            monkeypatch, _wire_from_model(_annotation_model()))
        pinned = executor.PinnedResponsesSend(
            base_url=send_url, key_file=tmp_path / "response-key")
        port = worker_port.AiWorkerPort(_scope(), adapter)
        grant = port.claim(k_task, expected_attempt=0, lease_digest=k_lease,
                           lease_expires_ms=k_lease_expires,
                           server_now_ms=k_server_now)
        outcome, result_receipt = \
            worker_port.execute_prepared_window_with_receipt(
                port=port, profile=_profile(base_url=profile_url),
                prepared=fixture.prepared, result=fixture.result,
                pinned=fixture.pinned, claim=grant, send=pinned,
                call_key=k_call_key)
        assert outcome.success is False
        assert outcome.code == executor.k_code_invalid_input
        assert result_receipt is None
        assert fake.calls == []
        assert len(adapter.calls) == 1


def test_ambiguous_or_malformed_begin_call_produces_zero_model_sends() -> None:
    fixture = _proof_fixture()
    for item in (
        RuntimeError("uncertain network " + k_lease),
        worker_port.PlatformHttpResponse(200, {**_begin_body(), "revision": "3"}),
        worker_port.PlatformHttpResponse(200, {**_begin_body(), "extra": True}),
    ):
        adapter = _FakeAdapter([
            worker_port.PlatformHttpResponse(200, _claim_body()),
            item,
        ])
        port = worker_port.AiWorkerPort(_scope(), adapter)
        grant = port.claim(k_task, expected_attempt=0, lease_digest=k_lease,
                           lease_expires_ms=k_lease_expires,
                           server_now_ms=k_server_now)
        sender = _RecordSend(_wire_from_model(_annotation_model()))
        outcome, result_receipt = \
            worker_port.execute_prepared_window_with_receipt(
                port=port, profile=_profile(), prepared=fixture.prepared,
                result=fixture.result, pinned=fixture.pinned, claim=grant,
                send=sender, call_key=k_call_key)
        assert outcome.success is False
        assert outcome.code == executor.k_code_begin_call_failed
        assert result_receipt is None
        assert sender.calls == []
        assert len(adapter.calls) == 2


def test_proof_is_required_and_wire_digest_must_match() -> None:
    fixture = _proof_fixture()
    adapter = _FakeAdapter([
        worker_port.PlatformHttpResponse(200, _claim_body()),
        worker_port.PlatformHttpResponse(200, _begin_body()),
    ])
    port = worker_port.AiWorkerPort(_scope(), adapter)
    grant = port.claim(k_task, expected_attempt=0, lease_digest=k_lease,
                       lease_expires_ms=k_lease_expires,
                       server_now_ms=k_server_now)
    with pytest.raises(worker_port.AiWorkerPortError) as exc_no_proof:
        port.begin_call(
            grant, k_window, call_key=k_call_key,
            request_digest=fixture.proof.request_digest,
            evidence_receipt=None)
    assert exc_no_proof.value.code == worker_port.k_err_begin_request
    with pytest.raises(worker_port.AiWorkerPortError) as exc_digest:
        port.begin_call(
            grant, k_window, call_key=k_call_key,
            request_digest="0" * 64,
            evidence_receipt=fixture.proof)
    assert exc_digest.value.code == worker_port.k_err_begin_request
    assert len(adapter.calls) == 1

    # executor 实际 wire 与收据不一致：wrapper 在平台调用前拒绝。
    begin_port = port.window_begin_call_port(
        grant, k_window, fixture.proof)
    with pytest.raises(worker_port.AiWorkerPortError) as exc_wire:
        begin_port(k_task, k_window, "0" * 64, k_call_key)
    assert exc_wire.value.code == worker_port.k_err_begin_request
    assert len(adapter.calls) == 1


def test_result_failure_body_and_finite_error_codes() -> None:
    adapter = _FakeAdapter([
        worker_port.PlatformHttpResponse(200, _result_failure_body()),
    ])
    port = worker_port.AiWorkerPort(_scope(), adapter)
    result_receipt = port.record_result(
        _claim_grant(), k_window, call_key=k_call_key, outcome="RETRYABLE",
        error_code="ai_transport_error")
    assert result_receipt.window_state == "RETRYABLE"
    assert result_receipt.task_state == "FAILED"
    assert result_receipt.error_code == "ai_transport_error"
    _scope_seen, path, body = adapter.calls[0]
    assert path == f"/v1/ai-tasks/{k_task}/windows/{k_window}/result"
    assert body == {
        "attempt": 1,
        "lease_digest": k_lease,
        "call_key": k_call_key,
        "outcome": "RETRYABLE",
        "error_code": "ai_transport_error",
    }
    with pytest.raises(worker_port.AiWorkerPortError) as exc_code:
        port.record_result(
            _claim_grant(), k_window, call_key="d" * 32, outcome="INVALID",
            error_code="not_a_finite_code")
    assert exc_code.value.code == worker_port.k_err_result_request
    assert len(adapter.calls) == 1


def test_forged_or_unbounded_claim_grant_rejected_before_adapter() -> None:
    fixture = _proof_fixture()
    adapter = _FakeAdapter([])
    port = worker_port.AiWorkerPort(_scope(), adapter)
    for js_bad in (
        {"lease_expires_ms": k_server_now},
        {"lease_expires_ms": k_server_now + worker_port.k_max_lease_ms + 1},
        {"server_now_ms": 0},
        {"attempt": 0},
        {"replayed": "false"},
    ):
        bad_claim = dataclasses.replace(_claim_grant(), **js_bad)
        with pytest.raises(worker_port.AiWorkerPortError) as exc:
            port.begin_call(
                bad_claim, k_window, call_key=k_call_key,
                request_digest=fixture.proof.request_digest,
                evidence_receipt=fixture.proof)
        assert exc.value.code == worker_port.k_err_begin_request
    assert adapter.calls == []


def test_replayed_or_mismatched_begin_grant_produces_zero_model_and_result() -> None:
    fixture = _proof_fixture()
    for js_bad in (
        _begin_body(authorized=False, replayed=True),
        _begin_body(authorized=False),
        _begin_body(call_id="b" * 32),
        _begin_body(task_id="f" * 32),
    ):
        adapter = _FakeAdapter([
            worker_port.PlatformHttpResponse(200, _claim_body()),
            worker_port.PlatformHttpResponse(200, js_bad),
        ])
        port = worker_port.AiWorkerPort(_scope(), adapter)
        grant = port.claim(k_task, expected_attempt=0, lease_digest=k_lease,
                           lease_expires_ms=k_lease_expires,
                           server_now_ms=k_server_now)
        sender = _RecordSend(_wire_from_model(_annotation_model()))
        outcome, result_receipt = \
            worker_port.execute_prepared_window_with_receipt(
                port=port, profile=_profile(), prepared=fixture.prepared,
                result=fixture.result, pinned=fixture.pinned, claim=grant,
                send=sender, call_key=k_call_key)
        assert outcome.success is False
        assert outcome.code == executor.k_code_begin_call_failed
        assert result_receipt is None
        assert sender.calls == []
        assert len(adapter.calls) == 2
        assert "/result" not in adapter.calls[-1][1]


# ---------------------------------------------------------------------------
# Chat prepared 路径：WindowBeginCallPort -> 具体 pinned Chat sender -> result
# ---------------------------------------------------------------------------

def _chat_wire_from_model(js_model: Dict[str, Any], *,
                          str_model: str = k_model) -> bytes:
    return json.dumps({
        "id": "chatcmpl-fake",
        "object": "chat.completion",
        "created": 1,
        "model": str_model,
        "choices": [{
            "index": 0,
            "message": {
                "role": "assistant",
                "content": json.dumps(js_model, ensure_ascii=False),
            },
            "finish_reason": "stop",
        }],
    }).encode("utf-8")


def _chat_profile(*, base_url: str =
                  protocol.k_approved_r4codes_base_url
                  ) -> executor.FrozenPromptProfile:
    return executor.FrozenPromptProfile(
        model=k_model, expected_response_model=k_model,
        max_output_tokens=1024, base_url=base_url,
        protocol=chat_protocol.k_protocol,
        output_mode=chat_protocol.k_output_mode_prompt_json,
        chat_token_field=chat_protocol.k_token_field_max_tokens)


def _chat_pinned(tmp_path, *, base_url: str =
                 protocol.k_approved_r4codes_base_url
                 ) -> executor.PinnedChatCompletionsSend:
    return executor.PinnedChatCompletionsSend(
        base_url=base_url, key_file=tmp_path / "chat-response-key")


def _install_pinned_chat_transport(monkeypatch, wire: bytes):
    fake = _FakeResponsesTransport(wire)
    key_calls: List[Path] = []

    def _load(str_path):
        key_calls.append(str_path)
        return "sk-test-fake"

    monkeypatch.setattr(transport, "load_api_key_from_file", _load)
    monkeypatch.setattr(transport, "send_chat_completions_request", fake.send)
    return fake, key_calls


def test_port_chat_prepared_success_records_exact_result_once(
        monkeypatch, tmp_path) -> None:
    """prepared Chat：共享 builder 收据 -> pinned sender -> 一次精确 result。"""
    fixture = _proof_fixture()
    js_model = _annotation_model()
    wire = _chat_wire_from_model(js_model)
    fake, key_calls = _install_pinned_chat_transport(monkeypatch, wire)
    adapter = _FakeAdapter([
        worker_port.PlatformHttpResponse(200, _claim_body()),
        worker_port.PlatformHttpResponse(200, _begin_body()),
        worker_port.PlatformHttpResponse(200, _result_success_body()),
    ])
    port = worker_port.AiWorkerPort(_scope(), adapter)
    grant = port.claim(k_task, expected_attempt=0, lease_digest=k_lease,
                       lease_expires_ms=k_lease_expires,
                       server_now_ms=k_server_now)
    profile = _chat_profile()

    proof = worker_port.build_window_receipt(
        fixture.result, fixture.prepared, fixture.pinned, profile)
    outcome, result_receipt = worker_port.execute_prepared_window_with_receipt(
        port=port, profile=profile, prepared=fixture.prepared,
        result=fixture.result, pinned=fixture.pinned, claim=grant,
        send=_chat_pinned(tmp_path), call_key=k_call_key)

    assert outcome.success is True
    assert outcome.result == js_model
    assert result_receipt is not None
    assert result_receipt.outcome == "SUCCEEDED"
    assert result_receipt.replayed is False
    assert len(fake.calls) == 1
    call = fake.calls[0]
    assert call["approved_base_url"] == \
        protocol.k_approved_r4codes_base_url
    assert call["api_key"] == "sk-test-fake"
    assert key_calls == [tmp_path / "chat-response-key"]
    assert list(json.loads(call["request_body"]).keys()) == [
        "model", "stream", "store", "messages", "max_tokens"]
    assert proof.request_digest == hashlib.sha256(
        call["request_body"]).hexdigest()
    assert outcome.request_digest == proof.request_digest

    assert len(adapter.calls) == 3
    _scope_seen, path, body = adapter.calls[1]
    assert path == f"/v1/ai-tasks/{k_task}/windows/{k_window}/begin-call"
    assert body == {
        "attempt": 1,
        "lease_digest": k_lease,
        "call_key": k_call_key,
        "request_digest": proof.request_digest,
        "evidence_digest": proof.evidence_digest,
        "evidence_manifest": proof.manifest,
    }
    assert body["request_digest"] == hashlib.sha256(
        call["request_body"]).hexdigest()
    assert body["evidence_manifest"]["task_kind"] == \
        validator.k_task_annotation

    _scope_seen, path, body = adapter.calls[2]
    assert path == f"/v1/ai-tasks/{k_task}/windows/{k_window}/result"
    assert set(body) == {
        "attempt", "lease_digest", "call_key", "outcome",
        "request_digest", "evidence_digest", "result",
    }
    assert body["outcome"] == "SUCCEEDED"
    assert body["request_digest"] == proof.request_digest
    assert body["evidence_digest"] == proof.evidence_digest
    assert body["result"] == js_model


def test_port_chat_mismatched_request_zero_grants_and_sends(
        monkeypatch, tmp_path) -> None:
    """实际 wire 与 Chat 收据摘要不一致：零 begin grant、零 provider 发送。"""
    fixture = _proof_fixture()
    fake, key_calls = _install_pinned_chat_transport(
        monkeypatch, _chat_wire_from_model(_annotation_model()))
    adapter = _FakeAdapter([
        worker_port.PlatformHttpResponse(200, _claim_body()),
    ])
    port = worker_port.AiWorkerPort(_scope(), adapter)
    grant = port.claim(k_task, expected_attempt=0, lease_digest=k_lease,
                       lease_expires_ms=k_lease_expires,
                       server_now_ms=k_server_now)
    proof = worker_port.build_window_receipt(
        fixture.result, fixture.prepared, fixture.pinned, _chat_profile())
    begin_port = port.window_begin_call_port(grant, k_window, proof)

    with pytest.raises(worker_port.AiWorkerPortError) as exc_digest:
        begin_port(k_task, k_window, "0" * 64, k_call_key)
    assert exc_digest.value.code == worker_port.k_err_begin_request
    assert len(adapter.calls) == 1
    assert fake.calls == []
    assert key_calls == []

    # 另一种协议的实际 executor wire 与 Chat 收据摘要不一致：同样零发送。
    sender = _RecordSend(_wire_from_model(_annotation_model()))
    outcome = executor.execute_prepared_window(
        profile=_profile(), prepared=fixture.prepared,
        begin_call=begin_port, send=sender, call_key=k_call_key)
    assert outcome.success is False
    assert outcome.code == executor.k_code_begin_call_failed
    assert outcome.possibly_sent is False
    assert sender.calls == []
    assert fake.calls == []
    assert key_calls == []
    assert len(adapter.calls) == 1
