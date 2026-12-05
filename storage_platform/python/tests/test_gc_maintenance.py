"""维护循环的 GC 用例（过期上传、版本墓碑回收、孤儿块兜底）。

这些场景 C++ 单测覆盖不到：需要真实的维护线程按 EXPIRE_SWEEP_SECONDS 周期运行，
并观察 ChunkStore 目录实际释放。用短 TTL（UPLOAD_TTL_SECONDS）+ 1s 扫描驱动。
"""

import hashlib
import os
import time
import types
from pathlib import Path

import pytest
import requests as rq

from tests import sp_server

# 模块级 gate：缺二进制时跳过；SP_TEST_SERVER_BIN 配错或 SP_REQUIRE_SERVER_BIN=1
#   时为硬错误（语义见 sp_server.server_bin_or_skip）。
sp_server.server_bin_or_skip()


@pytest.fixture(scope="module")
def server(tmp_path_factory):
    path_root = tmp_path_factory.mktemp("storage-gc")
    # 引导必须在服务启动前完成（引擎持有 RocksDB 锁）。
    str_project = sp_server.create_project("gc", path_root)
    str_token = sp_server.issue_token(str_project, path_root, b_write=True)
    proc, str_endpoint = sp_server.launch_server(
        path_root,
        map_extra_env={
            "PART_SIZE": str(1 << 20),
            "MAX_PARTS": str(1 << 20),
            "MAX_FILE_SIZE": str(64 << 30),
            "UPLOAD_TTL_SECONDS": "2",
            "EXPIRE_SWEEP_SECONDS": "1",
            # 版本墓碑保留期用秒级覆盖（默认 7 天，测试无法等待）。语义与天数版
            # 相同：保留期内不回收数据，过期后才物理删除。
            "VERSION_RETENTION_SECONDS": "6",
            "GC_GRACE_SECONDS": "2",
        },
        str_log_tag="sp-gc-server")
    try:
        yield types.SimpleNamespace(endpoint=str_endpoint, root=path_root,
                                    project=str_project, token=str_token)
    finally:
        sp_server.terminate(proc)


def _chunk_bytes(path_root: Path) -> int:
    k_chunks = path_root / "chunks"
    if not k_chunks.exists():
        return 0
    return sum(f.stat().st_size for f in k_chunks.rglob("*.chunk"))


def _wait_for(fn, n_timeout=15.0, str_what="条件"):
    tp_deadline = time.monotonic() + n_timeout
    while time.monotonic() < tp_deadline:
        if fn():
            return True
        time.sleep(0.3)
    raise AssertionError(f"{str_what} 在 {n_timeout}s 内未满足")


def test_stale_upload_expires_and_releases_chunks(server):
    """过期上传会话置 EXPIRED，分片块被回收（§6.1）——不回收则磁盘只增不减。"""
    v_headers = {"Authorization": f"Bearer {server.token}"}
    n_part = 1 << 20
    by_all = os.urandom(n_part * 2 + 10)
    res = rq.post(f"{server.endpoint}/v1/uploads",
                  headers={**v_headers, "Idempotency-Key": "gc-expire-1"},
                  json={"size": len(by_all), "sha256": hashlib.sha256(by_all).hexdigest()},
                  timeout=10)
    assert res.status_code == 201, res.text
    str_upload = res.json()["upload_id"]
    # 只传一个分片：会话未完成，超时后应被回收。
    by_p0 = by_all[:n_part]
    assert rq.put(f"{server.endpoint}/v1/uploads/{str_upload}/parts/0",
                  headers={**v_headers, "X-Content-SHA256": hashlib.sha256(by_p0).hexdigest()},
                  data=by_p0, timeout=30).status_code == 200
    n_before = _chunk_bytes(server.root)
    assert n_before >= len(by_p0), f"分片应已落盘：{n_before}"

    # 等待 TTL(2s) + 若干轮扫描：会话转 EXPIRED，GET 返回 410，分片块被回收。
    def _expired() -> bool:
        r = rq.get(f"{server.endpoint}/v1/uploads/{str_upload}", headers=v_headers, timeout=10)
        return r.status_code == 410

    _wait_for(_expired, str_what="过期上传返回 410")
    _wait_for(lambda: _chunk_bytes(server.root) < n_before,
              str_what="过期后分片块被回收")


def test_deleted_version_respects_retention_then_purges(server):
    """删除版本先写墓碑；保留期（VERSION_RETENTION_SECONDS）内不得回收数据，
    过期后由维护循环回收对象并置 PURGED（§1）。

    回归点：`purgeDeletedVersions` 曾经对所有 DELETED 版本立即回收、从不看
    `deleted_at`，于是"删除一个版本"在下一次维护（默认 300s）就变成物理消失，
    配置里写的保留期形同虚设、误删没有恢复窗口。
    """
    from sp_client.client import StorageClient
    from sp_client.manifest import build_manifest

    by_raw = b"gc-version-payload" * 100
    with StorageClient(server.endpoint, server.token, str_project=server.project) as client:
        path_raw = server.root / "gc-version.bin"
        path_raw.write_bytes(by_raw)
        blob = client.upload_file(path_raw)
        pkg = client.create_package()
        ver = client.create_version(pkg.str_package_id, 0, opt_note="gc")
        js_manifest = build_manifest(
            [{"path": "raw/gc.bin", "role": "raw", "blob_id": blob.str_blob_id}],
            opt_device="d", opt_task="t")
        res_manifest = client.set_manifest(pkg.str_package_id, ver.n_version, js_manifest)
        client.publish_version(pkg.str_package_id, ver.n_version, res_manifest.str_manifest_digest)

        v_headers = {"Authorization": f"Bearer {server.token}"}
        assert rq.head(f"{server.endpoint}/v1/blobs/{blob.str_blob_id}",
                       headers=v_headers, timeout=10).status_code == 200

        client.delete_version(pkg.str_package_id, ver.n_version)

    # 保留期内（缓存头是 immutable，加个查询串绕过缓存）：数据必须仍可读。
    # 维护循环每秒一轮，若保留了 deleted_at 宽限就不会被回收。
    v_headers = {"Authorization": f"Bearer {server.token}"}
    time.sleep(3)
    b_still_readable = rq.head(
        f"{server.endpoint}/v1/blobs/{blob.str_blob_id}?probe=1",
        headers=v_headers, timeout=10).status_code == 200

    # 保留期（6s）过后：维护循环回收对象数据，Blob 变 404。
    def _blob_gone() -> bool:
        return rq.head(f"{server.endpoint}/v1/blobs/{blob.str_blob_id}",
                       headers=v_headers, timeout=10).status_code == 404

    _wait_for(_blob_gone, n_timeout=30, str_what="保留期后墓碑版本的 Blob 被回收（404）")
    assert b_still_readable, "保留期内不得回收已删除版本的数据（配置的保留期必须生效）"
