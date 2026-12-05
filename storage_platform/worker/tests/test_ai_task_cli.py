"""Focused tests for the one-shot authenticated task CLI.

No provider, browser or server mutation: every platform/transport object here is
an in-process fake that records calls. Model sends are out of scope for this
file; it validates claim/adapter/download/selector boundaries only.
"""

from __future__ import annotations

import json
import os
import stat
import sys
from pathlib import Path
from types import SimpleNamespace
from typing import Any, Dict, Optional

import pytest

k_repo_root = Path(__file__).resolve().parents[2]
for str_path in (str(k_repo_root / "python"), str(k_repo_root / "worker")):
    if str_path not in sys.path:
        sys.path.insert(0, str_path)

from sp_client.client import StorageClient
from sp_client.errors import SpApiError
from sp_client.retry import RetryPolicy
from sp_client.transport import Transport

from sp_worker import ai_task_cli as cli
from sp_worker import ai_task_plan as task_plan
from sp_worker import ai_task_run as task_run
from sp_worker import ai_window_executor as executor
from sp_worker import ai_window_media as media
from sp_worker import ai_worker_port as worker_port

k_project = "b" * 32
k_user = "c" * 32
k_task = "1" * 32
k_lease_token = "f" * 64
k_label = "9" * 32
k_model = "deepseek-v4.1-flash"
k_origin = "http://127.0.0.1:18090"
k_session_token = "a" * 128


def _scope() -> worker_port.ProgramSessionScope:
    return worker_port.ProgramSessionScope(
        project_id=k_project, user_id=k_user, session_digest="e" * 64)


class _FakeResponse:
    def __init__(self, status: int, body: Any) -> None:
        self.status_code = status
        self._body = body
        self.headers: Dict[str, str] = {}
        self.url = k_origin + "/v1/ai-tasks/x"
        self.text = json.dumps(body)
        self.closed = False

    def json(self) -> Any:
        return self._body

    def close(self) -> None:
        self.closed = True


class _FakeSession:
    def __init__(self, *, status: int = 200, body: Any = None,
                 exc: Optional[Exception] = None) -> None:
        self.status = status
        self.body = body if body is not None else {"ok": True}
        self.exc = exc
        self.calls: list[tuple[str, str, Dict[str, Any]]] = []
        self.trust_env = True

    def request(self, method: str, url: str, **kwargs: Any) -> _FakeResponse:
        self.calls.append((method, url, dict(kwargs)))
        if self.exc is not None:
            raise self.exc
        return _FakeResponse(self.status, self.body)


def _client(fake_session: _FakeSession, token: str = k_session_token,
            tmp_path: Optional[Path] = None) -> StorageClient:
    state = (tmp_path or Path("/tmp/opencode")) / "cli-state"
    transport = Transport(
        k_origin, opt_token=token,
        opt_retry_policy=RetryPolicy(n_max_retries=0),
        b_allow_same_host_redirects=False, opt_session=fake_session)
    return StorageClient(
        k_origin, opt_token=token, opt_transport=transport,
        path_state_dir=str(state), n_max_retries=0,
        b_allow_same_host_redirects=False)


def test_read_private_token_accepts_owner_only_and_rejects_wide(
        tmp_path: Path) -> None:
    path = tmp_path / "session"
    path.write_text(k_session_token + "\n", encoding="utf-8")
    os.chmod(path, 0o600)
    assert cli._read_private_token(path) == k_session_token

    os.chmod(path, 0o400)
    assert cli._read_private_token(path) == k_session_token

    os.chmod(path, 0o644)
    with pytest.raises(cli.AiTaskCliError) as exc:
        cli._read_private_token(path)
    assert exc.value.code == cli.k_err_session_file

    os.chmod(path, 0o600)
    link = tmp_path / "link"
    link.symlink_to(path)
    with pytest.raises(cli.AiTaskCliError) as exc_link:
        cli._read_private_token(link)
    assert exc_link.value.code == cli.k_err_session_file

    for bad_token in (k_session_token[:-1], k_session_token + "0",
                      k_session_token.upper(), k_session_token[:-1] + " ",
                      k_session_token + "\n\n"):
        path.write_text(bad_token, encoding="utf-8")
        os.chmod(path, 0o600)
        with pytest.raises(cli.AiTaskCliError) as exc_token:
            cli._read_private_token(path)
        assert exc_token.value.code == cli.k_err_session_file


def test_http_session_has_no_env_proxy() -> None:
    session = cli.make_http_session()
    try:
        assert session.trust_env is False
    finally:
        session.close()


def test_make_client_is_fixed_origin_no_retry_redirect_or_refresh(
        tmp_path: Path) -> None:
    data_dir = tmp_path / "data"
    data_dir.mkdir(mode=0o700)
    client = cli.make_client(k_origin, k_session_token, data_dir)
    try:
        transport = client.transport
        assert client.endpoint == k_origin
        assert transport.endpoint == k_origin
        assert transport.m_policy.n_max_retries == 0
        assert transport.m_b_allow_same_host_redirects is False
        assert transport.m_opt_token_provider is None
        assert transport.m_opt_token_refresher is None
    finally:
        client.close()
    with pytest.raises(cli.AiTaskCliError) as exc_token:
        cli.make_client(k_origin, "not-128-hex", data_dir)
    assert exc_token.value.code == cli.k_err_session_file


def test_parser_requires_explicit_api_url() -> None:
    with pytest.raises(SystemExit) as exc:
        cli._parser().parse_args([
            "--task-id", k_task, "--project-id", k_project,
            "--user-id", k_user, "--session-file", "/tmp/session",
            "--r4-key-file", "/tmp/key",
        ])
    assert exc.value.code == 2


def test_api_origin_is_exact_dedicated_canonical_loopback() -> None:
    assert cli._validate_api_origin(k_origin) == k_origin
    for bad in (
        "http://127.0.0.1:18080", "http://127.0.0.1:5173",
        "http://127.0.0.1:15173", "http://127.0.0.1:1023",
        "http://127.0.0.1:65536", "http://127.0.0.1:80",
        "https://127.0.0.1:18090", "http://localhost:18090",
        "http://user:pass@127.0.0.1:18090", k_origin + "/",
        k_origin + "/x", k_origin + "?x=1", k_origin + "#x",
    ):
        with pytest.raises(cli.AiTaskCliError) as exc:
            cli._validate_api_origin(bad)
        assert exc.value.code == cli.k_err_origin


def test_production_cli_allows_colocated_backend_not_web_previews() -> None:
    backend = "http://127.0.0.1:18080"
    assert cli._validate_api_origin(backend, production=True) == backend
    with pytest.raises(cli.AiTaskCliError):
        cli._validate_api_origin(backend)
    for origin in ("http://127.0.0.1:5173", "http://127.0.0.1:15173",
                   "http://127.0.0.1:4173", "http://example.invalid:18080"):
        with pytest.raises(cli.AiTaskCliError):
            cli._validate_api_origin(origin, production=True)


def test_adapter_exact_path_body_headers_and_cross_ids(tmp_path: Path) -> None:
    fake = _FakeSession(status=200, body={"ok": True})
    client = _client(fake, tmp_path=tmp_path)
    try:
        scope = _scope()
        adapter = cli.LoopbackPlatformAdapter(client, scope, k_task, origin=k_origin)
        response = adapter(
            scope, f"/v1/ai-tasks/{k_task}/claim",
            {"schema_version": 2})
        assert response.status == 200
        assert response.body == {"ok": True}
        assert len(fake.calls) == 1
        method, url, kwargs = fake.calls[0]
        assert method == "POST"
        assert url == f"{k_origin}/v1/ai-tasks/{k_task}/claim"
        assert kwargs["headers"]["Authorization"] == f"Bearer {k_session_token}"
        assert kwargs["allow_redirects"] is False
        assert kwargs["json"] == {"schema_version": 2}

        with pytest.raises(cli.AiTaskCliError) as exc_cross:
            adapter(scope, f"/v1/ai-tasks/{'9' * 32}/claim", {})
        assert exc_cross.value.code == cli.k_err_platform_task
        assert len(fake.calls) == 1

        with pytest.raises(cli.AiTaskCliError) as exc_path:
            adapter(scope, "/v1/ai-tasks/x", {})
        assert exc_path.value.code == cli.k_err_platform_path
        assert len(fake.calls) == 1

        with pytest.raises(cli.AiTaskCliError) as exc_scope:
            adapter(worker_port.ProgramSessionScope(
                k_project, k_user, "d" * 64),
                f"/v1/ai-tasks/{k_task}/claim", {})
        assert exc_scope.value.code == cli.k_err_platform_scope
        assert len(fake.calls) == 1
    finally:
        client.close()


def _sync_begin_body_60_frames() -> Dict[str, Any]:
    cameras = [
        {
            "camera_key": str_camera,
            "preview_blob_id": f"{n_slot + 2:032x}",
            "preview_sha256": f"{n_slot + 3:064x}",
        }
        for n_slot, str_camera in enumerate(
            ("base_0_rgb", "left_wrist_0_rgb", "right_wrist_0_rgb"))
    ]
    frames = []
    for n_index in range(60):
        n_time_us = 100_000_000 + (n_index // 3) * 500_000
        frames.append({
            "evidence_id": f"{n_index + 1:032x}",
            "part_ordinal": n_index + 1,
            "camera_key": cameras[n_index % 3]["camera_key"],
            "sample_time_us": n_time_us,
            "source_frame_index": n_index // 3,
            "source_time_us": n_time_us,
            "media_pts_us": n_time_us,
            "jpeg_sha256": f"{n_index:064x}",
            "width": 320,
            "height": 240,
        })
    manifest = {
        "schema_version": 2,
        "task_id": k_task,
        "task_kind": "QC_ADVISORY",
        "prompt_task_kind": "QC_SEGMENT_REVIEW",
        "episode_id": "7",
        "window": {"start_us": 0, "end_us": 200_000_000},
        "source": {"package_id": "pkg-source", "version": 3,
                   "manifest_digest": "a" * 64},
        "preview": {"package_id": "pkg-preview", "version": 4,
                    "manifest_digest": "b" * 64},
        "preview_index": {"blob_id": "1" * 32, "sha256": "0" * 64},
        "cameras": cameras,
        "frame_count": len(frames),
        "frames": frames,
        "extractor_version": "ai-materializer@1.0.0",
    }
    return {
        "attempt": 1,
        "lease_digest": "f" * 64,
        "call_key": "c" * 32,
        "request_digest": "d" * 64,
        "evidence_digest": "e" * 64,
        "evidence_manifest": manifest,
    }


def test_adapter_adds_claim_schema_header_only_for_sync_begin(
        tmp_path: Path) -> None:
    fake = _FakeSession(status=200, body={"ok": True})
    client = _client(fake, tmp_path=tmp_path)
    try:
        scope = _scope()
        adapter = cli.LoopbackPlatformAdapter(
            client, scope, k_task, origin=k_origin)
        window_id = "2" * 32
        begin_path = f"/v1/ai-tasks/{k_task}/windows/{window_id}/begin-call"
        result_path = f"/v1/ai-tasks/{k_task}/windows/{window_id}/result"
        body = _sync_begin_body_60_frames()
        raw_body = json.dumps(body, separators=(",", ":")).encode("utf-8")
        assert 16384 < len(raw_body) <= 32768

        response = adapter(scope, begin_path, body)
        assert response.status == 200
        method, url, kwargs = fake.calls[0]
        assert method == "POST" and url == f"{k_origin}{begin_path}"
        assert kwargs["headers"][cli.k_queue_claim_schema_header] == "3"
        assert kwargs["json"]["evidence_manifest"]["schema_version"] == 2
        assert len(json.dumps(kwargs["json"], separators=(",", ":")).encode(
            "utf-8")) == len(raw_body)

        # 旧 schema-1 begin-call 保持原 transport 调用，不带同步 header。
        adapter(scope, begin_path, {
            "attempt": 1,
            "evidence_manifest": {"schema_version": 1},
        })
        assert cli.k_queue_claim_schema_header not in fake.calls[1][2]["headers"]

        # result / claim 即使携带 schema-2 形状也不加 begin-call header。
        adapter(scope, result_path, body)
        assert cli.k_queue_claim_schema_header not in fake.calls[2][2]["headers"]
        adapter(scope, f"/v1/ai-tasks/{k_task}/claim",
                {"schema_version": 3})
        assert cli.k_queue_claim_schema_header not in fake.calls[3][2]["headers"]
    finally:
        client.close()


def test_adapter_maps_api_error_without_transport_retry(tmp_path: Path) -> None:
    fake = _FakeSession(exc=SpApiError(
        "denied", opt_code="forbidden", opt_status=403,
        opt_payload={"error": {"code": "forbidden"}}))
    client = _client(fake, tmp_path=tmp_path)
    try:
        scope = _scope()
        adapter = cli.LoopbackPlatformAdapter(client, scope, k_task, origin=k_origin)
        response = adapter(
            scope, f"/v1/ai-tasks/{k_task}/claim",
            {"schema_version": 2})
        assert response.status == 403
        assert response.body == {"error": {"code": "forbidden"}}
        assert len(fake.calls) == 1
    finally:
        client.close()


def test_adapter_rejects_wrong_origin(tmp_path: Path) -> None:
    fake = _FakeSession()
    wrong_origin = "http://127.0.0.1:18091"
    transport = Transport(
        wrong_origin, opt_token=k_session_token,
        opt_retry_policy=RetryPolicy(n_max_retries=0),
        opt_session=fake)
    client = StorageClient(
        wrong_origin, opt_token=k_session_token,
        opt_transport=transport, path_state_dir=str(tmp_path / "bad-state"))
    try:
        with pytest.raises(cli.AiTaskCliError) as exc:
            cli.LoopbackPlatformAdapter(client, _scope(), k_task, origin=k_origin)
        assert exc.value.code == cli.k_err_origin
    finally:
        client.close()


def _download_request() -> task_run.PreviewDownloadRequest:
    return task_run.PreviewDownloadRequest(
        task_id=k_task,
        lease_token=k_lease_token,
        preview_index=task_plan.PinnedPreviewIndex("e" * 32, "c" * 64),
        camera=task_plan.PinnedCamera("front", "f" * 32, "d" * 64),
    )


class _FakeDownloadClient:
    def __init__(self, *, mismatch: bool = False) -> None:
        self.calls: list[Dict[str, Any]] = []
        self.mismatch = mismatch

    def download_ai_task_blob(self, blob_id, dest, **kwargs):
        self.calls.append({
            "blob_id": blob_id, "dest": Path(dest), **kwargs})
        sha = "0" * 64 if self.mismatch else kwargs["expected_sha256"]
        return SimpleNamespace(
            str_blob_id=blob_id, str_sha256=sha, n_size=123)


def test_downloader_uses_only_two_pins_task_and_lease(tmp_path: Path) -> None:
    client = _FakeDownloadClient()
    downloader = cli.TaskPinDownloader(client)
    workspace = tmp_path / "workspace"
    workspace.mkdir(mode=0o700)
    staged = downloader(workspace, _download_request())

    assert len(client.calls) == 2
    first, second = client.calls
    assert first["blob_id"] == "e" * 32
    assert first["expected_sha256"] == "c" * 64
    assert first["task_id"] == k_task
    assert first["lease_token"] == k_lease_token
    assert first["root_dir"] == workspace
    assert first["dest"] == workspace / "staged/index.bin"
    assert second["blob_id"] == "f" * 32
    assert second["expected_sha256"] == "d" * 64
    assert second["dest"] == workspace / "staged/camera.bin"
    assert staged.index.blob_id == "e" * 32
    assert staged.index.local_path == "staged/index.bin"
    assert staged.camera.blob_id == "f" * 32
    assert staged.camera.local_path == "staged/camera.bin"

    with pytest.raises(cli.AiTaskCliError) as exc:
        cli.TaskPinDownloader(_FakeDownloadClient(mismatch=True))(
            workspace, _download_request())
    assert exc.value.code == cli.k_err_download


def _execution_snapshot(*, protocol_name: str,
                        base_url: str = cli.k_r4_base_url,
                        model: str = k_model,
                        expected_model: str = k_model) -> Dict[str, Any]:
    return {
        "task_id": k_task,
        "window_id": "2" * 32,
        "task_kind": task_plan.k_task_annotation,
        "episode_id": "7",
        "start_us": 0,
        "end_us": 5_000_000,
        "source": {
            "package_id": "pkg-source", "version": 3,
            "manifest_digest": "a" * 64,
        },
        "preview": {
            "package_id": "pkg-preview", "version": 4,
            "manifest_digest": "b" * 64,
        },
        "preview_source_version": 1,
        "preview_index": {"blob_id": "e" * 32, "sha256": "c" * 64},
        "camera": {
            "camera_key": "front", "preview_blob_id": "f" * 32,
            "preview_sha256": "d" * 64,
        },
        "input_manifest_digest": "1" * 64,
        "workspace_raw_digest": "2" * 64,
        "model_profile": {
            "protocol": protocol_name,
            "output_mode": "prompt_json",
            "base_url": base_url,
            "model": model,
            "expected_response_model": expected_model,
            "max_output_tokens": 4096,
            "temperature": None,
            "chat_token_field": "max_tokens",
        },
        "labels": {"interval": [k_label], "point": []},
        "label_names": {k_label: "pick"},
        "arms": ["left", "right", "both"],
        "qc_segments": [],
        "qc_annotation": None,
    }


def _task_result(code: Optional[str], *, issued: bool = True,
                 received: bool = True, success: bool = False):
    return task_run.TaskRunResult(
        outcome=executor.WindowExecutionOutcome(
            success=success, code=code, possibly_sent=issued,
            request_digest=None),
        receipt=None,
        provider_call_issued=issued,
        provider_response_received=received)


def test_known_model_invalid_classification_is_closed_and_conservative() -> None:
    assert cli._is_known_model_invalid(_task_result("response_invalid_json"))
    assert cli._should_record_terminal_invalid(
        _task_result("response_invalid_json"))
    assert cli._is_known_model_invalid(_task_result("ai_invalid_result"))
    # Semantic failures are observed but never become a terminal write.
    assert not cli._should_record_terminal_invalid(
        _task_result("ai_invalid_result"))
    assert not cli._is_known_model_invalid(_task_result("ai_some_unknown_error"))
    assert not cli._is_known_model_invalid(_task_result("ai_timeout"))
    assert not cli._is_known_model_invalid(_task_result("ai_send_failed"))
    assert not cli._is_known_model_invalid(
        _task_result("ai_worker_result_response_invalid"))
    assert not cli._is_known_model_invalid(
        _task_result("response_invalid_json", received=False))
    assert not cli._is_known_model_invalid(
        _task_result("response_invalid_json", issued=False))
    assert not cli._is_known_model_invalid(
        _task_result("response_invalid_json", success=True))


def test_lease_clock_adds_actual_monotonic_elapsed(monkeypatch) -> None:
    state = {"now": 1_000_000_000}
    monkeypatch.setattr(cli.time, "monotonic_ns", lambda: state["now"])
    clock = cli._lease_clock(1_000_000_000, 500)
    assert clock() == 500
    state["now"] += 2_500_000_000
    assert clock() == 3000


def test_live_requires_explicit_opt_in(tmp_path: Path) -> None:
    args = SimpleNamespace(
        task_id=k_task, project_id=k_project, user_id=k_user,
        session_file=str(tmp_path / "missing-session"),
        api_url=k_origin, protocol="chat",
        r4_key_file=str(tmp_path / "missing-key"),
        data_dir=str(tmp_path / "data"), call_key=None,
        live=False, verbose=False)
    with pytest.raises(cli.AiTaskCliError) as exc:
        cli._run(args)
    assert exc.value.code == cli.k_err_live_required


def test_success_output_includes_evidence_times_only(tmp_path: Path) -> None:
    plan = task_plan.parse_execution_snapshot(
        _execution_snapshot(protocol_name="chat_completions"))
    grant = SimpleNamespace(
        claim=SimpleNamespace(task_id=k_task, attempt=1))
    evidence_times = {"a" * 32: 0, "b" * 32: 500_000}
    receipt = worker_port.ResultReceipt(
        task_id=k_task, window_id="2" * 32, outcome="SUCCEEDED",
        window_state="SUCCEEDED", task_state="SUCCEEDED", revision=4,
        replayed=False, result_digest="1" * 64)
    result = task_run.TaskRunResult(
        outcome=executor.WindowExecutionOutcome(
            success=True, code=None, possibly_sent=True,
            request_digest="d" * 64, model=k_model,
            result={"schema_version": 1}),
        receipt=receipt, frame_count=2,
        provider_call_issued=True, provider_response_received=True,
        evidence_times_us=evidence_times)
    path_out = cli._write_output(tmp_path, grant, plan, result)
    js = json.loads(path_out.read_text(encoding="utf-8"))
    assert js["evidence_times_us"] == evidence_times
    assert js["frame_count"] == 2
    assert k_session_token not in path_out.read_text(encoding="utf-8")
    assert "lease_token" not in js
    assert oct(stat.S_IMODE(path_out.stat().st_mode)) == "0o600"


def test_select_sender_exact_pinned_chat_or_responses(tmp_path: Path) -> None:
    key = tmp_path / "r4.key"
    chat_plan = task_plan.parse_execution_snapshot(
        _execution_snapshot(protocol_name="chat_completions"))
    chat = cli._select_sender(chat_plan, "chat", str(key))
    assert isinstance(chat, executor.PinnedChatCompletionsSend)
    assert chat.base_url == cli.k_r4_base_url
    assert chat.key_file == key

    responses_plan = task_plan.parse_execution_snapshot(
        _execution_snapshot(protocol_name="responses"))
    responses = cli._select_sender(responses_plan, "responses", str(key))
    assert isinstance(responses, executor.PinnedResponsesSend)
    assert responses.base_url == cli.k_r4_base_url
    assert responses.key_file == key

    with pytest.raises(cli.AiTaskCliError) as exc:
        cli._select_sender(chat_plan, "responses", str(key))
    assert exc.value.code == cli.k_err_protocol

    other_model_plan = task_plan.parse_execution_snapshot(
        _execution_snapshot(protocol_name="chat_completions",
                            model="other-model"))
    with pytest.raises(cli.AiTaskCliError) as exc_model:
        cli._select_sender(other_model_plan, "chat", str(key))
    assert exc_model.value.code == cli.k_err_model
    assert not key.exists()  # selector must not read/touch the key


class _SequenceSession:
    """按顺序返回预设响应的本地 session；记录每次调用，不做网络。"""

    def __init__(self, responses: list[Any]) -> None:
        self.responses = list(responses)
        self.calls: list[tuple[str, str, Dict[str, Any]]] = []
        self.trust_env = True

    def request(self, method: str, url: str, **kwargs: Any) -> _FakeResponse:
        self.calls.append((method, url, dict(kwargs)))
        item = self.responses.pop(0)
        if isinstance(item, Exception):
            raise item
        if isinstance(item, tuple):
            return _FakeResponse(item[0], item[1])
        return _FakeResponse(200, item)

    def close(self) -> None:
        pass


def _queue_client(session: _SequenceSession) -> StorageClient:
    return _client(session)


def test_poll_next_qc_get_header_shapes_and_no_query(tmp_path: Path) -> None:
    session = _SequenceSession([
        {"task_id": k_task},
        {"next_cursor": "2" * 32},
        (204, None),
    ])
    client = _queue_client(session)
    try:
        first = cli._poll_next_qc(
            client, _scope(), None, origin=k_origin)
        assert first.task_id == k_task
        assert first.exhausted is False
        method, url, kwargs = session.calls[0]
        assert method == "GET"
        assert url == f"{k_origin}{cli.k_queue_path}"
        assert kwargs["headers"].get(cli.k_queue_after_header) is None
        assert kwargs["json"] is None
        assert kwargs["params"] is None
        assert kwargs["allow_redirects"] is False

        second = cli._poll_next_qc(
            client, _scope(), k_task, origin=k_origin)
        assert second.next_cursor == "2" * 32
        assert second.task_id is None
        method, url, kwargs = session.calls[1]
        assert method == "GET"
        assert kwargs["headers"][cli.k_queue_after_header] == k_task
        assert kwargs["json"] is None
        assert kwargs["params"] is None

        third = cli._poll_next_qc(
            client, _scope(), "2" * 32, origin=k_origin)
        assert third.exhausted is True
        assert third.task_id is None
        assert third.next_cursor is None
        assert len(session.calls) == 3
    finally:
        client.close()


def test_poll_next_qc_rejects_malformed_without_retry(tmp_path: Path) -> None:
    bad_cases = [
        ({"task_id": k_task, "next_cursor": "2" * 32}, cli.k_err_queue),
        ({"task_id": "not-an-id"}, cli.k_err_queue),
        ({"next_cursor": "x" * 32}, cli.k_err_queue_cursor),
        ({}, cli.k_err_queue),
        ((500, {"error": "boom"}), cli.k_err_queue),
    ]
    for body, code in bad_cases:
        session = _SequenceSession([body])
        client = _queue_client(session)
        try:
            with pytest.raises(cli.AiTaskCliError) as exc:
                cli._poll_next_qc(client, _scope(), None, origin=k_origin)
            assert exc.value.code == code
            assert len(session.calls) == 1
        finally:
            client.close()

    # A malformed cursor must be rejected before any request is sent.
    session = _SequenceSession([])
    client = _queue_client(session)
    try:
        with pytest.raises(cli.AiTaskCliError) as exc_cursor:
            cli._poll_next_qc(
                client, _scope(), "not-an-id", origin=k_origin)
        assert exc_cursor.value.code == cli.k_err_queue_cursor
        assert session.calls == []
    finally:
        client.close()


def test_poll_next_qc_transport_error_is_single_attempt(tmp_path: Path) -> None:
    session = _SequenceSession([RuntimeError("network down")])
    client = _queue_client(session)
    try:
        with pytest.raises(cli.AiTaskCliError) as exc:
            cli._poll_next_qc(client, _scope(), None, origin=k_origin)
        assert exc.value.code == cli.k_err_queue
        assert len(session.calls) == 1
    finally:
        client.close()


def test_parser_serve_qc_is_mutually_exclusive_with_task_id() -> None:
    parser = cli._parser()
    base = [
        "--project-id", k_project, "--user-id", k_user,
        "--session-file", "/tmp/session", "--api-url", k_origin,
        "--r4-key-file", "/tmp/key",
    ]
    with pytest.raises(SystemExit) as exc:
        parser.parse_args(["--task-id", k_task, "--serve-qc", *base])
    assert exc.value.code == 2
    args = parser.parse_args(["--serve-qc", *base])
    assert args.serve_qc is True
    assert args.task_id is None
    # Default is resident (0) with production pacing; finite polls are opt-in.
    assert args.serve_qc_max_polls == 0
    assert args.serve_qc_poll_interval_ms == 2000
    assert cli.k_default_serve_qc_max_polls == 0
    assert cli.k_default_serve_qc_poll_interval_ms == 2000


def test_serve_qc_requires_production(tmp_path: Path) -> None:
    args = SimpleNamespace(
        task_id=None, serve_qc=True, project_id=k_project,
        user_id=k_user, session_file=str(tmp_path / "missing-session"),
        api_url=k_origin, protocol="chat",
        r4_key_file=str(tmp_path / "missing-key"),
        data_dir=str(tmp_path / "data"), call_key=None,
        live=True, verbose=False, production=False,
        serve_qc_max_polls=2, serve_qc_poll_interval_ms=0)
    with pytest.raises(cli.AiTaskCliError) as exc:
        cli._run(args)
    assert exc.value.code == cli.k_err_serve_mode


def _serve_args(tmp_path: Path, *, max_polls: int = 5) -> SimpleNamespace:
    return SimpleNamespace(
        task_id=None, serve_qc=True, project_id=k_project,
        user_id=k_user, session_file=str(tmp_path / "session"),
        api_url=k_origin, protocol="chat",
        r4_key_file=str(tmp_path / "key"),
        data_dir=str(tmp_path / "data"), call_key=None,
        live=True, verbose=False, production=True,
        serve_qc_max_polls=max_polls, serve_qc_poll_interval_ms=0)


def test_serve_qc_resets_cursor_and_advances_past_claim_conflict(
        tmp_path: Path, monkeypatch) -> None:
    task_a = "1" * 32
    task_b = "2" * 32
    cursor_c = "3" * 32
    polls = [
        cli.QueuePoll(task_id=task_a),
        cli.QueuePoll(task_id=task_b),
        cli.QueuePoll(next_cursor=cursor_c),
        cli.QueuePoll(exhausted=True),
        cli.QueuePoll(task_id=task_a),
    ]
    seen_after: list[Optional[str]] = []

    def _fake_poll(client, scope, after, *, origin, production=False,
                   claim_schema=None):
        seen_after.append(after)
        return polls.pop(0)

    claim_calls: list[str] = []

    def _fake_claim(client, scope, task_id, *, origin, production=False,
                    claim_schema_version=2):
        claim_calls.append(task_id)
        if task_id == task_a:
            raise worker_port.AiWorkerPortError(
                worker_port.k_err_claim_rejected, status=409)
        return object(), SimpleNamespace(
            plan=SimpleNamespace(task_kind=task_plan.k_task_qc)), 0

    executed: list[str] = []

    def _fake_execute(args, *, client, data_dir, task_id, port, grant,
                      n_claim_anchor_ns, label="one-shot"):
        executed.append(task_id)
        return 0, _task_result(None, success=True), False

    monkeypatch.setattr(cli, "_poll_next_qc", _fake_poll)
    monkeypatch.setattr(cli, "_claim_exact_task", _fake_claim)
    monkeypatch.setattr(cli, "_execute_claimed", _fake_execute)

    rc = cli._run_serve_qc(
        _serve_args(tmp_path), client=object(), scope=_scope(),
        origin=k_origin, data_dir=tmp_path)

    assert rc == 0
    assert seen_after == [None, task_a, task_b, cursor_c, None]
    assert claim_calls == [task_a, task_b, task_a]
    assert executed == [task_b]
    assert polls == []


def test_serve_qc_stops_on_ambiguous_or_unauthorized_claim(
        tmp_path: Path, monkeypatch) -> None:
    task_a = "1" * 32
    for exc in (
            worker_port.AiWorkerPortError(
                worker_port.k_err_claim_ambiguous, status=0,
                possibly_applied=True),
            worker_port.AiWorkerPortError(
                worker_port.k_err_claim_rejected, status=403),
    ):
        polls = [cli.QueuePoll(task_id=task_a)]
        n_claim = {"n": 0}

        def _fake_poll(client, scope, after, *, origin, production=False,
                   claim_schema=None):
            return polls.pop(0)

        def _fake_claim(client, scope, task_id, *, origin, production=False,
                    claim_schema_version=2):
            n_claim["n"] += 1
            raise exc

        def _fake_execute(*args, **kwargs):
            raise AssertionError("must not execute after a rejected claim")

        monkeypatch.setattr(cli, "_poll_next_qc", _fake_poll)
        monkeypatch.setattr(cli, "_claim_exact_task", _fake_claim)
        monkeypatch.setattr(cli, "_execute_claimed", _fake_execute)

        with pytest.raises(worker_port.AiWorkerPortError) as caught:
            cli._run_serve_qc(
                _serve_args(tmp_path), client=object(), scope=_scope(),
                origin=k_origin, data_dir=tmp_path)
        assert caught.value is exc
        assert n_claim["n"] == 1


def test_poll_next_qc_unchanged_cursor_is_rejected(tmp_path: Path) -> None:
    session = _SequenceSession([{"next_cursor": k_task}])
    client = _queue_client(session)
    try:
        with pytest.raises(cli.AiTaskCliError) as exc:
            cli._poll_next_qc(
                client, _scope(), k_task, origin=k_origin)
        assert exc.value.code == cli.k_err_queue_cursor
        assert len(session.calls) == 1
    finally:
        client.close()


def test_serve_qc_stops_on_ambiguous_execution(
        tmp_path: Path, monkeypatch) -> None:
    task_a = "1" * 32
    polls = [cli.QueuePoll(task_id=task_a)]

    def _fake_poll(client, scope, after, *, origin, production=False,
                   claim_schema=None):
        return polls.pop(0)

    def _fake_claim(client, scope, task_id, *, origin, production=False,
                    claim_schema_version=2):
        return object(), SimpleNamespace(
            plan=SimpleNamespace(task_kind=task_plan.k_task_qc)), 0

    def _fake_execute(args, *, client, data_dir, task_id, port, grant,
                      n_claim_anchor_ns, label="one-shot"):
        return 2, _task_result("ai_send_failed", issued=True,
                               received=False), True

    monkeypatch.setattr(cli, "_poll_next_qc", _fake_poll)
    monkeypatch.setattr(cli, "_claim_exact_task", _fake_claim)
    monkeypatch.setattr(cli, "_execute_claimed", _fake_execute)

    rc = cli._run_serve_qc(
        _serve_args(tmp_path), client=object(), scope=_scope(),
        origin=k_origin, data_dir=tmp_path)

    assert rc == 2
    assert polls == []


def test_poll_next_qc_rejects_wrong_cursor_direction(tmp_path: Path) -> None:
    after = "2" * 32
    for body in ({"task_id": "1" * 32}, {"next_cursor": "1" * 32}):
        session = _SequenceSession([body])
        client = _queue_client(session)
        try:
            with pytest.raises(cli.AiTaskCliError) as exc:
                cli._poll_next_qc(
                    client, _scope(), after, origin=k_origin)
            assert exc.value.code == cli.k_err_queue_cursor
            assert len(session.calls) == 1
        finally:
            client.close()


def test_serve_qc_default_is_resident_and_paced(
        tmp_path: Path, monkeypatch) -> None:
    args = _serve_args(tmp_path)
    args.serve_qc_max_polls = 0
    args.serve_qc_poll_interval_ms = 2000
    calls = {"n": 0}

    def _fake_poll(client, scope, after, *, origin, production=False,
                   claim_schema=None):
        calls["n"] += 1
        if calls["n"] >= 2:
            raise KeyboardInterrupt
        return cli.QueuePoll(exhausted=True)

    sleeps: list[float] = []
    monkeypatch.setattr(cli, "_poll_next_qc", _fake_poll)
    monkeypatch.setattr(cli.time, "sleep", lambda value: sleeps.append(value))

    rc = cli._run_serve_qc(
        args, client=object(), scope=_scope(), origin=k_origin,
        data_dir=tmp_path)

    assert rc == 0
    assert calls["n"] == 2
    assert sleeps == [2.0]


class _RecordingPort:
    def __init__(self) -> None:
        self.calls: list[Dict[str, Any]] = []

    def record_result(self, claim, window_id, **kwargs: Any) -> None:
        self.calls.append({"window_id": window_id, **kwargs})


def _claimed_args(tmp_path: Path, *, production: bool = False
                  ) -> SimpleNamespace:
    return SimpleNamespace(
        production=production, protocol="chat",
        r4_key_file=str(tmp_path / "key"), call_key=None, verbose=False)


def _production_qc_snapshot() -> Dict[str, Any]:
    js = _execution_snapshot(protocol_name="chat_completions")
    js["task_kind"] = task_plan.k_task_qc
    js["labels"] = {}
    js["label_names"] = {}
    js["arms"] = []
    js["qc_segments"] = [{
        "event_id": "a" * 32,
        "kind": "interval",
        "label_id": k_label,
        "label_name": "pick",
        "start_us": 1_000_000,
        "end_us": 2_000_000,
        "attrs": {"arm": "left", "object_id": None},
    }]
    js["qc_annotation"] = {
        "path": "annotations/episode-7.json",
        "blob_id": "b" * 32,
        "sha256": "c" * 64,
    }
    return js


def _claimed_grant(plan):
    return SimpleNamespace(
        plan=plan,
        lease_token=k_lease_token,
        claim=SimpleNamespace(
            task_id=k_task, attempt=1, server_now_ms=1_000_000,
            lease_expires_ms=1_300_000, revision=2))


def test_production_qc_stage_failure_reports_terminal_missing(
        tmp_path: Path, monkeypatch) -> None:
    plan = task_plan.parse_execution_snapshot(_production_qc_snapshot())
    port = _RecordingPort()

    def _fail_stage(**kwargs):
        raise task_run.AiTaskRunError(task_run.k_err_download)

    monkeypatch.setattr(task_run, "stage_preview_bundle", _fail_stage)

    rc, result, b_stop = cli._execute_claimed(
        _claimed_args(tmp_path, production=True), client=object(),
        data_dir=tmp_path,
        task_id=k_task, port=port, grant=_claimed_grant(plan),
        n_claim_anchor_ns=0)

    assert rc == 2
    assert b_stop is False
    assert result.outcome.code == task_run.k_err_download
    assert result.outcome.possibly_sent is False
    assert port.calls == [{
        "window_id": plan.window_id,
        "call_key": port.calls[0]["call_key"],
        "outcome": "MISSING",
        "error_code": "ai_missing_input",
    }]


def test_production_qc_decode_timeout_reports_terminal_missing_once(
        tmp_path: Path, monkeypatch) -> None:
    """解码硬超时是安全预发送失败：按既有契约回报一次 MISSING，不发送模型请求。"""
    plan = task_plan.parse_execution_snapshot(_production_qc_snapshot())
    port = _RecordingPort()

    def _stage(**kwargs):
        return SimpleNamespace()

    def _run(**kwargs):
        return _task_result(media.k_err_decode_timeout,
                            issued=False, received=False)

    monkeypatch.setattr(task_run, "stage_preview_bundle", _stage)
    monkeypatch.setattr(task_run, "run_task_once", _run)

    rc, result, b_stop = cli._execute_claimed(
        _claimed_args(tmp_path, production=True), client=object(),
        data_dir=tmp_path, task_id=k_task, port=port,
        grant=_claimed_grant(plan), n_claim_anchor_ns=0)

    assert rc == 2
    assert b_stop is False, "回报成功后常驻 QC 循环应继续"
    assert result.outcome.code == media.k_err_decode_timeout
    assert result.outcome.possibly_sent is False
    assert result.provider_call_issued is False
    assert port.calls == [{
        "window_id": plan.window_id,
        "call_key": port.calls[0]["call_key"],
        "outcome": "MISSING",
        "error_code": "ai_missing_input",
    }], "解码超时必须以既有安全预发送契约回报一次 MISSING"


def test_production_qc_decode_timeout_report_failure_stops_serve(
        tmp_path: Path, monkeypatch) -> None:
    """MISSING 回报失败时 fail-closed：不得继续处理下一个任务。"""
    plan = task_plan.parse_execution_snapshot(_production_qc_snapshot())

    class _FailingPort:
        def __init__(self) -> None:
            self.calls: list = []

        def record_result(self, *args, **kwargs):
            self.calls.append((args, kwargs))
            raise worker_port.AiWorkerPortError(
                worker_port.k_err_result_ambiguous, status=0,
                possibly_applied=True)

    port = _FailingPort()

    def _stage(**kwargs):
        return SimpleNamespace()

    def _run(**kwargs):
        return _task_result(media.k_err_decode_timeout,
                            issued=False, received=False)

    monkeypatch.setattr(task_run, "stage_preview_bundle", _stage)
    monkeypatch.setattr(task_run, "run_task_once", _run)

    rc, result, b_stop = cli._execute_claimed(
        _claimed_args(tmp_path, production=True), client=object(),
        data_dir=tmp_path, task_id=k_task, port=port,
        grant=_claimed_grant(plan), n_claim_anchor_ns=0)

    assert rc == 2
    assert result.outcome.code == media.k_err_decode_timeout
    assert len(port.calls) == 1, "只允许尝试回报一次，不得重试"
    assert b_stop is True, "回报未确认时必须停止，避免静默丢任务"


def test_serve_qc_continues_with_next_task_after_acknowledged_timeout(
        tmp_path: Path, monkeypatch) -> None:
    """一个任务解码超时后，常驻循环必须继续领取并执行下一个任务。"""
    task_a = "1" * 32
    task_b = "2" * 32
    polls = [cli.QueuePoll(task_id=task_a), cli.QueuePoll(task_id=task_b),
             cli.QueuePoll(exhausted=True)]
    executed: list = []

    def _fake_poll(client, scope, after, *, origin, production=False,
                   claim_schema=None):
        return polls.pop(0)

    def _fake_claim(client, scope, task_id, *, origin, production=False,
                    claim_schema_version=2):
        return object(), SimpleNamespace(
            plan=SimpleNamespace(task_kind=task_plan.k_task_qc)), 0

    def _fake_execute(args, *, client, data_dir, task_id, port, grant,
                      n_claim_anchor_ns, label="one-shot"):
        executed.append(task_id)
        if task_id == task_a:
            return 2, _task_result(media.k_err_decode_timeout,
                                   issued=False, received=False), False
        return 0, _task_result(None, success=True), False

    monkeypatch.setattr(cli, "_poll_next_qc", _fake_poll)
    monkeypatch.setattr(cli, "_claim_exact_task", _fake_claim)
    monkeypatch.setattr(cli, "_execute_claimed", _fake_execute)
    args = _serve_args(tmp_path)
    args.serve_qc_max_polls = 3

    rc = cli._run_serve_qc(args, client=object(), scope=_scope(),
                           origin=k_origin, data_dir=tmp_path)

    assert rc == 0
    assert executed == [task_a, task_b], "超时任务之后的下一任务未执行"


def test_serve_qc_stops_when_timeout_report_not_acknowledged(
        tmp_path: Path, monkeypatch) -> None:
    """超时回报未确认时不得越过该任务继续领取下一个。"""
    task_a = "1" * 32
    task_b = "2" * 32
    polls = [cli.QueuePoll(task_id=task_a), cli.QueuePoll(task_id=task_b)]
    executed: list = []

    def _fake_poll(client, scope, after, *, origin, production=False,
                   claim_schema=None):
        return polls.pop(0)

    def _fake_claim(client, scope, task_id, *, origin, production=False,
                    claim_schema_version=2):
        return object(), SimpleNamespace(
            plan=SimpleNamespace(task_kind=task_plan.k_task_qc)), 0

    def _fake_execute(args, *, client, data_dir, task_id, port, grant,
                      n_claim_anchor_ns, label="one-shot"):
        executed.append(task_id)
        return 2, _task_result(media.k_err_decode_timeout,
                               issued=False, received=False), True

    monkeypatch.setattr(cli, "_poll_next_qc", _fake_poll)
    monkeypatch.setattr(cli, "_claim_exact_task", _fake_claim)
    monkeypatch.setattr(cli, "_execute_claimed", _fake_execute)
    args = _serve_args(tmp_path)
    args.serve_qc_max_polls = 3

    rc = cli._run_serve_qc(args, client=object(), scope=_scope(),
                           origin=k_origin, data_dir=tmp_path)

    assert rc == 2
    assert executed == [task_a], "回报未确认时必须停止，不得继续下一个任务"


@pytest.mark.parametrize("code", [
    "ai_invalid_result", "ai_review_coverage", "ai_review_evidence",
])
def test_production_qc_validator_failure_reports_terminal_invalid(
        tmp_path: Path, monkeypatch, code: str) -> None:
    plan = task_plan.parse_execution_snapshot(_production_qc_snapshot())
    port = _RecordingPort()

    def _stage(**kwargs):
        return SimpleNamespace()

    def _run(**kwargs):
        return _task_result(code)

    monkeypatch.setattr(task_run, "stage_preview_bundle", _stage)
    monkeypatch.setattr(task_run, "run_task_once", _run)

    rc, result, b_stop = cli._execute_claimed(
        _claimed_args(tmp_path, production=True), client=object(),
        data_dir=tmp_path, task_id=k_task, port=port,
        grant=_claimed_grant(plan), n_claim_anchor_ns=0)

    assert rc == 2
    assert b_stop is False
    assert result.outcome.code == code
    assert port.calls == [{
        "window_id": plan.window_id,
        "call_key": port.calls[0]["call_key"],
        "outcome": "INVALID",
        "error_code": "ai_invalid_result",
    }]


def test_serve_qc_resident_clamps_zero_interval(
        tmp_path: Path, monkeypatch) -> None:
    args = _serve_args(tmp_path)
    args.serve_qc_max_polls = 0
    args.serve_qc_poll_interval_ms = 0
    calls = {"n": 0}

    def _fake_poll(client, scope, after, *, origin, production=False,
                   claim_schema=None):
        calls["n"] += 1
        if calls["n"] >= 2:
            raise KeyboardInterrupt
        return cli.QueuePoll(exhausted=True)

    sleeps: list[float] = []
    monkeypatch.setattr(cli, "_poll_next_qc", _fake_poll)
    monkeypatch.setattr(cli.time, "sleep", lambda value: sleeps.append(value))

    rc = cli._run_serve_qc(
        args, client=object(), scope=_scope(), origin=k_origin,
        data_dir=tmp_path)

    assert rc == 0
    assert sleeps == [cli.k_default_serve_qc_poll_interval_ms / 1000.0]


def test_isolated_semantic_error_remains_observed_non_terminal(
        tmp_path: Path, monkeypatch) -> None:
    plan = task_plan.parse_execution_snapshot(
        _execution_snapshot(protocol_name="chat_completions"))
    port = _RecordingPort()

    def _stage(**kwargs):
        return SimpleNamespace()

    def _run(**kwargs):
        return _task_result("ai_invalid_result")

    monkeypatch.setattr(task_run, "stage_preview_bundle", _stage)
    monkeypatch.setattr(task_run, "run_task_once", _run)

    rc, result, b_stop = cli._execute_claimed(
        _claimed_args(tmp_path), client=object(), data_dir=tmp_path,
        task_id=k_task, port=port, grant=_claimed_grant(plan),
        n_claim_anchor_ns=0)

    assert rc == 2
    assert b_stop is False
    assert result.outcome.code == "ai_invalid_result"
    assert port.calls == []


def test_isolated_stage_failure_still_propagates(
        tmp_path: Path, monkeypatch) -> None:
    plan = task_plan.parse_execution_snapshot(
        _execution_snapshot(protocol_name="chat_completions"))
    port = _RecordingPort()

    def _fail_stage(**kwargs):
        raise task_run.AiTaskRunError(task_run.k_err_download)

    monkeypatch.setattr(task_run, "stage_preview_bundle", _fail_stage)

    with pytest.raises(task_run.AiTaskRunError) as exc:
        cli._execute_claimed(
            _claimed_args(tmp_path), client=object(), data_dir=tmp_path,
            task_id=k_task, port=port, grant=_claimed_grant(plan),
            n_claim_anchor_ns=0)
    assert exc.value.code == task_run.k_err_download
    assert port.calls == []


@pytest.mark.parametrize("plan", [
    None,
    SimpleNamespace(task_kind=task_plan.k_task_annotation),
])
def test_serve_qc_rejects_missing_or_annotation_plan(
        tmp_path: Path, monkeypatch, plan) -> None:
    def _fake_claim(client, scope, task_id, *, origin, production=False,
                    claim_schema_version=2):
        return object(), SimpleNamespace(plan=plan), 0

    monkeypatch.setattr(cli, "_claim_exact_task", _fake_claim)

    with pytest.raises(cli.AiTaskCliError) as exc:
        cli._serve_one_task(
            _serve_args(tmp_path), client=object(), scope=_scope(),
            origin=k_origin, data_dir=tmp_path, task_id="1" * 32)
    assert exc.value.code == cli.k_err_queue
