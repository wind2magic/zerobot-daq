#!/usr/bin/env python3
"""跨机故障演练（network namespace + tc netem）：延迟 / 丢包 / 分区 → RTO / RPO / 读一致。

为什么用 network namespace：`tc netem` 按接口/队列施加，直接在 `lo` 上做会同时打到客户端与
三节点全部流量（既有压测脚本因此只能退化成应用层 sleep，见 scripts/bench_write_path.py 的
注释）。这里把每个节点放进独立 netns，用 veth + bridge 连成一个 /24：netem 只加在**某个节点的
veth**（或它在宿主侧的 peer）上，受影响的只有该节点的节点间流量，客户端仍可访问其余节点。
三个 netns 在同一台宿主机上模拟三台机器——这是**单机回环仿真**，不等价于真实跨机网络
（交换机、跨机时钟、真实链路抖动不在覆盖范围内），与既有 failover/rebuild 演练的
"single-host" 口径一致。

前置条件（缺一即 SKIP，exit 2；**没有任何情况下会假装跑过**）：

  - euid 0（`ip netns` / `tc qdisc` 需要 CAP_NET_ADMIN；本仓库开发机默认非 root）；
  - `ip`、`tc` 在 PATH；
  - 内核/容器允许创建 netns + veth（由 --self-check 实测，不只看命令是否存在）；
  - 启用节点 RPC 的 storage-server（如 build-grpc/storage-server）。

场景（`--only` 选择，默认三个都跑）：

  delay      给 node-2 的 veth 加 --delay-ms（默认 100ms）延迟。判据：注入期间写入仍能在
             --write-timeout-s 内提交（记录 rto_write_s），且三个节点读回逐字节一致。
  loss       给 node-2 的 veth 加 --loss-percent（默认 30%）丢包。判据：写入仍能提交；
             恢复后每个已应答对象在三个节点都能读回（RPO ≤ --rpo-threshold，默认 0）。
  partition  把当前 Leader（演练先等 node-1 当选，确定性优先）与其余节点**双向**隔离：
             节点 veth 出口 100% 丢包 + 宿主侧 peer 出口 100% 丢包（只影响该节点，
             node-2↔node-3 保持连通，因此仍能凑出 2/3 多数派）。判据：
             RTO_election / RTO_write ≤ --rto-threshold-s（默认 900s，见
             docs/distributed-operations.md §4.1）；恢复网络并等追平后 RPO ≤ 阈值。

判据汇总：0 全部场景通过；1 有场景失败（RTO/RPO/一致性/命令失败/产物不完整）；
2 SKIP（前置不足，含非 root 时的 --dry-run/--self-check）。
`--dry-run` 打印完整的 ip/tc 命令与场景计划，但**同样要求前置成立**：非 root 时 exit 2，
不把"只打印计划"当成通过。`--self-check` 只做前置实测（临时 netns 里加一条 netem 再删掉），
不启动集群；通过 exit 0，缺权限/能力 exit 2。

用法：

    python3 scripts/cluster_netem_drill.py --dry-run          # 非 root：清晰 SKIP + exit 2
    sudo SP_TEST_SERVER_BIN=$PWD/build-grpc/storage-server \\
        python3 scripts/cluster_netem_drill.py --only delay,partition --out /tmp/netem.json
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import secrets
import shutil
import subprocess
import sys
import ssl
import tempfile
import time
import urllib.error
import urllib.request
from dataclasses import dataclass
from datetime import datetime, timezone
from pathlib import Path

from nightly_drills import repo_root, resolve_server_bin, run_command

k_exit_pass = 0
k_exit_fail = 1
k_exit_skip = 2

K_NODES = ("node-1", "node-2", "node-3")
K_SCENARIOS = ("delay", "loss", "partition")
K_DEFAULT_SUBNET = "10.203.7"
K_HOST_ADDRESS = 1
K_SMALL_BYTES = 64 * 1024


class DrillError(RuntimeError):
    """可预期的演练失败（命令失败、未就绪、写入未恢复等）→ FAIL，不是 traceback。"""


# ---------------------------------------------------------------------------
# 前置探测
# ---------------------------------------------------------------------------

def probe_privileges() -> dict:
    """检查 root / ip / tc；缺一即 SKIP（不尝试、不降级、不静默跳过）。"""
    b_root = hasattr(os, "geteuid") and os.geteuid() == 0
    str_tc = shutil.which("tc") or ""
    str_ip = shutil.which("ip") or ""
    v_missing: list[str] = []
    if not b_root:
        v_missing.append("需要 root（euid 0 / CAP_NET_ADMIN）才能创建 netns 与 tc qdisc；"
                         "本机非 root，无法真实注入")
    if not str_tc:
        v_missing.append("PATH 中找不到 tc（iproute2）")
    if not str_ip:
        v_missing.append("PATH 中找不到 ip（iproute2）")
    return {"root": b_root, "tc": str_tc, "ip": str_ip, "missing": v_missing,
            "ok": not v_missing}


def _name(prefix: str, str_tag: str, n_index: int = 0) -> str:
    """Linux 接口名上限 15 字符：spn + v/p/b + tag + 序号。"""
    str_name = f"{prefix}{str_tag}{n_index}" if n_index else f"{prefix}{str_tag}"
    return str_name[:15]


def probe_netem_capability(str_tag: str) -> tuple[bool, str]:
    """在一个临时 netns 里真的加一条 netem 再删掉：不碰宿主既有接口。

    只检查命令是否存在不够：容器里常见 `tc` 在但 `RTNETLINK answers: Operation not
    permitted`。这一步会实际执行，失败就把 stderr 当 SKIP 原因返回。
    """
    str_ns = _name("spn", str_tag, 1)
    str_veth = _name("spnv", str_tag, 1)
    str_peer = _name("spnp", str_tag, 1)
    v_steps = [
        ["ip", "netns", "add", str_ns],
        ["ip", "link", "add", str_veth, "type", "veth", "peer", "name", str_peer],
        ["ip", "link", "set", str_veth, "netns", str_ns],
        ["ip", "netns", "exec", str_ns, "ip", "link", "set", str_veth, "up"],
        ["ip", "netns", "exec", str_ns, "tc", "qdisc", "add", "dev", str_veth,
         "root", "netem", "delay", "1ms"],
    ]
    str_error = ""
    try:
        for v_argv in v_steps:
            result = run_command(v_argv, 30.0, repo_root(), dict(os.environ))
            if result.b_timed_out or result.n_code != 0:
                str_error = (f"{' '.join(v_argv)} 失败"
                             f"（{'超时' if result.b_timed_out else result.n_code}）："
                             f"{(result.str_stderr or result.str_stdout)[-400:]}")
                break
    finally:
        for v_argv in (["ip", "netns", "del", str_ns],
                       ["ip", "link", "del", str_peer]):
            try:
                run_command(v_argv, 30.0, repo_root(), dict(os.environ))
            except OSError:
                pass
    return (False, str_error) if str_error else (True, "")


# ---------------------------------------------------------------------------
# HTTP / 集群
# ---------------------------------------------------------------------------

def http_call(str_method: str, str_url: str, by_body: bytes | None = None,
              map_headers: dict | None = None, n_timeout: float = 30.0,
              context=None) -> tuple[int, bytes]:
    req = urllib.request.Request(str_url, data=by_body, method=str_method,
                                 headers=dict(map_headers or {}))
    opener = urllib.request.build_opener(urllib.request.ProxyHandler({}),
                                        urllib.request.HTTPSHandler(context=context))
    try:
        with opener.open(req, timeout=n_timeout) as res:
            return int(res.status), res.read()
    except urllib.error.HTTPError as exc:
        return int(exc.code), exc.read()


def upload_object(str_base: str, str_token: str, by_data: bytes, context=None) -> dict:
    """create → put parts → complete；失败抛 DrillError（重试策略由场景决定）。"""
    str_sha = hashlib.sha256(by_data).hexdigest()
    str_idempotency = secrets.token_hex(16)
    map_auth = {"Authorization": f"Bearer {str_token}"}
    try:
        n_code, by_body = http_call(
            "POST", str_base + "/v1/uploads",
            json.dumps({"size": len(by_data), "sha256": str_sha}).encode(),
            {**map_auth, "Content-Type": "application/json",
             "Idempotency-Key": f"netem-create-{str_idempotency}"}, context=context)
    except OSError as error:
        raise DrillError(f"创建上传连接失败：{error}") from error
    if n_code != 201:
        raise DrillError(f"创建上传失败：status={n_code} "
                         f"{by_body[:300].decode(errors='replace')}")
    try:
        js_create = json.loads(by_body)
        str_upload = str(js_create["upload_id"])
        n_part = int(js_create.get("part_size") or len(by_data) or 1)
    except (json.JSONDecodeError, KeyError, TypeError, ValueError) as error:
        raise DrillError(f"创建上传响应不可解析：{error}") from error
    n_offset = 0
    n_number = 0
    while n_offset < len(by_data):
        by_part = by_data[n_offset:n_offset + n_part]
        try:
            n_code, by_reply = http_call(
                "PUT", f"{str_base}/v1/uploads/{str_upload}/parts/{n_number}", by_part,
                {**map_auth, "X-Content-SHA256": hashlib.sha256(by_part).hexdigest()},
                context=context)
        except OSError as error:
            raise DrillError(f"分片 {n_number} 连接失败：{error}") from error
        if n_code != 200:
            raise DrillError(f"分片 {n_number} 失败：status={n_code}")
        n_offset += n_part
        n_number += 1
    try:
        n_code, by_body = http_call(
            "POST", f"{str_base}/v1/uploads/{str_upload}/complete", b"{}",
            {**map_auth, "Content-Type": "application/json",
             "Idempotency-Key": f"netem-complete-{str_idempotency}"}, context=context)
    except OSError as error:
        raise DrillError(f"complete 连接失败：{error}") from error
    if n_code != 200:
        raise DrillError(f"complete 失败：status={n_code} "
                         f"{by_body[:300].decode(errors='replace')}")
    try:
        return {"blob_id": str(json.loads(by_body)["blob_id"]), "data": by_data}
    except (json.JSONDecodeError, KeyError, TypeError) as error:
        raise DrillError(f"complete 响应不可解析：{error}") from error


@dataclass
class NodeSpec:
    str_name: str
    str_ns: str
    str_veth: str
    str_peer: str
    str_ip: str
    n_http: int
    n_rpc: int


@dataclass
class NodeHandle:
    node: NodeSpec
    proc: object
    str_log: str


def make_nodes(str_tag: str, str_subnet: str) -> list[NodeSpec]:
    v_nodes: list[NodeSpec] = []
    for n_index, str_name in enumerate(K_NODES, start=1):
        v_nodes.append(NodeSpec(
            str_name, _name("spn", str_tag, n_index), _name("spnv", str_tag, n_index),
            _name("spnp", str_tag, n_index), f"{str_subnet}.{10 + n_index}",
            8100 + n_index, 9100 + n_index))
    return v_nodes


class NetemCluster:
    """三 netns + veth + bridge 的集群；命令全部走 argv（不经 shell），便于审计与单测。"""

    def __init__(self, path_bin: Path, path_work: Path, v_nodes: list[NodeSpec],
                 str_token: str, str_subnet: str = K_DEFAULT_SUBNET,
                 str_tag: str | None = None, args: argparse.Namespace | None = None) -> None:
        self.path_bin = path_bin
        self.path_work = path_work
        self.v_nodes = v_nodes
        self.str_token = str_token
        self.str_metrics_token = secrets.token_hex(32)
        self.str_subnet = str_subnet
        self.str_tag = str_tag or str(os.getpid())
        self.str_bridge = _name("spnb", self.str_tag)
        self.str_host_ip = f"{str_subnet}.{K_HOST_ADDRESS}"
        self.map_handle: dict[str, NodeHandle] = {}
        self.v_acked: list[dict] = []
        self.args = args
        self.node_tls = None
        self.http_context = None

    # --- 命名/命令（纯函数，单测直接断言 argv） ---------------------------

    def node(self, str_name: str) -> NodeSpec:
        return next(node for node in self.v_nodes if node.str_name == str_name)

    def setup_commands(self) -> list[list[str]]:
        v_argv: list[list[str]] = [
            ["ip", "link", "add", self.str_bridge, "type", "bridge"],
            ["ip", "link", "set", self.str_bridge, "up"],
            ["ip", "addr", "add", f"{self.str_host_ip}/24", "dev", self.str_bridge],
        ]
        for node in self.v_nodes:
            v_argv += [
                ["ip", "netns", "add", node.str_ns],
                ["ip", "link", "add", node.str_veth, "type", "veth",
                 "peer", "name", node.str_peer],
                ["ip", "link", "set", node.str_peer, "master", self.str_bridge],
                ["ip", "link", "set", node.str_peer, "up"],
                ["ip", "link", "set", node.str_veth, "netns", node.str_ns],
                ["ip", "netns", "exec", node.str_ns, "ip", "link", "set", "lo", "up"],
                ["ip", "netns", "exec", node.str_ns, "ip", "addr", "add",
                 f"{node.str_ip}/24", "dev", node.str_veth],
                ["ip", "netns", "exec", node.str_ns, "ip", "link", "set",
                 node.str_veth, "up"],
            ]
        return v_argv

    def teardown_commands(self) -> list[list[str]]:
        v_argv: list[list[str]] = []
        for node in self.v_nodes:
            v_argv += [["ip", "netns", "del", node.str_ns],
                       ["ip", "link", "del", node.str_peer]]
        v_argv.append(["ip", "link", "del", self.str_bridge])
        return v_argv

    def netem_commands(self, str_scenario: str, args: argparse.Namespace) -> list[list[str]]:
        """返回该场景要执行的 tc 命令（apply）。heal 用同样的 dev 逐个 qdisc del。"""
        if str_scenario == "delay":
            node = self.node("node-2")
            return [["ip", "netns", "exec", node.str_ns, "tc", "qdisc", "add",
                     "dev", node.str_veth, "root", "netem",
                     "delay", f"{args.delay_ms}ms"]]
        if str_scenario == "loss":
            node = self.node("node-2")
            return [["ip", "netns", "exec", node.str_ns, "tc", "qdisc", "add",
                     "dev", node.str_veth, "root", "netem",
                     "loss", f"{args.loss_percent}%"]]
        if str_scenario == "partition":
            # 被隔离的是 Leader（演练先等 node-1 当选，确定性优先）：
            #   节点内 veth 出口 100% 丢包（node-1 → bridge）
            #   宿主侧 peer 出口 100% 丢包（bridge → node-1）
            # 只动 node-1 的两个方向，node-2↔node-3 保持连通 → 仍能凑出 2/3 多数派。
            node = self.node("node-1")
            return [
                ["ip", "netns", "exec", node.str_ns, "tc", "qdisc", "add",
                 "dev", node.str_veth, "root", "netem", "loss", "100%"],
                ["tc", "qdisc", "add", "dev", node.str_peer, "root",
                 "netem", "loss", "100%"],
            ]
        raise DrillError(f"未知场景：{str_scenario}")

    def heal_commands(self, str_scenario: str, args: argparse.Namespace) -> list[list[str]]:
        """把 apply 的 tc 命令改写成同设备的 `tc qdisc del ... root`（幂等，容忍不存在）。"""
        v_argv: list[list[str]] = []
        for v_apply in self.netem_commands(str_scenario, args):
            str_dev = v_apply[v_apply.index("dev") + 1]
            if "netns" in v_apply:
                str_ns = v_apply[v_apply.index("exec") + 1]
                v_argv.append(["ip", "netns", "exec", str_ns, "tc", "qdisc", "del",
                               "dev", str_dev, "root"])
            else:
                v_argv.append(["tc", "qdisc", "del", "dev", str_dev, "root"])
        return v_argv

    # --- 注入/恢复（命令都经 run_commands，失败即 DrillError） ------------

    def apply_netem(self, str_scenario: str) -> list[dict]:
        return self.run_commands(self.netem_commands(str_scenario, self.args), "apply")

    def heal_netem(self, str_scenario: str) -> list[dict]:
        # 恢复尽力而为：qdisc 可能已被删除或不曾生效，失败不掩盖原始失败原因。
        return self.run_commands(self.heal_commands(str_scenario, self.args), "heal",
                                 b_ignore_failure=True)

    def run_commands(self, v_argv: list[list[str]], str_phase: str,
                     b_ignore_failure: bool = False) -> list[dict]:
        v_records: list[dict] = []
        for v_command in v_argv:
            result = run_command(v_command, 60.0, repo_root(), dict(os.environ))
            js_record = {"phase": str_phase, "argv": v_command,
                         "returncode": result.n_code,
                         "timed_out": bool(result.b_timed_out),
                         "stderr": (result.str_stderr or "")[-400:]}
            v_records.append(js_record)
            if not b_ignore_failure and (result.b_timed_out or result.n_code != 0):
                raise DrillError(
                    f"{str_phase} 命令失败（{'超时' if result.b_timed_out else result.n_code}）："
                    f"{' '.join(v_command)}；{js_record['stderr']}")
        return v_records

    # --- 生命周期 ---------------------------------------------------------

    def endpoints(self) -> str:
        return ",".join(f"{node.str_name}={node.str_ip}:{node.n_rpc}"
                        for node in self.v_nodes)

    def node_env(self, node: NodeSpec) -> dict:
        map_env = dict(os.environ)
        map_env.update({
            "STORAGE_ROOT": str(self.path_work / node.str_name),
            "CLUSTER_ID": "sp-netem-it",
            "CLUSTER_NODES": ",".join(K_NODES),
            "CLUSTER_NODE_ENDPOINTS": self.endpoints(),
            "NODE_ID": node.str_name,
            "NODE_RPC_ADDRESS": node.str_ip,
            "NODE_RPC_PORT": str(node.n_rpc),
            "LISTEN_ADDRESS": node.str_ip,
            "PORT": str(node.n_http),
            "LOG_PATH": str(self.path_work / f"{node.str_name}.log"),
            "AUTH_LEGACY_TOKEN_MODE": "shadow",
            "EXPIRE_SWEEP_SECONDS": "2",
            "METRICS_REFRESH_SECONDS": "1",
            "METRICS_TOKEN": self.str_metrics_token,
            "GC_GRACE_SECONDS": "2",
        })
        if self.node_tls is not None:
            map_env.update(self.node_tls.environment(node.str_name))
            map_env.update(TLS_CERT=map_env["NODE_CERT"], TLS_KEY=map_env["NODE_KEY"])
        return map_env

    def bootstrap(self) -> None:
        for node in self.v_nodes:
            map_env = dict(os.environ, STORAGE_ROOT=str(self.path_work / node.str_name),
                           SP_BOOTSTRAP_TOKEN=self.str_token)
            for v_argv in (["bootstrap-project", "netem-drill", "--id", self.project_id()],
                           ["bootstrap-token", self.project_id(), "--write"]):
                result = run_command([str(self.path_bin), *v_argv], 120.0,
                                     repo_root(), map_env)
                if result.b_timed_out or result.n_code != 0:
                    raise DrillError(f"引导 {node.str_name} 失败："
                                     f"{' '.join(v_argv)}；{(result.str_stderr or '')[-400:]}")

    @staticmethod
    def project_id() -> str:
        return "e" * 32

    def launch(self, node: NodeSpec) -> NodeHandle:
        path_log = self.path_work / f"{node.str_name}.out"
        path_log.parent.mkdir(parents=True, exist_ok=True)
        h_log = open(path_log, "w", encoding="utf-8")
        proc = subprocess.Popen(
            ["ip", "netns", "exec", node.str_ns, str(self.path_bin)],
            env=self.node_env(node), stdout=h_log, stderr=subprocess.STDOUT)
        return NodeHandle(node, proc, str(path_log))

    def url(self, node: NodeSpec) -> str:
        str_scheme = "https" if self.node_tls is not None else "http"
        return f"{str_scheme}://{node.str_ip}:{node.n_http}"

    def prepare(self) -> None:
        if shutil.which("openssl") is None:
            raise DrillError("节点 RPC mTLS 需要 openssl")
        # Reuse the rolling drill's isolated CA; pure command/dry-run paths stay inert.
        sys.path.insert(0, str(repo_root() / "python" / "tests"))
        from cluster_rolling_upgrade_drill import NodeTLS
        self.node_tls = NodeTLS(
            self.path_work / "node-tls", [node.str_name for node in self.v_nodes],
            {node.str_name: node.str_ip for node in self.v_nodes})
        self.http_context = ssl.create_default_context(cafile=str(self.node_tls.ca / "ca.crt"))
        self.run_commands(self.setup_commands(), "setup")
        self.bootstrap()
        for node in self.v_nodes:
            self.map_handle[node.str_name] = self.launch(node)

    def wait_ready(self, n_timeout: float) -> None:
        tp_deadline = time.monotonic() + n_timeout
        v_pending = {node.str_name for node in self.v_nodes}
        while time.monotonic() < tp_deadline and v_pending:
            for node in self.v_nodes:
                if node.str_name not in v_pending:
                    continue
                handle = self.map_handle[node.str_name]
                if handle.proc.poll() is not None:
                    raise DrillError(f"{node.str_name} 提前退出（code={handle.proc.poll()}），"
                                     f"日志 {handle.str_log}")
                try:
                    n_code, _ = http_call("GET", self.url(node) + "/health/ready",
                                          n_timeout=2.0, context=self.http_context)
                    if n_code == 200:
                        v_pending.discard(node.str_name)
                except OSError:
                    pass
            if v_pending:
                time.sleep(0.2)
        if v_pending:
            raise DrillError(f"{n_timeout:.0f}s 内未就绪：{sorted(v_pending)}")
        # readiness 可先于秒级 Prometheus 角色刷新；开始故障前必须能观测到 Leader。
        while time.monotonic() < tp_deadline:
            try:
                self.leader()
                return
            except DrillError as error:
                if str(error) != "没有观测到 Leader":
                    raise
            time.sleep(0.2)
        raise DrillError(f"{n_timeout:.0f}s 内未观测到 Leader")

    def leader(self) -> str:
        for node in self.v_nodes:
            try:
                n_code, by_body = http_call("GET", self.url(node) + "/metrics",
                    map_headers={"Authorization": f"Bearer {self.str_metrics_token}"},
                    n_timeout=5.0, context=self.http_context)
            except OSError:
                continue
            if n_code != 200:
                raise DrillError(f"{node.str_name} metrics 读取失败：status={n_code}")
            for str_line in by_body.decode(errors="replace").splitlines():
                if str_line.startswith("sp_raft_is_leader "):
                    if float(str_line.split()[1]) == 1.0:
                        return node.str_name
        raise DrillError("没有观测到 Leader")

    def wait_until_leader(self, str_name: str | tuple[str, ...], n_timeout: float) -> None:
        v_expected = (str_name,) if isinstance(str_name, str) else str_name
        tp_deadline = time.monotonic() + n_timeout
        while time.monotonic() < tp_deadline:
            try:
                if self.leader() in v_expected:
                    return
            except DrillError:
                pass
            time.sleep(0.2)
        raise DrillError(f"{n_timeout:.0f}s 内 {str_name} 未当选 Leader")

    def write(self, str_key: str, n_size: int = K_SMALL_BYTES) -> dict:
        by_data = hashlib.sha256(str_key.encode()).digest() * (n_size // 32)
        js_result = upload_object(self.url(self.node(self.leader())), self.str_token, by_data,
                                  context=self.http_context)
        self.v_acked.append(js_result)
        return js_result

    def read(self, str_node: str, str_blob_id: str) -> bytes | None:
        try:
            n_code, by_body = http_call(
                "GET", f"{self.url(self.node(str_node))}/v1/blobs/{str_blob_id}",
                map_headers={"Authorization": f"Bearer {self.str_token}"}, context=self.http_context)
        except OSError:
            return None
        return by_body if n_code == 200 else None

    def wait_catchup(self, v_blob_ids: list[str], n_timeout: float) -> list[dict]:
        """等所有已应答对象在三个节点都读回；返回仍未追平的 (node, blob)。"""
        tp_deadline = time.monotonic() + n_timeout
        v_missing: list[dict] = []
        while True:
            v_missing = []
            for str_blob in v_blob_ids:
                js_target = next(js_item for js_item in self.v_acked
                                 if js_item["blob_id"] == str_blob)
                for node in self.v_nodes:
                    by_body = self.read(node.str_name, str_blob)
                    if by_body is None or by_body != js_target["data"]:
                        v_missing.append({"node": node.str_name, "blob": str_blob,
                                          "readable": by_body is not None})
            if not v_missing or time.monotonic() > tp_deadline:
                return v_missing
            time.sleep(0.5)

    def cleanup(self) -> None:
        for handle in self.map_handle.values():
            try:
                if handle.proc.poll() is None:
                    handle.proc.terminate()
                    try:
                        handle.proc.wait(timeout=10)
                    except Exception:  # noqa: BLE001 - 收尾尽力而为
                        handle.proc.kill()
            except OSError:
                pass
        self.map_handle.clear()
        # 先删 netns（连带其中 veth），再删宿主侧 peer 与 bridge；全部容忍"已不存在"。
        for v_command in self.teardown_commands():
            try:
                run_command(v_command, 60.0, repo_root(), dict(os.environ))
            except OSError:
                pass


# ---------------------------------------------------------------------------
# 场景
# ---------------------------------------------------------------------------

def _add_check(js_scenario: dict, str_name: str, b_ok: bool, str_detail: str) -> None:
    js_scenario["checks"].append({"name": str_name, "ok": bool(b_ok),
                                  "detail": str_detail})


def _write_with_deadline(cluster, str_key: str, d_timeout: float) -> tuple[bool, float, str]:
    tp_start = time.monotonic()
    str_last = ""
    while True:
        try:
            cluster.write(str_key)
            return True, time.monotonic() - tp_start, ""
        except DrillError as error:
            str_last = str(error)
        if time.monotonic() - tp_start >= d_timeout:
            return False, time.monotonic() - tp_start, str_last
        time.sleep(0.2)


def run_scenario(str_name: str, args: argparse.Namespace, cluster) -> dict:
    tp_start = time.monotonic()
    js_scenario: dict = {"name": str_name, "status": "not_run", "checks": [],
                         "commands": [], "acked": 0, "rpo": 0,
                         "rto_election_s": None, "rto_write_s": None,
                         "elapsed_seconds": 0.0}
    try:
        if str_name == "partition":
            # 确定性优先：先等 node-1 当选，再隔离它。
            cluster.wait_until_leader("node-1", args.leader_timeout_s)
            js_baseline = cluster.write("netem-partition-baseline")
            js_scenario["commands"] = cluster.apply_netem(str_name)
            tp_partition = time.monotonic()
            cluster.wait_until_leader(("node-2", "node-3"), args.rto_threshold_s)
            d_election = time.monotonic() - tp_partition
            b_ok, d_write, str_error = _write_with_deadline(
                cluster, "netem-partition-write", args.rto_threshold_s)
            js_scenario["rto_election_s"] = round(d_election, 3)
            js_scenario["rto_write_s"] = round(d_write, 3)
            _add_check(js_scenario, "rto_election",
                       d_election <= args.rto_threshold_s,
                       f"分区到新 Leader 可观测 {d_election:.3f}s，阈值 "
                       f"{args.rto_threshold_s:.0f}s")
            _add_check(js_scenario, "rto_write", b_ok and d_write <= args.rto_threshold_s,
                       (f"经新 Leader 写入恢复 {d_write:.3f}s，阈值 "
                        f"{args.rto_threshold_s:.0f}s")
                       if b_ok else f"分区期间写入未恢复：{str_error[-300:]}")
            v_blobs = [js_baseline["blob_id"]] + [
                js_item["blob_id"] for js_item in cluster.v_acked
                if js_item["blob_id"] != js_baseline["blob_id"]]
            cluster.heal_netem(str_name)
            cluster.wait_ready(args.ready_timeout_s)
            v_missing = cluster.wait_catchup(v_blobs, args.catchup_timeout_s)
        elif str_name in ("delay", "loss"):
            js_baseline = cluster.write(f"netem-{str_name}-baseline")
            js_scenario["commands"] = cluster.apply_netem(str_name)
            v_blobs = [js_baseline["blob_id"]]
            b_all = True
            d_max_write = 0.0
            for n_index in range(args.probe_writes):
                b_ok, d_write, str_error = _write_with_deadline(
                    cluster, f"netem-{str_name}-{n_index}", args.write_timeout_s)
                d_max_write = max(d_max_write, d_write)
                if not b_ok:
                    b_all = False
                    _add_check(js_scenario, f"write_{n_index}", False,
                               f"{str_name} 注入下写入未在 {args.write_timeout_s:.0f}s 内提交："
                               f"{str_error[-300:]}")
                    break
                v_blobs.append(cluster.v_acked[-1]["blob_id"])
            js_scenario["rto_write_s"] = round(d_max_write, 3)
            if b_all:
                _add_check(js_scenario, "writes_under_fault", True,
                           f"{args.probe_writes} 次写入均提交，最慢 "
                           f"{d_max_write:.3f}s ≤ {args.write_timeout_s:.0f}s")
            cluster.heal_netem(str_name)
            cluster.wait_ready(args.ready_timeout_s)
            v_missing = cluster.wait_catchup(v_blobs, args.catchup_timeout_s)
        else:
            raise DrillError(f"未知场景：{str_name}")
        js_scenario["rpo"] = len(v_missing)
        js_scenario["acked"] = len(cluster.v_acked)
        _add_check(js_scenario, "rpo", len(v_missing) <= args.rpo_threshold,
                   f"已应答 {len(cluster.v_acked)} 个对象，追平后仍缺失 {len(v_missing)} 个"
                   f"（阈值 {args.rpo_threshold}）：{v_missing[:3]}")
        js_scenario["status"] = ("passed" if all(js_check["ok"]
                                                for js_check in js_scenario["checks"])
                                 else "failed")
        return js_scenario
    except DrillError as error:
        js_scenario["status"] = "failed"
        _add_check(js_scenario, "drill", False, f"{type(error).__name__}: {error}")
        return js_scenario
    finally:
        try:
            cluster.heal_netem(str_name)
        except DrillError:
            pass
        js_scenario["elapsed_seconds"] = round(time.monotonic() - tp_start, 3)


# ---------------------------------------------------------------------------
# 汇总 / 入口
# ---------------------------------------------------------------------------

def validate_summary(js_summary: dict) -> list[str]:
    """产物校验：场景记录不完整时按失败计，不能凭"没有 check"冒充通过。"""
    v_issues: list[str] = []
    v_scenarios = js_summary.get("scenarios")
    if not isinstance(v_scenarios, list) or not v_scenarios:
        return ["汇总里没有任何场景记录"]
    for js_scenario in v_scenarios:
        str_name = js_scenario.get("name", "?")
        if js_scenario.get("status") not in {"passed", "failed"}:
            v_issues.append(f"{str_name}: status 非法（{js_scenario.get('status')!r}）")
        v_checks = js_scenario.get("checks")
        if not isinstance(v_checks, list) or not v_checks:
            v_issues.append(f"{str_name}: 没有任何 check（产物不完整）")
        if js_scenario.get("status") == "passed" and not all(
                js_check.get("ok") for js_check in v_checks or []):
            v_issues.append(f"{str_name}: 标 passed 但存在失败 check")
    return v_issues


def _new_summary(args: argparse.Namespace, map_priv: dict) -> dict:
    return {
        "tool": "cluster_netem_drill",
        "schema": 1,
        "started_at": datetime.now(timezone.utc).isoformat(timespec="seconds"),
        "finished_at": "",
        "dry_run": bool(args.dry_run),
        "scope": "single-host network-namespace emulation（三节点同机，非真实跨机网络）",
        "prerequisites": {"root": map_priv["root"], "tc": map_priv["tc"],
                          "ip": map_priv["ip"],
                          "server_bin": "",
                          "missing": list(map_priv["missing"])},
        "rto_threshold_s": float(args.rto_threshold_s),
        "rpo_threshold": int(args.rpo_threshold),
        "write_timeout_s": float(args.write_timeout_s),
        "only": [],
        "scenarios": [],
        "commands": {},
        "skip_reason": "",
        "outcome": "not_run",
    }


def write_summary(js_summary: dict, args: argparse.Namespace) -> None:
    js_summary["finished_at"] = datetime.now(timezone.utc).isoformat(timespec="seconds")
    if args.out:
        path_out = Path(args.out)
        if path_out.parent and not path_out.parent.exists():
            path_out.parent.mkdir(parents=True, exist_ok=True)
        path_out.write_text(json.dumps(js_summary, ensure_ascii=False, indent=2) + "\n",
                            encoding="utf-8")
        print(f"汇总写入 {path_out}")
    else:
        print(json.dumps(js_summary, ensure_ascii=False, indent=2))


def select_scenarios(args: argparse.Namespace, parser: argparse.ArgumentParser) -> list[str]:
    if not args.only:
        return list(K_SCENARIOS)
    v_selected: list[str] = []
    for str_item in args.only:
        for str_name in str_item.split(","):
            str_name = str_name.strip()
            if not str_name:
                continue
            if str_name == "all":
                for str_known in K_SCENARIOS:
                    if str_known not in v_selected:
                        v_selected.append(str_known)
                continue
            if str_name not in K_SCENARIOS:
                parser.error(f"未知场景：{str_name}（可用：{','.join(K_SCENARIOS)} 或 all）")
            if str_name not in v_selected:
                v_selected.append(str_name)
    return v_selected


def print_plan(args: argparse.Namespace, cluster: NetemCluster, v_scenarios: list[str]) -> None:
    print(f"cluster_netem_drill dry-run：{len(v_scenarios)} 个场景，"
          f"单机 netns 仿真（{args.subnet}.0/24，bridge={cluster.str_bridge}）")
    for node in cluster.v_nodes:
        print(f"  {node.str_name}: ns={node.str_ns} veth={node.str_veth} "
              f"ip={node.str_ip} http={node.n_http} rpc={node.n_rpc}")
    print("  网络搭建命令：")
    for v_argv in cluster.setup_commands():
        print(f"    {' '.join(v_argv)}")
    for str_name in v_scenarios:
        print(f"  场景 {str_name}：")
        for v_argv in cluster.netem_commands(str_name, args):
            print(f"    apply: {' '.join(v_argv)}")
        for v_argv in cluster.heal_commands(str_name, args):
            print(f"    heal : {' '.join(v_argv)}")
    print("dry-run：以上命令均未执行；需要 root，前置不足时 exit 2。")


def parse_args(v_argv: list[str] | None = None) -> tuple[argparse.Namespace, argparse.ArgumentParser]:
    parser = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--only", action="append", default=[], metavar="NAME[,NAME]",
                        help=f"只跑指定场景（可重复/逗号分隔；可用：{','.join(K_SCENARIOS)}）")
    parser.add_argument("--out", default="", help="JSON 汇总路径（缺省打印到 stdout）")
    parser.add_argument("--root", default="", help="工作根（缺省 mkdtemp）")
    parser.add_argument("--keep", action="store_true", help="保留工作根（数据目录与日志）")
    parser.add_argument("--server-bin", default="",
                        help="storage-server 路径（缺省 SP_TEST_SERVER_BIN → build-grpc → build）")
    parser.add_argument("--dry-run", action="store_true",
                        help="只打印 ip/tc 命令与计划；前置不足同样 exit 2")
    parser.add_argument("--self-check", action="store_true",
                        help="只实测前置（临时 netns 加一条 netem），不启动集群")
    parser.add_argument("--subnet", default=K_DEFAULT_SUBNET,
                        help=f"节点网段前三段（默认 {K_DEFAULT_SUBNET}，需未被占用）")
    parser.add_argument("--delay-ms", type=int, default=100,
                        help="delay 场景的 netem 延迟（毫秒，默认 100）")
    parser.add_argument("--loss-percent", type=int, default=30,
                        help="loss 场景的丢包率（%% ，默认 30）")
    parser.add_argument("--probe-writes", type=int, default=3,
                        help="delay/loss 场景的写入次数（默认 3）")
    parser.add_argument("--rto-threshold-s", type=float, default=900.0,
                        help="partition 场景的 RTO 上限（秒，默认 900 = 15 分钟）")
    parser.add_argument("--rpo-threshold", type=int, default=0,
                        help="追平后仍缺失的已应答对象上限（默认 0）")
    parser.add_argument("--write-timeout-s", type=float, default=30.0,
                        help="delay/loss 注入下一次写入必须提交的最长时间（秒，默认 30）")
    parser.add_argument("--ready-timeout-s", type=float, default=60.0,
                        help="三节点就绪超时（秒，默认 60）")
    parser.add_argument("--leader-timeout-s", type=float, default=60.0,
                        help="等待 node-1 当选 Leader 的超时（秒，默认 60）")
    parser.add_argument("--catchup-timeout-s", type=float, default=90.0,
                        help="恢复后等待三节点追平的超时（秒，默认 90）")
    args = parser.parse_args(v_argv)
    if args.rto_threshold_s <= 0 or args.write_timeout_s <= 0:
        parser.error("--rto-threshold-s/--write-timeout-s 必须为正")
    if not 0 <= args.rpo_threshold:
        parser.error("--rpo-threshold 不得为负")
    if not 0 < args.delay_ms <= 5000:
        parser.error("--delay-ms 需在 1..5000")
    if not 0 < args.loss_percent <= 100:
        parser.error("--loss-percent 需在 1..100")
    if args.probe_writes < 1:
        parser.error("--probe-writes 必须 ≥ 1")
    if not all(0 <= int(part) <= 255 for part in args.subnet.split(".")) \
            or args.subnet.count(".") != 2:
        parser.error(f"--subnet 需形如 10.203.7：{args.subnet}")
    return args, parser


def main(v_argv: list[str] | None = None) -> int:
    args, parser = parse_args(v_argv)
    v_scenarios = select_scenarios(args, parser)
    tp_start = time.monotonic()
    map_priv = probe_privileges()
    if args.server_bin:
        path_bin = Path(args.server_bin)
        str_bin_reason = "" if path_bin.is_file() and os.access(path_bin, os.X_OK) else (
            f"--server-bin 不可用：{path_bin}")
        path_bin = path_bin if not str_bin_reason else None
    else:
        path_bin, str_bin_reason = resolve_server_bin()
    js_summary = _new_summary(args, map_priv)
    js_summary["only"] = v_scenarios
    js_summary["prerequisites"]["server_bin"] = str(path_bin) if path_bin else ""
    if path_bin is None:
        js_summary["prerequisites"]["missing"].append(f"storage-server：{str_bin_reason}")
    str_tag = str(os.getpid())
    v_nodes = make_nodes(str_tag, args.subnet)
    cluster = NetemCluster(path_bin or Path("storage-server"), Path("."), v_nodes,
                           "f" * 64, args.subnet, str_tag, args)

    if args.dry_run:
        for str_name in v_scenarios:
            js_summary["commands"][str_name] = {
                "apply": cluster.netem_commands(str_name, args),
                "heal": cluster.heal_commands(str_name, args),
            }
        js_summary["commands"]["setup"] = cluster.setup_commands()
        v_missing = list(js_summary["prerequisites"]["missing"])
        if v_missing:
            print("SKIP dry-run：前置条件不满足，不能把「只打印计划」当成通过：",
                  file=sys.stderr)
            for str_item in v_missing:
                print(f"  - {str_item}", file=sys.stderr)
            js_summary["outcome"] = "skipped"
            js_summary["skip_reason"] = "；".join(v_missing)
            js_summary["elapsed_seconds"] = round(time.monotonic() - tp_start, 3)
            write_summary(js_summary, args)
            return k_exit_skip
        print_plan(args, cluster, v_scenarios)
        js_summary["outcome"] = "planned"
        js_summary["elapsed_seconds"] = round(time.monotonic() - tp_start, 3)
        write_summary(js_summary, args)
        return k_exit_pass

    if args.self_check:
        js_summary["outcome"] = "self_check"
        if not map_priv["ok"]:
            print("SKIP self-check：前置条件不满足：", file=sys.stderr)
            for str_item in map_priv["missing"]:
                print(f"  - {str_item}", file=sys.stderr)
            js_summary["outcome"] = "skipped"
            js_summary["skip_reason"] = "；".join(map_priv["missing"])
            js_summary["elapsed_seconds"] = round(time.monotonic() - tp_start, 3)
            write_summary(js_summary, args)
            return k_exit_skip
        b_ok, str_error = probe_netem_capability(str_tag)
        if not b_ok:
            print(f"SKIP self-check：netns/netem 实测失败：{str_error}", file=sys.stderr)
            js_summary["outcome"] = "skipped"
            js_summary["skip_reason"] = f"netns/netem 不可用：{str_error}"
            js_summary["elapsed_seconds"] = round(time.monotonic() - tp_start, 3)
            write_summary(js_summary, args)
            return k_exit_skip
        if path_bin is None:
            print(f"SKIP self-check：缺 storage-server：{str_bin_reason}", file=sys.stderr)
            js_summary["outcome"] = "skipped"
            js_summary["skip_reason"] = f"缺 storage-server：{str_bin_reason}"
            js_summary["elapsed_seconds"] = round(time.monotonic() - tp_start, 3)
            write_summary(js_summary, args)
            return k_exit_skip
        print(f"self-check：root/ip/tc 就绪，netns+netem 实测通过，"
              f"server_bin={path_bin}，场景={v_scenarios}")
        js_summary["elapsed_seconds"] = round(time.monotonic() - tp_start, 3)
        write_summary(js_summary, args)
        return k_exit_pass

    v_missing = list(js_summary["prerequisites"]["missing"])
    if v_missing:
        print("SKIP：前置条件不满足，未执行任何演练：", file=sys.stderr)
        for str_item in v_missing:
            print(f"  - {str_item}", file=sys.stderr)
        js_summary["outcome"] = "skipped"
        js_summary["skip_reason"] = "；".join(v_missing)
        js_summary["elapsed_seconds"] = round(time.monotonic() - tp_start, 3)
        write_summary(js_summary, args)
        return k_exit_skip

    b_created_work = False
    if args.root:
        path_work = Path(args.root)
        path_work.mkdir(parents=True, exist_ok=True)
    else:
        path_work = Path(tempfile.mkdtemp(prefix="sp-netem-"))
        b_created_work = True
    cluster.path_work = path_work
    for node in cluster.v_nodes:
        (path_work / node.str_name).mkdir(parents=True, exist_ok=True)
    try:
        cluster.prepare()
        node_tls = getattr(cluster, "node_tls", None)
        if node_tls is not None:
            js_summary["tls"] = {**node_tls.evidence(),
                                 "http_verification": "trusted CA and namespace IP SAN"}
        cluster.wait_ready(args.ready_timeout_s)
        for str_name in v_scenarios:
            js_scenario = run_scenario(str_name, args, cluster)
            js_summary["scenarios"].append(js_scenario)
            str_tag_line = "PASS" if js_scenario["status"] == "passed" else "FAIL"
            print(f"[{str_tag_line}] {str_name}: "
                  f"RTO_election={js_scenario.get('rto_election_s')} "
                  f"RTO_write={js_scenario.get('rto_write_s')} "
                  f"RPO={js_scenario.get('rpo')} "
                  f"acked={js_scenario.get('acked')}", flush=True)
            for js_check in js_scenario["checks"]:
                print(f"        {'ok' if js_check['ok'] else 'FAIL'} "
                      f"{js_check['name']}: {js_check['detail']}", flush=True)
        v_issues = validate_summary(js_summary)
        if v_issues:
            print("FAIL 产物校验：", file=sys.stderr)
            for str_issue in v_issues:
                print(f"  - {str_issue}", file=sys.stderr)
            js_summary["outcome"] = "failed"
            js_summary["validation_issues"] = v_issues
        else:
            js_summary["outcome"] = ("passed" if all(
                js_item["status"] == "passed" for js_item in js_summary["scenarios"])
                else "failed")
        js_summary["elapsed_seconds"] = round(time.monotonic() - tp_start, 3)
        print(f"结论：{js_summary['outcome']}（工作根 {path_work}）")
        write_summary(js_summary, args)
        return k_exit_pass if js_summary["outcome"] == "passed" else k_exit_fail
    except (DrillError, OSError) as error:
        print(f"FAIL {error}", file=sys.stderr)
        js_summary["outcome"] = "failed"
        js_summary["skip_reason"] = str(error)
        js_summary["elapsed_seconds"] = round(time.monotonic() - tp_start, 3)
        write_summary(js_summary, args)
        return k_exit_fail
    finally:
        cluster.cleanup()
        if b_created_work and not args.keep:
            shutil.rmtree(path_work, ignore_errors=True)
        elif args.keep or args.root:
            print(f"保留工作根 {path_work}")


if __name__ == "__main__":
    raise SystemExit(main())
