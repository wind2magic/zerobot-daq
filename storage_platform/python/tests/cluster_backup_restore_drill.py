"""三节点停机冷备份/恢复演练（P3-6 验收缺口）。

背景：`python/tests/test_backup_restore.py` 只覆盖**单节点**的文件级语义（实例锁、
清单校验、非空目录保护、恢复后逐文件一致）。设计要求「单节点与**三节点**停机备份/
恢复演练脚本通过」，而三节点整体恢复的判据无法由单节点用例推出：

- 最小可恢复单元是整个集群（docs/backup-restore-procedure.md §1）；
- 只恢复一个节点时无法组成多数派，必须**没有** Leader、`/health/ready` 不得 200；
- 恢复后必须能重新选出**恰好一个** Leader，对象正文逐字节可读，元数据变更
  （包/版本/清单/发布）与停机前一致，`inspect-state` 退出 0 且分项健康。

本脚本用**真实三节点集群**（动态端口 + tmp 目录 + 真实 storage-server 二进制）和
**真实 `sp-admin backup/restore`** 覆盖上述判据，并在最后跑判别性负例——把备份门禁、
校验、集群身份故意弄错时**必须失败**，否则"演练通过"没有判别力。

判据（每条打印 PASS/FAIL；任一 FAIL 以 1 退出）：

A 写入        三节点就绪；恰一个 Leader；上传 96 KiB 对象（记录 SHA-256）+
              创建包/版本/清单/发布（元数据变更）；三节点读回正文摘要一致。
B 全停+备份   三节点全部退出（进程已退出、无进程仍持有该数据目录）；每节点
              `sp-admin backup` 退出 0、`backup --verify` 退出 0；运行中的节点上
              `backup` 必须退出 2（实例锁）。
C 清空+恢复   三个数据目录清空后 `sp-admin restore` 各退出 0；恢复后每个文件的大小
              与 SHA-256 与备份清单逐项一致；停机现场 `inspect-state` 退出 0 且
              overall=healthy、membership.voters 为三节点。
              判别性：只启动一个恢复节点时 8 秒内 `/health/ready` 始终非 200。
D 整体启动    三节点全部就绪且恰一个 Leader；三节点读回对象 SHA-256 与停机前一致；
              版本详情/清单摘要与停机前一致；包列表仍包含该包；apply_lag=0 且
              applied_index 不低于停机前。
E 负例        备份被篡改 → `backup --verify` 与 `restore` 都退出 4 且恢复目标未被
              创建；恢复节点用错 CLUSTER_ID → 该节点不得就绪，多数派仍可读数据；
              改回正确 CLUSTER_ID 后该节点恢复就绪；**备份身份错配必须被拒绝**——
              用 node-1 的备份恢复到 node-2 身份、或用其它 CLUSTER_ID 恢复，都必须
              退出 2 且不创建目标目录（否则同集群会出现两个同身份节点）。

用法（二进制经 `SP_TEST_SERVER_BIN` 指定，缺失时打印 SKIP 并以 0 退出）：

    env -u http_proxy -u https_proxy -u HTTP_PROXY -u HTTPS_PROXY \
      SP_TEST_SERVER_BIN=$PWD/build/storage-server \
      python3 python/tests/cluster_backup_restore_drill.py

临时目录默认用 mkdtemp 生成并在退出时删除；设 `SP_BACKUP_DRILL_KEEP=1` 保留现场，
设 `SP_BACKUP_DRILL_ROOT=<dir>` 指定根目录（例如复跑取证）。
"""

from __future__ import annotations

import hashlib
import json
import os
import shutil
import signal
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.request
from pathlib import Path

import sp_server

k_repo_root = Path(__file__).resolve().parents[2]
k_python_root = k_repo_root / "python"

# 二进制路径统一由 sp_server 解析：缺失时打印 SKIP 并以 0 退出（本地未编译可跳过），
# 显式 SP_TEST_SERVER_BIN 无效或 SP_REQUIRE_SERVER_BIN=1 时以 2 退出（CI 不得静默跳过）。
k_bin = sp_server.require_server_bin_for_script()

k_nodes = ["node-1", "node-2", "node-3"]
k_cluster_id = "sp-backupdrill"
k_project = "c" * 32
k_token = "d" * 64
# 96 KiB = 1 个分片（默认 PART_SIZE 1 MiB），但仍是非平凡正文（全字节 + 尾部标记）。
k_blob_size = 96 * 1024

# 本脚本也直接跑（非 pytest）：宿主代理会把 127.0.0.1 交给代理，导致本地探测随机失败。
os.environ["NO_PROXY"] = "*"
os.environ["no_proxy"] = "*"
k_opener = urllib.request.build_opener(urllib.request.ProxyHandler({}))


class _Node:
    """一个节点的现场：数据目录、两个动态端口与当前进程。"""

    def __init__(self, str_name: str, path_root: Path, n_http_port: int, n_rpc_port: int) -> None:
        self.m_str_name = str_name
        self.m_path_root = path_root
        self.m_n_http_port = n_http_port
        self.m_n_rpc_port = n_rpc_port
        self.m_proc: subprocess.Popen | None = None

    @property
    def str_endpoint(self) -> str:
        return f"http://127.0.0.1:{self.m_n_http_port}"


def _request(str_method: str, str_url: str, js_body=None, map_headers=None, timeout=30,
             b_binary=False, by_raw=None):
    """发一个请求：返回 (状态码, JSON/原始字节)；HTTP 错误码不抛异常。"""
    by_data = by_raw if by_raw is not None else (
        json.dumps(js_body).encode() if js_body is not None else None)
    map_h = dict(map_headers or {})
    if by_data is not None and by_raw is None:
        map_h["Content-Type"] = "application/json"
    req = urllib.request.Request(str_url, data=by_data, method=str_method, headers=map_h)
    try:
        with k_opener.open(req, timeout=timeout) as res:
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


def _metrics_text(node: _Node, timeout=5) -> str:
    try:
        with k_opener.open(node.str_endpoint + "/metrics", timeout=timeout) as res:
            return res.read().decode("utf-8", errors="replace")
    except Exception:
        return ""


def _wait_http_ok(fn_request, n_timeout=20.0):
    """轮询直到请求返回 200；返回最后一次的 (状态码, 正文/JSON)。

    恢复启动窗口内 follower 尚未追平日志时，读路径按线性一致要求返回 503
    （ReadIndex 依赖已应用的日志）。把它当成"恢复失败"会把正常的追平过程判成缺陷，
    所以这里给一个收敛窗口，再对**内容**做严格断言。
    """
    tp_deadline = time.monotonic() + n_timeout
    st, body = -1, None
    while time.monotonic() < tp_deadline:
        st, body = fn_request()
        if st == 200:
            return st, body
        time.sleep(0.3)
    return st, body


def _leaders(v_nodes) -> list:
    """经 /metrics 的 sp_raft_is_leader 判定当前自认 Leader 的节点（真实运行态）。"""
    v_out = []
    for node in v_nodes:
        for str_line in _metrics_text(node).splitlines():
            if str_line.startswith("sp_raft_is_leader "):
                if str_line.split()[1].strip() == "1":
                    v_out.append(node.m_str_name)
    return v_out


def _gauge(node: _Node, str_name: str):
    for str_line in _metrics_text(node).splitlines():
        if str_line.startswith(str_name + " "):
            try:
                return int(str_line.split()[1].strip())
            except ValueError:
                return None
    return None


def _node_env(node: _Node, map_node, str_cluster_id: str) -> dict:
    """节点启动环境：与 cluster_smoke.py 同一契约（动态端口 + 静态节点表）。"""
    str_endpoints = ",".join(
        f"{_n}=127.0.0.1:{map_node[_n].m_n_rpc_port}" for _n in k_nodes)
    return {
        "STORAGE_ROOT": str(node.m_path_root),
        "NODE_ID": node.m_str_name,
        "CLUSTER_ID": str_cluster_id,
        "CLUSTER_NODES": ",".join(k_nodes),
        "CLUSTER_NODE_ENDPOINTS": str_endpoints,
        "NODE_RPC_ADDRESS": "127.0.0.1",
        "NODE_RPC_PORT": str(node.m_n_rpc_port),
        "LISTEN_ADDRESS": "127.0.0.1",
        "PORT": str(node.m_n_http_port),
        "LOG_PATH": str(node.m_path_root.parent / f"{node.m_str_name}.log"),
        # 维护循环按此周期跑；/metrics 的 Raft gauge 自 P0-2 起由独立循环刷新
        # （METRICS_REFRESH_SECONDS），演练里同样压到 1s。
        "EXPIRE_SWEEP_SECONDS": "2",
        "METRICS_REFRESH_SECONDS": "1",
        "GC_GRACE_SECONDS": "2",
        # 演练用项目令牌直连业务面；切到账号会话前以 shadow 运行（旧 Token 仍可用）。
        "AUTH_LEGACY_TOKEN_MODE": "shadow",
    }


def _identity_env(node: _Node, map_node, str_cluster_id: str) -> dict:
    """离线子命令（inspect-state）与恢复同口径的集群环境。

    membership 分项把 CLUSTER_NODES 与持久化 conf 对比：不导出拓扑时它按单节点配置
    去比三节点 conf，必然报 drift——这是离线巡检最常见的误判来源，也是本演练要固定的
    约束（见 docs/backup-restore-procedure.md「约束」）。
    """
    map_env = dict(_node_env(node, map_node, str_cluster_id))
    for str_key in ("STORAGE_ROOT", "PORT", "LOG_PATH", "LISTEN_ADDRESS",
                    "EXPIRE_SWEEP_SECONDS", "GC_GRACE_SECONDS", "AUTH_LEGACY_TOKEN_MODE"):
        map_env.pop(str_key, None)
    return map_env


def _start(node: _Node, map_node, str_cluster_id: str, map_extra=None,
           b_seed_bootstrap: bool = False) -> None:
    """启动单个节点进程。

    b_seed_bootstrap=True 只用于**刻意的首次成形**：三个数据根刚建出、从未持有 Raft 状态，
    多节点集中省略 RAFT_SEED_MODE 会被外部新服务端拒绝，因此显式声明 bootstrap。该变量
    只加到**服务端启动**环境，不进 `_node_env`/`_identity_env`（后两者也喂给 inspect-state /
    恢复等离线子命令，那里不该出现播种策略）。恢复/重启已有的已播种数据不传本参数——那些
    节点沿用磁盘上的配置，不需要也不能靠环境重新播种。
    """
    env = dict(os.environ)
    env.update(_node_env(node, map_node, str_cluster_id))
    env.update(map_extra or {})
    if b_seed_bootstrap:
        env["RAFT_SEED_MODE"] = "bootstrap"
    path_out = node.m_path_root.parent / f"{node.m_str_name}.out"
    h_out = open(path_out, "a", encoding="utf-8")
    node.m_proc = subprocess.Popen([str(k_bin)], env=env, stdout=h_out,
                                   stderr=subprocess.STDOUT)
    h_out.close()


def _wait_ready(node: _Node, n_timeout=40.0):
    """等 /health/ready 返回 200；返回 (是否就绪, 最后一次观察)。"""
    tp_deadline = time.monotonic() + n_timeout
    str_detail = "超时"
    while time.monotonic() < tp_deadline:
        if node.m_proc is not None and node.m_proc.poll() is not None:
            return False, f"进程提前退出 code={node.m_proc.returncode}"
        try:
            st, _ = _request("GET", node.str_endpoint + "/health/ready", timeout=1)
            if st == 200:
                return True, "200"
            str_detail = f"HTTP {st}"
        except Exception as exc:
            str_detail = type(exc).__name__
        time.sleep(0.2)
    return False, str_detail


def _stop(node: _Node, n_timeout=20.0) -> None:
    proc = node.m_proc
    if proc is None:
        return
    if proc.poll() is None:
        proc.send_signal(signal.SIGTERM)
    try:
        proc.wait(timeout=n_timeout)
    except subprocess.TimeoutExpired:
        proc.kill()
        try:
            proc.wait(timeout=10)
        except subprocess.TimeoutExpired:
            pass
    node.m_proc = None


def _procs_using_root(path_root: Path) -> list:
    """扫 /proc 找仍把该目录当 STORAGE_ROOT 的进程（退出清理的判据，不靠名字匹配）。"""
    v_out = []
    by_needle = f"STORAGE_ROOT={path_root}".encode()
    for str_pid in os.listdir("/proc"):
        if not str_pid.isdigit():
            continue
        try:
            by_env = Path(f"/proc/{str_pid}/environ").read_bytes()
        except OSError:
            continue
        if by_needle in by_env:
            v_out.append(str_pid)
    return v_out


def _admin(v_args, path_root: Path, map_extra=None, timeout=600) -> subprocess.CompletedProcess:
    """跑一次 `python3 -m sp_admin ...`（退出码即 CLI 语义；输出给判据用）。"""
    env = dict(os.environ)
    env["STORAGE_ROOT"] = str(path_root)
    env["PYTHONPATH"] = str(k_python_root)
    env.update(map_extra or {})
    return subprocess.run([sys.executable, "-m", "sp_admin", *v_args],
                          cwd=str(k_repo_root), env=env, capture_output=True,
                          text=True, timeout=timeout)


def _server_offline(v_args, path_root: Path, map_env=None, timeout=600,
                    b_scrub_cluster=False) -> subprocess.CompletedProcess:
    """跑一次 storage-server 的离线只读子命令（inspect-state 等）；sp-admin 不含这些子命令。

    b_scrub_cluster=True 时摘掉宿主环境里的 NODE_ID/CLUSTER_*，模拟"运维只导出了
    STORAGE_ROOT"的场景（C5 用它钉住"必须导出完整集群拓扑"的约束，否则宿主残留变量
    会让这条负例随环境漂移）。
    """
    env = dict(os.environ)
    if b_scrub_cluster:
        for str_key in list(env):
            if str_key == "NODE_ID" or str_key.startswith("CLUSTER_"):
                env.pop(str_key, None)
    env["STORAGE_ROOT"] = str(path_root)
    env.update(map_env or {})
    return subprocess.run([str(k_bin), *v_args], cwd=str(k_repo_root), env=env,
                          capture_output=True, text=True, timeout=timeout)


def _bootstrap(node: _Node) -> None:
    """停机引导：三节点写入**同一**项目 ID 与令牌，保证集群元数据一致。"""
    env = dict(os.environ, STORAGE_ROOT=str(node.m_path_root), SP_BOOTSTRAP_TOKEN=k_token)
    subprocess.run([str(k_bin), "bootstrap-project", "backup-drill", "--id", k_project],
                   env=env, check=True, capture_output=True)
    subprocess.run([str(k_bin), "bootstrap-token", k_project, "--write"],
                   env=env, check=True, capture_output=True)


def _free_ports(n_count: int) -> list:
    """取 n 个互不相同的动态端口（free_port 每次独立绑定，可能撞车）。"""
    v_out = []
    while len(v_out) < n_count:
        n_port = sp_server.free_port()
        if n_port not in v_out:
            v_out.append(n_port)
    return v_out


def _log_tail(node: _Node, n_lines: int = 4) -> str:
    """节点自身日志的尾部：节点没起来时唯一能说明原因的东西。"""
    path_log = node.m_path_root.parent / f"{node.m_str_name}.log"
    try:
        v_lines = [str_line for str_line in path_log.read_text(
            encoding="utf-8", errors="replace").splitlines() if str_line.strip()]
    except OSError:
        return "（无日志）"
    return " | ".join(v_lines[-n_lines:])


def _sha256_file(path_file: Path) -> str:
    h_hash = hashlib.sha256()
    with path_file.open("rb") as h_in:
        for by_chunk in iter(lambda: h_in.read(1 << 20), b""):
            h_hash.update(by_chunk)
    return h_hash.hexdigest()


def _compare_tree(path_backup: Path, path_target: Path):
    """把恢复目录与备份清单逐项比对（大小 + SHA-256 + 符号链接目标）。

    这是"恢复 = 字节级还原"的判据：只比文件数/总字节会漏掉同长度内的内容差异。
    """
    js_manifest = json.loads((path_backup / "manifest.json").read_text(encoding="utf-8"))
    v_problems = []
    for js_entry in js_manifest["files"]:
        str_rel = str(js_entry["path"])
        path_file = path_target / str_rel
        if js_entry.get("symlink") is not None:
            if not path_file.is_symlink() or os.readlink(path_file) != js_entry["symlink"]:
                v_problems.append(f"{str_rel}: 符号链接不符")
            continue
        if not path_file.is_file():
            v_problems.append(f"{str_rel}: 缺失")
            continue
        if path_file.stat().st_size != int(js_entry["size"]):
            v_problems.append(f"{str_rel}: 大小不符")
            continue
        if _sha256_file(path_file) != str(js_entry["sha256"]):
            v_problems.append(f"{str_rel}: 摘要不符")
    return js_manifest, v_problems


def _sections(res: subprocess.CompletedProcess) -> dict:
    """解析 inspect-state 的 "<section>: <json>" 报告行。"""
    map_out = {}
    for str_line in res.stdout.splitlines():
        for str_name in ("meta_state", "snapshot", "raft_log", "blob_gc",
                         "cancel_resolution", "membership", "overall"):
            str_prefix = str_name + ": "
            if str_line.startswith(str_prefix):
                try:
                    map_out[str_name] = json.loads(str_line[len(str_prefix):])
                except json.JSONDecodeError:
                    pass
    return map_out


class _Abort(RuntimeError):
    """演练前置条件不成立（集群起不来等）：记录证据后跳过后续检查，不伪装成通过。"""


class _Drill:
    """演练上下文：现场路径、检查计数与实测记录。"""

    def __init__(self, path_root: Path) -> None:
        self.m_path_root = path_root
        self.m_path_backups = path_root / "backups"
        self.m_map_node = {}
        self.m_v_failures = []
        self.m_n_checks = 0
        self.m_js_record = {}

    def check(self, b_cond: bool, str_what: str, str_detail: str = "") -> bool:
        self.m_n_checks += 1
        str_suffix = f"（{str_detail}）" if str_detail else ""
        print(("PASS " if b_cond else "FAIL ") + str_what + str_suffix, flush=True)
        if not b_cond:
            self.m_v_failures.append(str_what)
        return b_cond

    def v_nodes(self) -> list:
        return [self.m_map_node[str_name] for str_name in k_nodes]

    def path_backup(self, str_name: str) -> Path:
        return self.m_path_backups / str_name


def _write_object(node: _Node, by_data: bytes):
    """经 node 上传对象：创建上传 → 分片 → 完成；返回 (blob_id, sha256)。"""
    h_auth = {"Authorization": f"Bearer {k_token}"}
    str_sha = hashlib.sha256(by_data).hexdigest()
    st, js = _request("POST", node.str_endpoint + "/v1/uploads",
                      {"size": len(by_data), "sha256": str_sha},
                      {**h_auth, "Idempotency-Key": "drill-upload"})
    if st != 201:
        raise RuntimeError(f"创建上传失败：{st} {js}")
    str_upload = js["upload_id"]
    n_part_size = int(js.get("part_size", 1 << 20))
    for n_off in range(0, len(by_data), n_part_size):
        by_part = by_data[n_off:n_off + n_part_size]
        st, js = _request("PUT",
                          f"{node.str_endpoint}/v1/uploads/{str_upload}/parts/"
                          f"{n_off // n_part_size}", None,
                          {**h_auth, "X-Content-SHA256": hashlib.sha256(by_part).hexdigest()},
                          by_raw=by_part)
        if st != 200:
            raise RuntimeError(f"上传分片失败：{st} {js}")
    st, js = _request("POST", f"{node.str_endpoint}/v1/uploads/{str_upload}/complete",
                      {}, h_auth)
    if st != 200:
        raise RuntimeError(f"完成上传失败：{st} {js}")
    return js["blob_id"], str_sha


def _publish_metadata(node: _Node, str_blob: str) -> dict:
    """元数据变更：建包 → 建版本 → 写清单 → 发布；返回停机前要核对的记录。"""
    h_auth = {"Authorization": f"Bearer {k_token}"}
    ep = node.str_endpoint
    st, js = _request("POST", ep + "/v1/packages", {},
                      {**h_auth, "Idempotency-Key": "drill-pkg"})
    if st != 201:
        raise RuntimeError(f"创建包失败：{st} {js}")
    str_package = js["package_id"]
    st, js = _request("POST", f"{ep}/v1/packages/{str_package}/versions",
                      {"expected_parent_version": 0},
                      {**h_auth, "Idempotency-Key": "drill-v1"})
    if st != 201:
        raise RuntimeError(f"创建版本失败：{st} {js}")
    n_version = int(js["version"])
    js_manifest = {"metadata": {"device": "drill-device", "task": "drill-task"},
                   "entries": [{"path": "raw/episode.bin", "role": "raw",
                                "blob_id": str_blob}]}
    st, js = _request("PUT",
                      f"{ep}/v1/packages/{str_package}/versions/{n_version}/manifest",
                      js_manifest, h_auth)
    if st != 200:
        raise RuntimeError(f"写入清单失败：{st} {js}")
    str_digest = js["manifest_digest"]
    st, js = _request("POST",
                      f"{ep}/v1/packages/{str_package}/versions/{n_version}/publish",
                      {"manifest_digest": str_digest},
                      {**h_auth, "Idempotency-Key": "drill-pub"})
    if st != 200:
        raise RuntimeError(f"发布版本失败：{st} {js}")
    st, js_version = _request(
        "GET", f"{ep}/v1/packages/{str_package}/versions/{n_version}", None, h_auth)
    if st != 200:
        raise RuntimeError(f"读取版本失败：{st} {js_version}")
    return {"package_id": str_package, "version": n_version,
            "manifest_digest": str_digest, "version_json": js_version}


def _public_version(js_version: dict) -> dict:
    """版本详情里由状态机决定、停机前后必须逐字段一致的记录。

    字段名以 docs/api.md 的 GET /v1/packages/{id}/versions/{version} 为准
    （版本状态字段是 `state`，不是 status）；清单条目连 size/sha256 一起比，
    否则"版本还在但内容换了"这种恢复错误会被漏掉。
    """
    js_manifest = js_version.get("manifest") or {}
    v_entries = js_manifest.get("entries") or []
    return {
        "package_id": js_version.get("package_id"),
        "version": js_version.get("version"),
        "state": js_version.get("state"),
        "manifest_digest": js_version.get("manifest_digest"),
        "expected_parent_version": js_version.get("expected_parent_version"),
        "latest_version": js_version.get("latest_version"),
        "created_at": js_version.get("created_at"),
        "published_at": js_version.get("published_at"),
        "entries": [[js_entry.get("path"), js_entry.get("role"),
                     js_entry.get("blob_id"), js_entry.get("size"),
                     js_entry.get("sha256")] for js_entry in v_entries],
    }


def main() -> int:
    path_root = Path(os.environ.get("SP_BACKUP_DRILL_ROOT")
                     or tempfile.mkdtemp(prefix="sp-backupdrill-"))
    if path_root.exists():
        shutil.rmtree(path_root)
    path_root.mkdir(parents=True)
    drill = _Drill(path_root)
    tp_start = time.time()
    print(f"演练现场：{path_root}", flush=True)
    print(f"二进制：{k_bin}", flush=True)

    try:
        # 三节点数据目录 + 引导（同一项目 ID/令牌）+ 动态端口。
        v_free = _free_ports(2 * len(k_nodes))
        for n_index, str_name in enumerate(k_nodes):
            path_node = path_root / str_name
            path_node.mkdir(parents=True)
            drill.m_map_node[str_name] = _Node(str_name, path_node,
                                               v_free[n_index * 2], v_free[n_index * 2 + 1])
            _bootstrap(drill.m_map_node[str_name])
        drill.m_path_backups.mkdir(parents=True)
        print("节点：" + ", ".join(
            f"{_n}=http{drill.m_map_node[_n].m_n_http_port}"
            f"/rpc{drill.m_map_node[_n].m_n_rpc_port}" for _n in k_nodes), flush=True)

        # ---------------- A 写入 ----------------
        print("\n== A 写入（三节点在线） ==", flush=True)
        # 三个数据根刚建出、从未持有 Raft 状态：刻意的首次成形，显式 bootstrap。
        # 后续 C/D/E 的启动都是恢复/重启已有数据，保持不注入（沿用磁盘配置）。
        for node in drill.v_nodes():
            _start(node, drill.m_map_node, k_cluster_id, b_seed_bootstrap=True)
        v_ready = [_wait_ready(node) for node in drill.v_nodes()]
        b_all_ready = drill.check(
            all(b_ok for b_ok, _ in v_ready), "A1 三节点全部就绪（已选出 Leader）",
            ", ".join(f"{n.m_str_name}={d}" for n, (b_ok, d) in
                      zip(drill.v_nodes(), v_ready)))
        if not b_all_ready:
            for node, (b_ok, _str_detail) in zip(drill.v_nodes(), v_ready):
                if not b_ok:
                    print(f"  {node.m_str_name} 日志尾部：{_log_tail(node)}", flush=True)
            raise _Abort("三节点未就绪，后续备份/恢复判据无意义")
        v_leader = []
        tp_deadline = time.monotonic() + 30
        while time.monotonic() < tp_deadline:
            v_leader = _leaders(drill.v_nodes())
            if len(v_leader) == 1:
                break
            time.sleep(0.4)
        drill.check(len(v_leader) == 1, "A2 恰有一个 Leader（sp_raft_is_leader=1）",
                    f"leader={v_leader}")

        by_data = bytes(range(256)) * (k_blob_size // 256) + b"DRILL-TAIL"
        node_lead = drill.m_map_node[v_leader[0] if v_leader else "node-1"]
        str_blob, str_blob_sha = _write_object(node_lead, by_data)
        drill.check(bool(str_blob), "A3 上传对象并完成（96 KiB 非平凡正文）",
                    f"blob={str_blob[:16]}… sha256={str_blob_sha[:16]}…")
        js_meta = _publish_metadata(node_lead, str_blob)
        drill.check(bool(js_meta["manifest_digest"]),
                    "A4 元数据变更：建包/版本/清单/发布",
                    f"pkg={js_meta['package_id'][:16]}… v{js_meta['version']} "
                    f"digest={js_meta['manifest_digest'][:16]}…")

        b_read_all = True
        v_read_detail = []
        for node in drill.v_nodes():
            st, by_out = _request("GET", f"{node.str_endpoint}/v1/blobs/{str_blob}",
                                  None, {"Authorization": f"Bearer {k_token}"},
                                  b_binary=True)
            v_read_detail.append(f"{node.m_str_name}={st}")
            if st != 200 or by_out != by_data:
                b_read_all = False
        drill.check(b_read_all, "A5 三节点读回对象正文逐字节一致",
                    ", ".join(v_read_detail))

        js_before = _public_version(js_meta["version_json"])
        map_index_before = {node.m_str_name: _gauge(node, "sp_raft_applied_index")
                            for node in drill.v_nodes()}
        drill.m_js_record["before"] = {
            "blob_id": str_blob, "blob_sha256": str_blob_sha, "blob_bytes": len(by_data),
            "package": js_meta["package_id"], "version": js_meta["version"],
            "manifest_digest": js_meta["manifest_digest"],
            "applied_index": map_index_before,
        }

        # 判别性：服务仍在运行时备份必须被实例锁拒绝（备份期间必须全停）。
        path_live_backup = drill.m_path_backups / "live-node-1"
        res_live = _admin(["backup", "--output", str(path_live_backup)],
                          drill.m_map_node["node-1"].m_path_root,
                          _identity_env(drill.m_map_node["node-1"], drill.m_map_node,
                                        k_cluster_id))
        drill.check(res_live.returncode == 2 and "实例锁" in res_live.stderr,
                    "A6 运行中节点上 backup 必须被实例锁拒绝",
                    f"exit={res_live.returncode} stderr={res_live.stderr.strip()[-70:]}")
        drill.check(not path_live_backup.exists(), "A7 被拒绝的备份不留半成品目录")

        # ---------------- B 全停 + 备份 ----------------
        print("\n== B 全停 + 逐节点备份 ==", flush=True)
        tp_stop = time.time()
        for node in drill.v_nodes():
            _stop(node)
        drill.check(all(node.m_proc is None for node in drill.v_nodes()),
                    "B1 三节点进程全部退出（SIGTERM）",
                    f"停机耗时 {time.time() - tp_stop:.2f}s")
        v_left = _procs_using_root(path_root)
        drill.check(not v_left, "B2 没有进程仍把该目录当 STORAGE_ROOT", f"pids={v_left}")
        drill.m_js_record.setdefault("timings", {})["stop_seconds"] = round(
            time.time() - tp_stop, 2)
        tp_backup = time.time()

        map_backup = {}
        for node in drill.v_nodes():
            # 备份与恢复都导出节点身份（NODE_ID/CLUSTER_ID）：manifest 记录它，
            # restore 再据此核对（身份错配由 E3/E4 覆盖）。
            res = _admin(["backup", "--output", str(drill.path_backup(node.m_str_name))],
                         node.m_path_root,
                         _identity_env(node, drill.m_map_node, k_cluster_id))
            b_ok = res.returncode == 0
            drill.check(b_ok, f"B3 {node.m_str_name} 冷备份退出 0",
                        f"exit={res.returncode} out={res.stdout.strip()}")
            if not b_ok:
                continue
            js_manifest = json.loads(
                (drill.path_backup(node.m_str_name) / "manifest.json").read_text(
                    encoding="utf-8"))
            map_backup[node.m_str_name] = js_manifest
            drill.check(js_manifest.get("node_id") == node.m_str_name
                        and js_manifest.get("cluster_id") == k_cluster_id,
                        f"B4 {node.m_str_name} 备份清单记录 node_id / cluster_id",
                        f"node_id={js_manifest.get('node_id')!r} "
                        f"cluster_id={js_manifest.get('cluster_id')!r} "
                        f"files={len(js_manifest['files'])} bytes={js_manifest['total_bytes']}")
            res_verify = _admin(
                ["backup", "--verify", str(drill.path_backup(node.m_str_name))], node.m_path_root)
            drill.check(res_verify.returncode == 0,
                        f"B5 {node.m_str_name} 备份自校验退出 0",
                        f"exit={res_verify.returncode} out={res_verify.stdout.strip()}")
        drill.m_js_record["backup"] = {
            str_name: {"files": len(js["files"]), "bytes": js["total_bytes"]}
            for str_name, js in map_backup.items()}
        drill.m_js_record.setdefault("timings", {})["backup_seconds"] = round(
            time.time() - tp_backup, 2)

        # 判别性：备份内容被篡改后，--verify 与 restore 都必须退出 4，且不得写目标目录。
        path_corrupt = drill.m_path_backups / "node-1-corrupt"
        shutil.copytree(drill.path_backup("node-1"), path_corrupt)
        path_victim = next(p for p in sorted(path_corrupt.rglob("*.chunk")) if p.is_file())
        by_victim = bytearray(path_victim.read_bytes())
        by_victim[0] ^= 0xFF
        path_victim.write_bytes(bytes(by_victim))
        res_verify_bad = _admin(["backup", "--verify", str(path_corrupt)],
                                drill.m_map_node["node-1"].m_path_root)
        drill.check(res_verify_bad.returncode == 4, "B6 篡改后的备份自校验必须退出 4",
                    f"exit={res_verify_bad.returncode} stderr="
                    f"{res_verify_bad.stderr.strip()[-80:]}")
        path_neg_target = path_root / "restore-verified-bad"
        res_restore_bad = _admin(["restore", "--input", str(path_corrupt)], path_neg_target)
        drill.check(res_restore_bad.returncode == 4 and not path_neg_target.exists(),
                    "B7 校验不通过时 restore 必须退出 4 且不创建目标目录",
                    f"exit={res_restore_bad.returncode} target_exists={path_neg_target.exists()}")

        # ---------------- C 清空 + 恢复 ----------------
        print("\n== C 清空数据目录 + 逐节点恢复 ==", flush=True)
        tp_restore = time.time()
        for node in drill.v_nodes():
            shutil.rmtree(node.m_path_root)
            drill.check(not node.m_path_root.exists(), f"C1 {node.m_str_name} 数据目录已清空")
        for node in drill.v_nodes():
            # 恢复按节点做：NODE_ID/CLUSTER_ID 必须与备份来源一致（身份错配由 E3/E4 覆盖）。
            res = _admin(["restore", "--input", str(drill.path_backup(node.m_str_name))],
                         node.m_path_root,
                         _identity_env(node, drill.m_map_node, k_cluster_id))
            drill.check(res.returncode == 0, f"C2 {node.m_str_name} 恢复退出 0",
                        f"exit={res.returncode} out={res.stdout.strip()}")
        for node in drill.v_nodes():
            js_manifest, v_problems = _compare_tree(drill.path_backup(node.m_str_name),
                                                    node.m_path_root)
            drill.check(not v_problems,
                        f"C3 {node.m_str_name} 恢复后逐文件大小/SHA-256 与清单一致",
                        f"files={len(js_manifest['files'])} 不符={v_problems[:3]}")

        for node in drill.v_nodes():
            # 离线巡检按服务同一份配置读环境：三节点现场必须带拓扑，否则 membership
            # 会拿单节点默认值比三节点 conf 而误判 drift。
            res = _server_offline(["inspect-state"], node.m_path_root,
                                  _identity_env(node, drill.m_map_node, k_cluster_id))
            js_sections = _sections(res)
            js_membership = js_sections.get("membership", {})
            v_voters = sorted(js_membership.get("voters", []))
            b_ok = (res.returncode == 0
                    and js_sections.get("overall", {}).get("status") == "healthy"
                    and js_sections.get("meta_state", {}).get("status") == "healthy"
                    and js_sections.get("raft_log", {}).get("status") == "healthy"
                    and js_membership.get("status") == "healthy"
                    and js_membership.get("drift") is False
                    and v_voters == sorted(k_nodes))
            drill.check(b_ok, f"C4 {node.m_str_name} 恢复现场 inspect-state 退出 0 且健康",
                        f"exit={res.returncode} "
                        f"overall={js_sections.get('overall', {}).get('status')} "
                        f"drift={js_membership.get('drift')} voters={v_voters}")

        # 约束（不是期望）：离线巡检不导出拓扑时，membership 必然判 drift + 退出 2。
        # 这条负例把"必须带完整集群环境"钉住，避免运维照抄单节点命令得出假异常。
        res_no_topo = _server_offline(["inspect-state"],
                                      drill.m_map_node["node-1"].m_path_root,
                                      b_scrub_cluster=True)
        js_no_topo = _sections(res_no_topo)
        drill.check(res_no_topo.returncode == 2
                    and js_no_topo.get("membership", {}).get("drift") is True
                    and js_no_topo.get("overall", {}).get("status") == "abnormal",
                    "C5 未导出集群拓扑时 inspect-state 判 membership drift（约束）",
                    f"exit={res_no_topo.returncode} "
                    f"drift={js_no_topo.get('membership', {}).get('drift')} "
                    f"overall={js_no_topo.get('overall', {}).get('status')}")

        # 判别性：只恢复一个节点不足以组成多数派——不得就绪、不得有 Leader。
        node_one = drill.m_map_node["node-1"]
        _start(node_one, drill.m_map_node, k_cluster_id)
        tp_deadline = time.monotonic() + 8
        b_single_ready = False
        st_single = -1
        while time.monotonic() < tp_deadline:
            try:
                st_single, _ = _request("GET", node_one.str_endpoint + "/health/ready", timeout=1)
                if st_single == 200:
                    b_single_ready = True
                    break
            except Exception:
                st_single = -1
            time.sleep(0.3)
        drill.check(not b_single_ready and not _leaders([node_one]),
                    "C6 单节点恢复（无多数派）必须不就绪且选不出 Leader",
                    f"ready_status={st_single} leaders={_leaders([node_one])}")

        # ---------------- D 整体启动 + 校验 ----------------
        print("\n== D 三节点整体启动 + 数据核对 ==", flush=True)
        for str_name in ("node-2", "node-3"):
            _start(drill.m_map_node[str_name], drill.m_map_node, k_cluster_id)
        v_ready = [_wait_ready(node) for node in drill.v_nodes()]
        drill.check(all(b_ok for b_ok, _ in v_ready), "D1 三节点全部就绪",
                    ", ".join(f"{n.m_str_name}={d}" for n, (b_ok, d) in
                              zip(drill.v_nodes(), v_ready)))
        v_leader = []
        tp_deadline = time.monotonic() + 30
        while time.monotonic() < tp_deadline:
            v_leader = _leaders(drill.v_nodes())
            if len(v_leader) == 1:
                break
            time.sleep(0.4)
        drill.check(len(v_leader) == 1, "D2 恢复后恰有一个 Leader", f"leader={v_leader}")
        # 恢复耗时判据：从"开始清空"到"三节点就绪且恰一 Leader"的实测墙钟时间
        # （C 段含 8 秒故意等待 C6，那属于判据本身，不是恢复开销）。
        drill.m_js_record.setdefault("timings", {})["restore_to_ready_seconds"] = round(
            time.time() - tp_restore, 2)

        h_auth = {"Authorization": f"Bearer {k_token}"}
        b_read_all = True
        v_read_detail = []
        for node in drill.v_nodes():
            st, by_out = _wait_http_ok(
                lambda node=node: _request(
                    "GET", f"{node.str_endpoint}/v1/blobs/{str_blob}", None, h_auth,
                    b_binary=True))
            b_ok = st == 200 and hashlib.sha256(by_out).hexdigest() == str_blob_sha
            v_read_detail.append(f"{node.m_str_name}={st}")
            b_read_all = b_read_all and b_ok
        drill.check(b_read_all, "D3 三节点读回对象正文 sha256 与停机前一致",
                    ", ".join(v_read_detail))

        st, js_after = _wait_http_ok(lambda: _request(
            "GET", f"{drill.m_map_node['node-1'].str_endpoint}/v1/packages/"
                   f"{js_meta['package_id']}/versions/{js_meta['version']}", None, h_auth))
        js_after_public = _public_version(js_after) if st == 200 else {}
        # 判别性：比对必须落在"有内容"的字段上。state/manifest_digest/清单条目任一为空
        # 就说明响应形状变了（例如仍按 status 取），此时相等只等于"两边都空"。
        b_fields_ok = (js_before.get("state") == "PUBLISHED"
                       and js_after_public.get("state") == "PUBLISHED"
                       and js_before.get("manifest_digest") == js_meta["manifest_digest"]
                       and bool(js_before.get("entries"))
                       and bool(js_after_public.get("entries")))
        drill.check(st == 200 and b_fields_ok and js_after_public == js_before,
                    "D4 版本详情（state/清单摘要/清单条目/时间戳）与停机前逐字段一致",
                    f"http={st} state={js_after_public.get('state')} "
                    f"entries={len(js_after_public.get('entries') or [])} "
                    f"digest={str(js_after_public.get('manifest_digest'))[:16]}…")
        st, js_list = _wait_http_ok(
            lambda: _request("GET",
                             f"{drill.m_map_node['node-1'].str_endpoint}/v1/packages",
                             None, h_auth))
        v_ids = [str(item.get("package_id", "")) for item in js_list.get("items", [])]
        drill.check(st == 200 and js_meta["package_id"] in v_ids,
                    "D5 包列表（元数据索引）包含恢复前的包", f"http={st} total={len(v_ids)}")

        # 刚启动时 follower 可能还在追日志：给一个短窗口收敛，避免把"正在应用"
        # 当成"丢数据"。
        v_lag = []
        map_index_after = {}
        tp_deadline = time.monotonic() + 15
        while time.monotonic() < tp_deadline:
            v_lag = [_gauge(node, "sp_raft_apply_lag") for node in drill.v_nodes()]
            map_index_after = {node.m_str_name: _gauge(node, "sp_raft_applied_index")
                               for node in drill.v_nodes()}
            if all(n_lag == 0 for n_lag in v_lag) and all(
                    n_index is not None for n_index in map_index_after.values()):
                break
            time.sleep(0.4)
        b_index_ok = all(
            map_index_after[str_name] is not None
            and (map_index_before.get(str_name) is None
                 or map_index_after[str_name] >= map_index_before[str_name])
            for str_name in k_nodes)
        drill.check(all(n_lag == 0 for n_lag in v_lag) and b_index_ok,
                    "D6 apply_lag=0 且 applied_index 不低于停机前（变更记录未丢）",
                    f"lag={v_lag} before={map_index_before} after={map_index_after}")

        # ---------------- E 负例（错配必须失败） ----------------
        print("\n== E 判别性负例 ==", flush=True)
        node2 = drill.m_map_node["node-2"]
        _stop(node2)
        _start(node2, drill.m_map_node, k_cluster_id + "-other")
        b_bad_ready = False
        tp_deadline = time.monotonic() + 10
        while time.monotonic() < tp_deadline:
            try:
                st, _ = _request("GET", node2.str_endpoint + "/health/ready", timeout=1)
                if st == 200:
                    b_bad_ready = True
                    break
            except Exception:
                pass
            time.sleep(0.3)
        v_others_ready = [_wait_ready(drill.m_map_node[_n], n_timeout=15)
                          for _n in ("node-1", "node-3")]
        st_blob_other, by_other = _request(
            "GET", f"{drill.m_map_node['node-1'].str_endpoint}/v1/blobs/{str_blob}",
            None, h_auth, b_binary=True)
        drill.check(not b_bad_ready and all(b_ok for b_ok, _ in v_others_ready)
                    and st_blob_other == 200
                    and hashlib.sha256(by_other).hexdigest() == str_blob_sha,
                    "E1 恢复节点用错 CLUSTER_ID：该节点不得就绪，多数派仍可读数据",
                    f"node-2_ready={b_bad_ready} others={v_others_ready} "
                    f"blob_http={st_blob_other}")
        _stop(node2)
        _start(node2, drill.m_map_node, k_cluster_id)
        b_ok, str_detail = _wait_ready(node2, n_timeout=30)
        drill.check(b_ok, "E2 改回正确 CLUSTER_ID 后该节点恢复就绪", str_detail)

        # 判别性：恢复必须核对备份身份。用 node-1 的备份恢复到 node-2 身份，或换一个
        # CLUSTER_ID 恢复，都必须被拒绝并且不留下目标目录——否则同一集群会出现两个
        # 携带同一 Raft 身份的节点（脑裂风险），或把其它集群的数据混进来。
        path_cross = path_root / "restore-cross-node"
        res_cross = _admin(["restore", "--input", str(drill.path_backup("node-1"))],
                           path_cross, {"NODE_ID": "node-2", "CLUSTER_ID": k_cluster_id})
        drill.check(res_cross.returncode == 2 and not path_cross.exists(),
                    "E3 用 node-1 的备份恢复到 node-2 身份必须退出 2 且不建目录",
                    f"exit={res_cross.returncode} stderr={res_cross.stderr.strip()[-70:]}")
        path_cross_cluster = path_root / "restore-cross-cluster"
        res_cross_cluster = _admin(
            ["restore", "--input", str(drill.path_backup("node-2"))], path_cross_cluster,
            {"NODE_ID": "node-2", "CLUSTER_ID": k_cluster_id + "-other"})
        drill.check(res_cross_cluster.returncode == 2 and not path_cross_cluster.exists(),
                    "E4 用其它 CLUSTER_ID 恢复必须退出 2 且不建目录",
                    f"exit={res_cross_cluster.returncode} "
                    f"stderr={res_cross_cluster.stderr.strip()[-70:]}")

        # ---------------- 清理 ----------------
        print("\n== 清理 ==", flush=True)
        for node in drill.v_nodes():
            _stop(node)
        v_left = _procs_using_root(path_root)
        drill.check(not v_left, "F1 演练结束没有残留进程", f"pids={v_left}")
    except _Abort as exc:
        print(f"\n中止后续检查：{exc}", flush=True)
    finally:
        for node in drill.v_nodes():
            try:
                _stop(node)
            except Exception:
                pass
        v_left = _procs_using_root(path_root)
        if v_left:
            print(f"清理残留进程：{v_left}", flush=True)
            for str_pid in v_left:
                try:
                    os.kill(int(str_pid), signal.SIGKILL)
                except OSError:
                    pass

    n_duration = time.time() - tp_start
    drill.m_js_record["duration_seconds"] = round(n_duration, 2)
    print("\n== 演练记录 ==", flush=True)
    print(json.dumps(drill.m_js_record, ensure_ascii=False, indent=2, sort_keys=True),
          flush=True)
    print(f"检查项：{drill.m_n_checks}，失败：{len(drill.m_v_failures)}；"
          f"总耗时 {n_duration:.2f}s", flush=True)
    if not os.environ.get("SP_BACKUP_DRILL_KEEP"):
        shutil.rmtree(path_root, ignore_errors=True)
    else:
        print(f"现场保留：{path_root}", flush=True)
    print(f"\n{'ALL PASS' if not drill.m_v_failures else 'FAILURES: ' + '; '.join(drill.m_v_failures)}",
          flush=True)
    return 1 if drill.m_v_failures else 0


if __name__ == "__main__":
    sys.exit(main())
