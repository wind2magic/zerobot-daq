"""任务 API 客户端：领取、心跳、回报。

- 数据面复用 `sp_client.StorageClient`，本模块只管任务面接口。
- 重试策略（§7）：只重试可安全重试的请求，见 `_request` 的 `b_retry` 形参。
- claim 是取出语义，网络失败不重试：任务会被租约回收并重新排队。
- heartbeat / complete / fail 失败时先读任务当前状态再决定，不做盲目重试。
- 任一路径 401 都续期一次并重放一次；重放必须用续期拿到的新令牌，不能再次问 provider。
"""

from __future__ import annotations

import logging
import time
from typing import Any, Dict, Optional, Tuple

import requests

logger = logging.getLogger("sp_worker")


class TaskApiError(RuntimeError):
    """任务 API 调用失败。

    `n_status` 是 HTTP 状态码，0 表示没有拿到响应（网络错误）；`str_code` 是服务端
    响应体里的 `error.code`，取不到时为空串。
    """

    def __init__(self, str_message: str, n_status: int = 0, str_code: str = "") -> None:
        """记录状态码与错误码，其余按普通异常处理。"""
        super().__init__(str_message)
        self.n_status = n_status
        self.str_code = str_code


class TaskClient:
    """任务面 HTTP 客户端。

    令牌按请求现取，客户端不缓存副本：会话对象在飞行中被续期后，后续请求自动跟上。
    所有方法都可能抛 `TaskApiError`，调用方按 `n_status` 决定重试、续期还是放弃。
    """

    def __init__(self, str_endpoint: str, str_token: str, n_timeout: float = 15.0,
                 fn_token_provider=None, fn_token_refresher=None) -> None:
        """记录端点、初始令牌与可选的令牌回调。

        Args:
            str_endpoint: 服务端地址，尾部 `/` 会被去掉。
            str_token: 初始令牌；provider 缺省时沿用它。
            n_timeout: 单次请求超时（秒）。
            fn_token_provider: 每请求取当前令牌的回调。
            fn_token_refresher: 401 时续期的回调，接收失败请求用过的令牌。
        """
        self.m_str_endpoint = str_endpoint.rstrip("/")
        self.m_str_token = str_token
        # 令牌来源：provider 每请求取当前令牌；refresher 在 401 时按失败请求实际使用的
        # 令牌决定是否续期（与数据面共用同一个会话对象）。
        self.m_fn_token_provider = fn_token_provider
        self.m_fn_token_refresher = fn_token_refresher
        self.m_n_timeout = n_timeout

    def _current_token(self) -> str:
        """取当前令牌；provider 抛异常时回落到本地持有的令牌。

        Note:
            取值失败只记 warning，不改写本轮错误语义：调用方看到的是请求本身的失败，
            而不是令牌回调的失败。
        """
        if self.m_fn_token_provider is None:
            return self.m_str_token
        try:
            str_token = self.m_fn_token_provider()
        except Exception as exc:  # noqa: BLE001 取值失败不改写本轮错误语义
            logger.warning("任务 API 令牌取值失败：%s", exc)
            return self.m_str_token
        return str_token or self.m_str_token

    def _refresh_token(self, opt_used_token) -> str:
        """401 时续期一次。

        Args:
            opt_used_token: 失败那次请求实际使用的令牌；续期实现据此判断是否已被别的
                并发请求换过。

        Returns:
            可用于重放的新令牌；空串表示未续期成功，调用方按原错误返回。

        Note:
            续期成功会替换本地令牌；续期异常只记 warning，不改变本轮错误语义。
        """
        if self.m_fn_token_refresher is None:
            return ""
        try:
            str_token = self.m_fn_token_refresher(opt_used_token) or ""
        except Exception as exc:  # noqa: BLE001 续期失败不改变本轮错误语义
            logger.warning("任务 API 令牌续期失败：%s", exc)
            return ""
        if str_token:
            self.m_str_token = str_token
        return str_token

    def _request(self, str_method: str, str_path: str, js_body: Optional[Dict] = None,
                 b_retry: bool = False, n_retries: int = 3) -> Tuple[int, Optional[Dict]]:
        """发一次请求，处理重试、401 续期与错误体归一。

        Args:
            str_method: HTTP 方法。
            str_path: 以 `/` 开头的路径，拼在 endpoint 之后。
            js_body: JSON 请求体；None 表示不带 body。
            b_retry: 网络异常是否重试。只对可安全重放的接口（complete / fail）置真。
            n_retries: 重试次数上限，退避为 `min(2.0 * 次数, 5.0)` 秒。

        Returns:
            `(状态码, 响应体)`；204 的响应体为 None，>=400 时响应体是归一后的
            `{"error": {"code", "message"}}`。

        Raises:
            TaskApiError: 网络异常且不再重试，或成功状态码返回的不是 JSON。

        Note:
            401 只续期重放一次：续期失败或重放仍 401 时按原状态码返回，不再循环。
        """
        n_attempt = 0
        b_refreshed = False
        # 续期成功后重放必须用新令牌，不能再次问 provider：provider 只是“当前令牌”的
        # 来源，不保证已跟上续期结果（并发下的统一由会话对象负责）。
        opt_next_token = None
        while True:
            n_attempt += 1
            # 每个请求现取令牌：会话在飞行中被续期后，后续请求自动使用新令牌。
            str_used_token = opt_next_token or self._current_token()
            opt_next_token = None
            map_headers = {"Accept": "application/json"}
            if str_used_token:
                map_headers["Authorization"] = f"Bearer {str_used_token}"
            try:
                res = requests.request(
                    str_method, self.m_str_endpoint + str_path,
                    json=js_body, headers=map_headers, timeout=self.m_n_timeout)
            except requests.RequestException as exc:
                if b_retry and n_attempt <= n_retries:
                    logger.warning("任务 API 网络错误，重试第 %d 次：%s", n_attempt, exc)
                    time.sleep(min(2.0 * n_attempt, 5.0))
                    continue
                raise TaskApiError(f"任务 API 网络错误: {exc}") from exc
            # 401：程序会话过期。任意接口遇到 401 都续期并重放一次；不重放的话任务进行中
            # 会话过期后心跳 / complete / fail 全部 401，任务只能等租约回收，重派后可能
            # 再次踩到同一状态。
            if res.status_code == 401 and not b_refreshed:
                str_new_token = self._refresh_token(str_used_token)
                if str_new_token:
                    b_refreshed = True
                    opt_next_token = str_new_token
                    continue
            if res.status_code == 204:
                return 204, None
            if res.status_code >= 400:
                str_code = ""
                try:
                    str_code = str(res.json().get("error", {}).get("code", ""))
                except ValueError:
                    pass
                return res.status_code, {"error": {"code": str_code or "http_error",
                                                   "message": res.text[:200]}}
            try:
                return res.status_code, res.json()
            except ValueError as exc:
                raise TaskApiError("任务 API 返回非 JSON 响应") from exc

    def claim(self, str_worker_id: str,
              js_capabilities: Optional[Dict[str, Any]] = None,
              ) -> Optional[Dict[str, Any]]:
        """领取一个 QUEUED 任务；没有可领取任务时返回 None。

        Args:
            str_worker_id: 本 Worker 标识。
            js_capabilities: 本次领取声明的能力集合，由 `capabilities.build_capabilities`
                按本进程实际情况构造；None 时请求体保持旧形状，只领无能力要求的旧任务。

        Returns:
            任务对象；204 表示队列为空。

        Raises:
            TaskApiError: 非 200/204 的状态码。

        Note:
            网络失败不重试：任务会被租约回收并重新排队，重试只会重复取出。
            能力只用于调度匹配，不替代服务端的结果核验（§5.1）。
        """
        js_body: Dict[str, Any] = {"worker_id": str_worker_id}
        if js_capabilities is not None:
            js_body["capabilities"] = js_capabilities
        n_status, js = self._request("POST", "/v1/conversions/claim", js_body)
        if n_status == 204:
            return None
        if n_status != 200:
            raise TaskApiError(f"领取任务失败 HTTP {n_status}", n_status)
        return js

    def worker_heartbeat(self, js_capabilities: Dict[str, Any]) -> None:
        """上报一次 QC Worker 就绪心跳。

        Args:
            js_capabilities: 本次心跳声明的能力集合，必须来自本进程可信的
                `capabilities.build_capabilities`，不能携带项目/用户覆盖。

        Raises:
            TaskApiError: 非 200/204；404/405 表示旧服务端没有该端点，调用方应停用
                本进程的就绪心跳。401 已由 `_request` 复用一次共享会话续期并重放。
            ValueError: 能力声明不是对象。

        Note:
            请求正文只含 `capabilities`；身份由现有 Bearer 程序会话提供。网络错误不重试，
            避免心跳放大。
        """
        if not isinstance(js_capabilities, dict):
            raise ValueError("能力声明必须是对象")
        n_status, js = self._request(
            "POST", "/v1/quality/worker-heartbeat",
            {"capabilities": js_capabilities})
        if n_status in (200, 204):
            return
        raise TaskApiError(
            f"就绪心跳失败 HTTP {n_status}", n_status,
            str((js or {}).get("error", {}).get("code", "")))

    def heartbeat(self, str_task_id: str, str_worker_id: str, n_progress: int) -> Dict[str, Any]:
        """上报一次心跳与进度。

        Args:
            str_task_id: 任务 ID。
            str_worker_id: 本 Worker 标识。
            n_progress: 进度百分比，0–100。

        Returns:
            服务端响应，含 `lease_expires_ms`、`server_now_ms` 与 `cancel_requested`。

        Raises:
            TaskApiError: 非 200 的状态码；`n_status` 为 404/409 表示任务已不存在或
                租约已被回收，调用方必须停止当前任务。
        """
        n_status, js = self._request("POST", f"/v1/conversions/{str_task_id}/heartbeat",
                                     {"worker_id": str_worker_id, "progress": n_progress})
        if n_status != 200:
            raise TaskApiError(f"心跳失败 HTTP {n_status}", n_status,
                               str((js or {}).get("error", {}).get("code", "")))
        return js or {}

    def complete(self, str_task_id: str, str_worker_id: str, str_result_package_id: str,
                 n_result_version: int, str_converter_version: str) -> Dict[str, Any]:
        """回报任务成功。

        Args:
            str_task_id: 任务 ID。
            str_worker_id: 本 Worker 标识。
            str_result_package_id: 已发布的输出包 ID。
            n_result_version: 输出包版本号。
            str_converter_version: 转换器版本，便于追溯产物来源。

        Returns:
            服务端响应；409 时是 `{"state": "LOST"}`，表示任务已被回收。

        Raises:
            TaskApiError: 其它非 200 状态码。

        Note:
            这是可安全重放的接口，网络错误按退避重试；重放不会更新任务记录。
        """
        n_status, js = self._request(
            "POST", f"/v1/conversions/{str_task_id}/complete",
            {"worker_id": str_worker_id, "result_package_id": str_result_package_id,
             "result_version": n_result_version,
             "converter_version": str_converter_version}, b_retry=True)
        return self._finalize(n_status, js, str_task_id)

    def fail(self, str_task_id: str, str_worker_id: str, str_error: str) -> Dict[str, Any]:
        """回报任务失败。

        Args:
            str_task_id: 任务 ID。
            str_worker_id: 本 Worker 标识。
            str_error: 失败原因，超过 1024 字符的部分截断。

        Returns:
            服务端响应；409 时是 `{"state": "LOST"}`。

        Raises:
            TaskApiError: 其它非 200 状态码。

        Note:
            截断在客户端完成：错误体是任务记录的一部分，长度由服务端契约限制。
        """
        n_status, js = self._request("POST", f"/v1/conversions/{str_task_id}/fail",
                                     {"worker_id": str_worker_id, "error": str_error[:1024]},
                                     b_retry=True)
        return self._finalize(n_status, js, str_task_id)

    def _finalize(self, n_status: int, js: Optional[Dict], str_task_id: str) -> Dict[str, Any]:
        """把 complete / fail 的响应归一成调用方认识的结果。

        Args:
            n_status: HTTP 状态码。
            js: 已解析的响应体。
            str_task_id: 任务 ID，只用于日志。

        Returns:
            200 时是响应体；409 时是 `{"state": "LOST"}`。

        Raises:
            TaskApiError: 其它状态码。

        Note:
            409 invalid_state 表示任务已被租约回收或取消：以服务端状态为准，不重复上报，
            也不把任务改回运行态。
        """
        if n_status == 200:
            return js or {}
        # 409 invalid_state：任务已被租约回收或取消，以服务端状态为准，不重复上报。
        if n_status == 409:
            logger.warning("任务 %s 已不在运行状态（可能租约被回收），停止回报", str_task_id)
            return {"state": "LOST"}
        raise TaskApiError(f"回报任务失败 HTTP {n_status}", n_status)

    def get_task(self, str_task_id: str) -> Dict[str, Any]:
        """查询任务当前状态。

        Args:
            str_task_id: 任务 ID。

        Returns:
            任务对象，含 `state`、`worker_id`、`lease_expires_ms` 等。

        Raises:
            TaskApiError: 非 200 的状态码。

        Note:
            发布前与 complete 失败后都用它核对服务端状态，不拿本地推断代替。
        """
        n_status, js = self._request("GET", f"/v1/conversions/{str_task_id}")
        if n_status != 200:
            raise TaskApiError(f"查询任务失败 HTTP {n_status}", n_status)
        return js or {}
