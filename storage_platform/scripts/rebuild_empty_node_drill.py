#!/usr/bin/env python3
"""空目录重建节点演练（节点本地数据不可用后以空目录重建，见 docs/distributed-operations.md「节点替换」）。

被演练的流程（见 docs/distributed-operations.md「节点替换」一节）：
以**相同 node_id 与端点**、**空数据目录**把故障节点拉起来，靠 Raft 追日志 /
InstallSnapshot 与块修复巡检回到与其它节点一致的状态。

判据（全部 PASS 才算通过；任一 FAIL 以非零退出，**缺三节点能力时明确失败，不静默跳过**）：

  A. 三节点集群就绪，且恰有一个 Leader（无 gRPC 的构建会拒绝多节点配置：日志出现
     engine.multi_node_requires_rpc，此时脚本以 2 退出并指明要用 build-grpc 的二进制）。
  B. 写入可验证数据（项目记录 + 上传 + 对象 + 数据包版本），三节点均可逐字节读回。
  C. 被重建节点停掉后数据目录被清空（清空后目录列表为空）。
  D. 以相同 node_id/端点重启后，节点在 --ready-timeout 内 /health/ready 200，
     且 applied_index 追上 Leader 的 commit_index（记录恢复耗时）。
  E. 重建节点本地持有与其它节点一致的集群状态：带项目令牌经**该节点自身**的 HTTP
     读取对象逐字节一致；停服后 bootstrap-list-projects 的项目集合与 Leader 相同。
  F. 集群整体未受影响：其它两节点全程就绪、Leader 未变、重建后仍可写入且三节点可读。
  G. 块数据经修复巡检回到重建节点本地（3 副本时每个节点都是持有者）。

三个场景（--case 选择，默认 all）：

  snapshot    Leader 已有快照覆盖引导命令 → 空目录节点应经 InstallSnapshot 追平。
              路径证据取 **Leader** 日志的 engine.raft_snapshot_installed_remote（含 peer 与
              snapshot_index）；重建节点自己的 engine.raft_snapshot 只是它追平后自行导出的
              快照，不能当作"安装过"的证据，故另记 inspect-state 的 snapshot_index 作旁证。
  log-only    Leader 无快照（日志完整）→ 空目录节点应从 index 1 的日志复制追平；
              本场景用来验证「引导写入不在 Raft 日志里，重建节点启动前必须先重新引导」这条
              文档结论是否仍然成立（管理命令层落地后 bootstrap-* 改为经本节点 admin_queue
              提交、由引擎经 Raft 生效）。
  rebootstrap 按文档步骤：清空目录后先用**相同显式 --id/--token** 重新引导，再启动。
              断言队列确实被排空并经 Raft 追加提交（/health/ready 有队列门控），
              且不产生重复项目、集群状态不变。

说明：清空的是**整个数据目录**（比 distributed-operations 里"清空 meta/ 与 raft/"更彻底，
覆盖磁盘损坏后目录被清空/为空的最坏情形）。

用法：

  SP_TEST_SERVER_BIN=$PWD/build-grpc/storage-server \
      python3 scripts/rebuild_empty_node_drill.py            # 三个场景
  SP_TEST_SERVER_BIN=... python3 scripts/rebuild_empty_node_drill.py --case rebootstrap
  SP_DRILL_KEEP=1 保留 /tmp/sp-rebuild-drill 下的日志与数据目录（默认演练结束即删除）

环境变量：SP_TEST_SERVER_BIN（必需；指向 gRPC 构建的 storage-server）、
SP_DRILL_ROOT（临时根，默认 /tmp/sp-rebuild-drill）、SP_REQUIRE_SERVER_BIN（冗余，
本脚本对缺二进制一律硬失败）。
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import shutil
import signal
import socket
import subprocess
import sys
import time
import urllib.error
import urllib.request
from pathlib import Path

k_repo_root = Path(__file__).resolve().parents[1]
k_root = Path(os.environ.get("SP_DRILL_ROOT", "/tmp/sp-rebuild-drill"))
k_nodes = ["node-1", "node-2", "node-3"]
k_project_id = "a" * 32
k_project_name = "rebuild-drill"
k_token = "b" * 64
# SNAPSHOT_THRESHOLD 的下限是 100（config.cpp 的 envUint64 校验范围），用它强制快照。
k_snapshot_threshold = "100"
k_snapshot_min_interval_ms = "1000"
# 生成足够多条目跨过快照阈值；留出余量避免刚好差几条。
k_entries_target = 130
# 无快照场景：把阈值顶到上限，保证演练期间不产生快照（日志完整保留）。
k_snapshot_threshold_off = "10000000"
# 无快照场景只需少量条目（引导命令已在日志里），避免演练空转。
k_fill_log_only = 20

# 不信任宿主代理环境（宿主上存在不可达代理，会拦截 127.0.0.1 请求）。
k_opener = urllib.request.build_opener(urllib.request.ProxyHandler({}))


def die(str_message: str) -> None:
    print(f"FATAL {str_message}", file=sys.stderr)
    sys.exit(2)


def resolve_server_bin() -> Path:
    """解析服务端二进制：缺失或不可执行一律硬失败（不跳过）。"""
    str_explicit = os.environ.get("SP_TEST_SERVER_BIN", "")
    if str_explicit:
        path_bin = Path(str_explicit)
        if not path_bin.is_file() or not os.access(path_bin, os.X_OK):
            die(f"SP_TEST_SERVER_BIN 指向不可用路径：{path_bin}")
        return path_bin
    path_default = k_repo_root / "build-grpc" / "storage-server"
    if path_default.is_file() and os.access(path_default, os.X_OK):
        return path_default
    die("未找到 storage-server：请显式设置 SP_TEST_SERVER_BIN=<abs>/build-grpc/storage-server"
        "（三节点演练需要启用节点 RPC 的构建）。")


def free_ports(n_count: int) -> list[int]:
    """Hold every allocation until the complete set is chosen to prevent reuse."""
    v_sockets = []
    try:
        for _ in range(n_count):
            sock_any = socket.socket()
            v_sockets.append(sock_any)
            sock_any.bind(("127.0.0.1", 0))
        return [int(sock_any.getsockname()[1]) for sock_any in v_sockets]
    finally:
        for sock_any in v_sockets:
            sock_any.close()


def request(str_method: str, str_url: str, js_body=None, map_headers=None, timeout: float = 30.0,
            b_binary: bool = False, by_raw: bytes | None = None):
    by_data = by_raw if by_raw is not None else (
        json.dumps(js_body).encode() if js_body is not None else None)
    map_h = dict(map_headers or {})
    if by_data is not None and by_raw is None:
        map_h["Content-Type"] = "application/json"
    req = urllib.request.Request(str_url, data=by_data, method=str_method, headers=map_h)
    try:
        with k_opener.open(req, timeout=timeout) as res:
            by_body = res.read()
            if b_binary:
                return res.status, by_body
            return res.status, (json.loads(by_body) if by_body else {})
    except urllib.error.HTTPError as exc:
        by_body = exc.read()
        if b_binary:
            return exc.code, by_body
        try:
            return exc.code, json.loads(by_body)
        except Exception:
            return exc.code, {"raw": by_body.decode(errors="replace")}
    except Exception as exc:  # 连接被拒/超时：调用方按状态码 -1 处理
        return -1, {"error": str(exc)}


def fetch_metrics(str_base: str) -> dict:
    """读 /metrics，返回 gauge 字典（顺带驱动维护循环：maybeSnapshot/修复巡检都在其中）。"""
    n_status, str_body = request("GET", str_base + "/metrics", timeout=10, b_binary=True)
    map_out = {}
    if n_status != 200:
        return map_out
    for str_line in str_body.decode(errors="replace").splitlines():
        if str_line.startswith("#") or not str_line.strip():
            continue
        v_parts = str_line.split()
        if len(v_parts) >= 2:
            try:
                map_out[v_parts[0]] = float(v_parts[1])
            except ValueError:
                continue
    return map_out


def read_log(path_log: Path) -> str:
    try:
        return path_log.read_text(errors="replace")
    except OSError:
        return ""


def find_leader(map_port: dict, v_nodes: list, fp_timeout: float = 0.0) -> str:
    """返回唯一 Leader 的节点名；无人自称 Leader 时返回空串。

    sp_raft_* 由维护循环刷新（默认最长滞后 EXPIRE_SWEEP_SECONDS），刚就绪时读到的可能
    还是上一轮的空值，因此按需轮询到 fp_timeout。"""
    tp_deadline = time.monotonic() + fp_timeout
    while True:
        v_leaders = [str_node for str_node in v_nodes
                     if fetch_metrics(f"http://127.0.0.1:{map_port[str_node]}").get(
                         "sp_raft_is_leader", 0) == 1]
        if len(v_leaders) == 1:
            return v_leaders[0]
        if time.monotonic() >= tp_deadline:
            return ""
        time.sleep(0.5)


class DrillCase:
    """一个演练场景：三节点集群 + 重建 + 断言。"""

    def __init__(self, str_case: str, path_bin: Path, b_snapshot: bool, b_rebootstrap: bool,
                 fp_ready_timeout: float = 90.0, fp_catchup_timeout: float = 90.0):
        self.m_strCase = str_case
        self.m_pathBin = path_bin
        self.m_strThreshold = k_snapshot_threshold if b_snapshot else k_snapshot_threshold_off
        self.m_bSnapshot = b_snapshot
        self.m_bRebootstrap = b_rebootstrap
        self.m_fpReadyTimeout = fp_ready_timeout
        self.m_fpCatchupTimeout = fp_catchup_timeout
        self.m_pathRoot = k_root / str_case
        self.m_mapProcs: dict[str, subprocess.Popen] = {}
        self.m_vFailures: list[str] = []
        self.m_mapRoot = {str_node: self.m_pathRoot / str_node for str_node in k_nodes}
        v_ports = free_ports(2 * len(k_nodes))
        self.m_mapRpc = dict(zip(k_nodes, v_ports[:len(k_nodes)]))
        self.m_mapHttp = dict(zip(k_nodes, v_ports[len(k_nodes):]))
        self.m_strEndpoints = ",".join(
            f"{str_node}=127.0.0.1:{self.m_mapRpc[str_node]}" for str_node in k_nodes)
        self.m_vFacts: list[str] = []

    # ---- 断言与事实记录 -------------------------------------------------
    def check(self, b_cond: bool, str_what: str) -> bool:
        print(("PASS " if b_cond else "FAIL ") + str_what, flush=True)
        if not b_cond:
            self.m_vFailures.append(str_what)
        return b_cond

    def fact(self, str_what: str) -> None:
        print("  · " + str_what, flush=True)
        self.m_vFacts.append(str_what)

    # ---- 集群生命周期 ---------------------------------------------------
    def bootstrap_node(self, str_node: str) -> None:
        """离线引导：多节点必须用相同显式项目 ID 与令牌，否则各节点项目列表不同。"""
        map_env = dict(os.environ, STORAGE_ROOT=str(self.m_mapRoot[str_node]),
                       SP_BOOTSTRAP_TOKEN=k_token)
        for v_argv in (["bootstrap-project", k_project_name, "--id", k_project_id],
                       ["bootstrap-token", k_project_id, "--write"]):
            res_proc = subprocess.run([str(self.m_pathBin), *v_argv], env=map_env,
                                      capture_output=True, text=True)
            if res_proc.returncode != 0:
                die(f"{str_node} 离线引导失败（{' '.join(v_argv)}）：{res_proc.stderr.strip()}")

    def start_node(self, str_node: str) -> subprocess.Popen:
        map_env = dict(
            os.environ,
            STORAGE_ROOT=str(self.m_mapRoot[str_node]),
            AUTH_LEGACY_TOKEN_MODE="shadow",
            NODE_ID=str_node,
            CLUSTER_ID="sp-rebuild-drill",
            CLUSTER_NODES=",".join(k_nodes),
            CLUSTER_NODE_ENDPOINTS=self.m_strEndpoints,
            NODE_RPC_ADDRESS="127.0.0.1",
            NODE_RPC_PORT=str(self.m_mapRpc[str_node]),
            LISTEN_ADDRESS="127.0.0.1",
            PORT=str(self.m_mapHttp[str_node]),
            LOG_PATH=str(self.m_pathRoot / f"{str_node}.log"),
            SNAPSHOT_THRESHOLD=self.m_strThreshold,
            SNAPSHOT_MIN_INTERVAL_MS=k_snapshot_min_interval_ms,
            EXPIRE_SWEEP_SECONDS="2",
            GC_GRACE_SECONDS="2",
        )
        proc_node = subprocess.Popen(
            [str(self.m_pathBin)], env=map_env,
            stdout=open(self.m_pathRoot / f"{str_node}.out", "w"), stderr=subprocess.STDOUT)
        self.m_mapProcs[str_node] = proc_node
        return proc_node

    def wait_ready(self, str_node: str, fp_timeout: float) -> tuple[bool, float]:
        tp_start = time.monotonic()
        while time.monotonic() - tp_start < fp_timeout:
            n_status, _ = request("GET", f"http://127.0.0.1:{self.m_mapHttp[str_node]}"
                                         "/health/ready", timeout=2)
            if n_status == 200:
                return True, time.monotonic() - tp_start
            time.sleep(0.2)
        return False, time.monotonic() - tp_start

    def refreshed_commit(self, str_node: str) -> float:
        """取"已刷新过"的 commit_index：Raft gauge 由维护循环刷新，最长滞后一个
        EXPIRE_SWEEP_SECONDS，因此等一个维护周期后再读一次并取较大值。"""
        n_first = fetch_metrics(f"http://127.0.0.1:{self.m_mapHttp[str_node]}").get(
            "sp_raft_commit_index", 0)
        time.sleep(2.5)
        n_second = fetch_metrics(f"http://127.0.0.1:{self.m_mapHttp[str_node]}").get(
            "sp_raft_commit_index", 0)
        return max(n_first, n_second)

    def stop_all(self) -> None:
        for proc_node in self.m_mapProcs.values():
            if proc_node.poll() is None:
                proc_node.send_signal(signal.SIGTERM)
        for proc_node in self.m_mapProcs.values():
            try:
                proc_node.wait(timeout=15)
            except subprocess.TimeoutExpired:
                proc_node.kill()
                proc_node.wait(timeout=5)
        self.m_mapProcs = {}

    # ---- 数据写入 -------------------------------------------------------
    def write_object(self, str_node: str, by_data: bytes, str_key: str) -> dict:
        """经指定节点写入一个对象（上传→分片→完成→数据包版本→发布），返回标识集合。"""
        str_base = f"http://127.0.0.1:{self.m_mapHttp[str_node]}"
        map_h = {"Authorization": f"Bearer {k_token}"}
        n_status, js = request("POST", str_base + "/v1/uploads",
                               {"size": len(by_data),
                                "sha256": hashlib.sha256(by_data).hexdigest()},
                               {**map_h, "Idempotency-Key": str_key + "-up"}, timeout=30)
        if n_status != 201:
            return {"error": f"创建上传 {n_status} {js}"}
        str_upload = js.get("upload_id", "")
        n_part = js.get("part_size", 1 << 20)
        for n_off in range(0, len(by_data), n_part):
            by_part = by_data[n_off:n_off + n_part]
            n_status, js = request(
                "PUT", f"{str_base}/v1/uploads/{str_upload}/parts/{n_off // n_part}", None,
                {**map_h, "X-Content-SHA256": hashlib.sha256(by_part).hexdigest()},
                timeout=60, b_binary=True, by_raw=by_part)
            if n_status != 200:
                return {"error": f"上传分片 {n_status} {js}"}
        n_status, js = request("POST", f"{str_base}/v1/uploads/{str_upload}/complete", {},
                               map_h, timeout=60)
        if n_status != 200:
            return {"error": f"完成上传 {n_status} {js}"}
        str_blob = js.get("blob_id", "")

        n_status, js = request("POST", str_base + "/v1/packages", {},
                               {**map_h, "Idempotency-Key": str_key + "-pkg"}, timeout=30)
        if n_status != 201:
            return {"error": f"创建数据包 {n_status} {js}"}
        str_package = js.get("package_id", "")
        n_status, js = request("POST", f"{str_base}/v1/packages/{str_package}/versions",
                               {"expected_parent_version": 0},
                               {**map_h, "Idempotency-Key": str_key + "-v1"}, timeout=30)
        if n_status != 201:
            return {"error": f"创建版本 {n_status} {js}"}
        n_version = int(js.get("version", 0))
        js_manifest = {"metadata": {"device": "rebuild-drill", "task": str_key},
                       "entries": [{"path": "raw/payload.bin", "role": "raw",
                                    "blob_id": str_blob}]}
        n_status, js = request("PUT",
                               f"{str_base}/v1/packages/{str_package}/versions/{n_version}"
                               "/manifest", js_manifest, map_h, timeout=30)
        if n_status != 200:
            return {"error": f"写清单 {n_status} {js}"}
        str_digest = js.get("manifest_digest", "")
        n_status, js = request("POST",
                               f"{str_base}/v1/packages/{str_package}/versions/{n_version}"
                               "/publish", {"manifest_digest": str_digest},
                               {**map_h, "Idempotency-Key": str_key + "-pub"}, timeout=30)
        if n_status != 200:
            return {"error": f"发布 {n_status} {js}"}
        return {"blob_id": str_blob, "package_id": str_package, "version": n_version,
                "manifest_digest": str_digest}

    def read_blob(self, str_node: str, str_blob: str) -> tuple[int, bytes]:
        return request("GET",
                       f"http://127.0.0.1:{self.m_mapHttp[str_node]}/v1/blobs/{str_blob}",
                       None, {"Authorization": f"Bearer {k_token}"}, timeout=30, b_binary=True)

    def chunk_path(self, str_node: str, str_chunk: str) -> Path:
        return (self.m_mapRoot[str_node] / "chunks" / str_chunk[0:2] / str_chunk[2:4] /
                f"{str_chunk}.chunk")

    # ---- 演练主流程 -----------------------------------------------------
    def run(self) -> list[str]:
        print(f"\n=== 场景 {self.m_strCase}"
              f"（SNAPSHOT_THRESHOLD={self.m_strThreshold}"
              f"{'，先重新引导' if self.m_bRebootstrap else ''}）===", flush=True)
        shutil.rmtree(self.m_pathRoot, ignore_errors=True)
        self.m_pathRoot.mkdir(parents=True)
        for str_node in k_nodes:
            self.m_mapRoot[str_node].mkdir(parents=True)
            self.bootstrap_node(str_node)
        try:
            self.run_inner()
        finally:
            self.stop_all()
        return self.m_vFailures

    def run_inner(self) -> None:
        map_h = {"Authorization": f"Bearer {k_token}"}
        for str_node in k_nodes:
            self.start_node(str_node)
        # ---- 阶段 1：三节点就绪 + 唯一 Leader
        b_ready = True
        for str_node in k_nodes:
            b_ok, fp_elapsed = self.wait_ready(str_node, 60)
            b_ready = b_ready and b_ok
            if not b_ok:
                str_log = read_log(self.m_pathRoot / f"{str_node}.log")
                if "engine.multi_node_requires_rpc" in str_log:
                    die("本构建未启用节点 RPC（engine.multi_node_requires_rpc）：三节点演练"
                        "需要启用 gRPC 的构建，请用 build-grpc/storage-server")
                self.fact(f"{str_node} 未在 60s 内就绪，日志尾部："
                          f"{str_log[-400:].strip()}")
        if not self.check(b_ready, "阶段1 三节点全部 /health/ready=200"):
            return
        str_leader = find_leader(self.m_mapHttp, k_nodes, 30.0)
        if not self.check(bool(str_leader), "阶段1 集群选出唯一 Leader"):
            map_gauge = {str_node: {k: v for k, v in fetch_metrics(
                f"http://127.0.0.1:{self.m_mapHttp[str_node]}").items()
                if k.startswith("sp_raft_")} for str_node in k_nodes}
            self.fact(f"未见唯一 Leader；各节点 sp_raft_* 指标={map_gauge}")
            return
        self.fact(f"Leader={str_leader}，其它节点为 Follower")
        map_ready = {str_node: request(
            "GET", f"http://127.0.0.1:{self.m_mapHttp[str_node]}/health/ready",
            timeout=3)[0] for str_node in k_nodes}
        self.fact(f"三节点 /health/ready 状态码：{map_ready}")

        # ---- 阶段 2：写入可验证数据并确认三节点逐字节可读
        by_payload = bytes(range(256)) * 400  # 100 KiB
        js_written = self.write_object(str_leader, by_payload, "drill-base")
        if not self.check("blob_id" in js_written, f"阶段2 经 Leader 写入对象：{js_written}"):
            return
        str_blob = js_written["blob_id"]
        str_chunk = hashlib.sha256(by_payload).hexdigest()
        self.fact(f"对象 blob_id={str_blob} 数据包={js_written['package_id']} "
                  f"版本={js_written['version']} 内容 sha256={str_chunk}")
        v_read = []
        for str_node in k_nodes:
            n_status, by_out = self.read_blob(str_node, str_blob)
            v_read.append(f"{str_node}={n_status}/{len(by_out)}B/"
                          f"{'一致' if by_out == by_payload else '不一致'}")
        b_all_read = all(
            self.read_blob(str_node, str_blob) == (200, by_payload) for str_node in k_nodes)
        self.check(b_all_read, f"阶段2 三节点读回对象逐字节一致（{'，'.join(v_read)}）")

        # ---- 阶段 3：跨过快照阈值（或确认无快照）
        n_commit_before = fetch_metrics(f"http://127.0.0.1:{self.m_mapHttp[str_leader]}"
                                        ).get("sp_raft_commit_index", 0)
        n_extra = 0
        n_fill_limit = 240 if self.m_bSnapshot else k_fill_log_only
        while n_extra < n_fill_limit:
            n_status, _ = request("POST", f"http://127.0.0.1:{self.m_mapHttp[str_leader]}"
                                          "/v1/packages", {},
                                  {**map_h, "Idempotency-Key": f"drill-fill-{n_extra}"},
                                  timeout=30)
            if n_status != 201:
                break
            n_extra += 1
            if n_extra % 10 == 0:
                n_commit = fetch_metrics(
                    f"http://127.0.0.1:{self.m_mapHttp[str_leader]}"
                ).get("sp_raft_commit_index", 0)
                if self.m_bSnapshot and n_commit >= k_entries_target:
                    break
        # 触发各节点维护循环里的 maybeSnapshot（/metrics 每次抓取都会驱动一次）。
        tp_deadline = time.monotonic() + (30 if self.m_bSnapshot else 6)
        while time.monotonic() < tp_deadline:
            for str_node in k_nodes:
                fetch_metrics(f"http://127.0.0.1:{self.m_mapHttp[str_node]}")
            if not self.m_bSnapshot:
                break
            if all("engine.raft_snapshot" in read_log(self.m_pathRoot / f"{n}.log")
                   for n in k_nodes):
                break
            time.sleep(0.5)
        map_snap_events = {str_node: read_log(self.m_pathRoot / f"{str_node}.log").count(
            "engine.raft_snapshot") for str_node in k_nodes}
        n_commit_after = fetch_metrics(f"http://127.0.0.1:{self.m_mapHttp[str_leader]}"
                                       ).get("sp_raft_commit_index", 0)
        self.fact(f"填充 {n_extra} 个数据包：commit_index {n_commit_before:.0f}"
                  f"→{n_commit_after:.0f}；各节点 engine.raft_snapshot 次数="
                  f"{map_snap_events}")
        if self.m_bSnapshot:
            self.check(all(n > 0 for n in map_snap_events.values()),
                       "阶段3 三节点均已导出快照（Leader 具备向空目录节点发 InstallSnapshot 的条件）")
        else:
            self.check(all(n == 0 for n in map_snap_events.values()),
                       "阶段3 三节点均未导出快照（日志完整，重建节点只能从 index 1 重放）")

        # ---- 阶段 4：停掉一个 Follower 并清空其数据目录
        # 重建前的 Leader commit_index 基线：用于核对"重新引导"确实经 Raft 追加了条目。
        n_commit_pre = self.refreshed_commit(str_leader)
        self.fact(f"重建前 Leader commit_index={n_commit_pre:.0f}")
        str_victim = next(n for n in k_nodes if n != str_leader)
        proc_victim = self.m_mapProcs.pop(str_victim)
        proc_victim.send_signal(signal.SIGTERM)
        proc_victim.wait(timeout=20)
        v_before = sorted(p.name for p in self.m_mapRoot[str_victim].iterdir())
        shutil.rmtree(self.m_mapRoot[str_victim])
        self.m_mapRoot[str_victim].mkdir(parents=True)
        v_after = sorted(p.name for p in self.m_mapRoot[str_victim].iterdir())
        self.fact(f"重建节点={str_victim}（Follower）；清空前目录内容={v_before}；"
                  f"清空后={v_after}")
        self.check(v_after == [], "阶段4 被重建节点数据目录已清空（空目录启动）")

        # ---- 阶段 5：按需重新引导（文档步骤），再以相同 node_id 启动
        if self.m_bRebootstrap:
            self.bootstrap_node(str_victim)
            self.fact(f"阶段5 已用相同显式 project_id={k_project_id} 与相同令牌重新引导"
                      "（命令进入本节点 admin_queue，待启动后经 Raft 提交）")
        tp_restart = time.monotonic()
        self.start_node(str_victim)
        b_victim_ready, fp_ready = self.wait_ready(str_victim, self.m_fpReadyTimeout)
        self.check(b_victim_ready,
                   f"阶段5 重建节点 {str_victim} 在 --ready-timeout={self.m_fpReadyTimeout:.0f}s "
                   f"内就绪（实测 {fp_ready:.2f}s 首次 200）")
        if not b_victim_ready:
            self.fact(f"{str_victim} 日志尾部：{read_log(self.m_pathRoot / f'{str_victim}.log')[-600:]}")
            return
        self.fact(f"恢复耗时：启动→/health/ready 200 = {fp_ready:.2f}s（含队列排空与追平窗口）")
        # ready() 内置队列门控：本节点 admin_queue 非空时不得就绪。队列排空后指标需等
        # 一个维护周期刷新，这里读到 0 为止（超时不硬失败，只作为事实记录）。
        n_pending = None
        tp_pending = time.monotonic() + 6
        while time.monotonic() < tp_pending:
            map_metric = fetch_metrics(f"http://127.0.0.1:{self.m_mapHttp[str_victim]}")
            if "sp_admin_queue_pending" in map_metric:
                n_pending = map_metric["sp_admin_queue_pending"]
                if n_pending == 0:
                    break
            time.sleep(0.5)
        self.fact("重建节点 sp_admin_queue_pending=" +
                  ("指标未发布（本节点队列为空时消费器不置位）" if n_pending is None
                   else f"{n_pending:.0f}"))
        if self.m_bRebootstrap:
            self.check(n_pending == 0,
                       "阶段5 重新引导入队的命令已经 Raft 提交完毕（队列排空；"
                       "/health/ready 的队列门控保证队列非空时不会就绪）")

        # ---- 阶段 6：追平（applied == Leader commit）
        str_leader_new = find_leader(self.m_mapHttp, k_nodes, 10.0)
        self.check(str_leader_new == str_leader,
                   f"阶段6 Leader 未变（重建前 {str_leader}，重建后 {str_leader_new or '无'}）")
        n_leader_commit = fetch_metrics(f"http://127.0.0.1:{self.m_mapHttp[str_leader]}"
                                        ).get("sp_raft_commit_index", 0)
        b_caught = False
        fp_catch = 0.0
        while time.monotonic() - tp_restart < self.m_fpCatchupTimeout:
            map_victim = fetch_metrics(f"http://127.0.0.1:{self.m_mapHttp[str_victim]}")
            n_leader_commit = fetch_metrics(f"http://127.0.0.1:{self.m_mapHttp[str_leader]}"
                                            ).get("sp_raft_commit_index", 0)
            if map_victim.get("sp_raft_applied_index", 0) >= n_leader_commit >= 1:
                b_caught = True
                fp_catch = time.monotonic() - tp_restart
                break
            time.sleep(0.5)
        self.fact(f"重建节点 applied_index="
                  f"{fetch_metrics(f'http://127.0.0.1:{self.m_mapHttp[str_victim]}').get('sp_raft_applied_index', 0):.0f}"
                  f"，Leader commit_index={n_leader_commit:.0f}，追平耗时={fp_catch:.2f}s")
        self.check(b_caught, "阶段6 重建节点 applied_index 追平 Leader 的 commit_index")
        n_commit_post = self.refreshed_commit(str_leader)
        self.fact(f"重建后 Leader commit_index={n_commit_post:.0f}（重建前 {n_commit_pre:.0f}）")
        if self.m_bRebootstrap:
            self.check(n_commit_post >= n_commit_pre + 2,
                       "阶段6 重新引导的两条命令（建项目 + 签令牌）确实经 Raft 追加并提交"
                       f"（commit_index {n_commit_pre:.0f}→{n_commit_post:.0f}）")

        # ---- 阶段 7：本地状态一致性（HTTP + 停服后 bootstrap-list-projects）
        n_status, by_out = self.read_blob(str_victim, str_blob)
        self.check(n_status == 200 and by_out == by_payload,
                   f"阶段7 经重建节点用项目令牌读取对象逐字节一致（{n_status}，"
                   f"{len(by_out)} 字节）——证明本地令牌/项目记录与对象元数据均已恢复")
        v_stranger = [n for n in k_nodes if n != str_victim]
        b_others_ready = all(
            request("GET", f"http://127.0.0.1:{self.m_mapHttp[n]}/health/ready", timeout=3)[0]
            == 200 for n in v_stranger)
        self.check(b_others_ready, f"阶段7 其它节点全程就绪：{v_stranger}")

        # 重建后仍可写入，且三节点可读（集群整体未受影响）。
        by_new = bytes(range(200)) * 300  # 60 KiB
        js_new = self.write_object(v_stranger[0], by_new, "drill-post")
        b_new_ok = "blob_id" in js_new
        if b_new_ok:
            b_new_read = all(self.read_blob(n, js_new["blob_id"]) == (200, by_new)
                             for n in k_nodes)
            self.check(b_new_read, "阶段7 重建后新写入的对象三节点逐字节可读（含重建节点）")
        else:
            self.check(False, f"阶段7 重建后经健康节点写入失败：{js_new}")

        # ---- 阶段 8：块数据经修复巡检回到重建节点本地
        path_chunk = self.chunk_path(str_victim, str_chunk)
        b_local_chunk = path_chunk.is_file()
        tp_deadline = time.monotonic() + 60
        while not b_local_chunk and time.monotonic() < tp_deadline:
            for n in k_nodes:
                fetch_metrics(f"http://127.0.0.1:{self.m_mapHttp[n]}")
            b_local_chunk = path_chunk.is_file()
            time.sleep(1)
        self.fact(f"重建节点本地块文件 {path_chunk.relative_to(self.m_pathRoot)} "
                  f"存在={b_local_chunk}；"
                  f"sp_chunks_repaired_total="
                  f"{fetch_metrics(f'http://127.0.0.1:{self.m_mapHttp[str_victim]}').get('sp_chunks_repaired_total', 0):.0f}")
        self.check(b_local_chunk, "阶段8 重建节点经修复巡检重新持有块副本（本地块文件出现）")

        # ---- 阶段 9：追平路径证据（日志事件）
        # engine.raft_snapshot_installed_remote 由**Leader**在收到对端安装成功的应答时打印，
        # 因此这条证据只看 Leader 的日志；重建节点自己的日志只用于确认没有恢复失败事件。
        str_log_victim = read_log(self.m_pathRoot / f"{str_victim}.log")
        str_log_leader = read_log(self.m_pathRoot / f"{str_leader}.log")
        map_marker = {
            "Leader 侧 InstallSnapshot 安装成功（engine.raft_snapshot_installed_remote）":
                str_log_leader.count("engine.raft_snapshot_installed_remote"),
            "Leader 侧快照导出（engine.raft_snapshot）":
                str_log_leader.count("engine.raft_snapshot"),
            "重建节点侧快照恢复失败类事件":
                (str_log_victim.count("engine.raft_snapshot_restore_failed") +
                 str_log_victim.count("engine.raft_snapshot_install_corrupt") +
                 str_log_victim.count("engine.raft_snapshot_invalid") +
                 str_log_victim.count("engine.raft_snapshot_file_invalid")),
            "重建节点侧 apply 停止（engine.raft_apply_failed）":
                str_log_victim.count("engine.raft_apply_failed"),
            "重建节点侧 append 落盘失败（engine.raft_append_persist_failed）":
                str_log_victim.count("engine.raft_append_persist_failed"),
        }
        self.fact(f"日志事件计数：{map_marker}")
        self.check(map_marker["重建节点侧快照恢复失败类事件"] == 0 and
                   map_marker["重建节点侧 apply 停止（engine.raft_apply_failed）"] == 0 and
                   map_marker["重建节点侧 append 落盘失败（engine.raft_append_persist_failed）"] == 0,
                   "阶段9 重建节点无快照恢复失败/apply 停止/append 落盘失败事件")
        n_install = map_marker[
            "Leader 侧 InstallSnapshot 安装成功（engine.raft_snapshot_installed_remote）"]
        if self.m_bSnapshot:
            self.check(n_install > 0,
                       f"阶段9 Leader 侧确有 InstallSnapshot 安装成功事件（{n_install} 次）")
        else:
            self.check(n_install == 0,
                       "阶段9 Leader 侧无 InstallSnapshot 事件（Leader 未压缩日志，"
                       "空目录节点靠从 index 1 的日志复制追平）")

        # ---- 阶段 10：停服后的本地状态核对（inspect-state + bootstrap-list-projects）
        self.stop_all()
        map_inspect = {}
        for str_node in k_nodes:
            res_proc = subprocess.run(
                [str(self.m_pathBin), "inspect-state"],
                env=dict(os.environ, STORAGE_ROOT=str(self.m_mapRoot[str_node])),
                capture_output=True, text=True)
            js_raft = {}
            for str_line in res_proc.stdout.splitlines():
                if str_line.startswith("raft_log: "):
                    try:
                        js_raft = json.loads(str_line[len("raft_log: "):])
                    except Exception:
                        js_raft = {}
            map_inspect[str_node] = {str_key: js_raft.get(str_key) for str_key in
                                     ("snapshot_index", "last_index", "last_applied",
                                      "install_pending")}
        self.fact(f"inspect-state raft_log（停服后各节点本地状态）：{map_inspect}")
        n_victim_snap = map_inspect[str_victim].get("snapshot_index")
        # 注意：snapshot_index>0 既可能是"安装了 Leader 的快照"，也可能是"追平后自行导出
        # 快照"，因此路径判定以阶段9 的 Leader 侧事件为准，这里只作旁证。
        if self.m_bSnapshot:
            self.check(isinstance(n_victim_snap, int) and n_victim_snap > 0,
                       f"阶段10 旁证：重建节点本地 snapshot_index={n_victim_snap} > 0"
                       "（是否来自安装以阶段9 的 Leader 侧事件为准；空目录节点也可能在"
                       "追平后自行导出）")
        else:
            self.check(n_victim_snap == 0,
                       f"阶段10 旁证：重建节点本地 snapshot_index={n_victim_snap}"
                       "（阈值已顶到上限，既未安装也未导出过快照，状态全部来自日志复制）")
        map_projects = {}
        for str_node in k_nodes:
            res_proc = subprocess.run(
                [str(self.m_pathBin), "bootstrap-list-projects", "--json"],
                env=dict(os.environ, STORAGE_ROOT=str(self.m_mapRoot[str_node])),
                capture_output=True, text=True)
            v_ids = []
            if res_proc.returncode == 0:
                try:
                    js = json.loads(res_proc.stdout or "{}")
                    v_ids = sorted(item.get("project_id", "")
                                   for item in js.get("projects", []))
                except Exception:
                    v_ids = ["<解析失败>"]
            else:
                v_ids = [f"<退出码 {res_proc.returncode}>"]
            map_projects[str_node] = v_ids
        self.fact(f"bootstrap-list-projects（各节点本地已应用状态）：{map_projects}")
        v_expect = [k_project_id]
        self.check(all(v == v_expect for v in map_projects.values()),
                   f"阶段10 各节点本地项目集合一致且等于 {v_expect}")

        print(f"--- 场景 {self.m_strCase} 结束："
              f"{'全部 PASS' if not self.m_vFailures else 'FAILURES=' + str(self.m_vFailures)}",
              flush=True)


def kill_leftover_servers() -> list[str]:
    """清点并结束本脚本启动的 storage-server（按数据根路径精确匹配，绝不动别人的进程）。"""
    v_killed = []
    str_marker = str(k_root).encode()
    for path_entry in Path("/proc").iterdir():
        if not path_entry.name.isdigit():
            continue
        try:
            by_cmdline = (path_entry / "cmdline").read_bytes()
            if b"storage-server" not in by_cmdline:
                continue
            by_environ = (path_entry / "environ").read_bytes()
        except OSError:
            continue
        if str_marker not in by_environ:
            continue
        n_pid = int(path_entry.name)
        try:
            os.kill(n_pid, signal.SIGTERM)
            v_killed.append(f"{n_pid}")
        except OSError:
            continue
    return v_killed


def main() -> int:
    parser = argparse.ArgumentParser(description="空目录重建节点演练（节点本地数据不可用后以空目录重建）")
    parser.add_argument("--case", default="all",
                        choices=["all", "snapshot", "log-only", "rebootstrap"])
    parser.add_argument("--ready-timeout", type=float, default=90.0)
    parser.add_argument("--catchup-timeout", type=float, default=90.0)
    parser.add_argument("--keep", action="store_true",
                        help="保留临时目录（等价于 SP_DRILL_KEEP=1）")
    args = parser.parse_args()

    path_bin = resolve_server_bin()
    print(f"storage-server: {path_bin}")
    print(f"演练临时根: {k_root}")

    v_cases = {
        "snapshot":     ("snapshot", True, False),
        "log-only":     ("log-only", False, False),
        "rebootstrap":  ("rebootstrap", False, True),
    }
    v_selected = list(v_cases) if args.case == "all" else [args.case]

    v_failures: list[str] = []
    map_case_failures = {}
    try:
        for str_case in v_selected:
            str_tag, b_snapshot, b_rebootstrap = v_cases[str_case]
            drill = DrillCase(str_tag, path_bin, b_snapshot, b_rebootstrap,
                              args.ready_timeout, args.catchup_timeout)
            v_case_failures = drill.run()
            # 场景名与目录名可能相同（snapshot/log-only/rebootstrap 三选一），
            # rebootstrap 与 log-only 共用「无快照」前提，但各自独立目录。
            map_case_failures[str_tag] = v_case_failures
            v_failures += [f"[{str_tag}] {s}" for s in v_case_failures]
    finally:
        v_killed = kill_leftover_servers()
        if v_killed:
            print(f"清理遗留 storage-server 进程：{v_killed}")
        if not (args.keep or os.environ.get("SP_DRILL_KEEP")):
            shutil.rmtree(k_root, ignore_errors=True)
            print(f"已删除临时目录 {k_root}")
        else:
            print(f"保留临时目录 {k_root}（SP_DRILL_KEEP={os.environ.get('SP_DRILL_KEEP', '')}）")

    print("\n=== 汇总 ===")
    for str_tag, v_case_failures in map_case_failures.items():
        print(f"{str_tag}: {'ALL PASS' if not v_case_failures else 'FAIL ' + str(v_case_failures)}")
    if v_failures:
        print(f"\nFAILURES: {v_failures}")
        return 1
    print("\nALL PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
