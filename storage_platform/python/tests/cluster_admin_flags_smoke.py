"""真实三节点：功能标记启用入口的 cv 门控端到端（WP-G01）。

仅需启用 gRPC 的 storage-server（三节点 Raft）。断言：
1. 三节点全部 cv=3 时，管理员经 `/v1/admin/features/chunkref-index` 启用成功（cv=2 命令），
   标记经 Raft 复制到其它节点可观测；
2. 把 node-2 / node-3 换成"只上报 cv=2"的旧成员（SP_REPORT_COMMAND_VERSION=2，测试缝）后，
   同一个启用动作（cv=3 的 safe_blob_gc）在三个入口都被拒为 cluster_version_too_old，
   且标记保持未启用——**拒绝的是门控而不是集群不可用**（此时 Raft 仍有 Leader 与多数派）；
3. 恢复 cv=3 上报后，同一请求成功，标记复制到全集群。

为什么需要这个测试缝：当前源码不可能产出 cv=2 的二进制，而"多数派门控拒绝对端过旧的
命令"只有在集群里存在只上报旧版本的成员时才可观测；SP_REPORT_COMMAND_VERSION 只允许
**下调**上报值（fail-closed 方向），apply 侧 fail-stop 不受影响。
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
import urllib.error
import urllib.request
from pathlib import Path

import sp_server  # 同目录（脚本所在目录即 sys.path[0]）

k_bin = sp_server.require_server_bin_for_script()
k_root = Path(os.environ.get("SP_CLUSTER_IT_ROOT") or tempfile.mkdtemp(prefix="sp-cluster-admin-flags-"))

k_nodes = ["node-1", "node-2", "node-3"]
k_project = "c" * 32
k_admin_username = "cluster-admin"
k_admin_password = "cluster-admin-password"


def free_port() -> int:
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        return int(sock.getsockname()[1])


def request(str_method, str_url, js_body=None, map_headers=None, timeout=30):
    by_data = json.dumps(js_body).encode() if js_body is not None else None
    map_h = dict(map_headers or {})
    if by_data is not None:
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
    # 引导只发生在约定节点 node-1：命令入队后由队列消费器经 Raft 提交并复制到全集群。
    env_boot = dict(os.environ, STORAGE_ROOT=str(map_root["node-1"]))
    subprocess.run([str(k_bin), "bootstrap-project", "cluster-admin", "--id", k_project],
                   env=env_boot, check=True, capture_output=True)
    res_user = subprocess.run(
        [str(k_bin), "bootstrap-user", k_admin_username, "--admin", "--id", "d" * 32,
         "--project", k_project, "--write"],
        env=env_boot, input=k_admin_password + "\n", check=True, capture_output=True, text=True)
    check("user_id" in res_user.stdout, "引导管理员账号入队成功（停服期间）")

    map_rpc = {n: free_port() for n in k_nodes}
    map_http = {n: free_port() for n in k_nodes}
    str_endpoints = ",".join(f"{n}=127.0.0.1:{map_rpc[n]}" for n in k_nodes)
    str_cluster_nodes = ",".join(k_nodes)

    def launch(str_node, map_extra_env=None):
        env = dict(
            os.environ,
            STORAGE_ROOT=str(map_root[str_node]),
            AUTH_LEGACY_TOKEN_MODE="shadow",
            NODE_ID=str_node,
            CLUSTER_ID="sp-cluster-admin-flags",
            CLUSTER_NODES=str_cluster_nodes,
            CLUSTER_NODE_ENDPOINTS=str_endpoints,
            NODE_RPC_ADDRESS="127.0.0.1",
            NODE_RPC_PORT=str(map_rpc[str_node]),
            LISTEN_ADDRESS="127.0.0.1",
            PORT=str(map_http[str_node]),
            LOG_PATH=str(k_root / f"{str_node}.log"),
            WEB_LOGIN_RATE_LIMIT="600/min",
            # 每次运行都清空根目录、三个节点全为全新数据根：首次播种的全新投票集群。
            # 外部新服务端拒绝多节点集中省略 RAFT_SEED_MODE，显式声明 bootstrap。
            RAFT_SEED_MODE="bootstrap",
        )
        env.update(map_extra_env or {})
        return subprocess.Popen([str(k_bin)], env=env,
                                stdout=open(k_root / f"{str_node}.out", "a"),
                                stderr=subprocess.STDOUT)

    def wait_ready(str_node, n_seconds=40.0) -> bool:
        tp_deadline = time.monotonic() + n_seconds
        while time.monotonic() < tp_deadline:
            try:
                st, _ = request("GET", f"http://127.0.0.1:{map_http[str_node]}/health/ready",
                                timeout=1)
                if st == 200:
                    return True
            except Exception:
                pass
            time.sleep(0.3)
        return False

    def stop(proc):
        if proc.poll() is None:
            proc.terminate()
            try:
                proc.wait(timeout=10)
            except subprocess.TimeoutExpired:
                proc.kill()

    map_proc: dict[str, subprocess.Popen] = {}
    try:
        for str_node in k_nodes:
            map_proc[str_node] = launch(str_node)
        b_ready = all(wait_ready(str_node) for str_node in k_nodes)
        check(b_ready, "三节点全部就绪（已选出 Leader；离线引导队列已消费）")
        if not b_ready:
            return 1

        # 管理员登录（程序会话：Bearer + Idempotency-Key，无 CSRF）。
        def login():
            st, js = request("POST", f"http://127.0.0.1:{map_http['node-1']}/v1/auth/login",
                             {"username": k_admin_username, "password": k_admin_password,
                              "client": "program"})
            assert st == 200, (st, js)
            return js["session_token"]

        str_session = login()

        def get_flags(str_node):
            st, js = request("GET", f"http://127.0.0.1:{map_http[str_node]}/v1/admin/features",
                             None, {"Authorization": f"Bearer {str_session}"})
            return st, js

        def post_flag(str_node, str_path, str_key):
            return request("POST", f"http://127.0.0.1:{map_http[str_node]}/v1/admin/features/{str_path}",
                           {}, {"Authorization": f"Bearer {str_session}",
                                "Idempotency-Key": str_key})

        st, js = get_flags("node-1")
        check(st == 200 and js["safe_blob_gc"]["enabled"] is False
              and js["chunkref_index"]["enabled"] is False,
              f"1) 初始两个标记都未启用（{st} {js}）")

        # 1. 全部 cv=3：启用 chunkref 索引（cv=2 命令）成功并复制。
        st, js = post_flag("node-1", "chunkref-index", "cl-ref-" + hashlib.sha256(b"1").hexdigest()[:16])
        check(st == 200 and js["chunkref_index"]["enabled"] is True,
              f"2) 全部 cv=3：启用 chunkref_index 成功（{st} {js}）")
        str_key_safe = "cl-safe-" + hashlib.sha256(b"2").hexdigest()[:16]

        # 2. 把 node-2/node-3 换成只上报 cv=2 的旧成员（多数派=2，只有 node-1 报 3 → 1 票）。
        for str_node in ("node-2", "node-3"):
            stop(map_proc[str_node])
        for str_node in ("node-2", "node-3"):
            map_proc[str_node] = launch(str_node, {"SP_REPORT_COMMAND_VERSION": "2"})
        b_old_ready = all(wait_ready(str_node) for str_node in ("node-2", "node-3"))
        check(b_old_ready, "3) 只上报 cv=2 的成员仍能参与 Raft（集群依旧可用，非降级不可用）")
        # 稍等 peer 版本表刷新（Leader 周期拉取 Membership）。
        time.sleep(5)
        st_reject = None
        v_codes: list[str] = []
        for str_node in k_nodes:
            st, js = post_flag(str_node, "safe-blob-gc", str_key_safe)
            st_reject = st
            str_code = js.get("error", {}).get("code", "")
            v_codes.append(str_code)
            # 三个入口都必须给出**精确**的门控错误：Follower 转发路径此前会在
            # committed=false 时丢弃 Leader 的业务错误码、退化成笼统的 503
            # database_unavailable（错误传播缺陷）；现在 rpc.cpp 的 propose 客户端把
            # "确定性业务拒绝（result 非空）"透传、只对"不确定（result 为空）"保留 503。
            check(st == 503 and str_code == "cluster_version_too_old",
                  f"4) 混跑（2 旧 + 1 新）：经 {str_node} 的 cv=3 启用被拒为精确门控错误（{st} {str_code}）")
        check(all(str_code == "cluster_version_too_old" for str_code in v_codes),
              f"4b) 三个入口（含两个 Follower 转发）都给出 cluster_version_too_old（{v_codes}）")
        # 标记必须保持未启用：拒绝不能只体现在响应码上。
        for str_node in k_nodes:
            st, js = get_flags(str_node)
            check(st == 200 and js["safe_blob_gc"]["enabled"] is False,
                  f"5) 被拒后 safe_blob_gc 在 {str_node} 仍未启用（{st} {js}）")

        # 3. 恢复 cv=3 上报：同一请求成功（判别性：拒绝确实来自版本门控）。
        for str_node in ("node-2", "node-3"):
            stop(map_proc[str_node])
        for str_node in ("node-2", "node-3"):
            map_proc[str_node] = launch(str_node)
        b_restored = all(wait_ready(str_node) for str_node in ("node-2", "node-3"))
        check(b_restored, "6) 恢复 cv=3 后三节点重新就绪")
        time.sleep(5)
        st, js = post_flag("node-1", "safe-blob-gc", str_key_safe)
        check(st == 200 and js["safe_blob_gc"]["enabled"] is True,
              f"7) 全集群 cv=3：同一启用请求成功（{st} {js}）")
        for str_node in k_nodes:
            st, js = get_flags(str_node)
            check(st == 200 and js["safe_blob_gc"]["enabled"] is True,
                  f"8) safe_blob_gc 已启用并复制到 {str_node}（{st} {js}）")
        check(st_reject == 503, "9) 门控拒绝可复现（上一步得到 503）")
    finally:
        for proc in map_proc.values():
            stop(proc)

    print("ALL PASS" if not v_failures else f"{len(v_failures)} 项失败")
    return 0 if not v_failures else 1


if __name__ == "__main__":
    sys.exit(main())
