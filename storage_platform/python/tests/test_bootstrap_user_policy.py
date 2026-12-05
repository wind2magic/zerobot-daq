"""`bootstrap-user` 的账号规范校验（§3.2/§3.3）。

规范原先只由 `sp_admin user create`（python）执行，`storage-server bootstrap-user` 仅查非空，
两条入口会漂移；现在统一由 C++（`common/textutil.h` 的 validateCreate*）执行。
"""

from __future__ import annotations

import os
import subprocess
from pathlib import Path

from tests import sp_server


# 模块级 gate：缺二进制时跳过；SP_TEST_SERVER_BIN 配错或 SP_REQUIRE_SERVER_BIN=1
#   时为硬错误（语义见 sp_server.server_bin_or_skip）。
sp_server.server_bin_or_skip()


def _bootstrap_user(path_root: Path, str_username: str, str_password: str, str_project: str):
    v_args = ["bootstrap-user", str_username, "--display-name", str_username,
              "--project", str_project, "--write"]
    return subprocess.run(
        [str(sp_server.server_bin()), *v_args],
        env=dict(os.environ, STORAGE_ROOT=str(path_root)),
        input=str_password + "\n", capture_output=True, text=True, timeout=120)


def test_bootstrap_user_enforces_username_and_password_policy(tmp_path):
    path_root = tmp_path / "policy-storage"
    path_root.mkdir()
    str_project = sp_server.create_project("policy-project", path_root)

    res_short = _bootstrap_user(path_root, "abc", "valid-password-123", str_project)
    assert res_short.returncode != 0, res_short.stdout
    assert "4–64" in (res_short.stderr + res_short.stdout), res_short.stderr

    res_space = _bootstrap_user(path_root, "bad name", "valid-password-123", str_project)
    assert res_space.returncode != 0, res_space.stdout
    assert "非法字符" in (res_space.stderr + res_space.stdout), res_space.stderr

    res_slash = _bootstrap_user(path_root, "bad/name", "valid-password-123", str_project)
    assert res_slash.returncode != 0, res_slash.stdout

    # 密码长度不再限制：短口令也必须成功。
    res_pw = _bootstrap_user(path_root, "shortpass", "x", str_project)
    assert res_pw.returncode == 0, res_pw.stderr
    assert "user_id" in res_pw.stdout, res_pw.stdout

    # 合法输入仍然成功（含允许的 . _ - @ 与空格口令）。
    str_ok_name = "good.name_1-x@y"
    res_ok = _bootstrap_user(path_root, str_ok_name, "valid password 123", str_project)
    assert res_ok.returncode == 0, res_ok.stderr
    assert "user_id" in res_ok.stdout, res_ok.stdout
