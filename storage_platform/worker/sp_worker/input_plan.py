"""两阶段输入计划：预算/超时配置与父进程侧校验。

- 契约见 docs/ai-annotation-qc-input-plan.md：规划子进程只能引用固定 Manifest 里已有的
  条目，父进程必须逐项核对集号、路径、大小与摘要，再把计划交给下载。
- 本模块只做纯校验与配置读取：不读文件、不访问网络、不改输入；任何不合法都以
  `InputPlanError` 失败，任务按 QC_FAILED 处理，不降级为全量下载。
- 预算与超时来自环境变量（默认值见下），非法取值按配置错误失败，不用默认值兜底：
  静默换一个预算会让同一任务在不同主机上行为不同。
"""

from __future__ import annotations

import os
from typing import Any, Dict, Iterable, List, Optional, Set

from .converters import ConverterError

# 计划条目数上限：目标集只有 1 个 data parquet + 1–3 路相机视频，64 足够覆盖
# 共享文件与后续扩展。
k_env_max_plan_items = "SP_QC_MAX_PLAN_ITEMS"
k_default_max_plan_items = 64
# phase-A 与计划合计的下载字节上限；超过即失败，不抽样。
k_env_max_download_bytes = "SP_QC_MAX_DOWNLOAD_BYTES"
k_default_max_download_bytes = 2 * 1024 * 1024 * 1024
# 规划子进程硬超时；规划只读元数据，远小于转换超时。
k_env_plan_timeout_seconds = "SP_QC_PLAN_TIMEOUT_SECONDS"
k_default_plan_timeout_seconds = 120.0

k_kind_parquet = "parquet"
k_kind_video = "video"
k_plan_kinds = (k_kind_parquet, k_kind_video)


class InputPlanError(ConverterError):
    """输入计划不合法或规划失败：任务按失败处理，不降级为全量下载。"""


def _read_positive_int(map_env: Dict[str, str], str_name: str, n_default: int) -> int:
    """读正整数环境变量；未设置取默认值，非法值失败。

    Args:
        map_env: 环境变量映射。
        str_name: 变量名。
        n_default: 未设置时的默认值。

    Returns:
        正整数。

    Raises:
        InputPlanError: 取值不是正整数。
    """
    str_raw = str(map_env.get(str_name) or "").strip()
    if not str_raw:
        return int(n_default)
    try:
        n_value = int(str_raw)
    except (TypeError, ValueError) as exc:
        raise InputPlanError(f"{str_name} 必须是正整数：{str_raw!r}") from exc
    if n_value <= 0:
        raise InputPlanError(f"{str_name} 必须大于 0：{n_value}")
    return n_value


def _read_positive_float(map_env: Dict[str, str], str_name: str,
                         d_default: float) -> float:
    """读正数浮点环境变量；未设置取默认值，非法值失败。"""
    str_raw = str(map_env.get(str_name) or "").strip()
    if not str_raw:
        return float(d_default)
    try:
        d_value = float(str_raw)
    except (TypeError, ValueError) as exc:
        raise InputPlanError(f"{str_name} 必须是正数：{str_raw!r}") from exc
    if not d_value > 0:
        raise InputPlanError(f"{str_name} 必须大于 0：{d_value}")
    return d_value


def plan_limits(env: Optional[Dict[str, str]] = None) -> Dict[str, Any]:
    """读取本次规划与下载的限额。

    Args:
        env: 环境变量映射；None 读 `os.environ`。单测可传字典注入。

    Returns:
        `{"max_items": int, "max_bytes": int, "timeout_seconds": float}`。

    Raises:
        InputPlanError: 任一环境变量取值非法。

    Note:
        每次任务重新读取：部署方调整限额不需要重启 Worker，非法值让任务立即失败，
        不以默认值继续。
    """
    map_env = dict(os.environ) if env is None else dict(env)
    return {
        "max_items": _read_positive_int(map_env, k_env_max_plan_items,
                                        k_default_max_plan_items),
        "max_bytes": _read_positive_int(map_env, k_env_max_download_bytes,
                                        k_default_max_download_bytes),
        "timeout_seconds": _read_positive_float(map_env, k_env_plan_timeout_seconds,
                                                k_default_plan_timeout_seconds),
    }


def _camera_features(js_config: Any) -> Set[str]:
    """取冻结配置里相机的视频特征名集合；缺失或旧契约返回空集合。"""
    try:
        from qc import config_contract
    except ImportError:
        return set()
    js_layout = config_contract.layout_of(js_config)
    v_cameras = js_layout.get("cameras")
    if not isinstance(v_cameras, list):
        return set()
    set_features: Set[str] = set()
    for js_camera in v_cameras:
        if not isinstance(js_camera, dict):
            continue
        str_feature = str(js_camera.get("feature") or "").strip()
        if str_feature:
            set_features.add(str_feature)
    return set_features


def _require_plain_int(v_value: Any, str_where: str) -> int:
    """要求非负整数（布尔不算整数），否则失败。"""
    if isinstance(v_value, bool) or not isinstance(v_value, int):
        raise InputPlanError(f"{str_where} 必须是非负整数：{v_value!r}")
    if v_value < 0:
        raise InputPlanError(f"{str_where} 不能为负：{v_value}")
    return int(v_value)


def _validate_path(str_path: Any, str_where: str) -> str:
    """校验计划路径：非空相对路径，拒绝 URL、绝对路径与 `..` 段。

    Args:
        str_path: 计划条目里的路径。
        str_where: 错误信息里的定位。

    Returns:
        原路径字符串；后续按它与 Manifest 精确匹配，不做规范化。

    Raises:
        InputPlanError: 路径为空、含协议前缀、是绝对路径或含 `..` 段。
    """
    if not isinstance(str_path, str) or not str_path.strip():
        raise InputPlanError(f"{str_where} 缺少非空 path")
    if "://" in str_path:
        raise InputPlanError(f"{str_where} 不允许 URL：{str_path!r}")
    if str_path.startswith(("/", "\\")):
        raise InputPlanError(f"{str_where} 不允许绝对路径：{str_path!r}")
    if ".." in str_path.split("/"):
        raise InputPlanError(f"{str_where} 不允许包含 '..'：{str_path!r}")
    return str_path


def validate_plan(v_entries: Iterable[Dict[str, Any]], js_plan: Any,
                  n_target_episode: int, js_config: Any,
                  js_limits: Optional[Dict[str, Any]] = None) -> None:
    """校验规划子进程输出的计划，通过才允许父进程下载。

    Args:
        v_entries: 源版本 Manifest 条目（父进程已固定）。
        js_plan: 规划结果：`{episode_index, items, insufficient}`。
        n_target_episode: 任务唯一目标 episode。
        js_config: 任务冻结的配置正文；缺失或旧契约时为空对象/None，此时不允许视频条目。
        js_limits: `plan_limits` 的结果；None 时取默认限额。

    Raises:
        InputPlanError: 集号不符、条目结构非法、路径未登记或绝对/含 `..`/URL、
            大小或摘要与 Manifest 不一致、类型非法、视频特征不在配置内、区间非法、
            条目重复，或超过条数/字节预算。

    Note:
        - 校验只认 Manifest 的精确路径字符串，不做规范化：`./a` 与 `a` 是不同条目，
          规范化可能把未登记路径洗白成已登记条目。
        - 摘要比较只统一大小写（服务端存小写十六进制），数值必须逐字相等。
        - 视频的 `range_us` 是解码窗口，不承诺按字节下载该段：MP4 可跨集共享。
        - `insufficient` 只校验形状；无法定位的流由执行阶段写入覆盖与训练阻断。
    """
    if not isinstance(js_plan, dict):
        raise InputPlanError(f"输入计划必须是对象：{type(js_plan).__name__}")
    n_episode = js_plan.get("episode_index")
    if isinstance(n_episode, bool) or not isinstance(n_episode, int):
        raise InputPlanError(f"输入计划 episode_index 必须是整数：{n_episode!r}")
    if n_episode != int(n_target_episode):
        raise InputPlanError(
            f"输入计划目标集 {n_episode} 与任务 episode {int(n_target_episode)} 不一致")

    v_limits = dict(js_limits or {})
    n_max_items = int(v_limits.get("max_items") or k_default_max_plan_items)
    n_max_bytes = int(v_limits.get("max_bytes") or k_default_max_download_bytes)

    v_items = js_plan.get("items")
    if not isinstance(v_items, list):
        raise InputPlanError("输入计划 items 必须是数组")
    if len(v_items) > n_max_items:
        raise InputPlanError(
            f"输入计划条目数 {len(v_items)} 超过上限 {n_max_items}")

    map_entries = {str(js_entry.get("path") or ""): js_entry
                   for js_entry in v_entries or () if isinstance(js_entry, dict)}
    set_features = _camera_features(js_config)
    set_paths: Set[str] = set()
    n_total_bytes = 0
    for n_index, js_item in enumerate(v_items):
        str_where = f"items[{n_index}]"
        if not isinstance(js_item, dict):
            raise InputPlanError(f"{str_where} 必须是对象")
        str_path = _validate_path(js_item.get("path"), str_where)
        js_entry = map_entries.get(str_path)
        if js_entry is None:
            raise InputPlanError(f"{str_where} 路径不在 Manifest：{str_path!r}")
        if str_path in set_paths:
            raise InputPlanError(f"{str_where} 重复引用同一路径：{str_path!r}")
        set_paths.add(str_path)

        n_size = _require_plain_int(js_item.get("size"), f"{str_where}.size")
        try:
            n_manifest_size = int(js_entry.get("size"))
        except (TypeError, ValueError) as exc:
            raise InputPlanError(
                f"{str_where} 的 Manifest 条目缺少 size：{str_path!r}") from exc
        if n_size != n_manifest_size:
            raise InputPlanError(
                f"{str_where} 大小 {n_size} 与 Manifest {n_manifest_size} 不一致")
        str_sha = js_item.get("sha256")
        str_manifest_sha = str(js_entry.get("sha256") or "")
        if not isinstance(str_sha, str) or not str_sha.strip() or not str_manifest_sha:
            raise InputPlanError(f"{str_where} 缺少可核对的 sha256：{str_path!r}")
        if str_sha.strip().lower() != str_manifest_sha.lower():
            raise InputPlanError(
                f"{str_where} sha256 与 Manifest 不一致：{str_path!r}")

        str_kind = js_item.get("kind")
        if str_kind not in k_plan_kinds:
            raise InputPlanError(f"{str_where} kind 非法：{str_kind!r}")
        if str_kind == k_kind_video:
            str_feature = js_item.get("feature")
            if not isinstance(str_feature, str) or not str_feature.strip():
                raise InputPlanError(f"{str_where} 视频条目缺少 feature")
            if str_feature not in set_features:
                raise InputPlanError(
                    f"{str_where} feature 不在冻结配置 cameras：{str_feature!r}")
            v_range = js_item.get("range_us")
            if not isinstance(v_range, (list, tuple)) or len(v_range) != 2:
                raise InputPlanError(f"{str_where} 视频条目缺少 range_us 区间")
            n_start = _require_plain_int(v_range[0], f"{str_where}.range_us[0]")
            n_end = _require_plain_int(v_range[1], f"{str_where}.range_us[1]")
            if n_start >= n_end:
                raise InputPlanError(
                    f"{str_where} range_us 起点必须小于止点：{[n_start, n_end]}")
        elif js_item.get("range_us") is not None:
            raise InputPlanError(f"{str_where} parquet 条目的 range_us 必须为 null")
        n_total_bytes += n_size
    if n_total_bytes > n_max_bytes:
        raise InputPlanError(
            f"输入计划 {n_total_bytes} 字节超过下载上限 {n_max_bytes}")

    v_insufficient = js_plan.get("insufficient")
    if not isinstance(v_insufficient, list):
        raise InputPlanError("输入计划 insufficient 必须是数组")
    for n_index, js_item in enumerate(v_insufficient):
        str_where = f"insufficient[{n_index}]"
        if not isinstance(js_item, dict):
            raise InputPlanError(f"{str_where} 必须是对象")
        for str_field in ("stream", "code", "reason"):
            if not isinstance(js_item.get(str_field), str):
                raise InputPlanError(f"{str_where}.{str_field} 必须是字符串")
        if not str(js_item["stream"]).strip() or not str(js_item["code"]).strip():
            raise InputPlanError(f"{str_where} 缺少非空 stream 或 code")


def planned_entries(v_entries: Iterable[Dict[str, Any]],
                    js_plan: Dict[str, Any]) -> List[Dict[str, Any]]:
    """把已校验的计划条目映射回 Manifest 条目，按路径去重。

    Args:
        v_entries: 源版本 Manifest 条目。
        js_plan: 已通过 `validate_plan` 的计划。

    Returns:
        Manifest 条目列表，保持计划顺序且每个 path 只出现一次。

    Note:
        计划里同一路径已在父进程下载过时，调用方按路径过滤；本函数只做映射，
        不判断文件是否已存在。
    """
    map_entries = {str(js_entry.get("path") or ""): js_entry
                   for js_entry in v_entries or () if isinstance(js_entry, dict)}
    v_out: List[Dict[str, Any]] = []
    set_paths: Set[str] = set()
    for js_item in js_plan.get("items") or ():
        str_path = str(js_item.get("path") or "")
        if not str_path or str_path in set_paths:
            continue
        js_entry = map_entries.get(str_path)
        if js_entry is None:
            raise InputPlanError(f"输入计划路径不在 Manifest：{str_path!r}")
        set_paths.add(str_path)
        v_out.append(js_entry)
    return v_out
