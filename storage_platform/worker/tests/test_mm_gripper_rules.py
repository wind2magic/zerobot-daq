"""夹爪规则 MM-G02..MM-G04 测试（方案 §6.3、配置契约 §2.3/§2.6）。

覆盖：
- 合法配置与正常数据全 clear；每侧三条覆盖且字段形状固定。
- 来源只认 provenance 显式声明：feedback / command_filled / 左右分别 / 缺失 / 非法。
- 开合、保持、反复变化候选；阈值未确认不产生候选；未知来源标“记录值变化”。
- 跟随超差产生问题；阈值或配置未确认记 insufficient。
- 归一化线性映射、越界不裁剪只计数；不输出抓取成功分、不做左右平均。
"""

from __future__ import annotations

import pytest

from qc.mm.gripper_rules import check_gripper_rules
from qc.report.mm_report import make_coverage_item

k_coverage_keys = set(make_coverage_item("s", "R", "completed", "clear").keys())
k_side_rules = ("MM-G02", "MM-G03", "MM-G04")
k_candidate_keys = {"side", "kind", "range_us", "from_value", "to_value"}
k_dt_us = 10_000


def _thresholds(**js_override):
    """默认已确认阈值（内部 0 闭合/1 张开量纲）。"""
    js_out = {"confirmed": True, "hysteresis": 0.2, "change_delta": 0.05,
              "min_hold_ms": 20, "oscillation_count": 4,
              "follow_error": 0.1, "source_ref": "test"}
    js_out.update(js_override)
    return js_out


def _config(v_sides=("left",), f_closed=0.0, f_open=1000.0, js_thresholds=None,
            b_command=True):
    """构造夹爪配置：每侧一个标量开度，归一化可参数化。"""
    js_layout = {"grippers": {}}
    js_threshold_map = {"grippers": {}}
    for str_side in v_sides:
        v_indices = [7] if str_side == "left" else [15]
        js_side = {
            "recorded": {"column": "observation.state", "indices": v_indices,
                         "joint_names": ["gripper"]},
            "normalization": {"closed_value": f_closed, "open_value": f_open},
        }
        if b_command:
            js_side["command"] = {"column": "action", "indices": v_indices,
                                  "joint_names": ["gripper"]}
        js_layout["grippers"][str_side] = js_side
        if js_thresholds is not None:
            js_threshold_map["grippers"][str_side] = dict(js_thresholds)
    return {"config_contract_version": "1", "layout": js_layout,
            "thresholds": js_threshold_map}


def _frames(v_left, v_right=None, v_cmd_left=None):
    """构造逐帧数据；左右两侧给原始开度序列，可选左侧命令序列。"""
    v_out = []
    for n_idx, f_value in enumerate(v_left):
        v_state = [0.0] * 16
        v_state[7] = f_value
        if v_right is not None:
            v_state[15] = v_right[n_idx]
        v_action = list(v_state)
        if v_cmd_left is not None:
            v_action[7] = v_cmd_left[n_idx]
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


def _candidates(js_out, str_kind):
    """按类别取候选。"""
    return [js_item for js_item in js_out["candidates"]
            if js_item["kind"] == str_kind]


def test_clean_config_and_data_is_clear():
    """合法配置 + 恒定开度（落在滞回带内）：两侧三条覆盖 completed/clear。"""
    js_out = check_gripper_rules(
        _frames([500.0] * 5, [500.0] * 5), _times(5),
        _config(("left", "right"), js_thresholds=_thresholds()),
        {"gripper_feedback_source": "feedback"})
    map_cov = _coverage_map(js_out)
    assert len(js_out["coverage"]) == 6
    for str_side in ("left", "right"):
        for str_rule in k_side_rules:
            js_item = map_cov[(f"gripper/{str_side}", str_rule)]
            assert (js_item["execution"], js_item["result"]) == \
                ("completed", "clear"), (str_side, str_rule, js_item)
            assert set(js_item) == k_coverage_keys
            # 来源检查不读样本，样本数保持未知；候选与跟随报实测帧数。
            assert js_item["sample_count"] == (None if str_rule == "MM-G02" else 5)
    assert js_out["issues"] == []
    assert js_out["stats"]["sides"]["left"]["source"] == "feedback"


def test_open_close_and_hold_candidates():
    """滞回判状态：开、合各一条，保持段按 change_delta/min_hold_ms 提取。"""
    v_raw = [0.0, 0.0, 0.0, 1000.0, 1000.0, 1000.0, 0.0, 0.0]
    js_out = check_gripper_rules(
        _frames(v_raw), _times(len(v_raw)),
        _config(js_thresholds=_thresholds()),
        {"gripper_feedback_source": "feedback"})
    v_open = _candidates(js_out, "open")
    v_close = _candidates(js_out, "close")
    v_hold = _candidates(js_out, "hold")
    assert len(v_open) == 1 and v_open[0]["range_us"] == [20_000, 30_000]
    assert v_open[0]["from_value"] == 0.0
    assert v_open[0]["to_value"] == 1.0
    assert len(v_close) == 1 and v_close[0]["range_us"] == [50_000, 60_000]
    assert [js_item["range_us"] for js_item in v_hold] == \
        [[0, 20_000], [30_000, 50_000]]
    for js_item in js_out["candidates"]:
        assert set(js_item) == k_candidate_keys
        assert js_item["side"] == "left"
    js_item = _coverage_map(js_out)[("gripper/left", "MM-G03")]
    assert js_item["execution"] == "completed"
    assert js_item["result"] == "clear"
    assert "candidates=" in js_item["reason"]


def test_oscillation_candidate():
    """连续开合达到 oscillation_count：给出一条反复变化候选。"""
    v_raw = [0.0, 1000.0, 0.0, 1000.0, 0.0, 1000.0, 0.0, 1000.0]
    js_out = check_gripper_rules(
        _frames(v_raw), _times(len(v_raw)),
        _config(js_thresholds=_thresholds()),
        {"gripper_feedback_source": "feedback"})
    v_osc = _candidates(js_out, "oscillation")
    assert len(v_osc) == 1
    assert v_osc[0]["range_us"] == [0, 70_000]
    assert v_osc[0]["from_value"] == 0.0
    assert v_osc[0]["to_value"] == 1.0
    assert js_out["stats"]["sides"]["left"]["candidates"]["oscillation"] == 1


def test_multiple_event_external_open_close_candidates_are_local_only():
    """多次开合产生多条局部候选；不生成问题、事件或补造结束点。"""
    v_raw = [0.0, 0.0, 1000.0, 1000.0, 0.0, 0.0, 1000.0, 1000.0, 0.0, 0.0]
    js_out = check_gripper_rules(
        _frames(v_raw), _times(len(v_raw)),
        _config(js_thresholds=_thresholds()),
        {"gripper_feedback_source": "feedback"})
    v_open = _candidates(js_out, "open")
    v_close = _candidates(js_out, "close")
    assert len(v_open) >= 2 and len(v_close) >= 2
    assert js_out["issues"] == []
    n_last = _times(len(v_raw))[-1]
    for js_item in v_open + v_close:
        n_start, n_end = js_item["range_us"]
        assert 0 <= n_start < n_end <= n_last
        assert n_end != n_last + k_dt_us  # 不把候选终点补到虚构的集末


def test_no_confirmed_thresholds_no_candidates():
    """阈值缺失：MM-G03 insufficient 且不产生候选；跟随阈值同样 insufficient。"""
    v_raw = [0.0, 1000.0, 0.0, 1000.0]
    js_out = check_gripper_rules(
        _frames(v_raw), _times(len(v_raw)),
        _config(), {"gripper_feedback_source": "feedback"})
    js_g03 = _coverage_map(js_out)[("gripper/left", "MM-G03")]
    assert (js_g03["execution"], js_g03["result"]) == \
        ("insufficient", "unknown")
    assert js_g03["reason"] == "gripper_thresholds_unconfirmed"
    assert js_out["candidates"] == []
    js_g04 = _coverage_map(js_out)[("gripper/left", "MM-G04")]
    assert js_g04["reason"] == "gripper_follow_unconfirmed"


@pytest.mark.parametrize("js_provenance, str_expected", [
    ({"gripper_feedback_source": "feedback"}, "feedback"),
    ({"gripper_feedback_source": "command_filled"}, "command_filled"),
    ({"gripper_feedback_source": {"left": "feedback",
                                  "right": "command_filled"}}, "feedback"),
    (None, None),
    ({"gripper_feedback_source": "curve_equal"}, None),
])
def test_feedback_source_only_from_declaration(js_provenance, str_expected):
    """来源只认 provenance 的显式声明；缺失或未登记取值一律 unknown。"""
    js_out = check_gripper_rules(
        _frames([500.0] * 3, [500.0] * 3), _times(3),
        _config(("left", "right"), js_thresholds=_thresholds()),
        js_provenance)
    js_g02 = _coverage_map(js_out)[("gripper/left", "MM-G02")]
    if str_expected is None:
        assert (js_g02["execution"], js_g02["result"]) == \
            ("insufficient", "unknown")
        assert js_g02["reason"] == "feedback_source_unknown"
    else:
        assert js_g02["execution"] == "completed"
        assert f"source={str_expected}" in js_g02["reason"]


def test_per_side_sources_are_independent():
    """左右来源分别声明时互不影响。"""
    js_out = check_gripper_rules(
        _frames([500.0] * 3, [500.0] * 3), _times(3),
        _config(("left", "right"), js_thresholds=_thresholds()),
        {"gripper_feedback_source": {"left": "feedback",
                                     "right": "command_filled"}})
    map_cov = _coverage_map(js_out)
    assert "source=feedback" in map_cov[("gripper/left", "MM-G02")]["reason"]
    assert "source=command_filled" in \
        map_cov[("gripper/right", "MM-G02")]["reason"]


def test_equal_curves_do_not_prove_source():
    """记录值与指令完全相同也不能推出指令代填：无声明即 unknown。"""
    js_out = check_gripper_rules(
        _frames([500.0] * 3), _times(3), _config(), None)
    js_g02 = _coverage_map(js_out)[("gripper/left", "MM-G02")]
    assert js_g02["reason"] == "feedback_source_unknown"
    assert "command_filled" not in js_g02["reason"]


def test_follow_error_violation():
    """反馈来源对照：跟随超差产生 MM-G04 finding，带实测/阈值。"""
    js_out = check_gripper_rules(
        _frames([0.0] * 4, None, [1000.0] * 4), _times(4),
        _config(js_thresholds=_thresholds()),
        {"gripper_feedback_source": "feedback"})
    assert js_out["stats"]["sides"]["left"]["source"] == "feedback"
    v_issues = _issues(js_out, "MM-G04")
    assert len(v_issues) == 1
    js_issue = v_issues[0]
    assert js_issue["severity"] == "P2"
    assert js_issue["category"] == "gripper"
    assert js_issue["must_handle"] is True
    assert js_issue["acceptable_limitation"] is False
    assert "跟随偏差" in js_issue["reason"] and ">" in js_issue["reason"]
    assert js_issue["window_us"] == [0, 3 * k_dt_us]
    js_item = _coverage_map(js_out)[("gripper/left", "MM-G04")]
    assert (js_item["execution"], js_item["result"]) == \
        ("completed", "finding")
    assert js_out["stats"]["sides"]["left"]["max_follow_error"] == \
        pytest.approx(1.0)


@pytest.mark.parametrize("js_provenance, str_expected_source, str_reason", [
    (None, "unknown", "gripper_follow_source_unknown"),
    ({"gripper_feedback_source": "unknown"},
     "unknown", "gripper_follow_source_unknown"),
    ({"gripper_feedback_source": "curve_equal"},
     "unknown", "gripper_follow_source_unknown"),
    ({"gripper_feedback_source": "command_filled"},
     "command_filled", "gripper_follow_source_not_feedback"),
])
def test_follow_requires_declared_feedback_source(js_provenance,
                                                  str_expected_source,
                                                  str_reason):
    """非 feedback 即使差值 1.0 也不得产生 MM-G04 问题或极值。

    记录值 0.0、指令值 1000.0 归一化后为 0 与 1，差 1.0 远超 0.1 阈值；
    这些用例可区分“先比较再按来源降级”的错误实现。
    """
    js_out = check_gripper_rules(
        _frames([0.0] * 4, None, [1000.0] * 4), _times(4),
        _config(js_thresholds=_thresholds()), js_provenance)
    map_cov = _coverage_map(js_out)
    assert js_out["stats"]["sides"]["left"]["source"] == str_expected_source
    js_g04 = map_cov[("gripper/left", "MM-G04")]
    assert (js_g04["execution"], js_g04["result"]) == \
        ("insufficient", "unknown")
    assert js_g04["reason"] == str_reason
    assert _issues(js_out, "MM-G04") == []
    assert js_out["stats"]["sides"]["left"]["max_follow_error"] is None
    # 既有 MM-G02/G03 不受 MM-G04 来源门控影响。
    js_g02 = map_cov[("gripper/left", "MM-G02")]
    assert js_g02["execution"] == ("completed"
                                   if str_expected_source == "command_filled"
                                   else "insufficient")
    assert map_cov[("gripper/left", "MM-G03")]["execution"] == "completed"


def test_follow_unconfirmed_is_insufficient():
    """阈值块已确认但没有 follow_error：MM-G04 insufficient，不比较。"""
    js_out = check_gripper_rules(
        _frames([0.0] * 2, None, [1000.0] * 2), _times(2),
        _config(js_thresholds=_thresholds(follow_error=None)),
        {"gripper_feedback_source": "feedback"})
    js_g04 = _coverage_map(js_out)[("gripper/left", "MM-G04")]
    assert (js_g04["execution"], js_g04["result"]) == \
        ("insufficient", "unknown")
    assert js_g04["reason"] == "gripper_follow_unconfirmed"
    assert _issues(js_out, "MM-G04") == []


def test_normalization_maps_raw_and_counts_out_of_range():
    """归一化为线性映射：越界值不裁剪，只在 stats 计数。"""
    js_out = check_gripper_rules(
        _frames([0.0, 1000.0, 1200.0, 1200.0, 1200.0]), _times(5),
        _config(js_thresholds=_thresholds()),
        {"gripper_feedback_source": "feedback"})
    assert js_out["stats"]["sides"]["left"]["out_of_range_count"] == 3
    js_left = js_out["stats"]["sides"]["left"]
    assert js_left["sample_count"] == 5
    assert js_left["nan_count"] == 0
    # 越界归一化值（1.2）不裁剪：保持候选如实给出 1.2。
    v_hold = _candidates(js_out, "hold")
    assert any(js_item["from_value"] == pytest.approx(1.2)
               and js_item["to_value"] == pytest.approx(1.2)
               for js_item in v_hold), v_hold


def test_normalization_invalid_is_insufficient():
    """归一化配置无效（闭环值与张开值相等）：候选与跟随都记 insufficient。"""
    js_out = check_gripper_rules(
        _frames([0.0] * 3), _times(3),
        _config(f_closed=0.0, f_open=0.0, js_thresholds=_thresholds()),
        {"gripper_feedback_source": "feedback"})
    map_cov = _coverage_map(js_out)
    for str_rule in ("MM-G03", "MM-G04"):
        js_item = map_cov[("gripper/left", str_rule)]
        assert (js_item["execution"], js_item["result"]) == \
            ("insufficient", "unknown")
        assert js_item["reason"] == "normalization_invalid"
    assert js_out["candidates"] == []


def test_missing_right_side_is_not_applicable_left_independent():
    """只配置左侧：右侧三条记不适用（单臂机型不阻断训练），左侧照常完成。"""
    js_out = check_gripper_rules(
        _frames([500.0] * 3), _times(3),
        _config(("left",), js_thresholds=_thresholds()),
        {"gripper_feedback_source": "feedback"})
    map_cov = _coverage_map(js_out)
    for str_rule in k_side_rules:
        js_item = map_cov[("gripper/right", str_rule)]
        assert (js_item["execution"], js_item["result"]) == \
            ("not_applicable", "unknown")
        assert js_item["reason"] == "gripper_not_configured"
    assert map_cov[("gripper/left", "MM-G02")]["execution"] == "completed"


def test_contract_zero_config_is_insufficient():
    """契约 0（无 layout.grippers）：六条覆盖全部 insufficient。"""
    js_out = check_gripper_rules(_frames([500.0] * 2), _times(2), {})
    assert len(js_out["coverage"]) == 6
    for js_item in js_out["coverage"]:
        assert (js_item["execution"], js_item["result"]) == \
            ("insufficient", "unknown")
        assert js_item["reason"] == "gripper_layout_missing"
    assert js_out["candidates"] == []


def test_unknown_source_candidates_are_recorded_value_changes():
    """来源未知仍可提取候选，但只能称“记录值变化”。"""
    v_raw = [0.0, 0.0, 1000.0, 1000.0]
    js_out = check_gripper_rules(
        _frames(v_raw), _times(len(v_raw)),
        _config(js_thresholds=_thresholds()), None)
    js_g03 = _coverage_map(js_out)[("gripper/left", "MM-G03")]
    assert js_g03["execution"] == "completed"
    assert "记录值变化" in js_g03["reason"]
    assert _candidates(js_out, "open")


def test_time_axis_unavailable_makes_candidates_and_follow_insufficient():
    """时间轴不可用：来源检查照常，候选与跟随按 insufficient 表达。"""
    js_out = check_gripper_rules(
        _frames([0.0, 1000.0]), None,
        _config(js_thresholds=_thresholds()),
        {"gripper_feedback_source": "feedback"})
    map_cov = _coverage_map(js_out)
    assert map_cov[("gripper/left", "MM-G02")]["execution"] == "completed"
    for str_rule in ("MM-G03", "MM-G04"):
        assert map_cov[("gripper/left", str_rule)]["reason"] == \
            "time_axis_unavailable"
    assert js_out["candidates"] == []


def test_result_shape_has_no_success_score_or_average():
    """返回值只有 issue/coverage/candidate/stats，不含抓取成功分或左右平均。"""
    js_out = check_gripper_rules(
        _frames([0.0, 1000.0], [0.0, 1000.0]), _times(2),
        _config(("left", "right"), js_thresholds=_thresholds()),
        {"gripper_feedback_source": "feedback"})
    assert set(js_out) == {"issues", "coverage", "candidates", "stats"}
    str_dump = repr(js_out)
    for str_forbidden in ("grasp_success", "success_score", "average"):
        assert str_forbidden not in str_dump
    for js_item in js_out["candidates"]:
        assert set(js_item) == k_candidate_keys
