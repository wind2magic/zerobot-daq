"""真实三节点 mTLS 轮换与旧 CA 拒绝，逐步检查业务读写和物理副本。"""
from __future__ import annotations

import json
import socket
import subprocess
import sys
from pathlib import Path
from types import SimpleNamespace

import pytest
import cluster_membership_smoke as smoke
import sp_server

sp_server.server_bin_or_skip()


@pytest.fixture
def drill(monkeypatch):
    monkeypatch.syspath_prepend(str(Path(__file__).resolve().parents[2] / "scripts"))
    import rotate_node_certificates_drill

    return rotate_node_certificates_drill


def fake_node(tmp_path, n_index=1, n_exit=None):
    return SimpleNamespace(
        str_node=f"node-{n_index}", path_root=tmp_path / f"node-{n_index}",
        n_http=10000 + n_index, n_rpc=11000 + n_index,
        proc=SimpleNamespace(pid=20000 + n_index, poll=lambda: n_exit),
        base_url=lambda: f"http://127.0.0.1:{10000 + n_index}",
    )


def test_readiness_records_every_node_after_a_failed_probe(drill, tmp_path, monkeypatch):
    v_calls = []
    v_nodes = [fake_node(tmp_path, n_index) for n_index in range(1, 4)]

    def request(str_method, str_url, *, n_timeout):
        assert 0 < n_timeout <= 1
        v_calls.append(str_url)
        if len(v_calls) == 1:
            return 503, {"database_detail": "尚未选出 Leader", "storage": True}
        return 200, {"status": "ok"}

    monkeypatch.setattr(drill, "http_request", request)
    path_trace = tmp_path / "readiness.jsonl"
    drill.wait_for_ready(v_nodes, "initial", path_trace)
    v_records = [json.loads(str_line) for str_line in path_trace.read_text().splitlines()]
    assert len(v_calls) == 6 and len(v_records) == 2
    assert [js_node["node"] for js_node in v_records[0]["nodes"]] == drill.k_nodes
    assert v_records[0]["nodes"][0]["response"]["database_detail"] == "尚未选出 Leader"
    assert all(js_node["status"] == 200 for js_node in v_records[1]["nodes"])
    assert all(js_record["phase"] == "initial" for js_record in v_records)


def test_readiness_network_timeout_respects_overall_deadline(drill, tmp_path, monkeypatch):
    v_now = [0.]
    v_timeouts = []

    def request(str_method, str_url, *, n_timeout):
        v_timeouts.append(n_timeout)
        v_now[0] += n_timeout
        raise TimeoutError("injected blocked readiness")

    monkeypatch.setattr(drill.time, "monotonic", lambda: v_now[0])
    monkeypatch.setattr(drill.time, "sleep", lambda n_seconds: v_now.__setitem__(0, v_now[0] + n_seconds))
    monkeypatch.setattr(drill, "http_request", request)
    path_trace = tmp_path / "readiness.jsonl"
    with pytest.raises(AssertionError, match="initial: 节点未就绪"):
        drill.wait_for_ready([fake_node(tmp_path, n_index) for n_index in range(1, 4)],
                             "initial", path_trace, n_timeout=.25)
    assert v_now[0] == .25 and v_timeouts == [.25]
    js_record = json.loads(path_trace.read_text())
    assert js_record["nodes"][0]["error"] == "TimeoutError: injected blocked readiness"


@pytest.mark.parametrize("b_missing", [False, True])
def test_readiness_stops_on_exited_or_missing_process(drill, tmp_path, monkeypatch, b_missing):
    node = fake_node(tmp_path, n_exit=7)
    if b_missing:
        node.proc = None

    def unexpected_request(*args, **kwargs):
        pytest.fail("readiness must not probe an exited process")

    monkeypatch.setattr(drill, "http_request", unexpected_request)
    path_trace = tmp_path / "readiness.jsonl"
    with pytest.raises(AssertionError, match="initial: 节点已退出"):
        drill.wait_for_ready([node], "initial", path_trace)
    js_state = json.loads(path_trace.read_text())["nodes"][0]
    assert js_state["exit"] == (None if b_missing else 7)
    assert js_state["http"] == node.n_http and js_state["rpc"] == node.n_rpc


def test_failure_snapshot_keeps_main_log_and_raft_metrics(drill, tmp_path, monkeypatch):
    node = fake_node(tmp_path, n_exit=7)
    node.path_root.mkdir()
    (node.path_root / "node.out").write_text("stderr TLS failure")
    (node.path_root / "node.log").write_text("x" * 7000 + "engine.node_rpc_start_failed")

    def request(*args, **kwargs):
        assert kwargs == {"n_timeout": 1, "b_binary": True}
        return 200, b"# HELP sp_raft_is_leader leader\nsp_raft_is_leader 0\nother_metric 1\n"

    monkeypatch.setattr(drill, "http_request", request)
    js_report = drill.failure_snapshot([node], "initial", "readiness", AssertionError("not ready"))
    assert js_report["phase"] == "initial" and js_report["stage"] == "readiness"
    assert js_report["error"] == "AssertionError: not ready"
    js_state = js_report["nodes"][0]
    assert js_state["raft_metrics"] == ["sp_raft_is_leader 0"]
    assert js_state["node.out"] == "stderr TLS failure"
    assert len(js_state["node.log"]) == 6000
    assert js_state["node.log"].endswith("engine.node_rpc_start_failed")
    assert js_state["exit"] == 7 and js_state["pid"] == node.proc.pid


def test_failure_snapshot_survives_unavailable_metrics_and_logs(drill, tmp_path, monkeypatch):
    def request(*args, **kwargs):
        raise ConnectionRefusedError("injected stopped listener")

    monkeypatch.setattr(drill, "http_request", request)
    js_state = drill.failure_snapshot([fake_node(tmp_path)], "initial", "readiness",
                                      AssertionError("original"))["nodes"][0]
    assert "ConnectionRefusedError" in js_state["metrics_error"]
    assert "FileNotFoundError" in js_state["node.out"]
    assert "FileNotFoundError" in js_state["node.log"]


@pytest.mark.parametrize("b_diagnostic_failure", [False, True])
def test_drill_failure_keeps_original_exception_and_cleans_up(
        drill, tmp_path, monkeypatch, capsys, b_diagnostic_failure):
    error_original = AssertionError("injected initial readiness failure")
    v_stopped = []
    v_launched = []

    def make_ca(path_tls, str_name):
        path_ca = path_tls / str_name
        path_ca.mkdir()
        (path_ca / "ca.crt").write_bytes(b"test-only CA")
        return path_ca

    def launch(node):
        v_launched.append(node)
        node.proc = SimpleNamespace(pid=20001, poll=lambda: None)

    def fail_ready(*args, **kwargs):
        raise error_original

    monkeypatch.setattr(drill, "make_ca", make_ca)
    monkeypatch.setattr(drill, "issue_leaf", lambda *args: tmp_path)
    monkeypatch.setattr(drill.TlsNode, "bootstrap", lambda node: None)
    monkeypatch.setattr(drill.TlsNode, "install_leaf", lambda *args: None)
    monkeypatch.setattr(drill.TlsNode, "launch", launch)
    monkeypatch.setattr(drill.TlsNode, "stop", lambda node: v_stopped.append(node.str_node))
    monkeypatch.setattr(drill, "wait_for_ready", fail_ready)
    monkeypatch.setattr(drill, "http_request", lambda *args, **kwargs: (200, b"sp_raft_is_leader 0\n"))
    if b_diagnostic_failure:
        fn_write_text = Path.write_text

        def write_text(path, *args, **kwargs):
            if path.name == "failure.json":
                raise OSError("injected diagnostic disk failure")
            return fn_write_text(path, *args, **kwargs)

        monkeypatch.setattr(Path, "write_text", write_text)
    path_root = tmp_path / "cluster"
    with pytest.raises(AssertionError) as caught:
        drill.run_drill(path_root)
    assert caught.value is error_original
    assert v_stopped == drill.k_nodes and len(v_launched) == 3
    for node in v_launched:
        for n_port in (node.n_http, node.n_rpc):
            with socket.socket() as sock:
                sock.bind(("127.0.0.1", n_port))
    if b_diagnostic_failure:
        assert "injected diagnostic disk failure" in capsys.readouterr().err
    else:
        js_failure = json.loads((path_root / "failure.json").read_text())
        assert js_failure["phase"] == "initial" and js_failure["stage"] == "readiness"
        assert js_failure["completed_phases"] == []
        assert len(js_failure["nodes"]) == 3
        assert js_failure["error"] == "AssertionError: injected initial readiness failure"


def test_certificate_drill_ports_remain_reserved_until_released(monkeypatch):
    monkeypatch.syspath_prepend(str(Path(__file__).resolve().parents[2] / "scripts"))
    import rotate_node_certificates_drill as drill

    guards, v_pairs = drill.reserve_node_ports()
    v_sockets = [sock for v_pair in v_pairs for sock in v_pair]
    try:
        v_addresses = [sock.getsockname() for sock in v_sockets]
        assert len(v_pairs) == 3 and all(len(v_pair) == 2 for v_pair in v_pairs)
        assert len(set(v_addresses)) == 6
        for address in v_addresses:
            with socket.socket() as probe, pytest.raises(OSError):
                probe.bind(address)
    finally:
        guards.close()
    assert all(sock.fileno() == -1 for sock in v_sockets)


def test_certificate_drill_port_reservations_close_on_failure(monkeypatch):
    monkeypatch.syspath_prepend(str(Path(__file__).resolve().parents[2] / "scripts"))
    import rotate_node_certificates_drill as drill

    fn_socket = socket.socket
    v_sockets = []

    def create_socket():
        if len(v_sockets) == 2:
            raise OSError("injected allocation failure")
        sock = fn_socket()
        v_sockets.append(sock)
        return sock

    monkeypatch.setattr(drill.socket, "socket", create_socket)
    with pytest.raises(OSError, match="injected allocation failure"):
        drill.reserve_node_ports()
    assert len(v_sockets) == 2
    assert all(sock.fileno() == -1 for sock in v_sockets)


@pytest.mark.parametrize("str_port,str_log_evidence", [
    ("http", "绑定 IPv4 监听地址失败"),
    ("rpc", "engine.node_rpc_start_failed"),
])
def test_certificate_drill_records_real_listener_conflict(
        drill, tmp_path, monkeypatch, str_port, str_log_evidence):
    smoke.node_rpc_or_skip()
    fn_launch = drill.TlsNode.launch
    v_processes = []
    path_root = tmp_path / "cluster"
    with socket.socket() as busy:
        def launch(node):
            if node.str_node == "node-1":
                busy.bind(("127.0.0.1", getattr(node, "n_" + str_port)))
            fn_launch(node)
            v_processes.append(node.proc)

        monkeypatch.setattr(drill.TlsNode, "launch", launch)
        with pytest.raises(AssertionError, match="initial: 节点已退出"):
            drill.run_drill(path_root)
    js_failure = json.loads((path_root / "failure.json").read_text())
    assert js_failure["phase"] == "initial" and js_failure["stage"] == "readiness"
    js_failed = next(js_node for js_node in js_failure["nodes"] if js_node["node"] == "node-1")
    assert js_failed["exit"] is not None and js_failed["exit"] != 0
    assert str_log_evidence in js_failed["node.out"] + js_failed["node.log"]
    assert len(v_processes) == 3 and all(proc.poll() is not None for proc in v_processes)
    v_records = [json.loads(str_line) for str_line in
                 (path_root / "readiness.jsonl").read_text().splitlines()]
    assert any(js_node.get("error") == "node process is not running"
               for js_record in v_records for js_node in js_record["nodes"])


def test_node_certificate_rotation_with_ca_overlap(tmp_path):
    smoke.node_rpc_or_skip()
    path_script = Path(__file__).resolve().parents[2] / "scripts" / "rotate_node_certificates_drill.py"
    path_report = tmp_path / "rotation.json"
    res = subprocess.run([sys.executable, str(path_script), "--root", str(tmp_path / "cluster"),
                          "--out", str(path_report)], capture_output=True, text=True, timeout=300)
    assert res.returncode == 0, res.stdout + res.stderr
    js_report = json.loads(path_report.read_text())
    assert js_report["scope"] == "single-host-loopback"
    assert js_report["old_ca_rejected"]
    assert [js_phase["phase"] for js_phase in js_report["phases"]] == [
        "initial",
        *(str_phase + "-" + str_node
          for str_phase in ("same-ca-renewal", "trust-both", "new-ca-leaf", "trust-new-only")
          for str_node in ("node-1", "node-2", "node-3")),
        "recovered-after-rejection",
    ]
    assert all(js_phase["replicas"] == 3 for js_phase in js_report["phases"])
    v_records = [json.loads(str_line) for str_line in
                 (tmp_path / "cluster" / "readiness.jsonl").read_text().splitlines()]
    assert set(js_record["phase"] for js_record in v_records) == set(
        js_phase["phase"] for js_phase in js_report["phases"])
    assert all(len(js_record["nodes"]) == 3 for js_record in v_records)
