"""异常层次与服务端错误映射。

- 服务端统一返回 ``{"error": {"code", "message", "request_id"}}``；调用方按稳定 ``code``
  与 HTTP 状态决定处理方式。
- 自动重试只覆盖网络错误与 429/502/503/504；其余状态须先读取当前对象状态再决定业务
  动作，盲目重试会掩盖冲突或放大错误。
- 409 assembly_in_progress 是例外：装配进行中允许自动重试，但带截止时间（见
  k_assembly_retry_deadline_seconds）。
- 503 node_not_member 是反向例外：状态落在可重试区间，但被移除的节点不会自愈，映射
  为终态异常 SpNodeNotMemberError，不消耗重试预算。
- 410 是终态；401 交给会话刷新。
"""

from __future__ import annotations

from typing import Any, Optional
from urllib.parse import urlsplit

# 允许自动重试的状态集合。401/403/409/410/413/416/422/507 明确不在其中。
k_retryable_statuses = frozenset({429, 502, 503, 504})


class SpError(Exception):
    """SDK 错误基类：携带服务端 code、HTTP 状态与 request_id。"""

    def __init__(
        self,
        str_message: str,
        opt_code: Optional[str] = None,
        opt_status: Optional[int] = None,
        opt_request_id: Optional[str] = None,
        opt_payload: Optional[Any] = None,
    ) -> None:
        super().__init__(str_message)
        self.str_message = str_message
        self.opt_code = opt_code
        self.opt_status = opt_status
        self.opt_request_id = opt_request_id
        self.opt_payload = opt_payload
        # 是否允许自动重试；由具体子类按状态与错误种类决定。
        self.b_retryable = False
        # 可重试状态的截止时间（秒）：非 None 时重试策略在累计耗时达到它后停止。
        # 只有 409 assembly_in_progress 设置（装配进行中必须有期限地退避）。
        self.opt_retry_deadline_seconds: Optional[float] = None
        # 服务端 Retry-After 解析出的秒数，重试时优先遵守。
        self.opt_retry_after: Optional[float] = None

    def to_dict(self) -> dict:
        return {
            "message": self.str_message,
            "code": self.opt_code,
            "status": self.opt_status,
            "request_id": self.opt_request_id,
        }

    def __str__(self) -> str:
        v_bits = [f"{type(self).__name__}: {self.str_message}"]
        if self.opt_code is not None:
            v_bits.append(f"code={self.opt_code}")
        if self.opt_status is not None:
            v_bits.append(f"status={self.opt_status}")
        if self.opt_request_id is not None:
            v_bits.append(f"request_id={self.opt_request_id}")
        return " ".join(v_bits)


class SpTransportError(SpError):
    """网络层错误（连接失败、超时、传输中断）；可重试。"""

    def __init__(self, str_message: str, opt_cause: Optional[BaseException] = None) -> None:
        super().__init__(str_message)
        self.opt_cause = opt_cause
        self.b_retryable = True


class SpApiError(SpError):
    """服务端返回了结构化错误响应。"""

    def __init__(
        self,
        str_message: str,
        opt_code: Optional[str] = None,
        opt_status: Optional[int] = None,
        opt_request_id: Optional[str] = None,
        opt_payload: Optional[Any] = None,
    ) -> None:
        super().__init__(str_message, opt_code=opt_code, opt_status=opt_status, opt_request_id=opt_request_id, opt_payload=opt_payload)
        self.b_retryable = opt_status in k_retryable_statuses


class SpInvalidRequestError(SpApiError):
    """400：请求不合法（invalid_request / invalid_path）。"""


class SpAuthError(SpApiError):
    """401/403：凭据或权限问题，不自动重试。"""


class SpSessionExpiredError(SpAuthError):
    """401 session_expired：程序会话已过期，需重新登录。"""


class SpProjectForbiddenError(SpAuthError):
    """403 project_required：会话没有当前项目，或该项目已无授权。

    404 not_found（项目不存在或无权访问）由 SpNotFoundError 映射，不用本类。
    """


class SpLegacyTokenDisabledError(SpAuthError):
    """401 legacy_token_disabled：切换完成后旧项目 Token 不再可用。"""


class SpNotFoundError(SpApiError):
    """404：对象不存在或不属于当前项目。"""


class SpConflictError(SpApiError):
    """409：分片、版本或幂等键冲突，以及非法状态。"""


# 装配进行中的重试截止时间，默认 30 秒。装配是服务端的长操作，短退避重试合理；没有期限
# 会让客户端在一个收不尾的会话上无限重试。
k_assembly_retry_deadline_seconds = 30.0


class SpAssemblyInProgressError(SpConflictError):
    """409 assembly_in_progress：装配进行中，按带截止时间的退避重试。

    - 只有这一个 409 允许自动重试；其它 409 是业务冲突，重试只会重复失败。
    - 410 upload_expired 是终态；401 交给会话刷新。
    """

    def __init__(self, *args: Any, **kwargs: Any) -> None:
        super().__init__(*args, **kwargs)
        self.b_retryable = True
        self.opt_retry_deadline_seconds: Optional[float] = k_assembly_retry_deadline_seconds


class SpGoneError(SpApiError):
    """410：对象已过期或删除。

    Note:
        upload_expired、version_deleted、blob_deleted 都是终态，原对象不可恢复写入。
    """


class SpRequestTooLargeError(SpApiError):
    """413：请求体超限。"""


class SpRangeNotSatisfiableError(SpApiError):
    """416：Range 不可满足；附 Content-Range: bytes */<size>。"""

    def __init__(self, *args: Any, **kwargs: Any) -> None:
        super().__init__(*args, **kwargs)
        self.opt_content_range: Optional[str] = None


class SpChecksumMismatchError(SpApiError):
    """422 checksum_mismatch：分片或整文件 hash 不匹配。"""


class SpInvalidManifestError(SpApiError):
    """422 invalid_manifest：清单结构、路径或引用不合法。"""


class SpConcurrencyLimitError(SpApiError):
    """429 concurrency_limit：按 Retry-After 退避后重试。"""


class SpServerError(SpApiError):
    """500 internal_error：不可重试，需要人工定位。"""


class SpUnavailableError(SpApiError):
    """502/503/504：数据库、存储或队列暂时不可用，有界重试。"""


class SpNodeNotMemberError(SpApiError):
    """503 node_not_member：本节点已被移出集群成员，不再接受该请求。

    - 终态，见 docs/api.md 的「被移除节点（503 node_not_member）」：节点不会自愈，
      重试恒得到同一答复，只消耗重试预算并放大超时。
    - 因此不并入可重试的 SpUnavailableError：调用方应停止重试，把节点交给运维重新
      加入集群或下线摘流量。
    - 被移除节点的 liveness 仍 200（供诊断），readiness 不就绪，与此处分类无关。
    """

    def __init__(self, *args: Any, **kwargs: Any) -> None:
        super().__init__(*args, **kwargs)
        # 状态是 503，但该业务码把结果钉成终态：显式覆盖基类按状态给出的可重试判定。
        self.b_retryable = False
        # 服务端 message 只用于定位，不承担契约（引擎各方法措辞不同）；终态与交运维的
        # 可读提示由 SDK 补齐，保证任何服务端措辞下都能直接展示。
        if "移出集群" not in self.str_message:
            self.str_message = (
                f"{self.str_message}（本节点已被移出集群成员：终态，重试无意义，需运维处理）")


class SpInsufficientStorageError(SpApiError):
    """507 insufficient_storage：等待容量恢复，不自动重试。"""


class SpRedirectError(SpError):
    """拒绝跟随重定向（默认禁止跨主机，避免把项目令牌转发出去）。"""


# ---------------------------------------------------------------------------
# 本地错误：不来自服务端，而是客户端自身的校验或状态问题。
# ---------------------------------------------------------------------------


class SpLocalError(SpError):
    """本地错误基类。"""


class SpLocalPathError(SpLocalError):
    """本地路径或 Manifest 路径不安全。"""


class SpLocalFileChangedError(SpLocalError):
    """上传过程中源文件属性变化，结果不可信。"""


class SpLocalChecksumError(SpLocalError):
    """本地校验（长度或 SHA-256）失败。"""


class SpDestinationExistsError(SpLocalError):
    """目标已存在且内容不同；覆盖必须显式指定。"""


class SpStateError(SpLocalError):
    """本地恢复记录缺失、过期或不匹配。"""


class SpPackageDownloadError(SpLocalError):
    """整包下载部分失败：保留恢复信息，且不写完成标记。"""

    def __init__(self, str_message: str, v_errors: Optional[list] = None) -> None:
        super().__init__(str_message)
        self.v_errors = list(v_errors or [])


# 状态码到异常类型的默认映射；具体 code 可覆盖默认类型。
_MAP_STATUS_DEFAULT = {
    400: SpInvalidRequestError,
    401: SpAuthError,
    403: SpAuthError,
    404: SpNotFoundError,
    409: SpConflictError,
    410: SpGoneError,
    413: SpRequestTooLargeError,
    416: SpRangeNotSatisfiableError,
    422: SpChecksumMismatchError,
    429: SpConcurrencyLimitError,
    500: SpServerError,
    502: SpUnavailableError,
    503: SpUnavailableError,
    504: SpUnavailableError,
    507: SpInsufficientStorageError,
}

_MAP_CODE = {
    "invalid_manifest": SpInvalidManifestError,
    # 被移除节点是终态：码优先于状态（503）选型，避免落进可重试的 SpUnavailableError。
    "node_not_member": SpNodeNotMemberError,
    # 装配进行中：唯一允许自动重试的 409（有截止时间）。其余 409 仍是业务冲突。
    "assembly_in_progress": SpAssemblyInProgressError,
    "checksum_mismatch": SpChecksumMismatchError,
    # 账号会话相关：区分过期与项目无权，便于调用方重新登录或提示授权。
    "session_expired": SpSessionExpiredError,
    "project_required": SpProjectForbiddenError,
    "legacy_token_disabled": SpLegacyTokenDisabledError,
}


def parse_error_payload(res) -> tuple[Optional[str], Optional[str], Optional[str]]:
    """从错误响应中提取 (code, message, request_id)。

    Returns:
        三元组；字段缺失为 None，message 至少包含 HTTP 状态行。

    Note:
        非 JSON 响应退化为截断到 200 字的正文；此时不能丢失错误信息。
    """

    str_code: Optional[str] = None
    str_message: Optional[str] = None
    str_request_id: Optional[str] = None
    try:
        js_body = res.json()
    except Exception:  # 服务端未按契约返回 JSON 时不能因此丢错误信息
        js_body = None
    if isinstance(js_body, dict):
        js_err = js_body.get("error")
        if isinstance(js_err, dict):
            str_code = js_err.get("code")
            str_message = js_err.get("message")
            str_request_id = js_err.get("request_id")
    if not str_message:
        try:
            str_text = res.text or ""
        except Exception:
            str_text = ""
        str_message = str_text[:200].strip() or f"HTTP {res.status_code}"
    return str_code, str_message, str_request_id


def error_from_response(res) -> SpApiError:
    """把错误响应映射为异常类型。

    Returns:
        已设置 code、status、request_id、Retry-After 与 b_retryable 的实例；416 额外
        带 opt_content_range。GET /health/ready 的 503 额外保留 JSON ``opt_payload``，
        供 CLI 读取 readiness 字段；其它错误不保留原始正文。

    Note:
        code 表优先于状态表，因此 node_not_member 不会落进可重试的
        SpUnavailableError。
    """

    n_status = int(res.status_code)
    str_code, str_message, str_request_id = parse_error_payload(res)
    if not str_request_id:
        str_request_id = res.headers.get("X-Request-ID")
    cls = _MAP_CODE.get(str_code or "", _MAP_STATUS_DEFAULT.get(n_status, SpApiError))
    try:
        str_where = f"{res.request.method} {res.request.path_url}"
    except Exception:
        str_where = "请求"
    opt_payload = None
    if n_status == 503:
        # 只针对 GET /health/ready：该端点 503 的正文是 readiness 结构而非常规
        # {"error": ...}。保留已解析 JSON 供 CLI 读取已声明的字段，避免从被截断到
        # 200 字的异常文本里反解析。其它错误仍不携带任何原始正文。
        try:
            str_request_path = urlsplit(str(res.request.path_url)).path
            if str(res.request.method).upper() == "GET" and str_request_path == "/health/ready":
                js_ready = res.json()
                if isinstance(js_ready, dict):
                    opt_payload = js_ready
        except Exception:  # noqa: BLE001 形状不符时保持常规安全错误
            opt_payload = None
    exc = cls(
        f"{str_where} 失败: {str_message}",
        opt_code=str_code,
        opt_status=n_status,
        opt_request_id=str_request_id,
        opt_payload=opt_payload,
    )
    if n_status == 416:
        exc.opt_content_range = res.headers.get("Content-Range")
    str_retry_after = res.headers.get("Retry-After")
    if str_retry_after:
        from .retry import parse_retry_after

        exc.opt_retry_after = parse_retry_after(str_retry_after)
    return exc