"""Phase 2A 主动学习反馈只读检查的集成回归。

覆盖 `docs/active-learning-feedback-intake-contract.md` 的实施子集：

- `GET /v1/active-learning/capability`：主工作流 `enabled=false`，本后端
  `feedback_inspection_enabled=true`，固定检查策略与上限，不输出 `command_version`。
- `GET /v1/active-learning/feedback/inspect`：固定已发布版本 + 固定路径 + 双摘要，
  只读检查；`registration.state=not_checked`（不声称未登记）。
- 只读会话（`data.read`）可检查；无会话 401；未选项目 403 project_required；
  跨项目 404；草稿 409；已删除版本 410；路径缺失 404；摘要不符 422。
- 原始浮点指标只出现在 `groups[].raw_metrics`；`independent_test` 保持
  `audit_only`，不重分类、不声称可规划。
- 严格查询参数白名单：缺参/重复/未知参数 400。

需要已编译的 storage-server；缺失时按 `sp_server.server_bin_or_skip` 跳过。
"""

from __future__ import annotations

import hashlib
import json
import types
import uuid

import pytest
import requests

import sp_server
from sp_client.client import StorageClient
from sp_client.manifest import build_manifest

# 模块级 gate：缺二进制时跳过；SP_TEST_SERVER_BIN 配错或 SP_REQUIRE_SERVER_BIN=1
#   时为硬错误（语义见 sp_server.server_bin_or_skip）。
sp_server.server_bin_or_skip()

k_password = "active-learning-read-password"
k_valid_path = "feedback/evaluation-feedback.json"
k_audit_path = "feedback/audit-only.json"
k_malformed_path = "feedback/malformed.json"
k_unsupported_path = "feedback/unsupported.json"
k_draft_path = "feedback/draft-feedback.json"
k_entry_sha_empty_path = "feedback/entry-sha-empty.json"
k_entry_sha_type_path = "feedback/entry-sha-type.json"
k_split_conflict_path = "feedback/split-role-conflict.json"

k_hash_a = "a" * 64
k_hash_b = "b" * 64
k_hash_c = "c" * 64
k_hash_d = "d" * 64


def _base_feedback(str_feedback_id: str, str_dataset_role: str) -> dict:
    """构造字段完整、无声明 gaps 的反馈文档（unverified / audit_only 两种角色）。"""
    return {
        "schema_version": 1,
        "feedback_id": str_feedback_id,
        "revision": 1,
        "source_kind": "offline_validation",
        "dataset_role": str_dataset_role,
        "produced_by": "offline-evaluator",
        "producer_version": "eval-dr02-reviewed-001",
        "produced_at": "2026-10-15T02:00:00Z",
        "evaluation_id": "eval-dr02-20261015-001",
        "model_ref": {
            "kind": "native_checkpoint",
            "run_id": "run-dr02-20261015-001",
            "attempt_id": "attempt-001",
            "step": 1000,
            "checkpoint_inventory_sha256": "4" * 64,
        },
        "model_evidence_refs": [
            {"path": "source/run-record.json", "sha256": "6" * 64}
        ],
        "data_ref": {
            "snapshot_id": "snapshot-dr02-20261015-001",
            "snapshot_sha256": "1" * 64,
            "splits_sha256": "2" * 64,
            "split": "test" if str_dataset_role == "independent_test" else "val",
            "members_ref": {"path": "source/val-window-list.json", "sha256": "9" * 64},
        },
        "evaluation_config_ref": {
            "path": "source/evaluation.json",
            "sha256": "5" * 64,
        },
        "context_mapping_ref": {
            "path": "source/task-scene-map.json",
            "sha256": "8" * 64,
        },
        "groups": [
            {
                "task_id": "pick_cup",
                "scene_id": "table_01",
                "sample_counts": {
                    "episodes": 8,
                    "windows": 408,
                    "excluded_window_starts": 392,
                },
                "metrics": [
                    {
                        "name": "normalized_action_mae",
                        "value": 0.12,
                        "unit": "normalized_action",
                        "direction": "lower_is_better",
                        "counting_unit": "episode_equal_mean",
                    },
                    {
                        "name": "joint_mae",
                        "value": 0.04,
                        "unit": "rad",
                        "direction": "lower_is_better",
                        "counting_unit": "episode_equal_mean",
                    },
                ],
                "source_conclusion": "只读展示，不自动设置薄弱阈值。",
                "case_refs": [{"path": "source/cases.json", "sha256": "a" * 64}],
                "source_report_refs": [
                    {
                        "path": "source/by-task-scene.json",
                        "sha256": "7" * 64,
                        "locator": {"kind": "json_pointer", "value": "/groups/0"},
                    }
                ],
            }
        ],
        "gaps": [],
        "exclusions": [{"reason": "incomplete_tail", "window_starts": 392}],
    }


def _sha256(by_data: bytes) -> str:
    return hashlib.sha256(by_data).hexdigest()


def _publish(client: StorageClient, path_tmp, map_files: dict, str_raw_path: str,
             map_entry_extras: dict | None = None):
    """上传一组文件并发布为一个固定版本；返回包、版本、摘要与条目表。"""
    v_entries = []
    for str_path, by_data in map_files.items():
        path_file = path_tmp / str_path.replace("/", "_")
        path_file.write_bytes(by_data)
        js_blob = client.upload_file(path_file)
        js_entry = {
            "path": str_path,
            "role": "raw" if str_path == str_raw_path else "auxiliary",
            "blob_id": js_blob.str_blob_id,
        }
        js_entry.update((map_entry_extras or {}).get(str_path, {}))
        v_entries.append(js_entry)
    js_pkg = client.create_package()
    js_ver = client.create_version(js_pkg.str_package_id, 0, opt_note="AL feedback fixture")
    if map_entry_extras:
        # SDK 的 build_manifest 只保留 path/role/blob_id；本用例需要把显式条目
        # sha256（含空串/非字符串）原样送到服务端，因此直接构造 Manifest。
        js_manifest = {
            "metadata": {"device": "al", "task": "feedback", "captured_at": None, "tags": {}},
            "entries": v_entries,
        }
    else:
        js_manifest = build_manifest(v_entries, opt_device="al", opt_task="feedback")
    res_manifest = client.set_manifest(js_pkg.str_package_id, js_ver.n_version, js_manifest)
    client.publish_version(js_pkg.str_package_id, js_ver.n_version,
                           res_manifest.str_manifest_digest)
    info = client.get_version(js_pkg.str_package_id, js_ver.n_version)
    return js_pkg, js_ver, res_manifest, info


@pytest.fixture(scope="module")
def server(tmp_path_factory):
    path_root = tmp_path_factory.mktemp("active-learning-feedback")
    str_project_a = sp_server.create_project("al-feedback-a", path_root)
    str_project_b = sp_server.create_project("al-feedback-b", path_root)
    str_write_token = sp_server.issue_token(str_project_a, path_root, b_write=True)
    str_username = "al-reader-" + uuid.uuid4().hex[:8]
    sp_server.create_user(
        str_username,
        k_password,
        [(str_project_a, False), (str_project_b, False)],
        path_root,
    )
    proc, str_endpoint = sp_server.launch_server(
        path_root,
        map_extra_env={"AUTH_LEGACY_TOKEN_MODE": "shadow"},
        str_log_tag="sp-active-learning-feedback",
    )

    path_tmp = tmp_path_factory.mktemp("active-learning-files")
    js_split_conflict = _base_feedback("feedback-split-conflict-001", "independent_test")
    js_split_conflict["data_ref"]["split"] = "val"
    map_files = {
        k_valid_path: json.dumps(
            _base_feedback("feedback-eval-dr02-001", "validation"), ensure_ascii=False
        ).encode("utf-8"),
        k_audit_path: json.dumps(
            _base_feedback("feedback-eval-independent-001", "independent_test"),
            ensure_ascii=False,
        ).encode("utf-8"),
        k_malformed_path: b'{"schema_version": 1, "feedback_id": ',
        k_unsupported_path: json.dumps(
            {**_base_feedback("feedback-unsupported-001", "validation"), "schema_version": 2},
            ensure_ascii=False,
        ).encode("utf-8"),
        k_entry_sha_empty_path: json.dumps(
            _base_feedback("feedback-entry-sha-empty-001", "validation"), ensure_ascii=False
        ).encode("utf-8"),
        k_entry_sha_type_path: json.dumps(
            _base_feedback("feedback-entry-sha-type-001", "validation"), ensure_ascii=False
        ).encode("utf-8"),
        k_split_conflict_path: json.dumps(js_split_conflict, ensure_ascii=False).encode("utf-8"),
    }
    map_entry_extras = {
        # Manifest 条目显式声明 sha256 时，空串/非字符串也必须被当作“声明了但不相等”，
        # 不得退回已提交 Blob 元数据而放行。
        k_entry_sha_empty_path: {"sha256": ""},
        k_entry_sha_type_path: {"sha256": 123},
    }

    try:
        with StorageClient(
            str_endpoint,
            str_write_token,
            str_project=str_project_a,
            path_state_dir=path_tmp / "state-a",
        ) as client:
            js_pkg, js_ver, res_manifest, info = _publish(
                client, path_tmp, map_files, k_valid_path, map_entry_extras
            )
            map_entries = {entry["path"]: entry for entry in info.entries()}

            # 同包版本 2：草稿（未发布），用于验证 DRAFT -> 409。
            by_draft = json.dumps(
                _base_feedback("feedback-draft-001", "validation"), ensure_ascii=False
            ).encode("utf-8")
            path_draft = path_tmp / "draft-feedback.json"
            path_draft.write_bytes(by_draft)
            js_draft_blob = client.upload_file(path_draft)
            js_draft_ver = client.create_version(
                js_pkg.str_package_id, js_ver.n_version, opt_note="draft"
            )
            js_draft_manifest = build_manifest(
                [
                    {
                        "path": k_draft_path,
                        "role": "raw",
                        "blob_id": js_draft_blob.str_blob_id,
                    }
                ],
                opt_device="al",
                opt_task="feedback",
            )
            res_draft = client.set_manifest(
                js_pkg.str_package_id, js_draft_ver.n_version, js_draft_manifest
            )

            # 独立包：发布后删除，用于 410 version_deleted。
            js_del_pkg, js_del_ver, res_del_manifest, js_del_info = _publish(
                client,
                path_tmp,
                {k_valid_path: map_files[k_valid_path]},
                k_valid_path,
            )
            client.delete_version(js_del_pkg.str_package_id, js_del_ver.n_version)

        yield types.SimpleNamespace(
            endpoint=str_endpoint,
            root=path_root,
            project_a=str_project_a,
            project_b=str_project_b,
            username=str_username,
            package_id=js_pkg.str_package_id,
            version=js_ver.n_version,
            manifest_digest=res_manifest.str_manifest_digest,
            entries=map_entries,
            draft_version=js_draft_ver.n_version,
            draft_manifest_digest=res_draft.str_manifest_digest,
            draft_sha256=_sha256(by_draft),
            deleted_package_id=js_del_pkg.str_package_id,
            deleted_version=js_del_ver.n_version,
            deleted_manifest_digest=res_del_manifest.str_manifest_digest,
            deleted_entry=js_del_info.entries()[0],
        )
    finally:
        sp_server.terminate(proc)


def _login(server) -> str:
    res = requests.post(
        f"{server.endpoint}/v1/auth/login",
        json={"username": server.username, "password": k_password, "client": "program"},
        timeout=30,
    )
    assert res.status_code == 200, res.text
    return res.json()["session_token"]


def _select(server, str_session: str, str_project: str) -> None:
    res = requests.post(
        f"{server.endpoint}/v1/auth/project",
        headers={"Authorization": f"Bearer {str_session}"},
        json={"project_id": str_project},
        timeout=30,
    )
    assert res.status_code == 200, res.text


def _session(server, str_project: str | None = None) -> str:
    str_session = _login(server)
    if str_project is not None:
        _select(server, str_session, str_project)
    return str_session


def _headers(str_session: str | None) -> dict:
    if str_session is None:
        return {}
    return {"Authorization": f"Bearer {str_session}"}


def _inspect(server, str_session: str | None, str_package: str, n_version: int,
             str_digest: str, str_path: str, str_sha256: str):
    return requests.get(
        f"{server.endpoint}/v1/active-learning/feedback/inspect",
        headers=_headers(str_session),
        params={
            "package_id": str_package,
            "version": n_version,
            "manifest_digest": str_digest,
            "path": str_path,
            "sha256": str_sha256,
        },
        timeout=30,
    )


def _entry_sha(server, str_path: str) -> str:
    return server.entries[str_path]["sha256"]


def test_inspection_capability_remains_separate_from_planning(server):
    str_session = _session(server, server.project_a)
    res = requests.get(
        f"{server.endpoint}/v1/active-learning/capability",
        headers=_headers(str_session),
        timeout=30,
    )
    assert res.status_code == 200, res.text
    js = res.json()
    assert isinstance(js["enabled"], bool)
    assert js["feedback_inspection_enabled"] is True
    assert js["inspection_policy"] == "read_only_raw_artifact_v1"
    assert "command_version" not in js
    assert js["limits"] == {
        "max_artifact_bytes": 8388608,
        "max_json_depth": 64,
        "max_groups": 64,
        "max_metrics_per_group": 32,
        "max_refs_per_field": 32,
        "max_string_bytes": 4096,
    }
    assert "no-store" in res.headers.get("Cache-Control", "")


def test_inspect_unverified_fixed_artifact_and_raw_float(server):
    str_session = _session(server, server.project_a)
    str_path = k_valid_path
    str_sha = _entry_sha(server, str_path)
    res = _inspect(server, str_session, server.package_id, server.version,
                   server.manifest_digest, str_path, str_sha)
    assert res.status_code == 200, res.text
    js = res.json()

    inspection = js["inspection"]
    assert inspection["status"] == "unverified"
    assert inspection["status_reason"] is None
    assert inspection["plannable"] is False
    assert inspection["plannable_reason"] == "inspection_only_no_registration"
    assert inspection["audit_only"] is False

    artifact = js["artifact"]
    assert artifact["project_id"] == server.project_a
    assert artifact["package_id"] == server.package_id
    assert artifact["version"] == server.version
    assert artifact["state"] == "PUBLISHED"
    assert artifact["manifest_digest"] == server.manifest_digest
    assert artifact["path"] == str_path
    assert artifact["role"] == "raw"
    assert artifact["sha256"] == str_sha
    assert artifact["size_bytes"] == server.entries[str_path]["size"]
    assert artifact["byte_validation"] == "passed"
    assert artifact["current_readable"] is True
    assert isinstance(artifact["observed_at"], str) and artifact["observed_at"].endswith("Z")

    assert js["registration"] == {"state": "not_checked", "evidence_id": None}
    assert js["comparability"] == "not_evaluated"
    assert js["authority"] == "not_verified"

    feedback = js["feedback"]
    assert feedback["dataset_role"] == "validation"
    assert feedback["group_count"] == 1
    assert feedback["gap_count"] == 0
    assert feedback["exclusion_count"] == 1

    js_metric = js["groups"][0]["raw_metrics"][0]
    assert js_metric["name"] == "normalized_action_mae"
    assert js_metric["value"] == 0.12 and not isinstance(js_metric["value"], str)
    assert js_metric["unit"] == "normalized_action"
    assert js_metric["direction"] == "lower_is_better"
    assert js_metric["numerator"] is None and js_metric["denominator"] is None
    assert js["groups"][0]["case_ref_count"] == 1
    assert js["groups"][0]["source_report_ref_count"] == 1

    evidence = js["evidence"]
    assert evidence["model_evidence_refs"] == {"declared_count": 1, "resolution": "not_checked"}
    assert evidence["data_ref"] == {"declared": True, "resolution": "not_checked"}
    assert evidence["evaluation_config_ref"] == {"declared": True, "resolution": "not_checked"}
    assert evidence["context_mapping_ref"] == {"declared": True, "resolution": "not_checked"}
    assert evidence["case_refs"]["resolution"] == "not_checked"
    assert evidence["source_report_refs"]["resolution"] == "not_checked"
    assert "no-store" in res.headers.get("Cache-Control", "")


def test_inspect_independent_test_stays_audit_only(server):
    str_session = _session(server, server.project_a)
    str_path = k_audit_path
    res = _inspect(server, str_session, server.package_id, server.version,
                   server.manifest_digest, str_path, _entry_sha(server, str_path))
    assert res.status_code == 200, res.text
    js = res.json()
    assert js["inspection"]["status"] == "audit_only"
    assert js["inspection"]["status_reason"] == "dataset_role_independent_test"
    assert js["inspection"]["audit_only"] is True
    assert js["inspection"]["plannable"] is False
    assert js["feedback"]["dataset_role"] == "independent_test"
    assert js["artifact"]["role"] == "auxiliary"


def test_inspect_malformed_and_unsupported_are_200_statuses(server):
    str_session = _session(server, server.project_a)
    for str_path, str_status, str_reason in (
        (k_malformed_path, "malformed", "json_invalid"),
        (k_unsupported_path, "unsupported", "schema_version_unsupported"),
    ):
        res = _inspect(server, str_session, server.package_id, server.version,
                       server.manifest_digest, str_path, _entry_sha(server, str_path))
        assert res.status_code == 200, res.text
        js = res.json()
        assert js["inspection"]["status"] == str_status
        assert js["inspection"]["status_reason"] == str_reason
        assert js["inspection"]["plannable"] is False
        assert js["feedback"] is None
        assert js["groups"] == []
        assert js["gaps"] == []
        assert js["exclusions"] == []
        assert js["evidence"] is None


def test_inspect_requires_session_and_project(server):
    str_path = k_valid_path
    str_sha = _entry_sha(server, str_path)

    res_anon = _inspect(server, None, server.package_id, server.version,
                        server.manifest_digest, str_path, str_sha)
    assert res_anon.status_code == 401
    assert res_anon.json()["error"]["code"] == "unauthorized"

    str_session = _session(server, None)
    res_no_project = _inspect(server, str_session, server.package_id, server.version,
                              server.manifest_digest, str_path, str_sha)
    assert res_no_project.status_code == 403
    assert res_no_project.json()["error"]["code"] == "project_required"


def test_inspect_cross_project_is_non_disclosing_404(server):
    str_session = _session(server, server.project_b)
    str_path = k_valid_path
    res = _inspect(server, str_session, server.package_id, server.version,
                   server.manifest_digest, str_path, _entry_sha(server, str_path))
    assert res.status_code == 404
    assert res.json()["error"]["code"] == "not_found"


def test_inspect_draft_version_is_invalid_state(server):
    str_session = _session(server, server.project_a)
    res = _inspect(server, str_session, server.package_id, server.draft_version,
                   server.draft_manifest_digest, k_draft_path, server.draft_sha256)
    assert res.status_code == 409, res.text
    js_error = res.json()["error"]
    assert js_error["code"] == "invalid_state"
    assert js_error["details"]["reason"] == "version_not_published"


def test_inspect_deleted_version_is_410(server):
    str_session = _session(server, server.project_a)
    js_entry = server.deleted_entry
    res = _inspect(server, str_session, server.deleted_package_id, server.deleted_version,
                   server.deleted_manifest_digest, js_entry["path"], js_entry["sha256"])
    assert res.status_code == 410, res.text
    assert res.json()["error"]["code"] == "version_deleted"


def test_inspect_manifest_digest_mismatch_and_missing_path(server):
    str_session = _session(server, server.project_a)
    str_path = k_valid_path
    str_sha = _entry_sha(server, str_path)

    res_digest = _inspect(server, str_session, server.package_id, server.version,
                          "0" * 64, str_path, str_sha)
    assert res_digest.status_code == 409, res_digest.text
    js_digest = res_digest.json()["error"]
    assert js_digest["code"] == "invalid_state"
    assert js_digest["details"]["reason"] == "manifest_digest_mismatch"

    res_missing = _inspect(server, str_session, server.package_id, server.version,
                           server.manifest_digest, "feedback/missing.json", str_sha)
    assert res_missing.status_code == 404
    assert res_missing.json()["error"]["code"] == "not_found"


def test_inspect_checksum_mismatch_does_not_echo_content(server):
    str_session = _session(server, server.project_a)
    res = _inspect(server, str_session, server.package_id, server.version,
                   server.manifest_digest, k_valid_path, "0" * 64)
    assert res.status_code == 422, res.text
    js_error = res.json()["error"]
    assert js_error["code"] == "checksum_mismatch"
    assert js_error["details"]["expected_sha256"] == "0" * 64
    assert len(js_error["details"]["actual_sha256"]) == 64
    assert isinstance(js_error["details"]["size_bytes"], int)
    assert "normalized_action_mae" not in res.text


def test_inspect_declared_manifest_sha_must_match_even_if_empty_or_non_string(server):
    """条目声明 sha256 时不得退回 Blob 元数据：空串/非字符串也按不等处理。"""
    str_session = _session(server, server.project_a)
    for str_path in (k_entry_sha_empty_path, k_entry_sha_type_path):
        str_actual = _entry_sha(server, str_path)
        res = _inspect(server, str_session, server.package_id, server.version,
                       server.manifest_digest, str_path, str_actual)
        assert res.status_code == 422, res.text
        js_error = res.json()["error"]
        assert js_error["code"] == "checksum_mismatch"
        assert set(js_error["details"]) == {"expected_sha256", "actual_sha256", "size_bytes"}
        assert js_error["details"]["expected_sha256"] == str_actual
        assert js_error["details"]["actual_sha256"] == str_actual
        assert isinstance(js_error["details"]["size_bytes"], int)
        # 不反射非法声明内容（空串或数字 123）。
        assert "" not in js_error["details"].values()
        assert 123 not in js_error["details"].values()


def test_inspect_independent_test_with_val_split_is_not_audit_only(server):
    """角色与 split 矛盾不得被接受为 audit_only/unverified。"""
    str_session = _session(server, server.project_a)
    res = _inspect(server, str_session, server.package_id, server.version,
                   server.manifest_digest, k_split_conflict_path,
                   _entry_sha(server, k_split_conflict_path))
    assert res.status_code == 200, res.text
    js = res.json()
    assert js["inspection"]["status"] in ("malformed", "unsupported")
    assert js["inspection"]["status_reason"]
    assert js["inspection"]["plannable"] is False
    assert js["feedback"] is None


def test_inspect_strict_query_allowlist(server):
    str_session = _session(server, server.project_a)
    str_url = f"{server.endpoint}/v1/active-learning/feedback/inspect"
    str_sha = _entry_sha(server, k_valid_path)
    map_base = {
        "package_id": server.package_id,
        "version": server.version,
        "manifest_digest": server.manifest_digest,
        "path": k_valid_path,
        "sha256": str_sha,
    }

    res_missing = requests.get(str_url, headers=_headers(str_session),
                               params={k: v for k, v in map_base.items() if k != "sha256"},
                               timeout=30)
    assert res_missing.status_code == 400
    assert res_missing.json()["error"]["code"] == "invalid_request"

    res_duplicate = requests.get(
        str_url,
        headers=_headers(str_session),
        params=list(map_base.items()) + [("sha256", str_sha)],
        timeout=30,
    )
    assert res_duplicate.status_code == 400
    assert res_duplicate.json()["error"]["code"] == "invalid_request"

    res_unknown = requests.get(
        str_url,
        headers=_headers(str_session),
        params={**map_base, "latest": "1"},
        timeout=30,
    )
    assert res_unknown.status_code == 400
    assert res_unknown.json()["error"]["code"] == "invalid_request"
