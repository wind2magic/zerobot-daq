"""cv42 复采额度结算：取消未派单任务并释放额度的本地 HTTP 闭环。"""

from __future__ import annotations

import json

from sp_client.client import StorageClient

from test_active_learning_workflow import _fixed_bundle, _post as _al_post
from test_active_learning_recollection_recheck import _plan
from test_collection_lifecycle import _publish_declaration
from test_collection_revisions import _cancel_event, _now, _packed_return
from test_collection_tasks import _act, _attempt, _get as _ct_get, _post as _ct_post
from test_collection_plan_feedback import _admit_episode, _feedback, _receipt, _template
from test_recollection_preview import _frozen_snapshot, _positive_request, _group, _preview
from test_recollection_preview import _publish as _publish_evidence, _policy_doc
from test_recollection_proposal_workflow import (
    _confirm_settled,
    _proposal_body,
    _collection_body,
    _publish_recording,
    server,
)


def test_unissued_recollection_cancel_releases_quota_before_plan_cancel(server, tmp_path):
    with StorageClient(
        server.endpoint,
        server.token,
        str_project=server.project,
        path_state_dir=tmp_path / "uploads",
    ) as client:
        _frozen, export = _frozen_snapshot(server)
        preview_request, _ = _positive_request(client, tmp_path, server, export)
        preview = _preview(server, server.manager_headers, preview_request)
        assert preview.status_code == 200, preview.text
        group = _group(preview.json())
        plan_body = _proposal_body(preview_request, group, 1, "结算未派单的复采工作")

        draft = _al_post(
            server.endpoint,
            server.manager_headers,
            "plans",
            "settlement-plan-create",
            plan_body,
        )
        assert draft.status_code == 201, draft.text
        plan_id = draft.json()["plan_id"]
        confirmed = _confirm_settled(
            server,
            plan_id,
            "settlement-plan-confirm",
            "确认定向复采建议",
        )
        assert confirmed.status_code == 200, confirmed.text
        plan_ref = _plan(server.endpoint, server.manager_headers, plan_id, 1)["plan_ref"]
        task_body = _collection_body(group, plan_ref, 1)
        task = _ct_post(server, "", task_body, n_status=201)
        task = _act(server, task, "confirm")
        assert task["status"] == "confirmed"
        assert task["recollection_allocation"]["target_count"] == 1
        plan_detail = _plan(server.endpoint, server.manager_headers, plan_id, 1)
        work_summary = plan_detail["recollection_work_items"]
        assert work_summary["status"] == "available", work_summary
        assert work_summary["unsettled_task_count"] == 1, work_summary
        assert work_summary["items"][0]["collection_task_id"] == task["collection_task_id"]

        blocked = _al_post(
            server.endpoint,
            server.manager_headers,
            f"plans/{plan_id}/cancel",
            "settlement-plan-cancel-too-early",
            {"expected_revision": 1, "reason": "尚未处置采集任务"},
        )
        assert blocked.status_code == 409, blocked.text
        assert blocked.json()["error"]["code"] == "recollection_conflict"

        cancelled = _act(server, task, "cancel", reason="执行单尚未派发，停止本次采集")
        assert cancelled["status"] == "cancelled", cancelled
        settlement = cancelled["recollection_settlement"]
        assert settlement["mode"] == "cancel"
        assert settlement["released_count"] == 1
        assert settlement["plan_ref"] == plan_ref
        work_summary = _plan(server.endpoint, server.manager_headers, plan_id, 1)[
            "recollection_work_items"]
        assert work_summary["settled_task_count"] == 1, work_summary
        assert work_summary["items"][0]["settlement"]["released_count"] == 1

        # 原计划仍然确认时，刚刚释放的唯一额度可以再分配一次。
        task_retry = _ct_post(server, "", task_body, n_status=201)
        task_retry = _act(server, task_retry, "confirm")
        assert task_retry["status"] == "confirmed"
        assert task_retry["recollection_allocation"]["target_count"] == 1
        cancelled_again = _act(
            server, task_retry, "cancel", reason="再次确认执行单尚未派发"
        )
        assert cancelled_again["recollection_settlement"]["released_count"] == 1

        plan_cancelled = _al_post(
            server.endpoint,
            server.manager_headers,
            f"plans/{plan_id}/cancel",
            "settlement-plan-cancel-after-disposition",
            {"expected_revision": 1, "reason": "采集任务均已结算，关闭原计划"},
        )
        assert plan_cancelled.status_code == 200, plan_cancelled.text
        assert plan_cancelled.json()["status"] == "cancelled"


def test_partial_hdf5_recollection_settlement_releases_only_unfilled_slots(server, tmp_path):
    with StorageClient(
        server.endpoint,
        server.token,
        str_project=server.project,
        path_state_dir=tmp_path / "uploads",
    ) as client:
        _frozen, export = _frozen_snapshot(server)
        preview_request, facts = _positive_request(client, tmp_path, server, export)
        initial_response = _preview(server, server.manager_headers, preview_request)
        assert initial_response.status_code == 200, initial_response.text
        initial_preview = initial_response.json()
        protocol_ref = initial_preview["evaluation_config_ref"]

        # 保持同一真实验证证据，只把建议上限提高到两条，覆盖已交付一条/缺一条。
        policy = _policy_doc(protocol_ref, len(facts["train_ids"]) + 2)
        policy["groups"][0]["max_new_qualified"] = 2
        policy_ref = _publish_evidence(
            client, tmp_path / "partial-settlement-policy",
            {"policy.json": policy}, "policy.json",
        )[0]["policy.json"]
        preview_request = {**preview_request, "policy_ref": policy_ref}
        preview_response = _preview(server, server.manager_headers, preview_request)
        assert preview_response.status_code == 200, preview_response.text
        group = _group(preview_response.json())
        assert group["counts"]["suggested_new_qualified_count"] == 2

        plan_body = _proposal_body(preview_request, group, 2,
                                   "最多补充两条末端对准示范")
        draft = _al_post(server.endpoint, server.manager_headers, "plans",
                         "partial-settlement-plan", plan_body)
        assert draft.status_code == 201, draft.text
        plan_id = draft.json()["plan_id"]
        confirmed = _confirm_settled(server, plan_id, "partial-settlement-confirm",
                                     "确认两条上限的复采目标")
        assert confirmed.status_code == 200, confirmed.text
        plan_ref = _plan(server.endpoint, server.manager_headers, plan_id, 1)["plan_ref"]

        task = _ct_post(server, "", _collection_body(group, plan_ref, 2), n_status=201)
        task = _act(server, task, "confirm")
        task = _act(server, task, "orders", operator_id="operator-one",
                    robot_id="robot-one", allocated_count=2)
        raw_pin = _publish_recording(client)
        batch_id = "partial-settlement-" + task["collection_task_id"][:12]
        task, _episode, no_closure = _admit_episode(
            server, client, task, tmp_path, batch_id,
            confirmed.json()["confirmation"]["at"],
            str_instruction_english=(
                "Add a complete successful teleoperated alignment demonstration in the same scene"
            ),
            opt_raw_pin=raw_pin,
            b_close=False,
        )
        assert no_closure is None
        assert task["counts"]["qualified_count"] == 1
        assert task["target_met"] is False

        task = _act(server, task, "close", reason="只按重新核验合格的一条结项",
                    accept_shortfall=True)
        assert task["status"] == "completed"
        assert task["target_met"] is False
        assert task["recollection_settlement"]["mode"] == "partial_close"
        assert task["recollection_settlement"]["qualified_count"] == 1
        assert task["recollection_settlement"]["released_count"] == 1

        closure = task["closures"][0]
        template = _template(server, task["collection_task_id"], closure["closure_id"],
                             batch_id, headers=server.manager_headers)
        assert template.status_code == 200, template.text
        payload = json.dumps(template.json()["artifact"], sort_keys=True,
                             separators=(",", ":"), ensure_ascii=False).encode("utf-8")
        artifact = _fixed_bundle(
            client, tmp_path / "partial-settlement-feedback",
            {"plan-feedback.json": payload}, "plan-feedback.json",
        )[0]["plan-feedback.json"]
        feedback = _feedback(
            server, task["collection_task_id"], closure["closure_id"],
            "partial-settlement-feedback", {
                "batch_id": batch_id,
                "artifact": artifact,
                "reason": "按固定部分结项批次回写一条合格示范",
            }, headers=server.manager_headers,
        )
        assert feedback.status_code == 200, feedback.text
        assert feedback.json()["record_seq"] == 1
        receipt = _receipt(server, task["collection_task_id"], closure["closure_id"],
                           batch_id, headers=server.manager_headers)
        assert receipt.status_code == 200, receipt.text
        progress = _plan(server.endpoint, server.manager_headers, plan_id, 1)[
            "recollection_progress"][0]
        assert progress["historical_qualified_count"] == 1
        assert progress["remaining_target"] == 1
        work_summary = _plan(server.endpoint, server.manager_headers, plan_id, 1)[
            "recollection_work_items"]
        assert work_summary["settled_task_count"] == 1, work_summary
        assert work_summary["items"][0]["closures"][0]["target_met"] is False

        plan_cancelled = _al_post(
            server.endpoint, server.manager_headers, f"plans/{plan_id}/cancel",
            "partial-settlement-plan-cancel", {
                "expected_revision": 1,
                "reason": "保留已入账示范并终止未填补缺额",
            },
        )
        assert plan_cancelled.status_code == 200, plan_cancelled.text


def test_full_close_settlement_is_terminal_and_cannot_credit_again(server, tmp_path):
    """达标 full_close 也是复采结算终态：不得重开或继续累积计划信用。

    目标恰好为一条、释放额度为零的结项过去可被 reopen 绕过；重开后登记/回流/反馈
    会在原计划仍确认时把 historical_qualified_count 推过目标。这里用真实 HDF5 固化
    首次达标与反馈，再逐一尝试重开、登记、回流与第二次反馈，验证计划进度恒为 1。
    登记操作与 QC 事实按既有测试夹具模拟，原始录制字节来自 SP_DATA_LOOP_HDF5。
    """
    with StorageClient(
        server.endpoint,
        server.token,
        str_project=server.project,
        path_state_dir=tmp_path / "uploads",
    ) as client:
        _frozen, export = _frozen_snapshot(server)
        preview_request, _ = _positive_request(client, tmp_path, server, export)
        preview = _preview(server, server.manager_headers, preview_request)
        assert preview.status_code == 200, preview.text
        group = _group(preview.json())
        plan_body = _proposal_body(
            preview_request, group, 1, "结算达标复采工作并验证终态"
        )
        draft = _al_post(
            server.endpoint, server.manager_headers, "plans",
            "full-settlement-plan-create", plan_body,
        )
        assert draft.status_code == 201, draft.text
        plan_id = draft.json()["plan_id"]
        confirmed = _confirm_settled(
            server, plan_id, "full-settlement-plan-confirm", "确认一条达标复采目标"
        )
        assert confirmed.status_code == 200, confirmed.text
        plan_ref = _plan(server.endpoint, server.manager_headers, plan_id, 1)["plan_ref"]

        task = _ct_post(server, "", _collection_body(group, plan_ref, 1), n_status=201)
        task = _act(server, task, "confirm")
        task = _act(
            server, task, "orders", operator_id="operator-one",
            robot_id="robot-one", allocated_count=1,
        )
        order = task["orders"][0]
        outbound = _act(
            server, task, "handovers",
            execution_order_id=order["execution_order_id"],
            transfer_id="full-settlement-outbound",
        )
        raw_pin = _publish_recording(client)
        assert raw_pin is not None, "full settlement test requires SP_DATA_LOOP_HDF5"
        batch_id = "full-settlement-" + task["collection_task_id"][:12]
        task, _episode, no_closure = _admit_episode(
            server, client, task, tmp_path, batch_id,
            confirmed.json()["confirmation"]["at"],
            str_instruction_english=(
                "Add one complete successful teleoperated alignment demonstration"
            ),
            opt_raw_pin=raw_pin,
            b_close=False,
        )
        assert no_closure is None
        assert task["counts"]["qualified_count"] == 1
        assert task["target_met"] is True

        task = _act(
            server, task, "close", reason="复采目标已达成，按复采结算终态结项",
            accept_shortfall=True,
        )
        assert task["status"] == "completed"
        settlement = task["recollection_settlement"]
        assert settlement["mode"] == "full_close"
        assert settlement["qualified_count"] == 1
        assert settlement["released_count"] == 0
        original_settlement = dict(settlement)
        closure = task["closures"][0]
        assert closure["recollection_settlement"] == settlement

        template = _template(
            server, task["collection_task_id"], closure["closure_id"],
            batch_id, headers=server.manager_headers,
        )
        assert template.status_code == 200, template.text
        payload = json.dumps(
            template.json()["artifact"], sort_keys=True,
            separators=(",", ":"), ensure_ascii=False,
        ).encode("utf-8")
        artifact = _fixed_bundle(
            client, tmp_path / "full-settlement-feedback",
            {"plan-feedback.json": payload}, "plan-feedback.json",
        )[0]["plan-feedback.json"]
        reason = "按达标 full_close 批次回写一条合格示范"
        feedback = _feedback(
            server, task["collection_task_id"], closure["closure_id"],
            "full-settlement-feedback", {
                "batch_id": batch_id,
                "artifact": artifact,
                "reason": reason,
            }, headers=server.manager_headers,
        )
        assert feedback.status_code == 200, feedback.text
        assert feedback.json()["record_seq"] == 1
        replay = _feedback(
            server, task["collection_task_id"], closure["closure_id"],
            "full-settlement-feedback-replay", {
                "batch_id": batch_id,
                "artifact": artifact,
                "reason": reason,
            }, headers=server.manager_headers,
        )
        assert replay.status_code == 200, replay.text
        assert replay.json()["record_seq"] == 1
        receipt = _receipt(
            server, task["collection_task_id"], closure["closure_id"],
            batch_id, headers=server.manager_headers,
        )
        assert receipt.status_code == 200, receipt.text
        assert receipt.json()["record_seq"] == 1

        # 同一固定结项/批次之外的第二次反馈不能把计划信用推到目标之外。
        extra_batch = batch_id + "-extra"
        extra = _feedback(
            server, task["collection_task_id"], closure["closure_id"],
            "full-settlement-feedback-extra", {
                "batch_id": extra_batch,
                "artifact": artifact,
                "reason": reason,
            }, headers=server.manager_headers,
        )
        assert extra.status_code != 200, extra.text
        assert extra.json()["error"]["code"] in {
            "invalid_evidence", "source_missing", "record_conflict",
            "reference_mismatch",
        }, extra.text

        progress = _plan(server.endpoint, server.manager_headers, plan_id, 1)[
            "recollection_progress"][0]
        assert progress["historical_qualified_count"] == 1
        assert progress["remaining_target"] == 0

        # 结算后的任务不能再重开；错误必须稳定为 409 recollection_conflict。
        conflict = _act(server, task, "reopen", n_status=409, reason="结算后不能重开")
        assert conflict["error"]["code"] == "recollection_conflict"
        assert conflict["error"]["message"] == "task_settled"
        details = conflict["error"].get("details", {})
        assert details.get("reason") == "task_settled"
        assert details.get("mode") == "full_close"
        assert details.get("released_count") == 0

        # 已结项任务上的登记、回流与计划反馈都不能再产生信用。
        register = _act(
            server, task, "episodes", n_status=409,
            execution_order_id=order["execution_order_id"], artifact=artifact,
        )
        assert register["error"]["code"] == "invalid_state", register.text
        late = _attempt(
            task, order, "late-after-full-settlement", batch_id,
            str_status="not_saved",
        )
        late_artifact = _publish_declaration(
            server, tmp_path, task, order, "full-settlement-late-return",
            [late], outbound["transfer_id"], "full-settlement-late-return",
        )
        late_receipt = _ct_post(
            server, f"/{task['collection_task_id']}/returns",
            {"artifact": late_artifact},
        )
        assert late_receipt["status"] == "rejected", late_receipt
        assert late_receipt["items"][0]["code"] == "task_completed", late_receipt

        observed = _ct_get(
            server, f"/{task['collection_task_id']}",
            headers=server.manager_headers,
        )
        assert observed["status"] == "completed"
        assert observed["state_version"] == task["state_version"]
        assert observed["recollection_settlement"] == original_settlement
        progress = _plan(server.endpoint, server.manager_headers, plan_id, 1)[
            "recollection_progress"][0]
        assert progress["historical_qualified_count"] == 1
        assert progress["remaining_target"] == 0
        work_summary = _plan(server.endpoint, server.manager_headers, plan_id, 1)[
            "recollection_work_items"]
        assert work_summary["settled_task_count"] == 1, work_summary
        assert work_summary["items"][0]["settlement"] == original_settlement


def test_normal_close_blocked_with_unconfirmed_order_until_cancel_confirm(server, tmp_path):
    """复采任务即使已达标，存在未确认取消的执行单时也不能普通结项，且范围保持锁定直至 cancel-confirm。"""
    with StorageClient(
        server.endpoint,
        server.token,
        str_project=server.project,
        path_state_dir=tmp_path / "uploads-p1-3",
    ) as client:
        _frozen, export = _frozen_snapshot(server)
        preview_request, _facts = _positive_request(client, tmp_path, server, export)
        preview = _preview(server, server.manager_headers, preview_request)
        assert preview.status_code == 200, preview.text
        group = _group(preview.json())

        plan_body = _proposal_body(preview_request, group, 1, "复采执行单取消未确认闭环")
        draft = _al_post(
            server.endpoint,
            server.manager_headers,
            "plans",
            "unconfirmed-close-plan-1",
            plan_body,
        )
        assert draft.status_code == 201, draft.text
        plan_id = draft.json()["plan_id"]
        manual_plan2 = {key: val for key, val in plan_body.items() if key != "proposal_ref"}
        draft2 = _al_post(
            server.endpoint,
            server.manager_headers,
            "plans",
            "unconfirmed-close-plan-2",
            manual_plan2,
        )
        assert draft2.status_code == 201, draft2.text
        plan2_id = draft2.json()["plan_id"]
        confirmed = _confirm_settled(
            server, plan_id, "unconfirmed-close-plan-1-confirm", "确认计划一"
        )
        assert confirmed.status_code == 200, confirmed.text
        plan_ref = _plan(server.endpoint, server.manager_headers, plan_id, 1)["plan_ref"]

        task = _ct_post(server, "", _collection_body(group, plan_ref, 1), n_status=201)
        task = _act(server, task, "confirm")
        task = _act(
            server,
            task,
            "orders",
            operator_id="operator-one",
            robot_id="robot-one",
            allocated_count=1,
        )
        task = _act(
            server,
            task,
            "orders",
            operator_id="operator-two",
            robot_id="robot-two",
            allocated_count=1,
        )
        order_done = task["orders"][0]
        order_cancel = task["orders"][1]
        outbound_cancel = _ct_post(
            server,
            f"/{task['collection_task_id']}/handovers",
            {
                "expected_state_version": task["state_version"],
                "execution_order_id": order_cancel["execution_order_id"],
                "transfer_id": "unconfirmed-cancel-outbound",
            },
            n_status=200,
        )
        task = _ct_get(server, f"/{task['collection_task_id']}")

        batch_id = "unconfirmed-close-" + task["collection_task_id"][:12]
        task, _episode, no_closure = _admit_episode(
            server,
            client,
            task,
            tmp_path,
            batch_id,
            task["confirmed_at"],
            str_instruction_english=(
                "Add a complete successful teleoperated alignment demonstration in the same scene"
            ),
            opt_raw_pin=None,
            b_close=False,
        )
        assert no_closure is None
        assert task["target_met"] is True

        # 第二条执行单仅人工登记 cancel_unconfirmed（仍为 open 且无停止回执）。
        task = _act(
            server,
            task,
            "dispositions",
            execution_order_id=order_cancel["execution_order_id"],
            disposition="cancel_unconfirmed",
            reason="现场口头通知暂停，尚未确认停止",
        )

        # 普通结项（accept_shortfall=False）必须同样被拒，绝不能放行成 completed。
        blocked_close = _act(
            server,
            task,
            "close",
            n_status=409,
            reason="第一单已达标但第二单取消未确认",
        )
        assert blocked_close["error"]["code"] == "invalid_state", blocked_close

        # 原计划取消被拒，且同（任务, 场景）的第二份计划也不得在未结清前确认。
        blocked_plan_cancel = _al_post(
            server.endpoint,
            server.manager_headers,
            f"plans/{plan_id}/cancel",
            "unconfirmed-plan-cancel-blocked",
            {"expected_revision": 1, "reason": "仍有未确认执行单"},
        )
        assert blocked_plan_cancel.status_code == 409, blocked_plan_cancel.text

        blocked_confirm2 = _confirm_settled(
            server, plan2_id, "unconfirmed-close-plan-2-confirm-early", "范围仍锁定不应确认"
        )
        assert blocked_confirm2.status_code == 409, blocked_confirm2.text

        # 完成 cancel-request -> cancel_received 回流 -> cancel-confirm 闭环。
        task = _ct_get(server, f"/{task['collection_task_id']}")
        req_id = "req-unconfirmed-close"
        req_res = _ct_post(
            server,
            f"/{task['collection_task_id']}/orders/{order_cancel['execution_order_id']}/cancel-request",
            {
                "expected_state_version": task["state_version"],
                "execution_order_ref": order_cancel["ref"],
                "request_id": req_id,
                "reason": "补发取消请求以确认停止",
            },
            n_status=200,
        )
        assert req_res["status"] == "requested"

        str_cancel_at = _now()
        cancel_evt = {
            **_cancel_event(order_cancel, "evt-unconfirmed-close", str_cancel_at, req_id),
            "operator_id": order_cancel["operator_id"],
            "robot_id": order_cancel["robot_id"],
        }
        cancel_artifact = _packed_return(
            client,
            tmp_path / "cancel-return-p1-3",
            outbound_cancel,
            "unconfirmed-cancel-return",
            events=[cancel_evt],
            at=str_cancel_at,
        )
        ret = _ct_post(
            server,
            f"/{task['collection_task_id']}/returns",
            {"artifact": cancel_artifact},
            n_status=200,
        )
        assert ret["execution_events"][0]["status"] == "accepted", ret

        task = _ct_get(server, f"/{task['collection_task_id']}")
        conf_res = _ct_post(
            server,
            f"/{task['collection_task_id']}/orders/{order_cancel['execution_order_id']}/cancel-confirm",
            {
                "expected_state_version": task["state_version"],
                "execution_order_ref": order_cancel["ref"],
                "request_id": req_id,
                "cancel_record_id": "evt-unconfirmed-close",
                "producer": cancel_evt["producer"],
                "occurred_at": cancel_evt["occurred_at"],
                "reason": "收到执行端取消确认回执",
            },
            n_status=200,
        )
        assert conf_res["status"] == "confirmed", conf_res

        # 现在可以正常结项并完成计划反馈；完成后范围释放、新计划可确认。
        task = _act(server, _ct_get(server, f"/{task['collection_task_id']}"), "close", reason="所有执行单均已安全结清")
        assert task["status"] == "completed", task
        closure = task["closures"][0]
        template = _template(
            server,
            task["collection_task_id"],
            closure["closure_id"],
            batch_id,
            headers=server.manager_headers,
        )
        assert template.status_code == 200, template.text
        payload = json.dumps(
            template.json()["artifact"],
            sort_keys=True,
            separators=(",", ":"),
            ensure_ascii=False,
        ).encode("utf-8")
        fb_artifact = _fixed_bundle(
            client,
            tmp_path / "unconfirmed-close-feedback",
            {"plan-feedback.json": payload},
            "plan-feedback.json",
        )[0]["plan-feedback.json"]
        fb = _feedback(
            server,
            task["collection_task_id"],
            closure["closure_id"],
            "unconfirmed-close-feedback",
            {"batch_id": batch_id, "artifact": fb_artifact, "reason": "写入固定批次信用"},
            headers=server.manager_headers,
        )
        assert fb.status_code == 200, fb.text
        rc = _receipt(
            server,
            task["collection_task_id"],
            closure["closure_id"],
            batch_id,
            headers=server.manager_headers,
        )
        assert rc.status_code == 200, rc.text

        plan_cancelled = _al_post(
            server.endpoint,
            server.manager_headers,
            f"plans/{plan_id}/cancel",
            "unconfirmed-plan-cancel-ok",
            {"expected_revision": 1, "reason": "所有执行单和反馈已结清"},
        )
        assert plan_cancelled.status_code == 200, plan_cancelled.text

        confirmed2 = _confirm_settled(
            server, plan2_id, "unconfirmed-close-plan-2-confirm-ok", "原任务结清后可确认新计划"
        )
        assert confirmed2.status_code == 200, confirmed2.text
