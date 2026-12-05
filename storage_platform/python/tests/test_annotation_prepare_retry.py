"""预览准备幂等键的**按尝试**作用域（缺陷回归）。

回归点：Web 的"重试准备"发的是固定幂等键 `web-annot-prep-<包>-<版本>`。转换
失败之后重试会命中上一次的幂等缓存，返回旧任务、永不真正重试（用户看到"重试
无效"）。修复后服务端把工作区的"下一次尝试序号"并进有效键：同一次尝试内的
并发准备仍然幂等（只拿到同一个任务），FAILED 之后的重试必须创建新任务。
"""

from __future__ import annotations

import json
import sys
import time
import types
from pathlib import Path

import pytest
import requests

k_tests_root = Path(__file__).resolve().parent
if str(k_tests_root) not in sys.path:
    sys.path.insert(0, str(k_tests_root))

import sp_server  # noqa: E402
from test_annotation_smoke import _publish_v3_source  # noqa: E402
k_username = "retry-user"
k_password = "prepare-retry-pw-01"

# 模块级 gate：缺二进制时跳过；SP_TEST_SERVER_BIN 配错或 SP_REQUIRE_SERVER_BIN=1
#   时为硬错误（语义见 sp_server.server_bin_or_skip）。
sp_server.server_bin_or_skip()


@pytest.fixture(scope="module")
def server(tmp_path_factory):
    path_root = tmp_path_factory.mktemp("prepare-retry")
    str_project = sp_server.bootstrap_project("prepare-retry", path_root)
    sp_server.bootstrap_user(k_username, k_password, [(str_project, True)], path_root)
    proc, str_endpoint = sp_server.launch_distributed_server(
        path_root, str_log_tag="sp-prepare-retry")
    try:
        yield types.SimpleNamespace(endpoint=str_endpoint, root=path_root, project=str_project)
    finally:
        sp_server.terminate(proc)


def _session(server) -> dict:
    res = requests.post(f"{server.endpoint}/v1/auth/login", timeout=30,
                        json={"username": k_username, "password": k_password,
                              "client": "program"})
    assert res.status_code == 200, res.text
    str_session = res.json()["session_token"]
    res_project = requests.post(
        f"{server.endpoint}/v1/auth/project", timeout=30,
        headers={"Authorization": f"Bearer {str_session}"},
        json={"project_id": server.project})
    assert res_project.status_code == 200, res_project.text
    return {"Authorization": f"Bearer {str_session}"}


def test_prepare_retry_after_failure_creates_new_task(server):
    h = _session(server)
    str_pkg, n_version = _publish_v3_source(server, h)
    str_url = (f"{server.endpoint}/v1/packages/{str_pkg}/versions/{n_version}/annotation/prepare")
    # Web 端就是这样发固定键的（web/src/api/client.ts）。
    str_key = f"web-annot-prep-{str_pkg}-{n_version}"

    # 1) 首次准备：创建任务。
    res_first = requests.post(str_url, headers={**h, "Idempotency-Key": str_key}, json={},
                              timeout=30)
    assert res_first.status_code == 202, res_first.text
    str_task1 = res_first.json().get("task_id")
    assert str_task1, res_first.text
    assert res_first.json().get("state") == "QUEUED", res_first.text

    # 2) 同一次尝试内重复准备：仍然复用同一个任务（幂等的本意，不能被破坏）。
    res_again = requests.post(str_url, headers={**h, "Idempotency-Key": str_key}, json={},
                              timeout=30)
    assert res_again.status_code == 202, res_again.text
    assert res_again.json().get("task_id") == str_task1, (
        f"同一次尝试内的重复准备应复用任务 {str_task1}，实际 {res_again.text}")

    # 3) 让转换任务失败（公开 Worker 接口）。
    res_claim = requests.post(f"{server.endpoint}/v1/conversions/claim", headers=h,
                              json={"worker_id": "retry-worker"}, timeout=30)
    assert res_claim.status_code == 200, res_claim.text
    res_fail = requests.post(f"{server.endpoint}/v1/conversions/{str_task1}/fail", headers=h,
                             json={"worker_id": "retry-worker", "error": "converter exploded"},
                             timeout=30)
    assert res_fail.status_code == 200, res_fail.text

    # 4) 能力查询触发的懒状态机把工作区推进为 FAILED。
    def preparation_state() -> str:
        res = requests.get(
            f"{server.endpoint}/v1/packages/{str_pkg}/versions/{n_version}/annotation",
            headers=h, timeout=30)
        assert res.status_code == 200, res.text
        return (res.json().get("preparation") or {}).get("state") or ""

    tp_deadline = time.monotonic() + 30
    while time.monotonic() < tp_deadline and preparation_state() != "FAILED":
        time.sleep(0.5)
    assert preparation_state() == "FAILED", "转换任务失败后工作区应推进为 FAILED"

    # 5) 用**同一个**固定幂等键重试：必须创建新任务（修复前返回缓存里的旧任务）。
    res_retry = requests.post(str_url, headers={**h, "Idempotency-Key": str_key}, json={},
                              timeout=30)
    assert res_retry.status_code == 202, res_retry.text
    js_retry = res_retry.json()
    assert js_retry.get("task_id"), res_retry.text
    assert js_retry["task_id"] != str_task1, (
        f"FAILED 之后重试必须创建新任务，却仍返回旧任务 {str_task1}（幂等键未随尝试递增）")

def _publish_v3_source_with_blobs(server, h):
    """上传一份 v3 形状数据集并发布首版；返回 (package_id, version, entries)。"""
    from sp_client.client import StorageClient
    from sp_client.manifest import build_manifest

    with StorageClient(server.endpoint, h["Authorization"].split(" ", 1)[1],
                       str_project=server.project) as client:
        v_entries = []
        for str_path, by_data in {
            "ds/meta/info.json": json.dumps({
                "codebase_version": "v3.0", "fps": 30,
                "features": {"observation.images.cam0": {"dtype": "video"}}}).encode(),
            "ds/meta/episodes/chunk-000/file-000.parquet": b"episodes-parquet",
            "ds/data/chunk-000/file-000.parquet": b"data-parquet",
            "ds/videos/cam0/chunk-000/file-000.mp4": b"\x00\x00\x00\x18ftypmp42video",
        }.items():
            path_tmp = server.root / "upload-tmp"
            path_tmp.mkdir(exist_ok=True)
            path_file = path_tmp / Path(str_path).name
            path_file.write_bytes(by_data)
            blob = client.upload_file(path_file)
            v_entries.append({"path": str_path, "role": "raw", "blob_id": blob.str_blob_id})
        v_entries, js_tags, js_source = sp_server.derive_materials(client, v_entries)
        pkg = client.create_package()
        ver = client.create_version(pkg.str_package_id, 0, opt_note="annot source",
                                    opt_source=js_source)
        js_manifest = build_manifest(v_entries, opt_device="robot-annot", opt_task="task-annot",
                                     opt_captured_at="2026-09-24T03:00:00Z",
                                     opt_tags=js_tags)
        res = client.set_manifest(pkg.str_package_id, ver.n_version, js_manifest)
        client.publish_version(pkg.str_package_id, ver.n_version, res.str_manifest_digest)
        return pkg.str_package_id, ver.n_version, v_entries


def _publish_additional_version(server, h, str_pkg, n_expected_parent, v_entries):
    """在同一包上再发一版，复用同一份 raw 映射（指纹不变）。返回新版本号。"""
    from sp_client.client import StorageClient
    from sp_client.manifest import build_manifest

    with StorageClient(server.endpoint, h["Authorization"].split(" ", 1)[1],
                       str_project=server.project) as client:
        v_entries, js_tags, js_source = sp_server.derive_materials(client, v_entries)
        ver = client.create_version(str_pkg, n_expected_parent, opt_note="annot source v2",
                                    opt_source=js_source)
        js_manifest = build_manifest(v_entries, opt_device="robot-annot", opt_task="task-annot",
                                     opt_captured_at="2026-09-24T03:00:00Z", opt_tags=js_tags)
        res = client.set_manifest(str_pkg, ver.n_version, js_manifest)
        client.publish_version(str_pkg, ver.n_version, res.str_manifest_digest)
        return ver.n_version


def test_retry_keeps_first_source_version(server):
    """来源版本首次准备时固定、此后不再改写（标注设计 §3.1；已知差异 7）。

    同一工作区换一个版本再次准备时，`source_version` 必须保持首次准备的值。
    """
    h = _session(server)
    str_pkg, n_ver1, v_entries = _publish_v3_source_with_blobs(server, h)
    res1 = requests.post(
        f"{server.endpoint}/v1/packages/{str_pkg}/versions/{n_ver1}/annotation/prepare",
        headers={**h, "Idempotency-Key": f"ws-first-{str_pkg}"}, json={}, timeout=30)
    assert res1.status_code == 202, res1.text

    n_ver2 = _publish_additional_version(server, h, str_pkg, n_ver1, v_entries)
    assert n_ver2 == n_ver1 + 1
    res2 = requests.post(
        f"{server.endpoint}/v1/packages/{str_pkg}/versions/{n_ver2}/annotation/prepare",
        headers={**h, "Idempotency-Key": f"ws-second-{str_pkg}"}, json={}, timeout=30)
    assert res2.status_code == 202, res2.text

    js_cap = requests.get(
        f"{server.endpoint}/v1/packages/{str_pkg}/versions/{n_ver2}/annotation",
        headers=h, timeout=30).json()
    assert js_cap["source_version"] == n_ver1, (
        f"来源版本被重试改写：{js_cap['source_version']} != {n_ver1}")


def test_idempotency_key_is_scoped_per_package(server):
    """幂等键按"操作 + 资源"分域（标注设计已知差异 2）。

    两个不同源包复用同一个客户端幂等键时，第二个包必须真的创建自己的准备任务，
    而不是回放第一个包的结果。
    """
    h = _session(server)
    str_pkg_a, n_ver_a, _ = _publish_v3_source_with_blobs(server, h)
    str_key = "same-client-key"
    res_a = requests.post(
        f"{server.endpoint}/v1/packages/{str_pkg_a}/versions/{n_ver_a}/annotation/prepare",
        headers={**h, "Idempotency-Key": str_key}, json={}, timeout=30)
    assert res_a.status_code == 202, res_a.text
    str_task_a = res_a.json()["task_id"]

    str_pkg_b, n_ver_b, _ = _publish_v3_source_with_blobs(server, h)
    res_b = requests.post(
        f"{server.endpoint}/v1/packages/{str_pkg_b}/versions/{n_ver_b}/annotation/prepare",
        headers={**h, "Idempotency-Key": str_key}, json={}, timeout=30)
    assert res_b.status_code == 202, res_b.text
    assert res_b.json()["task_id"] != str_task_a, (
        "不同源包共用同一客户端幂等键时应各自创建任务，而不是回放另一个包的结果")
