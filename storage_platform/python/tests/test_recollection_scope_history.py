"""Regression: recollection preview reads plan-state history past the former cap.

``POST /v1/active-learning/recollection-preview`` projects open recollection work
through ``readExistingRecollectionScopes``. That reader walks the project's
plan-state keys. An implementation that scans a single bounded page stops seeing
older/newer ordinary draft plans once the project crosses the page cap and can
report the open-work projection as ``recollection_work_unavailable``.

This test builds a real producer request (frozen snapshot export, registered
feedback and inventory), captures its deterministic preview, then creates 513
ordinary draft plans with distinct idempotency keys but zero annotation quota and
zero recollection target. No plan is confirmed and no work is allocated. The
preview must stay byte-for-byte identical and return 200, which requires the
plan-state read to paginate through all 513 records instead of stopping at the
former 512-entry cap.

A companion check adds 129 ordinary draft collection tasks (more than one
128-entry CT-state page) and requires the same preview to stay readable.

Requires a compiled storage-server; skipped via ``sp_server.server_bin_or_skip``.
"""

from __future__ import annotations

import types
import uuid

import pytest
import requests

import sp_server
from sp_client.client import StorageClient
from test_active_learning_workflow import _PASSWORD, _post, _session
from test_quality_workflow import _request
from test_recollection_preview import (
    _SCENE,
    _TASK,
    _frozen_snapshot,
    _group,
    _positive_request,
    _preview,
)

sp_server.server_bin_or_skip()

# 513 > 512: one ordinary draft plan-state record beyond the former cap.
_PLAN_COUNT = 513
# 129 > 128: one ordinary draft collection-task state beyond the current page size.
_CT_DRAFT_COUNT = 129
_DRAFT_REASON = "recollection-history-growth-draft"
_CT_ROUTE = "/v1/collection-tasks"
_CT_DRAFT = {
    "task_id": _TASK,
    "scene_id": _SCENE,
    "instruction": "草稿历史增长回归，不确认也不派单",
    "owner_id": "collector-lead",
    "target_count": 1,
    "reason": "验证 CT 状态分页读取不失败",
}


@pytest.fixture
def server(tmp_path_factory):
    path_root = tmp_path_factory.mktemp("al-recollection-history")
    project = sp_server.bootstrap_project("al-history-main", path_root)
    sp_server.bootstrap_user(
        "al-history-admin", _PASSWORD, [(project, True)], path_root, b_admin=True
    )
    sp_server.bootstrap_user(
        "al-history-manager", _PASSWORD, [(project, True)], path_root
    )
    token = sp_server.issue_token(project, path_root, b_write=True)
    proc, endpoint = sp_server.launch_distributed_server(
        path_root,
        map_extra_env={"WEB_LOGIN_RATE_LIMIT_COUNT": "1000"},
        str_log_tag="sp-al-recollection-history",
    )
    obj = types.SimpleNamespace(
        root=path_root,
        endpoint=endpoint,
        project=project,
        proc=proc,
        token=token,
    )
    obj.manager_headers = _session(endpoint, "al-history-manager", project)
    # The shared fixture helpers read ``server.headers``; admin enables features.
    obj.headers = _session(endpoint, "al-history-admin", project)
    _request(obj, "POST", "/v1/admin/features/quality-workflow", {})
    js_labels = _request(
        obj,
        "PUT",
        "/v1/annotation-labels",
        {"expected_revision": 0,
         "labels": [{"name": "抓住", "color": "#123456", "active": True}]},
    ).json()
    obj.label = js_labels["labels"][0]["label_id"]
    try:
        yield obj
    finally:
        sp_server.terminate(obj.proc)


def _create_draft_plan(server, body, index):
    plan_body = {
        "expected_revision": 0,
        "inventory_id": body["inventory_id"],
        "feedback_refs": [body["feedback_ref"]],
        "groups": [{
            "task_id": _TASK,
            "scene_id": _SCENE,
            "assessment": {"kind": "weak", "reason": _DRAFT_REASON},
            "priority_order": 1,
            "annotation_quota": 0,
            "recollection_target": 0,
        }],
    }
    res = _post(
        server.endpoint,
        server.manager_headers,
        "plans",
        f"recollection-history-plan-{index}-{uuid.uuid4().hex}",
        plan_body,
    )
    assert res.status_code == 201, (index, res.status_code, res.text)
    js_plan = res.json()
    assert js_plan["status"] == "draft", js_plan
    group = js_plan["groups"][0]
    assert group["annotation_quota"] == 0, group
    assert group["recollection_target"] == 0, group
    return js_plan["plan_id"]


def _create_draft_collection_task(server, index):
    res = requests.post(
        f"{server.endpoint}{_CT_ROUTE}",
        headers={
            **server.manager_headers,
            "Idempotency-Key": f"recollection-history-ct-{index}-{uuid.uuid4().hex}",
        },
        json=_CT_DRAFT,
        timeout=30,
    )
    assert res.status_code == 201, (index, res.status_code, res.text)
    js_task = res.json()
    assert js_task["status"] == "draft", js_task
    return js_task["collection_task_id"]


def _assert_stable_preview(server, body, baseline):
    result = _preview(server, server.manager_headers, body)
    assert result.status_code == 200, result.text
    js_result = result.json()
    group = _group(js_result)
    baseline_group = _group(baseline)
    assert group["decision"] == "recollect_demo", group
    assert group["decision"] == baseline_group["decision"], (group, baseline_group)
    assert group.get("status") != "recollection_work_unavailable", group
    assert group["inventory"]["active_recollection"] is False, group
    # Draft plans/tasks carry no recollection target and allocate no work, so
    # reading all of their state must not change the deterministic projection.
    assert js_result == baseline, (js_result, baseline)
    return js_result


def test_preview_reads_plan_state_history_beyond_former_cap(server, tmp_path):
    _, export = _frozen_snapshot(server)
    with StorageClient(
        server.endpoint,
        server.token,
        str_project=server.project,
        path_state_dir=tmp_path / "upload-history",
    ) as client:
        body, _ = _positive_request(client, tmp_path, server, export)

    baseline = _preview(server, server.manager_headers, body)
    assert baseline.status_code == 200, baseline.text
    js_baseline = baseline.json()
    assert _group(js_baseline)["decision"] == "recollect_demo", js_baseline

    plan_ids = [_create_draft_plan(server, body, index) for index in range(_PLAN_COUNT)]
    assert len(plan_ids) == _PLAN_COUNT
    assert len(set(plan_ids)) == _PLAN_COUNT

    # Primary assertion: 513 plan-state records are read (through five 128-entry
    # pages) and the preview is still the same 200 response.
    _assert_stable_preview(server, body, js_baseline)

    # Optional companion: 129 draft CT state records also span more than one
    # page. Draft tasks are skipped by the scope reader, so the read must
    # succeed without reporting unavailable open work.
    task_ids = [
        _create_draft_collection_task(server, index)
        for index in range(_CT_DRAFT_COUNT)
    ]
    assert len(task_ids) == _CT_DRAFT_COUNT
    assert len(set(task_ids)) == _CT_DRAFT_COUNT

    _assert_stable_preview(server, body, js_baseline)
