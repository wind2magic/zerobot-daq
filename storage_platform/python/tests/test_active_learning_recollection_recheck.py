"""AL recollection recheck regression: revocation keeps history, current stays unknown.

The flow is deliberately end-to-end:

- a quality-workflow episode is submitted, QC-passed, accepted, and evidence-confirmed
  with the AL group's task/scene identity;
- a real confirmed active-learning plan credits it as a new qualified recollection;
- the public review action revokes the approval without touching the frozen plan or
  the historical credit;
- ``kind=recollection_recheck`` appends an independent check that resolves the
  currently-unknown delivery to invalid while leaving ``qualified_count`` historical.

No files are rewritten and no backend-only action is used.
"""

from __future__ import annotations

import datetime as dt
import time
import types
import uuid

import pytest

import sp_server
from sp_client.client import StorageClient
from test_active_learning_workflow import (
    _PASSWORD,
    _fixture_evidence,
    _fixed_bundle,
    _get,
    _post,
    _session,
)
from test_quality_workflow import (
    _action,
    _complete_qc,
    _flow,
    _request,
    _review,
    _source,
    _submit,
)

sp_server.server_bin_or_skip()

_TASK = "pick_cup"
_SCENE = "table_01"
_DATA_PATH = "ds/data/chunk-000/file-000.parquet"


@pytest.fixture
def server(tmp_path_factory):
    path_root = tmp_path_factory.mktemp("al-recollection-recheck")
    str_project = sp_server.bootstrap_project("al-recheck-main", path_root)
    sp_server.bootstrap_user(
        "al-recheck-admin", _PASSWORD, [(str_project, True)], path_root, b_admin=True
    )
    sp_server.bootstrap_user(
        "al-recheck-reader", _PASSWORD, [(str_project, False)], path_root
    )
    str_token = sp_server.issue_token(str_project, path_root, b_write=True)
    proc, str_endpoint = sp_server.launch_distributed_server(
        path_root,
        map_extra_env={"WEB_LOGIN_RATE_LIMIT_COUNT": "1000"},
        str_log_tag="sp-al-recheck",
    )
    obj = types.SimpleNamespace(
        root=path_root, endpoint=str_endpoint, project=str_project, proc=proc,
        token=str_token,
    )
    obj.headers = _session(str_endpoint, "al-recheck-admin", str_project)
    obj.reader = _session(str_endpoint, "al-recheck-reader", str_project)
    _request(obj, "POST", "/v1/admin/features/quality-workflow", {})
    js_labels = _request(
        obj,
        "PUT",
        "/v1/annotation-labels",
        {"expected_revision": 0, "labels": [{"name": "抓住", "color": "#123456", "active": True}]},
    ).json()
    obj.label = js_labels["labels"][0]["label_id"]
    try:
        yield obj
    finally:
        sp_server.terminate(obj.proc)


def _parse_time(str_value):
    return dt.datetime.fromisoformat(str_value.replace("Z", "+00:00"))


def _format_time(value):
    return value.astimezone(dt.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")


def _started_at(str_confirmed_at):
    """Strictly after the confirmation instant, using real time when it is later."""
    n_confirmed = _parse_time(str_confirmed_at)
    n_start = max(dt.datetime.now(dt.timezone.utc), n_confirmed + dt.timedelta(seconds=1))
    return _format_time(n_start)


def _wait_for_command_after(str_started_at):
    """The server compares whole seconds and requires started < command second."""
    n_deadline = _parse_time(str_started_at) + dt.timedelta(seconds=1)
    n_delay = (n_deadline - dt.datetime.now(dt.timezone.utc)).total_seconds()
    if n_delay > 0:
        time.sleep(n_delay + 0.05)


def _raw_source(client, str_package, js_info):
    """Follow same-package annotation versions back to the original raw package."""
    for _ in range(4):
        js_source = js_info.opt_source
        assert isinstance(js_source, dict), js_info
        if js_source["package_id"] != str_package:
            return js_source
        js_info = client.get_version(str_package, int(js_source["version"]))
    raise AssertionError("转换来源链没有回到原始包")


def _plan(endpoint, headers, str_plan_id, n_revision=1):
    res = _get(endpoint, headers, f"plans/{str_plan_id}", revision=n_revision)
    assert res.status_code == 200, res.text
    return res.json()


def _evidence_with_identity(server, str_package, str_batch, *,
                            str_instruction="抓住杯子", str_instruction_english="Grasp the cup"):
    js_flow = _flow(server, str_package)
    return _action(server, str_package, "evidence-confirm", {"evidence": {
        "outcome": "success",
        "control_mode": "teleop_only",
        "control_evidence": [{
            "package_id": str_package,
            "version": js_flow["annotation_version"],
            "path": "control.json",
            "coverage": "whole_episode",
        }],
        "instruction": str_instruction,
        "instruction_english": str_instruction_english,
        "instruction_source": "operator-confirmed",
        "english_verified": True,
        "collection_batch_id": str_batch,
        "robot_id": "robot-one",
        "task_id": _TASK,
        "scene_id": _SCENE,
    }})


def test_revoked_approval_remains_credited_until_explicit_recheck(server, tmp_path):
    with StorageClient(
        server.endpoint,
        server.token,
        str_project=server.project,
        path_state_dir=tmp_path / "upload",
    ) as client:
        artifacts = _fixture_evidence(client, tmp_path / "al-bundles")

        def post(str_route, str_key, js_body, n_expected=201):
            res = _post(server.endpoint, server.headers, str_route, str_key, js_body)
            assert res.status_code == n_expected, (str_route, res.status_code, res.text)
            return res.json()

        report = post("feedback", "feedback", {
            "artifact": artifacts["evaluation-feedback.json"],
            "review_reason": "核对固定数据范围、模型与指标口径",
        })
        inventory = post("inventories", "inventory", {
            "artifact": artifacts["inventory.json"],
            "review_reason": "核对采集来源、训练消费清单及验证隔离",
        })
        assert inventory["selection_input"]["inventory_complete"] is True, inventory["record"]["gaps"]
        group = {
            "task_id": _TASK,
            "scene_id": _SCENE,
            "assessment": {"kind": "weak", "reason": "核对当前场景关节误差"},
            "priority_order": 1,
            "annotation_quota": 0,
            "recollection_target": 1,
        }
        draft = post("plans", "plan", {
            "expected_revision": 0,
            "inventory_id": inventory["inventory_id"],
            "feedback_refs": [{"feedback_id": report["feedback_id"], "revision": report["revision"]}],
            "groups": [group],
        })
        str_plan_id = draft["plan_id"]
        assert draft["groups"][0]["recollection_target"] == 1
        confirmed = post(f"plans/{str_plan_id}/confirm", "confirm", {
            "expected_revision": 1,
            "reason": "核对名单及固定条目，线下交接",
        }, n_expected=200)
        assert confirmed["status"] == "confirmed"
        str_confirmed_at = confirmed["confirmation"]["at"]
        str_started_at = _started_at(str_confirmed_at)

        # Build the real approved recording only after the plan is confirmed.
        str_package, n_source_version = _source(server, b_al_episode_map=True)
        _submit(server, str_package)
        _complete_qc(server, str_package)
        assert _review(server, str_package, "ACCEPT")["state"] == "APPROVED"
        str_batch = "batch-recheck-" + uuid.uuid4().hex[:12]
        _evidence_with_identity(server, str_package, str_batch)
        js_flow = _flow(server, str_package)
        assert js_flow["state"] == "APPROVED"
        assert js_flow["training"]["eligible"] is True
        n_annotation_version = int(js_flow["annotation_version"])

        # The attempt binds the actual raw package, annotation version and manifest.
        js_derived = client.get_version(str_package, n_annotation_version)
        assert js_derived.str_state == "PUBLISHED"
        assert n_annotation_version > n_source_version
        js_raw_source = _raw_source(client, str_package, js_derived)
        str_raw_package = js_raw_source["package_id"]
        n_raw_version = int(js_raw_source["version"])
        js_raw = client.get_version(str_raw_package, n_raw_version)
        js_raw_entry = next(item for item in js_raw.entries() if item["path"] == "episode_0.hdf5")
        str_raw_sha = js_raw_entry["sha256"]
        js_data_entry = next(item for item in js_derived.entries() if item["path"] == _DATA_PATH)
        str_data_sha = js_data_entry["sha256"]
        str_episode_id = "recheck-" + uuid.uuid4().hex

        js_control, _ = _fixed_bundle(client, tmp_path / "control-bundle", {
            "control/recheck.json": {"mode": "teleop_only", "coverage": "complete"},
        }, "control/recheck.json")
        js_provenance, _ = _fixed_bundle(client, tmp_path / "provenance-bundle", {
            "provenance/recheck.json": {
                "schema_version": 1,
                "episode_id": str_episode_id,
                "task_id": _TASK,
                "scene_id": _SCENE,
                "collection_batch_id": str_batch,
                "source_group_id": str_raw_sha,
                "started_at": str_started_at,
                "recording_status": "saved",
                "outcome": "success",
                "outcome_source": "operator",
                "marked_by": "recheck-operator",
                "marked_at": _format_time(dt.datetime.now(dt.timezone.utc)),
                "control": {
                    "mode": "teleop_only",
                    "coverage": "complete",
                    "autonomous_intervals": 0,
                    "takeover_count": 0,
                    "evidence_ref": js_control["control/recheck.json"],
                },
            },
        }, "provenance/recheck.json")
        js_attempt, _ = _fixed_bundle(client, tmp_path / "attempt-bundle", {
            "attempt.json": {
                "episode_id": str_episode_id,
                "task_id": _TASK,
                "scene_id": _SCENE,
                "collection_batch_id": str_batch,
                "source_group_id": str_raw_sha,
                "started_at": str_started_at,
                "original": {
                    "package_id": str_raw_package,
                    "version": n_raw_version,
                    "manifest_digest": js_raw.opt_manifest_digest,
                    "path": "episode_0.hdf5",
                    "sha256": str_raw_sha,
                },
                "derived": {
                    "package_id": str_package,
                    "version": n_annotation_version,
                    "manifest_digest": js_derived.opt_manifest_digest,
                    "path": _DATA_PATH,
                    "sha256": str_data_sha,
                    "episode_index": 0,
                    "data_entry_ref": {"path": _DATA_PATH, "sha256": str_data_sha},
                },
                "provenance_ref": js_provenance["provenance/recheck.json"],
            },
        }, "attempt.json")
        js_result, _ = _fixed_bundle(client, tmp_path / "result-bundle", {
            "result.json": {
                "schema_version": 1,
                "result_id": "recheck-result-" + uuid.uuid4().hex,
                "revision": 1,
                "plan_id": str_plan_id,
                "plan_revision": 1,
                "produced_by": "recheck-collector",
                "producer_version": "1",
                "produced_at": _format_time(dt.datetime.now(dt.timezone.utc)),
                "task_id": _TASK,
                "scene_id": _SCENE,
                "collection_batch_id": str_batch,
                "collection_task_ref": {
                    "collection_task_id": "recheck-task-1",
                    "revision": 1,
                    "sha256": "d" * 64,
                },
                "execution_order_refs": [],
                "subsequent_feedback_refs": [],
                "episodes": [{
                    "episode_id": str_episode_id,
                    "recording_status": "saved",
                    "operator_outcome": "success",
                    "qualification": "qualified",
                    "episode_evidence_ref": js_attempt["attempt.json"],
                }],
            },
        }, "result.json")

        _wait_for_command_after(str_started_at)
        js_record = post(f"plans/{str_plan_id}/records", "record-recollection", {
            "expected_revision": 1,
            "kind": "recollection",
            "reason": "收到可核验的新复采交付",
            "artifact": js_result["result.json"],
        }, n_expected=200)
        assert js_record["kind"] == "recollection"
        assert js_record["counts_toward_target"] is True
        arr_credited = js_record["credit"]["credited"]
        assert len(arr_credited) == 1
        assert arr_credited[0]["episode_id"] == str_episode_id
        assert arr_credited[0]["source_group_id"] == str_raw_sha
        assert arr_credited[0]["collection_batch_id"] == str_batch
        n_credited_seq = int(js_record["record_seq"])

        js_before = _plan(server.endpoint, server.reader, str_plan_id)
        arr_before_records = js_before["records"]
        assert len(arr_before_records) == 1 and arr_before_records[0]["seq"] == n_credited_seq
        js_progress = js_before["recollection_progress"][0]
        assert js_progress["qualified_count"] == 1
        assert js_progress["historical_qualified_count"] == 1
        assert js_progress["current_valid_count"] == 1
        assert js_progress["current_invalid_count"] == 0
        assert js_progress["current_unknown_count"] == 0
        assert js_progress["current_remaining_target"] == 0

        # Pending review is not a definitive revocation and must remain unknown after recheck.
        assert _review(server, str_package, "ESCALATE")["state"] == "NEEDS_CONFIRMATION"
        js_unknown = _plan(server.endpoint, server.reader, str_plan_id)
        js_progress = js_unknown["recollection_progress"][0]
        assert js_progress["qualified_count"] == 1
        assert js_progress["historical_qualified_count"] == 1
        assert js_progress["current_valid_count"] == 0
        assert js_progress["current_invalid_count"] == 0
        assert js_progress["current_unknown_count"] == 1
        assert js_progress["current_remaining_target"] is None
        assert js_progress["remaining_target"] is None

        str_records_route = f"plans/{str_plan_id}/records"
        js_recheck = post(str_records_route, "recheck", {
            "kind": "recollection_recheck",
            "expected_revision": 1,
            "record_seq": n_credited_seq,
            "reason": "复核待确认状态不得误判为失效",
        }, n_expected=200)
        assert js_recheck["kind"] == "recollection_recheck"
        assert js_recheck["target_record_seq"] == n_credited_seq
        assert js_recheck["counts_toward_target"] is False
        assert js_recheck["record_seq"] > n_credited_seq
        assert [js_check["status"] for js_check in js_recheck["checks"]] == ["unknown"]
        assert js_recheck["checks"][0]["episode_id"] == str_episode_id
        assert js_recheck["checks"][0]["source_group_id"] == str_raw_sha
        js_after_pending_recheck = _plan(server.endpoint, server.reader, str_plan_id)
        js_pending_progress = js_after_pending_recheck["recollection_progress"][0]
        assert js_pending_progress["current_valid_count"] == 0
        assert js_pending_progress["current_invalid_count"] == 0
        assert js_pending_progress["current_unknown_count"] == 1
        assert js_pending_progress["remaining_target"] is None

        # A public, authoritative rejection moves the source flow to QUARANTINED. A new
        # append-only recheck can now record a definitive invalidation.
        assert _review(server, str_package, "REJECT_DATA")["state"] == "QUARANTINED"
        js_unknown_after_rejection = _plan(server.endpoint, server.reader, str_plan_id)
        js_rejected_progress = js_unknown_after_rejection["recollection_progress"][0]
        assert js_rejected_progress["current_invalid_count"] == 0
        assert js_rejected_progress["current_unknown_count"] == 1
        js_invalid_recheck = post(str_records_route, "recheck-invalid", {
            "kind": "recollection_recheck",
            "expected_revision": 1,
            "record_seq": n_credited_seq,
            "reason": "已隔离拒绝的来源复核为当前失效",
        }, n_expected=200)
        assert [js_check["status"] for js_check in js_invalid_recheck["checks"]] == ["invalid"]

        js_after = _plan(server.endpoint, server.reader, str_plan_id)
        js_progress = js_after["recollection_progress"][0]
        assert js_progress["qualified_count"] == 1
        assert js_progress["historical_qualified_count"] == 1
        assert js_progress["current_valid_count"] == 0
        assert js_progress["current_invalid_count"] == 1
        assert js_progress["current_unknown_count"] == 0
        assert js_progress["current_remaining_target"] == 1
        assert js_progress["remaining_target"] == 1
        assert js_progress["historical_remaining_target"] == 0
        arr_after_records = js_after["records"]
        assert len(arr_after_records) == len(arr_before_records) + 2
        assert arr_after_records[:len(arr_before_records)] == arr_before_records
        assert arr_after_records[-2]["seq"] == js_recheck["record_seq"]
        assert arr_after_records[-2]["checks"][0]["status"] == "unknown"
        js_appended = arr_after_records[-1]
        assert js_appended["seq"] == js_invalid_recheck["record_seq"]
        assert js_appended["kind"] == "recollection_recheck"
        assert js_appended["target_record_seq"] == n_credited_seq
        assert js_appended["counts_toward_target"] is False
        for str_field in ("plan_id", "revision", "status", "confirmed_revision", "selection_digest",
                          "inventory_id", "groups", "events"):
            assert js_after[str_field] == js_before[str_field], str_field

        res_reader = _post(server.endpoint, server.reader, str_records_route,
                           "reader-recheck", {
                               "kind": "recollection_recheck",
                               "expected_revision": 1,
                               "record_seq": n_credited_seq,
                               "reason": "只读会话不能复核",
                           })
        assert res_reader.status_code == 403, res_reader.text

        res_replay = _post(server.endpoint, server.headers, str_records_route, "recheck-invalid", {
            "kind": "recollection_recheck",
            "expected_revision": 1,
            "record_seq": n_credited_seq,
            "reason": "已隔离拒绝的来源复核为当前失效",
        })
        assert res_replay.status_code == 200, res_replay.text
        assert res_replay.json() == js_invalid_recheck
        js_replayed = _plan(server.endpoint, server.reader, str_plan_id)
        assert js_replayed["records"] == arr_after_records

        res_export = _get(server.endpoint, server.reader,
                          f"plans/{str_plan_id}/export", revision=1)
        assert res_export.status_code == 200, res_export.text
        js_export = res_export.json()
        assert js_export["recollection_progress"] == js_after["recollection_progress"]
        assert js_export["records"] == js_after["records"]
        assert js_export["plan"]["groups"] == js_before["groups"]

    # Restart proves the recheck record and read-side resolution are durable.
    sp_server.terminate(server.proc)
    server.proc, server.endpoint = sp_server.launch_distributed_server(
        server.root, str_log_tag="sp-al-recheck-restart"
    )
    server.headers = _session(server.endpoint, "al-recheck-admin", server.project)
    js_restored = _plan(server.endpoint, server.headers, str_plan_id)
    assert js_restored["recollection_progress"] == js_after["recollection_progress"]
    assert js_restored["records"] == js_after["records"]
    assert js_restored["events"] == js_before["events"]
