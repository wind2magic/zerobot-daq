"""在可杀死的子进程中执行转换器，并施加硬性超时。

- 契约见 SP-CLIENT-ARCH-001 §4.3、§7。
- 转换器是第三方或自研插件，可能挂死（死循环、等网络、卡系统调用）。进程内调用一旦
  不返回，既无法中断，也无法让心跳线程停止续租：租约永不到期，任务永久停在 RUNNING，
  Worker 线程被占死。退出码成功且未超时是 §4.3 允许自动发布的必要条件，所以超时必须
  能真正终止转换。
- 子进程同时提供执行隔离：转换器崩溃（段错误、os._exit）只影响子进程，Worker 把非零
  退出码映射为任务 FAILED，不会整体消失。
- 两阶段输入的规划也走同一入口：`run_planner_in_subprocess` 只切换参数文件里的模式，
  隔离命令、超时与进程组清理与转换完全相同；规划的参数/结果文件放在独立子目录。
- 严格沙箱（决策设计 D7）在 Linux Worker 上默认且始终启用：
  - 接触凭据前设置 `PR_SET_DUMPABLE=0`，同 UID 进程读不到父进程的 `/proc/<pid>/environ`。
  - 以清理后的子进程环境探测 `unshare --user --map-root-user --net` 与真实 Python 运行
    环境；缺工具、权限拒绝、超时、namespace 不可用一律非零退出，不领取任务。探测带临时
    工作目录（`--probe <workdir>`）并实际写读、断言 `/etc/passwd` 可读而 `/etc/sp`
    （若存在）被拒、网卡只剩回环：只建 ruleset 的空探测不能代表真实入口可用。
  - 转换命令每次都带同一组 unshare 参数，并由子进程入口施加 Landlock allowlist。探测
    成功不能替代实际隔离，转换失败也不重试未隔离版本；任务参数不能关闭隔离或改用宿主
    网络。插件定义文件（spec 的 `module_file`）在建 allowlist 之前按其路径只读放行，
    否则加载会失败并被静默替换成注册表里的另一个实现。
- 不提供"告警后继续运行"的配置，也不自动降级到容器或独立转换单元。
- `PR_SET_DUMPABLE=0` 只保护受 ptrace 权限约束的 `/proc` 信息；文件边界由转换子进程入口
  经 Landlock 建立，未列入 allowlist 的凭据目录不可读。allowlist 为兼容转换器放行了共享
  `/tmp` 与 `/dev/shm` 的读写，取舍见 `sandbox_child.setup_filesystem_sandbox`。
"""

from __future__ import annotations

import ctypes
from collections import deque
import json
import logging
import os
import shutil
import signal
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path
from typing import Any, Dict, List, Optional

from .converters import Converter, ConverterError

logger = logging.getLogger("sp_worker")

k_arguments_filename = "converter-arguments.json"
k_result_filename = "converter-result.json"
# 规划子进程的参数/结果文件放在任务目录下的独立子目录：与转换子进程的默认文件名
# 相同，混在一处会互相覆盖。
k_plan_dirname = "plan"
# 子进程模式：与 converter_child 的分发字段一致。
k_child_mode_convert = "convert"
k_child_mode_plan = "plan"
# 默认 30 分钟：需容纳大文件转换，同时远小于"永久挂死"。
k_default_timeout_seconds = 1800.0
# 预览转换器的名字：预览可用专用超时（§3.2），其余转换器仍用通用超时。
k_preview_converter_name = "lerobot-v3-preview"

# 唯一的隔离后端（D7）：user namespace 里映射为 root，再新建 network namespace；
# 转换入口负责通过 Landlock 遮蔽 Worker 凭据目录。
# 只用 `--net` 在非特权主机上通常不可用（本机探测：`unshare --net` 拒绝，user+net 成功），
# 因此不能靠单一参数的探测结果判断整台主机的能力。
k_isolation_argv_prefix = ("unshare", "--user", "--map-root-user", "--net")
# 探测超时：能力检查必须能在领取任务前给出结论，不能挂死等待。
k_probe_timeout_seconds = 10.0
k_max_converter_stderr_bytes = 1024 * 1024
k_max_converter_result_bytes = 4 * 1024 * 1024
# prctl(2) 选项号（PR_GET_DUMPABLE / PR_SET_DUMPABLE）。
k_pr_get_dumpable = 3
k_pr_set_dumpable = 4

# 进程组清理参数：SIGTERM 后的宽限与轮询间隔（按进程组存活判定，不看父进程）。
k_kill_grace_seconds = 3.0
k_kill_poll_seconds = 0.1


class WorkerSandboxError(ConverterError):
    """严格沙箱不可用：保护失败、隔离探测失败或实际隔离启动失败。

    继承 ConverterError，任务已领取时沿用既有失败回报与清理流程（任务 FAILED，不产出、
    不发布），不让 Worker 带着"隔离已启用"的假设继续跑。
    """


class ConverterTimeout(ConverterError):
    """转换超时：任务以明确原因 FAILED，且转换进程已被终止。"""


class ConverterCanceled(ConverterError):
    """转换被取消（服务端停止请求）：任务终态按停止语义记为 CANCELED。"""


class _BoundedPipe:
    """持续排空子进程输出，只保留末尾有限字节。"""

    def __init__(self, stream, n_max_bytes: int) -> None:
        """绑定输出流并准备读取线程（未启动）。

        Args:
            stream: 子进程的输出流。
            n_max_bytes: 保留的最大字节数，超出部分从队首丢弃。
        """
        self.m_stream = stream
        self.m_n_max_bytes = n_max_bytes
        self.m_vChunks = deque()
        self.m_nSize = 0
        self.m_thread = threading.Thread(target=self._read, daemon=True)

    def _read(self) -> None:
        """持续读取直到 EOF；超出上限时从队首丢弃旧数据。"""
        while True:
            v_chunk = self.m_stream.read(64 * 1024)
            if not v_chunk:
                return
            self.m_vChunks.append(v_chunk)
            self.m_nSize += len(v_chunk)
            while self.m_nSize > self.m_n_max_bytes and self.m_vChunks:
                v_first = self.m_vChunks.popleft()
                n_drop = min(len(v_first), self.m_nSize - self.m_n_max_bytes)
                self.m_nSize -= n_drop
                if n_drop < len(v_first):
                    self.m_vChunks.appendleft(v_first[n_drop:])

    def start(self) -> None:
        """启动读取线程。"""
        self.m_thread.start()

    def join(self, d_timeout_seconds: float | None = None) -> None:
        """等待读取线程结束。

        Args:
            d_timeout_seconds: 等待上限（秒）；None 表示一直等。
        """
        self.m_thread.join(d_timeout_seconds)

    def bytes(self) -> bytes:
        """返回已保留的输出尾部。

        Returns:
            最多 n_max_bytes 字节，按原始顺序拼接。
        """
        return b"".join(self.m_vChunks)


def _wait_cancellable(proc: subprocess.Popen, fn_cancel, d_timeout_seconds: float,
                      opt_n_pgid: Optional[int] = None):
    """等待子进程并周期性检查取消请求；输出由独立的有界读取器排空。

    Args:
        proc: 转换子进程。
        fn_cancel: 取消检查回调；None 表示不支持取消，直接阻塞等待。
        d_timeout_seconds: 超时上限（秒）。
        opt_n_pgid: 启动时取出的进程组号，整段清理复用同一个值。

    Raises:
        ConverterCanceled: 检查到取消请求，进程组已终止。
        subprocess.TimeoutExpired: 超过超时上限。
        WorkerSandboxError: 取消后子进程仍未退出，需停止 Worker。

    Note:
        取消命中即终止整个进程组（转换器可能派生孙进程，必须 killpg）；超时语义与
        communicate(timeout=...) 一致。
    """
    if fn_cancel is None:
        proc.wait(timeout=d_timeout_seconds)
        return
    tp_deadline = time.monotonic() + max(0.0, d_timeout_seconds)
    while True:
        if proc.poll() is not None:
            return
        if fn_cancel():
            _kill_process_group(proc, opt_n_pgid)
            try:
                proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                logger.error("转换子进程在取消终止后仍未退出：pid=%s", proc.pid)
                raise WorkerSandboxError(
                    "取消后转换子进程仍未退出，停止 Worker，等待主机恢复") from None
            raise ConverterCanceled(f"转换被取消，进程已终止：{proc.args}")
        if time.monotonic() >= tp_deadline:
            raise subprocess.TimeoutExpired(proc.args, d_timeout_seconds)
        time.sleep(0.5)


def converter_spec(converter: Converter) -> Dict[str, Any]:
    """把转换器实例描述为子进程可重建的引用。

    Args:
        converter: 转换器实例。

    Returns:
        含 `module`、`qualname` 与 `module_file` 的字典。

    Note:
        优先记录模块文件路径加限定名，内置转换器与测试桩都能按文件加载，不依赖子进程的
        import 路径与父进程一致；模块没有文件（冻结或交互式定义）时退化为按模块名导入。
    """
    cls = type(converter)
    module = sys.modules.get(cls.__module__)
    str_file = getattr(module, "__file__", None)
    return {"module": cls.__module__, "qualname": cls.__qualname__,
            "module_file": str_file}


def resolve_converter(js_spec: Optional[Dict[str, Any]], str_name: str) -> Converter:
    """子进程侧按 spec 重建转换器实例；无 spec 时回退到内置注册表。

    Args:
        js_spec: 转换器引用；None 或空表示走注册表。
        str_name: 注册表里的转换器名。

    Returns:
        新的转换器实例。

    Raises:
        ConverterError: 插件加载失败，或按限定名定位不到类。

    Note:
        可导入的模块名优先（import 不会重复执行模块顶层代码）；模块不可导入（交互式或
        脚本内定义）时按文件路径加载。有 spec 却解析不出模块即插件本身不可用，此时不回退
        注册表，否则会静默用错实现。
    """
    if not js_spec:
        from .converters import get_converter

        return get_converter(str_name)

    str_module = str(js_spec.get("module") or "")
    str_qualname = str(js_spec.get("qualname") or "")
    str_file = js_spec.get("module_file")

    module = None
    # __main__ 不能直接 import：子进程自己的 __main__ 是 converter_child。
    if str_module and str_module != "__main__":
        import importlib

        try:
            module = importlib.import_module(str_module)
        except ImportError:
            module = None

    if module is None and str_file and str(str_file).endswith(".py") and Path(str_file).is_file():
        import importlib.util

        # exec_module 会执行文件顶层代码；规范要求转换器定义在可导入模块中，所以这里
        # 主要用于脚本/测试内定义的转换器。加载失败要显式报错，不能静默换成注册表里
        # 的另一个实现（同名不同实现会让发布结果与任务声明的转换器不一致）。
        try:
            spec = importlib.util.spec_from_file_location(
                f"_sp_converter_{Path(str_file).stem}", str_file)
            if spec is not None and spec.loader is not None:
                module = importlib.util.module_from_spec(spec)
                spec.loader.exec_module(module)
        except Exception as exc:  # noqa: BLE001 - 转成明确的插件加载失败
            raise ConverterError(f"插件加载失败：{str_file}：{type(exc).__name__}: {exc}") from exc

    if module is None:
        # 有 spec 却解析不出模块：说明插件本身不可用，回退注册表只会静默用错实现。
        # 注册表回退只保留给"没有 spec"的情况（上面已提前返回）。
        raise ConverterError(
            f"插件加载失败：无法从 {str_module or str_file or '?'} 解析转换器 {str_qualname or '?'}")

    obj: Any = module
    for str_part in str_qualname.split("."):
        try:
            obj = getattr(obj, str_part)
        except AttributeError as exc:
            raise ConverterError(
                f"无法在 {str_module or str_file} 中定位转换器 {str_qualname}") from exc
    return obj()


def cleaned_child_env() -> Dict[str, str]:
    """构造探测进程与转换子进程共用的清理环境（D7）。

    Returns:
        只保留运行必需项的环境字典：locale、Python 相关、PATH/HOME/TMPDIR 与 PYTHONPATH。

    Note:
        转换器是第三方代码，完整环境里的 SP_TOKEN 等凭据读出来就能外传；命令行同样会被
        ps 看到，因此凭据既不经环境也不经命令行传递。名称含 TOKEN、SECRET、PASSWORD、
        PASSWD、CREDENTIAL、KEY 的变量额外兜底剔除，避免遗留项进入子进程。
    """
    v_keep_prefixes = ("LC_", "LANG", "PYTHON")
    map_env = {
        str_key: str_value
        for str_key, str_value in os.environ.items()
        if str_key.startswith(v_keep_prefixes)
        or str_key in ("PATH", "HOME", "TMPDIR", "SYSTEMROOT")
    }
    # PYTHONPATH 传递父进程的导入路径：否则子进程找不到仓库模块，也找不到测试内
    # 或部署方在其自身路径上注册的转换器。
    v_paths = [str(p) for p in sys.path if p]
    if v_paths:
        str_existing = map_env.get("PYTHONPATH", "")
        map_env["PYTHONPATH"] = os.pathsep.join(
            v_paths + ([str_existing] if str_existing else []))
    # 明确兜底：任何遗留的令牌/凭据变量都不允许进入子进程。
    for str_key in list(map_env):
        if any(str_mark in str_key.upper()
               for str_mark in ("TOKEN", "SECRET", "PASSWORD", "PASSWD", "CREDENTIAL", "KEY")):
            map_env.pop(str_key, None)
    return map_env


def harden_parent_process() -> None:
    """设置 `PR_SET_DUMPABLE=0`，让同 UID 进程无法经 ptrace 读取父进程的 `/proc` 信息。

    Raises:
        WorkerSandboxError: 非 Linux、prctl 调用失败，或设置后校验仍可转储。

    Note:
        必须在接触凭据之前调用（CLI 已按此顺序）；拿到凭据后再调用只是缩小窗口，不能
        消除此前的暴露，本函数也不声称能消除。能力不足时保守失败，不留下"以为已保护"的
        Worker 进程。幂等，可重复调用。
    """
    if sys.platform != "linux":
        raise WorkerSandboxError(f"严格沙箱只支持 Linux，当前平台：{sys.platform}")
    try:
        libc = ctypes.CDLL("libc.so.6", use_errno=True)
        n_rc = libc.prctl(k_pr_set_dumpable, 0, 0, 0, 0)
    except (OSError, AttributeError) as exc:
        raise WorkerSandboxError(f"无法调用 prctl：{exc}") from exc
    if n_rc != 0:
        n_errno = ctypes.get_errno()
        raise WorkerSandboxError(
            f"设置 PR_SET_DUMPABLE=0 失败（errno={n_errno}: {os.strerror(n_errno)}）")
    if not parent_protection_active():
        raise WorkerSandboxError("PR_SET_DUMPABLE=0 设置后校验仍为可转储，拒绝继续")


def parent_protection_active() -> bool:
    """判断父进程当前是否处于 `PR_SET_DUMPABLE=0`；转换启动前用它再次核验。

    Returns:
        True 表示可转储位为 0；非 Linux 或 prctl 不可用时返回 False，按未保护处理。
    """
    if sys.platform != "linux":
        return False
    try:
        libc = ctypes.CDLL("libc.so.6", use_errno=True)
        return int(libc.prctl(k_pr_get_dumpable, 0, 0, 0, 0)) == 0
    except (OSError, AttributeError):
        return False


def _run_isolation_probe(v_cmd, **kwargs) -> subprocess.CompletedProcess:
    """运行探测命令，超时后不阻塞等待内核不可中断睡眠中的子进程。

    Args:
        v_cmd: 探测命令。
        kwargs: 透传给 Popen，例如 env。

    Returns:
        与 subprocess.run 同形的 CompletedProcess，stderr 只保留末尾部分。

    Note:
        subprocess.run 超时后还会无限期 wait；namespace 系统调用卡住时 SIGKILL 也不能
        立即完成。诊断写临时文件，避免管道排空同样无限等待。
    """
    with tempfile.TemporaryFile() as h_stderr:
        proc = subprocess.Popen(v_cmd, stdout=subprocess.DEVNULL, stderr=h_stderr,
                                start_new_session=True, **kwargs)
        try:
            proc.wait(timeout=k_probe_timeout_seconds)
        except BaseException:
            _signal_process_group(proc.pid, signal.SIGKILL)
            _kill_process_only(proc)
            _reap(proc)
            raise
        h_stderr.seek(0, os.SEEK_END)
        h_stderr.seek(max(0, h_stderr.tell() - k_max_converter_stderr_bytes))
        return subprocess.CompletedProcess(v_cmd, proc.returncode, b"", h_stderr.read())


def ensure_isolation_ready() -> None:
    """探测 user 与 network namespace 后端及真实 Python 运行环境，不可用即拒绝启动。

    Raises:
        WorkerSandboxError: 缺 unshare、探测超时、探测非零退出，或探测无法执行。

    Note:
        - 不能"告警后照常跑"：本机探测失败不证明所有目标主机失败，本机成功也不替代真实
          隔离。能力不足时唯一保守的处理是拒绝领取任务，由部署方先解决，不自动降级到未
          隔离子进程或容器。
        - 探测使用与转换相同的清理环境和解释器：宿主 shell 能建 namespace，不代表清理
          后的环境也能。
        - 成功结果在进程内缓存，失败不缓存，避免一次抖动被当成永久结论。缓存只用于跳过
          重复探测，实际转换命令始终带同一组 unshare 参数。
        - 探测必须覆盖真实入口：只建 ruleset 的空探测不能代表入口可用，缺少 /tmp、
          /dev/shm 与 /etc/passwd 的 allowlist 同样能通过。因此这里建真实工作目录交给
          `sandbox_child --probe <workdir>`，由子进程在 allowlist 生效后实际写读、断言
          凭据目录被拒、网卡只剩 lo；目录用完即删。
    """
    global _b_isolation_ready
    if _b_isolation_ready:
        return
    path_probe = Path(tempfile.mkdtemp(prefix="sp-sandbox-probe-", dir="/tmp"))
    v_cmd = [*k_isolation_argv_prefix, sys.executable, "-m", "sp_worker.sandbox_child",
             "--probe", str(path_probe)]
    try:
        try:
            proc = _run_isolation_probe(v_cmd, env=cleaned_child_env())
        except FileNotFoundError as exc:
            raise WorkerSandboxError(
                f"缺少隔离工具（{k_isolation_argv_prefix[0]}）：{exc}") from exc
        except subprocess.TimeoutExpired as exc:
            raise WorkerSandboxError(
                f"隔离探测超时（{k_probe_timeout_seconds:.0f} 秒）：{' '.join(v_cmd)}") from exc
        except OSError as exc:
            raise WorkerSandboxError(f"隔离探测无法执行：{exc}") from exc
        if proc.returncode != 0:
            v_detail = (proc.stderr or b"").decode("utf-8", "replace").strip().splitlines()
            str_hint = v_detail[-1] if v_detail else f"退出码 {proc.returncode}"
            raise WorkerSandboxError(
                f"无法建立转换隔离（{' '.join(k_isolation_argv_prefix)}）：{str_hint}")
    finally:
        shutil.rmtree(path_probe, ignore_errors=True)
    _b_isolation_ready = True


def _run_isolated_child(str_converter: str, js_args: Dict[str, Any], path_work: Path,
                        path_arguments: Path, path_result: Path,
                        d_timeout_seconds: float, fn_cancel,
                        str_action: str, str_actor: str, str_child: str) -> Dict[str, Any]:
    """在隔离子进程中执行一次子进程任务（转换或输入规划）并返回结果对象。

    Args:
        str_converter: 转换器名，用于失败信息与注册表回退。
        js_args: 写进参数文件的对象（含 `mode`）。
        path_work: 任务工作目录；子进程的 allowlist 与缓存都以它为根。
        path_arguments: 参数文件路径（工作目录内）。
        path_result: 结果文件路径（工作目录内）。
        d_timeout_seconds: 硬超时（秒）。
        fn_cancel: 可选取消检查回调；返回真值即终止子进程。
        str_action: 失败信息里的动作名（"转换"/"输入规划"）。
        str_actor: 失败信息里的执行者名（"转换器"/"规划器"）。
        str_child: 失败信息里的子进程名（"转换子进程"/"规划子进程"）。

    Returns:
        子进程写出的结果对象，含 `ok` 字段。

    Raises:
        WorkerSandboxError: 父进程未受保护、隔离启动失败，或终止后子进程仍未退出。
        ConverterTimeout: 超过硬超时，进程组已终止。
        ConverterCanceled: 取消命中，进程组已终止。
        ConverterError: 子进程非零退出、未产出结果文件，或结果文件超限。
    """
    # 参数经文件传递：输入条目可能很多，命令行有长度限制。
    path_arguments.write_text(json.dumps(js_args, ensure_ascii=False), encoding="utf-8")
    if path_result.exists():
        path_result.unlink()

    # 子进程启动前再次核验父进程保护状态：嵌入方若在接触凭据前漏调
    # harden_parent_process，这里必须拒绝启动，而不是替它"补一次"并假装暴露窗口不存在。
    if not parent_protection_active():
        raise WorkerSandboxError(
            f"父进程未处于 PR_SET_DUMPABLE=0 保护状态：拒绝启动{str_action}"
            "（调用方必须在读取凭据前调用 harden_parent_process）")
    # start_new_session + killpg：子进程任务可能自建子进程，杀整个进程组才能确保不留
    # 残余；只 kill 直接子进程会漏掉它派生的孙子进程。
    map_env = cleaned_child_env()
    # 隔离命令是固定的：任务参数不能关闭隔离，也不能选择宿主网络；同一组 unshare 参数
    # 每次都带，探测成功不构成省略隔离的理由（D7）。converter_child 入口会在加载任务
    # 参数和插件前建立 Landlock allowlist，避免把父 Worker 的凭据文件暴露给子进程。
    v_cmd = [*k_isolation_argv_prefix, sys.executable, "-m", "sp_worker.converter_child",
             str(path_work), str(path_arguments), str(path_result)]
    proc = subprocess.Popen(
        v_cmd,
        stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, start_new_session=True,
        env=map_env)
    # 进程组号在启动后立即取出并全程复用：start_new_session=True 让子进程自成一组
    # （pgid == pid），但父进程一旦先退出，os.getpgid(pid) 就会抛 ProcessLookupError；
    # 清理阶段再取组号必然失败——那时正是需要杀整组的时刻。
    try:
        n_pgid = os.getpgid(proc.pid)
    except (ProcessLookupError, PermissionError):
        n_pgid = proc.pid
    up_stderr = _BoundedPipe(proc.stderr, k_max_converter_stderr_bytes)
    up_stderr.start()
    try:
        _wait_cancellable(proc, fn_cancel, d_timeout_seconds, n_pgid)
    except subprocess.TimeoutExpired:
        _kill_process_group(proc, n_pgid)
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            logger.error("%s在 SIGKILL 后仍未退出：pid=%s", str_child, proc.pid)
            raise WorkerSandboxError(
                f"超时后{str_child}仍未退出，停止 Worker，等待主机恢复") from None
        raise ConverterTimeout(
            f"{str_action}超时（{d_timeout_seconds:.0f} 秒），进程已终止："
            f"{str_converter}") from None
    finally:
        up_stderr.join(5)
    stderr = up_stderr.bytes()

    if proc.returncode != 0:
        str_detail = (stderr or b"").decode("utf-8", "replace").strip().splitlines()
        str_hint = str_detail[-1] if str_detail else f"退出码 {proc.returncode}"
        # unshare 自己失败（缺工具/权限/namespace 被禁）意味着隔离根本没建立：这不是
        # "转换器失败"，必须按沙箱不可用拒绝，禁止退化成未隔离执行或重试（D7）。
        if any(str_line.startswith(("unshare:", "sandbox:")) for str_line in str_detail):
            raise WorkerSandboxError(f"{str_action}隔离启动失败：{str_hint}")
        # 结果文件优先：子进程已把异常文本写入，比 stderr 摘要完整。
        if path_result.exists():
            try:
                if path_result.stat().st_size > k_max_converter_result_bytes:
                    raise ConverterError(f"{str_actor}结果文件超过大小上限")
                js_failed = json.loads(path_result.read_text("utf-8"))
                if not js_failed.get("ok"):
                    raise ConverterError(str(js_failed.get("error") or str_hint))
            except json.JSONDecodeError:
                pass
        raise ConverterError(f"{str_actor}异常退出：{str_hint}")

    if not path_result.exists():
        raise ConverterError(f"{str_actor}未产生结果文件（可能被信号终止）")
    if path_result.stat().st_size > k_max_converter_result_bytes:
        raise ConverterError(f"{str_actor}结果文件超过大小上限")
    js_result = json.loads(path_result.read_text("utf-8"))
    if not js_result.get("ok"):
        raise ConverterError(str(js_result.get("error") or f"{str_action}失败"))
    return js_result


def run_converter_in_subprocess(str_converter: str, v_entries: List[Dict[str, Any]],
                                path_input_dir: Path, path_output_dir: Path,
                                js_parameters: Dict[str, Any], path_work: Path,
                                d_timeout_seconds: float = k_default_timeout_seconds,
                                js_spec: Optional[Dict[str, Any]] = None,
                                fn_cancel=None
                                ) -> List[Dict[str, Any]]:
    """在子进程中执行转换；超时或取消即终止进程组并抛对应异常。

    Args:
        str_converter: 转换器名，用于失败信息与注册表回退。
        v_entries: 输入条目。
        path_input_dir: 输入目录。
        path_output_dir: 输出目录。
        js_parameters: 转换参数。
        path_work: 任务工作目录，参数文件与结果文件落在这里。
        d_timeout_seconds: 硬超时（秒）。
        js_spec: 转换器引用；None 表示按注册表解析。
        fn_cancel: 可选取消检查回调；返回真值即终止子进程。

    Returns:
        子进程产出的条目列表，`local_path` 已还原为 Path。

    Raises:
        WorkerSandboxError: 父进程未受保护、隔离启动失败，或终止后子进程仍未退出。
        ConverterTimeout: 超过硬超时，进程组已终止。
        ConverterCanceled: 取消命中，进程组已终止。
        ConverterError: 转换器非零退出、未产出结果文件，或结果文件超限。
    """
    path_arguments = path_work / k_arguments_filename
    path_result = path_work / k_result_filename
    js_result = _run_isolated_child(
        str_converter,
        {"mode": k_child_mode_convert, "converter": str_converter, "spec": js_spec,
         "entries": v_entries, "input_dir": str(path_input_dir),
         "output_dir": str(path_output_dir), "parameters": js_parameters},
        path_work, path_arguments, path_result, d_timeout_seconds, fn_cancel,
        str_action="转换", str_actor="转换器", str_child="转换子进程")
    v_output: List[Dict[str, Any]] = []
    for item in js_result.get("entries") or []:
        js_entry = dict(item)
        if "local_path" in js_entry:
            js_entry["local_path"] = Path(str(js_entry["local_path"]))
        v_output.append(js_entry)
    return v_output


def run_planner_in_subprocess(str_converter: str, v_entries: List[Dict[str, Any]],
                              path_input_dir: Path, js_parameters: Dict[str, Any],
                              path_work: Path,
                              d_timeout_seconds: float = k_default_timeout_seconds,
                              js_spec: Optional[Dict[str, Any]] = None,
                              fn_cancel=None) -> Dict[str, Any]:
    """在隔离子进程中运行输入规划，返回计划对象。

    Args:
        str_converter: 转换器名，用于失败信息与注册表回退。
        v_entries: 输入条目（含 size/sha256）。
        path_input_dir: phase-A 已下载的输入目录。
        js_parameters: 规划参数（含冻结配置与唯一目标 episode）。
        path_work: 任务工作目录；规划的参数/结果文件放在其 `plan/` 子目录。
        d_timeout_seconds: 规划硬超时（秒）。
        js_spec: 转换器引用；None 表示按注册表解析。
        fn_cancel: 可选取消检查回调；返回真值即终止子进程。

    Returns:
        规划结果对象 `{episode_index, items, insufficient}`。

    Raises:
        WorkerSandboxError: 父进程未受保护、隔离启动失败，或终止后子进程仍未退出。
        ConverterTimeout: 超过硬超时，进程组已终止。
        ConverterCanceled: 取消命中，进程组已终止。
        ConverterError: 规划器非零退出、未产出结果文件、结果文件超限，或结果不是对象。

    Note:
        与转换共用同一组隔离参数、超时与进程组清理；规划只写 `plan/` 子目录，
        不覆盖转换的参数/结果文件。结果必须再经父进程 `input_plan.validate_plan`
        校验后才可下载。
    """
    path_plan = path_work / k_plan_dirname
    path_plan.mkdir(parents=True, exist_ok=True)
    path_arguments = path_plan / k_arguments_filename
    path_result = path_plan / k_result_filename
    js_result = _run_isolated_child(
        str_converter,
        {"mode": k_child_mode_plan, "converter": str_converter, "spec": js_spec,
         "entries": v_entries, "input_dir": str(path_input_dir),
         "parameters": js_parameters},
        path_work, path_arguments, path_result, d_timeout_seconds, fn_cancel,
        str_action="输入规划", str_actor="规划器", str_child="规划子进程")
    js_plan = js_result.get("plan")
    if not isinstance(js_plan, dict):
        raise ConverterError("规划器未返回合法的计划对象")
    return js_plan


# 隔离能力探测的成功结果缓存（失败不缓存，避免一次抖动被当成永久结论）。
# 缓存只用于跳过重复探测，实际转换命令始终带同一组 unshare 参数和 Landlock 入口。
_b_isolation_ready: bool = False


def _process_group_alive(n_pgid: int) -> bool:
    """判断进程组里是否还有成员；`killpg(pgid, 0)` 只检查存在性，不投递信号。

    Args:
        n_pgid: 进程组号。

    Returns:
        True 表示组内仍有成员，或组存在但当前 uid 无权发信号。

    Note:
        PermissionError 说明组确实存在但无权发信号（例如子进程被 setuid）：这种情况无法
        宣称已清理干净，按存活处理，交给后续 SIGKILL 尝试。
    """
    try:
        os.killpg(n_pgid, 0)
    except ProcessLookupError:
        return False
    except PermissionError:
        return True
    return True


def _kill_process_group(proc: subprocess.Popen, opt_n_pgid: Optional[int] = None) -> None:
    """先 SIGTERM，宽限后 SIGKILL；作用于该转换子进程自己创建的整个进程组。

    Args:
        proc: 转换子进程。
        opt_n_pgid: 启动时取出的进程组号；None 时现取，父进程已退出则取不到。

    Note:
        判定必须按进程组存活（killpg(pgid, 0) 直到 ESRCH），不能只看父进程 proc.poll()：
        父进程（转换入口）收到 SIGTERM 后先退出，而忽略 SIGTERM 的孙进程（ffmpeg 等）仍留
        在组里；父一退出就 return 会把这些进程留到任务取消或超时之后，继续占用 CPU 与工作
        目录。组号必须由调用方在启动时一次性取出并复用：父进程退出后 os.getpgid(pid) 会
        抛 ProcessLookupError，那时无法再算出组号。
    """
    if opt_n_pgid is None:
        try:
            n_pgid = os.getpgid(proc.pid)
        except (ProcessLookupError, PermissionError):
            # 组号已不可得：只能直接终止已知的直接子进程。
            _kill_process_only(proc)
            return
    else:
        n_pgid = opt_n_pgid

    if not _signal_process_group(n_pgid, signal.SIGTERM):
        # 组已不存在（ESRCH）：父进程与残留进程都已退出，只剩收尸。
        _reap(proc)
        return
    tp_deadline = time.monotonic() + k_kill_grace_seconds
    while time.monotonic() < tp_deadline:
        # 顺手回收直接子进程：僵尸进程仍算"组内存在"，不回收会让宽限期白等满。
        proc.poll()
        if not _process_group_alive(n_pgid):
            return
        time.sleep(k_kill_poll_seconds)
    # 宽限到期仍有存活成员：整组 SIGKILL（不可拦截，忽略 SIGTERM 的孙进程在这里终结）。
    _signal_process_group(n_pgid, signal.SIGKILL)
    _reap(proc)


def _signal_process_group(n_pgid: int, n_signal: int) -> bool:
    """向进程组投递信号。

    Args:
        n_pgid: 进程组号。
        n_signal: 信号编号。

    Returns:
        False 表示组已不存在，或无权投递。
    """
    try:
        os.killpg(n_pgid, n_signal)
    except ProcessLookupError:
        return False
    except PermissionError:
        logger.warning("无权向进程组 %s 投递信号 %s", n_pgid, n_signal)
        return False
    return True


def _kill_process_only(proc: subprocess.Popen) -> None:
    """组号不可得时的兜底：终止直接子进程（无法覆盖它派生的孙进程）。"""
    try:
        proc.kill()
    except (ProcessLookupError, PermissionError):
        pass


def _reap(proc: subprocess.Popen) -> None:
    """非阻塞回收直接子进程，避免留下僵尸。"""
    try:
        proc.poll()
    except (ProcessLookupError, PermissionError):
        pass
