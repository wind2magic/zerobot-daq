"""Synchronize competing public requests; check persisted outcomes, not timing."""
from __future__ import annotations

from concurrent.futures import ThreadPoolExecutor
from threading import Barrier
import uuid

import pytest
import requests

from test_quality_workflow import (
    _complete_qc, _flow, _request, _source, _submit, server,
)


def _race(server, str_path, v_bodies, v_keys):
    barrier = Barrier(len(v_bodies))

    def send(n_index):
        barrier.wait(timeout=10)
        return requests.post(server.endpoint + str_path, json=v_bodies[n_index],
                             headers={**server.headers, "Idempotency-Key": v_keys[n_index]},
                             timeout=60)

    with ThreadPoolExecutor(max_workers=len(v_bodies)) as pool:
        return list(pool.map(send, range(len(v_bodies))))


@pytest.mark.parametrize("b_same_key", [False, True])
def test_concurrent_retry_creates_exactly_one_new_task(server, b_same_key):
    str_package, _ = _source(server)
    _submit(server, str_package)
    js_before = _complete_qc(server, str_package, b_bad=True)
    js_body = {"expected_revision": js_before["revision"], "round": js_before["round"]}
    str_key = uuid.uuid4().hex
    v_results = _race(server, f"/v1/quality/packages/{str_package}/episodes/0/actions/retry",
                      [js_body, js_body], [str_key, str_key if b_same_key else uuid.uuid4().hex])
    assert sorted(res.status_code for res in v_results) == ([200, 200] if b_same_key else [200, 409]), [res.text for res in v_results]
    js_after = _flow(server, str_package)
    assert js_after["revision"] == js_before["revision"] + 1
    assert js_after["attempt"] == js_before["attempt"] + 1
    assert js_after["round"] == js_before["round"]
    assert js_after["task_id"] != js_before["task_id"]
    if b_same_key:
        assert v_results[0].json() == v_results[1].json()
        assert all(js_after[str_field] == js_value
                   for str_field, js_value in v_results[0].json().items())
    else:
        assert next(res for res in v_results if res.status_code == 409).json()["error"]["code"] == "workflow_conflict"
    js_tasks = _request(server, "GET", "/v1/conversions?limit=200").json()
    v_queued = [js_task for js_task in js_tasks["items"]
                if js_task["source_package_id"] == str_package and js_task["state"] == "QUEUED"]
    assert [js_task["task_id"] for js_task in v_queued] == [js_after["task_id"]]


@pytest.mark.parametrize("b_same_key", [False, True])
def test_concurrent_review_does_not_overwrite_winning_decision(server, b_same_key):
    str_package, _ = _source(server)
    _submit(server, str_package)
    js_before = _complete_qc(server, str_package)
    js_claim = _request(server, "POST",
                        f"/v1/packages/{str_package}/annotation/episodes/0/claim",
                        {"purpose": "review"}, n_expected=201).json()
    js_common = {"expected_revision": js_before["revision"], "round": js_before["round"],
                 "qc_ref": js_before["qc_ref"], "lease_token": js_claim["lease_token"],
                 "reason": "核对本轮证据", "issue_resolutions": []}
    v_bodies = [{**js_common, "decision": "ACCEPT"},
                {**js_common, "decision": "RETURN_FOR_EDIT",
                 "return_issues": [{"reason": "修正边界", "event_id": "one", "t_us": 100000}]}]
    str_key = uuid.uuid4().hex
    v_results = _race(server, f"/v1/quality/packages/{str_package}/episodes/0/actions/review",
                      v_bodies, [str_key, str_key if b_same_key else uuid.uuid4().hex])
    assert sorted(res.status_code for res in v_results) == [200, 409], [res.text for res in v_results]
    res_winner = next(res for res in v_results if res.status_code == 200)
    res_loser = next(res for res in v_results if res.status_code == 409)
    assert res_loser.json()["error"]["code"] == ("idempotency_conflict" if b_same_key else "workflow_conflict")
    js_after = _flow(server, str_package)
    assert js_after["state"] == res_winner.json()["state"]
    assert js_after["review"] == res_winner.json()["review"]
    assert js_after["revision"] == js_before["revision"] + 1
    js_reviews = _request(server, "GET",
                          f"/v1/packages/{str_package}/annotation/episodes/0/reviews").json()
    assert len(js_reviews["items"]) == 1
