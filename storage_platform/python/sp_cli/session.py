"""Operator session state, endpoint normalization and cross-process locking.

The unified ``sp`` CLI talks to an authenticated user session.  This module
owns the small amount of durable state that makes that possible:

- ``--endpoint`` / ``SP_ENDPOINT`` and ``--session-file`` /
  ``SP_CLI_SESSION_FILE`` are declared by :func:`add_global_options`;
- the endpoint is normalized to an HTTP(S) *origin* (scheme + host + port);
  userinfo, URL credentials, paths, queries and fragments are rejected;
- the persisted state contains only the opaque session token, the confirmed or
  pending project and the endpoint -- never passwords or CSRF tokens;
- a stable sidecar ``<session>.lock`` is held for the whole online operation so
  two processes cannot interleave login/project/logout writes.  The lock file
  is never replaced, therefore replacing the session file does not split the
  lock across two inodes;
- a project switch is written as *pending* before the remote request.  If the
  outcome is ambiguous the old project is never surfaced again, the bearer is
  retired for all further online use, and remediation is a fresh ``auth login``.
  This also fences a timed-out server command that could commit after the
  client saw the failure.

Secret reads go through :func:`read_private_text`, which opens with
``O_NOFOLLOW|O_NONBLOCK``, validates the opened descriptor (regular file,
owner-only mode, owned by the current account) and then reads at most the
configured limit.  ``sp_cli.http`` uses the same helper for request bodies and
token files.
"""

from __future__ import annotations

import argparse
import contextlib
import dataclasses
import getpass
import ipaddress
import json
import os
import re
import stat
import sys
import urllib.parse
from pathlib import Path
from typing import Any, Iterator, Optional

from sp_client import state as client_state
from sp_client.client import StorageClient
from sp_client.errors import SpError
from sp_client.transport import Transport

k_session_version = 1
k_session_file_name = "session.json"
k_session_dir_name = "sp-cli"
k_max_private_text_bytes = 1 << 20

_RE_PROJECT_ID = re.compile(r"^[0-9a-f]{32}$")
_RE_SESSION_TOKEN = re.compile(r"^[0-9a-f]{128}$")
_AUTH_COMMANDS = frozenset({"login", "session", "project", "logout"})


class CliError(Exception):
    """Actionable CLI failure whose text contains no credential material."""

    def __init__(self, str_message: str, n_exit_code: int = 2) -> None:
        super().__init__(str_message)
        self.str_message = str(str_message)
        self.exit_code = int(n_exit_code)

    def __str__(self) -> str:  # pragma: no cover - trivial
        return self.str_message


@dataclasses.dataclass(frozen=True)
class SessionState:
    """Authenticated state yielded by :func:`open_session`.

    ``project`` is the last confirmed project (``None`` means definitely
    unselected).  ``pending_project`` is set while a switch is in flight or its
    outcome is ambiguous; in that state ``project`` is deliberately ``None``.
    """

    endpoint: str
    token: str = dataclasses.field(repr=False)
    project: Optional[str] = None
    pending_project: Optional[str] = None


# ---------------------------------------------------------------------------
# Public options and paths
# ---------------------------------------------------------------------------


def default_session_file() -> str:
    """Return the XDG state path used when neither flag nor env is present."""

    str_xdg = os.environ.get("XDG_STATE_HOME", "").strip()
    path_base = Path(str_xdg) if str_xdg and os.path.isabs(str_xdg) else (
        Path.home() / ".local" / "state")
    return str(path_base / k_session_dir_name / k_session_file_name)


def add_global_options(root: argparse.ArgumentParser) -> argparse.ArgumentParser:
    """Declare ``--endpoint`` and ``--session-file`` on the root parser."""

    root.add_argument(
        "--endpoint", default=None,
        help="platform origin (http(s)://host[:port]); defaults to SP_ENDPOINT "
             "or the endpoint stored in the session file")
    root.add_argument(
        "--session-file", dest="session_file", default=None,
        help="session state file (default: $XDG_STATE_HOME/sp-cli/session.json "
             "or ~/.local/state/sp-cli/session.json); also SP_CLI_SESSION_FILE")
    return root


def session_path(args: Any) -> Path:
    """Resolve the session file from ``args`` or ``SP_CLI_SESSION_FILE``."""

    str_path = getattr(args, "session_file", None)
    if not str_path:
        str_path = os.environ.get("SP_CLI_SESSION_FILE", "").strip()
    if not str_path:
        str_path = default_session_file()
    path_session = Path(str_path).expanduser()
    if path_session.name in ("", ".", ".."):
        raise CliError("invalid session file path")
    return path_session


# ---------------------------------------------------------------------------
# Endpoint normalization
# ---------------------------------------------------------------------------


def _environment_truthy(str_name: str) -> bool:
    return os.environ.get(str_name, "").strip().lower() in {"1", "true", "yes", "on"}


def _is_loopback(str_host: str) -> bool:
    str_host = str_host.strip("[]").lower()
    if str_host == "localhost" or str_host.endswith(".localhost"):
        return True
    try:
        return ipaddress.ip_address(str_host).is_loopback
    except ValueError:
        return False


def normalize_endpoint(str_value: Any) -> str:
    """Normalize an endpoint to a true ``scheme://host[:port]`` origin.

    Raises:
        CliError: invalid scheme/host/port, userinfo or credentials, non-origin
            path/query/fragment, or plain HTTP outside loopback without an
            explicit insecure-transport opt-in.
    """

    if not isinstance(str_value, str) or not str_value.strip():
        raise CliError("endpoint is empty")
    try:
        parsed = urllib.parse.urlsplit(str_value.strip())
    except ValueError as exc:
        raise CliError("invalid endpoint") from exc
    str_scheme = parsed.scheme.lower()
    if str_scheme not in ("http", "https"):
        raise CliError("endpoint must use http:// or https://")
    if parsed.username is not None or parsed.password is not None or "@" in parsed.netloc:
        raise CliError("endpoint must not contain userinfo or credentials")
    if parsed.query or parsed.fragment:
        raise CliError("endpoint must be an origin without query or fragment")
    if parsed.path not in ("", "/"):
        raise CliError("endpoint must be an origin without a path")
    try:
        str_host = parsed.hostname
        n_port = parsed.port
    except ValueError as exc:
        raise CliError("endpoint host or port is invalid") from exc
    if not str_host:
        raise CliError("endpoint is missing a host")
    if n_port is not None and not (0 < n_port < 65536):
        raise CliError("endpoint port is invalid")
    str_host = str_host.lower()
    if any(str_char.isspace() or str_char in "/\\" for str_char in str_host):
        raise CliError("endpoint host is invalid")
    if str_scheme == "http" and not _is_loopback(str_host):
        if not _environment_truthy("SP_CLI_ALLOW_INSECURE_HTTP"):
            raise CliError(
                "refusing plain HTTP outside loopback; use https:// "
                "(SP_CLI_ALLOW_INSECURE_HTTP=1 only for a trusted test backend)")
    str_host_part = f"[{str_host}]" if ":" in str_host else str_host
    n_default_port = 443 if str_scheme == "https" else 80
    if n_port is None or n_port == n_default_port:
        return f"{str_scheme}://{str_host_part}"
    return f"{str_scheme}://{str_host_part}:{n_port}"


def _explicit_endpoint(args: Any) -> Optional[str]:
    str_endpoint = getattr(args, "endpoint", None)
    if str_endpoint:
        return str(str_endpoint)
    str_env = os.environ.get("SP_ENDPOINT", "").strip()
    return str_env or None


def make_transport(str_endpoint: Any, opt_token: Optional[str] = None) -> Transport:
    """Build a CLI-only transport that ignores proxy/netrc environment state.

    requests' default ``trust_env=True`` reads ``HTTP(S)_PROXY``/``ALL_PROXY`` and
    ``NETRC`` even for loopback endpoints, which can leak bearer credentials to
    an ambient proxy.  The SDK default is unchanged; only this CLI helper opts
    out.  TLS still uses requests' built-in/system trust store (no custom CA
    file is accepted here).
    """

    return Transport(normalize_endpoint(str_endpoint), opt_token, b_trust_env=False)


def make_client(str_endpoint: Any, opt_token: Optional[str], *,
                str_project: str = "",
                path_state_dir: Optional[str] = None) -> StorageClient:
    """Build a StorageClient whose transport ignores proxy/netrc env settings.

    The transport keeps the SDK's default retry policy and per-thread session
    ownership; only ``trust_env`` is switched off.
    """

    str_endpoint = normalize_endpoint(str_endpoint)
    return StorageClient(
        str_endpoint,
        opt_token,
        str_project=str_project or "",
        path_state_dir=path_state_dir,
        opt_transport=make_transport(str_endpoint, opt_token),
    )


# ---------------------------------------------------------------------------
# State file
# ---------------------------------------------------------------------------


def _validate_session_token(str_token: Any) -> str:
    str_value = str(str_token or "").strip()
    if not _RE_SESSION_TOKEN.fullmatch(str_value):
        raise CliError(
            "session token must be exactly 128 lowercase hex characters", 1)
    return str_value


def _validate_project_id(value: Any, str_what: str = "project ID") -> Optional[str]:
    if value is None:
        return None
    str_value = str(value).strip()
    if not str_value:
        return None
    if not _RE_PROJECT_ID.fullmatch(str_value):
        raise CliError(f"{str_what} must be exactly 32 lowercase hex characters")
    return str_value


def _read_session_json(path_session: Path) -> Optional[dict]:
    try:
        str_text = read_private_text(path_session)
    except FileNotFoundError:
        return None
    try:
        js_value = json.loads(str_text)
    except ValueError as exc:
        raise CliError("stored session is not valid JSON; run `sp auth login` again") from exc
    if not isinstance(js_value, dict):
        raise CliError("stored session is invalid; run `sp auth login` again")
    if js_value.get("version", k_session_version) != k_session_version:
        raise CliError("unsupported session state version; run `sp auth login` again")
    return js_value


def _session_from_json(js_value: dict) -> SessionState:
    str_endpoint = str(js_value.get("endpoint") or "").strip()
    if not str_endpoint:
        raise CliError("stored session has no endpoint; run `sp auth login` again")
    try:
        str_endpoint = normalize_endpoint(str_endpoint)
    except CliError as exc:
        raise CliError(
            "stored session endpoint is no longer usable; run `sp auth login` again") from exc
    str_token = _validate_session_token(
        js_value.get("token") or js_value.get("session_token"))
    str_project = _validate_project_id(
        js_value.get("project", js_value.get("project_id")),
        "stored project ID")
    str_pending = _validate_project_id(
        js_value.get("pending_project", js_value.get("project_pending")),
        "pending project ID")
    if str_pending:
        # A switch is in flight (or ambiguous): never surface the previously
        # confirmed project as reusable.
        return SessionState(endpoint=str_endpoint, token=str_token,
                            project=None, pending_project=str_pending)
    return SessionState(endpoint=str_endpoint, token=str_token, project=str_project)


def _read_session_file(path_session: Path) -> Optional[SessionState]:
    js_value = _read_session_json(path_session)
    return None if js_value is None else _session_from_json(js_value)


def _read_stored_endpoint(path_session: Path) -> Optional[str]:
    """Read only the endpoint for unauthenticated health/metrics resolution."""

    js_value = _read_session_json(path_session)
    if js_value is None:
        return None
    str_endpoint = str(js_value.get("endpoint") or "").strip()
    if not str_endpoint:
        raise CliError("stored session has no endpoint; run `sp auth login` again")
    try:
        return normalize_endpoint(str_endpoint)
    except CliError as exc:
        raise CliError(
            "stored session endpoint is no longer usable; run `sp auth login` again") from exc


def _write_session_file(path_session: Path, obj_session: SessionState) -> None:
    """Atomically write owner-only JSON state (caller holds the session lock)."""

    js_value = {
        "version": k_session_version,
        "endpoint": normalize_endpoint(obj_session.endpoint),
        "token": _validate_session_token(obj_session.token),
        "project": _validate_project_id(obj_session.project, "project ID"),
        "pending_project": _validate_project_id(
            obj_session.pending_project, "pending project ID"),
    }
    try:
        client_state.atomic_write_json(path_session, js_value, n_mode=0o600)
    except Exception as exc:  # noqa: BLE001 - translated to a safe operator error
        raise CliError(f"cannot write session file safely: {path_session}") from exc


def _remove_session_file(path_session: Path) -> None:
    client_state.remove_file(path_session)


# ---------------------------------------------------------------------------
# Secret file access
# ---------------------------------------------------------------------------


def read_private_text(path: Any, n_max_bytes: int = k_max_private_text_bytes) -> str:
    """Read an owner-only regular file without following a symlink or blocking.

    ``O_NONBLOCK`` makes a FIFO open return immediately; the descriptor is then
    rejected for not being a regular file before any read can hang.  Reads are
    looped until EOF or the configured limit is exceeded.
    """

    path_file = Path(path).expanduser()
    try:
        n_fd = os.open(
            path_file,
            os.O_RDONLY | getattr(os, "O_NOFOLLOW", 0)
            | getattr(os, "O_NONBLOCK", 0) | getattr(os, "O_CLOEXEC", 0),
        )
    except FileNotFoundError:
        raise
    except OSError as exc:
        raise CliError(f"cannot open private file safely: {path_file}") from exc
    try:
        st_file = os.fstat(n_fd)
        if not stat.S_ISREG(st_file.st_mode):
            raise CliError("private file is not a regular file")
        if hasattr(os, "geteuid") and st_file.st_uid != os.geteuid():
            raise CliError("private file is not owned by the current account")
        if st_file.st_mode & 0o077:
            raise CliError("private file permissions are too open (require 0600)")
        if st_file.st_nlink > 1:
            raise CliError("private file has multiple hard links")
        v_chunks: list[bytes] = []
        n_total = 0
        while True:
            by_chunk = os.read(n_fd, min(65536, int(n_max_bytes) + 1 - n_total))
            if not by_chunk:
                break
            v_chunks.append(by_chunk)
            n_total += len(by_chunk)
            if n_total > int(n_max_bytes):
                raise CliError("private file is too large")
    except OSError as exc:
        raise CliError(f"cannot read private file: {path_file}") from exc
    finally:
        os.close(n_fd)
    try:
        return b"".join(v_chunks).decode("utf-8")
    except UnicodeDecodeError as exc:
        raise CliError("private file is not valid UTF-8") from exc


# ---------------------------------------------------------------------------
# Cross-process lock
# ---------------------------------------------------------------------------


def lock_path(path_session: Path) -> Path:
    """Stable sidecar lock path; never replaced when the state file is replaced."""

    return Path(str(path_session) + ".lock")


@contextlib.contextmanager
def session_lock(path_session: Path) -> Iterator[None]:
    """Hold an exclusive ``flock`` for one session file across processes."""

    try:
        import fcntl
    except ImportError as exc:  # pragma: no cover - non-POSIX
        raise CliError("cross-process session locking requires fcntl") from exc
    path_lock = lock_path(path_session)
    try:
        n_fd_dir = client_state.open_managed_dir(path_lock.parent, b_create=True)
    except Exception as exc:  # noqa: BLE001
        raise CliError(
            f"session directory is not safe to lock: {path_lock.parent}") from exc
    n_fd_lock = -1
    try:
        try:
            n_fd_lock = os.open(
                path_lock.name,
                os.O_RDWR | os.O_CREAT | getattr(os, "O_NOFOLLOW", 0)
                | getattr(os, "O_CLOEXEC", 0),
                0o600,
                dir_fd=n_fd_dir,
            )
        except OSError as exc:
            raise CliError(f"cannot open session lock: {path_lock}") from exc
        st_lock = os.fstat(n_fd_lock)
        if not stat.S_ISREG(st_lock.st_mode):
            raise CliError(f"session lock is not a regular file: {path_lock}")
        if hasattr(os, "geteuid") and st_lock.st_uid != os.geteuid():
            raise CliError(f"session lock is not owned by the current account: {path_lock}")
        try:
            fcntl.flock(n_fd_lock, fcntl.LOCK_EX)
        except OSError as exc:
            raise CliError(f"cannot lock session file: {path_session}") from exc
        yield
    finally:
        if n_fd_lock >= 0:
            try:
                fcntl.flock(n_fd_lock, fcntl.LOCK_UN)
            except OSError:
                pass
            os.close(n_fd_lock)
        os.close(n_fd_dir)


# ---------------------------------------------------------------------------
# Endpoint/session resolution
# ---------------------------------------------------------------------------


def _resolve_checked_endpoint(args: Any, obj_stored: SessionState) -> str:
    """Resolve an online endpoint and reject silent cross-backend switches."""

    str_explicit = _explicit_endpoint(args)
    if str_explicit is None:
        return obj_stored.endpoint
    str_endpoint = normalize_endpoint(str_explicit)
    if str_endpoint != obj_stored.endpoint:
        raise CliError(
            f"endpoint mismatch: stored session is for {obj_stored.endpoint}; "
            f"refusing to use {str_endpoint} without `sp auth login --endpoint ...`")
    return str_endpoint


def endpoint(args: Any) -> str:
    """Resolve an origin for public health/metrics, without token matching.

    An explicit ``--endpoint``/``SP_ENDPOINT`` is accepted as-is (normalized);
    otherwise only the endpoint field of the stored session is read.  Business
    commands call :func:`open_session`, which compares the origin to the
    authenticated session before yielding credentials.
    """

    str_explicit = _explicit_endpoint(args)
    if str_explicit is not None:
        return normalize_endpoint(str_explicit)
    str_stored = _read_stored_endpoint(session_path(args))
    if str_stored is not None:
        return str_stored
    raise CliError("no endpoint configured; pass --endpoint or set SP_ENDPOINT")


@contextlib.contextmanager
def open_session(args: Any) -> Iterator[SessionState]:
    """Lock the session file and yield authenticated state for one operation.

    A valid session with no selected project is allowed (admin commands do not
    require one).  An unconfirmed switch blocks all online use; the bearer must
    not be reused and a fresh ``auth login`` is required.
    """

    path_session = session_path(args)
    with session_lock(path_session):
        obj_stored = _read_session_file(path_session)
        if obj_stored is None:
            raise CliError(
                f"no stored session in {path_session}; run `sp auth login` first")
        if obj_stored.pending_project:
            raise CliError(
                "project selection is unconfirmed; this session must not be reused. "
                "Run `sp auth login` to establish a fresh session (or `sp auth logout` "
                "and log in again)")
        str_endpoint = _resolve_checked_endpoint(args, obj_stored)
        yield SessionState(endpoint=str_endpoint, token=obj_stored.token,
                           project=obj_stored.project)


def require_project(obj_session: SessionState) -> str:
    """Return the selected project or raise a concise transfer error."""

    if obj_session.pending_project:
        raise CliError(
            "project selection is unconfirmed; this session must not be reused. "
            "Run `sp auth login` before transferring (or `sp auth logout` first)")
    if not obj_session.project:
        raise CliError(
            "no project selected; run `sp auth project --id <project>` before transferring")
    return obj_session.project


# ---------------------------------------------------------------------------
# Auth commands
# ---------------------------------------------------------------------------


def add_auth_options(parser: argparse.ArgumentParser,
                     command_last: str) -> argparse.ArgumentParser:
    """Declare only the options relevant to one ``auth`` leaf."""

    if command_last not in _AUTH_COMMANDS:
        raise ValueError(f"unknown auth command: {command_last!r}")
    if command_last == "login":
        parser.add_argument("--username", required=True,
                            help="username for `auth login`")
        parser.add_argument(
            "--password-file", dest="password_file", default=None,
            help="0600 file containing the password; otherwise prompt on a TTY "
                 "or read one line from stdin (never a command-line argument)")
    elif command_last == "project":
        parser.add_argument(
            "--id", "--project-id", dest="project_id", required=True,
            help="project ID to select explicitly (32 lowercase hex)")
    parser.add_argument(
        "--json", action="store_true", default=argparse.SUPPRESS,
        help="print machine-readable output (never includes tokens or CSRF)")
    return parser


def _read_password(args: Any) -> str:
    str_path = getattr(args, "password_file", None)
    if str_path:
        try:
            str_text = read_private_text(str_path)
        except FileNotFoundError as exc:
            raise CliError("password file not found") from exc
        str_password = str_text.rstrip("\r\n")
    elif sys.stdin.isatty():
        str_password = getpass.getpass("Password: ")
    else:
        str_line = sys.stdin.readline()
        if str_line == "":
            raise CliError(
                "no password supplied; use --password-file, a TTY prompt or stdin")
        str_password = str_line.rstrip("\r\n")
    if str_password == "":
        raise CliError("password is empty")
    return str_password


def _select_project_no_retry(client: StorageClient, str_project: str) -> str:
    """Select a project exactly once and require the server's confirmation."""

    js_body = client.transport.request_json(
        "POST", "/v1/auth/project",
        opt_json={"project_id": str_project}, b_retry=False)
    if not isinstance(js_body, dict) or "current_project_id" not in js_body:
        raise CliError(
            "server did not confirm the selected project; selection is unconfirmed", 1)
    str_current = _validate_project_id(
        js_body.get("current_project_id"), "confirmed project ID")
    if not str_current:
        raise CliError(
            "server did not confirm the selected project; selection is unconfirmed", 1)
    return str_current


def _switch_project_locked(path_session: Path, obj_stored: SessionState,
                           str_endpoint: str, client: StorageClient,
                           str_target: str) -> str:
    """Durably mark pending, perform the single remote switch, then commit.

    The caller holds the session lock.  A crash/timeout/local-write failure
    after the request leaves the pending marker in place, never the old
    project.
    """

    _write_session_file(path_session, SessionState(
        endpoint=str_endpoint, token=obj_stored.token, project=None,
        pending_project=str_target))
    str_current = _select_project_no_retry(client, str_target)
    if str_current != str_target:
        raise CliError(
            "remote project selection did not match the requested project; this "
            "session must not be reused. Run `sp auth login` to establish a fresh "
            "session", 1)
    _write_session_file(path_session, SessionState(
        endpoint=str_endpoint, token=obj_stored.token, project=str_current))
    return str_current


def _emit_json(js_value: Any) -> None:
    json.dump(js_value, sys.stdout, ensure_ascii=False, indent=2, sort_keys=False)
    sys.stdout.write("\n")


def _safe_user(js_value: Any) -> Optional[dict]:
    if not isinstance(js_value, dict):
        return None
    return {
        "id": js_value.get("user_id") or js_value.get("id"),
        "username": js_value.get("username"),
        "display_name": js_value.get("display_name"),
        "admin": js_value.get("admin"),
    }


def _safe_projects(js_value: Any) -> list:
    v_projects = []
    if not isinstance(js_value, list):
        return v_projects
    for js_project in js_value:
        if not isinstance(js_project, dict):
            continue
        v_projects.append({
            "project_id": js_project.get("project_id"),
            "name": js_project.get("name"),
            "can_write": js_project.get("can_write"),
            "permissions": list(js_project.get("permissions") or []),
        })
    return v_projects


def _safe_session_view(js_body: dict, str_endpoint: str) -> dict:
    """Whitelist the session response fields; never expose tokens/CSRF/digests."""

    v_projects = _safe_projects(js_body.get("projects"))
    js_user_source = js_body.get("user")
    if not isinstance(js_user_source, dict):
        js_user_source = js_body
    str_project = js_body.get("current_project_id")
    if str_project is None and "project_id" in js_body:
        str_project = js_body.get("project_id") or None
    str_project_name = None
    # The server reports can_write on the matching projects[] entry; the top-level
    # field is absent from the session view (user/projects/current_project_id/csrf/
    # expiry). Prefer the current project's entry, keep an explicit null when there
    # is no current project or matching grant, and only fall back to a boolean
    # top-level field for compatibility. Never coerce None into "read-only".
    opt_can_write = None
    b_project_matched = False
    for js_project in v_projects:
        if js_project.get("project_id") == str_project:
            b_project_matched = True
            str_project_name = js_project.get("name")
            js_can_write = js_project.get("can_write")
            if isinstance(js_can_write, bool):
                opt_can_write = js_can_write
            break
    # Only fall back to a legacy top-level boolean when a current project exists and
    # its entry matched (the entry merely omitted can_write). No current project or
    # unknown grant stays explicitly null.
    if (opt_can_write is None and isinstance(str_project, str) and str_project
            and b_project_matched and isinstance(js_body.get("can_write"), bool)):
        opt_can_write = js_body.get("can_write")
    return {
        "endpoint": str_endpoint,
        "user": _safe_user(js_user_source),
        "project_id": str_project,
        "project_name": str_project_name,
        "can_write": opt_can_write,
        "expires_at": js_body.get("expires_at"),
        "projects": v_projects,
    }


def _cmd_login(args: Any) -> int:
    path_session = session_path(args)
    with session_lock(path_session):
        str_cli_endpoint = getattr(args, "endpoint", None)
        if str_cli_endpoint:
            str_target = normalize_endpoint(str_cli_endpoint)
        else:
            str_env_endpoint = os.environ.get("SP_ENDPOINT", "").strip()
            if str_env_endpoint:
                str_target = normalize_endpoint(str_env_endpoint)
                str_stored_endpoint = _read_stored_endpoint(path_session)
                if (str_stored_endpoint is not None
                        and str_target != str_stored_endpoint):
                    raise CliError(
                        "endpoint mismatch: pass --endpoint to log in to a "
                        "different backend explicitly")
            else:
                str_target = _read_stored_endpoint(path_session) or ""
                if not str_target:
                    raise CliError(
                        "no endpoint configured; pass --endpoint or set SP_ENDPOINT")
        str_username = str(getattr(args, "username", "") or "").strip()
        if not str_username:
            raise CliError("--username is required for `auth login`")
        client = make_client(str_target, "")
        b_logged_in = False
        try:
            js_login = client.login(str_username, _read_password(args))
            b_logged_in = True
            if not isinstance(js_login, dict):
                raise CliError("login response is invalid", 1)
            str_token = _validate_session_token(js_login.get("session_token"))
            str_project = _validate_project_id(
                js_login.get("current_project_id"), "login project ID")
            _write_session_file(path_session, SessionState(
                endpoint=str_target, token=str_token, project=str_project))
        except Exception:
            if b_logged_in:
                try:
                    client.logout()
                except Exception:  # noqa: BLE001 - cleanup must not mask the cause
                    pass
            raise
        finally:
            client.close()
        js_user = _safe_user(js_login.get("user"))
        if getattr(args, "json", False):
            _emit_json({"event": "login", "endpoint": str_target,
                        "project_id": str_project, "user": js_user})
        else:
            print(f"logged in as {(js_user or {}).get('username') or str_username}")
            print(f"endpoint: {str_target}")
            print("project: " + (str_project or "(none; run `sp auth project --id ...`)"))
        return 0


def _cmd_session(args: Any) -> int:
    with open_session(args) as obj_session:
        client = make_client(obj_session.endpoint, obj_session.token,
                              str_project=obj_session.project or "")
        try:
            js_body = client.session()
        finally:
            client.close()
    if not isinstance(js_body, dict):
        raise CliError("session response is invalid", 1)
    js_view = _safe_session_view(js_body, obj_session.endpoint)
    if getattr(args, "json", False):
        _emit_json(js_view)
    else:
        str_user = (js_view["user"] or {}).get("username") or "(unknown)"
        print(f"endpoint: {js_view['endpoint']}")
        print(f"user: {str_user}")
        print(f"project: {js_view['project_id'] or '(none)'}")
        if js_view.get("project_name"):
            print(f"project name: {js_view['project_name']}")
        opt_can_write = js_view.get("can_write")
        print("can write: " + ("unknown" if opt_can_write is None
                               else ("yes" if opt_can_write else "no")))
        if js_view.get("expires_at"):
            print(f"expires at: {js_view['expires_at']}")
        for js_project in js_view["projects"]:
            print(f"  {js_project['project_id']} {js_project.get('name') or ''} "
                  f"can_write={bool(js_project.get('can_write'))}")
    return 0


def _cmd_project(args: Any) -> int:
    str_project = _validate_project_id(getattr(args, "project_id", None))
    if not str_project:
        raise CliError("--id/--project-id is required for `auth project`")
    path_session = session_path(args)
    with session_lock(path_session):
        obj_stored = _read_session_file(path_session)
        if obj_stored is None:
            raise CliError(
                f"no stored session in {path_session}; run `sp auth login` first")
        if obj_stored.pending_project:
            raise CliError(
                "project selection is unconfirmed; this session must not be reused. "
                "Run `sp auth login` to establish a fresh session (or `sp auth logout` "
                "and log in again)")
        str_endpoint = _resolve_checked_endpoint(args, obj_stored)
        client = make_client(str_endpoint, obj_stored.token,
                              str_project=obj_stored.project or "")
        try:
            str_current = _switch_project_locked(
                path_session, obj_stored, str_endpoint, client, str_project)
        finally:
            client.close()
    if getattr(args, "json", False):
        _emit_json({"event": "project", "endpoint": str_endpoint,
                    "project_id": str_current})
    else:
        print(f"project: {str_current}")
    return 0


def _cmd_logout(args: Any) -> int:
    path_session = session_path(args)
    with session_lock(path_session):
        obj_stored = _read_session_file(path_session)
        if obj_stored is None:
            _remove_session_file(path_session)
            if getattr(args, "json", False):
                _emit_json({"event": "logout", "session": "absent"})
            else:
                print("not logged in")
            return 0
        str_explicit = _explicit_endpoint(args)
        if str_explicit is not None:
            str_endpoint = normalize_endpoint(str_explicit)
            if str_endpoint != obj_stored.endpoint:
                raise CliError(
                    "endpoint mismatch: refusing to log out the stored session "
                    f"for {obj_stored.endpoint} through {str_endpoint}")
        client = make_client(obj_stored.endpoint, obj_stored.token,
                              str_project=obj_stored.project or "")
        try:
            client.logout()
        finally:
            client.close()
            # SDK clears its token whether or not the server confirms; mirror
            # that by removing durable state in every outcome.
            _remove_session_file(path_session)
    if getattr(args, "json", False):
        _emit_json({"event": "logout", "session": "removed"})
    else:
        print("logged out")
    return 0


def _safe_error_text(exc: BaseException) -> str:
    if isinstance(exc, CliError):
        return str(exc)
    if isinstance(exc, SpError):
        try:
            from .http import safe_error_text as fn_format

            return fn_format(exc)
        except Exception:  # noqa: BLE001 - fall back to a type-only diagnostic
            pass
    return f"request failed ({type(exc).__name__})"


def run_auth(args: Any, command_last: str) -> int:
    """Run one auth leaf command and return the process exit code."""

    try:
        if command_last == "login":
            return _cmd_login(args)
        if command_last == "session":
            return _cmd_session(args)
        if command_last == "project":
            return _cmd_project(args)
        if command_last == "logout":
            return _cmd_logout(args)
        raise CliError(f"unknown auth command: {command_last}")
    except CliError as exc:
        print(f"error: {exc}", file=sys.stderr)
        return int(exc.exit_code)
    except SpError as exc:
        print(f"error: {_safe_error_text(exc)}", file=sys.stderr)
        return 1
    except (OSError, ValueError) as exc:
        print(f"error: {_safe_error_text(exc)}", file=sys.stderr)
        return 1
