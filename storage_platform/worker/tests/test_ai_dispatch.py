"""Focused tests for the resident local-spool AI dispatcher.

Everything here is synthetic and local: no provider call, no network request,
no real credential file.  The existing by-ID claim/execution flow is replaced by
recording fakes; only the dispatcher's spool, locking and binding logic runs.
"""

from __future__ import annotations

import json
import os
import signal
import sys
import threading
import time
import uuid
from dataclasses import dataclass, field
from pathlib import Path
from types import SimpleNamespace
from typing import Any, Optional

import pytest

k_repo_root = Path(__file__).resolve().parents[2]
for str_path in (str(k_repo_root / "python"), str(k_repo_root / "worker")):
    if str_path not in sys.path:
        sys.path.insert(0, str_path)

from sp_worker import ai_dispatch
from sp_worker import ai_task_plan as task_plan
from sp_worker import ai_worker_port as worker_port

k_project = "b" * 32
k_user = "c" * 32
k_task = "1" * 32
k_task_b = "2" * 32
k_window_id = "3" * 32
k_package_id = "e" * 32
k_source_version = 3
k_manifest = "f" * 64
k_episode_index = 7
k_start_us = 1_000_000
k_end_us = 2_000_000
k_origin = "http://127.0.0.1:18090"
k_session_token = "a" * 128
k_now_ms = 1_700_000_000_000


# ---------------------------------------------------------------------------
# Fixtures / helpers (publisher mirrors the trusted producer contract)
# ---------------------------------------------------------------------------
def _spool(tmp_path: Path, name: str = "spool") -> Path:
    path = tmp_path / name
    path.mkdir(mode=0o700)
    os.chmod(path, 0o700)
    return path


def _write_private(path: Path, text: str, mode: int = 0o600) -> Path:
    path.write_text(text, encoding="utf-8")
    os.chmod(path, mode)
    return path


def _publish(spool: Path, *, kind: str, task_id: str,
             project_id: str = k_project, schema: Any = 2,
             created_at_ms: Any = None, name_kind: Optional[str] = None,
             body_kind: Optional[str] = None, mode: int = 0o600,
             package_id: str = k_package_id,
             source_version: Any = k_source_version,
             source_manifest_digest: str = k_manifest,
             episode_index: Any = k_episode_index,
             start_us: Any = k_start_us, end_us: Any = k_end_us,
             window_id: str = k_window_id) -> Path:
    """Publish exactly like the trusted parent lane: tempfile + no-clobber link."""
    if created_at_ms is None:
        created_at_ms = int(time.time() * 1000)
    payload = {
        "project_id": project_id,
        "task_id": task_id,
        "kind": body_kind if body_kind is not None else kind,
        "claim_schema_version": schema,
        "created_at_ms": created_at_ms,
        "package_id": package_id,
        "source_version": source_version,
        "source_manifest_digest": source_manifest_digest,
        "episode_index": episode_index,
        "start_us": start_us,
        "end_us": end_us,
        "window_id": window_id,
    }
    tmp = spool / f".publish-{uuid.uuid4().hex}"
    fd = os.open(tmp, os.O_WRONLY | os.O_CREAT | os.O_EXCL
                 | getattr(os, "O_NOFOLLOW", 0), 0o600)
    with os.fdopen(fd, "w", encoding="utf-8") as file_out:
        json.dump(payload, file_out, sort_keys=True, separators=(",", ":"))
    name = f"{name_kind if name_kind is not None else kind}-{task_id}.json"
    target = spool / name
    try:
        os.link(tmp, target)
    except FileExistsError:
        pass  # producer ignores name clashes
    finally:
        os.unlink(tmp)
    if mode != 0o600:
        os.chmod(target, mode)
    return target


def _config(tmp_path: Path, *, kind: str = "qc", creds: bool = True,
            key: bool = True, spool: Optional[Path] = None,
            data_name: str = "data") -> ai_dispatch.DispatchConfig:
    session = _write_private(tmp_path / "session", k_session_token + "\n")
    key_path = tmp_path / "r4.key"
    if key:
        _write_private(key_path, "sk-test-not-a-real-key\n")
    if creds is False:
        session.unlink(missing_ok=True)
    if spool is None:
        spool = _spool(tmp_path)
    return ai_dispatch.DispatchConfig(
        kind=kind,
        spool_dir=str(spool),
        api_url=k_origin,
        project_id=k_project,
        user_id=k_user,
        session_file=str(session),
        r4_key_file=str(key_path),
        data_dir=str(tmp_path / data_name),
        poll_interval_ms=0,
    )


def _dispatcher(config: ai_dispatch.DispatchConfig, *,
                started_at_ms: int = 0,
                stop_event: Optional[threading.Event] = None
                ) -> ai_dispatch.Dispatcher:
    # Tests deliberately start before their published tickets.
    return ai_dispatch.Dispatcher(
        config, stop_event=stop_event, started_at_ms=started_at_ms)


@dataclass
class _Surface:
    make_client_calls: list[tuple[str, bool]] = field(default_factory=list)
    queue_calls: list[tuple[str, Optional[int]]] = field(default_factory=list)
    queue_error: Optional[BaseException] = None
    claim_calls: list[tuple[str, int, str, bool]] = field(default_factory=list)
    execute_calls: list[tuple[str, str]] = field(default_factory=list)
    plan_kind: str = task_plan.k_task_qc
    plan_task_id: str = k_task
    plan_window_id: str = k_window_id
    plan_episode_index: int = k_episode_index
    plan_start_us: int = k_start_us
    plan_end_us: int = k_end_us
    plan_package_id: str = k_package_id
    plan_source_version: int = k_source_version
    plan_manifest_digest: str = k_manifest
    plan_overrides: dict[str, Any] = field(default_factory=dict)
    claim_error: Optional[BaseException] = None
    execute_error: Optional[BaseException] = None
    execute_result: tuple = (0, SimpleNamespace(), False)


def _make_plan(surface: _Surface) -> SimpleNamespace:
    fields: dict[str, Any] = {
        "task_kind": surface.plan_kind,
        "task_id": surface.plan_task_id,
        "window_id": surface.plan_window_id,
        "episode_id": str(surface.plan_episode_index),
        "start_us": surface.plan_start_us,
        "end_us": surface.plan_end_us,
        "source": SimpleNamespace(
            package_id=surface.plan_package_id,
            version=surface.plan_source_version,
            manifest_digest=surface.plan_manifest_digest,
        ),
    }
    fields.update(surface.plan_overrides)
    return SimpleNamespace(**fields)


def _install_surface(monkeypatch: pytest.MonkeyPatch,
                     surface: _Surface) -> _Surface:
    def _make_client(api_url: str, token: str, data_dir: Path, *,
                     production: bool = False) -> Any:
        surface.make_client_calls.append((api_url, production))
        return SimpleNamespace(close=lambda: None)

    def _claim(client: Any, scope: Any, task_id: str, *, origin: str,
               production: bool = False,
               claim_schema_version: int = 2) -> Any:
        surface.claim_calls.append(
            (task_id, claim_schema_version, origin, production))
        if surface.claim_error is not None:
            raise surface.claim_error
        grant = SimpleNamespace(
            plan=_make_plan(surface),
            claim=SimpleNamespace(
                task_id=surface.plan_task_id, project_id=k_project),
        )
        return object(), grant, 123

    def _execute(args: Any, *, client: Any, data_dir: Path, task_id: str,
                 port: Any, grant: Any, n_claim_anchor_ns: int,
                 label: str = "one-shot") -> Any:
        surface.execute_calls.append((task_id, label))
        if surface.execute_error is not None:
            raise surface.execute_error
        return surface.execute_result

    def _poll_queue(client: Any, scope: Any, after: Any, **kwargs: Any):
        surface.queue_calls.append((scope.project_id, kwargs.get("claim_schema")))
        if surface.queue_error is not None:
            raise surface.queue_error
        return SimpleNamespace(exhausted=True)

    monkeypatch.setattr(ai_dispatch.cli, "_poll_next_qc", _poll_queue)
    monkeypatch.setattr(ai_dispatch.cli, "make_client", _make_client)
    monkeypatch.setattr(ai_dispatch.cli, "_claim_exact_task", _claim)
    monkeypatch.setattr(ai_dispatch.cli, "_execute_claimed", _execute)
    return surface


# ---------------------------------------------------------------------------
# Idle / readiness boundaries
# ---------------------------------------------------------------------------
def test_missing_session_and_key_keeps_ticket_and_calls_nothing(
        tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    spool = _spool(tmp_path)
    ticket = _publish(spool, kind="qc", task_id=k_task)
    surface = _install_surface(monkeypatch, _Surface())

    with _dispatcher(_config(tmp_path, creds=False, spool=spool)) as dispatcher:
        assert dispatcher.step() == ai_dispatch.k_step_unready

    assert surface.make_client_calls == []
    assert surface.claim_calls == []
    assert surface.execute_calls == []
    assert ticket.exists()
def test_invalid_qc_session_keeps_ticket_unconsumed(
        tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    spool = _spool(tmp_path)
    ticket = _publish(spool, kind="qc", task_id=k_task, schema=3)
    surface = _install_surface(monkeypatch, _Surface())
    surface.queue_error = ai_dispatch.cli.AiTaskCliError(
        ai_dispatch.cli.k_err_queue, "queue response status=403")

    with _dispatcher(_config(tmp_path, spool=spool)) as dispatcher:
        assert dispatcher.step() == ai_dispatch.k_step_unready

    assert surface.queue_calls == [(k_project, 3)]
    assert surface.claim_calls == []
    assert surface.execute_calls == []
    assert ticket.exists()
    assert not (spool / f"qc-{k_task}.json.claimed").exists()


def test_missing_key_keeps_ticket_and_calls_nothing(
        tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    spool = _spool(tmp_path)
    ticket = _publish(spool, kind="qc", task_id=k_task)
    surface = _install_surface(monkeypatch, _Surface())

    with _dispatcher(_config(tmp_path, key=False, spool=spool)) as dispatcher:
        assert dispatcher.step() == ai_dispatch.k_step_unready

    assert surface.make_client_calls == []
    assert surface.claim_calls == []
    assert ticket.exists()


def test_absent_spool_is_not_created(tmp_path: Path,
                                     monkeypatch: pytest.MonkeyPatch) -> None:
    missing = tmp_path / "no-such-spool"
    surface = _install_surface(monkeypatch, _Surface())

    with _dispatcher(_config(tmp_path, spool=missing)) as dispatcher:
        assert dispatcher.step() == ai_dispatch.k_step_no_spool

    assert not missing.exists()
    assert surface.claim_calls == []


def test_sigterm_handler_stops_without_claiming(
        tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    spool = _spool(tmp_path)
    ticket = _publish(spool, kind="qc", task_id=k_task)
    surface = _install_surface(monkeypatch, _Surface())
    stop = threading.Event()
    previous = ai_dispatch._install_stop_handler(stop)
    try:
        signal.raise_signal(signal.SIGTERM)
        assert stop.is_set()
    finally:
        for sig, handler in previous.items():
            signal.signal(sig, handler)

    with _dispatcher(_config(tmp_path, spool=spool),
                     stop_event=stop) as dispatcher:
        assert dispatcher.run(max_iterations=5) == 0

    assert surface.claim_calls == []
    assert ticket.exists()


# ---------------------------------------------------------------------------
# Precise ticket -> single existing claim/execution flow
# ---------------------------------------------------------------------------
def test_precise_qc_ticket_runs_existing_flow_once(
        tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    spool = _spool(tmp_path)
    ticket = _publish(spool, kind="qc", task_id=k_task, schema=3)
    surface = _install_surface(monkeypatch, _Surface())

    with _dispatcher(_config(tmp_path, spool=spool)) as dispatcher:
        assert dispatcher.step() == ai_dispatch.k_step_processed

    assert surface.claim_calls == [(k_task, 3, k_origin, True)]
    assert surface.execute_calls == [(k_task, "dispatch-qc")]
    assert not ticket.exists()
    assert (spool / f"qc-{k_task}.json.claimed").exists()


def test_precise_annotation_ticket_uses_schema_two(
        tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    spool = _spool(tmp_path)
    _publish(spool, kind="annotation", task_id=k_task, schema=2)
    surface = _install_surface(monkeypatch, _Surface())
    surface.plan_kind = task_plan.k_task_annotation

    with _dispatcher(
            _config(tmp_path, kind="annotation", spool=spool)) as dispatcher:
        assert dispatcher.step() == ai_dispatch.k_step_processed

    assert surface.claim_calls == [(k_task, 2, k_origin, True)]
    assert surface.execute_calls == [(k_task, "dispatch-annotation")]


def test_owner_scope_or_kind_mismatch_is_never_claimed(
        tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    cases = (
        # wrong project binding
        dict(kind="qc", task_id=k_task, project_id="d" * 32),
        # body kind contradicts the file name
        dict(kind="qc", task_id=k_task, body_kind="annotation"),
        # other kind's ticket name is ignored entirely
        dict(kind="annotation", task_id=k_task),
    )
    for case in cases:
        spool = _spool(tmp_path, name=f"spool-{uuid.uuid4().hex}")
        _publish(spool, **case)
        surface = _install_surface(monkeypatch, _Surface())
        with _dispatcher(_config(tmp_path, spool=spool)) as dispatcher:
            assert dispatcher.step() == ai_dispatch.k_step_idle
        assert surface.claim_calls == []


def test_annotation_rejects_sync_schema_three(
        tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    spool = _spool(tmp_path)
    ticket = _publish(spool, kind="annotation", task_id=k_task, schema=3)
    surface = _install_surface(monkeypatch, _Surface())

    with _dispatcher(
            _config(tmp_path, kind="annotation", spool=spool)) as dispatcher:
        assert dispatcher.step() == ai_dispatch.k_step_idle

    assert surface.claim_calls == []
    assert ticket.exists()


def test_claimed_plan_kind_mismatch_prevents_execution(
        tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    spool = _spool(tmp_path)
    _publish(spool, kind="qc", task_id=k_task)
    surface = _install_surface(monkeypatch, _Surface())
    surface.plan_kind = task_plan.k_task_annotation

    with _dispatcher(_config(tmp_path, spool=spool)) as dispatcher:
        assert dispatcher.step() == ai_dispatch.k_step_processed

    assert len(surface.claim_calls) == 1
    assert surface.execute_calls == []


def test_claimed_plan_ticket_mismatch_blocks_staging(
        tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    for overrides in (
        {"window_id": "9" * 32},
        {"start_us": k_start_us + 1},
        {"end_us": k_end_us + 1},
        {"episode_id": str(k_episode_index + 1)},
        {"source": SimpleNamespace(
            package_id="d" * 32,
            version=k_source_version,
            manifest_digest=k_manifest)},
        {"source": SimpleNamespace(
            package_id=k_package_id,
            version=k_source_version + 1,
            manifest_digest=k_manifest)},
        {"source": SimpleNamespace(
            package_id=k_package_id,
            version=k_source_version,
            manifest_digest="d" * 64)},
    ):
        spool = _spool(tmp_path, name=f"spool-{uuid.uuid4().hex}")
        _publish(spool, kind="qc", task_id=k_task)
        surface = _install_surface(monkeypatch, _Surface())
        surface.plan_overrides = overrides
        with _dispatcher(_config(tmp_path, spool=spool)) as dispatcher:
            assert dispatcher.step() == ai_dispatch.k_step_processed
        assert len(surface.claim_calls) == 1
        assert surface.execute_calls == []


# ---------------------------------------------------------------------------
# Fail-closed reading: stale, far-future, symlink, mode, types
# ---------------------------------------------------------------------------
def test_stale_and_far_future_tickets_are_ignored(
        tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    spool = _spool(tmp_path)
    _publish(spool, kind="qc", task_id=k_task,
             created_at_ms=k_now_ms - ai_dispatch.k_ticket_freshness_ms - 1)
    surface = _install_surface(monkeypatch, _Surface())
    with _dispatcher(_config(tmp_path, spool=spool)) as dispatcher:
        assert dispatcher.step(now_ms=k_now_ms) == ai_dispatch.k_step_idle
    assert surface.claim_calls == []

    spool_b = _spool(tmp_path, name="spool-b")
    _publish(spool_b, kind="qc", task_id=k_task_b,
             created_at_ms=k_now_ms
             + ai_dispatch.k_future_timestamp_skew_ms + 1)
    surface = _install_surface(monkeypatch, _Surface())
    with _dispatcher(_config(tmp_path, spool=spool_b)) as dispatcher:
        assert dispatcher.step(now_ms=k_now_ms) == ai_dispatch.k_step_idle
    assert surface.claim_calls == []


def test_restart_receive_horizon_ignores_pre_start_ticket(
        tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    spool = _spool(tmp_path)
    ticket = _publish(spool, kind="qc", task_id=k_task,
                      created_at_ms=k_now_ms - 1)
    surface = _install_surface(monkeypatch, _Surface())

    with _dispatcher(_config(tmp_path, spool=spool),
                     started_at_ms=k_now_ms) as dispatcher:
        assert dispatcher.step(now_ms=k_now_ms) == ai_dispatch.k_step_idle

    assert surface.claim_calls == []
    assert ticket.exists()


def test_restart_receive_horizon_accepts_ticket_at_start(
        tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    spool = _spool(tmp_path)
    _publish(spool, kind="qc", task_id=k_task, created_at_ms=k_now_ms)
    surface = _install_surface(monkeypatch, _Surface())

    with _dispatcher(_config(tmp_path, spool=spool),
                     started_at_ms=k_now_ms) as dispatcher:
        assert dispatcher.step(now_ms=k_now_ms) == \
            ai_dispatch.k_step_processed

    assert len(surface.claim_calls) == 1


def test_symlink_ticket_is_ignored(tmp_path: Path,
                                   monkeypatch: pytest.MonkeyPatch) -> None:
    spool = _spool(tmp_path)
    real = tmp_path / "real.json"
    real.write_text(json.dumps({
        "project_id": k_project,
        "task_id": k_task,
        "kind": "qc",
        "claim_schema_version": 2,
        "created_at_ms": int(time.time() * 1000),
        "package_id": k_package_id,
        "source_version": k_source_version,
        "source_manifest_digest": k_manifest,
        "episode_index": k_episode_index,
        "start_us": k_start_us,
        "end_us": k_end_us,
        "window_id": k_window_id,
    }), encoding="utf-8")
    os.chmod(real, 0o600)
    link = spool / f"qc-{k_task}.json"
    link.symlink_to(real)
    surface = _install_surface(monkeypatch, _Surface())

    with _dispatcher(_config(tmp_path, spool=spool)) as dispatcher:
        assert dispatcher.step() == ai_dispatch.k_step_idle

    assert surface.claim_calls == []
    assert link.is_symlink()


def test_wide_ticket_mode_and_bad_types_are_ignored(
        tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    spool = _spool(tmp_path)
    _publish(spool, kind="qc", task_id=k_task, mode=0o644)
    surface = _install_surface(monkeypatch, _Surface())
    with _dispatcher(_config(tmp_path, spool=spool)) as dispatcher:
        assert dispatcher.step() == ai_dispatch.k_step_idle
    assert surface.claim_calls == []

    spool_b = _spool(tmp_path, name="spool-b")
    _publish(spool_b, kind="qc", task_id=k_task_b, schema=True)
    surface = _install_surface(monkeypatch, _Surface())
    with _dispatcher(_config(tmp_path, spool=spool_b)) as dispatcher:
        assert dispatcher.step() == ai_dispatch.k_step_idle
    assert surface.claim_calls == []

    spool_c = _spool(tmp_path, name="spool-c")
    _publish(spool_c, kind="qc", task_id=k_task, start_us=k_end_us,
             end_us=k_end_us)
    surface = _install_surface(monkeypatch, _Surface())
    with _dispatcher(_config(tmp_path, spool=spool_c)) as dispatcher:
        assert dispatcher.step() == ai_dispatch.k_step_idle
    assert surface.claim_calls == []


def test_unrelated_temp_files_are_ignored(
        tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    spool = _spool(tmp_path)
    (spool / ".publish-deadbeef").write_text(
        json.dumps({
            "project_id": k_project, "task_id": k_task, "kind": "qc",
            "claim_schema_version": 2,
            "created_at_ms": int(time.time() * 1000),
        }), encoding="utf-8")
    os.chmod(spool / ".publish-deadbeef", 0o600)
    surface = _install_surface(monkeypatch, _Surface())

    with _dispatcher(_config(tmp_path, spool=spool)) as dispatcher:
        assert dispatcher.step() == ai_dispatch.k_step_idle

    assert surface.claim_calls == []


# ---------------------------------------------------------------------------
# At-most-once: lock, atomic take, resume, no automatic retry
# ---------------------------------------------------------------------------
def test_per_kind_spool_lock_blocks_duplicate_consumer(
        tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    spool = _spool(tmp_path)
    _publish(spool, kind="qc", task_id=k_task)
    surface = _install_surface(monkeypatch, _Surface())
    fd_outer = ai_dispatch._open_spool_dir(spool)
    assert fd_outer is not None
    lock_outer = ai_dispatch._acquire_lock_at(fd_outer, "qc")
    assert lock_outer is not None
    try:
        with _dispatcher(_config(tmp_path, spool=spool)) as dispatcher:
            assert dispatcher.step() == ai_dispatch.k_step_busy
        assert surface.claim_calls == []

        fd_second = ai_dispatch._open_spool_dir(spool)
        assert fd_second is not None
        try:
            assert ai_dispatch._acquire_lock_at(fd_second, "qc") is None
        finally:
            os.close(fd_second)
    finally:
        os.close(lock_outer)
        os.close(fd_outer)


def test_atomic_take_lets_only_one_caller_win(
        tmp_path: Path) -> None:
    spool = _spool(tmp_path)
    _publish(spool, kind="qc", task_id=k_task, created_at_ms=k_now_ms)
    dispatcher = _dispatcher(_config(tmp_path, spool=spool))
    fd_one = ai_dispatch._open_spool_dir(spool)
    fd_two = ai_dispatch._open_spool_dir(spool)
    assert fd_one is not None and fd_two is not None
    try:
        first = dispatcher._next_ticket(fd_one, k_now_ms)
        assert first is not None
        assert ai_dispatch._take_ticket(fd_one, first) is True
        assert ai_dispatch._take_ticket(fd_two, first) is False
    finally:
        os.close(fd_one)
        os.close(fd_two)


def test_failed_durable_marker_fsync_blocks_claim(
        tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    spool = _spool(tmp_path)
    _publish(spool, kind="qc", task_id=k_task)
    surface = _install_surface(monkeypatch, _Surface())
    monkeypatch.setattr(ai_dispatch, "_fsync_dir", lambda _fd: False)

    with _dispatcher(_config(tmp_path, spool=spool)) as dispatcher:
        assert dispatcher.step() == ai_dispatch.k_step_raced

    assert surface.claim_calls == []
    assert surface.execute_calls == []


def test_resume_never_claims_a_claimed_ticket_again(
        tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    spool = _spool(tmp_path)
    _publish(spool, kind="qc", task_id=k_task)
    surface = _install_surface(monkeypatch, _Surface())

    with _dispatcher(_config(tmp_path, spool=spool)) as dispatcher:
        assert dispatcher.step() == ai_dispatch.k_step_processed
    with _dispatcher(_config(tmp_path, spool=spool)) as dispatcher:
        assert dispatcher.step() == ai_dispatch.k_step_idle

    assert len(surface.claim_calls) == 1
    assert len(surface.execute_calls) == 1


def test_claim_failure_is_not_retried(
        tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    spool = _spool(tmp_path)
    _publish(spool, kind="qc", task_id=k_task)
    surface = _install_surface(monkeypatch, _Surface())
    surface.claim_error = worker_port.AiWorkerPortError(
        worker_port.k_err_claim_ambiguous, status=0, possibly_applied=True)

    with _dispatcher(_config(tmp_path, spool=spool)) as dispatcher:
        assert dispatcher.step() == ai_dispatch.k_step_processed
        assert dispatcher.step() == ai_dispatch.k_step_idle

    assert len(surface.claim_calls) == 1
    assert surface.execute_calls == []


def test_execution_failure_is_not_retried(
        tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    spool = _spool(tmp_path)
    _publish(spool, kind="qc", task_id=k_task)
    surface = _install_surface(monkeypatch, _Surface())
    surface.execute_error = RuntimeError("synthetic")

    with _dispatcher(_config(tmp_path, spool=spool)) as dispatcher:
        assert dispatcher.step() == ai_dispatch.k_step_processed
        assert dispatcher.step() == ai_dispatch.k_step_idle

    assert len(surface.claim_calls) == 1
    assert len(surface.execute_calls) == 1


# ---------------------------------------------------------------------------
# Evergreen tombstone scanning
# ---------------------------------------------------------------------------
def test_claimed_tombstones_do_not_starve_candidate_scan(
        tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    spool = _spool(tmp_path)
    now = int(time.time() * 1000)
    for n_slot in range(5):
        tombstone = spool / (
            f"qc-{format(n_slot + 16, '032x')}.json.claimed")
        tombstone.write_text("{}", encoding="utf-8")
        os.chmod(tombstone, 0o600)
    _publish(spool, kind="qc", task_id=k_task, created_at_ms=now)
    monkeypatch.setattr(ai_dispatch, "k_max_scan_entries", 1)
    surface = _install_surface(monkeypatch, _Surface())

    with _dispatcher(_config(tmp_path, spool=spool)) as dispatcher:
        assert dispatcher.step(now_ms=now + 1) == ai_dispatch.k_step_processed

    assert len(surface.claim_calls) == 1


def test_stale_tombstone_without_source_is_pruned(
        tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    spool = _spool(tmp_path)
    tombstone = spool / f"qc-{k_task}.json.claimed"
    tombstone.write_text("{}", encoding="utf-8")
    os.chmod(tombstone, 0o600)
    os.utime(tombstone, (0, 0))
    surface = _install_surface(monkeypatch, _Surface())

    with _dispatcher(_config(tmp_path, spool=spool)) as dispatcher:
        assert dispatcher.step(now_ms=k_now_ms) == ai_dispatch.k_step_idle

    assert not tombstone.exists()
    assert surface.claim_calls == []


def test_tombstone_with_live_source_is_never_pruned(
        tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    spool = _spool(tmp_path)
    source = _publish(spool, kind="qc", task_id=k_task,
                      created_at_ms=k_now_ms)
    tombstone = spool / f"qc-{k_task}.json.claimed"
    tombstone.write_text("{}", encoding="utf-8")
    os.chmod(tombstone, 0o600)
    os.utime(tombstone, (0, 0))
    surface = _install_surface(monkeypatch, _Surface())

    with _dispatcher(_config(tmp_path, spool=spool)) as dispatcher:
        assert dispatcher.step(now_ms=k_now_ms) == ai_dispatch.k_step_raced

    assert tombstone.exists()
    assert source.exists()
    assert surface.claim_calls == []


def test_stop_signal_halts_dispatcher_without_claiming_next_ticket(
        tmp_path: Path, monkeypatch: pytest.MonkeyPatch,
        capsys: pytest.CaptureFixture[str]) -> None:
    spool = _spool(tmp_path)
    ts = int(time.time() * 1000)
    task_first = "0" * 32
    task_second = "1" * 32
    _publish(spool, kind="qc", task_id=task_first, created_at_ms=ts)
    _publish(spool, kind="qc", task_id=task_second, created_at_ms=ts + 1)
    surface = _Surface(execute_result=(
        2, SimpleNamespace(outcome=SimpleNamespace(possibly_sent=True, code="unknown")), True))
    _install_surface(monkeypatch, surface)
    orig_claim = ai_dispatch.cli._claim_exact_task

    def _wrapped_claim(client: Any, scope: Any, task_id: str, **kw: Any) -> Any:
        surface.plan_task_id = task_id
        return orig_claim(client, scope, task_id, **kw)

    monkeypatch.setattr(ai_dispatch.cli, "_claim_exact_task", _wrapped_claim)
    dispatcher = _dispatcher(_config(tmp_path, spool=spool))
    rc = dispatcher.run(max_iterations=2)
    out = capsys.readouterr().out

    assert rc == 2
    assert len(surface.claim_calls) == 1
    assert len(surface.execute_calls) == 1
    assert surface.claim_calls[0][0] == task_first
    assert "state=stopped rc=2" in out
    assert "state=reported" not in out


def test_residual_claimed_source_ticket_does_not_starve_newer_tickets(
        tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    spool = _spool(tmp_path)
    ts = int(time.time() * 1000)
    task_raced = "0" * 32
    task_valid = "1" * 32
    source = _publish(spool, kind="qc", task_id=task_raced, created_at_ms=ts)
    os.link(source, str(source) + ai_dispatch.k_claimed_suffix)
    _publish(spool, kind="qc", task_id=task_valid, created_at_ms=ts + 1)
    surface = _Surface()
    _install_surface(monkeypatch, surface)
    orig_claim = ai_dispatch.cli._claim_exact_task

    def _wrapped_claim(client: Any, scope: Any, task_id: str, **kw: Any) -> Any:
        surface.plan_task_id = task_id
        return orig_claim(client, scope, task_id, **kw)

    monkeypatch.setattr(ai_dispatch.cli, "_claim_exact_task", _wrapped_claim)
    monkeypatch.setattr(ai_dispatch, "k_max_scan_entries", 1)

    with _dispatcher(_config(tmp_path, spool=spool)) as dispatcher:
        assert dispatcher.step(now_ms=ts + 1000) == ai_dispatch.k_step_processed

    assert len(surface.claim_calls) == 1
    assert surface.claim_calls[0][0] == task_valid
    assert len(surface.execute_calls) == 1


# ---------------------------------------------------------------------------
# CLI surface
# ---------------------------------------------------------------------------
def test_documented_cli_interface_parses() -> None:
    args = ai_dispatch.build_parser().parse_args([
        "--kind", "annotation",
        "--spool-dir", "/run/sp/ai-annotation",
        "--api-url", k_origin,
        "--project-id", k_project,
        "--user-id", k_user,
        "--session-file", "/etc/sp/ai/annotation.token",
        "--r4-key-file", "/etc/sp/ai/r4.key",
        "--data-dir", "/var/lib/sp-ai-annotation",
    ])
    assert args.kind == "annotation"
    assert args.spool_dir == "/run/sp/ai-annotation"
