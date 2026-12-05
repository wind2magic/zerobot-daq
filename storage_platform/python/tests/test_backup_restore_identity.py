"""P3-6 冷备份/恢复 CLI：恢复身份门禁（跨节点/跨集群恢复必须拒绝）。

背景（三节点演练暴露的缺陷）：manifest 只记录 node_id，且 `restore` 从不比对身份——
用 `NODE_ID=node-2` 恢复 node-1 的备份被**静默接受**（退出 0），等于把一个节点的完整
Raft 状态搬进另一个节点目录：同一集群里出现两个携带同一 Raft 身份的节点（脑裂风险），
或把其它集群的状态混进本集群。三节点演练里对应的判别性检查是
`python/tests/cluster_backup_restore_drill.py` 的 E3/E4（真实 `sp-admin` 退出码）。

本模块固定判据：

1. `backup` 在 manifest 记录 `node_id` 与 `cluster_id`；
2. `restore` 的 `NODE_ID` / `CLUSTER_ID` 与清单不一致 → 拒绝（退出 2），且
   **不创建**目标目录（身份门禁先于任何落盘）；
3. 两边身份一致 → 正常恢复；
4. 身份不一致但显式 `SP_ALLOW_RESTORE_IDENTITY_MISMATCH=1` → 警告后继续（节点改名/
   集群迁移演练的逃生口）；
5. 旧备份没有身份记录（备份时未导出变量）→ 打印提示后继续恢复，不把旧备份变成不可用；
6. 走 `sp_admin.cli.main` 时同样退出 2（门禁不能被 CLI 吞掉）；备份内容不合格优先报
   退出 4，不被身份错配掩盖成"参数问题"。
"""

from __future__ import annotations

import json
from pathlib import Path
from types import SimpleNamespace

import pytest

from sp_admin.backup import BackupError, cmd_backup, cmd_restore, k_identity_override_env
from sp_admin.cli import main as cli_main


def _prepare_root(path_root: Path) -> None:
    (path_root / "meta").mkdir(parents=True)
    (path_root / "meta" / "CURRENT").write_text("MANIFEST-000001\n", encoding="utf-8")
    (path_root / "raft").mkdir(parents=True)
    (path_root / "raft" / "000009.log").write_bytes(b"raft-state" * 32)


def _backup_args(path_root: Path, path_output: Path, b_force: bool = False) -> SimpleNamespace:
    return SimpleNamespace(storage_root=str(path_root), output=str(path_output),
                           verify=None, force=b_force, include_staging=False)


def _restore_args(path_input: Path, path_root: Path, b_force: bool = False) -> SimpleNamespace:
    return SimpleNamespace(input=str(path_input), storage_root=str(path_root), force=b_force)


def _clear_identity(monkeypatch) -> None:
    """清掉环境里的身份变量：宿主可能残留 NODE_ID/CLUSTER_ID，会让断言随环境漂移。"""
    for str_key in ("NODE_ID", "CLUSTER_ID", k_identity_override_env):
        monkeypatch.delenv(str_key, raising=False)


def test_backup_records_node_and_cluster_identity(tmp_path, monkeypatch):
    _clear_identity(monkeypatch)
    monkeypatch.setenv("NODE_ID", "node-1")
    monkeypatch.setenv("CLUSTER_ID", "sp-cluster-a")
    path_root = tmp_path / "root"
    path_root.mkdir()
    _prepare_root(path_root)
    path_backup = tmp_path / "backup"

    assert cmd_backup(_backup_args(path_root, path_backup)) == 0
    js_manifest = json.loads((path_backup / "manifest.json").read_text(encoding="utf-8"))
    assert js_manifest["node_id"] == "node-1"
    assert js_manifest["cluster_id"] == "sp-cluster-a"


def test_restore_refuses_node_identity_mismatch(tmp_path, monkeypatch):
    """node-1 的备份不能恢复成 node-2：拒绝且不创建目标目录。"""
    _clear_identity(monkeypatch)
    monkeypatch.setenv("NODE_ID", "node-1")
    monkeypatch.setenv("CLUSTER_ID", "sp-cluster-a")
    path_root = tmp_path / "root"
    path_root.mkdir()
    _prepare_root(path_root)
    path_backup = tmp_path / "backup"
    assert cmd_backup(_backup_args(path_root, path_backup)) == 0

    monkeypatch.setenv("NODE_ID", "node-2")
    path_target = tmp_path / "target"
    with pytest.raises(BackupError) as exc_info:
        cmd_restore(_restore_args(path_backup, path_target))
    assert exc_info.value.n_exit_code == 2
    assert "NODE_ID" in str(exc_info.value)
    # 身份门禁先于落盘：连目录都不许出现（否则半恢复现场会误导后续操作）。
    assert not path_target.exists()


def test_restore_refuses_cluster_identity_mismatch(tmp_path, monkeypatch):
    """其它集群的备份不能恢复进本集群（节点名相同也不行）。"""
    _clear_identity(monkeypatch)
    monkeypatch.setenv("NODE_ID", "node-1")
    monkeypatch.setenv("CLUSTER_ID", "sp-cluster-a")
    path_root = tmp_path / "root"
    path_root.mkdir()
    _prepare_root(path_root)
    path_backup = tmp_path / "backup"
    assert cmd_backup(_backup_args(path_root, path_backup)) == 0

    monkeypatch.setenv("CLUSTER_ID", "sp-cluster-b")
    path_target = tmp_path / "target"
    with pytest.raises(BackupError) as exc_info:
        cmd_restore(_restore_args(path_backup, path_target))
    assert exc_info.value.n_exit_code == 2
    assert "CLUSTER_ID" in str(exc_info.value)
    assert not path_target.exists()


def test_restore_accepts_matching_identity(tmp_path, monkeypatch):
    """同节点、同集群的恢复必须照常进行（门禁不能误伤正常演练流程）。"""
    _clear_identity(monkeypatch)
    monkeypatch.setenv("NODE_ID", "node-1")
    monkeypatch.setenv("CLUSTER_ID", "sp-cluster-a")
    path_root = tmp_path / "root"
    path_root.mkdir()
    _prepare_root(path_root)
    path_backup = tmp_path / "backup"
    assert cmd_backup(_backup_args(path_root, path_backup)) == 0

    path_target = tmp_path / "target"
    assert cmd_restore(_restore_args(path_backup, path_target)) == 0
    assert (path_target / "raft" / "000009.log").read_bytes() == b"raft-state" * 32


def test_restore_override_allows_cross_node_with_warning(tmp_path, monkeypatch, capsys):
    _clear_identity(monkeypatch)
    monkeypatch.setenv("NODE_ID", "node-1")
    monkeypatch.setenv("CLUSTER_ID", "sp-cluster-a")
    path_root = tmp_path / "root"
    path_root.mkdir()
    _prepare_root(path_root)
    path_backup = tmp_path / "backup"
    assert cmd_backup(_backup_args(path_root, path_backup)) == 0

    monkeypatch.setenv("NODE_ID", "node-2")
    monkeypatch.setenv(k_identity_override_env, "1")
    path_target = tmp_path / "target"
    assert cmd_restore(_restore_args(path_backup, path_target)) == 0
    assert (path_target / "meta" / "CURRENT").is_file()
    assert "警告" in capsys.readouterr().err


def test_restore_allows_backup_without_recorded_identity(tmp_path, monkeypatch, capsys):
    """旧备份（备份时未导出 NODE_ID/CLUSTER_ID）仍可恢复，但要提示身份无法核对。"""
    _clear_identity(monkeypatch)
    path_root = tmp_path / "root"
    path_root.mkdir()
    _prepare_root(path_root)
    path_backup = tmp_path / "backup"
    assert cmd_backup(_backup_args(path_root, path_backup)) == 0
    js_manifest = json.loads((path_backup / "manifest.json").read_text(encoding="utf-8"))
    assert js_manifest["node_id"] == "" and js_manifest["cluster_id"] == ""

    monkeypatch.setenv("NODE_ID", "node-2")
    monkeypatch.setenv("CLUSTER_ID", "sp-cluster-a")
    path_target = tmp_path / "target"
    assert cmd_restore(_restore_args(path_backup, path_target)) == 0
    assert "无法核对备份身份" in capsys.readouterr().err


def test_cli_restore_identity_mismatch_exits_2(tmp_path, monkeypatch):
    """CLI 出口码：门禁不能被 sp_admin.cli.main 吞成 0。"""
    _clear_identity(monkeypatch)
    monkeypatch.setenv("NODE_ID", "node-1")
    monkeypatch.setenv("CLUSTER_ID", "sp-cluster-a")
    path_root = tmp_path / "root"
    path_root.mkdir()
    _prepare_root(path_root)
    path_backup = tmp_path / "backup"
    assert cli_main(["backup", "--output", str(path_backup),
                     "--storage-root", str(path_root)]) == 0

    monkeypatch.setenv("NODE_ID", "node-2")
    path_target = tmp_path / "target"
    assert cli_main(["restore", "--input", str(path_backup),
                     "--storage-root", str(path_target)]) == 2
    assert not path_target.exists()


def test_corrupt_backup_reports_checksum_before_identity(tmp_path, monkeypatch):
    """内容不合格（4）优先于身份错配（2）：坏备份不能被误报成参数问题。"""
    _clear_identity(monkeypatch)
    monkeypatch.setenv("NODE_ID", "node-1")
    monkeypatch.setenv("CLUSTER_ID", "sp-cluster-a")
    path_root = tmp_path / "root"
    path_root.mkdir()
    _prepare_root(path_root)
    path_backup = tmp_path / "backup"
    assert cmd_backup(_backup_args(path_root, path_backup)) == 0
    path_victim = path_backup / "raft" / "000009.log"
    by_victim = bytearray(path_victim.read_bytes())
    by_victim[0] ^= 0xFF
    path_victim.write_bytes(bytes(by_victim))

    monkeypatch.setenv("NODE_ID", "node-2")
    path_target = tmp_path / "target"
    with pytest.raises(BackupError) as exc_info:
        cmd_restore(_restore_args(path_backup, path_target))
    assert exc_info.value.n_exit_code == 4
    assert not path_target.exists()
