"""``sp_admin.recorder_facts`` 的采集端离线事实适配器测试。

覆盖：真实未改动的 ``data/episode_386.hdf5`` 保存尝试、未保存尝试、接管控制证据、
缺失身份/部署身份的显式处理、接收者独立结果、重放/换摆渡不重编号，以及现有
``feedback_pack`` / ``collection pack-capture`` 校验器的真实消费。
"""

from __future__ import annotations

import argparse
import hashlib
import json
import shutil
from pathlib import Path

import pytest

from sp_admin import feedback_bundle as fb
from sp_admin.feedback_aggregate import aggregate_feedback
from sp_admin import feedback_pack
from sp_admin import collection_capture
from sp_admin.recorder_facts import (
    add_recorder_facts_arguments,
    cmd_recorder_facts,
    generate,
    main,
)

k_repo_root = Path(__file__).resolve().parents[2]
k_sample = k_repo_root / "data" / "episode_386.hdf5"

k_started = "2026-12-01T08:00:00Z"
k_ended = "2026-12-01T08:01:00Z"
k_retention = "2027-03-01T08:01:00Z"
k_marked = "2026-12-01T08:02:00Z"
k_sha_a = "a" * 64
k_sha_b = "b" * 64
k_sha_c = "c" * 64


def _write_json(path: Path, js_value) -> Path:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps(js_value, ensure_ascii=False), encoding="utf-8")
    return path


def _attempt(n_index: int, str_status: str = "saved", **kwargs) -> dict:
    js_attempt = {
        "attempt_index": n_index,
        "recording_status": str_status,
        "started_at": k_started,
        "ended_at": k_ended,
        "retention_expires_at": k_retention,
        "task": "pick cup",
        "scene": "table_01",
        "result_raw": "success" if str_status == "saved" else None,
        "priority": "normal",
        "events": [],
    }
    js_attempt.update(kwargs)
    return js_attempt


def _attempts(path: Path, lst_attempts, str_robot="robot_007",
              str_batch="batch-20261201-001") -> Path:
    return _write_json(path, {
        "schema_version": 1,
        "robot_id": str_robot,
        "collection_batch_id": str_batch,
        "attempts": lst_attempts,
    })


def _verified_session(**kwargs) -> dict:
    js_session = {
        "schema_version": 1,
        "identity_status": "verified",
        "release_id": "release-1",
        "release_sha256": k_sha_a,
        "deployment_id": "deployment-1",
        "service_run_id": "service-run-1",
        "runtime_id": "runtime-1",
        "runtime_manifest_sha256": k_sha_b,
        "bound_at": k_started,
        "identity_source": "bound_runtime_session",
        "model_version": "policy-v1",
        "model_sha256": k_sha_c,
        "model_digest_scope": "deployment_model_file_inventory",
    }
    js_session.update(kwargs)
    return js_session


def _control(path: Path, lst_transitions, lst_coverage=None) -> Path:
    return _write_json(path, {
        "schema_version": 1,
        "coverage": lst_coverage if lst_coverage is not None else [],
        "transitions": lst_transitions,
    })


def _coverage(n_index: int, str_started=k_started,
              str_through=k_ended) -> dict:
    return {
        "attempt_index": n_index,
        "started_at": str_started,
        "observed_through_at": str_through,
        "source": "runtime_control_log",
        "producer": {"component": "recorder-test", "version": "v1"},
    }


def _transition(n_index: int, str_at: str, str_mode: str) -> dict:
    return {
        "attempt_index": n_index,
        "at": str_at,
        "mode": str_mode,
        "source": "runtime_control_log",
    }


def _summary_rows(path_out: Path) -> list:
    return [json.loads(str_line)
            for str_line in (path_out / "episode_summaries.jsonl")
            .read_text("utf-8").splitlines()
            if str_line]


def _episode_report(js_report: dict, str_episode_id: str) -> dict:
    for js_episode in js_report["episodes"]:
        if js_episode["episode_id"] == str_episode_id:
            return js_episode
    raise AssertionError(f"missing episode {str_episode_id}: {js_report}")


# ---------------------------------------------------------------------------
# 真实样本 + 保存尝试
# ---------------------------------------------------------------------------

def test_saved_real_sample_projects_stable_facts_without_copy(tmp_path):
    if not k_sample.is_file():
        pytest.skip("缺少 data/episode_386.hdf5")
    str_digest = hashlib.sha256(k_sample.read_bytes()).hexdigest()

    path_attempts = _attempts(tmp_path / "attempts.json", [
        _attempt(1, raw_path=k_sample.name, raw_sha256=str_digest,
                 recorder_version="recorder-v0"),
    ])
    path_control = _control(
        tmp_path / "control.json",
        [_transition(1, k_started, "teleop")],
        [_coverage(1)])
    path_session = _write_json(tmp_path / "session.json",
                               _verified_session(episode_id=(
                                   "robot_007/batch-20261201-001/attempt-000001")))
    path_operator = _write_json(tmp_path / "operator.json", {
        "schema_version": 1,
        "results": [{
            "attempt_index": 1,
            "outcome": "failure",
            "outcome_source": "operator",
            "marked_by": "operator_001",
            "marked_at": k_marked,
            "failure_reasons": ["object not placed"],
        }],
    })
    path_out = tmp_path / "out"

    js_report = generate(path_out, path_attempts, path_control, path_session,
                         path_operator, k_repo_root / "data")

    assert js_report["valid"] is True, js_report
    js_row = _summary_rows(path_out)[0]
    assert js_row["episode_id"] == "robot_007/batch-20261201-001/attempt-000001"
    assert js_row["recording_status"] == "saved"
    assert js_row["raw_digest"] == str_digest
    assert js_row["raw_digest_status"] == "verified"
    # 录制器成功声明与操作员失败结果分离。
    assert js_row["result_raw"] == "success"
    assert js_row["outcome"] == "failure"
    assert js_row["outcome_source"] == "operator"
    assert js_row["deployment_ref"]["identity_status"] == "verified"
    assert js_row["control"]["coverage"] == "complete"
    assert js_row["control"]["mode"] == "teleop_only"
    assert js_row["control"]["whole_episode"] is True
    assert js_row["evidence_verification"]["status"] == "producer_declared"

    # 现有 §3.2 校验器直接消费摘要与元数据。
    norm, reasons = fb._check_common_record(
        js_row, "summary", False)
    assert reasons == []
    assert fb._check_episode_identity(norm, js_row["episode_id"]) == []
    path_metadata = path_out / "metadata/attempt-000001.json"
    js_metadata = json.loads(path_metadata.read_text("utf-8"))
    assert fb._check_metadata_schema(js_metadata) == []
    norm_meta, reasons = fb._check_common_record(js_metadata, "metadata", False)
    assert reasons == []
    assert fb._check_metadata_binding(
        js_metadata, norm_meta, js_row, norm, "metadata") == []

    # 证据文件摘要必须与 control.evidence_ref 一致。
    path_control_ev = path_out / "control/attempt-000001.jsonl"
    assert js_row["control"]["evidence_ref"]["sha256"] == \
        hashlib.sha256(path_control_ev.read_bytes()).hexdigest()

    # 不复制原始 HDF5：输出目录只有事实文件。
    assert not (path_out / k_sample.name).exists()
    assert hashlib.sha256(k_sample.read_bytes()).hexdigest() == str_digest

    # The exact recorder output flows into the downstream group/window diagnostic;
    # its producer declaration is not promoted to platform-confirmed or auto-recollection.
    js_aggregate = aggregate_feedback(
        [{"kind": "fixed_facts", "path": str(path_out), "ref": "real-episode-386"}],
        window_start="2026-12-01T00:00:00Z",
        window_end="2026-12-02T00:00:00Z",
    )
    assert js_aggregate["totals"]["outcome_counts"]["failure"] == 1
    assert js_aggregate["totals"]["trajectory"]["missing_full_attempts"] == 1
    assert js_aggregate["eligible_for_auto_recollection"] is False
    assert js_aggregate["platform_confirmed"] is False


def test_real_sample_via_cli_json_report(tmp_path):
    if not k_sample.is_file():
        pytest.skip("缺少 data/episode_386.hdf5")
    str_digest = hashlib.sha256(k_sample.read_bytes()).hexdigest()
    path_attempts = _attempts(tmp_path / "attempts.json", [
        _attempt(1, raw_path=k_sample.name, raw_sha256=str_digest),
    ])
    path_out = tmp_path / "out"
    n_exit = main([
        "--attempts", str(path_attempts),
        "--raw-root", str(k_repo_root / "data"),
        "--output", str(path_out),
        "--json",
    ])
    assert n_exit == 0
    assert _summary_rows(path_out)[0]["raw_digest"] == str_digest


# ---------------------------------------------------------------------------
# 未保存 / 缺失身份 / 部署身份
# ---------------------------------------------------------------------------

def test_unsaved_attempt_is_logs_only_and_never_fabricates_raw(tmp_path):
    path_attempts = _attempts(tmp_path / "attempts.json", [
        _attempt(2, "not_saved", result_raw=None, priority="urgent", events=[{
            "type": "recorder_error",
            "at": k_ended,
            "source": "runtime_log",
        }]),
    ])
    path_out = tmp_path / "out"
    js_report = generate(path_out, path_attempts)
    assert js_report["valid"] is True, js_report
    js_row = _summary_rows(path_out)[0]
    assert js_row["recording_status"] == "not_saved"
    assert js_row["outcome"] == "ambiguous"
    assert js_row["outcome_source"] is None
    assert js_row["raw_digest"] is None
    assert js_row["raw_digest_status"] == "absent"
    assert "raw_path" not in js_row
    assert (path_out / "logs/attempt-000002.jsonl").is_file()
    # 没有部署会话时显式 missing，不因此拒绝接收。
    assert js_row["deployment_ref"]["identity_status"] == "missing"
    assert js_row["deployment_ref"]["missing_reason"]


def test_missing_identity_is_rejected_explicitly(tmp_path):
    path_attempts = _write_json(tmp_path / "attempts.json", {
        "schema_version": 1,
        "attempts": [{
            "recording_status": "saved",
            "started_at": k_started,
            "ended_at": k_ended,
            "retention_expires_at": k_retention,
            "priority": "normal",
            "events": [],
        }],
    })
    path_out = tmp_path / "out"
    js_report = generate(path_out, path_attempts)
    assert js_report["valid"] is False
    assert any(js_issue["code"] == "INVALID_IDENTITY"
               for js_issue in js_report["issues"])
    assert not path_out.exists()


def test_global_session_is_not_used_as_verified(tmp_path):
    path_attempts = _attempts(tmp_path / "attempts.json", [_attempt(1)])
    path_session = _write_json(tmp_path / "session.json", _verified_session())
    path_out = tmp_path / "out"
    js_report = generate(path_out, path_attempts, path_session=path_session)
    assert js_report["valid"] is True, js_report
    js_row = _summary_rows(path_out)[0]
    assert js_row["deployment_ref"]["identity_status"] == "missing"
    assert "not_bound" in js_row["deployment_ref"]["missing_reason"]


def test_verified_session_must_be_bound_inside_attempt_time_range(tmp_path):
    path_attempts = _attempts(tmp_path / "attempts.json", [_attempt(1)])
    path_session = _write_json(tmp_path / "session.json", _verified_session(
        episode_id="robot_007/batch-20261201-001/attempt-000001",
        bound_at="2026-12-01T09:00:00Z"))
    js_report = generate(tmp_path / "out", path_attempts,
                         path_session=path_session)
    assert js_report["valid"] is False
    assert any("bound_at" in js_issue["message"]
               for js_issue in js_report["issues"])


def test_explicit_missing_deployment_identity_is_accepted(tmp_path):
    str_episode_id = "robot_007/batch-20261201-001/attempt-000001"
    path_attempts = _attempts(tmp_path / "attempts.json", [_attempt(1)])
    path_session = _write_json(tmp_path / "session.json", {
        "schema_version": 1,
        "episode_id": str_episode_id,
        "identity_status": "missing",
        "missing_reason": "legacy_record_without_runtime_session",
    })
    path_out = tmp_path / "out"
    js_report = generate(path_out, path_attempts, path_session=path_session)
    assert js_report["valid"] is True, js_report
    js_ref = _summary_rows(path_out)[0]["deployment_ref"]
    assert js_ref["identity_status"] == "missing"
    assert js_ref["missing_reason"] == "legacy_record_without_runtime_session"


def test_conflicting_verified_session_is_rejected(tmp_path):
    path_attempts = _attempts(tmp_path / "attempts.json", [_attempt(1)])
    js_broken = _verified_session(
        episode_id="robot_007/batch-20261201-001/attempt-000001")
    js_broken["runtime_id"] = None  # verified 声明缺字段即冲突，不降级。
    path_session = _write_json(tmp_path / "session.json", js_broken)
    js_report = generate(tmp_path / "out", path_attempts,
                         path_session=path_session)
    assert js_report["valid"] is False
    assert any(js_issue["code"] == "UNSUPPORTED_SESSION"
               for js_issue in js_report["issues"])


def test_session_for_other_attempt_is_not_reused(tmp_path):
    path_attempts = _attempts(tmp_path / "attempts.json", [_attempt(1)])
    path_session = _write_json(tmp_path / "session.json", _verified_session(
        episode_id="robot_007/batch-20261201-001/attempt-000002"))
    path_out = tmp_path / "out"
    js_report = generate(path_out, path_attempts, path_session=path_session)
    assert js_report["valid"] is True, js_report
    assert _summary_rows(path_out)[0]["deployment_ref"]["identity_status"] == "missing"


def test_pure_teleop_not_applicable_session_is_accepted(tmp_path):
    str_episode_id = "robot_007/batch-20261201-001/attempt-000001"
    path_attempts = _attempts(tmp_path / "attempts.json", [_attempt(1)])
    path_session = _write_json(tmp_path / "session.json", {
        "schema_version": 1,
        "episode_id": str_episode_id,
        "identity_status": "not_applicable",
    })
    path_out = tmp_path / "out"
    js_report = generate(path_out, path_attempts, path_session=path_session)
    assert js_report["valid"] is True, js_report
    js_row = _summary_rows(path_out)[0]
    assert js_row["deployment_ref"]["identity_status"] == "not_applicable"
    assert js_row["model_version"] is None
    assert js_row["model_sha256"] is None


# ---------------------------------------------------------------------------
# 控制覆盖与接管
# ---------------------------------------------------------------------------

def test_takeover_control_evidence_requires_explicit_coverage_span(tmp_path):
    path_attempts = _attempts(tmp_path / "attempts.json", [_attempt(1)])
    lst_transitions = [
        _transition(1, k_started, "teleop"),
        _transition(1, "2026-12-01T08:00:30Z", "autonomous"),
        _transition(1, "2026-12-01T08:00:40Z", "teleop"),
    ]
    path_control = _control(tmp_path / "control.json", lst_transitions,
                            [_coverage(1)])
    path_out = tmp_path / "out"
    js_report = generate(path_out, path_attempts, path_control=path_control)
    assert js_report["valid"] is True, js_report
    js_control = _summary_rows(path_out)[0]["control"]
    assert js_control["mode"] == "mixed"
    assert js_control["whole_episode"] is True
    assert js_control["autonomous_intervals"] == 1
    assert js_control["takeover_count"] == 1
    assert js_control["coverage_span"]["observed_through_at"] == k_ended


def test_transitions_without_coverage_span_never_claim_teleop_eligible(tmp_path):
    path_attempts = _attempts(tmp_path / "attempts.json", [_attempt(1)])
    path_control = _control(
        tmp_path / "control.json", [_transition(1, k_started, "teleop")])
    path_out = tmp_path / "out"
    js_report = generate(path_out, path_attempts, path_control=path_control)
    assert js_report["valid"] is True, js_report
    js_control = _summary_rows(path_out)[0]["control"]
    assert js_control["coverage"] == "unknown"
    assert js_control["whole_episode"] is False
    assert js_control["mode"] == "unknown"
    assert js_control["observed_mode"] == "teleop_only"


def test_coverage_span_not_reaching_episode_end_is_partial(tmp_path):
    path_attempts = _attempts(tmp_path / "attempts.json", [_attempt(1)])
    path_control = _control(
        tmp_path / "control.json",
        [_transition(1, k_started, "teleop")],
        [_coverage(1, str_through="2026-12-01T08:00:30Z")])
    path_out = tmp_path / "out"
    js_report = generate(path_out, path_attempts, path_control=path_control)
    assert js_report["valid"] is True, js_report
    js_control = _summary_rows(path_out)[0]["control"]
    assert js_control["coverage"] == "partial"
    assert js_control["whole_episode"] is False
    assert js_control["mode"] == "unknown"


def test_unsupported_control_mode_is_explicit_failure(tmp_path):
    path_attempts = _attempts(tmp_path / "attempts.json", [_attempt(1)])
    path_control = _write_json(tmp_path / "control.json", {
        "schema_version": 1,
        "coverage": [_coverage(1)],
        "transitions": [_transition(1, k_started, "human_override")],
    })
    js_report = generate(tmp_path / "out", path_attempts,
                         path_control=path_control)
    assert js_report["valid"] is False
    assert any(js_issue["code"] == "UNSUPPORTED_CONTROL_MODE"
               for js_issue in js_report["issues"])


# ---------------------------------------------------------------------------
# 操作员结果独立 / 录制器声明拒绝
# ---------------------------------------------------------------------------

def test_operator_result_independent_of_result_raw(tmp_path):
    path_attempts = _attempts(tmp_path / "attempts.json", [
        _attempt(1, result_raw="success"),
        _attempt(2, result_raw="success"),
    ])
    path_operator = _write_json(tmp_path / "operator.json", {
        "schema_version": 1,
        "results": [{
            "attempt_index": 1,
            "outcome": "partial_success",
            "outcome_source": "operator",
            "marked_by": "op1",
            "marked_at": k_marked,
        }],
    })
    path_out = tmp_path / "out"
    js_report = generate(path_out, path_attempts, path_operator=path_operator)
    assert js_report["valid"] is True, js_report
    map_rows = {js_row["attempt_index"]: js_row for js_row in _summary_rows(path_out)}
    assert map_rows[1]["result_raw"] == "success"
    assert map_rows[1]["outcome"] == "partial_success"
    assert map_rows[1]["outcome_source"] == "operator"
    # 未标记尝试仍是 ambiguous，不把录制器 success 当任务结果。
    assert map_rows[2]["result_raw"] == "success"
    assert map_rows[2]["outcome"] == "ambiguous"
    assert map_rows[2]["outcome_source"] is None


def test_recorder_supplied_operator_fields_are_rejected(tmp_path):
    path_attempts = _attempts(tmp_path / "attempts.json", [
        _attempt(1, outcome="success"),
    ])
    js_report = generate(tmp_path / "out", path_attempts)
    assert js_report["valid"] is False
    assert any(js_issue["code"] == "RECORDER_CLAIM_REJECTED"
               for js_issue in js_report["issues"])


# ---------------------------------------------------------------------------
# 重放 / 稳定身份 / 重复尝试
# ---------------------------------------------------------------------------

def test_replay_and_new_transfer_preserve_episode_ids(tmp_path):
    path_attempts = _attempts(tmp_path / "attempts.json", [
        _attempt(3, recording_status="not_saved", result_raw=None,
                 events=[{"type": "recorder_error", "at": k_ended,
                          "source": "runtime_log"}]),
    ])
    path_out_a = tmp_path / "out-a"
    path_out_b = tmp_path / "out-b"
    assert generate(path_out_a, path_attempts)["valid"] is True
    assert generate(path_out_b, path_attempts)["valid"] is True
    assert (path_out_a / "episode_summaries.jsonl").read_bytes() == \
        (path_out_b / "episode_summaries.jsonl").read_bytes()
    assert _summary_rows(path_out_a)[0]["episode_id"] == \
        "robot_007/batch-20261201-001/attempt-000003"


def test_explicit_episode_id_is_preserved(tmp_path):
    str_id = "robot_007/batch-20261201-001/attempt-000007"
    path_attempts = _attempts(tmp_path / "attempts.json", [
        _attempt(7, episode_id=str_id),
    ])
    path_out = tmp_path / "out"
    assert generate(path_out, path_attempts)["valid"] is True
    assert _summary_rows(path_out)[0]["episode_id"] == str_id


def test_duplicate_attempt_identity_is_rejected(tmp_path):
    path_attempts = _attempts(tmp_path / "attempts.json", [
        _attempt(1), _attempt(1),
    ])
    js_report = generate(tmp_path / "out", path_attempts)
    assert js_report["valid"] is False
    assert any(js_issue["code"] == "DUPLICATE_ATTEMPT"
               for js_issue in js_report["issues"])


# ---------------------------------------------------------------------------
# 与现有离线工具的消费关系
# ---------------------------------------------------------------------------

def test_adapter_output_is_consumed_by_feedback_pack(tmp_path):
    path_attempts = _attempts(tmp_path / "attempts.json", [
        _attempt(1, result_raw="success"),
        _attempt(2, "not_saved", result_raw=None, events=[{
            "type": "recorder_error", "at": k_ended, "source": "runtime_log",
        }]),
    ])
    path_control = _control(
        tmp_path / "control.json", [_transition(1, k_started, "teleop")],
        [_coverage(1)])
    path_operator = _write_json(tmp_path / "operator.json", {
        "schema_version": 1,
        "results": [{
            "attempt_index": 1, "outcome": "failure",
            "outcome_source": "operator", "marked_by": "op1",
            "marked_at": k_marked,
        }],
    })
    path_out = tmp_path / "out"
    js_report = generate(path_out, path_attempts, path_control=path_control,
                         path_operator=path_operator)
    assert js_report["valid"] is True, js_report

    # 测试里补一个小原始文件；适配器本身不复制任何原始 HDF5。
    path_source = tmp_path / "source"
    shutil.copytree(path_out, path_source)
    by_raw = b"\x89HDF\r\n\x1a\n" + b"small-raw"
    (path_source / "raw/attempt-000001.hdf5").parent.mkdir(parents=True)
    (path_source / "raw/attempt-000001.hdf5").write_bytes(by_raw)
    _write_json(path_source / "entries.json", {
        "schema_version": 1,
        "episodes": [
            {"episode_id": "robot_007/batch-20261201-001/attempt-000001",
             "metadata_path": "metadata/attempt-000001.json",
             "raw_path": "raw/attempt-000001.hdf5",
             "log_paths": []},
            {"episode_id": "robot_007/batch-20261201-001/attempt-000002",
             "metadata_path": None, "raw_path": None,
             "log_paths": ["logs/attempt-000002.jsonl"]},
        ],
    })
    js_pack = feedback_pack.pack_feedback(
        path_source, path_source / "entries.json", "transfer-recorder-001",
        "2026-12-01T09:00:00Z", tmp_path / "packed")
    assert js_pack["valid"] is True, js_pack
    map_modes = {js_episode["episode_id"]: js_episode["delivery_mode"]
                 for js_episode in js_pack["episodes"]}
    assert map_modes["robot_007/batch-20261201-001/attempt-000001"] == "full"
    assert map_modes["robot_007/batch-20261201-001/attempt-000002"] == "logs_only"


def test_collection_projection_descriptors_validate(tmp_path):
    js_task_ref = {"collection_task_id": "collect-demo-1", "revision": 1,
                   "sha256": "1" * 64}
    js_order_ref = {"execution_order_id": "collect-order-1", "revision": 1,
                    "sha256": "2" * 64}
    by_raw = b"\x89HDF\r\n\x1a\n" + b"collection-raw"
    (tmp_path / "raw").mkdir()
    (tmp_path / "raw/attempt-000001.hdf5").write_bytes(by_raw)
    path_attempts = _attempts(tmp_path / "attempts.json", [
        _attempt(1, task_id="pick_cup", scene_id="table_01",
                 instruction="grab cup", operator_id="op1",
                 raw_path="raw/attempt-000001.hdf5",
                 collection_task_ref=js_task_ref,
                 execution_order_ref=js_order_ref),
    ])
    path_control = _control(
        tmp_path / "control.json", [_transition(1, k_started, "teleop")],
        [_coverage(1)])
    path_out = tmp_path / "out"
    js_report = generate(path_out, path_attempts, path_control=path_control,
                         path_raw_root=tmp_path, b_collection=True)
    assert js_report["valid"] is True, js_report
    # 不复制原始 HDF5 到输出目录。
    assert not (path_out / "raw/attempt-000001.hdf5").exists()

    js_facts = json.loads((path_out / "facts.json").read_text("utf-8"))
    assert js_facts["schema_version"] == 1
    js_episode = js_facts["episodes"][0]
    assert js_episode["recording_status"] == "saved"
    assert js_episode["raw_path"] == "raw/attempt-000001.hdf5"
    by_control = (path_out / js_episode["control_path"]).read_bytes()
    map_files = {
        js_episode["raw_path"]: {
            "sha256": hashlib.sha256(by_raw).hexdigest(),
            "size_bytes": len(by_raw),
        },
        js_episode["control_path"]: {
            "sha256": hashlib.sha256(by_control).hexdigest(),
            "size_bytes": len(by_control),
        },
    }
    set_refs = collection_capture._validate_episode_semantics(
        path_out, js_episode, map_files, js_task_ref, js_order_ref)
    assert js_episode["attempt_path"] in set_refs
    assert js_episode["provenance_path"] in set_refs
    js_prov = json.loads((path_out / js_episode["provenance_path"])
                         .read_text("utf-8"))
    assert js_prov["control"]["verification"]["status"] == "producer_declared"
    assert js_prov["control"]["evidence_ref"]["sha256"] == \
        hashlib.sha256(by_control).hexdigest()


# ---------------------------------------------------------------------------
# 复用参数 / 命令入口
# ---------------------------------------------------------------------------

def test_add_arguments_and_cmd_entry_are_reusable(tmp_path):
    path_attempts = _attempts(tmp_path / "attempts.json", [_attempt(1)])
    path_out = tmp_path / "out"
    parser = argparse.ArgumentParser()
    add_recorder_facts_arguments(parser)
    args = parser.parse_args([
        "--attempts", str(path_attempts),
        "--output", str(path_out),
    ])
    assert args.attempts == str(path_attempts)
    assert args.collection is False
    assert cmd_recorder_facts(args) == 0
    assert (path_out / "episode_summaries.jsonl").is_file()


def test_missing_required_argument_is_cli_error(tmp_path):
    parser = argparse.ArgumentParser()
    add_recorder_facts_arguments(parser)
    with pytest.raises(SystemExit) as excinfo:
        parser.parse_args(["--output", str(tmp_path / "out")])
    assert excinfo.value.code == 2
