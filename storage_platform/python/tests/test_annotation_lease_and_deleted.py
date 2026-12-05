"""标注租约过期与"最新版本被删除"两条契约的回归（docs/lerobot-annotation-design.md §4.2/§5）。

- §4.2：租约过期后 renew 与 submit 都必须 409 `lease_conflict`（此前只有 draft 校验过期）。
- §5：最新版本被删除/回收后，领取与提交都必须拒绝（`version_deleted`）。

用 `ANNOTATION_LEASE_SECONDS=30`（配置下限）把等待压到 31 秒；其余复用 smoke 用例的
辅助函数（发源包 / 发预览包 / 程序会话），只绕过媒体生成。
"""

from __future__ import annotations

import time
import types

import pytest
import requests

import sp_server
from tests.test_annotation_smoke import (_program_session, _publish_preview,
                                         _publish_v3_source, k_password)


# 模块级 gate：缺二进制时跳过；SP_TEST_SERVER_BIN 配错或 SP_REQUIRE_SERVER_BIN=1
#   时为硬错误（语义见 sp_server.server_bin_or_skip）。
sp_server.server_bin_or_skip()


@pytest.fixture(scope="module")
def server(tmp_path_factory):
    path_root = tmp_path_factory.mktemp("annot-lease")
    str_project = sp_server.bootstrap_project("lease", path_root)
    sp_server.bootstrap_user("anna", k_password, [(str_project, True)], path_root)
    proc, str_endpoint = sp_server.launch_distributed_server(
        path_root, map_extra_env={"ANNOTATION_LEASE_SECONDS": "30"},
        str_log_tag="sp-annot-lease")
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
                                   json={"worker_id": "lease-worker"}, timeout=30)
    assert res_claim_task.status_code == 200, res_claim_task.text
    res_complete = requests.post(
        f"{server.endpoint}/v1/conversions/{str_task}/complete", headers=h, timeout=30,
        json={"worker_id": "lease-worker", "result_package_id": str_preview,
              "result_version": n_preview, "converter_version": "test"})
    assert res_complete.status_code == 200, res_complete.text
    js_cap = requests.get(
        f"{server.endpoint}/v1/packages/{str_pkg}/versions/{n_ver}/annotation",
        headers=h, timeout=30).json()
    assert js_cap["preparation"]["state"] == "READY", js_cap
    return str_pkg, n_ver, n_preview


def test_claim_and_submit_rejected_after_latest_version_deleted(server):
    """§5：最新版本被删除后，领取与提交都必须被拒绝（已知差异 13）。"""
    h = _program_session(server)
    str_pkg, n_ver, _ = _ready_source(server, h, "deleted")

    # 先正常领取（拿到租约），再删除最新版本——提交必须由 apply 内以当前状态拒绝。
    res_claim_ok = requests.post(
        f"{server.endpoint}/v1/packages/{str_pkg}/annotation/episodes/0/claim",
        headers=h, json={}, timeout=30)
    assert res_claim_ok.status_code == 201, res_claim_ok.text
    str_lease = res_claim_ok.json()["lease_token"]
    n_draft_rev = res_claim_ok.json()["draft_revision"]

    res_del = requests.delete(f"{server.endpoint}/v1/packages/{str_pkg}/versions/{n_ver}",
                              headers=h, timeout=30)
    assert res_del.status_code == 204, res_del.text

    # 删除后新的领取被拒绝（此前"已有草稿"分支会放行）。
    res_claim = requests.post(
        f"{server.endpoint}/v1/packages/{str_pkg}/annotation/episodes/0/claim",
        headers=h, json={}, timeout=30)
    assert res_claim.status_code == 410, res_claim.text
    assert res_claim.json()["error"]["code"] == "version_deleted", res_claim.text

    # 删除后提交被拒绝（此前照常复制已删除版本的 Manifest 并发布新版本）。
    res_submit = requests.post(
        f"{server.endpoint}/v1/packages/{str_pkg}/annotation/episodes/0/submit",
        headers={**h, "Idempotency-Key": "deleted-submit"}, timeout=30,
        json={"lease_token": str_lease, "draft_revision": n_draft_rev,
              "base_episode_published_version": 0})
    assert res_submit.status_code == 410, res_submit.text
    assert res_submit.json()["error"]["code"] == "version_deleted", res_submit.text


def test_expired_lease_cannot_renew_or_submit(server):
    """§4.2：租约过期后 renew 与 submit 都必须 409 `lease_conflict`（已知差异 4）。"""
    h = _program_session(server)
    str_pkg, n_ver, _ = _ready_source(server, h, "expired")

    res_claim = requests.post(
        f"{server.endpoint}/v1/packages/{str_pkg}/annotation/episodes/0/claim",
        headers=h, json={}, timeout=30)
    assert res_claim.status_code == 201, res_claim.text
    str_lease = res_claim.json()["lease_token"]
    # 提交携带 claim 返回的修订号：引擎在序列化前比对请求修订号与草稿快照（B5-6.4-01/D2），
    # 用一个臆测的值会让断言停在**预检**的 draft_conflict 上，测不到"租约过期"这条判据。
    n_draft_rev = res_claim.json()["draft_revision"]

    # 等租约过期（配置下限 30 秒）。
    time.sleep(32)

    res_renew = requests.post(
        f"{server.endpoint}/v1/packages/{str_pkg}/annotation/episodes/0/claim/renew",
        headers=h, json={"lease_token": str_lease}, timeout=30)
    assert res_renew.status_code == 409, res_renew.text
    assert res_renew.json()["error"]["code"] == "lease_conflict", res_renew.text

    res_submit = requests.post(
        f"{server.endpoint}/v1/packages/{str_pkg}/annotation/episodes/0/submit",
        headers={**h, "Idempotency-Key": "expired-submit"}, timeout=30,
        json={"lease_token": str_lease, "draft_revision": n_draft_rev,
              "base_episode_published_version": 0})
    assert res_submit.status_code == 409, res_submit.text
    assert res_submit.json()["error"]["code"] == "lease_conflict", res_submit.text
