"""One-shot authenticated AI task runner for the isolated browser E2E.

This worker-local CLI is deliberately *not* the production worker loop. It:

1. reads an owner-only program-session token file and an explicitly selected
   project/user/task; verifies the session's current project is exactly that
   project (it never lists or selects projects);
2. binds a narrow loopback platform adapter to the coordinator-supplied
   dedicated origin, only permits the selected task's claim/begin-call/result
   paths, and uses no proxy, redirect, session refresh or retry;
3. claims the selected task with the separate versioned
   ``POST /v1/ai-tasks/{id}/claim`` ``{schema_version: 2}`` method;
4. downloads exactly the plan's preview index and camera pins with
   ``StorageClient.download_ai_task_blob`` using the task lease envelope;
5. stages them through :func:`ai_task_run.stage_preview_bundle` and runs
   :func:`ai_task_run.run_task_once` exactly once;
6. selects the exact pinned Chat/Responses sender from a worker-local key file
   (never a browser key), and writes a local user-only copy only after the
   platform accepted the validated advisory inline result.

Live platform/model calls require an explicit ``--live`` opt-in. This CLI does
not call generic ``/v1/auth/session`` or any package/project route; project and
user scope are declared to the dedicated claim/begin/result route, which must
enforce them server-side.

No logging of tokens, lease values, key contents, raw provider bodies or media
data. Ambiguous outcomes are returned once and never retried.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import secrets
import shutil
import stat
import tempfile
import time
import uuid
from collections.abc import Mapping
from dataclasses import dataclass
from pathlib import Path
from typing import Any, Optional
from urllib.parse import urlsplit

import requests

from sp_client.client import StorageClient
from sp_client.errors import SpError
from sp_client.retry import RetryPolicy
from sp_client.transport import Transport

from . import ai_prompts as prompts
from . import ai_responses_protocol as protocol
from . import ai_task_plan as task_plan
from . import ai_task_run as task_run
from . import ai_window_executor as executor
from . import ai_window_media as media
from . import ai_window_result as validator
from . import ai_worker_port as worker_port

k_r4_base_url = protocol.k_approved_r4codes_base_url
k_approved_model = "deepseek-v4.1-flash"
k_expected_model = "deepseek-v4.1-flash"
k_forbidden_api_ports = frozenset({18080, 5173, 15173})
k_production_api_ports_excluded = frozenset({4173, 5173, 15173})
k_min_api_port = 1024
k_max_api_port = 65535
k_default_data_dir = "/tmp/opencode/sp-ai-task-one-shot"
k_max_session_file_bytes = 4096
k_session_token_chars = 128

# Dedicated QC queue endpoint. 它是项目专用 Worker 凭据可读的只读路由；
# 不带查询参数、不带项目覆盖，游标只通过显式 header 传入。
k_queue_path = "/v1/ai-tasks/next-qc"
k_queue_after_header = "x-ai-queue-after"
# 同步三路 QC 的显式 opt-in：队列 GET 带 `X-AI-Claim-Schema: 3`。旧候选响应
# 形状（只含 task_id / next_cursor）保持不变；新候选额外带 claim_schema_version=3。
k_queue_claim_schema_header = "x-ai-claim-schema"
k_claim_schema_sync = 3
# 默认常驻：0 表示一直轮询直到 SIGTERM/Ctrl+C；显式正数只用于有界测试。
k_default_serve_qc_max_polls = 0
k_max_serve_qc_max_polls = 10_000
# 生产默认 2s 轮询间隔；0 仅用于有界测试夹具，帮助字符串与 README 都明确这一点。
k_default_serve_qc_poll_interval_ms = 2000
k_max_serve_qc_poll_interval_ms = 60_000

# 无模型调用的预发送失败中，只有“输入/物料化确实不可用”的稳定 code 才允许
# 以 MISSING/ai_missing_input 终止该窗口；配置/计划/租约错误不误报为缺失。
# 隔离解码子进程异常退出与解码超时都发生在本进程任何模型调用之前，沿用同一契约。
k_terminal_invalid_error_code = "ai_invalid_result"
k_terminal_missing_error_code = "ai_missing_input"
k_stage_missing_codes = frozenset({
    task_run.k_err_download,
    task_run.k_err_preview,
    # 隔离解码子进程异常退出/请求构造失败：与解码超时一样发生在任何模型调用之前，
    # 复用既有“安全预发送失败 -> MISSING”契约，不新造终止分类。
    task_run.k_err_media_process,
    media.k_err_input_missing,
    media.k_err_input_size,
    media.k_err_input_hash,
    media.k_err_index_missing,
    media.k_err_index_corrupt,
    media.k_err_index_source_mismatch,
    media.k_err_episode_missing,
    media.k_err_episode_duplicate,
    media.k_err_camera_missing,
    media.k_err_camera_gap,
    media.k_err_window_gap,
    media.k_err_manifest_duplicate,
    media.k_err_path_invalid,
    media.k_err_path_escape,
    media.k_err_frame_count_mismatch,
    media.k_err_missing_frame_time_origin,
    media.k_err_frame_timestamps_invalid,
    media.k_err_missing_media_pts,
    media.k_err_probe_unavailable,
    media.k_err_unsupported_codec,
    media.k_err_unsupported_pix_fmt,
    media.k_err_decode_open_failed,
    media.k_err_decode_timeout,
    media.k_err_decode_frame_limit,
    media.k_err_jpeg_encode_failed,
    media.k_err_sync_cameras,
    media.k_err_sync_coverage,
    media.k_err_sync_pts,
    media.k_err_sync_skew,
    media.k_err_sync_tail,
})
# 已领取任务在精确 claim 时可能因状态冲突而返回这些确定性 4xx；这些情况下
# 游标推进到该 task 之后以避免饿死后续任务，而不是反复重领同一个任务。
k_claim_conflict_statuses = frozenset({404, 409, 410, 412, 422})

# Stable, finite blocker codes; never include token/lease/path/body values.
k_err_invalid_input = "ai_task_cli_invalid_input"
k_err_origin = "ai_task_cli_origin_invalid"
k_err_live_required = "ai_task_cli_live_opt_in_required"
k_err_session_file = "ai_task_cli_session_file_invalid"
k_err_scope = "ai_task_cli_scope_mismatch"
k_err_task = "ai_task_cli_task_invalid"
k_err_protocol = "ai_task_cli_protocol_mismatch"
k_err_model = "ai_task_cli_model_not_approved"
k_err_platform_path = "ai_task_cli_platform_path_not_allowed"
k_err_platform_scope = "ai_task_cli_platform_scope_mismatch"
k_err_platform_task = "ai_task_cli_platform_cross_task"
k_err_download = "ai_task_cli_download_invalid"
k_err_output = "ai_task_cli_output_write_failed"
k_err_queue = "ai_task_cli_queue_invalid"
k_err_queue_cursor = "ai_task_cli_queue_cursor_invalid"
k_err_serve_mode = "ai_task_cli_serve_mode_invalid"

_re_id = re.compile(r"[0-9a-f]{32}")
_re_session = re.compile(r"[0-9a-f]{128}")
_k_claim_path = re.compile(r"^/v1/ai-tasks/([0-9a-f]{32})/claim$")
_k_begin_path = re.compile(
    r"^/v1/ai-tasks/([0-9a-f]{32})/windows/([0-9a-f]{32})/begin-call$")
_k_result_path = re.compile(
    r"^/v1/ai-tasks/([0-9a-f]{32})/windows/([0-9a-f]{32})/result$")


class AiTaskCliError(Exception):
    """typed, static blocker; never carries credentials or raw responses."""

    def __init__(self, code: str, detail: str = "") -> None:
        super().__init__(code)
        self.code = code
        self.detail = detail


def _fail(code: str, detail: str = "") -> None:
    raise AiTaskCliError(code, detail)


def _is_id(value: Any) -> bool:
    return isinstance(value, str) and _re_id.fullmatch(value) is not None


def _validate_api_origin(value: Any, *, production: bool = False) -> str:
    """Return the exact dedicated canonical loopback origin.

    The fixture path cannot contact the normal service (port 18080).
    Production explicitly permits the co-located server, not a Web preview.
    """
    if not isinstance(value, str):
        _fail(k_err_origin, "API origin must be a string")
    try:
        split = urlsplit(value)
        n_port = split.port
    except ValueError:
        _fail(k_err_origin, "API origin is invalid")
    if split.scheme != "http" or split.hostname != "127.0.0.1" or \
            split.username is not None or split.password is not None or \
            split.path != "" or split.query or split.fragment:
        _fail(k_err_origin, "API origin must be http://127.0.0.1:<port>")
    forbidden = k_production_api_ports_excluded if production else k_forbidden_api_ports
    if n_port is None or not k_min_api_port <= n_port <= k_max_api_port or n_port in forbidden:
        _fail(k_err_origin, "API port is not an allowed dedicated port")
    str_canonical = f"http://127.0.0.1:{n_port}"
    if value != str_canonical:
        _fail(k_err_origin, "API origin must be exact canonical form")
    return str_canonical


def _ensure_owner_dir(value: Any) -> Path:
    if not isinstance(value, (str, os.PathLike)):
        _fail(k_err_invalid_input, "data directory is invalid")
    path = Path(value).expanduser()
    if path.is_symlink():
        _fail(k_err_invalid_input, "data directory must not be a symlink")
    try:
        path.mkdir(parents=True, exist_ok=True)
        st = path.stat()
    except OSError:
        _fail(k_err_invalid_input, "data directory cannot be created")
    if not stat.S_ISDIR(st.st_mode) or st.st_uid != os.geteuid():
        _fail(k_err_invalid_input, "data directory must be owned by the current user")
    os.chmod(path, 0o700)
    return path.resolve()


def _read_private_token(value: Any) -> str:
    """Read exactly one 128-lowercase-hex session token from a no-follow fd."""
    if not isinstance(value, (str, os.PathLike)):
        _fail(k_err_session_file, "session file path is invalid")
    path = Path(value).expanduser()
    n_flags = (os.O_RDONLY | getattr(os, "O_NOFOLLOW", 0)
               | getattr(os, "O_CLOEXEC", 0) | getattr(os, "O_NONBLOCK", 0))
    try:
        n_fd = os.open(path, n_flags)
    except OSError:
        _fail(k_err_session_file, "session file cannot be opened safely")
    try:
        st = os.fstat(n_fd)
        if not stat.S_ISREG(st.st_mode) or st.st_uid != os.geteuid():
            _fail(k_err_session_file, "session file must be owner-owned regular file")
        if stat.S_IMODE(st.st_mode) not in (0o400, 0o600):
            _fail(k_err_session_file, "session file must be 0400 or 0600")
        if not 1 <= st.st_size <= k_max_session_file_bytes:
            _fail(k_err_session_file, "session file size is invalid")
        chunks = []
        n_left = k_max_session_file_bytes + 1
        while n_left > 0:
            chunk = os.read(n_fd, n_left)
            if not chunk:
                break
            chunks.append(chunk)
            n_left -= len(chunk)
        data = b"".join(chunks)
    except OSError:
        _fail(k_err_session_file, "session file cannot be read safely")
    finally:
        try:
            os.close(n_fd)
        except OSError:
            pass
    if len(data) > k_max_session_file_bytes:
        _fail(k_err_session_file, "session file size is invalid")
    try:
        token = data.decode("ascii")
    except UnicodeDecodeError:
        _fail(k_err_session_file, "session token must be ASCII hex")
    if token.endswith("\n"):
        token = token[:-1]
    if token.endswith("\r"):
        token = token[:-1]
    if _re_session.fullmatch(token) is None:
        _fail(k_err_session_file,
              "session token must be exactly 128 lowercase hex")
    return token


def make_http_session() -> requests.Session:
    """Return a process-local HTTP session that never uses env proxies."""
    session = requests.Session()
    session.trust_env = False
    return session


def make_client(api_url: str, token: str, data_dir: Path, *,
                production: bool = False) -> StorageClient:
    """Build a one-shot client on the validated dedicated origin only."""
    if not isinstance(token, str) or _re_session.fullmatch(token) is None:
        _fail(k_err_session_file,
              "session token must be exactly 128 lowercase hex")
    str_origin = _validate_api_origin(api_url, production=production)
    session = make_http_session()
    transport = Transport(
        str_origin,
        opt_token=token,
        opt_retry_policy=RetryPolicy(n_max_retries=0),
        b_allow_same_host_redirects=False,
        opt_session=session,
    )
    state_dir = data_dir / "client-state"
    state_dir.mkdir(mode=0o700, parents=True, exist_ok=True)
    os.chmod(state_dir, 0o700)
    return StorageClient(
        str_origin,
        opt_token=token,
        opt_transport=transport,
        path_state_dir=str(state_dir),
        n_max_retries=0,
        b_allow_same_host_redirects=False,
    )


def _scope(project_id: str, user_id: str, token: str
           ) -> worker_port.ProgramSessionScope:
    return worker_port.ProgramSessionScope(
        project_id=project_id,
        user_id=user_id,
        session_digest=hashlib.sha256(token.encode("ascii")).hexdigest(),
    )


k_terminal_invalid_codes = frozenset({
    # Actual provider-reply parse/decoder failures only.
    protocol.k_err_invalid_json,
    protocol.k_err_duplicate_key,
    protocol.k_err_nonfinite,
    protocol.k_err_integer_range,
    protocol.k_err_invalid_unicode,
    protocol.k_err_invalid_envelope,
    protocol.k_err_not_completed,
    protocol.k_err_incomplete,
    protocol.k_err_refused,
    protocol.k_err_unsupported_output,
    protocol.k_err_missing_output,
    protocol.k_err_multiple_texts,
    protocol.k_err_model_mismatch,
    protocol.k_err_not_object,
    protocol.k_err_invalid_usage,
})

k_model_invalid_codes = k_terminal_invalid_codes | frozenset({
    # Production semantic validators after a parsed model response.
    prompts.k_err_invalid_review,
    prompts.k_err_review_identity,
    prompts.k_err_review_coverage,
    prompts.k_err_review_evidence,
    prompts.k_err_review_status,
    prompts.k_err_review_limit,
    prompts.k_err_review_limitations,
    prompts.k_err_review_arm,
    validator.k_err_invalid_result,
    validator.k_err_identity,
    validator.k_err_time,
    validator.k_err_label,
    validator.k_err_evidence,
    validator.k_err_rule,
    validator.k_err_limit,
})


def _is_known_model_invalid(result: task_run.TaskRunResult) -> bool:
    """True only after a proven sender call returned a parsed-but-invalid result.

    `provider_call_issued` is set by the executor only when the exact sender is
    invoked after a verified begin grant; `provider_response_received` is set
    only when that sender returned bytes. The code must be in the closed
    protocol/semantic allowlist. Ambiguous transport/send/result-write and
    unknown failures are never classified and never retried.
    """
    return (result.success is False and
            result.provider_call_issued is True and
            result.provider_response_received is True and
            isinstance(result.outcome.code, str) and
            result.outcome.code in k_model_invalid_codes)


def _should_record_terminal_invalid(result: task_run.TaskRunResult) -> bool:
    """Only actual provider-reply parse errors become a terminal INVALID write."""
    return (_is_known_model_invalid(result) and
            result.outcome.code in k_terminal_invalid_codes)


def _lease_clock(n_anchor_ns: int, n_server_now_ms: int):
    """Conservative clock: server-now at claim + elapsed monotonic time."""
    def _clock() -> int:
        n_elapsed_ms = max(0, (time.monotonic_ns() - n_anchor_ns) // 1_000_000)
        return n_server_now_ms + n_elapsed_ms
    return _clock


def _parse_platform_path(path: str) -> tuple[str, str]:
    if not isinstance(path, str):
        _fail(k_err_platform_path, "platform path is not a string")
    for pattern, kind in (
        (_k_claim_path, "claim"),
        (_k_begin_path, "begin-call"),
        (_k_result_path, "result"),
    ):
        match = pattern.fullmatch(path)
        if match is not None:
            return match.group(1), kind
    _fail(k_err_platform_path, "platform path is not one of the three allowed paths")


@dataclass(frozen=True)
class LoopbackPlatformAdapter:
    """Narrow authenticated adapter bound to one task and one dedicated origin."""

    client: StorageClient
    scope: worker_port.ProgramSessionScope
    task_id: str
    origin: str
    production: bool = False

    def __post_init__(self) -> None:
        if not isinstance(self.scope, worker_port.ProgramSessionScope):
            _fail(k_err_invalid_input, "platform scope is invalid")
        if not _is_id(self.task_id):
            _fail(k_err_task, "platform adapter task id is invalid")
        try:
            str_origin = _validate_api_origin(self.origin, production=self.production)
        except AiTaskCliError:
            raise
        if str_origin != self.origin or \
                getattr(self.client, "endpoint", None) != self.origin:
            _fail(k_err_origin, "platform client is not on the bound origin")
        if getattr(self.client, "transport", None) is None:
            _fail(k_err_invalid_input, "platform client has no transport")

    def __call__(self, scope: worker_port.ProgramSessionScope, path: str,
                 body: Mapping[str, Any]
                 ) -> worker_port.PlatformHttpResponse:
        if scope is not self.scope:
            _fail(k_err_platform_scope, "platform scope is not the bound scope")
        task_id, kind = _parse_platform_path(path)
        if task_id != self.task_id:
            _fail(k_err_platform_task, "platform path crosses the selected task")
        if not isinstance(body, Mapping):
            _fail(k_err_invalid_input, "platform request body is not an object")
        # begin-call 的 v2 证据清单可超过网关默认 16 KiB；仅当 manifest
        # schema_version==2 时显式带 X-AI-Claim-Schema: 3 取得 32 KiB 放宽。
        # 其它路径/旧 schema-1 保持原有 transport 调用形状，不新增 header。
        map_headers = None
        if kind == "begin-call":
            js_manifest = body.get("evidence_manifest")
            if isinstance(js_manifest, Mapping) and \
                    js_manifest.get("schema_version") == 2:
                map_headers = {
                    k_queue_claim_schema_header: str(k_claim_schema_sync)}
        try:
            map_request = {
                "opt_json": dict(body),
                "b_retry": False,
                "b_allow_redirects": False,
            }
            if map_headers is not None:
                map_request["map_headers"] = dict(map_headers)
            response = self.client.transport.request(
                "POST", path, **map_request)
        except SpError as exc:
            status = getattr(exc, "opt_status", 0)
            if not isinstance(status, int) or isinstance(status, bool):
                status = 0
            payload = getattr(exc, "opt_payload", None)
            if not isinstance(payload, Mapping):
                payload = None
            return worker_port.PlatformHttpResponse(status, payload)
        try:
            status = int(response.status_code)
            if status == 204:
                payload = None
            else:
                payload = response.json()
        except Exception:
            payload = None
            status = 0
        finally:
            try:
                response.close()
            except Exception:
                pass
        if not isinstance(payload, Mapping):
            payload = None
        return worker_port.PlatformHttpResponse(status, payload)


@dataclass(frozen=True)
class TaskPinDownloader:
    """Download only plan.preview_index and plan.camera via task lease headers."""

    client: StorageClient

    def __call__(self, workspace: Path, request: task_run.PreviewDownloadRequest
                 ) -> task_run.StagedPreviewFiles:
        if not isinstance(request, task_run.PreviewDownloadRequest):
            _fail(k_err_download, "download request is invalid")
        if not isinstance(workspace, Path):
            _fail(k_err_download, "download workspace is invalid")
        staging = workspace / "staged"
        staging.mkdir(mode=0o700, parents=True, exist_ok=True)
        os.chmod(staging, 0o700)
        index = self._download(
            workspace, "staged/index.bin",
            request.preview_index.blob_id, request.preview_index.sha256,
            request.task_id, request.lease_token)
        camera = self._download(
            workspace, "staged/camera.bin",
            request.camera.preview_blob_id, request.camera.preview_sha256,
            request.task_id, request.lease_token)
        return task_run.StagedPreviewFiles(
            index=task_run.StagedPreviewBlob(
                blob_id=index.str_blob_id,
                local_path="staged/index.bin",
                sha256=index.str_sha256,
                size_bytes=index.n_size,
            ),
            camera=task_run.StagedPreviewBlob(
                blob_id=camera.str_blob_id,
                local_path="staged/camera.bin",
                sha256=camera.str_sha256,
                size_bytes=camera.n_size,
            ),
        )

    def _download(self, workspace: Path, rel: str, blob_id: str,
                  sha256: str, task_id: str, lease_token: str):
        result = self.client.download_ai_task_blob(
            blob_id, workspace / rel,
            task_id=task_id, lease_token=lease_token,
            expected_sha256=sha256, root_dir=workspace)
        if result.str_blob_id != blob_id or \
                result.str_sha256 != sha256 or \
                not isinstance(result.n_size, int) or result.n_size < 0:
            _fail(k_err_download, "downloaded blob metadata did not match pins")
        return result


@dataclass(frozen=True)
class SyncTaskPinDownloader:
    """Download the preview index plus exactly three authorized camera blobs."""

    client: StorageClient

    def __call__(
        self, workspace: Path,
        request: task_run.SyncPreviewDownloadRequest,
    ) -> task_run.StagedSyncPreviewFiles:
        if not isinstance(request, task_run.SyncPreviewDownloadRequest):
            _fail(k_err_download, "sync download request is invalid")
        if not isinstance(workspace, Path):
            _fail(k_err_download, "download workspace is invalid")
        if not isinstance(request.cameras, tuple) or len(request.cameras) != 3:
            _fail(k_err_download, "sync download requires exactly three cameras")
        staging = workspace / "staged"
        staging.mkdir(mode=0o700, parents=True, exist_ok=True)
        os.chmod(staging, 0o700)
        index = self._download(
            workspace, "staged/index.bin",
            request.preview_index.blob_id, request.preview_index.sha256,
            request.task_id, request.lease_token)
        v_cameras = []
        for n_slot, camera in enumerate(request.cameras):
            rel = f"staged/camera-{n_slot}.bin"
            staged = self._download(
                workspace, rel,
                camera.preview_blob_id, camera.preview_sha256,
                request.task_id, request.lease_token)
            v_cameras.append(task_run.StagedPreviewBlob(
                blob_id=staged.str_blob_id,
                local_path=rel,
                sha256=staged.str_sha256,
                size_bytes=staged.n_size,
            ))
        return task_run.StagedSyncPreviewFiles(
            index=task_run.StagedPreviewBlob(
                blob_id=index.str_blob_id,
                local_path="staged/index.bin",
                sha256=index.str_sha256,
                size_bytes=index.n_size,
            ),
            cameras=tuple(v_cameras),
        )

    def _download(self, workspace: Path, rel: str, blob_id: str,
                  sha256: str, task_id: str, lease_token: str):
        result = self.client.download_ai_task_blob(
            blob_id, workspace / rel,
            task_id=task_id, lease_token=lease_token,
            expected_sha256=sha256, root_dir=workspace)
        if result.str_blob_id != blob_id or \
                result.str_sha256 != sha256 or \
                not isinstance(result.n_size, int) or result.n_size < 0:
            _fail(k_err_download, "downloaded blob metadata did not match pins")
        return result


@dataclass(frozen=True)
class QueuePoll:
    """一次 QC 队列轮询的有限结果；绝不含路径、游标正文或服务端错误文本。"""

    exhausted: bool = False
    task_id: Optional[str] = None
    next_cursor: Optional[str] = None
    claim_schema_version: Optional[int] = None


def _poll_next_qc(client: StorageClient, scope: worker_port.ProgramSessionScope,
                  after: Optional[str], *, origin: str,
                  production: bool = False,
                  claim_schema: Optional[int] = None) -> QueuePoll:
    """读取一个有界 QC 候选：200 恰好一个 task_id/next_cursor，204 为空。

    只发送一次 GET，不重试、不带查询参数或项目覆盖。`after` 是上一次处理过的
    canonical 32hex task id；它只进入 ``x-ai-queue-after`` header。

    `claim_schema=3` 时额外带 ``X-AI-Claim-Schema: 3`` opt-in 三路同步 QC。
    同步候选在原有单键 body 上增加 ``claim_schema_version=3``；旧候选形状完全
    不变，因此兼容仍在排队的单路任务。任何畸形/未推进游标都 fail closed。
    """
    if not isinstance(scope, worker_port.ProgramSessionScope):
        _fail(k_err_invalid_input, "queue scope is invalid")
    if claim_schema is not None and claim_schema != k_claim_schema_sync:
        _fail(k_err_invalid_input, "queue claim schema is not supported")
    str_origin = _validate_api_origin(origin, production=production)
    if getattr(client, "endpoint", None) != str_origin:
        _fail(k_err_origin, "queue client is not on the bound origin")
    transport = getattr(client, "transport", None)
    if transport is None:
        _fail(k_err_invalid_input, "queue client has no transport")
    map_headers = {}
    if after is not None:
        if not _is_id(after):
            _fail(k_err_queue_cursor, "queue cursor is not canonical 32hex")
        map_headers[k_queue_after_header] = after
    if claim_schema == k_claim_schema_sync:
        map_headers[k_queue_claim_schema_header] = str(k_claim_schema_sync)
    try:
        response = transport.request(
            "GET", k_queue_path,
            map_headers=map_headers if map_headers else None,
            b_retry=False, b_allow_redirects=False)
    except SpError as exc:
        status = getattr(exc, "opt_status", 0)
        if not isinstance(status, int) or isinstance(status, bool):
            status = 0
        _fail(k_err_queue, f"queue request failed status={status}")
    except Exception:
        _fail(k_err_queue, "queue request failed")
    try:
        try:
            status = int(response.status_code)
        except (TypeError, ValueError):
            _fail(k_err_queue, "queue response status is invalid")
        if status == 204:
            return QueuePoll(exhausted=True)
        if status != 200:
            _fail(k_err_queue, f"queue response status={status}")
        try:
            payload = response.json()
        except Exception:
            _fail(k_err_queue, "queue response is not JSON")
    finally:
        try:
            response.close()
        except Exception:
            pass
    if not isinstance(payload, Mapping):
        _fail(k_err_queue, "queue response is not an object")
    set_keys = set(payload.keys())
    n_schema_version = None
    if set_keys == {"task_id", "claim_schema_version"} or \
            set_keys == {"next_cursor", "claim_schema_version"}:
        n_schema_version = payload.get("claim_schema_version")
        if not isinstance(n_schema_version, int) or \
                isinstance(n_schema_version, bool) or \
                n_schema_version != k_claim_schema_sync:
            _fail(k_err_queue, "queue claim schema version is invalid")
        set_keys = set_keys - {"claim_schema_version"}
    if set_keys == {"task_id"}:
        str_task_id = payload["task_id"]
        if not _is_id(str_task_id):
            _fail(k_err_queue, "queue task id is not canonical 32hex")
        if after is not None and str_task_id <= after:
            _fail(k_err_queue_cursor,
                  "queue task id did not advance past the sent cursor")
        return QueuePoll(
            task_id=str_task_id,
            claim_schema_version=n_schema_version)
    if set_keys == {"next_cursor"}:
        str_next = payload["next_cursor"]
        if not _is_id(str_next):
            _fail(k_err_queue_cursor,
                  "queue next cursor is not canonical 32hex")
        if after is not None and str_next <= after:
            _fail(k_err_queue_cursor,
                  "queue next cursor did not advance past the sent cursor")
        return QueuePoll(
            next_cursor=str_next,
            claim_schema_version=n_schema_version)
    _fail(k_err_queue, "queue response must contain exactly one key")


def _is_claim_conflict(exc: BaseException) -> bool:
    """True only for a deterministic exact-claim state conflict (advance cursor)."""
    return (isinstance(exc, worker_port.AiWorkerPortError)
            and exc.code == worker_port.k_err_claim_rejected
            and exc.possibly_applied is False
            and exc.status in k_claim_conflict_statuses)


def _claim_exact_task(client: StorageClient,
                      scope: worker_port.ProgramSessionScope, task_id: str,
                      *, origin: str, production: bool = False,
                      claim_schema_version: int = 2):
    """Bind one narrow adapter to one task and perform the exact claim.

    默认仍走旧 v2；队列候选显式声明 schema 3 时走三路同步 claim。
    """
    adapter = LoopbackPlatformAdapter(
        client, scope, task_id, origin=origin, production=production)
    port = worker_port.AiWorkerPort(scope, adapter)
    n_anchor_ns = time.monotonic_ns()
    if claim_schema_version == k_claim_schema_sync:
        grant = port.claim_v3(task_id)
    elif claim_schema_version == 2:
        grant = port.claim_v2(task_id)
    else:
        _fail(k_err_queue, "queue claim schema version is invalid")
    return port, grant, n_anchor_ns


def _select_sender(plan, protocol_name: str, key_file: str):
    """Select the exact pinned R4 sender; never reads the key here."""
    if plan.model_profile.model != k_approved_model or \
            plan.model_profile.expected_response_model != k_expected_model:
        _fail(k_err_model, "plan model is not the approved R4 model")
    str_protocol = executor.normalize_protocol(plan.model_profile.protocol)
    if str_protocol is None or plan.model_profile.base_url != k_r4_base_url:
        _fail(k_err_protocol, "plan is not a pinned R4 protocol")
    if str_protocol == executor.k_protocol_chat_completions:
        if protocol_name != "chat":
            _fail(k_err_protocol, "explicit protocol does not match plan")
        return executor.PinnedChatCompletionsSend(
            base_url=k_r4_base_url, key_file=Path(key_file).expanduser())
    if protocol_name != "responses":
        _fail(k_err_protocol, "explicit protocol does not match plan")
    return executor.PinnedResponsesSend(
        base_url=k_r4_base_url, key_file=Path(key_file).expanduser())


def _write_output(data_dir: Path, grant, plan,
                  result: task_run.TaskRunResult) -> Path:
    if not result.success or result.receipt is None or \
            not isinstance(result.outcome.result, Mapping):
        _fail(k_err_output, "no validated success result to write")
    stamp = datetime_stamp()
    path_out = data_dir / (
        f"ai-task-{grant.claim.task_id}-a{grant.claim.attempt}-"
        f"{stamp}-{uuid.uuid4().hex[:8]}.json")
    payload = {
        "task_id": grant.claim.task_id,
        "attempt": grant.claim.attempt,
        "frame_count": result.frame_count,
        "protocol": plan.model_profile.protocol,
        "model": plan.model_profile.model,
        "request_digest": result.outcome.request_digest,
        "result_digest": result.receipt.result_digest,
        "outcome": "SUCCEEDED",
        "window_state": result.receipt.window_state,
        "task_state": result.receipt.task_state,
        "replayed": result.receipt.replayed,
        "evidence_times_us": dict(result.evidence_times_us or {}),
        "result": dict(result.outcome.result),
    }
    try:
        fd = os.open(path_out, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
    except OSError:
        _fail(k_err_output, "cannot create user-only output file")
    with os.fdopen(fd, "w", encoding="utf-8") as file_out:
        json.dump(payload, file_out, ensure_ascii=False, sort_keys=True,
                  indent=2)
        file_out.write("\n")
    return path_out


def _write_evidence_times(data_dir: Path, grant, plan,
                         result: task_run.TaskRunResult) -> Path:
    """Write local-only evidence id -> source_time_us for jump validation."""
    if result.evidence_times_us is None:
        _fail(k_err_output, "no evidence times to write")
    path_out = data_dir / (
        f"ai-task-{grant.claim.task_id}-a{grant.claim.attempt}-"
        f"{datetime_stamp()}-evidence-{uuid.uuid4().hex[:8]}.json")
    payload = {
        "task_id": grant.claim.task_id,
        "attempt": grant.claim.attempt,
        "frame_count": result.frame_count,
        "window": {"start_us": plan.start_us, "end_us": plan.end_us},
        "error_code": result.outcome.code,
        "possibly_sent": result.outcome.possibly_sent,
        "provider_response_received": result.provider_response_received,
        "evidence_times_us": dict(result.evidence_times_us),
    }
    try:
        fd = os.open(path_out, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
    except OSError:
        _fail(k_err_output, "cannot create evidence-only output file")
    with os.fdopen(fd, "w", encoding="utf-8") as file_out:
        json.dump(payload, file_out, ensure_ascii=False, sort_keys=True,
                  indent=2)
        file_out.write("\n")
    return path_out


def datetime_stamp() -> str:
    return time.strftime("%Y%m%dT%H%M%SZ", time.gmtime())


def _parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        description=(
            "One-shot authenticated AI task claim + preview download + one "
            "pinned model call, or opt-in bounded QC queue serving. Read-only "
            "except the platform claim/result envelope; never the production "
            "worker loop."))
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--task-id", default=None)
    mode.add_argument(
        "--serve-qc", action="store_true",
        help="poll the dedicated QC queue and execute each returned task once")
    parser.add_argument("--project-id", required=True)
    parser.add_argument("--user-id", required=True)
    parser.add_argument("--session-file", required=True)
    parser.add_argument(
        "--api-url", required=True,
        help="exact dedicated http://127.0.0.1:<1024..65535> origin")
    parser.add_argument("--protocol", choices=("chat", "responses"),
                        default="chat")
    parser.add_argument("--r4-key-file", required=True)
    parser.add_argument("--data-dir", default=k_default_data_dir)
    parser.add_argument("--call-key", default=None)
    parser.add_argument(
        "--live", action="store_true",
        help="explicitly opt in to live claim/result/model calls")
    parser.add_argument(
        "--production", action="store_true",
        help="run one annotation/QC task on a co-located real backend using a dedicated AI Worker credential")
    parser.add_argument(
        "--serve-qc-max-polls", type=int,
        default=k_default_serve_qc_max_polls,
        help="0 = resident until SIGTERM/Ctrl+C; a positive value bounds "
             "the number of QC queue GETs (test use)")
    parser.add_argument(
        "--serve-qc-poll-interval-ms", type=int,
        default=k_default_serve_qc_poll_interval_ms,
        help="delay between QC queue GETs; production default is 2000ms, "
             "0 is test-only")
    parser.add_argument("--verbose", action="store_true")
    return parser


def _task_run_failure(code: str) -> task_run.TaskRunResult:
    """Build a local failure result without inventing a provider response."""
    return task_run.TaskRunResult(
        outcome=executor.WindowExecutionOutcome(
            success=False, code=code, possibly_sent=False,
            request_digest=None),
        receipt=None)


def _is_safe_stage_failure(result: task_run.TaskRunResult) -> bool:
    """True only for a pre-send input/materialization failure we may terminalize."""
    return (result.outcome.possibly_sent is False
            and result.provider_call_issued is False
            and isinstance(result.outcome.code, str)
            and result.outcome.code in k_stage_missing_codes)


def _record_terminal_failure(port: worker_port.AiWorkerPort,
                             grant, plan, call_key: str,
                             outcome: str, error_code: str) -> bool:
    """Best-effort stable terminal report; never retries and never raises."""
    try:
        port.record_result(
            grant.claim, plan.window_id, call_key=call_key,
            outcome=outcome, error_code=error_code)
        return True
    except worker_port.AiWorkerPortError:
        return False
    except Exception:
        return False


def _execute_claimed(args: argparse.Namespace, *, client: StorageClient,
                     data_dir: Path, task_id: str, port: worker_port.AiWorkerPort,
                     grant, n_claim_anchor_ns: int,
                     label: str = "one-shot"
                     ) -> tuple[int, task_run.TaskRunResult, bool]:
    """Download, execute and report exactly one already claimed task.

    The third tuple item is True only when the serve loop must stop because a
    platform terminal/ambiguous write or unclassified failure happened. Known
    model/validator failures and safely terminalized input failures return
    ``(2, result, False)`` so the resident loop may continue with another task.
    """
    production = getattr(args, "production", False)
    plan = grant.plan
    b_sync = bool(getattr(plan, "is_sync", False))
    if production:
        if b_sync:
            task_run.validate_production_sync_plan(plan)
        else:
            task_run.validate_production_plan(plan)
    # 更严格的终止回报只用于 CV35 正式 QC；既有一次性标注/隔离夹具保持原行为。
    b_cv35_qc = bool(production and plan.task_kind == task_plan.k_task_qc)
    sender = _select_sender(plan, args.protocol, args.r4_key_file)
    call_key = getattr(args, "call_key", None) or secrets.token_hex(16)
    workspace = Path(tempfile.mkdtemp(prefix="workspace-", dir=data_dir))
    os.chmod(workspace, 0o700)
    try:
        try:
            if b_sync:
                preview = task_run.stage_sync_preview_bundle(
                    plan=plan, lease_token=grant.lease_token,
                    workspace=workspace,
                    downloader=SyncTaskPinDownloader(client),
                    production=production)
            else:
                preview = task_run.stage_preview_bundle(
                    plan=plan, lease_token=grant.lease_token,
                    workspace=workspace,
                    downloader=TaskPinDownloader(client),
                    production=production)
        except task_run.AiTaskRunError as exc:
            if not b_cv35_qc or exc.code not in k_stage_missing_codes:
                raise
            b_recorded = _record_terminal_failure(
                port, grant, plan, call_key, "MISSING",
                k_terminal_missing_error_code)
            result = _task_run_failure(exc.code)
            classification = "MISSING:ai_missing_input" if b_recorded \
                else "failed:record"
            print(f"{label}: success=false task_id={task_id} "
                  f"attempt={grant.claim.attempt} frames=unknown "
                  f"protocol={plan.model_profile.protocol} "
                  f"model={plan.model_profile.model} "
                  f"code={exc.code} possibly_sent=false "
                  f"classification={classification} "
                  f"evidence_output=none")
            return 2, result, not b_recorded
        if b_sync:
            result = task_run.run_sync_task_once(
                plan=plan, claim=grant.claim, lease_token=grant.lease_token,
                port=port, workspace=workspace, preview_bundle=preview,
                send=sender,
                clock=_lease_clock(
                    n_claim_anchor_ns, grant.claim.server_now_ms),
                call_key=call_key, production=production)
        else:
            result = task_run.run_task_once(
                plan=plan, claim=grant.claim, lease_token=grant.lease_token,
                port=port, workspace=workspace, preview_bundle=preview,
                send=sender,
                clock=_lease_clock(
                    n_claim_anchor_ns, grant.claim.server_now_ms),
                call_key=call_key, production=production)
        frames = "unknown" if result.frame_count is None else \
            str(result.frame_count)
        if result.success:
            path_out = _write_output(data_dir, grant, plan, result)
            print(f"{label}: success=true task_id={task_id} "
                  f"attempt={grant.claim.attempt} frames={frames} "
                  f"protocol={plan.model_profile.protocol} "
                  f"model={plan.model_profile.model} "
                  f"request_digest={result.outcome.request_digest} "
                  f"result_digest={result.receipt.result_digest} "
                  f"output={path_out}")
            if getattr(args, "verbose", False):
                print(f"verbose: window=[{plan.start_us},{plan.end_us}) "
                      f"sample_us={task_run.k_sample_period_us} "
                      f"max_edge={task_run.k_max_image_edge} "
                      f"jpeg_quality={task_run.k_jpeg_quality} "
                      f"max_request_bytes={task_run.k_max_request_bytes}")
            return 0, result, False
        evidence_output = "none"
        if result.evidence_times_us is not None:
            try:
                evidence_output = str(
                    _write_evidence_times(data_dir, grant, plan, result))
            except AiTaskCliError:
                evidence_output = "failed"
        classification = "none"
        b_stop_serve = True
        if b_cv35_qc:
            if _is_known_model_invalid(result):
                # 已收到的完整模型回复在解析/语义校验后失败：按现有 INVALID
                # 契约终止该窗口，避免工作台一直等待；绝不重发模型请求。
                b_recorded = _record_terminal_failure(
                    port, grant, plan, call_key, "INVALID",
                    k_terminal_invalid_error_code)
                classification = "INVALID:ai_invalid_result" if b_recorded \
                    else "failed:record"
                b_stop_serve = not b_recorded
            elif _is_safe_stage_failure(result):
                # 无模型调用的输入/物料化失败：已有契约允许直接回报 MISSING。
                b_recorded = _record_terminal_failure(
                    port, grant, plan, call_key, "MISSING",
                    k_terminal_missing_error_code)
                classification = "MISSING:ai_missing_input" if b_recorded \
                    else "failed:record"
                b_stop_serve = not b_recorded
        elif _should_record_terminal_invalid(result):
            # 既有一次性标注/隔离夹具行为：只对实际 provider 解析错误写 INVALID。
            b_recorded = _record_terminal_failure(
                port, grant, plan, call_key, "INVALID",
                k_terminal_invalid_error_code)
            classification = "INVALID:ai_invalid_result" if b_recorded \
                else "failed:record"
            b_stop_serve = not b_recorded
        elif _is_known_model_invalid(result):
            # 既有语义校验失败只本地观察，不写终止记录。
            classification = "observed_non_terminal"
            b_stop_serve = False
        print(f"{label}: success=false task_id={task_id} "
              f"attempt={grant.claim.attempt} frames={frames} "
              f"protocol={plan.model_profile.protocol} "
              f"model={plan.model_profile.model} "
              f"code={result.outcome.code} "
              f"possibly_sent={result.outcome.possibly_sent} "
              f"request_digest={result.outcome.request_digest} "
              f"classification={classification} "
              f"evidence_output={evidence_output}")
        return 2, result, b_stop_serve
    finally:
        try:
            shutil.rmtree(workspace, ignore_errors=True)
        except Exception:
            pass


def _serve_one_task(args: argparse.Namespace, *, client: StorageClient,
                    scope: worker_port.ProgramSessionScope, origin: str,
                    data_dir: Path, task_id: str,
                    claim_schema_version: Optional[int] = None) -> int:
    """Claim and execute one queue candidate; 0 means keep polling, 2 stops."""
    production = getattr(args, "production", False)
    try:
        port, grant, n_anchor_ns = _claim_exact_task(
            client, scope, task_id, origin=origin, production=production,
            claim_schema_version=claim_schema_version or 2)
    except worker_port.AiWorkerPortError as exc:
        if _is_claim_conflict(exc):
            # Exact task is no longer claimable: move past it to avoid
            # starving later candidates. Never call the provider for it.
            print(f"serve-qc: claim_conflict task_id={task_id} "
                  f"status={exc.status}")
            return 0
        raise
    plan = getattr(grant, "plan", None)
    if plan is None or plan.task_kind != task_plan.k_task_qc:
        # QC serve mode never executes an annotation candidate or an
        # unverifiable plan returned by a misrouted/misconfigured queue.
        _fail(k_err_queue, "queue returned a non-QC task")
    rc, result, b_stop_serve = _execute_claimed(
        args, client=client, data_dir=data_dir, task_id=task_id, port=port,
        grant=grant, n_claim_anchor_ns=n_anchor_ns, label="serve-qc")
    if b_stop_serve:
        print(f"serve-qc: stopped task_id={task_id} "
              f"code={result.outcome.code} "
              f"possibly_sent={bool(result.outcome.possibly_sent)}")
        return rc or 2
    return 0


def _run_serve_qc(args: argparse.Namespace, *, client: StorageClient,
                  scope: worker_port.ProgramSessionScope, origin: str,
                  data_dir: Path) -> int:
    """Resident QC mode: one GET per poll, one external call per task.

    ``--serve-qc-max-polls 0`` (the default) remains resident until the normal
    process signal handling stops it. A positive value is a finite test bound.
    An empty queue is not logged on every poll; only startup, task/terminal
    outcome and graceful interruption are visible.
    """
    production = getattr(args, "production", False)
    n_max_polls = getattr(
        args, "serve_qc_max_polls", k_default_serve_qc_max_polls)
    if isinstance(n_max_polls, bool) or not isinstance(n_max_polls, int) or \
            not 0 <= n_max_polls <= k_max_serve_qc_max_polls:
        _fail(k_err_serve_mode, "serve-qc max polls is invalid")
    n_interval_ms = getattr(
        args, "serve_qc_poll_interval_ms",
        k_default_serve_qc_poll_interval_ms)
    if isinstance(n_interval_ms, bool) or \
            not isinstance(n_interval_ms, int) or \
            not 0 <= n_interval_ms <= k_max_serve_qc_poll_interval_ms:
        _fail(k_err_serve_mode, "serve-qc poll interval is invalid")
    if n_max_polls == 0 and n_interval_ms == 0:
        # 常驻模式不允许忙等；0 间隔只与有限 max-polls 测试组合使用。
        n_interval_ms = k_default_serve_qc_poll_interval_ms
    str_mode = "resident" if n_max_polls == 0 else f"max_polls={n_max_polls}"
    print(f"serve-qc: started {str_mode} interval_ms={n_interval_ms}")
    str_after: Optional[str] = None
    n_poll = 0
    try:
        while n_max_polls == 0 or n_poll < n_max_polls:
            if n_poll > 0 and n_interval_ms > 0:
                time.sleep(n_interval_ms / 1000.0)
            n_poll += 1
            poll = _poll_next_qc(
                client, scope, str_after, origin=origin,
                production=production, claim_schema=k_claim_schema_sync)
            if poll.exhausted:
                # 到队尾后重置游标；常驻模式等待下一批用户任务。
                str_after = None
                continue
            if poll.task_id is not None:
                if str_after is not None and poll.task_id <= str_after:
                    _fail(k_err_queue_cursor,
                          "queue task id did not advance past the sent cursor")
                rc = _serve_one_task(
                    args, client=client, scope=scope, origin=origin,
                    data_dir=data_dir, task_id=poll.task_id,
                    claim_schema_version=poll.claim_schema_version)
                str_after = poll.task_id
                if rc != 0:
                    return rc
                continue
            # 只返回 next_cursor：页已扫描完但仍有记录，继续从该游标之后读取。
            if str_after is not None and poll.next_cursor <= str_after:
                _fail(k_err_queue_cursor,
                      "queue cursor did not advance past the sent cursor")
            str_after = poll.next_cursor
    except KeyboardInterrupt:
        print("serve-qc: interrupted")
        return 0
    if n_max_polls != 0:
        print(f"serve-qc: done polls={n_poll}")
    return 0


def _run(args: argparse.Namespace) -> int:
    production = getattr(args, "production", False)
    serve_qc = getattr(args, "serve_qc", False)
    str_task_id = getattr(args, "task_id", None)
    if not _is_id(args.project_id) or not _is_id(args.user_id):
        _fail(k_err_scope, "project/user id must be 32 lowercase hex")
    str_origin = _validate_api_origin(args.api_url, production=production)
    if getattr(args, "call_key", None) is not None and \
            not _is_id(args.call_key):
        _fail(k_err_invalid_input, "call key must be 32 lowercase hex")
    if not args.live:
        _fail(k_err_live_required, "explicit --live is required")
    if production and args.protocol != "chat":
        _fail(k_err_protocol, "production trial requires the approved Chat profile")
    if serve_qc:
        if not production:
            _fail(k_err_serve_mode, "serve-qc requires --production")
        if str_task_id is not None:
            _fail(k_err_serve_mode, "serve-qc cannot be combined with --task-id")
    elif not _is_id(str_task_id):
        _fail(k_err_task, "task id must be 32 lowercase hex")
    data_dir = _ensure_owner_dir(args.data_dir)
    token = _read_private_token(args.session_file)
    client = make_client(str_origin, token, data_dir, production=production)
    try:
        scope = _scope(args.project_id, args.user_id, token)
        if serve_qc:
            return _run_serve_qc(
                args, client=client, scope=scope, origin=str_origin,
                data_dir=data_dir)
        port, grant, n_anchor_ns = _claim_exact_task(
            client, scope, str_task_id, origin=str_origin,
            production=production)
        rc, _result, _record_failed = _execute_claimed(
            args, client=client, data_dir=data_dir, task_id=str_task_id,
            port=port, grant=grant, n_claim_anchor_ns=n_anchor_ns)
        return rc
    finally:
        try:
            client.close()
        except Exception:
            pass


def main(argv: Optional[list[str]] = None) -> int:
    args = _parser().parse_args(argv)
    try:
        return _run(args)
    except AiTaskCliError as exc:
        print(f"BLOCKED code={exc.code} detail={exc.detail}")
        return 2
    except task_run.AiTaskRunError as exc:
        print(f"BLOCKED code={exc.code} detail=ai_task_run")
        return 2
    except worker_port.AiWorkerPortError as exc:
        print(f"BLOCKED code={exc.code} "
              f"possibly_applied={bool(exc.possibly_applied)}")
        return 2
    except KeyboardInterrupt:
        # Standard Ctrl+C: stop without starting another claim/model call.
        print("BLOCKED code=interrupted")
        return 130
    except Exception as exc:
        if isinstance(exc, SpError):
            status = getattr(exc, "opt_status", None)
            api_code = getattr(exc, "opt_code", None)
            print(f"BLOCKED code=api_error status={status} api_code={api_code}")
            return 2
        # Never print raw exception text, credentials or provider bodies.
        print(f"BLOCKED code=internal type={type(exc).__name__}")
        return 3


__all__ = [
    "AiTaskCliError",
    "LoopbackPlatformAdapter",
    "QueuePoll",
    "TaskPinDownloader",
    "k_approved_model",
    "k_claim_conflict_statuses",
    "k_err_queue",
    "k_err_queue_cursor",
    "k_err_serve_mode",
    "k_expected_model",
    "k_forbidden_api_ports",
    "k_model_invalid_codes",
    "k_queue_after_header",
    "k_queue_path",
    "k_stage_missing_codes",
    "k_terminal_invalid_codes",
    "k_terminal_invalid_error_code",
    "k_terminal_missing_error_code",
    "k_r4_base_url",
    "main",
    "make_client",
    "make_http_session",
]


if __name__ == "__main__":
    raise SystemExit(main())
