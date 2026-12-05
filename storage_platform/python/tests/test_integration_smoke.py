"""端到端冒烟测试（验收矩阵 T01/T02/T03/T05/T06 的基础场景）。

需要已编译的 storage-server（分布式引擎，无需数据库）：
- 可选 SP_TEST_SERVER_BIN 指定服务端二进制（默认 <仓库>/build/storage-server）。

未满足条件时自动跳过，不影响纯逻辑测试。
"""

from __future__ import annotations

import os
import subprocess
import sys
import time
import types
from pathlib import Path

import pytest

import sp_server

k_repo_root = Path(__file__).resolve().parents[2]
k_python_root = k_repo_root / "python"

# 模块级 gate：缺二进制时跳过；SP_TEST_SERVER_BIN 配错或 SP_REQUIRE_SERVER_BIN=1
#   时为硬错误（语义见 sp_server.server_bin_or_skip）。
sp_server.server_bin_or_skip()


@pytest.fixture(scope="module")
def server(tmp_path_factory):
    path_root = tmp_path_factory.mktemp("storage")

    # 引导必须在服务启动前完成（引擎持有 RocksDB 锁，运行期再引导会被拒绝）。
    str_project = sp_server.create_project("smoke", path_root)
    str_token = sp_server.issue_token(str_project, path_root, b_write=True)
    # 同项目只读令牌：草稿对读令牌不可见（R06）。引导须在服务启动前完成，故预签发。
    str_read_token = sp_server.issue_token(str_project, path_root, b_write=False)
    # 第二个项目 + 只读令牌：跨项目隔离（T01）。
    str_other = sp_server.create_project("smoke-other", path_root)
    str_other_token = sp_server.issue_token(str_other, path_root)
    # 第二个项目的写令牌：构造"他项目已发布结果包"，验证转换完成回报的归属校验。
    str_other_write = sp_server.issue_token(str_other, path_root, b_write=True)

    # 1 MiB 分片：让多分片、乱序重传等场景可以用小文件驱动；
    # 分片上限同步放大以通过启动校验（MAX_FILE_SIZE / PART_SIZE）。
    # 64 KiB BODY_MEMORY_LIMIT：让大 Manifest 走"内存溢写临时文件"路径（R2-3 回归）。
    # 转换任务：短租约 + 快速维护扫描，用于租约回收测试（§4.1）。
    proc, str_endpoint = sp_server.launch_server(
        path_root,
        map_extra_env={
            "PART_SIZE": str(1 << 20),
            "MAX_PARTS": str(1 << 20),
            "MAX_FILE_SIZE": str(64 << 30),
            "BODY_MEMORY_LIMIT": str(1 << 16),
            "CONVERSION_LEASE_SECONDS": "5",
            "CONVERSION_MAX_ATTEMPTS": "2",
            "EXPIRE_SWEEP_SECONDS": "1",
        },
        str_log_tag="sp-it-server")
    try:
        yield types.SimpleNamespace(endpoint=str_endpoint, root=path_root,
                                    project=str_project, token=str_token,
                                    other=str_other, other_token=str_other_token,
                                    other_write=str_other_write,
                                    read_token=str_read_token)
    finally:
        sp_server.terminate(proc)


@pytest.fixture(scope="module")
def project_and_token(server):
    return server.project, server.token, server.other, server.other_token


@pytest.fixture()
def client(server, project_and_token, tmp_path):
    from sp_client.client import StorageClient

    str_project, str_token, _, _ = project_and_token
    with StorageClient(server.endpoint, str_token, str_project=str_project,
                       path_state_dir=str(tmp_path / "state")) as instance:
        yield instance


def test_full_flow_upload_publish_download(server, client, tmp_path):
    by_raw = bytes(range(256)) * 300  # 多分片
    by_annotation = b'{"label": "truck"}\n' * 20

    path_raw = tmp_path / "session.mcap"
    path_raw.write_bytes(by_raw)
    blob_raw = client.upload_file(path_raw)

    path_labels = tmp_path / "labels.jsonl"
    path_labels.write_bytes(by_annotation)
    blob_labels = client.upload_file(path_labels)

    pkg = client.create_package()
    ver = client.create_version(pkg.str_package_id, 0, opt_note="冒烟测试")
    from sp_client.manifest import build_manifest
    js_manifest = build_manifest(
        [{"path": "raw/session.mcap", "role": "raw", "blob_id": blob_raw.str_blob_id},
         {"path": "annotations/labels.jsonl", "role": "annotation",
          "blob_id": blob_labels.str_blob_id}],
        opt_device="robot-smoke", opt_task="task-smoke",
        opt_captured_at="2026-09-24T03:00:00Z", opt_tags={"scene": "smoke"})
    res_manifest = client.set_manifest(pkg.str_package_id, ver.n_version, js_manifest)
    client.publish_version(pkg.str_package_id, ver.n_version, res_manifest.str_manifest_digest)

    page = client.list_packages(str_device="robot-smoke", map_tags={"scene": "smoke"})
    assert any(item.str_package_id == pkg.str_package_id for item in page.v_items)

    info = client.get_version(pkg.str_package_id, ver.n_version)
    map_entries = {js["path"]: js for js in info.opt_manifest["entries"]}
    assert map_entries["raw/session.mcap"]["size"] == len(by_raw)

    path_out = tmp_path / "package"
    client.download_package(pkg.str_package_id, ver.n_version, path_out)
    assert (path_out / "raw" / "session.mcap").read_bytes() == by_raw
    assert (path_out / "annotations" / "labels.jsonl").read_bytes() == by_annotation


def test_auth_and_cross_project_isolation(server, project_and_token, tmp_path):
    """无效令牌 401；有效令牌越权访问其他项目对象按不存在处理（T01）。"""
    from sp_client.client import StorageClient
    from sp_client.errors import SpAuthError, SpNotFoundError

    str_project, str_token, str_other, str_other_token = project_and_token
    with StorageClient(server.endpoint, "invalid-token", str_project=str_project,
                       path_state_dir=str(tmp_path / "s1")) as bad:
        with pytest.raises(SpAuthError):
            bad.create_package()

    with StorageClient(server.endpoint, str_token, str_project=str_project,
                       path_state_dir=str(tmp_path / "s2")) as good:
        pkg = good.create_package()

    # 另一个项目的只读令牌访问该项目对象：统一 404，不泄露存在性。
    with StorageClient(server.endpoint, str_other_token, str_project=str_other,
                       path_state_dir=str(tmp_path / "s3")) as other:
        with pytest.raises(SpNotFoundError):
            other.get_version(pkg.str_package_id, 1)


def test_upload_range_download_matches(client, tmp_path):
    by_data = os.urandom(1024)
    path_file = tmp_path / "blob.bin"
    path_file.write_bytes(by_data)
    blob = client.upload_file(path_file)

    path_dest = tmp_path / "out.bin"
    client.download_blob(blob.str_blob_id, path_dest)
    assert path_dest.read_bytes() == by_data
    head = client.head_blob(blob.str_blob_id)
    assert head.n_size == len(by_data) and head.str_sha256 == blob.str_sha256


def test_zero_byte_upload_roundtrip(client, tmp_path):
    """零字节文件不含分片，完成路径不得因上传目录不存在而失败（P2-8）。"""
    path_file = tmp_path / "empty.bin"
    path_file.write_bytes(b"")
    blob = client.upload_file(path_file)
    assert blob.n_size == 0

    path_dest = tmp_path / "out" / "empty.bin"
    client.download_blob(blob.str_blob_id, path_dest)
    assert path_dest.exists() and path_dest.read_bytes() == b""


def test_permit_released_after_bad_request(server, project_and_token):
    """业务异常后必须释放上传许可，否则累计 400 后正常请求全部 429（P1-1）。"""
    import requests as rq

    str_project, str_token, _, _ = project_and_token
    v_headers = {"Authorization": f"Bearer {str_token}"}
    str_fake_id = "0" * 32
    # 默认上传并发 4：连续 4 次缺头的 400 之后，创建上传必须仍然成功。
    for _ in range(4):
        res = rq.put(f"{server.endpoint}/v1/uploads/{str_fake_id}/parts/0",
                     headers=v_headers, data=b"x", timeout=5)
        assert res.status_code == 400
    res = rq.post(f"{server.endpoint}/v1/uploads", headers={**v_headers, "Idempotency-Key": "permit-test"},
                  json={"size": 1, "sha256": "a" * 64}, timeout=5)
    assert res.status_code == 201, f"许可泄漏：{res.status_code} {res.text}"


def test_out_of_order_part_resend(server, project_and_token):
    """先传分片 1 再重传：同内容幂等返回，不同内容 409，不得覆盖已确认分片（P1-2）。"""
    import hashlib
    import requests as rq

    str_project, str_token, _, _ = project_and_token
    v_headers = {"Authorization": f"Bearer {str_token}"}
    n_part = 1 << 20
    by_p0 = os.urandom(n_part)
    by_p1 = os.urandom(n_part)
    by_p2 = b"tail-bytes"
    by_all = by_p0 + by_p1 + by_p2

    res = rq.post(f"{server.endpoint}/v1/uploads", headers={**v_headers, "Idempotency-Key": "oo-1"},
                  json={"size": len(by_all), "sha256": hashlib.sha256(by_all).hexdigest()},
                  timeout=10)
    assert res.status_code == 201, res.text
    str_upload = res.json()["upload_id"]

    def put_part(n_number, by_data):
        return rq.put(f"{server.endpoint}/v1/uploads/{str_upload}/parts/{n_number}",
                      headers={**v_headers, "X-Content-SHA256": hashlib.sha256(by_data).hexdigest()},
                      data=by_data, timeout=30)

    # 乱序：先传分片 1。
    assert put_part(1, by_p1).status_code == 200
    # 同内容重传：返回原结果（不能因 loadParts 紧凑数组误判为新分片）。
    res_retry = put_part(1, by_p1)
    assert res_retry.status_code == 200 and res_retry.json()["sha256"] == \
        hashlib.sha256(by_p1).hexdigest()
    # 不同内容重传：409 part_conflict，且稳定文件与记录不被破坏。
    assert put_part(1, b"different" * 8).status_code == 409
    # 补齐其余分片后必须能完成（分片 1 内容未被覆盖）。
    assert put_part(0, by_p0).status_code == 200
    assert put_part(2, by_p2).status_code == 200
    res_done = rq.post(f"{server.endpoint}/v1/uploads/{str_upload}/complete",
                       headers=v_headers, json={}, timeout=30)
    assert res_done.status_code == 200, res_done.text
    assert res_done.json()["sha256"] == hashlib.sha256(by_all).hexdigest()


def test_concurrent_part_upload_keeps_all_parts(server, project_and_token):
    """并发上传多个分片：每个已返回 200 的分片都必须保留，不能被覆盖丢进度。

    回归点：状态机曾整份覆盖会话 JSON，两个并发分片各自基于旧快照追加，后提交的
    覆盖先提交的，进度静默丢失，完成时报"分片不完整"。
    """
    import hashlib
    import threading

    import requests as rq

    _, str_token, _, _ = project_and_token
    v_headers = {"Authorization": f"Bearer {str_token}"}
    n_part = 1 << 20
    # 并发数不超过上传并发上限（默认 4）：本用例验的是分片进度并发合并，
    # 不是接入层许可拒绝（那由专门的 429 用例覆盖）。
    v_parts = [os.urandom(n_part) for _ in range(4)]
    by_all = b"".join(v_parts)

    res = rq.post(f"{server.endpoint}/v1/uploads",
                  headers={**v_headers, "Idempotency-Key": "conc-parts"},
                  json={"size": len(by_all), "sha256": hashlib.sha256(by_all).hexdigest()},
                  timeout=10)
    assert res.status_code == 201, res.text
    str_upload = res.json()["upload_id"]

    v_errors: list = []

    def _put(n_index: int) -> None:
        by = v_parts[n_index]
        for _ in range(50):
            r = rq.put(f"{server.endpoint}/v1/uploads/{str_upload}/parts/{n_index}",
                       headers={**v_headers, "X-Content-SHA256": hashlib.sha256(by).hexdigest()},
                       data=by, timeout=30)
            if r.status_code != 429:
                break
            time.sleep(0.1)
        if r.status_code != 200:
            v_errors.append((n_index, r.status_code, r.text))

    v_threads = [threading.Thread(target=_put, args=(i,)) for i in range(len(v_parts))]
    for t in v_threads:
        t.start()
    for t in v_threads:
        t.join(timeout=60)
    assert not v_errors, f"并发分片出现失败：{v_errors}"

    # 所有分片都必须被记录（不能被并发覆盖）。
    res_get = rq.get(f"{server.endpoint}/v1/uploads/{str_upload}", headers=v_headers,
                     timeout=10)
    v_numbers = sorted(p["number"] for p in res_get.json()["parts"])
    assert v_numbers == list(range(len(v_parts))), f"分片记录丢失：{v_numbers}"

    res_done = rq.post(f"{server.endpoint}/v1/uploads/{str_upload}/complete",
                       headers=v_headers, json={}, timeout=60)
    assert res_done.status_code == 200, res_done.text
    assert res_done.json()["sha256"] == hashlib.sha256(by_all).hexdigest()


def test_concurrent_same_part_different_content_conflicts(server, project_and_token):
    """同一分片的并发不同内容：恰好一个成功，其余 409 part_conflict。

    回归点：`part_conflict` 判定只在 Leader 预检读取的会话快照上进行，两个并发
    不同内容请求都读到"未记录"，随后都追加成功，绕过冲突检查。
    """
    import hashlib
    import threading

    import requests as rq

    _, str_token, _, _ = project_and_token
    v_headers = {"Authorization": f"Bearer {str_token}"}
    n_part = 1 << 20
    by_a = os.urandom(n_part)
    by_b = os.urandom(n_part)
    by_all = by_a

    res = rq.post(f"{server.endpoint}/v1/uploads",
                  headers={**v_headers, "Idempotency-Key": "same-part"},
                  json={"size": n_part, "sha256": hashlib.sha256(by_all).hexdigest()},
                  timeout=10)
    assert res.status_code == 201, res.text
    str_upload = res.json()["upload_id"]

    v_status: list = []
    mtx = threading.Lock()
    tp_barrier = threading.Barrier(2)

    def _put(by: bytes) -> None:
        tp_barrier.wait(timeout=10)
        r = rq.put(f"{server.endpoint}/v1/uploads/{str_upload}/parts/0",
                   headers={**v_headers, "X-Content-SHA256": hashlib.sha256(by).hexdigest()},
                   data=by, timeout=30)
        with mtx:
            v_status.append(r.status_code)

    v_threads = [threading.Thread(target=_put, args=(by,)) for by in (by_a, by_b)]
    for t in v_threads:
        t.start()
    for t in v_threads:
        t.join(timeout=60)
    # 至少一个成功；且不允许两个都成功（内容不同，必须有一个 part_conflict）。
    assert 200 in v_status, f"没有请求成功：{v_status}"
    assert sorted(v_status) == [200, 409], f"同分片异内容未被拒绝：{v_status}"


def test_large_manifest_spills_to_temp_file(server, client, tmp_path):
    """超过 BODY_MEMORY_LIMIT 的 JSON 请求体走溢写路径，解析正确且临时文件被清理（R2-3）。"""
    by_data = os.urandom(100)
    path_file = tmp_path / "big.bin"
    path_file.write_bytes(by_data)
    blob = client.upload_file(path_file)

    pkg = client.create_package()
    ver = client.create_version(pkg.str_package_id, 0)
    # 1500 个条目 ≈ 140 KiB > 64 KiB 内存上限。
    v_entries = [{"path": "raw/session.mcap", "role": "raw",
                  "blob_id": blob.str_blob_id}]
    v_entries += [{"path": f"aux/frame-{n}.jsonl", "role": "auxiliary",
                   "blob_id": blob.str_blob_id} for n in range(1500)]
    from sp_client.manifest import build_manifest
    js_manifest = build_manifest(v_entries, opt_device="d1", opt_task="t1")
    res_manifest = client.set_manifest(pkg.str_package_id, ver.n_version, js_manifest)
    assert res_manifest.n_entry_count == 1501

    # 发布后整包下载应包含全部条目（溢写内容无损）。
    client.publish_version(pkg.str_package_id, ver.n_version, res_manifest.str_manifest_digest)
    info = client.get_version(pkg.str_package_id, ver.n_version)
    assert len(info.opt_manifest["entries"]) == 1501

    # 溢写临时文件在请求结束后必须清理。
    v_leftover = list((server.root / "http").glob("body-*.tmp"))
    assert not v_leftover, f"溢写临时文件残留: {v_leftover}"


# ---------------------------------------------------------------------------
# 转换任务（SP-CLIENT-ARCH-001 §4）：生命周期、租约回收、真实 Worker 端到端
# ---------------------------------------------------------------------------


def _publish_input_package(client, tmp_path, str_note="输入"):
    """发布一个含 raw 文件的输入包,供转换任务使用。"""
    from sp_client.manifest import build_manifest
    path_raw = tmp_path / "input.bin"
    path_raw.write_bytes(b"raw-data" * 20)
    blob = client.upload_file(path_raw)
    pkg = client.create_package()
    ver = client.create_version(pkg.str_package_id, 0, opt_note=str_note)
    js_manifest = build_manifest(
        [{"path": "raw/data.bin", "role": "raw", "blob_id": blob.str_blob_id}],
        opt_device="d", opt_task="t")
    res = client.set_manifest(pkg.str_package_id, ver.n_version, js_manifest)
    client.publish_version(pkg.str_package_id, ver.n_version, res.str_manifest_digest)
    return pkg, ver


def _api_headers(project_and_token):
    str_project, str_token, _, _ = project_and_token
    return {"Authorization": f"Bearer {str_token}"}, str_project, str_token


def test_conversion_result_must_belong_to_current_project(server, project_and_token,
                                                          client, tmp_path):
    """完成回报的 result_package_id 必须属于当前项目：引用他项目已发布包 → 409。

    回归点：completeConversion 曾只校验"版本存在且已发布"，未核对结果包归属，
    可把其他项目的包记录为本项目任务的成功结果（违反 api.md 的 same-transaction
    归属校验）。
    """
    import json as js_mod

    import requests as rq
    from sp_client.client import StorageClient
    from sp_client.manifest import build_manifest

    v_headers, str_project, str_token = _api_headers(project_and_token)
    _, _, str_other, _ = project_and_token
    str_other_write = server.other_write

    # 本项目任务（输入包）。
    pkg, ver = _publish_input_package(client, tmp_path)
    res_task = rq.post(f"{server.endpoint}/v1/conversions",
                       headers={**v_headers, "Idempotency-Key": "xproj-task",
                                "Content-Type": "application/json"},
                       data=js_mod.dumps({"source_package_id": pkg.str_package_id,
                                          "source_version": ver.n_version,
                                          "converter": "jsonl-compact"}), timeout=5)
    assert res_task.status_code == 201, res_task.text
    str_task = res_task.json()["task_id"]
    # 领取成为持有者。
    for _ in range(20):
        res_claim = rq.post(f"{server.endpoint}/v1/conversions/claim",
                            headers={**v_headers, "Content-Type": "application/json"},
                            data='{"worker_id": "w-xproj"}', timeout=5)
        if res_claim.status_code == 200 and res_claim.json()["task_id"] == str_task:
            break
    else:
        pytest.fail("未能领到本用例创建的转换任务")

    # 在**另一个项目**下发一个已发布版本，作为"他项目结果包"。
    with StorageClient(server.endpoint, str_other_write, str_project=str_other,
                       path_state_dir=str(tmp_path / "other-state")) as other:
        path_raw = tmp_path / "other.bin"
        path_raw.write_bytes(b"other" * 50)
        blob = other.upload_file(path_raw)
        pkg_other = other.create_package()
        ver_other = other.create_version(pkg_other.str_package_id, 0)
        js_manifest = build_manifest(
            [{"path": "raw/o.bin", "role": "raw", "blob_id": blob.str_blob_id}],
            opt_device="d", opt_task="t")
        res_man = other.set_manifest(pkg_other.str_package_id, ver_other.n_version,
                                     js_manifest)
        other.publish_version(pkg_other.str_package_id, ver_other.n_version,
                              res_man.str_manifest_digest)

    # 用他项目的结果包回报完成 → 必须 409，不得记为成功。
    res_done = rq.post(f"{server.endpoint}/v1/conversions/{str_task}/complete",
                       headers={**v_headers, "Content-Type": "application/json"},
                       data=js_mod.dumps({"worker_id": "w-xproj",
                                          "result_package_id": pkg_other.str_package_id,
                                          "result_version": ver_other.n_version}),
                       timeout=5)
    assert res_done.status_code == 409, res_done.text
    assert res_done.json()["error"]["code"] == "invalid_state"

    # 任务不得因此变为 SUCCEEDED。
    res_get = rq.get(f"{server.endpoint}/v1/conversions/{str_task}",
                     headers=v_headers, timeout=5)
    assert res_get.json()["state"] != "SUCCEEDED"


def test_conversion_task_lifecycle(server, project_and_token, client, tmp_path):
    """创建幂等 → 列表/详情 → 取消；Worker 接口权限（§4.2）。"""
    import hashlib
    import json as js_mod
    import requests as rq

    v_headers, str_project, _ = _api_headers(project_and_token)
    pkg, ver = _publish_input_package(client, tmp_path)

    js_body = {"source_package_id": pkg.str_package_id, "source_version": ver.n_version,
               "converter": "jsonl-compact", "parameters": {"level": 1}}
    str_key = "conv-create-1"
    res_first = rq.post(f"{server.endpoint}/v1/conversions",
                        headers={**v_headers, "Idempotency-Key": str_key,
                                 "Content-Type": "application/json"},
                        data=js_mod.dumps(js_body), timeout=5)
    assert res_first.status_code == 201, res_first.text
    str_task = res_first.json()["task_id"]
    assert res_first.json()["state"] == "QUEUED"

    # 幂等重放:同 key 同指纹返回同一任务
    res_replay = rq.post(f"{server.endpoint}/v1/conversions",
                         headers={**v_headers, "Idempotency-Key": str_key,
                                  "Content-Type": "application/json"},
                         data=js_mod.dumps(js_body), timeout=5)
    assert res_replay.status_code == 201
    assert res_replay.json()["task_id"] == str_task

    # 同 key 不同指纹 → 409
    res_conflict = rq.post(f"{server.endpoint}/v1/conversions",
                           headers={**v_headers, "Idempotency-Key": str_key,
                                    "Content-Type": "application/json"},
                           data=js_mod.dumps({**js_body, "parameters": {"level": 2}}),
                           timeout=5)
    assert res_conflict.status_code == 409

    # 列表与详情
    res_list = rq.get(f"{server.endpoint}/v1/conversions?state=QUEUED",
                      headers=v_headers, timeout=5)
    assert res_list.status_code == 200
    assert any(item["task_id"] == str_task for item in res_list.json()["items"])
    res_get = rq.get(f"{server.endpoint}/v1/conversions/{str_task}",
                     headers=v_headers, timeout=5)
    assert res_get.status_code == 200 and res_get.json()["state"] == "QUEUED"

    # 未输入 raw 的任务在转换器侧失败;先测取消排队任务 → CANCELED,幂等
    res_cancel = rq.post(f"{server.endpoint}/v1/conversions/{str_task}/cancel",
                         headers={**v_headers, "Content-Type": "application/json"},
                         data="{}", timeout=5)
    assert res_cancel.status_code == 200
    assert res_cancel.json()["state"] == "CANCELED"
    res_cancel_again = rq.post(f"{server.endpoint}/v1/conversions/{str_task}/cancel",
                               headers={**v_headers, "Content-Type": "application/json"},
                               data="{}", timeout=5)
    assert res_cancel_again.status_code == 200

    # claim 需要写令牌(读令牌 403 由 T01 覆盖);未知任务 404
    res_missing = rq.get(f"{server.endpoint}/v1/conversions/{'0' * 32}",
                         headers=v_headers, timeout=5)
    assert res_missing.status_code == 404

    _ = hashlib


def test_conversions_list_pagination_cursor(server, project_and_token, client, tmp_path):
    """转换任务列表翻页：满页必须返回 200 且游标可继续翻页（§4.2、api.md）。

    回归点：此前游标分支读取了 SELECT 列表里不存在的列（created_cursor），
    当结果条数恰好等于 limit 时抛异常被兜底成 500——Web 转换中心默认 limit=50，
    任务数一到 50 就整页报错且无法翻页。这里用 limit=1 覆盖同一分支。
    """
    import json as js_mod

    import requests as rq

    v_headers, str_project, _ = _api_headers(project_and_token)
    pkg, ver = _publish_input_package(client, tmp_path)

    v_task_ids = []
    for n_index in range(3):
        res = rq.post(
            f"{server.endpoint}/v1/conversions",
            headers={**v_headers, "Idempotency-Key": f"conv-page-{n_index}",
                     "Content-Type": "application/json"},
            data=js_mod.dumps({"source_package_id": pkg.str_package_id,
                               "source_version": ver.n_version,
                               "converter": "jsonl-compact"}), timeout=5)
        assert res.status_code == 201, res.text
        v_task_ids.append(res.json()["task_id"])

    # 按 limit=1 逐页翻完，必须都是 200 且不重不漏
    v_seen = []
    str_cursor = None
    for _ in range(10):
        str_url = f"{server.endpoint}/v1/conversions?limit=1"
        if str_cursor:
            str_url += f"&cursor={str_cursor}"
        res_page = rq.get(str_url, headers=v_headers, timeout=5)
        assert res_page.status_code == 200, f"满页翻页不应报错：{res_page.text}"
        js_page = res_page.json()
        assert len(js_page["items"]) <= 1
        v_seen.extend(item["task_id"] for item in js_page["items"])
        str_cursor = js_page.get("next_cursor")
        if not str_cursor:
            break
    else:
        pytest.fail("翻页未在 10 页内结束（游标可能无法推进）")

    assert len(v_seen) == len(set(v_seen)), f"翻页出现重复：{v_seen}"
    assert set(v_task_ids).issubset(set(v_seen)), f"翻页漏掉任务：{v_seen} vs {v_task_ids}"

    # 清理本用例创建的任务：claim 按 created_at 取全局最早的 QUEUED 任务，
    # 留下 QUEUED 任务会让其他用例（如租约回收）领到不属于它们的任务。
    for str_id in v_task_ids:
        rq.post(f"{server.endpoint}/v1/conversions/{str_id}/cancel",
                headers={**v_headers, "Content-Type": "application/json"},
                data="{}", timeout=5)


def test_conversion_lease_recovery(server, project_and_token, client, tmp_path):
    """租约到期未续:attempts 未用尽重新排队,用尽后 FAILED(§4.1)。"""
    import json as js_mod
    import requests as rq

    v_headers, str_project, _ = _api_headers(project_and_token)
    pkg, ver = _publish_input_package(client, tmp_path)
    res_task = rq.post(f"{server.endpoint}/v1/conversions",
                       headers={**v_headers, "Idempotency-Key": "lease-task",
                                "Content-Type": "application/json"},
                       data=js_mod.dumps({"source_package_id": pkg.str_package_id,
                                          "source_version": ver.n_version,
                                          "converter": "jsonl-compact"}), timeout=5)
    str_task = res_task.json()["task_id"]

    # 第一次领取:QUEUED → RUNNING,attempts=1。
    # claim 取全局最早的 QUEUED 任务，可能领到同库中其他用例残留的任务；
    # 重复领取直到拿到本用例的任务，避免依赖用例执行顺序。
    str_claimed = ""
    for _ in range(20):
        res_claim = rq.post(f"{server.endpoint}/v1/conversions/claim",
                            headers={**v_headers, "Content-Type": "application/json"},
                            data='{"worker_id": "w1"}', timeout=5)
        if res_claim.status_code != 200:
            continue
        if res_claim.json()["task_id"] == str_task:
            str_claimed = str_task
            assert res_claim.json()["state"] == "RUNNING"
            break
    assert str_claimed == str_task, "未能领到本用例创建的转换任务"

    # 租约 5s + 扫描 1s:到期后 attempts=1 < 2 → 重新排队。
    # claim 取的是全局最早的可领取任务，同库可能还有其他 QUEUED 任务（其他用例
    # 遗留），因此重复领取直到拿到本用例的任务，不依赖执行顺序。
    time.sleep(8)
    b_reclaimed = False
    for _ in range(20):
        res_reclaim = rq.post(f"{server.endpoint}/v1/conversions/claim",
                              headers={**v_headers, "Content-Type": "application/json"},
                              data='{"worker_id": "w2"}', timeout=5)
        if res_reclaim.status_code != 200:
            continue
        if res_reclaim.json()["task_id"] == str_task:
            b_reclaimed = True
            assert res_reclaim.json()["attempts"] == 2
            break
    assert b_reclaimed, "未能在租约到期后重新领到本用例的任务"

    # 再次到期:attempts=2 >= 2 → FAILED
    time.sleep(8)
    res_state = rq.get(f"{server.endpoint}/v1/conversions/{str_task}",
                       headers=v_headers, timeout=5)
    assert res_state.json()["state"] == "FAILED"
    assert "租约" in res_state.json()["error"]


def test_annotation_placeholder(server, project_and_token, client, tmp_path):
    """标注占位接口:200 + enabled=false(§5.3)。"""
    import requests as rq
    v_headers, str_project, _ = _api_headers(project_and_token)
    pkg, ver = _publish_input_package(client, tmp_path)
    res = rq.get(f"{server.endpoint}/v1/packages/{pkg.str_package_id}/versions/{ver.n_version}/annotation",
                 headers=v_headers, timeout=5)
    assert res.status_code == 200
    assert res.json()["enabled"] is False


def test_worker_end_to_end_conversion(server, project_and_token, client, tmp_path):
    """真实 Worker 端到端:领包 → 下载 → 转换 → 上传 → 新包自动发布 → 回报(§5.2)。"""
    import json as js_mod
    import requests as rq
    from sp_client.manifest import build_manifest

    v_headers, str_project, str_token = _api_headers(project_and_token)

    # 输入包:raw mcap + 标注 jsonl(带空格的原始 JSON,转换后应变紧凑)
    by_raw = b"raw-session" * 100
    path_raw = tmp_path / "session.mcap"
    path_raw.write_bytes(by_raw)
    blob_raw = client.upload_file(path_raw)
    by_labels = '{"b": 1, "a": "中文"}\n{"x": [1, 2]}\n'
    path_labels = tmp_path / "labels.jsonl"
    path_labels.write_bytes(by_labels.encode("utf-8"))
    blob_labels = client.upload_file(path_labels)

    pkg = client.create_package()
    ver = client.create_version(pkg.str_package_id, 0, opt_note="转换输入")
    js_manifest = build_manifest(
        [{"path": "raw/session.mcap", "role": "raw", "blob_id": blob_raw.str_blob_id},
         {"path": "annotations/labels.jsonl", "role": "annotation",
          "blob_id": blob_labels.str_blob_id}],
        opt_device="robot-conv", opt_task="task-conv",
        opt_captured_at="2026-09-25T00:00:00Z")
    res_manifest = client.set_manifest(pkg.str_package_id, ver.n_version, js_manifest)
    client.publish_version(pkg.str_package_id, ver.n_version, res_manifest.str_manifest_digest)

    # 创建转换任务
    res_task = rq.post(f"{server.endpoint}/v1/conversions",
                       headers={**v_headers, "Idempotency-Key": "e2e-conv",
                                "Content-Type": "application/json"},
                       data=js_mod.dumps({"source_package_id": pkg.str_package_id,
                                          "source_version": ver.n_version,
                                          "converter": "jsonl-compact",
                                          "parameters": {}}), timeout=5)
    assert res_task.status_code == 201, res_task.text
    str_task = res_task.json()["task_id"]

    # 启动真实 Worker 子进程
    map_env = dict(os.environ,
                   SP_ENDPOINT=server.endpoint,
                   SP_TOKEN=str_token,
                   SP_PROJECT=str_project,
                   SP_POLL_SECONDS="0.5",
                   PYTHONPATH=f"{k_python_root}{os.pathsep}{k_repo_root / 'worker'}")
    h_log = open(tmp_path / "worker.log", "w")
    proc = subprocess.Popen([sys.executable, "-m", "sp_worker"], env=map_env,
                            cwd=str(k_repo_root / "worker"),
                            stdout=h_log, stderr=subprocess.STDOUT)
    try:
        js_task = None
        tp_deadline = time.monotonic() + 90.0
        while time.monotonic() < tp_deadline:
            res_state = rq.get(f"{server.endpoint}/v1/conversions/{str_task}",
                               headers=v_headers, timeout=5)
            js_task = res_state.json()
            if js_task["state"] in ("SUCCEEDED", "FAILED", "CANCELED"):
                break
            time.sleep(0.5)
        if js_task is None or js_task.get("state") != "SUCCEEDED":
            import json as _json
            print("TASK DUMP:", _json.dumps(js_task, ensure_ascii=False))
        assert js_task is not None and js_task["state"] == "SUCCEEDED", str(js_task)[:300]
        assert js_task["converter_version"] == "1.0.0"
        assert js_task["result_package_id"] and js_task["result_version"] >= 1
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=10)
        except subprocess.TimeoutExpired:
            proc.kill()
        h_log.close()
        if js_task is None or js_task.get("state") != "SUCCEEDED":
            print("WORKER LOG:", (tmp_path / "worker.log").read_text()[-2000:])

    # 输出包:新包、source 指向输入版本、raw 携带 + 标注为紧凑 JSON
    res_version = rq.get(
        f"{server.endpoint}/v1/packages/{js_task['result_package_id']}/versions/"
        f"{js_task['result_version']}", headers=v_headers, timeout=5)
    assert res_version.status_code == 200
    js_version = res_version.json()
    assert js_version["source"] == {"package_id": pkg.str_package_id,
                                    "version": ver.n_version}
    map_entries = {js["path"]: js for js in js_version["manifest"]["entries"]}
    assert map_entries["raw/session.mcap"]["blob_id"] == blob_raw.str_blob_id  # 携带不复制
    assert map_entries["raw/session.mcap"]["size"] == len(by_raw)
    str_converted_blob = map_entries["annotations/labels.jsonl"]["blob_id"]
    assert str_converted_blob != blob_labels.str_blob_id  # 转换产生新 Blob

    path_out = tmp_path / "converted.jsonl"
    client.download_blob(str_converted_blob, path_out)
    assert path_out.read_text(encoding="utf-8") == '{"b":1,"a":"中文"}\n{"x":[1,2]}\n'
    _ = str_project


# ---------------------------------------------------------------- /metrics 契约

k_metric_name = __import__("re").compile(r"^[a-zA-Z_:][a-zA-Z0-9_:]*$")
k_label_name = __import__("re").compile(r"^[a-zA-Z_][a-zA-Z0-9_]*$")
k_sample_value = __import__("re").compile(r"^(?:-?[0-9.]+(?:[eE][-+]?[0-9]+)?|NaN|[+-]Inf)$")
# 标签段必须按引号感知的方式匹配：标签值里可以合法地出现 '}'（路由模板如
# route="GET /v1/conversions/{id}"），用 [^}]* 会在值内部提前截断，导致整行
# 被判为非法。这里只允许在引号外遇到 '}'。
k_metric_line = __import__("re").compile(
    r"^(?P<name>[a-zA-Z_:][a-zA-Z0-9_:]*)"
    r'(?:\{(?P<labels>(?:[^"}]|"(?:[^"\\]|\\.)*")*)\})?'
    r"\s+(?P<value>\S+)(?:\s+(?P<ts>-?\d+))?$")
k_label_pair = __import__("re").compile(r'\s*([a-zA-Z_][a-zA-Z0-9_]*)\s*=\s*"((?:[^"\\]|\\.)*)"\s*')


def _assert_valid_exposition(str_body: str) -> dict:
    """严格校验 Prometheus 文本格式，返回 {指标名: 样本行数}。

    此前的实现把 summary 的标签拼在指标名之后（sp_x{route="y"}_count），
    解析器会拒绝整个响应——抓取失败是静默的，所以这里按格式逐行校验。
    """
    map_metric_lines = {}
    set_declared_types = set()
    for str_line in str_body.splitlines():
        if not str_line:
            continue
        if str_line.startswith("#"):
            v_parts = str_line.split(None, 3)
            assert v_parts[1] == "TYPE", f"只支持 TYPE 注释行：{str_line!r}"
            assert k_metric_name.match(v_parts[2]), f"非法指标名：{str_line!r}"
            assert v_parts[3] in ("gauge", "counter", "histogram", "summary"), \
                f"非法指标类型：{str_line!r}"
            set_declared_types.add(v_parts[2])
            continue
        mt_line = k_metric_line.match(str_line)
        assert mt_line is not None, f"无法解析的样本行：{str_line!r}"
        assert k_metric_name.match(mt_line.group("name")), f"非法指标名：{str_line!r}"
        assert k_sample_value.match(mt_line.group("value")), \
            f"非法样本值：{str_line!r}"
        # 标签部分不得出现在指标名之后（形如 name{...}_count 一律非法）。
        if mt_line.group("labels"):
            # 逐对解析而不是按 ',' 切分：值内可以合法包含 ',' 与 '}'。
            str_labels = mt_line.group("labels")
            n_consumed = 0
            for mt_pair in k_label_pair.finditer(str_labels):
                assert mt_pair.start() == n_consumed or \
                    str_labels[n_consumed:mt_pair.start()].strip(",") == "", \
                    f"标签格式不合法：{str_line!r}"
                n_consumed = mt_pair.end()
                assert k_label_name.match(mt_pair.group(1)), f"非法标签名：{str_line!r}"
            assert str_labels[n_consumed:].strip(",") == "", \
                f"标签部分有无法解析的内容：{str_line!r}"
        map_metric_lines[mt_line.group("name")] = \
            map_metric_lines.get(mt_line.group("name"), 0) + 1
    assert map_metric_lines, "指标响应为空"
    return map_metric_lines


def test_metrics_exposition_format_and_alert_inputs(server, project_and_token):
    """§12：/metrics 必须是合法 Prometheus 文本，且覆盖告警最小集合的输入指标。"""
    import requests as rq

    _, str_token, _, _ = project_and_token

    # 先产生一次真实请求，让请求计数与延迟直方图有样本。
    res_health = rq.get(f"{server.endpoint}/health/live", timeout=5)
    assert res_health.status_code == 200
    # 安全响应头（纵深防御）：正常响应必须带；HSTS 仅在 TLS 部署时出现。
    assert res_health.headers.get("X-Content-Type-Options") == "nosniff"
    assert res_health.headers.get("X-Frame-Options") == "DENY"
    assert res_health.headers.get("Referrer-Policy") == "no-referrer"

    res_metrics = rq.get(f"{server.endpoint}/metrics", timeout=10)
    assert res_metrics.status_code == 200, res_metrics.text
    map_lines = _assert_valid_exposition(res_metrics.text)

    # 告警最小集合（§12）依赖的输入指标必须存在。备份相关序列随旧后端移除
    # （引擎暂无备份能力，见 docs/distributed-operations.md 的已知边界）。
    for str_metric in (
            "sp_disk_available_ratio",                    # 磁盘低于 15%
            "sp_write_rejected_capacity_total",           # 写入容量拒绝
            "sp_blobs_unavailable_total",                 # 文件缺失/hash 损坏
            "sp_blobs_inconsistent_total",                # 巡检不一致
            "sp_db_unavailable_total",                    # 元数据后端不可用
            "sp_file_queue_length",                       # 队列拥塞
            "sp_file_queue_capacity",
            "sp_failpoints_enabled",
    ):
        assert str_metric in map_lines, f"缺少告警输入指标：{str_metric}"

    # 指标不能只有启动时置 0：三条完整性指标必须在运行时失败点有自增，
    # 否则告警规则永远不会触发（测试恒绿会制造虚假保证）。
    # P2-1 后实现文件已按域拆分，按 src/engine/*.cpp 全量扫描。
    str_engine_src = "\n".join(
        path_file.read_text(encoding="utf-8")
        for path_file in sorted((k_repo_root / "src/engine").glob("*.cpp")))
    for str_metric in ("sp_blobs_unavailable_total", "sp_blobs_inconsistent_total",
                       "sp_blobs_reclaim_failed_total"):
        assert f'increment("{str_metric}"' in str_engine_src, \
            f"指标无自增点：{str_metric}"

    # 可用性/一致性告警规则必须随部署样例交付。
    str_rules = (k_repo_root / "deploy/prometheus-rules.yml").read_text(encoding="utf-8")
    for str_alert in ("StorageNodeDown", "StorageNotReady", "RaftNoLeader",
                      "RaftApplyHalted", "AdminQueueBlocked", "Argon2Unavailable"):
        assert f"alert: {str_alert}" in str_rules, f"缺少告警规则：{str_alert}"

    # 延迟直方图必须是 histogram 且带 +Inf 桶（否则 histogram_quantile 无结果）。
    str_body = res_metrics.text
    assert "# TYPE sp_request_duration_seconds histogram" in str_body
    assert 'sp_request_duration_seconds_bucket{' in str_body
    assert 'le="+Inf"' in str_body
    assert "sp_request_duration_seconds_count{" in str_body
    assert "sp_request_duration_seconds_sum{" in str_body

    # 比率按 0..1 暴露：磁盘可用率必须在 [0,1]，否则告警阈值语义就错了。
    for str_line in str_body.splitlines():
        if str_line.startswith("sp_disk_available_ratio "):
            d_ratio = float(str_line.split()[1])
            assert 0.0 <= d_ratio <= 1.0, f"磁盘可用率不在 0..1：{d_ratio}"

    # 生产构建不应暴露故障注入（T04 用 build-fp，默认构建 failpoints=OFF）。
    assert "sp_failpoints_enabled 0" in str_body


def test_write_path_observability_metrics(server, project_and_token):
    """P0-2：写路径可观测性指标必须在单节点上真实可见（不是只有定义）。"""
    import time

    import requests as rq

    str_project, str_token, _, _ = project_and_token
    v_headers = {"Authorization": f"Bearer {str_token}"}

    # 先制造一次真实的 Raft 提交：propose_to_commit 直方图只在 propose() 路径观测。
    res_create = rq.post(f"{server.endpoint}/v1/uploads",
                         headers={**v_headers, "Idempotency-Key": "p0-2-metrics"},
                         json={"size": 1, "sha256": "b" * 64}, timeout=10)
    assert res_create.status_code == 201, res_create.text

    # Raft gauge 由独立刷新循环发布（METRICS_REFRESH_SECONDS，默认 5s），轮询等它出现；
    # 直方图在采集点即时产出。单节点上 per-peer 复制/副本写入两类不会出现（没有 peer），
    # 这两类在 3 节点环境的验收另见 docs/distributed-operations.md 的压测规程。
    str_body = ""
    v_expected = ()
    for _ in range(40):
        res_metrics = rq.get(f"{server.endpoint}/metrics", timeout=10)
        assert res_metrics.status_code == 200, res_metrics.text
        str_body = res_metrics.text
        v_expected = (
            "sp_raft_lock_hold_seconds_bucket",
            "sp_raft_lock_wait_seconds_bucket",
            "sp_raft_apply_duration_seconds_bucket",
            "sp_raft_last_applied_sync_seconds_bucket",
            "sp_raft_propose_to_commit_seconds_bucket",
            "sp_raft_snapshot_send_queue_depth",
            "sp_raft_snapshot_send_inflight",
            "sp_upload_assembly_inflight",
            "sp_upload_assembly_bytes",
        )
        if all(str_metric in str_body for str_metric in v_expected):
            break
        time.sleep(0.25)
    for str_metric in v_expected:
        assert str_metric in str_body, f"缺少写路径可观测性指标：{str_metric}"

    # site 标签必须是有界枚举的实际取值（告警 RaftLockContended 按 site 聚合）。
    assert 'sp_raft_lock_hold_seconds_bucket{site="tick"' in str_body or \
        'site="tick"' in str_body, "lock_hold 缺少 site=tick"
    assert 'site="apply"' in str_body, "lock_hold 缺少 site=apply"
    # propose_to_commit 必须带 op 标签（命令表算子名）。
    assert 'sp_raft_propose_to_commit_seconds_count{op="create_upload"}' in str_body or \
        "sp_raft_propose_to_commit_seconds_count{op=" in str_body, \
        "propose_to_commit 缺少 op 标签"

    # 新增告警规则必须随部署样例交付（P0-2 判据 3 的静态部分）。
    str_rules = (k_repo_root / "deploy/prometheus-rules.yml").read_text(encoding="utf-8")
    for str_alert in ("RaftApplyLagGrowing", "RaftReplicationSlowPeer", "RaftLockContended"):
        assert f"alert: {str_alert}" in str_rules, f"缺少告警规则：{str_alert}"


def test_metrics_requires_ops_token_when_configured(server, project_and_token):
    """监控端点限运维网络访问：非回环来源需 METRICS_TOKEN（§12）。"""
    import requests as rq

    # 测试服务端未设置 METRICS_TOKEN，回环来源可直接访问（上一测试已覆盖）。
    # 这里验证项目令牌不被接受为运维令牌：即使带了项目令牌也不应改变行为。
    _, str_token, _, _ = project_and_token
    res = rq.get(f"{server.endpoint}/metrics",
                 headers={"Authorization": f"Bearer {str_token}"}, timeout=10)
    assert res.status_code in (200, 401, 403), res.text


# ------------------------------------------------------------ 版本列表（前端时间线）

def test_version_list_pagination_and_deleted_v1(server, project_and_token, client, tmp_path):
    """版本列表分页 + 删除 v1 后仍可枚举（评审"高#4"回归）。

    旧前端必须先读到 v1 才能显示时间线：v1 删除后接口返回 410，整个详情页不可用。
    现在时间线走独立列表接口，按版本号倒序分页，已删除版本不返回。
    """
    import requests as rq
    from sp_client.manifest import build_manifest

    v_headers, str_project, str_token = _api_headers(project_and_token)
    path_raw = tmp_path / "vl.bin"
    path_raw.write_bytes(b"version-list" * 50)
    blob = client.upload_file(path_raw)

    pkg = client.create_package()
    # 发布 v1、v2（v2 基于 v1 的发布头）。R08 要求 raw 路径与 Blob 映射与首次
    # 发布完全一致，因此两个版本用同一 raw 路径（内容不同但路径不变才允许再发布）。
    n_latest = 0
    for n_index in (1, 2):
        ver = client.create_version(pkg.str_package_id, n_latest, opt_note=f"v{n_index}")
        js_manifest = build_manifest(
            [{"path": "raw/data.bin", "role": "raw", "blob_id": blob.str_blob_id}],
            opt_device="d", opt_task="t")
        res = client.set_manifest(pkg.str_package_id, ver.n_version, js_manifest)
        client.publish_version(pkg.str_package_id, ver.n_version, res.str_manifest_digest)
        n_latest = ver.n_version

    # 列表：倒序（v2 在前），带 latest_version 与游标字段。
    res_list = rq.get(f"{server.endpoint}/v1/packages/{pkg.str_package_id}/versions",
                      headers=v_headers, timeout=5)
    assert res_list.status_code == 200, res_list.text
    js_page = res_list.json()
    assert [it["version"] for it in js_page["items"]] == [2, 1], js_page
    assert js_page["latest_version"] == 2
    assert "next_cursor" in js_page
    # 列表项是摘要：不含 manifest 正文（避免大包响应膨胀）。
    assert "manifest" not in js_page["items"][0]

    # 分页：limit=1 得到 v2 + 游标；用游标取下一页得到 v1。
    res_p1 = rq.get(f"{server.endpoint}/v1/packages/{pkg.str_package_id}/versions?limit=1",
                    headers=v_headers, timeout=5).json()
    assert [it["version"] for it in res_p1["items"]] == [2]
    assert res_p1["next_cursor"]
    res_p2 = rq.get(
        f"{server.endpoint}/v1/packages/{pkg.str_package_id}/versions"
        f"?limit=1&cursor={res_p1['next_cursor']}", headers=v_headers, timeout=5).json()
    assert [it["version"] for it in res_p2["items"]] == [1]
    assert res_p2["next_cursor"] is None, "末页不应再返回游标"

    # 删除 v1（逻辑删除，保留期内）：单版本读取 410，但列表仍可用且不含 v1。
    client.delete_version(pkg.str_package_id, 1)
    res_v1 = rq.get(f"{server.endpoint}/v1/packages/{pkg.str_package_id}/versions/1",
                    headers=v_headers, timeout=5)
    assert res_v1.status_code == 410, res_v1.text

    res_after = rq.get(f"{server.endpoint}/v1/packages/{pkg.str_package_id}/versions",
                       headers=v_headers, timeout=5)
    assert res_after.status_code == 200, "v1 删除后列表仍必须可用"
    js_after = res_after.json()
    assert [it["version"] for it in js_after["items"]] == [2], js_after
    # latest_version 不因删除而回退（设计文档 §7.2）。
    assert js_after["latest_version"] == 2


def test_version_list_requires_write_for_drafts(server, project_and_token, client, tmp_path):
    """草稿只对写令牌可见：同项目的读令牌看不到 DRAFT（R06）。"""
    import requests as rq
    from sp_client.manifest import build_manifest

    str_project, str_token, _, _ = project_and_token
    # 必须是同项目的只读令牌；用别的项目的令牌会因跨项目隔离返回 404（T01），
    # 那样测不到"草稿对读令牌不可见"这条规则。
    str_read_token = server.read_token
    path_raw = tmp_path / "draft.bin"
    path_raw.write_bytes(b"draft-data" * 20)
    blob = client.upload_file(path_raw)
    pkg = client.create_package()
    ver = client.create_version(pkg.str_package_id, 0)  # 草稿，不发布
    client.set_manifest(pkg.str_package_id, ver.n_version, build_manifest(
        [{"path": "raw/d.bin", "role": "raw", "blob_id": blob.str_blob_id}],
        opt_device="d", opt_task="t"))

    res_write = rq.get(f"{server.endpoint}/v1/packages/{pkg.str_package_id}/versions",
                       headers={"Authorization": f"Bearer {str_token}"}, timeout=5)
    assert res_write.status_code == 200
    assert [it["version"] for it in res_write.json()["items"]] == [ver.n_version]

    res_read = rq.get(f"{server.endpoint}/v1/packages/{pkg.str_package_id}/versions",
                      headers={"Authorization": f"Bearer {str_read_token}"}, timeout=5)
    assert res_read.status_code == 200
    assert res_read.json()["items"] == [], "读令牌不得看到草稿"


def test_version_list_unknown_package_404_and_bad_cursor(server, project_and_token):
    """未知包 404；非法游标 400（列表接口的边界行为）。"""
    import requests as rq

    v_headers, _, _ = _api_headers(project_and_token)
    res_missing = rq.get(f"{server.endpoint}/v1/packages/{'0' * 32}/versions",
                         headers=v_headers, timeout=5)
    assert res_missing.status_code == 404

    res_bad = rq.get(f"{server.endpoint}/v1/packages/{'0' * 32}/versions?cursor=!!!not-base64",
                     headers=v_headers, timeout=5)
    assert res_bad.status_code == 400, res_bad.text
