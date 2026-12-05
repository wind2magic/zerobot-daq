"""B5-6.9-01（**服务端**部分）：claim/renew 成功响应带 `lease_remaining_ms`。

条目正文（docs/code-review-remediation-plan.md §6.9）与整批开发设计 §8.1 的判据：审计确认
全仓 `lease_remaining_ms` 只在 `web/` 命中、`src/**` 零命中——服务端从不返回该字段，
于是 Web 侧"用服务端剩余租期配合 RTT 排程"的判据在生产上恒走"旧服固定 10s"兼容分支
（只在桩上成立）。§8.1 要求 claim/renew 成功响应新增该字段（非负整数），由服务端以**该响应
对应的最终 expires_at** 与服务器此刻时间计算，浏览器不得用本机墙钟推 TTL。

本文件用**真实二进制**验证：
- claim / renew 成功响应含 `lease_remaining_ms`，是 `parseLeaseRemaining` 认的"非负整数"
  （web/src/annotation/model.ts：`typeof number && Number.isInteger && >= 0` ⇒ kind="ok"）；
- 数值与同响应的 `expires_at` 减服务端此刻一致（不是客户端墙钟推的）；
- renew 按**生效后的新期限**给值（不是陈旧的预填期限）；
- 同一租约的剩余随时间**单调减少**（用只读 GET episode 的 `lease` 对象观察同一期限——
  claim/renew 每次都会把期限推到新时刻，单看它们观察不到递减）；
- 失败响应（409）不带该字段：§8.1 只对成功响应新增。

需要已编译的 storage-server；缺二进制时整模块跳过。`ANNOTATION_LEASE_SECONDS=30`
（配置下限）压住等待时间。
"""

from __future__ import annotations

import time
import types
from datetime import datetime, timezone

import pytest
import requests

import sp_server
from tests.test_annotation_smoke import (_program_session, _publish_preview,
                                         _publish_v3_source, k_password)

# 模块级 gate：缺二进制时跳过；SP_TEST_SERVER_BIN 配错或 SP_REQUIRE_SERVER_BIN=1
#   时为硬错误（语义见 sp_server.server_bin_or_skip）。
sp_server.server_bin_or_skip()

k_lease_seconds = 30
k_lease_ms = k_lease_seconds * 1000


@pytest.fixture(scope="module")
def server(tmp_path_factory):
    path_root = tmp_path_factory.mktemp("annot-remaining")
    str_project = sp_server.bootstrap_project("remaining", path_root)
    sp_server.bootstrap_user("anna", k_password, [(str_project, True)], path_root)
    proc, str_endpoint = sp_server.launch_distributed_server(
        path_root, map_extra_env={"ANNOTATION_LEASE_SECONDS": str(k_lease_seconds)},
        str_log_tag="sp-annot-remaining")
    try:
        yield types.SimpleNamespace(endpoint=str_endpoint, root=path_root, project=str_project)
    finally:
        sp_server.terminate(proc)


def _ready_source(server, h: dict, str_key_prefix: str) -> tuple[str, int, int]:
    """发源包 + 准备 + 用公开 Worker 接口回报 SUCCEEDED，返回 (包, 版本, 预览版本)。"""
    str_pkg, n_ver = _publish_v3_source(server, h)
    res_prep = requests.post(
        f"{server.endpoint}/v1/packages/{str_pkg}/versions/{n_ver}/annotation/prepare",
        headers={**h, "Idempotency-Key": f"{str_key_prefix}-prep"}, json={}, timeout=30)
    assert res_prep.status_code == 202, res_prep.text
    str_task = res_prep.json()["task_id"]
    str_preview, n_preview = _publish_preview(server, h, str_pkg, n_ver,
                                              "previews/episodes/000000/cam0.mp4")
    res_claim_task = requests.post(f"{server.endpoint}/v1/conversions/claim", headers=h,
                                   json={"worker_id": "remaining-worker"}, timeout=30)
    assert res_claim_task.status_code == 200, res_claim_task.text
    res_complete = requests.post(
        f"{server.endpoint}/v1/conversions/{str_task}/complete", headers=h, timeout=30,
        json={"worker_id": "remaining-worker", "result_package_id": str_preview,
              "result_version": n_preview, "converter_version": "test"})
    assert res_complete.status_code == 200, res_complete.text
    js_cap = requests.get(
        f"{server.endpoint}/v1/packages/{str_pkg}/versions/{n_ver}/annotation",
        headers=h, timeout=30).json()
    assert js_cap["preparation"]["state"] == "READY", js_cap
    return str_pkg, n_ver, n_preview


@pytest.fixture(scope="module")
def ready(server):
    h = _program_session(server)
    str_pkg, n_ver, n_preview = _ready_source(server, h, "remaining")
    return types.SimpleNamespace(endpoint=server.endpoint, headers=h, pkg=str_pkg,
                                 version=n_ver, preview_version=n_preview)


def _claim(ready, n_episode: int = 0) -> dict:
    res = requests.post(
        f"{ready.endpoint}/v1/packages/{ready.pkg}/annotation/episodes/{n_episode}/claim",
        headers=ready.headers, json={}, timeout=30)
    assert res.status_code == 201, res.text
    return res.json()


def _get_episode(ready, n_episode: int = 0) -> dict:
    res = requests.get(
        f"{ready.endpoint}/v1/packages/{ready.pkg}/versions/{ready.version}"
        f"/annotation/episodes/{n_episode}", headers=ready.headers, timeout=30)
    assert res.status_code == 200, res.text
    return res.json()


def _is_non_negative_int(v_value) -> bool:
    """与 web/src/annotation/model.ts 的 parseLeaseRemaining 完全同口径。"""
    return isinstance(v_value, int) and not isinstance(v_value, bool) and v_value >= 0


def _utc_ms(str_rfc3339: str) -> int:
    return int(datetime.strptime(str_rfc3339, "%Y-%m-%dT%H:%M:%SZ")
               .replace(tzinfo=timezone.utc).timestamp() * 1000)


def test_claim_and_renew_return_lease_remaining_ms(ready):
    """claim/renew 成功响应带非负整数 `lease_remaining_ms`，与 expires_at 期限一致。"""
    n_sent_ms = int(time.time() * 1000)
    js_claim = _claim(ready)
    assert "expires_at" in js_claim, js_claim
    n_remaining = js_claim.get("lease_remaining_ms")
    assert _is_non_negative_int(n_remaining), (
        f"claim 响应缺/坏了 lease_remaining_ms（Web 会当旧服固定 10s）：{js_claim.keys()}")
    assert 0 < n_remaining <= k_lease_ms, f"剩余越界：{n_remaining}"

    # 由服务端按**该响应的最终 expires_at** 算：与 expires_at 减服务端此刻在一秒截断
    # 误差内一致（客户端与服务器同机同钟；若由浏览器墙钟推则这里量不出这个关系）。
    n_until_expires = _utc_ms(js_claim["expires_at"]) - n_sent_ms
    assert -1500 <= n_remaining - n_until_expires <= 1500, (
        f"remaining({n_remaining}) 与 expires_at 期限({n_until_expires}) 不一致")

    res_renew = requests.post(
        f"{ready.endpoint}/v1/packages/{ready.pkg}/annotation/episodes/0/claim/renew",
        headers=ready.headers, json={"lease_token": js_claim["lease_token"]}, timeout=30)
    assert res_renew.status_code == 200, res_renew.text
    js_renew = res_renew.json()
    n_renew = js_renew.get("lease_remaining_ms")
    assert _is_non_negative_int(n_renew), js_renew
    # 续租把期限推到**新的时刻**，因此给出接近完整租期的新剩余，而不是继承 claim 时的值。
    # 容差覆盖 claim→renew 之间实际流逝的时间与 expires_at 的秒级截断（并行跑套件时
    # 这一步可能已过 1 秒以上，所以不能要求它 >= claim 时的剩余）。
    assert k_lease_ms - 2500 <= n_renew <= k_lease_ms, (
        f"renew 的剩余({n_renew}) 未按生效后的新期限给出（claim 时 {n_remaining}，租期 {k_lease_ms}）")

    # 只读 GET 也带同一租约的剩余（观察单调递减的入口）。
    js_episode = _get_episode(ready)
    n_read = js_episode.get("lease", {}).get("lease_remaining_ms")
    assert _is_non_negative_int(n_read), js_episode.get("lease")
    assert 0 < n_read <= k_lease_ms

    # 释放（204，无正文）不得凭空出现该字段。
    res_release = requests.delete(
        f"{ready.endpoint}/v1/packages/{ready.pkg}/annotation/episodes/0/claim",
        headers=ready.headers, json={"lease_token": js_claim["lease_token"]}, timeout=30)
    assert res_release.status_code == 204, res_release.text
    assert res_release.content in (b"", b"null"), res_release.content


def test_lease_remaining_decreases_monotonically_on_same_lease(ready):
    """同一租约（同一 expires_at）的剩余随时间单调减少，且失败响应不带该字段。"""
    js_claim = _claim(ready)
    js_first = _get_episode(ready)
    js_lease_first = js_first.get("lease", {})
    n_first = js_lease_first.get("lease_remaining_ms")
    assert _is_non_negative_int(n_first), js_lease_first

    time.sleep(2.2)

    js_second = _get_episode(ready)
    js_lease_second = js_second.get("lease", {})
    n_second = js_lease_second.get("lease_remaining_ms")
    assert _is_non_negative_int(n_second), js_lease_second
    # 同一期限：两次读取的是同一个租约（不是各自重算的旧值）。
    assert js_lease_first["expires_at"] == js_lease_second["expires_at"], (
        f"租约期限在两次读取间变化：{js_lease_first['expires_at']} → "
        f"{js_lease_second['expires_at']}")
    assert n_second < n_first, f"剩余未随时间减少：{n_first} → {n_second}"
    assert n_first - n_second >= 1000, f"剩余递减幅度不足一秒：{n_first} → {n_second}"

    # 409 lease_conflict 只带 holder（展示名 + 到期时间），不带剩余（§8.1 只对成功响应新增）。
    res_conflict = requests.post(
        f"{ready.endpoint}/v1/packages/{ready.pkg}/annotation/episodes/0/claim/renew",
        headers=ready.headers, json={"lease_token": "0" * 64}, timeout=30)
    assert res_conflict.status_code == 409, res_conflict.text
    assert "lease_remaining_ms" not in res_conflict.json(), res_conflict.text

    res_release = requests.delete(
        f"{ready.endpoint}/v1/packages/{ready.pkg}/annotation/episodes/0/claim",
        headers=ready.headers, json={"lease_token": js_claim["lease_token"]}, timeout=30)
    assert res_release.status_code == 204, res_release.text
