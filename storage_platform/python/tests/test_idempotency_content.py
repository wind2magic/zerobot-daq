"""幂等内容比对扩展到 uploads（api.md 幂等语义：同键异内容必须 409 idempotency_conflict）。"""

from __future__ import annotations

import hashlib
import types
import uuid

import pytest
import requests as rq

from tests import sp_server


# 模块级 gate：缺二进制时跳过；SP_TEST_SERVER_BIN 配错或 SP_REQUIRE_SERVER_BIN=1
#   时为硬错误（语义见 sp_server.server_bin_or_skip）。
sp_server.server_bin_or_skip()


@pytest.fixture(scope="module")
def server(tmp_path_factory):
    path_root = tmp_path_factory.mktemp("storage-idemcontent")
    str_suffix = uuid.uuid4().hex[:8]
    str_project = sp_server.create_project(f"idemcontent-{str_suffix}", path_root)
    str_token = sp_server.issue_token(str_project, path_root, b_write=True)
    proc, str_endpoint = sp_server.launch_server(path_root, str_log_tag="sp-idemcontent-server")
    try:
        yield types.SimpleNamespace(endpoint=str_endpoint, root=path_root,
                                    project=str_project, token=str_token)
    finally:
        sp_server.terminate(proc)


def _upload_blob(server, headers: dict, by_data: bytes) -> str:
    str_sha256 = hashlib.sha256(by_data).hexdigest()
    res = rq.post(f"{server.endpoint}/v1/uploads", headers={**headers,
               "Idempotency-Key": f"upload-{uuid.uuid4().hex}"},
               json={"size": len(by_data), "sha256": str_sha256}, timeout=30)
    assert res.status_code == 201, res.text
    js_upload = res.json()
    res = rq.put(f"{server.endpoint}/v1/uploads/{js_upload['upload_id']}/parts/0",
                 headers={**headers, "X-Content-SHA256": str_sha256},
                 data=by_data, timeout=30)
    assert res.status_code == 200, res.text
    res = rq.post(f"{server.endpoint}/v1/uploads/{js_upload['upload_id']}/complete",
                  headers=headers, json={}, timeout=30)
    assert res.status_code == 200, res.text
    return res.json()["blob_id"]


def test_package_and_version_idempotency_content_conflicts(server):
    headers = {"Authorization": f"Bearer {server.token}"}
    pkg_key = f"pkg-{uuid.uuid4().hex}"
    res = rq.post(f"{server.endpoint}/v1/packages", headers={**headers,
                   "Idempotency-Key": pkg_key}, json={}, timeout=30)
    assert res.status_code == 201, res.text
    str_package = res.json()["package_id"]
    res_replay = rq.post(f"{server.endpoint}/v1/packages", headers={**headers,
                          "Idempotency-Key": pkg_key}, json={}, timeout=30)
    assert res_replay.status_code == 201
    assert res_replay.json()["package_id"] == str_package

    ver_key = f"ver-{uuid.uuid4().hex}"
    res = rq.post(f"{server.endpoint}/v1/packages/{str_package}/versions",
                  headers={**headers, "Idempotency-Key": ver_key},
                  json={"expected_parent_version": 0, "note": "one"}, timeout=30)
    assert res.status_code == 201, res.text
    res_conflict = rq.post(f"{server.endpoint}/v1/packages/{str_package}/versions",
                           headers={**headers, "Idempotency-Key": ver_key},
                           json={"expected_parent_version": 0, "note": "two"}, timeout=30)
    assert res_conflict.status_code == 409, res_conflict.text
    assert res_conflict.json()["error"]["code"] == "idempotency_conflict"


def test_publish_idempotency_content_conflict(server):
    headers = {"Authorization": f"Bearer {server.token}"}
    str_blob = _upload_blob(server, headers, b"publish-idempotency")
    res = rq.post(f"{server.endpoint}/v1/packages", headers={**headers,
                   "Idempotency-Key": f"pkg-{uuid.uuid4().hex}"}, json={}, timeout=30)
    str_package = res.json()["package_id"]
    str_ver_key = f"ver-{uuid.uuid4().hex}"
    res = rq.post(f"{server.endpoint}/v1/packages/{str_package}/versions",
                  headers={**headers, "Idempotency-Key": str_ver_key},
                  json={"expected_parent_version": 0}, timeout=30)
    n_version = res.json()["version"]
    manifest = {"metadata": {}, "entries": [{"path": "raw/a.bin", "role": "raw",
                                                "blob_id": str_blob}]}
    res = rq.put(f"{server.endpoint}/v1/packages/{str_package}/versions/{n_version}/manifest",
                 headers=headers, json=manifest, timeout=30)
    assert res.status_code == 200, res.text
    str_digest = res.json()["manifest_digest"]
    pub_key = f"pub-{uuid.uuid4().hex}"
    res = rq.post(f"{server.endpoint}/v1/packages/{str_package}/versions/{n_version}/publish",
                  headers={**headers, "Idempotency-Key": pub_key},
                  json={"manifest_digest": str_digest}, timeout=30)
    assert res.status_code == 200, res.text
    # 该版本已经发布，只有幂等冲突检查能在状态机入口优先返回 409。
    res_conflict = rq.post(
        f"{server.endpoint}/v1/packages/{str_package}/versions/{n_version}/publish",
        headers={**headers, "Idempotency-Key": pub_key},
        json={"manifest_digest": "b" * 64}, timeout=30)
    assert res_conflict.status_code == 409, res_conflict.text
    assert res_conflict.json()["error"]["code"] == "idempotency_conflict"

def test_upload_idempotency_key_with_different_content_conflicts(server):
    hdr = {"Authorization": f"Bearer {server.token}"}
    h_key = {**hdr, "Idempotency-Key": f"up-{uuid.uuid4().hex}"}
    js_upload = {"size": 8, "sha256": "a" * 64}

    res1 = rq.post(f"{server.endpoint}/v1/uploads", headers=h_key, json=js_upload, timeout=30)
    assert res1.status_code == 201, res1.text
    str_upload = res1.json()["upload_id"]

    # 同键同内容：回放原结果（同一个 upload_id）。
    res2 = rq.post(f"{server.endpoint}/v1/uploads", headers=h_key, json=js_upload, timeout=30)
    assert res2.status_code == 201 and res2.json()["upload_id"] == str_upload, res2.text

    # 同键不同内容（size 变了）：409 idempotency_conflict，而不是静默回放。
    res3 = rq.post(f"{server.endpoint}/v1/uploads", headers=h_key,
                   json={"size": 9, "sha256": "a" * 64}, timeout=30)
    assert res3.status_code == 409, res3.text
    assert res3.json()["error"]["code"] == "idempotency_conflict", res3.text

