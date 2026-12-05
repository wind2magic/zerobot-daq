"""服务端二进制路径解析语义（唯一入口 `python/tests/sp_server.py`）。

四个 pytest/脚本入口共用同一条优先级：`SP_TEST_SERVER_BIN`（显式）→ 调用方给的
默认路径 → `<仓库>/build/storage-server`。本用例把"有/无/无效二进制"的世界用
`monkeypatch` + `tmp_path` 造出来（默认路径被指向临时目录，不碰真实构建产物），
断言四种情形的**区分**：

1. 默认路径可用 → 三个 helper 都返回它；
2. `SP_TEST_SERVER_BIN` 有效 → 显式优先，且不被默认路径影响；
3. `SP_TEST_SERVER_BIN` 无效 → `RuntimeError`（pytest）/ `SystemExit(2)`（脚本），
   **绝不退化成 skip**，也不悄悄回退到默认值；
4. `SP_REQUIRE_SERVER_BIN` 为真值而二进制缺失 → 同样是硬错误（CI 不得静默跳过）；
   仅"两者都没设置且缺失"这一种情形允许 skip（本地开发便利）。
"""

from __future__ import annotations

import pytest

import sp_server


def _write_fake_bin(path_bin):
    """写一个可执行的空脚本冒充服务端二进制（只用于路径解析，不会被启动）。"""
    path_bin.write_text("#!/bin/sh\nexit 0\n", encoding="utf-8")
    path_bin.chmod(0o755)
    return path_bin


@pytest.fixture(autouse=True)
def _isolate_from_repo_build(monkeypatch, tmp_path):
    """隔离两个开关与"默认路径"，让每个用例只面对自己构造的世界。"""
    monkeypatch.delenv("SP_TEST_SERVER_BIN", raising=False)
    monkeypatch.delenv("SP_REQUIRE_SERVER_BIN", raising=False)
    monkeypatch.setattr(sp_server, "k_default_server_bin",
                        tmp_path / "no-such-build" / "storage-server")


def test_default_path_is_used_when_no_explicit_config(monkeypatch, tmp_path):
    """没有显式配置时（且默认路径可用）：三个 helper 都返回默认路径。"""
    path_bin = _write_fake_bin(tmp_path / "storage-server")
    monkeypatch.setattr(sp_server, "k_default_server_bin", path_bin)
    assert sp_server.server_bin() == path_bin
    assert sp_server.server_bin_or_skip() == path_bin
    assert sp_server.require_server_bin_for_script() == path_bin


def test_path_default_argument_used_when_env_absent(tmp_path):
    """未设置环境变量时，调用方给的 path_default 参与解析（现有调用方语义）。"""
    path_dir = tmp_path / "custom-build"
    path_dir.mkdir()
    path_bin = _write_fake_bin(path_dir / "storage-server")
    assert sp_server.server_bin(path_default=path_bin) == path_bin


def test_explicit_env_wins_over_defaults(monkeypatch, tmp_path):
    """显式配置优先于 path_default 与仓库默认值。"""
    path_explicit = _write_fake_bin(tmp_path / "grpc-server")
    path_other = _write_fake_bin(tmp_path / "fp-server")
    monkeypatch.setenv("SP_TEST_SERVER_BIN", str(path_explicit))
    assert sp_server.server_bin(path_default=path_other) == path_explicit
    assert sp_server.server_bin_or_skip() == path_explicit
    assert sp_server.require_server_bin_for_script() == path_explicit


def test_env_key_is_configurable(monkeypatch, tmp_path):
    """保留 str_env_key 参数：换环境变量名仍然按同一语义解析。"""
    path_bin = _write_fake_bin(tmp_path / "alt-server")
    monkeypatch.setenv("SP_TEST_SERVER_BIN_ALT", str(path_bin))
    assert sp_server.server_bin(str_env_key="SP_TEST_SERVER_BIN_ALT") == path_bin


def test_explicit_missing_path_is_runtime_error_not_skip(monkeypatch, tmp_path):
    """显式配置无效必须报错：即使默认路径可用也不许回退、不许 skip。"""
    monkeypatch.setattr(sp_server, "k_default_server_bin",
                        _write_fake_bin(tmp_path / "storage-server"))
    path_bad = tmp_path / "missing-server"
    monkeypatch.setenv("SP_TEST_SERVER_BIN", str(path_bad))

    with pytest.raises(RuntimeError) as exc_info:
        sp_server.server_bin()
    str_msg = str(exc_info.value)
    assert "SP_TEST_SERVER_BIN" in str_msg
    assert str(path_bad) in str_msg, "错误消息必须给出实际路径"
    assert "cmake --build build" in str_msg or "取消" in str_msg, "错误消息必须给出修复方式"

    with pytest.raises(RuntimeError):
        sp_server.server_bin_or_skip()

    with pytest.raises(SystemExit) as exc_exit:
        sp_server.require_server_bin_for_script()
    assert exc_exit.value.code == 2


def test_explicit_non_executable_file_is_runtime_error(monkeypatch, tmp_path):
    """显式配置指向存在但不可执行的文件同样是硬错误。"""
    path_bin = tmp_path / "not-executable"
    path_bin.write_text("not a program\n", encoding="utf-8")
    path_bin.chmod(0o644)
    monkeypatch.setenv("SP_TEST_SERVER_BIN", str(path_bin))
    with pytest.raises(RuntimeError):
        sp_server.server_bin()


@pytest.mark.parametrize("str_value", ["1", "true", "TRUE", "yes", "on", " On "])
def test_require_env_makes_missing_binary_a_hard_error(monkeypatch, str_value):
    """SP_REQUIRE_SERVER_BIN 为真值而缺失：pytest 侧 RuntimeError、脚本侧 exit 2。"""
    monkeypatch.setenv("SP_REQUIRE_SERVER_BIN", str_value)
    with pytest.raises(RuntimeError) as exc_info:
        sp_server.server_bin_or_skip()
    assert "SP_REQUIRE_SERVER_BIN" in str(exc_info.value)

    with pytest.raises(SystemExit) as exc_exit:
        sp_server.require_server_bin_for_script()
    assert exc_exit.value.code == 2


@pytest.mark.parametrize("str_value", ["", "0", "false", "no", "off", "maybe"])
def test_falsey_require_env_still_allows_skip(monkeypatch, str_value):
    """非真值不改变"缺失即跳过"的本地行为（避免把 0/off 误当开关打开）。"""
    monkeypatch.setenv("SP_REQUIRE_SERVER_BIN", str_value)
    with pytest.raises(pytest.skip.Exception):
        sp_server.server_bin_or_skip()


def test_missing_binary_skips_only_when_nothing_is_configured():
    """唯一允许 skip 的情形：既没有显式配置，也没有 SP_REQUIRE_SERVER_BIN。"""
    with pytest.raises(pytest.skip.Exception) as exc_info:
        sp_server.server_bin_or_skip()
    assert "build/storage-server" in str(exc_info.value)


def test_server_bin_missing_default_raises_file_not_found():
    """server_bin 对"默认路径缺失"保持 FileNotFoundError（原调用方语义）。"""
    with pytest.raises(FileNotFoundError):
        sp_server.server_bin()


def test_script_helper_missing_binary_exits_zero_with_skip(capsys):
    """脚本缺二进制：打印 SKIP 并以 0 退出（保持本地未编译即可跑脚本的行为）。"""
    with pytest.raises(SystemExit) as exc_exit:
        sp_server.require_server_bin_for_script()
    assert exc_exit.value.code == 0
    str_out = capsys.readouterr().out
    assert "SKIP 缺少" in str_out
    assert "SP_TEST_SERVER_BIN" in str_out, "跳过提示必须说明如何指定其它二进制"
