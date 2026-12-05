"""QC 证据与候选附件的生成（契约见 docs/ai-annotation-qc-evidence-contract.md）。

- 本模块是纯函数：只读入参里的帧、事件、冻结配置与输入计划，产出附件文本与索引，
  不写文件、不访问网络；路径一律是包内相对路径。
- 事件证据窗口按真实时间戳截取窗口内帧样本，保留缺口、不插值；左右臂与左右夹爪
  分别保存，缺失流保留空 samples。
- 候选保留全部开合/保持/反复变化区间，只分片存储供人工查看，不自动选真值。
- 上限按契约 §1：单文件 ≤ 4 MiB、单集证据合计 ≤ 16 MiB；超限抛 `ValueError`
  （上层转 QC_FAILED），不截断、不抽样。
"""

from __future__ import annotations

import hashlib
import json
import math
from typing import Any, Dict, List, Optional, Sequence, Tuple

from . import config_contract
from .mm import time_axis as mm_time_axis
from .versions import cache

k_schema_version = 1
k_kind_event_window = "event_window"

# 契约 §1 的上限：单文件 4 MiB、单集证据合计 16 MiB。
k_max_file_bytes = 4 * 1024 * 1024
k_max_evidence_total_bytes = 16 * 1024 * 1024

# 候选分片：每片最多 500 条或 1 MiB，先到为准。
k_candidates_part_max_items = 500
k_candidates_part_max_bytes = 1 * 1024 * 1024

# 整集审核曲线 sidecar：固定逐集路径，schema=1，ref.size 上限 2 MiB。
k_curves_schema_version = 1
k_max_curves_bytes = 2 * 1024 * 1024
k_max_curves_series = 8
k_max_curves_dims = 64
# JS 安全整数上限（2^53-1）：t_us 必须能用 JSON number 精确表示。
k_js_max_safe_integer = (1 << 53) - 1
k_curve_streams = ("arm/left", "arm/right", "gripper/left", "gripper/right")
k_curve_kinds = ("recorded", "command")
k_curves_reason_timebase = "timebase_unavailable"
k_curves_reason_time_axis = "time_axis_invalid"
k_curves_reason_insufficient = "insufficient_samples"
k_curves_reason_no_streams = "no_streams"
k_curves_reason_budget = "budget_exceeded"
k_curves_unavailable_reasons = (
    k_curves_reason_timebase,
    k_curves_reason_time_axis,
    k_curves_reason_insufficient,
    k_curves_reason_no_streams,
    k_curves_reason_budget,
)

# 证据流顺序固定，保证同一输入产出可 diff 的报告。
k_stream_names = ("arm/left", "arm/right", "gripper/left", "gripper/right")
k_stream_sides = ("left", "right")
# 证据时间基准里来自配置时间流声明的字段；缺失一律空串。
k_timebase_stream_fields = ("clock_domain", "timestamp_kind")


def evidence_text(js_value: Any) -> str:
    """把附件对象序列化成写入包的文本。

    Args:
        js_value: 附件内容对象。

    Returns:
        UTF-8 JSON 文本：缩进 1、保留非 ASCII、末尾补换行。

    Note:
        sha256 与 size 按这段文本的 UTF-8 字节计算；转换器必须原样写入，不能额外补
        换行或重新格式化，否则 Manifest 摘要与索引对不上。
    """
    return json.dumps(js_value, ensure_ascii=False, indent=1) + "\n"


def safe_attachment_path(str_path: Any) -> str:
    """校验附件路径是包内相对路径。

    Args:
        str_path: 待校验路径。

    Returns:
        原路径字符串。

    Raises:
        ValueError: 空路径、绝对路径、URL 或包含 `..` 段。

    Note:
        只做形状校验，不解析文件系统：附件路径由本模块构造，转换器侧再按同一规则
        复核一遍，防止报告引用越出派生包。
    """
    if not isinstance(str_path, str) or not str_path.strip():
        raise ValueError(f"附件路径必须是非空字符串：{str_path!r}")
    if "://" in str_path:
        raise ValueError(f"附件路径不允许 URL：{str_path!r}")
    if str_path.startswith(("/", "\\")):
        raise ValueError(f"附件路径不允许绝对路径：{str_path!r}")
    if ".." in str_path.split("/"):
        raise ValueError(f"附件路径不允许包含 '..'：{str_path!r}")
    return str_path


def _text_sha_size(str_text: str) -> Tuple[str, int]:
    """计算附件文本的 `(sha256, size)`；size 按 UTF-8 字节数。"""
    by_text = str_text.encode("utf-8")
    return hashlib.sha256(by_text).hexdigest(), len(by_text)


def _make_attachment(str_path: str, str_text: str) -> Dict[str, Any]:
    """构造一条待写入附件：路径、文本与摘要。"""
    str_sha, n_size = _text_sha_size(str_text)
    return {"path": safe_attachment_path(str_path), "text": str_text,
            "sha256": str_sha, "size": n_size}


def _require_uint(opt_value: Any, str_name: str) -> int:
    """要求非负整数；缺失或非法抛 ValueError。"""
    if isinstance(opt_value, bool) or not isinstance(opt_value, int) or opt_value < 0:
        raise ValueError(f"{str_name} 必须是非负整数：{opt_value!r}")
    return int(opt_value)


def _episode_index(js_episode_input: Dict[str, Any]) -> int:
    """取 episode 序号；缺失按 0 处理（包级入口总会给出）。"""
    try:
        return int(js_episode_input.get("episode_index") or 0)
    except (TypeError, ValueError):
        return 0


def _config_digest(js_episode_input: Dict[str, Any]) -> str:
    """取证据绑定的配置摘要：只认任务冻结值，缺失写空串。

    Note:
        不从配置正文重算：正文摘要与任务冻结摘要不是同一来源，重算会让同一份配置在
        不同调用路径上得到不同证据 ID。
    """
    return str(js_episode_input.get("config_digest") or "")


def _extractor_version(js_episode_input: Dict[str, Any]) -> str:
    """取提取器版本：任务冻结值优先，缺失用本进程实现的版本常量。"""
    return str(js_episode_input.get("extractor_version") or cache.k_extractor_version)


def _frame_times_us(v_frames: Sequence[Dict[str, Any]],
                    frame_times_us: Any) -> List[float]:
    """把逐帧时间轴归一成微秒列表。

    Args:
        v_frames: 逐帧数据。
        frame_times_us: 已算好的逐帧时间戳（微秒），可缺省。

    Returns:
        与帧等长（或更短时按短的处理）的浮点微秒列表；无效值为 NaN。

    Note:
        没有传入时间轴时回落到帧里的真实 `timestamp`（秒），不按标称 FPS 合成。
    """
    if frame_times_us is not None:
        try:
            v_out = [float(v) for v in frame_times_us]
        except (TypeError, ValueError):
            v_out = []
        if v_out:
            return v_out
    v_out = []
    for js_row in v_frames or ():
        opt_value = js_row.get("timestamp") if isinstance(js_row, dict) else None
        try:
            v_out.append(float(opt_value) * 1_000_000.0)
        except (TypeError, ValueError):
            v_out.append(float("nan"))
    return v_out


def _recorded_map(js_map: Any) -> Optional[Tuple[str, List[int], List[str]]]:
    """校验配置里的 `recorded` 列映射；不合法返回 None。

    Returns:
        `(column, indices, joint_names)`；缺列/索引/名称或索引不递增时视为未配置。

    Note:
        只认配置声明的映射；不按列名或位置猜。
    """
    if not isinstance(js_map, dict):
        return None
    str_column = js_map.get("column")
    v_indices = js_map.get("indices")
    v_names = js_map.get("joint_names")
    if not isinstance(str_column, str) or not str_column:
        return None
    if not isinstance(v_indices, list) or not v_indices:
        return None
    if not isinstance(v_names, list) or len(v_names) != len(v_indices):
        return None
    v_checked: List[int] = []
    for v_index in v_indices:
        if isinstance(v_index, bool) or not isinstance(v_index, int) or v_index < 0:
            return None
        if v_checked and v_index <= v_checked[-1]:
            return None
        v_checked.append(v_index)
    v_names_out = [str(v_name) for v_name in v_names
                   if isinstance(v_name, str) and v_name]
    if len(v_names_out) != len(v_checked):
        return None
    return str_column, v_checked, v_names_out


def _number_or_none(f_value: float) -> Optional[float]:
    """把非有限值写成 null，保证附件是合法 JSON。"""
    return float(f_value) if math.isfinite(f_value) else None


def _row_values(js_row: Any, str_column: str,
                v_indices: Sequence[int]) -> Optional[List[Optional[float]]]:
    """按列映射取一帧的关节值；缺列或越界返回 None。"""
    if not isinstance(js_row, dict):
        return None
    v_value = js_row.get(str_column)
    if v_value is None:
        return None
    try:
        arr_row = list(v_value)
    except TypeError:
        return None
    if len(arr_row) <= v_indices[-1]:
        return None
    v_out: List[Optional[float]] = []
    for n_index in v_indices:
        try:
            v_out.append(_number_or_none(float(arr_row[n_index])))
        except (TypeError, ValueError):
            v_out.append(None)
    return v_out


def _window_frame_indices(v_times: Sequence[float], n_start_us: int,
                          n_end_us: int) -> List[int]:
    """取时间落在窗口闭区间内的帧下标；保留真实缺口，不插值。"""
    v_out: List[int] = []
    for n_index, f_time in enumerate(v_times):
        if not math.isfinite(f_time):
            continue
        if n_start_us <= int(round(f_time)) <= n_end_us:
            v_out.append(n_index)
    return v_out


def _arm_stream(js_arm: Any, v_frames: Sequence[Dict[str, Any]],
                v_times: Sequence[float], v_indices: Sequence[int]
                ) -> Dict[str, Any]:
    """构造一侧手臂的窗口样本：`{joint_names, samples:[{t_us, values}]}`。"""
    js_map = _recorded_map(js_arm)
    if js_map is None:
        return {"joint_names": [], "samples": []}
    str_column, v_col_indices, v_names = js_map
    v_samples: List[Dict[str, Any]] = []
    for n_frame in v_indices:
        if n_frame >= len(v_frames):
            continue
        v_values = _row_values(v_frames[n_frame], str_column, v_col_indices)
        if v_values is None:
            continue
        v_samples.append({"t_us": int(round(v_times[n_frame])),
                          "values": v_values})
    return {"joint_names": list(v_names), "samples": v_samples}


def _gripper_stream(js_gripper: Any, v_frames: Sequence[Dict[str, Any]],
                    v_times: Sequence[float], v_indices: Sequence[int]
                    ) -> Dict[str, Any]:
    """构造一侧夹爪的窗口样本：`{samples:[{t_us, value}]}`。"""
    js_map = _recorded_map(js_gripper)
    if js_map is None:
        return {"samples": []}
    str_column, v_col_indices, _v_names = js_map
    v_samples: List[Dict[str, Any]] = []
    for n_frame in v_indices:
        if n_frame >= len(v_frames):
            continue
        v_values = _row_values(v_frames[n_frame], str_column, [v_col_indices[0]])
        if v_values is None:
            continue
        v_samples.append({"t_us": int(round(v_times[n_frame])),
                          "value": v_values[0]})
    return {"samples": v_samples}


def _timebase(js_config: Any) -> Dict[str, str]:
    """按配置时间声明给出证据时间基准。

    Returns:
        `{unit, clock_domain, timestamp_kind, reference_stream}`；配置缺失时除 `unit`
        外都为空串。

    Note:
        证据样本一律以微秒输出（`t_us`），所以 `unit` 固定为 `us`；时钟域与时间戳
        类型取 `time.streams[alignment.reference_stream]` 的声明，不按数据猜。
    """
    js_time = config_contract.time_of(js_config)
    js_alignment = js_time.get("alignment")
    str_reference = ""
    if isinstance(js_alignment, dict):
        str_reference = str(js_alignment.get("reference_stream") or "")
    js_stream: Dict[str, Any] = {}
    js_streams = js_time.get("streams")
    if str_reference and isinstance(js_streams, dict):
        v_stream = js_streams.get(str_reference)
        if isinstance(v_stream, dict):
            js_stream = v_stream
    js_out: Dict[str, str] = {"unit": "us"}
    for str_field in k_timebase_stream_fields:
        js_out[str_field] = str(js_stream.get(str_field) or "")
    js_out["reference_stream"] = str_reference
    return js_out


def _safe_rel_path(str_path: Any) -> bool:
    """包内相对路径：拒绝空、绝对、反斜杠、`.`/`..` 段与 URL。"""
    if not isinstance(str_path, str) or not str_path:
        return False
    if str_path.startswith("/") or "\\" in str_path or "://" in str_path:
        return False
    v_parts = str_path.split("/")
    return all(v_part not in ("", ".", "..") for v_part in v_parts)


def _source_refs(js_episode_input: Dict[str, Any], js_input_plan: Any,
                 n_start_us: int, n_end_us: int) -> List[Dict[str, Any]]:
    """从输入计划的 parquet 条目构造证据来源引用。

    Args:
        js_episode_input: 逐集输入，补 package/version/manifest_digest 的缺省值。
        js_input_plan: 两阶段输入计划。
        n_start_us: 证据窗口起点（微秒）。
        n_end_us: 证据窗口止点（微秒）。

    Returns:
        来源引用列表；计划缺失或没有 parquet 条目时为空数组。

    Note:
        只引用计划里真实存在的 data 条目，不按包/版本编造路径；条目没给窗口时用
        证据窗口本身，表示该段数据落在这个文件里。
    """
    if not isinstance(js_input_plan, dict):
        return []
    v_items = js_input_plan.get("items")
    if not isinstance(v_items, list):
        return []
    v_refs: List[Dict[str, Any]] = []
    for js_item in v_items:
        if not isinstance(js_item, dict) or js_item.get("kind") != "parquet":
            continue
        str_path = js_item.get("path")
        if not isinstance(str_path, str) or not str_path:
            continue
        v_range = js_item.get("range_us")
        if not isinstance(v_range, (list, tuple)) or len(v_range) != 2 \
                or not all(isinstance(v, int) and not isinstance(v, bool)
                           for v in v_range):
            v_range = [int(n_start_us), int(n_end_us)]
        # 引用不完整就不写：服务端要求每个 source_ref 的包/版本/路径/摘要都可核验，
        # 用空串占位会让整份报告被拒，也掩盖"来源未知"。
        str_package = str(js_item.get("package_id")
                          or js_episode_input.get("package_id")
                          or js_episode_input.get("source_package_id") or "")
        opt_version = (js_item.get("version")
                       if isinstance(js_item.get("version"), int)
                       else js_episode_input.get("source_version"))
        if isinstance(opt_version, bool) or not isinstance(opt_version, int):
            continue
        str_manifest = str(js_item.get("manifest_digest")
                           or js_episode_input.get("manifest_digest") or "")
        if not str_package or not str_manifest or not _safe_rel_path(str_path):
            continue
        v_refs.append({
            "package_id": str_package,
            "version": opt_version,
            "path": str_path,
            "range_us": [int(v_range[0]), int(v_range[1])],
            "manifest_digest": str_manifest,
        })
    return v_refs


def _event_list(js_episode_input: Dict[str, Any],
                js_events: Any) -> List[Dict[str, Any]]:
    """取要生成证据的事件列表。

    Args:
        js_episode_input: 逐集输入。
        js_events: 已解析事件列表；None 或其它类型时回落到标注里的原始事件。

    Note:
        显式传入列表时以它为准（含解析后的 event_type 等字段）；其余情况只读提交的
        标注事件，保证空事件集不产生附件。
    """
    if isinstance(js_events, list):
        return [js_event for js_event in js_events if isinstance(js_event, dict)]
    js_annotation = js_episode_input.get("annotation")
    if not isinstance(js_annotation, dict):
        return []
    v_events = js_annotation.get("events")
    if not isinstance(v_events, list):
        return []
    return [js_event for js_event in v_events if isinstance(js_event, dict)]


def _event_window(js_event: Dict[str, Any], n_padding_us: int,
                  n_duration_us: int) -> Tuple[str, int, int]:
    """计算事件的证据窗口。

    Returns:
        `(event_id, 窗口起点, 窗口止点)`；窗口已裁剪到集边界，且保证起点不大于止点。

    Raises:
        ValueError: event_id 缺失、起止时间不是非负整数。

    Note:
        窗口 = `[max(集起点, start-padding), min(集终点, end+padding)]`；集终点未知时
        不额外裁剪，保留标注终点加 padding 的窗口。
    """
    str_event_id = str(js_event.get("event_id") or "")
    if not str_event_id:
        raise ValueError("事件缺少 event_id，无法生成稳定证据 ID")
    n_start = _require_uint(js_event.get("start_us"), "事件 start_us")
    n_end = _require_uint(js_event.get("end_us"), "事件 end_us")
    if n_end < n_start:
        raise ValueError(f"事件 {str_event_id} 的结束时间早于开始时间")
    n_window_start = max(0, n_start - n_padding_us)
    n_window_end = n_end + n_padding_us
    if n_duration_us > 0:
        n_window_start = min(n_window_start, n_duration_us)
        n_window_end = min(n_window_end, n_duration_us)
    if n_window_end < n_window_start:
        n_window_end = n_window_start
    return str_event_id, n_window_start, n_window_end


def _episode_duration_us(js_episode_input: Dict[str, Any],
                         v_times: Sequence[float]) -> int:
    """取集终点（微秒）：任务声明优先，缺失用最后一帧实测时间。"""
    try:
        n_duration = int(js_episode_input.get("duration_us") or 0)
    except (TypeError, ValueError):
        n_duration = 0
    if n_duration > 0:
        return n_duration
    v_finite = [f_time for f_time in v_times if math.isfinite(f_time)]
    if v_finite:
        return max(0, int(round(max(v_finite))))
    return 0


def _search_padding_us(js_config: Any) -> int:
    """取证据窗口 padding；契约默认 500000，非法值失败。"""
    js_evidence = config_contract.evidence_of(js_config)
    n_padding = js_evidence.get("search_padding_us")
    if n_padding is None:
        n_padding = config_contract.k_evidence_search_padding_us_default
    if isinstance(n_padding, bool) or not isinstance(n_padding, int) \
            or n_padding < 0 \
            or n_padding > config_contract.k_evidence_search_padding_us_max:
        raise ValueError(f"evidence.search_padding_us 取值非法：{n_padding!r}")
    return int(n_padding)


def build_event_evidence(js_episode_input: Dict[str, Any], js_config: Any,
                         v_frames: Sequence[Dict[str, Any]], frame_times_us: Any,
                         js_events: Any, js_input_plan: Any) -> Dict[str, Any]:
    """为每个已提交事件生成证据窗口附件与索引。

    Args:
        js_episode_input: 逐集输入；读 episode_index/duration_us/config_digest/
            extractor_version 与标注事件。
        js_config: 冻结配置正文；读 `evidence.search_padding_us`、`layout` 列映射与
            `time` 时间声明。
        v_frames: 逐帧数据。
        frame_times_us: 逐帧实测时间戳（微秒）；None 时回落到帧里的 timestamp。
        js_events: 已解析事件列表；None 时读标注里的原始事件。
        js_input_plan: 两阶段输入计划，用于 source_refs；缺失时写空数组。

    Returns:
        `{"attachments": [{path,text,sha256,size}], "evidence_index": [...],
        "total_bytes": n}`；空事件集返回三个空/零值，不报错。

    Raises:
        ValueError: 事件字段非法、padding 非法、附件路径非法，或单文件/合计超过
            4 MiB / 16 MiB（不截断、不抽样）。

    Note:
        - 证据 ID 由 `episode|event|range|config_digest|extractor_version` 派生，
          同一报告重复计算稳定；range 是裁剪后的窗口。
        - 窗口内只取真实帧；左右臂/夹爪按配置列映射分别保存，缺失流保留空 samples。
    """
    n_episode = _episode_index(js_episode_input)
    js_config = js_config if isinstance(js_config, dict) else {}
    n_padding = _search_padding_us(js_config)
    v_times = _frame_times_us(v_frames, frame_times_us)
    n_duration = _episode_duration_us(js_episode_input, v_times)
    str_config_digest = _config_digest(js_episode_input)
    str_extractor_version = _extractor_version(js_episode_input)
    js_timebase = _timebase(js_config)
    # 服务端要求 timebase 四个字段非空。配置没有时间声明时无法给出可核验的证据时间
    # 基准：不生成证据（索引为空），由管线把原因写进 limitations，而不是塞空串被拒。
    if any(not js_timebase.get(str_field) for str_field in
           ("unit", "clock_domain", "timestamp_kind", "reference_stream")):
        return {"attachments": [], "evidence_index": [], "total_bytes": 0,
                "insufficient": ["evidence_timebase_unavailable"]}
    js_layout = config_contract.layout_of(js_config)
    js_arms = js_layout.get("arms") if isinstance(js_layout.get("arms"), dict) else {}
    js_grippers = (js_layout.get("grippers")
                   if isinstance(js_layout.get("grippers"), dict) else {})

    v_attachments: List[Dict[str, Any]] = []
    v_index: List[Dict[str, Any]] = []
    n_total_bytes = 0
    for js_event in _event_list(js_episode_input, js_events):
        str_event_id, n_start, n_end = _event_window(
            js_event, n_padding, n_duration)
        str_evidence_id = "e-" + hashlib.sha256(
            f"{n_episode}|{str_event_id}|{n_start}|{n_end}|"
            f"{str_config_digest}|{str_extractor_version}".encode("utf-8")
        ).hexdigest()[:24]
        v_frame_indices = _window_frame_indices(v_times, n_start, n_end)
        js_streams: Dict[str, Any] = {}
        for str_side in k_stream_sides:
            js_side = js_arms.get(str_side)
            js_streams[f"arm/{str_side}"] = _arm_stream(
                js_side.get("recorded") if isinstance(js_side, dict) else None,
                v_frames, v_times, v_frame_indices)
        for str_side in k_stream_sides:
            js_side = js_grippers.get(str_side)
            js_streams[f"gripper/{str_side}"] = _gripper_stream(
                js_side.get("recorded") if isinstance(js_side, dict) else None,
                v_frames, v_times, v_frame_indices)
        v_source_refs = _source_refs(js_episode_input, js_input_plan, n_start, n_end)
        js_payload = {
            "schema_version": k_schema_version,
            "evidence_id": str_evidence_id,
            "kind": k_kind_event_window,
            "episode_index": n_episode,
            "event_id": str_event_id,
            "range_us": [n_start, n_end],
            "timebase": dict(js_timebase),
            "streams": js_streams,
            "source_refs": v_source_refs,
            "config_digest": str_config_digest,
            "extractor_version": str_extractor_version,
        }
        str_path = f"qc/evidence/{n_episode}/{str_evidence_id}.json"
        js_attachment = _make_attachment(str_path, evidence_text(js_payload))
        if js_attachment["size"] > k_max_file_bytes:
            raise ValueError(
                f"证据附件 {str_path} 为 {js_attachment['size']} 字节，"
                f"超过单文件上限 {k_max_file_bytes}")
        n_total_bytes += int(js_attachment["size"])
        if n_total_bytes > k_max_evidence_total_bytes:
            raise ValueError(
                f"单集证据合计 {n_total_bytes} 字节，"
                f"超过上限 {k_max_evidence_total_bytes}")
        v_attachments.append(js_attachment)
        v_index.append({
            "evidence_id": str_evidence_id,
            "kind": k_kind_event_window,
            "path": str_path,
            "sha256": js_attachment["sha256"],
            "size": js_attachment["size"],
            "episode_index": n_episode,
            "event_id": str_event_id,
            # 四条流始终登记：没有样本时仍保留流名，服务端要求 streams 非空；
            # 样本为空本身就是"该流未取到证据"的表达，不能在索引里省略成未覆盖。
            "streams": list(k_stream_names),
            "range_us": [n_start, n_end],
            "timebase": dict(js_timebase),
            "source_refs": v_source_refs,
            "config_digest": str_config_digest,
            "extractor_version": str_extractor_version,
        })
    return {"attachments": v_attachments, "evidence_index": v_index,
            "total_bytes": n_total_bytes, "insufficient": []}


def _curve_unavailable(str_reason: str) -> Dict[str, Any]:
    """不生成曲线时的统一返回；原因必须来自固定枚举。"""
    if str_reason not in k_curves_unavailable_reasons:
        raise ValueError(f"未知曲线不可用原因：{str_reason!r}")
    return {"attachments": [], "curves_ref": None,
            "curves_unavailable_reason": str_reason, "total_bytes": 0}


def _curve_dim_name(js_map: Any, n_pos: int, n_index: int,
                    set_used: set[str]) -> str:
    """取通道名；缺名/重复时给出在 `set_used` 中唯一、确定性的回退名。"""
    v_names = js_map.get("joint_names")
    str_name = (v_names[n_pos] if isinstance(v_names, list)
                and n_pos < len(v_names) else None)
    if isinstance(str_name, str) and str_name.strip() and str_name not in set_used:
        return str_name
    for str_candidate in (f"channel_{n_index}", f"channel_{n_index}_{n_pos}"):
        if str_candidate not in set_used:
            return str_candidate
    n_suffix = 1
    while f"channel_{n_index}_{n_pos}_{n_suffix}" in set_used:
        n_suffix += 1
    return f"channel_{n_index}_{n_pos}_{n_suffix}"


def _curve_column_map(js_map: Any) -> Optional[Tuple[str, List[int], List[str]]]:
    """校验冻结布局的列映射并给每个通道生成唯一名称。

    Returns:
        `(column, indices, dims)`；列/索引非法或超过 64 维时返回 None（该流不可绘制）。
        名字缺失或重复时用确定性的 `channel_<源索引>`，不推断物理单位。
    """
    if not isinstance(js_map, dict):
        return None
    str_column = js_map.get("column")
    v_indices = js_map.get("indices")
    if not isinstance(str_column, str) or not str_column:
        return None
    if not isinstance(v_indices, list) or not v_indices \
            or len(v_indices) > k_max_curves_dims:
        return None
    v_checked: List[int] = []
    for v_index in v_indices:
        if isinstance(v_index, bool) or not isinstance(v_index, int) or v_index < 0:
            return None
        if v_checked and v_index <= v_checked[-1]:
            return None
        v_checked.append(v_index)
    v_dims: List[str] = []
    set_used: set[str] = set()
    for n_pos, n_index in enumerate(v_checked):
        str_dim = _curve_dim_name(js_map, n_pos, n_index, set_used)
        set_used.add(str_dim)
        v_dims.append(str_dim)
    return str_column, v_checked, v_dims


def _curve_number(opt_value: Any) -> Optional[float]:
    """把单元格转成有限数字；文本/字节/字典/布尔一律不当数字。"""
    if isinstance(opt_value, (bool, str, bytes, dict)) \
            or type(opt_value).__name__ == "bool_":
        return None
    if hasattr(opt_value, "as_py"):
        try:
            opt_value = opt_value.as_py()
        except (AttributeError, TypeError, ValueError, OverflowError):
            return None
        if isinstance(opt_value, (bool, str, bytes, dict)) \
                or type(opt_value).__name__ == "bool_":
            return None
    try:
        f_value = float(opt_value)
    except (TypeError, ValueError, OverflowError):
        return None
    return f_value if math.isfinite(f_value) else None


def _curve_row_value(js_row: Any, str_column: str,
                     v_indices: Sequence[int]) -> List[Optional[float]]:
    """取一帧曲线值；只把缺列/越界/非法的单元格写 null，不整行丢弃。"""
    v_out: List[Optional[float]] = [None] * len(v_indices)
    if not isinstance(js_row, dict):
        return v_out
    v_raw = js_row.get(str_column)
    if v_raw is None or isinstance(v_raw, (bool, str, bytes, dict)):
        return v_out
    try:
        n_length = len(v_raw)
    except (TypeError, OverflowError):
        return v_out
    for n_pos, n_index in enumerate(v_indices):
        if n_index >= n_length:
            continue
        try:
            v_value = v_raw[n_index]
        except (IndexError, KeyError, TypeError, ValueError, OverflowError):
            continue
        opt_number = _curve_number(v_value)
        if opt_number is not None:
            v_out[n_pos] = opt_number
    return v_out


def _curve_has_value(v_frames: Sequence[Dict[str, Any]], str_column: str,
                     v_indices: Sequence[int]) -> bool:
    """快速判断某流是否有任何可用数值（不物化整列）。"""
    for js_row in v_frames or ():
        v_values = _curve_row_value(js_row, str_column, v_indices)
        if any(v_value is not None for v_value in v_values):
            return True
    return False


def _curve_rows(v_frames: Sequence[Dict[str, Any]], str_column: str,
                v_indices: Sequence[int]) -> Optional[List[List[Optional[float]]]]:
    """构造整列数值；全列无可用值时返回 None（该流省略）。"""
    v_rows = [_curve_row_value(js_row, str_column, v_indices)
              for js_row in v_frames or ()]
    if not any(v_value is not None for v_row in v_rows for v_value in v_row):
        return None
    return v_rows


def _curve_times(arr_frame_us: Any) -> Tuple[Optional[List[int]], str]:
    """把实测时间轴归一为审核曲线要求的整数微秒序列。

    Returns:
        `(t_us, reason)`：成功时首项 0、严格递增、非负且不超过 JS 安全整数；
        否则返回不可用原因（样本不足或时间轴非法）。
    """
    if arr_frame_us is None:
        return None, k_curves_reason_insufficient
    try:
        v_float = [float(v_value) for v_value in list(arr_frame_us)]
    except (TypeError, ValueError):
        return None, k_curves_reason_time_axis
    if len(v_float) < 2:
        return None, k_curves_reason_insufficient
    if any(not math.isfinite(f_value) or not f_value.is_integer()
           for f_value in v_float):
        return None, k_curves_reason_time_axis
    v_times = [int(f_value) for f_value in v_float]
    if any(n_value < 0 or n_value > k_js_max_safe_integer for n_value in v_times) \
            or v_times[0] != 0 \
            or any(v_times[n_idx] <= v_times[n_idx - 1]
                   for n_idx in range(1, len(v_times))):
        return None, k_curves_reason_time_axis
    return v_times, ""


def _curve_gaps(v_coverage: Any, v_times: Sequence[int]
                ) -> Tuple[bool, Optional[List[List[int]]], str]:
    """从报告中唯一的 MM-T02 覆盖项取缺口，并核验与 t_us 的相邻关系。

    Returns:
        `(ok, gaps_us, reason)`：`gaps_us=None` 表示未核验，空列表表示已核验无缺口。
    """
    v_items = []
    for js_item in v_coverage or ():
        if isinstance(js_item, dict) \
                and js_item.get("stream") == mm_time_axis.k_stream_time_axis \
                and js_item.get("rule") == mm_time_axis.k_rule_time_continuity:
            v_items.append(js_item)
    if len(v_items) != 1:
        return False, None, k_curves_reason_time_axis
    js_item = v_items[0]
    if js_item.get("sample_count") != len(v_times):
        return False, None, k_curves_reason_time_axis
    opt_gaps = js_item.get("gaps_us")
    if opt_gaps is None:
        return True, None, ""
    if isinstance(opt_gaps, (str, bytes)) or not isinstance(opt_gaps, (list, tuple)):
        return False, None, k_curves_reason_time_axis
    map_index = {n_value: n_idx for n_idx, n_value in enumerate(v_times)}
    v_out: List[List[int]] = []
    n_prev_end = -1
    for n_idx, v_gap in enumerate(opt_gaps):
        if isinstance(v_gap, (str, bytes)) or not isinstance(v_gap, (list, tuple)) \
                or len(v_gap) != 2:
            return False, None, k_curves_reason_time_axis
        n_start, n_end = v_gap
        if isinstance(n_start, bool) or isinstance(n_end, bool) \
                or not isinstance(n_start, int) or not isinstance(n_end, int) \
                or n_start < 0 or n_start >= n_end:
            return False, None, k_curves_reason_time_axis
        n_start_pos = map_index.get(n_start)
        n_end_pos = map_index.get(n_end)
        if n_start_pos is None or n_end_pos != n_start_pos + 1 \
                or n_start_pos < n_prev_end:
            return False, None, k_curves_reason_time_axis
        n_prev_end = n_end_pos
        v_out.append([n_start, n_end])
    return True, v_out, ""


def build_episode_curves(js_episode_input: Dict[str, Any], js_config: Any,
                         v_frames: Sequence[Dict[str, Any]], frame_times_us: Any,
                         v_coverage: Any) -> Dict[str, Any]:
    """生成整集审核曲线 sidecar（schema=1）与报告引用。

    Args:
        js_episode_input: 逐集输入；只读 `episode_index`。
        js_config: 冻结配置；时间基准与列映射只从这里取。
        v_frames: 该集帧。
        frame_times_us: `mm_time_axis.frame_times_us_tolerant` 的结果。
        v_coverage: 报告覆盖项；取唯一 `time_axis/MM-T02` 的缺口与样本数。

    Returns:
        `{"attachments": [...], "curves_ref": {...}|None,
        "curves_unavailable_reason": str|None, "total_bytes": n}`；
        ref 与 reason 互斥，且不改变索引、判定或训练字段。

    Note:
        - 不重采样、不插值、不补零：每帧一行，缺值为 null。
        - 预算先做下界预检，再按实际序列化字节核对；超限不生成附件。
        - 时间轴非法、缺时间基准、无流或样本不足都只写固定枚举原因。
    """
    n_episode = _episode_index(js_episode_input)
    js_timebase = _timebase(js_config)
    if any(not js_timebase.get(str_field) for str_field in
           ("unit", "clock_domain", "timestamp_kind", "reference_stream")):
        return _curve_unavailable(k_curves_reason_timebase)
    v_times, str_time_reason = _curve_times(frame_times_us)
    if v_times is None:
        return _curve_unavailable(str_time_reason)
    if len(v_times) != len(v_frames or ()):
        return _curve_unavailable(k_curves_reason_time_axis)
    b_gaps_ok, opt_gaps, str_gap_reason = _curve_gaps(v_coverage, v_times)
    if not b_gaps_ok:
        return _curve_unavailable(str_gap_reason)

    js_layout = config_contract.layout_of(js_config)
    js_arms = js_layout.get("arms") if isinstance(js_layout.get("arms"), dict) else {}
    js_grippers = (js_layout.get("grippers")
                   if isinstance(js_layout.get("grippers"), dict) else {})
    v_candidates: List[Tuple[str, str, str, List[int], List[str]]] = []
    for str_side in ("left", "right"):
        js_side = js_arms.get(str_side)
        js_side = js_side if isinstance(js_side, dict) else {}
        for str_kind in k_curve_kinds:
            opt_map = _curve_column_map(js_side.get(str_kind))
            if opt_map is not None:
                v_candidates.append((f"arm/{str_side}", str_kind, *opt_map))
    for str_side in ("left", "right"):
        js_side = js_grippers.get(str_side)
        js_side = js_side if isinstance(js_side, dict) else {}
        for str_kind in k_curve_kinds:
            opt_map = _curve_column_map(js_side.get(str_kind))
            if opt_map is not None:
                v_candidates.append((f"gripper/{str_side}", str_kind, *opt_map))
    v_candidates = v_candidates[:k_max_curves_series]
    if not v_candidates:
        return _curve_unavailable(k_curves_reason_no_streams)

    n_samples = len(v_times)
    n_total_dims = sum(len(v_dims) for _s, _k, _c, _i, v_dims in v_candidates)
    # 最小序列化下界：每个元素至少一个字符加一个分隔符（2 字节）。超限则先过滤
    # 全空流再判断，避免用声明了但无数据的流误报预算。
    if n_samples * n_total_dims * 2 > k_max_curves_bytes:
        v_candidates = [v_item for v_item in v_candidates
                        if _curve_has_value(v_frames, v_item[2], v_item[3])]
        if not v_candidates:
            return _curve_unavailable(k_curves_reason_no_streams)
        n_total_dims = sum(len(v_dims) for _s, _k, _c, _i, v_dims in v_candidates)
        if n_samples * n_total_dims * 2 > k_max_curves_bytes:
            return _curve_unavailable(k_curves_reason_budget)

    v_series: List[Dict[str, Any]] = []
    for str_stream, str_kind, str_column, v_indices, v_dims in v_candidates:
        v_rows = _curve_rows(v_frames, str_column, v_indices)
        if v_rows is None:
            continue
        v_series.append({"stream": str_stream, "kind": str_kind,
                         "dims": list(v_dims), "values": v_rows})
    if not v_series:
        return _curve_unavailable(k_curves_reason_no_streams)
    js_payload = {
        "schema_version": k_curves_schema_version,
        "episode_index": n_episode,
        "timebase": dict(js_timebase),
        "t_us": v_times,
        "gaps_us": opt_gaps,
        "series": v_series,
    }
    str_path = f"qc/episodes/{n_episode:06d}.curves.json"
    js_attachment = _make_attachment(str_path, evidence_text(js_payload))
    if js_attachment["size"] > k_max_curves_bytes:
        return _curve_unavailable(k_curves_reason_budget)
    return {
        "attachments": [js_attachment],
        "curves_ref": {"path": str_path,
                       "sha256": js_attachment["sha256"],
                       "size": js_attachment["size"],
                       "schema_version": k_curves_schema_version},
        "curves_unavailable_reason": None,
        "total_bytes": int(js_attachment["size"]),
    }


def _candidate_entry(js_candidate: Any) -> Dict[str, Any]:
    """校验并规范化一条夹爪候选。

    Args:
        js_candidate: 规则产出的候选 `{side, kind, range_us, from_value, to_value}`。

    Returns:
        只含契约 §4 五个字段的副本，数值统一为浮点。

    Raises:
        ValueError: 结构或取值非法。
    """
    if not isinstance(js_candidate, dict):
        raise ValueError(f"候选必须是对象：{js_candidate!r}")
    str_side = str(js_candidate.get("side") or "")
    str_kind = str(js_candidate.get("kind") or "")
    if str_side not in k_stream_sides:
        raise ValueError(f"候选 side 非法：{str_side!r}")
    if not str_kind:
        raise ValueError("候选缺少 kind")
    v_range = js_candidate.get("range_us")
    if not isinstance(v_range, (list, tuple)) or len(v_range) != 2 \
            or not all(isinstance(v, int) and not isinstance(v, bool)
                       and v >= 0 for v in v_range) \
            or int(v_range[0]) > int(v_range[1]):
        raise ValueError(f"候选 range_us 非法：{v_range!r}")
    v_values: List[float] = []
    for str_field in ("from_value", "to_value"):
        v_value = js_candidate.get(str_field)
        if isinstance(v_value, bool) or not isinstance(v_value, (int, float)) \
                or not math.isfinite(float(v_value)):
            raise ValueError(f"候选 {str_field} 非法：{v_value!r}")
        v_values.append(float(v_value))
    return {"side": str_side, "kind": str_kind,
            "range_us": [int(v_range[0]), int(v_range[1])],
            "from_value": v_values[0], "to_value": v_values[1]}


def _part_body(n_episode: int, n_part_index: int,
               v_candidates: Sequence[Dict[str, Any]]) -> Dict[str, Any]:
    """构造一个候选分片的正文。"""
    return {"schema_version": k_schema_version, "episode_index": n_episode,
            "part_index": n_part_index, "candidates": list(v_candidates)}


def build_candidates(js_episode_input: Dict[str, Any], js_config: Any,
                     v_candidates: Any) -> Dict[str, Any]:
    """把夹爪候选写成索引与分片附件。

    Args:
        js_episode_input: 逐集输入；读 episode_index、config_digest 与
            extractor_version。
        js_config: 未使用；保留以对齐证据构建器的签名（契约字段都来自任务冻结值）。
        v_candidates: 候选列表；None 视为无候选。

    Returns:
        `{"attachments": [{path,text,sha256,size}], "candidates_ref": {...},
        "total_bytes": n}`；无候选时仍写 index（count=0、parts=[]）。

    Raises:
        ValueError: 候选结构非法，或单个附件超过 4 MiB。

    Note:
        分片按“每片最多 500 条或 1 MiB，先到为准”切分；index 记录全部候选数与各片
        摘要，`candidates_ref` 指向 index 本身。
    """
    n_episode = _episode_index(js_episode_input)
    str_config_digest = _config_digest(js_episode_input)
    str_extractor_version = _extractor_version(js_episode_input)
    v_items: List[Dict[str, Any]] = []
    if v_candidates is not None:
        if isinstance(v_candidates, (str, bytes)) \
                or not isinstance(v_candidates, (list, tuple)):
            raise ValueError(f"候选必须是列表：{type(v_candidates).__name__}")
        v_items = [_candidate_entry(js_candidate) for js_candidate in v_candidates]
    str_dir = f"qc/candidates/{n_episode:06d}"

    # 分片：先按条数与字节上限切好，再统一生成路径/摘要。
    v_part_texts: List[Tuple[str, int]] = []
    v_chunk: List[Dict[str, Any]] = []
    for js_item in v_items:
        if v_chunk:
            js_try = _part_body(n_episode, len(v_part_texts), v_chunk + [js_item])
            b_over_items = len(v_chunk) >= k_candidates_part_max_items
            b_over_bytes = len(evidence_text(js_try).encode("utf-8")) \
                > k_candidates_part_max_bytes
            if b_over_items or b_over_bytes:
                v_part_texts.append((evidence_text(
                    _part_body(n_episode, len(v_part_texts), v_chunk)), len(v_chunk)))
                v_chunk = []
        v_chunk.append(js_item)
    if v_chunk:
        v_part_texts.append((evidence_text(
            _part_body(n_episode, len(v_part_texts), v_chunk)), len(v_chunk)))

    v_attachments: List[Dict[str, Any]] = []
    v_part_refs: List[Dict[str, Any]] = []
    for n_part_index, (str_text, n_count) in enumerate(v_part_texts):
        str_path = f"{str_dir}/part-{n_part_index:03d}.json"
        js_attachment = _make_attachment(str_path, str_text)
        if js_attachment["size"] > k_max_file_bytes:
            raise ValueError(
                f"候选分片 {str_path} 为 {js_attachment['size']} 字节，"
                f"超过单文件上限 {k_max_file_bytes}")
        v_attachments.append(js_attachment)
        v_part_refs.append({"path": str_path,
                            "sha256": js_attachment["sha256"],
                            "size": js_attachment["size"], "count": n_count})
    str_index_path = f"{str_dir}/index.json"
    js_index = {
        "schema_version": k_schema_version,
        "episode_index": n_episode,
        "count": len(v_items),
        "parts": v_part_refs,
        "config_digest": str_config_digest,
        "extractor_version": str_extractor_version,
    }
    js_index_attachment = _make_attachment(str_index_path, evidence_text(js_index))
    if js_index_attachment["size"] > k_max_file_bytes:
        raise ValueError(
            f"候选索引 {str_index_path} 为 {js_index_attachment['size']} 字节，"
            f"超过单文件上限 {k_max_file_bytes}")
    v_attachments.insert(0, js_index_attachment)
    n_total_bytes = sum(int(js_item["size"]) for js_item in v_attachments)
    if n_total_bytes > k_max_evidence_total_bytes:
        raise ValueError(
            f"候选附件合计 {n_total_bytes} 字节，"
            f"超过单集附件上限 {k_max_evidence_total_bytes}")
    return {
        "attachments": v_attachments,
        "candidates_ref": {
            "path": str_index_path,
            "sha256": js_index_attachment["sha256"],
            "size": js_index_attachment["size"],
            "count": len(v_items),
        },
        "total_bytes": n_total_bytes,
    }
