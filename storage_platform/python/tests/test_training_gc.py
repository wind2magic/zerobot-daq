"""Training references under real GC and local three-process recovery."""
from __future__ import annotations

from concurrent.futures import ThreadPoolExecutor
import hashlib
import json
import shutil
import threading
import types
import uuid

import pytest
import requests
import sp_server
import cluster_membership_smoke as smoke
from sp_client.client import StorageClient
from sp_client.manifest import build_manifest
from test_cluster_fault_history import (
    _PartitionCluster, _read_after_rejoin, _request_with_read_barrier_retry, _wait,
)
from test_quality_workflow import (
    _complete_qc, _evidence, _flow, _login, _request, _review, _source, _submit,
    k_password,
)
from test_training_invariants import _freeze


k_training_cluster_attempts = 3


def _bind_collision(cluster):
    """只认本用例拥有的进程写出的 bind 失败；任一其它启动失败即不可重试。"""
    b_found = False
    for node in smoke.k_nodes:
        proc = cluster.m_map_proc.get(node)
        if proc is None:
            return False
        if proc.poll() is None:
            continue
        v_failures = [event for event in cluster.log_events(node)
                      if event.get("event") == "server.start_failed"]
        if not v_failures or any("address already in use" not in
                                 str(event.get("error", "")).lower() for event in v_failures):
            return False
        b_found = True
    return b_found


def _start_training_cluster(path_root, map_extra):
    """有界整组启动；仅在自有进程日志确认端口占用后换新根和端口重建。"""
    for attempt in range(1, k_training_cluster_attempts + 1):
        str_name = "training-cluster" if attempt == 1 else \
            f"training-cluster-retry-{attempt}"
        cluster = _PartitionCluster(path_root / str_name, map_extra)
        try:
            cluster.bootstrap_all()
            # Bootstrap identical account state before any node starts its Raft log.
            seed = cluster.m_map_root[smoke.k_nodes[0]]
            str_admin = sp_server.bootstrap_user(
                "flow-admin", k_password, [(smoke.k_project, True)], seed, b_admin=True)
            for node in smoke.k_nodes[1:]:
                shutil.copytree(seed, cluster.m_map_root[node], dirs_exist_ok=True)
            cluster.start_all()
            if cluster.wait_ready(smoke.k_nodes) and all(cluster.alive(node) for node in smoke.k_nodes):
                return cluster, str_admin
            if not _bind_collision(cluster):
                raise AssertionError(
                    f"training cluster failed without a bind collision; logs: {path_root / str_name}")
        except BaseException:
            cluster.close()
            raise
        # 整组关闭后保留原根与 crash 日志；下一次使用全新根和动态端口。
        cluster.close()
    raise AssertionError(
        f"training cluster bind collision persisted after {k_training_cluster_attempts} attempts; logs: {path_root}")


@pytest.fixture
def training_cluster(tmp_path):
    cluster, admin = _start_training_cluster(tmp_path, {
        "GC_GRACE_SECONDS": "2", "EXPIRE_SWEEP_SECONDS": "1",
        "VERSION_RETENTION_SECONDS": "2", "SNAPSHOT_THRESHOLD": "100",
        "SNAPSHOT_MIN_INTERVAL_MS": "1000", "METRICS_REFRESH_SECONDS": "1",
        "WEB_LOGIN_RATE_LIMIT": "1000/min",
    })
    evidence = {"complete": False, "history": []}
    try:
        leader = cluster.wait_leader(smoke.k_nodes)
        assert leader is not None
        server = types.SimpleNamespace(
            root=tmp_path, endpoint=cluster.http_url(leader, ""), project=smoke.k_project,
            admin=admin, cluster=cluster, leader=leader, evidence=evidence)
        server.headers = _login(server, "flow-admin")
        _request(server, "POST", "/v1/admin/features/quality-workflow", {})
        labels = _request(server, "PUT", "/v1/annotation-labels", {
            "expected_revision": 0,
            "labels": [{"name": "grasp", "color": "#123456", "active": True}],
        }).json()
        server.label = labels["labels"][0]["label_id"]
        _request(server, "POST", "/v1/admin/quality/config",
                 {"config": {"purge_retention_days": 0}})
        yield server
    finally:
        cluster.close()
        (tmp_path / "training-gc.json").write_text(json.dumps(evidence, indent=2) + "\n")


def _members(server):
    members = []
    for index in range(3):
        package, _ = _source(server)
        _submit(server, package)
        _complete_qc(server, package)
        _review(server, package, "ACCEPT")
        _evidence(server, package, f"batch-{index}")
        members.append({"package_id": package, "episode_index": 0})
    return members


def _draft(server, members):
    return _request(server, "POST", "/v1/training/snapshots",
                    {"name": "concurrent GC", "members": members}).json()


def _race(server, operations):
    barrier = threading.Barrier(len(operations))

    def send(operation):
        method, path, body = operation
        barrier.wait(timeout=10)
        res = requests.request(method, server.endpoint + path, json=body,
            headers={**server.headers, "Idempotency-Key": uuid.uuid4().hex}, timeout=60)
        return {"method": method, "path": path, "status": res.status_code,
                "body": res.json() if res.content else None}

    with ThreadPoolExecutor(max_workers=len(operations)) as pool:
        results = list(pool.map(send, operations))
    server.evidence["history"].extend(results)
    return results


def _orphan(server):
    payload = ("gc-victim-" + uuid.uuid4().hex).encode() * 128
    path = server.root / (uuid.uuid4().hex + ".bin")
    path.write_bytes(payload)
    with StorageClient(server.endpoint, server.headers["Authorization"].split(" ", 1)[1],
                       str_project=server.project) as client:
        blob = client.upload_file(path)
        package = client.create_package()
        version = client.create_version(package.str_package_id, 0)
        manifest = client.set_manifest(package.str_package_id, version.n_version, build_manifest([
            {"path": "victim.bin", "role": "raw", "blob_id": blob.str_blob_id}]))
        client.publish_version(package.str_package_id, version.n_version, manifest.str_manifest_digest)
    digest = hashlib.sha256(payload).hexdigest()
    cluster = server.cluster
    paths = [cluster.m_map_root[node] / "chunks" / digest[:2] / digest[2:4] / (digest + ".chunk")
             for node in smoke.k_nodes]
    _wait(lambda: all(path.is_file() for path in paths), "victim not replicated", [])
    return f"/v1/packages/{package.str_package_id}/versions/{version.n_version}", paths


def _collect(server, paths):
    _wait(lambda: all(not path.exists() for path in paths),
          "real GC did not remove deleted-version chunks", server.evidence["history"])
    server.evidence.setdefault("garbage_collected", []).append(paths[0].name)


def _audit(server, frozen, exported):
    files = exported["files"]
    for line in files["checksums.sha256"].splitlines():
        digest, path = line.split("  ", 1)
        assert hashlib.sha256(files[path].encode()).hexdigest() == digest
    manifests = [json.loads(value) for path, value in files.items()
                 if path.startswith("manifests/")]
    assert manifests
    for node in smoke.k_nodes:
        endpoint = server.cluster.http_url(node, "")
        res = _read_after_rejoin(endpoint + f"/v1/training/snapshots/{frozen['snapshot_id']}/export",
                                 server.headers)
        assert res.status_code == 200, res.text
        assert res.json()["files"] == files
        checked = set()
        for manifest in manifests:
            for entry in manifest["manifest"]["entries"]:
                if entry["blob_id"] in checked:
                    continue
                checked.add(entry["blob_id"])
                res = _read_after_rejoin(endpoint + "/v1/blobs/" + entry["blob_id"], server.headers)
                assert res.status_code == 200, (node, entry["path"], res.status_code, res.text)
                assert len(res.content) == entry["size"]
                assert hashlib.sha256(res.content).hexdigest() == entry["sha256"]
                for chunk in entry["chunks"]:
                    digest = chunk["chunk_id"]
                    path = server.cluster.m_map_root[node] / "chunks" / digest[:2] / digest[2:4] / (digest + ".chunk")
                    assert path.is_file(), (node, entry["path"], path)
                    assert hashlib.sha256(path.read_bytes()).hexdigest() == digest
        server.evidence.setdefault("audits", []).append({"node": node, "blobs": len(checked)})


@pytest.mark.parametrize("reference", ["annotation", "raw", "qc"])
@pytest.mark.parametrize("protected", [False, True], ids=["unpinned", "shared-pin"])
def test_freeze_delete_race_with_real_gc(training_cluster, reference, protected):
    server = training_cluster
    members = _members(server)
    if protected:
        _freeze(server, members)
    flow = _flow(server, members[0]["package_id"])
    if reference == "annotation":
        package, version = members[0]["package_id"], flow["annotation_version"]
    elif reference == "qc":
        package, version = flow["qc_ref"]["package_id"], flow["qc_ref"]["version"]
    else:
        derived = _request(server, "GET",
            f"/v1/packages/{members[0]['package_id']}/versions/{flow['annotation_version']}").json()
        package, version = derived["source"]["package_id"], derived["source"]["version"]
    version_path = f"/v1/packages/{package}/versions/{version}"
    draft = _draft(server, members)
    victim, paths = _orphan(server)
    results = _race(server, [
        ("POST", f"/v1/training/snapshots/{draft['snapshot_id']}/freeze",
         {"expected_revision": draft["revision"]}),
        ("DELETE", version_path, None), ("DELETE", victim, None),
    ])
    freeze, deletion, gc_delete = results
    assert gc_delete["status"] == 204, results
    _collect(server, paths)
    if freeze["status"] == 200:
        assert deletion["status"] == 409, results
        codes = {"referenced_by_training_snapshot"}
        if not protected and reference in {"annotation", "qc"}:
            # Delete may reach apply before freeze pins the version. The active flow
            # already protects the current annotation and report in that ordering.
            codes.add("referenced_by_quality_flow")
        assert deletion["body"]["error"]["code"] in codes, results
        exported = _request(server, "GET",
            f"/v1/training/snapshots/{draft['snapshot_id']}/export").json()
        _audit(server, freeze["body"], exported)
    else:
        assert not protected and reference == "raw", results
        assert deletion["status"] == 204, results
        assert freeze["status"] == 409, results
        assert freeze["body"]["error"]["code"] == "source_unavailable", results
        current = _request(server, "GET", f"/v1/training/snapshots/{draft['snapshot_id']}").json()
        assert current["state"] == "DRAFT" and current["revision"] == draft["revision"]
        # A failed freeze must not leak pins on any surviving source version.
        package_surviving = members[1]["package_id"]
        version_surviving = _flow(server, package_surviving)["annotation_version"]
        _submit(server, package_surviving, "supersede the surviving annotation")
        assert _flow(server, package_surviving)["annotation_version"] > version_surviving
        _request(server, "DELETE",
            f"/v1/packages/{package_surviving}/versions/{version_surviving}", n_expected=204)
    server.evidence["complete"] = True


def test_pin_handoff_survives_gc_failover_and_remote_snapshot(training_cluster):
    server = training_cluster
    members = _members(server)
    first, _ = _freeze(server, members)
    draft = _draft(server, list(reversed(members)))
    _request(server, "POST", f"/v1/training/snapshots/{first['snapshot_id']}/withdraw",
             {"expected_revision": first["revision"], "reason": "replace delivery"})
    victim, paths = _orphan(server)
    results = _race(server, [
        ("POST", f"/v1/training/snapshots/{first['snapshot_id']}/purge", {}),
        ("POST", f"/v1/training/snapshots/{draft['snapshot_id']}/freeze",
         {"expected_revision": draft["revision"]}),
        ("DELETE", victim, None),
    ])
    assert [item["status"] for item in results] == [200, 200, 204], results
    frozen = results[1]["body"]
    exported = _request(server, "GET", f"/v1/training/snapshots/{draft['snapshot_id']}/export").json()
    _collect(server, paths)
    _audit(server, frozen, exported)
    for reference in frozen["references"]:
        _request(server, "DELETE",
            f"/v1/packages/{reference['package_id']}/versions/{reference['version']}", n_expected=409)
    cluster = server.cluster
    old_leader = server.leader
    cluster.isolate(old_leader)
    majority = [node for node in smoke.k_nodes if node != old_leader]
    new_leader = cluster.wait_leader(majority)
    assert new_leader is not None and new_leader != old_leader
    server.endpoint = cluster.http_url(new_leader, "")
    blocked = requests.post(server.endpoint + "/v1/packages", json={},
        headers={**server.headers, "Idempotency-Key": uuid.uuid4().hex}, timeout=10)
    assert blocked.status_code == 503, blocked.text
    assert blocked.json()["error"]["code"] == "database_unavailable"
    assert any(event.get("event") == "engine.command_version_rejected"
               and event.get("command_version") == 7
               for event in cluster.log_events(new_leader))
    server.evidence["session_capability_gate"] = {"status": blocked.status_code,
        "body": blocked.json(), "command_version": 7}
    # Session-authorized mutations require cv=7 support from every member.
    # The existing project-token path can still advance the majority log.
    for _ in range(120):
        def request(timeout):
            return requests.post(server.endpoint + "/v1/packages", json={},
                headers={"Authorization": f"Bearer {smoke.k_token}",
                         "Idempotency-Key": key}, timeout=min(10, timeout))
        key = uuid.uuid4().hex
        res = _request_with_read_barrier_retry(request, lambda res: server.evidence["history"].append(
            {"phase": "compaction", "status": res.status_code, "body": res.json()}))
        assert res.status_code == 201, res.text
    _wait(lambda: any(event.get("event") in ("engine.raft_snapshot", "engine.raft_snapshot_file")
                     for event in cluster.log_events(new_leader)),
          "majority did not compact log", [])
    cluster.stop(old_leader)
    cluster.heal()
    cluster.start(old_leader)
    assert cluster.wait_ready(smoke.k_nodes)
    def transfers():
        return [event for node in majority for event in cluster.log_events(node)
                if event.get("event") == "engine.raft_snapshot_installed_remote"
                and event.get("peer") == old_leader and event.get("snapshot_index", 0) >= 100]
    _wait(lambda: bool(transfers()), "receiver did not install remote snapshot", [])
    server.evidence["snapshot_transfer"] = transfers()
    _audit(server, frozen, exported)
    for reference in frozen["references"]:
        _request(server, "DELETE",
            f"/v1/packages/{reference['package_id']}/versions/{reference['version']}", n_expected=409)
    server.evidence.update(complete=True, old_leader=old_leader, new_leader=new_leader)
