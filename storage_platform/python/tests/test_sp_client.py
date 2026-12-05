"""sp_client 自动化测试（设计文档 §8.2、验收矩阵 T03/T05/T15 的客户端部分）。

覆盖：分片上传与断点续传、幂等键重放与冲突、重试分类（429/503 重试，
401/409/422 不重试）、源文件变化检测、下载 200/206 续传与校验失败清理、
目录逃逸保护、整包下载部分失败不写完成标记、拒绝跟随重定向；另有两条本地数据
安全回归：大小写探测只碰自己创建的文件、覆盖策略贯穿到下载结束后的最终安装。
"""

from __future__ import annotations

import hashlib
import os
import threading
import uuid

import pytest

from sp_client.client import StorageClient
from sp_client import state as state_module
from sp_client.errors import (
    SpAssemblyInProgressError,
    SpAuthError,
    SpChecksumMismatchError,
    SpConflictError,
    SpDestinationExistsError,
    SpGoneError,
    SpLocalChecksumError,
    SpLocalFileChangedError,
    SpLocalPathError,
    SpPackageDownloadError,
    SpRedirectError,
)
from sp_client.manifest import build_manifest
from sp_client.paths import is_case_insensitive_dir


def _random_bytes(n_size: int) -> bytes:
    by_out = b""
    while len(by_out) < n_size:
        by_out += uuid.uuid4().bytes
    return by_out[:n_size]


def _make_file(tmp_path, str_name: str, by_data: bytes):
    path_file = tmp_path / str_name
    path_file.write_bytes(by_data)
    return path_file


def _sha256(by_data: bytes) -> str:
    return hashlib.sha256(by_data).hexdigest()


# ---------------------------------------------------------------------------
# 上传
# ---------------------------------------------------------------------------


def test_upload_download_roundtrip_multi_part(fake_server, make_client, tmp_path):
    by_data = _random_bytes(1000)  # part_size=64 → 16 个分片
    path_file = _make_file(tmp_path, "session.mcap", by_data)
    client = make_client(fake_server)

    blob = client.upload_file(path_file)
    assert blob.n_size == len(by_data)
    assert blob.str_sha256 == _sha256(by_data)

    path_dest = tmp_path / "out" / "session.mcap"
    res = client.download_blob(blob.str_blob_id, path_dest)
    assert path_dest.read_bytes() == by_data
    assert res.n_bytes_from_server == len(by_data)


def test_upload_empty_file(fake_server, make_client, tmp_path):
    path_file = _make_file(tmp_path, "empty.bin", b"")
    client = make_client(fake_server)
    blob = client.upload_file(path_file)
    assert blob.n_size == 0

    path_dest = tmp_path / "out" / "empty.bin"
    client.download_blob(blob.str_blob_id, path_dest)
    assert path_dest.read_bytes() == b""


def test_upload_idempotency_key_replay(fake_server, make_client, tmp_path):
    client = make_client(fake_server)
    by_data = _random_bytes(100)
    path_file = _make_file(tmp_path, "a.bin", by_data)

    str_key = "unit-test-key"
    blob_first = client.upload_file(path_file, opt_idempotency_key=str_key)
    blob_second = client.upload_file(path_file, opt_idempotency_key=str_key)
    assert blob_first.str_blob_id == blob_second.str_blob_id

    v_requests = fake_server.state.find_requests("POST", r"^/v1/uploads$")
    assert len(v_requests) >= 2  # 第二次上传重放了同一 key


def test_create_upload_retries_on_503(fake_server, make_client, tmp_path):
    fake_server.state.add_failure("POST", r"^/v1/uploads$", 503, n_times=2, opt_retry_after="0")
    client = make_client(fake_server)
    session = client.create_upload(10, _sha256(b"0123456789"))
    assert session.n_size == 10
    assert len(fake_server.state.find_requests("POST", r"^/v1/uploads$")) == 3


def test_no_retry_on_401(fake_server, make_client, tmp_path):
    fake_server.state.add_failure("POST", r"^/v1/uploads$", 401, n_times=10)
    client = make_client(fake_server)
    with pytest.raises(SpAuthError):
        client.create_upload(10, _sha256(b"0123456789"))
    assert len(fake_server.state.find_requests("POST", r"^/v1/uploads$")) == 1


def test_part_checksum_mismatch_not_retried(fake_server, make_client, tmp_path):
    client = make_client(fake_server)
    session = client.create_upload(64, _sha256(b"a" * 64))
    fake_server.state.add_failure(
        "PUT", rf"^/v1/uploads/{session.str_upload_id}/parts/", 422, n_times=10)
    with pytest.raises(SpChecksumMismatchError):
        client.put_part(session.str_upload_id, 0, b"a" * 64, _sha256(b"a" * 64))
    assert len(fake_server.state.find_requests(
        "PUT", rf"/{session.str_upload_id}/parts/")) == 1


def test_same_part_different_content_conflict(fake_server, make_client):
    client = make_client(fake_server)
    session = client.create_upload(128, _sha256(b"x" * 128))
    client.put_part(session.str_upload_id, 0, b"x" * 64, _sha256(b"x" * 64))
    with pytest.raises(SpConflictError):
        client.put_part(session.str_upload_id, 0, b"y" * 64, _sha256(b"y" * 64))


def test_assembly_in_progress_is_retried_with_deadline(fake_server, make_client):
    """409 assembly_in_progress 是唯一允许自动重试的 409：退避后应成功，且带上截止时间。"""

    client = make_client(fake_server)
    session = client.create_upload(64, _sha256(b"a" * 64))
    client.put_part(session.str_upload_id, 0, b"a" * 64, _sha256(b"a" * 64))
    fake_server.state.add_failure(
        "POST", r"/complete$", 409, n_times=2, opt_code="assembly_in_progress")
    blob = client.complete_upload(session.str_upload_id)
    assert blob.n_size == 64
    # 两次 409 各自退避后重试，第三次成功：证明它被允许自动重试。
    assert len(fake_server.state.find_requests("POST", r"/complete$")) == 3


def test_other_conflict_is_not_retried(fake_server, make_client):
    """其它 409（invalid_state 等）仍是业务冲突：不重试，且不套用装配的重试语义。"""

    client = make_client(fake_server)
    session = client.create_upload(64, _sha256(b"b" * 64))
    client.put_part(session.str_upload_id, 0, b"b" * 64, _sha256(b"b" * 64))
    fake_server.state.add_failure("POST", r"/complete$", 409, n_times=5, opt_code="invalid_state")
    with pytest.raises(SpConflictError) as exc_info:
        client.complete_upload(session.str_upload_id)
    assert not isinstance(exc_info.value, SpAssemblyInProgressError)
    assert exc_info.value.b_retryable is False
    assert len(fake_server.state.find_requests("POST", r"/complete$")) == 1


def test_assembly_retry_deadline_is_bounded():
    """有截止时间的重试：累计耗时到 30 秒即停，不会按 max_retries 无限重试。"""

    from sp_client.errors import k_assembly_retry_deadline_seconds
    from sp_client.retry import RetryPolicy

    d_clock = {"t": 0.0}

    def _sleep(d_delay: float) -> None:
        d_clock["t"] += d_delay

    policy = RetryPolicy(
        n_max_retries=200, d_base_delay=1.0, d_max_delay=1.0, d_jitter_ratio=0.0,
        fn_sleep=_sleep, fn_now=lambda: d_clock["t"])
    n_calls = {"n": 0}

    def _op():
        n_calls["n"] += 1
        raise SpAssemblyInProgressError(
            "busy", opt_code="assembly_in_progress", opt_status=409)

    with pytest.raises(SpAssemblyInProgressError):
        policy.run(_op)
    assert d_clock["t"] >= k_assembly_retry_deadline_seconds
    # 远少于 max_retries：截止时间先生效（1 秒退避下约 30 次）。
    assert n_calls["n"] < 50
    assert n_calls["n"] > 1


def test_plain_unavailable_retry_uses_all_attempts():
    """没有截止时间的可重试错误（503）仍按 max_retries 走完，不受装配截止时间影响。"""

    from sp_client.errors import SpUnavailableError
    from sp_client.retry import RetryPolicy

    d_clock = {"t": 0.0}
    policy = RetryPolicy(
        n_max_retries=3, d_base_delay=1.0, d_max_delay=1.0, d_jitter_ratio=0.0,
        fn_sleep=lambda d: d_clock.__setitem__("t", d_clock["t"] + d),
        fn_now=lambda: d_clock["t"])
    n_calls = {"n": 0}

    def _op():
        n_calls["n"] += 1
        raise SpUnavailableError("busy", opt_status=503)

    with pytest.raises(SpUnavailableError):
        policy.run(_op)
    assert n_calls["n"] == 4  # 1 次 + 3 次重试


def test_resume_upload_only_missing_parts(fake_server, make_client, tmp_path):
    by_data = _random_bytes(200)  # 4 个分片：64+64+64+8
    path_file = _make_file(tmp_path, "resume.bin", by_data)
    client = make_client(fake_server)

    session = client.create_upload(len(by_data), _sha256(by_data))
    client.put_part(session.str_upload_id, 0, by_data[0:64], _sha256(by_data[0:64]))
    client.put_part(session.str_upload_id, 1, by_data[64:128], _sha256(by_data[64:128]))

    blob = client.resume_upload(opt_upload_id=session.str_upload_id, opt_path=path_file)
    assert blob.str_sha256 == _sha256(by_data)
    v_puts = fake_server.state.find_requests(
        "PUT", rf"/{session.str_upload_id}/parts/")
    assert len(v_puts) == 4  # 手动 2 片 + 客户端只补 2、3 两片


def test_source_file_changed_during_upload(fake_server, make_client, tmp_path):
    by_data = _random_bytes(500)
    path_file = _make_file(tmp_path, "moving.bin", by_data)
    client = make_client(fake_server)

    def _touch(str_upload_id, n_number):
        st = path_file.stat()
        os.utime(path_file, ns=(st.st_atime_ns, st.st_mtime_ns + 1_000_000))

    fake_server.state.fn_on_part = _touch
    with pytest.raises(SpLocalFileChangedError):
        client.upload_file(path_file)


def test_expired_session_resume_and_restart(fake_server, make_client, tmp_path):
    by_data = _random_bytes(100)
    path_file = _make_file(tmp_path, "expired.bin", by_data)
    client = make_client(fake_server)
    session = client.create_upload(len(by_data), _sha256(by_data))
    fake_server.state.uploads[session.str_upload_id]["state"] = "EXPIRED"

    with pytest.raises(SpGoneError):
        client.resume_upload(opt_upload_id=session.str_upload_id, opt_path=path_file)

    blob = client.resume_upload(
        opt_upload_id=session.str_upload_id, opt_path=path_file, b_restart_on_expired=True)
    assert blob.str_sha256 == _sha256(by_data)


# ---------------------------------------------------------------------------
# 下载
# ---------------------------------------------------------------------------


def _prepare_blob(client: StorageClient, by_data: bytes) -> str:
    session = client.create_upload(len(by_data), _sha256(by_data))
    if by_data:
        n_size = 64
        for n_offset in range(0, len(by_data), n_size):
            n_number = n_offset // n_size
            client.put_part(session.str_upload_id, n_number,
                            by_data[n_offset:n_offset + n_size],
                            _sha256(by_data[n_offset:n_offset + n_size]))
    blob = client.complete_upload(session.str_upload_id)
    return blob.str_blob_id


def test_download_resume_with_206(fake_server, make_client, tmp_path):
    by_data = _random_bytes(300)
    client = make_client(fake_server)
    str_blob_id = _prepare_blob(client, by_data)

    path_dest = tmp_path / "dl" / "blob.bin"
    path_dest.parent.mkdir(parents=True)
    path_partial, _ = state_module.partial_paths(path_dest)
    state_module.ensure_state_dir(path_partial.parent)
    n_have = 100
    path_partial.write_bytes(by_data[:n_have])
    head = client.head_blob(str_blob_id)
    state_module.save_partial_state(path_dest, {
        "blob_id": str_blob_id,
        "etag": head.opt_etag,
        "sha256": head.str_sha256,
        "size": len(by_data),
        "endpoint": client.endpoint,
        "updated_at": "2026-01-01T00:00:00Z",
    })

    res = client.download_blob(str_blob_id, path_dest)
    assert res.b_resumed is True
    assert res.n_bytes_from_server == len(by_data) - n_have
    assert path_dest.read_bytes() == by_data


def test_download_stale_partial_resets_on_200(fake_server, make_client, tmp_path):
    by_data = _random_bytes(150)
    client = make_client(fake_server)
    str_blob_id = _prepare_blob(client, by_data)

    path_dest = tmp_path / "dl" / "stale.bin"
    path_dest.parent.mkdir(parents=True)
    path_partial, _ = state_module.partial_paths(path_dest)
    state_module.ensure_state_dir(path_partial.parent)
    path_partial.write_bytes(b"garbage-from-another-life" * 4)
    state_module.save_partial_state(path_dest, {
        "blob_id": str_blob_id,
        "etag": '"stale-etag"',
        "sha256": "0" * 64,
        "size": len(by_data),
        "endpoint": client.endpoint,
        "updated_at": "2026-01-01T00:00:00Z",
    })

    client.download_blob(str_blob_id, path_dest)
    assert path_dest.read_bytes() == by_data  # 200 重置临时文件，绝不追加旧内容


def test_download_corrupt_partial_fails_and_discards(fake_server, make_client, tmp_path):
    by_data = _random_bytes(300)
    client = make_client(fake_server)
    str_blob_id = _prepare_blob(client, by_data)

    path_dest = tmp_path / "dl" / "corrupt.bin"
    path_dest.parent.mkdir(parents=True)
    path_partial, _ = state_module.partial_paths(path_dest)
    state_module.ensure_state_dir(path_partial.parent)
    path_partial.write_bytes(b"\x00" * 100)  # 前缀损坏但断点状态看似有效
    head = client.head_blob(str_blob_id)
    state_module.save_partial_state(path_dest, {
        "blob_id": str_blob_id,
        "etag": head.opt_etag,
        "sha256": head.str_sha256,
        "size": len(by_data),
        "endpoint": client.endpoint,
        "updated_at": "2026-01-01T00:00:00Z",
    })

    with pytest.raises(SpLocalChecksumError):
        client.download_blob(str_blob_id, path_dest)
    assert not path_partial.exists()  # 坏数据不能留作下一次的断点


def test_download_destination_conflict_and_overwrite(fake_server, make_client, tmp_path):
    by_data = _random_bytes(120)
    client = make_client(fake_server)
    str_blob_id = _prepare_blob(client, by_data)

    path_dest = tmp_path / "conflict.bin"
    path_dest.write_bytes(b"different-content" * 8)
    with pytest.raises(SpDestinationExistsError):
        client.download_blob(str_blob_id, path_dest)

    client.download_blob(str_blob_id, path_dest, b_overwrite=True)
    assert path_dest.read_bytes() == by_data


def test_download_rejects_symlink_destination(fake_server, make_client, tmp_path):
    by_data = _random_bytes(50)
    client = make_client(fake_server)
    str_blob_id = _prepare_blob(client, by_data)

    path_outside = tmp_path / "outside.bin"
    path_outside.write_bytes(b"secret")
    path_link = tmp_path / "link.bin"
    path_link.symlink_to(path_outside)
    with pytest.raises(SpLocalPathError):
        client.download_blob(str_blob_id, path_link)


# ---------------------------------------------------------------------------
# 数据包与版本
# ---------------------------------------------------------------------------


def _publish_package(client: StorageClient, tmp_path, str_name_a: bytes, str_name_b: bytes):
    blob_a = client.upload_file(_make_file(tmp_path, "raw.mcap", str_name_a))
    blob_b = client.upload_file(_make_file(tmp_path, "labels.jsonl", str_name_b))
    pkg = client.create_package()
    ver = client.create_version(pkg.str_package_id, 0, opt_note="测试包")
    js_manifest = build_manifest(
        [{"path": "raw/session.mcap", "role": "raw", "blob_id": blob_a.str_blob_id},
         {"path": "annotations/labels.jsonl", "role": "annotation", "blob_id": blob_b.str_blob_id}],
        opt_device="robot-01", opt_task="task-1",
        opt_captured_at="2026-09-24T03:00:00Z", opt_tags={"scene": "warehouse"})
    res_manifest = client.set_manifest(pkg.str_package_id, ver.n_version, js_manifest)
    res_publish = client.publish_version(
        pkg.str_package_id, ver.n_version, res_manifest.str_manifest_digest)
    assert res_publish.str_state == "PUBLISHED"
    return pkg, ver, blob_a, blob_b


def test_publish_and_get_version(fake_server, make_client, tmp_path):
    client = make_client(fake_server)
    by_a, by_b = _random_bytes(70), _random_bytes(30)
    pkg, ver, blob_a, blob_b = _publish_package(client, tmp_path, by_a, by_b)

    info = client.get_version(pkg.str_package_id, ver.n_version)
    assert info.str_state == "PUBLISHED"
    map_entries = {js["path"]: js for js in info.opt_manifest["entries"]}
    assert map_entries["raw/session.mcap"]["sha256"] == blob_a.str_sha256
    assert map_entries["raw/session.mcap"]["size"] == len(by_a)


def test_list_packages_filters_and_pagination(fake_server, make_client, tmp_path):
    client = make_client(fake_server)
    pkg_a, ver_a, _, _ = _publish_package(client, tmp_path, b"a" * 10, b"b" * 10)
    _publish_package(client, tmp_path, b"c" * 10, b"d" * 10)

    page = client.list_packages(str_device="robot-01", map_tags={"scene": "warehouse"})
    assert len(page.v_items) == 2
    page_one = client.list_packages(n_limit=1)
    assert page_one.opt_next_cursor is not None
    page_next = client.list_packages(n_limit=1, opt_cursor=page_one.opt_next_cursor)
    v_seen = {item.str_package_id for item in page_one.v_items + page_next.v_items}
    assert pkg_a.str_package_id in v_seen and len(v_seen) == 2


def test_package_download_full_and_partial_failure(fake_server, make_client, tmp_path):
    client = make_client(fake_server)
    by_a, by_b = _random_bytes(200), _random_bytes(90)
    pkg, ver, _, _ = _publish_package(client, tmp_path, by_a, by_b)

    path_out = tmp_path / "package"
    client.download_package(pkg.str_package_id, ver.n_version, path_out)
    assert (path_out / "raw" / "session.mcap").read_bytes() == by_a
    assert (path_out / "annotations" / "labels.jsonl").read_bytes() == by_b
    assert (path_out / ".sp_client" / "manifest.json").exists()
    assert (path_out / ".sp_client" / "complete.json").exists()

    # 部分失败：第二个 Blob 持续 404 → 整包失败，不写完成标记。
    pkg2, ver2, _, blob_b2 = _publish_package(
        client, tmp_path, _random_bytes(80), _random_bytes(40))
    fake_server.state.add_failure(
        "GET", rf"/v1/blobs/{blob_b2.str_blob_id}$", 404, n_times=10)
    path_out2 = tmp_path / "package2"
    with pytest.raises(SpPackageDownloadError):
        client.download_package(pkg2.str_package_id, ver2.n_version, path_out2)
    assert (path_out2 / "raw" / "session.mcap").exists()  # 成功条目保留
    assert not (path_out2 / ".sp_client" / "complete.json").exists()


def test_package_overwrite_failure_invalidates_prior_complete_marker(fake_server, make_client,
                                                                     tmp_path):
    """覆盖下载 A→B 失败时不得保留 A 的整包完成标记。

    缺陷形态：先完整下载 A，再向同一目录覆盖下载 B 且 B 的第二个文件 404。旧实现先
    改写 B 的已成功文件、失败后仍留着 complete.json（声明 A 完整）——目录内容属于 B、
    标注属于 A，却被下游当成 A。修复要求：在目录级锁下、第一条目标文件被改写前撤销
    旧标记；部分失败既不声明 A 也不声明 B 完整。
    """

    client = make_client(fake_server)
    by_a_raw, by_a_labels = _random_bytes(120), _random_bytes(40)
    pkg_a, ver_a, _, _ = _publish_package(client, tmp_path, by_a_raw, by_a_labels)
    path_out = tmp_path / "package"
    client.download_package(pkg_a.str_package_id, ver_a.n_version, path_out)
    path_marker = path_out / ".sp_client" / "complete.json"
    assert path_marker.is_file()

    # B 使用同一路径、不同内容；第二个 Blob 持续 404，制造“部分 A/部分 B”目录。
    by_b_raw, by_b_labels = _random_bytes(120), _random_bytes(40)
    pkg_b, ver_b, _, blob_b_labels = _publish_package(
        client, tmp_path, by_b_raw, by_b_labels)
    fake_server.state.add_failure(
        "GET", rf"/v1/blobs/{blob_b_labels.str_blob_id}$", 404, n_times=10)

    with pytest.raises(SpPackageDownloadError):
        client.download_package(pkg_b.str_package_id, ver_b.n_version, path_out,
                                b_overwrite=True)

    # 旧 A 的完成标记必须在 B 的第一个文件改写前就消失；失败后也不得出现新标记。
    assert not path_marker.exists(), "覆盖下载失败后仍保留旧的整包完成标记"
    # 至少一个目标文件已被 B 改写，证明撤销发生在“第一条落盘”之前而非事后补救。
    assert (path_out / "raw" / "session.mcap").read_bytes() == by_b_raw


def test_package_overwrite_refuses_when_old_marker_cannot_be_invalidated(
        fake_server, make_client, tmp_path, monkeypatch):
    """撤销旧完成标记失败时必须中止，不能继续改写目标文件。

    旧实现用尽力而为的 remove_file：unlink 失败被吞掉，随后仍覆盖文件，最终留下
    “旧 A 标记 + 部分 B 内容”。这里强制 unlink complete.json 抛 EACCES，断言目录里
    仍是完整 A，且没有任何 B 字节被写入。
    """

    client = make_client(fake_server)
    by_a_raw, by_a_labels = _random_bytes(120), _random_bytes(40)
    pkg_a, ver_a, _, _ = _publish_package(client, tmp_path, by_a_raw, by_a_labels)
    path_out = tmp_path / "package"
    client.download_package(pkg_a.str_package_id, ver_a.n_version, path_out)
    path_marker = path_out / ".sp_client" / "complete.json"
    by_marker_before = path_marker.read_bytes()

    by_b_raw, by_b_labels = _random_bytes(120), _random_bytes(40)
    pkg_b, ver_b, _, _ = _publish_package(client, tmp_path, by_b_raw, by_b_labels)

    real_unlink = state_module.os.unlink

    def _fail_marker_unlink(path, *v_args, **js_kwargs):
        if str(path) == path_marker.name:
            raise PermissionError(13, "forced unlink failure", str(path))
        return real_unlink(path, *v_args, **js_kwargs)

    monkeypatch.setattr(state_module.os, "unlink", _fail_marker_unlink)

    with pytest.raises(SpLocalPathError):
        client.download_package(pkg_b.str_package_id, ver_b.n_version, path_out,
                                b_overwrite=True)

    # 旧标记与旧字节都原样保留；B 的任何文件都没有落盘。
    assert path_marker.read_bytes() == by_marker_before
    assert (path_out / "raw" / "session.mcap").read_bytes() == by_a_raw
    assert (path_out / "annotations" / "labels.jsonl").read_bytes() == by_a_labels


def test_download_rejects_redirect(fake_server, make_client, tmp_path):
    by_data = _random_bytes(60)
    client = make_client(fake_server)
    str_blob_id = _prepare_blob(client, by_data)
    fake_server.state.str_redirect_location = "http://127.0.0.1:1/elsewhere"

    with pytest.raises(SpRedirectError):
        client.download_blob(str_blob_id, tmp_path / "redirect.bin")


def test_concurrent_upload_files(fake_server, make_client, tmp_path):
    client = make_client(fake_server)
    v_paths = [_make_file(tmp_path, f"f{n}.bin", _random_bytes(200)) for n in range(4)]
    v_blobs = client.upload_files(v_paths)
    assert all(blob.str_sha256 == _sha256(path.read_bytes())
               for blob, path in zip(v_blobs, v_paths))


def test_download_partial_symlink_rejected(fake_server, make_client, tmp_path):
    """.partial 路径被预置为指向目录外的符号链接时必须拒绝，不得覆盖外部文件（P1-5）。"""
    by_data = _random_bytes(100)
    client = make_client(fake_server)
    str_blob_id = _prepare_blob(client, by_data)

    path_outside = tmp_path / "outside.txt"
    path_outside.write_bytes(b"precious")
    path_dest = tmp_path / "out" / "data"
    path_dest.parent.mkdir(parents=True)
    path_partial, _ = state_module.partial_paths(path_dest)
    state_module.ensure_state_dir(path_partial.parent)
    path_partial.symlink_to(path_outside)

    with pytest.raises(SpLocalPathError):
        client.download_blob(str_blob_id, path_dest)
    assert path_outside.read_bytes() == b"precious"  # 目录外文件未被触碰


def test_partial_names_do_not_collide_with_package_files(fake_server, make_client, tmp_path):
    """清单同时包含 a 与 a.partial：下载 a 不得截断已下载的 a.partial（P1-6）。"""
    by_a, by_a_partial = _random_bytes(80), _random_bytes(50)
    client = make_client(fake_server)
    blob_a = client.upload_file(_make_file(tmp_path, "a.bin", by_a))
    blob_ap = client.upload_file(_make_file(tmp_path, "ap.bin", by_a_partial))

    pkg = client.create_package()
    ver = client.create_version(pkg.str_package_id, 0)
    js_manifest = build_manifest(
        [{"path": "a.partial", "role": "auxiliary", "blob_id": blob_ap.str_blob_id},
         {"path": "a", "role": "raw", "blob_id": blob_a.str_blob_id}])
    res_manifest = client.set_manifest(pkg.str_package_id, ver.n_version, js_manifest)
    client.publish_version(pkg.str_package_id, ver.n_version, res_manifest.str_manifest_digest)

    path_out = tmp_path / "pkg"
    client.download_package(pkg.str_package_id, ver.n_version, path_out)
    assert (path_out / "a.partial").read_bytes() == by_a_partial
    assert (path_out / "a").read_bytes() == by_a


# ---------------------------------------------------------------------------
# 大小写探测：只允许碰本次创建的探测文件
# ---------------------------------------------------------------------------


def test_case_probe_keeps_existing_same_name_file(tmp_path):
    """目标目录里已有同名普通文件：探测不得截断、删除或改动它。

    探测发生在下载路径校验阶段，用户在自己的输出目录里放一个同名文件是合法的；
    探测把它清零再删掉就是下载还没开始就破坏数据。
    """

    path_user = tmp_path / ".sp_client_case_probe"
    path_user.write_bytes(b"user-owned-bytes")

    b_result = is_case_insensitive_dir(tmp_path)

    assert isinstance(b_result, bool)
    assert path_user.is_file()
    assert path_user.read_bytes() == b"user-owned-bytes"


def test_case_probe_does_not_follow_preset_symlink(tmp_path):
    """探测名被预置成指向目录外文件的符号链接：不得沿链接截断，也不得删掉链接。"""

    path_outside = tmp_path / "victim.txt"
    path_outside.write_bytes(b"precious")
    path_link = tmp_path / ".sp_client_case_probe"
    path_link.symlink_to(path_outside)

    is_case_insensitive_dir(tmp_path)

    assert path_outside.read_bytes() == b"precious"  # 目录外文件未被写穿
    assert path_link.is_symlink()  # 链接本身也不能被当作探测残留删掉


def test_case_probe_concurrent_and_repeated_leaves_no_residue(tmp_path):
    """并发与重复探测各自随机命名、独占创建：互不截断，也不留残留。"""

    path_user = tmp_path / ".sp_client_case_probe"
    path_user.write_bytes(b"keep-me")
    v_results: list[bool] = []
    v_errors: list[str] = []
    n_lock = threading.Lock()

    def _probe() -> None:
        try:
            b_value = is_case_insensitive_dir(tmp_path)
        except BaseException as exc:  # noqa: BLE001 - 并发下任何异常都要被断言看到
            with n_lock:
                v_errors.append(repr(exc))
            return
        with n_lock:
            v_results.append(b_value)

    v_threads = [threading.Thread(target=_probe) for _ in range(8)]
    for t_thread in v_threads:
        t_thread.start()
    for t_thread in v_threads:
        t_thread.join()
    for _ in range(3):
        _probe()

    assert not v_errors
    assert len(set(v_results)) == 1  # 同一目录上的并发探测结论一致
    assert path_user.read_bytes() == b"keep-me"
    assert sorted(path.name for path in tmp_path.iterdir()) == [".sp_client_case_probe"]


def test_package_download_keeps_case_probe_like_user_file(fake_server, make_client, tmp_path):
    """整包下载的路径校验会做大小写探测：目标目录里的同名用户文件必须原样保留。

    重复下载同一版本时探测会再跑一遍，因此"留一份"与"下两次"都要断言。
    """

    client = make_client(fake_server)
    pkg, ver, _, _ = _publish_package(client, tmp_path, _random_bytes(64), _random_bytes(32))

    path_out = tmp_path / "pkg-probe"
    path_out.mkdir()
    path_user = path_out / ".sp_client_case_probe"
    path_user.write_bytes(b"do-not-touch")

    client.download_package(pkg.str_package_id, ver.n_version, path_out)
    client.download_package(pkg.str_package_id, ver.n_version, path_out)

    assert path_user.read_bytes() == b"do-not-touch"


# ---------------------------------------------------------------------------
# 覆盖策略贯穿到最终安装：下载期间出现的目标不被替换
# ---------------------------------------------------------------------------


def _create_target_on_progress(path_dest, by_bytes):
    """下载进度回调里创建目标：模拟用户在下载期间保存了同名文件。"""

    js_state = {"b_created": False}

    def _on_progress(_n_done: int, _n_total: int) -> None:
        if js_state["b_created"]:
            return
        js_state["b_created"] = True
        path_dest.parent.mkdir(parents=True, exist_ok=True)
        path_dest.write_bytes(by_bytes)

    return _on_progress


def test_download_does_not_replace_target_created_during_download(fake_server, make_client,
                                                                  tmp_path):
    """下载开始后用户新建的同名目标：不允许覆盖时必须报冲突且内容原样保留。"""

    by_data = _random_bytes(300)
    client = make_client(fake_server)
    str_blob_id = _prepare_blob(client, by_data)
    path_dest = tmp_path / "dl" / "raced.bin"
    by_local = b"local-file-created-mid-download"

    with pytest.raises(SpDestinationExistsError):
        client.download_blob(str_blob_id, path_dest,
                             fn_progress=_create_target_on_progress(path_dest, by_local))

    assert path_dest.read_bytes() == by_local


def test_download_race_with_identical_content_is_idempotent(fake_server, make_client, tmp_path):
    """期间出现的目标若正是同一份内容（并发重复下载）：按已存在收尾，不报假冲突。"""

    by_data = _random_bytes(200)
    client = make_client(fake_server)
    str_blob_id = _prepare_blob(client, by_data)
    path_dest = tmp_path / "dl" / "same.bin"

    res = client.download_blob(str_blob_id, path_dest,
                               fn_progress=_create_target_on_progress(path_dest, by_data))

    assert res.b_already_present is True
    assert path_dest.read_bytes() == by_data
    path_partial, _ = state_module.partial_paths(path_dest)
    assert not path_partial.exists()  # 内容已就位，本次断点不再保留


def test_download_race_with_symlink_target_rejected(fake_server, make_client, tmp_path):
    """期间出现的目标是符号链接：拒绝安装，链接指向的目录外文件不被写穿。"""

    by_data = _random_bytes(120)
    client = make_client(fake_server)
    str_blob_id = _prepare_blob(client, by_data)
    path_outside = tmp_path / "victim-outside.bin"
    path_outside.write_bytes(b"precious")
    path_dest = tmp_path / "dl" / "raced-link.bin"
    js_state = {"b_created": False}

    def _on_progress(_n_done: int, _n_total: int) -> None:
        if js_state["b_created"]:
            return
        js_state["b_created"] = True
        path_dest.parent.mkdir(parents=True, exist_ok=True)
        path_dest.symlink_to(path_outside)

    with pytest.raises(SpLocalPathError):
        client.download_blob(str_blob_id, path_dest, fn_progress=_on_progress)

    assert path_outside.read_bytes() == b"precious"


def test_download_overwrite_intent_still_replaces_target_created_during_download(
        fake_server, make_client, tmp_path):
    """显式 b_overwrite=True 时覆盖策略不变：下载期间出现的目标按用户意愿被替换。"""

    by_data = _random_bytes(150)
    client = make_client(fake_server)
    str_blob_id = _prepare_blob(client, by_data)
    path_dest = tmp_path / "dl" / "replace-me.bin"

    client.download_blob(str_blob_id, path_dest, b_overwrite=True,
                         fn_progress=_create_target_on_progress(path_dest, b"stale"))

    assert path_dest.read_bytes() == by_data
