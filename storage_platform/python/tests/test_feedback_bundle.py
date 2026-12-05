"""线上反馈摆渡批次只读校验（sp_admin.feedback_bundle）纯文件测试。

覆盖 docs/online-episode-feedback-design.md §3–§5：

- 根不可信（缺清单/校验和、校验和覆盖或摘要不符、清单重复身份、路径穿越、
  符号链接、未声明 raw）一律抛 ``FeedbackBundleError``（``ValueError``）；
- 逐项结论 ``ready / pending_full / missing / checksum_failed / conflict``，
  单个条目的缺失/摘要不符不连坐无关条目，共享摘要/日志问题只影响依赖条目；
- full 必须有元数据+raw+摘要，logs_only 必须有可校验日志，pending_full 不带 raw；
- 摘要/元数据稳定身份与实际会话绑定严格比较，missing 显式记录，verified 缺字段
  记为 conflict 而不降级；
- 原始 HDF5 按不透明普通文件核对，不依赖 HDF5 库；
- 校验只读，不写批次目录。
"""

from __future__ import annotations

import hashlib
import json
from pathlib import Path

import pytest

from sp_admin import feedback_bundle
from sp_admin.feedback_bundle import FeedbackBundleError, verify_bundle


def _sha(by_data: bytes) -> str:
    return hashlib.sha256(by_data).hexdigest()


def _ids(str_episode_id: str):
    str_robot, str_batch, str_attempt = str_episode_id.split("/")
    return str_robot, str_batch, int(str_attempt.split("-")[1])


def _summary_row(str_episode_id: str, **overrides) -> dict:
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
        "delivery_mode": "full",
        "deployment_ref": {
            "identity_status": "missing",
            "missing_reason": "legacy_record_without_runtime_session",
        },
    }
    js_row.update(overrides)
    return js_row


def _summary_only_row(str_episode_id: str, **overrides) -> dict:
    js_row = _summary_row(str_episode_id, delivery_mode="summary_only",
                          outcome="success", events=[])
    js_row.update(overrides)
    return js_row


def _metadata_row(str_episode_id: str, **overrides) -> dict:
    js_row = _summary_row(str_episode_id, **overrides)
    js_row.pop("delivery_mode", None)
    js_row.setdefault("schema_version", 1)
    return js_row


def _verified_binding(str_episode_id: str) -> dict:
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


def _verified_identity_kwargs() -> dict:
    return {
        "deployment_ref": _verified_binding(""),
        "model_sha256": "c" * 64,
        "model_digest_scope": "deployment_model_file_inventory",
    }


def _episode(str_episode_id: str, str_mode: str, opt_metadata: str = None,
             opt_raw: str = None, **overrides) -> dict:
    js_entry = {
        "episode_id": str_episode_id,
        "delivery_mode": str_mode,
        "metadata_path": opt_metadata,
        "raw_path": opt_raw,
        "priority": "urgent",
    }
    js_entry.update(overrides)
    return js_entry


def _write_bundle(path_root: Path, lst_episodes: list, lst_summary_rows: list,
                  dict_metadata: dict | None = None, dict_raw: dict | None = None,
                  dict_logs: dict | None = None, dict_extra: dict | None = None,
                  js_manifest_patch: dict | None = None,
                  fn_patch_files=None, opt_checksums_text: str | None = None,
                  b_declare_summary: bool = True,
                  opt_delete=(), dict_corrupt: dict | None = None) -> dict:
    """按 §4.1 目录写一个批次，并返回写出的 manifest 对象。"""

    path_root.mkdir(parents=True, exist_ok=True)
    dict_payload: dict[str, bytes] = {}
    if b_declare_summary:
        lst_lines = []
        for js_row in lst_summary_rows:
            if isinstance(js_row, str):
                lst_lines.append(js_row)
            else:
                lst_lines.append(json.dumps(js_row, ensure_ascii=False,
                                            sort_keys=True))
        dict_payload["episode_summaries.jsonl"] = ("\n".join(lst_lines) + "\n").encode()
    for str_rel, js_row in (dict_metadata or {}).items():
        dict_payload[str_rel] = (json.dumps(js_row, ensure_ascii=False, indent=2,
                                            sort_keys=True) + "\n").encode()
    for str_rel, by_data in (dict_raw or {}).items():
        dict_payload[str_rel] = by_data
    for str_rel, by_data in (dict_logs or {}).items():
        dict_payload[str_rel] = by_data
    for str_rel, by_data in (dict_extra or {}).items():
        dict_payload[str_rel] = by_data

    for str_rel, by_data in dict_payload.items():
        path_file = path_root / str_rel
        path_file.parent.mkdir(parents=True, exist_ok=True)
        path_file.write_bytes(by_data)

    lst_files = [{"path": str_rel, "size_bytes": len(by_data), "sha256": _sha(by_data)}
                 for str_rel, by_data in dict_payload.items()]
    if fn_patch_files is not None:
        lst_files = fn_patch_files(lst_files)
    js_manifest = {
        "schema_version": 1,
        "transfer_id": "transfer-20261014-001",
        "created_at": "2026-10-14T09:00:00Z",
        "episodes": lst_episodes,
        "files": lst_files,
    }
    js_manifest.update(js_manifest_patch or {})
    by_manifest = (json.dumps(js_manifest, ensure_ascii=False, indent=2,
                              sort_keys=True) + "\n").encode()
    (path_root / "manifest.json").write_bytes(by_manifest)
    if opt_checksums_text is None:
        lst_checksums = [f"{_sha(by_manifest)}  manifest.json"]
        for js_entry in js_manifest["files"]:
            str_rel = js_entry["path"]
            lst_checksums.append(f"{js_entry['sha256']}  {str_rel}")
        opt_checksums_text = "\n".join(lst_checksums) + "\n"
    (path_root / "checksums.sha256").write_text(opt_checksums_text, encoding="utf-8")
    for str_rel in opt_delete:
        (path_root / str_rel).unlink()
    for str_rel, by_data in (dict_corrupt or {}).items():
        (path_root / str_rel).write_bytes(by_data)
    return js_manifest


def _full_episode(str_episode_id: str = "robot_007/batch-20261014-001/attempt-000003",
                  **overrides):
    return _episode(str_episode_id, "full", "metadata/attempt-000003.json",
                    "raw/episode_3.hdf5", **overrides)


def _full_bundle(path_root: Path, **kwargs):
    str_episode_id = "robot_007/batch-20261014-001/attempt-000003"
    return _write_bundle(
        path_root,
        [_full_episode(str_episode_id)],
        [_summary_row(str_episode_id)],
        dict_metadata={"metadata/attempt-000003.json":
                       _metadata_row(str_episode_id)},
        dict_raw={"raw/episode_3.hdf5": b"\x89HDF5-opaque-" + b"x" * 32},
        dict_logs={"logs/events.jsonl.gz": b"log-bytes"},
        **kwargs)


# ---------------------------------------------------------------------------
# 正常批次与返回契约
# ---------------------------------------------------------------------------

def test_full_batch_ready_and_contract(tmp_path):
    path_root = tmp_path / "online_feedback_transfer-20261014-001"
    js_manifest = _full_bundle(path_root)
    js_summary = _summary_row("robot_007/batch-20261014-001/attempt-000003")

    dict_receipt = verify_bundle(path_root)

    assert dict_receipt["transfer_id"] == "transfer-20261014-001"
    assert dict_receipt["created_at"] == "2026-10-14T09:00:00Z"
    assert dict_receipt["manifest_sha256"] == _sha(
        (path_root / "manifest.json").read_bytes())
    assert set(dict_receipt["files"]) == {
        "episode_summaries.jsonl", "metadata/attempt-000003.json",
        "raw/episode_3.hdf5", "logs/events.jsonl.gz",
        "manifest.json", "checksums.sha256"}
    for str_rel, dict_file in dict_receipt["files"].items():
        assert dict_file["path_file"] == path_root / str_rel
        assert dict_file["size_bytes"] == (path_root / str_rel).stat().st_size
        assert dict_file["sha256"] == _sha((path_root / str_rel).read_bytes())
        assert dict_file["status"] == "verified"
    assert len(dict_receipt["episodes"]) == 1
    dict_episode = dict_receipt["episodes"][0]
    assert dict_episode["status"] == "ready"
    assert dict_episode["issues"] == []
    assert dict_episode["summary"] == js_summary
    assert dict_episode["summary_fields"]["episode_id"] == \
        "robot_007/batch-20261014-001/attempt-000003"
    assert dict_episode["metadata"]["schema_version"] == 1
    assert dict_episode["raw_path"] == "raw/episode_3.hdf5"
    assert dict_episode["metadata_path"] == "metadata/attempt-000003.json"
    assert dict_episode["outcome"] == "failure"
    # 原始录制器结果不会被当成任务结果，也不会被用于推断。
    assert dict_episode["summary_fields"]["result_raw"] is None
    assert dict_episode["deployment_identity"]["identity_status"] == "missing"
    assert dict_episode["deployment_identity"]["missing_reason"] == \
        "legacy_record_without_runtime_session"
    assert dict_receipt["batch_issues"] == []
    # 清单声明顺序保持，manifest 自身未出现在 files 中（避免循环摘要）。
    assert [js_entry["path"] for js_entry in js_manifest["files"]] == [
        "episode_summaries.jsonl", "metadata/attempt-000003.json",
        "raw/episode_3.hdf5", "logs/events.jsonl.gz"]


def test_summary_only_logs_only_pending_full(tmp_path):
    str_summary = "robot_007/batch-20261014-001/attempt-000004"
    str_logs = "robot_007/batch-20261014-001/attempt-000005"
    str_pending = "robot_007/batch-20261014-001/attempt-000006"
    _write_bundle(
        tmp_path,
        [_episode(str_summary, "summary_only"),
         _episode(str_logs, "logs_only"),
         _episode(str_pending, "pending_full")],
        [_summary_row(str_summary, outcome="success", outcome_source="operator",
                      events=[], delivery_mode="summary_only"),
         _summary_row(str_logs, recording_status="not_saved", outcome="ambiguous",
                      outcome_source=None, marked_by=None, marked_at=None,
                      delivery_mode="logs_only"),
         _summary_row(str_pending, delivery_mode="pending_full")],
        dict_logs={"logs/events.jsonl.gz": b"log-bytes"},
    )

    dict_receipt = verify_bundle(tmp_path)

    map_status = {dict_episode["episode_id"]: dict_episode
                  for dict_episode in dict_receipt["episodes"]}
    assert map_status[str_summary]["status"] == "ready"
    assert map_status[str_logs]["status"] == "ready"
    assert map_status[str_logs]["log_paths"] == ["logs/events.jsonl.gz"]
    assert map_status[str_pending]["status"] == "pending_full"
    assert map_status[str_pending]["raw_path"] is None
    assert dict_receipt["batch_issues"] == []


def test_pending_full_valid_without_raw(tmp_path):
    str_id = "robot_007/batch-20261014-001/attempt-000006"
    _write_bundle(tmp_path, [_episode(str_id, "pending_full")],
                  [_summary_row(str_id, delivery_mode="pending_full")])

    dict_episode = verify_bundle(tmp_path)["episodes"][0]
    assert dict_episode["status"] == "pending_full"
    assert dict_episode["issues"] == []
    assert dict_episode["raw_path"] is None


# ---------------------------------------------------------------------------
# 逐项约束：交付方式 / saved-not_saved / raw
# ---------------------------------------------------------------------------

@pytest.mark.parametrize("str_mode,str_recorded,str_raw,str_expected_reason", [
    ("pending_full", "saved", "raw/episode_3.hdf5", "不得携带原始 HDF5"),
    ("summary_only", "saved", "raw/episode_3.hdf5", "不得携带原始 HDF5"),
    ("logs_only", "not_saved", "raw/episode_3.hdf5", "不得携带原始 HDF5"),
    ("full", "not_saved", "raw/episode_3.hdf5", "只能 logs_only"),
    ("logs_only", "saved", None, "logs_only 表示未正常保存"),
    ("pending_full", "not_saved", None, "只能 logs_only"),
])
def test_mode_constraints_conflict(tmp_path, str_mode, str_recorded, str_raw,
                                   str_expected_reason):
    str_id = "robot_007/batch-20261014-001/attempt-000003"
    _write_bundle(
        tmp_path,
        [_episode(str_id, str_mode,
                  "metadata/attempt-000003.json" if str_mode == "full" else None,
                  str_raw)],
        [_summary_row(str_id, recording_status=str_recorded, delivery_mode=str_mode)],
        dict_metadata={"metadata/attempt-000003.json": _metadata_row(
            str_id, recording_status=str_recorded)},
        dict_raw={"raw/episode_3.hdf5": b"opaque-hdf5"},
        dict_logs={"logs/events.jsonl.gz": b"log-bytes"},
    )

    dict_episode = verify_bundle(tmp_path)["episodes"][0]
    assert dict_episode["status"] == "conflict"
    assert any(str_expected_reason in dict_issue["reason"]
               for dict_issue in dict_episode["issues"])


def test_raw_must_be_h5_extension_and_nonempty(tmp_path):
    str_one = "robot_007/batch-20261014-001/attempt-000003"
    str_two = "robot_007/batch-20261014-001/attempt-000004"
    _write_bundle(
        tmp_path,
        [_episode(str_one, "full", "metadata/attempt-000003.json", "raw/episode_3.bin"),
         _episode(str_two, "full", "metadata/attempt-000004.json", "raw/episode_4.hdf5")],
        [_summary_row(str_one), _summary_row(str_two)],
        dict_metadata={"metadata/attempt-000003.json": _metadata_row(str_one),
                       "metadata/attempt-000004.json": _metadata_row(str_two)},
        dict_raw={"raw/episode_3.bin": b"opaque", "raw/episode_4.hdf5": b""},
    )

    dict_receipt = verify_bundle(tmp_path)
    assert [dict_episode["status"] for dict_episode in dict_receipt["episodes"]] == [
        "conflict", "conflict"]
    for dict_episode in dict_receipt["episodes"]:
        assert any("raw" in dict_issue["path"] or "HDF5" in dict_issue["reason"]
                   or ".h5" in dict_issue["reason"]
                   for dict_issue in dict_episode["issues"])


def test_missing_and_checksum_failed_do_not_block_healthy_entries(tmp_path):
    str_one = "robot_007/batch-20261014-001/attempt-000003"
    str_two = "robot_007/batch-20261014-001/attempt-000004"
    _write_bundle(
        tmp_path,
        [_episode(str_one, "full", "metadata/attempt-000003.json", "raw/episode_3.hdf5"),
         _episode(str_two, "full", "metadata/attempt-000004.json", "raw/episode_4.hdf5")],
        [_summary_row(str_one), _summary_row(str_two)],
        dict_metadata={"metadata/attempt-000003.json": _metadata_row(str_one),
                       "metadata/attempt-000004.json": _metadata_row(str_two)},
        dict_raw={"raw/episode_3.hdf5": b"one-hdf5-bytes",
                  "raw/episode_4.hdf5": b"two-hdf5-bytes"},
        opt_delete=("raw/episode_3.hdf5",),
        dict_corrupt={"raw/episode_4.hdf5": b"tampered-hdf5-bytes"},
    )

    dict_receipt = verify_bundle(tmp_path)
    dict_one, dict_two = dict_receipt["episodes"]
    assert dict_one["status"] == "missing"
    assert dict_one["issues"][0]["status"] == "missing"
    assert dict_one["raw_file"]["status"] == "missing"
    assert dict_two["status"] == "checksum_failed"
    assert dict_two["raw_file"]["status"] == "checksum_failed"
    # 元数据与摘要仍健康，不因邻项 raw 问题被标为不可用。
    assert all(dict_issue["path"].startswith("raw/")
               for dict_issue in dict_one["issues"] + dict_two["issues"])


def test_declared_size_mismatch_is_checksum_failed(tmp_path):
    str_id = "robot_007/batch-20261014-001/attempt-000003"

    def _bump_size(lst_files):
        for js_entry in lst_files:
            if js_entry["path"] == "raw/episode_3.hdf5":
                js_entry["size_bytes"] += 1
        return lst_files

    _write_bundle(
        tmp_path, [_full_episode(str_id)], [_summary_row(str_id)],
        dict_metadata={"metadata/attempt-000003.json": _metadata_row(str_id)},
        dict_raw={"raw/episode_3.hdf5": b"opaque-hdf5"},
        fn_patch_files=_bump_size,
    )

    dict_episode = verify_bundle(tmp_path)["episodes"][0]
    assert dict_episode["status"] == "checksum_failed"
    assert any("字节数不符" in dict_issue["reason"]
               for dict_issue in dict_episode["issues"])


def test_full_requires_metadata_and_summary(tmp_path):
    str_id = "robot_007/batch-20261014-001/attempt-000003"
    _write_bundle(
        tmp_path, [_episode(str_id, "full", None, "raw/episode_3.hdf5")],
        [_summary_row(str_id)],
        dict_raw={"raw/episode_3.hdf5": b"opaque-hdf5"},
    )

    dict_episode = verify_bundle(tmp_path)["episodes"][0]
    assert dict_episode["status"] == "missing"
    assert any("metadata" in dict_issue["path"] for dict_issue in dict_episode["issues"])


def test_logs_only_requires_verified_log(tmp_path):
    str_one = "robot_007/batch-20261014-001/attempt-000005"
    str_two = "robot_007/batch-20261014-001/attempt-000006"
    _write_bundle(
        tmp_path,
        [_episode(str_one, "logs_only", None, None, log_paths=["logs/events.jsonl.gz"]),
         _episode(str_two, "logs_only")],
        [_summary_row(str_one, recording_status="not_saved", delivery_mode="logs_only"),
         _summary_row(str_two, recording_status="not_saved", delivery_mode="logs_only")],
        dict_logs={"logs/events.jsonl.gz": b"log-bytes"},
        opt_delete=("logs/events.jsonl.gz",),
    )

    dict_receipt = verify_bundle(tmp_path)
    for dict_episode in dict_receipt["episodes"]:
        assert dict_episode["status"] == "missing"
        assert dict_episode["log_paths"] == []
        assert any("日志" in dict_issue["reason"] for dict_issue in dict_episode["issues"])


def test_shared_log_checksum_failure_only_affects_logs_only(tmp_path):
    str_logs = "robot_007/batch-20261014-001/attempt-000005"
    str_summary = "robot_007/batch-20261014-001/attempt-000004"
    _write_bundle(
        tmp_path,
        [_episode(str_logs, "logs_only"), _episode(str_summary, "summary_only")],
        [_summary_row(str_logs, recording_status="not_saved",
                      delivery_mode="logs_only"),
         _summary_only_row(str_summary)],
        dict_logs={"logs/events.jsonl.gz": b"log-bytes",
                   "logs/extra.jsonl": b"more-log-bytes",
                   "logs/archive.jsonl": b"archive-log-bytes"},
        dict_corrupt={"logs/events.jsonl.gz": b"tampered-log"},
        opt_delete=("logs/archive.jsonl",),
    )

    dict_receipt = verify_bundle(tmp_path)
    map_episode = {dict_episode["episode_id"]: dict_episode
                   for dict_episode in dict_receipt["episodes"]}
    # 一条日志通过不能掩盖其它已声明日志的校验失败或缺失。
    assert map_episode[str_logs]["status"] == "checksum_failed"
    for str_broken in ("logs/events.jsonl.gz", "logs/archive.jsonl"):
        assert any(dict_issue["path"] == str_broken
                   for dict_issue in map_episode[str_logs]["issues"])
        assert any(dict_issue["path"] == str_broken
                   for dict_issue in dict_receipt["batch_issues"])
    assert map_episode[str_summary]["status"] == "ready"


def test_full_with_explicit_broken_shared_log_is_affected(tmp_path):
    str_id = "robot_007/batch-20261014-001/attempt-000003"
    _write_bundle(
        tmp_path,
        [_episode(str_id, "full", "metadata/attempt-000003.json",
                  "raw/episode_3.hdf5",
                  log_paths=["logs/broken.jsonl"])],
        [_summary_row(str_id)],
        dict_metadata={"metadata/attempt-000003.json": _metadata_row(str_id)},
        dict_raw={"raw/episode_3.hdf5": b"opaque-hdf5"},
        dict_logs={"logs/broken.jsonl": b"log-bytes",
                   "logs/healthy.jsonl": b"healthy-log"},
        dict_corrupt={"logs/broken.jsonl": b"tampered-log"},
    )

    dict_episode = verify_bundle(tmp_path)["episodes"][0]
    assert dict_episode["status"] == "checksum_failed"
    assert any(dict_issue["path"] == "logs/broken.jsonl"
               for dict_issue in dict_episode["issues"])


def test_nested_multi_robot_logs_are_shared(tmp_path):
    str_id = "robot_007/batch-20261014-001/attempt-000005"
    _write_bundle(
        tmp_path,
        [_episode(str_id, "logs_only")],
        [_summary_row(str_id, recording_status="not_saved",
                      delivery_mode="logs_only")],
        dict_logs={"robot_007/logs/events.jsonl.gz": b"nested-log"},
    )

    dict_episode = verify_bundle(tmp_path)["episodes"][0]
    assert dict_episode["status"] == "ready"
    assert dict_episode["log_paths"] == ["robot_007/logs/events.jsonl.gz"]


def test_declared_broken_log_without_logs_only_is_batch_issue(tmp_path):
    str_id = "robot_007/batch-20261014-001/attempt-000004"
    _write_bundle(
        tmp_path,
        [_episode(str_id, "summary_only")],
        [_summary_only_row(str_id)],
        dict_logs={"logs/events.jsonl.gz": b"log-bytes"},
        opt_delete=("logs/events.jsonl.gz",),
    )

    dict_receipt = verify_bundle(tmp_path)
    assert dict_receipt["episodes"][0]["status"] == "ready"
    assert any(dict_issue["path"] == "logs/events.jsonl.gz"
               and dict_issue["status"] == "missing"
               for dict_issue in dict_receipt["batch_issues"])


def test_delivery_decision_saved_anomaly_requires_full(tmp_path):
    str_id = "robot_007/batch-20261014-001/attempt-000003"
    _write_bundle(tmp_path, [_episode(str_id, "summary_only")],
                  [_summary_row(str_id, delivery_mode="summary_only")])

    dict_episode = verify_bundle(tmp_path)["episodes"][0]
    assert dict_episode["status"] == "conflict"
    assert any("full/pending_full" in dict_issue["reason"]
               for dict_issue in dict_episode["issues"])


def test_delivery_decision_saved_success_with_event_requires_full(tmp_path):
    str_id = "robot_007/batch-20261014-001/attempt-000003"
    _write_bundle(
        tmp_path, [_full_episode(str_id)],
        [_summary_row(str_id, outcome="success")],
        dict_metadata={"metadata/attempt-000003.json": _metadata_row(
            str_id, outcome="success")},
        dict_raw={"raw/episode_3.hdf5": b"opaque-hdf5"},
    )

    dict_episode = verify_bundle(tmp_path)["episodes"][0]
    assert dict_episode["status"] == "ready"


def test_delivery_decision_clean_success_must_not_carry_raw(tmp_path):
    str_id = "robot_007/batch-20261014-001/attempt-000003"
    _write_bundle(
        tmp_path, [_full_episode(str_id)],
        [_summary_row(str_id, outcome="success", events=[])],
        dict_metadata={"metadata/attempt-000003.json": _metadata_row(
            str_id, outcome="success", events=[])},
        dict_raw={"raw/episode_3.hdf5": b"opaque-hdf5"},
    )

    dict_episode = verify_bundle(tmp_path)["episodes"][0]
    assert dict_episode["status"] == "conflict"
    assert any("只回流摘要" in dict_issue["reason"]
               for dict_issue in dict_episode["issues"])


def test_delivery_decision_not_saved_cannot_be_summary_only(tmp_path):
    str_id = "robot_007/batch-20261014-001/attempt-000003"
    _write_bundle(
        tmp_path, [_episode(str_id, "summary_only")],
        [_summary_row(str_id, recording_status="not_saved", outcome="ambiguous",
                      outcome_source=None, marked_by=None, marked_at=None,
                      delivery_mode="summary_only")],
    )

    dict_episode = verify_bundle(tmp_path)["episodes"][0]
    assert dict_episode["status"] == "conflict"
    assert any("logs_only" in dict_issue["reason"]
               for dict_issue in dict_episode["issues"])


def test_unconfirmed_outcome_must_be_ambiguous_and_unmarked(tmp_path):
    str_id = "robot_007/batch-20261014-001/attempt-000003"
    _write_bundle(
        tmp_path, [_episode(str_id, "logs_only")],
        [_summary_row(str_id, recording_status="not_saved", outcome="failure",
                      outcome_source=None, marked_by=None, marked_at=None,
                      delivery_mode="logs_only")],
        dict_logs={"logs/events.jsonl.gz": b"log-bytes"},
    )

    dict_episode = verify_bundle(tmp_path)["episodes"][0]
    assert dict_episode["status"] == "conflict"
    assert any("ambiguous" in dict_issue["reason"]
               for dict_issue in dict_episode["issues"])


def test_confirmed_ambiguous_is_allowed(tmp_path):
    str_id = "robot_007/batch-20261014-001/attempt-000003"
    _write_bundle(
        tmp_path, [_episode(str_id, "summary_only")],
        [_summary_row(str_id, outcome="ambiguous", delivery_mode="summary_only",
                      events=[])],
    )

    dict_episode = verify_bundle(tmp_path)["episodes"][0]
    assert dict_episode["status"] == "ready"


def test_full_undeclared_metadata_path_is_item_missing(tmp_path):
    str_id = "robot_007/batch-20261014-001/attempt-000003"
    _write_bundle(
        tmp_path,
        [_episode(str_id, "full", "metadata/attempt-000003.json",
                  "raw/episode_3.hdf5")],
        [_summary_row(str_id)],
        dict_raw={"raw/episode_3.hdf5": b"opaque-hdf5"},
    )

    dict_episode = verify_bundle(tmp_path)["episodes"][0]
    assert dict_episode["status"] == "missing"
    assert any(dict_issue["path"] == "metadata/attempt-000003.json"
               and "未声明" in dict_issue["reason"]
               for dict_issue in dict_episode["issues"])


def test_per_episode_log_paths_verified(tmp_path):
    str_id = "robot_007/batch-20261014-001/attempt-000005"
    _write_bundle(
        tmp_path,
        [_episode(str_id, "logs_only", None, None,
                  log_paths=["logs/events.jsonl.gz"])],
        [_summary_row(str_id, recording_status="not_saved",
                      delivery_mode="logs_only")],
        dict_logs={"logs/events.jsonl.gz": b"log-bytes"},
    )

    dict_episode = verify_bundle(tmp_path)["episodes"][0]
    assert dict_episode["status"] == "ready"
    assert dict_episode["log_paths"] == ["logs/events.jsonl.gz"]
    assert dict_episode["declared_log_paths"] == ["logs/events.jsonl.gz"]


# ---------------------------------------------------------------------------
# 身份、摘要与配套元数据
# ---------------------------------------------------------------------------

def test_metadata_identity_conflict(tmp_path):
    str_id = "robot_007/batch-20261014-001/attempt-000003"
    _write_bundle(
        tmp_path, [_full_episode(str_id)], [_summary_row(str_id)],
        dict_metadata={"metadata/attempt-000003.json": _metadata_row(
            str_id, attempt_index=4)},
        dict_raw={"raw/episode_3.hdf5": b"opaque-hdf5"},
    )

    dict_episode = verify_bundle(tmp_path)["episodes"][0]
    assert dict_episode["status"] == "conflict"
    assert any("attempt_index" in dict_issue["reason"]
               for dict_issue in dict_episode["issues"])


def test_manifest_episode_id_mismatch_and_bad_composition(tmp_path):
    str_id = "robot_007/batch-20261014-001/attempt-000003"
    _write_bundle(
        tmp_path, [_full_episode(str_id)], [_summary_row(str_id)],
        dict_metadata={"metadata/attempt-000003.json": _metadata_row(str_id)},
        dict_raw={"raw/episode_3.hdf5": b"opaque-hdf5"},
        js_manifest_patch={"episodes": [_episode(
            "robot_007/batch-20261014-001/attempt-000099", "full",
            "metadata/attempt-000003.json", "raw/episode_3.hdf5")]},
    )

    dict_episode = verify_bundle(tmp_path)["episodes"][0]
    assert dict_episode["status"] == "conflict"
    assert any("episode_id" in dict_issue["reason"]
               for dict_issue in dict_episode["issues"])


def test_verified_binding_requires_complete_actual_session(tmp_path):
    str_id = "robot_007/batch-20261014-001/attempt-000003"
    _write_bundle(
        tmp_path, [_full_episode(str_id)],
        [_summary_row(str_id, **_verified_identity_kwargs())],
        dict_metadata={"metadata/attempt-000003.json": _metadata_row(
            str_id, **_verified_identity_kwargs())},
        dict_raw={"raw/episode_3.hdf5": b"opaque-hdf5"},
    )

    dict_episode = verify_bundle(tmp_path)["episodes"][0]
    assert dict_episode["status"] == "ready"
    assert dict_episode["deployment_identity"]["identity_status"] == "verified"
    assert dict_episode["deployment_identity"]["service_run_id"] == "service-run-001"


def test_verified_binding_missing_source_is_conflict_not_missing(tmp_path):
    str_id = "robot_007/batch-20261014-001/attempt-000003"
    js_binding = _verified_binding(str_id)
    js_binding.pop("identity_source")
    # 摘要仍完整，只用一份缺 identity_source 的元数据覆盖。
    _write_bundle(
        tmp_path, [_episode(str_id, "full", "metadata/attempt-000003.json",
                            "raw/episode_3.hdf5")],
        [_summary_row(str_id, **_verified_identity_kwargs())],
        dict_metadata={"metadata/attempt-000003.json": _metadata_row(
            str_id, deployment_ref=js_binding,
            model_sha256="c" * 64,
            model_digest_scope="deployment_model_file_inventory")},
        dict_raw={"raw/episode_3.hdf5": b"opaque-hdf5"},
    )

    dict_episode = verify_bundle(tmp_path)["episodes"][0]
    assert dict_episode["status"] == "conflict"
    # 不静默降级为 missing。
    assert dict_episode["deployment_identity"]["identity_status"] == "verified"
    assert any("identity_source" in dict_issue["reason"]
               for dict_issue in dict_episode["issues"])


def test_verified_vs_missing_binding_is_conflict(tmp_path):
    str_id = "robot_007/batch-20261014-001/attempt-000003"
    _write_bundle(
        tmp_path, [_full_episode(str_id)],
        [_summary_row(str_id, **_verified_identity_kwargs())],
        dict_metadata={"metadata/attempt-000003.json": _metadata_row(str_id)},
        dict_raw={"raw/episode_3.hdf5": b"opaque-hdf5"},
    )

    dict_episode = verify_bundle(tmp_path)["episodes"][0]
    assert dict_episode["status"] == "conflict"
    assert any("部署身份" in dict_issue["reason"]
               for dict_issue in dict_episode["issues"])


def test_not_applicable_requires_empty_model_refs(tmp_path):
    str_ok = "robot_007/batch-20261014-001/attempt-000003"
    str_bad = "robot_007/batch-20261014-001/attempt-000004"
    js_teleop = {"identity_status": "not_applicable"}
    _write_bundle(
        tmp_path,
        [_episode(str_ok, "summary_only"), _episode(str_bad, "summary_only")],
        [_summary_only_row(str_ok, deployment_ref=js_teleop, model_version=None),
         _summary_only_row(str_bad, deployment_ref=js_teleop)],
    )

    dict_receipt = verify_bundle(tmp_path)
    map_status = {dict_episode["episode_id"]: dict_episode
                  for dict_episode in dict_receipt["episodes"]}
    assert map_status[str_ok]["status"] == "ready"
    assert map_status[str_ok]["deployment_identity"]["identity_status"] == \
        "not_applicable"
    assert map_status[str_bad]["status"] == "conflict"
    assert any("模型引用必须为空" in dict_issue["reason"]
               for dict_issue in map_status[str_bad]["issues"])


def test_missing_deployment_ref_is_explicit_and_not_inferred(tmp_path):
    str_id = "robot_007/batch-20261014-001/attempt-000003"
    js_summary = _summary_only_row(str_id)
    js_summary.pop("deployment_ref")
    _write_bundle(tmp_path, [_episode(str_id, "summary_only")], [js_summary])

    dict_episode = verify_bundle(tmp_path)["episodes"][0]
    assert dict_episode["status"] == "ready"
    assert dict_episode["deployment_identity"] == {
        "identity_status": "missing",
        "missing_reason": "deployment_ref_absent",
        "release_id": None, "release_sha256": None, "deployment_id": None,
        "service_run_id": None, "runtime_id": None,
        "runtime_manifest_sha256": None, "bound_at": None,
        "identity_source": None,
    }
    # model_version 只是声明值，不当作实际运行身份回填。
    assert dict_episode["summary_fields"]["model_version"] == \
        "robotic-policy-v2.3.0"


def test_invalid_metadata_json_is_conflict(tmp_path):
    str_id = "robot_007/batch-20261014-001/attempt-000003"
    _write_bundle(
        tmp_path, [_full_episode(str_id)], [_summary_row(str_id)],
        dict_metadata={"metadata/attempt-000003.json": _metadata_row(str_id)},
        dict_raw={"raw/episode_3.hdf5": b"opaque-hdf5"},
        dict_corrupt={"metadata/attempt-000003.json": b"{not-json"},
    )

    dict_episode = verify_bundle(tmp_path)["episodes"][0]
    assert dict_episode["status"] == "checksum_failed"
    assert dict_episode["metadata"] is None


def test_metadata_schema_version_and_summary_field_types(tmp_path):
    str_id = "robot_007/batch-20261014-001/attempt-000003"
    _write_bundle(
        tmp_path, [_full_episode(str_id)],
        [_summary_row(str_id, attempt_index=True)],
        dict_metadata={"metadata/attempt-000003.json": _metadata_row(
            str_id, schema_version=2)},
        dict_raw={"raw/episode_3.hdf5": b"opaque-hdf5"},
    )

    dict_episode = verify_bundle(tmp_path)["episodes"][0]
    assert dict_episode["status"] == "conflict"
    lst_reasons = " ".join(dict_issue["reason"] for dict_issue in dict_episode["issues"])
    assert "attempt_index" in lst_reasons
    assert "schema_version" in lst_reasons


def test_metadata_original_objects_are_not_mutated(tmp_path):
    str_id = "robot_007/batch-20261014-001/attempt-000003"
    js_summary = _summary_row(str_id)
    js_metadata = _metadata_row(str_id)
    str_summary_before = json.dumps(js_summary, sort_keys=True)
    str_metadata_before = json.dumps(js_metadata, sort_keys=True)
    _write_bundle(
        tmp_path, [_full_episode(str_id)], [js_summary],
        dict_metadata={"metadata/attempt-000003.json": js_metadata},
        dict_raw={"raw/episode_3.hdf5": b"opaque-hdf5"},
    )

    dict_episode = verify_bundle(tmp_path)["episodes"][0]
    assert json.dumps(js_summary, sort_keys=True) == str_summary_before
    assert json.dumps(js_metadata, sort_keys=True) == str_metadata_before
    assert dict_episode["summary"] == js_summary
    assert dict_episode["metadata"] == js_metadata


def test_summary_and_sidecar_outcome_contradiction(tmp_path):
    str_id = "robot_007/batch-20261014-001/attempt-000003"
    _write_bundle(
        tmp_path, [_full_episode(str_id)], [_summary_row(str_id)],
        dict_metadata={"metadata/attempt-000003.json": _metadata_row(
            str_id, outcome="success")},
        dict_raw={"raw/episode_3.hdf5": b"opaque-hdf5"},
    )

    dict_episode = verify_bundle(tmp_path)["episodes"][0]
    assert dict_episode["status"] == "conflict"
    assert any("outcome" in dict_issue["reason"]
               for dict_issue in dict_episode["issues"])


def test_summary_and_sidecar_source_mark_contradiction(tmp_path):
    str_id = "robot_007/batch-20261014-001/attempt-000003"
    _write_bundle(
        tmp_path, [_full_episode(str_id)],
        [_summary_row(str_id, outcome="ambiguous", outcome_source=None,
                      marked_by=None, marked_at=None)],
        dict_metadata={"metadata/attempt-000003.json": _metadata_row(
            str_id, outcome="ambiguous", outcome_source="operator",
            marked_by="operator_001", marked_at="2026-10-14T08:02:00Z")},
        dict_raw={"raw/episode_3.hdf5": b"opaque-hdf5"},
    )

    dict_episode = verify_bundle(tmp_path)["episodes"][0]
    assert dict_episode["status"] == "conflict"
    str_reasons = " ".join(dict_issue["reason"] for dict_issue in dict_episode["issues"])
    assert "outcome_source" in str_reasons
    assert "marked_by" in str_reasons
    assert "marked_at" in str_reasons


def test_sidecar_only_optional_fields_are_not_contradictions(tmp_path):
    str_id = "robot_007/batch-20261014-001/attempt-000003"
    _write_bundle(
        tmp_path, [_full_episode(str_id)], [_summary_row(str_id)],
        dict_metadata={"metadata/attempt-000003.json": _metadata_row(
            str_id, failure_reasons=["物体未放入托盘"])},
        dict_raw={"raw/episode_3.hdf5": b"opaque-hdf5"},
    )

    dict_episode = verify_bundle(tmp_path)["episodes"][0]
    assert dict_episode["status"] == "ready"
    assert dict_episode["issues"] == []


def test_legacy_summary_omitted_binding_completed_by_verified_sidecar(tmp_path):
    str_id = "robot_007/batch-20261014-001/attempt-000003"
    js_summary = _summary_row(str_id)
    js_summary.pop("deployment_ref")
    _write_bundle(
        tmp_path, [_full_episode(str_id)], [js_summary],
        dict_metadata={"metadata/attempt-000003.json": _metadata_row(
            str_id, **_verified_identity_kwargs())},
        dict_raw={"raw/episode_3.hdf5": b"opaque-hdf5"},
    )

    dict_episode = verify_bundle(tmp_path)["episodes"][0]
    assert dict_episode["status"] == "ready"
    assert dict_episode["deployment_identity"]["identity_status"] == "verified"
    assert dict_episode["deployment_identity"]["release_id"] == "release-20261013-001"
    assert dict_episode["summary_fields"]["deployment"]["identity_status"] == "missing"
    assert dict_episode["summary_fields"]["deployment"]["missing_reason"] == \
        "deployment_ref_absent"


def test_explicit_missing_binding_vs_verified_sidecar_is_conflict(tmp_path):
    str_id = "robot_007/batch-20261014-001/attempt-000003"
    _write_bundle(
        tmp_path, [_full_episode(str_id)], [_summary_row(str_id)],
        dict_metadata={"metadata/attempt-000003.json": _metadata_row(
            str_id, **_verified_identity_kwargs())},
        dict_raw={"raw/episode_3.hdf5": b"opaque-hdf5"},
    )

    dict_episode = verify_bundle(tmp_path)["episodes"][0]
    assert dict_episode["status"] == "conflict"
    assert any("部署身份" in dict_issue["reason"]
               for dict_issue in dict_episode["issues"])


def test_mismatched_verified_session_fields_is_conflict(tmp_path):
    str_id = "robot_007/batch-20261014-001/attempt-000003"
    js_binding = _verified_binding(str_id)
    js_binding["release_id"] = "release-other"
    _write_bundle(
        tmp_path, [_full_episode(str_id)],
        [_summary_row(str_id, **_verified_identity_kwargs())],
        dict_metadata={"metadata/attempt-000003.json": _metadata_row(
            str_id, deployment_ref=js_binding,
            model_sha256="c" * 64,
            model_digest_scope="deployment_model_file_inventory")},
        dict_raw={"raw/episode_3.hdf5": b"opaque-hdf5"},
    )

    dict_episode = verify_bundle(tmp_path)["episodes"][0]
    assert dict_episode["status"] == "conflict"
    assert any("release_id" in dict_issue["reason"]
               for dict_issue in dict_episode["issues"])


# ---------------------------------------------------------------------------
# 共享摘要问题与批次级问题
# ---------------------------------------------------------------------------

def test_missing_summary_file_affects_all_dependent_entries(tmp_path):
    str_one = "robot_007/batch-20261014-001/attempt-000003"
    str_two = "robot_007/batch-20261014-001/attempt-000004"
    _write_bundle(
        tmp_path,
        [_episode(str_one, "summary_only"), _episode(str_two, "logs_only")],
        [_summary_row(str_one, delivery_mode="summary_only"),
         _summary_row(str_two, recording_status="not_saved", delivery_mode="logs_only")],
        opt_delete=("episode_summaries.jsonl",),
    )

    dict_receipt = verify_bundle(tmp_path)
    assert [dict_episode["status"] for dict_episode in dict_receipt["episodes"]] == [
        "missing", "missing"]
    assert any(dict_issue["path"] == "episode_summaries.jsonl"
               for dict_issue in dict_receipt["batch_issues"])


def test_undeclared_summary_file_is_batch_missing(tmp_path):
    str_id = "robot_007/batch-20261014-001/attempt-000003"
    _write_bundle(tmp_path, [_episode(str_id, "summary_only")],
                  [_summary_only_row(str_id)], b_declare_summary=False)

    dict_receipt = verify_bundle(tmp_path)
    assert dict_receipt["episodes"][0]["status"] == "missing"
    assert any(dict_issue["status"] == "missing"
               and dict_issue["path"] == "episode_summaries.jsonl"
               for dict_issue in dict_receipt["batch_issues"])


def test_invalid_summary_lines_are_batch_issues_without_crash(tmp_path):
    str_id = "robot_007/batch-20261014-001/attempt-000003"
    lst_lines = ['{"episode_id": "dup", "episode_id": "dup"}', "not-json"]
    _write_bundle(tmp_path, [_episode(str_id, "summary_only")], lst_lines)

    dict_receipt = verify_bundle(tmp_path)
    dict_episode = dict_receipt["episodes"][0]
    assert dict_episode["status"] == "missing"
    assert len([dict_issue for dict_issue in dict_receipt["batch_issues"]
                if dict_issue["path"] == "episode_summaries.jsonl"]) >= 2


def test_duplicate_summary_episode_is_conflict(tmp_path):
    str_id = "robot_007/batch-20261014-001/attempt-000003"
    js_row = _summary_only_row(str_id)
    _write_bundle(tmp_path, [_episode(str_id, "summary_only")], [js_row, js_row])

    dict_receipt = verify_bundle(tmp_path)
    dict_episode = dict_receipt["episodes"][0]
    assert dict_episode["status"] == "conflict"
    assert dict_episode["summary_line"] is None
    assert any("多行" in dict_issue["reason"]
               for dict_issue in dict_episode["issues"])
    assert any("重复 episode_id" in dict_issue["reason"]
               for dict_issue in dict_receipt["batch_issues"])


def test_summary_line_pins_original_jsonl_row(tmp_path):
    str_one = "robot_007/batch-20261014-001/attempt-000003"
    str_two = "robot_007/batch-20261014-001/attempt-000004"
    lst_lines = [
        "not-json",
        json.dumps(_summary_only_row(str_one), ensure_ascii=False, sort_keys=True),
        json.dumps(_summary_only_row(str_two), ensure_ascii=False, sort_keys=True),
    ]
    _write_bundle(
        tmp_path,
        [_episode(str_one, "summary_only"), _episode(str_two, "summary_only")],
        lst_lines,
    )

    map_episode = {dict_episode["episode_id"]: dict_episode
                   for dict_episode in verify_bundle(tmp_path)["episodes"]}
    assert map_episode[str_one]["summary_line"] == 2
    assert map_episode[str_two]["summary_line"] == 3
    assert map_episode[str_one]["summary"]["episode_id"] == str_one
    assert map_episode[str_two]["summary"]["episode_id"] == str_two


def test_summary_line_none_when_no_parsed_record(tmp_path):
    str_present = "robot_007/batch-20261014-001/attempt-000003"
    str_absent = "robot_007/batch-20261014-001/attempt-000004"
    _write_bundle(
        tmp_path,
        [_episode(str_present, "summary_only"),
         _episode(str_absent, "summary_only")],
        [_summary_only_row(str_present)],
    )

    map_episode = {dict_episode["episode_id"]: dict_episode
                   for dict_episode in verify_bundle(tmp_path)["episodes"]}
    assert map_episode[str_present]["summary_line"] == 1
    assert map_episode[str_absent]["summary_line"] is None


def test_duplicate_summary_batch_issues_are_sorted(tmp_path):
    str_one = "robot_007/batch-20261014-001/attempt-000003"
    str_two = "robot_007/batch-20261014-001/attempt-000004"
    _write_bundle(
        tmp_path,
        [_episode(str_one, "summary_only"), _episode(str_two, "summary_only")],
        [_summary_only_row(str_two), _summary_only_row(str_one),
         _summary_only_row(str_two), _summary_only_row(str_one)],
    )

    dict_receipt = verify_bundle(tmp_path)
    lst_duplicate_reasons = [
        dict_issue["reason"] for dict_issue in dict_receipt["batch_issues"]
        if "重复 episode_id" in dict_issue["reason"]]
    assert lst_duplicate_reasons == [
        f"摘要重复 episode_id: {str_one}",
        f"摘要重复 episode_id: {str_two}",
    ]
    assert all(dict_episode["summary_line"] is None
               for dict_episode in dict_receipt["episodes"])


def test_summary_for_undelivered_episode_is_batch_conflict(tmp_path):
    str_id = "robot_007/batch-20261014-001/attempt-000003"
    str_extra = "robot_007/batch-20261014-001/attempt-000099"
    _write_bundle(tmp_path, [_episode(str_id, "summary_only")],
                  [_summary_only_row(str_id), _summary_only_row(str_extra)])

    dict_receipt = verify_bundle(tmp_path)
    assert dict_receipt["episodes"][0]["status"] == "ready"
    assert any("attempt-000099" in dict_issue["reason"]
               for dict_issue in dict_receipt["batch_issues"])


def test_unassigned_declared_raw_is_batch_conflict(tmp_path):
    str_id = "robot_007/batch-20261014-001/attempt-000003"
    _write_bundle(tmp_path, [_episode(str_id, "summary_only")],
                  [_summary_only_row(str_id)],
                  dict_raw={"raw/orphan.hdf5": b"orphan-bytes"})

    dict_receipt = verify_bundle(tmp_path)
    assert dict_receipt["episodes"][0]["status"] == "ready"
    assert any(dict_issue["path"] == "raw/orphan.hdf5"
               and "未被任何 episode 引用" in dict_issue["reason"]
               for dict_issue in dict_receipt["batch_issues"])


def test_unassigned_metadata_is_batch_conflict(tmp_path):
    str_id = "robot_007/batch-20261014-001/attempt-000003"
    _write_bundle(tmp_path, [_episode(str_id, "summary_only")],
                  [_summary_only_row(str_id)],
                  dict_metadata={"metadata/attempt-000099.json":
                                 _metadata_row(str_id)})

    dict_receipt = verify_bundle(tmp_path)
    assert any(dict_issue["path"] == "metadata/attempt-000099.json"
               and "未被任何 episode 引用" in dict_issue["reason"]
               for dict_issue in dict_receipt["batch_issues"])


def test_duplicate_raw_assignment_is_conflict(tmp_path):
    str_one = "robot_007/batch-20261014-001/attempt-000003"
    str_two = "robot_007/batch-20261014-001/attempt-000004"
    _write_bundle(
        tmp_path,
        [_episode(str_one, "full", "metadata/attempt-000003.json", "raw/episode_3.hdf5"),
         _episode(str_two, "full", "metadata/attempt-000004.json", "raw/episode_3.hdf5")],
        [_summary_row(str_one), _summary_row(str_two)],
        dict_metadata={"metadata/attempt-000003.json": _metadata_row(str_one),
                       "metadata/attempt-000004.json": _metadata_row(str_two)},
        dict_raw={"raw/episode_3.hdf5": b"one-hdf5-bytes"},
    )

    dict_receipt = verify_bundle(tmp_path)
    for dict_episode in dict_receipt["episodes"]:
        assert dict_episode["status"] == "conflict"
        assert any("多个 episode 引用" in dict_issue["reason"]
                   for dict_issue in dict_episode["issues"])


# ---------------------------------------------------------------------------
# 绕过封堵：raw 产物不能伪装成日志/元数据；任意未声明 raw 都 fatal
# ---------------------------------------------------------------------------

def test_hdf5_masquerading_as_log_is_conflict(tmp_path):
    str_id = "robot_007/batch-20261014-001/attempt-000005"
    _write_bundle(
        tmp_path,
        [_episode(str_id, "logs_only", None, None,
                  log_paths=["logs/attempt.hdf5"])],
        [_summary_row(str_id, recording_status="not_saved",
                      delivery_mode="logs_only")],
        dict_logs={"logs/attempt.hdf5": b"not-a-real-hdf5-but-raw-suffix"},
    )

    dict_episode = verify_bundle(tmp_path)["episodes"][0]
    assert dict_episode["status"] == "conflict"
    assert dict_episode["log_paths"] == []
    assert any("日志附件" in dict_issue["reason"]
               for dict_issue in dict_episode["issues"])


def test_hdf5_in_shared_logs_does_not_satisfy_logs_only(tmp_path):
    str_id = "robot_007/batch-20261014-001/attempt-000005"
    _write_bundle(
        tmp_path,
        [_episode(str_id, "logs_only")],
        [_summary_row(str_id, recording_status="not_saved",
                      delivery_mode="logs_only")],
        dict_logs={"logs/attempt.hdf5": b"raw-suffix"},
    )

    dict_receipt = verify_bundle(tmp_path)
    assert dict_receipt["episodes"][0]["status"] == "missing"
    assert dict_receipt["episodes"][0]["log_paths"] == []
    assert any(dict_issue["path"] == "logs/attempt.hdf5"
               and "未被任何 episode 引用" in dict_issue["reason"]
               for dict_issue in dict_receipt["batch_issues"])


def test_hdf5_masquerading_as_metadata_is_conflict(tmp_path):
    str_id = "robot_007/batch-20261014-001/attempt-000003"
    _write_bundle(
        tmp_path,
        [_episode(str_id, "full", "metadata/attempt.hdf5", "raw/episode_3.hdf5")],
        [_summary_row(str_id)],
        dict_metadata={"metadata/attempt.hdf5": _metadata_row(str_id)},
        dict_raw={"raw/episode_3.hdf5": b"opaque-hdf5"},
    )

    dict_episode = verify_bundle(tmp_path)["episodes"][0]
    assert dict_episode["status"] == "conflict"
    assert dict_episode["metadata"] is None
    assert any("元数据附件" in dict_issue["reason"]
               for dict_issue in dict_episode["issues"])


@pytest.mark.parametrize("str_rel", [
    "robot_007/raw/stray.hdf5",
    "data/loose-copy.h5",
])
def test_undeclared_raw_anywhere_in_bundle_is_fatal(tmp_path, str_rel):
    str_id = "robot_007/batch-20261014-001/attempt-000004"
    _write_bundle(tmp_path, [_episode(str_id, "summary_only")],
                  [_summary_only_row(str_id)])
    path_stray = tmp_path / str_rel
    path_stray.parent.mkdir(parents=True, exist_ok=True)
    path_stray.write_bytes(b"stray-raw")
    _assert_untrustworthy(tmp_path)


# ---------------------------------------------------------------------------
# 根不可信：抛错而不是返回部分回执
# ---------------------------------------------------------------------------

def test_episode_id_over_256_bytes_is_fatal(tmp_path):
    str_long_id = "r" * 250 + "/b/attempt-1"
    assert len(str_long_id.encode("utf-8")) > 256
    _write_bundle(tmp_path, [_episode(str_long_id, "summary_only")], [])
    _assert_untrustworthy(tmp_path)


def test_manifest_schema_version_float_is_fatal(tmp_path):
    str_id = "robot_007/batch-20261014-001/attempt-000003"
    _write_bundle(tmp_path, [_episode(str_id, "summary_only")],
                  [_summary_only_row(str_id)],
                  js_manifest_patch={"schema_version": 1.0})
    _assert_untrustworthy(tmp_path)


def test_metadata_schema_version_float_is_conflict(tmp_path):
    str_id = "robot_007/batch-20261014-001/attempt-000003"
    _write_bundle(
        tmp_path, [_full_episode(str_id)], [_summary_row(str_id)],
        dict_metadata={"metadata/attempt-000003.json": _metadata_row(
            str_id, schema_version=1.0)},
        dict_raw={"raw/episode_3.hdf5": b"opaque-hdf5"},
    )

    dict_episode = verify_bundle(tmp_path)["episodes"][0]
    assert dict_episode["status"] == "conflict"
    assert any("schema_version" in dict_issue["reason"]
               for dict_issue in dict_episode["issues"])


@pytest.mark.parametrize("str_path", ["raw/a:b.hdf5", ".sp_client/state"])
def test_publish_unsafe_paths_are_fatal(tmp_path, str_path):
    str_id = "robot_007/batch-20261014-001/attempt-000003"
    _write_bundle(
        tmp_path, [_episode(str_id, "summary_only")],
        [_summary_only_row(str_id)],
        fn_patch_files=lambda lst_files: lst_files + [
            {"path": str_path, "size_bytes": 1, "sha256": "a" * 64}],
    )
    _assert_untrustworthy(tmp_path)


def test_publish_path_prefix_conflict_is_fatal(tmp_path):
    str_id = "robot_007/batch-20261014-001/attempt-000003"
    _write_bundle(
        tmp_path, [_full_episode(str_id)], [_summary_row(str_id)],
        dict_metadata={"metadata/attempt-000003.json": _metadata_row(str_id)},
        dict_raw={"raw/episode_3.hdf5": b"opaque-hdf5"},
        fn_patch_files=lambda lst_files: lst_files + [
            {"path": "raw/episode_3.hdf5/child", "size_bytes": 1,
             "sha256": "a" * 64}],
    )
    _assert_untrustworthy(tmp_path)


def _assert_untrustworthy(path_root: Path):
    with pytest.raises(FeedbackBundleError) as exc_info:
        verify_bundle(path_root)
    assert isinstance(exc_info.value, ValueError)


def test_root_missing_manifest(tmp_path):
    _full_bundle(tmp_path)
    (tmp_path / "manifest.json").unlink()
    _assert_untrustworthy(tmp_path)


def test_root_missing_checksums(tmp_path):
    _full_bundle(tmp_path)
    (tmp_path / "checksums.sha256").unlink()
    _assert_untrustworthy(tmp_path)


def test_root_checksums_missing_manifest_coverage(tmp_path):
    _full_bundle(tmp_path, opt_checksums_text="0" * 64 + "  raw/episode_3.hdf5\n")
    _assert_untrustworthy(tmp_path)


def test_root_checksums_manifest_digest_mismatch(tmp_path):
    path_root = tmp_path
    _full_bundle(path_root)
    str_text = (path_root / "checksums.sha256").read_text(encoding="utf-8")
    lst_lines = str_text.splitlines()
    lst_lines[0] = "0" * 64 + "  manifest.json"
    (path_root / "checksums.sha256").write_text("\n".join(lst_lines) + "\n",
                                                encoding="utf-8")
    _assert_untrustworthy(path_root)


def test_root_checksums_declares_undeclared_path(tmp_path):
    _full_bundle(tmp_path)
    str_text = (tmp_path / "checksums.sha256").read_text(encoding="utf-8")
    (tmp_path / "checksums.sha256").write_text(
        str_text + "d" * 64 + "  extra.bin\n", encoding="utf-8")
    _assert_untrustworthy(tmp_path)


def test_root_checksums_duplicate_path(tmp_path):
    _full_bundle(tmp_path)
    str_text = (tmp_path / "checksums.sha256").read_text(encoding="utf-8")
    (tmp_path / "checksums.sha256").write_text(str_text + str_text.splitlines()[1] + "\n",
                                               encoding="utf-8")
    _assert_untrustworthy(tmp_path)


def test_root_undeclared_raw_file(tmp_path):
    _full_bundle(tmp_path)
    (tmp_path / "raw" / "stray.hdf5").write_bytes(b"stray")
    _assert_untrustworthy(tmp_path)


def test_root_symlink_raw_file(tmp_path):
    _full_bundle(tmp_path)
    path_outside = tmp_path.parent / "outside.hdf5"
    path_outside.write_bytes(b"outside")
    path_raw = tmp_path / "raw" / "episode_3.hdf5"
    path_raw.unlink()
    path_raw.symlink_to(path_outside)
    _assert_untrustworthy(tmp_path)


def test_root_path_traversal_in_manifest(tmp_path):
    str_id = "robot_007/batch-20261014-001/attempt-000003"
    _write_bundle(
        tmp_path, [_episode(str_id, "full", "metadata/attempt-000003.json",
                            "../escape.hdf5")],
        [_summary_row(str_id)],
        dict_metadata={"metadata/attempt-000003.json": _metadata_row(str_id)},
    )
    _assert_untrustworthy(tmp_path)


def test_root_absolute_path_in_manifest(tmp_path):
    str_id = "robot_007/batch-20261014-001/attempt-000003"
    _write_bundle(
        tmp_path, [_episode(str_id, "summary_only")],
        [_summary_only_row(str_id)],
        fn_patch_files=lambda lst_files: lst_files + [
            {"path": "/etc/passwd", "size_bytes": 1, "sha256": "a" * 64}],
    )
    _assert_untrustworthy(tmp_path)


def test_root_duplicate_episode_ids(tmp_path):
    str_id = "robot_007/batch-20261014-001/attempt-000003"
    _write_bundle(
        tmp_path, [_episode(str_id, "summary_only"), _episode(str_id, "summary_only")],
        [_summary_only_row(str_id)],
    )
    _assert_untrustworthy(tmp_path)


def test_root_duplicate_file_paths(tmp_path):
    str_id = "robot_007/batch-20261014-001/attempt-000003"
    _write_bundle(
        tmp_path, [_episode(str_id, "summary_only")],
        [_summary_only_row(str_id)],
        fn_patch_files=lambda lst_files: lst_files + [dict(lst_files[0])],
    )
    _assert_untrustworthy(tmp_path)


def test_root_invalid_delivery_mode(tmp_path):
    str_id = "robot_007/batch-20261014-001/attempt-000003"
    _write_bundle(tmp_path, [_episode(str_id, "everything")],
                  [_summary_only_row(str_id)])
    _assert_untrustworthy(tmp_path)


def test_root_manifest_lists_checksums(tmp_path):
    str_id = "robot_007/batch-20261014-001/attempt-000003"
    _write_bundle(
        tmp_path, [_episode(str_id, "summary_only")],
        [_summary_only_row(str_id)],
        fn_patch_files=lambda lst_files: lst_files + [
            {"path": "checksums.sha256", "size_bytes": 1, "sha256": "a" * 64}],
    )
    _assert_untrustworthy(tmp_path)


def test_root_missing_directory(tmp_path):
    _assert_untrustworthy(tmp_path / "absent")


def test_root_duplicate_json_keys_in_manifest(tmp_path):
    _full_bundle(tmp_path)
    (tmp_path / "manifest.json").write_text(
        '{"schema_version": 1, "transfer_id": "a", "transfer_id": "b"}',
        encoding="utf-8")
    _assert_untrustworthy(tmp_path)


def test_non_regular_declared_file_is_item_checksum_failed(tmp_path):
    str_id = "robot_007/batch-20261014-001/attempt-000003"
    _write_bundle(
        tmp_path, [_full_episode(str_id)], [_summary_row(str_id)],
        dict_metadata={"metadata/attempt-000003.json": _metadata_row(str_id)},
        dict_raw={"raw/episode_3.hdf5": b"opaque-hdf5"},
    )
    path_raw = tmp_path / "raw" / "episode_3.hdf5"
    path_raw.unlink()
    path_raw.mkdir()

    dict_episode = verify_bundle(tmp_path)["episodes"][0]
    assert dict_episode["status"] == "checksum_failed"
    assert dict_episode["raw_file"]["status"] == "checksum_failed"


# ---------------------------------------------------------------------------
# 只读性
# ---------------------------------------------------------------------------

def test_verify_has_no_side_effects(tmp_path):
    _full_bundle(tmp_path)

    def snapshot():
        return sorted(
            (path_item.relative_to(tmp_path).as_posix(),
             path_item.stat().st_mode,
             path_item.stat().st_size,
             path_item.stat().st_mtime_ns,
             path_item.is_dir())
            for path_item in tmp_path.rglob("*"))

    lst_before = snapshot()
    verify_bundle(tmp_path)
    assert snapshot() == lst_before
