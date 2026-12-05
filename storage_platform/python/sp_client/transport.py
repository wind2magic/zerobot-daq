"""HTTP 传输层：认证头、重试、重定向策略与错误映射。

- 令牌只出现在 Authorization 头，不进入日志、异常消息或本地恢复记录。
- 默认不跟随重定向；显式开启且目标与入口同主机（scheme/host/port 完全一致）时才跟随，
  防止把项目令牌转发给第三方主机。
- 重试由 RetryPolicy 统一执行；请求体通过工厂函数按次重建，避免重发已被消费的流。
"""

from __future__ import annotations

import logging
import threading
from typing import Any, Callable, Optional
from urllib.parse import urljoin, urlsplit

import requests

from .errors import SpAuthError, SpRedirectError, SpTransportError, error_from_response
from .retry import RetryPolicy

logger = logging.getLogger("sp_client")

k_default_connect_timeout = 10.0
k_default_read_timeout = 60.0
k_default_transfer_read_timeout = 300.0
k_max_redirect_hops = 3


class _LockedResponse:
    """包装流式响应：先持有串行化锁，close() 时释放。

    Note:
        注入自定义 Session 时该客户端的网络调用被串行化；流式响应必须在关闭前一直持有
        锁，否则并发流会逃出保护（连接与 cookie 状态被另一线程并行使用）。
    """

    def __init__(self, res, mtx: threading.RLock) -> None:
        self._res = res
        self._mtx = mtx
        self._b_released = False

    def __getattr__(self, str_name: str):
        return getattr(self._res, str_name)

    def __enter__(self):
        return self

    def __exit__(self, *v_args) -> bool:
        self.close()
        return False

    def close(self) -> None:
        try:
            self._res.close()
        finally:
            if not self._b_released:
                self._b_released = True
                self._mtx.release()


class Transport:
    """围绕 requests.Session 的薄封装，负责 URL 拼接、认证、重试与错误映射。

    - 会话隔离见 docs/store-design.md §7.3：未注入自定义 Session 时，每个线程持有自己
      的 requests.Session（独立连接池与 cookie jar），并发上传彼此隔离、不被另一线程
      关闭；线程内仍顺序复用连接。
    - 注入自定义 Session 时保持该 Session 可用，但把本客户端的网络调用串行化（不复制
      未知 adapter），流式响应持锁到关闭。
    - close() 关闭注入的与自建的全部会话。
    """

    def __init__(
        self,
        str_endpoint: str,
        opt_token: Optional[str] = None,
        *,
        opt_retry_policy: Optional[RetryPolicy] = None,
        n_connect_timeout: float = k_default_connect_timeout,
        n_read_timeout: float = k_default_read_timeout,
        n_transfer_read_timeout: float = k_default_transfer_read_timeout,
        b_allow_same_host_redirects: bool = False,
        opt_session: Optional[requests.Session] = None,
        opt_token_provider: Optional[Callable[[], Optional[str]]] = None,
        opt_token_refresher: Optional[Callable[[Optional[str]], Optional[str]]] = None,
        b_trust_env: bool = True,
    ) -> None:
        if not str_endpoint:
            raise ValueError("str_endpoint 不能为空")
        self.m_str_endpoint = str_endpoint.rstrip("/")
        self.m_opt_token = opt_token
        self.m_policy = opt_retry_policy or RetryPolicy()
        self.m_n_connect_timeout = float(n_connect_timeout)
        self.m_n_read_timeout = float(n_read_timeout)
        self.m_n_transfer_read_timeout = float(n_transfer_read_timeout)
        self.m_b_allow_same_host_redirects = bool(b_allow_same_host_redirects)
        # 默认保持 requests 的环境行为（代理、netrc、CA 环境变量）。CLI 通过
        # b_trust_env=False 显式关闭代理/netrc，避免本机凭据经环境代理明文外发；
        # 该 opt-in 不改动 SDK 既有默认。
        self.m_b_trust_env = bool(b_trust_env)
        # 令牌来源：provider 让每个请求取当前令牌；静态 opt_token 保持原行为。
        # refresher 只在 401 时调用，参数是失败请求实际使用的令牌，由它决定是否续期，
        # 避免并发请求各自重新登录。
        self.m_opt_token_provider = opt_token_provider
        self.m_opt_token_refresher = opt_token_refresher
        # 注入的会话保持可用；未注入时每线程自建。
        self.m_opt_injected_session = opt_session
        self.m_local = threading.local()
        self.m_lock = threading.RLock()
        self.m_v_owned_sessions: list = []
        v_base = urlsplit(self.m_str_endpoint)
        n_default_port = 443 if v_base.scheme == "https" else 80
        self.m_str_host_key = (v_base.scheme, (v_base.hostname or "").lower(), v_base.port or n_default_port)

    @property
    def endpoint(self) -> str:
        return self.m_str_endpoint

    def set_token(self, opt_token: Optional[str]) -> None:
        """更新内存中的会话值（登录/切换后使用）。

        Note:
            程序会话只在进程内存保存，不写入本地恢复记录、日志或配置文件。
        """

        self.m_opt_token = opt_token

    def current_token(self) -> Optional[str]:
        """返回本请求应使用的令牌。

        Returns:
            当前令牌；provider 不可用或返回空时回落到静态令牌。

        Note:
            注入 provider 时每次请求重新取值：会话可能在两次请求之间被续期，把令牌复制
            进 header 会让数据面在会话过期后持续 401。provider 抛异常或返回空时回落到
            静态令牌，取值失败不能变成丢掉已有凭据。
        """
        if self.m_opt_token_provider is None:
            return self.m_opt_token
        try:
            opt_current = self.m_opt_token_provider()
        except Exception:  # noqa: BLE001 续期失败不改写本轮错误语义
            return self.m_opt_token
        return opt_current or self.m_opt_token

    def _refresh_for_token(self, opt_used_token: Optional[str]) -> Optional[str]:
        """把失败请求用过的令牌交给 refresher。

        Returns:
            新令牌；未配置 refresher、调用失败或返回空时返回 None（视为未续期）。

        Note:
            参数必须是失败请求实际使用的令牌，而不是当前值：并发请求里先到者可能已经
            换过令牌。
        """
        if self.m_opt_token_refresher is None:
            return None
        try:
            opt_new = self.m_opt_token_refresher(opt_used_token)
        except Exception:  # noqa: BLE001 续期失败保留 401 语义，不掩盖成其它错误
            return None
        return opt_new or None

    @property
    def retry_policy(self) -> RetryPolicy:
        return self.m_policy

    @property
    def trust_env(self) -> bool:
        """Whether owned requests sessions read proxy/netrc environment settings."""

        return self.m_b_trust_env

    def _session(self) -> requests.Session:
        """返回本线程应使用的会话；注入时返回注入会话（调用方负责持锁串行化）。"""
        if self.m_opt_injected_session is not None:
            return self.m_opt_injected_session
        session = getattr(self.m_local, "session", None)
        if session is None:
            session = requests.Session()
            # 只在 SDK 自己创建的会话上设置；注入的 Session 保持调用方语义。
            session.trust_env = self.m_b_trust_env
            self.m_local.session = session
            with self.m_lock:
                self.m_v_owned_sessions.append(session)
        return session

    def close(self) -> None:
        """关闭注入的与自建的全部会话。"""
        with self.m_lock:
            for session in self.m_v_owned_sessions:
                try:
                    session.close()
                except Exception:  # noqa: BLE001
                    pass
            self.m_v_owned_sessions = []
        if self.m_opt_injected_session is not None:
            try:
                self.m_opt_injected_session.close()
            except Exception:  # noqa: BLE001
                pass

    def __enter__(self) -> "Transport":
        return self

    def __exit__(self, opt_exc_type, opt_exc, opt_tb) -> None:
        self.close()

    # ------------------------------------------------------------------
    # 请求入口
    # ------------------------------------------------------------------

    def request(
        self,
        str_method: str,
        str_path: str,
        *,
        opt_params: Optional[dict] = None,
        opt_json: Optional[Any] = None,
        opt_data: Optional[Any] = None,
        map_headers: Optional[dict] = None,
        n_read_timeout: Optional[float] = None,
        b_stream: bool = False,
        b_allow_redirects: Optional[bool] = None,
        b_retry: bool = True,
    ):
        """发起请求并按策略重试。

        Args:
            str_method: HTTP 方法。
            str_path: 相对路径，或与入口同主机的绝对 URL。
            opt_params: 查询参数。
            opt_json: JSON 请求体。
            opt_data: 请求体；可为可调用对象，每次尝试调用它生成新请求体。
            map_headers: 追加请求头。
            n_read_timeout: 覆盖读超时（秒）。
            b_stream: 是否为流式响应。
            b_allow_redirects: 覆盖同主机重定向开关。
            b_retry: False 时只执行一次。

        Returns:
            requests 响应；b_stream 且注入会话时为持有串行化锁的包装对象。

        Raises:
            SpTransportError: 网络错误，或 request_json 遇到非 JSON 响应。
            SpApiError 子类: 服务端错误响应。
            SpRedirectError: 跨主机或不可跟随的重定向。

        Note:
            opt_data 为可调用对象时，重试与 401 重放都会重建请求体，不会重复发送已被
            消费的流（分片上传依赖这一点）。b_retry=False 用于认证类请求：连接失败、
            429、503 都不自动重试，避免凭据请求被退避放大成多次认证或重复登出。
        """

        v_meta: dict = {"str_token": None}

        def fn_attempt():
            # 记录本次尝试实际使用的令牌：401 时按它判断是否需要续期，而不是按当前值；
            # 并发请求里先到者可能已经换过令牌。
            v_meta["str_token"] = self.current_token()
            by_data = opt_data() if callable(opt_data) else opt_data
            return self._request_once(
                str_method,
                str_path,
                opt_params=opt_params,
                opt_json=opt_json,
                by_data=by_data,
                opt_data_factory=opt_data if callable(opt_data) else None,
                map_headers=map_headers,
                n_read_timeout=n_read_timeout,
                b_stream=b_stream,
                b_allow_redirects=b_allow_redirects,
                n_hops=k_max_redirect_hops,
            )

        def fn_call():
            return self._dispatch(lambda: self.m_policy.run(fn_attempt), b_stream)

        if not b_retry:
            # 认证类请求（login/logout）不重试也不续期：续期失败不能变成重复认证。
            return self._dispatch(fn_attempt, b_stream)
        try:
            return fn_call()
        except SpAuthError as exc:
            # 401：会话过期。按失败请求实际使用的令牌续期一次，然后重放一次；重放走
            # opt_data 工厂重建正文，不会重发已被消费的流（分片上传因此可安全重放）。
            # 403 与续期失败保留原错误，不重试。
            if (getattr(exc, "opt_status", None) != 401
                    or self.m_opt_token_refresher is None):
                raise
            if not self._refresh_for_token(v_meta["str_token"]):
                raise
            # 重放只做一次：except 块里再次抛出的 401 不会再被本处理器捕获。
            return fn_call()

    def _dispatch(self, fn_call, b_stream: bool):
        """执行请求；注入自定义 Session 时串行化，流式响应持锁到关闭。"""

        if self.m_opt_injected_session is None:
            return fn_call()
        self.m_lock.acquire()
        try:
            res = fn_call()
        except BaseException:
            self.m_lock.release()
            raise
        if b_stream:
            return _LockedResponse(res, self.m_lock)
        self.m_lock.release()
        return res

    def request_json(self, str_method: str, str_path: str, **kwargs: Any) -> Any:
        res = self.request(str_method, str_path, **kwargs)
        try:
            return res.json()
        except ValueError as exc:
            raise SpTransportError(f"{str_method} {str_path} 返回了非 JSON 响应") from exc
        finally:
            res.close()

    # ------------------------------------------------------------------
    # 单次请求
    # ------------------------------------------------------------------

    def _request_once(
        self,
        str_method: str,
        str_path: str,
        *,
        opt_params: Optional[dict],
        opt_json: Optional[Any],
        by_data: Optional[Any],
        opt_data_factory: Optional[Callable],
        map_headers: Optional[dict],
        n_read_timeout: Optional[float],
        b_stream: bool,
        b_allow_redirects: Optional[bool],
        n_hops: int,
    ):
        """执行单次请求：解析 URL、带认证头、处理重定向与错误响应。"""

        str_url = self._resolve_url(str_path)
        map_all_headers = {"Accept": "application/json"}
        # 每个请求现取当前令牌：会话续期后不需要重建客户端。
        opt_request_token = self.current_token()
        if opt_request_token:
            map_all_headers["Authorization"] = f"Bearer {opt_request_token}"
        if map_headers:
            map_all_headers.update(map_headers)
        d_read_timeout = self.m_n_read_timeout if n_read_timeout is None else float(n_read_timeout)
        try:
            res = self._session().request(
                str_method,
                str_url,
                params=opt_params,
                json=opt_json,
                data=by_data,
                headers=map_all_headers,
                timeout=(self.m_n_connect_timeout, d_read_timeout),
                allow_redirects=False,
                stream=b_stream,
            )
        except requests.exceptions.RequestException as exc:
            _close_quietly(by_data)
            # 异常文本里可能包含 URL，但不包含请求头，令牌不会被带出。
            raise SpTransportError(f"{str_method} {str_path} 网络错误: {type(exc).__name__}", opt_cause=exc) from exc
        _close_quietly(by_data)

        if res.status_code in (301, 302, 303, 307, 308):
            return self._handle_redirect(
                res,
                str_method,
                opt_params=opt_params,
                opt_json=opt_json,
                # 工厂语义时原样传递：重定向跟随时重建请求体。
                by_data=by_data,
                opt_data_factory=opt_data_factory,
                map_headers=map_headers,
                n_read_timeout=n_read_timeout,
                b_stream=b_stream,
                b_allow_redirects=b_allow_redirects,
                n_hops=n_hops,
            )
        if res.status_code >= 400:
            exc = error_from_response(res)
            logger.debug("%s %s -> %s (%s)", str_method, str_path, res.status_code, exc.opt_code)
            res.close()
            raise exc
        return res

    def _handle_redirect(self, res, str_method, **kwargs: Any):
        """跟随同主机重定向；带 body 的请求必须能用工厂重建请求体。

        Raises:
            SpRedirectError: 跨主机、未开启跟随、跳数用尽，或请求体不可重建。
        """

        str_location = res.headers.get("Location") or ""
        b_allow = self.m_b_allow_same_host_redirects if kwargs["b_allow_redirects"] is None else bool(kwargs["b_allow_redirects"])
        str_target = urljoin(res.url, str_location) if str_location else ""
        v_target = urlsplit(str_target)
        n_default_port = 443 if v_target.scheme == "https" else 80
        tp_target = (v_target.scheme, (v_target.hostname or "").lower(), v_target.port or n_default_port)
        n_hops = kwargs["n_hops"]
        res.close()
        if not str_location:
            raise SpTransportError(f"{str_method} 收到缺少 Location 的重定向响应")
        if tp_target != self.m_str_host_key or not b_allow or n_hops <= 0:
            # 跨主机（或未开启）重定向一律拒绝：跟随会把 Authorization 头交给第三方。
            raise SpRedirectError(
                f"拒绝重定向 {res.status_code} -> {tp_target[0]}://{tp_target[1]}{v_target.path}",
                opt_status=res.status_code,
            )
        logger.debug("跟随同主机重定向 %s -> %s", res.status_code, v_target.path)
        # 重定向请求体：原 body 流已被消费并关闭，带 body 的请求（PUT 分片）跟随重定向
        # 必须用工厂重新生成，否则会发出空 body（SHA-256 与长度必然不匹配）。
        if kwargs["opt_data_factory"] is not None:
            by_redirect_body = kwargs["opt_data_factory"]()
        else:
            by_redirect_body = kwargs["by_data"]
            if by_redirect_body is not None:
                raise SpRedirectError(
                    f"{str_method} 重定向携带不可重建的请求体：拒绝发送空 body，"
                    "请用工厂函数（opt_data=callable）构造分片请求",
                    opt_status=res.status_code,
                )
        return self._request_once(
            str_method,
            str_target,
            opt_params=kwargs["opt_params"],
            opt_json=kwargs["opt_json"],
            by_data=by_redirect_body,
            opt_data_factory=None,
            map_headers=kwargs["map_headers"],
            n_read_timeout=kwargs["n_read_timeout"],
            b_stream=kwargs["b_stream"],
            b_allow_redirects=kwargs["b_allow_redirects"],
            n_hops=n_hops - 1,
        )

    def _resolve_url(self, str_path: str) -> str:
        """把相对路径拼成入口 URL；绝对 URL 只允许与入口同主机。

        Raises:
            SpRedirectError: 绝对 URL 指向其它主机。
        """

        if str_path.startswith("http://") or str_path.startswith("https://"):
            v_url = urlsplit(str_path)
            n_default_port = 443 if v_url.scheme == "https" else 80
            tp_url = (v_url.scheme, (v_url.hostname or "").lower(), v_url.port or n_default_port)
            if tp_url != self.m_str_host_key:
                raise SpRedirectError(f"拒绝向其它主机发请求: {tp_url[0]}://{tp_url[1]}")
            return str_path
        return f"{self.m_str_endpoint}/{str_path.lstrip('/')}"


def _close_quietly(js_body: Any) -> None:
    """尽力关闭请求体，忽略关闭异常。"""

    fn_close: Optional[Callable] = getattr(js_body, "close", None)
    if callable(fn_close):
        try:
            fn_close()
        except Exception:
            pass