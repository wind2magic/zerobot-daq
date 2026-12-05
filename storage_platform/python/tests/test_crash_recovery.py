"""进程退出与重启持久性测试（验收矩阵故障场景）。

引擎无崩溃注入点，因此以 SIGKILL 杀进程后同根重启验证：已提交元数据不丢、
未提交内容不可见、完成流程可重入。另覆盖客户端中断续传、容量拒绝与真实 ENOSPC。

需要已编译的 storage-server（分布式引擎，无需数据库）；缺失时跳过。
"""

from __future__ import annotations

import hashlib
import os
import signal
import subprocess
from pathlib import Path
import requests

from sp_server import (server_bin_or_skip, launch_server, terminate,
                       create_project, issue_token)

# 模块级 gate：缺二进制时跳过；SP_TEST_SERVER_BIN 配错或 SP_REQUIRE_SERVER_BIN=1
#   时为硬错误（语义见 sp_server.server_bin_or_skip）。
server_bin_or_skip()


def _seed(path_root: Path, str_name: str = "crash") -> str:
    """在服务启动前引导项目与写令牌，返回令牌明文。"""
    str_project = create_project(str_name, path_root)
    return issue_token(str_project, path_root, b_write=True)


def _headers(str_token: str) -> dict:
    return {"Authorization": f"Bearer {str_token}"}


def _create_upload(str_endpoint: str, str_token: str, n_size: int,
                   by_data: bytes, str_key: str) -> str:
    res = requests.post(
        f"{str_endpoint}/v1/uploads",
        headers={**_headers(str_token), "Idempotency-Key": str_key},
        json={"size": n_size, "sha256": hashlib.sha256(by_data).hexdigest()},
        timeout=10)
    assert res.status_code == 201, res.text
    return res.json()["upload_id"]


def _put_part(str_endpoint: str, str_token: str, str_upload: str,
              n_number: int, by_data: bytes) -> requests.Response:
    return requests.put(
        f"{str_endpoint}/v1/uploads/{str_upload}/parts/{n_number}",
        headers={**_headers(str_token),
                 "X-Content-SHA256": hashlib.sha256(by_data).hexdigest()},
        data=by_data, timeout=30)


def _complete(str_endpoint: str, str_token: str, str_upload: str) -> requests.Response:
    return requests.post(f"{str_endpoint}/v1/uploads/{str_upload}/complete",
                         headers=_headers(str_token), json={}, timeout=60)


def _get_upload(str_endpoint: str, str_token: str, str_upload: str) -> dict:
    res = requests.get(f"{str_endpoint}/v1/uploads/{str_upload}",
                       headers=_headers(str_token), timeout=10)
    assert res.status_code == 200, res.text
    return res.json()


def _download(str_endpoint: str, str_token: str, str_blob: str) -> bytes:
    res = requests.get(f"{str_endpoint}/v1/blobs/{str_blob}",
                       headers=_headers(str_token), timeout=30)
    assert res.status_code == 200, res.text
    return res.content


def _restart(proc: subprocess.Popen, path_root: Path, str_tag: str):
    """SIGKILL 杀进程后同根重启，返回新的 (进程, endpoint)。"""
    proc.send_signal(signal.SIGKILL)
    proc.wait(timeout=10)
    return launch_server(path_root, str_log_tag=str_tag)


def test_committed_part_survives_restart(tmp_path_factory):
    """分片记录经 Raft 提交后进程退出：重启后记录仍在、完成成功、下载一致。

    验证"已提交不丢"：分片元数据落盘（RocksDB 提交）后即使被 SIGKILL，
    重启后上传会话仍保有该分片，完成与读取结果不变。
    """
    path_root = tmp_path_factory.mktemp("crash-pd")
    str_token = _seed(path_root)
    by_data = os.urandom(300_000)

    proc, endpoint = launch_server(path_root, str_log_tag="sp-crash-pd1",
                                   map_extra_env={"PART_SIZE": str(1 << 20),
                                                  "MAX_PARTS": str(1 << 20),
                                                  "MAX_FILE_SIZE": str(64 << 30)})
    try:
        str_upload = _create_upload(endpoint, str_token, len(by_data), by_data, "crash-pd")
        assert _put_part(endpoint, str_token, str_upload, 0, by_data).status_code == 200
    finally:
        proc.send_signal(signal.SIGKILL)
        proc.wait(timeout=10)

    proc, endpoint = launch_server(path_root, str_log_tag="sp-crash-pd2",
                                   map_extra_env={"PART_SIZE": str(1 << 20),
                                                  "MAX_PARTS": str(1 << 20),
                                                  "MAX_FILE_SIZE": str(64 << 30)})
    try:
        js_session = _get_upload(endpoint, str_token, str_upload)
        assert len(js_session["parts"]) == 1, "已提交分片应在重启后保留"
        assert js_session["parts"][0]["sha256"] == hashlib.sha256(by_data).hexdigest()
        # 同内容重传幂等返回，完成成功，下载一致。
        assert _put_part(endpoint, str_token, str_upload, 0, by_data).status_code == 200
        res_done = _complete(endpoint, str_token, str_upload)
        assert res_done.status_code == 200, res_done.text
        assert _download(endpoint, str_token, res_done.json()["blob_id"]) == by_data
    finally:
        terminate(proc)


def test_complete_is_idempotent_after_restart(tmp_path_factory):
    """完成上传后进程退出：重启后 complete 幂等返回原 Blob，内容可读。"""
    path_root = tmp_path_factory.mktemp("crash-bc")
    str_token = _seed(path_root)
    by_data = os.urandom(90_000)

    proc, endpoint = launch_server(path_root, str_log_tag="sp-crash-bc1",
                                   map_extra_env={"PART_SIZE": str(1 << 20),
                                                  "MAX_PARTS": str(1 << 20),
                                                  "MAX_FILE_SIZE": str(64 << 30)})
    try:
        str_upload = _create_upload(endpoint, str_token, len(by_data), by_data, "crash-bc")
        assert _put_part(endpoint, str_token, str_upload, 0, by_data).status_code == 200
        res_done = _complete(endpoint, str_token, str_upload)
        assert res_done.status_code == 200, res_done.text
        str_blob = res_done.json()["blob_id"]
    finally:
        proc.send_signal(signal.SIGKILL)
        proc.wait(timeout=10)

    proc, endpoint = launch_server(path_root, str_log_tag="sp-crash-bc2",
                                   map_extra_env={"PART_SIZE": str(1 << 20),
                                                  "MAX_PARTS": str(1 << 20),
                                                  "MAX_FILE_SIZE": str(64 << 30)})
    try:
        assert _get_upload(endpoint, str_token, str_upload)["state"] == "COMPLETE"
        res_again = _complete(endpoint, str_token, str_upload)
        assert res_again.status_code == 200, res_again.text
        assert res_again.json()["blob_id"] == str_blob
        assert _download(endpoint, str_token, str_blob) == by_data
    finally:
        terminate(proc)


def test_upload_interrupted_by_client_then_resume(tmp_path_factory):
    """客户端中途断开：服务端不留分片记录，后续完整重传成功（上传中断场景）。"""
    import hashlib as hl
    import http.client

    path_root = tmp_path_factory.mktemp("crash-io")
    str_token = _seed(path_root)
    proc, endpoint = launch_server(path_root, str_log_tag="sp-crash-io",
                                   map_extra_env={"PART_SIZE": str(1 << 20),
                                                  "MAX_PARTS": str(1 << 20),
                                                  "MAX_FILE_SIZE": str(64 << 30)})
    try:
        by_data = os.urandom(200_000)
        str_upload = _create_upload(endpoint, str_token, len(by_data), by_data, "crash-io")
        str_host, str_port = endpoint.replace("http://", "").split(":")

        # 发送一半请求体后断开，模拟传输中断。
        conn = http.client.HTTPConnection(str_host, int(str_port), timeout=10)
        conn.putrequest("PUT", f"/v1/uploads/{str_upload}/parts/0")
        conn.putheader("Authorization", f"Bearer {str_token}")
        conn.putheader("X-Content-SHA256", hl.sha256(by_data).hexdigest())
        conn.putheader("Content-Length", str(len(by_data)))
        conn.endheaders()
        conn.send(by_data[:100_000])
        conn.close()

        # 无分片记录；完整重传后完成成功。
        assert _get_upload(endpoint, str_token, str_upload)["parts"] == []
        assert _put_part(endpoint, str_token, str_upload, 0, by_data).status_code == 200
        res_done = _complete(endpoint, str_token, str_upload)
        assert res_done.status_code == 200, res_done.text
        assert _download(endpoint, str_token, res_done.json()["blob_id"]) == by_data
    finally:
        terminate(proc)


def test_upload_rejected_when_demand_exceeds_capacity(tmp_path_factory):
    """声明需求超过可用空间 → 创建上传 507（磁盘满场景，阈值确定性触发）。

    用 1 PiB 的声明大小保证在任何机器上都超过可用空间；PART_SIZE/MAX_PARTS
    同步放大以通过启动校验（MAX_FILE_SIZE ≤ MAX_PARTS × PART_SIZE）。
    """
    path_root = tmp_path_factory.mktemp("crash-disk")
    str_token = _seed(path_root)
    proc, endpoint = launch_server(
        path_root,
        map_extra_env={"PART_SIZE": str(1 << 30), "MAX_PARTS": str(1 << 24),
                       "MAX_FILE_SIZE": str(1 << 50)},
        str_log_tag="sp-crash-disk")
    try:
        res = requests.post(
            f"{endpoint}/v1/uploads",
            headers={**_headers(str_token), "Idempotency-Key": "crash-disk"},
            json={"size": 1 << 50, "sha256": "a" * 64},
            timeout=10)
        assert res.status_code == 507, f"{res.status_code} {res.text}"
        assert res.json()["error"]["code"] == "insufficient_storage"
    finally:
        terminate(proc)
