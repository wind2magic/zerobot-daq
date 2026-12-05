"""内容寻址缓存键与 QC 过期判定（B-4，方案 §11.4）。

缓存键是 12 元组的摘要：hdf5_digest、lerobot_digest、raw_digest、episode_index、
annotation_digest、ontology_version、binding_digest、template_version、
qc_rule_version、extractor_version、robot_profile_version、calibration_version。

- 任一部分与当前不符即该 episode 的 QC 结论过期，判 R21 并须重跑。
- 未过期的结论直接复用，重跑只针对变化的 episode。
- 键按规范 JSON 派生，同一输入必得同一键。
"""

from __future__ import annotations

import hashlib
import json
from typing import Any, Dict, List, Optional

k_cache_key_fields = (
    "hdf5_digest", "lerobot_digest", "raw_digest", "episode_index", "annotation_digest",
    "ontology_version", "binding_digest", "template_version",
    "qc_rule_version", "extractor_version", "robot_profile_version", "calibration_version",
)

k_qc_rule_version = "qc_v2.0"
k_extractor_version = "fx_v1.3"
k_ontology_version = "event_v2.0"


def cache_key(js_parts: Dict[str, Any]) -> str:
    """由 12 元组派生内容寻址键。

    Args:
        js_parts: 键组成部分；缺项按 null 参与摘要。

    Returns:
        十六进制 SHA-256。

    Note:
        缺项按 null 计，同一输入必得同一键。
    """
    v_canon = [js_parts.get(str_field) for str_field in k_cache_key_fields]
    str_json = json.dumps(v_canon, ensure_ascii=False, sort_keys=True, separators=(",", ":"))
    return hashlib.sha256(str_json.encode("utf-8")).hexdigest()


def is_stale(js_prev: Optional[Dict[str, Any]], js_now: Dict[str, Any]) -> bool:
    """R21 过期判定：任一部分与当前不符即为过期（§11.4）。

    Args:
        js_prev: 既有 QC 结果记录的键组成部分；None 表示从未 QC。
        js_now: 当前键组成部分。

    Returns:
        True 表示需重跑；从未 QC 时返回 False，按首跑处理而不是按过期处理。

    Note:
        比较跳过 `episode_index`：它是本集身份，不是内容版本。
    """
    if not js_prev:
        return False
    for str_field in k_cache_key_fields:
        if str_field == "episode_index":
            continue
        if js_prev.get(str_field) != js_now.get(str_field):
            return True
    return False


def task_idempotency_key(str_project: str, str_source_package: str, n_source_version: int,
                         str_qc_rule_version: str, str_ontology_version: str,
                         str_robot_profile_version: str,
                         v_episodes: List[int]) -> str:
    """派生 QC 任务幂等键，同键返回同一任务（§11.4）。

    Args:
        str_project: 项目 ID。
        str_source_package: 源包 ID。
        n_source_version: 源包版本号。
        str_qc_rule_version: 规则版本。
        str_ontology_version: 本体版本。
        str_robot_profile_version: 机器人档案版本。
        v_episodes: 本次涉及的 episode 序号；内部排序，传入顺序不影响键。

    Returns:
        `qc-` 前缀加 32 位十六进制摘要。
    """
    str_body = json.dumps({
        "project": str_project, "source_package": str_source_package,
        "source_version": n_source_version, "qc_rule_version": str_qc_rule_version,
        "ontology_version": str_ontology_version,
        "robot_profile_version": str_robot_profile_version,
        "episodes": sorted(int(e) for e in v_episodes),
    }, ensure_ascii=False, sort_keys=True, separators=(",", ":"))
    return "qc-" + hashlib.sha256(str_body.encode("utf-8")).hexdigest()[:32]


def select_changed_episodes(v_prev_keys: Dict[int, str], js_now_parts: Dict[str, Any],
                            v_all: List[int]) -> List[int]:
    """挑出需要重跑的 episode：键不同或从未 QC 的才重跑（§11.4）。

    Args:
        v_prev_keys: episode 序号到既有缓存键的映射。
        js_now_parts: 当前键组成部分，不含 episode_index。
        v_all: 候选 episode 序号。

    Returns:
        需要重跑的 episode 序号，保持输入顺序。
    """
    v_out: List[int] = []
    for n_ep in v_all:
        js_parts = {**js_now_parts, "episode_index": n_ep}
        str_now = cache_key(js_parts)
        if v_prev_keys.get(n_ep) != str_now:
            v_out.append(n_ep)
    return v_out
