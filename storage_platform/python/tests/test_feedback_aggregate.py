"""离线证据聚合（sp_admin.feedback_aggregate）回归。

覆盖：
- 真实 ``data/episode_386.hdf5`` 作为已保存异常的原字节，经 ``feedback pack``
  生成并核验的批次；不解析、不修改源文件。
- 固定事实（录制端 episode_summaries）提供成功、未保存、跨 transfer 去重和冲突。
- 显式窗口、service_run/release + task×scene 分组、精确分母、接管 unknown、
  完整轨迹缺失单列。
- 可选独立期望名单只做漏供检测，不改变结果分母；未提供名单时只声称已提供尝试。
- 共享 parser helper ``add_aggregate_arguments`` 与 CLI handler。
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import shutil
from pathlib import Path

import pytest

from sp_admin import feedback_bundle, feedback_pack
from sp_admin.feedback_aggregate import (
    FeedbackAggregateError,
    add_aggregate_arguments,
    aggregate_feedback,
    cmd_feedback_aggregate,
)

k_repo = Path(__file__).resolve().parents[2]
k_hdf5 = k_repo / "data" / "episode_386.hdf5"
k_window_start = "2026-10-14T08:00:00Z"
k_window_end = "2026-10-14T09:00:00Z"


def _sha_file(path_file: Path) -> str:
    h_hash = hashlib.sha256()
    with path_file.open("rb") as h_in:
        for by_chunk in iter(lambda: h_in.read(1 << 20), b""):
            h_hash.update(by_chunk)
    return h_hash.hexdigest()


def _ids(str_episode_id: str):
    str_robot, str_batch, str_attempt = str_episode_id.split("/")
    return str_robot, str_batch, int(str_attempt.rsplit("-", 1)[1])


def _binding(str_run: str, str_release: str, str_char: str) -> dict:
    return {
        "identity_status": "verified",
        "release_id": str_release,
        "release_sha256": str_char * 64,
        "deployment_id": "deployment-" + str_run,
        "service_run_id": str_run,
        "runtime_id": "runtime-" + str_run,
        "runtime_manifest_sha256": "e" * 64,
        "bound_at": "2026-10-14T07:59:00Z",
        "identity_source": "bound_runtime_session",
    }


def _row(str_episode_id: str, js_binding: dict, **overrides) -> dict:
    str_robot, str_batch, n_attempt = _ids(str_episode_id)
    js_row = {
        "episode_id": str_episode_id,
        "robot_id": str_robot,
        "collection_batch_id": str_batch,
        "attempt_index": n_attempt,
        "started_at": "2026-10-14T08:00:00Z",
        "ended_at": "2026-10-14T08:01:00Z",
        "model_version": "policy-" + js_binding.get("service_run_id", "x"),
        "model_sha256": None,
        "model_digest_scope": None,
        "task": "pick_cup",
        "scene": "table_01",
        "recording_status": "saved",
        "outcome": "failure",
        "outcome_source": "operator",
        "marked_by": "operator_001",
        "marked_at": "2026-10-14T08:02:00Z",
        "failure_reasons": ["object_not_placed"],
        "events": [{"type": "takeover", "at": "2026-10-14T08:00:50Z",
                    "source": "runtime_log"}],
        "priority": "urgent",
        "retention_expires_at": "2027-01-12T08:01:00Z",
    }
    if js_binding.get("identity_status") == "verified":
        js_row["model_sha256"] = "c" * 64
        js_row["model_digest_scope"] = "deployment_model_file_inventory"
    if js_binding.get("identity_status") == "missing":
        js_row["model_sha256"] = None
        js_row["model_digest_scope"] = None
    js_row["deployment_ref"] = js_binding
    js_row.update(overrides)
    return js_row


def _metadata(js_row: dict) -> dict:
    js_out = {str_key: js_value for str_key, js_value in js_row.items()
              if str_key != "delivery_mode"}
    js_out["schema_version"] = 1
    return js_out


def _jsonl(js_rows) -> str:
    return "\n".join(json.dumps(js_row, ensure_ascii=False, sort_keys=True)
                     for js_row in js_rows) + "\n"


def _materialise(path_dst: Path) -> None:
    """硬链接或复制真实 HDF5；两种方式都不修改源文件。"""

    path_dst.parent.mkdir(parents=True, exist_ok=True)
    try:
        os.link(k_hdf5, path_dst)
    except OSError:
        shutil.copyfile(k_hdf5, path_dst)


def _build_bundle(tmp_path: Path) -> Path:
    tmp_path.mkdir(parents=True, exist_ok=True)
    path_source = tmp_path / "source"
    path_source.mkdir()
    str_full = "robot_007/batch-A/attempt-000003"
    str_success = "robot_007/batch-A/attempt-000004"
    str_unsaved = "robot_007/batch-A/attempt-000005"
    str_pending = "robot_007/batch-B/attempt-000001"
    str_unverified = "robot_007/batch-B/attempt-000002"
    lst_rows = [
        _row(str_full, _binding("run-a", "release-a", "a")),
        _row(str_success, _binding("run-a", "release-a", "a"),
             outcome="success", events=[], priority="normal",
             failure_reasons=[], started_at="2026-10-14T08:10:00Z",
             ended_at="2026-10-14T08:11:00Z",
             marked_at="2026-10-14T08:12:00Z"),
        _row(str_unsaved, _binding("run-a", "release-a", "a"),
             recording_status="not_saved", outcome="ambiguous",
             outcome_source=None, marked_by=None, marked_at=None,
             failure_reasons=[],
             events=[{"type": "recorder_error",
                      "at": "2026-10-14T08:20:30Z", "source": "runtime_log"}],
             started_at="2026-10-14T08:20:00Z",
             ended_at="2026-10-14T08:20:30Z",
             retention_expires_at="2027-01-12T08:20:30Z"),
        _row(str_pending, _binding("run-b", "release-b", "b"),
             events=[{"type": "collision", "at": "2026-10-14T08:30:30Z",
                      "source": "runtime_log"}],
             started_at="2026-10-14T08:30:00Z",
             ended_at="2026-10-14T08:31:00Z",
             marked_at="2026-10-14T08:32:00Z"),
        _row(str_unverified, {
            "identity_status": "missing",
            "missing_reason": "legacy_record_without_runtime_session",
        }, task="place_cup", scene="table_02", outcome="success",
             events=[], priority="normal", failure_reasons=[],
             started_at="2026-10-14T08:40:00Z",
             ended_at="2026-10-14T08:41:00Z",
             marked_at="2026-10-14T08:42:00Z"),
    ]
    (path_source / feedback_bundle.k_summaries_name).write_text(
        _jsonl(lst_rows), encoding="utf-8")
    for str_rel, js_value in (
            ("metadata/attempt-000003.json", _metadata(lst_rows[0])),
            ("metadata/attempt-000001.json", _metadata(lst_rows[3]))):
        path_file = path_source / str_rel
        path_file.parent.mkdir(parents=True, exist_ok=True)
        path_file.write_text(json.dumps(js_value, ensure_ascii=False,
                                        sort_keys=True), encoding="utf-8")
    _materialise(path_source / "raw/episode_386.hdf5")
    path_log = path_source / "logs/events.jsonl"
    path_log.parent.mkdir(parents=True, exist_ok=True)
    path_log.write_text('{"type":"recorder_error"}\n', encoding="utf-8")

    path_entries = tmp_path / "entries.json"
    path_entries.write_text(json.dumps({"schema_version": 1, "episodes": [
        {"episode_id": str_full,
         "metadata_path": "metadata/attempt-000003.json",
         "raw_path": "raw/episode_386.hdf5",
         "log_paths": ["logs/events.jsonl"]},
        {"episode_id": str_success},
        {"episode_id": str_unsaved, "log_paths": ["logs/events.jsonl"]},
        {"episode_id": str_pending,
         "metadata_path": "metadata/attempt-000001.json",
         "pending_full": True},
        {"episode_id": str_unverified},
    ]}, ensure_ascii=False), encoding="utf-8")
    path_output = tmp_path / "online_feedback_transfer-001"
    js_report = feedback_pack.pack_feedback(
        path_source, path_entries, "transfer-001", "2026-10-14T09:00:00Z",
        path_output)
    assert js_report["valid"] is True, js_report
    return path_output


def _build_facts(tmp_path: Path) -> Path:
    tmp_path.mkdir(parents=True, exist_ok=True)
    str_success = "robot_007/batch-A/attempt-000004"
    str_conflict = "robot_007/batch-C/attempt-000007"
    lst_rows = [
        # 跨 transfer 的同事实重复：应与批次内同尝试合并，不重复计分。
        _row(str_success, _binding("run-a", "release-a", "a"),
             outcome="success", events=[], priority="normal",
             failure_reasons=[], started_at="2026-10-14T08:10:00Z",
             ended_at="2026-10-14T08:11:00Z",
             marked_at="2026-10-14T08:12:00Z"),
        # 同一稳定尝试、不同结果：显式冲突，不覆盖。
        _row(str_conflict, _binding("run-c", "release-c", "f"),
             task="stack_cup", scene="table_03",
             events=[{"type": "timeout", "at": "2026-10-14T08:50:30Z",
                      "source": "runtime_log"}],
             started_at="2026-10-14T08:50:00Z",
             ended_at="2026-10-14T08:51:00Z",
             marked_at="2026-10-14T08:52:00Z"),
        _row(str_conflict, _binding("run-c", "release-c", "f"),
             task="stack_cup", scene="table_03", outcome="success",
             events=[], failure_reasons=[], priority="normal",
             started_at="2026-10-14T08:50:00Z",
             ended_at="2026-10-14T08:51:00Z",
             marked_at="2026-10-14T08:52:00Z"),
        # 窗口外尝试：应单列，不进入分母。
        _row("robot_007/batch-A/attempt-000001",
             _binding("run-a", "release-a", "a"), outcome="success",
             events=[], failure_reasons=[], priority="normal",
             started_at="2026-10-14T07:00:00Z",
             ended_at="2026-10-14T07:01:00Z",
             marked_at="2026-10-14T07:02:00Z"),
    ]
    path_file = tmp_path / "fixed_facts.jsonl"
    path_file.write_text(_jsonl(lst_rows), encoding="utf-8")
    return path_file


def _inputs(path_bundle: Path, path_facts: Path):
    return [
        {"kind": "verified_bundle", "path": path_bundle, "ref": "bundle-0"},
        {"kind": "fixed_facts", "path": path_facts, "ref": "facts-0"},
    ]


def _roster(path_file: Path, lst_keys, b_complete=True,
            opt_extra=None) -> Path:
    lst_expected = [{"robot_id": str_robot, "collection_batch_id": str_batch,
                     "attempt_index": n_attempt}
                    for str_robot, str_batch, n_attempt in lst_keys]
    if opt_extra is not None:
        lst_expected.append(opt_extra)
    js_root = {"schema_version": 1, "complete": b_complete,
               "window": {"start": k_window_start, "end": k_window_end},
               "expected_attempts": lst_expected}
    path_file.parent.mkdir(parents=True, exist_ok=True)
    path_file.write_text(json.dumps(js_root, ensure_ascii=False, sort_keys=True),
                         encoding="utf-8")
    return path_file


def test_real_hdf5_bundle_plus_facts_report(tmp_path):
    if not k_hdf5.is_file():
        pytest.skip(f"缺少真实输入 {k_hdf5}")
    str_before = _sha_file(k_hdf5)
    path_bundle = _build_bundle(tmp_path)
    path_facts = _build_facts(tmp_path)

    js_report = aggregate_feedback(
        _inputs(path_bundle, path_facts), window_start=k_window_start,
        window_end=k_window_end)

    # 真实 HDF5 只作为原字节；没有解析或修改。
    assert _sha_file(k_hdf5) == str_before
    assert (path_bundle / "raw/episode_386.hdf5").stat().st_size == k_hdf5.stat().st_size

    js_totals = js_report["totals"]
    assert js_totals["attempts_total"] == 6
    assert js_totals["conflict_attempts"] == 1
    assert js_totals["outcome_counts"] == {
        "success": 2, "partial_success": 0, "failure": 2,
        "ambiguous": 1, "not_assessed": 0}
    assert js_totals["denominators"]["confirmed_outcomes"] == 4
    assert js_totals["success_rate"] == pytest.approx(0.5)
    assert js_totals["recording_counts"] == {
        "saved": 5, "not_saved": 1, "unknown": 0}
    assert js_totals["takeover"]["numerator"] == 1
    assert js_totals["takeover"]["denominator"] == 5
    assert js_totals["takeover"]["unknown_attempts"] == 1
    assert js_totals["takeover"]["rate"] == pytest.approx(0.2)

    js_tr = js_totals["trajectory"]
    assert js_tr["expected_full_attempts"] == 2
    assert js_tr["delivered_full_attempts"] == 1
    assert js_tr["missing_full_attempts"] == 1
    assert js_tr["not_applicable_attempts"] == 3
    assert js_tr["conflict_attempts"] == 1
    assert js_tr["delivery_rate"] == pytest.approx(0.5)
    assert js_tr["missing_episode_ids"] == [
        "robot_007/batch-B/attempt-000001"]

    assert js_report["status"] == "conflict"
    assert [item["episode_id"] for item in js_report["conflicts"]] == [
        "robot_007/batch-C/attempt-000007"]
    assert [item["episode_id"] for item in
            js_report["missing"]["missing_full_trajectory"]] == [
        "robot_007/batch-B/attempt-000001"]
    assert js_report["excluded"]["outside_window_count"] == 1

    map_groups = {
        (item["identity"]["service_run_id"], item["task"], item["scene"]):
        item["status"] for item in js_report["groups"]}
    assert map_groups[("run-a", "pick_cup", "table_01")] == "complete"
    assert map_groups[("run-b", "pick_cup", "table_01")] == "partial"
    assert map_groups[("run-c", "stack_cup", "table_03")] == "conflict"
    assert map_groups[(None, "place_cup", "table_02")] == "complete"

    # 跨 transfer 同事实合并；producer 身份未被外部核验。
    assert js_report["inputs"][0]["integrity"] == "checksum_verified_bundle"
    assert js_report["inputs"][0]["producer_identity_verified"] is False
    assert js_report["platform_confirmed"] is False
    assert js_report["lineage"]["producer_declared"] is True
    assert js_report["lineage"]["producer_identity_verified"] is False
    assert js_report["must_not_be_used_as"] == ["offline_validation"]
    str_success_attempt = next(
        item for item in js_report["attempts"] if item["canonical_episode_id"]
        == "robot_007/batch-A/attempt-4")
    assert str_success_attempt["deduped_sources"] == 2

    # 确定性：同输入重复计算完全一致，且报告不含绝对临时路径。
    str_json = json.dumps(js_report, ensure_ascii=False, sort_keys=True)
    assert str(tmp_path) not in str_json
    assert js_report == aggregate_feedback(
        _inputs(path_bundle, path_facts), window_start=k_window_start,
        window_end=k_window_end)


def test_facts_only_has_no_trajectory_and_null_rate(tmp_path):
    """只有固定事实时不能声称已交付轨迹；期望为 0 时比率是 null。"""

    path_facts = _build_facts(tmp_path)
    js_report = aggregate_feedback(
        [{"kind": "fixed_facts", "path": path_facts, "ref": "facts-only"}],
        window_start=k_window_start, window_end=k_window_end)
    assert js_report["inputs"][0]["source_kind"] == "fixed_facts"
    assert js_report["inputs"][0]["integrity"] == "source_sha256_only"
    assert js_report["totals"]["attempts_total"] == 2
    js_tr = js_report["totals"]["trajectory"]
    assert js_tr["expected_full_attempts"] == 0
    assert js_tr["delivered_full_attempts"] == 0
    assert js_tr["delivery_rate"] is None
    assert js_tr["complete"] is False  # 冲突尝试使完整性不成立，但不伪造轨迹分母。


def test_coverage_without_roster_never_claims_full_window(tmp_path):
    if not k_hdf5.is_file():
        pytest.skip(f"缺少真实输入 {k_hdf5}")
    js_report = aggregate_feedback(
        _inputs(_build_bundle(tmp_path), _build_facts(tmp_path)),
        window_start=k_window_start, window_end=k_window_end)
    assert js_report["completeness_scope"] == "supplied_attempts"
    js_coverage = js_report["coverage"]
    assert js_coverage["scope"] == "supplied_attempts_only"
    assert js_coverage["operational_window_complete"] is False
    assert js_coverage["expected_attempt_count"] is None
    assert js_coverage["missing_attempt_count"] is None
    assert js_coverage["missing_attempts"] == []


def test_expected_roster_missing_attempt_separate_from_denominator(tmp_path):
    if not k_hdf5.is_file():
        pytest.skip(f"缺少真实输入 {k_hdf5}")
    path_roster = _roster(
        tmp_path / "roster-missing.json",
        [("robot_007", "batch-A", 3), ("robot_007", "batch-A", 4),
         ("robot_007", "batch-A", 5), ("robot_007", "batch-B", 1),
         ("robot_007", "batch-B", 2), ("robot_007", "batch-C", 7)],
        b_complete=True,
        opt_extra={"robot_id": "robot_007", "collection_batch_id": "batch-A",
                   "attempt_index": 6})
    js_report = aggregate_feedback(
        _inputs(_build_bundle(tmp_path), _build_facts(tmp_path)),
        window_start=k_window_start, window_end=k_window_end,
        expected_roster=path_roster)
    js_coverage = js_report["coverage"]
    assert js_coverage["scope"] == "independent_roster_incomplete"
    assert js_coverage["expected_attempt_count"] == 7
    assert js_coverage["missing_attempt_count"] == 1
    assert js_coverage["missing_attempts"][0]["episode_id"] == (
        "robot_007/batch-A/attempt-6")
    assert js_coverage["operational_window_complete"] is False
    # 漏供不改变结果分母。
    assert js_report["totals"]["denominators"]["confirmed_outcomes"] == 4


def test_expected_roster_complete_requires_declared_complete(tmp_path):
    if not k_hdf5.is_file():
        pytest.skip(f"缺少真实输入 {k_hdf5}")
    lst_keys = [("robot_007", "batch-A", 3), ("robot_007", "batch-A", 4),
                ("robot_007", "batch-A", 5), ("robot_007", "batch-B", 1),
                ("robot_007", "batch-B", 2), ("robot_007", "batch-C", 7)]
    path_incomplete = _roster(tmp_path / "incomplete" / "roster.json",
                              lst_keys, b_complete=False)
    path_bundle_a = _build_bundle(tmp_path / "a")
    path_facts_a = _build_facts(tmp_path / "a")
    js_report = aggregate_feedback(
        _inputs(path_bundle_a, path_facts_a),
        window_start=k_window_start, window_end=k_window_end,
        expected_roster=path_incomplete)
    assert js_report["coverage"]["operational_window_complete"] is False

    path_complete = _roster(tmp_path / "complete" / "roster.json",
                            lst_keys, b_complete=True)
    path_bundle_b = _build_bundle(tmp_path / "b")
    path_facts_b = _build_facts(tmp_path / "b")
    js_report = aggregate_feedback(
        _inputs(path_bundle_b, path_facts_b),
        window_start=k_window_start, window_end=k_window_end,
        expected_roster=path_complete)
    assert js_report["coverage"]["scope"] == "independent_roster_complete"
    assert js_report["coverage"]["operational_window_complete"] is True


def test_shared_parser_and_cli_handler(tmp_path, capsys):
    if not k_hdf5.is_file():
        pytest.skip(f"缺少真实输入 {k_hdf5}")
    path_bundle = _build_bundle(tmp_path)
    path_facts = _build_facts(tmp_path)
    parser = argparse.ArgumentParser()
    add_aggregate_arguments(parser)
    args = parser.parse_args([
        "--bundle", str(path_bundle), "--facts", str(path_facts),
        "--window-start", k_window_start, "--window-end", k_window_end,
        "--json"])
    assert args.bundle == [str(path_bundle)]
    assert args.facts == [str(path_facts)]
    assert args.window_start == k_window_start

    assert cmd_feedback_aggregate(args) == 0
    js_report = json.loads(capsys.readouterr().out)
    assert js_report["kind"] == "online_feedback_evidence_report"
    assert js_report["totals"]["attempts_total"] == 6

    # --output 不覆盖已有文件。
    path_output = tmp_path / "report.json"
    args_output = parser.parse_args([
        "--bundle", str(path_bundle), "--facts", str(path_facts),
        "--window-start", k_window_start, "--window-end", k_window_end,
        "--output", str(path_output)])
    assert cmd_feedback_aggregate(args_output) == 0
    assert json.loads(path_output.read_text("utf-8"))["totals"]["attempts_total"] == 6
    with pytest.raises(FeedbackAggregateError):
        cmd_feedback_aggregate(args_output)
