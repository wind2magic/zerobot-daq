"""本地恢复记录与断点状态。

- 恢复记录保存服务地址、项目标识、令牌摘要指纹、文件大小与属性、upload_id 与幂等键，
  不保存明文令牌，避免状态文件泄漏直接导致凭据泄漏。
- 指纹是 SHA-256 的 16 位不可逆短标识，用于防止不同令牌之间错误复用同一会话。
- 所有恢复状态与断点文件的读、写、replace、unlink 都相对受管目录句柄（dirfd）完成，
  目录逐层以 O_DIRECTORY|O_NOFOLLOW 打开，路径解析不先跟随链接。
- 父目录或叶文件被预置为符号链接、或状态目录允许其他账号写入时，抛
  SpLocalPathError，不沿链接覆盖目录外文件。
- 不支持安全目录句柄（O_DIRECTORY/O_NOFOLLOW）的平台不得宣称同等防护：恢复状态写入
  抛 SpLocalPathError。
"""

from __future__ import annotations

import contextlib
import ctypes
import errno
import functools
import hashlib
import json
import os
import secrets
import stat as stat_module
import threading
import time
from pathlib import Path
from typing import Any, Optional

from .errors import SpDestinationExistsError, SpLocalPathError, SpStateError

k_record_version = 1
k_token_fingerprint_len = 16
k_default_state_dir_name = "sp_client"
# 受管目录（状态目录、断点目录）创建权限：仅本账号可读写执行。
k_state_dir_mode = 0o700

# 临时文件名必须在同进程内全局唯一：只用 pid 时，多个线程（如 upload_files 的并发
# 上传）写不同目标会落到同一个名字并互相截断。随机段与独占创建（O_CREAT|O_EXCL）
# 共同保证唯一性，序号只是附加冗余。
_mtx_tmp_seq = threading.Lock()
_n_tmp_seq = 0


def _unique_tmp_suffix() -> str:
    global _n_tmp_seq
    with _mtx_tmp_seq:
        _n_tmp_seq += 1
        n_seq = _n_tmp_seq
    return f".tmp{os.getpid()}.{threading.get_ident()}.{n_seq}"


def token_fingerprint(opt_token: Optional[str]) -> str:
    """令牌的不可逆短标识；无令牌时返回空串。"""

    if not opt_token:
        return ""
    return hashlib.sha256(opt_token.encode("utf-8")).hexdigest()[:k_token_fingerprint_len]


# ---------------------------------------------------------------------------
# 受管目录句柄
# ---------------------------------------------------------------------------


def _dir_open_flags() -> int:
    return (
        os.O_RDONLY
        | getattr(os, "O_DIRECTORY", 0)
        | getattr(os, "O_NOFOLLOW", 0)
        | getattr(os, "O_CLOEXEC", 0)
    )


def _require_safe_dir_support() -> None:
    if not hasattr(os, "O_DIRECTORY") or not hasattr(os, "O_NOFOLLOW"):
        raise SpLocalPathError(
            "当前平台不支持安全目录句柄（O_DIRECTORY/O_NOFOLLOW），"
            "拒绝读写本地恢复状态；Linux 下可用")


def _descend_dir(n_fd_parent: int, str_name: str, b_create: bool, n_mode: int) -> int:
    """打开 n_fd_parent 下的子目录 str_name。

    Returns:
        新目录 fd；成功时父 fd 已关闭。

    Raises:
        SpLocalPathError: 组件是符号链接或非目录。

    Note:
        失败时父 fd 仍由调用方关闭。
    """
    try:
        try:
            n_fd_new = os.open(str_name, _dir_open_flags(), dir_fd=n_fd_parent)
        except FileNotFoundError:
            if not b_create:
                raise
            try:
                os.mkdir(str_name, n_mode, dir_fd=n_fd_parent)
            except FileExistsError:
                pass
            n_fd_new = os.open(str_name, _dir_open_flags(), dir_fd=n_fd_parent)
    except OSError as exc:
        if exc.errno in (errno.ELOOP, errno.ENOTDIR):
            raise SpLocalPathError(
                f"本地状态路径组件不安全（符号链接或非目录）: {str_name}") from exc
        raise
    os.close(n_fd_parent)
    return n_fd_new


def _verify_managed_dir(n_fd: int, path_dir, b_check_owner: bool) -> None:
    st_dir = os.fstat(n_fd)
    if not stat_module.S_ISDIR(st_dir.st_mode):
        raise SpLocalPathError(f"受管状态路径不是目录: {path_dir}")
    if not b_check_owner:
        return
    if hasattr(os, "geteuid") and st_dir.st_uid != os.geteuid():
        raise SpLocalPathError(f"受管状态目录不属于当前账号，拒绝使用: {path_dir}")
    if st_dir.st_mode & 0o022:
        raise SpLocalPathError(
            f"受管状态目录允许其他账号写入，拒绝使用: {path_dir}")


def open_managed_dir(path_dir, b_create: bool = False, n_mode: int = k_state_dir_mode,
                     b_check_owner: bool = True) -> int:
    """逐层 O_DIRECTORY|O_NOFOLLOW 打开目录，返回 fd（调用方负责关闭）。

    Args:
        path_dir: 目录路径，先经 abspath 规范化。
        b_create: 是否创建缺失组件（权限 n_mode）。
        n_mode: 新建组件的权限位。
        b_check_owner: 是否要求末级目录属于当前账号且不可被其他账号写入。

    Returns:
        打开的目录 fd。

    Raises:
        SpLocalPathError: 平台不支持安全目录句柄、根目录打开失败、组件是符号链接或非
            目录，或末级目录的属主/权限不满足要求。

    Note:
        b_check_owner=True 用于状态与断点目录；用户自选的目标输出目录改用 False，只保证
        逐组件不跟随符号链接，不因共享目录属性拒绝合法下载。路径仍逐组件打开，因此中间
        或末级组件是符号链接都会失败。
    """
    _require_safe_dir_support()
    str_abs = os.path.abspath(str(Path(path_dir).expanduser()))
    try:
        n_fd = os.open(os.sep, _dir_open_flags())
    except OSError as exc:
        raise SpLocalPathError(f"无法打开根目录: {exc}") from exc
    try:
        for str_part in str_abs.split(os.sep):
            if not str_part:
                continue
            n_fd = _descend_dir(n_fd, str_part, b_create, n_mode)
        _verify_managed_dir(n_fd, path_dir, b_check_owner)
        return n_fd
    except BaseException:
        os.close(n_fd)
        raise


def ensure_state_dir(path_dir) -> None:
    """创建（0700）并核验受管状态目录；不安全则抛 SpLocalPathError。"""
    os.close(open_managed_dir(path_dir, b_create=True))


# ---------------------------------------------------------------------------
# 目标路径的跨进程下载锁
# ---------------------------------------------------------------------------


@contextlib.contextmanager
def _flock_path(str_abs_key: str, path_lock_dir: Path):
    """在 path_lock_dir 下按绝对 key 的摘要取跨进程排他 flock。"""
    try:
        import fcntl
    except ImportError as exc:  # pragma: no cover - 非 POSIX 平台
        raise SpLocalPathError(
            "当前平台不支持进程间文件锁（fcntl），拒绝下载到本地目标") from exc

    str_digest = hashlib.sha256(str_abs_key.encode("utf-8", "surrogateescape")).hexdigest()
    n_fd_dir = open_managed_dir(path_lock_dir, b_create=True)
    n_fd_lock = -1
    try:
        str_name = f"{str_digest}.lock"
        try:
            n_fd_lock = os.open(
                str_name,
                os.O_RDWR | os.O_CREAT | getattr(os, "O_NOFOLLOW", 0)
                | getattr(os, "O_CLOEXEC", 0),
                0o600,
                dir_fd=n_fd_dir,
            )
        except OSError as exc:
            raise SpLocalPathError(f"无法打开目标下载锁: {path_lock_dir / str_name}") from exc
        st_lock = os.fstat(n_fd_lock)
        if not stat_module.S_ISREG(st_lock.st_mode) or st_lock.st_nlink > 1:
            raise SpLocalPathError(
                f"目标下载锁不是安全的普通文件（符号链接/多链接）: {path_lock_dir / str_name}")
        fcntl.flock(n_fd_lock, fcntl.LOCK_EX)
        yield
    finally:
        if n_fd_lock >= 0:
            try:
                fcntl.flock(n_fd_lock, fcntl.LOCK_UN)
            except OSError:
                pass
            os.close(n_fd_lock)
        os.close(n_fd_dir)


@contextlib.contextmanager
def destination_lock(path_dest):
    """同一目标路径的下载临界区（跨进程 flock）。

    - 同一目标始终使用同一个受管 partial 名字（<目标父>/.sp_client/tmp），而断点状态
      读取、partial 写入、摘要计算与最终安装之间没有天然互斥：两个独立客户端或进程同时
      下载到同一目标时，一方会截断另一方写了一半的 partial，随后"校验通过"的一方可能
      把另一方的字节安装成自己的结果。
    - 因此用 <目标父>/.sp_client/locks/<目标绝对路径摘要>.lock 上的 flock(LOCK_EX) 把
      整个下载过程（含 preflight 与安装）串行化。
    - 锁文件常驻不删：删除会让"已打开旧 inode 的 A"与"新建同名锁的 B"同时持锁。
    - 锁目录与锁文件均由受管目录句柄创建（0700/0600、O_NOFOLLOW），不影响目标目录的
      既有权限语义。

    Raises:
        SpLocalPathError: 平台不支持 fcntl，或锁目录、锁文件不安全。
    """

    path_dest = Path(path_dest).expanduser()
    # 用词法绝对路径定址，锁目录由受管目录句柄逐层 O_NOFOLLOW 打开：父目录是符号链接
    # 时在创建任何东西之前就抛 SpLocalPathError（下载逃逸检查），不会先在链接目标里留下
    # .sp_client。换成 realpath 会把锁目录直接建到链接目标里。
    str_parent = os.path.abspath(str(path_dest.parent))
    str_abs_dest = os.path.join(str_parent, path_dest.name)
    with _flock_path(str_abs_dest, Path(str_parent) / ".sp_client" / "locks"):
        yield


@contextlib.contextmanager
def package_lock(path_dir):
    """整包下载的目录级临界区（跨进程 flock）。

    ``download_package`` 会先撤销旧完成标记再改写目标文件。标记撤销与第一条文件写入
    必须对同一目标目录的所有下载者互斥；否则两个覆盖下载交错时，A 的旧标记可能留到
    B 的失败之后，目录内容属于 B 却仍被声明为 A 完整。
    """

    path_dir = Path(path_dir).expanduser()
    str_abs_dir = os.path.abspath(str(path_dir))
    with _flock_path(str_abs_dir, Path(str_abs_dir) / ".sp_client" / "locks"):
        yield


def serialized_download(fn):
    """把 ``download_blob`` 的全程按目标路径串行化（跨客户端、跨进程）。

    Note:
        装饰器固定取 ``download_blob(self, str_blob_id, dest, ...)`` 的目标参数；锁在
        preflight 之前获取，直到安装与断点状态清理之后才释放，保证"成功结果的摘要等于
        实际安装字节"在并发下仍成立。
    """

    @functools.wraps(fn)
    def wrapper(self, str_blob_id, dest, *v_args, **js_kwargs):
        with destination_lock(dest):
            return fn(self, str_blob_id, dest, *v_args, **js_kwargs)

    return wrapper


# ---------------------------------------------------------------------------
# 文件操作：一律相对受管目录句柄
# ---------------------------------------------------------------------------


def atomic_write_json(path_file, js_value: Any, n_mode: int = 0o600) -> None:
    """相对受管目录原子写 JSON。

    流程：随机名加 O_CREAT|O_EXCL|O_NOFOLLOW 创建，权限取 n_mode（默认 0600），写入
    与 fsync 后 replace，再 fsync 父目录；未提交的临时名在 finally 删除。

    Raises:
        SpLocalPathError: 临时文件无法独占创建（可能是符号链接）。
    """

    path_file = Path(path_file)
    n_fd_dir = open_managed_dir(path_file.parent, b_create=True)
    str_tmp: Optional[str] = None
    try:
        str_tmp = f".{path_file.name}.{secrets.token_hex(8)}{_unique_tmp_suffix()}"
        try:
            n_fd = os.open(
                str_tmp,
                os.O_WRONLY | os.O_CREAT | os.O_EXCL | getattr(os, "O_NOFOLLOW", 0)
                | getattr(os, "O_CLOEXEC", 0),
                n_mode,
                dir_fd=n_fd_dir,
            )
        except OSError as exc:
            raise SpLocalPathError(
                f"无法独占创建本地状态临时文件（可能是符号链接）: {path_file}") from exc
        with os.fdopen(n_fd, "w", encoding="utf-8") as h_file:
            json.dump(js_value, h_file, ensure_ascii=False, sort_keys=True)
            h_file.flush()
            os.fsync(h_file.fileno())
        os.replace(str_tmp, path_file.name, src_dir_fd=n_fd_dir, dst_dir_fd=n_fd_dir)
        str_tmp = None
        os.fsync(n_fd_dir)
    finally:
        if str_tmp is not None:
            try:
                os.unlink(str_tmp, dir_fd=n_fd_dir)
            except OSError:
                pass
        os.close(n_fd_dir)


def read_json_file(path_file) -> Optional[dict]:
    """相对受管目录读取 JSON。

    Returns:
        解析出的对象；目录或文件不存在、内容损坏、叶文件是符号链接时返回 None。

    Raises:
        SpLocalPathError: 父目录是符号链接等不安全情形（不静默当作缺失）。
    """

    path_file = Path(path_file)
    try:
        n_fd_dir = open_managed_dir(path_file.parent, b_create=False)
    except FileNotFoundError:
        return None
    try:
        try:
            n_fd = os.open(
                path_file.name,
                os.O_RDONLY | getattr(os, "O_NOFOLLOW", 0) | getattr(os, "O_CLOEXEC", 0),
                dir_fd=n_fd_dir,
            )
        except OSError:
            # 叶文件是符号链接（ELOOP）或缺失：都当作没有可读记录。
            return None
        with os.fdopen(n_fd, "r", encoding="utf-8") as h_file:
            try:
                js_value = json.load(h_file)
            except ValueError:
                return None
        return js_value if isinstance(js_value, dict) else None
    finally:
        os.close(n_fd_dir)


def remove_file(path_file) -> None:
    """相对受管目录 unlink；目录缺失或不安全时静默跳过（清理是尽力而为）。"""

    path_file = Path(path_file)
    try:
        n_fd_dir = open_managed_dir(path_file.parent, b_create=False)
    except (FileNotFoundError, SpLocalPathError):
        return
    try:
        try:
            os.unlink(path_file.name, dir_fd=n_fd_dir)
        except OSError:
            pass
    finally:
        os.close(n_fd_dir)


def remove_file_strict(path_file) -> None:
    """相对受管目录严格 unlink 并 fsync 父目录。

    Args:
        path_file: 要删除的受管文件路径。

    Raises:
        SpLocalPathError: 父目录不安全、unlink 失败（含权限/只读/非空目录等），或父目录
            fsync 失败。

    Note:
        只容忍“父目录或叶文件确实不存在”：父目录不存在时不可能有标记文件；叶文件不存在
        时无需撤销。其余错误必须让调用方中止后续写入，不能把“旧完成标记还在”当成成功
        清理——那会让新内容继续被旧标记声明完整。
    """

    path_file = Path(path_file)
    try:
        n_fd_dir = open_managed_dir(path_file.parent, b_create=False)
    except FileNotFoundError:
        return
    except SpLocalPathError:
        raise
    try:
        try:
            os.unlink(path_file.name, dir_fd=n_fd_dir)
        except FileNotFoundError:
            return
        except OSError as exc:
            raise SpLocalPathError(
                f"无法撤销旧完成标记 {path_file}：{exc}") from exc
        try:
            os.fsync(n_fd_dir)
        except OSError as exc:
            raise SpLocalPathError(
                f"撤销旧完成标记后无法 fsync 父目录 {path_file.parent}：{exc}") from exc
    finally:
        os.close(n_fd_dir)


def _stat_relative(path_partial: Path):
    """返回断点文件在受管目录内的 stat_result；缺失返回 None。"""

    try:
        n_fd_dir = open_managed_dir(path_partial.parent, b_create=False)
    except FileNotFoundError:
        return None
    try:
        try:
            st_file = os.stat(path_partial.name, dir_fd=n_fd_dir, follow_symlinks=False)
        except FileNotFoundError:
            return None
        if stat_module.S_ISLNK(st_file.st_mode):
            raise SpLocalPathError(f"断点临时文件是符号链接，拒绝使用: {path_partial}")
        return st_file
    finally:
        os.close(n_fd_dir)


def open_partial(path_partial, b_append: bool):
    """打开断点临时数据文件。

    Args:
        path_partial: 断点文件路径，相对受管目录打开。
        b_append: True 时定位到末尾追加；False 时截断为零长度。

    Returns:
        以 r+b 或 wb 模式打开的文件对象。

    Raises:
        SpLocalPathError: 文件不可写、是符号链接、非普通文件，或存在多链接。

    Note:
        O_NOFOLLOW 拒绝符号链接，创建即 0600；先核验身份再截断——带 O_TRUNC 的 open 会在
        核验前就把别名指向的内容清空。
    """

    path_partial = Path(path_partial)
    n_fd_dir = open_managed_dir(path_partial.parent, b_create=True)
    try:
        # 不带 O_TRUNC/O_APPEND：先以最小权限打开并核验，再决定如何定位/截断。
        flags = os.O_WRONLY | os.O_CREAT
        flags |= getattr(os, "O_CLOEXEC", 0) | getattr(os, "O_NOFOLLOW", 0)
        try:
            n_fd = os.open(path_partial.name, flags, 0o600, dir_fd=n_fd_dir)
        except OSError as exc:
            raise SpLocalPathError(
                f"断点临时文件不可写（可能是符号链接）: {path_partial}") from exc
        try:
            st_file = os.fstat(n_fd)
            if not stat_module.S_ISREG(st_file.st_mode):
                raise SpLocalPathError(f"断点临时文件不是普通文件: {path_partial}")
            if st_file.st_nlink > 1:
                raise SpLocalPathError(
                    f"断点临时文件存在多链接（hardlink），拒绝写入: {path_partial}")
            if b_append:
                os.lseek(n_fd, 0, os.SEEK_END)
            else:
                os.ftruncate(n_fd, 0)
        except BaseException:
            os.close(n_fd)
            raise
        return os.fdopen(n_fd, "r+b" if b_append else "wb")
    finally:
        os.close(n_fd_dir)


def partial_size(path_dest) -> int:
    """已下载断点前缀的字节数；文件不存在返回 0，符号链接/多链接抛错。"""

    path_partial, _ = partial_paths(path_dest)
    st_file = _stat_relative(path_partial)
    if st_file is None:
        return 0
    if not stat_module.S_ISREG(st_file.st_mode):
        raise SpLocalPathError(f"断点临时文件不是普通文件: {path_partial}")
    if st_file.st_nlink > 1:
        raise SpLocalPathError(
            f"断点临时文件存在多链接（hardlink），拒绝续传: {path_partial}")
    return int(st_file.st_size)


def open_partial_reader(path_partial):
    """只读打开断点前缀（用于续传前重算本地 SHA）：O_NOFOLLOW、拒绝多链接。"""

    path_partial = Path(path_partial)
    n_fd_dir = open_managed_dir(path_partial.parent, b_create=False)
    try:
        try:
            n_fd = os.open(
                path_partial.name,
                os.O_RDONLY | getattr(os, "O_NOFOLLOW", 0) | getattr(os, "O_CLOEXEC", 0),
                dir_fd=n_fd_dir,
            )
        except OSError as exc:
            raise SpLocalPathError(f"断点临时文件不可读: {path_partial}") from exc
        try:
            st_file = os.fstat(n_fd)
            if not stat_module.S_ISREG(st_file.st_mode):
                raise SpLocalPathError(f"断点临时文件不是普通文件: {path_partial}")
            if st_file.st_nlink > 1:
                raise SpLocalPathError(
                    f"断点临时文件存在多链接（hardlink），拒绝续传: {path_partial}")
        except BaseException:
            os.close(n_fd)
            raise
        return os.fdopen(n_fd, "rb")
    finally:
        os.close(n_fd_dir)


def _install_no_clobber(n_fd_src: int, n_fd_dst: int, path_partial: Path, path_dest: Path) -> None:
    """不覆盖安装：优先用 hardlink 原子抢占目标名，成功后才删断点文件。

    - link 在目标已存在时以 EEXIST 原子失败，没有先检查再安装的间隙，因此下载期间被
      用户或另一个下载新建的同名文件一定不会被替换。
    - 两个名字都在目标父目录之下（断点目录是 <目标父>/.sp_client/tmp），目录组件以
      O_NOFOLLOW 打开，link 总在同一文件系统内完成。
    - 目标盘不支持 hardlink（exFAT/FAT 等）时改用 renameat2(RENAME_NOREPLACE)，同样由
      内核原子判定目标不存在。
    - 两者都不可用时安全失败（SpLocalPathError），不退回"EXCL 占位 + replace"：占位与
      replace 之间的窗口里目标名可被他人删除并重建，replace 会覆盖那个新 inode。

    Raises:
        SpDestinationExistsError: 目标已存在。
        SpLocalPathError: 断点文件不安全，或文件系统不支持原子安装。
    """

    try:
        st_partial = os.stat(path_partial.name, dir_fd=n_fd_src, follow_symlinks=False)
    except FileNotFoundError as exc:
        raise SpLocalPathError(f"断点文件缺失，无法提交: {path_partial}") from exc
    if not stat_module.S_ISREG(st_partial.st_mode) or st_partial.st_nlink > 1:
        raise SpLocalPathError(
            f"断点临时文件不安全（符号链接/非普通文件/多链接），拒绝提交: {path_partial}")
    try:
        os.link(path_partial.name, path_dest.name,
                src_dir_fd=n_fd_src, dst_dir_fd=n_fd_dst)
    except FileExistsError as exc:
        raise SpDestinationExistsError(
            f"目标已存在（下载期间被新建），拒绝覆盖: {path_dest}") from exc
    except OSError as exc:
        # 目标盘不支持 hardlink（如 exFAT/FAT）：改用原子 no-replace 改名。
        if exc.errno not in (errno.EXDEV, errno.EPERM, errno.ENOTSUP, errno.EOPNOTSUPP):
            raise
        _install_no_clobber_via_rename(n_fd_src, n_fd_dst, path_partial, path_dest)
        return
    # 目标名已被 link 原子占住；断点名只是本进程的中间产物，删不掉也不影响安装结果。
    try:
        os.unlink(path_partial.name, dir_fd=n_fd_src)
    except OSError:
        pass
    os.fsync(n_fd_src)


# renameat2 flags（linux/fs.h）；只在支持的系统上使用，缺失时安全失败。
k_rename_noreplace = 1
# 原子 no-replace 改名不可用（无 glibc 包装/内核不支持）时，拒绝安装的 errno。
_rename_noreplace_unsupported = frozenset(
    {errno.ENOSYS, errno.EINVAL, errno.ENOTSUP, errno.EOPNOTSUPP}
)


def _load_renameat2():
    """加载 libc 的 renameat2 包装；不存在返回 None（调用方安全失败，不降级）。"""

    try:
        h_libc = ctypes.CDLL(None, use_errno=True)
        fn_renameat2 = h_libc.renameat2
    except (AttributeError, OSError):
        return None
    fn_renameat2.argtypes = [ctypes.c_int, ctypes.c_char_p, ctypes.c_int, ctypes.c_char_p,
                             ctypes.c_uint]
    fn_renameat2.restype = ctypes.c_int
    return fn_renameat2


def _rename_no_replace(n_fd_src: int, str_src: str, n_fd_dst: int, str_dst: str,
                       path_dest: Path) -> None:
    """renameat2(RENAME_NOREPLACE)：目标存在时原子失败，原语不可用则安全失败。

    Note:
        与"先 stat 再 rename"不同，这里没有检查与改名之间的窗口；也不创建占位 inode，
        因此不存在占位被替换、replace 覆盖新 inode 的竞态。
    """

    fn_renameat2 = _load_renameat2()
    if fn_renameat2 is None:
        raise SpLocalPathError(
            f"目标文件系统不支持原子 no-clobber 安装（缺少 renameat2），"
            f"拒绝以可能覆盖的退路安装: {path_dest}")
    n_rc = fn_renameat2(n_fd_src, os.fsencode(str_src), n_fd_dst, os.fsencode(str_dst),
                        k_rename_noreplace)
    if n_rc == 0:
        return
    n_errno = ctypes.get_errno()
    if n_errno == errno.EEXIST:
        raise SpDestinationExistsError(
            f"目标已存在（下载期间被新建），拒绝覆盖: {path_dest}")
    if n_errno in _rename_noreplace_unsupported:
        raise SpLocalPathError(
            f"目标文件系统不支持原子 no-clobber 安装（renameat2 errno={n_errno}），"
            f"拒绝以可能覆盖的退路安装: {path_dest}")
    raise OSError(n_errno, os.strerror(n_errno))


def _install_no_clobber_via_rename(n_fd_src: int, n_fd_dst: int, path_partial: Path,
                                   path_dest: Path) -> None:
    """不支持 hardlink 的目标盘上的安装。

    Note:
        走原子 rename-no-replace：无占位文件，也不覆盖已存在的目标。
    """

    _rename_no_replace(n_fd_src, path_partial.name, n_fd_dst, path_dest.name, path_dest)
    os.fsync(n_fd_dst)


def commit_partial(path_dest, b_overwrite: bool = True) -> None:
    """把已校验的断点文件安装到目标，并 fsync 目标目录。

    Args:
        path_dest: 目标文件路径。
        b_overwrite: False 时保证不覆盖下载期间新建的同名文件。

    Raises:
        SpDestinationExistsError: b_overwrite=False 且目标已存在；断点保留，调用方可
            重试或按幂等处理。
        SpLocalPathError: 目标是符号链接，或文件系统不支持原子安装。

    Note:
        b_overwrite=False 必须贯穿到最终安装，而不只是下载开始时的一次存在性检查：下载
        可能持续很久，用户或另一个下载在此期间新建的同名文件也必须保留。检查存在性再
        rename 仍有 TOCTOU 窗口，因此优先走 link 的原子 no-clobber 安装，目标盘不支持
        hardlink 时改走 renameat2(RENAME_NOREPLACE)；两者都不可用时安全失败。两种模式
        都拒绝把目标写成符号链接。
    """

    path_partial, _ = partial_paths(path_dest)
    path_dest = Path(path_dest)
    n_fd_src = open_managed_dir(path_partial.parent, b_create=False)
    # 目标输出目录由用户指定，用常规权限（受 umask 约束），不像状态目录那样收紧到 0700。
    n_fd_dst = open_managed_dir(path_dest.parent, b_create=True, n_mode=0o777,
                               b_check_owner=False)
    try:
        try:
            st_dest = os.stat(path_dest.name, dir_fd=n_fd_dst, follow_symlinks=False)
        except FileNotFoundError:
            st_dest = None
        if st_dest is not None and stat_module.S_ISLNK(st_dest.st_mode):
            raise SpLocalPathError(f"目标文件是符号链接，拒绝写入: {path_dest}")
        if b_overwrite:
            os.replace(path_partial.name, path_dest.name,
                       src_dir_fd=n_fd_src, dst_dir_fd=n_fd_dst)
        else:
            _install_no_clobber(n_fd_src, n_fd_dst, path_partial, path_dest)
        os.fsync(n_fd_dst)
    finally:
        os.close(n_fd_src)
        os.close(n_fd_dst)


class ResumeStore:
    """上传恢复记录的本地仓库，按 (服务地址, 项目, 令牌指纹, 文件路径) 定址。"""

    def __init__(self, path_dir) -> None:
        self.m_path_dir = Path(path_dir).expanduser()
        ensure_state_dir(self.m_path_dir)

    @property
    def path_dir(self) -> Path:
        return self.m_path_dir

    def record_key(self, str_endpoint: str, str_project: str, str_token_fp: str, path_file) -> str:
        """按 (服务地址, 项目, 令牌指纹, 规范化文件路径) 生成记录键。"""

        str_identity = "\x00".join(
            [
                str_endpoint.rstrip("/"),
                str_project or "",
                str_token_fp or "",
                str(Path(path_file).expanduser().resolve()),
            ]
        )
        return hashlib.sha256(str_identity.encode("utf-8")).hexdigest()

    def path_for(self, str_key: str) -> Path:
        """返回记录键对应的 JSON 文件路径。"""

        return self.m_path_dir / f"{str_key}.json"

    def load(self, str_key: str) -> Optional[dict]:
        """读取记录；缺失或损坏返回 None。"""

        return read_json_file(self.path_for(str_key))

    def save(self, str_key: str, js_record: dict) -> Path:
        """写入记录并补上 record_version 与 updated_at；返回写入路径。"""

        js_record = dict(js_record)
        js_record["record_version"] = k_record_version
        js_record["updated_at"] = _utc_now()
        path_record = self.path_for(str_key)
        atomic_write_json(path_record, js_record)
        return path_record

    def remove(self, str_key: str) -> None:
        """删除记录；缺失时静默跳过。"""

        remove_file(self.path_for(str_key))

    def _list_record_names(self) -> list[str]:
        """列出目录下的 .json 记录名；目录缺失或不安全时返回空列表。"""

        try:
            n_fd_dir = open_managed_dir(self.m_path_dir, b_create=False)
        except (FileNotFoundError, SpLocalPathError):
            return []
        try:
            return [str_name for str_name in os.listdir(n_fd_dir) if str_name.endswith(".json")]
        finally:
            os.close(n_fd_dir)

    def find_by_upload_id(self, str_upload_id: str) -> Optional[dict]:
        """按 upload_id 反查恢复记录（仅用于 resume_upload 定位本地文件）。"""

        for str_name in sorted(self._list_record_names()):
            path_record = self.m_path_dir / str_name
            js_record = read_json_file(path_record)
            if js_record and js_record.get("upload_id") == str_upload_id:
                js_record.setdefault("record_key", path_record.stem)
                return js_record
        return None


def _utc_now() -> str:
    """返回 UTC 的秒级 ISO 8601 时间戳。"""

    return time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime())


def partial_paths(path_dest) -> tuple[Path, Path]:
    """返回 (临时数据文件, 断点状态文件)。

    - 两个派生文件都放在目标目录的保留段 .sp_client/tmp/ 下。
    - 清单条目禁止使用保留段（plan_target_paths），因此临时名不会与包内合法文件冲突：
      清单同时包含 a 与 a.partial 时，下载 a 不会把已下载的 a.partial 当作自己的临时
      文件截断。
    """

    path_dest = Path(path_dest)
    path_tmp_dir = path_dest.parent / ".sp_client" / "tmp"
    path_partial = path_tmp_dir / (path_dest.name + ".partial")
    path_state = path_tmp_dir / (path_dest.name + ".partial.meta.json")
    return path_partial, path_state


def save_partial_state(path_dest, js_state: dict) -> Path:
    """原子写入断点状态；返回状态文件路径。"""

    path_partial, path_state = partial_paths(path_dest)
    atomic_write_json(path_state, js_state)
    return path_state


def load_partial_state(path_dest) -> Optional[dict]:
    """读取断点状态；缺失或损坏返回 None。"""

    _, path_state = partial_paths(path_dest)
    return read_json_file(path_state)


def remove_partial_state(path_dest) -> None:
    """删除断点状态文件；缺失时静默跳过。"""

    _, path_state = partial_paths(path_dest)
    remove_file(path_state)


def discard_partial(path_dest) -> None:
    """删除临时文件与断点状态；内容不可信时使用，避免下次错误续传。"""

    path_partial, _ = partial_paths(path_dest)
    remove_file(path_partial)
    remove_partial_state(path_dest)


def fsync_dir(path_dir) -> None:
    """尽力 fsync 目录，保证 rename 结果持久化；不支持目录 fsync 的平台忽略错误。"""

    try:
        h_dir = os.open(str(path_dir), os.O_RDONLY)
    except OSError:
        return
    try:
        os.fsync(h_dir)
    except OSError:
        pass
    finally:
        os.close(h_dir)


def ensure_state_error(str_message: str) -> SpStateError:
    """构造 SpStateError 的辅助函数。"""

    return SpStateError(str_message)
