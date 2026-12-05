"""旧 Token 弃用响应头的附着点（批次 5 §6.2-08 后半，开发设计 §3.3）。

判据：认证成功的旧 Token 标记进入请求上下文，Deprecation/Sunset 在**最终响应整理阶段**
统一附着——业务处理报错（4xx/5xx 响应体被替换）也必须保留两头；认证未成功不附。

需要已编译的 storage-server；未满足时跳过。
"""

from __future__ import annotations

import uuid

import pytest
import requests as rq

import sp_server

sp_server.server_bin_or_skip()

k_sunset = "Fri, 31 Dec 2027 23:59:59 GMT"


@pytest.fixture(scope="module")
def server(tmp_path_factory):
    path_root = tmp_path_factory.mktemp("storage-legacy-header")
    str_suffix = uuid.uuid4().hex[:8]
    str_project = sp_server.create_project(f"legacy-header-{str_suffix}", path_root)
    str_token = sp_server.bootstrap_token(str_project, path_root, b_write=True)
    proc, str_endpoint = sp_server.launch_server(
        path_root,
        map_extra_env={"AUTH_LEGACY_TOKEN_MODE": "shadow", "AUTH_LEGACY_SUNSET": k_sunset},
        str_log_tag="sp-legacy-header")
    yield {"endpoint": str_endpoint, "token": str_token, "project": str_project}
    sp_server.terminate(proc)


def test_success_response_carries_deprecation_headers(server):
    res = rq.get(f"{server['endpoint']}/v1/packages", timeout=30,
                 headers={"Authorization": f"Bearer {server['token']}"})
    assert res.status_code == 200, res.text
    assert res.headers.get("Deprecation") == "true", res.headers
    assert res.headers.get("Sunset") == k_sunset, res.headers


def test_error_response_keeps_deprecation_headers(server):
    """业务报错会替换响应对象：弃用头必须在最终整理阶段附着，否则 404 上会丢失。"""
    res = rq.get(f"{server['endpoint']}/v1/blobs/{uuid.uuid4().hex}", timeout=30,
                 headers={"Authorization": f"Bearer {server['token']}"})
    assert res.status_code == 404, res.text
    assert res.headers.get("Deprecation") == "true", res.headers
    assert res.headers.get("Sunset") == k_sunset, res.headers


def test_unauthenticated_response_has_no_deprecation_headers(server):
    """认证未成功不附弃用头（否则会诱导客户端以为旧 Token 已被接受）。"""
    res = rq.get(f"{server['endpoint']}/v1/packages", timeout=30,
                 headers={"Authorization": "Bearer " + "ab" * 32})
    assert res.status_code == 401, res.text
    assert res.json()["error"]["code"] == "unauthorized", res.text
    assert "Deprecation" not in res.headers, res.headers
    assert "Sunset" not in res.headers, res.headers

