"""T20：已吊销的审核会话不能提交 QC review，且失败不改变流转/审核/历史。

真实 loopback 服务 + 公开 HTTP：
1. 用两个独立 episode 都进入 AWAITING_REVIEW；
2. reviewer（非独立管理员账号）先成功提交一次 ACCEPT，证明凭据、租约与请求体有效；
3. 在第二个 episode 上先取合法审核租约并构造完整请求体，**提交前**吊销该 reviewer 会话；
4. 用被吊销的凭据提交同一请求体：按文档必须 401 unauthorized，而不是被应用；
5. 用独立管理员账号读回 flow/history/reviews，逐字段与吊销前快照相等。
"""

from __future__ import annotations

from test_quality_workflow import (
    _complete_qc, _flow, _login, _request, _source, _submit, server,
)


def _history(str_pkg: str, view) -> dict:
    return _request(
        view, "GET",
        f"/v1/quality/packages/{str_pkg}/episodes/0/history").json()


def _reviews(str_pkg: str, view) -> dict:
    return _request(
        view, "GET",
        f"/v1/packages/{str_pkg}/annotation/episodes/0/reviews").json()


def _review_body(js_flow: dict, js_claim: dict) -> dict:
    """构造与 test_quality_workflow._review 同口径的完整 ACCEPT 请求体。"""
    js_body = {
        "lease_token": js_claim["lease_token"],
        "decision": "ACCEPT",
        "reason": "T20 revocation attempt",
        "expected_revision": js_flow["revision"],
        "round": js_flow["round"],
        "qc_ref": js_flow.get("qc_ref", {}),
        "return_issues": [{"reason": "请修正抓取边界", "event_id": "one",
                           "t_us": 100000}],
    }
    if js_flow.get("issue_summary") is not None:
        js_body["issue_resolutions"] = [
            {"issue_id": str_issue_id, "status": "verified",
             "reason": "逐项核对完成"}
            for str_issue_id in js_flow.get("must_handle_ids", [])]
        js_body["rule_resolutions"] = [
            {"rule": str_rule, "status": "verified", "reason": "已按规则复核"}
            for str_rule, n_count in js_flow["issue_summary"].get("by_rule", {}).items()
            if n_count > 0]
    else:
        js_body["issue_resolutions"] = [
            {"issue_id": js_issue["issue_id"], "status": "verified",
             "reason": "逐项核对完成"}
            for js_issue in (js_flow.get("issues", []) +
                             js_flow.get("previous_issues", []))]
    return js_body


def _submit_review(view, str_pkg: str, h: dict) -> dict:
    """用真实 claim + 完整 review 请求体提交；供吊销前有效路径与吊销后对照共用。"""
    js_claim = _request(
        view, "POST",
        f"/v1/packages/{str_pkg}/annotation/episodes/0/claim",
        {"purpose": "review"}, h=h, n_expected=201).json()
    js_flow = _flow(view, str_pkg)
    js_review = _review_body(js_flow, js_claim)
    return _request(
        view, "POST",
        f"/v1/quality/packages/{str_pkg}/episodes/0/actions/review",
        js_review, h=h, n_expected=200).json()


def _snapshot(str_pkg: str, view) -> tuple[dict, dict, dict]:
    return (_flow(view, str_pkg), _history(str_pkg, view),
            _reviews(str_pkg, view))


def test_revoked_review_session_cannot_apply_and_leaves_state_unchanged(server):
    # reviewer 明确具备 quality.review；不依赖 legacy 默认权限推断。
    _request(server, "PUT",
             f"/v1/admin/users/{server.user}/projects/{server.project}",
             {"permissions": ["data.read", "annotation.edit", "quality.review"]})

    str_pkg_valid, _ = _source(server)
    _submit(server, str_pkg_valid)
    _complete_qc(server, str_pkg_valid, "PASS")
    str_pkg_target, _ = _source(server)
    _submit(server, str_pkg_target)
    _complete_qc(server, str_pkg_target, "PASS")

    h_reviewer = _login(server, "flow-editor")

    # 1) 同一 reviewer 在吊销前用同一个请求体构造器真实提交一次有效 review。
    js_valid = _submit_review(server, str_pkg_valid, h_reviewer)
    assert js_valid["state"] == "APPROVED", js_valid
    assert (js_valid.get("review") or {}).get("decision") == "ACCEPT", js_valid

    # 2) 目标集：吊销前先取得合法审核租约，并构造完整请求体但暂不提交。
    js_claim = _request(
        server, "POST",
        f"/v1/packages/{str_pkg_target}/annotation/episodes/0/claim",
        {"purpose": "review"}, h=h_reviewer, n_expected=201).json()
    js_flow_before = _flow(server, str_pkg_target)
    assert js_flow_before["state"] == "AWAITING_REVIEW", js_flow_before
    js_review = _review_body(js_flow_before, js_claim)
    js_before = _snapshot(str_pkg_target, server)

    # 3) 真正吊销 reviewer 会话，再用原 Bearer/原租约/原请求体提交。
    _request(server, "POST", f"/v1/admin/users/{server.user}/revoke-sessions", {})
    res_denied = _request(
        server, "POST",
        f"/v1/quality/packages/{str_pkg_target}/episodes/0/actions/review",
        js_review, h=h_reviewer, n_expected=401)
    assert res_denied.json().get("error", {}).get("code") == "unauthorized", \
        res_denied.text

    # 4) 独立管理员账号读回：失败请求不写 flow、reviews 或 history。
    assert _snapshot(str_pkg_target, server) == js_before
    assert js_before[0]["state"] == "AWAITING_REVIEW"
    assert "review" not in js_before[0]
