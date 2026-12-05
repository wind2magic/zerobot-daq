"""真实服务上的上传到期、后台清理与显式重建。

cv8 原子分片在 apply 内用命令时间复核 TTL（docs/api.md 上传分片契约）：
后台未清理时 GET 可仍返回 200/OPEN，但新分片必须返回 410 upload_expired，
不写块记录或会话进度。GET 成功不是分片/完成的传输租约。
SDK 默认传播到期错误并保留恢复记录；显式 opt-in 可在 GET 或后续传输阶段
确认到期后换新随机键重建一次。已清理 EXPIRED 会话仍为 410，未知会话为 404。
"""

from __future__ import annotations

import hashlib
import random
import time
from datetime import datetime, timezone
from pathlib import Path

import pytest
import requests

import sp_server
from sp_client.client import StorageClient
from sp_client.errors import SpGoneError, SpNotFoundError
from sp_client.retry import RetryPolicy

# 模块级 gate：缺二进制时跳过；SP_TEST_SERVER_BIN 配错或 SP_REQUIRE_SERVER_BIN=1 时硬错误。
sp_server.server_bin_or_skip()

k_ttl_seconds = 1
"""会话存活期（秒）。调小以便在秒级观察到"到期未清/已清"两种现场。"""


class _LiveServer:
    """真实服务 + 两个项目的令牌，供现场用例复用。"""

    def __init__(self, path_root: Path, proc, str_endpoint: str):
        self.root = path_root
        self.proc = proc
        self.endpoint = str_endpoint
        self.project_a = ""
        self.token_a = ""
        self.project_b = ""
        self.token_b = ""


def _launch(path_root: Path, v_env: dict, str_tag: str) -> _LiveServer:
    path_root.mkdir(parents=True, exist_ok=True)
    obj = _LiveServer(path_root, None, "")
    obj.project_a = sp_server.create_project(f"{str_tag}-a", path_root)
    obj.token_a = sp_server.issue_token(obj.project_a, path_root, b_write=True)
    obj.project_b = sp_server.create_project(f"{str_tag}-b", path_root)
    obj.token_b = sp_server.issue_token(obj.project_b, path_root, b_write=True)
    map_env = {"AUTH_LEGACY_TOKEN_MODE": "shadow", "UPLOAD_TTL_SECONDS": str(k_ttl_seconds)}
    map_env.update(v_env)
    obj.proc, obj.endpoint = sp_server.launch_server(
        path_root, map_extra_env=map_env, str_log_tag=f"sp-resume-live-{str_tag}")
    return obj


@pytest.fixture(scope="module")
def server_unswept(tmp_path_factory):
    """到期未清现场：维护循环周期极大，会话不会被置 EXPIRED。"""

    obj = _launch(tmp_path_factory.mktemp("resume-live-unswept"),
                  {"EXPIRE_SWEEP_SECONDS": "3600", "UPLOAD_TTL_SECONDS": "3"}, "unswept")
    try:
        yield obj
    finally:
        sp_server.terminate(obj.proc)


@pytest.fixture(scope="module")
def server_swept(tmp_path_factory):
    """到期已清现场：维护循环秒级，会话到期后被扫描置 EXPIRED（410）。"""

    obj = _launch(tmp_path_factory.mktemp("resume-live-swept"),
                  {"EXPIRE_SWEEP_SECONDS": "1"}, "swept")
    try:
        yield obj
    finally:
        sp_server.terminate(obj.proc)


def _make_client(obj: _LiveServer, path_state: Path, str_token: str = "", str_project: str = ""):
    return StorageClient(
        obj.endpoint, str_token or obj.token_a, str_project=str_project or obj.project_a,
        path_state_dir=str(path_state),
        opt_retry_policy=RetryPolicy(n_max_retries=2, d_base_delay=0.01, d_max_delay=0.05))


def _headers(str_token: str) -> dict:
    return {"Authorization": f"Bearer {str_token}"}


def _get_upload(obj: _LiveServer, str_upload_id: str, str_token: str = "") -> requests.Response:
    return requests.get(f"{obj.endpoint}/v1/uploads/{str_upload_id}",
                        headers=_headers(str_token or obj.token_a), timeout=10)


def _wait_swept(obj: _LiveServer, str_upload_id: str, d_timeout: float = 30.0):
    """轮询到会话不再是 200（即过期扫描已把它置 EXPIRED）；返回最后一次响应。"""

    tp_deadline = time.monotonic() + d_timeout
    res = _get_upload(obj, str_upload_id)
    while res.status_code == 200 and time.monotonic() < tp_deadline:
        time.sleep(0.2)
        res = _get_upload(obj, str_upload_id)
    return res


def _expires_passed(str_expires_at: str) -> bool:
    return str_expires_at <= datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")


# ---------------------------------------------------------------------------
# 现场 1：到期未清 —— GET 可观测 OPEN，cv8 写入拒绝；重建必须显式 opt-in。
# ---------------------------------------------------------------------------


def _wait_wall_expired(session):
    assert session.opt_expires_at
    deadline = time.monotonic() + 15
    while not _expires_passed(session.opt_expires_at) and time.monotonic() < deadline:
        time.sleep(0.1)
    assert _expires_passed(session.opt_expires_at), "会话未在有界等待内到期"


def test_live_unswept_expiry_rejects_atomic_part_without_progress(server_unswept, tmp_path):
    client = _make_client(server_unswept, tmp_path / "state")
    by_data = b"unswept-live" * 16
    session = client.create_upload(len(by_data), hashlib.sha256(by_data).hexdigest())
    _wait_wall_expired(session)
    res_get = _get_upload(server_unswept, session.str_upload_id)
    assert res_get.status_code == 200, res_get.text
    assert res_get.json()["state"] == "OPEN"
    assert res_get.json()["expires_at"] == session.opt_expires_at
    res_put = requests.put(
        f"{server_unswept.endpoint}/v1/uploads/{session.str_upload_id}/parts/0", data=by_data,
        headers={**_headers(server_unswept.token_a),
                 "X-Content-SHA256": hashlib.sha256(by_data).hexdigest(),
                 "Content-Type": "application/octet-stream"}, timeout=60)
    assert res_put.status_code == 410, res_put.text
    assert res_put.json()["error"]["code"] == "upload_expired"
    after = _get_upload(server_unswept, session.str_upload_id)
    assert after.status_code == 200 and after.json()["state"] == "OPEN", after.text
    assert after.json()["parts"] == [], "被拒分片不得留下半提交进度"


@pytest.mark.parametrize("b_restart", [False, True])
def test_live_sdk_unswept_expiry_requires_explicit_restart(
        server_unswept, tmp_path, monkeypatch, b_restart):
    client = _make_client(server_unswept, tmp_path / "state")
    by_data = b"unswept-sdk" * 16
    path_file = tmp_path / "unswept.bin"
    path_file.write_bytes(by_data)
    session = client.create_upload(len(by_data), hashlib.sha256(by_data).hexdigest(),
                                   opt_idempotency_key=f"unswept-key-{b_restart}")
    key = f"unswept-key-{b_restart}"
    record_key = client.m_store.record_key(
        client.endpoint, client.project, client.token_fingerprint, path_file)
    client.m_store.save(record_key, client._build_record(
        path_file, len(by_data), hashlib.sha256(by_data).hexdigest(), path_file.stat(),
        session.str_upload_id, key))
    _wait_wall_expired(session)
    assert _get_upload(server_unswept, session.str_upload_id).json()["state"] == "OPEN"
    created = []
    create = client.create_upload

    def observe_create(n_size, str_sha256, *, opt_idempotency_key=None):
        replacement = create(n_size, str_sha256, opt_idempotency_key=opt_idempotency_key)
        created.append((replacement.str_upload_id, opt_idempotency_key))
        return replacement

    monkeypatch.setattr(client, "create_upload", observe_create)
    if not b_restart:
        with pytest.raises(SpGoneError) as exc_info:
            client.resume_upload(opt_upload_id=session.str_upload_id, opt_path=path_file)
        assert exc_info.value.opt_code == "upload_expired"
        assert exc_info.value.opt_status == 410
        assert not created
        assert client.m_store.load(record_key)["upload_id"] == session.str_upload_id
    else:
        blob = client.resume_upload(opt_upload_id=session.str_upload_id, opt_path=path_file,
                                    b_restart_on_expired=True, opt_idempotency_key=key)
        assert blob.str_sha256 == hashlib.sha256(by_data).hexdigest()
        assert len(created) == 1 and created[0][0] != session.str_upload_id
        assert created[0][1] != key
        response = requests.get(f"{server_unswept.endpoint}/v1/blobs/{blob.str_blob_id}",
                                headers=_headers(server_unswept.token_a), timeout=10)
        assert response.status_code == 200 and response.content == by_data


# ---------------------------------------------------------------------------
# 现场 2：到期已清 —— 410 upload_expired
# ---------------------------------------------------------------------------


def test_live_swept_session_returns_410_upload_expired(server_swept, tmp_path):
    """真实回收（扫描置 EXPIRED）后：GET/complete 都是 410，分片是 409，且不变成 404。"""

    client = _make_client(server_swept, tmp_path / "state")
    by_data = b"swept-live" * 16
    session = client.create_upload(len(by_data), hashlib.sha256(by_data).hexdigest())

    res_get = _wait_swept(server_swept, session.str_upload_id)
    assert res_get.status_code == 410, res_get.text
    assert res_get.json()["error"]["code"] == "upload_expired"
    assert res_get.json()["error"]["message"] == "上传会话已过期"

    # 会话记录不被删除：同一 upload_id 反复查询恒为 410（不是 404）。
    assert _get_upload(server_swept, session.str_upload_id).status_code == 410

    res_done = requests.post(
        f"{server_swept.endpoint}/v1/uploads/{session.str_upload_id}/complete",
        headers=_headers(server_swept.token_a), json={}, timeout=30)
    assert res_done.status_code == 410, res_done.text
    assert res_done.json()["error"]["code"] == "upload_expired"

    str_digest = hashlib.sha256(by_data).hexdigest()
    res_put = requests.put(
        f"{server_swept.endpoint}/v1/uploads/{session.str_upload_id}/parts/0", data=by_data,
        headers=dict(_headers(server_swept.token_a), **{
            "X-Content-SHA256": str_digest, "Content-Type": "application/octet-stream"}),
        timeout=30)
    assert res_put.status_code == 409, res_put.text
    assert res_put.json()["error"]["code"] == "invalid_state"
    assert res_put.json()["error"]["message"] == "会话不接受分片"

    # SDK 侧：410 映射为 SpGoneError 并携带稳定 code/status。
    with pytest.raises(SpGoneError) as exc_info:
        client.get_upload(session.str_upload_id)
    assert exc_info.value.opt_status == 410
    assert exc_info.value.opt_code == "upload_expired"


def test_live_swept_default_resume_propagates_without_new_session(server_swept, tmp_path):
    """默认（无 opt-in）传播 410，且**不隐式新建**会话。"""

    client = _make_client(server_swept, tmp_path / "state")
    by_data = b"default-propagate" * 16
    path_file = tmp_path / "default.bin"
    path_file.write_bytes(by_data)
    session = client.create_upload(len(by_data), hashlib.sha256(by_data).hexdigest())
    str_record_key = client.m_store.record_key(
        client.endpoint, client.project, client.token_fingerprint, path_file)
    client.m_store.save(str_record_key, client._build_record(
        path_file, len(by_data), hashlib.sha256(by_data).hexdigest(), path_file.stat(),
        session.str_upload_id, "default-key"))
    assert _wait_swept(server_swept, session.str_upload_id).status_code == 410

    v_creates: list = []
    fn_create = client.create_upload

    def _spy_create(n_size, str_sha256, opt_idempotency_key=None):
        v_creates.append(opt_idempotency_key)
        return fn_create(n_size, str_sha256, opt_idempotency_key=opt_idempotency_key)

    client.create_upload = _spy_create  # type: ignore[assignment]
    js_record_before = client.m_store.load(str_record_key)
    with pytest.raises(SpGoneError):
        client.resume_upload(opt_upload_id=session.str_upload_id, opt_path=path_file)
    assert v_creates == []  # 没有隐式新建
    assert client.m_store.load(str_record_key) == js_record_before  # 记录原样保留


def test_live_swept_optin_restart_builds_new_session(server_swept, tmp_path):
    """显式 opt-in：重建新会话并完成上传；旧会话仍是 410（不被复活）。"""

    client = _make_client(server_swept, tmp_path / "state")
    by_data = b"optin-live" * 16
    path_file = tmp_path / "optin.bin"
    path_file.write_bytes(by_data)
    session = client.create_upload(len(by_data), hashlib.sha256(by_data).hexdigest())
    client.m_store.save(client.m_store.record_key(
        client.endpoint, client.project, client.token_fingerprint, path_file),
        client._build_record(path_file, len(by_data), hashlib.sha256(by_data).hexdigest(),
                             path_file.stat(), session.str_upload_id, "optin-old-key"))
    assert _wait_swept(server_swept, session.str_upload_id).status_code == 410

    v_created: list = []
    fn_create = client.create_upload

    def _spy_create(n_size, str_sha256, opt_idempotency_key=None):
        str_now = fn_create(n_size, str_sha256, opt_idempotency_key=opt_idempotency_key)
        v_created.append((str_now.str_upload_id, opt_idempotency_key))
        return str_now

    client.create_upload = _spy_create  # type: ignore[assignment]
    blob = client.resume_upload(opt_upload_id=session.str_upload_id, opt_path=path_file,
                                b_restart_on_expired=True)
    assert blob.str_sha256 == hashlib.sha256(by_data).hexdigest()
    assert len(v_created) == 1
    str_new_id, str_new_key = v_created[0]
    assert str_new_id != session.str_upload_id
    assert str_new_key != "optin-old-key"
    # 旧会话没有被复活：仍是 410。
    assert _get_upload(server_swept, session.str_upload_id).status_code == 410
    # 新会话已经 COMPLETE，可直接读回。
    assert client.get_upload(str_new_id).str_state == "COMPLETE"


def test_live_swept_optin_must_not_reuse_recycled_idempotency_key(server_swept, tmp_path):
    """显式传入旧会话的幂等键时，opt-in 重建必须换键——否则回放死会话、opt-in 失效。

    现场复现（修复前）：POST /v1/uploads 命中旧会话创建缓存 → 返回已 EXPIRED 的
    upload_id → 分片 409 invalid_state → SDK 复核会话拿到 410 → 调用方即使 opt-in
    仍然只见 SpGoneError，文件上传永久卡住。
    """

    client = _make_client(server_swept, tmp_path / "state")
    by_data = b"recycled-live" * 16
    path_file = tmp_path / "recycled.bin"
    path_file.write_bytes(by_data)
    str_old_key = "recycled-old-key"
    session = client.create_upload(len(by_data), hashlib.sha256(by_data).hexdigest(),
                                   opt_idempotency_key=str_old_key)
    client.m_store.save(client.m_store.record_key(
        client.endpoint, client.project, client.token_fingerprint, path_file),
        client._build_record(path_file, len(by_data), hashlib.sha256(by_data).hexdigest(),
                             path_file.stat(), session.str_upload_id, str_old_key))
    assert _wait_swept(server_swept, session.str_upload_id).status_code == 410

    v_created: list = []
    fn_create = client.create_upload

    def _spy_create(n_size, str_sha256, opt_idempotency_key=None):
        str_now = fn_create(n_size, str_sha256, opt_idempotency_key=opt_idempotency_key)
        v_created.append((str_now.str_upload_id, opt_idempotency_key))
        return str_now

    client.create_upload = _spy_create  # type: ignore[assignment]
    blob = client.resume_upload(opt_upload_id=session.str_upload_id, opt_path=path_file,
                                b_restart_on_expired=True, opt_idempotency_key=str_old_key)
    assert blob.str_sha256 == hashlib.sha256(by_data).hexdigest()
    assert v_created, "重建必须走 create_upload"
    str_new_id, str_new_key = v_created[0]
    assert str_new_id != session.str_upload_id
    assert str_new_key != str_old_key


# ---------------------------------------------------------------------------
# 现场 3：404 的真实语义（不存在 / 跨项目键空间）
# ---------------------------------------------------------------------------


def test_live_unknown_upload_id_returns_404_not_found(server_swept, tmp_path):
    """从未存在的 upload_id → 404 not_found（与到期回收的 410 区分开）。"""

    client = _make_client(server_swept, tmp_path / "state")
    str_unknown = "%032x" % random.getrandbits(128)

    res = _get_upload(server_swept, str_unknown)
    assert res.status_code == 404, res.text
    assert res.json()["error"]["code"] == "not_found"
    assert res.json()["error"]["message"] == "上传会话不存在"

    with pytest.raises(SpNotFoundError) as exc_info:
        client.get_upload(str_unknown)
    assert exc_info.value.opt_status == 404
    assert exc_info.value.opt_code == "not_found"


def test_live_foreign_project_session_is_404_not_410(server_swept, tmp_path):
    """另一个项目键空间里的会话：对本项目是 404（键不存在），不是 410。"""

    client_b = _make_client(server_swept, tmp_path / "state-b",
                            str_token=server_swept.token_b, str_project=server_swept.project_b)
    by_data = b"foreign-project" * 16
    session_b = client_b.create_upload(len(by_data), hashlib.sha256(by_data).hexdigest())

    res = _get_upload(server_swept, session_b.str_upload_id, str_token=server_swept.token_a)
    assert res.status_code == 404, res.text
    assert res.json()["error"]["code"] == "not_found"
    # 属主项目自己看得到（排除"会话根本没建成"的误判）。
    assert _get_upload(server_swept, session_b.str_upload_id,
                       str_token=server_swept.token_b).status_code == 200
