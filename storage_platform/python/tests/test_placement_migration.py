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
import cluster_membership_smoke as cm
from test_repair_service_resume import _drill_module, _wait

sp_server.server_bin_or_skip()


def test_three_to_four_placement_migration(tmp_path, monkeypatch, capfd):
    _run_placement_migration(tmp_path, monkeypatch, capfd)


def _run_placement_migration(tmp_path, monkeypatch, capfd, str_failpoint=None,
                             str_mode="manual"):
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
        if str_mode != "manual":
            _run_auto_after_promotion(tmp_path, monkeypatch, capfd, str_mode, v_all,
                                      map_root, map_rpc, map_http, map_nodes, v_objects,
                                      v_procs)
            return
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


def _cv47_preseed(path_root, map_root, map_nodes, map_http, str_leader):
    """在自动 Placement begin 前启用 CV47 report gate 并导入真实程序数据。

    这是 opt-in `cv47_report_pause` 模式的预置步：四 voter 都已是 CV47 注入构建，
    先把 admin 用户/血缘/report gate 与一个真实 episode 事实导入现场，随后自动 Placement
    才进入 begin。该入口只在 module-opt-in 的注入套件里运行；gate 路由缺失是 FAIL，
    不得 skip 或伪造 report 暂停。

    `_Adapter` 必须覆盖 `fl._seed_lineage` 的完整传递闭包：
    - `_build_seed_package` 用 `m_path_root` 写 seed 包，用 `m_map_http[node]` 连
      StorageClient；
    - `_bootstrap_user` 用 `m_map_root` / `m_path_bin`；
    - 其余 HTTP 路径统一走 `http_url`。
    """
    import cluster_lineage_failover_smoke as fl
    import cluster_lineage_report_blob_cv47_smoke as cv47

    class _Adapter:
        m_path_root = path_root
        m_map_root = map_root
        m_map_http = map_http
        m_path_bin = sp_server.server_bin()

        def http_url(self, str_node, str_path):
            return map_nodes[str_node].base_url() + str_path

    adapter = _Adapter()

    tp_deadline = time.monotonic() + 60
    map_headers = None
    while time.monotonic() < tp_deadline:
        try:
            map_headers = fl._login(adapter, str_leader)
            break
        except RuntimeError:
            time.sleep(0.3)
    if map_headers is None:
        raise AssertionError("CV47 预置：admin 登录在 60s 内未成功")

    fl._enable_lineage(adapter, map_headers, str_leader)
    try:
        str_gate = cv47._require_route(
            adapter, map_headers, str_leader, (cv47.k_gate_path,),
            "SP_TEST_CV47_REPORT_BLOB_GATE_PATH", "Phase A report-blob gate")
    except cv47.NotExecutedError as exc:
        # 注入套件必须验证候选二进制真的具备 CV47 report gate；缺失是 FAIL，不是 skip。
        raise AssertionError(f"CV47 report gate 缺失（注入套件不得 skip）: {exc}") from exc
    cv47._enable_gate(adapter, map_headers, str_leader, str_gate,
                      "cv47-pause-gate")
    js_root = cv47._seed_root(adapter, map_headers, str_leader, "cv47pause")
    return cv47, adapter, map_headers, js_root


def _metrics_map(node, module):
    try:
        n_status, by_metrics = module.http_request(
            "GET", node.base_url() + "/metrics", b_binary=True)
    except Exception:  # 节点仍在启动/重连：让调用方的 _wait 重试
        return None
    if n_status != 200:
        return None
    return {str_line.split()[0]: str_line.split()[1] for str_line in
            by_metrics.decode(errors="replace").splitlines()
            if not str_line.startswith("#") and len(str_line.split()) == 2}


def _run_auto_after_promotion(tmp_path, monkeypatch, capfd, str_mode, v_all, map_root,
                              map_rpc, map_http, map_nodes, v_objects, v_procs):
    """四 voter 现场上的自动 Placement 用例。

    - auto_success：显式预算 + 真实容量 -> 恰好一次 begin，迁移/退休完成。
    - auto_stale / auto_missing：注入构建下显式让某个样本过期/缺失 -> 不允许 begin。
    - auto_crash_planning：begin 提交后进程退出，验证新 Leader 从 PLANNING 恢复完成。
    - cv47_report_pause：先启用 CV47 report gate 并导入真实 episode 数据，再用同一
      auto_crash_planning 注入停在 PLANNING；恢复前对新 Idempotency-Key 的真实 report
      POST 必须得到 503 reservation_stale，恢复后同一 key 必须成功。入口只在 module-opt-in
      的注入套件；gate 缺失按 FAIL 处理。
    """
    module = _drill_module()
    if str_mode == "cv47_report_pause":
        # 预置阶段必须关闭自动 Placement，否则 report gate/seed 还没完成就可能 begin。
        monkeypatch.setenv("PLACEMENT_BANDWIDTH_BUDGET_BYTES_PER_SEC", "0")
    elif str_mode != "auto_disabled":
        monkeypatch.setenv("PLACEMENT_BANDWIDTH_BUDGET_BYTES_PER_SEC", str(1 << 30))
    else:
        monkeypatch.setenv("PLACEMENT_BANDWIDTH_BUDGET_BYTES_PER_SEC", "0")
    # 让 node-3 的容量样本成为"已用 90%"的受控现场：目标集合 = 其余 3 个 voter，与
    # 当前 4 voter 不同，自动放置才有可验证的迁移计划；budget=0 时仍不得 begin。
    monkeypatch.setenv("SP_TEST_PLACEMENT_INELIGIBLE_NODE", "node-3")
    # 本机多进程测试的数据根通常共用同一物理文件系统；生产会按 fs 身份保守拒绝。
    # 仅供注入构建使用的身份替换，不改变容量/占用判定。
    monkeypatch.setenv("SP_TEST_PLACEMENT_DISTINCT_FS", "1")
    if str_mode == "auto_inflate_during_scan":
        monkeypatch.setenv("SP_TEST_PLACEMENT_INFLATE_DURING_SCAN_NODE", "node-2")
    if str_mode == "auto_stale":
        monkeypatch.setenv("SP_TEST_PLACEMENT_STALE_SAMPLE_NODE", "node-2")
    elif str_mode == "auto_missing":
        monkeypatch.setenv("SP_TEST_PLACEMENT_DROP_SAMPLE_NODE", "node-2")
    elif str_mode in ("auto_crash_planning", "auto_crash_planning_offline_peer"):
        monkeypatch.setenv("STORAGE_FAILPOINT", "placement_auto_after_begin_commit")

    cv47_module = None
    cv47_adapter = None
    cv47_headers = None
    cv47_root = None
    if str_mode == "cv47_report_pause":
        # admin 用户必须趁节点停机经本地 admin_queue 入队；运行中服务持实例锁，引导会被拒。
        import cluster_lineage_failover_smoke as fl

        class _BootstrapAdapter:
            m_map_root = map_root
            m_path_bin = sp_server.server_bin()

        fl._bootstrap_user(_BootstrapAdapter())
        # 先在健康四 voter 上完成 CV47 预置；此阶段不能带 failpoint，否则 begin 前的
        # 普通启动/恢复就会被注入点打断。
        v_procs.extend(cluster._launch_nodes(
            map_root, map_rpc, map_http, v_all, "sp-cv47-preseed", v_cluster=v_all))
        for str_node, proc in zip(v_all, v_procs[-len(v_all):]):
            map_nodes[str_node].proc = proc
        _wait(lambda: sum(map_nodes[str_node].is_leader() for str_node in v_all) == 1,
              "CV47 预置现场未选出 Leader", 120)
        str_cv47_leader = next(str_node for str_node in v_all
                               if map_nodes[str_node].is_leader())
        cv47_module, cv47_adapter, cv47_headers, cv47_root = _cv47_preseed(
            tmp_path / "cv47-preseed", map_root, map_nodes, map_http,
            str_cv47_leader)
        cluster._stop_nodes(v_procs)
        v_procs.clear()
        monkeypatch.setenv("PLACEMENT_BANDWIDTH_BUDGET_BYTES_PER_SEC", str(1 << 30))
        # 预置完成后再装 begin 注入点；四 voter 启动即等待崩溃，不要求 ready。
        monkeypatch.setenv("STORAGE_FAILPOINT", "placement_auto_after_begin_commit")

    v_procs.extend(cluster._launch_nodes(
        map_root, map_rpc, map_http, v_all, "sp-placement-auto", v_cluster=v_all,
        v_wait_ready=[] if str_mode in ("auto_crash_planning",
                                        "auto_crash_planning_offline_peer",
                                        "cv47_report_pause") else None))
    for str_node, proc in zip(v_all, v_procs[-len(v_all):]):
        map_nodes[str_node].proc = proc

    if str_mode in ("auto_stale", "auto_missing", "auto_disabled",
                    "auto_inflate_during_scan"):
        time.sleep(6)
        for str_node in v_all:
            samples = _metrics_map(map_nodes[str_node], module) or {}
            assert samples.get("sp_placement_epoch", "0") == "0", (
                f"{str_node} 不应推进 placement epoch: {samples}")
            if str_mode in ("auto_stale", "auto_missing", "auto_disabled"):
                # 默认关闭或扫描前样本不可用：完全不得产生 begin。
                assert samples.get("sp_placement_auto_begin_total", "0") == "0", (
                    f"{str_node} 不应发起 begin: {samples}")
        if str_mode == "auto_inflate_during_scan":
            # begin 已发生，但 post-scan 重采样发现使用量上升，必须 abort 而非 start。
            assert any(int((_metrics_map(map_nodes[str_node], module) or {}).get(
                "sp_placement_auto_begin_total", "0")) >= 1 for str_node in v_all), (
                "扫描期间使用量上升用例必须先成功 begin")
            assert any(int((_metrics_map(map_nodes[str_node], module) or {}).get(
                "sp_placement_auto_abort_total", "0")) >= 1 for str_node in v_all), (
                "扫描期间使用量上升必须导致 abort")
            assert all(int((_metrics_map(map_nodes[str_node], module) or {}).get(
                "sp_placement_auto_start_total", "0")) == 0 for str_node in v_all), (
                "扫描期间使用量上升后不得 start")
        return

    js_planning = None
    if str_mode == "auto_crash_planning_offline_peer":
        _wait(lambda: any(proc.poll() == 86 for proc in v_procs),
              "自动 Placement begin 后崩溃注入点未命中", 180)
        str_crashed = next(str_node for str_node, proc in zip(v_all, v_procs)
                           if proc.poll() == 86)
        cluster._stop_nodes(v_procs)
        v_procs.clear()
        # 从被崩溃 Leader 的本地持久化状态确认同一 PLANNING 计划，随后保留一个 voter 离线。
        cluster._use_node_env(monkeypatch, map_root, map_rpc, str_crashed)
        n_code, str_out, str_err = cluster._run_cli(["placement", "status"],
                                                    map_root[str_crashed], capfd)
        assert n_code == 0, str_out + str_err
        js_planning = json.loads(str_out)
        assert (js_planning["state"] == "PLANNING" and js_planning.get("auto") is True), js_planning
        # 运营方关闭自动放置后，保留一个 voter 离线：新 Leader 必须能在只达成 quorum 时
        # 清除既有 PLANNING，而不是因缺少该 peer 的能力上报把写暂停永久留住。
        monkeypatch.setenv("PLACEMENT_BANDWIDTH_BUDGET_BYTES_PER_SEC", "0")
        monkeypatch.delenv("STORAGE_FAILPOINT", raising=False)
        str_offline = next(str_node for str_node in v_all if str_node != str_crashed)
        v_online = [str_node for str_node in v_all if str_node != str_offline]
        v_procs.extend(cluster._launch_nodes(
            map_root, map_rpc, map_http, v_online, "sp-placement-auto-offline",
            v_cluster=v_all, v_wait_ready=v_online))
        for str_node, proc in zip(v_online, v_procs[-len(v_online):]):
            map_nodes[str_node].proc = proc
        _wait(lambda: sum(map_nodes[str_node].is_leader() for str_node in v_online) == 1,
              "离线 peer 现场未选出新 Leader", 120)

        def pause_cleared():
            n_aborts = 0
            for str_node in v_online:
                samples = _metrics_map(map_nodes[str_node], module)
                if samples is None:
                    return False
                if (samples.get("sp_placement_epoch") != "0" or
                        samples.get("sp_placement_auto_planning") != "0"):
                    return False
                n_aborts += int(samples.get("sp_placement_auto_abort_total", "0"))
            return n_aborts >= 1

        _wait(pause_cleared, "离线 peer 下 PLANNING 写暂停未清除", 180)
        assert any(int((_metrics_map(map_nodes[str_node], module) or {}).get(
            "sp_placement_auto_abort_total", "0")) >= 1 for str_node in v_online), (
            "离线 peer 下 abort 必须实际提交")
        # 写入可恢复性探针：complete 的 409 assembly_in_progress 是装配状态，不是写暂停；
        # 同 key 的 create 幂等，短暂等待后重试 complete 即可取得最终 COMPLETE。
        tp_write_deadline = time.monotonic() + 60
        while True:
            node_leader = next(map_nodes[str_node] for str_node in v_online
                               if map_nodes[str_node].is_leader())
            try:
                module.upload_small(node_leader, "post-auto-abort-write")
                break
            except RuntimeError as error:
                if "complete 409" in str(error) and time.monotonic() < tp_write_deadline:
                    time.sleep(0.5)
                    continue
                raise
        cluster._stop_nodes(v_procs)
        v_procs.clear()
        cluster._use_node_env(monkeypatch, map_root, map_rpc, v_online[0])
        n_code, str_out, str_err = cluster._run_cli(["placement", "status"],
                                                    map_root[v_online[0]], capfd)
        assert n_code == 0, str_out + str_err
        js_aborted = json.loads(str_out)
        assert js_aborted["state"] == "IDLE" and not js_aborted.get("auto", False), js_aborted
        assert js_aborted.get("auto_plan_seq") == js_planning.get("auto_plan_seq"), (
            "离线 peer abort 必须关闭同一持久化计划，而不是新尝试")
        return

    if str_mode in ("auto_crash_planning", "cv47_report_pause"):
        _wait(lambda: any(proc.poll() == 86 for proc in v_procs),
              "自动 Placement begin 后崩溃注入点未命中", 180)
        str_crashed = next(str_node for str_node, proc in zip(v_all, v_procs)
                           if proc.poll() == 86)
        cluster._stop_nodes(v_procs)
        v_procs.clear()
        # 停机后从被崩溃 Leader 的本地持久化状态确认仍是 PLANNING（begin 已提交并 apply）。
        cluster._use_node_env(monkeypatch, map_root, map_rpc, str_crashed)
        n_code, str_out, str_err = cluster._run_cli(["placement", "status"],
                                                    map_root[str_crashed], capfd)
        assert n_code == 0, str_out + str_err
        js_planning = json.loads(str_out)
        assert js_planning["state"] == "PLANNING" and js_planning.get("auto") is True, js_planning
        monkeypatch.delenv("STORAGE_FAILPOINT")
        # 注入构建测试缝：新 Leader 先等待全部 voter 重新可采样，避免旧 Leader 尚未回归
        # 时因缺样本把持久化计划 abort；随后应完成**同一** plan_seq/attempt。
        # CV47 模式在停等窗口内还要完成一次真实 report POST，给更宽的 30s；原 auto_crash
        # 仍保持 15s，避免改变既有用例的时序。
        monkeypatch.setenv("SP_TEST_PLACEMENT_HOLD_OFF_MS",
                           "30000" if str_mode == "cv47_report_pause" else "15000")
        # 先恢复其余三个 voter 选出新 Leader，再由新 Leader 从 PLANNING 重采样并完成扫描。
        v_survivors = [str_node for str_node in v_all if str_node != str_crashed]
        v_procs.extend(cluster._launch_nodes(
            map_root, map_rpc, map_http, v_survivors, "sp-placement-auto-recover",
            v_cluster=v_all))
        for str_node, proc in zip(v_survivors, v_procs[-len(v_survivors):]):
            map_nodes[str_node].proc = proc
        _wait(lambda: sum(map_nodes[str_node].is_leader() for str_node in v_survivors) == 1,
              "自动 Placement 恢复后未选出新 Leader", 120)
        if str_mode == "cv47_report_pause":
            # 仍在 PLANNING 的持久化暂停窗口内：用新 Idempotency-Key 发真实 report POST，
            # 必须是 503 reservation_stale（不是 upload 拒绝），且 leader 指标仍为 PLANNING。
            assert cv47_module is not None and cv47_adapter is not None
            assert cv47_headers is not None and cv47_root is not None
            str_pause_leader = next(str_node for str_node in v_survivors
                                    if map_nodes[str_node].is_leader())

            def planning_held():
                samples = _metrics_map(map_nodes[str_pause_leader], module) or {}
                return samples.get("sp_placement_auto_planning") == "1"

            _wait(planning_held, "CV47 pause 现场未保持 PLANNING", 60)
            # 新 Leader 刚选出的短暂 database_unavailable 不是暂停结论；只对明确的
            # reservation_stale 做断言，其它 503 在同 key 上重试而不写入 stage。
            tp_pause_deadline = time.monotonic() + 30
            n_status = None
            js_pause = {}
            str_code = ""
            while time.monotonic() < tp_pause_deadline:
                n_status, js_pause = cv47_module._submit_trace(
                    cv47_adapter, cv47_headers, str_pause_leader, cv47_root,
                    "cv47-pause-report")
                js_error = js_pause.get("error") if isinstance(js_pause, dict) else None
                str_code = js_error.get("code") if isinstance(js_error, dict) else ""
                if n_status == 503 and str_code == "reservation_stale":
                    break
                if n_status == 503 and str_code == "database_unavailable":
                    time.sleep(0.3)
                    continue
                raise AssertionError((n_status, js_pause))
            assert n_status == 503, (n_status, js_pause)
            assert str_code == "reservation_stale", js_pause
            # POST 之后仍在 PLANNING：不是刚好赶上一次瞬时状态。
            samples_after = _metrics_map(map_nodes[str_pause_leader], module) or {}
            assert samples_after.get("sp_placement_auto_planning") == "1", samples_after
        v_procs.extend(cluster._launch_nodes(
            map_root, map_rpc, map_http, [str_crashed], "sp-placement-auto-rejoin",
            v_cluster=v_all, v_wait_ready=[]))
        map_nodes[str_crashed].proc = v_procs[-1]

    def auto_complete():
        for node in map_nodes.values():
            samples = _metrics_map(node, module)
            if samples is None:
                return False
            if (samples.get("sp_placement_epoch") != "1" or
                    samples.get("sp_placement_migration_running") != "0" or
                    samples.get("sp_placement_auto_running") != "0"):
                return False
        return True

    _wait(auto_complete, "自动 Placement 未完成", 240)
    if str_mode == "cv47_report_pause":
        # 恢复后同一 Idempotency-Key 必须真正发布；暂停尝试没有提交 stage，不能复用旧身份。
        assert cv47_module is not None and cv47_adapter is not None
        assert cv47_headers is not None and cv47_root is not None
        str_report_leader = next(str_node for str_node in v_all
                                 if map_nodes[str_node].is_leader())
        js_report = cv47_module._create_report(
            cv47_adapter, cv47_headers, str_report_leader, cv47_root,
            "cv47-pause-report")
        assert isinstance(js_report.get("query_id"), str), js_report
        assert len(js_report["query_id"]) == 32, js_report
    map_begin_counts = {}
    for str_node in v_all:
        samples = _metrics_map(map_nodes[str_node], module) or {}
        map_begin_counts[str_node] = int(samples.get("sp_placement_auto_begin_total", "0"))

    # 在线读回必须在停机 CLI 之前完成；停机后只做本地物理文件/状态断言。
    for js_object in v_objects:
        for node in map_nodes.values():
            n_status, by_data = module.http_request(
                "GET", node.base_url() + "/v1/blobs/" + js_object["blob_id"],
                map_headers={"Authorization": f"Bearer {module.k_token}"}, b_binary=True)
            assert n_status == 200 and by_data == js_object["data"]

    cluster._stop_nodes(v_procs)
    v_procs.clear()
    n_code, str_out, str_err = cluster._run_cli(["placement", "status"],
                                                map_root["node-1"], capfd)
    assert n_code == 0, str_out + str_err
    js_state = json.loads(str_out)
    assert js_state["epoch"] == 1 and js_state["state"] == "COMPLETE", js_state
    assert js_state.get("auto") is True, js_state
    if str_mode == "cv47_report_pause":
        # CV47 预置导入了真实 episode/evidence/report 数据，自动 Placement 必须多处理这些
        # 块；普通 auto 模式仍保持精确的 len(v_objects) 断言。
        assert js_state["processed"] > len(v_objects), js_state
    else:
        assert js_state["processed"] == len(v_objects), js_state
    assert js_state["retire_pending_sample"] == 0, js_state
    if js_planning is not None:
        assert js_state.get("auto_plan_seq") == js_planning.get("auto_plan_seq"), (
            "恢复必须完成原持久化计划，而不是新尝试")
        assert js_state.get("auto_attempt_id") == js_planning.get("auto_attempt_id"), (
            "恢复必须使用原 attempt 身份")
    if str_mode == "auto_success":
        assert sum(map_begin_counts.values()) == 1, (
            f"自动 Placement 必须恰好一次 begin，实际 {map_begin_counts}")

    # 自动迁移与退休的一致性与手动用例相同：每块恰三份、内容逐字节一致（离线物理断言）。
    b_fourth_holds_data = False
    for js_object in v_objects:
        str_digest = hashlib.sha256(js_object["data"]).hexdigest()
        v_physical = [map_root[str_node] / "chunks" / str_digest[:2] / str_digest[2:4] /
                      (str_digest + ".chunk") for str_node in v_all]
        assert sum(path.is_file() for path in v_physical) == 3, "自动退休后每块必须恰有三份在线文件"
        b_fourth_holds_data |= v_physical[-1].is_file()
        for path in v_physical:
            if path.is_file():
                assert hashlib.sha256(path.read_bytes()).hexdigest() == str_digest
    assert b_fourth_holds_data, "自动 Placement 必须实际迁移到新增节点"


def test_membership_capacity_fields_and_default_budget(tmp_path, monkeypatch):
    """Membership 容量字段身份绑定；默认 budget=0 不自动 begin。"""
    cl = cm.Cluster(tmp_path / "placement-auto-capacity", sp_server.server_bin(),
                    map_extra_env={"EXPIRE_SWEEP_SECONDS": "1",
                                   "METRICS_REFRESH_SECONDS": "1"})
    cl.bootstrap_all()
    cl.start_all()
    try:
        def leader_ready():
            return any((cl.probe_membership(str_node) or {}).get("leader_id")
                       for str_node in cm.k_nodes)
        _wait(leader_ready, "容量探测现场未选出 Leader", 120)
        for str_node in cm.k_nodes:
            js_membership = cl.probe_membership(str_node)
            assert js_membership is not None, f"{str_node} 无 Membership 响应"
            assert js_membership["capacity_node_id"] == str_node, (
                f"{str_node} 的容量采样必须身份绑定到响应方")
            assert js_membership["capacity_valid"] is True, js_membership
            assert js_membership["capacity_capacity_bytes"] > 0, js_membership
            assert (js_membership["capacity_available_bytes"] <=
                    js_membership["capacity_capacity_bytes"]), js_membership
            assert js_membership["capacity_filesystem_id"], js_membership
        # 默认 budget=0：给维护循环至少两轮时间，placement epoch 必须保持 0。
        time.sleep(4)
        for str_node in cm.k_nodes:
            samples = cl.metrics(str_node)
            # 已初始化的 gauge 必须真实存在；未发起的 attempt 计数器可以为缺省 0。
            assert "sp_placement_epoch" in samples, samples
            assert "sp_placement_auto_planning" in samples, samples
            assert samples.get("sp_placement_epoch", 0) == 0, (
                f"{str_node} 默认预算下推进了 placement epoch: {samples}")
            assert samples.get("sp_placement_auto_planning", 0) == 0, samples
            assert samples.get("sp_placement_auto_begin_total", 0) == 0, (
                f"{str_node} 默认预算下发起了自动 begin: {samples}")
    finally:
        cl.stop_all()
