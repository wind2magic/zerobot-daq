"""distributed 后端端到端冒烟：用真实 SDK 连接 Raft+RocksDB 引擎。

验证 store-design §7 的兼容层承诺——同一 SDK、同一 HTTP 契约。
只需已编译的 storage-server，不需要任何外部数据库：
项目经 bootstrap 子命令写入引擎状态机，账号经 bootstrap-user 创建（首个管理员
只在服务停止时创建，见 docs/ui-username-password-auth-design.md §7）。

仅需已编译的 storage-server；缺失时整体跳过。
"""

from __future__ import annotations

import subprocess
import sys
import types
from pathlib import Path

import pytest

import sp_server

k_repo_root = Path(__file__).resolve().parents[2]
k_python_root = k_repo_root / "python"

# 测试口令：仅测试用。
k_password = "dist-smoke-password-01"

# 模块级 gate：缺二进制时跳过；SP_TEST_SERVER_BIN 配错或 SP_REQUIRE_SERVER_BIN=1
#   时为硬错误（语义见 sp_server.server_bin_or_skip）。
sp_server.server_bin_or_skip()


@pytest.fixture(scope="module")
def server(tmp_path_factory):
    path_root = tmp_path_factory.mktemp("dist-storage")
    # 引导先于启动服务端：引导子命令直接打开引擎 RocksDB，而服务端运行期间
    # 持有该库的 LOCK，同目录再开会被拒绝。
    str_project = sp_server.bootstrap_project("dist-smoke", path_root)
    str_other = sp_server.bootstrap_project("dist-smoke-other", path_root)
    # 两个账号：alice 对主项目可写；bob 只对另一项目只读（跨项目隔离）。
    sp_server.bootstrap_user("alice", k_password, [(str_project, True)], path_root)
    sp_server.bootstrap_user("bobby", k_password, [(str_other, False)], path_root)
    proc, str_endpoint = sp_server.launch_distributed_server(
        path_root,
        map_extra_env={
            "PART_SIZE": str(1 << 20),
            "MAX_PARTS": str(1 << 20),
            "MAX_FILE_SIZE": str(64 << 30),
        },
        str_log_tag="sp-dist-server")
    try:
        yield types.SimpleNamespace(endpoint=str_endpoint, root=path_root,
                                    project=str_project, other=str_other,
                                    password=k_password)
    finally:
        sp_server.terminate(proc)


@pytest.fixture()
def client(server, tmp_path):
    from sp_client.client import StorageClient

    with StorageClient(server.endpoint, path_state_dir=str(tmp_path / "state")) as instance:
        instance.login("alice", server.password)
        instance.select_project(server.project)
        yield instance


def test_distributed_full_flow_upload_publish_download(server, client, tmp_path):
    """SDK 在 distributed 后端跑通登录→上传→清单→发布→检索→下载全链路。"""
    by_raw = bytes(range(256)) * 300
    by_annotation = b'{"label": "truck"}\n' * 20

    path_raw = tmp_path / "session.mcap"
    path_raw.write_bytes(by_raw)
    blob_raw = client.upload_file(path_raw)

    path_labels = tmp_path / "labels.jsonl"
    path_labels.write_bytes(by_annotation)
    blob_labels = client.upload_file(path_labels)

    pkg = client.create_package()
    ver = client.create_version(pkg.str_package_id, 0, opt_note="distributed 冒烟")
    from sp_client.manifest import build_manifest
    js_manifest = build_manifest(
        [{"path": "raw/session.mcap", "role": "raw", "blob_id": blob_raw.str_blob_id},
         {"path": "annotations/labels.jsonl", "role": "annotation",
          "blob_id": blob_labels.str_blob_id}],
        opt_device="robot-dist", opt_task="task-dist",
        opt_captured_at="2026-09-24T03:00:00Z", opt_tags={"scene": "dist"})
    res_manifest = client.set_manifest(pkg.str_package_id, ver.n_version, js_manifest)
    client.publish_version(pkg.str_package_id, ver.n_version, res_manifest.str_manifest_digest)

    page = client.list_packages(str_device="robot-dist", map_tags={"scene": "dist"})
    assert any(item.str_package_id == pkg.str_package_id for item in page.v_items)

    info = client.get_version(pkg.str_package_id, ver.n_version)
    map_entries = {js["path"]: js for js in info.opt_manifest["entries"]}
    assert map_entries["raw/session.mcap"]["size"] == len(by_raw)

    path_out = tmp_path / "package"
    client.download_package(pkg.str_package_id, ver.n_version, path_out)
    assert (path_out / "raw" / "session.mcap").read_bytes() == by_raw
    assert (path_out / "annotations" / "labels.jsonl").read_bytes() == by_annotation


def test_distributed_range_download_matches(server, client, tmp_path):
    """Range 读取在分布式后端返回 206 且字节精确（兼容层契约）。

    SDK 暂无 Range 下载入口，这里用程序会话直接发 HTTP 请求断言响应语义，并顺带
    验证未选择项目时返回 403 project_required（§4.7）。
    """
    import requests

    by_data = bytes(range(256)) * 128
    path_in = tmp_path / "range.bin"
    path_in.write_bytes(by_data)
    blob = client.upload_file(path_in)

    js_login = requests.post(
        f"{server.endpoint}/v1/auth/login", timeout=30,
        json={"username": "alice", "password": server.password, "client": "program"}).json()
    str_session = js_login["session_token"]
    # 未选择项目的会话访问对象：403 project_required（不自动选择第一个项目）。
    res_no_project = requests.get(
        f"{server.endpoint}/v1/blobs/{blob.str_blob_id}",
        headers={"Authorization": f"Bearer {str_session}"}, timeout=30)
    assert res_no_project.status_code == 403

    # 绑定项目后按 Range 读取：206 且字节精确。
    js_select = requests.post(
        f"{server.endpoint}/v1/auth/project", timeout=30,
        headers={"Authorization": f"Bearer {str_session}"},
        json={"project_id": server.project})
    assert js_select.status_code == 200, js_select.text
    response = requests.get(
        f"{server.endpoint}/v1/blobs/{blob.str_blob_id}",
        headers={"Authorization": f"Bearer {str_session}", "Range": "bytes=1000-1999"},
        timeout=30)
    assert response.status_code == 206
    assert response.content == by_data[1000:2000]


def test_distributed_conditional_requests(server, client, tmp_path):
    """条件请求语义符合 §7 兼容层契约（评审额外发现回归）。

    分布式后端曾手写简单 ETag 比较：If-None-Match 的 * / 列表 / 弱 ETag 不生效，
    且完全忽略 If-Range。断点续传正是靠 If-Range 决定"续传 vs 重下"，忽略它会
    在对象被替换时向旧前缀追加新内容。此处逐条断言契约要求的响应计划。
    """
    import requests

    by_data = bytes(range(256)) * 64
    path_in = tmp_path / "cond.bin"
    path_in.write_bytes(by_data)
    blob = client.upload_file(path_in)

    js_login = requests.post(
        f"{server.endpoint}/v1/auth/login", timeout=30,
        json={"username": "alice", "password": server.password, "client": "program"}).json()
    str_session = js_login["session_token"]
    requests.post(f"{server.endpoint}/v1/auth/project", timeout=30,
                  headers={"Authorization": f"Bearer {str_session}"},
                  json={"project_id": server.project})
    h = {"Authorization": f"Bearer {str_session}"}
    url = f"{server.endpoint}/v1/blobs/{blob.str_blob_id}"

    # 取 ETag（带引号）用于条件请求。
    res_head = requests.head(url, headers=h, timeout=30)
    str_etag = res_head.headers["ETag"]
    assert str_etag.startswith('"') and str_etag.endswith('"')

    # If-None-Match 精确命中 => 304。
    assert requests.get(url, headers={**h, "If-None-Match": str_etag},
                        timeout=30).status_code == 304
    # 弱 ETag 前缀参与比较（W/"..." 与 "..." 等价）。
    assert requests.get(url, headers={**h, "If-None-Match": f"W/{str_etag}"},
                        timeout=30).status_code == 304
    # 列表形式：其中一项命中即 304。
    assert requests.get(url, headers={**h, "If-None-Match": f'"other", {str_etag}'},
                        timeout=30).status_code == 304
    # If-None-Match: * => 304。
    assert requests.get(url, headers={**h, "If-None-Match": "*"},
                        timeout=30).status_code == 304

    # If-Range 不匹配 => 忽略 Range，返回 200 全量（续传回退为全量重下）。
    res_mismatch = requests.get(url, headers={**h, "Range": "bytes=10-19",
                                              "If-Range": '"stale-etag"'}, timeout=30)
    assert res_mismatch.status_code == 200
    assert res_mismatch.content == by_data

    # If-Range 为弱 ETag => 同样忽略 Range（强校验）。
    res_weak = requests.get(url, headers={**h, "Range": "bytes=10-19",
                                          "If-Range": f"W/{str_etag}"}, timeout=30)
    assert res_weak.status_code == 200
    assert res_weak.content == by_data

    # If-Range 匹配 => 正常 206 部分内容。
    res_match = requests.get(url, headers={**h, "Range": "bytes=10-19",
                                           "If-Range": str_etag}, timeout=30)
    assert res_match.status_code == 206
    assert res_match.content == by_data[10:20]
    assert res_match.headers["Content-Range"].startswith("bytes 10-19/")


def test_distributed_multipart_out_of_order_and_resume(server, client, tmp_path):
    """P7 回归：多分片乱序上传 + 同内容重传幂等 + 完成 + 下载一致。

    曾因 unpackUploadState 从外层 js 读分片 size/sha256，导致多分片完成 422。
    """
    import hashlib

    by_data = bytes(range(256)) * 8192 + b"XYZ"  # 2MiB+3 字节，PART_SIZE=1MiB => 3 分片
    path_in = tmp_path / "multi.bin"
    path_in.write_bytes(by_data)
    session = client.create_upload(len(by_data), hashlib.sha256(by_data).hexdigest())
    assert session.n_size == len(by_data)
    n_parts = (len(by_data) + session.n_part_size - 1) // session.n_part_size
    assert n_parts == 3, f"期望 3 分片，实际 {n_parts}"

    def put(n):
        by_part = by_data[n * session.n_part_size:(n + 1) * session.n_part_size]
        return client.put_part(session.str_upload_id, n, by_part,
                               hashlib.sha256(by_part).hexdigest())

    # 乱序：2,0,1；尾分片同内容重传应幂等 200。
    for n in (2, 0, 1, 2):
        res = put(n)
        assert res["number"] == n
    blob = client.complete_upload(session.str_upload_id)
    assert blob.str_sha256 == hashlib.sha256(by_data).hexdigest()

    path_out = tmp_path / "multi.out"
    client.download_blob(blob.str_blob_id, path_out)
    assert path_out.read_bytes() == by_data


def test_distributed_session_auth_and_cross_project_isolation(server, tmp_path):
    """无凭据 401；未选项目 403；跨账号会话访问他项目对象统一 404（不泄露存在性）。"""
    from sp_client.client import StorageClient
    from sp_client.errors import SpAuthError, SpNotFoundError

    # 未选项目的程序会话访问对象：403 project_required（不自动选择项目，§4.7）。
    with StorageClient(server.endpoint, path_state_dir=str(tmp_path / "s0")) as no_project:
        no_project.login("alice", server.password)
        with pytest.raises(SpAuthError):
            no_project.create_package()

    # 无有效凭据：401。
    with StorageClient(server.endpoint, "invalid-token", path_state_dir=str(tmp_path / "s1")) as bad:
        with pytest.raises(SpAuthError):
            bad.create_package()

    with StorageClient(server.endpoint, path_state_dir=str(tmp_path / "s2")) as good:
        good.login("alice", server.password)
        good.select_project(server.project)
        pkg = good.create_package()

    # bob 只对另一项目只读：其会话当前项目是另一项目，访问该包统一 404。
    with StorageClient(server.endpoint, path_state_dir=str(tmp_path / "s3")) as other:
        other.login("bobby", server.password)
        other.select_project(server.other)
        with pytest.raises(SpNotFoundError):
            other.get_version(pkg.str_package_id, 1)


def test_distributed_login_errors_are_uniform(server):
    """用户不存在与密码错误返回同一 401 code 与消息（防用户名枚举，§8.1）。"""
    import requests

    res_missing = requests.post(
        f"{server.endpoint}/v1/auth/login", timeout=30,
        json={"username": "no-such-user", "password": "whatever-password-1",
              "client": "program"})
    res_wrong = requests.post(
        f"{server.endpoint}/v1/auth/login", timeout=30,
        json={"username": "alice", "password": "definitely-wrong-pw",
              "client": "program"})
    assert res_missing.status_code == 401
    assert res_wrong.status_code == 401
    js_missing = res_missing.json()["error"]
    js_wrong = res_wrong.json()["error"]
    assert js_missing["code"] == js_wrong["code"] == "invalid_credentials"
    assert js_missing["message"] == js_wrong["message"]


def test_distributed_idempotency_is_atomic_under_concurrency(server, client):
    """同幂等键并发创建必须只产生一个对象（评审 #5 回归）。

    创建类命令（包/上传/转换任务）的幂等判定必须在状态机 apply 内完成：放在
    apply 之外时，并发的同键请求都会通过"不存在"检查而各建一个对象。
    """
    import concurrent.futures
    import hashlib

    # 数据包：8 个并发请求共用同一幂等键，只能返回同一个 package_id。
    str_key = "concurrent-pkg-key-1"

    def _create(_):
        try:
            return client.create_package(opt_idempotency_key=str_key).str_package_id
        except Exception as exc:  # 个别请求可失败，但不得产生不同 ID
            return f"ERR:{exc}"

    with concurrent.futures.ThreadPoolExecutor(max_workers=8) as pool:
        v_ids = list(pool.map(_create, range(8)))
    v_ok = [s for s in v_ids if not s.startswith("ERR:")]
    assert v_ok, f"全部请求失败：{v_ids}"
    assert len(set(v_ok)) == 1, f"同幂等键产生多个包：{set(v_ok)}"

    # 上传会话：同一幂等键并发只应创建一个会话（同 upload_id）。
    by_data = b"idempotent-upload" * 64
    str_sha = hashlib.sha256(by_data).hexdigest()

    def _create_upload(_):
        try:
            return client.create_upload(len(by_data), str_sha,
                                        opt_idempotency_key="concurrent-upload-key-1")
        except Exception as exc:
            return f"ERR:{exc}"

    with concurrent.futures.ThreadPoolExecutor(max_workers=8) as pool:
        v_sessions = list(pool.map(_create_upload, range(8)))
    v_upload_ids = {
        s.str_upload_id for s in v_sessions if not isinstance(s, str)
    }
    str_errors = [s for s in v_sessions if isinstance(s, str)]
    assert len(v_upload_ids) == 1, f"同幂等键产生多个上传会话：{v_upload_ids}；错误={str_errors}"


def test_distributed_revoked_project_is_cleared(tmp_path_factory):
    """撤权后会话清除当前项目（P1 回归）。

    引导的撤权只能在服务停止时执行（直接写 RocksDB），因此本用例自管服务端：
    登录并选项目 → 停服 → bootstrap-revoke-project → 重启 → 会话当前项目被清除。
    """
    import requests

    path_root = tmp_path_factory.mktemp("dist-revoke")
    str_project = sp_server.bootstrap_project("revoke-main", path_root)
    str_user_id = sp_server.bootstrap_user("revoker", k_password, [(str_project, True)], path_root)

    proc, str_endpoint = sp_server.launch_distributed_server(
        path_root, str_log_tag="sp-dist-revoke")
    str_session = ""
    try:
        res_login = requests.post(
            f"{str_endpoint}/v1/auth/login", timeout=30,
            json={"username": "revoker", "password": k_password, "client": "program"})
        assert res_login.status_code == 200, res_login.text
        str_session = res_login.json()["session_token"]
        res_select = requests.post(
            f"{str_endpoint}/v1/auth/project", timeout=30,
            headers={"Authorization": f"Bearer {str_session}"},
            json={"project_id": str_project})
        assert res_select.status_code == 200, res_select.text
        # 已选项目的会话可创建数据包。
        res_pkg = requests.post(
            f"{str_endpoint}/v1/packages", timeout=30, json={},
            headers={"Authorization": f"Bearer {str_session}", "Idempotency-Key": "drev-1"})
        assert res_pkg.status_code in (200, 201), res_pkg.text
    finally:
        sp_server.terminate(proc)

    # 服务停止后撤销授权（引导直写 RocksDB）。
    sp_server.bootstrap_revoke_project(str_user_id, str_project, path_root)

    # 重启：会话仍在（RocksDB 持久化），但当前项目应已清除。
    proc2, str_endpoint2 = sp_server.launch_distributed_server(
        path_root, str_log_tag="sp-dist-revoke2")
    try:
        res_session = requests.get(
            f"{str_endpoint2}/v1/auth/session", timeout=30,
            headers={"Authorization": f"Bearer {str_session}"})
        assert res_session.status_code == 200, res_session.text
        assert res_session.json()["current_project_id"] is None, res_session.text
        res_business = requests.post(
            f"{str_endpoint2}/v1/packages", timeout=30, json={},
            headers={"Authorization": f"Bearer {str_session}", "Idempotency-Key": "drev-2"})
        assert res_business.status_code == 403
        assert res_business.json()["error"]["code"] == "project_required"
    finally:
        sp_server.terminate(proc2)
