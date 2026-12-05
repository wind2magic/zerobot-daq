"""线上反馈 FULL raw 预留路由的真实 HTTP 契约。

只验证公开路由 ``POST /v1/feedback/episodes/reserve`` 的认证/权限、固定 pin、
冲突与预留目标的二次清单拒绝，不启动 CLI。需要真实 ``storage-server``；
``SP_TEST_SERVER_BIN`` 指向带 cv=25 的构建。
"""

from __future__ import annotations

import hashlib
import json
import time
import uuid
from pathlib import Path
from types import SimpleNamespace

import pytest
import requests

import sp_server
from sp_client.client import StorageClient
from sp_client.manifest import build_manifest

sp_server.server_bin_or_skip()

k_password = "feedback-reservation-password"
k_project_name = "feedback-reservation"


def _sha(by_data: bytes) -> str:
    return hashlib.sha256(by_data).hexdigest()


def _login(str_endpoint: str, str_user: str, str_project: str) -> SimpleNamespace:
    for _ in range(60):
        res = requests.post(
            str_endpoint + "/v1/auth/login",
            json={"username": str_user, "password": k_password, "client": "program"},
            timeout=30,
        )
        if res.status_code != 503:
            break
        time.sleep(0.2)
    assert res.status_code == 200, res.text
    str_token = res.json()["session_token"]
    headers = {"Authorization": "Bearer " + str_token, "X-Project-ID": str_project}
    res_project = requests.post(str_endpoint + "/v1/auth/project",
                                headers=headers, json={"project_id": str_project},
                                timeout=30)
    assert res_project.status_code == 200, res_project.text
    return SimpleNamespace(token=str_token, headers=headers)


@pytest.fixture(scope="module")
def server(tmp_path_factory):
    path_root = tmp_path_factory.mktemp("feedback-reservation-http")
    str_project = sp_server.create_project(k_project_name, path_root)
    str_project_migrate = sp_server.create_project("feedback-migration", path_root)
    sp_server.create_user("feedback-reserve-writer", k_password,
                          [(str_project, True)], path_root)
    sp_server.create_user("feedback-reserve-reader", k_password,
                          [(str_project, False)], path_root)
    sp_server.create_user("feedback-migration-writer", k_password,
                          [(str_project_migrate, True)], path_root)
    str_legacy = sp_server.issue_token(str_project, path_root, b_write=True)
    proc, str_endpoint = sp_server.launch_distributed_server(
        path_root, str_log_tag="sp-feedback-reservation")
    try:
        yield SimpleNamespace(root=path_root, endpoint=str_endpoint,
                              project=str_project, legacy=str_legacy,
                              migration_project=str_project_migrate,
                              writer=_login(str_endpoint, "feedback-reserve-writer",
                                            str_project),
                              reader=_login(str_endpoint, "feedback-reserve-reader",
                                            str_project),
                              migration=_login(str_endpoint,
                                               "feedback-migration-writer",
                                               str_project_migrate),
                              proc=proc)
    finally:
        sp_server.terminate(proc)


def _reserve(server, js_request, headers=None, opt_status=None):
    res = requests.post(server.endpoint + "/v1/feedback/episodes/reserve",
                        headers=headers if headers is not None else server.writer.headers,
                        json=js_request, timeout=30)
    if opt_status is not None:
        assert res.status_code == opt_status, res.text
    return res


def _request(server, str_episode: str, str_raw_sha: str, n_size: int,
             str_raw_path: str, str_transfer: str) -> dict:
    v_parts = str_episode.split("/")
    assert len(v_parts) == 3 and v_parts[2].startswith("attempt-")
    return {
        "episode_id": str_episode,
        "robot_id": v_parts[0],
        "collection_batch_id": v_parts[1],
        "attempt_index": int(v_parts[2][len("attempt-"):]),
        "raw_sha256": str_raw_sha,
        "size_bytes": n_size,
        "raw_path": str_raw_path,
        "transfer_id": str_transfer,
        "tags": {
            "kind": "online_feedback_raw",
            "online_feedback_episode_id": str_episode,
            "online_feedback_raw_sha256": str_raw_sha,
            "transfer_id": str_transfer,
        },
    }


def _client(server, obj_session, opt_project=None) -> StorageClient:
    return StorageClient(
        server.endpoint, obj_session.token,
        str_project=opt_project or server.project,
        path_state_dir=str(server.root / ("sp-client-" + uuid.uuid4().hex[:8])),
    )


def test_route_requires_project_session_and_write_permission(server, tmp_path):
    by_raw = b"HTTP-RAW-AUTH"
    str_sha = _sha(by_raw)
    js_request = _request(server, "robot-http/batch-http/attempt-1", str_sha,
                          len(by_raw), "raw/a.hdf5", "transfer-http")

    # 无会话：路由 kSession 拒绝。
    assert _reserve(server, js_request, headers={}).status_code in (401, 403)
    # legacy bearer：kSession 不把静态令牌当用户会话。
    res_legacy = _reserve(server, js_request,
                          headers={"Authorization": "Bearer " + server.legacy,
                                   "X-Project-ID": server.project})
    assert res_legacy.status_code in (401, 403), res_legacy.text
    # 只读会话：显式 data.manage 初判/apply 拒绝。
    res_reader = _reserve(server, js_request, headers=server.reader.headers)
    assert res_reader.status_code == 403, res_reader.text
    # 写会话：首次分配 201。
    res_writer = _reserve(server, js_request)
    assert res_writer.status_code == 201, res_writer.text
    js_reserved = res_writer.json()
    assert js_reserved["state"] == "reserved"
    assert js_reserved["raw_path"] == "raw/a.hdf5"


def test_replay_returns_same_pin_and_different_bytes_conflict(server):
    by_raw = b"HTTP-RAW-REPLAY"
    str_sha = _sha(by_raw)
    js_request = _request(server, "robot-http/batch-http/attempt-2", str_sha,
                          len(by_raw), "raw/replay-a.hdf5", "transfer-replay-a")
    js_first = _reserve(server, js_request, opt_status=201).json()

    # 不同 state-dir/不同 transfer/不同相对路径：同身份同字节返回同一 pin。
    js_again_request = _request(server, "robot-http/batch-http/attempt-2", str_sha,
                                len(by_raw), "nested/replay-b.hdf5",
                                "transfer-replay-b")
    js_again = _reserve(server, js_again_request, opt_status=200).json()
    assert js_again["claimed"] is True
    assert js_again["package_id"] == js_first["package_id"]
    assert js_again["version"] == js_first["version"]
    assert js_again["raw_path"] == "raw/replay-a.hdf5"
    assert js_again["transfer_id"] == "transfer-replay-a"

    # 同身份不同字节：409，且不返回包。
    by_other = b"HTTP-RAW-REPLAY-OTHER"
    js_conflict = _reserve(server, _request(
        server, "robot-http/batch-http/attempt-2", _sha(by_other), len(by_other),
        "raw/replay-b.hdf5", "transfer-replay-c"), opt_status=409).json()
    assert js_conflict["error"]["code"] == "feedback_episode_conflict"


def test_published_pin_recovery_and_second_manifest_rejected(server):
    by_raw = b"HTTP-RAW-PUBLISH"
    str_sha = _sha(by_raw)
    str_episode = "robot-http/batch-http/attempt-3"
    js_reserved = _reserve(server, _request(
        server, str_episode, str_sha, len(by_raw), "raw/publish.hdf5",
        "transfer-publish"), opt_status=201).json()
    client = _client(server, server.writer)

    path_raw = server.root / "publish-raw.hdf5"
    path_raw.write_bytes(by_raw)
    blob = client.upload_file(path_raw)
    js_manifest = build_manifest(
        [{"path": "raw/publish.hdf5", "role": "raw", "blob_id": blob.str_blob_id}],
        opt_tags=dict(js_reserved["tags"]),
    )
    js_manifest_result = client.set_manifest(js_reserved["package_id"],
                                             int(js_reserved["version"]), js_manifest)
    client.publish_version(js_reserved["package_id"], int(js_reserved["version"]),
                           js_manifest_result.str_manifest_digest)

    # 已发布后再次预留：只读固定版本，返回同一 pin。
    js_published = _reserve(server, _request(
        server, str_episode, str_sha, len(by_raw), "raw/publish-other.hdf5",
        "transfer-publish-replay"), opt_status=200).json()
    assert js_published["state"] == "published"
    assert js_published["package_id"] == js_reserved["package_id"]
    assert js_published["manifest_digest"] == js_manifest_result.str_manifest_digest

    # 预留直接写包/版本时也必须维护 canonical pkgidx：标签检索必须能看到已发布 raw。
    res_list = requests.get(server.endpoint + "/v1/packages",
                            headers=server.writer.headers,
                            params={"tags.kind": "online_feedback_raw",
                                    "limit": 200}, timeout=30)
    assert res_list.status_code == 200, res_list.text
    assert any(item["package_id"] == js_reserved["package_id"]
               for item in res_list.json()["items"]), res_list.text

    # 预留目标的第二个不同清单必须被拒；两个都是结构合法的辅助清单。
    by_aux = b"HTTP-AUX-B"
    path_aux = server.root / "aux-b.json"
    path_aux.write_bytes(by_aux)
    blob_aux = client.upload_file(path_aux)
    js_second_manifest = build_manifest(
        [{"path": "raw/publish.hdf5", "role": "raw", "blob_id": blob.str_blob_id},
         {"path": "online-feedback/source.json", "role": "auxiliary",
          "blob_id": blob_aux.str_blob_id}],
        opt_tags={**dict(js_reserved["tags"]),
                  "online_feedback_source_schema": "1"},
    )
    res_second = requests.put(
        server.endpoint + f"/v1/packages/{js_reserved['package_id']}/versions/"
                          f"{js_reserved['version']}/manifest",
        headers=server.writer.headers, json=js_second_manifest, timeout=30)
    assert res_second.status_code == 409, res_second.text
    assert res_second.json()["error"]["code"] == "invalid_state", res_second.text


def test_two_concurrent_draft_manifests_keep_one_digest(server):
    """两个并发且都合法的辅助清单在 DRAFT 上只能有一个摘要生效。"""

    import threading
    from concurrent.futures import ThreadPoolExecutor

    by_raw = b"HTTP-RAW-RACE"
    str_sha = _sha(by_raw)
    js_reserved = _reserve(server, _request(
        server, "robot-http/batch-http/attempt-4", str_sha, len(by_raw),
        "raw/race.hdf5", "transfer-race"), opt_status=201).json()
    client = _client(server, server.writer)

    path_raw = server.root / "race-raw.hdf5"
    path_raw.write_bytes(by_raw)
    blob_raw = client.upload_file(path_raw)
    v_aux_blobs = []
    for str_name, by_data in (("a", b"AUX-A"), ("b", b"AUX-B")):
        path_aux = server.root / f"race-aux-{str_name}.json"
        path_aux.write_bytes(by_data)
        v_aux_blobs.append(client.upload_file(path_aux))

    js_tags = {**dict(js_reserved["tags"]),
               "online_feedback_source_schema": "1"}
    v_manifests = [
        build_manifest(
            [{"path": "raw/race.hdf5", "role": "raw",
              "blob_id": blob_raw.str_blob_id},
             {"path": "online-feedback/source.json", "role": "auxiliary",
              "blob_id": blob_aux.str_blob_id}],
            opt_tags=dict(js_tags),
        )
        for blob_aux in v_aux_blobs
    ]
    barrier = threading.Barrier(2)
    str_url = (server.endpoint + f"/v1/packages/{js_reserved['package_id']}"
                               f"/versions/{js_reserved['version']}/manifest")

    def fn_put(js_manifest):
        barrier.wait(timeout=30)
        return requests.put(str_url, headers=server.writer.headers,
                            json=js_manifest, timeout=30)

    with ThreadPoolExecutor(max_workers=2) as pool:
        v_results = list(pool.map(fn_put, v_manifests))
    v_status = sorted(res.status_code for res in v_results)
    assert v_status == [200, 409], [(res.status_code, res.text) for res in v_results]
    js_success = next(res for res in v_results if res.status_code == 200).json()
    js_version = client.get_version(js_reserved["package_id"],
                                    int(js_reserved["version"]))
    assert js_version.opt_manifest_digest == js_success["manifest_digest"]
    # 只有一个摘要成为固定清单；另一个并发清单没有部分落盘。
    assert len({js_version.opt_manifest_digest}) == 1


# ---------------------------------------------------------------------------
# 旧 state-dir pin 迁移（migrate-pins）真实接口
# ---------------------------------------------------------------------------

from sp_admin import feedback


def _write_old_state(path_state: Path, str_endpoint: str, str_project: str,
                     js_record: dict) -> Path:
    str_scope = feedback._scope_sha("feedback", str_endpoint, str_project)
    path_root = path_state / feedback.k_state_dir_name / str_scope
    (path_root / "transfers").mkdir(parents=True, exist_ok=True)
    (path_root / "episodes").mkdir(parents=True, exist_ok=True)
    (path_root / "project.lock").write_bytes(b"")
    str_episode = js_record["episode_id"]
    js_pin = js_record["pin"]
    path_episode = path_root / "episodes" / (
        _sha(str_episode.encode()) + ".json")
    path_episode.write_text(json.dumps({
        "schema_version": 1,
        "episode_id": str_episode,
        "stable_identity": {
            "episode_id": str_episode,
            "robot_id": js_record["robot_id"],
            "collection_batch_id": js_record["collection_batch_id"],
            "attempt_index": int(js_record["attempt_index"]),
        },
        "first_transfer_id": "transfer-summary-first",
        "owner_transfer_id": js_record["owner_transfer_id"],
        "raw_sha256": js_pin["sha256"],
        "size_bytes": js_pin["size_bytes"],
        "raw": js_pin,
    }, sort_keys=True), encoding="utf-8")
    path_journal = path_root / "transfers" / (
        _sha((str_scope + js_record["owner_transfer_id"]).encode()) + ".json")
    path_journal.write_text(json.dumps({
        "schema_version": feedback.k_state_schema_version,
        "kind": feedback.k_kind,
        "endpoint": str_endpoint,
        "project_id": str_project,
        "transfer_id": js_record["owner_transfer_id"],
        "manifest_sha256": "a" * 64,
        "manifest_created_at": "2026-11-27T10:00:00Z",
        "episodes": {
            str_episode: {
                "episode_id": str_episode,
                "receipt_status": "imported",
                "raw": js_pin,
            },
        },
        "raw_ops": {},
    }, sort_keys=True), encoding="utf-8")
    return path_root


def _count_raw_tagged(server, obj_session=None) -> int:
    headers = (obj_session or server.writer).headers
    res = requests.get(server.endpoint + "/v1/packages",
                       headers=headers,
                       params={"tags.kind": "online_feedback_raw", "limit": 200},
                       timeout=30)
    assert res.status_code == 200, res.text
    return len(res.json()["items"])


def _publish_p1_raw(server, str_episode: str, str_owner: str,
                    str_raw_path: str, by_raw: bytes,
                    opt_tags_sha: str | None = None,
                    obj_session=None, opt_project=None):
    obj_session = obj_session or server.writer
    str_project = opt_project or server.project
    client = _client(server, obj_session, opt_project=str_project)
    path_raw = server.root / ("p1-" + uuid.uuid4().hex + ".hdf5")
    path_raw.write_bytes(by_raw)
    blob = client.upload_file(path_raw)
    pkg = client.create_package()
    ver = client.create_version(pkg.str_package_id, 0, opt_note="P1 legacy raw")
    js_tags = {
        "kind": "online_feedback_raw",
        "online_feedback_episode_id": str_episode,
        "online_feedback_raw_sha256": opt_tags_sha or _sha(by_raw),
        "transfer_id": str_owner,
    }
    js_manifest = build_manifest(
        [{"path": str_raw_path, "role": "raw", "blob_id": blob.str_blob_id}],
        opt_tags=js_tags,
    )
    res = client.set_manifest(pkg.str_package_id, ver.n_version, js_manifest)
    client.publish_version(pkg.str_package_id, ver.n_version,
                           res.str_manifest_digest)
    return client, {
        "package_id": pkg.str_package_id,
        "version": ver.n_version,
        "manifest_digest": res.str_manifest_digest,
        "package_path": str_raw_path,
        "sha256": _sha(by_raw),
        "size_bytes": len(by_raw),
    }


def test_migrate_pins_adopts_real_p1_package_then_fresh_reserve_same_pin(
        server, tmp_path):
    by_raw = b"\x89HDF\r\n\x1a\nmigrate-p1-real-" + uuid.uuid4().hex.encode()
    str_episode = "robot-migrate/batch-migrate/attempt-1"
    str_owner = "transfer-migrate-owner"
    str_project = server.migration_project
    client, js_pin = _publish_p1_raw(
        server, str_episode, str_owner, "raw/p1-real.hdf5", by_raw,
        obj_session=server.migration, opt_project=str_project)
    path_state = tmp_path / "old-state"
    _write_old_state(path_state, server.endpoint, str_project, {
        "episode_id": str_episode,
        "robot_id": "robot-migrate",
        "collection_batch_id": "batch-migrate",
        "attempt_index": 1,
        "owner_transfer_id": str_owner,
        "pin": js_pin,
    })
    n_tagged_before = _count_raw_tagged(server, server.migration)
    assert n_tagged_before == 1, n_tagged_before

    js_plan = feedback.migrate_feedback_pins(
        path_state, str_endpoint=server.endpoint, str_project=str_project)
    assert js_plan["valid"] is True, js_plan
    assert js_plan["counts"]["pins"] == 1, js_plan
    assert js_plan["pins"][0]["status"] == "ready", js_plan
    assert _count_raw_tagged(server, server.migration) == 1

    js_apply = feedback.migrate_feedback_pins(
        path_state, str_endpoint=server.endpoint, str_project=str_project,
        opt_client=client, apply=True)
    assert js_apply["valid"] is True, js_apply
    assert js_apply["counts"]["migrated"] == 1, js_apply
    assert js_apply["counts"]["failed"] == 0, js_apply
    assert js_apply["pins"][0]["package_id"] == js_pin["package_id"], js_apply
    assert _count_raw_tagged(server, server.migration) == 1

    # 空的新 state-dir 再次以同身份/同字节预留：服务端 episode 索引必须返回同一
    # 包/版本/Manifest 摘要，项目 raw 标签列表仍只有这一个原始包。
    client_fresh = _client(server, server.migration, opt_project=str_project)
    js_fresh = client_fresh.reserve_feedback_raw({
        "episode_id": str_episode,
        "robot_id": "robot-migrate",
        "collection_batch_id": "batch-migrate",
        "attempt_index": 1,
        "raw_sha256": js_pin["sha256"],
        "size_bytes": js_pin["size_bytes"],
        "raw_path": "nested/fresh-copy.hdf5",
        "transfer_id": "transfer-fresh-replay",
        "tags": {
            "kind": "online_feedback_raw",
            "online_feedback_episode_id": str_episode,
            "online_feedback_raw_sha256": js_pin["sha256"],
            "transfer_id": "transfer-fresh-replay",
        },
    })
    assert js_fresh["state"] == "published", js_fresh
    assert js_fresh["package_id"] == js_pin["package_id"], js_fresh
    assert int(js_fresh["version"]) == int(js_pin["version"]), js_fresh
    assert js_fresh["manifest_digest"] == js_pin["manifest_digest"], js_fresh
    assert js_fresh["raw_path"] == js_pin["package_path"], js_fresh
    assert _count_raw_tagged(server, server.migration) == 1


def test_migrate_pins_real_manifest_tag_mismatch_fails_closed(server, tmp_path):
    by_raw = b"\x89HDF\r\n\x1a\nmigrate-p1-bad-" + uuid.uuid4().hex.encode()
    str_episode = "robot-migrate/batch-migrate/attempt-2"
    str_owner = "transfer-migrate-bad"
    str_project = server.migration_project
    client, js_pin = _publish_p1_raw(
        server, str_episode, str_owner, "raw/p1-bad.hdf5", by_raw,
        opt_tags_sha="f" * 64,
        obj_session=server.migration, opt_project=str_project)
    path_state = tmp_path / "old-state-bad"
    _write_old_state(path_state, server.endpoint, str_project, {
        "episode_id": str_episode,
        "robot_id": "robot-migrate",
        "collection_batch_id": "batch-migrate",
        "attempt_index": 2,
        "owner_transfer_id": str_owner,
        "pin": js_pin,
    })

    js_apply = feedback.migrate_feedback_pins(
        path_state, str_endpoint=server.endpoint, str_project=str_project,
        opt_client=client, apply=True)
    assert js_apply["valid"] is True, js_apply
    assert js_apply["partial"] is True, js_apply
    assert js_apply["pins"][0]["status"] == "failed", js_apply
    assert js_apply["pins"][0]["reason"] == "manifest_raw_sha256_mismatch", js_apply

    # 未接管：从空状态按正确摘要重新预留会新建另一个 cv25 包，而不是复用坏标签包。
    client_fresh = _client(server, server.migration, opt_project=str_project)
    js_fresh = client_fresh.reserve_feedback_raw({
        "episode_id": str_episode,
        "robot_id": "robot-migrate",
        "collection_batch_id": "batch-migrate",
        "attempt_index": 2,
        "raw_sha256": js_pin["sha256"],
        "size_bytes": js_pin["size_bytes"],
        "raw_path": js_pin["package_path"],
        "transfer_id": "transfer-fresh-after-failed-migrate",
        "tags": {
            "kind": "online_feedback_raw",
            "online_feedback_episode_id": str_episode,
            "online_feedback_raw_sha256": js_pin["sha256"],
            "transfer_id": "transfer-fresh-after-failed-migrate",
        },
    })
    assert js_fresh["state"] == "reserved", js_fresh
    assert js_fresh["package_id"] != js_pin["package_id"], js_fresh
