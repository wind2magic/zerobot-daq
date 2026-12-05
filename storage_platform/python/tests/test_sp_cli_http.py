"""sp_cli HTTP/parser 回归测试。

覆盖：登记路由可达性、正文按 operation.body 而非 HTTP 方法选择、路径编码与结构字符
拒绝、查询重复项、X-Project-ID 作用域、读重试/写不重试、二进制上传摘要与长度、
排他秘密输出、AI Worker 凭据首次/重放形状、readiness 503 诊断、以及本地真实 HTTP
线缆上的 JSON 与原始二进制正文。
"""

from __future__ import annotations

import contextlib
import dataclasses
import hashlib
import io
import json
import os
import stat
import sys
import threading
import types
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from types import SimpleNamespace
from typing import Any

import pytest

import sp_cli


@dataclasses.dataclass
class _FallbackOperation:
    command: tuple = ()
    method: str = "GET"
    path: str = "/"
    help: str = ""
    body: str = "none"
    response: str = "json"
    secret_output: bool = False
    action_choices: tuple = ()


def _strict_read_private(path: Any) -> str:
    path_file = Path(path)
    st_file = os.lstat(path_file)
    if stat.S_ISLNK(st_file.st_mode) or not stat.S_ISREG(st_file.st_mode):
        raise PermissionError("not a regular file")
    if st_file.st_mode & 0o077:
        raise PermissionError("too broad")
    return path_file.read_text(encoding="utf-8")


def _install_stub(str_name: str, map_attrs: dict) -> None:
    module = types.ModuleType(f"sp_cli.{str_name}")
    for str_key, value in map_attrs.items():
        setattr(module, str_key, value)
    sys.modules[f"sp_cli.{str_name}"] = module
    setattr(sp_cli, str_name, module)


def _fallback_session() -> types.ModuleType:
    module = types.ModuleType("sp_cli.session")

    class CliError(Exception):
        pass

    module.CliError = CliError
    module.add_global_options = lambda parser: None
    module.add_auth_options = lambda parser, command_last: None
    module.run_auth = lambda args, command_last: 0
    module.endpoint = lambda args: "http://unit.invalid"
    module.read_private_text = _strict_read_private

    @contextlib.contextmanager
    def open_session(args):
        yield SimpleNamespace(endpoint="http://unit.invalid", token="token",
                              project="p" * 32)

    module.open_session = open_session
    return module


def _ensure_siblings() -> None:
    """只补当前工作树中尚未落地的兄弟模块，绝不覆盖真实实现。"""

    for str_name, map_attrs in (
            ("operations", {"ROUTES": [], "Operation": _FallbackOperation}),
            ("session", None),
            ("transfer", {"register_commands": lambda add_command: None}),
            ("workflows", {"register_commands": lambda add_command: None}),
            ("offline", {"run_offline": lambda argv: 0,
                         "run_worker": lambda argv: 0}),
    ):
        try:
            __import__(f"sp_cli.{str_name}")
        except ModuleNotFoundError:
            if str_name == "session":
                module = _fallback_session()
                sys.modules["sp_cli.session"] = module
                setattr(sp_cli, "session", module)
            else:
                _install_stub(str_name, map_attrs)


_ensure_siblings()

from sp_cli import cli, http, operations, session  # noqa: E402
from sp_client.transport import Transport as _RealTransport  # noqa: E402


def _real_make_transport(endpoint: str, token: str | None = None):
    return _RealTransport(endpoint, token)


def _route(**kwargs) -> Any:
    map_values = {
        "command": ("x",),
        "method": "GET",
        "path": "/v1/summary",
        "help": "",
        "body": "none",
        "response": "json",
        "secret_output": False,
        "action_choices": (),
    }
    map_values.update(kwargs)
    return operations.Operation(**map_values)


def _args(**kwargs) -> SimpleNamespace:
    map_values = {
        "query": [],
        "request_id": None,
        "idempotency_key": None,
        "body_file": None,
        "input": None,
        "sha256": None,
        "output": None,
        "range": None,
        "if_range": None,
        "if_none_match": None,
        "metrics_token_file": None,
        "secret_output": None,
    }
    map_values.update(kwargs)
    return SimpleNamespace(**map_values)


class _FakeResponse:
    def __init__(self, status_code: int = 200, body: bytes = b"{}",
                 headers: dict | None = None, on_content=None) -> None:
        self.status_code = status_code
        self._by_content = body
        self.headers = headers or {}
        self._fn_on_content = on_content
        self._b_content_loaded = False
        self.closed = False

    @property
    def content(self) -> bytes:
        if self._fn_on_content is not None and not self._b_content_loaded:
            self._b_content_loaded = True
            self._fn_on_content()
        return self._by_content

    def iter_content(self, size: int):
        by_content = self.content
        for n_offset in range(0, len(by_content), size):
            yield by_content[n_offset:n_offset + size]

    def close(self) -> None:
        self.closed = True


class _FakeTransport:
    instances: list["_FakeTransport"] = []
    queue: list[Any] = []

    def __init__(self, endpoint: str, token: str | None = None) -> None:
        self.endpoint = endpoint
        self.token = token
        self.calls: list[dict] = []
        _FakeTransport.instances.append(self)

    def __enter__(self):
        return self

    def __exit__(self, *args) -> None:
        return None

    def request(self, method: str, path: str, **kwargs: Any):
        by_body = None
        opt_data = kwargs.get("opt_data")
        if opt_data is not None:
            by_body = opt_data.read()
        self.calls.append({
            "method": method,
            "path": path,
            "opt_params": kwargs.get("opt_params"),
            "opt_json": kwargs.get("opt_json"),
            "map_headers": kwargs.get("map_headers") or {},
            "b_stream": kwargs.get("b_stream"),
            "b_retry": kwargs.get("b_retry"),
            "body": by_body,
        })
        if not _FakeTransport.queue:
            raise AssertionError("测试未提供响应")
        item = _FakeTransport.queue.pop(0)
        if isinstance(item, BaseException):
            raise item
        return item


@pytest.fixture()
def fake_session(monkeypatch):
    obj_session = SimpleNamespace(
        endpoint="http://unit.invalid", token="session-token", project="p" * 32)
    monkeypatch.setattr(session, "endpoint", lambda args: "http://unit.invalid")
    monkeypatch.setattr(session, "read_private_text", _strict_read_private)

    @contextlib.contextmanager
    def open_session(args):
        yield obj_session

    monkeypatch.setattr(session, "open_session", open_session)
    return obj_session


@pytest.fixture()
def fake_transport(monkeypatch):
    _FakeTransport.instances = []
    _FakeTransport.queue = []

    def _make_transport(endpoint: str, token: str | None = None):
        return _FakeTransport(endpoint, token)

    monkeypatch.setattr(session, "make_transport", _make_transport, raising=False)
    return _FakeTransport


def _call(fake_transport: _FakeTransport, n_index: int = 0) -> dict:
    return fake_transport.instances[0].calls[n_index]


def test_parser_reaches_every_registered_route(monkeypatch, tmp_path):
    routes = [
        _route(command=("admin", "projects", "list"), method="GET",
               path="/v1/admin/projects", response="json"),
        _route(command=("packages", "version"), method="GET",
               path="/v1/packages/{id}/versions/{version}", response="json"),
        _route(command=("admin", "users", "create"), method="POST",
               path="/v1/admin/users", body="json", response="json"),
        _route(command=("annotation", "claim"), method="POST",
               path="/v1/packages/{id}/annotation/episodes/{episode}/claim",
               body="json", response="json", secret_output=True),
        _route(command=("quality", "action"), method="POST",
               path="/v1/quality/packages/{id}/episodes/{episode}/actions/{action}",
               body="json", response="json", action_choices=("hold", "no_credit")),
        _route(command=("files", "blob"), method="GET",
               path="/v1/blobs/{id}", response="binary"),
        _route(command=("ops", "metrics"), method="GET",
               path="/metrics", response="text"),
        _route(command=("auth", "login"), method="POST",
               path="/v1/auth/login", body="json", response="json"),
    ]
    monkeypatch.setattr(cli.operations, "ROUTES", routes)
    monkeypatch.setattr(session, "add_global_options", lambda parser: None)
    monkeypatch.setattr(session, "add_auth_options", lambda parser, command_last: None)
    monkeypatch.setattr(session, "run_auth", lambda args, command_last: 0)
    monkeypatch.setattr(cli.transfer, "register_commands", lambda add_command: None)
    monkeypatch.setattr(cli.workflows, "register_commands", lambda add_command: None)

    parser = cli.build_parser()
    path_file = tmp_path / "upload.bin"
    path_file.write_bytes(b"x")
    for route in routes:
        argv = list(route.command)
        for str_name in http.path_variable_names(route.path):
            str_value = (route.action_choices[0] if str_name == "action"
                         and route.action_choices else f"{str_name}-value")
            argv.extend([http.path_option(str_name), str_value])
        if route.body == "binary":
            argv.extend(["--input", str(path_file)])
        args = parser.parse_args(argv)
        assert callable(args.handler), route.command

    # action_choices 是固定取值，非法 action 在解析阶段就被拒绝。
    with pytest.raises(SystemExit):
        parser.parse_args([
            "quality", "action", "--id", "pkg", "--episode", "0",
            "--action", "bogus"])


def test_get_query_duplicates_project_header_and_read_retry(fake_session, fake_transport,
                                                            capsys):
    _FakeTransport.queue.append(_FakeResponse(body=b'{"items":[],"next_cursor":null}'))
    route = _route(command=("collection", "list"), path="/v1/collection-tasks")
    rc = http.run_route(route, _args(query=["limit=10", "limit=20"],
                                     request_id="rid-1"))
    assert rc == 0
    call = _call(fake_transport)
    assert call["opt_params"] == [("limit", "10"), ("limit", "20")]
    assert call["map_headers"]["X-Project-ID"] == fake_session.project
    assert call["map_headers"]["X-Request-ID"] == "rid-1"
    assert call["b_retry"] is True
    assert json.loads(capsys.readouterr().out) == {"items": [], "next_cursor": None}


def test_write_none_body_no_retry_and_idempotency(fake_session, fake_transport):
    _FakeTransport.queue.append(_FakeResponse(body=b'{"deleted":true}'))
    route = _route(command=("uploads", "delete"), method="DELETE",
                   path="/v1/uploads/{id}", body="none", response="json")
    rc = http.run_route(route, _args(path_id="abc", idempotency_key="key-1"))
    assert rc == 0
    call = _call(fake_transport)
    assert call["opt_json"] is None
    assert call["body"] is None
    assert call["b_retry"] is False
    assert call["map_headers"]["Idempotency-Key"] == "key-1"

    # 缺省幂等键在本次调用内生成，且是可打印 ASCII。
    _FakeTransport.queue.append(_FakeResponse(body=b"{}"))
    http.run_route(route, _args(path_id="abc"))
    str_key = fake_transport.instances[-1].calls[0]["map_headers"]["Idempotency-Key"]
    assert str_key.startswith("sp-") and str_key.isprintable()


def test_delete_annotation_release_uses_body_kind(fake_session, fake_transport, tmp_path):
    path_body = tmp_path / "release.json"
    path_body.write_text('{"lease_token":"lease-1"}', encoding="utf-8")
    os.chmod(path_body, 0o600)
    _FakeTransport.queue.append(_FakeResponse(status_code=204, body=b""))
    route = _route(
        command=("annotation", "release"), method="DELETE",
        path="/v1/packages/{id}/annotation/episodes/{episode}/claim",
        body="json", response="json")
    rc = http.run_route(route, _args(
        path_id="pkg", path_episode="0", body_file=str(path_body)))
    assert rc == 0
    assert _call(fake_transport)["opt_json"] == {"lease_token": "lease-1"}


def test_path_percent_encoding_and_structure_rejection(fake_session, fake_transport):
    route = _route(command=("packages", "version"),
                   path="/v1/packages/{id}/versions/{version}")
    _FakeTransport.queue.append(_FakeResponse(body=b"{}"))
    rc = http.run_route(route, _args(path_id="a b中文", path_version="1"))
    assert rc == 0
    assert _call(fake_transport)["path"] == "/v1/packages/a%20b%E4%B8%AD%E6%96%87/versions/1"

    for str_bad in ("a/b", "a\\b", "..", ".", "a\x00b", "a\nb"):
        with pytest.raises(http.HttpCliError):
            http.run_route(route, _args(path_id=str_bad, path_version="1"))
    assert len(fake_transport.instances) == 1


def test_json_body_rejects_duplicate_keys_and_nonfinite(fake_transport, tmp_path):
    route = _route(command=("package", "create"), method="POST",
                   path="/v1/packages", body="json", response="json")

    path_dup = tmp_path / "dup.json"
    path_dup.write_text('{"outer":{"a":1,"a":2}}', encoding="utf-8")
    with pytest.raises(http.HttpCliError):
        http.run_route(route, _args(body_file=str(path_dup)))

    for str_bad in ('{"value":NaN}', '{"value":Infinity}', '{"value":-Infinity}'):
        path_bad = tmp_path / "bad.json"
        path_bad.write_text(str_bad, encoding="utf-8")
        with pytest.raises(http.HttpCliError):
            http.run_route(route, _args(body_file=str(path_bad)))
    assert fake_transport.instances == []

    # 强制私有的管理正文使用同一严格解码器。
    path_private = tmp_path / "users.json"
    path_private.write_text(
        '{"username":"u","password":"p","nested":{"x":1,"x":2}}',
        encoding="utf-8")
    os.chmod(path_private, 0o600)
    route_admin = _route(command=("admin", "user", "create"), method="POST",
                         path="/v1/admin/users", body="json", response="json")
    with pytest.raises(http.HttpCliError):
        http.run_route(route_admin, _args(body_file=str(path_private)))
    assert fake_transport.instances == []


def test_reserved_literal_ids_rejected_before_network(fake_session, fake_transport):
    route_upload = _route(command=("upload", "get"),
                          path="/v1/uploads/{id}", response="json")
    with pytest.raises(http.HttpCliError):
        http.run_route(route_upload, _args(path_id="options"))

    route_collection = _route(command=("collection", "get"),
                              path="/v1/collection-tasks/{id}", response="json")
    with pytest.raises(http.HttpCliError):
        http.run_route(route_collection, _args(path_id="capability"))

    route_ai = _route(command=("ai", "task-get"),
                      path="/v1/ai-tasks/{id}", response="json")
    with pytest.raises(http.HttpCliError):
        http.run_route(route_ai, _args(path_id="next-qc"))
    assert fake_transport.instances == []

    # 只拒绝精确的保留字；合法风格的 ID 仍会送到网络层。
    _FakeTransport.queue.append(_FakeResponse(body=b"{}"))
    assert http.run_route(route_upload, _args(path_id="options-x")) == 0
    assert _call(fake_transport)["path"] == "/v1/uploads/options-x"


def test_binary_upload_hash_and_content_length(fake_session, fake_transport, tmp_path):
    path_input = tmp_path / "part.bin"
    path_input.write_bytes(b"hello")
    _FakeTransport.queue.append(_FakeResponse(body=b'{"number":0}'))
    route = _route(command=("uploads", "part"), method="PUT",
                   path="/v1/uploads/{id}/parts/{number}",
                   body="binary", response="json")
    rc = http.run_route(route, _args(
        path_id="up", path_number="0", input=str(path_input)))
    assert rc == 0
    call = _call(fake_transport)
    assert call["body"] == b"hello"
    assert call["map_headers"]["X-Content-SHA256"] == hashlib.sha256(b"hello").hexdigest()
    assert call["map_headers"]["Content-Length"] == "5"
    assert call["map_headers"]["Content-Type"] == "application/octet-stream"
    assert call["b_retry"] is False


def test_private_secret_output_requires_owner_controlled_parent(fake_session, fake_transport,
                                                              tmp_path):
    path_shared = tmp_path / "shared"
    path_shared.mkdir()
    os.chmod(path_shared, 0o777)

    route_secret = _route(
        command=("annotation", "claim"), method="POST",
        path="/v1/packages/{id}/annotation/episodes/{episode}/claim",
        body="json", response="json", secret_output=True)
    with pytest.raises(http.HttpCliError):
        http.run_route(route_secret, _args(
            path_id="pkg", path_episode="0",
            secret_output=str(path_shared / "claim.json")))
    assert fake_transport.instances == []

    # 非秘密二进制下载仍允许用户选择的共享目录；只对一次性秘密要求独占父目录。
    route_blob = _route(command=("blob", "get"), path="/v1/blobs/{id}",
                        response="binary")
    _FakeTransport.queue.append(_FakeResponse(body=b"non-secret"))
    assert http.run_route(route_blob, _args(
        path_id="b", output=str(path_shared / "blob.bin"))) == 0
    assert (path_shared / "blob.bin").read_bytes() == b"non-secret"


def test_private_missing_stage_after_error_reports_failure_without_fake_path(
        fake_session, fake_transport, tmp_path, monkeypatch):
    path_secret = tmp_path / "claim.json"
    _FakeTransport.queue.append(_FakeResponse(body=b'{"lease_token":"KEEP-ME"}'))
    route = _route(
        command=("annotation", "claim"), method="POST",
        path="/v1/packages/{id}/annotation/episodes/{episode}/claim",
        body="json", response="json", secret_output=True)

    def fake_install(n_fd_src, n_fd_dst, path_partial, path_dest):
        # 模拟 link 后目录 fsync 失败：暂存已被移走，目标可能存在但 durability 未确认。
        os.unlink(path_partial.name, dir_fd=n_fd_src)
        n_fd = os.open(path_dest.name, os.O_CREAT | os.O_EXCL | os.O_WRONLY,
                       0o600, dir_fd=n_fd_dst)
        os.write(n_fd, b"LANDED-BUT-DURABILITY-UNKNOWN")
        os.close(n_fd)
        raise OSError("simulated post-link fsync failure")

    monkeypatch.setattr(http.client_state, "_install_no_clobber", fake_install)
    with pytest.raises(http.HttpCliError) as exc_info:
        http.run_route(route, _args(
            path_id="pkg", path_episode="0", secret_output=str(path_secret)))
    str_error = str(exc_info.value)
    assert ".claim.json." not in str_error
    assert "未确认发布成功" in str_error
    # 不删除可能已落地的目标；也不伪造一个不存在的恢复路径。
    assert path_secret.read_bytes() == b"LANDED-BUT-DURABILITY-UNKNOWN"
    assert not list(tmp_path.glob(".claim.json.*.tmp"))


def test_secret_output_claim_full_private_json(fake_session, fake_transport, tmp_path,
                                              capsys):
    path_secret = tmp_path / "claim.json"
    _FakeTransport.queue.append(_FakeResponse(
        body=b'{"lease_token":"SECRET-LEASE","draft":[]}'))
    route = _route(
        command=("annotation", "claim"), method="POST",
        path="/v1/packages/{id}/annotation/episodes/{episode}/claim",
        body="json", response="json", secret_output=True)
    rc = http.run_route(route, _args(
        path_id="pkg", path_episode="0", secret_output=str(path_secret)))
    assert rc == 0
    assert capsys.readouterr().out == ""
    assert path_secret.read_bytes() == b'{"lease_token":"SECRET-LEASE","draft":[]}'
    assert stat.S_IMODE(os.stat(path_secret).st_mode) == 0o600

    # 已存在的目标在联网前被拒绝，不会覆盖上一份租约。
    with pytest.raises(http.HttpCliError):
        http.run_route(route, _args(
            path_id="pkg", path_episode="0", secret_output=str(path_secret)))
    assert len(fake_transport.instances[0].calls) == 1


def test_secret_output_existing_prevents_request(fake_session, fake_transport, tmp_path):
    path_secret = tmp_path / "token"
    path_secret.write_text("old", encoding="utf-8")
    route = _route(
        command=("annotation", "claim"), method="POST",
        path="/v1/packages/{id}/annotation/episodes/{episode}/claim",
        body="json", response="json", secret_output=True)
    with pytest.raises(http.HttpCliError):
        http.run_route(route, _args(
            path_id="pkg", path_episode="0", secret_output=str(path_secret)))
    assert fake_transport.instances == []


def test_secret_publish_collision_preserves_sentinel_and_stage(fake_session, fake_transport,
                                                             tmp_path, capsys):
    path_secret = tmp_path / "claim.json"
    by_sentinel = b"OTHER-PROCESS-WON"

    def _collision() -> None:
        # 响应已成功返回后，另一个进程抢先创建目标文件。
        path_secret.write_bytes(by_sentinel)

    _FakeTransport.queue.append(_FakeResponse(
        body=b'{"lease_token":"KEEP-ME"}', on_content=_collision))
    route = _route(
        command=("annotation", "claim"), method="POST",
        path="/v1/packages/{id}/annotation/episodes/{episode}/claim",
        body="json", response="json", secret_output=True)

    with pytest.raises(http.HttpCliError) as exc_info:
        http.run_route(route, _args(
            path_id="pkg", path_episode="0", secret_output=str(path_secret)))
    # 别人创建的目标文件原样保留，绝不覆盖/删除。
    assert path_secret.read_bytes() == by_sentinel
    # 本次签发成功的完整凭据留在私有阶段，并报告可恢复路径。
    assert "保留在" in str(exc_info.value)
    v_stages = list(tmp_path.glob(".claim.json.*.tmp"))
    assert v_stages
    assert v_stages[0].read_bytes() == b'{"lease_token":"KEEP-ME"}'
    assert stat.S_IMODE(os.stat(v_stages[0]).st_mode) == 0o600
    assert capsys.readouterr().out == ""


def test_protected_json_file_permissions_and_stdin(fake_session, fake_transport,
                                                  tmp_path, monkeypatch):
    route = _route(command=("admin", "users", "create"), method="POST",
                   path="/v1/admin/users", body="json", response="json")
    path_body = tmp_path / "user.json"
    path_body.write_text('{"username":"alice","password":"pw"}', encoding="utf-8")
    os.chmod(path_body, 0o644)
    with pytest.raises(http.HttpCliError):
        http.run_route(route, _args(body_file=str(path_body)))
    assert fake_transport.instances == []

    os.chmod(path_body, 0o600)
    _FakeTransport.queue.append(_FakeResponse(body=b'{"user_id":"u"}'))
    http.run_route(route, _args(body_file=str(path_body)))
    assert _call(fake_transport)["opt_json"] == {"username": "alice", "password": "pw"}

    # stdin 视为受保护输入。
    _FakeTransport.queue.append(_FakeResponse(body=b'{"user_id":"u"}'))
    monkeypatch.setattr(sys, "stdin", io.StringIO('{"username":"bob","password":"pw"}'))
    http.run_route(route, _args(body_file="-"))
    assert fake_transport.instances[-1].calls[0]["opt_json"] == {
        "username": "bob", "password": "pw"}


def test_binary_output_no_clobber_and_304(fake_session, fake_transport, tmp_path):
    route = _route(command=("files", "blob"), path="/v1/blobs/{id}",
                   response="binary")
    path_existing = tmp_path / "existing.bin"
    path_existing.write_bytes(b"keep")
    with pytest.raises(http.HttpCliError):
        http.run_route(route, _args(path_id="b", output=str(path_existing)))
    assert fake_transport.instances == []

    path_output = tmp_path / "new.bin"
    _FakeTransport.queue.append(_FakeResponse(
        status_code=304, body=b"", headers={"ETag": '"abc"'}))
    rc = http.run_route(route, _args(path_id="b", output=str(path_output)))
    assert rc == 0
    assert not path_output.exists()

    _FakeTransport.queue.append(_FakeResponse(body=b"blob-bytes"))
    rc = http.run_route(route, _args(path_id="b", output=str(path_output)))
    assert rc == 0
    assert path_output.read_bytes() == b"blob-bytes"


def test_readiness_503_diagnostic_and_no_retry(fake_session, fake_transport, capsys):
    from sp_client.errors import SpUnavailableError

    js_ready = {
        "status": "unavailable", "database": False, "storage": True,
        "database_detail": "node_not_member", "storage_detail": "ok",
        "disk_free_ratio": None,
    }
    _FakeTransport.queue.append(SpUnavailableError(
        "GET /health/ready 失败: " + json.dumps(js_ready), opt_status=503,
        opt_payload=js_ready))
    route = _route(command=("health", "ready"), path="/health/ready")
    rc = http.run_route(route, _args())
    assert rc == 1
    assert _call(fake_transport)["b_retry"] is False
    assert json.loads(capsys.readouterr().out) == js_ready


def test_metrics_uses_metrics_token_not_account(fake_session, fake_transport,
                                                tmp_path, monkeypatch, capsys):
    path_token = tmp_path / "metrics.token"
    path_token.write_text("m" * 32, encoding="utf-8")
    os.chmod(path_token, 0o600)

    def fail_open(args):
        raise AssertionError("metrics 不得打开账号会话")

    monkeypatch.setattr(session, "open_session", fail_open)
    _FakeTransport.queue.append(_FakeResponse(body=b"# metrics\n"))
    route = _route(command=("ops", "metrics"), path="/metrics", response="text")
    rc = http.run_route(route, _args(metrics_token_file=str(path_token)))
    assert rc == 0
    assert fake_transport.instances[0].token == "m" * 32
    assert _call(fake_transport)["b_retry"] is False
    assert capsys.readouterr().out == "# metrics\n"


def test_health_live_sends_no_account_token(fake_session, fake_transport):
    _FakeTransport.queue.append(_FakeResponse(body=b'{"status":"ok"}'))
    route = _route(command=("health", "live"), path="/health/live")
    assert http.run_route(route, _args()) == 0
    assert fake_transport.instances[0].token is None
    assert _call(fake_transport)["b_retry"] is False


def test_ai_credential_first_success_and_replay(fake_session, fake_transport, tmp_path,
                                                capsys):
    str_token = "a" * 128
    js_public = {
        "session_digest": "d" * 64,
        "credential_generation": "2",
        "scope": "annotation",
    }
    path_secret = tmp_path / "ai-session"
    _FakeTransport.queue.append(_FakeResponse(
        body=json.dumps({**js_public, "token": str_token}).encode()))
    route = _route(
        command=("admin", "ai", "credential"), method="POST",
        path="/v1/admin/ai-workers/{id}/credential",
        body="json", response="json", secret_output=True)
    rc = http.run_route(route, _args(path_id="w", secret_output=str(path_secret)))
    assert rc == 0
    assert path_secret.read_text(encoding="ascii") == str_token + "\n"
    assert stat.S_IMODE(os.stat(path_secret).st_mode) == 0o600
    js_stdout = json.loads(capsys.readouterr().out)
    assert js_stdout == js_public
    assert "token" not in js_stdout

    # 幂等重放：响应无 token；不创建空秘密文件，stdout 仍是安全元数据，退出非零。
    path_replay = tmp_path / "ai-session-replay"
    _FakeTransport.queue.append(_FakeResponse(body=json.dumps(js_public).encode()))
    rc = http.run_route(route, _args(path_id="w", secret_output=str(path_replay)))
    assert rc == 1
    assert not path_replay.exists()
    assert json.loads(capsys.readouterr().out) == js_public


def test_safe_error_text_constrains_untrusted_fields():
    from sp_client.errors import SpAuthError

    exc = SpAuthError(
        "RAW-SECRET-BODY", opt_code="forbidden\nInjected",
        opt_status=403, opt_request_id="rid\nSECRET")
    str_text = http.safe_error_text(exc)
    assert "RAW-SECRET-BODY" not in str_text
    assert "\n" not in str_text
    assert "status=403" in str_text

    safe = SpAuthError("ignored", opt_code="forbidden", opt_status=403,
                       opt_request_id="rid-123")
    assert http.safe_error_text(safe) == "请求失败：status=403 code=forbidden request_id=rid-123"


class _WireHandler(BaseHTTPRequestHandler):
    def _handle(self) -> None:
        n_length = int(self.headers.get("Content-Length", "0") or 0)
        by_body = self.rfile.read(n_length) if n_length else b""
        self.server.records.append({
            "method": self.command,
            "path": self.path,
            "headers": dict(self.headers),
            "body": by_body,
        })
        if self.path.startswith("/health/ready"):
            js_ready = {
                "status": "unavailable", "database": False, "storage": True,
                "database_detail": "node_not_member:" + ("x" * 400),
                "storage_detail": "ok",
                "disk_free_ratio": None,
            }
            by_response = json.dumps(js_ready).encode()
            self.send_response(503)
        else:
            by_response = b'{"ok":true}'
            self.send_response(200)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(by_response)))
        self.end_headers()
        self.wfile.write(by_response)

    do_GET = _handle
    do_PUT = _handle

    def log_message(self, *args) -> None:
        return None


def test_real_local_wire_json_and_binary(monkeypatch, tmp_path, capsys):
    server = ThreadingHTTPServer(("127.0.0.1", 0), _WireHandler)
    server.records = []
    thread = threading.Thread(target=server.serve_forever, daemon=True)
    thread.start()
    try:
        str_endpoint = f"http://127.0.0.1:{server.server_address[1]}"
        monkeypatch.setattr(session, "endpoint", lambda args: str_endpoint)
        monkeypatch.setattr(session, "read_private_text", _strict_read_private)
        monkeypatch.setattr(session, "make_transport", _real_make_transport,
                            raising=False)

        @contextlib.contextmanager
        def open_session(args):
            yield SimpleNamespace(endpoint=str_endpoint, token="wire-token",
                                  project="p" * 32)

        monkeypatch.setattr(session, "open_session", open_session)

        route_json = _route(command=("summary",), path="/v1/summary")
        assert http.run_route(route_json, _args(
            query=["limit=2", "limit=3"])) == 0
        record_json = server.records[-1]
        assert record_json["method"] == "GET"
        assert record_json["path"] == "/v1/summary?limit=2&limit=3"
        assert json.loads(capsys.readouterr().out) == {"ok": True}

        path_input = tmp_path / "part.bin"
        path_input.write_bytes(b"wire-bytes")
        route_bin = _route(command=("uploads", "part"), method="PUT",
                           path="/v1/uploads/{id}/parts/{number}",
                           body="binary", response="json")
        assert http.run_route(route_bin, _args(
            path_id="up", path_number="3", input=str(path_input))) == 0
        record_bin = server.records[-1]
        assert record_bin["method"] == "PUT"
        assert record_bin["body"] == b"wire-bytes"
        assert record_bin["headers"]["X-Content-SHA256"] == \
            hashlib.sha256(b"wire-bytes").hexdigest()
        assert record_bin["headers"]["Content-Length"] == "10"
    finally:
        server.shutdown()
        server.server_close()
        thread.join(timeout=5)


def test_real_readiness_503_payload_is_not_truncated(monkeypatch, capsys):
    server = ThreadingHTTPServer(("127.0.0.1", 0), _WireHandler)
    server.records = []
    thread = threading.Thread(target=server.serve_forever, daemon=True)
    thread.start()
    try:
        str_endpoint = f"http://127.0.0.1:{server.server_address[1]}"
        monkeypatch.setattr(session, "endpoint", lambda args: str_endpoint)
        monkeypatch.setattr(session, "make_transport", _real_make_transport,
                            raising=False)
        route = _route(command=("status", "ready"), path="/health/ready")
        assert http.run_route(route, _args()) == 1
        js_ready = json.loads(capsys.readouterr().out)
        assert js_ready["status"] == "unavailable"
        assert js_ready["database"] is False
        assert len(js_ready["database_detail"]) > 200
        assert js_ready["database_detail"].startswith("node_not_member:")
    finally:
        server.shutdown()
        server.server_close()
        thread.join(timeout=5)


def test_head_accepts_range_headers_and_offline_dispatch_slices_group(monkeypatch):
    # HEAD 与对应二进制 GET 接受相同的条件请求参数。
    parser = cli.build_parser()
    args = parser.parse_args([
        "blob", "head", "--id", "blob-id",
        "--range", "bytes=0-9", "--if-none-match", '"etag"'])
    assert callable(args.handler)
    assert args.range == "bytes=0-9"
    assert args.if_none_match == '"etag"'

    # 根解析器禁止选项缩写。
    with pytest.raises(SystemExit):
        parser.parse_args(["status", "live", "--endp", "http://127.0.0.1"])
    # metrics 不属于 Range/条件请求契约。
    with pytest.raises(SystemExit):
        parser.parse_args(["status", "metrics", "--range", "bytes=0-1"])

    v_seen = []

    def run_worker(v_argv):
        v_seen.extend(v_argv)
        return 7

    monkeypatch.setattr(cli.offline, "run_worker", run_worker)
    assert cli.main(["worker", "ai", "--session-file", "x"]) == 7
    assert v_seen == ["ai", "--session-file", "x"]
