"""Real HTTP smoke for the human-operated active learning workflow."""

from __future__ import annotations

from concurrent.futures import ThreadPoolExecutor
import hashlib
import json

import pytest
import requests

import sp_server
from sp_client.client import StorageClient
from sp_client.manifest import build_manifest
from test_active_learning_feedback_inspect import _base_feedback, _publish

sp_server.server_bin_or_skip()

_PASSWORD = "al-workflow-test-password"
_PREFIX = "/v1/active-learning"


def _session(str_endpoint, str_user, str_project):
    res = requests.post(f"{str_endpoint}/v1/auth/login", json={
        "username": str_user, "password": _PASSWORD, "client": "program",
    }, timeout=10)
    assert res.status_code == 200, res.text
    headers = {"Authorization": f"Bearer {res.json()['session_token']}"}
    res = requests.post(f"{str_endpoint}/v1/auth/project", headers=headers,
                        json={"project_id": str_project}, timeout=10)
    assert res.status_code == 200, res.text
    return headers


def _get(str_endpoint, headers, str_path, **params):
    return requests.get(f"{str_endpoint}{_PREFIX}/{str_path}", headers=headers,
                        params=params, timeout=15)


def _post(str_endpoint, headers, str_path, str_key, js_body):
    headers = {**headers, "Idempotency-Key": str_key}
    return requests.post(f"{str_endpoint}{_PREFIX}/{str_path}", headers=headers,
                         json=js_body, timeout=15)


def _artifact(client, path_root, js_document, str_path="feedback.json"):
    by_document = json.dumps(js_document, ensure_ascii=False).encode()
    pkg, ver, manifest, _ = _publish(client, path_root, {str_path: by_document}, str_path)
    return {
        "package_id": pkg.str_package_id,
        "version": ver.n_version,
        "manifest_digest": manifest.str_manifest_digest,
        "path": str_path,
        "sha256": hashlib.sha256(by_document).hexdigest(),
    }


def _fixed_bundle(client, path_root, docs, raw_path, source=None):
    """Publish actual fixture bytes. Return (full reference by path, relative reference by path)."""
    path_root.mkdir(parents=True, exist_ok=True)
    v_entries = []
    refs = {}
    blobs_by_digest = {}
    for index, (str_path, doc) in enumerate(docs.items()):
        data = doc if isinstance(doc, bytes) else json.dumps(doc, ensure_ascii=False).encode()
        digest = hashlib.sha256(data).hexdigest()
        if digest not in blobs_by_digest:
            path = path_root / str(index)
            path.write_bytes(data)
            blobs_by_digest[digest] = client.upload_file(path).str_blob_id
        refs[str_path] = {"path": str_path, "sha256": digest}
        v_entries.append({"path": str_path, "role": "raw" if str_path == raw_path else "auxiliary",
                          "blob_id": blobs_by_digest[digest]})
    package = client.create_package()
    version = client.create_version(package.str_package_id, 0, opt_source=source)
    manifest = client.set_manifest(package.str_package_id, version.n_version, build_manifest(v_entries))
    client.publish_version(package.str_package_id, version.n_version, manifest.str_manifest_digest)
    pin = {"package_id": package.str_package_id, "version": version.n_version,
           "manifest_digest": manifest.str_manifest_digest}
    return ({path: {**pin, **ref} for path, ref in refs.items()}, refs)


def _fixture_evidence(client, path_root):
    """Use two candidates, a used one, and a held one; each has differently hashed source bytes."""
    model = _base_feedback("valid-1", "validation")["model_ref"]
    observed = "2026-11-25T12:00:00Z"
    raw_path = "raw/episode.hdf5"
    data_path = "data/chunk-000/episode_000000.parquet"
    evidence = {}

    def add_doc(path, doc):
        data = doc if isinstance(doc, bytes) else json.dumps(doc, ensure_ascii=False).encode()
        evidence[path] = data
        return {"path": path, "sha256": hashlib.sha256(data).hexdigest()}

    episodes = []
    for name, batch, hour in (("episode-a", "batch-a", "09"), ("episode-b", "batch-b", "10"),
                              ("episode-a2", "batch-a", "11"), ("episode-used", "batch-a", "08"),
                              ("episode-held", "batch-held", "07")):
        original, _ = _fixed_bundle(client, path_root / f"{name}-raw",
                                    {raw_path: f"fixed-source-{name}".encode()}, raw_path)
        raw_ref = original[raw_path]
        raw_sha = raw_ref["sha256"]
        derivative, relative = _fixed_bundle(client, path_root / f"{name}-derived", {
            data_path: f"fixed-derived-{name}".encode(),
            "conversion/report.json": {"provenance": {
                "hdf5_digest": raw_sha, "lerobot_digest": hashlib.sha256(name.encode()).hexdigest(),
                "episode_map": [{"episode_index": 0, "path": raw_path}],
            }},
        }, data_path, source=raw_ref)
        control = add_doc(f"control/{name}.json", {"mode": "teleop_only", "coverage": "complete"})
        started = f"2026-11-24T{hour}:00:00Z"
        identity = {"episode_id": name, "task_id": "pick_cup", "scene_id": "table_01",
                    "collection_batch_id": batch, "source_group_id": raw_sha, "started_at": started}
        provenance = add_doc(f"provenance/{name}.json", {
            "schema_version": 1, **identity, "recording_status": "saved", "outcome": "success",
            "outcome_source": "operator", "marked_by": "test-operator", "marked_at": observed,
            "control": {"mode": "teleop_only", "coverage": "complete", "autonomous_intervals": 0,
                        "takeover_count": 0, "evidence_ref": control},
        })
        episodes.append({**identity, "original": raw_ref,
                         "derived": {**derivative[data_path], "episode_index": 0,
                                     "data_entry_ref": relative[data_path]},
                         "provenance_ref": provenance})

    record = add_doc("usage/consumed.json", {"schema_version": 1, "checkpoint_ref": model,
        "consumed_episode_ids": ["episode-used"],
        "consumed_source_group_ids": [episodes[3]["source_group_id"]],
        "snapshot_contains_episode_ids": ["episode-a", "episode-b"],
    })
    actual = add_doc("usage/index.json", {"schema_version": 1,
        "reference_checkpoint_ref": {**model, "parent_comparison_digest": None}, "parent_chain": [],
        "runtime_lists": [{"runtime_id": "test-runtime", "checkpoint_ref": model, "records_ref": record}],
    })
    hold = {key: episodes[4][key] for key in ("episode_id", "collection_batch_id", "source_group_id")}
    members = add_doc("isolation/val-members.json", {"schema_version": 1, "protected_episodes": [hold]})
    isolation = add_doc("isolation/scope.json", {"schema_version": 1,
        "scope": {"kind": "external_evaluation_scope_v1", "datasets": [{
            "dataset_id": "scope-val", "dataset_ref": members, "signed_off_by": "test-data-owner",
            "signed_off_at": observed, "unresolved_source_aliases": [], "protected_episodes": [hold],
        }]},
    })
    other_hold = {key: episodes[1][key] for key in ("episode_id", "collection_batch_id", "source_group_id")}
    broader_members = add_doc("isolation/broader-members.json", {
        "schema_version": 1, "protected_episodes": [hold, other_hold],
    })
    understated_isolation = add_doc("isolation/understated-scope.json", {"schema_version": 1,
        "scope": {"kind": "external_evaluation_scope_v1", "datasets": [{
            "dataset_id": "scope-val", "dataset_ref": broader_members, "signed_off_by": "test-data-owner",
            "signed_off_at": observed, "unresolved_source_aliases": [], "protected_episodes": [hold],
        }]},
    })
    context = add_doc("source/context.json", {"groups": [{"task_id": "pick_cup", "scene_id": "table_01"}]})
    report = _base_feedback("validation-1", "validation")
    # Same immutable blob exposed under two paths: both pins still need exact manifest coverage.
    report["model_evidence_refs"] = [add_doc("source/run.json", model), add_doc("source/run-alias.json", model)]
    report["data_ref"]["members_ref"] = members
    report["evaluation_config_ref"] = add_doc("source/protocol.json", {"method": "episode_equal_mean"})
    report["context_mapping_ref"] = context
    report["groups"][0]["case_refs"] = []
    report["groups"][0]["case_gap_reason"] = "分组已对齐，不单列案例"
    report["groups"][0]["source_report_refs"] = [add_doc("source/by-group.json", {
        "task_id": "pick_cup", "scene_id": "table_01"})]
    add_doc("evaluation-feedback.json", report)
    add_doc("followup-feedback.json", {
        **report, "feedback_id": "validation-followup", "evaluation_id": "eval-followup",
        "model_ref": {**model, "run_id": "training-after-plan", "attempt_id": "attempt-01",
                      "step": 1200, "checkpoint_inventory_sha256": "f" * 64},
    })
    add_doc("independent-test-feedback.json", {
        **report, "feedback_id": "test-after-plan", "dataset_role": "independent_test",
        "data_ref": {**report["data_ref"], "split": "test"},
    })
    inventory = {"schema_version": 1, "inventory_id": "inventory-1", "observed_at": observed,
        "scope": {"kind": "explicit_episode_scope_v1", "description": "fixture scope only",
                  "collection_batches": sorted({ep["collection_batch_id"] for ep in episodes}),
                  "source_groups": [ep["source_group_id"] for ep in episodes],
                  "episode_count": len(episodes), "unresolved_source_aliases": []},
        "reference_model_ref": model, "context_mapping_ref": context, "episodes": episodes,
        "actual_use_ref": actual, "isolation_ref": isolation,
    }
    add_doc("inventory.json", inventory)
    add_doc("inventory-usage-missing.json", {k: v for k, v in inventory.items() if k != "actual_use_ref"})
    add_doc("inventory-isolation-mismatch.json", {**inventory, "isolation_ref": understated_isolation})
    full, _ = _fixed_bundle(client, path_root / "evidence", evidence, "inventory.json")
    return full


def _typed_result_artifacts(client, path_root, frozen, source_artifacts):
    """Publish type-specific fixed evidence and resumable result envelopes (no collection fields)."""
    episode = frozen["groups"][0]["selected"][0]
    derived = episode["evidence"]["derived"]
    episode_id = episode["episode_id"]
    stamp = "2026-11-25T13:30:00Z"
    identity = {"episode_id": episode_id, "package_id": derived["package_id"],
                "episode_index": derived["episode_index"], "annotation_version": derived["version"],
                "annotation_digest": "e" * 64}
    files = {}

    def add(path, document):
        data = json.dumps(document, ensure_ascii=False).encode()
        files[path] = data
        return {"path": path, "sha256": hashlib.sha256(data).hexdigest()}

    def envelope(kind, **body):
        return {"schema_version": 1, "result_type": kind, "result_id": f"outcome-{kind}",
                "revision": 1, "plan_id": frozen["plan_id"], "plan_revision": frozen["revision"],
                "produced_by": "test-result-exporter", "producer_version": "1", "produced_at": stamp,
                "task_id": "pick_cup", "scene_id": "table_01", **body}

    annotation = {"schema_version": 1, **identity, "submitted_by": "annotator", "submitted_at": stamp}
    annotation_ref = add("evidence/annotation.json", annotation)
    qc_ref = add("evidence/qc.json", {"schema_version": 1, **identity, "decision": "PASS"})
    review = {"schema_version": 1, **identity, "decision": "APPROVE", "reviewed_by": "reviewer",
              "reviewed_at": stamp, "qc_sha256": qc_ref["sha256"]}
    review_ref = add("evidence/review.json", review)
    usage = {"schema_version": 1, "run_id": "training-after-plan", "attempt_id": "attempt-01",
             "snapshot_id": "snapshot-after-plan", "scope": "CHECKPOINT", "through_step": 1200,
             "checkpoint_inventory_sha256": "f" * 64, "coverage": "partial",
             "coverage_reason": "仅回传已落盘的训练消费事件", "inherited_usage_refs": [
                 {"kind": "checkpoint", "run_id": "run-parent", "attempt_id": "parent-attempt",
                  "step": 900, "digest": "b" * 64}],
             "items": [{"episode_id": episode_id, "split": "train", "sampling_exposures": 3,
                        "input_roles": ["OBSERVATION"], "exclusions": [],
                        "effective_windows": {"horizon": 50,
                                              "source_frame_starts": [{"start": 0, "end_inclusive": 2}]},
                        "distinct_windows_consumed": 2,
                        "annotation_ref": {"kind": "annotation", "id": derived["package_id"],
                                           "version": derived["version"], "episode_index": derived["episode_index"],
                                           "digest": identity["annotation_digest"]}},
                       {"episode_id": "validation-only", "split": "val", "sampling_exposures": 1,
                        "input_roles": ["OBSERVATION"], "exclusions": []}]}
    usage_ref = add("evidence/actual-usage.json", usage)
    add("annotation.json", envelope("annotation", episode_id=episode_id, annotation_ref=annotation_ref))
    add("quality.json", envelope("quality", episode_id=episode_id, qc_ref=qc_ref, review_ref=review_ref))
    add("training.json", envelope("training", usage_ref=usage_ref))
    feedback_ref = source_artifacts["followup-feedback.json"]
    add("validation.json", envelope("validation", feedback_ref=feedback_ref))
    add("validation-audit.json", envelope("validation", result_id="outcome-validation-audit",
                                         feedback_ref=source_artifacts["independent-test-feedback.json"]))

    bad_qc_binding = add("evidence/review-wrong-qc.json", {**review, "qc_sha256": "0" * 64})
    add("quality-wrong-qc.json", envelope("quality", episode_id=episode_id, qc_ref=qc_ref,
                                          review_ref=bad_qc_binding))
    add("annotation-unrelated.json", envelope("annotation", episode_id="not-in-roster", annotation_ref=
        add("evidence/annotation-unrelated.json", {**annotation, "episode_id": "not-in-roster"})))
    add("annotation-changed.json", envelope("annotation", episode_id=episode_id, annotation_ref=
        add("evidence/annotation-changed.json", {**annotation, "submitted_by": "another-annotator"})))
    add("annotation-wrong-sha.json", envelope("annotation", episode_id=episode_id,
        annotation_ref={**annotation_ref, "sha256": "0" * 64}))
    add("annotation-wrong-plan-version.json", envelope("annotation", episode_id=episode_id,
                                                        annotation_ref=annotation_ref, plan_revision=2))
    add("validation-wrong-group.json", envelope("validation", feedback_ref=feedback_ref, scene_id="wrong-scene"))
    snapshot_ref = add("evidence/snapshot-only.json", {"schema_version": 1, "snapshot_id": "snapshot-only",
                                                      "snapshot_contains": [episode_id]})
    add("training-snapshot-only.json", envelope("training", usage_ref=snapshot_ref))
    full, _ = _fixed_bundle(client, path_root, files, "annotation.json")
    return full


def test_feedback_registration_is_scoped_idempotent_and_survives_restart(tmp_path):
    path_root = tmp_path / "server"
    path_root.mkdir()
    str_project = sp_server.create_project("al-workflow", path_root)
    str_other = sp_server.create_project("al-workflow-other", path_root)
    str_upload_token = sp_server.issue_token(str_project, path_root, b_write=True)
    sp_server.create_user("al-manager", _PASSWORD, [(str_project, True), (str_other, True)], path_root)
    sp_server.create_user("al-reader", _PASSWORD, [(str_project, False)], path_root)

    proc, str_endpoint = sp_server.launch_server(path_root, str_log_tag="sp-al-workflow")
    try:
        headers = _session(str_endpoint, "al-manager", str_project)
        read_headers = _session(str_endpoint, "al-reader", str_project)
        capability = _get(str_endpoint, headers, "capability")
        assert capability.status_code == 200, capability.text
        assert capability.json()["enabled"] is True
        with StorageClient(str_endpoint, str_upload_token, str_project=str_project,
                           path_state_dir=tmp_path / "upload-state") as client:
            js_report = _base_feedback("workflow-eval", "independent_test")
            js_report["data_ref"]["split"] = "test"
            artifact = _artifact(client, tmp_path, js_report)
            conflicting = _artifact(client, tmp_path, {
                **js_report, "evaluation_id": "same-identity-different-evaluation",
            }, "conflicting-feedback.json")

        js_request = {"artifact": artifact, "review_reason": "只作审计，不计入计划"}
        res = _post(str_endpoint, read_headers, "feedback", "reader-blocked", js_request)
        assert res.status_code == 403, res.text
        # Two clients may submit the same intent before either sees the original response.
        # Both must observe the same durable result, not create a second revision/audit record.
        with ThreadPoolExecutor(max_workers=2) as executor:
            first = executor.submit(_post, str_endpoint, headers, "feedback", "audit-register", js_request)
            second = executor.submit(_post, str_endpoint, headers, "feedback", "audit-register", js_request)
            res, res_concurrent = first.result(), second.result()
        assert res.status_code in (200, 201), res.text
        assert res_concurrent.status_code == res.status_code, res_concurrent.text
        assert res_concurrent.json() == res.json()
        assert not res.json()["plannable"]
        res_replay = _post(str_endpoint, headers, "feedback", "audit-register", js_request)
        assert res_replay.status_code == res.status_code, res_replay.text
        assert res_replay.json() == res.json()
        res = _post(str_endpoint, headers, "feedback", "audit-register", {
            **js_request, "review_reason": "改动后不可复用幂等键",
        })
        assert res.status_code == 409, res.text
        res = _post(str_endpoint, headers, "feedback", "conflicting-content", {
            **js_request, "artifact": conflicting,
        })
        assert res.status_code == 409, res.text

        other_headers = _session(str_endpoint, "al-manager", str_other)
        res = _post(str_endpoint, other_headers, "feedback", "cannot-cross-project", js_request)
        assert res.status_code == 404, res.text
        res = _get(str_endpoint, other_headers, "feedback")
        assert res.status_code == 200 and res.json()["items"] == [], res.text
    finally:
        sp_server.terminate(proc)

    proc, str_endpoint = sp_server.launch_server(path_root, str_log_tag="sp-al-workflow-restart")
    try:
        headers = _session(str_endpoint, "al-manager", str_project)
        res = _get(str_endpoint, headers, "feedback", limit=1)
        assert res.status_code == 200, res.text
        assert len(res.json()["items"]) == 1
        assert res.json()["items"][0]["feedback_id"] == "workflow-eval"
        assert not res.json()["items"][0]["plannable"]
    finally:
        sp_server.terminate(proc)


def test_manual_plan_select_confirm_revise_and_handover(tmp_path):
    path_root = tmp_path / "server"
    path_root.mkdir()
    project = sp_server.create_project("al-plan", path_root)
    token = sp_server.issue_token(project, path_root, b_write=True)
    sp_server.create_user("al-manager", _PASSWORD, [(project, True)], path_root)
    sp_server.create_user("al-reader", _PASSWORD, [(project, False)], path_root)
    proc, endpoint = sp_server.launch_server(path_root, str_log_tag="sp-al-plan")
    try:
        headers = _session(endpoint, "al-manager", project)
        reader = _session(endpoint, "al-reader", project)
        with StorageClient(endpoint, token, str_project=project, path_state_dir=tmp_path / "upload") as client:
            artifacts = _fixture_evidence(client, tmp_path / "bundles")
        def write(route, key, body, status):
            res = _post(endpoint, headers, route, key, body)
            assert res.status_code == status, res.text
            return res.json()

        report = write("feedback", "report", {"artifact": artifacts["evaluation-feedback.json"],
            "review_reason": "核对固定数据范围、模型与指标口径"}, 201)
        assert report["plannable"] is True, report
        inventory = write("inventories", "inventory", {"artifact": artifacts["inventory.json"],
            "review_reason": "核对采集来源、训练消费清单及验证隔离"}, 201)
        assert inventory["selection_input"]["inventory_complete"] is True, inventory["record"]["gaps"]
        assert inventory["selection_input"]["isolation_complete"] is True, inventory["record"]["gaps"]
        assert inventory["selection_input"]["usage_complete"] is True, inventory["record"]["gaps"]
        incomplete_isolation = write("inventories", "understated-isolation", {
            "artifact": artifacts["inventory-isolation-mismatch.json"],
            "review_reason": "检查固定名单未被摘要完整覆盖的情形",
        }, 201)
        assert incomplete_isolation["selection_input"]["isolation_complete"] is False
        assert "isolation_membership_summary_mismatch" in incomplete_isolation["record"]["gaps"]
        group = {"task_id": "pick_cup", "scene_id": "table_01",
            "assessment": {"kind": "weak", "reason": "核对当前场景关节误差"},
            "priority_order": 1, "annotation_quota": 4, "recollection_target": 7}
        payload = {"expected_revision": 0, "inventory_id": inventory["inventory_id"],
            "feedback_refs": [{"feedback_id": report["feedback_id"], "revision": report["revision"]}],
            "groups": [group]}
        draft = write("plans", "draft-a", payload, 201)
        competing = write("plans", "draft-b", payload, 201)
        plan_id = draft["plan_id"]
        chosen = draft["groups"][0]
        assert draft["status"] == "draft"
        assert [ep["episode_id"] for ep in chosen["selected"]] == ["episode-a", "episode-b", "episode-a2"]
        assert chosen["annotation_shortfall"] == 1
        assert chosen["recollection_target"] == 7
        statuses = {ep["episode_id"]: ep for ep in chosen["exclusions"]}
        assert statuses["episode-used"]["usage_status"] == "used"
        assert statuses["episode-held"]["reason"] == "protected_membership"
        assert _get(endpoint, reader, f"plans/{plan_id}").status_code in (403, 404)
        assert _get(endpoint, reader, f"plans/{plan_id}/export", revision=1).status_code in (403, 404, 409)

        confirmation = {"expected_revision": 1, "reason": "核对名单及固定条目，线下交接"}
        with ThreadPoolExecutor(max_workers=2) as executor:
            requests_by_id = {
                pid: executor.submit(_post, endpoint, headers, f"plans/{pid}/confirm",
                                     f"confirm-{index}", confirmation)
                for index, pid in enumerate((plan_id, competing["plan_id"]))
            }
            confirmations = {pid: future.result() for pid, future in requests_by_id.items()}
        assert sorted(res.status_code for res in confirmations.values()) == [200, 409], [
            res.text for res in confirmations.values()]
        plan_id, accepted = next((pid, res) for pid, res in confirmations.items() if res.status_code == 200)
        frozen = accepted.json()
        assert frozen["status"] == "confirmed"
        conflict = next(res for res in confirmations.values() if res.status_code == 409)
        assert conflict.json()["error"]["code"] == "work_conflict"
        winning_key = "confirm-0" if plan_id == draft["plan_id"] else "confirm-1"
        assert write(f"plans/{plan_id}/confirm", winning_key, confirmation, 200) == frozen
        changed_confirm = _post(endpoint, headers, f"plans/{plan_id}/confirm", winning_key,
                                {**confirmation, "reason": "不同的人工确认理由"})
        assert changed_confirm.status_code == 409, changed_confirm.text
        assert changed_confirm.json()["error"]["code"] == "idempotency_conflict"

        revise = {"expected_revision": 1, "change_reason": "仅调整下一版复采目标",
                  "groups": [{**group, "recollection_target": 6}]}
        revised = write(f"plans/{plan_id}/revisions", "revise-a", revise, 200)
        assert revised["revision"] == 2 and revised["status"] == "draft"
        current_reader = _get(endpoint, reader, f"plans/{plan_id}")
        assert current_reader.status_code == 200, current_reader.text
        assert current_reader.json()["revision"] == 1
        assert current_reader.json()["groups"][0]["recollection_target"] == 7
        hidden_draft = _get(endpoint, reader, f"plans/{plan_id}", revision=2)
        assert hidden_draft.status_code == 404, hidden_draft.text

        handover = {"expected_revision": 1, "kind": "handover",
            "reason": "项目负责人手工交接给标注团队", "handover": {
                "work_type": "annotation", "recipient": "离线标注负责人",
                "manifest_sha256": frozen["selection_digest"],
            }}
        wrong_digest = _post(endpoint, headers, f"plans/{plan_id}/records", "handover-wrong", {
            **handover, "handover": {**handover["handover"], "manifest_sha256": "0" * 64},
        })
        assert wrong_digest.status_code == 409, wrong_digest.text
        handover_result = write(f"plans/{plan_id}/records", "handover", handover, 200)
        assert handover_result["counts_toward_target"] is False
        records_route = f"plans/{plan_id}/records"
        with StorageClient(endpoint, token, str_project=project, path_state_dir=tmp_path / "upload") as client:
            typed_artifacts = _typed_result_artifacts(client, tmp_path / "typed-outcomes", frozen, artifacts)
        read_only = _post(endpoint, reader, records_route, "typed-reader-forbidden", {
            "expected_revision": 1, "kind": "annotation", "reason": "只读会话不能登记",
            "artifact": typed_artifacts["annotation.json"],
        })
        assert read_only.status_code == 403, read_only.text
        typed_kinds = ("annotation", "quality", "training", "validation")
        for kind in typed_kinds:
            request = {"expected_revision": 1, "kind": kind, "reason": "登记固定结果证据",
                       "artifact": typed_artifacts[f"{kind}.json"]}
            registered = write(records_route, f"record-{kind}", request, 200)
            assert registered["kind"] == kind
            assert registered["counts_toward_target"] is False
            if kind == "annotation":
                assert write(records_route, "record-annotation-replayed", request, 200) == registered

        audit_result = write(records_route, "record-validation-audit", {"expected_revision": 1,
            "kind": "validation", "reason": "独立测试仅供审计",
            "artifact": typed_artifacts["validation-audit.json"],
        }, 200)
        assert audit_result["evidence_state"] == "audit_only"

        # A request kind, fixed evidence identity, and plan association are separate checks.
        for kind, path, expected in (
            ("quality", "annotation.json", 422),
            ("quality", "quality-wrong-qc.json", 422),
            ("annotation", "annotation-unrelated.json", 422),
            ("annotation", "annotation-changed.json", 409),
            ("annotation", "annotation-wrong-sha.json", 422),
            ("annotation", "annotation-wrong-plan-version.json", 422),
            ("validation", "validation-wrong-group.json", 422),
            ("training", "training-snapshot-only.json", 422),
        ):
            request = {"expected_revision": 1, "kind": kind, "reason": "拒绝无效结果",
                       "artifact": typed_artifacts[path]}
            response = _post(endpoint, headers, records_route, f"record-reject-{path}-{kind}", request)
            assert response.status_code == expected, (path, response.text)
        attempt = b'{"operator_outcome":"success","recording_status":"saved"}'
        result_doc = {"schema_version": 1, "result_id": "external-outcome-1", "revision": 1,
            "plan_id": plan_id, "plan_revision": 1, "produced_by": "test-collector",
            "producer_version": "1", "produced_at": "2026-11-25T13:00:00Z",
            "task_id": "pick_cup", "scene_id": "table_01", "collection_batch_id": "recollect-batch",
            "collection_task_ref": {"collection_task_id": "offline-task-1", "revision": 1,
                                    "sha256": "d" * 64},
            "execution_order_refs": [], "subsequent_feedback_refs": [],
            "episodes": [{"episode_id": "external-attempt-1", "recording_status": "saved",
                "operator_outcome": "success", "qualification": "qualified", "episode_evidence_ref": {
                    "path": "attempt.json", "sha256": hashlib.sha256(attempt).hexdigest(),
                }}],
        }
        with StorageClient(endpoint, token, str_project=project, path_state_dir=tmp_path / "upload") as client:
            outcome_artifacts, _ = _fixed_bundle(client, tmp_path / "outcome", {
                "result.json": result_doc, "attempt.json": attempt,
            }, "result.json")
        outcome = write(f"plans/{plan_id}/records", "result", {"expected_revision": 1,
            "kind": "recollection", "reason": "收到外部记录，未核验合格数",
            "artifact": outcome_artifacts["result.json"],
        }, 200)
        assert outcome["counts_toward_target"] is False
        assert outcome["recollection_progress"] == [{
            "task_id": "pick_cup", "scene_id": "table_01", "recollection_target": 7,
            "qualified_count": 0, "remaining_target": 7,
        }]
        export = _get(endpoint, reader, f"plans/{plan_id}/export", revision=1)
        assert export.status_code == 200, export.text
        assert export.json()["plan"]["groups"][0]["recollection_target"] == 7
        exported_records = export.json()["records"]
        assert [rec["kind"] for rec in exported_records] == ["handover", *typed_kinds, "validation", "recollection"]
        assert all(not rec["counts_toward_target"] for rec in exported_records)
        detail = _get(endpoint, reader, f"plans/{plan_id}", revision=1)
        assert detail.status_code == 200, detail.text
        assert detail.json()["records"] == exported_records
        for saved in exported_records[1:-2]:
            kind = saved["kind"]
            record = saved["record"]
            assert record["result_type"] == kind
            assert record["result_id"] == f"outcome-{kind}"
            assert (record["task_id"], record["scene_id"], record["plan_revision"]) == ("pick_cup", "table_01", 1)
            assert saved["artifact"] == typed_artifacts[f"{kind}.json"]
            assert "collection_task_ref" not in record
        annotation, quality, training, validation = [saved["record"] for saved in exported_records[1:5]]
        assert annotation["association"]["episode_id"] == frozen["groups"][0]["selected"][0]["episode_id"]
        assert annotation["annotation"]["submitted_by"] == "annotator"
        assert annotation["annotation"]["qc_status"] == "not_evaluated"
        assert annotation["annotation_ref"]["byte_validation"] == "passed"
        assert quality["association"] == annotation["association"]
        assert quality["quality"]["qc"]["decision"] == "PASS"
        assert quality["quality"]["review"]["decision"] == "APPROVE"
        assert quality["quality"]["server_quality_effect"] == "not_applied"
        assert quality["quality"]["current_training_ready"] == "not_evaluated"
        assert training["training"]["run_id"] == "training-after-plan"
        assert training["training"]["coverage"] == "partial"
        assert training["training"]["coverage_resolution"] == "reported_not_verified"
        assert training["training"]["run_verification"] == "not_independently_verified"
        assert training["training"]["declarations"]["inherited_usage_refs"] == [{
            "kind": "checkpoint", "run_id": "run-parent", "attempt_id": "parent-attempt",
            "step": 900, "digest": "b" * 64,
        }]
        assert training["training"]["declarations_resolution"] == "reported_not_resolved"
        consumption = training["training"]["consumption"]
        assert [row["episode_id"] for row in consumption["by_split"]["train"]] == [annotation["association"]["episode_id"]]
        assert [row["episode_id"] for row in consumption["by_split"]["val"]] == ["validation-only"]
        assert consumption["by_split"]["test"] == [] and consumption["absence_does_not_imply_unused"]
        windows = consumption["by_split"]["train"][0]["declarations"]
        assert windows["distinct_windows_consumed"] == 2 and windows["effective_windows"]["horizon"] == 50
        assert windows["annotation_ref"]["digest"] == annotation["annotation"]["annotation_digest"]
        assert validation["validation"]["feedback"]["feedback_id"] == "validation-followup"
        assert validation["validation"]["group"]["raw_metrics"][0]["value"] == 0.12
        assert validation["validation"]["comparability"] == "not_evaluated"
        model_refs = [item for item in validation["validation"]["nested_refs"]
                      if item["field"] == "model_evidence_refs"]
        assert {item["path"] for item in model_refs} == {"source/run.json", "source/run-alias.json"}
        assert all(item["resolution"] == "bytes_verified" for item in model_refs)
        assert exported_records[-2]["record"]["verification"]["status"] == "audit_only"
        assert exported_records[-2]["record"]["validation"]["independent_test_audit_only"] is True
        recollection = exported_records[-1]["record"]
        assert recollection["result_status"] == "unverified"
        assert recollection["episodes"][0]["episode_evidence_ref"]["resolution"] == "bytes_verified"
        assert recollection["episodes"][0]["declared_qualification_trusted"] is False
        progress, = export.json()["recollection_progress"]
        assert {key: progress[key] for key in outcome["recollection_progress"][0]} == outcome["recollection_progress"][0]
        assert progress["historical_qualified_count"] == progress["current_valid_count"] == 0
        assert progress["current_unknown_count"] == 0 and progress["current_remaining_target"] == 7

        incomplete = write("inventories", "inventory-incomplete", {
            "artifact": artifacts["inventory-usage-missing.json"], "review_reason": "记录待补使用证据",
        }, 201)
        gap = write("plans", "draft-gap", {**payload, "inventory_id": incomplete["inventory_id"]}, 201)
        assert gap["groups"][0]["selected"] == []
        assert gap["groups"][0]["annotation_shortfall"] is None
        res = _post(endpoint, headers, f"plans/{gap['plan_id']}/confirm", "confirm-gap", confirmation)
        assert res.status_code == 409, res.text

        revised_frozen = write(f"plans/{plan_id}/confirm", "confirm-revision-2", {
            "expected_revision": 2, "reason": "核对新额度；旧版已交接事项保留占用",
        }, 200)
        assert revised_frozen["revision"] == 2 and revised_frozen["status"] == "confirmed"
        assert revised_frozen["groups"][0]["recollection_target"] == 6
        assert revised_frozen["groups"][0]["selected"] == []  # do not double-assign the old roster
        old = _get(endpoint, reader, f"plans/{plan_id}", revision=1)
        assert old.status_code == 200 and old.json()["status"] == "superseded", old.text
    finally:
        sp_server.terminate(proc)

    proc, endpoint = sp_server.launch_server(path_root, str_log_tag="sp-al-plan-restart")
    try:
        reader = _session(endpoint, "al-reader", project)
        restored = _get(endpoint, reader, f"plans/{plan_id}/export", revision=1)
        assert restored.status_code == 200, restored.text
        assert restored.json()["plan"] == export.json()["plan"]
        assert restored.json()["records"] == export.json()["records"]
        latest = _get(endpoint, reader, f"plans/{plan_id}")
        assert latest.status_code == 200, latest.text
        assert latest.json()["revision"] == 2 and latest.json()["status"] == "confirmed"
    finally:
        sp_server.terminate(proc)
