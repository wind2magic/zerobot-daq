"""Session, endpoint, locking and transfer-lane unit coverage.

These tests run without a compiled storage-server.  They focus on the security
boundaries the CLI owns: endpoint normalization, owner-only secret files,
durable project-switch confirmation, cross-process locking, deterministic
training archives, and the transfer commands' refusal to operate without a
confirmed project.
"""

from __future__ import annotations

import argparse
import io
import json
import multiprocessing
import os
import stat
import threading
import time
import types
import zipfile
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

import pytest

from sp_client.errors import SpError
from sp_client.transport import Transport
from sp_cli import session, transfer

k_token = "0123456789abcdef" * 8  # exactly 128 lowercase hex
k_project_a = "a" * 32
k_project_b = "b" * 32
k_project_c = "c" * 32


def _ns(**kwargs):
    return types.SimpleNamespace(**kwargs)


def _write_password(path_file: Path, str_password: str) -> Path:
    path_file.write_text(str_password, encoding="utf-8")
    os.chmod(path_file, 0o600)
    return path_file


def _auth_args(path_session: Path, **kwargs):
    base = dict(session_file=str(path_session), endpoint=None, json=True)
    base.update(kwargs)
    return _ns(**base)


def _write_session(path_session: Path, str_endpoint: str = "http://127.0.0.1:1",
                   str_token: str = k_token, opt_project=None,
                   opt_pending=None) -> None:
    session._write_session_file(path_session, session.SessionState(
        endpoint=str_endpoint, token=str_token, project=opt_project,
        pending_project=opt_pending))


class _StubTransport:
    def __init__(self, owner):
        self.owner = owner

    def request_json(self, method, path, opt_json=None, b_retry=True):
        assert method == "POST" and path == "/v1/auth/project"
        assert b_retry is False
        project_id = (opt_json or {}).get("project_id")
        self.owner.n_selects += 1
        fn_response = type(self.owner).fn_project_response
        if fn_response is not None:
            return fn_response(project_id)
        return {"current_project_id": project_id, "can_write": True}


class _StubClient:
    """Minimal StorageClient stand-in; no network leaves the unit test."""

    v_instances: list = []
    fn_project_response = None

    def __init__(self, str_endpoint, opt_token="", str_project="",
                 path_state_dir=None, opt_transport=None):
        self.endpoint = str_endpoint
        self.token = opt_token
        self.project = str_project
        self.opt_transport = opt_transport
        self.transport = _StubTransport(self)
        self.n_selects = 0
        self.b_logged_in = False
        self.b_logged_out = False
        self.b_closed = False
        type(self).v_instances.append(self)

    def login(self, str_username, str_password):
        self.b_logged_in = True
        return {
            "session_token": k_token,
            "current_project_id": None,
            "user": {"id": "u" * 32, "username": str_username,
                     "display_name": str_username, "admin": True},
            "projects": [{"project_id": k_project_a, "name": "alpha",
                          "can_write": True}],
        }

    def session(self):
        return {
            "user": {"user_id": "u" * 32, "username": "alice",
                     "display_name": "Alice", "admin": True},
            "current_project_id": self.project or k_project_a,
            "project_id": self.project or k_project_a,
            "can_write": True,
            "expires_at": "2026-12-31T00:00:00Z",
            "csrf_token": "csrf-should-not-appear",
            "session_token": k_token,
            "projects": [{"project_id": k_project_a, "name": "alpha",
                          "can_write": True, "permissions": ["data.read"]}],
        }

    def logout(self):
        self.b_logged_out = True

    def close(self):
        self.b_closed = True


@pytest.fixture()
def stub_client(monkeypatch):
    _StubClient.v_instances = []
    _StubClient.fn_project_response = None
    monkeypatch.setattr(session, "StorageClient", _StubClient)
    return _StubClient


# ---------------------------------------------------------------------------
# Endpoint normalization
# ---------------------------------------------------------------------------


@pytest.mark.parametrize(
    "raw,expected",
    [
        ("http://127.0.0.1:8080/", "http://127.0.0.1:8080"),
        ("HTTP://LOCALHOST:80", "http://localhost"),
        ("https://Example.COM:443", "https://example.com"),
        ("https://storage.example:8443", "https://storage.example:8443"),
        ("http://[::1]:9000/", "http://[::1]:9000"),
    ],
)
def test_normalize_endpoint_origin(raw, expected):
    assert session.normalize_endpoint(raw) == expected


@pytest.mark.parametrize(
    "raw",
    [
        "",
        "storage.example",
        "ftp://storage.example",
        "https://user:pass@storage.example",
        "https://user@storage.example",
        "https://storage.example/path",
        "https://storage.example?x=1",
        "https://storage.example#frag",
        "https://storage.example:not-a-port",
    ],
)
def test_normalize_endpoint_rejects_non_origin(raw):
    with pytest.raises(session.CliError):
        session.normalize_endpoint(raw)


def test_normalize_endpoint_does_not_echo_input(monkeypatch):
    monkeypatch.delenv("SP_CLI_ALLOW_INSECURE_HTTP", raising=False)
    str_secret = "http://user:password@storage.example"
    with pytest.raises(session.CliError) as exc_info:
        session.normalize_endpoint(str_secret)
    assert "password" not in str(exc_info.value)


def test_normalize_endpoint_plain_http_outside_loopback_needs_opt_in(monkeypatch):
    monkeypatch.delenv("SP_CLI_ALLOW_INSECURE_HTTP", raising=False)
    with pytest.raises(session.CliError):
        session.normalize_endpoint("http://storage.example:8080")
    monkeypatch.setenv("SP_CLI_ALLOW_INSECURE_HTTP", "1")
    assert session.normalize_endpoint("http://storage.example:8080") == (
        "http://storage.example:8080")


def test_global_options_and_endpoint_resolution(tmp_path, monkeypatch):
    monkeypatch.delenv("SP_ENDPOINT", raising=False)
    parser = argparse.ArgumentParser()
    session.add_global_options(parser)
    args = parser.parse_args(["--endpoint", "https://storage.example:443",
                              "--session-file", str(tmp_path / "session.json")])
    assert args.endpoint == "https://storage.example:443"
    assert session.endpoint(args) == "https://storage.example"

    monkeypatch.setenv("SP_ENDPOINT", "http://127.0.0.1:9/")
    args_env = _ns(session_file=str(tmp_path / "absent.json"), endpoint=None)
    assert session.endpoint(args_env) == "http://127.0.0.1:9"

    monkeypatch.delenv("SP_ENDPOINT", raising=False)
    with pytest.raises(session.CliError, match="no endpoint"):
        session.endpoint(args_env)


def test_endpoint_reads_persisted_origin_without_validating_token(tmp_path):
    path_session = tmp_path / "session.json"
    js_state = {"version": 1, "endpoint": "http://127.0.0.1:9",
                "token": "not-a-valid-token", "project": None,
                "pending_project": None}
    path_session.write_text(json.dumps(js_state), encoding="utf-8")
    os.chmod(path_session, 0o600)
    # Public health/metrics resolution only needs the origin.
    assert session.endpoint(_ns(session_file=str(path_session), endpoint=None)) == (
        "http://127.0.0.1:9")
    # Business state still rejects the invalid token.
    with pytest.raises(session.CliError, match="128 lowercase hex"):
        with session.open_session(_ns(session_file=str(path_session), endpoint=None)):
            pass


def test_endpoint_mismatch_with_persisted_session_is_rejected(tmp_path):
    path_session = tmp_path / "session.json"
    _write_session(path_session, "https://one.example", k_token, k_project_a)
    with pytest.raises(session.CliError, match="endpoint mismatch"):
        with session.open_session(_ns(session_file=str(path_session),
                                      endpoint="https://two.example")):
            pass
    # endpoint() is public health/metrics resolution and does not compare.
    assert session.endpoint(_ns(session_file=str(path_session),
                                endpoint="https://two.example")) == "https://two.example"


# ---------------------------------------------------------------------------
# Private files
# ---------------------------------------------------------------------------


def test_read_private_text_requires_owner_only_mode(tmp_path):
    path_file = tmp_path / "secret.txt"
    path_file.write_text("hello", encoding="utf-8")
    os.chmod(path_file, 0o644)
    with pytest.raises(session.CliError, match="permissions"):
        session.read_private_text(path_file)
    os.chmod(path_file, 0o600)
    assert session.read_private_text(path_file) == "hello"


def test_read_private_text_rejects_symlink_and_directory(tmp_path):
    path_real = tmp_path / "real.txt"
    path_real.write_text("hello", encoding="utf-8")
    os.chmod(path_real, 0o600)
    path_link = tmp_path / "link.txt"
    os.symlink(path_real, path_link)
    with pytest.raises(session.CliError):
        session.read_private_text(path_link)
    with pytest.raises(session.CliError):
        session.read_private_text(tmp_path)


def test_read_private_text_does_not_block_on_fifo(tmp_path):
    path_fifo = tmp_path / "fifo"
    os.mkfifo(path_fifo)
    os.chmod(path_fifo, 0o600)
    tp_start = time.monotonic()
    with pytest.raises(session.CliError, match="not a regular file"):
        session.read_private_text(path_fifo)
    assert time.monotonic() - tp_start < 2


def test_read_private_text_missing_file_keeps_filenotfound(tmp_path):
    with pytest.raises(FileNotFoundError):
        session.read_private_text(tmp_path / "missing.txt")


# ---------------------------------------------------------------------------
# CLI transport ignores ambient proxies/netrc
# ---------------------------------------------------------------------------


def _serve_json(v_records: list):
    class _Handler(BaseHTTPRequestHandler):
        def do_GET(self):  # noqa: N802 - BaseHTTPRequestHandler API
            v_records.append({str(k).lower(): str(v) for k, v in self.headers.items()})
            by_body = b'{"ok": true}'
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(by_body)))
            self.end_headers()
            self.wfile.write(by_body)

        def log_message(self, *v_args):  # noqa: A003 - silence test server
            return

    httpd = ThreadingHTTPServer(("127.0.0.1", 0), _Handler)
    thread = threading.Thread(target=httpd.serve_forever, daemon=True)
    thread.start()
    return httpd, f"http://127.0.0.1:{httpd.server_address[1]}"


def test_transport_trust_env_opt_in_default_remains_true():
    assert Transport("http://127.0.0.1:1", "token").trust_env is True
    obj_cli = session.make_transport("http://127.0.0.1:1", "token")
    assert obj_cli.trust_env is False


def test_make_client_ignores_ambient_proxy_and_netrc(tmp_path, monkeypatch):
    v_target_records: list = []
    v_proxy_records: list = []
    httpd_target, str_target = _serve_json(v_target_records)
    httpd_proxy, str_proxy = _serve_json(v_proxy_records)
    path_netrc = tmp_path / "netrc"
    path_netrc.write_text(
        "machine 127.0.0.1 login synthetic-netrc password synthetic-secret\n",
        encoding="utf-8")
    os.chmod(path_netrc, 0o600)
    for str_name in ("HTTP_PROXY", "http_proxy", "ALL_PROXY", "all_proxy"):
        monkeypatch.setenv(str_name, str_proxy)
    monkeypatch.setenv("NO_PROXY", "")
    monkeypatch.setenv("no_proxy", "")
    monkeypatch.setenv("NETRC", str(path_netrc))
    str_token = "ab" * 64
    client = session.make_client(
        str_target, str_token, str_project="c" * 32,
        path_state_dir=str(tmp_path / "sdk-state"))
    try:
        assert client.transport.request_json("GET", "/health/ready") == {"ok": True}
    finally:
        client.close()
        httpd_target.shutdown()
        httpd_target.server_close()
        httpd_proxy.shutdown()
        httpd_proxy.server_close()
    assert len(v_target_records) == 1
    assert v_target_records[0].get("authorization") == f"Bearer {str_token}"
    assert v_target_records[0].get("authorization", "").startswith("Bearer ")
    assert v_proxy_records == []


# ---------------------------------------------------------------------------
# Auth leaves
# ---------------------------------------------------------------------------


def test_auth_leaf_options_are_exact():
    parser = argparse.ArgumentParser()
    session.add_auth_options(parser, "login")
    args = parser.parse_args(["--username", "alice"])
    assert args.username == "alice"
    assert not hasattr(args, "project_id")

    parser_project = argparse.ArgumentParser()
    session.add_auth_options(parser_project, "project")
    args_project = parser_project.parse_args(["--project-id", k_project_a])
    assert args_project.project_id == k_project_a
    args_project = parser_project.parse_args(["--id", k_project_a])
    assert args_project.project_id == k_project_a
    assert not hasattr(args_project, "username")

    for str_command in ("session", "logout"):
        parser_leaf = argparse.ArgumentParser()
        session.add_auth_options(parser_leaf, str_command)
        args_leaf = parser_leaf.parse_args([])
        assert not hasattr(args_leaf, "username")
        assert not hasattr(args_leaf, "project_id")


# ---------------------------------------------------------------------------
# Login and session views
# ---------------------------------------------------------------------------


def test_login_persists_only_opaque_session_and_redacts_token(
        stub_client, tmp_path, capsys):
    path_session = tmp_path / "session.json"
    path_password = _write_password(tmp_path / "pw", "pw-12345678")
    args = _auth_args(path_session, username="alice",
                      password_file=str(path_password),
                      endpoint="http://127.0.0.1:9")
    assert session.run_auth(args, "login") == 0
    out = capsys.readouterr()
    obj_state = session._read_session_file(path_session)
    assert obj_state is not None
    assert obj_state.token == k_token
    assert obj_state.project is None
    assert obj_state.pending_project is None
    assert k_token not in out.out + out.err
    assert "csrf" not in (out.out + out.err).lower()
    js_state = json.loads(path_session.read_text(encoding="utf-8"))
    assert set(js_state) == {"version", "endpoint", "token", "project",
                             "pending_project"}
    assert stat.S_IMODE(path_session.stat().st_mode) == 0o600
    assert "token" not in repr(obj_state)


def test_login_rejects_short_session_token(stub_client, tmp_path, monkeypatch):
    def _bad_login(self, str_username, str_password):
        self.b_logged_in = True
        return {"session_token": "sess-deadbeef", "current_project_id": None}

    monkeypatch.setattr(_StubClient, "login", _bad_login)
    path_session = tmp_path / "session.json"
    path_password = _write_password(tmp_path / "pw", "pw-12345678")
    args = _auth_args(path_session, username="alice",
                      password_file=str(path_password),
                      endpoint="http://127.0.0.1:9")
    assert session.run_auth(args, "login") == 1
    assert not path_session.exists()
    assert stub_client.v_instances[-1].b_logged_out is True


def test_session_view_preserves_name_can_write_expiry_without_secrets(
        stub_client, tmp_path, capsys):
    path_session = tmp_path / "session.json"
    _write_session(path_session, "http://127.0.0.1:9", k_token, k_project_a)
    args = _auth_args(path_session, json=True)
    assert session.run_auth(args, "session") == 0
    out = capsys.readouterr().out
    js_view = json.loads(out)
    assert js_view["project_id"] == k_project_a
    assert js_view["project_name"] == "alpha"
    assert js_view["can_write"] is True
    assert js_view["expires_at"] == "2026-12-31T00:00:00Z"
    assert js_view["projects"][0]["name"] == "alpha"
    assert js_view["projects"][0]["can_write"] is True
    assert k_token not in out
    assert "csrf-should-not-appear" not in out


def test_session_view_can_write_comes_from_current_project_entry():
    # /v1/auth/session 不返回顶层 can_write；权限在 projects[] 的对应项目上。
    js_view = session._safe_session_view({
        "user": {"user_id": "u" * 32, "username": "alice"},
        "current_project_id": k_project_a,
        "projects": [
            {"project_id": k_project_a, "name": "alpha", "can_write": True,
             "permissions": ["data.read", "data.write"]},
            {"project_id": k_project_b, "name": "beta", "can_write": False,
             "permissions": ["data.read"]},
        ],
    }, "http://127.0.0.1:9")
    assert js_view["can_write"] is True

    # 当前项目没有匹配授权（或没有当前项目）时保持显式 null，而不是伪装成只读。
    # 即使响应里带有顶层 can_write，也不得在无当前项目/未知授权时回退。
    js_unknown = session._safe_session_view({
        "user": {"user_id": "u" * 32, "username": "alice"},
        "current_project_id": k_project_c,
        "can_write": True,
        "projects": [{"project_id": k_project_a, "can_write": True}],
    }, "http://127.0.0.1:9")
    assert js_unknown["can_write"] is None

    js_none = session._safe_session_view({
        "user": {"user_id": "u" * 32, "username": "alice"},
        "current_project_id": None,
        "can_write": True,
        "projects": [{"project_id": k_project_a, "can_write": True}],
    }, "http://127.0.0.1:9")
    assert js_none["can_write"] is None

    # 仅当当前项目匹配、但该条目缺少 can_write 时，才允许顶层布尔兼容回退。
    js_fallback = session._safe_session_view({
        "user": {"user_id": "u" * 32, "username": "alice"},
        "current_project_id": k_project_a,
        "can_write": True,
        "projects": [{"project_id": k_project_a, "name": "alpha"}],
    }, "http://127.0.0.1:9")
    assert js_fallback["can_write"] is True

    # 只读项目返回 False（typed bool），不能与 unknown 混为一谈。
    js_read_only = session._safe_session_view({
        "user": {"user_id": "u" * 32, "username": "alice"},
        "current_project_id": k_project_b,
        "projects": [{"project_id": k_project_b, "can_write": False}],
    }, "http://127.0.0.1:9")
    assert js_read_only["can_write"] is False


# ---------------------------------------------------------------------------
# Project confirmation protocol
# ---------------------------------------------------------------------------


def test_project_selects_and_commits_confirmed_server_value(
        stub_client, tmp_path):
    path_session = tmp_path / "session.json"
    _write_session(path_session, "http://127.0.0.1:9", k_token, k_project_a)
    assert session.run_auth(_auth_args(path_session, project_id=k_project_b),
                            "project") == 0
    obj_state = session._read_session_file(path_session)
    assert obj_state.project == k_project_b
    assert obj_state.pending_project is None
    assert stub_client.v_instances[-1].n_selects == 1


def test_project_switch_ambiguous_keeps_old_project_unusable(
        stub_client, tmp_path, monkeypatch):
    path_session = tmp_path / "session.json"
    _write_session(path_session, "http://127.0.0.1:9", k_token, k_project_a)

    fn_original_select = session._select_project_no_retry

    def _applied_then_timeout(client, str_project):
        fn_original_select(client, str_project)
        raise SpError("timed out after apply")

    monkeypatch.setattr(session, "_select_project_no_retry",
                        _applied_then_timeout)
    rc = session.run_auth(_auth_args(path_session, project_id=k_project_b),
                          "project")
    assert rc == 1
    obj_state = session._read_session_file(path_session)
    assert obj_state.project is None
    assert obj_state.pending_project == k_project_b
    with pytest.raises(session.CliError, match="unconfirmed"):
        with session.open_session(_auth_args(path_session)):
            pass

    path_input = tmp_path / "input.bin"
    path_input.write_bytes(b"payload")
    rc_transfer = transfer.cmd_upload_file(_ns(
        input=str(path_input), no_resume=False, idempotency_key=None,
        session_file=str(path_session), endpoint=None, json=True))
    assert rc_transfer == 2

    # The pending bearer must not be reused for another project switch either.
    n_before = len(stub_client.v_instances)
    assert session.run_auth(_auth_args(path_session, project_id=k_project_c),
                            "project") == 2
    assert len(stub_client.v_instances) == n_before
    obj_state = session._read_session_file(path_session)
    assert obj_state.project is None
    assert obj_state.pending_project == k_project_b

    # Remediation is a fresh login, not a reselect on the stale bearer.
    monkeypatch.setattr(session, "_select_project_no_retry", fn_original_select)
    path_password = _write_password(tmp_path / "pw", "pw-12345678")
    assert session.run_auth(_auth_args(
        path_session, username="alice", password_file=str(path_password),
        endpoint="http://127.0.0.1:9"), "login") == 0
    assert session.run_auth(_auth_args(path_session, project_id=k_project_b),
                            "project") == 0
    obj_state = session._read_session_file(path_session)
    assert obj_state.project == k_project_b
    assert obj_state.pending_project is None


def test_project_local_persist_failure_blocks_stale_project(
        stub_client, tmp_path, monkeypatch):
    path_session = tmp_path / "session.json"
    _write_session(path_session, "http://127.0.0.1:9", k_token, k_project_a)

    fn_original = session._write_session_file
    v_calls: list = []

    def _flaky(path_file, obj_state):
        v_calls.append(obj_state)
        if obj_state.pending_project is None and obj_state.project == k_project_b:
            raise session.CliError("simulated local state write failure")
        return fn_original(path_file, obj_state)

    monkeypatch.setattr(session, "_write_session_file", _flaky)
    rc = session.run_auth(_auth_args(path_session, project_id=k_project_b),
                          "project")
    assert rc == 2
    obj_state = session._read_session_file(path_session)
    assert obj_state.project is None
    assert obj_state.pending_project == k_project_b
    assert [s.pending_project for s in v_calls] == [k_project_b, None]
    with pytest.raises(session.CliError, match="unconfirmed"):
        with session.open_session(_auth_args(path_session)):
            pass


def test_project_reselect_after_pending_makes_no_network_call(
        stub_client, tmp_path, capsys):
    path_session = tmp_path / "session.json"
    _write_session(path_session, "http://127.0.0.1:9", k_token,
                   opt_pending=k_project_b)
    n_before = len(stub_client.v_instances)
    for str_target in (k_project_b, k_project_c):
        assert session.run_auth(
            _auth_args(path_session, project_id=str_target), "project") == 2
        assert len(stub_client.v_instances) == n_before
        obj_state = session._read_session_file(path_session)
        assert obj_state.project is None
        assert obj_state.pending_project == k_project_b
    assert "fresh session" in capsys.readouterr().err


def test_project_requires_server_confirmation_field(stub_client, tmp_path,
                                                    monkeypatch):
    path_session = tmp_path / "session.json"
    _write_session(path_session, "http://127.0.0.1:9", k_token, k_project_a)
    monkeypatch.setattr(_StubClient, "fn_project_response", staticmethod(lambda _p: {}))
    rc = session.run_auth(_auth_args(path_session, project_id=k_project_b),
                          "project")
    assert rc == 1
    obj_state = session._read_session_file(path_session)
    assert obj_state.project is None
    assert obj_state.pending_project == k_project_b


def test_project_remote_mismatch_stays_pending(stub_client, tmp_path,
                                               monkeypatch):
    path_session = tmp_path / "session.json"
    _write_session(path_session, "http://127.0.0.1:9", k_token, k_project_a)
    monkeypatch.setattr(session, "_select_project_no_retry",
                        lambda client, project: k_project_c)
    rc = session.run_auth(_auth_args(path_session, project_id=k_project_b),
                          "project")
    assert rc == 1
    obj_state = session._read_session_file(path_session)
    assert obj_state.project is None
    assert obj_state.pending_project == k_project_b


def test_project_id_must_be_32_lowercase_hex(stub_client, tmp_path):
    path_session = tmp_path / "session.json"
    _write_session(path_session, "http://127.0.0.1:9", k_token, k_project_a)
    assert session.run_auth(_auth_args(path_session, project_id="A" * 32),
                            "project") == 2
    obj_state = session._read_session_file(path_session)
    assert obj_state.project == k_project_a


def test_logout_rejects_explicit_endpoint_mismatch(stub_client, tmp_path):
    path_session = tmp_path / "session.json"
    _write_session(path_session, "https://one.example", k_token, k_project_a)
    rc = session.run_auth(_auth_args(path_session,
                                     endpoint="https://two.example"), "logout")
    assert rc == 2
    assert path_session.exists()
    assert not stub_client.v_instances
    assert session.run_auth(_auth_args(path_session,
                                       endpoint="https://one.example"), "logout") == 0
    assert not path_session.exists()


def test_logout_removes_pending_and_confirmed_state(stub_client, tmp_path):
    path_session = tmp_path / "session.json"
    _write_session(path_session, "http://127.0.0.1:9", k_token, k_project_a)
    assert session.run_auth(_auth_args(path_session), "logout") == 0
    assert not path_session.exists()


# ---------------------------------------------------------------------------
# Cross-process lock
# ---------------------------------------------------------------------------


def _hold_lock(str_path: str, d_seconds: float, queue) -> None:
    with session.session_lock(Path(str_path)):
        queue.put(("acquired", time.monotonic()))
        time.sleep(d_seconds)
        queue.put(("released", time.monotonic()))


def test_session_lock_serializes_processes(tmp_path):
    path_session = tmp_path / "session.json"
    _write_session(path_session, "https://one.example", k_token, k_project_a)
    ctx = multiprocessing.get_context("fork")
    queue = ctx.Queue()
    proc_first = ctx.Process(target=_hold_lock,
                             args=(str(path_session), 0.4, queue))
    proc_second = ctx.Process(target=_hold_lock,
                              args=(str(path_session), 0.1, queue))
    try:
        proc_first.start()
        event_first = queue.get(timeout=5)
        assert event_first[0] == "acquired"
        proc_second.start()
        events = [event_first] + [queue.get(timeout=5) for _ in range(3)]
        proc_first.join(timeout=10)
        proc_second.join(timeout=10)
    finally:
        for proc in (proc_first, proc_second):
            if proc.is_alive():
                proc.terminate()
                proc.join(timeout=5)
    assert not proc_first.is_alive() and not proc_second.is_alive()
    v_by_name: dict[str, list[float]] = {}
    for str_event, d_time in events:
        v_by_name.setdefault(str_event, []).append(d_time)
    assert len(v_by_name["acquired"]) == 2
    assert len(v_by_name["released"]) == 2
    v_intervals = sorted(zip(v_by_name["acquired"], v_by_name["released"]))
    assert v_intervals[1][0] >= v_intervals[0][1]


# ---------------------------------------------------------------------------
# Training archive
# ---------------------------------------------------------------------------


def test_training_archive_is_deterministic_stored_zip():
    by_archive = transfer.build_training_archive({"b.txt": "B", "a.txt": "A"})
    assert by_archive == transfer.build_training_archive({"a.txt": "A", "b.txt": "B"})
    with zipfile.ZipFile(io.BytesIO(by_archive)) as archive:
        assert archive.namelist() == ["a.txt", "b.txt"]
        for info in archive.infolist():
            assert info.compress_type == zipfile.ZIP_STORED
            assert info.date_time == (1980, 1, 1, 0, 0, 0)
        assert archive.read("a.txt") == b"A"
        assert archive.read("b.txt") == b"B"
    # Fixed bytes regression for the stable layout.
    assert by_archive.hex() == (
        "504b0304140000000000000021008b9ed9d3010000000100000005000000612e"
        "74787441504b03041400000000000000210031cfd04a01000000010000000500"
        "0000622e74787442504b01021400140000000000000021008b9ed9d301000000"
        "01000000050000000000000000000000800100000000612e747874504b010214"
        "001400000000000000210031cfd04a0100000001000000050000000000000000"
        "000000800124000000622e747874504b05060000000002000200660000004800"
        "00000000"
    )


@pytest.mark.parametrize("map_files", [
    {"/absolute": "x"},
    {"a/../b": "x"},
    {"a//b": "x"},
    {"a\\b": "x"},
    {"": "x"},
    {".sp_client/x": "x"},
    {"a": "x", "a/b": "y"},
])
def test_training_archive_rejects_unsafe_paths(map_files):
    with pytest.raises(session.CliError):
        transfer.build_training_archive(map_files)


def test_training_archive_rejects_non_text_content():
    with pytest.raises(session.CliError):
        transfer.build_training_archive({"a.txt": b"bytes"})


def test_write_no_clobber_never_replaces(tmp_path):
    path_output = tmp_path / "archive.zip"
    transfer.write_no_clobber(path_output, b"first")
    assert path_output.read_bytes() == b"first"
    with pytest.raises(session.CliError, match="already exists"):
        transfer.write_no_clobber(path_output, b"second")
    assert path_output.read_bytes() == b"first"


# ---------------------------------------------------------------------------
# Command registration / transfer project gate
# ---------------------------------------------------------------------------


def _build_transfer_parser():
    root = argparse.ArgumentParser()
    sub_root = root.add_subparsers(dest="command", required=True)
    parsers: dict = {}
    groups: dict = {}

    def add_command(path_tuple, help_text=""):
        tuple_path = tuple(path_tuple)
        for n_index in range(len(tuple_path) - 1):
            tuple_parent = tuple_path[:n_index + 1]
            if tuple_parent in parsers:
                continue
            tuple_prefix = tuple_path[:n_index]
            parser_parent = parsers.get(tuple_prefix, root)
            sub_parent = groups.get(tuple_prefix, sub_root)
            parser_group = sub_parent.add_parser(tuple_path[n_index])
            parsers[tuple_parent] = parser_group
            groups[tuple_parent] = parser_group.add_subparsers(
                dest=f"sub{n_index}")
        if tuple_path not in parsers:
            sub_parent = groups.get(tuple_path[:-1], sub_root)
            parser_leaf = sub_parent.add_parser(tuple_path[-1], help=help_text)
            parsers[tuple_path] = parser_leaf
        return parsers[tuple_path]

    transfer.register_commands(add_command)
    return root


def test_transfer_commands_parse_structural_baseline():
    parser = _build_transfer_parser()
    args = parser.parse_args(["upload", "file", "--input", "a.bin"])
    assert callable(args.handler)
    args = parser.parse_args(["upload", "resume", "--input", "a.bin",
                              "--upload-id", "u" * 32])
    assert args.upload_id == "u" * 32
    args = parser.parse_args(["blob", "download", "--id", "b" * 32,
                              "--output", "out.bin"])
    assert args.output == "out.bin"
    args = parser.parse_args(["package", "download", "--id", "p" * 32,
                              "--version", "3", "--output", "dir"])
    assert args.version == 3
    args = parser.parse_args(["training", "snapshot-download",
                              "--id", "s" * 32, "--output", "archive.zip"])
    assert args.snapshot_id == "s" * 32


def test_transfer_requires_confirmed_project(tmp_path, capsys):
    path_session = tmp_path / "session.json"
    _write_session(path_session, "http://127.0.0.1:1", k_token, None)
    path_input = tmp_path / "input.bin"
    path_input.write_bytes(b"bytes")
    args = _ns(input=str(path_input), no_resume=False, idempotency_key=None,
               session_file=str(path_session), endpoint=None, json=True)
    assert transfer.cmd_upload_file(args) == 2
    assert "no project selected" in capsys.readouterr().err


def test_transfer_rejects_unconfirmed_project(tmp_path, capsys):
    path_session = tmp_path / "session.json"
    _write_session(path_session, "http://127.0.0.1:1", k_token,
                   opt_pending=k_project_b)
    path_input = tmp_path / "input.bin"
    path_input.write_bytes(b"bytes")
    args = _ns(input=str(path_input), no_resume=False, idempotency_key=None,
               session_file=str(path_session), endpoint=None, json=True)
    assert transfer.cmd_upload_file(args) == 2
    assert "unconfirmed" in capsys.readouterr().err
