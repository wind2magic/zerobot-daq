"""`storage-server` 信息参数与未知参数的启动前处理（评审 P1）。

覆盖：
- `--version` / `--help` 在读取配置前返回，不创建数据目录、不监听端口；
- 未知参数直接按用法错误退出，绝不落入正常启动分支；
- 用显式回环端口做“占用探测”：若进程试图监听，占用会使其启动失败，从而让
  “只打印信息”的断言具备判别性，而不是只比较退出码。
"""

from __future__ import annotations

import os
import re
import socket
import subprocess
from pathlib import Path
from types import SimpleNamespace

import pytest

import sp_server


def _env_truthy(str_key: str) -> bool:
    return os.environ.get(str_key, "").strip().lower() in {"1", "true", "yes", "on"}


@pytest.fixture(scope="module")
def server_bin() -> Path:
    # 不用模块级 skip：缺二进制时把每个用例记为 skipped，而不是让整个文件“无测试”。
    # SP_REQUIRE_SERVER_BIN=1 时缺失是硬错误；显式 SP_TEST_SERVER_BIN 配错时
    # sp_server.server_bin() 自己抛 RuntimeError，也不能被这里静默跳过。
    try:
        return sp_server.server_bin()
    except FileNotFoundError as exc:
        if _env_truthy("SP_REQUIRE_SERVER_BIN"):
            raise RuntimeError(
                f"SP_REQUIRE_SERVER_BIN 已开启，{exc} 这些用例不得静默跳过") from exc
        pytest.skip(str(exc))


def _run(bin_path: Path, v_args: list[str], path_root: Path, n_port: int,
         str_port: str | None = None):
    js_env = dict(os.environ)
    js_env.update({
        "STORAGE_ROOT": str(path_root),
        "LISTEN_ADDRESS": "127.0.0.1",
        "PORT": str(n_port) if str_port is None else str_port,
    })
    return subprocess.run([str(bin_path), *v_args], cwd=str(path_root), env=js_env,
                          capture_output=True, text=True, timeout=30, check=False)


def _skip_if_unloadable(proc) -> None:
    stderr = proc.stderr or ""
    if proc.returncode == 127 or "error while loading shared libraries" in stderr:
        # 显式指定二进制或开启“必须跑”时，动态加载失败是环境配置错误，不能伪装成跳过。
        if _env_truthy("SP_REQUIRE_SERVER_BIN") or os.environ.get("SP_TEST_SERVER_BIN"):
            pytest.fail("storage-server 无法加载动态库，但二进制是显式指定/必须运行的："
                        f"returncode={proc.returncode} stderr={stderr}")
        pytest.skip("storage-server 在本环境需要 LD_LIBRARY_PATH；"
                    "请在带 RUNPATH/系统库的部署环境运行该核验")


def test_version_returns_before_config_without_writes_or_socket(server_bin, tmp_path):
    path_root = tmp_path / "root"
    path_root.mkdir()
    # 先占住回环端口：--version 若误入启动分支会绑定失败并返回 1（且会落盘）。
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        sock.listen(1)
        n_port = int(sock.getsockname()[1])
        proc = _run(server_bin, ["--version"], path_root, n_port)

    _skip_if_unloadable(proc)
    assert proc.returncode == 0, f"stdout={proc.stdout!r} stderr={proc.stderr!r}"
    assert re.fullmatch(r"storage-server \d+\.\d+\.\d+\n?", proc.stdout), proc.stdout
    assert proc.stderr == ""
    assert list(path_root.iterdir()) == [], "信息参数不得创建 raft/meta/instance.lock"


def test_help_returns_before_config_without_writes_or_socket(server_bin, tmp_path):
    path_root = tmp_path / "root"
    path_root.mkdir()
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        sock.listen(1)
        n_port = int(sock.getsockname()[1])
        proc = _run(server_bin, ["--help"], path_root, n_port)

    _skip_if_unloadable(proc)
    assert proc.returncode == 0, f"stdout={proc.stdout!r} stderr={proc.stderr!r}"
    assert "用法: storage-server" in proc.stdout
    assert "--version" in proc.stdout
    assert list(path_root.iterdir()) == []


@pytest.mark.parametrize("v_args", [["--no-such-flag"], ["nonsense"], ["--version", "extra"]])
def test_unknown_or_extra_args_are_usage_errors_before_config(server_bin, tmp_path, v_args):
    path_root = tmp_path / "root"
    path_root.mkdir()
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        sock.listen(1)
        n_port = int(sock.getsockname()[1])
        proc = _run(server_bin, v_args, path_root, n_port)

    _skip_if_unloadable(proc)
    assert proc.returncode == 2, f"stdout={proc.stdout!r} stderr={proc.stderr!r}"
    assert not list(path_root.iterdir()), "未知参数不得启动服务或创建数据目录"


@pytest.mark.parametrize(("v_args", "n_expected"), [
    (["--version"], 0),
    (["--help"], 0),
    (["--no-such-flag"], 2),
])
def test_information_and_unknown_args_precede_invalid_known_config(
        server_bin, tmp_path, v_args, n_expected):
    """PORT 非法（不是整数）时，信息/未知参数仍必须先于配置解析返回。

    正常启动会因配置错误 exit 1；若这里得到 1，说明参数仍落入服务启动分支。
    """
    path_root = tmp_path / "root"
    path_root.mkdir()
    proc = _run(server_bin, v_args, path_root, n_port=8080, str_port="not-an-integer")

    _skip_if_unloadable(proc)
    assert proc.returncode == n_expected, (
        f"args={v_args} 返回 {proc.returncode}，配置错误不得抢在参数分派之前："
        f"stdout={proc.stdout!r} stderr={proc.stderr!r}")
    assert not list(path_root.iterdir())


def test_unloadable_explicit_binary_is_not_silently_skipped(monkeypatch):
    """显式二进制/必须跑模式下，loader 失败必须 fail 而不是 skip。"""
    proc = SimpleNamespace(returncode=127, stderr="error while loading shared libraries: x")
    monkeypatch.setenv("SP_REQUIRE_SERVER_BIN", "1")
    monkeypatch.delenv("SP_TEST_SERVER_BIN", raising=False)
    with pytest.raises(pytest.fail.Exception):
        _skip_if_unloadable(proc)

    monkeypatch.delenv("SP_REQUIRE_SERVER_BIN", raising=False)
    monkeypatch.setenv("SP_TEST_SERVER_BIN", "/tmp/explicit-storage-server")
    with pytest.raises(pytest.fail.Exception):
        _skip_if_unloadable(proc)

    monkeypatch.delenv("SP_TEST_SERVER_BIN", raising=False)
    with pytest.raises(pytest.skip.Exception):
        _skip_if_unloadable(proc)
