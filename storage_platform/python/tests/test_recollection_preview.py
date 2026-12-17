"""真实后端/CLI 回归：v1 只读复采预览。

覆盖 ``POST /v1/active-learning/recollection-preview`` 与
``sp active-learning recollection-preview``：

- 权限：``data.manage + training.deliver`` 的项目会话可用；只有 ``data.read``
  的会话被拒绝，且预览不创建计划、不占用复采额度。
- fail-closed：登记了真实反馈和库存，但缺少正例所需的训练包索引时，返回
  ``request_evidence``，不产生任何可执行的 ``recollect_demo`` 建议。
- 正例：使用真实冻结训练快照的导出（而非复制文件）、真实评估案例、真实
  ``data_usage``（含正 ``ACTION_TARGET``）与固定策略，生成可执行复采建议。
  该用例依赖证据/规则实现提供的固定字段；断言集中在稳定契约上。

需要已编译的 storage-server；缺失时按 ``sp_server.server_bin_or_skip`` 跳过。
"""

from __future__ import annotations

import hashlib
import json
import os
import subprocess
import sys
import types
import uuid

import pytest
import requests

import sp_server
from sp_client.client import StorageClient
from test_active_learning_feedback_inspect import _base_feedback
from test_active_learning_workflow import (
    _PASSWORD,
    _fixture_evidence,
    _fixed_bundle,
    _get,
    _post,
    _session,
)
from test_quality_workflow import (
    _action,
    _complete_qc,
    _flow,
    _request,
    _review,
    _source,
    _submit,
)

sp_server.server_bin_or_skip()

_TASK = "pick_cup"
_SCENE = "table_01"
_PREVIEW = "/v1/active-learning/recollection-preview"
_AGGREGATION = "any_fail_all_pass_v1"
_DATA_PATH = "ds/data/chunk-000/file-000.parquet"


@pytest.fixture
def server(tmp_path_factory):
    path_root = tmp_path_factory.mktemp("al-recollection-preview")
    project = sp_server.bootstrap_project("al-preview-main", path_root)
    other = sp_server.bootstrap_project("al-preview-other", path_root)
    admin = sp_server.bootstrap_user(
        "al-preview-admin", _PASSWORD, [(project, True)], path_root, b_admin=True
    )
    manager = sp_server.bootstrap_user(
        "al-preview-manager", _PASSWORD, [(project, True)], path_root
    )
    sp_server.bootstrap_user(
        "al-preview-reader", _PASSWORD, [(project, False)], path_root
    )
    sp_server.bootstrap_user(
        "al-preview-other-manager", _PASSWORD, [(other, True)], path_root
    )
    token = sp_server.issue_token(project, path_root, b_write=True)
    proc, endpoint = sp_server.launch_distributed_server(
        path_root,
        map_extra_env={"WEB_LOGIN_RATE_LIMIT_COUNT": "1000"},
        str_log_tag="sp-al-recollection-preview",
    )
    obj = types.SimpleNamespace(
        root=path_root,
        endpoint=endpoint,
        project=project,
        other=other,
        admin=admin,
        manager=manager,
        proc=proc,
        token=token,
    )
    obj.headers = _session(endpoint, "al-preview-admin", project)
    obj.manager_headers = _session(endpoint, "al-preview-manager", project)
    obj.reader_headers = _session(endpoint, "al-preview-reader", project)
    obj.other_headers = _session(endpoint, "al-preview-other-manager", other)
    # 正例需要通过真实质量流转生成冻结快照。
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


# ---------------------------------------------------------------------------
# 固定证据发布与请求辅助
# ---------------------------------------------------------------------------


def _sha(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def _preview(server, headers, body):
    return requests.post(f"{server.endpoint}{_PREVIEW}", headers=headers,
                         json=body, timeout=60)


def _publish(client, path_root, docs, raw_path):
    full, refs = _fixed_bundle(client, path_root, docs, raw_path)
    return full, refs


def _register(server, str_route, artifact):
    res = _post(server.endpoint, server.manager_headers, str_route,
                f"preview-{uuid.uuid4().hex}", {
                    "artifact": artifact,
                    "review_reason": "复采预览回归固定证据",
                })
    assert res.status_code == 201, res.text
    return res.json()


def _group(js, str_task=_TASK, str_scene=_SCENE):
    return next(
        item for item in js["groups"]
        if item["task_id"] == str_task and item["scene_id"] == str_scene
    )


def _assert_hex64(value):
    assert isinstance(value, str) and len(value) == 64, value
    int(value, 16)


def _policy_group(protocol_ref, n_target=2):
    return {
        "task_id": _TASK,
        "scene_id": _SCENE,
        "evaluation_config_ref": protocol_ref,
        "min_valid_sources": 1,
        "min_valid_batches": 1,
        "min_conclusion_coverage_bps": 10000,
        "weak_failure_rate_bps": 10000,
        "training_coverage_target": n_target,
        "max_new_qualified": 1,
        "instruction": "补充同场景末端对准的完整成功纯遥操作示范",
    }


def _policy_doc(protocol_ref, n_target=2):
    return {"schema_version": 1, "groups": [_policy_group(protocol_ref, n_target)]}


def _run_cli(tmp_path, server, v_argv, session_file):
    env = dict(
        os.environ,
        PYTHONPATH=str(sp_server.k_python_root)
        + os.pathsep
        + os.environ.get("PYTHONPATH", ""),
        SP_CLIENT_STATE_DIR=str(tmp_path / "sp-client-state"),
        NO_PROXY="*",
        no_proxy="*",
    )
    return subprocess.run(
        [sys.executable, "-m", "sp_cli", "--session-file", str(session_file), *v_argv],
        env=env,
        capture_output=True,
        text=True,
        timeout=120,
    )


def _cli_login(tmp_path, server, session_file):
    path_password = tmp_path / "manager-password"
    path_password.write_text(_PASSWORD, encoding="utf-8")
    os.chmod(path_password, 0o600)
    res = _run_cli(
        tmp_path,
        server,
        ["--endpoint", server.endpoint, "auth", "login",
         "--username", "al-preview-manager",
         "--password-file", str(path_password), "--json"],
        session_file,
    )
    assert res.returncode == 0, (res.returncode, res.stdout, res.stderr)
    res = _run_cli(tmp_path, server,
                   ["auth", "project", "--id", server.project, "--json"],
                   session_file)
    assert res.returncode == 0, (res.returncode, res.stdout, res.stderr)


# ---------------------------------------------------------------------------
# 反例：缺失正训练包时不得产生可执行复采请求
# ---------------------------------------------------------------------------


def _fail_closed_request(client, tmp_path, server):
    """登记真实反馈/库存，但输入索引没有训练段和案例。"""
    base = _fixture_evidence(client, tmp_path / "fail-closed-base")
    model = _base_feedback("valid-1", "validation")["model_ref"]

    protocol_ref = _publish(
        client,
        tmp_path / "fail-closed-protocol",
        {"evaluation-config.json": {
            "schema_version": 1,
            "split": "val",
            "case_aggregation": _AGGREGATION,
        }},
        "evaluation-config.json",
    )[0]["evaluation-config.json"]
    cases_ref = _publish(
        client,
        tmp_path / "fail-closed-cases",
        {"evaluation-cases.json": {
            "schema_version": 1,
            "evaluation_id": "eval-dr02-20261015-001",
            "checkpoint_ref": model,
            "members_ref": base["isolation/val-members.json"],
            "evaluation_config_ref": protocol_ref,
            "cases": [],
        }},
        "evaluation-cases.json",
    )[0]["evaluation-cases.json"]
    classification_ref = _publish(
        client,
        tmp_path / "fail-closed-classification",
        {"classification.json": {"schema_version": 1, "failure_codes": []}},
        "classification.json",
    )[0]["classification.json"]
    input_ref = _publish(
        client,
        tmp_path / "fail-closed-input",
        {"recollection-input.json": {
            "schema_version": 1,
            "checkpoint_ref": model,
            "evaluation_id": "eval-dr02-20261015-001",
            "evaluation_feedback_ref": base["evaluation-feedback.json"],
            "evaluation_cases_ref": cases_ref,
            "classification_ref": classification_ref,
            "training_segments": [],
            "declared_gaps": [{"reason": "missing_positive_training_pack"}],
        }},
        "recollection-input.json",
    )[0]["recollection-input.json"]
    policy_ref = _publish(
        client,
        tmp_path / "fail-closed-policy",
        {"policy.json": _policy_doc(protocol_ref)},
        "policy.json",
    )[0]["policy.json"]

    feedback = _register(server, "feedback", base["evaluation-feedback.json"])
    inventory = _register(server, "inventories", base["inventory.json"])
    assert feedback["plannable"] is True, feedback
    assert inventory["selection_input"]["inventory_complete"] is True, inventory

    body = {
        "feedback_ref": {
            "feedback_id": feedback["feedback_id"],
            "revision": feedback["revision"],
        },
        "input_artifact": input_ref,
        "inventory_id": inventory["inventory_id"],
        "policy_ref": policy_ref,
    }
    return body, policy_ref


def test_preview_requires_manage_and_is_fail_closed(server, tmp_path):
    with StorageClient(
        server.endpoint,
        server.token,
        str_project=server.project,
        path_state_dir=tmp_path / "upload",
    ) as client:
        body, _ = _fail_closed_request(client, tmp_path, server)

    before = _get(server.endpoint, server.headers, "plans").json()["items"]

    # 只读会话即使能读报告，也不能进入预览（路由要求 data.manage）。
    reader = _preview(server, server.reader_headers, body)
    assert reader.status_code == 403, reader.text
    assert reader.json()["error"]["code"] == "forbidden"

    # 跨项目会话沿用不披露的 404。
    cross = _preview(server, server.other_headers, body)
    assert cross.status_code in (403, 404), cross.text

    result = _preview(server, server.manager_headers, body)
    assert result.status_code == 200, result.text
    js = result.json()
    assert "no-store" in result.headers.get("Cache-Control", "")
    assert js["decision"] != "recollect_demo", js
    group = _group(js)
    assert group["decision"] == "request_evidence", group
    assert group["acquisition_spec"] is None
    assert group["can_generate_request"] is False
    assert js["evidence_status"]["complete"] is False
    assert js["evidence_status"]["reasons"], js["evidence_status"]
    _assert_hex64(js["input_digest"])
    _assert_hex64(js["proposal_digest"])
    assert "recollect_demo" not in json.dumps(js, ensure_ascii=False)

    after = _get(server.endpoint, server.headers, "plans").json()["items"]
    assert after == before


def test_preview_cli_matches_http_read_only(server, tmp_path):
    with StorageClient(
        server.endpoint,
        server.token,
        str_project=server.project,
        path_state_dir=tmp_path / "upload-cli",
    ) as client:
        body, _ = _fail_closed_request(client, tmp_path, server)

    js_http = _preview(server, server.manager_headers, body)
    assert js_http.status_code == 200, js_http.text

    session_file = tmp_path / "preview-session.json"
    _cli_login(tmp_path, server, session_file)
    path_body = tmp_path / "preview-body.json"
    path_body.write_text(json.dumps(body, ensure_ascii=False), encoding="utf-8")
    os.chmod(path_body, 0o600)
    res = _run_cli(
        tmp_path,
        server,
        ["active-learning", "recollection-preview", "--body-file", str(path_body)],
        session_file,
    )
    assert res.returncode == 0, (res.returncode, res.stdout, res.stderr)
    js_cli = json.loads(res.stdout)
    assert js_cli["input_digest"] == js_http.json()["input_digest"]
    assert js_cli["proposal_digest"] == js_http.json()["proposal_digest"]
    assert js_cli["decision"] == "request_evidence"
    assert _group(js_cli)["acquisition_spec"] is None
    assert _group(js_cli)["can_generate_request"] is False


# ---------------------------------------------------------------------------
# 正例：真实冻结快照导出 + 真实使用/案例 + 策略
# ---------------------------------------------------------------------------


def _evidence_identity(server, package, batch):
    js_flow = _flow(server, package)
    return _action(server, package, "evidence-confirm", {"evidence": {
        "outcome": "success",
        "control_mode": "teleop_only",
        "control_evidence": [{
            "package_id": package,
            "version": js_flow["annotation_version"],
            "path": "control.json",
            "coverage": "whole_episode",
        }],
        "instruction": "抓住杯子",
        "instruction_english": "Grasp the cup",
        "instruction_source": "operator-confirmed",
        "english_verified": True,
        "collection_batch_id": batch,
        "robot_id": "robot-one",
        "task_id": _TASK,
        "scene_id": _SCENE,
    }})


def _freeze(server, members):
    js_draft = _request(
        server,
        "POST",
        "/v1/training/snapshots",
        {"name": "recollection preview positive", "members": members},
    ).json()
    js_frozen = _request(
        server,
        "POST",
        f"/v1/training/snapshots/{js_draft['snapshot_id']}/freeze",
        {"expected_revision": js_draft["revision"]},
    ).json()
    assert js_frozen["state"] == "FROZEN", js_frozen
    return js_frozen


def _frozen_snapshot(server):
    members = []
    for index in range(3):
        package, _ = _source(server, b_al_episode_map=True)
        _submit(server, package)
        _complete_qc(server, package)
        assert _review(server, package, "ACCEPT")["state"] == "APPROVED"
        _evidence_identity(server, package, f"preview-batch-{index}")
        assert _flow(server, package)["training"]["eligible"] is True
        members.append({"package_id": package, "episode_index": 0})
    frozen = _freeze(server, members)
    export = _request(
        server, "GET", f"/v1/training/snapshots/{frozen['snapshot_id']}/export"
    ).json()
    assert export["snapshot_id"] == frozen["snapshot_id"]
    assert set(export["files"]) >= {"snapshot.json", "splits.json"}
    return frozen, export


def _snapshot_facts(export):
    by_snapshot = export["files"]["snapshot.json"].encode()
    by_splits = export["files"]["splits.json"].encode()
    snapshot = json.loads(by_snapshot)
    splits = json.loads(by_splits)
    episodes = {item["episode_id"]: item for item in snapshot["episodes"]}
    val_ids = list(splits["val"])
    train_ids = list(splits["train"])
    assert val_ids and train_ids
    members = [{
        "episode_id": str_id,
        "collection_batch_id": episodes[str_id]["collection_batch_id"],
        "source_group_id": episodes[str_id]["source_group_id"],
    } for str_id in val_ids]
    return {
        "snapshot_id": export["snapshot_id"],
        "snapshot_sha256": _sha(by_snapshot),
        "splits_sha256": _sha(by_splits),
        "snapshot": snapshot,
        "episodes": episodes,
        "val_ids": val_ids,
        "train_ids": train_ids,
        "members": members,
    }


def _positive_request(client, tmp_path, server, export):
    facts = _snapshot_facts(export)
    model = _base_feedback("valid-1", "validation")["model_ref"]
    base = _fixture_evidence(client, tmp_path / "positive-base")

    # 所有 val 来源均按 any_fail_all_pass_v1 聚合为失败；协议必须用同一
    # 分子/分母区间对账，否则证据层会写 evaluation_ratio_mismatch。
    n_val = len(facts["val_ids"])
    protocol_ref = _publish(
        client,
        tmp_path / "positive-protocol",
        {"evaluation-config.json": {
            "schema_version": 1,
            "split": "val",
            "case_aggregation": _AGGREGATION,
            "counting_unit": "episode_equal_mean",
            "matching_ratio": {
                "name": "failure_rate",
                "numerator": n_val,
                "denominator": n_val,
            },
        }},
        "evaluation-config.json",
    )[0]["evaluation-config.json"]
    members_ref = _publish(
        client,
        tmp_path / "positive-members",
        {"val-members.json": {
            "schema_version": 1,
            "protected_episodes": facts["members"],
        }},
        "val-members.json",
    )[0]["val-members.json"]
    source_report_ref = base["source/by-group.json"]
    classification_ref = _publish(
        client,
        tmp_path / "positive-classification",
        {"classification.json": {
            "schema_version": 1,
            "failure_codes": ["alignment"],
        }},
        "classification.json",
    )[0]["classification.json"]

    # 真实逐案例证据（字节会被读取校验）；案例本身绑定真实 val 成员。
    # 逐案例证据先单独发布，案例文档再用相对引用记录其 path/sha256。
    evidence_docs = {}
    evidence_paths = []
    for str_id in facts["val_ids"]:
        episode = facts["episodes"][str_id]
        path = f"case-evidence/{str_id}.json"
        evidence_paths.append(path)
        binding = {
            "case_id": f"case-{str_id}",
            "episode_id": str_id,
            "source_group_id": episode["source_group_id"],
            "collection_batch_id": episode["collection_batch_id"],
            "result": "fail",
        }
        evidence_docs[path] = {**binding, "binding_digest": _sha(
            json.dumps(binding, sort_keys=True).encode())}
    case_evidence_full, _ = _publish(
        client, tmp_path / "positive-case-evidence", evidence_docs, evidence_paths[0]
    )
    cases_doc = {
        "schema_version": 1,
        "evaluation_id": "eval-recollection-preview-positive",
        "checkpoint_ref": model,
        "members_ref": members_ref,
        "evaluation_config_ref": protocol_ref,
        "cases": [{
            "case_id": f"case-{str_id}",
            "episode_id": str_id,
            "collection_batch_id": facts["episodes"][str_id]["collection_batch_id"],
            "source_group_id": facts["episodes"][str_id]["source_group_id"],
            "task_id": _TASK,
            "scene_id": _SCENE,
            "result": "fail",
            "failure_codes": ["alignment"],
            "metrics": [{"name": "normalized_action_mae", "value": 0.31}],
            "locator": {"kind": "window", "value": "0:50"},
            "evidence_refs": [
                case_evidence_full[f"case-evidence/{str_id}.json"]
            ],
        } for str_id in facts["val_ids"]],
    }
    cases_ref = _publish(
        client,
        tmp_path / "positive-cases",
        {"evaluation-cases.json": cases_doc},
        "evaluation-cases.json",
    )[0]["evaluation-cases.json"]

    run_ref = _publish(
        client,
        tmp_path / "positive-run",
        {"training-run.json": {
            "schema_version": 1,
            "run_id": model["run_id"],
            "attempt_id": model["attempt_id"],
            "status": "completed",
            "step": model["step"],
            "step_start_exclusive": 0,
            "end_step": model["step"],
            "snapshot_id": facts["snapshot_id"],
            "snapshot_sha256": facts["snapshot_sha256"],
            "splits_sha256": facts["splits_sha256"],
            "resume_from": None,
        }},
        "training-run.json",
    )[0]["training-run.json"]
    usage_ref = _publish(
        client,
        tmp_path / "positive-usage",
        {"data-usage.json": {
            "schema_version": 1,
            "checkpoint_ref": model,
            "run_id": model["run_id"],
            "attempt_id": model["attempt_id"],
            "snapshot_id": facts["snapshot_id"],
            "snapshot_sha256": facts["snapshot_sha256"],
            "scope": "CHECKPOINT",
            "through_step": model["step"],
            "checkpoint_inventory_sha256": model["checkpoint_inventory_sha256"],
            "coverage": "complete",
            "items": [{
                "episode_id": str_id,
                "source_group_id": facts["episodes"][str_id]["source_group_id"],
                "collection_batch_id": facts["episodes"][str_id]["collection_batch_id"],
                "split": "train",
                "sampling_exposures": 3,
                "input_roles": ["OBSERVATION", "ACTION_TARGET"],
                "exclusions": [],
                "effective_windows": {"horizon": 50},
                "distinct_windows_consumed": 2,
            } for str_id in facts["train_ids"]],
        }},
        "data-usage.json",
    )[0]["data-usage.json"]

    report = _base_feedback("recollection-preview-positive", "validation")
    report["evaluation_id"] = "eval-recollection-preview-positive"
    report["model_ref"] = model
    report["model_evidence_refs"] = [
        base["source/run.json"],
        base["source/run-alias.json"],
    ]
    report["data_ref"] = {
        "snapshot_id": facts["snapshot_id"],
        "snapshot_sha256": facts["snapshot_sha256"],
        "splits_sha256": facts["splits_sha256"],
        "split": "val",
        "members_ref": members_ref,
    }
    report["evaluation_config_ref"] = protocol_ref
    report["context_mapping_ref"] = base["source/context.json"]
    report["groups"][0]["task_id"] = _TASK
    report["groups"][0]["scene_id"] = _SCENE
    report["groups"][0]["case_refs"] = []
    report["groups"][0]["case_gap_reason"] = "逐案例证据单独固定"
    report["groups"][0]["source_report_refs"] = [source_report_ref]
    report_ref = _publish(
        client,
        tmp_path / "positive-report",
        {"evaluation-feedback.json": report},
        "evaluation-feedback.json",
    )[0]["evaluation-feedback.json"]

    # 输入索引必须精确指向已发布并登记的反馈文件。
    final_input, _ = _publish(
        client,
        tmp_path / "positive-input-final",
        {"recollection-input.json": {
            "schema_version": 1,
            "checkpoint_ref": model,
            "evaluation_id": report["evaluation_id"],
            "evaluation_feedback_ref": report_ref,
            "evaluation_cases_ref": cases_ref,
            "classification_ref": classification_ref,
            "training_segments": [{
                "checkpoint_ref": model,
                "parent_checkpoint_ref": None,
                "snapshot_ref": {
                    "snapshot_id": facts["snapshot_id"],
                    "snapshot_sha256": facts["snapshot_sha256"],
                    "splits_sha256": facts["splits_sha256"],
                },
                "training_run_ref": run_ref,
                "data_usage_ref": usage_ref,
                "window_usage_ref": None,
                "step_start_exclusive": 0,
                "step_end_inclusive": model["step"],
            }],
            "declared_gaps": [],
        }},
        "recollection-input.json",
    )
    # 库存必须至少含一个真实 episode。这里取冻结快照的 val 成员，并用同一份
    # val 名单的隔离签核把它排除：既不伪造“没有库存”，也不产生可复用/待标注项。
    val_id = facts["val_ids"][0]
    val_row = facts["episodes"][val_id]
    # 选择输入要求不透明 episode ID；快照成员 ID 形如 `<package>/0`，库存记录改用
    # 自己的稳定 ID，身份和来源仍由原始/派生 pin 与 provenance 精确核对。
    str_inventory_episode = "preview-val-episode"
    js_evidence = json.loads(export["files"][val_row["evidence_file"]])
    raw = js_evidence["raw"]
    lerobot = js_evidence["lerobot"]
    data_entry = next(
        item for item in client.get_version(
            lerobot["package_id"], int(lerobot["version"])).entries()
        if item["path"] == _DATA_PATH
    )
    str_started = "2026-11-24T09:00:00Z"
    js_control = {"mode": "teleop_only", "coverage": "complete"}
    control_sha = _sha(json.dumps(js_control, ensure_ascii=False).encode())
    js_provenance = {
        "schema_version": 1,
        "episode_id": str_inventory_episode,
        "task_id": _TASK,
        "scene_id": _SCENE,
        "collection_batch_id": val_row["collection_batch_id"],
        "source_group_id": val_row["source_group_id"],
        "started_at": str_started,
        "recording_status": "saved",
        "outcome": "success",
        "outcome_source": "operator",
        "marked_by": "preview-operator",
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
        tmp_path / "positive-provenance",
        {"control.json": js_control, "provenance.json": js_provenance},
        "provenance.json",
    )[0]["provenance.json"]
    # 双身份：评估 members_ref 继续使用原生快照 ID（engine_training 生成
    # `<package>/<episode>`），这是固定的评估名单；库存/选择输入受 cv14 的
    # validOpaqueId 约束，不能带斜杠，因此隔离签核使用自己的不透明 episode ID。
    # 两者保持完全相同的规范 source_group_id 与 collection_batch_id；
    # previewInventoryGroups 会按 batch/source 独立保护，无需放宽旧 apply 解析器。
    isolation_members = [{
        "episode_id": "preview-val-protected",
        "collection_batch_id": val_row["collection_batch_id"],
        "source_group_id": val_row["source_group_id"],
    }]
    isolation_members_ref = _publish(
        client,
        tmp_path / "positive-isolation-members",
        {"isolation-members.json": {
            "schema_version": 1,
            "protected_episodes": isolation_members,
        }},
        "isolation-members.json",
    )[0]["isolation-members.json"]
    isolation_ref = _publish(
        client,
        tmp_path / "positive-isolation",
        {"isolation.json": {
            "schema_version": 1,
            "scope": {
                "kind": "external_evaluation_scope_v1",
                "datasets": [{
                    "dataset_id": "preview-val",
                    "dataset_ref": isolation_members_ref,
                    "signed_off_by": "preview-data-owner",
                    "signed_off_at": "2026-11-25T00:00:00Z",
                    "unresolved_source_aliases": [],
                    "protected_episodes": isolation_members,
                }],
            },
        }},
        "isolation.json",
    )[0]["isolation.json"]
    inventory_ref = _publish(
        client,
        tmp_path / "positive-inventory",
        {"inventory.json": {
            "schema_version": 1,
            "inventory_id": "inventory-recollection-preview-positive",
            "observed_at": "2026-11-25T12:00:00Z",
            "scope": {
                "kind": "explicit_episode_scope_v1",
                "description": "仅含受保护的验证成员，不产生可复用库存",
                "collection_batches": [val_row["collection_batch_id"]],
                "source_groups": [val_row["source_group_id"]],
                "episode_count": 1,
                "unresolved_source_aliases": [],
            },
            "reference_model_ref": model,
            "context_mapping_ref": base["source/context.json"],
            "episodes": [{
                "episode_id": str_inventory_episode,
                "task_id": _TASK,
                "scene_id": _SCENE,
                "collection_batch_id": val_row["collection_batch_id"],
                "source_group_id": val_row["source_group_id"],
                "started_at": str_started,
                "original": {
                    "package_id": raw["package_id"],
                    "version": raw["version"],
                    "manifest_digest": raw["manifest_digest"],
                    "path": raw["hdf5_path"],
                    "sha256": raw["hdf5_sha256"],
                },
                "derived": {
                    "package_id": lerobot["package_id"],
                    "version": lerobot["version"],
                    "manifest_digest": lerobot["manifest_digest"],
                    "episode_index": lerobot["episode_index"],
                    "data_entry_ref": {
                        "path": _DATA_PATH,
                        "sha256": data_entry["sha256"],
                    },
                },
                "provenance_ref": provenance_ref,
            }],
            "actual_use_ref": base["usage/index.json"],
            "isolation_ref": isolation_ref,
        }},
        "inventory.json",
    )[0]["inventory.json"]
    # 训练段必须覆盖全部 train 成员；目标高于实际消费，才能稳定产生覆盖缺口。
    policy_ref = _publish(
        client,
        tmp_path / "positive-policy",
        {"policy.json": _policy_doc(protocol_ref, len(facts["train_ids"]) + 1)},
        "policy.json",
    )[0]["policy.json"]

    feedback = _register(server, "feedback", report_ref)
    inventory = _register(server, "inventories", inventory_ref)
    assert feedback["plannable"] is True, feedback
    assert inventory["selection_input"]["inventory_complete"] is True, inventory

    body = {
        "feedback_ref": {
            "feedback_id": feedback["feedback_id"],
            "revision": feedback["revision"],
        },
        "input_artifact": final_input["recollection-input.json"],
        "inventory_id": inventory["inventory_id"],
        "policy_ref": policy_ref,
    }
    return body, facts


def test_preview_positive_uses_real_frozen_snapshot(server, tmp_path):
    _, export = _frozen_snapshot(server)
    with StorageClient(
        server.endpoint,
        server.token,
        str_project=server.project,
        path_state_dir=tmp_path / "upload-positive",
    ) as client:
        body, facts = _positive_request(client, tmp_path, server, export)

    before = _get(server.endpoint, server.headers, "plans").json()["items"]
    result = _preview(server, server.manager_headers, body)
    assert result.status_code == 200, result.text
    js = result.json()
    assert js["evidence_status"]["complete"] is True, js["evidence_status"]
    assert js["decision"] == "recollect_demo", js
    group = _group(js)
    assert group["decision"] == "recollect_demo", group
    assert group["can_generate_request"] is True
    counts = group["counts"]
    assert counts["expected_sources"] == len(facts["val_ids"])
    assert counts["valid_sources"] == len(facts["val_ids"])
    assert counts["failed_sources"] == len(facts["val_ids"])
    assert counts["failure_rate_bps"] == 10000
    train_sources = {
        facts["episodes"][str_id]["source_group_id"] for str_id in facts["train_ids"]
    }
    assert counts["consumed_sources"] == len(train_sources)
    assert len(group["consumed"]) == len(facts["train_ids"])
    assert {item["source_group_id"] for item in group["consumed"]} == train_sources
    assert {item["episode_id"] for item in group["consumed"]} == set(facts["train_ids"])
    assert counts["reusable_sources"] == 0
    assert counts["suggested_new_qualified_count"] == 1
    assert counts["suggested_new_qualified_count"] == group["acquisition_spec"][
        "suggested_new_qualified_count"
    ]
    assert group["acquisition_spec"]["task_id"] == _TASK
    assert group["acquisition_spec"]["scene_id"] == _SCENE
    assert group["acceptance_spec"]["source_group_isolation"] is True
    assert js["training"]["action_target_source_group_count"] == len(train_sources)
    assert js["evaluation"]["val_member_count"] == len(facts["val_ids"])
    assert js["evaluation"]["case_aggregation"] == _AGGREGATION
    _assert_hex64(js["input_digest"])
    _assert_hex64(js["proposal_digest"])
    _assert_hex64(group["proposal_digest"])

    # 同一次预览经 CLI 走同一服务端入口，结果必须逐字段一致。
    session_file = tmp_path / "positive-session.json"
    _cli_login(tmp_path, server, session_file)
    path_body = tmp_path / "positive-body.json"
    path_body.write_text(json.dumps(body, ensure_ascii=False), encoding="utf-8")
    os.chmod(path_body, 0o600)
    res = _run_cli(
        tmp_path,
        server,
        ["active-learning", "recollection-preview", "--body-file", str(path_body)],
        session_file,
    )
    assert res.returncode == 0, (res.returncode, res.stdout, res.stderr)
    assert json.loads(res.stdout) == js

    after = _get(server.endpoint, server.headers, "plans").json()["items"]
    assert after == before

    # 将建议通过已有人工流程确认后，下一次预览必须看到同组的待完成承诺。
    plan = _post(server.endpoint, server.manager_headers, "plans", "preview-plan", {
        "expected_revision": 0,
        "inventory_id": body["inventory_id"],
        "feedback_refs": [body["feedback_ref"]],
        "groups": [{
            "task_id": _TASK,
            "scene_id": _SCENE,
            "assessment": {"kind": "weak", "reason": group["proposal_digest"]},
            "priority_order": 1,
            "annotation_quota": 0,
            "recollection_target": counts["suggested_new_qualified_count"],
        }],
    })
    assert plan.status_code == 201, plan.text
    plan_id = plan.json()["plan_id"]
    confirmed = _post(server.endpoint, server.manager_headers, f"plans/{plan_id}/confirm",
                      "preview-plan-confirm", {"expected_revision": 1, "reason": "确认复采范围"})
    assert confirmed.status_code == 200, confirmed.text

    updated = _preview(server, server.manager_headers, body)
    assert updated.status_code == 200, updated.text
    updated_group = _group(updated.json())
    assert updated_group["decision"] == "active_recollection_pending", updated_group
    assert not updated_group["can_generate_request"]
    assert updated_group["proposal_digest"] != group["proposal_digest"]
    assert updated.json()["observed_state_digest"] != js["observed_state_digest"]
