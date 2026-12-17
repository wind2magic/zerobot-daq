"""单个 AI 窗口的离线执行编排：codec + begin-call 授权门 + 注入 sender + validator。

本模块不联网、不读取密钥、不实现队列/租约/服务端状态，也不提供默认真实发送路径。
调用方必须显式注入：

- `begin_call(task_id, window_id, request_digest, call_key)`：返回本次调用的授权
  receipt；必须调用已认证后端，并且只在后端状态为 `kApplied` 时返回
  `granted=True`。pending/cached/accepted/replay/liveness 不明必须 raise 或
  `granted=False`，不能伪造已应用授权。
- `send(receipt, request_body)`：仅在 receipt 通过身份/摘要/许可校验后被调用一次；
  只应返回 2xx 原始响应体，非 2xx/超时/连接失败必须抛 `SendFailure`，且 sender
  自身也不得内部重试。r4.codes 必须传入具体 `PinnedResponsesSend`（内部只调用
  实际 `transport.send_responses_request`，按冻结根固定 `approved_base_url`）；
  默认官方仍可使用现有通用注入 callable，但任何显式绑定声明都必须与冻结根一致。
  不一致时在 begin-call 前失败，不发送。

`call_key` 是每次新执行的 32 位小写十六进制唯一键；调用方可显式传入，省略时由
本模块用 `secrets.token_hex(16)` 生成。同一次逻辑调用的 replay 必须复用同一个
`call_key`，不能重掷。receipt 的 `permit_id` 必须精确回显本次 `call_key`；旧执行的
cached `granted=True` 即使 task/window/digest 相同，也会因 permit 不匹配按 replay
拒绝。begin-call 一旦成功授权即消耗该次尝试预算；之后 sender not_sent 也只返回失败，
不会重新 begin 或重发。

执行顺序固定：冻结上下文预检 → 构造请求字节 → SHA-256 请求摘要 → begin-call →
校验 receipt → 唯一一次 sender 调用 → codec 解析（精确 expected_response_model）
→ 结果 validator。任何失败都返回小型 typed outcome；不会自动重试，不会在
begin-call 拒绝/不匹配时调用 sender，失败诊断不会放入 provider 正文、标签、证据、
密钥或异常文本。

`execute_prepared_window` 是新的 bounded typed 路径：接受 `ai_prompts` 的
`PromptBundle`、精确 `EvidencePart` 和实际固定 segment ID，用
`build_structured_request_body`（Responses）或
`ai_chat_completions_protocol.build_chat_completions_request`（Chat）生成媒体绑定
请求，并复用上述同一授权/发送核心。协议由冻结 `profile.protocol` 显式选择，
不做自动回退；Chat 另有 `execute_prepared_chat_window` 类型化入口和
`PinnedChatCompletionsSend`。
`ANNOTATION_CANDIDATE` 使用 annotation v1；`QC_ADVISORY` 只有在显式选择
`QC_SEGMENT_REVIEW` v2 Prompt 时才映射到逐 segment reviewed 结果，不回退旧
QC_ADVISORY validator。
"""

from __future__ import annotations

import hashlib
import secrets
from collections.abc import Callable, Collection, Mapping, Sequence
from dataclasses import dataclass, field
from typing import Any, Dict, Optional, Union

from . import ai_chat_completions_protocol as chat_protocol
from . import ai_prompts as prompts
from . import ai_responses_protocol as protocol
from . import ai_responses_transport as transport
from . import ai_window_result as result_validator

# 执行器结构错误码；解析/校验失败沿用对应模块的稳定 code。
k_code_invalid_input = "ai_invalid_request"
k_code_begin_call_failed = "ai_begin_call_failed"
k_code_grant_denied = "ai_grant_denied"
k_code_grant_invalid = "ai_grant_invalid"
k_code_grant_mismatch = "ai_grant_mismatch"
k_code_grant_replay = "ai_grant_replay"
k_code_prompt_task_mismatch = "ai_prompt_task_mismatch"
k_code_send_failed = "ai_send_failed"
k_code_sender_output_invalid = "ai_sender_output_invalid"

# Profile 协议字面量；默认保持既有 Responses 行为。
k_protocol_responses = "responses"
k_protocol_responses_alias = protocol.k_protocol  # openai_response
k_protocol_chat_completions = chat_protocol.k_protocol
k_output_mode_prompt_json = chat_protocol.k_output_mode_prompt_json
k_chat_token_field_default = chat_protocol.k_token_field_max_tokens

# 请求体积日志：只输出非秘密整数与冻结 step token，不输出任何请求内容。
k_fallback_step_tokens = frozenset({
    "image_size", "jpeg_quality", "sample_period", "resample",
})


def log_request_final(n_bytes: int, n_level: int = 0) -> None:
    """输出最终请求字节数与回退层级；只含整数，不输出任何请求内容。"""
    print(f"ai: request_bytes={int(n_bytes)} "
          f"fallback_level={int(n_level)}", flush=True)


def log_request_fallback_step(n_bytes: int, str_token: str) -> None:
    """输出一次确定性回退步骤；token 只能来自冻结集合。"""
    if str_token not in k_fallback_step_tokens:
        return
    print(f"ai: request_bytes={int(n_bytes)} "
          f"fallback_step={str_token}", flush=True)


# sender 只能回报传输层已定义的稳定错误常量；未知字符串一律收敛。
k_safe_sender_codes = frozenset({
    transport.k_err_invalid_base_url,
    transport.k_err_invalid_request,
    transport.k_err_capacity_exceeded,
    transport.k_err_invalid_api_key,
    transport.k_err_api_key_file,
    transport.k_err_api_key_file_unsafe,
    transport.k_err_api_key_file_unreadable,
    transport.k_err_api_key_file_too_large,
    transport.k_err_dns,
    transport.k_err_dns_non_global,
    transport.k_err_tls,
    transport.k_err_connect,
    transport.k_err_timeout,
    transport.k_err_send,
    transport.k_err_read,
    transport.k_err_http_status,
    transport.k_err_redirect,
    transport.k_err_streaming,
    transport.k_err_content_type,
    transport.k_err_content_encoding,
    transport.k_err_response_malformed,
    transport.k_err_response_truncated,
    transport.k_err_response_too_large,
})


@dataclass(frozen=True)
class FrozenProfile:
    """调用方冻结的 Profile 推理参数；不读取运行中配置或密钥。

    `base_url` 是本次执行冻结的可信 Responses/Chat 根，也是 decoder 与 sender
    必须共同绑定的端点来源；默认仍是官方 OpenAI。`protocol` 显式选择
    Responses（默认）或 Chat，不回退；`output_mode` 与 `chat_token_field` 只用于
    Chat，默认 `prompt_json` 与官方 R4 文档枚举的 `max_tokens`。
    """

    task_kind: str
    model: str
    expected_response_model: str
    instructions: str
    schema_name: str
    json_schema: Mapping[str, Any]
    max_output_tokens: int = 4096
    temperature: Optional[float] = None
    max_payload_bytes: int = protocol.k_max_payload_bytes
    base_url: str = protocol.k_default_base_url
    protocol: str = k_protocol_responses
    output_mode: Optional[str] = None
    chat_token_field: str = k_chat_token_field_default
    reasoning_effort: Optional[str] = None


@dataclass(frozen=True)
class FrozenPromptProfile:
    """准备 Prompt 路径的冻结模型参数；Prompt/Schema 来自 PromptBundle。

    `base_url` 与 `FrozenProfile` 同义：冻结的可信 Responses/Chat 根，默认官方；
    `protocol`/`output_mode`/`chat_token_field` 同样显式，默认保持
    Responses、prompt_json 与 max_tokens。
    """

    model: str
    expected_response_model: str
    max_output_tokens: int = 4096
    temperature: Optional[float] = None
    max_payload_bytes: int = protocol.k_max_payload_bytes
    base_url: str = protocol.k_default_base_url
    protocol: str = k_protocol_responses
    output_mode: Optional[str] = None
    chat_token_field: str = k_chat_token_field_default
    reasoning_effort: Optional[str] = None


@dataclass(frozen=True)
class PreparedPromptWindow:
    """已准备 Prompt + 冻结 evidence parts + 固定 segment ID 的窗口输入。

    `task_kind` 是实际任务类型：`ANNOTATION_CANDIDATE` 或 `QC_ADVISORY`。
    QC_ADVISORY 只有在 `prompt.task_kind == QC_SEGMENT_REVIEW` 且显式选择本路径
    时才能映射到 v2 结果；不会回退到旧 QC_ADVISORY 校验器。
    """

    task_id: str
    task_kind: str
    episode_id: str
    window_id: str
    window_start_us: int
    window_end_us: int
    prompt: prompts.PromptBundle
    evidence_parts: Sequence[prompts.EvidencePart]
    expected_event_ids: Collection[str] = ()
    allowed_labels: Optional[Mapping[str, Collection[str]]] = None
    max_total_evidence_refs: int = result_validator.k_max_total_evidence_refs
    # 本次执行应用的确定性质量/采样回退步数；仅用于值无关的请求日志。
    fallback_level: int = 0


@dataclass(frozen=True)
class FrozenWindow:
    """调用方冻结的单个窗口身份、物料化 parts 与校验白名单。"""

    task_id: str
    episode_id: str
    window_id: str
    window_start_us: int
    window_end_us: int
    parts: Sequence[Union[protocol.InputText, protocol.InputImage]]
    allowed_evidence_ids: Collection[str]
    allowed_labels: Optional[Mapping[str, Collection[str]]] = None
    known_rule_ids: Collection[str] = ()
    max_total_evidence_refs: int = result_validator.k_max_total_evidence_refs


@dataclass(frozen=True)
class GrantReceipt:
    """begin-call 返回的 typed receipt（本阶段的测试接口）。

    `permit_id` 必须精确回显本次执行的 `call_key`，不是任意可见 token；
    后端适配层只能把真实的 `kApplied` 状态映射为 `granted=True`。
    """

    granted: bool
    task_id: str
    window_id: str
    request_digest: str
    permit_id: str


@dataclass(frozen=True)
class WindowExecutionOutcome:
    """小型 typed 结果；失败不含原始正文/标签/证据/密钥。"""

    success: bool
    code: Optional[str]
    possibly_sent: bool
    request_digest: Optional[str]
    model: Optional[str] = None
    response_id: Optional[str] = None
    result: Optional[Dict[str, Any]] = None
    provider_response_received: bool = False


class SendFailure(Exception):
    """注入 sender 的稳定失败；`possibly_sent` 决定上层能否安全重试。"""

    def __init__(self, code: str, *, possibly_sent: bool) -> None:
        self.code = code
        self.possibly_sent = possibly_sent
        super().__init__(code)


BeginCallPort = Callable[[str, str, str, str], GrantReceipt]
SendPort = Callable[[GrantReceipt, bytes],
                    Union[bytes, bytearray, memoryview]]


def _resolve_trusted_endpoint(
    base_url: Any,
) -> Optional[protocol.ApprovedEndpoint]:
    """把冻结 base_url 解析为唯一已批准端点；其它值一律拒绝。"""
    try:
        endpoint = protocol.resolve_approved_endpoint(base_url)
    except protocol.ResponsesProtocolError:
        return None
    if endpoint is not protocol.k_official_endpoint and \
            endpoint is not protocol.k_r4codes_endpoint:
        return None
    return endpoint


def _send_failure_from_transport(
    exc: transport.ResponsesTransportError,
) -> SendFailure:
    """把 transport typed error 映射为 SendFailure，保守标记可能已发送。"""
    outcome = getattr(exc, "outcome", transport.k_outcome_unknown)
    b_possibly_sent = outcome != transport.k_outcome_not_sent
    code = getattr(exc, "code", None)
    if not isinstance(code, str) or not code:
        code = transport.k_err_send
    return SendFailure(code, possibly_sent=b_possibly_sent)


def normalize_protocol(value: Any) -> Optional[str]:
    """把显式 Profile 协议字面量归一为 Responses/Chat；其它值拒绝。"""
    if type(value) is not str:
        return None
    if value == k_protocol_responses or value == k_protocol_responses_alias:
        return k_protocol_responses
    if value == k_protocol_chat_completions:
        return k_protocol_chat_completions
    return None


def normalize_output_mode(profile: Any, str_protocol: str) -> Optional[str]:
    """按协议归一输出模式；None 使用协议默认值，未知组合拒绝。

    Responses 默认保持既有 `json_schema`；Chat 默认继续 `prompt_json`。
    Responses 仅支持 `json_schema`/`prompt_json`，Chat 支持三种已实现模式。
    """
    mode = getattr(profile, "output_mode", None)
    if mode is None:
        if str_protocol == k_protocol_chat_completions:
            return chat_protocol.k_output_mode_prompt_json
        return protocol.k_output_mode_json_schema
    if type(mode) is not str:
        return None
    if str_protocol == k_protocol_chat_completions:
        if mode in chat_protocol.k_supported_output_modes:
            return mode
        return None
    if mode in (protocol.k_output_mode_json_schema,
                protocol.k_output_mode_prompt_json):
        return mode
    return None


def _load_pinned_key(key_file: object) -> str:
    """读取一次性 API key；不缓存、不打印、不写入异常文本。"""
    try:
        return transport.load_api_key_from_file(key_file)
    except transport.ResponsesTransportError as exc:
        raise _send_failure_from_transport(exc) from None
    except Exception:
        # 密钥读取阶段尚未向 provider 发送任何请求。
        raise SendFailure(transport.k_err_api_key_file,
                          possibly_sent=False) from None


def _call_transport_once(fn_send: Callable[..., Any],
                         endpoint: protocol.ApprovedEndpoint,
                         str_api_key: str,
                         request_body: bytes,
                         ) -> Union[bytes, bytearray, memoryview]:
    """恰好调用一次已钉住端点的 transport 函数并映射 typed 错误。"""
    try:
        result = fn_send(
            api_key=str_api_key,
            request_body=request_body,
            approved_base_url=endpoint.base_url,
        )
    except transport.ResponsesTransportError as exc:
        raise _send_failure_from_transport(exc) from None
    except Exception:
        # 无法证明发送未发生：保守标记 possibly_sent。
        raise SendFailure(transport.k_err_send,
                          possibly_sent=True) from None
    if not isinstance(result, transport.ResponsesHttpResult):
        raise SendFailure(transport.k_err_response_malformed,
                          possibly_sent=True)
    return result.body


@dataclass(frozen=True)
class PinnedResponsesSend:
    """实际调用 `transport.send_responses_request` 的冻结 Responses sender。

    `base_url` 必须是唯一两个已批准 Responses 根之一；`key_file` 只通过
    `transport.load_api_key_from_file()` 在每次发送时读取，不保留、不打印，
    且不出现在 `repr` 中。执行器只对 r4.codes 接受本具体类型；官方默认仍允许
    现有测试的通用注入 callable（声明绑定必须匹配）。
    """

    base_url: str
    key_file: object = field(repr=False)

    @property
    def endpoint(self) -> Optional[protocol.ApprovedEndpoint]:
        """返回该冻结根解析出的已批准端点；非法根返回 None。"""
        return _resolve_trusted_endpoint(self.base_url)

    def __call__(self, receipt: GrantReceipt,
                 request_body: bytes) -> Union[bytes, bytearray, memoryview]:
        endpoint = self.endpoint
        if endpoint is None:
            raise SendFailure(transport.k_err_invalid_base_url,
                              possibly_sent=False)
        str_api_key = _load_pinned_key(self.key_file)
        return _call_transport_once(
            transport.send_responses_request, endpoint,
            str_api_key, request_body)


@dataclass(frozen=True)
class PinnedChatCompletionsSend:
    """实际调用 `transport.send_chat_completions_request` 的冻结 Chat sender。

    与 `PinnedResponsesSend` 同样只接受两个已批准根、每次从 owner-only key file
    读取密钥且不保留/打印；`repr` 不包含 key 路径。Chat 执行必须使用本具体
    类型，不接受任意 callable 自报绑定。
    """

    base_url: str
    key_file: object = field(repr=False)

    @property
    def endpoint(self) -> Optional[protocol.ApprovedEndpoint]:
        """返回该冻结根解析出的已批准端点；非法根返回 None。"""
        return _resolve_trusted_endpoint(self.base_url)

    def __call__(self, receipt: GrantReceipt,
                 request_body: bytes) -> Union[bytes, bytearray, memoryview]:
        endpoint = self.endpoint
        if endpoint is None:
            raise SendFailure(transport.k_err_invalid_base_url,
                              possibly_sent=False)
        str_api_key = _load_pinned_key(self.key_file)
        return _call_transport_once(
            transport.send_chat_completions_request, endpoint,
            str_api_key, request_body)


def _send_matches_protocol(send: Any,
                           endpoint: protocol.ApprovedEndpoint,
                           str_protocol: str) -> bool:
    """确认 sender 绑定与 decoder 端点一致，并执行协议专属类型门。

    Chat 始终要求具体 `PinnedChatCompletionsSend`；Responses 仅 r4 要求
    `PinnedResponsesSend`，官方默认保留现有通用注入 callable 测试缝，但任何
    显式 `endpoint`/`base_url`/`approved_base_url` 声明都必须匹配。
    """
    if str_protocol == k_protocol_chat_completions:
        return type(send) is PinnedChatCompletionsSend and \
            send.endpoint is endpoint
    if type(send) is PinnedChatCompletionsSend:
        # 具体 Chat sender 不能落入 Responses 的官方通用注入缝。
        return False
    if type(send) is PinnedResponsesSend:
        return send.endpoint is endpoint
    if endpoint is not protocol.k_official_endpoint:
        return False
    try:
        declared_endpoint = getattr(send, "endpoint", None)
        declared_base_url = getattr(send, "base_url", None)
        declared_approved_url = getattr(send, "approved_base_url", None)
    except Exception:
        return False
    if declared_endpoint is not None and declared_endpoint is not endpoint:
        return False
    for str_declared in (declared_base_url, declared_approved_url):
        if str_declared is not None and \
                _resolve_trusted_endpoint(str_declared) is not endpoint:
            return False
    return True


def _failure(code: str, possibly_sent: bool,
             request_digest: Optional[str], *,
             provider_response_received: bool = False) -> WindowExecutionOutcome:
    """构造失败 outcome。"""
    return WindowExecutionOutcome(
        success=False,
        code=code,
        possibly_sent=possibly_sent,
        request_digest=request_digest,
        provider_response_received=provider_response_received,
    )


def _is_visible_ascii(value: Any, n_max: int) -> bool:
    """非空、长度受限、无空格/控制的可见 ASCII 字符串。"""
    return (isinstance(value, str) and 1 <= len(value) <= n_max
            and all(0x21 <= ord(ch) <= 0x7E for ch in value))


def _is_id(value: Any) -> bool:
    """32 位小写十六进制 ID；task/window 的冻结身份在 begin-call 前先验。"""
    if not isinstance(value, str) or len(value) != 32:
        return False
    return all(ch in "0123456789abcdef" for ch in value)


def _preflight_context(profile: FrozenProfile,
                       window: FrozenWindow) -> Optional[str]:
    """用 validator 的空结果预检冻结上下文；失败返回稳定 code。

    只复用 validator 的上下文规则，不重复实现时间/白名单/限额逻辑。
    """
    js_empty = {
        "schema_version": 1,
        "task_kind": profile.task_kind,
        "episode_id": window.episode_id,
        "window_id": window.window_id,
        "items": [],
        "limitations": [],
    }
    try:
        result_validator.validate_window_result(
            js_empty,
            task_kind=profile.task_kind,
            episode_id=window.episode_id,
            window_id=window.window_id,
            window_start_us=window.window_start_us,
            window_end_us=window.window_end_us,
            allowed_evidence_ids=window.allowed_evidence_ids,
            allowed_labels=window.allowed_labels,
            known_rule_ids=window.known_rule_ids,
            max_total_evidence_refs=window.max_total_evidence_refs,
        )
    except result_validator.AiWindowResultError as exc:
        return exc.code
    return None


def _is_safe_int(value: Any) -> bool:
    """非 bool、0..±(2^53-1) 的整数。"""
    return (isinstance(value, int) and not isinstance(value, bool)
            and 0 <= value <= protocol.k_max_safe_integer)


def _prompt_mode(prepared: PreparedPromptWindow) -> Optional[str]:
    """显式映射实际 task_kind 到 Prompt 路径；不提供任何 fallback。"""
    prompt = prepared.prompt
    if prepared.task_kind == result_validator.k_task_annotation:
        if prompt.task_kind != result_validator.k_task_annotation:
            return None
        if prompt.schema_name != prompts.k_schema_name_annotation:
            return None
        if prompt.schema_version != prompts.k_schema_version_annotation:
            return None
        return "annotation"
    if prepared.task_kind == result_validator.k_task_qc:
        # QC_ADVISORY 只有在显式选择 QC_SEGMENT_REVIEW v2 Prompt 时成立。
        if prompt.task_kind != prompts.k_task_qc_review:
            return None
        if prompt.schema_name != prompts.k_schema_name_qc_review:
            return None
        if prompt.schema_version != prompts.k_schema_version_qc_review:
            return None
        return "qc_review"
    return None


def _prompt_schema_const(prompt: prompts.PromptBundle,
                         str_key: str) -> Optional[str]:
    """读 Schema 的 episode_id/window_id const。"""
    try:
        value = prompt.json_schema["properties"][str_key]["const"]
    except (KeyError, TypeError):
        return None
    return value if isinstance(value, str) else None


def _prompt_schema_ids(prompt: prompts.PromptBundle,
                       str_item_key: str) -> Optional[frozenset]:
    """读 Schema 的 label_id/event_id 精确枚举。"""
    try:
        enum = prompt.json_schema["properties"]["items"]["items"] \
            ["properties"][str_item_key]["enum"]
    except (KeyError, TypeError):
        return None
    if not isinstance(enum, list) or not enum:
        return None
    set_out = set()
    for str_value in enum:
        if not _is_id(str_value):
            return None
        set_out.add(str_value)
    return frozenset(set_out)


def _prompt_schema_evidence_ids(
    prompt: prompts.PromptBundle,
) -> Optional[frozenset]:
    """读 Schema 的 evidence_ids.items 精确枚举。"""
    try:
        enum = prompt.json_schema["properties"]["items"]["items"] \
            ["properties"]["evidence_ids"]["items"]["enum"]
    except (KeyError, TypeError):
        return None
    if not isinstance(enum, list) or not enum:
        return None
    set_out = set()
    for str_value in enum:
        if not _is_id(str_value):
            return None
        set_out.add(str_value)
    return frozenset(set_out)


def _prompt_schema_arms(prompt: prompts.PromptBundle) -> Optional[frozenset]:
    """读标注 Schema 的 attrs.arm 精确枚举。"""
    try:
        enum = prompt.json_schema["properties"]["items"]["items"] \
            ["properties"]["attrs"]["properties"]["arm"]["anyOf"][0]["enum"]
    except (KeyError, IndexError, TypeError):
        return None
    if not isinstance(enum, list) or not enum:
        return None
    set_out = set()
    for str_value in enum:
        if not isinstance(str_value, str) or \
                str_value not in result_validator.k_arms:
            return None
        set_out.add(str_value)
    return frozenset(set_out)


def _prompt_schema_limitations(
    prompt: prompts.PromptBundle,
) -> Optional[frozenset]:
    """读 Schema 允许的 limitation 枚举；空数组 Schema 返回空集合。"""
    try:
        js_limitations = prompt.json_schema["properties"]["limitations"]
    except (KeyError, TypeError):
        return None
    if not isinstance(js_limitations, Mapping):
        return None
    if js_limitations.get("maxItems") == 0:
        return frozenset()
    js_items = js_limitations.get("items")
    if not isinstance(js_items, Mapping):
        return None
    enum = js_items.get("enum")
    if not isinstance(enum, list) or not enum:
        return None
    set_out = set()
    for str_limitation in enum:
        if not isinstance(str_limitation, str) or \
                str_limitation not in prompts.k_limitations:
            return None
        set_out.add(str_limitation)
    return frozenset(set_out)


def _prompt_schema_annotation_window(
    prompt: prompts.PromptBundle,
) -> Optional[tuple[int, int]]:
    """从标注 Schema 的 item 时间边界恢复冻结窗口。"""
    try:
        js_props = prompt.json_schema["properties"]["items"]["items"] \
            ["properties"]
        n_start = js_props["start_us"]["anyOf"][0]["minimum"]
        n_end = js_props["end_us"]["anyOf"][0]["maximum"]
    except (KeyError, IndexError, TypeError):
        return None
    if not _is_safe_int(n_start) or not _is_safe_int(n_end) or n_start >= n_end:
        return None
    return n_start, n_end


def _normalize_prepared_labels(
    allowed_labels: Optional[Mapping[str, Collection[str]]],
) -> Optional[Dict[str, frozenset]]:
    """冻结标注按 kind 的标签白名单；未知 kind/重复/非法 ID 拒绝。

    空映射与全空的 kind 集合现在是合法的：激活可能没有批准任何预设标签，
    模型只输出自由文本 note。`None` 仍表示"本路径不带标签"（QC）。
    """
    if allowed_labels is None:
        return None
    if not isinstance(allowed_labels, Mapping):
        return None
    if set(allowed_labels.keys()) - result_validator.k_annotation_kinds:
        return None
    map_out: Dict[str, frozenset] = {}
    for str_kind in result_validator.k_annotation_kinds:
        values = allowed_labels.get(str_kind, ())
        if isinstance(values, (str, bytes)) or \
                not isinstance(values, Collection):
            return None
        set_ids = set()
        for str_label_id in values:
            if not _is_id(str_label_id) or str_label_id in set_ids:
                return None
            set_ids.add(str_label_id)
        map_out[str_kind] = frozenset(set_ids)
    return map_out


def _prompt_schema_label_ids(prompt: prompts.PromptBundle) -> Optional[frozenset]:
    """读 Schema 的 label_id 精确枚举；属性缺省表示"无预设标签"，返回空集。"""
    try:
        js_properties = prompt.json_schema["properties"]["items"]["items"] \
            ["properties"]
    except (KeyError, TypeError):
        return None
    if not isinstance(js_properties, Mapping):
        return None
    if "label_id" not in js_properties:
        return frozenset()
    js_label = js_properties["label_id"]
    if not isinstance(js_label, Mapping):
        return None
    enum = js_label.get("enum")
    if not isinstance(enum, list) or not enum:
        return None
    set_out = set()
    for str_value in enum:
        if not _is_id(str_value):
            return None
        set_out.add(str_value)
    return frozenset(set_out)


def _normalize_expected_events(values: Collection[str]) -> Optional[List[str]]:
    """冻结 QC 逐条复核的 event_id：非空、唯一、32hex。"""
    if isinstance(values, (str, bytes)) or not isinstance(values, Collection):
        return None
    set_seen = set()
    lst_out: List[str] = []
    for str_event_id in values:
        if not _is_id(str_event_id) or str_event_id in set_seen:
            return None
        set_seen.add(str_event_id)
        lst_out.append(str_event_id)
    if not lst_out:
        return None
    return sorted(lst_out)


def _prompt_evidence_ids(prompt: prompts.PromptBundle) -> Optional[List[str]]:
    """从 PromptBundle 冻结 evidence 描述符取唯一证据 ID 列表。"""
    if not isinstance(prompt.evidence, tuple) or not prompt.evidence:
        return None
    set_seen = set()
    lst_out: List[str] = []
    for descriptor in prompt.evidence:
        if not isinstance(descriptor, prompts.EvidenceDescriptor):
            return None
        str_evidence_id = descriptor.evidence_id
        if not _is_id(str_evidence_id) or str_evidence_id in set_seen:
            return None
        set_seen.add(str_evidence_id)
        lst_out.append(str_evidence_id)
    if len(lst_out) > prompts.k_max_evidence_manifest_items:
        return None
    return lst_out


def _build_prompt_validator(
    prepared: PreparedPromptWindow,
    str_mode: str,
) -> tuple[Optional[Callable[[Dict[str, Any]], Dict[str, Any]]],
           Optional[str]]:
    """校验 Prompt/Schema 冻结绑定并返回成功结果校验闭包。"""
    prompt = prepared.prompt
    if _prompt_schema_const(prompt, "episode_id") != prepared.episode_id:
        return None, k_code_invalid_input
    if _prompt_schema_const(prompt, "window_id") != prepared.window_id:
        return None, k_code_invalid_input
    if _prompt_schema_const(prompt, "task_kind") != prompt.task_kind:
        return None, k_code_invalid_input
    try:
        n_schema_version = prompt.json_schema["properties"] \
            ["schema_version"]["const"]
    except (KeyError, TypeError):
        return None, k_code_invalid_input
    if isinstance(n_schema_version, bool) or \
            not isinstance(n_schema_version, int) or \
            n_schema_version != prompt.schema_version:
        return None, k_code_invalid_input
    lst_evidence_ids = _prompt_evidence_ids(prompt)
    if lst_evidence_ids is None:
        return None, k_code_invalid_input
    set_schema_evidence = _prompt_schema_evidence_ids(prompt)
    if set_schema_evidence is None or \
            set(lst_evidence_ids) != set_schema_evidence:
        return None, k_code_invalid_input
    set_limitations = _prompt_schema_limitations(prompt)
    if set_limitations is None:
        return None, k_code_invalid_input

    if str_mode == "annotation":
        if prepared.expected_event_ids:
            return None, k_code_invalid_input
        if not _is_safe_int(prepared.max_total_evidence_refs) or \
                not 1 <= prepared.max_total_evidence_refs <= \
                result_validator.k_max_total_evidence_refs:
            return None, k_code_invalid_input
        map_allowed_labels = _normalize_prepared_labels(
            prepared.allowed_labels)
        if map_allowed_labels is None:
            return None, k_code_invalid_input
        set_schema_labels = _prompt_schema_label_ids(prompt)
        if set_schema_labels is None:
            return None, k_code_invalid_input
        set_union = set()
        for set_values in map_allowed_labels.values():
            set_union.update(set_values)
        if set_union != set_schema_labels:
            return None, k_code_invalid_input
        if _prompt_schema_annotation_window(prompt) != (
                prepared.window_start_us, prepared.window_end_us):
            return None, k_code_invalid_input
        tpl_arms = prompt.allowed_arms
        if not isinstance(tpl_arms, tuple) or not tpl_arms or \
                len(set(tpl_arms)) != len(tpl_arms) or \
                any(str_arm not in result_validator.k_arms
                    for str_arm in tpl_arms):
            return None, k_code_invalid_input
        set_schema_arms = _prompt_schema_arms(prompt)
        if set_schema_arms is None or set(tpl_arms) != set_schema_arms:
            return None, k_code_invalid_input

        def _validate_annotation(js_result: Dict[str, Any]) -> Dict[str, Any]:
            return prompts.validate_annotation_result(
                js_result,
                episode_id=prepared.episode_id,
                window_id=prepared.window_id,
                window_start_us=prepared.window_start_us,
                window_end_us=prepared.window_end_us,
                allowed_labels=map_allowed_labels,
                allowed_evidence_ids=lst_evidence_ids,
                allowed_limitations=set_limitations,
                allowed_arms=tpl_arms,
                max_total_evidence_refs=prepared.max_total_evidence_refs,
            )
        return _validate_annotation, None

    lst_event_ids = _normalize_expected_events(prepared.expected_event_ids)
    if lst_event_ids is None:
        return None, k_code_invalid_input
    set_schema_events = _prompt_schema_ids(prompt, "event_id")
    if set_schema_events is None or \
            set(lst_event_ids) != set_schema_events or \
            len(lst_event_ids) != len(set_schema_events):
        return None, k_code_invalid_input

    def _validate_qc_review(js_result: Dict[str, Any]) -> Dict[str, Any]:
        return prompts.validate_qc_review_result(
            js_result,
            episode_id=prepared.episode_id,
            window_id=prepared.window_id,
            expected_event_ids=lst_event_ids,
            allowed_evidence_ids=lst_evidence_ids,
            allowed_limitations=set_limitations,
        )
    return _validate_qc_review, None


def _grant_error(receipt: Any, task_id: str, window_id: str,
                 str_request_digest: str,
                 str_call_key: str) -> Optional[str]:
    """校验 receipt 是否本次、已授权、身份/摘要/permit 全部匹配。"""
    if not isinstance(receipt, GrantReceipt):
        return k_code_grant_invalid
    if receipt.granted is False:
        return k_code_grant_denied
    if receipt.granted is not True:
        return k_code_grant_invalid
    if (receipt.task_id != task_id
            or receipt.window_id != window_id
            or receipt.request_digest != str_request_digest):
        # 旧请求/错窗口的 receipt 不能触发发送。
        return k_code_grant_mismatch
    if not _is_id(receipt.permit_id):
        return k_code_grant_invalid
    if receipt.permit_id != str_call_key:
        # 同 task/window/digest 的 cached granted receipt 也必须因新 call_key 拒绝。
        return k_code_grant_replay
    return None


def _safe_sender_code(value: Any) -> str:
    """只放行 transport 已定义的稳定错误常量；未知值一律收敛。"""
    if isinstance(value, str) and value in k_safe_sender_codes:
        return value
    return k_code_send_failed


def _debug_capture_failure(task_id: str, stage: str, exc: BaseException,
                           raw_response: Any) -> None:
    """诊断用：把失败原因与响应片段写入本机 0600 文件（默认关闭，不写日志）。

    仅当环境变量 `SP_AI_DEBUG_CAPTURE_DIR` 非空时启用；内容包含错误码、静态消息、
    item 下标与响应文本前 8 KiB，用于定位模型输出为何未通过校验。不含凭据。
    """
    import json as _json
    import os as _os
    import pathlib as _pathlib
    import time as _time

    str_dir = _os.environ.get("SP_AI_DEBUG_CAPTURE_DIR", "").strip()
    if str_dir == "":
        return
    try:
        js = {
            "task_id": task_id,
            "stage": stage,
            "error_code": getattr(exc, "code", None),
            "error_message": str(getattr(exc, "message", exc))[:500],
            "item_index": getattr(exc, "item_index", None),
            "response_text": bytes(raw_response)[:8192].decode("utf-8", "replace"),
        }
        str_path = _pathlib.Path(str_dir) / (
            f"ai-debug-{task_id}-{int(_time.time() * 1000)}.json")
        n_fd = _os.open(str(str_path),
                        _os.O_WRONLY | _os.O_CREAT | _os.O_TRUNC, 0o600)
        with _os.fdopen(n_fd, "w", encoding="utf-8") as fh:
            fh.write(_json.dumps(js, ensure_ascii=False, indent=1))
    except Exception:
        # 诊断失败绝不影响执行结果。
        return


def _execute_request_core(
    *,
    task_id: str,
    window_id: str,
    request_body: bytes,
    parse_response: Callable[[bytes], Any],
    validate_result: Callable[[Dict[str, Any]], Dict[str, Any]],
    begin_call: BeginCallPort,
    send: SendPort,
    call_key: str,
) -> WindowExecutionOutcome:
    """共享核心：摘要、begin-call、grant 校验、唯一发送、解析、结果校验。

    该函数不构造请求、不重试、不重复 begin/send，也不回退到其它 validator。
    `parse_response` 由本模块按冻结协议构造，只解析本次 sender 返回的字节。
    """
    str_request_digest = hashlib.sha256(request_body).hexdigest()

    try:
        receipt = begin_call(task_id, window_id, str_request_digest, call_key)
    except Exception:
        return _failure(k_code_begin_call_failed, False, str_request_digest)

    str_grant_error = _grant_error(
        receipt, task_id, window_id, str_request_digest, call_key)
    if str_grant_error is not None:
        return _failure(str_grant_error, False, str_request_digest)

    # 唯一一次 sender 调用；此处及之后都没有重试分支。
    try:
        raw_response = send(receipt, request_body)
    except SendFailure as exc:
        b_possibly_sent = getattr(exc, "possibly_sent", True)
        if not isinstance(b_possibly_sent, bool):
            b_possibly_sent = True
        return _failure(_safe_sender_code(getattr(exc, "code", None)),
                        b_possibly_sent, str_request_digest)
    except Exception:
        # 未分类异常无法证明未发送，保守标记可能已发送，不重试。
        return _failure(k_code_send_failed, True, str_request_digest)

    if not isinstance(raw_response, (bytes, bytearray, memoryview)):
        return _failure(k_code_sender_output_invalid, True,
                        str_request_digest)

    try:
        parsed = parse_response(raw_response)
    except protocol.ResponsesProtocolError as exc:
        _debug_capture_failure(task_id, "parse_response", exc, raw_response)
        return _failure(exc.code, True, str_request_digest, provider_response_received=True)
    except Exception as exc:
        _debug_capture_failure(task_id, "parse_response", exc, raw_response)
        return _failure(k_code_sender_output_invalid, True, str_request_digest)

    try:
        js_validated = validate_result(parsed.output)
    except (result_validator.AiWindowResultError, prompts.AiPromptError) as exc:
        _debug_capture_failure(task_id, "validate_result", exc, raw_response)
        return _failure(exc.code, True, str_request_digest, provider_response_received=True)
    except Exception as exc:
        # 校验器异常也 fail closed，但不回退其它类型或重复发送。
        _debug_capture_failure(task_id, "validate_result", exc, raw_response)
        return _failure(k_code_invalid_input, True, str_request_digest)

    return WindowExecutionOutcome(
        success=True,
        code=None,
        possibly_sent=True,
        request_digest=str_request_digest,
        model=parsed.model,
        response_id=parsed.response_id,
        result=js_validated,
        provider_response_received=True,
    )


def execute_window(
    *,
    profile: FrozenProfile,
    window: FrozenWindow,
    begin_call: BeginCallPort,
    send: SendPort,
    call_key: Optional[str] = None,
) -> WindowExecutionOutcome:
    """执行一个旧 §8 标注窗口的离线 AI 调用编排。

    Args:
        profile: 冻结的模型/Prompt/Schema/生成参数。
        window: 冻结的任务/窗口身份、物料化 parts 与校验白名单。
        begin_call: 必填注入的 begin-call 端口；携带本次请求摘要和 call_key 申请授权。
        send: 必填注入的 sender；仅在本次授权 receipt 完全匹配后调用一次。
        call_key: 32 位小写十六进制每次执行键；None 时生成
            `secrets.token_hex(16)`。同一逻辑调用的 replay 必须传入同一个值。

    Returns:
        `WindowExecutionOutcome`；成功时含请求摘要、实际 model、response id 和
        已通过窗口 validator 的结果对象；失败时只有稳定 code/possibly_sent。

    Note:
        本函数不做任何自动重试。begin-call 授权成功即消耗该次尝试预算；sender
        超时、异常、not_sent 或模型拒答后都不会重新 begin/send。
    """
    if not isinstance(profile, FrozenProfile) or \
            not isinstance(window, FrozenWindow):
        return _failure(k_code_invalid_input, False, None)
    if not callable(begin_call) or not callable(send):
        return _failure(k_code_invalid_input, False, None)
    if not _is_id(window.task_id) or not _is_id(window.window_id):
        return _failure(k_code_invalid_input, False, None)
    if not _is_visible_ascii(profile.expected_response_model,
                             protocol.k_max_model_chars):
        return _failure(k_code_invalid_input, False, None)
    str_protocol = normalize_protocol(profile.protocol)
    if str_protocol is None:
        return _failure(k_code_invalid_input, False, None)
    str_output_mode = normalize_output_mode(profile, str_protocol)
    if str_output_mode is None:
        return _failure(k_code_invalid_input, False, None)
    endpoint = _resolve_trusted_endpoint(profile.base_url)
    if endpoint is None or \
            not _send_matches_protocol(send, endpoint, str_protocol):
        # 冻结根不受信或与 sender 固定端点不一致：不 begin、不发送。
        return _failure(k_code_invalid_input, False, None)
    if call_key is None:
        str_call_key = secrets.token_hex(16)
    elif not _is_id(call_key):
        return _failure(k_code_invalid_input, False, None)
    else:
        str_call_key = call_key

    try:
        str_context_error = _preflight_context(profile, window)
    except Exception:
        return _failure(k_code_invalid_input, False, None)
    if str_context_error is not None:
        return _failure(str_context_error, False, None)

    try:
        str_instructions = _instructions_for_mode(
            profile.instructions, profile.json_schema,
            str_protocol, str_output_mode)
        if str_protocol == k_protocol_chat_completions:
            b_request = chat_protocol.build_chat_completions_parts_request(
                model=profile.model,
                instructions=str_instructions,
                parts=window.parts,
                output_mode=str_output_mode,
                json_schema=profile.json_schema,
                schema_name=profile.schema_name,
                token_field=profile.chat_token_field,
                max_output_tokens=profile.max_output_tokens,
                temperature=profile.temperature,
                reasoning_effort=profile.reasoning_effort,
                max_payload_bytes=profile.max_payload_bytes,
            )
        else:
            b_request = protocol.build_responses_request(
                model=profile.model,
                instructions=str_instructions,
                parts=window.parts,
                json_schema=profile.json_schema,
                schema_name=profile.schema_name,
                max_output_tokens=profile.max_output_tokens,
                temperature=profile.temperature,
                reasoning_effort=profile.reasoning_effort,
                max_payload_bytes=profile.max_payload_bytes,
                output_mode=str_output_mode,
            )
    except (protocol.ResponsesProtocolError, prompts.AiPromptError) as exc:
        return _failure(exc.code, False, None)
    except Exception:
        return _failure(k_code_invalid_input, False, None)

    def _validate_v1(js_output: Dict[str, Any]) -> Dict[str, Any]:
        return result_validator.validate_window_result(
            js_output,
            task_kind=profile.task_kind,
            episode_id=window.episode_id,
            window_id=window.window_id,
            window_start_us=window.window_start_us,
            window_end_us=window.window_end_us,
            allowed_evidence_ids=window.allowed_evidence_ids,
            allowed_labels=window.allowed_labels,
            known_rule_ids=window.known_rule_ids,
            max_total_evidence_refs=window.max_total_evidence_refs,
        )

    if str_protocol == k_protocol_chat_completions:
        def _parse_chat(raw_response: bytes):
            return chat_protocol.parse_chat_completions_response(
                raw_response,
                expected_model=profile.expected_response_model,
            )
        fn_parse = _parse_chat
    else:
        def _parse_responses(raw_response: bytes):
            return protocol.parse_responses_response(
                raw_response,
                expected_model=profile.expected_response_model,
                endpoint=endpoint,
            )
        fn_parse = _parse_responses

    return _execute_request_core(
        task_id=window.task_id,
        window_id=window.window_id,
        request_body=b_request,
        parse_response=fn_parse,
        validate_result=_validate_v1,
        begin_call=begin_call,
        send=send,
        call_key=str_call_key,
    )


def _instructions_for_mode(
    instructions: str,
    json_schema: Mapping[str, Any],
    str_protocol: str,
    str_output_mode: str,
) -> str:
    """prompt_json / Chat json_object 需要把冻结 Schema 放进可信指令。"""
    if str_output_mode == protocol.k_output_mode_prompt_json:
        return prompts.build_prompt_json_instructions(
            instructions, json_schema)
    if str_protocol == k_protocol_chat_completions and \
            str_output_mode == chat_protocol.k_output_mode_json_object:
        return prompts.build_prompt_json_instructions(
            instructions, json_schema)
    return instructions


def build_prepared_request_body(
    profile: FrozenPromptProfile,
    prepared: PreparedPromptWindow,
) -> bytes:
    """确定性地构造 issued prepared 请求字节；不做 begin/send。

    这是 executor 与后续 port/receipt lane 共用的唯一 prepared wire builder。
    `prompt_json`（以及 Chat `json_object`）会把冻结 PromptBundle 的精确 Schema
    序列化进可信 system instructions，并省略结构化格式字段；Responses 默认
    仍是 `json_schema`。不支持的协议/模式组合直接抛 typed error。
    """
    if not isinstance(profile, FrozenPromptProfile) or \
            not isinstance(prepared, PreparedPromptWindow):
        raise protocol.ResponsesProtocolError(
            protocol.k_err_invalid_request,
            "prepared request input is invalid")
    str_protocol = normalize_protocol(profile.protocol)
    if str_protocol is None:
        raise protocol.ResponsesProtocolError(
            protocol.k_err_invalid_request, "protocol is not supported")
    str_output_mode = normalize_output_mode(profile, str_protocol)
    if str_output_mode is None:
        raise protocol.ResponsesProtocolError(
            protocol.k_err_invalid_request,
            "output mode is not supported for this protocol")
    if not isinstance(prepared.prompt, prompts.PromptBundle):
        raise protocol.ResponsesProtocolError(
            protocol.k_err_invalid_request, "prompt bundle is invalid")
    str_instructions = _instructions_for_mode(
        prepared.prompt.instructions, prepared.prompt.json_schema,
        str_protocol, str_output_mode)
    if str_protocol == k_protocol_chat_completions:
        return chat_protocol.build_chat_completions_request(
            prepared.prompt,
            model=profile.model,
            evidence_parts=prepared.evidence_parts,
            output_mode=str_output_mode,
            token_field=profile.chat_token_field,
            system_instructions=str_instructions,
            max_output_tokens=profile.max_output_tokens,
            temperature=profile.temperature,
            reasoning_effort=profile.reasoning_effort,
            max_payload_bytes=profile.max_payload_bytes,
        )
    return prompts.build_structured_request_body(
        prepared.prompt,
        model=profile.model,
        evidence_parts=prepared.evidence_parts,
        max_output_tokens=profile.max_output_tokens,
        temperature=profile.temperature,
        reasoning_effort=profile.reasoning_effort,
        output_mode=str_output_mode,
        instructions=str_instructions,
        max_payload_bytes=profile.max_payload_bytes,
    )


def execute_prepared_window(
    *,
    profile: FrozenPromptProfile,
    prepared: PreparedPromptWindow,
    begin_call: BeginCallPort,
    send: SendPort,
    call_key: Optional[str] = None,
) -> WindowExecutionOutcome:
    """执行已准备 Prompt + 冻结 evidence + 固定 segment ID 的窗口。

    支持两条显式路径：

    - `task_kind=ANNOTATION_CANDIDATE` -> annotation v1 PromptBundle；
    - `task_kind=QC_ADVISORY` -> 仅当 PromptBundle 是 `QC_SEGMENT_REVIEW` v2 时
      映射到逐 segment reviewed 结果。绝不会回退到旧 QC_ADVISORY validator。

    请求协议由冻结 `profile.protocol` 显式决定：Responses 使用现有
    `build_structured_request_body`；Chat 使用 `ai_chat_completions_protocol`
    从同一 PromptBundle/evidence parts 构造。两条路径共用同一
    begin-call/摘要/permit/唯一 send 门，不做协议回退。

    Args:
        profile: 冻结的模型、expected response model、协议与生成参数。
        prepared: 已准备 Prompt、冻结 EvidencePart 序列、实际固定 event ID。
        begin_call: 必填注入的 begin-call 端口。
        send: 必填注入的 sender；授权通过后只调用一次。
        call_key: 32 位小写十六进制每次执行键；None 时生成。

    Returns:
        `WindowExecutionOutcome`；成功后 result 为 annotation v1 或
        `QC_SEGMENT_REVIEW` v2 的已校验对象。
    """
    if not isinstance(profile, FrozenPromptProfile):
        return _failure(k_code_invalid_input, False, None)
    str_protocol = normalize_protocol(profile.protocol)
    if str_protocol is None:
        return _failure(k_code_invalid_input, False, None)
    return _execute_prepared_window_impl(
        profile=profile, prepared=prepared, begin_call=begin_call,
        send=send, call_key=call_key, str_protocol=str_protocol)


def execute_prepared_chat_window(
    *,
    profile: FrozenPromptProfile,
    prepared: PreparedPromptWindow,
    begin_call: BeginCallPort,
    send: PinnedChatCompletionsSend,
    call_key: Optional[str] = None,
) -> WindowExecutionOutcome:
    """显式 Chat Completions prepared-window 入口。

    只接受 `protocol=chat_completions` 和具体 `PinnedChatCompletionsSend`；
    不做 Responses 回退、不重试。语义校验仍复用 annotation/QC validators。
    """
    if not isinstance(profile, FrozenPromptProfile):
        return _failure(k_code_invalid_input, False, None)
    if normalize_protocol(profile.protocol) != k_protocol_chat_completions:
        return _failure(k_code_invalid_input, False, None)
    return _execute_prepared_window_impl(
        profile=profile, prepared=prepared, begin_call=begin_call,
        send=send, call_key=call_key,
        str_protocol=k_protocol_chat_completions)


def _execute_prepared_window_impl(
    *,
    profile: FrozenPromptProfile,
    prepared: PreparedPromptWindow,
    begin_call: BeginCallPort,
    send: SendPort,
    call_key: Optional[str],
    str_protocol: str,
) -> WindowExecutionOutcome:
    """prepared 路径的共享实现；协议已由调用方显式归一。"""
    if not isinstance(prepared, PreparedPromptWindow):
        return _failure(k_code_invalid_input, False, None)
    if not callable(begin_call) or not callable(send):
        return _failure(k_code_invalid_input, False, None)
    if normalize_output_mode(profile, str_protocol) is None:
        return _failure(k_code_invalid_input, False, None)
    if not _is_id(prepared.task_id) or not _is_id(prepared.window_id):
        return _failure(k_code_invalid_input, False, None)
    if not _is_visible_ascii(profile.expected_response_model,
                             protocol.k_max_model_chars):
        return _failure(k_code_invalid_input, False, None)
    endpoint = _resolve_trusted_endpoint(profile.base_url)
    if endpoint is None or \
            not _send_matches_protocol(send, endpoint, str_protocol):
        # decoder 与 sender 必须来自同一条冻结可信根；不匹配则不 begin/发送。
        return _failure(k_code_invalid_input, False, None)
    if isinstance(profile.max_payload_bytes, bool) or \
            not isinstance(profile.max_payload_bytes, int) or \
            not 1 <= profile.max_payload_bytes <= protocol.k_max_payload_bytes:
        return _failure(k_code_invalid_input, False, None)
    if not _is_safe_int(prepared.window_start_us) or \
            not _is_safe_int(prepared.window_end_us) or \
            prepared.window_start_us >= prepared.window_end_us:
        return _failure(k_code_invalid_input, False, None)
    if not isinstance(prepared.prompt, prompts.PromptBundle):
        return _failure(k_code_invalid_input, False, None)
    if call_key is None:
        str_call_key = secrets.token_hex(16)
    elif not _is_id(call_key):
        return _failure(k_code_invalid_input, False, None)
    else:
        str_call_key = call_key

    str_mode = _prompt_mode(prepared)
    if str_mode is None:
        return _failure(k_code_prompt_task_mismatch, False, None)

    try:
        fn_validate, str_prompt_error = _build_prompt_validator(
            prepared, str_mode)
    except Exception:
        return _failure(k_code_invalid_input, False, None)
    if str_prompt_error is not None or fn_validate is None:
        return _failure(str_prompt_error or k_code_invalid_input, False, None)

    try:
        b_request = build_prepared_request_body(profile, prepared)
    except prompts.AiPromptError as exc:
        return _failure(exc.code, False, None)
    except protocol.ResponsesProtocolError as exc:
        return _failure(exc.code, False, None)
    except Exception:
        return _failure(k_code_invalid_input, False, None)
    if len(b_request) > profile.max_payload_bytes:
        return _failure(protocol.k_err_capacity_exceeded, False, None)

    if str_protocol == k_protocol_chat_completions:
        def _parse_chat(raw_response: bytes):
            return chat_protocol.parse_chat_completions_response(
                raw_response,
                expected_model=profile.expected_response_model,
            )
        fn_parse = _parse_chat
    else:
        def _parse_responses(raw_response: bytes):
            return protocol.parse_responses_response(
                raw_response,
                expected_model=profile.expected_response_model,
                endpoint=endpoint,
            )
        fn_parse = _parse_responses

    return _execute_request_core(
        task_id=prepared.task_id,
        window_id=prepared.window_id,
        request_body=b_request,
        parse_response=fn_parse,
        validate_result=fn_validate,
        begin_call=begin_call,
        send=send,
        call_key=str_call_key,
    )


__all__ = [
    "BeginCallPort",
    "FrozenProfile",
    "FrozenPromptProfile",
    "FrozenWindow",
    "GrantReceipt",
    "PinnedChatCompletionsSend",
    "PinnedResponsesSend",
    "PreparedPromptWindow",
    "SendFailure",
    "SendPort",
    "WindowExecutionOutcome",
    "build_prepared_request_body",
    "execute_prepared_chat_window",
    "execute_prepared_window",
    "execute_window",
    "k_code_begin_call_failed",
    "k_code_grant_denied",
    "k_code_grant_invalid",
    "k_code_grant_mismatch",
    "k_code_grant_replay",
    "k_code_invalid_input",
    "k_code_prompt_task_mismatch",
    "k_code_send_failed",
    "k_code_sender_output_invalid",
    "k_chat_token_field_default",
    "k_output_mode_prompt_json",
    "k_protocol_chat_completions",
    "k_protocol_responses",
    "log_request_fallback_step",
    "log_request_final",
    "normalize_output_mode",
    "normalize_protocol",
]
