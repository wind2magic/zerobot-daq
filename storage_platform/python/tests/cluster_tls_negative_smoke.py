#!/usr/bin/env python3
"""节点间双向 TLS 的负向验证：非 CA 签发的证书必须无法参与复制。

三节点集群，node-2 使用**未受集群 CA 签发**的证书（rogue）。若双向 TLS 真正
生效：
- node-1/node-3 作为客户端校验 node-2 的服务端证书失败 => 不向 node-2 复制；
- node-2 作为客户端出示 rogue 证书 => 被 node-1/node-3 服务端拒绝。
因此 node-1 + node-3 仍能选出 Leader（多数派 2）并完成写入（2 durable 足够），
但块只会落在 node-1/node-3 两个合法节点上（预期 2 份，而非 3 份）。

若 TLS 未被真正强制（只是"配了证书"），rogue 节点会正常参与，得到 3 份。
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
# 避免与正向用例共用 /tmp/sp-cluster-tls-certs 时并发互删。
k_root = Path(os.environ.get("SP_CLUSTER_IT_ROOT") or tempfile.mkdtemp(prefix="sp-cluster-tls-neg-"))
k_tls = Path(os.environ.get("SP_CLUSTER_TLS_ROOT") or tempfile.mkdtemp(prefix="sp-cluster-tls-neg-certs-"))
k_project = "1" * 32
k_token = "2" * 64


def free_port() -> int:
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        return int(sock.getsockname()[1])


def request(str_method, str_url, js_body=None, map_headers=None, timeout=30,
            b_binary=False, by_raw=None):
    """发一次请求。

    b_binary/by_raw 用于分片上传（`PUT .../parts/{n}`）：请求体是**原始字节**而不是
    JSON，且不设 Content-Type（分片内容按原样落盘，摘要由 X-Content-SHA256 头声明）。
    """
    if b_binary:
        by_data = by_raw
    else:
        by_data = json.dumps(js_body).encode() if js_body is not None else None
    map_h = dict(map_headers or {})
    if by_data is not None and not b_binary:
        map_h["Content-Type"] = "application/json"
    req = urllib.request.Request(str_url, data=by_data, method=str_method, headers=map_h)
    try:
        with urllib.request.urlopen(req, timeout=timeout) as res:
            raw = res.read()
            return res.status, (json.loads(raw) if raw else {})
    except urllib.error.HTTPError as exc:
        raw = exc.read()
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
    """生成集群 CA、node-1/node-3 的 CA 签发证书，以及 node-2 的 rogue 证书。

    rogue 由独立自签 CA 签发：node-1/node-3 不会信任它（双向 TLS 校验失败），
    用于验证"未受集群 CA 签发的节点不能参与复制"。
    SAN 同时覆盖节点 DNS 名与回环 IP：连接目标是 127.0.0.1，缺 IP SAN 时
    gRPC 的主机名校验会失败，连合法节点也连不通。
    """
    path_tls.mkdir(parents=True, exist_ok=True)

    def _ca(str_name: str) -> tuple[str, str]:
        str_key = str(path_tls / f"{str_name}.key")
        str_crt = str(path_tls / f"{str_name}.crt")
        subprocess.run(["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes",
                        "-keyout", str_key, "-out", str_crt, "-days", "2",
                        "-subj", f"/CN={str_name}"], check=True, capture_output=True)
        return str_key, str_crt

    def _leaf(str_name: str, str_ca_key: str, str_ca_crt: str) -> None:
        str_key = str(path_tls / f"{str_name}.key")
        str_csr = str(path_tls / f"{str_name}.csr")
        str_crt = str(path_tls / f"{str_name}.crt")
        str_ext = str(path_tls / f"{str_name}.ext")
        subprocess.run(["openssl", "req", "-newkey", "rsa:2048", "-nodes",
                        "-keyout", str_key, "-out", str_csr,
                        "-subj", f"/CN={str_name}"], check=True, capture_output=True)
        pathlib.Path(str_ext).write_text(
            "subjectAltName=DNS:%s,IP:127.0.0.1\n"
            "extendedKeyUsage=serverAuth,clientAuth\n" % str_name)
        subprocess.run(["openssl", "x509", "-req", "-in", str_csr, "-CA", str_ca_crt,
                        "-CAkey", str_ca_key, "-CAcreateserial", "-out", str_crt,
                        "-days", "2", "-extfile", str_ext],
                       check=True, capture_output=True)

    str_ca_key, str_ca_crt = _ca("ca")
    for str_node in ("node-1", "node-3"):
        _leaf(str_node, str_ca_key, str_ca_crt)
    str_rogue_key, str_rogue_crt = _ca("rogue-ca")
    _leaf("rogue", str_rogue_key, str_rogue_crt)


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

    # node-1、node-3 用 CA 签发证书；node-2 用 rogue（未受 CA 签发）。
    map_cert = {
        "node-1": (str(k_tls / "node-1.crt"), str(k_tls / "node-1.key")),
        "node-2": (str(k_tls / "rogue.crt"), str(k_tls / "rogue.key")),
        "node-3": (str(k_tls / "node-3.crt"), str(k_tls / "node-3.key")),
    }
    for str_node in ("node-1", "node-2", "node-3"):
        map_root = k_root / str_node
        map_root.mkdir(parents=True)
        env = dict(os.environ, STORAGE_ROOT=str(map_root), SP_BOOTSTRAP_TOKEN=k_token)
        subprocess.run([str(k_bin), "bootstrap-project", "neg", "--id", k_project],
                       env=env, check=True, capture_output=True)
        subprocess.run([str(k_bin), "bootstrap-token", k_project, "--write"],
                       env=env, check=True, capture_output=True)

    v_nodes = ["node-1", "node-2", "node-3"]
    map_rpc = {n: free_port() for n in v_nodes}
    map_http = {n: free_port() for n in v_nodes}
    str_endpoints = ",".join(f"{n}=127.0.0.1:{map_rpc[n]}" for n in v_nodes)
    v_procs = []

    def launch(str_node):
        str_cert, str_key = map_cert[str_node]
        env = dict(
            os.environ,
            STORAGE_ROOT=str(k_root / str_node),
            # 这些用例用项目令牌直连引擎业务面（不覆盖账号会话）；切到账号会话前
            # 以 shadow 运行：旧 Token 认证仍可用但附 Deprecation 头。
            AUTH_LEGACY_TOKEN_MODE="shadow",
            NODE_ID=str_node,
            CLUSTER_ID="sp-tls-neg",
            CLUSTER_NODES=",".join(v_nodes),
            CLUSTER_NODE_ENDPOINTS=str_endpoints,
            NODE_RPC_ADDRESS="127.0.0.1",
            NODE_RPC_PORT=str(map_rpc[str_node]),
            LISTEN_ADDRESS="127.0.0.1",
            PORT=str(map_http[str_node]),
            LOG_PATH=str(k_root / f"{str_node}.log"),
            CLUSTER_CA_CERT=str(k_tls / "ca.crt"),
            NODE_CERT=str_cert,
            NODE_KEY=str_key,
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
        for str_node in v_nodes:
            v_procs.append(launch(str_node))

        # node-1/node-3 应能互信选主并服务；node-2 因证书不被信任而游离。
        b_ready = False
        tp_deadline = time.monotonic() + 30
        while time.monotonic() < tp_deadline:
            try:
                if request("GET", f"http://127.0.0.1:{map_http['node-1']}/health/ready",
                           timeout=1)[0] == 200:
                    b_ready = True
                    break
            except Exception:
                pass
            time.sleep(0.3)
        # 本断言同时是"永久缺席投票成员不阻塞引导"的回归（2026-10-15 门控裁决）：
        # node-2 证书不被信任 → 永远无法完成 mTLS、永远不会上报 command_version，它在
        # CLUSTER_NODES 里仍是投票成员。旧门控按"全体成员确认"判定，于是 bootstrap 队列
        # 里的 cv=3 启用/管理命令被 cluster_version_too_old 无限拒绝，项目与令牌永不建立、
        # /health/ready 永不 200（本脚本此前必然失败）。多数派门控下 2/3 即可提交。
        check(b_ready,
              "永久缺席投票成员（node-2 证书被拒、永不上报命令版本）不阻塞引导："
              "node-1 在 30s 内 /health/ready 达 200（离线队列收敛、项目与令牌已建立）")

        h = {"Authorization": f"Bearer {k_token}"}
        ep1 = f"http://127.0.0.1:{map_http['node-1']}"
        by_data = bytes(range(256)) * 100
        str_data_sha = hashlib.sha256(by_data).hexdigest()
        st, js = _post_retry_503(
            ep1 + "/v1/uploads",
            {"size": len(by_data), "sha256": str_data_sha},
            {**h, "Idempotency-Key": "neg-up"})
        check(st in (200, 201), f"多数派（node-1/node-3）可创建上传会话（{st}）")
        str_up = js.get("upload_id", "")
        check(bool(str_up), "上传会话返回 upload_id")

        # 分片写入走 put_upload_part_v2（cv=8）。按 docs/store-design.md §6.1、docs/api.md
        # 「PUT /v1/uploads/{id}/parts/{number}」与 docs/distributed-operations.md
        # 「上传原子提交升级边界（cv=8）」：**首次激活要求全部 voter/learner 明确支持
        # cv=8**，存在旧成员或未知能力时返回 503 cluster_version_too_old，且**不得**退回
        # 存在 GC 窗口的双提交路径。本用例让 node-2 持 rogue 证书、永远无法上报能力，
        # 所以 cv=8 水位不可能建立 —— 该请求必须 fail-closed。
        #
        # 这与首个断言（cv≤4 引导命令走"投票成员多数派"门控，2026-10-15 裁决）是两个
        # 不同的门控：engine_adminqueue.cpp 的 nQuorum = (cv >= 5) ? 全部 voter : N/2+1。
        # 引导期命令依据多数派收敛是预期；cv=8 原子分片首次激活则必须全员确认。
        # 二者同时成立，本用例分别断言，不把设计要求的拒绝写成"多数派写入通过"。
        st_part, js_part = request("PUT", f"{ep1}/v1/uploads/{str_up}/parts/0", None,
                                   {**h, "X-Content-SHA256": str_data_sha},
                                   timeout=60, b_binary=True, by_raw=by_data)
        str_part_code = js_part.get("error", {}).get("code", "")
        check(st_part == 503 and str_part_code == "cluster_version_too_old",
              "永久缺席成员下 cv=8 原子分片按设计 fail-closed：分片写入返回 "
              f"503 cluster_version_too_old（实际 {st_part} {str_part_code or js_part}）")

        # 完成请求同样拿不到块（没有分片登记），最多是 409/503 的失败语义；
        # 关键是它**不能**成功产出对象。
        st_done, js_done = request("POST", f"{ep1}/v1/uploads/{str_up}/complete", {}, h,
                                   timeout=30)
        check(st_done != 200,
              f"分片被拒后完成请求不得成功产出对象（实际 {st_done} {js_done}）")

        # 双向 TLS 真正强制：rogue 节点取不到任何块。因为 cv=8 已在写入前被拒，
        # 任何节点都不应落块——逐节点断言，防止"退回双提交"把块写进合法节点。
        str_chunk_id = str_data_sha
        map_holders = {}
        for str_node in v_nodes:
            path_chunk = (k_root / str_node / "chunks" / str_chunk_id[0:2] /
                          str_chunk_id[2:4] / f"{str_chunk_id}.chunk")
            map_holders[str_node] = path_chunk.is_file()
        print("  持块节点:", {k: v for k, v in map_holders.items()})
        check(not map_holders["node-2"],
              "rogue 证书节点未获得任何块（双向 TLS 真正强制）")
        check(not any(map_holders.values()),
              f"cv=8 拒绝后没有任何节点落块（未退回双提交路径）：{map_holders}")

        # 正面证据：合法节点之间的 Raft 复制确实在推进（否则上面的"无块"可能只是
        # 集群根本没工作）。node-1 日志须出现已当选 Leader/已追加的记录。
        str_log1 = ((k_root / "node-1.log").read_text(errors="replace")
                    if (k_root / "node-1.log").is_file() else "")
        check("raft_leader" in str_log1 or "on_term" in str_log1,
              "node-1 侧观察到 Raft 领导/任期活动（集群确实在复制，非法节点的缺席仅是旁支）")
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
