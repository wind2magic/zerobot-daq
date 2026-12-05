"""QC 报告问题分块（契约见 docs/ai-annotation-qc-issues-chunking.md）。

- 单份报告受 4 MiB 读取上限约束：问题数 >300 或规范化 JSON >1 MiB 时，把问题写进
  `qc/issues/<集号>/index.json` 与 `part-NNN.json`，报告主文只留 `issues=[]` 与
  `issues_ref`；未触发时保持内联数组，旧读取方不受影响。
- 触发判断按紧凑 JSON（`ensure_ascii=False, separators=(",", ":")`）字节数；写盘文本
  用缩进 1 的 JSON 并补换行，摘要/大小按写盘文本计算。两者口径不同，注释与常量分开，
  不能互相替代：同一个问题集合在两种口径下的字节数不同。
- 分片每片最多 300 条或 1 MiB（先到为准，至少 1 条），保持原始顺序，不重排、不去重。
- 上限按契约 §2：单文件 ≤4 MiB、问题附件合计 ≤16 MiB；超限抛 `ValueError`
  （上层转 QC_FAILED），不截断。
- 路径一律包内相对路径；本模块只做纯数据构造，不写文件、不访问网络。
"""

from __future__ import annotations

import hashlib
import json
from typing import Any, Dict, List, Sequence, Tuple

from .evidence import evidence_text, safe_attachment_path

k_schema_version = 1

# 触发阈值：问题数严格大于 300，或紧凑 JSON 字节数严格大于 1 MiB。
k_chunk_threshold_count = 300
k_chunk_threshold_bytes = 1 * 1024 * 1024
# 分片上限：每片最多 300 条或 1 MiB（写盘文本口径），先到为准。
k_part_max_items = 300
k_part_max_bytes = 1 * 1024 * 1024
# 文件与合计上限（与证据附件同一口径）。
k_max_file_bytes = 4 * 1024 * 1024
k_max_total_bytes = 16 * 1024 * 1024


def _compact_json_bytes(js_value: Any) -> int:
    """计算紧凑 JSON 的 UTF-8 字节数（只用于触发判断）。

    Args:
        js_value: 待序列化对象。

    Returns:
        紧凑 JSON 文本的 UTF-8 字节数。

    Raises:
        ValueError: 对象无法序列化为 JSON。

    Note:
        触发判断用紧凑口径：不受缩进与换行影响，同一问题集合在任何主机上判定一致。
        写盘文本的摘要与大小另按缩进文本计算，两者不能混用。
    """
    try:
        str_text = json.dumps(js_value, ensure_ascii=False, separators=(",", ":"))
    except (TypeError, ValueError) as exc:
        raise ValueError(f"问题集合无法序列化为 JSON：{exc}") from exc
    return len(str_text.encode("utf-8"))


def needs_chunk(v_issues: Any, js_config: Any = None) -> bool:
    """判断问题集合是否需要分块。

    Args:
        v_issues: 已序列化的问题列表；None 或空列表表示没有问题。
        js_config: 冻结配置；当前契约没有可调阈值，保留形参以对齐调用方。

    Returns:
        True 表示问题数 >300 或紧凑 JSON >1 MiB。

    Raises:
        ValueError: 问题集合不是列表/元组，或含无法序列化的对象。

    Note:
        阈值固定且确定性：同一输入重复执行得到同一结论，不读取环境变量。
    """
    if v_issues is None:
        return False
    if isinstance(v_issues, (str, bytes)) or not isinstance(v_issues, (list, tuple)):
        raise ValueError(f"问题集合必须是列表：{type(v_issues).__name__}")
    if len(v_issues) > k_chunk_threshold_count:
        return True
    if not v_issues:
        return False
    return _compact_json_bytes(list(v_issues)) > k_chunk_threshold_bytes


def _part_body(n_episode: int, n_part_index: int,
               v_issues: Sequence[Dict[str, Any]]) -> Dict[str, Any]:
    """构造一个问题分片的正文。"""
    return {"schema_version": k_schema_version, "episode_index": n_episode,
            "part_index": n_part_index, "issues": list(v_issues)}


def _make_attachment(str_path: str, str_text: str) -> Dict[str, Any]:
    """构造一条待写入附件并校验单文件上限。"""
    by_text = str_text.encode("utf-8")
    n_size = len(by_text)
    if n_size > k_max_file_bytes:
        raise ValueError(
            f"问题附件 {str_path} 为 {n_size} 字节，"
            f"超过单文件上限 {k_max_file_bytes}")
    return {"path": safe_attachment_path(str_path), "text": str_text,
            "sha256": hashlib.sha256(by_text).hexdigest(), "size": n_size}


def build_issues_chunk(js_episode_input: Dict[str, Any],
                       v_issues: Any,
                       b_issues_merged: bool = False) -> Dict[str, Any]:
    """按需把问题集合写成索引与分片附件。

    Args:
        js_episode_input: 逐集输入；读 `episode_index`。
        v_issues: 已序列化的问题列表；合并模式下这里是原始明细，顺序即明细顺序。
        b_issues_merged: 报告是否使用“内联合并问题 + issues_ref 明细”模式。为真时
            即使明细未超过触发阈值也写分块，保证原始明细可逐条查看；index 与
            issues_ref 都会带 `issues_merged: true`。

    Returns:
        `{"attachments": [{path,text,sha256,size}], "issues_ref": {...}|None,
        "total_bytes": n}`；未触发分块时三项分别为空列表、None、0。

    Raises:
        ValueError: 问题集合不是数组、无法序列化、路径非法，或单文件/合计超过
            4 MiB / 16 MiB。

    Note:
        - 分片按“每片最多 300 条或 1 MiB 写盘文本，先到为准”切分；单条问题本身
          超过 1 MiB 时仍单独成片，最终由 4 MiB 单文件上限把关。
        - 分片保持原始顺序；`count` 为全部明细条数，`parts[].count` 之和必须等于它。
        - 合并模式只影响是否强制写分块与 index/ref 的 `issues_merged` 标记，明细
          内容与普通模式完全一致。
    """
    if v_issues is None:
        v_items: List[Dict[str, Any]] = []
    elif isinstance(v_issues, (str, bytes)) or not isinstance(v_issues, (list, tuple)):
        raise ValueError(f"问题集合必须是数组：{type(v_issues).__name__}")
    else:
        v_items = [dict(js_issue) for js_issue in v_issues
                   if isinstance(js_issue, dict)]
        if len(v_items) != len(v_issues):
            raise ValueError("问题集合含非对象元素，无法分块")
    b_need_chunk = needs_chunk(v_items) or (bool(b_issues_merged) and bool(v_items))
    if not b_need_chunk:
        return {"attachments": [], "issues_ref": None, "total_bytes": 0}

    n_episode = int(js_episode_input.get("episode_index") or 0)
    str_dir = f"qc/issues/{n_episode:06d}"
    # 先切分片，再统一生成路径与摘要。
    v_part_texts: List[Tuple[str, int]] = []
    v_chunk: List[Dict[str, Any]] = []
    for js_issue in v_items:
        if v_chunk:
            str_try = evidence_text(
                _part_body(n_episode, len(v_part_texts), v_chunk + [js_issue]))
            b_over_items = len(v_chunk) >= k_part_max_items
            b_over_bytes = len(str_try.encode("utf-8")) > k_part_max_bytes
            if b_over_items or b_over_bytes:
                v_part_texts.append((evidence_text(
                    _part_body(n_episode, len(v_part_texts), v_chunk)),
                    len(v_chunk)))
                v_chunk = []
        v_chunk.append(js_issue)
    if v_chunk:
        v_part_texts.append((evidence_text(
            _part_body(n_episode, len(v_part_texts), v_chunk)), len(v_chunk)))

    v_attachments: List[Dict[str, Any]] = []
    v_part_refs: List[Dict[str, Any]] = []
    for n_part_index, (str_text, n_count) in enumerate(v_part_texts):
        str_path = f"{str_dir}/part-{n_part_index:03d}.json"
        js_attachment = _make_attachment(str_path, str_text)
        v_attachments.append(js_attachment)
        v_part_refs.append({"path": str_path,
                            "sha256": js_attachment["sha256"],
                            "size": js_attachment["size"], "count": n_count})
    str_index_path = f"{str_dir}/index.json"
    js_index: Dict[str, Any] = {
        "schema_version": k_schema_version,
        "episode_index": n_episode,
        "count": len(v_items),
        "parts": v_part_refs,
    }
    if b_issues_merged:
        js_index["issues_merged"] = True
    js_index_attachment = _make_attachment(str_index_path, evidence_text(js_index))
    v_attachments.insert(0, js_index_attachment)
    n_total_bytes = sum(int(js_item["size"]) for js_item in v_attachments)
    if n_total_bytes > k_max_total_bytes:
        raise ValueError(
            f"问题附件合计 {n_total_bytes} 字节，"
            f"超过单集附件上限 {k_max_total_bytes}")
    js_ref: Dict[str, Any] = {
        "path": str_index_path,
        "sha256": js_index_attachment["sha256"],
        "size": js_index_attachment["size"],
        "count": len(v_items),
        "parts": [dict(js_part) for js_part in v_part_refs],
    }
    if b_issues_merged:
        js_ref["issues_merged"] = True
    return {"attachments": v_attachments, "issues_ref": js_ref,
            "total_bytes": n_total_bytes}
