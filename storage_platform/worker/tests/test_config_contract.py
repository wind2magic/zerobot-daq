"""配置契约 v1 的规范化、摘要与冻结校验测试（配置契约文档 §3/§4）。

- 跨语言摘要夹具：Python 的规范化文本与摘要必须与期望值逐字节一致。
- 冻结校验：C0 控制字符、128 KiB 边界、摘要不符、契约版本范围与正文缺失。
- 字段访问：缺失不猜默认值，`evidence.search_padding_us` 是唯一缺省。
"""

from __future__ import annotations

import hashlib
import json
import sys
from pathlib import Path

import pytest

k_repo_root = Path(__file__).resolve().parents[2]
for str_path in (str(k_repo_root / "python"), str(k_repo_root / "worker")):
    if str_path not in sys.path:
        sys.path.insert(0, str_path)

from qc import config_contract as cc

k_fixture_path = (Path(__file__).resolve().parent / "fixtures"
                  / "config_contract_cases.json")


def _fixture() -> dict:
    """读跨语言夹具：cases / canonical / digests 三段同源。"""
    return json.loads(k_fixture_path.read_text(encoding="utf-8"))


def _frozen(js_config: dict, **js_extra) -> dict:
    """构造带正确摘要的任务参数。"""
    js_parameters = {"quality_config": js_config,
                     "quality_config_digest": cc.config_digest(js_config)}
    js_parameters.update(js_extra)
    return js_parameters


def _v1_config(**js_extra) -> dict:
    """最小可核对的配置正文：契约版本 + 指定字段。"""
    js_config = {"config_contract_version": "1",
                 "mode": "annotated_multimodal_v1"}
    js_config.update(js_extra)
    return js_config


# ------------------------------------------------- 规范化 JSON 与摘要

@pytest.mark.parametrize("str_case", ["canonical_cases", "simple"])
def test_canonical_json_matches_cross_language_fixture(str_case):
    """规范化文本与 C++/nlohmann 夹具逐字节一致。"""
    js_fixture = _fixture()
    assert cc.canonical_json(js_fixture["cases"][str_case]) == \
        js_fixture["canonical"][str_case]


@pytest.mark.parametrize("str_case", ["canonical_cases", "simple"])
def test_config_digest_matches_cross_language_fixture(str_case):
    """摘要与夹具期望值一致：sha256(规范化 UTF-8 文本)。"""
    js_fixture = _fixture()
    assert cc.config_digest(js_fixture["cases"][str_case]) == \
        js_fixture["digests"][str_case]


def test_canonical_json_sorts_keys_and_keeps_non_ascii():
    """对象键排序、紧凑分隔符、非 ASCII 不转义。"""
    assert cc.canonical_json({"z": 1, "a": "中"}) == '{"a":"中","z":1}'
    assert cc.canonical_json([1.0, 1e-07]) == "[1.0,1e-07]"


def test_config_digest_is_lowercase_sha256_of_canonical_bytes():
    js_config = {"b": 2, "a": 1}
    str_expected = hashlib.sha256(b'{"a":1,"b":2}').hexdigest()
    assert cc.config_digest(js_config) == str_expected
    assert str_expected == str_expected.lower()
    assert len(cc.config_digest(js_config)) == 64


def test_config_size_bytes_counts_canonical_utf8_bytes():
    """大小按规范化 JSON 的 UTF-8 字节数，不按 Python 对象或源文本。"""
    js_config = {"k": "中文"}
    assert cc.config_size_bytes(js_config) == len('{"k":"中文"}'.encode("utf-8"))
    assert cc.config_size_bytes(js_config) == 14


@pytest.mark.parametrize("js_config, str_expected", [
    ({}, "0"),
    (None, "0"),
    ({"config_contract_version": "1"}, "1"),
    ({"config_contract_version": 1}, "1"),
    ({"config_contract_version": None}, "0"),
])
def test_contract_version_reads_declared_value(js_config, str_expected):
    assert cc.contract_version(js_config) == str_expected


# ------------------------------------------------------- 冻结校验

def test_verify_frozen_config_accepts_matching_digest():
    js_config = _v1_config()
    js_frozen = cc.verify_frozen_config(_frozen(js_config))
    assert js_frozen["config"] == js_config
    assert js_frozen["contract_version"] == "1"
    assert js_frozen["legacy"] is False


def test_verify_frozen_config_reads_body_from_parameters():
    """任务把冻结正文放在 parameters 里时同样可核对。"""
    js_config = _v1_config()
    js_frozen = cc.verify_frozen_config(
        {"parameters": {"quality_config": js_config,
                        "quality_config_digest": cc.config_digest(js_config)}})
    assert js_frozen["config"] == js_config
    assert js_frozen["contract_version"] == "1"


def test_verify_frozen_config_legacy_without_body():
    """没有正文：旧契约 0，返回空配置，不猜一份空对象。"""
    js_frozen = cc.verify_frozen_config(
        {"quality_mode": "annotated_multimodal_v1",
         "quality_config_id": "cfg-1",
         "quality_config_digest": "a" * 64})
    assert js_frozen == {"config": {}, "contract_version": "0", "legacy": True}


def test_verify_frozen_config_rejects_digest_mismatch():
    js_config = _v1_config()
    with pytest.raises(ValueError, match="摘要不符"):
        cc.verify_frozen_config({"quality_config": js_config,
                                 "quality_config_digest": "f" * 64})


def test_verify_frozen_config_requires_frozen_digest():
    with pytest.raises(ValueError, match="缺少冻结摘要"):
        cc.verify_frozen_config({"quality_config": _v1_config()})


def test_verify_frozen_config_rejects_non_object_body():
    with pytest.raises(ValueError, match="必须是对象"):
        cc.verify_frozen_config({"quality_config": "{\"a\":1}",
                                 "quality_config_digest": "a" * 64})


@pytest.mark.parametrize("str_value", ["tab\ttab", "newline\nnl", "nul\x00",
                                       "unit\x1fsep"])
def test_verify_frozen_config_rejects_c0_control_chars(str_value):
    """配置字符串拒绝 C0 控制字符，摘要是否正确不影响拒绝顺序。"""
    js_config = _v1_config(note=str_value)
    with pytest.raises(ValueError, match="C0 控制字符"):
        cc.verify_frozen_config(_frozen(js_config))


def test_verify_frozen_config_rejects_control_char_in_key():
    js_config = _v1_config()
    js_config["bad\x01key"] = 1
    with pytest.raises(ValueError, match="C0 控制字符"):
        cc.verify_frozen_config(_frozen(js_config))


def test_verify_frozen_config_size_limit_boundary():
    """128 KiB 按规范化文本计算：恰好等于上限通过，多 1 字节拒绝。"""
    js_base = {"config_contract_version": "1", "pad": ""}
    n_pad = cc.k_config_size_limit_bytes - cc.config_size_bytes(js_base)
    js_at_limit = {"config_contract_version": "1", "pad": "x" * n_pad}
    assert cc.config_size_bytes(js_at_limit) == cc.k_config_size_limit_bytes
    js_frozen = cc.verify_frozen_config(_frozen(js_at_limit))
    assert js_frozen["contract_version"] == "1"

    js_over = {"config_contract_version": "1", "pad": "x" * (n_pad + 1)}
    assert cc.config_size_bytes(js_over) == cc.k_config_size_limit_bytes + 1
    with pytest.raises(ValueError, match="上限"):
        cc.verify_frozen_config(_frozen(js_over))


def test_verify_frozen_config_rejects_unsupported_contract_version():
    js_config = _v1_config(config_contract_version="2")
    with pytest.raises(ValueError, match="契约版本"):
        cc.verify_frozen_config(_frozen(js_config))


# --------------------------------------------------------- 字段访问

def test_missing_fields_return_empty_objects_without_guessing():
    assert cc.layout_of(None) == {}
    assert cc.layout_of({}) == {}
    assert cc.layout_of({"layout": "x"}) == {}
    assert cc.time_of({}) == {}
    assert cc.thresholds_of({}) == {}
    assert cc.training_of({}) == {}
    assert cc.labels_of({}) == []
    assert cc.labels_of({"labels": "x"}) == []


def test_field_accessors_return_copies():
    js_layout = {"cameras": []}
    js_out = cc.layout_of({"layout": js_layout})
    js_out["extra"] = True
    assert "extra" not in js_layout


def test_evidence_of_only_defaults_search_padding():
    assert cc.evidence_of({}) == {
        "search_padding_us": cc.k_evidence_search_padding_us_default}
    js_evidence = cc.evidence_of({"evidence": {"chunk_size_bytes": 1024}})
    assert js_evidence["chunk_size_bytes"] == 1024
    assert js_evidence["search_padding_us"] == 500000
    # 显式值（含 0）不被缺省覆盖。
    assert cc.evidence_of(
        {"evidence": {"search_padding_us": 0}})["search_padding_us"] == 0


def test_labels_drive_event_label_ids_and_bindings():
    js_config = {"labels": [
        {"label_id": "lbl_a", "event_kind": "instant"},
        {"label_id": "lbl_b", "event_kind": "interval"},
        {"label_id": "", "event_kind": "interval"},
        {"label_id": "lbl_missing_kind"},
        {"event_kind": "interval"},
    ]}
    assert cc.event_label_ids(js_config) == {"lbl_a", "lbl_b"}
    assert cc.event_label_bindings(js_config) == {
        "lbl_a": "instant", "lbl_b": "interval"}


def test_merge_event_label_bindings_prefers_config_when_present():
    js_config = {"labels": [{"label_id": "lbl_a", "event_kind": "instant"}]}
    assert cc.merge_event_label_bindings({"old": "GRASP"}, js_config) == {
        "lbl_a": "instant"}
    # 没有配置标签时保留旧任务的绑定表。
    assert cc.merge_event_label_bindings({"old": "GRASP"}, {}) == {"old": "GRASP"}
    assert cc.merge_event_label_bindings(None, None) == {}
