"""问题分块（契约 v1）的单元与集成测试。

覆盖：
- 触发条件：问题数 >300 或紧凑 JSON >1 MiB；未触发时保持内联。
- 分片：每片 ≤300 条 / 1 MiB、分片顺序与计数、index/issues_ref 摘要与大小一致。
- 上限：单文件 4 MiB、附件合计 16 MiB 超限失败；路径只允许包内相对路径。
- pipeline：大问题集合报告 `issues=[]` + `issues_ref`，`_attachments` 含 index/parts；
  小集合保持内联；REJECT 时 count>0；分块错误转 QcError。
- 包级：attachments 聚合分块附件，包级索引问题合集不因分块变空。
- 转换器：分块附件写出且摘要一致；缺失/摘要不符/字段互斥直接失败。
"""

from __future__ import annotations

import hashlib
import json
import sys
from pathlib import Path

import pytest

k_repo_root = Path(__file__).resolve().parents[2]
for str_path in (str(k_repo_root / "python"), str(k_repo_root / "worker"),
                 str(k_repo_root / "worker" / "tests")):
    if str_path not in sys.path:
        sys.path.insert(0, str_path)

from qc import issues_chunk
from qc.event_qc.issue import P2, QcIssue
from qc.evidence import evidence_text
from qc.pipeline import QcError


def _issues(n_count: int = 350, n_reason_len: int = 0) -> list:
    """构造已序列化的问题列表。"""
    return [{"rule": "MM-E99", "severity": "P2",
             "reason": f"批量问题 {n_index:04d}" + "x" * n_reason_len}
            for n_index in range(n_count)]


def _index_by_path(js_out) -> dict:
    """按路径索引附件。"""
    return {js_attachment["path"]: js_attachment
            for js_attachment in js_out["attachments"]}


# ------------------------------------------------------------ 触发与分片

def test_needs_chunk_count_threshold_is_strictly_greater_than_300():
    """问题数 300 不分块，301 分块（阈值是严格大于）。"""
    assert issues_chunk.needs_chunk([]) is False
    assert issues_chunk.needs_chunk(_issues(299)) is False
    assert issues_chunk.needs_chunk(_issues(300)) is False
    assert issues_chunk.needs_chunk(_issues(301)) is True


def test_needs_chunk_byte_threshold_uses_compact_json():
    """问题很少但紧凑 JSON >1 MiB 也触发；写盘文本口径单独计算。"""
    v_issues = _issues(1, n_reason_len=1_200_000)
    assert issues_chunk.needs_chunk(v_issues) is True
    n_compact = issues_chunk._compact_json_bytes(v_issues)
    n_stored = len(evidence_text(v_issues).encode("utf-8"))
    assert n_compact > issues_chunk.k_chunk_threshold_bytes
    # 缩进与换行让写盘文本更长：两个口径不能互相替代。
    assert n_stored > n_compact


def test_needs_chunk_rejects_non_list():
    """非数组输入直接失败，不静默当成无问题。"""
    with pytest.raises(ValueError, match="列表"):
        issues_chunk.needs_chunk({"rule": "MM-E99"})


def test_build_issues_chunk_below_threshold_keeps_inline():
    """未触发：不产出附件与 issues_ref。"""
    js_out = issues_chunk.build_issues_chunk({"episode_index": 0}, _issues(300))
    assert js_out == {"attachments": [], "issues_ref": None, "total_bytes": 0}


def test_build_issues_chunk_parts_by_count_and_order():
    """601 条按 300 条分片：计数、顺序、摘要与 issues_ref 自洽。"""
    v_issues = _issues(601)
    js_out = issues_chunk.build_issues_chunk({"episode_index": 7}, v_issues)

    map_attachments = _index_by_path(js_out)
    js_index = json.loads(
        map_attachments["qc/issues/000007/index.json"]["text"])
    assert js_index["episode_index"] == 7
    assert js_index["count"] == 601
    assert [js_part["count"] for js_part in js_index["parts"]] == [300, 300, 1]

    v_order: list = []
    for js_part_ref in js_index["parts"]:
        js_attachment = map_attachments[js_part_ref["path"]]
        by_text = js_attachment["text"].encode("utf-8")
        assert js_part_ref["sha256"] == hashlib.sha256(by_text).hexdigest()
        assert js_part_ref["size"] == len(by_text)
        js_part = json.loads(js_attachment["text"])
        assert js_part["part_index"] == js_index["parts"].index(js_part_ref)
        assert len(js_part["issues"]) == js_part_ref["count"]
        v_order.extend(js_issue["reason"] for js_issue in js_part["issues"])
    assert v_order == [js_issue["reason"] for js_issue in v_issues]

    js_ref = js_out["issues_ref"]
    assert js_ref["path"] == "qc/issues/000007/index.json"
    assert js_ref["count"] == 601
    assert js_ref["parts"] == js_index["parts"]
    js_index_attachment = map_attachments[js_ref["path"]]
    assert js_ref["sha256"] == js_index_attachment["sha256"]
    assert js_ref["size"] == js_index_attachment["size"]
    assert js_out["total_bytes"] == sum(
        js_attachment["size"] for js_attachment in js_out["attachments"])


def test_build_issues_chunk_parts_by_bytes(monkeypatch):
    """写盘文本超过分片字节上限时提前切片，分片至少 1 条。"""
    monkeypatch.setattr(issues_chunk, "k_part_max_bytes", 400)
    v_issues = _issues(301)
    js_out = issues_chunk.build_issues_chunk({"episode_index": 0}, v_issues)
    map_attachments = _index_by_path(js_out)
    js_index = json.loads(map_attachments["qc/issues/000000/index.json"]["text"])
    assert len(js_index["parts"]) >= 2
    n_sum = 0
    for js_part_ref in js_index["parts"]:
        assert js_part_ref["size"] <= 400
        n_sum += js_part_ref["count"]
    assert n_sum == 301
    assert js_index["count"] == 301


def test_build_issues_chunk_limits(monkeypatch):
    """单文件 >4 MiB 与附件合计 >16 MiB 都失败，不截断。"""
    assert issues_chunk.k_max_file_bytes == 4 * 1024 * 1024
    assert issues_chunk.k_max_total_bytes == 16 * 1024 * 1024
    v_issues = _issues(350)
    js_out = issues_chunk.build_issues_chunk({"episode_index": 0}, v_issues)
    n_first_size = js_out["attachments"][0]["size"]

    monkeypatch.setattr(issues_chunk, "k_max_file_bytes", n_first_size - 1)
    with pytest.raises(ValueError, match="单文件上限"):
        issues_chunk.build_issues_chunk({"episode_index": 0}, v_issues)

    monkeypatch.setattr(issues_chunk, "k_max_file_bytes", 4 * 1024 * 1024)
    monkeypatch.setattr(issues_chunk, "k_max_total_bytes", n_first_size)
    with pytest.raises(ValueError, match="附件上限"):
        issues_chunk.build_issues_chunk({"episode_index": 0}, v_issues)


def test_issues_chunk_paths_are_package_relative():
    """分块附件路径都是包内相对路径。"""
    js_out = issues_chunk.build_issues_chunk({"episode_index": 1234567},
                                             _issues(350))
    for js_attachment in js_out["attachments"]:
        str_path = js_attachment["path"]
        assert str_path.startswith("qc/issues/1234567/")
        assert not str_path.startswith("/")
        assert ".." not in str_path.split("/")


def test_build_issues_chunk_rejects_non_object_issue():
    """问题列表含非对象元素：失败而不是静默丢弃。"""
    with pytest.raises(ValueError, match="非对象"):
        issues_chunk.build_issues_chunk({"episode_index": 0},
                                        _issues(301) + ["oops"])


# ------------------------------------------------------- pipeline 集成

def _fake_event_basics(monkeypatch, n_issues: int):
    """把事件检查的问题列表替换成固定条数的批量问题。"""
    from qc.mm import event as mm_event

    fn_original = mm_event.check_event_basics

    def _fake(*args, **kwargs):
        js_out = dict(fn_original(*args, **kwargs))
        js_out["issues"] = [QcIssue("MM-E99", P2, f"批量问题 {n_index:04d}")
                            for n_index in range(n_issues)]
        return js_out

    monkeypatch.setattr(mm_event, "check_event_basics", _fake)


def _run_v2(n_issues: int, monkeypatch, v_frames=None):
    """用批量问题跑一次单集 v2，返回报告。"""
    import test_evidence_attachments as evidence_helpers

    _fake_event_basics(monkeypatch, n_issues)
    js_episode, js_config = evidence_helpers._pipeline_episode([])
    return evidence_helpers._run_v2_with_events(
        js_config, js_episode,
        v_frames if v_frames is not None else evidence_helpers._pipeline_frames())


def test_pipeline_chunks_large_issue_set(monkeypatch):
    """>300 条问题：报告 issues 为空、issues_ref 非空、附件包含 index/parts。"""
    js_rep = _run_v2(350, monkeypatch)

    assert js_rep["issues"] == []
    js_ref = js_rep["issues_ref"]
    assert js_ref["count"] >= 350
    assert js_ref["path"] == "qc/issues/000000/index.json"
    n_sum = sum(int(js_part["count"]) for js_part in js_ref["parts"])
    assert n_sum == js_ref["count"]
    map_attachments = {js_attachment["path"]: js_attachment
                       for js_attachment in js_rep["_attachments"]}
    assert js_ref["path"] in map_attachments
    for js_part in js_ref["parts"]:
        js_attachment = map_attachments[js_part["path"]]
        by_text = js_attachment["text"].encode("utf-8")
        assert js_part["sha256"] == hashlib.sha256(by_text).hexdigest()
        assert js_part["size"] == len(by_text)


def test_pipeline_keeps_small_issue_set_inline(monkeypatch):
    """少量问题：保持内联 issues，不写 issues_ref。"""
    js_rep = _run_v2(2, monkeypatch)
    assert len(js_rep["issues"]) >= 2
    assert "issues_ref" not in js_rep
    assert not any(str(js_attachment["path"]).startswith("qc/issues/")
                   for js_attachment in js_rep["_attachments"])


def test_pipeline_reject_with_chunk_has_positive_count(monkeypatch):
    """REJECT + 分块：issues_ref.count>0，不出现 REJECT+空依据。"""
    import test_evidence_attachments as evidence_helpers

    v_frames = evidence_helpers._pipeline_frames()
    v_frames[5]["timestamp"] = v_frames[4]["timestamp"] - 0.01
    js_rep = _run_v2(350, monkeypatch, v_frames=v_frames)
    assert js_rep["decision"] == "REJECT"
    assert js_rep["issues"] == []
    assert js_rep["issues_ref"]["count"] > 0


def test_pipeline_maps_chunk_errors_to_qcerror(monkeypatch):
    """分块失败：ValueError 转 QcError，不产出半份报告。"""
    import test_evidence_attachments as evidence_helpers

    def _boom(*args, **kwargs):
        raise ValueError("分片超限")

    monkeypatch.setattr(issues_chunk, "build_issues_chunk", _boom)
    js_episode, js_config = evidence_helpers._pipeline_episode([])
    with pytest.raises(QcError, match="问题分块不合法"):
        evidence_helpers._run_v2_with_events(
            js_config, js_episode, evidence_helpers._pipeline_frames())


# ------------------------------------------------------------ 包级与转换

def test_package_aggregates_chunk_and_keeps_index_issues(monkeypatch, tmp_path):
    """包级：attachments 含分块附件；索引问题合集与 decision 不因分块丢失。"""
    import test_qc_package_schema2 as package_helpers

    from qc import pipeline as pipeline_mod

    def _clear(*_args, **_kwargs):
        return {"issues": [], "coverage": [], "candidates": [], "stats": {}}

    _fake_event_basics(monkeypatch, 400)
    monkeypatch.setattr(pipeline_mod.mm_camera, "check_cameras", _clear)
    monkeypatch.setattr(pipeline_mod.mm_joint_gripper, "check_joint_gripper", _clear)
    monkeypatch.setattr(pipeline_mod.mm_joint_rules, "check_joint_rules", _clear)
    monkeypatch.setattr(pipeline_mod.mm_gripper_rules, "check_gripper_rules", _clear)
    path_root = tmp_path / "ds"
    js_converter_report = package_helpers._write_package(path_root)
    js_out = package_helpers._run(path_root, js_converter_report,
                                  package_helpers._params())

    js_rep = js_out["reports"][0]
    n_detail = js_rep["issues_ref"]["count"]
    assert js_rep["issues"] == []
    assert n_detail == 400
    assert "_issues_all" not in js_rep
    v_paths = {js_attachment["path"] for js_attachment in js_out["attachments"]}
    assert "qc/issues/000000/index.json" in v_paths
    assert any(str_path.startswith("qc/issues/000000/part-")
               for str_path in v_paths)
    # 包级索引只保留计数与 issues_ref，明细留在分块；未合并 P=R。
    js_summary = js_out["index"]["issue_summaries"][0]
    assert js_out["index"]["issues"] == []
    assert js_summary["count"] == n_detail
    assert js_summary["must_handle_count"] >= 400
    assert js_summary["counts"] == {
        "version": 1, "review_rows": n_detail,
        "must_handle_rows": js_summary["must_handle_count"],
        "detail_rows": n_detail}
    assert js_summary["issues_ref"]["path"] == js_rep["issues_ref"]["path"]
    assert js_out["index"]["episodes"][0]["decision"] == js_rep["decision"]
    assert js_out["index"]["decision"] == js_rep["decision"]


def test_converter_writes_issues_chunk_with_matching_digests(monkeypatch, tmp_path):
    """转换器写出 qc/issues/** 并登记条目，报告引用与文件摘要一致。"""
    import test_evidence_attachments as evidence_helpers
    from sp_worker.converters import LeRobotEventQcConverter

    _fake_event_basics(monkeypatch, 350)
    path_in = tmp_path / "in"
    path_out = tmp_path / "out"
    evidence_helpers._write_package_with_event(path_in)
    v_out = LeRobotEventQcConverter().convert(
        evidence_helpers.package_entries(), path_in, path_out,
        evidence_helpers._converter_params(evidence_helpers._pipeline_config()))

    map_entries = {js_entry["path"]: js_entry for js_entry in v_out}
    js_rep = json.loads((path_out / "qc/episodes/000000.json").read_text(
        encoding="utf-8"))
    assert js_rep["issues"] == []
    js_ref = js_rep["issues_ref"]
    assert js_ref["count"] >= 350
    for js_part_ref in [js_ref] + list(js_ref["parts"]):
        str_path = js_part_ref["path"]
        assert str_path in map_entries
        assert map_entries[str_path]["role"] == "auxiliary"
        assert map_entries[str_path]["source"] == "converted"
        by_body = (path_out / str_path).read_bytes()
        assert hashlib.sha256(by_body).hexdigest() == js_part_ref["sha256"]
        assert len(by_body) == js_part_ref["size"]


def _chunk_attachments(n_issues: int = 350):
    """构造分块附件与合法报告，供校验矩阵复用。"""
    js_out = issues_chunk.build_issues_chunk({"episode_index": 0},
                                             _issues(n_issues))
    map_attachments = {js_attachment["path"]: js_attachment
                       for js_attachment in js_out["attachments"]}
    js_rep = {"issues": [], "issues_ref": js_out["issues_ref"]}
    return map_attachments, js_rep


def test_converter_verify_accepts_valid_chunk():
    """合法分块：索引/分片齐全、计数自洽，校验通过。"""
    from sp_worker import converters

    map_attachments, js_rep = _chunk_attachments()
    converters._verify_attachment_refs([js_rep], map_attachments)


def test_converter_verify_rejects_inline_and_ref_together():
    """issues 与 issues_ref 同时非空：字段互斥失败。"""
    from sp_worker import converters

    map_attachments, js_rep = _chunk_attachments()
    js_rep["issues"] = _issues(1)
    with pytest.raises(converters.ConverterError, match="互斥|不能同时"):
        converters._verify_attachment_refs([js_rep], map_attachments)


def test_converter_verify_rejects_missing_issues_and_ref():
    """issues 与 issues_ref 同时缺失：报告没有承载问题集合，失败。"""
    from sp_worker import converters

    with pytest.raises(converters.ConverterError, match="同时缺失"):
        converters._verify_attachment_refs([{"identity": {"episode_index": 0}}], {})


def test_converter_verify_rejects_missing_index():
    """issues_ref 的 index 未写出：失败。"""
    from sp_worker import converters

    map_attachments, js_rep = _chunk_attachments()
    map_attachments.pop(js_rep["issues_ref"]["path"])
    with pytest.raises(converters.ConverterError, match="未写出"):
        converters._verify_attachment_refs([js_rep], map_attachments)


def test_converter_verify_rejects_missing_part():
    """索引引用的 part 未写出：失败。"""
    from sp_worker import converters

    map_attachments, js_rep = _chunk_attachments()
    map_attachments.pop(js_rep["issues_ref"]["parts"][0]["path"])
    with pytest.raises(converters.ConverterError, match="未写出"):
        converters._verify_attachment_refs([js_rep], map_attachments)


def test_converter_verify_rejects_part_digest_mismatch():
    """分片摘要与报告声明不符：失败。"""
    from sp_worker import converters

    map_attachments, js_rep = _chunk_attachments()
    js_part_ref = js_rep["issues_ref"]["parts"][0]
    js_attachment = map_attachments[js_part_ref["path"]]
    map_attachments[js_part_ref["path"]] = {
        **js_attachment, "sha256": "0" * 64}
    with pytest.raises(converters.ConverterError, match="摘要不一致"):
        converters._verify_attachment_refs([js_rep], map_attachments)


def test_converter_verify_rejects_count_mismatch():
    """索引 count 与 issues_ref 不一致：失败。"""
    from sp_worker import converters

    map_attachments, js_rep = _chunk_attachments()
    str_index_path = js_rep["issues_ref"]["path"]
    js_attachment = map_attachments[str_index_path]
    js_index = json.loads(js_attachment["text"])
    js_index["count"] = 1
    str_text = evidence_text(js_index)
    map_attachments[str_index_path] = {
        "path": str_index_path, "text": str_text,
        "sha256": hashlib.sha256(str_text.encode("utf-8")).hexdigest(),
        "size": len(str_text.encode("utf-8"))}
    js_rep["issues_ref"] = {**js_rep["issues_ref"],
                            "sha256": map_attachments[str_index_path]["sha256"],
                            "size": map_attachments[str_index_path]["size"]}
    with pytest.raises(converters.ConverterError, match="count"):
        converters._verify_attachment_refs([js_rep], map_attachments)
