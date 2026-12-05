"""Read-only collection trace HTTP contract.

Covers the lineage-namespace route that projects historical collection-task
records for one confirmed (or confirmed-then-cancelled) AL plan revision:

- exact plan revision + body SHA pinning, including superseded and cancelled
  revisions;
- task revisions, orders and closures are linked only by exact fixed refs;
  legacy orders without ``collection_task_ref`` stay unbound and are counted as
  gaps instead of being backfilled from the current task ref;
- page-scoped RocksDB snapshot consistency, project/plan-bound cursor,
  explicit completeness and no cross-request snapshot promise;
- project isolation and read-only role access.
"""

from __future__ import annotations

from types import SimpleNamespace

import pytest
import requests

import sp_server
from sp_client.client import StorageClient
from test_active_learning_recollection_recheck import _plan
from test_active_learning_workflow import _PASSWORD, _session
from test_collection_plan_feedback import (
    _admit_episode,
    _al_write,
    _assign_sourced_task,
    _prepare_confirmed_plan,
)
from test_collection_tasks import _ASSIGNMENT, _act, _get as _ct_get
from test_quality_workflow import _request

sp_server.server_bin_or_skip()

_TRACE_ROUTE = "/v1/lineage/collection-trace"
_CT_ROUTE = "/v1/collection-tasks"


@pytest.fixture
def server(tmp_path):
    str_project = sp_server.bootstrap_project("collection-trace-main", tmp_path)
    str_other = sp_server.bootstrap_project("collection-trace-other", tmp_path)
    sp_server.bootstrap_user(
        "collection-trace-admin",
        _PASSWORD,
        [(str_project, True), (str_other, True)],
        tmp_path,
        b_admin=True,
    )
    sp_server.bootstrap_user(
        "collection-trace-reader", _PASSWORD, [(str_project, False)], tmp_path
    )
    str_token = sp_server.issue_token(str_project, tmp_path, b_write=True)
    proc, str_endpoint = sp_server.launch_distributed_server(
        tmp_path,
        map_extra_env={"WEB_LOGIN_RATE_LIMIT_COUNT": "1000"},
        str_log_tag="sp-collection-trace",
    )
    try:
        obj = SimpleNamespace(
            root=tmp_path,
            endpoint=str_endpoint,
            project=str_project,
            proc=proc,
            token=str_token,
        )
        obj.headers = _session(str_endpoint, "collection-trace-admin", str_project)
        obj.reader = _session(str_endpoint, "collection-trace-reader", str_project)
        obj.other = _session(str_endpoint, "collection-trace-admin", str_other)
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


def _trace(server, str_plan_id, n_revision, headers=None, **params):
    query = {"plan_id": str_plan_id, "revision": n_revision, **params}
    return requests.get(
        server.endpoint + _TRACE_ROUTE,
        headers=server.reader if headers is None else headers,
        params=query,
        timeout=30,
    )


def _trace_ok(server, str_plan_id, n_revision, **params):
    res = _trace(server, str_plan_id, n_revision, **params)
    assert res.status_code == 200, (res.status_code, res.text)
    return res.json()


def _nodes(js_trace, str_type):
    return [node for node in js_trace["nodes"] if node.get("type") == str_type]


def _task_node(js_trace, js_ref):
    for node in _nodes(js_trace, "collection_task_revision"):
        if node.get("ref") == js_ref:
            return node
    raise AssertionError(f"missing task revision node: {js_ref}")


def _order_nodes(js_trace):
    return {node["execution_order_id"]: node for node in _nodes(js_trace, "execution_order")}


def _has_edge(js_trace, str_from, str_to, str_type):
    return any(
        edge["from"] == str_from and edge["to"] == str_to and edge["type"] == str_type
        for edge in js_trace["edges"]
    )


def _revise_and_activate(server, js_task, **changes):
    revised = _act(
        server,
        js_task,
        "revisions",
        reason="下一版明确要求",
        **changes,
    )
    assert revised["status"] == "draft"
    current = _ct_get(server, f"/{js_task['collection_task_id']}")
    activated = _act(
        server,
        current,
        f"revisions/{revised['revision']}/activate",
        reason="启用新版本",
    )
    assert activated["revision"] == revised["revision"]
    return activated


def test_collection_trace_exact_graph_and_read_view(server, tmp_path):
    with StorageClient(
        server.endpoint,
        server.token,
        str_project=server.project,
        path_state_dir=tmp_path / "uploads",
    ) as client:
        plan_id, plan_ref1, payload, confirmed_at_r1 = _prepare_confirmed_plan(
            server, client, tmp_path
        )
        source_r1 = {"kind": "active_learning", "plan_ref": plan_ref1}

        # 1) A migrated task (r1 + activated r2): exercises exact task/order
        #    bindings and the no-current-ref backfill rule for the legacy r1
        #    order created before the task entered the revision model.
        task_a = _assign_sourced_task(server, "trace-task-a", source_r1)
        task_a_id = task_a["collection_task_id"]
        a_r1 = _ct_get(server, f"/{task_a_id}", revision=1)
        order_a_r1 = a_r1["orders"][0]
        task_a = _revise_and_activate(server, task_a, instruction="第二版指令", target_count=2)
        task_a = _act(server, task_a, "orders", **_ASSIGNMENT)
        a_r2 = _ct_get(server, f"/{task_a_id}", revision=2)
        order_a_r2 = a_r2["orders"][0]
        assert a_r1["ref"] != a_r2["ref"]

        # 2) A completed task with a frozen closure and saved dispositions.
        task_b = _assign_sourced_task(server, "trace-task-b", source_r1)
        task_b, _facts, closure_b = _admit_episode(
            server,
            client,
            task_b,
            tmp_path,
            "trace-batch-" + task_b["collection_task_id"][:8],
            confirmed_at_r1,
        )
        b_r1 = _ct_get(server, f"/{task_b['collection_task_id']}", revision=1)
        assert closure_b["task_ref"] == b_r1["ref"]

        # 3) Draft plan r2 is not queryable, then confirm it and source task C.
        revised_plan = _al_write(
            server,
            f"plans/{plan_id}/revisions",
            "trace-plan-revise",
            {
                "expected_revision": 1,
                "change_reason": "第二版复采目标",
                "groups": [
                    {**payload["groups"][0], "recollection_target": 2}
                ],
            },
            200,
        )
        assert revised_plan["revision"] == 2 and revised_plan["status"] == "draft"
        res_draft = _trace(server, plan_id, 2)
        assert res_draft.status_code == 409, res_draft.text
        assert res_draft.json()["error"]["code"] == "revision_not_confirmed"

        confirmed_plan2 = _al_write(
            server,
            f"plans/{plan_id}/confirm",
            "trace-plan-confirm-2",
            {"expected_revision": 2, "reason": "确认第二版"},
            200,
        )
        assert confirmed_plan2["status"] == "confirmed"
        plan_ref2 = _plan(server.endpoint, server.headers, plan_id, 2)["plan_ref"]
        task_c = _assign_sourced_task(
            server, "trace-task-c", {"kind": "active_learning", "plan_ref": plan_ref2}
        )
        c_r1 = _ct_get(server, f"/{task_c['collection_task_id']}", revision=1)

        _al_write(
            server,
            f"plans/{plan_id}/cancel",
            "trace-plan-cancel-2",
            {"expected_revision": 2, "reason": "第二版计划确认后取消"},
            200,
        )

        # ---- Full trace for the historical r1 plan revision ----
        full = _trace_ok(server, plan_id, 1)
        assert full["kind"] == "collection_trace"
        assert full["read_only"] is True
        assert full["training_usage"] == {"status": "unknown", "verified": False}
        assert full["consistency"]["mode"] == "rocksdb_snapshot"
        assert full["consistency"]["cross_request_snapshot"] is False
        assert full["pagination"]["complete"] is True
        assert full["pagination"]["has_more"] is False
        assert full["pagination"]["next_cursor"] is None

        plan_nodes = _nodes(full, "plan_revision")
        assert len(plan_nodes) == 1
        plan_node = plan_nodes[0]
        assert full["root"] == plan_node["id"]
        assert plan_node["plan_id"] == plan_id
        assert plan_node["revision"] == 1
        assert plan_node["sha256"] == plan_ref1["sha256"]
        assert plan_node["status_projection"] == "live"
        assert plan_node["revision_status"] == "superseded"
        assert plan_node["cancelled_after_confirm"] is False

        a_r1_node = _task_node(full, a_r1["ref"])
        a_r2_node = _task_node(full, a_r2["ref"])
        b_r1_node = _task_node(full, b_r1["ref"])
        assert a_r1_node["plan_ref"] == plan_ref1
        assert a_r2_node["plan_ref"] == plan_ref1
        assert b_r1_node["plan_ref"] == plan_ref1
        assert _has_edge(full, a_r1_node["id"], plan_node["id"], "requested_by_plan")
        assert _has_edge(full, a_r2_node["id"], plan_node["id"], "requested_by_plan")
        assert _has_edge(full, b_r1_node["id"], plan_node["id"], "requested_by_plan")
        # Task C belongs to plan r2, never r1.
        assert all(
            node.get("collection_task_id") != task_c["collection_task_id"]
            for node in _nodes(full, "collection_task_revision")
        )

        orders = _order_nodes(full)
        assert orders[order_a_r1["execution_order_id"]]["binding"] == "proven_task_ref_digest"
        assert orders[order_a_r1["execution_order_id"]]["task_node"] == a_r1_node["id"]
        assert orders[order_a_r2["execution_order_id"]]["binding"] == "exact_task_ref"
        assert (
            orders[order_a_r2["execution_order_id"]]["collection_task_ref"]
            == a_r2["ref"]
        )
        assert _has_edge(
            full,
            orders[order_a_r1["execution_order_id"]]["id"],
            a_r1_node["id"],
            "assigned_by_order",
        )
        assert _has_edge(
            full,
            orders[order_a_r2["execution_order_id"]]["id"],
            a_r2_node["id"],
            "assigned_by_order",
        )
        assert full["gaps"]["unbound_legacy_orders"] == 0

        closure_nodes = _nodes(full, "collection_closure")
        assert len(closure_nodes) == 1
        closure_node = closure_nodes[0]
        assert closure_node["closure_id"] == closure_b["closure_id"]
        assert closure_node["task_ref"] == b_r1["ref"]
        assert closure_node["task_node"] == b_r1_node["id"]
        assert closure_node["saved_dispositions"] == closure_b["remaining_order_dispositions"]
        assert closure_node["saved_dispositions"][0]["disposition"] == "reported_done"
        assert closure_node["episode_evidence_sha256"] == closure_b["episode_evidence_sha256"]
        assert closure_node["evidence_verified"] is True
        assert closure_node["source_plan_sha256"] == plan_ref1["sha256"]
        assert closure_node["source_digest"] == plan_ref1["sha256"]
        assert _has_edge(
            full, closure_node["id"], b_r1_node["id"], "closed_with_acceptance"
        )

        # ---- Confirmed-then-cancelled plan r2 ----
        trace_r2 = _trace_ok(server, plan_id, 2)
        plan2_node = _nodes(trace_r2, "plan_revision")[0]
        assert plan2_node["revision"] == 2
        assert plan2_node["sha256"] == plan_ref2["sha256"]
        assert plan2_node["revision_status"] == "cancelled"
        assert plan2_node["cancelled_after_confirm"] is True
        c_node = _task_node(trace_r2, c_r1["ref"])
        assert c_node["plan_ref"] == plan_ref2
        assert all(
            node.get("collection_task_id") != task_a_id
            for node in _nodes(trace_r2, "collection_task_revision")
        )

        # ---- Cursor is bound to project + plan + revision + plan SHA ----
        page1 = _trace_ok(server, plan_id, 1, limit=1)
        assert page1["pagination"]["complete"] is False
        assert page1["pagination"]["has_more"] is True
        assert page1["pagination"]["page_complete"] is False
        assert page1["pagination"]["next_cursor"]
        page2 = _trace_ok(
            server, plan_id, 1, limit=1, cursor=page1["pagination"]["next_cursor"]
        )
        assert page2["pagination"]["complete"] is True, page2["pagination"]
        assert page2["pagination"]["has_more"] is False
        assert page2["pagination"]["next_cursor"] is None
        paged_task_ids = {
            node["id"]
            for page in (page1, page2)
            for node in _nodes(page, "collection_task_revision")
        }
        full_task_ids = {
            node["id"] for node in _nodes(full, "collection_task_revision")
        }
        assert paged_task_ids == full_task_ids

        reused = _trace(
            server,
            plan_id,
            2,
            limit=1,
            cursor=page1["pagination"]["next_cursor"],
        )
        assert reused.status_code == 400, reused.text
        assert reused.json()["error"]["code"] == "invalid_request"

        # ---- Project isolation and role checks ----
        other = _trace(server, plan_id, 1, headers=server.other)
        assert other.status_code == 404, other.text
        assert other.json()["error"]["code"] == "not_found"

        reader = _trace(server, plan_id, 1, headers=server.reader)
        assert reader.status_code == 200, reader.text
        missing = _trace(server, plan_id, 1, headers={})
        assert missing.status_code == 401, missing.text

        # ---- Query-shape validation ----
        bad_missing_revision = requests.get(
            server.endpoint + _TRACE_ROUTE,
            headers=server.reader,
            params={"plan_id": plan_id},
            timeout=30,
        )
        assert bad_missing_revision.status_code == 400
        bad_limit = _trace(server, plan_id, 1, limit=0)
        assert bad_limit.status_code == 400
        bad_param = requests.get(
            server.endpoint + _TRACE_ROUTE,
            headers=server.reader,
            params={"plan_id": plan_id, "revision": 1, "nope": 1},
            timeout=30,
        )
        assert bad_param.status_code == 400
