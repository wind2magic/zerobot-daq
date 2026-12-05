"""AI 任务受限 Blob 读取（docs/ai-annotation-qc-design.md §2）。

覆盖：任务头必须随 HEAD、首次 GET 与 Range 续传 GET 一起发送；固定摘要必须精确命中；
非法任务/令牌/摘要在任何网络请求前被拒绝；普通 download_blob 行为不变；401/403 不回退
到普通下载；令牌与任务凭据不进入日志。所有网络调用都由本文件的假传输承接。
"""

from __future__ import annotations

import hashlib
import logging

import pytest
import requests

from sp_client import state as state_module
from sp_client.client import StorageClient
from sp_client.errors import SpAuthError, SpLocalChecksumError
from sp_client.paths import resolve_target_path

k_blob_id = "a" * 32
k_task_id = "c" * 32
k_lease_token = "LeaseSecret-0123456789_abcXYZ"
k_data = b"ai-task-input-payload" * 40
k_digest = hashlib.sha256(k_data).hexdigest()
k_endpoint = "https://ai-task.invalid"


@pytest.fixture(autouse=True)
def _forbid_real_network(monkeypatch):
    """任何误用真实 requests 的路径都必须失败，而不是访问外部网络。"""

    def _boom(*v_args, **js_kwargs):
        raise AssertionError("测试禁止真实网络请求")

    monkeypatch.setattr(requests.Session, "request", _boom)


class _FakeResponse:
    """实现下载所需的最小响应接口。"""

    def __init__(self, n_status: int = 200, map_headers: dict | None = None,
                 by_body: bytes = b"") -> None:
        self.status_code = n_status
        self.headers = dict(map_headers or {})
        self._by_body = by_body
        self.b_closed = False

    def iter_content(self, chunk_size: int = 0):
        n_step = chunk_size or len(self._by_body) or 1
        for n_offset in range(0, len(self._by_body), n_step):
            yield self._by_body[n_offset:n_offset + n_step]

    def close(self) -> None:
        self.b_closed = True

    def __enter__(self):
        return self

    def __exit__(self, *v_args) -> bool:
        self.close()
        return False


class _FakeTransport:
    """记录请求头并返回预置响应；不创建任何真实连接。"""

    def __init__(self, map_head_headers: dict, opt_get_response: _FakeResponse | None = None,
                 opt_head_error: BaseException | None = None,
                 opt_get_error: BaseException | None = None) -> None:
        self.m_map_head_headers = dict(map_head_headers)
        self.m_opt_get_response = opt_get_response
        self.m_opt_head_error = opt_head_error
        self.m_opt_get_error = opt_get_error
        self.v_calls: list[dict] = []

    def request(self, str_method: str, str_path: str, **js_kwargs):
        map_headers = js_kwargs.get("map_headers")
        self.v_calls.append({
            "method": str_method,
            "path": str_path,
            "headers": dict(map_headers) if map_headers else {},
            "raw_headers": map_headers,
            "b_retry": js_kwargs.get("b_retry"),
            "b_allow_redirects": js_kwargs.get("b_allow_redirects"),
        })
        if str_method == "HEAD":
            if self.m_opt_head_error is not None:
                raise self.m_opt_head_error
            return _FakeResponse(200, self.m_map_head_headers)
        if self.m_opt_get_error is not None:
            raise self.m_opt_get_error
        assert self.m_opt_get_response is not None
        return self.m_opt_get_response

    def close(self) -> None:
        pass


def _head_headers(str_etag: str = '"task-etag"', opt_body: bytes = k_data,
                  opt_digest: str | None = None) -> dict:
    return {
        "Content-Length": str(len(opt_body)),
        "ETag": str_etag,
        "X-Content-SHA256": opt_digest if opt_digest is not None else hashlib.sha256(opt_body).hexdigest(),
    }


def _make_client(fake: _FakeTransport, tmp_path) -> StorageClient:
    return StorageClient(k_endpoint, "test-token", str_project="p" * 32,
                         path_state_dir=str(tmp_path / "client-state"),
                         opt_transport=fake)


def _ai_kwargs(tmp_path, **js_overrides) -> dict:
    js_args = {
        "blob_id": k_blob_id,
        "dest": tmp_path / "task" / "inputs" / "source.bin",
        "task_id": k_task_id,
        "lease_token": k_lease_token,
        "expected_sha256": k_digest,
        "root_dir": tmp_path / "task",
    }
    js_args.update(js_overrides)
    return js_args


def _task_headers() -> dict:
    return {"X-AI-Task-ID": k_task_id, "X-AI-Lease-Token": k_lease_token}


def test_ai_task_headers_on_head_and_initial_get(tmp_path):
    fake = _FakeTransport(_head_headers(), _FakeResponse(200, _head_headers(), k_data))
    client = _make_client(fake, tmp_path)
    try:
        res = client.download_ai_task_blob(**_ai_kwargs(tmp_path))
    finally:
        client.close()

    assert res.str_sha256 == k_digest
    assert res.str_path == str(tmp_path / "task" / "inputs" / "source.bin")
    assert (tmp_path / "task" / "inputs" / "source.bin").read_bytes() == k_data

    assert [call["method"] for call in fake.v_calls] == ["HEAD", "GET"]
    for call in fake.v_calls:
        assert call["headers"] == _task_headers()
        assert call["b_retry"] is False
        assert call["b_allow_redirects"] is False
    # 首次 GET 不是续传：没有 Range/If-Range。
    assert "Range" not in fake.v_calls[1]["headers"]


def test_ai_task_headers_on_resume_get(tmp_path):
    path_root = tmp_path / "task"
    path_dest = resolve_target_path(path_root, "inputs/source.bin", b_create_parent=True)
    n_have = 128
    path_partial, _ = state_module.partial_paths(path_dest)
    with state_module.open_partial(path_partial, False) as h_partial:
        h_partial.write(k_data[:n_have])
    state_module.save_partial_state(path_dest, {
        "blob_id": k_blob_id,
        "etag": '"task-etag"',
        "sha256": k_digest,
        "size": len(k_data),
        "endpoint": k_endpoint,
        "updated_at": "2026-01-01T00:00:00Z",
    })

    by_tail = k_data[n_have:]
    map_get_headers = _head_headers()
    map_get_headers["Content-Range"] = f"bytes {n_have}-{len(k_data) - 1}/{len(k_data)}"
    fake = _FakeTransport(
        _head_headers(),
        _FakeResponse(206, map_get_headers, by_tail),
    )
    client = _make_client(fake, tmp_path)
    try:
        res = client.download_ai_task_blob(**_ai_kwargs(tmp_path))
    finally:
        client.close()

    assert res.b_resumed is True
    assert res.n_bytes_from_server == len(by_tail)
    assert path_dest.read_bytes() == k_data
    assert [call["method"] for call in fake.v_calls] == ["HEAD", "GET"]
    assert fake.v_calls[0]["headers"] == _task_headers()
    for call in fake.v_calls:
        assert call["b_retry"] is False
        assert call["b_allow_redirects"] is False
    map_expected = {
        **_task_headers(),
        "Range": f"bytes={n_have}-",
        "If-Range": '"task-etag"',
    }
    assert fake.v_calls[1]["headers"] == map_expected


def test_ai_task_head_requires_real_content_sha256(tmp_path):
    """ETag 即使恰好等于期望摘要，也不能替代真实 X-Content-SHA256。"""

    map_head_headers = {"Content-Length": str(len(k_data)), "ETag": f'"{k_digest}"'}
    fake = _FakeTransport(map_head_headers, _FakeResponse(200, map_head_headers, k_data))
    client = _make_client(fake, tmp_path)
    try:
        with pytest.raises(SpLocalChecksumError) as exc_info:
            client.download_ai_task_blob(**_ai_kwargs(tmp_path))
    finally:
        client.close()

    assert [call["method"] for call in fake.v_calls] == ["HEAD"]
    assert "X-Content-SHA256" in str(exc_info.value)
    assert k_lease_token not in str(exc_info.value)
    assert not (tmp_path / "task" / "inputs" / "source.bin").exists()


def test_normal_download_blob_etag_fallback_unchanged(tmp_path):
    """普通下载仍允许 HEAD 缺 X-Content-SHA256 时用 ETag 作为摘要。"""

    map_head_headers = {"Content-Length": str(len(k_data)), "ETag": f'"{k_digest}"'}
    fake = _FakeTransport(map_head_headers, _FakeResponse(200, map_head_headers, k_data))
    client = _make_client(fake, tmp_path)
    try:
        res = client.download_blob(k_blob_id, tmp_path / "task" / "plain-etag.bin",
                                   opt_expected_sha256=k_digest)
    finally:
        client.close()

    assert res.str_sha256 == k_digest
    assert (tmp_path / "task" / "plain-etag.bin").read_bytes() == k_data
    assert [call["method"] for call in fake.v_calls] == ["HEAD", "GET"]
    for call in fake.v_calls:
        # 普通路径不显式传这些开关，保持 Transport 的默认重试/重定向策略。
        assert call["b_retry"] is None
        assert call["b_allow_redirects"] is None


def test_ai_task_exact_expected_digest_mismatch_stops_before_get(tmp_path):
    str_wrong = "d" * 64
    fake = _FakeTransport(_head_headers(opt_digest=str_wrong))
    client = _make_client(fake, tmp_path)
    try:
        with pytest.raises(SpLocalChecksumError) as exc_info:
            client.download_ai_task_blob(**_ai_kwargs(tmp_path))
    finally:
        client.close()

    assert [call["method"] for call in fake.v_calls] == ["HEAD"]
    assert k_lease_token not in str(exc_info.value)
    assert k_task_id not in str(exc_info.value)
    assert not (tmp_path / "task" / "inputs" / "source.bin").exists()


@pytest.mark.parametrize("js_override", [
    {"blob_id": "A" * 32},
    {"task_id": "z" * 32},
    {"task_id": "c" * 31},
    {"lease_token": ""},
    {"lease_token": "bad token"},
    {"lease_token": "bad\ntoken"},
    {"lease_token": None},
    {"lease_token": "x" * 4097},
    {"expected_sha256": "0" * 63},
    {"expected_sha256": "A" * 64},
    {"expected_sha256": None},
    {"root_dir": None},
    {"root_dir": ""},
    {"root_dir": "   "},
])
def test_ai_task_invalid_input_rejected_before_network(tmp_path, js_override):
    fake = _FakeTransport(_head_headers())
    client = _make_client(fake, tmp_path)
    try:
        with pytest.raises(ValueError) as exc_info:
            client.download_ai_task_blob(**_ai_kwargs(tmp_path, **js_override))
    finally:
        client.close()

    assert fake.v_calls == []
    assert k_lease_token not in str(exc_info.value)


def test_ai_task_does_not_accept_arbitrary_headers(tmp_path):
    fake = _FakeTransport(_head_headers(), _FakeResponse(200, _head_headers(), k_data))
    client = _make_client(fake, tmp_path)
    try:
        with pytest.raises(TypeError):
            client.download_ai_task_blob(**_ai_kwargs(tmp_path, headers={"X-Evil": "1"}))
    finally:
        client.close()
    assert fake.v_calls == []


def test_normal_download_blob_unaffected(tmp_path):
    fake = _FakeTransport(_head_headers(), _FakeResponse(200, _head_headers(), k_data))
    client = _make_client(fake, tmp_path)
    try:
        res = client.download_blob(k_blob_id, tmp_path / "task" / "plain.bin",
                                   opt_expected_sha256=k_digest)
    finally:
        client.close()

    assert res.str_sha256 == k_digest
    assert (tmp_path / "task" / "plain.bin").read_bytes() == k_data
    assert [call["method"] for call in fake.v_calls] == ["HEAD", "GET"]
    for call in fake.v_calls:
        assert "X-AI-Task-ID" not in call["headers"]
        assert "X-AI-Lease-Token" not in call["headers"]
        assert call["b_retry"] is None
        assert call["b_allow_redirects"] is None


@pytest.mark.parametrize("n_status", [401, 403])
def test_ai_task_auth_error_does_not_fall_back(tmp_path, n_status):
    fake = _FakeTransport(_head_headers(),
                          opt_head_error=SpAuthError("denied", opt_status=n_status))
    client = _make_client(fake, tmp_path)
    try:
        with pytest.raises(SpAuthError):
            client.download_ai_task_blob(**_ai_kwargs(tmp_path))
    finally:
        client.close()

    # 失败后不得用普通下载重试：仍然只有那一次带任务头的 HEAD。
    assert [call["method"] for call in fake.v_calls] == ["HEAD"]
    assert fake.v_calls[0]["headers"] == _task_headers()
    assert fake.v_calls[0]["b_retry"] is False
    assert fake.v_calls[0]["b_allow_redirects"] is False


def test_ai_task_proof_not_logged(tmp_path, caplog):
    caplog.set_level(logging.DEBUG, logger="sp_client")
    fake = _FakeTransport(_head_headers(), _FakeResponse(200, _head_headers(), k_data))
    client = _make_client(fake, tmp_path)
    try:
        client.download_ai_task_blob(**_ai_kwargs(tmp_path))
    finally:
        client.close()

    assert k_lease_token not in caplog.text
    assert k_task_id not in caplog.text
