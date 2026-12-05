"""WP-G01：sp-admin 的 feature 组——功能标记的离线查询与启用入队（含真实消费端到端）。

修复前：`sp-admin feature` 不存在（argparse 报错退出 2），`bootstrap-feature-status` /
`bootstrap-enable-safe-blob-gc` / `bootstrap-enable-chunkref-index` 也不存在——两个复制
功能标记没有任何生产入口（R01 的 Manifest/发布复核休眠、chunkrefs 回填永不开始）。

覆盖：
- 离线查询：全新库两个标记都未启用；查询只读、不写状态、不含凭据；
- 启用只**入队**：退出码 0，输出"已入队"，且**不得**出现"已启用 / 已生效"；
- 真实端到端：入队 → 启动节点（队列消费器经 Raft 提交，cv=3 / cv=2 门控在单节点满足）
  → 停服 → `feature status` 读到已启用（chunkref 的 backfill_complete 仍为 false）；
- 接线：handler 名到 bootstrap 子命令的映射（不依赖真实二进制）。
"""

from __future__ import annotations

import os
import subprocess
import sys
from pathlib import Path

import pytest

import sp_server

# 模块级 gate：缺二进制时跳过；SP_TEST_SERVER_BIN 配错或 SP_REQUIRE_SERVER_BIN=1 时硬错误。
k_bin = sp_server.server_bin_or_skip()

k_repo_root = Path(__file__).resolve().parents[2]
k_python_root = k_repo_root / "python"
if str(k_python_root) not in sys.path:
    sys.path.insert(0, str(k_python_root))

import sp_admin.feature as feature  # noqa: E402


def _run_cli(v_args: list, path_root: Path) -> subprocess.CompletedProcess:
    map_env = dict(os.environ)
    map_env["STORAGE_ROOT"] = str(path_root)
    map_env["SP_SERVER_BIN"] = str(k_bin)
    map_env["PYTHONPATH"] = str(k_python_root) + os.pathsep + map_env.get("PYTHONPATH", "")
    return subprocess.run([sys.executable, "-m", "sp_admin", *v_args], env=map_env,
                          capture_output=True, text=True, check=False)


def _run_bootstrap(v_args: list, path_root: Path) -> subprocess.CompletedProcess:
    return subprocess.run([str(k_bin), *v_args],
                          env=dict(os.environ, STORAGE_ROOT=str(path_root)),
                          capture_output=True, text=True, check=False)


def test_feature_status_lists_all_flags_disabled(tmp_path):
    """离线查询：三个标记的键缺失都 = 未启用；输出不含任何凭据字段。"""

    path_root = tmp_path / "storage"
    path_root.mkdir()
    res = _run_cli(["feature", "status"], path_root)
    assert res.returncode == 0, res.stderr
    assert "safe_blob_gc: 未启用" in res.stdout, res.stdout
    assert "chunkref_index: 未启用" in res.stdout, res.stdout
    assert "conversion_cancel_resolution: 未启用" in res.stdout, res.stdout
    # §6.3：装配所有权语义的复制边界也必须能在状态里查到（否则永远无法建立）。
    assert "resumable_upload_assembly: 未启用" in res.stdout, res.stdout
    # B4-R05：撤销顺序语义的复制边界同理（没有入口就永远无法启用）。
    assert "credential_order_v1: 未启用" in res.stdout, res.stdout
    for str_forbidden in ("token", "password", "session", "digest", "secret"):
        assert str_forbidden not in res.stdout.lower(), res.stdout


def test_feature_enable_only_queues_and_never_claims_effective(tmp_path):
    """启用只入队：退出码 0 = 成功入队；不得输出"已启用 / 已生效"。"""

    path_root = tmp_path / "storage"
    path_root.mkdir()
    for v_args, str_feature in (
            (["feature", "enable-safe-blob-gc"], "safe_blob_gc"),
            (["feature", "enable-chunkref-index"], "chunkref_index"),
            (["feature", "enable-conversion-cancel-resolution"],
             "conversion_cancel_resolution"),
            (["feature", "enable-resumable-upload-assembly"],
             "resumable_upload_assembly"),
            (["feature", "enable-credential-order-v1"], "credential_order_v1")):
        res = _run_cli(v_args, path_root)
        assert res.returncode == 0, res.stderr
        assert "已入队" in res.stdout, res.stdout
        assert str_feature in res.stdout, res.stdout
        assert "经 Raft 提交" in res.stdout, res.stdout
        # 不得宣称已生效/已启用/已吊销/已禁用/已撤销（否定式说明"不表示已生效"可以有）。
        for str_claimed in ("已启用", "已吊销", "已禁用", "已撤销"):
            assert str_claimed not in res.stdout, res.stdout
        assert "不表示已生效" in res.stdout, res.stdout
    # 入队本身不改变已应用状态：仍是未启用。
    res_status = _run_cli(["feature", "status"], path_root)
    assert "safe_blob_gc: 未启用" in res_status.stdout, res_status.stdout
    # bootstrap 子命令是同一入口（CLI 只是封装），并给出可对账的 admin_op_id。
    res_raw = _run_bootstrap(["bootstrap-enable-safe-blob-gc"], path_root)
    assert res_raw.returncode == 0, res_raw.stderr
    assert "status: QUEUED" in res_raw.stdout, res_raw.stdout
    assert "admin_op_id: " in res_raw.stdout, res_raw.stdout


def test_feature_enable_is_applied_after_node_start(tmp_path):
    """端到端：入队 → 启动节点消费（经 Raft 提交）→ 停服后读到已启用。

    单节点集群的多数派门控为 1（自己即多数），因此 cv=3 / cv=2 的启用命令都能提交；
    这同时证明"入队"与"生效"是两件事——中间状态查询仍是未启用。
    """

    path_root = tmp_path / "storage"
    path_root.mkdir()
    for v_args in (["feature", "enable-safe-blob-gc"], ["feature", "enable-chunkref-index"],
                   ["feature", "enable-conversion-cancel-resolution"],
                   ["feature", "enable-resumable-upload-assembly"],
                   ["feature", "enable-credential-order-v1"]):
        res = _run_cli(v_args, path_root)
        assert res.returncode == 0, res.stderr
    res_before = _run_cli(["feature", "status"], path_root)
    assert "safe_blob_gc: 未启用" in res_before.stdout, res_before.stdout
    assert "conversion_cancel_resolution: 未启用" in res_before.stdout, res_before.stdout
    # 启动节点：队列消费器按序 commit，成功后删除队列项（P0-2 消费规则）。
    proc, _ = sp_server.launch_server(path_root, str_log_tag="sp-feature-queue")
    try:
        sp_server.terminate(proc)
    finally:
        if proc.poll() is None:
            proc.kill()
    res_after = _run_cli(["feature", "status"], path_root)
    assert res_after.returncode == 0, res_after.stderr
    assert "safe_blob_gc: 已启用" in res_after.stdout, res_after.stdout
    assert "chunkref_index: 已启用" in res_after.stdout, res_after.stdout
    assert "conversion_cancel_resolution: 已启用" in res_after.stdout, res_after.stdout
    assert "resumable_upload_assembly: 已启用" in res_after.stdout, res_after.stdout
    assert "credential_order_v1: 已启用" in res_after.stdout, res_after.stdout
    # 启用只打开索引维护：回填完成标志不因此被置位（由回填任务推进）。
    assert "回填未完成" in res_after.stdout, res_after.stdout


def test_feature_handlers_call_expected_bootstrap_subcommands(monkeypatch, capsys):
    """接线：feature 组的 handler 必须调用对应的 bootstrap 子命令（argv 契约）。

    入队结果走结构化入口（B123-R07 §10.1）；这里返回一条完整回执，断言 CLI 输出的是
    "已入队"而不是"已启用/已生效"。
    """

    v_calls = []

    def _fake_json(argv, _root, _bin, opt_stdin=None):
        v_calls.append(list(argv))
        return ({"status": "QUEUED", "admin_op_id": "a" * 64, "queue_seq": 7,
                 "commands": [{"admin_op_id": "a" * 64, "queue_seq": 7,
                               "action": argv[0]}],
                 "targets": {}}, "", "")

    monkeypatch.setattr(feature, "run_bootstrap_json", _fake_json)

    class _Args:
        storage_root = None
        server_bin = None
        json = False

    assert feature.cmd_feature_enable_safe_blob_gc(_Args()) == 0
    assert feature.cmd_feature_enable_chunkref_index(_Args()) == 0
    assert feature.cmd_feature_enable_conversion_cancel_resolution(_Args()) == 0
    assert feature.cmd_feature_enable_resumable_upload_assembly(_Args()) == 0
    assert feature.cmd_feature_enable_credential_order_v1(_Args()) == 0
    assert v_calls == [["bootstrap-enable-safe-blob-gc"], ["bootstrap-enable-chunkref-index"],
                       ["bootstrap-enable-conversion-cancel-resolution"],
                       ["bootstrap-enable-resumable-upload-assembly"],
                       ["bootstrap-enable-credential-order-v1"]]
    str_out = capsys.readouterr().out
    # 允许出现否定式说明"不表示已生效"，但不得宣称已启用/已生效。
    assert "已入队" in str_out and "已启用" not in str_out and "不表示已生效" in str_out


def test_credential_order_enable_requires_stopped_service(tmp_path):
    """服务运行中执行启用：sp-admin 明确失败（退出码 2），绝不"看起来已入队"。

    与其它改状态子命令同口径：引擎打不开实例锁/Raft 库 → AdminError → 退出码 2。
    （裸 bootstrap-* 子命令此时退出码 1；sp-admin 是对外入口，其失败语义是 2。）
    """
    path_root = tmp_path / "storage"
    path_root.mkdir()
    proc, _endpoint = sp_server.launch_server(path_root, str_log_tag="sp-feature-running")
    try:
        res = _run_cli(["feature", "enable-credential-order-v1"], path_root)
    finally:
        sp_server.terminate(proc)
        if proc.poll() is None:
            proc.kill()
    assert res.returncode == 2, (res.returncode, res.stdout, res.stderr)
    assert "引擎引导失败" in res.stderr, res.stderr


def test_feature_status_rejects_empty_engine_output(monkeypatch):
    """引擎没有返回任何字段时必须明确失败（不能静默报"未启用"）。"""

    monkeypatch.setattr(feature, "_run", lambda _argv, _args: "")

    class _Args:
        storage_root = None
        server_bin = None

    with pytest.raises(Exception):
        feature.cmd_feature_status(_Args())
