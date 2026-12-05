"""Real HTTP coverage for collection attribution differences (cv20)."""

from __future__ import annotations

import hashlib
import json
from uuid import uuid4

import pytest
import requests

from sp_client.client import StorageClient
from test_active_learning_recollection_recheck import (
    _evidence_with_identity,
    _raw_source,
    _started_at,
    _wait_for_command_after,
)
from test_active_learning_workflow import _PASSWORD, _fixed_bundle
from test_collection_handover import _issue, _publish_return
import test_collection_plan_feedback as plan_feedback
from test_collection_plan_feedback import (
    _admit_episode,
    _assign_sourced_task,
    _prepare_confirmed_plan,
)
from test_collection_tasks import _act, _assignment, _attempt, _get, _post, server
from test_quality_workflow import _complete_qc, _flow, _review, _source, _submit

_ROUTE = "/v1/collection-tasks"


def _bytes(doc):
    return (json.dumps(doc, ensure_ascii=False, sort_keys=True) + "\n").encode()


def _sha(data):
    return hashlib.sha256(data).hexdigest()


def _effective_credited(js_episode):
    js_effective = js_episode.get("attribution_effective")
    if isinstance(js_effective, bool):
        return js_effective
    if isinstance(js_effective, dict):
        return js_effective.get("credited") is True
    return None


def _post_difference(server, task, body, *, n_status=200, str_key=None, headers=None):
    return _post(server, f"/{task['collection_task_id']}/assignment-differences",
                 body, n_status=n_status, str_key=str_key, headers=headers)


def _post_correction(server, task, body, *, n_status=200, str_key=None):
    return _post(server, f"/{task['collection_task_id']}/attribution-corrections",
                 body, n_status=n_status, str_key=str_key)


def _register_episode(server, tmp_path, task, order, episode_id,
                      batch="attribution-batch", opt_attempt=None):
    attempt = opt_attempt or _attempt(task, order, episode_id, batch,
                                      str_status="not_saved")
    with StorageClient(server.endpoint, server.token, str_project=server.project,
                       path_state_dir=tmp_path / f"{episode_id}-upload") as client:
        artifact = _fixed_bundle(client, tmp_path / f"{episode_id}-evidence",
                                 {"evidence.json": attempt}, "evidence.json")[0]["evidence.json"]
        return _act(server, task, "episodes",
                    execution_order_id=order["execution_order_id"], artifact=artifact)


def test_registered_episode_hold_idempotency_predecessor_and_list(server, tmp_path):
    capability = _get(server, "/capability")
    assert capability["attribution_enabled"] is True
    assert capability["attribution_resolve_enabled"] is True

    task = _assignment(server, "attribution-registered")
    order = task["orders"][0]
    stable_attempt = _attempt(task, order, "attribution-episode",
                              "attribution-batch", str_status="not_saved")
    task = _register_episode(server, tmp_path, task, order, "attribution-episode",
                             opt_attempt=stable_attempt)
    counts_before = task["counts"]
    subject = {"kind": "registered_episode_pin", "episode_id": "attribution-episode"}
    body = {
        "expected_state_version": task["state_version"],
        "record_id": "attribution-hold-1",
        "subject": subject,
        "review": {"decision": "hold", "reason": "人工核对归属，暂不调整计数"},
    }
    receipt = _post_difference(server, task, body, str_key="attribution-hold-1")
    assert receipt["event"]["record_id"] == "attribution-hold-1"
    assert receipt["event"]["review"]["decision"] == "hold"
    assert receipt["state_version"] >= task["state_version"]
    assert receipt.get("affects_counts") in (None, False)

    current = _get(server, f"/{task['collection_task_id']}")
    assert current["counts"] == counts_before

    # Same record identity with a stale CAS and a fresh HTTP idempotency key is
    # an idempotent return of the immutable event, not a version conflict.
    replay = _post_difference(server, task, {
        **body,
        "expected_state_version": 1,
    }, str_key="attribution-hold-1-retry")
    assert replay["event"]["record_id"] == "attribution-hold-1"
    assert _get(server, f"/{task['collection_task_id']}")["counts"] == counts_before
    assert replay["event"]["subject"]["artifact"]["package_id"], \
        "registered subject 必须暴露 authoritative artifact pin"

    conflict = _post_difference(server, task, {
        **body,
        "review": {"decision": "hold", "reason": "不同内容"},
    }, n_status=409, str_key="attribution-hold-1-conflict")
    assert conflict["error"]["code"]

    predecessor = _post_difference(server, task, {
        "expected_state_version": receipt["state_version"],
        "record_id": "attribution-hold-2",
        "supersedes_record_id": "attribution-hold-1",
        "subject": subject,
        "review": {"decision": "no_credit", "reason": "维持不计入当前目标"},
    }, str_key="attribution-hold-2")
    assert predecessor["event"]["record_id"] == "attribution-hold-2"
    assert (predecessor["event"].get("supersedes_record_id") == "attribution-hold-1"
            or predecessor.get("supersedes_record_id") == "attribution-hold-1")
    assert _get(server, f"/{task['collection_task_id']}")["counts"] == counts_before

    page = _get(server, f"/{task['collection_task_id']}/assignment-differences", limit=1)
    assert page["items"]
    assert page["issuer"]
    assert isinstance(page["has_more"], bool)
    assert page["authoritative_watermark"]
    duplicate_limit = requests.get(
        f"{server.endpoint}{_ROUTE}/{task['collection_task_id']}/assignment-differences",
        headers=server.reader, params=[("limit", "1"), ("limit", "1")], timeout=15)
    assert duplicate_limit.status_code == 400, duplicate_limit.text
    _get(server, f"/{task['collection_task_id']}/assignment-differences",
         unknown=1, n_status=400)
    if page.get("next_cursor"):
        _get(server, f"/{task['collection_task_id']}/assignment-differences",
             cursor=page["next_cursor"], n_status=400)
        _post_difference(server, task, {
            "expected_state_version": predecessor["state_version"],
            "record_id": "attribution-hold-3",
            "supersedes_record_id": "attribution-hold-2",
            "subject": subject,
            "review": {"decision": "hold", "reason": "推进水位"},
        }, str_key="attribution-hold-3")
        stale = _get(server, f"/{task['collection_task_id']}/assignment-differences",
                     cursor=page["next_cursor"],
                     expected_watermark=page["authoritative_watermark"], n_status=409)
        assert stale["error"]["code"]

    _get(server, f"/{task['collection_task_id']}/assignment-differences",
         headers=server.other, n_status=404)

    login = requests.post(f"{server.endpoint}/v1/auth/login", timeout=15, json={
        "username": "collection-writer", "password": _PASSWORD, "client": "browser",
    })
    assert login.status_code == 200, login.text
    cookie = {"Cookie": login.headers["Set-Cookie"].split(";", 1)[0]}
    selection = requests.post(f"{server.endpoint}/v1/auth/project", timeout=15,
                              headers={**cookie, "X-CSRF-Token": login.json()["csrf_token"]},
                              json={"project_id": server.project})
    assert selection.status_code == 200, selection.text
    csrf = requests.post(
        f"{server.endpoint}{_ROUTE}/{task['collection_task_id']}/assignment-differences",
        headers=cookie, timeout=15, json={
            **body,
            "expected_state_version": predecessor["state_version"],
            "record_id": "attribution-csrf",
        })
    assert csrf.status_code == 403, csrf.text
    assert csrf.json()["error"]["code"] == "csrf_failed"

    # Manual register may repin the same episode/source to a different descriptor.
    # Replaying the old record_id must not return the old overlay: the authoritative
    # artifact pin is part of the event content digest.
    current = _get(server, f"/{task['collection_task_id']}")
    repinned = _register_episode(server, tmp_path, current, order, "attribution-episode",
                                 opt_attempt=stable_attempt)
    repin_conflict = _post_difference(server, repinned, {
        **body,
        "expected_state_version": repinned["state_version"],
    }, n_status=409, str_key="attribution-hold-1-repin")
    assert repin_conflict["error"]["code"] == "content_conflict"


def test_attribution_rejects_overrides_and_bad_review_shapes(server):
    task = _assignment(server, "attribution-shape")
    base = {
        "expected_state_version": task["state_version"],
        "record_id": "attribution-shape-1",
        "subject": {"kind": "registered_episode_pin", "episode_id": "shape-episode"},
        "review": {"decision": "hold", "reason": "人工核对"},
    }
    _post_difference(server, task, {**base, "actual": {"qualified": 1}}, n_status=400)
    _post_difference(server, task, {
        **base,
        "review": {"decision": "hold", "reason": "人工核对",
                   "resolved_task_ref": task["ref"]},
    }, n_status=400)
    _post_difference(server, task, {
        **base,
        "review": {"decision": "resolve", "reason": "人工核对"},
    }, n_status=400)
    _post_difference(server, task, {**base, "record_id": "bad id with space"},
                     n_status=400)


def test_unresolved_subject_and_resolve_gate(server, tmp_path):
    task = _assignment(server, "attribution-unresolved")
    order = task["orders"][0]
    _post_difference(server, task, {
        "expected_state_version": task["state_version"],
        "record_id": "attribution-missing-subject",
        "subject": {"kind": "registered_episode_pin", "episode_id": "not-registered"},
        "review": {"decision": "hold", "reason": "人工核对"},
    }, n_status=404)
    task = _register_episode(server, tmp_path, task, order, "attribution-resolve-subject")
    error = _post_difference(server, task, {
        "expected_state_version": task["state_version"],
        "record_id": "attribution-resolve-gate",
        "subject": {"kind": "registered_episode_pin",
                    "episode_id": "attribution-resolve-subject"},
        "review": {
            "decision": "resolve",
            "reason": "准备跨版本等效纠正",
            "resolved_task_ref": task["ref"],
            "resolved_order_ref": order["ref"],
            "credit_task_ref": task["ref"],
        },
    }, n_status=409)
    assert error["error"]["code"] == "attribution_resolve_not_enabled"


def test_resolve_same_task_equivalent_staged(server, tmp_path):
    capability = _get(server, "/capability")
    # Server now advertises cv21 resolve/credit after the real overlay recheck
    # wire landed; the direct correction route must match that capability.
    assert capability["attribution_resolve_enabled"] is True

    captured_sources = []
    orig_source = plan_feedback._source

    def capture_source(*args, **kwargs):
        result = orig_source(*args, **kwargs)
        captured_sources.append(result[0])
        return result

    with StorageClient(server.endpoint, server.token, str_project=server.project,
                       path_state_dir=tmp_path / "attribution-equivalent-upload") as client:
        _plan_id, plan_ref, _payload, confirmed_at = _prepare_confirmed_plan(
            server, client, tmp_path / "attribution-plan")
        task = _assign_sourced_task(
            server, "attribution-equivalent",
            {"kind": "active_learning", "plan_ref": plan_ref})
        plan_feedback._source = capture_source
        try:
            task, facts, closure = _admit_episode(
                server, client, task, tmp_path / "attribution-equivalent",
                "attribution-batch", confirmed_at)
        finally:
            plan_feedback._source = orig_source
    assert captured_sources and _flow(server, captured_sources[0])["state"] == "APPROVED"
    source_package = captured_sources[0]
    order = task["orders"][0]
    episode_id = facts["episode_id"]
    closure_id = closure["closure_id"]
    closure_url = (f"{server.endpoint}{_ROUTE}/{task['collection_task_id']}"
                   f"/closures/{closure_id}/export")
    first_export = requests.get(closure_url, headers=server.reader, timeout=15)
    assert first_export.status_code == 200, first_export.text

    task = _act(server, task, "reopen", reason="目标变更，安排跨版本等效归属")
    revised = _post(server, f"/{task['collection_task_id']}/revisions", {
        "expected_state_version": task["state_version"],
        "reason": "只调整目标数量，执行范围不变",
        "target_count": 2,
    })
    assert revised["revision"] == 2
    r1_current = _get(server, f"/{task['collection_task_id']}")
    activated = _post(
        server, f"/{task['collection_task_id']}/revisions/2/activate",
        {"expected_state_version": r1_current["state_version"], "reason": "启用等效目标修订"})
    assert activated["revision"] == 2
    r2 = _get(server, f"/{task['collection_task_id']}")
    assert r2["counts"]["qualified_count"] == 0
    r1 = _get(server, f"/{task['collection_task_id']}", revision=1)
    assert r1["counts"]["qualified_count"] == 1

    subject = {"kind": "registered_episode_pin", "episode_id": episode_id}
    reviewed = _post_correction(server, r2, {
        "expected_state_version": r2["state_version"],
        "record_id": "attribution-equivalent-resolve",
        "subject": subject,
        "review": {
            "decision": "resolve",
            "reason": "同一任务范围仅目标数量变化，保留原实际执行归属",
            "resolved_task_ref": r1["ref"],
            "resolved_order_ref": order["ref"],
            "credit_task_ref": r2["ref"],
        },
    }, str_key="attribution-equivalent-resolve")
    assert reviewed["event"]["review"]["decision"] == "resolve"
    assert reviewed["event"]["review"]["credit_task_ref"] == r2["ref"]
    assert reviewed["event"]["review"]["resolved_task_ref"] == r1["ref"]
    assert reviewed["event"]["review"]["resolved_order_ref"] == order["ref"]

    r2_after = _get(server, f"/{task['collection_task_id']}")
    r1_after = _get(server, f"/{task['collection_task_id']}", revision=1)
    assert r2_after["counts"]["qualified_count"] == 1
    assert r1_after["counts"]["qualified_count"] == 1
    assert r1_after["orders"][0]["reported_attempt_count"] is None
    assert r1_after["orders"][0]["robot_id"] == order["robot_id"]
    assert requests.get(closure_url, headers=server.reader, timeout=15).content == \
        first_export.content

    # Replaying the same immutable record with a fresh HTTP key must not add a
    # second credit or event.
    replay = _post_correction(server, r2, {
        "expected_state_version": 1,
        "record_id": "attribution-equivalent-resolve",
        "subject": subject,
        "review": {
            "decision": "resolve",
            "reason": "同一任务范围仅目标数量变化，保留原实际执行归属",
            "resolved_task_ref": r1["ref"],
            "resolved_order_ref": order["ref"],
            "credit_task_ref": r2["ref"],
        },
    }, str_key="attribution-equivalent-resolve-retry")
    assert replay["event"]["record_id"] == "attribution-equivalent-resolve"
    assert _get(server, f"/{task['collection_task_id']}")["counts"]["qualified_count"] == 1

    # Fresh QC initially passed; rejecting that exact source must invalidate the
    # current credit on the next task read (Leader prepare + deterministic guard).
    assert _review(server, source_package, "REJECT_DATA")["state"] == "QUARANTINED"
    r2_rejected = _get(server, f"/{task['collection_task_id']}")
    rejected_row = next(row for row in r2_rejected["episodes"]
                        if row["episode_id"] == episode_id)
    assert rejected_row["attribution_current"]["record_id"] == \
        "attribution-equivalent-resolve"
    assert rejected_row["attribution_current"]["status"] == "resolved"
    assert rejected_row["attribution_current"]["decision"] == "resolve"
    assert rejected_row["attribution_current"]["credit_task_ref"] == r2["ref"]
    assert _effective_credited(rejected_row) is False
    assert r2_rejected["counts"]["qualified_count"] == 0
    assert r2_rejected["counts"]["rejected_count"] == 1

    refreshed = _act(server, r2_rejected, "refresh")
    assert refreshed["counts"]["qualified_count"] == 0
    assert refreshed["counts"]["rejected_count"] == 1
    close_error = _act(server, refreshed, "close", n_status=409,
                       reason="信用已失效，不能沿用旧合格数结项")
    assert close_error["error"]["code"]
    assert requests.get(closure_url, headers=server.reader, timeout=15).content == \
        first_export.content

    # Same raw/robot evidence cannot be re-attributed with a different source
    # claim; the raw pin is immutable.
    _post_correction(server, refreshed, {
        "expected_state_version": refreshed["state_version"],
        "record_id": "attribution-wrong-source",
        "subject": {"kind": "registered_episode_pin", "episode_id": episode_id,
                    "source_group_id": "f" * 64},
        "review": {"decision": "hold", "reason": "错误来源声明"},
    }, n_status=404)

    # Revocation supersedes the current decision only; the historical closure
    # export remains byte-stable and no extra credit is produced.
    revoked = _post_correction(server, refreshed, {
        "expected_state_version": refreshed["state_version"],
        "record_id": "attribution-equivalent-revoke",
        "supersedes_record_id": "attribution-equivalent-resolve",
        "subject": subject,
        "review": {"decision": "no_credit", "reason": "撤销当前归属信用"},
    }, str_key="attribution-equivalent-revoke")
    assert revoked["event"]["review"]["decision"] == "no_credit"
    assert _get(server, f"/{task['collection_task_id']}")["counts"]["qualified_count"] == 0
    assert requests.get(closure_url, headers=server.reader, timeout=15).content == \
        first_export.content


def test_manual_target_only_resolve_requires_pinned_basis(server, tmp_path):
    task = _assignment(server, "attribution-manual-basis")
    order = task["orders"][0]
    with StorageClient(server.endpoint, server.token, str_project=server.project,
                       path_state_dir=tmp_path / "attribution-manual-basis-upload") as client:
        task, facts, _closure = _admit_episode(
            server, client, task, tmp_path / "attribution-manual-basis",
            "attribution-manual-basis-batch", "2026-01-01T00:00:00Z")
    task = _act(server, task, "reopen", reason="目标变更，验证人工来源等效边界")
    revised = _post(server, f"/{task['collection_task_id']}/revisions", {
        "expected_state_version": task["state_version"],
        "reason": "只调整目标数量，执行范围不变",
        "target_count": 2,
    })
    assert revised["revision"] == 2
    r1_current = _get(server, f"/{task['collection_task_id']}")
    activated = _post(
        server, f"/{task['collection_task_id']}/revisions/2/activate",
        {"expected_state_version": r1_current["state_version"],
         "reason": "启用目标修订"})
    assert activated["revision"] == 2
    r2 = _get(server, f"/{task['collection_task_id']}")
    r1 = _get(server, f"/{task['collection_task_id']}", revision=1)
    counts_before = r2["counts"]

    # A manual task has no verified context_mapping_ref/acceptance pin, so equal
    # labels across r1/r2 cannot establish target-only equivalence.
    rejected = _post_correction(server, r2, {
        "expected_state_version": r2["state_version"],
        "record_id": "attribution-manual-basis-resolve",
        "subject": {"kind": "registered_episode_pin",
                    "episode_id": facts["episode_id"]},
        "review": {
            "decision": "resolve",
            "reason": "人工来源仅有相同标签，不能声明跨版本等效",
            "resolved_task_ref": r1["ref"],
            "resolved_order_ref": order["ref"],
            "credit_task_ref": r2["ref"],
        },
    }, n_status=409)
    assert rejected["error"]["code"] == "equivalence_basis_missing"
    assert _get(server, f"/{task['collection_task_id']}")["counts"] == counts_before
    assert _get(server, f"/{task['collection_task_id']}", revision=1)["ref"] == r1["ref"]


def test_late_receipt_item_hold_is_audit_only(server, tmp_path):
    task = _assignment(server, "attribution-receipt")
    order = task["orders"][0]
    outbound = _issue(server, task, order, "attribution-outbound")
    task = _act(server, task, "dispositions",
                execution_order_id=order["execution_order_id"],
                disposition="cancel_unconfirmed", reason="取消未确认，保留迟到回执")
    attempt = _attempt(task, order, "attribution-late-episode", "attribution-batch",
                       str_status="not_saved")
    with StorageClient(server.endpoint, server.token, str_project=server.project,
                       path_state_dir=tmp_path / "attribution-receipt-upload") as client:
        artifact = _publish_return(client, tmp_path / "attribution-return",
                                   outbound, "attribution-return", [attempt])
        receipt = _post(server, f"/{task['collection_task_id']}/returns",
                        {"artifact": artifact})
    assert receipt["items"][0]["status"] == "rejected"
    current = _get(server, f"/{task['collection_task_id']}")
    counts_before = current["counts"]
    item_sha = _sha(_bytes(attempt))

    response = _post_difference(server, current, {
        "expected_state_version": current["state_version"],
        "record_id": "attribution-receipt-hold",
        "subject": {
            "kind": "receipt_item",
            "transfer_id": "attribution-return",
            "episode_id": "attribution-late-episode",
            "item_sha256": item_sha,
        },
        "review": {"decision": "hold", "reason": "人工核对迟到回执归属"},
    }, str_key="attribution-receipt-hold")
    assert response["event"]["record_id"] == "attribution-receipt-hold"
    assert response["event"]["review"]["decision"] == "hold"
    assert response.get("affects_counts") in (None, False)
    assert _get(server, f"/{task['collection_task_id']}")["counts"] == counts_before


def _qualified_attempt(server, client, task, order, path_root, str_batch, str_confirmed_at):
    """Publish raw/converted/QC-approved evidence and return a saved attempt doc.

    Mirrors ``_admit_episode`` but stops before task disposition/closure so the
    attempt can be returned through a real issue/return cycle. The evidence is
    pinned to the explicitly supplied ``order`` (which may differ from the
    order the return transfer was issued under).
    """
    str_order = order["execution_order_id"]
    str_package, _ = _source(server, b_al_episode_map=True)
    _submit(server, str_package)
    _complete_qc(server, str_package)
    assert _review(server, str_package, "ACCEPT")["state"] == "APPROVED"
    _evidence_with_identity(server, str_package, str_batch)

    js_flow = _flow(server, str_package)
    assert js_flow["training"]["eligible"] is True
    n_annotation_version = int(js_flow["annotation_version"])
    js_derived = client.get_version(str_package, n_annotation_version)
    js_raw_source = _raw_source(client, str_package, js_derived)
    str_raw_package = js_raw_source["package_id"]
    n_raw_version = int(js_raw_source["version"])
    js_raw = client.get_version(str_raw_package, n_raw_version)
    js_raw_entry = next(
        row for row in js_raw.entries() if row["path"] == "episode_0.hdf5"
    )
    str_raw_sha = js_raw_entry["sha256"]
    js_data_entry = next(
        row for row in js_derived.entries() if row["path"] == plan_feedback._DATA_PATH
    )
    str_data_sha = js_data_entry["sha256"]

    str_episode_id = "receipt-episode-" + uuid4().hex[:12]
    facts = _attempt(task, order, str_episode_id, str_batch)
    facts["started_at"] = _started_at(str_confirmed_at)
    _wait_for_command_after(facts["started_at"])
    js_control = plan_feedback._artifact_doc(
        client,
        path_root,
        "receipt-control-bundle",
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
    js_provenance = plan_feedback._artifact_doc(
        client, path_root, "receipt-provenance-bundle", provenance
    )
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
            "path": plan_feedback._DATA_PATH,
            "sha256": str_data_sha,
            "episode_index": 0,
            "data_entry_ref": {
                "path": plan_feedback._DATA_PATH,
                "sha256": str_data_sha,
            },
        },
        "provenance_ref": js_provenance,
    }
    return facts, doc


def test_receipt_item_resolve_uses_verified_evidence_pin(server, tmp_path):
    """A receipt item is resolved by its server-verified evidence pins.

    The return is issued under r1 and arrives after the task moved to r2. The
    transfer's reported task/order therefore stays r1 even though r2 is the
    current "appropriate-looking" revision; the fixed descriptor/provenance
    pins are also r1. Resolve must use those pins (not the reported metadata or
    a guessed revision) and must not rewrite the immutable original report. A
    ref that merely exists in the revision view is rejected with
    ``support_pin_missing`` instead of being silently accepted.
    """
    capability = _get(server, "/capability")
    assert capability["attribution_resolve_enabled"] is True
    assert capability["attribution_receipt_resolve_enabled"] is True

    with StorageClient(
        server.endpoint,
        server.token,
        str_project=server.project,
        path_state_dir=tmp_path / "attribution-receipt-resolve-upload",
    ) as client:
        _plan_id, plan_ref, _payload, confirmed_at = _prepare_confirmed_plan(
            server, client, tmp_path / "attribution-receipt-plan"
        )
        task = _assign_sourced_task(
            server,
            "attribution-receipt-resolve",
            {"kind": "active_learning", "plan_ref": plan_ref},
        )
        order = task["orders"][0]
        outbound = _issue(server, task, order, "attribution-receipt-outbound")
        facts, attempt = _qualified_attempt(
            server,
            client,
            task,
            order,
            tmp_path / "attribution-receipt-resolve",
            "attribution-receipt-batch",
            confirmed_at,
        )
        # Move the task to r2 before the late return arrives. The return is
        # issued under r1, so the transfer's reported task/order must stay r1
        # even though r2 is the "appropriate-looking" current revision; the
        # fixed descriptor/provenance pins are also r1.
        revised = _post(
            server,
            f"/{task['collection_task_id']}/revisions",
            {
                "expected_state_version": task["state_version"],
                "reason": "只调整目标数量，执行范围不变",
                "target_count": 2,
            },
        )
        assert revised["revision"] == 2
        current = _get(server, f"/{task['collection_task_id']}")
        activated = _post(
            server,
            f"/{task['collection_task_id']}/revisions/2/activate",
            {
                "expected_state_version": current["state_version"],
                "reason": "启用等效目标修订",
            },
        )
        assert activated["revision"] == 2
        artifact = _publish_return(
            client,
            tmp_path / "attribution-receipt-return",
            outbound,
            "attribution-receipt-return",
            [attempt],
        )

    receipt = _post(
        server,
        f"/{task['collection_task_id']}/returns",
        {"artifact": artifact},
        str_key="attribution-receipt-return",
    )
    assert receipt["items"][0]["status"] == "accepted", receipt
    r2 = _get(server, f"/{task['collection_task_id']}")
    r1 = _get(server, f"/{task['collection_task_id']}", revision=1)
    assert r2["counts"]["qualified_count"] == 0
    assert r1["counts"]["qualified_count"] == 1
    episode_id = facts["episode_id"]
    item_sha = _sha(_bytes(attempt))

    subject = {
        "kind": "receipt_item",
        "transfer_id": "attribution-receipt-return",
        "episode_id": episode_id,
        "item_sha256": item_sha,
    }

    # A structurally valid ref that is not the evidence pin must not be guessed.
    rejected = _post_correction(
        server,
        r2,
        {
            "expected_state_version": r2["state_version"],
            "record_id": "attribution-receipt-wrong-pin",
            "subject": subject,
            "review": {
                "decision": "resolve",
                "reason": "不能用修订视图里的其他引用替代证据 pin",
                "resolved_task_ref": r2["ref"],
                "resolved_order_ref": order["ref"],
                "credit_task_ref": r2["ref"],
            },
        },
        n_status=409,
        str_key="attribution-receipt-wrong-pin",
    )
    assert rejected["error"]["code"] == "support_pin_missing", rejected
    current = _get(server, f"/{task['collection_task_id']}")
    assert current["counts"]["qualified_count"] == 0
    assert _get(server, f"/{task['collection_task_id']}", revision=1)["counts"][
        "qualified_count"
    ] == 1
    version_before = current["state_version"]

    # The evidence pin is valid, but credit may only target the current active
    # revision. A historical credit must not write even when resolved is exact.
    historical = _post_correction(
        server,
        r2,
        {
            "expected_state_version": r2["state_version"],
            "record_id": "attribution-receipt-historical-credit",
            "subject": subject,
            "review": {
                "decision": "resolve",
                "reason": "历史版本不能作为 credit 目标",
                "resolved_task_ref": r1["ref"],
                "resolved_order_ref": order["ref"],
                "credit_task_ref": r1["ref"],
            },
        },
        n_status=409,
        str_key="attribution-receipt-historical-credit",
    )
    assert historical["error"]["code"] == "attribution_resolve_not_enabled", historical
    unchanged = _get(server, f"/{task['collection_task_id']}")
    assert unchanged["state_version"] == version_before
    assert unchanged["counts"]["qualified_count"] == 0

    reviewed = _post_correction(
        server,
        r2,
        {
            "expected_state_version": r2["state_version"],
            "record_id": "attribution-receipt-resolve",
            "subject": subject,
            "review": {
                "decision": "resolve",
                "reason": "回执证据 pin 与原始执行单精确一致",
                "resolved_task_ref": r1["ref"],
                "resolved_order_ref": order["ref"],
                "credit_task_ref": r2["ref"],
            },
        },
        str_key="attribution-receipt-resolve",
    )
    assert reviewed["event"]["review"]["decision"] == "resolve"
    assert reviewed["event"]["review"]["resolved_task_ref"] == r1["ref"]
    assert reviewed["event"]["review"]["credit_task_ref"] == r2["ref"]
    after = _get(server, f"/{task['collection_task_id']}")
    assert after["counts"]["qualified_count"] == 1


def test_receipt_item_resolve_uses_actual_order_not_reported(server, tmp_path):
    """A receipt rejects under outbound A but its evidence proves actual order B."""
    capability = _get(server, "/capability")
    assert capability["attribution_receipt_resolve_enabled"] is True

    with StorageClient(
        server.endpoint,
        server.token,
        str_project=server.project,
        path_state_dir=tmp_path / "attribution-mismatch-upload",
    ) as client:
        _plan_id, plan_ref, _payload, confirmed_at = _prepare_confirmed_plan(
            server, client, tmp_path / "attribution-mismatch-plan"
        )
        task = _assign_sourced_task(
            server,
            "attribution-mismatch",
            {"kind": "active_learning", "plan_ref": plan_ref},
        )
        order_a = task["orders"][0]
        task = _act(
            server,
            task,
            "orders",
            operator_id=order_a["operator_id"],
            robot_id=order_a["robot_id"],
            allocated_count=1,
        )
        order_b = next(
            row
            for row in task["orders"]
            if row["execution_order_id"] != order_a["execution_order_id"]
        )
        outbound_a = _issue(server, task, order_a, "attribution-mismatch-outbound-a")
        facts, attempt_b = _qualified_attempt(
            server,
            client,
            task,
            order_b,
            tmp_path / "attribution-mismatch",
            "attribution-mismatch-batch",
            confirmed_at,
        )
        artifact = _publish_return(
            client,
            tmp_path / "attribution-mismatch-return",
            outbound_a,
            "attribution-mismatch-return",
            [attempt_b],
        )

    receipt = _post(
        server,
        f"/{task['collection_task_id']}/returns",
        {"artifact": artifact},
        str_key="attribution-mismatch-return",
    )
    item = next(row for row in receipt["items"] if row["episode_id"] == facts["episode_id"])
    assert item["status"] in ("conflict", "rejected"), receipt
    assert item["code"] == "reference_mismatch", receipt
    receipt_before = _get(
        server, f"/{task['collection_task_id']}/returns/attribution-mismatch-return"
    )
    task = _get(server, f"/{task['collection_task_id']}")
    assert task["counts"]["qualified_count"] == 0
    # A same-r1 credit only works after the task enters the revision model;
    # activate a sourced, management-only r2 target after the return.
    revised = _post(
        server,
        f"/{task['collection_task_id']}/revisions",
        {
            "expected_state_version": task["state_version"],
            "reason": "只调整目标数量，执行范围不变",
            "target_count": 2,
        },
    )
    assert revised["revision"] == 2
    current = _get(server, f"/{task['collection_task_id']}")
    activated = _post(
        server,
        f"/{task['collection_task_id']}/revisions/2/activate",
        {
            "expected_state_version": current["state_version"],
            "reason": "启用等效目标修订",
        },
    )
    assert activated["revision"] == 2
    r2 = _get(server, f"/{task['collection_task_id']}")
    r1 = _get(server, f"/{task['collection_task_id']}", revision=1)
    subject = {
        "kind": "receipt_item",
        "transfer_id": "attribution-mismatch-return",
        "episode_id": facts["episode_id"],
        "item_sha256": _sha(_bytes(attempt_b)),
    }

    # A is a real issued ref for this task but not the actual evidence order.
    rejected_a = _post_correction(
        server,
        r2,
        {
            "expected_state_version": r2["state_version"],
            "record_id": "attribution-mismatch-a",
            "subject": subject,
            "review": {
                "decision": "resolve",
                "reason": "上报的 A 单不是实际执行单",
                "resolved_task_ref": r1["ref"],
                "resolved_order_ref": order_a["ref"],
                "credit_task_ref": r2["ref"],
            },
        },
        n_status=409,
        str_key="attribution-mismatch-a",
    )
    assert rejected_a["error"]["code"] == "support_pin_missing", rejected_a
    assert _get(
        server, f"/{task['collection_task_id']}/returns/attribution-mismatch-return"
    ) == receipt_before

    reviewed = _post_correction(
        server,
        r2,
        {
            "expected_state_version": r2["state_version"],
            "record_id": "attribution-mismatch-b",
            "subject": subject,
            "review": {
                "decision": "resolve",
                "reason": "按证据 pin 纠正为实际执行单 B",
                "resolved_task_ref": r1["ref"],
                "resolved_order_ref": order_b["ref"],
                "credit_task_ref": r2["ref"],
            },
        },
        str_key="attribution-mismatch-b",
    )
    assert reviewed["event"]["review"]["decision"] == "resolve"
    assert reviewed["event"]["review"]["resolved_order_ref"] == order_b["ref"]
    assert reviewed["event"]["review"]["credit_task_ref"] == r2["ref"]
    # The immutable reported order from the transfer must stay visible as A.
    assert reviewed["event"]["original_reported"]["execution_order_ref"] == order_a["ref"]
    assert _get(
        server, f"/{task['collection_task_id']}/returns/attribution-mismatch-return"
    ) == receipt_before
    after = _get(server, f"/{task['collection_task_id']}")
    assert after["counts"]["qualified_count"] == 1
