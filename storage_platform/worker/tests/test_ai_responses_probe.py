"""Offline tests for the operator-run synthetic `openai_response` probe.

No real network, credentials, or provider calls are used. The sender is
injectable; tests assert exactly one validated synthetic call, zero calls for
invalid parameters/consent/key files, no fallback/retry, and secret-free output.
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

from sp_worker import ai_responses_probe as probe
from sp_worker import ai_responses_protocol as protocol
from sp_worker import ai_responses_transport as transport

k_key = "sk-synthetic-probe-key-0123456789"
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
    path = tmp_path / "probe.key"
    path.write_bytes(b_data)
    path.chmod(n_mode)
    return path


def _envelope(str_model: str = k_model,
              str_output: str = '{"shape":"circle"}') -> bytes:
    js_envelope = {
        "id": "resp-probe-1",
        "object": "response",
        "status": "completed",
        "model": str_model,
        "incomplete_details": None,
        "output": [{
            "id": "msg-probe-1",
            "type": "message",
            "status": "completed",
            "role": "assistant",
            "content": [{
                "type": "output_text",
                "text": str_output,
                "annotations": [],
            }],
        }],
        "usage": {
            "input_tokens": 1,
            "output_tokens": 1,
            "total_tokens": 2,
        },
    }
    return json.dumps(js_envelope, ensure_ascii=False).encode("utf-8")


def _json_bytes(js_body) -> bytes:
    return json.dumps(js_body, ensure_ascii=False).encode("utf-8")


def _refusal_envelope() -> bytes:
    js_envelope = {
        "id": "resp-probe-refusal",
        "object": "response",
        "status": "completed",
        "model": k_model,
        "incomplete_details": None,
        "output": [{
            "id": "msg-probe-refusal",
            "type": "message",
            "status": "completed",
            "role": "assistant",
            "content": [{
                "type": "refusal",
                "refusal": "provider-secret-refusal",
            }],
        }],
        "usage": None,
    }
    return json.dumps(js_envelope, ensure_ascii=False).encode("utf-8")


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
        "confirm_billable_synthetic": True,
        "sender": sender,
    }
    js_args.update(overrides)
    return probe.run_probe(**js_args), path_key


# ---------------------------------------------------------------------------
# One validated synthetic call
# ---------------------------------------------------------------------------

def test_embedded_jpeg_is_valid_and_small():
    """The embedded fixture is a deterministic 48x48 SOI/EOI JPEG."""
    assert probe.k_synthetic_jpeg.startswith(b"\xff\xd8")
    assert probe.k_synthetic_jpeg.endswith(b"\xff\xd9")
    assert _jpeg_dimensions(probe.k_synthetic_jpeg) == (48, 48)
    assert len(probe.k_synthetic_jpeg) < 2048


def test_one_validated_call_uses_synthetic_text_and_jpeg(tmp_path):
    """Exactly one call, official default, visual JPEG and strict shape schema."""
    sender = _FakeSender()
    outcome, _ = _run(tmp_path, sender, expected_response_model=k_model)

    assert outcome.ok is True
    assert outcome.sent is True
    assert outcome.http_status == 200
    assert outcome.schema_ok is True
    assert outcome.visual_answer_ok is True
    assert outcome.model_checked is True
    assert outcome.model_matched is True
    assert len(sender.calls) == 1

    call = sender.calls[0]
    assert call["api_key"] == k_key
    assert call["approved_base_url"] == protocol.k_default_base_url
    js_body = json.loads(call["request_body"])

    assert js_body["model"] == k_model
    assert js_body["stream"] is False
    assert js_body["store"] is False
    assert js_body["max_output_tokens"] == probe.k_probe_max_output_tokens
    assert probe.k_probe_max_output_tokens == 256
    assert "tools" not in js_body
    assert "previous_response_id" not in js_body
    assert "conversation" not in js_body
    assert "background" not in js_body

    # The prompt lists all allowed labels, but only the image may differ by case.
    js_square = json.loads(probe._build_synthetic_request(
        k_model, probe.k_probe_shape_square))
    js_circle = json.loads(call["request_body"])
    assert js_square["input"][0]["content"].pop() != \
        js_circle["input"][0]["content"].pop()
    assert js_square == js_circle

    lst_content = js_body["input"][0]["content"]
    assert [js_part["type"] for js_part in lst_content] == [
        "input_text", "input_image"]
    str_image_url = lst_content[1]["image_url"]
    str_prefix = "data:image/jpeg;base64,"
    assert str_image_url.startswith(str_prefix)
    assert base64.b64decode(str_image_url[len(str_prefix):]) == \
        probe.k_synthetic_jpeg

    js_format = js_body["text"]["format"]
    assert js_format["type"] == "json_schema"
    assert js_format["name"] == probe.k_probe_schema_name
    assert js_format["strict"] is True
    assert js_format["schema"] == probe.k_probe_schema
    assert js_format["schema"]["properties"]["shape"]["enum"] == \
        list(probe.k_visual_labels)
    assert probe.k_expected_visual_answer in \
        js_format["schema"]["properties"]["shape"]["enum"]
    assert len(call["request_body"]) < 4096

    summary = outcome.format_summary()
    assert probe.k_probe_disclaimer in summary
    assert "schema_ok=1" in summary
    assert "visual_answer_ok=1" in summary
    assert "model_matched=1" in summary
    assert "shape_hint=" not in summary
    for str_forbidden in (k_key, '{"shape":"circle"}',
                          probe.k_expected_visual_answer, "input_tokens",
                          "usage", "data:image"):
        assert str_forbidden not in summary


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
# Zero calls: consent, endpoint approval, key file, parameters
# ---------------------------------------------------------------------------

def test_missing_consent_makes_zero_calls_even_with_missing_key(tmp_path):
    """Without explicit billable consent, no key read and no call."""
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
    """Non-default endpoint needs the operator approval flag."""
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
    """Spoofed or non-canonical roots fail before key load/sender."""
    sender = _FakeSender()
    outcome, _ = _run(
        tmp_path, sender, base_url=str_url, approve_base_url=True)

    assert outcome.error_code == protocol.k_err_invalid_base_url
    assert outcome.sent is False
    assert sender.calls == []


def test_missing_key_file_makes_zero_calls(tmp_path):
    """Missing owner-only key file fails before the sender."""
    sender = _FakeSender()
    outcome, _ = _run(
        tmp_path, sender, key_file=str(tmp_path / "missing.key"))

    assert outcome.error_code == probe.k_err_invalid_key_file
    assert outcome.sent is False
    assert sender.calls == []


def test_insecure_key_file_makes_zero_calls(tmp_path):
    """A group/world-readable key file is rejected by the accepted loader."""
    path = _write_key_file(tmp_path, n_mode=0o644)
    sender = _FakeSender()
    outcome, _ = _run(tmp_path, sender, key_file=str(path))

    assert outcome.error_code == probe.k_err_invalid_key_file
    assert outcome.sent is False
    assert sender.calls == []


@pytest.mark.parametrize("str_model", ["", "latest", "a" * 129])
def test_invalid_model_makes_zero_calls(tmp_path, str_model):
    """Model validation happens before any billable call."""
    sender = _FakeSender()
    outcome, _ = _run(tmp_path, sender, model=str_model)

    assert outcome.error_code == protocol.k_err_invalid_request
    assert outcome.sent is False
    assert sender.calls == []


@pytest.mark.parametrize("value_expected", ["", "a" * 129, 123])
def test_invalid_expected_model_makes_zero_calls(tmp_path, value_expected):
    """Invalid expected-response-model fails before any call."""
    sender = _FakeSender()
    outcome, _ = _run(
        tmp_path, sender, expected_response_model=value_expected)

    assert outcome.error_code == protocol.k_err_invalid_request
    assert outcome.sent is False
    assert sender.calls == []


# ---------------------------------------------------------------------------
# One call, no retry/fallback/switch on transport or parser failure
# ---------------------------------------------------------------------------

def test_transport_429_is_one_call_no_retry(tmp_path):
    """Transport failure is reported without a second call."""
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
    """DNS/TLS/connect not-sent outcomes are not reported as billable sends."""
    sender = _FakeSender(exc=transport.ResponsesTransportError(
        transport.k_err_dns_non_global, "dns",
        outcome=transport.k_outcome_not_sent))
    outcome, _ = _run(tmp_path, sender)

    assert outcome.ok is False
    assert outcome.sent is False
    assert outcome.error_code == transport.k_err_dns_non_global
    assert outcome.schema_ok is None
    assert outcome.visual_answer_ok is None
    assert len(sender.calls) == 1
    assert "sent=0" in outcome.format_summary()


def test_model_mismatch_is_one_call_no_retry(tmp_path):
    """Parser model mismatch does not trigger a second call/switch."""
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
    assert json.loads(sender.calls[0]["request_body"])["model"] == k_model
    summary = outcome.format_summary()
    assert k_model not in summary
    assert k_other_model not in summary
    assert "model_matched=0" in summary
    assert "shape_hint=" not in summary


def test_invalid_output_json_is_one_call_no_retry(tmp_path):
    """Parser JSON failure does not trigger a second call."""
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
    """Provider refusal is reported separately from HTTP/JSON failures."""
    sender = _FakeSender(result=_result(_refusal_envelope()))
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
    assert "visual_answer_ok=" not in summary
    assert "shape_hint=refusal_present" in summary
    assert "model_matched" not in summary


@pytest.mark.parametrize("str_output,str_hint", [
    ('{"shape":"hexagon"}', probe.k_schema_hint_invalid_enum),
    ('{"shape":"circle","extra":1}', probe.k_schema_hint_extra_keys),
    ("{}", probe.k_schema_hint_missing_shape_key),
    ('{"shape":123}', probe.k_schema_hint_wrong_value_type),
])
def test_schema_mismatch_is_one_call(tmp_path, str_output, str_hint):
    """Strict schema mismatch is reported without retry or answer comparison."""
    sender = _FakeSender(result=_result(_envelope(str_output=str_output)))
    outcome, _ = _run(tmp_path, sender)

    assert outcome.ok is False
    assert outcome.sent is True
    assert outcome.error_code == probe.k_err_schema_mismatch
    assert outcome.schema_ok is False
    assert outcome.visual_answer_ok is None
    assert outcome.model_matched is None
    assert outcome.schema_hint == str_hint
    assert len(sender.calls) == 1
    summary = outcome.format_summary()
    assert str_output not in summary
    assert "visual_answer_ok=" not in summary
    assert "shape_hint=" not in summary
    assert f"schema_hint={str_hint}" in summary


def test_schema_observer_is_allowlisted_and_value_free():
    """Every diagnostic is a fixed category, never provider keys or values."""
    assert probe._observe_schema_mismatch({}) == \
        probe.k_schema_hint_missing_shape_key
    assert probe._observe_schema_mismatch({"other": 1}) == \
        probe.k_schema_hint_missing_shape_key
    assert probe._observe_schema_mismatch(
        {"shape": "circle", "extra": "secret"}) == \
        probe.k_schema_hint_extra_keys
    assert probe._observe_schema_mismatch({"shape": 123}) == \
        probe.k_schema_hint_wrong_value_type
    assert probe._observe_schema_mismatch({"shape": "hexagon"}) == \
        probe.k_schema_hint_invalid_enum
    assert probe._observe_schema_mismatch({"shape": "circle"}) == \
        probe.k_schema_hint_valid
    for str_hint in (
            probe.k_schema_hint_missing_shape_key,
            probe.k_schema_hint_extra_keys,
            probe.k_schema_hint_wrong_value_type,
            probe.k_schema_hint_invalid_enum,
            probe.k_schema_hint_valid):
        assert str_hint in probe.k_allowed_schema_hints


def test_wrong_visual_answer_is_distinct_from_schema_mismatch(tmp_path):
    """Valid enum but wrong local answer is not a schema failure."""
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
    assert probe.k_expected_visual_answer not in summary


def test_second_synthetic_shape_is_opt_in_square(tmp_path):
    """The square variant is distinct, explicitly selected, and sent once."""
    assert probe.k_synthetic_square_jpeg.startswith(b"\xff\xd8")
    assert probe.k_synthetic_square_jpeg.endswith(b"\xff\xd9")
    assert _jpeg_dimensions(probe.k_synthetic_square_jpeg) == (48, 48)
    assert len(probe.k_synthetic_square_jpeg) < 2048
    assert probe.k_synthetic_square_jpeg != probe.k_synthetic_jpeg

    sender = _FakeSender(
        result=_result(_envelope(str_output='{"shape":"square"}')))
    outcome, _ = _run(
        tmp_path, sender,
        shape=probe.k_probe_shape_square,
        expected_response_model=k_model)

    assert outcome.ok is True
    assert outcome.sent is True
    assert outcome.schema_ok is True
    assert outcome.visual_answer_ok is True
    assert outcome.schema_hint is None
    assert len(sender.calls) == 1

    js_body = json.loads(sender.calls[0]["request_body"])
    lst_content = js_body["input"][0]["content"]
    assert [js_part["type"] for js_part in lst_content] == [
        "input_text", "input_image"]
    str_prefix = "data:image/jpeg;base64,"
    assert base64.b64decode(
        lst_content[1]["image_url"][len(str_prefix):]) == \
        probe.k_synthetic_square_jpeg

    # Same prompt/schema for both variants; only the image differs.
    js_circle = json.loads(probe._build_synthetic_request(
        k_model, probe.k_probe_shape_circle))
    assert js_body["instructions"] == js_circle["instructions"]
    assert lst_content[0] == js_circle["input"][0]["content"][0]
    assert js_body["text"] == js_circle["text"]
    assert len(sender.calls) == 1


def test_square_variant_wrong_answer_is_visual_mismatch(tmp_path):
    """A square image answered as circle fails local comparison, not schema."""
    sender = _FakeSender(
        result=_result(_envelope(str_output='{"shape":"circle"}')))
    outcome, _ = _run(
        tmp_path, sender,
        shape=probe.k_probe_shape_square,
        expected_response_model=k_model)

    assert outcome.ok is False
    assert outcome.error_code == probe.k_err_visual_mismatch
    assert outcome.schema_ok is True
    assert outcome.visual_answer_ok is False
    assert outcome.schema_hint is None
    assert len(sender.calls) == 1
    summary = outcome.format_summary()
    assert "schema_ok=1" in summary
    assert "visual_answer_ok=0" in summary
    assert '"circle"' not in summary


@pytest.mark.parametrize("value_shape", [
    "triangle", "", "Circle", None, 123,
])
def test_invalid_shape_makes_zero_calls(tmp_path, value_shape):
    """Only the two embedded synthetic variants are accepted."""
    sender = _FakeSender()
    outcome, _ = _run(tmp_path, sender, shape=value_shape)

    assert outcome.error_code == protocol.k_err_invalid_request
    assert outcome.sent is False
    assert sender.calls == []


def test_prompt_names_key_and_allowed_values_without_singling_answer():
    """Both prompts name `shape` and the full enum exactly once per value."""
    for str_text in (probe.k_probe_text, probe.k_probe_instructions):
        assert '"shape"' in str_text
        for str_label in probe.k_visual_labels:
            assert f'"{str_label}"' in str_text
            # One mention means the answer is not additionally singled out.
            assert str_text.count(str_label) == 1
        str_lower = str_text.lower()
        assert "the answer is" not in str_lower
        assert 'answer":"' not in str_lower


@pytest.mark.parametrize("str_shape", probe.k_supported_probe_shapes)
def test_both_shapes_redact_raw_output_and_send_once(tmp_path, str_shape):
    """Fake-only run per shape: one call, fixed diagnostics, no raw output."""
    str_raw = '{"shape":"raw-sentinel-value"}'
    sender = _FakeSender(result=_result(_envelope(str_output=str_raw)))
    outcome, _ = _run(tmp_path, sender, shape=str_shape)

    assert len(sender.calls) == 1
    assert outcome.error_code == probe.k_err_schema_mismatch
    assert outcome.schema_hint == probe.k_schema_hint_invalid_enum

    summary = outcome.format_summary()
    assert "raw-sentinel-value" not in summary
    assert str_raw not in summary
    assert f"schema_hint={probe.k_schema_hint_invalid_enum}" in summary

    # The fake sender sees fixed arguments only; no raw provider output or
    # headers are passed through to the caller.
    call = sender.calls[0]
    assert set(call) == {"api_key", "request_body", "approved_base_url"}
    assert b"raw-sentinel-value" not in call["request_body"]
    assert "raw-sentinel-value" not in call["request_body"].decode("utf-8")


def test_default_output_mode_is_json_schema(tmp_path):
    """Default library path keeps the strict text.format JSON Schema."""
    js_body = json.loads(probe._build_synthetic_request(k_model))
    assert probe.k_output_mode_json_schema == "json_schema"
    assert js_body["text"]["format"]["type"] == "json_schema"
    assert js_body["store"] is False
    assert js_body["stream"] is False

    sender = _FakeSender()
    outcome, _ = _run(tmp_path, sender)
    assert outcome.output_mode == probe.k_output_mode_json_schema
    assert "output_mode=json_schema" in outcome.format_summary()
    assert len(sender.calls) == 1
    assert "text" in json.loads(sender.calls[0]["request_body"])


def test_prompt_json_mode_omits_only_text_and_keeps_store():
    """Explicit prompt_json reuses the request minus text.format; store stays."""
    b_default = probe._build_synthetic_request(k_model)
    b_prompt = probe._build_synthetic_request(
        k_model, probe.k_probe_shape_circle, probe.k_output_mode_prompt_json)

    js_default = json.loads(b_default)
    js_prompt = json.loads(b_prompt)
    str_text = js_default.pop("text")
    assert str_text["format"]["type"] == "json_schema"
    assert js_prompt == js_default
    assert "text" not in js_prompt
    assert js_prompt["store"] is False
    assert js_prompt["stream"] is False
    assert js_prompt["max_output_tokens"] == 256
    assert len(b_prompt) <= len(b_default)
    assert len(b_prompt) < 4096


def test_prompt_json_full_probe_still_checks_schema_and_answer(tmp_path):
    """prompt_json keeps the same strict local schema/answer comparison."""
    sender = _FakeSender(result=_result(_envelope(str_output='{"shape":"circle"}')))
    outcome, _ = _run(
        tmp_path, sender,
        output_mode=probe.k_output_mode_prompt_json,
        expected_response_model=k_model)

    assert outcome.ok is True
    assert outcome.sent is True
    assert outcome.schema_ok is True
    assert outcome.visual_answer_ok is True
    assert outcome.output_mode == probe.k_output_mode_prompt_json
    assert len(sender.calls) == 1
    js_body = json.loads(sender.calls[0]["request_body"])
    assert "text" not in js_body
    assert js_body["store"] is False
    summary = outcome.format_summary()
    assert "output_mode=prompt_json" in summary
    assert "schema_ok=1" in summary
    assert "visual_answer_ok=1" in summary


@pytest.mark.parametrize("str_output,str_hint", [
    ('{"shape":"hexagon"}', probe.k_schema_hint_invalid_enum),
    ('{"shape":"circle","extra":1}', probe.k_schema_hint_extra_keys),
])
def test_prompt_json_schema_mismatch_is_one_call(
        tmp_path, str_output, str_hint):
    """No fallback to json_schema; mismatch is fixed and sends once."""
    sender = _FakeSender(result=_result(_envelope(str_output=str_output)))
    outcome, _ = _run(
        tmp_path, sender, output_mode=probe.k_output_mode_prompt_json)

    assert outcome.ok is False
    assert outcome.error_code == probe.k_err_schema_mismatch
    assert outcome.schema_ok is False
    assert outcome.schema_hint == str_hint
    assert outcome.output_mode == probe.k_output_mode_prompt_json
    assert len(sender.calls) == 1
    assert "text" not in json.loads(sender.calls[0]["request_body"])
    summary = outcome.format_summary()
    assert str_output not in summary
    assert f"schema_hint={str_hint}" in summary


@pytest.mark.parametrize("value_mode", [
    "json", "prompt", "", "JSON_SCHEMA", None, 123,
])
def test_invalid_output_mode_makes_zero_calls(tmp_path, value_mode):
    """Only the two explicit output contracts are accepted."""
    sender = _FakeSender()
    outcome, _ = _run(tmp_path, sender, output_mode=value_mode)

    assert outcome.error_code == protocol.k_err_invalid_request
    assert outcome.sent is False
    assert sender.calls == []


def test_request_headers_are_fixed_and_carry_no_probe_output():
    """The one canonical header block never contains schema/output values."""
    b_wire = transport._build_http_request(
        k_key, b'{"shape":"raw-sentinel-value"}',
        "api.openai.com", "/v1/responses")
    b_head, b_body = b_wire.split(b"\r\n\r\n", 1)
    str_head = b_head.decode("ascii")

    assert str_head.splitlines()[0] == "POST /v1/responses HTTP/1.1"
    assert "Content-Type: application/json" in str_head
    assert "Authorization: Bearer " + k_key in str_head
    assert "Connection: close" in str_head
    for str_forbidden in (
            "raw-sentinel-value", "shape", "output_text", "circle",
            "provider", "usage"):
        assert str_forbidden not in str_head
    assert b_body == b'{"shape":"raw-sentinel-value"}'


def test_observer_valid_responses_shape_and_bounds():
    """Observer recognizes a valid shape and enforces its own read cap."""
    assert probe._observe_response_shape(_envelope()) == "valid_responses_shape"
    assert probe._observe_response_shape(b"not-json") == "body_not_json"
    assert probe._observe_response_shape(b"{}") == "empty_json_object"
    assert probe._observe_response_shape(
        b"x" * 100, n_max_bytes=8) == "body_too_large"


def test_chat_completions_shape_hint_and_independent_model_match(tmp_path):
    """2xx Chat shape is rejected but model string is independently observed."""
    b_body = _json_bytes({
        "id": "chatcmpl-1",
        "object": "chat.completion",
        "model": k_model,
        "choices": [{
            "index": 0,
            "message": {
                "role": "assistant",
                "content": "synthetic-secret-content",
            },
            "finish_reason": "stop",
        }],
    })
    sender = _FakeSender(result=_result(b_body))
    outcome, _ = _run(tmp_path, sender, expected_response_model=k_model)

    assert outcome.error_code == protocol.k_err_invalid_envelope
    assert outcome.sent is True
    assert outcome.schema_ok is False
    assert outcome.visual_answer_ok is None
    assert outcome.shape_hint == "chat_completions_shape"
    assert outcome.model_checked is True
    assert outcome.model_matched is True
    assert len(sender.calls) == 1
    summary = outcome.format_summary()
    assert "shape_hint=chat_completions_shape" in summary
    assert "model_matched=1" in summary
    assert "synthetic-secret-content" not in summary


def test_chat_completions_without_model_does_not_claim_match(tmp_path):
    """A parser failure without an observed model must not claim model match."""
    b_body = _json_bytes({
        "object": "chat.completion",
        "choices": [{
            "index": 0,
            "message": {"role": "assistant", "content": "x"},
        }],
    })
    sender = _FakeSender(result=_result(b_body))
    outcome, _ = _run(tmp_path, sender, expected_response_model=k_model)

    assert outcome.error_code == protocol.k_err_invalid_envelope
    assert outcome.shape_hint == "chat_completions_shape"
    assert outcome.model_checked is True
    assert outcome.model_matched is None
    summary = outcome.format_summary()
    assert "shape_hint=chat_completions_shape" in summary
    assert "model_matched" not in summary


def test_empty_json_wrapper_hint(tmp_path):
    """Empty JSON wrapper yields a structural hint, not a model match."""
    sender = _FakeSender(result=_result(b"{}"))
    outcome, _ = _run(tmp_path, sender, expected_response_model=k_model)

    assert outcome.error_code == protocol.k_err_invalid_envelope
    assert outcome.shape_hint == "empty_json_object"
    assert outcome.model_checked is True
    assert outcome.model_matched is None
    summary = outcome.format_summary()
    assert "shape_hint=empty_json_object" in summary
    assert "model_matched" not in summary


def test_top_level_not_object_hint(tmp_path):
    """A top-level array/string is reported as not an object."""
    sender = _FakeSender(result=_result(b"[]"))
    outcome, _ = _run(tmp_path, sender, expected_response_model=k_model)

    assert outcome.error_code == protocol.k_err_invalid_envelope
    assert outcome.shape_hint == "top_level_not_object"
    assert outcome.model_matched is None


def test_missing_status_hint(tmp_path):
    """Missing envelope status is distinct from a wrong answer."""
    b_body = _json_bytes({
        "object": "response",
        "model": k_model,
        "output": [],
    })
    sender = _FakeSender(result=_result(b_body))
    outcome, _ = _run(tmp_path, sender, expected_response_model=k_model)

    assert outcome.error_code == protocol.k_err_invalid_envelope
    assert outcome.shape_hint == "status_missing_or_invalid"
    assert outcome.model_matched is True
    assert "shape_hint=status_missing_or_invalid" in \
        outcome.format_summary()


def test_output_wrong_type_hint(tmp_path):
    """Non-list output is reported without inspecting provider values."""
    b_body = _json_bytes({
        "object": "response",
        "status": "completed",
        "model": k_model,
        "output": {},
    })
    sender = _FakeSender(result=_result(b_body))
    outcome, _ = _run(tmp_path, sender, expected_response_model=k_model)

    assert outcome.error_code == protocol.k_err_invalid_envelope
    assert outcome.shape_hint == "output_not_list"
    assert outcome.model_matched is True


def test_assistant_item_status_missing_hint(tmp_path):
    """Missing assistant message status is called out structurally."""
    b_body = _json_bytes({
        "object": "response",
        "status": "completed",
        "model": k_model,
        "output": [{
            "type": "message",
            "role": "assistant",
            "content": [],
        }],
    })
    sender = _FakeSender(result=_result(b_body))
    outcome, _ = _run(tmp_path, sender, expected_response_model=k_model)

    assert outcome.error_code == protocol.k_err_invalid_envelope
    assert outcome.shape_hint == "assistant_item_status_missing"
    assert outcome.model_matched is True


def test_approved_r4_probe_accepts_completed_response_without_assistant_status(tmp_path):
    b_body = _json_bytes({
        "object": "response", "status": "completed", "model": k_model,
        "output": [{"type": "message", "role": "assistant", "content": [{
            "type": "output_text", "text": '{"shape":"circle"}',
        }]}],
    })
    sender = _FakeSender(result=_result(b_body))
    outcome, _ = _run(tmp_path, sender, base_url=protocol.k_approved_r4codes_base_url,
                      approve_base_url=True, expected_response_model=k_model)
    assert outcome.ok and outcome.visual_answer_ok and outcome.model_matched
    assert len(sender.calls) == 1


def test_wrong_content_hint(tmp_path):
    """Wrong content part type is hinted without printing its text."""
    b_body = _json_bytes({
        "object": "response",
        "status": "completed",
        "model": k_model,
        "output": [{
            "type": "message",
            "status": "completed",
            "role": "assistant",
            "content": [{
                "type": "input_text",
                "text": "synthetic-secret-content",
            }],
        }],
    })
    sender = _FakeSender(result=_result(b_body))
    outcome, _ = _run(tmp_path, sender, expected_response_model=k_model)

    assert outcome.error_code == protocol.k_err_unsupported_output
    assert outcome.shape_hint == "content_part_wrong_type"
    assert outcome.model_matched is True
    assert "synthetic-secret-content" not in outcome.format_summary()


def test_malformed_model_hint(tmp_path):
    """Malformed model is hinted and never reported as matched."""
    b_body = _json_bytes({
        "object": "response",
        "status": "completed",
        "model": 123,
        "output": [],
    })
    sender = _FakeSender(result=_result(b_body))
    outcome, _ = _run(tmp_path, sender, expected_response_model=k_model)

    assert outcome.error_code == protocol.k_err_invalid_envelope
    assert outcome.shape_hint == "model_missing_or_invalid"
    assert outcome.model_checked is True
    assert outcome.model_matched is None
    summary = outcome.format_summary()
    assert "shape_hint=model_missing_or_invalid" in summary
    assert "model_matched" not in summary


def test_strict_codec_rejected_shape_hint(tmp_path):
    """Strict duplicate-key rejection keeps a valid-shape structural hint."""
    b_body = (
        b'{"object":"response","status":"completed","status":"completed",'
        b'"model":"' + k_model.encode("ascii") + b'","output":[{"type":"message",'
        b'"status":"completed","role":"assistant","content":'
        b'[{"type":"output_text","text":"{}"}]}]}'
    )
    sender = _FakeSender(result=_result(b_body))
    outcome, _ = _run(tmp_path, sender, expected_response_model=k_model)

    assert outcome.error_code == protocol.k_err_duplicate_key
    assert outcome.shape_hint == "strict_codec_rejected_shape"
    assert outcome.model_matched is True


def test_environment_key_is_ignored(tmp_path, monkeypatch):
    """The key comes only from --key-file, never the environment."""
    monkeypatch.setenv("OPENAI_API_KEY", "sk-environment-secret")
    sender = _FakeSender()
    outcome, _ = _run(tmp_path, sender)

    assert outcome.ok is True
    assert sender.calls[0]["api_key"] == k_key
    assert b"sk-environment-secret" not in sender.calls[0]["request_body"]


# ---------------------------------------------------------------------------
# CLI surface
# ---------------------------------------------------------------------------

def test_main_missing_consent_makes_zero_calls(tmp_path, monkeypatch, capsys):
    """CLI without consent prints a static failure and sends nothing."""
    path = _write_key_file(tmp_path)
    sender = _FakeSender()
    monkeypatch.setattr(probe.transport, "send_responses_request", sender)

    n_rc = probe.main(["--key-file", str(path), "--model", k_model])

    captured = capsys.readouterr()
    assert n_rc == 2
    assert sender.calls == []
    assert "error_code=probe_consent_required" in captured.out
    assert "sent=0" in captured.out
    assert probe.k_probe_disclaimer in captured.out
    assert k_key not in captured.out + captured.err


def test_main_success_one_call(tmp_path, monkeypatch, capsys):
    """CLI success prints only static capability fields."""
    path = _write_key_file(tmp_path)
    sender = _FakeSender()
    monkeypatch.setattr(probe.transport, "send_responses_request", sender)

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
    assert "http_status=200" in captured.out
    assert "schema_ok=1" in captured.out
    assert "visual_answer_ok=1" in captured.out
    assert "model_matched=1" in captured.out
    assert probe.k_probe_disclaimer in captured.out
    assert k_key not in captured.out + captured.err


@pytest.mark.parametrize("str_shape,b_image", [
    (probe.k_probe_shape_circle, probe.k_synthetic_jpeg),
    (probe.k_probe_shape_square, probe.k_synthetic_square_jpeg),
])
def test_main_shape_variants_full_probe_once(
        tmp_path, monkeypatch, capsys, str_shape, b_image):
    """CLI --shape selects one embedded image and still sends exactly once."""
    path = _write_key_file(tmp_path)
    sender = _FakeSender(
        result=_result(_envelope(str_output=f'{{"shape":"{str_shape}"}}')))
    monkeypatch.setattr(probe.transport, "send_responses_request", sender)

    n_rc = probe.main([
        "--key-file", str(path),
        "--model", k_model,
        "--shape", str_shape,
        "--confirm-billable-synthetic",
        "--expected-response-model", k_model,
    ])

    captured = capsys.readouterr()
    assert n_rc == 0
    assert len(sender.calls) == 1
    assert "status=ok" in captured.out
    assert "schema_ok=1" in captured.out
    assert "visual_answer_ok=1" in captured.out
    assert "model_matched=1" in captured.out
    assert k_key not in captured.out + captured.err

    js_body = json.loads(sender.calls[0]["request_body"])
    str_image_url = js_body["input"][0]["content"][1]["image_url"]
    str_prefix = "data:image/jpeg;base64,"
    assert base64.b64decode(
        str_image_url[len(str_prefix):]) == b_image
    assert js_body["instructions"] == probe.k_probe_instructions
    assert js_body["input"][0]["content"][0]["text"] == probe.k_probe_text
    assert js_body["max_output_tokens"] == 256


@pytest.mark.parametrize("str_shape", probe.k_supported_probe_shapes)
def test_main_prompt_json_mode_full_probe_once(
        tmp_path, monkeypatch, capsys, str_shape):
    """CLI prompt_json is explicit, sends once, and drops only text.format."""
    path = _write_key_file(tmp_path)
    sender = _FakeSender(
        result=_result(_envelope(str_output=f'{{"shape":"{str_shape}"}}')))
    monkeypatch.setattr(probe.transport, "send_responses_request", sender)

    n_rc = probe.main([
        "--key-file", str(path),
        "--model", k_model,
        "--shape", str_shape,
        "--output-mode", probe.k_output_mode_prompt_json,
        "--confirm-billable-synthetic",
        "--expected-response-model", k_model,
    ])

    captured = capsys.readouterr()
    assert n_rc == 0
    assert len(sender.calls) == 1
    assert "status=ok" in captured.out
    assert "output_mode=prompt_json" in captured.out
    assert "schema_ok=1" in captured.out
    assert "visual_answer_ok=1" in captured.out
    js_body = json.loads(sender.calls[0]["request_body"])
    assert "text" not in js_body
    assert js_body["store"] is False
    assert js_body["stream"] is False
    assert js_body["max_output_tokens"] == 256
    assert js_body["instructions"] == probe.k_probe_instructions
    assert js_body["input"][0]["content"][0]["text"] == probe.k_probe_text


def test_main_rejects_invalid_output_mode_without_echo(
        tmp_path, monkeypatch, capsys):
    """An unsupported --output-mode exits before any key read or send."""
    path = _write_key_file(tmp_path)
    sender = _FakeSender()
    monkeypatch.setattr(probe.transport, "send_responses_request", sender)

    with pytest.raises(SystemExit) as exc_info:
        probe.main([
            "--key-file", str(path),
            "--model", k_model,
            "--output-mode", "raw-sentinel-mode",
            "--confirm-billable-synthetic",
        ])

    captured = capsys.readouterr()
    assert exc_info.value.code == 2
    assert "raw-sentinel-mode" not in captured.out + captured.err
    assert sender.calls == []


def test_main_rejects_invalid_shape_without_echo(tmp_path, monkeypatch, capsys):
    """An unsupported --shape exits before any key read or provider call."""
    path = _write_key_file(tmp_path)
    sender = _FakeSender()
    monkeypatch.setattr(probe.transport, "send_responses_request", sender)

    with pytest.raises(SystemExit) as exc_info:
        probe.main([
            "--key-file", str(path),
            "--model", k_model,
            "--shape", "raw-sentinel-shape",
            "--confirm-billable-synthetic",
        ])

    captured = capsys.readouterr()
    assert exc_info.value.code == 2
    assert "raw-sentinel-shape" not in captured.out + captured.err
    assert sender.calls == []


def test_main_r4codes_requires_approval_then_calls_once(
        tmp_path, monkeypatch, capsys):
    """CLI enforces the approval flag and then uses the r4 binding once."""
    path = _write_key_file(tmp_path)
    sender = _FakeSender()
    monkeypatch.setattr(probe.transport, "send_responses_request", sender)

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
    """Unknown --api-key argv is not echoed and triggers no call."""
    path = _write_key_file(tmp_path)
    sender = _FakeSender()
    monkeypatch.setattr(probe.transport, "send_responses_request", sender)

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
    """No debug/raw/introspection flags are accepted."""
    path = _write_key_file(tmp_path)
    with pytest.raises(SystemExit) as exc_info:
        probe.main(["--key-file", str(path), "--model", k_model, str_flag])
    assert exc_info.value.code == 2


def test_probe_does_not_enable_live_service():
    """The probe is a tool, not a live-service switch."""
    assert transport.k_live_enabled is False
