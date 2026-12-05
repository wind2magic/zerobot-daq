#!/usr/bin/env python3
"""Seed one real cv21 attribution scenario for the browser smoke.

Starts a real distributed storage-server on a temporary root, bootstraps a project
and an admin user, then builds one confirmed r1 episode, activates an r2
target-only revision, and writes the exact ids/refs the browser smoke needs.

The process keeps the server alive until the smoke creates the stop file.
This script is not a pytest module and does not stub any API.
"""
from __future__ import annotations

import json
import os
import pathlib
import sys
import time
from types import SimpleNamespace

k_repo_root = pathlib.Path(__file__).resolve().parents[1]
sys.path.insert(0, str(k_repo_root / "python"))
sys.path.insert(0, str(k_repo_root / "python" / "tests"))

import sp_server  # noqa: E402
from sp_client.client import StorageClient  # noqa: E402
from test_active_learning_workflow import _PASSWORD, _session  # noqa: E402
from test_collection_attribution import _bytes, _qualified_attempt, _sha  # noqa: E402
from test_collection_handover import _issue, _publish_return  # noqa: E402
from test_collection_plan_feedback import (  # noqa: E402
    _admit_episode,
    _assign_sourced_task,
    _prepare_confirmed_plan,
)
from test_collection_tasks import _act, _get, _post  # noqa: E402
from test_quality_workflow import _request  # noqa: E402


def _write_info(path_info: pathlib.Path, js_info: dict) -> None:
    path_info.write_text(json.dumps(js_info, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")


def main() -> int:
    str_work = os.environ.get("SP_E2E_WORK_DIR", "").strip()
    str_info = os.environ.get("SP_E2E_INFO", "").strip()
    str_stop = os.environ.get("SP_E2E_STOP", "").strip()
    str_ui_origin = os.environ.get("SP_E2E_UI_ORIGIN", "").strip()
    if not str_work or not str_info or not str_stop:
        print("SP_E2E_WORK_DIR/SP_E2E_INFO/SP_E2E_STOP are required", file=sys.stderr)
        return 2
    path_work = pathlib.Path(str_work)
    path_work.mkdir(parents=True, exist_ok=True)
    path_info = pathlib.Path(str_info)
    path_stop = pathlib.Path(str_stop)

    str_project = sp_server.bootstrap_project("attribution-browser", path_work)
    str_project_m = sp_server.bootstrap_project("attribution-mismatch", path_work)
    sp_server.bootstrap_user(
        "attribution-admin", _PASSWORD,
        [(str_project, True), (str_project_m, True)], path_work, b_admin=True)
    sp_server.bootstrap_user(
        "attribution-reader", _PASSWORD,
        [(str_project, False), (str_project_m, False)], path_work)
    str_token = sp_server.issue_token(str_project, path_work, b_write=True)
    str_token_m = sp_server.issue_token(str_project_m, path_work, b_write=True)

    proc, str_endpoint = sp_server.launch_distributed_server(
        path_work,
        map_extra_env={
            "WEB_LOGIN_RATE_LIMIT_COUNT": "1000",
            **({"CORS_ALLOWED_ORIGIN": str_ui_origin} if str_ui_origin else {}),
        },
        str_log_tag="sp-attribution-browser",
    )
    try:
        server = SimpleNamespace(
            root=path_work,
            endpoint=str_endpoint,
            project=str_project,
            token=str_token,
        )
        server.headers = _session(str_endpoint, "attribution-admin", str_project)
        server.reader = _session(str_endpoint, "attribution-reader", str_project)
        server_m = SimpleNamespace(
            root=path_work,
            endpoint=str_endpoint,
            project=str_project_m,
            token=str_token_m,
        )
        server_m.headers = _session(str_endpoint, "attribution-admin", str_project_m)
        server_m.reader = _session(str_endpoint, "attribution-reader", str_project_m)
        _request(server, "POST", "/v1/admin/features/quality-workflow", {})
        _request(server_m, "POST", "/v1/admin/features/quality-workflow", {})
        server.label = _request(server, "PUT", "/v1/annotation-labels", {
            "expected_revision": 0,
            "labels": [{"name": "抓住", "color": "#123456", "active": True}],
        }).json()["labels"][0]["label_id"]
        server_m.label = _request(server_m, "PUT", "/v1/annotation-labels", {
            "expected_revision": 0,
            "labels": [{"name": "抓住", "color": "#123456", "active": True}],
        }).json()["labels"][0]["label_id"]

        with StorageClient(
            str_endpoint,
            str_token,
            str_project=str_project,
            path_state_dir=path_work / "seed-upload",
        ) as client:
            _plan_id, plan_ref, _payload, confirmed_at = _prepare_confirmed_plan(
                server, client, path_work / "plan")
            task = _assign_sourced_task(
                server, "attribution-browser", {"kind": "active_learning", "plan_ref": plan_ref})
            task, facts, closure = _admit_episode(
                server, client, task, path_work / "episode", "attribution-browser-batch",
                confirmed_at)

        order = task["orders"][0]
        episode_id = facts["episode_id"]
        closure_id = closure["closure_id"]
        task_id = task["collection_task_id"]
        r1 = _get(server, f"/{task_id}", revision=1)
        r1_counts = r1["counts"]

        task = _act(server, task, "reopen", reason="目标变更，安排跨版本等效归属")
        revised = _post_revision(server, task, target_count=2)
        assert revised["revision"] == 2, revised
        current = _get(server, f"/{task_id}")
        activated = _post_activate(server, current)
        assert activated["revision"] == 2, activated
        r2 = _get(server, f"/{task_id}")

        # Receipt-only mismatch: outbound A, nested episode evidence pinned to B.
        # The returned item is rejected and has no registered episode row, so the
        # browser must choose B from the authorised issued-order list. It lives in
        # its own project because the plan fixtures use fixed immutable IDs.
        with StorageClient(
            str_endpoint,
            str_token_m,
            str_project=str_project_m,
            path_state_dir=path_work / "mismatch-upload",
        ) as client_m:
            _plan_m, plan_ref_m, _payload_m, confirmed_at_m = _prepare_confirmed_plan(
                server_m, client_m, path_work / "plan-mismatch")
            task_m = _assign_sourced_task(
                server_m, "attribution-mismatch",
                {"kind": "active_learning", "plan_ref": plan_ref_m})
            order_a = task_m["orders"][0]
            task_m = _act(
                server_m, task_m, "orders",
                operator_id=order_a["operator_id"],
                robot_id=order_a["robot_id"], allocated_count=1)
            order_b = next(
                row for row in task_m["orders"]
                if row["execution_order_id"] != order_a["execution_order_id"])
            outbound_a = _issue(
                server_m, task_m, order_a, "attribution-mismatch-outbound-a")
            facts_m, attempt_b = _qualified_attempt(
                server_m, client_m, task_m, order_b,
                path_work / "mismatch-attempt", "attribution-mismatch-batch",
                confirmed_at_m)
            artifact_m = _publish_return(
                client_m, path_work / "mismatch-return", outbound_a,
                "attribution-mismatch-return", [attempt_b])

        receipt_m = _post(
            server_m, f"/{task_m['collection_task_id']}/returns",
            {"artifact": artifact_m}, str_key="attribution-mismatch-return")
        item_m = next(
            row for row in receipt_m["items"]
            if row["episode_id"] == facts_m["episode_id"])
        assert item_m["status"] in ("conflict", "rejected"), receipt_m
        assert item_m["code"] == "reference_mismatch", receipt_m
        # 逐项回执的稳定响应只带 identity/status/code；item_sha256 是提交清单里
        # 该 episode 文件的实际字节摘要，用同一份 attempt 字节计算，不读回执响应。
        receipt_item_sha256 = _sha(_bytes(attempt_b))
        receipt_before_m = _get(
            server_m,
            f"/{task_m['collection_task_id']}/returns/attribution-mismatch-return")
        task_m = _get(server_m, f"/{task_m['collection_task_id']}")
        assert task_m["counts"]["qualified_count"] == 0, task_m
        revised_m = _post_revision(
            server_m, task_m, target_count=2,
            str_key="attribution-browser-mismatch-r2")
        assert revised_m["revision"] == 2, revised_m
        current_m = _get(server_m, f"/{task_m['collection_task_id']}")
        activated_m = _post_activate(
            server_m, current_m,
            str_key="attribution-browser-mismatch-r2-activate")
        assert activated_m["revision"] == 2, activated_m
        task_m = _get(server_m, f"/{task_m['collection_task_id']}")
        r1_m = _get(server_m, f"/{task_m['collection_task_id']}", revision=1)
        r2_m = _get(server_m, f"/{task_m['collection_task_id']}")
        for revision_detail in (r1_m, r2_m):
            assert not any(
                ep.get("episode_id") == facts_m["episode_id"]
                for ep in revision_detail.get("episodes", [])), revision_detail

        js_info = {
            "endpoint": str_endpoint,
            "project": str_project,
            "user": "attribution-admin",
            "password": _PASSWORD,
            "reader_user": "attribution-reader",
            "task_id": task_id,
            "order_id": order["execution_order_id"],
            "episode_id": episode_id,
            "closure_id": closure_id,
            "closure_url": f"{str_endpoint}/v1/collection-tasks/{task_id}/closures/{closure_id}/export",
            "r1_ref": r1["ref"],
            "r2_ref": r2["ref"],
            "order_ref": order["ref"],
            "r1_qualified": r1_counts.get("qualified_count"),
            "r2_before_qualified": r2["counts"].get("qualified_count"),
            "receipt_project": str_project_m,
            "receipt_task_id": task_m["collection_task_id"],
            "receipt_order_a_id": order_a["execution_order_id"],
            "receipt_order_b_id": order_b["execution_order_id"],
            "receipt_order_a_ref": order_a["ref"],
            "receipt_order_b_ref": order_b["ref"],
            "receipt_episode_id": facts_m["episode_id"],
            "receipt_transfer_id": "attribution-mismatch-return",
            "receipt_item_sha256": receipt_item_sha256,
            "receipt_item_status": item_m["status"],
            "receipt_item_code": item_m["code"],
            "receipt_r1_ref": r1_m["ref"],
            "receipt_r2_ref": r2_m["ref"],
            "receipt_r1_qualified": r1_m["counts"].get("qualified_count"),
            "receipt_r2_before_qualified": r2_m["counts"].get("qualified_count"),
            "receipt_reported_order_ref": receipt_before_m["execution_order_ref"],
        }
        _write_info(path_info, js_info)
        print(json.dumps(js_info, ensure_ascii=False), flush=True)

        while not path_stop.exists():
            time.sleep(0.2)
        return 0
    finally:
        sp_server.terminate(proc)


def _post_revision(server, task: dict, *, target_count: int,
                   str_key: str = "attribution-browser-r2") -> dict:
    import requests
    res = requests.post(
        f"{server.endpoint}/v1/collection-tasks/{task['collection_task_id']}/revisions",
        headers={**server.headers, "Idempotency-Key": str_key},
        json={
            "expected_state_version": task["state_version"],
            "reason": "只调整目标数量，执行范围不变",
            "target_count": target_count,
        },
        timeout=30,
    )
    assert res.status_code == 200, res.text
    return res.json()


def _post_activate(server, task: dict,
                   str_key: str = "attribution-browser-r2-activate") -> dict:
    import requests
    res = requests.post(
        f"{server.endpoint}/v1/collection-tasks/{task['collection_task_id']}/revisions/2/activate",
        headers={**server.headers, "Idempotency-Key": str_key},
        json={
            "expected_state_version": task["state_version"],
            "reason": "启用等效目标修订",
        },
        timeout=30,
    )
    assert res.status_code == 200, res.text
    return res.json()


if __name__ == "__main__":
    sys.exit(main())
