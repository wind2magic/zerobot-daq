"""QC 报告与索引的序列化（B-3，方案 §11.2/§11.3）。

- 产物结构（QC 派生包）：
  - `meta/info.json`：raw，引用源 Blob 作锚点，不复制字节
  - `meta/storage-platform/provenance.json`：auxiliary
  - `qc/index.json`：auxiliary
  - `qc/episodes/NNNNNN.json`：auxiliary，每 episode 一份 QC 报告
  - `qc/reviews/NNNNNN.jsonl`：auxiliary，审核记录快照
- 写入是覆盖式，目录按需创建；不追加、不加锁，重复写入同一路径会覆盖旧内容。
- 路径与 schema 版本集中在本模块，转换器按这些函数取相对路径。
"""

from __future__ import annotations

import json
from pathlib import Path
from typing import Any, Dict, List, Optional

k_qc_index_schema_version = 1
k_qc_report_schema_version = 1
# schema=2 索引与报告必须配对：服务端拒收索引与报告版本不一致的质检包。
k_qc_index_schema_version_v2 = 2
# 包级索引在旧字段之外增加的契约字段；顺序即写出顺序，便于逐行 diff。
k_qc_index_v2_fields = (
    "schema_version",
    "mode",
    "identity",
    "inputs",
    "configuration",
    "execution",
    "coverage",
    "decision",
    "decision_reasons",
    "issues",
    "issue_summaries",
    "evidence_index",
    "limitations",
    "training_blockers",
)


def qc_index_path() -> str:
    """QC 索引在包内的相对路径。"""
    return "qc/index.json"


def qc_episode_path(n_episode: int) -> str:
    """单个 episode 报告的相对路径；序号补零到 6 位。"""
    return f"qc/episodes/{n_episode:06d}.json"


def qc_reviews_path(n_episode: int) -> str:
    """审核记录快照的相对路径（JSONL，每行一条记录）。"""
    return f"qc/reviews/{n_episode:06d}.jsonl"


def qc_features_path(n_episode: int) -> str:
    """特征导出文件的相对路径；当前只保留路径约定，报表未写入。"""
    return f"qc/features/{n_episode:06d}.json"


def provenance_path() -> str:
    """provenance 条目的相对路径。"""
    return "meta/storage-platform/provenance.json"


def build_index(js_source: Dict[str, Any], js_versions: Dict[str, Any],
                v_episode_rows: List[Dict[str, Any]],
                js_worker: Optional[Dict[str, Any]] = None) -> Dict[str, Any]:
    """构造 `qc/index.json` 的内容（§11.2）。

    Args:
        js_source: 被检源包的标识与摘要，原样写入 `source`。
        js_versions: 本体/绑定/模板/规则/抽取器/profile/标定版本；缺键记为 None。
        v_episode_rows: 每项 `{episode_index, decision, score, annotation_digest,
            outcome, priority}`。
        js_worker: Worker 信息；None 写成空对象。

    Returns:
        索引字典，`episodes` 原样保留调用方给的顺序与内容。

    Note:
        `score` 是 `round(核心事件最差 S_event × 100)`，0–100，越低越不确定；
        审核队列同级按它升序（§9.5）。`s_event` 本身不进索引行。
    """
    js_out: Dict[str, Any] = {
        "schema_version": k_qc_index_schema_version,
        "source": js_source,
        "ontology_version": js_versions.get("ontology_version"),
        "binding_digest": js_versions.get("binding_digest"),
        "template_versions": js_versions.get("template_versions") or {},
        "qc_rule_version": js_versions.get("qc_rule_version"),
        "extractor_version": js_versions.get("extractor_version"),
        "robot_profile_version": js_versions.get("robot_profile_version"),
        "calibration_version": js_versions.get("calibration_version"),
        "worker": js_worker or {},
        "episodes": v_episode_rows,
    }
    return js_out


def build_episode_report(n_episode: int, str_annotation_digest: str,
                         str_decision: str, str_priority: str,
                         js_scores: Dict[str, int], v_event_rows: List[Dict[str, Any]],
                         v_issues: List[Dict[str, Any]]) -> Dict[str, Any]:
    """构造单 episode 的 QC 报告（§11.3）。

    Args:
        n_episode: episode 序号。
        str_annotation_digest: 本轮被检标注的摘要。
        str_decision: PASS / REVIEW / REJECT。
        str_priority: P0 / P1 / P2。
        js_scores: 五类展示分（0–100 整数），仅用于报告展示。
        v_event_rows: 逐事件评分行。
        v_issues: 已序列化的问题字典。

    Returns:
        报告字典，字段与 §11.3 一致，不含任何下划线内部键。

    Note:
        episode 级 QC 分（`_s_event`，0–1）与 `_reasons` / `_hints` 由 pipeline 在写出前
        另附，本函数不生成；索引行按 `round(_s_event × 100)` 落 0–100 整数。
    """
    return {
        "schema_version": k_qc_report_schema_version,
        "episode_index": n_episode,
        "annotation_digest": str_annotation_digest,
        "decision": str_decision,
        "priority": str_priority,
        "scores": js_scores,
        "events": v_event_rows,
        "issues": v_issues,
    }


def build_index_v2(js_mm: Dict[str, Any],
                   js_legacy: Dict[str, Any]) -> Dict[str, Any]:
    """构造 schema_version=2 的 `qc/index.json`：包级 schema=2 报告加旧索引行。

    Args:
        js_mm: 包级 schema=2 报告模型，来自 `mm_report.build_mm_report`。
        js_legacy: `build_index` 的产物，保留 source/版本/worker/episodes 等旧字段。

    Returns:
        新索引：`k_qc_index_v2_fields` 在前，旧索引字段（除 `schema_version`）按原顺序
        在后。

    Raises:
        ValueError: 包级报告不是 schema=2，或旧索引不是对象。

    Note:
        - 只做字段合并与顺序固定，不重算判定：包级结论与逐集报告已在调用方聚合。
        - `episodes` 行原样保留，审核队列与抽检按 episode_index/decision/
          annotation_digest/priority 继续读取。
        - 索引与报告格式版本必须配对（服务端按配对核验），因此本函数只接受 schema=2
          的包级报告。
    """
    if not isinstance(js_mm, dict) or \
            js_mm.get("schema_version") != k_qc_index_schema_version_v2:
        raise ValueError(f"包级报告不是 schema=2：{js_mm!r}")
    if not isinstance(js_legacy, dict):
        raise ValueError(f"旧索引必须是对象：{js_legacy!r}")
    js_out: Dict[str, Any] = {str_field: js_mm.get(str_field)
                              for str_field in k_qc_index_v2_fields}
    for str_key, v_value in js_legacy.items():
        if str_key == "schema_version":
            continue
        js_out[str_key] = v_value
    return js_out


def write_json(path_file: Path, js_value: Any) -> None:
    """把对象写成 UTF-8 JSON 文件。

    Args:
        path_file: 目标路径；父目录不存在时创建。
        js_value: 待写入对象。

    Note:
        缩进 1 个空格、保留非 ASCII 字符、末尾补换行：报告要能直接 diff 与按行检索。
    """
    path_file.parent.mkdir(parents=True, exist_ok=True)
    path_file.write_text(json.dumps(js_value, ensure_ascii=False, indent=1) + "\n",
                         encoding="utf-8")


def render_html(js_index: Dict[str, Any], v_reports: List[Dict[str, Any]]) -> str:
    """渲染单页 HTML 报告，只含 episode 判定表。

    Args:
        js_index: `qc/index.json` 内容，取规则版本与 profile 版本做页头。
        v_reports: 单 episode 报告列表。

    Returns:
        完整 HTML 文本；数值曲线尚未实现。

    Note:
        表格单元直接拼进 HTML，不做转义：输入来自本次 QC 生成的结构化值，不是外部文本。
        schema=2 报告把集号放在 `identity` 里，也没有 `priority` 字段；两种格式都按同一
        行渲染，避免榜单页在新版包上缺行。
    """
    v_rows = []
    for js_rep in v_reports:
        js_ident = js_rep.get("identity") or {}
        n_episode = js_ident.get("episode_index", js_rep.get("episode_index", ""))
        str_priority = js_rep.get("priority") or ""
        v_rows.append(
            f"<tr><td>{n_episode}</td><td>{js_rep['decision']}</td>"
            f"<td>{str_priority}</td><td>{len(js_rep['issues'])}</td></tr>")
    str_body = "\n".join(v_rows)
    return (
        "<!doctype html><meta charset='utf-8'><title>QC 报告</title>"
        "<style>body{font-family:system-ui;margin:24px}td,th{padding:4px 12px;border:1px solid #ddd}</style>"
        "<h1>事件 QC 报告</h1>"
        f"<p>规则版本 {js_index.get('qc_rule_version')} · profile {js_index.get('robot_profile_version')}</p>"
        "<table><tr><th>episode</th><th>判定</th><th>优先级</th><th>问题数</th></tr>"
        f"{str_body}</table>")


def write_html(path_file: Path, str_html: str) -> None:
    """把 HTML 文本写到目标路径，父目录不存在时创建；重复写入覆盖旧文件。"""
    path_file.parent.mkdir(parents=True, exist_ok=True)
    path_file.write_text(str_html, encoding="utf-8")
