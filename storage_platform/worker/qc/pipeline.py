"""QC 主流程：单 episode 判定与整包汇总（方案 §11.7 伪代码、§7.1 流水线）。

- `run_episode_qc` 对单个 episode 依次执行：schema/绑定校验 → 同步 → 特征提取 →
  事件解析 → 结构/时间/物理/序列/完整性检查 → 判定。
- `run_episode_qc_v2` 走新版检查：逐流覆盖、判定聚合与输入/配置身份全部来自任务
  冻结的配置；不调用旧判定、不读旧同步层完整性、不依赖旧模板/全局配置/旧 profile。
- `run_qc_package` 逐 episode 运行并汇总索引、逐集报告与抽检行；任务冻结
  `annotated_multimodal_v1` 时索引与逐集报告都写 schema=2，否则保持 schema=1。
- 模式与报告格式在读帧之前定稿：未知模式、新版任务缺格式版本或指定非 2 的版本都在
  昂贵读取之前失败，不产出半份产物。
- 本模块不访问网络与数据库：输入是本地目录里的 LeRobot raw 与 JSONL（由转换器下载），
  产出的报告由调用方包装成 Manifest 条目。
"""

from __future__ import annotations

import hashlib
import json
from pathlib import Path
from typing import Any, Dict, List, Optional, Tuple

import numpy as np

from . import config_contract, evidence, issue_merge, issues_chunk
from .decision.decision import decide
from .event_qc.fsm import check_collection_mode, check_completeness, check_semantics, check_sequence
from .event_qc.issue import (P0, P1, P2, QcIssue, apply_rule_semantics,
                             k_category_integrity, k_training_impact_blocks,
                             k_training_impact_none)
from .event_qc.physical import check_physical
from .event_qc.structure import check_exclusive_overlap, check_structure
from .event_qc.temporal import evidence_times_ms, temporal_check
from .features import ee_motion, gripper, object_motion, proprio, vision
from .io import loader, schema
from .mm import camera as mm_camera
from .mm import event as mm_event
from .mm import gripper_rules as mm_gripper_rules
from .mm import joint_gripper as mm_joint_gripper
from .mm import joint_rules as mm_joint_rules
from .mm import time_axis as mm_time_axis
from .profile.robot_profile import k_sync_tolerance_ms
from .report import json_report, mm_report, sampling_report
from .scoring.scorer import min_core_score, report_scores
from .sync.synchronize import synchronize
from .versions import cache


class QcError(RuntimeError):
    """QC 无法完成（输入结构损坏等）：任务 FAILED。"""


# 新版（annotated_multimodal_v1）报告格式版本；与服务端 `validateMmReport` 只收 "2" 一致。
k_supported_report_schema_version = mm_report.k_schema_version
# 旧流程（没有质量模式）的报告格式版本；新版模式见上面的 k_supported_report_schema_version。
k_legacy_report_schema_version = json_report.k_qc_index_schema_version


def resolve_events(js_annotation: Dict[str, Any],
                   map_bindings: Dict[str, str]) -> List[Dict[str, Any]]:
    """把 JSONL 事件解析为 QC 事件，补上事件类型与臂/物体归属。

    Args:
        js_annotation: 标注 JSONL 的对象，取 `events`。
        map_bindings: label_id 到事件类型的绑定表。

    Returns:
        QC 事件列表：保留原始时间与 note，按绑定表填 `event_type`，从 attrs 取
        `arm` 与 `object_id`。
    """
    v_out: List[Dict[str, Any]] = []
    for js_ev in js_annotation.get("events") or []:
        str_label = str(js_ev.get("label_id") or "")
        js_attrs = js_ev.get("attrs") or {}
        v_out.append({
            "event_id": js_ev.get("event_id"),
            "label_id": str_label,
            "event_type": schema.resolve_event_type(str_label, map_bindings),
            "kind": js_ev.get("kind"),
            "start_us": int(js_ev.get("start_us") or 0),
            "end_us": int(js_ev.get("end_us") or 0),
            "note": js_ev.get("note"),
            "arm": js_attrs.get("arm"),
            "object_id": js_attrs.get("object_id"),
        })
    return v_out


def integrity_issues(v_integrity: List[str],
                     b_marked: bool = False) -> List[QcIssue]:
    """把完整性硬错误转成正式问题，供 REJECT 报告 `issues[]` 使用（B1/QC-03）。

    Args:
        v_integrity: 同步层给出的完整性硬错误原文。
        b_marked: 是否附带 §7.2 问题语义标记。schema=1 报告传 False，保持旧字段集合；
            schema=2 报告传 True，供审核端判断该问题能否作为可接受限制。

    Returns:
        每条原因一条 `QcIssue`：规则码 R15（完整性硬错误）、严重度 P2（与
        `decision` 的 REJECT 分支一致）、`reason` 保留原文。`b_marked` 为真时另带
        `category="integrity"`、`hard_reject=True`、`must_handle=True`、
        `acceptable_limitation=False`、`training_impact="blocks"`。

    Note:
        只补报告依据，不改判定，也不改 `_reasons` 兼容字段；完整性原因与标注问题
        不同源，合入 `issues[]` 时不去重。硬拒绝标记只在 schema=2 路径出现：这些原因
        已由同步层证实为原始数据损坏，后端不允许用可接受限制换取批准。
    """
    js_marks: Dict[str, Any] = {}
    if b_marked:
        js_marks = {"category": k_category_integrity,
                    "hard_reject": True,
                    "must_handle": True,
                    "acceptable_limitation": False,
                    "training_impact": k_training_impact_blocks}
    return [QcIssue("R15", P2, str_msg, **js_marks) for str_msg in v_integrity]


def run_episode_qc(js_episode_input: Dict[str, Any], js_binding: Dict[str, Any],
                   js_template: Dict[str, Any], js_profile: Dict[str, Any],
                   map_bindings: Dict[str, str], js_report: Dict[str, Any],
                   v_frames: List[Dict[str, Any]]) -> Dict[str, Any]:
    """执行单 episode QC，返回报告与内部判定元数据（§11.7 伪代码）。

    Args:
        js_episode_input: 该集输入，含 episode_index、annotation、duration_us 与摘要。
        js_binding: 标注绑定；本函数当前未直接使用。
        js_template: 任务模板，供序列与完整性规则使用。
        js_profile: 机器人档案，提供采样率与同步容差。
        map_bindings: label_id 到事件类型的绑定表。
        js_report: 内转报告，读 provenance 与同步证据。
        v_frames: 该 episode 的帧。

    Returns:
        报告字典；下划线开头的键（`_s_event`、`_reasons`、`_hints`）是内部元数据，
        供索引行与审核队列使用，不进报告 schema。
    """
    n_episode = int(js_episode_input.get("episode_index") or 0)
    js_annotation = js_episode_input.get("annotation") or {"episode": None, "events": []}
    n_duration_us = int(js_episode_input.get("duration_us") or 0)

    # 1) 同步与完整性（R15 的数据侧）。
    js_sync = synchronize(v_frames, js_profile, js_report)
    arr_frame_us = js_sync.get("frame_time_us", np.zeros((0,), dtype=np.int64))
    # 时长只从已验证、归一到 episode 起点的时间轴推导；坏末帧必须进入完整性判定。
    if n_duration_us <= 0 and arr_frame_us.size:
        n_duration_us = int(arr_frame_us[-1])
    v_integrity = list(js_sync.get("integrity") or [])
    # 临界数据质量问题（3%–10% 掉帧等）在同步层只进 `warnings`：必须落成 R15 的 P2 issue
    # 才能进入判定与报告，否则 issues/reasons 为空、episode 被静默判 PASS（§8.5 R15 的
    # REVIEW 支）。严重超限仍只在 `integrity` 里（→ REJECT），同一问题只走其中一支。
    v_data_warnings = [str(x) for x in (js_sync.get("warnings") or [])]
    v_sync_issues = [QcIssue("R15", P2, str_msg) for str_msg in v_data_warnings]

    # 2) 特征提取。
    js_features: Dict[str, Any] = {
        "gripper": gripper.extract_gripper_features(v_frames),
        "ee": ee_motion.extract_ee_features(v_frames, js_profile),
        "joint": proprio.joint_motion_features(v_frames),
        "object": object_motion.object_motion_features(v_frames, js_profile),
        "vision": vision.vision_features(v_frames, js_profile),
    }

    # 3) 事件解析。
    v_events = resolve_events(js_annotation, map_bindings)

    # 4) 五层检查。
    v_issues: List[QcIssue] = []
    v_issues += check_structure(v_events, n_duration_us, map_bindings)
    v_issues += check_exclusive_overlap(v_events)
    v_issues += check_sequence(v_events, js_template)
    v_issues += check_completeness(v_events, js_template, js_annotation.get("episode"))
    v_issues += check_semantics(v_events, js_annotation.get("episode"), map_bindings, js_template)
    v_issues += check_collection_mode(js_annotation.get("episode"), js_report)

    # 5) 时间边界与物理一致性（逐事件）。
    v_event_scores, v_event_rows, v_temporal_issues = _check_events(
        v_events, js_features, js_profile, arr_frame_us, js_sync)
    v_issues += v_temporal_issues
    v_issues += [js for js in v_event_scores["issues"]]
    v_event_score_list = v_event_scores["scores"]

    # 6) 数据侧临界问题并入最终问题列表（§8.5 R15 的 REVIEW 支）：判定与报告 `issues[]`
    # 都必须能看到它们；REJECT 仍只由 `v_integrity` 触发，两者不混。
    v_issues += v_sync_issues

    # 7) 判定（§8.3）。
    opt_min_core = min_core_score(v_event_score_list)
    js_decision = decide(v_issues, v_event_score_list,
                         (js_annotation.get("episode") or {}).get("outcome"),
                         v_integrity, opt_min_core)
    # B1/QC-03：REJECT 的完整性依据必须落成正式问题，否则审核页面只看到 REJECT、
    # `issues[]` 为空；`_reasons` 仍按原文保留（兼容字段），两者不同源、不去重。
    v_issues_json = [js.to_json() for js in v_issues]
    if js_decision["decision"] == "REJECT":
        v_issues_json += [js.to_json() for js in integrity_issues(js_decision["reasons"])]
    # episode 级 QC 分 = 核心事件最差 S_event（0–1，缺失为 None）：与判定同源（§8.3），
    # 审核队列同级按它升序（§9.5「最不确定的先审」）。
    js_report_out = json_report.build_episode_report(
        n_episode, js_episode_input.get("annotation_digest") or "",
        js_decision["decision"], js_decision["priority"],
        report_scores(v_issues, v_event_score_list, len(v_events)),
        v_event_rows, v_issues_json)
    # episode 级 QC 分（0–1）：内部键（与 `_reasons` 同款），供索引行落 0–100 分。
    js_report_out["_s_event"] = opt_min_core
    js_report_out["_reasons"] = js_decision["reasons"]
    # 提示级问题（R20/R23）不降判定，但必须可见：QC 报告必须标
    # `instruction_pending`，否则审核员看不到"为什么不判 REVIEW"。
    js_report_out["_hints"] = list(js_decision.get("hints") or [])
    return js_report_out


def run_episode_qc_v2(js_episode_input: Dict[str, Any], js_binding: Dict[str, Any],
                      js_template: Dict[str, Any], js_profile: Dict[str, Any],
                      map_bindings: Dict[str, str], js_report: Dict[str, Any],
                      v_frames: List[Dict[str, Any]],
                      str_mode: str = mm_report.k_mode_annotated_multimodal_v1,
                      js_parameters: Optional[Dict[str, Any]] = None
                      ) -> Dict[str, Any]:
    """按 annotated_multimodal_v1 输出 schema_version=2 的单集报告（§7.1/§7.2）。

    Args:
        js_episode_input: 该集输入；新增读取 project_id/package_id/round/attempt 等身份
            字段与 config_id/config_digest 等配置字段，缺失保留空串。
        js_binding: 标注绑定原文；与 v1 入口签名对齐，摘要由 `map_bindings` 派生。
        js_template: 任务模板，取 `template_version`。
        js_profile: 机器人档案，取采样率与相机身份。
        map_bindings: label_id 到事件类型的绑定表。
        js_report: 内转报告，读 provenance 的相机映射、特征表与摘要。
        v_frames: 该 episode 的帧。
        str_mode: 报告模式；当前只支持 `annotated_multimodal_v1`。
        js_parameters: 任务参数，取冻结的 `quality_config` 与摘要；None 时用
            `js_episode_input`（包级入口把任务字段并入逐集输入）。

    Returns:
        schema=2 报告：identity/inputs/configuration/execution/coverage/decision/
        decision_reasons/issues/evidence_index/limitations/training_blockers。

    Raises:
        ValueError: 报告模式不是 annotated_multimodal_v1。
        QcError: 冻结配置摘要不符、超限或契约版本不受支持。
        QcProfileError: 由 `run_episode_qc` 抛出（profile 与转换报告不一致）。

    Note:
        - schema=1 输出不受影响：本函数只读复用 `run_episode_qc` 的结果，不修改它。
        - 问题带 §7.2 语义标记（类别、硬拒绝、必须处理、可接受限制、训练影响）；
          未被标记的问题不写新键，旧报告字段集合不变。
        - 逐流覆盖只证明流存在且时间轴可用；画质、限位与夹爪语义规则尚未实现，
          这些事实写入 `limitations`，不能用空 `issues` 表示已检查通过。
        - 区间与缺口按实测时间戳计算，不按标称 FPS 重建，也不跨缺口插值。
    """
    return run_episode_qc_v2_with_meta(
        js_episode_input, js_binding, js_template, js_profile, map_bindings,
        js_report, v_frames, str_mode=str_mode, js_parameters=js_parameters)[0]


def run_episode_qc_v2_with_meta(js_episode_input: Dict[str, Any],
                                js_binding: Dict[str, Any],
                                js_template: Dict[str, Any],
                                js_profile: Dict[str, Any],
                                map_bindings: Dict[str, str],
                                js_report: Dict[str, Any],
                                v_frames: List[Dict[str, Any]],
                                str_mode: str = mm_report.k_mode_annotated_multimodal_v1,
                                js_parameters: Optional[Dict[str, Any]] = None
                                ) -> Tuple[Dict[str, Any], Dict[str, Any]]:
    """输出 schema=2 单集报告，并返回 v1 报告里的内部判定元数据。

    Args:
        与 `run_episode_qc_v2` 相同。

    Returns:
        `(schema=2 报告, 索引元数据)`；第二项只在下划线内部键（`_s_event`/
        `_reasons`/`_hints`/`priority`）上提供索引行与抽检所需的信息，不写进
        schema=2 报告。v2 不再执行旧判定，`_s_event` 为 None，`priority` 由 v2
        问题严重度近似。

    Raises:
        ValueError: 报告模式不是 annotated_multimodal_v1。
        QcError: 冻结配置摘要不符、超限或契约版本不受支持。
        QcProfileError: 由 `run_episode_qc` 抛出（profile 与转换报告不一致）。

    Note:
        - 冻结配置在跑检查前校验：摘要不符即任务失败，不回退默认配置。
        - v2 不调用旧判定、不读旧同步层完整性、不依赖旧模板/全局配置/旧 profile：
          覆盖、相机列表、列映射与预期频率全部来自冻结配置。
        - 硬拒绝只来自 MM-T01；同步偏移/掉帧/周期偏差只在配置有已确认频率或容差时
          作为 MM-T02 提示评估。
        - 包级索引行的 `priority` 由 v2 问题严重度近似，`_s_event` 为 None。
    """
    if str_mode != mm_report.k_mode_annotated_multimodal_v1:
        raise ValueError(f"不支持的 QC 报告模式：{str_mode!r}")
    js_params = js_parameters if js_parameters is not None else js_episode_input
    # 冻结配置先于任何检查校验：摘要不符/超限即整集失败，不能带着未知配置继续算。
    js_frozen = _verify_v2_config(js_params)
    # 配置 labels 非空时以它为准构造可用标签集合；旧任务仍用任务下发的绑定表。
    map_event_bindings = config_contract.merge_event_label_bindings(
        map_bindings, js_frozen["config"])
    js_config = (js_frozen.get("config") or {}) if isinstance(js_frozen, dict) else {}
    # v2 不调用旧判定、也不读旧同步层的完整性结论：时间轴一律取实测时间戳，
    # 硬拒绝只来自 MM-T01；旧同步偏移/掉帧/周期偏差只在配置有已确认频率或容差时
    # 作为 MM-T02 提示评估（见 _v2_time_settings/_v2_alignment_hint）。
    arr_frame_us = mm_time_axis.frame_times_us_tolerant(v_frames)
    js_time_settings = _v2_time_settings(js_config)
    v_coverage, v_blockers, js_time_axis = _build_v2_coverage(
        js_config, v_frames, arr_frame_us)
    v_issues: List[Dict[str, Any]] = []
    js_annotation = js_episode_input.get("annotation") or {"events": []}
    v_resolved = resolve_events(js_annotation, map_event_bindings)
    js_events = mm_event.check_event_basics(
        js_annotation, v_resolved,
        int(js_episode_input.get("duration_us") or 0), map_event_bindings,
        # 冻结配置的 labels 定义：手臂要求与允许范围来自项目配置，不按旧绑定猜。
        config_contract.labels_of(js_frozen.get("config")))
    v_coverage = list(v_coverage) + [dict(js_events["coverage"])]
    v_issues += [js_issue.to_json() for js_issue in js_events["issues"]]
    # 关节与夹爪基础检查（J01/G01）按冻结配置的列映射取数；契约 0/缺配置时对应
    # 流记 insufficient，不用旧 profile 的硬编码列。
    js_joint_gripper = mm_joint_gripper.check_joint_gripper(
        v_frames, (js_report or {}).get("provenance"), js_config)
    v_coverage += [dict(js_item) for js_item in js_joint_gripper["coverage"]]
    v_issues += [js_issue.to_json() for js_issue in js_joint_gripper["issues"]]
    v_blockers += [f"stream_insufficient:{js_item['stream']}"
                   for js_item in js_joint_gripper["coverage"]
                   if js_item["execution"] == "insufficient"]
    # 相机、关节与夹爪的完整规则读取冻结配置：未确认的限位/阈值、缺失的映射或视频
    # 计划都由模块记 insufficient/unknown；解码能力或文件问题由模块抛 ValueError，
    # 这里统一转成任务级失败，不降级为 insufficient。
    js_input_plan: Dict[str, Any] = {}
    if isinstance(js_params, dict) and isinstance(js_params.get("input_plan"), dict):
        js_input_plan = js_params["input_plan"]
    str_input_dir = str(js_episode_input.get("_input_dir") or "")
    try:
        js_cameras = mm_camera.check_cameras(
            js_config, js_input_plan,
            Path(str_input_dir) if str_input_dir else Path("."))
        js_joint_rules = mm_joint_rules.check_joint_rules(
            v_frames, arr_frame_us, js_config)
        js_gripper_rules = mm_gripper_rules.check_gripper_rules(
            v_frames, arr_frame_us, js_config,
            (js_report or {}).get("provenance"))
    except ValueError as exc:
        raise QcError(f"规则输入不合法：{exc}") from exc
    for js_section in (js_cameras, js_joint_rules, js_gripper_rules):
        v_coverage += [dict(js_item) for js_item in (js_section.get("coverage") or [])]
        for js_issue in (js_section.get("issues") or []):
            v_issues += [js_issue.to_json() if hasattr(js_issue, "to_json")
                         else dict(js_issue)]
        v_blockers += [f"stream_insufficient:{js_item['stream']}"
                       for js_item in (js_section.get("coverage") or [])
                       if js_item.get("execution") == "insufficient"]
    # 同一流可能同时由基础覆盖与规则覆盖报告不足：阻断只保留一次。
    v_blockers = list(dict.fromkeys(v_blockers))
    v_issues += [js_issue.to_json() for js_issue in js_time_axis["issues"]]
    # 同步偏移只按配置已确认的容差评估；未确认/缺证据写 limitations，不猜也不拒绝。
    v_alignment_issues, b_alignment_finding, v_alignment_limitations = \
        _v2_alignment_hint(js_time_settings, js_report)
    v_issues += [js_issue.to_json() for js_issue in v_alignment_issues]
    if b_alignment_finding:
        _upgrade_time_coverage(v_coverage, "；".join(
            js_issue.reason for js_issue in v_alignment_issues))
    # 整集审核曲线 sidecar：只读实测时间轴与冻结布局，不改变覆盖/判定/训练。
    js_curves = evidence.build_episode_curves(
        js_episode_input, js_config, v_frames, arr_frame_us, v_coverage)
    # 每条问题补齐规则类别与是否必须处理；已由产生方显式标记的字段不覆盖。
    v_issues = [apply_rule_semantics(js_issue) for js_issue in v_issues]
    # 证据与候选附件（契约 §2–§4）：事件窗口与夹爪候选写进包内附件，报告只留索引。
    # 附件文本的摘要与大小在这里唯一一次计算，转换器原样写入。
    # 证据 ID 必须绑定任务冻结的配置摘要与提取器版本：包级入口已把它们并入逐集输入，
    # 直接调用入口从任务参数补齐，缺少时保持空串（不编造）。
    js_evidence_input = dict(js_episode_input)
    for str_field, v_candidates in (
            ("config_digest", ("config_digest", "quality_config_digest")),
            ("extractor_version", ("extractor_version",))):
        if str(js_evidence_input.get(str_field) or ""):
            continue
        for str_key in v_candidates:
            str_value = str((js_params or {}).get(str_key) or "")
            if str_value:
                js_evidence_input[str_field] = str_value
                break
    try:
        js_evidence = evidence.build_event_evidence(
            js_evidence_input, js_config, v_frames, arr_frame_us,
            v_resolved, js_input_plan)
        js_candidates = evidence.build_candidates(
            js_episode_input, js_config,
            (js_gripper_rules or {}).get("candidates") or [])
    except ValueError as exc:
        raise QcError(f"证据附件不合法：{exc}") from exc
    # 问题产生时证据还没生成；报告定稿前按事件/时间窗口回填 evidence_ids，
    # 让审核页能从问题直接定位证据。没有匹配证据时保持空数组，不硬凑。
    v_evidence = js_evidence.get("evidence_index") or []
    for js_issue in v_issues:
        if js_issue.get("evidence_ids"):
            continue
        v_ids: List[str] = []
        str_event = str(js_issue.get("event_id") or "")
        opt_window = js_issue.get("window_us")
        n_start = n_end = None
        if isinstance(opt_window, (list, tuple)) and len(opt_window) == 2:
            n_start, n_end = int(opt_window[0]), int(opt_window[1])
        for js_entry in v_evidence:
            if str_event and str(js_entry.get("event_id") or "") == str_event:
                v_ids.append(str(js_entry["evidence_id"]))
            elif (not str_event and n_start is not None
                  and isinstance(js_entry.get("range_us"), (list, tuple))
                  and len(js_entry["range_us"]) == 2
                  and int(js_entry["range_us"][0]) < n_end
                  and int(js_entry["range_us"][1]) > n_start):
                v_ids.append(str(js_entry["evidence_id"]))
            if len(v_ids) >= 3:
                break
        if v_ids:
            js_issue["evidence_ids"] = v_ids
    # 问题区间合并：同一规则/流/事件/语义标记的相邻窗口合并成一条区间问题，
    # 原始明细另写 `qc/issues/**` 分块并挂 issues_ref；未发生合并时保持旧行为。
    try:
        js_merged = issue_merge.merge_issue_ranges(v_issues)
    except ValueError as exc:
        raise QcError(f"问题合并不合法：{exc}") from exc
    b_issues_merged = int(js_merged["merged_count"]) > 0
    v_report_issues = js_merged["issues"] if b_issues_merged else v_issues
    v_detail_issues = js_merged["details"] if b_issues_merged else v_issues
    # v2 硬拒绝只来自 MM-T01 已证实的时间轴损坏；旧同步层的偏移/掉帧/周期问题
    # 不再进入 REJECT（上面的 MM-T02 提示只触发复核）。合并保留每条问题的严重度
    # 与语义标记，判定口径不变。
    str_decision, v_reasons = mm_report.aggregate_decision(
        v_coverage, v_report_issues,
        b_hard_violation=bool(js_time_axis["hard_violation"]))
    n_episode = int(js_episode_input.get("episode_index") or 0)
    # converter_version 只认 QC 自身版本：包级入口把它并入逐集输入。缺失留空串表示
    # 未知，绝不回落到上游内转报告 `converter.version`——那是产出 LeRobot 的转换器，
    # 与执行 QC 的转换器不是同一个身份，用它填报会让服务端三方核对指向错误主体。
    js_execution = {
        "status": ("failed" if str_decision == mm_report.k_decision_qc_failed
                   else "completed"),
        "worker_version": str(js_episode_input.get("worker_version") or ""),
        "converter_version": str(
            js_episode_input.get("converter_version") or ""),
    }
    v_limitations = _v2_limitations(
        js_frozen, js_time_settings, v_alignment_limitations)
    for str_code in js_evidence.get("insufficient") or []:
        v_limitations.append({
            "code": str_code,
            "detail": ("配置未提供可核验的时间基准（clock_domain/timestamp_kind/"
                       "reference_stream），事件证据未生成"),
        })
    js_report_out = mm_report.build_mm_report(
        _v2_identity(js_episode_input, n_episode),
        _v2_inputs(js_episode_input, js_report, js_params),
        _v2_configuration(js_episode_input, js_template, js_profile, map_bindings,
                          str_mode, js_frozen),
        js_execution, v_coverage, str_decision, v_report_issues,
        v_decision_reasons=v_reasons,
        v_evidence_index=js_evidence["evidence_index"],
        v_limitations=v_limitations,
        v_training_blockers=v_blockers)
    # candidates_ref 不属于报告模型的最小字段，单独挂到报告顶层（契约 §4）。
    js_report_out["candidates_ref"] = js_candidates["candidates_ref"]
    # 审核曲线：ref 与 unavailable reason 互斥；历史报告两者都缺仍合法。
    if js_curves["curves_ref"] is not None:
        js_report_out["curves_ref"] = js_curves["curves_ref"]
    else:
        js_report_out["curves_unavailable_reason"] = \
            js_curves["curves_unavailable_reason"]
    # 问题分块（docs/ai-annotation-qc-issues-chunking.md §1–§3）：未合并时超过
    # 阈值只留 issues_ref；合并时内联保留合并列表，issues_ref 指向原始明细。
    try:
        js_chunk = issues_chunk.build_issues_chunk(
            js_episode_input, v_detail_issues,
            b_issues_merged=b_issues_merged)
    except ValueError as exc:
        raise QcError(f"问题分块不合法：{exc}") from exc
    if js_chunk["issues_ref"] is not None:
        js_report_out["issues_ref"] = js_chunk["issues_ref"]
        if b_issues_merged:
            # 报告保留合并后的列表，issues_merged 标记“内联是投影、明细在 ref”。
            js_report_out["issues"] = v_report_issues
            js_report_out["issues_merged"] = True
        else:
            # 未合并：报告主文清空，完整集合由包级索引汇总后弹出内部键。
            js_report_out["issues"] = []
            js_report_out["_issues_all"] = list(v_report_issues)
    # 附件文本是包级产物：报告里只留下划线内部键，由 run_qc_package 弹出聚合。
    js_report_out["_attachments"] = (
        list(js_evidence["attachments"]) + list(js_candidates["attachments"])
        + list(js_chunk["attachments"]) + list(js_curves["attachments"]))
    # 索引行只用 v2 结论近似展示（priority/score/reasons），不回读旧判定。
    js_index_meta = _v2_index_meta(v_report_issues, v_reasons)
    return js_report_out, js_index_meta


def _v2_identity(js_episode_input: Dict[str, Any], n_episode: int) -> Dict[str, Any]:
    """从入参取报告身份字段；缺失保留空串，不从其他字段推断。"""
    js_out: Dict[str, Any] = {
        str_field: "" for str_field in mm_report.k_identity_fields}
    js_src = js_episode_input.get("identity")
    if isinstance(js_src, dict):
        js_out.update(js_src)
    for str_key in ("project_id", "package_id", "submission_id", "task_id",
                    "round", "generation", "attempt"):
        if str_key in js_episode_input:
            v_value = js_episode_input.get(str_key)
            js_out[str_key] = "" if v_value is None else v_value
    js_out["episode_index"] = n_episode
    return js_out


def _v2_inputs(js_episode_input: Dict[str, Any],
               js_report: Dict[str, Any],
               js_parameters: Optional[Dict[str, Any]] = None) -> Dict[str, Any]:
    """从任务冻结值与逐集输入取输入版本与摘要；缺项空串，不读内容摘要。

    Note:
        派生输入只认任务冻结的 `derived_version` / `derived_digest`：转换报告
        `provenance.lerobot_digest` 是派生内容摘要，不是服务端冻结的清单摘要，不能
        用它顶替报告 `inputs.derived.digest`。`js_report` 保留形参以兼容既有调用，
        本函数不再从中取值。

        版本取任务冻结值；任务没给时沿用 `source_version`（历史 v2 契约里质检任务
        与提交版本同号）。摘要缺失时，只有在派生版本与源版本确实是同一个绑定版本，
        且任务提供了该版本的 `manifest_digest` 时才回退到它；否则保持空串，不猜。
    """
    js_task = js_parameters if isinstance(js_parameters, dict) else {}
    opt_version = js_task.get("derived_version")
    if opt_version in (None, ""):
        opt_version = js_episode_input.get("derived_version")
    if opt_version in (None, ""):
        opt_version = js_episode_input.get("source_version")
    str_digest = str(js_task.get("derived_digest")
                     or js_episode_input.get("derived_digest") or "")
    if not str_digest:
        str_manifest = str(js_task.get("manifest_digest")
                           or js_episode_input.get("manifest_digest") or "")
        try:
            b_same_version = (int(opt_version) ==
                              int(js_task.get("source_version")
                                  or js_episode_input.get("source_version")))
        except (TypeError, ValueError, OverflowError):
            b_same_version = False
        if str_manifest and b_same_version:
            str_digest = str_manifest
    return {
        "raw": {"version": js_episode_input.get("source_version") or "",
                "digest": js_episode_input.get("raw_digest") or ""},
        "derived": {"version": opt_version or "", "digest": str_digest},
        "annotation": {"version": js_episode_input.get("annotation_version") or "",
                       "digest": js_episode_input.get("annotation_digest") or ""},
    }


def _binding_digest(map_bindings: Dict[str, str]) -> str:
    """绑定表的规范摘要；空绑定同样按空列表取摘要。"""
    v_items = [{"label_id": str(str_label), "event_type": str(str_type)}
               for str_label, str_type in (map_bindings or {}).items()]
    return schema.binding_digest(v_items)


def _verify_v2_config(js_parameters: Any) -> Dict[str, Any]:
    """校验任务冻结的质量配置；校验失败转成任务级 QcError。

    Args:
        js_parameters: 任务参数或逐集输入（含冻结的 `quality_config` 与摘要）。

    Returns:
        `config_contract.verify_frozen_config` 的结果。

    Raises:
        QcError: 摘要不符、正文超限、含控制字符或契约版本不受支持。

    Note:
        绝不回退默认配置：服务端按任务冻结摘要核验报告，摘要不符的报告终将被拒，
        在写产物前失败可以省掉整轮转换与上传。
    """
    try:
        return config_contract.verify_frozen_config(
            js_parameters if isinstance(js_parameters, dict) else {})
    except ValueError as exc:
        raise QcError(f"quality_config 摘要不符：{exc}") from exc


def _v2_configuration(js_episode_input: Dict[str, Any], js_template: Dict[str, Any],
                      js_profile: Dict[str, Any], map_bindings: Dict[str, str],
                      str_mode: str,
                      js_frozen: Optional[Dict[str, Any]] = None) -> Dict[str, Any]:
    """从入参取配置标识，并记录本次实际执行的契约、规则、提取器与档案版本。"""
    return {
        "mode": str_mode,
        "config_id": str(js_episode_input.get("config_id") or ""),
        "config_digest": str(js_episode_input.get("config_digest") or ""),
        # 版本号是本 Worker 本次实际执行的版本，不是从任务参数猜的值。
        "qc_rule_version": str(js_episode_input.get("qc_rule_version")
                               or cache.k_qc_rule_version),
        "extractor_version": str(js_episode_input.get("extractor_version")
                                 or cache.k_extractor_version),
        "ontology_version": str(js_episode_input.get("ontology_version")
                                or cache.k_ontology_version),
        "binding_digest": _binding_digest(map_bindings),
        # 契约版本来自任务冻结正文；没有正文时按契约 0 记录，不猜 1。
        "config_contract_version": str(
            (js_frozen or {}).get("contract_version")
            or config_contract.k_legacy_contract_version),
        "template_version": str((js_template or {}).get("template_version") or ""),
        "robot_profile_version": str((js_profile or {}).get("robot_profile_version")
                                     or ""),
        "calibration_version": str(js_episode_input.get("calibration_version") or ""),
    }


def _positive_float(opt_value: Any) -> Optional[float]:
    """取正有限浮点数；缺失、非数值或非正返回 None。"""
    try:
        f_value = float(opt_value)
    except (TypeError, ValueError):
        return None
    if not np.isfinite(f_value) or f_value <= 0:
        return None
    return f_value


def _v2_time_settings(js_config: Any) -> Dict[str, Any]:
    """从冻结配置读参考流、预期频率与已确认的对齐容差。

    Args:
        js_config: 冻结配置正文（契约 v1）。

    Returns:
        `{"reference_stream", "expected_rate_hz", "expected_interval_us",
        "max_error_us", "alignment_confirmed"}`：
        - `expected_rate_hz` 取 `time.streams.<reference_stream>.expected_rate_hz`，
          换算出微秒间隔；缺失或非正时为 None。
        - `max_error_us` 只在 `time.alignment.confirmed=true` 时可用；未确认时为 None。
        - `reference_stream` 取 `time.alignment.reference_stream`；缺失为空串。

    Note:
        v2 只认这两个配置来源：不读取 `robot_profile.sampling`、不回落默认 FPS，
        也不使用全局 20ms 同步窗。取不到就按“无已确认频率/容差”处理。
    """
    js_time = config_contract.time_of(js_config)
    js_alignment = js_time.get("alignment")
    if not isinstance(js_alignment, dict):
        js_alignment = {}
    str_reference = str(js_alignment.get("reference_stream") or "")
    js_stream: Dict[str, Any] = {}
    js_streams = js_time.get("streams")
    if str_reference and isinstance(js_streams, dict):
        v_stream = js_streams.get(str_reference)
        if isinstance(v_stream, dict):
            js_stream = v_stream
    f_rate = _positive_float(js_stream.get("expected_rate_hz"))
    opt_max_error = None
    if js_alignment.get("confirmed") is True:
        v_max_error = js_alignment.get("max_error_us")
        if isinstance(v_max_error, int) and not isinstance(v_max_error, bool) \
                and v_max_error >= 0:
            opt_max_error = int(v_max_error)
    return {
        "reference_stream": str_reference,
        "expected_rate_hz": f_rate,
        "expected_interval_us": (1_000_000.0 / f_rate) if f_rate else None,
        "max_error_us": opt_max_error,
        "alignment_confirmed": js_alignment.get("confirmed") is True,
    }


def _v2_alignment_hint(
        js_time_settings: Dict[str, Any],
        js_report: Any) -> Tuple[List[QcIssue], bool, List[Dict[str, Any]]]:
    """按配置已确认的对齐容差评估内转报告记录的时间偏移（MM-T02 提示）。

    Args:
        js_time_settings: `_v2_time_settings` 的结果。
        js_report: 内转报告，读 `provenance.time_axis` 的偏移统计。

    Returns:
        `(issues, finding, limitations)`：
        - 已确认容差且偏移超限时给出 MM-T02 P2 提示，finding=True。
        - 容差未确认或报告没有偏移证据时返回对应 limitation，不评估、不误报。

    Raises:
        无。

    Note:
        偏移只作复核提示（可接受限制、训练影响 none），不进入 REJECT。旧实现的
        全局 20ms 硬窗不再使用：容差完全来自本任务冻结的配置。
    """
    v_limitations: List[Dict[str, Any]] = []
    opt_max_error = js_time_settings.get("max_error_us")
    if not js_time_settings.get("alignment_confirmed") or opt_max_error is None:
        v_limitations.append({
            "code": "sync_offset_unconfirmed",
            "detail": "配置未提供已确认的 time.alignment.max_error_us，"
                      "同步偏移未评估（unknown），不按旧全局同步窗判定",
        })
        return [], False, v_limitations
    js_prov = (js_report or {}).get("provenance") or {}
    js_time_axis = js_prov.get("time_axis")
    v_offsets: List[float] = []
    if isinstance(js_time_axis, dict):
        for str_key in ("state_time_offset_ms", "derived_state_offset_ms"):
            js_item = js_time_axis.get(str_key)
            if isinstance(js_item, dict):
                try:
                    v_offsets.append(abs(float(js_item.get("max_abs") or 0.0)))
                except (TypeError, ValueError):
                    continue
    if not v_offsets:
        v_limitations.append({
            "code": "sync_offset_evidence_missing",
            "detail": "内转报告没有时间偏移统计，同步偏移未评估（unknown）",
        })
        return [], False, v_limitations
    f_max_abs_ms = max(v_offsets)
    f_max_abs_us = f_max_abs_ms * 1000.0
    if f_max_abs_us <= float(opt_max_error):
        return [], False, []
    js_issue = QcIssue(
        mm_time_axis.k_rule_time_continuity, P2,
        f"同步偏移 {f_max_abs_ms:.1f}ms 超过配置容差 "
        f"{opt_max_error / 1000.0:.1f}ms（可接受限制，需人工确认）",
        category=None, hard_reject=False, must_handle=True,
        acceptable_limitation=True, training_impact=k_training_impact_none,
        stream="time_axis", attribution="raw",
        measure={"value": f_max_abs_us, "unit": "us"},
        threshold={"value": float(opt_max_error), "unit": "us"})
    return [js_issue], True, []


def _upgrade_time_coverage(v_coverage: List[Dict[str, Any]],
                           str_reason: str) -> None:
    """把 MM-T02 覆盖项升级为 finding，并追加判定依据。

    Args:
        v_coverage: 已组装的覆盖项列表（原地修改）。
        str_reason: 追加到覆盖原因后的说明。

    Note:
        覆盖项 execution 保持原值：没有可信频率时仍是 insufficient/unknown，
        `result=finding` 只表示已发现需要复核的偏移事实。
    """
    if not str_reason:
        return
    for js_item in v_coverage:
        if js_item.get("stream") != "time_axis" \
                or js_item.get("rule") != mm_time_axis.k_rule_time_continuity:
            continue
        js_item["result"] = mm_report.k_result_finding
        str_old = str(js_item.get("reason") or "")
        js_item["reason"] = f"{str_old}；{str_reason}" if str_old else str_reason


def _v2_index_meta(v_issues: List[Dict[str, Any]],
                   v_reasons: List[str]) -> Dict[str, Any]:
    """构造索引行用的内部判定元数据（不进入 schema=2 报告）。

    Args:
        v_issues: 最终问题集合。
        v_reasons: 判定依据。

    Returns:
        `{"_s_event": None, "priority", "_reasons", "_hints"}`。

    Note:
        v2 不再执行旧判定：没有诚实的核心事件分，`_s_event` 保持 None；`priority`
        按 v2 问题严重度取最重一档；`_reasons` 用 v2 判定依据。索引行的 `score`
        因此为 null（契约允许），但字段仍在。
    """
    str_priority = P2
    for js_issue in v_issues:
        str_severity = str(js_issue.get("severity") or "")
        if str_severity == P0:
            str_priority = P0
            break
        if str_severity == P1:
            str_priority = P1
    return {"_s_event": None, "priority": str_priority,
            "_reasons": list(v_reasons), "_hints": []}


def _v2_limitations(js_frozen: Optional[Dict[str, Any]],
                    js_time_settings: Optional[Dict[str, Any]] = None,
                    v_extra: Optional[List[Dict[str, Any]]] = None
                    ) -> List[Dict[str, Any]]:
    """列出本版仍然未知或未执行的事实及影响（§7.1 limitations）。

    Args:
        js_frozen: 冻结配置校验结果，提供契约版本与正文缺失标记。
        js_time_settings: `_v2_time_settings` 的结果；缺失按“无已确认频率”处理。
        v_extra: 额外限制（例如同步偏移证据缺失）。

    Returns:
        limitations 列表；只描述“未配置/未确认/未执行”，不再声称旧模板或旧 profile
        不可用——v2 本来就只依赖冻结配置。
    """
    v_out: List[Dict[str, Any]] = []
    if (js_frozen or {}).get("legacy"):
        v_out.append({"code": "config_body_missing",
                      "detail": "任务未冻结质量配置正文，按配置契约 0 执行；"
                                "相机、关节与夹爪检查均记 insufficient，"
                                "不复用旧 profile 或全局配置"})
    if not (js_time_settings or {}).get("expected_interval_us"):
        v_out.append({
            "code": "expected_rate_not_configured",
            "detail": "配置未提供 time.streams.<reference_stream>.expected_rate_hz，"
                      "掉帧与周期偏差未评估（unknown），只报告实测分布",
        })
    v_event_limitation: Dict[str, Any] = {
        "code": "mm_event_definitions_not_configured",
        "detail": "事件定义未随配置冻结；证据窗口按标注起止时间与配置 padding 生成，"
                  "语义与边界由人工确认",
    }
    if config_contract.labels_of((js_frozen or {}).get("config")):
        v_event_limitation = {
            "code": "mm_event_definitions_configured",
            "detail": "事件定义已随配置冻结；start/end 定义只用于证据与展示，"
                      "事件语义与边界由人工确认；证据窗口按标注起止时间与配置 "
                      "padding 生成",
        }
    v_out += [
        {"code": "mm_c04_blur_reference_not_configured",
         "detail": "配置契约未提供已确认的模糊参考值，MM-C04 记不适用/未知，"
                   "不产生模糊提示"},
        {"code": "mm_c05_manual_semantics",
         "detail": "关键操作可见性、遮挡影响与抓取成功判断由人工确认；自动检查只提供证据"},
        v_event_limitation,
    ]
    for js_limitation in v_extra or ():
        if js_limitation not in v_out:
            v_out.append(dict(js_limitation))
    return v_out


def _build_v2_coverage(js_config: Any, v_frames: List[Dict[str, Any]],
                       arr_frame_us: Any
                       ) -> Tuple[List[Dict[str, Any]], List[str], Dict[str, Any]]:
    """按配置的时间声明构造时间轴覆盖，返回 `(coverage, blockers, 时间轴检查)`。

    Args:
        js_config: 冻结配置正文；只读 `time` 的预期频率与对齐声明。
        v_frames: 该集帧；只读，本函数不再从中构造相机/关节覆盖。
        arr_frame_us: 实测帧时间轴（微秒），由 `frame_times_us_tolerant` 提取。

    Returns:
        `(MM-T01/T02 覆盖, 训练阻断, 时间轴检查结果)`。相机、关节与夹爪的覆盖
        完全由各自的 MM 规则模块产生（MM-C01..C04、MM-J01..J04、MM-G01..G04），
        这里不再生成 MM-I02 声明覆盖，避免与规则覆盖重复。

    Note:
        - 预期频率只来自 `time.streams.<reference_stream>.expected_rate_hz`；
          取不到时 MM-T02 记 insufficient/unknown，不回落默认 FPS。
        - 硬拒绝只由 MM-T01 的 `hard_violation` 触发；MM-T02 缺口/掉帧/周期偏差
          只是提示。
    """
    js_time_settings = _v2_time_settings(js_config)
    js_time_axis = mm_time_axis.check_time_axis(
        arr_frame_us, js_time_settings["expected_interval_us"])
    v_blockers: List[str] = []
    if any(js_item["execution"] == mm_report.k_execution_insufficient
           for js_item in js_time_axis["coverage"]):
        v_blockers.append("stream_insufficient:time_axis")
    return list(js_time_axis["coverage"]), v_blockers, js_time_axis


def _check_events(v_events, js_features, js_profile, arr_frame_us, js_sync):
    """逐事件做物理一致性与时间边界检查。

    Args:
        v_events: 已解析的 QC 事件。
        js_features: 特征字典，取夹爪开度用于边界抽取。
        js_profile: 机器人档案，取采样率算容差。
        arr_frame_us: 逐帧微秒时间戳。
        js_sync: 同步结果；本函数当前未使用，保留以对齐调用方。

    Returns:
        `(issues 与 scores 的字典, 事件行列表, 空列表)`；第三项恒为空，保留给调用方
        解包既有三元组。

    Note:
        物理一致性覆盖 R10–R13/R17；时间边界覆盖 R05–R07，只对 GRASP/RELEASE 判定。
    """
    v_issues: List[QcIssue] = []
    f_dt_max = 1000.0 / float(js_profile.get("sampling", {}).get("fps") or 30.0)
    f_sigma = k_sync_tolerance_ms
    v_rows: List[Dict[str, Any]] = []
    # 物理一致性先算（供评分）。
    v_phys_issues, v_scores = check_physical(v_events, js_features, js_profile, arr_frame_us)
    v_issues += v_phys_issues
    for js_ev, js_score in zip([e for e in v_events if e.get("event_type") not in (None, "", "SUBTASK")],
                               v_scores):
        js_row: Dict[str, Any] = {
            "event_id": js_ev.get("event_id"), "event_type": js_ev.get("event_type"),
            "arm": js_ev.get("arm"), "s_event": js_score.get("s_event"),
            "classes_available": js_score.get("classes_available"),
            "start_error_ms": None, "end_error_ms": None, "temporal_iou": None,
            "evidence": {"start_us": None, "end_us": None, "markers": {}},
        }
        # 时间边界：仅对可抽取运动学边界的事件类型（GRASP/RELEASE）做。
        if js_ev.get("event_type") in ("GRASP", "RELEASE") and arr_frame_us.size:
            str_arm = js_ev.get("arm") or "left"
            arr_q = (js_features.get("gripper") or {}).get(
                "left" if str_arm != "right" else "right", {}).get("qpos")
            js_evt = evidence_times_ms(
                arr_q,
                int(np.searchsorted(arr_frame_us, int(js_ev.get("start_us") or 0))),
                int(np.searchsorted(arr_frame_us, int(js_ev.get("end_us") or 0))),
                arr_frame_us)
            if js_evt.get("available"):
                str_key = "grasp_start_us" if js_ev.get("event_type") == "GRASP" else "release_start_us"
                f_ev_start = js_evt.get(str_key)
                js_t = temporal_check(int(js_ev.get("start_us") or 0),
                                      int(js_ev.get("end_us") or 0), f_ev_start, None,
                                      f_dt_max, f_sigma)
                js_row["start_error_ms"] = js_t.get("start_error_ms")
                js_row["temporal_iou"] = js_t.get("temporal_iou")
                js_row["evidence"] = {"start_us": f_ev_start, "end_us": None,
                                      "markers": {"grasp_candidate_us": f_ev_start}}
                if js_t.get("rule") in ("R06", "R07"):
                    v_issues.append(QcIssue(
                        js_t["rule"], "P1" if js_t["rule"] == "R07" else "P2",
                        f"边界偏差 {js_t.get('start_error_ms', 0):.0f}ms（τ_pass={js_t['tau_pass_ms']:.0f}ms）",
                        event_id=js_ev.get("event_id"), event_type=js_ev.get("event_type"),
                        arm=js_ev.get("arm"), jump_to_us=int(js_ev.get("start_us") or 0),
                        window_us=[int(js_ev.get("start_us") or 0), int(js_ev.get("end_us") or 0)]))
        v_rows.append(js_row)
    return {"issues": v_issues, "scores": v_scores}, v_rows, []


def run_qc_package(path_input_dir: Path, str_root: str,
                   v_entries: List[Dict[str, Any]], js_parameters: Dict[str, Any],
                   js_report: Dict[str, Any],
                   str_quality_mode: str = "",
                   str_converter_version: str = "") -> Dict[str, Any]:
    """整包 QC：逐 episode 运行，产出索引、逐集报告与 provenance。

    Args:
        path_input_dir: 输入派生包目录。
        str_root: 清单里的数据集根前缀。
        v_entries: 输入版本条目，用于定位标注 JSONL 与原始条目摘要。
        js_parameters: 任务参数，含 bindings、template、episodes 与源包标识；新版模式
            另读任务冻结的身份、配置与标注摘要字段。
        js_report: 内转报告，提供 recorder profile、lerobot_digest 与版本。
        str_quality_mode: 任务冻结的质检模式。`annotated_multimodal_v1` 时索引与逐集
            报告都写 schema=2；空串时回落到任务参数里的同名冻结字段。两者都没有才是
            旧任务，输出保持 schema=1 且与旧版逐字段一致。
        str_converter_version: 本 QC 转换器自己的版本，写进报告与索引的
            `execution.converter_version`；空串表示未知，绝不回落到上游转换报告里的
            `converter.version`（那是产出 LeRobot 的转换器，与执行 QC 的不是同一主体）。

    Returns:
        `{index, reports, episode_rows, sampling_rows, profile, attachments}`。

    Raises:
        QcError: 帧边界、目录布局、依赖问题，任务指定版本与当前 Worker 不一致，
            新版模式缺少必需的格式版本、身份或输入摘要，或目标不是单一 episode。

    Note:
        - 抽检报表（C-3）由 `report/sampling_report.py` 基于 `sampling_rows` 与审核
          记录快照构造，不在本函数内产出。
        - 新版模式只接受单个目标 episode：服务端按一集一报告核对索引行，多集无法用
          `identity.episode_index` 表达。
        - 新版模式的输入摘要只取任务或转换上下文里的真实值；取不到即失败，不补默认值。
        - 逐集报告里的 `_attachments` 内部键在这里弹出并聚合到返回值 `attachments`
          （含证据、候选与问题分块附件）；报告本身只保留 `evidence_index`、
          `candidates_ref` 与 `issues_ref`。
        - 问题分块后报告的 `issues` 为空：包级索引仍按完整问题集合汇总，内部键
          `_issues_all` 在索引装配后弹出。
    """
    # 比例选项先校验（§6.3）：非法值让任务立刻带明确原因失败，不做出半份 QC 再报废。
    sampling_report.validate_options(js_parameters)
    # 模式与报告格式在昂贵读帧之前定稿：旧任务（没有质量模式）判据是“质量模式缺失”
    # 而不是 schema 缺失，所以此时 schema 缺失一律按 1 处理；标注多模态模式只准写
    # schema=2，缺 schema_version 的存量任务保持旧口径，不在这里替它猜一个新版本。
    str_mode = _quality_mode_of(js_parameters, str_quality_mode)
    str_schema = _quality_schema_of(js_parameters, str_mode)
    b_mm = bool(str_mode)
    loader.load_info(path_input_dir, str_root)
    map_bindings = schema.normalize_bindings(js_parameters.get("bindings"))
    js_template = schema.normalize_template(js_parameters.get("template"))
    # 模式先定稿：新版检查不构建旧 robot profile（相机/列映射/预期频率全来自冻结
    # 配置）；索引展示版本取任务冻结字段，缺失留空，不回落 profile 默认值。
    from .profile.robot_profile import build_robot_profile, profile_digest

    if b_mm:
        js_profile = {
            "robot_profile_version": str(
                js_parameters.get("robot_profile_version") or ""),
        }
    else:
        str_recorder_profile = str(
            js_parameters.get("recorder_profile")
            or (js_report.get("provenance") or {}).get("recorder_profile")
            or "recorder-v0-force")
        js_profile = build_robot_profile(str_recorder_profile, js_report)

    # 逐 episode 元数据（长度、帧区间、相机时长）。
    try:
        map_meta = loader.read_episode_meta(path_input_dir, str_root)
    except loader.QcInputError as exc:
        raise QcError(str(exc)) from exc

    map_ann = loader.find_annotation_entries(v_entries)
    v_all_episodes = sorted(map_meta.keys()) if map_meta else sorted(map_ann.keys())

    # episodes 选择：parameters.episodes 子集（缺省全集）。
    v_sel = js_parameters.get("episodes")
    if v_sel:
        v_wanted = {int(e) for e in v_sel}
        v_all_episodes = [e for e in v_all_episodes if e in v_wanted]

    # 新版模式的身份与输入摘要在读帧之前定稿，缺项即失败。
    js_quality: Dict[str, Any] = {}
    js_frozen: Dict[str, Any] = {}
    if b_mm:
        if len(v_all_episodes) != 1:
            raise QcError(
                f"新版质检任务必须只包含一个 episode，实际 {len(v_all_episodes)} 个")
        # 先校验冻结配置再读帧：摘要不符的任务立即失败，不产出半份报告。
        js_frozen = _verify_v2_config(js_parameters)
        js_quality = _v2_package_context(js_parameters, v_entries, js_report, str_mode)

    v_reports: List[Dict[str, Any]] = []
    v_rows: List[Dict[str, Any]] = []
    # C-3：抽检/分层用的行，不进索引 schema：任务文本取 episode 记录的 instruction，
    # `s_event` 供贴阈值过采样；机器人与操作员由转换器/runner 补齐（§10.2）。
    v_sampling_rows: List[Dict[str, Any]] = []
    # 帧读取共享一轮建立的段表（§6.2）：episode 按全局边界顺序处理，每个分片顺序解码一次，
    # 不按 episode 重读全仓。逐个 episode 就地出报告，不缓存全量帧；输出再按 episode_index
    # 排序，保持顺序稳定（处理顺序只影响读取次数，不影响结果）。
    map_report: Dict[int, Dict[str, Any]] = {}
    map_sampling: Dict[int, Dict[str, Any]] = {}
    map_row: Dict[int, Dict[str, Any]] = {}
    try:
        v_frame_iter = loader.iter_episode_frames(
            path_input_dir, str_root, map_meta, v_all_episodes,
            v_columns=["index", "frame_index", "timestamp", "observation.state", "action",
                       "observation.force"])
        for n_ep, v_frames in v_frame_iter:
            js_meta = map_meta.get(n_ep, {})
            js_ann = loader.load_episode_annotations(path_input_dir, str_root, n_ep,
                                                     map_ann.get(n_ep))
            n_len = int(js_meta.get("length") or len(v_frames))
            # annotation_digest：该 episode JSONL 条目的内容摘要（§11.4）。
            str_ann_digest = _annotation_digest(map_ann.get(n_ep))
            if b_mm:
                # 服务端按任务提交摘要核验报告与索引行：报告写任务值；清单条目另有
                # 内容摘要时必须一致，否则说明读到的标注不是本次提交的那一份。
                str_row_digest = str(js_quality["annotation_digest"])
                js_entry = map_ann.get(n_ep) or {}
                if js_entry.get("sha256") and str_ann_digest != str_row_digest:
                    raise QcError(
                        f"episode {n_ep} 的标注条目摘要与任务提交摘要不一致")
                js_rep, js_v1 = run_episode_qc_v2_with_meta(
                    _v2_episode_input(n_ep, n_len, js_ann, str_row_digest, js_quality,
                                      str_converter_version, path_input_dir),
                    js_parameters.get("bindings"), js_template, js_profile,
                    map_bindings, js_report, v_frames, str_mode=str_mode,
                    js_parameters=js_parameters)
            else:
                js_v1 = run_episode_qc(
                    {"episode_index": n_ep, "annotation": js_ann,
                     "annotation_digest": str_ann_digest,
                     "length": n_len},
                    js_parameters.get("bindings"), js_template, js_profile,
                    map_bindings, js_report, v_frames)
                js_rep = js_v1
                str_row_digest = str_ann_digest
            map_report[n_ep] = js_rep
            map_sampling[n_ep] = {
                "episode_index": n_ep,
                # 绑定本轮用：抽样统计只认 qc_ref.annotation_digest 与该 episode 当前摘要
                # 一致的审核。
                "annotation_digest": str_row_digest,
                "decision": js_rep["decision"],
                "score": (round(js_v1["_s_event"] * 100)
                          if js_v1.get("_s_event") is not None else None),
                "s_event": js_v1.get("_s_event"),
                "priority": js_v1["priority"],
                "task": ((js_ann.get("episode") or {}).get("instruction") or {}).get("text"),
            }
            map_row[n_ep] = {
                "episode_index": n_ep, "decision": js_rep["decision"],
                # QC 分（§11.2 示例的 0–100 量纲）：核心事件最差 S_event ×100，越低越不确定；
                # `null` 表示没有可用核心事件分。
                "score": (round(js_v1["_s_event"] * 100)
                          if js_v1.get("_s_event") is not None else None),
                "annotation_digest": str_row_digest,
                "outcome": (js_ann.get("episode") or {}).get("outcome"),
                "priority": js_v1["priority"],
            }
    except loader.QcInputError as exc:
        # 帧边界/布局/依赖问题都是输入不可用：转成任务级的 QcError，带原文原因失败。
        raise QcError(str(exc)) from exc

    # 附件文本只留在包级返回值里：逐集报告写回时不能带下划线内部键。
    v_attachments: List[Dict[str, Any]] = []
    for n_ep in sorted(map_report):
        js_rep = map_report[n_ep]
        v_attachments.extend(js_rep.pop("_attachments", []) or [])
        v_reports.append(js_rep)
        v_sampling_rows.append(map_sampling[n_ep])
        v_rows.append(map_row[n_ep])

    if b_mm:
        for js_rep in v_reports:
            str_status = (js_rep.get("execution") or {}).get("status")
            if str_status != mm_report.k_execution_completed:
                raise QcError("新版质检未完成：报告 execution.status 不是 completed")

    js_source = {
        "package_id": js_parameters.get("source_package_id"),
        "version": js_parameters.get("source_version"),
        "manifest_digest": js_parameters.get("manifest_digest"),
        # 新版模式的原始摘要与报告 inputs.raw.digest 同源；旧路径保持任务参数原值。
        "raw_digest": (js_quality.get("raw_digest") if b_mm
                       else js_parameters.get("raw_digest")),
        "hdf5_source": (js_report.get("source") or {}),
        "lerobot_digest": (js_report.get("provenance") or {}).get("lerobot_digest"),
    }
    js_versions = {
        "ontology_version": js_parameters.get("ontology_version") or cache.k_ontology_version,
        "binding_digest": schema.binding_digest(js_parameters.get("bindings")),
        "template_versions": {js_template.get("template"): js_template.get("template_version")},
        "qc_rule_version": cache.k_qc_rule_version,
        "extractor_version": cache.k_extractor_version,
        "robot_profile_version": js_profile.get("robot_profile_version"),
        "calibration_version": None,
    }
    js_index = json_report.build_index(js_source, js_versions, v_rows)
    js_index["robot_profile_digest"] = profile_digest(js_profile)
    # 报告格式版本取前面定稿的结果：旧任务按 1，新版任务走到这里时已确认是 2。
    # 不能只靠 build_index 的常量兜底，否则任务指定的旧格式与索引实际版本会不一致。
    js_index["schema_version"] = int(str_schema)
    # 任务参数指定的版本必须与当前 Worker 一致：新 Worker 不得为排队中的任务静默换用
    # 另一套规则或档案。
    for str_field in ("qc_rule_version", "extractor_version", "ontology_version", "robot_profile_version"):
        if js_parameters.get(str_field) and js_parameters[str_field] != js_index.get(str_field):
            raise QcError(f"任务指定的{str_field}与当前Worker不一致，请使用匹配的Worker")
    if js_parameters.get("template_versions") and js_parameters["template_versions"] != js_index["template_versions"]:
        raise QcError("任务指定的template_versions与当前Worker不一致，请使用匹配的Worker")
    if js_parameters.get("qc_config_version"):
        if js_parameters["qc_config_version"] != "quality_workflow_defaults_v1":
            raise QcError("不支持任务指定的质检配置版本")
        js_index["effective_config"] = {
            "config_version": js_parameters["qc_config_version"],
            "bindings": js_parameters.get("bindings") or [],
            "template": js_template,
            "robot_profile": js_profile,
        }
    if b_mm:
        # 索引与逐集报告必须同为 schema=2：索引在旧字段之外增加包级身份、输入、覆盖与
        # 判定；episodes 行原样保留，旧读取方按原键继续工作。
        js_index = json_report.build_index_v2(
            _v2_package_body(js_quality, js_profile, js_template, map_bindings,
                             v_reports, js_report, js_frozen, str_converter_version),
            js_index)
        # 包级索引已取走完整问题集合；逐集报告不能带内部键。
        for js_rep in v_reports:
            js_rep.pop("_issues_all", None)
    return {"index": js_index, "reports": v_reports, "episode_rows": v_rows,
            "sampling_rows": v_sampling_rows, "profile": js_profile,
            "attachments": v_attachments}


def _v2_text(opt_value: Any, str_name: str) -> str:
    """取新版模式必需的非空文本字段；缺失或空白即失败。"""
    str_text = str(opt_value or "").strip()
    if not str_text:
        raise QcError(f"新版质检任务缺少 {str_name}")
    return str_text


def _quality_mode_of(js_parameters: Any, str_quality_mode: str) -> str:
    """定稿质检模式：显式入参优先，其次任务参数；空串表示旧任务。

    Args:
        js_parameters: 任务参数；新版任务在这里带 runner 注入的 `quality_mode`。
        str_quality_mode: 转换器显式传入的模式。

    Returns:
        模式字符串；空串表示按旧流程执行。

    Raises:
        QcError: 模式取值不是本版本支持的唯一新版模式。

    Note:
        模式决定报告格式、检查规则与失败口径，未知模式既不能按旧流程静默放行（会让
        任务按 schema=1 接收），也不能继续执行到读帧后才失败。
    """
    str_mode = str(str_quality_mode or "").strip()
    if not str_mode:
        str_mode = str((js_parameters or {}).get("quality_mode") or "").strip()
    if str_mode and str_mode != mm_report.k_mode_annotated_multimodal_v1:
        raise QcError(f"不支持的新版质检模式：{str_mode!r}")
    return str_mode


def _quality_schema_of(js_parameters: Any, str_mode: str) -> str:
    """定稿报告格式版本：按模式给出唯一允许值，显式值不合规即失败。

    Args:
        js_parameters: 任务参数；新版任务在这里带冻结的
            `quality_report_schema_version`。
        str_mode: `_quality_mode_of` 的结果；空串表示旧流程。

    Returns:
        `"1"`（旧流程）或 `"2"`（annotated_multimodal_v1）。

    Raises:
        QcError: 显式格式版本不是该模式允许的值，或类型不是整数/整数字符串。

    Note:
        - annotated_multimodal_v1（新版）：缺 schema 按 2 继续（存量兼容任务没有该
          字段，报告模型也只有 2）；显式只准 2，给 1/3/布尔/浮点/字符串一律失败。
        - 旧流程（无质量模式）：缺 schema 按 1；显式 1 按 1；显式 2/3 等一律失败，
          不允许用 schema=2 冒充旧报告正文。
        - 两个分支都不产出未实现的第三个版本。
    """
    opt_schema = (js_parameters or {}).get("quality_report_schema_version")
    if opt_schema is None or str(opt_schema).strip() == "":
        return str(k_supported_report_schema_version) if str_mode else \
            str(k_legacy_report_schema_version)
    if isinstance(opt_schema, bool) or not isinstance(opt_schema, (int, str)):
        raise QcError(f"质检报告格式版本类型非法：{opt_schema!r}")
    str_schema = str(opt_schema).strip()
    if not str_schema.isdigit():
        raise QcError(f"质检报告格式版本非法：{opt_schema!r}")
    str_schema = str(int(str_schema))
    str_expect = (str(k_supported_report_schema_version) if str_mode
                  else str(k_legacy_report_schema_version))
    if str_schema != str_expect:
        raise QcError(
            f"质检报告格式版本不符：当前模式只支持 {str_expect}，任务指定 {opt_schema!r}")
    return str_schema


def _v2_uint(opt_value: Any, str_name: str) -> int:
    """取新版模式必需的非负整数；布尔、字符串、负值与缺失都失败。"""
    if isinstance(opt_value, bool) or not isinstance(opt_value, int) or opt_value < 0:
        raise QcError(f"新版质检任务缺少合法的 {str_name}：{opt_value!r}")
    return int(opt_value)


def _raw_mapping_digest(v_entries: List[Dict[str, Any]]) -> str:
    """按服务端 `rawMappingDigest` 的口径对 raw 条目取摘要。

    Args:
        v_entries: 输入版本清单条目。

    Returns:
        raw 条目 `path → blob_id` 映射的规范 JSON 的 SHA-256。

    Raises:
        QcError: 没有任何带 blob_id 的 raw 条目，无法给出真实摘要。

    Note:
        服务端把同一映射的摘要写进流转记录 `raw_digest` 并按它核验报告；这里按相同
        排序与分隔符重算，条目顺序不影响结果。raw 条目缺 path 或 blob_id 时口径无法
        复现，按摘要不可得失败，不跳过该条目另算一份。
    """
    js_raw: Dict[str, str] = {}
    for js_entry in v_entries or ():
        if not isinstance(js_entry, dict):
            continue
        if str(js_entry.get("role") or "") != "raw":
            continue
        str_path = str(js_entry.get("path") or "")
        str_blob_id = str(js_entry.get("blob_id") or "")
        if not str_path or not str_blob_id:
            raise QcError("新版质检报告缺少原始输入摘要：输入清单的 raw 条目缺少 "
                          "path 或 blob_id，无法按服务端口径重算")
        js_raw[str_path] = str_blob_id
    if not js_raw:
        raise QcError("新版质检报告缺少原始输入摘要：任务未提供 raw_digest，"
                      "输入清单也没有 raw 条目")
    str_canonical = json.dumps(js_raw, ensure_ascii=False, sort_keys=True,
                               separators=(",", ":"))
    return hashlib.sha256(str_canonical.encode("utf-8")).hexdigest()


def _quality_raw_digest(js_parameters: Dict[str, Any], v_entries: List[Dict[str, Any]],
                        js_report: Dict[str, Any]) -> str:
    """取原始输入摘要：任务冻结值优先，其次转换上下文，取不到即失败。

    Args:
        js_parameters: 任务参数，读 `raw_digest`。
        v_entries: 输入版本清单条目。
        js_report: 内转报告，读 `provenance.raw_digest` 或 `source.raw_digest`。

    Returns:
        非空摘要文本。

    Raises:
        QcError: 三处都取不到真实摘要。

    Note:
        不回落到 manifest 摘要或空串：服务端按流转记录的 raw 摘要逐字比对，
        错摘要会让整份报告被拒，必须在写产物前失败。
    """
    str_task = str(js_parameters.get("raw_digest") or "")
    if str_task:
        return str_task
    js_prov = (js_report or {}).get("provenance") or {}
    for js_source in (js_prov, (js_report or {}).get("source") or {}):
        str_recorded = str((js_source or {}).get("raw_digest") or "")
        if str_recorded:
            return str_recorded
    return _raw_mapping_digest(v_entries)


def _v2_package_context(js_parameters: Dict[str, Any], v_entries: List[Dict[str, Any]],
                        js_report: Dict[str, Any], str_mode: str) -> Dict[str, Any]:
    """把任务冻结字段整理成新版报告的身份、输入与配置来源。

    Args:
        js_parameters: 任务参数，含源包/版本、提交与身份、配置引用与标注摘要。
        v_entries: 输入版本清单条目，用于重算原始输入摘要。
        js_report: 内转报告，仅用于原始输入摘要的既有回退；不取派生内容摘要。
        str_mode: 任务冻结的质检模式。

    Returns:
        逐集报告与包级索引共用的上下文字典。

    Raises:
        QcError: 身份、源版本、标注或配置等必需字段缺失或非法；派生摘要允许缺失。

    Note:
        - `annotation.version` 取任务值；任务未冻结时用 `source_version`：质检任务
          与标注发布在同一命令里创建，两者同号。
        - `derived_version` 优先取任务冻结值；缺失时沿用 `source_version`（历史 v2
          契约）。`derived_digest` 只取任务冻结值，绝不使用转换报告的
          `provenance.lerobot_digest`（那是派生内容摘要，不是服务端核验的清单摘要）。
          仅当派生版本与源版本是同一个绑定版本时，才允许用任务的 `manifest_digest`
          回退；否则保持空串。
        - 规则与提取器版本不在这里写死：报告模型取本 Worker 实际执行的模块常量。
    """
    n_source_version = _v2_uint(js_parameters.get("source_version"), "source_version")
    opt_ann_version = js_parameters.get("annotation_version")
    n_ann_version = (_v2_uint(opt_ann_version, "annotation_version")
                     if opt_ann_version is not None and opt_ann_version != ""
                     else n_source_version)
    opt_derived_version = js_parameters.get("derived_version")
    n_derived_version = (_v2_uint(opt_derived_version, "derived_version")
                         if opt_derived_version is not None
                         and opt_derived_version != ""
                         else n_source_version)
    str_derived_digest = str(js_parameters.get("derived_digest") or "")
    if not str_derived_digest and n_derived_version == n_source_version:
        str_derived_digest = str(js_parameters.get("manifest_digest") or "")
    return {
        "mode": str_mode,
        "project_id": _v2_text(js_parameters.get("project_id"), "project_id"),
        "package_id": _v2_text(js_parameters.get("source_package_id"),
                               "source_package_id"),
        "submission_id": _v2_text(js_parameters.get("submission_id"), "submission_id"),
        "task_id": _v2_text(js_parameters.get("task_id"), "task_id"),
        "round": _v2_uint(js_parameters.get("workflow_round"), "workflow_round"),
        "generation": _v2_uint(js_parameters.get("quality_generation"),
                               "quality_generation"),
        "attempt": _v2_uint(js_parameters.get("quality_attempt"), "quality_attempt"),
        "source_version": n_source_version,
        "manifest_digest": str(js_parameters.get("manifest_digest") or ""),
        "derived_version": n_derived_version,
        "derived_digest": str_derived_digest,
        "raw_digest": _quality_raw_digest(js_parameters, v_entries, js_report),
        "annotation_version": n_ann_version,
        "annotation_digest": _v2_text(js_parameters.get("annotation_digest"),
                                      "annotation_digest"),
        "config_id": _v2_text(js_parameters.get("quality_config_id"),
                              "quality_config_id"),
        "config_digest": _v2_text(js_parameters.get("quality_config_digest"),
                                  "quality_config_digest"),
        "calibration_version": str(js_parameters.get("calibration_version") or ""),
        "worker_version": str(js_parameters.get("worker_version") or ""),
    }


def _v2_episode_input(n_episode: int, n_len: int, js_ann: Dict[str, Any],
                      str_ann_digest: str, js_quality: Dict[str, Any],
                      str_converter_version: str, path_input_dir: Optional[Path] = None
                      ) -> Dict[str, Any]:
    """把包级上下文投影成单集 v2 入口的输入。

    Args:
        n_episode: 该集序号。
        n_len: 该集长度（帧）。
        js_ann: 该集标注 JSONL 内容。
        str_ann_digest: 服务端核验用的标注摘要。
        js_quality: 包级上下文。
        str_converter_version: 执行本轮 QC 的转换器版本。
        path_input_dir: 已规划输入所在目录。

    Returns:
        单集输入字典；身份、输入与配置字段与包级索引同源。
    """
    js_out = dict(js_quality)
    js_out.update({
        "episode_index": int(n_episode),
        "annotation": js_ann,
        "annotation_digest": str(str_ann_digest),
        "length": int(n_len),
        "converter_version": str_converter_version,
        # 规则模块只读该目录下的已规划输入（视频段）；目录由包级入口传入，空串表示
        # 未经过两阶段下载，相机检查按 insufficient 处理。
        "_input_dir": str(path_input_dir or ""),
    })
    return js_out


def _v2_package_decision(v_reports: List[Dict[str, Any]]) -> Tuple[str, List[str]]:
    """按单集判定的固定顺序聚合包级结论。

    Args:
        v_reports: 已按 episode_index 排序的 schema=2 报告。

    Returns:
        `(包级结论, 判定依据)`；结论取各集最严重的一档，依据逐集前缀集号。

    Raises:
        QcError: 没有可汇总的报告。

    Note:
        严重顺序与单集聚合一致：执行失败 > 硬拒绝 > 复核 > 通过。包级聚合不重算
        单集规则，避免同一份证据在两处得出不同结论。
    """
    v_order = (mm_report.k_decision_pass, mm_report.k_decision_review,
               mm_report.k_decision_reject, mm_report.k_decision_qc_failed)
    map_rank = {str_decision: n_rank for n_rank, str_decision
                in enumerate(v_order)}
    if not v_reports:
        raise QcError("新版质检包没有可汇总的 episode 报告")
    n_worst = max(map_rank.get(str(js_rep.get("decision")), len(v_order) - 1)
                  for js_rep in v_reports)
    v_reasons: List[str] = []
    for js_rep in v_reports:
        if js_rep.get("decision") == mm_report.k_decision_pass:
            continue
        str_prefix = f"episode {js_rep.get('identity', {}).get('episode_index')}："
        v_own = [str(str_reason) for str_reason in
                 (js_rep.get("decision_reasons") or [])]
        if not v_own:
            v_own = [str(js_rep.get("decision"))]
        for str_reason in v_own:
            str_line = str_prefix + str_reason
            if str_line not in v_reasons:
                v_reasons.append(str_line)
    return v_order[n_worst], v_reasons


def _v2_package_body(js_quality: Dict[str, Any], js_profile: Dict[str, Any],
                     js_template: Dict[str, Any], map_bindings: Dict[str, str],
                     v_reports: List[Dict[str, Any]], js_report: Dict[str, Any],
                     js_frozen: Optional[Dict[str, Any]] = None,
                     str_converter_version: str = ""
                     ) -> Dict[str, Any]:
    """构造包级 schema=2 报告模型，作为新版索引的契约字段来源。

    Args:
        js_quality: 包级上下文。
        js_profile: 机器人档案。
        js_template: 任务模板。
        map_bindings: label_id 到事件类型的绑定表。
        v_reports: 已排序的 schema=2 单集报告。
        js_report: 内转报告，取 converter 版本。
        js_frozen: 冻结配置校验结果，提供契约版本与正文缺失标记。

    Returns:
        `mm_report.build_mm_report` 的产物；coverage 为带 episode_index 的逐集逐流行，
        issues 为带 episode_index 的问题合集。

    Raises:
        QcError: 没有报告，或结论/问题不满足 schema=2 契约。
        ValueError: 覆盖项或问题元素结构非法。

    Note:
        limitations 记录本版仍未实现的能力，不能用空 issues 表示检查通过；
        training_blockers 跨集去重并保持首次出现顺序。
    """
    str_decision, v_reasons = _v2_package_decision(v_reports)
    v_coverage: List[Dict[str, Any]] = []
    v_issue_summaries: List[Dict[str, Any]] = []
    v_blockers: List[str] = []
    for js_rep in v_reports:
        n_episode = int((js_rep.get("identity") or {}).get("episode_index") or 0)
        for js_item in js_rep.get("coverage") or ():
            v_coverage.append({
                "episode_index": n_episode,
                "stream": js_item.get("stream"),
                "rule": js_item.get("rule"),
                "execution": js_item.get("execution"),
                "result": js_item.get("result"),
                "sample_count": js_item.get("sample_count"),
                "reason": js_item.get("reason"),
            })
        # 包级索引不再汇总完整问题（§7.4）：只保留每集计数与 issues_ref，
        # 完整内容从单集报告/分片读取，避免包级索引随问题总量膨胀。
        js_summary = js_rep.get("issue_summary") or {}
        js_ref = js_rep.get("issues_ref") if isinstance(
            js_rep.get("issues_ref"), dict) else None
        v_all_issues = js_rep.get("_issues_all")
        if v_all_issues is None:
            v_all_issues = js_rep.get("issues") or ()
        b_merged = bool(js_rep.get("issues_merged", False))
        if js_summary:
            n_count = int(js_summary.get("count"))
            n_must = int(js_summary.get("must_handle_count"))
        elif b_merged:
            # 合并后单条代表多行：计数按 merged_count 汇总，不能按条数缩水。
            n_count = sum(int(js_issue.get("merged_count") or 1)
                          for js_issue in v_all_issues)
            n_must = sum(int(js_issue.get("merged_count") or 1)
                         for js_issue in v_all_issues
                         if js_issue.get("must_handle", True))
        else:
            n_count = len(v_all_issues)
            n_must = sum(1 for js_issue in v_all_issues
                         if js_issue.get("must_handle", True))
        # additive counts：P/M 是审核投影行数，R 是原始明细行数。
        # R 优先取已发布 issues_ref.count；否则按完整 _issues_all/内联独立计算，
        # 不借助历史 `issue_summary`（该字段当前不是生产报告字段）。旧字段
        # count/must_handle_count 仍按原分支原样输出。
        if js_ref is not None and "count" in js_ref:
            n_detail_rows = int(js_ref["count"])
        elif b_merged:
            n_detail_rows = sum(int(js_issue.get("merged_count") or 1)
                                for js_issue in v_all_issues)
        else:
            n_detail_rows = len(v_all_issues)
        v_inline_issues = js_rep.get("issues") if isinstance(
            js_rep.get("issues"), list) else []
        if b_merged:
            n_review_rows = len(v_inline_issues)
            n_must_rows = sum(1 for js_issue in v_inline_issues
                              if isinstance(js_issue, dict)
                              and js_issue.get("must_handle", True))
        else:
            n_review_rows = n_detail_rows
            n_must_rows = sum(1 for js_issue in v_all_issues
                              if js_issue.get("must_handle", True))
        v_issue_summaries.append({
            "episode_index": n_episode,
            "count": n_count,
            "must_handle_count": n_must,
            "counts": {"version": 1, "review_rows": n_review_rows,
                       "must_handle_rows": n_must_rows,
                       "detail_rows": n_detail_rows},
            "issues_merged": b_merged,
            "issues_ref": js_ref,
        })
        for str_blocker in js_rep.get("training_blockers") or ():
            if str_blocker not in v_blockers:
                v_blockers.append(str_blocker)
    js_execution = {
        "status": mm_report.k_execution_completed,
        "worker_version": str(js_quality.get("worker_version") or ""),
        # QC converter 自身的版本，不是上游转换器的版本：完成回报会与包的
        # converted_by 标签、任务 converter_version 三方核对并写入 qc_ref。
        # 缺失留空串表示未知，不回落到内转报告（见 `_v2_episode_execution` 的说明）。
        "converter_version": str(str_converter_version or ""),
    }
    js_package = mm_report.build_mm_report(
        _v2_package_identity(js_quality, v_reports),
        _v2_inputs(js_quality, js_report),
        _v2_configuration(js_quality, js_template, js_profile, map_bindings,
                          str(js_quality.get("mode") or ""), js_frozen),
        js_execution, v_coverage, str_decision, [],
        v_decision_reasons=v_reasons,
        v_limitations=_v2_limitations(
            js_frozen,
            _v2_time_settings((js_frozen or {}).get("config") or {})),
        v_training_blockers=v_blockers)
    # 包级索引只放逐集摘要；完整问题留在单集报告与 qc/issues 分片。
    js_package["issue_summaries"] = v_issue_summaries
    return js_package


def _v2_package_identity(js_quality: Dict[str, Any],
                         v_reports: List[Dict[str, Any]]) -> Dict[str, Any]:
    """构造包级身份：任务/项目/包与本次检查的集范围。

    Args:
        js_quality: 包级上下文。
        v_reports: 已排序的 schema=2 单集报告。

    Returns:
        含八个身份字段的字典，另附 `episode_indices` 记录本次范围。

    Note:
        新版任务只检一集，`episode_index` 取该集；多集时留空串而由
        `episode_indices` 给出完整范围，不把首集冒充唯一目标。
    """
    js_out: Dict[str, Any] = {str_field: "" for str_field in mm_report.k_identity_fields}
    for str_field in ("project_id", "package_id", "submission_id", "task_id",
                      "round", "generation", "attempt"):
        js_out[str_field] = js_quality.get(str_field, "")
    v_episodes = [int((js_rep.get("identity") or {}).get("episode_index") or 0)
                  for js_rep in v_reports]
    js_out["episode_index"] = v_episodes[0] if len(v_episodes) == 1 else ""
    js_out["episode_indices"] = v_episodes
    return js_out


def _annotation_digest(js_entry: Optional[Dict[str, Any]]) -> str:
    """取标注条目的内容摘要：优先用条目 sha256，否则由 blob_id 派生。

    Args:
        js_entry: 标注条目；None 表示该集没有标注。

    Returns:
        十六进制摘要；未标注返回空串。
    """
    if not js_entry:
        return ""
    if js_entry.get("sha256"):
        return str(js_entry["sha256"])
    return hashlib.sha256(str(js_entry.get("blob_id") or "").encode()).hexdigest()
