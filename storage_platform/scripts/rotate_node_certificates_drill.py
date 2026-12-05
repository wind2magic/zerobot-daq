#!/usr/bin/env python3
"""三节点回环证书轮换：同 CA 换证、双 CA 过渡、收紧信任与旧证书拒绝。

每次只重启一个节点，每步验证三份物理副本及所有历史对象读回。
仅操作新建的演练根目录，不接触部署证书；结果不代表跨机验收。
"""
from __future__ import annotations

import argparse
from contextlib import ExitStack
import hashlib
import json
import shutil
import socket
import subprocess
import sys
import tempfile
import time
from pathlib import Path

from failover_rto_drill import Node, child_env, http_request, k_nodes, k_token, resolve_bin, upload_small


def wait_for(fn_condition, str_message: str, n_timeout: float = 60) -> None:
    tp_deadline = time.monotonic() + n_timeout
    while time.monotonic() < tp_deadline:
        if fn_condition():
            return
        time.sleep(.1)
    raise AssertionError(str_message)


def wait_for_unique_leader(v_nodes, str_message: str, n_timeout: float = 60):
    """在同一次采样内选出唯一 Leader，避免 wait_for 与 next 之间换任导致 StopIteration。"""
    tp_deadline = time.monotonic() + n_timeout
    while time.monotonic() < tp_deadline:
        v_leaders = [node for node in v_nodes if node.is_leader()]
        if len(v_leaders) == 1:
            return v_leaders[0]
        time.sleep(.1)
    raise AssertionError(str_message)


def openssl(v_args: list[str]) -> None:
    subprocess.run(["openssl", *v_args], check=True, capture_output=True, text=True)


def make_ca(path_tls: Path, str_name: str) -> Path:
    path_ca = path_tls / str_name
    path_ca.mkdir()
    openssl(["req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "2",
             "-subj", f"/CN={str_name}", "-keyout", str(path_ca / "ca.key"),
             "-out", str(path_ca / "ca.crt")])
    (path_ca / "ca.key").chmod(0o600)
    return path_ca


def issue_leaf(path_tls: Path, path_ca: Path, str_node: str, str_generation: str) -> Path:
    path_leaf = path_tls / (str_node + "-" + str_generation)
    path_leaf.mkdir()
    openssl(["req", "-newkey", "rsa:2048", "-nodes", "-subj", f"/CN={str_node}",
             "-keyout", str(path_leaf / "node.key"), "-out", str(path_leaf / "node.csr")])
    (path_leaf / "node.key").chmod(0o600)
    (path_leaf / "node.ext").write_text(
        f"subjectAltName=DNS:{str_node},IP:127.0.0.1\nextendedKeyUsage=serverAuth,clientAuth\n")
    openssl(["x509", "-req", "-in", str(path_leaf / "node.csr"), "-CA", str(path_ca / "ca.crt"),
             "-CAkey", str(path_ca / "ca.key"), "-CAcreateserial", "-days", "2",
             "-extfile", str(path_leaf / "node.ext"), "-out", str(path_leaf / "node.crt")])
    return path_leaf


def reserve_node_ports():
    # 同时绑定全部端口，避免 free_port() 逐次关闭后被同轮或其它并行用例选中。
    # 调用方在每个节点 launch 前释放其两个端口，finally 关闭尚未释放的预约。
    with ExitStack() as stack:
        v_pairs = []
        for _ in k_nodes:
            v_pair = []
            for _ in range(2):
                sock = stack.enter_context(socket.socket())
                sock.bind(("127.0.0.1", 0))
                v_pair.append(sock)
            v_pairs.append(v_pair)
        return stack.pop_all(), v_pairs


def wait_for_ready(v_nodes, str_phase: str, path_trace: Path, n_timeout: float = 60) -> None:
    tp_start = time.monotonic()
    tp_deadline = tp_start + n_timeout
    v_states = []
    while time.monotonic() < tp_deadline:
        v_states = []
        for node in v_nodes:
            n_remaining = tp_deadline - time.monotonic()
            if n_remaining <= 0:
                break
            js_state = {
                "node": node.str_node, "http": node.n_http, "rpc": node.n_rpc,
                "pid": None if node.proc is None else node.proc.pid,
                "exit": None if node.proc is None else node.proc.poll(),
            }
            if node.proc is None or js_state["exit"] is not None:
                js_state["error"] = "node process is not running"
            else:
                try:
                    js_state["status"], js_state["response"] = http_request(
                        "GET", node.base_url() + "/health/ready",
                        n_timeout=min(1.0, n_remaining))
                except Exception as exc:  # noqa: BLE001 - 保存连接失败/超时的具体原因
                    js_state["error"] = f"{type(exc).__name__}: {exc}"
            v_states.append(js_state)
        with path_trace.open("a", encoding="utf-8") as h_trace:
            h_trace.write(json.dumps({"phase": str_phase, "time": time.time(),
                "seconds": round(time.monotonic() - tp_start, 3),
                "nodes": v_states}, ensure_ascii=False) + "\n")
        if any(js_state.get("error") == "node process is not running" for js_state in v_states):
            raise AssertionError(f"{str_phase}: 节点已退出: {v_states}")
        if len(v_states) == len(v_nodes) and all(js_state.get("status") == 200 for js_state in v_states):
            return
        time.sleep(min(.1, max(0, tp_deadline - time.monotonic())))
    raise AssertionError(f"{str_phase}: 节点未就绪: {v_states}")


def failure_snapshot(v_nodes, str_phase: str, str_stage: str, exc: Exception) -> dict:
    v_states = []
    for node in v_nodes:
        js_state = {
            "node": node.str_node, "http": node.n_http, "rpc": node.n_rpc,
            "pid": None if node.proc is None else node.proc.pid,
            "exit": None if node.proc is None else node.proc.poll(),
        }
        try:
            n_code, by_metrics = http_request(
                "GET", node.base_url() + "/metrics", n_timeout=1, b_binary=True)
            js_state["metrics_status"] = n_code
            js_state["raft_metrics"] = [str_line for str_line in by_metrics.decode(errors="replace").splitlines()
                if str_line.startswith("sp_raft_")][:80]
        except Exception as error:  # noqa: BLE001 - 诊断不能替换原始失败
            js_state["metrics_error"] = f"{type(error).__name__}: {error}"
        for str_name in ("node.out", "node.log"):
            try:
                with (node.path_root / str_name).open("rb") as h_log:
                    h_log.seek(0, 2)
                    h_log.seek(max(0, h_log.tell() - 6000))
                    js_state[str_name] = h_log.read().decode(errors="replace")
            except OSError as error:
                js_state[str_name] = f"{type(error).__name__}: {error}"
        v_states.append(js_state)
    return {"phase": str_phase, "stage": str_stage,
            "error": f"{type(exc).__name__}: {exc}", "nodes": v_states}


class TlsNode(Node):
    def launch(self) -> None:
        map_env = dict(child_env(), STORAGE_ROOT=str(self.path_root), NODE_ID=self.str_node,
            AUTH_LEGACY_TOKEN_MODE="shadow", CLUSTER_ID="sp-cert-rotation",
            CLUSTER_NODES=",".join(k_nodes), CLUSTER_NODE_ENDPOINTS=self.str_endpoints,
            # 全新三节点投票集显式 bootstrap；已持久化的 Raft 配置不受此值覆盖。
            RAFT_SEED_MODE="bootstrap",
            NODE_RPC_ADDRESS="127.0.0.1", NODE_RPC_PORT=str(self.n_rpc),
            LISTEN_ADDRESS="127.0.0.1", PORT=str(self.n_http),
            LOG_PATH=str(self.path_root / "node.log"), EXPIRE_SWEEP_SECONDS="1",
            METRICS_REFRESH_SECONDS="1", CLUSTER_CA_CERT=str(self.path_root / "trust.pem"),
            NODE_CERT=str(self.path_root / "node.crt"), NODE_KEY=str(self.path_root / "node.key"),
            SP_RPC_CERT_IDENTITY_MODE="enforce")
        with (self.path_root / "node.out").open("ab") as h_log:
            self.proc = subprocess.Popen([str(self.path_bin)], env=map_env,
                                         stdout=h_log, stderr=subprocess.STDOUT)

    def install_leaf(self, path_leaf: Path) -> None:
        shutil.copyfile(path_leaf / "node.crt", self.path_root / "node.crt")
        shutil.copyfile(path_leaf / "node.key", self.path_root / "node.key")
        (self.path_root / "node.key").chmod(0o600)


def run_drill(path_root: Path) -> dict:
    if path_root.exists():
        raise ValueError(f"演练根目录必须不存在：{path_root}")
    path_root.mkdir(parents=True)
    path_tls = path_root / "certificates"
    path_tls.mkdir()
    path_old_ca = make_ca(path_tls, "old-ca")
    path_new_ca = make_ca(path_tls, "new-ca")
    by_old_ca = (path_old_ca / "ca.crt").read_bytes()
    by_new_ca = (path_new_ca / "ca.crt").read_bytes()
    map_old = {str_node: issue_leaf(path_tls, path_old_ca, str_node, "original") for str_node in k_nodes}
    map_renewed = {str_node: issue_leaf(path_tls, path_old_ca, str_node, "renewed") for str_node in k_nodes}
    map_new = {str_node: issue_leaf(path_tls, path_new_ca, str_node, "new-ca") for str_node in k_nodes}
    port_guards, v_port_sockets = reserve_node_ports()
    v_ports = [tuple(sock.getsockname()[1] for sock in v_pair) for v_pair in v_port_sockets]
    str_endpoints = ",".join(f"{str_node}=127.0.0.1:{n_rpc}"
                             for str_node, (_, n_rpc) in zip(k_nodes, v_ports))
    v_nodes = [TlsNode(str_node, path_root / str_node, n_http, n_rpc, str_endpoints, resolve_bin())
               for str_node, (n_http, n_rpc) in zip(k_nodes, v_ports)]
    v_objects: list[dict] = []
    v_phases: list[dict] = []
    str_phase = "bootstrap"
    str_stage = "launch"

    def chunk_path(node, js_object):
        str_digest = hashlib.sha256(js_object["data"]).hexdigest()
        return node.path_root / "chunks" / str_digest[:2] / str_digest[2:4] / (str_digest + ".chunk")

    def verify(str_current_phase):
        nonlocal str_phase, str_stage
        str_phase = str_current_phase
        str_stage = "readiness"
        tp_start = time.monotonic()
        wait_for_ready(v_nodes, str_phase, path_root / "readiness.jsonl")
        str_stage = "leader"
        node_leader = wait_for_unique_leader(v_nodes, f"{str_phase}: 无唯一 Leader")
        str_stage = "upload"
        v_objects.append(upload_small(node_leader, "cert-" + str_phase, 4096))
        str_stage = "replication"
        wait_for(lambda: all(chunk_path(node, js_object).is_file()
                             for node in v_nodes for js_object in v_objects),
                 f"{str_phase}: 未形成三份物理副本")
        str_stage = "readback"
        for node in v_nodes:
            for js_object in v_objects:
                assert chunk_path(node, js_object).read_bytes() == js_object["data"]
                tp_deadline = time.monotonic() + 30
                while True:
                    n_code, by_data = http_request("GET", node.base_url() + "/v1/blobs/" + js_object["blob_id"],
                        map_headers={"Authorization": f"Bearer {k_token}"}, b_binary=True)
                    # 重启后的换任可使 ReadIndex 短暂不可用；持续 503 或错误数据必须失败。
                    if n_code == 503 and time.monotonic() < tp_deadline:
                        time.sleep(.1)
                        continue
                    assert n_code == 200, (f"{str_phase}: node={node.str_node} "
                        f"blob={js_object['blob_id']} status={n_code} response={by_data[:500]!r}")
                    assert by_data == js_object["data"], (f"{str_phase}: node={node.str_node} "
                        f"blob={js_object['blob_id']} readback SHA mismatch")
                    break
        v_phases.append({"phase": str_phase, "seconds": round(time.monotonic() - tp_start, 3),
                         "objects": len(v_objects), "replicas": 3})

    try:
        (path_root / "nodes.json").write_text(json.dumps([
            {"node": node.str_node, "http": node.n_http, "rpc": node.n_rpc}
            for node in v_nodes], indent=2) + "\n", encoding="utf-8")
        for node, v_reserved in zip(v_nodes, v_port_sockets):
            node.path_root.mkdir()
            node.bootstrap()
            node.install_leaf(map_old[node.str_node])
            (node.path_root / "trust.pem").write_bytes(by_old_ca)
            for sock in v_reserved:
                sock.close()
            node.launch()
        verify("initial")
        for str_rotation, map_leaf, by_trust in (
            ("same-ca-renewal", map_renewed, by_old_ca),
            ("trust-both", map_renewed, by_old_ca + by_new_ca),
            ("new-ca-leaf", map_new, by_old_ca + by_new_ca),
            ("trust-new-only", map_new, by_new_ca),
        ):
            for node in v_nodes:
                str_phase = str_rotation + "-" + node.str_node
                str_stage = "restart"
                node.stop()
                node.install_leaf(map_leaf[node.str_node])
                (node.path_root / "trust.pem").write_bytes(by_trust)
                node.launch()
                verify(str_phase)

        str_phase = "old-ca-rejection"
        str_stage = "rejection-baseline"
        node_victim = next(node for node in v_nodes if not node.is_leader())
        v_healthy = [node for node in v_nodes if node is not node_victim]

        def replica_write_failures(node):
            n_code, by_metrics = http_request("GET", node.base_url() + "/metrics", b_binary=True)
            assert n_code == 200
            return sum(float(str_line.split()[-1]) for str_line in by_metrics.decode().splitlines()
                if str_line.startswith("sp_raft_replica_write_failed_total{") and
                f'peer="{node_victim.str_node}"' in str_line)

        map_before = {node.str_node: replica_write_failures(node) for node in v_healthy}
        str_stage = "restart-old-ca"
        node_victim.stop()
        node_victim.install_leaf(map_old[node_victim.str_node])
        node_victim.launch()
        str_stage = "leader"
        node_leader = wait_for_unique_leader(v_healthy, "负向阶段没有健康 Leader")
        str_stage = "upload"
        js_negative = upload_small(node_leader, "cert-old-ca-rejected", 4096)

        def old_ca_rejected():
            return replica_write_failures(node_leader) > map_before[node_leader.str_node]

        str_stage = "rejection"
        wait_for(old_ca_rejected, "未观测到旧 CA 节点的副本写入拒绝")
        assert not chunk_path(node_victim, js_negative).exists(), "收紧信任后旧 CA 证书仍能复制"
        assert all(chunk_path(node, js_negative).read_bytes() == js_negative["data"] for node in v_healthy)
        v_objects.append(js_negative)
        str_phase = "recovered-after-rejection"
        str_stage = "restart"
        node_victim.stop()
        node_victim.install_leaf(map_new[node_victim.str_node])
        node_victim.launch()
        verify("recovered-after-rejection")
        return {"scope": "single-host-loopback", "root": str(path_root), "phases": v_phases,
                "old_ca_rejected": True, "objects": len(v_objects)}
    except Exception as exc:
        try:
            js_failure = failure_snapshot(v_nodes, str_phase, str_stage, exc)
            js_failure["completed_phases"] = v_phases
            str_failure = json.dumps(js_failure, ensure_ascii=False, indent=2) + "\n"
            print(str_failure, file=sys.stderr)
            (path_root / "failure.json").write_text(str_failure, encoding="utf-8")
        except Exception as error:  # noqa: BLE001 - 磁盘/诊断失败时仍透传原始异常
            print(f"诊断保存失败: {error}", file=sys.stderr)
        raise
    finally:
        port_guards.close()
        for node in v_nodes:
            node.stop()


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root", type=Path)
    parser.add_argument("--out", type=Path)
    js_args = parser.parse_args()
    path_root = js_args.root or Path(tempfile.mkdtemp(prefix="sp-cert-rotation-")) / "cluster"
    js_report = run_drill(path_root.resolve())
    str_report = json.dumps(js_report, ensure_ascii=False, indent=2)
    if js_args.out:
        js_args.out.write_text(str_report + "\n", encoding="utf-8")
    print(str_report)


if __name__ == "__main__":
    main()
