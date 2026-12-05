"""四节点集群端到端：**非 PG 接入节点不落 committed 块**（批次 5 §4.3，B5-6.3-05）。

设计（docs/superpowers/specs/2026-10-14-batch5-development-design.md §4.3）：
非 PG 接入节点仅持有请求内存/受管 staging，不写自己的 committed chunks；复制到真实
PG 目标，durable 应答只计这些目标，达到 min(2, 副本数) 门槛后才提交元数据；不把接入
节点加进副本列表。**三节点集群每个 PG 都含全部节点、不触发该分支**，因此本用例必须
四节点：四节点里每个对象的 PG 只含 3 个节点，接入节点有 1/4 概率落在 PG 外。

做法（不需要知道 PG 归属的推导）：反复经 node-4（固定的"接入节点"候选）上传不同的
小对象；完成上传后看 node-4 的本地 chunks 目录里有没有该 chunk 文件——
  * 有 → node-4 恰好被选进该对象的 PG，本轮不构成"非 PG"场景，继续下一轮；
  * 没有 → 命中"非 PG 接入"场景：断言
      ① node-4 本地**没有** committed 块文件（不落游离副本）；
      ② 其余节点中恰好 3 个持有该块（真实 PG 三副本全部落盘，达 durable 门槛）；
      ③ 对象经 node-4 仍可完整读出（durable 来自真实 PG 目标，不是本地伪造）。
需要启用节点 RPC 的构建（cmake 打印「节点 RPC: 启用」）；用未启用 RPC 的二进制运行
时脚本打印 SKIP 并以 0 退出。

运行：
  SP_TEST_SERVER_BIN=<abs>/build-rpc/storage-server \
      python3 python/tests/cluster_nonpg_access_smoke.py
"""

from __future__ import annotations

import hashlib
import json
import os
import shutil
import socket
import subprocess
import sys
import tempfile
import time
import urllib.request
from pathlib import Path

import sp_server  # 同目录（脚本所在目录即 sys.path[0]）

k_bin = sp_server.require_server_bin_for_script()
k_root = Path(os.environ.get("SP_CLUSTER_IT_ROOT") or tempfile.mkdtemp(prefix="sp-cluster-nonpg-"))
k_nodes = ["node-1", "node-2", "node-3", "node-4"]
k_access_node = "node-4"
k_project = "c" * 32
k_token = "d" * 64


def free_port() -> int:
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        return int(sock.getsockname()[1])


def request(str_method, str_url, js_body=None, map_headers=None, timeout=30, b_binary=False):
    by_data = json.dumps(js_body).encode() if js_body is not None else None
    map_h = dict(map_headers or {})
    if by_data is not None:
        map_h["Content-Type"] = "application/json"
    req = urllib.request.Request(str_url, data=by_data, method=str_method, headers=map_h)
    with urllib.request.urlopen(req, timeout=timeout) as res:
        raw = res.read()
        return res.status, (raw if b_binary else (json.loads(raw) if raw else {}))


def upload_object(str_endpoint, str_tag, by_data, map_headers) -> tuple[int, dict]:
    st, js = request("POST", str_endpoint + "/v1/uploads",
                     {"size": len(by_data), "sha256": hashlib.sha256(by_data).hexdigest()},
                     {**map_headers, "Idempotency-Key": str_tag})
    if st != 201:
        return st, js
    str_upload = js.get("upload_id", "")
    n_part = js.get("part_size", 1 << 20)
    for n_off in range(0, len(by_data), n_part):
        by_part = by_data[n_off:n_off + n_part]
        req = urllib.request.Request(
            f"{str_endpoint}/v1/uploads/{str_upload}/parts/{n_off // n_part}", data=by_part,
            method="PUT",
            headers={**map_headers, "X-Content-SHA256": hashlib.sha256(by_part).hexdigest()})
        with urllib.request.urlopen(req, timeout=60):
            pass
    return request("POST", f"{str_endpoint}/v1/uploads/{str_upload}/complete", {}, map_headers)


def chunk_file_path(path_root: Path, str_chunk_id: str) -> Path:
    return path_root / "chunks" / str_chunk_id[0:2] / str_chunk_id[2:4] / (str_chunk_id + ".chunk")


def placement_group(str_blob_id: str, v_nodes: list, n_replicas: int = 3) -> list:
    """在 Python 侧复刻引擎的 Rendezvous 放置（placement.cpp）：pg =
    sha256("object-"+blobId) 前 8 字节 % 4096；副本列表 = 对每个节点取
    sha256("pg-<pg>\x1f<node>") 前 8 字节权重降序（并列按节点 ID 升序）取前 3。
    这样脚本能在**不依赖本地文件**的前提下判定接入节点是否属于该对象的 PG，
    使"非 PG 接入不落块"的断言在撤销修复时也能确定性失败。"""
    u64_pg = int(hashlib.sha256(("object-" + str_blob_id).encode()).hexdigest()[:16], 16) % 4096
    v_weighted = []
    for str_node in sorted(v_nodes):
        str_hash = hashlib.sha256(
            ("pg-" + str(u64_pg) + "" + str_node).encode()).hexdigest()
        v_weighted.append((int(str_hash[:16], 16), str_node))
    v_weighted.sort(key=lambda pair: (-pair[0], pair[1]))
    return [pair[1] for pair in v_weighted[:n_replicas]]


def main() -> int:
    if k_root.exists():
        shutil.rmtree(k_root)
    k_root.mkdir(parents=True)
    v_failures: list[str] = []

    def check(b_cond, str_what):
        print(("PASS " if b_cond else "FAIL ") + str_what)
        if not b_cond:
            v_failures.append(str_what)

    map_root = {n: k_root / n for n in k_nodes}
    for str_node in k_nodes:
        map_root[str_node].mkdir(parents=True)
        env = dict(os.environ, STORAGE_ROOT=str(map_root[str_node]),
                   SP_BOOTSTRAP_TOKEN=k_token)
        subprocess.run([str(k_bin), "bootstrap-project", "cluster-demo", "--id", k_project],
                       env=env, check=True, capture_output=True)
        subprocess.run([str(k_bin), "bootstrap-token", k_project, "--write"],
                       env=env, check=True, capture_output=True)

    map_rpc = {n: free_port() for n in k_nodes}
    map_http = {n: free_port() for n in k_nodes}
    str_endpoints = ",".join(f"{n}=127.0.0.1:{map_rpc[n]}" for n in k_nodes)
    str_cluster_nodes = ",".join(k_nodes)

    v_procs: list[subprocess.Popen] = []

    def launch(str_node):
        env = dict(
            os.environ,
            STORAGE_ROOT=str(map_root[str_node]),
            AUTH_LEGACY_TOKEN_MODE="shadow",
            NODE_ID=str_node,
            CLUSTER_ID="sp-cluster-nonpg",
            CLUSTER_NODES=str_cluster_nodes,
            CLUSTER_NODE_ENDPOINTS=str_endpoints,
            NODE_RPC_ADDRESS="127.0.0.1",
            NODE_RPC_PORT=str(map_rpc[str_node]),
            LISTEN_ADDRESS="127.0.0.1",
            PORT=str(map_http[str_node]),
            LOG_PATH=str(k_root / f"{str_node}.log"),
            EXPIRE_SWEEP_SECONDS="3",
            METRICS_REFRESH_SECONDS="1",
            GC_GRACE_SECONDS="3",
            # 脚本先清空根目录、为四个节点各建全新数据根：这是首次播种的全新投票集群，
            # 外部新服务端拒绝多节点集中省略 RAFT_SEED_MODE，显式声明 bootstrap。
            RAFT_SEED_MODE="bootstrap",
        )
        return subprocess.Popen([str(k_bin)], env=env,
                                stdout=open(k_root / f"{str_node}.out", "w"),
                                stderr=subprocess.STDOUT)

    def terminate_all():
        for proc in v_procs:
            if proc.poll() is None:
                proc.terminate()
        for proc in v_procs:
            try:
                proc.wait(timeout=10)
            except subprocess.TimeoutExpired:
                proc.kill()

    try:
        for str_node in k_nodes:
            v_procs.append(launch(str_node))

        b_ready = True
        for str_node in k_nodes:
            tp_deadline = time.monotonic() + 40
            b_ok = False
            while time.monotonic() < tp_deadline:
                try:
                    st, _ = request("GET", f"http://127.0.0.1:{map_http[str_node]}/health/ready",
                                    timeout=2)
                    if st == 200:
                        b_ok = True
                        break
                except Exception:
                    pass
                time.sleep(0.3)
            b_ready = b_ready and b_ok
        if not b_ready:
            # 未启用节点 RPC 的二进制会拒绝多节点配置（engine.multi_node_requires_rpc）：
            # 明确 SKIP，不伪装成失败也不静默通过。
            str_out = ""
            for str_node in k_nodes:
                path_out = k_root / f"{str_node}.out"
                if path_out.exists():
                    str_out += path_out.read_text(errors="replace")
            if "engine.multi_node_requires_rpc" in str_out:
                print("SKIP 该二进制未启用节点 RPC（多节点需要 cmake「节点 RPC: 启用」）")
                return 0
            check(False, "四节点全部就绪（已选出 Leader）")
            return 1
        check(True, "四节点全部就绪（已选出 Leader）")

        map_headers = {"Authorization": f"Bearer {k_token}"}
        str_access = f"http://127.0.0.1:{map_http[k_access_node]}"

        n_non_pg_rounds = 0
        n_pg_rounds = 0
        for n_round in range(16):
            # 每轮内容不同 → 不同 chunk_id（决定对象落在哪个 PG）。
            by_data = f"nonpg-round-{n_round}-".encode() + os.urandom(4096)
            str_sha = hashlib.sha256(by_data).hexdigest()
            st, js = upload_object(str_access, f"nonpg-{n_round}", by_data, map_headers)
            if st != 200:
                check(False, f"第{n_round}轮：经接入节点 {k_access_node} 完成上传（实际 {st} {js}）")
                continue
            str_blob = js.get("blob_id", "")
            v_pg = placement_group(str_blob, k_nodes)
            v_holders = sorted(n for n in k_nodes
                               if chunk_file_path(map_root[n], str_sha).exists())
            if k_access_node in v_pg:
                n_pg_rounds += 1
                # 接入节点在 PG 内：持块者必须恰为该 PG（顺带校验 Python 侧放置复刻与
                # 引擎一致），本轮不构成"非 PG 接入"场景。
                check(v_holders == sorted(v_pg),
                      f"第{n_round}轮（接入节点在 PG 内）：实际持块节点 == 计算的 PG "
                      f"（{v_holders} vs {sorted(v_pg)}）")
                continue
            n_non_pg_rounds += 1
            check(not chunk_file_path(map_root[k_access_node], str_sha).exists(),
                  f"第{n_round}轮：非 PG 接入（{k_access_node}）本地**无** committed 块文件"
                  f"（不形成游离副本；PG={sorted(v_pg)}）")
            check(v_holders == sorted(v_pg),
                  f"第{n_round}轮：真实 PG 三副本全部落盘、无额外游离副本（持有者 "
                  f"{v_holders}）")
            st, by_out = request(
                "GET", f"{str_access}/v1/blobs/{str_blob}", None, map_headers, timeout=60,
                b_binary=True)
            check(st == 200 and by_out == by_data,
                  f"第{n_round}轮：durable 来自真实 PG 目标——接入节点经远端副本可完整读取"
                  f"（{st}，{len(by_out)} 字节）")
            break

        if n_non_pg_rounds == 0:
            check(False, f"未取到'非 PG 接入'样本（16 轮内接入节点都被选进 PG，"
                         f"其中 {n_pg_rounds} 轮；请重跑或增大轮数）")
        print(f"统计：非 PG 接入轮次 {n_non_pg_rounds}，接入节点在 PG 内轮次 {n_pg_rounds}")
        return 1 if v_failures else 0
    finally:
        terminate_all()


if __name__ == "__main__":
    sys.exit(main())
