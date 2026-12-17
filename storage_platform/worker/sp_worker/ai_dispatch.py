"""Resident, local-spool AI task dispatcher.

This module is the consumer side of a deliberately tiny spool contract.  A
separate, trusted producer (the systemd-independent parent lane) publishes
tickets as regular, owner-only JSON files under an already-existing
``mode 0700`` spool root::

    <spool>/<kind>-<task_id>.json
    {
      "project_id": <32 lowercase hex>,
      "task_id": <32 lowercase hex>,
      "kind": "qc" | "annotation",
      "claim_schema_version": 2 | 3,
      "created_at_ms": <non-bool integer epoch milliseconds>,
      "package_id": <32 lowercase hex>,
      "source_version": <positive safe integer>,
      "source_manifest_digest": <64 lowercase hex>,
      "episode_index": <nonnegative safe integer>,
      "start_us": <nonnegative safe integer>,
      "end_us": <safe integer greater than start_us>,
      "window_id": <32 lowercase hex>
    }

The dispatcher never polls a queue and never talks to a model/provider at
startup.  It only inspects the local spool, waits while the purpose token or
the provider key file is missing, and reuses the exactly-one-call claim /
execution flow from :mod:`sp_worker.ai_task_cli` (production gates, TLS checks,
sandbox, terminal reporting, no automatic retry).

At-most-once semantics:

* an exclusive per-kind ``flock`` is taken relative to the *pinned spool
  dirfd* before every scan (there is no data-directory fallback; when the
  spool is absent the dispatcher simply waits);
* the ticket is durably moved to ``<name>.claimed`` *before* the claim call,
  with the directory fsynced between ``link`` and ``unlink``.  If that fsync
  fails, no claim is attempted.  A crash or an ambiguous provider write can
  therefore never re-run the same ticket.

Receive horizon: a ticket can execute only when ``created_at_ms`` is not older
than this dispatcher instance's start.  A systemd restart never drains tickets
that were queued before the new instance started; freshness is still bounded by
five minutes and a far-future timestamp is rejected.

Fail-closed reading:

* the spool root must be an owner-owned directory with no group/other bits;
* ticket names must match ``<kind>-<32hex>.json`` and only the configured kind
  is read (other kind claims are ignored);
* files must be owner-owned regular ``0600`` files, opened with ``O_NOFOLLOW``
  and read with a hard byte bound;
* the exact closed key set, binding and types are asserted, the ticket must be
  within the freshness/start horizon, and after the real claim the immutable
  plan must match every ticket field before any staging or provider call.

Claimed tombstones are never counted against the bounded scan limit and stale
tombstones (older than the freshness window, whose source ticket is absent) are
pruned while the per-kind lock is held, so a long-lived spool stays evergreen.

No token, key, lease, path or provider body is ever logged.
"""

from __future__ import annotations

import argparse
import fcntl
import json
import os
import re
import signal
import stat
import threading
import time
from dataclasses import dataclass
from pathlib import Path
from types import SimpleNamespace
from typing import Any, Dict, Optional

from . import ai_task_cli as cli
from . import ai_task_plan as task_plan

k_kind_qc = "qc"
k_kind_annotation = "annotation"
k_kinds = frozenset({k_kind_qc, k_kind_annotation})

k_claim_schema_v2 = 2
k_claim_schema_v3 = 3

k_ticket_keys = frozenset({
    "project_id",
    "task_id",
    "kind",
    "claim_schema_version",
    "created_at_ms",
    "package_id",
    "source_version",
    "source_manifest_digest",
    "episode_index",
    "start_us",
    "end_us",
    "window_id",
})

k_max_ticket_bytes = 4096
k_ticket_freshness_ms = 5 * 60 * 1000
k_future_timestamp_skew_ms = 60 * 1000
k_max_scan_entries = 4096
k_default_poll_interval_ms = 2000
k_claimed_suffix = ".claimed"
k_lock_prefix = ".ai-dispatch-"
k_max_safe_int = 9_007_199_254_740_991

# Stable dispatch-side blocker/status codes; never contain values.
k_err_config = "ai_dispatch_config_invalid"
k_err_not_open = "ai_dispatch_not_open"
k_err_internal = "ai_dispatch_internal"

k_step_idle = "idle"
k_step_unready = "unready"
k_step_no_spool = "no-spool"
k_step_busy = "busy"
k_step_raced = "raced"
k_step_processed = "processed"
k_step_stopped = "stopped"

_re_id = re.compile(r"[0-9a-f]{32}")
_re_digest = re.compile(r"[0-9a-f]{64}")
_re_code = re.compile(r"[A-Za-z0-9_]{1,64}")


class DispatchError(Exception):
    """Typed, value-free dispatch failure."""

    def __init__(self, code: str, detail: str = "") -> None:
        super().__init__(code)
        self.code = code
        self.detail = detail


def _is_id(value: Any) -> bool:
    return isinstance(value, str) and _re_id.fullmatch(value) is not None


def _is_digest(value: Any) -> bool:
    return isinstance(value, str) and _re_digest.fullmatch(value) is not None


def _is_safe_int(value: Any) -> bool:
    return (isinstance(value, int) and not isinstance(value, bool)
            and 0 <= value <= k_max_safe_int)


def _now_ms() -> int:
    return int(time.time() * 1000)


def _expected_task_kind(kind: str) -> str:
    return task_plan.k_task_qc if kind == k_kind_qc \
        else task_plan.k_task_annotation


def _stable_code(exc: BaseException) -> str:
    code = getattr(exc, "code", None)
    if isinstance(code, str) and _re_code.fullmatch(code) is not None:
        return code
    return type(exc).__name__


@dataclass(frozen=True)
class DispatchConfig:
    """Validated resident command configuration."""

    kind: str
    spool_dir: str
    api_url: str
    project_id: str
    user_id: str
    session_file: str
    r4_key_file: str
    data_dir: str
    poll_interval_ms: int = k_default_poll_interval_ms

    def __post_init__(self) -> None:
        if self.kind not in k_kinds:
            raise DispatchError(k_err_config, "kind")
        if not _is_id(self.project_id) or not _is_id(self.user_id):
            raise DispatchError(k_err_config, "scope")
        for name, value in (
            ("spool_dir", self.spool_dir),
            ("session_file", self.session_file),
            ("r4_key_file", self.r4_key_file),
            ("data_dir", self.data_dir),
        ):
            if not isinstance(value, str) or not value:
                raise DispatchError(k_err_config, name)
        if isinstance(self.poll_interval_ms, bool) or \
                not isinstance(self.poll_interval_ms, int) or \
                not 0 <= self.poll_interval_ms <= 60_000:
            raise DispatchError(k_err_config, "poll_interval_ms")
        try:
            cli._validate_api_origin(self.api_url, production=True)
        except cli.AiTaskCliError:
            raise DispatchError(k_err_config, "api_url") from None


@dataclass(frozen=True)
class Ticket:
    """A validated spool ticket (already bound to the configured scope/kind)."""

    name: str
    project_id: str
    task_id: str
    kind: str
    claim_schema_version: int
    created_at_ms: int
    package_id: str
    source_version: int
    source_manifest_digest: str
    episode_index: int
    start_us: int
    end_us: int
    window_id: str


def _open_spool_dir(path: Path) -> Optional[int]:
    """Open an owner-only spool directory without following symlinks."""
    flags = (os.O_RDONLY | getattr(os, "O_DIRECTORY", 0)
             | getattr(os, "O_NOFOLLOW", 0) | getattr(os, "O_CLOEXEC", 0))
    try:
        n_fd = os.open(path, flags)
    except OSError:
        return None
    try:
        st = os.fstat(n_fd)
        if not stat.S_ISDIR(st.st_mode) or st.st_uid != os.geteuid() or \
                stat.S_IMODE(st.st_mode) & 0o077:
            os.close(n_fd)
            return None
    except OSError:
        try:
            os.close(n_fd)
        except OSError:
            pass
        return None
    return n_fd


def _key_file_ready(path: Path) -> bool:
    """True only for a present, owner-owned regular 0400/0600 key file."""
    try:
        st = os.lstat(path)
    except OSError:
        return False
    if stat.S_ISLNK(st.st_mode) or not stat.S_ISREG(st.st_mode):
        return False
    if st.st_uid != os.geteuid():
        return False
    return stat.S_IMODE(st.st_mode) in (0o400, 0o600)


def _acquire_lock_at(dir_fd: int, kind: str) -> Optional[int]:
    """Take the per-kind flock relative to a pinned spool dirfd."""
    name = f"{k_lock_prefix}{kind}.lock"
    flags = (os.O_RDWR | os.O_CREAT | getattr(os, "O_NOFOLLOW", 0)
             | getattr(os, "O_CLOEXEC", 0))
    try:
        n_fd = os.open(name, flags, 0o600, dir_fd=dir_fd)
    except OSError:
        return None
    try:
        os.fchmod(n_fd, 0o600)
        fcntl.flock(n_fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
    except OSError:
        try:
            os.close(n_fd)
        except OSError:
            pass
        return None
    return n_fd


def _fsync_dir(n_fd: int) -> bool:
    try:
        os.fsync(n_fd)
        return True
    except OSError:
        return False


def _take_ticket(dir_fd: int, ticket: Ticket) -> bool:
    """Durably take one ticket before any claim; at most one caller wins.

    ``link`` is no-overwrite: an existing ``.claimed`` name makes every later
    taker lose.  The directory must be fsynced *before* the source is unlinked;
    when that fsync fails there is no durable authority and no claim may occur.
    """
    claimed = ticket.name + k_claimed_suffix
    try:
        os.stat(claimed, dir_fd=dir_fd, follow_symlinks=False)
    except FileNotFoundError:
        pass
    except OSError:
        return False
    else:
        return False
    try:
        os.link(ticket.name, claimed,
                src_dir_fd=dir_fd, dst_dir_fd=dir_fd, follow_symlinks=False)
    except (FileExistsError, FileNotFoundError):
        return False
    except OSError:
        return False
    if not _fsync_dir(dir_fd):
        # The advertised claimed marker is not durable: do not claim.  Leaving
        # it in place is safe because later scans treat the ticket as taken.
        return False
    try:
        os.unlink(ticket.name, dir_fd=dir_fd)
    except OSError:
        # The claimed marker is already durable; leaving the source is safe
        # because later scans see the existing .claimed name.
        pass
    _fsync_dir(dir_fd)
    return True


def _reject_duplicate_keys(pairs: list[tuple[str, Any]]) -> Dict[str, Any]:
    out: Dict[str, Any] = {}
    for key, value in pairs:
        if key in out:
            raise ValueError("duplicate key")
        out[key] = value
    return out


def _claimed_sibling_exists(dir_fd: int, name: str) -> bool:
    """Return True if a .claimed tombstone already exists alongside name (fail closed)."""
    try:
        os.stat(name + k_claimed_suffix, dir_fd=dir_fd, follow_symlinks=False)
        return True
    except FileNotFoundError:
        return False
    except OSError:
        return True


class Dispatcher:
    """One resident dispatcher for a single kind and scope."""

    def __init__(self, config: DispatchConfig, *,
                 stop_event: Optional[threading.Event] = None,
                 started_at_ms: Optional[int] = None) -> None:
        if not isinstance(config, DispatchConfig):
            raise DispatchError(k_err_config, "config")
        n_started = _now_ms() if started_at_ms is None else started_at_ms
        if not _is_safe_int(n_started):
            raise DispatchError(k_err_config, "started_at_ms")
        self.config = config
        self._stop = stop_event if stop_event is not None else threading.Event()
        self._interval_s = config.poll_interval_ms / 1000.0
        self._spool_path = Path(config.spool_dir).expanduser()
        self._session_path = Path(config.session_file).expanduser()
        self._key_path = Path(config.r4_key_file).expanduser()
        # Receive horizon: tickets created before this instance started are
        # never drained by a restart.
        self._started_at_ms = n_started
        self._data_dir: Optional[Path] = None
        self._client: Any = None
        self._token: Optional[str] = None
        self._ready_state: Optional[bool] = None
        self._spool_state: Optional[bool] = None
        self._exit_rc: int = 0
        self._ticket_re = re.compile(
            rf"^{re.escape(config.kind)}-([0-9a-f]{{32}})\.json$")

    # -- lifecycle ---------------------------------------------------------
    def __enter__(self) -> "Dispatcher":
        self.open()
        return self

    def __exit__(self, *_exc: object) -> None:
        self.close()

    def open(self) -> bool:
        """Verify/create only the explicit data dir; locking is per scan."""
        if self._data_dir is None:
            self._data_dir = cli._ensure_owner_dir(self.config.data_dir)
        return True

    def close(self) -> None:
        if self._client is not None:
            try:
                self._client.close()
            except Exception:
                pass
            self._client = None
        self._token = None

    def run(self, max_iterations: Optional[int] = None) -> int:
        """Resident loop; ``max_iterations`` exists only for bounded tests."""
        if max_iterations is not None:
            if isinstance(max_iterations, bool) or \
                    not isinstance(max_iterations, int) or max_iterations < 0:
                raise DispatchError(k_err_config, "max_iterations")
        self.open()
        self._exit_rc = 0
        try:
            self._log(f"started kind={self.config.kind}")
            if self._stop.is_set():
                return self._exit_rc
            n_done = 0
            while not self._stop.is_set():
                self.step()
                n_done += 1
                if self._stop.is_set():
                    break
                if max_iterations is not None and n_done >= max_iterations:
                    break
                if self._stop.wait(self._interval_s):
                    break
        finally:
            self.close()
            self._log(f"stopped kind={self.config.kind}")
        return self._exit_rc

    # -- one iteration -----------------------------------------------------
    def step(self, *, now_ms: Optional[int] = None) -> str:
        if self._data_dir is None:
            raise DispatchError(k_err_not_open)
        n_now = _now_ms() if now_ms is None else now_ms
        if not _is_safe_int(n_now):
            raise DispatchError(k_err_config, "now_ms")
        dir_fd = _open_spool_dir(self._spool_path)
        if dir_fd is None:
            self._note_spool(False)
            return k_step_no_spool
        try:
            self._note_spool(True)
            # The one effective per-kind lock, relative to this pinned dirfd,
            # is acquired before every scan.  There is deliberately no
            # data-directory fallback: an absent spool just waits.
            lock_fd = _acquire_lock_at(dir_fd, self.config.kind)
            if lock_fd is None:
                return k_step_busy
            try:
                ticket, b_has_raced = self._scan_tickets(dir_fd, n_now)
                if ticket is None:
                    if not self._ready():
                        self._note_ready(False)
                        return k_step_unready
                    self._note_ready(True)
                    return k_step_raced if b_has_raced else k_step_idle
                if not self._ready():
                    self._note_ready(False)
                    return k_step_unready
                if not self._session_valid():
                    self._note_ready(False)
                    return k_step_unready
                self._note_ready(True)
                if not _take_ticket(dir_fd, ticket):
                    return k_step_raced
                if self._execute(ticket):
                    return k_step_stopped
                return k_step_processed
            finally:
                try:
                    fcntl.flock(lock_fd, fcntl.LOCK_UN)
                except OSError:
                    pass
                try:
                    os.close(lock_fd)
                except OSError:
                    pass
        finally:
            try:
                os.close(dir_fd)
            except OSError:
                pass

    def _session_valid(self) -> bool:
        if self.config.kind != k_kind_qc:
            return True
        try:
            scope = cli._scope(
                self.config.project_id, self.config.user_id, self._token)
            cli._poll_next_qc(
                self._client, scope, None, origin=self.config.api_url,
                production=True, claim_schema=k_claim_schema_v3)
        except cli.AiTaskCliError as exc:
            self._log(f"session=invalid code={exc.code}")
            return False
        except Exception as exc:
            self._log(f"session=invalid type={type(exc).__name__}")
            return False
        return True

    # -- readiness ---------------------------------------------------------
    def _ready(self) -> bool:
        try:
            token = cli._read_private_token(self._session_path)
        except cli.AiTaskCliError:
            return False
        if not _key_file_ready(self._key_path):
            return False
        if self._client is None or token != self._token:
            try:
                client = cli.make_client(
                    self.config.api_url, token, self._data_dir,
                    production=True)
            except cli.AiTaskCliError as exc:
                self._log(f"client=invalid code={exc.code}")
                return False
            except Exception as exc:
                self._log(f"client=invalid type={type(exc).__name__}")
                return False
            self._client = client
            self._token = token
        return True

    # -- local spool reading ----------------------------------------------
    def _scan_tickets(self, dir_fd: int, now_ms: int) -> tuple[Optional[Ticket], bool]:
        tickets = []
        n_candidates = 0
        b_has_raced = False
        try:
            entries = os.scandir(dir_fd)
        except OSError:
            return None, False
        with entries:
            for entry in entries:
                name = entry.name
                if name.endswith(k_claimed_suffix):
                    # Tombstones never consume the bounded candidate budget.
                    self._prune_tombstone(dir_fd, name, now_ms)
                    continue
                match = self._ticket_re.fullmatch(name)
                if match is None:
                    continue
                if _claimed_sibling_exists(dir_fd, name):
                    # Residual source ticket with a .claimed sibling: skip so valid
                    # later tickets are never starved or counted against scan budget.
                    b_has_raced = True
                    continue
                if n_candidates >= k_max_scan_entries:
                    break
                n_candidates += 1
                ticket = self._read_ticket(
                    dir_fd, name, match.group(1), now_ms)
                if ticket is not None:
                    tickets.append(ticket)
        if not tickets:
            return None, b_has_raced
        tickets.sort(key=lambda item: (item.created_at_ms, item.name))
        return tickets[0], False

    def _next_ticket(self, dir_fd: int, now_ms: int) -> Optional[Ticket]:
        return self._scan_tickets(dir_fd, now_ms)[0]

    def _prune_tombstone(self, dir_fd: int, name: str, now_ms: int) -> None:
        """Prune a stale tombstone only when its source ticket is absent."""
        try:
            st = os.stat(name, dir_fd=dir_fd, follow_symlinks=False)
        except OSError:
            return
        if not stat.S_ISREG(st.st_mode) or st.st_uid != os.geteuid():
            return
        if now_ms - st.st_mtime_ns // 1_000_000 <= k_ticket_freshness_ms:
            return
        source = name[:-len(k_claimed_suffix)]
        try:
            os.stat(source, dir_fd=dir_fd, follow_symlinks=False)
            return  # source still present: never reopen the take decision
        except FileNotFoundError:
            pass
        except OSError:
            return
        try:
            os.unlink(name, dir_fd=dir_fd)
        except OSError:
            return
        _fsync_dir(dir_fd)

    def _read_ticket(self, dir_fd: int, name: str, file_task_id: str,
                     now_ms: int) -> Optional[Ticket]:
        flags = (os.O_RDONLY | getattr(os, "O_NOFOLLOW", 0)
                 | getattr(os, "O_CLOEXEC", 0) | getattr(os, "O_NONBLOCK", 0))
        try:
            n_fd = os.open(name, flags, dir_fd=dir_fd)
        except OSError:
            return None
        try:
            st = os.fstat(n_fd)
            if not stat.S_ISREG(st.st_mode) or st.st_uid != os.geteuid():
                return None
            if stat.S_IMODE(st.st_mode) != 0o600:
                return None
            if not 2 <= st.st_size <= k_max_ticket_bytes:
                return None
            chunks = []
            n_left = k_max_ticket_bytes + 1
            while n_left > 0:
                chunk = os.read(n_fd, n_left)
                if not chunk:
                    break
                chunks.append(chunk)
                n_left -= len(chunk)
            data = b"".join(chunks)
        except OSError:
            return None
        finally:
            try:
                os.close(n_fd)
            except OSError:
                pass
        if len(data) > k_max_ticket_bytes:
            return None
        try:
            text = data.decode("utf-8")
        except UnicodeDecodeError:
            return None
        try:
            js = json.loads(text, object_pairs_hook=_reject_duplicate_keys)
        except (ValueError, TypeError):
            return None
        if type(js) is not dict or set(js.keys()) != k_ticket_keys:
            return None
        if type(js["project_id"]) is not str or \
                js["project_id"] != self.config.project_id:
            return None
        if type(js["task_id"]) is not str or \
                js["task_id"] != file_task_id or not _is_id(js["task_id"]):
            return None
        if type(js["kind"]) is not str or js["kind"] != self.config.kind:
            return None
        schema = js["claim_schema_version"]
        if type(schema) is not int:
            return None
        if self.config.kind == k_kind_qc:
            if schema not in (k_claim_schema_v2, k_claim_schema_v3):
                return None
        elif schema != k_claim_schema_v2:
            # Annotation never accepts the sync three-camera schema.
            return None
        created = js["created_at_ms"]
        if not _is_safe_int(created) or created <= 0:
            return None
        if created > now_ms + k_future_timestamp_skew_ms:
            return None
        if now_ms - created > k_ticket_freshness_ms:
            return None
        # Restart boundary: never drain a ticket queued before this instance.
        if created < self._started_at_ms:
            return None
        if not _is_id(js["package_id"]):
            return None
        if not _is_safe_int(js["source_version"]) or js["source_version"] < 1:
            return None
        if not _is_digest(js["source_manifest_digest"]):
            return None
        if not _is_safe_int(js["episode_index"]):
            return None
        if not _is_safe_int(js["start_us"]) or js["start_us"] < 0:
            return None
        if not _is_safe_int(js["end_us"]) or js["end_us"] <= js["start_us"]:
            return None
        if not _is_id(js["window_id"]):
            return None
        return Ticket(
            name=name,
            project_id=js["project_id"],
            task_id=js["task_id"],
            kind=js["kind"],
            claim_schema_version=schema,
            created_at_ms=created,
            package_id=js["package_id"],
            source_version=js["source_version"],
            source_manifest_digest=js["source_manifest_digest"],
            episode_index=js["episode_index"],
            start_us=js["start_us"],
            end_us=js["end_us"],
            window_id=js["window_id"],
        )

    # -- existing claim/execution flow -------------------------------------
    def _plan_matches_ticket(self, ticket: Ticket, grant: Any) -> bool:
        """Compare the immutable claimed plan before any staging/send."""
        claim = getattr(grant, "claim", None)
        if claim is not None:
            if getattr(claim, "task_id", None) != ticket.task_id or \
                    getattr(claim, "project_id", None) != \
                    self.config.project_id:
                return False
        plan = getattr(grant, "plan", None)
        if plan is None:
            return False
        source = getattr(plan, "source", None)
        if source is None:
            return False
        if getattr(plan, "task_id", None) != ticket.task_id:
            return False
        if getattr(plan, "task_kind", None) != \
                _expected_task_kind(self.config.kind):
            return False
        if getattr(plan, "window_id", None) != ticket.window_id:
            return False
        if getattr(plan, "episode_id", None) != str(ticket.episode_index):
            return False
        if getattr(plan, "start_us", None) != ticket.start_us:
            return False
        if getattr(plan, "end_us", None) != ticket.end_us:
            return False
        if getattr(source, "package_id", None) != ticket.package_id:
            return False
        if getattr(source, "version", None) != ticket.source_version:
            return False
        if getattr(source, "manifest_digest", None) != \
                ticket.source_manifest_digest:
            return False
        return True

    def _execute(self, ticket: Ticket) -> None:
        if self._client is None or self._token is None:
            self._log(f"task task_id={ticket.task_id} state=not-ready")
            return
        label = f"dispatch-{self.config.kind}"
        scope = cli._scope(
            self.config.project_id, self.config.user_id, self._token)
        try:
            port, grant, n_anchor_ns = cli._claim_exact_task(
                self._client, scope, ticket.task_id,
                origin=self.config.api_url, production=True,
                claim_schema_version=ticket.claim_schema_version)
        except Exception as exc:
            self._log(
                f"task task_id={ticket.task_id} claim=failed "
                f"code={_stable_code(exc)}")
            return
        if not self._plan_matches_ticket(ticket, grant):
            # No staging and no provider send on any plan/ticket mismatch.
            self._log(f"task task_id={ticket.task_id} plan=ticket-mismatch")
            return
        args = SimpleNamespace(
            production=True,
            protocol="chat",
            r4_key_file=self.config.r4_key_file,
            call_key=None,
            verbose=False,
        )
        try:
            rc, _result, b_stop = cli._execute_claimed(
                args, client=self._client, data_dir=self._data_dir,
                task_id=ticket.task_id, port=port, grant=grant,
                n_claim_anchor_ns=n_anchor_ns, label=label)
        except Exception as exc:
            self._log(
                f"task task_id={ticket.task_id} execute=failed "
                f"code={_stable_code(exc)}")
            return False
        if b_stop:
            n_exit_rc = rc if isinstance(rc, int) and rc != 0 else 2
            self._exit_rc = n_exit_rc
            self._stop.set()
            self._log(
                f"task task_id={ticket.task_id} kind={self.config.kind} "
                f"state=stopped rc={n_exit_rc}")
            return True
        self._log(
            f"task task_id={ticket.task_id} kind={self.config.kind} "
            f"state=reported rc={rc}")
        return False

    # -- safe transition logging -------------------------------------------
    def _note_ready(self, ready: bool) -> None:
        if self._ready_state is ready:
            return
        self._ready_state = ready
        self._log("ready" if ready else "waiting credentials")

    def _note_spool(self, present: bool) -> None:
        if self._spool_state is present:
            return
        self._spool_state = present
        self._log("spool=ready" if present else "spool=unavailable")

    @staticmethod
    def _log(message: str) -> None:
        print(f"dispatch: {message}", flush=True)


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        description=(
            "Resident local-spool AI task dispatcher. Reads only the configured "
            "kind's owner-only tickets and reuses the one-shot claim/execution "
            "flow; it never scans a remote queue."))
    parser.add_argument("--kind", required=True, choices=sorted(k_kinds))
    parser.add_argument("--spool-dir", required=True)
    parser.add_argument("--api-url", required=True)
    parser.add_argument("--project-id", required=True)
    parser.add_argument("--user-id", required=True)
    parser.add_argument("--session-file", required=True)
    parser.add_argument("--r4-key-file", required=True)
    parser.add_argument("--data-dir", required=True)
    return parser


def _install_stop_handler(
        stop_event: threading.Event) -> Dict[int, Any]:
    previous: Dict[int, Any] = {}

    def _handler(_signum: int, _frame: Any) -> None:
        stop_event.set()

    for sig in (signal.SIGTERM, signal.SIGINT):
        try:
            previous[sig] = signal.getsignal(sig)
            signal.signal(sig, _handler)
        except (ValueError, OSError):
            continue
    return previous


def main(argv: Optional[list[str]] = None) -> int:
    args = build_parser().parse_args(argv)
    try:
        config = DispatchConfig(
            kind=args.kind,
            spool_dir=args.spool_dir,
            api_url=args.api_url,
            project_id=args.project_id,
            user_id=args.user_id,
            session_file=args.session_file,
            r4_key_file=args.r4_key_file,
            data_dir=args.data_dir,
        )
    except DispatchError as exc:
        print(f"BLOCKED code={exc.code} detail={exc.detail}")
        return 2

    stop_event = threading.Event()
    previous = _install_stop_handler(stop_event)
    try:
        return Dispatcher(config, stop_event=stop_event).run()
    except cli.AiTaskCliError as exc:
        print(f"BLOCKED code={exc.code}")
        return 2
    except DispatchError as exc:
        print(f"BLOCKED code={exc.code} detail={exc.detail}")
        return 2
    except KeyboardInterrupt:
        print("dispatch: interrupted")
        return 130
    except Exception as exc:
        # Never print raw exception text, credentials or provider bodies.
        print(f"BLOCKED code={k_err_internal} type={type(exc).__name__}")
        return 3
    finally:
        for sig, handler in previous.items():
            try:
                signal.signal(sig, handler)
            except (ValueError, OSError):
                pass


__all__ = [
    "DispatchConfig",
    "DispatchError",
    "Dispatcher",
    "Ticket",
    "build_parser",
    "k_claim_schema_v2",
    "k_claim_schema_v3",
    "k_default_poll_interval_ms",
    "k_err_config",
    "k_err_internal",
    "k_err_not_open",
    "k_future_timestamp_skew_ms",
    "k_kind_annotation",
    "k_kind_qc",
    "k_kinds",
    "k_max_safe_int",
    "k_max_ticket_bytes",
    "k_step_busy",
    "k_step_idle",
    "k_step_no_spool",
    "k_step_processed",
    "k_step_raced",
    "k_step_stopped",
    "k_step_unready",
    "k_ticket_freshness_ms",
    "k_ticket_keys",
    "main",
]


if __name__ == "__main__":
    raise SystemExit(main())
