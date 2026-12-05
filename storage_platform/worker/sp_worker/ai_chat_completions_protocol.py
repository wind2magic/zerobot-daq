"""OpenAI Chat Completions（外部配置协议字面量 `chat_completions`）纯协议适配。

本模块只负责线格式，不联网、不读取密钥、不做平台语义校验：

- 从冻结的 `PromptBundle` + 精确 `EvidencePart` 构造 Chat 请求：system 指令、
  user 文本与按顺序绑定的内联 JPEG `image_url`；固定 `stream=false`、
  `store=false`，token 字段由冻结 `chat_token_field` 显式选择
  （`max_tokens` 默认，或 `max_completion_tokens`）。默认输出模式
  `prompt_json` 省略 `response_format`；显式 `json_object` / `json_schema`
  只按调用方选择发送。
- 解析 HTTP 2xx 的单个 `chat.completion` envelope：恰好一个 index=0 的 assistant
  choice、`finish_reason=stop`、非空字符串 content 且为严格 JSON 对象；拒绝
  error/refusal/tool/function、多 choice、模型不符、重复键、非有限数等。
- 错误只携带固定 code 与安全文案，不回显正文、凭据或证据内容。

它不实现 begin-call、传输、预算、重试或结果语义校验；调用方仍须按现有
annotation/QC validator 做窗口级校验。
"""

from __future__ import annotations

import base64
import json
from collections.abc import Mapping, Sequence
from dataclasses import dataclass
from typing import Any, Dict, List, Optional, Union

from . import ai_prompts as prompts
from . import ai_responses_protocol as protocol

# 外部配置里的 Chat 协议字面量；每个 Profile revision 固定一种。
k_protocol = "chat_completions"

# 显式输出模式；从不自动切换。R4 默认使用 prompt_json。
k_output_mode_prompt_json = "prompt_json"
k_output_mode_json_object = "json_object"
k_output_mode_json_schema = "json_schema"
k_supported_output_modes = frozenset({
    k_output_mode_prompt_json,
    k_output_mode_json_object,
    k_output_mode_json_schema,
})

# 显式 token 字段；R4 官方文档枚举 max_tokens，因此默认不使用兼容别名。
k_token_field_max_tokens = "max_tokens"
k_token_field_max_completion_tokens = "max_completion_tokens"
k_supported_token_fields = frozenset({
    k_token_field_max_tokens,
    k_token_field_max_completion_tokens,
})
k_token_field = k_token_field_max_tokens
_k_jpeg_data_url_prefix = "data:image/jpeg;base64,"
# 标注/QC 依赖原始视觉证据；R4 的 low 会隐式下采样到 512x512，因此显式 auto。
k_image_detail = "auto"


@dataclass(frozen=True)
class ChatCompletionsResult:
    """一个已完成 Chat Completions choice 的有限解析结果。"""

    output: Dict[str, Any]
    model: str
    response_id: Optional[str]
    finish_reason: str


def _validate_model(model: Any) -> str:
    """校验显式 model；拒绝 latest、超长、非 UTF-8。"""
    protocol._require_str("model", model, protocol.k_max_model_chars)
    if "latest" in model.strip().lower().split("-"):
        raise protocol._fail(
            protocol.k_err_invalid_request,
            "model must be an explicit non-latest ID")
    return model


def _validate_output_mode(output_mode: Any) -> str:
    """只接受显式支持的输出模式。"""
    if type(output_mode) is not str or \
            output_mode not in k_supported_output_modes:
        raise protocol._fail(
            protocol.k_err_invalid_request,
            "chat output mode is not supported")
    return output_mode


def _validate_token_field(token_field: Any) -> str:
    """只接受显式支持的 token 字段；不自动回退或改写。"""
    if type(token_field) is not str or \
            token_field not in k_supported_token_fields:
        raise protocol._fail(
            protocol.k_err_invalid_request,
            "chat token field is not supported")
    return token_field


def _prompt_error(code: str, message: str,
                  item_index: Optional[int] = None) -> prompts.AiPromptError:
    return prompts.AiPromptError(code, message, item_index)


def _validated_evidence_parts(
    bundle: prompts.PromptBundle,
    evidence_parts: Sequence[prompts.EvidencePart],
) -> tuple[prompts.EvidencePart, ...]:
    """复现 Responses 路径的 evidence 顺序/类型绑定规则。"""
    if not isinstance(bundle, prompts.PromptBundle):
        raise _prompt_error(prompts.k_err_invalid_request,
                            "bundle is invalid")
    if isinstance(evidence_parts, (str, bytes)) or \
            not isinstance(evidence_parts, Sequence):
        raise _prompt_error(prompts.k_err_wire_evidence,
                            "evidence_parts is invalid")
    tpl_parts = tuple(evidence_parts)
    if len(tpl_parts) != len(bundle.evidence):
        raise _prompt_error(prompts.k_err_wire_evidence,
                            "evidence_parts does not match the manifest")
    if 1 + len(tpl_parts) > protocol.k_max_parts:
        raise _prompt_error(prompts.k_err_prompt_capacity,
                            "too many wire parts")
    for n_index, (part, descriptor) in enumerate(
            zip(tpl_parts, bundle.evidence)):
        if not isinstance(part, prompts.EvidencePart):
            raise _prompt_error(prompts.k_err_wire_evidence,
                                "evidence part is not labelled", n_index)
        if part.evidence_id != descriptor.evidence_id:
            raise _prompt_error(
                prompts.k_err_wire_evidence,
                "evidence_id does not match the manifest order", n_index)
        if part.modality != descriptor.modality:
            raise _prompt_error(
                prompts.k_err_wire_evidence,
                "evidence modality does not match the manifest", n_index)
        if descriptor.modality == "frame":
            if not isinstance(part.content, protocol.InputImage):
                raise _prompt_error(
                    prompts.k_err_wire_evidence,
                    "frame evidence must be an InputImage", n_index)
        elif not isinstance(part.content, protocol.InputText):
            raise _prompt_error(
                prompts.k_err_wire_evidence,
                "signal evidence must be an InputText", n_index)
    return tpl_parts


def _content_part(part: Union[protocol.InputText, protocol.InputImage],
                  ) -> Dict[str, Any]:
    """把协议层 part 映射成 Chat user content。"""
    if isinstance(part, protocol.InputText):
        protocol._require_str(
            "input text", part.text, protocol.k_max_payload_bytes)
        return {"type": "text", "text": part.text}
    if isinstance(part, protocol.InputImage):
        if not isinstance(part.jpeg_bytes, (bytes, bytearray, memoryview)):
            raise protocol._fail(
                protocol.k_err_invalid_request,
                "inline image must be bytes")
        mv_jpeg = memoryview(part.jpeg_bytes)
        if mv_jpeg.nbytes < 2 or bytes(mv_jpeg[:2]) != b"\xff\xd8":
            raise protocol._fail(
                protocol.k_err_invalid_request,
                "inline image must be JPEG bytes")
        try:
            str_b64 = base64.b64encode(mv_jpeg).decode("ascii")
        except (TypeError, BufferError):
            raise protocol._fail(
                protocol.k_err_invalid_request,
                "inline image is not a contiguous byte buffer") from None
        return {
            "type": "image_url",
            "image_url": {
                "url": _k_jpeg_data_url_prefix + str_b64,
                "detail": k_image_detail,
            },
        }
    raise protocol._fail(protocol.k_err_invalid_request,
                         "unsupported input part type")


def _response_format(bundle: prompts.PromptBundle,
                     output_mode: str) -> Optional[Dict[str, Any]]:
    """按显式模式构造 response_format；prompt_json 返回 None。"""
    if output_mode == k_output_mode_prompt_json:
        return None
    if output_mode == k_output_mode_json_object:
        return {"type": "json_object"}
    if not isinstance(bundle.json_schema, Mapping):
        raise protocol._fail(
            protocol.k_err_invalid_request,
            "json_schema must be an object")
    if not isinstance(bundle.schema_name, str) or \
            not protocol._k_schema_name_pattern.fullmatch(bundle.schema_name):
        raise protocol._fail(
            protocol.k_err_invalid_request, "schema_name is invalid")
    return {
        "type": "json_schema",
        "json_schema": {
            "name": bundle.schema_name,
            "strict": True,
            "schema": bundle.json_schema,
        },
    }


def _encode_payload(js_payload: Mapping[str, Any], n_max: int) -> bytes:
    """紧凑 UTF-8 编码并执行最终字节上限。"""
    try:
        b_body = json.dumps(
            js_payload, ensure_ascii=False, separators=(",", ":"),
            allow_nan=False).encode("utf-8")
    except (TypeError, ValueError, UnicodeEncodeError, RecursionError):
        raise protocol._fail(
            protocol.k_err_invalid_request,
            "request is not finite JSON") from None
    if len(b_body) > n_max:
        raise protocol._fail(
            protocol.k_err_capacity_exceeded,
            "encoded request exceeds payload limit")
    return b_body


def _build_messages(system_instructions: str,
                    user_content: List[Dict[str, Any]]) -> List[Dict[str, Any]]:
    protocol._require_str(
        "instructions", system_instructions,
        protocol.k_max_instructions_chars)
    return [
        {"role": "system", "content": system_instructions},
        {"role": "user", "content": user_content},
    ]


def _build_request(
    *,
    model: str,
    system_instructions: str,
    user_content: List[Dict[str, Any]],
    output_mode: str,
    response_format: Optional[Dict[str, Any]],
    token_field: str,
    max_output_tokens: int,
    temperature: Optional[float],
    reasoning_effort: Optional[str],
    max_payload_bytes: int,
) -> bytes:
    str_model = _validate_model(model)
    str_output_mode = _validate_output_mode(output_mode)
    str_token_field = _validate_token_field(token_field)
    n_max_tokens = protocol._require_bounded_int(
        "max_output_tokens", max_output_tokens, 1, protocol.k_max_output_tokens)
    protocol._require_temperature(temperature)
    str_reasoning_effort = protocol._require_reasoning_effort(reasoning_effort)
    n_payload_limit = protocol._require_bounded_int(
        "max_payload_bytes", max_payload_bytes,
        1, protocol.k_max_payload_bytes)
    js_payload: Dict[str, Any] = {
        "model": str_model,
        "stream": False,
        "store": False,
        "messages": _build_messages(system_instructions, user_content),
        str_token_field: n_max_tokens,
    }
    if temperature is not None:
        js_payload["temperature"] = temperature
    if str_reasoning_effort is not None:
        js_payload["reasoning_effort"] = str_reasoning_effort
    if str_output_mode != k_output_mode_prompt_json:
        if response_format is None:
            raise protocol._fail(
                protocol.k_err_invalid_request,
                "response_format is required for this output mode")
        js_payload["response_format"] = response_format
    return _encode_payload(js_payload, n_payload_limit)


def build_chat_completions_request(
    bundle: prompts.PromptBundle,
    *,
    model: str,
    evidence_parts: Sequence[prompts.EvidencePart] = (),
    output_mode: str = k_output_mode_prompt_json,
    token_field: str = k_token_field_max_tokens,
    system_instructions: Optional[str] = None,
    max_output_tokens: int = 4096,
    temperature: Optional[float] = None,
    reasoning_effort: Optional[str] = None,
    max_payload_bytes: int = protocol.k_max_payload_bytes,
) -> bytes:
    """从冻结 PromptBundle/EvidencePart 构造 Chat Completions 请求体。"""
    tpl_parts = _validated_evidence_parts(bundle, evidence_parts)
    str_output_mode = _validate_output_mode(output_mode)
    protocol._require_str(
        "user text", bundle.user_text, protocol.k_max_payload_bytes)
    str_system_instructions = system_instructions
    if str_system_instructions is None:
        str_system_instructions = bundle.instructions
        if str_output_mode in (
                k_output_mode_prompt_json, k_output_mode_json_object):
            str_system_instructions = prompts.build_prompt_json_instructions(
                bundle.instructions, bundle.json_schema)
    lst_content: List[Dict[str, Any]] = [
        {"type": "text", "text": bundle.user_text},
    ]
    n_images = 0
    for part in tpl_parts:
        if isinstance(part.content, protocol.InputImage):
            n_images += 1
            if n_images > protocol.k_max_images:
                raise protocol._fail(
                    protocol.k_err_capacity_exceeded,
                    "too many inline images")
        lst_content.append(_content_part(part.content))
    return _build_request(
        model=model,
        system_instructions=str_system_instructions,
        user_content=lst_content,
        output_mode=str_output_mode,
        response_format=_response_format(bundle, str_output_mode),
        token_field=token_field,
        max_output_tokens=max_output_tokens,
        temperature=temperature,
        reasoning_effort=reasoning_effort,
        max_payload_bytes=max_payload_bytes,
    )


def build_chat_completions_parts_request(
    *,
    model: str,
    instructions: str,
    parts: Sequence[Union[protocol.InputText, protocol.InputImage]],
    output_mode: str = k_output_mode_prompt_json,
    json_schema: Optional[Mapping[str, Any]] = None,
    schema_name: Optional[str] = None,
    token_field: str = k_token_field_max_tokens,
    max_output_tokens: int = 4096,
    temperature: Optional[float] = None,
    reasoning_effort: Optional[str] = None,
    max_payload_bytes: int = protocol.k_max_payload_bytes,
) -> bytes:
    """从裸有序 parts 构造 Chat 请求；供旧 §8 `execute_window` 路径复用。"""
    str_output_mode = _validate_output_mode(output_mode)
    if isinstance(parts, (str, bytes)) or not isinstance(parts, Sequence):
        raise protocol._fail(protocol.k_err_invalid_request,
                             "parts must be a sized sequence")
    tpl_parts = tuple(parts)
    if not tpl_parts:
        raise protocol._fail(protocol.k_err_invalid_request,
                             "parts must not be empty")
    if len(tpl_parts) > protocol.k_max_parts:
        raise protocol._fail(protocol.k_err_capacity_exceeded,
                             "too many input parts")
    lst_content = [_content_part(part) for part in tpl_parts]
    js_format: Optional[Dict[str, Any]] = None
    if str_output_mode == k_output_mode_json_schema:
        if not isinstance(json_schema, Mapping):
            raise protocol._fail(protocol.k_err_invalid_request,
                                 "json_schema must be an object")
        if not isinstance(schema_name, str) or \
                not protocol._k_schema_name_pattern.fullmatch(schema_name):
            raise protocol._fail(protocol.k_err_invalid_request,
                                 "schema_name is invalid")
        js_format = {
            "type": "json_schema",
            "json_schema": {
                "name": schema_name,
                "strict": True,
                "schema": json_schema,
            },
        }
    elif str_output_mode == k_output_mode_json_object:
        js_format = {"type": "json_object"}
    return _build_request(
        model=model,
        system_instructions=instructions,
        user_content=lst_content,
        output_mode=str_output_mode,
        response_format=js_format,
        token_field=token_field,
        max_output_tokens=max_output_tokens,
        temperature=temperature,
        reasoning_effort=reasoning_effort,
        max_payload_bytes=max_payload_bytes,
    )


def parse_chat_completions_response(
    raw_body: Union[bytes, bytearray, memoryview],
    *,
    http_status: int = 200,
    expected_model: Optional[str] = None,
    max_response_bytes: int = protocol.k_max_response_bytes,
) -> ChatCompletionsResult:
    """解析一个已完成的 Chat Completions 响应。

    Raises:
        protocol.ResponsesProtocolError: HTTP 状态、大小、语法、重复键、
            非有限数、拒答、截断、tool/function、多 choice、模型不符或结构不符。
    """
    if isinstance(http_status, bool) or not isinstance(http_status, int):
        raise protocol._fail(
            protocol.k_err_invalid_request, "http_status must be an integer")
    if not 200 <= http_status <= 299:
        raise protocol._fail(
            protocol.k_err_http_status,
            "response HTTP status is not successful", http_status)
    n_limit = protocol._require_bounded_int(
        "max_response_bytes", max_response_bytes, 1,
        protocol.k_max_response_bytes)
    if not isinstance(raw_body, (bytes, bytearray, memoryview)):
        raise protocol._fail(
            protocol.k_err_invalid_request, "response body must be bytes")
    if memoryview(raw_body).nbytes > n_limit:
        raise protocol._fail(
            protocol.k_err_capacity_exceeded,
            "response exceeds byte limit")
    try:
        str_body = bytes(raw_body).decode("utf-8")
    except UnicodeDecodeError:
        raise protocol._fail(
            protocol.k_err_invalid_unicode,
            "response is not valid UTF-8") from None

    js_envelope = protocol._load_strict_json(str_body)
    if not isinstance(js_envelope, dict):
        raise protocol._fail(
            protocol.k_err_invalid_envelope,
            "response envelope is not an object")
    if js_envelope.get("error") is not None:
        raise protocol._fail(
            protocol.k_err_invalid_envelope,
            "response contains a top-level error")
    if js_envelope.get("object") != "chat.completion":
        raise protocol._fail(
            protocol.k_err_invalid_envelope,
            "response object marker must be chat.completion")

    str_model = js_envelope.get("model")
    if not isinstance(str_model, str) or not str_model.strip():
        raise protocol._fail(
            protocol.k_err_invalid_envelope,
            "response model is missing or invalid")
    if expected_model is not None:
        if not isinstance(expected_model, str) or not expected_model:
            raise protocol._fail(
                protocol.k_err_invalid_request,
                "expected_model must be a non-empty string")
        if str_model != expected_model:
            raise protocol._fail(
                protocol.k_err_model_mismatch,
                "response model does not match expected model")

    str_response_id: Optional[str] = None
    js_id = js_envelope.get("id")
    if js_id is not None:
        if not isinstance(js_id, str) or not js_id:
            raise protocol._fail(
                protocol.k_err_invalid_envelope, "response id is invalid")
        str_response_id = js_id

    js_choices = js_envelope.get("choices")
    if not isinstance(js_choices, list):
        raise protocol._fail(
            protocol.k_err_invalid_envelope,
            "response choices is not a list")
    if not js_choices:
        raise protocol._fail(
            protocol.k_err_missing_output, "response has no choices")
    if len(js_choices) > 1:
        raise protocol._fail(
            protocol.k_err_multiple_texts,
            "response has multiple choices")

    js_choice = js_choices[0]
    if not isinstance(js_choice, dict):
        raise protocol._fail(
            protocol.k_err_invalid_envelope,
            "response choice is not an object")
    n_index = js_choice.get("index")
    if isinstance(n_index, bool) or not isinstance(n_index, int) or \
            n_index != 0:
        raise protocol._fail(
            protocol.k_err_invalid_envelope,
            "response choice index is not integer zero")

    js_message = js_choice.get("message")
    if not isinstance(js_message, dict):
        raise protocol._fail(
            protocol.k_err_invalid_envelope,
            "response choice message is not an object")
    if js_message.get("role") != "assistant":
        raise protocol._fail(
            protocol.k_err_invalid_envelope,
            "response message role is not assistant")
    if js_message.get("refusal") is not None:
        raise protocol._fail(
            protocol.k_err_refused, "response contains a refusal")
    js_tool_calls = js_message.get("tool_calls")
    if js_tool_calls is not None and js_tool_calls != []:
        raise protocol._fail(
            protocol.k_err_unsupported_output,
            "response contains tool calls")
    if js_message.get("function_call") is not None:
        raise protocol._fail(
            protocol.k_err_unsupported_output,
            "response contains a function call")

    str_finish_reason = js_choice.get("finish_reason")
    if not isinstance(str_finish_reason, str) or not str_finish_reason:
        raise protocol._fail(
            protocol.k_err_not_completed,
            "response finish_reason is missing or invalid")
    if str_finish_reason != "stop":
        if str_finish_reason == "length":
            raise protocol._fail(
                protocol.k_err_incomplete, "response was truncated")
        if str_finish_reason == "content_filter":
            raise protocol._fail(
                protocol.k_err_refused, "response was filtered")
        if str_finish_reason in ("tool_calls", "function_call"):
            raise protocol._fail(
                protocol.k_err_unsupported_output,
                "response finished for tool/function output")
        raise protocol._fail(
            protocol.k_err_not_completed,
            "response finish_reason is not stop")

    str_content = js_message.get("content")
    if not isinstance(str_content, str):
        raise protocol._fail(
            protocol.k_err_invalid_envelope,
            "response content is not a string")
    if not str_content.strip():
        raise protocol._fail(
            protocol.k_err_missing_output, "response content is empty")
    js_output = protocol._load_strict_json(str_content)
    if not isinstance(js_output, dict):
        raise protocol._fail(
            protocol.k_err_not_object,
            "assistant output is not a JSON object")
    return ChatCompletionsResult(
        output=js_output,
        model=str_model,
        response_id=str_response_id,
        finish_reason=str_finish_reason,
    )


__all__ = [
    "ChatCompletionsResult",
    "build_chat_completions_parts_request",
    "build_chat_completions_request",
    "k_image_detail",
    "k_output_mode_json_object",
    "k_output_mode_json_schema",
    "k_output_mode_prompt_json",
    "k_protocol",
    "k_supported_output_modes",
    "k_supported_token_fields",
    "k_token_field",
    "k_token_field_max_completion_tokens",
    "k_token_field_max_tokens",
    "parse_chat_completions_response",
]
