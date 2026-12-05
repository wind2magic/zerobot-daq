"""`bootstrap-token` 的非命令行输入通道（store-design §2.1 已知差异）。

显式令牌经 `SP_BOOTSTRAP_TOKEN` 环境变量或 `--token-stdin` 传入；`--token <t>` 已废弃，
必须以退出码 2 硬失败（明文会进 shell history、/proc/<pid>/cmdline 与审计日志）。
"""

from __future__ import annotations

import os
import subprocess
from pathlib import Path

from tests import sp_server


# 模块级 gate：缺二进制时跳过；SP_TEST_SERVER_BIN 配错或 SP_REQUIRE_SERVER_BIN=1
#   时为硬错误（语义见 sp_server.server_bin_or_skip）。
sp_server.server_bin_or_skip()


def _run(path_root: Path, v_args: list, map_env: dict | None = None, str_stdin: str = ""):
    return subprocess.run(
        [str(sp_server.server_bin()), *v_args],
        env={**os.environ, "STORAGE_ROOT": str(path_root), **(map_env or {})},
        input=str_stdin, capture_output=True, text=True, timeout=120)


def test_bootstrap_token_accepts_env_and_stdin(tmp_path):
    path_root = tmp_path / "btok"
    path_root.mkdir()
    str_project = sp_server.create_project("btok", path_root)
    str_token = "b" * 64

    # 环境变量通道（不落命令行）
    res_env = _run(path_root, ["bootstrap-token", str_project, "--write"],
                   {"SP_BOOTSTRAP_TOKEN": str_token})
    assert res_env.returncode == 0, res_env.stderr
    assert f"token: {str_token}" in res_env.stdout, res_env.stdout

    # stdin 通道（--token-stdin）
    res_stdin = _run(path_root, ["bootstrap-token", str_project, "--write", "--token-stdin"],
                     None, str_token + "\n")
    assert res_stdin.returncode == 0, res_stdin.stderr
    assert f"token: {str_token}" in res_stdin.stdout, res_stdin.stdout

    # --token 已废弃：明文会进 shell history、/proc 与审计日志，必须硬失败。
    res_argv = _run(path_root, ["bootstrap-token", str_project, "--token", str_token])
    assert res_argv.returncode == 2, res_argv.stderr
    assert "--token" in res_argv.stderr and "废弃" in res_argv.stderr, res_argv.stderr
    assert str_token not in res_argv.stdout, res_argv.stdout
