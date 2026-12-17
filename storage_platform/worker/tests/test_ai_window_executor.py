"""AI 单窗口离线执行器测试：授权门、唯一发送、摘要、解析与校验安全失败。

全部使用注入的 fake begin-call / fake sender 和 codec 夹具，不联网、不读密钥。
"""

from __future__ import annotations

import base64
import copy
import dataclasses
import hashlib
import json
import sys
from pathlib import Path

import pytest

k_repo_root = Path(__file__).resolve().parents[2]
for str_path in (str(k_repo_root / "python"), str(k_repo_root / "worker")):
    if str_path not in sys.path:
        sys.path.insert(0, str_path)

from sp_worker import ai_chat_completions_protocol as chat_protocol
from sp_worker import ai_prompts as prompts
from sp_worker import ai_responses_protocol as protocol
from sp_worker import ai_responses_transport as transport
from sp_worker import ai_window_executor as executor
from sp_worker import ai_window_result as validator

k_fixture_dir = k_repo_root / "docs" / "examples" / "ai-v1"
k_context_prefix = "Analyze this synthetic context: "
k_jpeg_prefix = "data:image/jpeg;base64,"
k_call_key = "0123456789abcdef0123456789abcdef"
k_old_call_key = "fedcba9876543210fedcba9876543210"
k_expected_model = "example-vision-fixed-001"
k_qc_event_id = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"

_SENTINEL = object()
_OMIT = object()


def _fixture_bytes(str_name: str) -> bytes:
    return (k_fixture_dir / str_name).read_bytes()


def _fixture_json(str_name: str) -> dict:
    return json.loads(_fixture_bytes(str_name))


def _fixture_context(str_request: str) -> tuple[dict, dict]:
    """从官方 request 夹具取内嵌上下文和完整请求。"""
    js_request = _fixture_json(str_request)
    for js_part in js_request["input"][0]["content"]:
        if js_part["type"] == "input_text" and \
                js_part["text"].startswith(k_context_prefix):
            return json.loads(
                js_part["text"][len(k_context_prefix):]), js_request
    raise AssertionError("fixture context not found")


def _image_part(window) -> protocol.InputImage:
    """取夹具 window 中的内联图像 part。"""
    for part in window.parts:
        if isinstance(part, protocol.InputImage):
            return part
    raise AssertionError("fixture image part not found")


def _wire_from_model(js_model: dict,
                     str_model: str = k_expected_model, *,
                     top_status: str = "completed",
                     message_status="completed") -> bytes:
    """把模型 JSON 包装成完成的 Responses envelope。

    `message_status=_OMIT` 表示省略 message.status；传 None 表示显式 null，
    用于验证官方严格解析与 r4 已批准差异。
    """
    js_message = {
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
        "model": str_model,
        "incomplete_details": None,
        "output": [js_message],
        "usage": None,
    }).encode("utf-8")


def _annotation_prompt_setup(*, allowed_arms=("left", "right", "both"),
                             allowed_labels=None):
    """构造标注 Prompt 路径的 frozen profile/prepared/context。"""
    js_context, js_request = _fixture_context(
        "responses-annotation-json_schema-request.json")
    _profile_v1, window, _js_request = _annotation_fixture()
    image_part = _image_part(window)
    js_evidence = js_context["evidence"][0]
    str_evidence_id = js_evidence["evidence_id"]
    if allowed_labels is None:
        set_labels = {js_label["label_id"]
                      for js_label in js_context.get("labels", [])}
        allowed_labels = {"interval": set_labels, "point": set_labels}
    evidence = [{
        "evidence_id": str_evidence_id,
        "modality": "frame",
        "time_us": js_evidence["source_time_us"],
        "locator": "camera:%s/frame:%s" % (
            js_evidence["camera_key"], js_evidence["source_frame_index"]),
    }]
    bundle = prompts.build_annotation_prompt(
        episode_id=js_context["episode_id"],
        window_id=js_context["window_id"],
        window_start_us=js_context["window_start_us"],
        window_end_us=js_context["window_end_us"],
        allowed_labels=allowed_labels,
        evidence=evidence,
        allowed_limitations=js_context.get("gaps", ()),
        allowed_arms=allowed_arms,
    )
    prepared = executor.PreparedPromptWindow(
        task_id=js_context["task_id"],
        task_kind=validator.k_task_annotation,
        episode_id=js_context["episode_id"],
        window_id=js_context["window_id"],
        window_start_us=js_context["window_start_us"],
        window_end_us=js_context["window_end_us"],
        prompt=bundle,
        evidence_parts=[prompts.EvidencePart(
            str_evidence_id, "frame", image_part)],
        allowed_labels=allowed_labels,
    )
    profile = executor.FrozenPromptProfile(
        model=js_request["model"],
        expected_response_model=js_request["model"],
        max_output_tokens=js_request["max_output_tokens"],
    )
    return profile, prepared, js_context


def _annotation_two_evidence_setup():
    """构造 frame+signal 两个证据的标注 Prompt 路径。"""
    js_context, js_request = _fixture_context(
        "responses-annotation-json_schema-request.json")
    _profile_v1, window, _js_request = _annotation_fixture()
    image_part = _image_part(window)
    js_evidence = js_context["evidence"][0]
    str_frame_id = js_evidence["evidence_id"]
    str_signal_id = "22222222222222222222222222222222"
    set_labels = {js_label["label_id"]
                  for js_label in js_context.get("labels", [])}
    allowed_labels = {"interval": set_labels, "point": set_labels}
    evidence = [
        {
            "evidence_id": str_frame_id,
            "modality": "frame",
            "time_us": js_evidence["source_time_us"],
            "locator": "camera:%s/frame:%s" % (
                js_evidence["camera_key"], js_evidence["source_frame_index"]),
        },
        {
            "evidence_id": str_signal_id,
            "modality": "signal",
            "time_us": None,
            "locator": None,
        },
    ]
    bundle = prompts.build_annotation_prompt(
        episode_id=js_context["episode_id"],
        window_id=js_context["window_id"],
        window_start_us=js_context["window_start_us"],
        window_end_us=js_context["window_end_us"],
        allowed_labels=allowed_labels,
        evidence=evidence,
        allowed_limitations=js_context.get("gaps", ()),
        allowed_arms=("left", "right", "both"),
    )
    # bundle.evidence 按 evidence_id 排序：signal(2...) 在 frame(8...) 前。
    prepared = executor.PreparedPromptWindow(
        task_id=js_context["task_id"],
        task_kind=validator.k_task_annotation,
        episode_id=js_context["episode_id"],
        window_id=js_context["window_id"],
        window_start_us=js_context["window_start_us"],
        window_end_us=js_context["window_end_us"],
        prompt=bundle,
        evidence_parts=[
            prompts.EvidencePart(
                str_signal_id, "signal", protocol.InputText("signal-state")),
            prompts.EvidencePart(str_frame_id, "frame", image_part),
        ],
        allowed_labels=allowed_labels,
    )
    profile = executor.FrozenPromptProfile(
        model=js_request["model"],
        expected_response_model=js_request["model"],
        max_output_tokens=js_request["max_output_tokens"],
    )
    return profile, prepared, js_context, str_frame_id, str_signal_id


def _qc_prompt_setup():
    """构造 QC_ADVISORY -> QC_SEGMENT_REVIEW v2 的 prepared 路径。"""
    js_context, js_request = _fixture_context(
        "responses-qc-json_schema-request.json")
    _profile_v1, window, _js_request = _qc_fixture()
    image_part = _image_part(window)
    js_evidence = js_context["evidence"][0]
    str_evidence_id = js_evidence["evidence_id"]
    js_label = js_context["labels"][0]
    js_segment = {
        "event_id": k_qc_event_id,
        "kind": "interval",
        "label_id": js_label["label_id"],
        "label_name": js_label["name"],
        "start_us": 1_250_000,
        "end_us": 2_680_000,
        "attrs": {"arm": "left", "object_id": None},
    }
    evidence = [{
        "evidence_id": str_evidence_id,
        "modality": "frame",
        "time_us": js_evidence["source_time_us"],
        "locator": "camera:%s/frame:%s" % (
            js_evidence["camera_key"], js_evidence["source_frame_index"]),
    }]
    bundle = prompts.build_qc_review_prompt(
        episode_id=js_context["episode_id"],
        window_id=js_context["window_id"],
        window_start_us=js_context["window_start_us"],
        window_end_us=js_context["window_end_us"],
        segments=[js_segment],
        evidence=evidence,
        rule_findings=(),
        input_gaps=js_context.get("gaps", ()),
    )
    prepared = executor.PreparedPromptWindow(
        task_id=js_context["task_id"],
        task_kind=validator.k_task_qc,
        episode_id=js_context["episode_id"],
        window_id=js_context["window_id"],
        window_start_us=js_context["window_start_us"],
        window_end_us=js_context["window_end_us"],
        prompt=bundle,
        evidence_parts=[prompts.EvidencePart(
            str_evidence_id, "frame", image_part)],
        expected_event_ids={k_qc_event_id},
    )
    profile = executor.FrozenPromptProfile(
        model=js_request["model"],
        expected_response_model=js_request["model"],
        max_output_tokens=js_request["max_output_tokens"],
    )
    return profile, prepared, js_context


def _qc_review_model(js_context: dict, str_event_id: str, *,
                     status: str = prompts.k_status_supported,
                     evidence_ids=None,
                     limitations=None) -> dict:
    """构造一个 QC_SEGMENT_REVIEW v2 模型结果。"""
    if evidence_ids is None:
        evidence_ids = [js_context["evidence"][0]["evidence_id"]]
    if limitations is None:
        limitations = list(js_context.get("gaps", []))
    return {
        "schema_version": prompts.k_schema_version_qc_review,
        "task_kind": prompts.k_task_qc_review,
        "episode_id": js_context["episode_id"],
        "window_id": js_context["window_id"],
        "items": [{
            "event_id": str_event_id,
            "status": status,
            "conclusion": "现有片段与证据一致。",
            "evidence_ids": list(evidence_ids),
            "recommendation": None,
            "confidence": 0.9,
        }],
        "limitations": list(limitations),
    }


def _prepare_call(profile, prepared, wire: bytes, *, call_key=k_call_key,
                  send=None):
    """跑一次 prepared 路径，返回 outcome/begin/send。"""
    begin = _RecordBegin()
    if send is None:
        send = _RecordSend(wire)
    outcome = executor.execute_prepared_window(
        profile=profile, prepared=prepared, begin_call=begin, send=send,
        call_key=call_key)
    return outcome, begin, send


def _frozen_from_fixture(str_request: str):
    """从官方 request 夹具还原冻结 profile/window。"""
    js_request = _fixture_json(str_request)
    lst_parts = []
    str_context_json = None
    for js_part in js_request["input"][0]["content"]:
        if js_part["type"] == "input_text":
            lst_parts.append(protocol.InputText(js_part["text"]))
            if str_context_json is None and \
                    js_part["text"].startswith(k_context_prefix):
                str_context_json = js_part["text"][len(k_context_prefix):]
        else:
            assert js_part["type"] == "input_image"
            assert js_part["image_url"].startswith(k_jpeg_prefix)
            lst_parts.append(protocol.InputImage(
                base64.b64decode(js_part["image_url"][len(k_jpeg_prefix):])))
    js_context = json.loads(str_context_json)
    js_format = js_request["text"]["format"]
    profile = executor.FrozenProfile(
        task_kind=js_context["task_kind"],
        model=js_request["model"],
        expected_response_model=js_request["model"],
        instructions=js_request["instructions"],
        schema_name=js_format["name"],
        json_schema=js_format["schema"],
        max_output_tokens=js_request["max_output_tokens"],
        temperature=js_request.get("temperature"),
    )
    set_labels = {js_label["label_id"]
                  for js_label in js_context.get("labels", [])}
    allowed_labels = None
    if js_context["task_kind"] == validator.k_task_annotation:
        allowed_labels = {"interval": set_labels, "point": set_labels}
    window = executor.FrozenWindow(
        task_id=js_context["task_id"],
        episode_id=js_context["episode_id"],
        window_id=js_context["window_id"],
        window_start_us=js_context["window_start_us"],
        window_end_us=js_context["window_end_us"],
        parts=lst_parts,
        allowed_evidence_ids={
            js_evidence["evidence_id"]
            for js_evidence in js_context.get("evidence", [])},
        allowed_labels=allowed_labels,
        known_rule_ids=set(),
    )
    return profile, window, js_request


class _RecordBegin:
    """记录 begin-call 参数，默认把本次 call_key 回显为 permit_id。"""

    def __init__(self, receipt_value=_SENTINEL, **overrides) -> None:
        self.calls = []
        self.receipt_value = receipt_value
        self.overrides = overrides

    def __call__(self, task_id: str, window_id: str,
                 request_digest: str, call_key: str):
        self.calls.append((task_id, window_id, request_digest, call_key))
        if self.receipt_value is not _SENTINEL:
            return self.receipt_value
        js_values = {
            "granted": True,
            "task_id": task_id,
            "window_id": window_id,
            "request_digest": request_digest,
            "permit_id": call_key,
        }
        js_values.update(self.overrides)
        return executor.GrantReceipt(**js_values)


class _RecordSend:
    """记录唯一 sender 调用，返回固定 wire 或抛出指定异常。"""

    def __init__(self, response=b"", exc: Exception = None) -> None:
        self.calls = []
        self.response = response
        self.exc = exc

    def __call__(self, receipt, request_body):
        self.calls.append((receipt, request_body))
        if self.exc is not None:
            raise self.exc
        return self.response


class _FakeResponsesTransport:
    """记录实际 transport 调用；返回固定 wire 或抛出 typed transport 错误。"""

    def __init__(self, body: bytes = b"", exc: Exception = None) -> None:
        self.calls = []
        self.body = body
        self.exc = exc

    def send(self, **kwargs):
        self.calls.append(dict(kwargs))
        if self.exc is not None:
            raise self.exc
        return transport.ResponsesHttpResult(
            http_status=200, body=self.body,
            content_type="application/json", elapsed_s=0.0)


def _install_pinned_transport(monkeypatch, wire: bytes, *,
                              send_exc: Exception = None,
                              str_key: str = "sk-test-fake"):
    """替换 transport loader/send；返回 fake sender 与 loader 调用记录。"""
    fake = _FakeResponsesTransport(wire, send_exc)
    key_calls = []

    def _load(str_path):
        key_calls.append(str_path)
        return str_key

    monkeypatch.setattr(transport, "load_api_key_from_file", _load)
    monkeypatch.setattr(transport, "send_responses_request", fake.send)
    return fake, key_calls


def _install_pinned_chat_transport(monkeypatch, wire: bytes, *,
                                   send_exc: Exception = None,
                                   str_key: str = "sk-test-fake"):
    """替换 Chat transport loader/send；返回 fake sender 与 loader 记录。"""
    fake = _FakeResponsesTransport(wire, send_exc)
    key_calls = []

    def _load(str_path):
        key_calls.append(str_path)
        return str_key

    monkeypatch.setattr(transport, "load_api_key_from_file", _load)
    monkeypatch.setattr(transport, "send_chat_completions_request", fake.send)
    return fake, key_calls


def _chat_wire_from_model(js_model: dict, *,
                          str_model: str = k_expected_model,
                          finish_reason: str = "stop",
                          str_content: str = None) -> bytes:
    """把模型 JSON（或原始 content）包装成 chat.completion 响应。"""
    if str_content is None:
        str_content = json.dumps(js_model, ensure_ascii=False)
    return json.dumps({
        "id": "chatcmpl-fake",
        "object": "chat.completion",
        "created": 1,
        "model": str_model,
        "choices": [{
            "index": 0,
            "message": {"role": "assistant", "content": str_content},
            "finish_reason": finish_reason,
        }],
    }).encode("utf-8")


def _chat_profile(profile, *,
                  base_url: str = protocol.k_approved_r4codes_base_url,
                  output_mode: str = chat_protocol.k_output_mode_prompt_json):
    return dataclasses.replace(
        profile, protocol=chat_protocol.k_protocol,
        base_url=base_url, output_mode=output_mode)


def _chat_pinned(tmp_path, *,
                 base_url: str = protocol.k_approved_r4codes_base_url):
    return executor.PinnedChatCompletionsSend(
        base_url=base_url, key_file=tmp_path / "chat-response-key")


def _run(profile, window, begin=None, send=None, call_key=k_call_key):
    if begin is None:
        begin = _RecordBegin()
    if send is None:
        send = _RecordSend()
    outcome = executor.execute_window(
        profile=profile, window=window, begin_call=begin, send=send,
        call_key=call_key)
    return outcome, begin, send


def _annotation_fixture():
    return _frozen_from_fixture(
        "responses-annotation-json_schema-request.json")


def _qc_fixture():
    return _frozen_from_fixture("responses-qc-json_schema-request.json")


def _refusal_wire() -> bytes:
    return json.dumps({
        "id": "resp-refusal",
        "object": "response",
        "status": "completed",
        "model": "example-vision-fixed-001",
        "incomplete_details": None,
        "output": [{
            "id": "msg-refusal",
            "type": "message",
            "status": "completed",
            "role": "assistant",
            "content": [{
                "type": "refusal",
                "refusal": "secret-provider-refusal",
            }],
        }],
        "usage": None,
    }).encode("utf-8")


def _empty_wire() -> bytes:
    js_empty = _fixture_json("model-empty.json")
    return json.dumps({
        "id": "resp-empty",
        "object": "response",
        "status": "completed",
        "model": "example-vision-fixed-001",
        "incomplete_details": None,
        "output": [{
            "id": "msg-empty",
            "type": "message",
            "status": "completed",
            "role": "assistant",
            "content": [{
                "type": "output_text",
                "text": json.dumps(js_empty, ensure_ascii=False),
            }],
        }],
        "usage": None,
    }).encode("utf-8")


# ---------------------------------------------------------------------------
# 成功：两套官方夹具、fake grant、fake wire、摘要指纹
# ---------------------------------------------------------------------------

def test_annotation_fixture_success_and_exact_request_digest():
    """标注夹具经 fake grant/fake wire 成功，摘要覆盖实际发送字节。"""
    profile, window, js_request = _annotation_fixture()
    b_wire = _fixture_bytes("responses-annotation-json_schema-response.json")
    outcome, begin, send = _run(profile, window, send=_RecordSend(b_wire))

    assert outcome.success is True
    assert outcome.code is None
    assert outcome.possibly_sent is True
    assert outcome.result == _fixture_json("model-annotation.json")
    assert outcome.model == profile.expected_response_model
    assert outcome.response_id == "fixture-response-001"

    assert len(begin.calls) == 1
    assert len(send.calls) == 1
    task_id, window_id, request_digest, call_key = begin.calls[0]
    assert task_id == window.task_id
    assert window_id == window.window_id
    assert call_key == k_call_key
    assert json.loads(send.calls[0][1]) == js_request
    assert request_digest == hashlib.sha256(send.calls[0][1]).hexdigest()
    assert outcome.request_digest == request_digest
    assert len(request_digest) == 64
    assert request_digest == request_digest.lower()
    assert send.calls[0][0] == executor.GrantReceipt(
        granted=True,
        task_id=window.task_id,
        window_id=window.window_id,
        request_digest=request_digest,
        permit_id=k_call_key,
    )


def test_qc_fixture_success_and_exact_request_digest():
    """QC 夹具经 fake grant/fake wire 成功，AI:<category> 规则通过。"""
    profile, window, js_request = _qc_fixture()
    b_wire = _fixture_bytes("responses-qc-json_schema-response.json")
    outcome, begin, send = _run(profile, window, send=_RecordSend(b_wire))

    assert outcome.success is True
    assert outcome.result == _fixture_json("model-qc.json")
    assert outcome.model == profile.expected_response_model
    assert len(begin.calls) == 1
    assert len(send.calls) == 1
    assert json.loads(send.calls[0][1]) == js_request
    assert outcome.request_digest == \
        hashlib.sha256(send.calls[0][1]).hexdigest()


def test_empty_items_success_is_not_error():
    """合法空 items 经执行器返回成功，不当作解析/校验失败。"""
    profile, window, _js_request = _annotation_fixture()
    outcome, _begin, send = _run(
        profile, window, send=_RecordSend(_empty_wire()))

    assert outcome.success is True
    assert outcome.result == _fixture_json("model-empty.json")
    assert outcome.result["items"] == []
    assert len(send.calls) == 1


# ---------------------------------------------------------------------------
# 授权门：缺失、拒绝、过期/重放、畸形
# ---------------------------------------------------------------------------

def test_missing_injected_ports_fail_closed_without_begin_call():
    """sender/begin-call 必须显式注入；缺失时不产生任何调用。"""
    profile, window, _js_request = _annotation_fixture()

    outcome = executor.execute_window(
        profile=profile, window=window, begin_call=None,
        send=_RecordSend(b"{}"))
    assert outcome.success is False
    assert outcome.code == executor.k_code_invalid_input
    assert outcome.possibly_sent is False
    assert outcome.request_digest is None

    begin = _RecordBegin()
    outcome = executor.execute_window(
        profile=profile, window=window, begin_call=begin, send=None)
    assert outcome.code == executor.k_code_invalid_input
    assert begin.calls == []


def test_generated_call_key_is_32hex_and_echoed():
    """省略 call_key 时生成 32hex，并作为 permit_id 精确回显。"""
    profile, window, _js_request = _annotation_fixture()
    b_wire = _fixture_bytes("responses-annotation-json_schema-response.json")
    begin = _RecordBegin()
    send = _RecordSend(b_wire)
    outcome = executor.execute_window(
        profile=profile, window=window, begin_call=begin, send=send)

    assert outcome.success is True
    call_key = begin.calls[0][3]
    assert len(call_key) == 32
    assert all(ch in "0123456789abcdef" for ch in call_key)
    assert send.calls[0][0].permit_id == call_key


def test_invalid_call_key_fails_before_begin_call():
    """调用方显式传入非 32hex call_key 时不申请授权、不发送。"""
    profile, window, _js_request = _annotation_fixture()
    outcome, begin, send = _run(
        profile, window, call_key="not-a-call-key")

    assert outcome.code == executor.k_code_invalid_input
    assert outcome.possibly_sent is False
    assert outcome.request_digest is None
    assert begin.calls == []
    assert send.calls == []


def test_cached_previous_call_key_is_replay_then_fresh_sends_once():
    """同 task/window/digest 的旧 permit 拒绝；新 key 的 fresh receipt 只发一次。"""
    profile, window, _js_request = _annotation_fixture()
    b_wire = _fixture_bytes("responses-annotation-json_schema-response.json")

    outcome_old, begin_old, send_old = _run(
        profile, window, send=_RecordSend(b_wire), call_key=k_old_call_key)
    assert outcome_old.success is True
    assert len(begin_old.calls) == 1
    assert len(send_old.calls) == 1
    old_receipt = send_old.calls[0][0]
    old_digest = outcome_old.request_digest

    # 同一份请求字节、新的 call_key，但 begin-call 返回了上一次的 cached receipt。
    begin_cached = _RecordBegin(receipt_value=old_receipt)
    send_cached = _RecordSend(b_wire)
    outcome_cached = executor.execute_window(
        profile=profile, window=window, begin_call=begin_cached,
        send=send_cached, call_key=k_call_key)
    assert outcome_cached.code == executor.k_code_grant_replay
    assert outcome_cached.possibly_sent is False
    assert outcome_cached.request_digest == old_digest
    assert begin_cached.calls[0][2] == old_digest
    assert begin_cached.calls[0][3] == k_call_key
    assert send_cached.calls == []

    # 同一份请求字节、同一个新 call_key，fresh receipt 回显新 key 后只发送一次。
    begin_fresh = _RecordBegin()
    send_fresh = _RecordSend(b_wire)
    outcome_fresh = executor.execute_window(
        profile=profile, window=window, begin_call=begin_fresh,
        send=send_fresh, call_key=k_call_key)
    assert outcome_fresh.success is True
    assert outcome_fresh.request_digest == old_digest
    assert begin_fresh.calls[0][2] == old_digest
    assert begin_fresh.calls[0][3] == k_call_key
    assert len(send_fresh.calls) == 1


def test_invalid_frozen_identity_fails_before_begin_call():
    """非 32hex task/window 身份不申请授权、不发送。"""
    profile, window, _js_request = _annotation_fixture()
    bad_window = dataclasses.replace(window, window_id="not-a-window-id")
    outcome, begin, send = _run(profile, bad_window)

    assert outcome.code == executor.k_code_invalid_input
    assert outcome.possibly_sent is False
    assert outcome.request_digest is None
    assert begin.calls == []
    assert send.calls == []


def test_invalid_expected_model_fails_before_begin_call():
    """expected_response_model 非法时不申请授权、不发送。"""
    profile, window, _js_request = _annotation_fixture()
    profile = dataclasses.replace(
        profile, expected_response_model="bad model")
    outcome, begin, send = _run(profile, window)

    assert outcome.code == executor.k_code_invalid_input
    assert outcome.possibly_sent is False
    assert outcome.request_digest is None
    assert begin.calls == []
    assert send.calls == []


def test_invalid_frozen_context_fails_before_begin_call():
    """validator 预检拒绝坏窗口/白名单，不申请授权也不发送。"""
    profile, window, _js_request = _annotation_fixture()
    bad_window = dataclasses.replace(
        window, window_start_us=10, window_end_us=10)
    outcome, begin, send = _run(profile, bad_window)

    assert outcome.code == validator.k_err_invalid_result
    assert outcome.possibly_sent is False
    assert outcome.request_digest is None
    assert begin.calls == []
    assert send.calls == []


def test_codec_composition_failure_fails_before_begin_call():
    """非 JPEG part 让纯 codec 拒绝构造请求，不申请授权也不发送。"""
    profile, window, _js_request = _annotation_fixture()
    bad_window = dataclasses.replace(
        window, parts=[protocol.InputImage(b"not-jpeg")])
    outcome, begin, send = _run(profile, bad_window)

    assert outcome.code == protocol.k_err_invalid_request
    assert outcome.possibly_sent is False
    assert outcome.request_digest is None
    assert begin.calls == []
    assert send.calls == []


def test_begin_call_exception_fails_closed_without_send():
    """begin-call 异常不触发 sender，异常文本不进入 outcome。"""
    profile, window, _js_request = _annotation_fixture()
    begin_calls = []

    def _begin(task_id, window_id, request_digest, call_key):
        begin_calls.append((task_id, window_id, request_digest, call_key))
        raise RuntimeError("secret-begin-call-text")

    send = _RecordSend(b"{}")
    outcome = executor.execute_window(
        profile=profile, window=window, begin_call=_begin, send=send)

    assert outcome.code == executor.k_code_begin_call_failed
    assert outcome.possibly_sent is False
    assert outcome.request_digest is not None
    assert len(begin_calls) == 1
    assert send.calls == []
    assert "secret-begin-call-text" not in repr(outcome)


@pytest.mark.parametrize("js_overrides,code", [
    ({"granted": False}, executor.k_code_grant_denied),
    ({"task_id": "a" * 32}, executor.k_code_grant_mismatch),
    ({"window_id": "b" * 32}, executor.k_code_grant_mismatch),
    ({"request_digest": "0" * 64}, executor.k_code_grant_mismatch),
    ({"permit_id": ""}, executor.k_code_grant_invalid),
    ({"permit_id": "bad permit"}, executor.k_code_grant_invalid),
])
def test_bad_grant_never_invokes_sender(js_overrides, code):
    """拒绝/过期/重放/畸形 receipt 都不能触发 sender。"""
    profile, window, _js_request = _annotation_fixture()
    begin = _RecordBegin(**js_overrides)
    send = _RecordSend(b"{}")
    outcome = executor.execute_window(
        profile=profile, window=window, begin_call=begin, send=send)

    assert outcome.success is False
    assert outcome.code == code
    assert outcome.possibly_sent is False
    assert outcome.request_digest is not None
    assert len(begin.calls) == 1
    assert send.calls == []


def test_non_receipt_grant_never_invokes_sender():
    """begin-call 返回非 typed receipt 时 fail closed。"""
    profile, window, _js_request = _annotation_fixture()
    begin = _RecordBegin(receipt_value={"granted": True})
    send = _RecordSend(b"{}")
    outcome = executor.execute_window(
        profile=profile, window=window, begin_call=begin, send=send)

    assert outcome.code == executor.k_code_grant_invalid
    assert outcome.possibly_sent is False
    assert send.calls == []


# ---------------------------------------------------------------------------
# sender 失败：不自动重试，保留 possibly_sent
# ---------------------------------------------------------------------------

def test_sender_timeout_is_possibly_sent_and_not_retried():
    """超时/不确定发送只调用一次，possibly_sent=True。"""
    profile, window, _js_request = _annotation_fixture()
    send = _RecordSend(exc=executor.SendFailure(
        "ai_transport_timeout", possibly_sent=True))
    outcome, begin, send = _run(profile, window, send=send)

    assert outcome.success is False
    assert outcome.code == "ai_transport_timeout"
    assert outcome.possibly_sent is True
    assert outcome.request_digest is not None
    assert len(begin.calls) == 1
    assert len(send.calls) == 1


def test_authorized_not_sent_consumes_attempt_without_rebegin():
    """授权后 sender not_sent：预算已消耗，不重新 begin/send。"""
    profile, window, _js_request = _annotation_fixture()
    send = _RecordSend(exc=executor.SendFailure(
        "ai_transport_connect_failed", possibly_sent=False))
    outcome, begin, send = _run(profile, window, send=send)

    assert outcome.code == "ai_transport_connect_failed"
    assert outcome.possibly_sent is False
    assert len(begin.calls) == 1
    assert len(send.calls) == 1


def test_unsafe_sender_code_is_collapsed():
    """sender 返回 secret-shaped/未知 code 时收敛为稳定 ai_send_failed。"""
    profile, window, _js_request = _annotation_fixture()
    send = _RecordSend(exc=executor.SendFailure(
        "sk-visible-secret-shape", possibly_sent=True))
    outcome, _begin, send = _run(profile, window, send=send)

    assert outcome.code == executor.k_code_send_failed
    assert outcome.possibly_sent is True
    assert "sk-visible-secret-shape" not in repr(outcome)
    assert len(send.calls) == 1


def test_unexpected_sender_exception_is_safe_and_possibly_sent():
    """未分类 sender 异常不泄文本，保守可能已发送，不重试。"""
    profile, window, _js_request = _annotation_fixture()
    send = _RecordSend(exc=RuntimeError("secret-sender-text"))
    outcome, _begin, send = _run(profile, window, send=send)

    assert outcome.code == executor.k_code_send_failed
    assert outcome.possibly_sent is True
    assert len(send.calls) == 1
    assert "secret-sender-text" not in repr(outcome)


@pytest.mark.parametrize("bad_response", [None, "not-bytes", 123])
def test_sender_output_type_invalid_is_possibly_sent(bad_response):
    """sender 返回非 bytes-like 时失败，但请求可能已发送。"""
    profile, window, _js_request = _annotation_fixture()
    outcome, begin, send = _run(
        profile, window, send=_RecordSend(bad_response))

    assert outcome.code == executor.k_code_sender_output_invalid
    assert outcome.possibly_sent is True
    assert len(begin.calls) == 1
    assert len(send.calls) == 1


# ---------------------------------------------------------------------------
# 端点绑定：官方默认严格、r4 显式批准、发送路径必须同源
# ---------------------------------------------------------------------------

def _r4_profile(profile):
    return dataclasses.replace(
        profile, base_url=protocol.k_approved_r4codes_base_url)


def _r4_pinned(tmp_path):
    return executor.PinnedResponsesSend(
        base_url=protocol.k_approved_r4codes_base_url,
        key_file=tmp_path / "response-key")


def _spoof_send(wire: bytes):
    sender = _RecordSend(wire)
    sender.base_url = protocol.k_approved_r4codes_base_url
    sender.endpoint = protocol.k_r4codes_endpoint
    return sender


def test_default_official_rejects_missing_message_status_once():
    """默认官方根不接受 message.status 缺失；仍只 begin/send 一次。"""
    profile, window, _js_request = _annotation_fixture()
    js_model = _fixture_json("model-annotation.json")
    outcome, begin, send = _run(
        profile, window,
        send=_RecordSend(_wire_from_model(js_model, message_status=_OMIT)))

    assert outcome.success is False
    assert outcome.code == protocol.k_err_invalid_envelope
    assert outcome.possibly_sent is True
    assert len(begin.calls) == 1
    assert len(send.calls) == 1


def test_default_official_rejects_explicit_null_message_status_once():
    """显式 null 与缺失一样不被官方严格解析接受。"""
    profile, window, _js_request = _annotation_fixture()
    outcome, begin, send = _run(
        profile, window,
        send=_RecordSend(_wire_from_model(
            _fixture_json("model-annotation.json"), message_status=None)))

    assert outcome.code == protocol.k_err_invalid_envelope
    assert len(begin.calls) == 1
    assert len(send.calls) == 1


def test_r4_pinned_sender_accepts_missing_message_status(
        monkeypatch, tmp_path):
    """显式 r4 根 + 具体 pinned sender 走实际 transport 并接受缺失 status。"""
    profile, window, _js_request = _annotation_fixture()
    js_model = _fixture_json("model-annotation.json")
    wire = _wire_from_model(js_model, message_status=_OMIT)
    fake, key_calls = _install_pinned_transport(monkeypatch, wire)
    pinned = _r4_pinned(tmp_path)
    outcome, begin, send = _run(
        _r4_profile(profile), window, send=pinned)

    assert outcome.success is True
    assert outcome.result == js_model
    assert send is pinned
    assert len(begin.calls) == 1
    assert len(fake.calls) == 1
    assert fake.calls[0]["approved_base_url"] == \
        protocol.k_approved_r4codes_base_url
    assert hashlib.sha256(
        fake.calls[0]["request_body"]).hexdigest() == begin.calls[0][2]
    assert fake.calls[0]["api_key"] == "sk-test-fake"
    assert key_calls == [tmp_path / "response-key"]


def test_r4_rejects_explicit_incomplete_or_invalid_message_status_once(
        monkeypatch, tmp_path):
    """r4 的缺失批准不扩展到显式 incomplete/in_progress/null。"""
    profile, window, _js_request = _annotation_fixture()
    pinned = _r4_pinned(tmp_path)
    for status, code in (("incomplete", protocol.k_err_incomplete),
                         ("in_progress", protocol.k_err_not_completed),
                         (None, protocol.k_err_invalid_envelope)):
        wire = _wire_from_model(
            _fixture_json("model-annotation.json"), message_status=status)
        fake, _key_calls = _install_pinned_transport(monkeypatch, wire)
        outcome, begin, _send = _run(
            _r4_profile(profile), window, send=pinned)
        assert outcome.code == code
        assert len(begin.calls) == 1
        assert len(fake.calls) == 1
        assert fake.calls[0]["approved_base_url"] == \
            protocol.k_approved_r4codes_base_url


def test_r4_rejects_noncompleted_top_level_envelope_once(
        monkeypatch, tmp_path):
    """r4 仍要求顶层 completed；顶层 incomplete 不进入结果校验。"""
    profile, window, _js_request = _annotation_fixture()
    wire = _wire_from_model(
        _fixture_json("model-annotation.json"),
        top_status="incomplete", message_status=_OMIT)
    fake, _key_calls = _install_pinned_transport(monkeypatch, wire)
    pinned = _r4_pinned(tmp_path)
    outcome, begin, _send = _run(
        _r4_profile(profile), window, send=pinned)

    assert outcome.code == protocol.k_err_incomplete
    assert len(begin.calls) == 1
    assert len(fake.calls) == 1
    assert fake.calls[0]["approved_base_url"] == \
        protocol.k_approved_r4codes_base_url


@pytest.mark.parametrize("str_profile_url,str_send_url", [
    (protocol.k_approved_r4codes_base_url, protocol.k_default_base_url),
    (protocol.k_default_base_url, protocol.k_approved_r4codes_base_url),
])
def test_mismatched_decoder_and_sender_bindings_never_begin_or_send(
        monkeypatch, tmp_path, str_profile_url, str_send_url):
    """decoder 与具体 pinned sender 端点不一致时在 begin-call 前拒绝。"""
    profile, window, _js_request = _annotation_fixture()
    profile = dataclasses.replace(profile, base_url=str_profile_url)
    fake, _key_calls = _install_pinned_transport(
        monkeypatch,
        _fixture_bytes("responses-annotation-json_schema-response.json"))
    pinned = executor.PinnedResponsesSend(
        base_url=str_send_url, key_file=tmp_path / "response-key")
    outcome, begin, _send = _run(profile, window, send=pinned)

    assert outcome.code == executor.k_code_invalid_input
    assert outcome.possibly_sent is False
    assert outcome.request_digest is None
    assert begin.calls == []
    assert fake.calls == []


def test_official_generic_seam_rejects_mismatched_declared_binding():
    """官方既有注入缝不接受自称 r4 绑定的普通 callable。"""
    profile, window, _js_request = _annotation_fixture()
    spoof = _spoof_send(_fixture_bytes(
        "responses-annotation-json_schema-response.json"))
    outcome, begin, _send = _run(profile, window, send=spoof)

    assert outcome.code == executor.k_code_invalid_input
    assert begin.calls == []
    assert spoof.calls == []


def test_r4_requires_concrete_pinned_sender_and_rejects_unsupported_url(
        monkeypatch, tmp_path):
    """r4 不接受裸/自报元数据 callable；非批准冻结根在 begin-call 前拒绝。"""
    profile, window, _js_request = _annotation_fixture()
    r4_profile = _r4_profile(profile)

    bare_send = _RecordSend(_fixture_bytes(
        "responses-annotation-json_schema-response.json"))
    outcome, begin, _send = _run(r4_profile, window, send=bare_send)
    assert outcome.code == executor.k_code_invalid_input
    assert begin.calls == [] and bare_send.calls == []

    spoof = _spoof_send(_fixture_bytes(
        "responses-annotation-json_schema-response.json"))
    outcome, begin, _send = _run(r4_profile, window, send=spoof)
    assert outcome.code == executor.k_code_invalid_input
    assert begin.calls == [] and spoof.calls == []

    bad_profile = dataclasses.replace(
        profile, base_url="https://api.r4.codes.evil.example/v1")
    fake, _key_calls = _install_pinned_transport(
        monkeypatch,
        _fixture_bytes("responses-annotation-json_schema-response.json"))
    pinned = _r4_pinned(tmp_path)
    outcome, begin, _send = _run(bad_profile, window, send=pinned)
    assert outcome.code == executor.k_code_invalid_input
    assert begin.calls == [] and fake.calls == []


def test_r4_invalid_segmentation_still_fails_without_fallback(
        monkeypatch, tmp_path):
    """r4 只放宽 message.status；QC 逐段覆盖校验仍严格失败。"""
    profile, prepared, js_context = _qc_prompt_setup()
    js_model = _qc_review_model(js_context, k_qc_event_id)
    js_model["items"] = []
    wire = _wire_from_model(js_model, message_status=_OMIT)
    fake, key_calls = _install_pinned_transport(monkeypatch, wire)
    pinned = _r4_pinned(tmp_path)
    outcome, begin, _send = _prepare_call(
        _r4_profile(profile), prepared, wire, send=pinned)

    assert outcome.success is False
    assert outcome.code == prompts.k_err_review_coverage
    assert outcome.possibly_sent is True
    assert len(begin.calls) == 1
    assert len(fake.calls) == 1
    assert fake.calls[0]["approved_base_url"] == \
        protocol.k_approved_r4codes_base_url
    assert key_calls == [tmp_path / "response-key"]


def test_pinned_sender_repr_hides_key_file():
    """凭据路径不进入 repr；类只暴露冻结根。"""
    pinned = executor.PinnedResponsesSend(
        base_url=protocol.k_approved_r4codes_base_url,
        key_file="/tmp/do-not-print-response-key")
    assert "/tmp/do-not-print-response-key" not in repr(pinned)
    assert protocol.k_approved_r4codes_base_url in repr(pinned)


@pytest.mark.parametrize("str_outcome,possibly_sent", [
    (transport.k_outcome_not_sent, False),
    (transport.k_outcome_unknown, True),
])
def test_pinned_sender_maps_transport_typed_error_once(
        monkeypatch, tmp_path, str_outcome, possibly_sent):
    """transport typed error 映射为 SendFailure，并按 outcome 保守标记。"""
    profile, window, _js_request = _annotation_fixture()
    fake, key_calls = _install_pinned_transport(
        monkeypatch, b"",
        send_exc=transport.ResponsesTransportError(
            transport.k_err_connect, "safe transport message",
            outcome=str_outcome))
    pinned = _r4_pinned(tmp_path)
    outcome, begin, _send = _run(
        _r4_profile(profile), window, send=pinned)

    assert outcome.code == transport.k_err_connect
    assert outcome.possibly_sent is possibly_sent
    assert len(begin.calls) == 1
    assert len(fake.calls) == 1
    assert fake.calls[0]["approved_base_url"] == \
        protocol.k_approved_r4codes_base_url
    assert key_calls == [tmp_path / "response-key"]
    assert "safe transport message" not in repr(outcome)


# ---------------------------------------------------------------------------
# 解析/校验失败：不重试、不泄正文/标签/证据
# ---------------------------------------------------------------------------

def test_model_refusal_is_failure_without_retry_or_raw_text():
    """模型拒答返回稳定 code，不自动重试，不回显拒答正文。"""
    profile, window, _js_request = _annotation_fixture()
    outcome, begin, send = _run(
        profile, window, send=_RecordSend(_refusal_wire()))

    assert outcome.success is False
    assert outcome.code == protocol.k_err_refused
    assert outcome.possibly_sent is True
    assert outcome.result is None
    assert len(begin.calls) == 1
    assert len(send.calls) == 1
    assert "secret-provider-refusal" not in repr(outcome)


def test_model_mismatch_is_failure_without_retry():
    """响应 model 与冻结 expected_response_model 不符即失败。"""
    profile, window, _js_request = _annotation_fixture()
    profile = dataclasses.replace(profile, expected_response_model="other-model")
    outcome, begin, send = _run(
        profile, window,
        send=_RecordSend(
            _fixture_bytes("responses-annotation-json_schema-response.json")))

    assert outcome.success is False
    assert outcome.code == protocol.k_err_model_mismatch
    assert outcome.possibly_sent is True
    assert len(begin.calls) == 1
    assert len(send.calls) == 1


def test_validator_failure_is_failure_without_retry_or_raw_values():
    """解析成功但窗口校验失败时整窗失败，不回显证据/标签值。"""
    profile, window, _js_request = _annotation_fixture()
    window = dataclasses.replace(window, allowed_evidence_ids=set())
    outcome, begin, send = _run(
        profile, window,
        send=_RecordSend(
            _fixture_bytes("responses-annotation-json_schema-response.json")))

    assert outcome.success is False
    assert outcome.code == validator.k_err_evidence
    assert outcome.possibly_sent is True
    assert outcome.result is None
    assert len(begin.calls) == 1
    assert len(send.calls) == 1
    assert "88888888888888888888888888888888" not in repr(outcome)


# ---------------------------------------------------------------------------
# Prepared Prompt 路径：annotation v1 / QC_SEGMENT_REVIEW v2
# ---------------------------------------------------------------------------

def test_prepared_annotation_prompt_path_success_exact_media_and_digest():
    """标注 Prompt 路径成功，请求精确使用 bundle 文本/Schema/证据 part。"""
    profile, prepared, js_context = _annotation_prompt_setup()
    js_model = copy.deepcopy(_fixture_json("model-annotation.json"))
    js_model["limitations"] = list(js_context.get("gaps", []))
    outcome, begin, send = _prepare_call(
        profile, prepared, _wire_from_model(js_model))

    assert outcome.success is True
    assert outcome.result == js_model
    assert outcome.model == profile.expected_response_model
    assert len(begin.calls) == 1
    assert len(send.calls) == 1
    assert begin.calls[0][0] == prepared.task_id
    assert begin.calls[0][1] == prepared.window_id
    assert begin.calls[0][3] == k_call_key
    assert outcome.request_digest == \
        hashlib.sha256(send.calls[0][1]).hexdigest()

    js_wire = json.loads(send.calls[0][1])
    assert js_wire["text"]["format"]["name"] == prompts.k_schema_name_annotation
    assert js_wire["text"]["format"]["schema"] == prepared.prompt.json_schema
    assert js_wire["instructions"] == prepared.prompt.instructions
    assert js_wire["stream"] is False
    assert js_wire["store"] is False
    assert "tools" not in js_wire
    lst_content = js_wire["input"][0]["content"]
    assert lst_content[0] == {
        "type": "input_text", "text": prepared.prompt.user_text}
    assert lst_content[1]["type"] == "input_image"
    assert lst_content[1]["image_url"].startswith(k_jpeg_prefix)
    assert lst_content[1]["detail"] == "low"


def test_prepared_annotation_prompt_path_without_approved_labels():
    """激活未批准任何预设标签：schema 不含 label_id，note-only 结果可通过。"""
    profile, prepared, js_context = _annotation_prompt_setup(allowed_labels={})
    js_model = copy.deepcopy(_fixture_json("model-annotation.json"))
    js_model["limitations"] = list(js_context.get("gaps", []))
    js_model["items"][0].pop("label_id", None)
    outcome, _begin, send = _prepare_call(
        profile, prepared, _wire_from_model(js_model))

    assert outcome.success is True
    assert outcome.result == js_model
    js_wire = json.loads(send.calls[0][1])
    js_item_props = js_wire["text"]["format"]["schema"]["properties"]["items"] \
        ["items"]["properties"]
    assert "label_id" not in js_item_props
    assert "note" in js_item_props


def test_prepared_annotation_without_labels_rejects_label_id():
    """空白名单下模型仍给出 label_id：按稳定标签错误码拒绝该结果。"""
    profile, prepared, js_context = _annotation_prompt_setup(allowed_labels={})
    js_model = copy.deepcopy(_fixture_json("model-annotation.json"))
    js_model["limitations"] = list(js_context.get("gaps", []))
    outcome, _begin, _send = _prepare_call(
        profile, prepared, _wire_from_model(js_model))

    assert outcome.success is False
    assert outcome.code == "ai_result_label"
    assert outcome.result is None


def test_prepared_annotation_all_empty_kind_sets_are_allowed():
    """两类集合都为空（interval/point 均为空）同样视为无预设标签。"""
    profile, prepared, js_context = _annotation_prompt_setup(
        allowed_labels={"interval": (), "point": ()})
    js_model = copy.deepcopy(_fixture_json("model-annotation.json"))
    js_model["limitations"] = list(js_context.get("gaps", []))
    js_model["items"][0].pop("label_id", None)
    outcome, _begin, _send = _prepare_call(
        profile, prepared, _wire_from_model(js_model))
    assert outcome.success is True


def test_prepared_annotation_two_evidence_binds_each_media_once_in_order():
    """frame+signal 严格按 bundle.evidence 顺序绑定，不混用裸序列。"""
    profile, prepared, js_context, str_frame_id, str_signal_id = \
        _annotation_two_evidence_setup()
    js_model = copy.deepcopy(_fixture_json("model-annotation.json"))
    js_model["limitations"] = list(js_context.get("gaps", []))
    js_model["items"][0]["evidence_ids"] = [str_signal_id, str_frame_id]
    outcome, _begin, send = _prepare_call(
        profile, prepared, _wire_from_model(js_model))

    assert outcome.success is True
    assert outcome.result == js_model
    lst_content = json.loads(send.calls[0][1])["input"][0]["content"]
    assert lst_content[0]["text"] == prepared.prompt.user_text
    assert len(lst_content) == 3
    assert lst_content[1] == {
        "type": "input_text", "text": "signal-state"}
    assert lst_content[2]["type"] == "input_image"
    assert lst_content[2]["image_url"].startswith(k_jpeg_prefix)


def test_prepared_qc_review_path_success_per_segment_and_media():
    """QC_ADVISORY 显式选择 QC_SEGMENT_REVIEW v2，输出逐 segment reviewed 结果。"""
    profile, prepared, js_context = _qc_prompt_setup()
    js_model = _qc_review_model(js_context, k_qc_event_id)
    outcome, begin, send = _prepare_call(
        profile, prepared, _wire_from_model(js_model))

    assert outcome.success is True
    assert outcome.result == js_model
    assert outcome.result["task_kind"] == prompts.k_task_qc_review
    assert outcome.result["schema_version"] == \
        prompts.k_schema_version_qc_review
    assert outcome.result["items"][0]["event_id"] == k_qc_event_id
    assert len(begin.calls) == 1
    assert len(send.calls) == 1
    assert outcome.request_digest == \
        hashlib.sha256(send.calls[0][1]).hexdigest()

    js_wire = json.loads(send.calls[0][1])
    assert js_wire["text"]["format"]["name"] == \
        prompts.k_schema_name_qc_review
    assert js_wire["text"]["format"]["schema"] == prepared.prompt.json_schema
    assert js_wire["instructions"] == prepared.prompt.instructions
    lst_content = js_wire["input"][0]["content"]
    assert lst_content[0] == {
        "type": "input_text", "text": prepared.prompt.user_text}
    assert lst_content[1]["type"] == "input_image"
    assert lst_content[1]["image_url"].startswith(k_jpeg_prefix)


# ---------------------------------------------------------------------------
# Prepared Prompt 路径：显式 task/kind 映射与无 fallback
# ---------------------------------------------------------------------------

def test_prepared_qc_advisory_requires_chosen_qc_review_prompt():
    """QC_ADVISORY 任务配 annotation Prompt 直接失败，不猜/不降级。"""
    profile, prepared, _js_context = _annotation_prompt_setup()
    bad = dataclasses.replace(prepared, task_kind=validator.k_task_qc)
    outcome, begin, send = _prepare_call(profile, bad, b"")

    assert outcome.code == executor.k_code_prompt_task_mismatch
    assert outcome.possibly_sent is False
    assert outcome.request_digest is None
    assert begin.calls == []
    assert send.calls == []


def test_prepared_annotation_task_rejects_qc_review_prompt():
    """ANNOTATION_CANDIDATE 任务配 QC review Prompt 直接失败。"""
    profile, prepared, _js_context = _qc_prompt_setup()
    bad = dataclasses.replace(prepared, task_kind=validator.k_task_annotation)
    outcome, begin, send = _prepare_call(profile, bad, b"")

    assert outcome.code == executor.k_code_prompt_task_mismatch
    assert outcome.possibly_sent is False
    assert begin.calls == []
    assert send.calls == []


def test_prepared_old_qc_prompt_is_not_a_fallback():
    """QC_ADVISORY 任务配旧 QC_ADVISORY Prompt 不映射到 v2，直接失败。"""
    profile, prepared, _js_context = _qc_prompt_setup()
    old_prompt = dataclasses.replace(
        prepared.prompt, task_kind=validator.k_task_qc)
    bad = dataclasses.replace(prepared, prompt=old_prompt)
    outcome, begin, send = _prepare_call(profile, bad, b"")

    assert outcome.code == executor.k_code_prompt_task_mismatch
    assert outcome.possibly_sent is False
    assert begin.calls == []
    assert send.calls == []


def test_prepared_qc_requires_actual_fixed_event_ids():
    """expected_event_ids 与 Prompt Schema 冻结 segment 不一致时拒绝。"""
    profile, prepared, _js_context = _qc_prompt_setup()
    bad = dataclasses.replace(
        prepared, expected_event_ids={"b" * 32})
    outcome, begin, send = _prepare_call(profile, bad, b"")

    assert outcome.code == executor.k_code_invalid_input
    assert outcome.possibly_sent is False
    assert outcome.request_digest is None
    assert begin.calls == []
    assert send.calls == []


# ---------------------------------------------------------------------------
# Prepared Prompt 路径：严格 media/id 绑定
# ---------------------------------------------------------------------------

def test_prepared_media_binding_rejects_wrong_order():
    """两个 evidence 的 part 顺序必须与 bundle.evidence 一致。"""
    profile, prepared, _js_context, _frame_id, _signal_id = \
        _annotation_two_evidence_setup()
    bad = dataclasses.replace(
        prepared,
        evidence_parts=[prepared.evidence_parts[1],
                        prepared.evidence_parts[0]])
    outcome, begin, send = _prepare_call(profile, bad, b"")

    assert outcome.code == prompts.k_err_wire_evidence
    assert outcome.possibly_sent is False
    assert outcome.request_digest is None
    assert begin.calls == []
    assert send.calls == []


def test_prepared_media_binding_rejects_id_modality_type_and_missing():
    """证据 ID/modality/实际 part 类型/缺失都必须在发送前拒绝。"""
    profile, prepared, _js_context = _annotation_prompt_setup()
    str_evidence_id = prepared.evidence_parts[0].evidence_id
    image_part = prepared.evidence_parts[0].content
    lst_bad_parts = [
        [prompts.EvidencePart("f" * 32, "frame", image_part)],
        [prompts.EvidencePart(str_evidence_id, "signal", image_part)],
        [prompts.EvidencePart(
            str_evidence_id, "frame", protocol.InputText("not-frame"))],
        [],
    ]
    for lst_bad in lst_bad_parts:
        bad = dataclasses.replace(prepared, evidence_parts=lst_bad)
        outcome, begin, send = _prepare_call(profile, bad, b"")
        assert outcome.code == prompts.k_err_wire_evidence
        assert outcome.possibly_sent is False
        assert outcome.request_digest is None
        assert begin.calls == []
        assert send.calls == []


# ---------------------------------------------------------------------------
# Prepared Prompt 路径：冻结 arms/labels/evidence 与无 fallback
# ---------------------------------------------------------------------------

def test_prepared_annotation_uses_frozen_arms():
    """标注 postvalidation 使用 PromptBundle 冻结的 allowed_arms。"""
    profile, prepared, js_context = _annotation_prompt_setup(
        allowed_arms=("left",))
    js_model = copy.deepcopy(_fixture_json("model-annotation.json"))
    js_model["limitations"] = list(js_context.get("gaps", []))
    js_model["items"][0]["attrs"]["arm"] = "right"
    outcome, begin, send = _prepare_call(
        profile, prepared, _wire_from_model(js_model))

    assert outcome.success is False
    assert outcome.code == prompts.k_err_review_arm
    assert outcome.possibly_sent is True
    assert outcome.result is None
    assert len(begin.calls) == 1
    assert len(send.calls) == 1


def test_prepared_annotation_uses_frozen_label_kinds():
    """标注 postvalidation 按 kind 使用同一 frozen allowed_labels。"""
    js_context, _js_request = _fixture_context(
        "responses-annotation-json_schema-request.json")
    str_label_id = js_context["labels"][0]["label_id"]
    profile, prepared, js_context = _annotation_prompt_setup(
        allowed_labels={"interval": {str_label_id}, "point": set()})
    js_model = copy.deepcopy(_fixture_json("model-annotation.json"))
    js_model["limitations"] = list(js_context.get("gaps", []))
    js_model["items"][0]["kind"] = "point"
    js_model["items"][0]["start_us"] = 1_500_000
    js_model["items"][0]["end_us"] = 1_500_000
    outcome, begin, send = _prepare_call(
        profile, prepared, _wire_from_model(js_model))

    assert outcome.success is False
    assert outcome.code == validator.k_err_label
    assert outcome.possibly_sent is True
    assert len(begin.calls) == 1
    assert len(send.calls) == 1


def test_prepared_annotation_uses_frozen_evidence_ids():
    """标注 postvalidation 使用 PromptBundle 清单内的 evidence ID。"""
    profile, prepared, js_context = _annotation_prompt_setup()
    js_model = copy.deepcopy(_fixture_json("model-annotation.json"))
    js_model["limitations"] = list(js_context.get("gaps", []))
    js_model["items"][0]["evidence_ids"] = ["f" * 32]
    outcome, begin, send = _prepare_call(
        profile, prepared, _wire_from_model(js_model))

    assert outcome.success is False
    assert outcome.code == validator.k_err_evidence
    assert outcome.possibly_sent is True
    assert len(begin.calls) == 1
    assert len(send.calls) == 1


def test_prepared_qc_review_requires_exact_segment_coverage():
    """QC reviewed 结果必须逐 segment 精确覆盖；缺项不 fallback。"""
    profile, prepared, js_context = _qc_prompt_setup()
    js_model = _qc_review_model(js_context, k_qc_event_id)
    js_model["items"] = []
    outcome, begin, send = _prepare_call(
        profile, prepared, _wire_from_model(js_model))

    assert outcome.success is False
    assert outcome.code == prompts.k_err_review_coverage
    assert outcome.possibly_sent is True
    assert outcome.result is None
    assert len(begin.calls) == 1
    assert len(send.calls) == 1


def test_prepared_qc_invalid_status_does_not_fallback():
    """QC reviewed 非法 status 只失败一次，不改用旧 QC validator。"""
    profile, prepared, js_context = _qc_prompt_setup()
    js_model = _qc_review_model(
        js_context, k_qc_event_id, status="BOGUS")
    outcome, begin, send = _prepare_call(
        profile, prepared, _wire_from_model(js_model))

    assert outcome.success is False
    assert outcome.code == prompts.k_err_review_status
    assert outcome.possibly_sent is True
    assert len(begin.calls) == 1
    assert len(send.calls) == 1


@pytest.mark.parametrize("fn_setup", [
    _annotation_prompt_setup,
    _qc_prompt_setup,
])
def test_prepared_refusal_does_not_fallback_or_resend(fn_setup):
    """两条 prepared 路径遇模型拒答都只失败一次，不重发/不换校验器。"""
    profile, prepared = fn_setup()[:2]
    outcome, begin, send = _prepare_call(
        profile, prepared, _refusal_wire())

    assert outcome.success is False
    assert outcome.code == protocol.k_err_refused
    assert outcome.possibly_sent is True
    assert outcome.result is None
    assert len(begin.calls) == 1
    assert len(send.calls) == 1


def test_prepared_payload_limit_is_bounded_before_begin_call():
    """FrozenPromptProfile 的较小 payload 上限在 begin-call 前生效。"""
    profile, prepared, _js_context = _annotation_prompt_setup()
    profile = dataclasses.replace(profile, max_payload_bytes=16)
    outcome, begin, send = _prepare_call(profile, prepared, b"")

    assert outcome.code == protocol.k_err_capacity_exceeded
    assert outcome.possibly_sent is False
    assert outcome.request_digest is None
    assert begin.calls == []
    assert send.calls == []


# ---------------------------------------------------------------------------
# Chat Completions prepared 路径：显式协议、同源 pinned sender、无回退
# ---------------------------------------------------------------------------

def test_chat_prepared_annotation_prompt_json_success(
        monkeypatch, tmp_path):
    """Chat 标注成功：prompt_json 默认、exact wire、一次 begin/send。"""
    profile, prepared, js_context = _annotation_prompt_setup()
    js_model = copy.deepcopy(_fixture_json("model-annotation.json"))
    js_model["limitations"] = list(js_context.get("gaps", []))
    wire = _chat_wire_from_model(js_model)
    fake, key_calls = _install_pinned_chat_transport(monkeypatch, wire)
    pinned = _chat_pinned(tmp_path)
    outcome = executor.execute_prepared_chat_window(
        profile=_chat_profile(profile), prepared=prepared,
        begin_call=_RecordBegin(), send=pinned, call_key=k_call_key)

    assert outcome.success is True
    assert outcome.result == js_model
    assert len(fake.calls) == 1
    call = fake.calls[0]
    assert call["approved_base_url"] == \
        protocol.k_approved_r4codes_base_url
    assert call["api_key"] == "sk-test-fake"
    assert key_calls == [tmp_path / "chat-response-key"]
    js_wire = json.loads(call["request_body"])
    assert list(js_wire.keys()) == [
        "model", "stream", "store", "messages", "max_tokens"]
    assert js_wire["max_tokens"] == 4096
    assert "max_completion_tokens" not in js_wire
    assert "response_format" not in js_wire
    str_expected_instructions = prompts.build_prompt_json_instructions(
        prepared.prompt.instructions, prepared.prompt.json_schema)
    assert js_wire["messages"][0] == {
        "role": "system", "content": str_expected_instructions}
    str_schema_json = json.dumps(
        prepared.prompt.json_schema, ensure_ascii=False, sort_keys=True,
        separators=(",", ":"))
    assert str_schema_json in js_wire["messages"][0]["content"]
    lst_content = js_wire["messages"][1]["content"]
    assert lst_content[0] == {
        "type": "text", "text": prepared.prompt.user_text}
    assert lst_content[1]["type"] == "image_url"
    assert lst_content[1]["image_url"]["detail"] == "auto"
    assert outcome.request_digest == hashlib.sha256(
        call["request_body"]).hexdigest()


def test_chat_prepared_qc_success_and_invalid_segmentation(
        monkeypatch, tmp_path):
    """Chat 逐 segment QC 成功；语义覆盖失败仍只发送一次且无结果。"""
    profile, prepared, js_context = _qc_prompt_setup()
    js_model = _qc_review_model(js_context, k_qc_event_id)

    fake, _key_calls = _install_pinned_chat_transport(
        monkeypatch, _chat_wire_from_model(js_model))
    pinned = _chat_pinned(tmp_path)
    outcome = executor.execute_prepared_chat_window(
        profile=_chat_profile(profile), prepared=prepared,
        begin_call=_RecordBegin(), send=pinned, call_key=k_call_key)
    assert outcome.success is True
    assert outcome.result == js_model
    assert len(fake.calls) == 1

    bad_model = _qc_review_model(js_context, k_qc_event_id)
    bad_model["items"] = []
    fake_bad, _key_calls = _install_pinned_chat_transport(
        monkeypatch, _chat_wire_from_model(bad_model))
    outcome_bad = executor.execute_prepared_window(
        profile=_chat_profile(profile), prepared=prepared,
        begin_call=_RecordBegin(), send=_chat_pinned(tmp_path),
        call_key=k_call_key)
    assert outcome_bad.success is False
    assert outcome_bad.code == prompts.k_err_review_coverage
    assert len(fake_bad.calls) == 1
    assert outcome_bad.result is None


@pytest.mark.parametrize("js_overrides,str_content,str_code", [
    ({"finish_reason": "length"}, None, protocol.k_err_incomplete),
    ({"finish_reason": "content_filter"}, None, protocol.k_err_refused),
    ({"finish_reason": "tool_calls"}, None,
     protocol.k_err_unsupported_output),
    ({}, "not-json", protocol.k_err_invalid_json),
])
def test_chat_prepared_rejects_non_stop_or_bad_content_once(
        monkeypatch, tmp_path, js_overrides, str_content, str_code):
    profile, prepared, _js_context = _annotation_prompt_setup()
    wire = _chat_wire_from_model(
        _fixture_json("model-annotation.json"),
        str_content=str_content, **js_overrides)
    fake, _key_calls = _install_pinned_chat_transport(monkeypatch, wire)
    begin = _RecordBegin()
    outcome = executor.execute_prepared_chat_window(
        profile=_chat_profile(profile), prepared=prepared,
        begin_call=begin, send=_chat_pinned(tmp_path), call_key=k_call_key)

    assert outcome.success is False
    assert outcome.code == str_code
    assert outcome.result is None
    assert len(begin.calls) == 1
    assert len(fake.calls) == 1


def test_chat_prepared_invalid_schema_result_fails_without_fallback(
        monkeypatch, tmp_path):
    """Chat content 是 JSON object 但不符合窗口 Schema 时仍整窗失败。"""
    profile, prepared, _js_context = _annotation_prompt_setup()
    fake, _key_calls = _install_pinned_chat_transport(
        monkeypatch, _chat_wire_from_model({"schema_version": 1}))
    outcome = executor.execute_prepared_chat_window(
        profile=_chat_profile(profile), prepared=prepared,
        begin_call=_RecordBegin(), send=_chat_pinned(tmp_path),
        call_key=k_call_key)

    assert outcome.success is False
    assert outcome.code in {
        validator.k_err_invalid_result, validator.k_err_identity}
    assert outcome.result is None
    assert len(fake.calls) == 1


@pytest.mark.parametrize("str_mode", [
    chat_protocol.k_output_mode_json_object,
    chat_protocol.k_output_mode_json_schema,
])
def test_chat_explicit_output_modes_are_serialized(
        monkeypatch, tmp_path, str_mode):
    profile, prepared, js_context = _annotation_prompt_setup()
    js_model = copy.deepcopy(_fixture_json("model-annotation.json"))
    js_model["limitations"] = list(js_context.get("gaps", []))
    fake, _key_calls = _install_pinned_chat_transport(
        monkeypatch, _chat_wire_from_model(js_model))
    outcome = executor.execute_prepared_chat_window(
        profile=_chat_profile(profile, output_mode=str_mode),
        prepared=prepared, begin_call=_RecordBegin(),
        send=_chat_pinned(tmp_path), call_key=k_call_key)

    assert outcome.success is True
    js_wire = json.loads(fake.calls[0]["request_body"])
    if str_mode == chat_protocol.k_output_mode_json_object:
        assert js_wire["response_format"] == {"type": "json_object"}
    else:
        assert js_wire["response_format"] == {
            "type": "json_schema",
            "json_schema": {
                "name": prepared.prompt.schema_name,
                "strict": True,
                "schema": prepared.prompt.json_schema,
            },
        }


def test_chat_cross_protocol_binding_mismatch_never_begins_or_sends(
        tmp_path):
    """Chat/Responses 冻结协议与具体 sender 类型/绑定不一致时零调用。"""
    profile, prepared, _js_context = _annotation_prompt_setup()

    responses_pinned = executor.PinnedResponsesSend(
        base_url=protocol.k_approved_r4codes_base_url,
        key_file=tmp_path / "responses-key")
    begin = _RecordBegin()
    outcome = executor.execute_prepared_chat_window(
        profile=_chat_profile(profile), prepared=prepared,
        begin_call=begin, send=responses_pinned, call_key=k_call_key)
    assert outcome.code == executor.k_code_invalid_input
    assert begin.calls == []

    generic = _RecordSend(b"")
    begin = _RecordBegin()
    outcome = executor.execute_prepared_chat_window(
        profile=_chat_profile(profile), prepared=prepared,
        begin_call=begin, send=generic, call_key=k_call_key)
    assert outcome.code == executor.k_code_invalid_input
    assert begin.calls == []
    assert generic.calls == []

    chat_pinned = _chat_pinned(tmp_path)
    begin = _RecordBegin()
    outcome = executor.execute_prepared_window(
        profile=profile, prepared=prepared,
        begin_call=begin, send=chat_pinned, call_key=k_call_key)
    assert outcome.code == executor.k_code_invalid_input
    assert begin.calls == []

    # 官方 Responses 也不能把具体 Chat sender 当作通用注入缝。
    chat_pinned_official = _chat_pinned(
        tmp_path, base_url=protocol.k_default_base_url)
    begin = _RecordBegin()
    outcome = executor.execute_prepared_window(
        profile=profile, prepared=prepared,
        begin_call=begin, send=chat_pinned_official, call_key=k_call_key)
    assert outcome.code == executor.k_code_invalid_input
    assert begin.calls == []

    begin = _RecordBegin()
    outcome = executor.execute_prepared_chat_window(
        profile=profile, prepared=prepared,
        begin_call=begin, send=chat_pinned, call_key=k_call_key)
    assert outcome.code == executor.k_code_invalid_input
    assert begin.calls == []


def test_chat_legacy_execute_window_success(monkeypatch, tmp_path):
    """旧 §8 parts 路径也可显式选择 Chat，不自动回退 Responses。"""
    profile, window, _js_request = _annotation_fixture()
    js_model = _fixture_json("model-annotation.json")
    fake, _key_calls = _install_pinned_chat_transport(
        monkeypatch, _chat_wire_from_model(js_model))
    outcome, begin, _send = _run(
        _chat_profile(profile), window, send=_chat_pinned(tmp_path))

    assert outcome.success is True
    assert outcome.result == js_model
    assert len(begin.calls) == 1
    assert len(fake.calls) == 1
    js_wire = json.loads(fake.calls[0]["request_body"])
    str_expected_instructions = prompts.build_prompt_json_instructions(
        profile.instructions, profile.json_schema)
    assert js_wire["messages"][0]["content"] == str_expected_instructions
    assert js_wire["messages"][1]["content"][0]["type"] == "text"
    assert js_wire["messages"][1]["content"][1]["type"] == "image_url"


def test_pinned_chat_sender_repr_and_typed_error(
        monkeypatch, tmp_path):
    pinned = executor.PinnedChatCompletionsSend(
        base_url=protocol.k_approved_r4codes_base_url,
        key_file="/tmp/do-not-print-chat-key")
    assert "/tmp/do-not-print-chat-key" not in repr(pinned)

    profile, prepared, _js_context = _annotation_prompt_setup()
    fake, _key_calls = _install_pinned_chat_transport(
        monkeypatch, b"",
        send_exc=transport.ResponsesTransportError(
            transport.k_err_connect, "safe chat message",
            outcome=transport.k_outcome_unknown))
    outcome = executor.execute_prepared_chat_window(
        profile=_chat_profile(profile), prepared=prepared,
        begin_call=_RecordBegin(), send=_chat_pinned(tmp_path),
        call_key=k_call_key)
    assert outcome.code == transport.k_err_connect
    assert outcome.possibly_sent is True
    assert len(fake.calls) == 1
    assert "safe chat message" not in repr(outcome)


def test_chat_r4_wire_uses_max_tokens_and_unknown_field_fails_before_send(
        monkeypatch, tmp_path):
    """R4 默认 token 字段是 max_tokens；未知字段不 begin/send。"""
    profile, prepared, _js_context = _annotation_prompt_setup()
    r4_profile = _chat_profile(profile)
    assert r4_profile.chat_token_field == "max_tokens"

    js_model = _fixture_json("model-annotation.json")
    js_model["limitations"] = list(_js_context.get("gaps", []))
    fake, _key_calls = _install_pinned_chat_transport(
        monkeypatch, _chat_wire_from_model(js_model))
    outcome = executor.execute_prepared_chat_window(
        profile=r4_profile, prepared=prepared,
        begin_call=_RecordBegin(), send=_chat_pinned(tmp_path),
        call_key=k_call_key)
    assert outcome.success is True
    js_wire = json.loads(fake.calls[0]["request_body"])
    assert js_wire["max_tokens"] == r4_profile.max_output_tokens
    assert "max_completion_tokens" not in js_wire

    bad_profile = dataclasses.replace(
        r4_profile, chat_token_field="max_new_tokens")
    fake_bad, _key_calls = _install_pinned_chat_transport(
        monkeypatch, _chat_wire_from_model(js_model))
    begin = _RecordBegin()
    outcome_bad = executor.execute_prepared_chat_window(
        profile=bad_profile, prepared=prepared,
        begin_call=begin, send=_chat_pinned(tmp_path),
        call_key=k_call_key)
    assert outcome_bad.success is False
    assert outcome_bad.code == protocol.k_err_invalid_request
    assert outcome_bad.possibly_sent is False
    assert begin.calls == []
    assert fake_bad.calls == []


def test_responses_prompt_json_embeds_schema_and_omits_text_format():
    """Responses 默认 json_schema 不变；显式 prompt_json 把 Schema 放进指令。"""
    profile, prepared, js_context = _annotation_prompt_setup()
    js_model = copy.deepcopy(_fixture_json("model-annotation.json"))
    js_model["limitations"] = list(js_context.get("gaps", []))
    wire = _wire_from_model(js_model)

    outcome_default, _begin, send_default = _prepare_call(
        profile, prepared, wire, send=_RecordSend(wire))
    assert outcome_default.success is True
    js_default = json.loads(send_default.calls[0][1])
    assert js_default["text"]["format"]["schema"] == \
        prepared.prompt.json_schema
    assert js_default["instructions"] == prepared.prompt.instructions

    pj_profile = dataclasses.replace(
        profile, output_mode=protocol.k_output_mode_prompt_json)
    outcome_pj, _begin, send_pj = _prepare_call(
        pj_profile, prepared, wire, send=_RecordSend(wire))
    assert outcome_pj.success is True
    js_pj = json.loads(send_pj.calls[0][1])
    assert "text" not in js_pj
    str_expected = prompts.build_prompt_json_instructions(
        prepared.prompt.instructions, prepared.prompt.json_schema)
    assert js_pj["instructions"] == str_expected
    str_schema_json = json.dumps(
        prepared.prompt.json_schema, ensure_ascii=False, sort_keys=True,
        separators=(",", ":"))
    assert str_schema_json in js_pj["instructions"]
    assert js_pj["input"] == js_default["input"]


def test_chat_json_object_prompt_contains_schema(monkeypatch, tmp_path):
    """Chat json_object 仍把任务 Schema 放进可信 system instructions。"""
    profile, prepared, js_context = _annotation_prompt_setup()
    js_model = copy.deepcopy(_fixture_json("model-annotation.json"))
    js_model["limitations"] = list(js_context.get("gaps", []))
    fake, _key_calls = _install_pinned_chat_transport(
        monkeypatch, _chat_wire_from_model(js_model))
    outcome = executor.execute_prepared_chat_window(
        profile=_chat_profile(
            profile, output_mode=chat_protocol.k_output_mode_json_object),
        prepared=prepared, begin_call=_RecordBegin(),
        send=_chat_pinned(tmp_path), call_key=k_call_key)

    assert outcome.success is True
    js_wire = json.loads(fake.calls[0]["request_body"])
    assert js_wire["response_format"] == {"type": "json_object"}
    str_expected = prompts.build_prompt_json_instructions(
        prepared.prompt.instructions, prepared.prompt.json_schema)
    assert js_wire["messages"][0]["content"] == str_expected
    str_schema_json = json.dumps(
        prepared.prompt.json_schema, ensure_ascii=False, sort_keys=True,
        separators=(",", ":"))
    assert str_schema_json in js_wire["messages"][0]["content"]


def test_responses_unsupported_output_mode_fails_before_begin_and_send():
    profile, prepared, _js_context = _annotation_prompt_setup()
    bad_profile = dataclasses.replace(profile, output_mode="json_object")
    begin = _RecordBegin()
    send = _RecordSend(b"")
    outcome = executor.execute_prepared_window(
        profile=bad_profile, prepared=prepared, begin_call=begin,
        send=send, call_key=k_call_key)

    assert outcome.success is False
    assert outcome.code == executor.k_code_invalid_input
    assert outcome.possibly_sent is False
    assert begin.calls == []
    assert send.calls == []


def test_chat_unsupported_output_mode_fails_before_begin_and_send(
        monkeypatch, tmp_path):
    profile, prepared, _js_context = _annotation_prompt_setup()
    bad_profile = _chat_profile(profile, output_mode="auto")
    fake, _key_calls = _install_pinned_chat_transport(monkeypatch, b"")
    begin = _RecordBegin()
    outcome = executor.execute_prepared_chat_window(
        profile=bad_profile, prepared=prepared, begin_call=begin,
        send=_chat_pinned(tmp_path), call_key=k_call_key)

    assert outcome.success is False
    assert outcome.code == executor.k_code_invalid_input
    assert outcome.possibly_sent is False
    assert begin.calls == []
    assert fake.calls == []


def test_build_prepared_request_body_digest_matches_sent_bytes(
        monkeypatch, tmp_path):
    """公开 builder 与实际 prepared send 字节、摘要逐字节一致。"""
    profile, prepared, js_context = _annotation_prompt_setup()
    js_model = copy.deepcopy(_fixture_json("model-annotation.json"))
    js_model["limitations"] = list(js_context.get("gaps", []))

    responses_profile = dataclasses.replace(
        profile, output_mode=protocol.k_output_mode_prompt_json)
    b_responses = executor.build_prepared_request_body(
        responses_profile, prepared)
    assert b_responses == executor.build_prepared_request_body(
        responses_profile, prepared)
    outcome_r, _begin, send_r = _prepare_call(
        responses_profile, prepared, _wire_from_model(js_model),
        send=_RecordSend(_wire_from_model(js_model)))
    assert outcome_r.success is True
    assert send_r.calls[0][1] == b_responses
    assert outcome_r.request_digest == hashlib.sha256(b_responses).hexdigest()

    chat_profile = _chat_profile(profile)
    b_chat = executor.build_prepared_request_body(chat_profile, prepared)
    assert b_chat == executor.build_prepared_request_body(
        chat_profile, prepared)
    fake, _key_calls = _install_pinned_chat_transport(
        monkeypatch, _chat_wire_from_model(js_model))
    outcome_c = executor.execute_prepared_chat_window(
        profile=chat_profile, prepared=prepared,
        begin_call=_RecordBegin(), send=_chat_pinned(tmp_path),
        call_key=k_call_key)
    assert outcome_c.success is True
    assert fake.calls[0]["request_body"] == b_chat
    assert outcome_c.request_digest == hashlib.sha256(b_chat).hexdigest()


def test_legacy_responses_prompt_json_and_unsupported_mode():
    """旧 FrozenProfile 默认仍 json_schema；prompt_json 显式支持，json_object 拒绝。"""
    profile, window, _js_request = _annotation_fixture()
    wire = _fixture_bytes("responses-annotation-json_schema-response.json")

    pj_profile = dataclasses.replace(
        profile, output_mode=protocol.k_output_mode_prompt_json)
    outcome, _begin, send = _run(
        pj_profile, window, send=_RecordSend(wire))
    assert outcome.success is True
    js_wire = json.loads(send.calls[0][1])
    assert "text" not in js_wire
    assert js_wire["instructions"] == prompts.build_prompt_json_instructions(
        profile.instructions, profile.json_schema)

    bad_profile = dataclasses.replace(profile, output_mode="json_object")
    begin = _RecordBegin()
    bad_send = _RecordSend(wire)
    outcome_bad = executor.execute_window(
        profile=bad_profile, window=window, begin_call=begin,
        send=bad_send, call_key=k_call_key)
    assert outcome_bad.code == executor.k_code_invalid_input
    assert outcome_bad.possibly_sent is False
    assert begin.calls == []
    assert bad_send.calls == []
