"""评审方案 §4.2（Python SDK / 运维 CLI P1）与 §6.7 相关 P2 的回归用例。

覆盖：
- 4.2.1 sp_admin 每个子命令都能被分发（含 user enable）；
- 4.2.2 grant/revoke-project 规范化并校验项目 ID、create 传规范化值；
- 4.2.3 Manifest 保留段在任意层级都被拒绝；
- 4.2.4 整包完成标记写入前比对摘要与大小；
- P2：下载流中途网络错误包装成 SpTransportError、临时文件名线程内唯一、
  resume_upload 显式 upload_id 优先于过期的本地记录。
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import subprocess
import sys
from pathlib import Path

import pytest
import requests

import sp_server
import sp_admin.cli as cli
import sp_admin.projects as projects
import sp_admin.users as users
from sp_client.errors import SpLocalChecksumError, SpLocalPathError, SpTransportError
from sp_client.manifest import build_manifest, manifest_entries
from sp_client.models import BlobRef
from sp_client.paths import check_manifest_path_set, plan_target_paths
from sp_client.state import _unique_tmp_suffix, atomic_write_json


def _random_bytes(n_size: int) -> bytes:
    return hashlib.sha256(str(n_size).encode()).digest() * (n_size // 32 + 1)


def _sha256(by_data: bytes) -> str:
    return hashlib.sha256(by_data).hexdigest()


def _make_file(tmp_path, str_name: str, by_data: bytes):
    path_file = tmp_path / str_name
    path_file.write_bytes(by_data)
    return path_file


# ---------------------------------------------------------------------------
# 4.2.1 子命令分发
# ---------------------------------------------------------------------------


def _iter_leaf_parsers(parser: argparse.ArgumentParser):
    """递归收集所有叶子子命令 parser（没有下级 subparser 的）。"""

    v_subs = [a for a in parser._actions if isinstance(a, argparse._SubParsersAction)]
    if not v_subs:
        yield parser
        return
    for v_sub in v_subs:
        for v_choice in v_sub.choices.values():
            yield from _iter_leaf_parsers(v_choice)


def test_every_subcommand_has_dispatchable_handler():
    """每个子命令的 fn 都必须能解析到处理函数（防再漏 cmd_user_enable）。"""

    v_fns = []
    for v_leaf in _iter_leaf_parsers(cli.build_parser()):
        str_fn = v_leaf._defaults.get("fn")
        assert str_fn, f"子命令 {v_leaf.prog} 未设置 fn"
        v_fns.append(str_fn)
    assert "cmd_user_enable" in v_fns  # 明确覆盖曾遗漏的那条
    for str_fn in v_fns:
        assert callable(cli.resolve_handler(str_fn)), str_fn


def test_main_dispatches_user_enable(monkeypatch, capsys):
    """user enable 经 main 正常分发到 bootstrap-enable-user（不再 KeyError）。

    改状态命令走结构化入口（B123-R07）；这里模拟"旧二进制没有结果协议"：CLI 必须输出
    "无法确认生效状态"而不是宣称已生效。
    """

    v_calls = []

    def _fake_run(v_argv, _root, _bin, opt_stdin=None):
        v_calls.append(list(v_argv))
        if v_argv[0] == "bootstrap-list-users":
            return f"{'a' * 32} alice active\n"
        return f"enabled: user_id={'a' * 32}\n"

    def _fake_run_json(v_argv, _root, _bin, opt_stdin=None):
        v_calls.append(list(v_argv))
        return None, f"enabled: user_id={'a' * 32}\n", ""

    monkeypatch.setattr(users, "run_bootstrap", _fake_run)
    monkeypatch.setattr(users, "run_bootstrap_json", _fake_run_json)
    assert cli.main(["user", "enable", "--username", "alice"]) == 0
    assert ["bootstrap-enable-user", "a" * 32] in v_calls
    str_out = capsys.readouterr().out
    assert "无法确认生效状态" in str_out
    assert "已启用" not in str_out


# ---------------------------------------------------------------------------
# 4.2.2 项目 ID 规范化与存在性校验
# ---------------------------------------------------------------------------

k_project_id = "b" * 32
k_project_id_upper = k_project_id.upper()


def _patch_engine(monkeypatch) -> list:
    v_calls = []

    def _fake_run(v_argv, _root, _bin, opt_stdin=None):
        v_calls.append(list(v_argv))
        if v_argv[0] == "bootstrap-list-users":
            return f"{'a' * 32} alice active\n"
        if v_argv[0] == "bootstrap-list-projects":
            return f"{k_project_id} demo\n"
        if v_argv[0] == "bootstrap-user":
            return f"user_id: {'a' * 32}\nusername: alice\n"
        return ""

    def _fake_run_json(v_argv, _root, _bin, opt_stdin=None):
        # 旧二进制等价路径：无结构化结果协议（CLI 因此只说"已入队/无法确认"）。
        v_calls.append(list(v_argv))
        return None, "", ""

    monkeypatch.setattr(users, "run_bootstrap", _fake_run)
    monkeypatch.setattr(projects, "run_bootstrap", _fake_run)
    monkeypatch.setattr(users, "run_bootstrap_json", _fake_run_json)
    monkeypatch.setattr(projects, "run_bootstrap_json", _fake_run_json)
    return v_calls


class _Args:
    username = "alice"
    project = k_project_id_upper
    write = False


def test_grant_project_normalizes_before_passthrough(fake_server, tmp_path, monkeypatch):
    """大写项目 ID 必须规范化后再传给引擎（否则写出的授权键匹配不上）。"""

    v_calls = _patch_engine(monkeypatch)
    assert users.cmd_user_grant_project(_Args()) == 0
    assert ["bootstrap-grant-project", "a" * 32, k_project_id] in v_calls


def test_revoke_project_normalizes_before_passthrough(fake_server, tmp_path, monkeypatch):
    v_calls = _patch_engine(monkeypatch)
    assert users.cmd_user_revoke_project(_Args()) == 0
    assert ["bootstrap-revoke-project", "a" * 32, k_project_id] in v_calls


def test_grant_project_rejects_unknown_project(monkeypatch, capsys):
    """项目不存在时拒绝，且不得调用引擎的 grant。"""

    v_calls = _patch_engine(monkeypatch)

    class _ArgsUnknown(_Args):
        project = "c" * 32

    with pytest.raises(users.AdminError):
        users.cmd_user_grant_project(_ArgsUnknown())
    assert not any(c[0] == "bootstrap-grant-project" for c in v_calls)


def test_revoke_project_rejects_unknown_project(monkeypatch):
    v_calls = _patch_engine(monkeypatch)

    class _ArgsUnknown(_Args):
        project = "c" * 32

    with pytest.raises(users.AdminError):
        users.cmd_user_revoke_project(_ArgsUnknown())
    assert not any(c[0] == "bootstrap-revoke-project" for c in v_calls)


def test_user_create_passes_normalized_projects(monkeypatch):
    """create 传规范化后的项目 ID，而不是原样（含大写/空白）透传。"""

    v_calls = _patch_engine(monkeypatch)

    class _ArgsCreate(_Args):
        project = [k_project_id_upper]
        password = "a-strong-password"
        display_name = ""
        user_id = ""

    assert users.cmd_user_create(_ArgsCreate()) == 0
    v_user = next(c for c in v_calls if c[0] == "bootstrap-user")
    n_index = v_user.index("--project")
    assert v_user[n_index + 1] == k_project_id


# ---------------------------------------------------------------------------
# 4.2.3 Manifest 保留段任意层级
# ---------------------------------------------------------------------------


@pytest.mark.parametrize(
    "str_path",
    [
        ".sp_client/x",
        "sub/.sp_client/tmp/a.partial",
        "a/b/.sp_client",
        "sub/.sp_client",
    ],
)
def test_reserved_segment_rejected_at_any_level(str_path):
    with pytest.raises(SpLocalPathError):
        check_manifest_path_set([str_path])


def test_reserved_segment_allows_similar_names():
    """只拒绝完整保留段，不误伤以它开头的普通名字。"""

    check_manifest_path_set([".sp_client_data/x", "a/.sp_clientx", "normal/file.bin"])


def test_plan_target_paths_rejects_nested_reserved_segment(tmp_path):
    with pytest.raises(SpLocalPathError):
        plan_target_paths(tmp_path, ["sub/.sp_client/tmp/a.partial"])


# ---------------------------------------------------------------------------
# 4.2.4 完成标记写入前比对
# ---------------------------------------------------------------------------


def _publish_single(fake_server, client, tmp_path, by_data: bytes):
    blob = client.upload_file(_make_file(tmp_path, "payload.bin", by_data))
    pkg = client.create_package()
    ver = client.create_version(pkg.str_package_id, 0)
    js_manifest = build_manifest(
        [{"path": "raw/payload.bin", "role": "raw", "blob_id": blob.str_blob_id}])
    res = client.set_manifest(pkg.str_package_id, ver.n_version, js_manifest)
    client.publish_version(pkg.str_package_id, ver.n_version, res.str_manifest_digest)
    info = client.get_version(pkg.str_package_id, ver.n_version)
    return pkg, ver, info, manifest_entries(info.opt_manifest or {})


def test_package_marker_rejects_tampered_content(fake_server, make_client, tmp_path):
    """目标文件内容与清单不符时不得写完成标记。"""

    client = make_client(fake_server)
    by_data = _random_bytes(80)
    pkg, ver, info, v_entries = _publish_single(fake_server, client, tmp_path, by_data)

    path_base = tmp_path / "out"
    path_base.mkdir()
    path_target = path_base / "raw" / "payload.bin"
    path_target.parent.mkdir(parents=True)
    path_target.write_bytes(b"tampered-content")  # 摘要与大小都不符
    with pytest.raises(SpLocalChecksumError):
        client._write_package_markers(
            path_base, pkg.str_package_id, ver.n_version, info, v_entries, [path_target])
    assert not (path_base / ".sp_client" / "complete.json").exists()
    assert not (path_base / ".sp_client" / "manifest.json").exists()


def test_package_marker_accepts_matching_content(fake_server, make_client, tmp_path):
    """正例：内容匹配时正常写标记（防止误报）。"""

    client = make_client(fake_server)
    by_data = _random_bytes(80)
    pkg, ver, info, v_entries = _publish_single(fake_server, client, tmp_path, by_data)

    path_base = tmp_path / "out_ok"
    path_base.mkdir()
    path_target = path_base / "raw" / "payload.bin"
    path_target.parent.mkdir(parents=True)
    path_target.write_bytes(by_data)
    path_manifest, path_marker = client._write_package_markers(
        path_base, pkg.str_package_id, ver.n_version, info, v_entries, [path_target])
    assert path_manifest.exists() and path_marker.exists()


# ---------------------------------------------------------------------------
# P2：下载流中途网络错误
# ---------------------------------------------------------------------------


class _FakeStreamResponse:
    """模拟 iter_content 中途断连的流式响应。"""

    def __init__(self, by_head: bytes, str_message: str) -> None:
        self.status_code = 200
        self.headers = {"Content-Length": "999999", "ETag": '"etag"'}
        self._by_head = by_head
        self._str_message = str_message

    def iter_content(self, chunk_size: int = 0):
        yield self._by_head
        raise requests.exceptions.ChunkedEncodingError(self._str_message)

    def close(self) -> None:
        pass

    def __enter__(self):
        return self

    def __exit__(self, *v_args) -> bool:
        return False


def test_download_stream_midway_error_is_transport_error(fake_server, make_client, tmp_path):
    """流读到一半的网络错误必须包装成可重试的 SpTransportError，且保留断点。"""

    client = make_client(fake_server)
    by_data = _random_bytes(200)
    str_blob_id = _sha256(by_data)

    monkeypatch_blob = BlobRef(
        str_blob_id=str_blob_id, n_size=200, str_sha256=str_blob_id, opt_etag='"etag"')
    client.head_blob = lambda _blob_id: monkeypatch_blob  # type: ignore[assignment]
    client.m_transport.request = (  # type: ignore[assignment]
        lambda *a, **k: _FakeStreamResponse(b"partial", "connection reset"))

    path_dest = tmp_path / "out" / "broken.bin"
    with pytest.raises(SpTransportError) as exc_info:
        client.download_blob(str_blob_id, path_dest)
    assert exc_info.value.b_retryable is True
    # 已写的是合法前缀，保留供续传，不当作坏数据丢弃。
    from sp_client import state as state_module
    path_partial, _ = state_module.partial_paths(path_dest)
    assert path_partial.exists()


# ---------------------------------------------------------------------------
# P2：临时文件名线程内唯一
# ---------------------------------------------------------------------------


def test_unique_tmp_suffix_differs_across_threads():
    import threading

    v_seen: list[str] = []
    n_lock = threading.Lock()

    def _worker() -> None:
        str_suffix = _unique_tmp_suffix()
        with n_lock:
            v_seen.append(str_suffix)

    v_threads = [threading.Thread(target=_worker) for _ in range(8)]
    for t in v_threads:
        t.start()
    for t in v_threads:
        t.join()
    assert len(set(v_seen)) == len(v_seen)


def test_upload_files_derives_per_file_idempotency_key(fake_server, make_client, tmp_path):
    """upload_files 传 opt_idempotency_key 时必须按文件派生，否则第二个文件 409。"""

    client = make_client(fake_server)
    # 三个文件内容必须各不相同：同键同内容会命中幂等重放而不报错，掩盖共用键的缺陷。
    v_paths = [_make_file(tmp_path, f"f{n}.bin", bytes([n]) * 200) for n in range(3)]
    v_blobs = client.upload_files(v_paths, opt_idempotency_key="batch-1")
    assert [b.str_sha256 for b in v_blobs] == [_sha256(p.read_bytes()) for p in v_paths]


def test_atomic_write_json_concurrent_same_path_stays_valid(tmp_path):
    """同一路径被多线程并发原子写，最终文件必须是某个完整 payload（无撕裂）。"""

    import json
    import threading

    path_file = tmp_path / "state.json"
    v_payloads = [{"n": n, "pad": "x" * 5000} for n in range(8)]
    v_errors: list[str] = []

    def _worker(n: int) -> None:
        try:
            for _ in range(20):
                atomic_write_json(path_file, v_payloads[n])
        except Exception as exc:  # noqa: BLE001
            v_errors.append(repr(exc))

    v_threads = [threading.Thread(target=_worker, args=(n,)) for n in range(8)]
    for t in v_threads:
        t.start()
    for t in v_threads:
        t.join()
    assert not v_errors
    assert json.loads(path_file.read_text(encoding="utf-8")) in v_payloads


# ---------------------------------------------------------------------------
# P2：resume_upload 显式 upload_id 优先于过期本地记录
# ---------------------------------------------------------------------------


def test_resume_upload_explicit_id_wins_over_stale_record(fake_server, make_client, tmp_path):
    """同时给 upload_id 与 path 时，显式 upload_id 优先，不得把旧记录写回。"""

    by_data = _random_bytes(200)
    path_file = _make_file(tmp_path, "resume.bin", by_data)
    client = make_client(fake_server)
    str_digest, n_size = _sha256(by_data), len(by_data)

    session_stale = client.create_upload(n_size, str_digest)
    session_fresh = client.create_upload(n_size, str_digest)
    assert session_stale.str_upload_id != session_fresh.str_upload_id

    str_record_key = client.m_store.record_key(
        client.endpoint, client.project, client.token_fingerprint, path_file)
    client.m_store.save(str_record_key, client._build_record(
        path_file, n_size, str_digest, path_file.stat(),
        session_stale.str_upload_id, "stale-key"))

    v_seen: list[str] = []
    fn_real = client._upload_parts_and_complete

    def _spy(path_file2, session, st_before, record_key, fn_progress=None):
        js_saved = client.m_store.load(record_key)
        v_seen.append(str(js_saved.get("upload_id")) if js_saved else "")
        return fn_real(path_file2, session, st_before, record_key, fn_progress=fn_progress)

    client._upload_parts_and_complete = _spy  # type: ignore[assignment]
    client.resume_upload(opt_upload_id=session_fresh.str_upload_id, opt_path=path_file)

    assert v_seen == [session_fresh.str_upload_id]
# ---------------------------------------------------------------------------
# B123-R07：CLI 明确区分入队与生效，并支持同一停机窗口内的依赖（§10.1/§10.2）
# ---------------------------------------------------------------------------

k_repo_root = Path(__file__).resolve().parents[2]


def _server_bin() -> str:
    """真实引擎二进制；缺二进制时只跳过需要它的用例（本文件其余用例是纯逻辑）。"""

    return str(sp_server.server_bin_or_skip())


def _run_bootstrap_json(v_argv, path_root, opt_stdin=None):
    res = subprocess.run([_server_bin(), *v_argv, "--json"],
                         env=dict(os.environ, STORAGE_ROOT=str(path_root)),
                         input=opt_stdin, capture_output=True, text=True, check=False)
    assert res.returncode == 0, res.stderr
    str_json = next((str_line for str_line in res.stdout.splitlines()
                     if str_line.strip().startswith("{")), None)
    assert str_json, res.stdout
    return json.loads(str_json)


def _run_sp_admin(v_argv, path_root, opt_stdin=None):
    map_env = dict(os.environ, STORAGE_ROOT=str(path_root))
    map_env["PYTHONPATH"] = str(k_repo_root / "python") + os.pathsep + map_env.get("PYTHONPATH", "")
    return subprocess.run([sys.executable, "-m", "sp_admin", *v_argv], env=map_env,
                          input=opt_stdin, capture_output=True, text=True, check=False)


def test_bootstrap_json_returns_all_queue_receipts(tmp_path):
    """bootstrap --json：status=QUEUED + admin_op_id + queue_seq + 目标 ID；多条命令全返回。"""

    path_root = tmp_path / "storage"
    path_root.mkdir()
    _server_bin()
    js_project = _run_bootstrap_json(["bootstrap-project", "r07", "--id", "e" * 32], path_root)
    assert js_project["status"] == "QUEUED"
    assert js_project["targets"]["project_id"] == "e" * 32
    assert len(js_project["admin_op_id"]) == 64
    assert isinstance(js_project["queue_seq"], int)
    assert js_project["command_count"] == 1

    # 创建用户产生"建用户 + 每条项目授权"多条依赖命令：全部返回（不只最后一条）。
    js_user = _run_bootstrap_json(
        ["bootstrap-user", "r07-user", "--id", "f" * 32, "--project", "e" * 32,
         "--project", "1" * 32], path_root, opt_stdin="r07-strong-password\n")
    assert js_user["status"] == "QUEUED"
    assert js_user["targets"]["user_id"] == "f" * 32
    assert [js_command["action"] for js_command in js_user["commands"]] == [
        "admin_create_web_user", "admin_set_web_user_project", "admin_set_web_user_project"]
    v_seqs = [js_command["queue_seq"] for js_command in js_user["commands"]]
    assert v_seqs == sorted(v_seqs) and len(set(v_seqs)) == 3
    assert v_seqs[0] == js_project["queue_seq"] + 1
    assert len({js_command["admin_op_id"] for js_command in js_user["commands"]}) == 3


def test_sp_admin_never_claims_effective_for_queued_actions(tmp_path):
    """改状态命令一律"已入队"措辞；不得出现已吊销/已禁用/已撤销。"""

    path_root = tmp_path / "storage"
    path_root.mkdir()
    str_project = "2" * 32
    res_create = _run_sp_admin(["project", "create", "--name", "r07", "--id", str_project],
                               path_root)
    assert res_create.returncode == 0, res_create.stderr
    assert "已入队" in res_create.stdout, res_create.stdout
    assert "admin_op_id" in res_create.stdout and "queue_seq" in res_create.stdout
    assert "不表示已生效" in res_create.stdout

    res_user = _run_sp_admin(["user", "create", "--username", "r07-user2", "--project",
                              str_project, "--id", "3" * 32], path_root,
                             opt_stdin="r07-strong-password\n")
    assert res_user.returncode == 0, res_user.stderr
    assert "已入队" in res_user.stdout, res_user.stdout

    str_digest = hashlib.sha256(b"r07-token").hexdigest()
    v_cases = [
        (["token", "issue", "--project", str_project, "--write"], None),
        (["token", "revoke", "--digest", str_digest], None),
        (["token", "revoke-all", "--project", str_project], None),
        (["user", "grant-project", "--username", "r07-user2", "--project", str_project], None),
        (["user", "revoke-project", "--username", "r07-user2", "--project", str_project], None),
        (["user", "disable", "--username", "r07-user2"], None),
        (["user", "enable", "--username", "r07-user2"], None),
        (["user", "revoke-sessions", "--username", "r07-user2"], None),
    ]
    for v_args, str_stdin in v_cases:
        res = _run_sp_admin(v_args, path_root, opt_stdin=str_stdin)
        assert res.returncode == 0, (v_args, res.stderr)
        assert "已入队" in res.stdout, (v_args, res.stdout)
        for str_claimed in ("已吊销", "已禁用", "已撤销"):
            assert str_claimed not in res.stdout, (v_args, str_claimed, res.stdout)
    # 令牌明文只在签发输出里出现一次，且不进日志（stdout 一次、stderr 无）。
    res_issue = _run_sp_admin(["token", "issue", "--project", str_project], path_root)
    assert res_issue.stdout.count("token: ") == 1, res_issue.stdout
    assert "token: " not in res_issue.stderr


def test_same_window_dependency_chain_and_final_result(tmp_path):
    """同一停机窗口内的连续入队链：创建→签发→用户创建→授权→撤权；启动后验证最终结果。"""

    path_root = tmp_path / "storage"
    path_root.mkdir()
    str_project = "4" * 32
    res_create = _run_sp_admin(["project", "create", "--name", "chain", "--id", str_project],
                               path_root)
    assert res_create.returncode == 0, res_create.stderr
    # 默认列表只有"当前有效项目"：待创建项目不得混入。
    assert str_project not in _run_sp_admin(["project", "list"], path_root).stdout
    res_pending = _run_sp_admin(["project", "list", "--include-pending"], path_root)
    assert str_project in res_pending.stdout and "pending" in res_pending.stdout
    res_json = _run_sp_admin(["project", "list", "--json", "--include-pending"], path_root)
    js_list = json.loads(next(str_line for str_line in res_json.stdout.splitlines()
                              if str_line.strip().startswith("{")))
    v_matched = [js_entry for js_entry in js_list["projects"]
                 if js_entry["project_id"] == str_project]
    assert v_matched and v_matched[0]["state"] == "pending"
    assert isinstance(v_matched[0]["queue_seq"], int)

    # 依赖 pending 项目签发令牌（修复前：项目不存在 → 拒绝）。
    res_token = _run_sp_admin(["token", "issue", "--project", str_project, "--write"], path_root)
    assert res_token.returncode == 0, res_token.stderr
    str_token = next(str_line.split(": ", 1)[1].strip()
                     for str_line in res_token.stdout.splitlines() if str_line.startswith("token:"))
    str_digest = hashlib.sha256(str_token.encode("ascii")).hexdigest()

    # 依赖 pending 项目创建用户，并在同一窗口内继续授权 / 撤权。
    res_user = _run_sp_admin(["user", "create", "--username", "chain-user", "--project",
                              str_project, "--id", "5" * 32], path_root,
                             opt_stdin="chain-strong-password\n")
    assert res_user.returncode == 0, res_user.stderr
    res_grant = _run_sp_admin(["user", "grant-project", "--username", "chain-user",
                               "--project", str_project, "--write"], path_root)
    assert res_grant.returncode == 0, res_grant.stderr
    res_revoke = _run_sp_admin(["user", "revoke-project", "--username", "chain-user",
                                "--project", str_project], path_root)
    assert res_revoke.returncode == 0, res_revoke.stderr

    # 启动节点消费队列（按序经 Raft 提交）后验证最终结果。
    proc, _ = sp_server.launch_server(path_root, str_log_tag="sp-r07-chain")
    sp_server.terminate(proc)
    res_final = _run_sp_admin(["project", "list"], path_root)
    assert res_final.returncode == 0, res_final.stderr
    assert str_project in res_final.stdout and "applied" in res_final.stdout, res_final.stdout
    assert "pending" not in res_final.stdout, res_final.stdout
    res_users = _run_sp_admin(["user", "list"], path_root)
    assert "5" * 32 in res_users.stdout, res_users.stdout
    res_tokens = _run_sp_admin(["token", "list", "--project", str_project], path_root)
    assert str_digest in res_tokens.stdout, res_tokens.stdout


def test_retry_duplicate_pending_target_is_reported(tmp_path):
    """重试不得悄悄产生第二个同名/同 ID 目标：队列重复必须让依赖查询明确失败。"""

    path_root = tmp_path / "storage"
    path_root.mkdir()
    str_project = "6" * 32
    res_first = _run_sp_admin(["project", "create", "--name", "retry", "--id", str_project],
                              path_root)
    res_second = _run_sp_admin(["project", "create", "--name", "retry", "--id", str_project],
                               path_root)
    assert res_first.returncode == 0 and res_second.returncode == 0
    # 两次入队的 admin_op_id 都可见且不同（CLI 不静默改写，运维可据此对账）。
    str_id_first = next(str_line.split(": ", 1)[1].strip() for str_line in res_first.stdout.splitlines()
                        if str_line.startswith("admin_op_id:"))
    str_id_second = next(str_line.split(": ", 1)[1].strip() for str_line in res_second.stdout.splitlines()
                         if str_line.startswith("admin_op_id:"))
    assert str_id_first and str_id_second and str_id_first != str_id_second
    # 依赖查询必须明确失败（依赖目标不唯一），不能任意挑一个。
    res_list = _run_sp_admin(["project", "list", "--include-pending"], path_root)
    assert res_list.returncode != 0, res_list.stdout
    assert "重复" in res_list.stderr, res_list.stderr
