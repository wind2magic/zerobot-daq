"""Upgrade harness contracts; real historical binaries run through the explicit drill CLI."""
from __future__ import annotations

import hashlib
from http.server import BaseHTTPRequestHandler, HTTPServer
import json
from pathlib import Path
import socket
import threading
from types import SimpleNamespace

import pytest
import requests

import cluster_rolling_upgrade_drill as drill


def executable(tmp_path, str_name, by_content):
    path = tmp_path / str_name
    path.write_bytes(by_content)
    path.chmod(0o700)
    return path


def response(n_status, js_body):
    res = requests.Response()
    res.status_code = n_status
    res._content = json.dumps(js_body).encode()
    return res


def test_binary_identity_records_content_and_absolute_path(tmp_path):
    path = executable(tmp_path, "old", b"old release bytes")
    js_identity = drill.binary_identity(path)
    assert js_identity == {"path": str(path.resolve()), "size": 17,
                           "sha256": hashlib.sha256(b"old release bytes").hexdigest()}


@pytest.mark.parametrize("str_fault", ["none", "missing", "old", "leader", "offline", "change"])
def test_capability_observation_requires_continuous_support(monkeypatch, str_fault):
    clock = [0]
    monkeypatch.setattr(drill.time, "monotonic", lambda: clock[0])

    def probe(node):
        if clock[0] == 1 and node == "node-3":
            if str_fault == "missing":
                return None
            if str_fault == "old":
                return {"command_version": 5, "leader_id": "node-1"}
            if str_fault == "leader":
                return {"command_version": 7, "leader_id": "node-2"}
        leader = "node-2" if str_fault == "change" and clock[0] >= 1 else "node-1"
        return {"command_version": 7, "leader_id": leader}

    def wait(predicate, message):
        for _ in range(10):
            if predicate():
                return
            clock[0] += 1
        raise AssertionError(message)

    monkeypatch.setattr(drill, "wait_until", wait)
    cluster = SimpleNamespace(probe_membership=probe, alive=lambda node:
        not (str_fault == "offline" and clock[0] == 1 and node == "node-3"))
    result = drill.wait_supported_members(cluster, 7)
    assert result["observed_seconds"] == 3 and result["samples"] == 4
    assert clock[0] == (3 if str_fault == "none" else 4 if str_fault == "change" else 5)


def test_capability_observation_never_submits_when_support_stays_unknown(monkeypatch):
    def wait(predicate, message):
        assert not predicate()
        raise AssertionError(message)
    monkeypatch.setattr(drill, "wait_until", wait)
    cluster = SimpleNamespace(probe_membership=lambda node: None, alive=lambda node: True)
    with pytest.raises(AssertionError, match="能力未持续就绪"):
        drill.wait_supported_members(cluster, 7)


def test_capability_observation_rejects_short_window():
    with pytest.raises(AssertionError, match="三个刷新周期"):
        drill.wait_supported_members(None, 7, n_observe=2)


@pytest.mark.parametrize("n_status,str_code", [
    (403, "forbidden"), (409, "idempotency_conflict"),
    (503, "cluster_version_too_old"), (503, "node_not_member"), (502, "bad_gateway"),
])
def test_assembly_protocol_enable_never_retries_business_rejections(monkeypatch, n_status, str_code):
    calls = []
    monkeypatch.setattr(drill, "wait_supported_members", lambda cluster, required: {"leader": "node-2"})
    cluster = SimpleNamespace(request=lambda *a, **kw: (calls.append(a),
        (n_status, {"error": {"code": str_code}}))[1])
    with pytest.raises(AssertionError):
        drill.enable_resumable_assembly(cluster, {})
    assert len(calls) == 1


def test_assembly_protocol_enable_observes_cv3_and_reuses_key(monkeypatch):
    calls = []
    observations = []
    replies = iter([(503, {"error": {"code": "database_unavailable"}}),
                    (200, {"resumable_upload_assembly": {"enabled": True}})])
    def observe(cluster, required):
        observations.append(required)
        return {"leader": "node-2", "required_command_version": required}
    def request(node, method, path, body, headers, **kwargs):
        calls.append((node, method, path, body, dict(headers)))
        if method == "GET":
            return 200, {"resumable_upload_assembly": {"enabled": True}}
        return next(replies)
    monkeypatch.setattr(drill, "wait_supported_members", observe)
    monkeypatch.setattr(drill.time, "sleep", lambda seconds: None)
    headers = {"Authorization": "Bearer test-admin", "X-Project-ID": drill.smoke.k_project}
    result = drill.enable_resumable_assembly(SimpleNamespace(request=request), headers)
    assert observations == [3]
    assert calls[0] == calls[1]
    assert calls[0][:4] == ("node-2", "POST", "/v1/admin/features/resumable-upload-assembly", {})
    assert calls[0][4]["Authorization"] == headers["Authorization"]
    assert [call[0] for call in calls[2:]] == drill.smoke.k_nodes
    assert result["enabled"] is True
    assert result["enabled_nodes"] == drill.smoke.k_nodes
    assert result["idempotency_key"] == calls[0][4]["Idempotency-Key"]
    assert "Idempotency-Key" not in headers


@pytest.mark.parametrize("flag", [None, {}, {"enabled": False}, {"enabled": 1}, {"enabled": "true"}])
def test_assembly_protocol_enable_rejects_missing_or_false_success(monkeypatch, flag):
    monkeypatch.setattr(drill, "wait_supported_members", lambda *a: {"leader": "node-1"})
    body = {} if flag is None else {"resumable_upload_assembly": flag}
    cluster = SimpleNamespace(request=lambda *a, **kw: (200, body))
    with pytest.raises(AssertionError):
        drill.enable_resumable_assembly(cluster, {})


def test_assembly_protocol_enable_waits_for_all_replicas(monkeypatch):
    calls = []
    monkeypatch.setattr(drill, "wait_supported_members", lambda *a: {"leader": "node-1"})
    reads = [0]
    def request(node, method, *args, **kwargs):
        calls.append((node, method))
        if method == "POST":
            return 200, {"resumable_upload_assembly": {"enabled": True}}
        reads[0] += 1
        return 200, {"resumable_upload_assembly": {"enabled": not (node == "node-3" and reads[0] == 3)}}
    def wait(predicate, message):
        assert not predicate()
        assert predicate()
    monkeypatch.setattr(drill, "wait_until", wait)
    drill.enable_resumable_assembly(SimpleNamespace(request=request), {})
    assert len(calls) == 7


def test_assembly_protocol_unknown_capability_does_not_submit(monkeypatch):
    def observe(*args):
        raise AssertionError("能力未持续就绪")
    monkeypatch.setattr(drill, "wait_supported_members", observe)
    cluster = SimpleNamespace(request=lambda *a, **kw: pytest.fail("能力未确认不得提交"))
    with pytest.raises(AssertionError, match="能力未持续就绪"):
        drill.enable_resumable_assembly(cluster, {})


def test_assembly_protocol_transient_retry_stops_at_original_deadline(monkeypatch):
    calls = []
    times = iter([0, 31])
    monkeypatch.setattr(drill.time, "monotonic", lambda: next(times))
    monkeypatch.setattr(drill, "wait_supported_members", lambda *a: {"leader": "node-1"})
    cluster = SimpleNamespace(request=lambda *a, **kw: (calls.append(a),
        (503, {"error": {"code": "database_unavailable"}}))[1])
    with pytest.raises(AssertionError):
        drill.enable_resumable_assembly(cluster, {})
    assert len(calls) == 1


def test_drill_enables_assembly_protocol_before_first_traffic(tmp_path, monkeypatch):
    events = []
    old, new = Path("old"), Path("new")
    cluster = SimpleNamespace(bootstrap_all=lambda: None, start_all=lambda: None,
        close=lambda: events.append("closed"),
        map_binary={node: old for node in drill.smoke.k_nodes}, m_map_proc={},
        wait_ready=lambda *a, **kw: True, wait_leader=lambda *a, **kw: "node-1",
        probe_membership=lambda node: {"command_version": 5, "voters": drill.smoke.k_nodes,
                                      "leader_id": "node-1"},
        metric=lambda node, name: 0 if name == "sp_failpoints_enabled" else 1,
        m_map_root={"node-1": tmp_path / "unused"})
    def request(node, method, path, *args, **kwargs):
        return (200, {"session_token": "test-admin"}) if path.endswith("/login") else (200, {})
    cluster.request = request
    monkeypatch.setattr(drill, "validate_binaries", lambda *a: {})
    monkeypatch.setattr(drill, "VersionedCluster", lambda *a, **kw: cluster)
    monkeypatch.setattr(drill.subprocess, "run", lambda *a, **kw: None)
    def enable(*args):
        events.append("protocol-enabled")
        return {"enabled": True}
    monkeypatch.setattr(drill, "enable_resumable_assembly", enable)
    monkeypatch.setattr(drill, "assert_resumable_assembly", lambda *a: {node: True for node in drill.smoke.k_nodes})
    def traffic(*args):
        events.append("first-traffic")
        raise RuntimeError("stop-after-first-traffic-construction")
    monkeypatch.setattr(drill, "Traffic", traffic)
    root = tmp_path / "site"
    with pytest.raises(RuntimeError, match="stop-after-first-traffic"):
        drill.run_drill(root, old, new)
    assert events == ["protocol-enabled", "first-traffic", "closed"]
    report = json.loads((root / "failure.json").read_text())
    assert report["assembly_protocol_precondition"]["enabled_before_first_upload"] is True
    assert report["phases"][-1]["resumable_assembly"] == {node: True for node in drill.smoke.k_nodes}


@pytest.mark.parametrize("n_status,body,b_error", [
    (200, {"resumable_upload_assembly": {"enabled": True}}, False),
    (200, {"resumable_upload_assembly": {"enabled": False}}, False),
    (503, {"error": {"code": "database_unavailable"}}, False),
    (200, {}, True), (200, {"resumable_upload_assembly": {"enabled": 1}}, True),
    (403, {"error": {"code": "forbidden"}}, True),
    (503, {"error": {"code": "cluster_version_too_old"}}, True),
])
def test_assembly_protocol_checkpoint_requires_explicit_boolean(n_status, body, b_error):
    cluster = SimpleNamespace(request=lambda *a, **kw: (n_status, body))
    if b_error:
        with pytest.raises(AssertionError):
            drill.assert_resumable_assembly(cluster, {})
    else:
        result = drill.assert_resumable_assembly(cluster, {})
        assert bool(result) is (n_status == 200 and body["resumable_upload_assembly"]["enabled"] is True)


def test_assembly_checkpoint_waits_only_for_known_read_transient(monkeypatch):
    calls = []
    monkeypatch.setattr(drill.time, "sleep", lambda _: None)

    def request(*args, **kwargs):
        calls.append(args)
        if len(calls) == 1:
            return 503, {"error": {"code": "database_unavailable"}}
        return 200, {"resumable_upload_assembly": {"enabled": True}}

    flags = drill.wait_resumable_assembly(SimpleNamespace(request=request), {})
    assert flags == {node: True for node in drill.smoke.k_nodes}
    assert len(calls) == 4
    assert all(args[1:3] == ("GET", "/v1/admin/features") for args in calls)


@pytest.mark.parametrize("status,body", [
    (200, {"resumable_upload_assembly": {"enabled": False}}),
    (200, {"resumable_upload_assembly": {"enabled": 1}}),
    (403, {"error": {"code": "forbidden"}}),
    (503, {"error": {"code": "cluster_version_too_old"}}),
    (503, {"error": {"code": "unknown_failure"}}),
])
def test_assembly_checkpoint_never_retries_disabled_or_business_failure(status, body):
    calls = []

    def request(*args, **kwargs):
        calls.append(args)
        return status, body

    with pytest.raises(AssertionError):
        drill.wait_resumable_assembly(SimpleNamespace(request=request), {})
    assert len(calls) == 1


def test_assembly_checkpoint_read_retry_keeps_original_wait_budget(monkeypatch):
    times = iter([0, 0, 60])
    calls = []
    monkeypatch.setattr(drill.time, "monotonic", lambda: next(times))
    monkeypatch.setattr(drill.time, "sleep", lambda _: None)

    def request(*args, **kwargs):
        calls.append(args)
        return 503, {"error": {"code": "database_unavailable"}}

    with pytest.raises(AssertionError, match="原等待预算"):
        drill.wait_resumable_assembly(SimpleNamespace(request=request), {})
    assert len(calls) == 1


@pytest.mark.parametrize("n_status,str_code,b_log,b_pass", [
    (503, "database_unavailable", True, True),
    (503, "cluster_version_too_old", True, True),
    (503, "database_unavailable", False, False),
    (503, "service_unavailable", True, False),
    (403, "forbidden", True, False),
    (201, "", True, False),
])
def test_account_write_gate_needs_matching_version_log(n_status, str_code, b_log, b_pass):
    events = []
    calls = []
    def request(node, method, path, body, headers, **kwargs):
        calls.append((node, method, path, headers))
        if b_log:
            events.append({"event": "engine.command_version_rejected", "command_version": 7})
        return n_status, {"error": {"code": str_code}}
    cluster = SimpleNamespace(log_events=lambda node: events, request=request)
    if b_pass:
        result = drill.assert_account_write_gated(cluster, "node-1", {"Authorization": "Bearer account"})
        assert result == {"status": 503, "code": str_code, "rejected_command_version": 7}
    else:
        with pytest.raises(AssertionError):
            drill.assert_account_write_gated(cluster, "node-1", {"Authorization": "Bearer account"})
    assert len(calls) == 1 and calls[0][3]["Authorization"] == "Bearer account"


def test_copies_of_one_binary_cannot_count_as_mixed_versions(tmp_path):
    path_old = executable(tmp_path, "old", b"same binary")
    path_new = executable(tmp_path, "new", b"same binary")
    with pytest.raises(ValueError, match="二进制内容相同"):
        drill.validate_binaries(path_old, path_new)


@pytest.mark.parametrize("str_name", ["SP_REPORT_COMMAND_VERSION", "SP_FAILPOINTS"])
def test_version_override_and_failpoint_configuration_are_rejected(tmp_path, monkeypatch, str_name):
    monkeypatch.setenv(str_name, "1")
    with pytest.raises(ValueError, match=str_name):
        drill.validate_binaries(tmp_path / "old", tmp_path / "new")


def test_nonexecutable_binary_is_rejected(tmp_path):
    path = executable(tmp_path, "old", b"not executable")
    path.chmod(0o600)
    with pytest.raises(ValueError, match="不可执行"):
        drill.binary_identity(path)


@pytest.mark.parametrize("str_code", ["service_unavailable", "database_unavailable"])
def test_only_known_freshness_responses_are_retriable(str_code):
    with pytest.raises(drill.TransientResponse):
        drill.expect_response(response(503, {"error": {"code": str_code}}), 201)


@pytest.mark.parametrize("n_status,str_code", [
    (403, "forbidden"), (409, "idempotency_conflict"),
    (503, "node_not_member"), (503, "cluster_version_too_old"), (502, "bad_gateway"),
])
def test_business_and_version_errors_are_not_hidden_by_retries(n_status, str_code):
    with pytest.raises(AssertionError):
        drill.expect_response(response(n_status, {"error": {"code": str_code}}), 201)


def test_upload_reuses_completed_session_after_response_loss():
    by_data = b"payload"
    v_posts = []
    cluster = SimpleNamespace(http_url=lambda node, path: "http://unused" + path)

    def post(str_url, **kwargs):
        v_posts.append((str_url, kwargs))
        return response(201, {"upload_id": "existing"})

    def get(str_url, **kwargs):
        return response(200, {"state": "COMPLETE", "size": len(by_data),
                              "sha256": hashlib.sha256(by_data).hexdigest(), "blob_id": "blob"})

    session = SimpleNamespace(post=post, get=get)
    assert drill.upload(session, cluster, "node-1", "stable-key", by_data) == {"blob_id": "blob", "data": by_data}
    assert len(v_posts) == 1 and v_posts[0][1]["headers"]["Idempotency-Key"] == "stable-key"


@pytest.mark.parametrize("b_bad_part", [False, True])
def test_upload_existing_part_is_validated_before_completion(b_bad_part):
    by_data = b"payload"
    str_sha = hashlib.sha256(by_data).hexdigest()
    v_posts = []
    cluster = SimpleNamespace(http_url=lambda node, path: "http://unused" + path)

    def post(str_url, **kwargs):
        v_posts.append(str_url)
        if str_url.endswith("/complete"):
            return response(200, {"blob_id": "blob"})
        return response(201, {"upload_id": "existing", "part_size": 1024})

    def get(str_url, **kwargs):
        return response(200, {"state": "OPEN", "size": len(by_data), "sha256": str_sha,
            "parts": [{"number": 0, "size": len(by_data), "sha256": "bad" if b_bad_part else str_sha}]})

    session = SimpleNamespace(post=post, get=get)
    if b_bad_part:
        with pytest.raises(AssertionError):
            drill.upload(session, cluster, "node-1", "stable-key", by_data)
        assert len(v_posts) == 1
    else:
        assert drill.upload(session, cluster, "node-1", "stable-key", by_data)["blob_id"] == "blob"
        assert len(v_posts) == 2


def test_all_cluster_ports_remain_reserved_until_node_start(tmp_path):
    cluster = drill.VersionedCluster(tmp_path, Path("old"))
    try:
        v_ports = list(cluster.m_map_http.values()) + list(cluster.m_map_rpc.values())
        assert len(set(v_ports)) == 6
        for n_port in v_ports:
            with socket.socket() as sock, pytest.raises(OSError):
                sock.bind(("127.0.0.1", n_port))
    finally:
        cluster.close()
    assert all(sock.fileno() == -1 for pair in cluster.map_reserved.values() for sock in pair)


def test_node_launch_uses_its_selected_binary_and_restores_bootstrap_binary(tmp_path, monkeypatch):
    cluster = drill.VersionedCluster(tmp_path, Path("old"))
    v_observed = []

    def start(obj, str_node):
        v_observed.append((str_node, obj.m_path_bin))

    monkeypatch.setattr(drill.smoke.Cluster, "start", start)
    try:
        cluster.map_binary["node-2"] = Path("new")
        cluster.start("node-2")
        assert v_observed == [("node-2", Path("new"))]
        assert cluster.m_path_bin == Path("old")
        assert "node-2" not in cluster.map_reserved
    finally:
        cluster.close()


def test_traffic_moves_retries_to_healthy_node_with_same_idempotency_key(tmp_path, monkeypatch):
    traffic = drill.Traffic(SimpleNamespace(), {}, tmp_path / "history.jsonl")
    traffic.set_phase("leader-offline", ["node-1"])
    v_calls = []

    def upload(session, cluster, str_node, str_key, by_data):
        v_calls.append((str_node, str_key))
        if len(v_calls) == 1:
            traffic.set_phase("leader-offline", ["node-2"])
            raise drill.TransientResponse("leader changed")
        traffic.stop.set()
        return {"blob_id": "acknowledged", "data": by_data}

    monkeypatch.setattr(drill, "upload", upload)
    traffic.run()
    assert len(v_calls) == 2 and v_calls[0][0] == "node-1" and v_calls[1][0] == "node-2"
    assert v_calls[0][1] == v_calls[1][1]
    assert not traffic.errors and len(traffic.objects) == 1
    js_event = json.loads((tmp_path / "history.jsonl").read_text())
    assert js_event["phase"] == "leader-offline" and js_event["node"] == "node-2"


def test_traffic_reports_permanent_failure_without_acknowledging_it(tmp_path, monkeypatch):
    traffic = drill.Traffic(SimpleNamespace(), {}, tmp_path / "history.jsonl")

    def upload(*args):
        raise AssertionError("403 forbidden")

    monkeypatch.setattr(drill, "upload", upload)
    traffic.run()
    assert traffic.errors == ["baseline: AssertionError: 403 forbidden"]
    assert traffic.objects == [] and not (tmp_path / "history.jsonl").exists()
    with pytest.raises(AssertionError, match="403 forbidden"):
        traffic.wait_writes("baseline")


def test_offline_observation_requires_a_new_ack_after_minimum_duration(tmp_path, monkeypatch):
    traffic = drill.Traffic(SimpleNamespace(), {}, tmp_path / "history.jsonl")
    traffic.objects = [{"phase": "offline", "acknowledged_at": 10.1},
                       {"phase": "offline", "acknowledged_at": 10.2}]
    monkeypatch.setattr(drill.time, "monotonic", lambda: 10.0)

    def wait(fn_condition, str_message):
        assert not fn_condition()
        monkeypatch.setattr(drill.time, "monotonic", lambda: 14.0)
        assert not fn_condition(), "等待时间够长不能替代期间的新确认写入"
        traffic.objects.append({"phase": "offline", "acknowledged_at": 13.1})
        assert fn_condition()

    monkeypatch.setattr(drill, "wait_until", wait)
    js_observed = traffic.wait_writes("offline", n_min_seconds=3)
    assert js_observed == {"phase": "offline", "minimum_seconds": 3,
                           "observed_seconds": 4.0, "acknowledged_objects": 3}


def test_loopback_transport_ignores_inherited_proxy(monkeypatch):
    class Handler(BaseHTTPRequestHandler):
        def do_GET(self):
            self.send_response(200)
            self.end_headers()
            self.wfile.write(b'{"direct":true}')

        def log_message(self, *args):
            pass

    monkeypatch.setenv("http_proxy", "http://127.0.0.1:1")
    monkeypatch.setenv("HTTP_PROXY", "http://127.0.0.1:1")
    monkeypatch.setenv("no_proxy", "")
    monkeypatch.setenv("NO_PROXY", "")
    with HTTPServer(("127.0.0.1", 0), Handler) as server:
        thread = threading.Thread(target=server.serve_forever)
        thread.start()
        try:
            with drill.loopback_session() as session:
                assert session.trust_env is False
                res = session.get(f"http://127.0.0.1:{server.server_port}/probe", timeout=2)
                assert res.status_code == 200 and res.json() == {"direct": True}
        finally:
            server.shutdown()
            thread.join(timeout=2)
        assert not thread.is_alive()


def test_candidate_ports_are_reserved_without_changing_voters(tmp_path):
    cluster = drill.VersionedCluster(tmp_path, Path("old"), v_candidates=["node-4"])
    try:
        assert drill.smoke.k_nodes == ["node-1", "node-2", "node-3"]
        v_ports = list(cluster.m_map_http.values()) + list(cluster.m_map_rpc.values())
        assert len(set(v_ports)) == 8
        assert cluster.m_map_root["node-4"] == tmp_path / "node-4"
        assert "node-4=127.0.0.1:" in cluster._endpoints()
        for n_port in v_ports:
            with socket.socket() as sock, pytest.raises(OSError):
                sock.bind(("127.0.0.1", n_port))
    finally:
        cluster.close()


@pytest.mark.parametrize("v_candidates", [["node-1"], ["node-4", "node-4"]])
def test_duplicate_candidates_are_rejected(tmp_path, v_candidates):
    with pytest.raises(ValueError, match="不得重复"):
        drill.VersionedCluster(tmp_path, Path("old"), v_candidates=v_candidates)


@pytest.mark.parametrize("b_raise", [False, True])
def test_candidate_launch_restores_voter_environment(tmp_path, monkeypatch, b_raise):
    cluster = drill.VersionedCluster(tmp_path, Path("old"), v_candidates=["node-4"])
    map_previous = cluster.m_map_extra
    v_calls = []

    def start(obj, str_node):
        v_calls.append((str_node, obj.m_path_bin, dict(obj.m_map_extra)))
        if b_raise:
            raise OSError("launch failed")

    monkeypatch.setattr(drill.smoke.Cluster, "start", start)
    try:
        if b_raise:
            with pytest.raises(OSError, match="launch failed"):
                cluster.start("node-4")
        else:
            cluster.start("node-4")
        assert v_calls[0][1] == Path("old")
        assert v_calls[0][2]["CLUSTER_NODES"] == "node-1,node-2,node-3,node-4"
        assert cluster.m_map_extra is map_previous and "CLUSTER_NODES" not in map_previous
    finally:
        cluster.close()


def test_committed_membership_uses_explicit_protocol_fields():
    by_nodes = drill.smoke._pb_bytes(2, drill.smoke._pb_bytes(1, b"legacy-node") + drill.smoke._pb_varint(4, 1))
    by_explicit = (drill.smoke._pb_varint(8, 42) + drill.smoke._pb_varint(9, 41)
                   + drill.smoke._pb_bytes(10, b"node-2") + drill.smoke._pb_bytes(10, b"node-1")
                   + drill.smoke._pb_bytes(11, b"node-4"))
    cluster = SimpleNamespace(_unary=lambda *args: by_nodes + by_explicit)
    assert drill.committed_membership(cluster, "node-1") == {"conf_index": 42,
        "committed_conf_index": 41, "voters": ["node-1", "node-2"], "learners": ["node-4"]}
    cluster._unary = lambda *args: by_nodes
    assert drill.committed_membership(cluster, "node-1") == {"conf_index": 0,
        "committed_conf_index": 0, "voters": [], "learners": []}
    cluster._unary = lambda *args: None
    with pytest.raises(AssertionError, match="RPC 不可达"):
        drill.committed_membership(cluster, "node-1")


def test_membership_enqueue_uses_current_node_binary(tmp_path, monkeypatch):
    cluster = drill.VersionedCluster(tmp_path, Path("old"))
    cluster.map_binary["node-1"] = Path("new")
    v_calls = []

    def enqueue(obj, str_node, v_voters, v_learners):
        v_calls.append((obj.m_path_bin, str_node, v_voters, v_learners))
        return 0, "queued", ""

    monkeypatch.setattr(drill.smoke.Cluster, "enqueue_change", enqueue)
    try:
        assert cluster.enqueue_change("node-1", drill.smoke.k_nodes, ["node-4"])[0] == 0
        assert v_calls == [(Path("new"), "node-1", drill.smoke.k_nodes, ["node-4"])]
        assert cluster.m_path_bin == Path("old")
    finally:
        cluster.close()


def test_queue_inspection_rejects_a_live_node():
    with pytest.raises(AssertionError, match="停机检查"):
        drill.inspect_queue(SimpleNamespace(alive=lambda node: True), "node-1")


@pytest.mark.parametrize("n_halted", [None, 0])
def test_candidate_without_a_published_halt_gauge_is_not_halted(n_halted):
    js_metrics = {"sp_failpoints_enabled": 0}
    if n_halted is not None:
        js_metrics["sp_apply_halted"] = n_halted
    cluster = SimpleNamespace(metrics=lambda node: js_metrics, log_events=lambda node: [])
    assert drill.assert_candidate_not_halted(cluster, "node-4") == n_halted


@pytest.mark.parametrize("js_metrics,v_events", [
    ({}, []), ({"sp_failpoints_enabled": 1}, []),
    ({"sp_failpoints_enabled": 0, "sp_apply_halted": 1}, []),
    ({"sp_failpoints_enabled": 0}, [{"event": "engine.apply_halted"}]),
])
def test_candidate_halt_checks_reject_unavailable_metrics_and_apply_failures(js_metrics, v_events):
    cluster = SimpleNamespace(metrics=lambda node: js_metrics, log_events=lambda node: v_events)
    with pytest.raises(AssertionError):
        drill.assert_candidate_not_halted(cluster, "node-4")


@pytest.mark.parametrize("n_observe", [0, 2.9])
def test_learner_admission_cannot_skip_the_negative_observation(n_observe):
    with pytest.raises(AssertionError, match="观察窗口"):
        drill.learner_admission_drill(SimpleNamespace(), Path("new"), n_observe=n_observe)


@pytest.mark.parametrize("n_blocked", [None, 0])
def test_pending_membership_accepts_unpublished_blocked_gauge(n_blocked):
    cluster = SimpleNamespace(metrics=lambda node: {"sp_admin_queue_pending": 1, "sp_admin_queue_blocked": n_blocked},
        ready=lambda node: (503, {"database_detail": "admin_queue_pending"}),
        probe_membership=lambda node: {"leader_id": node}, log_events=lambda node: [])
    js_observed = drill.assert_membership_waiting(cluster, "node-1")
    assert js_observed["blocked_metric"] == n_blocked and js_observed["pending"] == 1


@pytest.mark.parametrize("str_failure", ["missing_pending", "blocked", "ready", "not_leader", "blocked_log"])
def test_pending_membership_cannot_mask_other_reasons_for_waiting(str_failure):
    js_metrics = {} if str_failure == "missing_pending" else {"sp_admin_queue_pending": 1}
    if str_failure == "blocked":
        js_metrics["sp_admin_queue_blocked"] = 1
    cluster = SimpleNamespace(metrics=lambda node: js_metrics,
        ready=lambda node: (200 if str_failure == "ready" else 503, {}),
        probe_membership=lambda node: {"leader_id": "node-2" if str_failure == "not_leader" else node},
        log_events=lambda node: [{"event": "engine.admin_queue_blocked"}] if str_failure == "blocked_log" else [])
    with pytest.raises(AssertionError):
        drill.assert_membership_waiting(cluster, "node-1")


@pytest.fixture(scope="module")
def node_tls(tmp_path_factory):
    return drill.NodeTLS(tmp_path_factory.mktemp("upgrade-tls") / "certificates",
                         [*drill.smoke.k_nodes, "node-4"])


def test_tls_certificates_are_private_and_verification_is_required(node_tls):
    import ssl

    evidence = node_tls.evidence()
    assert set(evidence["nodes"]) == {*drill.smoke.k_nodes, "node-4"}
    assert len(evidence["ca_sha256"]) == 64
    for key in node_tls.root.rglob("*.key"):
        assert key.stat().st_mode & 0o777 == 0o600
    context = node_tls.context("node-1")
    assert context.check_hostname and context.verify_mode == ssl.CERT_REQUIRED
    assert context.minimum_version == ssl.TLSVersion.TLSv1_2
    assert len(context.get_ca_certs()) == 1
    assert node_tls.context().check_hostname
    with pytest.raises(KeyError):
        node_tls.context("unregistered-node")


@pytest.mark.parametrize("str_caller", ["node-1", "node-2", "node-4"])
def test_rpc_identity_comes_from_request_header(str_caller):
    assert drill.request_identity(drill.smoke.pb_membership(str_caller)) == str_caller


@pytest.mark.parametrize("by_message", [
    b"", drill.smoke._pb_bytes(1, b""),
    drill.smoke.pb_membership(""),
    drill.smoke.pb_membership("node-1") * 2,
    drill.smoke._pb_bytes(1, drill.smoke._pb_bytes(2, b"node-1") + drill.smoke._pb_bytes(2, b"node-2")),
])
def test_missing_or_ambiguous_rpc_identity_is_rejected(by_message):
    with pytest.raises(ValueError):
        drill.request_identity(by_message)


def test_tls_headers_use_https_scheme():
    client = object.__new__(drill.GrpcMTLS)
    client.m_str_host, client.m_n_port = "node-1", 443
    assert client._request_headers("/membership").startswith(b"\x83\x87")


@pytest.mark.parametrize("str_failure", ["handshake", "alpn", "preface"])
def test_tls_initialization_closes_sockets_on_every_failure(monkeypatch, str_failure):
    import ssl

    class Socket:
        closed = False

        def settimeout(self, value):
            pass

        def setsockopt(self, *args):
            pass

        def selected_alpn_protocol(self):
            return "http/1.1" if str_failure == "alpn" else "h2"

        def sendall(self, value):
            raise OSError("preface rejected")

        def close(self):
            self.closed = True

    raw, secured = Socket(), Socket()

    def wrap(sock, server_hostname):
        assert sock is raw and server_hostname == "node-1"
        if str_failure == "handshake":
            raise ssl.SSLCertVerificationError("untrusted server")
        return secured

    monkeypatch.setattr(drill.socket, "create_connection", lambda *a, **kw: raw)
    with pytest.raises((OSError, ValueError)):
        drill.GrpcMTLS("127.0.0.1", 443, SimpleNamespace(wrap_socket=wrap), "node-1")
    assert raw.closed
    assert str_failure == "handshake" or secured.closed


def test_tls_cache_is_keyed_by_target_and_caller(tmp_path, monkeypatch, node_tls):
    v_clients = []

    def make_client(*args):
        client = SimpleNamespace(closed=False)
        client.close = lambda: setattr(client, "closed", True)
        client.unary = lambda path, message: drill.request_identity(message).encode()
        v_clients.append(client)
        return client

    monkeypatch.setattr(drill, "GrpcMTLS", make_client)
    cluster = drill.VersionedCluster(tmp_path, Path("old"), v_candidates=["node-4"], node_tls=node_tls)
    try:
        for caller in ("node-1", "node-2", "node-1"):
            assert cluster._unary("node-4", "/membership", drill.smoke.pb_membership(caller)) == caller.encode()
        assert len(v_clients) == 2
        assert set(cluster.m_map_rpc_client) == {("node-4", "node-1"), ("node-4", "node-2")}
        cluster.rpc("node-3", str_as="node-1")
        cluster._drop_client("node-4")
        assert all(client.closed for client in v_clients[:2])
        assert not v_clients[2].closed
    finally:
        cluster.close()
    assert all(client.closed for client in v_clients)


@pytest.mark.parametrize("b_raise", [False, True])
def test_tls_launch_and_reconstruction_keep_same_identity(tmp_path, monkeypatch, node_tls, b_raise):
    v_calls = []

    def start(obj, str_node):
        v_calls.append((obj.m_path_bin, dict(obj.m_map_extra)))
        if b_raise:
            raise OSError("start failed")

    monkeypatch.setattr(drill.smoke.Cluster, "start", start)
    for str_root, binary in (("upgrade", "old"), ("upgrade", "new"), ("restore", "old")):
        cluster = drill.VersionedCluster(tmp_path / str_root, Path(binary),
                                         v_candidates=["node-4"], node_tls=node_tls)
        previous = cluster.m_map_extra
        try:
            if b_raise:
                with pytest.raises(OSError, match="start failed"):
                    cluster.start("node-4")
            else:
                cluster.start("node-4")
            assert cluster.m_map_extra is previous and "NODE_CERT" not in previous
        finally:
            cluster.close()
    assert [binary for binary, env in v_calls] == [Path("old"), Path("new"), Path("old")]
    for _, env in v_calls:
        assert env["NODE_CERT"] == str(node_tls.leaves["node-4"] / "node.crt")
        assert env["SP_RPC_CERT_IDENTITY_MODE"] == "enforce"
        assert env["SP_RPC_REQUIRE_CERT_IDENTITY"] == "1"
        assert env["CLUSTER_NODES"].endswith(",node-4")


@pytest.mark.parametrize("str_failure", ["accepted", "timeout", "verification_skipped"])
def test_tls_negative_controls_cannot_pass_on_acceptance_or_timeout(monkeypatch, str_failure):
    import ssl

    class Client:
        m_sock = SimpleNamespace(getpeercert=lambda **kw: b"server", version=lambda: "TLSv1.3",
                                 selected_alpn_protocol=lambda: "h2")

        def unary(self, path, message):
            if str_failure == "timeout":
                raise TimeoutError("no rejection evidence")
            if str_failure == "accepted":
                return b"accepted"
            return None

        def close(self):
            pass

    tls = SimpleNamespace(context=lambda *a, **kw: None,
        evidence=lambda: {"nodes": {"node-1": hashlib.sha256(b"server").hexdigest()}})
    cluster = SimpleNamespace(node_tls=tls, probe_membership=lambda *a, **kw: {"command_version": 7},
        rpc=lambda *a, **kw: Client(), m_map_rpc={"node-1": 443}, _drop_client=lambda node: None)
    monkeypatch.setattr(drill.smoke, "GrpcH2C", lambda *a: Client())
    monkeypatch.setattr(drill, "GrpcMTLS", lambda *a: Client())
    with pytest.raises(TimeoutError if str_failure == "timeout" else AssertionError):
        drill.tls_transport_checks(cluster, "node-1")


@pytest.mark.parametrize("exception", [drill.ssl.SSLCertVerificationError("untrusted"),
                                       ValueError("ALPN is not h2"), TimeoutError("TLS timeout")])
def test_tls_rpc_failures_do_not_fall_back_to_plaintext(tmp_path, monkeypatch, node_tls, exception):
    def fail(*args, **kwargs):
        raise exception

    def plaintext(*args, **kwargs):
        pytest.fail("TLS cannot fall back to plaintext")

    monkeypatch.setattr(drill, "GrpcMTLS", fail)
    monkeypatch.setattr(drill.smoke, "GrpcH2C", plaintext)
    cluster = drill.VersionedCluster(tmp_path, Path("old"), node_tls=node_tls)
    try:
        assert cluster._unary("node-1", "/membership", drill.smoke.pb_membership("node-2")) is None
        assert not cluster.m_map_rpc_client
    finally:
        cluster.close()


def test_tls_rejections_require_a_fresh_positive_connection(monkeypatch):
    class Client:
        m_sock = SimpleNamespace(getpeercert=lambda **kw: b"server", version=lambda: "TLSv1.3",
                                 selected_alpn_protocol=lambda: "h2")

        def unary(self, *args):
            return None

        def close(self):
            pass

    def context(node=None, **kwargs):
        if kwargs.get("b_wrong_ca"):
            return "wrong_server_ca"
        return "valid"

    def connect(host, port, ctx, server, timeout):
        if ctx == "wrong_server_ca" or server == "wrong-node.invalid":
            raise drill.ssl.SSLCertVerificationError("verification failed")
        return Client()

    observations = []
    dropped = []

    def membership(*args, **kwargs):
        observations.append(True)
        return {"command_version": 7} if not dropped else None

    tls = SimpleNamespace(context=context,
        evidence=lambda: {"nodes": {"node-1": hashlib.sha256(b"server").hexdigest()}})
    cluster = SimpleNamespace(node_tls=tls, probe_membership=membership, rpc=lambda *a, **kw: Client(),
        m_map_rpc={"node-1": 443}, _drop_client=lambda node: dropped.append(node))
    monkeypatch.setattr(drill.smoke, "GrpcH2C", lambda *a: Client())
    monkeypatch.setattr(drill, "GrpcMTLS", connect)
    with pytest.raises(AssertionError):
        drill.tls_transport_checks(cluster, "node-1")
    assert dropped == ["node-1"] and len(observations) == 2


@pytest.mark.parametrize("b_tls", [False, True])
@pytest.mark.parametrize("b_boundaries", [False, True])
def test_cli_propagates_node_tls_flag(tmp_path, monkeypatch, b_tls, b_boundaries):
    path_report = tmp_path / "report.json"
    v_calls = []

    def run(*args, **kwargs):
        v_calls.append((args, kwargs))
        return {"passed": True}

    v_args = ["drill", "--old-bin", str(tmp_path / "old"), "--new-bin", str(tmp_path / "new"),
              "--root", str(tmp_path / "root"), "--out", str(path_report)]
    if b_tls:
        v_args.append("--node-tls")
    if b_boundaries:
        v_args.append("--membership-boundaries")
    monkeypatch.setattr(drill.sys, "argv", v_args)
    monkeypatch.setattr(drill, "run_drill", run)
    drill.main()
    assert v_calls == [((tmp_path / "root", tmp_path / "old", tmp_path / "new"),
                       {"n_old": 5, "n_new": 8, "b_node_tls": b_tls,
                        "b_membership_boundaries": b_boundaries})]
    assert json.loads(path_report.read_text()) == {"passed": True}


@pytest.mark.parametrize("str_state", ["OPEN", "ASSEMBLING"])
@pytest.mark.parametrize("n_status,str_code,b_retry", [
    (200, "", False), (409, "assembly_in_progress", True),
    (409, "idempotency_conflict", False), (409, "assembly_epoch_mismatch", False),
    (409, "assembly_lease_expired", False),
    (410, "upload_expired", False), (422, "checksum_mismatch", False),
    (503, "cluster_version_too_old", False),
])
def test_upload_resumes_verified_parts_and_only_retries_documented_complete_busy(
        str_state, n_status, str_code, b_retry):
    by_data = b"payload"
    v_calls = []
    str_sha = hashlib.sha256(by_data).hexdigest()
    cluster = SimpleNamespace(http_url=lambda node, path: "http://unused" + path)

    def post(url, **kwargs):
        v_calls.append((url, kwargs))
        if not url.endswith("/complete"):
            return response(201, {"upload_id": "same-session"})
        return response(n_status, {"blob_id": "blob"} if n_status == 200 else {"error": {"code": str_code}})

    def put(*args, **kwargs):
        pytest.fail("Verified existing parts cannot be uploaded again")

    session = SimpleNamespace(post=post, put=put,
        get=lambda *a, **kw: response(200, {"state": str_state, "size": len(by_data), "sha256": str_sha,
            "parts": [{"number": 0, "size": len(by_data), "sha256": str_sha}]}))
    if n_status == 200:
        assert drill.upload(session, cluster, "node-1", "stable-key", by_data) == {"blob_id": "blob", "data": by_data}
    else:
        with pytest.raises(drill.TransientResponse if b_retry else AssertionError):
            drill.upload(session, cluster, "node-1", "stable-key", by_data)
    assert len(v_calls) == 2
    assert v_calls[1][1]["headers"]["Idempotency-Key"] == "stable-key-complete"


@pytest.mark.parametrize("v_parts", [[], [{"number": 0, "size": 7, "sha256": "corrupted"}]])
def test_assembling_session_cannot_bypass_part_validation(v_parts):
    by_data = b"payload"
    v_posts = []
    session = SimpleNamespace(post=lambda *a, **kw: (v_posts.append(a), response(201, {"upload_id": "same"}))[1],
        get=lambda *a, **kw: response(200, {"state": "ASSEMBLING", "size": len(by_data),
            "sha256": hashlib.sha256(by_data).hexdigest(), "parts": v_parts}))
    cluster = SimpleNamespace(http_url=lambda node, path: "http://unused" + path)
    with pytest.raises(AssertionError):
        drill.upload(session, cluster, "node-1", "key", by_data)
    assert len(v_posts) == 1


def test_lost_complete_response_resumes_assembling_with_same_keys(tmp_path, monkeypatch):
    from contextlib import nullcontext

    cluster = SimpleNamespace(http_url=lambda node, path: "http://unused" + path)
    traffic = drill.Traffic(cluster, {}, tmp_path / "history.jsonl")
    calls = []
    state = {"assembling": False}

    def post(url, **kwargs):
        calls.append((url, kwargs["headers"]["Idempotency-Key"]))
        if not url.endswith("/complete"):
            state.update(kwargs["json"])
            return response(201, {"upload_id": "same-session"})
        if not state["assembling"]:
            state["assembling"] = True
            raise requests.ConnectionError("completion response lost during leader change")
        traffic.stop.set()
        return response(200, {"blob_id": "confirmed"})

    def get(*args, **kwargs):
        return response(200, {"state": "ASSEMBLING" if state["assembling"] else "OPEN",
            "size": state["size"], "sha256": state["sha256"],
            "parts": [{"number": 0, "size": state["size"], "sha256": state["sha256"]}]})

    monkeypatch.setattr(drill, "loopback_session", lambda headers: nullcontext(SimpleNamespace(post=post, get=get)))
    traffic.run()
    assert not traffic.errors and len(traffic.objects) == 1
    assert traffic.objects[0]["blob_id"] == "confirmed"
    assert len(calls) == 4 and calls[0] == calls[2] and calls[1] == calls[3]
    assert calls[1][1] == calls[0][1] + "-complete"


def test_assembly_busy_retry_deadline_never_acknowledges_upload(tmp_path, monkeypatch):
    traffic = drill.Traffic(SimpleNamespace(), {}, tmp_path / "history.jsonl")
    times = iter([0, 61])
    monkeypatch.setattr(drill.time, "monotonic", lambda: next(times))

    def upload(*args):
        raise drill.TransientResponse("409 assembly_in_progress")

    monkeypatch.setattr(drill, "upload", upload)
    traffic.run()
    assert traffic.errors == ["baseline: 409 assembly_in_progress"]
    assert not traffic.objects and not traffic.path_history.exists()


def test_pending_membership_entry_preserves_queue_identity(monkeypatch):
    entry = {'seq': 7, 'admin_op_id': 'same-operation', 'op': 'cluster_change_membership', 'state': 'pending'}
    monkeypatch.setattr(drill, 'inspect_queue', lambda *a: {'entries': [dict(entry)], 'counts': {'blocked': 0, 'failed': 0}})
    assert drill.assert_same_pending_entry(SimpleNamespace(), 'node-1', entry) == entry


@pytest.mark.parametrize('str_failure', ['seq', 'admin_op_id', 'op', 'state', 'blocked', 'failed', 'extra_entry', 'missing_entry'])
def test_pending_membership_entry_rejects_replaced_or_failed_request(monkeypatch, str_failure):
    entry = {'seq': 7, 'admin_op_id': 'same-operation', 'op': 'cluster_change_membership', 'state': 'pending'}
    queue = {'entries': [dict(entry)], 'counts': {'blocked': 0, 'failed': 0}}
    if str_failure in entry:
        queue['entries'][0][str_failure] = 'changed'
    elif str_failure in queue['counts']:
        queue['counts'][str_failure] = 1
    elif str_failure == 'extra_entry':
        queue['entries'].append(dict(entry))
    else:
        queue['entries'].clear()
    monkeypatch.setattr(drill, 'inspect_queue', lambda *a: queue)
    with pytest.raises(AssertionError):
        drill.assert_same_pending_entry(SimpleNamespace(), 'node-1', entry)


def membership_state(n_index=20, voters=None, learners=None):
    return {'conf_index': n_index, 'committed_conf_index': n_index,
            'voters': sorted(voters or drill.smoke.k_nodes), 'learners': sorted(learners or [])}


def test_target_configuration_requires_common_committed_index(monkeypatch):
    state = membership_state(learners=['node-5'])
    monkeypatch.setattr(drill, 'committed_membership', lambda *a: dict(state))
    before = {node: membership_state(10) for node in drill.smoke.k_nodes}
    result = drill.assert_target_configuration(SimpleNamespace(), drill.smoke.k_nodes, drill.smoke.k_nodes, ['node-5'], before)
    assert result == {node: state for node in drill.smoke.k_nodes}


@pytest.mark.parametrize('str_failure', ['voters', 'learners', 'uncommitted', 'unchanged', 'divergent_index'])
def test_target_configuration_rejects_role_or_index_mismatches(monkeypatch, str_failure):
    states = {node: membership_state(20, learners=['node-5']) for node in drill.smoke.k_nodes}
    if str_failure in ('voters', 'learners'):
        states['node-2'][str_failure] = []
    elif str_failure == 'uncommitted':
        states['node-2']['conf_index'] = 21
    elif str_failure == 'unchanged':
        states['node-2'] = membership_state(10, learners=['node-5'])
    else:
        states['node-2'] = membership_state(21, learners=['node-5'])
    monkeypatch.setattr(drill, 'committed_membership', lambda cluster, node: states[node])
    before = {node: membership_state(10) for node in drill.smoke.k_nodes}
    with pytest.raises(AssertionError):
        drill.assert_target_configuration(SimpleNamespace(), drill.smoke.k_nodes, drill.smoke.k_nodes, ['node-5'], before)


@pytest.mark.parametrize('n_observe', [0, 2.9])
def test_candidate_boundary_observation_cannot_skip_negative_window(n_observe):
    with pytest.raises(AssertionError, match='观察窗口'):
        drill.observe_unavailable_candidate(SimpleNamespace(), 'node-5', 'node-1', {}, n_observe)
    with pytest.raises(AssertionError, match='观察窗口'):
        drill.membership_boundaries_drill(SimpleNamespace(), Path('new'), {}, [], n_observe=n_observe)


@pytest.mark.parametrize('str_failure', ['live_candidate', 'capability_reply', 'config_changed', 'halted_voter', 'unhealthy_voter'])
def test_unavailable_candidate_controls_cannot_mask_other_failures(monkeypatch, str_failure):
    before = {node: membership_state() for node in drill.smoke.k_nodes}
    cluster = SimpleNamespace(alive=lambda node: str_failure == 'live_candidate',
        metric=lambda *a: 1, probe_membership=lambda *a, **kw: {'command_version': 7} if str_failure == 'capability_reply' else None,
        ready=lambda node: (503 if str_failure == 'unhealthy_voter' else 200, {}))
    monkeypatch.setattr(drill, 'wait_until', lambda predicate, message: predicate())
    monkeypatch.setattr(drill, 'assert_membership_waiting', lambda *a: {'pending': 1})
    monkeypatch.setattr(drill, 'committed_membership', lambda cluster, node: membership_state(21) if str_failure == 'config_changed' else before[node])

    def check_halted(*args):
        assert str_failure != 'halted_voter'

    monkeypatch.setattr(drill, 'assert_candidate_not_halted', check_halted)
    with pytest.raises(AssertionError):
        drill.observe_unavailable_candidate(cluster, 'node-5', 'node-1', before)


def test_unavailable_candidate_requires_multiple_observations(monkeypatch):
    before = {node: membership_state() for node in drill.smoke.k_nodes}
    times = iter([0, 0, 5])
    cluster = SimpleNamespace(alive=lambda node: False, metric=lambda *a: 1,
        probe_membership=lambda *a, **kw: None, ready=lambda node: (200, {}))
    monkeypatch.setattr(drill.time, 'monotonic', lambda: next(times))
    monkeypatch.setattr(drill.time, 'sleep', lambda seconds: None)
    monkeypatch.setattr(drill, 'wait_until', lambda predicate, message: predicate())
    monkeypatch.setattr(drill, 'assert_membership_waiting', lambda *a: {'pending': 1})
    monkeypatch.setattr(drill, 'committed_membership', lambda cluster, node: before[node])
    monkeypatch.setattr(drill, 'assert_candidate_not_halted', lambda *a: None)
    with pytest.raises(AssertionError, match='单次 RPC 超时'):
        drill.observe_unavailable_candidate(cluster, 'node-5', 'node-1', before)


def test_unavailable_candidate_observation_records_multiple_stable_samples(monkeypatch):
    before = {node: membership_state() for node in drill.smoke.k_nodes}
    times = iter([0, 0, 1, 2, 4, 4])
    probes = []
    cluster = SimpleNamespace(alive=lambda node: False, metric=lambda *a: 1,
        probe_membership=lambda *a, **kw: (probes.append((a, kw)), None)[1], ready=lambda node: (200, {}))
    monkeypatch.setattr(drill.time, 'monotonic', lambda: next(times))
    monkeypatch.setattr(drill.time, 'sleep', lambda seconds: None)
    monkeypatch.setattr(drill, 'wait_until', lambda predicate, message: predicate())
    monkeypatch.setattr(drill, 'assert_membership_waiting', lambda *a: {'pending': 1})
    monkeypatch.setattr(drill, 'committed_membership', lambda cluster, node: before[node])
    monkeypatch.setattr(drill, 'assert_candidate_not_halted', lambda *a: None)
    result = drill.observe_unavailable_candidate(cluster, 'node-5', 'node-1', before)
    assert result == {'negative_samples': 3, 'observed_seconds': 4, 'waiting': {'pending': 1},
                      'candidate_alive': False, 'candidate_capability': None}
    assert len(probes) == 3 and all(kwargs == {'str_as': 'node-1'} for args, kwargs in probes)


def test_two_candidates_reserve_ten_distinct_ports_and_start_unreported(tmp_path):
    cluster = drill.VersionedCluster(tmp_path, Path('old'), v_candidates=['node-4', 'node-5'])
    try:
        ports = [*cluster.m_map_http.values(), *cluster.m_map_rpc.values()]
        assert len(set(ports)) == 10
        assert cluster.map_generation['node-5'] == 0 and not cluster.alive('node-5')
        assert drill.smoke.k_nodes == ['node-1', 'node-2', 'node-3']
        for port in ports:
            with socket.socket() as sock, pytest.raises(OSError):
                sock.bind(('127.0.0.1', port))
    finally:
        cluster.close()


@pytest.mark.parametrize('b_configured,n_generation', [(False, 0), (True, 1)])
def test_unknown_candidate_cannot_reuse_a_previously_started_identity(b_configured, n_generation):
    cluster = SimpleNamespace(candidates=['node-5'] if b_configured else [], map_generation={'node-5': n_generation})
    with pytest.raises(AssertionError):
        drill.membership_boundaries_drill(cluster, Path('new'), {}, [])


def test_candidate_configuration_waits_for_both_roles_and_committed_index(monkeypatch):
    expected = membership_state(30, learners=['node-5'])
    states = iter([membership_state(20), membership_state(29, learners=['node-5']), dict(expected)])
    calls = []

    def membership(cluster, node, str_as=None):
        calls.append((node, str_as))
        return next(states)

    def wait(predicate, message):
        assert not predicate(), 'Previously applied watermark does not prove admission'
        assert not predicate(), 'Matching roles with stale index do not prove admission'
        assert predicate()

    monkeypatch.setattr(drill, 'committed_membership', membership)
    monkeypatch.setattr(drill, 'wait_until', wait)
    drill.wait_candidate_configuration(SimpleNamespace(), 'node-5', 'node-1', expected)
    assert calls == [('node-5', 'node-1')] * 3


def test_candidate_configuration_does_not_turn_rpc_failure_into_success(monkeypatch):
    def membership(*args, **kwargs):
        raise AssertionError('Membership RPC unavailable')

    monkeypatch.setattr(drill, 'committed_membership', membership)
    monkeypatch.setattr(drill, 'wait_until', lambda predicate, message: predicate())
    with pytest.raises(AssertionError, match='RPC unavailable'):
        drill.wait_candidate_configuration(SimpleNamespace(), 'node-5', 'node-1', membership_state())


def test_committed_membership_can_use_current_voter_identity_before_admission():
    calls = []
    expected = drill.smoke._pb_varint(8, 42) + drill.smoke._pb_varint(9, 42) + drill.smoke._pb_bytes(10, b'node-1')

    def unary(target, path, message):
        calls.append((target, drill.request_identity(message)))
        return expected

    result = drill.committed_membership(SimpleNamespace(_unary=unary), 'node-5', str_as='node-1')
    assert calls == [('node-5', 'node-1')]
    assert result['committed_conf_index'] == 42


def test_cli_forwards_manifest_command_versions(monkeypatch, tmp_path):
    calls = []
    monkeypatch.setattr(drill.sys, "argv", ["drill", "--old-bin", "/old",
        "--new-bin", "/new", "--root", str(tmp_path / "root"),
        "--out", str(tmp_path / "result.json"), "--old-command-version", "4",
        "--new-command-version", "7"])
    def run(*args, **kwargs):
        calls.append(kwargs)
        return {"passed": True}
    monkeypatch.setattr(drill, "run_drill", run)
    drill.main()
    assert calls[0]["n_old"] == 4 and calls[0]["n_new"] == 7


def test_node_tls_includes_namespace_address(tmp_path):
    tls = drill.NodeTLS(tmp_path / "tls", ["node-1"], {"node-1": "10.203.7.11"})
    cert = drill.ssl._ssl._test_decode_cert(str(tls.leaves["node-1"] / "node.crt"))
    assert ("IP Address", "10.203.7.11") in cert["subjectAltName"]
    assert ("DNS", "node-1") in cert["subjectAltName"]


@pytest.mark.parametrize('n_old,op,expected', [
    (4, 'claim_repair_task_v2', True), (4, 'quality_workflow', True),
    (5, 'quality_workflow', True), (5, 'claim_repair_task_v2', False),
    (4, 'unknown_op', False), (7, 'quality_workflow', False),
])
def test_replay_requires_known_incompatible_operation(n_old, op, expected):
    event = {'event': 'engine.apply_halted', 'supported_command_version': n_old, 'op': op}
    assert drill.incompatible_replay_rejected([event], n_old) is expected
    assert not drill.incompatible_replay_rejected([dict(event, supported_command_version=99)], n_old)
    assert not drill.incompatible_replay_rejected([dict(event, event='unrelated')], n_old)


@pytest.mark.parametrize('status, code, parts, rejected', [
    (503, 'cluster_version_too_old', [], False),
    (200, '', [], True),
    (503, 'database_unavailable', [], True),
    (503, 'cluster_version_too_old', [{'number': 0}], True),
])
def test_atomic_upgrade_pause_requires_explicit_rejection_and_no_progress(monkeypatch, status, code, parts, rejected):
    old, new = Path('/old'), Path('/new')
    cluster = SimpleNamespace(map_binary={'node-1': old, 'node-2': new, 'node-3': old},
        http_url=lambda node, path: 'http://' + node + path)
    reads = []
    monkeypatch.setattr(drill, 'verify_objects', lambda c, objects, nodes: reads.append((objects, nodes)))
    class Session:
        def __enter__(self): return self
        def __exit__(self, *args): return None
        def post(self, *args, **kwargs): return response(201, {'upload_id': 'pending'})
        def put(self, *args, **kwargs): return response(status, {'error': {'code': code}})
        def get(self, *args, **kwargs): return response(200, {'state': 'OPEN', 'parts': parts})
    monkeypatch.setattr(drill, 'loopback_session', lambda _: Session())
    args = (cluster, old, new, {}, [{'blob_id': 'acknowledged'}], ['node-1', 'node-2'])
    if rejected:
        with pytest.raises(AssertionError): drill.observe_atomic_upload_pause(*args)
    else:
        result = drill.observe_atomic_upload_pause(*args)
        assert result['read_checks'] == 2 and result['acknowledged_new_uploads'] == 0
        assert result['rejections'] == [{'node': 'node-2', 'status': 503,
            'code': 'cluster_version_too_old', 'upload_id': 'pending', 'parts': []}]
    assert len(reads) == 1


def test_atomic_part_unknown_to_old_binary_is_valid_fail_stop_evidence():
    event = {'event': 'engine.apply_halted', 'supported_command_version': 7, 'op': 'put_upload_part_v2'}
    assert drill.incompatible_replay_rejected([event], 7)
    assert not drill.incompatible_replay_rejected([event], 8)
