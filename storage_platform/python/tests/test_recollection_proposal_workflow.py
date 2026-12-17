"""真实后端/CLI 端到端：从只读复采预览承接到采集回写。

覆盖本轮持久化（提案承接）契约。当前预览只读入口见
:mod:`test_recollection_preview`，本用例复用它构造的真实冻结训练快照与固定合成
消费/案例证据，并将预览建议接到现有计划、采集任务和计划反馈路径：

1. ``sp active-learning plan-create --body-file`` 接受
   ``proposal_ref = {preview: <四字段预览请求>, proposal_digest: groups[n].proposal_digest}``，
   创建草稿；草稿响应、计划导出的 ``plan`` 都保留 ``proposal_ref`` 与
   ``proposal_binding``（cv41 复采历史 8 字段：``task_id/scene_id/proposal_digest/
   input_digest/observed_state_digest/suggested_new_qualified_count/instruction/
   recollection_target``）。人工目标以 ``groups[0].recollection_target``
   为准，可小于等于建议数量；超过建议或伪造摘要失败关闭。
2. ``plan-confirm`` 重新核对固定预览并逐字段比对同一 8 字段绑定（不回写、
   不扩展不可变正文）；同一任务/场景的两个既有草稿并发确认，
   最多一个成功，另一个 409；同一幂等键重放返回同一已确认决定。
3. ``sp collection create`` 用固定 ``plan_ref``、建议指令和建议数量创建任务，
   旧 cv19 幂等重放返回同一任务；随后按现有流程确认、分配执行单、提交一组新的
   成功纯遥操作原始数据及转换/质检/正式证据、结项。
4. 按现有计划反馈模板发布固定 artifact；断言计划进度、入账来源、计划固定 pin、
   结项导出 archive 与只读 lineage trace 全部指向同一 ``plan_ref.sha256``，
   ``qualified_count == 1``，且重放或新幂等键不得重复入账。
5. 用原冻结成员加本次返回的派生包冻结下一份快照，确认新 episode 已合格并进入
   下一次交付；整个过程不训练真实模型。

不启动真实模型、不访问外部服务、不驱动机器人。测试末尾在 ``tmp_path`` 保存一份
不含任何凭据的 e2e 摘要 JSON，供复现核对。
"""

from __future__ import annotations

import copy
import hashlib
import json
import os
import time
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
from types import SimpleNamespace
from uuid import uuid4

import pytest
import requests

import sp_server
from sp_admin import collection_export
from sp_client.client import StorageClient
from sp_client.manifest import build_manifest
from test_active_learning_recollection_recheck import _plan
from test_active_learning_workflow import (
    _PASSWORD,
    _fixed_bundle,
    _get,
    _post,
    _session,
)
from test_collection_lineage_trace import _nodes, _task_node, _trace_ok
from test_collection_plan_feedback import (
    _admit_episode,
    _feedback,
    _plan_body_sha,
    _receipt,
    _template,
)
from test_collection_tasks import _ASSIGNMENT, _post as _ct_post
from test_quality_workflow import _flow, _request
from test_recollection_preview import (
    _SCENE,
    _TASK,
    _frozen_snapshot,
    _group,
    _positive_request,
    _preview,
    _run_cli,
)

sp_server.server_bin_or_skip()

_MANAGER = "al-proposal-manager"
_READER = "al-proposal-reader"
_ADMIN = "al-proposal-admin"

# cv41 复采提案绑定的历史 8 字段形状。cv43 待标注绑定是另一套扩展形状；
# 二者不得互相污染，否则历史草稿确认与 plan_ref 正文协议会被静默改变。
_RECOLLECTION_BINDING_FIELDS = {
    "task_id",
    "scene_id",
    "proposal_digest",
    "input_digest",
    "observed_state_digest",
    "suggested_new_qualified_count",
    "instruction",
    "recollection_target",
}


@pytest.fixture
def server(tmp_path_factory):
    path_root = tmp_path_factory.mktemp("al-recollection-proposal")
    project = sp_server.bootstrap_project("al-proposal-main", path_root)
    other = sp_server.bootstrap_project("al-proposal-other", path_root)
    sp_server.bootstrap_user(
        _ADMIN, _PASSWORD, [(project, True), (other, True)], path_root, b_admin=True
    )
    sp_server.bootstrap_user(_MANAGER, _PASSWORD, [(project, True)], path_root)
    sp_server.bootstrap_user(_READER, _PASSWORD, [(project, False)], path_root)
    token = sp_server.issue_token(project, path_root, b_write=True)
    proc, endpoint = sp_server.launch_distributed_server(
        path_root,
        map_extra_env={"WEB_LOGIN_RATE_LIMIT_COUNT": "1000"},
        str_log_tag="sp-al-recollection-proposal",
    )
    try:
        obj = SimpleNamespace(
            root=path_root,
            endpoint=endpoint,
            project=project,
            other=other,
            proc=proc,
            token=token,
        )
        obj.headers = _session(endpoint, _ADMIN, project)
        obj.manager_headers = _session(endpoint, _MANAGER, project)
        obj.reader_headers = _session(endpoint, _READER, project)
        # test_collection_lineage_trace 的只读 helper 默认使用 ``server.reader``。
        obj.reader = obj.reader_headers
        obj.other_headers = _session(endpoint, _ADMIN, other)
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
        sp_server.terminate(obj.proc)


# ---------------------------------------------------------------------------
# CLI 会话与计划/任务正文辅助
# ---------------------------------------------------------------------------


def _cli_login(tmp_path, server):
    session_file = tmp_path / "proposal-session.json"
    path_password = tmp_path / "manager-password"
    path_password.write_text(_PASSWORD, encoding="utf-8")
    os.chmod(path_password, 0o600)
    res = _run_cli(
        tmp_path,
        server,
        ["--endpoint", server.endpoint, "auth", "login",
         "--username", _MANAGER,
         "--password-file", str(path_password), "--json"],
        session_file,
    )
    assert res.returncode == 0, (res.returncode, res.stdout, res.stderr)
    res = _run_cli(
        tmp_path,
        server,
        ["auth", "project", "--id", server.project, "--json"],
        session_file,
    )
    assert res.returncode == 0, (res.returncode, res.stdout, res.stderr)
    return session_file


def _run_cli_body(tmp_path, server, session_file, v_argv, js_body, str_key):
    path_body = tmp_path / f"body-{str_key}.json"
    path_body.write_text(json.dumps(js_body, ensure_ascii=False), encoding="utf-8")
    os.chmod(path_body, 0o600)
    # ``--idempotency-key`` 是路由叶子命令的选项，放在业务子命令之后；
    # ``--session-file`` 是全局选项，由 ``sp_cli`` 在子命令前解析。
    res = _run_cli(
        tmp_path,
        server,
        [*v_argv, "--body-file", str(path_body),
         "--idempotency-key", str_key],
        session_file,
    )
    assert res.returncode == 0, (res.returncode, res.stdout, res.stderr)
    return json.loads(res.stdout)


def _proposal_body(preview_request, group, n_target, str_reason):
    """Existing human plan body plus the fixed proposal binding."""
    return {
        "expected_revision": 0,
        "inventory_id": preview_request["inventory_id"],
        "feedback_refs": [preview_request["feedback_ref"]],
        "groups": [{
            "task_id": _TASK,
            "scene_id": _SCENE,
            "assessment": {"kind": "weak", "reason": str_reason},
            "priority_order": 1,
            "annotation_quota": 0,
            "recollection_target": n_target,
        }],
        "proposal_ref": {
            "preview": preview_request,
            "proposal_digest": group["proposal_digest"],
        },
    }


def _collection_body(preview_group, plan_ref, n_target):
    return {
        "task_id": _TASK,
        "scene_id": _SCENE,
        "instruction": preview_group["acquisition_spec"]["instruction"],
        "owner_id": "collector-lead",
        "target_count": n_target,
        "reason": "按固定复采提案补充合格示范",
        "source": {"kind": "active_learning", "plan_ref": plan_ref},
    }


def _publish_recording(client):
    str_recording = os.environ.get("SP_DATA_LOOP_HDF5")
    if not str_recording:
        return None
    path_recording = Path(str_recording)
    digest = hashlib.sha256()
    with path_recording.open("rb") as recording:
        assert recording.read(8) == b"\x89HDF\r\n\x1a\n"
        recording.seek(0)
        for chunk in iter(lambda: recording.read(1024 * 1024), b""):
            digest.update(chunk)
    str_blob = client.upload_file(path_recording).str_blob_id
    str_package = client.create_package().str_package_id
    n_version = client.create_version(str_package, 0).n_version
    str_path = "episode_0.hdf5"
    manifest = build_manifest([{"path": str_path, "role": "raw", "blob_id": str_blob}])
    accepted = client.set_manifest(str_package, n_version, manifest)
    client.publish_version(str_package, n_version, accepted.str_manifest_digest)
    return {"package_id": str_package, "version": n_version, "path": str_path,
            "sha256": digest.hexdigest()}


def _assert_proposal_binding(binding, preview, group, n_target):
    """cv41 复采绑定必须逐字保留历史 8 字段形状与取值。

    创建草稿、确认重算、导出正文都复用同一断言，确保确认只重算核对、
    不回写或扩展不可变绑定。
    """
    assert isinstance(binding, dict) and binding, binding
    assert set(binding) == _RECOLLECTION_BINDING_FIELDS, binding
    assert binding == {
        "task_id": _TASK,
        "scene_id": _SCENE,
        "proposal_digest": group["proposal_digest"],
        "input_digest": preview["input_digest"],
        "observed_state_digest": preview["observed_state_digest"],
        "suggested_new_qualified_count":
            group["counts"]["suggested_new_qualified_count"],
        "instruction": group["acquisition_spec"]["instruction"],
        "recollection_target": n_target,
    }, binding


def _confirm(server, str_plan_id, str_key, str_reason):
    return _post(
        server.endpoint,
        server.manager_headers,
        f"plans/{str_plan_id}/confirm",
        str_key,
        {"expected_revision": 1, "reason": str_reason},
    )


def _confirm_settled(server, str_plan_id, str_key, str_reason, n_attempts=6):
    """Retry only transient 503 with the same key; the result must settle."""
    res = _confirm(server, str_plan_id, str_key, str_reason)
    for _ in range(n_attempts - 1):
        if res.status_code != 503:
            break
        time.sleep(0.15)
        res = _confirm(server, str_plan_id, str_key, str_reason)
    return res


def _plan_items(server, headers=None):
    return _get(
        server.endpoint,
        server.manager_headers if headers is None else headers,
        "plans",
    ).json()["items"]


def _task_confirm(server, task, str_key):
    return requests.post(
        f"{server.endpoint}/v1/collection-tasks/{task['collection_task_id']}/confirm",
        headers={**server.manager_headers, "Idempotency-Key": str_key},
        json={"expected_state_version": task["state_version"]},
        timeout=30,
    )


def _task_confirm_settled(server, task, str_key, n_attempts=6):
    res = _task_confirm(server, task, str_key)
    for _ in range(n_attempts - 1):
        if res.status_code != 503:
            break
        time.sleep(0.15)
        res = _task_confirm(server, task, str_key)
    return res


def _ct_action_settled(server, task, str_action, str_key, n_status=200, **fields):
    """Collection write with same-key retry on the documented transient 503."""
    body = {"expected_state_version": task["state_version"], **fields}
    url = (
        f"{server.endpoint}/v1/collection-tasks/{task['collection_task_id']}/"
        f"{str_action}"
    )
    headers = {**server.headers, "Idempotency-Key": str_key}
    res = requests.post(url, headers=headers, json=body, timeout=30)
    for _ in range(5):
        if res.status_code != 503:
            break
        time.sleep(0.15)
        res = requests.post(url, headers=headers, json=body, timeout=30)
    assert res.status_code == n_status, (str_action, res.status_code, res.text)
    return res.json()


def _freeze_with_new_member(server, frozen, original_export, derived_ref):
    """Freeze original members plus the precise derived package returned by CT."""
    members = list(frozen["members"])
    members.append({
        "package_id": derived_ref["package_id"],
        "episode_index": derived_ref["episode_index"],
    })
    draft = _request(
        server,
        "POST",
        "/v1/training/snapshots",
        {"name": "recollection proposal next delivery", "members": members},
    ).json()
    frozen_next = _request(
        server,
        "POST",
        f"/v1/training/snapshots/{draft['snapshot_id']}/freeze",
        {"expected_revision": draft["revision"]},
    ).json()
    assert frozen_next["state"] == "FROZEN", frozen_next
    export = _request(
        server, "GET", f"/v1/training/snapshots/{frozen_next['snapshot_id']}/export"
    ).json()
    snapshot = json.loads(export["files"]["snapshot.json"])
    splits = json.loads(export["files"]["splits.json"])
    original_splits = json.loads(original_export["files"]["splits.json"])
    episode_id = f"{derived_ref['package_id']}/{derived_ref['episode_index']}"
    assert episode_id in {item["episode_id"] for item in snapshot["episodes"]}
    assert set(splits["train"]) == set(original_splits["train"]) | {episode_id}
    assert splits["val"] == original_splits["val"]
    assert splits["test"] == original_splits["test"]
    return frozen_next, episode_id


# ---------------------------------------------------------------------------
# 主流程
# ---------------------------------------------------------------------------


def test_proposal_plan_collection_feedback_end_to_end(server, tmp_path):
    with StorageClient(
        server.endpoint,
        server.token,
        str_project=server.project,
        path_state_dir=tmp_path / "uploads",
    ) as client:
        # 真实冻结快照导出 + 固定合成消费/逐案例评估 -> 可执行预览。
        frozen, export = _frozen_snapshot(server)
        preview_request, _facts = _positive_request(client, tmp_path, server, export)

        res_preview = _preview(server, server.manager_headers, preview_request)
        assert res_preview.status_code == 200, res_preview.text
        preview = res_preview.json()
        session_file = _cli_login(tmp_path, server)
        assert _run_cli_body(
            tmp_path, server, session_file,
            ["active-learning", "recollection-preview"], preview_request, "proposal-preview",
        ) == preview
        assert preview["decision"] == "recollect_demo", preview
        group = _group(preview)
        assert group["can_generate_request"] is True, group
        n_suggested = group["counts"]["suggested_new_qualified_count"]
        assert n_suggested == 1, group["counts"]
        n_target = n_suggested
        assert 0 < n_target <= n_suggested

        plan_body = _proposal_body(
            preview_request, group, n_target, "按固定预览建议补充末端对准示范"
        )
        n_plans_before = len(_plan_items(server))

        # ---- 反例：伪造摘要 / 超建议目标 / 跨项目，均不得留下计划 ----
        forged = copy.deepcopy(plan_body)
        forged["proposal_ref"]["proposal_digest"] = "0" * 64
        res_forged = _post(
            server.endpoint,
            server.manager_headers,
            "plans",
            "proposal-forged-digest",
            forged,
        )
        assert res_forged.status_code in (400, 409, 422), res_forged.text
        assert res_forged.json()["error"]["code"], res_forged.text

        over = copy.deepcopy(plan_body)
        over["groups"][0]["recollection_target"] = n_suggested + 1
        res_over = _post(
            server.endpoint,
            server.manager_headers,
            "plans",
            "proposal-over-target",
            over,
        )
        assert res_over.status_code in (400, 409, 422), res_over.text
        assert res_over.json()["error"]["code"], res_over.text

        scoped = copy.deepcopy(plan_body)
        scoped["groups"][0]["condition_ref"] = {
            "condition_id": "socket-position-left",
            "definition_ref": {"sha256": "0" * 64},
        }
        res_scoped = _post(
            server.endpoint, server.manager_headers, "plans",
            "proposal-condition-unsupported", scoped,
        )
        assert res_scoped.status_code == 400, res_scoped.text
        assert res_scoped.json()["error"]["code"] == "invalid_request"

        res_cross = _post(
            server.endpoint,
            server.other_headers,
            "plans",
            "proposal-wrong-project",
            plan_body,
        )
        assert res_cross.status_code in (403, 404), res_cross.text
        assert len(_plan_items(server)) == n_plans_before
        assert _plan_items(server, headers=server.other_headers) == []

        # ---- CLI 与 HTTP 各建一份既有草稿，承接同一预览建议 ----
        draft_cli = _run_cli_body(
            tmp_path,
            server,
            session_file,
            ["active-learning", "plan-create"],
            plan_body,
            "proposal-plan-cli",
        )
        assert draft_cli["status"] == "draft", draft_cli
        assert draft_cli["proposal_ref"] == plan_body["proposal_ref"], draft_cli
        _assert_proposal_binding(draft_cli["proposal_binding"], preview, group, n_target)

        draft_http_res = _post(
            server.endpoint,
            server.manager_headers,
            "plans",
            "proposal-plan-http",
            plan_body,
        )
        assert draft_http_res.status_code == 201, draft_http_res.text
        draft_http = draft_http_res.json()
        assert draft_http["status"] == "draft", draft_http
        assert draft_http["proposal_ref"] == plan_body["proposal_ref"], draft_http
        _assert_proposal_binding(draft_http["proposal_binding"], preview, group, n_target)
        # 两份既有草稿承接同一固定预览：绑定必须逐字一致。
        assert draft_http["proposal_binding"] == draft_cli["proposal_binding"], draft_http

        # ---- 两个既有草稿并发确认：同一范围最多一个成功 ----
        attempts = [
            (draft_cli, "proposal-confirm-cli"),
            (draft_http, "proposal-confirm-http"),
        ]
        with ThreadPoolExecutor(max_workers=2) as pool:
            futures = {
                pool.submit(
                    _confirm_settled,
                    server,
                    draft["plan_id"],
                    str_key,
                    "并发确认同一固定提案范围",
                ): (draft, str_key)
                for draft, str_key in attempts
            }
            results = []
            for future in futures:
                draft, str_key = futures[future]
                results.append((draft, str_key, future.result()))

        winners = [item for item in results if item[2].status_code == 200]
        losers = [item for item in results if item[2].status_code != 200]
        assert len(winners) == 1, [
            (d["plan_id"], r.status_code, r.text) for d, _k, r in results
        ]
        assert len(losers) == 1, [
            (d["plan_id"], r.status_code, r.text) for d, _k, r in results
        ]
        winner_draft, winner_key, winner_res = winners[0]
        _loser_draft, loser_key, loser_res = losers[0]
        # 并发落败可能是确认状态机冲突（409），也可能因获胜方已改变预览依据而
        # 在重新预览时失败关闭（422）；两者都表示同一范围没有被重复确认。
        assert loser_res.status_code in (409, 422), loser_res.text
        assert loser_res.json()["error"]["code"], loser_res.text

        winner = winner_res.json()
        plan_id = winner_draft["plan_id"]
        assert winner["plan_id"] == plan_id
        assert winner["status"] == "confirmed"
        assert winner["revision"] == 1
        assert winner["confirmation"]["reason"] == "并发确认同一固定提案范围"
        str_confirmed_at = winner["confirmation"]["at"]
        # 确认在 Leader 重算后比对同一绑定，未回写、未扩展不可变正文。
        _assert_proposal_binding(winner["proposal_binding"], preview, group, n_target)
        assert (
            winner["proposal_binding"] == winner_draft["proposal_binding"]
        ), winner["proposal_binding"]

        # 同一幂等键重放必须返回首次确认决定，而不是因状态已变而报错。
        replay_winner = _run_cli_body(
            tmp_path, server, session_file,
            ["active-learning", "plan-confirm", "--plan-id", plan_id],
            {"expected_revision": 1, "reason": "并发确认同一固定提案范围"}, winner_key,
        )
        assert replay_winner["plan_id"] == plan_id
        assert replay_winner["status"] == "confirmed"
        assert replay_winner["revision"] == 1
        assert replay_winner["confirmation"] == winner["confirmation"]
        # 幂等重放不得按当前预览重写绑定，仍返回首次确认的历史 8 字段形状。
        _assert_proposal_binding(replay_winner["proposal_binding"], preview, group, n_target)
        assert replay_winner["proposal_binding"] == winner["proposal_binding"], replay_winner

        # 落败草稿重试仍是冲突（范围已被另一承诺占用）。
        loser_retry = _confirm_settled(
            server, _loser_draft["plan_id"], loser_key, "并发确认同一固定提案范围"
        )
        assert loser_retry.status_code in (409, 422), loser_retry.text

        # 预览固定状态已改变：同组不能再生成另一条可承接请求。
        res_updated = _preview(server, server.manager_headers, preview_request)
        assert res_updated.status_code == 200, res_updated.text
        updated = res_updated.json()
        updated_group = _group(updated)
        assert updated_group["decision"] == "active_recollection_pending", updated_group
        assert updated_group["can_generate_request"] is False, updated_group
        assert updated["observed_state_digest"] != preview["observed_state_digest"]
        assert updated_group["proposal_digest"] != group["proposal_digest"]

        # ---- 确认后的计划投影：固定 plan_ref 与保留的提案绑定 ----
        plan_projection = _plan(
            server.endpoint, server.manager_headers, plan_id, 1
        )
        assert plan_projection["status"] == "confirmed"
        assert plan_projection["proposal_ref"] == plan_body["proposal_ref"]
        _assert_proposal_binding(
            plan_projection["proposal_binding"], preview, group, n_target
        )
        assert (
            plan_projection["proposal_binding"] == winner["proposal_binding"]
        ), plan_projection["proposal_binding"]
        # 采用数量只以计划分组正文为准。
        assert plan_projection["groups"][0]["recollection_target"] == n_target
        plan_ref = plan_projection.get("plan_ref")
        assert isinstance(plan_ref, dict), plan_projection
        assert plan_ref["plan_id"] == plan_id
        assert int(plan_ref["revision"]) == 1
        assert len(plan_ref["sha256"]) == 64

        manual = dict(plan_body)
        del manual["proposal_ref"]
        manual_draft = _post(server.endpoint, server.manager_headers, "plans",
                             "proposal-manual-draft", manual)
        assert manual_draft.status_code == 201, manual_draft.text
        manual_confirm = _confirm_settled(server, manual_draft.json()["plan_id"],
                                         "proposal-manual-confirm", "确认重叠人工计划")
        assert manual_confirm.status_code == 409, manual_confirm.text
        assert manual_confirm.json()["error"]["code"] == "recollection_conflict"

        res_export = _get(
            server.endpoint,
            server.manager_headers,
            f"plans/{plan_id}/export",
            revision=1,
        )
        assert res_export.status_code == 200, res_export.text
        export_plan = res_export.json()["plan"]
        assert export_plan["proposal_ref"] == plan_body["proposal_ref"], export_plan
        _assert_proposal_binding(
            export_plan["proposal_binding"], preview, group, n_target
        )
        assert (
            export_plan["proposal_binding"]
            == plan_projection["proposal_binding"]
        ), export_plan
        # 导出正文就是 plan_ref 固定的不可变计划正文。
        assert _plan_body_sha(export_plan) == plan_ref["sha256"]

        # ---- CLI 从固定 plan_ref 创建采集任务（建议指令/数量）----
        task_body = _collection_body(group, plan_ref, n_target)
        unrelated = {key: value for key, value in task_body.items() if key != "source"}
        conflict = _ct_post(server, "", unrelated, n_status=409)
        assert conflict["error"]["code"] == "recollection_conflict"
        wrong_instruction = dict(task_body, instruction="使用另一条采集指令")
        conflict = _ct_post(server, "", wrong_instruction, n_status=409)
        assert conflict["error"]["code"] == "recollection_conflict"

        outside = _ct_post(server, "", dict(unrelated, scene_id="outside-reservation"), n_status=201)
        outside = _ct_action_settled(
            server, outside, "confirm", "proposal-outside-confirm"
        )
        proposed = _ct_action_settled(
            server, outside, "revisions", "proposal-outside-revise",
            reason="切换场景", scene_id=_SCENE,
        )
        outside["state_version"] = proposed["state_version"]
        conflict = _ct_action_settled(
            server, outside, f"revisions/{proposed['revision']}/activate",
            "proposal-outside-activate", n_status=409,
            reason="试图切入已有承诺的场景",
        )
        assert conflict["error"]["code"] == "recollection_conflict"

        bypass = _post(server.endpoint, server.manager_headers, f"plans/{plan_id}/records",
                       "proposal-bypass-handover", {
                           "kind": "handover", "expected_revision": 1, "reason": "直接交接",
                           "handover": {"work_type": "recollection", "recipient": "collector-lead",
                                        "manifest_sha256": winner["selection_digest"]},
                       })
        assert bypass.status_code == 409, bypass.text
        assert bypass.json()["error"]["code"] == "recollection_conflict"
        cross_task = requests.post(
            f"{server.endpoint}/v1/collection-tasks",
            headers={
                **server.other_headers,
                "Idempotency-Key": "proposal-ct-cross-project",
            },
            json=task_body,
            timeout=30,
        )
        assert cross_task.status_code in (403, 404, 409), cross_task.text

        task = _run_cli_body(
            tmp_path,
            server,
            session_file,
            ["collection", "create"],
            task_body,
            "proposal-collection-create",
        )
        replay_task = _run_cli_body(
            tmp_path,
            server,
            session_file,
            ["collection", "create"],
            task_body,
            "proposal-collection-create",
        )
        # cv19 幂等重放：同一任务身份，不再新建。
        assert (
            replay_task["collection_task_id"] == task["collection_task_id"]
        ), replay_task
        assert task["status"] == "draft", task
        assert task["instruction"] == group["acquisition_spec"]["instruction"]
        assert task["target_count"] == n_target
        assert task["source"]["kind"] == "active_learning"
        assert task["source"]["plan_ref"] == plan_ref
        assert task["source"]["group"] == {
            "task_id": _TASK,
            "scene_id": _SCENE,
            "recollection_target": n_target,
        }, task["source"]

        # 第二份同源草稿：任务确认时把目标原子计入同一复采承诺；同一范围最多一份。
        second_response = requests.post(
            f"{server.endpoint}/v1/collection-tasks",
            headers={
                **server.manager_headers,
                "Idempotency-Key": "proposal-collection-create-b",
            },
            json=task_body,
            timeout=30,
        )
        assert second_response.status_code == 201, second_response.text
        task_second = second_response.json()
        assert (
            task_second["collection_task_id"] != task["collection_task_id"]
        ), task_second

        task_attempts = [
            (task, "proposal-ct-confirm-a"),
            (task_second, "proposal-ct-confirm-b"),
        ]
        with ThreadPoolExecutor(max_workers=2) as pool:
            futures = {
                pool.submit(_task_confirm_settled, server, js_task, str_key): (
                    js_task,
                    str_key,
                )
                for js_task, str_key in task_attempts
            }
            task_results = []
            for future in futures:
                js_task, str_key = futures[future]
                task_results.append((js_task, str_key, future.result()))

        task_wins = [item for item in task_results if item[2].status_code == 200]
        task_losses = [item for item in task_results if item[2].status_code != 200]
        assert len(task_wins) == 1, [
            (t["collection_task_id"], r.status_code, r.text)
            for t, _k, r in task_results
        ]
        assert len(task_losses) == 1, [
            (t["collection_task_id"], r.status_code, r.text)
            for t, _k, r in task_results
        ]
        win_task, win_task_key, win_task_res = task_wins[0]
        lose_task, lose_task_key, lose_task_res = task_losses[0]
        assert lose_task_res.status_code == 409, lose_task_res.text
        assert lose_task_res.json()["error"]["code"] == "recollection_quota_exceeded"
        task = win_task_res.json()
        assert task["status"] == "confirmed", task
        assert task["recollection_allocation"] == {
            "plan_ref": plan_ref,
            "proposal_digest": group["proposal_digest"],
            "target_count": n_target,
        }
        assert _task_confirm_settled(server, win_task, win_task_key).json() == task
        # 同键重试仍然失败关闭，不会超发承诺额度。
        lose_retry = _task_confirm_settled(server, lose_task, lose_task_key)
        assert lose_retry.status_code == 409, lose_retry.text
        assert lose_retry.json()["error"]["code"] == "recollection_quota_exceeded"

        task = _run_cli_body(
            tmp_path, server, session_file,
            ["collection", "order-create", "--id", task["collection_task_id"]],
            {"expected_state_version": task["state_version"], **_ASSIGNMENT}, "proposal-order",
        )
        assert task["status"] == "in_progress", task
        assert task["orders"][0]["operator_id"] == _ASSIGNMENT["operator_id"]

        # 提交一组新的原始成功纯遥操作 + 转换/质检/正式证据，目标达标后结项。
        batch_id = "proposal-batch-" + uuid4().hex[:12]
        raw_pin = _publish_recording(client)
        task, facts, closure = _admit_episode(
            server, client, task, tmp_path, batch_id, str_confirmed_at,
            str_instruction_english="Add a complete successful teleoperated alignment demonstration in the same scene",
            opt_raw_pin=raw_pin,
        )
        assert closure["counts"]["qualified_count"] == 1, closure
        assert task["status"] == "completed", task

        # ---- 现有固定模板 -> 计划反馈 -> 回执 ----
        template = _template(
            server,
            task["collection_task_id"],
            closure["closure_id"],
            batch_id,
            headers=server.manager_headers,
        )
        assert template.status_code == 200, template.text
        js_template = template.json()
        assert js_template["plan_ref"] == plan_ref, js_template
        js_artifact = js_template["artifact"]
        assert js_artifact["plan_id"] == plan_id
        assert js_artifact["plan_revision"] == 1
        assert js_artifact["target"] == n_target
        assert js_artifact["target_met"] is True
        assert js_artifact["counts"]["declared_qualified"] == 1

        artifact_bytes = json.dumps(
            js_artifact, sort_keys=True, separators=(",", ":"), ensure_ascii=False
        ).encode("utf-8")
        full, _relative = _fixed_bundle(
            client,
            tmp_path / "proposal-feedback-artifact",
            {"plan-feedback.json": artifact_bytes},
            "plan-feedback.json",
        )
        artifact = full["plan-feedback.json"]

        first = _run_cli_body(
            tmp_path, server, session_file,
            ["collection", "plan-feedback-create", "--id", task["collection_task_id"],
             "--closure-id", closure["closure_id"]],
            {
                "batch_id": batch_id,
                "artifact": artifact,
                "reason": "按不可变结项批次回填固定复采提案结果",
            },
            "proposal-feedback-first",
        )
        n_record_seq = int(first["record_seq"])

        receipt = _receipt(
            server,
            task["collection_task_id"],
            closure["closure_id"],
            batch_id,
            headers=server.manager_headers,
        )
        assert receipt.status_code == 200, receipt.text
        js_receipt = receipt.json()
        assert js_receipt["plan_ref"] == plan_ref, js_receipt
        assert js_receipt["artifact"] == artifact, js_receipt
        assert js_receipt["artifact_sha256"] == artifact["sha256"], js_receipt
        assert int(js_receipt["record_seq"]) == n_record_seq, js_receipt

        # ---- 入账：精确来源、计划 pin、qualified_count=1、无重复 credit ----
        js_after_first = _plan(
            server.endpoint, server.manager_headers, plan_id, 1
        )
        js_progress = js_after_first["recollection_progress"][0]
        assert js_progress["historical_qualified_count"] == 1, js_progress
        assert js_progress["qualified_count"] == 1, js_progress
        js_record = next(
            record
            for record in js_after_first["records"]
            if int(record.get("seq", 0)) == n_record_seq
        )
        assert js_record["artifact"] == artifact, js_record
        assert js_record["counts_toward_target"] is True, js_record
        assert len(js_record["credit"]["credited"]) == 1, js_record
        credited = js_record["credit"]["credited"][0]
        assert credited["episode_id"] == facts["episode_id"]
        assert credited["collection_batch_id"] == batch_id
        origin = js_record["collection_feedback_origin"]
        assert origin["collection_task_id"] == task["collection_task_id"]
        assert origin["closure_id"] == closure["closure_id"]
        assert origin["collection_batch_id"] == batch_id
        assert int(origin["collection_task_revision"]) == int(task["revision"])

        # 新幂等键重放计划反馈：同一 record_seq，不追加入账。
        replay_feedback = _feedback(
            server,
            task["collection_task_id"],
            closure["closure_id"],
            "proposal-feedback-replay",
            {
                "batch_id": batch_id,
                "artifact": artifact,
                "reason": "按不可变结项批次回填固定复采提案结果",
            },
            headers=server.manager_headers,
        )
        assert replay_feedback.status_code in (200, 201), replay_feedback.text
        assert int(replay_feedback.json()["record_seq"]) == n_record_seq
        js_after_replay = _plan(
            server.endpoint, server.manager_headers, plan_id, 1
        )
        assert (
            js_after_replay["recollection_progress"][0]["historical_qualified_count"]
            == 1
        )
        assert len(
            [
                record
                for record in js_after_replay["records"]
                if record.get("kind") == "recollection"
            ]
        ) == 1
        # ---- archive / trace 与同一计划 pin 对齐 ----
        res_archive = requests.get(
            f"{server.endpoint}/v1/collection-tasks/{task['collection_task_id']}"
            f"/closures/{closure['closure_id']}/export",
            headers=server.reader_headers,
            timeout=30,
        )
        assert res_archive.status_code == 200, res_archive.text
        js_archive = json.loads(res_archive.content)
        assert js_archive["kind"] == "closure"
        assert js_archive["collection_task_ref"] == closure["task_ref"]
        assert js_archive["closure_id"] == closure["closure_id"]
        assert js_archive["counts"]["qualified_count"] == 1
        assert (
            js_archive["episode_evidence_sha256"]
            == closure["episode_evidence_sha256"]
        )
        path_archive_input = tmp_path / "closure-export.json"
        path_archive_input.write_bytes(res_archive.content)
        path_archive_output = tmp_path / "closure-archive"
        args = SimpleNamespace(
            input=str(path_archive_input),
            output=str(path_archive_output),
            manifest=False,
            json=False,
        )
        assert collection_export.cmd_collection_export(args) == 0
        assert (
            path_archive_output / "evidence.json"
        ).read_bytes() == res_archive.content

        js_trace = _trace_ok(server, plan_id, 1)
        plan_node = _nodes(js_trace, "plan_revision")[0]
        assert plan_node["plan_id"] == plan_id
        assert plan_node["revision"] == 1
        assert plan_node["sha256"] == plan_ref["sha256"]
        task_node = _task_node(js_trace, closure["task_ref"])
        assert task_node["plan_ref"] == plan_ref
        closure_node = _nodes(js_trace, "collection_closure")[0]
        assert closure_node["closure_id"] == closure["closure_id"]
        assert closure_node["task_ref"] == js_archive["collection_task_ref"]
        assert (
            closure_node["episode_evidence_sha256"]
            == js_archive["episode_evidence_sha256"]
        )
        assert closure_node["source_plan_sha256"] == plan_ref["sha256"]
        assert closure_node["evidence_verified"] is True

        # ---- 下次交付：原冻结成员 + 本次精确派生包 -> 新快照 ----
        derived_ref = js_artifact["episodes"][0]["derived_ref"]
        assert derived_ref["package_id"] and derived_ref["episode_index"] == 0
        # 训练准入沿用现有训练交付入口；直接读取保障新集合格。
        assert _flow(server, derived_ref["package_id"])["training"]["eligible"] is True
        frozen_next, new_episode_id = _freeze_with_new_member(server, frozen, export, derived_ref)

        # 首次固定批次和同源 split 后，旧交付守卫已不代表当前状态；重新核对原证据。
        after_freeze = _plan(server.endpoint, server.manager_headers, plan_id, 1)[
            "recollection_progress"][0]
        assert after_freeze["historical_qualified_count"] == 1
        assert after_freeze["remaining_target"] is None
        rechecked = _run_cli_body(
            tmp_path, server, session_file,
            ["active-learning", "plan-record-create", "--plan-id", plan_id],
            {"kind": "recollection_recheck", "expected_revision": 1,
             "record_seq": n_record_seq, "reason": "复核新训练集划分下的复采入账"},
            "proposal-recheck",
        )
        assert rechecked["kind"] == "recollection_recheck"
        rechecked_progress = _plan(server.endpoint, server.manager_headers, plan_id, 1)[
            "recollection_progress"][0]
        assert rechecked_progress["current_valid_count"] == 1
        assert rechecked_progress["remaining_target"] == 0

        # 导出计划正文仍固定同一个 plan_ref，且提案绑定没有被反馈重写。
        res_final_export = _get(
            server.endpoint,
            server.manager_headers,
            f"plans/{plan_id}/export",
            revision=1,
        )
        assert res_final_export.status_code == 200, res_final_export.text
        final_plan = res_final_export.json()["plan"]
        assert final_plan["proposal_ref"] == plan_body["proposal_ref"]
        # 反馈入账/复核后重读：绑定仍保持历史 8 字段形状且未被重写。
        _assert_proposal_binding(
            final_plan["proposal_binding"], preview, group, n_target
        )
        assert final_plan["proposal_binding"] == export_plan["proposal_binding"]
        assert _plan_body_sha(final_plan) == plan_ref["sha256"]
        settled_retry = _confirm_settled(
            server, _loser_draft["plan_id"], loser_key, "并发确认同一固定提案范围"
        )
        assert settled_retry.status_code in (409, 422), settled_retry.text
        obsolete = _task_confirm_settled(server, lose_task, lose_task_key)
        assert obsolete.status_code == 409, obsolete.text
        assert obsolete.json()["error"]["code"] == "recollection_conflict"

        independent = _ct_post(server, "", unrelated, n_status=201)
        independent = _ct_action_settled(
            server, independent, "confirm", "proposal-independent-confirm"
        )
        assert _ct_action_settled(
            server, independent, "orders", "proposal-independent-orders",
            **_ASSIGNMENT
        )["status"] == "in_progress"

        # ---- 可复现 e2e 摘要：不含会话/令牌/密码 ----
        summary = {
            "schema_version": 1,
            "simulated_workflow_evidence": True,
            "provided_recording_sha256": raw_pin["sha256"] if raw_pin else None,
            "project_id": server.project,
            "snapshot": {
                "snapshot_id": frozen["snapshot_id"],
                "manifest_digest": frozen["manifest_digest"],
                "member_count": len(frozen["members"]),
            },
            "preview": {
                "decision": preview["decision"],
                "input_digest": preview["input_digest"],
                "proposal_digest": preview["proposal_digest"],
                "group_proposal_digest": group["proposal_digest"],
                "suggested_new_qualified_count": n_suggested,
            },
            "plan": {
                "plan_id": plan_id,
                "revision": 1,
                "plan_ref": plan_ref,
                "proposal_binding": plan_projection["proposal_binding"],
                "recollection_target": n_target,
            },
            "collection_task": {
                "collection_task_id": task["collection_task_id"],
                "task_ref": closure["task_ref"],
                "batch_id": batch_id,
                "source_plan_ref": plan_ref,
                "qualified_count": 1,
            },
            "closure": {
                "closure_id": closure["closure_id"],
                "task_ref": closure["task_ref"],
                "episode_evidence_sha256": closure["episode_evidence_sha256"],
                "qualified_count": closure["counts"]["qualified_count"],
            },
            "feedback": {
                "record_seq": n_record_seq,
                "artifact": artifact,
                "artifact_sha256": artifact["sha256"],
                "origin": origin,
                "historical_qualified_count": 1,
                "recollection_record_count": 1,
                "receipt": js_receipt,
            },
            "trace": {
                "plan_sha256": plan_node["sha256"],
                "closure_source_plan_sha256": closure_node["source_plan_sha256"],
                "closure_task_ref": closure_node["task_ref"],
                "episode_evidence_sha256": closure_node["episode_evidence_sha256"],
            },
            "next_snapshot": {
                "snapshot_id": frozen_next["snapshot_id"],
                "manifest_digest": frozen_next["manifest_digest"],
                "new_episode_id": new_episode_id,
                "new_split": "train",
                "new_episode_eligible": True,
            },
        }
        path_summary = tmp_path / "recollection-proposal-e2e-summary.json"
        path_summary.write_text(
            json.dumps(summary, sort_keys=True, indent=2, ensure_ascii=False),
            encoding="utf-8",
        )
        assert json.loads(path_summary.read_text("utf-8"))["plan"]["plan_ref"][
            "sha256"
        ] == plan_ref["sha256"]

    # ------------------------------------------------------------------
    # 同数据根重启：确认计划与入账回执必须跨进程持久
    # ------------------------------------------------------------------
    # 停机前固定证据：确认后的计划身份/绑定、采用配额、已入账数量与首条回执。
    confirmed_plan_ref = plan_ref
    confirmed_binding = plan_projection["proposal_binding"]
    assert confirmed_binding == export_plan["proposal_binding"], confirmed_binding
    first_receipt = js_receipt
    first_record_seq = int(first_receipt["record_seq"])
    first_credited = js_record["credit"]["credited"]
    assert len(first_credited) == 1, first_credited
    before_restart = _plan(server.endpoint, server.manager_headers, plan_id, 1)
    before_progress = before_restart["recollection_progress"][0]
    assert before_progress["historical_qualified_count"] == 1, before_progress
    assert before_progress["current_valid_count"] == 1, before_progress
    assert (
        len([
            record
            for record in before_restart["records"]
            if record.get("kind") == "recollection"
        ])
        == 1
    ), before_restart["records"]

    # 只停 fixture 启动的服务进程，保留同一临时数据根后重新打开。
    sp_server.terminate(server.proc)
    server.proc, server.endpoint = sp_server.launch_distributed_server(
        server.root,
        map_extra_env={"WEB_LOGIN_RATE_LIMIT_COUNT": "1000"},
        str_log_tag="sp-al-recollection-proposal-restart",
    )
    # 会话令牌不保证跨进程有效：重启后重新建立授权会话再读取。
    server.headers = _session(server.endpoint, _ADMIN, server.project)
    server.manager_headers = _session(server.endpoint, _MANAGER, server.project)
    server.reader_headers = _session(server.endpoint, _READER, server.project)
    server.reader = server.reader_headers
    server.other_headers = _session(server.endpoint, _ADMIN, server.other)

    # 计划身份、固定 plan_ref 与同一提案绑定逐字保持；采用配额不变。
    after_restart = _plan(server.endpoint, server.manager_headers, plan_id, 1)
    assert after_restart["plan_id"] == plan_id
    assert after_restart["status"] == "confirmed"
    assert int(after_restart["revision"]) == 1
    assert after_restart["plan_ref"] == confirmed_plan_ref, after_restart
    assert after_restart["proposal_ref"] == plan_body["proposal_ref"], after_restart
    _assert_proposal_binding(
        after_restart["proposal_binding"], preview, group, n_target
    )
    assert after_restart["proposal_binding"] == confirmed_binding, after_restart
    assert after_restart["groups"][0]["recollection_target"] == n_target, after_restart
    progress_after_restart = after_restart["recollection_progress"][0]
    assert progress_after_restart["historical_qualified_count"] == 1, (
        progress_after_restart)
    assert progress_after_restart["current_valid_count"] == 1, progress_after_restart
    assert progress_after_restart["remaining_target"] == 0, progress_after_restart

    # 已入账回执与 record_seq 跨重启仍可读回，且仍是同一批入账。
    receipt_after_restart = _receipt(
        server,
        task["collection_task_id"],
        closure["closure_id"],
        batch_id,
        headers=server.manager_headers,
    )
    assert receipt_after_restart.status_code == 200, receipt_after_restart.text
    js_receipt_after_restart = receipt_after_restart.json()
    assert js_receipt_after_restart == first_receipt, js_receipt_after_restart
    assert js_receipt_after_restart["plan_ref"] == confirmed_plan_ref
    assert int(js_receipt_after_restart["record_seq"]) == first_record_seq
    after_record = next(
        record
        for record in after_restart["records"]
        if int(record.get("seq", 0)) == first_record_seq
    )
    assert after_record["artifact"] == artifact, after_record
    assert after_record["counts_toward_target"] is True, after_record
    assert after_record["credit"]["credited"] == first_credited, after_record

    # 同一确认幂等键重放：仍是首次已确认决定，未因重启改写绑定。
    confirm_replay_after_restart = _post(
        server.endpoint,
        server.manager_headers,
        f"plans/{plan_id}/confirm",
        winner_key,
        {"expected_revision": 1, "reason": "并发确认同一固定提案范围"},
    )
    assert confirm_replay_after_restart.status_code == 200, (
        confirm_replay_after_restart.text)
    assert (
        confirm_replay_after_restart.json()["confirmation"]
        == winner["confirmation"]
    ), confirm_replay_after_restart.text
    assert (
        confirm_replay_after_restart.json()["proposal_binding"]
        == confirmed_binding
    ), confirm_replay_after_restart.text

    # 同一批反馈重试（同一 batch/artifact/意图）：返回同一 record_seq，不新增入账。
    feedback_retry_after_restart = _feedback(
        server,
        task["collection_task_id"],
        closure["closure_id"],
        "proposal-feedback-restart-replay",
        {
            "batch_id": batch_id,
            "artifact": artifact,
            "reason": "按不可变结项批次回填固定复采提案结果",
        },
        headers=server.manager_headers,
    )
    assert feedback_retry_after_restart.status_code in (200, 201), (
        feedback_retry_after_restart.text)
    assert (
        int(feedback_retry_after_restart.json()["record_seq"]) == first_record_seq
    ), feedback_retry_after_restart.text
    final_after_restart = _plan(server.endpoint, server.manager_headers, plan_id, 1)
    assert final_after_restart["recollection_progress"][0][
        "historical_qualified_count"] == 1
    assert (
        len([
            record
            for record in final_after_restart["records"]
            if record.get("kind") == "recollection"
        ])
        == 1
    ), final_after_restart["records"]
    assert final_after_restart["plan_ref"] == confirmed_plan_ref, final_after_restart
