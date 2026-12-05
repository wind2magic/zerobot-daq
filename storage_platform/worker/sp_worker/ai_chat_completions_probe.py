"""Operator-run synthetic visual probe for Chat Completions.

This is a manual diagnostic tool, not a production Worker path and not a
platform task/robots pipeline. It makes at most one synthetic
`/v1/chat/completions` call when every safety condition is met:

- the key is read only from an owner-only `--key-file` (existing transport
  loader), never from argv or the environment; the operator must use the key
  file belonging to the selected endpoint binding, and the probe never swaps
  keys or endpoints;
- the endpoint is canonical and, for the approved third-party alternative
  `https://api.r4.codes/v1`, requires explicit `--approve-base-url`;
- `--model` is explicit, `--confirm-billable-synthetic` is required, and no
  retry/model/protocol/endpoint fallback is performed. In particular,
  `--output-mode json_schema` is the default and `json_object`/`prompt_json`
  are explicit opt-ins; a schema failure never resends under another mode.
  `prompt_json` omits `response_format` entirely and relies on the same prompt,
  while applying the same strict local JSON/schema validation;
- the request reuses the Responses probe's deterministic 48x48 JPEG, brief
  text, closed four-shape schema, and prompt. The wire is Chat-specific:
  `messages` with a `text` part and an `image_url` part whose `url` is an
  inline JPEG data URL, `response_format` in Chat form except in `prompt_json`
  mode where it is omitted, `stream=false`, `store=false`, and the
  named-gateway `max_tokens=256` budget (not `max_completion_tokens`), with no
  tools/tool_choice;
- the response must be a bounded strict UTF-8/JSON envelope with exactly one
  choice at integer index 0, `object=chat.completion`, no non-null top-level
  `error`, `finish_reason=stop`, an assistant message with a non-empty string
  `content`, no refusal/tool/function output, and the exact expected model
  when requested. The content is parsed as exactly one strict
  JSON object with the closed `{"shape": <enum>}` schema; the expected visual
  answer is compared locally only;
- on strict parser failure, a bounded structural `shape_hint`; on a parsed
  output that misses the tiny schema, an allowlisted `schema_hint` uses fixed
  strings (no provider values/body/PII). `model_matched` is only printed when
  positively checked, never guessed.

Output is a fixed, allowlisted status/short-capability line. It never prints
the provider body, prompt/input, token/key, usage, or arbitrary provider text.
The probe does not exercise the platform task workflow, real corpora/project
paths, or robot accuracy. It does not enable `k_live_enabled` or alter any
service.
"""

from __future__ import annotations

import argparse
import base64
import json
import sys
from dataclasses import dataclass
from typing import Any, Callable, Dict, Optional

from . import ai_responses_probe as responses_probe
from . import ai_responses_protocol as protocol
from . import ai_responses_transport as transport

# Reuse the accepted Responses probe fixtures verbatim: same synthetic images,
# labels, closed schema, and prompt, so a protocol comparison changes only the
# wire envelope and not the task the model is asked to answer.
k_visual_labels = responses_probe.k_visual_labels
k_probe_schema = responses_probe.k_probe_schema
k_probe_schema_name = responses_probe.k_probe_schema_name
k_probe_text = responses_probe.k_probe_text
k_probe_instructions = responses_probe.k_probe_instructions
k_probe_shape_circle = responses_probe.k_probe_shape_circle
k_probe_shape_square = responses_probe.k_probe_shape_square
k_supported_probe_shapes = responses_probe.k_supported_probe_shapes
k_expected_visual_answers = responses_probe.k_expected_visual_answers
k_probe_disclaimer = responses_probe.k_probe_disclaimer

# Explicit output modes for this probe. There is no implicit mode switch: the
# operator chooses one, and the probe never resends under another mode.
# `prompt_json` omits `response_format` for gateways that only advertise the
# prompt-based JSON mode; it uses the identical prompt and local validation.
k_output_mode_json_schema = "json_schema"
k_output_mode_json_object = "json_object"
k_output_mode_prompt_json = "prompt_json"
k_supported_output_modes = (
    k_output_mode_json_schema,
    k_output_mode_json_object,
    k_output_mode_prompt_json,
)

# Named-gateway choice for this probe: Chat's `max_tokens` field, bounded to
# the same small output budget as the Responses probe.
k_chat_max_tokens = 256

# Probe-local static error codes; protocol/transport codes are reused when
# they are already stable and secret-free.
k_err_consent_required = "probe_consent_required"
k_err_approval_required = "probe_approval_required"
k_err_invalid_key_file = "probe_invalid_key_file"
k_err_schema_mismatch = "probe_schema_mismatch"
k_err_visual_mismatch = "probe_visual_mismatch"
k_err_probe_failed = "probe_failed"

k_allowed_error_codes = frozenset(
    set(responses_probe.k_allowed_error_codes)
    | {
        k_err_consent_required,
        k_err_approval_required,
        k_err_invalid_key_file,
        k_err_schema_mismatch,
        k_err_visual_mismatch,
        k_err_probe_failed,
    }
)

# Structural hints are fixed strings only. The Responses-only hints are kept in
# the allowlist so a cross-protocol body can still be reported precisely.
k_allowed_shape_hints = frozenset(
    set(responses_probe.k_allowed_shape_hints)
    | {
        "responses_shape",
        "error_present",
        "object_marker_missing",
        "object_marker_invalid",
        "model_missing_or_invalid",
        "choices_not_list",
        "choice_count_not_one",
        "choice_not_object",
        "choice_index_not_integer",
        "choice_index_not_zero",
        "message_not_object",
        "assistant_role_missing_or_wrong",
        "refusal_present",
        "tool_output_present",
        "function_output_present",
        "finish_reason_missing_or_invalid",
        "finish_reason_not_stop",
        "content_not_string",
        "content_empty",
        "valid_chat_shape",
    }
)

# Reuse the accepted tiny-schema diagnostics from the Responses probe.
k_allowed_schema_hints = responses_probe.k_allowed_schema_hints
_observe_schema_mismatch = responses_probe._observe_schema_mismatch

_jpeg_data_url_prefix = "data:image/jpeg;base64,"


@dataclass(frozen=True)
class ChatCompletionsResult:
    """Bounded parse result for one Chat Completions envelope.

    Attributes:
        output: The single assistant `content` parsed as a JSON object; no
            platform semantic validation has been applied.
        model: The model string declared by the response.
        response_id: The response id when present, otherwise None.
        finish_reason: The single choice's `finish_reason` (always `stop` here).
    """

    output: Dict[str, Any]
    model: str
    response_id: Optional[str]
    finish_reason: str


@dataclass(frozen=True)
class ChatProbeOutcome:
    """Secret-free result of one Chat Completions probe attempt.

    Attributes:
        ok: Whether the synthetic envelope and tiny schema were accepted.
        sent: Whether a billable provider call was attempted.
        output_mode: The selected `json_schema`/`json_object`/`prompt_json`
            mode.
        http_status: HTTP status when a response was received.
        error_code: Stable allowlisted error code when `ok` is False.
        schema_ok: Fixed-schema result when the response body was parsed.
        visual_answer_ok: Local expected-answer comparison when schema passed.
        shape_hint: Allowlisted structural hint when strict parsing failed.
        schema_hint: Allowlisted tiny-schema mismatch category, never a value.
        model_checked: Whether `--expected-response-model` was supplied.
        model_matched: Model comparison result only when positively checked.
    """

    ok: bool
    sent: bool
    output_mode: str = k_output_mode_json_schema
    http_status: Optional[int] = None
    error_code: Optional[str] = None
    schema_ok: Optional[bool] = None
    visual_answer_ok: Optional[bool] = None
    shape_hint: Optional[str] = None
    schema_hint: Optional[str] = None
    model_checked: bool = False
    model_matched: Optional[bool] = None

    def format_summary(self) -> str:
        """Return a fixed allowlisted summary line plus the probe disclaimer."""
        lst_parts = [
            f"status={'ok' if self.ok else 'error'}",
            f"sent={1 if self.sent else 0}",
        ]
        if self.output_mode in k_supported_output_modes:
            lst_parts.append(f"output_mode={self.output_mode}")
        if (isinstance(self.http_status, int)
                and not isinstance(self.http_status, bool)
                and 100 <= self.http_status <= 599):
            lst_parts.append(f"http_status={self.http_status}")
        if not self.ok:
            lst_parts.append(f"error_code={_safe_error_code(self.error_code)}")
        if self.schema_ok is not None:
            lst_parts.append(f"schema_ok={1 if self.schema_ok else 0}")
        if self.visual_answer_ok is not None:
            lst_parts.append(
                f"visual_answer_ok={1 if self.visual_answer_ok else 0}")
        if (self.shape_hint is not None
                and self.shape_hint in k_allowed_shape_hints):
            lst_parts.append(f"shape_hint={self.shape_hint}")
        if (self.schema_hint is not None
                and self.schema_hint in k_allowed_schema_hints):
            lst_parts.append(f"schema_hint={self.schema_hint}")
        if self.model_checked and self.model_matched is not None:
            lst_parts.append(f"model_matched={1 if self.model_matched else 0}")
        return "probe: " + " ".join(lst_parts) + "\n" + k_probe_disclaimer


def _safe_error_code(str_code: object) -> str:
    """Never emit an unexpected/provider-influenced code."""
    if isinstance(str_code, str) and str_code in k_allowed_error_codes:
        return str_code
    return k_err_probe_failed


def _validate_model(value: object) -> str:
    """Validate the explicit request model before any billable call."""
    if type(value) is not str or not value.strip():
        raise ValueError("model must be a non-empty string")
    if len(value) > protocol.k_max_model_chars:
        raise ValueError("model is too long")
    if "latest" in value.strip().lower().split("-"):
        raise ValueError("model must be an explicit non-latest ID")
    try:
        value.encode("utf-8")
    except UnicodeEncodeError:
        raise ValueError("model is not valid UTF-8") from None
    return value


def _validate_expected_model(value: object) -> Optional[str]:
    """Validate the optional expected model before any billable call."""
    return responses_probe._validate_expected_model(value)


def _validate_output_mode(value: object) -> str:
    """Validate the explicitly selected output mode (never auto-switch)."""
    if type(value) is not str or value not in k_supported_output_modes:
        raise ValueError("output mode is not supported")
    return value


def _validate_probe_shape(value: object) -> str:
    """Validate the explicitly selected synthetic image variant."""
    return responses_probe._validate_probe_shape(value)


def _require_bounded_int(str_name: str, value: object,
                         n_min: int, n_max: int) -> int:
    """Validate an integer in range; bool is not an integer."""
    if isinstance(value, bool) or not isinstance(value, int):
        raise ValueError(f"{str_name} must be an integer")
    if not n_min <= value <= n_max:
        raise ValueError(f"{str_name} is out of range")
    return value


def _synthetic_image_for_shape(str_shape: str) -> bytes:
    """Return the reused deterministic JPEG for the selected variant only."""
    return responses_probe._synthetic_image_for_shape(str_shape)


def _chat_response_format(str_output_mode: str) -> Optional[Dict[str, Any]]:
    """Build the Chat-form output constraint, or None for prompt_json."""
    if str_output_mode == k_output_mode_prompt_json:
        return None
    if str_output_mode == k_output_mode_json_object:
        return {"type": "json_object"}
    return {
        "type": "json_schema",
        "json_schema": {
            "name": k_probe_schema_name,
            "strict": True,
            "schema": k_probe_schema,
        },
    }


def build_chat_completions_request(
    *,
    model: str,
    shape: str = k_probe_shape_circle,
    output_mode: str = k_output_mode_json_schema,
    max_tokens: int = k_chat_max_tokens,
    max_payload_bytes: int = protocol.k_max_payload_bytes,
) -> bytes:
    """Build the one tiny text+JPEG Chat Completions request for one variant.

    Args:
        model: Explicit model id; rejects `latest`, length 1..128.
        shape: Explicit synthetic variant; default circle, opt-in square.
        output_mode: Explicit `json_schema` (default), `json_object`, or
            `prompt_json` (omits `response_format`).
        max_tokens: Chat output budget; 1..32768, default 256.
        max_payload_bytes: Final UTF-8 JSON byte limit; cannot exceed 32 MiB.

    Returns:
        Compact UTF-8 JSON request bytes; no Authorization or platform session.

    Raises:
        ValueError: Invalid parameters or the encoded request is too large.
    """
    str_model = _validate_model(model)
    str_shape = _validate_probe_shape(shape)
    str_output_mode = _validate_output_mode(output_mode)
    n_max_tokens = _require_bounded_int(
        "max_tokens", max_tokens, 1, protocol.k_max_output_tokens)
    n_payload_limit = _require_bounded_int(
        "max_payload_bytes", max_payload_bytes, 1, protocol.k_max_payload_bytes)

    b_jpeg = _synthetic_image_for_shape(str_shape)
    try:
        str_image_url = _jpeg_data_url_prefix + \
            base64.b64encode(b_jpeg).decode("ascii")
    except (TypeError, ValueError):
        raise ValueError("synthetic image is not encodable") from None

    js_payload: Dict[str, Any] = {
        "model": str_model,
        "stream": False,
        "store": False,
        "messages": [
            {"role": "system", "content": k_probe_instructions},
            {
                "role": "user",
                "content": [
                    {"type": "text", "text": k_probe_text},
                    {
                        "type": "image_url",
                        "image_url": {
                            "url": str_image_url,
                            "detail": "low",
                        },
                    },
                ],
            },
        ],
        "max_tokens": n_max_tokens,
    }
    js_response_format = _chat_response_format(str_output_mode)
    if js_response_format is not None:
        js_payload["response_format"] = js_response_format

    try:
        b_body = json.dumps(
            js_payload, ensure_ascii=False, separators=(",", ":"),
            allow_nan=False,
        ).encode("utf-8")
    except (TypeError, ValueError, UnicodeEncodeError, RecursionError):
        raise ValueError("request is not finite JSON") from None
    if len(b_body) > n_payload_limit:
        raise ValueError("encoded request exceeds payload limit")
    return b_body


def parse_chat_completions_response(
    raw_body: bytes,
    *,
    http_status: int = 200,
    expected_model: Optional[str] = None,
    max_response_bytes: int = protocol.k_max_response_bytes,
) -> ChatCompletionsResult:
    """Parse exactly one completed Chat Completions choice.

    Args:
        raw_body: Raw HTTP response bytes; not trimmed or repaired.
        http_status: Actual HTTP status; non-2xx fails immediately.
        expected_model: When not None, requires an exact response model match.
        max_response_bytes: Raw response byte limit; cannot exceed 2 MiB.

    Returns:
        `ChatCompletionsResult`; `output` is only generic JSON, not a platform
        semantic validation.

    Raises:
        protocol.ResponsesProtocolError: HTTP status, size, syntax, duplicate
            keys, non-finite numbers, refusal, truncation, tool/function
            output, multi-choice, model mismatch, or unsupported structure.
    """
    if isinstance(http_status, bool) or not isinstance(http_status, int):
        raise protocol.ResponsesProtocolError(
            protocol.k_err_invalid_request, "http_status must be an integer")
    if not 200 <= http_status <= 299:
        raise protocol.ResponsesProtocolError(
            protocol.k_err_http_status,
            "response HTTP status is not successful", http_status)
    try:
        n_limit = _require_bounded_int(
            "max_response_bytes", max_response_bytes, 1,
            protocol.k_max_response_bytes)
    except ValueError:
        raise protocol.ResponsesProtocolError(
            protocol.k_err_invalid_request,
            "max_response_bytes is invalid") from None
    if not isinstance(raw_body, (bytes, bytearray, memoryview)):
        raise protocol.ResponsesProtocolError(
            protocol.k_err_invalid_request, "response body must be bytes")
    n_raw_size = memoryview(raw_body).nbytes
    if n_raw_size > n_limit:
        raise protocol.ResponsesProtocolError(
            protocol.k_err_capacity_exceeded, "response exceeds byte limit")
    try:
        str_body = bytes(raw_body).decode("utf-8")
    except UnicodeDecodeError:
        raise protocol.ResponsesProtocolError(
            protocol.k_err_invalid_unicode, "response is not valid UTF-8") from None

    # Reuse the accepted internal strict parser: duplicate keys, non-finite
    # numbers, unsafe integers, and invalid Unicode are all rejected.
    js_envelope = protocol._load_strict_json(str_body)
    if not isinstance(js_envelope, dict):
        raise protocol.ResponsesProtocolError(
            protocol.k_err_invalid_envelope, "response envelope is not an object")

    if js_envelope.get("error") is not None:
        raise protocol.ResponsesProtocolError(
            protocol.k_err_invalid_envelope,
            "response contains a top-level error")

    str_object = js_envelope.get("object")
    if str_object != "chat.completion":
        raise protocol.ResponsesProtocolError(
            protocol.k_err_invalid_envelope,
            "response object marker must be chat.completion")

    str_model = js_envelope.get("model")
    if not isinstance(str_model, str) or not str_model.strip():
        raise protocol.ResponsesProtocolError(
            protocol.k_err_invalid_envelope,
            "response model is missing or invalid")
    if expected_model is not None:
        if not isinstance(expected_model, str) or not expected_model:
            raise protocol.ResponsesProtocolError(
                protocol.k_err_invalid_request,
                "expected_model must be a non-empty string")
        if str_model != expected_model:
            raise protocol.ResponsesProtocolError(
                protocol.k_err_model_mismatch,
                "response model does not match expected model")

    strs_response_id: Optional[str] = None
    js_id = js_envelope.get("id")
    if js_id is not None:
        if not isinstance(js_id, str) or not js_id:
            raise protocol.ResponsesProtocolError(
                protocol.k_err_invalid_envelope, "response id is invalid")
        strs_response_id = js_id

    js_choices = js_envelope.get("choices")
    if not isinstance(js_choices, list):
        raise protocol.ResponsesProtocolError(
            protocol.k_err_invalid_envelope,
            "response choices is not a list")
    if not js_choices:
        raise protocol.ResponsesProtocolError(
            protocol.k_err_missing_output, "response has no choices")
    if len(js_choices) > 1:
        raise protocol.ResponsesProtocolError(
            protocol.k_err_multiple_texts, "response has multiple choices")

    js_choice = js_choices[0]
    if not isinstance(js_choice, dict):
        raise protocol.ResponsesProtocolError(
            protocol.k_err_invalid_envelope,
            "response choice is not an object")
    n_index = js_choice.get("index")
    if (isinstance(n_index, bool) or not isinstance(n_index, int)
            or n_index != 0):
        raise protocol.ResponsesProtocolError(
            protocol.k_err_invalid_envelope,
            "response choice index is not integer zero")

    js_message = js_choice.get("message")
    if not isinstance(js_message, dict):
        raise protocol.ResponsesProtocolError(
            protocol.k_err_invalid_envelope,
            "response choice message is not an object")
    if js_message.get("role") != "assistant":
        raise protocol.ResponsesProtocolError(
            protocol.k_err_invalid_envelope,
            "response message role is not assistant")

    if js_message.get("refusal") is not None:
        raise protocol.ResponsesProtocolError(
            protocol.k_err_refused, "response contains a refusal")
    js_tool_calls = js_message.get("tool_calls")
    if js_tool_calls is not None and js_tool_calls != []:
        raise protocol.ResponsesProtocolError(
            protocol.k_err_unsupported_output,
            "response contains tool calls")
    if js_message.get("function_call") is not None:
        raise protocol.ResponsesProtocolError(
            protocol.k_err_unsupported_output,
            "response contains a function call")

    str_finish_reason = js_choice.get("finish_reason")
    if not isinstance(str_finish_reason, str) or not str_finish_reason:
        raise protocol.ResponsesProtocolError(
            protocol.k_err_not_completed,
            "response finish_reason is missing or invalid")
    if str_finish_reason != "stop":
        if str_finish_reason == "length":
            raise protocol.ResponsesProtocolError(
                protocol.k_err_incomplete, "response was truncated")
        if str_finish_reason == "content_filter":
            raise protocol.ResponsesProtocolError(
                protocol.k_err_refused, "response was filtered")
        if str_finish_reason in ("tool_calls", "function_call"):
            raise protocol.ResponsesProtocolError(
                protocol.k_err_unsupported_output,
                "response finished for tool/function output")
        raise protocol.ResponsesProtocolError(
            protocol.k_err_not_completed,
            "response finish_reason is not stop")

    str_content = js_message.get("content")
    if not isinstance(str_content, str):
        raise protocol.ResponsesProtocolError(
            protocol.k_err_invalid_envelope,
            "response content is not a string")
    if not str_content.strip():
        raise protocol.ResponsesProtocolError(
            protocol.k_err_missing_output,
            "response content is empty")

    js_output = protocol._load_strict_json(str_content)
    if not isinstance(js_output, dict):
        raise protocol.ResponsesProtocolError(
            protocol.k_err_not_object, "assistant output is not a JSON object")
    return ChatCompletionsResult(
        output=js_output,
        model=str_model,
        response_id=strs_response_id,
        finish_reason=str_finish_reason,
    )


def _reject_json_constant(_value: str) -> Any:
    """Reject NaN/Infinity in the bounded structural observer."""
    raise ValueError("non-finite JSON constant")


def _observe_chat_shape(
    raw_body: object,
    n_max_bytes: int = protocol.k_max_response_bytes,
) -> str:
    """Classify a 2xx body with a fixed structural hint; never emit values."""
    if not isinstance(raw_body, (bytes, bytearray, memoryview)):
        return "body_not_bytes"
    b_body = bytes(raw_body)
    if len(b_body) > n_max_bytes:
        return "body_too_large"
    try:
        str_body = b_body.decode("utf-8")
    except UnicodeDecodeError:
        return "body_not_utf8"
    try:
        js_body = json.loads(str_body, parse_constant=_reject_json_constant)
    except (ValueError, TypeError, RecursionError):
        return "body_not_json"
    if not isinstance(js_body, dict):
        return "top_level_not_object"
    if not js_body:
        return "empty_json_object"
    if js_body.get("error") is not None:
        return "error_present"
    if "choices" not in js_body and "output" in js_body:
        return "responses_shape"
    str_object = js_body.get("object")
    if str_object is None:
        return "object_marker_missing"
    if str_object != "chat.completion":
        return "object_marker_invalid"
    str_model = js_body.get("model")
    if not isinstance(str_model, str) or not str_model.strip():
        return "model_missing_or_invalid"
    js_choices = js_body.get("choices")
    if not isinstance(js_choices, list):
        return "choices_not_list"
    if len(js_choices) != 1:
        return "choice_count_not_one"
    js_choice = js_choices[0]
    if not isinstance(js_choice, dict):
        return "choice_not_object"
    n_index = js_choice.get("index")
    if isinstance(n_index, bool) or not isinstance(n_index, int):
        return "choice_index_not_integer"
    if n_index != 0:
        return "choice_index_not_zero"
    js_message = js_choice.get("message")
    if not isinstance(js_message, dict):
        return "message_not_object"
    if js_message.get("role") != "assistant":
        return "assistant_role_missing_or_wrong"
    if js_message.get("refusal") is not None:
        return "refusal_present"
    js_tool_calls = js_message.get("tool_calls")
    if js_tool_calls is not None and js_tool_calls != []:
        return "tool_output_present"
    if js_message.get("function_call") is not None:
        return "function_output_present"
    str_finish_reason = js_choice.get("finish_reason")
    if not isinstance(str_finish_reason, str) or not str_finish_reason:
        return "finish_reason_missing_or_invalid"
    if str_finish_reason != "stop":
        return "finish_reason_not_stop"
    str_content = js_message.get("content")
    if not isinstance(str_content, str):
        return "content_not_string"
    if not str_content.strip():
        return "content_empty"
    return "valid_chat_shape"


def run_probe(
    *,
    key_file: str,
    model: str,
    base_url: str = protocol.k_default_base_url,
    approve_base_url: bool = False,
    expected_response_model: Optional[str] = None,
    shape: str = k_probe_shape_circle,
    output_mode: str = k_output_mode_json_schema,
    confirm_billable_synthetic: bool = False,
    sender: Optional[Callable[..., transport.ResponsesHttpResult]] = None,
) -> ChatProbeOutcome:
    """Run at most one fully validated synthetic Chat Completions call.

    Args:
        key_file: Owner-only local key file for the selected endpoint binding,
            read by the accepted loader.
        model: Explicit model id; no default and no switching.
        base_url: Exact canonical endpoint. Default remains official OpenAI.
        approve_base_url: Required for the approved r4.codes alternative.
        expected_response_model: Optional exact response model check.
        shape: Explicit synthetic variant; default circle, opt-in square.
        output_mode: Explicit `json_schema` (default), `json_object`, or
            `prompt_json`; never falls back to another mode.
        confirm_billable_synthetic: Required explicit billable-call consent.
        sender: Test seam; production uses `send_chat_completions_request`
            exactly once.

    Returns:
        `ChatProbeOutcome`; `sent` says whether a provider call was attempted.
    """
    if not confirm_billable_synthetic:
        return ChatProbeOutcome(
            ok=False, sent=False, output_mode=output_mode,
            error_code=k_err_consent_required)

    try:
        endpoint = protocol.resolve_approved_endpoint(base_url)
    except protocol.ResponsesProtocolError:
        return ChatProbeOutcome(
            ok=False, sent=False, output_mode=output_mode,
            error_code=protocol.k_err_invalid_base_url)
    if endpoint == protocol.k_r4codes_endpoint and not approve_base_url:
        return ChatProbeOutcome(
            ok=False, sent=False, output_mode=output_mode,
            error_code=k_err_approval_required)
    if endpoint not in (protocol.k_official_endpoint,
                        protocol.k_r4codes_endpoint):
        return ChatProbeOutcome(
            ok=False, sent=False, output_mode=output_mode,
            error_code=protocol.k_err_invalid_base_url)

    try:
        str_expected_model = _validate_expected_model(expected_response_model)
    except ValueError:
        return ChatProbeOutcome(
            ok=False, sent=False, output_mode=output_mode,
            error_code=protocol.k_err_invalid_request)

    try:
        str_shape = _validate_probe_shape(shape)
        str_output_mode = _validate_output_mode(output_mode)
    except ValueError:
        return ChatProbeOutcome(
            ok=False, sent=False, output_mode=output_mode,
            error_code=protocol.k_err_invalid_request)

    try:
        b_request = build_chat_completions_request(
            model=model, shape=str_shape, output_mode=str_output_mode)
    except ValueError:
        return ChatProbeOutcome(
            ok=False, sent=False, output_mode=str_output_mode,
            error_code=protocol.k_err_invalid_request)

    try:
        str_api_key = transport.load_api_key_from_file(key_file)
    except Exception:
        return ChatProbeOutcome(
            ok=False, sent=False, output_mode=str_output_mode,
            error_code=k_err_invalid_key_file)

    fn_send = sender
    if fn_send is None:
        fn_send = getattr(transport, "send_chat_completions_request", None)
    if fn_send is None:
        return ChatProbeOutcome(
            ok=False, sent=False, output_mode=str_output_mode,
            error_code=k_err_probe_failed)
    try:
        result = fn_send(
            api_key=str_api_key,
            request_body=b_request,
            approved_base_url=endpoint.base_url,
        )
    except transport.ResponsesTransportError as exc:
        return ChatProbeOutcome(
            ok=False,
            sent=exc.outcome != transport.k_outcome_not_sent,
            output_mode=str_output_mode,
            http_status=exc.http_status,
            error_code=exc.code)
    except Exception:
        return ChatProbeOutcome(
            ok=False, sent=True, output_mode=str_output_mode,
            error_code=k_err_probe_failed)

    if not isinstance(result, transport.ResponsesHttpResult):
        return ChatProbeOutcome(
            ok=False, sent=True, output_mode=str_output_mode,
            error_code=k_err_probe_failed)

    b_model_checked = str_expected_model is not None
    try:
        parsed = parse_chat_completions_response(
            result.body, http_status=result.http_status,
            expected_model=str_expected_model)
    except protocol.ResponsesProtocolError as exc:
        b_model_matched = None
        if b_model_checked:
            b_model_matched = responses_probe._observe_response_model(
                result.body, str_expected_model)
        str_hint = None
        if exc.code != protocol.k_err_model_mismatch:
            str_hint = _observe_chat_shape(result.body)
            if str_hint == "valid_chat_shape":
                str_hint = "strict_codec_rejected_shape"
        return ChatProbeOutcome(
            ok=False, sent=True, output_mode=str_output_mode,
            http_status=result.http_status, error_code=exc.code,
            schema_ok=False, visual_answer_ok=None, shape_hint=str_hint,
            model_checked=b_model_checked, model_matched=b_model_matched)

    b_schema_ok = (
        set(parsed.output.keys()) == {"shape"}
        and parsed.output.get("shape") in k_visual_labels
    )
    b_visual_answer_ok = None
    if b_schema_ok:
        b_visual_answer_ok = (
            parsed.output.get("shape") == k_expected_visual_answers[str_shape])
    b_model_matched = True if b_model_checked else None
    if not b_schema_ok:
        return ChatProbeOutcome(
            ok=False, sent=True, output_mode=str_output_mode,
            http_status=result.http_status, error_code=k_err_schema_mismatch,
            schema_ok=False, visual_answer_ok=None,
            schema_hint=_observe_schema_mismatch(parsed.output),
            model_checked=b_model_checked, model_matched=b_model_matched)
    if not b_visual_answer_ok:
        return ChatProbeOutcome(
            ok=False, sent=True, output_mode=str_output_mode,
            http_status=result.http_status, error_code=k_err_visual_mismatch,
            schema_ok=True, visual_answer_ok=False,
            model_checked=b_model_checked, model_matched=b_model_matched)
    return ChatProbeOutcome(
        ok=True, sent=True, output_mode=str_output_mode,
        http_status=result.http_status, schema_ok=True,
        visual_answer_ok=True, model_checked=b_model_checked,
        model_matched=b_model_matched)


class _SafetyArgumentParser(argparse.ArgumentParser):
    """Do not echo offending argv values, which may accidentally be a key."""

    def error(self, message: str) -> None:
        self.print_usage(sys.stderr)
        self.exit(2, f"{self.prog}: error: invalid arguments\n")


def main(argv: Optional[list] = None) -> int:
    """CLI entry point for `python -m sp_worker.ai_chat_completions_probe`."""
    parser = _SafetyArgumentParser(
        prog="python -m sp_worker.ai_chat_completions_probe",
        allow_abbrev=False,
        description=(
            "Operator-run synthetic visual Chat Completions compatibility "
            "probe. Makes at most one billable call, reads the key only from "
            "an owner-only file, and never falls back to another endpoint or "
            "output mode."
        ),
        epilog=(
            "Synthetic visual classification only; does not exercise platform "
            "task workflow or robot accuracy. No automatic retry, model "
            "switch, protocol switch, output-mode fallback, or debug/"
            "introspection dump."
        ),
    )
    parser.add_argument(
        "--key-file", required=True, metavar="ABS_PATH",
        help="owner-only 0400/0600 key file for the selected endpoint")
    parser.add_argument(
        "--base-url", default=protocol.k_default_base_url, metavar="URL",
        help=("exact canonical root; default https://api.openai.com/v1"))
    parser.add_argument(
        "--approve-base-url", action="store_true",
        help=("required for the approved https://api.r4.codes/v1 alternative; "
              "use the matching key file"))
    parser.add_argument(
        "--model", required=True, help="explicit model id; no default")
    parser.add_argument(
        "--expected-response-model", default=None,
        help="optional exact response model to require")
    parser.add_argument(
        "--shape", choices=list(k_supported_probe_shapes),
        default=k_probe_shape_circle,
        help="explicit synthetic image variant; default circle")
    parser.add_argument(
        "--output-mode", choices=list(k_supported_output_modes),
        default=k_output_mode_json_schema,
        help=("explicit output constraint; default json_schema; json_object or "
              "prompt_json only when separately authorized"))
    parser.add_argument(
        "--confirm-billable-synthetic", action="store_true",
        help="required consent for exactly one synthetic billable call")
    args = parser.parse_args(argv)

    outcome = run_probe(
        key_file=args.key_file,
        model=args.model,
        base_url=args.base_url,
        approve_base_url=args.approve_base_url,
        expected_response_model=args.expected_response_model,
        shape=args.shape,
        output_mode=args.output_mode,
        confirm_billable_synthetic=args.confirm_billable_synthetic,
    )
    print(outcome.format_summary())
    if outcome.ok:
        return 0
    return 2 if not outcome.sent else 1


if __name__ == "__main__":
    raise SystemExit(main())


__all__ = [
    "ChatCompletionsResult",
    "ChatProbeOutcome",
    "build_chat_completions_request",
    "k_chat_max_tokens",
    "k_err_approval_required",
    "k_err_consent_required",
    "k_err_invalid_key_file",
    "k_err_probe_failed",
    "k_err_schema_mismatch",
    "k_err_visual_mismatch",
    "k_output_mode_json_object",
    "k_output_mode_json_schema",
    "k_output_mode_prompt_json",
    "k_probe_disclaimer",
    "k_supported_output_modes",
    "main",
    "parse_chat_completions_response",
    "run_probe",
]
