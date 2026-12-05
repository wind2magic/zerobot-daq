#!/usr/bin/env python3
"""P2-3 故障转移 RTO 演练：kill -9 当前 Leader → 新 Leader → 写入恢复 的计时记录。

计划 P2-3 要求"三节点故障转移演练脚本 + 计时记录（kill leader→选举→写恢复）"，
并证明 RTO ≤ 15 分钟。本脚本测量：
  - RTO_election：从 kill 到**观测到**新 Leader（幸存节点 /metrics 的
    `sp_raft_is_leader`）的墙钟时间；
  - RTO_write：从 kill 到经新 Leader 完成一次完整写入（create+put+complete）的时间；
  - 数据完整性：故障前写入的对象在故障后仍可完整读回。
每轮可重启被 kill 的节点，等其追赶后进入下一轮（默认 2 轮）。输出 JSON 与时间线，
用于写入 docs/distributed-operations.md 的演练记录。

运行（需要启用节点 RPC 的构建；本机 gRPC 在 ~/opt/sp-grpc）：

    SP_TEST_SERVER_BIN=$PWD/build-grpc/storage-server \
        python3 scripts/failover_rto_drill.py --rounds 2 --out /tmp/rto.json
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import signal
import socket
import subprocess
import sys
import time
import urllib.error
import urllib.request
from pathlib import Path

k_project = "a" * 32
k_token = "b" * 64
k_nodes = ["node-1", "node-2", "node-3"]


def repo_root() -> Path:
    return Path(__file__).resolve().parents[1]


def resolve_bin() -> Path:
    str_env = os.environ.get("SP_TEST_SERVER_BIN")
    if str_env:
        path_bin = Path(str_env).resolve()
        if not path_bin.is_file():
            sys.exit(f"SP_TEST_SERVER_BIN 不存在：{path_bin}")
        return path_bin
    for str_candidate in ("build-grpc/storage-server", "build/storage-server"):
        path_bin = repo_root() / str_candidate
        if path_bin.is_file():
            return path_bin
    sys.exit("找不到 storage-server：需要启用节点 RPC 的构建（build-grpc/）")


def child_env() -> dict:
    env = dict(os.environ)
    path_lib = Path.home() / "opt" / "sp-grpc" / "lib"
    if path_lib.is_dir():
        str_old = env.get("LD_LIBRARY_PATH", "")
        env["LD_LIBRARY_PATH"] = str(path_lib) + (":" + str_old if str_old else "")
    return env


def free_port() -> int:
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        return int(sock.getsockname()[1])


def http_request(str_method: str, str_url: str, by_body: bytes | None = None,
                 map_headers: dict | None = None, n_timeout: float = 30.0,
                 b_binary: bool = False):
    map_h = dict(map_headers or {})
    req = urllib.request.Request(str_url, data=by_body, method=str_method, headers=map_h)
    try:
        with urllib.request.urlopen(req, timeout=n_timeout) as res:
            raw = res.read()
            if b_binary:
                return res.status, raw
            return res.status, (json.loads(raw) if raw else {})
    except urllib.error.HTTPError as exc:
        raw = exc.read()
        if b_binary:
            return exc.code, raw
        try:
            return exc.code, json.loads(raw)
        except Exception:  # noqa: BLE001 - 非 JSON 错误体
            return exc.code, {"raw": raw.decode(errors="replace")}


class Node:
    def __init__(self, str_node: str, path_root: Path, n_http: int, n_rpc: int,
                 str_endpoints: str, path_bin: Path) -> None:
        self.str_node = str_node
        self.path_root = path_root
        self.n_http = n_http
        self.n_rpc = n_rpc
        self.str_endpoints = str_endpoints
        self.path_bin = path_bin
        self.proc: subprocess.Popen | None = None

    def bootstrap(self) -> None:
        env = dict(child_env(), STORAGE_ROOT=str(self.path_root), SP_BOOTSTRAP_TOKEN=k_token)
        for v_args in (
            ["bootstrap-project", "rto-demo", "--id", k_project],
            ["bootstrap-token", k_project, "--write"],
        ):
            subprocess.run([str(self.path_bin), *v_args], env=env, check=True,
                           capture_output=True)

    def launch(self) -> None:
        env = dict(
            child_env(),
            STORAGE_ROOT=str(self.path_root),
            AUTH_LEGACY_TOKEN_MODE="shadow",
            NODE_ID=self.str_node,
            CLUSTER_ID="sp-rto-it",
            CLUSTER_NODES=",".join(k_nodes),
            # 三节点全新现场必须显式播种；重启时持久化 conf 仍是唯一权威。
            RAFT_SEED_MODE="bootstrap",
            CLUSTER_NODE_ENDPOINTS=self.str_endpoints,
            NODE_RPC_ADDRESS="127.0.0.1",
            NODE_RPC_PORT=str(self.n_rpc),
            LISTEN_ADDRESS="127.0.0.1",
            PORT=str(self.n_http),
            LOG_PATH=str(self.path_root / "node.log"),
            EXPIRE_SWEEP_SECONDS="2",
            METRICS_REFRESH_SECONDS="1",
            GC_GRACE_SECONDS="2",
        )
        self.proc = subprocess.Popen(
            [str(self.path_bin)],
            env=env,
            stdout=open(self.path_root / "node.out", "w"),
            stderr=subprocess.STDOUT,
        )

    def base_url(self) -> str:
        return f"http://127.0.0.1:{self.n_http}"

    def ready(self) -> bool:
        try:
            code, _ = http_request("GET", self.base_url() + "/health/ready")
            return code == 200
        except Exception:  # noqa: BLE001 - 进程未起/端口未监听
            return False

    def is_leader(self) -> bool:
        try:
            code, by_res = http_request("GET", self.base_url() + "/metrics", b_binary=True)
            if code != 200:
                return False
            for str_line in by_res.decode(errors="replace").splitlines():
                if str_line.startswith("sp_raft_is_leader "):
                    return float(str_line.split()[1]) == 1.0
        except Exception:  # noqa: BLE001
            return False
        return False

    def kill(self) -> None:
        if self.proc is not None:
            self.proc.send_signal(signal.SIGKILL)
            self.proc.wait(timeout=10)
            self.proc = None

    def stop(self) -> None:
        if self.proc is not None:
            self.proc.send_signal(signal.SIGTERM)
            try:
                self.proc.wait(timeout=10)
            except subprocess.TimeoutExpired:
                self.proc.kill()
                self.proc.wait(timeout=5)
            self.proc = None


def upload_small(node: Node, str_key: str, n_size: int = 64 * 1024) -> dict:
    by_data = hashlib.sha256(str_key.encode()).digest() * (n_size // 32)
    str_sha = hashlib.sha256(by_data).hexdigest()
    map_h = {"Authorization": f"Bearer {k_token}", "Content-Type": "application/json"}
    js_body = json.dumps({"size": n_size, "sha256": str_sha}).encode()
    # 503（选主/证书轮换期间的「元数据未跟上 Leader」）是契约上的可重试状态；
    # create 带 Idempotency-Key、getUpload 只读，短暂退避后重试安全。其余状态码
    # 仍立即失败，保留演练对真实故障的暴露。分片 PUT 与 complete 不在此重试：
    # 它们是否可恢复本身就是演练要取证的行为。
    tp_deadline = time.monotonic() + 30.0
    while True:
        code, js = http_request("POST", node.base_url() + "/v1/uploads", js_body,
                                {**map_h, "Idempotency-Key": str_key})
        if code == 201:
            break
        if code == 503 and time.monotonic() < tp_deadline:
            time.sleep(0.5)
            continue
        raise RuntimeError(f"create {code}: {js}")
    str_upload = js["upload_id"]
    n_part_size = int(js.get("part_size", n_size))
    # 创建响应是幂等缓存，不能代表会话当前状态；完成响应丢失后重试会拿到旧 OPEN。
    tp_deadline = time.monotonic() + 30.0
    while True:
        code, js_session = http_request("GET", f"{node.base_url()}/v1/uploads/{str_upload}",
                                       map_headers=map_h)
        if code == 200:
            break
        if code == 503 and time.monotonic() < tp_deadline:
            time.sleep(0.5)
            continue
        raise RuntimeError(f"getUpload {code}: {js_session}")
    if js_session.get("size") != n_size or js_session.get("sha256") != str_sha:
        raise RuntimeError("上传会话与演练数据不一致")
    str_state = js_session.get("state")
    if str_state == "COMPLETE":
        return {"blob_id": js_session["blob_id"], "data": by_data}
    if str_state not in ("OPEN", "ASSEMBLING"):
        raise RuntimeError(f"上传会话不可恢复: {str_state}")
    map_parts = {js_part["number"]: js_part for js_part in js_session.get("parts", [])}
    n_offset = 0
    n_number = 0
    while str_state == "OPEN" and n_offset < n_size:
        by_part = by_data[n_offset:n_offset + n_part_size]
        str_part_sha = hashlib.sha256(by_part).hexdigest()
        js_existing = map_parts.get(n_number)
        if js_existing is not None:
            if js_existing.get("size") != len(by_part) or js_existing.get("sha256") != str_part_sha:
                raise RuntimeError("已上传分片与演练数据不一致")
            n_offset += n_part_size
            n_number += 1
            continue
        req = urllib.request.Request(
            f"{node.base_url()}/v1/uploads/{str_upload}/parts/{n_number}",
            data=by_part, method="PUT",
            headers={"Authorization": f"Bearer {k_token}",
                     "X-Content-SHA256": str_part_sha})
        with urllib.request.urlopen(req, timeout=30) as res:
            if res.status != 200:
                raise RuntimeError(f"putPart {res.status}")
        n_offset += n_part_size
        n_number += 1
    code, js = http_request("POST", f"{node.base_url()}/v1/uploads/{str_upload}/complete",
                            b"{}", map_h)
    if code != 200:
        raise RuntimeError(f"complete {code}: {js}")
    return {"blob_id": js["blob_id"], "data": by_data}


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--rounds", type=int, default=2)
    parser.add_argument("--root", default="/tmp/sp-rto-drill")
    parser.add_argument("--out", default="")
    args = parser.parse_args()
    path_root = Path(args.root)
    import shutil

    shutil.rmtree(path_root, ignore_errors=True)
    path_root.mkdir(parents=True)
    path_bin = resolve_bin()
    map_rpc = {n: free_port() for n in k_nodes}
    map_http = {n: free_port() for n in k_nodes}
    str_endpoints = ",".join(f"{n}=127.0.0.1:{map_rpc[n]}" for n in k_nodes)
    dict_nodes = {
        n: Node(n, path_root / n, map_http[n], map_rpc[n], str_endpoints, path_bin)
        for n in k_nodes
    }
    dict_result: dict = {"bin": str(path_bin), "rounds": [], "nodes": k_nodes}
    try:
        for node in dict_nodes.values():
            node.bootstrap()
        for node in dict_nodes.values():
            node.launch()
        tp_deadline = time.monotonic() + 60
        while time.monotonic() < tp_deadline:
            if all(node.ready() for node in dict_nodes.values()):
                break
            time.sleep(0.1)
        else:
            raise RuntimeError("三节点未在 60s 内就绪")
        # 等一个稳定 Leader。
        tp_deadline = time.monotonic() + 30
        while time.monotonic() < tp_deadline and sum(
                node.is_leader() for node in dict_nodes.values()) != 1:
            time.sleep(0.05)
        # 演练前的基线写入（用于故障后完整性校验）。
        leader = next(node for node in dict_nodes.values() if node.is_leader())
        baseline = upload_small(leader, "rto-baseline")
        dict_result["baseline_blob"] = baseline["blob_id"]
        for n_round in range(args.rounds):
            leader = next(
                (node for node in dict_nodes.values() if node.is_leader()), None)
            if leader is None:
                raise RuntimeError("找不到 Leader，无法继续")
            str_old_leader = leader.str_node
            tp_kill = time.perf_counter()
            leader.kill()
            # 观测新 Leader：幸存节点里 is_leader 为真的第一个。
            v_alive = [node for node in dict_nodes.values() if node.proc is not None]
            tp_leader = None
            while time.monotonic() - tp_kill < 300:
                for node in v_alive:
                    if node.is_leader():
                        tp_leader = time.perf_counter()
                        break
                if tp_leader is not None:
                    break
                time.sleep(0.02)
            if tp_leader is None:
                raise RuntimeError("300s 内未选出新 Leader")
            new_leader = next(node for node in v_alive if node.is_leader())
            # 写入恢复：重试直到经新 Leader 完成一次写入（含重定向窗口）。
            tp_write = None
            str_write_error = ""
            for n_attempt in range(120):
                try:
                    upload_small(new_leader, f"rto-round-{n_round}-{n_attempt}")
                    tp_write = time.perf_counter()
                    break
                except Exception as e:  # noqa: BLE001 - 重试期错误用于记录
                    str_write_error = str(e)
                    time.sleep(0.1)
            if tp_write is None:
                raise RuntimeError(f"写入未恢复：{str_write_error}")
            # 完整性：从任一幸存节点读回基线对象。
            b_integrity = False
            for node in v_alive:
                try:
                    code, by_res = http_request(
                        "GET", f"{node.base_url()}/v1/blobs/{baseline['blob_id']}",
                        map_headers={"Authorization": f"Bearer {k_token}"}, b_binary=True)
                    if code == 200 and by_res == baseline["data"]:
                        b_integrity = True
                        break
                except Exception:  # noqa: BLE001
                    pass
            dict_result["rounds"].append(
                {
                    "round": n_round,
                    "killed": str_old_leader,
                    "new_leader": new_leader.str_node,
                    "rto_election_s": round(tp_leader - tp_kill, 3),
                    "rto_write_s": round(tp_write - tp_kill, 3),
                    "integrity_ok": b_integrity,
                }
            )
            print(f"round {n_round}: killed={str_old_leader} new={new_leader.str_node} "
                  f"election={tp_leader - tp_kill:.3f}s write={tp_write - tp_kill:.3f}s "
                  f"integrity={b_integrity}")
            # 重启被 kill 的节点，等它重新就绪并（尽力）追赶，为下一轮恢复三副本。
            leader_node = dict_nodes[str_old_leader]
            leader_node.launch()
            tp_deadline = time.monotonic() + 60
            while time.monotonic() < tp_deadline and not leader_node.ready():
                time.sleep(0.1)
            time.sleep(1.0)
        return 0
    finally:
        for node in dict_nodes.values():
            node.stop()
        if args.out:
            Path(args.out).write_text(json.dumps(dict_result, indent=2, ensure_ascii=False))
            print("结果写入", args.out)
        print(json.dumps(dict_result, ensure_ascii=False))


if __name__ == "__main__":
    sys.exit(main())
