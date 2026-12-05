"""Landlock 文件 allowlist 的真实行为回归（沙箱边界）。

背景：`setup_filesystem_sandbox` 早期只放行运行时根、任务工作目录、`/dev/null` 与
`/etc/ld.so.cache`。真实转换器写 `/tmp`、`/dev/shm` 时 EACCES，读 `/etc/passwd` 被拒，
而 `--probe` 只建 ruleset、不带工作目录、不做任何读写，探测成功因此不代表真实入口可用。
本模块把"allowlist 该放行的能读写、不该放行的被拒"钉在真实子进程里：Landlock 是
不可逆的进程级限制，必须 fork 出子进程验证，不能污染 pytest 进程自身。

内核不支持 Landlock（ABI < 3）时整体 skip，并用原因说明；这不算通过——部署主机的
现场验收（D7）仍需单独执行。
"""

from __future__ import annotations

import json
import os
import signal
import subprocess
import sys
import tempfile
import time
from pathlib import Path

import pytest

k_worker_root = Path(__file__).resolve().parents[1]
# 子进程探测结果文件名（写在任务工作目录内，allowlist 内可写）。
k_result_filename = "landlock-probe-result.json"

# 子进程脚本：建立 allowlist 后逐项探针。任何一项失败都记录错误类型而不是中断，
# 由父进程断言具体项，避免"第一项失败掩盖其余能力"。
k_probe_script = r"""
import json
import os
import sys
from pathlib import Path

from sp_worker.sandbox_child import setup_filesystem_sandbox

path_work = Path(sys.argv[1])
path_result = Path(sys.argv[2])
str_credential_dir = sys.argv[3]

map_result = {}
try:
    setup_filesystem_sandbox(path_work)
except BaseException as exc:  # noqa: BLE001 - 沙箱建立失败必须非零退出
    print(f"sandbox: {type(exc).__name__}: {exc}", file=sys.stderr)
    raise SystemExit(125)


def _write_read(str_dir: str, str_tag: str) -> None:
    path_file = Path(str_dir) / f".sp-landlock-probe-{str_tag}-{os.getpid()}"
    path_file.write_text("probe", encoding="utf-8")
    if path_file.read_text(encoding="utf-8") != "probe":
        raise AssertionError(f"读回内容不一致：{path_file}")
    path_file.unlink()


def _read(str_path: str) -> None:
    with open(str_path, "rb") as h_file:
        h_file.read(1)


def _probe(str_name: str, fn) -> None:
    try:
        fn()
    except BaseException as exc:  # noqa: BLE001 - 记录错误类型供父进程断言
        map_result[str_name] = f"{type(exc).__name__}: {exc}"
    else:
        map_result[str_name] = "OK"


_probe("work_dir_write", lambda: _write_read(str(path_work), "work"))
_probe("tmp_write", lambda: _write_read("/tmp", "tmp"))
_probe("shm_write", lambda: _write_read("/dev/shm", "shm"))
_probe("passwd_read", lambda: _read("/etc/passwd"))
_probe("group_read", lambda: _read("/etc/group"))
# 伪造的凭据目录：不在 allowlist，必须被 Landlock 拒绝（而不是文件不存在）。
_probe("credential_denied",
       lambda: _read(str(Path(str_credential_dir) / "sp-worker.env")))
path_result.write_text(json.dumps(map_result, ensure_ascii=False), encoding="utf-8")
"""


def _landlock_abi() -> int:
    from sp_worker.sandbox_child import landlock_abi_version

    return landlock_abi_version()


def _child_env() -> dict:
    """子进程环境：只补导入路径（真实入口由 cleaned_child_env 清理，探测不需要凭据）。"""
    map_env = dict(os.environ)
    v_paths = [str(path_root) for path_root in sys.path if path_root]
    if str(k_worker_root) not in v_paths:
        v_paths.insert(0, str(k_worker_root))
    str_existing = map_env.get("PYTHONPATH", "")
    map_env["PYTHONPATH"] = os.pathsep.join(
        v_paths + ([str_existing] if str_existing else []))
    return map_env


def _is_under(path_child: Path, path_parent: Path) -> bool:
    try:
        path_child.resolve().relative_to(path_parent.resolve())
    except (ValueError, OSError):
        return False
    return True


def _credential_parent() -> str:
    """挑一个**不被 allowlist 覆盖**的可写目录承载伪造凭据。

    allowlist 含 /tmp 与 /dev/shm（共享临时目录），因此伪造凭据不能放那里，否则
    "可读"是设计内行为，测不出拒绝。优先 /var/tmp（普通用户可写、非 allowlist），
    退化为 $HOME。
    """
    v_allowed_roots = ["/tmp", "/dev/shm", "/usr", "/bin", "/lib", "/lib64",
                       sys.prefix, str(Path(sys.executable).resolve().parent)]
    v_allowed_roots += [str(path_root) for path_root in sys.path if path_root]
    for str_candidate in ("/var/tmp", str(Path.home())):
        path_candidate = Path(str_candidate)
        if not path_candidate.is_dir() or not os.access(str_candidate, os.W_OK):
            continue
        if any(_is_under(path_candidate, Path(str_root)) for str_root in v_allowed_roots):
            continue
        return str_candidate
    return ""


@pytest.fixture(scope="module")
def landlock_probe_result():
    """一次子进程运行，覆盖全部 allowlist 断言（Landlock 不可逆，必须隔离子进程）。"""
    if sys.platform != "linux":
        pytest.skip(f"Landlock 文件沙箱只支持 Linux，当前平台：{sys.platform}")
    n_abi = _landlock_abi()
    if n_abi < 0:
        pytest.skip("内核不支持 Landlock（无法查询 ABI）：现场验收只能在目标主机执行")
    if n_abi < 3:
        pytest.skip(f"内核 Landlock ABI 过低（{n_abi} < 3），缺少 REFER/TRUNCATE 权限位")
    if not Path("/dev/shm").is_dir():
        pytest.skip("缺少 /dev/shm，无法验证 multiprocessing 共享内存目录")

    str_credential_parent = _credential_parent()
    if not str_credential_parent:
        pytest.skip("找不到 allowlist 之外的临时目录，无法验证伪造凭据被拒")

    path_work = Path(tempfile.mkdtemp(prefix="sp-landlock-work-", dir="/tmp"))
    path_credentials = Path(tempfile.mkdtemp(prefix="sp-landlock-cred-",
                                             dir=str_credential_parent))
    (path_credentials / "sp-worker.env").write_text("SP_TOKEN=forged-secret\n",
                                                    encoding="utf-8")
    try:
        proc = subprocess.run(
            [sys.executable, "-c", k_probe_script, str(path_work),
             str(path_work / k_result_filename), str(path_credentials)],
            env=_child_env(), capture_output=True, text=True, timeout=60, check=False)
        assert proc.returncode == 0, (proc.stdout, proc.stderr)
        path_result = path_work / k_result_filename
        assert path_result.is_file(), (proc.stdout, proc.stderr)
        yield json.loads(path_result.read_text(encoding="utf-8"))
    finally:
        import shutil

        shutil.rmtree(path_work, ignore_errors=True)
        shutil.rmtree(path_credentials, ignore_errors=True)


def test_landlock_allows_work_dir_write(landlock_probe_result):
    """任务工作目录必须可写：转换参数、输入、输出与结果文件都在这里。"""
    assert landlock_probe_result["work_dir_write"] == "OK", landlock_probe_result


def test_landlock_allows_tmp_write(landlock_probe_result):
    """共享 /tmp 必须可写：转换器与 ffmpeg/tempfile 会在这里建临时文件。"""
    assert landlock_probe_result["tmp_write"] == "OK", landlock_probe_result


def test_landlock_allows_dev_shm_write(landlock_probe_result):
    """/dev/shm 必须可写：multiprocessing 的共享内存/信号量/队列落在那里。"""
    assert landlock_probe_result["shm_write"] == "OK", landlock_probe_result


def test_landlock_allows_account_files_read(landlock_probe_result):
    """/etc/passwd 与 /etc/group 只读放行：uid/gid→用户名解析是常规运行时行为。"""
    assert landlock_probe_result["passwd_read"] == "OK", landlock_probe_result
    assert landlock_probe_result["group_read"] == "OK", landlock_probe_result


def test_landlock_denies_forged_credential_dir(landlock_probe_result):
    """allowlist 之外的伪造凭据目录必须被 Landlock 以 EACCES 拒绝（防凭据外泄）。"""
    str_error = landlock_probe_result["credential_denied"]
    assert str_error.startswith("PermissionError"), landlock_probe_result


@pytest.mark.parametrize("str_path", ["/etc/sp"])
def test_landlock_denies_worker_credential_dir(landlock_probe_result, str_path):
    """/etc/sp（EnvironmentFile 目录）存在时必须不可读；不存在则跳过该项。"""
    if not Path(str_path).exists():
        pytest.skip(f"{str_path} 不存在（非本机部署），凭据目录拒绝由伪造目录用例覆盖")

    script = (
        "import sys\n"
        "from sp_worker.sandbox_child import setup_filesystem_sandbox\n"
        "from pathlib import Path\n"
        "setup_filesystem_sandbox(Path(sys.argv[1]))\n"
        f"open({str_path!r}, 'rb')\n"
    )
    path_work = Path(tempfile.mkdtemp(prefix="sp-landlock-sp-", dir="/tmp"))
    try:
        proc = subprocess.run([sys.executable, "-c", script, str(path_work)],
                              env=_child_env(), capture_output=True, text=True,
                              timeout=60, check=False)
        assert proc.returncode != 0, (proc.stdout, proc.stderr)
        assert "PermissionError" in proc.stderr, proc.stderr
    finally:
        import shutil

        shutil.rmtree(path_work, ignore_errors=True)


@pytest.mark.parametrize("exit_code", [0, 3])
def test_isolation_probe_captures_result_and_diagnostic(exit_code):
    from sp_worker import sandbox

    result = sandbox._run_isolation_probe([sys.executable, "-c",
        f"import sys; print('probe detail', file=sys.stderr); sys.exit({exit_code})"],
        env=sandbox.cleaned_child_env())
    assert result.returncode == exit_code
    assert result.stderr == b"probe detail\n"


@pytest.mark.parametrize("cancel", [False, True])
def test_unreapable_converter_stops_worker(monkeypatch, tmp_path, cancel):
    import io
    from sp_worker import sandbox

    class StuckConverter:
        pid = 123456
        returncode = None
        stderr = io.BytesIO()
        args = ["stuck-converter"]

        def wait(self, timeout=None):
            assert timeout is not None
            raise subprocess.TimeoutExpired(self.args, timeout)

        def poll(self):
            return None

    monkeypatch.setattr(sandbox, "parent_protection_active", lambda: True)
    monkeypatch.setattr(sandbox.subprocess, "Popen", lambda *args, **kw: StuckConverter())
    monkeypatch.setattr(sandbox.os, "getpgid", lambda pid: pid)
    monkeypatch.setattr(sandbox, "_kill_process_group", lambda *args: None)
    with pytest.raises(sandbox.WorkerSandboxError, match="子进程仍未退出"):
        sandbox.run_converter_in_subprocess("fixture", [], tmp_path, tmp_path, {}, tmp_path,
            d_timeout_seconds=0.01, fn_cancel=(lambda: True) if cancel else None)


def test_isolation_probe_timeout_does_not_wait_for_unreapable_child(monkeypatch):
    """SIGKILL 尚未完成时也必须按期拒绝启动，不能卡在第二次 wait。"""
    from sp_worker import sandbox

    seen = {"waits": [], "kills": 0, "signals": []}

    class StuckProbe:
        pid = 123456
        returncode = None

        def __init__(self, args, **kwargs):
            self.args = args
            seen["work"] = Path(args[-1])
            seen["own_session"] = kwargs.get("start_new_session", False)

        def wait(self, timeout=None):
            seen["waits"].append(timeout)
            assert timeout is not None, "超时后的无期限 wait 会挂死 Worker"
            raise subprocess.TimeoutExpired(self.args, timeout)

        def poll(self):
            return None  # 模拟 D 状态：SIGKILL 已发出但仍未退出。

        def kill(self):
            seen["kills"] += 1

        def communicate(self, input=None, timeout=None):
            raise subprocess.TimeoutExpired(self.args, timeout)

        def __enter__(self):
            return self

        def __exit__(self, *args):
            pass

    monkeypatch.setattr(sandbox, "_b_isolation_ready", False)
    monkeypatch.setattr(sandbox.subprocess, "Popen", StuckProbe)
    monkeypatch.setattr(sandbox, "_signal_process_group",
                        lambda pid, sig: seen["signals"].append((pid, sig)))
    with pytest.raises(sandbox.WorkerSandboxError, match="隔离探测超时"):
        sandbox.ensure_isolation_ready()
    assert seen["waits"] == [sandbox.k_probe_timeout_seconds]
    assert seen["own_session"] is True
    assert seen["kills"] == 1
    assert seen["signals"] == [(StuckProbe.pid, signal.SIGKILL)]
    assert sandbox._b_isolation_ready is False
    assert not seen["work"].exists()


def test_isolation_probe_uses_real_work_dir(monkeypatch):
    """P2：探测必须带真实工作目录，并在探测结束后删除该目录。

    空探测（只建 ruleset）曾让缺少 /tmp 的 allowlist 通过；这里钉住"探测传目录 +
    用完删除"的契约，避免回退成无参探测。
    """
    from sp_worker import sandbox

    v_seen = {}

    def _run(v_cmd, **kwargs):
        v_seen["cmd"] = list(v_cmd)
        v_seen["is_dir"] = Path(v_cmd[-1]).is_dir()
        return subprocess.CompletedProcess(v_cmd, 0, b"", b"")

    monkeypatch.setattr(sandbox, "_run_isolation_probe", _run)
    monkeypatch.setattr(sandbox, "_b_isolation_ready", False)
    sandbox.ensure_isolation_ready()
    assert v_seen["cmd"][-2] == "--probe", v_seen["cmd"]
    assert v_seen["is_dir"] is True, v_seen
    # 探测目录用完即删：长期运行的 Worker 不应在 /tmp 累积探测目录。
    assert not Path(v_seen["cmd"][-1]).exists(), v_seen["cmd"]


@pytest.mark.parametrize("v_entry", [
    ["-m", "sp_worker.converter_child"],
    # 手工入口会先建外层 allowlist 再 exec converter_child（两层）：外层同样必须放行
    # 插件文件，否则内层能读而外层拒绝，插件加载仍失败。
    ["-m", "sp_worker.sandbox_child"],
], ids=["converter_child", "sandbox_child_two_layers"])
def test_plugin_file_enters_allowlist_before_loading(v_entry):
    """P2：spec 指向的插件文件必须在沙箱建立前进入 allowlist，否则会加载失败。

    插件放在 allowlist 之外的目录，只有把 spec 文件路径传给
    `setup_filesystem_sandbox` 才能加载。用真实子进程跑两个入口，断言插件确实执行
    （写出 marker）而不是静默回退到注册表实现。
    """
    from sp_worker import sandbox as sandbox_module

    str_plugin_parent = _credential_parent()
    if not str_plugin_parent:
        pytest.skip("找不到 allowlist 之外的目录，无法验证插件文件 allowlist")

    path_plugin_dir = Path(tempfile.mkdtemp(prefix="sp-landlock-plugin-",
                                            dir=str_plugin_parent))
    path_plugin = path_plugin_dir / "sp_landlock_probe_plugin.py"
    path_plugin.write_text(
        "from pathlib import Path\n"
        "\n"
        "class ProbeConverter:\n"
        "    name = 'probe-converter'\n"
        "    version = '0'\n"
        "    def convert(self, v_entries, path_input_dir, path_output_dir, js_parameters):\n"
        "        Path(path_output_dir).mkdir(parents=True, exist_ok=True)\n"
        "        (Path(path_output_dir) / 'plugin-ran.txt').write_text('yes', encoding='utf-8')\n"
        "        return []\n",
        encoding="utf-8")
    path_work = Path(tempfile.mkdtemp(prefix="sp-landlock-plugin-work-", dir="/tmp"))
    path_output = path_work / "output"
    try:
        (path_work / sandbox_module.k_arguments_filename).write_text(json.dumps({
            "converter": "probe-converter",
            "spec": {"module": "sp_landlock_probe_plugin",
                     "qualname": "ProbeConverter",
                     "module_file": str(path_plugin)},
            "entries": [],
            "input_dir": str(path_work / "input"),
            "output_dir": str(path_output),
            "parameters": {},
        }, ensure_ascii=False), encoding="utf-8")
        proc = subprocess.run(
            [sys.executable, *v_entry, str(path_work)],
            env=_child_env(), capture_output=True, text=True, timeout=60, check=False)
        assert proc.returncode == 0, (proc.stdout, proc.stderr)
        str_result = (path_work / sandbox_module.k_result_filename).read_text("utf-8")
        js_result = json.loads(str_result)
        assert js_result.get("ok") is True, str_result
        # 插件真的执行了：allowlist 缺失时这里会是"插件加载失败"而不是 marker。
        assert (path_output / "plugin-ran.txt").is_file(), str_result
    finally:
        import shutil

        shutil.rmtree(path_work, ignore_errors=True)
        shutil.rmtree(path_plugin_dir, ignore_errors=True)


def test_resolve_converter_rejects_silent_registry_fallback():
    """P2：有 spec 却加载失败时必须报"插件加载失败"，不能静默换成注册表实现。"""
    from sp_worker.converters import ConverterError
    from sp_worker.sandbox import resolve_converter

    with pytest.raises(ConverterError) as exc_info:
        resolve_converter({"module": "sp_landlock_missing_plugin_module",
                           "qualname": "MissingConverter",
                           "module_file": "/nonexistent/sp_landlock_missing_plugin.py"},
                          "jsonl-compact")
    assert "插件加载失败" in str(exc_info.value), str(exc_info.value)


def test_resolve_converter_without_spec_uses_registry():
    """无 spec 时仍走注册表（回退只保留给"没有 spec"的路径）。"""
    from sp_worker.converters import get_converter
    from sp_worker.sandbox import resolve_converter

    converter = resolve_converter(None, "jsonl-compact")
    assert converter.name == get_converter("jsonl-compact").name


# ---------------------------------------------------------------- 进程组清理（P2-8）

# 孙进程脚本：装好 SIGTERM 忽略后回一行 ready，再长时间睡眠。
k_sigterm_ignoring_grandchild_script = (
    "import signal, sys, time\n"
    "signal.signal(signal.SIGTERM, signal.SIG_IGN)\n"
    "print('ready', flush=True)\n"
    "time.sleep(120)\n"
)

# 中间父进程：派生孙进程、等它装好忽略处理器、把孙进程 pid 交给测试，然后自己先退出。
# "父先退出"正是 P2-8 的场景：旧实现此时 proc.poll() 已非空，于是提前 return。
k_parent_exits_before_grandchild_script = (
    "import subprocess, sys, time\n"
    "proc = subprocess.Popen([sys.executable, '-c', sys.argv[1]], stdout=subprocess.PIPE,\n"
    "                        text=True)\n"
    "assert proc.stdout.readline().strip() == 'ready'\n"
    "print(proc.pid, flush=True)\n"
    "time.sleep(float(sys.argv[2]))\n"
)


def _process_running(n_pid: int) -> bool:
    """进程是否仍在运行；僵尸（Z/X）已不可再运行，按"已清理"处理。"""
    try:
        str_stat = Path(f"/proc/{n_pid}/stat").read_text(encoding="utf-8", errors="replace")
    except OSError:
        return False
    str_state = str_stat.rsplit(")", 1)[-1].split()[0] if ")" in str_stat else ""
    return str_state not in ("Z", "X")


def _wait_process_gone(n_pid: int, d_timeout: float = 5.0) -> bool:
    tp_deadline = time.monotonic() + d_timeout
    while time.monotonic() < tp_deadline:
        if not _process_running(n_pid):
            return True
        time.sleep(0.02)
    return False


def test_kill_process_group_kills_sigterm_ignoring_grandchild(monkeypatch):
    """P2-8：父进程退出后仍按**进程组**清理，忽略 SIGTERM 的孙进程必须被 SIGKILL 整组终结。

    回归点：此前循环只看父进程 proc.poll()，父一退出就 return，从未发出 SIGKILL；
    ffmpeg 一类忽略 SIGTERM 的孙进程会在任务取消/超时后继续存活。用例还要求复用
    启动时取出的 pgid——父进程已被回收后 os.getpgid(pid) 会抛 ProcessLookupError。
    """
    from sp_worker import sandbox as sandbox_module

    # 宽限按需缩短：本用例只验证"按组存活判定 + 到期 SIGKILL"的逻辑，不必等真实 3 秒。
    monkeypatch.setattr(sandbox_module, "k_kill_grace_seconds", 0.3)
    monkeypatch.setattr(sandbox_module, "k_kill_poll_seconds", 0.02)

    proc = subprocess.Popen(
        [sys.executable, "-c", k_parent_exits_before_grandchild_script,
         k_sigterm_ignoring_grandchild_script, "0.2"],
        stdout=subprocess.PIPE, text=True, start_new_session=True)
    n_pgid = os.getpgid(proc.pid)  # 启动时取出并全程复用（父退出后就取不到了）
    n_pid_grandchild = 0
    try:
        str_pid = proc.stdout.readline().strip()
        assert str_pid.isdigit(), f"父进程未交回孙进程 pid：{str_pid!r}"
        n_pid_grandchild = int(str_pid)
        assert _process_running(n_pid_grandchild), "孙进程未启动，用例未覆盖清理路径"
        proc.wait(timeout=10)
        assert proc.poll() is not None, "父进程应先于孙进程退出（旧实现据此提前 return）"
        sandbox_module._kill_process_group(proc, n_pgid)
        assert _wait_process_gone(n_pid_grandchild), "忽略 SIGTERM 的孙进程仍存活"
    finally:
        if n_pid_grandchild and _process_running(n_pid_grandchild):
            try:
                os.kill(n_pid_grandchild, signal.SIGKILL)
            except OSError:
                pass
        try:
            os.killpg(n_pgid, signal.SIGKILL)
        except (ProcessLookupError, PermissionError):
            pass
