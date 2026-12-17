"""`ai_task_run` 的离线一次性集成夹具：fake 平台 grant + fake transport。

全部测试只使用本地临时目录、极小 H.264 片段或纯字节夹具；不联网、不读密钥、
不启动服务、不接触真实任务/项目数据。覆盖：

- 标注与 QC 两条真实 0–5 秒试点路径：预览索引/相机 pin、preview_source_version、
  物料化、Prompt 构造、一次 begin/send/result；
- 实际 wire 只含窗口内 JPEG 与冻结 QC 事件；
- 窄 downloader 只收到索引/相机 Blob 和 task/lease，不收到 QC annotation 或路径；
- 非法 scope/replay/token/过期/错配输入零 grant、零 provider 流量；
- 失败（含 begin 不确定）不重试、不补发。
"""

from __future__ import annotations

import base64
import dataclasses
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import time
import uuid
from pathlib import Path
from typing import Any, Dict, List, Optional

import pytest

k_repo_root = Path(__file__).resolve().parents[2]
for str_path in (str(k_repo_root / "python"), str(k_repo_root / "worker")):
    if str_path not in sys.path:
        sys.path.insert(0, str_path)

from sp_worker import ai_chat_completions_protocol as chat_protocol
from sp_worker import ai_preview_bundle as preview_bundle
from sp_worker import ai_prompts as prompts
from sp_worker import ai_responses_protocol as protocol
from sp_worker import ai_responses_transport as transport
from sp_worker import ai_task_plan as task_plan
from sp_worker import ai_task_run as task_run
from sp_worker import ai_task_window as task_window
from sp_worker import ai_window_executor as executor
from sp_worker import ai_window_media as media
from sp_worker import ai_worker_port as worker_port

k_project = "project-a"
k_user = "worker-user"
k_session = "e" * 64
k_task = "1" * 32
k_window = "2" * 32
k_label = "9" * 32
k_qc_event = "a" * 32
k_source_digest = "a" * 64
k_preview_digest = "b" * 64
k_raw_digest = "d" * 64
k_annotation_digest = "e" * 64
k_index_blob = "1" * 32
k_camera_blob = "2" * 32
k_annotation_blob = "3" * 32
k_model = "gpt-4o-mini"
k_prod_model = "deepseek-v4.1-flash"
k_episode = 7
k_camera = "front"
k_index_rel = "previews/index.json"
k_camera_rel = "previews/episodes/000007/front.mp4"
k_frame_times = [0, 100_000, 200_000, 300_000, 400_000, 500_000, 600_000, 700_000]
k_camera_duration = 800_000
k_window_start = 200_000
k_window_end = 600_000
k_server_now = 1_000_000
k_lease_expires = 1_300_000
k_lease_token = "f" * 64
k_call_key = "c" * 32
k_extended_end = 16_000_000
k_extended_camera_duration = 15_984_333
k_extended_frame_times = [n * 500_000 for n in range(33)]


def _sha256(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def _scope() -> worker_port.ProgramSessionScope:
    return worker_port.ProgramSessionScope(
        project_id=k_project, user_id=k_user, session_digest=k_session)


def _claim(**kwargs: Any) -> worker_port.ClaimGrant:
    values = {
        "project_id": k_project,
        "task_id": k_task,
        "attempt": 1,
        "revision": 2,
        "lease_digest": _sha256(k_lease_token.encode("ascii")),
        "lease_expires_ms": k_lease_expires,
        "server_now_ms": k_server_now,
        "replayed": False,
    }
    values.update(kwargs)
    return worker_port.ClaimGrant(**values)


def _model_profile() -> Dict[str, Any]:
    return {
        "protocol": "responses",
        "output_mode": "json_schema",
        "base_url": protocol.k_default_base_url,
        "model": k_model,
        "expected_response_model": k_model,
        "max_output_tokens": 1024,
        "temperature": None,
        "chat_token_field": "max_tokens",
    }


def _snapshot(*, task_kind: str, index_sha: str, camera_sha: str,
              index_source_version: int = 1) -> Dict[str, Any]:
    js: Dict[str, Any] = {
        "task_id": k_task,
        "window_id": k_window,
        "task_kind": task_kind,
        "episode_id": str(k_episode),
        "start_us": k_window_start,
        "end_us": k_window_end,
        "source": {
            "package_id": "pkg-source",
            "version": 3,
            "manifest_digest": k_source_digest,
        },
        "preview": {
            "package_id": "pkg-preview",
            "version": 4,
            "manifest_digest": k_preview_digest,
        },
        "preview_source_version": index_source_version,
        "preview_index": {"blob_id": k_index_blob, "sha256": index_sha},
        "camera": {
            "camera_key": k_camera,
            "preview_blob_id": k_camera_blob,
            "preview_sha256": camera_sha,
        },
        "input_manifest_digest": "1" * 64,
        "workspace_raw_digest": k_raw_digest,
        "model_profile": _model_profile(),
        "labels": {"interval": [k_label], "point": []},
        "label_names": {k_label: "pick"},
        "arms": ["left", "right", "both"],
        "qc_segments": [],
        "qc_annotation": None,
    }
    if task_kind == task_plan.k_task_qc:
        js["labels"] = {}
        js["label_names"] = {}
        js["arms"] = []
        js["qc_segments"] = [{
            "event_id": k_qc_event,
            "kind": "interval",
            "label_id": k_label,
            "label_name": "pick",
            "start_us": 220_000,
            "end_us": 500_000,
            "attrs": {"arm": "left", "object_id": None},
        }]
        js["qc_annotation"] = {
            "path": "annotations/episode-7.json",
            "blob_id": k_annotation_blob,
            "sha256": k_annotation_digest,
        }
    return js


def _plan(*, task_kind: str, index_sha: str, camera_sha: str,
          index_source_version: int = 1) -> task_plan.ExecutionPlan:
    return task_plan.parse_execution_snapshot(_snapshot(
        task_kind=task_kind, index_sha=index_sha, camera_sha=camera_sha,
        index_source_version=index_source_version))


def _segment(event_id: str, *, start_us: int, end_us: int,
             label_id: str = k_label, label_name: str = "pick",
             arm: Optional[str] = "left") -> Dict[str, Any]:
    return {
        "event_id": event_id,
        "kind": "interval",
        "label_id": label_id,
        "label_name": label_name,
        "start_us": start_us,
        "end_us": end_us,
        "attrs": {"arm": arm, "object_id": None},
    }


def _production_profile(*, max_output_tokens: int = 4096,
                        model: str = k_prod_model,
                        protocol_name: str = "chat_completions",
                        output_mode: str = "prompt_json",
                        token_field: str = "max_tokens") -> Dict[str, Any]:
    return {
        "protocol": protocol_name,
        "output_mode": output_mode,
        "base_url": protocol.k_approved_r4codes_base_url,
        "model": model,
        "expected_response_model": model,
        "max_output_tokens": max_output_tokens,
        "temperature": None,
        "chat_token_field": token_field,
    }


def _production_plan(*, task_kind: str, index_sha: str, camera_sha: str,
                     start_us: int = k_window_start,
                     end_us: int = k_window_end,
                     segments: Optional[List[Dict[str, Any]]] = None,
                     max_output_tokens: int = 4096,
                     model: str = k_prod_model,
                     protocol_name: str = "chat_completions",
                     output_mode: str = "prompt_json",
                     token_field: str = "max_tokens"
                     ) -> task_plan.ExecutionPlan:
    js = _snapshot(task_kind=task_kind, index_sha=index_sha,
                   camera_sha=camera_sha)
    js["start_us"] = start_us
    js["end_us"] = end_us
    js["model_profile"] = _production_profile(
        max_output_tokens=max_output_tokens, model=model,
        protocol_name=protocol_name, output_mode=output_mode,
        token_field=token_field)
    if task_kind == task_plan.k_task_qc:
        js["qc_segments"] = segments if segments is not None else [
            _segment(k_qc_event, start_us=start_us + 20_000,
                     end_us=min(end_us - 1_000, start_us + 300_000))]
    return task_plan.parse_execution_snapshot(js)


def _extended_segments() -> List[Dict[str, Any]]:
    return [
        _segment("a" * 32, start_us=500_000, end_us=3_000_000),
        _segment("b" * 32, start_us=4_000_000, end_us=6_500_000),
        _segment("c" * 32, start_us=7_500_000, end_us=9_500_000),
        _segment("d" * 32, start_us=10_500_000, end_us=12_500_000),
    ]


def _extended_qc_plan(*, index_sha: str, camera_sha: str,
                      segments: Optional[List[Dict[str, Any]]] = None
                      ) -> task_plan.ExecutionPlan:
    js = _snapshot(task_kind=task_plan.k_task_qc, index_sha=index_sha,
                   camera_sha=camera_sha)
    js["start_us"] = 0
    js["end_us"] = k_extended_end
    js["model_profile"] = _production_profile(max_output_tokens=4096)
    js["qc_segments"] = _extended_segments() if segments is None else segments
    return task_plan.parse_execution_snapshot(js)


def _extended_index_json() -> Dict[str, Any]:
    return {
        "schema_version": 1,
        "source": {
            "package_id": "pkg-source",
            "version": 1,
            "raw_digest": k_raw_digest,
        },
        "converter": {"name": "lerobot-v3-preview", "version": "1.0.0"},
        "cameras": [k_camera],
        "episodes": [{
            "episode_index": k_episode,
            "frame_count": len(k_extended_frame_times),
            "duration_us": k_extended_end,
            "frame_timestamps_us": list(k_extended_frame_times),
            "camera_durations_us": {
                k_camera: k_extended_camera_duration,
            },
            "cameras": {k_camera: k_camera_rel},
        }],
    }


def _index_json(*, source_version: int = 1,
                camera_rel: str = k_camera_rel,
                duration_us: int = k_frame_times[-1]) -> Dict[str, Any]:
    return {
        "schema_version": 1,
        "source": {
            "package_id": "pkg-source",
            "version": source_version,
            "raw_digest": k_raw_digest,
        },
        "converter": {"name": "lerobot-v3-preview", "version": "1.0.0"},
        "cameras": [k_camera],
        "episodes": [{
            "episode_index": k_episode,
            "frame_count": len(k_frame_times),
            "duration_us": duration_us,
            "frame_timestamps_us": list(k_frame_times),
            "camera_durations_us": {k_camera: k_camera_duration},
            "cameras": {k_camera: camera_rel},
        }],
    }


def _make_clip(path_video: Path) -> None:
    path_video.parent.mkdir(parents=True, exist_ok=True)
    if shutil.which("ffmpeg") is None or shutil.which("ffprobe") is None:
        pytest.skip("ffmpeg and ffprobe are required for media integration tests")
    subprocess.run(
        [
            "ffmpeg", "-y", "-loglevel", "error",
            "-f", "lavfi", "-i", "testsrc=size=320x240:rate=10:duration=0.8",
            "-c:v", "libx264", "-pix_fmt", "yuv420p",
            "-movflags", "+faststart", str(path_video),
        ],
        check=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
    )


def _make_extended_clip(path_video: Path) -> None:
    path_video.parent.mkdir(parents=True, exist_ok=True)
    if shutil.which("ffmpeg") is None or shutil.which("ffprobe") is None:
        pytest.skip("ffmpeg and ffprobe are required for media integration tests")
    subprocess.run(
        [
            "ffmpeg", "-y", "-loglevel", "error",
            "-f", "lavfi", "-i", "testsrc=size=320x240:rate=2:duration=16.5",
            "-c:v", "libx264", "-pix_fmt", "yuv420p",
            "-movflags", "+faststart", str(path_video),
        ],
        check=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
    )


def _owner_only(path_root: Path) -> Path:
    path_root.mkdir(parents=True, exist_ok=True)
    os.chmod(path_root, 0o700)
    return path_root


def _manifest_entries(path_root: Path, *,
                      index_rel: str = k_index_rel,
                      camera_rel: str = k_camera_rel
                      ) -> List[preview_bundle.PinnedManifestEntry]:
    lst_out: List[preview_bundle.PinnedManifestEntry] = []
    for rel in (index_rel, camera_rel):
        data = (path_root / rel).read_bytes()
        lst_out.append(preview_bundle.PinnedManifestEntry(
            path=rel,
            local_path=rel,
            blob_id=k_index_blob if rel == index_rel else k_camera_blob,
            sha256=_sha256(data),
            size_bytes=len(data),
        ))
    return lst_out


def _preview_bundle(path_root: Path, plan: task_plan.ExecutionPlan,
                    entries: List[preview_bundle.PinnedManifestEntry]
                    ) -> preview_bundle.PreviewBundle:
    manifest = preview_bundle.PinnedPreviewManifest(
        package_id=plan.preview.package_id,
        version=plan.preview.version,
        manifest_digest=plan.preview.manifest_digest,
        entries=tuple(entries),
    )
    return preview_bundle.load_preview_bundle(
        preview_bundle.PreviewBundleRequest(
            work_root=path_root, preview_manifest=manifest, plan=plan))


@pytest.fixture(scope="module")
def real_env():
    path_root = _owner_only(
        Path("/tmp/opencode") / f"sp-ai-task-run-{uuid.uuid4().hex}")
    try:
        _make_clip(path_root / k_camera_rel)
        path_index = path_root / k_index_rel
        path_index.parent.mkdir(parents=True, exist_ok=True)
        path_index.write_bytes(
            json.dumps(_index_json(source_version=1), sort_keys=True)
            .encode("utf-8"))
        entries = _manifest_entries(path_root)
        yield path_root, entries
    finally:
        shutil.rmtree(path_root, ignore_errors=True)


@pytest.fixture(scope="module")
def extended_env():
    path_root = _owner_only(
        Path("/tmp/opencode") / f"sp-ai-task-run-extended-{uuid.uuid4().hex}")
    try:
        _make_extended_clip(path_root / k_camera_rel)
        path_index = path_root / k_index_rel
        path_index.parent.mkdir(parents=True, exist_ok=True)
        path_index.write_bytes(
            json.dumps(_extended_index_json(), sort_keys=True)
            .encode("utf-8"))
        entries = _manifest_entries(path_root)
        yield path_root, entries
    finally:
        shutil.rmtree(path_root, ignore_errors=True)


class _FakeAdapter:
    """记录平台调用；只有测试显式给响应时才会返回。"""

    def __init__(self, responses: Optional[List[Any]] = None) -> None:
        self.calls: List[tuple[Any, str, Dict[str, Any]]] = []
        self.responses = list(responses or [])

    def __call__(self, scope: Any, path: str,
                 body: Dict[str, Any]) -> Any:
        self.calls.append((scope, path, dict(body)))
        if not self.responses:
            raise AssertionError("unexpected platform call")
        item = self.responses.pop(0)
        if isinstance(item, Exception):
            raise item
        return item


class _FakeTransport:
    """记录实际 provider 请求；返回固定响应体。"""

    def __init__(self, body: bytes) -> None:
        self.calls: List[Dict[str, Any]] = []
        self.body = body

    def send(self, **kwargs: Any) -> transport.ResponsesHttpResult:
        self.calls.append(dict(kwargs))
        return transport.ResponsesHttpResult(
            http_status=200, body=self.body,
            content_type="application/json", elapsed_s=0.0)


class _RecordSend:
    """只记录发送调用的最小 sender（不会进入真实 transport）。"""

    def __init__(self) -> None:
        self.calls: List[tuple[executor.GrantReceipt, bytes]] = []

    def __call__(self, receipt: executor.GrantReceipt,
                 request_body: bytes) -> bytes:
        self.calls.append((receipt, request_body))
        return b""


def _begin_body(*, call_id: str = k_call_key) -> Dict[str, Any]:
    return {
        "task_id": k_task,
        "window_id": k_window,
        "call_id": call_id,
        "call_number": 1,
        "authorized": True,
        "revision": 3,
        "replayed": False,
    }


def _result_body() -> Dict[str, Any]:
    return {
        "task_id": k_task,
        "window_id": k_window,
        "outcome": "SUCCEEDED",
        "window_state": "SUCCEEDED",
        "task_state": "SUCCEEDED",
        "revision": 4,
        "replayed": False,
        "result_digest": "1" * 64,
    }


def _wire_from_model(js_model: Dict[str, Any]) -> bytes:
    return json.dumps({
        "id": "resp-fake",
        "object": "response",
        "status": "completed",
        "model": k_model,
        "incomplete_details": None,
        "output": [{
            "id": "msg-fake",
            "type": "message",
            "status": "completed",
            "role": "assistant",
            "content": [{
                "type": "output_text",
                "text": json.dumps(js_model, ensure_ascii=False),
                "annotations": [],
            }],
        }],
        "usage": None,
    }).encode("utf-8")


def _chat_wire_from_model(js_model: Dict[str, Any], *,
                          str_model: str = k_prod_model) -> bytes:
    return json.dumps({
        "id": "chatcmpl-fake",
        "object": "chat.completion",
        "created": 1,
        "model": str_model,
        "choices": [{
            "index": 0,
            "message": {
                "role": "assistant",
                "content": json.dumps(js_model, ensure_ascii=False),
            },
            "finish_reason": "stop",
        }],
    }).encode("utf-8")


def _install_pinned_chat_transport(monkeypatch, wire: bytes):
    fake = _FakeTransport(wire)
    key_calls: List[Any] = []

    def _load(str_path: Any) -> str:
        key_calls.append(str_path)
        return "sk-test-fake"

    monkeypatch.setattr(transport, "load_api_key_from_file", _load)
    monkeypatch.setattr(
        transport, "send_chat_completions_request", fake.send)
    return fake, key_calls


def _annotation_model(result: media.MaterializeResult,
                      plan: task_plan.ExecutionPlan) -> Dict[str, Any]:
    return {
        "schema_version": prompts.k_schema_version_annotation,
        "task_kind": task_plan.k_task_annotation,
        "episode_id": plan.episode_id,
        "window_id": plan.window_id,
        "items": [{
            "kind": "interval",
            "label_id": k_label,
            "start_us": 250_000,
            "end_us": 550_000,
            "attrs": {"arm": "left", "object_id": None},
            "evidence_ids": [result.frames[0].evidence_id],
            "rationale": "合成候选。",
            "confidence": 0.8,
            "note": "机械臂接近并抓取目标物体。",
        }],
        "limitations": [],
    }


def _qc_model(result: media.MaterializeResult,
              plan: task_plan.ExecutionPlan) -> Dict[str, Any]:
    return {
        "schema_version": prompts.k_schema_version_qc_review,
        "task_kind": prompts.k_task_qc_review,
        "episode_id": plan.episode_id,
        "window_id": plan.window_id,
        "items": [{
            "event_id": plan.qc_segments[0].event_id,
            "status": prompts.k_status_supported,
            "conclusion": "现有片段与证据一致。",
            "evidence_ids": [result.frames[0].evidence_id],
            "recommendation": None,
            "confidence": 0.8,
        }],
        "limitations": [],
    }


def _extended_qc_model(result: media.MaterializeResult,
                       plan: task_plan.ExecutionPlan) -> Dict[str, Any]:
    items = []
    for segment in plan.qc_segments:
        lst_frames = [
            frame for frame in result.frames
            if segment.start_us <= frame.source_time_us < segment.end_us
        ]
        assert lst_frames, "every segment must retain at least one sampled frame"
        items.append({
            "event_id": segment.event_id,
            "status": prompts.k_status_supported,
            "conclusion": "片段与提供证据一致。",
            "evidence_ids": [lst_frames[0].evidence_id],
            "recommendation": None,
            "confidence": 0.8,
        })
    return {
        "schema_version": prompts.k_schema_version_qc_review,
        "task_kind": prompts.k_task_qc_review,
        "episode_id": plan.episode_id,
        "window_id": plan.window_id,
        "items": items,
        "limitations": [],
    }


def _install_pinned_transport(monkeypatch, wire: bytes):
    fake = _FakeTransport(wire)
    key_calls: List[Any] = []

    def _load(str_path: Any) -> str:
        key_calls.append(str_path)
        return "sk-test-fake"

    monkeypatch.setattr(transport, "load_api_key_from_file", _load)
    monkeypatch.setattr(transport, "send_responses_request", fake.send)
    return fake, key_calls


def _pinned_send(tmp_path: Path) -> executor.PinnedResponsesSend:
    return executor.PinnedResponsesSend(
        base_url=protocol.k_default_base_url,
        key_file=tmp_path / "response-key")


def _run(plan, claim, bundle, port, send, *, workspace, clock=None,
         lease_token=k_lease_token, call_key=k_call_key,
         production=False):
    return task_run.run_task_once(
        plan=plan, claim=claim, lease_token=lease_token, port=port,
        workspace=workspace, preview_bundle=bundle, send=send,
        clock=clock or (lambda: k_server_now), call_key=call_key,
        production=production)


def _request_json(body: bytes) -> Dict[str, Any]:
    return json.loads(body.decode("utf-8"))


def _assert_window_images(result: media.MaterializeResult, body: bytes) -> None:
    js = _request_json(body)
    lst_content = js["input"][0]["content"]
    lst_images = [part for part in lst_content
                  if part.get("type") == "input_image"]
    assert [part["image_url"] for part in lst_images] == [
        "data:image/jpeg;base64," +
        base64.b64encode(part.content.jpeg_bytes).decode()
        for part in result.evidence_parts
    ]
    for frame in result.frames:
        assert k_window_start <= frame.source_time_us < k_window_end
    str_wire = body.decode("utf-8")
    for frame in result.frames:
        assert frame.evidence_id in str_wire


def test_annotation_one_shot_real_media_and_exact_result(
        real_env, monkeypatch, tmp_path) -> None:
    path_root, entries = real_env
    plan = _plan(task_kind=task_plan.k_task_annotation,
                 index_sha=entries[0].sha256, camera_sha=entries[1].sha256)
    bundle = _preview_bundle(path_root, plan, entries)
    result = task_run._materialize(plan, bundle, path_root)
    js_model = _annotation_model(result, plan)
    fake, key_calls = _install_pinned_transport(
        monkeypatch, _wire_from_model(js_model))
    adapter = _FakeAdapter([
        worker_port.PlatformHttpResponse(200, _begin_body()),
        worker_port.PlatformHttpResponse(200, _result_body()),
    ])
    port = worker_port.AiWorkerPort(_scope(), adapter)
    seen: Dict[str, Any] = {}
    real_materialize_request = task_run._materialize_request

    def _capture(plan_arg, bundle_arg, workspace_arg, *, production=False,
                 **kwargs):
        request = real_materialize_request(
            plan_arg, bundle_arg, workspace_arg, production=production,
            **kwargs)
        seen["request"] = request
        return request

    # 生产入口把物料化放进子进程；这里捕获父进程构造的请求，证明下传的源版本等
    # 字段仍来自已验证的 preview bundle。
    monkeypatch.setattr(task_run, "_materialize_request", _capture)

    outcome = _run(plan, _claim(), bundle, port, _pinned_send(tmp_path),
                   workspace=path_root)

    assert outcome.success is True
    assert outcome.outcome.result == js_model
    assert outcome.receipt is not None
    assert outcome.receipt.outcome == "SUCCEEDED"
    assert outcome.frame_count == len(result.frames)
    assert outcome.provider_call_issued is True
    assert outcome.provider_response_received is True
    assert outcome.evidence_times_us == {
        frame.evidence_id: frame.source_time_us for frame in result.frames}
    assert all(0 <= n_us < 5_000_000
               for n_us in outcome.evidence_times_us.values())
    assert plan.source.version == 3
    assert plan.preview_source_version == 1
    assert seen["request"].source_version == plan.preview_source_version
    assert seen["request"].source_version != plan.source.version
    assert seen["request"].sample_period_us == 500_000
    assert seen["request"].max_image_edge == 480
    assert seen["request"].jpeg_quality == 84
    assert seen["request"].max_output_frames == \
        task_run.k_annotation_max_output_frames
    assert seen["request"].window_end_us == plan.end_us
    assert task_run._profile(plan).max_payload_bytes == 2 * 1024 * 1024
    assert len(fake.calls) == 1
    assert len(adapter.calls) == 2
    assert key_calls == [tmp_path / "response-key"]
    _assert_window_images(result, fake.calls[0]["request_body"])
    _scope_seen, path, body = adapter.calls[0]
    assert path == f"/v1/ai-tasks/{k_task}/windows/{k_window}/begin-call"
    assert body["request_digest"] == _sha256(fake.calls[0]["request_body"])
    assert body["call_key"] == k_call_key
    _scope_seen, path, body = adapter.calls[1]
    assert path == f"/v1/ai-tasks/{k_task}/windows/{k_window}/result"
    assert body["result"] == js_model
    assert body["request_digest"] == _sha256(fake.calls[0]["request_body"])


def test_pilot_sample_grid_excludes_5s_boundary_frame() -> None:
    times = [n * task_run.k_sample_period_us for n in range(0, 11)]
    indices = media._sample_frame_indices(
        times, 0, task_run.k_pilot_window_end_us,
        task_run.k_sample_period_us, task_run.k_max_output_frames)
    selected = [times[index] for index in indices]
    assert task_run.k_sample_period_us == 500_000
    assert task_run.k_max_image_edge == 480
    assert task_run.k_jpeg_quality == 84
    assert task_run.k_max_output_frames == 10
    assert task_run.k_max_request_bytes == 2 * 1024 * 1024
    assert selected == [n * 500_000 for n in range(10)]
    assert 5_000_000 not in selected


def test_annotation_full_episode_uses_64_frame_budget() -> None:
    """15.949s 整集在 500ms 栅格上恰好 32 个样本，且不超过标注 64 帧预算。"""
    n_end_us = 15_949_000
    n_period_us = task_run._annotation_sample_period_us(n_end_us)
    assert n_period_us == task_run.k_sample_period_us == 500_000
    assert task_run.k_annotation_max_output_frames == 64
    assert task_run.k_store_frame_guard == 64

    times = [n * 100_000 for n in range(0, 161)]
    indices = media._sample_frame_indices(
        times, 0, n_end_us, n_period_us,
        task_run.k_annotation_max_output_frames)
    selected = [times[index] for index in indices]
    assert len(selected) == 32
    assert selected == [n * 500_000 for n in range(32)]


def test_annotation_15_949_real_media_produces_32_frames(
        extended_env) -> None:
    """真实 16s 预览上，15.949s 标注窗口物料化恰好 32 帧并通过校验。"""
    path_root, entries = extended_env
    n_end_us = 15_949_000
    plan = _production_plan(
        task_kind=task_plan.k_task_annotation, index_sha=entries[0].sha256,
        camera_sha=entries[1].sha256, start_us=0, end_us=n_end_us,
        max_output_tokens=4096)
    task_run.validate_production_plan(plan)
    bundle = _preview_bundle(path_root, plan, entries)

    result = task_run._materialize(plan, bundle, path_root)
    assert len(result.frames) == 32
    assert sorted(frame.source_time_us for frame in result.frames) == [
        n * task_run.k_sample_period_us for n in range(32)]
    assert all(0 <= frame.source_time_us < n_end_us
               for frame in result.frames)
    built = task_window.build_task_window(plan, result)
    assert built.prepared.window_end_us == n_end_us


def test_annotation_60s_window_caps_samples_by_increasing_period() -> None:
    """60s 窗口必须增大采样周期，样本数仍 <=64；超过 60s 被拒绝。"""
    n_period_us = task_run._annotation_sample_period_us(60_000_000)
    assert n_period_us > task_run.k_sample_period_us
    assert n_period_us == 937_500
    times = [n * 100_000 for n in range(0, 601)]
    indices = media._sample_frame_indices(
        times, 0, 60_000_000, n_period_us,
        task_run.k_annotation_max_output_frames)
    assert len(indices) <= 64

    plan_60s = _production_plan(
        task_kind=task_plan.k_task_annotation, index_sha="a" * 64,
        camera_sha="b" * 64, start_us=0, end_us=60_000_000,
        max_output_tokens=4096)
    task_run.validate_production_plan(plan_60s)

    plan_over = dataclasses.replace(
        plan_60s, end_us=plan_60s.start_us + 60_000_001)
    with pytest.raises(task_run.AiTaskRunError) as exc:
        task_run.validate_production_plan(plan_over)
    assert exc.value.code == task_run.k_err_window


def _fake_materialize_result(
    plan: task_plan.ExecutionPlan,
    times: List[int],
    *,
    jpeg_size: int,
) -> media.MaterializeResult:
    """合成一个形状合法的物料化结果；只用于体积回退/尾部测试。"""
    v_rows = []
    for n_time_us in times:
        jpeg = b"\xff\xd8" + b"\x00" * jpeg_size
        sha = _sha256(jpeg)
        evidence_id = _sha256(
            f"{plan.task_id}|{plan.window_id}|{n_time_us}|{sha}"
            .encode("utf-8"))[:32]
        frame = media.MediaFrame(
            evidence_id=evidence_id,
            camera_key=plan.camera.camera_key,
            source_frame_index=0,
            source_time_us=n_time_us,
            media_pts_us=n_time_us,
            jpeg_bytes=jpeg,
            jpeg_sha256=sha,
            width=224,
            height=168,
        )
        evidence = {
            "evidence_id": evidence_id,
            "modality": "frame",
            "time_us": n_time_us,
            "locator": (f"camera={plan.camera.camera_key};frame=0;"
                        f"time_us={n_time_us};pts_us={n_time_us}"),
        }
        part = prompts.EvidencePart(
            evidence_id=evidence_id,
            modality="frame",
            content=protocol.InputImage(jpeg),
        )
        v_rows.append((frame, evidence, part))
    v_rows.sort(key=lambda row: row[0].evidence_id)
    return media.MaterializeResult(
        episode_index=int(plan.episode_id),
        camera_key=plan.camera.camera_key,
        window_start_us=plan.start_us,
        window_end_us=plan.end_us,
        episode_duration_us=plan.end_us,
        frames=tuple(row[0] for row in v_rows),
        evidence=tuple(row[1] for row in v_rows),
        evidence_parts=tuple(row[2] for row in v_rows),
        gaps=(),
        extractor_version=media.k_extractor_version,
        codec_versions={},
        total_jpeg_bytes=sum(len(row[0].jpeg_bytes) for row in v_rows),
    )


def _grid_times(plan: task_plan.ExecutionPlan, n_period_us: int) -> List[int]:
    v_out: List[int] = []
    n_time_us = plan.start_us
    while n_time_us < plan.end_us:
        v_out.append(n_time_us)
        n_time_us += n_period_us
    return v_out


class _FakeAnnotationMaterializer:
    """记录采样/编码参数，并按设置返回不同体积的合成帧。"""

    def __init__(self, fn_size) -> None:
        self.calls: List[Dict[str, Any]] = []
        self.fn_size = fn_size

    def __call__(self, plan, bundle, workspace, *, production=False,
                 sample_period_us=None, max_image_edge=None,
                 jpeg_quality=None):
        n_period_us = (sample_period_us
                       if sample_period_us is not None
                       else task_run.k_sample_period_us)
        self.calls.append({
            "sample_period_us": n_period_us,
            "max_image_edge": max_image_edge,
            "jpeg_quality": jpeg_quality,
        })
        return _fake_materialize_result(
            plan, _grid_times(plan, n_period_us),
            jpeg_size=int(self.fn_size(max_image_edge, jpeg_quality)))


def test_annotation_request_fallback_preserves_sample_times(
        monkeypatch: pytest.MonkeyPatch) -> None:
    """超 2 MiB 时先缩图/降质，采样周期与采样时间完全不变。"""
    plan = _production_plan(
        task_kind=task_plan.k_task_annotation, index_sha="a" * 64,
        camera_sha="b" * 64, start_us=0, end_us=15_949_000,
        max_output_tokens=4096, protocol_name="responses",
        output_mode="json_schema")
    profile = task_run._profile(plan)
    expected_times = sorted(
        _grid_times(plan, task_run.k_sample_period_us))

    def _size(n_edge, n_quality):
        if n_edge == 480 and n_quality == 84:
            return 60_000
        return 10_000

    fake = _FakeAnnotationMaterializer(_size)
    monkeypatch.setattr(task_run, "_materialize_isolated", fake)

    result, built, b_request = \
        task_run._materialize_annotation_with_fallback(
            plan, None, Path("/tmp/opencode"), profile, n_tail_us=0)

    assert len(fake.calls) >= 2
    assert fake.calls[0]["max_image_edge"] == 480
    assert fake.calls[0]["jpeg_quality"] == 84
    # 采样时间由回退前的基础周期决定，缩图/降质阶段绝不改变周期。
    assert all(call["sample_period_us"] == task_run.k_sample_period_us
               for call in fake.calls)
    assert sorted(frame.source_time_us for frame in result.frames) == \
        expected_times
    assert fake.calls[-1]["max_image_edge"] != 480
    assert len(b_request) <= task_run.k_max_request_bytes
    assert built.prepared.window_start_us == plan.start_us
    assert built.prepared.window_end_us == plan.end_us


def _request_log_lines(str_stdout: str) -> List[str]:
    return [line for line in str_stdout.splitlines()
            if line.startswith("ai: ")]


def _request_log_fields(str_line: str) -> Dict[str, str]:
    assert str_line.startswith("ai: ")
    map_out: Dict[str, str] = {}
    for str_part in str_line.split()[1:]:
        str_key, str_value = str_part.split("=", 1)
        map_out[str_key] = str_value
    return map_out


def _run_fake_annotation_with_log(
    real_env, monkeypatch: pytest.MonkeyPatch, tmp_path,
    *,
    fn_size,
    accepted_jpeg_size: int,
):
    """用合成物料化结果跑一次真实 run_task_once 并返回日志上下文。"""
    path_root, entries = real_env
    plan = _plan(task_kind=task_plan.k_task_annotation,
                 index_sha=entries[0].sha256, camera_sha=entries[1].sha256)
    bundle = _preview_bundle(path_root, plan, entries)
    fake_materialize = _FakeAnnotationMaterializer(fn_size)
    monkeypatch.setattr(
        task_run, "_materialize_isolated", fake_materialize)
    accepted = _fake_materialize_result(
        plan, _grid_times(plan, task_run.k_sample_period_us),
        jpeg_size=accepted_jpeg_size)
    js_model = _annotation_model(accepted, plan)
    fake, _key_calls = _install_pinned_transport(
        monkeypatch, _wire_from_model(js_model))
    adapter = _FakeAdapter([
        worker_port.PlatformHttpResponse(200, _begin_body()),
        worker_port.PlatformHttpResponse(200, _result_body()),
    ])
    port = worker_port.AiWorkerPort(_scope(), adapter)
    outcome = _run(plan, _claim(), bundle, port, _pinned_send(tmp_path),
                   workspace=path_root)
    return outcome, fake, fake_materialize, plan, adapter


def test_annotation_request_log_success_emits_one_finalized_line(
        real_env, monkeypatch: pytest.MonkeyPatch, tmp_path,
        capsys) -> None:
    """成功且无回退：恰一行 finalized，字节数等于实际发送请求长度。"""
    outcome, fake, fake_materialize, _plan_seen, _adapter = \
        _run_fake_annotation_with_log(
            real_env, monkeypatch, tmp_path,
            fn_size=lambda _edge, _quality: 10_000,
            accepted_jpeg_size=10_000)
    assert outcome.success is True
    assert len(fake.calls) == 1
    assert len(fake_materialize.calls) == 1

    v_lines = _request_log_lines(capsys.readouterr().out)
    assert len(v_lines) == 1
    js_fields = _request_log_fields(v_lines[0])
    assert set(js_fields) == {"request_bytes", "fallback_level"}
    assert int(js_fields["request_bytes"]) == \
        len(fake.calls[0]["request_body"])
    assert int(js_fields["fallback_level"]) == 0


def test_annotation_request_log_fallback_steps_and_level(
        real_env, monkeypatch: pytest.MonkeyPatch, tmp_path,
        capsys) -> None:
    """一次回退：按顺序记录 image_size/jpeg_quality，finalized level=步数。"""
    outcome, fake, fake_materialize, _plan_seen, _adapter = \
        _run_fake_annotation_with_log(
            real_env, monkeypatch, tmp_path,
            fn_size=lambda edge, quality: (
                3_000_000 if (edge, quality) == (480, 84) else 10_000),
            accepted_jpeg_size=10_000)
    assert outcome.success is True
    assert len(fake.calls) == 1

    v_lines = _request_log_lines(capsys.readouterr().out)
    v_steps = [line for line in v_lines if "fallback_step=" in line]
    v_final = [line for line in v_lines if "fallback_level=" in line]
    assert len(v_final) == 1
    assert [_request_log_fields(line)["fallback_step"]
            for line in v_steps] == ["image_size", "jpeg_quality"]
    for line in v_steps:
        assert int(_request_log_fields(line)["request_bytes"]) > \
            task_run.k_max_request_bytes
    js_final = _request_log_fields(v_final[0])
    assert int(js_final["request_bytes"]) == \
        len(fake.calls[0]["request_body"])
    assert int(js_final["fallback_level"]) == len(v_steps) == 2


def test_annotation_request_log_is_value_free(
        real_env, monkeypatch: pytest.MonkeyPatch, tmp_path,
        capsys) -> None:
    """日志只含非秘密整数与冻结 token，不含 prompt/帧/摘要/token/lease。"""
    outcome, _fake, _mat, plan, _adapter = \
        _run_fake_annotation_with_log(
            real_env, monkeypatch, tmp_path,
            fn_size=lambda edge, quality: (
                3_000_000 if (edge, quality) == (480, 84) else 10_000),
            accepted_jpeg_size=10_000)
    assert outcome.success is True
    str_out = capsys.readouterr().out
    v_lines = _request_log_lines(str_out)
    assert v_lines
    for str_line in v_lines:
        assert re.fullmatch(
            r"ai: request_bytes=\d+ "
            r"(fallback_level=\d+|"
            r"fallback_step=(image_size|jpeg_quality|sample_period|resample))",
            str_line), str_line
    for str_secret in (
            k_lease_token,
            plan.workspace_raw_digest,
            k_call_key,
            "sk-test-fake",
            "pick",
            "data:image",
            "/9j/",
    ):
        assert str_secret not in str_out
    assert re.search(r"[0-9a-f]{64}", str_out) is None


def test_annotation_request_fallback_fails_before_begin_call(
        real_env, monkeypatch: pytest.MonkeyPatch, capsys) -> None:
    """编码阶梯与采样阶梯都放不进 2 MiB 时，在 begin-call 前稳定失败。"""
    path_root, entries = real_env
    plan = _plan(task_kind=task_plan.k_task_annotation,
                 index_sha=entries[0].sha256, camera_sha=entries[1].sha256)
    bundle = _preview_bundle(path_root, plan, entries)
    fake_materialize = _FakeAnnotationMaterializer(
        lambda _edge, _quality: 3_000_000)
    monkeypatch.setattr(task_run, "_materialize_isolated", fake_materialize)
    monkeypatch.setattr(
        task_run, "_annotation_materialize_settings", lambda: ((480, 84),))
    monkeypatch.setattr(
        task_run, "_annotation_sample_period_ladder", lambda base: (base,))

    v_lengths: List[int] = []
    fn_real_build = task_run._build_request_for_capacity

    def _capture_build(profile, prepared):
        b_request = fn_real_build(profile, prepared)
        v_lengths.append(len(b_request))
        return b_request

    monkeypatch.setattr(
        task_run, "_build_request_for_capacity", _capture_build)

    adapter = _FakeAdapter([])
    port = worker_port.AiWorkerPort(_scope(), adapter)
    send = _RecordSend()
    outcome = _run(plan, _claim(), bundle, port, send, workspace=path_root)

    assert outcome.success is False
    assert outcome.code == task_run.k_err_capacity
    assert outcome.outcome.possibly_sent is False
    assert adapter.calls == [], "未发送请求前不得 begin-call"
    assert send.calls == [], "仍放不进 2 MiB 时不得发送"

    v_lines = _request_log_lines(capsys.readouterr().out)
    assert len(v_lines) == 1
    js_fields = _request_log_fields(v_lines[0])
    assert set(js_fields) == {"request_bytes", "fallback_level"}
    assert int(js_fields["request_bytes"]) == v_lengths[-1]
    assert int(js_fields["request_bytes"]) > task_run.k_max_request_bytes
    assert int(js_fields["fallback_level"]) == 0


def test_annotation_tail_within_bound_is_disclosed_not_padded(
        extended_env) -> None:
    """16s 整集末尾 15.667ms 未采样尾部被披露，授权窗口与时间戳不变。"""
    path_root, entries = extended_env
    plan = _production_plan(
        task_kind=task_plan.k_task_annotation, index_sha=entries[0].sha256,
        camera_sha=entries[1].sha256, start_us=0, end_us=k_extended_end,
        max_output_tokens=4096)
    task_run.validate_production_plan(plan)
    bundle = _preview_bundle(path_root, plan, entries)

    result = task_run._materialize(plan, bundle, path_root)
    assert len(result.frames) == 32
    assert result.window_start_us == plan.start_us
    assert result.window_end_us == plan.end_us
    assert max(frame.source_time_us for frame in result.frames) < \
        k_extended_camera_duration

    n_tail_us = task_run._annotation_unevidenced_tail_us(plan, bundle)
    assert n_tail_us == k_extended_end - k_extended_camera_duration == 15_667
    built = task_window.build_task_window(
        plan, result, unevidenced_tail_us=n_tail_us)
    js_data = json.loads(
        built.prepared.prompt.user_text.split("\n", 1)[1])
    assert js_data["unevidenced_tail_us"] == 15_667
    # 绝不把采样时间填充/延长到未采样尾部。
    assert all(frame.source_time_us < plan.end_us
               for frame in result.frames)
    assert all(frame.source_time_us <= k_extended_camera_duration
               for frame in result.frames)


def test_annotation_tail_larger_than_bound_fails_closed(
        extended_env, monkeypatch: pytest.MonkeyPatch) -> None:
    """实际尾部超过 min(50ms, 一个观测帧间隔) 时用现有稳定 code 拒绝。"""
    path_root, entries = extended_env
    plan = _production_plan(
        task_kind=task_plan.k_task_annotation, index_sha=entries[0].sha256,
        camera_sha=entries[1].sha256, start_us=0, end_us=k_extended_end,
        max_output_tokens=4096)
    bundle = _preview_bundle(path_root, plan, entries)
    assert task_run._annotation_unevidenced_tail_us(plan, bundle) == 15_667
    assert task_run._annotation_camera_tail_budget_us(plan, bundle) == 50_000

    # 模拟实际 metadata 尾部大于冻结允许值。
    monkeypatch.setattr(
        task_run, "_annotation_camera_tail_budget_us",
        lambda _plan, _bundle: 10_000)
    with pytest.raises(media.AiWindowMediaError) as exc:
        task_run._materialize(plan, bundle, path_root)
    assert exc.value.code == media.k_err_camera_gap


def test_qc_one_shot_real_media_sends_only_frozen_events(
        real_env, monkeypatch, tmp_path, capsys) -> None:
    path_root, entries = real_env
    plan = _plan(task_kind=task_plan.k_task_qc,
                 index_sha=entries[0].sha256, camera_sha=entries[1].sha256)
    bundle = _preview_bundle(path_root, plan, entries)
    result = task_run._materialize(plan, bundle, path_root)
    js_model = _qc_model(result, plan)
    fake, key_calls = _install_pinned_transport(
        monkeypatch, _wire_from_model(js_model))
    adapter = _FakeAdapter([
        worker_port.PlatformHttpResponse(200, _begin_body()),
        worker_port.PlatformHttpResponse(200, _result_body()),
    ])
    port = worker_port.AiWorkerPort(_scope(), adapter)

    outcome = _run(plan, _claim(), bundle, port, _pinned_send(tmp_path),
                   workspace=path_root)

    assert outcome.success is True
    assert outcome.outcome.result == js_model
    assert outcome.receipt is not None
    assert len(fake.calls) == 1
    assert len(adapter.calls) == 2
    body = fake.calls[0]["request_body"]
    _assert_window_images(result, body)
    str_wire = body.decode("utf-8")
    for segment in plan.qc_segments:
        assert segment.event_id in str_wire
        assert segment.label_name in str_wire
    assert "annotations/episode-7.json" not in str_wire
    assert adapter.calls[1][2]["result"] == js_model

    v_lines = _request_log_lines(capsys.readouterr().out)
    assert len(v_lines) == 1
    js_fields = _request_log_fields(v_lines[0])
    assert int(js_fields["request_bytes"]) == len(body)
    assert int(js_fields["fallback_level"]) == 0


def test_invalid_inputs_never_grant_or_send(
        real_env, tmp_path) -> None:
    path_root, entries = real_env
    plan = _plan(task_kind=task_plan.k_task_annotation,
                 index_sha=entries[0].sha256, camera_sha=entries[1].sha256)
    bundle = _preview_bundle(path_root, plan, entries)
    other_plan = _plan(task_kind=task_plan.k_task_qc,
                       index_sha=entries[0].sha256,
                       camera_sha=entries[1].sha256)
    cases = [
        ("scope", _claim(project_id="other-project"), k_lease_token,
         lambda: k_server_now, bundle, task_run.k_err_scope_mismatch),
        ("task", _claim(task_id="9" * 32), k_lease_token,
         lambda: k_server_now, bundle, task_run.k_err_scope_mismatch),
        ("attempt", _claim(attempt=2), k_lease_token,
         lambda: k_server_now, bundle, task_run.k_err_claim),
        ("replay", _claim(replayed=True), k_lease_token,
         lambda: k_server_now, bundle, task_run.k_err_claim),
        ("token", _claim(), "0" * 64,
         lambda: k_server_now, bundle, task_run.k_err_lease),
        ("expired", _claim(), k_lease_token,
         lambda: k_lease_expires, bundle, task_run.k_err_lease_expired),
        ("stale-clock", _claim(), k_lease_token,
         lambda: k_server_now - 1, bundle, task_run.k_err_lease_expired),
        ("bundle-plan", _claim(), k_lease_token,
         lambda: k_server_now, dataclasses.replace(bundle, plan=other_plan),
         task_run.k_err_preview),
    ]
    for name, claim, token, clock, preview, expected in cases:
        adapter = _FakeAdapter([])
        port = worker_port.AiWorkerPort(_scope(), adapter)
        send = _RecordSend()
        outcome = task_run.run_task_once(
            plan=plan, claim=claim, lease_token=token, port=port,
            workspace=path_root, preview_bundle=preview, send=send,
            clock=clock, call_key=k_call_key)
        assert outcome.success is False, name
        assert outcome.code == expected, name
        assert outcome.receipt is None
        assert adapter.calls == [], name
        assert send.calls == [], name


def test_invalid_workspace_never_grants_or_sends(
        real_env, tmp_path) -> None:
    path_root, entries = real_env
    plan = _plan(task_kind=task_plan.k_task_annotation,
                 index_sha=entries[0].sha256, camera_sha=entries[1].sha256)
    bundle = _preview_bundle(path_root, plan, entries)
    bad_root = tmp_path / "shared-workspace"
    bad_root.mkdir()
    os.chmod(bad_root, 0o755)
    adapter = _FakeAdapter([])
    port = worker_port.AiWorkerPort(_scope(), adapter)
    send = _RecordSend()

    outcome = task_run.run_task_once(
        plan=plan, claim=_claim(), lease_token=k_lease_token, port=port,
        workspace=bad_root, preview_bundle=bundle, send=send,
        clock=lambda: k_server_now, call_key=k_call_key)

    assert outcome.success is False
    assert outcome.code == task_run.k_err_workspace
    assert adapter.calls == []
    assert send.calls == []


def test_ambiguous_begin_failure_sends_nothing_and_never_retries(
        real_env, monkeypatch, tmp_path) -> None:
    path_root, entries = real_env
    plan = _plan(task_kind=task_plan.k_task_annotation,
                 index_sha=entries[0].sha256, camera_sha=entries[1].sha256)
    bundle = _preview_bundle(path_root, plan, entries)
    wire = _wire_from_model(_annotation_model(
        task_run._materialize(plan, bundle, path_root), plan))
    fake, _key_calls = _install_pinned_transport(monkeypatch, wire)
    adapter = _FakeAdapter([RuntimeError("uncertain network")])
    port = worker_port.AiWorkerPort(_scope(), adapter)

    outcome = _run(plan, _claim(), bundle, port, _pinned_send(tmp_path),
                   workspace=path_root)

    assert outcome.success is False
    assert outcome.code == executor.k_code_begin_call_failed
    assert outcome.outcome.possibly_sent is False
    assert outcome.provider_call_issued is False
    assert outcome.provider_response_received is False
    assert outcome.receipt is None
    assert len(adapter.calls) == 1
    assert fake.calls == []


class _FakeDownloader:
    """按窄请求把两个 Blob 写入显式 workspace；记录收到的全部字段。"""

    def __init__(self, index_bytes: bytes, camera_bytes: bytes, *,
                 camera_blob: str = k_camera_blob,
                 camera_sha: Optional[str] = None) -> None:
        self.index_bytes = index_bytes
        self.camera_bytes = camera_bytes
        self.camera_blob = camera_blob
        self.camera_sha = camera_sha or _sha256(camera_bytes)
        self.calls: List[tuple[Path, task_run.PreviewDownloadRequest]] = []

    def __call__(self, workspace: Path,
                 request: task_run.PreviewDownloadRequest
                 ) -> task_run.StagedPreviewFiles:
        self.calls.append((workspace, request))
        path_staged = workspace / "staged"
        path_staged.mkdir(parents=True, exist_ok=True)
        (path_staged / "index.json").write_bytes(self.index_bytes)
        (path_staged / "camera.mp4").write_bytes(self.camera_bytes)
        return task_run.StagedPreviewFiles(
            index=task_run.StagedPreviewBlob(
                blob_id=request.preview_index.blob_id,
                local_path="staged/index.json",
                sha256=request.preview_index.sha256,
                size_bytes=len(self.index_bytes),
            ),
            camera=task_run.StagedPreviewBlob(
                blob_id=self.camera_blob,
                local_path="staged/camera.mp4",
                sha256=self.camera_sha,
                size_bytes=len(self.camera_bytes),
            ),
        )


def test_stage_preview_bundle_narrow_downloader_and_pin_binding(
        tmp_path) -> None:
    workspace = _owner_only(tmp_path / "run-workspace")
    index_bytes = json.dumps(
        _index_json(source_version=1), sort_keys=True).encode("utf-8")
    camera_bytes = b"fake-camera-preview-bytes"
    plan = _plan(task_kind=task_plan.k_task_annotation,
                 index_sha=_sha256(index_bytes),
                 camera_sha=_sha256(camera_bytes))
    downloader = _FakeDownloader(index_bytes, camera_bytes)

    bundle = task_run.stage_preview_bundle(
        plan=plan, lease_token=k_lease_token, workspace=workspace,
        downloader=downloader)

    assert len(downloader.calls) == 1
    path_seen, request = downloader.calls[0]
    assert path_seen == workspace.resolve()
    assert request.task_id == plan.task_id
    assert request.lease_token == k_lease_token
    assert request.preview_index == plan.preview_index
    assert request.camera == plan.camera
    assert set(dataclasses.asdict(request).keys()) == {
        "task_id", "lease_token", "preview_index", "camera",
    }
    assert not hasattr(request, "qc_annotation")
    assert not hasattr(request, "path")
    assert bundle.plan is plan
    assert bundle.camera_path == k_camera_rel
    assert [entry.path for entry in bundle.preview_manifest.entries] == [
        k_index_rel, k_camera_rel]
    assert bundle.index_entry.local_path == "staged/index.json"
    assert bundle.camera_entry.local_path == "staged/camera.mp4"


def test_stage_preview_bundle_rejects_mismatch_and_unsafe_index(
        tmp_path) -> None:
    workspace = _owner_only(tmp_path / "run-workspace")
    camera_bytes = b"fake-camera-preview-bytes"

    index_bytes = json.dumps(
        _index_json(source_version=1), sort_keys=True).encode("utf-8")
    plan = _plan(task_kind=task_plan.k_task_annotation,
                 index_sha=_sha256(index_bytes),
                 camera_sha=_sha256(camera_bytes))
    downloader = _FakeDownloader(
        index_bytes, camera_bytes, camera_blob="9" * 32)
    with pytest.raises(task_run.AiTaskRunError) as exc_blob:
        task_run.stage_preview_bundle(
            plan=plan, lease_token=k_lease_token, workspace=workspace,
            downloader=downloader)
    assert exc_blob.value.code == task_run.k_err_download

    unsafe_index = json.dumps(
        _index_json(source_version=1, camera_rel="../escape.mp4"),
        sort_keys=True).encode("utf-8")
    unsafe_plan = _plan(task_kind=task_plan.k_task_annotation,
                        index_sha=_sha256(unsafe_index),
                        camera_sha=_sha256(camera_bytes))
    with pytest.raises(task_run.AiTaskRunError) as exc_path:
        task_run.stage_preview_bundle(
            plan=unsafe_plan, lease_token=k_lease_token,
            workspace=workspace,
            downloader=_FakeDownloader(unsafe_index, camera_bytes))
    assert exc_path.value.code == task_run.k_err_preview

    wrong_version_index = json.dumps(
        _index_json(source_version=3), sort_keys=True).encode("utf-8")
    wrong_version_plan = _plan(
        task_kind=task_plan.k_task_annotation,
        index_sha=_sha256(wrong_version_index),
        camera_sha=_sha256(camera_bytes))
    with pytest.raises(task_run.AiTaskRunError) as exc_version:
        task_run.stage_preview_bundle(
            plan=wrong_version_plan, lease_token=k_lease_token,
            workspace=workspace,
            downloader=_FakeDownloader(wrong_version_index, camera_bytes))
    assert exc_version.value.code == task_run.k_err_preview


def test_production_qc_plan_allows_arbitrary_episode_time_and_three_segments() -> None:
    segments = [
        _segment("a" * 32, start_us=120_010_000, end_us=121_000_000),
        _segment("b" * 32, start_us=122_000_000, end_us=123_000_000),
        _segment("c" * 32, start_us=124_000_000, end_us=124_900_000),
    ]
    plan = _production_plan(
        task_kind=task_plan.k_task_qc, index_sha="a" * 64,
        camera_sha="b" * 64, start_us=120_000_000, end_us=125_000_000,
        segments=segments, max_output_tokens=4096)

    task_run.validate_production_plan(plan)

    assert plan.task_kind == task_plan.k_task_qc
    assert plan.start_us == 120_000_000
    assert plan.end_us - plan.start_us == 5_000_000
    assert plan.model_profile.max_output_tokens == 4096
    assert len(plan.qc_segments) == 3


def test_production_annotation_allows_4096_output_tokens() -> None:
    plan_4096 = _production_plan(
        task_kind=task_plan.k_task_annotation, index_sha="a" * 64,
        camera_sha="b" * 64, max_output_tokens=4096)
    task_run.validate_production_plan(plan_4096)

    plan_257 = _production_plan(
        task_kind=task_plan.k_task_annotation, index_sha="a" * 64,
        camera_sha="b" * 64, max_output_tokens=257)
    task_run.validate_production_plan(plan_257)

    plan_4097 = _production_plan(
        task_kind=task_plan.k_task_annotation, index_sha="a" * 64,
        camera_sha="b" * 64, max_output_tokens=4097)
    with pytest.raises(task_run.AiTaskRunError) as exc:
        task_run.validate_production_plan(plan_4097)
    assert exc.value.code == task_run.k_err_plan


def test_production_qc_caps_output_and_non_episode_segment_count() -> None:
    plan_over_cap = _production_plan(
        task_kind=task_plan.k_task_qc, index_sha="a" * 64,
        camera_sha="b" * 64, max_output_tokens=4097)
    with pytest.raises(task_run.AiTaskRunError) as exc_cap:
        task_run.validate_production_plan(plan_over_cap)
    assert exc_cap.value.code == task_run.k_err_plan

    segments = [
        _segment("1" * 32, start_us=210_000, end_us=240_000),
        _segment("2" * 32, start_us=250_000, end_us=280_000),
        _segment("3" * 32, start_us=290_000, end_us=320_000),
        _segment("4" * 32, start_us=330_000, end_us=360_000),
        _segment("5" * 32, start_us=370_000, end_us=400_000),
    ]
    plan_five = _production_plan(
        task_kind=task_plan.k_task_qc, index_sha="a" * 64,
        camera_sha="b" * 64, start_us=200_000, end_us=5_200_000,
        segments=segments)
    with pytest.raises(task_run.AiTaskRunError) as exc_segments:
        task_run.validate_production_plan(plan_five)
    assert exc_segments.value.code == task_run.k_err_window


@pytest.mark.parametrize("kwargs", [
    {"model": "gpt-4o-mini"},
    {"output_mode": "json_schema"},
    {"protocol_name": "responses", "output_mode": "json_schema"},
])
def test_production_rejects_non_pinned_profile(kwargs: Dict[str, Any]) -> None:
    plan = _production_plan(
        task_kind=task_plan.k_task_qc, index_sha="a" * 64,
        camera_sha="b" * 64, **kwargs)
    with pytest.raises(task_run.AiTaskRunError) as exc:
        task_run.validate_production_plan(plan)
    assert exc.value.code == task_run.k_err_plan


def test_production_qc_one_shot_real_media_chat_stub(
        real_env, monkeypatch, tmp_path) -> None:
    path_root, entries = real_env
    plan = _production_plan(
        task_kind=task_plan.k_task_qc, index_sha=entries[0].sha256,
        camera_sha=entries[1].sha256, start_us=k_window_start,
        end_us=k_window_end, max_output_tokens=4096)
    bundle = _preview_bundle(path_root, plan, entries)
    result = task_run._materialize(plan, bundle, path_root)
    js_model = _qc_model(result, plan)
    fake, key_calls = _install_pinned_chat_transport(
        monkeypatch, _chat_wire_from_model(js_model))
    adapter = _FakeAdapter([
        worker_port.PlatformHttpResponse(200, _begin_body()),
        worker_port.PlatformHttpResponse(200, _result_body()),
    ])
    port = worker_port.AiWorkerPort(_scope(), adapter)
    send = executor.PinnedChatCompletionsSend(
        base_url=protocol.k_approved_r4codes_base_url,
        key_file=tmp_path / "chat-key")

    outcome = _run(plan, _claim(), bundle, port, send,
                   workspace=path_root, production=True)

    assert outcome.success is True
    assert outcome.outcome.result == js_model
    assert outcome.receipt is not None
    assert len(fake.calls) == 1
    assert len(adapter.calls) == 2
    assert key_calls == [tmp_path / "chat-key"]
    js_request = _request_json(fake.calls[0]["request_body"])
    assert js_request["model"] == k_prod_model
    assert js_request["max_tokens"] == 4096
    assert "response_format" not in js_request  # prompt_json
    lst_content = js_request["messages"][1]["content"]
    lst_images = [part for part in lst_content
                  if part.get("type") == "image_url"]
    assert len(lst_images) == len(result.frames)
    for part, evidence in zip(lst_images, result.evidence_parts):
        assert part["image_url"]["url"].endswith(
            base64.b64encode(evidence.content.jpeg_bytes).decode())
    str_wire = fake.calls[0]["request_body"].decode("utf-8")
    for segment in plan.qc_segments:
        assert segment.event_id in str_wire
    assert adapter.calls[1][2]["result"] == js_model


def test_extended_production_qc_all_five_segments_one_tail_tolerant_send(
        extended_env, monkeypatch, tmp_path) -> None:
    path_root, entries = extended_env
    plan = _extended_qc_plan(
        index_sha=entries[0].sha256, camera_sha=entries[1].sha256,
        segments=[*_extended_segments(),
                  _segment("e" * 32, start_us=13_500_000, end_us=15_500_000)])
    task_run.validate_production_plan(plan)
    assert plan.start_us == 0
    assert plan.end_us == k_extended_end
    assert len(plan.qc_segments) == 5
    assert k_extended_end - k_extended_camera_duration == 15_667

    bundle = _preview_bundle(path_root, plan, entries)
    assert bundle.episode_duration_us == plan.end_us

    # The tiny camera-metadata tail is accepted only for the production
    # whole-episode path, and the sampling grid is bounded by the camera.
    result = task_run._materialize(plan, bundle, path_root, production=True)
    assert len(result.frames) == 32
    assert len(result.frames) <= task_run.k_store_frame_guard
    counts = []
    for segment in plan.qc_segments:
        lst_frames = [
            frame for frame in result.frames
            if segment.start_us <= frame.source_time_us < segment.end_us
        ]
        assert lst_frames, "each segment must retain at least one frame"
        counts.append(len(lst_frames))
        for frame in lst_frames:
            assert 0 <= frame.source_time_us < plan.end_us
    assert counts == [5, 5, 4, 4, 4]

    js_model = _extended_qc_model(result, plan)
    fake, key_calls = _install_pinned_chat_transport(
        monkeypatch, _chat_wire_from_model(js_model))
    adapter = _FakeAdapter([
        worker_port.PlatformHttpResponse(200, _begin_body()),
        worker_port.PlatformHttpResponse(200, _result_body()),
    ])
    port = worker_port.AiWorkerPort(_scope(), adapter)
    send = executor.PinnedChatCompletionsSend(
        base_url=protocol.k_approved_r4codes_base_url,
        key_file=tmp_path / "chat-key")

    outcome = _run(plan, _claim(), bundle, port, send,
                   workspace=path_root, production=True)

    assert outcome.success is True
    assert outcome.receipt is not None
    assert len(fake.calls) == 1  # exactly one provider send
    assert len(adapter.calls) == 2  # exactly one begin + one result
    assert key_calls == [tmp_path / "chat-key"]
    body = fake.calls[0]["request_body"]
    assert len(body) <= task_run.k_max_request_bytes
    str_context = _request_json(body)["messages"][1]["content"][0]["text"]
    js_context = json.loads(str_context.split("\n", 1)[1])
    assert [segment["event_id"] for segment in js_context["segments"]] == [
        segment.event_id for segment in plan.qc_segments]
    begin_body = adapter.calls[0][2]
    manifest_bytes = json.dumps(
        begin_body["evidence_manifest"], ensure_ascii=False, sort_keys=True,
        separators=(",", ":")).encode("utf-8")
    assert len(manifest_bytes) <= 16384
    js_result = adapter.calls[1][2]["result"]
    assert len(js_result["items"]) == 5
    map_time = {frame.evidence_id: frame.source_time_us
                for frame in result.frames}
    for item, segment in zip(js_result["items"], plan.qc_segments):
        assert item["event_id"] == segment.event_id
        assert item["evidence_ids"]
        for str_evidence_id in item["evidence_ids"]:
            assert segment.start_us <= map_time[str_evidence_id] < segment.end_us


def test_extended_tail_fails_closed_on_overlap_or_large_gap(
        extended_env, monkeypatch) -> None:
    path_root, entries = extended_env
    plan = _extended_qc_plan(
        index_sha=entries[0].sha256, camera_sha=entries[1].sha256)
    bundle = _preview_bundle(path_root, plan, entries)

    assert task_run._nominal_camera_tail_us(plan, bundle) == 15_667

    segments = _extended_segments()
    segments[-1] = _segment(
        "d" * 32, start_us=15_900_000, end_us=15_990_000)
    plan_overlap = _extended_qc_plan(
        index_sha=entries[0].sha256, camera_sha=entries[1].sha256,
        segments=segments)
    with pytest.raises(task_run.AiTaskRunError) as exc_overlap:
        task_run._nominal_camera_tail_us(plan_overlap, bundle)
    assert exc_overlap.value.code == task_run.k_err_camera_tail

    monkeypatch.setattr(
        task_run, "_camera_duration_us",
        lambda index_bytes, plan: plan.end_us - 100_000)
    with pytest.raises(task_run.AiTaskRunError) as exc_gap:
        task_run._nominal_camera_tail_us(plan, bundle)
    assert exc_gap.value.code == task_run.k_err_camera_tail

    # Non-production/short/isolated path keeps the old strict camera check.
    with pytest.raises(media.AiWindowMediaError) as exc_strict:
        task_run._materialize(plan, bundle, path_root)
    assert exc_strict.value.code == media.k_err_camera_gap


def test_extended_plan_requires_zero_start_and_20s_cap(extended_env) -> None:
    path_root, entries = extended_env
    late = task_plan.parse_execution_snapshot({
        **_snapshot(task_kind=task_plan.k_task_qc,
                    index_sha=entries[0].sha256,
                    camera_sha=entries[1].sha256),
        "start_us": 1_000_000,
        "end_us": 9_000_000,
        "model_profile": _production_profile(max_output_tokens=4096),
        "qc_segments": [
            _segment("a" * 32, start_us=1_500_000, end_us=3_000_000),
            _segment("b" * 32, start_us=4_000_000, end_us=6_000_000),
            _segment("c" * 32, start_us=7_000_000, end_us=8_500_000),
        ],
    })
    with pytest.raises(task_run.AiTaskRunError) as exc_start:
        task_run.validate_production_plan(late)
    assert exc_start.value.code == task_run.k_err_window

    too_long = task_plan.parse_execution_snapshot({
        **_snapshot(task_kind=task_plan.k_task_qc,
                    index_sha=entries[0].sha256,
                    camera_sha=entries[1].sha256),
        "start_us": 0,
        "end_us": 20_000_001,
        "model_profile": _production_profile(max_output_tokens=4096),
        "qc_segments": _extended_segments(),
    })
    with pytest.raises(task_run.AiTaskRunError) as exc_long:
        task_run.validate_production_plan(too_long)
    assert exc_long.value.code == task_run.k_err_window


def _pid_alive(n_pid: int) -> bool:
    """进程是否仍在运行（僵尸按已清理处理，与 runner 测试同一口径）。"""
    try:
        str_stat = Path(f"/proc/{n_pid}/stat").read_text(
            encoding="utf-8", errors="replace")
    except OSError:
        return False
    str_state = str_stat.rsplit(")", 1)[-1].split()[0] if ")" in str_stat else ""
    return str_state not in ("Z", "X")


def test_hard_decode_timeout_kills_isolated_child_and_sends_nothing(
        real_env, monkeypatch, tmp_path) -> None:
    """卡在 read 里的预览解码必须在父进程硬截止处终止，且不发送/不发布。

    子进程命令替换为真实 sleep，模拟 `cv2.VideoCapture.read()` 永不返回；父进程
    `_run_isolated_media` 必须按 deadline 杀掉整个进程组并回收。run_task_once 在
    materialize 阶段失败，因此不得触发任何平台或 provider 调用。
    """
    path_root, entries = real_env
    plan = _plan(task_kind=task_plan.k_task_annotation,
                 index_sha=entries[0].sha256, camera_sha=entries[1].sha256)
    bundle = _preview_bundle(path_root, plan, entries)
    fake = _FakeAdapter([])
    port = worker_port.AiWorkerPort(_scope(), fake)
    send = _RecordSend()
    path_marker = tmp_path / "stuck-child.pid"
    real_command = task_run._media_child_command
    real_timeout = task_run._media_child_timeout_seconds

    def _hanging_command(_path_request, _path_result):
        str_code = (
            "import os, time\n"
            f"open({str(path_marker)!r}, 'w', encoding='utf-8')"
            ".write(str(os.getpid()))\n"
            "time.sleep(60)\n")
        return [sys.executable, "-c", str_code]

    monkeypatch.setattr(task_run, "_media_child_command", _hanging_command)
    monkeypatch.setattr(task_run, "_media_child_timeout_seconds",
                        lambda _request: 0.5)

    outcome = _run(plan, _claim(), bundle, port, send, workspace=path_root)

    assert outcome.success is False
    assert outcome.outcome.code == media.k_err_decode_timeout
    assert outcome.outcome.possibly_sent is False
    assert outcome.provider_call_issued is False
    assert fake.calls == [], "解码超时不得发起任何平台调用"
    assert send.calls == [], "解码超时不得向 provider 发送任何内容"

    tp_deadline = time.monotonic() + 10.0
    while not path_marker.is_file() and time.monotonic() < tp_deadline:
        time.sleep(0.02)
    assert path_marker.is_file(), "挂起子进程未真正启动，用例未覆盖超时路径"
    n_pid = int(path_marker.read_text(encoding="utf-8").strip())
    assert not _pid_alive(n_pid), "硬截止后解码子进程仍存活"
    assert list(path_root.glob(".ai-media-*")) == [], \
        "超时后请求/结果/子进程临时文件必须清理"

    # 超时清理没有阻塞下一次解码：恢复真实子进程入口后，同一部署可继续处理任务。
    monkeypatch.setattr(task_run, "_media_child_command", real_command)
    monkeypatch.setattr(task_run, "_media_child_timeout_seconds", real_timeout)
    result_next = task_run._materialize_isolated(plan, bundle, path_root)
    assert result_next.frames, "一次解码超时后下一次解码仍应成功"


def test_parent_timeout_kills_supervised_probe_subprocess(tmp_path) -> None:
    """父进程组级硬截止必须覆盖解码子进程内真实启动的 ffprobe 子进程。

    解码子进程入口显式切到“受监管拓扑”（ffprobe 不自建 session）。这里用真实的
    `media._run_bounded_stdout` 启动一个会写 pid 并长时间睡眠的子进程，模拟卡住的
    ffprobe；父进程超时后必须连同解码子进程与它一起清理。
    """
    path_marker = tmp_path / "probe.pid"
    str_helper = (
        "import os, time\n"
        f"open({str(path_marker)!r}, 'w', encoding='utf-8')"
        ".write(str(os.getpid()))\n"
        "time.sleep(60)\n")
    str_child = (
        "import sys, time\n"
        "from sp_worker import ai_window_media as media\n"
        "media.enter_supervised_decoder_process()\n"
        "media._run_bounded_stdout("
        f"[sys.executable, '-c', {str_helper!r}], 1024 * 1024, "
        "time.monotonic() + 60)\n")
    request = media.MaterializeRequest(
        work_root=tmp_path, manifest_files=(), episode_index=0,
        camera_key="front", window_start_us=0, window_end_us=1,
        sample_period_us=1, max_image_edge=1, jpeg_quality=1,
        task_id="a" * 32, window_id="b" * 32,
        source_package_id="pkg", source_version=1, raw_digest="d" * 64)

    with pytest.raises(media.AiWindowMediaError) as exc_timeout:
        task_run._run_isolated_media(
            "single", request, 8.0,
            opt_v_cmd=[sys.executable, "-c", str_child],
            opt_work_dir=tmp_path)
    assert exc_timeout.value.code == media.k_err_decode_timeout

    tp_deadline = time.monotonic() + 10.0
    while not path_marker.is_file() and time.monotonic() < tp_deadline:
        time.sleep(0.02)
    assert path_marker.is_file(), "真实 probe 子进程未启动，用例未覆盖拓扑"
    n_pid = int(path_marker.read_text(encoding="utf-8").strip())
    assert not _pid_alive(n_pid), "父进程组级超时未清理解码子进程内的 ffprobe"
