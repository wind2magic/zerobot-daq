"""自动化事件 QC 单元测试（阶段 B，方案 §7–§8、§11.2–§11.4）。

覆盖：规则字典、评分与三态判定、缓存键与过期、profile 版本注册表、事件分与
核心事件取 min、R23 提示、R24 采集模式矛盾、绑定/模板。全部纯逻辑，不需要
LeRobot/pandas（特征层从内存结构构造）。
"""

from __future__ import annotations

import json
import sys
import types
from pathlib import Path

import numpy as np
import pytest

k_repo_root = Path(__file__).resolve().parents[2]
for str_path in (str(k_repo_root / "python"), str(k_repo_root / "worker")):
    if str_path not in sys.path:
        sys.path.insert(0, str_path)

from qc.decision.decision import decide
from qc.event_qc.fsm import (check_collection_mode, check_completeness, check_semantics,
                             check_sequence)
from qc.event_qc.issue import P0, P2
from qc.event_qc.physical import check_physical, score_event
from qc.event_qc.structure import check_exclusive_overlap, check_structure
from qc.event_qc.temporal import temporal_check, tolerances_ms
from qc.features import gripper, proprio
from qc.io import schema
from qc.pipeline import integrity_issues, resolve_events, run_episode_qc
from qc.profile.robot_profile import QcProfileError, build_robot_profile, profile_digest
from qc.report.json_report import build_index, render_html
from qc.report.sampling_report import (blind_audit_flags, build_report, ratios_for_stage,
                                       resolve_stage, select_audit_samples)
from qc.scoring.scorer import min_core_score, report_scores
from qc.sync.synchronize import synchronize
from qc.versions.cache import cache_key, is_stale, select_changed_episodes, task_idempotency_key


# ---------------------------------------------------------------- helpers

def _frames(n_len, arr_state, arr_action=None, arr_force=None, dt=1 / 30.0):
    v_frames = []
    for i in range(n_len):
        js_row = {"index": i, "frame_index": i, "timestamp": i * dt,
                  "observation.state": list(arr_state[i])}
        if arr_action is not None:
            js_row["action"] = list(arr_action[i])
        if arr_force is not None:
            js_row["force_sensor"] = list(arr_force[i])
        v_frames.append(js_row)
    return v_frames


def _state16(qpos_left_gripper=1.0, qpos_right_gripper=1.0):
    """构造 16 维 state：左右臂 7 关节全 0，夹爪分别取给定值。"""
    v = [0.0] * 16
    v[7] = qpos_left_gripper
    v[15] = qpos_right_gripper
    return v


# ---------------------------------------------------------------- profile (B-5)

def test_profile_versions_and_force_presence():
    js_a = build_robot_profile("recorder-v0")
    js_b = build_robot_profile("recorder-v0-force")
    assert js_a["force"]["present"] is False
    assert js_b["force"]["present"] is True
    assert js_a["signal_map"]["state_dim"] == 16
    assert js_a["gripper"]["convention"] == "CR1"
    assert js_a["ee"]["tool_offset_m"] == 0.15
    # 版本不同 → profile 摘要不同（provenance 可区分）。
    assert profile_digest(js_a) != profile_digest(js_b)


def test_profile_rejects_unknown_version():
    with pytest.raises(QcProfileError):
        build_robot_profile("recorder-unknown")


def test_profile_mismatch_with_report_is_rejected():
    with pytest.raises(QcProfileError):
        build_robot_profile("recorder-v0-force",
                            {"provenance": {"recorder_profile": "recorder-v0"}})


# ---------------------------------------------------------------- structure

def _ev(str_type, n_start, n_end, str_arm="left", str_id="e1", str_kind="interval"):
    return {"event_id": str_id, "event_type": str_type, "kind": str_kind,
            "start_us": n_start, "end_us": n_end, "arm": str_arm}


def test_structure_r01_r02():
    v = [{"event_id": "a", "event_type": "GRASP", "kind": "interval", "start_us": 100, "end_us": 100, "arm": "left"},
         {"event_id": "b", "event_type": "LIFT", "kind": "interval", "start_us": 0, "end_us": 9999, "arm": "left"}]
    v_rules = {js.rule for js in check_structure(v, 1000, {})}
    assert "R01" in v_rules  # start>=end
    assert "R02" in v_rules  # 越界


def test_structure_r03_duplicate_iou():
    v = [_ev("GRASP", 0, 100, str_id="a"), _ev("GRASP", 5, 105, str_id="b")]
    v_rules = {js.rule for js in check_structure(v, 1000, {})}
    assert "R03" in v_rules


def test_exclusive_overlap_same_arm_but_adjacent_ok():
    # [0,100) 与 [100,200) 紧邻不算重叠。
    assert check_exclusive_overlap([_ev("GRASP", 0, 100, str_id="a"),
                                    _ev("LIFT", 100, 200, str_id="b")]) == []
    # 同臂相交 → R04。
    v = check_exclusive_overlap([_ev("GRASP", 0, 150, str_id="a"),
                                 _ev("LIFT", 100, 200, str_id="b")])
    assert [js.rule for js in v] == ["R04"]
    # 不同臂可并行。
    assert check_exclusive_overlap([_ev("GRASP", 0, 150, "left", "a"),
                                    _ev("LIFT", 100, 200, "right", "b")]) == []


@pytest.mark.parametrize("str_arm", ["both", None])
@pytest.mark.parametrize("str_other", ["left", "right", "both"])
def test_exclusive_overlap_intersects_both_arms(str_arm, str_other):
    v_issues = check_exclusive_overlap([_ev("GRASP", 0, 150, str_arm, "a"),
                                        _ev("LIFT", 100, 200, str_other, "b")])
    assert [js.rule for js in v_issues] == ["R04"]
    assert v_issues[0].arm == str_other
    assert check_exclusive_overlap([_ev("GRASP", 0, 100, str_arm, "a"),
                                    _ev("LIFT", 100, 200, str_other, "b")]) == []


def test_structure_duplicates_respect_arm_scope():
    v_events = [_ev("GRASP", 0, 100, "left", "a"),
                _ev("GRASP", 0, 100, "right", "b")]
    assert check_structure(v_events, 1000, {}) == []
    for str_arm in ("both", None, "left"):
        v_events[1]["arm"] = str_arm
        assert [js.rule for js in check_structure(v_events, 1000, {})] == ["R03"]


# ---------------------------------------------------------------- temporal

def test_tolerances_floor_and_scaling():
    f_pass, f_severe = tolerances_ms(10.0, 5.0)
    assert f_pass == 100.0 and f_severe == 250.0
    f_pass2, _ = tolerances_ms(100.0, 5.0)  # 3*100=300 > 100
    assert f_pass2 == 300.0


def test_temporal_rules():
    # 偏差 40ms < τ_pass=100 → R05。
    js_ok = temporal_check(1_040_000, 1_500_000, 1_000_000, None, 10.0, 5.0)
    assert js_ok["rule"] == "R05"
    # 偏差 180ms ∈ (100,250] → R06。
    js_warn = temporal_check(1_180_000, 1_500_000, 1_000_000, None, 10.0, 5.0)
    assert js_warn["rule"] == "R06"
    # 偏差 400ms > 250 → R07。
    js_severe = temporal_check(1_400_000, 1_500_000, 1_000_000, None, 10.0, 5.0)
    assert js_severe["rule"] == "R07"


# ---------------------------------------------------------------- scoring/physical

def test_gripper_platform_detects_grasp():
    arr = np.array([1.0, 1.0, 0.9, 0.5, 0.407, 0.407, 0.407])
    js = gripper.grasp_platform(arr, 0, arr.size, f_empty_threshold=0.05)
    assert js["grasped"] is True
    assert js["closed_plateau"] > 0.3
    arr_empty = np.array([1.0, 0.5, 0.02, 0.0, 0.0])
    js_empty = gripper.grasp_platform(arr_empty, 0, arr_empty.size)
    assert js_empty["grasped"] is False


def test_event_score_uses_only_available_classes():
    # 无 URDF、无标定：只有 G 类可用。
    n_len = 30
    v_state = [_state16(qpos_left_gripper=(1.0 if i < 5 else 0.4)) for i in range(n_len)]
    v_frames = _frames(n_len, v_state)
    js_features = {
        "gripper": gripper.extract_gripper_features(v_frames),
        "ee": {"available": False},
        "vision": {"available": False},
    }
    arr_frame_us = np.arange(n_len) * (1_000_000 // 30)
    js_ev = {"event_type": "GRASP", "start_us": 0, "end_us": int(arr_frame_us[-1]),
             "kind": "interval", "arm": "left", "event_id": "g1"}
    js_score = score_event(js_ev, js_features, {}, arr_frame_us)
    assert js_score["available"] is True
    assert js_score["classes_available"] == ["G"]
    assert js_score["core"] is True


def test_physical_r17_and_conflict():
    n_len = 30
    # 空抓（闭合到 0）：GRASP 的 G 分很低 → 物理冲突（R10）+ 证据类别 <2（R17）。
    v_state = [_state16(qpos_left_gripper=(1.0 if i < 5 else 0.0)) for i in range(n_len)]
    v_frames = _frames(n_len, v_state)
    js_features = {"gripper": gripper.extract_gripper_features(v_frames),
                   "ee": {"available": False}, "vision": {"available": False}}
    arr_frame_us = np.arange(n_len) * (1_000_000 // 30)
    js_ev = {"event_type": "GRASP", "start_us": 0, "end_us": int(arr_frame_us[-1]),
             "kind": "interval", "arm": "left", "event_id": "g1"}
    v_issues, _ = check_physical([js_ev], js_features, {}, arr_frame_us)
    v_rules = {js.rule for js in v_issues}
    assert "R17" in v_rules
    assert "R10" in v_rules


# ---------------------------------------------------------------- fsm / completeness

def test_sequence_illegal_transition_and_retry_limit():
    js_template = schema.default_template()
    # RELEASE → LIFT 非法。
    v = [_ev("APPROACH", 0, 10, str_id="a"), _ev("GRASP", 10, 20, str_id="b"),
         _ev("LIFT", 20, 30, str_id="c"), _ev("TRANSPORT", 30, 40, str_id="d"),
         _ev("PLACE", 40, 50, str_id="e"), _ev("RELEASE", 50, 60, str_id="f"),
         _ev("LIFT", 60, 70, str_id="g")]
    v_rules = [js.rule for js in check_sequence(v, js_template)]
    assert "R09" in v_rules


def test_completeness_r14_r18_r23():
    js_template = schema.default_template()
    # 缺全部必需事件 + outcome 缺失 + 无 instruction → R14/R18/R23。
    v_rules = {js.rule for js in check_completeness([], js_template, {})}
    assert {"R14", "R18", "R23"} <= v_rules
    # failure 无 failures → R18。
    v_rules2 = {js.rule for js in check_completeness(
        [], js_template, {"outcome": "failure", "failures": []})}
    assert "R18" in v_rules2


def test_semantics_r20_r22():
    v = [_ev("GRASP", 0, 10) | {"label_id": "x" * 32, "object_id": "cup_01"},
         _ev("LIFT", 10, 20) | {"object_id": "cup_02"}]
    v_rules = {js.rule for js in check_semantics(v, {}, {}, schema.default_template())}
    assert "R20" in v_rules  # 无绑定
    assert "R22" in v_rules  # object_id 不一致


def test_collection_mode_r24():
    v = check_collection_mode({"collection_mode": "hil_intervention"},
                              {"provenance": {"control_mode_summary": {"constant": True}}})
    assert [js.rule for js in v] == ["R24"]


# ---------------------------------------------------------------- decision

def test_decision_reject_on_integrity():
    js = decide([], [], "success", ["时间戳乱序"], None)
    assert js["decision"] == "REJECT"
    # REJECT 走隔离池分支（§8.3 流程图），不属于 P0/P1/P2 的物理/边界分级：
    # P0 只表示物理冲突（§9.5），故完整性硬错误按 P2 排在同级。
    assert js["priority"] == "P2"


def test_decision_review_on_annotation_issue():
    from qc.event_qc.issue import QcIssue
    js = decide([QcIssue("R14", P2, "缺失必需事件")], [], "success", [], 0.9)
    assert js["decision"] == "REVIEW"


def test_decision_ambiguous_never_pass():
    js = decide([], [{"core": True, "available": True, "s_event": 0.95}], "ambiguous",
                [], 0.95)
    assert js["decision"] == "REVIEW"


def test_decision_pass_requires_core_min():
    # 核心事件最差分 < 0.85 → REVIEW。
    js = decide([], [{"core": True, "available": True, "s_event": 0.80}], "success", [], 0.80)
    assert js["decision"] == "REVIEW"
    js_ok = decide([], [{"core": True, "available": True, "s_event": 0.95}], "success", [], 0.95)
    assert js_ok["decision"] == "PASS"


def test_min_core_score():
    v = [{"core": True, "available": True, "s_event": 0.9},
         {"core": True, "available": True, "s_event": 0.7}]
    assert min_core_score(v) == 0.7


# ---------------------------------------------------------------- cache (B-4)

def test_cache_key_deterministic_and_sensitive():
    js_parts = {"hdf5_digest": "h", "lerobot_digest": "l", "raw_digest": "r",
                "episode_index": 0, "annotation_digest": "a", "ontology_version": "v",
                "binding_digest": "b", "template_version": "t",
                "qc_rule_version": "q", "extractor_version": "e",
                "robot_profile_version": "p", "calibration_version": None}
    assert cache_key(js_parts) == cache_key(dict(js_parts))
    assert cache_key(js_parts) != cache_key({**js_parts, "annotation_digest": "a2"})


def test_is_stale_and_changed_selection():
    js_now = {"hdf5_digest": "h", "lerobot_digest": "l", "annotation_digest": "a"}
    assert is_stale(None, js_now) is False
    assert is_stale({"hdf5_digest": "h", "lerobot_digest": "l", "annotation_digest": "a"}, js_now) is False
    assert is_stale({"hdf5_digest": "h", "lerobot_digest": "l", "annotation_digest": "OLD"}, js_now) is True
    v_changed = select_changed_episodes({0: cache_key({**js_now, "episode_index": 0})},
                                        js_now, [0, 1])
    assert v_changed == [1]  # 0 未变，1 从未 QC → 重跑


def test_task_idempotency_key_stable():
    v_a = task_idempotency_key("p", "pkg", 1, "q", "o", "r", [1, 0])
    v_b = task_idempotency_key("p", "pkg", 1, "q", "o", "r", [0, 1])
    assert v_a == v_b  # episode 顺序无关
    assert v_a != task_idempotency_key("p", "pkg", 2, "q", "o", "r", [0, 1])


# ---------------------------------------------------------------- report

def test_build_index_and_html():
    js_index = build_index(
        {"package_id": "p", "version": 1},
        {"ontology_version": "event_v2.0", "binding_digest": "b", "qc_rule_version": "qc_v2.0",
         "extractor_version": "fx_v1.3", "robot_profile_version": "robot02_v3",
         "template_versions": {"pick_place_single_arm": "tpl_v1"}},
        [{"episode_index": 0, "decision": "REVIEW", "score": 87, "annotation_digest": "a",
          "outcome": "success", "priority": "P0"}])
    assert js_index["schema_version"] == 1
    assert js_index["episodes"][0]["decision"] == "REVIEW"
    str_html = render_html(js_index, [{"episode_index": 0, "decision": "REVIEW",
                                        "priority": "P0", "issues": [1, 2]}])
    assert "REVIEW" in str_html and "episode" in str_html


# ---------------------------------------------------------------- resolve_events

def test_resolve_events_attaches_type_and_attrs():
    map_bindings = {"a" * 32: "GRASP"}
    js_ann = {"events": [{"event_id": "e1", "label_id": "a" * 32, "kind": "interval",
                          "start_us": 0, "end_us": 100,
                          "attrs": {"arm": "left", "object_id": "cup_01"}}]}
    v = resolve_events(js_ann, map_bindings)
    assert v[0]["event_type"] == "GRASP"
    assert v[0]["arm"] == "left"
    assert v[0]["object_id"] == "cup_01"


def _sampling_row(n_episode, str_decision, opt_s_event=None, str_task=None, str_operator=None,
                  str_digest="d" * 8):
    return {"episode_index": n_episode, "decision": str_decision,
            "score": (round(opt_s_event * 100) if opt_s_event is not None else None),
            "s_event": opt_s_event, "priority": "P2", "task": str_task, "robot": "rec_force",
            "operator": str_operator, "annotation_digest": str_digest}


def test_sampling_report_ratios_per_stage():
    """§10.2 四档比例：稳定期 5%/20%、新机器人或高风险 20%/30%、规则变更 20%/20%，可覆盖。"""
    assert resolve_stage({}) == "auto"
    assert ratios_for_stage("auto", {}) == (0.05, 0.20)
    assert resolve_stage({"new_robot": True}) == "new_robot_high_risk"
    assert ratios_for_stage("new_robot_high_risk", {}) == (0.20, 0.30)
    assert resolve_stage({"rule_change": True}) == "rule_change"
    assert ratios_for_stage("rule_change", {}) == (0.20, 0.20)
    # 任务参数优先。
    assert ratios_for_stage("auto", {"pass_ratio": 0.10, "reject_ratio": 0.35}) == (0.10, 0.35)


def test_sampling_coldstart_first_hundred_per_robot_task():
    """冷启动按（机器人 × 任务）分层的前 100 条全量，其余按稳定期比例（§10.2）。"""
    # 0.95 远离阈值（0.85±0.05），避免与"贴阈值过采样"混在一起。
    v_rows = [_sampling_row(i, "PASS", 0.95, str_task="pick") for i in range(120)]
    v_selected = select_audit_samples(v_rows, 0.05)
    assert len(v_selected) == 101, len(v_selected)          # 100 条冷启动 + 20 条的 5%（≥1）
    # 冷启动按（机器人 × 任务）分组：另一个任务/机器人的前 100 条同样全量。
    v_rows2 = v_rows + [_sampling_row(200 + i, "PASS", 0.95, str_task="place") for i in range(3)]
    assert len(select_audit_samples(v_rows2, 0.0)) == 103, len(select_audit_samples(v_rows2, 0.0))


def test_sampling_oversamples_near_threshold():
    """贴阈值（0.85/0.65 ± 0.05）的样本**过采样**：全部进抽检，其余按比例（§10.2）。"""
    v_rows = [_sampling_row(i, "PASS", 0.95, str_task="pick") for i in range(120)]
    # 稳定期部分里 3 条贴阈值。
    v_rows[100] = _sampling_row(100, "PASS", 0.86, str_task="pick")
    v_rows[101] = _sampling_row(101, "PASS", 0.66, str_task="pick")
    # 0.89 在 0.85±0.05 窗内；0.90 因浮点误差（0.90-0.85=0.05000000000000004）落在窗外。
    v_rows[102] = _sampling_row(102, "PASS", 0.89, str_task="pick")
    v_rows[103] = _sampling_row(103, "PASS", 0.99, str_task="pick")   # 远离阈值
    v_selected = select_audit_samples(v_rows, 0.05)
    set_sel = {js["episode_index"] for js in v_selected}
    assert {100, 101, 102} <= set_sel, sorted(set_sel)
    # 冷启动 100 条 + 贴阈值 3 条 + 其余 16 条里至少 1 条（5% 取整）≤ 总数。
    assert 104 <= len(v_selected) <= 120, len(v_selected)


def test_sampling_report_error_mapping_wilson_and_blind():
    """漏检率（PASS 池）与误杀率（REJECT 池）由人工审核记录决定；Wilson 上界与验收标准比较。"""
    v_rows = ([_sampling_row(i, "PASS", 0.9 - i * 0.01, str_task="pick", str_operator="u1")
               for i in range(10)]
              + [_sampling_row(10 + i, "REJECT", None, str_task="pick", str_operator="u2")
                 for i in range(5)]
              + [_sampling_row(20 + i, "REVIEW", 0.5, str_task="pick", str_operator="u1")
                 for i in range(3)])
    # 审核记录必须绑定本轮（qc_ref.annotation_digest 与该 episode 当前摘要一致）才计入统计。
    str_digest = "d" * 8
    map_reviews = {
        "0": [{"review_seq": 1, "decision": "ADJUST", "adjust_basis": "visual",
               "qc_ref": {"annotation_digest": str_digest}}],                        # 漏检
        "1": [{"review_seq": 1, "decision": "ACCEPT",
               "qc_ref": {"annotation_digest": str_digest}}],                        # 无误
        "10": [{"review_seq": 1, "decision": "ACCEPT",
                "qc_ref": {"annotation_digest": str_digest}}],                        # 误杀
        "20": [{"review_seq": 2, "decision": "RELABEL", "adjust_basis": "evidence",
                "qc_ref": {"annotation_digest": str_digest}},
               {"review_seq": 1, "decision": "ACCEPT", "adjust_basis": "visual",
                "qc_ref": {"annotation_digest": str_digest}}],
    }
    js = build_report(v_rows, map_reviews, {"robot": "rec_force", "acceptance_upper": 0.02})
    assert js["schema_version"] == 1
    assert js["pools"] == {"pass": 10, "reject": 5, "review": 3}
    assert js["audited"] == {"pass": 2, "reject": 1}
    assert js["errors"] == {"pass": 1, "reject": 1}
    # 上界必须落在 (0,1]，且用 2% 验收标准时明显不达标（1/2 的漏检率）。
    assert 0.0 < js["miss_rate_upper_95"] <= 1.0
    assert 0.0 < js["false_kill_rate_upper_95"] <= 1.0
    assert js["acceptance"]["miss_rate_ok"] is False
    assert js["acceptance"]["target_upper"] == 0.02
    # 盲审：人工审核面（队列 + 抽中的 PASS/REJECT）上按 10% 标至少 1 条（§9.5）。
    assert len(js["blind"]) >= 1
    # adjust_basis 只取唯一选中的记录：episode 20 的最新是 seq=2 的 RELABEL/evidence，
    # seq=1 的 ACCEPT/visual 属历史，不能再贡献一次（基线会数成 visual：2）。
    assert js["adjust_basis"] == {"visual": 1, "evidence": 1}, js["adjust_basis"]
    # 分层：（任务 × 机器人 × 操作员）。
    assert set(js["layers"]) == {"pick|rec_force|u1", "pick|rec_force|u2"}
    assert js["layers"]["pick|rec_force|u1"]["pool"] == 13
    assert js["episodes"][0]["reviewed_decision"] == "ADJUST"
    # 全部记录都绑定了本轮 → 没有单列项。
    assert js["pending"] == {}, js["pending"]
    assert js["episodes"][0]["review_valid"] is True


def test_sampling_report_ignores_invalid_reviews():
    """未决（ESCALATE）、非本轮绑定（摘要不符）、自审都不计审计与误差。

    200 条全 ESCALATE 曾会变成"0 错/200 已审"并通过 2% 验收；零有效样本必须是"样本不足"。
    """
    str_digest = "a" * 8
    v_rows = [_sampling_row(i, "PASS", 0.9, str_task="pick", str_operator="u1",
                            str_digest=str_digest) for i in range(5)]
    map_reviews = {
        "0": [{"review_seq": 1, "decision": "ESCALATE",
               "qc_ref": {"annotation_digest": str_digest}}],                    # 未决
        "1": [{"review_seq": 1, "decision": "ADJUST",
               "qc_ref": {"annotation_digest": "b" * 8}}],                       # 旧一轮（未绑定）
        "2": [{"review_seq": 1, "decision": "ACCEPT", "reviewer_id": "u1",
               "annotator_id": "u1", "qc_ref": {"annotation_digest": str_digest}}],  # 自审
        "3": [{"review_seq": 1, "decision": "ACCEPT", "reviewer_id": "u2",
               "annotator_id": "u1", "qc_ref": {"annotation_digest": str_digest}}],  # 有效
        "4": [{"review_seq": 1, "decision": "ADJUST", "adjust_basis": "visual",
               "reviewer_id": "u2", "annotator_id": "u1",
               "qc_ref": {"annotation_digest": str_digest}}],                    # 有效且漏检
    }
    js = build_report(v_rows, map_reviews, {"robot": "rec_force"})
    assert js["audited"] == {"pass": 2, "reject": 0}, js["audited"]
    assert js["errors"] == {"pass": 1, "reject": 0}, js["errors"]
    assert js["pending"] == {"escalate": 1, "self_review": 1, "unbound": 1}, js["pending"]
    assert js["adjust_basis"] == {"visual": 1}, js["adjust_basis"]
    assert js["acceptance"]["miss_rate_ok"] is False
    assert js["episodes"][0]["review_valid"] is False
    assert js["episodes"][3]["review_valid"] is True


def test_sampling_report_arm_errors_use_own_pool_predicate():
    """分臂误差按样本所属自动池选谓词，不能取两池谓词的并集。

    PASS→ACCEPT 与 REJECT→REJECT_DATA 都不是误差；基线把并集套在每个已审样本上，输出
    audited=2 却 errors=2（两臂合计），与总池 errors={pass:0,reject:0} 自相矛盾。
    """
    str_digest = "7" * 8
    v_rows = [_sampling_row(0, "PASS", 0.9, str_task="pick", str_digest=str_digest),
              _sampling_row(1, "REJECT", None, str_task="pick", str_digest=str_digest)]
    map_reviews = {
        "0": [{"review_seq": 1, "decision": "ACCEPT",
               "qc_ref": {"annotation_digest": str_digest}}],       # PASS 池：不是漏检
        "1": [{"review_seq": 1, "decision": "REJECT_DATA",
               "qc_ref": {"annotation_digest": str_digest}}],       # REJECT 池：不是误杀
    }
    js = build_report(v_rows, map_reviews, {"robot": "rec_force"})
    assert js["audited"] == {"pass": 1, "reject": 1}, js["audited"]
    assert js["errors"] == {"pass": 0, "reject": 0}, js["errors"]
    assert (js["arms"]["blind"]["audited"] + js["arms"]["open"]["audited"]) == 2, js["arms"]
    assert js["arms"]["blind"]["errors"] == 0 and js["arms"]["open"]["errors"] == 0, js["arms"]


def test_sampling_report_arm_errors_sum_to_pool_errors():
    """两臂是同一已审集合的划分：分臂误差总和必须等于总池误差（且各自口径一致）。"""
    str_digest = "8" * 8
    v_rows = [_sampling_row(0, "PASS", 0.9, str_task="pick", str_digest=str_digest),
              _sampling_row(1, "PASS", 0.8, str_task="pick", str_digest=str_digest),
              _sampling_row(2, "REJECT", None, str_task="pick", str_digest=str_digest),
              _sampling_row(3, "REJECT", None, str_task="pick", str_digest=str_digest)]
    map_reviews = {
        "0": [{"review_seq": 1, "decision": "ADJUST",
               "qc_ref": {"annotation_digest": str_digest}}],       # PASS 池漏检
        "1": [{"review_seq": 1, "decision": "ACCEPT",
               "qc_ref": {"annotation_digest": str_digest}}],       # PASS 池无误
        "2": [{"review_seq": 1, "decision": "ACCEPT",
               "qc_ref": {"annotation_digest": str_digest}}],       # REJECT 池误杀
        "3": [{"review_seq": 1, "decision": "RELABEL",
               "qc_ref": {"annotation_digest": str_digest}}],       # REJECT 池不是误差
    }
    js = build_report(v_rows, map_reviews, {"robot": "rec_force", "blind_seed": 1})
    assert js["audited"] == {"pass": 2, "reject": 2}, js["audited"]
    assert js["errors"] == {"pass": 1, "reject": 1}, js["errors"]
    # 4 条已审按 10% 至少盲审 1 条 → 两臂都非空，划分才有意义。
    assert js["arms"]["blind"]["audited"] > 0 and js["arms"]["open"]["audited"] > 0, js["arms"]
    assert (js["arms"]["blind"]["audited"] + js["arms"]["open"]["audited"]
            == js["audited"]["pass"] + js["audited"]["reject"])
    # 关键断言：分臂误差总和 == 相同样本的总池误差数。
    assert (js["arms"]["blind"]["errors"] + js["arms"]["open"]["errors"]
            == js["errors"]["pass"] + js["errors"]["reject"]), js["arms"]
    # 每条误差按所属池计：盲审名单里落的是哪条，对应那一臂的 errors 就是 1。
    set_blind = set(js["blind"])
    map_error_episode = {0: True, 1: False, 2: True, 3: False}
    assert js["arms"]["blind"]["errors"] == sum(
        1 for n_ep, b_error in map_error_episode.items() if b_error and n_ep in set_blind)
    assert js["arms"]["open"]["errors"] == sum(
        1 for n_ep, b_error in map_error_episode.items() if b_error and n_ep not in set_blind)


def test_sampling_report_adjust_basis_uses_single_selected_review():
    """adjust_basis 只统计**唯一选中的实际记录**，不遍历历史列表。

    覆盖多 review_seq、旧轮（未绑定）、自审与 ESCALATE：历史记录的 basis 一律不得计入，
    且 decision 与 adjust_basis 必须来自同一条记录。
    """
    str_digest = "9" * 8
    v_rows = [_sampling_row(i, "PASS", 0.9, str_task="pick", str_operator="u1",
                            str_digest=str_digest) for i in range(4)]
    map_reviews = {
        "0": [{"review_seq": 1, "decision": "ACCEPT", "adjust_basis": "visual",
               "qc_ref": {"annotation_digest": str_digest}},
              {"review_seq": 2, "decision": "ADJUST", "adjust_basis": "evidence",
               "qc_ref": {"annotation_digest": str_digest}}],       # 选中 seq=2
        "1": [{"review_seq": 1, "decision": "ADJUST", "adjust_basis": "visual",
               "reviewer_id": "u2", "annotator_id": "u1",
               "qc_ref": {"annotation_digest": str_digest}},
              {"review_seq": 2, "decision": "ACCEPT", "adjust_basis": "gesture",
               "reviewer_id": "u1", "annotator_id": "u1",
               "qc_ref": {"annotation_digest": str_digest}}],       # 选中自审
        "2": [{"review_seq": 1, "decision": "ADJUST", "adjust_basis": "visual",
               "qc_ref": {"annotation_digest": str_digest}},
              {"review_seq": 2, "decision": "ESCALATE", "adjust_basis": "gesture",
               "qc_ref": {"annotation_digest": str_digest}}],       # 选中未决
        "3": [{"review_seq": 1, "decision": "ACCEPT", "adjust_basis": "visual",
               "qc_ref": {"annotation_digest": str_digest}},
              {"review_seq": 2, "decision": "ADJUST", "adjust_basis": "evidence",
               "qc_ref": {"annotation_digest": "b" * 8}}],          # 选中旧轮（未绑定）
    }
    js = build_report(v_rows, map_reviews, {"robot": "rec_force"})
    assert js["audited"] == {"pass": 1, "reject": 0}, js["audited"]
    assert js["errors"] == {"pass": 1, "reject": 0}, js["errors"]
    assert js["pending"] == {"escalate": 1, "self_review": 1, "unbound": 1}, js["pending"]
    # 只有 episode 0 的选中记录（ADJUST/evidence）贡献 basis；其余历史记录一律不算。
    assert js["adjust_basis"] == {"evidence": 1}, js["adjust_basis"]
    # decision 与 adjust_basis 同源：选中的是自审/未决/旧轮时，决策取自该记录。
    assert js["episodes"][0]["reviewed_decision"] == "ADJUST"
    assert js["episodes"][1]["reviewed_decision"] == "ACCEPT"
    assert js["episodes"][2]["reviewed_decision"] == "ESCALATE"
    assert js["episodes"][3]["reviewed_decision"] == "ADJUST"
    assert [js["episodes"][i]["review_valid"] for i in range(4)] == [True, False, False, False]


def test_blind_audit_is_seeded_random_not_fixed_step():
    """盲审按种子随机分派（同种子可复现），不是可预测的固定步长。"""
    v_flags = blind_audit_flags(10, 0.10, 0)
    assert sum(v_flags) == 1
    assert blind_audit_flags(10, 0.10, 0) == v_flags, "同种子必须可复现（便于对账）"
    v_positions = {tuple(i for i, b in enumerate(blind_audit_flags(10, 0.10, n)) if b)
                   for n in range(1, 9)}
    assert len(v_positions) > 1, "不同种子应给出不同盲审名单（否则是可预测的固定步长）"
    assert blind_audit_flags(0, 0.10, 0) == []


def test_sampling_report_exposes_blind_seed_and_arms():
    """报表给出盲审种子与 blind/open 两臂计数；默认种子由内容派生（可复现）。"""
    str_digest = "e" * 8
    v_rows = [_sampling_row(i, "PASS", 0.9, str_task="pick", str_digest=str_digest)
              for i in range(10)]
    js_one = build_report(v_rows, {}, {"robot": "rec_force", "blind_seed": 1})
    assert js_one["blind_seed"] == 1
    assert set(js_one["arms"]) == {"blind", "open"}
    assert js_one["arms"]["blind"] == {"audited": 0, "errors": 0}
    js_def1 = build_report(v_rows, {}, {"robot": "rec_force"})
    js_def2 = build_report(v_rows, {}, {"robot": "rec_force"})
    assert js_def1["blind_seed"] == js_def2["blind_seed"]
    assert js_def1["blind"] == js_def2["blind"]


def test_sampling_report_escalate_only_is_insufficient():
    """全 ESCALATE（未决）→ 零有效样本：Wilson 为 None、验收判"样本不足"，不再假装达标。"""
    str_digest = "c" * 8
    v_rows = [_sampling_row(i, "PASS", 0.9, str_task="pick", str_digest=str_digest)
              for i in range(200)]
    map_reviews = {str(i): [{"review_seq": 1, "decision": "ESCALATE",
                             "qc_ref": {"annotation_digest": str_digest}}]
                   for i in range(200)}
    js = build_report(v_rows, map_reviews, {"robot": "rec_force"})
    assert js["audited"] == {"pass": 0, "reject": 0}, js["audited"]
    assert js["errors"] == {"pass": 0, "reject": 0}, js["errors"]
    assert js["pending"] == {"escalate": 200}, js["pending"]
    assert js["miss_rate_upper_95"] is None
    assert js["acceptance"]["miss_rate_ok"] is None
    assert js["acceptance"]["target_upper"] == 0.02


def test_sync_uses_actual_state_offset():
    """实际（derived）状态错位超窗必须在 QC 侧触发 R15，不能只信声明的 offset。"""
    n_len = 30
    v_frames = _frames(n_len, [_state16() for _ in range(n_len)])
    js_profile = {"sampling": {"fps": 30.0}}
    # 声明 offset 全 0，但实际 state 时戳晚 1000 ms（图像时间轴正常）。
    js_bad = {"provenance": {"time_axis": {
        "state_time_offset_ms": {"min": 0.0, "max": 0.0, "max_abs": 0.0},
        "derived_state_offset_ms": {"min": 1000.0, "max": 1000.0, "max_abs": 1000.0,
                                    "exceeds_window": True}}}}
    js_out = synchronize(v_frames, js_profile, js_bad)
    assert js_out["sync"]["derived_max_abs_ms"] == 1000.0
    assert any("实际状态时间戳错位" in str(s) for s in js_out["integrity"]), js_out["integrity"]
    # 声明与实际都一致（0）时不误报。
    js_ok = {"provenance": {"time_axis": {
        "state_time_offset_ms": {"max_abs": 0.0},
        "derived_state_offset_ms": {"max_abs": 0.0}}}}
    assert synchronize(v_frames, js_profile, js_ok)["integrity"] == []


def test_sync_rejects_missing_null_and_constant_timestamps():
    """时间轴缺失/null/恒定必须显式报完整性错误，不能补零后当作正常数据。"""
    n_len = 100
    v_frames = _frames(n_len, [_state16() for _ in range(n_len)])
    js_profile = {"sampling": {"fps": 30.0}}

    v_missing = [dict(js_row) for js_row in v_frames]
    for js_row in v_missing:
        js_row.pop("timestamp")
    js_out = synchronize(v_missing, js_profile)
    assert any("缺少 timestamp" in str(s) for s in js_out["integrity"]), js_out["integrity"]

    v_null = [dict(js_row) for js_row in v_frames]
    v_null[3]["timestamp"] = None
    js_out = synchronize(v_null, js_profile)
    assert any("缺少 timestamp" in str(s) for s in js_out["integrity"]), js_out["integrity"]

    v_constant = [dict(js_row) for js_row in v_frames]
    for js_row in v_constant:
        js_row["timestamp"] = 0.0
    js_out = synchronize(v_constant, js_profile)
    assert any("严格递增" in str(s) for s in js_out["integrity"]), js_out["integrity"]


def test_sync_rejects_period_mismatch_without_flagging_jitter():
    """profile=30fps 而实际 60fps 必须触发 R15；正常抖动不得误报。"""
    js_profile = {"sampling": {"fps": 30.0}}
    n_len = 60
    v_state = [_state16() for _ in range(n_len)]
    js_fast = synchronize(_frames(n_len, v_state, dt=1 / 60.0), js_profile)
    assert any("实际采样周期" in str(s) for s in js_fast["integrity"]), js_fast["integrity"]

    # 合法抖动：在标称周期附近小幅偏移（±10%），中位数仍接近标称，不误报。
    v_jitter = _frames(n_len, v_state, dt=1 / 30.0)
    for n_idx, js_row in enumerate(v_jitter):
        js_row["timestamp"] += (0.0007 if n_idx % 2 == 0 else -0.0007)
    js_out = synchronize(v_jitter, js_profile)
    assert not any("实际采样周期" in str(s) for s in js_out["integrity"]), js_out["integrity"]


def test_sync_dropout_ratio_counts_missing_frames():
    """30 秒空洞按缺失帧数计量（约 90%），不是"1 个大间隔"（旧实现约 1%）。"""
    n_len = 100
    v_frames = _frames(n_len, [_state16() for _ in range(n_len)])
    for n_idx in range(50, n_len):
        v_frames[n_idx]["timestamp"] += 30.0
    js_out = synchronize(v_frames, {"sampling": {"fps": 30.0}})
    js_dropout = js_out["dropout"]
    assert js_dropout["count"] == 1
    assert js_dropout["missing"] >= 890, js_dropout
    assert js_dropout["ratio"] >= 0.85, js_dropout
    assert any("掉帧率超限" in str(s) for s in js_out["integrity"]), js_out["integrity"]


def test_sync_borderline_dropout_is_warning_not_integrity():
    """5 个单帧缺失 ≈4.7%：属于临界区间，产生 warning 而不是硬错误。"""
    v_frames = _frames(101, [_state16() for _ in range(101)])
    set_drop_before = {10, 30, 50, 70, 90}
    n_shift = 0
    for n_idx in range(101):
        if n_idx in set_drop_before:
            n_shift += 1
        v_frames[n_idx]["timestamp"] = (n_idx + n_shift) / 30.0
    js_out = synchronize(v_frames, {"sampling": {"fps": 30.0}})
    assert js_out["integrity"] == [], js_out["integrity"]
    assert js_out["dropout"]["missing"] == 5, js_out["dropout"]
    assert 0.03 <= js_out["dropout"]["ratio"] < 0.10, js_out["dropout"]
    assert any("掉帧率偏高" in str(s) for s in js_out["warnings"]), js_out["warnings"]


def test_proprio_placeholder_not_counted_as_evidence():
    """URDF 路径存在但没有真实轨迹 → P 类不得计入独立证据类别。"""
    n_len = 30
    v_state = [_state16(qpos_left_gripper=(1.0 if i < 5 else 0.4)) for i in range(n_len)]
    v_frames = _frames(n_len, v_state)
    js_features = {
        "gripper": gripper.extract_gripper_features(v_frames),
        # profile 声称 URDF 可用，但求解器未接入 → positions 恒为 None。
        "ee": {"available": True, "urdf_available": True,
               "left": {"available": False, "positions": None},
               "right": {"available": False, "positions": None}},
        "vision": {"available": False},
    }
    arr_frame_us = np.arange(n_len) * (1_000_000 // 30)
    js_ev = {"event_type": "GRASP", "start_us": 0, "end_us": int(arr_frame_us[-1]),
             "kind": "interval", "arm": "left", "event_id": "g1"}
    js_score = score_event(js_ev, js_features, {}, arr_frame_us)
    assert js_score["classes_available"] == ["G"], js_score
    assert "P" not in (js_score.get("s_by_class") or {})


def test_ee_motion_features_available_needs_real_trajectory():
    """ee.available 反映真实轨迹，而不是"profile 里有 URDF 路径"。"""
    n_len = 5
    v_frames = _frames(n_len, [_state16() for _ in range(n_len)])
    js_out = proprio.ee_motion_features(v_frames, {"ee": {"urdf_available": True}})
    assert js_out["urdf_available"] is True
    assert js_out["available"] is False


def test_zero_evidence_core_event_gets_r17_and_zero_core_score():
    """核心事件 0 类证据也要 R17；无可用核心分按 0 计（不得跳过门槛）。"""
    n_len = 10
    v_frames = _frames(n_len, [_state16() for _ in range(n_len)])
    js_features = {"gripper": {}, "ee": {"available": False}, "vision": {"available": False}}
    arr_frame_us = np.arange(n_len) * (1_000_000 // 30)
    js_ev = {"event_type": "GRASP", "start_us": 0, "end_us": int(arr_frame_us[-1]),
             "kind": "interval", "arm": "left", "event_id": "g1"}
    js_score = score_event(js_ev, js_features, {}, arr_frame_us)
    assert js_score["available"] is False and js_score["core"] is True, js_score
    v_issues, v_scores = check_physical([js_ev], js_features, {}, arr_frame_us)
    assert [js.rule for js in v_issues] == ["R17"], [js.rule for js in v_issues]
    assert min_core_score(v_scores) == 0.0


def test_min_core_score_treats_unscoreable_core_as_zero():
    """核心事件拿不到分 → 0.0（触发 REVIEW）；完全没有核心事件才 None。"""
    assert min_core_score([{"core": True, "available": False, "s_event": None}]) == 0.0
    assert min_core_score([{"core": True, "available": True, "s_event": 0.9},
                           {"core": True, "available": False, "s_event": None}]) == 0.0
    assert min_core_score([{"core": True, "available": True, "s_event": 0.9}]) == 0.9
    assert min_core_score([{"core": False, "available": True, "s_event": 0.9}]) is None
    assert min_core_score([]) is None


def test_profile_accepts_contract_v1_alias():
    """内转注册表输出 contract-v1，QC 侧历史名字是 recorder-v0-contract-v1，两者等价。"""
    js_canonical = build_robot_profile("recorder-v0-contract-v1")
    js_alias = build_robot_profile("contract-v1")
    assert js_alias["recorder_profile"] == "recorder-v0-contract-v1"
    assert js_alias["recorder_profile"] == js_canonical["recorder_profile"]
    assert js_alias["signal_map"] == js_canonical["signal_map"]
    # 报告声明一个名字、QC 收到另一个名字也是同一契约，不得报错。
    js_mixed = build_robot_profile(
        "contract-v1", {"provenance": {"recorder_profile": "recorder-v0-contract-v1"}})
    assert js_mixed["recorder_profile"] == "recorder-v0-contract-v1"
    # 未登记版本仍必须拒绝（不得因别名放宽注册表）。
    with pytest.raises(QcProfileError):
        build_robot_profile("recorder-v9")


def test_hint_rules_do_not_force_review():
    """R20/R23 生成处标"提示、不阻断"，不得把干净 episode 从 PASS 降为 REVIEW。"""
    v_r23 = [js for js in check_completeness([], schema.default_template(),
                                             {"outcome": "success", "instruction": None})
             if js.rule == "R23"]
    assert len(v_r23) == 1, [js.rule for js in v_r23]
    js_pass = decide(v_r23, [], "success", [], 0.95)
    assert js_pass["decision"] == "PASS", js_pass
    assert js_pass["hints"] and "任务指令" in js_pass["hints"][0], js_pass
    # 阻断级规则（R18 outcome 缺失）仍然 REVIEW，且 hints 与 reasons 分开。
    v_r18 = [js for js in check_completeness([], schema.default_template(), {})
             if js.rule == "R18"]
    assert v_r18, "R18 用例构造失败"
    js_review = decide(v_r18, [], None, [], 0.95)
    assert js_review["decision"] == "REVIEW", js_review


def test_sampling_report_all_review_is_full_queue():
    """REVIEW 全量进人工队列：比例不作用于 REVIEW 池，且不产生漏检/误杀计数。"""
    v_rows = [_sampling_row(i, "REVIEW", 0.5, str_task="pick") for i in range(6)]
    js = build_report(v_rows, {}, {"robot": "rec_force"})
    assert js["pools"]["review"] == 6
    assert js["audited"] == {"pass": 0, "reject": 0}
    assert js["miss_rate_upper_95"] is None
    assert js["acceptance"]["miss_rate_ok"] is None
    assert len(js["blind"]) == max(1, round(6 * 0.10))

# ---------------------------------------------------------------- sampling (C-3)

def test_wilson_upper_bound_zero_errors():
    from qc.sampling.sampling import wilson_upper_bound

    # n=30 无错误 → 上界 ≈ 11.3%（§10.2）。
    f30 = wilson_upper_bound(0, 30)
    assert 0.10 < f30 < 0.13
    f100 = wilson_upper_bound(0, 100)
    assert 0.02 < f100 < 0.05
    assert wilson_upper_bound(0, 0) is None


def test_sampling_ratio_coldstart_and_stable():
    from qc.sampling.sampling import sampling_ratio

    assert sampling_ratio("PASS", 10) == 1.0  # 冷启动全量
    assert sampling_ratio("PASS", 1000) == 0.05
    assert sampling_ratio("REJECT", 1000) == 0.20
    assert sampling_ratio("REVIEW", 1000) == 1.0


def test_select_sample_oversamples_near_threshold():
    from qc.sampling.sampling import is_near_threshold, select_sample

    assert is_near_threshold(0.86) is True
    assert is_near_threshold(0.66) is True
    assert is_near_threshold(0.2) is False
    v_eps = [{"episode_index": i, "task": "t", "robot": "r", "operator": "o",
              "s_event": 0.9} for i in range(100)]
    v_eps[5]["s_event"] = 0.85  # 贴近阈值
    v_sel = select_sample(v_eps, "PASS", 1000)
    assert len(v_sel) >= 5
    # 贴近阈值的样本被优先纳入。
    assert any(e["episode_index"] == 5 for e in v_sel)


def test_blind_audit_flags_ratio():
    from qc.sampling.sampling import blind_audit_flags

    v = blind_audit_flags(100, 0.10)
    assert sum(v) == 10
    assert len(v) == 100
    assert blind_audit_flags(0) == []


def test_build_sampling_report():
    from qc.sampling.sampling import build_sampling_report

    js = build_sampling_report(
        [{"task": "t", "robot": "r", "operator": "o"}],
        [{"task": "t", "robot": "r", "operator": "o"}],
        n_audited_pass=30, n_errors_in_pass=0,
        n_audited_reject=20, n_errors_in_reject=1)
    assert js["pass_audited"] == 30
    assert js["miss_rate_upper_95"] is not None
    assert 0.10 < js["miss_rate_upper_95"] < 0.13
    assert "t|r|o" in js["layers"]


# ---------------------------------------------------------------- pipeline end-to-end

def _build_min_dataset(path_root: Path, n_frames: int = 30) -> None:
    """构造最小 LeRobot v3 目录（data + meta/episodes + meta/info.json）+ 转换报告。"""
    pandas = pytest.importorskip("pandas")
    (path_root / "meta/episodes/chunk-000").mkdir(parents=True)
    (path_root / "data/chunk-000").mkdir(parents=True)
    (path_root / "meta/info.json").write_text(
        json.dumps({"codebase_version": "v3.0", "fps": 30}), encoding="utf-8")
    (path_root / "conversion").mkdir(parents=True)
    (path_root / "conversion/report.json").write_text(json.dumps(
        {"provenance": {"hdf5_digest": "h", "lerobot_digest": "l",
                        "recorder_profile": "recorder-v0-force", "fps": 30}}),
        encoding="utf-8")
    pandas.DataFrame([{"episode_index": 0, "length": n_frames, "dataset_from_index": 0,
                       "dataset_to_index": n_frames, "data/chunk_index": 0,
                       "data/file_index": 0}]).to_parquet(
        path_root / "meta/episodes/chunk-000/file-000.parquet")
    v_rows = []
    for i in range(n_frames):
        v_state = [0.0] * 16
        v_state[7] = 1.0 if i < 5 else 0.4
        v_rows.append({"index": i, "frame_index": i, "episode_index": 0,
                       "timestamp": i / 30.0, "observation.state": v_state,
                       "action": v_state})
    pandas.DataFrame(v_rows).to_parquet(path_root / "data/chunk-000/file-000.parquet")


def test_pipeline_deterministic_same_input(tmp_path):
    """B 验收：相同输入同缓存键 → 结果一致（可复现）。"""
    import json as _json

    from qc.pipeline import run_qc_package

    path_root = tmp_path / "ds"
    _build_min_dataset(path_root)
    (path_root / "annotations/lerobot_events/v2").mkdir(parents=True)
    v_lines = [_json.dumps({"schema_version": 2, "record": "episode", "episode_index": 0,
                            "outcome": "success", "instruction": {"text": "plug"}}),
               _json.dumps({"schema_version": 2, "record": "event", "episode_index": 0,
                            "event_id": "e1", "kind": "interval", "label_id": "a" * 32,
                            "start_us": 0, "end_us": 1_000_000,
                            "attrs": {"arm": "left"}})]
    (path_root / "annotations/lerobot_events/v2/episode-000000.jsonl").write_text(
        "\n".join(v_lines) + "\n", encoding="utf-8")
    v_entries = [{"path": "meta/info.json", "role": "raw", "blob_id": "b"},
                 {"path": "conversion/report.json", "role": "auxiliary", "blob_id": "r"},
                 {"path": "annotations/lerobot_events/v2/episode-000000.jsonl",
                  "role": "annotation", "blob_id": "ann", "sha256": "a" * 64}]
    js_report = {"provenance": {"hdf5_digest": "h", "lerobot_digest": "l",
                                "recorder_profile": "recorder-v0-force", "fps": 30}}
    params = {"source_package_id": "pkg", "source_version": 1,
              "bindings": {"bindings": [{"label_id": "a" * 32, "event_type": "GRASP"}]}}
    r1 = run_qc_package(path_root, "", v_entries, params, js_report)
    r2 = run_qc_package(path_root, "", v_entries, params, js_report)
    assert r1["index"]["episodes"] == r2["index"]["episodes"]
    assert r1["reports"][0]["decision"] == r2["reports"][0]["decision"]
    assert r1["reports"][0]["issues"] == r2["reports"][0]["issues"]
    # 收尾：报告必须带提示级问题字段 `_hints`（下划线=内部键），提示不参与判定但可见。
    assert "_hints" in r1["reports"][0], sorted(r1["reports"][0])
    assert isinstance(r1["reports"][0]["_hints"], list)
    # C-1：索引行的 score 必须是该 episode 的 QC 分（核心事件最差 S_event ×100，0–100），
    # 而不是恒定占位值——审核队列同级按它升序（§9.5「最不确定的先审」）。
    opt_s_event = r1["reports"][0]["_s_event"]
    assert r1["index"]["episodes"][0]["score"] == (
        round(opt_s_event * 100) if opt_s_event is not None else None)
    assert r1["index"]["episodes"][0]["score"] != 100 or opt_s_event == 1.0
    # 缓存键一致（相同输入）。
    from qc.versions.cache import cache_key
    js_parts = {"hdf5_digest": "h", "lerobot_digest": "l", "raw_digest": None,
                "episode_index": 0, "annotation_digest": "a" * 64,
                "ontology_version": "event_v2.0", "binding_digest": "b",
                "template_version": "tpl_v1", "qc_rule_version": "qc_v2.0",
                "extractor_version": "fx_v1.3", "robot_profile_version": "robot02_v3",
                "calibration_version": None}
    assert cache_key(js_parts) == cache_key(js_parts)


def _run_min_package_with_timestamps(tmp_path, v_ts):
    """真实 parquet/package 入口：覆盖最小数据集的 timestamp 列后跑整包 QC。"""
    pandas = pytest.importorskip("pandas")
    import json as _json

    from qc.pipeline import run_qc_package

    path_root = tmp_path / "ds-sync"
    _build_min_dataset(path_root, n_frames=len(v_ts))
    path_data = path_root / "data/chunk-000/file-000.parquet"
    js_df = pandas.read_parquet(path_data)
    js_df["timestamp"] = list(v_ts)
    js_df.to_parquet(path_data)

    (path_root / "annotations/lerobot_events/v2").mkdir(parents=True)
    v_lines = [
        _json.dumps({"schema_version": 2, "record": "episode", "episode_index": 0,
                     "outcome": "success", "instruction": {"text": "plug"}}),
        _json.dumps({"schema_version": 2, "record": "event", "episode_index": 0,
                     "event_id": "e1", "kind": "interval", "label_id": "a" * 32,
                     "start_us": 0, "end_us": 1_000_000,
                     "attrs": {"arm": "left"}}),
    ]
    (path_root / "annotations/lerobot_events/v2/episode-000000.jsonl").write_text(
        "\n".join(v_lines) + "\n", encoding="utf-8")
    v_entries = [
        {"path": "meta/info.json", "role": "raw", "blob_id": "b"},
        {"path": "conversion/report.json", "role": "auxiliary", "blob_id": "r"},
        {"path": "annotations/lerobot_events/v2/episode-000000.jsonl",
         "role": "annotation", "blob_id": "ann", "sha256": "a" * 64},
    ]
    js_report = {"provenance": {"hdf5_digest": "h", "lerobot_digest": "l",
                                "recorder_profile": "recorder-v0-force", "fps": 30}}
    params = {"source_package_id": "pkg", "source_version": 1,
              "bindings": {"bindings": [{"label_id": "a" * 32, "event_type": "GRASP"}]}}
    return run_qc_package(path_root, "", v_entries, params, js_report)


@pytest.mark.parametrize("opt_timestamp", [None, float("nan"), float("inf"), -float("inf")],
                         ids=["null", "nan", "positive_inf", "negative_inf"])
def test_package_rejects_invalid_last_timestamp(tmp_path, opt_timestamp):
    js_out = _run_min_package_with_timestamps(
        tmp_path, [n_index / 30 for n_index in range(29)] + [opt_timestamp])
    assert len(js_out["reports"]) == 1
    js_rep = js_out["reports"][0]
    assert js_rep["decision"] == "REJECT"
    assert any("timestamp" in str_msg or "非有限" in str_msg for str_msg in js_rep["_reasons"])


def test_package_rejects_constant_timeline(tmp_path):
    """真实 parquet/package：整段恒定时间戳必须 REJECT（时间轴完整性），不能 PASS。"""
    js_out = _run_min_package_with_timestamps(tmp_path, [0.0] * 30)
    js_rep = js_out["reports"][0]
    assert js_rep["decision"] == "REJECT", js_rep["decision"]
    assert any("严格递增" in str(s) for s in js_rep["_reasons"]), js_rep["_reasons"]


def test_package_rejects_period_mismatch(tmp_path):
    """真实 parquet/package：profile=30fps、实际 60fps 必须 REJECT（R15）。"""
    js_out = _run_min_package_with_timestamps(tmp_path, [i / 60.0 for i in range(60)])
    js_rep = js_out["reports"][0]
    assert js_rep["decision"] == "REJECT", js_rep["decision"]
    assert any("实际采样周期" in str(s) for s in js_rep["_reasons"]), js_rep["_reasons"]


def test_package_rejects_huge_gap_by_missing_frame_ratio(tmp_path):
    """真实 parquet/package：30 秒空洞（约 900 缺失帧）必须按缺失帧数判 REJECT。"""
    v_ts = [i / 30.0 for i in range(100)]
    for n_idx in range(50, 100):
        v_ts[n_idx] += 30.0
    js_out = _run_min_package_with_timestamps(tmp_path, v_ts)
    js_rep = js_out["reports"][0]
    assert js_rep["decision"] == "REJECT", js_rep["decision"]
    assert any("掉帧率超限" in str(s) for s in js_rep["_reasons"]), js_rep["_reasons"]


def test_package_borderline_dropout_is_review_with_r15(tmp_path):
    """真实 parquet/package：5 个单帧缺失（≈4.7%）必须 REVIEW、报告含 R15 与原因。"""
    v_ts = []
    n_shift = 0
    for n_idx in range(101):
        if n_idx in {10, 30, 50, 70, 90}:
            n_shift += 1
        v_ts.append((n_idx + n_shift) / 30.0)
    js_out = _run_min_package_with_timestamps(tmp_path, v_ts)
    js_rep = js_out["reports"][0]
    assert js_rep["decision"] == "REVIEW", js_rep["decision"]
    assert any("掉帧率偏高" in str(s) for s in js_rep["_reasons"]), js_rep["_reasons"]
    assert any(js.get("rule") == "R15" for js in js_rep["issues"]), js_rep["issues"]


# ------------------------------------------- 完整性拒绝依据入正式问题（B1/QC-03）

def test_integrity_issues_maps_each_reason_to_r15_p2():
    """每条完整性硬错误落成一条正式问题：R15 / P2 / 原因原文。"""
    v_reasons = ["帧时间戳必须严格递增（存在重复或倒退）", "掉帧率超限：12.0% ≥ 10%"]
    v_issues = integrity_issues(v_reasons)
    assert len(v_issues) == 2
    assert [js.rule for js in v_issues] == ["R15", "R15"]
    assert [js.severity for js in v_issues] == [P2, P2]
    assert [js.reason for js in v_issues] == v_reasons
    # 完整性原因属于整集数据，不附加事件定位字段（QcIssue 不支持的字段不写）。
    assert all("event_id" not in js.to_json() for js in v_issues)
    # schema=1 口径：不带 §7.2 语义标记，字段集合与旧模型一致。
    assert [js.to_json() for js in v_issues] == [
        {"rule": "R15", "severity": P2, "reason": str_reason}
        for str_reason in v_reasons]


def test_episode_reject_puts_integrity_reasons_into_issues():
    """B1/QC-03 回归：完整性硬错误必须同时进 issues[]，不能只留在 _reasons。"""
    v_frames = _frames(30, [_state16() for _ in range(30)])
    # 第 11 帧重复上一帧时间戳 → frame_times_us 判"必须严格递增"（完整性硬错误）。
    v_frames[10]["timestamp"] = v_frames[9]["timestamp"]
    js_out = run_episode_qc(
        {"episode_index": 0, "duration_us": 1_000_000,
         "annotation": {"episode": {"outcome": "success",
                                    "instruction": {"text": "plug"}},
                        "events": []},
         "annotation_digest": "a" * 64},
        {}, schema.default_template(), build_robot_profile("recorder-v0-force"), {},
        {"provenance": {"recorder_profile": "recorder-v0-force"}}, v_frames)
    assert js_out["decision"] == "REJECT"
    assert js_out["issues"], js_out["issues"]
    v_issue_reasons = [js["reason"] for js in js_out["issues"]]
    # `_reasons` 兼容字段仍在，内容不变，且每条原因在正式问题里都有对应项。
    assert js_out["_reasons"]
    for str_reason in js_out["_reasons"]:
        assert str_reason in v_issue_reasons
    v_r15 = [js for js in js_out["issues"] if js.get("rule") == "R15"]
    assert v_r15, js_out["issues"]
    assert all(js.get("severity") == P2 for js in v_r15)


def test_integrity_issues_marks_only_for_schema2():
    """硬拒绝标记只在 schema=2 口径出现：旧路径保持原字段集合。"""
    v_reasons = ["掉帧率超限：12.0% ≥ 10%"]
    js_plain = integrity_issues(v_reasons)[0].to_json()
    assert js_plain == {"rule": "R15", "severity": P2, "reason": v_reasons[0]}
    js_marked = integrity_issues(v_reasons, b_marked=True)[0].to_json()
    assert js_marked == {"rule": "R15", "severity": P2, "reason": v_reasons[0],
                         "category": "integrity", "hard_reject": True,
                         "must_handle": True, "acceptable_limitation": False,
                         "training_impact": "blocks"}


def test_episode_schema1_issues_keep_legacy_field_set():
    """schema=1 报告的 issues 不因问题模型新增字段而出现新键。"""
    v_frames = _frames(30, [_state16() for _ in range(30)])
    # 第 11 帧重复上一帧时间戳 → 完整性硬错误 → REJECT 且 issues 带 R15。
    v_frames[10]["timestamp"] = v_frames[9]["timestamp"]
    js_out = run_episode_qc(
        {"episode_index": 0, "duration_us": 1_000_000,
         "annotation": {"episode": {"outcome": "success",
                                    "instruction": {"text": "plug"}},
                        "events": []},
         "annotation_digest": "a" * 64},
        {}, schema.default_template(), build_robot_profile("recorder-v0-force"), {},
        {"provenance": {"recorder_profile": "recorder-v0-force"}}, v_frames)
    assert js_out["schema_version"] == 1
    assert js_out["issues"]
    v_legacy_keys = {"rule", "severity", "reason", "event_id", "event_type",
                     "s_event", "jump_to_us", "window_us", "arm"}
    for js_issue in js_out["issues"]:
        assert set(js_issue) <= v_legacy_keys, js_issue
        for str_key in ("category", "hard_reject", "must_handle",
                        "acceptable_limitation", "training_impact",
                        "unknown_facts", "pending_confirmation"):
            assert str_key not in js_issue, (str_key, js_issue)


# ------------------------------------------------------- frames 校验列与对外投影

def test_streaming_reader_keeps_episode_index_for_validation():
    """v_columns 不含 episode_index 时，内部读取/投影仍保留它作为校验列。"""
    from qc.io.errors import QcInputError
    from qc.io.frames import FrameSegment, StreamingFrameReader, validate_episode_frames

    v_calls = []

    def _decode(_js_locator, v_columns=None):
        v_calls.append(list(v_columns or []))
        return [{"index": 0, "episode_index": 0, "timestamp": 0.0},
                {"index": 1, "episode_index": 9, "timestamp": 1 / 30}]

    js_reader = StreamingFrameReader([FrameSegment("f.parquet", 0, 0, 1)], _decode,
                                     v_columns=["timestamp"])
    # 校验列先于调用方投影出现；重复请求 index/episode_index 时也不重复传入。
    assert js_reader.read_columns() == ["index", "episode_index", "timestamp"]
    assert StreamingFrameReader([FrameSegment("f.parquet", 0, 0, 1)], _decode,
                                v_columns=["index", "episode_index", "timestamp"]
                                ).read_columns() == ["index", "episode_index", "timestamp"]
    v_rows = js_reader.read_range(0, 2)
    assert v_calls == [["index", "episode_index", "timestamp"]]
    assert [set(js_row) for js_row in v_rows] == [{"index", "episode_index", "timestamp"}] * 2
    with pytest.raises(QcInputError) as exc_info:
        validate_episode_frames({"episode_index": 0, "length": 2,
                                 "dataset_from_index": 0, "dataset_to_index": 2}, v_rows)
    assert "混入 episode_index=9" in str(exc_info.value), str(exc_info.value)


def test_iter_episode_frames_rejects_foreign_episode_before_projection(tmp_path, monkeypatch):
    """跨 episode 帧混入必须在对外投影之前被拒绝（基线会丢掉 episode_index 而放行）。"""
    from qc.io import frames, loader
    from qc.io.errors import QcInputError

    map_meta = {0: {"episode_index": 0, "length": 2,
                    "dataset_from_index": 0, "dataset_to_index": 2}}
    monkeypatch.setattr(frames, "build_parquet_shard_index",
                        lambda _path_dir: [frames.FrameSegment("f.parquet", 0, 0, 1)])
    monkeypatch.setattr(frames, "read_parquet_segment",
                        lambda _js_locator, v_columns=None: [
                            {"index": 0, "episode_index": 0, "timestamp": 0.0},
                            {"index": 1, "episode_index": 7, "timestamp": 1 / 30}])
    with pytest.raises(QcInputError) as exc_info:
        list(loader.iter_episode_frames(tmp_path, "", map_meta, [0], v_columns=["timestamp"]))
    assert "混入 episode_index=7" in str(exc_info.value), str(exc_info.value)


def test_iter_episode_frames_projects_columns_only_after_validation(tmp_path, monkeypatch):
    """校验通过后，对外输出仍严格按调用方 v_columns 裁剪（校验列不外泄）。"""
    from qc.io import frames, loader

    map_meta = {0: {"episode_index": 0, "length": 2,
                    "dataset_from_index": 0, "dataset_to_index": 2}}
    monkeypatch.setattr(frames, "build_parquet_shard_index",
                        lambda _path_dir: [frames.FrameSegment("f.parquet", 0, 0, 1)])
    monkeypatch.setattr(frames, "read_parquet_segment",
                        lambda _js_locator, v_columns=None: [
                            {"index": 0, "episode_index": 0, "timestamp": 0.0},
                            {"index": 1, "episode_index": 0, "timestamp": 1 / 30}])
    v_items = list(loader.iter_episode_frames(tmp_path, "", map_meta, [0],
                                              v_columns=["timestamp"]))
    assert [n_ep for n_ep, _v_rows in v_items] == [0]
    assert [set(js_row) for js_row in v_items[0][1]] == [{"timestamp"}, {"timestamp"}]


def test_read_parquet_segment_projection_follows_actual_schema(monkeypatch):
    """校验列加入投影后，仍按数据集实际 schema 过滤（老数据集可能没有 episode_index）。"""
    from qc.io import frames

    v_seen = []

    class _FakeBatch:
        def __init__(self, v_rows):
            self.m_v_rows = v_rows

        def to_pylist(self):
            return self.m_v_rows

    def _fake_pyarrow(v_names):
        class _FakeParquetFile:
            def __init__(self, _str_path):
                self.schema_arrow = types.SimpleNamespace(names=v_names)

            def iter_batches(self, batch_size=None, row_groups=None, columns=None):
                v_seen.append(list(columns or []))
                return [_FakeBatch([{"index": 0}])]

        return types.SimpleNamespace(ParquetFile=_FakeParquetFile)

    monkeypatch.setattr(frames, "import_pyarrow",
                        lambda: _fake_pyarrow(["index", "timestamp"]))
    frames.read_parquet_segment({"path": "x.parquet"}, ["index", "episode_index", "timestamp"])
    assert v_seen == [["index", "timestamp"]], v_seen

    v_seen.clear()
    monkeypatch.setattr(frames, "import_pyarrow",
                        lambda: _fake_pyarrow(["timestamp", "episode_index", "index"]))
    frames.read_parquet_segment({"path": "x.parquet"}, ["index", "episode_index", "timestamp"])
    assert v_seen == [["index", "episode_index", "timestamp"]], v_seen


@pytest.mark.parametrize("str_field,str_version", [("qc_rule_version", "future"), ("robot_profile_version", "other"), ("template_versions", {"pick_place_single_arm": "future-template"})])
def test_workflow_worker_rejects_config_version_change(tmp_path, str_field, str_version):
    from qc.pipeline import QcError, run_qc_package
    path_root = tmp_path / "pinned-qc"
    _build_min_dataset(path_root)
    js_report = {"provenance": {"recorder_profile": "recorder-v0-force", "fps": 30}}
    js_params = {"episodes": [0], "qc_config_version": "quality_workflow_defaults_v1", str_field: str_version}
    with pytest.raises(QcError, match=str_field):
        run_qc_package(path_root, "", [{"path": "meta/info.json", "role": "raw", "blob_id": "info"}], js_params, js_report)


def test_workflow_reports_only_selected_episode_and_pins_config(tmp_path, monkeypatch):
    from qc import pipeline
    path_root = tmp_path / "selected-qc"
    _build_min_dataset(path_root)
    fn_meta = pipeline.loader.read_episode_meta
    monkeypatch.setattr(pipeline.loader, "read_episode_meta", lambda *args: {**fn_meta(*args), 1: {"length": 1}})
    js_params = {"episodes": [0], "qc_config_version": "quality_workflow_defaults_v1", "qc_rule_version": "qc_v2.0", "robot_profile_version": "robot02_v3"}
    js_result = pipeline.run_qc_package(path_root, "", [{"path": "meta/info.json", "role": "raw", "blob_id": "info"}], js_params, {"provenance": {"recorder_profile": "recorder-v0-force", "fps": 30}})
    assert [js_ep["episode_index"] for js_ep in js_result["index"]["episodes"]] == [0]
    assert js_result["index"]["effective_config"]["config_version"] == "quality_workflow_defaults_v1"
    assert js_result["index"]["effective_config"]["robot_profile"]["robot_profile_version"] == "robot02_v3"
