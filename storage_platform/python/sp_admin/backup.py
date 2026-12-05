"""冷备份与恢复命令（前提：服务已停止）。

命令面：
    sp-admin backup --output <dir> [--force] [--include-staging]
    sp-admin backup --verify <dir>
    sp-admin restore --input <dir> [--force]

- 范围：只做文件级复制与校验，不启动服务，不改业务键。
- 实例锁：备份与恢复全程持有 `STORAGE_ROOT/instance.lock` 的同一个 inode；取不到 flock
  即拒绝，说明服务仍在运行。恢复只移动根内的业务子项，不替换根目录本身，否则被锁的
  inode 留在旧目录，新根的同名锁可被第二个进程再次打开并加锁。
- 身份：manifest 记录备份时的 NODE_ID / CLUSTER_ID；restore 比对清单与当前环境，不一致
  默认拒绝（退出 2）。跨节点或跨集群恢复会让两个节点携带同一 Raft 身份（脑裂），或把
  异源状态混进本集群；确认是期望的迁移 / 改名演练时显式设置
  SP_ALLOW_RESTORE_IDENTITY_MISMATCH=1。备份时未导出身份的清单无身份可核，restore 打印
  提示后继续。
- 安全：不读取、不打印 storage-server.env；manifest 只记录相对路径、大小与摘要。
- 退出码：0 成功、2 锁或参数、3 目标非空、4 校验、5 复制。
"""

from __future__ import annotations

import fcntl
import hashlib
import json
import os
import shutil
import sys
from datetime import datetime, timezone
from pathlib import Path
from typing import Any, Dict, List, Optional, Tuple

from . import __tool_version__
from .common import AdminError, kInstanceLockName, resolve_storage_root

k_backup_format = "sp-backup-v1"
# 跨节点 / 跨集群恢复是真实存在的运维动作（节点改名、集群迁移演练），但不能是默认行为。
k_identity_override_env = "SP_ALLOW_RESTORE_IDENTITY_MISMATCH"
k_manifest_name = "manifest.json"
k_checksums_name = "SHA256SUMS"
k_files_name = "FILES.tsv"


class BackupError(AdminError):
    """带退出码的备份/恢复错误（0 成功、2 锁/参数、3 目标非空、4 校验、5 复制）。"""

    def __init__(self, str_message: str, n_exit_code: int) -> None:
        super().__init__(str_message)
        self.n_exit_code = n_exit_code


class _InstanceLock:
    """与服务同一把 flock：拿不到即说明服务仍在运行。"""

    def __init__(self, path_root: Path) -> None:
        self.m_path_lock = path_root / kInstanceLockName
        self.m_h_fd: Optional[int] = None

    def acquire(self) -> None:
        """取排他 flock；失败按「服务仍在运行」处理，抛退出码 2 的 BackupError。"""
        self.m_path_lock.parent.mkdir(parents=True, exist_ok=True)
        self.m_h_fd = os.open(self.m_path_lock, os.O_RDWR | os.O_CREAT, 0o600)
        try:
            fcntl.flock(self.m_h_fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except OSError as exc:
            os.close(self.m_h_fd)
            self.m_h_fd = None
            raise BackupError(
                f"取不到实例锁 {self.m_path_lock}：服务可能仍在运行，请先停止 storage-server",
                2) from exc

    def release(self) -> None:
        """解锁并关闭 fd；重复调用是空操作。"""
        if self.m_h_fd is not None:
            fcntl.flock(self.m_h_fd, fcntl.LOCK_UN)
            os.close(self.m_h_fd)
            self.m_h_fd = None

    def __enter__(self) -> "_InstanceLock":
        self.acquire()
        return self

    def __exit__(self, *_args) -> None:
        self.release()


def _sha256_file(path_file: Path) -> str:
    """按 1 MiB 分块计算文件 SHA-256，返回小写十六进制。"""
    h_hash = hashlib.sha256()
    with path_file.open("rb") as h_in:
        for by_chunk in iter(lambda: h_in.read(1 << 20), b""):
            h_hash.update(by_chunk)
    return h_hash.hexdigest()


def _relative_files(path_root: Path, b_include_staging: bool) -> List[str]:
    """列出参与备份的相对路径（POSIX 形式，已排序）。

    Args:
        path_root: 数据根目录。
        b_include_staging: 是否包含 `staging/` 子树。

    Note:
        `instance.lock` 恒不进入备份；符号链接按其自身条目记录，不跟随目标。
    """
    v_out: List[str] = []
    for path_entry in sorted(path_root.rglob("*")):
        str_rel = path_entry.relative_to(path_root).as_posix()
        if str_rel == kInstanceLockName:
            continue
        if not b_include_staging and (str_rel == "staging" or str_rel.startswith("staging/")):
            continue
        if path_entry.is_symlink() or path_entry.is_file():
            v_out.append(str_rel)
    return v_out


def _safe_relative(str_rel: str) -> Path:
    """把清单里的相对路径转成 Path；绝对路径或含 `..` 时按校验失败拒绝。"""
    path_rel = Path(str_rel)
    if path_rel.is_absolute() or ".." in path_rel.parts:
        raise BackupError(f"备份条目路径越界: {str_rel}", 4)
    return path_rel


def _check_link_target(path_base: Path, path_rel: Path, str_target: str) -> Path:
    """按不可信输入校验清单声明的链接目标形状，返回词法归一化后的绝对路径。

    Args:
        path_base: 数据根目录。
        path_rel: 链接条目相对数据根的路径。
        str_target: 清单声明的链接目标原文。

    Returns:
        词法归一化后的目标绝对路径（不解析符号链接）。

    Raises:
        BackupError: 目标为空、为绝对路径，或归一化后越出数据根；退出码 4。

    Note:
        恢复会照清单重建链接：绝对目标或越出数据根的目标都把恢复结果绑到目录外内容
        （随后被改掉、或直接悬空），备份自校验随之失去意义。
    """
    if not str_target or Path(str_target).is_absolute():
        raise BackupError(
            f"符号链接目标不合法（须为数据根内的相对路径）: {path_rel.as_posix()} -> {str_target}", 4)
    str_base = os.path.normpath(str(path_base))
    str_resolved = os.path.normpath(os.path.join(
        os.path.normpath(str(path_base / path_rel.parent)), str_target))
    if str_resolved != str_base and not str_resolved.startswith(str_base + os.sep):
        raise BackupError(
            f"符号链接目标越界（须为数据根内的相对路径）: {path_rel.as_posix()} -> {str_target}", 4)
    return Path(str_resolved)


def _check_entry_shape(path_base: Path, js_entry: Dict[str, Any],
                       b_require_link_target: bool = True) -> Tuple[Path, Optional[str]]:
    """按清单声明的类型核对单个条目，返回 (相对路径, 声明的链接目标)。

    Args:
        path_base: 数据根目录。
        js_entry: 清单条目。
        b_require_link_target: 是否要求链接目标此刻存在。

    Returns:
        (相对 Path, 链接目标)；普通文件的目标为 None。

    Raises:
        BackupError: 缺 path、缺 size/sha256、越界、条目覆盖实例锁、类型与声明不符，
            或链接目标形状不合法；退出码 4。

    Note:
        清单就是契约：声明为普通文件就必须是普通文件，声明为链接就必须是同一目标的
        链接。按「实际是什么」绕过（看到符号链接就跳过）会让「数据文件被替换成悬空
        链接」的备份通过校验并恢复出不可读的业务文件，因此类型一律以声明为准；声明
        链接时连目标形状与是否悬空一起核，不能计 0 字节了事。
    """
    str_rel = str(js_entry.get("path", ""))
    if not str_rel:
        raise BackupError("manifest 条目缺少 path", 4)
    path_rel = _safe_relative(str_rel)
    # 实例锁不属于备份内容（见 _relative_files），出现即篡改；覆盖它会换掉恢复期间
    # 持有的锁 inode，交接期的互斥随之失效。
    if path_rel == Path(kInstanceLockName):
        raise BackupError(f"备份条目不得覆盖实例锁: {str_rel}", 4)
    path_entry = path_base / path_rel
    opt_target = js_entry.get("symlink")
    if opt_target is not None:
        str_target = str(opt_target)
        path_target = _check_link_target(path_base, path_rel, str_target)
        if not path_entry.is_symlink():
            raise BackupError(f"备份条目声明为符号链接但实际不是: {str_rel}", 4)
        str_actual = os.readlink(path_entry)
        if str_actual != str_target:
            raise BackupError(
                f"备份符号链接目标不符: {str_rel}（清单 {str_target} 实际 {str_actual}）", 4)
        if b_require_link_target and not os.path.lexists(path_target):
            raise BackupError(
                f"备份符号链接悬空（目标不存在）: {str_rel} -> {str_target}", 4)
        return path_rel, str_target
    if "size" not in js_entry or "sha256" not in js_entry:
        raise BackupError(f"备份条目缺少 size/sha256: {str_rel}", 4)
    if path_entry.is_symlink():
        raise BackupError(f"备份条目声明为普通文件但实际是符号链接: {str_rel}", 4)
    if not path_entry.is_file():
        raise BackupError(f"备份文件缺失: {str_rel}", 4)
    return path_rel, None


def _copy_one(path_base_src: Path, path_base_dst: Path,
              js_entry: Dict[str, Any]) -> None:
    """按清单声明的类型复制单个条目（链接不跟随；普通文件保留元数据）。

    Args:
        path_base_src: 复制来源根目录。
        path_base_dst: 复制目标根目录。
        js_entry: 清单条目。

    Raises:
        BackupError: 条目形状与声明不符；退出码 4。

    Note:
        复制与校验共用 _check_entry_shape：否则「声明为文件、实际是链接」的条目会在
        这里被当成链接照抄，恢复出的业务文件不可读。链接目标是否存在只在复制结束后
        复核，此时目标树才完整，复制途中目标可能尚未写入。
    """
    path_rel, opt_target = _check_entry_shape(
        path_base_src, js_entry, b_require_link_target=False)
    path_src = path_base_src / path_rel
    path_dst = path_base_dst / path_rel
    path_dst.parent.mkdir(parents=True, exist_ok=True)
    if opt_target is not None:
        if path_dst.exists() or path_dst.is_symlink():
            path_dst.unlink()
        path_dst.symlink_to(opt_target)
    else:
        shutil.copy2(path_src, path_dst)


def _write_metadata(path_output: Path, str_root: str, str_node_id: str,
                    str_cluster_id: str, v_files: List[Dict[str, Any]]) -> None:
    """写出 manifest.json、SHA256SUMS 与 FILES.tsv。"""
    js_manifest = {
        "format": k_backup_format,
        "created_at": datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
        "node_id": str_node_id,
        "cluster_id": str_cluster_id,
        "storage_root": str_root,
        "tool_version": __tool_version__,
        "files": v_files,
        "total_bytes": sum(int(js_entry["size"]) for js_entry in v_files),
    }
    (path_output / k_manifest_name).write_text(
        json.dumps(js_manifest, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")
    v_lines = [f"{js_entry['sha256']}  {js_entry['path']}" for js_entry in v_files]
    (path_output / k_checksums_name).write_text("\n".join(v_lines) + "\n", encoding="utf-8")
    v_rows = [f"{js_entry['path']}\t{js_entry['size']}" for js_entry in v_files]
    (path_output / k_files_name).write_text("\n".join(v_rows) + "\n", encoding="utf-8")


def _load_manifest(path_backup: Path) -> Dict[str, Any]:
    """读取并校验备份清单的 format 与 files 字段。

    Raises:
        BackupError: 清单缺失、不可解析、format 不是 sp-backup-v1，或 files 不是数组；
            退出码 4。
    """
    path_manifest = path_backup / k_manifest_name
    if not path_manifest.is_file():
        raise BackupError(f"备份缺少 {k_manifest_name}: {path_backup}", 4)
    try:
        js_manifest = json.loads(path_manifest.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError) as exc:
        raise BackupError(f"manifest 不可解析: {exc}", 4) from exc
    if not isinstance(js_manifest, dict) or js_manifest.get("format") != k_backup_format:
        raise BackupError("manifest format 不是 sp-backup-v1", 4)
    if not isinstance(js_manifest.get("files"), list):
        raise BackupError("manifest files 不是数组", 4)
    return js_manifest


def _verify_entries(path_base: Path, v_entries: List[Any]) -> int:
    """逐条核对大小与摘要，返回普通文件字节总数。

    Args:
        path_base: 待校验树的根目录。
        v_entries: 清单 files 数组。

    Returns:
        校验通过的普通文件字节数；符号链接计 0。

    Raises:
        BackupError: 条目不是对象、形状与声明不符、大小或 SHA-256 不符；退出码 4。
    """
    n_total = 0
    for js_entry in v_entries:
        if not isinstance(js_entry, dict):
            raise BackupError("manifest 条目不是对象", 4)
        path_rel, opt_target = _check_entry_shape(path_base, js_entry)
        if opt_target is not None:
            continue
        path_file = path_base / path_rel
        str_rel = path_rel.as_posix()
        try:
            n_declared = int(js_entry["size"])
        except (TypeError, ValueError) as exc:
            raise BackupError(f"备份条目 size 非法: {str_rel}", 4) from exc
        n_size = path_file.stat().st_size
        if n_size != n_declared:
            raise BackupError(f"备份文件大小不符: {str_rel}", 4)
        if _sha256_file(path_file) != str(js_entry.get("sha256", "")):
            raise BackupError(f"备份文件摘要不符: {str_rel}", 4)
        n_total += n_size
    return n_total


def _verify(path_backup: Path) -> Dict[str, Any]:
    """校验整个备份目录，返回 {"files": 条目数, "bytes": 字节数}。"""
    js_manifest = _load_manifest(path_backup)
    n_total = _verify_entries(path_backup, js_manifest["files"])
    return {"files": len(js_manifest["files"]), "bytes": n_total}


def _env_truthy(str_env_key: str) -> bool:
    """环境变量是否为真值（1/true/yes/on，大小写不敏感）。"""
    return os.environ.get(str_env_key, "").strip().lower() in {"1", "true", "yes", "on"}


def _restore_identity_problems(js_manifest: Dict[str, Any]) -> List[str]:
    """比对备份清单身份与当前环境，返回不一致项（空 = 可继续）。

    Args:
        js_manifest: 已加载的备份清单。

    Returns:
        不一致项列表；每项形如 `NODE_ID: 备份=<值> 当前=<值>`。

    Note:
        只比较两边都有记录的字段：备份时未导出 NODE_ID / CLUSTER_ID 的旧备份没有身份
        可核，恢复仍允许（调用方打印提示）。这样既拦住跨节点、跨集群恢复，又不让旧备份
        变成不可恢复。
    """
    v_problems: List[str] = []
    for str_key, str_env in (("node_id", "NODE_ID"), ("cluster_id", "CLUSTER_ID")):
        str_recorded = str(js_manifest.get(str_key) or "")
        str_current = os.environ.get(str_env, "")
        if str_recorded and str_current and str_recorded != str_current:
            v_problems.append(f"{str_env}: 备份={str_recorded} 当前={str_current}")
    return v_problems


def _check_restore_paths_disjoint(path_backup: Path, path_root: Path) -> None:
    """拒绝备份输入与恢复目标相等或互相包含。

    Args:
        path_backup: 已 resolve 的备份目录。
        path_root: 已 resolve 的数据根目录。

    Raises:
        BackupError: 两者相等、互为祖先/后代；退出码 2。

    Note:
        两个路径在调用前都已 ``resolve()``，因此符号链接别名也会落到真实路径比较；
        检查必须在取实例锁或移动现场之前完成——否则把位于目标根内的备份移进
        ``.failed.<stamp>`` 后，恢复读到的是旧路径下的空目录，现场已不可用。
    """
    if (path_backup == path_root or path_backup.is_relative_to(path_root)
            or path_root.is_relative_to(path_backup)):
        raise BackupError(
            f"备份输入与恢复目标重叠（input={path_backup}, storage_root={path_root}）："
            f"恢复前必须把备份放在数据根之外，且二者不能互相包含", 2)


def _check_restore_identity(js_manifest: Dict[str, Any]) -> None:
    """restore 的身份门禁：身份错配默认拒绝（退出 2），逃生开关只降级为警告。

    Raises:
        BackupError: 身份错配且未设置逃生开关；退出码 2。

    Note:
        只提示不拦的情况有两种：清单未记录身份，或当前环境未导出对应变量。
    """
    v_problems = _restore_identity_problems(js_manifest)
    if not v_problems:
        # 两边都有记录才比得上；缺一边（旧备份或当前没导出变量）时只提示，不拦。
        v_unverified = [
            str_env for str_key, str_env in (("node_id", "NODE_ID"), ("cluster_id", "CLUSTER_ID"))
            if not (js_manifest.get(str_key) and os.environ.get(str_env))]
        if v_unverified:
            print(f"提示：无法核对备份身份（{', '.join(v_unverified)} "
                  f"在备份清单或当前环境中缺失），本次恢复按同一来源处理；"
                  f"请人工确认这份备份来自本节点、本集群", file=sys.stderr)
        return
    str_message = (
        f"备份身份与当前节点不一致（{'；'.join(v_problems)}）："
        f"恢复会把该节点的 Raft 状态搬进本目录，跨节点/跨集群恢复会让两个节点携带同一"
        f"Raft 身份（脑裂风险）或把异源状态混进本集群。确认这是期望的节点改名/集群迁移时，"
        f"设置 {k_identity_override_env}=1 再执行")
    if _env_truthy(k_identity_override_env):
        print(f"警告：{str_message}（已按 {k_identity_override_env}=1 继续）", file=sys.stderr)
        return
    raise BackupError(str_message, 2)


def cmd_backup(args) -> int:
    """生成冷备份，或用 --verify 校验已有备份。

    Args:
        args: CLI 命名空间；使用 verify / output / force / include_staging 与
            storage_root。

    Returns:
        退出码 0；--verify 时打印 `OK files=<n> bytes=<n>`。

    Raises:
        BackupError: 缺 --output、数据目录不存在、备份目录与数据根互相包含、目标已存在
            且未加 --force、取不到实例锁，或复制失败。退出码见模块头。
    """
    if getattr(args, "verify", None):
        js_summary = _verify(Path(args.verify).expanduser().resolve())
        print(f"OK files={js_summary['files']} bytes={js_summary['bytes']}")
        return 0
    if not getattr(args, "output", None):
        raise BackupError("需要 --output <dir> 或 --verify <dir>", 2)

    path_root = resolve_storage_root(args.storage_root)
    path_output = Path(args.output).expanduser().resolve()
    if not path_root.is_dir():
        raise BackupError(f"数据目录不存在: {path_root}", 2)
    if path_output == path_root or path_output.is_relative_to(path_root):
        raise BackupError("备份目录不能位于 STORAGE_ROOT 内", 2)
    if path_root.is_relative_to(path_output):
        raise BackupError("备份目录不能包含 STORAGE_ROOT", 2)

    with _InstanceLock(path_root):
        v_files: List[Dict[str, Any]] = []
        path_tmp = path_output.parent / f".{path_output.name}.tmp.{os.getpid()}"
        if path_tmp.exists():
            shutil.rmtree(path_tmp)
        path_tmp.mkdir(parents=True)
        try:
            for str_rel in _relative_files(path_root, bool(args.include_staging)):
                path_src = path_root / str_rel
                # 清单先记录"这个条目是什么"，复制再按同一份声明执行：校验/恢复都以
                # 声明类型为准，才能发现"普通文件被换成链接"这类内容替换。
                if path_src.is_symlink():
                    js_entry = {"path": str_rel, "size": 0, "sha256": "",
                                "symlink": os.readlink(path_src)}
                else:
                    js_entry = {"path": str_rel, "size": path_src.stat().st_size,
                                "sha256": _sha256_file(path_src)}
                _copy_one(path_root, path_tmp, js_entry)
                v_files.append(js_entry)
            _write_metadata(path_tmp, str(path_root), os.environ.get("NODE_ID", ""),
                            os.environ.get("CLUSTER_ID", ""), v_files)
            if path_output.exists():
                if not args.force:
                    raise BackupError(
                        f"备份目录已存在（--force 覆盖）: {path_output}", 3)
                shutil.rmtree(path_output)
            os.replace(path_tmp, path_output)
        except Exception:
            if path_tmp.exists():
                shutil.rmtree(path_tmp, ignore_errors=True)
            raise

    print(f"OK backup={path_output} files={len(v_files)}")
    return 0


def cmd_restore(args) -> int:
    """把备份树恢复进数据根，失败时保留现场目录。

    Args:
        args: CLI 命名空间；使用 input / force 与 storage_root。

    Returns:
        退出码 0；存在现场目录时额外打印其路径。

    Raises:
        BackupError: 内容校验失败（4）、身份错配（2）、数据根非空且未加 --force（3）、
            移开现场或复制失败（5）。
    """
    path_backup = Path(args.input).expanduser().resolve()
    # 先核内容、再核身份：内容不合格（exit 4）先于身份门禁（exit 2）报出，
    # 避免一份坏备份因身份错配被误报成"参数问题"。
    js_manifest = _load_manifest(path_backup)
    _verify_entries(path_backup, js_manifest["files"])
    _check_restore_identity(js_manifest)
    path_root = resolve_storage_root(args.storage_root)
    # 在创建锁文件、移动现场或复制任何内容之前拒绝重叠路径（含符号链接别名）。
    _check_restore_paths_disjoint(path_backup, path_root)
    with _InstanceLock(path_root):
        # 整个恢复生命周期保持 STORAGE_ROOT/instance.lock 这个 inode 稳定：服务与停机
        # 子命令都按"根下这个路径"取同一把 flock（src/common/blobstore.cpp:43），一旦
        # replace 整个根目录，被锁的 inode 就留在旧目录，新根的同名锁文件可被第二个
        # 进程再次打开并加锁——恢复复制期间它能与服务并发访问数据库/块文件。因此根目录
        # 与锁文件原地不动，只把业务子项逐个 rename 进 .failed.<stamp>，锁 fd 持有到
        # 恢复结束（with 退出）才释放。
        v_live = [path_entry for path_entry in path_root.iterdir()
                  if path_entry.name != kInstanceLockName]
        if v_live and not args.force:
            raise BackupError(
                f"STORAGE_ROOT 非空（--force 会先移开现场）: {path_root}", 3)
        str_stamp = datetime.now(timezone.utc).strftime("%Y%m%dT%H%M%SZ")
        path_failed = path_root.parent / f"{path_root.name}.failed.{str_stamp}"
        if v_live:
            try:
                path_failed.mkdir(parents=True, exist_ok=False)
            except OSError as exc:
                raise BackupError(
                    f"无法创建现场目录（同秒重试？删除或改名后重试）: {path_failed}", 5) from exc
            try:
                for path_entry in sorted(v_live):
                    # 同盘 rename：现场原样保留（不复制、不跟随链接），失败可手工回滚。
                    os.replace(path_entry, path_failed / path_entry.name)
            except OSError as exc:
                raise BackupError(
                    f"无法移开现场（{path_root} 与 {path_failed} 须在同一文件系统）: "
                    f"{exc}；已移动部分保留在 {path_failed}，可手工回滚", 5) from exc
        try:
            for js_entry in js_manifest["files"]:
                _copy_one(path_backup, path_root, js_entry)
            js_after = {"files": len(js_manifest["files"]),
                        "bytes": _verify_entries(path_root, js_manifest["files"])}
        except Exception as exc:
            # 校验不合格是内容问题（4），复制/落盘失败才是 5；两者都要保留现场线索。
            n_exit = 4 if isinstance(exc, BackupError) and exc.n_exit_code == 4 else 5
            if path_failed.exists():
                raise BackupError(
                    f"恢复失败: {exc}；现场保留在 {path_failed}，可手工回滚", n_exit) from exc
            raise BackupError(f"恢复失败: {exc}", n_exit) from exc

    print(f"OK restored={path_root} files={js_after['files']} bytes={js_after['bytes']}")
    if path_failed.exists():
        print(f"现场保留: {path_failed}")
    return 0


__all__ = ["BackupError", "cmd_backup", "cmd_restore"]
