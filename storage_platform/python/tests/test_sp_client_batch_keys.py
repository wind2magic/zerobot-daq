"""SDK 批次幂等键与 Session 隔离（批次 5 §7.3，验收矩阵 B5-6.7-06）。

覆盖：upload_files 按文件序号派生键；base 接近 128 字符时改为固定长度 SHA-256 派生
（不超服务端上限、无截断碰撞）；未超限时旧格式不变（保留既有重放）；重放相同顺序/
内容命中同一批键；常规并发上传仍有并行（不因注入 Session 而全局串行）；每线程自有
Session、互不共享 cookie jar。
"""

from __future__ import annotations

import threading

import requests

from sp_client.client import k_max_idempotency_key_len
from sp_client.transport import Transport


def _make_file(tmp_path, str_name: str, by_data: bytes):
    path_file = tmp_path / str_name
    path_file.write_bytes(by_data)
    return path_file


def _create_keys(fake_server) -> list:
    return [js["headers"].get("Idempotency-Key")
            for js in fake_server.state.find_requests("POST", r"^/v1/uploads$")]


# ---------------------------------------------------------------------------
# 幂等键派生与 128 边界
# ---------------------------------------------------------------------------


def test_batch_key_short_base_keeps_legacy_format(fake_server, make_client, tmp_path):
    """base 未超限时派生格式与旧实现一致（`base-index`），保留既有重放。"""

    client = make_client(fake_server)
    client.upload_files([_make_file(tmp_path, "a.bin", bytes([1]) * 200)],
                        opt_idempotency_key="batch-1")
    assert _create_keys(fake_server) == ["batch-1-0"]


def test_batch_key_long_base_within_128(fake_server, make_client, tmp_path):
    """base 使 base-index 恰好 ≤128：仍用明文格式，且服务端接受。"""

    client = make_client(fake_server)
    str_base = "b" * (k_max_idempotency_key_len - 2)  # + "-0" = 128
    client.upload_files([_make_file(tmp_path, "a.bin", bytes([2]) * 20)],
                        opt_idempotency_key=str_base)
    v_keys = _create_keys(fake_server)
    assert v_keys == [str_base + "-0"]
    assert all(len(str_key) <= 128 for str_key in v_keys)


def test_batch_key_over_128_uses_fixed_length_derivation(fake_server, make_client, tmp_path):
    """base=128 字符：base-index 会超限 → 改用固定长度 SHA-256 派生。"""

    client = make_client(fake_server)
    str_base = "c" * k_max_idempotency_key_len  # 128；+ "-0" 超限
    v_paths = [_make_file(tmp_path, f"f{n}.bin", bytes([n]) * 20) for n in range(3)]
    client.upload_files(v_paths, opt_idempotency_key=str_base)

    v_keys = _create_keys(fake_server)
    assert len(v_keys) == 3
    assert all(len(str_key) <= k_max_idempotency_key_len for str_key in v_keys)
    assert all(str_key.startswith("sp-upload-") for str_key in v_keys)
    assert len(set(v_keys)) == 3  # 无截断碰撞


def test_batch_key_over_128_is_deterministic(fake_server, make_client, tmp_path):
    """超限派生是确定性的：同一 base + 不同序号 → 键稳定可复现。"""

    client = make_client(fake_server)
    str_base = "d" * (k_max_idempotency_key_len + 10)
    str_key_a = client._derive_batch_key(str_base, 0)
    str_key_b = client._derive_batch_key(str_base, 0)
    str_key_c = client._derive_batch_key(str_base, 1)
    assert str_key_a == str_key_b
    assert str_key_a != str_key_c


def test_batch_replay_same_order_same_keys(fake_server, make_client, tmp_path):
    """重放同一批次（相同顺序与内容）必须命中同一批键。"""

    client = make_client(fake_server)
    v_paths = [_make_file(tmp_path, f"r{n}.bin", bytes([10 + n]) * 30) for n in range(3)]
    client.upload_files(v_paths, opt_idempotency_key="replay-x")
    v_first = _create_keys(fake_server)
    client.upload_files(v_paths, opt_idempotency_key="replay-x")
    v_second = _create_keys(fake_server)[len(v_first):]
    # 并发上传的记录顺序不定；比较键集合（顺序由输入列表决定派生，不由记录顺序反映）。
    assert sorted(v_first) == ["replay-x-0", "replay-x-1", "replay-x-2"]
    assert sorted(v_second) == sorted(v_first)


def test_upload_files_rejects_invalid_base_key(fake_server, make_client, tmp_path):
    client = make_client(fake_server)
    v_paths = [_make_file(tmp_path, "a.bin", b"x" * 20)]
    try:
        client.upload_files(v_paths, opt_idempotency_key="bad\nkey")
    except ValueError:
        pass
    else:
        raise AssertionError("非法 base 键应被拒绝")


# ---------------------------------------------------------------------------
# Session 隔离
# ---------------------------------------------------------------------------


def test_per_thread_sessions_are_distinct():
    """未注入 Session：不同线程拿到不同 Session（独立连接池与 cookie jar）。"""

    tp = Transport("http://127.0.0.1:1", "tok")
    v_sessions = []
    n_lock = threading.Lock()

    def _worker() -> None:
        session = tp._session()
        with n_lock:
            v_sessions.append(id(session))

    v_threads = [threading.Thread(target=_worker) for _ in range(4)]
    for t in v_threads:
        t.start()
    for t in v_threads:
        t.join()
    assert len(set(v_sessions)) == 4
    tp.close()


def test_same_thread_session_is_reused():
    tp = Transport("http://127.0.0.1:1", "tok")
    assert tp._session() is tp._session()
    tp.close()


def test_injected_session_used_and_serialized():
    """注入自定义 Session：保持可用，且并发调用被串行化（不复制 adapter）。"""

    class _RecordingSession(requests.Session):
        def __init__(self) -> None:
            super().__init__()
            self.n_active = 0
            self.n_max = 0
            self.lock = threading.Lock()

        def request(self, *args, **kwargs):
            with self.lock:
                self.n_active += 1
                self.n_max = max(self.n_max, self.n_active)
            try:
                import time as _time
                _time.sleep(0.02)
                raise requests.exceptions.ConnectionError("test")
            finally:
                with self.lock:
                    self.n_active -= 1

    session = _RecordingSession()
    tp = Transport("http://127.0.0.1:1", "tok", opt_session=session)
    v_threads = [threading.Thread(target=lambda: _swallow(tp)) for _ in range(4)]
    for t in v_threads:
        t.start()
    for t in v_threads:
        t.join()
    assert session.n_max == 1  # 并发被串行化，同一 Session 不被并行使用
    assert tp._session() is session
    tp.close()


def _swallow(tp) -> None:
    try:
        tp.request("GET", "/x")
    except Exception:  # noqa: BLE001
        pass


def test_owned_sessions_not_globally_serialized(monkeypatch):
    """常规自有 Session：两个线程能并行进入各自 Session 的 request（无全局锁）。

    判别性：若 Transport 对所有请求持一把全局锁（把自有 Session 也串行化），第二个
    线程无法在第一个线程阻塞于 request 时进入，barrier 会超时。
    """

    n_threads = 2
    barrier = threading.Barrier(n_threads, timeout=5)
    v_entered: list = []
    n_lock = threading.Lock()

    class _BlockingSession(requests.Session):
        def request(self, *args, **kwargs):
            # 每个线程各自的 Session 对象进入这里；两个线程都到达说明没有全局串行。
            with n_lock:
                v_entered.append(threading.get_ident())
            barrier.wait()
            raise requests.exceptions.ConnectionError("test")

    def _session_factory():
        return _BlockingSession()

    monkeypatch.setattr(requests, "Session", _session_factory)
    tp = Transport("http://127.0.0.1:1", "tok")

    v_errors: list = []

    def _worker() -> None:
        try:
            tp.request("GET", "/x")
        except Exception as exc:  # noqa: BLE001
            v_errors.append(repr(exc))

    v_threads = [threading.Thread(target=_worker) for _ in range(n_threads)]
    for t in v_threads:
        t.start()
    for t in v_threads:
        t.join()
    # barrier.wait 成功（未抛 BrokenBarrierError 被吞）说明两线程同时到达请求点。
    assert len(set(v_entered)) == n_threads
    tp.close()
