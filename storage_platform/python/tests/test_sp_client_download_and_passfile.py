"""下载流行为与密码文件安全（批次 5 §7.2 / §7.4，验收矩阵 B5-6.7-02 / B5-6.7-08）。

覆盖：下载流中途断连/超时是 SpTransportError 且保留合法前缀供续传、响应被关闭；
本地校验失败不能伪装成网络错误；真实 206 续传只补缺失尾部；E2E 工具的密码文件
独占创建 0600（umask=000 也不留宽权限窗口），已有文件拒绝覆盖。
"""

from __future__ import annotations

import os
import stat
import sys
import threading
from pathlib import Path

import pytest
import requests

from sp_client import state as state_module
from sp_client.client import StorageClient
from sp_client.errors import (SpDestinationExistsError, SpLocalChecksumError,
                              SpTransportError)
from sp_client.hashing import hash_bytes
from sp_client.models import BlobRef


# ---------------------------------------------------------------------------
# B5-6.7-02 下载流
# ---------------------------------------------------------------------------


class _StreamResponse:
    """模拟 iter_content：先给头部，再抛指定请求异常；记录 close 调用。"""

    def __init__(self, by_head: bytes, exc: Exception, n_status: int = 200,
                 map_headers: dict | None = None) -> None:
        self.status_code = n_status
        self.headers = {"Content-Length": "999999", "ETag": '"etag"'}
        if map_headers:
            self.headers.update(map_headers)
        self._by_head = by_head
        self._exc = exc
        self.b_closed = False

    def iter_content(self, chunk_size: int = 0):
        yield self._by_head
        raise self._exc

    def close(self) -> None:
        self.b_closed = True

    def __enter__(self):
        return self

    def __exit__(self, *v_args) -> bool:
        self.close()
        return False


@pytest.mark.parametrize(
    "exc",
    [
        requests.exceptions.ChunkedEncodingError("chunked"),
        requests.exceptions.ConnectionError("reset"),
        requests.exceptions.ReadTimeout("timeout"),
    ],
)
def test_download_stream_midway_error_is_transport_error(fake_server, make_client, tmp_path, exc):
    client = make_client(fake_server)
    str_blob_id = "a" * 32
    client.head_blob = lambda _id: BlobRef(  # type: ignore[assignment]
        str_blob_id=str_blob_id, n_size=200, str_sha256=str_blob_id, opt_etag='"etag"')
    res_fake = _StreamResponse(b"partial-prefix", exc)
    client.m_transport.request = lambda *a, **k: res_fake  # type: ignore[assignment]

    path_dest = tmp_path / "out" / "broken.bin"
    with pytest.raises(SpTransportError) as exc_info:
        client.download_blob(str_blob_id, path_dest)
    assert exc_info.value.b_retryable is True
    assert exc_info.value.opt_cause is exc
    # 合法前缀保留供续传。
    path_partial, _ = state_module.partial_paths(path_dest)
    assert path_partial.read_bytes() == b"partial-prefix"
    # 响应在 context 退出时被关闭。
    assert res_fake.b_closed is True


def test_download_local_checksum_failure_not_transport_error(fake_server, make_client, tmp_path):
    """内容长度/摘要不符是本地校验错误，不得伪装成可重试的网络错误。"""

    client = make_client(fake_server)
    by_data = b"content-for-checksum" * 4
    str_blob_id = hash_bytes(by_data)
    client.head_blob = lambda _id: BlobRef(  # type: ignore[assignment]
        str_blob_id=str_blob_id, n_size=len(by_data), str_sha256=str_blob_id, opt_etag='"etag"')
    # 服务端只给一小段（长度与声明不符，也不会抛网络异常）。
    res_fake = _StreamResponseTail(b"short")
    client.m_transport.request = lambda *a, **k: res_fake  # type: ignore[assignment]

    path_dest = tmp_path / "out" / "bad.bin"
    with pytest.raises(SpLocalChecksumError):
        client.download_blob(str_blob_id, path_dest)
    # 校验失败丢弃断点，不留坏数据。
    path_partial, _ = state_module.partial_paths(path_dest)
    assert not path_partial.exists()


class _StreamResponseTail:
    """完整返回一小段后正常结束（无异常），用于触发长度校验失败。"""

    def __init__(self, by_data: bytes) -> None:
        self.status_code = 200
        self.headers = {"Content-Length": str(len(by_data)), "ETag": '"etag"'}
        self._by_data = by_data

    def iter_content(self, chunk_size: int = 0):
        yield self._by_data

    def close(self) -> None:
        pass

    def __enter__(self):
        return self

    def __exit__(self, *v_args) -> bool:
        return False


def test_download_real_resume_only_fetches_tail(fake_server, make_client, tmp_path):
    """真实假服务端：206 续传只取缺失尾部，最终内容正确。"""

    client = make_client(fake_server)
    by_data = b"0123456789abcdef" * 40  # 640 字节 → 10 片
    session = client.create_upload(len(by_data), hash_bytes(by_data))
    for n_offset in range(0, len(by_data), 64):
        n_number = n_offset // 64
        client.put_part(session.str_upload_id, n_number, by_data[n_offset:n_offset + 64],
                        hash_bytes(by_data[n_offset:n_offset + 64]))
    blob = client.complete_upload(session.str_upload_id)

    path_dest = tmp_path / "out" / "tail.bin"
    path_partial, _ = state_module.partial_paths(path_dest)
    n_have = 128
    with state_module.open_partial(path_partial, False) as h_out:
        h_out.write(by_data[:n_have])
    head = client.head_blob(blob.str_blob_id)
    state_module.save_partial_state(path_dest, {
        "blob_id": blob.str_blob_id, "etag": head.opt_etag, "sha256": head.str_sha256,
        "size": len(by_data), "endpoint": client.endpoint,
        "updated_at": "2026-01-01T00:00:00Z"})

    res = client.download_blob(blob.str_blob_id, path_dest)
    assert res.b_resumed is True
    assert res.n_bytes_from_server == len(by_data) - n_have
    assert path_dest.read_bytes() == by_data


class _PausingResponse:
    """代理真实响应：交出首块后暂停，直到测试放行（制造跨客户端的写交错窗口）。"""

    def __init__(self, res, ev_entered: threading.Event,
                 ev_release: threading.Event) -> None:
        self.m_res = res
        self.m_ev_entered = ev_entered
        self.m_ev_release = ev_release

    @property
    def status_code(self):
        return self.m_res.status_code

    @property
    def headers(self):
        return self.m_res.headers

    def iter_content(self, chunk_size: int = 0):
        for n_idx, by_chunk in enumerate(self.m_res.iter_content(chunk_size=chunk_size)):
            yield by_chunk
            if n_idx == 0:
                self.m_ev_entered.set()
                assert self.m_ev_release.wait(10.0), "测试未放行暂停的响应"

    def close(self) -> None:
        self.m_res.close()

    def __enter__(self):
        return self

    def __exit__(self, *v_args) -> bool:
        self.close()
        return False


def test_concurrent_downloads_same_dest_install_own_bytes(fake_server, tmp_path):
    """两个独立客户端下载不同 Blob 到同一目标：必须串行，且成功结果的摘要等于落盘字节。

    旧实现共用同一个受管 partial，也不对目标路径加锁：A 写完自己的前缀并暂停时，
    B 截断同一 partial 写入自己的内容，A 恢复后把混合内容当自己的结果安装——A 返回
    成功、声明 A 的 SHA，实际文件却是 B（或混合）的字节。修复后目标路径上的跨进程
    flock 使 B 等到 A 完成；B 随后因"目标已存在且内容不同"以冲突失败，A 的结果与
    落盘内容一致。
    """

    by_a = b"payload--A" * 64
    by_b = b"payload--B" * 64
    str_id_a = "a" * 32
    str_id_b = "b" * 32
    with fake_server.state.mtx:
        fake_server.state.blobs[str_id_a] = by_a
        fake_server.state.blobs[str_id_b] = by_b

    path_dest = tmp_path / "out" / "shared.bin"
    ev_entered = threading.Event()
    ev_release = threading.Event()
    v_result_a: list = []
    v_errors: list = []

    client_a = StorageClient(fake_server.endpoint, "test-token", str_project="p" * 32,
                             path_state_dir=str(tmp_path / "state-a"))
    client_b = StorageClient(fake_server.endpoint, "test-token", str_project="p" * 32,
                             path_state_dir=str(tmp_path / "state-b"))
    try:
        fn_request_a = client_a.m_transport.request

        def _pausing_request(*v_args, **js_kwargs):
            return _PausingResponse(fn_request_a(*v_args, **js_kwargs),
                                    ev_entered, ev_release)

        client_a.m_transport.request = _pausing_request  # type: ignore[assignment]

        def _download_a() -> None:
            try:
                v_result_a.append(client_a.download_blob(str_id_a, path_dest))
            except BaseException as exc:  # noqa: BLE001 - 线程内异常需回报主线程
                v_errors.append(exc)

        def _download_b() -> None:
            try:
                client_b.download_blob(str_id_b, path_dest)
            except BaseException as exc:  # noqa: BLE001
                v_errors.append(exc)

        tp_a = threading.Thread(target=_download_a)
        tp_a.start()
        assert ev_entered.wait(10.0), "A 未进入暂停窗口"
        tp_b = threading.Thread(target=_download_b)
        tp_b.start()
        # 旧实现下 B 会在 A 暂停期间独自完成（<1s）；修复后 B 必须阻塞在目标锁上。
        tp_b.join(timeout=1.0)
        assert tp_b.is_alive(), "同一目标的并发下载未被串行化（B 在 A 完成前就返回了）"

        ev_release.set()
        tp_a.join(10.0)
        tp_b.join(10.0)
        assert not tp_a.is_alive() and not tp_b.is_alive()

        assert len(v_result_a) == 1, v_errors
        assert len(v_errors) == 1 and isinstance(v_errors[0], SpDestinationExistsError), \
            v_errors
        res_a = v_result_a[0]
        assert res_a.str_sha256 == hash_bytes(by_a)
        assert path_dest.read_bytes() == by_a
        assert hash_bytes(path_dest.read_bytes()) == res_a.str_sha256
    finally:
        ev_release.set()
        client_a.close()
        client_b.close()


# ---------------------------------------------------------------------------
# B5-6.7-08 密码文件
# ---------------------------------------------------------------------------

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools"))


def _load_e2e_module():
    import importlib.util

    path_mod = Path(__file__).resolve().parents[2] / "tools" / "annotation_e2e_real.py"
    spec = importlib.util.spec_from_file_location("annotation_e2e_real", path_mod)
    mod = importlib.util.module_from_spec(spec)
    assert spec and spec.loader
    spec.loader.exec_module(mod)
    return mod


def test_password_file_created_0600(tmp_path):
    mod = _load_e2e_module()
    path_password = tmp_path / "worker.pass"
    mod.write_password_file(path_password, "pw-12345678")
    assert stat.S_IMODE(path_password.stat().st_mode) == 0o600
    assert path_password.read_text(encoding="utf-8") == "pw-12345678\n"


def test_password_file_0600_under_umask_000(tmp_path):
    """umask=000：创建即 0600，无先 open 再 chmod 的宽权限窗口。"""

    mod = _load_e2e_module()
    path_password = tmp_path / "worker.pass"
    n_old = os.umask(0o000)
    try:
        mod.write_password_file(path_password, "pw-12345678")
        n_mode = stat.S_IMODE(path_password.stat().st_mode)
    finally:
        os.umask(n_old)
    assert n_mode == 0o600


def test_password_file_refuses_overwrite(tmp_path):
    mod = _load_e2e_module()
    path_password = tmp_path / "worker.pass"
    path_password.write_text("existing\n", encoding="utf-8")
    with pytest.raises(FileExistsError):
        mod.write_password_file(path_password, "pw-12345678")
    assert path_password.read_text(encoding="utf-8") == "existing\n"


def test_password_file_refuses_symlink(tmp_path):
    mod = _load_e2e_module()
    path_target = tmp_path / "target.pass"
    path_target.write_text("target\n", encoding="utf-8")
    path_link = tmp_path / "worker.pass"
    path_link.symlink_to(path_target)
    with pytest.raises(OSError):
        mod.write_password_file(path_link, "pw-12345678")
    assert path_target.read_text(encoding="utf-8") == "target\n"
