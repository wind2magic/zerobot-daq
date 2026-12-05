"""转换器隔离入口：先建立 Landlock 文件 allowlist，再 exec 真实转换器。

- 网络隔离由父进程固定使用的 unshare 参数提供；文件隔离用 Landlock，不依赖 mount
  namespace 权限。
- 未列入 allowlist 的 Worker 凭据目录、宿主用户目录与其它可读文件对转换器不可见。
- allowlist 含运行时根、任务工作目录，以及转换器普遍依赖的共享 /tmp、/dev/shm 与只读
  账号/时区文件，取舍见 `setup_filesystem_sandbox`。
- 建立失败即非零退出，不退化成无文件边界的子进程。
"""

from __future__ import annotations

import ctypes
import errno
import json
import os
import shutil
import socket
import sys
import tempfile
from pathlib import Path


# Landlock 在主线 Linux 上使用固定 syscall 编号；这些编号在 x86_64/aarch64 等
# 支持架构上保持一致。能力不可用时 fail-closed，不退化为无文件边界的子进程。
k_sys_landlock_create_ruleset = 444
k_sys_landlock_add_rule = 445
k_sys_landlock_restrict_self = 446
k_landlock_create_ruleset_version = 1
# 查询 ABI 版本复用 create_ruleset 的系统调用号，第三个参数传
# LANDLOCK_CREATE_RULESET_VERSION（flags）。
k_sys_landlock_create_ruleset_version = k_sys_landlock_create_ruleset
k_min_landlock_abi = 3
k_landlock_rule_path_beneath = 1
k_pr_set_no_new_privs = 38

k_access_execute = 1 << 0
k_access_write_file = 1 << 1
k_access_read_file = 1 << 2
k_access_read_dir = 1 << 3
k_access_remove_dir = 1 << 4
k_access_remove_file = 1 << 5
k_access_make_char = 1 << 6
k_access_make_dir = 1 << 7
k_access_make_reg = 1 << 8
k_access_make_sock = 1 << 9
k_access_make_fifo = 1 << 10
k_access_make_block = 1 << 11
k_access_make_sym = 1 << 12
k_access_refer = 1 << 13
k_access_truncate = 1 << 14
k_access_all = (
    k_access_execute | k_access_write_file | k_access_read_file | k_access_read_dir |
    k_access_remove_dir | k_access_remove_file | k_access_make_char | k_access_make_dir |
    k_access_make_reg | k_access_make_sock | k_access_make_fifo | k_access_make_block |
    k_access_make_sym | k_access_refer | k_access_truncate
)
k_access_read_execute = k_access_execute | k_access_read_file | k_access_read_dir
# 目录里的常规读写：建/删文件与子目录、改写内容、重命名（REFER）。不含 EXECUTE 与
# MAKE_CHAR/MAKE_BLOCK：共享目录里不需要执行文件，也不需要造设备节点。
k_access_read_write = (
    k_access_read_file | k_access_write_file | k_access_read_dir |
    k_access_remove_dir | k_access_remove_file | k_access_make_dir |
    k_access_make_reg | k_access_make_sock | k_access_make_fifo |
    k_access_make_sym | k_access_refer | k_access_truncate
)

# 探测/测试共用：临时工作目录都放 /tmp 下（系统 TMPDIR 不保证存在）。
k_probe_workdir_prefix = "sp-sandbox-probe-"


class _RulesetAttr(ctypes.Structure):
    _fields_ = [("handled_access_fs", ctypes.c_uint64)]


class _PathBeneathAttr(ctypes.Structure):
    _fields_ = [("allowed_access", ctypes.c_uint64), ("parent_fd", ctypes.c_int)]


def _libc():
    """返回 libc 句柄，带 use_errno 以便读取 Errno。

    Returns:
        ctypes 的 CDLL 对象。
    """
    return ctypes.CDLL("libc.so.6", use_errno=True)


def _syscall(n_number: int, *v_args: int) -> int:
    """调用 libc.syscall 并按 long 传参。

    Args:
        n_number: 系统调用号。
        *v_args: 系统调用参数。

    Returns:
        系统调用返回值；负数表示失败，具体看 errno。
    """
    libc = _libc()
    fn_syscall = libc.syscall
    fn_syscall.restype = ctypes.c_long
    # libc.syscall 是可变参数函数；显式使用 long 传递指针地址和 fd，避免 ctypes
    # 默认把 64 位地址截断为 c_int。
    return int(fn_syscall(ctypes.c_long(n_number),
                          *(ctypes.c_long(n_arg) for n_arg in v_args)))


def _set_no_new_privs() -> None:
    """设置 PR_SET_NO_NEW_PRIVS：Landlock 要求先置该位。

    Raises:
        RuntimeError: prctl 返回非零。
    """
    libc = _libc()
    n_rc = libc.prctl(k_pr_set_no_new_privs, 1, 0, 0, 0)
    if n_rc != 0:
        n_errno = ctypes.get_errno()
        raise RuntimeError(
            f"设置 Landlock 前的 no_new_privs 失败（errno={n_errno}: {os.strerror(n_errno)}）")


def _open_path(str_path: str) -> int:
    """以 O_PATH 打开路径并带 O_CLOEXEC；文件本身不可读也能取到句柄。

    Args:
        str_path: 路径。

    Returns:
        文件描述符；调用方负责关闭。

    Raises:
        RuntimeError: 打开失败。
    """
    n_flags = getattr(os, "O_PATH", os.O_RDONLY) | os.O_CLOEXEC
    try:
        return os.open(str_path, n_flags)
    except OSError as exc:
        raise RuntimeError(f"打开沙箱 allowlist 路径失败：{str_path}: {exc}") from exc


def _add_path_rule(n_ruleset: int, str_path: str, u64_access: int,
                   b_required: bool = False) -> None:
    """向 ruleset 加一条 path-beneath 规则。

    Args:
        n_ruleset: ruleset 的文件描述符。
        str_path: 允许访问的路径。
        u64_access: 允许的权限位。
        b_required: True 表示路径必须存在，不存在即报错。

    Raises:
        RuntimeError: 必需路径不存在，或 add_rule 失败。
    """
    path_target = Path(str_path)
    if not path_target.exists():
        if b_required:
            raise RuntimeError(f"沙箱 allowlist 路径不存在：{str_path}")
        return
    n_parent = _open_path(str(path_target))
    try:
        attr = _PathBeneathAttr(u64_access, n_parent)
        n_rc = _syscall(k_sys_landlock_add_rule, n_ruleset,
                        k_landlock_rule_path_beneath,
                        ctypes.addressof(attr), 0)
        if n_rc != 0:
            n_errno = ctypes.get_errno()
            raise RuntimeError(
                f"加入 Landlock allowlist 失败：{str_path}（errno={n_errno}: "
                f"{os.strerror(n_errno)}）")
    finally:
        os.close(n_parent)


def landlock_abi_version() -> int:
    """查询内核支持的 Landlock ABI 版本。

    Returns:
        ABI 版本号；内核不支持时返回 -1，errno 不被清空，由调用方读取。

    Note:
        探测入口与测试共用同一查询，避免"能建 ruleset"与"支持所需权限位"两种口径分叉。
    """
    return int(_syscall(k_sys_landlock_create_ruleset_version, 0, 0,
                        k_landlock_create_ruleset_version))


def _require_landlock_abi() -> int:
    """校验内核 Landlock ABI 不低于最低要求。

    Returns:
        实际 ABI 版本号。

    Raises:
        RuntimeError: 无法查询 ABI，或版本过低。
    """
    n_abi = landlock_abi_version()
    if n_abi < 0:
        n_errno = ctypes.get_errno()
        raise RuntimeError(
            f"无法查询 Landlock ABI（errno={n_errno}: {os.strerror(n_errno)}）")
    if n_abi < k_min_landlock_abi:
        raise RuntimeError(
            f"Landlock ABI 过低：需要 >= {k_min_landlock_abi}，当前为 {n_abi}")
    return n_abi


def setup_filesystem_sandbox(path_work: Path | None = None,
                             v_extra_paths: list[str] | None = None) -> None:
    """建立最小运行时与任务工作目录的 allowlist，并施加到当前进程。

    Args:
        path_work: 任务工作目录，唯一可写目录；None 表示不加。
        v_extra_paths: 运行时不在 sys.path 或运行时根里、但确实需要读的路径（例如按文件
            路径加载的转换器插件）。目录按只读可执行放行，文件只放行读。

    Raises:
        RuntimeError: 非 Linux、内核不支持所需 Landlock，或加规则/施加失败。

    Note:
        只收紧当前进程及其后续 exec 的边界，调用后不可撤销。
    """
    if sys.platform != "linux":
        raise RuntimeError(f"严格文件沙箱只支持 Linux，当前平台：{sys.platform}")

    _set_no_new_privs()
    # REFER/TRUNCATE 是 ABI 2/3 才提供的权限位。严格文件边界不能在旧 ABI
    # 上悄悄减少受控操作，因此先查询并明确拒绝不满足最低版本的内核。
    _require_landlock_abi()
    attr = _RulesetAttr(k_access_all)
    n_ruleset = _syscall(k_sys_landlock_create_ruleset,
                         ctypes.addressof(attr), ctypes.sizeof(attr), 0)
    if n_ruleset < 0:
        n_errno = ctypes.get_errno()
        if n_errno in (errno.ENOSYS, errno.EOPNOTSUPP, errno.EINVAL):
            raise RuntimeError(
                f"当前内核不支持所需 Landlock 文件隔离（errno={n_errno}: "
                f"{os.strerror(n_errno)}）")
        raise RuntimeError(f"创建 Landlock ruleset 失败（errno={n_errno}: {os.strerror(n_errno)}）")

    try:
        # Python、依赖包、动态链接器和系统工具只读可执行；除下面显式列出的少数只读
        # 文件外不开放 /etc，也完全不开放 HOME、/var/lib/sp-worker 等目录，避免转换器
        # 读取同 UID 的凭据和状态文件。
        v_runtime = {
            str(Path(sys.executable).resolve().parent),
            str(Path(sys.prefix).resolve()),
            str(Path(sys.exec_prefix).resolve()),
            "/usr",
            "/bin",
            "/lib",
            "/lib64",
            str(Path(__file__).resolve().parents[1]),
        }
        for str_path in sys.path:
            if str_path:
                v_runtime.add(str(Path(str_path).resolve()))
        for str_path in sorted(v_runtime):
            _add_path_rule(n_ruleset, str_path, k_access_read_execute)

        # 转换参数、输入和输出都位于同一个任务工作目录；仅此目录可写。
        if path_work is not None:
            _add_path_rule(n_ruleset, str(Path(path_work).resolve()), k_access_all, True)
        # 常用空设备必须显式放行，避免 ffmpeg/Python 因无法打开 /dev/null 失败。
        _add_path_rule(n_ruleset, "/dev/null", k_access_read_file | k_access_write_file)
        # 随机源：Python 的 hashlib/random/numpy 在导入或生成临时名时会打开
        # /dev/urandom；不放行时真实转换以 "Unable to open /dev/urandom" 失败
        # （本机 qc-e2e 实测）。只给只读，不给写。
        _add_path_rule(n_ruleset, "/dev/urandom", k_access_read_file)
        _add_path_rule(n_ruleset, "/dev/random", k_access_read_file)
        _add_path_rule(n_ruleset, "/etc/ld.so.cache", k_access_read_file)

        # 共享 /tmp：转换器与依赖库（ffmpeg、Python tempfile、multiprocessing）会在
        # /tmp 建临时文件/套接字，不放行时真实转换以 EACCES 失败。代价是 /tmp 对
        # 转换器可读写：它能读到同机其它进程（含其它 Worker 任务）留在 /tmp 的明文。
        # 因此本 Worker 自己的任务参数/结果/输入输出一律放任务 work dir（随任务删除），
        # 不落在共享 /tmp；这条风险按"共享临时目录"接受，不以"文件已隔离"忽略。
        _add_path_rule(n_ruleset, "/tmp", k_access_read_write)
        # /dev/shm：Python multiprocessing 的共享内存/信号量/队列都落在 /dev/shm，
        # 只读会让多进程转换器在创建 segment 时失败，故给读写。
        _add_path_rule(n_ruleset, "/dev/shm", k_access_read_write)
        # 账号数据库只读：解析自身 uid/gid→用户名是 libc/NSS 与 ffmpeg 等的常规行为，
        # 不放行会让它们把"查不到用户"当致命错误。只开这两个文件，/etc 其余仍关闭：
        # /etc/sp（Worker 的 EnvironmentFile）与 /etc/shadow 依旧不可读。
        _add_path_rule(n_ruleset, "/etc/passwd", k_access_read_file)
        _add_path_rule(n_ruleset, "/etc/group", k_access_read_file)
        # 时区：/etc/localtime 一般是 /usr/share/zoneinfo 的符号链接，规则按解析后的
        # inode 生效（目标通常在已放行的 /usr）。不存在时跳过（容器/精简镜像常见）。
        _add_path_rule(n_ruleset, "/etc/localtime", k_access_read_file)
        # 插件定义文件：spec 走文件路径加载时（脚本内定义的转换器）运行时根里没有它，
        # 必须在加载前显式放行，否则解析会静默回退到注册表里的另一个实现。
        for str_path in v_extra_paths or ():
            path_extra = Path(str_path)
            if path_extra.is_dir():
                _add_path_rule(n_ruleset, str(path_extra.resolve()), k_access_read_execute)
            else:
                _add_path_rule(n_ruleset, str(path_extra), k_access_read_file)

        n_rc = _syscall(k_sys_landlock_restrict_self, n_ruleset, 0)
        if n_rc != 0:
            n_errno = ctypes.get_errno()
            raise RuntimeError(
                f"启用 Landlock 文件隔离失败（errno={n_errno}: {os.strerror(n_errno)}）")
    finally:
        os.close(n_ruleset)


def plugin_extra_paths(js_args: dict) -> list:
    """取 spec 指向的插件定义文件，供 allowlist 按文件只读放行。

    Args:
        js_args: 任务参数，读 `spec.module_file`。

    Returns:
        插件文件路径列表；非 .py 或文件不存在时为空列表。

    Note:
        内置转换器与已安装插件走模块导入，其目录已在 sys.path 的只读放行里；只有脚本或
        测试内定义、需要按文件路径加载的转换器要单独放行，且不能整棵目录放行（可能含凭据
        文件）。`sandbox_child` 建外层 allowlist、`converter_child` 建内层，两层都要看到
        插件路径，否则内层能读而外层仍拒绝。
    """
    js_spec = (js_args or {}).get("spec") or {}
    str_file = str(js_spec.get("module_file") or "")
    if str_file.endswith(".py") and Path(str_file).is_file():
        return [str_file]
    return []


def read_converter_arguments(path_work: Path):
    """读任务参数文件；不存在或不可解析时返回 None。

    Args:
        path_work: 任务工作目录。

    Returns:
        参数对象；文件缺失、不可读或不是合法 JSON 时返回 None。

    Note:
        文件名常量定义在 `sandbox.py`，这里延迟导入：否则探测路径为读一个常量就要加载
        converters 的整条依赖链（pyarrow/pandas 插件等）。
    """
    from .sandbox import k_arguments_filename

    path_args = Path(path_work) / k_arguments_filename
    if not path_args.is_file():
        return None
    try:
        return json.loads(path_args.read_text("utf-8"))
    except (OSError, ValueError):
        return None


def _probe_writable(str_dir: str, str_tag: str) -> None:
    """在目录内建文件、读回、删除；任一步失败都说明 allowlist 缺该目录。

    Args:
        str_dir: 待验证的可写目录。
        str_tag: 探测文件名标签，用于区分并发探测。

    Raises:
        RuntimeError: 写入或读回失败，或读回内容不一致。
    """
    path_file = Path(str_dir) / f"{k_probe_workdir_prefix}{str_tag}-{os.getpid()}"
    try:
        path_file.write_text("probe", encoding="utf-8")
        if path_file.read_text(encoding="utf-8") != "probe":
            raise RuntimeError(f"沙箱探测读回内容不一致：{path_file}")
    except OSError as exc:
        raise RuntimeError(f"沙箱 allowlist 未放行可写目录 {str_dir}：{exc}") from exc
    finally:
        try:
            path_file.unlink()
        except OSError:
            pass


def _probe_readable(str_path: str) -> None:
    """确认只读文件可读；文件不存在时跳过。

    Args:
        str_path: 待验证的只读文件。

    Raises:
        RuntimeError: 文件存在但读失败。
    """
    if not Path(str_path).exists():
        # 精简镜像可能没有账号数据库文件：文件不存在就没有"必须可读"的断言对象，
        # 放行规则本身无害。
        return
    try:
        with open(str_path, "rb") as h_file:
            h_file.read(1)
    except OSError as exc:
        raise RuntimeError(f"沙箱 allowlist 缺少只读文件 {str_path}：{exc}") from exc


def _probe_denied(str_path: str) -> None:
    """断言未列入 allowlist 的路径被 Landlock 拒绝。

    Args:
        str_path: 待验证的路径。

    Raises:
        RuntimeError: 访问成功，或失败原因不是权限拒绝。

    Note:
        必须区分"被规则拒绝"与"本来就打不开"，否则探测结果说明不了 allowlist 生效。
    """
    try:
        if Path(str_path).is_dir():
            os.listdir(str_path)
        else:
            with open(str_path, "rb") as h_file:
                h_file.read(1)
    except PermissionError:
        return
    except OSError as exc:
        raise RuntimeError(
            f"沙箱探测 {str_path} 的错误不是 Landlock 拒绝（{type(exc).__name__}: {exc}）") from exc
    raise RuntimeError(f"沙箱未拒绝访问未列入 allowlist 的路径：{str_path}")


def probe_filesystem_sandbox(path_work: Path) -> None:
    """在真实工作目录上建立 allowlist，并逐项验证读写与拒绝行为。

    Args:
        path_work: 用于探测的任务工作目录；由调用方创建与清理。

    Raises:
        RuntimeError: allowlist 建立失败，或任一项验证不符（可写目录、只读文件、凭据
            目录拒绝、回环网卡）。

    Note:
        只建 ruleset 的空探测不能代表真实入口：缺少 /tmp、/dev/shm、/etc/passwd 的
        allowlist 同样能通过，直到真实转换器写临时目录才以 EACCES 暴露。因此探测使用与
        转换相同的工作目录，并实际写读、断言凭据目录被拒、网卡只剩回环。
    """
    setup_filesystem_sandbox(path_work)
    _probe_writable(str(path_work), "work")
    _probe_writable("/tmp", "tmp")
    if Path("/dev/shm").is_dir():
        _probe_writable("/dev/shm", "shm")
    _probe_readable("/etc/passwd")
    _probe_readable("/etc/group")
    # Worker 凭据目录（EnvironmentFile 所在）必须不可读：明文密码/令牌不能进转换器。
    if Path("/etc/sp").exists():
        _probe_denied("/etc/sp")
    v_names = sorted(str_name for _, str_name in socket.if_nameindex())
    if v_names != ["lo"]:
        raise RuntimeError(f"网络 namespace 非回环：{v_names}")


def main(v_argv: list[str] | None = None) -> int:
    """隔离入口：`--probe` 只做探测，否则建 allowlist 后 exec 转换子进程。

    Args:
        v_argv: 命令行参数；None 时取 sys.argv。

    Returns:
        退出码：0 探测通过，2 用法错误，125 沙箱建立失败。正常路径不返回，进程已被
        exec 替换。
    """
    v_args = list(v_argv if v_argv is not None else sys.argv[1:])
    try:
        if v_args[:1] == ["--probe"]:
            if len(v_args) == 1:
                # 无参兼容：探测自建并自删临时工作目录（生产由 sandbox.py 传目录）。
                path_work = Path(tempfile.mkdtemp(prefix=k_probe_workdir_prefix, dir="/tmp"))
                try:
                    probe_filesystem_sandbox(path_work)
                finally:
                    shutil.rmtree(path_work, ignore_errors=True)
            elif len(v_args) == 2:
                # 调用方传入的目录由调用方清理，探测不删别人的工作目录。
                probe_filesystem_sandbox(Path(v_args[1]))
            else:
                raise RuntimeError(f"--probe 最多接受一个工作目录：{v_args}")
            return 0
        if len(v_args) != 1:
            print("用法: python -m sp_worker.sandbox_child <work_dir> | --probe [<work_dir>]",
                  file=sys.stderr)
            return 2
        path_work = Path(v_args[0])
        # 外层 allowlist 也要放行插件定义文件：随后 exec 的 converter_child 会再建一层，
        # 两层都放行才能加载按文件路径定义的插件（否则外层拒绝读、内层无从补救）。
        setup_filesystem_sandbox(
            path_work,
            v_extra_paths=plugin_extra_paths(read_converter_arguments(path_work) or {}))
        os.execve(sys.executable,
                  [sys.executable, "-m", "sp_worker.converter_child", v_args[0]],
                  os.environ)
    except BaseException as exc:  # noqa: BLE001 - 沙箱失败必须转成明确的非零退出
        print(f"sandbox: {type(exc).__name__}: {exc}", file=sys.stderr)
        return 125
    return 125


if __name__ == "__main__":
    raise SystemExit(main())
