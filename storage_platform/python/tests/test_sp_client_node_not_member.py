"""被移除节点（503 `node_not_member`）的 SDK 契约。

服务端契约见 docs/api.md「被移除节点（503 `node_not_member`）」：被移除节点的 liveness
仍 200（供诊断），readiness 不就绪，写请求一律 503 `node_not_member`。该状态是**终态**：
重试恒得到同一答复（写不进去也不会自愈），必须由运维把节点重新加入集群或下线摘流量。

因此 SDK 必须做到两件事：
1. 映射为**明确异常** `SpNodeNotMemberError`，调用方可精确捕获并给出可读提示，而不是把
   它混进可重试的 `SpUnavailableError`；
2. **不可重试**：不在重试分类里、不消耗重试预算（同一请求只发一次），Retry-After 也不该
   让它进入退避循环。

其它 503（`database_unavailable` 等）仍按既有策略有界重试——本文件最后一条用例守护这条
不被顺手改坏。
"""

from __future__ import annotations

import hashlib
import types

import pytest

import sp_client
from sp_client.errors import (
    SpApiError,
    SpNodeNotMemberError,
    SpUnavailableError,
    error_from_response,
)
from sp_client.retry import RetryPolicy, is_retryable_error


def _sha256(by_data: bytes) -> str:
    return hashlib.sha256(by_data).hexdigest()


class _StubResponse:
    """最小 requests.Response 形状：error_from_response 只读这些字段。"""

    def __init__(self, n_status: int, str_code: str, str_message: str) -> None:
        self.status_code = n_status
        self.headers = {"X-Request-ID": "req-" + str(n_status)}
        self.text = ""
        self.request = types.SimpleNamespace(method="POST", path_url="/v1/uploads")
        self._js = {"error": {"code": str_code, "message": str_message,
                              "request_id": self.headers["X-Request-ID"]}}

    def json(self):
        return self._js


def test_node_not_member_maps_to_terminal_exception(fake_server, make_client):
    """503 node_not_member → SpNodeNotMemberError（不可重试），不是通用的 SpUnavailableError。"""

    fake_server.state.add_failure(
        "POST", r"^/v1/uploads$", 503, n_times=10, opt_code="node_not_member")
    client = make_client(fake_server)
    with pytest.raises(SpNodeNotMemberError) as exc_info:
        client.create_upload(10, _sha256(b"0123456789"))

    exc = exc_info.value
    assert exc.opt_status == 503
    assert exc.opt_code == "node_not_member"
    assert exc.b_retryable is False
    # 不能是可重试的 503 分类：调用方据此才能把"重试没意义"与"稍后再试"分开。
    assert not isinstance(exc, SpUnavailableError)
    # 可读：必须说清是"被移出集群成员"，而不是裸露的 HTTP 状态。
    assert "移出" in str(exc)


def test_node_not_member_consumes_no_retry_budget(fake_server, make_client):
    """终态不消耗重试预算：注入 10 次同样失败，客户端只发一次请求。"""

    fake_server.state.add_failure(
        "POST", r"^/v1/uploads$", 503, n_times=10, opt_code="node_not_member")
    client = make_client(fake_server)
    with pytest.raises(SpNodeNotMemberError):
        client.create_upload(10, _sha256(b"0123456789"))
    assert len(fake_server.state.find_requests("POST", r"^/v1/uploads$")) == 1


def test_node_not_member_code_dominates_status_and_is_not_retryable():
    """即使服务端给的状态不是 503，该业务码仍按终态处理（码优先于状态）。"""

    exc = error_from_response(
        _StubResponse(409, "node_not_member", "本节点已被移出集群成员，不再接受该请求"))
    assert isinstance(exc, SpNodeNotMemberError)
    assert exc.b_retryable is False
    assert is_retryable_error(exc) is False

    n_calls = {"n": 0}

    def _op():
        n_calls["n"] += 1
        raise exc

    policy = RetryPolicy(n_max_retries=5, d_base_delay=0.01, d_max_delay=0.01,
                         d_jitter_ratio=0.0, fn_sleep=lambda d: None)
    with pytest.raises(SpNodeNotMemberError):
        policy.run(_op)
    assert n_calls["n"] == 1


def test_other_503_still_retried(fake_server, make_client):
    """回归守护：其它 503 仍按既有策略重试（本次改动只针对该业务码）。"""

    fake_server.state.add_failure(
        "POST", r"^/v1/uploads$", 503, n_times=2, opt_code="database_unavailable",
        opt_retry_after="0")
    client = make_client(fake_server)
    session = client.create_upload(10, _sha256(b"0123456789"))
    assert session.n_size == 10
    assert len(fake_server.state.find_requests("POST", r"^/v1/uploads$")) == 3


def test_unavailable_exception_shape_unchanged():
    """回归守护：503 的默认分类仍是可重试的 SpUnavailableError。"""

    exc = error_from_response(_StubResponse(503, "database_unavailable", "写入未达多数派"))
    assert isinstance(exc, SpUnavailableError)
    assert isinstance(exc, SpApiError)
    assert exc.b_retryable is True


def test_node_not_member_exported_from_package():
    """公开导出：调用方只 import sp_client 也能精确捕获。"""

    assert sp_client.SpNodeNotMemberError is SpNodeNotMemberError
    assert "SpNodeNotMemberError" in sp_client.__all__
