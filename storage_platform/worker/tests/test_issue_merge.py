"""问题区间合并（worker/qc/issue_merge.py）的单元与集成测试。

覆盖：
- 同规则/同流/同事件相邻窗口合并：window、merged_count、reason、结构化字段；
- anchor 取原 ordinal 最小成员、模板取时间最早成员，乱序输入下两者不同且投影稳定；
- 跨规则/流/事件、间隔超阈值、无窗口不合并；顺序稳定、details 完整；
- must_handle / training_impact 进分组键，缺失与 None / false 不合并；
- evidence_ids 稳定并集完整不裁剪；已带 merged_count 的明细直接拒绝（无嵌套开关）；
- 6000 条相邻提示合并后 must_handle 数量显著下降；
- 分块：合并模式即使明细不足阈值也强制写 index/parts，并带 issues_merged；
- pipeline：报告内联合并问题 + issues_ref 明细 + issues_merged，未合并时旧行为不变；
- 包级索引问题计数按合并后列表；converter 接受合并模式并拒绝标记不一致。
"""

from __future__ import annotations

import json
import sys
from pathlib import Path

import pytest

k_repo_root = Path(__file__).resolve().parents[2]
for str_path in (str(k_repo_root / "python"), str(k_repo_root / "worker"),
                 str(k_repo_root / "worker" / "tests")):
    if str_path not in sys.path:
        sys.path.insert(0, str_path)

import test_mm_report as mmh
from qc import issue_merge, issues_chunk
from qc.config_contract import config_digest
from qc.event_qc.issue import P2, QcIssue
from qc.pipeline import QcError, run_episode_qc_v2_with_meta

k_rule_joint = "MM-J02"


def _issue(n_index: int, str_rule: str = k_rule_joint,
           str_stream: str = "arm/left", opt_event: str = None,
           n_start: int = None, n_end: int = None,
           str_severity: str = "P2", str_reason: str = None,
           b_must_handle: bool = True, b_acceptable: bool = True,
           **kwargs) -> dict:
    """构造一条已序列化的问题。"""
    js_out = {"rule": str_rule, "severity": str_severity,
              "reason": str_reason or f"问题 {n_index}"}
    if str_stream is not None:
        js_out["stream"] = str_stream
    if opt_event is not None:
        js_out["event_id"] = opt_event
    if n_start is not None:
        js_out["window_us"] = [int(n_start), int(n_end)]
    if b_must_handle is not None:
        js_out["must_handle"] = bool(b_must_handle)
    if b_acceptable is not None:
        js_out["acceptable_limitation"] = bool(b_acceptable)
    js_out.update(kwargs)
    return js_out


def _adjacent(n_count: int, n_step: int = 2000, n_width: int = 1000) -> list:
    """构造 n_count 条同一规则/流/事件、窗口相邻的问题。"""
    return [_issue(n_index, n_start=n_index * n_step,
                   n_end=n_index * n_step + n_width)
            for n_index in range(n_count)]


# ------------------------------------------------------------------ 合并规则

def test_merge_adjacent_windows_same_group():
    """同组相邻窗口合并成一条：window 覆盖首尾、merged_count 与 reason 正确。"""
    v_issues = [_issue(0, n_start=0, n_end=100_000),
                _issue(1, n_start=150_000, n_end=250_000),
                _issue(2, n_start=300_000, n_end=400_000)]
    js_out = issue_merge.merge_issue_ranges(v_issues)
    assert len(js_out["issues"]) == 1
    js_merged = js_out["issues"][0]
    assert js_merged["window_us"] == [0, 400_000]
    assert js_merged["merged_count"] == 3
    assert "共 3 处" in js_merged["reason"]
    assert js_merged["reason"].startswith("问题 0")
    assert js_merged["rule"] == k_rule_joint
    assert js_out["merged_count"] == 2
    assert js_out["details"] == v_issues
    assert v_issues[0].get("merged_count") is None  # 不改输入


def test_merge_keeps_first_structured_fields():
    """合并保留首条的结构化字段（arm/measure/window 之外的定位信息）。"""
    v_issues = [
        _issue(0, n_start=0, n_end=1000, jump_to_us=0, arm="left",
               measure={"value": 1.0, "unit": "1"}),
        _issue(1, n_start=2000, n_end=3000, jump_to_us=2000, arm="right",
               measure={"value": 9.0, "unit": "1"}),
    ]
    js_out = issue_merge.merge_issue_ranges(v_issues)
    js_merged = js_out["issues"][0]
    assert js_merged["arm"] == "left"
    assert js_merged["measure"] == {"value": 1.0, "unit": "1"}
    assert js_merged["jump_to_us"] == 0


def test_merge_gap_threshold_boundary():
    """间隔等于阈值合并，超过阈值拆成两段。"""
    v_issues = [_issue(0, n_start=0, n_end=100_000),
                _issue(1, n_start=200_000, n_end=300_000)]
    js_exact = issue_merge.merge_issue_ranges(v_issues, max_gap_us=100_000)
    assert len(js_exact["issues"]) == 1
    assert js_exact["issues"][0]["merged_count"] == 2

    js_over = issue_merge.merge_issue_ranges(v_issues, max_gap_us=99_999)
    assert len(js_over["issues"]) == 2
    assert js_over["merged_count"] == 0


def test_no_merge_across_rule_stream_or_event():
    """规则/流/事件任一不同都不合并。"""
    v_issues = [
        _issue(0, n_start=0, n_end=1000),
        _issue(1, str_rule="MM-J03", n_start=2000, n_end=3000),
        _issue(2, str_stream="arm/right", n_start=4000, n_end=5000),
        _issue(3, opt_event="e1", n_start=6000, n_end=7000),
        _issue(4, opt_event="e2", n_start=8000, n_end=9000),
    ]
    js_out = issue_merge.merge_issue_ranges(v_issues)
    assert js_out["issues"] == v_issues
    assert js_out["merged_count"] == 0


def test_no_window_issues_are_not_merged():
    """缺窗口或窗口非法的问题原样返回，不参与合并。"""
    v_issues = [
        _issue(0),
        _issue(1, n_start=10, n_end=5),  # 起点大于终点
        _issue(2, n_start=0, n_end=1000),
    ]
    js_out = issue_merge.merge_issue_ranges(v_issues)
    assert js_out["merged_count"] == 0
    assert js_out["issues"] == v_issues


def test_merge_order_stable_and_first_position():
    """输出按每个合并组首个成员的位置稳定排列，明细保持原顺序。"""
    v_issues = [
        _issue(0, str_rule="MM-J02", n_start=0, n_end=1000),
        _issue(1, str_rule="MM-G03", str_stream="gripper/left",
               n_start=0, n_end=1000),
        _issue(2, str_rule="MM-J02", n_start=2000, n_end=3000),
        _issue(3, str_rule="MM-G03", str_stream="gripper/left",
               n_start=2000, n_end=3000),
    ]
    js_out = issue_merge.merge_issue_ranges(v_issues)
    assert [js_issue["rule"] for js_issue in js_out["issues"]] == \
        ["MM-J02", "MM-G03"]
    assert [js_issue["merged_count"] for js_issue in js_out["issues"]] == [2, 2]
    assert js_out["details"] == v_issues


def test_merge_anchor_is_earliest_ordinal_not_earliest_start():
    """乱序输入：输出位置取最小原 ordinal，模板仍取时间最早那条。"""
    # 原列表里先出现的是时间较晚的窗口；时间最早的是下标 1。
    v_issues = [
        _issue(0, n_start=10_000, n_end=11_000, str_reason="晚者"),
        _issue(1, n_start=0, n_end=1_000, str_reason="早者"),
        _issue(2, n_start=5_000, n_end=6_000, str_reason="中者"),
    ]
    js_out = issue_merge.merge_issue_ranges(v_issues)
    assert len(js_out["issues"]) == 1
    js_merged = js_out["issues"][0]
    # 模板：时间排序首成员（下标 1，“早者”）的 reason 与其余结构化字段。
    assert js_merged["reason"].startswith("早者")
    assert "共 3 处" in js_merged["reason"]
    # 输出位置：原列表最早（下标 0），因此原始明细第 0 条被投影替换，第 1、2 条吸收。
    assert js_out["details"] == v_issues
    assert js_out["merged_count"] == 2
    assert js_merged["window_us"] == [0, 11_000]
    assert js_merged["merged_count"] == 3


def test_merge_anchor_stable_across_input_order():
    """同一集合的不同输入顺序产出同一投影（窗口/模板/计数一致）。"""
    v_a = [_issue(0, n_start=0, n_end=1_000, str_reason="A"),
           _issue(1, n_start=2_000, n_end=3_000, str_reason="B"),
           _issue(2, n_start=4_000, n_end=5_000, str_reason="C")]
    v_b = [v_a[2], v_a[0], v_a[1]]
    js_a = issue_merge.merge_issue_ranges(v_a)["issues"]
    js_b = issue_merge.merge_issue_ranges(v_b)["issues"]
    assert len(js_a) == len(js_b) == 1
    for str_key in ("window_us", "merged_count", "rule", "stream", "severity"):
        assert js_a[0][str_key] == js_b[0][str_key], str_key
    # 模板按时间取最早成员，与输入顺序无关。
    assert js_a[0]["reason"].startswith("A") and js_b[0]["reason"].startswith("A")


def test_merge_anchor_position_keeps_surrounding_order():
    """anchor 之后的未合并成员位置不变，吸收项不占位。"""
    v_issues = [
        _issue(0, str_rule="MM-G03", str_stream="gripper/left",
               n_start=9_000_000, n_end=9_000_500),
        _issue(1, n_start=10_000, n_end=11_000),
        _issue(2, str_rule="MM-G03", str_stream="gripper/left",
               n_start=9_500_000, n_end=9_500_500),
        _issue(3, n_start=0, n_end=1_000),
    ]
    js_out = issue_merge.merge_issue_ranges(v_issues)
    # 已逐个校验合并结果，这里只断言位置：两组 anchor 分别是原下标 0 与 1。
    v_out = js_out["issues"]
    assert [js_issue["rule"] for js_issue in v_out] == ["MM-G03", "MM-J02"]
    assert v_out[0]["merged_count"] == 2
    assert v_out[1]["merged_count"] == 2
    assert v_out[0]["window_us"] == [9_000_000, 9_500_500]
    assert v_out[1]["window_us"] == [0, 11_000]


def test_merge_rejects_pre_projected_details_without_nested_backdoor():
    """元素已带 merged_count：直接失败，没有 allow_nested 之类的开关可绕过。

    Note:
        明细一旦投影过，`merged_count` 与明细条数就是两个口径；允许再合并会把它们搅
        在一起，让服务端复算出的投影与报告不一致。
    """
    v_issues = [_issue(0, n_start=0, n_end=1000, merged_count=3),
                _issue(1, n_start=2000, n_end=3000)]
    with pytest.raises(ValueError, match="merged_count"):
        issue_merge.merge_issue_ranges(v_issues)
    # 同名关键字不提供旁路：函数签名没有这类参数。
    with pytest.raises(TypeError):
        issue_merge.merge_issue_ranges(v_issues, allow_nested=True)
    v_empty = [_issue(0, n_start=0, n_end=1000)]
    with pytest.raises(TypeError):
        issue_merge.merge_issue_ranges(v_empty, allow_nested=True)


def test_merge_group_key_keeps_must_handle_and_training_impact_apart():
    """must_handle / training_impact 进分组键：不同取值不得合成一条。

    Note:
        合成一条只能保留模板的一个取值，等于把“需要处理/阻断训练”的信息藏进投影。
    """
    v_issues = [
        _issue(0, n_start=0, n_end=1000, b_must_handle=True, training_impact="blocks"),
        _issue(1, n_start=2000, n_end=3000, b_must_handle=False,
               training_impact="blocks"),
        _issue(2, n_start=4000, n_end=5000, b_must_handle=True, training_impact="none"),
    ]
    js_out = issue_merge.merge_issue_ranges(v_issues)
    assert js_out["merged_count"] == 0
    assert js_out["issues"] == v_issues


def test_merge_group_key_missing_equals_null_but_not_false():
    """缺失与显式 null 归一同组；显式 false 自成一组，不替问题补默认语义。

    Note:
        分组键保留原值：缺失与 null 在键里同为 None，因此合并；False 与二者不同，
        相邻窗口不会把“不需要处理”并进“未标注”。
    """
    # 直接给原始问题：只有去掉该键才是“缺失”，夹具构造器总会写入 must_handle。
    v_issues = [
        {"rule": "MM-J02", "severity": "P2", "reason": "缺失",
         "stream": "arm/left", "window_us": [0, 1000]},
        {"rule": "MM-J02", "severity": "P2", "reason": "null",
         "stream": "arm/left", "must_handle": None, "window_us": [2000, 3000]},
        {"rule": "MM-J02", "severity": "P2", "reason": "false",
         "stream": "arm/left", "must_handle": False, "window_us": [4000, 5000]},
    ]
    js_out = issue_merge.merge_issue_ranges(v_issues)
    # 前两条（缺失 / null）合成一条，false 那条保持原样。
    assert js_out["merged_count"] == 1
    assert len(js_out["issues"]) == 2
    assert js_out["issues"][0]["merged_count"] == 2
    assert js_out["issues"][0]["reason"].startswith("缺失")
    assert "merged_count" not in js_out["issues"][1]
    assert js_out["issues"][1]["must_handle"] is False
    assert js_out["details"] == v_issues


def test_merge_group_key_normalizes_missing_text_but_not_event_id():
    """文本字段缺失与 null 归一为空串同组；event_id 的 null 与空串分属两组。

    Note:
        这是现行口径，不为让任何结论成立而改归一：`rule`/`severity`/`category`/`stream`
        的 None 变空串，`event_id` 的 None 与 "" 保持不同。
    """
    # 组外字段保持一致（夹具构造器里的事件时间相等，事件分组才成立）。
    v_text = [
        _issue(0, n_start=0, n_end=1000, str_stream=None),
        _issue(1, n_start=2000, n_end=3000, str_stream=None, **{"category": None}),
    ]
    js_text = issue_merge.merge_issue_ranges(v_text)
    assert js_text["merged_count"] == 1
    assert js_text["issues"][0]["merged_count"] == 2

    v_event = [
        _issue(0, n_start=0, n_end=1000, opt_event=""),
        _issue(1, n_start=2000, n_end=3000, opt_event="e1"),
    ]
    js_event = issue_merge.merge_issue_ranges(v_event)
    assert js_event["merged_count"] == 0


def test_merge_evidence_union_is_stable_and_complete():
    """组内 evidence_ids 按原 ordinal 顺序取稳定并集，不丢后段证据也不裁剪。"""
    v_issues = [
        _issue(0, n_start=0, n_end=1000, evidence_ids=["e1", "e2"]),
        _issue(1, n_start=2000, n_end=3000, evidence_ids=["e2", "e3"]),
        _issue(2, n_start=4000, n_end=5000),
        _issue(3, n_start=6000, n_end=7000, evidence_ids=["e4"]),
    ]
    js_out = issue_merge.merge_issue_ranges(v_issues)
    js_merged = js_out["issues"][0]
    assert js_merged["merged_count"] == 4
    assert js_merged["evidence_ids"] == ["e1", "e2", "e3", "e4"]
    # 并集是完整集合，不是前 N 个截断。
    assert len(js_merged["evidence_ids"]) == 4


def test_merge_evidence_absent_when_no_member_has_ids():
    """全组都没有 evidence_ids：投影不写空数组（与 to_json 省略口径一致）。"""
    js_out = issue_merge.merge_issue_ranges(_adjacent(3))
    assert "evidence_ids" not in js_out["issues"][0]


def test_merge_keeps_hard_reject_with_max_end_containment():
    """长窗口包住后续短窗口：running max end 不误拆，区间取 [最小起, 最大止]。"""
    v_issues = [
        _issue(0, n_start=0, n_end=10_000),
        _issue(1, n_start=1_000, n_end=2_000),
        _issue(2, n_start=9_500, n_end=30_000),
        _issue(3, n_start=5_000, n_end=5_500),
    ]
    js_out = issue_merge.merge_issue_ranges(v_issues)
    assert len(js_out["issues"]) == 1
    js_merged = js_out["issues"][0]
    assert js_merged["window_us"] == [0, 30_000]
    assert js_merged["merged_count"] == 4


# ------------------------------------------------ 跨语言金样例（C++ 共用）

k_golden_path = Path(__file__).resolve().parent / "fixtures" / "issue_merge_golden_cases.json"
# fixture 里的非 JSON 值标记：NaN 不是合法 JSON，双方按同一文本标记比较。
k_golden_nan_marker = "@nan"


def _load_golden_cases() -> list:
    """读共享金样例；JSON 不合法直接失败，不做容错。"""
    return json.loads(k_golden_path.read_text(encoding="utf-8"))["cases"]


def _golden_decode(js_value):
    """把 fixture 里的 `@nan` 标记还原成真实值（测试侧与生产同域）。"""
    if isinstance(js_value, list):
        return [_golden_decode(v_value) for v_value in js_value]
    if isinstance(js_value, dict):
        return {str_key: _golden_decode(v_value) for str_key, v_value in js_value.items()}
    if js_value == k_golden_nan_marker:
        return float("nan")
    return js_value


def _golden_encode(js_value):
    """把 NaN 还原成标记文本：两个语言按同一文本逐字段比较。"""
    if isinstance(js_value, float) and js_value != js_value:
        return k_golden_nan_marker
    if isinstance(js_value, list):
        return [_golden_encode(v_value) for v_value in js_value]
    if isinstance(js_value, dict):
        return {str_key: _golden_encode(v_value) for str_key, v_value in js_value.items()}
    return js_value


@pytest.mark.parametrize("js_case", _load_golden_cases(),
                         ids=[js_case["case_id"] for js_case in _load_golden_cases()])
def test_golden_case_matches_shared_fixture(js_case):
    """逐字段比对共享金样例：投影、计数 P/M/R 与 absorbed 全部相等。

    Note:
        - fixture 是 Python 与 C++ 共用的唯一期望来源；任何一侧与它不同都说明实现分叉，
          不允许各写各的期望。
        - `issue_id` 只由服务端生成，fixture 不含该字段，也不参与比较。
        - 服务端 `validateMergedIssueProjection` 只看投影与明细一致性，因此期望按
          “内联投影”整字段比较，不做子集匹配。
    """
    v_details = [_golden_decode(js_detail) for js_detail in js_case["details"]]
    js_out = issue_merge.merge_issue_ranges(v_details)
    v_issues = js_out["issues"]
    js_counts = {
        "P": len(v_issues),
        "M": sum(1 for js_issue in v_issues
                 if js_issue.get("must_handle", True) is not False),
        "R": len(js_out["details"]),
        "absorbed": js_out["merged_count"],
    }
    assert _golden_encode(v_issues) == js_case["expected"]["issues"]
    assert js_counts == js_case["expected"]["counts"]
    # 明细必须原样保留（服务端按它复算投影）。
    assert _golden_encode(js_out["details"]) ==         _golden_encode([_golden_decode(js_detail) for js_detail in js_case["details"]])


# ------------------------------------------- 窗口数域：与引擎同口径

@pytest.mark.parametrize("v_window,opt_expect", [
    # 整数直接取值：超过 2^53 不因转 float 丢低位。
    ([2 ** 53, 2 ** 53 + 1], (2 ** 53, 2 ** 53 + 1)),
    ([2 ** 53 + 1, 2 ** 53 + 2], (2 ** 53 + 1, 2 ** 53 + 2)),
    # 合法上界与越界各一侧：域是 [0, 2^63-1]。
    ([0, 2 ** 63 - 1], (0, 2 ** 63 - 1)),
    ([0, 2 ** 63], None),
    ([2 ** 64, 2 ** 64 + 1], None),
    # 负值先拒：-0.4 不能被取整成 0 微秒。
    ([-0.4, 5], None),
    ([-1, 5], None),
    ([-0.0, 5], (0, 5)),
    # 半到偶数：.5 上取偶，与引擎 mergedRoundHalfEven 一致。
    ([0.5, 1.5], (0, 2)),
    ([1.5, 2.5], (2, 2)),
    ([2.5, 3.5], (2, 4)),
    ([0.49, 1.51], (0, 2)),
    # 布尔、字符串、非有限值都不是合法端点。
    ([True, 5], None),
    ([False, 5], None),
    (["0", 5], None),
    ([float("nan"), 1], None),
    ([float("inf"), 1], None),
])
def test_normalize_window_matches_engine_domain(v_window, opt_expect):
    """窗口归一与引擎 `mergedWindowValue` 同域：合法值一致，非法值同样判非法。

    Note:
        任一处分叉都会让服务端复算出的投影与报告不一致，合法报告被整份拒绝；
        因此这里逐个断言数域边界，而不只是“是否合并”。
    """
    assert issue_merge._normalize_window(v_window) == opt_expect


def test_normalize_window_big_integer_survives_merge():
    """2^53 邻界整数窗口合并后投影保留精确端点，不被 float 抹平。"""
    v_issues = [
        _issue(0, n_start=2 ** 53, n_end=2 ** 53 + 10),
        _issue(1, n_start=2 ** 53 + 20, n_end=2 ** 53 + 30),
    ]
    js_out = issue_merge.merge_issue_ranges(v_issues)
    assert len(js_out["issues"]) == 1
    assert js_out["issues"][0]["window_us"] == [2 ** 53, 2 ** 53 + 30]
    assert js_out["issues"][0]["merged_count"] == 2


def test_normalize_window_illegal_never_merges():
    """非法端点（负数小数、bool、NaN、越界）不参与合并，原样保留。"""
    # 直接给原始窗口：夹具构造器会 int() 端点，正好绕过被检的归一逻辑。
    v_issues = [
        {"rule": "MM-J02", "severity": "P2", "reason": "负小数", "stream": "arm/left",
         "window_us": [-0.4, 1000]},
        {"rule": "MM-J02", "severity": "P2", "reason": "布尔", "stream": "arm/left",
         "window_us": [True, 2000]},
        {"rule": "MM-J02", "severity": "P2", "reason": "NaN", "stream": "arm/left",
         "window_us": [float("nan"), 3000]},
        {"rule": "MM-J02", "severity": "P2", "reason": "越界", "stream": "arm/left",
         "window_us": [0, 2 ** 63]},
        {"rule": "MM-J02", "severity": "P2", "reason": "合法", "stream": "arm/left",
         "window_us": [0, 1000]},
    ]
    js_out = issue_merge.merge_issue_ranges(v_issues)
    assert js_out["merged_count"] == 0
    assert js_out["issues"] == v_issues


def test_merge_6000_adjacent_hints_collapse():
    """6000 条相邻同组提示合并成 1 条，must_handle 数量显著下降。"""
    v_issues = _adjacent(6000)
    js_out = issue_merge.merge_issue_ranges(v_issues)
    assert len(js_out["issues"]) == 1
    js_merged = js_out["issues"][0]
    assert js_merged["merged_count"] == 6000
    assert js_merged["window_us"] == [0, 5999 * 2000 + 1000]
    assert js_out["merged_count"] == 5999
    assert len([js_issue for js_issue in js_out["issues"]
                if js_issue.get("must_handle")]) == 1


@pytest.mark.parametrize("v_bad", ["oops", {"rule": "MM-J02"}, [1, 2]])
def test_merge_rejects_non_object_or_non_list(v_bad):
    """非数组或含非对象元素直接失败，不静默丢弃。"""
    with pytest.raises(ValueError):
        issue_merge.merge_issue_ranges(v_bad)


@pytest.mark.parametrize("v_gap", [-1, float("inf"), float("nan"), "x"])
def test_merge_rejects_invalid_gap(v_gap):
    """阈值非法（负数/非有限/非数值）直接失败。"""
    with pytest.raises(ValueError):
        issue_merge.merge_issue_ranges(_adjacent(2), max_gap_us=v_gap)


# --------------------------------------------------------------- 分块兼容

def test_build_issues_chunk_forced_when_merged():
    """合并模式：明细不足阈值也强制写分块，index/ref 带 issues_merged。"""
    v_details = _adjacent(2)
    js_out = issues_chunk.build_issues_chunk({"episode_index": 3}, v_details,
                                             b_issues_merged=True)
    assert js_out["issues_ref"] is not None
    assert js_out["issues_ref"]["count"] == 2
    assert js_out["issues_ref"]["issues_merged"] is True
    map_attachments = {js_attachment["path"]: js_attachment
                       for js_attachment in js_out["attachments"]}
    js_index = json.loads(map_attachments["qc/issues/000003/index.json"]["text"])
    assert js_index["issues_merged"] is True
    assert js_index["count"] == 2
    js_part = json.loads(
        map_attachments["qc/issues/000003/part-000.json"]["text"])
    assert [js_issue["reason"] for js_issue in js_part["issues"]] == \
        [js_issue["reason"] for js_issue in v_details]


def test_build_issues_chunk_unmerged_small_stays_inline():
    """未合并且未超阈值：保持旧行为，不写附件与 issues_ref。"""
    js_out = issues_chunk.build_issues_chunk({"episode_index": 0}, _adjacent(2))
    assert js_out == {"attachments": [], "issues_ref": None, "total_bytes": 0}


# ------------------------------------------------------------- pipeline 集成

def _full_config():
    """完整冻结配置：时间声明 + 关节/夹爪布局。"""
    return mmh._full_v1_config()


def _run_v2(v_frames=None, js_config=None):
    """跑单集 v2 入口，返回报告。"""
    js_config = js_config if js_config is not None else _full_config()
    js_params = {"quality_mode": "annotated_multimodal_v1",
                 "quality_config": js_config,
                 "quality_config_digest": config_digest(js_config)}
    return run_episode_qc_v2_with_meta(
        mmh._episode_input(), {}, mmh.schema.default_template(),
        mmh.build_robot_profile("recorder-v0-force", mmh._converter_report()),
        {}, mmh._converter_report(), v_frames or mmh._frames(),
        js_parameters=js_params)[0]


def _clear_sections(monkeypatch):
    """把相机/夹爪/关节基础检查清空，聚焦关节规则产生的批量问题。"""
    from qc import pipeline as pipeline_mod

    def _clear(*_args, **_kwargs):
        return {"issues": [], "coverage": [], "candidates": [], "stats": {}}

    monkeypatch.setattr(pipeline_mod.mm_camera, "check_cameras", _clear)
    monkeypatch.setattr(pipeline_mod.mm_gripper_rules, "check_gripper_rules", _clear)
    monkeypatch.setattr(pipeline_mod.mm_joint_gripper, "check_joint_gripper", _clear)


def _fake_joint_rules(n_count: int, n_step: int = 2000,
                      n_must_count: int | None = None):
    """构造同一规则/流/事件、按 n_step 间隔排列的批量 QcIssue。"""
    v_issues = [QcIssue(k_rule_joint, P2, f"关节越限 {n_index}",
                        stream="arm/left", category="arm",
                        must_handle=(True if n_must_count is None
                                     else n_index < n_must_count),
                        acceptable_limitation=True,
                        training_impact="none",
                        window_us=[n_index * n_step, n_index * n_step + 1000])
                for n_index in range(n_count)]
    return {"issues": v_issues, "coverage": [], "stats": {}}


def test_pipeline_merges_and_keeps_details_in_ref(monkeypatch):
    """>阈值批量问题：报告内联合并问题、issues_merged=true、issues_ref 保存明细。"""
    from qc import pipeline as pipeline_mod

    _clear_sections(monkeypatch)
    monkeypatch.setattr(pipeline_mod.mm_joint_rules, "check_joint_rules",
                        lambda *a, **k: _fake_joint_rules(400))
    js_out = _run_v2()

    assert js_out["issues_merged"] is True
    assert len(js_out["issues"]) == 1
    js_merged = js_out["issues"][0]
    assert js_merged["merged_count"] == 400
    assert js_merged["window_us"] == [0, 399 * 2000 + 1000]
    assert "共 400 处" in js_merged["reason"]
    assert js_out["issues_ref"]["count"] == 400
    assert js_out["issues_ref"]["issues_merged"] is True
    assert js_out["decision"] == "REVIEW"
    assert "_issues_all" not in js_out


def test_pipeline_unmerged_small_set_unchanged(monkeypatch):
    """未发生合并的小集合：内联原列表，不写 issues_merged / issues_ref。"""
    from qc import pipeline as pipeline_mod

    _clear_sections(monkeypatch)
    monkeypatch.setattr(
        pipeline_mod.mm_joint_rules, "check_joint_rules",
        lambda *a, **k: _fake_joint_rules(2, n_step=2_000_000))
    js_out = _run_v2()

    assert len(js_out["issues"]) == 2
    assert "issues_merged" not in js_out
    assert "issues_ref" not in js_out


def test_pipeline_maps_merge_errors_to_qcerror(monkeypatch):
    """合并失败：ValueError 转 QcError，不产出半份报告。"""
    from qc import pipeline as pipeline_mod

    def _boom(*_args, **_kwargs):
        raise ValueError("阈值非法")

    monkeypatch.setattr(pipeline_mod.issue_merge, "merge_issue_ranges", _boom)
    with pytest.raises(QcError, match="问题合并不合法"):
        _run_v2()


def test_package_index_uses_merged_issue_count(monkeypatch, tmp_path):
    """包级索引的 issues 计数按合并后列表（与报告内联一致）。"""
    import test_qc_package_schema2 as package_helpers
    from qc import pipeline as pipeline_mod

    _clear_sections(monkeypatch)
    monkeypatch.setattr(pipeline_mod.mm_joint_rules, "check_joint_rules",
                        lambda *a, **k: _fake_joint_rules(400))
    path_root = tmp_path / "ds"
    js_report = package_helpers._write_package(path_root)
    js_out = package_helpers._run(path_root, js_report,
                                  package_helpers._params_with_full_config())
    js_rep = js_out["reports"][0]
    assert js_rep["issues_merged"] is True
    assert len(js_rep["issues"]) == 1
    # 包级索引只保留计数与 issues_ref，不再汇总完整问题。
    assert js_out["index"]["issues"] == []
    assert js_out["index"]["issue_summaries"][0]["count"] == 400
    assert js_out["index"]["issue_summaries"][0]["must_handle_count"] == 400
    assert js_out["index"]["issue_summaries"][0]["counts"] == {
        "version": 1, "review_rows": 1, "must_handle_rows": 1,
        "detail_rows": 400}
    assert js_out["index"]["issue_summaries"][0]["issues_merged"] is True
    assert js_out["index"]["episodes"][0]["decision"] == js_rep["decision"]
    assert any(str(js_attachment["path"]).startswith("qc/issues/000000/")
               for js_attachment in js_out["attachments"])


def test_package_index_counts_distinguish_projection_from_details(
        monkeypatch, tmp_path):
    """400 明细合成 2 条投影、其中 1 条 must：P/M/R 三个口径不混淆。"""
    import test_qc_package_schema2 as package_helpers
    from qc import pipeline as pipeline_mod

    _clear_sections(monkeypatch)
    # 前 200 条 must、后 200 条非 must；相邻窗口分别合并成一条投影。
    monkeypatch.setattr(
        pipeline_mod.mm_joint_rules, "check_joint_rules",
        lambda *a, **k: _fake_joint_rules(400, n_must_count=200))
    path_root = tmp_path / "ds-mixed-counts"
    js_report = package_helpers._write_package(path_root)
    js_out = package_helpers._run(
        path_root, js_report, package_helpers._params_with_full_config())
    js_rep = js_out["reports"][0]
    js_summary = js_out["index"]["issue_summaries"][0]

    assert js_rep["issues_merged"] is True
    assert len(js_rep["issues"]) == 2
    assert js_summary["count"] == 400
    assert js_summary["must_handle_count"] == 200
    assert js_summary["counts"] == {
        "version": 1, "review_rows": 2, "must_handle_rows": 1,
        "detail_rows": 400}
    assert js_summary["issues_merged"] is True


# ------------------------------------------------------------- converter 兼容

def _merged_report_and_attachments(n_count: int = 400):
    """构造合并报告、明细分块附件与路径映射。"""
    v_details = _adjacent(n_count)
    js_merge = issue_merge.merge_issue_ranges(v_details)
    js_chunk = issues_chunk.build_issues_chunk(
        {"episode_index": 0}, js_merge["details"], b_issues_merged=True)
    js_rep = {"identity": {"episode_index": 0}, "schema_version": 2,
              "decision": "REVIEW", "priority": "P2",
              "issues": js_merge["issues"], "issues_merged": True,
              "issues_ref": js_chunk["issues_ref"]}
    map_attachments = {js_attachment["path"]: js_attachment
                       for js_attachment in js_chunk["attachments"]}
    return js_rep, map_attachments


def test_converter_verify_accepts_merged_inline_and_ref():
    """合并模式：内联非空 + issues_ref 明细，校验通过。"""
    from sp_worker import converters

    js_rep, map_attachments = _merged_report_and_attachments()
    converters._verify_attachment_refs([js_rep], map_attachments)


def test_converter_rejects_merged_flag_without_ref():
    """issues_merged=true 但缺少 issues_ref：失败。"""
    from sp_worker import converters

    js_rep, map_attachments = _merged_report_and_attachments()
    js_rep.pop("issues_ref")
    with pytest.raises(converters.ConverterError, match="缺少 issues_ref"):
        converters._verify_attachment_refs([js_rep], map_attachments)


def test_converter_rejects_inline_and_ref_without_merged_flag():
    """未标 issues_merged 时内联非空 + issues_ref 仍按互斥失败。"""
    from sp_worker import converters

    js_rep, map_attachments = _merged_report_and_attachments()
    js_rep.pop("issues_merged")
    js_rep["issues_ref"].pop("issues_merged")
    with pytest.raises(converters.ConverterError, match="同时非空"):
        converters._verify_attachment_refs([js_rep], map_attachments)


def test_converter_rejects_ref_without_merged_marker():
    """报告标了 issues_merged 但 issues_ref 没有该标记：失败。"""
    from sp_worker import converters

    js_rep, map_attachments = _merged_report_and_attachments()
    js_rep["issues_ref"].pop("issues_merged")
    with pytest.raises(converters.ConverterError, match="issues_ref 缺少标记"):
        converters._verify_attachment_refs([js_rep], map_attachments)


def test_converter_writes_merged_issue_attachments(monkeypatch, tmp_path):
    """转换器写出合并报告与明细附件：报告 issues_merged=true、摘要一致。"""
    import hashlib

    import test_evidence_attachments as evidence_helpers
    from sp_worker.converters import LeRobotEventQcConverter

    js_rep, map_attachments = _merged_report_and_attachments()
    v_attachments = list(map_attachments.values())

    def _fake_run_qc_package(*_args, **_kwargs):
        return {"index": {"schema_version": 2}, "reports": [js_rep],
                "episode_rows": [], "sampling_rows": [], "profile": {},
                "attachments": v_attachments}

    monkeypatch.setattr("qc.pipeline.run_qc_package", _fake_run_qc_package)
    path_in = tmp_path / "in"
    path_out = tmp_path / "out"
    evidence_helpers._write_package_with_event(path_in)
    v_out = LeRobotEventQcConverter().convert(
        evidence_helpers.package_entries(), path_in, path_out,
        evidence_helpers._converter_params(evidence_helpers._pipeline_config()))

    map_entries = {js_entry["path"]: js_entry for js_entry in v_out}
    js_written = json.loads((path_out / "qc/episodes/000000.json").read_text(
        encoding="utf-8"))
    assert js_written["issues_merged"] is True
    assert js_written["issues"][0]["merged_count"] == 400
    js_ref = js_written["issues_ref"]
    assert js_ref["path"] in map_entries
    assert js_ref["issues_merged"] is True
    for js_part in js_ref["parts"]:
        by_body = (path_out / js_part["path"]).read_bytes()
        assert hashlib.sha256(by_body).hexdigest() == js_part["sha256"]
