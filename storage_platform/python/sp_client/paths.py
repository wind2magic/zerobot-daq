"""Manifest 路径校验与下载目标解析。

- Manifest 的 ``path`` 是 UTF-8、大小写敏感的 POSIX 相对路径，上限 1024 字节。
- 下载端必须保证写入不沿目标目录内的符号链接逃出根目录，否则恶意清单可以把文件写到
  任意位置。
- ``.sp_client`` 是本地完成标记的保留目录名，清单条目不得占用。
"""

from __future__ import annotations

import os
import re
import secrets
from pathlib import Path
from typing import Iterable, Optional

from .errors import SpLocalPathError

k_max_path_bytes = 1024
# 本地完成标记的保留目录名；清单条目不得占用，避免覆盖 SDK 自己的状态。
k_reserved_segment = ".sp_client"
# 大小写探测文件名的前缀；实际名字还要拼随机后缀，见 is_case_insensitive_dir。
k_case_probe_prefix = ".sp_client_case_probe"
# 随机名撞上已有条目的重试次数。并发探测彼此用不同名字，这里只防人为预置与极小概率重名。
k_case_probe_attempts = 3

_re_drive = re.compile(r"^[A-Za-z]:")


def validate_manifest_path(str_path: str) -> None:
    """按 docs/store-design.md §2.2 校验单个相对路径。

    Raises:
        SpLocalPathError: 空路径、超 1024 字节、绝对路径、含反斜杠/盘符/冒号/控制字符，
            或含空段与 . / .. 段。
    """

    if not isinstance(str_path, str) or str_path == "":
        raise SpLocalPathError("Manifest 路径不能为空")
    if len(str_path.encode("utf-8")) > k_max_path_bytes:
        raise SpLocalPathError(f"Manifest 路径超过 {k_max_path_bytes} 字节: {str_path[:64]}...")
    if str_path.startswith("/"):
        raise SpLocalPathError(f"Manifest 路径不能是绝对路径: {str_path}")
    if "\\" in str_path:
        raise SpLocalPathError(f"Manifest 路径不能包含反斜杠: {str_path}")
    if _re_drive.match(str_path):
        raise SpLocalPathError(f"Manifest 路径不能包含盘符: {str_path}")
    if ":" in str_path:
        raise SpLocalPathError(f"Manifest 路径不能包含冒号: {str_path}")
    for c_char in str_path:
        if ord(c_char) < 0x20 or ord(c_char) == 0x7F:
            raise SpLocalPathError("Manifest 路径不能包含控制字符")
    for str_segment in str_path.split("/"):
        if str_segment == "":
            raise SpLocalPathError(f"Manifest 路径不能有空路径段: {str_path}")
        if str_segment in (".", ".."):
            raise SpLocalPathError(f"Manifest 路径不能包含 . 或 .. 段: {str_path}")


def check_manifest_path_set(v_paths: Iterable[str]) -> None:
    """校验整组路径。

    Raises:
        SpLocalPathError: 单条非法、重复、占用保留目录，或存在文件/目录前缀冲突。
    """

    set_seen: set[str] = set()
    for str_path in v_paths:
        validate_manifest_path(str_path)
        if str_path in set_seen:
            raise SpLocalPathError(f"Manifest 路径重复: {str_path}")
        set_seen.add(str_path)
        if k_reserved_segment in str_path.split("/"):
            raise SpLocalPathError(f"Manifest 路径占用了本地保留目录 {k_reserved_segment}: {str_path}")

    set_dirs: set[str] = set()
    for str_path in set_seen:
        v_segments = str_path.split("/")
        for n_index in range(1, len(v_segments)):
            set_dirs.add("/".join(v_segments[:n_index]))
    v_conflicts = sorted(set_dirs & set_seen)
    if v_conflicts:
        raise SpLocalPathError(f"Manifest 路径存在文件/目录前缀冲突: {', '.join(v_conflicts[:5])}")


def _exists_nofollow(path_probe: Path) -> bool:
    """不跟随符号链接判断条目是否存在（悬空链接也算存在，但不会被打开）。"""

    try:
        os.stat(path_probe, follow_symlinks=False)
    except OSError:
        return False
    return True


def _remove_probe_file(n_fd: int, path_probe: Path) -> None:
    """只删除本次独占创建的那个文件；名字被换成别的 inode 就不动它。

    Note:
        探测运行在下载路径校验阶段，删错文件等同于破坏用户数据；因此清理按 inode 认出
        自己，不按名字删。
    """

    try:
        st_created = os.fstat(n_fd)
        st_current = os.stat(path_probe, follow_symlinks=False)
        if (st_current.st_dev, st_current.st_ino) != (st_created.st_dev, st_created.st_ino):
            return
        os.unlink(path_probe)
    except OSError:
        pass


def is_case_insensitive_dir(path_dir) -> bool:
    """探测目标目录所在文件系统是否大小写不敏感，结果不缓存。

    Returns:
        True 表示大小写不敏感；探测文件无法创建时按平台回退（Windows 为 True）。

    Note:
        探测名带随机后缀，以 O_CREAT|O_EXCL|O_NOFOLLOW 独占创建：同名普通文件不会被
        截断，被预置成指向目录外的符号链接也不会被跟随（EXCL 使其直接失败），清理只认
        本次创建的 inode。探测在下载路径校验阶段执行，任何写入副作用都会损坏用户数据，
        因此不复用固定名字。
    """

    path_dir = Path(path_dir)
    for _ in range(k_case_probe_attempts):
        str_name = f"{k_case_probe_prefix}.{secrets.token_hex(8)}"
        path_probe = path_dir / str_name
        try:
            n_fd = os.open(
                path_probe,
                os.O_WRONLY | os.O_CREAT | os.O_EXCL
                | getattr(os, "O_NOFOLLOW", 0) | getattr(os, "O_CLOEXEC", 0),
                0o600,
            )
        except FileExistsError:
            # 该随机名已被占用：换一个名字，不复用也不打开已存在的条目。
            continue
        except OSError:
            # 目录不存在或不可写：沿用既有回退语义，不尝试任何写入。
            return os.name == "nt"
        try:
            # 大小写不敏感的文件系统会把同一随机名的大写形式解析到刚创建的文件。
            return _exists_nofollow(path_dir / str_name.upper())
        finally:
            _remove_probe_file(n_fd, path_probe)
            os.close(n_fd)
    return os.name == "nt"


def check_case_collisions(path_base, v_paths: Iterable[str]) -> None:
    """大小写不敏感的文件系统上拒绝仅大小写不同的路径，避免静默覆盖。"""

    if not is_case_insensitive_dir(path_base):
        return
    map_folded: dict[str, list[str]] = {}
    for str_path in v_paths:
        map_folded.setdefault(str_path.casefold(), []).append(str_path)
    v_dups = sorted(str_path for v_group in map_folded.values() if len(v_group) > 1 for str_path in v_group)
    if v_dups:
        raise SpLocalPathError(f"目标文件系统大小写不敏感，路径冲突: {', '.join(v_dups[:5])}")


def _is_within(str_candidate: str, str_base: str) -> bool:
    str_base_abs = os.path.abspath(str_base)
    str_candidate_abs = os.path.abspath(str_candidate)
    if str_candidate_abs == str_base_abs:
        return True
    return str_candidate_abs.startswith(str_base_abs.rstrip(os.sep) + os.sep)


def resolve_target_path(path_base, str_rel_path: str, b_create_parent: bool = False) -> Path:
    """把相对路径解析到根目录下的绝对目标，并拒绝符号链接逃逸。

    Args:
        path_base: 目标根目录。
        str_rel_path: Manifest 里的相对路径。
        b_create_parent: 是否逐段创建缺失的父目录。

    Returns:
        目标绝对路径。

    Raises:
        SpLocalPathError: 路径非法、中间组件是符号链接或非目录、目标本身是符号链接或已
            被目录占用，或父目录解析后越出根目录。

    Note:
        逐段检查：已存在的中间组件不能是符号链接，父目录的真实路径必须仍在根目录内。
        这样同时阻止清单里的符号链接和攻击者事先在目标目录里放置的链接。
    """

    validate_manifest_path(str_rel_path)
    path_base = Path(path_base)
    str_base_real = os.path.realpath(path_base)
    path_current = path_base
    v_segments = str_rel_path.split("/")
    for str_segment in v_segments[:-1]:
        path_current = path_current / str_segment
        if path_current.is_symlink():
            raise SpLocalPathError(f"拒绝沿符号链接写出目标目录: {path_current}")
        if path_current.exists() and not path_current.is_dir():
            raise SpLocalPathError(f"路径中间组件不是目录: {path_current}")
        if b_create_parent:
            # parents=True：基础目录本身可能尚不存在（如 Worker 的任务输入目录），
            # 逐段创建时需要连带创建缺失的父级。
            path_current.mkdir(parents=True, exist_ok=True)
    path_target = path_base.joinpath(*v_segments)
    if path_target.is_symlink():
        raise SpLocalPathError(f"目标文件是符号链接，拒绝写入: {path_target}")
    if path_target.exists() and path_target.is_dir():
        raise SpLocalPathError(f"目标路径已被目录占用: {path_target}")
    path_parent = path_target.parent
    if path_parent.exists():
        str_real_parent = os.path.realpath(path_parent)
        if not _is_within(str_real_parent, str_base_real):
            raise SpLocalPathError(f"父目录解析后越出目标目录: {path_parent} -> {str_real_parent}")
    return path_target


def plan_target_paths(path_base, v_rel_paths: list[str]) -> list[Path]:
    """整包下载前一次性校验全部路径并返回目标绝对路径列表。"""

    check_manifest_path_set(v_rel_paths)
    check_case_collisions(path_base, v_rel_paths)
    return [resolve_target_path(path_base, str_rel_path) for str_rel_path in v_rel_paths]


def manifest_state_dir(path_base) -> Path:
    """本地 manifest 与完成标记的存放目录。"""

    return Path(path_base) / k_reserved_segment


def find_symlink_in_path(path_target) -> Optional[str]:
    """返回路径中第一个符号链接组件的字符串形式；无符号链接返回 None。"""

    path_current = Path(path_target)
    for path_part in reversed([path_current, *path_current.parents]):
        if path_part.is_symlink():
            return str(path_part)
    return None