"""Operator-run synthetic compatibility probe for `openai_response`.

This is a manual diagnostic tool, not a production Worker path and not a
platform task/robots pipeline. It makes at most one synthetic Responses call
when every safety condition is met:

- the key is read only from an owner-only `--key-file` (existing transport
  loader), never from argv or the environment; the operator must use the key
  file belonging to the selected endpoint binding, and the probe never swaps
  keys or endpoints;
- the endpoint is canonical and, for the approved third-party alternative
  `https://api.r4.codes/v1`, requires explicit `--approve-base-url`;
- `--model` is explicit, `--confirm-billable-synthetic` is required, and no
  retry/model/protocol switch or endpoint fallback is performed;
- the request is a deterministic 48x48 JPEG plus brief text and a closed
  four-shape strict schema; the default red-circle image can be replaced with
  an explicitly opted-in synthetic square, while the prompt always names the
  exact key `shape` and the full allowed value set without singling out the
  expected answer, which is used only for local comparison; the default
  `json_schema` output mode can be compared against an explicit `prompt_json`
  mode that reuses the same validated request but omits only `text.format`,
  with the same strict local checks and no fallback;
- `max_output_tokens=256` is the accepted-protocol budget cap; responses are
  reported with fixed `schema_ok` and optional `visual_answer_ok`, keeping HTTP
  rejection/refusal, invalid JSON, schema mismatch, and wrong answer distinct;
- on strict parser failure, a bounded structural `shape_hint`; on a parsed
  output that misses the tiny schema, an allowlisted `schema_hint` distinguishes
  a missing/extra key, a non-string value, or an out-of-enum value -- both use
  fixed strings (no provider values/body/PII); `model_matched` is only printed
  when positively checked, never guessed from an unparsed envelope.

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
from typing import Callable, Optional

from . import ai_responses_protocol as protocol
from . import ai_responses_transport as transport

# Deterministic 48x48 red-circle JPEG (white background), embedded so the
# probe remains standalone when packaged outside the repository.
k_synthetic_jpeg_base64 = (
    "/9j/4AAQSkZJRgABAQAAAQABAAD/2wBDAAYEBQYFBAYGBQYHBwYIChAKCgkJChQODwwQFxQY"
    "GBcUFhYaHSUfGhsjHBYWICwgIyYnKSopGR8tMC0oMCUoKSj/2wBDAQcHBwoIChMKChMoGhYa"
    "KCgoKCgoKCgoKCgoKCgoKCgoKCgoKCgoKCgoKCgoKCgoKCgoKCgoKCgoKCgoKCgoKCj/wAAR"
    "CAAwADADASIAAhEBAxEB/8QAFwABAQEBAAAAAAAAAAAAAAAACAAGB//EACQQAAIABQMEAwAA"
    "AAAAAAAAAAECAAMEBRESEyEGByJBMVGB/8QAFgEBAQEAAAAAAAAAAAAAAAAABQYD/8QAKREA"
    "AAUCBAQHAAAAAAAAAAAAAAECAxEFEhMhMVEEQcHRBhQVFjJxkf/aAAwDAQACEQMRAD8AVMUU"
    "HHu/3MrLncayy2CsRbKq7M2dIOTVE41eWOFByvjwwzyQwAxefSym5QRplMdqTuE1kRanyIu+"
    "xDs176/6Wsk/YuN6plnamRpcrVOZGU4IYICVOfRx7+jFZOv+lr3P2LdeqZp2pUWXN1SWdmOA"
    "FDgFjn0M+vsQPooO9RXOhQLL2dw1kYirt8o/I6h0xQce0Hcystlxo7Lf6xGsrLsyp084NKRn"
    "T5Y5UnC+XCjHICkFHQiw+l5NyRG1OmO013CdzI9D5GXfchl+592m2ToG9V1Pr3lkbSMkwoyN"
    "MYSw4I5BUtq/PXzA+hg9z7TNvfQN6oafXvNI3UVJZdnaWwmBABySxXT++/iB9B1Rm8toFl4O"
    "s8s5Hyuz+oKOoooooPFeKGD2wu0299A2WuqNe80jadnmF2dpbGWXJPJLFdX77+YH0MHthaZt"
    "k6BstDUa95ZG66vLKMjTGMwoQeQVLafz18QhTpvPaBIeMbPLNz8rsvqDnoNRBx7v9s6y2XGs"
    "vVgo0aysu9NkyBg0pGNXjnlSct48KM8AKCUdFCLzCXk2qEbTKm7TXcVrMj1LkZd9jAWihg3v"
    "oDpa9z9+42WmadqZ2mStUlnZjklihBY59nPv7MVk6A6Wsk/ft1lplnaldZk3VOZGU5BUuSVO"
    "fYx6+hB3py51KBZe8eGsnDVdtlH7PQcZ7Qds6y53GjvV/o0Wyqu9Kkzxk1ROdPjnhQcN5cMM"
    "cEMSEdFFCLDCWU2pEbU6m7UncV3Ii0LkRd9zH//Z"
)
k_synthetic_jpeg = base64.b64decode(k_synthetic_jpeg_base64)

# Opt-in second variant: deterministic 48x48 black square JPEG (white
# background), embedded for the same standalone/no-extra-dependency reason.
k_synthetic_square_jpeg_base64 = (
    "/9j/4AAQSkZJRgABAQAAAQABAAD/2wBDAAMCAgMCAgMDAwMEAwMEBQgFBQQEBQoHBwYIDAoMDAsK"
    "CwsNDhIQDQ4RDgsLEBYQERMUFRUVDA8XGBYUGBIUFRT/2wBDAQMEBAUEBQkFBQkUDQsNFBQUFBQU"
    "FBQUFBQUFBQUFBQUFBQUFBQUFBQUFBQUFBQUFBQUFBQUFBQUFBQUFBQUFBT/wAARCAAwADADASIA"
    "AhEBAxEB/8QAHwAAAQUBAQEBAQEAAAAAAAAAAAECAwQFBgcICQoL/8QAtRAAAgEDAwIEAwUFBAQA"
    "AAF9AQIDAAQRBRIhMUEGE1FhByJxFDKBkaEII0KxwRVS0fAkM2JyggkKFhcYGRolJicoKSo0NTY3"
    "ODk6Q0RFRkdISUpTVFVWV1hZWmNkZWZnaGlqc3R1dnd4eXqDhIWGh4iJipKTlJWWl5iZmqKjpKWm"
    "p6ipqrKztLW2t7i5usLDxMXGx8jJytLT1NXW19jZ2uHi4+Tl5ufo6erx8vP09fb3+Pn6/8QAHwEA"
    "AwEBAQEBAQEBAQAAAAAAAAECAwQFBgcICQoL/8QAtREAAgECBAQDBAcFBAQAAQJ3AAECAxEEBSEx"
    "BhJBUQdhcRMiMoEIFEKRobHBCSMzUvAVYnLRChYkNOEl8RcYGRomJygpKjU2Nzg5OkNERUZHSElK"
    "U1RVVldYWVpjZGVmZ2hpanN0dXZ3eHl6goOEhYaHiImKkpOUlZaXmJmaoqOkpaanqKmqsrO0tba3"
    "uLm6wsPExcbHyMnK0tPU1dbX2Nna4uPk5ebn6Onq8vP09fb3+Pn6/9oADAMBAAIRAxEAPwD9U6KK"
    "/ID9vX9vX47fBb9rHxz4N8G+Of7G8N6b9h+yWX9kWE/l+ZYW8r/PLAznLyOeWOM4HAAoA/X+ivwB"
    "/wCHo/7Tv/RTf/KBpf8A8jUf8PR/2nf+im/+UDS//kagD9/qK/ID9gr9vX47fGn9rHwN4N8ZeOf7"
    "Z8N6l9u+12X9kWEHmeXYXEqfPFArjDxoeGGcYPBIr9f6ACvwB/4Kj/8AJ9nxN/7hn/prtK/f6vwB"
    "/wCCo/8AyfZ8Tf8AuGf+mu0oA+VaKKKAPqr/AIJcf8n2fDL/ALif/pru6/f6vwB/4Jcf8n2fDL/u"
    "J/8Apru6/f6gAr8gP29f2Cvjt8af2sfHPjLwb4G/tnw3qX2H7Je/2vYQeZ5dhbxP8ks6uMPG45UZ"
    "xkcEGv1/ooA/AH/h1x+07/0TL/yv6X/8k0f8OuP2nf8AomX/AJX9L/8Akmv3+ooA/ID9gr9gr47f"
    "Bb9rHwN4y8ZeBv7G8N6b9u+13v8Aa9hP5fmWFxEnyRTs5y8iDhTjOTwCa/X+iigD/9k="
)
k_synthetic_square_jpeg = base64.b64decode(k_synthetic_square_jpeg_base64)

k_visual_labels = ("circle", "square", "triangle", "star")
# Explicitly opted-in synthetic variants. Each maps to the local expected label
# only; the shared prompt never states which label applies to this request.
k_probe_shape_circle = "circle"
k_probe_shape_square = "square"
k_supported_probe_shapes = (k_probe_shape_circle, k_probe_shape_square)
k_expected_visual_answers = {
    k_probe_shape_circle: "circle",
    k_probe_shape_square: "square",
}
# Backward-compatible alias for the default variant; local comparison only.
k_expected_visual_answer = k_expected_visual_answers[k_probe_shape_circle]

k_probe_text = (
    "Classify the single large shape in this image. Return exactly one JSON "
    'object with exactly one key "shape" whose value is one of the strings '
    '"circle", "square", "triangle", "star".'
)
k_probe_instructions = (
    "You are a visual compatibility probe. Look at the image and classify the "
    "single large shape. The answer must come from the image, not from text in "
    'this prompt. Return exactly one JSON object with exactly one key "shape" '
    'whose value is one of: "circle", "square", "triangle", "star". '
    "Do not call tools or add extra fields."
)
k_probe_schema_name = "ai_visual_probe_v1"
# Modest output/reasoning budget cap supported by the accepted protocol shape.
k_probe_max_output_tokens = 256
k_probe_schema = {
    "type": "object",
    "properties": {
        "shape": {"type": "string", "enum": list(k_visual_labels)},
    },
    "required": ["shape"],
    "additionalProperties": False,
}

# Output contracts explicitly selectable by the operator. `json_schema` is the
# default accepted-protocol shape; `prompt_json` is an isolated comparison that
# drops only `text.format` because the public r4 docs do not promise it.
k_output_mode_json_schema = "json_schema"
k_output_mode_prompt_json = "prompt_json"
k_supported_output_modes = (
    k_output_mode_json_schema,
    k_output_mode_prompt_json,
)

k_probe_disclaimer = (
    "probe: synthetic only; does not exercise platform task workflow or "
    "robot accuracy."
)

# Probe-local static error codes; transport/protocol codes are reused when they
# are already stable and secret-free.
k_err_consent_required = "probe_consent_required"
k_err_approval_required = "probe_approval_required"
k_err_invalid_key_file = "probe_invalid_key_file"
k_err_schema_mismatch = "probe_schema_mismatch"
k_err_visual_mismatch = "probe_visual_mismatch"
k_err_probe_failed = "probe_failed"

# Only these stable codes may appear in output. Anything else becomes generic.
k_allowed_error_codes = frozenset({
    k_err_consent_required,
    k_err_approval_required,
    k_err_invalid_key_file,
    k_err_schema_mismatch,
    k_err_visual_mismatch,
    k_err_probe_failed,
    protocol.k_err_capacity_exceeded,
    protocol.k_err_duplicate_key,
    protocol.k_err_http_status,
    protocol.k_err_incomplete,
    protocol.k_err_integer_range,
    protocol.k_err_invalid_base_url,
    protocol.k_err_invalid_envelope,
    protocol.k_err_invalid_json,
    protocol.k_err_invalid_request,
    protocol.k_err_invalid_unicode,
    protocol.k_err_invalid_usage,
    protocol.k_err_missing_output,
    protocol.k_err_model_mismatch,
    protocol.k_err_multiple_texts,
    protocol.k_err_nonfinite,
    protocol.k_err_not_completed,
    protocol.k_err_not_object,
    protocol.k_err_refused,
    protocol.k_err_unsupported_output,
    transport.k_err_capacity_exceeded,
    transport.k_err_connect,
    transport.k_err_content_encoding,
    transport.k_err_content_type,
    transport.k_err_dns,
    transport.k_err_dns_non_global,
    transport.k_err_http_status,
    transport.k_err_invalid_api_key,
    transport.k_err_invalid_base_url,
    transport.k_err_invalid_request,
    transport.k_err_read,
    transport.k_err_redirect,
    transport.k_err_response_malformed,
    transport.k_err_response_too_large,
    transport.k_err_response_truncated,
    transport.k_err_send,
    transport.k_err_streaming,
    transport.k_err_timeout,
    transport.k_err_tls,
})

# Static structural hints only; never include provider values/body/PII.
k_allowed_shape_hints = frozenset({
    "body_not_bytes",
    "body_too_large",
    "body_not_utf8",
    "body_not_json",
    "top_level_not_object",
    "empty_json_object",
    "chat_completions_shape",
    "object_marker_missing",
    "status_missing_or_invalid",
    "status_not_completed",
    "model_missing_or_invalid",
    "output_not_list",
    "output_item_not_object",
    "output_item_wrong_type",
    "assistant_role_missing_or_wrong",
    "assistant_item_status_missing",
    "assistant_item_status_not_completed",
    "content_not_list",
    "content_part_not_object",
    "content_part_wrong_type",
    "output_text_not_string",
    "refusal_present",
    "valid_responses_shape",
    "strict_codec_rejected_shape",
})

# Post-parse tiny-schema diagnostics. Fixed strings only: no key names beyond
# the known contract key, no values, and no provider text ever appears here.
k_schema_hint_missing_shape_key = "schema_missing_shape_key"
k_schema_hint_extra_keys = "schema_extra_keys"
k_schema_hint_wrong_value_type = "schema_shape_not_string"
k_schema_hint_invalid_enum = "schema_shape_not_in_enum"
k_schema_hint_valid = "schema_valid"
k_allowed_schema_hints = frozenset({
    k_schema_hint_missing_shape_key,
    k_schema_hint_extra_keys,
    k_schema_hint_wrong_value_type,
    k_schema_hint_invalid_enum,
    k_schema_hint_valid,
})


@dataclass(frozen=True)
class ProbeOutcome:
    """Secret-free result of one probe attempt.

    Attributes:
        ok: Whether the synthetic envelope and tiny schema were accepted.
        sent: Whether a billable provider call was attempted.
        http_status: HTTP status when a response was received.
        error_code: Stable allowlisted error code when `ok` is False.
        schema_ok: Fixed-schema result when the response body was parsed.
        visual_answer_ok: Local expected-answer comparison when schema passed.
        shape_hint: Allowlisted structural hint when strict parsing failed.
        schema_hint: Allowlisted tiny-schema mismatch category, never a value.
        output_mode: Selected output contract (`json_schema` or `prompt_json`).
        model_checked: Whether `--expected-response-model` was supplied.
        model_matched: Model comparison result only when positively checked.
    """

    ok: bool
    sent: bool
    http_status: Optional[int] = None
    error_code: Optional[str] = None
    schema_ok: Optional[bool] = None
    visual_answer_ok: Optional[bool] = None
    shape_hint: Optional[str] = None
    schema_hint: Optional[str] = None
    output_mode: str = k_output_mode_json_schema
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


def _observe_response_shape(raw_body: object,
                            n_max_bytes: int = protocol.k_max_response_bytes) -> str:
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
        js_body = json.loads(str_body)
    except (ValueError, TypeError, RecursionError):
        return "body_not_json"
    if not isinstance(js_body, dict):
        return "top_level_not_object"
    if not js_body:
        return "empty_json_object"
    if "choices" in js_body and js_body.get("object") != "response":
        return "chat_completions_shape"
    if js_body.get("object") != "response":
        return "object_marker_missing"
    if not isinstance(js_body.get("status"), str):
        return "status_missing_or_invalid"
    if js_body.get("status") != "completed":
        return "status_not_completed"
    str_model = js_body.get("model")
    if not isinstance(str_model, str) or not str_model.strip():
        return "model_missing_or_invalid"
    js_output = js_body.get("output")
    if not isinstance(js_output, list):
        return "output_not_list"
    for js_item in js_output:
        if not isinstance(js_item, dict):
            return "output_item_not_object"
        str_item_type = js_item.get("type")
        if str_item_type == "reasoning":
            continue
        if str_item_type != "message":
            return "output_item_wrong_type"
        if js_item.get("role") != "assistant":
            return "assistant_role_missing_or_wrong"
        if not isinstance(js_item.get("status"), str):
            return "assistant_item_status_missing"
        if js_item.get("status") != "completed":
            return "assistant_item_status_not_completed"
        js_content = js_item.get("content")
        if not isinstance(js_content, list):
            return "content_not_list"
        for js_part in js_content:
            if not isinstance(js_part, dict):
                return "content_part_not_object"
            str_part_type = js_part.get("type")
            if str_part_type == "refusal":
                return "refusal_present"
            if str_part_type != "output_text":
                return "content_part_wrong_type"
            if not isinstance(js_part.get("text"), str):
                return "output_text_not_string"
    return "valid_responses_shape"


def _observe_response_model(raw_body: object, str_expected_model: Optional[str],
                            n_max_bytes: int = protocol.k_max_response_bytes
                            ) -> Optional[bool]:
    """Independently compare a top-level string model; never emit its value."""
    if str_expected_model is None:
        return None
    if not isinstance(raw_body, (bytes, bytearray, memoryview)):
        return None
    b_body = bytes(raw_body)
    if len(b_body) > n_max_bytes:
        return None
    try:
        js_body = json.loads(b_body.decode("utf-8"))
    except (UnicodeDecodeError, ValueError, TypeError, RecursionError):
        return None
    if not isinstance(js_body, dict):
        return None
    str_model = js_body.get("model")
    if not isinstance(str_model, str) or not str_model.strip():
        return None
    return str_model == str_expected_model


def _observe_schema_mismatch(js_output: object) -> str:
    """Classify a parsed tiny-schema failure; never include keys or values.

    Only fixed allowlisted categories are returned, so caller summaries cannot
    leak arbitrary model output even when the provider returns unexpected keys.
    """
    if not isinstance(js_output, dict):
        # parse_responses_response already requires an object; defensive only.
        return k_schema_hint_wrong_value_type
    if "shape" not in js_output:
        return k_schema_hint_missing_shape_key
    if set(js_output.keys()) != {"shape"}:
        return k_schema_hint_extra_keys
    value = js_output.get("shape")
    if not isinstance(value, str):
        return k_schema_hint_wrong_value_type
    if value not in k_visual_labels:
        return k_schema_hint_invalid_enum
    return k_schema_hint_valid


def _validate_probe_shape(value: object) -> str:
    """Validate the explicitly selected synthetic image variant."""
    if type(value) is not str or value not in k_supported_probe_shapes:
        raise ValueError("probe shape is not a supported synthetic variant")
    return value


def _validate_output_mode(value: object) -> str:
    """Validate the explicitly selected output contract before any call."""
    if type(value) is not str or value not in k_supported_output_modes:
        raise ValueError("probe output mode is not a supported contract")
    return value


def _validate_expected_model(value: object) -> Optional[str]:
    """Validate the optional expected model before any billable call."""
    if value is None:
        return None
    if type(value) is not str or not value.strip():
        raise ValueError("expected model must be a non-empty string")
    if len(value) > protocol.k_max_model_chars:
        raise ValueError("expected model is too long")
    try:
        value.encode("utf-8")
    except UnicodeEncodeError:
        raise ValueError("expected model is not valid UTF-8") from None
    return value


def _synthetic_image_for_shape(str_shape: str) -> bytes:
    """Return the deterministic JPEG for the selected variant only."""
    if str_shape == k_probe_shape_square:
        return k_synthetic_square_jpeg
    return k_synthetic_jpeg


def _build_synthetic_request(
    str_model: str,
    str_shape: str = k_probe_shape_circle,
    str_output_mode: str = k_output_mode_json_schema,
) -> bytes:
    """Build the one bounded text+JPEG request for one variant and contract.

    Both modes reuse the same validated `json_schema` request. The explicit
    `prompt_json` comparison then drops only the top-level `text` object, so
    model, prompt, image, caps, `stream`, and `store` stay byte-identical
    except for that key. No fallback between modes is performed.
    """
    b_request = protocol.build_responses_request(
        model=str_model,
        instructions=k_probe_instructions,
        parts=[
            protocol.InputText(k_probe_text),
            protocol.InputImage(_synthetic_image_for_shape(str_shape)),
        ],
        json_schema=k_probe_schema,
        schema_name=k_probe_schema_name,
        max_output_tokens=k_probe_max_output_tokens,
    )
    if str_output_mode == k_output_mode_prompt_json:
        js_body = json.loads(b_request)
        js_body.pop("text", None)
        b_request = json.dumps(
            js_body, ensure_ascii=False, separators=(",", ":"),
            allow_nan=False,
        ).encode("utf-8")
    return b_request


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
) -> ProbeOutcome:
    """Run at most one fully validated synthetic compatibility call.

    Args:
        key_file: Owner-only local key file for the selected endpoint binding,
            read by the accepted loader.
        model: Explicit model id; no default and no switching.
        base_url: Exact canonical endpoint. Default remains official OpenAI.
        approve_base_url: Required for the approved r4.codes alternative.
        expected_response_model: Optional exact response model check.
        shape: Explicit synthetic variant; default circle, opt-in square.
        output_mode: `json_schema` (default) or explicit `prompt_json`; the
            latter omits only `text.format` for an isolated comparison.
        confirm_billable_synthetic: Required explicit billable-call consent.
        sender: Test seam; production uses `send_responses_request` once.

    Returns:
        `ProbeOutcome`; `sent` says whether a provider call was attempted.
    """
    if not confirm_billable_synthetic:
        return ProbeOutcome(
            ok=False, sent=False, error_code=k_err_consent_required)

    try:
        endpoint = protocol.resolve_approved_endpoint(base_url)
    except protocol.ResponsesProtocolError:
        return ProbeOutcome(
            ok=False, sent=False, error_code=protocol.k_err_invalid_base_url)
    if (endpoint == protocol.k_r4codes_endpoint
            and not approve_base_url):
        return ProbeOutcome(
            ok=False, sent=False, error_code=k_err_approval_required)
    if endpoint not in (protocol.k_official_endpoint, protocol.k_r4codes_endpoint):
        return ProbeOutcome(
            ok=False, sent=False, error_code=protocol.k_err_invalid_base_url)

    try:
        str_expected_model = _validate_expected_model(expected_response_model)
    except ValueError:
        return ProbeOutcome(
            ok=False, sent=False, error_code=protocol.k_err_invalid_request)

    try:
        str_shape = _validate_probe_shape(shape)
    except ValueError:
        return ProbeOutcome(
            ok=False, sent=False, error_code=protocol.k_err_invalid_request)

    try:
        str_output_mode = _validate_output_mode(output_mode)
    except ValueError:
        return ProbeOutcome(
            ok=False, sent=False, error_code=protocol.k_err_invalid_request)

    try:
        b_request = _build_synthetic_request(
            model, str_shape, str_output_mode)
    except protocol.ResponsesProtocolError as exc:
        return ProbeOutcome(
            ok=False, sent=False, error_code=exc.code,
            output_mode=str_output_mode)

    try:
        str_api_key = transport.load_api_key_from_file(key_file)
    except Exception:
        return ProbeOutcome(
            ok=False, sent=False, error_code=k_err_invalid_key_file,
            output_mode=str_output_mode)

    fn_send = transport.send_responses_request if sender is None else sender
    try:
        result = fn_send(
            api_key=str_api_key,
            request_body=b_request,
            approved_base_url=endpoint.base_url,
        )
    except transport.ResponsesTransportError as exc:
        return ProbeOutcome(
            ok=False,
            sent=exc.outcome != transport.k_outcome_not_sent,
            http_status=exc.http_status,
            error_code=exc.code,
            output_mode=str_output_mode)
    except Exception:
        return ProbeOutcome(
            ok=False, sent=True, error_code=k_err_probe_failed,
            output_mode=str_output_mode)

    if not isinstance(result, transport.ResponsesHttpResult):
        return ProbeOutcome(
            ok=False, sent=True, error_code=k_err_probe_failed,
            output_mode=str_output_mode)

    b_model_checked = str_expected_model is not None
    try:
        parsed = protocol.parse_responses_response(
            result.body, expected_model=str_expected_model, endpoint=endpoint)
    except protocol.ResponsesProtocolError as exc:
        b_model_matched = None
        if b_model_checked:
            b_model_matched = _observe_response_model(
                result.body, str_expected_model)
        str_hint = None
        if exc.code != protocol.k_err_model_mismatch:
            str_hint = _observe_response_shape(result.body)
            if str_hint == "valid_responses_shape":
                str_hint = "strict_codec_rejected_shape"
        return ProbeOutcome(
            ok=False, sent=True, http_status=result.http_status,
            error_code=exc.code, schema_ok=False, visual_answer_ok=None,
            shape_hint=str_hint, output_mode=str_output_mode,
            model_checked=b_model_checked, model_matched=b_model_matched)

    b_schema_ok = (
        set(parsed.output.keys()) == {"shape"}
        and parsed.output.get("shape") in k_visual_labels
    )
    b_visual_answer_ok = None
    if b_schema_ok:
        b_visual_answer_ok = (
            parsed.output.get("shape")
            == k_expected_visual_answers[str_shape])
    b_model_matched = True if b_model_checked else None
    if not b_schema_ok:
        return ProbeOutcome(
            ok=False, sent=True, http_status=result.http_status,
            error_code=k_err_schema_mismatch, schema_ok=False,
            visual_answer_ok=None,
            schema_hint=_observe_schema_mismatch(parsed.output),
            output_mode=str_output_mode,
            model_checked=b_model_checked, model_matched=b_model_matched)
    if not b_visual_answer_ok:
        return ProbeOutcome(
            ok=False, sent=True, http_status=result.http_status,
            error_code=k_err_visual_mismatch, schema_ok=True,
            visual_answer_ok=False, output_mode=str_output_mode,
            model_checked=b_model_checked, model_matched=b_model_matched)
    return ProbeOutcome(
        ok=True, sent=True, http_status=result.http_status,
        schema_ok=True, visual_answer_ok=True,
        output_mode=str_output_mode,
        model_checked=b_model_checked, model_matched=b_model_matched)


class _SafetyArgumentParser(argparse.ArgumentParser):
    """Do not echo offending argv values, which may accidentally be a key."""

    def error(self, message: str) -> None:
        self.print_usage(sys.stderr)
        self.exit(2, f"{self.prog}: error: invalid arguments\n")


def main(argv: Optional[list] = None) -> int:
    """CLI entry point for `python -m sp_worker.ai_responses_probe`."""
    parser = _SafetyArgumentParser(
        prog="python -m sp_worker.ai_responses_probe",
        allow_abbrev=False,
        description=(
            "Operator-run synthetic visual Responses compatibility probe. "
            "Makes at most one billable call, reads the key only from an "
            "owner-only file, and never falls back to another endpoint."
        ),
        epilog=(
            "Synthetic visual classification only; does not exercise platform "
            "task workflow or robot accuracy. No automatic retry, model "
            "switch, protocol switch, or debug/introspection dump."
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
        help=("synthetic image variant; default circle, opt-in square "
              "(still exactly one call)"))
    parser.add_argument(
        "--output-mode", choices=list(k_supported_output_modes),
        default=k_output_mode_json_schema,
        help=("output contract; default json_schema, explicit prompt_json "
              "omits only text.format for comparison (no fallback)"))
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
    "ProbeOutcome",
    "k_allowed_schema_hints",
    "k_err_approval_required",
    "k_err_consent_required",
    "k_err_invalid_key_file",
    "k_err_probe_failed",
    "k_err_schema_mismatch",
    "k_err_visual_mismatch",
    "k_expected_visual_answer",
    "k_expected_visual_answers",
    "k_output_mode_json_schema",
    "k_output_mode_prompt_json",
    "k_probe_disclaimer",
    "k_probe_shape_circle",
    "k_probe_shape_square",
    "k_schema_hint_extra_keys",
    "k_schema_hint_invalid_enum",
    "k_schema_hint_missing_shape_key",
    "k_schema_hint_valid",
    "k_schema_hint_wrong_value_type",
    "k_supported_output_modes",
    "k_supported_probe_shapes",
    "k_synthetic_jpeg",
    "k_synthetic_square_jpeg",
    "main",
    "run_probe",
]
