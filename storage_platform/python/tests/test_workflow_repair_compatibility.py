"""SR1110-R01/R02 专项入口：旧错误日志恢复、短 TTL 清单身份保护、版本 8→9。

本文件对应 `docs/release-acceptance.md` 的 cv=9 发布门槛与
`docs/backend-regression-tests.md` 的定向回归记录：
- 短 TTL 用例使用真实服务端、真实维护线程与有界轮询，不只靠固定 sleep；
- 旧错误日志恢复需要**整改前的真实旧二进制**（环境变量 SP_REVIEW_OLD_SERVER_BIN），
  以及整改后的新二进制（SP_REVIEW_NEW_SERVER_BIN，缺省用 SP_TEST_SERVER_BIN）。
  缺少任一真实二进制时明确记为未完成（skip），不得用 SP_TEST_COMMAND_VERSION_REPORT_OVERRIDE
  之类的版本上报模拟替代；
- 版本 8→9 的混合成员准入需要三进程编排与真实旧候选，属于 `cluster_rolling_upgrade_drill.py`
  的职责，本文件只保留未完成标记，避免用单机模拟冒充验收。
"""
from __future__ import annotations

import os
import time
import types
import uuid
from pathlib import Path

import pytest
import requests

import sp_server

# 复用公开 HTTP 夹具的登录/请求/冻结准备逻辑（同一套 API，不引入新的测试框架）。
import test_quality_workflow as wf

sp_server.server_bin_or_skip()
k_password = wf.k_password


@pytest.fixture
def server_short_ttl(tmp_path_factory):
    """单节点真实服务端：幂等缓存 1 秒到期、维护线程 1 秒轮询。"""
    path_root = tmp_path_factory.mktemp("workflow-repair-ttl")
    str_project = sp_server.bootstrap_project("repair-ttl", path_root)
    str_admin = sp_server.bootstrap_user(
        "repair-ttl-admin", k_password, [(str_project, True)], path_root, b_admin=True)
    proc, str_endpoint = sp_server.launch_distributed_server(
        path_root,
        map_extra_env={
            "WEB_LOGIN_RATE_LIMIT_COUNT": "1000",
            "IDEMPOTENCY_TTL_SECONDS": "1",
            "EXPIRE_SWEEP_SECONDS": "1",
        },
        str_log_tag="sp-repair-ttl")
    obj = types.SimpleNamespace(root=path_root, endpoint=str_endpoint, project=str_project,
                                admin=str_admin, proc=proc)
    obj.headers = wf._login(obj, "repair-ttl-admin")
    wf._request(obj, "POST", "/v1/admin/features/quality-workflow", {})
    js_labels = wf._request(obj, "PUT", "/v1/annotation-labels",
        {"expected_revision": 0, "labels": [{"name": "抓住", "color": "#123456", "active": True}]}).json()
    obj.label = js_labels["labels"][0]["label_id"]
    try:
        yield obj
    finally:
        sp_server.terminate(obj.proc)


def _create_snapshot(server, str_key, js_members):
    return requests.post(
        server.endpoint + "/v1/training/snapshots",
        headers={**server.headers, "Idempotency-Key": str_key},
        json={"name": "identity-ttl", "members": js_members},
        timeout=60,
    )


def test_snapshot_identity_survives_short_ttl_gc(server_short_ttl):
    """SR1110-R02：真实短 TTL + 维护线程回收后，同键创建不得覆盖已有清单。"""
    server = server_short_ttl
    _, js_draft, _ = wf._freeze_sources(server)

    str_key = uuid.uuid4().hex
    res_created = _create_snapshot(server, str_key, js_draft["members"])
    assert res_created.status_code == 200, res_created.text
    js_created = res_created.json()
    str_id = js_created["snapshot_id"]

    # 缓存尚在：同键重放首次创建响应。
    res_replay = _create_snapshot(server, str_key, js_draft["members"])
    assert res_replay.status_code == 200, res_replay.text
    assert res_replay.json()["snapshot_id"] == str_id

    # 有界轮询等待维护线程回收创建缓存：缓存消失后同键重发必须转为 409 snapshot_exists。
    deadline = time.monotonic() + 90.0
    while True:
        res_expired = _create_snapshot(server, str_key, js_draft["members"])
        if res_expired.status_code == 409:
            assert res_expired.json()["error"]["code"] == "snapshot_exists", res_expired.text
            break
        assert res_expired.status_code == 200 and res_expired.json()["snapshot_id"] == str_id, res_expired.text
        if time.monotonic() >= deadline:
            pytest.fail("短 TTL 回收后 90 秒内仍未观察到 409 snapshot_exists")
        time.sleep(1.0)

    # 清单主记录未被覆盖：仍是同一 DRAFT、同一 revision。
    js_current = wf._request(server, "GET", f"/v1/training/snapshots/{str_id}").json()
    assert js_current["state"] == "DRAFT"
    assert js_current["revision"] == js_created["revision"]
    assert [m["package_id"] for m in js_current["members"]] == [m["package_id"] for m in js_draft["members"]]

    # 冻结 → 停用 → 保留期 0 → purge；同键重发转为 410 snapshot_purged。
    js_frozen = wf._request(
        server, "POST", f"/v1/training/snapshots/{str_id}/freeze",
        {"expected_revision": js_current["revision"]}, str_key=uuid.uuid4().hex).json()
    js_withdrawn = wf._request(
        server, "POST", f"/v1/training/snapshots/{str_id}/withdraw",
        {"expected_revision": js_frozen["revision"], "reason": "短 TTL 身份回归"},
        str_key=uuid.uuid4().hex).json()
    assert js_withdrawn["withdrawn_at_ms"] > 0
    wf._request(server, "POST", "/v1/admin/quality/config", {"config": {"purge_retention_days": 0}})
    js_purged = wf._request(
        server, "POST", f"/v1/training/snapshots/{str_id}/purge", {},
        str_key=uuid.uuid4().hex).json()
    assert js_purged["purged"] is True
    res_purged = _create_snapshot(server, str_key, js_draft["members"])
    assert res_purged.status_code == 410, res_purged.text
    assert res_purged.json()["error"]["code"] == "snapshot_purged", res_purged.text


def _require_real_binary(str_env: str) -> Path:
    str_path = os.environ.get(str_env, "")
    if not str_path:
        pytest.skip(f"未提供真实二进制 {str_env}；旧日志恢复专项未完成")
    path_bin = Path(str_path)
    if not path_bin.is_file():
        pytest.skip(f"{str_env} 指向的二进制不存在：{path_bin}；旧日志恢复专项未完成")
    return path_bin


def test_old_error_log_recovery_with_real_old_binary(tmp_path):
    """SR1110-R01：旧二进制写入的问题日志在新版上确定性恢复并继续施加。

    覆盖：旧版提交错误配置 → 服务 503 且 apply 停止 → 停机换新版 → readiness 200、
    合法配置更新与业务写入成功、重启后仍可启动。旧二进制在恢复后的目录上“必须拒绝
    启动”由启动水位检查与 `cluster_rolling_upgrade_drill.py` / 命令版本单测覆盖，本文件
    不重复编排；最低解释版本 9 由 `engine-workflow-unit` 的落盘断言覆盖。
    """
    path_old = _require_real_binary("SP_REVIEW_OLD_SERVER_BIN")
    str_new = os.environ.get("SP_REVIEW_NEW_SERVER_BIN") or os.environ.get("SP_TEST_SERVER_BIN", "")
    if not str_new or not Path(str_new).is_file():
        pytest.skip("未提供整改后的真实新二进制（SP_REVIEW_NEW_SERVER_BIN / SP_TEST_SERVER_BIN）")
    path_new = Path(str_new)

    path_root = tmp_path / "old-error-log"
    path_root.mkdir()
    str_project = sp_server.bootstrap_project("repair-oldlog", path_root)
    sp_server.bootstrap_user("repair-oldlog-admin", k_password, [(str_project, True)], path_root, b_admin=True)

    proc_old, str_endpoint_old = sp_server.launch_distributed_server(
        path_root, map_extra_env={"WEB_LOGIN_RATE_LIMIT_COUNT": "1000"},
        path_bin=path_old, str_log_tag="sp-repair-old")
    try:
        server_old = types.SimpleNamespace(root=path_root, endpoint=str_endpoint_old,
                                           project=str_project, proc=proc_old)
        server_old.headers = wf._login(server_old, "repair-oldlog-admin")
        wf._request(server_old, "POST", "/v1/admin/features/quality-workflow", {})
        res_bad = requests.post(
            str_endpoint_old + "/v1/admin/quality/config",
            headers={**server_old.headers, "Idempotency-Key": uuid.uuid4().hex},
            json={"config": {"qc_config_version": 123}}, timeout=60)
        assert res_bad.status_code == 503, (res_bad.status_code, res_bad.text)
    finally:
        sp_server.terminate(proc_old)

    proc_new, str_endpoint_new = sp_server.launch_distributed_server(
        path_root, map_extra_env={"WEB_LOGIN_RATE_LIMIT_COUNT": "1000"},
        path_bin=path_new, str_log_tag="sp-repair-new")
    try:
        res_ready = requests.get(str_endpoint_new + "/health/ready", timeout=30)
        assert res_ready.status_code == 200, res_ready.text
        server_new = types.SimpleNamespace(root=path_root, endpoint=str_endpoint_new,
                                           project=str_project, proc=proc_new)
        server_new.headers = wf._login(server_new, "repair-oldlog-admin")
        wf._request(server_new, "POST", "/v1/admin/quality/config",
                    {"config": {"qc_rule_version": "qc_v2.1"}})
        wf._source(server_new)  # 问题 index 之后的写入仍可推进
    finally:
        sp_server.terminate(proc_new)

    # 二次重启：恢复语义已持久化，新版仍可启动。
    proc_again, str_endpoint_again = sp_server.launch_distributed_server(
        path_root, map_extra_env={"WEB_LOGIN_RATE_LIMIT_COUNT": "1000"},
        path_bin=path_new, str_log_tag="sp-repair-new-restart")
    try:
        assert requests.get(str_endpoint_again + "/health/ready", timeout=30).status_code == 200
    finally:
        sp_server.terminate(proc_again)


def test_version_8_to_9_requires_mixed_member_orchestration():
    """版本 8→9：旧成员/未知能力成员拒绝提交、升级后准入需要三进程编排。"""
    pytest.skip("需要真实旧/新二进制与三进程混合成员编排，本专项未完成；"
                "见 cluster_rolling_upgrade_drill.py 的候选准入与版本水位检查")
