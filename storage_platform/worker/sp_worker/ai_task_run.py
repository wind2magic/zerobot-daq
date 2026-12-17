"""单个 AI 任务的离线一次性执行库（无服务启动/CLI/HTTP claim 解析）。

本模块把已经完成的平台事实与本地离线步骤串成**一次**有界执行：

1. 调用方给出 `ai_task_plan.ExecutionPlan`、一个已经由平台端口领取并通过认证
   的 `ai_worker_port.ClaimGrant`、以及单独保存的 64 位小写十六进制明文 lease
   token。本模块只校验同一 project/task、`attempt==1`、非 replay、token 摘要等于
   `claim.lease_digest`、以及注入时钟下 lease 仍新鲜；不自行 claim、不轮询、不做
   后台调度，也不把 lease/token 放进结果或异常文本。
2. 预览文件由调用方注入的**窄** downloader 提供。downloader 只收到 task id、
   lease token、`plan.preview_index` 与 `plan.camera` 的 Blob ID/SHA；不会收到
   QC annotation、相机路径、绝对路径或工作目录之外的任何值。它在一个显式传入、
   当前用户拥有且仅 owner 可访问的 workspace 中落盘，并返回两个已暂存文件元数据。
3. 本模块从已验证的 `previews/index.json` 安全解析出**唯一**目标相机的相对路径，
   只把索引与目标相机两个条目交给现有 `ai_preview_bundle.load_preview_bundle`。
   之后用同一条目构造 `ai_window_media.MaterializeRequest`，其中源版本必须使用
   `plan.preview_source_version`（预览生成时的源版本），而不是承载标注的
   `plan.source.version`。
4. 物料化在父进程硬截止控制的子进程中执行（解码卡死可被终止/回收），结果经
   `ai_media_ipc` 的 JSON 数据-only 文档回到父进程；随后
   `ai_task_window.build_task_window` -> 一次
   `ai_worker_port.execute_prepared_window_with_receipt`。没有重试、协议回退、
   二次 begin/send、自动审批或额外提交；失败（包括网络不确定）立即返回有限
   typed 结果。调用方必须显式传入精确的 sender；本模块不构造 transport。

为减少重复哈希/解析，首选的入口是 `run_task_once(..., preview_bundle=...)`：
调用方已经用 `load_preview_bundle` 验证过 bundle，本模块只做不可变 pin 复核、
物料化与执行。`stage_preview_bundle` 是窄 downloader 适配器；它必须自行读一次
已校验索引来解析相机路径，因此随后仍由 `load_preview_bundle` 权威复核。

所有公开错误都只携带稳定机器 code；不记录、不返回 token、lease、原始异常、响应
正文或 provider 凭据。C++ claim descriptor / read gate 尚未就绪，本模块不是可运行
的认证后端。
"""

from __future__ import annotations

import hashlib
import json
import math
import os
import re
import secrets
import stat
import subprocess
import sys
import time
from collections.abc import Callable, Mapping, Sequence
from dataclasses import dataclass, field, replace
from pathlib import Path
from typing import Any, Dict, List, Optional, Protocol

from . import ai_chat_completions_protocol as chat_protocol
from . import ai_media_ipc as media_ipc
from . import ai_preview_bundle as preview_bundle_lib
from . import ai_prompts as prompts
from . import ai_responses_protocol as protocol
from . import ai_task_plan as task_plan
from . import ai_task_window as task_window
from . import ai_window_executor as executor
from . import ai_window_media as media
from . import ai_worker_port as worker_port
from .sandbox import _kill_process_group, _reap, cleaned_child_env

# 试点硬边界：只允许 Episode 起点 0–5 秒内的单窗口。
# 该常量保持不变；标注整集分支使用下方独立的 60 秒上限。
k_pilot_window_start_us = 0
k_pilot_window_end_us = 5_000_000
# 标注整集分支：允许覆盖已授权的完整 Episode，但绝不超过 60 秒。
# QC 短窗仍严格使用 5 秒试点边界，QC 扩展仍使用 20 秒边界。
k_annotation_max_window_us = 60_000_000
# 正式 CV36 整集 QC：显式扩展路径，窗口必须从 0 开始且不超过 20 秒。
k_extended_window_end_us = 20_000_000
# 三路同步整集 QC（claim v3）：[0,duration) <=20s，包含所有冻结 segment，
# 最多 20 个三连组 / 60 张图；逐目标与跨相机容差均 <=50ms。
k_sync_max_triplets = 20
k_sync_tolerance_us = 50_000
k_sync_max_episode_us = 20_000_000
k_sync_max_output_tokens = 4096
# 扩展窗口沿用 0.5s 采样；16s 窗口产生 32 帧，远低于 64 帧存储护栏。
k_extended_max_output_frames = 40
k_store_frame_guard = 64
# 标注整集最多采样 64 帧；500ms 栅格会超限时按确定步长增大采样周期。
# 短窗 QC 仍沿用 k_max_output_frames=10，QC 整集仍沿用 40。
k_annotation_max_output_frames = 64
# 正式整集 QC 的名义相机尾部容差：只允许小于等于 50ms 且不超过一个
# 观测帧间隔的极小 metadata 尾部，且任何 segment 都不得触碰该尾部。
k_camera_tail_max_us = 50_000
# 标注整集的未采样尾部上限：取 50ms 与一个观测帧间隔的较小值。
k_annotation_tail_max_us = 50_000

# 与已成功实际试跑对齐：10 帧、480 长边、高质量 JPEG。
# 窗口 [0,5s) 为 end-exclusive，5s 边界帧不会进入采样。
k_sample_period_us = 500_000
k_max_image_edge = 480
k_jpeg_quality = 84
k_decode_timeout_ms = 30_000
# 预览解码在独立子进程中执行：`cv2.VideoCapture.read()` 是不可中断的同步调用，
# 同进程的协作式截止检查救不了卡在读取里的 Worker。父进程按“解码截止 + 启动宽限”
# 终止整个子进程组并回收；子进程只做本地解码/编码，不拿凭据也不联网。
k_media_process_grace_seconds = 5.0
k_media_process_poll_seconds = 0.05
k_max_media_result_bytes = 16 * 1024 * 1024
# 三路质量回退阶梯的总预算：所有“缩图/降质”尝试共享一个单调截止，任何一次重试
# 都不能重新获得完整解码时间。等于单次尝试的原硬截止（解码 + 进程宽限）。
k_sync_materialize_budget_seconds = (
    k_decode_timeout_ms / 1000.0 + k_media_process_grace_seconds)
k_err_media_process = "ai_task_run_media_process_failed"
k_max_output_frames = 10
# 短窗 QC 仍沿用 10 帧；标注整集使用 k_annotation_max_output_frames=64。
# 2 MiB 请求硬上限；由 executor 的 shared prepared builder 与 profile 同时执行。
k_max_request_bytes = 2 * 1024 * 1024

# 生产冻结：与部署中的具名 R4 Chat profile 一致。标注整集允许最多 4096
# 输出 token；QC v2 允许同一冻结模型下的最多 4096 输出 token，但只复核窗口内
# 至多 3 个完整既有 segment。QC 短窗的 5 秒边界保持不变。
k_production_model = "deepseek-v4.1-flash"
k_production_annotation_max_output_tokens = 4096
k_production_qc_max_output_tokens = 4096
k_production_qc_max_segments = 3

# 稳定错误码；不携带输入值。
k_err_invalid_input = "ai_task_run_invalid_input"
k_err_plan = "ai_task_run_plan_invalid"
k_err_scope_mismatch = "ai_task_run_scope_mismatch"
k_err_claim = "ai_task_run_claim_invalid"
k_err_lease = "ai_task_run_lease_invalid"
k_err_lease_expired = "ai_task_run_lease_expired"
k_err_window = "ai_task_run_window_invalid"
k_err_workspace = "ai_task_run_workspace_invalid"
k_err_preview = "ai_task_run_preview_invalid"
k_err_download = "ai_task_run_download_invalid"
k_err_camera_tail = "ai_task_run_camera_tail_invalid"
k_err_capacity = "ai_task_run_capacity_exceeded"
k_err_sync_plan = "ai_task_run_sync_plan_invalid"
k_err_sync_media = "ai_task_run_sync_media_invalid"
k_err_sync_capacity = "ai_task_run_sync_capacity_exceeded"
k_err_internal = "ai_task_run_internal"

_k_re_id = re.compile(r"[0-9a-f]{32}")
_k_re_digest = re.compile(r"[0-9a-f]{64}")
_k_re_blob = re.compile(r"(?:[0-9a-f]{32}|[0-9a-f]{64})")
_k_re_episode = re.compile(r"(?:0|[1-9][0-9]*)")
_k_max_safe_integer = 9_007_199_254_740_991
_k_index_source_keys = frozenset({"package_id", "version", "raw_digest"})


class AiTaskRunError(Exception):
    """typed、静态文案错误；不携带 token/lease/路径/摘要/正文。"""

    def __init__(self, code: str) -> None:
        super().__init__(code)
        self.code = code


def _fail(code: str) -> None:
    raise AiTaskRunError(code)


def _is_int(value: Any) -> bool:
    return isinstance(value, int) and not isinstance(value, bool)


def _is_safe_int(value: Any) -> bool:
    return _is_int(value) and 0 <= value <= _k_max_safe_integer


def _is_positive_int(value: Any) -> bool:
    return _is_int(value) and value > 0


def _is_id(value: Any) -> bool:
    return isinstance(value, str) and _k_re_id.fullmatch(value) is not None


def _is_digest(value: Any) -> bool:
    return isinstance(value, str) and _k_re_digest.fullmatch(value) is not None


def _is_blob_id(value: Any) -> bool:
    return isinstance(value, str) and _k_re_blob.fullmatch(value) is not None


def _is_episode_id(value: Any) -> bool:
    return (isinstance(value, str)
            and _k_re_episode.fullmatch(value) is not None)


def _is_identity_text(value: Any, n_max: int = 128) -> bool:
    """有限可见 ASCII 身份；拒绝路径/URL/查询字符与父目录片段。"""
    return (isinstance(value, str) and 1 <= len(value) <= n_max
            and all(0x20 <= ord(ch) <= 0x7E for ch in value)
            and not any(ch in value for ch in ("/", "\\", ":", "?", "#"))
            and ".." not in value and "://" not in value)


def _is_safe_relative_path(value: Any, n_max: int = 512) -> bool:
    """可打印 ASCII 相对 POSIX 路径；无绝对前缀、空段或父目录段。"""
    if not isinstance(value, str) or not 1 <= len(value) <= n_max:
        return False
    if any(not 0x20 <= ord(ch) <= 0x7E for ch in value):
        return False
    if value.startswith(("/", "\\")) or "\\" in value or "://" in value:
        return False
    return all(part not in ("", ".", "..") for part in value.split("/"))


def _failure_outcome(code: str, *, possibly_sent: bool = False,
                     request_digest: Optional[str] = None
                     ) -> executor.WindowExecutionOutcome:
    return executor.WindowExecutionOutcome(
        success=False,
        code=code,
        possibly_sent=possibly_sent,
        request_digest=request_digest,
    )


def _is_extended_qc_plan(plan: task_plan.ExecutionPlan) -> bool:
    """True for the explicit whole-episode QC shape (longer or >3 segments)."""
    return (plan.task_kind == task_plan.k_task_qc and
            (plan.end_us - plan.start_us > k_pilot_window_end_us or
             len(plan.qc_segments) > k_production_qc_max_segments))


@dataclass(frozen=True)
class TaskRunResult:
    """一次任务执行的有限结果；只组合现有的安全 outcome/receipt。"""

    outcome: executor.WindowExecutionOutcome
    receipt: Optional[worker_port.ResultReceipt]
    frame_count: Optional[int] = None
    # Set only when the exact sender was invoked (executor invokes it only after
    # a verified begin grant) and returned bytes that the decoder could see.
    provider_call_issued: bool = False
    provider_response_received: bool = False
    # Evidence id -> source_time_us only; no JPEG/path/locator content.
    evidence_times_us: Optional[Dict[str, int]] = None

    @property
    def success(self) -> bool:
        return self.outcome.success

    @property
    def code(self) -> Optional[str]:
        return self.outcome.code


@dataclass(frozen=True)
class PreviewDownloadRequest:
    """窄 downloader 的全部输入；不含 QC annotation、路径或工作目录。"""

    task_id: str
    lease_token: str = field(repr=False)
    preview_index: task_plan.PinnedPreviewIndex
    camera: task_plan.PinnedCamera


@dataclass(frozen=True)
class StagedPreviewBlob:
    """downloader 落盘后的单个文件元数据；local_path 必须是工作区内相对路径。"""

    blob_id: str
    local_path: str
    sha256: str
    size_bytes: int


@dataclass(frozen=True)
class StagedPreviewFiles:
    """downloader 恰好暂存的索引与目标相机两个文件。"""

    index: StagedPreviewBlob
    camera: StagedPreviewBlob


class PreviewDownloader(Protocol):
    """注入式窄 downloader：只按 Blob ID/SHA 下载并落盘到显式 workspace。"""

    def __call__(self, workspace: Path,
                 request: PreviewDownloadRequest) -> StagedPreviewFiles:
        ...


@dataclass(frozen=True)
class SyncPreviewDownloadRequest:
    """三路同步整集 QC 的窄 downloader 输入：索引 + 恰好三个授权相机。"""

    task_id: str
    lease_token: str = field(repr=False)
    preview_index: task_plan.PinnedPreviewIndex
    cameras: tuple[task_plan.PinnedCamera, ...]


@dataclass(frozen=True)
class StagedSyncPreviewFiles:
    """downloader 恰好暂存索引与三个授权相机文件（顺序与授权一致）。"""

    index: StagedPreviewBlob
    cameras: tuple[StagedPreviewBlob, ...]


class SyncPreviewDownloader(Protocol):
    """注入式窄 downloader：只下载索引与三个冻结相机 Blob。"""

    def __call__(self, workspace: Path,
                 request: SyncPreviewDownloadRequest
                 ) -> StagedSyncPreviewFiles:
        ...


@dataclass(frozen=True)
class SyncPreviewBundle:
    """同步三路暂存并校验后的索引/相机条目与 Episode 实际时长。"""

    index_entry: preview_bundle_lib.PinnedManifestEntry
    camera_entries: tuple[preview_bundle_lib.PinnedManifestEntry, ...]
    episode_index: int
    episode_duration_us: int


def _validate_workspace(workspace: Any) -> Path:
    """要求显式 workspace 是当前用户拥有的 owner-only 真实目录。"""
    if not isinstance(workspace, Path) or workspace.is_symlink():
        _fail(k_err_workspace)
    try:
        path_root = workspace.resolve(strict=True)
        st = path_root.stat()
    except (OSError, RuntimeError):
        _fail(k_err_workspace)
    if not stat.S_ISDIR(st.st_mode) or st.st_uid != os.geteuid():
        _fail(k_err_workspace)
    if st.st_mode & 0o077:
        _fail(k_err_workspace)
    return path_root


def _validate_plan(plan: Any, *, production: bool = False) -> task_plan.ExecutionPlan:
    """复核冻结计划的最小不变量；不接受伪造/越界计划。"""
    if not isinstance(plan, task_plan.ExecutionPlan):
        _fail(k_err_plan)
    if plan.cameras:
        # v3 三路同步计划绝不能落入旧单路路径；必须走 run_sync_task_once。
        _fail(k_err_plan)
    if not _is_id(plan.task_id) or not _is_id(plan.window_id):
        _fail(k_err_plan)
    if not isinstance(plan.task_kind, str) or \
            plan.task_kind not in task_plan.k_supported_task_kinds:
        _fail(k_err_plan)
    if not isinstance(plan.qc_segments, tuple):
        _fail(k_err_plan)
    if not _is_episode_id(plan.episode_id) or \
            int(plan.episode_id) > _k_max_safe_integer:
        _fail(k_err_plan)
    if not _is_safe_int(plan.start_us) or not _is_safe_int(plan.end_us) or \
            not plan.start_us < plan.end_us:
        _fail(k_err_window)
    n_duration_us = plan.end_us - plan.start_us
    b_extended = production and _is_extended_qc_plan(plan)
    if plan.task_kind == task_plan.k_task_annotation:
        # 标注整集分支：授权窗口可覆盖完整 Episode，但绝不超过 60 秒。
        # 试点 5 秒常量与 QC 两条门禁都保持不变。
        if n_duration_us > k_annotation_max_window_us:
            _fail(k_err_window)
    elif b_extended:
        # 正式整集 QC：必须从 Episode 起点 0 开始，且不超过 20 秒。
        if plan.start_us != 0 or n_duration_us > k_extended_window_end_us:
            _fail(k_err_window)
    elif n_duration_us > k_pilot_window_end_us or \
            (not production and plan.end_us > k_pilot_window_end_us):
        _fail(k_err_window)
    if not isinstance(plan.source, task_plan.PinnedSource) or \
            not _is_identity_text(plan.source.package_id) or \
            not _is_positive_int(plan.source.version) or \
            not _is_digest(plan.source.manifest_digest):
        _fail(k_err_plan)
    if not isinstance(plan.preview, task_plan.PinnedPreview) or \
            not _is_identity_text(plan.preview.package_id) or \
            not _is_positive_int(plan.preview.version) or \
            not _is_digest(plan.preview.manifest_digest):
        _fail(k_err_plan)
    if not _is_positive_int(plan.preview_source_version):
        _fail(k_err_plan)
    if not isinstance(plan.preview_index, task_plan.PinnedPreviewIndex) or \
            not _is_blob_id(plan.preview_index.blob_id) or \
            not _is_digest(plan.preview_index.sha256):
        _fail(k_err_plan)
    if not isinstance(plan.camera, task_plan.PinnedCamera) or \
            not _is_identity_text(plan.camera.camera_key, 64) or \
            not _is_blob_id(plan.camera.preview_blob_id) or \
            not _is_digest(plan.camera.preview_sha256):
        _fail(k_err_plan)
    if not _is_digest(plan.workspace_raw_digest):
        _fail(k_err_plan)
    if not isinstance(plan.model_profile, task_plan.ModelProfile):
        _fail(k_err_plan)
    profile = _profile(plan)
    if production:
        # 只接受部署中冻结的具名 R4 Chat profile；不做协议/模式回退。
        if profile.protocol != executor.k_protocol_chat_completions or \
                profile.base_url != protocol.k_approved_r4codes_base_url or \
                profile.output_mode != "prompt_json" or \
                profile.chat_token_field != "max_tokens" or \
                profile.model != k_production_model or \
                profile.expected_response_model != k_production_model:
            _fail(k_err_plan)
        if plan.task_kind == task_plan.k_task_annotation:
            if profile.max_output_tokens > \
                    k_production_annotation_max_output_tokens:
                _fail(k_err_plan)
        elif plan.task_kind == task_plan.k_task_qc:
            # 短窗仍最多 3 段；整集使用公共任务协议有界容量，绝不截取标注。
            if profile.max_output_tokens > k_production_qc_max_output_tokens:
                _fail(k_err_plan)
            n_max_segments = task_plan.k_max_qc_segments if b_extended \
                else k_production_qc_max_segments
            if not 1 <= len(plan.qc_segments) <= n_max_segments:
                _fail(k_err_plan)
        else:
            _fail(k_err_plan)
    return plan


def validate_production_plan(plan: task_plan.ExecutionPlan) -> None:
    """Enforce the first-release bounds before downloading the claimed inputs."""
    _validate_plan(plan, production=True)


def _validate_sync_plan(plan: Any, *,
                        production: bool = False) -> task_plan.ExecutionPlan:
    """复核 claim v3 三路同步整集 QC 的冻结边界；失败在下载前关闭。"""
    if not isinstance(plan, task_plan.ExecutionPlan):
        _fail(k_err_sync_plan)
    if not plan.is_sync or plan.task_kind != task_plan.k_task_qc:
        _fail(k_err_sync_plan)
    if isinstance(plan.cameras, (str, bytes)) or \
            not isinstance(plan.cameras, tuple) or len(plan.cameras) != 3:
        _fail(k_err_sync_plan)
    set_keys = set()
    for camera in plan.cameras:
        if not isinstance(camera, task_plan.PinnedCamera) or \
                not _is_identity_text(camera.camera_key, 64) or \
                not _is_blob_id(camera.preview_blob_id) or \
                not _is_digest(camera.preview_sha256):
            _fail(k_err_sync_plan)
        if camera.camera_key in set_keys:
            _fail(k_err_sync_plan)
        set_keys.add(camera.camera_key)
    if not _is_id(plan.task_id) or not _is_id(plan.window_id) or \
            not _is_episode_id(plan.episode_id):
        _fail(k_err_sync_plan)
    if not _is_safe_int(plan.start_us) or not _is_safe_int(plan.end_us) or \
            plan.start_us != 0 or plan.start_us >= plan.end_us or \
            plan.end_us - plan.start_us > k_sync_max_episode_us:
        _fail(k_err_sync_plan)
    if not isinstance(plan.qc_segments, tuple) or \
            not 1 <= len(plan.qc_segments) <= task_plan.k_max_qc_segments:
        _fail(k_err_sync_plan)
    if plan.qc_annotation is None:
        _fail(k_err_sync_plan)
    if not isinstance(plan.source, task_plan.PinnedSource) or \
            not _is_identity_text(plan.source.package_id) or \
            not _is_positive_int(plan.source.version) or \
            not _is_digest(plan.source.manifest_digest):
        _fail(k_err_sync_plan)
    if not isinstance(plan.preview, task_plan.PinnedPreview) or \
            not _is_identity_text(plan.preview.package_id) or \
            not _is_positive_int(plan.preview.version) or \
            not _is_digest(plan.preview.manifest_digest):
        _fail(k_err_sync_plan)
    if not _is_positive_int(plan.preview_source_version):
        _fail(k_err_sync_plan)
    if not isinstance(plan.preview_index, task_plan.PinnedPreviewIndex) or \
            not _is_blob_id(plan.preview_index.blob_id) or \
            not _is_digest(plan.preview_index.sha256):
        _fail(k_err_sync_plan)
    if not _is_digest(plan.workspace_raw_digest) or \
            not isinstance(plan.model_profile, task_plan.ModelProfile):
        _fail(k_err_sync_plan)
    profile = _profile(plan)
    if production:
        if profile.protocol != executor.k_protocol_chat_completions or \
                profile.base_url != protocol.k_approved_r4codes_base_url or \
                profile.output_mode != "prompt_json" or \
                profile.chat_token_field != "max_tokens" or \
                profile.model != k_production_model or \
                profile.expected_response_model != k_production_model:
            _fail(k_err_sync_plan)
    if profile.max_output_tokens > k_sync_max_output_tokens:
        _fail(k_err_sync_plan)
    return plan


def validate_production_sync_plan(plan: task_plan.ExecutionPlan) -> None:
    """Enforce the v3 three-camera whole-episode bounds before downloading."""
    _validate_sync_plan(plan, production=True)


def _profile(plan: task_plan.ExecutionPlan) -> executor.FrozenPromptProfile:
    """把冻结 ModelProfile 映射为 executor profile；协议/模式只显式选择。"""
    mp = plan.model_profile
    if not isinstance(mp, task_plan.ModelProfile):
        _fail(k_err_plan)
    str_protocol = executor.normalize_protocol(mp.protocol)
    if str_protocol is None:
        _fail(k_err_plan)
    try:
        endpoint = protocol.resolve_approved_endpoint(mp.base_url)
    except protocol.ResponsesProtocolError:
        _fail(k_err_plan)
    if not isinstance(mp.model, str) or \
            not isinstance(mp.expected_response_model, str):
        _fail(k_err_plan)
    if not _is_safe_int(mp.max_output_tokens) or \
            not 1 <= mp.max_output_tokens <= protocol.k_max_output_tokens:
        _fail(k_err_plan)
    if mp.temperature is not None and (
            isinstance(mp.temperature, bool) or
            not isinstance(mp.temperature, (int, float)) or
            not math.isfinite(float(mp.temperature)) or
            not 0 <= float(mp.temperature) <= 2):
        _fail(k_err_plan)
    if not isinstance(mp.chat_token_field, str) or \
            mp.chat_token_field not in chat_protocol.k_supported_token_fields:
        _fail(k_err_plan)
    opt_reasoning_effort = getattr(mp, "reasoning_effort", None)
    if opt_reasoning_effort is not None and \
            opt_reasoning_effort not in protocol.k_reasoning_efforts:
        _fail(k_err_plan)
    profile = executor.FrozenPromptProfile(
        model=mp.model,
        expected_response_model=mp.expected_response_model,
        max_output_tokens=mp.max_output_tokens,
        temperature=mp.temperature,
        base_url=endpoint.base_url,
        protocol=str_protocol,
        output_mode=mp.output_mode,
        chat_token_field=mp.chat_token_field,
        reasoning_effort=opt_reasoning_effort,
        max_payload_bytes=k_max_request_bytes,
    )
    if executor.normalize_output_mode(profile, str_protocol) is None:
        _fail(k_err_plan)
    return profile


def _validate_claim(plan: task_plan.ExecutionPlan,
                    claim: Any, lease_token: Any,
                    port: Any, clock: Any) -> int:
    """校验同一 project/task、attempt==1、非 replay、token 摘要与 lease 新鲜。"""
    if not isinstance(port, worker_port.AiWorkerPort):
        _fail(k_err_invalid_input)
    if not isinstance(claim, worker_port.ClaimGrant):
        _fail(k_err_claim)
    scope = port.m_scope
    if not isinstance(scope, worker_port.ProgramSessionScope):
        _fail(k_err_invalid_input)
    if claim.project_id != scope.project_id:
        _fail(k_err_scope_mismatch)
    if claim.task_id != plan.task_id:
        _fail(k_err_scope_mismatch)
    if not _is_int(claim.attempt) or claim.attempt != 1 or \
            claim.replayed is not False:
        _fail(k_err_claim)
    if not _is_id(claim.task_id) or not _is_digest(claim.lease_digest):
        _fail(k_err_claim)
    if not _is_safe_int(claim.server_now_ms) or claim.server_now_ms <= 0 or \
            not _is_safe_int(claim.lease_expires_ms) or \
            claim.lease_expires_ms <= claim.server_now_ms or \
            claim.lease_expires_ms - claim.server_now_ms > \
            worker_port.k_max_lease_ms or \
            not _is_safe_int(claim.revision):
        _fail(k_err_claim)
    if not isinstance(lease_token, str) or \
            _k_re_digest.fullmatch(lease_token) is None:
        _fail(k_err_lease)
    if hashlib.sha256(lease_token.encode("ascii")).hexdigest() != \
            claim.lease_digest:
        _fail(k_err_lease)
    try:
        now_ms = clock()
    except Exception:
        _fail(k_err_lease)
    if not _is_safe_int(now_ms) or now_ms <= 0:
        _fail(k_err_lease)
    if now_ms < claim.server_now_ms or now_ms >= claim.lease_expires_ms:
        _fail(k_err_lease_expired)
    return now_ms


def _validate_preview_bundle(plan: task_plan.ExecutionPlan,
                             bundle: Any) -> preview_bundle_lib.PreviewBundle:
    """复核调用方已验证 bundle 的不可变 pin；不重复哈希/解析。"""
    if not isinstance(bundle, preview_bundle_lib.PreviewBundle):
        _fail(k_err_preview)
    if bundle.plan is not plan:
        _fail(k_err_preview)
    if not isinstance(bundle.preview_manifest,
                      preview_bundle_lib.PinnedPreviewManifest):
        _fail(k_err_preview)
    if bundle.preview_manifest.package_id != plan.preview.package_id or \
            bundle.preview_manifest.version != plan.preview.version or \
            bundle.preview_manifest.manifest_digest != \
            plan.preview.manifest_digest:
        _fail(k_err_preview)
    if not isinstance(bundle.index_entry,
                      preview_bundle_lib.PinnedManifestEntry) or \
            not isinstance(bundle.camera_entry,
                          preview_bundle_lib.PinnedManifestEntry):
        _fail(k_err_preview)
    if bundle.index_entry.path != preview_bundle_lib.k_preview_index_path or \
            bundle.index_entry.blob_id != plan.preview_index.blob_id or \
            bundle.index_entry.sha256 != plan.preview_index.sha256:
        _fail(k_err_preview)
    if not _is_safe_relative_path(bundle.camera_path) or \
            bundle.camera_path == preview_bundle_lib.k_preview_index_path or \
            bundle.camera_entry.path != bundle.camera_path or \
            bundle.camera_entry.blob_id != plan.camera.preview_blob_id or \
            bundle.camera_entry.sha256 != plan.camera.preview_sha256:
        _fail(k_err_preview)
    if not _is_safe_int(bundle.index_entry.size_bytes) or \
            not _is_safe_int(bundle.camera_entry.size_bytes):
        _fail(k_err_preview)
    if bundle.episode_index != int(plan.episode_id) or \
            not _is_safe_int(bundle.episode_duration_us) or \
            bundle.episode_duration_us < plan.end_us:
        _fail(k_err_preview)
    if _is_extended_qc_plan(plan) and \
            bundle.episode_duration_us != plan.end_us:
        # 整集 QC 必须逐字覆盖后端确认的完整 Episode，不能多也不能少。
        _fail(k_err_preview)
    return bundle


def _resolve_staged_file(workspace: Path,
                         staged: StagedPreviewBlob) -> Path:
    """把 staged 相对路径安全解析到 workspace 内；拒绝逃逸/符号链接。"""
    if not isinstance(staged, StagedPreviewBlob) or \
            not _is_blob_id(staged.blob_id) or \
            not _is_digest(staged.sha256) or \
            not _is_safe_int(staged.size_bytes):
        _fail(k_err_download)
    if not _is_safe_relative_path(staged.local_path):
        _fail(k_err_download)
    path_file = workspace / staged.local_path
    if path_file.is_symlink():
        _fail(k_err_download)
    try:
        path_resolved = path_file.resolve(strict=True)
        path_resolved.relative_to(workspace)
        st = path_resolved.stat()
    except (OSError, RuntimeError, ValueError):
        _fail(k_err_download)
    if not stat.S_ISREG(st.st_mode):
        _fail(k_err_download)
    if st.st_size != staged.size_bytes:
        _fail(k_err_download)
    h_digest = hashlib.sha256()
    try:
        with path_resolved.open("rb") as file_in:
            for chunk in iter(lambda: file_in.read(1024 * 1024), b""):
                h_digest.update(chunk)
    except OSError:
        _fail(k_err_download)
    if h_digest.hexdigest() != staged.sha256:
        _fail(k_err_download)
    return path_resolved


def _no_duplicate_keys(pairs: Sequence[tuple[str, Any]]) -> Dict[str, Any]:
    js_out: Dict[str, Any] = {}
    for str_key, value in pairs:
        if str_key in js_out:
            raise ValueError("duplicate key")
        js_out[str_key] = value
    return js_out


def _episode_from_index(index_bytes: bytes,
                        plan: task_plan.ExecutionPlan) -> Mapping:
    """严格解析已校验索引中的唯一目标 Episode；不暴露其它条目。"""
    if len(index_bytes) > preview_bundle_lib.k_max_index_bytes:
        _fail(k_err_preview)
    try:
        js_index = json.loads(index_bytes.decode("utf-8"),
                              object_pairs_hook=_no_duplicate_keys)
    except (UnicodeDecodeError, ValueError, RecursionError):
        _fail(k_err_preview)
    if not isinstance(js_index, dict) or \
            js_index.get("schema_version") != preview_bundle_lib.k_index_schema_version:
        _fail(k_err_preview)
    js_source = js_index.get("source")
    if not isinstance(js_source, dict) or \
            set(js_source.keys()) != _k_index_source_keys or \
            js_source.get("package_id") != plan.source.package_id or \
            js_source.get("version") != plan.preview_source_version or \
            js_source.get("raw_digest") != plan.workspace_raw_digest:
        _fail(k_err_preview)
    v_episodes = js_index.get("episodes")
    if not isinstance(v_episodes, list):
        _fail(k_err_preview)
    n_episode = int(plan.episode_id)
    v_matched = [
        item for item in v_episodes
        if isinstance(item, dict) and
        _is_int(item.get("episode_index")) and
        item.get("episode_index") == n_episode
    ]
    if len(v_matched) != 1:
        _fail(k_err_preview)
    js_episode = v_matched[0]
    if not _is_safe_int(js_episode.get("duration_us")) or \
            js_episode["duration_us"] < plan.end_us:
        _fail(k_err_preview)
    return js_episode


def _resolve_camera_relative_path(index_bytes: bytes,
                                  plan: task_plan.ExecutionPlan) -> str:
    """从已校验索引中只解析唯一目标相机路径；其它条目不暴露。"""
    js_episode = _episode_from_index(index_bytes, plan)
    js_cameras = js_episode.get("cameras")
    if not isinstance(js_cameras, Mapping):
        _fail(k_err_preview)
    str_camera_path = js_cameras.get(plan.camera.camera_key)
    if not _is_safe_relative_path(str_camera_path) or \
            str_camera_path == preview_bundle_lib.k_preview_index_path:
        _fail(k_err_preview)
    return str_camera_path


def _camera_duration_us(index_bytes: bytes,
                        plan: task_plan.ExecutionPlan) -> Optional[int]:
    """读取索引中目标相机的名义时长；缺省时返回 None。"""
    js_episode = _episode_from_index(index_bytes, plan)
    js_durations = js_episode.get("camera_durations_us")
    if not isinstance(js_durations, Mapping) or \
            plan.camera.camera_key not in js_durations:
        return None
    n_duration_us = js_durations.get(plan.camera.camera_key)
    if not _is_safe_int(n_duration_us) or n_duration_us <= 0:
        _fail(k_err_preview)
    return n_duration_us


def _last_frame_interval_us(index_bytes: bytes,
                            plan: task_plan.ExecutionPlan) -> int:
    """读取索引中最后一个观测帧间隔；缺失/非法时返回 0（由物料化 fail closed）。"""
    js_episode = _episode_from_index(index_bytes, plan)
    v_times = js_episode.get("frame_timestamps_us")
    if not isinstance(v_times, list) or len(v_times) < 2:
        return 0
    n_prev = v_times[-2]
    n_last = v_times[-1]
    if not _is_safe_int(n_prev) or not _is_safe_int(n_last) or \
            n_last <= n_prev:
        return 0
    return n_last - n_prev


def _annotation_camera_tail_budget_us(
    plan: task_plan.ExecutionPlan,
    bundle: preview_bundle_lib.PreviewBundle,
) -> int:
    """标注整集允许的名义相机尾部：min(50ms, 一个观测帧间隔)，否则 0。

    只授权一个很小的、未被任何帧证据覆盖的 metadata 尾部；实际尾部是否可接受
    仍由 `ai_window_media` 用同一观测帧间隔复核，超出即 fail closed。
    """
    if plan.task_kind != task_plan.k_task_annotation:
        return 0
    n_camera_duration_us = _camera_duration_us(bundle.index_bytes, plan)
    if n_camera_duration_us is None:
        return 0
    if plan.end_us - n_camera_duration_us <= 0:
        return 0
    n_interval_us = _last_frame_interval_us(bundle.index_bytes, plan)
    if n_interval_us <= 0:
        return 0
    return min(k_annotation_tail_max_us, n_interval_us)


def _annotation_unevidenced_tail_us(
    plan: task_plan.ExecutionPlan,
    bundle: preview_bundle_lib.PreviewBundle,
) -> int:
    """标注整集在授权窗口末尾实际存在的未采样 metadata 尾部长度。"""
    if plan.task_kind != task_plan.k_task_annotation:
        return 0
    n_camera_duration_us = _camera_duration_us(bundle.index_bytes, plan)
    if n_camera_duration_us is None:
        return 0
    n_tail_us = plan.end_us - n_camera_duration_us
    return n_tail_us if n_tail_us > 0 else 0


def _annotation_sample_period_us(n_duration_us: int) -> int:
    """标注整集的确定性采样周期：500ms 超 64 帧时按需增大，保证帧数 <=64。"""
    n_period_us = k_sample_period_us
    if n_duration_us > k_annotation_max_output_frames * n_period_us:
        n_period_us = (n_duration_us + k_annotation_max_output_frames - 1) \
            // k_annotation_max_output_frames
    return max(k_sample_period_us,
               min(n_period_us, media.k_max_sample_period_us))


def _nominal_camera_tail_us(plan: task_plan.ExecutionPlan,
                            bundle: preview_bundle_lib.PreviewBundle) -> int:
    """为正式整集 QC 计算允许的名义相机尾部；越界/segment 重叠即 fail closed。"""
    if not _is_extended_qc_plan(plan):
        return 0
    n_camera_duration_us = _camera_duration_us(bundle.index_bytes, plan)
    if n_camera_duration_us is None:
        return 0
    n_tail_us = plan.end_us - n_camera_duration_us
    if n_tail_us <= 0:
        return 0
    if n_tail_us > k_camera_tail_max_us:
        _fail(k_err_camera_tail)
    for segment in plan.qc_segments:
        if segment.end_us > n_camera_duration_us:
            _fail(k_err_camera_tail)
    return n_tail_us


def stage_preview_bundle(
    *,
    plan: task_plan.ExecutionPlan,
    lease_token: str,
    workspace: Path,
    downloader: PreviewDownloader,
    production: bool = False,
) -> preview_bundle_lib.PreviewBundle:
    """用窄 downloader 暂存预览并返回经 `load_preview_bundle` 验证的 bundle。

    downloader 只收到 task id、lease token、`plan.preview_index` 和
    `plan.camera`；不收到 QC annotation、相机相对路径或任意路径。返回的
    `PinnedManifestEntry` 只包含 `previews/index.json` 与索引解析出的唯一相机。
    """
    plan = _validate_plan(plan, production=production)
    path_root = _validate_workspace(workspace)
    if not isinstance(lease_token, str) or \
            _k_re_digest.fullmatch(lease_token) is None:
        _fail(k_err_lease)
    if not callable(downloader):
        _fail(k_err_download)

    request = PreviewDownloadRequest(
        task_id=plan.task_id,
        lease_token=lease_token,
        preview_index=plan.preview_index,
        camera=plan.camera,
    )
    try:
        staged = downloader(path_root, request)
    except Exception:
        _fail(k_err_download)
    if not isinstance(staged, StagedPreviewFiles):
        _fail(k_err_download)

    path_index = _resolve_staged_file(path_root, staged.index)
    path_camera = _resolve_staged_file(path_root, staged.camera)
    if staged.index.blob_id != plan.preview_index.blob_id or \
            staged.index.sha256 != plan.preview_index.sha256:
        _fail(k_err_download)
    if staged.camera.blob_id != plan.camera.preview_blob_id or \
            staged.camera.sha256 != plan.camera.preview_sha256:
        _fail(k_err_download)
    if staged.index.local_path == staged.camera.local_path:
        _fail(k_err_download)
    try:
        index_bytes = path_index.read_bytes()
    except OSError:
        _fail(k_err_download)
    str_camera_path = _resolve_camera_relative_path(index_bytes, plan)

    entries = (
        preview_bundle_lib.PinnedManifestEntry(
            path=preview_bundle_lib.k_preview_index_path,
            local_path=staged.index.local_path,
            blob_id=staged.index.blob_id,
            sha256=staged.index.sha256,
            size_bytes=staged.index.size_bytes,
        ),
        preview_bundle_lib.PinnedManifestEntry(
            path=str_camera_path,
            local_path=staged.camera.local_path,
            blob_id=staged.camera.blob_id,
            sha256=staged.camera.sha256,
            size_bytes=staged.camera.size_bytes,
        ),
    )
    pinned_manifest = preview_bundle_lib.PinnedPreviewManifest(
        package_id=plan.preview.package_id,
        version=plan.preview.version,
        manifest_digest=plan.preview.manifest_digest,
        entries=entries,
    )
    try:
        bundle = preview_bundle_lib.load_preview_bundle(
            preview_bundle_lib.PreviewBundleRequest(
                work_root=path_root,
                preview_manifest=pinned_manifest,
                plan=plan,
            ))
    except preview_bundle_lib.AiPreviewBundleError as exc:
        raise AiTaskRunError(exc.code) from None
    if _is_extended_qc_plan(plan) and \
            bundle.episode_duration_us != plan.end_us:
        _fail(k_err_preview)
    return bundle


def stage_sync_preview_bundle(
    *,
    plan: task_plan.ExecutionPlan,
    lease_token: str,
    workspace: Path,
    downloader: SyncPreviewDownloader,
    production: bool = False,
) -> SyncPreviewBundle:
    """用窄 downloader 暂存索引 + 三个授权相机，并校验整集时长与条目摘要。"""
    plan = _validate_sync_plan(plan, production=production)
    path_root = _validate_workspace(workspace)
    if not isinstance(lease_token, str) or \
            _k_re_digest.fullmatch(lease_token) is None:
        _fail(k_err_lease)
    if not callable(downloader):
        _fail(k_err_download)
    request = SyncPreviewDownloadRequest(
        task_id=plan.task_id,
        lease_token=lease_token,
        preview_index=plan.preview_index,
        cameras=tuple(plan.cameras),
    )
    try:
        staged = downloader(path_root, request)
    except Exception:
        _fail(k_err_download)
    if not isinstance(staged, StagedSyncPreviewFiles):
        _fail(k_err_download)
    if not isinstance(staged.cameras, tuple) or len(staged.cameras) != 3:
        _fail(k_err_download)
    path_index = _resolve_staged_file(path_root, staged.index)
    if staged.index.blob_id != plan.preview_index.blob_id or \
            staged.index.sha256 != plan.preview_index.sha256:
        _fail(k_err_download)
    try:
        index_bytes = path_index.read_bytes()
    except OSError:
        _fail(k_err_download)
    js_episode = _episode_from_index(index_bytes, plan)
    if js_episode.get("duration_us") != plan.end_us:
        # 三路同步整集 QC 必须逐字覆盖完整 episode，不能截短到第一段。
        _fail(k_err_preview)
    js_cameras = js_episode.get("cameras")
    if not isinstance(js_cameras, Mapping):
        _fail(k_err_preview)
    v_camera_entries = []
    for camera, staged_camera in zip(plan.cameras, staged.cameras):
        if not isinstance(staged_camera, StagedPreviewBlob):
            _fail(k_err_download)
        _resolve_staged_file(path_root, staged_camera)
        if staged_camera.blob_id != camera.preview_blob_id or \
                staged_camera.sha256 != camera.preview_sha256:
            _fail(k_err_download)
        if staged_camera.local_path == staged.index.local_path:
            _fail(k_err_download)
        str_camera_rel = js_cameras.get(camera.camera_key)
        if not _is_safe_relative_path(str_camera_rel) or \
                str_camera_rel == preview_bundle_lib.k_preview_index_path:
            _fail(k_err_preview)
        v_camera_entries.append(preview_bundle_lib.PinnedManifestEntry(
            path=str_camera_rel,
            local_path=staged_camera.local_path,
            blob_id=staged_camera.blob_id,
            sha256=staged_camera.sha256,
            size_bytes=staged_camera.size_bytes,
        ))
    return SyncPreviewBundle(
        index_entry=preview_bundle_lib.PinnedManifestEntry(
            path=preview_bundle_lib.k_preview_index_path,
            local_path=staged.index.local_path,
            blob_id=staged.index.blob_id,
            sha256=staged.index.sha256,
            size_bytes=staged.index.size_bytes,
        ),
        camera_entries=tuple(v_camera_entries),
        episode_index=int(plan.episode_id),
        episode_duration_us=int(js_episode.get("duration_us")),
    )


def _manifest_file(entry: preview_bundle_lib.PinnedManifestEntry
                   ) -> media.ManifestFile:
    return media.ManifestFile(
        path=entry.path,
        local_path=entry.local_path,
        sha256=entry.sha256,
        size_bytes=entry.size_bytes,
    )


def _media_child_command(path_request: Path, path_result: Path) -> List[str]:
    """构造隔离解码子进程命令；测试可替换为可控命令验证硬超时。"""
    return [sys.executable, "-m", "sp_worker.ai_media_child",
            str(path_request), str(path_result)]


def _media_child_timeout_seconds(request: Any) -> float:
    """父进程硬截止：子进程自身解码截止 + 进程启动/退出宽限。"""
    return max(0.1, float(request.decode_timeout_ms) / 1000.0
               + k_media_process_grace_seconds)


def _run_isolated_media(method: str, request: Any, n_timeout_seconds: float,
                        *, opt_v_cmd: Optional[Sequence[str]] = None,
                        opt_work_dir: Optional[Path] = None) -> Any:
    """在可强制终止的子进程中执行一次预览物料化。

    Args:
        method: `single` 或 `sync`，选择 `ai_window_media` 的入口。
        request: `MaterializeRequest` 或 `SyncMaterializeRequest`。
        n_timeout_seconds: 父进程硬截止（秒）；到期先 SIGTERM 进程组，宽限后 SIGKILL。
        opt_v_cmd: 测试注入的替换命令；生产为 `ai_media_child` 模块入口。
        opt_work_dir: 请求/结果文件的落盘目录；默认取 `request.work_root`。

    Returns:
        子进程反序列化后的 `MaterializeResult` / `SyncMaterializeResult`。

    Raises:
        media.AiWindowMediaError: 父进程硬截止命中（统一映射为解码超时 code）。
        AiTaskRunError: 子进程异常退出、结果缺失/超限/类型不符，或子进程报告的稳定 code。

    Note:
        子进程只收到数据-only JSON 请求与结果路径，环境经 `cleaned_child_env` 清掉凭据；
        它不持有平台会话、不构造 sender、不联网。结果文件按 owner-only、nofollow、
        普通文件与大小上限读取，并只按 `ai_media_ipc` 的已知字段重建，不用 `pickle.load`
        在父进程执行子进程可控的重建代码。超时/失败/中断时终止整个进程组并用 `_reap`
        回收直接子进程，避免卡在 `cap.read()` 的孙进程继续占用 CPU；请求/结果及子进程
        的 `.tmp` 中间文件都在 finally 中清理。
    """
    path_work = Path(opt_work_dir if opt_work_dir is not None else request.work_root)
    str_tag = secrets.token_hex(16)
    path_request = path_work / f".ai-media-request-{str_tag}.json"
    path_result = path_work / f".ai-media-result-{str_tag}.json"
    proc: Optional[subprocess.Popen] = None
    n_pgid = 0
    try:
        try:
            media_ipc.write_document(
                str(path_request), media_ipc.encode_request(method, request))
        except (OSError, TypeError, ValueError) as exc:
            raise AiTaskRunError(k_err_media_process) from exc
        v_cmd = list(opt_v_cmd) if opt_v_cmd is not None \
            else _media_child_command(path_request, path_result)
        try:
            proc = subprocess.Popen(
                v_cmd, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL, start_new_session=True,
                env=cleaned_child_env())
        except OSError as exc:
            raise AiTaskRunError(k_err_media_process) from exc
        try:
            n_pgid = os.getpgid(proc.pid)
        except (ProcessLookupError, PermissionError):
            n_pgid = proc.pid
        tp_deadline = time.monotonic() + max(0.0, float(n_timeout_seconds))
        while proc.poll() is None:
            if time.monotonic() >= tp_deadline:
                _kill_process_group(proc, n_pgid)
                _reap(proc)
                raise media.AiWindowMediaError(
                    media.k_err_decode_timeout,
                    "isolated preview decoder exceeded the hard deadline")
            time.sleep(k_media_process_poll_seconds)
        _reap(proc)
        if proc.returncode != 0:
            raise AiTaskRunError(k_err_media_process)
        try:
            payload = media_ipc.read_document(
                str(path_result), k_max_media_result_bytes)
        except Exception as exc:  # 子进程产出的任何畸形文档都按本地预发送失败处理
            raise AiTaskRunError(k_err_media_process) from exc
        if not isinstance(payload, dict):
            raise AiTaskRunError(k_err_media_process)
        if not payload.get("ok"):
            code = payload.get("code")
            if isinstance(code, str) and code:
                raise AiTaskRunError(code)
            raise AiTaskRunError(k_err_media_process)
        try:
            return media_ipc.decode_result(payload.get("result"))
        except Exception as exc:  # 只接受已知 schema/类型；任何异常都不得当成成功
            raise AiTaskRunError(k_err_media_process) from exc
    finally:
        if proc is not None and proc.poll() is None:
            # 被中断（KeyboardInterrupt、上层异常）时也必须在离开前终止并回收子进程。
            _kill_process_group(proc, n_pgid or None)
            _reap(proc)
        for path_tmp in (path_request, path_result,
                         Path(str(path_request) + ".tmp"),
                         Path(str(path_result) + ".tmp")):
            try:
                path_tmp.unlink()
            except OSError:
                pass


def _materialize_request(plan: task_plan.ExecutionPlan,
                         bundle: preview_bundle_lib.PreviewBundle,
                         workspace: Path, *, production: bool = False,
                         sample_period_us: Optional[int] = None,
                         max_image_edge: Optional[int] = None,
                         jpeg_quality: Optional[int] = None,
                         ) -> media.MaterializeRequest:
    """构造单路物料化请求：只用索引与目标相机两条目，源版本为预览源版本。

    标注整集分支使用独立的 64 帧上限与确定性采样周期，并允许一个由
    `min(50ms, 一个观测帧间隔)` 界定的名义相机尾部；QC 两条路径保持原有规则。
    可选的采样周期/编码参数只由确定性的请求体积回退提供，绝不改变授权窗口。
    """
    b_extended = bool(production and _is_extended_qc_plan(plan))
    if plan.task_kind == task_plan.k_task_annotation:
        n_max_frames = k_annotation_max_output_frames
        n_period_us = sample_period_us if sample_period_us is not None \
            else _annotation_sample_period_us(plan.end_us - plan.start_us)
        n_allow_tail_us = _annotation_camera_tail_budget_us(plan, bundle)
    else:
        n_max_frames = k_extended_max_output_frames if b_extended \
            else k_max_output_frames
        n_period_us = sample_period_us if sample_period_us is not None \
            else k_sample_period_us
        n_allow_tail_us = _nominal_camera_tail_us(plan, bundle) \
            if b_extended else 0
    return media.MaterializeRequest(
        work_root=workspace,
        manifest_files=(_manifest_file(bundle.index_entry),
                        _manifest_file(bundle.camera_entry)),
        episode_index=bundle.episode_index,
        camera_key=plan.camera.camera_key,
        window_start_us=plan.start_us,
        window_end_us=plan.end_us,
        sample_period_us=n_period_us,
        max_image_edge=k_max_image_edge if max_image_edge is None
        else max_image_edge,
        jpeg_quality=k_jpeg_quality if jpeg_quality is None else jpeg_quality,
        task_id=plan.task_id,
        window_id=plan.window_id,
        source_package_id=plan.source.package_id,
        source_version=plan.preview_source_version,
        raw_digest=plan.workspace_raw_digest,
        max_output_frames=n_max_frames,
        allow_camera_tail_us=n_allow_tail_us,
        decode_timeout_ms=k_decode_timeout_ms,
    )


def _materialize(plan: task_plan.ExecutionPlan,
                 bundle: preview_bundle_lib.PreviewBundle,
                 workspace: Path,
                 *, production: bool = False,
                 sample_period_us: Optional[int] = None,
                 max_image_edge: Optional[int] = None,
                 jpeg_quality: Optional[int] = None) -> media.MaterializeResult:
    """同进程物料化（离线单测/诊断用）；生产入口走 `_materialize_isolated`。"""
    result = media.materialize_preview_segment(
        _materialize_request(
            plan, bundle, workspace, production=production,
            sample_period_us=sample_period_us,
            max_image_edge=max_image_edge, jpeg_quality=jpeg_quality))
    if len(result.frames) > k_store_frame_guard:
        _fail(k_err_capacity)
    return result


def _materialize_isolated(plan: task_plan.ExecutionPlan,
                          bundle: preview_bundle_lib.PreviewBundle,
                          workspace: Path, *, production: bool = False,
                          sample_period_us: Optional[int] = None,
                          max_image_edge: Optional[int] = None,
                          jpeg_quality: Optional[int] = None
                          ) -> media.MaterializeResult:
    """在受父进程硬截止控制的子进程中解码/编码单路窗口。"""
    request = _materialize_request(
        plan, bundle, workspace, production=production,
        sample_period_us=sample_period_us,
        max_image_edge=max_image_edge, jpeg_quality=jpeg_quality)
    result = _run_isolated_media(
        "single", request, _media_child_timeout_seconds(request),
        opt_work_dir=workspace)
    if not isinstance(result, media.MaterializeResult):
        _fail(k_err_media_process)
    if len(result.frames) > k_store_frame_guard:
        _fail(k_err_capacity)
    return result


def _validate_sync_preview_bundle(
    plan: task_plan.ExecutionPlan,
    bundle: Any,
) -> SyncPreviewBundle:
    if not isinstance(bundle, SyncPreviewBundle):
        _fail(k_err_preview)
    if not isinstance(bundle.index_entry,
                      preview_bundle_lib.PinnedManifestEntry):
        _fail(k_err_preview)
    if bundle.index_entry.path != preview_bundle_lib.k_preview_index_path or \
            bundle.index_entry.blob_id != plan.preview_index.blob_id or \
            bundle.index_entry.sha256 != plan.preview_index.sha256 or \
            not _is_safe_int(bundle.index_entry.size_bytes):
        _fail(k_err_preview)
    if not isinstance(bundle.camera_entries, tuple) or \
            len(bundle.camera_entries) != 3:
        _fail(k_err_preview)
    for camera, entry in zip(plan.cameras, bundle.camera_entries):
        if not isinstance(entry, preview_bundle_lib.PinnedManifestEntry) or \
                not _is_safe_relative_path(entry.path) or \
                entry.path == preview_bundle_lib.k_preview_index_path or \
                entry.blob_id != camera.preview_blob_id or \
                entry.sha256 != camera.preview_sha256 or \
                not _is_safe_int(entry.size_bytes):
            _fail(k_err_preview)
    if bundle.episode_index != int(plan.episode_id) or \
            not _is_safe_int(bundle.episode_duration_us) or \
            bundle.episode_duration_us != plan.end_us:
        _fail(k_err_preview)
    return bundle


def _sync_materialize_settings() -> tuple[tuple[int, int], ...]:
    """从质量向下的确定性编码阶梯；只缩图/降 JPEG，绝不删相机/segment/时间组。"""
    return (
        (480, 84),
        (448, 82),
        (416, 80),
        (384, 78),
        (352, 76),
        (320, 72),
        (288, 68),
        (256, 64),
        (240, 60),
        (224, 56),
        (224, 52),
        (224, 50),
    )


def _sync_materialize_request(
    plan: task_plan.ExecutionPlan,
    bundle: SyncPreviewBundle,
    workspace: Path,
    *,
    max_image_edge: int,
    jpeg_quality: int,
) -> media.SyncMaterializeRequest:
    """构造三路同步物料化请求：只用索引 + 三个授权相机条目。"""
    v_files = [_manifest_file(bundle.index_entry)]
    v_files.extend(_manifest_file(entry) for entry in bundle.camera_entries)
    return media.SyncMaterializeRequest(
        work_root=workspace,
        manifest_files=tuple(v_files),
        episode_index=bundle.episode_index,
        camera_keys=tuple(c.camera_key for c in plan.cameras),
        window_start_us=plan.start_us,
        window_end_us=plan.end_us,
        segment_spans_us=tuple(
            (segment.start_us, segment.end_us)
            for segment in plan.qc_segments),
        max_image_edge=max_image_edge,
        jpeg_quality=jpeg_quality,
        task_id=plan.task_id,
        window_id=plan.window_id,
        source_package_id=plan.source.package_id,
        source_version=plan.preview_source_version,
        raw_digest=plan.workspace_raw_digest,
        max_triplets=k_sync_max_triplets,
        pts_tolerance_us=k_sync_tolerance_us,
        skew_tolerance_us=k_sync_tolerance_us,
        decode_timeout_ms=k_decode_timeout_ms,
    )


def _materialize_sync(
    plan: task_plan.ExecutionPlan,
    bundle: SyncPreviewBundle,
    workspace: Path,
    *,
    max_image_edge: int,
    jpeg_quality: int,
) -> media.SyncMaterializeResult:
    """同进程同步物料化（离线单测/诊断用）；生产入口走隔离版本。"""
    result = media.materialize_sync_preview_segments(
        _sync_materialize_request(
            plan, bundle, workspace,
            max_image_edge=max_image_edge, jpeg_quality=jpeg_quality))
    if len(result.frames) > k_sync_max_triplets * 3:
        _fail(k_err_sync_capacity)
    return result


def _materialize_sync_isolated(
    plan: task_plan.ExecutionPlan,
    bundle: SyncPreviewBundle,
    workspace: Path,
    *,
    max_image_edge: int,
    jpeg_quality: int,
    n_budget_seconds: Optional[float] = None,
) -> media.SyncMaterializeResult:
    """在受父进程硬截止控制的子进程中解码/编码三路同步窗口。

    Args:
        n_budget_seconds: 整个三路质量回退阶梯共享的剩余预算（秒）。给出时，本次
            尝试的子进程内部截止与父进程硬截止都不得超过该值；耗尽由调用方在
            进入下一次尝试前失败关闭，而不是每次重试重新获得完整预算。
    """
    request = _sync_materialize_request(
        plan, bundle, workspace,
        max_image_edge=max_image_edge, jpeg_quality=jpeg_quality)
    n_hard_timeout = _media_child_timeout_seconds(request)
    if n_budget_seconds is not None:
        n_budget = max(0.0, float(n_budget_seconds))
        n_hard_timeout = min(n_hard_timeout, n_budget)
        request = replace(
            request,
            decode_timeout_ms=max(1, min(int(request.decode_timeout_ms),
                                         int(n_budget * 1000.0))))
    result = _run_isolated_media(
        "sync", request, n_hard_timeout,
        opt_work_dir=workspace)
    if not isinstance(result, media.SyncMaterializeResult):
        _fail(k_err_media_process)
    if len(result.frames) > k_sync_max_triplets * 3:
        _fail(k_err_sync_capacity)
    return result


def run_sync_task_once(
    *,
    plan: task_plan.ExecutionPlan,
    claim: worker_port.ClaimGrant,
    lease_token: str,
    port: worker_port.AiWorkerPort,
    workspace: Path,
    preview_bundle: SyncPreviewBundle,
    send: executor.SendPort,
    clock: Callable[[], int],
    call_key: Optional[str] = None,
    production: bool = False,
) -> TaskRunResult:
    """对一个 v3 三路同步整集 QC 计划执行唯一一次离线窗口。

    整个 `[0,duration)` episode 的 3 路同步帧组、全部冻结 segment 和 2 MiB 请求
    上限都必须在调用 `begin-call` 之前成立。若图片过大，只按确定性阶梯缩小/降质；
    绝不为适配预算丢弃某一路相机、某条 segment 或某个时间组，最终仍超限则失败。
    """
    frame_count: Optional[int] = None
    evidence_times_us: Optional[Dict[str, int]] = None
    try:
        plan = _validate_sync_plan(plan, production=production)
        path_root = _validate_workspace(workspace)
        _validate_claim(plan, claim, lease_token, port, clock)
        bundle = _validate_sync_preview_bundle(plan, preview_bundle)
        if not callable(send):
            _fail(k_err_invalid_input)
        if call_key is None:
            str_call_key = secrets.token_hex(16)
        elif _is_id(call_key):
            str_call_key = call_key
        else:
            _fail(k_err_invalid_input)
        profile = _profile(plan)

        built = None
        result = None
        # 质量回退可重试，但解码预算只给一次：所有 attempt 共享同一个单调截止，
        # 下一轮只能用剩余时间；耗尽即失败关闭，不重新获得完整预算。
        tp_materialize_deadline = time.monotonic() + k_sync_materialize_budget_seconds
        v_attempts = _sync_materialize_settings()
        n_level = 0
        n_last_bytes = 0
        for n_index, (n_edge, n_quality) in enumerate(v_attempts):
            n_budget = tp_materialize_deadline - time.monotonic()
            if n_budget <= 0.0:
                raise media.AiWindowMediaError(
                    media.k_err_decode_timeout,
                    "sync quality ladder exceeded the shared decode budget")
            result = _materialize_sync_isolated(
                plan, bundle, path_root,
                max_image_edge=n_edge, jpeg_quality=n_quality,
                n_budget_seconds=n_budget)
            frame_count = len(result.frames)
            evidence_times_us = {
                frame.evidence_id: frame.sample_time_us
                for frame in result.frames}
            built = task_window.build_sync_task_window(plan, result)
            b_request = None
            try:
                b_request = _build_request_for_capacity(
                    profile, built.prepared)
            except Exception as exc:
                if getattr(exc, "code", None) in (
                        protocol.k_err_capacity_exceeded,
                        prompts.k_err_prompt_capacity):
                    # 编码后仍超过冻结的请求/Profile 上限：继续缩小图片，而不是
                    # 丢弃相机/segment/时间组。
                    built = None
                else:
                    _fail(k_err_sync_media)
            if b_request is not None:
                n_last_bytes = len(b_request)
                if n_last_bytes <= k_max_request_bytes:
                    built = _with_fallback_level(built, n_level)
                    break
                built = None
            if n_index + 1 < len(v_attempts):
                for str_token in _fallback_step_tokens(
                        (0, n_edge, n_quality),
                        (0, v_attempts[n_index + 1][0],
                         v_attempts[n_index + 1][1])):
                    executor.log_request_fallback_step(
                        n_last_bytes, str_token)
                    n_level += 1
        if built is None or result is None:
            executor.log_request_final(n_last_bytes, n_level)
            _fail(k_err_sync_capacity)

        outcome, receipt = worker_port.execute_prepared_sync_window_with_receipt(
            port=port,
            profile=profile,
            prepared=built.prepared,
            result=result,
            pinned=built.pinned,
            claim=claim,
            send=send,
            call_key=str_call_key,
        )
        return TaskRunResult(
            outcome=outcome, receipt=receipt, frame_count=frame_count,
            provider_call_issued=outcome.possibly_sent,
            provider_response_received=outcome.provider_response_received,
            evidence_times_us=evidence_times_us)
    except AiTaskRunError as exc:
        return TaskRunResult(
            outcome=_failure_outcome(exc.code), receipt=None,
            frame_count=frame_count, evidence_times_us=evidence_times_us)
    except media.AiWindowMediaError as exc:
        return TaskRunResult(
            outcome=_failure_outcome(exc.code), receipt=None,
            frame_count=frame_count, evidence_times_us=evidence_times_us)
    except task_window.AiTaskWindowError as exc:
        return TaskRunResult(
            outcome=_failure_outcome(exc.code), receipt=None,
            frame_count=frame_count, evidence_times_us=evidence_times_us)
    except worker_port.AiWorkerPortError as exc:
        return TaskRunResult(
            outcome=_failure_outcome(
                exc.code, possibly_sent=bool(exc.possibly_applied)),
            receipt=None, frame_count=frame_count,
            evidence_times_us=evidence_times_us)
    except Exception:
        return TaskRunResult(
            outcome=_failure_outcome(k_err_internal, possibly_sent=True),
            receipt=None, frame_count=frame_count,
            evidence_times_us=evidence_times_us)


def _annotation_materialize_settings() -> tuple[tuple[int, int], ...]:
    """标注请求体积回退的确定性编码阶梯：只缩图/降 JPEG，不改采样时间。"""
    return (
        (480, 84),
        (448, 82),
        (416, 80),
        (384, 78),
        (352, 76),
        (320, 72),
        (288, 68),
        (256, 64),
        (240, 60),
        (224, 56),
        (224, 52),
        (224, 50),
    )


def _annotation_sample_period_ladder(n_base_period_us: int) -> tuple[int, ...]:
    """编码阶梯仍超限时，确定性地按 2 倍增大采样周期，直到模块硬上限。"""
    v_out = [int(n_base_period_us)]
    while v_out[-1] < media.k_max_sample_period_us:
        n_next = min(media.k_max_sample_period_us, v_out[-1] * 2)
        if n_next <= v_out[-1]:
            break
        v_out.append(n_next)
    return tuple(v_out)


def _build_request_for_capacity(
    profile: executor.FrozenPromptProfile,
    prepared: executor.PreparedPromptWindow,
) -> bytes:
    """只做一次序列化：宽上限取得真实字节，再由调用方按冻结上限判定。"""
    permissive = replace(
        profile, max_payload_bytes=protocol.k_max_payload_bytes)
    return executor.build_prepared_request_body(permissive, prepared)


def _with_fallback_level(built: Any, n_level: int) -> Any:
    """把已应用的确定性回退步数写到 prepared 上，供值无关日志读取。"""
    if n_level <= 0:
        return built
    return replace(built, prepared=replace(
        built.prepared, fallback_level=n_level))


def _fallback_step_tokens(
    prev: tuple[int, int, int],
    nxt: tuple[int, int, int],
) -> tuple[str, ...]:
    """返回一次 ladder 迁移中实际被降低的维度 token；周期变化优先。"""
    if nxt[0] != prev[0]:
        return ("sample_period",)
    v_tokens: List[str] = []
    if nxt[1] < prev[1]:
        v_tokens.append("image_size")
    if nxt[2] < prev[2]:
        v_tokens.append("jpeg_quality")
    return tuple(v_tokens) if v_tokens else ("resample",)


def _materialize_annotation_with_fallback(
    plan: task_plan.ExecutionPlan,
    bundle: preview_bundle_lib.PreviewBundle,
    workspace: Path,
    profile: executor.FrozenPromptProfile,
    *,
    n_tail_us: int,
    production: bool = False,
) -> tuple[media.MaterializeResult, task_window.BuiltTaskWindow, bytes]:
    """标注整集：先保采样时间缩图/降质，仍超 2 MiB 才增大采样周期。

    任何一轮都使用确定性阶梯，绝不静默截断帧列表；全部尝试仍放不进冻结的
    请求上限时，在 `begin-call` 之前用稳定 code `k_err_capacity` 失败关闭。
    每次迁移只输出值无关的 `fallback_step` 行；成功时由 receipt builder 输出
    唯一一行 finalized 日志，全部失败时在此输出最后一行并立即失败。
    """
    n_base_period_us = _annotation_sample_period_us(
        plan.end_us - plan.start_us)
    v_attempts = [
        (n_period_us, n_edge, n_quality)
        for n_period_us in _annotation_sample_period_ladder(n_base_period_us)
        for n_edge, n_quality in _annotation_materialize_settings()
    ]
    n_level = 0
    n_last_bytes = 0
    for n_index, (n_period_us, n_edge, n_quality) in enumerate(v_attempts):
        result = _materialize_isolated(
            plan, bundle, workspace, production=production,
            sample_period_us=n_period_us,
            max_image_edge=n_edge, jpeg_quality=n_quality)
        built = task_window.build_task_window(
            plan, result, unevidenced_tail_us=n_tail_us)
        b_request = None
        try:
            b_request = _build_request_for_capacity(profile, built.prepared)
        except (prompts.AiPromptError,
                protocol.ResponsesProtocolError) as exc:
            if getattr(exc, "code", None) not in (
                    protocol.k_err_capacity_exceeded,
                    prompts.k_err_prompt_capacity):
                _fail(k_err_capacity)
        if b_request is not None:
            n_last_bytes = len(b_request)
            if n_last_bytes <= k_max_request_bytes:
                return (result, _with_fallback_level(built, n_level),
                        b_request)
        if n_index + 1 < len(v_attempts):
            for str_token in _fallback_step_tokens(
                    (n_period_us, n_edge, n_quality),
                    v_attempts[n_index + 1]):
                executor.log_request_fallback_step(n_last_bytes, str_token)
                n_level += 1
    executor.log_request_final(n_last_bytes, n_level)
    _fail(k_err_capacity)


def run_task_once(
    *,
    plan: task_plan.ExecutionPlan,
    claim: worker_port.ClaimGrant,
    lease_token: str,
    port: worker_port.AiWorkerPort,
    workspace: Path,
    preview_bundle: preview_bundle_lib.PreviewBundle,
    send: executor.SendPort,
    clock: Callable[[], int],
    call_key: Optional[str] = None,
    production: bool = False,
) -> TaskRunResult:
    """对一个已验证计划执行唯一一次离线窗口；失败不重试、不补发。

    Args:
        plan: 严格解析/复核后的冻结执行计划；标注整集最多 60 秒，QC 保持
            原有 5 秒短窗/20 秒扩展边界。
        claim: 平台端口已领取的 fresh grant；本函数不会自行 claim。
        lease_token: 与 `claim.lease_digest` 对应的独立明文 token；不进入结果。
        port: 已绑定显式 program session scope 的 `AiWorkerPort`。
        workspace: 当前用户拥有的 owner-only 目录；预览文件必须位于其中。
        preview_bundle: 调用方已用 `load_preview_bundle` 验证过的 bundle；必须与
            `plan` 是同一不可变对象。
        send: 调用方显式选择的精确 sender；协议绑定/类型由 executor 校验。
        clock: 注入的可信服务器时钟（毫秒），只调用一次。
        call_key: 可选 32hex 唯一调用键；省略时本地生成一次。
        production: 仅接受正式试点的标注计划、R4 Chat 协议和预算。

    Returns:
        `TaskRunResult`：只含现有安全 outcome 与可选 result receipt。任何失败
        （包括网络不确定）都立即返回，不会再次 begin/send/result。
    """
    frame_count: Optional[int] = None
    evidence_times_us: Optional[Dict[str, int]] = None
    try:
        plan = _validate_plan(plan, production=production)
        path_root = _validate_workspace(workspace)
        _validate_claim(plan, claim, lease_token, port, clock)
        bundle = _validate_preview_bundle(plan, preview_bundle)
        if not callable(send):
            _fail(k_err_invalid_input)

        if call_key is None:
            str_call_key = secrets.token_hex(16)
        elif _is_id(call_key):
            str_call_key = call_key
        else:
            _fail(k_err_invalid_input)
        profile = _profile(plan)

        if plan.task_kind == task_plan.k_task_annotation:
            # 标注整集：未采样尾部只用于 prompt 披露；授权窗口保持不变。
            n_tail_us = _annotation_unevidenced_tail_us(plan, bundle)
            result, built, _b_request = \
                _materialize_annotation_with_fallback(
                    plan, bundle, path_root, profile,
                    n_tail_us=n_tail_us, production=production)
        else:
            result = _materialize_isolated(
                plan, bundle, path_root, production=production)
            built = task_window.build_task_window(plan, result)
        frame_count = len(result.frames)
        evidence_times_us = {
            frame.evidence_id: frame.source_time_us for frame in result.frames}
        outcome, receipt = worker_port.execute_prepared_window_with_receipt(
            port=port,
            profile=profile,
            prepared=built.prepared,
            result=result,
            pinned=built.pinned,
            claim=claim,
            # Preserve the concrete origin-pinned sender type required by the executor.
            send=send,
            call_key=str_call_key,
            # 已校验计划只用于试点 QC 证据门；标注/无命中计划原样通过。
            pilot_plan=plan,
        )
        return TaskRunResult(
            outcome=outcome, receipt=receipt, frame_count=frame_count,
            provider_call_issued=outcome.possibly_sent,
            provider_response_received=outcome.provider_response_received,
            evidence_times_us=evidence_times_us)
    except AiTaskRunError as exc:
        return TaskRunResult(
            outcome=_failure_outcome(exc.code), receipt=None,
            frame_count=frame_count,
            evidence_times_us=evidence_times_us)
    except media.AiWindowMediaError as exc:
        return TaskRunResult(
            outcome=_failure_outcome(exc.code), receipt=None,
            frame_count=frame_count,
            evidence_times_us=evidence_times_us)
    except task_window.AiTaskWindowError as exc:
        return TaskRunResult(
            outcome=_failure_outcome(exc.code), receipt=None,
            frame_count=frame_count,
            evidence_times_us=evidence_times_us)
    except worker_port.AiWorkerPortError as exc:
        return TaskRunResult(
            outcome=_failure_outcome(
                exc.code, possibly_sent=bool(exc.possibly_applied)),
            receipt=None, frame_count=frame_count,
            evidence_times_us=evidence_times_us)
    except Exception:
        # 未知失败无法证明未发送：保守标记，且绝不重试/补发。
        return TaskRunResult(
            outcome=_failure_outcome(k_err_internal, possibly_sent=True),
            receipt=None, frame_count=frame_count,
            evidence_times_us=evidence_times_us)


__all__ = [
    "AiTaskRunError",
    "PreviewDownloader",
    "PreviewDownloadRequest",
    "StagedPreviewBlob",
    "StagedPreviewFiles",
    "StagedSyncPreviewFiles",
    "SyncPreviewBundle",
    "SyncPreviewDownloadRequest",
    "SyncPreviewDownloader",
    "TaskRunResult",
    "k_annotation_max_output_frames",
    "k_annotation_max_window_us",
    "k_annotation_tail_max_us",
    "k_camera_tail_max_us",
    "k_decode_timeout_ms",
    "k_err_camera_tail",
    "k_err_capacity",
    "k_err_claim",
    "k_err_download",
    "k_err_internal",
    "k_err_invalid_input",
    "k_err_media_process",
    "k_err_lease",
    "k_err_lease_expired",
    "k_err_plan",
    "k_err_preview",
    "k_err_scope_mismatch",
    "k_err_sync_capacity",
    "k_err_sync_media",
    "k_err_sync_plan",
    "k_err_window",
    "k_err_workspace",
    "k_extended_max_output_frames",
    "k_extended_window_end_us",
    "k_jpeg_quality",
    "k_max_image_edge",
    "k_max_output_frames",
    "k_max_request_bytes",
    "k_pilot_window_end_us",
    "k_pilot_window_start_us",
    "k_production_annotation_max_output_tokens",
    "k_production_model",
    "k_production_qc_max_output_tokens",
    "k_production_qc_max_segments",
    "k_sample_period_us",
    "k_sync_max_episode_us",
    "k_sync_max_output_tokens",
    "k_sync_max_triplets",
    "k_sync_tolerance_us",
    "run_sync_task_once",
    "run_task_once",
    "stage_preview_bundle",
    "stage_sync_preview_bundle",
    "validate_production_plan",
    "validate_production_sync_plan",
]
