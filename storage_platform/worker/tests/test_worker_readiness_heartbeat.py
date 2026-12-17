"""QC Worker 就绪心跳（Phase A）的聚焦测试。

覆盖：
- 显式 opt-in 与程序登录门控；默认关闭。
- 请求只发送 `{capabilities}`，不发送项目/用户覆盖；旧服务端 404。
- 401 复用一次共享续期并重放；网络错误不重试放大。
- 独立线程可发送、可快速停止；404/405 只停用一次；瞬时错误被包含。
- 不启动真实服务端，不使用 `sleep`。
"""

from __future__ import annotations

import threading

import pytest
import requests

from fake_server import FakeStorageServer
from sp_worker.api import TaskApiError, TaskClient
from sp_worker.runner import (WorkerRunner, is_qc_readiness_heartbeat_enabled,
                              k_qc_readiness_heartbeat_min_seconds,
                              k_qc_readiness_heartbeat_seconds)

k_project = "p" * 32
k_token = "test-token"


def _make_runner(**kwargs) -> WorkerRunner:
    """构造不连接网络的 Runner；默认可就绪心跳已 opt-in。"""
    kwargs.setdefault("b_qc_readiness_heartbeat", True)
    kwargs.setdefault("fn_refresh_session", lambda: "new-token")
    return WorkerRunner("http://127.0.0.1:1", k_token, k_project,
                        str_worker_id="w-ready", n_poll_seconds=0.1, **kwargs)


class _FakeHeartbeatTasks:
    """可控制返回/异常的独立就绪心跳客户端替身。"""

    def __init__(self, opt_exc=None, opt_event=None):
        self.m_opt_exc = opt_exc
        self.m_opt_event = opt_event
        self.m_vCalls = []

    def worker_heartbeat(self, js_capabilities):
        self.m_vCalls.append(js_capabilities)
        if self.m_opt_event is not None:
            self.m_opt_event.set()
        if self.m_opt_exc is not None:
            raise self.m_opt_exc
        return None


def test_qc_readiness_opt_in_is_exactly_one_and_requires_program_login():
    """只有显式 1 且具备用户名/密码程序登录时才启用。"""
    assert is_qc_readiness_heartbeat_enabled("1", True) is True
    assert is_qc_readiness_heartbeat_enabled("1", False) is False
    assert is_qc_readiness_heartbeat_enabled("true", True) is False
    assert is_qc_readiness_heartbeat_enabled("0", True) is False
    assert is_qc_readiness_heartbeat_enabled("", True) is False


def test_off_by_default_and_without_program_login():
    """默认关闭；即使调用方传入 True，没有续期回调也不创建客户端。"""
    runner = _make_runner(b_qc_readiness_heartbeat=False)
    assert runner.m_qc_readiness_tasks is None
    runner._start_qc_readiness_heartbeat()
    assert not runner.m_thread_qc_readiness.is_alive()
    runner.stop()

    runner = _make_runner(fn_refresh_session=None)
    assert runner.m_qc_readiness_tasks is None
    assert runner.m_b_qc_readiness_heartbeat is False


def test_heartbeat_interval_is_not_more_frequent_than_thirty_seconds():
    """默认 31s，且下限钳制到 30s。"""
    assert k_qc_readiness_heartbeat_seconds == 31.0
    assert k_qc_readiness_heartbeat_min_seconds == 30.0
    runner = _make_runner(n_qc_readiness_heartbeat_seconds=1.0)
    assert runner.m_n_qc_readiness_heartbeat_seconds == 30.0


def test_worker_heartbeat_body_is_capabilities_only(monkeypatch):
    """路径固定，正文只有 capabilities，不含 worker_id/project/user 覆盖。"""
    client = TaskClient("http://127.0.0.1:1", k_token)
    v_calls = []

    def _fake_request(str_method, str_path, js_body=None, b_retry=False, n_retries=3):
        v_calls.append({"method": str_method, "path": str_path, "body": js_body,
                        "retry": b_retry})
        return 204, None

    monkeypatch.setattr(client, "_request", _fake_request)
    js_caps = {"modes": ["annotated_multimodal_v1"], "converters": []}

    client.worker_heartbeat(js_caps)

    assert v_calls == [{"method": "POST", "path": "/v1/quality/worker-heartbeat",
                        "body": {"capabilities": js_caps}, "retry": False}]
    assert "worker_id" not in v_calls[0]["body"]
    assert "project_id" not in v_calls[0]["body"]
    assert "user_id" not in v_calls[0]["body"]


def test_worker_heartbeat_rejects_non_object_capabilities():
    """能力声明必须是对象，不能把任意值塞进请求体。"""
    client = TaskClient("http://127.0.0.1:1", k_token)
    with pytest.raises(ValueError):
        client.worker_heartbeat("not-an-object")


def test_worker_heartbeat_old_server_404_records_actual_request():
    """真实 HTTP 打到旧服务端：404 且请求路径记录可查，无查询覆盖。"""
    with FakeStorageServer() as server:
        client = TaskClient(server.endpoint, k_token)
        with pytest.raises(TaskApiError) as exc_info:
            client.worker_heartbeat({"modes": [], "converters": []})
        assert exc_info.value.n_status == 404
        v_requests = server.state.find_requests(
            "POST", r"/v1/quality/worker-heartbeat")
        assert len(v_requests) == 1
        assert v_requests[0]["query"] == {}
        assert v_requests[0]["n_body"] > 0


def test_worker_heartbeat_401_reuses_one_shared_refresh(monkeypatch):
    """401 只复用共享续期一次，并用新 Bearer 重放一次；不重复发送实际心跳。"""
    class _Response:
        def __init__(self, n_status: int) -> None:
            self.status_code = n_status
            self.text = ""

        def json(self):
            return {}

    v_headers = []

    def _fake_request(str_method, str_url, json=None, headers=None, timeout=None):
        v_headers.append(dict(headers or {}))
        return _Response(401 if len(v_headers) == 1 else 204)

    monkeypatch.setattr("sp_worker.api.requests.request", _fake_request)
    v_refresh = []

    def _refresher(opt_used_token):
        v_refresh.append(opt_used_token)
        return "new-token"

    client = TaskClient("http://127.0.0.1:1", "old-token",
                        fn_token_provider=lambda: "old-token",
                        fn_token_refresher=_refresher)
    client.worker_heartbeat({"modes": []})

    assert v_refresh == ["old-token"]
    assert len(v_headers) == 2
    assert v_headers[0]["Authorization"] == "Bearer old-token"
    assert v_headers[1]["Authorization"] == "Bearer new-token"


def test_worker_heartbeat_network_error_does_not_retry(monkeypatch):
    """网络错误不重试放大；一次请求后按原错误返回。"""
    n_calls = {"n": 0}

    def _fake_request(*args, **kwargs):
        n_calls["n"] += 1
        raise requests.RequestException("boom")

    monkeypatch.setattr("sp_worker.api.requests.request", _fake_request)
    client = TaskClient("http://127.0.0.1:1", k_token)

    with pytest.raises(TaskApiError) as exc_info:
        client.worker_heartbeat({"modes": []})
    assert exc_info.value.n_status == 0
    assert n_calls["n"] == 1


def test_readiness_thread_sends_once_and_stops_without_delay():
    """独立线程首个周期发送；stop 只发信号，线程在事件等待处立即退出。"""
    runner = _make_runner()
    ev_called = threading.Event()
    fake_tasks = _FakeHeartbeatTasks(opt_event=ev_called)
    runner.m_qc_readiness_tasks = fake_tasks

    runner._start_qc_readiness_heartbeat()
    assert ev_called.wait(timeout=2.0)
    runner.stop()
    runner.m_thread_qc_readiness.join(timeout=2.0)

    assert not runner.m_thread_qc_readiness.is_alive()
    assert runner.m_thread_qc_readiness.daemon is True
    assert len(fake_tasks.m_vCalls) == 1
    assert "converters" in fake_tasks.m_vCalls[0]


def test_readiness_thread_404_disables_for_process_once():
    """404/405 只停用一次，不重启线程。"""
    runner = _make_runner()
    ev_called = threading.Event()
    fake_tasks = _FakeHeartbeatTasks(
        opt_exc=TaskApiError("old server", 404, "not_found"),
        opt_event=ev_called)
    runner.m_qc_readiness_tasks = fake_tasks

    runner._start_qc_readiness_heartbeat()
    assert ev_called.wait(timeout=2.0)
    runner.m_thread_qc_readiness.join(timeout=2.0)

    assert runner.m_b_qc_readiness_unsupported is True
    assert len(fake_tasks.m_vCalls) == 1
    runner._start_qc_readiness_heartbeat()
    assert not runner.m_thread_qc_readiness.is_alive()
    runner.stop()


def test_readiness_transient_errors_are_contained():
    """429/503/网络/未知异常只记录并延后，不抛给任务循环、不停用。"""
    runner = _make_runner()
    v_calls = []

    class _Tasks:
        m_opt_exc = None

        def worker_heartbeat(self, js_capabilities):
            v_calls.append(js_capabilities)
            raise self.m_opt_exc

    fake_tasks = _Tasks()
    runner.m_qc_readiness_tasks = fake_tasks
    for exc in (TaskApiError("rate", 429, "rate_limited"),
                TaskApiError("unavailable", 503, "service_unavailable"),
                TaskApiError("network", 0, ""),
                RuntimeError("boom")):
        fake_tasks.m_opt_exc = exc
        runner._send_qc_readiness_once()
        assert runner.m_b_qc_readiness_unsupported is False

    assert len(v_calls) == 4
    runner.stop()


def test_stop_returns_while_readiness_request_is_blocked():
    """关闭不等待独立心跳网络请求；释放后线程自行退出。"""
    runner = _make_runner()
    ev_entered = threading.Event()
    ev_release = threading.Event()

    class _BlockingTasks:
        def worker_heartbeat(self, js_capabilities):
            ev_entered.set()
            ev_release.wait(timeout=5.0)
            return None

    runner.m_qc_readiness_tasks = _BlockingTasks()
    runner._start_qc_readiness_heartbeat()
    assert ev_entered.wait(timeout=2.0)

    ev_stopped = threading.Event()

    def _stop() -> None:
        runner.stop()
        ev_stopped.set()

    thread_stop = threading.Thread(target=_stop)
    thread_stop.start()
    assert ev_stopped.wait(timeout=1.0)
    assert ev_release.is_set() is False

    ev_release.set()
    runner.m_thread_qc_readiness.join(timeout=2.0)
    thread_stop.join(timeout=1.0)
    assert not runner.m_thread_qc_readiness.is_alive()
