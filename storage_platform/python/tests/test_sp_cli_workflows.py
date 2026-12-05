"""Unit tests for the online workflow convenience commands."""

from __future__ import annotations

import argparse
import contextlib
import io
import json
import os
from pathlib import Path
from types import SimpleNamespace

import pytest

from sp_admin.feedback import FeedbackError
from sp_client.errors import SpApiError

from sp_cli import workflows

k_endpoint = "https://platform.example"
k_token = "session-token-value"
k_project = "p" * 32


def _install_session(monkeypatch, *, project=k_project):
    session_state = SimpleNamespace(
        endpoint=k_endpoint, token=k_token, project=project, pending_project=None)

    @contextlib.contextmanager
    def _open_session(_args):
        yield session_state

    monkeypatch.setattr(workflows.cli_session, "open_session", _open_session)
    return session_state


@pytest.fixture()
def fake_clients(monkeypatch):
    created = []

    class _FakeClient:
        def __init__(self, endpoint, token, *, str_project="", path_state_dir=None):
            self.endpoint = endpoint
            self.token = token
            self.project = str_project or ""
            self.path_state_dir = path_state_dir
            self.closed = False

        def close(self):
            self.closed = True

    def _make_client(endpoint, token, *, str_project="", path_state_dir=None):
        client = _FakeClient(endpoint, token, str_project=str_project,
                             path_state_dir=path_state_dir)
        created.append(client)
        return client

    monkeypatch.setattr(workflows.cli_session, "make_client", _make_client,
                        raising=False)
    return created


def _call(handler, **kwargs):
    args = argparse.Namespace(**kwargs)
    out = io.StringIO()
    err = io.StringIO()
    with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
        code = handler(args)
    return code, out.getvalue(), err.getvalue()


class _RecordingAddCommand:
    def __init__(self):
        self.parsers = {}

    def __call__(self, command, help_text):
        parser = argparse.ArgumentParser()
        self.parsers[tuple(command)] = parser
        return parser


def _option_strings(parser):
    return {
        option
        for action in parser._actions
        for option in getattr(action, "option_strings", ())
    }


def test_register_commands_exposes_only_session_workflows() -> None:
    add_command = _RecordingAddCommand()
    workflows.register_commands(add_command)

    assert set(add_command.parsers) == {
        ("collection", "publish-capture"),
        ("feedback", "receive"),
        ("feedback", "migrate-pins"),
    }
    for parser in add_command.parsers.values():
        assert callable(parser.get_default("handler"))
        options = _option_strings(parser)
        # The online tree reuses the shared session; legacy token flags are not
        # re-exposed and endpoint/project are not overridable per command.
        assert "--token" not in options
        assert "--token-file" not in options
        assert "--endpoint" not in options
        assert "--project" not in options
        assert "--json" not in options  # workflow commands always emit JSON

    publish = add_command.parsers[("collection", "publish-capture")]
    assert "--input" in _option_strings(publish)
    assert "--state-dir" in _option_strings(publish)
    assert publish.get_default("recovery_ttl_seconds") == 86400

    receive = add_command.parsers[("feedback", "receive")]
    assert "--input" in _option_strings(receive)
    assert "--received-by" in _option_strings(receive)
    assert "--handed-over-by" in _option_strings(receive)
    assert "--skip-lineage" in _option_strings(receive)
    assert "--state-dir" in _option_strings(receive)

    migrate = add_command.parsers[("feedback", "migrate-pins")]
    assert "--apply" in _option_strings(migrate)
    assert "--state-dir" in _option_strings(migrate)


def _install_open_session_spy(monkeypatch):
    opened = []

    @contextlib.contextmanager
    def _open_session(_args):
        opened.append(True)
        yield SimpleNamespace(endpoint=k_endpoint, token=k_token,
                              project=k_project, pending_project=None)

    monkeypatch.setattr(workflows.cli_session, "open_session", _open_session)
    return opened


def test_receive_rejects_state_inside_input_before_client_or_session(
        monkeypatch, tmp_path, fake_clients) -> None:
    path_input = tmp_path / "batch"
    path_input.mkdir()
    path_state_dir = path_input / "inner"
    opened = _install_open_session_spy(monkeypatch)
    called = []
    monkeypatch.setattr(workflows, "receive_feedback",
                        lambda *args, **kwargs: called.append(True) or {})

    code, out, err = _call(
        workflows.cmd_feedback_receive,
        input=str(path_input),
        state_dir=str(path_state_dir),
        received_by="receiver",
        handed_over_by="handover",
    )

    assert code == 2
    assert out == ""
    assert "--state-dir 不能在反馈输入目录内" in err
    assert opened == []
    assert fake_clients == []
    assert called == []
    assert not path_state_dir.exists()


def test_receive_rejects_input_inside_state_before_client_or_session(
        monkeypatch, tmp_path, fake_clients) -> None:
    path_state_dir = tmp_path / "state"
    path_state_dir.mkdir()
    path_input = path_state_dir / "batch"
    path_input.mkdir()
    opened = _install_open_session_spy(monkeypatch)
    called = []
    monkeypatch.setattr(workflows, "receive_feedback",
                        lambda *args, **kwargs: called.append(True) or {})

    code, out, err = _call(
        workflows.cmd_feedback_receive,
        input=str(path_input),
        state_dir=str(path_state_dir),
        received_by="receiver",
        handed_over_by="handover",
    )

    assert code == 2
    assert out == ""
    assert "反馈输入目录不能在 --state-dir 内" in err
    assert opened == []
    assert fake_clients == []
    assert called == []
    assert not (path_state_dir / "sp_client").exists()


def test_publish_capture_rejects_state_inside_input_before_client_or_session(
        monkeypatch, tmp_path, fake_clients) -> None:
    path_input = tmp_path / "capture"
    path_input.mkdir()
    path_state_dir = path_input / "inner"
    opened = _install_open_session_spy(monkeypatch)
    called = []
    monkeypatch.setattr(workflows, "publish_capture",
                        lambda *args, **kwargs: called.append(True) or {})

    code, out, err = _call(
        workflows.cmd_collection_publish_capture,
        input=str(path_input),
        state_dir=str(path_state_dir),
        recovery_ttl_seconds=1,
    )

    assert code == 2
    assert out == ""
    assert "--state-dir 不能在采集输入目录内" in err
    assert opened == []
    assert fake_clients == []
    assert called == []
    assert not path_state_dir.exists()


def test_publish_capture_rejects_input_inside_state_before_client_or_session(
        monkeypatch, tmp_path, fake_clients) -> None:
    path_state_dir = tmp_path / "state"
    path_state_dir.mkdir()
    path_input = path_state_dir / "capture"
    path_input.mkdir()
    opened = _install_open_session_spy(monkeypatch)
    called = []
    monkeypatch.setattr(workflows, "publish_capture",
                        lambda *args, **kwargs: called.append(True) or {})

    code, out, err = _call(
        workflows.cmd_collection_publish_capture,
        input=str(path_input),
        state_dir=str(path_state_dir),
        recovery_ttl_seconds=1,
    )

    assert code == 2
    assert out == ""
    assert "采集输入目录不能在 --state-dir 内" in err
    assert opened == []
    assert fake_clients == []
    assert called == []
    assert not (path_state_dir / "sp_client").exists()


def test_publish_capture_preserves_state_symlink_rejection(
        monkeypatch, tmp_path, fake_clients) -> None:
    path_input = tmp_path / "capture"
    path_input.mkdir()
    path_state_real = tmp_path / "real-state"
    path_state_real.mkdir()
    path_state_link = tmp_path / "state-link"
    path_state_link.symlink_to(path_state_real, target_is_directory=True)
    opened = _install_open_session_spy(monkeypatch)
    called = []
    monkeypatch.setattr(workflows, "publish_capture",
                        lambda *args, **kwargs: called.append(True) or {})

    code, out, err = _call(
        workflows.cmd_collection_publish_capture,
        input=str(path_input),
        state_dir=str(path_state_link),
        recovery_ttl_seconds=1,
    )

    assert code == 2
    assert out == ""
    assert "符号链接" in err
    assert opened == []
    assert fake_clients == []
    assert called == []
    assert not (path_state_real / "sp_client").exists()


def test_publish_capture_delegates_with_session_and_legacy_cache(
        monkeypatch, tmp_path, fake_clients) -> None:
    _install_session(monkeypatch)
    path_input = tmp_path / "capture"
    path_input.mkdir()
    path_state_dir = tmp_path / "state"
    captured = {}

    def fake_publish(path_arg, state_arg, *, opt_client=None,
                     str_endpoint=None, str_project=None,
                     n_recovery_ttl_seconds=86400):
        captured["input"] = path_arg
        captured["state_dir"] = state_arg
        captured["client"] = opt_client
        captured["endpoint"] = str_endpoint
        captured["project"] = str_project
        captured["ttl"] = n_recovery_ttl_seconds
        return {"valid": True, "transfer_id": "transfer-1", "artifact": {"package_id": "pkg"}}

    monkeypatch.setattr(workflows, "publish_capture", fake_publish)

    code, out, err = _call(
        workflows.cmd_collection_publish_capture,
        input=str(path_input),
        state_dir=str(path_state_dir),
        recovery_ttl_seconds=17,
    )

    assert code == 0
    assert err == ""
    assert json.loads(out)["transfer_id"] == "transfer-1"
    assert captured["input"] == path_input.resolve()
    assert captured["state_dir"] == path_state_dir.resolve()
    assert captured["endpoint"] == k_endpoint
    assert captured["project"] == k_project
    assert captured["ttl"] == 17
    client = fake_clients[0]
    assert captured["client"] is client
    assert client.token == k_token
    assert client.endpoint == k_endpoint
    assert client.project == k_project
    assert client.path_state_dir == str(path_state_dir.resolve() / "sp_client")
    assert client.closed is True


def test_receive_feedback_delegates_scope_and_skip_lineage(
        monkeypatch, tmp_path, fake_clients) -> None:
    _install_session(monkeypatch)
    path_input = tmp_path / "batch"
    path_input.mkdir()
    path_state_dir = tmp_path / "state"
    captured = {}

    def fake_receive(path_arg, state_arg, *, client, received_by,
                     handed_over_by, register_lineage=True):
        captured.update({
            "input": path_arg,
            "state_dir": state_arg,
            "client": client,
            "received_by": received_by,
            "handed_over_by": handed_over_by,
            "register_lineage": register_lineage,
        })
        return {"batch_status": "complete", "retry_required": False}

    monkeypatch.setattr(workflows, "receive_feedback", fake_receive)

    code, out, _ = _call(
        workflows.cmd_feedback_receive,
        input=str(path_input),
        state_dir=str(path_state_dir),
        received_by="receiver",
        handed_over_by="handover",
        skip_lineage=True,
    )

    assert code == 0
    assert json.loads(out)["batch_status"] == "complete"
    assert captured["input"] == path_input.resolve()
    assert captured["state_dir"] == path_state_dir.resolve()
    assert captured["received_by"] == "receiver"
    assert captured["handed_over_by"] == "handover"
    assert captured["register_lineage"] is False
    client = fake_clients[0]
    assert captured["client"] is client
    assert client.path_state_dir == str(path_state_dir.resolve() / "sp_client")
    assert client.closed is True


@pytest.mark.parametrize(
    ("report", "expected_code"),
    [
        ({"batch_status": "complete", "retry_required": False}, 0),
        ({"batch_status": "partial", "retry_required": False}, 1),
        ({"batch_status": "rejected", "retry_required": False}, 1),
        ({"batch_status": "complete", "retry_required": True}, 1),
    ],
)
def test_receive_feedback_preserves_legacy_status_exit(
        monkeypatch, tmp_path, fake_clients, report, expected_code) -> None:
    _install_session(monkeypatch)
    (tmp_path / "batch").mkdir()
    monkeypatch.setattr(workflows, "receive_feedback",
                        lambda *args, **kwargs: dict(report))

    code, out, _ = _call(
        workflows.cmd_feedback_receive,
        input=str(tmp_path / "batch"),
        state_dir=str(tmp_path / "state"),
        received_by="receiver",
        handed_over_by="handover",
        skip_lineage=False,
    )
    assert code == expected_code
    assert json.loads(out) == report


def test_receive_feedback_requires_selected_project(
        monkeypatch, tmp_path, fake_clients) -> None:
    _install_session(monkeypatch, project=None)
    called = []
    monkeypatch.setattr(workflows, "receive_feedback",
                        lambda *args, **kwargs: called.append(True) or {})
    (tmp_path / "batch").mkdir()

    code, out, err = _call(
        workflows.cmd_feedback_receive,
        input=str(tmp_path / "batch"),
        state_dir=str(tmp_path / "state"),
        received_by="receiver",
        handed_over_by="handover",
    )

    assert code == 2
    assert out == ""
    assert "no project selected" in err
    assert called == []
    assert fake_clients == []


def test_migrate_pins_without_apply_stays_offline(
        monkeypatch, tmp_path) -> None:
    opened = []

    @contextlib.contextmanager
    def _should_not_open(_args):
        opened.append(True)
        yield SimpleNamespace(endpoint=k_endpoint, token=k_token,
                              project=k_project, pending_project=None)

    monkeypatch.setattr(workflows.cli_session, "open_session", _should_not_open)

    code, out, err = _call(
        workflows.cmd_feedback_migrate_pins,
        state_dir=str(tmp_path / "state"),
        apply=False,
    )

    assert code == 2
    assert out == ""
    assert "sp offline feedback migrate-pins" in err
    assert opened == []


@pytest.mark.parametrize(
    ("report", "expected_code"),
    [
        ({"valid": True, "counts": {"pins": 1, "failed": 0}}, 0),
        ({"valid": False, "counts": {"pins": 1, "failed": 0}}, 1),
        ({"valid": True, "counts": {"pins": 0, "failed": 0}}, 1),
        ({"valid": True, "counts": {"pins": 1, "failed": 1}}, 1),
    ],
)
def test_migrate_pins_apply_delegates_and_preserves_status(
        monkeypatch, tmp_path, fake_clients, report, expected_code) -> None:
    _install_session(monkeypatch)
    path_state_dir = tmp_path / "legacy-state"
    path_state_dir.mkdir()
    captured = {}

    def fake_migrate(path_arg, *, str_endpoint, str_project, opt_client=None,
                     apply=False):
        captured.update({
            "state_dir": path_arg,
            "endpoint": str_endpoint,
            "project": str_project,
            "client": opt_client,
            "apply": apply,
            "cache": Path(opt_client.path_state_dir),
        })
        assert Path(opt_client.path_state_dir).is_dir()
        return dict(report)

    monkeypatch.setattr(workflows, "migrate_feedback_pins", fake_migrate)

    code, out, err = _call(
        workflows.cmd_feedback_migrate_pins,
        state_dir=str(path_state_dir),
        apply=True,
    )

    assert code == expected_code
    assert err == ""
    assert json.loads(out) == report
    assert captured["state_dir"] == path_state_dir.resolve()
    assert captured["endpoint"] == k_endpoint
    assert captured["project"] == k_project
    assert captured["apply"] is True
    client = fake_clients[0]
    assert captured["client"] is client
    assert client.token == k_token
    assert client.endpoint == k_endpoint
    assert client.project == k_project
    # The SDK cache is a temporary directory outside the old state-dir.
    assert not captured["cache"].is_relative_to(path_state_dir.resolve())
    assert client.closed is True
    assert not captured["cache"].exists()


def test_admin_error_is_reported_without_cause(
        monkeypatch, tmp_path, fake_clients) -> None:
    _install_session(monkeypatch)
    (tmp_path / "capture").mkdir()

    def fake_publish(*args, **kwargs):
        error = FeedbackError("反馈目录根无效", 1)
        error.__cause__ = SpApiError("RAW TRANSPORT CAUSE", opt_status=503)
        raise error

    monkeypatch.setattr(workflows, "publish_capture", fake_publish)

    code, out, err = _call(
        workflows.cmd_collection_publish_capture,
        input=str(tmp_path / "capture"),
        state_dir=str(tmp_path / "state"),
        recovery_ttl_seconds=1,
    )
    assert code == 1
    assert out == ""
    assert "反馈目录根无效" in err
    assert "RAW TRANSPORT CAUSE" not in err


def test_unexpected_exception_and_remote_body_are_not_printed(
        monkeypatch, tmp_path, fake_clients) -> None:
    _install_session(monkeypatch)
    (tmp_path / "capture").mkdir()

    def _raise_runtime(*args, **kwargs):
        raise RuntimeError("RAW REMOTE BODY SECRET")

    monkeypatch.setattr(workflows, "publish_capture", _raise_runtime)
    code, out, err = _call(
        workflows.cmd_collection_publish_capture,
        input=str(tmp_path / "capture"),
        state_dir=str(tmp_path / "state"),
        recovery_ttl_seconds=1,
    )
    assert code == 1
    assert out == ""
    assert "RuntimeError" in err
    assert "RAW REMOTE BODY SECRET" not in err

    def _raise_sp_error(*args, **kwargs):
        raise SpApiError("RAW REMOTE BODY SECRET", opt_code="database_unavailable",
                         opt_status=503, opt_request_id="req-1")

    monkeypatch.setattr(workflows, "publish_capture", _raise_sp_error)
    code, out, err = _call(
        workflows.cmd_collection_publish_capture,
        input=str(tmp_path / "capture"),
        state_dir=str(tmp_path / "state"),
        recovery_ttl_seconds=1,
    )
    assert code == 1
    assert out == ""
    assert "status=503" in err
    assert "code=database_unavailable" in err
    assert "request_id=req-1" in err
    assert "RAW REMOTE BODY SECRET" not in err
