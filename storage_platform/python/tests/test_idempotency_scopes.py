"""c1（方案 §11.8 前置项）：幂等键**按接口隔离**——同一个 `Idempotency-Key` 跨端点
不得互相回放，但同一接口内仍必须回放（否则隔离就退化成"忽略幂等键"）。"""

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
    path_root = tmp_path_factory.mktemp("storage-idemscope")
    str_suffix = uuid.uuid4().hex[:8]
    str_project = sp_server.create_project(f"idemscope-{str_suffix}", path_root)
    str_token = sp_server.issue_token(str_project, path_root, b_write=True)
    proc, str_endpoint = sp_server.launch_server(path_root, str_log_tag="sp-idemscope-server")
    try:
        yield types.SimpleNamespace(endpoint=str_endpoint, root=path_root, project=str_project,
                                    token=str_token)
    finally:
        sp_server.terminate(proc)


def test_same_key_across_interfaces_does_not_replay(server):
    """同键依次用于 uploads → packages → versions，每个端点都必须执行自己的操作。"""
    headers = {"Authorization": f"Bearer {server.token}"}
    str_key = f"shared-{uuid.uuid4().hex}"
    by_blob = b"shared-key-blob"
    str_sha256 = hashlib.sha256(by_blob).hexdigest()

    # ① uploads：返回上传会话（若跨接口回放，这里会拿到建包/建版本的响应形状）。
    res_upload = rq.post(f"{server.endpoint}/v1/uploads",
                         headers={**headers, "Idempotency-Key": str_key},
                         json={"size": len(by_blob), "sha256": str_sha256}, timeout=30)
    assert res_upload.status_code == 201, res_upload.text
    js_upload = res_upload.json()
    assert "upload_id" in js_upload and "package_id" not in js_upload, js_upload

    # ② packages（同键）：必须真的建出新包。
    res_package = rq.post(f"{server.endpoint}/v1/packages",
                          headers={**headers, "Idempotency-Key": str_key}, json={}, timeout=30)
    assert res_package.status_code == 201, res_package.text
    js_package = res_package.json()
    assert "package_id" in js_package and "upload_id" not in js_package, js_package
    assert js_package.get("package_id") != js_upload.get("upload_id"), js_package
    str_package = js_package["package_id"]

    # ③ versions（同键）：必须真的建出 1 号版本。
    res_version = rq.post(f"{server.endpoint}/v1/packages/{str_package}/versions",
                          headers={**headers, "Idempotency-Key": str_key}, timeout=30,
                          json={"expected_parent_version": 0})
    assert res_version.status_code == 201, res_version.text
    js_version = res_version.json()
    assert js_version.get("version") == 1, js_version
    assert "upload_id" not in js_version, js_version

    # ④ 同一接口内仍必须回放：同键同内容再传一次上传 → 同一个 upload_id。
    res_upload_replay = rq.post(f"{server.endpoint}/v1/uploads",
                                headers={**headers, "Idempotency-Key": str_key},
                                json={"size": len(by_blob), "sha256": str_sha256}, timeout=30)
    assert res_upload_replay.status_code in (200, 201), res_upload_replay.text
    assert res_upload_replay.json().get("upload_id") == js_upload["upload_id"], \
        res_upload_replay.text

    # ⑤ 同一接口内回放：同键再建包 → 同一个 package_id。
    res_package_replay = rq.post(f"{server.endpoint}/v1/packages",
                                 headers={**headers, "Idempotency-Key": str_key}, json={},
                                 timeout=30)
    assert res_package_replay.status_code in (200, 201), res_package_replay.text
    assert res_package_replay.json().get("package_id") == str_package, res_package_replay.text


def test_same_key_across_conversion_and_annotation_interfaces(server):
    """同键用于 conversions 与标注 prepare：两者互不回放（prepare 的失败不得由转换任务响应顶替）。"""
    headers = {"Authorization": f"Bearer {server.token}"}
    str_key = f"shared-conv-{uuid.uuid4().hex}"

    res_conversion = rq.post(f"{server.endpoint}/v1/conversions",
                             headers={**headers, "Idempotency-Key": str_key}, timeout=30,
                             json={"converter": "hdf5-to-lerobot-v3",
                                   "source_package_id": "0" * 32, "source_version": 1})
    assert res_conversion.status_code in (400, 404, 409), res_conversion.text
    js_conversion = res_conversion.json()
    assert "error" in js_conversion, js_conversion

    res_prepare = rq.post(
        f"{server.endpoint}/v1/packages/{'1' * 32}/versions/1/annotation/prepare",
        headers={**headers, "Idempotency-Key": str_key}, timeout=30, json={})
    assert res_prepare.status_code in (400, 404, 409), res_prepare.text
    assert res_prepare.json() != js_conversion, (res_prepare.text, res_conversion.text)
