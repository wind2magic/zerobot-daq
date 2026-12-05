"""OpenAI Responses（外部配置协议字面量 `openai_response`）纯协议适配。

本模块只负责线格式：

- 构造首版允许的 `/v1/responses` 请求体：显式 model/instructions、按顺序排列的
  `input_text` 与内联 JPEG `input_image`（data URL），固定 `stream=false`、
  `store=false`，只发送严格 `text.format` JSON Schema，不带 tools、远程 URL、
  previous_response_id、conversation、background 或平台会话。
- 默认只规范化官方 base_url；另有一个显式、精确匹配的部署可信绑定
  `https://api.r4.codes/v1`（第三方兼容端点），不接受任意来源。两者都只追加
  一次 `/responses`。
- 解析 HTTP 2xx 且 `status=completed` 的 Responses envelope：恰好一个 assistant
  message 的唯一非空 `output_text`；外层 `reasoning` metadata 可忽略。拒绝拒答、
  截断、多消息/多文本、重复 JSON 键、非有限数、越界整数与模型不符。

它不访问网络、不读取密钥，也不做平台语义、证据、时间轴或完整 Schema 校验；
调用方仍须按 `docs/ai-annotation-qc-design.md` §7 做后续校验。异常只携带固定的
错误码与安全文案，不包含模型响应正文、凭据、原始头或证据内容。
"""

from __future__ import annotations

import base64
import json
import math
import re
from collections.abc import Mapping, Sequence
from dataclasses import dataclass
from typing import Any, Dict, List, Optional, Union
from urllib.parse import urlsplit

# 外部配置里的协议字面量；每个 Profile revision 固定一种，不探测、不切换。
k_protocol = "openai_response"
# 输出约束模式：json_schema 使用结构化格式；prompt_json 只把 Schema 放进指令。
k_output_mode_json_schema = "json_schema"
k_output_mode_prompt_json = "prompt_json"
k_supported_output_modes = frozenset({
    k_output_mode_json_schema,
    k_output_mode_prompt_json,
})
# 显式推理等级；调用方只在配置显式 opt-in 时发送，绝不自动选择或回退。
k_reasoning_efforts = frozenset({"none", "low", "medium", "high"})
# 默认只允许官方 HTTPS 根；替代端点必须走显式可信绑定，不自动补 /v1。
k_default_base_url = "https://api.openai.com/v1"
# 部署显式批准的唯一第三方兼容 Responses 根；不是默认值，也不是任意来源。
k_approved_r4codes_base_url = "https://api.r4.codes/v1"
k_responses_suffix = "/responses"

# 与设计规格一致的首版硬上限。
k_max_payload_bytes = 32 * 1024 * 1024
k_max_response_bytes = 2 * 1024 * 1024
k_max_images = 128
# V1 只发送一段窗口上下文文本 + 最多 128 张图；再留一个文本片段的余量。
k_max_parts = k_max_images + 1
k_max_output_tokens = 32768
k_max_instructions_chars = 16384
k_max_model_chars = 128
k_max_safe_integer = 9007199254740991

_k_jpeg_data_url_prefix = "data:image/jpeg;base64,"
_k_schema_name_pattern = re.compile(r"[A-Za-z0-9_-]{1,64}")

# 结构化错误码；调用方按 code 分支，不解析文案。
k_err_invalid_base_url = "invalid_base_url"
k_err_invalid_request = "invalid_request"
k_err_capacity_exceeded = "ai_capacity_exceeded"
k_err_http_status = "response_http_status"
k_err_invalid_json = "response_invalid_json"
k_err_duplicate_key = "response_duplicate_key"
k_err_nonfinite = "response_nonfinite"
k_err_integer_range = "response_integer_out_of_range"
k_err_invalid_unicode = "response_invalid_unicode"
k_err_invalid_envelope = "response_invalid_envelope"
k_err_not_completed = "response_not_completed"
k_err_incomplete = "response_incomplete"
k_err_refused = "response_refused"
k_err_unsupported_output = "response_unsupported_output"
k_err_missing_output = "response_missing_output"
k_err_multiple_texts = "response_multiple_texts"
k_err_model_mismatch = "response_model_mismatch"
k_err_not_object = "response_not_object"
k_err_invalid_usage = "response_invalid_usage"


class ResponsesProtocolError(Exception):
    """纯协议层错误：固定 code + 安全文案，不泄露模型响应内容。

    Attributes:
        code: 稳定错误码，调用方据此分支。
        message: 固定安全文案；不含 provider 正文、密钥、请求头或证据。
        http_status: 相关 HTTP 状态（仅 HTTP 状态类错误有值），否则为 None。
    """

    def __init__(self, code: str, message: str,
                 http_status: Optional[int] = None) -> None:
        self.code = code
        self.message = message
        self.http_status = http_status
        super().__init__(f"{code}: {message}")


@dataclass(frozen=True)
class InputText:
    """一个按顺序发送的 `input_text` 片段。"""

    text: str


@dataclass(frozen=True)
class InputImage:
    """一个内联 JPEG 片段；只在请求内编码为 data URL，不接受远程 URL。"""

    jpeg_bytes: bytes


@dataclass(frozen=True)
class ResponsesResult:
    """已完成 Responses envelope 的有限解析结果。

    Attributes:
        output: `output_text` 解析出的单个 JSON 对象；未做平台语义校验。
        model: 响应实际声明的模型字符串。
        response_id: 响应 id；缺失时为 None。
        usage: 仅 `input_tokens/output_tokens/total_tokens` 的有限子集；缺失值为 None，
            整个 usage 缺失时为 None（不填 0）。
    """

    output: Dict[str, Any]
    model: str
    response_id: Optional[str]
    usage: Optional[Dict[str, Optional[int]]]


@dataclass(frozen=True)
class ApprovedEndpoint:
    """An explicitly trusted, exact HTTPS Responses endpoint binding.

    Attributes:
        base_url: Canonical root ending in `/v1`; the only source of Host/SNI.
        host: Exact canonical DNS name for TLS SNI/certificate and Host header.
        port: Canonical HTTPS port (443).
        binding: Stable logical binding id for endpoint-specific key/config.
    """

    base_url: str
    host: str
    port: int
    binding: str


# 默认绑定仍是官方 OpenAI；r4.codes 只能经由显式 approved_base_url 选择。
k_official_endpoint = ApprovedEndpoint(
    k_default_base_url, "api.openai.com", 443, "official-openai")
k_r4codes_endpoint = ApprovedEndpoint(
    k_approved_r4codes_base_url, "api.r4.codes", 443, "r4codes")


def _fail(code: str, message: str,
          http_status: Optional[int] = None) -> "ResponsesProtocolError":
    """构造统一错误；始终由调用处 `raise ... from None` 抛出。"""
    return ResponsesProtocolError(code, message, http_status)


# ---------------------------------------------------------------------------
# base_url 规范化
# ---------------------------------------------------------------------------

def normalize_base_url(raw: Optional[str] = None) -> str:
    """把首版 base_url 规范化为唯一官方根。

    Args:
        raw: 配置里的根地址；None 使用默认官方根。

    Returns:
        `https://api.openai.com/v1`。

    Raises:
        ResponsesProtocolError: 非 HTTPS、非官方主机、凭据/查询/片段、非 `/v1`
            路径或非 443 端口等无法无歧义归一化的输入。

    Note:
        只接受 `https://api.openai.com/v1` 与等价写法（主机大小写、可选末尾 `/`、
        可选显式 `:443`）。不把 `/` 或其它路径自动改写为 `/v1`，也不接受已含
        `/responses` 的地址，避免追加第二次后缀。替代可信端点不接受此入口，
        必须显式调用 `resolve_approved_endpoint()` / `build_responses_url(
        approved_base_url=...)`。
    """
    if raw is None:
        return k_default_base_url
    if not isinstance(raw, str):
        raise _fail(k_err_invalid_base_url, "base URL must be a string")
    if not raw:
        raise _fail(k_err_invalid_base_url, "base URL must not be empty")
    if raw != raw.strip():
        raise _fail(k_err_invalid_base_url, "base URL must not have surrounding whitespace")
    if any(ch.isspace() or ord(ch) < 0x20 for ch in raw):
        raise _fail(k_err_invalid_base_url, "base URL must not contain whitespace or controls")
    # 显式空 query/fragment 也应拒绝：它们同样不是官方根。
    if "?" in raw or "#" in raw:
        raise _fail(k_err_invalid_base_url, "base URL must not contain query or fragment")
    try:
        split = urlsplit(raw)
        n_port = split.port
    except ValueError:
        raise _fail(k_err_invalid_base_url, "base URL is not parseable") from None
    if split.scheme.lower() != "https":
        raise _fail(k_err_invalid_base_url, "base URL must use HTTPS")
    if "@" in split.netloc or split.username is not None or split.password is not None:
        raise _fail(k_err_invalid_base_url, "base URL must not contain credentials")
    if split.hostname is None:
        raise _fail(k_err_invalid_base_url, "base URL must contain a host")
    if split.hostname.lower() != "api.openai.com":
        raise _fail(k_err_invalid_base_url, "base URL host is not the approved official host")
    if split.netloc.endswith(":"):
        raise _fail(k_err_invalid_base_url, "base URL has an empty port")
    if n_port not in (None, 443):
        raise _fail(k_err_invalid_base_url, "base URL port must be 443 or omitted")
    if split.path not in ("/v1", "/v1/"):
        raise _fail(k_err_invalid_base_url, "base URL path must be /v1")
    return k_default_base_url


def resolve_approved_endpoint(
    approved_base_url: Optional[str] = None,
) -> ApprovedEndpoint:
    """Resolve an explicit trusted endpoint binding by exact canonical URL.

    Args:
        approved_base_url: None selects the official OpenAI default. Only the
            exact canonical roots `https://api.openai.com/v1` and
            `https://api.r4.codes/v1` are trusted; no trailing slash, port,
            userinfo, path, query, or fragment variants are accepted.

    Returns:
        The matching `ApprovedEndpoint` binding.

    Raises:
        ResponsesProtocolError: The value is not one of the exact trusted roots.
    """
    if approved_base_url is None:
        return k_official_endpoint
    if type(approved_base_url) is not str:
        raise _fail(k_err_invalid_base_url,
                    "approved base URL must be a string")
    if approved_base_url == k_default_base_url:
        return k_official_endpoint
    if approved_base_url == k_approved_r4codes_base_url:
        return k_r4codes_endpoint
    raise _fail(k_err_invalid_base_url,
                "approved base URL is not a trusted canonical endpoint")


def build_responses_url(base_url: Optional[str] = None, *,
                        approved_base_url: Optional[str] = None) -> str:
    """返回 Responses 调用 URL，后缀只追加一次。

    Args:
        base_url: 官方根或其等价写法；None 使用默认官方根。不能与
            `approved_base_url` 同时设置。
        approved_base_url: 显式可信绑定；None 使用官方默认。当前只接受精确
            `https://api.openai.com/v1` 或 `https://api.r4.codes/v1`。

    Returns:
        对应端点根后追加一次 `/responses` 的 URL。

    Raises:
        ResponsesProtocolError: 两个 base_url 同时设置，或 approved 值不是
            精确可信根。
    """
    if approved_base_url is not None:
        if base_url is not None:
            raise _fail(k_err_invalid_base_url,
                        "base URL and approved base URL must not both be set")
        return (resolve_approved_endpoint(approved_base_url).base_url
                + k_responses_suffix)
    return normalize_base_url(base_url) + k_responses_suffix


# ---------------------------------------------------------------------------
# 请求构造
# ---------------------------------------------------------------------------

def _require_str(str_name: str, str_value: Any, n_max: int) -> str:
    """校验非空、长度受限且可编码为 UTF-8 的字符串。"""
    if not isinstance(str_value, str) or not str_value.strip():
        raise _fail(k_err_invalid_request, f"{str_name} must be a non-empty string")
    if len(str_value) > n_max:
        raise _fail(k_err_invalid_request, f"{str_name} exceeds its limit")
    try:
        str_value.encode("utf-8")
    except UnicodeEncodeError:
        raise _fail(k_err_invalid_request, f"{str_name} is not valid UTF-8") from None
    return str_value


def _require_bounded_int(str_name: str, value: Any, n_min: int, n_max: int) -> int:
    """校验范围内的整数；bool 不算整数。"""
    if isinstance(value, bool) or not isinstance(value, int):
        raise _fail(k_err_invalid_request, f"{str_name} must be an integer")
    if not n_min <= value <= n_max:
        raise _fail(k_err_invalid_request, f"{str_name} is out of range")
    return value


def _require_reasoning_effort(value: Any) -> Optional[str]:
    """校验可选 reasoning_effort：None 不发送，否则只接受授权枚举。"""
    if value is None:
        return None
    if not isinstance(value, str) or value not in k_reasoning_efforts:
        raise _fail(k_err_invalid_request, "reasoning_effort is not supported")
    return value


def _require_temperature(value: Any) -> Optional[float]:
    """校验可选 temperature：0..2 的有限数，None 表示不发送。"""
    if value is None:
        return None
    if isinstance(value, bool):
        raise _fail(k_err_invalid_request, "temperature must be a number or null")
    if isinstance(value, int):
        # 先做整数范围判断：超大 int 转 float 会抛 OverflowError，不能逃逸。
        if not 0 <= value <= 2:
            raise _fail(k_err_invalid_request, "temperature is out of range")
        return value
    if isinstance(value, float):
        if not math.isfinite(value) or not 0.0 <= value <= 2.0:
            raise _fail(k_err_invalid_request, "temperature is out of range")
        return value
    raise _fail(k_err_invalid_request, "temperature must be a number or null")


def build_responses_request(
    *,
    model: str,
    instructions: str,
    parts: Sequence[Union[InputText, InputImage]],
    json_schema: Mapping[str, Any],
    schema_name: str,
    max_output_tokens: int = 4096,
    temperature: Optional[float] = None,
    reasoning_effort: Optional[str] = None,
    max_payload_bytes: int = k_max_payload_bytes,
    max_images: int = k_max_images,
    output_mode: str = k_output_mode_json_schema,
) -> bytes:
    """构造有界的严格 JSON Schema Responses 请求体。

    Args:
        model: 显式模型 ID；拒绝 `latest`，长度 1..128。
        instructions: 系统指令；长度 1..16384 字符。
        parts: 按发送顺序排列的文本/内联 JPEG 片段。
        json_schema: 单个对象 JSON Schema；本函数不校验其语义。
        schema_name: `text.format.name`，1..64 个 `[A-Za-z0-9_-]`。
        max_output_tokens: 1..32768。
        temperature: None 不发送；否则 0..2 的有限数。
        reasoning_effort: None 不发送；显式 opt-in 时只接受
            `none`/`low`/`medium`/`high`，映射为 `reasoning.effort`。
        max_payload_bytes: 最终 UTF-8 JSON 字节上限；只能向下调到 32 MiB 以内。
        max_images: 单请求内联图像数上限；只能向下调到 128 以内。

    Returns:
        紧凑 UTF-8 JSON 请求体字节；不含 Authorization 或平台会话。

    Raises:
        ResponsesProtocolError: 请求参数非法或编码后超过上限（`ai_capacity_exceeded`）。
    """
    _require_str("model", model, k_max_model_chars)
    if "latest" in model.strip().lower().split("-"):
        raise _fail(k_err_invalid_request, "model must be an explicit non-latest ID")
    _require_str("instructions", instructions, k_max_instructions_chars)
    if not isinstance(json_schema, Mapping):
        raise _fail(k_err_invalid_request, "json_schema must be an object")
    if not isinstance(schema_name, str) or not _k_schema_name_pattern.fullmatch(schema_name):
        raise _fail(k_err_invalid_request, "schema_name is invalid")
    if type(output_mode) is not str or output_mode not in k_supported_output_modes:
        raise _fail(k_err_invalid_request, "output_mode is not supported")
    n_output_tokens = _require_bounded_int(
        "max_output_tokens", max_output_tokens, 1, k_max_output_tokens)
    _require_temperature(temperature)
    str_reasoning_effort = _require_reasoning_effort(reasoning_effort)
    # 覆盖参数只能向下调；不允许把声明的 32 MiB 硬顶放大。
    n_payload_limit = _require_bounded_int(
        "max_payload_bytes", max_payload_bytes, 1, k_max_payload_bytes)
    n_image_limit = _require_bounded_int("max_images", max_images, 1, k_max_images)

    # 先界定片段数；要求有长度的 Sequence，避免先物化无界输入。
    try:
        n_declared = len(parts)
    except TypeError:
        raise _fail(k_err_invalid_request, "parts must be a sized sequence") from None
    if n_declared > k_max_parts:
        raise _fail(k_err_capacity_exceeded, "too many input parts")
    try:
        seq_parts = tuple(parts)
    except TypeError:
        raise _fail(k_err_invalid_request, "parts must be iterable") from None
    if not seq_parts:
        raise _fail(k_err_invalid_request, "parts must not be empty")
    if len(seq_parts) > k_max_parts:
        raise _fail(k_err_capacity_exceeded, "too many input parts")

    # 预检阶段只计算预算，不生成 base64：图片一旦累计超额，后续不再编码。
    n_images = 0
    n_estimated_bytes = 0
    for part in seq_parts:
        if isinstance(part, InputText):
            _require_str("input text", part.text, k_max_payload_bytes)
            n_estimated_bytes += len(part.text.encode("utf-8"))
        elif isinstance(part, InputImage):
            n_images += 1
            if n_images > n_image_limit:
                raise _fail(k_err_capacity_exceeded, "too many inline images")
            if not isinstance(part.jpeg_bytes, (bytes, bytearray, memoryview)):
                raise _fail(k_err_invalid_request, "inline image must be bytes")
            mv_jpeg = memoryview(part.jpeg_bytes)
            n_jpeg_bytes = mv_jpeg.nbytes
            if n_jpeg_bytes < 2 or bytes(mv_jpeg[:2]) != b"\xff\xd8":
                raise _fail(k_err_invalid_request, "inline image must be JPEG bytes")
            n_estimated_bytes += len(_k_jpeg_data_url_prefix) + \
                4 * ((n_jpeg_bytes + 2) // 3)
        else:
            raise _fail(k_err_invalid_request, "unsupported input part type")
        # 只做下界预算；最终仍按完整 JSON 编码后的真实字节复核。
        if n_estimated_bytes > n_payload_limit:
            raise _fail(k_err_capacity_exceeded, "encoded request exceeds payload limit")

    lst_content: List[Dict[str, Any]] = []
    for part in seq_parts:
        if isinstance(part, InputText):
            lst_content.append({"type": "input_text", "text": part.text})
        else:
            try:
                str_b64 = base64.b64encode(memoryview(part.jpeg_bytes)).decode("ascii")
            except (TypeError, BufferError):
                raise _fail(k_err_invalid_request,
                            "inline image is not a contiguous byte buffer") from None
            lst_content.append({
                "type": "input_image",
                "image_url": _k_jpeg_data_url_prefix + str_b64,
                "detail": "low",
            })

    js_payload: Dict[str, Any] = {
        "model": model,
        "stream": False,
        "store": False,
        "instructions": instructions,
        "input": [{"role": "user", "content": lst_content}],
        "max_output_tokens": n_output_tokens,
    }
    if output_mode == k_output_mode_json_schema:
        js_payload["text"] = {
            "format": {
                "type": "json_schema",
                "name": schema_name,
                "strict": True,
                "schema": json_schema,
            }
        }
    if temperature is not None:
        js_payload["temperature"] = temperature
    if str_reasoning_effort is not None:
        js_payload["reasoning"] = {"effort": str_reasoning_effort}

    try:
        b_body = json.dumps(
            js_payload, ensure_ascii=False, separators=(",", ":"),
            allow_nan=False,
        ).encode("utf-8")
    except (TypeError, ValueError, UnicodeEncodeError, RecursionError):
        raise _fail(k_err_invalid_request, "request is not finite JSON") from None
    if len(b_body) > n_payload_limit:
        raise _fail(k_err_capacity_exceeded, "encoded request exceeds payload limit")
    return b_body


# ---------------------------------------------------------------------------
# 响应解析
# ---------------------------------------------------------------------------

class _DuplicateKey(Exception):
    """内部：JSON 对象出现重复键。"""


class _NonFinite(Exception):
    """内部：JSON 常量或浮点值非有限。"""


class _IntegerRange(Exception):
    """内部：整数超出安全范围。"""


class _InvalidUnicode(Exception):
    """内部：字符串含非法 Unicode（孤立代理项）。"""


def _reject_constant(_str_value: str) -> Any:
    """拒绝 NaN/Infinity/-Infinity 常量。"""
    raise _NonFinite()


def _pairs_hook(pairs: List[Any]) -> Dict[str, Any]:
    """构造对象时拒绝重复键。"""
    js_out: Dict[str, Any] = {}
    for str_key, value in pairs:
        if str_key in js_out:
            raise _DuplicateKey()
        js_out[str_key] = value
    return js_out


def _validate_json_value(value: Any) -> None:
    """递归拒绝非有限数、超安全整数和非法 Unicode。"""
    if isinstance(value, str):
        try:
            value.encode("utf-8")
        except UnicodeEncodeError:
            raise _InvalidUnicode() from None
        return
    if value is None or isinstance(value, bool):
        return
    if isinstance(value, int):
        if abs(value) > k_max_safe_integer:
            raise _IntegerRange()
        return
    if isinstance(value, float):
        if not math.isfinite(value):
            raise _NonFinite()
        return
    if isinstance(value, list):
        for item in value:
            _validate_json_value(item)
        return
    if isinstance(value, dict):
        for item_key, item_value in value.items():
            _validate_json_value(item_key)
            _validate_json_value(item_value)
        return
    raise _InvalidUnicode()


def _load_strict_json(str_text: str) -> Any:
    """解析单个 JSON 文档并执行严格的有限性/重复键检查。

    Raises:
        ResponsesProtocolError: 语法错误、重复键、非有限数、越界整数或非法 Unicode。
    """
    try:
        value = json.loads(
            str_text,
            object_pairs_hook=_pairs_hook,
            parse_constant=_reject_constant,
        )
    except _DuplicateKey:
        raise _fail(k_err_duplicate_key, "response JSON contains duplicate keys") from None
    except _NonFinite:
        raise _fail(k_err_nonfinite, "response JSON contains a non-finite number") from None
    except (ValueError, TypeError, RecursionError):
        raise _fail(k_err_invalid_json, "response is not a single valid JSON document") from None
    try:
        _validate_json_value(value)
    except _NonFinite:
        raise _fail(k_err_nonfinite, "response JSON contains a non-finite number") from None
    except _IntegerRange:
        raise _fail(k_err_integer_range, "response JSON contains an unsafe integer") from None
    except _InvalidUnicode:
        raise _fail(k_err_invalid_unicode, "response JSON contains invalid Unicode") from None
    except RecursionError:
        raise _fail(k_err_invalid_json, "response JSON is too deeply nested") from None
    return value


def _parse_usage(js_usage: Any) -> Optional[Dict[str, Optional[int]]]:
    """只保留三项 token 计数；缺失为 None，不推算、不填 0。"""
    if js_usage is None:
        return None
    if not isinstance(js_usage, dict):
        raise _fail(k_err_invalid_usage, "response usage is not an object")
    js_out: Dict[str, Optional[int]] = {}
    for str_key in ("input_tokens", "output_tokens", "total_tokens"):
        value = js_usage.get(str_key)
        if value is None:
            js_out[str_key] = None
        elif isinstance(value, bool) or not isinstance(value, int) or value < 0:
            raise _fail(k_err_invalid_usage, "response usage count is invalid")
        else:
            js_out[str_key] = value
    return js_out


def _extract_output_text(js_envelope: Dict[str, Any], *,
                         allow_missing_message_status: bool = False) -> str:
    """从 output 中提取唯一 assistant message 的唯一非空 `output_text`。

    规则按官方 runtime wire：`reasoning` item 可出现在外层并被忽略；其它 item 类型
    视为不支持。每条消息的 `status` 必须为 `completed`；仅已批准的 r4.codes
    允许缺键（不接受显式 null），调用方此前仍须检查顶层完成状态。拒答在任何位置优先拒绝；空 `output_text`
    也占用一个 text part 名额，因此多消息或同消息多文本（即使为空）都不通过。
    """
    js_output = js_envelope.get("output")
    if not isinstance(js_output, list):
        raise _fail(k_err_invalid_envelope, "response output is not a list")

    lst_messages: List[Dict[str, Any]] = []
    b_refused = False
    b_unsupported = False
    b_invalid = False
    b_incomplete = False
    b_not_completed = False
    for js_item in js_output:
        if not isinstance(js_item, dict):
            b_invalid = True
            continue
        str_type = js_item.get("type")
        if str_type == "reasoning":
            # 官方推理模型的 reasoning metadata 在外层；不是候选文本或工具输出。
            continue
        if str_type != "message":
            b_unsupported = True
            continue
        if js_item.get("role") != "assistant":
            b_invalid = True
            continue
        str_message_status = js_item.get(
            "status", "completed" if allow_missing_message_status else None)
        if not isinstance(str_message_status, str):
            b_invalid = True
        elif str_message_status == "incomplete":
            b_incomplete = True
        elif str_message_status != "completed":
            b_not_completed = True
        js_content = js_item.get("content")
        if not isinstance(js_content, list):
            b_invalid = True
            continue
        lst_messages.append(js_item)
        for js_part in js_content:
            if not isinstance(js_part, dict):
                b_invalid = True
                continue
            str_part_type = js_part.get("type")
            if str_part_type == "refusal":
                b_refused = True
            elif str_part_type != "output_text":
                b_unsupported = True
            elif not isinstance(js_part.get("text"), str):
                b_invalid = True

    if b_refused:
        raise _fail(k_err_refused, "response contains a refusal")
    if b_unsupported:
        raise _fail(k_err_unsupported_output, "response contains unsupported output")
    if b_invalid:
        raise _fail(k_err_invalid_envelope, "response output structure is invalid")
    if b_incomplete:
        raise _fail(k_err_incomplete, "response message is incomplete")
    if b_not_completed:
        raise _fail(k_err_not_completed, "response message is not completed")

    if not lst_messages:
        raise _fail(k_err_missing_output, "response has no assistant message")
    if len(lst_messages) > 1:
        raise _fail(k_err_multiple_texts,
                    "response has multiple assistant messages")
    # 这里已校验每个 output_text 都有字符串 text；空串仍计入 part 数量。
    lst_texts = [js_part["text"] for js_part in lst_messages[0]["content"]
                 if js_part.get("type") == "output_text"]
    if not lst_texts:
        raise _fail(k_err_missing_output, "response has no assistant output text")
    if len(lst_texts) > 1:
        raise _fail(k_err_multiple_texts,
                    "response has multiple assistant output texts")
    if not lst_texts[0].strip():
        raise _fail(k_err_missing_output, "response has empty assistant output text")
    return lst_texts[0]


def parse_responses_response(
    raw_body: Union[bytes, bytearray, memoryview],
    *,
    http_status: int = 200,
    expected_model: Optional[str] = None,
    max_response_bytes: int = k_max_response_bytes,
    endpoint: Optional[ApprovedEndpoint] = None,
) -> ResponsesResult:
    """解析已完成 Responses envelope 的唯一 JSON 对象。

    Args:
        raw_body: 原始 HTTP 响应字节；不裁剪、不修复。
        http_status: 实际 HTTP 状态；非 2xx 直接返回 `response_http_status`。
        expected_model: 非 None 时要求响应 model 精确匹配。
        max_response_bytes: 原始响应字节上限；只能向下调到 2 MiB 以内。
        endpoint: 由实际传输绑定的已批准端点；默认保持官方严格解析。

    Returns:
        `ResponsesResult`；`output` 只做通用 JSON 解析，不代表平台语义校验通过。

    Raises:
        ResponsesProtocolError: HTTP 状态、大小、语法、重复键、非有限数、拒答、
            截断、缺失/多个文本、模型不符等。
    """
    if endpoint is not None and endpoint is not k_official_endpoint and endpoint is not k_r4codes_endpoint:
        raise _fail(k_err_invalid_base_url, "response endpoint is not approved")
    if isinstance(http_status, bool) or not isinstance(http_status, int):
        raise _fail(k_err_invalid_request, "http_status must be an integer")
    if not 200 <= http_status <= 299:
        raise _fail(k_err_http_status,
                    "response HTTP status is not successful", http_status)
    n_limit = _require_bounded_int(
        "max_response_bytes", max_response_bytes, 1, k_max_response_bytes)
    if not isinstance(raw_body, (bytes, bytearray, memoryview)):
        raise _fail(k_err_invalid_request, "response body must be bytes")
    # 先按 bytes-like 的逻辑长度判断，再复制，避免超大输入先分配一份副本。
    n_raw_size = memoryview(raw_body).nbytes
    if n_raw_size > n_limit:
        raise _fail(k_err_capacity_exceeded, "response exceeds byte limit")
    b_raw = bytes(raw_body)
    try:
        str_body = b_raw.decode("utf-8")
    except UnicodeDecodeError:
        raise _fail(k_err_invalid_unicode, "response is not valid UTF-8") from None

    js_envelope = _load_strict_json(str_body)
    if not isinstance(js_envelope, dict):
        raise _fail(k_err_invalid_envelope, "response envelope is not an object")
    if js_envelope.get("object") != "response":
        raise _fail(k_err_invalid_envelope, "response object marker is missing or invalid")

    str_status = js_envelope.get("status")
    if not isinstance(str_status, str):
        raise _fail(k_err_invalid_envelope, "response status is missing or invalid")
    js_incomplete = js_envelope.get("incomplete_details")
    if js_incomplete is not None and not isinstance(js_incomplete, dict):
        raise _fail(k_err_invalid_envelope, "response incomplete_details is invalid")
    if str_status == "incomplete" or js_incomplete is not None:
        raise _fail(k_err_incomplete, "response is incomplete")
    if str_status != "completed":
        raise _fail(k_err_not_completed, "response is not completed")
    if js_envelope.get("error") is not None:
        raise _fail(k_err_invalid_envelope, "completed response contains an error")

    str_model = js_envelope.get("model")
    if not isinstance(str_model, str) or not str_model.strip():
        raise _fail(k_err_invalid_envelope, "response model is missing or invalid")
    if expected_model is not None:
        if not isinstance(expected_model, str) or not expected_model:
            raise _fail(k_err_invalid_request, "expected_model must be a non-empty string")
        if str_model != expected_model:
            raise _fail(k_err_model_mismatch, "response model does not match expected model")

    str_response_id: Optional[str] = None
    js_id = js_envelope.get("id")
    if js_id is not None:
        if not isinstance(js_id, str) or not js_id:
            raise _fail(k_err_invalid_envelope, "response id is invalid")
        str_response_id = js_id

    str_output_text = _extract_output_text(
        js_envelope, allow_missing_message_status=endpoint is k_r4codes_endpoint)
    js_output = _load_strict_json(str_output_text)
    if not isinstance(js_output, dict):
        raise _fail(k_err_not_object, "assistant output is not a JSON object")

    js_usage = _parse_usage(js_envelope.get("usage"))
    return ResponsesResult(
        output=js_output,
        model=str_model,
        response_id=str_response_id,
        usage=js_usage,
    )


__all__ = [
    "ApprovedEndpoint",
    "InputImage",
    "InputText",
    "ResponsesProtocolError",
    "ResponsesResult",
    "build_responses_request",
    "build_responses_url",
    "k_approved_r4codes_base_url",
    "k_default_base_url",
    "k_err_capacity_exceeded",
    "k_err_duplicate_key",
    "k_err_http_status",
    "k_err_incomplete",
    "k_err_integer_range",
    "k_err_invalid_base_url",
    "k_err_invalid_envelope",
    "k_err_invalid_json",
    "k_err_invalid_request",
    "k_err_invalid_unicode",
    "k_err_invalid_usage",
    "k_err_missing_output",
    "k_err_model_mismatch",
    "k_err_multiple_texts",
    "k_err_nonfinite",
    "k_err_not_completed",
    "k_err_not_object",
    "k_err_refused",
    "k_err_unsupported_output",
    "k_max_images",
    "k_max_parts",
    "k_max_payload_bytes",
    "k_max_response_bytes",
    "k_output_mode_json_schema",
    "k_output_mode_prompt_json",
    "k_supported_output_modes",
    "k_official_endpoint",
    "k_protocol",
    "k_r4codes_endpoint",
    "k_responses_suffix",
    "normalize_base_url",
    "parse_responses_response",
    "resolve_approved_endpoint",
]
