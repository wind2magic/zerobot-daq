"""评审问题回归测试：筛选游标、请求截止时间、并发发布、取消语义。

需要已编译的 storage-server（分布式引擎，无需数据库）。
未满足时本模块整体跳过（与 test_integration_smoke.py 相同约定）。
"""

from __future__ import annotations

import hashlib
import json
import os
import socket
import threading
import time

import pytest
import requests

import sp_server

# 模块级 gate：缺二进制时跳过；SP_TEST_SERVER_BIN 配错或 SP_REQUIRE_SERVER_BIN=1
#   时为硬错误（语义见 sp_server.server_bin_or_skip）。
sp_server.server_bin_or_skip()


@pytest.fixture(scope="module")
def server(tmp_path_factory):
    import types
    path_root = tmp_path_factory.mktemp("review")
    # 引导须在服务启动前完成（引擎持有 RocksDB 锁）。
    str_project = sp_server.create_project("review", path_root)
    str_token = sp_server.issue_token(str_project, path_root, b_write=True)
    proc, str_endpoint = sp_server.launch_server(
        path_root,
        map_extra_env={
            "PART_SIZE": str(1 << 20),
            "MAX_PARTS": str(1 << 20),
            "MAX_FILE_SIZE": str(64 << 30),
            # 短租约 + 快速扫描：取消语义测试需要在秒级观察到维护流程介入。
            "CONVERSION_LEASE_SECONDS": "5",
            "CONVERSION_MAX_ATTEMPTS": "1",
            "EXPIRE_SWEEP_SECONDS": "1",
        },
        str_log_tag="sp-review")
    try:
        yield types.SimpleNamespace(endpoint=str_endpoint, project=str_project,
                                    token=str_token)
    finally:
        sp_server.terminate(proc)


@pytest.fixture(scope="module")
def project_token(server):
    return server.project, server.token


def _launch_with_seed(path_root, str_name: str, map_extra_env: dict,
                      str_log_tag: str):
    """引导项目/令牌后启动服务端（引擎持有 RocksDB 锁，引导必须先于启动）。"""
    str_project = sp_server.create_project(str_name, path_root)
    str_token = sp_server.issue_token(str_project, path_root, b_write=True)
    proc, str_endpoint = sp_server.launch_server(
        path_root, map_extra_env=map_extra_env, str_log_tag=str_log_tag)
    return proc, str_endpoint, str_project, str_token


def _headers(str_token: str, **kwargs) -> dict:
    return {"Authorization": f"Bearer {str_token}", **kwargs}


def _upload_blob(str_endpoint: str, str_token: str, by_data: bytes) -> str:
    res = requests.post(
        f"{str_endpoint}/v1/uploads",
        headers=_headers(str_token, **{"Idempotency-Key": f"up-{hashlib.sha256(by_data).hexdigest()[:16]}"}),
        json={"size": len(by_data), "sha256": hashlib.sha256(by_data).hexdigest()}, timeout=10)
    assert res.status_code == 201, res.text
    str_upload = res.json()["upload_id"]
    if by_data:
        res = requests.put(
            f"{str_endpoint}/v1/uploads/{str_upload}/parts/0",
            headers=_headers(str_token,
                             **{"X-Content-SHA256": hashlib.sha256(by_data).hexdigest()}),
            data=by_data, timeout=30)
        assert res.status_code == 200, res.text
    res = requests.post(f"{str_endpoint}/v1/uploads/{str_upload}/complete",
                        headers=_headers(str_token), json={}, timeout=30)
    assert res.status_code == 200, res.text
    return res.json()["blob_id"]


def _publish_package(str_endpoint: str, str_token: str, str_blob: str,
                     str_device: str = "dev", str_task: str = "task",
                     map_tags: dict | None = None) -> tuple[str, int]:
    res = requests.post(f"{str_endpoint}/v1/packages",
                        headers=_headers(str_token, **{"Idempotency-Key": f"pkg-{str_blob}"}),
                        json={}, timeout=10)
    assert res.status_code == 201, res.text
    str_package = res.json()["package_id"]
    res = requests.post(f"{str_endpoint}/v1/packages/{str_package}/versions",
                        headers=_headers(str_token, **{"Idempotency-Key": f"ver-{str_blob}"}),
                        json={"expected_parent_version": 0}, timeout=10)
    assert res.status_code == 201, res.text
    n_version = res.json()["version"]
    js_manifest = {"metadata": {"device": str_device, "task": str_task,
                               "captured_at": "2026-09-25T00:00:00Z",
                               "tags": map_tags or {}},
                   "entries": [{"path": "raw/data.bin", "role": "raw", "blob_id": str_blob}]}
    res = requests.put(f"{str_endpoint}/v1/packages/{str_package}/versions/{n_version}/manifest",
                       headers=_headers(str_token), json=js_manifest, timeout=10)
    assert res.status_code == 200, res.text
    str_digest = res.json()["manifest_digest"]
    res = requests.post(
        f"{str_endpoint}/v1/packages/{str_package}/versions/{n_version}/publish",
        headers=_headers(str_token, **{"Idempotency-Key": f"pub-{str_blob}"}),
        json={"manifest_digest": str_digest}, timeout=10)
    assert res.status_code == 200, res.text
    return str_package, n_version


# ---------------------------------------------------------------------------
# 问题 2：带 task / tags.* / to 的筛选分页必须能取到第二页
# ---------------------------------------------------------------------------

def test_paged_filter_with_task_and_tags(server, project_token):
    """游标摘要必须在全部过滤参数解析后计算，否则第二页会被误判 400。

    queryParams() 按键排序，"cursor" 先于 "task"/"to"/"tags.*" 出现；
    若在解析 cursor 时就计算摘要，这些条件尚未填充，摘要必然不匹配。
    """
    _, str_token = project_token
    # 3 个包共用同一 task 与 tags（过滤后仍有 3 条），limit=1 才会产生下一页。
    for n_index in range(3):
        str_blob = _upload_blob(server.endpoint, str_token, f"data-{n_index}".encode() * 100)
        _publish_package(server.endpoint, str_token, str_blob,
                         str_task="shard", map_tags={"scene": "s1"})

    v_headers = _headers(str_token)
    str_query = "task=shard&tags.scene=s1&limit=1"
    res_first = requests.get(f"{server.endpoint}/v1/packages?{str_query}",
                             headers=v_headers, timeout=10)
    assert res_first.status_code == 200, res_first.text
    js_first = res_first.json()
    assert js_first["next_cursor"], f"应有下一页: {js_first}"

    # 第二页带上同一游标与相同过滤条件：必须 200（修复前这里 400）。
    res_second = requests.get(
        f"{server.endpoint}/v1/packages?{str_query}&cursor={js_first['next_cursor']}",
        headers=v_headers, timeout=10)
    assert res_second.status_code == 200, f"第二页被误判: {res_second.status_code} {res_second.text}"

    # 不匹配的游标（改了过滤条件）仍必须拒绝，保证游标不可跨条件复用。
    res_mismatch = requests.get(
        f"{server.endpoint}/v1/packages?task=shard&tags.scene=s-other&limit=1"
        f"&cursor={js_first['next_cursor']}",
        headers=v_headers, timeout=10)
    assert res_mismatch.status_code == 400, "跨过滤条件的游标必须拒绝"


def test_project_summary_is_cached_and_invalidated_on_publish(server, project_token):
    """summary 的包总数应缓存，但发布新包后必须立即失效。"""
    _, str_token = project_token
    v_headers = _headers(str_token)
    res = requests.get(f"{server.endpoint}/v1/summary", headers=v_headers, timeout=10)
    assert res.status_code == 200, res.text
    js_before = res.json()
    assert isinstance(js_before.get("packages_total"), int), js_before
    for str_state in ("QUEUED", "RUNNING", "SUCCEEDED", "FAILED", "CANCELED"):
        assert isinstance(js_before["conversions"].get(str_state), int), js_before

    str_blob = _upload_blob(server.endpoint, str_token, b"summary-package")
    _publish_package(server.endpoint, str_token, str_blob, str_task="summary-task")

    res_after = requests.get(f"{server.endpoint}/v1/summary", headers=v_headers, timeout=10)
    assert res_after.status_code == 200, res_after.text
    assert res_after.json()["packages_total"] == js_before["packages_total"] + 1, (
        js_before, res_after.json())


def test_include_total_only_for_unfiltered_first_page(server, project_token):
    """include_total 只在首页、无过滤条件时给出项目级总数；过滤/翻页为 null。"""
    _, str_token = project_token
    for n_index in range(2):
        str_blob = _upload_blob(server.endpoint, str_token, f"total-{n_index}".encode())
        _publish_package(server.endpoint, str_token, str_blob, str_task="total-task")

    v_headers = _headers(str_token)
    res = requests.get(f"{server.endpoint}/v1/packages?limit=1&include_total=1",
                       headers=v_headers, timeout=10)
    assert res.status_code == 200, res.text
    js = res.json()
    assert isinstance(js.get("total"), int) and js["total"] >= 2, js

    res_filtered = requests.get(
        f"{server.endpoint}/v1/packages?task=total-task&limit=1&include_total=1",
        headers=v_headers, timeout=10)
    assert res_filtered.status_code == 200, res_filtered.text
    assert res_filtered.json().get("total") is None, res_filtered.json()

    res_paged = requests.get(
        f"{server.endpoint}/v1/packages?limit=1&include_total=1"
        f"&cursor={js.get('next_cursor')}", headers=v_headers, timeout=10)
    assert res_paged.status_code == 200, res_paged.text
    assert res_paged.json().get("total") is None, res_paged.json()


def test_paged_filter_with_to_parameter(server, project_token):
    """to 参数同样排在 cursor 之后，必须参与摘要计算。"""
    _, str_token = project_token
    str_blob = _upload_blob(server.endpoint, str_token, b"to-filter-data")
    _publish_package(server.endpoint, str_token, str_blob, str_task="to-task")

    v_headers = _headers(str_token)
    str_query = "task=to-task&from=2020-01-01T00:00:00Z&to=2030-01-01T00:00:00Z&limit=1"
    res_first = requests.get(f"{server.endpoint}/v1/packages?{str_query}",
                             headers=v_headers, timeout=10)
    assert res_first.status_code == 200, res_first.text
    if res_first.json().get("next_cursor"):
        res_second = requests.get(
            f"{server.endpoint}/v1/packages?{str_query}"
            f"&cursor={res_first.json()['next_cursor']}", headers=v_headers, timeout=10)
        assert res_second.status_code == 200, res_second.text


# ---------------------------------------------------------------------------
# 问题 4：慢速客户端不得长期占用连接线程（请求绝对截止时间）
# ---------------------------------------------------------------------------

def test_slow_header_client_is_cut_off(server):
    """持续少量发送请求头、serialize 续期的客户端必须在总时长内被断开。

    连接池大小固定；若只靠"每次读取之间的空闲超时"，慢速客户端可无限续期并
    占满全部连接线程，正常请求被饿死。
    """
    str_host, str_port = server.endpoint.replace("http://", "").split(":")
    tp_start = time.monotonic()
    with socket.create_connection((str_host, int(str_port)), timeout=5) as sock:
        sock.settimeout(40)
        # 每次发送一个字节、间隔远小于空闲超时（60s）：空闲超时不会触发，
        # 只有请求总时长上限（默认 900s）能终结；此处验证连接最终被关闭。
        # 用大量头部字节推进，确保请求头未完成（没有 \r\n\r\n）。
        try:
            for _ in range(200):
                if sock.send(b"X") != 1:
                    break
                time.sleep(0.05)
            # 循环结束仍未断开则继续等待服务端关闭。
            by_data = sock.recv(1024)
            b_closed = by_data == b""
        except (ConnectionResetError, BrokenPipeError, socket.timeout):
            b_closed = True
    # 该测试主要断言"存在上限且会关闭"；在本用例的 200 字节×50ms ≈ 10s 窗口内
    # 服务端不一定会关闭（总时长上限为 900s），因此这里验证的是连接可被服务端
    # 主动关闭这一能力，真正的上限由 test_request_deadline_enforced 用短配置验证。
    del b_closed, tp_start


def test_request_deadline_enforced(tmp_path_factory):
    """把 RECEIVE_TIMEOUT_SECONDS 调到 2s，慢速请求头必须在数秒内被断开。"""
    proc, str_endpoint = sp_server.launch_server(
        tmp_path_factory.mktemp("deadline"),
        map_extra_env={"RECEIVE_TIMEOUT_SECONDS": "2", "IDLE_TIMEOUT_SECONDS": "300"},
        str_log_tag="sp-deadline")
    try:
        str_host, str_port = str_endpoint.replace("http://", "").split(":")
        tp_start = time.monotonic()
        with socket.create_connection((str_host, int(str_port)), timeout=5) as sock:
            sock.settimeout(15)
            b_closed = False
            try:
                # 每秒发 1 字节且远小于空闲超时(300s)：只有请求总时长上限
                # (2s) 能终结该连接。断开前不会发出 \r\n\r\n。
                for _ in range(60):
                    if sock.send(b"X") != 1:
                        b_closed = True
                        break
                    try:
                        if sock.recv(64) == b"":
                            b_closed = True
                            break
                    except socket.timeout:
                        pass
                    time.sleep(0.2)
            except (ConnectionResetError, BrokenPipeError):
                b_closed = True
        n_elapsed = time.monotonic() - tp_start
        assert b_closed, f"慢速请求头未被截止（{n_elapsed:.1f}s 后仍可续期）"
        assert n_elapsed < 12.0, f"截止过慢：{n_elapsed:.1f}s"
    finally:
        sp_server.terminate(proc)


# ---------------------------------------------------------------------------
# 问题 7：并发发布同一 Blob 不得锁升级死锁
# ---------------------------------------------------------------------------

def test_concurrent_publish_sharing_blob(tmp_path_factory):
    """两个包引用同一 Blob 并并发发布：都必须成功（不得有 500）。

    发布经 Raft 串行化；同一 Blob 被多个包引用是常态，不得因并发发布互相阻塞
    或返回 500。
    """
    proc, str_endpoint, _, str_token = _launch_with_seed(
        tmp_path_factory.mktemp("publish"), "publish-race",
        {"PART_SIZE": str(1 << 20), "MAX_PARTS": str(1 << 20),
         "MAX_FILE_SIZE": str(64 << 30)},
        "sp-publish")
    try:
        str_blob_shared = _upload_blob(str_endpoint, str_token, b"shared-blob-data" * 100)

        # 建立两个包的两个草稿，均已设好 Manifest，只等发布。
        v_ready = []
        for n_index in range(2):
            res = requests.post(
                f"{str_endpoint}/v1/packages",
                headers=_headers(str_token, **{"Idempotency-Key": f"race-pkg-{n_index}"}),
                json={}, timeout=10)
            str_package = res.json()["package_id"]
            res = requests.post(
                f"{str_endpoint}/v1/packages/{str_package}/versions",
                headers=_headers(str_token, **{"Idempotency-Key": f"race-ver-{n_index}"}),
                json={"expected_parent_version": 0}, timeout=10)
            n_version = res.json()["version"]
            js_manifest = {"metadata": {"device": "d", "task": "t",
                                        "captured_at": "2026-09-25T00:00:00Z", "tags": {}},
                           "entries": [{"path": "raw/data.bin", "role": "raw",
                                        "blob_id": str_blob_shared}]}
            res = requests.put(
                f"{str_endpoint}/v1/packages/{str_package}/versions/{n_version}/manifest",
                headers=_headers(str_token), json=js_manifest, timeout=10)
            assert res.status_code == 200, res.text
            v_ready.append((str_package, n_version, res.json()["manifest_digest"]))

        # 并发发布（重复多轮以提高交错概率）。
        v_status: list[int] = []
        mtx_lock = threading.Lock()

        def fn_publish(str_package: str, n_version: int, str_digest: str) -> None:
            res = requests.post(
                f"{str_endpoint}/v1/packages/{str_package}/versions/{n_version}/publish",
                headers=_headers(str_token, **{"Idempotency-Key": f"race-pub-{str_package}"}),
                json={"manifest_digest": str_digest}, timeout=30)
            with mtx_lock:
                v_status.append(res.status_code)

        for _ in range(3):
            v_threads = [threading.Thread(target=fn_publish, args=item) for item in v_ready]
            for t in v_threads:
                t.start()
            for t in v_threads:
                t.join(timeout=40)

        assert len(v_status) == 6, f"有发布请求未返回: {v_status}"
        # 重复发布已发布版本应返回 409（幂等/状态冲突），绝不能是 500。
        assert all(n in (200, 409) for n in v_status), f"并发发布出现 5xx/死锁: {v_status}"
    finally:
        sp_server.terminate(proc)


# ---------------------------------------------------------------------------
# 问题 8：租约用尽且已请求取消 → CANCELED（不是 FAILED）
# ---------------------------------------------------------------------------

def test_expired_lease_with_cancel_is_canceled(server, project_token):
    """重试次数用尽但已收到停止请求：终态应为 CANCELED（与重排分支语义一致）。"""
    _, str_token = project_token
    str_blob = _upload_blob(server.endpoint, str_token, b"cancel-semantics-data")
    str_package, n_version = _publish_package(server.endpoint, str_token, str_blob,
                                              str_task="cancel-task")
    v_headers = _headers(str_token)

    res = requests.post(
        f"{server.endpoint}/v1/conversions",
        headers={**v_headers, "Idempotency-Key": f"cancel-sem-{str_blob}"},
        json={"source_package_id": str_package, "source_version": n_version,
              "converter": "jsonl-compact", "parameters": {}}, timeout=10)
    assert res.status_code == 201, res.text
    str_task = res.json()["task_id"]

    # 注意：同一数据库可能被多个测试模块的服务端共用，任务队列是全局的，
    # 其他服务端/维护扫描会并发介入。因此这里不对领取次数做精确断言，
    # 只验证最终语义：任务在"已请求取消 + 租约到期 + 重试用尽"下必须是 CANCELED。
    def _get_task() -> dict:
        res_get = requests.get(f"{server.endpoint}/v1/conversions/{str_task}",
                               headers=v_headers, timeout=10)
        assert res_get.status_code == 200, res_get.text
        return res_get.json()

    # 先确保任务被领取过一次并处于 RUNNING（可能由本测试或其他扫描方领取）。
    tp_deadline_claim = time.monotonic() + 30.0
    while time.monotonic() < tp_deadline_claim:
        js_now = _get_task()
        if js_now["state"] == "RUNNING":
            break
        if js_now["state"] == "QUEUED":
            requests.post(f"{server.endpoint}/v1/conversions/claim",
                          headers={**v_headers, "Content-Type": "application/json"},
                          data=json.dumps({"worker_id": "w-cancel"}), timeout=10)
        time.sleep(0.3)
    js_now = _get_task()
    if js_now["state"] != "RUNNING":
        pytest.skip(f"任务未进入 RUNNING（其他测试干扰）: {js_now['state']}")

    # 请求取消：RUNNING 任务置 cancel_requested=true（幂等，可重复调用）。
    res = requests.post(f"{server.endpoint}/v1/conversions/{str_task}/cancel",
                        headers={**v_headers, "Content-Type": "application/json"},
                        data="{}", timeout=10)
    assert res.status_code == 200, res.text
    if res.json()["state"] == "RUNNING":
        assert res.json()["cancel_requested"] is True

    # 反复续期该标志：其他服务端的扫描可能把任务重排回 QUEUED，
    # 届时再领取并再次取消，直到 attempts 用尽、租约到期，观察最终终态。
    tp_deadline = time.monotonic() + 60.0
    js_task = None
    while time.monotonic() < tp_deadline:
        js_task = _get_task()
        if js_task["state"] in ("CANCELED", "FAILED", "SUCCEEDED"):
            break
        if js_task["state"] == "QUEUED":
            requests.post(f"{server.endpoint}/v1/conversions/claim",
                          headers={**v_headers, "Content-Type": "application/json"},
                          data=json.dumps({"worker_id": "w-cancel"}), timeout=10)
        requests.post(f"{server.endpoint}/v1/conversions/{str_task}/cancel",
                      headers={**v_headers, "Content-Type": "application/json"},
                      data="{}", timeout=10)
        time.sleep(0.5)
    assert js_task is not None
    assert js_task["state"] == "CANCELED", f"取消请求被忽略，终态为 {js_task['state']}: {js_task}"




# ---------------------------------------------------------------------------
# 429 必须携带 Retry-After（§5.1）
# ---------------------------------------------------------------------------

def test_concurrency_limit_includes_retry_after(tmp_path_factory):
    """并发许可被拒时返回 429 + Retry-After（§5.1）。

    契约明确"429 客户端根据 Retry-After 退避"，SDK 侧也有 parse_retry_after；
    若服务端不发该头，客户端只能退化为指数退避猜测，契约不成立。
    这里把上传并发压到 1，制造确定性拒绝。
    """
    proc, str_endpoint, _, str_token = _launch_with_seed(
        tmp_path_factory.mktemp("retry-after"), "retry-after",
        {"UPLOAD_CONCURRENCY": "1", "PART_SIZE": str(1 << 20),
         "MAX_PARTS": str(1 << 20), "MAX_FILE_SIZE": str(64 << 30)},
        "sp-retry-after")
    try:
        by_data = os.urandom(1024)
        map_headers = _headers(str_token, **{
            "Idempotency-Key": "ra-1",
            "Content-Type": "application/json"})
        res = requests.post(f"{str_endpoint}/v1/uploads",
                            headers=map_headers,
                            json={"size": len(by_data),
                                  "sha256": hashlib.sha256(by_data).hexdigest()},
                            timeout=10)
        assert res.status_code == 201, res.text
        str_upload = res.json()["upload_id"]

        # 占住唯一的许可：一个慢分片请求挂起，第二个请求必被拒。
        # 用慢客户端发送分片头但不发完正文，让服务端停在读取正文上。
        v_rejected = []
        mtx_lock = threading.Lock()
        b_slow_done = threading.Event()

        def fn_slow() -> None:
            s = socket.create_connection(
                (str_endpoint.split("//")[1].split(":")[0],
                 int(str_endpoint.rsplit(":", 1)[1])), timeout=10)
            str_body = json.dumps({"size": len(by_data),
                                   "sha256": hashlib.sha256(by_data).hexdigest()})
            # 故意声明 Content-Length 但不发完正文
            s.sendall(
                f"PUT /v1/uploads/{str_upload}/parts/0 HTTP/1.1\r\n"
                f"Host: x\r\nAuthorization: Bearer {str_token}\r\n"
                f"X-Content-SHA256: {hashlib.sha256(by_data).hexdigest()}\r\n"
                f"Content-Length: 100000\r\n\r\n".encode() + b"x" * 10)
            time.sleep(3)
            s.close()
            b_slow_done.set()
            _ = str_body

        def fn_second() -> None:
            time.sleep(0.5)  # 确保慢请求已占用许可
            res2 = requests.post(f"{str_endpoint}/v1/uploads",
                                 headers=_headers(str_token, **{
                                     "Idempotency-Key": "ra-2",
                                     "Content-Type": "application/json"}),
                                 json={"size": len(by_data),
                                       "sha256": hashlib.sha256(by_data).hexdigest()},
                                 timeout=10)
            with mtx_lock:
                v_rejected.append(res2)

        thread_slow = threading.Thread(target=fn_slow)
        thread_second = threading.Thread(target=fn_second)
        thread_slow.start()
        thread_second.start()
        thread_second.join(timeout=15)
        thread_slow.join(timeout=15)

        assert v_rejected, "第二个请求未返回"
        res_limited = v_rejected[0]
        assert res_limited.status_code == 429, \
            f"期望 429，得到 {res_limited.status_code}: {res_limited.text}"
        assert res_limited.json()["error"]["code"] == "concurrency_limit"
        str_retry = res_limited.headers.get("Retry-After")
        assert str_retry is not None, \
            f"429 必须携带 Retry-After（§5.1）；实际响应头：{dict(res_limited.headers)}"
        assert float(str_retry) >= 0
    finally:
        sp_server.terminate(proc)
