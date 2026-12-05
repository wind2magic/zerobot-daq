"""GET /v1/uploads 集成回归（上传记录由服务端提供，浏览器不缓存完成状态）。

覆盖判据：
- 完成的上传（含可选 filename）在列表里以 COMPLETE 出现，blob_id/size/sha256 与完成结果一致；
- 列表按创建时间倒序、游标分页不重不漏；state 过滤与参数越界的行为固定；
- 项目隔离：另一个项目的令牌看不到本项目的 upload_id；
- **进程重启后记录仍在**（证明权威数据在状态机里，而不是浏览器/进程内存）；
- 权限：无认证 401、只读令牌 403。
"""

from __future__ import annotations

import hashlib
import uuid

import pytest
import requests

import sp_server

sp_server.server_bin_or_skip()



def _sha256(arr_data: bytes) -> str:
    return hashlib.sha256(arr_data).hexdigest()


def _auth(str_token: str) -> dict:
    return {"Authorization": f"Bearer {str_token}"}


def _create_upload(str_endpoint: str, str_token: str, arr_data: bytes,
                   opt_filename: str | None = None) -> requests.Response:
    js_body: dict = {"size": len(arr_data), "sha256": _sha256(arr_data)}
    if opt_filename is not None:
        js_body["filename"] = opt_filename
    return requests.post(f"{str_endpoint}/v1/uploads", json=js_body, timeout=15,
                         headers={**_auth(str_token),
                                  "Idempotency-Key": f"it-{uuid.uuid4().hex}"})


def _complete_upload(str_endpoint: str, str_token: str, arr_data: bytes,
                     opt_filename: str | None = None) -> dict:
    res_create = _create_upload(str_endpoint, str_token, arr_data, opt_filename)
    assert res_create.status_code == 201, res_create.text
    js_session = res_create.json()
    str_upload = js_session["upload_id"]
    res_part = requests.put(
        f"{str_endpoint}/v1/uploads/{str_upload}/parts/0", data=arr_data, timeout=15,
        headers={**_auth(str_token), "X-Content-SHA256": _sha256(arr_data),
                 "Content-Type": "application/octet-stream"})
    assert res_part.status_code == 200, res_part.text
    res_done = requests.post(f"{str_endpoint}/v1/uploads/{str_upload}/complete", json={},
                             timeout=15, headers=_auth(str_token))
    assert res_done.status_code == 200, res_done.text
    return js_session


def _list_uploads(str_endpoint: str, str_token: str, str_query: str = "") -> requests.Response:
    str_suffix = f"?{str_query}" if str_query else ""
    return requests.get(f"{str_endpoint}/v1/uploads{str_suffix}", timeout=15,
                        headers=_auth(str_token))


@pytest.fixture(scope="module")
def env(tmp_path_factory):
    path_root = tmp_path_factory.mktemp("uploads-list")
    str_project_a = sp_server.create_project("uploads-a", path_root)
    str_project_b = sp_server.create_project("uploads-b", path_root)
    str_token_a = sp_server.issue_token(str_project_a, path_root, b_write=True)
    str_token_b = sp_server.issue_token(str_project_b, path_root, b_write=True)
    str_token_read = sp_server.issue_token(str_project_a, path_root, b_write=False)
    proc, str_endpoint = sp_server.launch_server(path_root, str_log_tag="sp-uploads-list")
    try:
        yield {"endpoint": str_endpoint, "token_a": str_token_a, "token_b": str_token_b,
               "token_read": str_token_read, "project_a": str_project_a,
               "project_b": str_project_b}
    finally:
        sp_server.terminate(proc)


def test_list_requires_auth_and_write_permission(env):
    str_endpoint = env["endpoint"]
    assert requests.get(f"{str_endpoint}/v1/uploads", timeout=10).status_code == 401
    assert _list_uploads(str_endpoint, env["token_read"]).status_code == 403
    assert _list_uploads(str_endpoint, env["token_a"]).status_code == 200


def test_completed_upload_is_listed_with_metadata(env):
    str_endpoint, str_token = env["endpoint"], env["token_a"]
    arr_data = b"episode-payload-" + uuid.uuid4().bytes
    js_session = _complete_upload(str_endpoint, str_token, arr_data, "episode_386.mcap")

    res_list = _list_uploads(str_endpoint, str_token, "state=COMPLETE&limit=200")
    assert res_list.status_code == 200, res_list.text
    js_page = res_list.json()
    map_items = {item["upload_id"]: item for item in js_page["items"]}
    assert js_session["upload_id"] in map_items, "完成的上传必须出现在服务端列表里"
    js_item = map_items[js_session["upload_id"]]
    assert js_item["blob_id"] == js_session["blob_id"]
    assert js_item["size"] == len(arr_data)
    assert js_item["sha256"] == _sha256(arr_data)
    assert js_item["state"] == "COMPLETE"
    assert js_item["filename"] == "episode_386.mcap"
    assert js_item["created_at"], "创建时刻必须随记录返回（列表排序依据）"
    assert all(item["state"] == "COMPLETE" for item in js_page["items"])

    # GET /v1/uploads/{id} 与列表口径一致（同一个记录，同样带 filename/created_at）。
    res_one = requests.get(f"{str_endpoint}/v1/uploads/{js_session['upload_id']}", timeout=10,
                           headers=_auth(str_token))
    assert res_one.status_code == 200, res_one.text
    js_one = res_one.json()
    assert js_one["filename"] == "episode_386.mcap"
    assert js_one["created_at"] == js_item["created_at"]


def test_list_is_paginated_without_duplicates(env):
    str_endpoint, str_token = env["endpoint"], env["token_a"]
    for _ in range(3):
        _complete_upload(str_endpoint, str_token, b"page-" + uuid.uuid4().bytes, "p.mcap")

    v_seen: list[str] = []
    str_cursor = ""
    for _ in range(20):
        str_query = "state=COMPLETE&limit=2" + (f"&cursor={str_cursor}" if str_cursor else "")
        res_page = _list_uploads(str_endpoint, str_token, str_query)
        assert res_page.status_code == 200, res_page.text
        js_page = res_page.json()
        assert len(js_page["items"]) <= 2
        v_seen.extend(item["upload_id"] for item in js_page["items"])
        str_cursor = js_page["next_cursor"] or ""
        if not str_cursor:
            break
    assert len(v_seen) == len(set(v_seen)), "游标翻页不得重复返回同一条记录"
    assert len(v_seen) >= 4, "分页应覆盖已创建的全部完成记录"


def test_project_isolation(env):
    str_endpoint = env["endpoint"]
    arr_data = b"isolation-" + uuid.uuid4().bytes
    js_session = _complete_upload(str_endpoint, env["token_a"], arr_data, "only-a.mcap")
    res_page = _list_uploads(str_endpoint, env["token_b"], "state=COMPLETE&limit=200")
    assert res_page.status_code == 200, res_page.text
    v_ids = [item["upload_id"] for item in res_page.json()["items"]]
    assert js_session["upload_id"] not in v_ids, "另一个项目不得看到本项目的上传记录"


def test_state_filter_and_parameter_errors(env):
    str_endpoint, str_token = env["endpoint"], env["token_a"]
    res_open = _list_uploads(str_endpoint, str_token, "state=OPEN&limit=200")
    assert res_open.status_code == 200, res_open.text
    assert all(item["state"] == "OPEN" for item in res_open.json()["items"])

    assert _list_uploads(str_endpoint, str_token, "state=BOGUS").status_code == 400
    assert _list_uploads(str_endpoint, str_token, "limit=0").status_code == 400
    assert _list_uploads(str_endpoint, str_token, "limit=201").status_code == 400
    assert _list_uploads(str_endpoint, str_token, "cursor=does-not-exist").status_code == 400


def test_filename_validation(env):
    str_endpoint, str_token = env["endpoint"], env["token_a"]
    arr_data = b"filename-" + uuid.uuid4().bytes
    assert _create_upload(str_endpoint, str_token, arr_data, "raw/escape.mcap").status_code == 400
    assert _create_upload(str_endpoint, str_token, arr_data, "a" * 256).status_code == 400
    # 空文件名合法：列表回显空串，显示名由客户端回落到 upload_id 前缀。
    res_ok = _create_upload(str_endpoint, str_token, arr_data, "")
    assert res_ok.status_code == 201, res_ok.text


def test_completed_upload_survives_server_restart(tmp_path):
    path_root = tmp_path / "restart-root"
    path_root.mkdir()
    str_project = sp_server.create_project("restart", path_root)
    str_token = sp_server.issue_token(str_project, path_root, b_write=True)
    proc, str_endpoint = sp_server.launch_server(path_root, str_log_tag="sp-uploads-restart-1")
    try:
        arr_data = b"durable-" + uuid.uuid4().bytes
        js_session = _complete_upload(str_endpoint, str_token, arr_data, "durable.mcap")
        res_before = _list_uploads(str_endpoint, str_token, "state=COMPLETE")
        assert [item["upload_id"] for item in res_before.json()["items"]] == [js_session["upload_id"]]
    finally:
        sp_server.terminate(proc)

    # 同一数据根重启：记录由状态机恢复，不依赖进程内存或浏览器。
    proc, str_endpoint = sp_server.launch_server(path_root, str_log_tag="sp-uploads-restart-2")
    try:
        res_after = _list_uploads(str_endpoint, str_token, "state=COMPLETE")
        assert res_after.status_code == 200, res_after.text
        v_items = res_after.json()["items"]
        assert [item["upload_id"] for item in v_items] == [js_session["upload_id"]]
        assert v_items[0]["filename"] == "durable.mcap"
        assert v_items[0]["blob_id"] == js_session["blob_id"]
    finally:
        sp_server.terminate(proc)


def _publish_package(str_endpoint: str, str_token: str, v_blob_ids: list[str],
                     str_name: str) -> dict:
    """把给定 Blob 组成一个已发布数据包（测试辅助，走公开 API）。"""
    h = {**_auth(str_token), "Idempotency-Key": f"pkg-{uuid.uuid4().hex}"}
    res_pkg = requests.post(f"{str_endpoint}/v1/packages", json={}, timeout=15, headers=h)
    assert res_pkg.status_code == 201, res_pkg.text
    str_package = res_pkg.json()["package_id"]
    res_ver = requests.post(f"{str_endpoint}/v1/packages/{str_package}/versions",
                            json={"expected_parent_version": 0}, timeout=15,
                            headers={**_auth(str_token),
                                     "Idempotency-Key": f"ver-{uuid.uuid4().hex}"})
    assert res_ver.status_code == 201, res_ver.text
    n_version = res_ver.json()["version"]
    v_entries = [{"path": f"raw/{str_name}-{n_index}.mcap", "role": "raw", "blob_id": str_blob}
                 for n_index, str_blob in enumerate(v_blob_ids)]
    res_manifest = requests.put(
        f"{str_endpoint}/v1/packages/{str_package}/versions/{n_version}/manifest",
        json={"metadata": {"name": str_name, "device": "robot-01", "task": "capture-001"},
              "entries": v_entries}, timeout=15, headers=_auth(str_token))
    assert res_manifest.status_code == 200, res_manifest.text
    str_digest = res_manifest.json()["manifest_digest"]
    res_pub = requests.post(
        f"{str_endpoint}/v1/packages/{str_package}/versions/{n_version}/publish",
        json={"manifest_digest": str_digest}, timeout=15,
        headers={**_auth(str_token), "Idempotency-Key": f"pub-{uuid.uuid4().hex}"})
    assert res_pub.status_code == 200, res_pub.text
    return {"package_id": str_package, "version": n_version}


def test_uploader_and_duration_are_recorded(env):
    str_endpoint, str_token = env["endpoint"], env["token_a"]
    arr_data = b"who-and-how-long-" + uuid.uuid4().bytes
    js_session = _complete_upload(str_endpoint, str_token, arr_data, "who.mcap")
    res_page = _list_uploads(str_endpoint, str_token, "state=COMPLETE&limit=200")
    js_item = next(item for item in res_page.json()["items"]
                   if item["upload_id"] == js_session["upload_id"])
    # 令牌认证：身份记为"项目令牌" + 令牌指纹；耗时由创建/完成时刻计算。
    assert js_item["uploaded_by_name"] == "项目令牌"
    assert js_item["uploaded_by_id"]
    assert js_item["created_at"] and js_item["completed_at"]
    assert isinstance(js_item["duration_seconds"], int) and js_item["duration_seconds"] >= 0
    assert js_item["package_id"] is None and js_item["package_version"] is None


def test_publish_moves_blob_into_package_and_blocks_reuse_and_delete(env):
    str_endpoint, str_token = env["endpoint"], env["token_a"]
    arr_data = b"own-me-" + uuid.uuid4().bytes
    js_session = _complete_upload(str_endpoint, str_token, arr_data, "episode.mcap")
    str_blob = js_session["blob_id"]

    js_pkg = _publish_package(str_endpoint, str_token, [str_blob], "episode_pack")
    # 数据包列表回显名称与条目数（"文件夹"信息）。
    res_list = requests.get(f"{str_endpoint}/v1/packages?limit=200", timeout=15,
                            headers=_auth(str_token))
    map_items = {item["package_id"]: item for item in res_list.json()["items"]}
    assert js_pkg["package_id"] in map_items
    assert map_items[js_pkg["package_id"]]["name"] == "episode_pack"
    assert map_items[js_pkg["package_id"]]["entry_count"] == 1

    # 上传记录里的文件变为"已并入"，且上传侧不能删除。
    res_page = _list_uploads(str_endpoint, str_token, "state=COMPLETE&limit=200")
    js_item = next(item for item in res_page.json()["items"]
                   if item["upload_id"] == js_session["upload_id"])
    assert js_item["package_id"] == js_pkg["package_id"]
    assert js_item["package_version"] == js_pkg["version"]
    res_delete = requests.delete(f"{str_endpoint}/v1/uploads/{js_session['upload_id']}",
                                 timeout=15, headers=_auth(str_token))
    assert res_delete.status_code == 409
    assert res_delete.json()["error"]["code"] == "blob_owned"

    # 另一个数据包不能再引用同一个 Blob：写清单即拒绝（发布也会以归属记录复核）。
    h = {**_auth(str_token), "Idempotency-Key": f"pkg-{uuid.uuid4().hex}"}
    str_other = requests.post(f"{str_endpoint}/v1/packages", json={}, timeout=15,
                              headers=h).json()["package_id"]
    res_ver = requests.post(f"{str_endpoint}/v1/packages/{str_other}/versions",
                            json={"expected_parent_version": 0}, timeout=15,
                            headers={**_auth(str_token),
                                     "Idempotency-Key": f"ver-{uuid.uuid4().hex}"})
    n_other_version = res_ver.json()["version"]
    res_manifest = requests.put(
        f"{str_endpoint}/v1/packages/{str_other}/versions/{n_other_version}/manifest",
        json={"metadata": {}, "entries": [{"path": "raw/reuse.mcap", "role": "raw",
                                           "blob_id": str_blob}]},
        timeout=15, headers=_auth(str_token))
    assert res_manifest.status_code == 422
    assert res_manifest.json()["error"]["code"] == "invalid_manifest"

    # 数据包界面删除版本：列表立即不再返回该包。
    res_del_ver = requests.delete(
        f"{str_endpoint}/v1/packages/{js_pkg['package_id']}/versions/{js_pkg['version']}",
        timeout=15, headers=_auth(str_token))
    assert res_del_ver.status_code == 204, res_del_ver.text
    res_list_after = requests.get(f"{str_endpoint}/v1/packages?limit=200", timeout=15,
                                  headers=_auth(str_token))
    assert js_pkg["package_id"] not in [item["package_id"]
                                        for item in res_list_after.json()["items"]]


def test_delete_unowned_upload_removes_record_and_blob(env):
    str_endpoint, str_token = env["endpoint"], env["token_a"]
    arr_data = b"delete-me-" + uuid.uuid4().bytes
    js_session = _complete_upload(str_endpoint, str_token, arr_data, "tmp.mcap")
    str_upload, str_blob = js_session["upload_id"], js_session["blob_id"]
    res_delete = requests.delete(f"{str_endpoint}/v1/uploads/{str_upload}", timeout=15,
                                 headers=_auth(str_token))
    assert res_delete.status_code == 200, res_delete.text
    assert res_delete.json()["deleted"] is True
    # 会话与对象记录都已移除：按 ID 查 404，Blob 读不到。
    assert requests.get(f"{str_endpoint}/v1/uploads/{str_upload}", timeout=15,
                        headers=_auth(str_token)).status_code == 404
    assert requests.head(f"{str_endpoint}/v1/blobs/{str_blob}", timeout=15,
                         headers=_auth(str_token)).status_code == 404
    # 幂等重试：已经不存在时删除仍成功（deleted=false），不把成功删过的请求变成 404。
    res_again = requests.delete(f"{str_endpoint}/v1/uploads/{str_upload}", timeout=15,
                                headers=_auth(str_token))
    assert res_again.status_code == 200
    assert res_again.json()["deleted"] is False


def test_dataset_kind_and_derived_carry(env):
    """原始/转换数据集类型，以及转换器 carry 输入 Blob 的合法路径。"""
    str_endpoint, str_token = env["endpoint"], env["token_a"]
    arr_data = b"carry-" + uuid.uuid4().bytes
    js_session = _complete_upload(str_endpoint, str_token, arr_data, "carry.mcap")
    str_blob = js_session["blob_id"]
    js_source = _publish_package(str_endpoint, str_token, [str_blob], "carry_source")

    res_list = requests.get(f"{str_endpoint}/v1/packages?limit=200", timeout=15,
                            headers=_auth(str_token))
    map_items = {item["package_id"]: item for item in res_list.json()["items"]}
    assert map_items[js_source["package_id"]]["kind"] == "raw"
    assert map_items[js_source["package_id"]]["source_package_id"] is None

    # 派生包：source 指向源包，清单 carry 同一个 Blob（转换 Worker 的真实行为）。
    h = {**_auth(str_token), "Idempotency-Key": f"pkg-{uuid.uuid4().hex}"}
    str_derived = requests.post(f"{str_endpoint}/v1/packages", json={}, timeout=15,
                                headers=h).json()["package_id"]
    res_ver = requests.post(
        f"{str_endpoint}/v1/packages/{str_derived}/versions",
        json={"expected_parent_version": 0,
              "source": {"package_id": js_source["package_id"],
                         "version": js_source["version"]}},
        timeout=15, headers={**_auth(str_token), "Idempotency-Key": f"ver-{uuid.uuid4().hex}"})
    assert res_ver.status_code == 201, res_ver.text
    n_version = res_ver.json()["version"]
    res_manifest = requests.put(
        f"{str_endpoint}/v1/packages/{str_derived}/versions/{n_version}/manifest",
        json={"metadata": {"name": "carry_derived", "tags": {"converted_by": "test@1"}},
              "entries": [{"path": "raw/carried.mcap", "role": "raw", "blob_id": str_blob}]},
        timeout=15, headers=_auth(str_token))
    assert res_manifest.status_code == 200, res_manifest.text
    str_digest = res_manifest.json()["manifest_digest"]
    res_pub = requests.post(
        f"{str_endpoint}/v1/packages/{str_derived}/versions/{n_version}/publish",
        json={"manifest_digest": str_digest}, timeout=15,
        headers={**_auth(str_token), "Idempotency-Key": f"pub-{uuid.uuid4().hex}"})
    assert res_pub.status_code == 200, res_pub.text

    res_after = requests.get(f"{str_endpoint}/v1/packages?limit=200", timeout=15,
                             headers=_auth(str_token))
    js_derived = next(item for item in res_after.json()["items"]
                      if item["package_id"] == str_derived)
    assert js_derived["kind"] == "derived"
    assert js_derived["source_package_id"] == js_source["package_id"]
    assert js_derived["source_version"] == js_source["version"]
    # 归属仍在源包：上传侧仍然不能删除。
    res_del = requests.delete(f"{str_endpoint}/v1/uploads/{js_session['upload_id']}",
                              timeout=15, headers=_auth(str_token))
    assert res_del.status_code == 409
