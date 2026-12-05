"""Manifest 构造与本地校验，契约见 docs/store-design.md §2.2。

- 服务端是最终裁判；这里只做尽早失败，避免把明显不合法的清单发出去。
- 结构：``metadata`` 对象加 ``entries`` 数组，条目只允许 path / role / blob_id。
- role 仅允许 raw / annotation / auxiliary。
- 路径集合必须通过 ``check_manifest_path_set``：禁止重复、越界与非法段。
"""

from __future__ import annotations

import json
from typing import Any, Iterable, Optional

from .errors import SpInvalidManifestError, SpLocalPathError
from .paths import check_manifest_path_set

k_valid_roles = ("raw", "annotation", "auxiliary")


def validate_manifest(js_manifest: Any) -> None:
    """校验 metadata / entries 结构、role 取值与全部路径。

    Args:
        js_manifest: 待校验的清单对象，通常是 dict。

    Raises:
        SpInvalidManifestError: 结构缺失、字段类型不符、role 非法或路径集合不合法。

    Note:
        校验顺序固定：结构 → 字段类型 → role → 路径；先报结构错误，
        避免用路径错误掩盖真正的契约问题。
    """

    if not isinstance(js_manifest, dict):
        raise SpInvalidManifestError("Manifest 必须是 JSON 对象")
    js_metadata = js_manifest.get("metadata")
    if not isinstance(js_metadata, dict):
        raise SpInvalidManifestError("Manifest 缺少 metadata 对象")
    for str_field in ("device", "task"):
        js_value = js_metadata.get(str_field)
        if js_value is not None and not isinstance(js_value, str):
            raise SpInvalidManifestError(f"metadata.{str_field} 必须是字符串或 null")
    js_captured_at = js_metadata.get("captured_at")
    if js_captured_at is not None and not isinstance(js_captured_at, str):
        raise SpInvalidManifestError("metadata.captured_at 必须是字符串或 null")
    js_tags = js_metadata.get("tags", {})
    if not isinstance(js_tags, dict):
        raise SpInvalidManifestError("metadata.tags 必须是对象")
    for str_key, str_value in js_tags.items():
        if not isinstance(str_key, str) or not isinstance(str_value, str):
            raise SpInvalidManifestError("metadata.tags 的键和值都必须是字符串")

    v_entries = js_manifest.get("entries")
    if not isinstance(v_entries, list):
        raise SpInvalidManifestError("Manifest 缺少 entries 数组")
    v_paths: list[str] = []
    for js_entry in v_entries:
        if not isinstance(js_entry, dict):
            raise SpInvalidManifestError("Manifest 条目必须是对象")
        str_role = js_entry.get("role")
        if str_role not in k_valid_roles:
            raise SpInvalidManifestError(f"role 只允许 {', '.join(k_valid_roles)}，收到 {str_role!r}")
        if not isinstance(js_entry.get("blob_id"), str) or not js_entry.get("blob_id"):
            raise SpInvalidManifestError("Manifest 条目缺少 blob_id")
        try:
            v_paths.append(str(js_entry["path"]))
        except KeyError as exc:
            raise SpInvalidManifestError("Manifest 条目缺少 path") from exc
    try:
        check_manifest_path_set(v_paths)
    except SpLocalPathError as exc:
        raise SpInvalidManifestError(str(exc.str_message)) from exc


def manifest_entries(js_manifest: dict) -> list[dict]:
    """返回条目列表的浅拷贝。

    Args:
        js_manifest: 清单对象；缺失或非 dict 时按空清单处理。

    Returns:
        条目 dict 的副本列表；不补全缺失字段，由调用方决定如何处理。

    Note:
        只过滤非 dict 条目，不修改原清单，避免调用方之间互相污染。
    """

    if not isinstance(js_manifest, dict):
        return []
    return [dict(js_entry) for js_entry in (js_manifest.get("entries") or ()) if isinstance(js_entry, dict)]


def build_manifest(
    v_entries: Iterable[dict],
    opt_device: Optional[str] = None,
    opt_task: Optional[str] = None,
    opt_captured_at: Optional[str] = None,
    opt_tags: Optional[dict] = None,
) -> dict:
    """按契约组装 Manifest，并在返回前做一次本地校验。

    Args:
        v_entries: 条目可迭代对象，至少包含 path / role / blob_id。
        opt_device: 采集设备名，可为 None。
        opt_task: 任务名，可为 None。
        opt_captured_at: 采集时间（RFC3339），可为 None。
        opt_tags: 标签字典，键值均为字符串。

    Returns:
        规范化后的清单 dict，条目只保留 path / role / blob_id 三个字段。

    Raises:
        SpInvalidManifestError: 组装结果未通过 ``validate_manifest``。

    Note:
        ``metadata`` 的四个字段始终写出（可为 None），保持跨客户端字节级可比。
    """

    v_built = [
        {"path": str(js_entry["path"]), "role": str(js_entry["role"]), "blob_id": str(js_entry["blob_id"])}
        for js_entry in v_entries
    ]
    js_manifest = {
        "metadata": {
            "device": opt_device,
            "task": opt_task,
            "captured_at": opt_captured_at,
            "tags": dict(opt_tags or {}),
        },
        "entries": v_built,
    }
    validate_manifest(js_manifest)
    return js_manifest


def canonical_manifest_json(js_manifest: dict) -> str:
    """生成键排序、紧凑分隔的规范 JSON。

    Args:
        js_manifest: 清单对象。

    Returns:
        稳定字节序的 JSON 文本。

    Note:
        仅用于本地比较与缓存键；服务端 digest 以服务端规范化结果为准。
    """

    return json.dumps(js_manifest, sort_keys=True, separators=(",", ":"), ensure_ascii=False)