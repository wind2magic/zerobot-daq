"""Collection-task -> active-learning plan feedback HTTP end-to-end test.

The CT/AL wire is confirmed for these surfaces:

- an optional CT source ``{"kind": "active_learning", "plan_ref": ...}`` with
  the exact canonical confirmed AL plan SHA;
- ``GET /v1/collection-tasks/{id}/closures/{closure_id}/plan-feedback/template?batch_id=...``
  returns ``artifact`` (the publishable AL JSON) plus CT/plan references;
- ``POST /v1/collection-tasks/{id}/closures/{closure_id}/plan-feedback``
  with ``{"batch_id", "artifact", "reason"}`` stages the AL feedback; the
  response carries ``record_seq`` directly;
- ``GET`` on the same ``.../plan-feedback`` path with ``batch_id`` returns the
  receipt.

The POST intentionally carries no expected version because the closure is
immutable. The test keeps the AL ledger, changed closure/batch/plan-digest,
cross-project, and AL recheck checks in one deterministic flow.
"""

from __future__ import annotations

import hashlib
import json
from types import SimpleNamespace
from uuid import uuid4

import pytest
import requests

import sp_server
from sp_client.client import StorageClient
from test_active_learning_recollection_recheck import (
    _evidence_with_identity,
    _plan,
    _raw_source,
    _started_at,
    _wait_for_command_after,
)
from test_active_learning_workflow import (
    _PASSWORD,
    _fixture_evidence,
    _fixed_bundle,
    _post as _al_post,
    _session,
)
from test_collection_tasks import (
    _ASSIGNMENT,
    _DEMAND,
    _act,
    _attempt,
    _get as _ct_get,
)
from test_quality_workflow import (
    _complete_qc,
    _flow,
    _request,
    _review,
    _source,
    _submit,
)

sp_server.server_bin_or_skip()

_CT_ROUTE = "/v1/collection-tasks"
_TASK = "pick_cup"
_SCENE = "table_01"
_DATA_PATH = "ds/data/chunk-000/file-000.parquet"


@pytest.fixture
def server(tmp_path):
    str_project = sp_server.bootstrap_project("collection-feedback-main", tmp_path)
    str_other = sp_server.bootstrap_project("collection-feedback-other", tmp_path)
    sp_server.bootstrap_user(
        "collection-feedback-admin",
        _PASSWORD,
        [(str_project, True), (str_other, True)],
        tmp_path,
        b_admin=True,
    )
    sp_server.bootstrap_user(
        "collection-feedback-reader", _PASSWORD, [(str_project, False)], tmp_path
    )
    str_token = sp_server.issue_token(str_project, tmp_path, b_write=True)
    proc, str_endpoint = sp_server.launch_distributed_server(
        tmp_path,
        map_extra_env={"WEB_LOGIN_RATE_LIMIT_COUNT": "1000"},
        str_log_tag="sp-collection-feedback",
    )
    try:
        obj = SimpleNamespace(
            root=tmp_path,
            endpoint=str_endpoint,
            project=str_project,
            proc=proc,
            token=str_token,
        )
        obj.headers = _session(str_endpoint, "collection-feedback-admin", str_project)
        obj.reader = _session(str_endpoint, "collection-feedback-reader", str_project)
        obj.other = _session(str_endpoint, "collection-feedback-admin", str_other)
        _request(obj, "POST", "/v1/admin/features/quality-workflow", {})
        obj.label = _request(
            obj,
            "PUT",
            "/v1/annotation-labels",
            {
                "expected_revision": 0,
                "labels": [{"name": "抓住", "color": "#123456", "active": True}],
            },
        ).json()["labels"][0]["label_id"]
        yield obj
    finally:
        sp_server.terminate(proc)


def _al_write(server, str_route, str_key, js_body, n_status):
    res = _al_post(server.endpoint, server.headers, str_route, str_key, js_body)
    assert res.status_code == n_status, (str_route, res.status_code, res.text)
    return res.json()


def _plan_body_sha(js_plan_response):
    """Canonical SHA of the immutable plan revision body (drop response-only status)."""
    js_body = {key: value for key, value in js_plan_response.items() if key != "status"}
    by_canonical = json.dumps(
        js_body, sort_keys=True, separators=(",", ":"), ensure_ascii=False
    ).encode("utf-8")
    return hashlib.sha256(by_canonical).hexdigest()


def _prepare_confirmed_plan(server, client, path_root):
    """Build one confirmed AL plan with a single positive recollection group."""
    artifacts = _fixture_evidence(client, path_root / "al-bundles")
    report = _al_write(
        server,
        "feedback",
        "feedback",
        {
            "artifact": artifacts["evaluation-feedback.json"],
            "review_reason": "核对固定数据范围、模型与指标口径",
        },
        201,
    )
    assert report["plannable"] is True, report
    inventory = _al_write(
        server,
        "inventories",
        "inventory",
        {
            "artifact": artifacts["inventory.json"],
            "review_reason": "核对采集来源、训练消费清单及验证隔离",
        },
        201,
    )
    assert inventory["selection_input"]["inventory_complete"] is True, inventory["record"]["gaps"]
    assert inventory["selection_input"]["isolation_complete"] is True, inventory["record"]["gaps"]
    assert inventory["selection_input"]["usage_complete"] is True, inventory["record"]["gaps"]

    group = {
        "task_id": _TASK,
        "scene_id": _SCENE,
        "assessment": {"kind": "weak", "reason": "核对当前场景关节误差"},
        "priority_order": 1,
        "annotation_quota": 0,
        "recollection_target": 1,
    }
    payload = {
        "expected_revision": 0,
        "inventory_id": inventory["inventory_id"],
        "feedback_refs": [
            {"feedback_id": report["feedback_id"], "revision": report["revision"]}
        ],
        "groups": [group],
    }
    draft = _al_write(server, "plans", "plan", payload, 201)
    str_plan_id = draft["plan_id"]
    assert draft["status"] == "draft"
    assert draft["groups"][0]["recollection_target"] == 1
    confirmed = _al_write(
        server,
        f"plans/{str_plan_id}/confirm",
        "confirm",
        {"expected_revision": 1, "reason": "核对名单及固定条目，线下交接"},
        200,
    )
    assert confirmed["status"] == "confirmed"

    # The canonical GET projection is the only accepted source of plan_ref.
    projection = _plan(server.endpoint, server.headers, str_plan_id, 1)
    assert projection["status"] == "confirmed"
    assert projection["revision_confirmed"] is True
    plan_ref = projection.get("plan_ref")
    assert isinstance(plan_ref, dict), projection
    assert plan_ref["plan_id"] == str_plan_id
    assert int(plan_ref["revision"]) == 1
    assert len(plan_ref["sha256"]) == 64
    assert _plan_body_sha(draft) == plan_ref["sha256"], (
        "plan_ref must be the canonical immutable revision-body SHA"
    )
    return str_plan_id, plan_ref, payload, confirmed["confirmation"]["at"]


def _create_ct(server, str_key, *, source=None, task_id=None, scene_id=None):
    js_body = dict(_DEMAND)
    if task_id is not None:
        js_body["task_id"] = task_id
    if scene_id is not None:
        js_body["scene_id"] = scene_id
    if source is not None:
        js_body["source"] = source
    return requests.post(
        server.endpoint + _CT_ROUTE,
        headers={**server.headers, "Idempotency-Key": str_key},
        json=js_body,
        timeout=30,
    )


def _looks_like_unwired_source(res):
    try:
        js_error = res.json().get("error", {})
    except ValueError:
        return False
    str_text = f"{js_error.get('code', '')} {js_error.get('message', '')}".lower()
    return "source" in str_text and any(
        marker in str_text
        for marker in ("unknown", "unsupported", "未知", "不支持", "不受支持")
    )


def _create_sourced_task(server, str_key, source):
    res = _create_ct(server, str_key, source=source)
    assert res.status_code not in (404, 405, 501), (
        f"collection task source route is not wired: HTTP {res.status_code}: {res.text}"
    )
    assert not (res.status_code == 400 and _looks_like_unwired_source(res)), (
        f"collection task source is not wired: HTTP {res.status_code}: {res.text}"
    )
    assert res.status_code == 201, (res.status_code, res.text)
    return res.json()


def _assign_sourced_task(server, str_key, source):
    task = _create_sourced_task(server, str_key, source)
    confirmed = _act(server, task, "confirm")
    return _act(server, confirmed, "orders", **_ASSIGNMENT)


def _artifact_doc(client, path_root, str_name, js_document):
    full, _ = _fixed_bundle(
        client, path_root / str_name, {"evidence.json": js_document}, "evidence.json"
    )
    return full["evidence.json"]


def _admit_episode(server, client, task, path_root, str_batch, str_confirmed_at, *,
                   str_instruction_english="Grasp the cup", opt_raw_pin=None,
                   b_close=True):
    """Publish raw/converted/QC-approved evidence and admit one fixed attempt."""
    order = task["orders"][0]
    str_order = order["execution_order_id"]
    str_package, _ = _source(server, b_al_episode_map=True, opt_raw_pin=opt_raw_pin)
    _submit(server, str_package)
    _complete_qc(server, str_package)
    assert _review(server, str_package, "ACCEPT")["state"] == "APPROVED"
    _evidence_with_identity(server, str_package, str_batch,
                            str_instruction=task["instruction"],
                            str_instruction_english=str_instruction_english)

    js_flow = _flow(server, str_package)
    assert js_flow["training"]["eligible"] is True
    n_annotation_version = int(js_flow["annotation_version"])
    js_derived = client.get_version(str_package, n_annotation_version)
    assert js_derived.str_state == "PUBLISHED"
    js_raw_source = _raw_source(client, str_package, js_derived)
    str_raw_package = js_raw_source["package_id"]
    n_raw_version = int(js_raw_source["version"])
    js_raw = client.get_version(str_raw_package, n_raw_version)
    js_raw_entry = next(row for row in js_raw.entries() if row["path"] == "episode_0.hdf5")
    str_raw_sha = js_raw_entry["sha256"]
    js_data_entry = next(row for row in js_derived.entries() if row["path"] == _DATA_PATH)
    str_data_sha = js_data_entry["sha256"]

    str_episode_id = "feedback-episode-" + uuid4().hex[:12]
    facts = _attempt(task, order, str_episode_id, str_batch)
    facts["started_at"] = _started_at(str_confirmed_at)
    _wait_for_command_after(facts["started_at"])
    js_control = _artifact_doc(
        client,
        path_root,
        "control-bundle",
        {"mode": "teleop_only", "coverage": "complete"},
    )
    provenance = {
        **facts,
        "source_group_id": str_raw_sha,
        "outcome": "success",
        "outcome_source": "operator",
        "marked_by": order["operator_id"],
        "marked_at": facts["started_at"],
        "control": {
            "mode": "teleop_only",
            "coverage": "complete",
            "autonomous_intervals": 0,
            "takeover_count": 0,
            "evidence_ref": js_control,
        },
    }
    js_provenance = _artifact_doc(client, path_root, "provenance-bundle", provenance)
    doc = {
        **facts,
        "source_group_id": str_raw_sha,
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
        "provenance_ref": js_provenance,
    }
    js_attempt = _artifact_doc(client, path_root, "attempt-bundle", doc)
    task = _act(
        server,
        task,
        "episodes",
        execution_order_id=str_order,
        artifact=js_attempt,
    )
    assert task["counts"]["qualified_count"] == 1, task["episodes"]
    assert task["target_met"] is bool(task["counts"]["target_count"] <= 1), task["episodes"]
    assert task["status"] == "in_progress"

    task = _act(
        server,
        task,
        "dispositions",
        execution_order_id=str_order,
        disposition="reported_done",
        reason="收到本轮结束报告",
    )
    if not b_close:
        return task, facts, None
    task = _act(server, task, "close", reason="核对固定验收名单后结项")
    assert task["status"] == "completed"
    assert len(task["closures"]) == 1
    return task, facts, task["closures"][0]


def _template(server, str_task_id, str_closure_id, str_batch, headers=None):
    return requests.get(
        f"{server.endpoint}{_CT_ROUTE}/{str_task_id}/closures/{str_closure_id}"
        "/plan-feedback/template",
        headers=server.headers if headers is None else headers,
        params={"batch_id": str_batch},
        timeout=30,
    )


def _feedback(
    server,
    str_task_id,
    str_closure_id,
    str_key,
    js_body,
    headers=None,
):
    return requests.post(
        f"{server.endpoint}{_CT_ROUTE}/{str_task_id}/closures/{str_closure_id}"
        "/plan-feedback",
        headers={
            **(server.headers if headers is None else headers),
            "Idempotency-Key": str_key,
        },
        json=js_body,
        timeout=30,
    )


def _receipt(server, str_task_id, str_closure_id, str_batch, headers=None):
    return requests.get(
        f"{server.endpoint}{_CT_ROUTE}/{str_task_id}/closures/{str_closure_id}"
        "/plan-feedback",
        headers=server.headers if headers is None else headers,
        params={"batch_id": str_batch},
        timeout=30,
    )


def test_collection_plan_feedback_http_flow(server, tmp_path):
    with StorageClient(
        server.endpoint,
        server.token,
        str_project=server.project,
        path_state_dir=tmp_path / "uploads",
    ) as client:
        str_plan_id, plan_ref, plan_payload, str_confirmed_at = _prepare_confirmed_plan(
            server, client, tmp_path
        )
        assert _plan(server.endpoint, server.reader, str_plan_id, 1)[
            "recollection_progress"
        ][0]["historical_qualified_count"] == 0

        # Sourced CT must echo the exact canonical plan identity from the GET projection.
        source = {"kind": "active_learning", "plan_ref": plan_ref}
        task = _assign_sourced_task(server, "sourced-feedback-task", source)
        task_detail = _ct_get(server, f"/{task['collection_task_id']}")
        assert task_detail["source"]["kind"] == "active_learning"
        js_echo_ref = task_detail["source"]["plan_ref"]
        assert js_echo_ref.get("plan_id") == str_plan_id
        assert int(js_echo_ref.get("revision", 0)) == 1
        assert js_echo_ref.get("sha256") == plan_ref["sha256"]

        str_batch = "collection-batch-" + uuid4().hex[:12]
        task, facts, closure = _admit_episode(
            server, client, task, tmp_path, str_batch, str_confirmed_at
        )
        str_closure_id = closure["closure_id"]
        assert closure["counts"]["qualified_count"] == 1

        # Template returns the publishable AL JSON in `.artifact` plus CT/plan refs.
        template = _template(server, task["collection_task_id"], str_closure_id, str_batch)
        assert template.status_code == 200, template.text
        js_template = template.json()
        js_artifact = js_template.get("artifact")
        assert isinstance(js_artifact, dict), js_template
        assert js_template.get("collection_task_id") == task["collection_task_id"], js_template
        assert js_template.get("closure_id") == str_closure_id, js_template
        assert js_template.get("batch_id") == str_batch, js_template
        js_template_plan_ref = js_template.get("plan_ref")
        assert isinstance(js_template_plan_ref, dict), js_template
        assert js_template_plan_ref.get("plan_id") == str_plan_id, js_template
        assert int(js_template_plan_ref.get("revision", 0)) == 1, js_template
        assert js_template_plan_ref.get("sha256") == plan_ref["sha256"], js_template
        artifact_bytes = json.dumps(
            js_artifact, sort_keys=True, separators=(",", ":"), ensure_ascii=False
        ).encode("utf-8")
        full, _ = _fixed_bundle(
            client,
            tmp_path / "plan-feedback-template",
            {"plan-feedback.json": artifact_bytes},
            "plan-feedback.json",
        )
        artifact = full["plan-feedback.json"]
        js_body = {
            "batch_id": str_batch,
            "artifact": artifact,
            "reason": "按不可变结项批次回填主动学习复采结果",
        }

        _wait_for_command_after(facts["started_at"])
        first = _feedback(
            server,
            task["collection_task_id"],
            str_closure_id,
            "plan-feedback-first",
            js_body,
        )
        assert first.status_code in (200, 201), first.text
        js_first = first.json()
        assert "record_seq" in js_first, js_first
        n_record_seq = int(js_first["record_seq"])

        receipt = _receipt(
            server, task["collection_task_id"], str_closure_id, str_batch
        )
        assert receipt.status_code == 200, receipt.text
        js_receipt = receipt.json()
        assert int(js_receipt["record_seq"]) == n_record_seq, js_receipt
        if "plan_id" in js_receipt:
            assert js_receipt["plan_id"] == str_plan_id, js_receipt
        if "revision" in js_receipt:
            assert int(js_receipt["revision"]) == 1, js_receipt
        if "batch_id" in js_receipt:
            assert js_receipt["batch_id"] == str_batch, js_receipt
        if "closure_id" in js_receipt:
            assert js_receipt["closure_id"] == str_closure_id, js_receipt

        js_after_first = _plan(server.endpoint, server.reader, str_plan_id, 1)
        js_progress = js_after_first["recollection_progress"][0]
        assert js_progress["historical_qualified_count"] == 1, js_progress
        assert js_progress["qualified_count"] == 1, js_progress
        js_record = next(
            record
            for record in js_after_first["records"]
            if int(record.get("seq", 0)) == n_record_seq
        )
        assert js_record["counts_toward_target"] is True, js_record
        assert len(js_record["credit"]["credited"]) == 1, js_record
        credited = js_record["credit"]["credited"][0]
        assert credited["episode_id"] == facts["episode_id"]
        assert credited["collection_batch_id"] == str_batch
        origin = js_record.get("collection_feedback_origin")
        assert isinstance(origin, dict), js_record
        assert origin["collection_task_id"] == task["collection_task_id"]
        assert int(origin["collection_task_revision"]) == int(task.get("revision", 1))
        assert origin["closure_id"] == str_closure_id
        assert origin["collection_batch_id"] == str_batch

        # New HTTP idempotency key must replay the same AL record sequence.
        replay = _feedback(
            server,
            task["collection_task_id"],
            str_closure_id,
            "plan-feedback-replay",
            js_body,
        )
        assert replay.status_code in (200, 201), replay.text
        js_replay = replay.json()
        assert "record_seq" in js_replay, js_replay
        assert int(js_replay["record_seq"]) == n_record_seq, js_replay
        replay_receipt = _receipt(
            server, task["collection_task_id"], str_closure_id, str_batch
        )
        assert replay_receipt.status_code == 200, replay_receipt.text
        assert int(replay_receipt.json()["record_seq"]) == n_record_seq
        js_after_replay = _plan(server.endpoint, server.reader, str_plan_id, 1)
        assert js_after_replay["recollection_progress"][0][
            "historical_qualified_count"
        ] == 1
        assert len(
            [r for r in js_after_replay["records"] if r.get("kind") == "recollection"]
        ) == 1

        # Changed closure/batch and malformed source plan identity must reject.
        assert _template(
            server,
            task["collection_task_id"],
            str_closure_id + "0",
            str_batch,
        ).status_code in (400, 404, 409, 422)
        assert _template(
            server,
            task["collection_task_id"],
            str_closure_id,
            "other-batch",
        ).status_code in (400, 404, 409, 422)
        assert _feedback(
            server,
            task["collection_task_id"],
            str_closure_id,
            "plan-feedback-wrong-batch",
            {**js_body, "batch_id": "other-batch"},
        ).status_code in (400, 404, 409, 422)
        assert _receipt(
            server,
            task["collection_task_id"],
            str_closure_id,
            "other-batch",
        ).status_code in (400, 404, 409, 422)
        assert _feedback(
            server,
            task["collection_task_id"],
            str_closure_id + "0",
            "plan-feedback-wrong-closure",
            js_body,
        ).status_code in (400, 404, 409, 422)
        forged_ref = {**plan_ref, "sha256": "0" * 64}
        forged = _create_ct(
            server,
            "plan-feedback-forged-digest",
            source={"kind": "active_learning", "plan_ref": forged_ref},
        )
        assert forged.status_code in (400, 404, 409, 422), forged.text

        # Draft plan may not be a collection source even with a structurally valid ref.
        draft = _al_write(server, "plans", "draft-source-negative", plan_payload, 201)
        draft_ref = {
            "plan_id": draft["plan_id"],
            "revision": 1,
            "sha256": _plan_body_sha(draft),
        }
        draft_source = _create_ct(
            server,
            "plan-feedback-draft-source",
            source={"kind": "active_learning", "plan_ref": draft_ref},
        )
        assert draft_source.status_code in (400, 404, 409, 422), draft_source.text

        group_mismatch = _create_ct(
            server,
            "plan-feedback-group-mismatch",
            source=source,
            task_id="other_task",
            scene_id="other_scene",
        )
        assert group_mismatch.status_code in (400, 404, 409, 422), group_mismatch.text

        # Cross-project access is denied by project scoping.
        other_template = _template(
            server,
            task["collection_task_id"],
            str_closure_id,
            str_batch,
            headers=server.other,
        )
        assert other_template.status_code in (403, 404), other_template.text
        other_feedback = _feedback(
            server,
            task["collection_task_id"],
            str_closure_id,
            "plan-feedback-other-project",
            js_body,
            headers=server.other,
        )
        assert other_feedback.status_code in (403, 404), other_feedback.text
        other_receipt = _receipt(
            server,
            task["collection_task_id"],
            str_closure_id,
            str_batch,
            headers=server.other,
        )
        assert other_receipt.status_code in (403, 404), other_receipt.text
        other_plan = requests.get(
            f"{server.endpoint}/v1/active-learning/plans/{str_plan_id}",
            headers=server.other,
            params={"revision": 1},
            timeout=15,
        )
        assert other_plan.status_code in (403, 404), other_plan.text
        assert _plan(server.endpoint, server.reader, str_plan_id, 1)[
            "recollection_progress"
        ][0]["historical_qualified_count"] == 1

        # Existing AL recheck must see the staged CT-origin record by its AL seq.
        recheck = _al_post(
            server.endpoint,
            server.headers,
            f"plans/{str_plan_id}/records",
            "plan-feedback-recheck",
            {
                "kind": "recollection_recheck",
                "expected_revision": 1,
                "record_seq": n_record_seq,
                "reason": "复核由结项批次生成的历史入账",
            },
        )
        assert recheck.status_code == 200, (recheck.status_code, recheck.text)
        js_recheck = recheck.json()
        assert js_recheck["kind"] == "recollection_recheck"
        assert int(js_recheck["target_record_seq"]) == n_record_seq
        assert js_recheck["counts_toward_target"] is False
        assert len(js_recheck["checks"]) == 1
        js_final = _plan(server.endpoint, server.reader, str_plan_id, 1)
        js_final_progress = js_final["recollection_progress"][0]
        assert js_final_progress["historical_qualified_count"] == 1
        assert (
            js_final_progress["current_valid_count"]
            + js_final_progress["current_invalid_count"]
            + js_final_progress["current_unknown_count"]
            == 1
        )

        # A later HTTP retry after the AL recheck changed current status must still
        # return the original feedback record sequence, not append another ledger row.
        after_recheck = _feedback(
            server,
            task["collection_task_id"],
            str_closure_id,
            "plan-feedback-after-recheck",
            js_body,
        )
        assert after_recheck.status_code in (200, 201), after_recheck.text
        assert int(after_recheck.json()["record_seq"]) == n_record_seq
