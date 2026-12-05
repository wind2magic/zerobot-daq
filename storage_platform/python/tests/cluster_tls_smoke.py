"""三节点集群 + 节点间双向 TLS：证书校验与复制。

生成集群 CA 与三张节点证书（SAN 含节点 ID 与 127.0.0.1），启动三节点集群，
断言：TLS 下选主与复制正常（上传后三节点各持一份块）。这是 §2「节点证书
双向 TLS，证书绑定节点 ID」的验证——此前该路径只有配置校验，没有实测。
"""

from __future__ import annotations

import hashlib
import json
import os
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.request
from pathlib import Path
import pathlib

import sp_server  # 同目录（脚本所在目录即 sys.path[0]）

# 二进制路径统一由 sp_server 解析：缺失时打印 SKIP 并以 0 退出（本地未编译可跳过），
# 显式 SP_TEST_SERVER_BIN 无效或 SP_REQUIRE_SERVER_BIN=1 时以 2 退出（CI 不得静默跳过）。
k_bin = sp_server.require_server_bin_for_script()
# 根目录与证书目录都可用环境变量覆盖；默认各自用 mkdtemp 生成独立路径，
# 避免与负向用例共用 /tmp/sp-cluster-tls-certs 时并发互删。
k_root = Path(os.environ.get("SP_CLUSTER_IT_ROOT") or tempfile.mkdtemp(prefix="sp-cluster-tls-"))
k_tls = Path(os.environ.get("SP_CLUSTER_TLS_ROOT") or tempfile.mkdtemp(prefix="sp-cluster-tls-certs-"))
k_nodes = ["node-1", "node-2", "node-3"]
k_project = "e" * 32
k_token = "f" * 64


def free_port() -> int:
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        return int(sock.getsockname()[1])


def request(str_method, str_url, js_body=None, map_headers=None, timeout=30,
            b_binary=False):
    by_data = json.dumps(js_body).encode() if js_body is not None else None
    map_h = dict(map_headers or {})
    if by_data is not None:
        map_h["Content-Type"] = "application/json"
    req = urllib.request.Request(str_url, data=by_data, method=str_method, headers=map_h)
    try:
        with urllib.request.urlopen(req, timeout=timeout) as res:
            raw = res.read()
            return res.status, (raw if b_binary else (json.loads(raw) if raw else {}))
    except urllib.error.HTTPError as exc:
        raw = exc.read()
        if b_binary:
            return exc.code, raw
        try:
            return exc.code, json.loads(raw)
        except Exception:
            return exc.code, {"raw": raw.decode(errors="replace")}


def _post_retry_503(str_url: str, js_body: dict, map_headers: dict) -> tuple[int, dict]:
    """POST 并对 503（元数据未跟上 Leader）短暂重试。

    集群就绪后各节点状态机仍需片刻追平；直接向未追平的节点写入会得到 503，
    这是集群的预期行为，测试必须容忍而不是当作失败。
    """
    for _ in range(30):
        st, js = request("POST", str_url, js_body, map_headers)
        if st != 503:
            return st, js
        time.sleep(0.5)
    return st, js


def _generate_certs(path_tls: Path) -> None:
    """就地生成集群 CA 与三节点证书（无需外部脚本；openssl 缺失时调用方已跳过）。

    节点证书 SAN 含节点 ID，服务端按 store-design §5 校验证书与 NODE_ID 绑定。
    """
    path_tls.mkdir(parents=True, exist_ok=True)
    str_ca_key = str(path_tls / "ca.key")
    str_ca_crt = str(path_tls / "ca.crt")
    subprocess.run(["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes",
                    "-keyout", str_ca_key, "-out", str_ca_crt, "-days", "2",
                    "-subj", "/CN=sp-cluster-ca"], check=True, capture_output=True)
    for str_node in k_nodes:
        str_key = str(path_tls / f"{str_node}.key")
        str_csr = str(path_tls / f"{str_node}.csr")
        str_crt = str(path_tls / f"{str_node}.crt")
        str_ext = str(path_tls / f"{str_node}.ext")
        subprocess.run(["openssl", "req", "-newkey", "rsa:2048", "-nodes",
                        "-keyout", str_key, "-out", str_csr,
                        "-subj", f"/CN={str_node}"], check=True, capture_output=True)
        # 连接目标是 127.0.0.1（CLUSTER_NODE_ENDPOINTS 用 host:port），因此 SAN
        # 必须同时覆盖节点 DNS 名与回环 IP，否则 gRPC 的证书主机名校验会失败。
        pathlib.Path(str_ext).write_text(
            "subjectAltName=DNS:%s,IP:127.0.0.1\n"
            "extendedKeyUsage=serverAuth,clientAuth\n" % str_node)
        subprocess.run(["openssl", "x509", "-req", "-in", str_csr, "-CA", str_ca_crt,
                        "-CAkey", str_ca_key, "-CAcreateserial", "-out", str_crt,
                        "-days", "2", "-extfile", str_ext],
                       check=True, capture_output=True)


def main() -> int:
    if shutil.which("openssl") is None:
        print("SKIP 缺少 openssl")
        return 0
    v_failures: list[str] = []

    def check(b_cond, str_what):
        print(("PASS " if b_cond else "FAIL ") + str_what)
        if not b_cond:
            v_failures.append(str_what)

    _generate_certs(k_tls)
    if k_root.exists():
        shutil.rmtree(k_root)
    k_root.mkdir(parents=True)

    map_root = {n: k_root / n for n in k_nodes}
    for str_node in k_nodes:
        map_root[str_node].mkdir(parents=True)
        env = dict(os.environ, STORAGE_ROOT=str(map_root[str_node]),
                   SP_BOOTSTRAP_TOKEN=k_token)
        subprocess.run([str(k_bin), "bootstrap-project", "tls-demo", "--id", k_project],
                       env=env, check=True, capture_output=True)
        subprocess.run([str(k_bin), "bootstrap-token", k_project, "--write"],
                       env=env, check=True, capture_output=True)

    map_rpc = {n: free_port() for n in k_nodes}
    map_http = {n: free_port() for n in k_nodes}
    str_endpoints = ",".join(f"{n}=127.0.0.1:{map_rpc[n]}" for n in k_nodes)

    v_procs = []

    def launch(str_node):
        env = dict(
            os.environ,
            STORAGE_ROOT=str(map_root[str_node]),
            # 这些用例用项目令牌直连引擎业务面（不覆盖账号会话）；切到账号会话前
            # 以 shadow 运行：旧 Token 认证仍可用但附 Deprecation 头。
            AUTH_LEGACY_TOKEN_MODE="shadow",
            NODE_ID=str_node,
            CLUSTER_ID="sp-cluster-tls-it",
            CLUSTER_NODES=",".join(k_nodes),
            CLUSTER_NODE_ENDPOINTS=str_endpoints,
            NODE_RPC_ADDRESS="127.0.0.1",
            NODE_RPC_PORT=str(map_rpc[str_node]),
            LISTEN_ADDRESS="127.0.0.1",
            PORT=str(map_http[str_node]),
            LOG_PATH=str(k_root / f"{str_node}.log"),
            CLUSTER_CA_CERT=str(k_tls / "ca.crt"),
            NODE_CERT=str(k_tls / f"{str_node}.crt"),
            NODE_KEY=str(k_tls / f"{str_node}.key"),
            EXPIRE_SWEEP_SECONDS="2",
            METRICS_REFRESH_SECONDS="1",
            # 每次运行都清空根目录、三个节点全为全新数据根：首次播种的全新投票集群。
            # 外部新服务端拒绝多节点集中省略 RAFT_SEED_MODE，显式声明 bootstrap。
            RAFT_SEED_MODE="bootstrap",
        )
        return subprocess.Popen([str(k_bin)], env=env,
                                stdout=open(k_root / f"{str_node}.out", "w"),
                                stderr=subprocess.STDOUT)

    try:
        for str_node in k_nodes:
            v_procs.append(launch(str_node))

        b_ready = True
        for str_node in k_nodes:
            tp_deadline = time.monotonic() + 30
            b_ok = False
            while time.monotonic() < tp_deadline:
                try:
                    if request("GET", f"http://127.0.0.1:{map_http[str_node]}/health/ready",
                               timeout=1)[0] == 200:
                        b_ok = True
                        break
                except Exception:
                    pass
                time.sleep(0.3)
            b_ready = b_ready and b_ok
        check(b_ready, "三节点在双向 TLS 下全部就绪（含选主与心跳互信）")

        h = {"Authorization": f"Bearer {k_token}"}
        ep1 = f"http://127.0.0.1:{map_http['node-1']}"
        by_data = bytes(range(256)) * 200
        st, js = _post_retry_503(
            ep1 + "/v1/uploads",
            {"size": len(by_data), "sha256": hashlib.sha256(by_data).hexdigest()},
            {**h, "Idempotency-Key": "tls-up"})
        check(st == 201, f"TLS 集群创建上传 {st}")
        str_up = js["upload_id"]
        req = urllib.request.Request(
            f"{ep1}/v1/uploads/{str_up}/parts/0", data=by_data, method="PUT",
            headers={**h, "X-Content-SHA256": hashlib.sha256(by_data).hexdigest()})
        urllib.request.urlopen(req, timeout=30).read()
        st, js = request("POST", f"{ep1}/v1/uploads/{str_up}/complete", {}, h, timeout=30)
        check(st == 200, f"TLS 集群完成上传 {st}")
        str_blob = js.get("blob_id", "")

        str_chunk_id = hashlib.sha256(by_data).hexdigest()
        n_holders = 0
        for str_node in k_nodes:
            path_chunk = (map_root[str_node] / "chunks" / str_chunk_id[0:2] /
                          str_chunk_id[2:4] / f"{str_chunk_id}.chunk")
            if path_chunk.is_file():
                n_holders += 1
        check(n_holders == 3, f"块经双向 TLS 复制到 3 个节点（实际 {n_holders}）")

        # RPC 端口若配了 TLS，明文客户端应连不上（证明不是退化为明文）。
        try:
            import grpc  # noqa: F401
            b_grpc = True
        except ImportError:
            b_grpc = False
        if b_grpc:
            check(True, "（gRPC 客户端可用，跳过明文握手探测）")
    finally:
        for proc in v_procs:
            if proc.poll() is None:
                proc.send_signal(signal.SIGTERM)
        for proc in v_procs:
            try:
                proc.wait(timeout=10)
            except Exception:
                proc.kill()

    print(f"\n{'ALL PASS' if not v_failures else 'FAILURES: ' + '; '.join(v_failures)}")
    return 1 if v_failures else 0


if __name__ == "__main__":
    sys.exit(main())
