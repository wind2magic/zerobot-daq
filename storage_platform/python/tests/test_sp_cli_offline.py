"""`sp_cli.offline` 的统一离线/Worker 分派回归。

覆盖点：

1. 旧 sp-admin 的 48 个叶子命令与统一入口白名单逐项一致；除 token issue 的
   安全包装外逐条原样转发（不重写参数、不吸走退出码）。
2. 原生命令只开放固定名称与精确参数；`inspect-state` 的退出码 2 原样透传，
   stdout/stderr 不被改写；`repair-snapshot` 默认 dry-run。
3. `bootstrap-admin` 的密码只经受保护文件 / stdin / getpass，绝不出现在 argv。
4. `sp worker conversion|ai` 只延迟分派到既有原生入口，不另造路由。
5. 真实后端（可用时）验证实例锁下的退出码 2 与 `migrate-state --dry-run`。

真实后端只经仓库统一的 `sp_server.server_bin_or_skip()` 解析（`SP_TEST_SERVER_BIN`
优先，`SP_REQUIRE_SERVER_BIN=1` 时缺失即硬错误）；第三方库目录由调用者显式提供，
测试不硬编码任何本机路径。
"""

from __future__ import annotations

import argparse
import fcntl
import io
import json
import os
import stat
import subprocess
import sys
from pathlib import Path

import pytest

import sp_server  # conftest 已把 python/tests 放入 sys.path

k_repo_root = Path(__file__).resolve().parents[2]
k_python_root = k_repo_root / "python"
k_worker_root = k_repo_root / "worker"
for path_root in (k_python_root, k_worker_root):
    if str(path_root) not in sys.path:
        sys.path.insert(0, str(path_root))

from sp_admin.cli import build_parser  # noqa: E402
from sp_admin import cli as sp_admin_cli  # noqa: E402
from sp_admin import projects as sp_admin_projects  # noqa: E402
from sp_admin.common import AdminError  # noqa: E402
from sp_cli import offline  # noqa: E402


def _leaf_paths(parser: argparse.ArgumentParser):
    """枚举 argparse 解析器里的叶子子命令路径。"""

    v_sub_actions = [action for action in parser._actions
                     if isinstance(action, argparse._SubParsersAction)]
    if not v_sub_actions:
        yield ()
        return
    for action in v_sub_actions:
        for str_name, child in action.choices.items():
            for v_leaf in _leaf_paths(child):
                yield (str_name,) + v_leaf


def _expected_legacy_leaves():
    """由当前 sp-admin 解析器推导叶子集合（测试只验证实际解析行为）。"""

    return {tuple(v_path) for v_path in _leaf_paths(build_parser())}


def test_legacy_allowlist_matches_sp_admin_parser():
    """统一入口从同一个解析器推导叶子，并覆盖录制事实和线上分析。"""

    v_actual = _expected_legacy_leaves()
    assert {tuple(v_path) for v_path in offline._legacy_leaf_paths()} == v_actual
    assert {("feedback", "recorder-facts"), ("feedback", "aggregate")} <= v_actual


def test_run_offline_forwards_every_legacy_leaf_exactly(monkeypatch):
    """除 token issue 的安全包装外，每个旧叶子命令都逐条原样转发。"""

    v_calls = []

    def _fake_main(v_argv):
        v_calls.append(list(v_argv))
        return 7

    monkeypatch.setattr(offline.sp_admin_cli, "main", _fake_main)
    v_expected = sorted(_expected_legacy_leaves())
    v_blocked = {("token", "issue"), ("collection", "publish-capture"),
                 ("feedback", "receive")}
    v_forwarded = [v_leaf for v_leaf in v_expected
                   if tuple(v_leaf) not in v_blocked]
    for v_leaf in v_forwarded:
        v_tail = ["--sentinel", v_leaf[-1]]
        assert offline.run_offline(list(v_leaf) + v_tail) == 7
    assert v_calls == [list(v_leaf) + ["--sentinel", v_leaf[-1]]
                       for v_leaf in v_forwarded]


def test_run_offline_keeps_leading_global_log_level(monkeypatch):
    """`--log-level` 在命令前也应原样交给 sp-admin。"""

    v_calls = []
    monkeypatch.setattr(offline.sp_admin_cli, "main",
                        lambda v_argv: v_calls.append(list(v_argv)) or 9)
    assert offline.run_offline(["--log-level", "debug", "project", "list"]) == 9
    assert v_calls == [["--log-level", "debug", "project", "list"]]


@pytest.mark.parametrize("v_argv,str_redirect", [
    (["collection", "publish-capture", "--input", "x", "--state-dir", "y"],
     "sp collection publish-capture"),
    (["feedback", "receive", "--input", "x", "--state-dir", "y"],
     "sp feedback receive"),
])
def test_offline_denies_online_aliases(
        v_argv, str_redirect, monkeypatch, capsys):
    """三个在线便利别名不得经 sp offline 绕过硬化后的在线客户端。"""

    v_calls = []
    monkeypatch.setattr(offline.sp_admin_cli, "main",
                        lambda args: v_calls.append(list(args)) or 0)
    assert offline.run_offline(v_argv) == 2
    assert v_calls == []
    str_err = capsys.readouterr().err
    assert str_redirect in str_err
    assert "已停用" in str_err


@pytest.mark.parametrize("str_apply", [
    "--apply", "--ap", "--app", "--appl", "--a", "--apply=true",
])
def test_offline_denies_migrate_pins_apply_abbreviations(
        str_apply, monkeypatch, capsys):
    """argparse 长选项缩写也不能绕过在线 apply 门禁。"""

    v_calls = []
    monkeypatch.setattr(offline.sp_admin_cli, "main",
                        lambda args: v_calls.append(list(args)) or 0)
    assert offline.run_offline([
        "feedback", "migrate-pins", "--state-dir", "/tmp/state", str_apply,
    ]) == 2
    assert v_calls == []
    str_err = capsys.readouterr().err
    assert "sp feedback migrate-pins --apply" in str_err
    assert "dry-run" in str_err


def test_offline_allows_migrate_pins_dry_run(monkeypatch):
    """不带 apply 的旧 dry-run 保留转发。"""

    v_calls = []
    monkeypatch.setattr(offline.sp_admin_cli, "main",
                        lambda args: v_calls.append(list(args)) or 7)
    assert offline.run_offline([
        "feedback", "migrate-pins", "--state-dir", "/tmp/state", "--json",
    ]) == 7
    assert v_calls == [[
        "feedback", "migrate-pins", "--state-dir", "/tmp/state", "--json",
    ]]


def test_sp_admin_migrate_pins_apply_behavior_is_independent(
        monkeypatch, capsys):
    """直接 sp-admin 仍保留完整 --apply 行为，不受 unified 门禁影响。"""

    import sp_admin.feedback as sp_admin_feedback

    v_called = []

    def _fake_handler(args):
        v_called.append(bool(args.apply))
        print("legacy migrate-pins apply")
        return 0

    monkeypatch.setattr(sp_admin_feedback, "cmd_feedback_migrate_pins", _fake_handler)
    assert sp_admin_cli.main(["feedback", "migrate-pins", "--apply"]) == 0
    assert v_called == [True]
    assert "legacy migrate-pins apply" in capsys.readouterr().out


@pytest.mark.parametrize("v_argv", [
    ["inspect-admin-queue", "anything"],
    ["ack-admin-queue-failure", "anything"],
    ["bootstrap-user", "anything"],
    ["snapshot"],
    ["native", "anything"],
    ["project", "not-a-real-leaf"],
    ["feedback", "not-a-real-leaf"],
])
def test_run_offline_rejects_commands_outside_derived_allowlist(
        v_argv, monkeypatch, capsys):
    """不允许原生未知命令、任意透传口或解析器未登记的叶子进入。"""

    v_calls = []
    monkeypatch.setattr(offline.sp_admin_cli, "main",
                        lambda args: v_calls.append(list(args)) or 0)
    assert offline.run_offline(v_argv) == 2
    assert v_calls == []
    str_err = capsys.readouterr().err
    assert "未知命令" in str_err
    assert "不会把任意参数传给 storage-server" in str_err


def test_offline_help_documents_mixed_online_requirements(capsys):
    assert offline.run_offline(["--help"]) == 0
    str_out = capsys.readouterr().out
    assert "publish-capture" in str_out
    assert "在线" in str_out
    assert "feedback migrate-pins" in str_out
    assert "repair-snapshot [--apply|--confirm]" in str_out
    assert "密码也可从 stdin 或 TTY getpass 读取" in str_out
    assert "不会自行启动 storage-server" in str_out
    assert f"共 {len(_expected_legacy_leaves())} 个" in str_out
    assert "sp collection publish-capture" in str_out
    assert "sp feedback receive" in str_out
    assert "sp feedback migrate-pins --apply" in str_out

    assert offline.run_offline([]) == 2
    assert "用法: sp offline" in capsys.readouterr().err


@pytest.fixture()
def native_harness(monkeypatch, tmp_path):
    """隔离原生命令的二进制/环境解析，并记录子进程参数。"""

    path_bin = tmp_path / "storage-server"
    path_root = tmp_path / "root"
    v_calls = []

    def _fake_run(v_argv, env=None, input=None, capture_output=None,
                  text=None, check=None):
        v_calls.append({"argv": list(v_argv), "env": env, "input": input})
        return subprocess.CompletedProcess(list(v_argv), 0, "", "")

    monkeypatch.setattr(offline.subprocess, "run", _fake_run)
    monkeypatch.setattr(offline.sp_admin_engine, "resolve_server_bin",
                        lambda opt_bin: path_bin)
    monkeypatch.setattr(offline.sp_admin_engine, "resolve_storage_root",
                        lambda opt_root: path_root)
    monkeypatch.setattr(offline.sp_admin_engine, "_bootstrap_env",
                        lambda str_root: {"STORAGE_ROOT": str_root})
    return {"calls": v_calls, "bin": path_bin, "root": path_root}


def test_native_exit_two_payload_is_forwarded_verbatim(
        native_harness, monkeypatch, capsys):
    """inspect-state 的退出码 2 是“完成但异常”，不能变成异常/成功。"""

    def _fake_run(v_argv, env=None, input=None, capture_output=None,
                  text=None, check=None):
        native_harness["calls"].append({"argv": list(v_argv), "env": env,
                                        "input": input})
        return subprocess.CompletedProcess(
            list(v_argv), 2,
            'meta_state: {"status":"abnormal"}\noverall: {"exit_code":2}\n',
            "检测未完成（节点应处于停机状态）: 现场异常\n")

    monkeypatch.setattr(offline.subprocess, "run", _fake_run)
    assert offline.run_offline(["inspect-state"]) == 2
    map_captured = capsys.readouterr()
    assert 'meta_state: {"status":"abnormal"}' in map_captured.out
    assert "检测未完成" in map_captured.err
    assert native_harness["calls"][-1]["argv"] == [
        str(native_harness["bin"]), "inspect-state"]


def test_native_flags_are_exact_and_repair_defaults_to_dry_run(native_harness):
    assert offline.run_offline(["repair-snapshot"]) == 0
    assert offline.run_offline(["repair-snapshot", "--apply"]) == 0
    assert offline.run_offline(["repair-snapshot", "--confirm"]) == 0
    assert offline.run_offline(["migrate-state", "--dry-run"]) == 0
    assert offline.run_offline(["audit-manifests"]) == 0
    assert offline.run_offline(["rebuild-snapshot"]) == 0

    v_argv = [call["argv"][1:] for call in native_harness["calls"]]
    assert v_argv == [
        ["repair-snapshot"],
        ["repair-snapshot", "--apply"],
        ["repair-snapshot", "--confirm"],
        ["migrate-state", "--dry-run"],
        ["audit-manifests"],
        ["rebuild-snapshot"],
    ]

    n_calls = len(native_harness["calls"])
    # 精确参数：未声明的危险/扩展参数一律拒绝，且不执行子进程。
    assert offline.run_offline(["repair-snapshot", "--force"]) == 2
    assert offline.run_offline(["audit-manifests", "--json"]) == 2
    assert offline.run_offline(["inspect-state", "--storage-root", "/tmp/x",
                                "extra"]) == 2
    assert len(native_harness["calls"]) == n_calls


def _write_password_file(path_file: Path, str_password: str, n_mode: int = 0o600) -> None:
    path_file.write_text(str_password + "\n", encoding="utf-8")
    os.chmod(path_file, n_mode)


def test_bootstrap_admin_password_file_never_in_argv(native_harness, tmp_path):
    path_password = tmp_path / "admin.pwd"
    _write_password_file(path_password, "s3cret-value")
    assert offline.run_offline([
        "bootstrap-admin",
        "--project", "A" * 32,
        "--write",
        "--display-name", "Ops Admin",
        "--id", "D" * 32,
        "--password-file", str(path_password),
    ]) == 0

    call = native_harness["calls"][-1]
    assert call["input"] == "s3cret-value\n"
    assert "s3cret-value" not in " ".join(call["argv"])
    assert call["argv"] == [
        str(native_harness["bin"]),
        "bootstrap-user", "bootstrap-admin",
        "--project", "a" * 32, "--write",
        "--display-name", "Ops Admin",
        "--id", "d" * 32,
        "--admin",
    ]


def test_bootstrap_admin_reads_password_from_stdin(native_harness, monkeypatch):
    monkeypatch.setattr(offline.sys, "stdin", io.StringIO("from-stdin\n"))
    assert offline.run_offline([
        "bootstrap-admin", "--project", "b" * 32, "--username", "admin",
    ]) == 0
    call = native_harness["calls"][-1]
    assert call["input"] == "from-stdin\n"
    assert call["argv"][2] == "admin"
    assert call["argv"][-1] == "--admin"


def test_bootstrap_admin_json_passes_native_json(native_harness, tmp_path):
    """--json 原样交给 native，让脚本拿到 QUEUED/targets 回执。"""

    path_password = tmp_path / "admin.pwd"
    _write_password_file(path_password, "s3cret-value")
    assert offline.run_offline([
        "bootstrap-admin", "--project", "e" * 32, "--json",
        "--password-file", str(path_password),
    ]) == 0
    assert "--json" in native_harness["calls"][-1]["argv"]


def test_bootstrap_admin_preserves_native_exit_semantics(
        native_harness, tmp_path, monkeypatch, capsys):
    """native 的失败码/输出原样回传，不折叠成成功。"""

    path_password = tmp_path / "admin.pwd"
    _write_password_file(path_password, "s3cret-value")

    def _fake_run(v_argv, env=None, input=None, capture_output=None,
                  text=None, check=None):
        return subprocess.CompletedProcess(
            list(v_argv), 1, "", "创建用户失败: 用户名已存在\n")

    monkeypatch.setattr(offline.subprocess, "run", _fake_run)
    assert offline.run_offline([
        "bootstrap-admin", "--project", "f" * 32,
        "--password-file", str(path_password),
    ]) == 1
    assert "创建用户失败" in capsys.readouterr().err


def test_bootstrap_admin_rejects_insecure_password_file(
        native_harness, tmp_path, capsys):
    path_password = tmp_path / "admin.pwd"
    _write_password_file(path_password, "s3cret-value", 0o644)
    assert offline.run_offline([
        "bootstrap-admin", "--project", "c" * 32,
        "--password-file", str(path_password),
    ]) == 2
    assert native_harness["calls"] == []
    str_err = capsys.readouterr().err
    assert "密码文件不可用" in str_err
    assert "0600" in str_err or "permissions" in str_err


def test_bootstrap_admin_rejects_password_on_argv(native_harness, capsys):
    """即使操作者误把密码放上命令行，也不得转发或回显该值。"""

    assert offline.run_offline([
        "bootstrap-admin", "--project", "d" * 32,
        "--password", "leaked-on-argv",
    ]) == 2
    assert native_harness["calls"] == []
    str_err = capsys.readouterr().err
    assert "invalid arguments" in str_err
    assert "leaked-on-argv" not in str_err


def _fake_token_receipt(monkeypatch, js_result, map_fields=None, str_stderr=""):
    """替换旧 token handler 依赖的“直接 receipt”入口，避免真实签发。"""

    monkeypatch.setattr(sp_admin_projects, "_require_project",
                        lambda args, str_project: str(str_project).strip().lower())
    monkeypatch.setattr(
        sp_admin_projects, "_parse_queued_result",
        lambda args, v_argv, opt_stdin=None: (
            js_result, dict(map_fields or {}), str_stderr))


def test_token_issue_secret_output_json_is_private(monkeypatch, tmp_path, capsys):
    """--secret-output 预留 0600；结构化回执去掉 token，只留 QUEUED 元数据。"""

    str_token = "a" * 64
    js_receipt = {
        "status": "QUEUED",
        "admin_op_id": "b" * 64,
        "queue_seq": 3,
        "commands": [{"admin_op_id": "b" * 64, "queue_seq": 3,
                      "action": "bootstrap-token"}],
        "targets": {"project_id": "a" * 32, "can_write": False},
        "token": str_token,
        "warning": f"engine echoed {str_token}",
    }
    _fake_token_receipt(monkeypatch, js_receipt)
    path_secret = tmp_path / "token.txt"
    assert offline.run_offline([
        "token", "issue", "--project", "a" * 32, "--json",
        "--secret-output", str(path_secret),
    ]) == 0

    assert path_secret.read_text(encoding="utf-8") == str_token + "\n"
    assert stat.S_IMODE(path_secret.stat().st_mode) == 0o600
    str_out = capsys.readouterr().out
    assert str_token not in str_out
    js_out = json.loads(str_out)
    assert js_out["status"] == "QUEUED"
    assert js_out["digest"]
    assert js_out["token_file"] == str(path_secret)
    assert "token" not in js_out
    assert "<redacted>" in js_out["warning"]


def test_token_issue_secret_output_legacy_receipt(monkeypatch, tmp_path, capsys):
    """旧二进制无结构化回执时显式保留 UNCONFIRMED 路径，token 只进文件。"""

    str_token = "c" * 64
    _fake_token_receipt(monkeypatch, None, {"token": str_token})
    path_secret = tmp_path / "token.txt"
    assert offline.run_offline([
        "token", "issue", "--project", "a" * 32,
        f"--secret-output={path_secret}",
    ]) == 0
    assert path_secret.read_text(encoding="utf-8") == str_token + "\n"
    str_out = capsys.readouterr().out
    assert str_token not in str_out
    assert "无法确认生效状态" in str_out
    assert "token_file:" in str_out


def test_token_issue_secret_output_missing_token_aborts(
        monkeypatch, tmp_path, capsys):
    """引擎没给合法 token 时不能留下空 secret 文件。"""

    _fake_token_receipt(monkeypatch, None, {})
    path_secret = tmp_path / "token.txt"
    assert offline.run_offline([
        "token", "issue", "--project", "a" * 32,
        "--secret-output", str(path_secret),
    ]) == 2
    assert not path_secret.exists()
    assert "未返回合法令牌" in capsys.readouterr().err


def test_token_issue_failure_suppresses_raw_stdout_token(
        monkeypatch, tmp_path, capsys):
    """旧 AdminError 常把原生 stdout 拼进异常文本；新 adapter 只给固定文案。"""

    str_token = "e" * 64
    monkeypatch.setattr(sp_admin_projects, "_require_project",
                        lambda args, str_project: str_project)

    def _boom(args, v_argv, opt_stdin=None):
        raise AdminError(f"引擎引导失败（bootstrap-token）：token: {str_token}")

    monkeypatch.setattr(sp_admin_projects, "_parse_queued_result", _boom)
    path_secret = tmp_path / "token.txt"
    assert offline.run_offline([
        "token", "issue", "--project", "a" * 32,
        "--secret-output", str(path_secret),
    ]) == 2
    assert not path_secret.exists()
    map_captured = capsys.readouterr()
    str_output = map_captured.out + map_captured.err
    assert str_token not in str_output
    assert "错误详情已抑制" in map_captured.err
    assert "引擎引导失败" not in str_output


def test_token_issue_parser_error_does_not_echo_secret(
        monkeypatch, tmp_path, capsys):
    """argparse 拒绝误传的 --token 时也不回显其值。"""

    str_secret = "SENTINEL-TOKEN-DO-NOT-ECHO"
    path_secret = tmp_path / "token.txt"
    assert offline.run_offline([
        "token", "issue", "--project", "a" * 32,
        "--secret-output", str(path_secret),
        "--token", str_secret,
    ]) == 2
    assert not path_secret.exists()
    str_err = capsys.readouterr().err
    assert str_secret not in str_err
    assert "invalid arguments" in str_err


def test_token_issue_commit_collision_preserves_private_stage(
        monkeypatch, tmp_path, capsys):
    """目标在签发期间被他人创建：不覆盖、不删私有 staged 令牌。"""

    str_token = "1" * 64
    path_secret = tmp_path / "token.txt"
    monkeypatch.setattr(sp_admin_projects, "_require_project",
                        lambda args, str_project: str_project)

    def _issue(args, v_argv, opt_stdin=None):
        # 模拟另一个进程在预留之后、发布之前占用了目标名。
        path_secret.write_text("intruder\n", encoding="utf-8")
        return ({"status": "QUEUED", "token": str_token}, {}, "")

    monkeypatch.setattr(sp_admin_projects, "_parse_queued_result", _issue)
    assert offline.run_offline([
        "token", "issue", "--project", "a" * 32,
        "--secret-output", str(path_secret),
    ]) == 1
    assert path_secret.read_text(encoding="utf-8") == "intruder\n"
    v_stages = list(tmp_path.glob(".token.txt.*.tmp"))
    assert len(v_stages) == 1
    assert v_stages[0].read_text(encoding="utf-8") == str_token + "\n"
    assert stat.S_IMODE(v_stages[0].stat().st_mode) == 0o600
    str_err = capsys.readouterr().err
    assert str_token not in str_err
    assert "保留在" in str_err


def test_token_issue_sanitizes_engine_stderr(monkeypatch, tmp_path, capsys):
    """成功回执里的引擎 stderr 也要先脱敏再输出。"""

    str_token = "f" * 64
    _fake_token_receipt(monkeypatch, {"status": "QUEUED", "token": str_token},
                        str_stderr=f"engine echoed token {str_token}")
    path_secret = tmp_path / "token.txt"
    assert offline.run_offline([
        "token", "issue", "--project", "a" * 32,
        "--secret-output", str(path_secret),
    ]) == 0
    map_captured = capsys.readouterr()
    assert str_token not in map_captured.out + map_captured.err
    assert "<redacted>" in map_captured.out


def test_token_issue_secret_output_reserves_before_issuing(
        monkeypatch, tmp_path, capsys):
    """目标已存在时必须在签发前失败，避免令牌被打印后无处保存。"""

    v_called = []
    monkeypatch.setattr(sp_admin_projects, "_require_project",
                        lambda args, str_project: v_called.append("project") or str_project)
    monkeypatch.setattr(
        sp_admin_projects, "_parse_queued_result",
        lambda args, v_argv, opt_stdin=None: v_called.append("issue") or (None, {}, ""))
    path_secret = tmp_path / "token.txt"
    path_secret.write_text("occupied\n", encoding="utf-8")
    assert offline.run_offline([
        "token", "issue", "--project", "a" * 32,
        "--secret-output", str(path_secret),
    ]) == 2
    assert v_called == []
    assert "已存在" in capsys.readouterr().err


def test_offline_token_issue_requires_secret_output(monkeypatch, capsys):
    """统一 CLI 不再把 token 明文打印到 stdout；必须显式 secret-output。"""

    v_calls = []
    monkeypatch.setattr(offline.sp_admin_cli, "main",
                        lambda v_argv: v_calls.append(list(v_argv)) or 0)
    assert offline.run_offline(["token", "issue", "--project", "a" * 32]) == 2
    assert v_calls == []
    str_err = capsys.readouterr().err
    assert "必须指定 --secret-output" in str_err
    assert "sp-admin token issue" in str_err


def test_offline_token_issue_help_lists_secret_output_without_creating(
        monkeypatch, capsys):
    """--help 必须能发现 --secret-output，且不创建/预留任何文件。"""

    def _boom(*args, **kwargs):
        raise AssertionError("help 不应创建 --secret-output")

    monkeypatch.setattr(offline, "_ExclusiveSink", _boom)
    assert offline.run_offline(["token", "issue", "--help"]) == 0
    str_out = capsys.readouterr().out
    assert "--secret-output" in str_out


def test_sp_admin_token_issue_legacy_stdout_behavior_is_independent(
        monkeypatch, capsys):
    """直接 sp-admin token issue 仍保留历史 stdout 明文契约。"""

    str_token = "d" * 64

    def _fake_handler(args):
        print(f"token: {str_token}")
        return 0

    monkeypatch.setattr(sp_admin_projects, "cmd_token_issue", _fake_handler)
    assert sp_admin_cli.main(["token", "issue", "--project", "a" * 32]) == 0
    assert str_token in capsys.readouterr().out


def test_ai_configure_key_requires_worker_package(monkeypatch, capsys):
    """未安装 Worker 时给出可操作诊断，不导入失败栈。"""

    # sys.modules 中的 None 让 Python 的 import 语句抛出 ImportError，
    # 与 worker 未安装时的可观察行为一致（不需要真的卸载依赖）。
    monkeypatch.setitem(sys.modules, "sp_worker.ai_configure_key", None)
    assert offline.run_offline(["ai-configure-key", "--key-file", "/tmp/x"]) == 2
    str_err = capsys.readouterr().err
    assert "pip install -e ./worker" in str_err
    assert "PYTHONPATH=" in str_err


def test_run_worker_dispatches_only_native_conversion_and_ai(monkeypatch, capsys):
    module_conversion = pytest.importorskip("sp_worker.__main__")
    module_ai = pytest.importorskip("sp_worker.ai_task_cli")
    v_calls = []

    monkeypatch.setattr(module_conversion, "main",
                        lambda v_argv: v_calls.append(("conversion", list(v_argv))) or 11)
    monkeypatch.setattr(module_ai, "main",
                        lambda v_argv: v_calls.append(("ai", list(v_argv))) or 12)

    assert offline.run_worker(["conversion", "--endpoint", "http://x"]) == 11
    assert offline.run_worker(["ai", "--task-id", "a" * 32]) == 12
    assert v_calls == [
        ("conversion", ["--endpoint", "http://x"]),
        ("ai", ["--task-id", "a" * 32]),
    ]

    assert offline.run_worker(["--help"]) == 0
    str_help = capsys.readouterr().out
    assert "conversion" in str_help
    assert "/v1/conversions/claim" in str_help
    assert "/v1/ai-tasks/next-qc" in str_help

    assert offline.run_worker([]) == 2
    assert offline.run_worker(["anything-else"]) == 2
    str_err = capsys.readouterr().err
    assert "未知子命令" in str_err


def test_run_worker_normalizes_native_system_exit(monkeypatch):
    module_ai = pytest.importorskip("sp_worker.ai_task_cli")

    def _exit(v_argv):
        raise SystemExit(2)

    monkeypatch.setattr(module_ai, "main", _exit)
    assert offline.run_worker(["ai", "--help"]) == 2


@pytest.fixture()
def real_server_bin(monkeypatch):
    """用仓库统一的 sp_server 解析真实后端（含 SP_REQUIRE_SERVER_BIN=1 语义）。"""

    path_bin = sp_server.server_bin_or_skip()
    monkeypatch.setenv("SP_SERVER_BIN", str(path_bin))
    # 不硬编码任何本机库目录；若调用者显式给了 LD_LIBRARY_PATH，则把它转成
    # sp_admin.engine 唯一认可的 SP_ADMIN_LD_LIBRARY_PATH（受控映射）。
    if not os.environ.get("SP_ADMIN_LD_LIBRARY_PATH"):
        str_ld_path = os.environ.get("LD_LIBRARY_PATH", "")
        if str_ld_path:
            monkeypatch.setenv("SP_ADMIN_LD_LIBRARY_PATH", str_ld_path)
    return path_bin


def test_real_audit_manifests_instance_lock_is_exit_two(
        real_server_bin, tmp_path, capsys):
    """真实实例锁：运行中执行 audit-manifests 必须原样退出 2 并报告锁原因。"""

    path_root = tmp_path / "locked-root"
    path_root.mkdir()
    path_lock = path_root / "instance.lock"
    path_lock.touch()
    with open(path_lock, "r+", encoding="utf-8") as h_lock:
        fcntl.flock(h_lock.fileno(), fcntl.LOCK_EX | fcntl.LOCK_NB)
        try:
            assert offline.run_offline([
                "audit-manifests", "--storage-root", str(path_root)]) == 2
        finally:
            fcntl.flock(h_lock.fileno(), fcntl.LOCK_UN)
    map_captured = capsys.readouterr()
    assert "instance_lock_held" in map_captured.out
    assert "停机" in map_captured.err


def test_real_inspect_state_missing_root_is_exit_one(
        real_server_bin, tmp_path, capsys):
    """只读检测不创建数据目录；缺失现场以 1 结束且不留下目录。"""

    path_root = tmp_path / "missing-root"
    assert offline.run_offline([
        "inspect-state", "--storage-root", str(path_root)]) == 1
    assert not path_root.exists()
    map_captured = capsys.readouterr()
    assert "overall:" in map_captured.out
    assert "检测未完成" in map_captured.err


def test_real_migrate_state_dry_run_on_empty_root(
        real_server_bin, tmp_path, capsys):
    """真实 migrate-state --dry-run 可运行且报告零写入计划。"""

    path_root = tmp_path / "migrate-root"
    path_root.mkdir()
    assert offline.run_offline([
        "migrate-state", "--dry-run", "--storage-root", str(path_root)]) == 0
    map_captured = capsys.readouterr()
    assert "would_migrate: 0" in map_captured.out


def test_real_bootstrap_admin_json_preserves_native_receipt(
        real_server_bin, tmp_path, capsys):
    """真实 native --json：管理员创建返回结构化 QUEUED + targets，退出 0。"""

    path_root = tmp_path / "admin-root"
    path_root.mkdir()
    env = dict(os.environ, STORAGE_ROOT=str(path_root))
    res_project = subprocess.run(
        [str(real_server_bin), "bootstrap-project", "demo", "--json"],
        env=env, capture_output=True, text=True, timeout=120)
    assert res_project.returncode == 0, res_project.stderr
    js_project = json.loads(res_project.stdout)
    str_project = js_project["targets"]["project_id"]

    path_password = tmp_path / "admin.pwd"
    _write_password_file(path_password, "admin-pass-123")
    assert offline.run_offline([
        "bootstrap-admin", "--username", "admin", "--project", str_project,
        "--write", "--json", "--password-file", str(path_password),
        "--storage-root", str(path_root),
    ]) == 0
    str_out = capsys.readouterr().out
    js_result = json.loads(str_out)
    assert js_result["status"] == "QUEUED"
    assert js_result["targets"]["admin"] is True
    assert js_result["targets"]["username"] == "admin"
    assert js_result["targets"]["user_id"]
    assert "admin-pass-123" not in str_out
