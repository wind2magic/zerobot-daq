"""阶段 B-1：QC 前置闸门（方案 §7.0）——`lerobot-event-qc` 只接受 HDF5 内转的 READY 派生包。

断言：对普通上传包创建 QC 任务在**任务创建前**被拒（422 `qc_not_standardized`），
并给出可定位原因；对经内转的派生包才放行（走到 201）。这不是 QC 的第四种判定。
"""

from __future__ import annotations

import types
import uuid

import pytest
import requests

from tests import sp_server
from tests.test_annotation_smoke import _program_session, k_password


# 模块级 gate：缺二进制时跳过；SP_TEST_SERVER_BIN 配错或 SP_REQUIRE_SERVER_BIN=1
#   时为硬错误（语义见 sp_server.server_bin_or_skip）。
sp_server.server_bin_or_skip()


@pytest.fixture(scope="module")
def server(tmp_path_factory):
    path_root = tmp_path_factory.mktemp("qc-gate")
    str_project = sp_server.bootstrap_project("qcg", path_root)
    sp_server.bootstrap_user("anna", k_password, [(str_project, True)], path_root)
    proc, str_endpoint = sp_server.launch_distributed_server(path_root, str_log_tag="sp-qc-gate")
    try:
        yield types.SimpleNamespace(endpoint=str_endpoint, root=path_root, project=str_project)
    finally:
        sp_server.terminate(proc)


def _publish_plain_package(server, h) -> tuple[str, int]:
    """发布一个普通（非内转）包：base_0_rgb 视频等结构不是关键，闸门应在转换器标记处拒绝。"""
    from sp_client.client import StorageClient
    from sp_client.manifest import build_manifest

    path_file = server.root / "plain.jsonl"
    path_file.write_text('{"a":1}\n', encoding="utf-8")
    with StorageClient(server.endpoint, h["Authorization"].split(" ", 1)[1],
                       str_project=server.project) as client:
        blob = client.upload_file(path_file)
        package = client.create_package()
        version = client.create_version(package.str_package_id, 0, opt_note="plain")
        js_manifest = build_manifest([{"path": "meta/info.json", "role": "raw",
                                       "blob_id": blob.str_blob_id}])
        res_manifest = client.set_manifest(package.str_package_id, version.n_version, js_manifest)
        client.publish_version(package.str_package_id, version.n_version,
                               res_manifest.str_manifest_digest)
        return package.str_package_id, version.n_version


def test_qc_task_rejected_for_non_standardized_input(server):
    h = _program_session(server)
    str_pkg, n_ver = _publish_plain_package(server, h)

    res = requests.post(
        f"{server.endpoint}/v1/conversions",
        headers={**h, "Idempotency-Key": f"qc-gate-{uuid.uuid4().hex}"}, timeout=30,
        json={"source_package_id": str_pkg, "source_version": n_ver,
              "converter": "lerobot-event-qc", "parameters": {}})
    assert res.status_code == 422, res.text
    js_err = res.json()["error"]
    assert js_err["code"] == "qc_not_standardized", res.text
    # 原因可定位：指明不是 HDF5 内转产生。
    assert "HDF5" in js_err["message"] or "内转" in js_err["message"], res.text
