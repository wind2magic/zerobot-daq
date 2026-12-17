"""真实后端回归：待标注（annotate_existing）固定提案承接。

复用 ``test_recollection_preview`` 的真实冻结快照/证据/策略与
``test_active_learning_workflow`` 的固定文件发布助手，构造一个真实
``annotate_existing`` 预览：

- 评估证据仍来自真实冻结训练快照与固定策略；
- 库存换成真实训练快照 train 成员作为已审核未使用候选（train 分裂不受
  val/test 保护），并把库存隔离声明的 ``dataset_ref`` 精确指向反馈
  ``data_ref.members_ref``，使正待标注额度能通过既有隔离覆盖检查；
- 所有 artifact、guard、隔离与使用记录都是真实发布/登记的文件，不伪造守卫。

覆盖：

1. 预览为 ``annotate_existing``，``weak=true``，待标注来源/候选非空；
2. ``plan-create`` 只提交 ``proposal_ref``；服务端绑定带
   ``recommendation_kind=annotation``、``suggested_annotation_count``、
   ``annotation_quota``、0 复采目标与既有摘要；
3. 超额/伪造待标注额度失败关闭，且不留下计划；
4. ``plan-confirm`` 通过既有选择/WriteBatch 精确预留冻结 episode；
   ``recollection_target=0``，不写复采承诺，预览不会变成
   ``active_recollection_pending``；
5. ``plan-cancel`` 不因缺少 CT 分配而被复采结算阻拦；
6. 同一固定预览在确认后再次承接因证据变化（预留改变选择）而失败；
7. 被预留在案的真实原始录制在整条流转前后保持同一 HDF5 SHA：库存、
   预览候选、训练准入与下一份冻结快照的 ``source_group_id`` 都等于该
   SHA，且同一来源只出现一次、只落入一个 split。

标注事件、质检决定、复核 ACCEPT 与操作员结果均为模拟测试事实；只有原始
HDF5 字节来自 ``SP_DATA_LOOP_HDF5`` 指定的真实录制。

不启动模型、不访问外部服务、不写提交。
"""

from __future__ import annotations

import copy
import datetime as dt
import hashlib
import json
import os
from pathlib import Path
from types import SimpleNamespace
from uuid import uuid4

import pytest

import sp_server
from sp_client.client import StorageClient
from test_active_learning_recollection_recheck import (
    _evidence_with_identity,
    _plan,
)
from test_active_learning_workflow import (
    _PASSWORD,
    _get,
    _post,
    _session,
)
from test_quality_workflow import _complete_qc, _flow, _request, _review, _source, _submit
from test_recollection_preview import (
    _DATA_PATH,
    _SCENE,
    _TASK,
    _frozen_snapshot,
    _positive_request,
    _preview,
    _publish,
    _sha,
)
from test_recollection_proposal_workflow import _freeze_with_new_member, _publish_recording
import test_recollection_preview as preview_module

sp_server.server_bin_or_skip()

_ADMIN = "al-annotation-admin"
_MANAGER = "al-annotation-manager"
_READER = "al-annotation-reader"


@pytest.fixture
def server(tmp_path_factory):
    path_root = tmp_path_factory.mktemp("al-annotation-proposal")
    project = sp_server.bootstrap_project("al-annotation-main", path_root)
    other = sp_server.bootstrap_project("al-annotation-other", path_root)
    sp_server.bootstrap_user(
        _ADMIN, _PASSWORD, [(project, True), (other, True)], path_root, b_admin=True
    )
    sp_server.bootstrap_user(_MANAGER, _PASSWORD, [(project, True)], path_root)
    sp_server.bootstrap_user(_READER, _PASSWORD, [(project, False)], path_root)
    token = sp_server.issue_token(project, path_root, b_write=True)
    proc, endpoint = sp_server.launch_distributed_server(
        path_root,
        map_extra_env={"WEB_LOGIN_RATE_LIMIT_COUNT": "1000"},
        str_log_tag="sp-al-annotation-proposal",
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


def _register(server, str_route, artifact):
    res = _post(
        server.endpoint,
        server.manager_headers,
        str_route,
        f"annotation-{uuid4().hex}",
        {"artifact": artifact, "review_reason": "待标注提案固定证据"},
    )
    assert res.status_code == 201, res.text
    return res.json()


def _group(js):
    return next(
        item
        for item in js["groups"]
        if item["task_id"] == _TASK and item["scene_id"] == _SCENE
    )


def _file_sha256(path):
    digest = hashlib.sha256()
    with Path(path).open("rb") as recording:
        for chunk in iter(lambda: recording.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def _parse_time(value):
    return dt.datetime.fromisoformat(value.replace("Z", "+00:00"))


def _capture_positive_fixture(client, path_root, server, export):
    """Run the real recollect fixture, capturing the feedback val-members pin."""
    captured = {}
    fn_publish = preview_module._publish
    fn_fixture = preview_module._fixture_evidence

    def fn_capture(client_, path_root_, docs, raw_path):
        full, refs = fn_publish(client_, path_root_, docs, raw_path)
        if "val-members.json" in docs:
            captured["members_ref"] = full["val-members.json"]
            captured["members_doc"] = copy.deepcopy(docs["val-members.json"])
        return full, refs

    def fn_capture_fixture(client_, path_root_):
        full = fn_fixture(client_, path_root_)
        captured["base"] = full
        return full

    preview_module._publish = fn_capture
    preview_module._fixture_evidence = fn_capture_fixture
    try:
        body, facts = _positive_request(client, path_root, server, export)
    finally:
        preview_module._publish = fn_publish
        preview_module._fixture_evidence = fn_fixture
    assert captured.get("members_ref"), "positive fixture did not publish val members"
    assert captured.get("base"), "positive fixture did not publish base evidence"
    return body, facts, captured


def _annotation_inventory(client, path_root, server, captured, raw_pin):
    """Real inventory with one fresh approved candidate and exact val isolation pin."""
    model = _fixture_model()
    base = captured["base"]
    # 新发布一份真实转换包但不提交标注/质检/复核：其质量流转尚未存在，
    # 库存投影因此把它归为 awaiting_annotation 的待标注候选（不是可复用已审核项）。
    # 批次/身份/时间/操作员结果均为模拟标注事实；原始 HDF5 仍由 raw_pin 固定。
    str_batch = f"simulated-annotation-batch-{uuid4().hex[:12]}"
    str_package, n_version = _source(
        server, b_al_episode_map=True, opt_raw_pin=raw_pin)
    derived_info = client.get_version(str_package, n_version)
    raw_src = derived_info.opt_source
    assert isinstance(raw_src, dict), derived_info
    raw_info = client.get_version(
        raw_src["package_id"], int(raw_src["version"])
    )
    raw_entries = [item for item in raw_info.entries() if item["role"] == "raw"]
    assert len(raw_entries) == 1, raw_entries
    raw_entry = raw_entries[0]
    data_entry = next(
        item for item in derived_info.entries() if item["path"] == _DATA_PATH
    )
    # 同一真实录制只走一条来源链：派生包精确回指给定原始包，原始清单只有
    # 一个 raw 条目，且其 SHA 就是调用方固定下来的真实 HDF5 摘要。
    assert raw_src["package_id"] == raw_pin["package_id"], raw_src
    assert int(raw_src["version"]) == int(raw_pin["version"]), raw_src
    assert raw_entry["sha256"] == raw_pin["sha256"], (raw_entry, raw_pin)
    assert raw_entry["path"] == raw_pin["path"], (raw_entry, raw_pin)
    str_source = raw_entry["sha256"]
    assert str_source == raw_pin["sha256"]
    str_started = "2026-11-24T09:00:00Z"
    str_episode = "simulated-annotation-existing-episode"
    js_control = {"mode": "teleop_only", "coverage": "complete"}
    control_sha = _sha(json.dumps(js_control, ensure_ascii=False).encode())
    js_provenance = {
        "schema_version": 1,
        "episode_id": str_episode,
        "task_id": _TASK,
        "scene_id": _SCENE,
        "collection_batch_id": str_batch,
        "source_group_id": str_source,
        "started_at": str_started,
        "recording_status": "saved",
        "outcome": "success",
        "outcome_source": "operator",
        "marked_by": "annotation-operator",
        "marked_at": str_started,
        "control": {
            "mode": "teleop_only",
            "coverage": "complete",
            "autonomous_intervals": 0,
            "takeover_count": 0,
            "evidence_ref": {"path": "control.json", "sha256": control_sha},
        },
    }
    provenance_ref = _publish(
        client,
        path_root / "annotation-provenance",
        {"control.json": js_control, "provenance.json": js_provenance},
        "provenance.json",
    )[0]["provenance.json"]
    isolation_ref = _publish(
        client,
        path_root / "annotation-isolation",
        {
            "isolation.json": {
                "schema_version": 1,
                "scope": {
                    "kind": "external_evaluation_scope_v1",
                    "datasets": [
                        {
                            "dataset_id": "annotation-val",
                            "dataset_ref": captured["members_ref"],
                            "signed_off_by": "annotation-data-owner",
                            "signed_off_at": "2026-11-25T00:00:00Z",
                            "unresolved_source_aliases": [],
                            "protected_episodes": captured["members_doc"][
                                "protected_episodes"
                            ],
                        }
                    ],
                },
            }
        },
        "isolation.json",
    )[0]["isolation.json"]
    inventory_ref = _publish(
        client,
        path_root / "annotation-inventory",
        {
            "inventory.json": {
                "schema_version": 1,
                "inventory_id": "inventory-annotation-candidates",
                "observed_at": "2026-11-25T12:00:00Z",
                "scope": {
                    "kind": "explicit_episode_scope_v1",
                    "description": "真实已复核 episode 作为待标注候选",
                    "collection_batches": [str_batch],
                    "source_groups": [str_source],
                    "episode_count": 1,
                    "unresolved_source_aliases": [],
                },
                "reference_model_ref": model,
                "context_mapping_ref": base["source/context.json"],
                "episodes": [
                    {
                        "episode_id": str_episode,
                        "task_id": _TASK,
                        "scene_id": _SCENE,
                        "collection_batch_id": str_batch,
                        "source_group_id": str_source,
                        "started_at": str_started,
                        "original": {
                            "package_id": raw_src["package_id"],
                            "version": raw_src["version"],
                            "manifest_digest": raw_info.opt_manifest_digest,
                            "path": raw_entry["path"],
                            "sha256": raw_entry["sha256"],
                        },
                        "derived": {
                            "package_id": str_package,
                            "version": n_version,
                            "manifest_digest": derived_info.opt_manifest_digest,
                            "episode_index": 0,
                            "data_entry_ref": {
                                "path": _DATA_PATH,
                                "sha256": data_entry["sha256"],
                            },
                        },
                        "provenance_ref": provenance_ref,
                    }
                ],
                "actual_use_ref": base["usage/index.json"],
                "isolation_ref": isolation_ref,
            }
        },
        "inventory.json",
    )[0]["inventory.json"]
    return SimpleNamespace(
        inventory=_register(server, "inventories", inventory_ref),
        package_id=str_package,
        version=n_version,
        derived_info=derived_info,
        raw_info=raw_info,
        raw_entry=raw_entry,
        source_group_id=str_source,
        episode_id=str_episode,
        collection_batch_id=str_batch,
        started_at=str_started,
    )


def _fixture_model():
    from test_active_learning_feedback_inspect import _base_feedback

    return _base_feedback("valid-1", "validation")["model_ref"]


def _annotation_body(preview_request, group, n_quota):
    return {
        "expected_revision": 0,
        "inventory_id": preview_request["inventory_id"],
        "feedback_refs": [preview_request["feedback_ref"]],
        "groups": [
            {
                "task_id": _TASK,
                "scene_id": _SCENE,
                "assessment": {
                    "kind": "weak",
                    "reason": "固定预览建议优先标注现有库存",
                },
                "priority_order": 1,
                "annotation_quota": n_quota,
                "recollection_target": 0,
            }
        ],
        "proposal_ref": {
            "preview": preview_request,
            "proposal_digest": group["proposal_digest"],
        },
    }


def _confirm(server, str_plan_id, str_key, str_reason):
    return _post(
        server.endpoint,
        server.manager_headers,
        f"plans/{str_plan_id}/confirm",
        str_key,
        {"expected_revision": 1, "reason": str_reason},
    )


def test_annotation_proposal_reserves_candidates_without_recollection(server, tmp_path):
    with StorageClient(
        server.endpoint,
        server.token,
        str_project=server.project,
        path_state_dir=tmp_path / "uploads",
    ) as client:
        _frozen, export = _frozen_snapshot(server)
        body, _positive_facts, captured = _capture_positive_fixture(
            client, tmp_path / "positive", server, export
        )
        raw_pin = _publish_recording(client)
        assert raw_pin is not None, "the full annotation flow test requires SP_DATA_LOOP_HDF5"
        # 真实 HDF5 的摘要由磁盘字节独立重算；后续所有来源分组都必须复用它。
        assert raw_pin["sha256"] == _file_sha256(os.environ["SP_DATA_LOOP_HDF5"])
        candidate = _annotation_inventory(
            client, tmp_path / "annotation", server, captured, raw_pin
        )
        body = {**body, "inventory_id": candidate.inventory["inventory_id"]}

        res_preview = _preview(server, server.manager_headers, body)
        assert res_preview.status_code == 200, res_preview.text
        preview = res_preview.json()
        assert preview["evidence_status"]["complete"] is True, preview
        group = _group(preview)
        assert group["decision"] == "annotate_existing", group
        assert group["weak"] is True, group
        assert group["can_generate_request"] is False, group
        assert group["acquisition_spec"] is None, group
        n_pending = group["counts"]["pending_annotation_sources"]
        assert n_pending == 1, group["counts"]
        candidates = group["inventory"]["pending_annotation_candidates"]
        assert len(candidates) == n_pending, group["inventory"]
        candidate_view = candidates[0]
        assert candidate_view["episode_id"] == candidate.episode_id, candidate_view
        assert (
            candidate_view["collection_batch_id"] == candidate.collection_batch_id
        ), candidate_view
        # 唯一来源：预览候选的 source_group_id 就是真实 HDF5 摘要本身。
        assert candidate.source_group_id == raw_pin["sha256"]
        assert candidate_view["source_group_id"] == raw_pin["sha256"], candidate_view
        assert {item["source_group_id"] for item in candidates} == {raw_pin["sha256"]}

        n_plans_before = len(_get(server.endpoint, server.manager_headers, "plans").json()["items"])

        # 伪造超额：待标注额度不能超过固定候选数量，且失败不留下计划。
        over = _annotation_body(body, group, n_pending + 1)
        res_over = _post(
            server.endpoint, server.manager_headers, "plans", "annotation-over-quota", over
        )
        assert res_over.status_code in (400, 409, 422), res_over.text
        assert res_over.json()["error"]["code"], res_over.text
        assert (
            len(_get(server.endpoint, server.manager_headers, "plans").json()["items"])
            == n_plans_before
        )

        # 正例：只提交 proposal_ref，服务端派生 annotation 绑定。
        plan_body = _annotation_body(body, group, n_pending)
        res_draft = _post(
            server.endpoint, server.manager_headers, "plans", "annotation-plan", plan_body
        )
        assert res_draft.status_code == 201, res_draft.text
        draft = res_draft.json()
        assert draft["status"] == "draft", draft
        assert draft["proposal_ref"] == plan_body["proposal_ref"], draft
        binding = draft["proposal_binding"]
        assert set(binding) == {
            "task_id", "scene_id", "recommendation_kind", "proposal_digest",
            "input_digest", "observed_state_digest", "suggested_new_qualified_count",
            "suggested_annotation_count", "annotation_quota", "instruction",
            "recollection_target",
        }, binding
        assert binding["recommendation_kind"] == "annotation", binding
        assert binding["suggested_annotation_count"] == n_pending, binding
        assert binding["annotation_quota"] == n_pending, binding
        assert binding["recollection_target"] == 0, binding
        assert binding["input_digest"] == preview["input_digest"], binding
        assert binding["observed_state_digest"] == preview["observed_state_digest"], binding
        assert binding["proposal_digest"] == group["proposal_digest"], binding
        assert binding["instruction"] == "", binding
        draft_group = draft["groups"][0]
        assert draft_group["annotation_quota"] == n_pending, draft_group
        assert draft_group["recollection_target"] == 0, draft_group
        assert draft_group["selected_count"] == n_pending, draft_group
        assert draft_group["annotation_shortfall"] == 0, draft_group
        selected = draft_group["selected"]
        assert len(selected) == n_pending, draft_group
        episode_ids = [item["episode_id"] for item in selected]
        assert episode_ids == [candidate.episode_id], draft_group
        assert [item["source_group_id"] for item in selected] == [
            raw_pin["sha256"]
        ], draft_group

        res_confirm = _confirm(
            server, draft["plan_id"], "annotation-confirm", "确认待标注库存承接"
        )
        assert res_confirm.status_code == 200, res_confirm.text
        confirmed = res_confirm.json()
        assert confirmed["status"] == "confirmed", confirmed
        assert confirmed["proposal_binding"] == binding, confirmed
        assert confirmed["reservations"]["episode_ids"] == episode_ids, confirmed
        assert confirmed["groups"][0]["recollection_target"] == 0, confirmed
        # 待标注候选是确认前已存在的库存，不是确认后新采集的复采交付。
        assert _parse_time(candidate.started_at) < _parse_time(
            confirmed["confirmation"]["at"]
        )

        projection = _plan(server.endpoint, server.manager_headers, draft["plan_id"], 1)
        assert projection["status"] == "confirmed", projection
        assert projection["proposal_binding"] == binding, projection
        assert projection["groups"][0]["annotation_quota"] == n_pending, projection
        assert projection["groups"][0]["recollection_target"] == 0, projection
        assert projection["recollection_progress"][0]["recollection_target"] == 0, projection

        # 没有复采承诺：确认后再次预览不应成为 active_recollection_pending。
        res_after = _preview(server, server.manager_headers, body)
        assert res_after.status_code == 200, res_after.text
        after_group = _group(res_after.json())
        assert after_group["decision"] != "active_recollection_pending", after_group

        # Continue the reserved candidate through the existing formal annotation/QC/review
        # path. The original real HDF5 bytes are used; the annotation events, QC decision,
        # review ACCEPT and operator result below are simulated test facts. The source-group
        # SHA still identifies exactly one raw recording throughout.
        _submit(server, candidate.package_id)
        _complete_qc(server, candidate.package_id)
        assert _review(server, candidate.package_id, "ACCEPT")["state"] == "APPROVED"
        _evidence_with_identity(
            server,
            candidate.package_id,
            candidate.collection_batch_id,
            str_instruction="抓住杯子",
        )
        flow = _flow(server, candidate.package_id)
        assert flow["training"]["eligible"] is True, flow
        assert (
            flow["training_evidence"]["collection_batch_id"]
            == candidate.collection_batch_id
        ), flow
        derived_version = int(flow["annotation_version"])
        derived = client.get_version(candidate.package_id, derived_version)
        assert derived.str_state == "PUBLISHED"
        frozen_next, new_episode_id = _freeze_with_new_member(
            server, _frozen, export,
            {"package_id": candidate.package_id, "episode_index": 0},
        )
        assert new_episode_id == f"{candidate.package_id}/0"

        # 下一份冻结快照只新增这一个 episode，且来源分组仍是同一个真实 HDF5 SHA。
        next_export = _request(
            server,
            "GET",
            f"/v1/training/snapshots/{frozen_next['snapshot_id']}/export",
        ).json()
        next_snapshot = json.loads(next_export["files"]["snapshot.json"])
        next_splits = json.loads(next_export["files"]["splits.json"])
        next_episodes = {item["episode_id"]: item for item in next_snapshot["episodes"]}
        original_episodes = {
            item["episode_id"]
            for item in json.loads(export["files"]["snapshot.json"])["episodes"]
        }
        new_episode = next_episodes[new_episode_id]
        assert new_episode["source_group_id"] == raw_pin["sha256"], new_episode
        assert (
            new_episode["collection_batch_id"] == candidate.collection_batch_id
        ), new_episode
        assert new_episode_id not in original_episodes
        assert len(next_episodes) == len(original_episodes) + 1, next_snapshot
        # 同一来源只出现一次，且只落入 train。
        assert [
            str_id
            for str_id, item in next_episodes.items()
            if item["source_group_id"] == raw_pin["sha256"]
        ] == [new_episode_id]
        assert new_episode_id in next_splits["train"], next_splits
        assert new_episode_id not in next_splits["val"], next_splits
        assert new_episode_id not in next_splits["test"], next_splits

        # 同一旧固定预览现在已陈旧（预留改变了冻结选择），不得再次承接。
        stale = _annotation_body(body, group, n_pending)
        res_stale = _post(
            server.endpoint, server.manager_headers, "plans", "annotation-stale", stale
        )
        assert res_stale.status_code in (400, 409, 422), res_stale.text
        assert res_stale.json()["error"]["code"], res_stale.text

        # 标注计划取消：无 CT 分配，cv42 对账不得形成复采结算屏障。
        res_cancel = _post(
            server.endpoint,
            server.manager_headers,
            f"plans/{draft['plan_id']}/cancel",
            "annotation-cancel",
            {"expected_revision": 1, "reason": "取消待标注计划"},
        )
        assert res_cancel.status_code == 200, res_cancel.text
        assert res_cancel.json()["status"] == "cancelled", res_cancel.text
        assert frozen_next["state"] == "FROZEN"

        # 真实 HDF5 来源在整条流转后保持同一 SHA，且仍只有一个 raw 条目。
        raw_after = client.get_version(
            raw_pin["package_id"], int(raw_pin["version"])
        )
        raw_after_entries = [
            item for item in raw_after.entries() if item["role"] == "raw"
        ]
        assert len(raw_after_entries) == 1, raw_after_entries
        assert raw_after_entries[0]["sha256"] == raw_pin["sha256"], raw_after_entries
        assert raw_after_entries[0]["path"] == raw_pin["path"], raw_after_entries
        assert raw_pin["sha256"] == _file_sha256(os.environ["SP_DATA_LOOP_HDF5"])
