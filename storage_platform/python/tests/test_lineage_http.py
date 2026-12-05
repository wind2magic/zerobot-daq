"""血缘能力端点的真实 HTTP 契约回归。

只验证路由、认证项目与能力字段；导入/查询路由尚未实现，不在本文件伪造。
"""

from __future__ import annotations

import hashlib
import json
import time
import types

import pytest
import requests
import sp_server
from sp_client.client import StorageClient
from sp_client.manifest import build_manifest

sp_server.server_bin_or_skip()
k_password = "lineage-capability-password"


@pytest.fixture
def server(tmp_path_factory):
    path_root = tmp_path_factory.mktemp("lineage-capability")
    str_project = sp_server.bootstrap_project("lineage-main", path_root)
    sp_server.bootstrap_user("lineage-admin", k_password, [(str_project, True)], path_root, b_admin=True)
    proc, str_endpoint = sp_server.launch_distributed_server(path_root)
    obj = types.SimpleNamespace(root=path_root, endpoint=str_endpoint, project=str_project, proc=proc)
    obj.headers = _login(obj, "lineage-admin")
    try:
        yield obj
    finally:
        sp_server.terminate(obj.proc)


def _login(server, str_name):
    for _ in range(60):
        res = requests.post(
            server.endpoint + "/v1/auth/login",
            json={"username": str_name, "password": k_password, "client": "program"},
            timeout=30,
        )
        if res.status_code != 503:
            break
        time.sleep(0.2)
    assert res.status_code == 200, res.text
    headers = {
        "Authorization": "Bearer " + res.json()["session_token"],
        "X-Project-ID": server.project,
    }
    res_select = requests.post(
        server.endpoint + "/v1/auth/project",
        headers=headers,
        json={"project_id": server.project},
        timeout=30,
    )
    assert res_select.status_code == 200, res_select.text
    return headers


def test_lineage_capability_http(server):
    res = requests.get(
        server.endpoint + "/v1/lineage/capability", headers=server.headers, timeout=30
    )
    assert res.status_code == 200, res.text
    body = res.json()
    assert body["enabled"] is False
    assert body["command_version"] == 11
    assert body["registration_seq"] == 0
    assert body["index_watermark"] == 0
    # 能力按实际实现上报；开关单独由 enabled 表达。
    assert body["automatic_registration"] is True
    assert body["external_import"] is True
    assert body["backfill_state"] == "NOT_STARTED"
    assert "checkpoint" in body["supported_kinds"]
    assert body["limits"]["max_depth_default"] == 16
    assert body["limits"]["max_records_per_import"] == 10000


def test_lineage_parsers_registry_http(server):
    res = requests.get(
        server.endpoint + "/v1/lineage/parsers", headers=server.headers, timeout=30
    )
    assert res.status_code == 200, res.text
    body = res.json()
    assert body["schema_version"] == 1
    assert len(body["items"]) == 18
    assert {item["record_type"] for item in body["items"]} >= {
        "platform_package",
        "checkpoint",
        "runtime_loaded",
    }


def test_lineage_trace_rejected_when_disabled(server):
    res = requests.post(
        server.endpoint + "/v1/lineage/trace",
        headers={**server.headers, "Idempotency-Key": "lineage-trace-disabled"},
        json={"root": {"kind": "episode", "id": "robot/batch/attempt-001"}},
        timeout=30,
    )
    assert res.status_code == 409, res.text
    assert res.json()["error"]["code"] == "lineage_disabled"


def test_lineage_import_rejected_when_disabled(server):
    """feature 关闭时拒绝新导入，不创建任务。"""
    js_body = {
        "source_ref": {"package_id": "0" * 32, "version": 1, "manifest_digest": "0" * 64},
        "index_path": "lineage-index.json",
        "index_sha256": "0" * 64,
        "transfer_manifest_path": "manifest.json",
        "transfer_manifest_sha256": "0" * 64,
        "transfer_id": "transfer-disabled-gate",
    }
    res = requests.post(
        server.endpoint + "/v1/lineage/imports",
        headers={**server.headers, "Idempotency-Key": "lineage-import-disabled-gate"},
        json=js_body,
        timeout=30,
    )
    assert res.status_code == 409, res.text
    assert res.json()["error"]["code"] == "lineage_disabled"


def test_lineage_capability_requires_authentication(server):
    res = requests.get(server.endpoint + "/v1/lineage/capability", timeout=30)
    assert res.status_code in (401, 403), res.text


def _sha256(by_data: bytes) -> str:
    return hashlib.sha256(by_data).hexdigest()


def _publish_import_package(server, opt_recording_note=None, opt_records=None):
    """发布一个含 index/manifest/JSONL 的固定版本，返回 (package_id, version, digest, shas).

    opt_records 为 None 时行为与既有单条夹具完全一致：一个 JSONL 文件一行
    episode_summary，index 只有一条记录。传入时按 ((record_type, record_id,
    episode_id), ...) 生成多条**不同**记录——每条独占一个 JSONL 文件的一行，
    由调用方显式给定 record_type/record_id，避免共用同一身份键。
    """
    path_tmp = server.root / "lineage-import"
    path_tmp.mkdir(exist_ok=True)
    js_payload = {
        "schema_version": 1,
        "episode_id": "robot/batch-online/attempt-001",
        "robot_id": "robot-007",
        "recording_status": "saved",
        "deployment_ref": {"identity_status": "not_applicable"},
    }
    if opt_recording_note is not None:
        js_payload["recording_note"] = opt_recording_note
    by_record = (json.dumps(js_payload) + "\n").encode()
    (path_tmp / "records").mkdir(exist_ok=True)
    path_records = path_tmp / "records" / "episode.jsonl"
    path_records.write_bytes(by_record)
    v_records = None
    v_extra_files = []
    if opt_records is not None:
        v_records = []
        for n_ordinal, (str_type, str_record_id, str_episode_id) in enumerate(opt_records):
            js_one = dict(js_payload)
            js_one["episode_id"] = str_episode_id
            by_one = (json.dumps(js_one) + "\n").encode()
            str_path = "records/record-%d.jsonl" % n_ordinal
            (path_tmp / "records" / ("record-%d.jsonl" % n_ordinal)).write_bytes(by_one)
            v_extra_files.append((str_path, by_one))
            v_records.append(
                {
                    "record_type": str_type,
                    "payload_schema_version": 1,
                    "record_id": str_record_id,
                    "producer": {"component": "robot_007/collector", "version": "collector-1"},
                    "occurred_at": "2026-11-11T00:00:%02dZ" % (n_ordinal + 1),
                    "event_seq": None,
                    "source": {
                        "path": str_path,
                        "sha256": _sha256(by_one),
                        "locator": {"kind": "jsonl_line", "value": 1},
                    },
                    "correction": None,
                }
            )
    js_index = {
        "schema_version": 1,
        "transfer_id": "transfer-lineage-test-001",
        "created_at": "2026-11-11T00:00:00Z",
        "records": v_records
        if v_records is not None
        else [
            {
                "record_type": "episode_summary",
                "payload_schema_version": 1,
                "record_id": "robot-007/online/attempt-001/summary/r1",
                "producer": {"component": "robot_007/collector", "version": "collector-1"},
                "occurred_at": "2026-11-11T00:00:01Z",
                "event_seq": None,
                "source": {
                    "path": "records/episode.jsonl",
                    "sha256": _sha256(by_record),
                    "locator": {"kind": "jsonl_line", "value": 1},
                },
                "correction": None,
            }
        ],
    }
    by_index = json.dumps(js_index).encode()
    path_index = path_tmp / "lineage-index.json"
    path_index.write_bytes(by_index)
    js_manifest = {
        "schema_version": 1,
        "transfer_id": "transfer-lineage-test-001",
        "created_at": "2026-11-11T00:00:00Z",
        "files": [
            {
                "path": "lineage-index.json",
                "size_bytes": len(by_index),
                "sha256": _sha256(by_index),
            },
        ]
        + (
            [
                {"path": str_path, "size_bytes": len(by_one), "sha256": _sha256(by_one)}
                for str_path, by_one in v_extra_files
            ]
            if v_extra_files
            else [
                {
                    "path": "records/episode.jsonl",
                    "size_bytes": len(by_record),
                    "sha256": _sha256(by_record),
                }
            ]
        ),
        "external_refs": [],
    }
    by_manifest = json.dumps(js_manifest).encode()
    path_manifest = path_tmp / "manifest.json"
    path_manifest.write_bytes(by_manifest)
    with StorageClient(
        server.endpoint,
        server.headers["Authorization"].split(" ", 1)[1],
        str_project=server.project,
    ) as client:
        blob_index = client.upload_file(path_index)
        blob_manifest = client.upload_file(path_manifest)
        if v_records is None:
            blob_records = client.upload_file(path_records)
            v_entries = [
                {"path": "records/episode.jsonl", "role": "raw", "blob_id": blob_records.str_blob_id}
            ]
        else:
            v_entries = []
            for str_path, _ in v_extra_files:
                blob_one = client.upload_file(path_tmp / str_path)
                v_entries.append(
                    {"path": str_path, "role": "raw", "blob_id": blob_one.str_blob_id}
                )
        pkg = client.create_package()
        ver = client.create_version(pkg.str_package_id, 0, opt_note="lineage import")
        js_pkg_manifest = build_manifest(
            v_entries
            + [
                {"path": "lineage-index.json", "role": "auxiliary", "blob_id": blob_index.str_blob_id},
                {"path": "manifest.json", "role": "auxiliary", "blob_id": blob_manifest.str_blob_id},
            ],
            opt_device="robot-lineage",
            opt_task="lineage-import",
        )
        res_manifest = client.set_manifest(
            pkg.str_package_id, ver.n_version, js_pkg_manifest
        )
        client.publish_version(
            pkg.str_package_id, ver.n_version, res_manifest.str_manifest_digest
        )
    return (
        pkg.str_package_id,
        ver.n_version,
        res_manifest.str_manifest_digest,
        _sha256(by_index),
        _sha256(by_manifest),
    )


def test_lineage_feature_toggle_is_idempotent(server):
    headers = {**server.headers, "Idempotency-Key": "lineage-feature-enable-1"}
    body = {"enabled": True, "expected_revision": 0}
    res = requests.post(
        server.endpoint + "/v1/admin/features/lineage", headers=headers, json=body, timeout=30
    )
    assert res.status_code == 200, res.text
    assert res.json() == {"enabled": True, "revision": 1}
    replay = requests.post(
        server.endpoint + "/v1/admin/features/lineage", headers=headers, json=body, timeout=30
    )
    assert replay.status_code == 200 and replay.json() == res.json(), replay.text
    conflict = requests.post(
        server.endpoint + "/v1/admin/features/lineage",
        headers=headers,
        json={"enabled": False, "expected_revision": 0},
        timeout=30,
    )
    assert conflict.status_code == 409, conflict.text
    assert conflict.json()["error"]["code"] == "idempotency_conflict"
    capability = requests.get(
        server.endpoint + "/v1/lineage/capability", headers=server.headers, timeout=30
    )
    assert capability.json()["enabled"] is True


def test_lineage_import_pipeline_http(server):
    headers = {**server.headers, "Idempotency-Key": "lineage-feature-enable-import"}
    res = requests.post(
        server.endpoint + "/v1/admin/features/lineage",
        headers=headers,
        json={"enabled": True, "expected_revision": 0},
        timeout=30,
    )
    assert res.status_code == 200, res.text
    package_id, version, manifest_digest, index_sha, manifest_sha = _publish_import_package(server)
    package_trace = requests.post(
        server.endpoint + "/v1/lineage/trace",
        headers={**server.headers, "Idempotency-Key": "lineage-trace-published-package"},
        json={
            "root": {
                "kind": "package",
                "id": package_id,
                "version": version,
                "digest": manifest_digest,
            }
        },
        timeout=60,
    )
    assert package_trace.status_code == 200, package_trace.text
    assert any(node["ref"]["kind"] == "package" for node in package_trace.json()["nodes"])

    js_create = {
        "source_ref": {
            "package_id": package_id,
            "version": version,
            "manifest_digest": manifest_digest,
        },
        "index_path": "lineage-index.json",
        "index_sha256": index_sha,
        "transfer_manifest_path": "manifest.json",
        "transfer_manifest_sha256": manifest_sha,
        "transfer_id": "transfer-lineage-test-001",
    }
    created = requests.post(
        server.endpoint + "/v1/lineage/imports",
        headers={**server.headers, "Idempotency-Key": "lineage-import-create-1"},
        json=js_create,
        timeout=60,
    )
    assert created.status_code == 202, created.text
    task = created.json()
    deadline = time.time() + 60
    while task["state"] not in ("SUCCEEDED", "PARTIAL", "FAILED", "CANCELED") and time.time() < deadline:
        time.sleep(0.3)
        polled = requests.get(
            server.endpoint + f"/v1/lineage/imports/{task['import_id']}",
            headers=server.headers,
            timeout=30,
        )
        assert polled.status_code == 200, polled.text
        task = polled.json()
    assert task["state"] == "SUCCEEDED", task
    assert task["total"] == 1 and task["processed"] == 1
    assert task["current_counts"]["accepted"] == 1
    assert task["transfer_id"] == "transfer-lineage-test-001"

    import_id = task["import_id"]
    fetched = requests.get(
        server.endpoint + f"/v1/lineage/imports/{import_id}",
        headers=server.headers,
        timeout=30,
    )
    assert fetched.status_code == 200 and fetched.json()["import_id"] == import_id
    items = requests.get(
        server.endpoint + f"/v1/lineage/imports/{import_id}/items",
        headers=server.headers,
        timeout=30,
    )
    assert items.status_code == 200, items.text
    rows = items.json()["items"]
    assert len(rows) == 1
    assert rows[0]["record_type"] == "episode_summary"
    assert rows[0]["initial_status"] == "accepted"
    assert rows[0]["record_sha256"] and rows[0]["evidence_id"]

    listed = requests.get(
        server.endpoint + "/v1/lineage/imports", headers=server.headers, timeout=30
    )
    assert listed.status_code == 200
    assert any(row["import_id"] == import_id for row in listed.json()["items"])

    trace = requests.post(
        server.endpoint + "/v1/lineage/trace",
        headers={**server.headers, "Idempotency-Key": "lineage-trace-imported-episode"},
        json={"root": {"kind": "episode", "id": "robot/batch-online/attempt-001"}},
        timeout=60,
    )
    assert trace.status_code == 200, trace.text
    page = trace.json()
    assert page["counts"]["nodes"] >= 1
    assert any(node["ref"]["kind"] == "episode" for node in page["nodes"])


def _enable_lineage(server, str_key):
    res = requests.post(
        server.endpoint + "/v1/admin/features/lineage",
        headers={**server.headers, "Idempotency-Key": str_key},
        json={"enabled": True, "expected_revision": 0},
        timeout=30,
    )
    assert res.status_code == 200, res.text


def _import_package(server, str_idempotency_key, opt_note=None):
    package_id, version, manifest_digest, index_sha, manifest_sha = _publish_import_package(
        server, opt_note
    )
    body = {
        "source_ref": {
            "package_id": package_id,
            "version": version,
            "manifest_digest": manifest_digest,
        },
        "index_path": "lineage-index.json",
        "index_sha256": index_sha,
        "transfer_manifest_path": "manifest.json",
        "transfer_manifest_sha256": manifest_sha,
        "transfer_id": "transfer-lineage-test-001",
    }
    res = requests.post(
        server.endpoint + "/v1/lineage/imports",
        headers={**server.headers, "Idempotency-Key": str_idempotency_key},
        json=body,
        timeout=60,
    )
    assert res.status_code == 202, res.text
    task = res.json()
    # 纯异步：创建只入队，轮询到终结。
    deadline = time.time() + 60
    while time.time() < deadline:
        fetched = requests.get(
            server.endpoint + f"/v1/lineage/imports/{task['import_id']}",
            headers=server.headers,
            timeout=30,
        )
        assert fetched.status_code == 200, fetched.text
        current = fetched.json()
        if current["state"] in ("SUCCEEDED", "PARTIAL", "FAILED", "CANCELED"):
            return current
        time.sleep(0.3)
    raise AssertionError(f"import task did not finish: {task['import_id']}")


def test_lineage_conflicts_and_rebuild_http(server):
    _enable_lineage(server, "lineage-feature-enable-conflicts")
    first = _import_package(server, "lineage-import-conflict-1", "first")
    assert first["state"] == "SUCCEEDED", first
    second = _import_package(server, "lineage-import-conflict-2", "second")
    assert second["state"] == "PARTIAL", second
    assert second["current_counts"]["conflict"] == 1

    conflicts = requests.get(
        server.endpoint + "/v1/lineage/conflicts?state=OPEN",
        headers=server.headers,
        timeout=30,
    )
    assert conflicts.status_code == 200, conflicts.text
    items = conflicts.json()["items"]
    assert len(items) == 1
    conflict = items[0]
    assert conflict["state"] == "OPEN" and len(conflict["variants"]) == 2

    resolved = requests.post(
        server.endpoint + f"/v1/lineage/conflicts/{conflict['conflict_id']}/resolve",
        headers={**server.headers, "Idempotency-Key": "lineage-conflict-resolve-1"},
        json={
            "expected_revision": conflict["revision"],
            "decision": "SELECT_DECLARATION",
            "selected_record_sha256": conflict["variants"][1]["record_sha256"],
            "reason": "人工确认采用第二次声明",
        },
        timeout=30,
    )
    assert resolved.status_code == 200, resolved.text
    assert resolved.json()["state"] == "RESOLVED"
    stale = requests.post(
        server.endpoint + f"/v1/lineage/conflicts/{conflict['conflict_id']}/resolve",
        headers={**server.headers, "Idempotency-Key": "lineage-conflict-resolve-2"},
        json={
            "expected_revision": conflict["revision"],
            "decision": "REJECT_ALL",
            "selected_record_sha256": None,
            "reason": "过期决定",
        },
        timeout=30,
    )
    assert stale.status_code == 409, stale.text

    rebuild = requests.post(
        server.endpoint + "/v1/admin/lineage/rebuilds",
        headers={**server.headers, "Idempotency-Key": "lineage-rebuild-http-1"},
        json={"project_id": server.project},
        timeout=60,
    )
    assert rebuild.status_code == 202, rebuild.text
    task = rebuild.json()
    assert task["kind"] == "REBUILD" and task["state"] == "COMPLETE"
    fetched = requests.get(
        server.endpoint + f"/v1/admin/lineage/rebuilds/{task['maintenance_id']}",
        headers=server.headers,
        timeout=30,
    )
    assert fetched.status_code == 200 and fetched.json()["maintenance_id"] == task["maintenance_id"]

    backfill = requests.post(
        server.endpoint + "/v1/lineage/backfills",
        headers={**server.headers, "Idempotency-Key": "lineage-backfill-http-1"},
        json={"scope": "AVAILABLE_HISTORY"},
        timeout=120,
    )
    assert backfill.status_code == 202, backfill.text
    backfill_task = backfill.json()
    assert backfill_task["kind"] == "BACKFILL"
    assert backfill_task["state"] in ("COMPLETE", "PARTIAL")
    assert backfill_task["processed"] >= 2
    backfill_fetched = requests.get(
        server.endpoint + f"/v1/lineage/backfills/{backfill_task['maintenance_id']}",
        headers=server.headers,
        timeout=30,
    )
    assert backfill_fetched.status_code == 200
    assert backfill_fetched.json()["maintenance_id"] == backfill_task["maintenance_id"]
    capability = requests.get(
        server.endpoint + "/v1/lineage/capability", headers=server.headers, timeout=30
    )
    assert capability.json()["backfill_state"] in ("COMPLETE", "PARTIAL")


def test_lineage_route_surface(server):
    """§11 路由均存在：缺对象返回业务 404/400，而不是未知路由。"""
    _enable_lineage(server, "lineage-feature-enable-routes")
    missing = "0" * 32
    get_paths = [
        "/v1/lineage/capability",
        "/v1/lineage/parsers",
        "/v1/lineage/imports",
        f"/v1/lineage/imports/{missing}",
        f"/v1/lineage/imports/{missing}/items",
        f"/v1/lineage/queries/{missing}",
        f"/v1/lineage/queries/{missing}/export?format=json",
        f"/v1/lineage/evidence/{missing}",
        "/v1/lineage/conflicts",
        f"/v1/lineage/conflicts/{missing}",
        f"/v1/lineage/backfills/{missing}",
        f"/v1/admin/lineage/rebuilds/{missing}",
    ]
    for str_path in get_paths:
        res = requests.get(server.endpoint + str_path, headers=server.headers, timeout=30)
        assert res.status_code in (200, 404), (str_path, res.status_code, res.text)
        if res.status_code == 404:
            assert res.json()["error"]["code"] == "not_found", (str_path, res.text)
    post_paths = [
        ("/v1/lineage/trace", {}),
        ("/v1/lineage/impact", {}),
        ("/v1/lineage/imports", {}),
        (f"/v1/lineage/imports/{missing}/cancel", {}),
        (f"/v1/lineage/imports/{missing}/retry", {}),
        (f"/v1/lineage/queries/{missing}/purge", {"reason": "路由探测"}),
        (f"/v1/lineage/conflicts/{missing}/resolve",
         {"expected_revision": 1, "decision": "REJECT_ALL",
          "selected_record_sha256": None, "reason": "路由探测"}),
        ("/v1/lineage/backfills", {"scope": "AVAILABLE_HISTORY"}),
        ("/v1/admin/lineage/rebuilds", {"project_id": server.project}),
    ]
    for str_path, js_body in post_paths:
        res = requests.post(
            server.endpoint + str_path,
            headers={**server.headers, "Idempotency-Key": "lineage-route-probe-" + str_path},
            json=js_body,
            timeout=30,
        )
        assert res.status_code != 405, (str_path, res.text)
        assert res.status_code < 500 or res.json().get("error", {}).get("code"), (
            str_path,
            res.status_code,
            res.text,
        )


def _stable_query_page(js_page):
    """去掉每次 GET 重新计算的动态 overlay 时间，比较固定报告正文。"""
    js_out = json.loads(json.dumps(js_page))
    js_overlay = js_out.get("availability_overlay")
    if isinstance(js_overlay, dict):
        js_overlay.pop("checked_at", None)
    return js_out


@pytest.mark.parametrize("str_path", ["/v1/lineage/trace", "/v1/lineage/impact"])
def test_lineage_query_idempotency_replay(server, str_path):
    """同一 Idempotency-Key 重放返回同一报告；跨秒也不得生成新 query_id。"""
    _enable_lineage(server, "lineage-feature-enable-idem-replay")
    package_id, version, manifest_digest, _, _ = _publish_import_package(server)
    body = {
        "root": {"kind": "package", "id": package_id, "version": version,
                 "digest": manifest_digest}
    }
    str_key = "lineage-query-idem-" + str_path.rsplit("/", 1)[-1]
    headers = {**server.headers, "Idempotency-Key": str_key}
    first = requests.post(server.endpoint + str_path, headers=headers,
                          json=body, timeout=60)
    assert first.status_code == 200, first.text
    # 旧实现把 observed_at（秒精度）纳入 query_id；强制跨过一个秒边界，
    # 使“重放时重新生成 report”的缺陷稳定暴露，而不受同秒偶然通过影响。
    n_start = time.monotonic()
    time.sleep(1.1)
    replay = requests.post(server.endpoint + str_path, headers=headers,
                           json=body, timeout=60)
    assert time.monotonic() - n_start >= 1.0
    assert replay.status_code == 200, replay.text
    assert replay.json()["query_id"] == first.json()["query_id"]
    assert replay.json() == first.json(), "同键重放必须返回原 POST 正文，含冻结 overlay"

    first_id = first.json()["query_id"]
    fetched = requests.get(
        server.endpoint + f"/v1/lineage/queries/{first_id}",
        headers=server.headers, timeout=30)
    assert fetched.status_code == 200, fetched.text
    # GET 的 overlay.checked_at 是可选动态字段；其余报告正文必须与首次 POST 一致。
    assert _stable_query_page(fetched.json()) == _stable_query_page(first.json())

    conflict = requests.post(server.endpoint + str_path, headers=headers,
                             json={"root": body["root"], "max_depth": 7}, timeout=60)
    assert conflict.status_code == 409, conflict.text
    assert conflict.json()["error"]["code"] == "idempotency_conflict"


# ---------------------------------------------------------------------------
# 两条可识别有效记录的导入回归
#
# 目的：在**现有真实 HTTP 单节点模式**下，用与既有夹具同源的写入路径发布
# 恰好两条彼此可区分、均可被接收的 JSONL 记录，然后要求任务聚合计数与
# 逐项证据**同时**成立：
#   * 任务 processed/total == 2、initial_counts.accepted == 2，且七个桶之和 == processed；
#   * /items 返回 2 项，原顺序下 index_ordinal 为 0 与 1（契约 0 基，schema
#     minimum=0；planRecord 以 nIndex 赋值），record_type/record_id 精确可辨；
#   * 逐项 initial_status/status == accepted，record_sha256/evidence_id 非空且互不相同；
#   * item 只含 import_item 契约的 11 个键（additionalProperties=false），
#     物化层临时键 ordinal/record_index 不得外泄；
#   * 每项 evidence GET 回读的 record_id/record_type/record_sha256 与该项自洽。
#
# 这两条用例锁定的是契约要求，不得改写为 xfail/skip，也不得把夹具退成单条：
#   - 异步 sweep 未把物化层 ordinal 折叠为 index_ordinal（apply 缺字段取 0），
#     曾使两项塌缩到同一 item 键、列表只剩后项，而 processed/total 仍是 2；
#   - worker 局部计数桶以 signed 0 起算、bumpCount 只累加 unsigned，
#     曾使同类状态每次被重置为 1，聚合与逐项列表因此各自失守。
# ---------------------------------------------------------------------------

k_two_records = [
    # (record_type, record_id, episode_id)；record_id 精确可辨，episode 互不相同。
    (
        "episode_summary",
        "robot-007/two-record/attempt-001/summary/ordinal-0",
        "robot/two-record/attempt-001/first",
    ),
    (
        "episode_summary",
        "robot-007/two-record/attempt-001/summary/ordinal-1",
        "robot/two-record/attempt-001/second",
    ),
]

# docs/contracts/lineage-v1.schema.json $defs.import_item 的 allowed 键
# （additionalProperties=false，required 即这 11 个）。
k_import_item_keys = frozenset(
    {
        "import_id",
        "index_ordinal",
        "record_type",
        "record_id",
        "initial_status",
        "status",
        "reason_code",
        "record_sha256",
        "evidence_id",
        "registration_seq",
        "revision",
    }
)


def _wait_import(server, str_idempotency_key):
    """走既有纯异步路径创建导入并轮询到终结，返回终结任务体。"""
    package_id, version, manifest_digest, index_sha, manifest_sha = _publish_import_package(
        server, opt_records=k_two_records
    )
    body = {
        "source_ref": {
            "package_id": package_id,
            "version": version,
            "manifest_digest": manifest_digest,
        },
        "index_path": "lineage-index.json",
        "index_sha256": index_sha,
        "transfer_manifest_path": "manifest.json",
        "transfer_manifest_sha256": manifest_sha,
        "transfer_id": "transfer-lineage-test-001",
    }
    res = requests.post(
        server.endpoint + "/v1/lineage/imports",
        headers={**server.headers, "Idempotency-Key": str_idempotency_key},
        json=body,
        timeout=60,
    )
    assert res.status_code == 202, res.text
    task = res.json()
    deadline = time.time() + 60
    while time.time() < deadline:
        fetched = requests.get(
            server.endpoint + f"/v1/lineage/imports/{task['import_id']}",
            headers=server.headers,
            timeout=30,
        )
        assert fetched.status_code == 200, fetched.text
        current = fetched.json()
        if current["state"] in ("SUCCEEDED", "PARTIAL", "FAILED", "CANCELED"):
            return current
        time.sleep(0.3)
    raise AssertionError(f"import task did not finish: {task['import_id']}")


def test_lineage_two_records_aggregate_http(server):
    """两条可识别有效记录：任务计数必须为 2/2 且 initial_counts == accepted 2。

    该聚合曾因 worker 局部计数桶被初始化成 signed 0、而 bumpCount 只累加
    unsigned 值，导致同类状态每次被重置为 1（两条记录仍只报 accepted 1）。
    本用例与逐项用例分开，使“计数错”与“列表塌缩”两类缺陷互不吸收。
    """
    _enable_lineage(server, "lineage-feature-enable-two-records-aggregate")
    task = _wait_import(server, "lineage-import-two-records-aggregate-1")
    assert task["state"] == "SUCCEEDED", task
    assert task["total"] == 2, task
    assert task["processed"] == 2, task
    assert task["initial_counts"]["accepted"] == 2, task
    assert task["current_counts"]["accepted"] == 2, task
    # 七个桶的总和必须与 processed 一致：既不多算也不静默丢失。
    assert sum(task["initial_counts"].values()) == task["processed"], task
    assert sum(task["current_counts"].values()) == task["processed"], task
    assert task["transfer_id"] == "transfer-lineage-test-001"


def test_lineage_two_records_items_http(server):
    """两条可识别有效记录：/items 必须返回 2 项，ordinal 0/1 且逐项证据精确。

    这是对真实缺陷的显式回归：异步 sweep 曾未把物化层的 ordinal 折叠为
    index_ordinal，finish apply 又对缺字段取 0，使两项塌缩到同一 item 键，
    列表只剩后项（processed/total 仍为 2）。要求两条记录**同时**可见、可辨、
    各有独立证据。不得以 xfail/skip 或改夹具为单条来规避。
    """
    _enable_lineage(server, "lineage-feature-enable-two-records-items")
    task = _wait_import(server, "lineage-import-two-records-items-1")
    assert task["state"] == "SUCCEEDED", task
    assert task["processed"] == 2 and task["total"] == 2, task
    import_id = task["import_id"]
    res_items = requests.get(
        server.endpoint + f"/v1/lineage/imports/{import_id}/items",
        headers=server.headers,
        timeout=30,
    )
    assert res_items.status_code == 200, res_items.text
    rows = res_items.json()["items"]
    # 先定格条数，再按服务端原顺序逐条比对：不排序，避免用顺序掩盖塌缩。
    assert len(rows) == 2, rows
    assert [row["index_ordinal"] for row in rows] == [0, 1], rows
    assert [(row["record_type"], row["record_id"]) for row in rows] == [
        (str_type, str_record_id) for str_type, str_record_id, _ in k_two_records
    ], rows
    # import_item 契约 additionalProperties=false：物化层临时键不得外泄。
    for row in rows:
        assert row["import_id"] == import_id, row
        assert row["initial_status"] == "accepted", row
        assert row["status"] == "accepted", row
        assert row["record_sha256"], row
        assert row["evidence_id"], row
        assert "ordinal" not in row, row
        assert "record_index" not in row, row
        assert set(row) <= set(k_import_item_keys), sorted(set(row) - set(k_import_item_keys))
    assert rows[0]["record_sha256"] != rows[1]["record_sha256"], rows
    assert rows[0]["evidence_id"] != rows[1]["evidence_id"], rows
    # 逐项证据回读：evidence GET 必须与该项的 record_id/record_sha256 自洽。
    for row in rows:
        evidence = requests.get(
            server.endpoint + f"/v1/lineage/evidence/{row['evidence_id']}",
            headers=server.headers,
            timeout=30,
        )
        assert evidence.status_code == 200, evidence.text
        js_evidence = evidence.json()
        assert js_evidence["evidence_id"] == row["evidence_id"], js_evidence
        assert js_evidence["record_id"] == row["record_id"], js_evidence
        assert js_evidence["record_type"] == row["record_type"], js_evidence
        assert js_evidence["record_sha256"] == row["record_sha256"], js_evidence
