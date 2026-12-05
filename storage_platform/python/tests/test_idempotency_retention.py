"""幂等记录保留期用例（api.md 幂等约定 + IDEMPOTENCY_TTL_SECONDS）。

需要真实维护线程按 EXPIRE_SWEEP_SECONDS 周期运行：记录到期后被 Leader 经 Raft 回收，
此后同键请求按新请求执行；记录存在期间同键同内容仍回放原结果（过期只影响存储，
不改幂等语义）。
"""

import time
import types

import pytest
import requests as rq

from tests import sp_server

# 模块级 gate：缺二进制时跳过；SP_TEST_SERVER_BIN 配错或 SP_REQUIRE_SERVER_BIN=1
#   时为硬错误（语义见 sp_server.server_bin_or_skip）。
sp_server.server_bin_or_skip()


@pytest.fixture(scope="module")
def server(tmp_path_factory):
    path_root = tmp_path_factory.mktemp("storage-idem")
    str_project = sp_server.create_project("idem", path_root)
    str_token = sp_server.issue_token(str_project, path_root, b_write=True)
    proc, str_endpoint = sp_server.launch_server(
        path_root,
        map_extra_env={
            "IDEMPOTENCY_TTL_SECONDS": "1",
            "EXPIRE_SWEEP_SECONDS": "1",
        },
        str_log_tag="sp-idem-server")
    try:
        yield types.SimpleNamespace(endpoint=str_endpoint, root=path_root,
                                    project=str_project, token=str_token)
    finally:
        sp_server.terminate(proc)


def test_idempotency_record_expires_and_is_swept(server):
    h = {"Authorization": f"Bearer {server.token}"}
    str_key = "retention-key-1"
    res1 = rq.post(f"{server.endpoint}/v1/packages",
                   headers={**h, "Idempotency-Key": str_key}, json={}, timeout=30)
    assert res1.status_code == 201, res1.text
    str_pkg1 = res1.json()["package_id"]

    # 保留期内：同键同内容仍回放原结果（同一个包）。
    res2 = rq.post(f"{server.endpoint}/v1/packages",
                   headers={**h, "Idempotency-Key": str_key}, json={}, timeout=30)
    assert res2.status_code == 201, res2.text
    assert res2.json()["package_id"] == str_pkg1, "保留期内同键必须回放原结果"

    # 等到期回收（TTL=1s、扫描周期=1s）：此后同键按新请求执行，产生新的包。
    str_pkg_later = str_pkg1
    tp_deadline = time.monotonic() + 30
    while time.monotonic() < tp_deadline:
        time.sleep(1.0)
        res = rq.post(f"{server.endpoint}/v1/packages",
                      headers={**h, "Idempotency-Key": str_key}, json={}, timeout=30)
        assert res.status_code == 201, res.text
        str_pkg_later = res.json()["package_id"]
        if str_pkg_later != str_pkg1:
            break
    assert str_pkg_later != str_pkg1, (
        "幂等记录到期后应被维护循环回收：同键请求要按新请求执行（产生新包）")
