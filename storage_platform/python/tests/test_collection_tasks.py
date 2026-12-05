"""Collection tasks use published episode evidence, not declared acceptance counts."""

from __future__ import annotations

from datetime import datetime, timezone
import json
from types import SimpleNamespace
from uuid import uuid4

import pytest
import requests

import sp_server
from sp_admin import collection as collection_tool
from sp_admin import collection_export
from sp_client.client import StorageClient
from test_active_learning_recollection_recheck import _evidence_with_identity, _raw_source
from test_active_learning_workflow import _PASSWORD, _fixed_bundle, _session
from test_quality_workflow import _complete_qc, _flow, _request, _review, _source, _submit

sp_server.server_bin_or_skip()

_ROUTE = "/v1/collection-tasks"
_DEMAND = {
    "task_id": "pick_cup",
    "scene_id": "table_01",
    "instruction": "抓住杯子",
    "owner_id": "collector-lead",
    "target_count": 1,
    "reason": "补采桌面示范",
}
_ASSIGNMENT = {"operator_id": "operator-one", "robot_id": "robot-one", "allocated_count": 1}


@pytest.fixture
def server(tmp_path):
    str_project = sp_server.bootstrap_project("collection-main", tmp_path)
    str_other = sp_server.bootstrap_project("collection-other", tmp_path)
    sp_server.bootstrap_user(
        "collection-admin", _PASSWORD, [(str_project, True), (str_other, True)], tmp_path, b_admin=True
    )
    sp_server.bootstrap_user("collection-writer", _PASSWORD, [(str_project, True)], tmp_path)
    sp_server.bootstrap_user("collection-reader", _PASSWORD, [(str_project, False)], tmp_path)
    token = sp_server.issue_token(str_project, tmp_path, b_write=True)
    proc, endpoint = sp_server.launch_distributed_server(
        tmp_path, map_extra_env={"WEB_LOGIN_RATE_LIMIT_COUNT": "1000"}, str_log_tag="sp-collection"
    )
    try:
        obj = SimpleNamespace(root=tmp_path, endpoint=endpoint, project=str_project, token=token)
        obj.headers = _session(endpoint, "collection-admin", str_project)
        obj.reader = _session(endpoint, "collection-reader", str_project)
        obj.other = _session(endpoint, "collection-admin", str_other)
        _request(obj, "POST", "/v1/admin/features/quality-workflow", {})
        obj.label = _request(obj, "PUT", "/v1/annotation-labels", {
            "expected_revision": 0, "labels": [{"name": "抓住", "color": "#123456", "active": True}],
        }).json()["labels"][0]["label_id"]
        yield obj
    finally:
        sp_server.terminate(proc)


def _get(server, str_suffix="", headers=None, n_status=200, **params):
    res = requests.get(server.endpoint + _ROUTE + str_suffix,
                       headers=server.reader if headers is None else headers, params=params, timeout=15)
    assert res.status_code == n_status, res.text
    return res.json()


def _post(server, str_suffix, body, *, n_status=200, headers=None, str_key=None):
    h = {**(server.headers if headers is None else headers), "Idempotency-Key": str_key or uuid4().hex}
    res = requests.post(server.endpoint + _ROUTE + str_suffix, headers=h, json=body, timeout=30)
    assert res.status_code == n_status, (str_suffix, res.status_code, res.text)
    return res.json()


def _act(server, js_task, str_action, n_status=200, **fields):
    return _post(server, f"/{js_task['collection_task_id']}/{str_action}", {
        "expected_state_version": js_task["state_version"], **fields,
    }, n_status=n_status)


def _assignment(server, str_key):
    task = _post(server, "", _DEMAND, n_status=201, str_key=str_key)
    confirmed = _act(server, task, "confirm")
    return _act(server, confirmed, "orders", **_ASSIGNMENT)


def _attempt(task, order, str_episode, str_batch, *, str_status="saved"):
    return {
        "schema_version": 1,
        "episode_id": str_episode,
        "task_id": task["task_id"],
        "scene_id": task["scene_id"],
        "collection_batch_id": str_batch,
        "collection_task_ref": task["ref"],
        "execution_order_ref": order["ref"],
        "operator_id": order["operator_id"],
        "robot_id": order["robot_id"],
        "instruction": task["instruction"],
        "started_at": datetime.now(timezone.utc).isoformat(timespec="seconds"),
        "recording_status": str_status,
    }


def test_task_lifecycle_is_project_scoped_and_versioned(server):
    assert _get(server, "/capability")["enabled"] is True
    _get(server, "/capability", headers={"Authorization": f"Bearer {server.token}"}, n_status=401)
    login = requests.post(f"{server.endpoint}/v1/auth/login", timeout=15, json={
        "username": "collection-writer", "password": _PASSWORD, "client": "browser",
    })
    assert login.status_code == 200, login.text
    cookie = {"Cookie": login.headers["Set-Cookie"].split(";", 1)[0]}
    selection = requests.post(f"{server.endpoint}/v1/auth/project", timeout=15,
                              headers={**cookie, "X-CSRF-Token": login.json()["csrf_token"]},
                              json={"project_id": server.project})
    assert selection.status_code == 200, selection.text
    assert _post(server, "", _DEMAND, n_status=403, headers=cookie)["error"]["code"] == "csrf_failed"
    _get(server, headers={**server.other, "X-Project-ID": server.project}, n_status=404)
    _post(server, "", _DEMAND, n_status=404, headers={**server.other, "X-Project-ID": server.project})
    _post(server, "", _DEMAND, n_status=403, headers=server.reader)
    _post(server, "", {**_DEMAND, "project_id": "injected"}, n_status=400)
    _post(server, "", {**_DEMAND, "target_count": 513}, n_status=400)
    task = _post(server, "", _DEMAND, n_status=201, str_key="create-task")
    replay = _post(server, "", _DEMAND, n_status=201, str_key="create-task")
    assert replay["collection_task_id"] == task["collection_task_id"]
    _post(server, "", {**_DEMAND, "target_count": 2}, n_status=409, str_key="create-task")
    str_id = task["collection_task_id"]
    _get(server, f"/{str_id}", headers=server.other, n_status=404)
    assert _get(server, headers=server.other)["items"] == []
    assert _get(server, f"/{str_id}")["status"] == "draft"
    _act(server, task, "orders", n_status=409, **_ASSIGNMENT)
    confirmed = _act(server, task, "confirm")
    assert confirmed["status"] == "confirmed"
    _act(server, task, "orders", n_status=409, **_ASSIGNMENT)
    assigned = _act(server, confirmed, "orders", **_ASSIGNMENT)
    assert assigned["status"] == "in_progress"
    assert assigned["counts"]["assigned_quota"] == 1
    assert assigned["counts"]["shortfall"] == 1
    order = assigned["orders"][0]
    assert (order["operator_id"], order["robot_id"]) == ("operator-one", "robot-one")
    _act(server, assigned, "close", n_status=409, reason="未处置执行单也未达标")
    disposed = _act(server, assigned, "dispositions", execution_order_id=order["execution_order_id"],
                    disposition="cancel_unconfirmed", reason="已记录取消，未确认停止")
    _act(server, disposed, "close", n_status=409, reason="取消未回执也不能替代验收")

    _post(server, "", {**_DEMAND, "reason": "另一任务"}, n_status=201,
          headers={**cookie, "X-CSRF-Token": selection.json()["csrf_token"]})
    page = _get(server, limit=1)
    assert len(page["items"]) == 1 and page["next_cursor"]
    second = _get(server, limit=1, cursor=page["next_cursor"])
    assert len(second["items"]) == 1
    assert page["items"][0]["collection_task_id"] != second["items"][0]["collection_task_id"]


def test_pinned_episode_admission_and_closure_history(server, tmp_path):
    task = _assignment(server, "evidence-task")
    order = task["orders"][0]
    str_order = order["execution_order_id"]
    str_batch = "collection-batch"
    str_suffix = f"/{task['collection_task_id']}"
    outbound = _act(server, task, "handovers", execution_order_id=str_order, transfer_id="issue-for-qc")
    path_envelope = tmp_path / "issue.json"
    path_envelope.write_text(json.dumps(outbound, ensure_ascii=False), encoding="utf-8")
    path_outbound = tmp_path / "outbound"
    assert collection_tool.unpack_issue_envelope(path_envelope, path_outbound)["valid"]

    def return_artifact(client, str_transfer, doc):
        path_attempt = tmp_path / f"{str_transfer}-attempt.json"
        path_attempt.write_text(json.dumps(doc, ensure_ascii=False), encoding="utf-8")
        path_return = tmp_path / str_transfer
        report = collection_tool.pack_return(
            path_return, str_transfer, datetime.now(timezone.utc).isoformat(timespec="seconds"),
            path_outbound, None, None, [path_attempt], [], None,
        )
        assert report["valid"], report
        files = {path.relative_to(path_return).as_posix(): path.read_bytes()
                 for path in path_return.rglob("*") if path.is_file()}
        return _fixed_bundle(client, tmp_path / f"{str_transfer}-upload", files,
                             "manifest.json")[0]["manifest.json"]

    facts = _attempt(task, order, "saved-episode", str_batch)
    with StorageClient(server.endpoint, server.token, str_project=server.project,
                       path_state_dir=tmp_path / "uploads") as client:
        def artifact(str_name, doc):
            return _fixed_bundle(client, tmp_path / str_name, {"evidence.json": doc},
                                 "evidence.json")[0]["evidence.json"]

        not_saved = _attempt(task, order, "unsaved-attempt", str_batch, str_status="not_saved")
        wrong_binding = {**not_saved, "execution_order_ref": {**order["ref"], "sha256": "e" * 64}}
        _act(server, task, "episodes", n_status=409, execution_order_id=str_order,
             artifact=artifact("wrong-binding", wrong_binding))
        old_attempt = _act(server, task, "episodes", n_status=409, execution_order_id=str_order,
                           artifact=artifact("old-attempt", {**not_saved, "started_at": "2000-01-01T00:00:00Z"}))
        assert old_attempt["error"]["code"] == "invalid_evidence"
        task = _act(server, task, "episodes", execution_order_id=str_order,
                    artifact=artifact("not-saved", not_saved))
        assert task["counts"]["registered_attempt_count"] == 1
        assert task["counts"]["not_saved_count"] == 1
        assert task["counts"]["delivered_count"] == 0

        # Exercise the real binary reader beyond the 8 MiB JSON evidence limit.
        str_package, _ = _source(server, str_recording="r" * (8 * 1024 * 1024 + 1), b_al_episode_map=True)
        _submit(server, str_package)
        _complete_qc(server, str_package)
        assert _review(server, str_package, "ACCEPT")["state"] == "APPROVED"
        _evidence_with_identity(server, str_package, str_batch)
        derived = client.get_version(str_package, _flow(server, str_package)["annotation_version"])
        raw_pin = _raw_source(client, str_package, derived)
        raw = client.get_version(raw_pin["package_id"], raw_pin["version"])
        raw_entry = next(row for row in raw.entries() if row["path"] == "episode_0.hdf5")
        data_entry = next(row for row in derived.entries()
                          if row["path"] == "ds/data/chunk-000/file-000.parquet")
        str_source = raw_entry["sha256"]
        provenance = {
            **facts, "source_group_id": str_source, "outcome": "success", "outcome_source": "operator",
            "marked_by": order["operator_id"], "marked_at": facts["started_at"],
            "control": {"mode": "teleop_only", "coverage": "complete", "autonomous_intervals": 0,
                        "takeover_count": 0, "evidence_ref": artifact("control", {
                            "mode": "teleop_only", "coverage": "complete",
                        })},
        }
        doc = {
            **facts,
            "source_group_id": str_source,
            "original": {"package_id": raw_pin["package_id"], "version": raw_pin["version"],
                         "manifest_digest": raw.opt_manifest_digest, "path": raw_entry["path"], "sha256": str_source},
            "derived": {"package_id": str_package, "version": derived.n_version,
                        "manifest_digest": derived.opt_manifest_digest, "path": data_entry["path"],
                        "sha256": data_entry["sha256"], "episode_index": 0,
                        "data_entry_ref": {"path": data_entry["path"], "sha256": data_entry["sha256"]}},
            "provenance_ref": artifact("provenance", provenance),
        }
        no_conversion = {k: v for k, v in doc.items() if k != "derived"}
        receipt = _post(server, f"{str_suffix}/returns", {"artifact": return_artifact(
            client, "pre-conversion", {**no_conversion, "qualification": "qualified"},
        )})
        assert [(item["episode_id"], item["status"]) for item in receipt["items"]] == [
            (facts["episode_id"], "accepted"),
        ]
        task = _get(server, str_suffix)
        assert task["counts"]["delivered_count"] == task["counts"]["pending_count"] == 1, [
            row["reason_codes"] for row in task["episodes"]
        ]
        assert task["counts"]["qualified_count"] == 0 and task["target_met"] is False

        complete_artifact = artifact("attempt", doc)
        task = _act(server, task, "episodes", execution_order_id=str_order, artifact=complete_artifact)
        assert task["counts"]["registered_attempt_count"] == 2
        assert task["target_met"] is True, task["episodes"]
        assert task["status"] == "in_progress"
        board = _get(server)["items"]
        assert board[0]["counts"]["qualified_count"] == 1
        assert board[0]["target_met"] is True
        _act(server, task, "close", n_status=409, reason="有仍未处置执行单")

        other = _assignment(server, "duplicate-task")
        other_order = other["orders"][0]
        alias = _attempt(other, other_order, "another-episode-id", str_batch)
        duplicate = {**no_conversion, **alias, "provenance_ref": artifact("duplicate-provenance", {
            **provenance, **alias,
        })}
        _act(server, other, "episodes", n_status=409, execution_order_id=other_order["execution_order_id"],
             artifact=artifact("duplicate-attempt", duplicate))
        assert _get(server, f"/{other['collection_task_id']}")["counts"]["qualified_count"] == 0

    task = _act(server, task, "dispositions", execution_order_id=str_order,
                disposition="reported_done", reason="收到本轮结束报告")
    assert _review(server, str_package, "ESCALATE")["state"] == "NEEDS_CONFIRMATION"
    _act(server, task, "close", n_status=409, reason="不得用旧快照结项")
    assert _review(server, str_package, "ACCEPT")["state"] == "APPROVED"
    task = _act(server, task, "close", reason="核对固定验收名单后结项")
    assert task["status"] == "completed"
    assert task["counts"]["qualified_count"] == 1
    assert len(task["closures"]) == 1
    original_closure = task["closures"][0]
    assert original_closure["counts"]["qualified_count"] == 1
    assert original_closure["episode_evidence_count"] == 2
    assert len(original_closure["episode_evidence_sha256"]) == 64
    assert original_closure["remaining_order_dispositions"][0]["disposition"] == "reported_done"

    def export_closure(str_name):
        str_export = f"{str_suffix}/closures/{original_closure['closure_id']}/export"
        res = requests.get(server.endpoint + _ROUTE + str_export,
                           headers=server.reader, timeout=15)
        assert res.status_code == 200, res.text
        path_input = tmp_path / f"{str_name}.json"
        path_input.write_bytes(res.content)
        path_output = tmp_path / str_name
        args = SimpleNamespace(input=str(path_input), output=str(path_output),
                               manifest=False, json=False)
        assert collection_export.cmd_collection_export(args) == 0
        return res.content, path_output

    first_bytes, first_output = export_closure("closure-export-first")
    js_export = json.loads(first_bytes)
    assert js_export["kind"] == "closure"
    assert js_export["closure_id"] == original_closure["closure_id"]
    assert js_export["collection_task_ref"] == original_closure["task_ref"]
    assert js_export["episode_evidence_sha256"] == original_closure["episode_evidence_sha256"]
    assert js_export["episode_evidence_count"] == len(js_export["episodes"]) == 2
    assert js_export["counts"] == original_closure["counts"]
    assert collection_export.canonical_json_sha256(
        js_export["episodes"]) == original_closure["episode_evidence_sha256"]
    assert (first_output / "evidence.json").read_bytes() == first_bytes
    first_files = {path.name: path.read_bytes() for path in first_output.iterdir()
                   if path.is_file()}
    assert set(first_files) == {"evidence.json", "worklist.csv", "checksums.sha256"}

    denied = requests.get(
        server.endpoint + _ROUTE + f"{str_suffix}/closures/{original_closure['closure_id']}/export",
        headers=server.other, timeout=15)
    assert denied.status_code == 404, denied.text

    late = _attempt(task, order, "late-after-closure", str_batch, str_status="not_saved")
    with StorageClient(server.endpoint, server.token, str_project=server.project,
                       path_state_dir=tmp_path / "uploads") as client:
        late_receipt = _post(server, f"{str_suffix}/returns", {
            "artifact": return_artifact(client, "after-closure", late),
        })
    assert late_receipt["status"] == "rejected"
    assert late_receipt["items"] == [{
        "episode_id": late["episode_id"], "status": "rejected", "code": "task_completed",
    }]
    assert _get(server, f"{str_suffix}/returns/after-closure") == late_receipt
    after_late = _get(server, str_suffix)
    assert (after_late["counts"], after_late["closures"], after_late["state_version"]) == (
        task["counts"], [original_closure], task["state_version"],
    )

    assert _review(server, str_package, "REJECT_DATA")["state"] == "QUARANTINED"
    refreshed = _act(server, task, "refresh")
    assert refreshed["status"] == "completed"
    assert refreshed["counts"]["qualified_count"] == 0
    assert refreshed["counts"]["rejected_count"] == 1
    assert refreshed["closures"] == [original_closure]
    reopened = _act(server, refreshed, "reopen", reason="原示范已拒绝，安排补采")
    assert reopened["status"] == "in_progress"
    assert reopened["counts"]["shortfall"] == 1
    assert reopened["closures"] == [original_closure]

    # Closure evidence is immutable: QC reject, refresh and reopen must not
    # change the export bytes or the CLI artifact bytes.
    second_bytes, second_output = export_closure("closure-export-after")
    assert second_bytes == first_bytes
    assert {path.name: path.read_bytes() for path in second_output.iterdir()
            if path.is_file()} == first_files
