"""采集端 HDF5 的 schema 版本注册表与帧时间轴重建（阶段 0-2/0-3/0-4）。

- 契约来源：`docs/annotation-data-contract.md` §3.0/§4.0/§4.2/§4.3、
  `docs/lerobot-annotation-design.md` §3.1、
  `docs/superpowers/specs/2026-09-25-client-architecture-design.md` §3.3/§4.2/§4.3；
  契约以文档为准，不得用代码现状回改文档。
- 字段名、维度顺序、单位与时间语义只来自版本注册表，不按列名猜测。
- 帧时间轴必须来自原始数据的时间戳，禁止按 fps 重建（§4.2）。
- 依赖只有 h5py 与 numpy；LeRobot/pandas/pyarrow 只在真正写数据集时需要，转换器里延迟
  导入，本模块因此可在没有 LeRobot 的环境里被单测覆盖。
"""

from __future__ import annotations

from typing import Any, Dict, List, Optional, Sequence, Set, Tuple

import numpy as np

# ---------------------------------------------------------------- 常量（§4.0/§4.2）

# 16 维状态/动作顺序（权威）：左臂 7 + 左夹爪 1 + 右臂 7 + 右夹爪 1。
k_state_dim = 16
k_left_arm = (0, 7)      # [0, 7)
k_left_gripper = 7
k_right_arm = (8, 15)    # [8, 15)
k_right_gripper = 15

# 夹爪 CR1 约定：归一化到 0–1，1 = 张开。
k_gripper_feedback_scale = 1000.0

k_default_fps = 30.0
k_sync_tolerance_ms = 20.0     # 采集端 kSyncToleranceMs
k_camera_stall_ms = 2000.0     # 采集端 kCameraStallMs

# 时间轴性质：canonical = 采集端声明的对齐键；non_canonical = 版本注册表声明的替代源。
k_time_axis_canonical = "canonical"
k_time_axis_non_canonical = "non_canonical"

# ---------------------------------------------------------------- 版本注册表（§4.0）

PROFILES: Dict[str, Dict] = {
    "recorder-v0": {
        "description": "record 分支采集器：有对齐键与同步证据，无传感器力数据、无深度",
        "align_key": "observations/timestamps",
        "state_timestamps": "observations/state_timestamps",
        "state_time_offset_ms": "observations/state_time_offset_ms",
        "has_gate": True,
        "has_force": False,
        "has_depth": False,
        "result_attr": "result",
    },
    "recorder-v0-force": {
        "description": "本样本版本：有 100 Hz 力传感器与深度，缺对齐键（须用替代时间源）",
        "align_key": None,
        "substitute_source": ("observations/force_sensor_time_ms",
                              "observations/force_sensor_age_ms"),
        "substitute_note": ("observations/force_sensor_time_ms + observations/force_sensor_age_ms"
                            "（该行匹配到的力采样墙钟时刻 + 观测与力的偏差）"),
        "has_gate": False,
        "has_force": True,
        "has_depth": True,
        "result_attr": "result",
    },
    "contract-v1": {
        "description": "数据契约 v1：显式声明时间语义与 collection_mode，sidecar 必填",
        "align_key": "observations/timestamps",
        "state_timestamps": "observations/state_timestamps",
        "state_time_offset_ms": "observations/state_time_offset_ms",
        "has_gate": True,
        "has_force": True,
        "has_depth": True,
        "result_attr": "result",
        "requires_collection_mode": True,
    },
}

# 版本声明属性（契约 v1 必填显式声明；早期采集器可能写 recorder_version）。
k_version_attributes = ("recorder_version", "schema_version", "collection_schema_version")

k_required_streams = ("observations/qpos", "actions")


class Hdf5ProfileError(RuntimeError):
    """采集端 schema 不符合任何已注册版本，或必需流缺失；属阻断级（§3.0）。"""


def _attr_text(handle, str_key: str) -> Optional[str]:
    """读取 HDF5 属性并归一化为字符串。

    Args:
        handle: 文件或组对象。
        str_key: 属性名。

    Returns:
        属性文本；属性缺失或类型不可转换时返回 None。
    """
    if str_key not in handle.attrs:
        return None
    value = handle.attrs[str_key]
    if hasattr(value, "item"):
        value = value.item()
    if isinstance(value, bytes):
        return value.decode("utf-8", errors="replace")
    if isinstance(value, str):
        return value
    if isinstance(value, (int, float)):
        return str(value)
    return None


def normalize_version(str_raw: str) -> Optional[str]:
    """把版本声明归一化为注册表键。

    Args:
        str_raw: 文件里的版本声明原文。

    Returns:
        注册表键；无法识别时返回 None，由调用方阻断，不做猜测。
    """
    str_value = str_raw.strip()
    if str_value in PROFILES:
        return str_value
    str_lower = str_value.lower()
    if str_lower in ("1", "v1", "contract-v1", "data-contract-v1"):
        return "contract-v1"
    if "force" in str_lower and "v0" in str_lower:
        return "recorder-v0-force"
    if "v0" in str_lower or str_lower == "recorder":
        return "recorder-v0"
    return None


def detect_recorder_profile(handle) -> Tuple[str, str]:
    """判定采集器版本，返回版本键与判定来源。

    Args:
        handle: 打开的文件对象。

    Returns:
        `(version, source)`，`source` 为 `attribute` 或 `structure`。

    Raises:
        Hdf5ProfileError: 版本声明不在注册表内，或结构标记无法唯一判定版本。

    Note:
        优先用显式版本声明（契约 v1 必填），否则按注册表登记的结构标记分支。两者都不成立
        即阻断：不允许先按数据猜一套语义（§4.0）。
    """
    for str_attr in k_version_attributes:
        str_raw = _attr_text(handle, str_attr)
        if str_raw is None:
            continue
        str_version = normalize_version(str_raw)
        if str_version is None:
            raise Hdf5ProfileError(f"版本声明 {str_attr}={str_raw!r} 不在版本注册表中")
        return str_version, "attribute"

    b_align = "observations/timestamps" in handle
    b_force = "force_sensor_100hz/data" in handle
    if b_align and b_force:
        # 两个标记同时成立：注册表里只有 recorder-v0 有无力版本、v0-force 有离散对齐键，
        # 组合无法唯一判定 —— 阻断而不是挑一个（§4.0「不得猜」）。
        raise Hdf5ProfileError(
            "结构标记同时含对齐键与力传感器，无法唯一判定采集器版本（需显式版本声明）")
    if b_align:
        return "recorder-v0", "structure"
    if b_force:
        return "recorder-v0-force", "structure"
    raise Hdf5ProfileError("无法判定采集器版本：既无版本声明，也无对齐键或力传感器结构标记")


def _require_dataset(handle, str_path: str) -> None:
    """断言必需数据集存在。

    Args:
        handle: 文件对象。
        str_path: 数据集路径。

    Raises:
        Hdf5ProfileError: 数据集缺失。
    """
    if str_path not in handle:
        raise Hdf5ProfileError(f"缺少必需数据集：{str_path}")


# ------------------------------------------------------- 外链/外部数据

k_link_guard_max_depth = 64


def _object_identity(obj) -> Optional[tuple]:
    """取组对象在文件里的稳定身份（文件号加对象头地址），用于按对象而非路径去重。

    Args:
        obj: HDF5 组对象。

    Returns:
        `(fileno, addr)`；拿不到身份时返回 None，调用方退回深度上限保护。

    Note:
        组之间可以硬链接成环，只按路径去重会无限递归。
    """
    import h5py

    try:
        js_info = h5py.h5o.get_info(obj.id)
        return (int(js_info.fileno), int(js_info.addr))
    except Exception:  # noqa: BLE001  旧版 h5py / 非文件对象：身份不可用
        return None


def assert_no_external_links(handle) -> None:
    """拒绝任何能把字节指向本文件之外的 HDF5 构造。

    Args:
        handle: 打开的文件对象。

    Raises:
        Hdf5ProfileError: 含软链接、外部链接、外部存储数据集、虚拟数据集、未知链接类型，
            或组嵌套超过 `k_link_guard_max_depth` 层。

    Note:
        - 用户上传的 HDF5 若含 ExternalLink、SoftLink、VDS 或 external-storage dataset，
          读取时 libhdf5 会按文件里的目标路径打开 Worker 主机上的任意文件，并把内容当作帧
          数据写进可发布的派生包；这里在读取任何数据之前阻断。
        - 判定方式：对每个名字先取 `get(name, getlink=True)`，按返回的链接对象类型判定，
          不能 `handle.get(name)`：那会把软链与外链透明解引用，看起来和普通对象一样。
        - 硬链接（含指向外部数据集的硬链接）不是链接逃逸，目标必须在本文件内，其目标由后面
          的 `Dataset.external` 与 `is_virtual` 检查覆盖。
        - `visititems` 在本仓库的 h5py 版本会静默跳过外链与软链，不同 libhdf5 版本还可能解
          引用，不能作为判定依据；因此显式递归遍历每个名字，并按对象身份去重以终止硬链接
          自环（组可以硬链接成环）。
    """
    import h5py  # 延迟导入：保持本模块对 h5py 的可选依赖

    v_seen: Set[Any] = set()
    v_stack: List[Tuple[str, Any, int]] = [("", handle, 0)]
    while v_stack:
        str_prefix, obj_group, n_depth = v_stack.pop()
        js_identity = _object_identity(obj_group)
        if js_identity is not None:
            if js_identity in v_seen:  # 硬链接指向已访问过的组：不重复展开（含自环）
                continue
            v_seen.add(js_identity)
        if n_depth > k_link_guard_max_depth:
            # 深度异常既可能是构造畸形，也可能让遍历无法覆盖全树：拒收而不是放行。
            raise Hdf5ProfileError(
                f"HDF5 组嵌套超过 {k_link_guard_max_depth} 层，无法完成外链校验，拒绝转换："
                f"{str_prefix or '/'}")
        for str_name in list(obj_group.keys()):
            str_path = f"{str_prefix}/{str_name}" if str_prefix else str_name
            # getlink=True 只返回链接对象本身，不解引用；外链/软链在此暴露。
            try:
                js_link = obj_group.get(str_name, getlink=True)
            except TypeError as exc:  # 未注册的链接类型（user-defined link）：同样拒绝
                raise Hdf5ProfileError(
                    f"HDF5 含未知链接类型，无法判定其目标是否在文件内，拒绝转换：{str_path}") from exc
            if isinstance(js_link, h5py.SoftLink):
                raise Hdf5ProfileError(
                    f"HDF5 含软链接（SoftLink），可能指向文件外对象，拒绝转换：{str_path}")
            if isinstance(js_link, h5py.ExternalLink):
                raise Hdf5ProfileError(
                    f"HDF5 含外部链接（ExternalLink），可能读取主机上的任意文件，拒绝转换：{str_path}")
            obj = obj_group.get(str_name)
            if obj is None:  # 悬空链接已在上面的类型判定里被拒；此处兜底
                continue
            if isinstance(obj, h5py.Dataset):
                # .external 只在声明了 external storage 时非空；此处只看声明，不读内容。
                # 属性本身读失败（版本差异）时拒收：无法判定就不放行。
                try:
                    v_external = obj.external
                    b_virtual = bool(obj.is_virtual)
                except Exception as exc:  # noqa: BLE001
                    raise Hdf5ProfileError(
                        f"HDF5 数据集的外部存储/虚拟数据集属性不可判定，拒绝转换：{str_path}") from exc
                if v_external:
                    raise Hdf5ProfileError(
                        f"HDF5 含外部存储数据集（external dataset），可能读取主机上的任意文件，"
                        f"拒绝转换：{str_path}")
                if b_virtual:
                    raise Hdf5ProfileError(
                        f"HDF5 含虚拟数据集（VDS），可映射到文件外/其它文件的字节，拒绝转换：{str_path}")
            elif isinstance(obj, h5py.Group):
                v_stack.append((str_path, obj, n_depth + 1))


def stream_lengths(handle) -> Dict[str, int]:
    """取各必需流的行数，不做 min 掩盖。

    Args:
        handle: 文件对象。

    Returns:
        路径到行数的映射，含各相机图像流。

    Raises:
        Hdf5ProfileError: 必需数据集缺失。

    Note:
        长度不一致是阻断级（§3.0），这里如实报告各自行数，不取最小值掩盖差异。
    """
    js_lengths: Dict[str, int] = {}
    for str_path in k_required_streams:
        _require_dataset(handle, str_path)
        js_lengths[str_path] = int(handle[str_path].shape[0])
    if "observations/images" in handle:
        for str_key in handle["observations/images"].keys():
            if str_key.endswith("_len"):
                continue
            js_lengths[f"observations/images/{str_key}"] = int(
                handle[f"observations/images/{str_key}"].shape[0])
    return js_lengths


def check_stream_lengths(handle) -> Tuple[int, List[str]]:
    """校验必需流长度一致，返回帧数与非阻断告警。

    Args:
        handle: 文件对象。

    Returns:
        `(n_frames, warnings)`；`warnings` 记录 episode_len 属性与实际行数不符。

    Raises:
        Hdf5ProfileError: 各流长度不一致，或帧数为 0。
    """
    js_lengths = stream_lengths(handle)
    v_values = sorted(set(js_lengths.values()))
    if len(v_values) > 1:
        str_detail = ", ".join(f"{k}={v}" for k, v in sorted(js_lengths.items()))
        raise Hdf5ProfileError(f"必需流长度不一致（阻断级）：{str_detail}")
    n_frames = v_values[0] if v_values else 0
    if n_frames <= 0:
        raise Hdf5ProfileError("episode 为空（必需流行数为 0）")
    v_warnings: List[str] = []
    if "episode_len" in handle.attrs:
        try:
            n_declared = int(handle.attrs["episode_len"])
        except (TypeError, ValueError):
            n_declared = -1
        if n_declared != n_frames:
            v_warnings.append(
                f"attributes episode_len={n_declared} 与实际行数 {n_frames} 不一致，以实际行数为准")
    return n_frames, v_warnings


def _monotonic_check(arr_ms: np.ndarray, str_source: str) -> None:
    """断言时间戳严格递增。

    Args:
        arr_ms: 毫秒时间轴。
        str_source: 数据源描述，用于报错定位。

    Raises:
        Hdf5ProfileError: 存在重复或倒退，报错指出首个异常位置。
    """
    arr_diff = np.diff(arr_ms)
    if arr_diff.size and not bool(np.all(arr_diff > 0)):
        n_bad = int(np.argmax(~(arr_diff > 0)))
        raise Hdf5ProfileError(
            f"{str_source} 时间戳非严格递增（首个异常位于第 {n_bad + 1}→{n_bad + 2} 帧）")


def frame_time_ms(handle, str_profile: str, n_frames: int) -> Tuple[np.ndarray, Dict]:
    """按版本注册表取原始毫秒时间轴，同时给出 provenance 片段。

    Args:
        handle: 文件对象。
        str_profile: 版本注册表键。
        n_frames: 帧数。

    Returns:
        `(frame_time_ms, provenance 片段)`。

    Raises:
        Hdf5ProfileError: 时间源缺失、行数不足、时间戳非严格递增，或版本未登记可用替代源。

    Note:
        canonical 路径读对齐键 `observations/timestamps`，并把 `state_timestamps` 与
        `state_time_offset_ms` 的同步统计写进 provenance。non_canonical 路径按注册表登记的
        替代源重建，显式标记为非规范时间轴，并附误差上界。
    """
    js_profile = PROFILES[str_profile]
    v_warnings: List[str] = []

    str_align = js_profile.get("align_key")
    if str_align:
        _require_dataset(handle, str_align)
        arr_all = np.asarray(handle[str_align][:], dtype=np.float64).reshape(-1)
        if arr_all.size < n_frames:
            raise Hdf5ProfileError(f"{str_align} 行数 {arr_all.size} 少于帧数 {n_frames}")
        arr_ms = arr_all[:n_frames].copy()
        _monotonic_check(arr_ms, str_align)
        js_prov: Dict = {
            "time_axis": k_time_axis_canonical,
            "align_key": str_align,
            "time_unit_source": "ms",
            "sync_tolerance_ms": k_sync_tolerance_ms,
        }
        str_state_ts = js_profile.get("state_timestamps")
        str_offset = js_profile.get("state_time_offset_ms")
        if str_state_ts and str_state_ts in handle:
            arr_state = np.asarray(handle[str_state_ts][:n_frames], dtype=np.float64)
            js_prov["state_timestamps_present"] = True
            if str_offset and str_offset in handle:
                arr_offset = np.asarray(handle[str_offset][:n_frames], dtype=np.float64)
                js_prov["state_time_offset_ms"] = {
                    "min": float(np.min(arr_offset)),
                    "max": float(np.max(arr_offset)),
                    "max_abs": float(np.max(np.abs(arr_offset))),
                }
                if float(np.max(np.abs(arr_offset))) > k_sync_tolerance_ms:
                    v_warnings.append(
                        "state_time_offset_ms 超出采集端同步窗 "
                        f"±{k_sync_tolerance_ms:g} ms（最大 {float(np.max(np.abs(arr_offset))):.1f} ms）")
            else:
                js_prov["state_time_offset_ms"] = None
            # 同步证据自洽性：state_timestamps - 对齐键 应等于声明的 offset（若有）。
            arr_derived = arr_state - arr_ms
            f_derived_max_abs = float(np.max(np.abs(arr_derived)))
            js_prov["derived_state_offset_ms"] = {
                "min": float(np.min(arr_derived)), "max": float(np.max(arr_derived)),
                "max_abs": f_derived_max_abs}
            # 实际错位同样要过同步窗：只校验声明值会放过"图像时间轴正常、状态时戳晚
            # 1000ms、声明 offset 全 0"这类录制。此处记告警 + provenance 标记，
            # 判定由 QC 的 R15 用同一窗口做（§8.5）。
            if f_derived_max_abs > k_sync_tolerance_ms:
                js_prov["derived_state_offset_ms"]["exceeds_window"] = True
                v_warnings.append(
                    "state_timestamps 与对齐键的实际偏差超出同步窗 "
                    f"±{k_sync_tolerance_ms:g} ms（实际最大 {f_derived_max_abs:.1f} ms）")
            if str_offset and str_offset in handle:
                f_declared = float(np.max(np.abs(arr_offset)))
                if abs(f_derived_max_abs - f_declared) > k_sync_tolerance_ms:
                    v_warnings.append(
                        "声明的 state_time_offset_ms 与实际偏差不一致（声明最大 "
                        f"{f_declared:.1f} ms，实际最大 {f_derived_max_abs:.1f} ms）")
        else:
            js_prov["state_timestamps_present"] = False
        if v_warnings:
            js_prov["warnings"] = list(v_warnings)
        return arr_ms, js_prov

    # ---- 替代源（仅当该版本没有对齐键；§4.2）
    tuple_sources: Sequence[str] = js_profile.get("substitute_source") or ()
    if len(tuple_sources) != 2:
        raise Hdf5ProfileError(f"版本 {str_profile} 未登记可用的替代时间源")
    str_time_key, str_age_key = tuple_sources
    _require_dataset(handle, str_time_key)
    _require_dataset(handle, str_age_key)
    arr_time = np.asarray(handle[str_time_key][:n_frames], dtype=np.float64).reshape(-1)
    arr_age = np.asarray(handle[str_age_key][:n_frames], dtype=np.float64).reshape(-1)
    if arr_time.size < n_frames or arr_age.size < n_frames:
        raise Hdf5ProfileError(f"替代时间源行数不足：{str_time_key}={arr_time.size}、"
                               f"{str_age_key}={arr_age.size}，帧数 {n_frames}")
    arr_ms = (arr_time[:n_frames] + arr_age[:n_frames]).copy()
    _monotonic_check(arr_ms, f"{str_time_key}+{str_age_key}")
    f_age_max_abs = float(np.max(np.abs(arr_age[:n_frames]))) if n_frames else 0.0
    js_prov = {
        "time_axis": k_time_axis_non_canonical,
        "substitute_source": list(tuple_sources),
        "substitute_note": js_profile.get("substitute_note", ""),
        "time_unit_source": "ms",
        # 误差上界：替代源是"匹配到的力采样时刻 + 观测−力偏差"，偏差绝对值即上界。
        "error_bound_ms": f_age_max_abs,
        "sync_tolerance_ms": k_sync_tolerance_ms,
        "warnings": [
            "该采集器版本没有对齐键，帧时间轴按注册表登记的替代源重建（非规范时间轴，"
            "QC 按 R21 视为时间基准待人工确认）"
        ],
    }
    return arr_ms, js_prov


def frame_time_us(arr_ms: np.ndarray) -> np.ndarray:
    """毫秒时间轴换算成自 episode 起点计的整数微秒。

    Args:
        arr_ms: 毫秒时间轴。

    Returns:
        int64 微秒数组，首帧归零。

    Raises:
        Hdf5ProfileError: 时间轴为空。

    Note:
        不用浮点秒（§4.2）：浮点秒在长 episode 上会累积舍入误差。
    """
    arr = np.asarray(arr_ms, dtype=np.float64).reshape(-1)
    if arr.size == 0:
        raise Hdf5ProfileError("时间轴为空")
    return np.round((arr - arr[0]) * 1000.0).astype(np.int64)


def timeline_stats(arr_ms: np.ndarray, f_fps: float) -> Dict[str, float]:
    """算时间轴统计，供报告使用。

    Args:
        arr_ms: 毫秒时间轴。
        f_fps: 标称帧率。

    Returns:
        统计字典：帧数、跨度、等效频率、逐间隔与累计的最大偏差、最小与最大间隔；
        少于 2 帧时各项为 0。
    """
    arr = np.asarray(arr_ms, dtype=np.float64).reshape(-1)
    if arr.size < 2:
        return {"frames": int(arr.size), "span_seconds": 0.0, "effective_hz": 0.0,
                "max_deviation_ms": 0.0, "min_gap_ms": 0.0, "max_gap_ms": 0.0}
    arr_rel = arr - arr[0]
    arr_ideal = np.arange(arr.size, dtype=np.float64) * (1000.0 / f_fps)
    arr_gap = np.diff(arr_rel)
    return {
        "frames": int(arr.size),
        "span_seconds": float(arr_rel[-1] / 1000.0),
        "effective_hz": float((arr.size - 1) / (arr_rel[-1] / 1000.0)),
        # 逐间隔偏差：与本样本的规格「真实间隔 15–59 ms、与理想 33.333 ms 网格最大偏差 25.7 ms」同口径
        "max_interval_deviation_ms": float(np.max(np.abs(arr_gap - 1000.0 / f_fps))),
        # 累计偏差：均值区间与理想网格不等时随帧数线性增长（本样本 ≈56 ms），报告里两者都留
        "max_deviation_ms": float(np.max(np.abs(arr_rel - arr_ideal))),
        "min_gap_ms": float(np.min(arr_gap)),
        "max_gap_ms": float(np.max(arr_gap)),
    }


# ---------------------------------------------------------------- 16 维与夹爪（§4.0）


def clamp01(arr_values: np.ndarray) -> np.ndarray:
    """把数组裁剪到 [0,1]。

    Args:
        arr_values: 输入数组。

    Returns:
        float64 数组，元素限在 [0,1]。
    """
    return np.clip(np.asarray(arr_values, dtype=np.float64), 0.0, 1.0)


def gripper_from_feedback(arr_hand_feedback: np.ndarray) -> np.ndarray:
    """按 CR1 约定把夹爪反馈换算成开度：`1 - clamp(hand_feedback/1000, 0, 1)`。

    Args:
        arr_hand_feedback: 夹爪反馈原始值，量程 0–1000。

    Returns:
        归一化开度，1 表示张开。
    """
    return 1.0 - clamp01(np.asarray(arr_hand_feedback, dtype=np.float64) / k_gripper_feedback_scale)


def gripper_from_grip(arr_grip: np.ndarray) -> np.ndarray:
    """按 CR1 约定把抓取指令换算成开度：`1 - clamp(grip, 0, 1)`。

    Args:
        arr_grip: 抓取指令，已归一化到 0–1。

    Returns:
        归一化开度，1 表示张开。
    """
    return 1.0 - clamp01(arr_grip)


def split_state_16(arr_state: np.ndarray) -> Dict[str, np.ndarray]:
    """按权威顺序切分 16 维状态/动作。

    Args:
        arr_state: 形状为 `(N, 16)` 的数组。

    Returns:
        含 `left_arm`、`left_gripper`、`right_arm`、`right_gripper` 的字典。

    Raises:
        Hdf5ProfileError: 形状不是 `(N, 16)`。

    Note:
        顺序为左臂 7 加左夹爪 1 加右臂 7 加右夹爪 1；颈、腰、腿不在本协议内。
    """
    arr = np.asarray(arr_state, dtype=np.float64)
    if arr.ndim != 2 or arr.shape[1] != k_state_dim:
        raise Hdf5ProfileError(f"状态/动作维度应为 (N,{k_state_dim})，实际 {arr.shape}")
    return {
        "left_arm": arr[:, k_left_arm[0]:k_left_arm[1]],
        "left_gripper": arr[:, k_left_gripper],
        "right_arm": arr[:, k_right_arm[0]:k_right_arm[1]],
        "right_gripper": arr[:, k_right_gripper],
    }


def validate_gripper_range(js_split: Dict[str, np.ndarray], str_name: str) -> List[str]:
    """校验夹爪通道落在 [0,1]（CR1 归一化），越界即数据不可解释。

    Args:
        js_split: `split_state_16` 的切分结果。
        str_name: 数据源名，用于报错定位。

    Returns:
        每路的取值范围描述，作为非阻断告警。

    Raises:
        Hdf5ProfileError: 含非有限值，或超出一侧容差。

    Note:
        非有限值必须先拦下：min/max 对 NaN 恒为 NaN，`NaN < -1e-6` 与 `NaN > 1+1e-6` 都为
        False，全 NaN 的 qpos 会静默通过范围检查，下游把 NaN 当满分。NaN 不是越界，而是
        数据不可解释，同样阻断。
    """
    v_warnings: List[str] = []
    for str_key in ("left_gripper", "right_gripper"):
        arr = np.asarray(js_split[str_key], dtype=np.float64)
        if arr.size and not bool(np.all(np.isfinite(arr))):
            n_bad = int(np.count_nonzero(~np.isfinite(arr)))
            raise Hdf5ProfileError(
                f"{str_name} 的 {str_key} 含 {n_bad} 个非有限值（NaN/Inf），数据不可解释")
        f_min = float(np.min(arr)) if arr.size else 0.0
        f_max = float(np.max(arr)) if arr.size else 0.0
        if f_min < -1e-6 or f_max > 1.0 + 1e-6:
            raise Hdf5ProfileError(
                f"{str_name} 的 {str_key} 超出 CR1 归一化范围 [0,1]：min={f_min:.4f} max={f_max:.4f}")
        v_warnings.append(f"{str_name}.{str_key} ∈ [{f_min:.3f}, {f_max:.3f}]")
    return v_warnings


def validate_finite(arr_values: np.ndarray, str_name: str) -> None:
    """校验数值序列全部有限，含 NaN/Inf 即阻断。

    Args:
        arr_values: 待校验数组。
        str_name: 数据源名，用于报错定位。

    Raises:
        Hdf5ProfileError: 含非有限值。

    Note:
        范围检查只覆盖夹爪两路，手臂关节的 NaN 同样不可解释，必须在转换闸门统一拦下，
        不能让它流进 LeRobot 产物、再到 QC 里被 clamp 误判为满分。
    """
    arr = np.asarray(arr_values, dtype=np.float64)
    if arr.size and not bool(np.all(np.isfinite(arr))):
        n_bad = int(np.count_nonzero(~np.isfinite(arr)))
        raise Hdf5ProfileError(f"{str_name} 含 {n_bad} 个非有限值（NaN/Inf），数据不可解释")



def check_required_datasets(handle, str_profile: str) -> List[str]:
    """检查必需数据集与版本声明一致。

    Args:
        handle: 文件对象。
        str_profile: 版本注册表键。

    Returns:
        非阻断告警列表，例如版本未登记却存在力数据。

    Raises:
        Hdf5ProfileError: 必需数据集或相机缺失，或声明有力的版本缺少力数据。
    """
    js_profile = PROFILES[str_profile]
    for str_path in k_required_streams:
        _require_dataset(handle, str_path)
    if "observations/images" in handle:
        v_cameras = [k for k in handle["observations/images"].keys() if not k.endswith("_len")]
        if not v_cameras:
            raise Hdf5ProfileError("observations/images 下没有任何相机")
    else:
        raise Hdf5ProfileError("缺少 observations/images（视频引用失效/无图像）")

    v_warnings: List[str] = []
    b_force_expected = bool(js_profile.get("has_force"))
    b_force_present = "force_sensor_100hz/data" in handle
    if b_force_present and not b_force_expected:
        v_warnings.append(f"版本 {str_profile} 未登记传感器力数据，但文件里存在 "
                          "force_sensor_100hz/data（按存在处理并记入报告）")
    if b_force_expected and not b_force_present:
        raise Hdf5ProfileError(f"版本 {str_profile} 声明有力传感器，但缺少 force_sensor_100hz/data")
    if js_profile.get("requires_collection_mode") and "observations/collection_mode" not in handle:
        raise Hdf5ProfileError("契约 v1 要求显式 collection_mode，缺失")
    return v_warnings


def read_episode_metadata(handle) -> Dict:
    """读采集端 attributes 的 result、sim 与 fps（§4.3 已决映射）。

    Args:
        handle: 文件对象。

    Returns:
        含 `result_raw`、`sim`、`fps` 与 `outcome_source` 的字典；fps 不可解析时为 None。
    """
    js_out: Dict = {
        "result_raw": _attr_text(handle, "result"),
        "sim": bool(handle.attrs.get("sim", False)) if "sim" in handle.attrs else False,
        "fps": None,
        "outcome_source": "recorder",
    }
    str_fps = _attr_text(handle, "fps")
    if str_fps is not None:
        try:
            js_out["fps"] = float(str_fps)
        except ValueError:
            js_out["fps"] = None
    return js_out
