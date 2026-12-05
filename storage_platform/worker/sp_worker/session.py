"""Worker 程序会话的唯一来源。

任务面（TaskClient）与数据面（StorageClient）共用同一个有锁的会话对象。

- 每个请求经 :meth:`SessionManager.token` 现取当前令牌，不把登录时的令牌复制进各客户端
  的请求头：否则数据面会在会话过期后持续 401。
- 401 时由 :meth:`SessionManager.refresh` 按失败请求实际使用的令牌决定是否续期：同一旧
  令牌的并发 401 只有一个线程真正登录，其余线程等待后复用新令牌；令牌已被别的线程换掉
  时直接复用，不重复登录。
- 登录（含项目绑定）在会话锁之外执行，不持有任何任务状态锁；刷新失败保留旧令牌与既有
  状态，不递归刷新。
- 新令牌只在登录成功且所选项目绑定成功之后发布：未绑定的令牌会让后续请求落在错误的
  项目上下文里。
"""

from __future__ import annotations

import logging
import threading
import time

logger = logging.getLogger("sp_worker")

# 程序会话默认寿命（与 sp_client 的登录会话一致），仅用于"claim 前主动续期"的估算。
k_session_seconds_default = 3600.0
# 等待其它线程完成续期的上限：超过即放弃本轮等待，由 401 语义决定后续。
k_refresh_wait_seconds = 60.0


class SessionManager:
    """线程安全的程序会话持有者；两个 HTTP 客户端共用它作为令牌来源。"""

    def __init__(self, str_endpoint: str, str_token: str, str_project: str,
                 fn_login=None, n_session_seconds: float = k_session_seconds_default,
                 n_login_wait_seconds: float = k_refresh_wait_seconds) -> None:
        """初始化会话持有者。

        Args:
            str_endpoint: 服务端地址，末尾斜杠会被去掉。
            str_token: 初始令牌；未配置登录回调时一直使用它。
            str_project: 绑定的项目 ID。
            fn_login: 登录并选项目的回调，返回新令牌；None 表示保持静态令牌。
            n_session_seconds: 会话寿命估计（秒），下限 60。
            n_login_wait_seconds: 等待其它线程完成续期的上限（秒），下限 1。
        """
        self.m_str_endpoint = str_endpoint.rstrip("/")
        self.m_str_project = str_project
        # 登录 + 选项目的回调：返回新令牌；未配置时保持静态令牌（测试/旧部署）。
        self.m_fn_login = fn_login
        self.m_n_session_seconds = max(60.0, float(n_session_seconds))
        self.m_n_login_wait_seconds = max(1.0, float(n_login_wait_seconds))
        self.m_cond = threading.Condition(threading.Lock())
        self.m_str_token = str_token
        self.m_tp_issued = time.monotonic()
        self.m_b_refreshing = False
        self.m_n_refresh_failures = 0

    # ------------------------------------------------------------------
    # 读侧（请求路径）
    # ------------------------------------------------------------------

    def token(self) -> str:
        """返回当前令牌；每个请求取一次，不在客户端里缓存副本。

        Returns:
            当前令牌字符串。
        """
        with self.m_cond:
            return self.m_str_token

    def session_remaining_seconds(self) -> float:
        """按签发时刻推算会话剩余寿命，用于主动续期估算。

        Returns:
            剩余秒数，可为负（已过期）；基于本机单调钟，不跨进程。
        """
        with self.m_cond:
            return self.m_n_session_seconds - (time.monotonic() - self.m_tp_issued)

    @property
    def n_refresh_failures(self) -> int:
        """返回本进程累计的续期失败次数。

        Returns:
            失败计数，只增不减。
        """
        with self.m_cond:
            return self.m_n_refresh_failures

    # ------------------------------------------------------------------
    # 写侧（401 与主动续期）
    # ------------------------------------------------------------------

    def refresh(self, opt_used_token=None) -> str:
        """续期并返回可用的新令牌；未产生新令牌时返回空串。

        Args:
            opt_used_token: 失败请求实际使用的令牌；用于判断是否已被别的线程换掉。

        Returns:
            非空表示调用方应带该令牌重放一次失败请求；空串表示本轮没有产生新令牌
            （无登录回调、登录失败，或令牌未变），调用方保留原 401 语义，不做无意义重放。
        """
        with self.m_cond:
            # 别的请求已经换过令牌：直接复用，不重复登录。
            if opt_used_token is not None and self.m_str_token and opt_used_token != self.m_str_token:
                return self.m_str_token
            if self.m_fn_login is None:
                return ""
            if self.m_b_refreshing:
                str_before = self.m_str_token
                n_deadline = time.monotonic() + self.m_n_login_wait_seconds
                while self.m_b_refreshing and time.monotonic() < n_deadline:
                    self.m_cond.wait(timeout=1.0)
                str_after = self.m_str_token
                return str_after if str_after and str_after != str_before else ""
            self.m_b_refreshing = True
            str_before = self.m_str_token
        # 登录在会话锁之外：token() 读取不被阻塞，也不持有调用方的任务状态锁。
        str_new = ""
        try:
            str_new = self.m_fn_login() or ""
        except Exception as exc:  # noqa: BLE001 登录失败保留旧令牌，下一轮再试
            logger.warning("会话续期失败：%s", exc)
            str_new = ""
        with self.m_cond:
            b_ok = bool(str_new)
            if b_ok:
                self.m_str_token = str_new
                self.m_tp_issued = time.monotonic()
            else:
                self.m_n_refresh_failures += 1
            self.m_b_refreshing = False
            self.m_cond.notify_all()
            str_result = self.m_str_token if (b_ok and self.m_str_token != str_before) else ""
        if str_result:
            logger.info("会话已续期（项目 %s）", self.m_str_project)
        return str_result

    def refresh_if_needed(self, n_needed_seconds: float) -> None:
        """claim 前主动续期：剩余寿命不足时先续期，失败不阻断本轮。

        Args:
            n_needed_seconds: 本段任务需要的会话时长（秒）。

        Note:
            这是优化而非保证：续期失败不影响本轮领取，401 仍由 `refresh` 兜底。
        """
        if self.m_fn_login is None:
            return
        if self.session_remaining_seconds() >= float(n_needed_seconds):
            return
        logger.info("会话剩余 %.0fs 不足以覆盖本段任务（需 %.0fs），提前续期",
                    self.session_remaining_seconds(), float(n_needed_seconds))
        self.refresh()
