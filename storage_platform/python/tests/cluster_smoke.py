"""三节点集群端到端：Raft 选举、日志复制、块三副本、故障转移。

仅需 build/storage-server（引擎 + 节点 RPC），无外部依赖：
引导在三台机器上用同一显式 --id/--token 写入相同项目/令牌。

断言：
1. 三节点各自启动后，集群选出一个 Leader（就绪探测全绿）。
2. 经任一节点写入上传并完成 → 元数据经 Raft 复制，可在其他节点读到对象。
3. 块数据落在 3 个副本节点上（ChunkStore 目录存在该 chunk）。
4. 停掉 Leader → 剩余两节点选出新 Leader，写入继续可用。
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

import sp_server  # 同目录（脚本所在目录即 sys.path[0]）

# 二进制路径统一由 sp_server 解析：缺失时打印 SKIP 并以 0 退出（本地未编译可跳过），
# 显式 SP_TEST_SERVER_BIN 无效或 SP_REQUIRE_SERVER_BIN=1 时以 2 退出（CI 不得静默跳过）。
k_bin = sp_server.require_server_bin_for_script()
# 路径可经 SP_CLUSTER_IT_ROOT 覆盖；默认用 mkdtemp 生成不可预测的独立目录，
# 避免同机并行跑多个 worktree 时互相删除。
k_root = Path(os.environ.get("SP_CLUSTER_IT_ROOT") or tempfile.mkdtemp(prefix="sp-cluster-"))

k_nodes = ["node-1", "node-2", "node-3"]
k_project = "a" * 32
k_token = "b" * 64


def free_port() -> int:
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        return int(sock.getsockname()[1])


def request(str_method, str_url, js_body=None, map_headers=None, timeout=30,
            b_binary=False, by_raw=None):
    # by_raw 直接作为请求体（分片上传等二进制正文）；js_body 走 JSON 序列化。
    by_data = by_raw if by_raw is not None else (
        json.dumps(js_body).encode() if js_body is not None else None)
    map_h = dict(map_headers or {})
    if by_data is not None and by_raw is None:
        map_h["Content-Type"] = "application/json"
    req = urllib.request.Request(str_url, data=by_data, method=str_method, headers=map_h)
    try:
        with urllib.request.urlopen(req, timeout=timeout) as res:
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

    # 每节点数据目录 + 引导（同一显式项目 ID/令牌，保证三节点元数据一致）。
    map_root = {n: k_root / n for n in k_nodes}
    for str_node in k_nodes:
        map_root[str_node].mkdir(parents=True)
        env = dict(os.environ, STORAGE_ROOT=str(map_root[str_node]),
                   SP_BOOTSTRAP_TOKEN=k_token)
        subprocess.run([str(k_bin), "bootstrap-project", "cluster-demo", "--id", k_project],
                       env=env, check=True, capture_output=True)
        subprocess.run([str(k_bin), "bootstrap-token", k_project, "--write"],
                       env=env, check=True, capture_output=True)

    # 各节点 RPC 端口 + HTTP 端口。
    map_rpc = {n: free_port() for n in k_nodes}
    map_http = {n: free_port() for n in k_nodes}
    str_endpoints = ",".join(f"{n}=127.0.0.1:{map_rpc[n]}" for n in k_nodes)
    str_cluster_nodes = ",".join(k_nodes)

    v_procs: list[subprocess.Popen] = []

    def launch(str_node, map_extra_env=None):
        env = dict(
            os.environ,
            STORAGE_ROOT=str(map_root[str_node]),
            # 这些用例用项目令牌直连引擎业务面（不覆盖账号会话）；切到账号会话前
            # 以 shadow 运行：旧 Token 认证仍可用但附 Deprecation 头。
            AUTH_LEGACY_TOKEN_MODE="shadow",
            NODE_ID=str_node,
            CLUSTER_ID="sp-cluster-it",
            CLUSTER_NODES=str_cluster_nodes,
            CLUSTER_NODE_ENDPOINTS=str_endpoints,
            NODE_RPC_ADDRESS="127.0.0.1",
            NODE_RPC_PORT=str(map_rpc[str_node]),
            LISTEN_ADDRESS="127.0.0.1",
            PORT=str(map_http[str_node]),
            LOG_PATH=str(k_root / f"{str_node}.log"),
            EXPIRE_SWEEP_SECONDS="2",
            METRICS_REFRESH_SECONDS="1",
            GC_GRACE_SECONDS="2",
            # 本用例每次都清空目录、从三个全新数据根起一套全新投票集群：多节点集中
            # 省略 RAFT_SEED_MODE 时外部新服务端拒绝启动，这里显式声明首次播种。
            RAFT_SEED_MODE="bootstrap",
        )
        # 分场景覆盖：Blob 回收闭环用例需要秒级版本保留期（默认 7 天无法等待）。
        env.update(map_extra_env or {})
        return subprocess.Popen([str(k_bin)], env=env,
                                stdout=open(k_root / f"{str_node}.out", "w"),
                                stderr=subprocess.STDOUT)

    try:
        for str_node in k_nodes:
            v_procs.append(launch(str_node))

        # 1. 三节点就绪（含 Raft 选出 Leader；多节点选举需要一次超时窗口）。
        b_ready = True
        for str_node in k_nodes:
            tp_deadline = time.monotonic() + 30
            b_ok = False
            while time.monotonic() < tp_deadline:
                try:
                    st, _ = request("GET", f"http://127.0.0.1:{map_http[str_node]}/health/ready",
                                    timeout=1)
                    if st == 200:
                        b_ok = True
                        break
                except Exception:
                    pass
                time.sleep(0.3)
            b_ready = b_ready and b_ok
        check(b_ready, "三节点全部就绪（已选出 Leader）")

        h = {"Authorization": f"Bearer {k_token}"}
        ep1 = f"http://127.0.0.1:{map_http['node-1']}"
        ep2 = f"http://127.0.0.1:{map_http['node-2']}"

        # 2. 经 node-1 上传并完成；数据经 Raft 复制。
        by_data = bytes(range(256)) * 400  # 100 KiB
        st, js = request("POST", ep1 + "/v1/uploads",
                         {"size": len(by_data), "sha256": hashlib.sha256(by_data).hexdigest()},
                         {**h, "Idempotency-Key": "cl-up"})
        check(st == 201, f"经 node-1 创建上传 {st}")
        str_upload = js.get("upload_id", "")
        n_part = js.get("part_size", 1 << 20)
        # 分片是原始字节体，用 urllib 直接发（不走 JSON 辅助）。
        for n_off in range(0, len(by_data), n_part):
            by_part = by_data[n_off:n_off + n_part]
            req = urllib.request.Request(
                f"{ep1}/v1/uploads/{str_upload}/parts/{n_off // n_part}", data=by_part,
                method="PUT", headers={**h,
                                       "X-Content-SHA256": hashlib.sha256(by_part).hexdigest()})
            with urllib.request.urlopen(req, timeout=30) as res:
                pass
        st, js = request("POST", f"{ep1}/v1/uploads/{str_upload}/complete", {}, h)
        check(st == 200, f"经 node-1 完成上传 {st} {js if st != 200 else ''}")
        str_blob = js.get("blob_id", "")
        check(bool(str_blob), "返回 blob_id")

        # 其他节点能读到对象内容（元数据经 Raft 复制 + ReadIndex 保证新鲜度）。
        # 从节点本地无块时不返回正文，但元数据读必须成功；这里是对象读，块也在
        # 3 节点各一份，因此正文应与上传一致。
        for str_node in ("node-2", "node-3"):
            st, by_out = request(
                "GET", f"http://127.0.0.1:{map_http[str_node]}/v1/blobs/{str_blob}",
                None, h, timeout=30, b_binary=True)
            check(st == 200 and by_out == by_data,
                  f"{str_node} 可读到完整对象内容（{st}，{len(by_out)} 字节）")

        # 3. 块数据落在 3 个副本节点（ChunkStore chunks/ 下存在该 chunk）。
        # 从元数据取 chunk id：用 node 上的对象记录不便直读，改为按内容哈希推导。
        str_chunk_id = hashlib.sha256(by_data).hexdigest()
        n_holders = 0
        for str_node in k_nodes:
            # 布局 <root>/chunks/<id[0:2]>/<id[2:4]>/<id>.chunk
            path_chunk = (map_root[str_node] / "chunks" / str_chunk_id[0:2] /
                          str_chunk_id[2:4] / f"{str_chunk_id}.chunk")
            if path_chunk.is_file():
                n_holders += 1
        check(n_holders == 3, f"块在 3 个节点均有副本（实际 {n_holders}）")

        # 3.5 副本回退（§6.2 第 3 步）：删掉 node-3 上的本地块，它仍应能通过
        # 其他副本读到完整对象（读路径按副本列表回退）。
        path_local = (map_root["node-3"] / "chunks" / str_chunk_id[0:2] /
                      str_chunk_id[2:4] / f"{str_chunk_id}.chunk")
        if path_local.is_file():
            path_local.unlink()
        st, by_out = request("GET", f"http://127.0.0.1:{map_http['node-3']}/v1/blobs/{str_blob}",
                             None, h, timeout=30, b_binary=True)
        check(st == 200 and by_out == by_data,
              f"node-3 本地块缺失时从其他副本回退读取（{st}，{len(by_out)} 字节）")

        # 3.6 修复巡检（§6.3）：删掉 node-3 的块，等一个维护周期后应被拉回。
        # 维护周期由 EXPIRE_SWEEP_SECONDS 控制，测试里设为 2 秒。
        b_repaired = False
        tp_deadline = time.monotonic() + 20
        while time.monotonic() < tp_deadline:
            if path_local.is_file():
                b_repaired = True
                break
            time.sleep(0.5)
        check(b_repaired, "被删除的副本经修复巡检自动重建")

        # 3.7 scrubber 检出损坏并重建：把 node-3 的块内容改坏（长度不变但摘要
        # 不符），修复巡检必须识别为损坏并覆盖重建，而不是幂等短路跳过。
        if path_local.is_file():
            path_local.write_bytes(b"x" * path_local.stat().st_size)
        b_fixed = False
        tp_deadline = time.monotonic() + 20
        while time.monotonic() < tp_deadline:
            if path_local.is_file():
                if hashlib.sha256(path_local.read_bytes()).hexdigest() == str_chunk_id:
                    b_fixed = True
                    break
            time.sleep(0.5)
        check(b_fixed, "被改坏的副本经 scrubber 检出并重建")

        # 4. 故障转移：停掉真正的 Leader，其余节点选出新 Leader。
        # 找出 Leader：其日志里有 raft_leader 事件。必须停 Leader 本身，
        # 否则测不到"Leader 宕机后重新选主"（停非 Leader 没有挑战）。
        str_leader = ""
        for _n in k_nodes:
            if "raft_leader" in (k_root / f"{_n}.log").read_text():
                str_leader = _n
                break
        print("  Leader 节点:", str_leader)
        v_survivors = [n for n in k_nodes if n != str_leader] if str_leader else k_nodes[1:]
        n_leader_index = k_nodes.index(str_leader) if str_leader else 0
        v_procs[n_leader_index].send_signal(signal.SIGTERM)
        v_procs[n_leader_index].wait(timeout=15)
        v_endpoints_survivor = [f"http://127.0.0.1:{map_http[n]}" for n in v_survivors]
        b_recovered = False
        tp_deadline = time.monotonic() + 30
        while time.monotonic() < tp_deadline:
            try:
                v_results = [request("GET", _ep + "/health/ready", timeout=2)[0]
                             for _ep in v_endpoints_survivor]
                if all(_st == 200 for _st in v_results):
                    # 再等一次选举窗口，确保新 Leader 稳定。
                    time.sleep(2)
                    v_results = [request("GET", _ep + "/health/ready", timeout=2)[0]
                                 for _ep in v_endpoints_survivor]
                    if all(_st == 200 for _st in v_results):
                        b_recovered = True
                        break
            except Exception:
                pass
            time.sleep(0.5)
        check(b_recovered, f"停掉 Leader({str_leader or '?'}) 后集群重新选出 Leader 并恢复就绪")

        # 新 Leader 可继续写入（经任一存活节点，写路径会转发给新 Leader）。
        ep_after = v_endpoints_survivor[0]
        by2 = bytes(range(128)) * 200
        st, js = request("POST", ep_after + "/v1/uploads",
                         {"size": len(by2), "sha256": hashlib.sha256(by2).hexdigest()},
                         {**h, "Idempotency-Key": "cl-up2"}, timeout=30)
        check(st == 201, f"故障转移后仍可写入（创建上传 {st}）")
    finally:
        for proc in v_procs:
            if proc.poll() is None:
                proc.send_signal(signal.SIGTERM)
        for proc in v_procs:
            try:
                proc.wait(timeout=10)
            except Exception:
                proc.kill()

    # ------------------------------------------------------------------
    # GC 回归：孤儿块回收不得误删仍被引用的数据（每个节点都跑维护循环）。
    # 用 **4 节点**集群：3 副本 + 1 个非持有者。非持有者本地没有块文件；
    # 若它把"本地无文件"的块判成孤儿并提交 delete_chunk，副本上的文件会被删掉
    # （对象记录还在，读取时全 404）。3 节点时每个节点都是副本，走不到这条路径。
    # ------------------------------------------------------------------
    k_gc_nodes = [*k_nodes, "node-4"]
    if k_root.exists():
        shutil.rmtree(k_root)
    k_root.mkdir(parents=True)
    for str_node in k_gc_nodes:
        map_root[str_node] = k_root / str_node
        map_root[str_node].mkdir(parents=True)
        env = dict(os.environ, STORAGE_ROOT=str(map_root[str_node]),
                   SP_BOOTSTRAP_TOKEN=k_token)
        subprocess.run([str(k_bin), "bootstrap-project", "gc-cluster", "--id", k_project],
                       env=env, check=True, capture_output=True)
        subprocess.run([str(k_bin), "bootstrap-token", k_project, "--write"],
                       env=env, check=True, capture_output=True)
    map_rpc.update({n: free_port() for n in k_gc_nodes if n not in map_rpc})
    map_http.update({n: free_port() for n in k_gc_nodes if n not in map_http})
    str_cluster_nodes = ",".join(k_gc_nodes)
    str_endpoints = ",".join(f"{n}=127.0.0.1:{map_rpc[n]}" for n in k_gc_nodes)
    v_procs = []
    try:
        for str_node in k_gc_nodes:
            v_procs.append(launch(str_node))
        b_ready = True
        for str_node in k_gc_nodes:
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
        check(b_ready, "GC 回归：四节点就绪（3 副本 + 1 非持有者）")

        h_gc = {"Authorization": f"Bearer {k_token}"}
        by_gc = bytes(range(256)) * 512  # 128 KiB
        st, js = request("POST", f"http://127.0.0.1:{map_http['node-2']}/v1/uploads",
                         {"size": len(by_gc), "sha256": hashlib.sha256(by_gc).hexdigest()},
                         {**h_gc, "Idempotency-Key": "gc-1"}, timeout=30)
        check(st == 201, f"GC 回归：创建上传 {st}")
        str_upload = js.get("upload_id", "")
        st, js = request("PUT",
                         f"http://127.0.0.1:{map_http['node-2']}/v1/uploads/{str_upload}/parts/0",
                         None,
                         {**h_gc, "X-Content-SHA256": hashlib.sha256(by_gc).hexdigest()},
                         timeout=60, b_binary=True, by_raw=by_gc)
        check(st == 200, f"GC 回归：上传分片 {st}")
        st, js = request("POST",
                         f"http://127.0.0.1:{map_http['node-2']}/v1/uploads/{str_upload}/complete",
                         {}, h_gc, timeout=60)
        check(st == 200, f"GC 回归：完成上传 {st} {'' if st == 200 else js}")
        str_blob = js.get("blob_id", "")

        # 记录"上传刚完成时"哪些节点持有该块文件。上传分片会在接入节点本地也
        # 落一份，所以未必恰好等于 3；关键不变量是这份集合只能不变，不能变小
        # ——非持有者（本地无文件）若发起回收，副本节点上的文件就会被删掉。
        def holders() -> set:
            v_out = set()
            for str_node in k_gc_nodes:
                k_chunks = map_root[str_node] / "chunks"
                if k_chunks.exists() and any(
                        p.stat().st_size == len(by_gc) for p in k_chunks.rglob("*.chunk")):
                    v_out.add(str_node)
            return v_out

        set_before = holders()
        check(len(set_before) >= 3, f"GC 回归：上传后有 ≥3 个节点持有块（实际 {len(set_before)}）")

        # 等超过宽限与多轮维护扫描（EXPIRE_SWEEP_SECONDS=2/轮）。启动已带
        # GC_GRACE_SECONDS=2；若回收判据有误，块元数据会在此窗口被删、副本消失。
        time.sleep(12)
        b_all_read = True
        for str_node in k_gc_nodes:
            st, by_out = request("GET",
                                 f"http://127.0.0.1:{map_http[str_node]}/v1/blobs/{str_blob}",
                                 None, h_gc, timeout=30, b_binary=True)
            if st != 200 or by_out != by_gc:
                b_all_read = False
        check(b_all_read, "GC 回归：宽限期后对象仍可从全部节点完整读取（块未被误删）")
        set_after = holders()
        # 只允许集合变大（修复巡检补齐缺失副本），绝不允许多节点被回收删掉。
        check(set_before <= set_after,
              f"GC 回归：没有任何节点丢失块文件（前 {sorted(set_before)} / 后 {sorted(set_after)}）")
        check(len(set_after) >= 3, f"GC 回归：宽限期后仍有 ≥3 份副本（实际 {len(set_after)}）")
    finally:
        for proc in v_procs:
            if proc.poll() is None:
                proc.send_signal(signal.SIGTERM)
        for proc in v_procs:
            try:
                proc.wait(timeout=10)
            except Exception:
                proc.kill()

    # ------------------------------------------------------------------
    # Blob 回收闭环（B123-R01 / P0-4）：跨版本共享 Blob 的墓碑保留期保护 +
    # 全部墓碑过期后回收必须完成。真实非空 Blob（128 KiB），三节点读取校验。
    #
    # 现场（保留期 12s）：
    #   t0   删 v1（仍被 v2 引用）        v1 到期 t0+12
    #   t0+8 删 v2（v2 同样引用该 Blob）  v2 到期 t0+20
    # 判据：t0+16 时 v1 已到期且维护循环已跑过多轮——**若回收只按"存活版本"判定，
    # 两个墓碑都不在存活集合里，Blob 会在 v2 保留期内被物理回收**（缺陷）；
    # 正确实现必须在 v2 的保留期内跳过 v1 的回收。t0+20 之后 v2 到期，两轮之后
    # 回收必须真正完成（404）——不得让两个墓碑永久互保。
    # ------------------------------------------------------------------
    k_r01_retention = 12
    if k_root.exists():
        shutil.rmtree(k_root)
    k_root.mkdir(parents=True)
    for str_node in k_nodes:
        map_root[str_node] = k_root / str_node
        map_root[str_node].mkdir(parents=True)
        env = dict(os.environ, STORAGE_ROOT=str(map_root[str_node]),
                   SP_BOOTSTRAP_TOKEN=k_token)
        subprocess.run([str(k_bin), "bootstrap-project", "blob-gc", "--id", k_project],
                       env=env, check=True, capture_output=True)
        subprocess.run([str(k_bin), "bootstrap-token", k_project, "--write"],
                       env=env, check=True, capture_output=True)
    map_rpc.update({n: free_port() for n in k_nodes})
    map_http.update({n: free_port() for n in k_nodes})
    str_cluster_nodes = ",".join(k_nodes)
    str_endpoints = ",".join(f"{n}=127.0.0.1:{map_rpc[n]}" for n in k_nodes)
    v_procs = []
    try:
        for str_node in k_nodes:
            v_procs.append(launch(
                str_node, {"VERSION_RETENTION_SECONDS": str(k_r01_retention)}))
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
        check(b_ready, "Blob 回收闭环：三节点就绪")

        h_r01 = {"Authorization": f"Bearer {k_token}"}
        ep_r01 = f"http://127.0.0.1:{map_http['node-1']}"
        by_blob = bytes(range(256)) * 512  # 128 KiB 真实非空正文
        st, js = request("POST", ep_r01 + "/v1/uploads",
                         {"size": len(by_blob), "sha256": hashlib.sha256(by_blob).hexdigest()},
                         {**h_r01, "Idempotency-Key": "r01-up"}, timeout=30)
        check(st == 201, f"Blob 回收闭环：创建上传 {st}")
        str_upload = js.get("upload_id", "")
        st, js = request("PUT", f"{ep_r01}/v1/uploads/{str_upload}/parts/0", None,
                         {**h_r01, "X-Content-SHA256": hashlib.sha256(by_blob).hexdigest()},
                         timeout=60, b_binary=True, by_raw=by_blob)
        check(st == 200, f"Blob 回收闭环：上传分片 {st}")
        st, js = request("POST", f"{ep_r01}/v1/uploads/{str_upload}/complete", {}, h_r01,
                         timeout=60)
        check(st == 200, f"Blob 回收闭环：完成上传 {st}")
        str_blob = js.get("blob_id", "")

        st, js = request("POST", ep_r01 + "/v1/packages", {},
                         {**h_r01, "Idempotency-Key": "r01-pkg"}, timeout=30)
        check(st == 201, f"Blob 回收闭环：创建数据包 {st}")
        str_pkg = js.get("package_id", "")
        js_manifest = {"metadata": {"device": "d-r01", "task": "t-r01"},
                       "entries": [{"path": "raw/shared.bin", "role": "raw",
                                    "blob_id": str_blob}]}

        # v1：引用共享 Blob 并发布。
        st, js = request("POST", f"{ep_r01}/v1/packages/{str_pkg}/versions",
                         {"expected_parent_version": 0},
                         {**h_r01, "Idempotency-Key": "r01-v1"}, timeout=30)
        check(st == 201, f"Blob 回收闭环：创建 v1 {st} {'' if st == 201 else js}")
        n_v1 = int(js.get("version", 0))
        st, js = request("PUT",
                         f"{ep_r01}/v1/packages/{str_pkg}/versions/{n_v1}/manifest",
                         js_manifest, h_r01, timeout=30)
        check(st == 200, f"Blob 回收闭环：v1 清单 {st} {'' if st == 200 else js}")
        str_digest1 = js.get("manifest_digest", "")
        st, js = request("POST",
                         f"{ep_r01}/v1/packages/{str_pkg}/versions/{n_v1}/publish",
                         {"manifest_digest": str_digest1},
                         {**h_r01, "Idempotency-Key": "r01-pub1"}, timeout=30)
        check(st == 200, f"Blob 回收闭环：发布 v1 {st} {'' if st == 200 else js}")

        # v2：引用**同一个** Blob 并发布（跨版本共享）。
        st, js = request("POST", f"{ep_r01}/v1/packages/{str_pkg}/versions",
                         {"expected_parent_version": n_v1},
                         {**h_r01, "Idempotency-Key": "r01-v2"}, timeout=30)
        check(st == 201, f"Blob 回收闭环：创建 v2 {st} {'' if st == 201 else js}")
        n_v2 = int(js.get("version", 0))
        st, js = request("PUT",
                         f"{ep_r01}/v1/packages/{str_pkg}/versions/{n_v2}/manifest",
                         js_manifest, h_r01, timeout=30)
        check(st == 200, f"Blob 回收闭环：v2 清单 {st} {'' if st == 200 else js}")
        str_digest2 = js.get("manifest_digest", "")
        st, js = request("POST",
                         f"{ep_r01}/v1/packages/{str_pkg}/versions/{n_v2}/publish",
                         {"manifest_digest": str_digest2},
                         {**h_r01, "Idempotency-Key": "r01-pub2"}, timeout=30)
        check(st == 200, f"Blob 回收闭环：发布 v2 {st} {'' if st == 200 else js}")

        # 三节点读取真实非空正文（非仅响应码）。
        b_read = True
        for str_node in k_nodes:
            st, by_out = request(
                "GET", f"http://127.0.0.1:{map_http[str_node]}/v1/blobs/{str_blob}",
                None, h_r01, timeout=30, b_binary=True)
            if st != 200 or by_out != by_blob:
                b_read = False
        check(b_read, "Blob 回收闭环：三节点均可读完整非空 Blob 正文（128 KiB 逐字节一致）")

        # t0：删 v1。此时 v2 仍是已发布（存活）版本，回收必须因"仍被引用"跳过。
        st, _ = request("DELETE", f"{ep_r01}/v1/packages/{str_pkg}/versions/{n_v1}",
                        None, h_r01, timeout=30)
        check(st == 204, f"Blob 回收闭环：删除 v1 {st}")
        time.sleep(8)
        # t0+8：删 v2（同样引用该 Blob）→ 两个墓碑共享同一 Blob，v2 保留期至 t0+20。
        st, _ = request("DELETE", f"{ep_r01}/v1/packages/{str_pkg}/versions/{n_v2}",
                        None, h_r01, timeout=30)
        check(st == 204, f"Blob 回收闭环：删除 v2 {st}")

        # t0+16：v1 已到期（t0+12）且维护循环已跑过多轮；v2 仍在保留期内（至 t0+20）。
        time.sleep(8)
        b_still = True
        v_detail: list[str] = []
        for str_node in k_nodes:
            st, by_out = request(
                "GET", f"http://127.0.0.1:{map_http[str_node]}/v1/blobs/{str_blob}",
                None, h_r01, timeout=30, b_binary=True)
            v_detail.append(f"{str_node}={st}")
            if st != 200 or by_out != by_blob:
                b_still = False
        check(b_still,
              "Blob 回收闭环：先过期的墓碑不得在另一墓碑保留期内回收共享 Blob"
              f"（{', '.join(v_detail)}）")

        # t0+20 之后 v2 也到期：回收必须最终完成，不得两个墓碑永久互保。
        b_gone = False
        tp_deadline = time.monotonic() + 30
        while time.monotonic() < tp_deadline:
            st, _ = request("GET", f"{ep_r01}/v1/blobs/{str_blob}?probe=1", None, h_r01,
                            timeout=10, b_binary=True)
            if st == 404:
                b_gone = True
                break
            time.sleep(1)
        check(b_gone, "Blob 回收闭环：全部墓碑过期后回收必须完成（共享 Blob 变 404，不得永久互保）")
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
