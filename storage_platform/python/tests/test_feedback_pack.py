"""线上反馈离线打包（sp_admin.feedback_pack）纯文件测试。

覆盖 docs/online-episode-feedback-design.md §2/§4：

- 仅从显式 facts + entries 选定文件生成 v1 批次，源目录只读；
- delivery_mode 按 recording_status/outcome/events 派生，保留显式 pending_full；
- full 必须有元数据+raw，logs_only 必须有日志，summary_only/pending_full 不带 raw；
- 元数据身份/结果/模型绑定不一致、条目与摘要集合不一致、事实缺失/非法/重复均拒绝；
- 路径穿越、符号链接、路径角色冲突拒绝；失败不发布输出目录、不留临时目录；
- 生成后用同一 feedback_bundle.verify_bundle 严格核验，checksums 可回算。
"""

from __future__ import annotations

import hashlib
import json
from pathlib import Path

import pytest

from sp_admin import cli, feedback_bundle, feedback_pack
from sp_admin.feedback_pack import pack_feedback


def _sha(by_data: bytes) -> str:
    return hashlib.sha256(by_data).hexdigest()


def _ids(str_episode_id: str):
    str_robot, str_batch, str_attempt = str_episode_id.split("/")
    return str_robot, str_batch, int(str_attempt.rsplit("-", 1)[1])


def _row(str_episode_id: str, **overrides) -> dict:
    str_robot, str_batch, n_attempt = _ids(str_episode_id)
    js_row = {
        "episode_id": str_episode_id,
        "robot_id": str_robot,
        "collection_batch_id": str_batch,
        "attempt_index": n_attempt,
        "started_at": "2026-10-14T08:00:00Z",
        "ended_at": "2026-10-14T08:01:00Z",
        "model_version": "robotic-policy-v2.3.0",
        "task": "将杯子放到指定托盘",
        "scene": "tabletop_pick_place",
        "recording_status": "saved",
        "outcome": "failure",
        "outcome_source": "operator",
        "marked_by": "operator_001",
        "marked_at": "2026-10-14T08:02:00Z",
        "events": [{"type": "emergency_stop", "at": "2026-10-14T08:00:55Z",
                    "source": "runtime_log"}],
        "priority": "urgent",
        "retention_expires_at": "2027-01-12T08:01:00Z",
    }
    js_row.update(overrides)
    return js_row


def _success_row(str_episode_id: str, **overrides) -> dict:
    js_row = _row(str_episode_id, outcome="success", events=[], priority="normal")
    js_row.update(overrides)
    return js_row


def _logs_only_row(str_episode_id: str, **overrides) -> dict:
    js_row = _row(
        str_episode_id, recording_status="not_saved", outcome="ambiguous",
        outcome_source=None, marked_by=None, marked_at=None,
        events=[{"type": "recorder_error", "at": "2026-10-14T08:20:30Z",
                 "source": "runtime_log"}])
    js_row.update(overrides)
    return js_row


def _metadata(js_row: dict) -> dict:
    js_metadata = dict(js_row)
    js_metadata.pop("delivery_mode", None)
    js_metadata.setdefault("schema_version", 1)
    return js_metadata


def _verified_binding() -> dict:
    return {
        "identity_status": "verified",
        "release_id": "release-20261013-001",
        "release_sha256": "a" * 64,
        "deployment_id": "deployment-001",
        "service_run_id": "service-run-001",
        "runtime_id": "runtime-001",
        "runtime_manifest_sha256": "b" * 64,
        "bound_at": "2026-10-14T07:59:00Z",
        "identity_source": "bound_runtime_session",
    }


def _json_bytes(js_value) -> bytes:
    return (json.dumps(js_value, ensure_ascii=False, sort_keys=True)
            + "\n").encode("utf-8")


def _write_source(path_source: Path, lst_rows, dict_files=None,
                  opt_raw_lines=None) -> None:
    path_source.mkdir(parents=True, exist_ok=True)
    if opt_raw_lines is not None:
        str_text = "\n".join(opt_raw_lines) + "\n"
    else:
        str_text = "\n".join(
            js_row if isinstance(js_row, str)
            else json.dumps(js_row, ensure_ascii=False, sort_keys=True)
            for js_row in lst_rows) + "\n"
    (path_source / feedback_bundle.k_summaries_name).write_text(
        str_text, encoding="utf-8")
    for str_rel, by_data in (dict_files or {}).items():
        path_file = path_source / str_rel
        path_file.parent.mkdir(parents=True, exist_ok=True)
        path_file.write_bytes(by_data if isinstance(by_data, bytes)
                              else _json_bytes(by_data))


def _write_entries(path_entries: Path, lst_entries) -> None:
    path_entries.write_text(
        json.dumps({"schema_version": 1, "episodes": lst_entries},
                   ensure_ascii=False, sort_keys=True),
        encoding="utf-8")


def _entry(str_episode_id: str, opt_metadata=None, opt_raw=None,
           opt_logs=None, opt_pending=None) -> dict:
    js_entry = {"episode_id": str_episode_id}
    if opt_metadata is not None:
        js_entry["metadata_path"] = opt_metadata
    if opt_raw is not None:
        js_entry["raw_path"] = opt_raw
    if opt_logs is not None:
        js_entry["log_paths"] = list(opt_logs)
    if opt_pending is not None:
        js_entry["pending_full"] = opt_pending
    return js_entry


def _pack(tmp_path: Path, lst_rows, lst_entries, dict_files=None,
          opt_raw_lines=None, str_output_name="online_feedback_transfer-20261014-001"):
    path_source = tmp_path / "source"
    path_entries = tmp_path / "entries.json"
    path_output = tmp_path / str_output_name
    _write_source(path_source, lst_rows, dict_files, opt_raw_lines)
    _write_entries(path_entries, lst_entries)
    js_report = pack_feedback(path_source, path_entries,
                              "transfer-20261014-001",
                              "2026-10-14T09:00:00Z", path_output)
    return js_report, path_output, path_source, path_entries


def _assert_not_published(js_report: dict, path_output: Path) -> None:
    assert js_report["valid"] is False
    assert js_report["issues"], js_report
    assert not path_output.exists()
    v_temps = [path for path in path_output.parent.iterdir()
               if path.name.startswith("." + path_output.name + ".tmp.")]
    assert v_temps == []


def _issue_codes(js_report: dict) -> set:
    return {js_item["code"] for js_item in js_report["issues"]}


# ---------------------------------------------------------------------------
# 正常批次、交付方式派生与 checksum 回算
# ---------------------------------------------------------------------------

def test_pack_full_summary_logs_roundtrip_and_source_readonly(tmp_path):
    str_full = "robot_007/batch-20261014-001/attempt-000003"
    str_summary = "robot_007/batch-20261014-001/attempt-000004"
    str_logs = "robot_007/batch-20261014-001/attempt-000005"
    lst_rows = [_row(str_full), _success_row(str_summary), _logs_only_row(str_logs)]
    by_raw = b"\x89HDF5-opaque-" + bytes(range(64))
    by_log = b"log-bytes\x00\x01"
    dict_files = {
        "metadata/attempt-000003.json": _metadata(lst_rows[0]),
        "raw/episode_3.hdf5": by_raw,
        "logs/events.jsonl.gz": by_log,
    }
    lst_entries = [
        _entry(str_full, "metadata/attempt-000003.json", "raw/episode_3.hdf5",
               ["logs/events.jsonl.gz"]),
        _entry(str_summary),
        _entry(str_logs, opt_logs=["logs/events.jsonl.gz"]),
    ]
    path_source = tmp_path / "source"
    _write_source(path_source, lst_rows, dict_files)
    dict_source_before = {
        str_rel: _sha((path_source / str_rel).read_bytes())
        for str_rel in [feedback_bundle.k_summaries_name, *dict_files]
    }

    js_report, path_output, _, _ = _pack(
        tmp_path, lst_rows, lst_entries, dict_files)

    assert js_report["valid"] is True, js_report
    assert js_report["manifest_sha256"] == _sha(
        (path_output / "manifest.json").read_bytes())
    assert path_output.is_dir()

    js_manifest = json.loads((path_output / "manifest.json").read_text("utf-8"))
    map_modes = {js_entry["episode_id"]: js_entry["delivery_mode"]
                 for js_entry in js_manifest["episodes"]}
    assert map_modes == {
        str_full: "full",
        str_summary: "summary_only",
        str_logs: "logs_only",
    }

    dict_verify = feedback_bundle.verify_bundle(path_output)
    assert dict_verify["batch_issues"] == []
    assert {js_episode["episode_id"]: js_episode["status"]
            for js_episode in dict_verify["episodes"]} == {
        str_full: "ready", str_summary: "ready", str_logs: "ready"}

    # 摘要只补 delivery_mode，其余 producer 字段逐项保留。
    lst_output_rows = [
        json.loads(str_line)
        for str_line in (path_output / feedback_bundle.k_summaries_name)
        .read_text("utf-8").splitlines() if str_line]
    map_source_rows = {js_row["episode_id"]: js_row for js_row in lst_rows}
    for js_row in lst_output_rows:
        str_mode = js_row.pop("delivery_mode")
        assert str_mode == map_modes[js_row["episode_id"]]
        assert js_row == map_source_rows[js_row["episode_id"]]

    # 原始字节/日志逐字节保留。
    assert (path_output / "raw/episode_3.hdf5").read_bytes() == by_raw
    assert (path_output / "logs/events.jsonl.gz").read_bytes() == by_log

    # manifest files 逐项回算，checksums 覆盖 manifest + 全部文件。
    for js_entry in js_manifest["files"]:
        by_data = (path_output / js_entry["path"]).read_bytes()
        assert len(by_data) == js_entry["size_bytes"]
        assert _sha(by_data) == js_entry["sha256"]
    map_checks = {}
    for str_line in (path_output / "checksums.sha256").read_text("utf-8").splitlines():
        if not str_line:
            continue
        str_sha, str_rel = str_line.split("  ", 1)
        map_checks[str_rel] = str_sha
    assert set(map_checks) == {"manifest.json"} | {
        js_entry["path"] for js_entry in js_manifest["files"]}
    assert map_checks["manifest.json"] == _sha(
        (path_output / "manifest.json").read_bytes())

    # 输出目录不混入未声明文件。
    set_actual = {
        path.relative_to(path_output).as_posix()
        for path in path_output.rglob("*") if path.is_file()}
    assert set_actual == {"manifest.json", "checksums.sha256"} | {
        js_entry["path"] for js_entry in js_manifest["files"]}

    # 源目录未被写入或重写。
    dict_source_after = {
        str_rel: _sha((path_source / str_rel).read_bytes())
        for str_rel in [feedback_bundle.k_summaries_name, *dict_files]
    }
    assert dict_source_after == dict_source_before


def test_pack_preserves_supplied_verified_binding(tmp_path):
    str_episode = "robot_007/batch-20261014-001/attempt-000003"
    js_row = _row(str_episode, deployment_ref=_verified_binding(),
                  model_sha256="c" * 64,
                  model_digest_scope="deployment_model_file_inventory")
    by_metadata = _json_bytes(_metadata(js_row))
    dict_files = {
        "metadata/attempt-000003.json": by_metadata,
        "raw/episode_3.hdf5": b"raw",
    }
    js_report, path_output, _, _ = _pack(
        tmp_path, [js_row],
        [_entry(str_episode, "metadata/attempt-000003.json", "raw/episode_3.hdf5")],
        dict_files)
    assert js_report["valid"] is True, js_report

    js_summary = json.loads(
        (path_output / feedback_bundle.k_summaries_name).read_text("utf-8")
        .splitlines()[0])
    assert js_summary["deployment_ref"] == _verified_binding()
    assert js_summary["model_sha256"] == "c" * 64
    assert js_summary["model_digest_scope"] == "deployment_model_file_inventory"
    assert (path_output / "metadata/attempt-000003.json").read_bytes() == by_metadata

    dict_verify = feedback_bundle.verify_bundle(path_output)
    assert dict_verify["episodes"][0]["deployment_identity"][
        "identity_status"] == "verified"


def test_pack_checksum_detects_tampered_raw(tmp_path):
    str_full = "robot_007/batch-20261014-001/attempt-000003"
    js_row = _row(str_full)
    dict_files = {
        "metadata/attempt-000003.json": _metadata(js_row),
        "raw/episode_3.hdf5": b"raw-bytes",
    }
    js_report, path_output, _, _ = _pack(
        tmp_path, [js_row],
        [_entry(str_full, "metadata/attempt-000003.json", "raw/episode_3.hdf5")],
        dict_files)
    assert js_report["valid"] is True, js_report

    path_raw = path_output / "raw/episode_3.hdf5"
    path_raw.write_bytes(path_raw.read_bytes() + b"x")
    dict_verify = feedback_bundle.verify_bundle(path_output)
    js_episode = dict_verify["episodes"][0]
    assert js_episode["status"] == "checksum_failed"
    assert any(js_item["status"] == "checksum_failed"
               for js_item in js_episode["issues"])


# ---------------------------------------------------------------------------
# §2 分类拒绝
# ---------------------------------------------------------------------------

def test_pack_rejects_success_with_full_evidence(tmp_path):
    str_episode = "robot_007/batch-20261014-001/attempt-000003"
    js_row = _success_row(str_episode)
    dict_files = {
        "metadata/attempt-000003.json": _metadata(js_row),
        "raw/episode_3.hdf5": b"raw",
    }
    js_report, path_output, _, _ = _pack(
        tmp_path, [js_row],
        [_entry(str_episode, "metadata/attempt-000003.json", "raw/episode_3.hdf5")],
        dict_files)
    _assert_not_published(js_report, path_output)
    assert "CLASSIFICATION_CONFLICT" in _issue_codes(js_report)


def test_pack_rejects_failure_missing_raw(tmp_path):
    str_episode = "robot_007/batch-20261014-001/attempt-000003"
    js_row = _row(str_episode)
    dict_files = {"metadata/attempt-000003.json": _metadata(js_row)}
    js_report, path_output, _, _ = _pack(
        tmp_path, [js_row],
        [_entry(str_episode, "metadata/attempt-000003.json")], dict_files)
    _assert_not_published(js_report, path_output)
    assert "INVALID_REFERENCE" in _issue_codes(js_report)


def test_pack_rejects_not_saved_with_raw(tmp_path):
    str_episode = "robot_007/batch-20261014-001/attempt-000005"
    js_row = _logs_only_row(str_episode)
    dict_files = {"raw/episode_5.hdf5": b"raw", "logs/e.jsonl": b"log"}
    js_report, path_output, _, _ = _pack(
        tmp_path, [js_row],
        [_entry(str_episode, opt_raw="raw/episode_5.hdf5",
                opt_logs=["logs/e.jsonl"])], dict_files)
    _assert_not_published(js_report, path_output)
    assert "CLASSIFICATION_CONFLICT" in _issue_codes(js_report)


def test_pack_rejects_not_saved_without_log(tmp_path):
    str_episode = "robot_007/batch-20261014-001/attempt-000005"
    js_row = _logs_only_row(str_episode)
    js_report, path_output, _, _ = _pack(
        tmp_path, [js_row], [_entry(str_episode)])
    _assert_not_published(js_report, path_output)
    assert "FILE_MISSING" in _issue_codes(js_report)


# ---------------------------------------------------------------------------
# 显式 pending_full
# ---------------------------------------------------------------------------

@pytest.mark.parametrize("opt_row_mode,opt_entry_pending", [
    (None, True),
    ("pending_full", None),
    ("pending_full", True),
])
def test_pack_preserves_explicit_pending_full(tmp_path, opt_row_mode,
                                              opt_entry_pending):
    str_episode = "robot_007/batch-20261014-001/attempt-000003"
    js_row = _row(str_episode)
    if opt_row_mode is not None:
        js_row["delivery_mode"] = opt_row_mode
    dict_files = {"metadata/attempt-000003.json": _metadata(js_row)}
    js_report, path_output, _, _ = _pack(
        tmp_path, [js_row],
        [_entry(str_episode, "metadata/attempt-000003.json",
                opt_pending=opt_entry_pending)], dict_files)
    assert js_report["valid"] is True, js_report

    js_manifest = json.loads((path_output / "manifest.json").read_text("utf-8"))
    js_manifest_entry = js_manifest["episodes"][0]
    assert js_manifest_entry["delivery_mode"] == "pending_full"
    assert js_manifest_entry["raw_path"] is None
    js_summary = json.loads(
        (path_output / feedback_bundle.k_summaries_name).read_text("utf-8")
        .splitlines()[0])
    assert js_summary["delivery_mode"] == "pending_full"
    dict_verify = feedback_bundle.verify_bundle(path_output)
    assert dict_verify["episodes"][0]["status"] == "pending_full"
    assert dict_verify["batch_issues"] == []


def test_pack_rejects_pending_full_for_success(tmp_path):
    str_episode = "robot_007/batch-20261014-001/attempt-000003"
    js_row = _success_row(str_episode)
    js_report, path_output, _, _ = _pack(
        tmp_path, [js_row], [_entry(str_episode, opt_pending=True)])
    _assert_not_published(js_report, path_output)
    assert "CLASSIFICATION_CONFLICT" in _issue_codes(js_report)


def test_pack_rejects_pending_full_with_raw(tmp_path):
    str_episode = "robot_007/batch-20261014-001/attempt-000003"
    js_row = _row(str_episode)
    dict_files = {
        "metadata/attempt-000003.json": _metadata(js_row),
        "raw/episode_3.hdf5": b"raw",
    }
    js_report, path_output, _, _ = _pack(
        tmp_path, [js_row],
        [_entry(str_episode, "metadata/attempt-000003.json",
                "raw/episode_3.hdf5", opt_pending=True)], dict_files)
    _assert_not_published(js_report, path_output)
    assert "CLASSIFICATION_CONFLICT" in _issue_codes(js_report)


# ---------------------------------------------------------------------------
# 元数据绑定与条目/摘要身份
# ---------------------------------------------------------------------------

@pytest.mark.parametrize("fn_metadata", [
    lambda js_row: _metadata(_row("robot_999/batch-20261014-999/attempt-000009")),
    lambda js_row: _metadata({**_row(js_row["episode_id"]), "outcome": "success",
                              "events": []}),
])
def test_pack_rejects_metadata_identity_or_outcome_mismatch(tmp_path, fn_metadata):
    str_episode = "robot_007/batch-20261014-001/attempt-000003"
    js_row = _row(str_episode)
    dict_files = {
        "metadata/attempt-000003.json": fn_metadata(js_row),
        "raw/episode_3.hdf5": b"raw",
    }
    js_report, path_output, _, _ = _pack(
        tmp_path, [js_row],
        [_entry(str_episode, "metadata/attempt-000003.json", "raw/episode_3.hdf5")],
        dict_files)
    _assert_not_published(js_report, path_output)
    assert "INVALID_METADATA" in _issue_codes(js_report)


def test_pack_rejects_missing_or_extra_entry(tmp_path):
    str_a = "robot_007/batch-20261014-001/attempt-000003"
    str_b = "robot_007/batch-20261014-001/attempt-000004"
    js_row_a = _row(str_a)
    js_row_b = _row(str_b)

    js_report, path_output, _, _ = _pack(
        tmp_path / "missing", [js_row_a, js_row_b], [_entry(str_a)])
    _assert_not_published(js_report, path_output)
    assert "INVALID_REFERENCE" in _issue_codes(js_report)

    js_report, path_output, _, _ = _pack(
        tmp_path / "extra", [js_row_a], [_entry(str_a), _entry(str_b)])
    _assert_not_published(js_report, path_output)
    assert "INVALID_REFERENCE" in _issue_codes(js_report)


def test_pack_rejects_duplicate_entry(tmp_path):
    str_episode = "robot_007/batch-20261014-001/attempt-000003"
    js_row = _row(str_episode)
    js_report, path_output, _, _ = _pack(
        tmp_path, [js_row], [_entry(str_episode), _entry(str_episode)])
    _assert_not_published(js_report, path_output)
    assert "INVALID_ENTRIES" in _issue_codes(js_report)


# ---------------------------------------------------------------------------
# 事实缺失/非法/重复/歧义
# ---------------------------------------------------------------------------

@pytest.mark.parametrize("dict_overrides", [
    {"recording_status": "unknown"},
    {"started_at": None},
    {"events": "none"},
    {"outcome": "success", "outcome_source": None,
     "marked_by": None, "marked_at": None},
])
def test_pack_rejects_invalid_facts_fields(tmp_path, dict_overrides):
    str_episode = "robot_007/batch-20261014-001/attempt-000003"
    js_row = _row(str_episode, **dict_overrides)
    js_report, path_output, _, _ = _pack(
        tmp_path, [js_row], [_entry(str_episode)])
    _assert_not_published(js_report, path_output)
    assert "INVALID_FACTS" in _issue_codes(js_report)


def test_pack_rejects_malformed_facts_jsonl(tmp_path):
    str_episode = "robot_007/batch-20261014-001/attempt-000003"
    js_report, path_output, _, _ = _pack(
        tmp_path, [], [_entry(str_episode)], opt_raw_lines=["{not-json"])
    _assert_not_published(js_report, path_output)
    assert "INVALID_FACTS" in _issue_codes(js_report)


def test_pack_rejects_duplicate_facts_episode_id(tmp_path):
    str_episode = "robot_007/batch-20261014-001/attempt-000003"
    js_row = _row(str_episode)
    js_report, path_output, _, _ = _pack(
        tmp_path, [js_row, js_row], [_entry(str_episode)])
    _assert_not_published(js_report, path_output)
    assert "INVALID_FACTS" in _issue_codes(js_report)


# ---------------------------------------------------------------------------
# 路径安全、角色冲突与失败清理
# ---------------------------------------------------------------------------

@pytest.mark.parametrize("js_entry", [
    {"metadata_path": "../escape.json"},
    {"raw_path": "/abs/raw.h5"},
    {"raw_path": "raw/not-hdf5.bin"},
    {"metadata_path": "raw/meta.json"},
    {"log_paths": ["raw/log.jsonl"]},
    {"metadata_path": "episode_summaries.jsonl"},
])
def test_pack_rejects_unsafe_or_nonconventional_paths(tmp_path, js_entry):
    str_episode = "robot_007/batch-20261014-001/attempt-000003"
    js_row = _row(str_episode)
    js_report, path_output, _, _ = _pack(
        tmp_path, [js_row], [{"episode_id": str_episode, **js_entry}])
    _assert_not_published(js_report, path_output)
    assert "INVALID_ENTRIES" in _issue_codes(js_report)


def test_pack_rejects_symlink_source_file(tmp_path):
    str_episode = "robot_007/batch-20261014-001/attempt-000003"
    js_row = _row(str_episode)
    path_source = tmp_path / "source"
    _write_source(path_source, [js_row], {
        "metadata/attempt-000003.json": _metadata(js_row),
        "raw/real.hdf5": b"raw",
    })
    (path_source / "raw/link.hdf5").symlink_to(path_source / "raw/real.hdf5")
    path_entries = tmp_path / "entries.json"
    path_output = tmp_path / "out"
    _write_entries(path_entries, [
        _entry(str_episode, "metadata/attempt-000003.json", "raw/link.hdf5")])
    js_report = pack_feedback(path_source, path_entries, "transfer-20261014-001",
                              "2026-10-14T09:00:00Z", path_output)
    _assert_not_published(js_report, path_output)
    assert "PATH_UNSAFE" in _issue_codes(js_report)


def test_pack_rejects_path_role_conflict(tmp_path):
    str_full = "robot_007/batch-20261014-001/attempt-000003"
    str_logs = "robot_007/batch-20261014-001/attempt-000005"
    js_full = _row(str_full)
    js_logs = _logs_only_row(str_logs)
    dict_files = {
        "metadata/logs/shared.json": _metadata(js_full),
        "raw/episode_3.hdf5": b"raw",
    }
    lst_entries = [
        _entry(str_full, "metadata/logs/shared.json", "raw/episode_3.hdf5"),
        _entry(str_logs, opt_logs=["metadata/logs/shared.json"]),
    ]
    js_report, path_output, _, _ = _pack(
        tmp_path, [js_full, js_logs], lst_entries, dict_files)
    _assert_not_published(js_report, path_output)
    assert "PATH_CONFLICT" in _issue_codes(js_report)


def test_pack_failed_staging_does_not_publish_or_leave_temp(tmp_path):
    str_episode = "robot_007/batch-20261014-001/attempt-000003"
    js_row = _row(str_episode)
    dict_files = {"metadata/attempt-000003.json": _metadata(js_row)}
    js_report, path_output, _, _ = _pack(
        tmp_path, [js_row],
        [_entry(str_episode, "metadata/attempt-000003.json",
                "raw/missing.hdf5")], dict_files)
    _assert_not_published(js_report, path_output)
    assert "FILE_MISSING" in _issue_codes(js_report)


def test_pack_commit_race_preserves_concurrent_empty_output(tmp_path, monkeypatch):
    """目标目录在提交瞬间出现时不得被替换；保留它并清理已暂存输出。"""

    str_episode = "robot_007/batch-20261014-001/attempt-000003"
    js_row = _row(str_episode)
    path_source = tmp_path / "source"
    path_entries = tmp_path / "entries.json"
    path_output = tmp_path / "out"
    _write_source(path_source, [js_row], {
        "metadata/attempt-000003.json": _metadata(js_row),
        "raw/episode_3.hdf5": b"raw",
    })
    _write_entries(path_entries, [
        _entry(str_episode, "metadata/attempt-000003.json", "raw/episode_3.hdf5")])

    fn_real_commit = feedback_pack._commit_output_no_replace
    dict_state = {"created": False}

    def _create_then_commit(path_tmp, path_output_arg):
        # 模拟另一个进程在核验之后、提交之前创建了同名空目录。
        path_output_arg.mkdir()
        dict_state["created"] = True
        return fn_real_commit(path_tmp, path_output_arg)

    monkeypatch.setattr(feedback_pack, "_commit_output_no_replace",
                        _create_then_commit)
    js_report = pack_feedback(path_source, path_entries, "transfer-20261014-001",
                              "2026-10-14T09:00:00Z", path_output)

    assert dict_state["created"] is True
    assert js_report["valid"] is False
    assert "OUTPUT_EXISTS" in _issue_codes(js_report)
    assert js_report["output"] is None
    # 并发创建的空目录原样保留（旧 os.rename 会把它替换成暂存批次）。
    assert path_output.is_dir()
    assert list(path_output.iterdir()) == []
    v_temps = [path for path in path_output.parent.iterdir()
               if path.name.startswith("." + path_output.name + ".tmp.")]
    assert v_temps == []


# ---------------------------------------------------------------------------
# CLI 注册与退出码
# ---------------------------------------------------------------------------

def test_cli_pack_registration_and_exit_codes(tmp_path, capsys):
    str_episode = "robot_007/batch-20261014-001/attempt-000003"
    js_row = _row(str_episode)
    path_source = tmp_path / "source"
    path_entries = tmp_path / "entries.json"
    path_output = tmp_path / "out"
    _write_source(path_source, [js_row], {
        "metadata/attempt-000003.json": _metadata(js_row),
        "raw/episode_3.hdf5": b"raw",
    })
    _write_entries(path_entries, [
        _entry(str_episode, "metadata/attempt-000003.json", "raw/episode_3.hdf5")])

    v_argv = ["feedback", "pack", "--source", str(path_source),
              "--entries", str(path_entries),
              "--transfer-id", "transfer-20261014-001",
              "--created-at", "2026-10-14T09:00:00Z",
              "--output", str(path_output), "--json"]
    args = cli.build_parser().parse_args(v_argv)
    assert args.fn == "cmd_feedback_pack"
    assert cli.resolve_handler(args.fn) is feedback_pack.cmd_feedback_pack

    assert cli.main(v_argv) == 0
    capsys.readouterr()
    assert path_output.is_dir()
    assert feedback_bundle.verify_bundle(path_output)["episodes"][0]["status"] == "ready"

    # 输出已存在是材料条件（退出码 1），不是命令行错误（2）。
    assert cli.main(v_argv) == 1
    capsys.readouterr()
