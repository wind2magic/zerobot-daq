"""Chat Completions 纯协议测试：wire 模式、严格 envelope/content 解析。

全部使用内存字节，不联网、不读密钥。
"""

from __future__ import annotations

import json
import sys
from pathlib import Path

import pytest

k_repo_root = Path(__file__).resolve().parents[2]
for str_path in (str(k_repo_root / "python"), str(k_repo_root / "worker")):
    if str_path not in sys.path:
        sys.path.insert(0, str_path)

from sp_worker import ai_chat_completions_protocol as chat
from sp_worker import ai_prompts as prompts
from sp_worker import ai_responses_protocol as protocol

k_model = "example-vision-fixed-001"
k_evidence = "8" * 32
k_signal = "2" * 32
k_jpeg = b"\xff\xd8\xff\xd9"


def _bundle(*, evidence=None, schema=None) -> prompts.PromptBundle:
    if evidence is None:
        evidence = (prompts.EvidenceDescriptor(
            k_evidence, "frame", 500_000, "camera:front/frame:1", 1, "e1"),)
    if schema is None:
        schema = {"type": "object", "properties": {}}
    return prompts.PromptBundle(
        task_kind="ANNOTATION_CANDIDATE",
        schema_name="ai_annotation_v1",
        schema_version=1,
        instructions="system instructions",
        user_text="user context",
        json_schema=schema,
        evidence=tuple(evidence),
        allowed_arms=("left", "right", "both"),
    )


def _frame_part() -> prompts.EvidencePart:
    return prompts.EvidencePart(
        k_evidence, "frame", protocol.InputImage(k_jpeg))


def _envelope(str_content: str, *, model: str = k_model,
              finish_reason: str = "stop", **overrides) -> bytes:
    js = {
        "id": "chatcmpl-fake",
        "object": "chat.completion",
        "created": 1,
        "model": model,
        "choices": [{
            "index": 0,
            "message": {"role": "assistant", "content": str_content},
            "finish_reason": finish_reason,
        }],
    }
    js.update(overrides)
    return json.dumps(js, ensure_ascii=False).encode("utf-8")


def _code(b_raw: bytes, **kwargs) -> str:
    with pytest.raises(protocol.ResponsesProtocolError) as exc:
        chat.parse_chat_completions_response(b_raw, **kwargs)
    return exc.value.code


def test_prompt_json_wire_is_exact_and_omits_response_format():
    b_body = chat.build_chat_completions_request(
        _bundle(), model=k_model, evidence_parts=[_frame_part()])
    js = json.loads(b_body)

    assert list(js.keys()) == [
        "model", "stream", "store", "messages", "max_tokens"]
    assert js["model"] == k_model
    assert js["stream"] is False
    assert js["store"] is False
    assert js["max_tokens"] == 4096
    assert "max_completion_tokens" not in js
    assert "response_format" not in js
    assert js["messages"][0] == {
        "role": "system",
        "content": prompts.build_prompt_json_instructions(
            "system instructions", _bundle().json_schema),
    }
    assert '"type":"object"' in js["messages"][0]["content"]
    lst_content = js["messages"][1]["content"]
    assert lst_content[0] == {"type": "text", "text": "user context"}
    assert lst_content[1]["type"] == "image_url"
    assert lst_content[1]["image_url"]["detail"] == "auto"
    assert lst_content[1]["image_url"]["url"].startswith(
        "data:image/jpeg;base64,")


def test_reasoning_effort_is_opt_in_and_exact():
    js_default = json.loads(chat.build_chat_completions_request(
        _bundle(), model=k_model, evidence_parts=[_frame_part()]))
    assert "reasoning_effort" not in js_default

    js_high = json.loads(chat.build_chat_completions_request(
        _bundle(), model=k_model, evidence_parts=[_frame_part()],
        reasoning_effort="high"))
    assert js_high["reasoning_effort"] == "high"

    for bad in ("default", "minimal", "", 1):
        with pytest.raises(protocol.ResponsesProtocolError) as exc:
            chat.build_chat_completions_request(
                _bundle(), model=k_model, evidence_parts=[_frame_part()],
                reasoning_effort=bad)
        assert exc.value.code == protocol.k_err_invalid_request


def test_explicit_token_field_and_unknown_field_are_not_auto_fixed():
    b_alias = chat.build_chat_completions_request(
        _bundle(), model=k_model, evidence_parts=[_frame_part()],
        token_field=chat.k_token_field_max_completion_tokens)
    js_alias = json.loads(b_alias)
    assert js_alias["max_completion_tokens"] == 4096
    assert "max_tokens" not in js_alias

    with pytest.raises(protocol.ResponsesProtocolError) as exc:
        chat.build_chat_completions_request(
            _bundle(), model=k_model, evidence_parts=[_frame_part()],
            token_field="max_new_tokens")
    assert exc.value.code == protocol.k_err_invalid_request


def test_explicit_json_object_and_json_schema_modes():
    b_object = chat.build_chat_completions_request(
        _bundle(), model=k_model, evidence_parts=[_frame_part()],
        output_mode=chat.k_output_mode_json_object)
    assert json.loads(b_object)["response_format"] == {
        "type": "json_object"}

    schema = {"type": "object", "properties": {"a": {"type": "string"}}}
    b_schema = chat.build_chat_completions_request(
        _bundle(schema=schema), model=k_model,
        evidence_parts=[_frame_part()],
        output_mode=chat.k_output_mode_json_schema)
    assert json.loads(b_schema)["response_format"] == {
        "type": "json_schema",
        "json_schema": {
            "name": "ai_annotation_v1", "strict": True, "schema": schema,
        },
    }


def test_signal_evidence_maps_to_text_part_in_manifest_order():
    evidence = (
        prompts.EvidenceDescriptor(
            k_signal, "signal", None, None, 1, "e1"),
        prompts.EvidenceDescriptor(
            k_evidence, "frame", 500_000, "camera:front/frame:1", 2, "e2"),
    )
    parts = [
        prompts.EvidencePart(k_signal, "signal",
                             protocol.InputText("signal-state")),
        _frame_part(),
    ]
    js = json.loads(chat.build_chat_completions_request(
        _bundle(evidence=evidence), model=k_model, evidence_parts=parts))
    lst_content = js["messages"][1]["content"]
    assert lst_content[1] == {"type": "text", "text": "signal-state"}
    assert lst_content[2]["type"] == "image_url"


def test_evidence_binding_rejects_wrong_order_modality_and_type():
    evidence = (
        prompts.EvidenceDescriptor(
            k_signal, "signal", None, None, 1, "e1"),
        prompts.EvidenceDescriptor(
            k_evidence, "frame", 500_000, "camera:front/frame:1", 2, "e2"),
    )
    bad_parts = [
        [_frame_part(),
         prompts.EvidencePart(k_signal, "signal",
                              protocol.InputText("signal-state"))],
        [prompts.EvidencePart(k_signal, "frame",
                              protocol.InputText("signal-state")),
         _frame_part()],
        [prompts.EvidencePart(k_signal, "signal", _frame_part().content),
         _frame_part()],
    ]
    for lst_parts in bad_parts:
        with pytest.raises(prompts.AiPromptError) as exc:
            chat.build_chat_completions_request(
                _bundle(evidence=evidence), model=k_model,
                evidence_parts=lst_parts)
        assert exc.value.code == prompts.k_err_wire_evidence


def test_payload_limit_and_invalid_output_mode_rejected():
    with pytest.raises(protocol.ResponsesProtocolError) as exc_limit:
        chat.build_chat_completions_request(
            _bundle(), model=k_model, evidence_parts=[_frame_part()],
            max_payload_bytes=16)
    assert exc_limit.value.code == protocol.k_err_capacity_exceeded

    with pytest.raises(protocol.ResponsesProtocolError) as exc_mode:
        chat.build_chat_completions_request(
            _bundle(), model=k_model, evidence_parts=[_frame_part()],
            output_mode="auto")
    assert exc_mode.value.code == protocol.k_err_invalid_request


def test_parse_success_returns_strict_json_object():
    b_raw = _envelope('{"ok":true}', model=k_model)
    result = chat.parse_chat_completions_response(
        b_raw, expected_model=k_model)
    assert result.output == {"ok": True}
    assert result.model == k_model
    assert result.response_id == "chatcmpl-fake"
    assert result.finish_reason == "stop"


@pytest.mark.parametrize("finish_reason,code", [
    ("length", protocol.k_err_incomplete),
    ("content_filter", protocol.k_err_refused),
    ("tool_calls", protocol.k_err_unsupported_output),
    ("function_call", protocol.k_err_unsupported_output),
    ("other", protocol.k_err_not_completed),
])
def test_parse_rejects_non_stop_finish_reason(finish_reason, code):
    assert _code(_envelope("{}", finish_reason=finish_reason)) == code


def test_parse_rejects_error_refusal_tool_function_and_multiple_choices():
    assert _code(_envelope("{}", error={"message": "x"})) == \
        protocol.k_err_invalid_envelope
    js = json.loads(_envelope("{}"))
    js["choices"][0]["message"]["refusal"] = "no"
    assert _code(json.dumps(js).encode()) == protocol.k_err_refused

    js = json.loads(_envelope("{}"))
    js["choices"][0]["message"]["tool_calls"] = [{"id": "x"}]
    assert _code(json.dumps(js).encode()) == protocol.k_err_unsupported_output

    js = json.loads(_envelope("{}"))
    js["choices"][0]["message"]["function_call"] = {"name": "x"}
    assert _code(json.dumps(js).encode()) == protocol.k_err_unsupported_output

    js = json.loads(_envelope("{}"))
    js["choices"].append(dict(js["choices"][0]))
    assert _code(json.dumps(js).encode()) == protocol.k_err_multiple_texts


def test_parse_rejects_bad_object_model_index_and_content_json():
    assert _code(_envelope("{}", object="response")) == \
        protocol.k_err_invalid_envelope
    assert _code(_envelope("{}", model="other"),
                 expected_model=k_model) == protocol.k_err_model_mismatch

    js = json.loads(_envelope("{}"))
    js["choices"][0]["index"] = 1
    assert _code(json.dumps(js).encode()) == protocol.k_err_invalid_envelope

    assert _code(_envelope("not-json")) == protocol.k_err_invalid_json
    assert _code(_envelope("[]")) == protocol.k_err_not_object
    assert _code(_envelope("")) == protocol.k_err_missing_output
