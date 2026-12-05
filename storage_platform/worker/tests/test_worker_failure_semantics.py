"""Worker 失败语义回归：隔离失效停 Worker、停止请求取消在飞转换、心跳容忍瞬时失败。

三条语义都关系到"租约/隔离边界被误判时的后果"：

- 沙箱能力失效时逐个任务 `fail` 会把队列一条条毒化，且 Worker 继续以"隔离已生效"
  的假设领取任务 → 必须停止领取并让进程非零退出（由 systemd 判定重启）；
- SIGTERM 只置 `m_b_stop` 不会终止正在跑的转换子进程（`_cancelled` 只看 `m_b_abort`），
  停机要等硬超时（最长 30 分钟）→ 停止请求必须同时取消在飞转换；
- 心跳单次失败即 abort 会让一次网络抖动作废整段长转换 → 允许连续失败重试，但"不再
  续租就不能继续写"必须保留（连续失败上限或本地租约截止）。

本模块用替身 TaskClient 直接驱动 `WorkerRunner`，不依赖服务端。
"""

from __future__ import annotations

import threading
import time

import pytest

from sp_worker import runner as runner_module


def _make_runner():
    return runner_module.WorkerRunner("http://127.0.0.1:1", "test-token", "p" * 32)


class _StubTasks:
    """任务面替身：心跳前 m_n_failures 次抛异常，之后成功；claim 恒为空。"""

    def __init__(self, n_failures: int = 0, n_cancel_after: int = -1) -> None:
        self.m_n_failures = n_failures
        self.m_n_cancel_after = n_cancel_after
        self.m_n_calls = 0
        self.m_n_fail_calls = 0

    def heartbeat(self, str_task_id, str_worker_id, n_progress):
        self.m_n_calls += 1
        if self.m_n_calls <= self.m_n_failures:
            raise RuntimeError("瞬时网络错误")
        return {"cancel_requested": self.m_n_cancel_after > 0
                and self.m_n_calls >= self.m_n_cancel_after}

    def claim(self, str_worker_id, js_capabilities=None):
        return None

    def fail(self, str_task_id, str_worker_id, str_error):
        self.m_n_fail_calls += 1
        return {}


def _wait_until(fn_condition, d_timeout_seconds: float = 5.0) -> bool:
    tp_deadline = time.monotonic() + d_timeout_seconds
    while time.monotonic() < tp_deadline:
        if fn_condition():
            return True
        time.sleep(0.02)
    return fn_condition()


def test_heartbeat_tolerates_transient_failure():
    """单次心跳失败不中止任务：内核允许连续失败重试，成功即清零。"""
    runner = _make_runner()
    tasks = _StubTasks(n_failures=1)
    runner.m_tasks = tasks
    runner.m_n_heartbeat_seconds = 0.05
    runner._start_heartbeat("t" * 8)
    try:
        assert _wait_until(lambda: tasks.m_n_calls >= 3), tasks.m_n_calls
        assert not runner.m_b_abort.is_set(), "单次心跳失败不应中止任务"
    finally:
        runner._stop_heartbeat()


def test_heartbeat_aborts_after_consecutive_failures():
    """连续失败达到上限即中止：不再续租就不能继续写（租约会被回收）。"""
    runner = _make_runner()
    tasks = _StubTasks(n_failures=99)
    runner.m_tasks = tasks
    # 心跳周期取小值让失败快速累积；本地租约截止（≥1s）不会先于 3 次失败触发。
    runner.m_n_heartbeat_seconds = 0.05
    runner._start_heartbeat("t" * 8)
    try:
        assert _wait_until(runner.m_b_abort.is_set), "连续心跳失败必须置 abort"
        assert tasks.m_n_calls == runner_module.k_heartbeat_max_consecutive_failures
    finally:
        runner._stop_heartbeat()


def test_heartbeat_aborts_immediately_when_lease_lost():
    """404/409 是"租约已被回收"的确定结论：不重试，立即中止。"""
    runner = _make_runner()

    class _LostTasks:
        m_n_calls = 0

        def heartbeat(self, str_task_id, str_worker_id, n_progress):
            self.m_n_calls += 1
            raise runner_module.TaskApiError("心跳失败 HTTP 409", 409, "lease_lost")

    tasks = _LostTasks()
    runner.m_tasks = tasks
    runner.m_n_heartbeat_seconds = 0.05
    runner._start_heartbeat("t" * 8)
    try:
        assert _wait_until(runner.m_b_abort.is_set)
        assert tasks.m_n_calls == 1, "租约丢失必须一次中止，不做无意义重试"
    finally:
        runner._stop_heartbeat()


def test_stop_cancels_inflight_conversion():
    """SIGTERM（stop()）必须同时置当前任务 abort，让转换子进程被 killpg。"""
    runner = _make_runner()
    runner.m_b_abort = threading.Event()
    runner.stop()
    assert runner.m_b_stop.is_set()
    assert runner.m_b_abort.is_set(), "停止请求必须取消在飞转换"
    # _cancelled/_check_abort 的判据就是 m_b_abort：这里应抛 WorkerAborted。
    with pytest.raises(runner_module.WorkerAborted):
        runner._check_abort()


def test_start_heartbeat_after_stop_keeps_abort():
    """停止请求先到、心跳后启动：新事件必须继承停止状态（否则换上来的事件是空的）。"""
    runner = _make_runner()
    runner.stop()
    runner.m_tasks = _StubTasks()
    runner._start_heartbeat("t" * 8)
    try:
        assert runner.m_b_abort.is_set()
    finally:
        runner._stop_heartbeat()


def test_run_forever_propagates_sandbox_failure_without_failing_task(monkeypatch):
    """隔离失效：向上传播并停止领取，不把任务标 FAILED（避免逐条毒化队列）。"""
    runner = _make_runner()
    tasks = _StubTasks()

    def _claim(str_worker_id, js_capabilities=None):
        return {"task_id": "t1"}

    tasks.claim = _claim
    runner.m_tasks = tasks
    monkeypatch.setattr(runner_module, "harden_parent_process", lambda: None)
    monkeypatch.setattr(runner_module, "ensure_isolation_ready", lambda: None)
    monkeypatch.setattr(runner, "_process",
                        lambda js_task: (_ for _ in ()).throw(
                            runner_module.WorkerSandboxError("隔离失效")))

    with pytest.raises(runner_module.WorkerSandboxError):
        runner.run_forever()
    assert tasks.m_n_fail_calls == 0, "隔离失效不是任务失败，不得回报 fail"
    assert runner.m_b_stop.is_set(), "隔离失效必须停止领取新任务"


def test_run_forever_fails_task_on_converter_error(monkeypatch):
    """普通 ConverterError 仍是"任务失败"语义：回报 fail 后继续主循环。"""
    runner = _make_runner()
    tasks = _StubTasks()
    tasks.claim = lambda str_worker_id, js_capabilities=None: {"task_id": "t1"}
    runner.m_tasks = tasks
    monkeypatch.setattr(runner_module, "harden_parent_process", lambda: None)
    monkeypatch.setattr(runner_module, "ensure_isolation_ready", lambda: None)

    def _process(js_task):
        runner.stop()  # 让主循环在处理完这一个任务后退出
        raise runner_module.ConverterError("转换器异常")

    monkeypatch.setattr(runner, "_process", _process)
    runner.run_forever()
    assert tasks.m_n_fail_calls == 1


def test_cli_exits_nonzero_when_sandbox_fails_midrun(monkeypatch):
    """运行期隔离失效必须非零退出（systemd 据此判定重启），不是静默继续领任务。"""
    import sp_worker.__main__ as cli
    from sp_worker import sandbox

    monkeypatch.setenv("SP_TOKEN", "test-token")
    monkeypatch.setattr(sandbox, "harden_parent_process", lambda: None)
    monkeypatch.setattr(sandbox, "ensure_isolation_ready", lambda: None)

    def _run_forever(self):
        raise sandbox.WorkerSandboxError("运行期隔离失效")

    monkeypatch.setattr(runner_module.WorkerRunner, "run_forever", _run_forever)
    n_rc = cli.main(["--endpoint", "http://127.0.0.1:1", "--project", "p" * 32])
    assert n_rc != 0
