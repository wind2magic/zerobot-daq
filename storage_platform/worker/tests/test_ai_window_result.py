"""AI 窗口结果纯校验测试：codec 夹具集成、形状/身份/时间/标签/证据/规则。

- 标注与 QC 的官方 responses 响应先经已验收 codec 解析，再交给本校验器。
- 合法空 items 必须成功返回，不能与解析/校验错误混淆。
- 错误只暴露稳定 code、静态文案和 item 下标，不回显字段值。
"""

from __future__ import annotations

import copy
import json
import math
import sys
from pathlib import Path

import pytest

k_repo_root = Path(__file__).resolve().parents[2]
for str_path in (str(k_repo_root / "python"), str(k_repo_root / "worker")):
    if str_path not in sys.path:
        sys.path.insert(0, str_path)

from sp_worker import ai_responses_protocol as codec
from sp_worker import ai_window_result as win

k_fixture_dir = k_repo_root / "docs" / "examples" / "ai-v1"
k_expected_model = "example-vision-fixed-001"
k_episode_id = "0"
k_window_id = "77777777777777777777777777777777"
k_label_id = "99999999999999999999999999999999"
k_evidence_id = "88888888888888888888888888888888"
k_window_end_us = 10_000_000
k_note = "机械臂接近并抓取目标物体，随后抬升。"


def _fixture_json(str_name: str) -> dict:
    """读取合成契约夹具。"""
    return json.loads((k_fixture_dir / str_name).read_bytes())


def _annotation_result() -> dict:
    """返回一份可修改的合法标注结果；每个 suggestion 带自由文本 note。"""
    js_result = copy.deepcopy(_fixture_json("model-annotation.json"))
    for js_item in js_result["items"]:
        js_item["note"] = k_note
    return js_result


def _qc_result() -> dict:
    """返回一份可修改的合法 QC 结果。"""
    return copy.deepcopy(_fixture_json("model-qc.json"))


def _annotation_kwargs(**kwargs) -> dict:
    """标注校验上下文；调用方可覆盖单项。"""
    js_out = {
        "task_kind": win.k_task_annotation,
        "episode_id": k_episode_id,
        "window_id": k_window_id,
        "window_start_us": 0,
        "window_end_us": k_window_end_us,
        "allowed_labels": {
            "interval": {k_label_id},
            "point": {k_label_id},
        },
        "allowed_evidence_ids": {k_evidence_id},
    }
    js_out.update(kwargs)
    return js_out


def _qc_kwargs(**kwargs) -> dict:
    """QC 校验上下文；默认没有已知规则，仅允许精确 AI:<category>。"""
    js_out = {
        "task_kind": win.k_task_qc,
        "episode_id": k_episode_id,
        "window_id": k_window_id,
        "window_start_us": 0,
        "window_end_us": k_window_end_us,
        "allowed_evidence_ids": {k_evidence_id},
        "known_rule_ids": set(),
    }
    js_out.update(kwargs)
    return js_out


def _validate_annotation(js_result: dict = None, **kwargs) -> dict:
    """用标注上下文校验。"""
    if js_result is None:
        js_result = _annotation_result()
    return win.validate_window_result(js_result, **_annotation_kwargs(**kwargs))


def _validate_qc(js_result: dict = None, **kwargs) -> dict:
    """用 QC 上下文校验。"""
    if js_result is None:
        js_result = _qc_result()
    return win.validate_window_result(js_result, **_qc_kwargs(**kwargs))


def _error(fn, *args, **kwargs) -> win.AiWindowResultError:
    """断言校验失败并返回异常。"""
    with pytest.raises(win.AiWindowResultError) as exc_info:
        fn(*args, **kwargs)
    return exc_info.value


def _parse_fixture(str_name: str) -> dict:
    """用已验收 codec 解析官方响应夹具。"""
    return codec.parse_responses_response(
        (k_fixture_dir / str_name).read_bytes(),
        expected_model=k_expected_model).output


# ---------------------------------------------------------------------------
# codec 夹具集成
# ---------------------------------------------------------------------------

def test_annotation_fixture_through_codec_validates_and_does_not_mutate():
    """官方标注响应经 codec 后通过，且输入对象不被修改。"""
    js_result = _parse_fixture("responses-annotation-json_schema-response.json")
    js_expected = _fixture_json("model-annotation.json")
    for js_item in js_result["items"]:
        js_item["note"] = k_note
    for js_item in js_expected["items"]:
        js_item["note"] = k_note
    js_before = copy.deepcopy(js_result)

    js_validated = win.validate_window_result(
        js_result, **_annotation_kwargs())

    assert js_validated == js_expected
    assert type(js_validated) is dict
    assert js_result == js_before


def test_qc_fixture_through_codec_validates_with_exact_ai_category_rule():
    """官方 QC 响应的 AI:<category> 规则无需额外 known_rule_ids 即可通过。"""
    js_result = _parse_fixture("responses-qc-json_schema-response.json")

    js_validated = win.validate_window_result(js_result, **_qc_kwargs())

    assert js_validated == _fixture_json("model-qc.json")
    assert js_validated["items"][0]["rule_id"] == "AI:ANNOTATION_BOUNDARY"


def test_empty_model_through_codec_is_success_not_error():
    """合法空 items 经 codec 后返回成功空结果，不当作缺失/错误。"""
    js_empty = _fixture_json("model-empty.json")
    b_envelope = json.dumps({
        "id": "resp-empty",
        "object": "response",
        "status": "completed",
        "model": k_expected_model,
        "incomplete_details": None,
        "output": [{
            "id": "msg-empty",
            "type": "message",
            "status": "completed",
            "role": "assistant",
            "content": [{
                "type": "output_text",
                "text": json.dumps(js_empty, ensure_ascii=False),
            }],
        }],
        "usage": None,
    }).encode("utf-8")
    js_result = codec.parse_responses_response(
        b_envelope, expected_model=k_expected_model).output

    js_validated = win.validate_window_result(
        js_result, **_annotation_kwargs())

    assert js_validated == js_empty
    assert js_validated["items"] == []


# ---------------------------------------------------------------------------
# envelope、身份与上下文
# ---------------------------------------------------------------------------

def test_envelope_closed_keys_and_schema_version():
    """envelope 多键/缺键、schema_version 非 1 都拒绝。"""
    js_result = _annotation_result()
    js_result["extra"] = 1
    assert _error(_validate_annotation, js_result).code == \
        win.k_err_invalid_result

    js_result = _annotation_result()
    js_result.pop("limitations")
    assert _error(_validate_annotation, js_result).code == \
        win.k_err_invalid_result

    js_result = _annotation_result()
    js_result["schema_version"] = True
    assert _error(_validate_annotation, js_result).code == \
        win.k_err_invalid_result

    js_result = _annotation_result()
    js_result["schema_version"] = 1.0
    assert _error(_validate_annotation, js_result).code == \
        win.k_err_invalid_result

    js_result = _annotation_result()
    js_result["schema_version"] = 2
    assert _error(_validate_annotation, js_result).code == \
        win.k_err_invalid_result


@pytest.mark.parametrize("str_key,value", [
    ("task_kind", win.k_task_qc),
    ("episode_id", "1"),
    ("window_id", "a" * 32),
])
def test_identity_mismatch_rejected(str_key, value):
    """task_kind/episode/window 必须与冻结值精确一致。"""
    js_result = _annotation_result()
    js_result[str_key] = value
    error = _error(_validate_annotation, js_result)
    assert error.code == win.k_err_identity


@pytest.mark.parametrize("js_kwargs", [
    {"task_kind": "OTHER"},
    {"episode_id": "01"},
    {"window_id": "A" * 32},
    {"window_start_us": 10, "window_end_us": 10},
    {"max_total_evidence_refs": win.k_max_total_evidence_refs + 1},
])
def test_invalid_frozen_context_rejected(js_kwargs):
    """调用方冻结上下文本身非法时先拒绝。"""
    assert _error(_validate_annotation, None, **js_kwargs).code == \
        win.k_err_invalid_result


def test_items_and_limitations_must_be_lists():
    """items/limitations 不是 JSON 数组时拒绝。"""
    js_result = _annotation_result()
    js_result["items"] = ()
    assert _error(_validate_annotation, js_result).code == \
        win.k_err_invalid_result

    js_result = _annotation_result()
    js_result["limitations"] = "SPARSE_FRAMES"
    assert _error(_validate_annotation, js_result).code == \
        win.k_err_invalid_result


# ---------------------------------------------------------------------------
# 标注 item
# ---------------------------------------------------------------------------

def test_annotation_item_closed_keys():
    """标注 item 多键/缺键拒绝。"""
    js_result = _annotation_result()
    js_result["items"][0]["extra"] = None
    assert _error(_validate_annotation, js_result).code == \
        win.k_err_invalid_result

    js_result = _annotation_result()
    js_result["items"][0].pop("rationale")
    assert _error(_validate_annotation, js_result).code == \
        win.k_err_invalid_result


def test_label_is_allowed_per_kind():
    """标签白名单按 interval/point 分开，不能用另一个 kind 的标签。"""
    js_result = _annotation_result()
    js_result["items"][0]["kind"] = "point"
    js_result["items"][0]["start_us"] = 1_500_000
    js_result["items"][0]["end_us"] = 1_500_000
    assert _error(
        _validate_annotation, js_result,
        allowed_labels={"interval": {k_label_id}, "point": set()}
    ).code == win.k_err_label

    js_result = _annotation_result()
    js_result["items"][0]["label_id"] = "a" * 32
    assert _error(_validate_annotation, js_result).code == win.k_err_label


@pytest.mark.parametrize("js_attrs", [
    {"arm": "left"},
    {"arm": "left", "object_id": None, "extra": None},
    {"arm": "up", "object_id": None},
    {"arm": None, "object_id": "bad space"},
])
def test_annotation_attrs_closed_and_bounded(js_attrs):
    """attrs 闭键、arm 枚举、object_id 模式。"""
    js_result = _annotation_result()
    js_result["items"][0]["attrs"] = js_attrs
    assert _error(_validate_annotation, js_result).code == \
        win.k_err_invalid_result


def test_annotation_attrs_accepts_valid_object_id():
    """合法 object_id 通过。"""
    js_result = _annotation_result()
    js_result["items"][0]["attrs"] = {"arm": "both", "object_id": "obj-1:2"}
    assert _validate_annotation(js_result)["items"][0]["attrs"] == \
        {"arm": "both", "object_id": "obj-1:2"}


@pytest.mark.parametrize("start_us,end_us,kwargs", [
    (None, None, {}),
    (1_250_000, 2_680_000, {}),
    (9_000_000, 10_000_000, {}),
    (1_500_000, 1_500_000, {"kind": "point"}),
    (0, 0, {"kind": "point"}),
])
def test_valid_time_semantics(start_us, end_us, kwargs):
    """两端 null、区间、右端等于窗口 end、点都合法。"""
    js_result = _annotation_result()
    js_result["items"][0].update(kwargs)
    js_result["items"][0]["start_us"] = start_us
    js_result["items"][0]["end_us"] = end_us
    assert _validate_annotation(js_result)["items"][0]["start_us"] == start_us


@pytest.mark.parametrize("start_us,end_us,kwargs", [
    (None, 2_680_000, {}),
    (1_250_000, None, {}),
    (1_250_000, 1_250_000, {}),
    (1_500_000, 1_500_001, {"kind": "point"}),
    (10_000_000, 10_000_000, {"kind": "point"}),
    (-1, 2_680_000, {}),
    (1_250_000, 10_000_001, {}),
    (True, 2_680_000, {}),
    (1.0, 2_680_000, {}),
])
def test_invalid_time_semantics(start_us, end_us, kwargs):
    """只空一端、点/区间混用、越界、bool/float 都拒绝。"""
    js_result = _annotation_result()
    if kwargs.get("kind") == "point":
        js_result["items"][0]["kind"] = "point"
    js_result["items"][0]["start_us"] = start_us
    js_result["items"][0]["end_us"] = end_us
    error = _error(_validate_annotation, js_result)
    assert error.code == win.k_err_time


@pytest.mark.parametrize("confidence", [None, 0, 1, 0.0, 0.71, 1.0])
def test_confidence_valid_values(confidence):
    """null 与 [0,1] 有限数通过。"""
    js_result = _annotation_result()
    js_result["items"][0]["confidence"] = confidence
    assert _validate_annotation(js_result)["items"][0]["confidence"] == \
        confidence


@pytest.mark.parametrize("confidence", [
    -0.1, 1.1, float("nan"), float("inf"), float("-inf"), True, "0.5",
])
def test_confidence_invalid_values(confidence):
    """越界、非有限、bool、字符串拒绝。"""
    js_result = _annotation_result()
    js_result["items"][0]["confidence"] = confidence
    assert _error(_validate_annotation, js_result).code == \
        win.k_err_invalid_result


def test_rationale_null_or_bounded_string():
    """rationale 可为 null；空串/超长拒绝。"""
    js_result = _annotation_result()
    js_result["items"][0]["rationale"] = None
    assert _validate_annotation(js_result)["items"][0]["rationale"] is None

    js_result = _annotation_result()
    js_result["items"][0]["rationale"] = ""
    assert _error(_validate_annotation, js_result).code == \
        win.k_err_invalid_result

    js_result = _annotation_result()
    js_result["items"][0]["rationale"] = "x" * 2049
    assert _error(_validate_annotation, js_result).code == \
        win.k_err_invalid_result


def test_annotation_note_is_carried_through_unchanged():
    """合法 note 原样保留在校验结果中（不裁剪、不改写）。"""
    js_result = _annotation_result()
    js_result["items"][0]["note"] = "  接触并夹持目标物体。  "
    assert _validate_annotation(js_result)["items"][0]["note"] == \
        "  接触并夹持目标物体。  "


def test_annotation_note_accepts_exactly_512_utf8_bytes():
    """恰好 512 UTF-8 字节的 note 通过。"""
    js_result = _annotation_result()
    js_result["items"][0]["note"] = "a" * 512
    assert len(js_result["items"][0]["note"].encode("utf-8")) == 512
    assert _validate_annotation(js_result)["items"][0]["note"] == "a" * 512


def test_annotation_note_multibyte_counts_bytes_not_chars():
    """多字节字符按 UTF-8 字节计数：512 字节通过，513 字节拒绝。"""
    str_two_byte = "中" * 170 + "ab"  # 170*3 + 2 = 512 字节
    js_result = _annotation_result()
    js_result["items"][0]["note"] = str_two_byte
    assert len(str_two_byte.encode("utf-8")) == 512
    assert _validate_annotation(js_result)["items"][0]["note"] == str_two_byte

    str_over = "中" * 171  # 513 字节
    js_result = _annotation_result()
    js_result["items"][0]["note"] = str_over
    assert _error(_validate_annotation, js_result).code == win.k_err_note


@pytest.mark.parametrize("note", [
    "a" * 513,
    "",
    "   ",
    "\t\n",
    123,
    None,
    ["caption"],
    True,
    "\ud800",
])
def test_annotation_note_invalid_fails_with_stable_code(note):
    """非字符串/空/仅空白/无效 UTF-8/超长 note 都以稳定 code 拒绝。"""
    js_result = _annotation_result()
    js_result["items"][0]["note"] = note
    assert _error(_validate_annotation, js_result).code == win.k_err_note


def test_annotation_note_with_newlines_and_tabs_is_carried_through():
    """控制字符（换行/回车/制表）与后端一致，不拒绝且原样保留。"""
    str_note = "第一行：接近。\n第二行：抓取。\r\n\t结束。\x00"
    js_result = _annotation_result()
    js_result["items"][0]["note"] = str_note
    assert _validate_annotation(js_result)["items"][0]["note"] == str_note


def test_annotation_missing_note_is_rejected():
    """缺失 note 是错误：本变更要求 AI 必须产出字幕。"""
    js_result = _annotation_result()
    js_result["items"][0].pop("note")
    assert _error(_validate_annotation, js_result).code == win.k_err_note


def test_annotation_suggestion_with_only_note_is_accepted():
    """没有 label_id、只有非空自由文本 note 的建议合法。"""
    js_result = _annotation_result()
    js_result["items"][0].pop("label_id")
    js_result["items"][0]["note"] = "机械臂接近并抓取目标物体。"
    js_validated = _validate_annotation(js_result)
    assert "label_id" not in js_validated["items"][0]
    assert js_validated["items"][0]["note"] == "机械臂接近并抓取目标物体。"


def test_annotation_suggestion_label_id_is_optional_allowlist_checked():
    """带 label_id 的建议仍按 kind 白名单校验；非激活标签继续拒绝。"""
    js_result = _annotation_result()
    assert _validate_annotation(js_result)["items"][0]["label_id"] == k_label_id

    js_result = _annotation_result()
    js_result["items"][0]["label_id"] = "a" * 32
    assert _error(
        _validate_annotation, js_result,
        allowed_labels={"interval": {k_label_id}, "point": set()}
    ).code == win.k_err_label


def test_annotation_suggestion_with_neither_label_nor_note_is_rejected():
    """既无 label_id 也无 note 的建议以稳定 code 拒绝。"""
    js_result = _annotation_result()
    js_result["items"][0].pop("label_id")
    js_result["items"][0].pop("note")
    error = _error(_validate_annotation, js_result)
    assert error.code == win.k_err_note
    assert error.item_index == 0


def test_annotation_suggestion_with_only_note_and_empty_allowlist():
    """冻结空白名单下，只带 note 的建议通过校验。"""
    js_result = _annotation_result()
    js_result["items"][0].pop("label_id")
    js_result["items"][0]["note"] = "从接近到放置的完整阶段描述。"
    js_validated = _validate_annotation(
        js_result, allowed_labels={"interval": set(), "point": set()})
    assert "label_id" not in js_validated["items"][0]


def test_annotation_blank_note_rejected_even_without_label_id():
    """不带 label_id 时，空白 note 仍按 note 错误拒绝。"""
    js_result = _annotation_result()
    js_result["items"][0].pop("label_id")
    js_result["items"][0]["note"] = "   "
    assert _error(_validate_annotation, js_result).code == win.k_err_note


def test_annotation_note_error_does_not_echo_value():
    """note 校验错误不回显模型文本。"""
    js_result = _annotation_result()
    js_result["items"][0]["note"] = "secret-provider-note" + "x" * 513
    error = _error(_validate_annotation, js_result)
    assert error.code == win.k_err_note
    assert "secret-provider-note" not in str(error)


@pytest.mark.parametrize("str_key", ["caption", "note_text", "notes"])
def test_annotation_unknown_note_like_keys_still_rejected(str_key):
    """未知键（包括近似 note 的键）仍按闭键拒绝。"""
    js_result = _annotation_result()
    js_result["items"][0][str_key] = "x"
    assert _error(_validate_annotation, js_result).code == \
        win.k_err_invalid_result


# ---------------------------------------------------------------------------
# 证据
# ---------------------------------------------------------------------------

@pytest.mark.parametrize("js_evidence", [
    [],
    [k_evidence_id, k_evidence_id],
    ["a" * 32],
    ["not-a-32hex-id"],
    [k_evidence_id, 123],
])
def test_evidence_ids_must_be_nonempty_unique_and_allowlisted(js_evidence):
    """证据非空、唯一、32hex 且在本窗白名单内。"""
    js_result = _annotation_result()
    js_result["items"][0]["evidence_ids"] = js_evidence
    assert _error(_validate_annotation, js_result).code == \
        win.k_err_evidence


def test_evidence_ids_per_item_limit():
    """单项证据超过 128 条拒绝。"""
    js_result = _annotation_result()
    js_result["items"][0]["evidence_ids"] = [
        f"{n_index:032x}" for n_index in range(129)]
    assert _error(_validate_annotation, js_result).code == win.k_err_limit


def test_evidence_refs_total_limit_across_result():
    """整窗证据引用总数超限时在越界 item 上拒绝。"""
    js_result = _annotation_result()
    js_result["items"].append(copy.deepcopy(js_result["items"][0]))
    error = _error(_validate_annotation, js_result,
                   max_total_evidence_refs=1)
    assert error.code == win.k_err_limit
    assert error.item_index == 1


# ---------------------------------------------------------------------------
# QC item
# ---------------------------------------------------------------------------

def test_qc_known_rule_id_allowed():
    """已知规则 ID 通过。"""
    js_result = _qc_result()
    js_result["items"][0]["rule_id"] = "RULE_1"
    assert _validate_qc(js_result, known_rule_ids={"RULE_1"})["items"][0][
        "rule_id"] == "RULE_1"


@pytest.mark.parametrize("str_rule_id", [
    "AI:LABEL_SEMANTICS",
    "UNKNOWN_RULE",
    "",
    "x" * 129,
])
def test_qc_rule_id_must_be_known_or_exact_ai_category(str_rule_id):
    """非已知规则且非精确 AI:<category> 拒绝。"""
    js_result = _qc_result()
    js_result["items"][0]["rule_id"] = str_rule_id
    expected = win.k_err_invalid_result if str_rule_id in ("", "x" * 129) \
        else win.k_err_rule
    assert _error(_validate_qc, js_result).code == expected


@pytest.mark.parametrize("str_key,value", [
    ("category", "OTHER"),
    ("severity", "P4"),
    ("message", ""),
    ("recommendation", "x" * 2049),
])
def test_qc_field_enums_and_bounds(str_key, value):
    """QC category/severity 枚举及文本边界。"""
    js_result = _qc_result()
    js_result["items"][0][str_key] = value
    assert _error(_validate_qc, js_result).code == win.k_err_invalid_result


def test_qc_item_closed_keys():
    """QC item 多键/缺键拒绝。"""
    js_result = _qc_result()
    js_result["items"][0]["extra"] = None
    assert _error(_validate_qc, js_result).code == win.k_err_invalid_result

    js_result = _qc_result()
    js_result["items"][0].pop("recommendation")
    assert _error(_validate_qc, js_result).code == win.k_err_invalid_result


def test_qc_item_with_note_is_rejected():
    """QC 结果不得携带标注 note；闭键校验拒绝。"""
    js_result = _qc_result()
    js_result["items"][0]["note"] = "不属于 QC 的字幕"
    assert _error(_validate_qc, js_result).code == win.k_err_invalid_result


def test_qc_accepts_point_and_interval_times():
    """QC 无 kind：等值时间按点接受，区间右端可等于窗口 end。"""
    js_result = _qc_result()
    js_result["items"][0]["start_us"] = 1_500_000
    js_result["items"][0]["end_us"] = 1_500_000
    assert _validate_qc(js_result)["items"][0]["start_us"] == 1_500_000

    js_result = _qc_result()
    js_result["items"][0]["start_us"] = 9_000_000
    js_result["items"][0]["end_us"] = k_window_end_us
    assert _validate_qc(js_result)["items"][0]["end_us"] == k_window_end_us

    js_result = _qc_result()
    js_result["items"][0]["start_us"] = k_window_end_us
    js_result["items"][0]["end_us"] = k_window_end_us
    assert _error(_validate_qc, js_result).code == win.k_err_time


# ---------------------------------------------------------------------------
# limitations、数量与错误安全
# ---------------------------------------------------------------------------

@pytest.mark.parametrize("js_limitations,code", [
    ([], None),
    (["SPARSE_FRAMES", "STATE_UNKNOWN"], None),
    (["SPARSE_FRAMES", "SPARSE_FRAMES"], win.k_err_invalid_result),
    (["UNKNOWN"], win.k_err_invalid_result),
    (["SPARSE_FRAMES"] * 6, win.k_err_limit),
])
def test_limitations(js_limitations, code):
    """limitations 空/合法去重通过；重复/未知/超量拒绝。"""
    js_result = _annotation_result()
    js_result["limitations"] = js_limitations
    if code is None:
        assert _validate_annotation(js_result)["limitations"] == js_limitations
    else:
        assert _error(_validate_annotation, js_result).code == code


def test_item_count_limit():
    """items 超过 500 条拒绝。"""
    js_result = _annotation_result()
    js_result["items"] = [copy.deepcopy(js_result["items"][0])
                          for _ in range(win.k_max_items + 1)]
    assert _error(_validate_annotation, js_result).code == win.k_err_limit


def test_error_reports_safe_item_index_without_field_values():
    """错误带 item 下标，但不回显非法标签值。"""
    js_result = _annotation_result()
    js_result["items"].append(copy.deepcopy(js_result["items"][0]))
    js_result["items"][1]["label_id"] = "secret-provider-label"
    error = _error(_validate_annotation, js_result)
    assert error.code == win.k_err_label
    assert error.item_index == 1
    assert "secret-provider-label" not in str(error)


def test_empty_items_direct_is_valid():
    """直接传入合法空 items 也返回成功。"""
    js_result = _annotation_result()
    js_result["items"] = []
    assert _validate_annotation(js_result)["items"] == []
