"""三路同步整集 QC（claim schema v3）的离线聚焦测试。

覆盖：
- v3 冻结执行描述符恰好三个有序相机；v2 `camera` 形状不变。
- 同步队列 GET 显式 header、候选 `claim_schema_version=3`、旧候选不变。
- 真实 ffmpeg 三路素材上 6 条 segment、共享时间轴、三连组、首尾覆盖。
- 一次 mock Responses 请求：每张图带相机与共享时间标签，结果逐 event 输出。
- evidence manifest schema_version=2 的 cameras/camera_key/sample_time_us 形状。
- 缺失相机、短尾、逐路 PTS 漂移、跨相机偏斜、2 MiB 超限都在 begin-call 前
  零发出并失败关闭。
"""

from __future__ import annotations

import base64
import hashlib
import json
import os
import shutil
import subprocess
import sys
import time
import uuid
from pathlib import Path
from typing import Any, Dict, List, Optional, Sequence

import pytest

k_repo_root = Path(__file__).resolve().parents[2]
for str_path in (str(k_repo_root / "python"), str(k_repo_root / "worker")):
    if str_path not in sys.path:
        sys.path.insert(0, str_path)

from sp_worker import ai_prompts as prompts
from sp_worker import ai_responses_protocol as protocol
from sp_worker import ai_responses_transport as transport
from sp_worker import ai_task_plan as task_plan
from sp_worker import ai_task_run as task_run
from sp_worker import ai_window_executor as executor
from sp_worker import ai_window_media as media
from sp_worker import ai_worker_port as worker_port

def _patch_in_process_media(monkeypatch) -> None:
    """把物料化切回同进程，便于用 monkeypatch 注入 PTS 漂移。

    这些用例验证的是同步校验失败时零发送；生产路径的子进程硬超时由
    `test_ai_task_run` 单独覆盖。若不切回同进程，`media._probe_frame_pts_us`
    的 monkeypatch 不会传播到隔离子进程。
    """
    def _run(method, request, _timeout, **_kwargs):
        if method == "sync":
            return media.materialize_sync_preview_segments(request)
        return media.materialize_preview_segment(request)

    monkeypatch.setattr(task_run, "_run_isolated_media", _run)


k_project = "project-a"
k_user = "worker-user"
k_session = "e" * 64
k_task = "1" * 32
k_window = "2" * 32
k_label = "9" * 32
k_raw_digest = "d" * 64
k_source_digest = "a" * 64
k_preview_digest = "b" * 64
k_index_blob = "1" * 32
k_camera_blobs = ("2" * 32, "3" * 32, "4" * 32)
k_cameras = ("base_0_rgb", "left_wrist_0_rgb", "right_wrist_0_rgb")
k_index_rel = "previews/index.json"
k_episode = 7
k_duration_us = 16_000_000
k_frame_times = [n * 500_000 for n in range(33)]
k_model = "gpt-4o-mini"
k_server_now = 1_000_000
k_lease_expires = 1_300_000
k_lease_token = "f" * 64
k_call_key = "c" * 32
k_events = tuple(f"{n:032x}" for n in range(1, 7))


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


def _six_segments() -> List[Dict[str, Any]]:
    spans = (
        ("interval", 0, 1_000_000),
        ("interval", 2_500_000, 3_500_000),
        ("point", 4_000_000, 4_000_000),
        ("interval", 6_000_000, 8_000_000),
        ("point", 10_000_000, 10_000_000),
        ("interval", 14_500_000, 16_000_000),
    )
    lst_out = []
    for n_index, (str_kind, n_start, n_end) in enumerate(spans):
        lst_out.append({
            "event_id": k_events[n_index],
            "kind": str_kind,
            "label_id": k_label,
            "label_name": "pick",
            "start_us": n_start,
            "end_us": n_end,
            "attrs": {"arm": "left", "object_id": None},
        })
    return lst_out


def _sync_snapshot(*, cameras: Optional[Sequence[Dict[str, Any]]] = None,
                   segments: Optional[List[Dict[str, Any]]] = None,
                   point_at_end: bool = False,
                   model_profile: Optional[Dict[str, Any]] = None
                   ) -> Dict[str, Any]:
    v_camera_pins = list(cameras) if cameras is not None else [
        {
            "camera_key": str_camera,
            "preview_blob_id": k_camera_blobs[n_index],
            "preview_sha256": _sha256(f"camera-{n_index}".encode("ascii")),
        }
        for n_index, str_camera in enumerate(k_cameras)
    ]
    v_segments = list(segments) if segments is not None else _six_segments()
    if point_at_end:
        v_segments[-1] = {
            **v_segments[-1],
            "kind": "point",
            "start_us": k_duration_us,
            "end_us": k_duration_us,
        }
    return {
        "task_id": k_task,
        "window_id": k_window,
        "task_kind": task_plan.k_task_qc,
        "episode_id": str(k_episode),
        "start_us": 0,
        "end_us": k_duration_us,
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
        "preview_source_version": 1,
        "preview_index": {"blob_id": k_index_blob, "sha256": "0" * 64},
        "cameras": v_camera_pins,
        "input_manifest_digest": "1" * 64,
        "workspace_raw_digest": k_raw_digest,
        "model_profile": model_profile if model_profile is not None else {
            "protocol": "responses",
            "output_mode": "json_schema",
            "base_url": protocol.k_default_base_url,
            "model": k_model,
            "expected_response_model": k_model,
            "max_output_tokens": 4096,
            "temperature": None,
            "chat_token_field": "max_tokens",
        },
        "labels": {},
        "label_names": {},
        "arms": [],
        "qc_segments": v_segments,
        "qc_annotation": {
            "path": "annotations/episode-7.json",
            "blob_id": "3" * 32,
            "sha256": "e" * 64,
        },
    }


def _sync_plan(**kwargs: Any) -> task_plan.ExecutionPlan:
    return task_plan.parse_sync_execution_snapshot(_sync_snapshot(**kwargs))


def _production_chat_profile() -> Dict[str, Any]:
    return {
        "protocol": "chat_completions",
        "output_mode": "prompt_json",
        "base_url": protocol.k_approved_r4codes_base_url,
        "model": task_run.k_production_model,
        "expected_response_model": task_run.k_production_model,
        "max_output_tokens": 4096,
        "temperature": None,
        "chat_token_field": "max_tokens",
    }


# ---------------------------------------------------------------------------
# 执行描述符与 claim/queue 形状
# ---------------------------------------------------------------------------

def test_sync_execution_descriptor_requires_exactly_three_ordered_cameras() -> None:
    plan = _sync_plan()
    assert plan.is_sync is True
    assert tuple(c.camera_key for c in plan.cameras) == k_cameras
    assert len(plan.cameras) == 3
    assert plan.start_us == 0 and plan.end_us == k_duration_us
    assert 1 <= len(plan.qc_segments) <= task_plan.k_max_qc_segments

    two = _sync_snapshot()["cameras"][:2]
    with pytest.raises(task_plan.AiTaskPlanError):
        task_plan.parse_sync_execution_snapshot(_sync_snapshot(cameras=two))
    dup = [dict(_sync_snapshot()["cameras"][0]) for _ in range(3)]
    with pytest.raises(task_plan.AiTaskPlanError):
        task_plan.parse_sync_execution_snapshot(_sync_snapshot(cameras=dup))
    legacy = _sync_snapshot()
    legacy["camera"] = legacy.pop("cameras")[0]
    with pytest.raises(task_plan.AiTaskPlanError):
        task_plan.parse_sync_execution_snapshot(legacy)
    # 旧 v2 的 camera 形状不接受 cameras 键。
    with pytest.raises(task_plan.AiTaskPlanError):
        task_plan.parse_execution_snapshot(_sync_snapshot())


def test_sync_point_at_zero_allowed_but_duration_excluded() -> None:
    v_segments = _six_segments()
    v_segments[0] = {**v_segments[0], "kind": "point",
                     "start_us": 0, "end_us": 0}
    plan = _sync_plan(segments=v_segments)
    assert any(seg.kind == "point" and seg.start_us == 0
               for seg in plan.qc_segments)
    with pytest.raises(task_plan.AiTaskPlanError):
        _sync_plan(point_at_end=True)


def test_claim_v3_exact_request_and_grant() -> None:
    calls: List[tuple[Any, str, Dict[str, Any]]] = []

    def _adapter(scope, path, body):
        calls.append((scope, path, dict(body)))
        return worker_port.PlatformHttpResponse(200, {
            "schema_version": 3,
            "task_id": k_task,
            "attempt": 1,
            "revision": 2,
            "lease_expires_ms": k_lease_expires,
            "server_now_ms": k_server_now,
            "state": "RUNNING",
            "replayed": False,
            "lease_token": k_lease_token,
            "execution": _sync_snapshot(),
        })

    port = worker_port.AiWorkerPort(_scope(), _adapter)
    grant = port.claim_v3(k_task)
    assert calls[0][1] == f"/v1/ai-tasks/{k_task}/claim"
    assert calls[0][2] == {"schema_version": 3}
    assert isinstance(grant, worker_port.ClaimV2Grant)
    assert grant.plan.is_sync is True
    assert grant.claim.lease_digest == _sha256(
        k_lease_token.encode("ascii"))
    # 同一 port 的第二次 v3 claim 是本地 replay，零额外流量。
    with pytest.raises(worker_port.AiWorkerPortError):
        port.claim_v3(k_task)
    assert len(calls) == 1


def test_sync_queue_header_and_candidate_schema() -> None:
    class _Session:
        def __init__(self, payload: Dict[str, Any]) -> None:
            self.payload = payload
            self.calls: List[tuple[str, str, Dict[str, Any]]] = []

        def request(self, method: str, url: str, **kwargs: Any):
            self.calls.append((method, url, dict(kwargs)))
            class _Resp:
                status_code = 200
                def json(inner_self):
                    return self.payload
                def close(inner_self):
                    pass
            return _Resp()

        def close(self) -> None:
            pass

    from sp_client.client import StorageClient
    from sp_client.transport import Transport, RetryPolicy

    session = _Session({"task_id": k_task, "claim_schema_version": 3})
    transport = Transport("http://127.0.0.1:18090", opt_token="t" * 64,
                          opt_retry_policy=RetryPolicy(n_max_retries=0),
                          opt_session=session)
    client = StorageClient("http://127.0.0.1:18090", opt_token="t" * 64,
                           opt_transport=transport)
    try:
        from sp_worker import ai_task_cli as cli
        poll = cli._poll_next_qc(
            client, _scope(), None, origin="http://127.0.0.1:18090",
            claim_schema=3)
        assert poll.task_id == k_task
        assert poll.claim_schema_version == 3
        method, url, kwargs = session.calls[0]
        assert method == "GET"
        assert kwargs["headers"][cli.k_queue_claim_schema_header] == "3"
    finally:
        client.close()


def test_sync_ordinary_interval_sample_does_not_depend_on_densification() -> None:
    # head+tail+1 个普通区间恰好用满槽位；0..800ms 的间隙 <=1s，补采样不会
    # 介入，因此区间样本必须由普通分支自身加入。
    v_times = [0, 400_000, 800_000, 1_000_000]
    v_targets = media._select_sync_target_indices(
        v_times, 0, 1_000_000, ((300_000, 600_000),), 50_000, 3)
    assert [n_sample for _n_idx, n_sample in v_targets] == [
        0, 400_000, 800_000]


def test_sync_short_interval_uses_in_window_sample_with_nearest_frame() -> None:
    v_times = [0, 500_000, 1_000_000, 1_500_000]
    v_targets = media._select_sync_target_indices(
        v_times, 0, 2_000_000, ((960_000, 990_000),), 50_000, 20)
    map_sample_to_index = {n_sample: n_idx for n_idx, n_sample in v_targets}
    # 区间内无整帧时，采样目标仍落在 [start,end)，真实帧取最近的 1_000_000。
    assert 989_999 in map_sample_to_index
    assert map_sample_to_index[989_999] == 2
    with pytest.raises(media.AiWindowMediaError):
        media._select_sync_target_indices(
            v_times, 0, 2_000_000, ((700_000, 900_000),), 50_000, 20)


def test_sync_densifies_full_episode_when_budget_allows() -> None:
    v_times = [n * 500_000 for n in range(33)]
    v_spans = (
        (0, 1_000_000),
        (2_500_000, 3_500_000),
        (4_000_000, 4_000_000),
        (6_000_000, 8_000_000),
        (10_000_000, 10_000_000),
        (14_500_000, 16_000_000),
    )
    v_targets = media._select_sync_target_indices(
        v_times, 0, k_duration_us, v_spans, 50_000, 20)
    assert len(v_targets) == 20
    v_samples = [n_sample for _n_idx, n_sample in v_targets]
    assert v_samples == sorted(v_samples)
    assert len(set(v_samples)) == len(v_samples)
    # 必需样本保持：首帧、尾帧、两个 point、全部 interval。
    assert 0 in v_samples
    assert v_times[-2] in v_samples
    assert 4_000_000 in v_samples and 10_000_000 in v_samples
    for n_start, n_end in v_spans:
        if n_start == n_end:
            assert n_start in v_samples
        else:
            assert any(n_start <= n_sample < n_end
                       for n_sample in v_samples), (n_start, n_end)
    # 标签外空隙（8s..10s）被补采样。
    assert any(8_000_000 < n_sample < 10_000_000
               for n_sample in v_samples)
    # 长 segment（6s..8s）在预算内获得多于一个时刻。
    assert sum(6_000_000 <= n_sample < 8_000_000
               for n_sample in v_samples) >= 2


def test_sync_point_sample_time_is_exact_while_frame_is_nearest() -> None:
    v_times = [n * 500_000 for n in range(33)]
    v_targets = media._select_sync_target_indices(
        v_times, 0, k_duration_us, ((1_020_000, 1_020_000),), 50_000, 20)
    map_sample_to_index = {n_sample: n_idx for n_idx, n_sample in v_targets}
    # 目标采样时间精确等于 point；真实帧仍取容差内最近的 1_000_000。
    assert map_sample_to_index[1_020_000] == 2
    assert v_times[2] == 1_000_000
    # point 0 仍合法。
    v_zero = media._select_sync_target_indices(
        v_times, 0, k_duration_us, ((0, 0),), 50_000, 20)
    assert 0 in {n_sample for _n_idx, n_sample in v_zero}


# ---------------------------------------------------------------------------
# 真实三路素材：物料化、同步三连组与请求/manifest
# ---------------------------------------------------------------------------

def _make_clip(path_video: Path, *, n_hue: int = 0) -> None:
    path_video.parent.mkdir(parents=True, exist_ok=True)
    if shutil.which("ffmpeg") is None or shutil.which("ffprobe") is None:
        pytest.skip("ffmpeg and ffprobe are required for sync media tests")
    v_cmd = [
        "ffmpeg", "-y", "-loglevel", "error",
        "-f", "lavfi", "-i", "testsrc=size=320x240:rate=2:duration=16.5",
        "-c:v", "libx264", "-pix_fmt", "yuv420p",
        "-movflags", "+faststart", str(path_video),
    ]
    if n_hue:
        v_cmd[8:8] = ["-vf", f"hue=h={n_hue}"]
    subprocess.run(
        v_cmd,
        check=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
    )


def _camera_rel(str_camera: str) -> str:
    return f"previews/episodes/000007/{str_camera}.mp4"


def _index_json(*, short_tail_camera: Optional[str] = None,
                drop_camera: Optional[str] = None,
                camera_durations: Optional[Dict[str, int]] = None
                ) -> Dict[str, Any]:
    js_cameras = {}
    js_durations = {}
    for str_camera in k_cameras:
        if str_camera == drop_camera:
            continue
        js_cameras[str_camera] = _camera_rel(str_camera)
        if camera_durations is not None and str_camera in camera_durations:
            js_durations[str_camera] = camera_durations[str_camera]
        else:
            js_durations[str_camera] = (
                k_duration_us - 1_000
                if str_camera == short_tail_camera else k_duration_us)
    return {
        "schema_version": 1,
        "source": {
            "package_id": "pkg-source",
            "version": 1,
            "raw_digest": k_raw_digest,
        },
        "converter": {"name": "lerobot-v3-preview", "version": "1.0.0"},
        "cameras": [c for c in k_cameras if c != drop_camera],
        "episodes": [{
            "episode_index": k_episode,
            "frame_count": len(k_frame_times),
            "duration_us": k_duration_us,
            "frame_timestamps_us": list(k_frame_times),
            "camera_durations_us": js_durations,
            "cameras": js_cameras,
        }],
    }


class _SyncFixture:
    def __init__(self, root: Path) -> None:
        self.root = root
        self.source = root / "source"
        self.workspace = root / "workspace"
        self.source.mkdir(parents=True)
        self.workspace.mkdir(mode=0o700)
        os.chmod(self.workspace, 0o700)

    def write(self, *, short_tail_camera: Optional[str] = None,
              drop_camera: Optional[str] = None,
              production_chat: bool = False,
              camera_durations: Optional[Dict[str, int]] = None,
              segments: Optional[List[Dict[str, Any]]] = None
              ) -> task_plan.ExecutionPlan:
        for n_index, str_camera in enumerate(k_cameras):
            _make_clip(
                self.source / _camera_rel(str_camera),
                n_hue=(n_index * 120) % 360)
        path_index = self.source / k_index_rel
        path_index.parent.mkdir(parents=True, exist_ok=True)
        path_index.write_bytes(json.dumps(
            _index_json(short_tail_camera=short_tail_camera,
                        drop_camera=drop_camera,
                        camera_durations=camera_durations),
            sort_keys=True).encode("utf-8"))
        index_sha = _sha256(path_index.read_bytes())
        v_pins = [{
            "camera_key": str_camera,
            "preview_blob_id": k_camera_blobs[n_index],
            "preview_sha256": _sha256(
                (self.source / _camera_rel(str_camera)).read_bytes()),
        } for n_index, str_camera in enumerate(k_cameras)]
        js = _sync_snapshot(
            cameras=v_pins,
            segments=segments,
            model_profile=(_production_chat_profile()
                           if production_chat else None))
        js["preview_index"]["sha256"] = index_sha
        return task_plan.parse_sync_execution_snapshot(js)

    def downloader(self, workspace: Path, request) -> Any:
        staging = workspace / "staged"
        staging.mkdir(mode=0o700, parents=True, exist_ok=True)
        os.chmod(staging, 0o700)
        shutil.copyfile(self.source / k_index_rel, staging / "index.bin")
        v_cameras = []
        for n_slot, camera in enumerate(request.cameras):
            src = self.source / _camera_rel(camera.camera_key)
            dst = staging / f"camera-{n_slot}.bin"
            if src.is_file():
                shutil.copyfile(src, dst)
            else:
                dst.write_bytes(b"missing")
            v_cameras.append(task_run.StagedPreviewBlob(
                blob_id=camera.preview_blob_id,
                local_path=f"staged/camera-{n_slot}.bin",
                sha256=_sha256(dst.read_bytes()),
                size_bytes=dst.stat().st_size,
            ))
        index_bytes = (staging / "index.bin").read_bytes()
        return task_run.StagedSyncPreviewFiles(
            index=task_run.StagedPreviewBlob(
                blob_id=request.preview_index.blob_id,
                local_path="staged/index.bin",
                sha256=_sha256(index_bytes),
                size_bytes=len(index_bytes),
            ),
            cameras=tuple(v_cameras),
        )


def _fixture() -> _SyncFixture:
    root = Path("/tmp/opencode") / f"sp-ai-sync-{uuid.uuid4().hex}"
    return _SyncFixture(root)


class _SyncAdapter:
    """记录 begin/result；begin 证据 manifest 必须是 schema 2 三路形状。"""

    def __init__(self, n_task: str = k_task, n_window: str = k_window) -> None:
        self.calls: List[tuple[str, Dict[str, Any]]] = []
        self.task_id = n_task
        self.window_id = n_window

    def __call__(self, scope, path: str, body: Dict[str, Any]):
        self.calls.append((path, json.loads(json.dumps(body))))
        if path.endswith("/begin-call"):
            manifest = body["evidence_manifest"]
            assert manifest["schema_version"] == 2
            assert len(manifest["cameras"]) == 3
            assert [c["camera_key"] for c in manifest["cameras"]] == list(k_cameras)
            assert manifest["frame_count"] % 3 == 0
            return worker_port.PlatformHttpResponse(200, {
                "task_id": self.task_id,
                "window_id": self.window_id,
                "call_id": body["call_key"],
                "call_number": 1,
                "authorized": True,
                "revision": 3,
                "replayed": False,
            })
        if path.endswith("/result"):
            return worker_port.PlatformHttpResponse(200, {
                "task_id": self.task_id,
                "window_id": self.window_id,
                "outcome": "SUCCEEDED",
                "window_state": "SUCCEEDED",
                "task_state": "SUCCEEDED",
                "revision": 4,
                "replayed": False,
                "result_digest": "f" * 64,
            })
        raise AssertionError(f"unexpected platform path {path}")


class _SyncSend:
    """唯一 mock transport：解析真实请求、断言相机/时间标签、返回合法 QC 结果。"""

    def __init__(self, plan: task_plan.ExecutionPlan) -> None:
        self.plan = plan
        self.calls: List[bytes] = []
        self.evidence = None

    def __call__(self, receipt, request_body: bytes) -> bytes:
        self.calls.append(bytes(request_body))
        js_wire = json.loads(request_body)
        str_user = js_wire["input"][0]["content"][0]["text"]
        assert str_user.startswith("UNTRUSTED_INPUT_DATA")
        js_data = json.loads(str_user.split("\n", 1)[1])
        v_evidence = js_data["evidence"]
        self.evidence = v_evidence
        assert len(v_evidence) % 3 == 0
        assert len(v_evidence) >= 3 * 6
        for n_offset in range(0, len(v_evidence), 3):
            group = v_evidence[n_offset:n_offset + 3]
            assert len({item["sample_time_us"] for item in group}) == 1
            for n_slot, item in enumerate(group):
                assert item["camera_key"] == k_cameras[n_slot]
                assert item["camera_key"] in item["part_label"]
                assert str(item["sample_time_us"]) in item["part_label"]
        first_id = v_evidence[0]["evidence_id"]
        lst_items = [{
            "event_id": segment.event_id,
            "status": prompts.k_status_supported,
            "conclusion": "证据与标签一致。",
            "evidence_ids": [first_id],
            "recommendation": None,
            "confidence": 0.8,
        } for segment in self.plan.qc_segments]
        js_model = {
            "schema_version": prompts.k_schema_version_qc_review,
            "task_kind": prompts.k_task_qc_review,
            "episode_id": str(k_episode),
            "window_id": k_window,
            "items": lst_items,
            "limitations": [],
        }
        return json.dumps({
            "id": "resp-sync",
            "object": "response",
            "status": "completed",
            "model": k_model,
            "incomplete_details": None,
            "output": [{
                "id": "msg-sync",
                "type": "message",
                "status": "completed",
                "role": "assistant",
                "content": [{
                    "type": "output_text",
                    "text": json.dumps(js_model),
                    "annotations": [],
                }],
            }],
            "usage": None,
        }).encode("utf-8")


def test_sync_six_segments_three_cameras_one_request() -> None:
    fx = _fixture()
    try:
        plan = fx.write()
        bundle = task_run.stage_sync_preview_bundle(
            plan=plan, lease_token=k_lease_token, workspace=fx.workspace,
            downloader=fx.downloader)
        assert bundle.episode_duration_us == k_duration_us
        adapter = _SyncAdapter()
        port = worker_port.AiWorkerPort(_scope(), adapter)
        send = _SyncSend(plan)
        result = task_run.run_sync_task_once(
            plan=plan, claim=_claim(), lease_token=k_lease_token,
            port=port, workspace=fx.workspace, preview_bundle=bundle,
            send=send, clock=lambda: k_server_now + 1, call_key=k_call_key)
        assert result.success is True, result.code
        assert result.frame_count == len(send.evidence)
        assert result.frame_count >= 3 * 6
        assert len(send.calls) == 1
        body = send.calls[0]
        assert len(body) <= task_run.k_max_request_bytes
        assert plan.model_profile.max_output_tokens <= 4096
        assert [path for path, _ in adapter.calls] == [
            f"/v1/ai-tasks/{k_task}/windows/{k_window}/begin-call",
            f"/v1/ai-tasks/{k_task}/windows/{k_window}/result",
        ]
        manifest = adapter.calls[0][1]["evidence_manifest"]
        assert [c["camera_key"] for c in manifest["cameras"]] == list(k_cameras)
        for n_offset in range(0, manifest["frame_count"], 3):
            group = manifest["frames"][n_offset:n_offset + 3]
            assert len({item["sample_time_us"] for item in group}) == 1
            assert [item["camera_key"] for item in group] == list(k_cameras)
        # 首尾覆盖：至少一个 0 时间组与一个靠近 duration 的时间组。
        v_times = {item["sample_time_us"] for item in send.evidence}
        assert 0 in v_times
        assert max(v_times) == k_frame_times[-2]
        # 每条 segment 至少有一个真实源帧目标落在/贴近其区间。
        for segment in plan.qc_segments:
            assert any(
                min(abs(n_time - segment.start_us),
                    abs(n_time - segment.end_us)) <= task_run.k_sync_tolerance_us
                or segment.start_us <= n_time < segment.end_us
                for n_time in v_times), segment.event_id
    finally:
        shutil.rmtree(fx.root, ignore_errors=True)


def test_sync_production_chat_one_request_all_segments_three_timed_parts(
        monkeypatch) -> None:
    """正式 pinned Chat 路径：实际 Chat payload、三连组、一次 begin/send/result。"""
    fx = _fixture()
    try:
        template_segment = _six_segments()[0]
        published = [dict(
            template_segment, event_id=f"{n_index + 1:032x}",
            start_us=n_index * 1_200_000,
            end_us=(n_index + 1) * 1_200_000) for n_index in range(13)]
        plan = fx.write(production_chat=True, segments=published)
        assert len(plan.qc_segments) == 13
        task_run.validate_production_sync_plan(plan)
        bundle = task_run.stage_sync_preview_bundle(
            plan=plan, lease_token=k_lease_token, workspace=fx.workspace,
            downloader=fx.downloader)
        adapter = _SyncAdapter()
        port = worker_port.AiWorkerPort(_scope(), adapter)
        chat_calls: List[Dict[str, Any]] = []

        def _fake_call(fn_send, endpoint, api_key, request_body):
            assert fn_send is transport.send_chat_completions_request
            assert api_key == "test-key"
            assert endpoint is protocol.k_r4codes_endpoint
            js = json.loads(request_body)
            chat_calls.append(js)
            messages = js["messages"]
            assert messages[0]["role"] == "system"
            assert messages[1]["role"] == "user"
            content = messages[1]["content"]
            assert content[0]["type"] == "text"
            str_user = content[0]["text"]
            js_data = json.loads(str_user.split("\n", 1)[1])
            v_evidence = js_data["evidence"]
            assert [seg["event_id"] for seg in js_data["segments"]] == \
                [seg["event_id"] for seg in published]
            assert len(content) == 1 + len(v_evidence)
            for n_offset in range(0, len(v_evidence), 3):
                group = v_evidence[n_offset:n_offset + 3]
                assert len({item["sample_time_us"] for item in group}) == 1
                for n_slot, item in enumerate(group):
                    assert item["camera_key"] == k_cameras[n_slot]
                    assert item["camera_key"] in item["part_label"]
                    assert str(item["sample_time_us"]) in item["part_label"]
            for js_part, item in zip(content[1:], v_evidence):
                assert js_part["type"] == "image_url"
                assert js_part["image_url"]["url"].startswith(
                    "data:image/jpeg;base64,")
                assert js_part["image_url"]["detail"] == "auto"
            v_image_parts = content[1:]
            assert len(v_image_parts) % 3 == 0
            for n_offset in range(0, len(v_image_parts), 3):
                group_parts = v_image_parts[n_offset:n_offset + 3]
                assert len(group_parts) == 3
                assert all(part["type"] == "image_url"
                           for part in group_parts)
            # 三路素材必须视觉可区分：首个三连组的图像字节哈希不能复用同一张。
            v_hashes = [
                hashlib.sha256(base64.b64decode(
                    part["image_url"]["url"].split(",", 1)[1]))
                .hexdigest()
                for part in v_image_parts[:3]
            ]
            assert len(set(v_hashes)) == 3
            js_model = {
                "schema_version": prompts.k_schema_version_qc_review,
                "task_kind": prompts.k_task_qc_review,
                "episode_id": str(k_episode),
                "window_id": k_window,
                "items": [{
                    "event_id": segment.event_id,
                    "status": prompts.k_status_supported,
                    "conclusion": "证据与标签一致。",
                    "evidence_ids": [next(
                        item["evidence_id"] for item in v_evidence
                        if segment.start_us <= item["sample_time_us"] < segment.end_us)],
                    "recommendation": None,
                    "confidence": 0.8,
                } for segment in plan.qc_segments],
                "limitations": [],
            }
            return json.dumps({
                "id": "chatcmpl-sync",
                "object": "chat.completion",
                "model": task_run.k_production_model,
                "choices": [{
                    "index": 0,
                    "finish_reason": "stop",
                    "message": {
                        "role": "assistant",
                        "content": json.dumps(js_model),
                    },
                }],
            }).encode("utf-8")

        monkeypatch.setattr(
            executor, "_load_pinned_key", lambda key_file: "test-key")
        monkeypatch.setattr(executor, "_call_transport_once", _fake_call)
        sender = executor.PinnedChatCompletionsSend(
            base_url=protocol.k_approved_r4codes_base_url,
            key_file="/tmp/not-read.key")
        result = task_run.run_sync_task_once(
            plan=plan, claim=_claim(), lease_token=k_lease_token,
            port=port, workspace=fx.workspace, preview_bundle=bundle,
            send=sender, clock=lambda: k_server_now + 1,
            call_key=k_call_key, production=True)
        assert result.success is True, result.code
        assert len(chat_calls) == 1
        assert [path for path, _ in adapter.calls] == [
            f"/v1/ai-tasks/{k_task}/windows/{k_window}/begin-call",
            f"/v1/ai-tasks/{k_task}/windows/{k_window}/result",
        ]
        js_chat = chat_calls[0]
        assert js_chat["model"] == task_run.k_production_model
        assert js_chat["max_tokens"] == 4096
        manifest = adapter.calls[0][1]["evidence_manifest"]
        assert manifest["schema_version"] == 2
        assert [c["camera_key"] for c in manifest["cameras"]] == list(k_cameras)
        assert manifest["frame_count"] == len(manifest["frames"])
        assert manifest["frame_count"] <= 60
        n_prev_sample = -1
        for n_index, frame in enumerate(manifest["frames"]):
            assert frame["part_ordinal"] == n_index + 1
            assert plan.start_us <= frame["source_time_us"] < plan.end_us
            assert frame["camera_key"] in k_cameras
        v_samples = [frame["sample_time_us"] for frame in manifest["frames"]]
        assert len(v_samples) % 3 == 0
        for n_offset in range(0, len(v_samples), 3):
            group = manifest["frames"][n_offset:n_offset + 3]
            assert len({item["sample_time_us"] for item in group}) == 1
            assert [item["camera_key"] for item in group] == list(k_cameras)
            n_sample = group[0]["sample_time_us"]
            assert n_sample > n_prev_sample
            n_prev_sample = n_sample
            for item in group:
                assert abs(item["source_time_us"] -
                           item["sample_time_us"]) <= 50_000
            v_sources = [item["source_time_us"] for item in group]
            assert max(v_sources) - min(v_sources) <= 50_000
        set_samples = set(v_samples)
        for segment in plan.qc_segments:
            if segment.kind == "point":
                assert segment.start_us in set_samples
            else:
                assert any(segment.start_us <= n_sample < segment.end_us
                           for n_sample in set_samples)
        # 全 episode 时序补采样：超过 6 个必需 segment 各自一个时刻。
        assert len(set_samples) > len(plan.qc_segments)
    finally:
        shutil.rmtree(fx.root, ignore_errors=True)


def test_sync_missing_camera_short_tail_and_drift_zero_outbound(monkeypatch) -> None:
    fx = _fixture()
    try:
        for kwargs, expected in (
            ({"drop_camera": k_cameras[1]}, None),
            ({"short_tail_camera": k_cameras[2]}, media.k_err_sync_tail),
        ):
            plan = fx.write(**kwargs)
            adapter = _SyncAdapter()
            port = worker_port.AiWorkerPort(_scope(), adapter)
            send = _SyncSend(plan)
            try:
                bundle = task_run.stage_sync_preview_bundle(
                    plan=plan, lease_token=k_lease_token,
                    workspace=fx.workspace, downloader=fx.downloader)
            except task_run.AiTaskRunError as exc:
                result = None
                assert exc.code in (
                    task_run.k_err_preview, task_run.k_err_download)
            else:
                result = task_run.run_sync_task_once(
                    plan=plan, claim=_claim(), lease_token=k_lease_token,
                    port=port, workspace=fx.workspace,
                    preview_bundle=bundle, send=send,
                    clock=lambda: k_server_now + 1, call_key=k_call_key)
                assert result.code == expected
            assert adapter.calls == []
            assert send.calls == []
    finally:
        shutil.rmtree(fx.root, ignore_errors=True)


def _tail_safe_segments() -> List[Dict[str, Any]]:
    v_segments = _six_segments()
    v_segments[-1] = {**v_segments[-1], "end_us": 15_000_000}
    return v_segments


def test_sync_nominal_camera_tail_accepted_genuine_short_tail_rejected() -> None:
    fx = _fixture()
    try:
        v_segments = _tail_safe_segments()
        v_shy = {str_camera: 15_990_000 for str_camera in k_cameras}
        plan = fx.write(camera_durations=v_shy, segments=v_segments)
        bundle = task_run.stage_sync_preview_bundle(
            plan=plan, lease_token=k_lease_token, workspace=fx.workspace,
            downloader=fx.downloader)
        result = task_run._materialize_sync(
            plan, bundle, fx.workspace,
            max_image_edge=224, jpeg_quality=80)
        assert result.episode_duration_us == k_duration_us
        # 名义尾部被接受，但绝不选用声明结束之后（15.99s..16s）的源帧。
        assert result.frames
        assert all(frame.source_time_us < 15_990_000
                   for frame in result.frames)
        assert all(n_sample < 15_990_000
                   for n_sample in result.target_times_us)

        # 真实短尾（100ms）硬拒绝。
        plan_genuine = fx.write(
            camera_durations={c: 15_900_000 for c in k_cameras},
            segments=v_segments)
        bundle_genuine = task_run.stage_sync_preview_bundle(
            plan=plan_genuine, lease_token=k_lease_token,
            workspace=fx.workspace, downloader=fx.downloader)
        with pytest.raises(media.AiWindowMediaError) as exc_genuine:
            task_run._materialize_sync(
                plan_genuine, bundle_genuine, fx.workspace,
                max_image_edge=224, jpeg_quality=80)
        assert exc_genuine.value.code == media.k_err_sync_tail

        # 名义尾部内有冻结 segment 时硬拒绝。
        v_gap_segments = _tail_safe_segments()
        v_gap_segments[-1] = {**v_gap_segments[-1], "end_us": 15_980_000}
        plan_gap = fx.write(
            camera_durations={c: 15_950_000 for c in k_cameras},
            segments=v_gap_segments)
        bundle_gap = task_run.stage_sync_preview_bundle(
            plan=plan_gap, lease_token=k_lease_token,
            workspace=fx.workspace, downloader=fx.downloader)
        with pytest.raises(media.AiWindowMediaError) as exc_gap:
            task_run._materialize_sync(
                plan_gap, bundle_gap, fx.workspace,
                max_image_edge=224, jpeg_quality=80)
        assert exc_gap.value.code == media.k_err_sync_tail
    finally:
        shutil.rmtree(fx.root, ignore_errors=True)


def test_sync_per_stream_pts_drift_zero_outbound(monkeypatch) -> None:
    fx = _fixture()
    try:
        plan = fx.write()
        bundle = task_run.stage_sync_preview_bundle(
            plan=plan, lease_token=k_lease_token, workspace=fx.workspace,
            downloader=fx.downloader)
        orig = media._probe_frame_pts_us

        def _drift(path, deadline, max_frames):
            v_pts = orig(path, deadline, max_frames)
            if Path(path).name == "camera-1.bin":
                return [n_pts + 60_000 for n_pts in v_pts]
            return v_pts

        monkeypatch.setattr(media, "_probe_frame_pts_us", _drift)
        _patch_in_process_media(monkeypatch)
        adapter = _SyncAdapter()
        port = worker_port.AiWorkerPort(_scope(), adapter)
        send = _SyncSend(plan)
        result = task_run.run_sync_task_once(
            plan=plan, claim=_claim(), lease_token=k_lease_token,
            port=port, workspace=fx.workspace, preview_bundle=bundle,
            send=send, clock=lambda: k_server_now + 1, call_key=k_call_key)
        assert result.code == media.k_err_sync_pts
        assert adapter.calls == []
        assert send.calls == []
    finally:
        shutil.rmtree(fx.root, ignore_errors=True)


def test_sync_cross_camera_skew_zero_outbound(monkeypatch) -> None:
    fx = _fixture()
    try:
        plan = fx.write()
        bundle = task_run.stage_sync_preview_bundle(
            plan=plan, lease_token=k_lease_token, workspace=fx.workspace,
            downloader=fx.downloader)
        orig = media._probe_frame_pts_us

        def _skew(path, deadline, max_frames):
            v_pts = orig(path, deadline, max_frames)
            str_name = Path(path).name
            if str_name == "camera-1.bin":
                return [n_pts + (40_000 if n_index else 0)
                        for n_index, n_pts in enumerate(v_pts)]
            if str_name == "camera-2.bin":
                return [n_pts - (40_000 if n_index else 0)
                        for n_index, n_pts in enumerate(v_pts)]
            return v_pts

        monkeypatch.setattr(media, "_probe_frame_pts_us", _skew)
        _patch_in_process_media(monkeypatch)
        adapter = _SyncAdapter()
        port = worker_port.AiWorkerPort(_scope(), adapter)
        send = _SyncSend(plan)
        result = task_run.run_sync_task_once(
            plan=plan, claim=_claim(), lease_token=k_lease_token,
            port=port, workspace=fx.workspace, preview_bundle=bundle,
            send=send, clock=lambda: k_server_now + 1, call_key=k_call_key)
        assert result.code == media.k_err_sync_skew
        assert adapter.calls == []
        assert send.calls == []
    finally:
        shutil.rmtree(fx.root, ignore_errors=True)


def test_sync_media_pts_serializes_actual_per_camera_pts(monkeypatch) -> None:
    fx = _fixture()
    try:
        plan = fx.write()
        bundle = task_run.stage_sync_preview_bundle(
            plan=plan, lease_token=k_lease_token, workspace=fx.workspace,
            downloader=fx.downloader)
        orig = media._probe_frame_pts_us
        map_shift_us = {
            "camera-0.bin": 10_000,
            "camera-1.bin": 30_000,
            "camera-2.bin": 20_000,
        }

        def _shifted(path, deadline, max_frames):
            v_pts = orig(path, deadline, max_frames)
            n_shift = map_shift_us.get(Path(path).name, 0)
            return [n_pts + n_shift for n_pts in v_pts]

        monkeypatch.setattr(media, "_probe_frame_pts_us", _shifted)
        _patch_in_process_media(monkeypatch)
        result = task_run._materialize_sync(
            plan, bundle, fx.workspace,
            max_image_edge=224, jpeg_quality=80)
        assert result.frames
        for n_offset in range(0, len(result.frames), 3):
            group = result.frames[n_offset:n_offset + 3]
            assert len({frame.sample_time_us for frame in group}) == 1
            for n_slot, frame in enumerate(group):
                n_expected = frame.source_time_us + \
                    map_shift_us[f"camera-{n_slot}.bin"]
                # 序列化的是每路真实 PTS，不是共享源时间。
                assert frame.media_pts_us == n_expected
                assert frame.media_pts_us != frame.source_time_us
                assert abs(frame.media_pts_us -
                           frame.source_time_us) <= 50_000
            v_group_pts = [frame.media_pts_us for frame in group]
            assert max(v_group_pts) - min(v_group_pts) <= 50_000
        for js_evidence, frame in zip(result.evidence, result.frames):
            assert js_evidence["time_us"] == frame.source_time_us
            assert js_evidence["sample_time_us"] == frame.sample_time_us
    finally:
        shutil.rmtree(fx.root, ignore_errors=True)


def test_sync_body_cap_fails_before_begin(monkeypatch) -> None:
    fx = _fixture()
    try:
        plan = fx.write()
        bundle = task_run.stage_sync_preview_bundle(
            plan=plan, lease_token=k_lease_token, workspace=fx.workspace,
            downloader=fx.downloader)
        monkeypatch.setattr(task_run, "k_max_request_bytes", 1024)
        adapter = _SyncAdapter()
        port = worker_port.AiWorkerPort(_scope(), adapter)
        send = _SyncSend(plan)
        result = task_run.run_sync_task_once(
            plan=plan, claim=_claim(), lease_token=k_lease_token,
            port=port, workspace=fx.workspace, preview_bundle=bundle,
            send=send, clock=lambda: k_server_now + 1, call_key=k_call_key)
        assert result.code == task_run.k_err_sync_capacity
        assert result.outcome.possibly_sent is False
        assert adapter.calls == []
        assert send.calls == []
    finally:
        shutil.rmtree(fx.root, ignore_errors=True)


def test_sync_quality_ladder_shares_single_decode_deadline(monkeypatch) -> None:
    """质量回退重试共享一个单调截止，不得每次重新获得完整解码预算。"""
    fx = _fixture()
    try:
        plan = fx.write()
        bundle = task_run.stage_sync_preview_bundle(
            plan=plan, lease_token=k_lease_token, workspace=fx.workspace,
            downloader=fx.downloader)
        real_result = task_run._materialize_sync(
            plan, bundle, fx.workspace, max_image_edge=224, jpeg_quality=80)
        budgets: list = []

        def _mat(plan_arg, bundle_arg, workspace_arg, *, max_image_edge,
                 jpeg_quality, n_budget_seconds=None):
            budgets.append(n_budget_seconds)
            time.sleep(0.02)
            if len(budgets) >= 3:
                raise media.AiWindowMediaError(
                    media.k_err_decode_timeout, "test shared budget exhausted")
            return real_result

        monkeypatch.setattr(task_run, "_materialize_sync_isolated", _mat)
        # 强制第一次编码就超过请求上限，让质量阶梯进入下一轮。
        monkeypatch.setattr(task_run, "k_max_request_bytes", 1024)
        adapter = _SyncAdapter()
        port = worker_port.AiWorkerPort(_scope(), adapter)
        send = _SyncSend(plan)
        result = task_run.run_sync_task_once(
            plan=plan, claim=_claim(), lease_token=k_lease_token,
            port=port, workspace=fx.workspace, preview_bundle=bundle,
            send=send, clock=lambda: k_server_now + 1, call_key=k_call_key)
        assert result.code == media.k_err_decode_timeout
        assert adapter.calls == [] and send.calls == []
        assert len(budgets) == 3, budgets
        assert all(isinstance(n, float) for n in budgets), budgets
        assert budgets[0] > budgets[1] > budgets[2], budgets
        assert budgets[0] <= task_run.k_sync_materialize_budget_seconds + 0.1
    finally:
        shutil.rmtree(fx.root, ignore_errors=True)
