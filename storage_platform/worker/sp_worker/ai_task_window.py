"""从冻结执行计划与实际物料化帧构造单窗口 AI 任务输入。

本模块把 `ai_task_plan.ExecutionPlan` 与一次 `ai_window_media.MaterializeResult`
组装为 executor 可直接消费的 `PreparedPromptWindow`，同时给出证据收据所需的
`PinnedEvidenceRefs`：

- 标注任务只走 `ai_prompts.build_annotation_prompt`：标签白名单、显示名、允许手臂
  和窗口全部来自冻结计划；不补默认标签/显示名/手臂，也不接受调用方覆盖。
- QC 任务只走 `ai_prompts.build_qc_review_prompt`，即 `QC_SEGMENT_REVIEW` v2；
  固定 segment 的完整冻结语义（event_id/kind/label_id/label_name/start/end/attrs）
  全部来自计划，绝不回退旧 `QC_ADVISORY` Prompt 或校验器，也不补默认标签/手臂。
- 媒体证据顺序必须与 `ai_prompts` 的冻结投影一致：`result.evidence` 按
  evidence_id 升序、无重复，`result.evidence_parts` 与之一一对应（frame 必须是
  `InputImage`），且每帧源时间落在冻结窗口内。任何不一致在构造 Prompt 前拒绝。
- 结果 Episode/窗口/相机必须与计划逐字一致；不读取当前版本、不联网、不读密钥、
  不调用模型、不修改输入对象。
- 错误只带稳定机器 code，不携带输入值、帧内容、摘要或模型正文。
"""

from __future__ import annotations

from collections.abc import Collection, Mapping, Sequence
from dataclasses import dataclass
from typing import Any, Dict, List

from . import ai_evidence_receipt as evidence_receipt
from . import ai_prompts as prompts
from . import ai_responses_protocol as protocol
from . import ai_task_plan as task_plan
from . import ai_window_executor as executor
from . import ai_window_media as media
from . import ai_window_result as validator

k_err_invalid_input = "ai_task_window_invalid_input"
k_err_mismatch = "ai_task_window_mismatch"
k_err_evidence = "ai_task_window_evidence_invalid"
k_err_prompt = "ai_task_window_prompt_invalid"
k_err_task_kind = "ai_task_window_task_kind"

_k_evidence_keys = frozenset({
    "evidence_id", "modality", "time_us", "locator",
})


class AiTaskWindowError(Exception):
    """typed、静态文案错误；不携带帧内容/摘要/输入值。"""

    def __init__(self, code: str) -> None:
        super().__init__(code)
        self.code = code


def _fail(code: str) -> None:
    raise AiTaskWindowError(code)


@dataclass(frozen=True)
class BuiltTaskWindow:
    """已准备 Prompt 与冻结证据引用的组合。"""

    prepared: executor.PreparedPromptWindow
    pinned: evidence_receipt.PinnedEvidenceRefs


@dataclass(frozen=True)
class BuiltSyncTaskWindow:
    """三路同步整集 QC 的已准备 Prompt 与 v2 证据引用。"""

    prepared: executor.PreparedPromptWindow
    pinned: evidence_receipt.PinnedSyncEvidenceRefs


def _pinned_refs(plan: task_plan.ExecutionPlan) -> evidence_receipt.PinnedEvidenceRefs:
    """把冻结计划折叠成证据收据的 pinned refs（不读网络/不读当前版本）。"""
    return evidence_receipt.PinnedEvidenceRefs(
        source=evidence_receipt.PinnedSourceRef(
            package_id=plan.source.package_id,
            version=plan.source.version,
            manifest_digest=plan.source.manifest_digest,
        ),
        preview=evidence_receipt.PinnedPreviewRef(
            package_id=plan.preview.package_id,
            version=plan.preview.version,
            manifest_digest=plan.preview.manifest_digest,
        ),
        index=evidence_receipt.PinnedIndexRef(
            blob_id=plan.preview_index.blob_id,
            sha256=plan.preview_index.sha256,
        ),
        camera=evidence_receipt.PinnedCameraRef(
            camera_key=plan.camera.camera_key,
            preview_blob_id=plan.camera.preview_blob_id,
            preview_sha256=plan.camera.preview_sha256,
        ),
    )


def _pinned_sync_refs(
    plan: task_plan.ExecutionPlan,
) -> evidence_receipt.PinnedSyncEvidenceRefs:
    """把冻结 v3 计划折叠成三路 camera 的 v2 证据引用（保留授权顺序）。"""
    return evidence_receipt.PinnedSyncEvidenceRefs(
        source=evidence_receipt.PinnedSourceRef(
            package_id=plan.source.package_id,
            version=plan.source.version,
            manifest_digest=plan.source.manifest_digest,
        ),
        preview=evidence_receipt.PinnedPreviewRef(
            package_id=plan.preview.package_id,
            version=plan.preview.version,
            manifest_digest=plan.preview.manifest_digest,
        ),
        index=evidence_receipt.PinnedIndexRef(
            blob_id=plan.preview_index.blob_id,
            sha256=plan.preview_index.sha256,
        ),
        cameras=tuple(
            evidence_receipt.PinnedCameraRef(
                camera_key=camera.camera_key,
                preview_blob_id=camera.preview_blob_id,
                preview_sha256=camera.preview_sha256,
            )
            for camera in plan.cameras
        ),
    )


def _require_empty_collection(value: Any, code: str) -> None:
    if isinstance(value, (str, bytes)) or not isinstance(value, Sequence):
        _fail(code)
    if len(value) != 0:
        _fail(code)


def _validate_result_identity(plan: task_plan.ExecutionPlan,
                              result: media.MaterializeResult) -> None:
    if result.episode_index != int(plan.episode_id):
        _fail(k_err_mismatch)
    if result.window_start_us != plan.start_us or \
            result.window_end_us != plan.end_us:
        _fail(k_err_mismatch)
    if result.camera_key != plan.camera.camera_key:
        _fail(k_err_mismatch)


def _validate_result_evidence(plan: task_plan.ExecutionPlan,
                              result: media.MaterializeResult) -> None:
    """校验实际证据清单与 parts 的精确顺序/类型/时间；不重新编码图片。"""
    if isinstance(result.frames, (str, bytes)) or \
            not isinstance(result.frames, Sequence) or not result.frames:
        _fail(k_err_evidence)
    if isinstance(result.evidence, (str, bytes)) or \
            not isinstance(result.evidence, Sequence):
        _fail(k_err_evidence)
    if isinstance(result.evidence_parts, (str, bytes)) or \
            not isinstance(result.evidence_parts, Sequence):
        _fail(k_err_evidence)
    if len(result.evidence) != len(result.frames) or \
            len(result.evidence_parts) != len(result.frames):
        _fail(k_err_evidence)

    map_frames: Dict[str, Any] = {}
    for frame in result.frames:
        str_evidence_id = getattr(frame, "evidence_id", None)
        if not isinstance(str_evidence_id, str) or \
                str_evidence_id in map_frames:
            _fail(k_err_evidence)
        if getattr(frame, "camera_key", None) != plan.camera.camera_key:
            _fail(k_err_evidence)
        map_frames[str_evidence_id] = frame

    lst_ids: List[str] = []
    for js_evidence in result.evidence:
        if not isinstance(js_evidence, Mapping) or \
                set(js_evidence.keys()) != _k_evidence_keys:
            _fail(k_err_evidence)
        str_evidence_id = js_evidence["evidence_id"]
        if not isinstance(str_evidence_id, str) or \
                str_evidence_id in lst_ids or \
                str_evidence_id not in map_frames:
            _fail(k_err_evidence)
        if js_evidence["modality"] != "frame":
            _fail(k_err_evidence)
        n_time_us = js_evidence["time_us"]
        frame = map_frames[str_evidence_id]
        if getattr(frame, "source_time_us", None) != n_time_us:
            _fail(k_err_evidence)
        if not isinstance(n_time_us, int) or isinstance(n_time_us, bool) or \
                not plan.start_us <= n_time_us < plan.end_us:
            _fail(k_err_evidence)
        lst_ids.append(str_evidence_id)
    if lst_ids != sorted(lst_ids):
        _fail(k_err_evidence)

    for n_index, part in enumerate(result.evidence_parts):
        if not isinstance(part, prompts.EvidencePart):
            _fail(k_err_evidence)
        if part.evidence_id != lst_ids[n_index] or \
                part.modality != "frame" or \
                not isinstance(part.content, protocol.InputImage):
            _fail(k_err_evidence)


def _build_annotation_window(
    plan: task_plan.ExecutionPlan,
    result: media.MaterializeResult,
    *,
    rule_findings: Any,
    input_gaps: Collection[str],
    unevidenced_tail_us: int = 0,
) -> Any:
    _require_empty_collection(rule_findings, k_err_invalid_input)
    allowed_labels: Dict[str, Collection[str]] = {
        str_kind: tuple(tpl_ids)
        for str_kind, tpl_ids in plan.labels.items()
    }
    bundle = prompts.build_annotation_prompt(
        episode_id=plan.episode_id,
        window_id=plan.window_id,
        window_start_us=plan.start_us,
        window_end_us=plan.end_us,
        allowed_labels=allowed_labels,
        evidence=result.evidence,
        allowed_limitations=input_gaps,
        allowed_arms=plan.arms,
        label_names=dict(plan.label_names),
        unevidenced_tail_us=unevidenced_tail_us,
    )
    return bundle, allowed_labels, None


def _build_qc_window(
    plan: task_plan.ExecutionPlan,
    result: media.MaterializeResult,
    *,
    rule_findings: Any,
    input_gaps: Collection[str],
    unevidenced_tail_us: int = 0,
) -> Any:
    v_segments = [
        {
            "event_id": segment.event_id,
            "kind": segment.kind,
            "label_id": segment.label_id,
            "label_name": segment.label_name,
            "start_us": segment.start_us,
            "end_us": segment.end_us,
            "attrs": {
                "arm": segment.attrs.arm,
                "object_id": segment.attrs.object_id,
            },
        }
        for segment in plan.qc_segments
    ]
    bundle = prompts.build_qc_review_prompt(
        episode_id=plan.episode_id,
        window_id=plan.window_id,
        window_start_us=plan.start_us,
        window_end_us=plan.end_us,
        segments=v_segments,
        evidence=result.evidence,
        rule_findings=rule_findings,
        input_gaps=input_gaps,
    )
    if bundle.task_kind != prompts.k_task_qc_review or \
            bundle.schema_version != prompts.k_schema_version_qc_review or \
            bundle.schema_name != prompts.k_schema_name_qc_review:
        _fail(k_err_task_kind)
    return bundle, None, tuple(segment.event_id
                               for segment in plan.qc_segments)


def _validate_sync_result_identity(
    plan: task_plan.ExecutionPlan,
    result: media.SyncMaterializeResult,
) -> None:
    if not plan.is_sync or len(plan.cameras) != 3:
        _fail(k_err_task_kind)
    if plan.task_kind != task_plan.k_task_qc:
        _fail(k_err_task_kind)
    if result.episode_index != int(plan.episode_id):
        _fail(k_err_mismatch)
    if result.window_start_us != plan.start_us or \
            result.window_end_us != plan.end_us:
        _fail(k_err_mismatch)
    if tuple(result.camera_keys) != tuple(
            camera.camera_key for camera in plan.cameras):
        _fail(k_err_mismatch)
    if not result.target_times_us or \
            len(result.frames) != 3 * len(result.target_times_us):
        _fail(k_err_evidence)
    if len(result.target_times_us) > task_plan.k_sync_max_triplets:
        _fail(k_err_evidence)


def _validate_sync_result_evidence(
    plan: task_plan.ExecutionPlan,
    result: media.SyncMaterializeResult,
) -> None:
    """校验三路同步证据严格按“时间升序、组内授权相机顺序”排列。"""
    if isinstance(result.frames, (str, bytes)) or \
            not isinstance(result.frames, Sequence) or not result.frames:
        _fail(k_err_evidence)
    if isinstance(result.evidence, (str, bytes)) or \
            not isinstance(result.evidence, Sequence):
        _fail(k_err_evidence)
    if isinstance(result.evidence_parts, (str, bytes)) or \
            not isinstance(result.evidence_parts, Sequence):
        _fail(k_err_evidence)
    if len(result.evidence) != len(result.frames) or \
            len(result.evidence_parts) != len(result.frames):
        _fail(k_err_evidence)
    v_expected_cameras = [camera.camera_key for camera in plan.cameras]
    n_frames = len(result.frames)
    for n_offset in range(0, n_frames, 3):
        if n_offset // 3 >= len(result.target_times_us):
            _fail(k_err_evidence)
        n_target = result.target_times_us[n_offset // 3]
        for n_slot in range(3):
            frame = result.frames[n_offset + n_slot]
            if getattr(frame, "camera_key", None) != v_expected_cameras[n_slot]:
                _fail(k_err_evidence)
            if getattr(frame, "sample_time_us", None) != n_target:
                _fail(k_err_evidence)
            n_source = getattr(frame, "source_time_us", None)
            if not isinstance(n_source, int) or isinstance(n_source, bool) or \
                    not plan.start_us <= n_source < plan.end_us:
                _fail(k_err_evidence)
            if abs(n_source - n_target) > task_plan.k_sync_pts_tolerance_us:
                _fail(k_err_evidence)
            if not plan.start_us <= n_target < plan.end_us:
                _fail(k_err_evidence)
    for n_index, js_evidence in enumerate(result.evidence):
        if not isinstance(js_evidence, Mapping):
            _fail(k_err_evidence)
        frame = result.frames[n_index]
        if js_evidence.get("evidence_id") != frame.evidence_id:
            _fail(k_err_evidence)
        if js_evidence.get("modality") != "frame":
            _fail(k_err_evidence)
        if js_evidence.get("camera_key") != frame.camera_key:
            _fail(k_err_evidence)
        if js_evidence.get("sample_time_us") != frame.sample_time_us:
            _fail(k_err_evidence)
        if js_evidence.get("time_us") != frame.source_time_us:
            _fail(k_err_evidence)
        part = result.evidence_parts[n_index]
        if not isinstance(part, prompts.EvidencePart) or \
                part.evidence_id != frame.evidence_id or \
                part.modality != "frame" or \
                not isinstance(part.content, protocol.InputImage):
            _fail(k_err_evidence)


def build_sync_task_window(
    plan: task_plan.ExecutionPlan,
    result: media.SyncMaterializeResult,
    *,
    rule_findings: Sequence[Mapping[str, Any]] = (),
    input_gaps: Collection[str] = (),
) -> BuiltSyncTaskWindow:
    """构造三路同步整集 QC 的 `PreparedPromptWindow` 与 v2 证据引用。

    证据顺序刻意保持物料化的“时间升序、组内授权相机顺序”，不按 evidence_id
    重排；这样模型请求与 evidence manifest 都按同一组三连组标注相机与共享时间。
    """
    if not isinstance(plan, task_plan.ExecutionPlan):
        _fail(k_err_invalid_input)
    if not isinstance(result, media.SyncMaterializeResult):
        _fail(k_err_invalid_input)
    _validate_sync_result_identity(plan, result)
    _validate_sync_result_evidence(plan, result)
    # 与服务端同步覆盖语义对齐：point 必须精确命中其时刻，interval 必须有一个
    # 采样落在 [start,end)；任何未覆盖都在 begin-call 之前失败。
    set_sample_times = set(result.target_times_us)
    for segment in plan.qc_segments:
        if segment.kind == "point":
            b_covered = segment.start_us in set_sample_times
        else:
            b_covered = any(
                segment.start_us <= n_sample < segment.end_us
                for n_sample in set_sample_times)
        if not b_covered:
            _fail(k_err_evidence)

    v_segments = [
        {
            "event_id": segment.event_id,
            "kind": segment.kind,
            "label_id": segment.label_id,
            "label_name": segment.label_name,
            "start_us": segment.start_us,
            "end_us": segment.end_us,
            "attrs": {
                "arm": segment.attrs.arm,
                "object_id": segment.attrs.object_id,
            },
        }
        for segment in plan.qc_segments
    ]
    try:
        bundle = prompts.build_qc_review_prompt(
            episode_id=plan.episode_id,
            window_id=plan.window_id,
            window_start_us=plan.start_us,
            window_end_us=plan.end_us,
            segments=v_segments,
            evidence=result.evidence,
            rule_findings=rule_findings,
            input_gaps=input_gaps,
            sort_evidence=False,
        )
    except prompts.AiPromptError:
        raise AiTaskWindowError(k_err_prompt) from None
    if bundle.task_kind != prompts.k_task_qc_review or \
            bundle.schema_version != prompts.k_schema_version_qc_review or \
            bundle.schema_name != prompts.k_schema_name_qc_review:
        _fail(k_err_task_kind)
    prepared = executor.PreparedPromptWindow(
        task_id=plan.task_id,
        task_kind=validator.k_task_qc,
        episode_id=plan.episode_id,
        window_id=plan.window_id,
        window_start_us=plan.start_us,
        window_end_us=plan.end_us,
        prompt=bundle,
        evidence_parts=tuple(result.evidence_parts),
        expected_event_ids=tuple(
            segment.event_id for segment in plan.qc_segments),
        allowed_labels=None,
    )
    return BuiltSyncTaskWindow(
        prepared=prepared, pinned=_pinned_sync_refs(plan))


def build_task_window(
    plan: task_plan.ExecutionPlan,
    result: media.MaterializeResult,
    *,
    rule_findings: Sequence[Mapping[str, Any]] = (),
    input_gaps: Collection[str] = (),
    unevidenced_tail_us: int = 0,
) -> BuiltTaskWindow:
    """构造单窗口 `PreparedPromptWindow` 与 `PinnedEvidenceRefs`。

    Args:
        plan: claim `execution` 快照解析出的冻结计划；标注标签显示名只取
            `plan.label_names`，本函数不接受调用方另行覆盖。
        result: 已接受、单路相机的物料化结果；其 evidence/parts 顺序必须已按
            evidence_id 排序。
        rule_findings: QC 任务可选规则发现；标注任务必须为空。
        input_gaps: 调用方实际记录的输入缺口限制。
        unevidenced_tail_us: 标注整集末尾真实的未采样 metadata 尾部长度；
            只写入标注 Prompt 供模型知悉，QC 路径忽略。

    Returns:
        `BuiltTaskWindow`；`prepared` 可直接交给
        `ai_window_executor.execute_prepared_window`。

    Raises:
        AiTaskWindowError: 计划/结果类型不符、身份/窗口/相机不一致、证据顺序或
            parts 不匹配、任务类型不受支持，或 Prompt 构造被 `ai_prompts` 拒绝。
    """
    if not isinstance(plan, task_plan.ExecutionPlan):
        _fail(k_err_invalid_input)
    if plan.is_sync:
        # 三路同步计划必须使用 build_sync_task_window，旧单路路径拒绝。
        _fail(k_err_task_kind)
    if not isinstance(result, media.MaterializeResult):
        _fail(k_err_invalid_input)
    _validate_result_identity(plan, result)
    _validate_result_evidence(plan, result)

    if plan.task_kind == task_plan.k_task_annotation:
        fn_build = _build_annotation_window
        str_prepared_kind = validator.k_task_annotation
    elif plan.task_kind == task_plan.k_task_qc:
        fn_build = _build_qc_window
        str_prepared_kind = validator.k_task_qc
    else:
        _fail(k_err_task_kind)

    try:
        bundle, allowed_labels, expected_event_ids = fn_build(
            plan, result,
            rule_findings=rule_findings, input_gaps=input_gaps,
            unevidenced_tail_us=unevidenced_tail_us)
    except prompts.AiPromptError:
        raise AiTaskWindowError(k_err_prompt) from None

    prepared = executor.PreparedPromptWindow(
        task_id=plan.task_id,
        task_kind=str_prepared_kind,
        episode_id=plan.episode_id,
        window_id=plan.window_id,
        window_start_us=plan.start_us,
        window_end_us=plan.end_us,
        prompt=bundle,
        evidence_parts=tuple(result.evidence_parts),
        expected_event_ids=expected_event_ids or (),
        allowed_labels=allowed_labels,
    )
    return BuiltTaskWindow(prepared=prepared, pinned=_pinned_refs(plan))


__all__ = [
    "AiTaskWindowError",
    "BuiltSyncTaskWindow",
    "BuiltTaskWindow",
    "build_sync_task_window",
    "build_task_window",
    "k_err_evidence",
    "k_err_invalid_input",
    "k_err_mismatch",
    "k_err_prompt",
    "k_err_task_kind",
]
