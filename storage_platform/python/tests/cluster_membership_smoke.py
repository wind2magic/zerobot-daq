"""三节点成员变更集群级验收：A8 / A9 / A15。

依据：docs/superpowers/specs/2026-10-17-raft-membership-change-design.md §5 验收矩阵
与 §6 W4/W5。三个用例各自起一套**独立**的三节点现场（动态端口 + 独立根目录），
退出时回收全部子进程。

- **A8（移除 Leader 自身）**：当前 Leader 经 Raft 提交"把自己移出投票集"的配置条目，
  退出 Leader 角色后必须：客户端写入 503 `node_not_member`、liveness 仍 200、
  readiness 非 200、自身 term 不再上涨；其余两节点在 C_new 多数派下选出新 Leader 并
  继续服务（写入一次、读取一次，逐字节核对正文）。
- **A9（被移除节点重连）**：被移除的节点在变更期间处于停机状态（因此它的 conf 仍含
  自己），重连后按自己的陈旧视图竞选。现集群必须在**身份层**拒绝它的
  RequestVote / AppendEntries / Propose，**不采纳它携带的 term**：集群 current_term
  保持不变，而它自己的 term 持续自增；集群仍可正常写入。取证为两侧 term 采样 +
  节点侧 `sp_raft_non_member_rpc_rejected_total` + 节点日志里的脱敏拒绝事件。
- **A15（配置变更不改 Placement）**：成员变更前后，对 QueryPlacement（ControlService，
  真实回环 gRPC 往返）询问**全部 4096 个 PG**，把"PG 号 + 副本列表"规范化后逐字节
  比对——证明本设计只改投票集、不改 Placement / 副本集（设计 §4.12）。

## 为什么每套现场都要"停机入队 + 重启"

成员变更的唯一运维入口是离线 `admin_queue`（`bootstrap-cluster-membership` /
`sp-admin cluster set`）：它直接写本节点 RocksDB，**必须停机执行**；节点启动后由
**Leader** 经 Raft 提交（设计 §4.4 C3：配置条目只由 Leader 发起，非 Leader 一律
`not_leader`）。因此本文件的用例都按同一口径构造现场：

1. 让集群正常跑起来并服务一次写入（证明"当前 Leader"确实是服务中的 Leader）；
2. 停机 → 在目标节点入队配置变更 → 重启；
3. 重启后由目标节点（选举超时按成员名次排序，node-1 恒先超时）重新当选并提交
   **对自身的移除**（A8），或移除一个 follower（A9/A15——三个节点都必须在线的理由
   见下面 D2）。

## 判别性（每个用例都能被"改坏一处"重新打红）

- A8：去掉 `RaftNode::becomeCandidate()` 里"自身不在投票集则不得竞选"的门 →
  被移除旧 Leader 继续竞选，其 term 从 3 涨到 13，本用例的"不再竞选 / term 稳定"
  断言失败（实测；D1 的契约断言此时仍单独打红）。
- A9：把 `RaftNode::isVoterLocked()` 改成恒 `true`（等价于放宽身份门）→ 被移除
  节点的 RequestVote 被采纳、集群 term 被抬高，本用例的"集群 term 不变"断言失败。
- A15：把 `DistributedEngine::onQueryPlacement()` 改成按 `m_raft->voters()` 过滤 →
  变更后每个 PG 少一个副本，摘要不同，本用例失败。

（以上三处只用于本地判别性实验，做完立即 `git checkout` 还原，不进入提交。）

## 已知基线缺陷（用例保持严格断言，不在用例里放宽判据）

**D1（A8，契约级）**：被移除节点的**写请求**返回 503，但业务码是可重试的
`service_unavailable`（正文"元数据未跟上 Leader，请重试"），而不是
docs/api.md「被移除节点（503 `node_not_member`）」约定的**终态**码。原因：每个业务
请求先经过认证（`ApiService::authenticate` → Bearer 按用户会话解析 →
`DistributedEngine::webSession`/`authenticate`），而这条路径第一步就是
`ensureFreshRead()`；被移除节点既不是 Leader、也没有已知 Leader，于是认证阶段直接
503，**永远到不了** `commit()` 里的 `node_not_member` 门。SDK 把
`service_unavailable` 归为可重试、把 `node_not_member` 归为终态
（`python/sp_client/errors.py`），因此客户端会对一个终态反复退避重试。
本文件按契约断言（A8 打红），不修改 src/。

**D2（成员变更运维路径）**：移除**已经下线**的 voter 无法提交。提交侧门控
（`DistributedEngine::changeMembership`）要求"当前 voters 中除自己以外**全体**已上报
`cv>=4`"，而被移除的那个不可达节点仍在该集合里，于是队列无限重试。对照实验：同一
现场下一条 cv=3 的普通管理命令（按**多数派**门控）数秒内提交并清空队列，而成员变更在 90s
内 `fail_streak` 从 1 涨到 14、`sp_admin_queue_pending` 恒为 1。这也是 A9/A15
构造现场时必须让三个节点都在线的原因（否则变更本身就提交不了）。整改属 src/ 排期，本文件
只用注释记录结论。

## 运行

    # 直接作为脚本（需要启用节点 RPC 的构建：configure 必须打印 `节点 RPC: 启用`）
    SP_TEST_SERVER_BIN=$PWD/build-grpc/storage-server \
      python3 python/tests/cluster_membership_smoke.py [--only a8|a9|a15]

    # 或经 pytest（同样需要 SP_TEST_SERVER_BIN；缺失时按 sp_server 的口径跳过）
    SP_TEST_SERVER_BIN=$PWD/build-grpc/storage-server \
      python3 -m pytest python/tests/test_cluster_membership_smoke.py -q

gRPC 客户端只依赖标准库：节点间 RPC 是明文 h2c，本文件实现最小可用的一元调用
（HTTP/2 帧 + gRPC 长度前缀 + 手写 protobuf）。**不引入 grpcio**。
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

import pytest  # 三节点 gate 的 skip 出口

import sp_server  # 同目录（脚本所在目录即 sys.path[0]）

k_nodes = ["node-1", "node-2", "node-3"]
k_project = "a" * 32
k_token = "b" * 64
k_cluster_id = "sp-membership-it"
# 被移除节点的观察窗口：必须覆盖多个选举超时（300~600ms）与若干心跳周期。
k_n_observe_seconds = 4.0


# ---------------------------------------------------------------------------
# 环境与二进制
# ---------------------------------------------------------------------------


def _library_path() -> str:
    """子进程的 LD_LIBRARY_PATH：本仓库的 gRPC/RocksDB 依赖装在 $HOME/opt 下。

    目录可经 SP_GRPC_LIB_DIR / SP_ROCKSDB_LIB_DIR 覆盖，也可能压根不存在
    （静态链接或系统安装）。只追加**实际存在**的目录，绝不覆盖调用方已有的值。
    """
    v_dirs = [os.environ.get("SP_GRPC_LIB_DIR",
                             str(Path.home() / "opt" / "sp-grpc" / "lib")),
              os.environ.get("SP_ROCKSDB_LIB_DIR",
                             str(Path.home() / "opt" / "rocksdb-8.9" / "lib"))]
    v_existing = [d for d in os.environ.get("LD_LIBRARY_PATH", "").split(":") if d]
    for str_dir in reversed(v_dirs):
        if Path(str_dir).is_dir() and str_dir not in v_existing:
            v_existing.insert(0, str_dir)
    return ":".join(v_existing)


def _child_env(map_extra=None) -> dict:
    """所有子进程（引导命令 + 服务端）共用的环境。"""
    env = dict(os.environ)
    str_lib = _library_path()
    if str_lib:
        env["LD_LIBRARY_PATH"] = str_lib
    env.update(map_extra or {})
    return env


def node_rpc_or_skip() -> None:
    """三节点现场依赖节点 RPC：二进制未链接 gRPC 时跳过，而不是等就绪超时报错。

    须在 sp_server.server_bin_or_skip() 之后调用。ldd 判定是保守的：无法执行
    ldd（静态链接等环境）时不拦截，按具备 RPC 处理。"""
    path_bin = sp_server.server_bin()
    try:
        res = subprocess.run(["ldd", str(path_bin)], capture_output=True, text=True, timeout=30)
    except (OSError, subprocess.SubprocessError):
        return
    if res.returncode == 0 and "libgrpc" not in res.stdout:
        # allow_module_level：本门在测试模块导入期调用；普通 skip 在收集期是 ERROR。
        pytest.skip(f"{path_bin.name} 未启用节点 RPC（未链接 libgrpc），三节点用例跳过",
                    allow_module_level=True)


def free_port() -> int:
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        return int(sock.getsockname()[1])


# ---------------------------------------------------------------------------
# HTTP 小工具（与 cluster_smoke.py 同形，但不依赖 requests）
# ---------------------------------------------------------------------------


def http_request(str_method: str, str_url: str, js_body=None, map_headers=None,
                 timeout: float = 30, b_binary: bool = False, by_raw=None):
    by_data = by_raw if by_raw is not None else (
        json.dumps(js_body).encode() if js_body is not None else None)
    map_h = dict(map_headers or {})
    if by_data is not None and by_raw is None:
        map_h["Content-Type"] = "application/json"
    req = urllib.request.Request(str_url, data=by_data, method=str_method, headers=map_h)
    # 启动竞态：被连接的节点可能刚被拉起、还没开始监听。连接级失败在短截止内重试，
    # 超时后原样抛出——否则高负载下用例会随机拿到 ConnectionRefused 而不是真实结论。
    tp_deadline = time.monotonic() + 10.0
    while True:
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
        except (urllib.error.URLError, ConnectionError):
            if time.monotonic() >= tp_deadline:
                raise
            time.sleep(0.1)


# ---------------------------------------------------------------------------
# 最小 gRPC over h2c 客户端（标准库实现）
# ---------------------------------------------------------------------------


def _varint(n_value: int) -> bytes:
    out = bytearray()
    while True:
        n_byte = n_value & 0x7F
        n_value >>= 7
        if n_value:
            out.append(n_byte | 0x80)
        else:
            out.append(n_byte)
            return bytes(out)


def _tag(n_field: int, n_wire: int) -> bytes:
    return _varint((n_field << 3) | n_wire)


def _pb_varint(n_field: int, n_value: int) -> bytes:
    return _tag(n_field, 0) + _varint(n_value)


def _pb_bytes(n_field: int, by_value: bytes) -> bytes:
    return _tag(n_field, 2) + _varint(len(by_value)) + by_value


def _pb_read_varint(by_buf: bytes, n_index: int):
    n_shift = 0
    n_result = 0
    while True:
        n_byte = by_buf[n_index]
        n_index += 1
        n_result |= (n_byte & 0x7F) << n_shift
        if not n_byte & 0x80:
            return n_result, n_index
        n_shift += 7


def pb_parse(by_buf: bytes) -> list:
    """解析 protobuf 消息为 [(field, wire, value), ...]（够用即可，不做完整实现）。"""
    v_out = []
    n_index = 0
    n_len = len(by_buf)
    while n_index < n_len:
        n_key, n_index = _pb_read_varint(by_buf, n_index)
        n_field = n_key >> 3
        n_wire = n_key & 0x7
        if n_wire == 0:
            n_value, n_index = _pb_read_varint(by_buf, n_index)
            v_out.append((n_field, 0, n_value))
        elif n_wire == 2:
            n_size, n_index = _pb_read_varint(by_buf, n_index)
            v_out.append((n_field, 2, by_buf[n_index:n_index + n_size]))
            n_index += n_size
        elif n_wire == 1:
            v_out.append((n_field, 1, by_buf[n_index:n_index + 8]))
            n_index += 8
        elif n_wire == 5:
            v_out.append((n_field, 5, by_buf[n_index:n_index + 4]))
            n_index += 4
        else:
            raise ValueError(f"未知 protobuf wire type {n_wire}")
    return v_out


def _h2_str(by_value: bytes) -> bytes:
    """HPACK 字面量字符串：不做 Huffman（服务端 nghttp2 必须支持，RFC 7541 §5.2）。"""
    if len(by_value) >= 127:
        raise ValueError("HPACK 字面量过长")
    return bytes([len(by_value)]) + by_value


class GrpcH2C:
    """明文 HTTP/2 上的一元 gRPC 调用。

    只实现本文件用到的形状：一条连接、顺序调用、请求/响应都很小。响应正文是
    gRPC 长度前缀 + protobuf；服务端拒绝时是 Trailers-Only（只有 HEADERS +
    END_STREAM、没有 DATA），此时返回 None——"没有业务正文"，具体拒绝原因由
    服务端日志/指标取证。连接级流控窗口（初始 65535B）必须由客户端回
    WINDOW_UPDATE，否则连续 4096 次调用会在约 64KiB 处被服务端卡住。
    """

    k_preface = b"PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n"

    def __init__(self, str_host: str, n_port: int, n_timeout: float = 10.0):
        self.m_str_host = str_host
        self.m_n_port = n_port
        self.m_sock = socket.create_connection((str_host, n_port), timeout=n_timeout)
        self.m_sock.settimeout(n_timeout)
        # 关掉 Nagle：HEADERS 与 DATA 是两条相邻的小写入，不设 TCP_NODELAY 时后一条
        # 会等前一条的 ACK（≈40ms），4096 次采样会被拖到分钟级。
        self.m_sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        self.m_by_buf = b""
        self.m_n_next_stream = 1
        self.m_sock.sendall(self.k_preface + self._frame(0x4, 0, 0, b""))

    def close(self) -> None:
        try:
            self.m_sock.close()
        except OSError:
            pass

    @staticmethod
    def _frame(n_type: int, n_flags: int, n_stream: int, by_payload: bytes) -> bytes:
        return (len(by_payload).to_bytes(3, "big") + bytes([n_type, n_flags])
                + n_stream.to_bytes(4, "big") + by_payload)

    def _send(self, n_type: int, n_flags: int, n_stream: int, by_payload: bytes) -> None:
        self.m_sock.sendall(self._frame(n_type, n_flags, n_stream, by_payload))

    def _recv_exact(self, n_size: int) -> bytes:
        while len(self.m_by_buf) < n_size:
            by_chunk = self.m_sock.recv(65536)
            if not by_chunk:
                raise ConnectionError("gRPC 连接被对端关闭")
            self.m_by_buf += by_chunk
        by_out, self.m_by_buf = self.m_by_buf[:n_size], self.m_by_buf[n_size:]
        return by_out

    def _read_frame(self):
        by_head = self._recv_exact(9)
        n_size = int.from_bytes(by_head[0:3], "big")
        n_type = by_head[3]
        n_flags = by_head[4]
        n_stream = int.from_bytes(by_head[5:9], "big") & 0x7FFFFFFF
        return n_type, n_flags, n_stream, self._recv_exact(n_size)

    def _request_headers(self, str_path: str) -> bytes:
        by_authority = f"{self.m_str_host}:{self.m_n_port}".encode()
        by_block = b"\x83"      # :method POST（静态表 3，索引）
        by_block += b"\x86"     # :scheme http（静态表 6，索引）
        by_block += b"\x04" + _h2_str(str_path.encode())   # :path（名索引 4）
        by_block += b"\x01" + _h2_str(by_authority)        # :authority（名索引 1）
        # content-type 的静态表索引是 31：4 位前缀放不下，用 0x0f + 续字节（31-15=16）。
        by_block += b"\x0f\x10" + _h2_str(b"application/grpc")
        by_block += b"\x00" + _h2_str(b"te") + _h2_str(b"trailers")
        return by_block

    def unary(self, str_path: str, by_message: bytes):
        n_stream = self.m_n_next_stream
        self.m_n_next_stream += 2
        by_body = b"\x00" + len(by_message).to_bytes(4, "big") + by_message
        # HEADERS 与 DATA 合并为一次写入，避免拆成两个小包。
        self.m_sock.sendall(self._frame(0x1, 0x4, n_stream, self._request_headers(str_path))
                            + self._frame(0x0, 0x1, n_stream, by_body))
        by_data = bytearray()
        b_end = False
        while not b_end:
            n_type, n_flags, n_rsid, by_payload = self._read_frame()
            if n_type == 0x4 and not n_flags & 0x1:            # SETTINGS → ACK
                self._send(0x4, 0x1, 0, b"")
            elif n_type == 0x6 and not n_flags & 0x1:          # PING → ACK
                self._send(0x6, 0x1, 0, by_payload)
            elif n_type == 0x7:                                # GOAWAY
                raise ConnectionError("gRPC 收到 GOAWAY")
            elif n_type == 0x0 and n_rsid == n_stream:         # DATA
                by_data += by_payload
                if by_payload:
                    n_inc = len(by_payload).to_bytes(4, "big")
                    self._send(0x8, 0, 0, n_inc)               # 连接级窗口
                    self._send(0x8, 0, n_stream, n_inc)        # 流级窗口
                if n_flags & 0x1:
                    b_end = True
            elif n_type == 0x1 and n_rsid == n_stream and n_flags & 0x1:
                b_end = True                                   # Trailers-Only / 尾帧
        if not by_data:
            return None
        if by_data[0] != 0:
            raise ValueError("gRPC 响应不是未压缩消息")
        n_size = int.from_bytes(by_data[1:5], "big")
        return bytes(by_data[5:5 + n_size])


def _pb_header(str_node_id: str, n_term: int) -> bytes:
    """proto RequestHeader（CLUSTER_ID 固定；request_id 只需非空）。"""
    return (_pb_bytes(1, k_cluster_id.encode())
            + _pb_bytes(2, str_node_id.encode())
            + _pb_varint(3, n_term)
            + _pb_bytes(4, f"probe-{int(time.time() * 1000)}".encode())
            + _pb_varint(5, int(time.time() * 1000) + 5000))


def pb_query_placement(str_node_id: str, n_pg_id: int) -> bytes:
    return _pb_bytes(1, _pb_header(str_node_id, 0)) + _pb_varint(3, n_pg_id)


def pb_membership(str_node_id: str) -> bytes:
    return _pb_bytes(1, _pb_header(str_node_id, 0))


def pb_request_vote(str_node_id: str, n_term: int, n_last_index: int = 0,
                    n_last_term: int = 0, str_candidate_id: str | None = None) -> bytes:
    str_cand = str_candidate_id or str_node_id
    return (_pb_bytes(1, _pb_header(str_node_id, n_term))
            + _pb_bytes(2, str_cand.encode())
            + _pb_varint(3, n_last_index) + _pb_varint(4, n_last_term))


def pb_append_entries(str_node_id: str, n_term: int, str_leader_id: str | None = None,
                      n_prev_index: int = 0, n_prev_term: int = 0,
                      n_leader_commit: int = 0) -> bytes:
    str_leader = str_leader_id or str_node_id
    return (_pb_bytes(1, _pb_header(str_node_id, n_term))
            + _pb_bytes(2, str_leader.encode())
            + _pb_varint(3, n_prev_index) + _pb_varint(4, n_prev_term)
            + _pb_varint(6, n_leader_commit))


def pb_propose(str_node_id: str, n_term: int, by_command: bytes) -> bytes:
    return _pb_bytes(1, _pb_header(str_node_id, n_term)) + _pb_bytes(2, by_command)


def pb_first_varint(by_message: bytes, n_field: int):
    for n_cur_field, n_wire, value in pb_parse(by_message):
        if n_cur_field == n_field and n_wire == 0:
            return value
    return None


def pb_membership_nodes(by_message: bytes) -> dict:
    """解析 MembershipResponse：leader_id、command_version、nodes/voters 与容量采样。

    P3 自动 Placement 新增字段：12=capacity_node_id、13=capacity_available_bytes、
    14=capacity_capacity_bytes、15=capacity_valid。旧二进制不填时保持默认 0/false。
    """
    js_out = {"leader_id": "", "command_version": 0, "voters": [], "nodes": [],
              "capacity_node_id": "", "capacity_available_bytes": 0,
              "capacity_capacity_bytes": 0, "capacity_valid": False,
              "capacity_filesystem_id": ""}
    for n_field, n_wire, value in pb_parse(by_message):
        if n_field == 3 and n_wire == 2:
            js_out["leader_id"] = value.decode()
        elif n_field == 4 and n_wire == 0:
            js_out["command_version"] = value
        elif n_field == 2 and n_wire == 2:
            js_node = {"node_id": "", "voter": False, "state": ""}
            for n_sub_field, n_sub_wire, sub_value in pb_parse(value):
                if n_sub_field == 1 and n_sub_wire == 2:
                    js_node["node_id"] = sub_value.decode()
                elif n_sub_field == 3 and n_sub_wire == 2:
                    js_node["state"] = sub_value.decode()
                elif n_sub_field == 4 and n_sub_wire == 0:
                    js_node["voter"] = bool(sub_value)
            js_out["nodes"].append(js_node)
            if js_node["voter"]:
                js_out["voters"].append(js_node["node_id"])
        elif n_field == 12 and n_wire == 2:
            js_out["capacity_node_id"] = value.decode()
        elif n_field == 13 and n_wire == 0:
            js_out["capacity_available_bytes"] = value
        elif n_field == 14 and n_wire == 0:
            js_out["capacity_capacity_bytes"] = value
        elif n_field == 15 and n_wire == 0:
            js_out["capacity_valid"] = bool(value)
        elif n_field == 16 and n_wire == 2:
            js_out["capacity_filesystem_id"] = value.decode()
    js_out["voters"].sort()
    return js_out


def pb_placement_nodes(by_message: bytes):
    # proto3 不序列化默认值：pg_id=0（以及未赋值的 term）在线上**不出现**，
    # 因此缺字段按 0 解释，不能用哨兵值把它误判成"应答损坏"。
    n_pg_id = 0
    v_nodes = []
    for n_field, n_wire, value in pb_parse(by_message):
        if n_field == 2 and n_wire == 0:
            n_pg_id = value
        elif n_field == 3 and n_wire == 2:
            v_nodes.append(value.decode())
    return n_pg_id, v_nodes


# ---------------------------------------------------------------------------
# 三节点现场
# ---------------------------------------------------------------------------


class Cluster:
    """一套三节点现场：目录、动态端口、进程与只读探测。"""

    def __init__(self, path_root, path_bin, map_extra_env=None):
        self.m_path_root = Path(path_root)
        self.m_path_bin = Path(path_bin)
        self.m_map_extra = dict(map_extra_env or {})
        self.m_map_root = {n: self.m_path_root / n for n in k_nodes}
        self.m_map_rpc = {n: free_port() for n in k_nodes}
        self.m_map_http = {n: free_port() for n in k_nodes}
        self.m_map_proc = {}
        self.m_map_out = {}
        self.m_map_log_size = {n: 0 for n in k_nodes}
        self.m_map_rpc_client = {}
        # 记录已按首次播种启动过的节点：本类会停机重启同一数据根，重启不应重复播种。
        self.m_set_seeded: set[str] = set()

    # -- 现场准备 ---------------------------------------------------------
    def bootstrap_all(self) -> None:
        self.m_path_root.mkdir(parents=True, exist_ok=True)
        for str_node in k_nodes:
            self.m_map_root[str_node].mkdir(parents=True, exist_ok=True)
            env = _child_env({"STORAGE_ROOT": str(self.m_map_root[str_node]),
                              "SP_BOOTSTRAP_TOKEN": k_token})
            subprocess.run([str(self.m_path_bin), "bootstrap-project", "membership-demo",
                            "--id", k_project], env=env, check=True, capture_output=True)
            subprocess.run([str(self.m_path_bin), "bootstrap-token", k_project, "--write"],
                           env=env, check=True, capture_output=True)

    def _endpoints(self) -> str:
        return ",".join(f"{n}=127.0.0.1:{self.m_map_rpc[n]}" for n in k_nodes)

    def start(self, str_node: str) -> None:
        if str_node in self.m_map_proc:
            return
        path_log = self.m_path_root / f"{str_node}.log"
        self.m_map_log_size[str_node] = path_log.stat().st_size if path_log.exists() else 0
        env = _child_env({
            "STORAGE_ROOT": str(self.m_map_root[str_node]),
            # 用例以项目令牌直连业务面；切到账号会话前以 shadow 运行（旧令牌仍可用）。
            "AUTH_LEGACY_TOKEN_MODE": "shadow",
            "NODE_ID": str_node,
            "CLUSTER_ID": k_cluster_id,
            "CLUSTER_NODES": ",".join(k_nodes),
            "CLUSTER_NODE_ENDPOINTS": self._endpoints(),
            "NODE_RPC_ADDRESS": "127.0.0.1",
            "NODE_RPC_PORT": str(self.m_map_rpc[str_node]),
            "LISTEN_ADDRESS": "127.0.0.1",
            "PORT": str(self.m_map_http[str_node]),
            "LOG_PATH": str(path_log),
            # 语义同 cluster_smoke.py：维护循环 2s 一轮；Raft 指标的刷新自 P0-2 起
            # 走独立循环（METRICS_REFRESH_SECONDS），这里压到 1s，保证本用例
            # "term 稳定"这类基于 /metrics 的判据不会被刷新滞后误判。
            "EXPIRE_SWEEP_SECONDS": "2",
            "METRICS_REFRESH_SECONDS": "1",
            "GC_GRACE_SECONDS": "2",
        })
        env.update(self.m_map_extra)
        # 只有全新现场（三个节点目录刚由 bootstrap_all 建出、从未持有 Raft 状态）才
        # 需要首次播种：A8/A9/A15 会停机重启已有数据的同一节点，那种重启沿用已持久化
        # 的配置即可，不能无条件注入 bootstrap。
        if str_node not in self.m_set_seeded:
            env["RAFT_SEED_MODE"] = "bootstrap"
            self.m_set_seeded.add(str_node)
        h_out = open(self.m_path_root / f"{str_node}.out", "w")
        self.m_map_out[str_node] = h_out
        self.m_map_proc[str_node] = subprocess.Popen(
            [str(self.m_path_bin)], env=env, stdout=h_out, stderr=subprocess.STDOUT)

    def start_all(self) -> None:
        for str_node in k_nodes:
            self.start(str_node)

    def stop(self, str_node: str) -> None:
        proc = self.m_map_proc.pop(str_node, None)
        self._drop_client(str_node)
        if proc is not None and proc.poll() is None:
            proc.send_signal(signal.SIGTERM)
            try:
                proc.wait(timeout=15)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait(timeout=10)
        h_out = self.m_map_out.pop(str_node, None)
        if h_out is not None:
            try:
                h_out.close()
            except OSError:
                pass

    def stop_all(self) -> None:
        for str_node in list(self.m_map_proc):
            self.stop(str_node)
        for h_out in list(self.m_map_out.values()):
            try:
                h_out.close()
            except OSError:
                pass
        self.m_map_out.clear()

    def alive(self, str_node: str) -> bool:
        proc = self.m_map_proc.get(str_node)
        return proc is not None and proc.poll() is None

    # -- HTTP / 指标 / 日志 ----------------------------------------------
    def http_url(self, str_node: str, str_path: str) -> str:
        return f"http://127.0.0.1:{self.m_map_http[str_node]}{str_path}"

    def request(self, str_node: str, str_method: str, str_path: str, js_body=None,
                map_headers=None, timeout: float = 30, b_binary: bool = False):
        return http_request(str_method, self.http_url(str_node, str_path), js_body,
                            map_headers, timeout=timeout, b_binary=b_binary)

    def status(self, str_node: str, str_path: str) -> int:
        try:
            return self.request(str_node, "GET", str_path, timeout=3)[0]
        except Exception:
            return 0

    def metrics(self, str_node: str) -> dict:
        try:
            st, by_text = self.request(str_node, "GET", "/metrics", timeout=5,
                                       b_binary=True)
        except Exception:
            return {}
        if st != 200:
            return {}
        map_out = {}
        for str_line in by_text.decode(errors="replace").splitlines():
            if not str_line or str_line.startswith("#"):
                continue
            v_parts = str_line.split()
            if len(v_parts) < 2:
                continue
            try:
                map_out[v_parts[0]] = float(v_parts[1])
            except ValueError:
                continue
        return map_out

    def metric(self, str_node: str, str_name: str):
        return self.metrics(str_node).get(str_name)

    def log_events(self, str_node: str) -> list:
        """读取节点日志（只解析 JSON 行）；扫描范围从本节点本次启动的偏移开始。"""
        path_log = self.m_path_root / f"{str_node}.log"
        if not path_log.exists():
            return []
        by_new = path_log.read_bytes()[self.m_map_log_size.get(str_node, 0):]
        v_out = []
        for by_line in by_new.splitlines():
            str_line = by_line.decode(errors="replace").strip()
            if not str_line.startswith("{"):
                continue
            try:
                js = json.loads(str_line)
            except json.JSONDecodeError:
                continue
            if isinstance(js, dict):
                v_out.append(js)
        return v_out

    # -- gRPC 探测 --------------------------------------------------------
    def rpc(self, str_node: str, n_timeout: float = 10.0) -> GrpcH2C:
        client = self.m_map_rpc_client.get(str_node)
        if client is not None:
            return client
        client = GrpcH2C("127.0.0.1", self.m_map_rpc[str_node], n_timeout)
        self.m_map_rpc_client[str_node] = client
        return client

    def _drop_client(self, str_node: str) -> None:
        client = self.m_map_rpc_client.pop(str_node, None)
        if client is not None:
            client.close()

    def _unary(self, str_node: str, str_path: str, by_message: bytes):
        """返回响应 protobuf；连接/协议错误一律按"探测失败"（None）处理并重建连接。"""
        try:
            return self.rpc(str_node).unary(str_path, by_message)
        except (OSError, ConnectionError, ValueError):
            self._drop_client(str_node)
            return None

    def probe_membership(self, str_node: str, str_as: str | None = None):
        by_res = self._unary(str_node, "/sp.rpc.ControlService/Membership",
                             pb_membership(str_as or str_node))
        if by_res is None:
            return None
        return pb_membership_nodes(by_res)

    def probe_term(self, str_node: str, str_as: str | None = None):
        """用 term=0 的 RequestVote 读回 current_term（低任期请求不改变任何状态）。"""
        by_res = self._unary(str_node, "/sp.rpc.RaftTransport/RequestVote",
                             pb_request_vote(str_as or str_node, 0))
        if by_res is None:
            return None
        return pb_first_varint(by_res, 1)

    def query_placement(self, str_node: str, n_pg_id: int):
        by_res = self._unary(str_node, "/sp.rpc.ControlService/QueryPlacement",
                             pb_query_placement(str_node, n_pg_id))
        if by_res is None:
            return None
        n_echo, v_nodes = pb_placement_nodes(by_res)
        if n_echo != n_pg_id:
            return None
        return v_nodes

    def probe_request_vote_raw(self, str_node: str, str_from: str, n_term: int):
        """从 str_from 身份向 str_node 发**指定高任期**的 RequestVote。

        返回 None = 没有业务应答（服务端在身份层拒绝，Trailers-Only）。
        """
        return self._unary(str_node, "/sp.rpc.RaftTransport/RequestVote",
                           pb_request_vote(str_from, n_term))

    def probe_append_entries_raw(self, str_node: str, str_from: str, n_term: int):
        return self._unary(str_node, "/sp.rpc.RaftTransport/AppendEntries",
                           pb_append_entries(str_from, n_term))

    def probe_propose_raw(self, str_node: str, str_from: str, by_command: bytes):
        return self._unary(str_node, "/sp.rpc.ControlService/Propose",
                           pb_propose(str_from, 0, by_command))

    # -- 现场快照（模拟"变更期间离线、重连时仍持旧视图"的节点） ---------------
    def backup_node(self, str_node: str) -> None:
        """停机状态下把节点数据目录整体快照到 <root>/<node>.backup。"""
        path_src = self.m_map_root[str_node]
        path_dst = self.m_path_root / f"{str_node}.backup"
        if path_dst.exists():
            shutil.rmtree(path_dst)
        shutil.copytree(path_src, path_dst)

    def restore_node(self, str_node: str) -> None:
        """用快照整体替换节点数据目录（调用前该节点必须已停机）。"""
        path_src = self.m_path_root / f"{str_node}.backup"
        path_dst = self.m_map_root[str_node]
        if path_dst.exists():
            shutil.rmtree(path_dst)
        shutil.copytree(path_src, path_dst)

    # -- 就绪 / Leader / 成员配置 ----------------------------------------
    def ready(self, str_node: str):
        try:
            return self.request(str_node, "GET", "/health/ready", timeout=3)
        except Exception:
            return 0, {}

    def wait_ready(self, v_nodes, n_timeout: float = 120.0) -> bool:
        tp_deadline = time.monotonic() + n_timeout
        set_pending = set(v_nodes)
        while time.monotonic() < tp_deadline and set_pending:
            for str_node in list(set_pending):
                if not self.alive(str_node):
                    return False
                if self.ready(str_node)[0] == 200:
                    set_pending.discard(str_node)
            if set_pending:
                time.sleep(0.3)
        return not set_pending

    def wait_leader(self, v_nodes, n_timeout: float = 90.0):
        """轮询 Membership.leader_id，等到所有在跑节点报出**同一个** Leader。"""
        tp_deadline = time.monotonic() + n_timeout
        while time.monotonic() < tp_deadline:
            v_reports = []
            for str_node in v_nodes:
                if not self.alive(str_node):
                    continue
                js = self.probe_membership(str_node)
                if js is None:
                    v_reports = []
                    break
                v_reports.append(js.get("leader_id") or "")
            if v_reports and all(v_reports) and len(set(v_reports)) == 1:
                str_leader = v_reports[0]
                if str_leader in v_nodes and self.alive(str_leader):
                    return str_leader
            time.sleep(0.3)
        return None

    def wait_membership(self, str_node: str, v_voters, n_timeout: float = 120.0) -> bool:
        v_want = sorted(v_voters)
        tp_deadline = time.monotonic() + n_timeout
        while time.monotonic() < tp_deadline:
            if not self.alive(str_node):
                return False
            js = self.probe_membership(str_node)
            if js is not None and js.get("voters") == v_want:
                return True
            time.sleep(0.3)
        return False

    # -- 成员变更入队（离线） --------------------------------------------
    def enqueue_change(self, str_node: str, v_voters, v_learners=()):
        v_argv = [str(self.m_path_bin), "bootstrap-cluster-membership",
                  "--voters", ",".join(v_voters)]
        if v_learners:
            v_argv += ["--learners", ",".join(v_learners)]
        env = _child_env({"STORAGE_ROOT": str(self.m_map_root[str_node])})
        res = subprocess.run(v_argv, env=env, capture_output=True, text=True)
        return res.returncode, res.stdout.strip(), res.stderr.strip()

    # -- 业务读写 ---------------------------------------------------------
    def upload_object(self, str_node: str, str_idem: str, by_payload: bytes):
        """创建上传 → 单分片 → 完成。返回 (complete_status, js)。"""
        h = {"Authorization": f"Bearer {k_token}"}
        st, js = self.request(str_node, "POST", "/v1/uploads",
                              {"size": len(by_payload),
                               "sha256": hashlib.sha256(by_payload).hexdigest()},
                              {**h, "Idempotency-Key": str_idem})
        if st != 201:
            return st, js
        str_upload = js.get("upload_id", "")
        req = urllib.request.Request(
            self.http_url(str_node, f"/v1/uploads/{str_upload}/parts/0"), data=by_payload,
            method="PUT",
            headers={**h, "X-Content-SHA256": hashlib.sha256(by_payload).hexdigest()})
        with urllib.request.urlopen(req, timeout=60) as res:
            res.read()
        return self.request(str_node, "POST", f"/v1/uploads/{str_upload}/complete", {},
                            h, timeout=60)

    def read_blob(self, str_node: str, str_blob_id: str):
        h = {"Authorization": f"Bearer {k_token}"}
        return self.request(str_node, "GET", f"/v1/blobs/{str_blob_id}", None, h,
                            timeout=30, b_binary=True)


# ---------------------------------------------------------------------------
# 采集辅助
# ---------------------------------------------------------------------------


def changed_metric(cl: Cluster, str_node: str, str_name: str, n_before,
                   n_timeout: float = 20.0):
    """等某个计数器在本节点上**增长**（/metrics 每次现渲染，无缓存）。"""
    tp_deadline = time.monotonic() + n_timeout
    while time.monotonic() < tp_deadline:
        n_now = cl.metric(str_node, str_name)
        if n_now is not None and n_before is not None and n_now > n_before:
            return n_now
        time.sleep(0.3)
    return cl.metric(str_node, str_name)


def non_member_events(cl: Cluster, str_node: str, str_method=None, str_from=None) -> list:
    v_out = []
    for js in cl.log_events(str_node):
        if js.get("event") not in ("engine.raft_non_member_rpc_rejected",
                                   "engine.raft_non_member_rejected"):
            continue
        if str_method is not None and js.get("method") != str_method:
            continue
        if str_from is not None and js.get("from_node_id") != str_from:
            continue
        v_out.append(js)
    return v_out


# ---------------------------------------------------------------------------
# A8：移除当前 Leader 自身
# ---------------------------------------------------------------------------


def run_scenario_a8(path_root, path_bin, fn_check, map_extra_env=None) -> None:
    def check(b_cond, str_what):
        fn_check(b_cond, str_what)

    cl = Cluster(path_root, path_bin, map_extra_env)
    cl.bootstrap_all()
    try:
        cl.start_all()
        check(cl.wait_ready(k_nodes, 40), "A8 前置：三节点就绪（选主完成）")
        str_leader = cl.wait_leader(k_nodes, 30) or ""
        check(str_leader == "node-1",
              f"A8 前置：当前 Leader 是 node-1（名次排序先超时；实测 {str_leader!r}）")
        st, js = cl.upload_object(str_leader or "node-1", "a8-pre", b"a8-pre-payload")
        check(st == 200, f"A8 前置：经当前 Leader 完成一次写入（complete {st}）")

        # 变更现场：整集群优雅停机 → 在 Leader 自己的 admin_queue 入队"移除自身"。
        # 重启后该节点按名次重新当选，并以 Leader 身份提交 C_new（设计 §4.9 T1–T8）。
        cl.stop_all()
        v_remain = [n for n in k_nodes if n != (str_leader or "node-1")]
        n_rc, str_out, str_err = cl.enqueue_change(str_leader or "node-1", v_remain)
        check(n_rc == 0,
              f"A8 入队『移除 Leader 自身』（voters={v_remain}，rc={n_rc} {str_err}）")
        check(bool(str_out), f"A8 入队回执（{str_out[:150]}）")
        cl.start_all()
        check(cl.wait_membership(v_remain[0], v_remain, 40),
              f"A8 配置变更被 C_new 多数派提交：{v_remain[0]} 的 voters={v_remain}")
        check(cl.wait_ready(v_remain, 40), f"A8 存活的 {v_remain} 均恢复就绪")
        str_new_leader = cl.wait_leader(v_remain, 30) or ""
        check(str_new_leader in v_remain,
              f"A8 其余两节点在 C_new 下选出新 Leader（实测 {str_new_leader!r}）")
        check(str_new_leader != str_leader, "A8 新 Leader 不是被移除的旧 Leader")

        # 写入一次 + 读取一次（经新 Leader 写，两个存活节点各读一次并逐字节比对）。
        by_payload = bytes(range(256)) * 64
        st, js = cl.upload_object(str_new_leader or v_remain[0], "a8-post", by_payload)
        check(st == 200, f"A8 变更后仍可写入（complete {st}）")
        str_blob = js.get("blob_id", "") if isinstance(js, dict) else ""
        check(bool(str_blob), f"A8 写入返回 blob_id（{str_blob[:16]}…）")
        for str_node in v_remain:
            if not str_blob:
                break
            st, by_out = cl.read_blob(str_node, str_blob)
            check(st == 200 and by_out == by_payload,
                  f"A8 变更后 {str_node} 可读回完整正文（{st}，{len(by_out)} 字节）")

        # 被移除的旧 Leader：写 503 node_not_member、liveness 200、readiness 非 200。
        st, js = cl.request(str_leader, "POST", "/v1/uploads",
                            {"size": 1, "sha256": hashlib.sha256(b"x").hexdigest()},
                            {"Authorization": f"Bearer {k_token}",
                             "Idempotency-Key": "a8-removed-write"})
        str_code = (js.get("error") or {}).get("code", "") if isinstance(js, dict) else ""
        check(st == 503 and str_code == "node_not_member",
              f"A8 被移除旧 Leader 的写请求 503 node_not_member（实测 {st} {str_code!r}，"
              f"body={json.dumps(js, ensure_ascii=False)[:200]}）")
        check(cl.status(str_leader, "/health/live") == 200,
              "A8 被移除旧 Leader 的 liveness 仍 200")
        st_ready, js_ready = cl.ready(str_leader)
        check(st_ready != 200,
              f"A8 被移除旧 Leader 的 readiness 非 200（实测 {st_ready}，"
              f"detail={json.dumps(js_ready, ensure_ascii=False)[:110]}）")
        # 不再竞选：用**竞选计数**判定，而不是 term。被移除节点仍会收到在途的
        # 更高任期消息（RequestVote/AppendEntries 的正常处理会持久化更高 term），
        # 这只是被动的任期采纳，不是"参与竞选"；用 term 判定会把被动采纳误判成竞选
        # （异步复制后这类迟到消息的窗口更大）。竞选计数 sp_raft_election_attempts_total
        # 只在真正发起竞选时自增（becomeCandidate 对非投票成员直接返回，不计）。
        n_attempts_1 = cl.metric(str_leader, "sp_raft_election_attempts_total")
        n_term_1 = cl.metric(str_leader, "sp_raft_term")
        time.sleep(3.0)
        n_attempts_2 = cl.metric(str_leader, "sp_raft_election_attempts_total")
        n_term_2 = cl.metric(str_leader, "sp_raft_term")
        check(n_attempts_1 is not None and n_attempts_1 == n_attempts_2,
              f"A8 被移除旧 Leader 不再竞选：竞选计数不变（{n_attempts_1} → {n_attempts_2}；"
              f"term {n_term_1} → {n_term_2}，更高任期消息的被动采纳不计为竞选）")
        js_conf = cl.probe_membership(str_new_leader) if str_new_leader else None
        check(js_conf is not None and str_leader not in js_conf.get("voters", []),
              f"A8 已提交配置的 voters 不含旧 Leader"
              f"（{None if js_conf is None else js_conf.get('voters')}）")
    finally:
        cl.stop_all()


# ---------------------------------------------------------------------------
# A9：被移除节点重连
# ---------------------------------------------------------------------------


def run_scenario_a9(path_root, path_bin, fn_check, map_extra_env=None) -> None:
    def check(b_cond, str_what):
        fn_check(b_cond, str_what)

    cl = Cluster(path_root, path_bin, map_extra_env)
    cl.bootstrap_all()
    try:
        cl.start_all()
        check(cl.wait_ready(k_nodes, 40), "A9 前置：三节点就绪（选主完成）")
        str_leader = cl.wait_leader(k_nodes, 30) or ""
        check(str_leader == "node-1", f"A9 前置：当前 Leader 是 node-1（实测 {str_leader!r}）")
        st, js = cl.upload_object(str_leader or "node-1", "a9-pre", b"a9-pre")
        check(st == 200, f"A9 前置：变更前写入成功（complete {st}）")

        # 先取 node-3 健康期的数据目录快照。它的用途是：变更提交后把 node-3 的现场换成
        # 这份旧现场，得到"变更期间离线、重连时仍持旧 conf / 旧日志"的被移除节点——
        # 这正是 A9 要防的 disruptive server（它不是"知道自己被移除所以不竞选"的节点）。
        cl.stop("node-3")
        cl.backup_node("node-3")
        cl.start("node-3")
        check(cl.wait_ready(["node-3"], 40),
              "A9 前置：node-3 重新就绪（用于满足提交侧 cv 门槛）")

        # 变更由 Leader 在启动时提交：停机入队 + 整集群重启，node-1 按名次重新当选。
        # 三个节点都在线是提交侧 cv 门槛的要求（变更要求全体当前 voters 上报 cv>=4）。
        cl.stop_all()
        v_voters = ["node-1", "node-2"]
        n_rc, str_out, str_err = cl.enqueue_change("node-1", v_voters)
        check(n_rc == 0, f"A9 入队移除 node-3（voters={v_voters}，rc={n_rc} {str_err}）")
        cl.start_all()
        check(cl.wait_membership("node-2", v_voters, 40),
              f"A9 配置变更已提交：node-2 的 voters={v_voters}")
        # 注意：不要求 node-3 在线时也收到配置条目。Leader 在采纳 C_new 的瞬间就把
        # node-3 移出复制目标（§4.8 第 5 步），而"收尾复制 / 有界驱逐窗口"（§4.8、§7 Q6）
        # 当前尚未实现，因此被移除节点可能永远不知道自己已被移除——这正是 A9 要用
        # "变更前的数据目录快照"确定性重建陈旧视图、而不是依赖这条竞态的原因。
        check(cl.wait_ready(["node-1", "node-2"], 40), "A9 现集群（node-1/node-2）就绪")
        str_cur_leader = cl.wait_leader(["node-1", "node-2"], 30) or ""
        check(str_cur_leader != "", f"A9 现集群仍有 Leader（{str_cur_leader!r}）")

        # 重连现场 = 变更前的 node-3：conf 仍含自己、日志里没有配置条目。
        cl.stop("node-3")
        cl.restore_node("node-3")

        n_term_before = cl.probe_term(str_cur_leader or "node-1")
        check(n_term_before is not None, f"A9 采样现集群 current_term 基线（{n_term_before}）")
        n_metric_term_before = cl.metric(str_cur_leader or "node-1", "sp_raft_term")
        map_reject_before = {
            n: (cl.metric(n, "sp_raft_non_member_rpc_rejected_total") or 0.0)
            for n in ("node-1", "node-2")}

        # 被移除节点重连：按陈旧视图反复竞选（自增 term）。
        cl.start("node-3")
        v_node3_terms = []
        tp_deadline = time.monotonic() + 15.0
        while time.monotonic() < tp_deadline and len(v_node3_terms) < 2:
            n_t = cl.probe_term("node-3")
            if n_t is not None and (not v_node3_terms or n_t > v_node3_terms[-1]):
                v_node3_terms.append(n_t)
            time.sleep(0.5)
        check(len(v_node3_terms) >= 2 and v_node3_terms[-1] > v_node3_terms[0],
              f"A9 被移除节点重连后自行抬升 term（{v_node3_terms}）")

        # 观察窗口：覆盖多个选举超时。现集群 term 必须完全不动。
        time.sleep(k_n_observe_seconds)
        n_term_after = cl.probe_term(str_cur_leader or "node-1")
        n_metric_term_after = cl.metric(str_cur_leader or "node-1", "sp_raft_term")
        check(n_term_after is not None and n_term_after == n_term_before,
              f"A9 现集群 current_term 不因被移除节点自增而上涨"
              f"（gRPC {n_term_before} → {n_term_after}；metrics "
              f"{n_metric_term_before} → {n_metric_term_after}）")
        n_term_peer_after = cl.probe_term("node-2")
        check(n_term_peer_after is not None and n_term_peer_after == n_term_before,
              f"A9 node-2 的 current_term 亦不变（{n_term_peer_after}）")

        # 指标取证：两侧 non_member RPC 拒绝计数必须增长。
        for str_node in ("node-1", "node-2"):
            n_after = changed_metric(cl, str_node, "sp_raft_non_member_rpc_rejected_total",
                                     map_reject_before[str_node], 20.0)
            check(n_after is not None and n_after > map_reject_before[str_node],
                  f"A9 {str_node} 的 sp_raft_non_member_rpc_rejected_total 增长"
                  f"（{map_reject_before[str_node]} → {n_after}）")
        v_vote_events = non_member_events(cl, "node-1", "RequestVote", "node-3")
        check(bool(v_vote_events),
              f"A9 node-1 日志含来自 node-3 的 RequestVote 身份层拒绝"
              f"（{len(v_vote_events)} 条，样本 "
              f"{json.dumps(v_vote_events[0] if v_vote_events else {}, ensure_ascii=False)}）")

        # 直接探测：从 node-3 身份发**高任期**的三种 RPC。身份先于任期成立时没有业务
        # 应答，且现集群 term 不变；反例（放宽身份门）下 term 会被抬高。
        n_high_term = (n_term_before or 0) + 1000
        res_vote = cl.probe_request_vote_raw(str_cur_leader or "node-1", "node-3", n_high_term)
        check(res_vote is None,
              f"A9 从 node-3 身份发起的 RequestVote(term={n_high_term}) 被拒绝（无业务应答）")
        res_append = cl.probe_append_entries_raw("node-2", "node-3", n_high_term)
        check(res_append is None,
              f"A9 从 node-3 身份发起的 AppendEntries(term={n_high_term}) 被拒绝（无业务应答）")
        str_propose_target = str_cur_leader or "node-1"
        res_propose = cl.probe_propose_raw(str_propose_target, "node-3",
                                           b'{"op":"noop"}')
        check(res_propose is None,
              f"A9 从 node-3 身份发起的 Propose 被拒绝（无业务应答）")
        time.sleep(0.5)
        n_term_after_probe = cl.probe_term(str_cur_leader or "node-1")
        check(n_term_after_probe is not None and n_term_after_probe == n_term_before,
              f"A9 直接探测后现集群 current_term 仍不变（{n_term_after_probe}）")
        v_append_events = non_member_events(cl, "node-2", "AppendEntries", "node-3")
        check(bool(v_append_events),
              f"A9 node-2 日志含来自 node-3 的 AppendEntries 身份层拒绝"
              f"（{len(v_append_events)} 条）")
        v_propose_events = non_member_events(cl, str_propose_target, "Propose", "node-3")
        check(bool(v_propose_events),
              f"A9 {str_propose_target} 日志含来自 node-3 的 Propose 身份层拒绝"
              f"（{len(v_propose_events)} 条，样本 "
              f"{json.dumps(v_propose_events[0] if v_propose_events else {}, ensure_ascii=False)}）")

        # 被移除节点的对外表现：readiness 非 200，写请求失败（陈旧视图，写无法提交）。
        st_ready, js_ready = cl.ready("node-3")
        check(st_ready != 200,
              f"A9 被移除节点 readiness 非 200（实测 {st_ready}，"
              f"detail={json.dumps(js_ready, ensure_ascii=False)[:110]}）")
        st_write, js_write = cl.request("node-3", "POST", "/v1/uploads",
                                        {"size": 1,
                                         "sha256": hashlib.sha256(b"x").hexdigest()},
                                        {"Authorization": f"Bearer {k_token}",
                                         "Idempotency-Key": "a9-removed-write"}, timeout=15)
        check(st_write == 503,
              f"A9 被移除节点写请求失败（实测 {st_write}，"
              f"body={json.dumps(js_write, ensure_ascii=False)[:160]}）")

        # 现集群仍可正常写入 + 读取（被移除节点在跑、在竞选，也不干扰）。
        by_payload = bytes(range(256)) * 32
        st, js = cl.upload_object(str_cur_leader or "node-1", "a9-post", by_payload)
        check(st == 200, f"A9 现集群仍可正常写入（complete {st}）")
        str_blob = js.get("blob_id", "") if isinstance(js, dict) else ""
        for str_node in ("node-1", "node-2"):
            if not str_blob:
                break
            st, by_out = cl.read_blob(str_node, str_blob)
            check(st == 200 and by_out == by_payload,
                  f"A9 现集群 {str_node} 可读回完整正文（{st}，{len(by_out)} 字节）")
    finally:
        cl.stop_all()


# ---------------------------------------------------------------------------
# A15：配置变更不改 Placement
# ---------------------------------------------------------------------------


def _placement_sample(cl: Cluster, str_node: str):
    """对全部 4096 个 PG 求 QueryPlacement，返回 (规范化字节, 副本数异常 PG 数, 逐 PG 列表)。

    规范化剔除响应里的 term（那是本节点 Raft 任期，不属于 Placement 输出）：
    逐 PG 编码为 [pg_id 大端 4B][副本数 1B][每个副本: 长度 1B + node_id]。
    """
    by_all = bytearray()
    v_per_pg = []
    n_bad = 0
    for n_pg in range(4096):
        v_nodes = cl.query_placement(str_node, n_pg)
        if v_nodes is None:
            raise RuntimeError(f"QueryPlacement 在 {str_node} 上失败（pg={n_pg}）")
        if len(v_nodes) != 3:
            n_bad += 1
        v_per_pg.append(tuple(v_nodes))
        by_all += n_pg.to_bytes(4, "big") + bytes([len(v_nodes)])
        for str_item in v_nodes:
            by_enc = str_item.encode()
            by_all += bytes([len(by_enc)]) + by_enc
    return bytes(by_all), n_bad, v_per_pg


def run_scenario_a15(path_root, path_bin, fn_check, map_extra_env=None) -> None:
    def check(b_cond, str_what):
        fn_check(b_cond, str_what)

    cl = Cluster(path_root, path_bin, map_extra_env)
    cl.bootstrap_all()
    try:
        cl.start_all()
        check(cl.wait_ready(k_nodes, 40), "A15 前置：三节点就绪（选主完成）")
        by_before, n_bad_before, v_before = _placement_sample(cl, "node-2")
        str_digest_before = hashlib.sha256(by_before).hexdigest()
        check(n_bad_before == 0,
              f"A15 变更前全部 PG 各有 3 个副本（异常 PG 数 {n_bad_before}）")
        check(len(by_before) > 0,
              f"A15 变更前 Placement 采样：4096 PG / {len(by_before)} 字节规范化输出 / "
              f"sha256={str_digest_before}")

        # 变更：移除 node-3（与 A8 的"移除自身"不同形状）。停机入队后**整集群**重启：
        # node-1 按名次重新当选并提交该条目；三个节点都在线是提交侧 cv 门槛的要求
        # （变更要求全体当前 voters 上报 cv>=4，见 A15 之外的 A14 用例口径）。
        cl.stop_all()
        v_voters = ["node-1", "node-2"]
        n_rc, str_out, str_err = cl.enqueue_change("node-1", v_voters)
        check(n_rc == 0, f"A15 入队移除 node-3（voters={v_voters}，rc={n_rc} {str_err}）")
        cl.start_all()
        check(cl.wait_membership("node-2", v_voters, 40),
              f"A15 配置变更已提交：node-2 的 voters={v_voters}")
        check(cl.wait_ready(["node-1", "node-2"], 40), "A15 现集群就绪")

        by_after, n_bad_after, v_after = _placement_sample(cl, "node-2")
        str_digest_after = hashlib.sha256(by_after).hexdigest()
        check(n_bad_after == 0,
              f"A15 变更后全部 PG 仍有 3 个副本（异常 PG 数 {n_bad_after}）")
        n_diff_pg = -1
        for n_pg in range(4096):
            if v_before[n_pg] != v_after[n_pg]:
                n_diff_pg = n_pg
                break
        check(n_diff_pg == -1,
              f"A15 逐 PG 比对：第一个副本列表变化的 PG（-1 表示无变化，实测 {n_diff_pg}）")
        check(by_after == by_before,
              f"A15 变更前后 QueryPlacement 对全部 4096 个 PG 的输出逐字节相同"
              f"（before={str_digest_before} after={str_digest_after}；"
              f"{len(by_before)}B == {len(by_after)}B）")
    finally:
        cl.stop_all()


# ---------------------------------------------------------------------------
# 场景分发与脚本入口
# ---------------------------------------------------------------------------


k_scenarios = {"a8": run_scenario_a8, "a9": run_scenario_a9, "a15": run_scenario_a15}


def main(v_argv=None) -> int:
    v_argv = list(sys.argv[1:] if v_argv is None else v_argv)
    v_scenarios = list(k_scenarios)
    if "--only" in v_argv:
        v_scenarios = [v_argv[v_argv.index("--only") + 1]]
    path_bin = sp_server.require_server_bin_for_script()
    str_root = os.environ.get("SP_MEMBERSHIP_IT_ROOT", "")
    path_root = Path(str_root) if str_root else Path(tempfile.mkdtemp(prefix="sp-membership-"))
    print(f"二进制: {path_bin}")
    print(f"现场根: {path_root}")
    v_failures = []

    def check(b_cond, str_what):
        print(("PASS " if b_cond else "FAIL ") + str_what)
        if not b_cond:
            v_failures.append(str_what)

    for str_scenario in v_scenarios:
        print(f"\n===== {str_scenario.upper()} =====")
        try:
            k_scenarios[str_scenario](path_root / str_scenario, path_bin, check)
        except Exception as exc:  # 现场异常也必须显式打红，而不是静默中断
            print(f"EXCEPTION {str_scenario}: {type(exc).__name__}: {exc}")
            v_failures.append(f"{str_scenario}: {type(exc).__name__}: {exc}")

    print(f"\n{'ALL PASS' if not v_failures else 'FAILURES: ' + '; '.join(v_failures)}")
    return 1 if v_failures else 0


if __name__ == "__main__":
    sys.exit(main())
