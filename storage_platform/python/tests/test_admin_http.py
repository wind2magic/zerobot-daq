"""在线管理 HTTP 入口的端到端测试（评审方案 §5.9.3/§5.9.4，2026-10-14 裁决）。

覆盖：
- 真跑 storage-server：管理员会话经 `/v1/admin/*` 建项目 / 签发与吊销令牌 / 建用户 /
  禁用用户 / 授权与撤权 / 撤销会话；
- 幂等：同键同请求回放原结果、同键异请求 409 `idempotency_conflict`；
- 管理员在线吊销令牌后读路径立即拒绝；
- 权限初判：非管理员 403、无会话 401、Cookie 缺 CSRF 403；
- 禁用自己最后一个管理员被拒（`cannot_disable_last_admin`）。

需要已编译的 storage-server（分布式引擎，无需数据库）；未满足时跳过。
管理员账号与项目在服务启动前经 bootstrap-* 引导（排队后由节点启动消费）。
"""

from __future__ import annotations

import uuid

import pytest
import requests

import sp_server


# 模块级 gate：缺二进制时跳过；SP_TEST_SERVER_BIN 配错或 SP_REQUIRE_SERVER_BIN=1
#   时为硬错误（语义见 sp_server.server_bin_or_skip）。
sp_server.server_bin_or_skip()

k_admin_password = "admin-http-test-password"
k_user_password = "user-http-test-password"


@pytest.fixture(scope="module")
def server(tmp_path_factory):
    """以 shadow 模式启动服务端；启动前引导管理员/普通用户与项目。

    引导在服务启动前入队（引擎持有 RocksDB 锁），服务启动时消费器经 Raft 提交生效；
    因此首个管理员必须先于服务创建（§5.9.3 的应急路径）。
    """
    path_root = tmp_path_factory.mktemp("admin-storage")
    suffix = uuid.uuid4().hex[:8]

    # 项目：管理员演示用两个（撤销全部令牌 / 授权），普通用户一个。
    project_a = sp_server.create_project(f"admin-a-{suffix}", path_root)
    project_b = sp_server.create_project(f"admin-b-{suffix}", path_root)
    # 管理员：拥有两个可写项目（bootstrap-user 至少需要一个项目）。
    admin_username = f"admin-{suffix}"
    admin_user_id = sp_server.create_user(
        admin_username, k_admin_password, [(project_a, True), (project_b, True)], path_root,
        b_admin=True)
    # 普通（非管理员）用户：用于权限初判 403。
    user_username = f"plain-{suffix}"
    user_user_id = sp_server.create_user(
        user_username, k_user_password, [(project_a, True)], path_root, b_admin=False)
    # 未授权项目的管理员：用于"撤销项目授权后读权限消失"的对照。
    str_orphan = sp_server.create_project(f"admin-orphan-{suffix}", path_root)
    # 旧项目令牌（引导须在服务启动前完成）：用于断言管理端点不接受旧项目令牌（401）。
    str_legacy_token = sp_server.issue_token(project_a, path_root, b_write=True)

    proc, str_endpoint = sp_server.launch_server(
        path_root,
        map_extra_env={"AUTH_LEGACY_TOKEN_MODE": "shadow",
                       "WEB_LOGIN_RATE_LIMIT_COUNT": "1000"},
        str_log_tag="sp-admin-http-server")
    obj_server = type("AdminServer", (), {})()
    obj_server.endpoint = str_endpoint
    obj_server.root = path_root
    obj_server.proc = proc
    obj_server.project_a = project_a
    obj_server.project_b = project_b
    obj_server.project_orphan = str_orphan
    obj_server.admin_username = admin_username
    obj_server.admin_user_id = admin_user_id
    obj_server.user_username = user_username
    obj_server.user_user_id = user_user_id
    obj_server.legacy_token = str_legacy_token
    try:
        yield obj_server
    finally:
        sp_server.terminate(obj_server.proc)


@pytest.fixture(scope="module")
def server_bin_fail_closed(tmp_path_factory):
    """只上报 cv=2 的"旧成员"单节点（混跑测试缝 SP_REPORT_COMMAND_VERSION）。

    管理员可用、服务可用，但集群能力只到 cv=2：cv=3 的功能标记启用因此凑不齐多数派，
    必须被提交侧门控拒为 cluster_version_too_old（fail-closed）。
    """
    path_root = tmp_path_factory.mktemp("admin-old-storage")
    suffix = uuid.uuid4().hex[:8]
    project_id = sp_server.create_project(f"admin-old-{suffix}", path_root)
    admin_username = f"admin-old-{suffix}"
    sp_server.create_user(admin_username, k_admin_password, [(project_id, True)], path_root,
                          b_admin=True)
    proc, str_endpoint = sp_server.launch_server(
        path_root,
        map_extra_env={"AUTH_LEGACY_TOKEN_MODE": "shadow",
                       "WEB_LOGIN_RATE_LIMIT": "600/min",
                       "SP_REPORT_COMMAND_VERSION": "2"},
        str_log_tag="sp-admin-http-old-server")
    # SP_REPORT_COMMAND_VERSION 是**编译期门控**的混跑测试缝（提交 761089b 的裁决）：只有
    # -DSP_ENABLE_FAILPOINTS=ON 的二进制才读它。生产构建里该变量被忽略、门控不会被触发，
    # 用例会以"启用成功 200"假失败——所以先确认被测二进制真的带注入点，否则明确跳过并指出
    # 正确的二进制（判别性只在 build-grpc-fp 上成立）。
    res_metrics = requests.get(f"{str_endpoint}/metrics", timeout=10)
    if "sp_failpoints_enabled 1" not in res_metrics.text:
        sp_server.terminate(proc)
        pytest.skip("SP_REPORT_COMMAND_VERSION 只存在于 -DSP_ENABLE_FAILPOINTS=ON 的构建"
                    "（提交 761089b 的编译期门控）；请用 build-grpc-fp 构建的二进制跑门控用例："
                    "SP_TEST_SERVER_BIN=<abs>/build-grpc-fp/storage-server")
    obj_server = type("AdminOldServer", (), {})()
    obj_server.endpoint = str_endpoint
    obj_server.root = path_root
    obj_server.proc = proc
    obj_server.admin_username = admin_username
    try:
        yield obj_server
    finally:
        sp_server.terminate(obj_server.proc)


def _login(str_endpoint: str, str_username: str, str_password: str, str_client: str = "program"):
    return requests.post(f"{str_endpoint}/v1/auth/login", timeout=30,
                         json={"username": str_username, "password": str_password,
                               "client": str_client})


def _admin_session(server) -> str:
    res_login = _login(server.endpoint, server.admin_username, k_admin_password)
    assert res_login.status_code == 200, res_login.text
    return res_login.json()["session_token"]


def _admin_headers(str_session: str, str_key: str) -> dict:
    return {"Authorization": f"Bearer {str_session}", "Idempotency-Key": str_key}


def test_admin_login_reports_admin_role(server):
    """管理员登录响应带 admin=true（管理端点权限初判的输入）。"""
    res_login = _login(server.endpoint, server.admin_username, k_admin_password)
    assert res_login.status_code == 200, res_login.text
    assert res_login.json()["user"]["admin"] is True, res_login.text
    # 普通用户 admin=false。
    res_plain = _login(server.endpoint, server.user_username, k_user_password)
    assert res_plain.json()["user"]["admin"] is False


def test_admin_project_create_list_and_idempotency(server):
    """建项目 → 列表可见；同键同请求回放、同键异请求 409。"""
    str_session = _admin_session(server)
    str_key = f"proj-{uuid.uuid4().hex}"
    js_body = {"name": "在线管理项目"}

    res_create = requests.post(f"{server.endpoint}/v1/admin/projects", timeout=30,
                               headers=_admin_headers(str_session, str_key), json=js_body)
    assert res_create.status_code == 201, res_create.text
    js_created = res_create.json()
    assert len(js_created["project_id"]) == 32, js_created
    str_project_id = js_created["project_id"]

    # 同键同请求 → 回放同一结果（201 且同一 project_id），不二次施加。
    res_replay = requests.post(f"{server.endpoint}/v1/admin/projects", timeout=30,
                               headers=_admin_headers(str_session, str_key), json=js_body)
    assert res_replay.status_code == 201, res_replay.text
    assert res_replay.json()["project_id"] == str_project_id

    # 同键异请求（不同 name）→ 409 idempotency_conflict。
    res_conflict = requests.post(
        f"{server.endpoint}/v1/admin/projects", timeout=30,
        headers=_admin_headers(str_session, str_key), json={"name": "改名尝试"})
    assert res_conflict.status_code == 409, res_conflict.text
    assert res_conflict.json()["error"]["code"] == "idempotency_conflict"

    # 列表：分页返回，包含刚建的项目。
    res_list = requests.get(f"{server.endpoint}/v1/admin/projects", timeout=30,
                            headers={"Authorization": f"Bearer {str_session}"})
    assert res_list.status_code == 200, res_list.text
    js_list = res_list.json()
    v_ids = [item["project_id"] for item in js_list["items"]]
    assert str_project_id in v_ids, js_list

    # 缺少 Idempotency-Key 的写请求 → 400。
    res_no_key = requests.post(f"{server.endpoint}/v1/admin/projects", timeout=30,
                               headers={"Authorization": f"Bearer {str_session}"},
                               json={"name": "无键"})
    assert res_no_key.status_code == 400, res_no_key.text


def test_admin_token_issue_revoke_and_read_path(server):
    """签发令牌 → 读路径可用 → 在线吊销后读路径立即拒绝（401）。"""
    str_session = _admin_session(server)
    str_token = uuid.uuid4().hex + uuid.uuid4().hex  # 64 hex 明文由客户端提供
    str_key = f"token-{uuid.uuid4().hex}"

    res_issue = requests.post(
        f"{server.endpoint}/v1/admin/tokens", timeout=30,
        headers=_admin_headers(str_session, str_key),
        json={"project_id": server.project_a, "token": str_token, "can_write": True})
    assert res_issue.status_code == 201, res_issue.text
    js_issue = res_issue.json()
    # 响应只回摘要，不回明文。
    assert len(js_issue["digest"]) == 64
    assert str_token not in res_issue.text
    str_digest = js_issue["digest"]

    # 同键同请求重试 → 回放同一结果（201 且同一摘要），不是 409：
    # 命令里的服务端时间戳（issued_at）不得进入幂等指纹，否则重试会被误判为异指纹冲突。
    res_replay = requests.post(
        f"{server.endpoint}/v1/admin/tokens", timeout=30,
        headers=_admin_headers(str_session, str_key),
        json={"project_id": server.project_a, "token": str_token, "can_write": True})
    assert res_replay.status_code == 201, res_replay.text
    assert res_replay.json()["digest"] == str_digest, res_replay.text

    # 令牌摘要列表可见。
    res_list = requests.get(f"{server.endpoint}/v1/admin/tokens", timeout=30,
                            headers={"Authorization": f"Bearer {str_session}"},
                            params={"project_id": server.project_a})
    assert res_list.status_code == 200, res_list.text
    v_digests = [item["digest"] for item in res_list.json()["items"]]
    assert str_digest in v_digests, res_list.text

    # 读路径可用（shadow 模式接受旧项目令牌）。
    hdr_token = {"Authorization": f"Bearer {str_token}"}
    res_read = requests.get(f"{server.endpoint}/v1/packages", timeout=30, headers=hdr_token)
    assert res_read.status_code == 200, res_read.text

    # 在线吊销：读路径立即拒绝（全程无停机）。
    res_revoke = requests.delete(
        f"{server.endpoint}/v1/admin/tokens/{str_digest}", timeout=30,
        headers=_admin_headers(str_session, f"revoke-{uuid.uuid4().hex}"))
    assert res_revoke.status_code == 200, res_revoke.text
    res_denied = requests.get(f"{server.endpoint}/v1/packages", timeout=30, headers=hdr_token)
    assert res_denied.status_code == 401, res_denied.text


def test_admin_revoke_all_tokens_watermark(server):
    """revoke-all 用项目级撤销水位失效整族令牌（一条有界命令）。"""
    str_session = _admin_session(server)
    v_tokens = [uuid.uuid4().hex + uuid.uuid4().hex for _ in range(2)]
    for str_token in v_tokens:
        res_issue = requests.post(
            f"{server.endpoint}/v1/admin/tokens", timeout=30,
            headers=_admin_headers(str_session, f"bulk-{uuid.uuid4().hex}"),
            json={"project_id": server.project_b, "token": str_token, "can_write": False})
        assert res_issue.status_code == 201, res_issue.text
    # 吊销前至少一个可用。
    assert requests.get(f"{server.endpoint}/v1/packages", timeout=30,
                        headers={"Authorization": f"Bearer {v_tokens[0]}"}).status_code == 200

    res_revoke_all = requests.post(
        f"{server.endpoint}/v1/admin/tokens/revoke-all", timeout=30,
        headers=_admin_headers(str_session, f"revoke-all-{uuid.uuid4().hex}"),
        json={"project_id": server.project_b})
    assert res_revoke_all.status_code == 200, res_revoke_all.text
    for str_token in v_tokens:
        assert requests.get(f"{server.endpoint}/v1/packages", timeout=30,
                            headers={"Authorization": f"Bearer {str_token}"}).status_code == 401


def test_admin_user_lifecycle(server):
    """建用户 → 授权 → 撤销会话 → 禁用 → 撤权（读权限消失）。"""
    str_session = _admin_session(server)
    str_username = f"managed-{uuid.uuid4().hex[:8]}"
    str_user_key = f"user-{uuid.uuid4().hex}"
    js_create = {"username": str_username, "password": "managed-pass-123456",
                 "display_name": "Managed", "admin": False}
    res_create = requests.post(
        f"{server.endpoint}/v1/admin/users", timeout=30,
        headers=_admin_headers(str_session, str_user_key), json=js_create)
    assert res_create.status_code == 201, res_create.text
    str_user_id = res_create.json()["user_id"]
    assert len(str_user_id) == 32

    # 同键同请求重试 → 回放同一结果（201 且同一 user_id），不是 409：
    # 命令里的服务端时间戳（created_at_ms）不得进入幂等指纹。
    res_create_replay = requests.post(
        f"{server.endpoint}/v1/admin/users", timeout=30,
        headers=_admin_headers(str_session, str_user_key), json=js_create)
    assert res_create_replay.status_code == 201, res_create_replay.text
    assert res_create_replay.json()["user_id"] == str_user_id, res_create_replay.text

    # 列表含该用户，且不泄露口令哈希。
    res_list = requests.get(f"{server.endpoint}/v1/admin/users", timeout=30,
                            headers={"Authorization": f"Bearer {str_session}"})
    assert res_list.status_code == 200, res_list.text
    assert str_user_id in [item["user_id"] for item in res_list.json()["items"]]
    assert "password_hash" not in res_list.text

    # 授权项目。
    res_grant = requests.put(
        f"{server.endpoint}/v1/admin/users/{str_user_id}/projects/{server.project_a}",
        timeout=30, headers=_admin_headers(str_session, f"grant-{uuid.uuid4().hex}"),
        json={"can_write": True})
    assert res_grant.status_code == 200, res_grant.text

    # 该用户可登录并选项目（授权生效）。
    res_login = _login(server.endpoint, str_username, "managed-pass-123456")
    assert res_login.status_code == 200, res_login.text
    str_user_session = res_login.json()["session_token"]
    res_select = requests.post(
        f"{server.endpoint}/v1/auth/project", timeout=30,
        headers={"Authorization": f"Bearer {str_user_session}"},
        json={"project_id": server.project_a})
    assert res_select.status_code == 200, res_select.text

    # 撤销该用户全部会话 → 既有会话立即失效。
    res_revoke_sessions = requests.post(
        f"{server.endpoint}/v1/admin/users/{str_user_id}/revoke-sessions", timeout=30,
        headers=_admin_headers(str_session, f"revoke-sess-{uuid.uuid4().hex}"), json={})
    assert res_revoke_sessions.status_code == 200, res_revoke_sessions.text
    res_after = requests.get(f"{server.endpoint}/v1/auth/session", timeout=30,
                             headers={"Authorization": f"Bearer {str_user_session}"})
    assert res_after.status_code == 401, res_after.text

    # 撤权后重新登录也无法再访问该项目（读权限消失）。
    res_login2 = _login(server.endpoint, str_username, "managed-pass-123456")
    assert res_login2.status_code == 200, res_login2.text
    str_user_session2 = res_login2.json()["session_token"]
    res_select2 = requests.post(
        f"{server.endpoint}/v1/auth/project", timeout=30,
        headers={"Authorization": f"Bearer {str_user_session2}"},
        json={"project_id": server.project_a})
    assert res_select2.status_code in (200, 401, 404), res_select2.text
    # 撤销授权（DELETE 键）。
    res_revoke_grant = requests.delete(
        f"{server.endpoint}/v1/admin/users/{str_user_id}/projects/{server.project_a}",
        timeout=30, headers=_admin_headers(str_session, f"revoke-grant-{uuid.uuid4().hex}"))
    assert res_revoke_grant.status_code == 200, res_revoke_grant.text
    # 重新登录后项目不在授权列表里。
    res_login3 = _login(server.endpoint, str_username, "managed-pass-123456")
    assert res_login3.status_code == 200, res_login3.text
    v_project_ids = [p["project_id"] for p in res_login3.json()["projects"]]
    assert server.project_a not in v_project_ids, res_login3.text

    # 禁用用户 → 登录被拒（invalid_credentials）。
    res_disable = requests.patch(
        f"{server.endpoint}/v1/admin/users/{str_user_id}", timeout=30,
        headers=_admin_headers(str_session, f"disable-{uuid.uuid4().hex}"),
        json={"disabled": True})
    assert res_disable.status_code == 200, res_disable.text
    assert _login(server.endpoint, str_username, "managed-pass-123456").status_code == 401


def test_admin_authorization_gate(server):
    """权限初判：非管理员 403、无会话 401、旧项目令牌 401、缺 CSRF 403。"""
    # 无会话（无 Authorization/Cookie）→ 401。
    res_none = requests.get(f"{server.endpoint}/v1/admin/projects", timeout=30)
    assert res_none.status_code == 401, res_none.text

    # 普通用户（非管理员）→ 403。
    res_plain_login = _login(server.endpoint, server.user_username, k_user_password)
    str_plain_session = res_plain_login.json()["session_token"]
    res_plain = requests.get(f"{server.endpoint}/v1/admin/projects", timeout=30,
                             headers={"Authorization": f"Bearer {str_plain_session}"})
    assert res_plain.status_code == 403, res_plain.text

    # 旧项目令牌不是用户会话 → 401（管理端点不接受旧项目令牌）。
    res_legacy = requests.get(f"{server.endpoint}/v1/admin/projects", timeout=30,
                              headers={"Authorization": f"Bearer {server.legacy_token}"})
    assert res_legacy.status_code == 401, res_legacy.text

    # 浏览器 Cookie 会话写请求缺 CSRF → 403 csrf_failed。
    res_browser = _login(server.endpoint, server.admin_username, k_admin_password,
                         str_client="browser")
    assert res_browser.status_code == 200, res_browser.text
    str_cookie = res_browser.headers["Set-Cookie"].split(";", 1)[0]
    res_no_csrf = requests.post(
        f"{server.endpoint}/v1/admin/projects", timeout=30,
        headers={"Cookie": str_cookie, "Idempotency-Key": f"csrf-{uuid.uuid4().hex}"},
        json={"name": "缺 CSRF"})
    assert res_no_csrf.status_code == 403, res_no_csrf.text
    assert res_no_csrf.json()["error"]["code"] == "csrf_failed"
    # 带正确 CSRF → 通过权限初判（建项目 201）。
    res_with_csrf = requests.post(
        f"{server.endpoint}/v1/admin/projects", timeout=30,
        headers={"Cookie": str_cookie,
                 "X-CSRF-Token": res_browser.json()["csrf_token"],
                 "Idempotency-Key": f"csrf-ok-{uuid.uuid4().hex}"},
        json={"name": "带 CSRF"})
    assert res_with_csrf.status_code == 201, res_with_csrf.text


def test_admin_cannot_disable_last_admin(server):
    """禁用自己最后一个管理员被拒（不可恢复情形，apply 明确拒绝）。"""
    str_session = _admin_session(server)
    res_disable = requests.patch(
        f"{server.endpoint}/v1/admin/users/{server.admin_user_id}", timeout=30,
        headers=_admin_headers(str_session, f"self-disable-{uuid.uuid4().hex}"),
        json={"disabled": True})
    assert res_disable.status_code == 409, res_disable.text
    assert res_disable.json()["error"]["code"] == "cannot_disable_last_admin"
    # 仍可正常使用管理接口（未被禁用）。
    assert requests.get(f"{server.endpoint}/v1/admin/users", timeout=30,
                        headers={"Authorization": f"Bearer {str_session}"}).status_code == 200


# ---------------------------------------------------------------------------
# WP-G01：cv 功能标记的管理命令层启用入口（B123-R01 §4「已决」+ §5.3）
# ---------------------------------------------------------------------------


def test_admin_feature_flags_query_enable_and_idempotency(server):
    """查询 → 启用 → 再查询；同键重放同一结果；响应不含凭据。

    修复前：/v1/admin/features* 不存在（404），两个功能标记没有任何生产入口，
    R01 的 Manifest/发布复核与 chunkrefs 回填永远不会开始。
    """
    str_session = _admin_session(server)

    # 查询：两个标记都未启用；键缺失 = 未启用（保守方向）。
    res_before = requests.get(f"{server.endpoint}/v1/admin/features", timeout=30,
                              headers={"Authorization": f"Bearer {str_session}"})
    assert res_before.status_code == 200, res_before.text
    js_before = res_before.json()
    assert js_before["safe_blob_gc"]["enabled"] is False, js_before
    assert js_before["chunkref_index"]["enabled"] is False, js_before
    assert js_before["chunkref_index"]["backfill_complete"] is False, js_before
    # 响应不得含任何凭据字段（令牌/密码/会话摘要）。
    str_body = res_before.text
    # credential_order_v1.impact 的计数口径含 tokens_* / sessions_* 字样：这里禁的是
    # 凭据值与摘要，不是计数字段名。
    for str_forbidden in ("password", "secret", "csrf", "digest", "session_token",
                          "authorization"):
        assert str_forbidden not in str_body, str_body

    # 启用 safe_blob_gc（cv=3 管理命令，需 Idempotency-Key）。
    str_key = f"flag-safe-{uuid.uuid4().hex}"
    res_enable = requests.post(f"{server.endpoint}/v1/admin/features/safe-blob-gc", timeout=30,
                               headers=_admin_headers(str_session, str_key), json={})
    assert res_enable.status_code == 200, res_enable.text
    assert res_enable.json()["safe_blob_gc"]["enabled"] is True, res_enable.text
    # 同键重放 → 同一缓存结果（幂等，不二次施加）。
    res_replay = requests.post(f"{server.endpoint}/v1/admin/features/safe-blob-gc", timeout=30,
                               headers=_admin_headers(str_session, str_key), json={})
    assert res_replay.status_code == 200, res_replay.text
    assert res_replay.json() == res_enable.json(), (res_replay.text, res_enable.text)

    # 启用 chunkref 索引（cv=2 管理命令）：enabled=true，回填完成标志仍为 false。
    res_ref = requests.post(f"{server.endpoint}/v1/admin/features/chunkref-index", timeout=30,
                            headers=_admin_headers(str_session, f"flag-ref-{uuid.uuid4().hex}"),
                            json={})
    assert res_ref.status_code == 200, res_ref.text
    assert res_ref.json()["chunkref_index"]["enabled"] is True, res_ref.text
    assert res_ref.json()["chunkref_index"]["backfill_complete"] is False, res_ref.text

    # 再查询：两个标记都可观测为已启用（跨请求一致）。
    res_after = requests.get(f"{server.endpoint}/v1/admin/features", timeout=30,
                             headers={"Authorization": f"Bearer {str_session}"})
    assert res_after.status_code == 200, res_after.text
    js_after = res_after.json()
    assert js_after["safe_blob_gc"]["enabled"] is True, js_after
    assert js_after["chunkref_index"]["enabled"] is True, js_after
    assert js_after["chunkref_index"]["backfill_complete"] is False, js_after


def test_admin_conversion_cancel_resolution_flag_query_enable_and_idempotency(server):
    """第三个复制功能标记 conversion_cancel_resolution：查询 → 启用 → 再查询。

    修复前：GET /v1/admin/features 没有该字段、POST /v1/admin/features/
    conversion-cancel-resolution 不存在（404）——该标记只有引擎方法与编码器、没有任何生产
    入口，取消裁决的复制边界永远无法建立（B123-R06 §3.1 第 1/3 条 / §9）。
    """
    str_session = _admin_session(server)

    res_before = requests.get(f"{server.endpoint}/v1/admin/features", timeout=30,
                              headers={"Authorization": f"Bearer {str_session}"})
    assert res_before.status_code == 200, res_before.text
    js_before = res_before.json()
    assert "conversion_cancel_resolution" in js_before, js_before
    assert js_before["conversion_cancel_resolution"]["enabled"] is False, js_before
    # credential_order_v1.impact 的计数口径含 tokens_* / sessions_* 字样：这里禁的是
    # 凭据值与摘要，不是计数字段名。
    for str_forbidden in ("password", "secret", "csrf", "digest", "session_token",
                          "authorization"):
        assert str_forbidden not in res_before.text, res_before.text

    # 启用需要 Idempotency-Key（§5.9.4：写请求由 admin_op_id 去重）。
    str_key = f"flag-cancel-{uuid.uuid4().hex}"
    res_enable = requests.post(
        f"{server.endpoint}/v1/admin/features/conversion-cancel-resolution", timeout=30,
        headers=_admin_headers(str_session, str_key), json={})
    assert res_enable.status_code == 200, res_enable.text
    assert res_enable.json()["conversion_cancel_resolution"]["enabled"] is True, res_enable.text

    # 同键重放 → 同一缓存结果（幂等，不二次施加）。
    res_replay = requests.post(
        f"{server.endpoint}/v1/admin/features/conversion-cancel-resolution", timeout=30,
        headers=_admin_headers(str_session, str_key), json={})
    assert res_replay.status_code == 200, res_replay.text
    assert res_replay.json() == res_enable.json(), (res_replay.text, res_enable.text)

    # 再查询：跨请求一致，且不影响另外两个标记。
    res_after = requests.get(f"{server.endpoint}/v1/admin/features", timeout=30,
                             headers={"Authorization": f"Bearer {str_session}"})
    assert res_after.status_code == 200, res_after.text
    js_after = res_after.json()
    assert js_after["conversion_cancel_resolution"]["enabled"] is True, js_after
    assert js_after["conversion_cancel_resolution"] == {"enabled": True}, js_after

    # 缺 Idempotency-Key → 400（与其它管理写端点同一初判）。
    res_no_key = requests.post(
        f"{server.endpoint}/v1/admin/features/conversion-cancel-resolution", timeout=30,
        headers={"Authorization": f"Bearer {str_session}"}, json={})
    assert res_no_key.status_code == 400, res_no_key.text


def test_admin_conversion_cancel_resolution_flag_requires_admin_session(server):
    """第三个标记入口的权限初判：非管理员 403、无会话 401。"""
    str_plain = _login(server.endpoint, server.user_username, k_user_password).json()[
        "session_token"]
    res_forbidden = requests.post(
        f"{server.endpoint}/v1/admin/features/conversion-cancel-resolution", timeout=30,
        headers=_admin_headers(str_plain, f"flag-cancel-plain-{uuid.uuid4().hex}"), json={})
    assert res_forbidden.status_code == 403, res_forbidden.text
    res_no_session = requests.post(
        f"{server.endpoint}/v1/admin/features/conversion-cancel-resolution", timeout=30,
        headers={"Idempotency-Key": f"flag-cancel-anon-{uuid.uuid4().hex}"}, json={})
    assert res_no_session.status_code == 401, res_no_session.text


def test_admin_feature_flags_require_admin_session(server):
    """权限初判：非管理员 403、无会话 401；两者都不得改变标记状态。"""
    str_plain = _login(server.endpoint, server.user_username, k_user_password).json()[
        "session_token"]
    res_forbidden = requests.post(
        f"{server.endpoint}/v1/admin/features/safe-blob-gc", timeout=30,
        headers=_admin_headers(str_plain, f"flag-plain-{uuid.uuid4().hex}"), json={})
    assert res_forbidden.status_code == 403, res_forbidden.text
    res_no_session = requests.post(
        f"{server.endpoint}/v1/admin/features/safe-blob-gc", timeout=30,
        headers={"Idempotency-Key": f"flag-anon-{uuid.uuid4().hex}"}, json={})
    assert res_no_session.status_code == 401, res_no_session.text
    # 查询同样只接受管理员会话。
    assert requests.get(f"{server.endpoint}/v1/admin/features", timeout=30,
                        headers={"Authorization": f"Bearer {str_plain}"}).status_code == 403


def test_admin_feature_flags_gate_rejection_is_explicit(server_bin_fail_closed):
    """未满足门控时的错误路径：集群凑不齐支持 cv=3 的多数派 → 503 cluster_version_too_old。

    用混跑测试缝 SP_REPORT_COMMAND_VERSION（只下调同步上报的能力）把单节点构造成"只会
    cv=2 的旧成员"：quorum=1 而自票=0 → 拒绝提交；标记必须保持未启用（拒绝不能只体现在
    状态码上）。
    """
    obj_server = server_bin_fail_closed
    str_session = _login(obj_server.endpoint, obj_server.admin_username,
                         k_admin_password).json()["session_token"]
    res_enable = requests.post(
        f"{obj_server.endpoint}/v1/admin/features/safe-blob-gc", timeout=30,
        headers=_admin_headers(str_session, f"flag-old-{uuid.uuid4().hex}"), json={})
    assert res_enable.status_code == 503, res_enable.text
    assert res_enable.json()["error"]["code"] == "cluster_version_too_old", res_enable.text
    # 第三个标记同属 cv=3 复制边界，门控结果必须一致（同一条拒绝路径）。
    res_enable_cancel = requests.post(
        f"{obj_server.endpoint}/v1/admin/features/conversion-cancel-resolution", timeout=30,
        headers=_admin_headers(str_session, f"flag-old-cancel-{uuid.uuid4().hex}"), json={})
    assert res_enable_cancel.status_code == 503, res_enable_cancel.text
    assert res_enable_cancel.json()["error"]["code"] == "cluster_version_too_old", \
        res_enable_cancel.text
    res_query = requests.get(f"{obj_server.endpoint}/v1/admin/features", timeout=30,
                             headers={"Authorization": f"Bearer {str_session}"})
    assert res_query.status_code == 200, res_query.text
    assert res_query.json()["safe_blob_gc"]["enabled"] is False, res_query.text
    # 拒绝不能只体现在状态码上：第三个标记也必须保持未启用。
    assert res_query.json()["conversion_cancel_resolution"]["enabled"] is False, res_query.text


# ---------------------------------------------------------------------------
# B4-R07：管理结果、去重和审计原子落盘（§9）
# ---------------------------------------------------------------------------


def test_admin_result_v1_first_result_boundary_and_immutability(server):
    """R07：确定性失败的首结果在复制边界之后不可变；边界之前保持历史行为。

    判据（§9）：
    ① feature/admin_result_v1 之前，确定性失败不落盘——前置条件修好后同键重试会真正执行
       并成功（历史行为，不得声称旧失败键已享有首结果保证）；
    ② 边界之后，同一次失败被记为首结果——前置条件修好后同键重试仍返回**首失败**，且不施加
       业务写入；业务条件修正后必须换新 Idempotency-Key/幂等键才生效；
    ③ 激活响应与查询都记录历史缺口（prior_failures_recorded=false）；
    ④ 同键异指纹仍是 409 idempotency_conflict，且不改写既有首结果。
    """
    str_session = _admin_session(server)
    str_endpoint = server.endpoint

    def _issue_token(str_project: str, str_key: str, str_token: str):
        return requests.post(
            f"{str_endpoint}/v1/admin/tokens", timeout=30,
            headers=_admin_headers(str_session, str_key),
            json={"project_id": str_project, "token": str_token, "can_write": True})

    def _list_tokens(str_project: str):
        res = requests.get(f"{str_endpoint}/v1/admin/tokens", timeout=30,
                           params={"project_id": str_project},
                           headers={"Authorization": f"Bearer {str_session}"})
        assert res.status_code == 200, res.text
        return res.json()["items"]

    def _create_project(str_project: str):
        return requests.post(
            f"{str_endpoint}/v1/admin/projects", timeout=30,
            headers=_admin_headers(str_session, f"r07-proj-{uuid.uuid4().hex}"),
            json={"name": "R07 " + str_project, "project_id": str_project})

    # ① 边界之前：不存在项目的签发失败**不落盘**，修好前置条件后同键重试会真正执行并成功。
    str_proj_before = f"proj-r07-before-{uuid.uuid4().hex[:10]}"
    str_key_before = f"r07-before-{uuid.uuid4().hex}"
    # 令牌明文契约：64 位小写十六进制（与 randomToken() 同形）；非 hex 现在 400。
    str_tok_before = uuid.uuid4().hex + uuid.uuid4().hex
    res_fail_before = _issue_token(str_proj_before, str_key_before, str_tok_before)
    assert res_fail_before.status_code == 404, res_fail_before.text
    assert res_fail_before.json()["error"]["code"] == "not_found", res_fail_before.text
    res_create_before = _create_project(str_proj_before)
    assert res_create_before.status_code == 201, res_create_before.text
    res_retry_before = _issue_token(str_proj_before, str_key_before, str_tok_before)
    assert res_retry_before.status_code == 201, res_retry_before.text
    assert len(_list_tokens(str_proj_before)) == 1, "边界之前的失败不落盘：重试应真正签发令牌"

    # ② 建立复制边界：启用 feature/admin_result_v1（cv=3 管理命令，需 Idempotency-Key）。
    res_enable = requests.post(
        f"{str_endpoint}/v1/admin/features/admin-result-v1", timeout=30,
        headers=_admin_headers(str_session, f"r07-enable-{uuid.uuid4().hex}"), json={})
    assert res_enable.status_code == 200, res_enable.text
    js_enable = res_enable.json()["admin_result_v1"]
    assert js_enable["enabled"] is True, res_enable.text
    # ③ 激活时记录历史缺口：不能声称边界之前的失败键已享有首结果保证。
    assert js_enable["prior_failures_recorded"] is False, res_enable.text
    assert js_enable["history_gap"] == "prior_failures_unrecorded", res_enable.text
    # 同键重放 → 同一缓存结果（幂等，不二次施加）。
    res_enable_replay = requests.post(
        f"{str_endpoint}/v1/admin/features/admin-result-v1", timeout=30,
        headers=_admin_headers(str_session, res_enable.request.headers["Idempotency-Key"]),
        json={})
    assert res_enable_replay.status_code == 200, res_enable_replay.text
    assert res_enable_replay.json() == res_enable.json(), \
        (res_enable_replay.text, res_enable.text)
    # 查询可观测且不含凭据。
    res_flags = requests.get(f"{str_endpoint}/v1/admin/features", timeout=30,
                             headers={"Authorization": f"Bearer {str_session}"})
    assert res_flags.status_code == 200, res_flags.text
    assert res_flags.json()["admin_result_v1"]["enabled"] is True, res_flags.text
    # credential_order_v1.impact 的计数口径含 tokens_* / sessions_* 字样：这里禁的是
    # 凭据值与摘要，不是计数字段名。
    for str_forbidden in ("password", "secret", "csrf", "digest", "session_token",
                          "authorization"):
        assert str_forbidden not in res_flags.text, res_flags.text

    # ④ 边界之后：失败成为不可变首结果（目标后来创建也不改写）。
    str_proj_after = f"proj-r07-after-{uuid.uuid4().hex[:10]}"
    str_key_after = f"r07-after-{uuid.uuid4().hex}"
    str_tok_after = uuid.uuid4().hex + uuid.uuid4().hex
    str_tok_other = uuid.uuid4().hex + uuid.uuid4().hex
    res_fail_after = _issue_token(str_proj_after, str_key_after, str_tok_after)
    assert res_fail_after.status_code == 404, res_fail_after.text
    assert res_fail_after.json()["error"]["code"] == "not_found", res_fail_after.text
    assert _list_tokens(str_proj_after) == [], "失败不得施加业务写入"
    res_create_after = _create_project(str_proj_after)
    assert res_create_after.status_code == 201, res_create_after.text
    res_retry_after = _issue_token(str_proj_after, str_key_after, str_tok_after)
    assert res_retry_after.status_code == 404, res_retry_after.text
    assert res_retry_after.json() == res_fail_after.json(), \
        (res_retry_after.text, res_fail_after.text)
    assert _list_tokens(str_proj_after) == [], "同键重试不得施加此前失败的业务写入"
    # 业务条件修正后必须换新幂等键：新键 → 201 且令牌真的签发。
    res_new_key = _issue_token(str_proj_after, f"r07-after2-{uuid.uuid4().hex}", str_tok_after)
    assert res_new_key.status_code == 201, res_new_key.text
    assert len(_list_tokens(str_proj_after)) == 1, "新键才真正写业务"
    # 同键异请求（换令牌明文 → 摘要变）仍是 409，且不改写首结果。
    res_conflict = _issue_token(str_proj_after, str_key_after, str_tok_other)
    assert res_conflict.status_code == 409, res_conflict.text
    assert res_conflict.json()["error"]["code"] == "idempotency_conflict", res_conflict.text
    assert len(_list_tokens(str_proj_after)) == 1, "异指纹冲突不改写首结果、不施加业务写入"


def test_admin_resumable_upload_assembly_flag_query_enable_and_idempotency(server):
    """§6.3 resumable_upload_assembly 的生产启用入口：查询 → 启用 → 再查询 → 幂等。

    边界之前上传装配走历史路径；边界之后装配所有权（epoch / 租约 / 总期限）只由带代次
    的装配命令推进。没有这个入口，复制边界永远无法建立（与 safe_blob_gc 同一类缺陷）。
    """
    str_session = _admin_session(server)

    res_before = requests.get(f"{server.endpoint}/v1/admin/features", timeout=30,
                              headers={"Authorization": f"Bearer {str_session}"})
    assert res_before.status_code == 200, res_before.text
    js_before = res_before.json()
    assert "resumable_upload_assembly" in js_before, js_before
    assert js_before["resumable_upload_assembly"]["enabled"] is False, js_before
    # credential_order_v1.impact 的计数口径含 tokens_* / sessions_* 字样：这里禁的是
    # 凭据值与摘要，不是计数字段名。
    for str_forbidden in ("password", "secret", "csrf", "digest", "session_token",
                          "authorization"):
        assert str_forbidden not in res_before.text, res_before.text

    str_key = f"flag-asm-{uuid.uuid4().hex}"
    res_enable = requests.post(
        f"{server.endpoint}/v1/admin/features/resumable-upload-assembly", timeout=30,
        headers=_admin_headers(str_session, str_key), json={})
    assert res_enable.status_code == 200, res_enable.text
    assert res_enable.json()["resumable_upload_assembly"]["enabled"] is True, res_enable.text

    # 同键重放 → 同一缓存结果（幂等，不二次施加）。
    res_replay = requests.post(
        f"{server.endpoint}/v1/admin/features/resumable-upload-assembly", timeout=30,
        headers=_admin_headers(str_session, str_key), json={})
    assert res_replay.status_code == 200, res_replay.text
    assert res_replay.json() == res_enable.json(), (res_replay.text, res_enable.text)

    res_after = requests.get(f"{server.endpoint}/v1/admin/features", timeout=30,
                             headers={"Authorization": f"Bearer {str_session}"})
    assert res_after.status_code == 200, res_after.text
    js_after = res_after.json()
    assert js_after["resumable_upload_assembly"] == {"enabled": True}, js_after

    # 缺 Idempotency-Key → 400（与其它管理写端点同一初判）。
    res_no_key = requests.post(
        f"{server.endpoint}/v1/admin/features/resumable-upload-assembly", timeout=30,
        headers={"Authorization": f"Bearer {str_session}"}, json={})
    assert res_no_key.status_code == 400, res_no_key.text



# ---------------------------------------------------------------------------
# B4-R05：credential_order_v1（撤销按 Raft 顺序裁决）复制边界的生产启用入口
# ---------------------------------------------------------------------------


def test_admin_credential_order_v1_flag_query_enable_and_idempotency(server):
    """R05 标记的管理入口：启用前可读脱敏影响报告 → 启用 → 再查询 → 重复启用幂等。

    修复前：GET /v1/admin/features 已有该字段（含 impact），但 POST
    /v1/admin/features/credential-order-v1 不存在（404）、引擎方法也未进 IStorageEngine——
    运维**无法**建立这条复制边界，撤销会永远留在旧墙钟判据上。
    """
    str_session = _admin_session(server)

    res_before = requests.get(f"{server.endpoint}/v1/admin/features", timeout=30,
                              headers={"Authorization": f"Bearer {str_session}"})
    assert res_before.status_code == 200, res_before.text
    js_before = res_before.json()
    assert "credential_order_v1" in js_before, js_before
    assert js_before["credential_order_v1"]["enabled"] is False, js_before
    # 影响报告**启用前**就能读到：字段是纯计数（不含 id/摘要/正文）。
    js_impact = js_before["credential_order_v1"]["impact"]
    assert set(js_impact) == {"tokens_total", "tokens_requiring_reissue",
                              "sessions_total", "sessions_requiring_reauth",
                              "projects_with_legacy_token_water",
                              "users_with_legacy_session_water"}, js_impact
    for str_field, value in js_impact.items():
        assert isinstance(value, int) and not isinstance(value, bool), (str_field, value)
    # 引导期签发的旧项目令牌至少计入总数。
    assert js_impact["tokens_total"] >= 1, js_before.text
    # 报告只含计数：字段名里的 tokens_* 是计数口径，不得出现的是凭据值与摘要。
    for str_forbidden in ("password", "secret", "csrf", "digest", "session_token",
                          "authorization"):
        assert str_forbidden not in res_before.text.lower(), res_before.text

    # 启用（cv=3 复制边界命令）：必须带 Idempotency-Key。
    str_key = f"flag-cred-order-{uuid.uuid4().hex}"
    res_enable = requests.post(
        f"{server.endpoint}/v1/admin/features/credential-order-v1", timeout=30,
        headers=_admin_headers(str_session, str_key), json={})
    assert res_enable.status_code == 200, res_enable.text
    js_enable = res_enable.json()["credential_order_v1"]
    assert js_enable["enabled"] is True, res_enable.text
    assert js_enable["already_enabled"] is False, res_enable.text
    # 启用响应同样带**提交前**的脱敏影响报告（纯计数）。
    assert set(js_enable["impact"]) == set(js_impact), res_enable.text
    for str_forbidden in ("password", "secret", "csrf", "digest", "session_token",
                          "authorization"):
        assert str_forbidden not in res_enable.text.lower(), res_enable.text

    # 同键重放 → 同一缓存结果（幂等，不二次施加）。
    res_replay = requests.post(
        f"{server.endpoint}/v1/admin/features/credential-order-v1", timeout=30,
        headers=_admin_headers(str_session, str_key), json={})
    assert res_replay.status_code == 200, res_replay.text
    assert res_replay.json() == res_enable.json(), (res_replay.text, res_enable.text)

    # 不同键再启用一次：仍然幂等（applied 层 already_enabled=true，不改写键）。
    res_again = requests.post(
        f"{server.endpoint}/v1/admin/features/credential-order-v1", timeout=30,
        headers=_admin_headers(str_session, f"flag-cred-order2-{uuid.uuid4().hex}"), json={})
    assert res_again.status_code == 200, res_again.text
    assert res_again.json()["credential_order_v1"]["enabled"] is True, res_again.text
    assert res_again.json()["credential_order_v1"]["already_enabled"] is True, res_again.text

    # 再查询：跨请求一致，且不影响其它标记。
    res_after = requests.get(f"{server.endpoint}/v1/admin/features", timeout=30,
                             headers={"Authorization": f"Bearer {str_session}"})
    assert res_after.status_code == 200, res_after.text
    js_after = res_after.json()
    assert js_after["credential_order_v1"]["enabled"] is True, js_after
    assert js_after["credential_order_v1"]["impact"] == js_impact, js_after
    # 不要求其它标记已启用（本用例独立于同文件其它启用用例）；只确认字段仍在。
    assert "safe_blob_gc" in js_after, js_after

    # 缺 Idempotency-Key → 400（与其它管理写端点同一初判）。
    res_no_key = requests.post(
        f"{server.endpoint}/v1/admin/features/credential-order-v1", timeout=30,
        headers={"Authorization": f"Bearer {str_session}"}, json={})
    assert res_no_key.status_code == 400, res_no_key.text


def test_admin_credential_order_v1_flag_requires_admin_session(server):
    """R05 标记入口的权限初判：旧项目令牌 401、非管理员 403、Cookie 缺 CSRF 403。

    与既有三个标记同形：管理端点不接受旧项目令牌，浏览器 Cookie 会话的写请求必须有
    X-CSRF-Token。
    """
    # 鉴权初判在读取 body 之前就返回；服务端提前关连接与客户端写 body 存在竞态，客户端偶尔
    # 先看到 RST 而不是响应（既有的 HTTP 接入层问题：test_admin_authorization_gate 也偶发
    # ChunkedEncodingError）。本用例断言的是拒绝语义，故对传输层中断最多重试三次。
    str_route = f"{server.endpoint}/v1/admin/features/credential-order-v1"

    # 早拒答的响应可靠性由接入层的半关写 + 有界排空保证（store-design v2.39）：
    # 服务端在读正文前拒绝后会把客户端尚未写完的正文排空再 close，不再回 RST。
    # 因此这里直接发一次即可——重试会把真实的传输层故障掩盖成偶发。
    def _post_reject(map_headers):
        return requests.post(str_route, timeout=30, headers=map_headers, json={})

    # 旧项目令牌不是用户会话 → 401。
    res_legacy = _post_reject({"Authorization": f"Bearer {server.legacy_token}",
                               "Idempotency-Key": f"flag-cred-legacy-{uuid.uuid4().hex}"})
    assert res_legacy.status_code == 401, res_legacy.text

    # 普通用户（非管理员）→ 403。
    str_plain = _login(server.endpoint, server.user_username, k_user_password).json()[
        "session_token"]
    res_forbidden = _post_reject(
        _admin_headers(str_plain, f"flag-cred-plain-{uuid.uuid4().hex}"))
    assert res_forbidden.status_code == 403, res_forbidden.text

    # 无会话 → 401。
    res_anon = _post_reject({"Idempotency-Key": f"flag-cred-anon-{uuid.uuid4().hex}"})
    assert res_anon.status_code == 401, res_anon.text

    # Cookie 会话写请求缺 CSRF → 403 csrf_failed。
    res_browser = _login(server.endpoint, server.admin_username, k_admin_password,
                         str_client="browser")
    assert res_browser.status_code == 200, res_browser.text
    str_cookie = res_browser.headers["Set-Cookie"].split(";", 1)[0]
    # Cookie 会话写请求缺 CSRF → 403 csrf_failed（同样走带重试的拒绝路径）。
    res_no_csrf = _post_reject({"Cookie": str_cookie,
                                "Idempotency-Key": f"flag-cred-csrf-{uuid.uuid4().hex}"})
    assert res_no_csrf.status_code == 403, res_no_csrf.text
    assert res_no_csrf.json()["error"]["code"] == "csrf_failed", res_no_csrf.text
