"""3→4：真实成员入队/promote、手动迁移、旧副本退休与停机CLI查询。

需要节点 RPC 构建；故障恢复分支由 test_failpoints 在注入构建下调用。
"""
from __future__ import annotations

import hashlib
import json
import time
import urllib.error

import sp_server
import test_cluster_membership_admin as cluster
from test_repair_service_resume import _drill_module, _wait

sp_server.server_bin_or_skip()


def test_three_to_four_placement_migration(tmp_path, monkeypatch, capfd):
    _run_placement_migration(tmp_path, monkeypatch, capfd)


def _run_placement_migration(tmp_path, monkeypatch, capfd, str_failpoint=None):
    module = _drill_module()
    v_initial = ["node-1", "node-2", "node-3"]
    v_all = [*v_initial, "node-4"]
    monkeypatch.setattr(cluster, "k_voters", v_initial)
    monkeypatch.setenv("EXPIRE_SWEEP_SECONDS", "1")
    monkeypatch.setenv("METRICS_REFRESH_SECONDS", "1")
    map_env = module.child_env()
    if map_env.get("LD_LIBRARY_PATH"):
        monkeypatch.setenv("SP_ADMIN_LD_LIBRARY_PATH", map_env["LD_LIBRARY_PATH"])
    map_root = {str_node: tmp_path / str_node for str_node in v_all}
    map_rpc = {str_node: sp_server.free_port() for str_node in v_all}
    map_http = {str_node: sp_server.free_port() for str_node in v_all}
    str_endpoints = ",".join(f"{str_node}=127.0.0.1:{map_rpc[str_node]}" for str_node in v_all)
    map_nodes = {str_node: module.Node(str_node, map_root[str_node], map_http[str_node],
        map_rpc[str_node], str_endpoints, sp_server.server_bin()) for str_node in v_all}
    v_procs = []
    def attach(v_names):
        for str_node, proc in zip(v_names, v_procs):
            map_nodes[str_node].proc = proc
    try:
        for str_node in v_initial:
            map_root[str_node].mkdir()
            map_nodes[str_node].bootstrap()
        v_procs = cluster._launch_nodes(map_root, map_rpc, map_http, v_initial,
            "sp-placement-initial", v_cluster=v_initial)
        attach(v_initial)
        _wait(lambda: sum(map_nodes[str_node].is_leader() for str_node in v_initial) == 1,
              "初始三节点没有唯一Leader")
        node_leader = next(map_nodes[str_node] for str_node in v_initial if map_nodes[str_node].is_leader())
        # 足够多的独立 PG 样本，确保新增节点实际承接至少一个块，而非只看到完成标记。
        def upload_object(n_index):
            tp_deadline = time.monotonic() + 30
            while True:
                try:
                    return module.upload_small(node_leader, f"placement-object-{n_index}")
                except urllib.error.HTTPError as error:
                    if error.code != 503 or time.monotonic() >= tp_deadline:
                        raise
                except RuntimeError as error:
                    if not str(error).startswith(("create 503:", "getUpload 503:", "complete 503:")) or time.monotonic() >= tp_deadline:
                        raise
                # 同一幂等键与分片摘要重试瞬时 503，数据校验错误仍直接失败。
                time.sleep(.1)

        v_objects = [upload_object(n_index) for n_index in range(128)]
        cluster._stop_nodes(v_procs)
        v_procs = []

        # 上传已激活 cv8：准入必须实时确认新成员也理解持久化的命令水位。
        # 新节点先提供 RPC 能力探测；不能等 learner 准入成功后才启动它。
        map_root["node-4"].mkdir()
        map_nodes["node-4"].bootstrap()
        cluster._enqueue_on(monkeypatch, map_root, map_rpc, capfd, v_initial,
                            ["cluster", "add-learner", "node-4"])
        # learner 本身不承诺 ready；现有 voter 的队列清空仍是准入提交屏障。
        v_procs = cluster._launch_nodes(map_root, map_rpc, map_http, v_all,
            "sp-placement-learner", v_cluster=v_all, v_wait_ready=v_initial)
        attach(v_all)
        cluster._stop_nodes(v_procs)
        v_procs = []
        cluster._use_node_env(monkeypatch, map_root, map_rpc, "node-1")
        assert cluster._read_membership(map_root["node-1"], capfd)["learners"] == ["node-4"]
        cluster._enqueue_on(monkeypatch, map_root, map_rpc, capfd, v_initial,
                            ["cluster", "promote", "node-4"])
        v_procs = cluster._launch_nodes(map_root, map_rpc, map_http, v_all,
            "sp-placement-promote", v_cluster=v_all)
        attach(v_all)
        cluster._stop_nodes(v_procs)
        v_procs = []
        cluster._use_node_env(monkeypatch, map_root, map_rpc, "node-1")
        assert sorted(cluster._read_membership(map_root["node-1"], capfd)["voters"]) == v_all
        n_code, str_out, str_err = cluster._run_cli(["placement", "migrate",
            "--base-nodes", ",".join(v_initial), "--nodes", ",".join(v_all)], map_root["node-1"], capfd)
        assert n_code == 0, str_out + str_err
        assert json.loads(str_out)["status"] == "queued"
        if str_failpoint:
            monkeypatch.setenv("STORAGE_FAILPOINT", str_failpoint)
        v_procs = cluster._launch_nodes(map_root, map_rpc, map_http, v_all,
            "sp-placement-migrate", v_cluster=v_all,
            v_wait_ready=[] if str_failpoint else None)
        attach(v_all)

        if str_failpoint:
            _wait(lambda: any(proc.poll() == 86 for proc in v_procs),
                  "Placement 故障注入点未命中", 180)
            str_crashed = next(str_node for str_node, proc in zip(v_all, v_procs)
                               if proc.poll() == 86)
            cluster._stop_nodes(v_procs)
            v_procs = []
            n_code, str_out, str_err = cluster._run_cli(
                ["placement", "status"], map_root[str_crashed], capfd)
            assert n_code == 0, str_out + str_err
            js_interrupted = json.loads(str_out)
            assert js_interrupted["epoch"] == 1
            if str_failpoint == "placement_after_advance_commit":
                assert js_interrupted["state"] == "RUNNING"
                assert 0 < js_interrupted["processed"] < len(v_objects)
                assert js_interrupted["cursor"], "崩溃前必须已有持久化扫描游标"
            else:
                assert js_interrupted["state"] == "RETIRING"
                assert js_interrupted["processed"] == len(v_objects)
                assert js_interrupted["retire_pending_sample"] > 0
                # 新节点已持块、旧集合只剩两份：至少一次真实退休已发生，确认仍待重试。
                b_retired = False
                for js_object in v_objects:
                    str_digest = hashlib.sha256(js_object["data"]).hexdigest()
                    v_files = [map_root[str_node] / "chunks" / str_digest[:2] /
                               str_digest[2:4] / (str_digest + ".chunk") for str_node in v_all]
                    b_retired |= v_files[-1].is_file() and sum(path.is_file() for path in v_files) == 3
                assert b_retired, "故障点必须位于退休副作用之后"
            monkeypatch.delenv("STORAGE_FAILPOINT")
            # 先启动其余三个 voter，强制换任；故障节点随后从原数据根重新加入。
            v_survivors = [str_node for str_node in v_all if str_node != str_crashed]
            v_procs = cluster._launch_nodes(map_root, map_rpc, map_http, v_survivors,
                "sp-placement-recover", v_cluster=v_all)
            attach(v_survivors)
            _wait(lambda: sum(map_nodes[str_node].is_leader() for str_node in v_survivors) == 1,
                  "其余 voter 未能选出新 Leader")
            v_procs.extend(cluster._launch_nodes(map_root, map_rpc, map_http, [str_crashed],
                "sp-placement-rejoin", v_cluster=v_all, v_wait_ready=[]))
            attach([*v_survivors, str_crashed])
            map_ready = {}

            def recovered_ready():
                for str_node, node in map_nodes.items():
                    try:
                        map_ready[str_node] = module.http_request("GET", node.base_url() + "/health/ready")
                    except OSError as error:
                        map_ready[str_node] = str(error)
                return all(isinstance(value, tuple) and value[0] == 200 for value in map_ready.values())

            try:
                _wait(recovered_ready, "原数据根恢复后未就绪", 60)
            except AssertionError:
                raise AssertionError(f"原数据根恢复后未就绪：{map_ready}") from None

        def migration_complete():
            for node in map_nodes.values():
                n_status, by_metrics = module.http_request("GET", node.base_url() + "/metrics", b_binary=True)
                if n_status != 200:
                    return False
                map_samples = {str_line.split()[0]: str_line.split()[1] for str_line in by_metrics.decode().splitlines()
                               if not str_line.startswith("#") and len(str_line.split()) == 2}
                if map_samples.get("sp_placement_epoch") != "1" or map_samples.get("sp_placement_migration_running") != "0":
                    return False
            return True

        _wait(migration_complete, "迁移或旧副本退休未完成", 180)
        b_fourth_holds_data = False
        for js_object in v_objects:
            str_digest = hashlib.sha256(js_object["data"]).hexdigest()
            v_physical = [map_root[str_node] / "chunks" / str_digest[:2] / str_digest[2:4] / (str_digest + ".chunk")
                          for str_node in v_all]
            assert sum(path.is_file() for path in v_physical) == 3, "退休后每块必须恰有三份在线文件"
            b_fourth_holds_data |= v_physical[-1].is_file()
            for path in v_physical:
                if path.is_file():
                    assert hashlib.sha256(path.read_bytes()).hexdigest() == str_digest
            for node in map_nodes.values():
                n_status, by_data = module.http_request("GET", node.base_url() + "/v1/blobs/" + js_object["blob_id"],
                    map_headers={"Authorization": f"Bearer {module.k_token}"}, b_binary=True)
                assert n_status == 200 and by_data == js_object["data"]
        assert b_fourth_holds_data, "必须实际迁移到新增节点，不能仅更新完成标记"
        cluster._stop_nodes(v_procs)
        v_procs = []
        n_code, str_out, str_err = cluster._run_cli(["placement", "status"], map_root["node-1"], capfd)
        assert n_code == 0, str_out + str_err
        js_state = json.loads(str_out)
        assert js_state["epoch"] == 1 and js_state["state"] == "COMPLETE"
        assert js_state["processed"] == len(v_objects)
        assert js_state["retire_pending_sample"] == 0
    finally:
        cluster._stop_nodes(v_procs)
