"""shadow 模式下旧 Token 命中指标的累加时机（批次 5 §6.2-03，开发设计 §3.3）。

判据：`sp_auth_legacy_token_requests_total` 必须在**旧 Token 认证成功之后**递增；
随机/无效 Bearer 与"认证成功但写权限不足"的请求都不得计数——否则"观察该指标归零再切
reject"的升级判据永远达不到。

需要已编译的 storage-server；未满足时跳过。
"""

from __future__ import annotations

import uuid

import pytest
import requests as rq

import sp_server

sp_server.server_bin_or_skip()


def _legacy_hits(str_endpoint: str) -> float:
    """读 /metrics 的 sp_auth_legacy_token_requests_total（回环且未设 METRICS_TOKEN 时可读）。"""
    res = rq.get(f"{str_endpoint}/metrics", timeout=30)
    assert res.status_code == 200, res.text
    for str_line in res.text.splitlines():
        if str_line.startswith("sp_auth_legacy_token_requests_total"):
            return float(str_line.rsplit(" ", 1)[-1])
    return 0.0


@pytest.fixture(scope="module")
def server(tmp_path_factory):
    path_root = tmp_path_factory.mktemp("storage-legacy-metric")
    str_suffix = uuid.uuid4().hex[:8]
    str_project = sp_server.create_project(f"legacy-metric-{str_suffix}", path_root)
    str_token_read = sp_server.bootstrap_token(str_project, path_root, b_write=False)
    str_token_write = sp_server.bootstrap_token(str_project, path_root, b_write=True)
    proc, str_endpoint = sp_server.launch_server(
        path_root, map_extra_env={"AUTH_LEGACY_TOKEN_MODE": "shadow"},
        str_log_tag="sp-legacy-metric")
    yield {"endpoint": str_endpoint, "token_read": str_token_read,
           "token_write": str_token_write}
    sp_server.terminate(proc)


def test_random_bearer_is_not_counted_and_success_is(server):
    str_endpoint = server["endpoint"]
    d_before = _legacy_hits(str_endpoint)

    # 随机 Bearer 不是旧 Token：401 unauthorized，不污染命中指标。
    res_random = rq.get(f"{str_endpoint}/v1/packages", timeout=30,
                        headers={"Authorization": "Bearer " + "ab" * 32})
    assert res_random.status_code == 401, res_random.text
    assert res_random.json()["error"]["code"] == "unauthorized", res_random.text
    assert _legacy_hits(str_endpoint) == d_before, "随机 Bearer 被计入旧 Token 命中指标"

    # 认证成功但写权限不足：不是"成功调用"，同样不计数。
    res_forbidden = rq.post(f"{str_endpoint}/v1/packages", timeout=30,
                            headers={"Authorization": f"Bearer {server['token_read']}",
                                     "Idempotency-Key": uuid.uuid4().hex},
                            json={})
    assert res_forbidden.status_code == 403, res_forbidden.text
    assert _legacy_hits(str_endpoint) == d_before, "写权限不足的请求被计入旧 Token 命中指标"

    # 合法旧 Token 认证成功：计一次，并附弃用头。
    res_ok = rq.get(f"{str_endpoint}/v1/packages", timeout=30,
                    headers={"Authorization": f"Bearer {server['token_write']}"})
    assert res_ok.status_code == 200, res_ok.text
    assert _legacy_hits(str_endpoint) == d_before + 1, "合法旧 Token 成功调用未计数"

