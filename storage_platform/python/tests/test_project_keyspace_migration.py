"""评审 §5.1「项目记录与包记录的键空间分离」的端到端用例。

背景（docs/code-review-remediation-plan.md §5.1）：项目记录曾与数据包元数据共用
`package/<seg(project_id)>/meta` 键，包写路径会覆盖项目记录、丢掉项目名。本改动把项目
记录挪到独立键 `project/<seg(project_id)>`，并在引擎启动时（Raft 恢复之后、对外服务
之前）自动把存量旧键迁移到新键（本地动作、不经 Raft、幂等）。

本模块用真实二进制覆盖三件事：

1. **旧键回退**：只有旧键布局时，`bootstrap-list-projects` 仍列出项目（过渡期双读）；
2. **启动迁移**：以旧键布局启动新版本，登录会话里项目名正常，且 `inspect-state` 报告
   旧键项目记录数归零、`project/` 族计数为 1；用项目 ID 当 package_id 创建版本仍 404
   （3.2 回归在迁移后等价）；
3. **显式离线子命令**：`migrate-state --dry-run` 列出将迁移的记录且零写入，`--dry-run`
   之外真正搬迁、第二遍幂等零写入。

旧键布局由 storage-unit（测试二进制）预置：生产二进制没有任何写旧键的路径，
见 tests/support/engine_unit_entrypoints.cpp 的 seedLegacyProjectsForTest。

判别性：
- 去掉启动迁移 → `inspect-state` 的 `legacy_project_records` 仍为 1、`project/` 为 0；
- 去掉旧键回退 → 迁移前 `bootstrap-list-projects` 输出为空；
- 迁移写成只写新键不删旧键 → 第二遍仍命中旧键，"零写入"断言失败。

需要已编译的 storage-server 与 storage-unit；缺失时按 sp_server.server_bin_or_skip 跳过。
"""

from __future__ import annotations

import json
import os
import subprocess
import uuid
from pathlib import Path

import requests

import sp_server

# 模块级 gate：缺二进制时跳过；SP_TEST_SERVER_BIN 配错或 SP_REQUIRE_SERVER_BIN=1
#   时为硬错误（语义见 sp_server.server_bin_or_skip）。
sp_server.server_bin_or_skip()


def _storage_unit() -> Path:
    """定位 storage-unit（旧键布局预置器）。与 storage-server 同目录（build/）。"""
    return sp_server.server_bin().parent / "storage-unit"


def _seed_legacy_project(path_root: Path, str_project_id: str, str_name: str) -> None:
    """用 storage-unit 预置旧键布局：package/<seg(project_id)>/meta 里放项目记录。"""
    path_unit = _storage_unit()
    assert path_unit.is_file(), f"未找到 storage-unit：{path_unit}"
    res = subprocess.run(
        [str(path_unit)],
        env={**os.environ, "SP_TEST_SEED_LEGACY_ROOT": str(path_root),
             # storage-unit 内部的 testConfig 会覆写 STORAGE_ROOT，故目标目录用独立变量。
             "STORAGE_ROOT": str(path_root),
             "SP_TEST_SEED_LEGACY_PROJECTS": f"{str_project_id}:{str_name}"},
        capture_output=True, text=True, timeout=300)
    # 不校验退出码：storage-unit 的主体会先跑完整套单测（与本次预置无关，重负载下
    # 偶有环境相关的抖动）。以 "seeded:" 行 + 随后的 inspect 断言为准。
    assert f"seeded: {str_project_id}" in res.stdout, res.stdout + res.stderr


def _run(path_root: Path, v_args: list) -> subprocess.CompletedProcess:
    return subprocess.run(
        [str(sp_server.server_bin()), *v_args],
        env={**os.environ, "STORAGE_ROOT": str(path_root)},
        capture_output=True, text=True, timeout=120)


def _inspect(path_root: Path) -> dict:
    res = _run(path_root, ["inspect-state"])
    assert res.returncode == 0, res.stderr
    for str_line in res.stdout.splitlines():
        if str_line.startswith("meta_state: "):
            return json.loads(str_line[len("meta_state: "):])
    raise AssertionError(f"inspect-state 无 meta_state 行：{res.stdout}")


def test_legacy_layout_read_via_fallback_then_migrated(tmp_path):
    """旧键布局先经双读可见；启动新版本后迁移收敛，会话项目名正常、旧键失效。"""
    path_root = tmp_path / "keyspace"
    path_root.mkdir()
    str_project_id = uuid.uuid4().hex
    str_name = "迁移演示项目"

    # 升级现场：只有旧键布局，没有任何 project/ 键。
    _seed_legacy_project(path_root, str_project_id, str_name)

    # ① 过渡期双读：只读子命令仍列出项目（旧键回退）。
    res_list = _run(path_root, ["bootstrap-list-projects"])
    assert res_list.returncode == 0, res_list.stderr
    assert res_list.stdout.strip() == f"{str_project_id} {str_name}", res_list.stdout
    js_before = _inspect(path_root)
    assert js_before["legacy_project_records"] == 1, js_before
    assert js_before["meta_keys"]["project"]["keys"] == 0, js_before

    # ② 显式离线子命令 --dry-run：列出将迁移的记录、零写入。
    res_dry = _run(path_root, ["migrate-state", "--dry-run"])
    assert res_dry.returncode == 0, res_dry.stderr
    assert f"migrate: {str_project_id}" in res_dry.stdout, res_dry.stdout
    assert "would_migrate: 1" in res_dry.stdout, res_dry.stdout
    assert "不可降级" in res_dry.stderr, res_dry.stderr
    # dry-run 不写任何键：旧键仍在。
    assert _inspect(path_root)["legacy_project_records"] == 1

    # ③ 离线签发令牌（新版本经旧键回退确认项目存在），并预置一个账号。
    res_tok = subprocess.run(
        [str(sp_server.server_bin()), "bootstrap-token", str_project_id, "--write"],
        env={**os.environ, "STORAGE_ROOT": str(path_root)},
        capture_output=True, text=True, timeout=120)
    assert res_tok.returncode == 0, res_tok.stderr
    str_token = next(line.split(": ", 1)[1] for line in res_tok.stdout.splitlines()
                     if line.startswith("token:"))
    str_password = "keyspace-test-password"
    str_user = f"keyspace-{uuid.uuid4().hex[:8]}"
    res_user = subprocess.run(
        [str(sp_server.server_bin()), "bootstrap-user", str_user,
         "--display-name", str_user, "--project", str_project_id, "--write"],
        env={**os.environ, "STORAGE_ROOT": str(path_root)},
        input=str_password + "\n", capture_output=True, text=True, timeout=120)
    assert res_user.returncode == 0, res_user.stderr

    # ④ 启动新版本：启动迁移在 Raft 恢复之后自动执行。
    proc, str_endpoint = sp_server.launch_server(path_root, str_log_tag="sp-keyspace")
    try:
        # Web 会话项目名正常（读取路径切到新键后仍读得到）。
        res_login = requests.post(
            f"{str_endpoint}/v1/auth/login", timeout=30,
            json={"username": str_user, "password": str_password, "client": "program"})
        assert res_login.status_code == 200, res_login.text
        js_projects = res_login.json()["projects"]
        assert js_projects and js_projects[0]["project_id"] == str_project_id, js_projects
        assert js_projects[0]["name"] == str_name, js_projects

        # 3.2 回归的迁移后等价：项目 ID 当 package_id 创建版本仍 404，
        # 且项目记录一字未改（读取路径已不读 project_id 键）。
        map_headers = {"Authorization": f"Bearer {str_token}", "X-Project-ID": str_project_id}
        res_version = requests.post(
            f"{str_endpoint}/v1/packages/{str_project_id}/versions", timeout=30,
            headers={**map_headers, "Idempotency-Key": "keyspace-v1"},
            json={"expected_parent_version": 0})
        assert res_version.status_code == 404, res_version.text
    finally:
        sp_server.terminate(proc)

    # ⑤ 停机后核对：启动迁移已完成——旧键项目记录清零、project/ 族计数为 1。
    js_after = _inspect(path_root)
    assert js_after["legacy_project_records"] == 0, js_after
    assert js_after["meta_keys"]["project"]["keys"] == 1, js_after
    # list-projects 迁移后仍一致（现在走新键）。
    res_after = _run(path_root, ["bootstrap-list-projects"])
    assert res_after.stdout.strip() == f"{str_project_id} {str_name}", res_after.stdout

    # ⑥ 显式迁移再次执行：幂等零写入（0 条待迁移）。
    res_again = _run(path_root, ["migrate-state"])
    assert res_again.returncode == 0, res_again.stderr
    assert "migrated: 0" in res_again.stdout, res_again.stdout


def test_migrate_state_offline_moves_keys_once(tmp_path):
    """离线 `migrate-state` 真正搬迁：新键写入、旧键删除，第二遍幂等零写入。"""
    path_root = tmp_path / "keyspace-offline"
    path_root.mkdir()
    str_project_id = uuid.uuid4().hex
    str_name = "离线迁移项目"
    _seed_legacy_project(path_root, str_project_id, str_name)
    assert _inspect(path_root)["legacy_project_records"] == 1

    res = _run(path_root, ["migrate-state"])
    assert res.returncode == 0, res.stderr
    assert f"migrate: {str_project_id}" in res.stdout, res.stdout
    assert "migrated: 1" in res.stdout, res.stdout

    js_after = _inspect(path_root)
    assert js_after["legacy_project_records"] == 0, js_after
    assert js_after["meta_keys"]["project"]["keys"] == 1, js_after

    # 第二遍：旧键已不存在，扫描为空、零写入。
    res2 = _run(path_root, ["migrate-state"])
    assert res2.returncode == 0, res2.stderr
    assert "migrated: 0" in res2.stdout, res2.stdout
