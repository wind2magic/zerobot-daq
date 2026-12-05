"""三节点修复闭环：物理缺失、分段检查点、SIGKILL重启、最终任务与三副本。

需要启用节点 RPC 的二进制，缺二进制遵循 sp_server 的统一 gate。
本用例已写入，尚未执行；不使用元数据直写或模拟成功回报。
"""
from __future__ import annotations

import hashlib
import importlib.util
import json
import os
import subprocess
import time
from pathlib import Path

import cluster_membership_smoke as smoke
import sp_server

sp_server.server_bin_or_skip()


def _drill_module():
    path = Path(__file__).resolve().parents[2] / "scripts" / "failover_rto_drill.py"
    spec = importlib.util.spec_from_file_location("repair_drill_support", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def _wait(fn_condition, str_message, n_timeout=90):
    deadline = time.monotonic() + n_timeout
    while time.monotonic() < deadline:
        if fn_condition():
            return
        time.sleep(.1)
    raise AssertionError(str_message)


def test_repair_checkpoint_survives_process_restart(tmp_path, monkeypatch):
    # 门放在测试体内而非导入期：test_drill_upload_resume 复用本模块的 _drill_module，
    # 导入期的 skip 会连坐那个只需单节点的用例。
    smoke.node_rpc_or_skip()
    module = _drill_module()
    # 小块也保留可观察的传输窗口，避免依赖调度器恰好抢在最终rename之前。
    monkeypatch.setenv("REPAIR_BANDWIDTH_BYTES_PER_SEC", "4096")
    ports = [(module.free_port(), module.free_port()) for _ in module.k_nodes]
    endpoints = ",".join(f"{name}=127.0.0.1:{rpc}" for name, (_, rpc) in zip(module.k_nodes, ports))
    nodes = [module.Node(name, tmp_path / name, http, rpc, endpoints, sp_server.server_bin())
             for name, (http, rpc) in zip(module.k_nodes, ports)]
    try:
        for node in nodes:
            node.path_root.mkdir()
            node.bootstrap()
            node.launch()
        _wait(lambda: all(node.ready() for node in nodes), "三节点未就绪")
        _wait(lambda: sum(node.is_leader() for node in nodes) == 1, "没有唯一Leader")
        leader = next(node for node in nodes if node.is_leader())
        uploaded = module.upload_small(leader, "repair-resume", 64 * 1024)
        digest = hashlib.sha256(uploaded["data"]).hexdigest()

        def chunk_file(node):
            return node.path_root / "chunks" / digest[:2] / digest[2:4] / (digest + ".chunk")

        _wait(lambda: all(chunk_file(node).is_file() for node in nodes), "未形成三份物理副本")
        victim = next(node for node in nodes if node is not leader)
        victim.stop()
        chunk_file(victim).unlink()
        victim.launch()

        def checkpoint_started():
            return any(0 < path.stat().st_size < len(uploaded["data"])
                       for path in (victim.path_root / "repair-checkpoints").glob("*/checkpoint.part"))

        _wait(checkpoint_started, "生产维护未创建分段检查点")
        victim.kill()
        # 已确认或尚未确认的物理前缀都不能因通用staging清理消失。
        assert list((victim.path_root / "repair-checkpoints").glob("*/checkpoint.part"))
        victim.launch()
        _wait(lambda: chunk_file(victim).is_file(), "重启后修复未完成")
        _wait(lambda: not list((victim.path_root / "repair-checkpoints").glob("*/checkpoint.part")),
              "完成回报后未清理检查点")
        for node in nodes:
            assert hashlib.sha256(chunk_file(node).read_bytes()).hexdigest() == digest
            code, data = module.http_request("GET", node.base_url() + "/v1/blobs/" + uploaded["blob_id"],
                map_headers={"Authorization": f"Bearer {module.k_token}"}, b_binary=True)
            assert code == 200 and data == uploaded["data"]
        victim.stop()
        # bootstrap-topology 与服务端链接同一批动态库（gRPC 装在 $HOME/opt 时），
        # 必须走 _child_env 的 LD_LIBRARY_PATH，否则加载 libupb 直接退出 127。
        result = subprocess.run([str(sp_server.server_bin()), "bootstrap-topology", "--action", "repair-status"],
            env=smoke._child_env({"STORAGE_ROOT": str(victim.path_root), "NODE_ID": victim.str_node}),
            check=True, capture_output=True, text=True, timeout=30)
        tasks = json.loads(result.stdout)["items"]
        completed = [task for task in tasks if task.get("chunk_id") == digest and
                     task.get("owner_node") == victim.str_node and task.get("state") == "SUCCEEDED"]
        assert completed and completed[0]["completed_bytes"] == len(uploaded["data"])
        assert completed[0]["lease_epoch"] >= 2
        # 模拟 SUCCEEDED 已持久化、但进程在检查点清理前退出；不改任务元数据。
        task = completed[0]
        path_checkpoint = victim.path_root / "repair-checkpoints" / hashlib.sha256(
            task["task_id"].encode()).hexdigest() / "checkpoint.part"
        path_checkpoint.parent.mkdir(parents=True, exist_ok=True)
        with path_checkpoint.open("wb") as stream:
            stream.write(uploaded["data"])
            stream.flush()
            os.fsync(stream.fileno())
        victim.launch()
        _wait(lambda: not path_checkpoint.exists(), "成功任务重启后未清理遗留检查点")
        assert hashlib.sha256(chunk_file(victim).read_bytes()).hexdigest() == digest
    finally:
        for node in nodes:
            node.stop()
