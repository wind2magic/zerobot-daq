"""RELEASE 证据的离线金标对照入口（§6.1）。

把 legacy_last_rise 与 first_rise 两条规则放在同一批脱敏金标实例上比较：按
τ_pass/τ_severe 与标定偏移 b 给出各自的有符号误差与 R05/R06/R07。

- 语义边界是开度开始上升的时刻（首次显著上升的左端），现网规则取最后一次上升；
  两者在断续或反复上升的样本上给出不同时刻，无金标数据时不得切换生产规则（门槛 G2）。
- 只有标注为开度起点的实例全部落在 τ_pass 内且不新增 R07，才给出 verified=True。
- verified=False 时不得切换生产规则，也不得为让实例通过去调阈值或 b。
- 附件字段不全、或五类实例（单次/断续反复上升/噪声/窗口边界/不规则采样）任一缺失，
  都记未验收并逐条列在 failures 与 missing_attachments：缺失不等于跳过，更不等于通过。
- 命令行：`python3 -m qc.event_qc.release_golden <golden.json> [--report <out.json>]`，
  退出码 0 仅在 verified=True 时给出。
"""

from __future__ import annotations

import argparse
import json
import sys
from pathlib import Path
from typing import Any, Dict, List, Optional

import numpy as np

from .temporal import (k_release_rule_active, k_release_rule_first, k_release_rule_legacy,
                       evidence_times_ms, temporal_check)

k_golden_schema_version = 1

# 金标实例必须自带的附件（§6.1）：脱敏数据 ID、源版本/SHA、采样时刻、夹爪序列、事件窗口、
# 人工语义边界、同步误差与标定版本。缺任一项即"未验收"，不做默认值补齐。
k_required_attachment_keys = (
    "instance_id", "category", "data_id", "source_version", "source_sha256",
    "frame_times_us", "gripper_sequence", "window_us", "label_us", "label_semantics",
    "sigma_sync_ms", "dt_max_ms", "calibration_version",
)
# §6.1 要求的真实类别覆盖：缺类即未验收。
k_required_categories = ("single", "repeated", "noisy", "window_edge", "irregular")
k_label_semantics_open_start = "release_open_start"


def evaluate_instance(js_instance: Dict[str, Any], str_rule: str) -> Dict[str, Any]:
    """按一条规则求该实例的证据时刻与有符号误差、规则码。

    Args:
        js_instance: 金标实例，需含 frame_times_us、gripper_sequence、window_us、label_us。
        str_rule: RELEASE 证据规则。

    Returns:
        含 `evidence_us`、`start_error_ms`、两侧容差与 `rule` 的字典。

    Note:
        窗口与索引约定与 QC 主流程一致（np.searchsorted 左端、窗口右端为终点），
        离线对照与线上判定因此说的是同一件事。
    """
    arr_us = np.asarray(js_instance["frame_times_us"], dtype=np.int64)
    arr_qpos = np.asarray(js_instance["gripper_sequence"], dtype=np.float64)
    n_window_from = int(js_instance["window_us"][0])
    n_window_to = int(js_instance["window_us"][1])
    n_start = int(np.searchsorted(arr_us, n_window_from))
    n_end = int(np.searchsorted(arr_us, n_window_to))
    js_ev = evidence_times_ms(arr_qpos, n_start, n_end, arr_us, str_release_rule=str_rule)
    js_t = temporal_check(int(js_instance["label_us"]), n_window_to,
                          js_ev.get("release_start_us"), None,
                          float(js_instance.get("dt_max_ms") or 0.0),
                          float(js_instance.get("sigma_sync_ms") or 0.0),
                          float(js_instance.get("b_ms") or 0.0), 0.0)
    return {"evidence_us": js_ev.get("release_start_us"),
            "start_error_ms": js_t.get("start_error_ms"),
            "tau_pass_ms": js_t.get("tau_pass_ms"),
            "tau_severe_ms": js_t.get("tau_severe_ms"),
            "rule": js_t.get("rule")}


def compare_release_rules(js_golden: Dict[str, Any]) -> Dict[str, Any]:
    """在整批金标实例上对照两条 RELEASE 规则（§6.1）。

    Args:
        js_golden: 金标文件内容，`instances` 为实例列表。

    Returns:
        `{instances, coverage, missing_attachments, migration_counts, failures,
        verified, active_rule}`；`verified` 才是可以切换生产规则的依据。
    """
    v_instances = list(js_golden.get("instances") or [])
    v_failures: List[str] = []
    map_missing: Dict[str, List[str]] = {}
    map_rows: List[Dict[str, Any]] = []
    map_migration: Dict[str, int] = {}
    set_categories = set()
    set_open_start: List[str] = []

    for js_instance in v_instances:
        str_id = str(js_instance.get("instance_id") or "<无 instance_id>")
        set_categories.add(str(js_instance.get("category") or ""))
        v_missing = [str_key for str_key in k_required_attachment_keys
                     if js_instance.get(str_key) in (None, "")]
        if v_missing:
            map_missing[str_id] = v_missing
            v_failures.append(f"{str_id}：金标附件不完整，缺少 {sorted(v_missing)}")
            continue
        if js_instance.get("category") not in k_required_categories:
            v_failures.append(
                f"{str_id}：未知的实例类别 {js_instance.get('category')!r}（仅接受 "
                f"{list(k_required_categories)}）")
            continue
        js_legacy = evaluate_instance(js_instance, k_release_rule_legacy)
        js_first = evaluate_instance(js_instance, k_release_rule_first)
        if js_legacy.get("rule") and js_first.get("rule"):
            str_change = f"{js_legacy['rule']}->{js_first['rule']}"
            map_migration[str_change] = map_migration.get(str_change, 0) + 1
        else:
            str_change = None
        map_rows.append({
            "instance_id": str_id,
            "category": js_instance["category"],
            "label_semantics": js_instance["label_semantics"],
            "calibration_version": js_instance["calibration_version"],
            "legacy": js_legacy,
            "first_rise": js_first,
            "rule_change": str_change,
            "error_delta_ms": (None if js_first.get("start_error_ms") is None
                               or js_legacy.get("start_error_ms") is None
                               else js_first["start_error_ms"] - js_legacy["start_error_ms"]),
        })
        if str(js_instance.get("label_semantics") or "") != k_label_semantics_open_start:
            continue
        set_open_start.append(str_id)
        # 判据：明确标为开度起点的实例，新算法必须在 τ_pass 内且不新增 R07。
        if js_first.get("rule") is None:
            v_failures.append(f"{str_id}：窗口内没有上升证据，无法证明语义边界一致")
            continue
        f_err = abs(float(js_first["start_error_ms"]))
        if f_err > float(js_first["tau_pass_ms"]):
            v_failures.append(
                f"{str_id}：新算法有符号误差 {js_first['start_error_ms']:.1f}ms 超出 "
                f"τ_pass={js_first['tau_pass_ms']:.1f}ms（旧算法 {js_legacy.get('rule')}）")
        if js_first.get("rule") == "R07":
            v_failures.append(
                f"{str_id}：新算法给出 R07（新增严重偏差，旧算法 {js_legacy.get('rule')}）")

    set_missing_categories = [str_c for str_c in k_required_categories
                              if str_c not in set_categories]
    if set_missing_categories:
        v_failures.append(f"金标实例未覆盖类别：{set_missing_categories}")
    if not set_open_start:
        v_failures.append("金标没有明确标注为开度起点（release_open_start）的实例，记未验收")

    return {
        "schema_version": k_golden_schema_version,
        "active_rule": k_release_rule_active,
        "instances": map_rows,
        "coverage": {"required": list(k_required_categories),
                     "present": [str_c for str_c in k_required_categories
                                 if str_c in set_categories],
                     "missing": set_missing_categories},
        "missing_attachments": map_missing,
        "migration_counts": map_migration,
        "open_start_instances": set_open_start,
        "failures": v_failures,
        "verified": not v_failures,
    }


def load_golden(path_golden: Path) -> Dict[str, Any]:
    """读金标 JSON；不可解析时明确失败，不能当成"没有实例"放过。

    Args:
        path_golden: 金标文件路径。

    Returns:
        解析后的 JSON 对象。

    Raises:
        ValueError: 文件不可读或不是合法 JSON。
    """
    try:
        return json.loads(path_golden.read_text(encoding="utf-8"))
    except (OSError, ValueError) as exc:
        raise ValueError(f"金标文件不可读：{path_golden}: {exc}") from exc


def main(v_argv: Optional[List[str]] = None) -> int:
    """命令行入口：对照金标并打印结论。

    Args:
        v_argv: 命令行参数；None 时取 sys.argv。

    Returns:
        退出码：0 表示 verified，1 表示未验收，2 表示金标不可读且未做对照。
    """
    parser = argparse.ArgumentParser(
        prog="python3 -m qc.event_qc.release_golden",
        description="RELEASE 证据的离线金标对照（§6.1）；未通过时非零退出，不切换生产规则")
    parser.add_argument("golden", type=Path, help="金标实例 JSON")
    parser.add_argument("--report", type=Path, default=None, help="把对照结论写入该文件")
    args = parser.parse_args(v_argv)

    try:
        js_golden = load_golden(args.golden)
    except ValueError as exc:
        print(str(exc), file=sys.stderr)
        return 2
    js_report = compare_release_rules(js_golden)
    str_text = json.dumps(js_report, ensure_ascii=False, indent=1)
    print(str_text)
    if args.report is not None:
        args.report.write_text(str_text + "\n", encoding="utf-8")
    return 0 if js_report["verified"] else 1


if __name__ == "__main__":
    sys.exit(main())
