"""SDK 恢复会话 404/410 与显式 opt-in（批次 5 §7.3，验收矩阵 B5-6.7-05 / B5-6.7-07）。

覆盖：会话 404/410 默认传播、不隐式新建；显式 b_restart_on_expired=True 才处理两者；
重建用新随机幂等键且不跨文件/项目重建（身份不符失败）；显式 resume_upload ID 优先，
旧 ID 不再被写回。
"""

from __future__ import annotations

import hashlib
from concurrent.futures import ThreadPoolExecutor

import pytest

from sp_client.errors import (SpGoneError, SpLocalFileChangedError, SpNotFoundError,
                            SpStateError, SpUnavailableError)


def _sha256(by_data: bytes) -> str:
    return hashlib.sha256(by_data).hexdigest()


def _make_file(tmp_path, str_name: str, by_data: bytes):
    path_file = tmp_path / str_name
    path_file.write_bytes(by_data)
    return path_file


def _expire_upload(fake_server, str_upload_id: str) -> None:
    fake_server.state.uploads[str_upload_id]["state"] = "EXPIRED"


def _forget_upload(fake_server, str_upload_id: str) -> None:
    """删除会话记录：GET 返回 404（真实服务回收后的一种可能）。"""

    fake_server.state.uploads.pop(str_upload_id, None)


# ---------------------------------------------------------------------------
# 410 upload_expired：默认传播 / opt-in 重建
# ---------------------------------------------------------------------------


def test_resume_default_propagates_410(fake_server, make_client, tmp_path):
    by_data = b"expired-content" * 8
    path_file = _make_file(tmp_path, "expired.bin", by_data)
    client = make_client(fake_server)
    session = client.create_upload(len(by_data), _sha256(by_data))
    _expire_upload(fake_server, session.str_upload_id)
    n_creates = len(fake_server.state.find_requests("POST", r"^/v1/uploads$"))

    with pytest.raises(SpGoneError):
        client.resume_upload(opt_upload_id=session.str_upload_id, opt_path=path_file)
    # 未显式 opt-in：不隐式新建会话。
    assert len(fake_server.state.find_requests("POST", r"^/v1/uploads$")) == n_creates


def test_resume_restart_on_expired_rebuilds(fake_server, make_client, tmp_path):
    by_data = b"expired-content" * 8
    path_file = _make_file(tmp_path, "expired.bin", by_data)
    client = make_client(fake_server)
    session = client.create_upload(len(by_data), _sha256(by_data))
    _expire_upload(fake_server, session.str_upload_id)

    blob = client.resume_upload(opt_upload_id=session.str_upload_id, opt_path=path_file,
                                b_restart_on_expired=True)
    assert blob.str_sha256 == _sha256(by_data)
    # 重建走 create_upload。
    assert len(fake_server.state.find_requests("POST", r"^/v1/uploads$")) >= 2


@pytest.mark.parametrize("str_method,str_suffix", [("PUT", r"/parts/"), ("POST", r"/complete$")])
@pytest.mark.parametrize("b_restart", [False, True])
def test_resume_expiry_after_get_requires_explicit_restart(
        fake_server, make_client, tmp_path, str_method, str_suffix, b_restart):
    """GET 仍 OPEN 不代表分片/完成拥有租约；只在 opt-in 时重建一次。"""
    by_data = b"expired-after-get" * 8
    path_file = _make_file(tmp_path, "late-expiry.bin", by_data)
    client = make_client(fake_server)
    session = client.create_upload(len(by_data), _sha256(by_data), opt_idempotency_key="old-key")
    str_record_key = _save_record(client, path_file, by_data, session.str_upload_id, "old-key")
    fake_server.state.add_failure(str_method, "/v1/uploads/" + session.str_upload_id + str_suffix,
                                  410, opt_code="upload_expired")
    if b_restart:
        blob = client.resume_upload(opt_upload_id=session.str_upload_id, opt_path=path_file,
                                    b_restart_on_expired=True, opt_idempotency_key="old-key")
        assert blob.str_sha256 == _sha256(by_data)
        assert len(_create_keys(fake_server)) == 2
        assert _create_keys(fake_server)[-1] != "old-key"
        assert client.m_store.load(str_record_key) is None
    else:
        with pytest.raises(SpGoneError) as exc_info:
            client.resume_upload(opt_upload_id=session.str_upload_id, opt_path=path_file)
        assert exc_info.value.opt_code == "upload_expired"
        assert len(_create_keys(fake_server)) == 1
        assert client.m_store.load(str_record_key)["upload_id"] == session.str_upload_id


@pytest.mark.parametrize("str_method,str_suffix", [("PUT", r"/parts/"), ("POST", r"/complete$")])
def test_resume_late_nonexpiry_gone_does_not_restart(
        fake_server, make_client, tmp_path, str_method, str_suffix):
    by_data = b"not-upload-expiry" * 8
    path_file = _make_file(tmp_path, "other-gone.bin", by_data)
    client = make_client(fake_server)
    session = client.create_upload(len(by_data), _sha256(by_data))
    fake_server.state.add_failure(str_method, "/v1/uploads/" + session.str_upload_id + str_suffix,
                                  410, opt_code="blob_deleted")
    with pytest.raises(SpGoneError) as exc_info:
        client.resume_upload(opt_upload_id=session.str_upload_id, opt_path=path_file,
                             b_restart_on_expired=True)
    assert exc_info.value.opt_code == "blob_deleted"
    assert len(_create_keys(fake_server)) == 1


def test_resume_late_expiry_restarts_at_most_once(fake_server, make_client, tmp_path):
    by_data = b"bounded-expiry" * 8
    path_file = _make_file(tmp_path, "bounded.bin", by_data)
    client = make_client(fake_server)
    session = client.create_upload(len(by_data), _sha256(by_data))
    fake_server.state.add_failure("PUT", r"/parts/", 410, n_times=100, opt_code="upload_expired")
    with pytest.raises(SpGoneError):
        client.resume_upload(opt_upload_id=session.str_upload_id, opt_path=path_file,
                             b_restart_on_expired=True)
    assert len(_create_keys(fake_server)) == 2


def test_resume_late_expiry_without_record_uses_fresh_key(fake_server, make_client, tmp_path):
    by_data = b"late-no-record" * 8
    path_file = _make_file(tmp_path, "late-no-record.bin", by_data)
    client = make_client(fake_server)
    session = client.create_upload(len(by_data), _sha256(by_data), opt_idempotency_key="old-key")
    fake_server.state.add_failure("PUT", "/v1/uploads/" + session.str_upload_id + r"/parts/",
                                  410, opt_code="upload_expired")
    blob = client.resume_upload(opt_upload_id=session.str_upload_id, opt_path=path_file,
                                b_restart_on_expired=True, opt_idempotency_key="old-key")
    assert blob.str_sha256 == _sha256(by_data)
    assert len(_create_keys(fake_server)) == 2
    assert _create_keys(fake_server)[-1] != "old-key"


def test_resume_late_expiry_rechecks_source(fake_server, make_client, tmp_path, monkeypatch):
    by_data = b"late-source-change" * 8
    path_file = _make_file(tmp_path, "late-source-change.bin", by_data)
    client = make_client(fake_server)
    session = client.create_upload(len(by_data), _sha256(by_data))

    def expire_after_change(*args, **kwargs):
        path_file.write_bytes(b"changed")
        raise SpGoneError("expired", opt_status=410, opt_code="upload_expired")

    monkeypatch.setattr(client, "_put_part_from_file", expire_after_change)
    with pytest.raises(SpLocalFileChangedError):
        client.resume_upload(opt_upload_id=session.str_upload_id, opt_path=path_file,
                             b_restart_on_expired=True)
    assert len(_create_keys(fake_server)) == 1


# ---------------------------------------------------------------------------
# 404 not_found：默认传播 / opt-in 重建
# ---------------------------------------------------------------------------


def test_resume_default_propagates_404(fake_server, make_client, tmp_path):
    by_data = b"gone-content" * 8
    path_file = _make_file(tmp_path, "gone.bin", by_data)
    client = make_client(fake_server)
    session = client.create_upload(len(by_data), _sha256(by_data))
    _forget_upload(fake_server, session.str_upload_id)
    n_creates = len(fake_server.state.find_requests("POST", r"^/v1/uploads$"))

    with pytest.raises(SpNotFoundError):
        client.resume_upload(opt_upload_id=session.str_upload_id, opt_path=path_file)
    assert len(fake_server.state.find_requests("POST", r"^/v1/uploads$")) == n_creates


def test_resume_restart_on_expired_handles_404(fake_server, make_client, tmp_path):
    """404 也被 opt-in 覆盖：显式重启时同样重建会话。"""

    by_data = b"gone-content" * 8
    path_file = _make_file(tmp_path, "gone.bin", by_data)
    client = make_client(fake_server)
    session = client.create_upload(len(by_data), _sha256(by_data))
    _forget_upload(fake_server, session.str_upload_id)

    blob = client.resume_upload(opt_upload_id=session.str_upload_id, opt_path=path_file,
                                b_restart_on_expired=True)
    assert blob.str_sha256 == _sha256(by_data)


def test_restart_uses_new_random_idempotency_key(fake_server, make_client, tmp_path):
    """重建用新随机键，不复用旧会话的缓存键（显式传入的键才被使用）。"""

    by_data = b"rekey-content" * 8
    path_file = _make_file(tmp_path, "rekey.bin", by_data)
    client = make_client(fake_server)
    session = client.create_upload(len(by_data), _sha256(by_data))
    _expire_upload(fake_server, session.str_upload_id)

    v_keys_before = [js["headers"].get("Idempotency-Key")
                     for js in fake_server.state.find_requests("POST", r"^/v1/uploads$")]
    client.resume_upload(opt_upload_id=session.str_upload_id, opt_path=path_file,
                         b_restart_on_expired=True)
    v_keys_after = [js["headers"].get("Idempotency-Key")
                    for js in fake_server.state.find_requests("POST", r"^/v1/uploads$")]
    str_new = v_keys_after[-1]
    assert str_new not in v_keys_before
    assert str_new and len(str_new) == 32  # uuid4().hex


def test_restart_rejects_changed_local_file(fake_server, make_client, tmp_path):
    """opt-in 重建前核验本地文件与恢复记录一致；变化即失败，不跨内容重建。"""

    by_data = b"original-content" * 8
    path_file = _make_file(tmp_path, "changed.bin", by_data)
    client = make_client(fake_server)
    session = client.create_upload(len(by_data), _sha256(by_data))
    str_record_key = client.m_store.record_key(
        client.endpoint, client.project, client.token_fingerprint, path_file)
    client.m_store.save(str_record_key, client._build_record(
        path_file, len(by_data), _sha256(by_data), path_file.stat(),
        session.str_upload_id, "old-key"))
    _forget_upload(fake_server, session.str_upload_id)

    path_file.write_bytes(b"changed!" * 12)  # 本地内容改变
    with pytest.raises(SpLocalFileChangedError):
        client.resume_upload(opt_upload_id=session.str_upload_id, opt_path=path_file,
                             b_restart_on_expired=True)


# ---------------------------------------------------------------------------
# 显式 ID 与 path 旧记录（B5-6.7-07）
# ---------------------------------------------------------------------------


def test_resume_only_upload_id_without_path(fake_server, make_client, tmp_path):
    """只给 ID：按 upload_id 反查本地恢复记录定位文件。"""

    by_data = b"by-id-content" * 8
    path_file = _make_file(tmp_path, "by_id.bin", by_data)
    client = make_client(fake_server)
    session = client.create_upload(len(by_data), _sha256(by_data))
    str_record_key = client.m_store.record_key(
        client.endpoint, client.project, client.token_fingerprint, path_file)
    client.m_store.save(str_record_key, client._build_record(
        path_file, len(by_data), _sha256(by_data), path_file.stat(),
        session.str_upload_id, "k"))

    blob = client.resume_upload(opt_upload_id=session.str_upload_id)
    assert blob.str_sha256 == _sha256(by_data)


def test_resume_only_path(fake_server, make_client, tmp_path):
    """只给 path：用本地恢复记录里的 upload_id。"""

    by_data = b"by-path-content" * 8
    path_file = _make_file(tmp_path, "by_path.bin", by_data)
    client = make_client(fake_server)
    session = client.create_upload(len(by_data), _sha256(by_data))
    str_record_key = client.m_store.record_key(
        client.endpoint, client.project, client.token_fingerprint, path_file)
    client.m_store.save(str_record_key, client._build_record(
        path_file, len(by_data), _sha256(by_data), path_file.stat(),
        session.str_upload_id, "k"))

    blob = client.resume_upload(opt_path=path_file)
    assert blob.str_sha256 == _sha256(by_data)


def test_resume_nothing_given_raises_state_error(fake_server, make_client):
    client = make_client(fake_server)
    with pytest.raises(SpStateError):
        client.resume_upload()


def test_resume_explicit_id_wins_and_old_id_not_written_back(fake_server, make_client, tmp_path):
    """同时给 ID 与 path 且 path 记录指向别的会话：以 ID 为准，旧 ID 不写回。"""

    by_data = b"explicit-id" * 8
    path_file = _make_file(tmp_path, "explicit.bin", by_data)
    client = make_client(fake_server)
    session_stale = client.create_upload(len(by_data), _sha256(by_data))
    session_fresh = client.create_upload(len(by_data), _sha256(by_data))
    assert session_stale.str_upload_id != session_fresh.str_upload_id

    str_record_key = client.m_store.record_key(
        client.endpoint, client.project, client.token_fingerprint, path_file)
    client.m_store.save(str_record_key, client._build_record(
        path_file, len(by_data), _sha256(by_data), path_file.stat(),
        session_stale.str_upload_id, "stale-key"))

    v_seen: list[str] = []
    fn_real = client._upload_parts_and_complete

    def _spy(path_file2, session, st_before, record_key, fn_progress=None):
        js_saved = client.m_store.load(record_key)
        v_seen.append(str(js_saved.get("upload_id")) if js_saved else "")
        return fn_real(path_file2, session, st_before, record_key, fn_progress=fn_progress)

    client._upload_parts_and_complete = _spy  # type: ignore[assignment]
    client.resume_upload(opt_upload_id=session_fresh.str_upload_id, opt_path=path_file)
    assert v_seen == [session_fresh.str_upload_id]


# ---------------------------------------------------------------------------
# 默认失败 / 显式 opt-in 的完整边界（B5-6.7-05 §7.3）
#
# 判据：默认（无 opt-in）失败时**不换键、不写新记录**，本地恢复记录逐字节不变；
# opt-in 重建时换新随机键并原子写新记录，旧会话 ID 不写回；重建不得复用已回收会话
# 的幂等键——创建缓存会用旧 upload_id 回放，客户端随即在已 EXPIRED 的会话上分片，
# 得到 409 invalid_state，文件上传再次永久卡住。
# ---------------------------------------------------------------------------


def _record_key_for(client, path_file) -> str:
    return client.m_store.record_key(
        client.endpoint, client.project, client.token_fingerprint, path_file)


def _save_record(client, path_file, by_data: bytes, str_upload_id: str, str_key: str) -> str:
    str_record_key = _record_key_for(client, path_file)
    client.m_store.save(str_record_key, client._build_record(
        path_file, len(by_data), _sha256(by_data), path_file.stat(), str_upload_id, str_key))
    return str_record_key


def _create_keys(fake_server) -> list:
    """按发生顺序记录所有 POST /v1/uploads 的幂等键。"""

    return [js["headers"].get("Idempotency-Key")
            for js in fake_server.state.find_requests("POST", r"^/v1/uploads$")]


def test_default_failure_keeps_record_and_mints_no_key(fake_server, make_client, tmp_path):
    """默认（无 opt-in）失败：不新建会话、不换键、不写新记录。"""

    by_data = b"keep-record" * 8
    path_file = _make_file(tmp_path, "keep.bin", by_data)
    client = make_client(fake_server)
    session = client.create_upload(len(by_data), _sha256(by_data))
    str_record_key = _save_record(client, path_file, by_data, session.str_upload_id, "old-key")
    _expire_upload(fake_server, session.str_upload_id)

    v_keys_before = _create_keys(fake_server)
    js_record_before = client.m_store.load(str_record_key)

    with pytest.raises(SpGoneError):
        client.resume_upload(opt_upload_id=session.str_upload_id, opt_path=path_file)

    assert _create_keys(fake_server) == v_keys_before  # 未换新键（也没有新建会话）
    assert client.m_store.load(str_record_key) == js_record_before  # 旧记录原样保留


def test_optin_restart_mints_new_key_and_never_writes_back_old_session(
        fake_server, make_client, tmp_path):
    """opt-in 重建：换新键 + 原子写新记录，旧 upload_id 不出现在记录里。"""

    by_data = b"opt-in-record" * 8
    path_file = _make_file(tmp_path, "optin.bin", by_data)
    client = make_client(fake_server)
    session = client.create_upload(len(by_data), _sha256(by_data))
    str_record_key = _save_record(client, path_file, by_data, session.str_upload_id, "old-key")
    _expire_upload(fake_server, session.str_upload_id)

    v_seen: list[dict] = []
    fn_real = client._upload_parts_and_complete

    def _spy(path_file2, session_now, st_before, record_key, fn_progress=None):
        js_saved = client.m_store.load(record_key)
        v_seen.append(dict(js_saved or {}))
        return fn_real(path_file2, session_now, st_before, record_key, fn_progress=fn_progress)

    client._upload_parts_and_complete = _spy  # type: ignore[assignment]
    blob = client.resume_upload(opt_upload_id=session.str_upload_id, opt_path=path_file,
                                b_restart_on_expired=True)
    assert blob.str_sha256 == _sha256(by_data)
    assert len(v_seen) == 1
    assert v_seen[0]["upload_id"] not in ("", session.str_upload_id)
    assert v_seen[0]["idempotency_key"] != "old-key"
    # 新记录写入的键就是本次实际使用的请求键（记录与请求一致）。
    assert _create_keys(fake_server)[-1] == v_seen[0]["idempotency_key"]


def test_optin_restart_never_replays_recycled_idempotency_key(fake_server, make_client, tmp_path):
    """显式键与已回收会话的键相同时，重建必须换新键——否则回放旧 upload_id。

    现场后果：POST /v1/uploads 命中旧会话的创建缓存，返回已 EXPIRED 的 upload_id；
    随后分片请求得到 409 invalid_state，文件上传再次永久卡住。
    """

    by_data = b"recycled-key" * 8
    path_file = _make_file(tmp_path, "recycled.bin", by_data)
    client = make_client(fake_server)
    session = client.create_upload(len(by_data), _sha256(by_data), opt_idempotency_key="old-key")
    v_created: list[str] = []
    fn_create = client.create_upload

    def _spy_create(n_size, str_sha256, opt_idempotency_key=None):
        str_now = fn_create(n_size, str_sha256, opt_idempotency_key=opt_idempotency_key)
        v_created.append(str_now.str_upload_id)
        return str_now

    client.create_upload = _spy_create  # type: ignore[assignment]
    _save_record(client, path_file, by_data, session.str_upload_id, "old-key")
    _expire_upload(fake_server, session.str_upload_id)

    blob = client.resume_upload(opt_upload_id=session.str_upload_id, opt_path=path_file,
                                b_restart_on_expired=True, opt_idempotency_key="old-key")
    assert blob.str_sha256 == _sha256(by_data)
    assert v_created and v_created[0] != session.str_upload_id
    assert _create_keys(fake_server)[-1] != "old-key"


def test_repeated_resume_reuses_the_restart_key(fake_server, make_client, tmp_path):
    """重复调用不产生第二个新键：重建写下的键在后续续传里被复用。

    分片写入被注入故障打断（记录保留、会话仍 OPEN）；故障消失后再次续传同一会话，
    必须复用重建时的键——再 POST 一次就是"重复新键"。
    """

    by_data = b"repeat-optin" * 8
    path_file = _make_file(tmp_path, "repeat.bin", by_data)
    client = make_client(fake_server)
    session = client.create_upload(len(by_data), _sha256(by_data))
    str_record_key = _save_record(client, path_file, by_data, session.str_upload_id, "old-key")
    _expire_upload(fake_server, session.str_upload_id)

    fake_server.state.add_failure("PUT", r"/parts/", 503, n_times=100)
    with pytest.raises(SpUnavailableError):
        client.resume_upload(opt_upload_id=session.str_upload_id, opt_path=path_file,
                             b_restart_on_expired=True)
    v_keys_after_first = _create_keys(fake_server)
    js_record = client.m_store.load(str_record_key)
    assert js_record is not None and js_record["upload_id"] != session.str_upload_id

    fake_server.state.v_failures.clear()
    blob_again = client.resume_upload(opt_upload_id=js_record["upload_id"], opt_path=path_file,
                                      b_restart_on_expired=True)
    assert blob_again.str_sha256 == _sha256(by_data)
    assert _create_keys(fake_server) == v_keys_after_first  # 复用重建键，没有第二个新键


def test_concurrent_optin_restarts_never_duplicate_or_reuse_keys(fake_server, make_client, tmp_path):
    """并发重建：每个新键各不相同，也不复用旧键；收尾记录指向可续传的活会话。"""

    by_data = b"concurrent-optin" * 8
    path_file = _make_file(tmp_path, "concurrent.bin", by_data)
    client = make_client(fake_server)
    session = client.create_upload(len(by_data), _sha256(by_data))
    str_record_key = _save_record(client, path_file, by_data, session.str_upload_id, "old-key")
    _expire_upload(fake_server, session.str_upload_id)
    n_keys_before = len(_create_keys(fake_server))

    with ThreadPoolExecutor(max_workers=3) as ex:
        v_blobs = [fut.result() for fut in [
            ex.submit(client.resume_upload, session.str_upload_id, path_file,
                      b_restart_on_expired=True) for _ in range(3)]]
    assert [blob.str_sha256 for blob in v_blobs] == [_sha256(by_data)] * 3
    v_new_keys = _create_keys(fake_server)[n_keys_before:]
    assert "old-key" not in v_new_keys
    assert len(v_new_keys) == len(set(v_new_keys))  # 不产生重复新键
    # 收尾记录（若仍存在）必须指向一个仍然可续传的活会话。
    js_record = client.m_store.load(str_record_key)
    if js_record is not None:
        assert js_record["upload_id"] != session.str_upload_id
        assert client.get_upload(js_record["upload_id"]).str_state in ("OPEN", "COMPLETE")
