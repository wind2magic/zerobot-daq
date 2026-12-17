"""AI Worker 的平台 HTTP 端口：claim 与 begin-call 的纯注入适配层。

职责与边界
----------
- 只处理三个显式任务面调用：
  - `POST /v1/ai-tasks/{task_id}/claim`
  - `POST /v1/ai-tasks/{task_id}/windows/{window_id}/begin-call`
  - `POST /v1/ai-tasks/{task_id}/windows/{window_id}/result`
- 实际 HTTP、认证、base_url、会话续期与网络策略全部由调用方注入的 API adapter
  负责；本模块不导入 `requests`/`urllib`/provider，不持有令牌、端点或代理配置。
- 调用方必须显式提供已登记的程序会话范围 `ProgramSessionScope`（项目、用户、
  会话摘要、`ai.execute` 权限）。本模块只校验范围形状并逐调用传给 adapter，无法也
  不声称验证服务端登记；adapter 必须只使用该已登记范围发送。
- claim 只领取调用方明确给出的 task id；不轮询、不批量领取、不做生产调度。
- 每个平台调用只通过 adapter 发送一次：没有隐藏重试、没有自动续期、没有模糊
  2xx 缓存。adapter 抛出异常或响应无法证明本次 fresh grant 时返回 typed 错误，
  由调用方决定是否复核服务端事实；本模块不重放。
- begin-call 的 `attempt`/`lease_digest` 来自成功 claim 的 `ClaimGrant`，只保存在
  本对象内存中，不打印、不写日志、不进入异常文本。服务端不回显 request digest，
  所以返回给 executor 的 `GrantReceipt.request_digest` 只绑定本次提交的摘要；
  `permit_id` 只绑定服务端返回的 `call_id`。
- begin-call 必须携带 `ai_evidence_receipt.EvidenceReceipt`：请求摘要必须等于
  executor 实际 wire 摘要，并传 `evidence_digest` + 闭键 `evidence_manifest`；
  executor wrapper 在平台调用前复核 wire digest，缺少/错配证据不发送。
- result POST 只接受同一证据收据的成功内联结果，或有限 error code 的失败；成功
  body 为 `{attempt,lease_digest,call_key,outcome,request_digest,evidence_digest,result}`，
  失败 body 为 `{attempt,lease_digest,call_key,outcome,error_code}`。
- 同一 `(task, window, call_key)` 在本地只允许提交一次 begin-call；重复、缓存回放、
  授权 false、`replayed=true`、外部 task/window 或畸形 2xx 一律不产生 grant，也不
  触发任何模型发送。网络不确定后同一 key 不会隐式重发。
"""

from __future__ import annotations

import hashlib
import re
from collections.abc import Mapping
from dataclasses import dataclass, field, replace
from typing import Any, Dict, Optional, Protocol

from qc.config_contract import canonical_json

from . import ai_evidence_receipt as evidence_receipt
from . import ai_pilot_qc_evidence as pilot_qc
from . import ai_responses_protocol as protocol
from . import ai_task_plan as task_plan
from . import ai_window_executor as executor

k_permission_ai_execute = "ai.execute"
k_max_lease_ms = 600_000
k_max_text_chars = 128
k_claim_schema_version_v2 = 2
k_claim_schema_version_v3 = 3

k_err_scope_invalid = "ai_worker_scope_invalid"
k_err_claim_request = "ai_worker_claim_request_invalid"
k_err_claim_rejected = "ai_worker_claim_rejected"
k_err_claim_ambiguous = "ai_worker_claim_ambiguous"
k_err_claim_response = "ai_worker_claim_response_invalid"
k_err_claim_replayed = "ai_worker_claim_replayed"
k_err_begin_request = "ai_worker_begin_request_invalid"
k_err_begin_rejected = "ai_worker_begin_rejected"
k_err_begin_ambiguous = "ai_worker_begin_ambiguous"
k_err_begin_response = "ai_worker_begin_response_invalid"
k_err_begin_replayed = "ai_worker_begin_replayed"
k_err_result_request = "ai_worker_result_request_invalid"
k_err_result_rejected = "ai_worker_result_rejected"
k_err_result_ambiguous = "ai_worker_result_ambiguous"
k_err_result_response = "ai_worker_result_response_invalid"
k_err_result_replayed = "ai_worker_result_replayed"

_CLAIM_KEYS = frozenset({
    "task_id", "attempt", "revision", "lease_expires_ms", "state", "replayed",
})
_CLAIM_V2_KEYS = frozenset({
    "schema_version", "task_id", "attempt", "revision", "lease_expires_ms",
    "server_now_ms", "state", "replayed", "execution", "lease_token",
})
_BEGIN_KEYS = frozenset({
    "task_id", "window_id", "call_id", "call_number", "authorized",
    "revision", "replayed",
})
_RESULT_SUCCESS_BASE_KEYS = frozenset({
    "task_id", "window_id", "outcome", "window_state", "task_state",
    "revision", "replayed", "result_digest",
})
_RESULT_SUCCESS_EXTRA_KEYS = frozenset({"result_ref", "limitations"})
_RESULT_FAILURE_KEYS = frozenset({
    "task_id", "window_id", "window_state", "task_state", "revision",
    "replayed", "error_code",
})
_RESULT_REF_KEYS = frozenset({
    "task_id", "window_id", "result_digest", "result_key",
})
_RESULT_ERROR_CODES = frozenset({
    "ai_transport_error", "ai_timeout", "ai_http_408", "ai_http_429",
    "ai_http_5xx", "ai_budget_exceeded", "ai_unknown_cost",
    "ai_invalid_result", "ai_missing_input", "ai_worker_aborted",
})
_RESULT_OUTCOMES = frozenset({"SUCCEEDED", "RETRYABLE", "INVALID", "MISSING"})
_WINDOW_STATE_FOR_OUTCOME = {
    "RETRYABLE": "RETRYABLE",
    "INVALID": "INVALID",
    "MISSING": "MISSING",
}
_k_re_id = re.compile(r"^[0-9a-f]{32}$")
_k_re_digest = re.compile(r"^[0-9a-f]{64}$")


class AiWorkerPortError(RuntimeError):
    """平台端口 typed 错误；不携带 lease/digest/令牌/响应正文。"""

    def __init__(self, code: str, *, status: int = 0,
                 possibly_applied: bool = False) -> None:
        super().__init__(code)
        self.code = code
        self.status = status
        self.possibly_applied = possibly_applied


@dataclass(frozen=True)
class ProgramSessionScope:
    """显式、已登记的程序会话范围；实际认证由注入 adapter 负责。"""

    project_id: str
    user_id: str
    session_digest: str = field(repr=False)
    permission: str = k_permission_ai_execute


@dataclass(frozen=True)
class PlatformHttpResponse:
    """adapter 返回的受限 HTTP 结果；body 只在 200 时被解释。"""

    status: int
    body: Optional[Mapping[str, Any]] = None


class PlatformApiAdapter(Protocol):
    """调用方注入的已认证平台 HTTP 适配器。

    必须使用显式 scope 的已登记会话发送；不得自动重试、改端点或换凭据。
    """

    def __call__(self, scope: ProgramSessionScope, path: str,
                 body: Mapping[str, Any]) -> PlatformHttpResponse:
        ...


@dataclass(frozen=True)
class ClaimGrant:
    """成功 claim 的最小本地证据。

    `lease_digest` 只用于后续 begin-call，不进入日志/异常/响应。`lease_expires_ms`
    是调用方用可信服务端时间计算后提交并由服务端回显的值。
    """

    project_id: str
    task_id: str
    attempt: int
    revision: int
    lease_digest: str = field(repr=False)
    lease_expires_ms: int
    server_now_ms: int
    replayed: bool


@dataclass(frozen=True)
class ClaimV2Grant:
    """版本化 by-ID claim 的 fresh grant；lease token 只在内存、不进 repr。"""

    claim: ClaimGrant
    plan: task_plan.ExecutionPlan
    lease_token: str = field(repr=False)


# v3 同步 claim 的本地 grant 与 v2 形状相同（claim/plan/lease_token）；单独命名
# 便于调用方明确区分协议，但复用同一冻结字段。
ClaimV3Grant = ClaimV2Grant


@dataclass(frozen=True)
class ResultReceipt:
    """已校验的 result POST 返回；成功/失败使用不同有限字段。"""

    task_id: str
    window_id: str
    outcome: str
    window_state: str
    task_state: str
    revision: int
    replayed: bool
    result_digest: Optional[str] = None
    result_ref: Optional[Mapping[str, Any]] = None
    limitations: Optional[tuple[str, ...]] = None
    error_code: Optional[str] = None


def _is_safe_int(value: Any) -> bool:
    return (isinstance(value, int) and not isinstance(value, bool)
            and 0 <= value <= 9_007_199_254_740_991)


def _is_bounded_text(value: Any) -> bool:
    return (isinstance(value, str) and 1 <= len(value) <= k_max_text_chars
            and all(0x20 <= ord(ch) <= 0x7E for ch in value))


def _is_id(value: Any) -> bool:
    return isinstance(value, str) and _k_re_id.fullmatch(value) is not None


def _is_digest(value: Any) -> bool:
    return isinstance(value, str) and _k_re_digest.fullmatch(value) is not None


def _validate_scope(scope: ProgramSessionScope) -> None:
    if not isinstance(scope, ProgramSessionScope):
        raise AiWorkerPortError(k_err_scope_invalid)
    if not _is_bounded_text(scope.project_id) or \
            not _is_bounded_text(scope.user_id) or \
            not _is_digest(scope.session_digest) or \
            scope.permission != k_permission_ai_execute:
        raise AiWorkerPortError(k_err_scope_invalid)


def _response_is_valid(response: Any) -> bool:
    return (isinstance(response, PlatformHttpResponse)
            and isinstance(response.status, int)
            and not isinstance(response.status, bool))


def _rejected(code: str, status: int) -> AiWorkerPortError:
    return AiWorkerPortError(
        code, status=status, possibly_applied=(status == 0 or status >= 500))


def _exact_body(body: Any, keys: frozenset[str]) -> bool:
    return isinstance(body, Mapping) and set(body.keys()) == keys


class AiWorkerPort:
    """绑定一个显式程序会话范围的 claim/begin-call 端口。"""

    def __init__(self, scope: ProgramSessionScope,
                 api_adapter: PlatformApiAdapter) -> None:
        _validate_scope(scope)
        if not callable(api_adapter):
            raise AiWorkerPortError(k_err_scope_invalid)
        self.m_scope = scope
        self.m_api = api_adapter
        # 本地只拒绝同 key 重放；不缓存任何服务端 grant 或响应正文。
        self.m_set_used_calls: set[tuple[str, str, str]] = set()
        # v2 by-ID claim 是 one-shot：同一 port 实例不再发放第二次 claim grant。
        self.m_set_claimed_v2: set[str] = set()
        # v3 三路同步 claim 同样是 one-shot；与 v2 分开记录，避免跨协议重放。
        self.m_set_claimed_v3: set[str] = set()

    def _post(self, path: str, body: Mapping[str, Any],
              str_ambiguous_code: str) -> PlatformHttpResponse:
        """adapter 恰好调用一次；异常不重试、不回显文本。"""
        try:
            response = self.m_api(self.m_scope, path, body)
        except Exception:
            # 无法证明请求未到达服务端：保守标记可能已施加，且不重发。
            raise AiWorkerPortError(
                str_ambiguous_code, status=0, possibly_applied=True) from None
        if not _response_is_valid(response):
            raise AiWorkerPortError(
                str_ambiguous_code, status=0, possibly_applied=True)
        return response

    def claim(self, task_id: str, *, expected_attempt: int,
              lease_digest: str, lease_expires_ms: int,
              server_now_ms: int) -> ClaimGrant:
        """领取显式 task；lease 绝对时间必须由调用方用可信服务器时间给出。"""
        if not _is_id(task_id) or not _is_safe_int(expected_attempt):
            raise AiWorkerPortError(k_err_claim_request)
        if not _is_digest(lease_digest) or not _is_safe_int(server_now_ms) or \
                server_now_ms <= 0 or not _is_safe_int(lease_expires_ms):
            raise AiWorkerPortError(k_err_claim_request)
        if lease_expires_ms <= server_now_ms or \
                lease_expires_ms - server_now_ms > k_max_lease_ms:
            raise AiWorkerPortError(k_err_claim_request)
        if expected_attempt >= 9_007_199_254_740_991:
            raise AiWorkerPortError(k_err_claim_request)

        js_body = {
            "expected_attempt": expected_attempt,
            "lease_digest": lease_digest,
            "lease_expires_ms": lease_expires_ms,
        }
        response = self._post(
            f"/v1/ai-tasks/{task_id}/claim", js_body, k_err_claim_ambiguous)
        if response.status != 200:
            raise _rejected(k_err_claim_rejected, response.status)
        if not _exact_body(response.body, _CLAIM_KEYS):
            raise AiWorkerPortError(
                k_err_claim_response, status=200, possibly_applied=True)
        js = response.body
        if js.get("task_id") != task_id or \
                not _is_safe_int(js.get("attempt")) or \
                js.get("attempt") != expected_attempt + 1 or \
                not _is_safe_int(js.get("lease_expires_ms")) or \
                js.get("lease_expires_ms") != lease_expires_ms or \
                js.get("state") != "RUNNING" or \
                not isinstance(js.get("replayed"), bool) or \
                not _is_safe_int(js.get("revision")) or js.get("revision") < 0:
            raise AiWorkerPortError(
                k_err_claim_response, status=200, possibly_applied=True)
        return ClaimGrant(
            project_id=self.m_scope.project_id,
            task_id=task_id,
            attempt=expected_attempt + 1,
            revision=js["revision"],
            lease_digest=lease_digest,
            lease_expires_ms=lease_expires_ms,
            server_now_ms=server_now_ms,
            replayed=js["replayed"],
        )

    def claim_v2(self, task_id: str) -> ClaimV2Grant:
        """领取显式 task 的 schema_version=2 by-ID claim。

        只接受与 task id 一致、attempt=1、非 replay、RUNNING、fresh lease 的
        flat 响应；从 server 生成的 64hex lease_token 派生后续 begin/result
        使用的 SHA-256，不暴露 token，也不把 replay 当 grant/重发。
        """
        if not _is_id(task_id):
            raise AiWorkerPortError(k_err_claim_request)
        if task_id in self.m_set_claimed_v2:
            raise AiWorkerPortError(k_err_claim_replayed, status=200)
        js_body = {"schema_version": k_claim_schema_version_v2}
        response = self._post(
            f"/v1/ai-tasks/{task_id}/claim", js_body, k_err_claim_ambiguous)
        if response.status != 200:
            raise _rejected(k_err_claim_rejected, response.status)
        if not _exact_body(response.body, _CLAIM_V2_KEYS):
            raise AiWorkerPortError(
                k_err_claim_response, status=200, possibly_applied=True)
        js = response.body
        if not _is_safe_int(js.get("schema_version")) or \
                js.get("schema_version") != k_claim_schema_version_v2 or \
                js.get("task_id") != task_id or \
                not _is_safe_int(js.get("attempt")) or js.get("attempt") != 1 or \
                not _is_safe_int(js.get("revision")) or \
                not _is_safe_int(js.get("lease_expires_ms")) or \
                not _is_safe_int(js.get("server_now_ms")) or \
                js.get("server_now_ms") <= 0 or \
                js.get("lease_expires_ms") <= js.get("server_now_ms") or \
                js.get("lease_expires_ms") - js.get("server_now_ms") > \
                k_max_lease_ms or \
                js.get("state") != "RUNNING":
            raise AiWorkerPortError(
                k_err_claim_response, status=200, possibly_applied=True)
        if js.get("replayed") is True:
            raise AiWorkerPortError(k_err_claim_replayed, status=200)
        if js.get("replayed") is not False:
            raise AiWorkerPortError(
                k_err_claim_response, status=200, possibly_applied=True)
        str_token = js.get("lease_token")
        if not _is_digest(str_token):
            raise AiWorkerPortError(
                k_err_claim_response, status=200, possibly_applied=True)
        execution = js.get("execution")
        if not isinstance(execution, Mapping):
            raise AiWorkerPortError(
                k_err_claim_response, status=200, possibly_applied=True)
        try:
            plan = task_plan.parse_execution_snapshot(execution)
        except task_plan.AiTaskPlanError:
            raise AiWorkerPortError(
                k_err_claim_response, status=200,
                possibly_applied=True) from None
        if plan.task_id != task_id:
            raise AiWorkerPortError(
                k_err_claim_response, status=200, possibly_applied=True)
        str_lease_digest = hashlib.sha256(
            str_token.encode("ascii")).hexdigest()
        claim = ClaimGrant(
            project_id=self.m_scope.project_id,
            task_id=task_id,
            attempt=1,
            revision=js["revision"],
            lease_digest=str_lease_digest,
            lease_expires_ms=js["lease_expires_ms"],
            server_now_ms=js["server_now_ms"],
            replayed=False,
        )
        self.m_set_claimed_v2.add(task_id)
        return ClaimV2Grant(
            claim=claim, plan=plan, lease_token=str_token)

    def claim_v3(self, task_id: str) -> "ClaimV2Grant":
        """领取显式 task 的 schema_version=3 三路同步整集 QC claim。

        请求/响应外壳与 v2 相同，唯一差异是响应的冻结执行描述符用有序
        `cameras`（恰好三个不同 legacy pinned camera 对象）替换单路 `camera`。
        attempt、fresh lease、非 replay 等检查与 v2 完全一致；旧 v2 路径不受影响。
        """
        if not _is_id(task_id):
            raise AiWorkerPortError(k_err_claim_request)
        if task_id in self.m_set_claimed_v3:
            raise AiWorkerPortError(k_err_claim_replayed, status=200)
        js_body = {"schema_version": k_claim_schema_version_v3}
        response = self._post(
            f"/v1/ai-tasks/{task_id}/claim", js_body, k_err_claim_ambiguous)
        if response.status != 200:
            raise _rejected(k_err_claim_rejected, response.status)
        if not _exact_body(response.body, _CLAIM_V2_KEYS):
            raise AiWorkerPortError(
                k_err_claim_response, status=200, possibly_applied=True)
        js = response.body
        if not _is_safe_int(js.get("schema_version")) or \
                js.get("schema_version") != k_claim_schema_version_v3 or \
                js.get("task_id") != task_id or \
                not _is_safe_int(js.get("attempt")) or js.get("attempt") != 1 or \
                not _is_safe_int(js.get("revision")) or \
                not _is_safe_int(js.get("lease_expires_ms")) or \
                not _is_safe_int(js.get("server_now_ms")) or \
                js.get("server_now_ms") <= 0 or \
                js.get("lease_expires_ms") <= js.get("server_now_ms") or \
                js.get("lease_expires_ms") - js.get("server_now_ms") > \
                k_max_lease_ms or \
                js.get("state") != "RUNNING":
            raise AiWorkerPortError(
                k_err_claim_response, status=200, possibly_applied=True)
        if js.get("replayed") is True:
            raise AiWorkerPortError(k_err_claim_replayed, status=200)
        if js.get("replayed") is not False:
            raise AiWorkerPortError(
                k_err_claim_response, status=200, possibly_applied=True)
        str_token = js.get("lease_token")
        if not _is_digest(str_token):
            raise AiWorkerPortError(
                k_err_claim_response, status=200, possibly_applied=True)
        execution = js.get("execution")
        if not isinstance(execution, Mapping):
            raise AiWorkerPortError(
                k_err_claim_response, status=200, possibly_applied=True)
        try:
            plan = task_plan.parse_sync_execution_snapshot(execution)
        except task_plan.AiTaskPlanError:
            raise AiWorkerPortError(
                k_err_claim_response, status=200,
                possibly_applied=True) from None
        if plan.task_id != task_id or not plan.is_sync or \
                len(plan.cameras) != 3:
            raise AiWorkerPortError(
                k_err_claim_response, status=200, possibly_applied=True)
        str_lease_digest = hashlib.sha256(
            str_token.encode("ascii")).hexdigest()
        claim = ClaimGrant(
            project_id=self.m_scope.project_id,
            task_id=task_id,
            attempt=1,
            revision=js["revision"],
            lease_digest=str_lease_digest,
            lease_expires_ms=js["lease_expires_ms"],
            server_now_ms=js["server_now_ms"],
            replayed=False,
        )
        self.m_set_claimed_v3.add(task_id)
        return ClaimV2Grant(
            claim=claim, plan=plan, lease_token=str_token)

    def _validate_evidence_proof(self, claim: ClaimGrant,
                                 proof: evidence_receipt.EvidenceReceipt,
                                 request_digest: str) -> None:
        if not isinstance(proof, evidence_receipt.EvidenceReceipt) or \
                not isinstance(proof.manifest, Mapping) or \
                proof.request_digest != request_digest or \
                not _is_digest(proof.evidence_digest) or \
                proof.manifest.get("task_id") != claim.task_id or \
                proof.manifest.get("schema_version") not in (
                    evidence_receipt.k_manifest_schema_version,
                    evidence_receipt.k_manifest_schema_version_v2):
            raise AiWorkerPortError(k_err_begin_request)
        try:
            str_digest = hashlib.sha256(
                canonical_json(proof.manifest).encode("utf-8")).hexdigest()
        except (TypeError, ValueError, UnicodeError) as exc:
            raise AiWorkerPortError(k_err_begin_request) from exc
        if str_digest != proof.evidence_digest:
            raise AiWorkerPortError(k_err_begin_request)

    def begin_call(self, claim: ClaimGrant, window_id: str, *,
                   call_key: str, request_digest: str,
                   evidence_receipt: evidence_receipt.EvidenceReceipt
                   ) -> executor.GrantReceipt:
        """申请一次 fresh begin-call，并携带不可省略的证据锚。"""
        if not isinstance(claim, ClaimGrant) or \
                claim.project_id != self.m_scope.project_id or \
                not _is_id(claim.task_id) or \
                not _is_safe_int(claim.attempt) or claim.attempt <= 0 or \
                not _is_digest(claim.lease_digest) or \
                not _is_safe_int(claim.server_now_ms) or \
                claim.server_now_ms <= 0 or \
                not _is_safe_int(claim.lease_expires_ms) or \
                claim.lease_expires_ms <= claim.server_now_ms or \
                claim.lease_expires_ms - claim.server_now_ms > k_max_lease_ms or \
                not isinstance(claim.replayed, bool) or \
                not _is_id(window_id) or \
                not _is_id(call_key) or not _is_digest(request_digest):
            raise AiWorkerPortError(k_err_begin_request)
        self._validate_evidence_proof(claim, evidence_receipt, request_digest)
        t_key = (claim.task_id, window_id, call_key)
        if t_key in self.m_set_used_calls:
            raise AiWorkerPortError(k_err_begin_replayed)
        self.m_set_used_calls.add(t_key)

        js_body = {
            "attempt": claim.attempt,
            "lease_digest": claim.lease_digest,
            "call_key": call_key,
            "request_digest": request_digest,
            "evidence_digest": evidence_receipt.evidence_digest,
            "evidence_manifest": evidence_receipt.manifest,
        }
        response = self._post(
            f"/v1/ai-tasks/{claim.task_id}/windows/{window_id}/begin-call",
            js_body, k_err_begin_ambiguous)
        if response.status != 200:
            raise _rejected(k_err_begin_rejected, response.status)
        if not _exact_body(response.body, _BEGIN_KEYS):
            raise AiWorkerPortError(
                k_err_begin_response, status=200, possibly_applied=True)
        js = response.body
        if js.get("task_id") != claim.task_id or \
                js.get("window_id") != window_id or \
                js.get("call_id") != call_key or \
                not _is_id(js.get("call_id")) or \
                not _is_safe_int(js.get("call_number")) or \
                not isinstance(js.get("authorized"), bool) or \
                not isinstance(js.get("replayed"), bool) or \
                not _is_safe_int(js.get("revision")):
            raise AiWorkerPortError(
                k_err_begin_response, status=200, possibly_applied=True)
        if js["replayed"] is True or js["authorized"] is False:
            raise AiWorkerPortError(k_err_begin_replayed, status=200)
        if js["authorized"] is not True or js["replayed"] is not False or \
                js["call_number"] != 1:
            raise AiWorkerPortError(
                k_err_begin_response, status=200, possibly_applied=True)
        return executor.GrantReceipt(
            granted=True,
            task_id=claim.task_id,
            window_id=window_id,
            request_digest=request_digest,
            permit_id=js["call_id"],
        )

    def window_begin_call_port(
        self, claim: ClaimGrant, window_id: str,
        proof: evidence_receipt.EvidenceReceipt,
    ) -> "WindowBeginCallPort":
        """返回带证据锚、只接受同一 request digest 的 BeginCallPort。"""
        return WindowBeginCallPort(self, claim, window_id, proof)

    def _validate_result_proof(self, claim: ClaimGrant,
                               outcome: str,
                               proof: Optional[evidence_receipt.EvidenceReceipt],
                               request_digest: Optional[str],
                               result: Optional[Mapping[str, Any]],
                               error_code: Optional[str]) -> None:
        if outcome == "SUCCEEDED":
            if not isinstance(proof, evidence_receipt.EvidenceReceipt) or \
                    not isinstance(result, Mapping):
                raise AiWorkerPortError(k_err_result_request)
            if request_digest is None:
                request_digest = proof.request_digest
            if request_digest != proof.request_digest:
                raise AiWorkerPortError(k_err_result_request)
            self._validate_evidence_proof(claim, proof, request_digest)
            return
        if outcome not in _RESULT_OUTCOMES or outcome == "SUCCEEDED":
            raise AiWorkerPortError(k_err_result_request)
        if proof is not None or result is not None or request_digest is not None or \
                error_code not in _RESULT_ERROR_CODES:
            raise AiWorkerPortError(k_err_result_request)

    def _result_response(self, js: Mapping[str, Any], claim: ClaimGrant,
                         window_id: str, outcome: str,
                         error_code: Optional[str]) -> ResultReceipt:
        if outcome == "SUCCEEDED":
            set_keys = set(js.keys())
            if set_keys not in (_RESULT_SUCCESS_BASE_KEYS,
                                _RESULT_SUCCESS_BASE_KEYS |
                                _RESULT_SUCCESS_EXTRA_KEYS):
                raise AiWorkerPortError(
                    k_err_result_response, status=200, possibly_applied=True)
            if js.get("task_id") != claim.task_id or \
                    js.get("window_id") != window_id or \
                    js.get("outcome") != "SUCCEEDED" or \
                    js.get("window_state") != "SUCCEEDED" or \
                    js.get("task_state") != "SUCCEEDED" or \
                    not _is_safe_int(js.get("revision")) or \
                    not isinstance(js.get("replayed"), bool) or \
                    not _is_digest(js.get("result_digest")):
                raise AiWorkerPortError(
                    k_err_result_response, status=200, possibly_applied=True)
            opt_ref: Optional[Mapping[str, Any]] = None
            if "result_ref" in js:
                js_ref = js.get("result_ref")
                if not isinstance(js_ref, Mapping) or \
                        set(js_ref.keys()) != _RESULT_REF_KEYS or \
                        js_ref.get("task_id") != claim.task_id or \
                        js_ref.get("window_id") != window_id or \
                        js_ref.get("result_digest") != js.get("result_digest") or \
                        not isinstance(js_ref.get("result_key"), str) or \
                        not 1 <= len(js_ref.get("result_key", "")) <= 512:
                    raise AiWorkerPortError(
                        k_err_result_response, status=200,
                        possibly_applied=True)
                opt_ref = js_ref
            opt_limits: Optional[tuple[str, ...]] = None
            if "limitations" in js:
                v_limits = js.get("limitations")
                if not isinstance(v_limits, list) or \
                        not all(isinstance(item, str) for item in v_limits):
                    raise AiWorkerPortError(
                        k_err_result_response, status=200,
                        possibly_applied=True)
                opt_limits = tuple(v_limits)
            return ResultReceipt(
                task_id=claim.task_id, window_id=window_id,
                outcome="SUCCEEDED", window_state="SUCCEEDED",
                task_state="SUCCEEDED", revision=js["revision"],
                replayed=js["replayed"], result_digest=js["result_digest"],
                result_ref=opt_ref, limitations=opt_limits)
        if set(js.keys()) != _RESULT_FAILURE_KEYS:
            raise AiWorkerPortError(
                k_err_result_response, status=200, possibly_applied=True)
        if js.get("task_id") != claim.task_id or \
                js.get("window_id") != window_id or \
                js.get("window_state") != _WINDOW_STATE_FOR_OUTCOME.get(outcome) or \
                js.get("task_state") != "FAILED" or \
                not _is_safe_int(js.get("revision")) or \
                not isinstance(js.get("replayed"), bool) or \
                js.get("error_code") != error_code:
            raise AiWorkerPortError(
                k_err_result_response, status=200, possibly_applied=True)
        return ResultReceipt(
            task_id=claim.task_id, window_id=window_id, outcome=outcome,
            window_state=js["window_state"], task_state=js["task_state"],
            revision=js["revision"], replayed=js["replayed"],
            error_code=error_code)

    def record_result(self, claim: ClaimGrant, window_id: str, *,
                      call_key: str, outcome: str,
                      evidence_receipt: Optional[
                          evidence_receipt.EvidenceReceipt] = None,
                      request_digest: Optional[str] = None,
                      result: Optional[Mapping[str, Any]] = None,
                      error_code: Optional[str] = None) -> ResultReceipt:
        """提交一次成功内联结果或有限失败结果；adapter 只调用一次。"""
        if not isinstance(claim, ClaimGrant) or \
                claim.project_id != self.m_scope.project_id or \
                not _is_id(claim.task_id) or not _is_id(window_id) or \
                not _is_id(call_key) or not _is_safe_int(claim.attempt) or \
                claim.attempt <= 0 or not _is_digest(claim.lease_digest) or \
                not _is_safe_int(claim.server_now_ms) or \
                claim.server_now_ms <= 0 or \
                not _is_safe_int(claim.lease_expires_ms) or \
                claim.lease_expires_ms <= claim.server_now_ms or \
                claim.lease_expires_ms - claim.server_now_ms > k_max_lease_ms or \
                not isinstance(claim.replayed, bool) or \
                outcome not in _RESULT_OUTCOMES:
            raise AiWorkerPortError(k_err_result_request)
        self._validate_result_proof(
            claim, outcome, evidence_receipt, request_digest, result, error_code)
        if outcome == "SUCCEEDED":
            assert evidence_receipt is not None
            js_body: Dict[str, Any] = {
                "attempt": claim.attempt,
                "lease_digest": claim.lease_digest,
                "call_key": call_key,
                "outcome": outcome,
                "request_digest": evidence_receipt.request_digest,
                "evidence_digest": evidence_receipt.evidence_digest,
                "result": result,
            }
        else:
            js_body = {
                "attempt": claim.attempt,
                "lease_digest": claim.lease_digest,
                "call_key": call_key,
                "outcome": outcome,
                "error_code": error_code,
            }
        response = self._post(
            f"/v1/ai-tasks/{claim.task_id}/windows/{window_id}/result",
            js_body, k_err_result_ambiguous)
        if response.status != 200:
            raise _rejected(k_err_result_rejected, response.status)
        if not isinstance(response.body, Mapping):
            raise AiWorkerPortError(
                k_err_result_response, status=200, possibly_applied=True)
        return self._result_response(
            response.body, claim, window_id, outcome, error_code)


class WindowBeginCallPort:
    """固定 claim/window/证据锚的 executor BeginCallPort 适配器。"""

    def __init__(self, owner: AiWorkerPort, claim: ClaimGrant,
                 window_id: str,
                 proof: evidence_receipt.EvidenceReceipt) -> None:
        if not isinstance(owner, AiWorkerPort) or \
                not isinstance(claim, ClaimGrant) or not _is_id(window_id) or \
                not isinstance(proof, evidence_receipt.EvidenceReceipt):
            raise AiWorkerPortError(k_err_begin_request)
        self.m_owner = owner
        self.m_claim = claim
        self.m_window_id = window_id
        self.m_proof = proof

    def __call__(self, task_id: str, window_id: str,
                 request_digest: str, call_key: str) -> executor.GrantReceipt:
        if task_id != self.m_claim.task_id or window_id != self.m_window_id:
            raise AiWorkerPortError(k_err_begin_request)
        if request_digest != self.m_proof.request_digest:
            # executor 实际 wire 与证据收据不一致：不调用平台、不发送。
            raise AiWorkerPortError(k_err_begin_request)
        return self.m_owner.begin_call(
            self.m_claim, window_id, call_key=call_key,
            request_digest=request_digest, evidence_receipt=self.m_proof)


def _build_request_for_capacity_check(
    profile: executor.FrozenPromptProfile,
    prepared: executor.PreparedPromptWindow,
) -> bytes:
    """用宽上限构造一次 wire 以取得真实字节长度；调用方再按冻结上限判定。

    仍然只做一次序列化；宽上限只避免 builder 在返回字节前提前抛出容量错误，
    使拒绝路径也能记录准确的请求字节数。发送/收据仍使用同一确定性字节。
    """
    permissive = replace(
        profile, max_payload_bytes=protocol.k_max_payload_bytes)
    return executor.build_prepared_request_body(permissive, prepared)


def build_sync_window_receipt(
    result: Any, prepared: executor.PreparedPromptWindow,
    pinned: evidence_receipt.PinnedSyncEvidenceRefs,
    profile: executor.FrozenPromptProfile,
) -> evidence_receipt.EvidenceReceipt:
    """用三路同步物料化结果经共享 builder 重建 wire，并生成 schema v2 收据。"""
    if not isinstance(profile, executor.FrozenPromptProfile) or \
            not isinstance(prepared, executor.PreparedPromptWindow) or \
            not isinstance(pinned, evidence_receipt.PinnedSyncEvidenceRefs):
        raise AiWorkerPortError(k_err_begin_request)
    if isinstance(profile.max_payload_bytes, bool) or \
            not isinstance(profile.max_payload_bytes, int) or \
            not 1 <= profile.max_payload_bytes <= \
            protocol.k_max_payload_bytes:
        raise AiWorkerPortError(k_err_begin_request)
    try:
        b_wire = _build_request_for_capacity_check(profile, prepared)
    except Exception:
        raise AiWorkerPortError(k_err_begin_request) from None
    if not isinstance(b_wire, (bytes, bytearray, memoryview)):
        raise AiWorkerPortError(k_err_begin_request)
    executor.log_request_final(
        len(b_wire), getattr(prepared, "fallback_level", 0))
    if len(b_wire) > profile.max_payload_bytes:
        raise AiWorkerPortError(k_err_begin_request)
    try:
        return evidence_receipt.build_sync_evidence_receipt(
            result, prepared, pinned, bytes(b_wire), profile=profile)
    except evidence_receipt.AiEvidenceReceiptError:
        raise AiWorkerPortError(k_err_begin_request) from None


def build_window_receipt(
    result: Any, prepared: executor.PreparedPromptWindow,
    pinned: evidence_receipt.PinnedEvidenceRefs,
    profile: executor.FrozenPromptProfile,
) -> evidence_receipt.EvidenceReceipt:
    """用显式 profile 经共享 builder 确定性重建 wire，再生成同源收据。"""
    if not isinstance(profile, executor.FrozenPromptProfile) or \
            not isinstance(prepared, executor.PreparedPromptWindow):
        raise AiWorkerPortError(k_err_begin_request)
    if isinstance(profile.max_payload_bytes, bool) or \
            not isinstance(profile.max_payload_bytes, int) or \
            not 1 <= profile.max_payload_bytes <= \
            protocol.k_max_payload_bytes:
        raise AiWorkerPortError(k_err_begin_request)
    try:
        b_wire = _build_request_for_capacity_check(profile, prepared)
    except Exception:
        raise AiWorkerPortError(k_err_begin_request) from None
    if not isinstance(b_wire, (bytes, bytearray, memoryview)):
        raise AiWorkerPortError(k_err_begin_request)
    executor.log_request_final(
        len(b_wire), getattr(prepared, "fallback_level", 0))
    if len(b_wire) > profile.max_payload_bytes:
        raise AiWorkerPortError(k_err_begin_request)
    try:
        return evidence_receipt.build_evidence_receipt(
            result, prepared, pinned, bytes(b_wire), profile=profile)
    except evidence_receipt.AiEvidenceReceiptError:
        raise AiWorkerPortError(k_err_begin_request) from None


def _validate_pilot_plan(
    plan: task_plan.ExecutionPlan,
    claim: ClaimGrant,
    prepared: executor.PreparedPromptWindow,
) -> None:
    """在构造 wire/begin/发送前校验试点计划与本次窗口/任务精确同源。"""
    if not isinstance(plan, task_plan.ExecutionPlan) or \
            not isinstance(claim, ClaimGrant) or \
            not isinstance(prepared, executor.PreparedPromptWindow):
        raise AiWorkerPortError(k_err_result_request)
    if plan.task_id != claim.task_id or \
            plan.window_id != prepared.window_id or \
            plan.task_kind != prepared.task_kind or \
            plan.episode_id != prepared.episode_id or \
            plan.start_us != prepared.window_start_us or \
            plan.end_us != prepared.window_end_us:
        raise AiWorkerPortError(k_err_result_request)
    if plan.task_kind == task_plan.k_task_qc:
        if isinstance(prepared.expected_event_ids, (str, bytes)):
            raise AiWorkerPortError(k_err_result_request)
        try:
            lst_expected = list(prepared.expected_event_ids)
            set_expected = set(lst_expected)
        except TypeError:
            raise AiWorkerPortError(k_err_result_request) from None
        set_plan_events = {segment.event_id for segment in plan.qc_segments}
        if len(lst_expected) != len(set_expected) or \
                set_expected != set_plan_events:
            raise AiWorkerPortError(k_err_result_request)


def execute_prepared_window_with_receipt(
    *,
    port: AiWorkerPort,
    profile: executor.FrozenPromptProfile,
    prepared: executor.PreparedPromptWindow,
    result: Any,
    pinned: evidence_receipt.PinnedEvidenceRefs,
    claim: ClaimGrant,
    send: executor.SendPort,
    call_key: str,
    pilot_plan: Optional[task_plan.ExecutionPlan] = None,
):
    """一次成功路径：重建 wire/收据 -> begin-call -> executor -> inline result。

    Args:
        pilot_plan: 可选、已解析/复核的冻结计划。仅当提供且为 QC 计划时，在
            executor 严格校验成功之后、提交 result 之前，对已校验结果应用
            `ai_pilot_qc_evidence` 的确定性试点证据门；默认 `None` 保持既有行为。

    Returns:
        `(WindowExecutionOutcome, Optional[ResultReceipt])`；失败时不自动提交
        failure result（调用方可按真实错误分类使用 `record_result`）。
    """
    if pilot_plan is not None:
        _validate_pilot_plan(pilot_plan, claim, prepared)
    proof = build_window_receipt(result, prepared, pinned, profile)
    begin_port = port.window_begin_call_port(
        claim, prepared.window_id, proof)
    outcome = executor.execute_prepared_window(
        profile=profile, prepared=prepared, begin_call=begin_port,
        send=send, call_key=call_key)
    if not outcome.success:
        return outcome, None
    if pilot_plan is not None:
        try:
            v_result = pilot_qc.apply_pilot_qc_evidence_gate(
                pilot_plan, outcome.result)
        except pilot_qc.AiPilotQcEvidenceError:
            raise AiWorkerPortError(k_err_result_request) from None
        if v_result is not outcome.result:
            outcome = replace(outcome, result=v_result)
    result_receipt = port.record_result(
        claim, prepared.window_id, call_key=call_key,
        outcome="SUCCEEDED", evidence_receipt=proof,
        request_digest=proof.request_digest, result=outcome.result)
    return outcome, result_receipt


def execute_prepared_sync_window_with_receipt(
    *,
    port: AiWorkerPort,
    profile: executor.FrozenPromptProfile,
    prepared: executor.PreparedPromptWindow,
    result: Any,
    pinned: evidence_receipt.PinnedSyncEvidenceRefs,
    claim: ClaimGrant,
    send: executor.SendPort,
    call_key: str,
):
    """三路同步整集 QC 的成功路径：schema v2 收据 -> begin -> 唯一 send -> result。

    不做任何协议回退；请求体超过冻结 2 MiB 上限时在 begin-call 之前失败。结果仍由
    既有 QC_SEGMENT_REVIEW v2 校验器逐条覆盖全部冻结 event_id 后才提交。
    """
    if not isinstance(claim, ClaimGrant) or \
            not isinstance(prepared, executor.PreparedPromptWindow):
        raise AiWorkerPortError(k_err_result_request)
    if claim.task_id != prepared.task_id:
        raise AiWorkerPortError(k_err_result_request)
    proof = build_sync_window_receipt(result, prepared, pinned, profile)
    begin_port = port.window_begin_call_port(
        claim, prepared.window_id, proof)
    outcome = executor.execute_prepared_window(
        profile=profile, prepared=prepared, begin_call=begin_port,
        send=send, call_key=call_key)
    if not outcome.success:
        return outcome, None
    result_receipt = port.record_result(
        claim, prepared.window_id, call_key=call_key,
        outcome="SUCCEEDED", evidence_receipt=proof,
        request_digest=proof.request_digest, result=outcome.result)
    return outcome, result_receipt


__all__ = [
    "AiWorkerPort",
    "AiWorkerPortError",
    "ClaimGrant",
    "ClaimV2Grant",
    "ClaimV3Grant",
    "PlatformApiAdapter",
    "PlatformHttpResponse",
    "ProgramSessionScope",
    "ResultReceipt",
    "WindowBeginCallPort",
    "build_sync_window_receipt",
    "build_window_receipt",
    "execute_prepared_sync_window_with_receipt",
    "execute_prepared_window_with_receipt",
    "k_err_begin_ambiguous",
    "k_err_begin_rejected",
    "k_err_begin_replayed",
    "k_err_begin_request",
    "k_err_begin_response",
    "k_err_claim_ambiguous",
    "k_err_claim_rejected",
    "k_err_claim_request",
    "k_err_claim_replayed",
    "k_err_claim_response",
    "k_err_result_ambiguous",
    "k_err_result_rejected",
    "k_err_result_replayed",
    "k_err_result_request",
    "k_err_result_response",
    "k_err_scope_invalid",
    "k_claim_schema_version_v2",
    "k_claim_schema_version_v3",
    "k_max_lease_ms",
    "k_permission_ai_execute",
]
