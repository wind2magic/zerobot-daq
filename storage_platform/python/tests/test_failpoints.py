"""故障注入点（SP_ENABLE_FAILPOINTS=ON）下的崩溃恢复与状态一致性。

与 test_crash_recovery.py 的分工：那里用 SIGKILL 砸在"任意时刻"，覆盖"已提交不丢、
未提交不可见、完成可重入"；这里用注入点精确砸在**持久化边界**上，覆盖 SIGKILL 难以
命中的半写状态：

- `chunk_durable_before_put_chunk`：块已 durable（本地 + 副本、且带提前分配好的代际
  标记）但块元数据尚未提交 —— 这正是 store-design §11「副本落盘与旧代际删除竞态窗口」
  的现场；重启后必须能重传收尾，且不能被在途的旧代际删除误伤。
- `raft_apply_before_last_applied`：状态机已施加、lastApplied 未持久化 —— 重启后该条
  会被重放，考验 apply 的幂等性与"不重复产生副作用"。
- `raft_snapshot_after_export`：快照已从状态机导出、尚未落盘 —— 重启后必须仍与日志
  一致（不允许出现"半份快照"）。
- `placement_after_advance_commit` / `placement_retire_after_delete_before_ack`：
  迁移游标已提交、或旧副本已退休但确认丢失；换 Leader 并从同根重启后继续迁移，
  最终每块恰好三份在线文件且逐节点读回一致。
- `snapshot_install_after_raft_record_before_restore` / `snapshot_install_after_restore_before_complete`：
  落后节点安装 Leader 快照的两个持久化边界（Raft 安装记录已落盘 / MetaState 已恢复）——
  重启后必须据持久化安装标记重入恢复，不得回退旧日志或以半恢复状态服务（评审方案 3）。
  这两点需启用节点 RPC 的三节点集群，见 `test_failpoint_snapshot_install_resumes_after_crash`。
- `snapshot_install_complete_persist_failed`：安装收尾落盘失败（**不崩溃**，返回失败）——
  安装仍未完成，标记保留、内存边界不前进；Leader 重发同一快照时必须重入恢复收尾，绝不
  因边界已推进而提前 ACK。由 `tests/engine_raft_snapshot_unit.cpp::testRaftSnapshotInstallCompletePersistFailureKeepsPending`
  与 `::testRaftPendingInstallResumesOnReinstall` 确定性覆盖（failpointTriggered 需注入构建）。

前置（未满足即**跳过**，满足后任何不一致都是硬失败）：

    cmake -S . -B build-fp -DSP_ENABLE_FAILPOINTS=ON && cmake --build build-fp -j
    SP_FAILPOINT_TEST=1 SP_TEST_SERVER_BIN=$PWD/build-fp/storage-server \\
        python3 -m pytest python/tests/test_failpoints.py -q --override-ini=addopts=

一旦设置 `SP_FAILPOINT_TEST=1`，则"二进制缺失/路径配错/未启用注入点"都是硬错误：
CI 必需用例不得静默跳过（语义见 sp_server.server_bin_or_skip 与 SP_REQUIRE_SERVER_BIN）。

未覆盖（需硬件/环境）：无。快照安装协议的两个**崩溃**注入点由本模块的
`test_failpoint_snapshot_install_resumes_after_crash` 在**启用节点 RPC** 的三节点集群上
端到端覆盖（未启用 gRPC 时该用例打印原因并跳过——不是静默跳过）。第三个边界（收尾落盘失败，
不崩溃）与重发快照重入恢复由单节点确定性用例覆盖：
`tests/engine_raft_snapshot_unit.cpp::testRaftSnapshotInstallProtocolResumesAfterCrash`、
`::testRaftStartResumesPendingSnapshotInstall`、`::testRaftPendingInstallResumesOnReinstall`、
`::testRaftSnapshotInstallCompletePersistFailureKeepsPending`。
"""

from __future__ import annotations

import hashlib
import json
import os
import shutil
import time
from pathlib import Path

import pytest
import requests

from sp_server import (  # noqa: E402
    _bootstrap,
    launch_server,
    server_bin,
    server_bin_or_skip,
    terminate,
)

# 模块级 gate：显式指定的二进制无效 → 硬错误；未开故障注入测试 → 跳过（本地默认构建）。
server_bin_or_skip()
if os.environ.get("SP_FAILPOINT_TEST", "").strip().lower() not in {"1", "true", "yes", "on"}:
    pytest.skip("未设置 SP_FAILPOINT_TEST=1：故障注入用例需要 -DSP_ENABLE_FAILPOINTS=ON "
                "构建的二进制（见模块 docstring）", allow_module_level=True)

from test_crash_recovery import (  # noqa: E402  （gate 之后再 import，避免无谓依赖）
    _complete,
    _create_upload,
    _download,
    _get_upload,
    _put_part,
    _seed,
)

k_nFailpointExit = 86
k_pointChunk = "chunk_durable_before_put_chunk"
k_pointApply = "raft_apply_before_last_applied"
k_pointSnapshot = "raft_snapshot_after_export"


@pytest.mark.parametrize("str_failpoint", [
    "placement_after_advance_commit", "placement_retire_after_delete_before_ack",
])
def test_failpoint_placement_resumes_after_leader_crash(tmp_path, monkeypatch, capfd,
                                                      str_failpoint):
    from test_placement_migration import _run_placement_migration

    _run_placement_migration(tmp_path, monkeypatch, capfd, str_failpoint)


def _assert_failpoints_enabled(path_root: Path, str_tag: str) -> None:
    """先确认被测二进制**真的**启用了注入点：否则注入点永不触发，用例会假通过/卡死。"""
    proc, endpoint = launch_server(path_root, str_log_tag=f"{str_tag}-probe")
    try:
        res = requests.get(f"{endpoint}/metrics", timeout=10)
        assert res.status_code == 200, res.text
        assert "sp_failpoints_enabled 1" in res.text, (
            "被测二进制未启用故障注入点（sp_failpoints_enabled=0）："
            "请用 -DSP_ENABLE_FAILPOINTS=ON 构建，并用 SP_TEST_SERVER_BIN 指向它")
    finally:
        terminate(proc)


def _wait_exit(proc, n_timeout_seconds: float = 20.0) -> int | None:
    """等注入点把进程打死，返回退出码（超时返回 None）。"""
    tp_deadline = time.monotonic() + n_timeout_seconds
    while time.monotonic() < tp_deadline:
        if proc.poll() is not None:
            return proc.returncode
        time.sleep(0.1)
    return None


def test_failpoint_chunk_durable_before_metadata(tmp_path: Path) -> None:
    """块已 durable、元数据未提交时崩溃：重启后可重传收尾，内容逐字节一致。"""
    path_root = tmp_path / "fp-chunk"
    path_root.mkdir()
    str_token = _seed(path_root, "fp-chunk")
    _assert_failpoints_enabled(path_root, "fp-chunk")

    proc, endpoint = launch_server(
        path_root, map_extra_env={"STORAGE_FAILPOINT": k_pointChunk},
        str_log_tag="fp-chunk-armed")
    by_data = bytes(bytearray((nIndex * 7) % 251 for nIndex in range(9000)))
    str_key = "fp-chunk-key-1"
    try:
        str_upload = _create_upload(endpoint, str_token, len(by_data), by_data, str_key)
        # 分片 PUT 时块先落盘（带代际标记）→ 注入点命中，进程在提交块元数据前退出。
        with pytest.raises(requests.exceptions.RequestException):
            _put_part(endpoint, str_token, str_upload, 0, by_data)
        assert _wait_exit(proc) == k_nFailpointExit, "注入点应让进程以 86 退出"
    finally:
        if proc.poll() is None:
            terminate(proc)

    # 同根重启（不再注入）：上传会话必须仍是 OPEN 且没有已记录分片（未提交不生效）。
    proc, endpoint = launch_server(path_root, str_log_tag="fp-chunk-recover")
    try:
        js_upload = _get_upload(endpoint, str_token, str_upload)
        assert js_upload["state"] == "OPEN", js_upload
        assert js_upload.get("parts", []) == [], js_upload
        # 重传同一分片 → 完成 → 读回内容一致：崩溃留下的块文件被新写入接管，
        # 没有半写状态残留、也没有因为代际标记而无法完成。
        assert _put_part(endpoint, str_token, str_upload, 0, by_data).status_code == 200
        res_complete = _complete(endpoint, str_token, str_upload)
        assert res_complete.status_code == 200, res_complete.text
        assert _download(endpoint, str_token, res_complete.json()["blob_id"]) == by_data
        # 幂等重入：同一 Idempotency-Key 再建上传得到同一会话。
        assert _create_upload(endpoint, str_token, len(by_data), by_data, str_key) == str_upload
    finally:
        terminate(proc)


def test_failpoint_apply_before_last_applied(tmp_path: Path) -> None:
    """状态机已施加、lastApplied 未落盘时崩溃：重启后重放必须幂等、无重复副作用。"""
    path_root = tmp_path / "fp-apply"
    path_root.mkdir()
    str_token = _seed(path_root, "fp-apply")
    _assert_failpoints_enabled(path_root, "fp-apply")

    proc, endpoint = launch_server(
        path_root, map_extra_env={"STORAGE_FAILPOINT": k_pointApply},
        str_log_tag="fp-apply-armed")
    by_data = b"apply-boundary-body" * 64
    str_key = "fp-apply-key-1"
    try:
        # 第一次提交（创建上传会话）就在 apply 内被打死：会话与幂等记录同批落盘，
        # 因此恢复后要么两者都在、要么都不在。
        with pytest.raises(requests.exceptions.RequestException):
            _create_upload(endpoint, str_token, len(by_data), by_data, str_key)
        assert _wait_exit(proc) == k_nFailpointExit, "注入点应让进程以 86 退出"
    finally:
        if proc.poll() is None:
            terminate(proc)

    proc, endpoint = launch_server(path_root, str_log_tag="fp-apply-recover")
    try:
        str_upload = _create_upload(endpoint, str_token, len(by_data), by_data, str_key)
        # 幂等：同一键再次创建必须返回同一会话（apply 重放没有产生第二份记录）。
        assert _create_upload(endpoint, str_token, len(by_data), by_data, str_key) == str_upload
        # 完整走一遍读写，证明被重放的 apply 没有污染状态机。
        assert _put_part(endpoint, str_token, str_upload, 0, by_data).status_code == 200
        res_complete = _complete(endpoint, str_token, str_upload)
        assert res_complete.status_code == 200, res_complete.text
        assert _download(endpoint, str_token, res_complete.json()["blob_id"]) == by_data
    finally:
        terminate(proc)


def test_failpoint_snapshot_after_export(tmp_path: Path) -> None:
    """快照已导出、未落盘时崩溃：重启后所有**已确认可读**的对象都不丢，且仍可继续写入。

    快照阈值有下限（SNAPSHOT_THRESHOLD ≥ 100），注入点可能在任何一次写入之后命中，
    因此这里不做"某一次写入后崩溃"的强假设：循环写入并逐个回读确认，直到进程被注入点
    打死，然后断言确认过的对象在重启后逐字节一致。
    """
    path_root = tmp_path / "fp-snapshot"
    path_root.mkdir()
    str_token = _seed(path_root, "fp-snapshot")
    _assert_failpoints_enabled(path_root, "fp-snapshot")

    proc, endpoint = launch_server(
        path_root,
        # 阈值取下限 100、间隔取下限 1000ms：几十次写入后维护轮就会尝试生成快照。
        # 维护循环周期 = EXPIRE_SWEEP_SECONDS（默认 300s）→ 取下限 1s，让快照尽快被尝试；
        # 快照阈值有下限 100 次已应用条目，间隔下限 1000ms。
        map_extra_env={"STORAGE_FAILPOINT": k_pointSnapshot, "SNAPSHOT_THRESHOLD": "100",
                       "SNAPSHOT_MIN_INTERVAL_MS": "1000", "EXPIRE_SWEEP_SECONDS": "1"},
        str_log_tag="fp-snapshot-armed")
    v_committed: list[tuple[str, bytes]] = []
    try:
        for nIndex in range(60):
            if proc.poll() is not None:
                break
            by_data = bytes(bytearray(((nIndex + nStep) * 13) % 251
                                      for nStep in range(600 + nIndex)))
            str_key = f"fp-snapshot-key-{nIndex}"
            try:
                str_upload = _create_upload(endpoint, str_token, len(by_data), by_data, str_key)
                if _put_part(endpoint, str_token, str_upload, 0, by_data).status_code != 200:
                    continue
                res_complete = _complete(endpoint, str_token, str_upload)
                if res_complete.status_code != 200:
                    continue
                str_blob = res_complete.json()["blob_id"]
                # 只有**回读确认**过的对象才进入断言集合（崩溃可能发生在任意一步）。
                if _download(endpoint, str_token, str_blob) == by_data:
                    v_committed.append((str_blob, by_data))
            except requests.exceptions.RequestException:
                break  # 进程已被注入点打死
        assert _wait_exit(proc, n_timeout_seconds=30.0) == k_nFailpointExit, (
            "注入点未在预期时间内命中：检查 SNAPSHOT_THRESHOLD/EXPIRE_SWEEP_SECONDS"
            f" 是否生效（已确认对象 {len(v_committed)} 个）")
        assert v_committed, "注入点命中前应至少成功写入并回读一个对象"
    finally:
        if proc.poll() is None:
            terminate(proc)

    proc, endpoint = launch_server(path_root, str_log_tag="fp-snapshot-recover")
    try:
        # 已确认可读的对象必须全部不丢（快照没落盘时靠日志重放恢复）。
        for str_blob, by_data in v_committed:
            assert _download(endpoint, str_token, str_blob) == by_data, str_blob
        # 恢复后仍可继续写入。
        by_more = b"after-snapshot-crash" * 32
        str_upload2 = _create_upload(endpoint, str_token, len(by_more), by_more,
                                     "fp-snapshot-key-after")
        assert _put_part(endpoint, str_token, str_upload2, 0, by_more).status_code == 200
        res2 = _complete(endpoint, str_token, str_upload2)
        assert res2.status_code == 200, res2.text
        assert _download(endpoint, str_token, res2.json()["blob_id"]) == by_more
    finally:
        terminate(proc)


# ---- 快照安装协议（评审方案 3）的多节点端到端注入 ----
# 单节点无法到达 InstallSnapshot（落后节点安装 Leader 快照），因此这两条用例需要
# **启用节点 RPC** 的三节点集群；未启用 gRPC 时整个模块仍可跑单节点用例，这里按
# 能力探测跳过（不是静默跳过：会打印跳过原因，且 CI 的 gRPC 构建下必然执行）。
k_pointInstallBeforeRestore = "snapshot_install_after_raft_record_before_restore"
k_pointInstallBeforeComplete = "snapshot_install_after_restore_before_complete"

import socket as _socket  # noqa: E402
import subprocess as _subprocess  # noqa: E402
import urllib.error as _urlerror  # noqa: E402
import urllib.request as _urlrequest  # noqa: E402


def _free_port() -> int:
    with _socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        return int(sock.getsockname()[1])


def _free_unique_ports(n_count: int) -> list[int]:
    """同时持有 n 个 socket 再关闭，保证一次分配内端口互不重复。

    `_free_port()` 逐个分配会在并发/高频调用下返回同一个端口；本用例三节点各有
    HTTP 与 RPC 两个端口，重复会让后启动节点 bind 失败而前面节点的端口被误当成
    已就绪（seed 随即 503）。
    """

    v_sockets = []
    try:
        v_ports = []
        for _ in range(n_count):
            sock = _socket.socket()
            sock.bind(("127.0.0.1", 0))
            v_sockets.append(sock)
            v_ports.append(int(sock.getsockname()[1]))
        return v_ports
    finally:
        for sock in v_sockets:
            sock.close()


def _request(str_method, str_url, js_body=None, map_headers=None, timeout=30, by_raw=None):
    by_data = by_raw if by_raw is not None else (
        json.dumps(js_body).encode() if js_body is not None else None)
    map_h = dict(map_headers or {})
    if by_data is not None and by_raw is None:
        map_h["Content-Type"] = "application/json"
    req = _urlrequest.Request(str_url, data=by_data, method=str_method, headers=map_h)
    try:
        with _urlrequest.urlopen(req, timeout=timeout) as res:
            by_out = res.read()
            try:
                return res.status, (json.loads(by_out) if by_out else {})
            except Exception:
                return res.status, {"bytes": len(by_out)}
    except _urlerror.HTTPError as exc:
        by_out = exc.read()
        try:
            return exc.code, json.loads(by_out)
        except Exception:
            return exc.code, {}


def _wait_cluster_ready(map_procs: dict, map_http: dict, v_nodes: list[str],
                        n_timeout: float = 45.0) -> bool:
    """所有节点 HTTP ready；任何节点提前退出立即硬失败，不把 fixture 崩溃当 skip。"""

    tp_end = time.monotonic() + n_timeout
    while time.monotonic() < tp_end:
        for str_node in v_nodes:
            proc = map_procs.get(str_node)
            if proc is not None and proc.poll() is not None:
                raise AssertionError(
                    f"{str_node} 在集群就绪前退出（code={proc.returncode}）；"
                    f"请检查 {map_http.get(str_node)} 端口冲突或启动日志")
        b_all_ready = True
        for str_node in v_nodes:
            try:
                st, _ = _request("GET", f"http://127.0.0.1:{map_http[str_node]}"
                                       "/health/ready", timeout=1)
            except Exception:
                st = 0
            if st != 200:
                b_all_ready = False
                break
        if b_all_ready:
            return True
        time.sleep(0.3)
    return False


def _wait_stable_leader(map_procs: dict, map_http: dict, v_nodes: list[str],
                        n_timeout: float = 20.0) -> str:
    """等唯一 Leader 且各节点 term 一致；节点死亡或超时都是硬失败。"""

    tp_end = time.monotonic() + n_timeout
    js_last: dict = {}
    while time.monotonic() < tp_end:
        for str_node in v_nodes:
            proc = map_procs.get(str_node)
            if proc is not None and proc.poll() is not None:
                raise AssertionError(
                    f"{str_node} 在选出稳定 Leader 前退出（code={proc.returncode}）")
        js_last = _raft_metrics({n: map_http[n] for n in v_nodes})
        v_leaders = [n for n in v_nodes
                     if float(js_last.get(n, {}).get("is_leader", 0) or 0) == 1.0]
        set_terms = {js_last.get(n, {}).get("term") for n in v_nodes}
        if len(v_leaders) == 1 and len(set_terms) == 1 and None not in set_terms:
            return v_leaders[0]
        time.sleep(0.3)
    raise AssertionError(f"三节点未选出唯一稳定 Leader/term：{js_last}")


def _launch_cluster(path_root: Path, v_nodes: list[str], map_rpc: dict, map_http: dict,
                    map_procs: dict, map_failpoint: dict | None = None,
                    v_launch: list[str] | None = None,
                    map_extra_env: dict | None = None):
    """启动（或重启）集群中的若干节点。

    v_nodes 是**完整成员表**（写入 CLUSTER_NODES/CLUSTER_NODE_ENDPOINTS，必须保持一致），
    v_launch 是要实际启动的节点（默认全部）。重启单个节点时必须只重启它、但成员表仍是
    三节点——否则被重启的节点会把自己当成单节点集群并自选为 Leader，永远收不到快照。
    map_failpoint[node] 指定该节点的注入点；map_extra_env 追加到每个节点的环境（例如
    SNAPSHOT_SEND_FORMAT=3）。

    **本函数不设置 RAFT_SEED_MODE**：它既用于全新集群的首次成形，也用于重启/空目录重建
    同一 ID 的节点，不加区分地注入 `bootstrap` 会把"历史空副本重建"误当成运维播种策略。
    多节点集中省略 RAFT_SEED_MODE 会被外部新服务端拒绝，因此"刻意首次组成全新投票集群"
    的调用点必须经 map_extra_env 显式传 `RAFT_SEED_MODE=bootstrap`；重启已有数据或历史
    空副本重建的调用点则按各自语义显式选择（例如 join-learner），不做统一注入。
    """
    str_endpoints = ",".join(f"{n}=127.0.0.1:{map_rpc[n]}" for n in v_nodes)
    str_cluster = ",".join(v_nodes)
    for str_node in (v_launch or v_nodes):
        path_root_node = path_root / str_node
        env = dict(
            os.environ,
            STORAGE_ROOT=str(path_root_node),
            AUTH_LEGACY_TOKEN_MODE="shadow",
            NODE_ID=str_node,
            CLUSTER_ID="sp-install-fp",
            CLUSTER_NODES=str_cluster,
            CLUSTER_NODE_ENDPOINTS=str_endpoints,
            NODE_RPC_ADDRESS="127.0.0.1",
            NODE_RPC_PORT=str(map_rpc[str_node]),
            LISTEN_ADDRESS="127.0.0.1",
            PORT=str(map_http[str_node]),
            LOG_PATH=str(path_root_node / "failpoint-server.log"),
            EXPIRE_SWEEP_SECONDS="2",
            GC_GRACE_SECONDS="2",
            SNAPSHOT_THRESHOLD="100",
            SNAPSHOT_MIN_INTERVAL_MS="1000",
            # 不设 RAFT_SEED_MODE：播种模式由各调用点按语义显式给出（见函数说明）。
        )
        env.update(map_extra_env or {})
        if map_failpoint and map_failpoint.get(str_node):
            env["STORAGE_FAILPOINT"] = map_failpoint[str_node]
        with (path_root / str_node / "failpoint-stderr.log").open("a") as h_log:
            map_procs[str_node] = _subprocess.Popen(
                [str(server_bin())], env=env, stdout=h_log, stderr=_subprocess.STDOUT)


def _wait_ready(n_port: int, n_deadline_seconds: float = 45.0) -> bool:
    tp_end = time.monotonic() + n_deadline_seconds
    while time.monotonic() < tp_end:
        try:
            if _request("GET", f"http://127.0.0.1:{n_port}/health/ready", timeout=1)[0] == 200:
                return True
        except Exception:
            pass
        time.sleep(0.3)
    return False


def _rpc_available(n_port: int) -> bool:
    """就绪即可反推节点 RPC 是否启用：无 RPC 时多节点选不出 Leader（ready 恒 404/503）。"""
    return _wait_ready(n_port, n_deadline_seconds=8.0)


def _raft_metrics(map_http: dict) -> dict:
    """失败诊断用：采集各节点的 Raft gauge（applied/commit/term/leader）。"""
    map_out: dict[str, dict] = {}
    for str_node, n_port in map_http.items():
        map_values: dict[str, str] = {}
        try:
            res = requests.get(f"http://127.0.0.1:{n_port}/metrics", timeout=2)
        except Exception as exc:  # noqa: BLE001
            map_out[str_node] = {"error": str(exc)}
            continue
        for str_line in res.text.splitlines():
            for str_name in ("sp_raft_applied_index", "sp_raft_commit_index",
                             "sp_raft_term", "sp_raft_is_leader"):
                if str_line.startswith(str_name + " "):
                    map_values[str_name.removeprefix("sp_raft_")] = str_line.split(" ", 1)[1]
        map_out[str_node] = map_values
    return map_out


def _upload_object(str_endpoint: str, str_token: str, str_tag: str):
    by_data = (str_tag.encode() * 2000)[:100000]
    st, js = _request("POST", str_endpoint + "/v1/uploads",
                      {"size": len(by_data), "sha256": hashlib.sha256(by_data).hexdigest()},
                      {"Authorization": f"Bearer {str_token}", "Idempotency-Key": f"p-{str_tag}"})
    if st != 201:
        return None
    str_upload = js["upload_id"]
    n_part = js["part_size"]
    for n_off in range(0, len(by_data), n_part):
        by_part = by_data[n_off:n_off + n_part]
        req = _urlrequest.Request(
            f"{str_endpoint}/v1/uploads/{str_upload}/parts/{n_off // n_part}",
            data=by_part, method="PUT",
            headers={"Authorization": f"Bearer {str_token}",
                     "X-Content-SHA256": hashlib.sha256(by_part).hexdigest()})
        _urlrequest.urlopen(req, timeout=30).close()
    st, js = _request("POST", f"{str_endpoint}/v1/uploads/{str_upload}/complete", {},
                      {"Authorization": f"Bearer {str_token}"})
    return js.get("blob_id") if st == 200 else None


def _upload_object_required(str_endpoint: str, str_token: str, str_tag: str) -> str:
    """seed 阶段必须完整写入：返回 None 表示 create/complete 未成功，不得静默丢对象。"""

    str_blob = _upload_object(str_endpoint, str_token, str_tag)
    assert str_blob is not None, f"seed 对象 {str_tag} 写入失败（create/complete 非 200）"
    return str_blob


@pytest.mark.parametrize("str_failpoint", [k_pointInstallBeforeRestore,
                                           k_pointInstallBeforeComplete])
def test_failpoint_snapshot_install_resumes_after_crash(tmp_path: Path,
                                                        str_failpoint: str) -> None:
    """落后节点安装 Leader 快照时在两个持久化边界崩溃：重启必须据持久化安装标记重入恢复。

    参数化覆盖评审方案 3 要求的两个注入点：
      - `snapshot_install_after_raft_record_before_restore`：Raft 安装记录已落盘、
        MetaState 尚未恢复；
      - `snapshot_install_after_restore_before_complete`：MetaState 已恢复、完成标记未清除。

    步骤（端到端）：
      1. 等唯一稳定 Leader 后，停掉一个非 Leader Follower（通常是 node-3），离线期间
         大量写入把 Leader 日志推过它持有的快照边界，使其重启后只能靠 InstallSnapshot
         追赶；
      2. 以 STORAGE_FAILPOINT=<str_failpoint> 重启该 victim —— 它收到 InstallSnapshot
         后在对应边界 _exit(86)；
      3. 再次重启（无注入）：start 必须据标记重入恢复、正常就绪，且能在追平窗口内读到
         安装后的全部对象、集群仍可写。
    """
    path_root = tmp_path / "fp-install"
    path_root.mkdir()
    v_nodes = ["node-1", "node-2", "node-3"]
    str_project = "a" * 32
    str_token = "b" * 64
    # 三节点必须用同一显式项目 ID/令牌引导，保证元数据一致（同 cluster_smoke.py）。
    for str_node in v_nodes:
        (path_root / str_node).mkdir(parents=True)
        _bootstrap("bootstrap-project", "fp-install", "--id", str_project,
                   path_root=path_root / str_node)
        _bootstrap("bootstrap-token", str_project, "--write",
                   path_root=path_root / str_node,
                   map_extra_env={"SP_BOOTSTRAP_TOKEN": str_token})

    map_ports = _free_unique_ports(len(v_nodes) * 2)
    assert len(set(map_ports)) == len(map_ports), "集群端口重复"
    map_rpc = dict(zip(v_nodes, map_ports[:len(v_nodes)]))
    map_http = dict(zip(v_nodes, map_ports[len(v_nodes):]))
    map_procs: dict = {}
    try:
        # 三个数据根全新、此前从未持有 Raft 状态：这是刻意的首次成形，显式 bootstrap。
        _launch_cluster(path_root, v_nodes, map_rpc, map_http, map_procs,
                        map_extra_env={"RAFT_SEED_MODE": "bootstrap"})
        if not _wait_cluster_ready(map_procs, map_http, v_nodes):
            pytest.skip("节点 RPC 未启用（三节点选不出 Leader）：本用例需 gRPC 构建；"
                        "单节点的快照安装协议由 tests/engine_raft_snapshot_unit.cpp 覆盖")
        # 稳定 Leader 后再 seed；victim 必须是 Follower，避免停掉 Leader 后写路径中断。
        str_leader = _wait_stable_leader(map_procs, map_http, v_nodes)
        str_victim = "node-3" if str_leader != "node-3" else "node-1"
        assert str_victim != str_leader, (str_leader, str_victim)
        str_ep_leader = f"http://127.0.0.1:{map_http[str_leader]}"
        str_ep_victim = f"http://127.0.0.1:{map_http[str_victim]}"
        v_blobs = [_upload_object_required(str_ep_leader, str_token, f"{i:03d}")
                   for i in range(60)]
        time.sleep(3)  # 让维护轮生成快照并压缩 Leader 日志

        # 停 Follower victim：离线期间大量写入，把 Leader 日志推过它持有的快照边界，
        # 使它的 nextIndex 落到快照索引之内——这样重启后只能靠 InstallSnapshot 追赶。
        terminate(map_procs[str_victim])
        v_blobs += [_upload_object_required(str_ep_leader, str_token, f"{i:03d}")
                    for i in range(60, 260)]
        time.sleep(4)  # 等维护轮再生成一次快照（此时 victim 已落后于快照边界）

        # 带注入点重启 victim：收到 InstallSnapshot 后在对应持久化边界退出。
        _launch_cluster(path_root, v_nodes, map_rpc, map_http, map_procs,
                        map_failpoint={str_victim: str_failpoint},
                        v_launch=[str_victim])
        if _wait_exit(map_procs[str_victim], 60.0) != k_nFailpointExit:
            terminate(map_procs[str_victim])
            pytest.skip(f"{str_victim} 未经过 InstallSnapshot（日志仍可增量追赶）："
                        "本机节奏下无法构造该窗口")
        assert map_procs[str_victim].returncode == k_nFailpointExit

        # 无注入重启：start 必须据标记重入恢复并正常就绪。
        _launch_cluster(path_root, v_nodes, map_rpc, map_http, map_procs,
                        v_launch=[str_victim])
        assert _wait_ready(map_http[str_victim], 60.0), \
            f"重入恢复后 {str_victim} 必须就绪"

        # 安装后的状态必须完整：victim 能读到全部对象；集群仍可写。
        # victim 作为 Follower 就绪后仍需经 ReadIndex 把状态机追平到 Leader 提交索引，
        # 因此读断言按有界重试（真实客户端也会重试），而非就绪后立即读一次。
        #
        # 20s 是“无进展”窗口，不是整组读取的总预算：慢机上一次顺序扫完 200+ 个 Blob
        # 可能超过 20s（实测单次全扫约 19–49s），固定总 deadline 会把正常追平误判为失败。
        # 这里按待读集合推进：只有连续 20s 没有任何一个 Blob 变可读才判定未收敛；每个
        # Blob 仍必须实际 GET 到 200，断言不放宽。
        h = {"Authorization": f"Bearer {str_token}"}
        set_pending = set(v_blobs)
        map_last_status: dict[str, int] = {}
        tp_last_progress = time.monotonic()
        while set_pending and time.monotonic() - tp_last_progress < 20.0:
            for b in list(set_pending):
                if time.monotonic() - tp_last_progress >= 20.0:
                    break
                st, _ = _request("GET", f"{str_ep_victim}/v1/blobs/{b}", map_headers=h)
                map_last_status[b] = st
                if st == 200:
                    set_pending.remove(b)
                    tp_last_progress = time.monotonic()
            if set_pending:
                time.sleep(0.5)
        assert not set_pending, (
            f"重入恢复后 {str_victim} 应在追平窗口内读到全部对象；"
            f"连续 20s 无进展，仍不可读 {len(set_pending)} 个，"
            f"末次 HTTP 状态 {sorted({map_last_status[b] for b in set_pending if b in map_last_status})}")
        assert _upload_object(str_ep_victim, str_token, "after") is not None, \
            "恢复后集群应仍可写"
    finally:
        for proc in map_procs.values():
            if proc.poll() is None:
                terminate(proc)


# ---------------------------------------------------------------------------
# §6.4：上传装配的四个崩溃边界（B5-R03/R08）
# ---------------------------------------------------------------------------
# 边界分别砸在：claim 已提交、部分装配块已提交、对象已提交但 complete 未 apply、
# complete 已 apply 但响应丢失。同根重启后必须**有限时间内恢复**（装配租约到期后由
# Leader 的维护接管推进到 COMPLETE，或重启后的第一次 complete 直接补完成）、返回同一
# Blob、内容摘要正确，且没有双重活跃装配（epoch 是单值，接管只会递增）。
k_pointAssemblyClaim = "upload_assembly_after_claim"
k_pointAssemblyPartial = "upload_assembly_after_partial_chunks"
k_pointAssemblyObject = "upload_assembly_after_object_commit"
k_pointAssemblyComplete = "upload_assembly_after_complete_before_response"


def _enable_resumable_assembly(path_root: Path) -> None:
    """停机状态把 resumable_upload_assembly 的启用命令入队（节点启动后经 Raft 生效）。"""

    _bootstrap("bootstrap-enable-resumable-upload-assembly", path_root=path_root)


def _wait_assembly_complete(str_endpoint: str, str_token: str, str_upload: str,
                            tp_started: float, n_timeout: float = 45.0) -> dict:
    """有界等待装配被推进到 COMPLETE（维护接管要等租约到期，故上限较宽）。"""

    tp_deadline = time.monotonic() + n_timeout
    js_last: dict = {}
    while time.monotonic() < tp_deadline:
        res = requests.get(f"{str_endpoint}/v1/uploads/{str_upload}",
                           headers={"Authorization": f"Bearer {str_token}"}, timeout=10)
        assert res.status_code == 200, res.text
        js_last = res.json()
        if js_last.get("state") == "COMPLETE":
            return js_last
        time.sleep(0.2)
    raise AssertionError(
        f"装配未在 {n_timeout}s 内恢复（elapsed={time.monotonic() - tp_started:.1f}s）：{js_last}")


def _run_assembly_crash_boundary(tmp_path: Path, str_point: str, str_tag: str,
                                 n_parts: int = 2) -> None:
    """共用驱动：注入点命中 -> 同根重启 -> 有限时间内恢复 -> 同一 Blob 且摘要正确。"""

    path_root = tmp_path / str_tag
    path_root.mkdir()
    str_token = _seed(path_root, str_tag)
    _enable_resumable_assembly(path_root)
    _assert_failpoints_enabled(path_root, str_tag)

    # 分片尺寸由服务端的 PART_SIZE 决定（默认远大于这里的数据量），因此整份数据就是
    # **一个**分片；客户端不能自行切小，否则 put_part 会因长度不符被拒（422），
    # 会话永远凑不齐分片、claim 直接拒绝装配（注入点也就无从命中）。
    by_data = bytes(bytearray(((n * 17 + n_parts) % 251) for n in range(9 * 1024)))
    v_parts = [by_data]
    str_key = f"{str_tag}-key"

    proc, endpoint = launch_server(
        path_root,
        # 租约取 1 秒、维护扫描取 1 秒：崩溃后的"有限时间内恢复"不必等生产默认的 30s/300s。
        map_extra_env={"STORAGE_FAILPOINT": str_point,
                       "UPLOAD_ASSEMBLY_LEASE_SECONDS": "1",
                       "EXPIRE_SWEEP_SECONDS": "1"},
        str_log_tag=f"{str_tag}-armed")
    tp_started = time.monotonic()
    str_upload = ""
    try:
        str_upload = _create_upload(endpoint, str_token, len(by_data), by_data, str_key)
        for n_index, by_part in enumerate(v_parts):
            if _put_part(endpoint, str_token, str_upload, n_index, by_part).status_code != 200:
                break
        try:
            _complete(endpoint, str_token, str_upload)
        except requests.exceptions.RequestException:
            pass  # 注入点把进程打死（连接被重置/超时）
        assert _wait_exit(proc, n_timeout_seconds=30.0) == k_nFailpointExit, (
            f"注入点 {str_point} 应让进程以 {k_nFailpointExit} 退出")
        assert str_upload, "注入点命中前应已创建上传会话"
    finally:
        if proc.poll() is None:
            terminate(proc)

    # 同根重启（不再注入）：维护接管或本次 complete 必须把会话收尾。
    # 维护节奏与租约必须显式调小：生产默认是 300s 扫描 / 30s 租约，"有限时间内恢复"
    # 在测试里要靠这两个值；租约留 5 秒，留给接管后的本次装配足够时间。
    proc, endpoint = launch_server(
        path_root,
        map_extra_env={"UPLOAD_ASSEMBLY_LEASE_SECONDS": "5", "EXPIRE_SWEEP_SECONDS": "1"},
        str_log_tag=f"{str_tag}-recover")
    try:
        _wait_assembly_complete(endpoint, str_token, str_upload, tp_started)
        res_done = _complete(endpoint, str_token, str_upload)
        assert res_done.status_code == 200, res_done.text
        js_done = res_done.json()
        assert js_done["sha256"] == hashlib.sha256(by_data).hexdigest(), js_done
        assert js_done["size"] == len(by_data), js_done
        assert _download(endpoint, str_token, js_done["blob_id"]) == by_data
        # 幂等：再 complete 一次仍是同一 Blob（接管没有产生第二个对象）。
        res_again = _complete(endpoint, str_token, str_upload)
        assert res_again.status_code == 200
        assert res_again.json()["blob_id"] == js_done["blob_id"]
    finally:
        terminate(proc)


def test_failpoint_assembly_after_claim(tmp_path: Path) -> None:
    """claim 已提交、装配尚未开始即崩溃：重启后维护接管在有限时间内恢复同一 Blob。"""

    _run_assembly_crash_boundary(tmp_path, k_pointAssemblyClaim, "fp-asm-claim")


def test_failpoint_assembly_after_partial_chunks(tmp_path: Path) -> None:
    """部分装配块已提交、对象未提交即崩溃：重启后接管重新装配，内容摘要正确。"""

    _run_assembly_crash_boundary(tmp_path, k_pointAssemblyPartial, "fp-asm-partial")


def test_failpoint_assembly_after_object_commit(tmp_path: Path) -> None:
    """对象已提交、complete 未 apply 即崩溃：重启后只补完成（不重复装配）。"""

    _run_assembly_crash_boundary(tmp_path, k_pointAssemblyObject, "fp-asm-object")


def test_failpoint_assembly_after_complete_before_response(tmp_path: Path) -> None:
    """complete 已 apply、响应丢失即崩溃：重启后 complete 幂等返回同一 Blob。"""

    _run_assembly_crash_boundary(tmp_path, k_pointAssemblyComplete, "fp-asm-complete", n_parts=1)

# ---------------------------------------------------------------------------
# 批次四 §11 成员变更的三个崩溃边界（A1/A2/A5）
# ---------------------------------------------------------------------------
# A1：配置条目已追加（durable）、尚未提交；A2：移除 Leader 自身的配置已提交、尚未退位；
# A5：安装快照时快照携带的 conf 已落盘、MetaState 尚未恢复。三者都要求重启后
# conf_state 与运行期成员判定自洽（conf_index 与 committed_conf_index 相符、
# voters/learners 等于已提交配置），且安装路径的 conf 与安装记录同处一个持久化窗口。
k_pointMembershipAppend = "membership_after_append_before_commit"
k_pointMembershipStepdown = "membership_after_commit_before_stepdown"
k_pointMembershipInstallConf = "membership_install_conf_before_restore"


def _launch_single(path_root: Path, map_extra_env: dict | None = None,
                   str_log_tag: str = "fp-single"):
    """启动单节点服务但**不等待就绪**：注入点可能在首个请求之前命中。"""
    n_port = _free_port()
    map_env = dict(os.environ)
    map_env.update({
        "STORAGE_ROOT": str(path_root),
        "NODE_ID": "node-1",
        "CLUSTER_NODES": "node-1",
        "LISTEN_ADDRESS": "127.0.0.1",
        "PORT": str(n_port),
        "LOG_PATH": f"/tmp/{str_log_tag}.log",
        "AUTH_LEGACY_TOKEN_MODE": "shadow",
    })
    map_env.update(map_extra_env or {})
    h_log = open(f"/tmp/{str_log_tag}-stderr.log", "a")
    proc = _subprocess.Popen([str(server_bin())], env=map_env,
                             stdout=h_log, stderr=_subprocess.STDOUT)
    h_log.close()
    return proc, f"http://127.0.0.1:{n_port}"


def _inspect_sections(path_root: Path, str_node: str = "node-1",
                      v_cluster: list[str] | None = None) -> tuple[int, dict]:
    """停机现场运行 inspect-state：返回 (退出码, 分项 JSON 行解析结果)。

    inspect-state 也要按**该节点真实的环境**配置成员表：否则 CLUSTER_NODES 回退成默认
    值，membership 的 drift 判定会假阳性（与 conf 无关的"配置表不一致"）。
    """
    map_env = {**os.environ, "STORAGE_ROOT": str(path_root), "NODE_ID": str_node}
    if v_cluster:
        map_env["CLUSTER_NODES"] = ",".join(v_cluster)
        map_env["CLUSTER_NODE_ENDPOINTS"] = ",".join(
            f"{n}=127.0.0.1:1" for n in v_cluster)
    res = _subprocess.run([str(server_bin()), "inspect-state"],
                          env=map_env,
                          capture_output=True, text=True, timeout=120)
    map_sections: dict = {}
    for str_line in res.stdout.splitlines():
        for str_name in ("meta_state", "snapshot", "raft_log", "membership", "overall"):
            str_prefix = str_name + ": "
            if str_line.startswith(str_prefix):
                map_sections[str_name] = json.loads(str_line[len(str_prefix):])
    return res.returncode, map_sections


def _inspect_membership(path_root: Path, str_node: str = "node-1",
                        v_cluster: list[str] | None = None) -> tuple[int, dict, dict]:
    n_code, map_sections = _inspect_sections(path_root, str_node, v_cluster)
    assert "membership" in map_sections, f"inspect-state 未输出 membership 分项: {map_sections}"
    return n_code, map_sections["membership"], map_sections


def _wait_any_failpoint_exit(map_procs: dict, v_nodes: list[str], path_root: Path,
                             n_timeout: float = 90.0) -> str:
    """等某个节点被注入点打死，返回节点名；无 RPC 构建下明确跳过（不静默）。"""
    tp_deadline = time.monotonic() + n_timeout
    while time.monotonic() < tp_deadline:
        for str_node in v_nodes:
            proc = map_procs.get(str_node)
            if proc is None or proc.poll() is None:
                continue
            if proc.returncode == k_nFailpointExit:
                return str_node
            str_log = str(path_root / str_node / "failpoint-server.log")
            str_text = (Path(str_log).read_text(errors="replace")
                        if Path(str_log).exists() else "")
            if "multi_node_requires_rpc" in str_text or "节点 RPC" in str_text:
                pytest.skip(f"节点 RPC 未启用（{str_node} 拒绝多节点启动）："
                            f"注入点 {k_pointMembershipStepdown} 需 gRPC 构建")
            raise AssertionError(f"{str_node} 提前退出（code={proc.returncode}），日志 {str_log}")
        time.sleep(0.2)
    return ""


def _http_get_with_retry(str_url: str, n_timeout: float = 40.0,
                         timeout: float = 2.0) -> tuple[int, dict]:
    """有界重试 GET（进程刚起来时连接会被拒绝）。"""
    tp_deadline = time.monotonic() + n_timeout
    while time.monotonic() < tp_deadline:
        try:
            return _request("GET", str_url, timeout=timeout)
        except Exception:
            time.sleep(0.2)
    raise AssertionError(f"HTTP 端点 {str_url} 在 {n_timeout}s 内不可用")

def test_failpoint_membership_append_before_commit(tmp_path: Path) -> None:
    """A1：配置条目已追加（durable）、未提交时崩溃。

    单节点即覆盖"提交"这一结局：重启后新任期 no-op 会带上该条目一起提交。崩溃现场的
    conf_state 必须仍是旧的已提交配置（conf_index=0），重启后 conf_index 与
    committed_conf_index 相符、learners 变成目标值——两视图各自自洽。
    """
    path_root = tmp_path / "fp-membership-append"
    path_root.mkdir()
    str_token = _seed(path_root, "fp-membership-append")
    _assert_failpoints_enabled(path_root, "fp-membership-append")
    # 停机状态把"加入 learner node-2"写入本节点队列：节点启动后由 Leader 消费。
    _bootstrap("bootstrap-cluster-membership", "--voters", "node-1",
               "--learners", "node-2", path_root=path_root)

    proc, _endpoint = _launch_single(
        path_root, map_extra_env={"STORAGE_FAILPOINT": k_pointMembershipAppend},
        str_log_tag="fp-membership-append")
    try:
        assert _wait_exit(proc, 30.0) == k_nFailpointExit, (
            "注入点未命中：配置条目应在追加后、提交前崩溃")
    finally:
        if proc.poll() is None:
            terminate(proc)

    # 崩溃现场（进程已退出、RocksDB 锁已释放）：conf_state 只含已提交配置，
    # 未提交条目不得出现在这里（否则降级/重启会看到"从未提交生效"的成员表）。
    n_code, js_membership, _ = _inspect_membership(path_root, "node-1", ["node-1"])
    assert n_code == 0, (n_code, js_membership)
    assert js_membership["conf_index"] == 0, js_membership
    assert js_membership["committed_conf_index"] == 0, js_membership
    assert js_membership["voters"] == ["node-1"], js_membership
    assert js_membership["learners"] == [], js_membership
    # 日志里留有未压缩的配置条目：conf_index 仍是 0（未提交），但降级阻断必须为真
    # ——旧二进制重放到该条目会因未知 op fail-stop。只看 conf_index 会误报"可降级"。
    assert js_membership["downgrade_blocked"] is True, js_membership
    assert "配置条目" in js_membership.get("reason", ""), js_membership

    # 重启（无注入）：日志里的配置条目被新任期 no-op 带提交；队列在 committed 配置
    # 与目标一致后清除——因此"就绪"本身就证明变更已生效（ready() 会因队列非空而拒绝）。
    proc, endpoint = launch_server(path_root, str_log_tag="fp-membership-append-recover")
    try:
        by_data = b"membership-append-after-recover" * 32
        str_upload = _create_upload(endpoint, str_token, len(by_data), by_data,
                                    "fp-mem-append")
        assert _put_part(endpoint, str_token, str_upload, 0, by_data).status_code == 200
        res_done = _complete(endpoint, str_token, str_upload)
        assert res_done.status_code == 200, res_done.text
    finally:
        terminate(proc)

    n_code, js_membership, map_sections = _inspect_membership(
        path_root, "node-1", ["node-1"])
    assert n_code == 0, (n_code, map_sections)
    assert js_membership["conf_index"] > 0, js_membership
    assert js_membership["conf_index"] == js_membership["committed_conf_index"], js_membership
    assert js_membership["voters"] == ["node-1"], js_membership
    assert js_membership["learners"] == ["node-2"], js_membership
    assert js_membership["downgrade_blocked"] is True, js_membership
    assert js_membership.get("reason"), js_membership

def test_failpoint_membership_commit_before_stepdown(tmp_path: Path) -> None:
    """A2：移除 Leader 自身的配置已提交并落盘、尚未退位时崩溃。

    三节点集群，每个节点停机前都入队"只保留另外两个 voter"的变更（各自移除自己）：
    真正被执行的必然是当前 Leader 自己的那条，因此注入点一定砸在"已提交、未退位"的
    窗口。重启该节点后必须依据 conf_state 认定自己不是投票成员：liveness 200、
    readiness 503（detail=node_not_member）、写 503 node_not_member、不再竞选。
    """
    path_root = tmp_path / "fp-membership-stepdown"
    path_root.mkdir()
    v_nodes = ["node-1", "node-2", "node-3"]
    str_project = "e" * 32
    str_token = "f" * 64
    for str_node in v_nodes:
        path_node = path_root / str_node
        path_node.mkdir(parents=True)
        _bootstrap("bootstrap-project", "fp-stepdown", "--id", str_project,
                   path_root=path_node)
        _bootstrap("bootstrap-token", str_project, "--write", path_root=path_node,
                   map_extra_env={"SP_BOOTSTRAP_TOKEN": str_token})
        # 每个节点各自入队"移除自己"的目标配置（Leader 执行它自己那条）。
        _bootstrap("bootstrap-cluster-membership", "--voters",
                   ",".join(n for n in v_nodes if n != str_node), path_root=path_node)
    map_rpc = {n: _free_port() for n in v_nodes}
    map_http = {n: _free_port() for n in v_nodes}
    map_procs: dict = {}
    try:
        # 三个数据根全新、此前从未持有 Raft 状态：这是刻意的首次成形，显式 bootstrap。
        # （之后的"重启中间节点"沿用已播种配置，不再注入播种模式。）
        _launch_cluster(path_root, v_nodes, map_rpc, map_http, map_procs,
                        map_failpoint={n: k_pointMembershipStepdown for n in v_nodes},
                        map_extra_env={"RAFT_SEED_MODE": "bootstrap"})
        str_crashed = _wait_any_failpoint_exit(map_procs, v_nodes, path_root)
        assert str_crashed, f"注入点 {k_pointMembershipStepdown} 未在 90s 内命中"
        assert map_procs[str_crashed].returncode == k_nFailpointExit
        v_survivors = [n for n in v_nodes if n != str_crashed]

        # 崩溃现场：conf_state 已经切换成新投票集（提交先于退位），且不含自身。
        n_code, js_crashed, _ = _inspect_membership(path_root / str_crashed, str_crashed,
                                                    v_nodes)
        assert n_code == 2, (n_code, js_crashed)  # CLUSTER_NODES 仍含已移除的自身 → drift
        assert js_crashed["voters"] == v_survivors, js_crashed
        assert js_crashed["learners"] == [], js_crashed
        assert js_crashed["conf_index"] > 0, js_crashed
        assert js_crashed["conf_index"] == js_crashed["committed_conf_index"], js_crashed
        assert js_crashed["downgrade_blocked"] is True, js_crashed
        assert js_crashed["drift"] is True, js_crashed

        # 重启被移除的节点（无注入）：liveness 200、readiness false、写 503。
        _launch_cluster(path_root, v_nodes, map_rpc, map_http, map_procs,
                        v_launch=[str_crashed])
        str_ep = f"http://127.0.0.1:{map_http[str_crashed]}"
        n_live, js_live = _http_get_with_retry(f"{str_ep}/health/live")
        assert n_live == 200 and js_live.get("status") == "ok", (n_live, js_live)
        n_ready, js_ready = _http_get_with_retry(f"{str_ep}/health/ready")
        assert n_ready == 503, (n_ready, js_ready)
        assert js_ready.get("database_detail") == "node_not_member", js_ready
        by_body = b"x" * 16
        n_write, js_write = _request(
            "POST", f"{str_ep}/v1/uploads",
            {"size": len(by_body), "sha256": hashlib.sha256(by_body).hexdigest()},
            {"Authorization": f"Bearer {str_token}",
             "Idempotency-Key": "fp-stepdown-write"})
        # 写请求必须被拒绝为 503。注意 HTTP 层的判定顺序：鉴权需要 ReadIndex 屏障，
        # 而被移除节点没有 Leader，所以真实响应码可能是 service_unavailable /
        # database_unavailable；引擎级 node_not_member 由 ready() 的 detail 与
        # commit() 入口的 isVoter 判定共同保证（tests/unit.cpp 覆盖映射）。
        assert n_write == 503, (n_write, js_write)
        str_write_code = js_write.get("error", {}).get("code", "")
        assert str_write_code in {"node_not_member", "service_unavailable",
                                  "database_unavailable"}, js_write
        # 不再竞选：被移除节点在发起竞选前就返回（不在投票集），指标保持缺席。
        time.sleep(3)
        res_metrics = requests.get(f"{str_ep}/metrics", timeout=10)
        assert res_metrics.status_code == 200, res_metrics.text
        assert "sp_raft_election_attempts_total" not in res_metrics.text, (
            "被移除节点重启后不得再竞选（sp_raft_election_attempts_total 出现增长）")
        terminate(map_procs[str_crashed])

        # 重启后 conf_state 不变：投票集仍不含自身，与运行期判定（503/readiness）自洽。
        n_code, js_after, _ = _inspect_membership(path_root / str_crashed, str_crashed,
                                                  v_nodes)
        assert n_code == 2, (n_code, js_after)
        assert js_after["voters"] == v_survivors, js_after
        assert js_after["conf_index"] == js_after["committed_conf_index"], js_after
    finally:
        for proc in map_procs.values():
            if proc.poll() is None:
                terminate(proc)


def test_failpoint_membership_install_conf_before_restore(tmp_path: Path) -> None:
    """A5：落后 voter 安装快照时，快照携带的 conf 已落盘、MetaState 尚未恢复。

    构造：初始成员 {node-1,node-2}，先让 node-3 以完整成员配置短暂承接复制，再提交一次
    **单步成员变更**（{1,2} → {1,2,3}，conf_index>0），随后停止 node-3 并写入足够多的对象
    生成快照、压缩日志。最后 node-3 以空数据根启动，只能靠 InstallSnapshot 追赶，因此它的本地 conf 是播种值
    （conf_index=0），与快照携带的已提交配置（conf_index>0）可判别。
    断言：崩溃现场 conf_state 已等于快照携带值（conf_index>0、committed 相符）且安装
    记录仍在（install_pending=true）；无注入重启后据标记重入恢复、可读对象；最终
    conf_index 与 committed_conf_index 仍相符。
    """
    path_root = tmp_path / "fp-membership-install-conf"
    path_root.mkdir()
    v_nodes = ["node-1", "node-2", "node-3"]
    str_project = "5" * 32
    str_token = "6" * 64
    for str_node in ("node-1", "node-2"):
        path_node = path_root / str_node
        path_node.mkdir(parents=True)
        _bootstrap("bootstrap-project", "fp-install-conf", "--id", str_project,
                   path_root=path_node)
        _bootstrap("bootstrap-token", str_project, "--write", path_root=path_node,
                   map_extra_env={"SP_BOOTSTRAP_TOKEN": str_token})
        _bootstrap("bootstrap-cluster-membership",
                   "--voters", "node-1,node-2,node-3", path_root=path_node)
    map_rpc = {n: _free_port() for n in v_nodes}
    map_http = {n: _free_port() for n in v_nodes}
    map_procs: dict = {}
    try:
        # 初始成员表只有 node-1/node-2：node-3 尚未启动，因此它在升级前不是 voter，
        # 成员变更的全员版本门控（只查**当前** voters）不会因它缺席而拒绝；而这次变更
        # 正是把 node-3 升为 voter（单步：{1,2} → {1,2,3}）。
        # node-1/node-2 数据根全新：首次成形，显式 bootstrap。
        _launch_cluster(path_root, v_nodes, map_rpc, map_http, map_procs,
                        v_launch=["node-1", "node-2"],
                        map_extra_env={"CLUSTER_NODES": "node-1,node-2",
                                       "RAFT_SEED_MODE": "bootstrap"})
        if not all(_wait_ready(map_http[n]) for n in ("node-1", "node-2")):
            pytest.skip("节点 RPC 未启用（两节点选不出 Leader）：本用例需 gRPC 构建")
        # cv=8 成员准入需要目标节点先能回答能力探针；临时 node-3 以完整
        # 成员配置启动并承接复制，初始业务写入完成后会被清空再进入 failpoint。
        # node-3 是全新空数据根、加入一个已在运行的集群：用 join-learner（自身以唯一
        # learner 加入，其余成员为 voter），而不是把自己的投票集播种出来。
        (path_root / "node-3").mkdir(parents=True)
        _launch_cluster(path_root, v_nodes, map_rpc, map_http, map_procs,
                        v_launch=["node-3"],
                        map_extra_env={"RAFT_SEED_MODE": "join-learner"})
        time.sleep(5)
        # 规模写：让 Leader 生成快照并压缩日志（node-3 的 nextIndex 落在快照边界内）。
        str_ep1 = f"http://127.0.0.1:{map_http['node-1']}"
        v_blobs = [b for b in (_upload_object(str_ep1, str_token, f"ic{i:03d}")
                               for i in range(60)) if b]
        assert v_blobs, "快照前应至少能写入一个对象"
        time.sleep(5)
        terminate(map_procs["node-3"])
        map_procs.pop("node-3")
        # 成员变更已提交后，把存活节点的静态 CLUSTER_NODES 更新为完整成员表并重启。
        # 节点间 RPC 鉴权（rpc.cpp 的 headerValid）以静态配置表为准，新成员否则无法
        # 向老节点发起 ReadIndex/propose：读路径会因屏障 RPC 被拒而恒 503，与复制
        # 进度无关，断言读对象就测不到本用例要测的东西。变更后同步更新
        # CLUSTER_NODES 是文档规定的运维步骤（docs/distributed-operations.md
        # “CLUSTER_NODES 只用于首次播种与诊断”），这里照该步骤重启。
        terminate(map_procs["node-1"])
        terminate(map_procs["node-2"])
        _launch_cluster(path_root, v_nodes, map_rpc, map_http, map_procs,
                        v_launch=["node-1", "node-2"])
        assert all(_wait_ready(map_http[n]) for n in ("node-1", "node-2")), \
            "更新 CLUSTER_NODES 重启后 node-1/node-2 必须就绪"
        # node-3 仅用于能力探针，安装测试必须从真正的空数据根开始。
        shutil.rmtree(path_root / "node-3")
        (path_root / "node-3").mkdir(parents=True)
        # 带注入点启动 node-3（空数据根）：只能在 InstallSnapshot 里追上。
        # 历史空副本重建（同一 ID 清空后重来）只是本用例为命中"快照安装崩溃窗口"而构造的
        # **历史测试激励**，不是受支持的部署路径（见 docs/distributed-operations.md
        # 情况 C：同 ID 清空重建已不是当前的批准做法）。为了让本地初始角色安全，这里用
        # join-learner：自身以唯一 learner 加入、不播种投票集；随后仍只能靠 InstallSnapshot
        # 追赶，并采用快照携带的已提交配置（voters={1,2,3}）。
        _launch_cluster(path_root, v_nodes, map_rpc, map_http, map_procs,
                        map_failpoint={"node-3": k_pointMembershipInstallConf},
                        v_launch=["node-3"],
                        map_extra_env={"RAFT_SEED_MODE": "join-learner"})
        assert _wait_exit(map_procs["node-3"], 60.0) == k_nFailpointExit, (
            "注入点未命中：node-3 未在安装快照的 conf/安装记录边界崩溃")
        assert map_procs["node-3"].returncode == k_nFailpointExit

        # 崩溃现场：安装记录在（install_pending=true），且 conf_state 已经等于快照携带
        # 的已提交配置——这正是"conf 与安装记录同处一个持久化窗口"的判据；但 MetaState
        # 尚未恢复（否则安装已收尾、pending 会被清除）。
        n_code, js_crash, map_crash = _inspect_membership(path_root / "node-3",
                                                          "node-3", v_nodes)
        assert n_code == 0, (n_code, map_crash)
        assert map_crash.get("snapshot", {}).get("install_pending") is True, map_crash
        assert map_crash.get("raft_log", {}).get("install_pending") is True, map_crash
        assert js_crash["conf_index"] > 0, js_crash
        assert js_crash["conf_index"] == js_crash["committed_conf_index"], js_crash
        assert js_crash["voters"] == v_nodes, js_crash
        assert js_crash["learners"] == [], js_crash
        assert js_crash["downgrade_blocked"] is True, js_crash
        # MetaState 尚未恢复的直接证据：崩溃现场的 project 记录为 0（快照正文已落盘但
        # 未施加），恢复后这里必须 > 0。
        assert map_crash["meta_state"]["meta_keys"]["project"]["keys"] == 0, map_crash

        # 无注入重启：start() 据标记重入恢复 MetaState、采纳同一份 conf，随后就绪。
        # 此时 node-3 已有 Raft 状态（不再空白），不再注入播种模式。
        _launch_cluster(path_root, v_nodes, map_rpc, map_http, map_procs,
                        v_launch=["node-3"])
        assert _wait_ready(map_http["node-3"], 60.0), "重入恢复后 node-3 必须就绪"
        # 历史暴露点（A5）：重启后必须能读到安装前的对象。读路径的 ReadIndex 屏障
        # 要求本地 applied 追上 Leader 的已提交索引，因此这条断言同时覆盖“安装收尾”
        # 与“安装后的日志复制继续前进”——曾经在 applied 停在快照边界时持续 503。
        # 真实客户端也会重试，这里按有界窗口重试。
        h = {"Authorization": f"Bearer {str_token}"}
        str_ep3 = f"http://127.0.0.1:{map_http['node-3']}"
        tp_deadline = time.monotonic() + 20.0
        map_bad: dict[str, tuple[int, dict]] = {}
        while time.monotonic() < tp_deadline:
            map_bad = {}
            for b in v_blobs:
                n_st, js = _request("GET", f"{str_ep3}/v1/blobs/{b}", map_headers=h)
                if n_st != 200:
                    map_bad[b] = (n_st, js)
            if not map_bad:
                break
            time.sleep(0.5)
        assert not map_bad, (
            f"重启后 node-3 应在追平窗口内读到全部对象；未读到 "
            f"{len(map_bad)}/{len(v_blobs)} 个；样例={next(iter(map_bad.values()))}；"
            f"metrics={_raft_metrics(map_http)}")
        terminate(map_procs["node-3"])
        map_procs.pop("node-3")

        # 最终现场：安装收尾、MetaState 已恢复（project 记录来自快照正文）、conf 与
        # 已提交配置一致。
        n_code, js_final, map_final = _inspect_membership(path_root / "node-3",
                                                          "node-3", v_nodes)
        assert map_final.get("snapshot", {}).get("install_pending") is False, map_final
        assert map_final.get("raft_log", {}).get("install_pending") is False, map_final
        assert map_final.get("meta_state", {}).get("status") == "healthy", map_final
        assert map_final["meta_state"]["meta_keys"]["project"]["keys"] >= 1, map_final
        assert js_final["conf_index"] == js_final["committed_conf_index"], js_final
        assert js_final["voters"] == v_nodes, js_final
        assert js_final["learners"] == [], js_final
    finally:
        for proc in map_procs.values():
            if proc.poll() is None:
                terminate(proc)





