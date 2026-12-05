"""原始映射指纹与工作区冻结（docs/lerobot-annotation-design.md §3.1、整批设计 §5.1）。

已有标注工作区时，通用发布在 apply 内检查候选 raw 映射：**改变 raw 的新发布被 409
`invalid_state` 拒绝**（工作区先建立则新发布被拒），工作区因此不会与最新发布头脱节，
能力/领取继续可用。已存的不一致源包（升级前写入）仍由读取侧判据（能力 `enabled=false`、
claim/draft 409）拒绝继续使用，只审计、不自动修——本文件覆盖前者的新判据。
"""

from __future__ import annotations

import json
import types

import pytest
import requests

import sp_server
from tests.test_annotation_prepare_retry import _publish_v3_source_with_blobs
from tests.test_annotation_smoke import _program_session, _publish_preview, k_password


# 模块级 gate：缺二进制时跳过；SP_TEST_SERVER_BIN 配错或 SP_REQUIRE_SERVER_BIN=1
#   时为硬错误（语义见 sp_server.server_bin_or_skip）。
sp_server.server_bin_or_skip()


@pytest.fixture(scope="module")
def server(tmp_path_factory):
    path_root = tmp_path_factory.mktemp("annot-fingerprint")
    str_project = sp_server.bootstrap_project("fingerprint", path_root)
    sp_server.bootstrap_user("anna", k_password, [(str_project, True)], path_root)
    proc, str_endpoint = sp_server.launch_distributed_server(
        path_root, str_log_tag="sp-annot-fp")
    try:
        yield types.SimpleNamespace(endpoint=str_endpoint, root=path_root, project=str_project)
    finally:
        sp_server.terminate(proc)


def _ready_source(server, h: dict) -> tuple[str, int, list]:
    """发源包 + 准备 + 回报 SUCCEEDED，返回 (包, 版本, raw 条目列表)。"""
    str_pkg, n_ver, v_entries = _publish_v3_source_with_blobs(server, h)
    res_prep = requests.post(
        f"{server.endpoint}/v1/packages/{str_pkg}/versions/{n_ver}/annotation/prepare",
        headers={**h, "Idempotency-Key": f"fp-prep-{str_pkg}"}, json={}, timeout=30)
    assert res_prep.status_code == 202, res_prep.text
    str_task = res_prep.json()["task_id"]
    str_preview, n_preview = _publish_preview(server, h, str_pkg, n_ver,
                                              "previews/episodes/000000/cam0.mp4")
    requests.post(f"{server.endpoint}/v1/conversions/claim", headers=h,
                  json={"worker_id": "fp-worker"}, timeout=30)
    res_complete = requests.post(
        f"{server.endpoint}/v1/conversions/{str_task}/complete", headers=h, timeout=30,
        json={"worker_id": "fp-worker", "result_package_id": str_preview,
              "result_version": n_preview, "converter_version": "test"})
    assert res_complete.status_code == 200, res_complete.text
    js_cap = requests.get(
        f"{server.endpoint}/v1/packages/{str_pkg}/versions/{n_ver}/annotation",
        headers=h, timeout=30).json()
    assert js_cap["preparation"]["state"] == "READY", js_cap
    return str_pkg, n_ver, v_entries


def _try_publish_source_version_with_changed_raw(server, h: dict, str_pkg: str,
                                                   n_parent: int, v_entries: list):
    """在同一源包上再发一版并把某个 raw 条目的 Blob 换成新上传的（指纹变化），
    然后尝试发布；返回 (新版本号, 发布结果或 None)。发布被拒时**不抛异常**——新判据下
    它必须被拒，调用方要断言拒绝的形状。"""
    from sp_client.client import StorageClient
    from sp_client.manifest import build_manifest

    with StorageClient(server.endpoint, h["Authorization"].split(" ", 1)[1],
                       str_project=server.project) as client:
        path_new = server.root / "changed-raw.bin"
        path_new.write_bytes(b"changed-raw-bytes")
        blob_new = client.upload_file(path_new)
        v_changed = []
        for js_entry in v_entries:
            if js_entry["path"].endswith("meta/info.json"):
                v_changed.append({**js_entry, "blob_id": blob_new.str_blob_id})
            else:
                v_changed.append(js_entry)
        v_changed, js_tags, js_source = sp_server.derive_materials(client, v_changed)
        ver = client.create_version(str_pkg, n_parent, opt_note="changed raw",
                                    opt_source=js_source)
        js_manifest = build_manifest(v_changed, opt_device="robot-annot", opt_task="task-annot",
                                     opt_tags=js_tags)
        res = client.set_manifest(str_pkg, ver.n_version, js_manifest)
        try:
            client.publish_version(str_pkg, ver.n_version, res.str_manifest_digest)
        except Exception as exc:  # noqa: BLE001 - 只关心拒绝的形状，由调用方断言
            return ver.n_version, exc
        return ver.n_version, None


def test_changed_raw_mapping_publish_rejected_by_workspace_freeze(server):
    """§5.1：工作区先建立时，改变 raw 映射的新发布被 409 invalid_state 拒绝；工作区继续可用。

    旧判据（发布成功、随后能力/claim 因指纹不一致而拒绝）对应"升级前已存的不一致源包"，
    新判据下该状态不能再由公开 API 造出来：发布这一步就被拒绝，工作区与发布头保持一致。
    """
    h = _program_session(server)
    str_pkg, n_ver, v_entries = _ready_source(server, h)
    n_new_ver, opt_err = _try_publish_source_version_with_changed_raw(
        server, h, str_pkg, n_ver, v_entries)
    assert n_new_ver == n_ver + 1
    assert opt_err is not None, "改变 raw 的新发布必须被拒绝（工作区冻结）"
    assert getattr(opt_err, "opt_status", None) == 409, opt_err
    assert getattr(opt_err, "opt_code", None) == "invalid_state", opt_err

    # 发布头没有被推进：工作区仍与最新发布头一致，能力与领取照常可用。
    js_cap = requests.get(
        f"{server.endpoint}/v1/packages/{str_pkg}/versions/{n_ver}/annotation",
        headers=h, timeout=30).json()
    assert js_cap["enabled"] is True, js_cap
    res_claim = requests.post(
        f"{server.endpoint}/v1/packages/{str_pkg}/annotation/episodes/0/claim",
        headers=h, json={}, timeout=30)
    assert res_claim.status_code == 201, res_claim.text
