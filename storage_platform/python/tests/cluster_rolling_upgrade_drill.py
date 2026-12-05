#!/usr/bin/env python3
"""真实二进制三节点升级；首笔上传前显式启用 cv=3 装配恢复，仅限新建回环现场。"""
from __future__ import annotations

import argparse
from contextlib import ExitStack
import hashlib
import json
import os
from pathlib import Path
import shutil
import socket
import ssl
import subprocess
import sys
import threading
import time
import uuid

import requests

import cluster_membership_smoke as smoke

k_admin = "rolling-upgrade-admin"
k_password = "rolling-upgrade-test-password"
k_retry_codes = {"service_unavailable", "database_unavailable"}


def binary_identity(path_bin: Path) -> dict:
    path_bin = path_bin.resolve(strict=True)
    if not path_bin.is_file() or not os.access(path_bin, os.X_OK):
        raise ValueError(f"不可执行的二进制：{path_bin}")
    with path_bin.open("rb") as h_file:
        str_digest = hashlib.file_digest(h_file, "sha256").hexdigest()
    return {"path": str(path_bin), "sha256": str_digest, "size": path_bin.stat().st_size}


def validate_binaries(path_old: Path, path_new: Path) -> dict:
    for str_name in ("SP_REPORT_COMMAND_VERSION", "SP_FAILPOINTS"):
        if os.environ.get(str_name):
            raise ValueError(f"真实升级演练不允许测试覆盖：{str_name}")
    js_bins = {"old": binary_identity(path_old), "new": binary_identity(path_new)}
    if js_bins["old"]["sha256"] == js_bins["new"]["sha256"]:
        raise ValueError("新旧二进制内容相同，不能作为混合版本演练")
    return js_bins


def wait_until(fn_condition, str_message: str, n_timeout: float = 60):
    tp_deadline = time.monotonic() + n_timeout
    while time.monotonic() < tp_deadline:
        if fn_condition():
            return
        time.sleep(.1)
    raise AssertionError(str_message)


def wait_supported_members(cluster, n_required, n_observe=3):
    assert n_observe >= 3, "能力观察不得少于三个刷新周期"
    tp_stable = None
    str_leader = None
    n_samples = 0
    js_capabilities = {}

    def stable():
        nonlocal tp_stable, str_leader, n_samples, js_capabilities
        js_capabilities = {node: cluster.probe_membership(node) for node in smoke.k_nodes}
        v_leaders = {cap.get("leader_id") for cap in js_capabilities.values() if cap}
        b_supported = all(cluster.alive(node) and cap and
                          cap.get("command_version", 0) >= n_required
                          for node, cap in js_capabilities.items())
        if not b_supported or len(v_leaders) != 1 or next(iter(v_leaders), None) not in smoke.k_nodes:
            tp_stable, str_leader, n_samples = None, None, 0
            return False
        str_current = next(iter(v_leaders))
        if tp_stable is None or str_current != str_leader:
            tp_stable, str_leader, n_samples = time.monotonic(), str_current, 0
        n_samples += 1
        return n_samples >= 2 and time.monotonic() - tp_stable >= n_observe

    # readiness 不保证 Leader 的周期能力表已刷新；此处仅观察 RPC，不提交业务。
    wait_until(stable, "启用前全成员能力未持续就绪")
    return {"leader": str_leader, "required_command_version": n_required,
            "observed_seconds": time.monotonic() - tp_stable,
            "samples": n_samples, "capabilities": js_capabilities}


def loopback_session(map_headers=None):
    session = requests.Session()
    # 本演练全部 HTTP 目标固定为 127.0.0.1；代理不能改变本机断连/重启的观察结果。
    session.trust_env = False
    session.headers.update(map_headers or {})
    return session


def assert_resumable_assembly(cluster, map_headers, b_require_enabled=False):
    js_flags = {}
    for str_node in smoke.k_nodes:
        n_status, js_body = cluster.request(str_node, "GET", "/v1/admin/features", None, map_headers, timeout=5)
        if n_status == 503 and js_body.get("error", {}).get("code") in k_retry_codes:
            return None
        assert n_status == 200, (str_node, n_status, js_body)
        js_flag = js_body.get("resumable_upload_assembly", {})
        assert isinstance(js_flag.get("enabled"), bool), (str_node, js_body)
        if b_require_enabled:
            assert js_flag["enabled"] is True, ("装配恢复协议已关闭", str_node, js_body)
        js_flags[str_node] = js_flag["enabled"]
    return js_flags if all(js_flags.values()) else None


def wait_resumable_assembly(cluster, map_headers):
    js_observed = {}

    def read_flags():
        js_flags = assert_resumable_assembly(cluster, map_headers, True)
        if js_flags:
            js_observed.update(js_flags)
        return js_flags

    # 沿用演练的有界只读等待；功能关闭、权限或版本业务拒绝不能被重试掩盖。
    wait_until(read_flags, "装配恢复协议读取暂态未在原等待预算内恢复")
    return js_observed


def enable_resumable_assembly(cluster, map_headers):
    # 旧 ASSEMBLING 没有租约，不能安全自动接管。必须在首笔上传前建立 cv=3 边界。
    js_observation = wait_supported_members(cluster, 3)
    str_key = uuid.uuid4().hex
    tp_deadline = time.monotonic() + 30
    while True:
        n_status, js_body = cluster.request(js_observation["leader"], "POST",
            "/v1/admin/features/resumable-upload-assembly", {},
            {**map_headers, "Idempotency-Key": str_key}, timeout=5)
        if (n_status == 503 and js_body.get("error", {}).get("code") in k_retry_codes
                and time.monotonic() < tp_deadline):
            time.sleep(.1)
            continue
        assert n_status == 200, (n_status, js_body)
        assert js_body.get("resumable_upload_assembly", {}).get("enabled") is True, js_body
        break
    wait_until(lambda: assert_resumable_assembly(cluster, map_headers),
               "装配恢复协议未在全部节点生效")
    return {"capability_observation": js_observation, "status": n_status,
            "enabled": True, "idempotency_key": str_key,
            "enabled_nodes": list(smoke.k_nodes)}


class NodeTLS:
    """Isolated test CA and node identities, including optional namespace IP SANs."""

    def __init__(self, path_root, v_nodes, map_addresses=None):
        self.root = path_root
        self.map_addresses = map_addresses or {}
        path_root.mkdir(mode=0o700)
        self.ca = self._ca("trusted")
        self.rogue_ca = self._ca("rogue")
        self.leaves = {node: self._leaf(node, self.ca, node) for node in v_nodes}
        self.rogue_leaf = self._leaf(v_nodes[0], self.rogue_ca, "rogue-node")

    @staticmethod
    def _openssl(*v_args):
        subprocess.run(["openssl", *map(str, v_args)], check=True,
                       capture_output=True, timeout=30)

    def _ca(self, str_name):
        path = self.root / str_name
        path.mkdir(mode=0o700)
        self._openssl("req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "2",
                      "-subj", f"/CN=upgrade-{str_name}", "-keyout", path / "ca.key",
                      "-out", path / "ca.crt")
        (path / "ca.key").chmod(0o600)
        return path

    def _leaf(self, str_node, path_ca, str_name):
        path = self.root / str_name
        path.mkdir(mode=0o700)
        self._openssl("req", "-newkey", "rsa:2048", "-nodes", "-subj", f"/CN={str_node}",
                      "-keyout", path / "node.key", "-out", path / "node.csr")
        (path / "node.key").chmod(0o600)
        (path / "node.ext").write_text(
            f"subjectAltName=DNS:{str_node},IP:{self.map_addresses.get(str_node, '127.0.0.1')}\n"
            "extendedKeyUsage=serverAuth,clientAuth\n")
        self._openssl("x509", "-req", "-in", path / "node.csr", "-CA", path_ca / "ca.crt",
                      "-CAkey", path_ca / "ca.key", "-CAcreateserial", "-days", "2",
                      "-extfile", path / "node.ext", "-out", path / "node.crt")
        return path

    def environment(self, str_node):
        path = self.leaves[str_node]
        return {"CLUSTER_CA_CERT": str(self.ca / "ca.crt"),
                "NODE_CERT": str(path / "node.crt"), "NODE_KEY": str(path / "node.key"),
                "SP_RPC_CERT_IDENTITY_MODE": "enforce", "SP_RPC_REQUIRE_CERT_IDENTITY": "1"}

    def context(self, str_node=None, *, b_rogue=False, b_wrong_ca=False):
        context = ssl.create_default_context(cafile=str(
            (self.rogue_ca if b_wrong_ca else self.ca) / "ca.crt"))
        context.minimum_version = ssl.TLSVersion.TLSv1_2
        context.set_alpn_protocols(["h2"])
        if str_node is not None:
            path = self.rogue_leaf if b_rogue else self.leaves[str_node]
            context.load_cert_chain(str(path / "node.crt"), str(path / "node.key"))
        return context

    def evidence(self):
        return {"ca_sha256": hashlib.sha256((self.ca / "ca.crt").read_bytes()).hexdigest(),
                "nodes": {node: hashlib.sha256(ssl.PEM_cert_to_DER_cert(
                    (path / "node.crt").read_text())).hexdigest()
                          for node, path in self.leaves.items()},
                "certificate_identity": "enforce", "server_verification": "CA and node DNS SAN"}


class GrpcMTLS(smoke.GrpcH2C):
    def __init__(self, str_host, n_port, context, str_server, n_timeout=5):
        self.m_str_host, self.m_n_port = str_server, n_port
        sock = socket.create_connection((str_host, n_port), timeout=n_timeout)
        self.m_sock = sock
        try:
            sock.settimeout(n_timeout)
            sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
            self.m_sock = context.wrap_socket(sock, server_hostname=str_server)
            if self.m_sock.selected_alpn_protocol() != "h2":
                raise ValueError("节点 TLS 未协商 h2")
            self.m_by_buf = b""
            self.m_n_next_stream = 1
            self.m_sock.sendall(self.k_preface + self._frame(0x4, 0, 0, b""))
        except BaseException:
            self.m_sock.close()
            sock.close()
            raise

    def _request_headers(self, str_path):
        by_headers = super()._request_headers(str_path)
        return by_headers[:1] + b"\x87" + by_headers[2:]  # :scheme https


def request_identity(by_message):
    v_headers = [value for field, wire, value in smoke.pb_parse(by_message) if (field, wire) == (1, 2)]
    if len(v_headers) != 1:
        raise ValueError("RPC 必须有唯一 RequestHeader")
    v_ids = [value.decode() for field, wire, value in smoke.pb_parse(v_headers[0]) if (field, wire) == (2, 2)]
    if len(v_ids) != 1 or not v_ids[0]:
        raise ValueError("RPC 必须有唯一调用节点身份")
    return v_ids[0]


class VersionedCluster(smoke.Cluster):
    def __init__(self, path_root: Path, path_old: Path, v_candidates=(), node_tls=None):
        super().__init__(path_root, path_old, {"GC_GRACE_SECONDS": "3600"})
        self.node_tls = node_tls
        self.candidates = tuple(v_candidates)
        v_nodes = [*smoke.k_nodes, *self.candidates]
        if len(set(v_nodes)) != len(v_nodes):
            raise ValueError("候选节点与已有节点不得重复")
        self.m_map_root.update({node: self.m_path_root / node for node in self.candidates})
        self.map_binary = {str_node: path_old for str_node in v_nodes}
        self.map_generation = {str_node: 0 for str_node in v_nodes}
        self.port_guards = ExitStack()
        self.map_reserved = {}
        try:
            for str_node in v_nodes:
                v_pair = []
                for map_ports in (self.m_map_http, self.m_map_rpc):
                    sock = self.port_guards.enter_context(socket.socket())
                    sock.bind(("127.0.0.1", 0))
                    map_ports[str_node] = sock.getsockname()[1]
                    v_pair.append(sock)
                self.map_reserved[str_node] = v_pair
        except Exception:
            self.port_guards.close()
            raise

    def _endpoints(self):
        return ",".join(f"{node}=127.0.0.1:{port}" for node, port in self.m_map_rpc.items())

    def start(self, str_node):
        if str_node in self.m_map_proc:
            raise AssertionError(f"重复启动：{str_node}")
        for sock in self.map_reserved.pop(str_node, []):
            sock.close()
        path_out = self.m_path_root / f"{str_node}.out"
        if path_out.exists():
            path_history = self.m_path_root / "process-history"
            path_history.mkdir(exist_ok=True)
            shutil.copy2(path_out, path_history / f"{str_node}-{self.map_generation[str_node]}.out")
        self.map_generation[str_node] += 1
        path_previous = self.m_path_bin
        map_previous = self.m_map_extra
        try:
            self.m_path_bin = self.map_binary[str_node]
            self.m_map_extra = {**map_previous, **(self.node_tls.environment(str_node) if self.node_tls else {})}
            if str_node in self.candidates:
                self.m_map_root[str_node].mkdir(parents=True, exist_ok=True)
                self.m_map_extra["CLUSTER_NODES"] = ",".join(self.map_binary)
            super().start(str_node)
        finally:
            self.m_path_bin = path_previous
            self.m_map_extra = map_previous

    def rpc(self, str_node, n_timeout=10, str_as=None):
        if self.node_tls is None:
            return super().rpc(str_node, n_timeout)
        str_as = str_as or str_node
        key = (str_node, str_as)
        if key not in self.m_map_rpc_client:
            self.m_map_rpc_client[key] = GrpcMTLS("127.0.0.1", self.m_map_rpc[str_node],
                self.node_tls.context(str_as), str_node, n_timeout)
        return self.m_map_rpc_client[key]

    def _drop_client(self, str_node):
        for key in list(self.m_map_rpc_client):
            if key == str_node or (isinstance(key, tuple) and key[0] == str_node):
                self.m_map_rpc_client.pop(key).close()

    def _unary(self, str_node, str_path, by_message):
        if self.node_tls is None:
            return super()._unary(str_node, str_path, by_message)
        str_as = request_identity(by_message)
        try:
            return self.rpc(str_node, str_as=str_as).unary(str_path, by_message)
        except (OSError, ConnectionError, ValueError):
            self._drop_client(str_node)
            return None

    def enqueue_change(self, str_node, v_voters, v_learners=()):
        path_previous = self.m_path_bin
        try:
            self.m_path_bin = self.map_binary[str_node]
            return super().enqueue_change(str_node, v_voters, v_learners)
        finally:
            self.m_path_bin = path_previous

    def request(self, str_node, str_method, str_path, js_body=None, map_headers=None,
                timeout=30, b_binary=False):
        with loopback_session(map_headers) as session:
            res = session.request(str_method, self.http_url(str_node, str_path),
                                  json=js_body, timeout=timeout)
            if b_binary:
                return res.status_code, res.content
            try:
                js_body = res.json() if res.content else {}
            except ValueError:
                js_body = {"raw": res.text}
            return res.status_code, js_body

    def close(self):
        self.port_guards.close()
        self.stop_all()
        for client in self.m_map_rpc_client.values():
            client.close()
        self.m_map_rpc_client.clear()


def tls_transport_checks(cluster, str_node):
    """Reject insecure callers; timeouts cannot serve as rejection evidence."""
    tls = cluster.node_tls
    str_path = "/sp.rpc.ControlService/Membership"
    by_request = smoke.pb_membership("node-1")
    assert cluster.probe_membership(str_node, str_as="node-1")
    client = cluster.rpc(str_node, str_as="node-1")
    str_peer = hashlib.sha256(client.m_sock.getpeercert(binary_form=True)).hexdigest()
    assert str_peer == tls.evidence()["nodes"][str_node]
    js_result = {"node": str_node, "peer_sha256": str_peer,
                 "tls_version": client.m_sock.version(),
                 "alpn": client.m_sock.selected_alpn_protocol(), "rejected": {}}
    for str_case in ("plaintext", "no_client_certificate", "rogue_client_ca",
                     "identity_mismatch", "wrong_server_ca", "wrong_server_hostname"):
        client = None
        b_verify = str_case in ("wrong_server_ca", "wrong_server_hostname")
        try:
            if str_case == "plaintext":
                client = smoke.GrpcH2C("127.0.0.1", cluster.m_map_rpc[str_node], 3)
            else:
                str_as = None if str_case == "no_client_certificate" else (
                    "node-2" if str_case == "identity_mismatch" else "node-1")
                context = tls.context(str_as, b_rogue=str_case == "rogue_client_ca",
                                      b_wrong_ca=str_case == "wrong_server_ca")
                client = GrpcMTLS("127.0.0.1", cluster.m_map_rpc[str_node], context,
                    "wrong-node.invalid" if str_case == "wrong_server_hostname" else str_node, 3)
            by_response = client.unary(str_path, by_request)
            assert not b_verify, f"{str_case}: 服务端证书验证未拒绝"
            assert by_response is None, (str_case, by_response)
            js_result["rejected"][str_case] = "no RPC response"
        except ssl.SSLCertVerificationError as exc:
            assert b_verify, (str_case, str(exc))
            js_result["rejected"][str_case] = f"{type(exc).__name__}: {exc}"
        except (ssl.SSLError, ConnectionError) as exc:
            assert not b_verify, (str_case, str(exc))
            js_result["rejected"][str_case] = f"{type(exc).__name__}: {exc}"
        finally:
            if client is not None:
                client.close()
    # A cached connection alone is insufficient: repeat on a fresh verified connection.
    cluster._drop_client(str_node)
    assert cluster.probe_membership(str_node, str_as="node-1")
    return js_result


def committed_membership(cluster, str_node, str_as=None):
    by_result = cluster._unary(str_node, "/sp.rpc.ControlService/Membership",
                               smoke.pb_membership(str_as or str_node))
    assert by_result is not None, f"{str_node}: 成员 RPC 不可达"
    js_state = {"conf_index": 0, "committed_conf_index": 0, "voters": [], "learners": []}
    for n_field, n_wire, value in smoke.pb_parse(by_result):
        if n_wire == 0 and n_field in (8, 9):
            js_state["conf_index" if n_field == 8 else "committed_conf_index"] = value
        elif n_wire == 2 and n_field in (10, 11):
            js_state["voters" if n_field == 10 else "learners"].append(value.decode())
    js_state["voters"].sort()
    js_state["learners"].sort()
    return js_state


def inspect_queue(cluster, str_node):
    assert not cluster.alive(str_node), "管理队列只允许停机检查"
    res = subprocess.run([str(cluster.map_binary[str_node]), "inspect-admin-queue", "--json"],
        env=smoke._child_env({"STORAGE_ROOT": str(cluster.m_map_root[str_node])}),
        capture_output=True, text=True, check=True, timeout=30)
    return json.loads(res.stdout)


def assert_same_pending_entry(cluster, str_node, js_original):
    js_queue = inspect_queue(cluster, str_node)
    assert len(js_queue["entries"]) == 1, js_queue
    assert js_queue["counts"]["blocked"] == 0 and js_queue["counts"]["failed"] == 0, js_queue
    js_entry = js_queue["entries"][0]
    for str_key in ("seq", "admin_op_id", "op"):
        assert js_entry[str_key] == js_original[str_key], (str_key, js_original, js_entry)
    assert js_entry["state"] == "pending", js_entry
    return js_entry


class TransientResponse(Exception):
    pass


def expect_response(res, n_expected):
    if res.status_code == 503 and res.json().get("error", {}).get("code") in k_retry_codes:
        raise TransientResponse(res.text)
    assert res.status_code == n_expected, (res.url, res.status_code, res.text)
    return res.json()


def upload(session, cluster, str_node, str_key, by_data):
    str_sha = hashlib.sha256(by_data).hexdigest()
    str_url = cluster.http_url(str_node, "/v1/uploads")
    js_created = expect_response(session.post(str_url, json={"size": len(by_data), "sha256": str_sha},
        headers={"Idempotency-Key": str_key}, timeout=5), 201)
    str_url += "/" + js_created["upload_id"]
    js_session = expect_response(session.get(str_url, timeout=5), 200)
    assert js_session["sha256"] == str_sha and js_session["size"] == len(by_data)
    if js_session["state"] == "COMPLETE":
        return {"blob_id": js_session["blob_id"], "data": by_data}
    assert js_session["state"] in ("OPEN", "ASSEMBLING"), js_session
    assert js_created.get("part_size", len(by_data)) >= len(by_data)
    v_parts = js_session.get("parts", [])
    if v_parts:
        assert len(v_parts) == 1 and v_parts[0]["number"] == 0
        assert v_parts[0]["size"] == len(by_data) and v_parts[0]["sha256"] == str_sha
    else:
        assert js_session["state"] == "OPEN", "ASSEMBLING 会话不得缺少已验证分片"
        expect_response(session.put(str_url + "/parts/0", data=by_data,
            headers={"X-Content-SHA256": str_sha}, timeout=5), 200)
    res = session.post(str_url + "/complete", json={},
                       headers={"Idempotency-Key": str_key + "-complete"}, timeout=5)
    # API 仅允许 complete 的这一种 409 重试；沿用 Traffic 的同键、限时恢复。
    if res.status_code == 409 and res.json().get("error", {}).get("code") == "assembly_in_progress":
        raise TransientResponse(res.text)
    js_completed = expect_response(res, 200)
    return {"blob_id": js_completed["blob_id"], "data": by_data}


class Traffic:
    def __init__(self, cluster, map_headers, path_history):
        self.cluster = cluster
        self.headers = map_headers
        self.path_history = path_history
        self.lock = threading.Lock()
        self.stop = threading.Event()
        self.phase = "baseline"
        self.targets = list(smoke.k_nodes)
        self.objects = []
        self.errors = []
        self.thread = threading.Thread(target=self.run, name="upgrade-writes")

    def set_phase(self, str_phase, v_targets):
        with self.lock:
            self.phase, self.targets = str_phase, list(v_targets)

    def run(self):
        with loopback_session(self.headers) as session:
            n_sequence = 0
            while not self.stop.is_set():
                with self.lock:
                    str_phase = self.phase
                    str_node = self.targets[n_sequence % len(self.targets)]
                str_key = uuid.uuid4().hex
                by_data = hashlib.sha256(str_key.encode()).digest() * 128
                tp_deadline = time.monotonic() + 60
                while not self.stop.is_set():
                    try:
                        with self.lock:
                            if str_node not in self.targets:
                                str_node = self.targets[0]
                        js_object = upload(session, self.cluster, str_node, str_key, by_data)
                        js_object.update(phase=str_phase, node=str_node, acknowledged_at=time.monotonic())
                        with self.lock:
                            self.objects.append(js_object)
                        with self.path_history.open("a") as h_log:
                            h_log.write(json.dumps({"phase": str_phase, "node": str_node,
                                "blob_id": js_object["blob_id"], "sha256": hashlib.sha256(by_data).hexdigest(),
                                "time": time.time()}) + "\n")
                        break
                    except (TransientResponse, requests.ConnectionError, requests.Timeout) as exc:
                        if time.monotonic() >= tp_deadline:
                            with self.lock:
                                self.errors.append(f"{str_phase}: {exc}")
                            return
                        self.stop.wait(.1)
                    except Exception as exc:
                        with self.lock:
                            self.errors.append(f"{str_phase}: {type(exc).__name__}: {exc}")
                        return
                n_sequence += 1
                self.stop.wait(.1)

    def wait_writes(self, str_phase, n_count=2, n_min_seconds=0):
        tp_started = time.monotonic()
        def complete():
            with self.lock:
                assert not self.errors, self.errors
                v_objects = [obj for obj in self.objects if obj["phase"] == str_phase]
                return (len(v_objects) >= n_count and
                        (n_min_seconds == 0 or any(obj["acknowledged_at"] >= tp_started + n_min_seconds
                                                   for obj in v_objects)))
        wait_until(complete, f"{str_phase}: 没有确认足够的持续写入")
        with self.lock:
            return {"phase": str_phase, "minimum_seconds": n_min_seconds,
                    "observed_seconds": time.monotonic() - tp_started,
                    "acknowledged_objects": sum(obj["phase"] == str_phase for obj in self.objects)}

    def finish(self):
        self.stop.set()
        self.thread.join(timeout=20)
        assert not self.thread.is_alive(), "持续写线程未退出"
        assert not self.errors, self.errors


def verify_objects(cluster, v_objects, v_nodes=None):
    v_nodes = list(smoke.k_nodes if v_nodes is None else v_nodes)
    def chunk_path(str_node, js_object):
        str_sha = hashlib.sha256(js_object["data"]).hexdigest()
        return cluster.m_map_root[str_node] / "chunks" / str_sha[:2] / str_sha[2:4] / (str_sha + ".chunk")
    wait_until(lambda: all(chunk_path(node, obj).is_file() for node in v_nodes for obj in v_objects),
               "确认写入未形成选定节点的物理副本")
    for str_node in v_nodes:
        for js_object in v_objects:
            assert chunk_path(str_node, js_object).read_bytes() == js_object["data"]
            tp_deadline = time.monotonic() + 30
            while True:
                n_status, by_data = cluster.read_blob(str_node, js_object["blob_id"])
                if n_status == 503 and time.monotonic() < tp_deadline:
                    assert json.loads(by_data)["error"]["code"] in k_retry_codes
                    time.sleep(.1)
                    continue
                assert n_status == 200 and by_data == js_object["data"], (str_node, n_status, by_data[:200])
                break


def assert_candidate_not_halted(cluster, str_node):
    js_metrics = cluster.metrics(str_node)
    assert js_metrics.get("sp_failpoints_enabled") == 0, "候选指标不可用或启用了 failpoints"
    # 该 gauge 只在 halt 时设为 1；正常节点可能不发布，不能把缺指标误判为已 halt。
    assert js_metrics.get("sp_apply_halted") in (None, 0), "不得以 apply 崩溃代替准入拒绝"
    assert not any(event.get("event") == "engine.apply_halted" for event in cluster.log_events(str_node))
    return js_metrics.get("sp_apply_halted")


def assert_membership_waiting(cluster, str_node):
    js_metrics = cluster.metrics(str_node)
    assert js_metrics.get("sp_admin_queue_pending") == 1
    # blocked gauge 与 halt 一样，仅发生状态变化后才发布；缺值不能替代 pending 证据。
    assert js_metrics.get("sp_admin_queue_blocked") in (None, 0)
    n_status, js_ready = cluster.ready(str_node)
    assert n_status == 503, (n_status, js_ready)
    js_membership = cluster.probe_membership(str_node)
    assert js_membership and js_membership["leader_id"] == str_node, "等待不能由失去 Leader 身份造成"
    assert not any(event.get("event") == "engine.admin_queue_blocked" for event in cluster.log_events(str_node))
    return {"pending": 1, "blocked_metric": js_metrics.get("sp_admin_queue_blocked"),
            "ready_status": n_status, "readiness": js_ready, "leader": js_membership["leader_id"]}


def learner_admission_drill(cluster, path_new, n_old=5, n_new=8, n_observe=4):
    assert n_observe >= 3, "负向观察窗口不得小于三个能力刷新周期"
    assert n_old < n_new, "旧候选版本必须低于实际应用水位"
    str_candidate = "node-4"
    str_submit = min(smoke.k_nodes)
    js_before = {node: committed_membership(cluster, node) for node in smoke.k_nodes}
    assert all(state["voters"] == smoke.k_nodes and not state["learners"] for state in js_before.values())
    assert all(cluster.metric(node, "sp_commands_max_version") == n_new for node in smoke.k_nodes)
    js_evidence = {"candidate": str_candidate, "before": js_before}

    def record(str_stage, **js_fields):
        js_evidence.update(stage=str_stage, **js_fields)
        (cluster.m_path_root / "learner-admission.json").write_text(json.dumps(js_evidence, indent=2) + "\n")
        print(str_stage, flush=True)

    cluster.stop_all()
    n_rc, str_out, str_err = cluster.enqueue_change(str_submit, smoke.k_nodes, [str_candidate])
    assert n_rc == 0, (n_rc, str_out, str_err)
    js_queued = inspect_queue(cluster, str_submit)
    v_entries = js_queued["entries"]
    assert len(v_entries) == 1 and v_entries[0]["op"] == "cluster_change_membership", js_queued
    js_entry = v_entries[0]
    assert js_entry["state"] == "pending", js_entry
    record("learner-request-queued", queue_entry=js_entry)
    cluster.start_all()
    cluster.start(str_candidate)
    assert cluster.wait_leader(smoke.k_nodes, n_timeout=30) == str_submit, "入队节点必须实际成为 Leader"
    v_other = [node for node in smoke.k_nodes if node != str_submit]
    assert cluster.wait_ready(v_other, n_timeout=60)

    def candidate_capability(n_expected):
        assert cluster.alive(str_candidate), "候选节点已经退出"
        js_capability = cluster.probe_membership(str_candidate, str_as=str_submit)
        return js_capability if js_capability and js_capability["command_version"] == n_expected else None

    wait_until(lambda: candidate_capability(n_old), "真实旧候选节点未上报预期版本")
    wait_until(lambda: cluster.metric(str_submit, "sp_admin_queue_pending") == 1, "成员变更未保持等待")
    tp_started = time.monotonic()
    n_samples = 0
    while time.monotonic() - tp_started < n_observe:
        assert candidate_capability(n_old), "旧候选能力查询中断"
        assert_candidate_not_halted(cluster, str_candidate)
        js_waiting = assert_membership_waiting(cluster, str_submit)
        assert {node: committed_membership(cluster, node) for node in smoke.k_nodes} == js_before
        n_samples += 1
        time.sleep(.2)
    n_observed = time.monotonic() - tp_started
    cluster.stop_all()
    js_pending_entry = assert_same_pending_entry(cluster, str_submit, js_entry)
    record("old-learner-admission-rejected", old_command_version=n_old, pending_queue_entry=js_pending_entry,
           negative_samples=n_samples, negative_observed_seconds=n_observed, waiting=js_waiting)
    # 同一目录、身份、端点和队列请求，只更换候选二进制作为准入正对照。
    cluster.map_binary[str_candidate] = path_new
    cluster.start_all()
    cluster.start(str_candidate)
    assert cluster.wait_leader(smoke.k_nodes, n_timeout=30) == str_submit
    wait_until(lambda: candidate_capability(n_new), "升级后的候选节点未上报新版本")
    assert cluster.wait_ready(smoke.k_nodes, n_timeout=60), "同一队列未在候选升级后完成"
    js_admitted = {node: committed_membership(cluster, node) for node in smoke.k_nodes}
    for node, state in js_admitted.items():
        assert state["voters"] == smoke.k_nodes and state["learners"] == [str_candidate], state
        assert state["conf_index"] == state["committed_conf_index"] > js_before[node]["committed_conf_index"]
    wait_until(lambda: cluster.metric(str_candidate, "sp_commands_max_version") == n_new,
               "新 learner 未追平版本水位")
    wait_candidate_configuration(cluster, str_candidate, str_submit, js_admitted[str_submit])
    assert_candidate_not_halted(cluster, str_candidate)
    record("upgraded-learner-admitted", admitted=js_admitted, required_command_version=n_new)
    cluster.stop_all()
    js_drained = inspect_queue(cluster, str_submit)
    assert not js_drained["entries"], js_drained
    cluster.start_all()
    cluster.start(str_candidate)
    assert cluster.wait_ready(smoke.k_nodes, n_timeout=60)
    assert {node: committed_membership(cluster, node) for node in smoke.k_nodes} == js_admitted
    wait_candidate_configuration(cluster, str_candidate, str_submit, js_admitted[str_submit])
    js_candidate = committed_membership(cluster, str_candidate)
    assert js_candidate == js_admitted[str_submit], js_candidate
    # 正对照完成后用正式成员变更移除 learner，恢复原三 voter 演练拓扑。
    cluster.stop_all()
    n_rc, str_out, str_err = cluster.enqueue_change(str_submit, smoke.k_nodes)
    assert n_rc == 0, (n_rc, str_out, str_err)
    cluster.start_all()
    cluster.start(str_candidate)
    assert cluster.wait_ready(smoke.k_nodes, n_timeout=60)
    js_removed = {node: committed_membership(cluster, node) for node in smoke.k_nodes}
    for node, state in js_removed.items():
        assert state["voters"] == smoke.k_nodes and not state["learners"], state
        assert state["committed_conf_index"] > js_admitted[node]["committed_conf_index"]
    cluster.stop(str_candidate)
    record("learner-admission-complete", removed=js_removed, queue_drained=True, learner_persisted_after_restart=True)
    return {"candidate": str_candidate, "old_command_version": n_old, "required_command_version": n_new,
            "negative_samples": n_samples, "negative_observed_seconds": n_observed,
            "before": js_before, "pending_queue_entry": js_pending_entry, "admitted": js_admitted,
            "waiting": js_waiting,
            "queue_drained": True, "learner_persisted_after_restart": True, "removed": js_removed}


def observe_unavailable_candidate(cluster, str_candidate, str_submit, js_before, n_observe=4):
    assert n_observe >= 3, "负向观察窗口不得小于三个能力刷新周期"
    assert not cluster.alive(str_candidate), "本阶段要求候选确实离线"
    wait_until(lambda: cluster.metric(str_submit, "sp_admin_queue_pending") == 1, "成员队列未保持等待")
    tp_started = time.monotonic()
    n_samples = 0
    while time.monotonic() - tp_started < n_observe:
        assert not cluster.alive(str_candidate), "观察期间不得自动恢复候选"
        assert cluster.probe_membership(str_candidate, str_as=str_submit) is None, "离线端点仍返回能力"
        js_waiting = assert_membership_waiting(cluster, str_submit)
        assert {node: committed_membership(cluster, node) for node in smoke.k_nodes} == js_before
        for node in smoke.k_nodes:
            assert_candidate_not_halted(cluster, node)
            if node != str_submit:
                assert cluster.ready(node)[0] == 200, (node, cluster.ready(node))
        n_samples += 1
        time.sleep(.2)
    assert n_samples >= 2, "单次 RPC 超时不能替代持续配置核对"
    return {"negative_samples": n_samples, "observed_seconds": time.monotonic() - tp_started,
            "waiting": js_waiting, "candidate_alive": False, "candidate_capability": None}


def assert_target_configuration(cluster, v_nodes, v_voters, v_learners, js_previous=None):
    js_states = {node: committed_membership(cluster, node) for node in v_nodes}
    for node, state in js_states.items():
        assert state["voters"] == sorted(v_voters) and state["learners"] == sorted(v_learners), (node, state)
        assert state["conf_index"] == state["committed_conf_index"], (node, state)
        if js_previous is not None:
            assert state["committed_conf_index"] > js_previous[node]["committed_conf_index"], (node, state)
    assert len({state["committed_conf_index"] for state in js_states.values()}) == 1, js_states
    return js_states


def wait_candidate_configuration(cluster, str_candidate, str_caller, js_expected):
    # 水位 7 可能先于更晚的准入配置到达；候选尚未应用准入时不能自称现任成员。
    wait_until(lambda: committed_membership(cluster, str_candidate, str_as=str_caller) == js_expected,
               "候选未应用完整的已提交成员配置")


def assert_account_write_gated(cluster, str_node, map_headers):
    def rejections():
        return sum(event.get("event") == "engine.command_version_rejected" and
                   event.get("command_version") == 7 for event in cluster.log_events(str_node))
    n_before = rejections()
    by_data = b"offline-voter-account-write-must-be-gated"
    n_status, js_body = cluster.request(str_node, "POST", "/v1/uploads",
        {"size": len(by_data), "sha256": hashlib.sha256(by_data).hexdigest()},
        {**map_headers, "Idempotency-Key": uuid.uuid4().hex}, timeout=5)
    str_code = js_body.get("error", {}).get("code")
    assert n_status == 503 and str_code in {"cluster_version_too_old", "database_unavailable"}, (n_status, js_body)
    assert rejections() > n_before, "503 必须由本次 cv=7 拒绝日志佐证，不能当作 quorum 失败"
    return {"status": n_status, "code": str_code, "rejected_command_version": 7}


def membership_boundaries_drill(cluster, path_new, map_headers, v_acknowledged, n_new=8, n_observe=4):
    assert n_observe >= 3, "负向观察窗口不得小于三个能力刷新周期"
    str_candidate, str_submit = "node-5", min(smoke.k_nodes)
    assert str_candidate in cluster.candidates and cluster.map_generation[str_candidate] == 0
    assert all(cluster.metric(node, "sp_commands_max_version") == n_new for node in smoke.k_nodes)
    js_before = assert_target_configuration(cluster, smoke.k_nodes, smoke.k_nodes, [])
    js_evidence = {"candidate": str_candidate, "required_command_version": n_new, "before": js_before}

    def record(str_stage, **fields):
        js_evidence.update(stage=str_stage, **fields)
        (cluster.m_path_root / "membership-boundaries.json").write_text(json.dumps(js_evidence, indent=2) + "\n")
        print(str_stage, flush=True)

    def queue(v_voters, v_learners=()):
        cluster.stop_all()
        n_rc, str_out, str_err = cluster.enqueue_change(str_submit, v_voters, v_learners)
        assert n_rc == 0, (n_rc, str_out, str_err)
        js_queue = inspect_queue(cluster, str_submit)
        assert len(js_queue["entries"]) == 1, js_queue
        js_entry = js_queue["entries"][0]
        assert js_entry["op"] == "cluster_change_membership" and js_entry["state"] == "pending", js_entry
        return js_entry

    def start_pending():
        cluster.start_all()
        assert cluster.wait_leader(smoke.k_nodes, n_timeout=30) == str_submit
        assert cluster.wait_ready([node for node in smoke.k_nodes if node != str_submit], n_timeout=60)

    js_entry = queue(smoke.k_nodes, [str_candidate])
    start_pending()
    js_unknown = observe_unavailable_candidate(cluster, str_candidate, str_submit, js_before, n_observe)
    cluster.stop_all()
    js_unknown["pending_queue_entry"] = assert_same_pending_entry(cluster, str_submit, js_entry)
    record("never-reported-candidate-waits", never_reported=js_unknown)
    # 仅候选运行时读取真实能力；三个 voter 均停机，不能提前提交原准入请求。
    cluster.map_binary[str_candidate] = path_new
    cluster.start(str_candidate)
    js_capability = None

    def supported_candidate():
        nonlocal js_capability
        assert cluster.alive(str_candidate)
        js_capability = cluster.probe_membership(str_candidate, str_as=str_submit)
        return js_capability and js_capability["command_version"] == n_new

    wait_until(supported_candidate, "真实候选未上报当前版本")
    cluster.stop(str_candidate)
    start_pending()
    js_offline = observe_unavailable_candidate(cluster, str_candidate, str_submit, js_before, n_observe)
    cluster.stop_all()
    js_offline["last_observed_command_version"] = js_capability["command_version"]
    js_offline["pending_queue_entry"] = assert_same_pending_entry(cluster, str_submit, js_entry)
    record("supported-but-offline-candidate-waits", previously_supported_offline=js_offline)
    # 同一请求、目录、身份与端点；只恢复候选连通性。
    cluster.start_all()
    cluster.start(str_candidate)
    assert cluster.wait_ready(smoke.k_nodes, n_timeout=60)
    js_admitted = assert_target_configuration(cluster, smoke.k_nodes, smoke.k_nodes, [str_candidate], js_before)
    wait_until(lambda: cluster.metric(str_candidate, "sp_commands_max_version") == n_new, "learner 未追平水位")
    wait_candidate_configuration(cluster, str_candidate, str_submit, js_admitted[str_submit])
    js_candidate = assert_target_configuration(cluster, [str_candidate], smoke.k_nodes, [str_candidate])
    assert js_candidate[str_candidate] == js_admitted[str_submit]
    cluster.stop_all()
    assert not inspect_queue(cluster, str_submit)["entries"]
    record("same-admission-request-completed", admitted=js_admitted, admission_queue_drained=True)
    # 已接纳 learner 离线时入队升票，不能因为此前上报过 cv=7 而提前变为 voter。
    v_promoted = [*smoke.k_nodes, str_candidate]
    js_promote_entry = queue(v_promoted)
    start_pending()
    js_promotion_wait = observe_unavailable_candidate(cluster, str_candidate, str_submit, js_admitted, n_observe)
    cluster.stop_all()
    js_promotion_wait["pending_queue_entry"] = assert_same_pending_entry(cluster, str_submit, js_promote_entry)
    record("offline-learner-promotion-waits", offline_promotion=js_promotion_wait)
    cluster.start_all()
    cluster.start(str_candidate)
    assert cluster.wait_ready(v_promoted, n_timeout=60)
    js_promoted = assert_target_configuration(cluster, smoke.k_nodes, v_promoted, [], js_admitted)
    assert assert_target_configuration(cluster, [str_candidate], v_promoted, [])[str_candidate] == js_promoted[str_submit]
    cluster.stop_all()
    assert not inspect_queue(cluster, str_submit)["entries"]
    cluster.start_all()
    cluster.start(str_candidate)
    assert cluster.wait_ready(v_promoted, n_timeout=60)
    js_restarted = assert_target_configuration(cluster, v_promoted, v_promoted, [])
    assert all(state == js_promoted[str_submit] for state in js_restarted.values())
    record("promotion-persisted-after-restart", promoted=js_promoted, promotion_queue_drained=True,
           voter_persisted_after_restart=True)
    # 四 voter 中停一台原 voter，余下两台原 voter 必须依靠新 voter 才能达到 3/4 quorum。
    str_offline = smoke.k_nodes[-1]
    cluster.stop(str_offline)
    v_quorum = [node for node in v_promoted if node != str_offline]
    assert cluster.wait_ready(v_quorum, n_timeout=60)
    str_quorum_leader = cluster.wait_leader(v_quorum, n_timeout=30)
    assert str_quorum_leader
    # 启用流程后的账号写入携带 cv=7 授权，按设计要求全部成员在线。
    # 先验证该拒绝，再使用此演练原已配置的 shadow 项目令牌验证基础协议 quorum。
    js_account_gate = assert_account_write_gated(cluster, str_quorum_leader, map_headers)
    v_writes = []
    v_write_proofs = []
    with loopback_session({"Authorization": "Bearer " + smoke.k_token,
                           "X-Project-ID": smoke.k_project}) as session:
        for _ in range(2):
            str_key = uuid.uuid4().hex
            by_data = hashlib.sha256(str_key.encode()).digest() * 128
            tp_deadline = time.monotonic() + 60
            while True:
                try:
                    js_object = upload(session, cluster, str_submit, str_key, by_data)
                    break
                except (TransientResponse, requests.ConnectionError, requests.Timeout):
                    if time.monotonic() >= tp_deadline:
                        raise
                    time.sleep(.1)
            js_object.update(phase="promoted-voter-quorum", node=str_submit, acknowledged_at=time.monotonic())
            v_acknowledged.append(js_object)
            v_writes.append(js_object["blob_id"])
            js_proof = {"phase": js_object["phase"], "node": str_submit, "blob_id": js_object["blob_id"],
                        "sha256": hashlib.sha256(by_data).hexdigest(), "time": time.time()}
            v_write_proofs.append(js_proof)
            with (cluster.m_path_root / "membership-quorum-acknowledged.jsonl").open("a") as h_log:
                h_log.write(json.dumps(js_proof) + "\n")
    cluster.start(str_offline)
    assert cluster.wait_ready(v_promoted, n_timeout=60)
    # 移除已离线的新 voter：目标集不含它，不得等待其能力上报而永久卡住。
    cluster.stop(str_candidate)
    js_remove_entry = queue(smoke.k_nodes)
    cluster.start_all()
    assert cluster.wait_ready(smoke.k_nodes, n_timeout=60)
    js_removed = assert_target_configuration(cluster, smoke.k_nodes, smoke.k_nodes, [], js_promoted)
    cluster.stop_all()
    assert not inspect_queue(cluster, str_submit)["entries"]
    cluster.start_all()
    assert cluster.wait_ready(smoke.k_nodes, n_timeout=60)
    assert assert_target_configuration(cluster, smoke.k_nodes, smoke.k_nodes, []) == js_removed
    record("membership-boundaries-complete", removed=js_removed, removal_request=js_remove_entry,
           removed_voter_was_offline=True, removal_queue_drained=True,
           quorum_write={"active_voters": v_quorum, "offline_voter": str_offline,
                         "authentication": "legacy-project-token-shadow",
                         "account_write_gate": js_account_gate,
                         "required_quorum": 3, "acknowledged_blobs": v_writes, "history": v_write_proofs})
    return js_evidence


def incompatible_replay_rejected(v_events, n_old):
    # cv4 可先遇到 cv5 后台修复命令；拒绝第一条未知命令即正确 fail-stop，
    # 不应强迫旧程序跨过它继续执行到 cv7。只接受协议已知且确实高于旧版的 op。
    map_minimum = {
        "put_upload_part_v2": 8,
        "quality_workflow": 7, "submit_annotation_episode_v2": 7,
        "placement_begin": 5, "placement_advance": 5,
        "placement_retire_ack": 5, "placement_retire_complete": 5,
        "repair_control": 5, "claim_repair_task_v2": 5,
        "report_repair_task_v2": 5, "delete_upload": 5}
    return any(event.get("event") == "engine.apply_halted"
               and event.get("supported_command_version") == n_old
               and map_minimum.get(event.get("op"), 0) > n_old for event in v_events)


def observe_atomic_upload_pause(cluster, path_old, path_new, map_headers, v_objects, v_nodes):
    """Mixed cv<8 clusters keep acknowledged reads and explicitly reject new-node part admission."""
    verify_objects(cluster, v_objects, v_nodes)
    evidence = {"policy": "pause-new-uploads-until-all-members-support-cv8",
                "read_checks": len(v_objects) * len(v_nodes), "nodes": list(v_nodes),
                "acknowledged_new_uploads": 0, "rejections": []}
    if not any(cluster.map_binary[node] == path_old for node in smoke.k_nodes):
        return evidence
    for node in v_nodes:
        if cluster.map_binary[node] != path_new:
            continue
        payload = b"atomic-upgrade-admission-probe"
        sha = hashlib.sha256(payload).hexdigest()
        with loopback_session(map_headers) as session:
            base = cluster.http_url(node, "/v1/uploads")
            created = expect_response(session.post(base, json={"size": len(payload), "sha256": sha},
                headers={"Idempotency-Key": uuid.uuid4().hex}, timeout=5), 201)
            upload_url = base + "/" + created["upload_id"]
            res = session.put(upload_url + "/parts/0", data=payload,
                headers={"X-Content-SHA256": sha}, timeout=5)
            body = res.json()
            assert res.status_code == 503 and body.get("error", {}).get("code") == "cluster_version_too_old", (node, res.status_code, body)
            state = expect_response(session.get(upload_url, timeout=5), 200)
            assert state["state"] == "OPEN" and not state.get("parts"), state
            evidence["rejections"].append({"node": node, "status": res.status_code,
                "code": body["error"]["code"], "upload_id": created["upload_id"],
                "parts": state.get("parts", [])})
    return evidence


def run_drill(path_root, path_old, path_new, n_old=5, n_new=8, b_node_tls=False, b_membership_boundaries=False):
    js_bins = validate_binaries(path_old, path_new)
    if path_root.exists():
        raise ValueError(f"现场目录必须不存在：{path_root}")
    path_root.mkdir(parents=True)
    v_candidates = ["node-4", *(["node-5"] if b_membership_boundaries else [])]
    node_tls = NodeTLS(path_root / "node-tls", [*smoke.k_nodes, *v_candidates]) if b_node_tls else None
    cluster = VersionedCluster(path_root / "cluster", path_old, v_candidates=v_candidates, node_tls=node_tls)
    traffic = None
    b_pause_uploads = n_old < 8 <= n_new
    n_applied = 8 if n_new >= 8 else 7
    js_report = {"scope": "single-host-loopback-mtls" if node_tls else "single-host-loopback-h2c",
                 "http_transport": "direct-loopback-http",
                 "binaries": js_bins, "phases": [],
                 "old_command_version": n_old, "new_command_version": n_new}
    if node_tls:
        js_report["node_tls"] = node_tls.evidence()
    str_phase = "bootstrap"

    def checkpoint(str_name):
        v_nodes = []
        for str_node in smoke.k_nodes:
            membership = cluster.probe_membership(str_node)
            n_expected = n_old if cluster.map_binary[str_node] == path_old else n_new
            assert membership and membership["command_version"] == n_expected, (str_node, membership, n_expected)
            assert membership["voters"] == smoke.k_nodes
            assert cluster.metric(str_node, "sp_failpoints_enabled") == 0
            v_nodes.append({"node": str_node, "binary": str(cluster.map_binary[str_node]),
                "command_version": membership["command_version"], "leader": membership["leader_id"],
                "max_applied_version": cluster.metric(str_node, "sp_commands_max_version")})
        js_checkpoint = {"phase": str_name, "nodes": v_nodes}
        if "assembly_protocol_precondition" in js_report:
            js_checkpoint["resumable_assembly"] = wait_resumable_assembly(cluster, map_headers)
        if node_tls and (str_name in ("all-old", "feature-enabled", "all-new-restart",
                                     "full-cold-backup-rollback") or str_name.startswith("upgrade-")):
            js_checkpoint["tls_checks"] = [tls_transport_checks(cluster, node) for node in smoke.k_nodes]
        js_report["phases"].append(js_checkpoint)
        (path_root / "progress.json").write_text(json.dumps(js_report, indent=2) + "\n")
        print(str_name, flush=True)

    def observe_phase(str_name, v_nodes, n_min_seconds=0):
        if b_pause_uploads:
            observation = observe_atomic_upload_pause(
                cluster, path_old, path_new, map_headers, v_baseline, v_nodes)
            observation["phase"] = str_name
            js_report.setdefault("paused_upload_observations", []).append(observation)
            js_report["mixed_upload_policy"] = observation["policy"]
        else:
            js_report.setdefault("offline_write_observations", []).append(
                traffic.wait_writes(str_name, n_min_seconds=n_min_seconds))

    def ready(v_nodes):
        assert cluster.wait_ready(v_nodes, n_timeout=60), [(node, cluster.ready(node)) for node in v_nodes]
        str_leader = cluster.wait_leader(v_nodes, n_timeout=30)
        assert str_leader
        return str_leader

    def feature(str_node, n_expected):
        tp_deadline = time.monotonic() + 30
        while True:
            n_status, js_body = cluster.request(str_node, "POST", "/v1/admin/features/quality-workflow", {},
                {**map_headers, "Idempotency-Key": uuid.uuid4().hex}, timeout=5)
            str_code = js_body.get("error", {}).get("code")
            if n_status == 503 and str_code in k_retry_codes and time.monotonic() < tp_deadline:
                time.sleep(.1)
                continue
            assert n_status == n_expected, (n_status, js_body)
            if n_expected == 503:
                assert str_code == "cluster_version_too_old", js_body
                assert all(cluster.metric(node, "sp_commands_max_version") < 7 for node in smoke.k_nodes)
            else:
                assert js_body["enabled"] is True, js_body
            return

    try:
        cluster.bootstrap_all()
        subprocess.run([str(path_old), "bootstrap-user", k_admin, "--admin", "--id", "d" * 32,
            "--project", smoke.k_project, "--write"], env=smoke._child_env({"STORAGE_ROOT": str(cluster.m_map_root["node-1"])}),
            input=k_password + "\n", text=True, capture_output=True, check=True)
        cluster.start_all()
        str_leader = ready(smoke.k_nodes)
        checkpoint("all-old")
        n_status, js_login = cluster.request(str_leader, "POST", "/v1/auth/login",
            {"username": k_admin, "password": k_password, "client": "program"})
        assert n_status == 200, (n_status, js_login)
        map_headers = {"Authorization": "Bearer " + js_login["session_token"], "X-Project-ID": smoke.k_project}
        n_status, js_selected = cluster.request(str_leader, "POST", "/v1/auth/project",
            {"project_id": smoke.k_project}, map_headers)
        assert n_status == 200, (n_status, js_selected)
        str_phase = "assembly-protocol-precondition"
        js_report["assembly_protocol_precondition"] = enable_resumable_assembly(cluster, map_headers)
        js_report["assembly_protocol_precondition"]["enabled_before_first_upload"] = True
        checkpoint(str_phase)
        traffic = Traffic(cluster, map_headers, path_root / "acknowledged.jsonl")
        traffic.thread.start()
        traffic.wait_writes("baseline")
        with traffic.lock:
            v_baseline = list(traffic.objects)
        traffic.finish()
        verify_objects(cluster, v_baseline)
        cluster.stop_all()
        path_backup = path_root / "pre-upgrade-cold-backup"
        shutil.copytree(cluster.m_path_root, path_backup)
        js_report["backup_objects"] = [obj["blob_id"] for obj in v_baseline]
        cluster.start_all()
        str_leader = ready(smoke.k_nodes)
        traffic = Traffic(cluster, map_headers, path_root / "acknowledged.jsonl")
        if not b_pause_uploads:
            traffic.thread.start()
        str_first = next(node for node in smoke.k_nodes if node != str_leader)
        v_order = [str_first, str_leader, *[node for node in smoke.k_nodes if node not in (str_first, str_leader)]]
        for n_index, str_node in enumerate(v_order):
            v_healthy = [node for node in smoke.k_nodes if node != str_node]
            str_phase = f"upgrade-{str_node}-offline"
            traffic.set_phase(str_phase, v_healthy)
            cluster.stop(str_node)
            str_next_leader = ready(v_healthy)
            if str_node == str_leader:
                assert str_next_leader != str_leader
                js_report["leader_replacement"] = {"from": str_leader, "to": str_next_leader}
            observe_phase(str_phase, v_healthy, n_min_seconds=3)
            cluster.map_binary[str_node] = path_new
            cluster.start(str_node)
            if n_index == 0:
                cluster.m_map_proc[str_node].kill()
                cluster.m_map_proc[str_node].wait(timeout=10)
                cluster.stop(str_node)
                cluster.start(str_node)
                js_report["interrupted_upgrade_recovered"] = True
            ready(smoke.k_nodes)
            str_phase = f"upgrade-{str_node}-ready"
            traffic.set_phase(str_phase, smoke.k_nodes)
            observe_phase(str_phase, smoke.k_nodes)
            if n_index < 2:
                feature(str_node, 503)
            checkpoint(str_phase)
            if n_index == 0:
                str_phase = "pre-activation-binary-rollback"
                traffic.set_phase(str_phase, v_healthy)
                cluster.stop(str_node)
                cluster.map_binary[str_node] = path_old
                cluster.start(str_node)
                ready(smoke.k_nodes)
                observe_phase(str_phase, smoke.k_nodes)
                checkpoint(str_phase)
                str_phase = "re-upgraded-after-rollback"
                cluster.stop(str_node)
                cluster.map_binary[str_node] = path_new
                cluster.start(str_node)
                ready(smoke.k_nodes)
                traffic.set_phase(str_phase, smoke.k_nodes)
                observe_phase(str_phase, smoke.k_nodes)
                feature(str_node, 503)
                checkpoint(str_phase)
        str_phase = "feature-enabled"
        js_report["pre_activation_capability_observation"] = wait_supported_members(cluster, n_new)
        feature(str_first, 200)
        if b_pause_uploads:
            traffic.thread.start()
        traffic.set_phase(str_phase, smoke.k_nodes)
        traffic.wait_writes(str_phase)
        wait_until(lambda: all(cluster.metric(node, "sp_commands_max_version") == n_applied for node in smoke.k_nodes),
                   f"cv={n_applied} 水位未在三个节点持久生效")
        traffic.finish()
        with traffic.lock:
            v_acknowledged = list(traffic.objects)
        js_report["writes_by_phase"] = {str_name: sum(obj["phase"] == str_name for obj in v_acknowledged)
            for str_name in sorted({obj["phase"] for obj in v_acknowledged})}
        verify_objects(cluster, v_baseline + v_acknowledged)
        checkpoint(str_phase)
        js_report["acknowledged_objects"] = len(v_baseline) + len(v_acknowledged)
        js_report["verified_physical_replicas_per_object"] = 3
        str_phase = "all-new-restart"
        cluster.stop_all()
        cluster.start_all()
        ready(smoke.k_nodes)
        verify_objects(cluster, v_baseline + v_acknowledged)
        checkpoint(str_phase)
        assert all(cluster.metric(node, "sp_commands_max_version") == n_applied for node in smoke.k_nodes)
        js_report["restart_preserved_watermark"] = True
        # 先隔离验证旧程序对未知命令的 fail-stop，再验证新增成员的配置历史追平。
        # 负向演练使用旧冷备的独立副本；保留当前数据目录供新版无损恢复。
        str_phase = "incompatible-old-replay"
        str_current_leader = ready(smoke.k_nodes)
        str_victim = next(node for node in smoke.k_nodes if node != str_current_leader)
        cluster.stop(str_victim)
        path_live = cluster.m_map_root[str_victim]
        path_stale = path_root / "incompatible-replay" / str_victim
        shutil.copytree(path_backup / str_victim, path_stale)
        cluster.m_map_root[str_victim] = path_stale
        cluster.map_binary[str_victim] = path_old
        cluster.start(str_victim)
        wait_until(lambda: cluster.metric(str_victim, "sp_apply_halted") == 1,
                   "旧版重放 cv=7 日志没有 fail-stop")
        n_status, js_ready = cluster.ready(str_victim)
        assert n_status == 503 and "apply" in js_ready["database_detail"], js_ready
        js_capability = cluster.probe_membership(str_victim)
        assert js_capability and js_capability["command_version"] == n_old
        v_halts = [event for event in cluster.log_events(str_victim) if event.get("event") == "engine.apply_halted"]
        assert incompatible_replay_rejected(v_halts, n_old), v_halts
        js_report["incompatible_replay"] = {"node": str_victim, "ready_status": n_status,
            "capability": js_capability["command_version"], "events": v_halts}
        cluster.stop(str_victim)
        cluster.m_map_root[str_victim] = path_live
        cluster.map_binary[str_victim] = path_new
        cluster.start(str_victim)
        ready(smoke.k_nodes)
        verify_objects(cluster, v_baseline + v_acknowledged)
        checkpoint("new-binary-recovered-after-rejection")
        str_phase = "old-learner-admission"
        js_report["learner_admission"] = learner_admission_drill(cluster, path_new, n_old, n_new)
        verify_objects(cluster, v_baseline + v_acknowledged)
        checkpoint(str_phase)
        if b_membership_boundaries:
            str_phase = "membership-boundaries"
            js_report["membership_boundaries"] = membership_boundaries_drill(cluster, path_new, map_headers, v_acknowledged, n_new)
            js_report["acknowledged_objects"] = len(v_baseline) + len(v_acknowledged)
            js_report["writes_by_phase"]["promoted-voter-quorum"] = 2
            verify_objects(cluster, v_baseline + v_acknowledged)
            checkpoint(str_phase)
        cluster.stop_all()
        # 升级后的回退只从整集群冷备恢复；明确不包含备份之后的已确认写入。
        str_phase = "full-cold-backup-rollback"
        path_restored = path_root / "restored-old-cluster"
        shutil.copytree(path_backup, path_restored)
        cluster.close()
        cluster = VersionedCluster(path_restored, path_old, node_tls=node_tls)
        cluster.start_all()
        ready(smoke.k_nodes)
        verify_objects(cluster, v_baseline)
        for str_node in smoke.k_nodes:
            for js_object in v_acknowledged:
                n_status, _ = cluster.read_blob(str_node, js_object["blob_id"])
                assert n_status == 404, (str_node, js_object["blob_id"], n_status)
        checkpoint(str_phase)
        js_report["cold_rollback"] = {"restored_baseline_objects": len(v_baseline),
            "post_backup_acknowledged_objects_not_restored": len(v_acknowledged),
            "post_backup_absence_checks": len(smoke.k_nodes) * len(v_acknowledged),
            "scope": "whole-cluster backup contents only"}
        js_report["passed"] = True
        return js_report
    except Exception as exc:
        js_report.update(passed=False, failed_phase=str_phase, error=f"{type(exc).__name__}: {exc}")
        js_report["processes"] = {node: {"pid": proc.pid, "exit": proc.poll()}
                                  for node, proc in cluster.m_map_proc.items()}
        (path_root / "failure.json").write_text(json.dumps(js_report, indent=2) + "\n")
        raise
    finally:
        b_failed = sys.exc_info()[0] is not None
        try:
            if traffic is not None and traffic.thread.is_alive():
                try:
                    traffic.finish()
                except Exception as exc:
                    if not b_failed:
                        raise
                    print(f"停止写流量时发生附加异常：{exc}", file=sys.stderr)
        finally:
            cluster.close()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--old-bin", type=Path, required=True)
    parser.add_argument("--new-bin", type=Path, required=True)
    parser.add_argument("--old-command-version", type=int, default=5)
    parser.add_argument("--new-command-version", type=int, default=8)
    parser.add_argument("--root", type=Path, required=True)
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--node-tls", action="store_true",
                        help="启用节点 RPC mTLS 与身份拒绝检查；业务 HTTP 仍为回环明文")
    parser.add_argument("--membership-boundaries", action="store_true",
                        help="补从未上报/已知离线候选、离线升票、四 voter quorum 与离线移除")
    args = parser.parse_args()
    if not 0 < args.old_command_version < args.new_command_version:
        parser.error("command versions must satisfy 0 < old < new")
    js_report = run_drill(args.root.resolve(), args.old_bin.resolve(), args.new_bin.resolve(),
                          n_old=args.old_command_version, n_new=args.new_command_version,
                          b_node_tls=args.node_tls, b_membership_boundaries=args.membership_boundaries)
    args.out.write_text(json.dumps(js_report, indent=2) + "\n")
    print(json.dumps(js_report, indent=2))


if __name__ == "__main__":
    main()
