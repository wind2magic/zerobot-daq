"""AI 单次窗口执行计划（execution snapshot）的严格闭键、有限边界解析。

职责与边界
----------
- 本模块只解析调用方从平台 claim 响应拿到的不可信 JSON，产出一个不可变的
  `ExecutionPlan`；不联网、不读密钥、不读时钟、不访问本地文件、不调用模型、
  不修改输入对象。
- 输入契约固定为 claim 响应中的 `execution` 对象（另提供只拆外层
  `{server_now_ms, execution}` 的 `parse_claim_response`）。顶层键集合、每个嵌套
  对象键集合都必须精确匹配；缺少、多余或类型不同的键一律拒绝，不做默认值补齐、
  不做同义词映射、不做旧字段兼容。
- 本模块冻结的是 **Worker 侧先行的契约**，用于等待后端 claim 响应中的
  `execution` 快照定型。若后端实际字段形状与此不同，调用方必须显式对齐或拒绝，
  不得在本模块内放宽猜测。契约如下::

      execution = {
        "task_id": <32hex>,
        "window_id": <32hex>,
        "task_kind": "ANNOTATION_CANDIDATE" | "QC_ADVISORY",
        "episode_id": <规范十进制字符串>,
        "start_us": <0..2^53-1 整数>,          # 源 Episode 绝对微秒，含
        "end_us": <0..2^53-1 整数>,            # 源 Episode 绝对微秒，不含
        "source": {"package_id", "version", "manifest_digest"},
        "preview": {"package_id", "version", "manifest_digest"},
        "preview_source_version": <正整数>,
        "preview_index": {"blob_id", "sha256"},
        "camera": {"camera_key", "preview_blob_id", "preview_sha256"},
        "input_manifest_digest": <64hex>,
        "workspace_raw_digest": <64hex>,
        "model_profile": {
            "protocol", "output_mode", "base_url", "model",
            "expected_response_model", "max_output_tokens", "temperature",
            "chat_token_field",
        },
        "labels": {"interval": [<32hex>...], "point": [<32hex>...]},
        "label_names": {<label_id>: <非空显示名>, ...},
        "arms": ["left" | "right" | "both", ...],
        "qc_segments": [{
            "event_id", "kind", "label_id", "label_name",
            "start_us", "end_us",
            "attrs": {"arm", "object_id"},   # 两者都可为 null
        }...],
        "qc_annotation": null | {"path", "blob_id", "sha256"},
      }

  标注任务：`labels` 必须同时含 `interval`/`point` 两键且至少一个标签；`label_names`
  必须精确覆盖全部允许标签 ID（键集等于两类的并集），值为非空 UTF-8 显示名；`arms`
  非空；`qc_segments` 必须为空数组；`qc_annotation` 必须为 null。

  QC 任务：`labels` 必须为空对象；`label_names` 必须为空对象；`arms` 必须为空数组；
  `qc_segments` 非空、事件 ID 唯一、每条 segment 携带完整冻结语义
  （kind/label_id/label_name/start/end/attrs），且整段落在窗口内；`qc_annotation`
  必须为非空对象。`kind` 为 `interval` 时要求 `start_us < end_us`，为 `point`
  时要求两者相等；`attrs` 必须闭合为 `{arm, object_id}`，`arm` 可空或
  `left/right/both`，`object_id` 可空或 `[A-Za-z0-9_.:-]{1,64}`。缺失字段一律
  拒绝，不补默认值。

- `preview_source_version` 是预览生成/工作区准备时固定的源版本；它可以与之后承载
  标注的 `source.version` 不同。预览索引的 `source.version` 必须等于
  `preview_source_version`，而 `source.package_id`/`workspace_raw_digest` 仍对齐
  `source` 包身份与 raw 指纹。

- 单一相机由 `camera` 对象本身保证：列表、多相机映射或额外相机字段都拒绝。
- 所有字符串身份是有限可见 ASCII，拒绝 `/`、`\\`、`:`、`?`、`#`、`..` 与
  `://`；摘要只接受规范小写十六进制；时间与版本必须是安全范围内的非 bool 整数。
- 模型 Profile 只接受冻结的协议字面量、受支持输出模式、两个精确可信 base_url
  之一、非 latest 的显式模型名、`1..32768` 输出上限、`null` 或 `[0,2]` 的有限
  temperature，以及显式 `chat_token_field`（只允许 `max_tokens` 或
  `max_completion_tokens`）。选择 `chat_completions` 且 base_url 是精确 R4 根
  `https://api.r4.codes/v1` 时，必须使用 `max_tokens`；Responses 路径不消费该
  字段，两个允许值都可保留，由调用方按后端契约填写。base_url 在返回前归一化为
  后端/transport 使用的精确根。
- 错误只带稳定机器 code，不携带输入值、摘要、模型名或响应正文。
"""

from __future__ import annotations

import math
import re
from collections.abc import Mapping, Sequence
from dataclasses import dataclass
from types import MappingProxyType
from typing import Any, Dict, Mapping as MappingType, Optional, Tuple

from . import ai_chat_completions_protocol as chat_protocol
from . import ai_prompts as prompts
from . import ai_responses_protocol as protocol
from . import ai_window_result as validator

# 任务类型与硬边界：与后端任务存储/窗口上限保持一致。
k_task_annotation = validator.k_task_annotation
k_task_qc = validator.k_task_qc
k_supported_task_kinds = frozenset({k_task_annotation, k_task_qc})
k_max_window_duration_us = 60 * 1_000_000
k_max_qc_segments = 200
# 同步三路整集 QC（claim schema v3）的冻结上限：整集 <=20 秒、恰好 3 路相机、
# 最多 12 条既有固定 segment。旧 v2 单路路径完全不受这些常量影响。
k_max_sync_cameras = 3
k_max_sync_episode_us = 20 * 1_000_000
k_sync_pts_tolerance_us = 50_000
k_sync_max_triplets = 20
k_max_labels_per_kind = prompts.k_max_labels_per_kind
k_max_identity_chars = 128
k_max_camera_key_chars = 64
k_max_path_chars = 512
k_max_label_name_chars = prompts.k_max_label_name_chars
k_max_model_chars = protocol.k_max_model_chars
k_max_output_tokens = protocol.k_max_output_tokens
k_max_safe_integer = protocol.k_max_safe_integer

# 协议/输出模式字面量：与 executor / chat protocol 的冻结值一致。
k_protocol_responses = "responses"
k_protocol_responses_alias = protocol.k_protocol
k_protocol_chat_completions = chat_protocol.k_protocol
k_supported_protocols = frozenset({
    k_protocol_responses,
    k_protocol_responses_alias,
    k_protocol_chat_completions,
})
k_supported_output_modes = chat_protocol.k_supported_output_modes

# Chat token 字段：只允许两个显式值；R4 官方文档枚举 max_tokens。
k_token_field_max_tokens = chat_protocol.k_token_field_max_tokens
k_token_field_max_completion_tokens = \
    chat_protocol.k_token_field_max_completion_tokens
k_supported_token_fields = chat_protocol.k_supported_token_fields
k_r4_base_url = protocol.k_approved_r4codes_base_url

# 顶层与嵌套闭键；任何未知/缺失键都拒绝。
k_execution_keys = frozenset({
    "task_id", "window_id", "task_kind", "episode_id", "start_us", "end_us",
    "source", "preview", "preview_source_version", "preview_index", "camera",
    "input_manifest_digest", "workspace_raw_digest", "model_profile",
    "labels", "label_names", "arms", "qc_segments", "qc_annotation",
})
# 同步三路 claim v3：冻结执行描述符用有序 `cameras` 数组替换单路 `camera`；
# 其余键与 v2 完全一致。旧 v2 的 `camera` 闭键形状保持逐字不变。
k_sync_execution_keys = frozenset(
    (set(k_execution_keys) - {"camera"}) | {"cameras"})
k_source_keys = frozenset({"package_id", "version", "manifest_digest"})
k_preview_keys = frozenset({"package_id", "version", "manifest_digest"})
k_index_keys = frozenset({"blob_id", "sha256"})
k_camera_keys = frozenset({"camera_key", "preview_blob_id", "preview_sha256"})
k_model_profile_keys = frozenset({
    "protocol", "output_mode", "base_url", "model",
    "expected_response_model", "max_output_tokens", "temperature",
    "chat_token_field",
})
# 唯一可选扩展：配置显式 opt-in 的推理等级；其余未知键仍拒绝。
k_model_profile_optional_keys = frozenset({"reasoning_effort"})
k_reasoning_efforts = frozenset({"default", "none", "low", "medium", "high"})
k_labels_keys = frozenset({"interval", "point"})
k_qc_segment_keys = frozenset({
    "event_id", "kind", "label_id", "label_name", "start_us", "end_us",
    "attrs",
})
k_qc_attrs_keys = frozenset({"arm", "object_id"})
k_qc_annotation_keys = frozenset({"path", "blob_id", "sha256"})
k_claim_response_keys = frozenset({"server_now_ms", "execution"})

# 稳定错误码：文案不包含输入值。
k_err_invalid = "ai_task_plan_invalid"
k_err_identity = "ai_task_plan_identity"
k_err_time = "ai_task_plan_time"
k_err_model_profile = "ai_task_plan_model_profile"
k_err_capacity = "ai_task_plan_capacity"
k_err_kind = "ai_task_plan_kind"
k_err_claim_response = "ai_task_plan_claim_response"

_k_re_id = re.compile(r"[0-9a-f]{32}")
_k_re_digest = re.compile(r"[0-9a-f]{64}")
_k_re_blob = re.compile(r"(?:[0-9a-f]{32}|[0-9a-f]{64})")
_k_re_episode = re.compile(r"(?:0|[1-9][0-9]*)")
_k_re_object_id = re.compile(r"[A-Za-z0-9_.:-]{1,64}")
_k_forbidden_identity = frozenset({"/", "\\", ":", "?", "#"})


class AiTaskPlanError(Exception):
    """执行计划解析的 typed、静态错误；不携带输入值或摘要。"""

    def __init__(self, code: str) -> None:
        super().__init__(code)
        self.code = code


def _fail(code: str) -> None:
    raise AiTaskPlanError(code)


def _is_int(value: Any) -> bool:
    return isinstance(value, int) and not isinstance(value, bool)


def _is_safe_int(value: Any) -> bool:
    return _is_int(value) and 0 <= value <= k_max_safe_integer


def _is_positive_int(value: Any) -> bool:
    return _is_safe_int(value) and value > 0


def _is_id(value: Any) -> bool:
    return isinstance(value, str) and _k_re_id.fullmatch(value) is not None


def _is_digest(value: Any) -> bool:
    return isinstance(value, str) and _k_re_digest.fullmatch(value) is not None


def _is_blob_id(value: Any) -> bool:
    return isinstance(value, str) and _k_re_blob.fullmatch(value) is not None


def _is_episode_id(value: Any) -> bool:
    return (isinstance(value, str)
            and _k_re_episode.fullmatch(value) is not None)


def _is_identity_text(value: Any, n_max: int = k_max_identity_chars) -> bool:
    """有限可见 ASCII 身份；拒绝路径/URL/查询字符与父目录片段。"""
    return (isinstance(value, str) and 1 <= len(value) <= n_max
            and all(0x20 <= ord(ch) <= 0x7E for ch in value)
            and not any(ch in value for ch in _k_forbidden_identity)
            and ".." not in value and "://" not in value)


def _is_visible_ascii(value: Any, n_max: int) -> bool:
    return (isinstance(value, str) and 1 <= len(value) <= n_max
            and all(0x21 <= ord(ch) <= 0x7E for ch in value))


def _is_bounded_text(value: Any, n_max: int) -> bool:
    """非空、长度受限、可编码 UTF-8 且不含 NUL 的文本。"""
    if not isinstance(value, str) or not 1 <= len(value) <= n_max:
        return False
    if "\x00" in value:
        return False
    try:
        value.encode("utf-8")
    except UnicodeEncodeError:
        return False
    return True


def _is_model_name(value: Any) -> bool:
    """显式、非 latest 的模型 ID；与 chat protocol 的拒绝规则一致。"""
    if not _is_visible_ascii(value, k_max_model_chars):
        return False
    return "latest" not in value.strip().lower().split("-")


def _is_safe_relative_path(value: Any, n_max: int = k_max_path_chars) -> bool:
    """可打印 ASCII 相对 POSIX 路径；无绝对前缀、空段或父目录段。"""
    if not isinstance(value, str) or not 1 <= len(value) <= n_max:
        return False
    if any(not 0x20 <= ord(ch) <= 0x7E for ch in value):
        return False
    if value.startswith("/") or value.startswith("\\"):
        return False
    if "\\" in value or "://" in value or "\x00" in value:
        return False
    v_parts = value.split("/")
    return all(part not in ("", ".", "..") for part in v_parts)


def _exact_map(value: Any, set_keys: frozenset, code: str) -> MappingType:
    """要求对象键集合精确等于冻结集合。"""
    if not isinstance(value, Mapping) or set(value.keys()) != set_keys:
        _fail(code)
    return value


def _normalize_protocol(value: Any) -> str:
    if not isinstance(value, str) or value not in k_supported_protocols:
        _fail(k_err_model_profile)
    if value in (k_protocol_responses, k_protocol_responses_alias):
        return k_protocol_responses
    return k_protocol_chat_completions


def _normalize_base_url(value: Any) -> str:
    """只接受两个精确可信根；返回 canonical 根，不解析 DNS、不发网络。"""
    if not isinstance(value, str):
        _fail(k_err_model_profile)
    try:
        endpoint = protocol.resolve_approved_endpoint(value)
    except protocol.ResponsesProtocolError:
        raise AiTaskPlanError(k_err_model_profile) from None
    return endpoint.base_url


def _parse_temperature(value: Any) -> Optional[float]:
    """null 或 [0,2] 的有限数；bool 不算数字。"""
    if value is None:
        return None
    if isinstance(value, bool) or not isinstance(value, (int, float)):
        _fail(k_err_model_profile)
    if isinstance(value, float) and not math.isfinite(value):
        _fail(k_err_model_profile)
    if not 0 <= value <= 2:
        _fail(k_err_model_profile)
    return value


@dataclass(frozen=True)
class PinnedSource:
    """冻结的源包身份。"""

    package_id: str
    version: int
    manifest_digest: str


@dataclass(frozen=True)
class PinnedPreview:
    """冻结的预览包身份。"""

    package_id: str
    version: int
    manifest_digest: str


@dataclass(frozen=True)
class PinnedPreviewIndex:
    """冻结的预览索引 Blob 身份。"""

    blob_id: str
    sha256: str


@dataclass(frozen=True)
class PinnedCamera:
    """冻结的单路相机预览 Blob 身份。"""

    camera_key: str
    preview_blob_id: str
    preview_sha256: str


@dataclass(frozen=True)
class ModelProfile:
    """冻结的模型/协议/端点参数；不包含任何密钥。"""

    protocol: str
    output_mode: str
    base_url: str
    model: str
    expected_response_model: str
    max_output_tokens: int
    temperature: Optional[float]
    chat_token_field: str
    reasoning_effort: Optional[str] = None


@dataclass(frozen=True)
class QcAttrs:
    """固定标注 segment 的 attrs；两个字段都可为 null。"""

    arm: Optional[str]
    object_id: Optional[str]


@dataclass(frozen=True)
class QcSegment:
    """QC 窗口内一个既有固定 segment 的完整语义（不只时间）。"""

    event_id: str
    kind: str
    label_id: str
    label_name: str
    start_us: int
    end_us: int
    attrs: QcAttrs


@dataclass(frozen=True)
class QcAnnotation:
    """QC 任务的冻结标注工件引用。"""

    path: str
    blob_id: str
    sha256: str


@dataclass(frozen=True)
class ExecutionPlan:
    """一个冻结、不可变、仅含有限字段的单次执行计划。"""

    task_id: str
    window_id: str
    task_kind: str
    episode_id: str
    start_us: int
    end_us: int
    source: PinnedSource
    preview: PinnedPreview
    preview_source_version: int
    preview_index: PinnedPreviewIndex
    camera: PinnedCamera
    input_manifest_digest: str
    workspace_raw_digest: str
    model_profile: ModelProfile
    labels: MappingType[str, Tuple[str, ...]]
    label_names: MappingType[str, str]
    arms: Tuple[str, ...]
    qc_segments: Tuple[QcSegment, ...]
    qc_annotation: Optional[QcAnnotation]
    # 只有 claim schema v3 的同步三路执行描述符会填充有序相机元组；旧 v2 解析
    # 始终留空，因此所有既有单路路径的语义与形状保持不变。
    cameras: Tuple[PinnedCamera, ...] = ()

    @property
    def is_sync(self) -> bool:
        """True only for the v3 synchronized three-camera execution descriptor."""
        return bool(self.cameras)


def _parse_source(value: Any) -> PinnedSource:
    js = _exact_map(value, k_source_keys, k_err_invalid)
    if not _is_identity_text(js["package_id"]):
        _fail(k_err_identity)
    if not _is_positive_int(js["version"]):
        _fail(k_err_identity)
    if not _is_digest(js["manifest_digest"]):
        _fail(k_err_identity)
    return PinnedSource(js["package_id"], js["version"],
                        js["manifest_digest"])


def _parse_preview(value: Any) -> PinnedPreview:
    js = _exact_map(value, k_preview_keys, k_err_invalid)
    if not _is_identity_text(js["package_id"]):
        _fail(k_err_identity)
    if not _is_positive_int(js["version"]):
        _fail(k_err_identity)
    if not _is_digest(js["manifest_digest"]):
        _fail(k_err_identity)
    return PinnedPreview(js["package_id"], js["version"],
                         js["manifest_digest"])


def _parse_preview_index(value: Any) -> PinnedPreviewIndex:
    js = _exact_map(value, k_index_keys, k_err_invalid)
    if not _is_blob_id(js["blob_id"]):
        _fail(k_err_identity)
    if not _is_digest(js["sha256"]):
        _fail(k_err_identity)
    return PinnedPreviewIndex(js["blob_id"], js["sha256"])


def _parse_camera(value: Any) -> PinnedCamera:
    """单一相机：对象本身只能有一个相机身份，列表立即拒绝。"""
    js = _exact_map(value, k_camera_keys, k_err_invalid)
    if not _is_identity_text(js["camera_key"], k_max_camera_key_chars):
        _fail(k_err_identity)
    if not _is_blob_id(js["preview_blob_id"]):
        _fail(k_err_identity)
    if not _is_digest(js["preview_sha256"]):
        _fail(k_err_identity)
    return PinnedCamera(js["camera_key"], js["preview_blob_id"],
                        js["preview_sha256"])


def _parse_cameras(value: Any) -> Tuple[PinnedCamera, ...]:
    """同步三路：恰好三个不同的 legacy pinned camera 对象，保留授权顺序。"""
    if isinstance(value, (str, bytes)) or not isinstance(value, Sequence):
        _fail(k_err_invalid)
    if len(value) != k_max_sync_cameras:
        _fail(k_err_capacity)
    lst_out = []
    set_keys = set()
    for js_item in value:
        camera = _parse_camera(js_item)
        if camera.camera_key in set_keys:
            _fail(k_err_identity)
        set_keys.add(camera.camera_key)
        lst_out.append(camera)
    return tuple(lst_out)


def _parse_model_profile(value: Any) -> ModelProfile:
    if not isinstance(value, Mapping):
        _fail(k_err_invalid)
    set_keys = set(value.keys())
    if set_keys != set(k_model_profile_keys) and \
            set_keys != set(k_model_profile_keys) | set(k_model_profile_optional_keys):
        _fail(k_err_invalid)
    js = value
    str_protocol = _normalize_protocol(js["protocol"])
    str_output_mode = js["output_mode"]
    if not isinstance(str_output_mode, str) or \
            str_output_mode not in k_supported_output_modes:
        _fail(k_err_model_profile)
    str_base_url = _normalize_base_url(js["base_url"])
    str_chat_token_field = js["chat_token_field"]
    if not isinstance(str_chat_token_field, str) or \
            str_chat_token_field not in k_supported_token_fields:
        _fail(k_err_model_profile)
    if str_protocol == k_protocol_chat_completions and \
            str_base_url == k_r4_base_url and \
            str_chat_token_field != k_token_field_max_tokens:
        # R4 官方文档枚举 max_tokens；显式选择 R4 Chat 时不允许兼容别名回退。
        _fail(k_err_model_profile)
    if not _is_model_name(js["model"]) or \
            not _is_model_name(js["expected_response_model"]):
        _fail(k_err_model_profile)
    if not _is_int(js["max_output_tokens"]) or \
            not 1 <= js["max_output_tokens"] <= k_max_output_tokens:
        _fail(k_err_model_profile)
    opt_reasoning_effort = None
    if "reasoning_effort" in js:
        str_reasoning_effort = js["reasoning_effort"]
        if not isinstance(str_reasoning_effort, str) or \
                str_reasoning_effort not in k_reasoning_efforts:
            _fail(k_err_model_profile)
        if str_reasoning_effort != "default":
            opt_reasoning_effort = str_reasoning_effort
    return ModelProfile(
        protocol=str_protocol,
        output_mode=str_output_mode,
        base_url=str_base_url,
        model=js["model"],
        expected_response_model=js["expected_response_model"],
        max_output_tokens=js["max_output_tokens"],
        temperature=_parse_temperature(js["temperature"]),
        chat_token_field=str_chat_token_field,
        reasoning_effort=opt_reasoning_effort,
    )


def _parse_id_list(value: Any, n_max: int, code: str) -> Tuple[str, ...]:
    """非空、去重、每个都是 32hex 的 ID 列表；返回排序后的不可变元组。"""
    if isinstance(value, (str, bytes)) or not isinstance(value, Sequence):
        _fail(code)
    set_seen = set()
    for str_id in value:
        if not _is_id(str_id) or str_id in set_seen:
            _fail(code)
        set_seen.add(str_id)
    if len(set_seen) > n_max:
        _fail(k_err_capacity)
    return tuple(sorted(set_seen))


def _parse_labels(value: Any, str_task_kind: str) -> MappingType:
    if not isinstance(value, Mapping):
        _fail(k_err_invalid)
    if str_task_kind == k_task_qc:
        if value:
            _fail(k_err_kind)
        return MappingProxyType({})
    if set(value.keys()) != k_labels_keys:
        _fail(k_err_invalid)
    map_out: Dict[str, Tuple[str, ...]] = {}
    n_total = 0
    for str_kind in sorted(k_labels_keys):
        tpl_ids = _parse_id_list(
            value[str_kind], k_max_labels_per_kind, k_err_identity)
        map_out[str_kind] = tpl_ids
        n_total += len(tpl_ids)
    if n_total == 0:
        _fail(k_err_identity)
    return MappingProxyType(map_out)


def _parse_label_names(value: Any, labels: MappingType,
                       str_task_kind: str) -> MappingType:
    """annotation 的显示名必须精确覆盖允许标签；QC 分支必须为空。"""
    if not isinstance(value, Mapping):
        _fail(k_err_invalid)
    if str_task_kind == k_task_qc:
        if value:
            _fail(k_err_kind)
        return MappingProxyType({})
    set_allowed = {str_label_id
                   for tpl_ids in labels.values() for str_label_id in tpl_ids}
    if set(value.keys()) != set_allowed:
        _fail(k_err_identity)
    map_out: Dict[str, str] = {}
    for str_label_id in sorted(set_allowed):
        str_name = value.get(str_label_id)
        if not _is_bounded_text(str_name, k_max_label_name_chars):
            _fail(k_err_identity)
        map_out[str_label_id] = str_name
    return MappingProxyType(map_out)


def _parse_arms(value: Any, str_task_kind: str) -> Tuple[str, ...]:
    if isinstance(value, (str, bytes)) or not isinstance(value, Sequence):
        _fail(k_err_invalid)
    set_seen = set()
    for str_arm in value:
        if not isinstance(str_arm, str) or str_arm not in validator.k_arms:
            _fail(k_err_identity)
        if str_arm in set_seen:
            _fail(k_err_identity)
        set_seen.add(str_arm)
    if str_task_kind == k_task_qc:
        if set_seen:
            _fail(k_err_kind)
        return ()
    if not set_seen:
        _fail(k_err_identity)
    return tuple(sorted(set_seen))


def _parse_qc_attrs(value: Any) -> QcAttrs:
    """闭键 attrs：只有 arm/object_id，二者都精确可空。"""
    if not isinstance(value, Mapping) or \
            set(value.keys()) != k_qc_attrs_keys:
        _fail(k_err_invalid)
    arm = value["arm"]
    if arm is not None and (
            not isinstance(arm, str) or arm not in validator.k_arms):
        _fail(k_err_identity)
    object_id = value["object_id"]
    if object_id is not None and (
            not isinstance(object_id, str)
            or _k_re_object_id.fullmatch(object_id) is None):
        _fail(k_err_identity)
    return QcAttrs(arm=arm, object_id=object_id)


def _parse_qc_segments(value: Any, str_task_kind: str,
                       n_start_us: int, n_end_us: int) -> Tuple[QcSegment, ...]:
    if isinstance(value, (str, bytes)) or not isinstance(value, Sequence):
        _fail(k_err_invalid)
    if str_task_kind == k_task_annotation:
        if value:
            _fail(k_err_kind)
        return ()
    if not value:
        _fail(k_err_identity)
    if len(value) > k_max_qc_segments:
        _fail(k_err_capacity)
    set_seen = set()
    lst_out = []
    for js_item in value:
        if not isinstance(js_item, Mapping) or \
                set(js_item.keys()) != k_qc_segment_keys:
            _fail(k_err_invalid)
        str_event_id = js_item["event_id"]
        if not _is_id(str_event_id) or str_event_id in set_seen:
            _fail(k_err_identity)
        set_seen.add(str_event_id)
        str_kind = js_item["kind"]
        if not isinstance(str_kind, str) or \
                str_kind not in validator.k_annotation_kinds:
            _fail(k_err_kind)
        if not _is_id(js_item["label_id"]):
            _fail(k_err_identity)
        if not _is_bounded_text(
                js_item["label_name"], k_max_label_name_chars):
            _fail(k_err_identity)
        n_seg_start = js_item["start_us"]
        n_seg_end = js_item["end_us"]
        if not _is_safe_int(n_seg_start) or not _is_safe_int(n_seg_end):
            _fail(k_err_time)
        if str_kind == "point":
            if n_seg_start != n_seg_end:
                _fail(k_err_time)
        elif n_seg_start >= n_seg_end:
            _fail(k_err_time)
        if n_seg_start < n_start_us or n_seg_end > n_end_us:
            _fail(k_err_time)
        lst_out.append(QcSegment(
            event_id=str_event_id,
            kind=str_kind,
            label_id=js_item["label_id"],
            label_name=js_item["label_name"],
            start_us=n_seg_start,
            end_us=n_seg_end,
            attrs=_parse_qc_attrs(js_item["attrs"]),
        ))
    return tuple(sorted(lst_out, key=lambda seg: seg.event_id))


def _parse_qc_annotation(value: Any, str_task_kind: str) -> Optional[QcAnnotation]:
    if str_task_kind == k_task_annotation:
        if value is not None:
            _fail(k_err_kind)
        return None
    if not isinstance(value, Mapping) or \
            set(value.keys()) != k_qc_annotation_keys:
        _fail(k_err_identity)
    if not _is_safe_relative_path(value["path"]):
        _fail(k_err_identity)
    if not _is_blob_id(value["blob_id"]):
        _fail(k_err_identity)
    if not _is_digest(value["sha256"]):
        _fail(k_err_identity)
    return QcAnnotation(value["path"], value["blob_id"], value["sha256"])


def parse_execution_snapshot(value: Any) -> ExecutionPlan:
    """解析 claim 响应中的 `execution` 对象为冻结 `ExecutionPlan`。

    Args:
        value: 平台 claim 响应里的 `execution` 成员；必须是闭键 JSON 对象。

    Returns:
        不可变 `ExecutionPlan`；嵌套映射/元组已排序并冻结。

    Raises:
        AiTaskPlanError: 任何形状、身份、时间、类型或模型 Profile 不一致；code
            稳定且不携带输入值。
    """
    js = _exact_map(value, k_execution_keys, k_err_invalid)

    if not _is_id(js["task_id"]):
        _fail(k_err_identity)
    if not _is_id(js["window_id"]):
        _fail(k_err_identity)
    str_task_kind = js["task_kind"]
    if not isinstance(str_task_kind, str) or \
            str_task_kind not in k_supported_task_kinds:
        _fail(k_err_kind)
    str_episode = js["episode_id"]
    if not _is_episode_id(str_episode) or \
            int(str_episode) > k_max_safe_integer:
        _fail(k_err_identity)
    n_start_us = js["start_us"]
    n_end_us = js["end_us"]
    if not _is_safe_int(n_start_us) or not _is_safe_int(n_end_us):
        _fail(k_err_time)
    if n_start_us >= n_end_us:
        _fail(k_err_time)
    if n_end_us - n_start_us > k_max_window_duration_us:
        _fail(k_err_time)

    source = _parse_source(js["source"])
    preview = _parse_preview(js["preview"])
    n_preview_source_version = js["preview_source_version"]
    if not _is_positive_int(n_preview_source_version):
        _fail(k_err_identity)
    index = _parse_preview_index(js["preview_index"])
    camera = _parse_camera(js["camera"])
    if not _is_digest(js["input_manifest_digest"]):
        _fail(k_err_identity)
    if not _is_digest(js["workspace_raw_digest"]):
        _fail(k_err_identity)

    model_profile = _parse_model_profile(js["model_profile"])
    labels = _parse_labels(js["labels"], str_task_kind)
    label_names = _parse_label_names(
        js["label_names"], labels, str_task_kind)
    arms = _parse_arms(js["arms"], str_task_kind)
    qc_segments = _parse_qc_segments(
        js["qc_segments"], str_task_kind, n_start_us, n_end_us)
    qc_annotation = _parse_qc_annotation(js["qc_annotation"], str_task_kind)

    return ExecutionPlan(
        task_id=js["task_id"],
        window_id=js["window_id"],
        task_kind=str_task_kind,
        episode_id=str_episode,
        start_us=n_start_us,
        end_us=n_end_us,
        source=source,
        preview=preview,
        preview_source_version=n_preview_source_version,
        preview_index=index,
        camera=camera,
        input_manifest_digest=js["input_manifest_digest"],
        workspace_raw_digest=js["workspace_raw_digest"],
        model_profile=model_profile,
        labels=labels,
        label_names=label_names,
        arms=arms,
        qc_segments=qc_segments,
        qc_annotation=qc_annotation,
    )


def parse_sync_execution_snapshot(value: Any) -> ExecutionPlan:
    """解析 claim schema v3 的三路同步整集 QC `execution` 对象。

    与 v2 的唯一形状差异是冻结执行描述符用有序的 `cameras` 数组（恰好三个不同的
    legacy pinned camera 对象）替换单路 `camera`。本函数只接受 QC 任务、整集
    `[0,duration)` 内的窗口、不超过 12 条既有室 segment，且 point 事件必须严格
    小于窗口终点（终点为 duration，天然 end-exclusive）。任何越界/歧义都拒绝，不
    补默认值、不做相机降采样或 segment 截断。
    """
    js = _exact_map(value, k_sync_execution_keys, k_err_invalid)

    if not _is_id(js["task_id"]):
        _fail(k_err_identity)
    if not _is_id(js["window_id"]):
        _fail(k_err_identity)
    str_task_kind = js["task_kind"]
    if str_task_kind != k_task_qc:
        _fail(k_err_kind)
    str_episode = js["episode_id"]
    if not _is_episode_id(str_episode) or \
            int(str_episode) > k_max_safe_integer:
        _fail(k_err_identity)
    n_start_us = js["start_us"]
    n_end_us = js["end_us"]
    if not _is_safe_int(n_start_us) or not _is_safe_int(n_end_us):
        _fail(k_err_time)
    if n_start_us != 0 or n_start_us >= n_end_us:
        _fail(k_err_time)
    if n_end_us - n_start_us > k_max_sync_episode_us:
        _fail(k_err_time)

    source = _parse_source(js["source"])
    preview = _parse_preview(js["preview"])
    n_preview_source_version = js["preview_source_version"]
    if not _is_positive_int(n_preview_source_version):
        _fail(k_err_identity)
    index = _parse_preview_index(js["preview_index"])
    cameras = _parse_cameras(js["cameras"])
    if not _is_digest(js["input_manifest_digest"]):
        _fail(k_err_identity)
    if not _is_digest(js["workspace_raw_digest"]):
        _fail(k_err_identity)

    model_profile = _parse_model_profile(js["model_profile"])
    labels = _parse_labels(js["labels"], str_task_kind)
    label_names = _parse_label_names(
        js["label_names"], labels, str_task_kind)
    arms = _parse_arms(js["arms"], str_task_kind)
    qc_segments = _parse_qc_segments(
        js["qc_segments"], str_task_kind, n_start_us, n_end_us)
    qc_annotation = _parse_qc_annotation(js["qc_annotation"], str_task_kind)
    if not qc_segments:
        _fail(k_err_identity)
    for segment in qc_segments:
        # duration 是 end-exclusive；point 事件必须严格小于终点。0 起始点合法。
        if segment.kind == "point" and segment.start_us >= n_end_us:
            _fail(k_err_time)

    return ExecutionPlan(
        task_id=js["task_id"],
        window_id=js["window_id"],
        task_kind=str_task_kind,
        episode_id=str_episode,
        start_us=n_start_us,
        end_us=n_end_us,
        source=source,
        preview=preview,
        preview_source_version=n_preview_source_version,
        preview_index=index,
        # v3 不使用单路 `camera`；保留 cameras[0] 仅满足冻结 dataclass 的字段形状，
        # 同步路径只读取 `cameras` 并强制三路，绝不把它当作单路计划。
        camera=cameras[0],
        input_manifest_digest=js["input_manifest_digest"],
        workspace_raw_digest=js["workspace_raw_digest"],
        model_profile=model_profile,
        labels=labels,
        label_names=label_names,
        arms=arms,
        qc_segments=qc_segments,
        qc_annotation=qc_annotation,
        cameras=cameras,
    )


def parse_claim_response(value: Any) -> Tuple[int, ExecutionPlan]:
    """解析 `{server_now_ms, execution}` claim 响应外壳。

    外壳同样闭键；`server_now_ms` 必须为正安全整数。`execution` 交给
    `parse_execution_snapshot`。本函数不校验 lease/attempt 等平台字段——它们由
    现有平台端口负责。
    """
    js = _exact_map(value, k_claim_response_keys, k_err_claim_response)
    n_server_now_ms = js["server_now_ms"]
    if not _is_positive_int(n_server_now_ms):
        _fail(k_err_claim_response)
    return n_server_now_ms, parse_execution_snapshot(js["execution"])


__all__ = [
    "AiTaskPlanError",
    "ExecutionPlan",
    "ModelProfile",
    "PinnedCamera",
    "PinnedPreview",
    "PinnedPreviewIndex",
    "PinnedSource",
    "QcAnnotation",
    "QcAttrs",
    "QcSegment",
    "k_claim_response_keys",
    "k_err_capacity",
    "k_err_claim_response",
    "k_err_identity",
    "k_err_invalid",
    "k_err_kind",
    "k_err_model_profile",
    "k_err_time",
    "k_execution_keys",
    "k_max_labels_per_kind",
    "k_max_qc_segments",
    "k_max_sync_cameras",
    "k_max_sync_episode_us",
    "k_max_window_duration_us",
    "k_model_profile_optional_keys",
    "k_qc_attrs_keys",
    "k_qc_segment_keys",
    "k_r4_base_url",
    "k_reasoning_efforts",
    "k_supported_output_modes",
    "k_supported_protocols",
    "k_supported_task_kinds",
    "k_supported_token_fields",
    "k_sync_execution_keys",
    "k_sync_max_triplets",
    "k_sync_pts_tolerance_us",
    "k_task_annotation",
    "k_task_qc",
    "k_token_field_max_completion_tokens",
    "k_token_field_max_tokens",
    "parse_claim_response",
    "parse_execution_snapshot",
    "parse_sync_execution_snapshot",
]
