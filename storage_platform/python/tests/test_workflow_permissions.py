"""Exercise real route authorization with narrowly scoped project permissions."""
from __future__ import annotations

import pytest

from test_quality_workflow import (
    _complete_qc, _flow, _login, _request, _source, _submit, server,
)


@pytest.mark.parametrize("str_permission", [
    "data.read", "data.manage", "data.convert", "annotation.edit",
    "quality.review", "training.deliver",
])
def test_public_routes_enforce_project_permission_matrix(server, str_permission):
    str_package, n_version = _source(server)
    _submit(server, str_package)
    _complete_qc(server, str_package)
    _request(server, "PUT", f"/v1/admin/users/{server.user}/projects/{server.project}",
             {"permissions": [str_permission]})
    h_user = _login(server, "flow-editor")
    js_flow = _flow(server, str_package)
    js_labels = _request(server, "GET", "/v1/annotation-labels").json()
    v_cases = [
        ("POST", "/v1/packages", {}, "data.manage", 201),
        ("POST", "/v1/conversions", {"source_package_id": str_package,
         "source_version": n_version, "converter": "jsonl-compact",
         "parameters": {}}, "data.convert", 201),
        ("POST", "/v1/conversions", {"source_package_id": str_package,
         "source_version": n_version, "converter": "lerobot-event-qc",
         "parameters": {}}, "quality.review", 201),
        ("PUT", "/v1/annotation-labels", {"expected_revision": js_labels["revision"],
         "labels": js_labels["labels"]}, "annotation.edit", 200),
        ("POST", "/v1/training/snapshots", {"name": "permission matrix",
         "members": []}, "training.deliver", 200),
        ("GET", "/v1/training/episodes", None, "training.deliver", 200),
    ]
    for str_method, str_path, js_body, str_required, n_success in v_cases:
        _request(server, str_method, str_path, js_body, h=h_user,
                 n_expected=n_success if str_permission == str_required else 403)
        assert _flow(server, str_package) == js_flow, str_path
    str_claim = f"/v1/packages/{str_package}/annotation/episodes/0/claim"
    res_claim = _request(server, "POST", str_claim, {"purpose": "review"}, h=h_user,
                         n_expected=201 if str_permission == "quality.review" else 403)
    js_review = {"expected_revision": js_flow["revision"], "round": js_flow["round"],
                 "qc_ref": js_flow["qc_ref"], "decision": "ACCEPT",
                 "lease_token": res_claim.json().get("lease_token", "denied-lease"),
                 "reason": "已核对本轮检查", "issue_resolutions": []}
    _request(server, "POST",
             f"/v1/quality/packages/{str_package}/episodes/0/actions/review",
             js_review, h=h_user, n_expected=200 if str_permission == "quality.review" else 403)
    assert _flow(server, str_package)["state"] == (
        "APPROVED" if str_permission == "quality.review" else "AWAITING_REVIEW")
    _request(server, "GET", "/v1/quality/episodes", h=h_user)
    _request(server, "GET", "/v1/admin/users", h=h_user, n_expected=403)
    _request(server, "GET", "/v1/quality/episodes",
             h={**h_user, "X-Project-ID": server.other}, n_expected=404)


@pytest.mark.parametrize("str_change", ["permission", "disabled", "revoked"])
def test_existing_session_observes_access_changes_without_side_effects(server, str_change):
    _request(server, "PUT", f"/v1/admin/users/{server.user}/projects/{server.project}",
             {"permissions": ["data.manage"]})
    h_user = _login(server, "flow-editor")
    js_package = _request(server, "POST", "/v1/packages", {}, h=h_user, n_expected=201).json()
    str_versions = f"/v1/packages/{js_package['package_id']}/versions"
    js_draft = _request(server, "POST", str_versions,
                         {"expected_parent_version": 0}, h=h_user, n_expected=201).json()
    str_version = str_versions + f"/{js_draft['version']}"
    js_before = _request(server, "GET", str_version).json()
    if str_change == "permission":
        _request(server, "PUT", f"/v1/admin/users/{server.user}/projects/{server.project}",
                 {"permissions": ["data.read"]})
        n_denied = 403
    elif str_change == "disabled":
        _request(server, "PATCH", f"/v1/admin/users/{server.user}", {"disabled": True})
        n_denied = 401
    else:
        _request(server, "POST", f"/v1/admin/users/{server.user}/revoke-sessions", {})
        n_denied = 401
    _request(server, "POST", "/v1/packages", {}, h=h_user, n_expected=n_denied)
    _request(server, "PUT", str_version + "/manifest",
             {"metadata": {"name": "must not persist"}, "entries": []},
             h=h_user, n_expected=n_denied)
    assert _request(server, "GET", str_version).json() == js_before
