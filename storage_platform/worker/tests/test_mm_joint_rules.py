"""关节规则 MM-J02..MM-J04 测试（方案 §6.3、配置契约 §2.3/§2.4/§2.6）。

覆盖：
- 合法配置与正常数据全 clear；每侧三条覆盖且字段形状固定。
- 越限、环绕归一、速度/加速度超阈值、跟随超差各自产生问题。
- 限位/环绕/阈值未确认时记 insufficient，不误报。
- 右侧缺失只影响右侧；契约 0（无 layout.arms）全部 insufficient。
- NaN 跳过并计数；时间轴不可用时跳变/跟随记 insufficient。
"""

from __future__ import annotations

import pytest

from qc.mm.joint_rules import check_joint_rules
from qc.report.mm_report import make_coverage_item

k_coverage_keys = set(make_coverage_item("s", "R", "completed", "clear").keys())
k_side_rules = (("MM-J02", "MM-J03", "MM-J04"))
k_dt_us = 10_000


def _config(v_sides=("left",), f_min=-3.0, f_max=3.0, b_limits=True,
            wrap=None, b_thresholds=True, f_velocity=10.0, f_accel=100.0,
            f_follow=0.05, n_delay_ms=None, n_duration_ms=None,
            b_command=True):
    """构造关节配置：两关节/侧，列映射与阈值均可参数化。"""
    js_layout = {"arms": {}}
    js_robot = {"arms": {}}
    js_thresholds = {"arms": {}}
    for str_side in v_sides:
        if str_side == "left":
            v_indices, v_names = [0, 1], ["l_j1", "l_j2"]
        else:
            v_indices, v_names = [8, 9], ["r_j1", "r_j2"]
        js_side = {
            "recorded": {"column": "observation.state", "indices": v_indices,
                         "joint_names": v_names},
        }
        if b_command:
            js_side["command"] = {"column": "action", "indices": v_indices,
                                  "joint_names": v_names}
        js_layout["arms"][str_side] = js_side
        v_joints = [{"name": str_name, "type": "revolute",
                     "input_unit": "rad",
                     "limits": {"min": f_min, "max": f_max,
                                "confirmed": b_limits}}
                    for str_name in v_names]
        if wrap is not None:
            v_joints[0]["wrap"] = dict(wrap)
        js_robot["arms"][str_side] = {"control_mode": "position",
                                      "joints": v_joints}
        if b_thresholds:
            js_side_thr = {"confirmed": True, "velocity_max": f_velocity,
                           "acceleration_max": f_accel,
                           "follow_error_max": f_follow}
            if n_delay_ms is not None:
                js_side_thr["follow_delay_ms"] = n_delay_ms
            if n_duration_ms is not None:
                js_side_thr["duration_ms"] = n_duration_ms
            js_thresholds["arms"][str_side] = {
                "joints": {str_name: dict(js_side_thr)
                           for str_name in v_names}}
    return {"config_contract_version": "1", "layout": js_layout,
            "robot": js_robot, "thresholds": js_thresholds}


def _frames(v_left, v_right=None, v_cmd_left=None):
    """构造逐帧数据；每侧给 `(j1, j2)` 序列，可选命令序列。"""
    v_out = []
    for n_idx, v_pair in enumerate(v_left):
        v_state = [0.0] * 16
        v_state[0], v_state[1] = v_pair
        if v_right is not None:
            v_state[8], v_state[9] = v_right[n_idx]
        v_action = list(v_state)
        if v_cmd_left is not None:
            v_action[0], v_action[1] = v_cmd_left[n_idx]
        v_out.append({"timestamp": n_idx * k_dt_us / 1e6,
                      "observation.state": v_state, "action": v_action})
    return v_out


def _times(n_frames):
    """逐帧实测时间戳（10ms 等间隔）。"""
    return [n_idx * k_dt_us for n_idx in range(n_frames)]


def _coverage_map(js_out):
    """按 (stream, rule) 索引覆盖项。"""
    return {(js_item["stream"], js_item["rule"]): js_item
            for js_item in js_out["coverage"]}


def _issues(js_out, str_rule):
    """取某规则的序列化问题。"""
    return [js_issue.to_json() for js_issue in js_out["issues"]
            if js_issue.rule == str_rule]


def _steady_left(n_frames=6, f_value=0.0):
    """平稳左臂序列：关节值恒定。"""
    return [(f_value, 0.0) for _n in range(n_frames)]


def test_clean_config_and_data_is_all_clear():
    """合法配置 + 平稳数据：两侧三条覆盖均 completed/clear，无问题。"""
    v_left = _steady_left()
    js_out = check_joint_rules(_frames(v_left, v_left), _times(len(v_left)),
                               _config(("left", "right")))
    map_cov = _coverage_map(js_out)
    assert len(js_out["coverage"]) == 6
    for str_side in ("left", "right"):
        for str_rule in k_side_rules:
            js_item = map_cov[(f"arm/{str_side}", str_rule)]
            assert (js_item["execution"], js_item["result"]) == \
                ("completed", "clear"), (str_side, str_rule, js_item)
            assert set(js_item) == k_coverage_keys
            assert js_item["sample_count"] == len(v_left)
    assert js_out["issues"] == []
    assert js_out["stats"]["time_axis"] == "ok"


def test_flat_legacy_arm_thresholds_are_executed():
    """历史平铺 `thresholds.arms.<side>.<joint>` 仍执行 MM-J02/J03/J04。"""
    js_config = _config()
    js_config["thresholds"]["arms"]["left"] = dict(
        js_config["thresholds"]["arms"]["left"]["joints"])
    v_left = _steady_left()
    js_out = check_joint_rules(_frames(v_left), _times(len(v_left)), js_config)
    map_cov = _coverage_map(js_out)
    for str_rule in k_side_rules:
        js_item = map_cov[("arm/left", str_rule)]
        assert (js_item["execution"], js_item["result"]) == \
            ("completed", "clear"), (str_rule, js_item)
    assert js_out["issues"] == []


def test_flat_joint_literally_named_joints_stays_flat():
    """名为 `joints` 的关节走平铺阈值，不被误认成规范包装。"""
    js_config = _config()
    js_side = js_config["thresholds"]["arms"]["left"]
    js_thresholds = js_side.pop("joints")
    js_side["joints"] = js_thresholds["l_j1"]
    js_side["l_j2"] = js_thresholds["l_j2"]
    for str_field in ("recorded", "command"):
        js_config["layout"]["arms"]["left"][str_field]["joint_names"][0] = "joints"
    js_config["robot"]["arms"]["left"]["joints"][0]["name"] = "joints"
    v_left = _steady_left()
    js_out = check_joint_rules(_frames(v_left), _times(len(v_left)), js_config)
    map_cov = _coverage_map(js_out)
    for str_rule in k_side_rules:
        js_item = map_cov[("arm/left", str_rule)]
        assert (js_item["execution"], js_item["result"]) == \
            ("completed", "clear"), (str_rule, js_item)
    assert set(js_out["stats"]["sides"]["left"]["joints"]) == {"joints", "l_j2"}
    assert js_out["issues"] == []


def test_limit_violation_reports_window_and_marks():
    """越限：MM-J02 finding，P2/arm、首末越限帧窗口、原因含关节名与限位。"""
    v_left = [(-0.5, 0.0), (-0.5, 3.5), (-0.5, 3.5), (-0.5, 0.0)]
    js_out = check_joint_rules(_frames(v_left), _times(len(v_left)), _config())
    v_issues = _issues(js_out, "MM-J02")
    assert len(v_issues) == 1
    js_issue = v_issues[0]
    assert js_issue["severity"] == "P2"
    assert js_issue["category"] == "arm"
    assert js_issue["must_handle"] is True
    assert js_issue["acceptable_limitation"] is False
    assert js_issue["window_us"] == [k_dt_us, 2 * k_dt_us]
    assert js_issue["jump_to_us"] == k_dt_us
    assert "l_j2" in js_issue["reason"] and "3.5" in js_issue["reason"]
    assert "-3" in js_issue["reason"] and "3" in js_issue["reason"]
    js_item = _coverage_map(js_out)[("arm/left", "MM-J02")]
    assert (js_item["execution"], js_item["result"]) == \
        ("completed", "finding")


def test_wrap_normalization_avoids_false_violation():
    """已确认环绕：按限位周期归一后再判范围，不误报跨边界值。"""
    v_left = [(6.2, 0.0), (6.2, 0.0)]
    js_wrap = {"value": True, "confirmed": True}
    js_out = check_joint_rules(_frames(v_left), _times(2),
                               _config(f_min=-1.0, f_max=1.0, wrap=js_wrap))
    js_item = _coverage_map(js_out)[("arm/left", "MM-J02")]
    assert (js_item["execution"], js_item["result"]) == \
        ("completed", "clear")
    assert _issues(js_out, "MM-J02") == []
    # 同一个原始值在未声明环绕时按越限报告。
    js_out = check_joint_rules(_frames(v_left), _times(2),
                               _config(f_min=-1.0, f_max=1.0))
    assert len(_issues(js_out, "MM-J02")) == 1
    js_item = _coverage_map(js_out)[("arm/left", "MM-J02")]
    assert (js_item["execution"], js_item["result"]) == \
        ("completed", "finding")


def test_wrap_declared_unconfirmed_is_insufficient():
    """环绕约定已声明但未确认：跳过范围判断，记 insufficient 不误报。"""
    v_left = [(6.2, 0.0), (6.2, 0.0)]
    js_out = check_joint_rules(
        _frames(v_left), _times(2),
        _config(f_min=-1.0, f_max=1.0,
                wrap={"value": True, "confirmed": False}))
    js_item = _coverage_map(js_out)[("arm/left", "MM-J02")]
    assert (js_item["execution"], js_item["result"]) == \
        ("insufficient", "unknown")
    assert js_item["reason"] == "wrap_unconfirmed"
    assert _issues(js_out, "MM-J02") == []


def test_unconfirmed_limits_is_insufficient_without_false_alarm():
    """限位未确认：即使数值看着离谱也不报越限，只记 insufficient。"""
    js_out = check_joint_rules(_frames([(0.0, 9.0)] * 2), _times(2),
                               _config(b_limits=False))
    js_item = _coverage_map(js_out)[("arm/left", "MM-J02")]
    assert (js_item["execution"], js_item["result"]) == \
        ("insufficient", "unknown")
    assert js_item["reason"] == "limits_unconfirmed"
    assert _issues(js_out, "MM-J02") == []


def test_velocity_threshold_violation():
    """跳变：按真实间隔算出的速度超限，原因含实测/阈值/单位。"""
    # 每帧 0.2 rad/10ms = 20 rad/s > 10 rad/s。
    v_left = [(0.2 * n_idx, 0.0) for n_idx in range(4)]
    js_out = check_joint_rules(_frames(v_left), _times(len(v_left)), _config())
    v_issues = _issues(js_out, "MM-J03")
    assert len(v_issues) == 1
    assert "速度" in v_issues[0]["reason"]
    assert "rad/s" in v_issues[0]["reason"]
    assert ">" in v_issues[0]["reason"]
    assert v_issues[0]["window_us"] == [k_dt_us, 3 * k_dt_us]


def test_acceleration_threshold_violation():
    """加速度：速度突变按 Δv/Δt 判超限，原因同时给出速度与加速度。"""
    v_left = [(0.0, 0.0), (0.0, 0.0), (0.15, 0.0), (0.15, 0.0)]
    js_out = check_joint_rules(_frames(v_left), _times(len(v_left)),
                               _config(f_velocity=100.0, f_accel=100.0))
    v_issues = _issues(js_out, "MM-J03")
    assert len(v_issues) == 1
    assert "加速度" in v_issues[0]["reason"]
    assert "rad/s²" in v_issues[0]["reason"]


def test_unconfirmed_motion_thresholds_is_insufficient():
    """运动阈值未确认：MM-J03 insufficient，不按默认阈值判跳变。"""
    v_left = [(0.5 * n_idx, 0.0) for n_idx in range(4)]
    js_out = check_joint_rules(_frames(v_left), _times(len(v_left)),
                               _config(b_thresholds=False))
    js_item = _coverage_map(js_out)[("arm/left", "MM-J03")]
    assert (js_item["execution"], js_item["result"]) == \
        ("insufficient", "unknown")
    assert js_item["reason"] == "joint_thresholds_unconfirmed"
    assert _issues(js_out, "MM-J03") == []


def test_follow_violation_without_delay_field():
    """无延迟字段时同帧比较：记录值始终落后指令即报跟随超差。"""
    v_left = [(0.0, 0.0)] * 4
    v_command = [(0.5, 0.0)] * 4
    js_out = check_joint_rules(_frames(v_left, None, v_command),
                               _times(len(v_left)), _config())
    v_issues = _issues(js_out, "MM-J04")
    assert len(v_issues) == 1
    assert "跟随偏差" in v_issues[0]["reason"]
    assert "同帧比较" in v_issues[0]["reason"]
    js_item = _coverage_map(js_out)[("arm/left", "MM-J04")]
    assert (js_item["execution"], js_item["result"]) == \
        ("completed", "finding")


def test_follow_delay_alignment_avoids_false_violation():
    """按 follow_delay_ms 允许延迟对齐后不误报；无延迟字段时同一数据超差。"""
    v_left = [(0.0, 0.0), (0.0, 0.0), (0.0, 0.0), (0.5, 0.0), (0.5, 0.0)]
    v_command = [(0.0, 0.0), (0.0, 0.0), (0.5, 0.0), (0.5, 0.0), (0.5, 0.0)]
    js_out = check_joint_rules(_frames(v_left, None, v_command),
                               _times(len(v_left)),
                               _config(n_delay_ms=20))
    assert _issues(js_out, "MM-J04") == []
    js_item = _coverage_map(js_out)[("arm/left", "MM-J04")]
    assert (js_item["execution"], js_item["result"]) == \
        ("completed", "clear")
    # 去掉延迟字段：第 3 帧记录值 0 对指令 0.5，按同帧比较超差。
    js_out = check_joint_rules(_frames(v_left, None, v_command),
                               _times(len(v_left)), _config())
    v_issues = _issues(js_out, "MM-J04")
    assert len(v_issues) == 1
    assert v_issues[0]["jump_to_us"] == 2 * k_dt_us


def test_follow_unconfirmed_is_insufficient():
    """跟随阈值未确认：MM-J04 insufficient，不比较也不报问题。"""
    js_out = check_joint_rules(_frames([(0.0, 0.0)] * 2, None,
                                       [(0.5, 0.0)] * 2),
                               _times(2), _config(f_follow=None))
    js_item = _coverage_map(js_out)[("arm/left", "MM-J04")]
    assert (js_item["execution"], js_item["result"]) == \
        ("insufficient", "unknown")
    assert js_item["reason"] == "follow_unconfirmed"
    assert _issues(js_out, "MM-J04") == []


def test_missing_right_arm_is_not_applicable_left_independent():
    """只配置左臂：右侧三条记不适用（单臂机型不阻断训练），左侧照常完成。"""
    js_out = check_joint_rules(_frames(_steady_left()), _times(6),
                               _config(("left",)))
    map_cov = _coverage_map(js_out)
    for str_rule in k_side_rules:
        js_item = map_cov[("arm/right", str_rule)]
        assert (js_item["execution"], js_item["result"]) == \
            ("not_applicable", "unknown")
        assert js_item["reason"] == "arm_not_configured"
    assert map_cov[("arm/left", "MM-J02")]["execution"] == "completed"


def test_contract_zero_config_is_insufficient():
    """契约 0（无 layout.arms）：六条覆盖全部 insufficient，不抛异常。"""
    js_out = check_joint_rules(_frames(_steady_left()), _times(6), {})
    assert len(js_out["coverage"]) == 6
    for js_item in js_out["coverage"]:
        assert (js_item["execution"], js_item["result"]) == \
            ("insufficient", "unknown")
        assert js_item["reason"] == "arm_layout_missing"
    assert js_out["issues"] == []


def test_nan_values_are_skipped_and_counted():
    """NaN 只在 stats 计数：不重复报问题，也不参与范围/跳变/跟随计算。"""
    v_left = [(0.0, 0.0), (0.0, 0.0), (float("nan"), 0.0), (0.0, 0.0)]
    js_out = check_joint_rules(_frames(v_left), _times(len(v_left)),
                               _config())
    assert js_out["issues"] == []
    assert js_out["stats"]["sides"]["left"]["nan_count"] >= 1
    for str_rule in k_side_rules:
        js_item = _coverage_map(js_out)[("arm/left", str_rule)]
        assert js_item["execution"] == "completed"


def test_time_axis_unavailable_makes_motion_checks_insufficient():
    """时间轴不可用：范围检查照常，跳变与跟随不能按标称 FPS 估算。"""
    js_out = check_joint_rules(_frames(_steady_left()), None, _config())
    map_cov = _coverage_map(js_out)
    assert map_cov[("arm/left", "MM-J02")]["execution"] == "completed"
    for str_rule in ("MM-J03", "MM-J04"):
        js_item = map_cov[("arm/left", str_rule)]
        assert (js_item["execution"], js_item["result"]) == \
            ("insufficient", "unknown")
        assert js_item["reason"] == "time_axis_unavailable"


def test_time_axis_length_mismatch_is_unavailable():
    """时间轴长度与帧数不一致：同样记 insufficient，不猜时间。"""
    js_out = check_joint_rules(_frames(_steady_left()), _times(5), _config())
    assert js_out["stats"]["time_axis"]
    assert _coverage_map(js_out)[("arm/left", "MM-J03")]["reason"] == \
        "time_axis_unavailable"


def test_wrap_enabled_without_confirmed_limits_skips_motion_checks():
    """环绕已确认开启但限位未确认：跨边界差值不可判，跳变/跟随记未核验。"""
    js_out = check_joint_rules(
        _frames([(0.0, 0.0)] * 3), _times(3),
        _config(b_limits=False, wrap={"value": True, "confirmed": True}))
    map_cov = _coverage_map(js_out)
    for str_rule in ("MM-J03", "MM-J04"):
        js_item = map_cov[("arm/left", str_rule)]
        assert (js_item["execution"], js_item["result"]) == \
            ("insufficient", "unknown")
        assert js_item["reason"] == "wrap_unconfirmed"


def test_no_frames_is_insufficient_for_every_rule():
    """没有帧时三条覆盖都记 insufficient，不能显示“已完成且无异常”。"""
    js_out = check_joint_rules([], [], _config())
    for str_rule in k_side_rules:
        js_item = _coverage_map(js_out)[("arm/left", str_rule)]
        assert (js_item["execution"], js_item["result"]) == \
            ("insufficient", "unknown")
        assert js_item["reason"] == "joint_data_missing"
