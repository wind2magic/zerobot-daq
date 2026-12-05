"""api.md §转换任务的两个字段校验：`parameters` 必须是 JSON 对象且 ≤256 KiB、`progress` 0–100。

原先服务端不校验（api.md 有对应「实现现状」注记），现已落地。
"""

from __future__ import annotations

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
    path_root = tmp_path_factory.mktemp("storage-convval")
    str_suffix = uuid.uuid4().hex[:8]
    str_project = sp_server.create_project(f"convval-{str_suffix}", path_root)
    str_token = sp_server.issue_token(str_project, path_root, b_write=True)
    proc, str_endpoint = sp_server.launch_server(path_root, str_log_tag="sp-convval-server")
    try:
        yield types.SimpleNamespace(endpoint=str_endpoint, root=path_root, token=str_token)
    finally:
        sp_server.terminate(proc)


def test_parameters_must_be_object_and_bounded(server):
    hdr = {"Authorization": f"Bearer {server.token}", "Idempotency-Key": f"convval-{uuid.uuid4().hex}"}
    js_base = {"source_package_id": "a" * 32, "source_version": 1, "converter": "jsonl-compact"}

    # 合法的空对象：校验通过 → 走到引擎（源包不存在 → 404）。
    res_ok = rq.post(f"{server.endpoint}/v1/conversions", headers=hdr,
                     json={**js_base, "parameters": {}}, timeout=30)
    assert res_ok.status_code == 404, res_ok.text

    # 非对象 → 400 invalid_request。
    res_arr = rq.post(f"{server.endpoint}/v1/conversions", headers=hdr,
                      json={**js_base, "parameters": []}, timeout=30)
    assert res_arr.status_code == 400, res_arr.text
    assert res_arr.json()["error"]["code"] == "invalid_request", res_arr.text

    # 序列化后超过 256 KiB → 400 invalid_request。
    res_big = rq.post(f"{server.endpoint}/v1/conversions", headers=hdr,
                      json={**js_base, "parameters": {"blob": "x" * (300 * 1024)}}, timeout=60)
    assert res_big.status_code == 400, res_big.text
    assert res_big.json()["error"]["code"] == "invalid_request", res_big.text


def test_heartbeat_progress_is_bounded(server):
    hdr = {"Authorization": f"Bearer {server.token}"}
    str_task = "b" * 32

    # 合法进度：校验通过 → 引擎找不到任务（404）。
    res_ok = rq.post(f"{server.endpoint}/v1/conversions/{str_task}/heartbeat", headers=hdr,
                     json={"worker_id": "w-1", "progress": 50}, timeout=30)
    assert res_ok.status_code == 404, res_ok.text

    # 超过 100 → 400 invalid_request。
    res_bad = rq.post(f"{server.endpoint}/v1/conversions/{str_task}/heartbeat", headers=hdr,
                      json={"worker_id": "w-1", "progress": 101}, timeout=30)
    assert res_bad.status_code == 400, res_bad.text
    assert res_bad.json()["error"]["code"] == "invalid_request", res_bad.text
