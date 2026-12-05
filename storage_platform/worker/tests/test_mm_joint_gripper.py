"""MM-J01 / MM-G01 关节与夹爪基础检查测试（实施计划 §6.3）。

- 左右分别输出，不平均；
- 缺失记 insufficient，不补 0；
- NaN/Inf、越界分别按事实标记；
- 夹爪来源只认转换报告 provenance 的显式声明，曲线相等或不等都不作为证据；
- 不做抓取成功评分。
"""

import pytest

from qc.mm.joint_gripper import check_joint_gripper


def _state(left_gripper=1.0, right_gripper=1.0):
    v_state = [0.0] * 16
    v_state[7] = left_gripper
    v_state[15] = right_gripper
    return v_state


def _frames(n=10, state=True, action=True, left_gripper=1.0, right_gripper=1.0):
    v_out = []
    for n_idx in range(n):
        js_row = {"index": n_idx, "timestamp": n_idx / 30.0}
        if state:
            js_row["observation.state"] = _state(left_gripper, right_gripper)
        if action:
            js_row["action"] = _state(left_gripper, right_gripper)
        v_out.append(js_row)
    return v_out


def _coverage(out):
    return {(js["stream"], js["rule"]): js for js in out["coverage"]}


def test_complete_sides_are_clear():
    out = check_joint_gripper(_frames())
    cov = _coverage(out)
    for side in ("left", "right"):
        assert cov[("arm/" + side, "MM-J01")]["execution"] == "completed"
        assert cov[("arm/" + side, "MM-J01")]["result"] == "clear"
        assert cov[("gripper/" + side, "MM-G01")]["execution"] == "completed"
        assert cov[("gripper/" + side, "MM-G01")]["result"] == "clear"
    assert out["issues"] == []


def test_missing_state_is_insufficient_not_zero():
    out = check_joint_gripper(_frames(state=False, action=False))
    cov = _coverage(out)
    assert cov[("arm/left", "MM-J01")]["execution"] == "insufficient"
    assert cov[("gripper/right", "MM-G01")]["execution"] == "insufficient"
    assert cov[("arm/left", "MM-J01")]["result"] == "unknown"


def test_non_finite_joint_is_finding():
    v_frames = _frames()
    v_frames[3]["observation.state"][2] = float("nan")
    out = check_joint_gripper(v_frames)
    v_joint = [js for js in out["issues"] if js.rule == "MM-J01"]
    assert v_joint and "非有限值" in v_joint[0].reason
    assert v_joint[0].category == "arm"
    assert v_joint[0].training_impact == "blocks"


def test_gripper_out_of_range_is_finding():
    out = check_joint_gripper(_frames(left_gripper=1.5))
    v_gripper = [js for js in out["issues"] if js.rule == "MM-G01"]
    assert v_gripper and "超出 CR1" in v_gripper[0].reason
    assert v_gripper[0].category == "gripper"


def test_equal_curves_do_not_prove_command_filled():
    """曲线相同不能推出指令代填：没有 provenance 声明时来源必须是 unknown。"""
    out = check_joint_gripper(_frames())  # 测试夹具里 state 与 action 完全相同
    cov = _coverage(out)
    assert "来源：unknown" in cov[("gripper/left", "MM-G01")]["reason"]
    assert "command_filled" not in cov[("gripper/left", "MM-G01")]["reason"]
    assert "grab_success" not in out and "score" not in out


def test_different_curves_do_not_prove_feedback():
    """曲线不同也不能推出真实反馈：来源仍按 provenance，缺失时 unknown。"""
    v_frames = _frames()
    v_frames[0]["action"][7] = 0.0
    out = check_joint_gripper(v_frames)
    cov = _coverage(out)
    assert "来源：unknown" in cov[("gripper/left", "MM-G01")]["reason"]
    assert "反馈" not in cov[("gripper/left", "MM-G01")]["reason"]


def test_provenance_declared_feedback_is_trusted():
    """转换报告明确声明 feedback 时按之，不再看曲线形状。"""
    out = check_joint_gripper(_frames(),
                              {"gripper_feedback_source": "feedback"})
    cov = _coverage(out)
    assert "来源：feedback" in cov[("gripper/left", "MM-G01")]["reason"]
    assert "来源：feedback" in cov[("gripper/right", "MM-G01")]["reason"]


def test_provenance_declared_command_filled_is_trusted():
    """转换报告明确声明 command_filled 时按之。"""
    out = check_joint_gripper(_frames(),
                              {"gripper_feedback_source": "command_filled"})
    cov = _coverage(out)
    assert "来源：command_filled" in cov[("gripper/left", "MM-G01")]["reason"]


def test_provenance_per_side_sources_are_independent():
    """来源可左右分别声明：一侧 feedback 不影响另一侧。"""
    out = check_joint_gripper(
        _frames(),
        {"gripper_feedback_source": {"left": "feedback",
                                     "right": "command_filled"}})
    cov = _coverage(out)
    assert "来源：feedback" in cov[("gripper/left", "MM-G01")]["reason"]
    assert "来源：command_filled" in cov[("gripper/right", "MM-G01")]["reason"]


@pytest.mark.parametrize("v_source", ["", None, "curve_equal", True,
                                      ["feedback"], {"left": "curve_equal"}])
def test_unknown_provenance_value_is_unknown(v_source):
    """未登记或类型不符的来源声明一律 unknown，不就近猜测。"""
    out = check_joint_gripper(_frames(),
                              {"gripper_feedback_source": v_source})
    cov = _coverage(out)
    assert "来源：unknown" in cov[("gripper/left", "MM-G01")]["reason"]
