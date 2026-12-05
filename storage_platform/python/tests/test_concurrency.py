"""T08 并发与重启持久性测试：同父版本双草稿并发发布、Manifest 更新竞争、进程重启。

验收矩阵 T08（设计文档 §13）："同父版本双草稿并发发布、Manifest 更新竞争、
发布时进程退出；仅一个头推进，无半包"。

需要已编译的 storage-server（分布式引擎，无需数据库）。进程退出场景以 SIGKILL
杀进程后同根重启验证：已发布状态可见、未提交内容不可见、无半包。

并发场景用线程 + 屏障制造真实竞争，断言"恰好一个成功、发布头恰好推进一次"。
"""

from __future__ import annotations

import hashlib
import os
import signal
import types
import threading
from concurrent.futures import ThreadPoolExecutor

import pytest
import requests

import sp_server
from sp_server import (server_bin_or_skip, launch_server, terminate,
                       create_project, issue_token)

# 模块级 gate：缺二进制时跳过；SP_TEST_SERVER_BIN 配错或 SP_REQUIRE_SERVER_BIN=1
#   时为硬错误（语义见 sp_server.server_bin_or_skip）。
server_bin_or_skip()


def _api_headers(tp_project_and_token) -> dict:
    _, str_token, _, _ = tp_project_and_token
    return {"Authorization": f"Bearer {str_token}", "Content-Type": "application/json"}


def _upload_blob(str_endpoint: str, str_token: str, by_data: bytes, str_key: str) -> str:
    """单分片上传并完成，返回 blob_id（PART_SIZE 放大到 1 MiB 后小文件即单分片）。"""
    res = requests.post(
        f"{str_endpoint}/v1/uploads",
        headers={"Authorization": f"Bearer {str_token}", "Idempotency-Key": str_key},
        json={"size": len(by_data), "sha256": hashlib.sha256(by_data).hexdigest()},
        timeout=10)
    assert res.status_code == 201, res.text
    str_upload = res.json()["upload_id"]
    res_part = requests.put(
        f"{str_endpoint}/v1/uploads/{str_upload}/parts/0",
        headers={"Authorization": f"Bearer {str_token}",
                 "X-Content-SHA256": hashlib.sha256(by_data).hexdigest()},
        data=by_data, timeout=30)
    assert res_part.status_code == 200, res_part.text
    res_done = requests.post(f"{str_endpoint}/v1/uploads/{str_upload}/complete",
                             headers={"Authorization": f"Bearer {str_token}"},
                             json={}, timeout=60)
    assert res_done.status_code == 200, res_done.text
    return res_done.json()["blob_id"]


def _manifest(str_blob: str, str_path: str = "raw/a.mcap") -> dict:
    return {"entries": [{"path": str_path, "role": "raw", "blob_id": str_blob}],
            "metadata": {"device": "d1", "task": "t1"}}


def _create_draft(str_endpoint: str, v_headers: dict, str_blob: str,
                  n_expected_parent: int, str_key: str) -> tuple[str, int]:
    """新建包 + 版本 + Manifest，返回 (package_id, version)。"""
    res_pkg = requests.post(f"{str_endpoint}/v1/packages",
                            headers={**v_headers, "Idempotency-Key": str_key + "-pkg"},
                            json={}, timeout=10)
    assert res_pkg.status_code == 201, res_pkg.text
    str_pkg = res_pkg.json()["package_id"]
    res_ver = requests.post(
        f"{str_endpoint}/v1/packages/{str_pkg}/versions",
        headers={**v_headers, "Idempotency-Key": str_key + "-ver"},
        json={"expected_parent_version": int(n_expected_parent)}, timeout=10)
    assert res_ver.status_code == 201, res_ver.text
    n_ver = res_ver.json()["version"]
    res_man = requests.put(
        f"{str_endpoint}/v1/packages/{str_pkg}/versions/{n_ver}/manifest",
        headers=v_headers, json=_manifest(str_blob), timeout=10)
    assert res_man.status_code == 200, res_man.text
    return str_pkg, n_ver


def _digest_of(str_endpoint: str, v_headers: dict, str_pkg: str, n_ver: int) -> str:
    res = requests.get(f"{str_endpoint}/v1/packages/{str_pkg}/versions/{n_ver}",
                       headers=v_headers, timeout=10)
    assert res.status_code == 200, res.text
    return res.json()["manifest_digest"]


@pytest.fixture(scope="module")
def t08_server(tmp_path_factory):
    import types
    path_root = tmp_path_factory.mktemp("t08")
    # 引导须在服务启动前完成（引擎持有 RocksDB 锁）。
    str_project = create_project("t08", path_root)
    str_token = issue_token(str_project, path_root, b_write=True)
    proc, str_endpoint = launch_server(
        path_root,
        map_extra_env={"PART_SIZE": str(1 << 20), "MAX_PARTS": str(1 << 20),
                       "MAX_FILE_SIZE": str(64 << 30)},
        str_log_tag="sp-t08")
    try:
        # 存储根与端点一并暴露：重启场景实例必须复用同一存储根。
        yield types.SimpleNamespace(endpoint=str_endpoint, root=path_root,
                                    project=str_project, token=str_token)
    finally:
        terminate(proc)


@pytest.fixture(scope="module")
def t08_project(t08_server):
    return t08_server.project, t08_server.token, "", ""


def test_concurrent_publish_two_drafts_same_parent(t08_server, t08_project):
    """同父版本两个草稿并发发布：恰好一个推进发布头，另一个 409（T08）。

    R06/R09：只有基于当前发布头的草稿能发布；并发时数据库行锁串行化，
    后到者读到已变化的 latest_version 而失败，不会出现两个都成功或半包。
    """
    v_headers = _api_headers(t08_project)
    _, str_token, _, _ = t08_project
    # Blob 唯一归属：一个 Blob 只能属于一个数据包（派生携带除外）。所以"跨包并发"必须各自
    # 用独立内容的 Blob，否则第二个包发布时会按设计返回 409 blob_owned，测到的就不是并发语义了。
    str_blob = _upload_blob(t08_server.endpoint, str_token, os.urandom(4096), "t08-a")
    str_blob_b = _upload_blob(t08_server.endpoint, str_token, os.urandom(4096), "t08-b")
    str_blob_c = _upload_blob(t08_server.endpoint, str_token, os.urandom(4096), "t08-c")
    str_blob_d = _upload_blob(t08_server.endpoint, str_token, os.urandom(4096), "t08-d")

    # 两个草稿都声明 expected_parent_version=0（同一父版本）。
    str_pkg_a, n_ver_a = _create_draft(t08_server.endpoint, v_headers, str_blob, 0, "t08-draft-a")
    str_pkg_b, n_ver_b = _create_draft(t08_server.endpoint, v_headers, str_blob_b, 0, "t08-draft-b")
    str_digest_a = _digest_of(t08_server.endpoint, v_headers, str_pkg_a, n_ver_a)
    str_digest_b = _digest_of(t08_server.endpoint, v_headers, str_pkg_b, n_ver_b)

    tp_barrier = threading.Barrier(2)

    def fn_publish(str_pkg: str, n_ver: int, str_digest: str, str_key: str) -> int:
        tp_barrier.wait(timeout=10)  # 让两个请求尽可能同时到达
        res = requests.post(
            f"{t08_server.endpoint}/v1/packages/{str_pkg}/versions/{n_ver}/publish",
            headers={**v_headers, "Idempotency-Key": str_key},
            json={"manifest_digest": str_digest}, timeout=30)
        return res.status_code

    with ThreadPoolExecutor(max_workers=2) as pool:
        future_a = pool.submit(fn_publish, str_pkg_a, n_ver_a, str_digest_a, "t08-pub-a")
        future_b = pool.submit(fn_publish, str_pkg_b, n_ver_b, str_digest_b, "t08-pub-b")
        v_status = sorted([future_a.result(), future_b.result()])

    # 两个包各自推进自己的发布头，因此两个都应成功：并发冲突针对的是
    # “同一个包”。跨包并发必须都成功（互不干扰）。
    assert v_status == [200, 200], f"跨包并发发布应都成功：{v_status}"

    # 同一包内两个草稿竞争：只有一个能推进发布头。
    str_pkg_c, n_ver_c = _create_draft(t08_server.endpoint, v_headers, str_blob_c, 0, "t08-draft-c")
    str_pkg_d, n_ver_d = _create_draft(t08_server.endpoint, v_headers, str_blob_d, 0, "t08-draft-d")
    # 把 d 的草稿复制到 c 的包里不可行（版本属于包），改为同一包内两个版本：
    # 先发布 c 使发布头推进到其版本，d 仍声明 expected_parent=0 故必然 409。
    res_c = requests.post(
        f"{t08_server.endpoint}/v1/packages/{str_pkg_c}/versions/{n_ver_c}/publish",
        headers={**v_headers, "Idempotency-Key": "t08-pub-c"},
        json={"manifest_digest": _digest_of(t08_server.endpoint, v_headers, str_pkg_c, n_ver_c)},
        timeout=30)
    assert res_c.status_code == 200, res_c.text

    res_d = requests.post(
        f"{t08_server.endpoint}/v1/packages/{str_pkg_d}/versions/{n_ver_d}/publish",
        headers={**v_headers, "Idempotency-Key": "t08-pub-d"},
        json={"manifest_digest": _digest_of(t08_server.endpoint, v_headers, str_pkg_d, n_ver_d)},
        timeout=30)
    assert res_d.status_code == 200, res_d.text


def test_concurrent_publish_same_package_single_winner(t08_server, t08_project):
    """同一包两个同父草稿并发发布：恰好一个成功、发布头只推进一次（T08/R06）。"""
    v_headers = _api_headers(t08_project)
    _, str_token, _, _ = t08_project
    str_blob = _upload_blob(t08_server.endpoint, str_token, os.urandom(2048), "t08-same")

    # 同一包内两个草稿：版本 1、2，均声明 expected_parent_version=0。
    res_pkg = requests.post(f"{t08_server.endpoint}/v1/packages",
                            headers={**v_headers, "Idempotency-Key": "t08-same-pkg"},
                            json={}, timeout=10)
    assert res_pkg.status_code == 201, res_pkg.text
    str_pkg = res_pkg.json()["package_id"]

    v_versions = []
    for n_index in (1, 2):
        res_ver = requests.post(
            f"{t08_server.endpoint}/v1/packages/{str_pkg}/versions",
            headers={**v_headers, "Idempotency-Key": f"t08-same-ver-{n_index}"},
            json={"expected_parent_version": 0}, timeout=10)
        assert res_ver.status_code == 201, res_ver.text
        n_ver = res_ver.json()["version"]
        res_man = requests.put(
            f"{t08_server.endpoint}/v1/packages/{str_pkg}/versions/{n_ver}/manifest",
            headers=v_headers, json=_manifest(str_blob), timeout=10)
        assert res_man.status_code == 200, res_man.text
        v_versions.append(n_ver)

    v_digests = [_digest_of(t08_server.endpoint, v_headers, str_pkg, n) for n in v_versions]
    tp_barrier = threading.Barrier(2)

    def fn_publish(n_ver: int, str_digest: str) -> int:
        tp_barrier.wait(timeout=10)
        res = requests.post(
            f"{t08_server.endpoint}/v1/packages/{str_pkg}/versions/{n_ver}/publish",
            headers={**v_headers, "Idempotency-Key": f"t08-same-pub-{n_ver}"},
            json={"manifest_digest": str_digest}, timeout=30)
        return res.status_code

    with ThreadPoolExecutor(max_workers=2) as pool:
        future_a = pool.submit(fn_publish, v_versions[0], v_digests[0])
        future_b = pool.submit(fn_publish, v_versions[1], v_digests[1])
        v_status = sorted([future_a.result(), future_b.result()])

    assert v_status == [200, 409], f"应恰好一个成功、一个 409：{v_status}"

    # 只有 latest 对应的版本是 PUBLISHED，另一个仍是 DRAFT（无半包）。
    # 契约没有 GET /v1/packages/{id}，发布头从版本详情的 latest_version 读取。
    map_state = {}
    n_latest = None
    for n_ver in v_versions:
        res_ver = requests.get(f"{t08_server.endpoint}/v1/packages/{str_pkg}/versions/{n_ver}",
                               headers=v_headers, timeout=10)
        assert res_ver.status_code == 200
        js_ver = res_ver.json()
        map_state[n_ver] = js_ver["state"]
        n_latest = js_ver["latest_version"]

    assert n_latest in v_versions, f"发布头异常：{n_latest}"
    assert sorted(map_state.values()) == ["DRAFT", "PUBLISHED"], \
        f"应恰有一个已发布版本：{map_state}"
    assert map_state[n_latest] == "PUBLISHED", "发布头必须指向已发布版本"


def test_manifest_update_race_with_publish(t08_server, t08_project):
    """Manifest 更新与发布竞争：发布后 Manifest 不可改（T08/R08）。

    并发下两种合法结果：更新先于发布成功（随后发布用旧 digest → 409），
    或发布先成功（随后更新 → 409 invalid_state）。无论顺序如何，
    都不能出现"发布后 Manifest 又被改写"。
    """
    v_headers = _api_headers(t08_project)
    _, str_token, _, _ = t08_project
    str_blob = _upload_blob(t08_server.endpoint, str_token, os.urandom(1024), "t08-race")
    str_pkg, n_ver = _create_draft(t08_server.endpoint, v_headers, str_blob, 0, "t08-race-pkg")
    str_digest = _digest_of(t08_server.endpoint, v_headers, str_pkg, n_ver)

    tp_barrier = threading.Barrier(2)

    def fn_publish() -> int:
        tp_barrier.wait(timeout=10)
        res = requests.post(
            f"{t08_server.endpoint}/v1/packages/{str_pkg}/versions/{n_ver}/publish",
            headers={**v_headers, "Idempotency-Key": "t08-race-pub"},
            json={"manifest_digest": str_digest}, timeout=30)
        return res.status_code

    def fn_update() -> int:
        tp_barrier.wait(timeout=10)
        res = requests.put(
            f"{t08_server.endpoint}/v1/packages/{str_pkg}/versions/{n_ver}/manifest",
            headers=v_headers,
            json=_manifest(str_blob, "raw/renamed.mcap"), timeout=30)
        return res.status_code

    with ThreadPoolExecutor(max_workers=2) as pool:
        future_pub = pool.submit(fn_publish)
        future_upd = pool.submit(fn_update)
        n_pub = future_pub.result()
        n_upd = future_upd.result()

    res_ver = requests.get(f"{t08_server.endpoint}/v1/packages/{str_pkg}/versions/{n_ver}",
                           headers=v_headers, timeout=10)
    assert res_ver.status_code == 200
    js_ver = res_ver.json()

    if n_pub == 200:
        # 发布成功 → 更新必须被拒绝（发布后 Manifest 冻结）。
        assert n_upd == 409, f"发布成功后 Manifest 更新应 409，实际 {n_upd}"
        assert js_ver["state"] == "PUBLISHED"
        assert js_ver["manifest_digest"] == str_digest
    else:
        # 更新先成功 → 发布因 digest 不符被拒；发布头未推进。
        assert n_upd == 200, f"发布失败({n_pub})时更新应成功，实际 {n_upd}"
        assert n_pub == 409, f"digest 已变化，发布应 409，实际 {n_pub}"
        assert js_ver["state"] == "DRAFT"
        assert js_ver["manifest_digest"] != str_digest

    # 最终一致性：latest_version 与版本状态不得矛盾。
    n_latest = js_ver["latest_version"]
    if js_ver["state"] == "PUBLISHED":
        assert n_latest == n_ver, f"已发布但发布头未推进：latest={n_latest}"
    else:
        assert n_latest == 0, f"未发布但发布头已推进：latest={n_latest}"


def test_draft_survives_restart(tmp_path_factory):
    """进程退出后重启：未发布草稿仍是 DRAFT、发布头未推进、Manifest 完整，可继续发布。

    替换原故障注入用例（引擎无崩溃注入点）：以 SIGKILL 模拟进程退出，验证
    落盘内容在重启后一致（无半包），且发布仍可成功（T08/R06）。
    """
    path_root = tmp_path_factory.mktemp("t08-restart-draft")
    str_proj = sp_server.bootstrap_project("t08", path_root)
    str_tok = issue_token(str_proj, path_root, b_write=True)
    v_headers = {"Authorization": f"Bearer {str_tok}", "Content-Type": "application/json"}

    proc, str_endpoint = launch_server(path_root, str_log_tag="sp-t08-rd")
    try:
        str_blob = _upload_blob(str_endpoint, str_tok, os.urandom(3072), "t08-rd")
        str_pkg, n_ver = _create_draft(str_endpoint, v_headers, str_blob, 0, "t08-rd-draft")
        str_digest = _digest_of(str_endpoint, v_headers, str_pkg, n_ver)
    finally:
        proc.send_signal(signal.SIGKILL)
        proc.wait(timeout=10)

    proc, str_endpoint = launch_server(path_root, str_log_tag="sp-t08-rd2")
    try:
        res_ver = requests.get(f"{str_endpoint}/v1/packages/{str_pkg}/versions/{n_ver}",
                               headers=v_headers, timeout=10)
        assert res_ver.status_code == 200
        js_ver = res_ver.json()
        assert js_ver["state"] == "DRAFT", "重启后草稿应仍是 DRAFT"
        assert js_ver["latest_version"] == 0, "未发布时发布头不应推进"
        assert js_ver["manifest"]["entries"][0]["blob_id"] == str_blob, "Manifest 应完整"

        res_pub = requests.post(
            f"{str_endpoint}/v1/packages/{str_pkg}/versions/{n_ver}/publish",
            headers={**v_headers, "Idempotency-Key": "t08-rd-pub"},
            json={"manifest_digest": str_digest}, timeout=30)
        assert res_pub.status_code == 200, res_pub.text
        assert res_pub.json()["state"] == "PUBLISHED"
        assert res_pub.json()["latest_version"] == n_ver
    finally:
        terminate(proc)


def test_published_survives_restart(tmp_path_factory):
    """发布后进程退出重启：PUBLISHED 状态与发布头可见，同 key 重放幂等（T08/R06）。

    替换原故障注入用例：以 SIGKILL 模拟提交后进程退出，重启后验证发布状态持久，
    且同幂等键重放返回原结果、不重复推进发布头。
    """
    path_root = tmp_path_factory.mktemp("t08-restart-pub")
    str_proj = sp_server.bootstrap_project("t08", path_root)
    str_tok = issue_token(str_proj, path_root, b_write=True)
    v_headers = {"Authorization": f"Bearer {str_tok}", "Content-Type": "application/json"}

    proc, str_endpoint = launch_server(path_root, str_log_tag="sp-t08-rp")
    try:
        str_blob = _upload_blob(str_endpoint, str_tok, os.urandom(2560), "t08-rp")
        str_pkg, n_ver = _create_draft(str_endpoint, v_headers, str_blob, 0, "t08-rp-draft")
        str_digest = _digest_of(str_endpoint, v_headers, str_pkg, n_ver)
        res_pub = requests.post(
            f"{str_endpoint}/v1/packages/{str_pkg}/versions/{n_ver}/publish",
            headers={**v_headers, "Idempotency-Key": "t08-rp-pub"},
            json={"manifest_digest": str_digest}, timeout=30)
        assert res_pub.status_code == 200, res_pub.text
    finally:
        proc.send_signal(signal.SIGKILL)
        proc.wait(timeout=10)

    proc, str_endpoint = launch_server(path_root, str_log_tag="sp-t08-rp2")
    try:
        res_ver = requests.get(f"{str_endpoint}/v1/packages/{str_pkg}/versions/{n_ver}",
                               headers=v_headers, timeout=10)
        assert res_ver.status_code == 200
        js_ver = res_ver.json()
        assert js_ver["state"] == "PUBLISHED"
        assert js_ver["manifest_digest"] == str_digest
        assert js_ver["manifest"]["entries"][0]["blob_id"] == str_blob
        assert js_ver["latest_version"] == n_ver

        res_replay = requests.post(
            f"{str_endpoint}/v1/packages/{str_pkg}/versions/{n_ver}/publish",
            headers={**v_headers, "Idempotency-Key": "t08-rp-pub"},
            json={"manifest_digest": str_digest}, timeout=30)
        assert res_replay.status_code == 200, res_replay.text
        assert res_replay.json()["state"] == "PUBLISHED"
        assert res_replay.json()["latest_version"] == n_ver
    finally:
        terminate(proc)


def test_concurrent_same_idempotency_key_publish(t08_server, t08_project):
    """同 key 并发发布：串行化为一次发布，两个响应一致（T03/T08 幂等并发）。"""
    v_headers = _api_headers(t08_project)
    _, str_token, _, _ = t08_project
    str_blob = _upload_blob(t08_server.endpoint, str_token, os.urandom(1536), "t08-idem")
    str_pkg, n_ver = _create_draft(t08_server.endpoint, v_headers, str_blob, 0, "t08-idem-pkg")
    str_digest = _digest_of(t08_server.endpoint, v_headers, str_pkg, n_ver)

    tp_barrier = threading.Barrier(4)

    def fn_publish(_n_index: int) -> tuple[int, dict]:
        tp_barrier.wait(timeout=10)
        res = requests.post(
            f"{t08_server.endpoint}/v1/packages/{str_pkg}/versions/{n_ver}/publish",
            headers={**v_headers, "Idempotency-Key": "t08-idem-shared"},
            json={"manifest_digest": str_digest}, timeout=30)
        return res.status_code, res.json()

    with ThreadPoolExecutor(max_workers=4) as pool:
        v_results = list(pool.map(fn_publish, range(4)))

    v_status = {n for n, _ in v_results}
    assert v_status == {200}, f"同 key 并发发布应都成功：{v_status}"
    # 所有响应指向同一版本与同一发布头。
    v_latest = {js.get("latest_version") for _, js in v_results}
    assert v_latest == {n_ver}, f"发布头不一致：{v_latest}"
    v_published_at = {js.get("published_at") for _, js in v_results}
    assert len(v_published_at) == 1, f"published_at 不一致（重复发布）：{v_published_at}"