"""WorkerRunner 全流程单元测试：领取 → 下载 → 转换 → 上传 → 自动发布 → 回报（§3.3/§5.2）。

使用 python/tests/fake_server.py 的假平台（数据面 + 任务面），不需要真实服务端；
转换器用测试内注册的桩，隔离真实转换逻辑。
"""

from __future__ import annotations

import os
import shutil
import tempfile
import threading
import time
from pathlib import Path

import pytest

from fake_server import FakeStorageServer
from sp_client.client import StorageClient
from sp_client.errors import SpError
from sp_client.manifest import build_manifest

from sp_worker import runner as runner_module
from sp_worker.api import TaskApiError, TaskClient
from sp_worker.converters import Converter, ConverterError
from sp_worker.runner import WorkerAborted, WorkerRunner

k_project = "p" * 32
k_token = "test-token"


class StubConverter(Converter):
    """确定性桩转换器：annotation 条目重写为固定内容，raw 条目按原 Blob 携带。"""

    name = "stub"
    version = "9.9.9"

    def convert(self, v_entries, path_input_dir, path_output_dir, js_parameters):
        path_output_dir.mkdir(parents=True, exist_ok=True)
        v_output = []
        for js_entry in v_entries:
            if js_entry.get("role") == "raw":
                v_output.append({"path": js_entry["path"], "role": "raw",
                                 "source": "carry", "blob_id": js_entry["blob_id"]})
                continue
            dst = path_output_dir / js_entry["path"]
            dst.parent.mkdir(parents=True, exist_ok=True)
            dst.write_text("converted\n", encoding="utf-8")
            v_output.append({"path": js_entry["path"], "role": "annotation",
                             "source": "converted", "local_path": str(dst)})
        return v_output


class FailingConverter(StubConverter):
    name = "boom"

    def convert(self, v_entries, path_input_dir, path_output_dir, js_parameters):
        raise ConverterError("转换器内部错误")


class HangingConverter(StubConverter):
    """挂死转换器：转换调用永不返回，用于验证硬超时能真正终止转换（§4.3）。"""

    name = "hang"

    def convert(self, v_entries, path_input_dir, path_output_dir, js_parameters):
        import time as _time

        _time.sleep(3600)


class CrashingConverter(StubConverter):
    """崩溃转换器：子进程直接退出，模拟段错误类异常。"""

    name = "crash"

    def convert(self, v_entries, path_input_dir, path_output_dir, js_parameters):
        import os as _os

        _os._exit(3)


class SigtermIgnoringGrandchildConverter(StubConverter):
    """派生"忽略 SIGTERM 的孙进程"（ffmpeg 一类）后挂死的转换器。

    孙进程不新建 session，因此留在转换子进程自己的进程组里；它把自身 pid 写到任务
    参数指定的文件，供测试断言清理结果。任务超时/取消后它必须随整个进程组一起消失。
    """

    name = "spawn_grandchild"

    def convert(self, v_entries, path_input_dir, path_output_dir, js_parameters):
        import subprocess as _subprocess
        import sys as _sys
        import time as _time

        str_marker = str(js_parameters["grandchild_marker_file"])
        _subprocess.Popen([
            _sys.executable, "-c",
            "import os, signal, time\n"
            "signal.signal(signal.SIGTERM, signal.SIG_IGN)\n"
            f"open({str_marker!r}, 'w', encoding='utf-8').write(str(os.getpid()))\n"
            "time.sleep(3600)\n",
        ])
        # 等孙进程写好 pid 再挂死：否则"超时先到、孙进程还没起来"会让用例假通过，
        # 也会让启动慢的机器上偶发失败。
        tp_deadline = _time.monotonic() + 30.0
        while not Path(str_marker).is_file() and _time.monotonic() < tp_deadline:
            _time.sleep(0.02)
        _time.sleep(3600)


@pytest.fixture(autouse=True)
def _register_stub_converters():
    from sp_worker.converters import _REGISTRY

    _REGISTRY[StubConverter.name] = StubConverter()
    _REGISTRY[FailingConverter.name] = FailingConverter()
    _REGISTRY[HangingConverter.name] = HangingConverter()
    _REGISTRY[CrashingConverter.name] = CrashingConverter()
    _REGISTRY[SigtermIgnoringGrandchildConverter.name] = SigtermIgnoringGrandchildConverter()
    yield
    for str_name in (StubConverter.name, FailingConverter.name, HangingConverter.name,
                     CrashingConverter.name, SigtermIgnoringGrandchildConverter.name):
        _REGISTRY.pop(str_name, None)


@pytest.fixture()
def client(fake_server, tmp_path):
    with StorageClient(fake_server.endpoint, k_token, str_project=k_project,
                       path_state_dir=str(tmp_path / "state")) as instance:
        yield instance


def _make_client(fake_server, tmp_path):
    return StorageClient(fake_server.endpoint, k_token, str_project=k_project,
                         path_state_dir=str(tmp_path / "state"))


def _make_runner(fake_server, n_lease_hint: int = 600) -> WorkerRunner:
    return WorkerRunner(fake_server.endpoint, k_token, k_project,
                        str_worker_id="w-test", n_poll_seconds=0.2,
                        n_lease_seconds_hint=n_lease_hint)


def _claim(fake_server, str_task: str, str_worker: str = "w-test") -> None:
    """模拟服务端领取语义：QUEUED → RUNNING 并登记 worker_id（run_forever 的前置）。"""
    fake_server.state.set_task_state(str_task, "RUNNING")
    with fake_server.state.mtx:
        assert fake_server.state.conversions[str_task]["state"] == "RUNNING"
        fake_server.state.conversions[str_task]["worker_id"] = str_worker


def _publish_input(fake_server, client) -> tuple[str, int]:
    """发布一个 raw + annotation 输入包，返回 (package_id, version)。"""
    fake_server.state.blobs["b" * 32] = b"raw-session-data"
    fake_server.state.blobs["c" * 32] = b'{"b": 1}\n'
    pkg = client.create_package()
    ver = client.create_version(pkg.str_package_id, 0)
    js_manifest = build_manifest(
        [{"path": "raw/session.bin", "role": "raw", "blob_id": "b" * 32},
         {"path": "annotations/labels.jsonl", "role": "annotation", "blob_id": "c" * 32}],
        opt_device="d1", opt_task="t1")
    res = client.set_manifest(pkg.str_package_id, ver.n_version, js_manifest)
    client.publish_version(pkg.str_package_id, ver.n_version, res.str_manifest_digest)
    return pkg.str_package_id, ver.n_version


def test_runner_happy_path(fake_server, client, tmp_path):
    """成功路径：下载 → 转换 → 上传 → 新包自动发布（source 指向输入）→ 回报 SUCCEEDED。"""
    str_pkg, n_ver = _publish_input(fake_server, client)
    str_task = fake_server.state.add_task("stub", str_pkg, n_ver)
    _claim(fake_server, str_task)

    runner = _make_runner(fake_server)
    runner._process(fake_server.state.get_task(str_task))

    js_task = fake_server.state.get_task(str_task)
    assert js_task["state"] == "SUCCEEDED"
    assert js_task["result_package_id"] and js_task["result_version"] >= 1
    assert js_task["converter_version"] == "9.9.9"

    # 输出包：新包、source 指向输入版本、raw 携带原 Blob、标注为转换产物。
    js_version = client.get_version(js_task["result_package_id"], js_task["result_version"])
    assert js_version.str_state == "PUBLISHED"
    assert js_version.opt_source == {"package_id": str_pkg, "version": n_ver}
    map_entries = {js["path"]: js for js in js_version.opt_manifest["entries"]}
    assert map_entries["raw/session.bin"]["blob_id"] == "b" * 32  # carry 不复制
    assert map_entries["annotations/labels.jsonl"]["blob_id"] != "c" * 32

    # 第二个任务走完整流程仍成功（发布头推进后 expected_parent 语义成立）。
    str_task2 = fake_server.state.add_task("stub", str_pkg, n_ver)
    _claim(fake_server, str_task2)
    runner2 = _make_runner(fake_server)
    runner2._process(fake_server.state.get_task(str_task2))
    assert fake_server.state.get_task(str_task2)["state"] == "SUCCEEDED"
    _ = tmp_path


def test_process_starts_heartbeat_before_first_preread(fake_server, monkeypatch):
    """领取后第一次预读（get_version）之前心跳必须已经启动并续租。

    旧实现先读版本、逐集读审核记录、查标注者，最后才启动心跳；多集包或服务变慢时
    预读可超过租约，任务被重派而原 Worker 仍在准备。
    """
    runner = _make_runner(fake_server)
    ev_heartbeat = threading.Event()

    class _Tasks:
        def heartbeat(self, *args, **kwargs):
            ev_heartbeat.set()
            return {"cancel_requested": False,
                    "server_now_ms": 0, "lease_expires_ms": 1_000_000}

        def fail(self, *args, **kwargs):
            raise AssertionError("不应走到失败回报")

    runner.m_tasks = _Tasks()  # type: ignore[assignment]

    class _Stop(Exception):
        pass

    class _ProbeClient:
        def __init__(self, *args, **kwargs):
            pass

        def __enter__(self):
            return self

        def __exit__(self, *args):
            return False

        def get_version(self, *args, **kwargs):
            assert ev_heartbeat.wait(2.0), "心跳未在第一次预读前启动"
            raise _Stop

    monkeypatch.setattr(runner_module, "StorageClient", _ProbeClient)
    js_task = {"task_id": "a" * 32, "converter": "stub",
               "source_package_id": "b" * 32, "source_version": 1,
               "parameters": {}}
    with pytest.raises(_Stop):
        runner._process(js_task)
    # 早退路径也必须停止心跳，不把续租带到下一个任务。
    assert not runner.m_thread_heartbeat.is_alive()


def test_process_heartbeat_covers_early_converter_failure(fake_server, monkeypatch):
    """转换器查不到就早退时，心跳同样从领取起已启动并在早退清理中停止。"""
    runner = _make_runner(fake_server)
    calls: list = []

    class _Tasks:
        def fail(self, str_task_id, str_worker, str_error):
            calls.append(("fail", str_task_id, str_error))
            return {"state": "FAILED"}

    runner.m_tasks = _Tasks()  # type: ignore[assignment]
    monkeypatch.setattr(runner, "_start_heartbeat",
                        lambda *a, **k: calls.append("start"))
    monkeypatch.setattr(runner, "_stop_heartbeat", lambda: calls.append("stop"))
    js_task = {"task_id": "a" * 32, "converter": "missing-converter",
               "source_package_id": "b" * 32, "source_version": 1,
               "parameters": {}}
    runner._process(js_task)
    assert calls[0] == "start"
    assert calls[-1] == "stop"
    assert [c for c in calls if isinstance(c, tuple)][0][0] == "fail"


def test_runner_binds_actual_version_and_manifest_digest(fake_server, client, monkeypatch):
    str_pkg, n_ver = _publish_input(fake_server, client)
    str_task = fake_server.state.add_task("stub", str_pkg, n_ver)
    _claim(fake_server, str_task)
    js_task = fake_server.state.get_task(str_task)
    js_task["parameters"] = {"source_package_id": "forged", "source_version": 999,
                             "manifest_digest": "forged"}
    captured = {}
    original = runner_module.run_converter_in_subprocess

    def capture(*args, **kwargs):
        captured.update(args[4])
        return original(*args, **kwargs)

    monkeypatch.setattr(runner_module, "run_converter_in_subprocess", capture)
    _make_runner(fake_server)._process(js_task)
    assert fake_server.state.get_task(str_task)["state"] == "SUCCEEDED"
    assert captured["source_package_id"] == str_pkg
    assert captured["source_version"] == n_ver
    assert captured["manifest_digest"] == client.get_version(str_pkg, n_ver).opt_manifest_digest
    assert captured["manifest_digest"] != "forged"


def test_runner_reports_failure_when_converter_raises(fake_server, client):
    """转换器抛 ConverterError → fail 回报 → 服务端记 FAILED，不创建输出包。"""
    str_pkg, n_ver = _publish_input(fake_server, client)
    str_task = fake_server.state.add_task("boom", str_pkg, n_ver)
    _claim(fake_server, str_task)
    n_packages_before = len(fake_server.state.packages)

    runner = _make_runner(fake_server)
    runner._process(fake_server.state.get_task(str_task))

    js_task = fake_server.state.get_task(str_task)
    assert js_task["state"] == "FAILED"
    assert "转换器内部错误" in js_task["error"]
    assert len(fake_server.state.packages) == n_packages_before


def test_runner_reports_failure_for_unknown_converter(fake_server, client):
    """未注册的转换器名：直接 fail 回报，任务不悬空。"""
    str_pkg, n_ver = _publish_input(fake_server, client)
    str_task = fake_server.state.add_task("no-such-converter", str_pkg, n_ver)
    _claim(fake_server, str_task)

    runner = _make_runner(fake_server)
    runner._process(fake_server.state.get_task(str_task))

    js_task = fake_server.state.get_task(str_task)
    assert js_task["state"] == "FAILED"
    assert "no-such-converter" in js_task["error"]


def test_runner_reports_failure_for_unpublished_input(fake_server, tmp_path):
    """输入版本不是 PUBLISHED（草稿）→ fail 回报（§4.3 输入必须可访问）。"""
    fake_server.state.blobs["d" * 32] = b"x"
    with _make_client(fake_server, tmp_path) as client:
        pkg = client.create_package()
        ver = client.create_version(pkg.str_package_id, 0)  # 草稿，不发布
        client.set_manifest(pkg.str_package_id, ver.n_version, build_manifest(
            [{"path": "raw/a.bin", "role": "raw", "blob_id": "d" * 32}]))
    str_task = fake_server.state.add_task("stub", pkg.str_package_id, ver.n_version)
    _claim(fake_server, str_task)

    runner = _make_runner(fake_server)
    runner._process(fake_server.state.get_task(str_task))

    js_task = fake_server.state.get_task(str_task)
    assert js_task["state"] == "FAILED"
    assert "不可转换" in js_task["error"]


def test_runner_heartbeat_sees_cancel_and_aborts(fake_server, tmp_path):
    """停止请求经心跳传递：cancel_requested=true → abort → 回报被记为 CANCELED（§4.2）。"""
    fake_server.state.blobs["e" * 32] = b"raw"
    with _make_client(fake_server, tmp_path) as client:
        pkg = client.create_package()
        ver = client.create_version(pkg.str_package_id, 0)
        res = client.set_manifest(pkg.str_package_id, ver.n_version, build_manifest(
            [{"path": "raw/a.bin", "role": "raw", "blob_id": "e" * 32}]))
        client.publish_version(pkg.str_package_id, ver.n_version, res.str_manifest_digest)
    str_task = fake_server.state.add_task("stub", pkg.str_package_id, ver.n_version)

    runner = _make_runner(fake_server, n_lease_hint=3)  # 心跳周期 1s
    runner._start_heartbeat(str_task)
    try:
        # 模拟任务已被该 Worker 领取后，服务端收到停止请求。
        _claim(fake_server, str_task, runner.m_str_worker_id)
        with fake_server.state.mtx:
            fake_server.state.conversions[str_task]["cancel_requested"] = True
        tp_deadline = time.monotonic() + 5.0
        while time.monotonic() < tp_deadline and not runner.m_b_abort.is_set():
            time.sleep(0.05)
        assert runner.m_b_abort.is_set()
        with pytest.raises(WorkerAborted):
            runner._check_abort()
    finally:
        runner._stop_heartbeat()

    # 中止后回报 fail：服务端因 cancel_requested 记 CANCELED。
    runner._fail(str_task, "收到停止请求")
    assert fake_server.state.get_task(str_task)["state"] == "CANCELED"


def test_task_client_complete_and_lost(fake_server, tmp_path):
    """complete 成功回报；任务不在手中时 409 → LOST，不盲目重报（§7）。"""
    fake_server.state.blobs["1" * 32] = b"x"
    with _make_client(fake_server, tmp_path) as client:
        pkg = client.create_package()
        ver = client.create_version(pkg.str_package_id, 0)
        res = client.set_manifest(pkg.str_package_id, ver.n_version, build_manifest(
            [{"path": "raw/a.bin", "role": "raw", "blob_id": "1" * 32}]))
        client.publish_version(pkg.str_package_id, ver.n_version, res.str_manifest_digest)

    tasks = TaskClient(fake_server.endpoint, k_token)
    str_task = fake_server.state.add_task("stub", pkg.str_package_id, ver.n_version)
    # 模拟本 Worker 领取后回报完成。
    _claim(fake_server, str_task, "w1")
    js = tasks.complete(str_task, "w1", pkg.str_package_id, ver.n_version, "1.0")
    assert js["state"] == "SUCCEEDED"
    assert js["result_package_id"] == pkg.str_package_id

    # 任务已被租约回收（回到 QUEUED）→ 409 invalid_state → LOST。
    str_task2 = fake_server.state.add_task("stub", pkg.str_package_id, ver.n_version)
    js_lost = tasks.complete(str_task2, "w1", pkg.str_package_id, 1, "1.0")
    assert js_lost == {"state": "LOST"}

    # 服务端不可达 → TaskApiError（claim 的不重试语义由 Runner 处理）。
    dead = TaskClient("http://127.0.0.1:1", k_token, n_timeout=0.2)
    with pytest.raises(TaskApiError):
        dead.claim("w-x")


def test_claim_is_fifo_and_exhausts(fake_server):
    """QUEUED 任务按 FIFO 领取，队列空后返回 None（§4.2）。"""
    str_a = fake_server.state.add_task("stub", "a" * 32, 1)
    str_b = fake_server.state.add_task("stub", "a" * 32, 1)
    tasks = TaskClient(fake_server.endpoint, k_token)
    js_first = tasks.claim("w1")
    js_second = tasks.claim("w1")
    assert js_first["task_id"] == str_a and js_second["task_id"] == str_b
    assert tasks.claim("w1") is None
    assert fake_server.state.get_task(str_a)["attempts"] == 1


# ---------------------------------------------------------------- 转换超时（§4.3）

def test_runner_hanging_converter_times_out_and_fails_task(fake_server, client):
    """挂死的转换器必须被硬超时终止并记 FAILED，而不是让任务永久 RUNNING。

    回归点：转换器若在 Worker 进程内同步执行，心跳线程会一直续租，服务端租约回收
    永远不会触发，任务与 Worker 线程都被永久占用。
    """
    str_pkg, n_ver = _publish_input(fake_server, client)
    str_task = fake_server.state.add_task("hang", str_pkg, n_ver)
    _claim(fake_server, str_task)

    runner = WorkerRunner(fake_server.endpoint, k_token, k_project, str_worker_id="w-test",
                          n_poll_seconds=0.2, n_convert_timeout_seconds=1.5)
    n_packages_before = len(fake_server.state.packages)
    runner._process(fake_server.state.get_task(str_task))

    js_task = fake_server.state.get_task(str_task)
    assert js_task["state"] == "FAILED", js_task
    assert "超时" in js_task["error"], js_task
    # 未自动发布任何输出包。
    assert len(fake_server.state.packages) == n_packages_before


def test_runner_crashing_converter_fails_task_not_worker(fake_server, client):
    """转换器崩溃只让任务 FAILED，Worker 进程本身存活（子进程隔离）。"""
    str_pkg, n_ver = _publish_input(fake_server, client)
    str_task = fake_server.state.add_task("crash", str_pkg, n_ver)
    _claim(fake_server, str_task)

    runner = _make_runner(fake_server)
    runner._process(fake_server.state.get_task(str_task))  # 不应抛出

    js_task = fake_server.state.get_task(str_task)
    assert js_task["state"] == "FAILED", js_task
    assert "退出码" in js_task["error"] or "异常退出" in js_task["error"], js_task


def test_converter_subprocess_leaves_no_lingering_process(fake_server, client):
    """超时终止后不留残余转换子进程。

    断言按 /proc 的 argv 精确匹配 python 转换子进程；不能用 `pgrep -f`——
    它会匹配到命令行里含同样字样的测试进程自身。
    """
    str_pkg, n_ver = _publish_input(fake_server, client)
    str_task = fake_server.state.add_task("hang", str_pkg, n_ver)
    _claim(fake_server, str_task)

    runner = WorkerRunner(fake_server.endpoint, k_token, k_project, str_worker_id="w-test",
                          n_poll_seconds=0.2, n_convert_timeout_seconds=1.5)
    runner._process(fake_server.state.get_task(str_task))

    def _converter_children():
        v_found = []
        for str_pid in os.listdir("/proc"):
            if not str_pid.isdigit():
                continue
            try:
                with open(f"/proc/{str_pid}/cmdline", "rb") as h_cmd:
                    v_argv = [p.decode("utf-8", "replace")
                              for p in h_cmd.read().split(b"\0") if p]
            except OSError:
                continue
            if not v_argv or "python" not in os.path.basename(v_argv[0]):
                continue
            if "sp_worker.converter_child" in v_argv:
                v_found.append(str_pid)
        return v_found

    assert _converter_children() == [], "超时后仍残留转换子进程"


def test_heartbeat_seconds_use_server_clock_not_local(fake_server, monkeypatch):
    """回归：心跳周期只用「服务端到期 - 服务端此刻」，不受本机时钟偏差影响。

    此前是 `lease_expires_ms/1000 - time.time()`：把服务端绝对时间与 Worker 本地钟
    相减，本机慢 180s → 周期 80s、快 180s → 周期 200s，租约被误判过期、任务回收重排。
    """
    runner = _make_runner(fake_server, n_lease_hint=600)
    n_now_ms = 1_700_000_000_000
    js_task = {"lease_expires_ms": n_now_ms + 600_000, "server_now_ms": n_now_ms}
    assert runner._heartbeat_seconds_for_task(js_task) == pytest.approx(200.0)
    # 本机钟偏 ±180s 都不影响结果（函数内部不得读本地时间）。
    for n_skew in (-180.0, 180.0):
        monkeypatch.setattr(time, "time", lambda n_skew=n_skew: n_now_ms / 1000.0 + n_skew)
        assert runner._heartbeat_seconds_for_task(js_task) == pytest.approx(200.0)
    # 服务端短租约（60s）→ 周期 20s（不能固定 200s）。
    assert runner._heartbeat_seconds_for_task(
        {"lease_expires_ms": n_now_ms + 60_000, "server_now_ms": n_now_ms}) == pytest.approx(20.0)
    # 旧服务端只给到期时间：退回租约提示的 1/3（600/3=200），绝不用本地钟去减。
    assert runner._heartbeat_seconds_for_task(
        {"lease_expires_ms": n_now_ms + 90_000}) == pytest.approx(200.0)
    assert runner._heartbeat_seconds_for_task({}) == pytest.approx(200.0)


def test_fake_server_claim_carries_lease_and_server_now(fake_server, client):
    """覆盖缺口：fake_server 的 claim 必须像真服务端一样下发租约与 server_now_ms，
    否则单测只走 fallback 分支、测不到时钟偏差回归。"""
    str_pkg, n_ver = _publish_input(fake_server, client)
    fake_server.state.add_task("stub", str_pkg, n_ver)
    api = TaskClient(fake_server.endpoint, k_token)
    js_task = api.claim("w-test")
    assert js_task is not None
    assert js_task.get("server_now_ms", 0) > 0
    assert js_task is not None
    assert js_task.get("server_now_ms", 0) > 0
    assert js_task.get("lease_expires_ms", 0) > js_task["server_now_ms"]


def test_preview_converter_uses_dedicated_timeout():
    """§3.2：预览转换可用专用超时；未配置时回落通用超时；其他转换器不受影响。"""
    runner = WorkerRunner("http://127.0.0.1:1", k_token, k_project,
                          n_convert_timeout_seconds=100.0, n_preview_timeout_seconds=7.0)
    assert runner._convert_timeout_for("lerobot-v3-preview") == 7.0
    assert runner._convert_timeout_for("jsonl-compact") == 100.0

    runner_default = WorkerRunner("http://127.0.0.1:1", k_token, k_project,
                                  n_convert_timeout_seconds=100.0)
    assert runner_default._convert_timeout_for("lerobot-v3-preview") == 100.0


# ---------------------------------------------------------------- 心跳任务代际（迟到响应）

def _wait_until(fn_cond, d_timeout: float = 5.0) -> None:
    """轮询等待测试观测点成立（心跳在线程里跑，断言必须等真实时序）。"""
    tp_deadline = time.monotonic() + d_timeout
    while time.monotonic() < tp_deadline:
        if fn_cond():
            return
        time.sleep(0.02)
    raise AssertionError("等待条件超时")


class BlockedHeartbeat:
    """可控心跳桩：A 的请求卡在网络里直到被释放，之后返回准备好的迟到响应。

    这就是 P2-7 的真实场景——请求阻塞超过 _stop_heartbeat() 的 join 上限，
    Worker 已经开始下一个任务并替换了共享字段。B 的心跳同样阻塞，避免 B 自己的
    成功响应改写待断言的租约基准。
    """

    def __init__(self, v_late_reply) -> None:
        self.m_v_late_reply = v_late_reply
        self.m_ev_release_a = threading.Event()
        self.m_ev_release_b = threading.Event()
        self.m_v_tasks = []

    def __call__(self, str_task_id, str_worker_id, n_progress):
        self.m_v_tasks.append(str_task_id)
        if str_task_id == "task-a":
            assert self.m_ev_release_a.wait(10.0), "A 的迟到响应未被释放"
            if isinstance(self.m_v_late_reply, BaseException):
                raise self.m_v_late_reply
            return dict(self.m_v_late_reply)
        assert self.m_ev_release_b.wait(10.0), "B 的心跳未被释放"
        return {"cancel_requested": False}


def _start_blocked_heartbeat(fake_server, monkeypatch, v_late_reply):
    """启动任务 A 的心跳并让它卡在心跳请求里；返回 (runner, 桩, A 的心跳线程)。"""
    runner = _make_runner(fake_server)
    # 拉长心跳周期：断言期间不允许心跳重新发起请求，否则观测点会被自己的请求扰动。
    runner.m_n_heartbeat_seconds = 60.0
    monkeypatch.setattr(runner_module, "k_heartbeat_stop_join_seconds", 0.1)
    stub = BlockedHeartbeat(v_late_reply)
    monkeypatch.setattr(runner.m_tasks, "heartbeat", stub)
    runner._start_heartbeat("task-a")
    tp_thread_a = runner.m_thread_heartbeat
    _wait_until(lambda: stub.m_v_tasks)
    return runner, stub, tp_thread_a


@pytest.mark.parametrize("v_late_reply", [
    {"cancel_requested": True},
    TaskApiError("任务不存在", 404),
    TaskApiError("租约已被回收", 409),
    {"cancel_requested": False, "lease_expires_ms": 1_000, "server_now_ms": 0},
], ids=["cancel_requested", "http_404", "http_409", "success"])
def test_late_heartbeat_response_only_affects_its_own_task(fake_server, monkeypatch,
                                                           v_late_reply):
    """P2-7：迟到的心跳响应只能作用于原任务，不能改写下一个任务的 abort/租约状态。

    场景：任务 A 的心跳请求阻塞超过 _stop_heartbeat() 的 join 上限，Worker 已开始
    任务 B 并替换了共享字段，A 的响应才返回。此前的实现无条件写回共享字段，
    于是 A 的 cancel_requested=true 会中止 B，A 的成功响应会改写 B 的租约时间基准。
    修复后由（任务 ID, 代际）复查丢弃迟到响应。
    """
    runner, stub, tp_thread_a = _start_blocked_heartbeat(fake_server, monkeypatch,
                                                        v_late_reply)
    runner._stop_heartbeat()  # join 超时返回：代际递增，A 的线程仍卡在网络里
    assert tp_thread_a.is_alive(), "A 的心跳线程应仍阻塞在请求里（构造迟到响应）"
    runner._start_heartbeat("task-b")  # B 接手并替换共享字段
    ev_abort_b = runner.m_b_abort
    n_tp_last_ok_b = runner.m_tp_last_ok
    n_lease_b = runner.m_n_lease_remaining_seconds
    try:
        stub.m_ev_release_a.set()  # A 的迟到响应返回
        tp_thread_a.join(5.0)
        assert not tp_thread_a.is_alive(), "迟到响应后 A 的心跳线程必须退出，不能继续续租"
        assert not ev_abort_b.is_set(), "A 的迟到响应中止了 B"
        assert runner.m_b_abort is ev_abort_b
        assert runner.m_str_current_task == "task-b"
        # 租约基准属于 B：A 的响应不得改写（成功响应此前会把 m_tp_last_ok 推到"现在"）。
        assert runner.m_tp_last_ok == n_tp_last_ok_b
        assert runner.m_n_lease_remaining_seconds == n_lease_b
    finally:
        stub.m_ev_release_a.set()
        stub.m_ev_release_b.set()
        runner._stop_heartbeat()


def test_heartbeat_lease_write_is_atomic_with_task_switch(fake_server, monkeypatch):
    """残余竞态：核对代际与写共享租约字段必须同处一个临界区（检查后调度出去也不行）。

    场景：A 的心跳响应已返回、代际检查已通过，但在写入 m_tp_last_ok /
    m_n_lease_remaining_seconds 之前被调度出去；_stop_heartbeat 的 join 超时后 B
    接手并初始化自己的 600s 租约。旧实现恢复 A 后会写入 A 的 1.5s，把 B 的本地
    租约基准改短，随后 _check_abort 误判 B 已过期。这里用一个"计算租约剩余"的
    阻塞桩把 A 精确停在检查之后、写入之前，再完成 stop→start(B)→释放 A 的交错。
    """

    runner = _make_runner(fake_server)
    runner.m_n_heartbeat_seconds = 200.0  # B 的初始化租约基准 = 600s
    monkeypatch.setattr(runner_module, "k_heartbeat_stop_join_seconds", 0.1)
    ev_computed = threading.Event()
    ev_release_a = threading.Event()
    ev_release_b = threading.Event()
    fn_real_lease = runner._lease_remaining_for_task

    def _blocking_lease(js_task):
        ev_computed.set()
        assert ev_release_a.wait(10.0), "测试未释放 A 的租约计算"
        return fn_real_lease(js_task)

    def _heartbeat(str_task_id, str_worker_id, n_progress):
        if str_task_id == "task-a":
            # A 的响应给出 1.5s 剩余租约；若它写进 B，B 会很快被误判过期。
            return {"cancel_requested": False, "lease_expires_ms": 1500, "server_now_ms": 0}
        # B 的心跳卡住：断言期间不允许 B 自己改写待观测的初始化基准。
        assert ev_release_b.wait(10.0), "测试未释放 B 的心跳"
        return {"cancel_requested": False}

    monkeypatch.setattr(runner.m_tasks, "heartbeat", _heartbeat)
    monkeypatch.setattr(runner, "_lease_remaining_for_task", _blocking_lease)
    runner._start_heartbeat("task-a")
    tp_thread_a = runner.m_thread_heartbeat
    try:
        assert ev_computed.wait(5.0), "A 未到达租约写入前的窗口"
        runner._stop_heartbeat()  # join 超时返回：代际递增，A 仍被挡在计算里
        assert tp_thread_a.is_alive(), "A 应仍停在'检查之后、写入之前'"
        runner._start_heartbeat("task-b")  # B 接手并初始化 600s
        n_lease_b = runner.m_n_lease_remaining_seconds
        n_tp_last_ok_b = runner.m_tp_last_ok
        assert n_lease_b == 600.0, n_lease_b

        ev_release_a.set()  # 释放 A：它必须因代际不符而丢弃，而不是写 B 的字段
        tp_thread_a.join(5.0)
        assert not tp_thread_a.is_alive(), "A 的心跳线程必须在丢弃迟到响应后退出"

        assert runner.m_str_current_task == "task-b"
        assert runner.m_n_lease_remaining_seconds == n_lease_b, \
            f"旧任务把新任务租约改成 {runner.m_n_lease_remaining_seconds}"
        assert runner.m_tp_last_ok == n_tp_last_ok_b
        assert not runner.m_b_abort.is_set()
        runner._check_abort()  # B 的租约仍充足，不得抛 WorkerAborted
    finally:
        ev_release_a.set()
        ev_release_b.set()
        runner._stop_heartbeat()


@pytest.mark.parametrize("n_status", [404, 409])
def test_heartbeat_lease_lost_still_aborts_current_task(fake_server, monkeypatch, n_status):
    """P2-7 语义保持：上下文未变时 404/409 仍必须中止**本任务**（不能因加代际而失效）。"""
    runner = _make_runner(fake_server)
    runner.m_n_heartbeat_seconds = 60.0

    def _heartbeat(str_task_id, str_worker_id, n_progress):
        raise TaskApiError("租约已丢失", n_status)

    monkeypatch.setattr(runner.m_tasks, "heartbeat", _heartbeat)
    runner._start_heartbeat("task-a")
    try:
        _wait_until(lambda: runner.m_b_abort.is_set())
        with pytest.raises(WorkerAborted):
            runner._check_abort()
    finally:
        runner._stop_heartbeat()


# ---------------------------------------------------------------- 进程组清理（P2-8）

def _grandchild_alive(n_pid: int) -> bool:
    """进程是否仍在运行（僵尸已不可运行，按"已清理"处理）。"""
    try:
        str_stat = Path(f"/proc/{n_pid}/stat").read_text(encoding="utf-8", errors="replace")
    except OSError:
        return False
    str_state = str_stat.rsplit(")", 1)[-1].split()[0] if ")" in str_stat else ""
    return str_state not in ("Z", "X")


def test_converter_timeout_kills_sigterm_ignoring_grandchild(fake_server, client, tmp_path,
                                                             monkeypatch):
    """P2-8：超时清理按**进程组**判定，忽略 SIGTERM 的孙进程不能存活。

    回归点：此前循环只看父进程 proc.poll()，父一退出就 return，从未发出 SIGKILL；
    ffmpeg 一类忽略 SIGTERM 的孙进程会在任务超时/取消后继续存活。这里让转换器真的
    派生一个忽略 SIGTERM 的孙进程，并验证它随进程组一起被终结、且用启动时保留的
    pgid（父进程退出后 getpgid 已经不可用）。
    """
    from sp_worker import sandbox as sandbox_module

    monkeypatch.setattr(sandbox_module, "k_kill_grace_seconds", 0.4)
    monkeypatch.setattr(sandbox_module, "k_kill_poll_seconds", 0.02)
    str_pkg, n_ver = _publish_input(fake_server, client)
    # pytest --basetemp 可以位于仓库，那里不属于转换器可写目录。
    # 使用沙箱契约已允许的 /tmp，不为测试扩大生产 allowlist。
    path_marker = Path(tempfile.mkdtemp(prefix="sp-grandchild-marker-", dir="/tmp")) / "grandchild.pid"
    str_task = fake_server.state.add_task(
        "spawn_grandchild", str_pkg, n_ver,
        js_parameters={"grandchild_marker_file": str(path_marker)})
    _claim(fake_server, str_task)

    # 超时留足余量：转换子进程要经 unshare + Landlock 启动并等孙进程写好 pid，
    # 用刚好够的时长会在负载高的机器上把"启动慢"误判成清理失败。
    runner = WorkerRunner(fake_server.endpoint, k_token, k_project, str_worker_id="w-test",
                          n_poll_seconds=0.2, n_convert_timeout_seconds=5.0)
    n_pid_grandchild = 0
    try:
        runner._process(fake_server.state.get_task(str_task))
        assert fake_server.state.get_task(str_task)["state"] == "FAILED"
        assert "超时" in fake_server.state.get_task(str_task)["error"]
        # 孙进程确实起来了（否则本用例会假通过）。
        assert path_marker.is_file(), (
            "转换器未派生孙进程，用例未覆盖清理路径："
            f"{fake_server.state.get_task(str_task)['error']}")
        n_pid_grandchild = int(path_marker.read_text(encoding="utf-8").strip())
        assert not _grandchild_alive(n_pid_grandchild), "忽略 SIGTERM 的孙进程在超时清理后仍存活"
    finally:
        if not n_pid_grandchild and path_marker.is_file():
            n_pid_grandchild = int(path_marker.read_text(encoding="utf-8").strip())
        if n_pid_grandchild and _grandchild_alive(n_pid_grandchild):
            try:
                os.kill(n_pid_grandchild, 9)
            except OSError:
                pass
        shutil.rmtree(path_marker.parent)


def test_qc_preread_aborts_between_episodes(fake_server):
    """QC 预读逐集扫描时，本地中止后不得继续请求后续 episode。"""
    runner = _make_runner(fake_server)
    calls: list = []

    class _Client:
        def list_annotation_reviews(self, str_pkg, n_episode):
            calls.append(n_episode)
            if len(calls) == 1:
                runner.m_b_abort.set()
            return []

    v_entries = [
        {"path": f"events/lerobot_events/episode-{n}.jsonl", "role": "annotation"}
        for n in (0, 1, 2)]
    with pytest.raises(WorkerAborted):
        runner._fetch_review_snapshots(_Client(), "p" * 32, v_entries)
    assert calls == [0], "中止后仍扫描/请求了后续 episode"


def test_qc_preread_aborts_before_annotator_scan(fake_server):
    """进入标注者扫描前已中止：不得发任何请求。"""
    runner = _make_runner(fake_server)
    runner.m_b_abort.set()
    calls: list = []

    class _Client:
        def list_annotation_episodes(self, str_pkg):
            calls.append(str_pkg)
            return []

    with pytest.raises(WorkerAborted):
        runner._fetch_annotators(_Client(), "p" * 32)
    assert calls == []


def test_claim_records_monotonic_send_anchor_before_request(fake_server):
    """claim 响应的租约剩余必须以请求发出前的单调时刻初始化，而非收到响应后。"""
    runner = _make_runner(fake_server)
    v_request_sent: list = []

    class _Tasks:
        def claim(self, str_worker, js_caps):
            v_request_sent.append(time.monotonic())
            return {"task_id": "a" * 32}

    runner.m_tasks = _Tasks()  # type: ignore[assignment]
    js_task = runner._claim_next_task()
    assert js_task is not None
    assert v_request_sent
    assert runner.m_tp_claim_sent <= v_request_sent[0]


def test_scheduled_heartbeat_not_sent_after_confirmed_deadline_expired(fake_server):
    """本地确认截止已过期时，周期心跳不得再发请求去复活可能已失效的租约。"""
    runner = _make_runner(fake_server)
    calls: list = []

    class _Tasks:
        def heartbeat(self, *args, **kwargs):
            calls.append(args)
            return {"cancel_requested": False,
                    "server_now_ms": 1, "lease_expires_ms": 600_001}

    runner.m_tasks = _Tasks()  # type: ignore[assignment]
    js_claim = {"lease_expires_ms": 1_000, "server_now_ms": 0}
    runner._start_heartbeat("a" * 32, js_claim,
                            opt_tp_sent=time.monotonic() - 10.0)
    try:
        tp_deadline = time.monotonic() + 5.0
        while time.monotonic() < tp_deadline and not runner.m_b_abort.is_set():
            time.sleep(0.02)
        assert runner.m_b_abort.is_set()
        assert calls == [], "过期后仍发出了周期心跳"
    finally:
        runner._stop_heartbeat()
