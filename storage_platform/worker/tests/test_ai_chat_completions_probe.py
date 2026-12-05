"""Offline tests for the operator-run synthetic Chat Completions probe.

No real network, credentials, or provider calls are used. The sender is
injectable; tests assert exactly one validated synthetic call, zero calls for
invalid parameters/consent/key files, no fallback/retry/output-mode switch, and
secret-free output. The Chat wire and the two synthetic image fixtures are
compared field by field except for the inline JPEG.
"""

from __future__ import annotations

import base64
import json
import socket
import sys
from pathlib import Path

import pytest

k_repo_root = Path(__file__).resolve().parents[2]
for str_path in (str(k_repo_root / "python"), str(k_repo_root / "worker")):
    if str_path not in sys.path:
        sys.path.insert(0, str_path)

from sp_worker import ai_chat_completions_probe as probe
from sp_worker import ai_responses_probe as responses_probe
from sp_worker import ai_responses_protocol as protocol
from sp_worker import ai_responses_transport as transport

k_key = "sk-synthetic-chat-probe-key-0123456789"
k_model = "deepseek-v4.1-flash"
k_other_model = "other-synthetic-model"


@pytest.fixture(autouse=True)
def _forbid_real_network(monkeypatch):
    """The probe tests must never reach a real sender or DNS."""
    def _fail(*args, **kwargs):
        raise AssertionError("offline test attempted real network access")

    monkeypatch.setattr(socket, "socket", _fail)
    monkeypatch.setattr(socket, "getaddrinfo", _fail)


def _write_key_file(tmp_path: Path, b_data: bytes = (k_key + "\n").encode("ascii"),
                    n_mode: int = 0o600) -> Path:
    path = tmp_path / "chat-probe.key"
    path.write_bytes(b_data)
    path.chmod(n_mode)
    return path


def _json_bytes(js_body) -> bytes:
    return json.dumps(js_body, ensure_ascii=False).encode("utf-8")


def _envelope(
    str_model: str = k_model,
    str_output: str = '{"shape":"circle"}',
    str_finish: str = "stop",
    *,
    js_message_extra: dict | None = None,
    js_choice_extra: dict | None = None,
    object_marker: str | None = "chat.completion",
    n_index: int = 0,
) -> bytes:
    js_message = {
        "role": "assistant",
        "content": str_output,
        "refusal": None,
    }
    if js_message_extra is not None:
        js_message.update(js_message_extra)
    js_choice = {
        "index": n_index,
        "finish_reason": str_finish,
        "message": js_message,
    }
    if js_choice_extra is not None:
        js_choice.update(js_choice_extra)
    js_envelope = {
        "id": "chatcmpl-probe-1",
        "created": 1794268800,
        "model": str_model,
        "choices": [js_choice],
        "usage": {
            "prompt_tokens": 1,
            "completion_tokens": 1,
            "total_tokens": 2,
        },
    }
    if object_marker is not None:
        js_envelope["object"] = object_marker
    return _json_bytes(js_envelope)


def _jpeg_dimensions(b_data: bytes):
    """Read width/height from a baseline/progressive JPEG SOF marker."""
    n_idx = 2
    while n_idx + 4 <= len(b_data):
        if b_data[n_idx] != 0xFF:
            return None
        n_marker = b_data[n_idx + 1]
        n_idx += 2
        if n_marker in (0xD8, 0xD9):
            continue
        if n_idx + 2 > len(b_data):
            return None
        n_len = int.from_bytes(b_data[n_idx:n_idx + 2], "big")
        if n_marker in (0xC0, 0xC1, 0xC2):
            if n_idx + 7 > len(b_data):
                return None
            n_height = int.from_bytes(b_data[n_idx + 3:n_idx + 5], "big")
            n_width = int.from_bytes(b_data[n_idx + 5:n_idx + 7], "big")
            return n_width, n_height
        if n_len < 2:
            return None
        n_idx += n_len
    return None


def _result(b_body: bytes | None = None, n_status: int = 200):
    return transport.ResponsesHttpResult(
        http_status=n_status,
        body=_envelope() if b_body is None else b_body,
        content_type="application/json",
        elapsed_s=0.01,
    )


class _FakeSender:
    """Controlled sender recording every attempted call."""

    def __init__(self, result=None, exc: BaseException | None = None) -> None:
        self.calls: list = []
        self.result = _result() if result is None else result
        self.exc = exc

    def __call__(self, **kwargs):
        self.calls.append(kwargs)
        if self.exc is not None:
            raise self.exc
        return self.result


def _run(tmp_path: Path, sender: _FakeSender, **overrides):
    path_key = overrides.pop("key_file", None)
    if path_key is None:
        path_key = _write_key_file(tmp_path)
    js_args = {
        "key_file": str(path_key),
        "model": k_model,
        "base_url": protocol.k_default_base_url,
        "approve_base_url": False,
        "expected_response_model": None,
        "shape": probe.k_probe_shape_circle,
        "output_mode": probe.k_output_mode_json_schema,
        "confirm_billable_synthetic": True,
        "sender": sender,
    }
    js_args.update(overrides)
    return probe.run_probe(**js_args), path_key


def _request_json(b_body: bytes) -> dict:
    return json.loads(b_body)


def _image_url(js_body: dict) -> str:
    return js_body["messages"][1]["content"][1]["image_url"]["url"]


# ---------------------------------------------------------------------------
# One validated synthetic call and Chat wire
# ---------------------------------------------------------------------------

def test_embedded_jpegs_are_valid_and_small():
    """Both reused fixtures are deterministic 48x48 SOI/EOI JPEGs."""
    for b_jpeg in (responses_probe.k_synthetic_jpeg,
                   responses_probe.k_synthetic_square_jpeg):
        assert b_jpeg.startswith(b"\xff\xd8")
        assert b_jpeg.endswith(b"\xff\xd9")
        assert _jpeg_dimensions(b_jpeg) == (48, 48)
        assert len(b_jpeg) < 2048


def test_one_validated_call_uses_chat_wire_and_jpeg(tmp_path):
    """Exactly one call, official default, Chat image_url and strict schema."""
    sender = _FakeSender()
    outcome, _ = _run(tmp_path, sender, expected_response_model=k_model)

    assert outcome.ok is True
    assert outcome.sent is True
    assert outcome.output_mode == probe.k_output_mode_json_schema
    assert outcome.http_status == 200
    assert outcome.schema_ok is True
    assert outcome.visual_answer_ok is True
    assert outcome.model_checked is True
    assert outcome.model_matched is True
    assert len(sender.calls) == 1

    call = sender.calls[0]
    assert set(call) == {"api_key", "request_body", "approved_base_url"}
    assert isinstance(call["request_body"], bytes)
    assert call["api_key"] == k_key
    assert call["approved_base_url"] == protocol.k_default_base_url
    js_body = _request_json(call["request_body"])

    assert js_body["model"] == k_model
    assert js_body["stream"] is False
    assert js_body["store"] is False
    assert js_body["max_tokens"] == probe.k_chat_max_tokens == 256
    assert "max_completion_tokens" not in js_body
    assert "tools" not in js_body
    assert "tool_choice" not in js_body
    assert "previous_response_id" not in js_body
    assert "conversation" not in js_body
    assert "background" not in js_body

    assert [js_msg["role"] for js_msg in js_body["messages"]] == [
        "system", "user"]
    assert js_body["messages"][0]["content"] == \
        responses_probe.k_probe_instructions
    lst_content = js_body["messages"][1]["content"]
    assert [js_part["type"] for js_part in lst_content] == [
        "text", "image_url"]
    assert lst_content[0]["text"] == responses_probe.k_probe_text
    assert "input_text" not in json.dumps(js_body)

    str_image_url = lst_content[1]["image_url"]["url"]
    str_prefix = "data:image/jpeg;base64,"
    assert str_image_url.startswith(str_prefix)
    assert base64.b64decode(str_image_url[len(str_prefix):]) == \
        responses_probe.k_synthetic_jpeg
    assert lst_content[1]["image_url"]["detail"] == "low"

    js_format = js_body["response_format"]
    assert js_format["type"] == "json_schema"
    assert js_format["json_schema"]["name"] == probe.k_probe_schema_name
    assert js_format["json_schema"]["strict"] is True
    assert js_format["json_schema"]["schema"] == probe.k_probe_schema
    assert js_format["json_schema"]["schema"]["properties"]["shape"]["enum"] == \
        list(probe.k_visual_labels)
    assert "text" not in js_body
    assert len(call["request_body"]) < 4096

    summary = outcome.format_summary()
    assert probe.k_probe_disclaimer in summary
    assert "output_mode=json_schema" in summary
    assert "schema_ok=1" in summary
    assert "visual_answer_ok=1" in summary
    assert "model_matched=1" in summary
    assert "shape_hint=" not in summary
    for str_forbidden in (k_key, '{"shape":"circle"}',
                          probe.k_expected_visual_answers["circle"],
                          "prompt_tokens", "usage", "data:image"):
        assert str_forbidden not in summary


def test_two_shape_fixtures_have_identical_wire_except_jpeg():
    """Circle/square differ only in the inline JPEG, never in prompt/wire."""
    b_circle = probe.build_chat_completions_request(
        model=k_model, shape=probe.k_probe_shape_circle,
        output_mode=probe.k_output_mode_json_schema)
    b_square = probe.build_chat_completions_request(
        model=k_model, shape=probe.k_probe_shape_square,
        output_mode=probe.k_output_mode_json_schema)
    js_circle = _request_json(b_circle)
    js_square = _request_json(b_square)

    assert _image_url(js_circle) != _image_url(js_square)
    assert _image_url(js_circle).endswith(
        base64.b64encode(responses_probe.k_synthetic_jpeg).decode("ascii"))
    assert _image_url(js_square).endswith(
        base64.b64encode(responses_probe.k_synthetic_square_jpeg).decode("ascii"))

    js_circle["messages"][1]["content"][1]["image_url"]["url"] = "JPEG"
    js_square["messages"][1]["content"][1]["image_url"]["url"] = "JPEG"
    assert js_circle == js_square
    assert js_circle["messages"][0]["content"] == \
        responses_probe.k_probe_instructions
    assert js_circle["messages"][1]["content"][0]["text"] == \
        responses_probe.k_probe_text


def test_square_success_uses_square_fixture(tmp_path):
    sender = _FakeSender(result=_result(_envelope(str_output='{"shape":"square"}')))
    outcome, _ = _run(
        tmp_path, sender, shape=probe.k_probe_shape_square,
        expected_response_model=k_model)

    assert outcome.ok is True
    assert outcome.visual_answer_ok is True
    assert len(sender.calls) == 1
    js_body = _request_json(sender.calls[0]["request_body"])
    assert _image_url(js_body).endswith(
        base64.b64encode(responses_probe.k_synthetic_square_jpeg).decode("ascii"))


def test_approved_r4codes_uses_explicit_binding(tmp_path):
    """Approved alternative selects its own exact binding, not official."""
    sender = _FakeSender()
    outcome, _ = _run(
        tmp_path, sender,
        base_url=protocol.k_approved_r4codes_base_url,
        approve_base_url=True)

    assert outcome.ok is True
    assert len(sender.calls) == 1
    assert sender.calls[0]["approved_base_url"] == \
        protocol.k_approved_r4codes_base_url


# ---------------------------------------------------------------------------
# Explicit output modes: json_schema default, json_object/prompt_json opt-in
# ---------------------------------------------------------------------------

def test_json_object_request_uses_chat_form_without_schema():
    b_body = probe.build_chat_completions_request(
        model=k_model, output_mode=probe.k_output_mode_json_object)
    js_body = _request_json(b_body)

    assert js_body["response_format"] == {"type": "json_object"}
    assert "json_schema" not in js_body["response_format"]
    assert "text" not in js_body
    assert js_body["messages"][0]["content"] == \
        responses_probe.k_probe_instructions


def test_prompt_json_omits_response_format_but_keeps_prompt():
    """prompt_json sends no response_format, identical messages otherwise."""
    b_schema = probe.build_chat_completions_request(
        model=k_model, output_mode=probe.k_output_mode_json_schema)
    b_prompt = probe.build_chat_completions_request(
        model=k_model, output_mode=probe.k_output_mode_prompt_json)
    js_schema = _request_json(b_schema)
    js_prompt = _request_json(b_prompt)

    assert "response_format" not in js_prompt
    assert js_prompt["messages"] == js_schema["messages"]
    assert js_prompt["model"] == js_schema["model"]
    assert js_prompt["stream"] is js_schema["stream"] is False
    assert js_prompt["store"] is js_schema["store"] is False
    assert js_prompt["max_tokens"] == js_schema["max_tokens"] == 256
    assert "tools" not in js_prompt
    assert "tool_choice" not in js_prompt


def test_prompt_json_still_applies_strict_local_schema(tmp_path):
    """prompt_json success and schema failure use the same local validator."""
    sender = _FakeSender()
    outcome, _ = _run(
        tmp_path, sender, output_mode=probe.k_output_mode_prompt_json)
    assert outcome.ok is True
    assert len(sender.calls) == 1
    assert "response_format" not in _request_json(sender.calls[0]["request_body"])
    assert "output_mode=prompt_json" in outcome.format_summary()

    sender_bad = _FakeSender(
        result=_result(_envelope(str_output='{"shape":"hexagon"}')))
    outcome_bad, _ = _run(
        tmp_path, sender_bad, output_mode=probe.k_output_mode_prompt_json)
    assert outcome_bad.error_code == probe.k_err_schema_mismatch
    assert outcome_bad.schema_ok is False
    assert outcome_bad.visual_answer_ok is None
    assert len(sender_bad.calls) == 1
    assert "response_format" not in \
        _request_json(sender_bad.calls[0]["request_body"])


def test_json_object_schema_failure_never_falls_back(tmp_path):
    """A json_object schema miss is reported once; no json_schema resend."""
    sender = _FakeSender(
        result=_result(_envelope(str_output='{"shape":"hexagon"}')))
    outcome, _ = _run(
        tmp_path, sender, output_mode=probe.k_output_mode_json_object)

    assert outcome.error_code == probe.k_err_schema_mismatch
    assert len(sender.calls) == 1
    js_body = _request_json(sender.calls[0]["request_body"])
    assert js_body["response_format"] == {"type": "json_object"}


@pytest.mark.parametrize("value_mode", ["", "b64", "json_schema ", "JSON_OBJECT", 1])
def test_invalid_output_mode_makes_zero_calls(tmp_path, value_mode):
    sender = _FakeSender()
    outcome, _ = _run(tmp_path, sender, output_mode=value_mode)

    assert outcome.error_code == protocol.k_err_invalid_request
    assert outcome.sent is False
    assert sender.calls == []
    assert "output_mode=" not in outcome.format_summary()


# ---------------------------------------------------------------------------
# Zero calls: consent, endpoint approval, key file, parameters
# ---------------------------------------------------------------------------

def test_missing_consent_makes_zero_calls_even_with_missing_key(tmp_path):
    sender = _FakeSender()
    outcome, _ = _run(
        tmp_path, sender,
        key_file=str(tmp_path / "missing"),
        confirm_billable_synthetic=False)

    assert outcome.ok is False
    assert outcome.sent is False
    assert outcome.error_code == probe.k_err_consent_required
    assert sender.calls == []
    assert "sent=0" in outcome.format_summary()


def test_r4codes_requires_explicit_approval(tmp_path):
    sender = _FakeSender()
    outcome, _ = _run(
        tmp_path, sender,
        base_url=protocol.k_approved_r4codes_base_url,
        approve_base_url=False)

    assert outcome.error_code == probe.k_err_approval_required
    assert outcome.sent is False
    assert sender.calls == []


@pytest.mark.parametrize("str_url", [
    "http://api.r4.codes/v1",
    "https://api.r4.codes/v1/",
    "https://api.r4.codes/v2",
    "https://api.r4.codes:8443/v1",
    "https://user:pass@api.r4.codes/v1",
    "https://api.r4.codes/v1?x=1",
    "https://api.r4.codes.evil.example/v1",
    "https://evil.example/v1",
    "https://api.openai.com/v1/",
])
def test_invalid_or_spoofed_base_url_makes_zero_calls(tmp_path, str_url):
    sender = _FakeSender()
    outcome, _ = _run(
        tmp_path, sender, base_url=str_url, approve_base_url=True)

    assert outcome.error_code == protocol.k_err_invalid_base_url
    assert outcome.sent is False
    assert sender.calls == []


def test_missing_key_file_makes_zero_calls(tmp_path):
    sender = _FakeSender()
    outcome, _ = _run(
        tmp_path, sender, key_file=str(tmp_path / "missing.key"))

    assert outcome.error_code == probe.k_err_invalid_key_file
    assert outcome.sent is False
    assert sender.calls == []


def test_insecure_key_file_makes_zero_calls(tmp_path):
    path = _write_key_file(tmp_path, n_mode=0o644)
    sender = _FakeSender()
    outcome, _ = _run(tmp_path, sender, key_file=str(path))

    assert outcome.error_code == probe.k_err_invalid_key_file
    assert outcome.sent is False
    assert sender.calls == []


@pytest.mark.parametrize("str_model", ["", "latest", "a" * 129])
def test_invalid_model_makes_zero_calls(tmp_path, str_model):
    sender = _FakeSender()
    outcome, _ = _run(tmp_path, sender, model=str_model)

    assert outcome.error_code == protocol.k_err_invalid_request
    assert outcome.sent is False
    assert sender.calls == []


@pytest.mark.parametrize("value_expected", ["", "a" * 129, 123])
def test_invalid_expected_model_makes_zero_calls(tmp_path, value_expected):
    sender = _FakeSender()
    outcome, _ = _run(
        tmp_path, sender, expected_response_model=value_expected)

    assert outcome.error_code == protocol.k_err_invalid_request
    assert outcome.sent is False
    assert sender.calls == []


@pytest.mark.parametrize("value_shape", ["", "hexagon", 1])
def test_invalid_shape_makes_zero_calls(tmp_path, value_shape):
    sender = _FakeSender()
    outcome, _ = _run(tmp_path, sender, shape=value_shape)

    assert outcome.error_code == protocol.k_err_invalid_request
    assert outcome.sent is False
    assert sender.calls == []


# ---------------------------------------------------------------------------
# One call, no retry/fallback on transport or parser failure
# ---------------------------------------------------------------------------

def test_transport_429_is_one_call_no_retry(tmp_path):
    sender = _FakeSender(exc=transport.ResponsesTransportError(
        transport.k_err_http_status, "provider-secret-body",
        http_status=429, outcome=transport.k_outcome_response))
    outcome, _ = _run(tmp_path, sender)

    assert outcome.ok is False
    assert outcome.sent is True
    assert outcome.http_status == 429
    assert outcome.error_code == transport.k_err_http_status
    assert outcome.schema_ok is None
    assert outcome.visual_answer_ok is None
    assert len(sender.calls) == 1
    summary = outcome.format_summary()
    assert "provider-secret-body" not in summary
    assert k_key not in summary


def test_transport_not_sent_reports_zero_sent(tmp_path):
    sender = _FakeSender(exc=transport.ResponsesTransportError(
        transport.k_err_dns_non_global, "dns",
        outcome=transport.k_outcome_not_sent))
    outcome, _ = _run(tmp_path, sender)

    assert outcome.ok is False
    assert outcome.sent is False
    assert outcome.error_code == transport.k_err_dns_non_global
    assert len(sender.calls) == 1
    assert "sent=0" in outcome.format_summary()


def test_transport_read_failure_is_one_call_and_secret_free(tmp_path):
    sender = _FakeSender(exc=transport.ResponsesTransportError(
        transport.k_err_read, "provider-secret-read",
        outcome=transport.k_outcome_unknown))
    outcome, _ = _run(tmp_path, sender)

    assert outcome.ok is False
    assert outcome.sent is True
    assert outcome.error_code == transport.k_err_read
    assert len(sender.calls) == 1
    summary = outcome.format_summary()
    assert "provider-secret-read" not in summary
    assert "error_code=ai_transport_read_failed" in summary


def test_model_mismatch_is_one_call_no_retry(tmp_path):
    sender = _FakeSender(result=_result(_envelope(str_model=k_other_model)))
    outcome, _ = _run(
        tmp_path, sender, expected_response_model=k_model)

    assert outcome.ok is False
    assert outcome.sent is True
    assert outcome.error_code == protocol.k_err_model_mismatch
    assert outcome.model_checked is True
    assert outcome.model_matched is False
    assert outcome.schema_ok is False
    assert outcome.visual_answer_ok is None
    assert len(sender.calls) == 1
    assert _request_json(sender.calls[0]["request_body"])["model"] == k_model
    summary = outcome.format_summary()
    assert k_model not in summary
    assert k_other_model not in summary
    assert "model_matched=0" in summary
    assert "shape_hint=" not in summary


def test_invalid_output_json_is_one_call_no_retry(tmp_path):
    sender = _FakeSender(result=_result(_envelope(str_output="not-json")))
    outcome, _ = _run(
        tmp_path, sender, expected_response_model=k_model)

    assert outcome.error_code == protocol.k_err_invalid_json
    assert outcome.sent is True
    assert outcome.schema_ok is False
    assert outcome.visual_answer_ok is None
    assert outcome.model_matched is True
    assert outcome.shape_hint == "strict_codec_rejected_shape"
    assert len(sender.calls) == 1
    summary = outcome.format_summary()
    assert "not-json" not in summary
    assert "visual_answer_ok=" not in summary
    assert "shape_hint=strict_codec_rejected_shape" in summary
    assert "model_matched=1" in summary


def test_refusal_is_distinct_from_http_and_json(tmp_path):
    sender = _FakeSender(result=_result(_envelope(
        str_output="provider-secret-content",
        js_message_extra={"refusal": "provider-secret-refusal"})))
    outcome, _ = _run(tmp_path, sender)

    assert outcome.ok is False
    assert outcome.sent is True
    assert outcome.error_code == protocol.k_err_refused
    assert outcome.schema_ok is False
    assert outcome.visual_answer_ok is None
    assert outcome.shape_hint == "refusal_present"
    assert len(sender.calls) == 1
    summary = outcome.format_summary()
    assert "provider-secret-refusal" not in summary
    assert "provider-secret-content" not in summary
    assert "shape_hint=refusal_present" in summary
    assert "model_matched" not in summary


def test_tool_calls_are_refused_distinctly(tmp_path):
    sender = _FakeSender(result=_result(_envelope(
        js_message_extra={"tool_calls": [{
            "id": "call-1",
            "type": "function",
            "function": {"name": "secret-tool", "arguments": "{}"},
        }]})))
    outcome, _ = _run(tmp_path, sender)

    assert outcome.error_code == protocol.k_err_unsupported_output
    assert outcome.shape_hint == "tool_output_present"
    assert len(sender.calls) == 1
    summary = outcome.format_summary()
    assert "secret-tool" not in summary
    assert "shape_hint=tool_output_present" in summary


def test_function_call_is_refused_distinctly(tmp_path):
    sender = _FakeSender(result=_result(_envelope(
        js_message_extra={"function_call": {
            "name": "secret-function", "arguments": "{}"}})))
    outcome, _ = _run(tmp_path, sender)

    assert outcome.error_code == protocol.k_err_unsupported_output
    assert outcome.shape_hint == "function_output_present"
    assert len(sender.calls) == 1
    assert "secret-function" not in outcome.format_summary()


@pytest.mark.parametrize("str_finish, str_code, str_hint", [
    ("length", protocol.k_err_incomplete, "finish_reason_not_stop"),
    ("content_filter", protocol.k_err_refused, "finish_reason_not_stop"),
    ("tool_calls", protocol.k_err_unsupported_output,
     "finish_reason_not_stop"),
    ("other", protocol.k_err_not_completed, "finish_reason_not_stop"),
])
def test_non_stop_finish_reason_is_distinct(
        tmp_path, str_finish, str_code, str_hint):
    sender = _FakeSender(result=_result(_envelope(
        str_finish=str_finish, str_output='{"shape":"circle"}')))
    outcome, _ = _run(tmp_path, sender)

    assert outcome.ok is False
    assert outcome.sent is True
    assert outcome.error_code == str_code
    assert outcome.schema_ok is False
    assert outcome.visual_answer_ok is None
    assert outcome.shape_hint == str_hint
    assert len(sender.calls) == 1
    summary = outcome.format_summary()
    assert f"shape_hint={str_hint}" in summary
    assert '{"shape"' not in summary


def test_missing_finish_reason_is_not_completed(tmp_path):
    sender = _FakeSender(result=_result(_json_bytes({
        "id": "chatcmpl-probe-1",
        "object": "chat.completion",
        "model": k_model,
        "choices": [{
            "index": 0,
            "message": {"role": "assistant", "content": '{"shape":"circle"}'},
        }],
    })))
    outcome, _ = _run(tmp_path, sender)

    assert outcome.error_code == protocol.k_err_not_completed
    assert outcome.shape_hint == "finish_reason_missing_or_invalid"


def test_multiple_choices_are_rejected_without_retry(tmp_path):
    b_body = _json_bytes({
        "object": "chat.completion",
        "model": k_model,
        "choices": [
            {"index": 0, "finish_reason": "stop",
             "message": {"role": "assistant", "content": '{"shape":"circle"}'}},
            {"index": 1, "finish_reason": "stop",
             "message": {"role": "assistant", "content": '{"shape":"circle"}'}},
        ],
    })
    sender = _FakeSender(result=_result(b_body))
    outcome, _ = _run(tmp_path, sender)

    assert outcome.error_code == protocol.k_err_multiple_texts
    assert outcome.shape_hint == "choice_count_not_one"
    assert len(sender.calls) == 1


def test_zero_choices_is_missing_output(tmp_path):
    sender = _FakeSender(result=_result(_json_bytes({
        "object": "chat.completion", "model": k_model, "choices": [],
    })))
    outcome, _ = _run(tmp_path, sender)

    assert outcome.error_code == protocol.k_err_missing_output
    assert outcome.shape_hint == "choice_count_not_one"


def test_non_zero_choice_index_is_rejected(tmp_path):
    sender = _FakeSender(result=_result(_envelope(n_index=1)))
    outcome, _ = _run(tmp_path, sender)

    assert outcome.error_code == protocol.k_err_invalid_envelope
    assert outcome.shape_hint == "choice_index_not_zero"


def test_assistant_role_is_required(tmp_path):
    sender = _FakeSender(result=_result(_json_bytes({
        "object": "chat.completion",
        "model": k_model,
        "choices": [{
            "index": 0,
            "finish_reason": "stop",
            "message": {"role": "user", "content": '{"shape":"circle"}'},
        }],
    })))
    outcome, _ = _run(tmp_path, sender)

    assert outcome.error_code == protocol.k_err_invalid_envelope
    assert outcome.shape_hint == "assistant_role_missing_or_wrong"


@pytest.mark.parametrize("value_content, str_code, str_hint", [
    ("", protocol.k_err_missing_output, "content_empty"),
    ("   ", protocol.k_err_missing_output, "content_empty"),
    (None, protocol.k_err_invalid_envelope, "content_not_string"),
    (123, protocol.k_err_invalid_envelope, "content_not_string"),
])
def test_empty_or_non_string_content_is_rejected(
        tmp_path, value_content, str_code, str_hint):
    sender = _FakeSender(result=_result(_json_bytes({
        "object": "chat.completion",
        "model": k_model,
        "choices": [{
            "index": 0,
            "finish_reason": "stop",
            "message": {"role": "assistant", "content": value_content},
        }],
    })))
    outcome, _ = _run(tmp_path, sender)

    assert outcome.error_code == str_code
    assert outcome.shape_hint == str_hint
    assert len(sender.calls) == 1


def test_wrong_object_marker_is_rejected(tmp_path):
    sender = _FakeSender(result=_result(
        _envelope(object_marker="chat.completion.chunk")))
    outcome, _ = _run(tmp_path, sender)

    assert outcome.error_code == protocol.k_err_invalid_envelope
    assert outcome.shape_hint == "object_marker_invalid"


@pytest.mark.parametrize("value_marker", [None, "null"])
def test_missing_or_null_object_marker_is_rejected(tmp_path, value_marker):
    """The R4 envelope promises object=chat.completion, so it is required."""
    b_body = _envelope(object_marker=None)
    if value_marker == "null":
        b_body = _json_bytes({
            "id": "chatcmpl-probe-1",
            "object": None,
            "model": k_model,
            "choices": [{
                "index": 0,
                "finish_reason": "stop",
                "message": {"role": "assistant",
                            "content": '{"shape":"circle"}', "refusal": None},
            }],
        })
    sender = _FakeSender(result=_result(b_body))
    outcome, _ = _run(tmp_path, sender)

    assert outcome.ok is False
    assert outcome.sent is True
    assert outcome.error_code == protocol.k_err_invalid_envelope
    assert outcome.shape_hint == "object_marker_missing"
    assert len(sender.calls) == 1
    assert "shape_hint=object_marker_missing" in outcome.format_summary()


@pytest.mark.parametrize("value_index", [0.0, 1.0, False, True, "0", None])
def test_non_integer_zero_choice_index_is_rejected(tmp_path, value_index):
    """Only the JSON integer 0 is accepted; 0.0/bool/string/null are not."""
    sender = _FakeSender(result=_result(_json_bytes({
        "object": "chat.completion",
        "model": k_model,
        "choices": [{
            "index": value_index,
            "finish_reason": "stop",
            "message": {"role": "assistant",
                        "content": '{"shape":"circle"}', "refusal": None},
        }],
    })))
    outcome, _ = _run(tmp_path, sender)

    assert outcome.ok is False
    assert outcome.sent is True
    assert outcome.error_code == protocol.k_err_invalid_envelope
    assert outcome.shape_hint == "choice_index_not_integer"
    assert len(sender.calls) == 1
    assert "shape_hint=choice_index_not_integer" in outcome.format_summary()


@pytest.mark.parametrize("value_error", [
    {"message": "provider-secret-error"},
    "provider-secret-error",
    False,
])
def test_non_null_top_level_error_is_rejected_even_with_choices(
        tmp_path, value_error):
    """A 2xx envelope carrying `error` must not be accepted as success."""
    js_body = {
        "id": "chatcmpl-probe-1",
        "object": "chat.completion",
        "model": k_model,
        "error": value_error,
        "choices": [{
            "index": 0,
            "finish_reason": "stop",
            "message": {"role": "assistant",
                        "content": '{"shape":"circle"}', "refusal": None},
        }],
    }
    sender = _FakeSender(result=_result(_json_bytes(js_body)))
    outcome, _ = _run(tmp_path, sender, expected_response_model=k_model)

    assert outcome.ok is False
    assert outcome.sent is True
    assert outcome.error_code == protocol.k_err_invalid_envelope
    assert outcome.shape_hint == "error_present"
    assert outcome.visual_answer_ok is None
    assert len(sender.calls) == 1
    summary = outcome.format_summary()
    assert "provider-secret-error" not in summary
    assert "shape_hint=error_present" in summary


def test_null_top_level_error_is_accepted(tmp_path):
    """A present `error: null` is not an error and does not fail the probe."""
    js_body = {
        "object": "chat.completion",
        "model": k_model,
        "error": None,
        "choices": [{
            "index": 0,
            "finish_reason": "stop",
            "message": {"role": "assistant",
                        "content": '{"shape":"circle"}', "refusal": None},
        }],
    }
    sender = _FakeSender(result=_result(_json_bytes(js_body)))
    outcome, _ = _run(tmp_path, sender)

    assert outcome.ok is True
    assert outcome.schema_ok is True
    assert outcome.visual_answer_ok is True


def test_responses_envelope_is_reported_as_responses_shape(tmp_path):
    sender = _FakeSender(result=_result(_json_bytes({
        "object": "response",
        "status": "completed",
        "model": k_model,
        "output": [{"type": "message", "role": "assistant",
                    "content": [{"type": "output_text",
                                 "text": '{"shape":"circle"}'}]}],
    })))
    outcome, _ = _run(tmp_path, sender)

    assert outcome.error_code == protocol.k_err_invalid_envelope
    assert outcome.shape_hint == "responses_shape"
    assert outcome.model_matched is None


@pytest.mark.parametrize("str_output", [
    '{"shape":"hexagon"}',
    '{"shape":"circle","extra":1}',
    "{}",
    '{"shape":123}',
])
def test_schema_mismatch_is_one_call(tmp_path, str_output):
    sender = _FakeSender(result=_result(_envelope(str_output=str_output)))
    outcome, _ = _run(tmp_path, sender)

    assert outcome.ok is False
    assert outcome.sent is True
    assert outcome.error_code == probe.k_err_schema_mismatch
    assert outcome.schema_ok is False
    assert outcome.visual_answer_ok is None
    assert outcome.model_matched is None
    assert len(sender.calls) == 1
    summary = outcome.format_summary()
    assert str_output not in summary
    assert "visual_answer_ok=" not in summary
    assert "shape_hint=" not in summary


def test_wrong_visual_answer_is_distinct_from_schema_mismatch(tmp_path):
    sender = _FakeSender(
        result=_result(_envelope(str_output='{"shape":"square"}')))
    outcome, _ = _run(tmp_path, sender)

    assert outcome.ok is False
    assert outcome.sent is True
    assert outcome.error_code == probe.k_err_visual_mismatch
    assert outcome.schema_ok is True
    assert outcome.visual_answer_ok is False
    assert len(sender.calls) == 1
    summary = outcome.format_summary()
    assert "schema_ok=1" in summary
    assert "visual_answer_ok=0" in summary
    assert '"square"' not in summary
    assert probe.k_expected_visual_answers["circle"] not in summary


def test_top_level_array_content_is_not_object(tmp_path):
    sender = _FakeSender(result=_result(_envelope(str_output='["circle"]')))
    outcome, _ = _run(tmp_path, sender)

    assert outcome.error_code == protocol.k_err_not_object
    assert outcome.shape_hint == "strict_codec_rejected_shape"


def test_strict_codec_rejected_shape_hint(tmp_path):
    """Strict duplicate-key rejection keeps a valid-shape structural hint."""
    b_body = (
        b'{"object":"chat.completion","model":"' + k_model.encode("ascii") +
        b'","model":"' + k_model.encode("ascii") + b'","choices":[{"index":0,'
        b'"finish_reason":"stop","message":{"role":"assistant",'
        b'"content":"{\\"shape\\":\\"circle\\"}"}}]}'
    )
    sender = _FakeSender(result=_result(b_body))
    outcome, _ = _run(tmp_path, sender, expected_response_model=k_model)

    assert outcome.error_code == protocol.k_err_duplicate_key
    assert outcome.shape_hint == "strict_codec_rejected_shape"
    assert outcome.model_matched is True


def test_nonfinite_and_invalid_utf8_hints(tmp_path):
    sender = _FakeSender(result=_result(
        b'{"object":"chat.completion","model":"' + k_model.encode("ascii") +
        b'","created":NaN,"choices":[]}'))
    outcome, _ = _run(tmp_path, sender)
    assert outcome.error_code == protocol.k_err_nonfinite
    assert outcome.shape_hint == "body_not_json"

    sender_bad = _FakeSender(result=_result(b'{"object":"chat.completion",\xff}'))
    outcome_bad, _ = _run(tmp_path, sender_bad)
    assert outcome_bad.error_code == protocol.k_err_invalid_unicode
    assert outcome_bad.shape_hint == "body_not_utf8"


def test_observer_valid_chat_shape_and_bounds():
    assert probe._observe_chat_shape(_envelope()) == "valid_chat_shape"
    assert probe._observe_chat_shape(b"not-json") == "body_not_json"
    assert probe._observe_chat_shape(b"{}") == "empty_json_object"
    assert probe._observe_chat_shape(
        b"x" * 100, n_max_bytes=8) == "body_too_large"


def test_exception_does_not_receive_real_sender_result(tmp_path):
    """A non-result return is a static failure, not a crash."""
    class _BadSender:
        calls = 0

        def __call__(self, **kwargs):
            _BadSender.calls += 1
            return object()

    sender = _BadSender()
    outcome, _ = _run(tmp_path, sender)

    assert outcome.error_code == probe.k_err_probe_failed
    assert outcome.sent is True
    assert _BadSender.calls == 1


def test_environment_key_is_ignored(tmp_path, monkeypatch):
    monkeypatch.setenv("OPENAI_API_KEY", "sk-environment-secret")
    sender = _FakeSender()
    outcome, _ = _run(tmp_path, sender)

    assert outcome.ok is True
    assert sender.calls[0]["api_key"] == k_key
    assert b"sk-environment-secret" not in sender.calls[0]["request_body"]


# ---------------------------------------------------------------------------
# CLI surface
# ---------------------------------------------------------------------------

def _install_chat_sender(monkeypatch, sender):
    monkeypatch.setattr(
        probe.transport, "send_chat_completions_request", sender)


def test_main_missing_consent_makes_zero_calls(tmp_path, monkeypatch, capsys):
    path = _write_key_file(tmp_path)
    sender = _FakeSender()
    _install_chat_sender(monkeypatch, sender)

    n_rc = probe.main(["--key-file", str(path), "--model", k_model])

    captured = capsys.readouterr()
    assert n_rc == 2
    assert sender.calls == []
    assert "error_code=probe_consent_required" in captured.out
    assert "sent=0" in captured.out
    assert probe.k_probe_disclaimer in captured.out
    assert k_key not in captured.out + captured.err


def test_main_success_one_call(tmp_path, monkeypatch, capsys):
    path = _write_key_file(tmp_path)
    sender = _FakeSender()
    _install_chat_sender(monkeypatch, sender)

    n_rc = probe.main([
        "--key-file", str(path),
        "--model", k_model,
        "--confirm-billable-synthetic",
        "--expected-response-model", k_model,
    ])

    captured = capsys.readouterr()
    assert n_rc == 0
    assert len(sender.calls) == 1
    assert "status=ok" in captured.out
    assert "sent=1" in captured.out
    assert "output_mode=json_schema" in captured.out
    assert "http_status=200" in captured.out
    assert "schema_ok=1" in captured.out
    assert "visual_answer_ok=1" in captured.out
    assert "model_matched=1" in captured.out
    assert probe.k_probe_disclaimer in captured.out
    assert k_key not in captured.out + captured.err


def test_main_square_and_prompt_json(tmp_path, monkeypatch, capsys):
    path = _write_key_file(tmp_path)
    sender = _FakeSender(result=_result(_envelope(str_output='{"shape":"square"}')))
    _install_chat_sender(monkeypatch, sender)

    n_rc = probe.main([
        "--key-file", str(path),
        "--model", k_model,
        "--shape", probe.k_probe_shape_square,
        "--output-mode", probe.k_output_mode_prompt_json,
        "--confirm-billable-synthetic",
    ])

    captured = capsys.readouterr()
    assert n_rc == 0
    assert len(sender.calls) == 1
    assert "output_mode=prompt_json" in captured.out
    assert "visual_answer_ok=1" in captured.out
    js_body = _request_json(sender.calls[0]["request_body"])
    assert "response_format" not in js_body
    assert _image_url(js_body).endswith(
        base64.b64encode(responses_probe.k_synthetic_square_jpeg).decode("ascii"))


def test_main_json_object_uses_chat_form(tmp_path, monkeypatch, capsys):
    path = _write_key_file(tmp_path)
    sender = _FakeSender()
    _install_chat_sender(monkeypatch, sender)

    n_rc = probe.main([
        "--key-file", str(path),
        "--model", k_model,
        "--output-mode", probe.k_output_mode_json_object,
        "--confirm-billable-synthetic",
    ])

    captured = capsys.readouterr()
    assert n_rc == 0
    assert "output_mode=json_object" in captured.out
    assert _request_json(sender.calls[0]["request_body"])["response_format"] == \
        {"type": "json_object"}


def test_main_r4codes_requires_approval_then_calls_once(
        tmp_path, monkeypatch, capsys):
    path = _write_key_file(tmp_path)
    sender = _FakeSender()
    _install_chat_sender(monkeypatch, sender)

    n_rc = probe.main([
        "--key-file", str(path),
        "--model", k_model,
        "--base-url", protocol.k_approved_r4codes_base_url,
        "--confirm-billable-synthetic",
    ])
    captured = capsys.readouterr()
    assert n_rc == 2
    assert sender.calls == []
    assert "error_code=probe_approval_required" in captured.out

    n_rc = probe.main([
        "--key-file", str(path),
        "--model", k_model,
        "--base-url", protocol.k_approved_r4codes_base_url,
        "--approve-base-url",
        "--confirm-billable-synthetic",
    ])
    captured = capsys.readouterr()
    assert n_rc == 0
    assert len(sender.calls) == 1
    assert sender.calls[0]["approved_base_url"] == \
        protocol.k_approved_r4codes_base_url
    assert "status=ok" in captured.out


def test_main_rejects_api_key_argv_without_echo(tmp_path, monkeypatch, capsys):
    path = _write_key_file(tmp_path)
    sender = _FakeSender()
    _install_chat_sender(monkeypatch, sender)

    with pytest.raises(SystemExit) as exc_info:
        probe.main([
            "--key-file", str(path),
            "--model", k_model,
            "--api-key", "sk-super-secret",
            "--confirm-billable-synthetic",
        ])

    captured = capsys.readouterr()
    assert exc_info.value.code == 2
    assert "sk-super-secret" not in captured.out + captured.err
    assert sender.calls == []


@pytest.mark.parametrize("str_flag", ["--debug", "--raw", "--dump", "--usage"])
def test_no_debug_or_introspection_flags(tmp_path, str_flag):
    path = _write_key_file(tmp_path)
    with pytest.raises(SystemExit) as exc_info:
        probe.main(["--key-file", str(path), "--model", k_model, str_flag])
    assert exc_info.value.code == 2


def test_invalid_shape_or_mode_argv_is_not_echoed(tmp_path, capsys):
    path = _write_key_file(tmp_path)
    with pytest.raises(SystemExit) as exc_info:
        probe.main([
            "--key-file", str(path), "--model", k_model,
            "--shape", "hexagon-sentinel",
            "--confirm-billable-synthetic",
        ])
    captured = capsys.readouterr()
    assert exc_info.value.code == 2
    assert "hexagon-sentinel" not in captured.out + captured.err

    with pytest.raises(SystemExit) as exc_info:
        probe.main([
            "--key-file", str(path), "--model", k_model,
            "--output-mode", "b64-sentinel",
            "--confirm-billable-synthetic",
        ])
    captured = capsys.readouterr()
    assert exc_info.value.code == 2
    assert "b64-sentinel" not in captured.out + captured.err


def test_default_sender_is_chat_completions_not_responses(
        tmp_path, monkeypatch, capsys):
    """The production default uses the Chat sender once, never Responses."""
    path = _write_key_file(tmp_path)
    chat_sender = _FakeSender()
    response_sender = _FakeSender()

    def _fail_responses(**kwargs):
        response_sender.calls.append(kwargs)
        raise AssertionError("probe used the Responses sender")

    monkeypatch.setattr(
        probe.transport, "send_chat_completions_request", chat_sender)
    monkeypatch.setattr(
        probe.transport, "send_responses_request", _fail_responses)

    n_rc = probe.main([
        "--key-file", str(path),
        "--model", k_model,
        "--confirm-billable-synthetic",
    ])

    assert n_rc == 0
    assert len(chat_sender.calls) == 1
    assert response_sender.calls == []


def test_probe_does_not_enable_live_service():
    """The probe is a tool, not a live-service switch."""
    assert transport.k_live_enabled is False
