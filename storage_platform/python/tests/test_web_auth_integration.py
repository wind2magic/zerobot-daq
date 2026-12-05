"""账号登录会话的端到端测试（docs/ui-username-password-auth-design.md §4）。

覆盖：
- 引擎引导创建账号后，程序会话可登录、选项目并跑通业务接口；
- 用户不存在与密码错误返回同一 401 code 与消息（防枚举）；
- 未选项目访问业务接口返回 403 project_required；
- 跨项目（无授权）切换返回 404；
- reject 模式下旧项目 Token 返回 401 legacy_token_disabled（§2 规则 4）。

需要已编译的 storage-server（分布式引擎，无需数据库）；未满足时跳过。
注意：引擎持有 RocksDB 锁，账号/项目引导必须在服务启动前完成，因此本模块在
fixture 里预置全部账号，需要撤权的用例则停机操作后再重启。
"""

from __future__ import annotations

import types
import uuid

import pytest
import requests

import sp_server


# 模块级 gate：缺二进制时跳过；SP_TEST_SERVER_BIN 配错或 SP_REQUIRE_SERVER_BIN=1
#   时为硬错误（语义见 sp_server.server_bin_or_skip）。
sp_server.server_bin_or_skip()

k_password = "web-auth-test-password"


@pytest.fixture(scope="module")
def server(tmp_path_factory):
    """以 reject 模式启动服务端；启动前预置各用例所需的项目与账号。"""
    path_root = tmp_path_factory.mktemp("auth-storage")
    suffix = uuid.uuid4().hex[:8]

    def _name(str_prefix: str) -> str:
        return f"{str_prefix}-{suffix}"

    # 引导须在服务启动前完成（引擎持有 RocksDB 锁）。
    map_seed = {}
    # 用例 1/2：普通项目 + 账号。
    for str_key in ("auth-flow", "auth-enum"):
        str_project = sp_server.create_project(_name(str_key), path_root)
        str_user = _name(f"{str_key}-user")
        sp_server.create_user(str_user, k_password, [(str_project, True)], path_root)
        map_seed[str_key] = (str_project, str_user)
    # 用例 3：一个项目 + 另一个无授权项目 + 账号。
    str_grant = sp_server.create_project(_name("auth-grant"), path_root)
    str_other = sp_server.create_project(_name("auth-grant-other"), path_root)
    str_grant_user = _name("grantuser")
    sp_server.create_user(str_grant_user, k_password, [(str_grant, True)], path_root)
    map_seed["auth-grant"] = (str_grant, str_other, str_grant_user)
    # 用例 4：项目 + 旧式项目令牌（用于 reject 模式断言）。
    str_legacy = sp_server.create_project(_name("auth-legacy"), path_root)
    str_legacy_token = sp_server.issue_token(str_legacy, path_root, b_write=True)
    map_seed["auth-legacy"] = (str_legacy, str_legacy_token)
    # 用例 5：项目 + 账号（浏览器会话撤权回归）。
    str_brevoke = sp_server.create_project(_name("auth-brevoke"), path_root)
    str_brevoke_user = _name("browserrevoke")
    str_brevoke_user_id = sp_server.create_user(
        str_brevoke_user, k_password, [(str_brevoke, True)], path_root)
    map_seed["auth-brevoke"] = (str_brevoke, str_brevoke_user, str_brevoke_user_id)
    # 浏览器传输：两个可写项目和一个只读项目，验证请求项目不会修改登录会话。
    v_transfer_projects = [sp_server.create_project(_name(f"transfer-{n_index}"), path_root)
                           for n_index in range(3)]
    str_transfer_user = _name("transfer-user")
    sp_server.create_user(str_transfer_user, k_password,
                         [(str_project, n_index < 2) for n_index, str_project in enumerate(v_transfer_projects)], path_root)
    map_seed["transfer"] = (*v_transfer_projects, str_transfer_user)
    # 用例 6：成功登录清零失败计数（P2 回归；独立账号，避免与锁定用例互相干扰）。
    str_clear = sp_server.create_project(_name("auth-clear"), path_root)
    str_clear_user = _name("clearuser")
    sp_server.create_user(str_clear_user, k_password, [(str_clear, True)], path_root)
    map_seed["auth-clear"] = (str_clear, str_clear_user)

    proc, str_endpoint = sp_server.launch_server(
        path_root,
        map_extra_env={"AUTH_LEGACY_TOKEN_MODE": "reject",
                       # 隐藏测试变量：本模块多次失败登录（锁定用例需要 6 次），
                       # 抬高限流阈值以免与 IP 维度限流（默认 10/min）互相干扰。
                       "WEB_LOGIN_RATE_LIMIT_COUNT": "1000"},
        str_log_tag="sp-auth-server")
    obj_server = types.SimpleNamespace(endpoint=str_endpoint, root=path_root,
                                       proc=proc, seed=map_seed)
    try:
        yield obj_server
    finally:
        # 撤权用例会重启服务端，终止的是当时记在 obj_server.proc 上的进程。
        sp_server.terminate(obj_server.proc)


def _unique(str_prefix: str) -> str:
    return f"{str_prefix}-{uuid.uuid4().hex[:8]}"


def _login(str_endpoint: str, str_username: str, str_password: str):
    return requests.post(f"{str_endpoint}/v1/auth/login", timeout=30,
                         json={"username": str_username, "password": str_password,
                               "client": "program"})


def test_web_user_login_and_project_flow(server):
    """创建账号 -> 登录 -> 选项目 -> 业务接口可写。"""
    str_project, str_username = server.seed["auth-flow"]
    res_login = _login(server.endpoint, str_username, k_password)
    assert res_login.status_code == 200, res_login.text
    js_login = res_login.json()
    assert js_login["user"]["username"] == str_username
    assert js_login["current_project_id"] is None
    assert js_login["projects"][0]["project_id"] == str_project
    assert "session_token" in js_login
    str_session = js_login["session_token"]

    # 未选项目：业务接口 403 project_required（不自动选第一个项目，§4.7）。
    res_no_project = requests.post(
        f"{server.endpoint}/v1/packages", timeout=30, json={},
        headers={"Authorization": f"Bearer {str_session}", "Idempotency-Key": "k-no-proj"})
    assert res_no_project.status_code == 403
    assert res_no_project.json()["error"]["code"] == "project_required"

    res_select = requests.post(
        f"{server.endpoint}/v1/auth/project", timeout=30,
        headers={"Authorization": f"Bearer {str_session}"},
        json={"project_id": str_project})
    assert res_select.status_code == 200, res_select.text
    res_pkg = requests.post(
        f"{server.endpoint}/v1/packages", timeout=30, json={},
        headers={"Authorization": f"Bearer {str_session}", "Idempotency-Key": "k-pkg-1"})
    assert res_pkg.status_code in (200, 201), res_pkg.text


def test_web_login_errors_are_uniform(server):
    """用户不存在、密码错误与账户锁定返回同一 401（防枚举、防锁定探测，§8.1/§4.1）。

    锁定与不存在的用户必须**完全不可区分**：状态、code、消息一致，且都不带 `Retry-After`
    （否则未认证方可据此探测账号是否存在、还剩多久解锁）。
    """
    _, str_username = server.seed["auth-enum"]
    res_missing = _login(server.endpoint, _unique("nouser"), "some-password-123")
    res_wrong = _login(server.endpoint, str_username, "wrong-password-456")
    assert res_missing.status_code == 401
    assert res_wrong.status_code == 401
    js_missing = res_missing.json()["error"]
    js_wrong = res_wrong.json()["error"]
    assert js_missing["code"] == "invalid_credentials"
    assert js_wrong["code"] == "invalid_credentials"
    assert js_missing["message"] == js_wrong["message"]

    # 连续失败到锁定（WEB_LOGIN_MAX_FAILURES 默认 5）后，响应仍须与不存在用户完全一致。
    for _ in range(5):
        _login(server.endpoint, str_username, "wrong-password-456")
    res_locked = _login(server.endpoint, str_username, "wrong-password-456")
    assert res_locked.status_code == 401
    # 只比 code/message：body 里的 request_id 每次请求都不同。
    assert res_locked.json()["error"]["code"] == js_missing["code"]
    assert res_locked.json()["error"]["message"] == js_missing["message"]
    assert "Retry-After" not in res_locked.headers
    assert "Retry-After" not in res_missing.headers


def test_successful_login_resets_failure_counter(server):
    """成功登录必须清零连续失败计数（§8.3，P2 回归）。

    回归点：登录成功后的清理原本由两条 Raft 命令完成、且调用方忽略返回值——会话已建立
    却残留失败计数时，用户在锁定门槛（默认 5 次）前"少一次机会"。现在清理合并为一条原子
    命令并检查提交结果。观测方式：在门槛之前先成功登录一次；若计数未清零，后面第 5 次
    失败会恰好锁死账号，随后即使密码正确也返回 401。
    """
    _, str_username = server.seed["auth-clear"]
    for _ in range(4):
        assert _login(server.endpoint, str_username, "wrong-password-456").status_code == 401
    assert _login(server.endpoint, str_username, k_password).status_code == 200, \
        "第 5 次尝试之前账号不应被锁定"
    assert _login(server.endpoint, str_username, "wrong-password-456").status_code == 401
    res_reset = _login(server.endpoint, str_username, k_password)
    assert res_reset.status_code == 200, "成功登录已清零失败计数，第 6 次尝试不应被锁定"


def test_web_select_unauthorized_project_returns_404(server):
    """切换到无授权项目统一 404（不泄漏项目存在性，§4.3）。"""
    _, str_other, str_username = server.seed["auth-grant"]
    str_session = _login(server.endpoint, str_username, k_password).json()["session_token"]
    res = requests.post(
        f"{server.endpoint}/v1/auth/project", timeout=30,
        headers={"Authorization": f"Bearer {str_session}"},
        json={"project_id": str_other})
    assert res.status_code == 404


def test_legacy_token_mode_reject(server):
    """reject 模式下旧项目 Token 一律 401 legacy_token_disabled（§2 规则 4/5）。"""
    _, str_token = server.seed["auth-legacy"]
    res = requests.get(f"{server.endpoint}/v1/packages", timeout=30,
                       headers={"Authorization": f"Bearer {str_token}"})
    assert res.status_code == 401
    assert res.json()["error"]["code"] == "legacy_token_disabled"

    # 但**无效/随机 Bearer 不是旧 Token**：必须是 401 unauthorized，不能被算作旧 Token 命中
    # （否则任意乱码都会污染 sp_auth_legacy_token_requests_total，也无法据此判断升级进度）。
    res_bogus = requests.get(f"{server.endpoint}/v1/packages", timeout=30,
                             headers={"Authorization": "Bearer " + "ab" * 32})
    assert res_bogus.status_code == 401, res_bogus.text
    assert res_bogus.json()["error"]["code"] == "unauthorized", res_bogus.text

def test_revoked_project_is_cleared_from_browser_session(server, tmp_path_factory):
    """撤权后，浏览器会话在解析时清除当前项目（P1 回归）。

    授权被 revoke-project 撤销后**只删授权键，不撤销任何会话**（§7）：浏览器会话在
    解析时清除已无授权的当前项目，程序会话则在下一次鉴权时因无授权被拒。
    若解析时仍保留旧的 project_id，浏览器就能继续以该项目读取数据——等于撤权失效。
    正确行为：解析会话时发现当前项目已无授权则清空，业务接口随之返回 403
    project_required。

    引擎持有 RocksDB 锁，撤权（离线引导）须停机执行；因此本用例停机撤权后重启，
    这也正是引擎撤权后的真实生效路径。

    注：会话 Cookie 带 Secure，Python 的 cookiejar 不会经明文 HTTP 回传，
    故这里手动取出 Cookie 值并以 Cookie 头发送（生产为 TLS 部署）。
    """
    str_project, str_username, str_user_id = server.seed["auth-brevoke"]

    res_login = requests.post(f"{server.endpoint}/v1/auth/login", timeout=30,
                              json={"username": str_username, "password": k_password,
                                    "client": "browser"})
    assert res_login.status_code == 200, res_login.text
    js_login = res_login.json()
    csrf = js_login["csrf_token"]
    # 从 Set-Cookie 取会话值，手动构造 Cookie 头（绕过 cookiejar 的 Secure 限制）。
    str_cookie = res_login.headers["Set-Cookie"].split(";", 1)[0]
    hdr_cookie = {"Cookie": str_cookie}

    res_select = requests.post(f"{server.endpoint}/v1/auth/project", timeout=30,
                               headers={**hdr_cookie, "X-CSRF-Token": csrf},
                               json={"project_id": str_project})
    assert res_select.status_code == 200, res_select.text
    csrf = res_select.json().get("csrf_token", csrf)
    res_pkg = requests.post(f"{server.endpoint}/v1/packages", timeout=30,
                            headers={**hdr_cookie, "X-CSRF-Token": csrf,
                                     "Idempotency-Key": "brevoke-1"},
                            json={})
    assert res_pkg.status_code in (200, 201), res_pkg.text

    # 停机后撤权：引导直接写引擎状态机，服务运行期会被实例锁拒绝。
    # 经 sp_server 的引导封装（等同 `sp_admin user revoke-project`）执行：sp_admin
    # 子进程按 §7.1 只传白名单环境，不继承 LD_LIBRARY_PATH，因此开发机构建下不能经它
    # 启动引擎；本用例验证的是撤权后的会话行为，不是 CLI 接线（后者见 test_remediation_python_p1）。
    sp_server.terminate(server.proc)
    sp_server.bootstrap_revoke_project(str_user_id, str_project, server.root)

    proc, str_endpoint = sp_server.launch_server(
        server.root, map_extra_env={"AUTH_LEGACY_TOKEN_MODE": "reject"},
        str_log_tag="sp-auth-server2")
    server.proc = proc
    server.endpoint = str_endpoint

    # 浏览器会话仍有效，但当前项目应被清除 → 业务接口 403 project_required。
    res_session = requests.get(f"{str_endpoint}/v1/auth/session", timeout=30,
                               headers=hdr_cookie)
    assert res_session.status_code == 200, res_session.text
    assert res_session.json()["current_project_id"] is None, res_session.text
    res_business = requests.post(f"{str_endpoint}/v1/packages", timeout=30,
                                 headers={**hdr_cookie, "X-CSRF-Token": csrf,
                                          "Idempotency-Key": "brevoke-2"},
                                 json={})
    assert res_business.status_code == 403
    assert res_business.json()["error"]["code"] == "project_required"
    res_transfer = requests.get(f"{str_endpoint}/v1/packages", timeout=30,
                                headers={**hdr_cookie, "X-Project-ID": str_project})
    assert res_transfer.status_code == 404, res_transfer.text

def test_browser_transfer_uses_cookie_and_request_project(server):
    """Cookie 直接传输：任务项目独立于当前项目，授权/CSRF/用户绑定逐次校验。"""
    import hashlib

    str_first, str_second, str_readonly, str_username = server.seed["transfer"]
    res_login = requests.post(f"{server.endpoint}/v1/auth/login", timeout=30,
                              json={"username": str_username, "password": k_password,
                                    "client": "browser"})
    assert res_login.status_code == 200, res_login.text
    assert "session_token" not in res_login.json()
    map_cookie = {"Cookie": res_login.headers["Set-Cookie"].split(";", 1)[0]}
    res_select = requests.post(f"{server.endpoint}/v1/auth/project", timeout=30,
                               headers={**map_cookie, "X-CSRF-Token": res_login.json()["csrf_token"]},
                               json={"project_id": str_second})
    assert res_select.status_code == 200, res_select.text
    map_headers = {**map_cookie, "X-CSRF-Token": res_select.json()["csrf_token"],
                   "X-Project-ID": str_first, "X-User-ID": res_login.json()["user"]["id"],
                   "Idempotency-Key": "browser-transfer"}
    by_data = b"browser-direct-upload"
    str_digest = hashlib.sha256(by_data).hexdigest()
    js_body = {"size": len(by_data), "sha256": str_digest}
    for str_csrf in (None, "wrong-csrf"):
        map_bad = dict(map_headers)
        if str_csrf is None:
            del map_bad["X-CSRF-Token"]
        else:
            map_bad["X-CSRF-Token"] = str_csrf
        res_bad = requests.post(f"{server.endpoint}/v1/uploads", timeout=30,
                                 headers=map_bad, json=js_body)
        assert res_bad.status_code == 403, res_bad.text
        assert res_bad.json()["error"]["code"] == "csrf_failed"
    res_create = requests.post(f"{server.endpoint}/v1/uploads", timeout=30,
                               headers=map_headers, json=js_body)
    assert res_create.status_code == 201, res_create.text
    js_upload = res_create.json()
    assert js_upload["project_id"] == str_first
    str_upload = js_upload["upload_id"]
    res_part = requests.put(f"{server.endpoint}/v1/uploads/{str_upload}/parts/0", timeout=30,
                            headers={**map_headers, "X-Content-SHA256": str_digest}, data=by_data)
    assert res_part.status_code == 200, res_part.text
    res_complete = requests.post(f"{server.endpoint}/v1/uploads/{str_upload}/complete", timeout=30,
                                 headers=map_headers, json={})
    assert res_complete.status_code == 200, res_complete.text
    str_blob = res_complete.json()["blob_id"]
    res_blob = requests.get(f"{server.endpoint}/v1/blobs/{str_blob}", timeout=30, headers=map_headers)
    assert res_blob.status_code == 200 and res_blob.content == by_data
    res_range = requests.get(f"{server.endpoint}/v1/blobs/{str_blob}", timeout=30,
                             headers={**map_headers, "Range": "bytes=2-7"})
    assert res_range.status_code == 206 and res_range.content == by_data[2:8]
    for str_project in (str_second, str_readonly, "f" * 32):
        res_cross = requests.get(f"{server.endpoint}/v1/blobs/{str_blob}", timeout=30,
                                 headers={**map_headers, "X-Project-ID": str_project})
        assert res_cross.status_code == 404, res_cross.text
    res_readonly = requests.post(f"{server.endpoint}/v1/uploads", timeout=30,
                                 headers={**map_headers, "X-Project-ID": str_readonly}, json=js_body)
    assert res_readonly.status_code == 403, res_readonly.text
    res_user = requests.get(f"{server.endpoint}/v1/blobs/{str_blob}", timeout=30,
                            headers={**map_headers, "X-User-ID": "different-user"})
    assert res_user.status_code == 403, res_user.text
    res_session = requests.get(f"{server.endpoint}/v1/auth/session", timeout=30, headers=map_cookie)
    assert res_session.json()["current_project_id"] == str_second
    # 已移除的签发端点不再存在。
    res_removed = requests.post(f"{server.endpoint}/v1/auth/agent-session", timeout=30,
                                headers=map_headers, json={"project_id": str_first})
    assert res_removed.status_code == 404, res_removed.text
    res_logout = requests.post(f"{server.endpoint}/v1/auth/logout", timeout=30,
                               headers={**map_cookie, "X-CSRF-Token": res_session.json()["csrf_token"]}, json={})
    assert res_logout.status_code == 204, res_logout.text
    res_after = requests.get(f"{server.endpoint}/v1/blobs/{str_blob}", timeout=30, headers=map_headers)
    assert res_after.status_code == 401, res_after.text
