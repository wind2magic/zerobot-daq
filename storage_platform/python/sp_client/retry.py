"""重试策略：仅网络错误与 429/502/503/504 自动重试。

- 退避为指数增长加抖动，服务端给出 Retry-After 时优先遵守。
- 401/403/409/410/413/416/422/507 不自动重试：要么需要更新凭据，要么必须先读取服务端
  当前状态，盲目重试只会重复失败或掩盖冲突。
- 重试预算默认 5 次（合计 6 次尝试）；退避上限 30 秒，Retry-After 上限 120 秒。
"""

from __future__ import annotations

import logging
import random
import time
from datetime import datetime, timezone
from email.utils import parsedate_to_datetime
from typing import Any, Callable, Optional

from .errors import SpError, k_retryable_statuses

logger = logging.getLogger("sp_client")

k_default_max_retries = 5
k_default_base_delay = 0.5
k_default_max_delay = 30.0
k_default_jitter_ratio = 0.5
k_default_max_retry_after = 120.0


def is_retryable_status(n_status: Optional[int]) -> bool:
    """仅 429/502/503/504 属于可重试状态。"""

    return n_status in k_retryable_statuses


def is_retryable_error(exc: BaseException) -> bool:
    """判断异常是否允许自动重试；非 SDK 异常一律不重试。"""

    if not isinstance(exc, SpError):
        return False
    return bool(exc.b_retryable)


def parse_retry_after(str_value: Optional[str], opt_now: Optional[datetime] = None) -> Optional[float]:
    """解析 Retry-After：支持秒数与非负的 HTTP 日期；无法解析返回 None。"""

    if not str_value:
        return None
    str_text = str_value.strip()
    if not str_text:
        return None
    try:
        return max(0.0, float(str_text))
    except ValueError:
        pass
    try:
        tp_when = parsedate_to_datetime(str_text)
    except (TypeError, ValueError):
        return None
    if tp_when is None:
        return None
    if tp_when.tzinfo is None:
        tp_when = tp_when.replace(tzinfo=timezone.utc)
    tp_now = opt_now or datetime.now(timezone.utc)
    return max(0.0, (tp_when - tp_now).total_seconds())


class RetryPolicy:
    """有界重试：默认最多 5 次重试（合计 6 次尝试）。

    - 退避为 d_base_delay * 2^(n-1)，上限 d_max_delay，叠加 d_jitter_ratio 比例的抖动。
    - fn_sleep 与 fn_now 可注入，测试不依赖真实时间。
    """

    def __init__(
        self,
        n_max_retries: int = k_default_max_retries,
        d_base_delay: float = k_default_base_delay,
        d_max_delay: float = k_default_max_delay,
        d_jitter_ratio: float = k_default_jitter_ratio,
        d_max_retry_after: float = k_default_max_retry_after,
        fn_sleep: Callable[[float], Any] = time.sleep,
        opt_rng: Optional[random.Random] = None,
        fn_now: Callable[[], float] = time.monotonic,
    ) -> None:
        if n_max_retries < 0:
            raise ValueError("n_max_retries 不能为负")
        if d_base_delay < 0 or d_max_delay < 0:
            raise ValueError("退避时长不能为负")
        if not 0.0 <= d_jitter_ratio <= 1.0:
            raise ValueError("d_jitter_ratio 必须在 [0, 1] 区间")
        self.m_n_max_retries = int(n_max_retries)
        self.m_d_base_delay = float(d_base_delay)
        self.m_d_max_delay = float(d_max_delay)
        self.m_d_jitter_ratio = float(d_jitter_ratio)
        self.m_d_max_retry_after = float(d_max_retry_after)
        self.m_fn_sleep = fn_sleep
        self.m_fn_now = fn_now
        self.m_rng = opt_rng or random.Random()

    @property
    def n_max_retries(self) -> int:
        return self.m_n_max_retries

    @property
    def n_max_attempts(self) -> int:
        return self.m_n_max_retries + 1

    def delay_for_retry(self, n_retry: int, opt_retry_after: Optional[float] = None) -> float:
        """第 n_retry 次重试（从 1 开始）前的等待秒数。

        Args:
            n_retry: 重试序号，从 1 开始。
            opt_retry_after: 服务端 Retry-After 秒数；给出时优先遵守。

        Returns:
            等待秒数，非负。

        Raises:
            ValueError: n_retry 小于 1。

        Note:
            Retry-After 按 d_max_retry_after 设上限，避免异常值让调用方长时间挂起。
        """

        if n_retry < 1:
            raise ValueError("n_retry 从 1 开始")
        if opt_retry_after is not None and opt_retry_after >= 0.0:
            return min(float(opt_retry_after), self.m_d_max_retry_after)
        d_delay = min(self.m_d_base_delay * (2.0 ** (n_retry - 1)), self.m_d_max_delay)
        d_jitter = d_delay * self.m_d_jitter_ratio
        if d_jitter > 0.0:
            d_delay += self.m_rng.uniform(-d_jitter, d_jitter)
        return max(0.0, d_delay)

    def run(self, fn_operation: Callable[..., Any], *args: Any, **kwargs: Any) -> Any:
        """执行操作，按策略重试。

        Args:
            fn_operation: 被重试的调用。
            *args: 透传位置参数。
            kwargs: 透传关键字参数。

        Returns:
            fn_operation 的返回值。

        Raises:
            SpError: 重试次数用尽、异常不可重试，或带截止时间的重试已到期时，抛出最后
                一次异常。

        Note:
            异常可自带截止时间 opt_retry_deadline_seconds；只有 409 assembly_in_progress
            会设置它——装配进行中可重试，但必须有期限，否则会在一个装配不完的会话上
            无限重试。截止时间按单调时钟计算，与 sleep 实现无关。
        """

        n_attempt = 0
        d_started = self.m_fn_now()
        while True:
            n_attempt += 1
            try:
                return fn_operation(*args, **kwargs)
            except SpError as exc:
                if n_attempt > self.m_n_max_retries or not is_retryable_error(exc):
                    raise
                opt_deadline = getattr(exc, "opt_retry_deadline_seconds", None)
                if opt_deadline is not None and self.m_fn_now() - d_started >= float(opt_deadline):
                    # 有截止时间的可重试状态（装配进行中）到期：按原异常上抛，由调用方
                    # 决定继续等待，还是读取会话状态后重新发起。
                    raise
                d_delay = self.delay_for_retry(n_attempt, exc.opt_retry_after)
                logger.debug(
                    "重试第 %d 次（状态 %s，code %s），等待 %.3fs",
                    n_attempt,
                    exc.opt_status,
                    exc.opt_code,
                    d_delay,
                )
                self.m_fn_sleep(d_delay)