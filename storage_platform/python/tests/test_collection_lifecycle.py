"""HTTP coverage for the P1 completion lifecycle, observation export and pending returns."""

from __future__ import annotations

from datetime import datetime, timezone
import hashlib
import json
from types import SimpleNamespace
from uuid import uuid4

import pytest
import requests

from sp_admin import collection_export
from sp_client.client import StorageClient
from test_active_learning_workflow import _fixed_bundle
from test_collection_tasks import _act, _assignment, _attempt, _get, _post, server

pytestmark = pytest.mark.usefixtures("server")

_ROUTE = "/v1/collection-tasks"


def _bytes(doc):
    return (json.dumps(doc, ensure_ascii=False, sort_keys=True) + "\n").encode()


def _hash(data):
    return hashlib.sha256(data).hexdigest()


def _artifact(server, tmp_path, doc, name="artifact"):
    with StorageClient(server.endpoint, server.token, str_project=server.project,
                       path_state_dir=tmp_path / f"uploads-{name}") as client:
        return _fixed_bundle(client, tmp_path / name, {"episode.json": doc},
                             "episode.json")[0]["episode.json"]


def _publish_declaration(server, tmp_path, task, order, transfer, attempts,
                         outbound_transfer, name):
    """Publish a structurally valid return manifest without requiring the outbound record."""
    manifest = {
        "schema_version": 1,
        "direction": "return",
        "transfer_id": transfer,
        "created_at": datetime.now(timezone.utc).isoformat(timespec="seconds"),
        "outbound_transfer_id": outbound_transfer,
        "collection_task_ref": task["ref"],
        "execution_order_ref": order["ref"],
        "files": [],
        "episodes": [],
        "execution_events": [],
    }
    files = {}
    for n, attempt in enumerate(attempts):
        path = f"episodes/{n}.json"
        data = files[path] = _bytes(attempt)
        digest = _hash(data)
        manifest["files"].append(
            {"path": path, "size_bytes": len(data), "sha256": digest})
        manifest["episodes"].append(
            {"episode_id": attempt["episode_id"], "path": path, "sha256": digest})
    files["manifest.json"] = _bytes(manifest)
    checksums = "".join(f"{_hash(data)}  {path}\n"
                        for path, data in sorted(files.items()))
    files["checksums.sha256"] = checksums.encode()
    with StorageClient(server.endpoint, server.token, str_project=server.project,
                       path_state_dir=tmp_path / f"uploads-{name}") as client:
        return _fixed_bundle(client, tmp_path / name, files,
                             "manifest.json")[0]["manifest.json"]


def test_capability_and_lifecycle_gates(server, tmp_path):
    capability = _get(server, "/capability")
    assert capability["task_lifecycle_enabled"] is True
    assert capability["pending_returns_enabled"] is True
    assert capability["observation_export_enabled"] is True
    assert capability["enabled"] is True

    task = _assignment(server, "lifecycle-gates")
    order = task["orders"][0]
    suffix = f"/{task['collection_task_id']}"

    _post(server, f"{suffix}/pending-acceptance",
          {"expected_state_version": task["state_version"] + 1, "reason": "现场结束"},
          n_status=409)
    _post(server, f"{suffix}/pending-acceptance", {"reason": "缺版本"}, n_status=400)
    pending = _act(server, task, "pending-acceptance", reason="现场工作结束")
    assert pending["status"] == "pending_acceptance"
    assert pending["state_version"] == task["state_version"] + 1

    _act(server, pending, "orders", n_status=409, operator_id="op2",
         robot_id="robot2", allocated_count=1)
    _act(server, pending, "handovers", n_status=409,
         execution_order_id=order["execution_order_id"], transfer_id="pending-issue")
    _act(server, pending, "revisions", n_status=409, reason="待验收不改要求",
         target_count=2)
    _act(server, pending, "orders/" + order["execution_order_id"] + "/revisions",
         n_status=409, reason="待验收不替换", execution_order_ref=order["ref"],
         operator_id="op2", robot_id="robot2", allocated_count=1)

    # Existing-order disposal and delivery remain available while pending.
    disposed = _act(server, pending, "dispositions",
                    execution_order_id=order["execution_order_id"],
                    disposition="cancel_unconfirmed", reason="人工登记未确认取消")
    attempt = _attempt(task, order, "pending-unsaved", "batch-pending",
                       str_status="not_saved")
    registered = _act(server, disposed, "episodes",
                      execution_order_id=order["execution_order_id"],
                      artifact=_artifact(server, tmp_path, attempt))
    assert registered["counts"]["not_saved_count"] == 1
    refreshed = _act(server, registered, "refresh")
    assert refreshed["status"] == "pending_acceptance"

    resumed = _act(server, refreshed, "resume", reason="继续补采")
    assert resumed["status"] == "in_progress"
    assigned = _act(server, resumed, "orders", operator_id="op2", robot_id="robot2",
                    allocated_count=1)
    assert len(assigned["orders"]) == 2


def test_observation_export_is_fresh_and_validated_by_cli(server, tmp_path):
    task = _assignment(server, "observation-export")
    order = task["orders"][0]
    suffix = f"/{task['collection_task_id']}"
    attempt = _attempt(task, order, "observation-unsaved", "batch-obs",
                       str_status="not_saved")
    task = _act(server, task, "episodes", execution_order_id=order["execution_order_id"],
                artifact=_artifact(server, tmp_path, attempt))

    res = requests.get(
        server.endpoint + _ROUTE + f"{suffix}/observation/export",
        headers=server.reader,
        params={"expected_state_version": task["state_version"]}, timeout=30)
    assert res.status_code == 200, res.text
    body = res.json()
    assert body["schema_version"] == 1
    assert body["kind"] == "observation"
    assert body["collection_task_ref"] == task["ref"]
    assert body["state_version"] == task["state_version"]
    assert body["observation_complete"] is True
    assert body["episode_evidence_count"] == len(body["episodes"]) == 1
    assert body["episode_evidence_sha256"] == collection_export.canonical_json_sha256(
        body["episodes"])
    assert body["counts"]["registered_attempt_count"] == 1
    assert body["counts"]["not_saved_count"] == 1
    assert body["counts"]["qualified_count"] == 0

    path_input = tmp_path / "observation.json"
    path_input.write_bytes(res.content)
    path_output = tmp_path / "observation-out"
    assert collection_export.cmd_collection_export(SimpleNamespace(
        input=str(path_input), output=str(path_output), manifest=False, json=False)) == 0
    assert (path_output / "evidence.json").read_bytes() == res.content

    stale = requests.get(
        server.endpoint + _ROUTE + f"{suffix}/observation/export",
        headers=server.reader, params={"expected_state_version": 1}, timeout=15)
    assert stale.status_code == 409
    assert stale.json()["error"]["code"] == "version_conflict"

    missing = requests.get(
        server.endpoint + _ROUTE + f"{suffix}/observation/export",
        headers=server.reader, timeout=15)
    assert missing.status_code == 400


def test_cancel_is_terminal_and_late_facts_get_no_credit(server, tmp_path):
    task = _assignment(server, "cancel-task")
    order = task["orders"][0]
    suffix = f"/{task['collection_task_id']}"
    outbound = _act(server, task, "handovers",
                    execution_order_id=order["execution_order_id"],
                    transfer_id="cancel-outbound")

    cancelled = _act(server, task, "cancel", reason="设备不足，明确未达标取消")
    assert cancelled["status"] == "cancelled"
    assert cancelled["equipment_status_asserted"] is False
    fixed_counts = cancelled["counts"]
    fixed_version = cancelled["state_version"]

    _act(server, cancelled, "orders", n_status=409, operator_id="op2",
         robot_id="robot2", allocated_count=1)
    _act(server, cancelled, "resume", n_status=409, reason="取消是终态")
    _act(server, cancelled, "refresh", n_status=409)
    _act(server, cancelled, "close", n_status=409, reason="取消后不能结项")
    _act(server, cancelled, "reopen", n_status=409, reason="取消后不能重开")
    _act(server, cancelled, "episodes", n_status=409,
         execution_order_id=order["execution_order_id"],
         artifact=_artifact(server, tmp_path, _attempt(
             task, order, "cancel-register", "batch-cancel", str_status="not_saved")))

    late = _attempt(task, order, "cancel-late", "batch-cancel", str_status="not_saved")
    artifact = _publish_declaration(server, tmp_path, task, order, "cancel-return",
                                    [late], outbound["transfer_id"], "cancel-return")
    receipt = _post(server, f"{suffix}/returns", {"artifact": artifact})
    assert receipt["status"] == "rejected"
    assert receipt["items"][0]["code"] == "task_cancelled"
    observed = _get(server, suffix)
    assert observed["status"] == "cancelled"
    assert observed["state_version"] == fixed_version
    assert observed["counts"] == fixed_counts


def test_pending_return_promotes_with_full_artifact_pin(server, tmp_path):
    task = _assignment(server, "pending-return")
    order = task["orders"][0]
    suffix = f"/{task['collection_task_id']}"
    transfer = "pending-transfer"
    outbound_transfer = "pending-late-outbound"
    attempt = _attempt(task, order, "pending-episode", "batch-pending-return",
                       str_status="not_saved")
    artifact_a = _publish_declaration(
        server, tmp_path, task, order, transfer, [attempt], outbound_transfer,
        "pending-a")

    pending = _post(server, f"{suffix}/returns", {"artifact": artifact_a})
    assert pending["status"] == "pending_reference"
    assert pending["transfer_id"] == transfer
    assert pending["missing_dependency"]["code"] == "outbound_reference_missing"
    assert pending["affects_counts"] is False
    assert pending["counts"]["registered_attempt_count"] == 0
    before = _get(server, suffix)
    assert pending["counts"] == before["counts"]
    assert _get(server, f"{suffix}/returns/{transfer}") == pending
    assert [(item["transfer_id"], item["status"])
            for item in _get(server, f"{suffix}/returns")["items"]] == [
                (transfer, "pending_reference")]

    # A second task cannot claim the same project-wide transfer identity.
    other = _assignment(server, "pending-return-other")
    other_order = other["orders"][0]
    other_artifact = _publish_declaration(
        server, tmp_path, other, other_order, transfer, [attempt], outbound_transfer,
        "pending-other")
    other_suffix = f"/{other['collection_task_id']}"
    conflict_other = _post(server, f"{other_suffix}/returns",
                           {"artifact": other_artifact}, n_status=409)
    assert conflict_other["error"]["code"] == "transfer_conflict"

    # Wrong task pin never becomes pending.
    wrong = _publish_declaration(server, tmp_path, other, other_order,
                                 "wrong-ref-return", [attempt], outbound_transfer,
                                 "pending-wrong-ref")
    wrong_error = _post(server, f"{suffix}/returns", {"artifact": wrong}, n_status=409)
    assert wrong_error["error"]["code"] == "reference_mismatch"

    _act(server, task, "handovers", execution_order_id=order["execution_order_id"],
         transfer_id=outbound_transfer)

    # Same manifest bytes in a different published package must not promote the pin.
    artifact_b = _publish_declaration(
        server, tmp_path, task, order, transfer, [attempt], outbound_transfer,
        "pending-b")
    changed = _post(server, f"{suffix}/returns", {"artifact": artifact_b}, n_status=409)
    assert changed["error"]["code"] == "transfer_conflict"

    final = _post(server, f"{suffix}/returns", {"artifact": artifact_a},
                  str_key="pending-promote")
    assert final["status"] == "accepted"
    assert final["items"][0]["status"] == "accepted"
    assert final["pending_reference"]["received_at"] == pending["received_at"]
    assert final["pending_reference"]["artifact"] == artifact_a
    assert _get(server, f"{suffix}/returns/{transfer}") == final
    assert [(item["transfer_id"], item["status"])
            for item in _get(server, f"{suffix}/returns")["items"]] == [
                (transfer, "accepted")]
    after = _get(server, suffix)
    assert after["counts"]["not_saved_count"] == 1

    replay = _post(server, f"{suffix}/returns", {"artifact": artifact_a},
                   str_key="pending-replay")
    assert replay["received_at"] == final["received_at"]
    assert replay["items"] == final["items"]
