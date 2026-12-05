"""HTTP contract for immutable collection-task revisions (Pass 2)."""

from __future__ import annotations

from datetime import datetime, timezone
import json

import requests

from sp_admin import collection as collection_tool
from sp_client.client import StorageClient
from test_active_learning_recollection_recheck import _evidence_with_identity, _raw_source
from test_active_learning_workflow import _fixed_bundle
from test_collection_tasks import _act, _assignment, _attempt, _get, _post, server
from test_quality_workflow import _complete_qc, _flow, _review, _source, _submit

_DEMAND = {
    "task_id": "pick_cup",
    "scene_id": "table_01",
    "instruction": "抓住杯子",
    "owner_id": "collector-lead",
    "target_count": 1,
    "reason": "补采桌面示范",
}
_ASSIGNMENT = {"operator_id": "operator-one", "robot_id": "robot-one", "allocated_count": 1}
_ROUTE = "/v1/collection-tasks"


def _create(server, str_key="revision-create"):
    return _post(server, "", _DEMAND, n_status=201, str_key=str_key)


def _confirm(server, task):
    return _post(server, f"/{task['collection_task_id']}/confirm",
                 {"expected_state_version": task["state_version"]})


def _revise(server, task, **changes):
    return _post(server, f"/{task['collection_task_id']}/revisions",
                 {"expected_state_version": task["state_version"], "reason": "需求变更", **changes})


def _activate(server, task, revision):
    return _post(server, f"/{task['collection_task_id']}/revisions/{revision}/activate",
                 {"expected_state_version": task["state_version"], "reason": "启用新版本"})


def _discard(server, task, revision):
    return _post(server, f"/{task['collection_task_id']}/revisions/{revision}/discard",
                 {"expected_state_version": task["state_version"], "reason": "不再需要此版本"})


def _revision_rows(js_doc):
    if isinstance(js_doc, list):
        return js_doc
    rows = js_doc.get("items", js_doc.get("revisions"))
    assert isinstance(rows, list), js_doc
    return rows


def _utc(str_value):
    return datetime.fromisoformat(str_value.replace("Z", "+00:00"))


def _issue(server, task, order, transfer):
    return _act(server, task, "handovers", execution_order_id=order["execution_order_id"],
                transfer_id=transfer)


def _now():
    return datetime.now(timezone.utc).isoformat(timespec="seconds")


def _pinned_attempt(task, order, episode_id, *, batch="revision-batch"):
    return {
        "schema_version": 1,
        "episode_id": episode_id,
        "task_id": task["task_id"],
        "scene_id": task["scene_id"],
        "collection_batch_id": batch,
        "collection_task_ref": task["ref"],
        "execution_order_ref": order["ref"],
        "operator_id": order["operator_id"],
        "robot_id": order["robot_id"],
        "instruction": task["instruction"],
        "started_at": _now(),
        "recording_status": "not_saved",
    }


def _packed_return(client, path_root, outbound, transfer, attempt=None, *, events=None,
                   at=None):
    path_root.mkdir(parents=True, exist_ok=True)
    path_envelope = path_root / "issue.json"
    path_envelope.write_text(json.dumps(outbound, ensure_ascii=False), encoding="utf-8")
    path_outbound = path_root / "outbound"
    assert collection_tool.unpack_issue_envelope(path_envelope, path_outbound)["valid"]
    v_attempts = [] if attempt is None else [attempt]
    path_attempts = []
    for n_index, js_attempt in enumerate(v_attempts):
        path_attempt = path_root / f"attempt-{n_index}.json"
        path_attempt.write_text(json.dumps(js_attempt, ensure_ascii=False), encoding="utf-8")
        path_attempts.append(path_attempt)
    v_events = []
    for n_index, js_event in enumerate(events or []):
        path_event = path_root / f"event-{n_index}.json"
        path_event.write_text(json.dumps(js_event, ensure_ascii=False), encoding="utf-8")
        v_events.append(path_event)
    path_return = path_root / "return"
    report = collection_tool.pack_return(
        path_return, transfer, at or _now(), path_outbound, None, None,
        path_attempts, v_events, None)
    assert report["valid"], report
    files = {path.relative_to(path_return).as_posix(): path.read_bytes()
             for path in path_return.rglob("*") if path.is_file()}
    return _fixed_bundle(client, path_root / "upload", files,
                         "manifest.json")[0]["manifest.json"]


def _cancel_event(order, record_id, occurred_at, str_request_id="cancel-1"):
    return {
        "record_id": record_id,
        "producer": {"component": "robot-one/cancel", "version": "1"},
        "event_seq": 1,
        "event_type": "cancel_received",
        "occurred_at": occurred_at,
        "operator_id": order["operator_id"],
        "robot_id": order["robot_id"],
        "execution_order_ref": order["ref"],
        "cancel_request_id": str_request_id,
    }


def test_revision_draft_activation_keeps_history(server):
    capability = _get(server, "/capability")
    assert capability["revisions_enabled"] is True
    task = _confirm(server, _create(server))
    task_id = task["collection_task_id"]
    assert task["revision"] == 1
    r1_before = _get(server, f"/{task_id}")
    assert r1_before["revision"] == 1
    assert r1_before["instruction"] == _DEMAND["instruction"]

    revised = _revise(server, task, instruction="抓住红色杯子", target_count=2)
    assert revised["revision"] == 2
    assert revised["status"] == "draft"
    assert revised["ref"]["revision"] == 2

    # Active r1 is untouched while r2 is only a draft.
    active = _get(server, f"/{task_id}")
    assert active["revision"] == 1
    assert active["instruction"] == _DEMAND["instruction"]
    assert active["target_count"] == _DEMAND["target_count"]
    r1 = _get(server, f"/{task_id}", revision=1)
    r2 = _get(server, f"/{task_id}", revision=2)
    assert r1["revision"] == 1 and r1["instruction"] == _DEMAND["instruction"]
    assert r2["revision"] == 2 and r2["instruction"] == "抓住红色杯子"
    assert r2["target_count"] == 2
    assert {row["revision"] for row in _revision_rows(_get(server, f"/{task_id}/revisions"))} >= {1, 2}

    activated = _activate(server, active, 2)
    assert activated["revision"] == 2
    assert activated["status"] == "active"
    active_after = _get(server, f"/{task_id}")
    assert active_after["revision"] == 2
    assert active_after["instruction"] == "抓住红色杯子"

    # r1 remains fixed and readable after activation.
    r1_after = _get(server, f"/{task_id}", revision=1)
    assert r1_after["revision"] == 1
    assert r1_after["instruction"] == _DEMAND["instruction"]
    assert r1_after["target_count"] == _DEMAND["target_count"]
    assert r1_after["ref"] == r1_before["ref"]


def test_revision_stale_and_wrong_tenant(server):
    task = _confirm(server, _create(server, "revision-stale"))
    task_id = task["collection_task_id"]
    _revise(server, task, instruction="已提交的新指令")

    error = _post(server, f"/{task_id}/revisions",
                  {"expected_state_version": task["state_version"],
                   "reason": "使用过期版本再次修订", "instruction": "不应生效"},
                  n_status=409)
    assert error["error"]["code"] in {"version_conflict", "task_conflict"}

    _get(server, f"/{task_id}", headers=server.other, n_status=404)
    _get(server, f"/{task_id}/revisions", headers=server.other, n_status=404)
    _post(server, f"/{task_id}/revisions",
          {"expected_state_version": 1, "reason": "跨项目修订", "instruction": "不应生效"},
          headers=server.other, n_status=404)


def test_discarded_revision_number_is_not_reused(server):
    task = _confirm(server, _create(server, "revision-discard"))
    task_id = task["collection_task_id"]
    discarded_revision = _revise(server, task, instruction="临时版本")
    assert discarded_revision["revision"] == 2

    active = _get(server, f"/{task_id}")
    assert active["revision"] == 1
    _discard(server, active, 2)
    active_after = _get(server, f"/{task_id}")
    assert active_after["revision"] == 1
    assert active_after["instruction"] == _DEMAND["instruction"]

    replacement = _revise(server, active_after, instruction="替代版本")
    assert replacement["revision"] == 3
    replacement_detail = _get(server, f"/{task_id}", revision=3)
    assert replacement_detail["instruction"] == "替代版本"


def test_closure_export_route_is_project_scoped(server):
    task = _create(server, "revision-closure")
    task_id = task["collection_task_id"]
    closure_id = "0" * 32
    _get(server, f"/{task_id}/closures/{closure_id}/export", n_status=404)
    _get(server, f"/{task_id}/closures/{closure_id}/export", headers=server.other, n_status=404)
    _get(server, f"/{task_id}/closures/not-32-hex/export", n_status=400)


def test_revise_rejects_empty_change_set(server):
    task = _create(server, "revision-empty")
    error = _post(server, f"/{task['collection_task_id']}/revisions",
                  {"expected_state_version": task["state_version"], "reason": "没有字段变化"},
                  n_status=400)
    assert error["error"]["code"] == "invalid_request"

    confirmed = _confirm(server, task)
    error = _post(server, f"/{task['collection_task_id']}/revisions",
                  {"expected_state_version": confirmed["state_version"],
                   "reason": "字段值未变化", "instruction": _DEMAND["instruction"]},
                  n_status=409)
    assert error["error"]["code"] == "no_changes"


def test_get_revision_parameter_validation(server):
    task = _create(server, "revision-query")
    task_id = task["collection_task_id"]
    _get(server, f"/{task_id}", revision=0, n_status=400)
    _get(server, f"/{task_id}", revision="abc", n_status=400)
    _get(server, f"/{task_id}", revision=1, unknown=1, n_status=400)


def test_revision_return_uses_original_issue_and_keeps_counts(server, tmp_path):
    assert _get(server, "/capability")["revisions_enabled"] is True
    r1 = _confirm(server, _create(server, "revision-return"))
    r1 = _act(server, r1, "orders", **_ASSIGNMENT)
    task_id = r1["collection_task_id"]
    str_suffix = f"/{task_id}"
    r1_confirmed_at = r1["confirmed_at"]
    r1_order = r1["orders"][0]
    r1_outbound = _issue(server, r1, r1_order, "r1-outbound")

    draft = _revise(server, r1, instruction="第二版指令", target_count=2)
    assert draft["revision"] == 2
    r1_current = _get(server, str_suffix)
    assert r1_current["revision"] == 1
    activated = _activate(server, r1_current, 2)
    assert activated["revision"] == 2
    active_r2 = _get(server, str_suffix)
    assert active_r2["revision"] == 2
    assert active_r2["ref"]["revision"] == 2
    assert _utc(active_r2["confirmed_at"]) >= _utc(r1_confirmed_at)

    r1_detail = _get(server, str_suffix, revision=1)
    assert r1_detail["ref"] == r1["ref"]
    assert r1_detail["confirmed_at"] == r1_confirmed_at

    r2_order_state = _act(server, active_r2, "orders", **_ASSIGNMENT)
    r2_order = r2_order_state["orders"][0]
    assert r2_order["collection_task_ref"] == active_r2["ref"]
    r2_current = _get(server, str_suffix)
    r2_outbound = _issue(server, r2_current, r2_order, "r2-outbound")
    r2_before = _get(server, str_suffix)
    assert r2_before["counts"]["not_saved_count"] == 0

    with StorageClient(server.endpoint, server.token, str_project=server.project,
                       path_state_dir=tmp_path / "revision-return-uploads") as client:
        r1_attempt = _pinned_attempt(r1, r1_order, "cross-revision-episode")
        r1_artifact = _packed_return(client, tmp_path / "r1-return",
                                     r1_outbound, "r1-return", r1_attempt)
        r1_receipt = _post(server, f"{str_suffix}/returns", {"artifact": r1_artifact})
        assert r1_receipt["task_revision"] == 1
        assert r1_receipt["collection_task_ref"] == r1["ref"]
        assert r1_receipt["execution_order_ref"] == r1_order["ref"]
        assert [item["status"] for item in r1_receipt["items"]] == ["accepted"]
        assert _get(server, f"{str_suffix}/returns/r1-return")["task_revision"] == 1

        r2_after_r1 = _get(server, str_suffix)
        assert r2_after_r1["counts"] == r2_before["counts"]
        assert r2_after_r1["counts"]["not_saved_count"] == 0
        r1_after_r1 = _get(server, str_suffix, revision=1)
        assert r1_after_r1["counts"]["not_saved_count"] == 1
        assert any(row["episode_id"] == "cross-revision-episode"
                   for row in r1_after_r1["episodes"])

        r2_attempt = _pinned_attempt(active_r2, r2_order, "r2-episode")
        r2_artifact = _packed_return(client, tmp_path / "r2-return",
                                     r2_outbound, "r2-return", r2_attempt)
        r2_receipt = _post(server, f"{str_suffix}/returns", {"artifact": r2_artifact})
        assert r2_receipt["task_revision"] == 2
        assert r2_receipt["collection_task_ref"] == active_r2["ref"]
        assert [item["status"] for item in r2_receipt["items"]] == ["accepted"]
        r2_after = _get(server, str_suffix)
        assert r2_after["counts"]["not_saved_count"] == 1
        assert _get(server, str_suffix, revision=1)["counts"]["not_saved_count"] == 1

        r2_current = _get(server, str_suffix)
        dup_outbound = _issue(server, r2_current, r2_order, "r2-outbound-dup")
        dup_attempt = _pinned_attempt(active_r2, r2_order, "cross-revision-episode")
        dup_artifact = _packed_return(client, tmp_path / "r2-dup",
                                      dup_outbound, "r2-dup", dup_attempt)
        dup_receipt = _post(server, f"{str_suffix}/returns", {"artifact": dup_artifact})
        assert dup_receipt["items"] == [{
            "episode_id": "cross-revision-episode",
            "status": "conflict",
            "code": "episode_conflict",
        }]
        assert _get(server, str_suffix)["counts"] == r2_after["counts"]
        assert _get(server, str_suffix, revision=1)["counts"] == r1_after_r1["counts"]


def test_order_revision_supersedes_and_old_return_does_not_credit(server, tmp_path):
    task = _assignment(server, "order-revision-lifecycle")
    task_id = task["collection_task_id"]
    str_suffix = f"/{task_id}"
    old_order = task["orders"][0]
    old_id = old_order["execution_order_id"]
    old_ref = old_order["ref"]
    old_outbound = _issue(server, task, old_order, "old-outbound")

    chain = _get(server, f"{str_suffix}/orders/{old_id}/revisions")
    assert chain["collection_task_id"] == task_id
    assert chain["execution_order_id"] == old_id
    old_item = next(row for row in chain["items"] if row["execution_order_id"] == old_id)
    assert old_item["ref"] == old_ref
    assert old_item["superseded"] is False
    assert old_item["cancel_status"] == "none"

    js_body = {
        "expected_state_version": task["state_version"],
        "execution_order_ref": old_ref,
        "operator_id": "operator-two",
        "robot_id": "robot-two",
        "allocated_count": 2,
        "reason": "换人换机",
    }
    new_order = _post(server, f"{str_suffix}/orders/{old_id}/revisions", js_body)
    new_id = new_order["execution_order_id"]
    assert new_id != old_id
    assert new_order["supersedes"] == old_ref
    assert new_order["supersedes_order_id"] == old_id
    assert new_order["status"] == "open"
    assert new_order["task_revision"] == 1

    error = _post(server, f"{str_suffix}/orders/{old_id}/revisions", js_body, n_status=409)
    assert error["error"]["code"] == "version_conflict"
    _get(server, f"{str_suffix}/orders/{old_id}/revisions", headers=server.other,
         n_status=404)
    _post(server, f"{str_suffix}/orders/{old_id}/revisions", js_body,
          headers=server.other, n_status=404)

    chain = _get(server, f"{str_suffix}/orders/{old_id}/revisions")
    old_item = next(row for row in chain["items"] if row["execution_order_id"] == old_id)
    new_item = next(row for row in chain["items"] if row["execution_order_id"] == new_id)
    assert old_item["superseded"] is True
    assert old_item["ref"] == old_ref
    assert new_item["superseded"] is False
    assert new_item["supersedes"] == old_ref
    assert new_item["supersedes_order_id"] == old_id

    current = _get(server, str_suffix)
    old_in_current = next(row for row in current["orders"]
                          if row["execution_order_id"] == old_id)
    assert old_in_current["ref"] == old_ref
    assert old_in_current["superseded"] is True

    with StorageClient(server.endpoint, server.token, str_project=server.project,
                       path_state_dir=tmp_path / "order-revision-uploads") as client:
        new_outbound = _issue(server, current, new_order, "new-outbound")
        new_attempt = _pinned_attempt(current, new_order, "new-order-episode")
        new_artifact = _packed_return(client, tmp_path / "new-order-return",
                                      new_outbound, "new-order-return", new_attempt)
        new_receipt = _post(server, f"{str_suffix}/returns", {"artifact": new_artifact})
        assert [item["status"] for item in new_receipt["items"]] == ["accepted"]
        after_new = _get(server, str_suffix)
        assert after_new["counts"]["not_saved_count"] == 1

        old_attempt = _pinned_attempt(task, old_order, "old-order-late")
        old_artifact = _packed_return(client, tmp_path / "old-late-return",
                                      old_outbound, "old-late-return", old_attempt)
        res = requests.post(
            f"{server.endpoint}{_ROUTE}{str_suffix}/returns",
            headers={**server.headers, "Idempotency-Key": "old-late-return"},
            json={"artifact": old_artifact}, timeout=30)
    assert res.status_code in (200, 409), res.text
    if res.status_code == 409:
        assert res.json()["error"]["code"] == "order_superseded"
    else:
        assert [item["status"] for item in res.json()["items"]] == ["rejected"]
    after_old = _get(server, str_suffix)
    assert after_old["counts"] == after_new["counts"]
    assert all(row["episode_id"] != "old-order-late" for row in after_old["episodes"])


def test_cancel_request_requires_matching_received_event(server, tmp_path):
    task = _assignment(server, "cancel-lifecycle")
    task_id = task["collection_task_id"]
    str_suffix = f"/{task_id}"
    order = task["orders"][0]
    order_id = order["execution_order_id"]
    order_ref = order["ref"]
    outbound = _issue(server, task, order, "cancel-outbound")
    counts_before = task["counts"]

    requested = _post(server, f"{str_suffix}/orders/{order_id}/cancel-request", {
        "expected_state_version": task["state_version"],
        "execution_order_ref": order_ref,
        "request_id": "cancel-1",
        "reason": "请求取消",
    })
    assert requested["status"] == "requested"

    error = _post(server, f"{str_suffix}/orders/{order_id}/cancel-request", {
        "expected_state_version": task["state_version"],
        "execution_order_ref": order_ref,
        "request_id": "cancel-1",
        "reason": "过期版本",
    }, n_status=409)
    assert error["error"]["code"] == "version_conflict"

    confirm_base = {
        "execution_order_ref": order_ref,
        "producer": {"component": "robot-one/cancel", "version": "1"},
        "occurred_at": _now(),
        "reason": "收到取消回执",
    }
    error = _post(server, f"{str_suffix}/orders/{order_id}/cancel-confirm", {
        "expected_state_version": requested["state_version"],
        "request_id": "cancel-1",
        "cancel_record_id": "cancel-evt-missing",
        **confirm_base,
    }, n_status=409)
    assert error["error"]["code"] == "cancel_conflict"

    error = _post(server, f"{str_suffix}/orders/{order_id}/cancel-confirm", {
        "expected_state_version": requested["state_version"],
        "request_id": "cancel-other",
        "cancel_record_id": "cancel-evt-missing",
        **confirm_base,
    }, n_status=409)
    assert error["error"]["code"] == "cancel_conflict"
    _post(server, f"{str_suffix}/orders/{order_id}/cancel-request", {
        "expected_state_version": requested["state_version"],
        "execution_order_ref": order_ref,
        "request_id": "cancel-1",
        "reason": "跨项目",
    }, headers=server.other, n_status=404)

    with StorageClient(server.endpoint, server.token, str_project=server.project,
                       path_state_dir=tmp_path / "cancel-uploads") as client:
        before = _cancel_event(order, "cancel-evt-before", "2020-01-01T00:00:00Z")
        before_artifact = _packed_return(client, tmp_path / "cancel-before",
                                         outbound, "cancel-before", None, events=[before])
        before_receipt = _post(server, f"{str_suffix}/returns",
                               {"artifact": before_artifact})
        assert before_receipt["execution_events"][0]["status"] == "accepted"

        current = _get(server, str_suffix)
        error = _post(server, f"{str_suffix}/orders/{order_id}/cancel-confirm", {
            "expected_state_version": current["state_version"],
            "execution_order_ref": order_ref,
            "request_id": "cancel-1",
            "cancel_record_id": "cancel-evt-before",
            "producer": before["producer"],
            "occurred_at": before["occurred_at"],
            "reason": "回执早于取消请求",
        }, n_status=409)
        assert error["error"]["code"] == "cancel_conflict"

        wrong_request = _cancel_event(order, "cancel-evt-other", _now(), "cancel-other")
        wrong_artifact = _packed_return(client, tmp_path / "cancel-other",
                                        outbound, "cancel-other", None, events=[wrong_request])
        wrong_receipt = _post(server, f"{str_suffix}/returns",
                              {"artifact": wrong_artifact})
        assert wrong_receipt["execution_events"][0]["status"] == "accepted"
        current = _get(server, str_suffix)
        error = _post(server, f"{str_suffix}/orders/{order_id}/cancel-confirm", {
            "expected_state_version": current["state_version"],
            "execution_order_ref": order_ref,
            "request_id": "cancel-1",
            "cancel_record_id": "cancel-evt-other",
            "producer": wrong_request["producer"],
            "occurred_at": wrong_request["occurred_at"],
            "reason": "回执属于其他取消请求",
        }, n_status=409)
        assert error["error"]["code"] == "cancel_conflict"

        exact = _cancel_event(order, "cancel-evt-exact", _now())
        exact_artifact = _packed_return(client, tmp_path / "cancel-exact",
                                        outbound, "cancel-exact", None, events=[exact])
        exact_receipt = _post(server, f"{str_suffix}/returns",
                              {"artifact": exact_artifact})
        assert exact_receipt["execution_events"][0]["status"] == "accepted"

        current = _get(server, str_suffix)
        confirmed = _post(server, f"{str_suffix}/orders/{order_id}/cancel-confirm", {
            "expected_state_version": current["state_version"],
            "execution_order_ref": order_ref,
            "request_id": "cancel-1",
            "cancel_record_id": "cancel-evt-exact",
            "producer": exact["producer"],
            "occurred_at": exact["occurred_at"],
            "reason": "回执与请求一致",
        })
    assert confirmed["status"] == "confirmed"
    after = _get(server, str_suffix)
    assert after["status"] == "in_progress"
    assert after["closures"] == []
    assert after["counts"] == counts_before
    order_after = next(row for row in after["orders"]
                       if row["execution_order_id"] == order_id)
    assert order_after["status"] == "cancelled"


def test_close_gate_covers_historical_and_active_orders(server, tmp_path):
    """r2 activation must not erase r1's unresolved order from the close gate."""
    task = _assignment(server, "revision-close-gate")
    task_id = task["collection_task_id"]
    str_suffix = f"/{task_id}"
    r1_order = task["orders"][0]
    task = _act(server, task, "orders", operator_id="operator-two",
                robot_id="robot-two", allocated_count=1)
    r1_cancel_order = next(row for row in task["orders"]
                           if row["execution_order_id"] != r1_order["execution_order_id"])

    with StorageClient(server.endpoint, server.token, str_project=server.project,
                       path_state_dir=tmp_path / "close-gate-uploads") as client:
        # r1 keeps a real delivery that later stays historical, not re-credited to r2.
        r1_outbound = _issue(server, task, r1_order, "r1-history-outbound")
        r1_attempt = _attempt(task, r1_order, "r1-historical-episode", "r1-history-batch",
                              str_status="not_saved")
        r1_artifact = _packed_return(client, tmp_path / "r1-history",
                                     r1_outbound, "r1-history", r1_attempt,
                                     at=datetime.now(timezone.utc).isoformat(timespec="seconds"))
        r1_receipt = _post(server, f"{str_suffix}/returns", {"artifact": r1_artifact})
        assert r1_receipt["items"][0]["status"] == "accepted"
        task = _get(server, str_suffix)
        assert task["counts"]["not_saved_count"] == 1
        r1_ref = task["ref"]
        r1_cancel_outbound = _issue(server, task, r1_cancel_order, "r1-cancel-outbound")

        # r2 is only a draft; the active r1 order must already block close.
        task = _revise(server, task, owner_id="collector-lead-2")
        assert task["revision"] == 2 and task["status"] == "draft"
        task = _activate(server, _get(server, str_suffix), 2)
        assert task["revision"] == 2
        error = _act(server, task, "close", n_status=409, reason="旧单仍未处置")
        assert error["error"]["code"] == "invalid_state"
        assert error["error"]["details"]["order_revision"] == 1
        assert error["error"]["details"]["execution_order_id"] in {
            r1_order["execution_order_id"], r1_cancel_order["execution_order_id"]}

        # A new active order can be created while the old one stays unresolved.
        task = _get(server, str_suffix)
        assert task["revision"] == 2
        task = _act(server, task, "orders", **_ASSIGNMENT)
        r2_order = next(row for row in task["orders"]
                        if row["execution_order_id"] not in {
                            r1_order["execution_order_id"],
                            r1_cancel_order["execution_order_id"]})
        assert r2_order["task_revision"] == 2
        error = _act(server, task, "close", n_status=409, reason="新单也仍未处置")
        assert error["error"]["code"] == "invalid_state"

        # Exact r1 dispositions: documented report on one order, confirmed cancel on the other.
        task = _act(server, task, "dispositions",
                    execution_order_id=r1_order["execution_order_id"],
                    disposition="reported_done", reason="收到 r1 结束报告")
        requested = _post(server, f"{str_suffix}/orders/"
                          f"{r1_cancel_order['execution_order_id']}/cancel-request", {
                              "expected_state_version": task["state_version"],
                              "execution_order_ref": r1_cancel_order["ref"],
                              "request_id": "cancel-r1-order",
                              "reason": "r1 旧单取消",
                          })
        assert requested["status"] == "requested"
        event_at = datetime.now(timezone.utc).isoformat(timespec="seconds")
        cancel_event = {**_cancel_event(r1_cancel_order, "cancel-r1-event", event_at,
                                        "cancel-r1-order"),
                        "producer": {"component": "robot-two/cancel", "version": "1"}}
        cancel_artifact = _packed_return(client, tmp_path / "r1-cancel",
                                         r1_cancel_outbound, "r1-cancel", None,
                                         events=[cancel_event], at=event_at)
        cancel_receipt = _post(server, f"{str_suffix}/returns",
                               {"artifact": cancel_artifact})
        assert cancel_receipt["execution_events"][0]["status"] == "accepted"
        task = _get(server, str_suffix)
        confirmed = _post(server, f"{str_suffix}/orders/"
                          f"{r1_cancel_order['execution_order_id']}/cancel-confirm", {
                              "expected_state_version": task["state_version"],
                              "execution_order_ref": r1_cancel_order["ref"],
                              "request_id": "cancel-r1-order",
                              "cancel_record_id": "cancel-r1-event",
                              "producer": cancel_event["producer"],
                              "occurred_at": cancel_event["occurred_at"],
                              "reason": "收到 r1 取消回执",
                          })
        assert confirmed["status"] == "confirmed"
        task = _get(server, str_suffix)
        r1_cancel_view = _get(server, str_suffix, revision=1)
        r1_cancel_after = next(row for row in r1_cancel_view["orders"]
                               if row["execution_order_id"] ==
                               r1_cancel_order["execution_order_id"])
        assert r1_cancel_after["status"] == "cancelled"
        assert r1_cancel_after["disposition"] == "cancel_confirmed"
        error = _act(server, task, "close", n_status=409, reason="r2 新单未处置")
        assert error["error"]["code"] == "invalid_state"
        assert error["error"]["details"]["execution_order_id"] == \
            r2_order["execution_order_id"]

        # Qualify one r2 episode so the final close reaches the counting step.
        r2_attempt = _attempt(task, r2_order, "r2-qualified-episode",
                              "r2-qualified-batch")
        str_package, _ = _source(server, b_al_episode_map=True)
        _submit(server, str_package)
        _complete_qc(server, str_package)
        assert _review(server, str_package, "ACCEPT")["state"] == "APPROVED"
        _evidence_with_identity(server, str_package, "r2-qualified-batch")
        derived = client.get_version(
            str_package, _flow(server, str_package)["annotation_version"])
        raw_pin = _raw_source(client, str_package, derived)
        raw = client.get_version(raw_pin["package_id"], raw_pin["version"])
        raw_entry = next(row for row in raw.entries() if row["path"] == "episode_0.hdf5")
        data_entry = next(row for row in derived.entries()
                          if row["path"] == "ds/data/chunk-000/file-000.parquet")
        str_source = raw_entry["sha256"]
        provenance = {
            **r2_attempt, "source_group_id": str_source, "outcome": "success",
            "outcome_source": "operator", "marked_by": r2_order["operator_id"],
            "marked_at": r2_attempt["started_at"],
            "control": {"mode": "teleop_only", "coverage": "complete",
                        "autonomous_intervals": 0, "takeover_count": 0,
                        "evidence_ref": _fixed_bundle(
                            client, tmp_path / "r2-control",
                            {"control.json": json.dumps({
                                "mode": "teleop_only", "coverage": "complete"}).encode()},
                            "control.json")[0]["control.json"]},
        }
        doc = {
            **r2_attempt,
            "source_group_id": str_source,
            "original": {"package_id": raw_pin["package_id"],
                         "version": raw_pin["version"],
                         "manifest_digest": raw.opt_manifest_digest,
                         "path": raw_entry["path"], "sha256": str_source},
            "derived": {"package_id": str_package, "version": derived.n_version,
                        "manifest_digest": derived.opt_manifest_digest,
                        "path": data_entry["path"], "sha256": data_entry["sha256"],
                        "episode_index": 0,
                        "data_entry_ref": {"path": data_entry["path"],
                                           "sha256": data_entry["sha256"]}},
            "provenance_ref": _fixed_bundle(
                client, tmp_path / "r2-provenance",
                {"provenance.json": json.dumps(provenance).encode()},
                "provenance.json")[0]["provenance.json"],
        }
        task = _act(server, _get(server, str_suffix), "episodes",
                    execution_order_id=r2_order["execution_order_id"],
                    artifact=_fixed_bundle(client, tmp_path / "r2-attempt",
                                           {"attempt.json": json.dumps(doc).encode()},
                                           "attempt.json")[0]["attempt.json"])
        assert task["counts"]["qualified_count"] == 1
        assert task["target_met"] is True

        task = _act(server, task, "dispositions",
                    execution_order_id=r2_order["execution_order_id"],
                    disposition="reported_done", reason="收到 r2 结束报告")
        task = _act(server, task, "close", reason="逐单核对历史与当前处置后结项")

    assert task["status"] == "completed"
    assert task["revision"] == 2
    closure = task["closures"][-1]
    remaining = {row["execution_order_id"]: row
                 for row in closure["remaining_order_dispositions"]}
    assert set(remaining) == {
        r1_order["execution_order_id"], r1_cancel_order["execution_order_id"],
        r2_order["execution_order_id"]}
    assert remaining[r1_order["execution_order_id"]]["disposition"] == "reported_done"
    assert remaining[r1_order["execution_order_id"]]["order_revision"] == 1
    assert remaining[r1_cancel_order["execution_order_id"]]["disposition"] == \
        "cancel_confirmed"
    assert remaining[r1_cancel_order["execution_order_id"]]["status"] == "cancelled"
    assert remaining[r2_order["execution_order_id"]]["order_revision"] == 2
    # The old delivery remains visible on r1 and never inflates r2 counts.
    r1_after = _get(server, str_suffix, revision=1)
    assert r1_after["ref"] == r1_ref
    assert r1_after["counts"]["not_saved_count"] == 1
    assert any(row["episode_id"] == "r1-historical-episode"
               for row in r1_after["episodes"])
    assert task["counts"]["not_saved_count"] == 0
    assert task["counts"]["qualified_count"] == 1
    assert all(row["episode_id"] != "r1-historical-episode"
               for row in task["episodes"])


def test_legacy_cancel_unconfirmed_can_be_recovered_after_migration(server, tmp_path):
    """A legacy cancelled/cancel_unconfirmed row must remain acknowledgeable after r2."""
    task = _assignment(server, "revision-legacy-cancel")
    task_id = task["collection_task_id"]
    str_suffix = f"/{task_id}"
    order = task["orders"][0]
    order_id = order["execution_order_id"]
    outbound = _issue(server, task, order, "legacy-cancel-outbound")

    # cv17 legacy fact: free-text unconfirmed cancellation, not a stop proof.
    disposed = _act(server, task, "dispositions", execution_order_id=order_id,
                    disposition="cancel_unconfirmed", reason="旧端取消未确认")
    legacy_row = next(row for row in disposed["orders"]
                      if row["execution_order_id"] == order_id)
    assert legacy_row["status"] == "cancelled"
    assert legacy_row["disposition"] == "cancel_unconfirmed"
    legacy_ref = legacy_row["ref"]

    # Migration makes the old row strict, so close must refuse it until confirmed.
    task = _revise(server, disposed, owner_id="collector-lead-2")
    task = _activate(server, _get(server, str_suffix), 2)
    assert task["revision"] == 2
    error = _act(server, task, "close", n_status=409, reason="旧单取消未确认")
    assert error["error"]["code"] == "invalid_state"
    assert error["error"]["details"]["execution_order_id"] == order_id
    assert error["error"]["details"]["disposition"] == "cancel_unconfirmed"

    # The historical row accepts a new request after migration; the request is a
    # separate fact and must not overwrite the old disposition or imply a stop.
    current = _get(server, str_suffix)
    requested = _post(server, f"{str_suffix}/orders/{order_id}/cancel-request", {
        "expected_state_version": current["state_version"],
        "execution_order_ref": legacy_ref,
        "request_id": "legacy-cancel-request",
        "reason": "迁移后补发取消请求",
    })
    assert requested["status"] == "requested"
    r1_after_request = _get(server, str_suffix, revision=1)
    row_after_request = next(row for row in r1_after_request["orders"]
                             if row["execution_order_id"] == order_id)
    assert row_after_request["status"] == "cancelled"
    assert row_after_request["disposition"] == "cancel_unconfirmed"
    assert row_after_request["ref"] == legacy_ref
    # A request alone is not an acknowledgement and must not unblock close.
    blocked = _act(server, r1_after_request, "close", n_status=409,
                   reason="仅发出取消请求，未收到回执")
    assert blocked["error"]["code"] == "invalid_state"
    assert blocked["error"]["details"]["execution_order_id"] == order_id
    assert blocked["error"]["details"]["disposition"] == "cancel_unconfirmed"

    # A real cancel_received event with matching request/producer/time then confirms.
    event_at = datetime.now(timezone.utc).isoformat(timespec="seconds")
    event = _cancel_event(order, "legacy-cancel-event", event_at,
                          "legacy-cancel-request")
    with StorageClient(server.endpoint, server.token, str_project=server.project,
                       path_state_dir=tmp_path / "legacy-cancel-uploads") as client:
        artifact = _packed_return(client, tmp_path / "legacy-cancel-return",
                                  outbound, "legacy-cancel-return", None,
                                  events=[event], at=event_at)
        receipt = _post(server, f"{str_suffix}/returns", {"artifact": artifact})
    assert receipt["execution_events"][0]["status"] == "accepted"

    current = _get(server, str_suffix)
    confirmed = _post(server, f"{str_suffix}/orders/{order_id}/cancel-confirm", {
        "expected_state_version": current["state_version"],
        "execution_order_ref": legacy_ref,
        "request_id": "legacy-cancel-request",
        "cancel_record_id": "legacy-cancel-event",
        "producer": event["producer"],
        "occurred_at": event["occurred_at"],
        "reason": "收到真实取消回执",
    })
    assert confirmed["status"] == "confirmed"
    assert confirmed["cancel_record_id"] == "legacy-cancel-event"
    r1_after = _get(server, str_suffix, revision=1)
    row_after = next(row for row in r1_after["orders"]
                     if row["execution_order_id"] == order_id)
    assert row_after["status"] == "cancelled"
    assert row_after["disposition"] == "cancel_confirmed"

    # The recovered old order is no longer the close blocker; the new active order is.
    current = _get(server, str_suffix)
    current = _act(server, current, "orders", **_ASSIGNMENT)
    r2_order = next(row for row in current["orders"]
                    if row["execution_order_id"] != order_id)
    error = _act(server, current, "close", n_status=409, reason="仅剩新单未处置")
    assert error["error"]["code"] == "invalid_state"
    assert error["error"]["details"]["execution_order_id"] == \
        r2_order["execution_order_id"]
    assert error["error"]["details"]["order_revision"] == 2
    assert current["counts"]["qualified_count"] == 0
