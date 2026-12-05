"""Online workflow convenience commands for the unified ``sp`` CLI.

These commands expose the existing production workflows from :mod:`sp_admin`
on the top-level online tree:

- ``sp collection publish-capture`` -> :func:`sp_admin.collection_capture.publish_capture`
- ``sp feedback receive`` -> :func:`sp_admin.feedback.receive_feedback`
- ``sp feedback migrate-pins --apply`` -> :func:`sp_admin.feedback.migrate_feedback_pins`

Authentication is always the shared program session from
:func:`sp_cli.session.open_session`; the legacy ``--token``/``--token-file``
flags are deliberately not re-exposed.  The SDK recovery cache stays where the
legacy workflows put it: ``<state-dir>/sp_client`` for capture/receive, and a
temporary directory outside the source state directory for pin migration.
"""

from __future__ import annotations

import contextlib
import json
import os
import sys
import tempfile
from pathlib import Path
from typing import Any, Callable, Iterator

from sp_admin.collection_capture import publish_capture
from sp_admin.common import AdminError
from sp_admin.feedback import migrate_feedback_pins, receive_feedback
from sp_client.client import StorageClient
from sp_client.errors import SpError

from . import session as cli_session
from .http import safe_error_text


@contextlib.contextmanager
def _client_scope(args: Any, path_state_dir: Path) -> Iterator[tuple[StorageClient, Any]]:
    """Yield an SDK client bound to the shared session and a private state dir."""

    with cli_session.open_session(args) as obj_session:
        str_project = cli_session.require_project(obj_session)
        client = cli_session.make_client(
            obj_session.endpoint,
            obj_session.token,
            str_project=str_project,
            path_state_dir=str(path_state_dir),
        )
        try:
            yield client, obj_session
        finally:
            client.close()


def _emit_json(js_value: Any) -> None:
    json.dump(js_value, sys.stdout, ensure_ascii=False, indent=2, sort_keys=False)
    sys.stdout.write("\n")


def _input_path(value: Any) -> Path:
    if not isinstance(value, str) or not value:
        raise cli_session.CliError("需要 --input <目录>", 2)
    path_input = Path(value).expanduser()
    if path_input.is_symlink() or not path_input.is_dir():
        raise cli_session.CliError(f"--input 不是已存在的目录: {path_input}", 2)
    return path_input.resolve()


def _publish_state_dir(args: Any) -> Path:
    str_state_dir = getattr(args, "state_dir", None)
    if not str_state_dir:
        raise cli_session.CliError("需要 --state-dir <已连接的恢复目录>", 2)
    # Keep the final component un-resolved so the existing capture tool can
    # still reject a symlink state directory; ``abspath`` only removes ``.``
    # and ``..`` components.
    path_state_dir = Path(os.path.abspath(Path(str_state_dir).expanduser()))
    if path_state_dir.is_symlink():
        raise cli_session.CliError("--state-dir 不能是符号链接", 2)
    return path_state_dir


def _feedback_state_dir(args: Any) -> Path:
    str_state_dir = getattr(args, "state_dir", None) or \
        os.environ.get("SP_FEEDBACK_STATE_DIR")
    if not str_state_dir:
        raise cli_session.CliError("需要 --state-dir 或 SP_FEEDBACK_STATE_DIR", 2)
    return Path(str_state_dir).expanduser().resolve()


def _is_within(path_child: Path, path_parent: Path) -> bool:
    try:
        path_child.relative_to(path_parent)
    except ValueError:
        return False
    return True


def _reject_input_state_overlap(path_input: Path, path_state_dir: Path,
                                str_input_label: str) -> None:
    """Fail before open_session/StorageClient can create cache files.

    The SDK's ResumeStore creates ``<state-dir>/sp_client`` in the client
    constructor.  A state directory below the read-only input (or an input
    below the state directory) would therefore mutate the verified artifact.
    """

    try:
        path_input_real = path_input.resolve()
        path_state_real = path_state_dir.resolve()
    except (OSError, RuntimeError) as exc:
        raise cli_session.CliError(
            f"无法安全比较 --input 与 --state-dir（{type(exc).__name__}）", 2) from exc
    if _is_within(path_state_real, path_input_real):
        raise cli_session.CliError(
            f"--state-dir 不能在{str_input_label}内", 2)
    if _is_within(path_input_real, path_state_real):
        raise cli_session.CliError(
            f"{str_input_label}不能在 --state-dir 内", 2)


def _admin_error_message(exc: AdminError) -> str:
    """Return the workflow's curated message; never append its cause/body."""

    str_message = str(exc).strip()
    return str_message or type(exc).__name__


def _run(fn: Callable[[Any], int], args: Any) -> int:
    try:
        return int(fn(args))
    except KeyboardInterrupt:
        print("sp: 已中断", file=sys.stderr)
        return 130
    except cli_session.CliError as exc:
        print(f"sp: {exc}", file=sys.stderr)
        return int(exc.exit_code)
    except AdminError as exc:
        print(f"sp: {_admin_error_message(exc)}", file=sys.stderr)
        return int(getattr(exc, "n_exit_code", 2))
    except SpError as exc:
        print(f"sp: {safe_error_text(exc)}", file=sys.stderr)
        return 1
    except Exception as exc:  # noqa: BLE001 - only the unexpected type is safe
        print(f"sp: 工作流失败（{type(exc).__name__}）", file=sys.stderr)
        return 1


# ---------------------------------------------------------------------------
# Command registration
# ---------------------------------------------------------------------------


def register_commands(add_command: Callable[..., Any]) -> None:
    """Register online workflow commands on the shared CLI tree."""

    p_publish = add_command(
        ("collection", "publish-capture"),
        "Verify a portable capture directory and publish its capture/return packages.")
    p_publish.add_argument("--input", required=True,
                           help="portable capture directory to verify and publish")
    p_publish.add_argument("--state-dir", dest="state_dir", required=True,
                           help="local recovery directory on the connected machine")
    p_publish.add_argument("--recovery-ttl-seconds", dest="recovery_ttl_seconds",
                           type=int, default=86400,
                           help="recovery TTL for unknown created IDs (default: 86400)")
    p_publish.set_defaults(handler=cmd_collection_publish_capture)

    p_receive = add_command(
        ("feedback", "receive"),
        "Verify and receive one online feedback batch, publishing raw and evidence packages.")
    p_receive.add_argument("--input", required=True,
                           help="feedback handover directory (read-only)")
    p_receive.add_argument("--state-dir", dest="state_dir", default=None,
                           help="local recovery/receipt directory; also SP_FEEDBACK_STATE_DIR")
    p_receive.add_argument("--received-by", dest="received_by", required=True,
                           help="operator receiving the batch")
    p_receive.add_argument("--handed-over-by", dest="handed_over_by", required=True,
                           help="operator handing over the batch")
    p_receive.add_argument("--skip-lineage", dest="skip_lineage", action="store_true",
                           help="receive evidence only; retry with the same evidence to submit lineage")
    p_receive.set_defaults(handler=cmd_feedback_receive)

    p_migrate = add_command(
        ("feedback", "migrate-pins"),
        "Adopt completed legacy raw pins with --apply; dry-run stays in `sp offline feedback migrate-pins`.")
    p_migrate.add_argument("--state-dir", dest="state_dir", default=None,
                           help="old local recovery/receipt directory; also SP_FEEDBACK_STATE_DIR")
    p_migrate.add_argument("--apply", action="store_true",
                           help="perform online adoption; without it use `sp offline feedback migrate-pins`")
    p_migrate.set_defaults(handler=cmd_feedback_migrate_pins)


# ---------------------------------------------------------------------------
# Handlers
# ---------------------------------------------------------------------------


def cmd_collection_publish_capture(args: Any) -> int:
    def _do(_args: Any) -> int:
        path_input = _input_path(getattr(_args, "input", None))
        path_state_dir = _publish_state_dir(_args)
        _reject_input_state_overlap(path_input, path_state_dir, "采集输入目录")
        n_ttl = int(getattr(_args, "recovery_ttl_seconds", 0) or 86400)
        with _client_scope(_args, path_state_dir / "sp_client") as (client, obj_session):
            js_report = publish_capture(
                path_input,
                path_state_dir,
                opt_client=client,
                str_endpoint=obj_session.endpoint,
                str_project=obj_session.project,
                n_recovery_ttl_seconds=n_ttl,
            )
        _emit_json(js_report)
        return 0

    return _run(_do, args)


def cmd_feedback_receive(args: Any) -> int:
    def _do(_args: Any) -> int:
        path_input = _input_path(getattr(_args, "input", None))
        path_state_dir = _feedback_state_dir(_args)
        _reject_input_state_overlap(path_input, path_state_dir, "反馈输入目录")
        with _client_scope(_args, path_state_dir / "sp_client") as (client, obj_session):
            js_report = receive_feedback(
                path_input,
                path_state_dir,
                client=client,
                received_by=str(getattr(_args, "received_by", "")),
                handed_over_by=str(getattr(_args, "handed_over_by", "")),
                register_lineage=not bool(getattr(_args, "skip_lineage", False)),
            )
        _emit_json(js_report)
        if js_report.get("batch_status") in ("partial", "rejected") or \
                js_report.get("retry_required"):
            return 1
        return 0

    return _run(_do, args)


def cmd_feedback_migrate_pins(args: Any) -> int:
    def _do(_args: Any) -> int:
        if not bool(getattr(_args, "apply", False)):
            raise cli_session.CliError(
                "在线 `sp feedback migrate-pins` 只执行 --apply；试运行请用 "
                "`sp offline feedback migrate-pins`（不联网、不写 state-dir）",
                2,
            )
        path_state_dir = _feedback_state_dir(_args)
        with cli_session.open_session(_args) as obj_session:
            str_project = cli_session.require_project(obj_session)
            # The SDK cache must stay outside the old state-dir: migration reads
            # that directory and must not create cache/lock files in it.
            with tempfile.TemporaryDirectory(
                    prefix="sp-feedback-migrate-client.") as str_client_state:
                client = cli_session.make_client(
                    obj_session.endpoint,
                    obj_session.token,
                    str_project=str_project,
                    path_state_dir=str_client_state,
                )
                try:
                    js_report = migrate_feedback_pins(
                        path_state_dir,
                        str_endpoint=obj_session.endpoint,
                        str_project=str_project,
                        opt_client=client,
                        apply=True,
                    )
                finally:
                    client.close()
        _emit_json(js_report)
        js_counts = js_report.get("counts") or {}
        if not js_report.get("valid") or not js_counts.get("pins"):
            return 1
        if js_counts.get("failed"):
            return 1
        return 0

    return _run(_do, args)
