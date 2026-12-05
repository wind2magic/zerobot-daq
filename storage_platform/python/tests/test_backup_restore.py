"""P3-6 冷备份/恢复 CLI：停机锁、清单校验、恢复与非空目录保护。"""

from __future__ import annotations

import fcntl
import json
import os
from pathlib import Path
from types import SimpleNamespace

import pytest

from sp_admin import backup as backup_module
from sp_admin.backup import BackupError, cmd_backup, cmd_restore
from sp_admin.cli import main as cli_main
from sp_admin.common import kInstanceLockName


def _prepare_root(path_root: Path) -> None:
    (path_root / "meta").mkdir(parents=True)
    (path_root / "meta" / "CURRENT").write_text("MANIFEST-000001\n", encoding="utf-8")
    (path_root / "chunks" / "aa" / "bb").mkdir(parents=True)
    (path_root / "chunks" / "aa" / "bb" / "c.chunk").write_bytes(b"payload" * 100)
    (path_root / "staging" / "up-1").mkdir(parents=True)
    (path_root / "staging" / "up-1" / "0.part").write_bytes(b"tmp")
    os.symlink("meta/CURRENT", path_root / "current.link")


def _backup_args(path_root: Path, path_output: Path, b_force: bool = False,
                 b_include_staging: bool = False) -> SimpleNamespace:
    return SimpleNamespace(storage_root=str(path_root), output=str(path_output),
                           verify=None, force=b_force,
                           include_staging=b_include_staging)


def _restore_args(path_input: Path, path_root: Path, b_force: bool = False) -> SimpleNamespace:
    return SimpleNamespace(input=str(path_input), storage_root=str(path_root), force=b_force)


def test_backup_verify_restore(tmp_path):
    path_root = tmp_path / "root"
    path_root.mkdir()
    _prepare_root(path_root)
    path_backup = tmp_path / "backup"

    assert cmd_backup(_backup_args(path_root, path_backup)) == 0
    assert (path_backup / "manifest.json").is_file()
    js_manifest = json.loads((path_backup / "manifest.json").read_text(encoding="utf-8"))
    assert js_manifest["format"] == "sp-backup-v1"
    assert not (path_backup / "staging" / "up-1" / "0.part").exists()
    assert not (path_backup / kInstanceLockName).exists()
    assert (path_backup / "current.link").is_symlink()

    assert cmd_backup(SimpleNamespace(verify=str(path_backup))) == 0

    path_restored = tmp_path / "restored"
    assert cmd_restore(_restore_args(path_backup, path_restored)) == 0
    assert (path_restored / "meta" / "CURRENT").read_text(encoding="utf-8") == "MANIFEST-000001\n"
    assert (path_restored / "chunks" / "aa" / "bb" / "c.chunk").read_bytes() == b"payload" * 100
    assert (path_restored / "current.link").is_symlink()


def test_backup_refuses_running_service(tmp_path):
    path_root = tmp_path / "root"
    path_root.mkdir()
    _prepare_root(path_root)
    h_fd = os.open(path_root / kInstanceLockName, os.O_RDWR | os.O_CREAT, 0o600)
    fcntl.flock(h_fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
    try:
        with pytest.raises(BackupError) as exc_info:
            cmd_backup(_backup_args(path_root, tmp_path / "backup"))
        assert exc_info.value.n_exit_code == 2
    finally:
        fcntl.flock(h_fd, fcntl.LOCK_UN)
        os.close(h_fd)


def test_backup_refuses_output_inside_root(tmp_path):
    path_root = tmp_path / "root"
    path_root.mkdir()
    _prepare_root(path_root)
    with pytest.raises(BackupError) as exc_info:
        cmd_backup(_backup_args(path_root, path_root / "backup"))
    assert exc_info.value.n_exit_code == 2


def test_restore_refuses_nonempty_without_force(tmp_path):
    path_root = tmp_path / "root"
    path_root.mkdir()
    _prepare_root(path_root)
    path_backup = tmp_path / "backup"
    assert cmd_backup(_backup_args(path_root, path_backup)) == 0

    path_target = tmp_path / "target"
    path_target.mkdir()
    (path_target / "existing").write_text("x", encoding="utf-8")
    with pytest.raises(BackupError) as exc_info:
        cmd_restore(_restore_args(path_backup, path_target))
    assert exc_info.value.n_exit_code == 3


def test_restore_refuses_input_inside_target_before_side_effects(tmp_path):
    """备份位于恢复目标之内：必须在锁文件/移动现场前拒绝（P1 冷恢复）。

    缺陷形态：恢复把目标根内的备份连同现场 rename 到 .failed.*，随后仍从旧路径
    复制，目标只剩 instance.lock。现在应直接返回参数错误，不移动任何文件。
    """
    path_source = tmp_path / "source"
    path_source.mkdir()
    _prepare_root(path_source)
    path_target = tmp_path / "target"
    path_target.mkdir()
    path_backup = path_target / "backup"
    assert cmd_backup(_backup_args(path_source, path_backup)) == 0

    with pytest.raises(BackupError) as exc_info:
        cmd_restore(_restore_args(path_backup, path_target, b_force=True))
    assert exc_info.value.n_exit_code == 2
    # 无锁、无现场移动、备份原样保留：输入和目标都没有被恢复流程改写。
    assert not (path_target / kInstanceLockName).exists()
    assert not list(tmp_path.glob("target.failed.*"))
    assert (path_backup / "manifest.json").is_file()
    assert (path_backup / "meta" / "CURRENT").is_file()


def test_restore_refuses_target_inside_input(tmp_path):
    """恢复目标位于备份之内：同样必须在写入/加锁前拒绝。"""
    path_source = tmp_path / "source"
    path_source.mkdir()
    _prepare_root(path_source)
    path_backup = tmp_path / "backup"
    assert cmd_backup(_backup_args(path_source, path_backup)) == 0
    path_target = path_backup / "restore-target"
    path_target.mkdir()

    with pytest.raises(BackupError) as exc_info:
        cmd_restore(_restore_args(path_backup, path_target, b_force=True))
    assert exc_info.value.n_exit_code == 2
    assert not (path_target / kInstanceLockName).exists()
    assert (path_backup / "manifest.json").is_file()


def test_restore_refuses_symlink_alias_overlap(tmp_path):
    """符号链接别名也必须按真实路径判为重叠，不能绕过检查。"""
    path_source = tmp_path / "source"
    path_source.mkdir()
    _prepare_root(path_source)
    path_real_root = tmp_path / "real-root"
    path_real_root.mkdir()
    path_backup = path_real_root / "backup"
    assert cmd_backup(_backup_args(path_source, path_backup)) == 0

    path_link = tmp_path / "root-link"
    os.symlink(path_real_root, path_link)
    with pytest.raises(BackupError) as exc_info:
        cmd_restore(_restore_args(path_backup, path_link, b_force=True))
    assert exc_info.value.n_exit_code == 2
    assert not (path_real_root / kInstanceLockName).exists()


def test_restore_force_keeps_failed_copy(tmp_path):
    path_root = tmp_path / "root"
    path_root.mkdir()
    _prepare_root(path_root)
    path_backup = tmp_path / "backup"
    assert cmd_backup(_backup_args(path_root, path_backup)) == 0

    path_target = tmp_path / "target"
    path_target.mkdir()
    (path_target / "existing").write_text("x", encoding="utf-8")
    assert cmd_restore(_restore_args(path_backup, path_target, b_force=True)) == 0
    v_failed = list(tmp_path.glob("target.failed.*"))
    assert len(v_failed) == 1
    assert (v_failed[0] / "existing").read_text(encoding="utf-8") == "x"
    assert (path_target / "meta" / "CURRENT").is_file()


def test_restore_holds_instance_lock_inode_during_copy(tmp_path, monkeypatch):
    """恢复复制期间第二个进程必须取不到"新根"的实例锁。

    缺陷形态：恢复先锁 `root/instance.lock`，随后 `os.replace(root, root.failed.<stamp>)`
    把整个数据根（含被 flock 的锁 inode）挪走再 mkdir 新根——被锁 inode 留在旧目录，
    新根的同名锁文件可以被第二个进程重新打开并加锁，恢复复制期间它与服务/其它 CLI
    就能并发访问数据库与块文件。修复要求：根目录与锁文件原地不动，只移动业务子项，
    锁 fd 持有到恢复结束。
    """
    path_root = tmp_path / "root"
    path_root.mkdir()
    _prepare_root(path_root)
    path_backup = tmp_path / "backup"
    assert cmd_backup(_backup_args(path_root, path_backup)) == 0

    path_target = tmp_path / "target"
    path_target.mkdir()
    (path_target / "existing").write_bytes(b"stale")
    v_overlap = []
    v_ino_during = []
    _copy_real = backup_module._copy_one

    def _copy_with_lock_probe(path_base_src, path_base_dst, js_entry):
        if not v_overlap:
            # 处于恢复持锁窗口（复制进行中）：第二个进程此刻必须被拒绝。
            lock_probe = backup_module._InstanceLock(path_target)
            try:
                lock_probe.acquire()
            except (BackupError, OSError) as exc:
                v_overlap.append(exc)
            else:
                lock_probe.release()
                v_overlap.append(None)
            v_ino_during.append((path_target / kInstanceLockName).stat().st_ino)
        _copy_real(path_base_src, path_base_dst, js_entry)

    monkeypatch.setattr(backup_module, "_copy_one", _copy_with_lock_probe)
    assert cmd_restore(_restore_args(path_backup, path_target, b_force=True)) == 0

    assert v_overlap and v_overlap[0] is not None, "恢复复制期间实例锁被第二个进程取得"
    assert isinstance(v_overlap[0], BackupError)
    assert v_overlap[0].n_exit_code == 2
    # 锁 inode 全程未变：新根从未出现另一把可加锁的同名文件。
    assert v_ino_during == [(path_target / kInstanceLockName).stat().st_ino]
    # 恢复结束必须释放锁，否则下一次停机运维会误判"服务仍在运行"。
    with backup_module._InstanceLock(path_target):
        pass
    # 现场语义不变：原内容整份保留在 .failed.<stamp>，根目录本身没被替换。
    v_failed = list(tmp_path.glob("target.failed.*"))
    assert len(v_failed) == 1
    assert (v_failed[0] / "existing").read_bytes() == b"stale"


def test_cli_backup_and_verify(tmp_path):
    path_root = tmp_path / "root"
    path_root.mkdir()
    _prepare_root(path_root)
    path_backup = tmp_path / "backup"
    assert cli_main(["backup", "--output", str(path_backup),
                     "--storage-root", str(path_root)]) == 0
    assert cli_main(["backup", "--verify", str(path_backup)]) == 0


# ---------------------------------------------------------------------------
# 清单声明类型 = 契约：符号链接不能绕过校验
# ---------------------------------------------------------------------------

def _rewrite_manifest(path_backup: Path, fn_change) -> None:
    path_manifest = path_backup / "manifest.json"
    js_manifest = json.loads(path_manifest.read_text(encoding="utf-8"))
    fn_change(js_manifest)
    path_manifest.write_text(json.dumps(js_manifest, indent=2) + "\n", encoding="utf-8")


def _entry(js_manifest, str_rel: str):
    for js_entry in js_manifest["files"]:
        if js_entry["path"] == str_rel:
            return js_entry
    raise AssertionError(f"manifest 缺少条目 {str_rel}")


def test_verify_rejects_symlink_where_manifest_declares_file(tmp_path):
    """清单声明普通文件、实际是悬空符号链接：verify 与 restore 都必须退出 4。

    缺陷形态：校验看到符号链接直接跳过，files=1/bytes=0 仍然报成功，恢复复制又照抄
    链接，恢复后的业务文件不可读。
    """
    path_root = tmp_path / "root"
    path_root.mkdir()
    _prepare_root(path_root)
    path_backup = tmp_path / "backup"
    assert cmd_backup(_backup_args(path_root, path_backup)) == 0

    path_victim = path_backup / "meta" / "CURRENT"
    path_victim.unlink()
    os.symlink("nowhere-at-all", path_victim)

    with pytest.raises(BackupError) as exc_info:
        cmd_backup(SimpleNamespace(verify=str(path_backup)))
    assert exc_info.value.n_exit_code == 4
    assert "声明为普通文件但实际是符号链接" in str(exc_info.value)

    path_target = tmp_path / "target"
    with pytest.raises(BackupError) as restore_info:
        cmd_restore(_restore_args(path_backup, path_target))
    assert restore_info.value.n_exit_code == 4
    # 校验先于落盘：坏备份不能留下半恢复现场。
    assert not path_target.exists()


def test_verify_rejects_symlink_target_mismatch(tmp_path):
    """清单声明链接但与实际 readlink 不一致：拒绝（退出 4）。"""
    path_root = tmp_path / "root"
    path_root.mkdir()
    _prepare_root(path_root)
    path_backup = tmp_path / "backup"
    assert cmd_backup(_backup_args(path_root, path_backup)) == 0
    def _claim_other_target(js_manifest) -> None:
        _entry(js_manifest, "current.link")["symlink"] = "meta/OTHER"

    _rewrite_manifest(path_backup, _claim_other_target)

    with pytest.raises(BackupError) as exc_info:
        cmd_backup(SimpleNamespace(verify=str(path_backup)))
    assert exc_info.value.n_exit_code == 4
    assert "目标不符" in str(exc_info.value)


def test_verify_rejects_symlink_target_outside_root(tmp_path):
    """清单声明的链接目标越出数据根：拒绝（退出 4），不按可信输入重建。"""
    path_root = tmp_path / "root"
    path_root.mkdir()
    _prepare_root(path_root)
    path_backup = tmp_path / "backup"
    assert cmd_backup(_backup_args(path_root, path_backup)) == 0
    for str_target in ("../outside", "/etc/passwd"):
        _rewrite_manifest(
            path_backup,
            lambda js_manifest, str_t=str_target: _entry(js_manifest, "current.link").update(
                {"symlink": str_t}))
        with pytest.raises(BackupError) as exc_info:
            cmd_backup(SimpleNamespace(verify=str(path_backup)))
        assert exc_info.value.n_exit_code == 4
        assert "符号链接目标" in str(exc_info.value)


def test_verify_rejects_dangling_declared_symlink(tmp_path):
    """声明为链接但目标在备份里不存在（悬空）：报错，不能计 0 字节放过。"""
    path_root = tmp_path / "root"
    path_root.mkdir()
    _prepare_root(path_root)
    path_backup = tmp_path / "backup"
    assert cmd_backup(_backup_args(path_root, path_backup)) == 0
    (path_backup / "meta" / "CURRENT").unlink()

    with pytest.raises(BackupError) as exc_info:
        cmd_backup(SimpleNamespace(verify=str(path_backup)))
    assert exc_info.value.n_exit_code == 4
    assert "悬空" in str(exc_info.value)


def test_verify_rejects_manifest_entry_over_instance_lock(tmp_path):
    """清单条目不得指向实例锁：覆盖它会换掉恢复期间持有的锁 inode。"""
    path_root = tmp_path / "root"
    path_root.mkdir()
    _prepare_root(path_root)
    path_backup = tmp_path / "backup"
    assert cmd_backup(_backup_args(path_root, path_backup)) == 0

    _rewrite_manifest(path_backup, lambda js_manifest: js_manifest["files"].append(
        {"path": kInstanceLockName, "size": 0, "sha256": ""}))
    path_target = tmp_path / "target"
    with pytest.raises(BackupError) as exc_info:
        cmd_restore(_restore_args(path_backup, path_target))
    assert exc_info.value.n_exit_code == 4
    assert kInstanceLockName in str(exc_info.value)
    assert not path_target.exists()


def test_copy_one_rejects_type_confusion(tmp_path):
    """恢复复制走与校验同一套规则：声明文件而实际是链接时不复制。"""
    path_src = tmp_path / "src"
    path_src.mkdir()
    os.symlink("nowhere-at-all", path_src / "data.bin")
    path_dst = tmp_path / "dst"
    path_dst.mkdir()

    with pytest.raises(BackupError) as exc_info:
        backup_module._copy_one(path_src, path_dst,
                                {"path": "data.bin", "size": 0, "sha256": ""})
    assert exc_info.value.n_exit_code == 4
    assert not (path_dst / "data.bin").exists()
    assert not (path_dst / "data.bin").is_symlink()
