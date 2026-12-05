"""Local three-process fault history; this does not certify cross-host RPO/RTO."""
from __future__ import annotations

from concurrent.futures import ThreadPoolExecutor
import hashlib
import json
import select
import socket
import socketserver
import threading
import time
import uuid

import pytest
import requests
import sp_server
import cluster_membership_smoke as smoke

sp_server.server_bin_or_skip()
smoke.node_rpc_or_skip()

k_package_commit_unconfirmed = "元数据未提交，写入未达多数派"
k_package_create_attempts = 3
k_package_stage_retries = 120


class _RpcProxy:
    def __init__(self, n_target):
        self.m_n_target = n_target
        self.m_blocked = threading.Event()
        self.m_lock = threading.Lock()
        self.m_set_sockets = set()
        self.m_d_delay = 0.0
        owner = self

        class Handler(socketserver.BaseRequestHandler):
            def handle(self):
                if owner.m_blocked.is_set():
                    return
                try:
                    with socket.create_connection(("127.0.0.1", owner.m_n_target), timeout=2) as upstream:
                        sockets = (self.request, upstream)
                        with owner.m_lock:
                            owner.m_set_sockets.update(sockets)
                        try:
                            while not owner.m_blocked.is_set():
                                readable, _, _ = select.select(sockets, (), (), 0.1)
                                for source in readable:
                                    payload = source.recv(65536)
                                    if not payload:
                                        return
                                    if owner.m_d_delay:
                                        time.sleep(owner.m_d_delay)
                                    (upstream if source is self.request else self.request).sendall(payload)
                        finally:
                            with owner.m_lock:
                                owner.m_set_sockets.difference_update(sockets)
                except OSError:
                    # Closing established streams is the intentional partition mechanism.
                    return

        class Server(socketserver.ThreadingTCPServer):
            daemon_threads = True
            allow_reuse_address = True

        self.m_server = Server(("127.0.0.1", 0), Handler)
        self.m_n_port = self.m_server.server_address[1]
        self.m_thread = threading.Thread(target=self.m_server.serve_forever, daemon=True)
        self.m_thread.start()

    def block(self):
        self.m_blocked.set()
        with self.m_lock:
            for sock in list(self.m_set_sockets):
                try:
                    sock.shutdown(socket.SHUT_RDWR)
                except OSError:
                    pass

    def close(self):
        self.block()
        self.m_server.shutdown()
        self.m_server.server_close()
        self.m_thread.join(timeout=3)


class _PartitionCluster(smoke.Cluster):
    def __init__(self, path_root, map_extra=None):
        super().__init__(path_root, sp_server.server_bin(),
                         {"GC_GRACE_SECONDS": "3600", "EXPIRE_SWEEP_SECONDS": "2", **(map_extra or {})})
        self.m_map_proxy = {(source, target): _RpcProxy(self.m_map_rpc[target])
                            for source in smoke.k_nodes for target in smoke.k_nodes if source != target}
        self.m_str_starting = ""

    def start(self, str_node):
        self.m_str_starting = str_node
        super().start(str_node)

    def _endpoints(self):
        return ",".join(f"{target}=127.0.0.1:{self.m_map_rpc[target] if target == self.m_str_starting else self.m_map_proxy[self.m_str_starting, target].m_n_port}"
                        for target in smoke.k_nodes)

    def isolate(self, str_node):
        for (source, target), proxy in self.m_map_proxy.items():
            if str_node in (source, target):
                proxy.block()
            else:
                proxy.m_d_delay = 0.01

    def heal(self):
        for proxy in self.m_map_proxy.values():
            proxy.m_d_delay = 0.0
            proxy.m_blocked.clear()

    def close(self):
        self.stop_all()
        for proxy in self.m_map_proxy.values():
            proxy.close()


def _wait(predicate, str_description, v_errors, d_timeout=60):
    deadline = time.monotonic() + d_timeout
    while time.monotonic() < deadline:
        if predicate():
            return
        time.sleep(0.1)
    raise AssertionError(str_description + ": " + repr(v_errors[-5:]))


def _read_after_rejoin(str_url, h_auth, d_timeout=30):
    """A rejoined node may fail freshness checks until it catches up; never retry bad data."""
    deadline = time.monotonic() + d_timeout
    str_last = "no response"
    while time.monotonic() < deadline:
        try:
            res = requests.get(str_url, headers=h_auth, timeout=3)
        except (requests.ConnectionError, requests.Timeout) as err:
            str_last = str(err)
        else:
            if res.status_code != 503:
                return res
            if res.json().get("error", {}).get("code") not in ("service_unavailable", "database_unavailable"):
                return res
            str_last = res.text
        time.sleep(0.1)
    raise AssertionError(f"rejoined read did not become available: {str_url}: {str_last}")


def _request_with_read_barrier_retry(request, observe, d_timeout=5.0):
    """Recover from a bounded post-election ReadIndex rejection; keep all attempts.

    This is only for the package writes used to advance log compaction after a
    deliberate partition. Publication races and performance probes stay fail-fast.
    Other 503 classes, transport failures, conflicts and corrupt responses fail as-is.
    """
    deadline = time.monotonic() + d_timeout
    last = "no response"
    while True:
        remaining = deadline - time.monotonic()
        if remaining <= 0:
            raise AssertionError("post-failover read barrier did not recover: " + last)
        res = request(remaining)
        observe(res)
        if res.status_code != 503:
            return res
        try:
            error = res.json().get("error", {})
        except (ValueError, AttributeError):
            return res
        if (error.get("code") != "service_unavailable" or
                error.get("message") != "元数据未跟上 Leader，请重试"):
            return res
        last = res.text
        time.sleep(min(0.1, max(0.0, deadline - time.monotonic())))


def _is_unconfirmed_package_commit(res):
    """只认 createPackage 的确定提交未确认 503；其它拒绝一律不外溢重试。"""
    if res.status_code != 503:
        return False
    try:
        error = res.json().get("error", {})
    except (ValueError, AttributeError):
        return False
    return (error.get("code") == "database_unavailable" and
            error.get("message") == k_package_commit_unconfirmed)


def _request_with_package_commit_retry(request, observe, budget=None,
                                       n_max_attempts=k_package_create_attempts):
    """仅对精确的 createPackage 提交未确认 503 做有界同键同体重试。

    `request(timeout)` 由调用方绑定同一 Idempotency-Key 与请求体；
    `observe(res, attempt)` 记录每次完整响应。读屏障恢复规则保持不变。
    """
    last = None
    for attempt in range(1, n_max_attempts + 1):
        last = _request_with_read_barrier_retry(
            request, lambda res: observe(res, attempt))
        if not _is_unconfirmed_package_commit(last):
            return last
        if attempt >= n_max_attempts:
            return last
        if budget is not None:
            if budget.get("remaining", 0) <= 0:
                return last
            budget["remaining"] -= 1
        time.sleep(0.05)
    return last


def _response(n_status, str_code=""):
    res = requests.Response()
    res.status_code = n_status
    res._content = json.dumps({"error": {"code": str_code}}).encode()
    return res


def test_rejoined_read_waits_for_freshness(monkeypatch):
    v_results = [_response(503, "service_unavailable"), _response(200)]
    monkeypatch.setattr(requests, "get", lambda *args, **kwargs: v_results.pop(0))
    monkeypatch.setattr(time, "sleep", lambda _: None)
    assert _read_after_rejoin("http://unused/read", {}).status_code == 200
    assert not v_results


@pytest.mark.parametrize("n_status,str_code", [(404, "not_found"), (503, "node_not_member")])
def test_rejoined_read_preserves_nontransient_errors(monkeypatch, n_status, str_code):
    v_results = [_response(n_status, str_code), _response(200)]
    monkeypatch.setattr(requests, "get", lambda *args, **kwargs: v_results.pop(0))
    assert _read_after_rejoin("http://unused/read", {}).status_code == n_status
    assert len(v_results) == 1


def test_rejoined_read_has_bounded_wait(monkeypatch):
    ticks = iter([0, 0, 2])
    monkeypatch.setattr(time, "monotonic", lambda: next(ticks))
    monkeypatch.setattr(time, "sleep", lambda _: None)
    monkeypatch.setattr(requests, "get", lambda *args, **kwargs: _response(503, "service_unavailable"))
    with pytest.raises(AssertionError, match="rejoined read did not become available"):
        _read_after_rejoin("http://unused/read", {}, d_timeout=1)


def test_read_barrier_retry_recovers_and_keeps_all_responses():
    first = _response(503, "service_unavailable")
    first._content = json.dumps({"error": {"code": "service_unavailable",
        "message": "元数据未跟上 Leader，请重试"}}).encode()
    success = _response(201)
    responses = iter([first, success])
    observed = []
    result = _request_with_read_barrier_retry(lambda timeout: next(responses), observed.append)
    assert result is success
    assert observed == [first, success]


@pytest.mark.parametrize("status,code,message", [
    (503, "database_unavailable", "元数据未跟上 Leader，请重试"),
    (503, "service_unavailable", "capacity overloaded"),
    (409, "version_conflict", "元数据未跟上 Leader，请重试"),
    (403, "forbidden", "元数据未跟上 Leader，请重试"),
])
def test_read_barrier_retry_never_masks_other_rejections(status, code, message):
    response = _response(status, code)
    response._content = json.dumps({"error": {"code": code, "message": message}}).encode()
    observed = []
    assert _request_with_read_barrier_retry(lambda timeout: response, observed.append) is response
    assert observed == [response]


def test_read_barrier_retry_fails_when_budget_is_exhausted(monkeypatch):
    clock = [0.0]
    monkeypatch.setattr(time, "monotonic", lambda: clock[0])
    monkeypatch.setattr(time, "sleep", lambda seconds: clock.__setitem__(0, clock[0] + seconds))
    response = _response(503, "service_unavailable")
    response._content = json.dumps({"error": {"code": "service_unavailable",
        "message": "元数据未跟上 Leader，请重试"}}).encode()
    observed = []
    with pytest.raises(AssertionError, match="read barrier did not recover"):
        _request_with_read_barrier_retry(lambda timeout: response, observed.append, d_timeout=0.2)
    assert len(observed) == 2


def _error_response(n_status, str_code, str_message):
    res = _response(n_status, str_code)
    res._content = json.dumps(
        {"error": {"code": str_code, "message": str_message}}).encode()
    return res


@pytest.mark.parametrize("status,code,message,retryable", [
    (503, "database_unavailable", k_package_commit_unconfirmed, True),
    (503, "database_unavailable", "other commit failure", False),
    (503, "service_unavailable", k_package_commit_unconfirmed, False),
    (503, "lineage_disabled", k_package_commit_unconfirmed, False),
    (409, "database_unavailable", k_package_commit_unconfirmed, False),
])
def test_package_commit_retry_filters_exact_unconfirmed_503(
        status, code, message, retryable):
    first = _error_response(status, code, message)
    success = _response(201)
    responses = iter([first, success])
    observed = []
    result = _request_with_package_commit_retry(
        lambda timeout: next(responses), lambda res, attempt: observed.append((attempt, res)))
    assert result is (success if retryable else first)
    assert len(observed) == (2 if retryable else 1)


def test_package_commit_retry_keeps_key_and_attempt_ordinals():
    keys = []
    first = _error_response(503, "database_unavailable", k_package_commit_unconfirmed)
    success = _response(201)
    responses = iter([first, success])
    observed = []

    def request(timeout):
        keys.append("package-create-key")
        return next(responses)

    def observe(res, attempt):
        observed.append((attempt, res.status_code))

    result = _request_with_package_commit_retry(request, observe)
    assert result is success
    assert keys == ["package-create-key", "package-create-key"]
    assert observed == [(1, 503), (2, 201)]


def test_package_commit_retry_stops_at_budget():
    response = _error_response(503, "database_unavailable", k_package_commit_unconfirmed)
    observed = []
    budget = {"remaining": 0}
    result = _request_with_package_commit_retry(
        lambda timeout: response, lambda res, attempt: observed.append((attempt, res)),
        budget=budget)
    assert result is response
    assert len(observed) == 1
    assert budget["remaining"] == 0


def test_package_commit_retry_per_operation_is_bounded():
    response = _error_response(503, "database_unavailable", k_package_commit_unconfirmed)
    observed = []
    result = _request_with_package_commit_retry(
        lambda timeout: response, lambda res, attempt: observed.append((attempt, res)),
        n_max_attempts=2)
    assert result is response
    assert [attempt for attempt, _ in observed] == [1, 2]


def test_acknowledged_writes_survive_partition_delay_and_rejoin(tmp_path):
    n_part_size = 1 << 20
    cluster = _PartitionCluster(tmp_path / "fault-history", {
        "PART_SIZE": str(n_part_size), "MAX_FILE_SIZE": str(64 << 20),
    })
    stop = threading.Event()
    lock = threading.Lock()
    v_history = []
    v_errors = []
    map_phase = {"name": "baseline", "targets": []}
    map_published = {}
    map_completed = {}
    map_blocked = {}
    v_integrity_errors = []
    complete = False
    worker = None
    h_auth = {"Authorization": f"Bearer {smoke.k_token}"}

    def remember(js_event):
        with lock:
            v_history.append(js_event)

    def write_loop():
        while not stop.is_set():
            with lock:
                str_phase = map_phase["name"]
                str_node = map_phase["targets"][0]
            str_key = uuid.uuid4().hex
            seed = (str_phase + str_key).encode()
            n_size = 2 * n_part_size + 17
            by_payload = (seed * ((n_size + len(seed) - 1) // len(seed)))[:n_size]
            try:
                def call(str_method, str_path, js_body=None, n_status=200):
                    res = requests.request(str_method, cluster.http_url(str_node, str_path),
                                           headers={**h_auth, "Idempotency-Key": uuid.uuid4().hex},
                                           json=js_body, timeout=3)
                    assert res.status_code == n_status, (str_method, str_path, res.status_code, res.text)
                    return res.json()

                js_upload = call("POST", "/v1/uploads", {"size": len(by_payload),
                    "sha256": hashlib.sha256(by_payload).hexdigest()}, 201)
                str_upload = js_upload["upload_id"]
                for n_part, n_offset in enumerate(range(0, len(by_payload), n_part_size)):
                    by_part = by_payload[n_offset:n_offset + n_part_size]
                    res_part = requests.put(cluster.http_url(str_node, f"/v1/uploads/{str_upload}/parts/{n_part}"),
                        headers={**h_auth, "X-Content-SHA256": hashlib.sha256(by_part).hexdigest()},
                        data=by_part, timeout=10)
                    assert res_part.status_code == 200, res_part.text
                js_blob = call("POST", f"/v1/uploads/{str_upload}/complete", {})
                if (not isinstance(js_blob.get("blob_id"), str) or not js_blob["blob_id"]
                        or js_blob.get("size") != len(by_payload)
                        or js_blob.get("sha256") != hashlib.sha256(by_payload).hexdigest()):
                    v_integrity_errors.append(js_blob)
                    raise AssertionError("malformed upload acknowledgement: " + repr(js_blob))
                str_blob = js_blob["blob_id"]
                remember({"kind": "blob", "blob_id": str_blob, "bytes": by_payload,
                          "parts": 3, "phase": str_phase})
                with lock:
                    map_completed[str_phase] = map_completed.get(str_phase, 0) + 1
                js_package = call("POST", "/v1/packages", {}, 201)
                str_package = js_package["package_id"]
                remember({"kind": "package", "package_id": str_package})
                js_version = call("POST", f"/v1/packages/{str_package}/versions", {"expected_parent_version": 0}, 201)
                n_version = js_version["version"]
                str_path = f"/v1/packages/{str_package}/versions/{n_version}"
                remember({"kind": "version", "path": str_path})
                js_manifest = call("PUT", str_path + "/manifest",
                    {"metadata": {}, "entries": [{"path": "raw/data.bin", "role": "raw", "blob_id": str_blob}]})
                str_digest = js_manifest["manifest_digest"]
                remember({"kind": "manifest", "path": str_path, "digest": str_digest})
                res_publish = requests.post(cluster.http_url(str_node, str_path + "/publish"),
                    headers={**h_auth, "Idempotency-Key": uuid.uuid4().hex},
                    json={"manifest_digest": str_digest}, timeout=3)
                if str_phase == "partition" and res_publish.status_code == 503:
                    # cv=6 requires every voter/learner to report support. An unreachable
                    # voter intentionally blocks publication, while baseline uploads continue.
                    assert res_publish.json()["error"]["code"] == "database_unavailable"
                    js_draft = call("GET", str_path)
                    assert js_draft["state"] == "DRAFT"
                    assert js_draft["manifest_digest"] == str_digest
                    remember({"kind": "publish-blocked", "path": str_path, "digest": str_digest})
                    with lock:
                        map_blocked[str_phase] = map_blocked.get(str_phase, 0) + 1
                    continue
                assert res_publish.status_code == 200, (res_publish.status_code, res_publish.text)
                remember({"kind": "published", "path": str_path, "digest": str_digest})
                with lock:
                    map_published[str_phase] = map_published.get(str_phase, 0) + 1
            except (requests.RequestException, AssertionError, KeyError) as err:
                with lock:
                    v_errors.append(str(err))
            stop.wait(0.05)

    try:
        cluster.bootstrap_all()
        cluster.start_all()
        assert cluster.wait_ready(smoke.k_nodes), "initial cluster not ready"
        str_old_leader = cluster.wait_leader(smoke.k_nodes)
        assert str_old_leader is not None
        map_phase["targets"] = [str_old_leader]
        worker = threading.Thread(target=write_loop, daemon=True)
        worker.start()
        _wait(lambda: map_published.get("baseline", 0) >= 2, "baseline writes failed", v_errors)
        cluster.isolate(str_old_leader)
        v_majority = [node for node in smoke.k_nodes if node != str_old_leader]
        str_new_leader = cluster.wait_leader(v_majority)
        assert str_new_leader is not None and str_new_leader != str_old_leader
        with lock:
            map_phase.update(name="partition", targets=[str_new_leader])
        _wait(lambda: map_completed.get("partition", 0) >= 2 and map_blocked.get("partition", 0) >= 2,
              "majority uploads or publication gate failed", v_errors)
        assert any(event.get("event") == "engine.command_version_rejected"
                   and event.get("command_version") == 6
                   for event in cluster.log_events(str_new_leader)), "missing cv=6 gate evidence"
        res_old = requests.get(cluster.http_url(str_old_leader, "/v1/packages"), headers=h_auth, timeout=5)
        assert res_old.status_code == 503, (res_old.status_code, res_old.text)
        cluster.heal()
        cluster.stop(str_old_leader)
        cluster.start(str_old_leader)
        assert cluster.wait_ready(smoke.k_nodes), "rejoined cluster not ready"
        str_leader = cluster.wait_leader(smoke.k_nodes)
        assert str_leader is not None
        with lock:
            map_phase.update(name="healed", targets=[str_leader])
        _wait(lambda: map_published.get("healed", 0) >= 2, "healed writes failed", v_errors)
        stop.set()
        worker.join(timeout=30)
        assert not worker.is_alive(), "writer did not stop"
        assert all(map_completed.get(phase, 0) >= 2 for phase in ("baseline", "partition", "healed"))
        assert all(map_published.get(phase, 0) >= 2 for phase in ("baseline", "healed"))
        assert not v_integrity_errors, v_integrity_errors
        for str_node in smoke.k_nodes:
            res_packages = _read_after_rejoin(cluster.http_url(str_node, "/v1/packages?limit=200"), h_auth)
            assert res_packages.status_code == 200, res_packages.text
            set_packages = {js_item["package_id"] for js_item in res_packages.json()["items"]}
            for js_event in v_history:
                if js_event["kind"] == "package":
                    # Package search contains published versions only. Version listing
                    # also resolves packages whose creation was acknowledged before a fault.
                    res_versions = _read_after_rejoin(cluster.http_url(str_node,
                        f"/v1/packages/{js_event['package_id']}/versions"), h_auth)
                    assert res_versions.status_code == 200, res_versions.text
                    continue
                str_path = ("/v1/blobs/" + js_event["blob_id"]) if js_event["kind"] == "blob" else js_event["path"]
                res = _read_after_rejoin(cluster.http_url(str_node, str_path), h_auth)
                assert res.status_code == 200, (str_node, js_event["kind"], res.status_code, res.text)
                if js_event["kind"] == "blob":
                    assert res.content == js_event["bytes"]
                elif js_event["kind"] in ("manifest", "published", "publish-blocked"):
                    assert res.json()["manifest_digest"] == js_event["digest"]
                    if js_event["kind"] == "published":
                        assert res.json()["state"] == "PUBLISHED"
                        assert res.json()["package_id"] in set_packages
                    elif js_event["kind"] == "publish-blocked":
                        assert res.json()["state"] == "DRAFT"
        complete = True
    finally:
        stop.set()
        if worker is not None:
            worker.join(timeout=30)
        cluster.heal()
        cluster.close()
        summary = {"acknowledged": [{key: value for key, value in event.items() if key != "bytes"}
                      | ({"size": len(event["bytes"]),
                          "sha256": hashlib.sha256(event["bytes"]).hexdigest()}
                         if "bytes" in event else {}) for event in v_history],
                   "completed_by_phase": map_completed, "published_by_phase": map_published,
                   "blocked_by_phase": map_blocked, "errors": v_errors,
                   "integrity_errors": v_integrity_errors, "complete": complete,
                   "audit_nodes": list(smoke.k_nodes) if complete else [],
                   "audited_blob_reads": 3 * sum(event["kind"] == "blob" for event in v_history) if complete else 0}
        (tmp_path / "multipart-fault-history.json").write_text(json.dumps(summary, indent=2) + "\n")


@pytest.mark.parametrize("b_same_key", [False, True], ids=["competing-cas", "idempotent-retry"])
def test_publish_history_survives_failover_snapshot_gc_and_repair(tmp_path, b_same_key):
    """Local fault composition; every acknowledged publish and idempotency result survives."""
    cluster = _PartitionCluster(tmp_path / "combined-history", {
        "GC_GRACE_SECONDS": "2", "EXPIRE_SWEEP_SECONDS": "1",
        "VERSION_RETENTION_SECONDS": "2", "SNAPSHOT_THRESHOLD": "100",
        "SNAPSHOT_MIN_INTERVAL_MS": "1000", "METRICS_REFRESH_SECONDS": "1",
        "SNAPSHOT_SEND_FORMAT": "3",
    })
    h_auth = {"Authorization": f"Bearer {smoke.k_token}"}
    v_history = []
    js_evidence = {"same_key": b_same_key, "history": v_history, "complete": False,
                   "acknowledged_packages": []}

    def call(node, method, path, body=None, key=None, status=200, retry_read_barrier=False):
        # One operation keeps the same idempotency key throughout bounded recovery.
        headers = {**h_auth, "Idempotency-Key": key or uuid.uuid4().hex}

        def request(timeout):
            return requests.request(method, cluster.http_url(node, path), json=body,
                                    headers=headers, timeout=min(15.0, timeout))

        def observe(res):
            event = {"node": node, "method": method, "path": path, "status": res.status_code,
                     "read_barrier_recovery": retry_read_barrier}
            if res.status_code >= 400:
                event["response"] = res.text
            v_history.append(event)

        if retry_read_barrier:
            res = _request_with_read_barrier_retry(request, observe)
        else:
            res = request(15.0)
            observe(res)
        assert res.status_code == status, (method, path, res.status_code, res.text)
        return res.json() if res.content else None

    def upload(node, payload):
        digest = hashlib.sha256(payload).hexdigest()
        js_upload = call(node, "POST", "/v1/uploads", {"size": len(payload), "sha256": digest}, status=201)
        res = requests.put(cluster.http_url(node, f"/v1/uploads/{js_upload['upload_id']}/parts/0"),
            headers={**h_auth, "X-Content-SHA256": digest}, data=payload, timeout=15)
        assert res.status_code == 200, res.text
        js_blob = call(node, "POST", f"/v1/uploads/{js_upload['upload_id']}/complete", {})
        return js_blob["blob_id"], digest

    def draft(node, package, blob, parent):
        js_version = call(node, "POST", f"/v1/packages/{package}/versions",
                          {"expected_parent_version": parent}, status=201)
        path = f"/v1/packages/{package}/versions/{js_version['version']}"
        js_manifest = call(node, "PUT", path + "/manifest", {"metadata": {},
            "entries": [{"path": "raw/data.bin", "role": "raw", "blob_id": blob}]})
        return path, js_manifest["manifest_digest"]

    def chunk(node, digest):
        return cluster.m_map_root[node] / "chunks" / digest[:2] / digest[2:4] / (digest + ".chunk")

    try:
        cluster.bootstrap_all()
        cluster.start_all()
        assert cluster.wait_ready(smoke.k_nodes)
        leader = cluster.wait_leader(smoke.k_nodes)
        assert leader is not None
        payload = b"live-published-history" * 1024
        blob, digest = upload(leader, payload)
        package = call(leader, "POST", "/v1/packages", {}, status=201)["package_id"]
        path_v1, digest_v1 = draft(leader, package, blob, 0)
        call(leader, "POST", path_v1 + "/publish", {"manifest_digest": digest_v1})
        path_a, digest_a = draft(leader, package, blob, 1)
        path_b, digest_b = (path_a, digest_a) if b_same_key else draft(leader, package, blob, 1)
        key_a = uuid.uuid4().hex
        candidates = [(path_a, digest_a, key_a),
                      (path_b, digest_b, key_a if b_same_key else uuid.uuid4().hex)]
        barrier = threading.Barrier(2)

        def publish(candidate):
            path, manifest_digest, key = candidate
            barrier.wait(timeout=10)
            return requests.post(cluster.http_url(leader, path + "/publish"),
                headers={**h_auth, "Idempotency-Key": key}, json={"manifest_digest": manifest_digest}, timeout=30)

        with ThreadPoolExecutor(max_workers=2) as pool:
            results = list(pool.map(publish, candidates))
        assert sorted(res.status_code for res in results) == ([200, 200] if b_same_key else [200, 409]), [res.text for res in results]
        winner = next(index for index, res in enumerate(results) if res.status_code == 200)
        path_winner, digest_winner, key_winner = candidates[winner]
        expected = results[winner].json()
        winner_version = int(path_winner.rsplit("/", 1)[1])
        if b_same_key:
            assert results[0].json() == results[1].json()
        else:
            assert results[1 - winner].json()["error"]["code"] == "version_conflict"
        js_evidence["race"] = [{"status": res.status_code, "body": res.json()} for res in results]
        orphan_payload = b"deleted-version-unique-bytes" * 256
        orphan_blob, orphan_digest = upload(leader, orphan_payload)
        orphan_package = call(leader, "POST", "/v1/packages", {}, status=201)["package_id"]
        orphan_path, orphan_manifest = draft(leader, orphan_package, orphan_blob, 0)
        call(leader, "POST", orphan_path + "/publish", {"manifest_digest": orphan_manifest})
        _wait(lambda: all(chunk(node, digest).is_file() for node in smoke.k_nodes),
              "live chunks not replicated before fault", v_history)
        _wait(lambda: all(chunk(node, orphan_digest).is_file() for node in smoke.k_nodes),
              "orphan candidate not physically replicated", v_history)
        cluster.isolate(leader)
        majority = [node for node in smoke.k_nodes if node != leader]
        new_leader = cluster.wait_leader(majority)
        assert new_leader is not None and new_leader != leader
        # Replay must work while one voter is unavailable: no new publication or cv=6 proposal.
        assert call(new_leader, "POST", path_winner + "/publish",
                    {"manifest_digest": digest_winner}, key_winner) == expected
        # Force real log compaction on the majority while the old leader cannot catch up.
        package_retry_budget = {"remaining": k_package_stage_retries}
        js_evidence["package_create_operations"] = []
        for n_ordinal in range(120):
            # 每个逻辑创建使用固定独立键；仅提交未确认 503 可在同一键/请求体上重试。
            headers = {**h_auth, "Idempotency-Key": uuid.uuid4().hex}
            v_attempt_status = []

            def request(timeout):
                return requests.request(
                    "POST", cluster.http_url(new_leader, "/v1/packages"), json={},
                    headers=headers, timeout=min(15.0, timeout))

            def observe(res, attempt):
                v_attempt_status.append(res.status_code)
                event = {"operation": n_ordinal, "attempt": attempt, "node": new_leader,
                         "method": "POST", "path": "/v1/packages",
                         "status": res.status_code, "read_barrier_recovery": True}
                if res.status_code >= 400:
                    event["response"] = res.text
                v_history.append(event)

            res_created = _request_with_package_commit_retry(
                request, observe, budget=package_retry_budget)
            assert res_created.status_code == 201, (
                n_ordinal, res_created.status_code, res_created.text)
            created = res_created.json()
            js_evidence["package_create_operations"].append({
                "operation": n_ordinal, "attempt_statuses": v_attempt_status,
                "package_id": created["package_id"]})
            js_evidence["acknowledged_packages"].append(created["package_id"])
        assert len(set(js_evidence["acknowledged_packages"])) == 120
        js_evidence["package_retry_remaining"] = package_retry_budget["remaining"]
        _wait(lambda: any(event.get("event") in ("engine.raft_snapshot", "engine.raft_snapshot_file")
                         for event in cluster.log_events(new_leader)), "majority snapshot was not created", v_history)
        cluster.stop(leader)
        chunk(leader, digest).unlink()
        assert not chunk(leader, digest).exists()
        cluster.heal()
        cluster.start(leader)
        assert cluster.wait_ready(smoke.k_nodes), "snapshot receiver did not recover readiness"
        def snapshot_transfers():
            return [event for node in majority for event in cluster.log_events(node)
                    if event.get("event") == "engine.raft_snapshot_installed_remote"
                    and event.get("peer") == leader and event.get("snapshot_index", 0) >= 100]

        _wait(lambda: bool(snapshot_transfers()), "missing confirmed remote snapshot installation", v_history)
        # A newly elected leader cannot negotiate all-member v3 support while a voter is
        # isolated. Generation therefore correctly falls back to v2, even with the v3 knob.
        assert all(event["chunked"] is False for event in snapshot_transfers())
        js_evidence["snapshot_transfer"] = snapshot_transfers()
        _wait(lambda: chunk(leader, digest).is_file(), "missing published chunk was not physically repaired", v_history)
        assert hashlib.sha256(chunk(leader, digest).read_bytes()).hexdigest() == digest
        assert call(new_leader, "POST", path_winner + "/publish",
                    {"manifest_digest": digest_winner}, key_winner) == expected
        call(new_leader, "DELETE", orphan_path, status=204)
        _wait(lambda: all(not chunk(node, orphan_digest).exists() for node in smoke.k_nodes),
              "deleted-version chunks were not garbage collected", v_history)
        summaries = {}
        for node in smoke.k_nodes:
            assert cluster.status(node, "/health/ready") == 200
            for acknowledged in js_evidence["acknowledged_packages"]:
                res_package = _read_after_rejoin(cluster.http_url(node,
                    f"/v1/packages/{acknowledged}/versions"), h_auth)
                assert res_package.status_code == 200 and res_package.json()["items"] == []
            version = _read_after_rejoin(cluster.http_url(node, path_winner), h_auth).json()
            assert version["state"] == "PUBLISHED" and version["manifest_digest"] == digest_winner
            assert version["latest_version"] == winner_version
            listing = _read_after_rejoin(cluster.http_url(node, f"/v1/packages/{package}/versions"), h_auth).json()
            assert len([item for item in listing["items"] if item["state"] == "PUBLISHED"]) == 2
            downloaded = _read_after_rejoin(cluster.http_url(node, f"/v1/blobs/{blob}"), h_auth)
            assert downloaded.status_code == 200 and downloaded.content == payload
            assert chunk(node, digest).is_file(), "GC removed still-published data"
            assert call(node, "POST", path_winner + "/publish", {"manifest_digest": digest_winner}, key_winner) == expected
            metrics = cluster.metrics(node)
            assert metrics, "metrics endpoint unavailable"
            # The halted latch is absent until a halt occurs; lag must always be present.
            assert metrics.get("sp_apply_halted", 0) == 0
            _wait(lambda: cluster.metrics(node).get("sp_raft_apply_lag") == 0,
                  "node did not drain apply lag", v_history)
            if not b_same_key:
                loser_path = candidates[1 - winner][0]
                loser = _read_after_rejoin(cluster.http_url(node, loser_path), h_auth)
                assert loser.status_code == 200 and loser.json()["state"] == "DRAFT"
            removed = _read_after_rejoin(cluster.http_url(node, f"/v1/blobs/{orphan_blob}"), h_auth)
            assert removed.status_code == 404
            summaries[node] = {"version": version, "metrics": cluster.metrics(node)}
        assert len({json.dumps(item["version"], sort_keys=True) for item in summaries.values()}) == 1
        js_evidence.update(complete=True, old_leader=leader, new_leader=new_leader,
                           repaired_chunk=digest, garbage_collected_chunk=orphan_digest, nodes=summaries)
    finally:
        cluster.heal()
        cluster.close()
        (tmp_path / "combined-history.json").write_text(json.dumps(js_evidence, indent=2))
