"""P3-1 W5：sp-admin cluster 四组语义（status/add-learner/promote/remove）的端到端用例。

流程一律是"停机入队 → 启动节点由 Leader 经 Raft 提交 → 再停机复查"：命令退出码 0 只表示
**已入队**，不代表已生效（与 cluster set 一致）。

判据：
1. status 只读输出 conf_index / committed_conf_index 与 voters / learners；
2. add-learner / promote / remove 入队后、重启前 status 仍是旧配置；重启后由 Leader 提交，
   status 才看到目标集合与更大的 conf_index；
3. 一次只允许一条未完成变更：本节点队列里还有未完成的成员变更时，再入队必须失败
   （退出码 2）——否则后一条按旧 base 计算的绝对集合会覆盖前一条；
4. 不可原地降级：对已是投票成员的节点 add-learner 必须拒绝；remove 掉最后一个投票成员
   必须拒绝（否则集群失去 quorum）；
5. promote / 移除投票成员用两个真投票节点验证（新投票集仍有多数派在线才能提交）：
   learner(node-3) → voter，以及把 node-2 从投票集移除。

判别性（去掉实现必须失败）：
- 把入队当成已生效（或去掉启动后的队列消费）→ "重启前 status 未变"与"重启后 status 已变"
  两条断言互斥，必然失败；
- 去掉"已有未完成变更"检查 → 第二条命令返回 0，断言失败；
- 允许 voter → learner 原地降级 → add-learner 返回 0，断言失败。

成员变更后已提交 conf 与 CLUSTER_NODES 的关系会变（promote 之后投票集比环境变量多，
移除后比环境变量少），inspect-state 因此判漂移并以退出码 2 报告。这是 W1 声明的**预期**
状态（CLUSTER_NODES 只用于首次播种与诊断），所以 cluster status 必须在退出码 2 下仍能
读出 membership 分项。
"""

from __future__ import annotations

import json
import os
import subprocess
import sys
import time

from pathlib import Path

import pytest
import requests

import sp_server
from sp_admin.cli import main as cli_main

sp_server.server_bin_or_skip()

k_voters = ["node-1", "node-2"]


def _run_cli(v_argv, path_root, capfd):
    """跑一次 sp-admin（独立进程，机器可读），返回 (退出码, stdout, stderr)。

    走真实入口 `python -m sp_admin` 而不是进程内调用 cli_main：错误信息由 logging 写到 stderr，
    进程内调用会与 pytest 的捕获机制纠缠（同一套串行运行时 readouterr 拿到空串，而错误其实
    已打在 pytest 的捕获段里），导致断言依赖捕获时序。子进程与运维实际用法一致，两路输出稳定。
    """

    del capfd  # 保留形参：调用方仍按原签名传 fixture，捕获改由子进程完成。
    import sp_admin as _sp_admin

    str_python_dir = str(Path(_sp_admin.__file__).resolve().parents[1])
    v_cmd = [sys.executable, "-m", "sp_admin", *v_argv,
             "--storage-root", str(path_root),
             "--server-bin", str(sp_server.server_bin()), "--json"]
    map_env = dict(os.environ)
    str_prev = map_env.get("PYTHONPATH", "")
    map_env["PYTHONPATH"] = str_python_dir + ((os.pathsep + str_prev) if str_prev else "")
    res = subprocess.run(v_cmd, capture_output=True, text=True, env=map_env, timeout=180)
    return res.returncode, res.stdout, res.stderr


def _read_membership(path_root, capfd) -> dict:
    n_code, str_out, str_err = _run_cli(["cluster", "status"], path_root, capfd)
    assert n_code == 0, f"status 退出码 {n_code}: {str_out}{str_err}"
    return json.loads(str_out)["membership"]


def _boot_once(path_root, str_tag: str) -> None:
    """起停一次：得到已播种 conf 的真实停机现场。

    sp_server 用 str_log_tag 拼 /tmp/<tag>.log 与 /tmp/<tag>-stderr.log（静态路径）。外部 QC
    可能用相同 tag 并发跑本模块，且两个独立 pytest 根下的 path_root.name 可能相同，故把进程
    id 与唯一路径一并并入 tag，确保跨根、跨进程都互不覆盖。
    """

    str_unique_tag = f"{str_tag}-{os.getpid()}-{Path(path_root).name}"
    proc, _ = sp_server.launch_distributed_server(path_root, str_log_tag=str_unique_tag)
    sp_server.terminate(proc)


def _launch_nodes(map_root, map_rpc, map_http, v_nodes, str_tag, v_wait_ready=None,
                   v_cluster=None, map_seed_mode=None, map_endpoints=None,
                   map_cluster=None):
    """启动给定节点，等 v_wait_ready（缺省 = 全部启动的节点）的 /health/ready。

    /health/ready 的 P0-2 队列门控（队列非空即未就绪）正好充当"队列已清空"的屏障：
    ready 返回时本节点的成员变更命令已经提交，或已被追平后的配置覆盖。被移除的节点不再
    声称就绪（readiness 要求 isVoter），因此移除投票成员的用例只等存活成员。

    Args:
        v_cluster: 该批节点共同的 CLUSTER_NODES（缺省两名投票成员）。服务端要求 NODE_ID
            必须在 CLUSTER_NODES 内。
        map_seed_mode: 逐节点的 RAFT_SEED_MODE 覆盖。缺省（键不在表里）为 "bootstrap"：
            首次空库启动必须显式声明播种意图（外部默认 kAutomatic 对多节点会拒绝启动）。
            已播种库的已知重启传 None 表示**不设置**该变量（配置已被持久化采纳，不必再猜播种
            意图）。join-learner 新节点显式传 "join-learner"。
        map_endpoints: 逐节点的端点 ID 列表（写进该节点的 CLUSTER_NODE_ENDPOINTS）；缺省等于
            v_cluster。当某节点需要"提前知道"尚未加入 CLUSTER_NODES 的新 ID 的端点时（复制要
            能直连），只为该节点传入更大的列表，而其 CLUSTER_NODES（播种投票集）保持原样。
        map_cluster: 逐节点的 CLUSTER_NODES 覆盖，用于 join-learner 新节点（其列表含自身与
            当前投票者，而既有投票者保持原投票集）。缺省等于 v_cluster。
    """

    # v_cluster 默认是两名投票成员；把 learner 一起启动时传入含它的列表。
    v_cluster = list(k_voters if v_cluster is None else v_cluster)
    v_wait = list(v_nodes if v_wait_ready is None else v_wait_ready)
    map_seed_mode = dict(map_seed_mode or {})
    map_endpoints = dict(map_endpoints or {})
    map_cluster = dict(map_cluster or {})
    v_procs = []
    # 日志一律绑定到各节点自己的临时存储根之下：外部 QC 可能用相同静态 tag 并发跑同一模块，
    # 共享 /tmp/<static-tag>-*.log 会互相覆盖。tmp_path 每次唯一，因此这里天然隔离。
    map_stderr_log = {str_node: map_root[str_node] / f"{str_tag}-stderr.log"
                      for str_node in v_nodes}
    for str_node in v_nodes:
        map_root[str_node].mkdir(parents=True, exist_ok=True)
        v_peer_endpoints = list(map_endpoints.get(str_node, v_cluster))
        map_env = {
            **os.environ,
            "STORAGE_ROOT": str(map_root[str_node]),
            "CLUSTER_ID": "sp-w5cli-cluster",
            "NODE_ID": str_node,
            "CLUSTER_NODES": ",".join(map_cluster.get(str_node, v_cluster)),
            "CLUSTER_NODE_ENDPOINTS": ",".join(
                f"{str_peer}=127.0.0.1:{map_rpc[str_peer]}" for str_peer in v_peer_endpoints),
            "NODE_RPC_ADDRESS": "127.0.0.1",
            "NODE_RPC_PORT": str(map_rpc[str_node]),
            "LISTEN_ADDRESS": "127.0.0.1",
            "PORT": str(map_http[str_node]),
            # LOG_PATH 也落在节点自己的存储根下，避免共享静态路径。
            "LOG_PATH": str(map_root[str_node] / f"{str_tag}.log"),
            "AUTH_LEGACY_TOKEN_MODE": "shadow",
            "WEB_LOGIN_RATE_LIMIT": "600/min",
        }
        # 缺省 bootstrap；显式 None 表示不设置（已播种库的已知重启）。
        str_seed_mode = map_seed_mode.get(str_node, "bootstrap")
        map_env.pop("RAFT_SEED_MODE", None)
        if str_seed_mode is not None:
            map_env["RAFT_SEED_MODE"] = str_seed_mode
        h_log = open(map_stderr_log[str_node], "w")
        v_procs.append(subprocess.Popen([str(sp_server.server_bin())], env=map_env,
                                        stdout=h_log, stderr=subprocess.STDOUT))
        h_log.close()
    try:
        for str_node in v_wait:
            str_url = f"http://127.0.0.1:{map_http[str_node]}/health/ready"
            tp_deadline = time.monotonic() + 90.0
            while time.monotonic() < tp_deadline:
                if any(proc.poll() is not None for proc in v_procs):
                    # 未启用节点 RPC 的二进制会直接拒绝多节点配置（engine.multi_node_requires_rpc）。
                    # 这是**能力缺失**而不是用例失败：与其它多节点用例一致地跳过，并说明原因。
                    raise RuntimeError(
                        f"{str_node} 集群节点提前退出，见节点各自的 "
                        f"{map_root[str_node] / (str_tag + '-stderr.log')}")
                try:
                    if requests.get(str_url, timeout=1).status_code == 200:
                        break
                except requests.RequestException:
                    pass
                time.sleep(0.1)
            else:
                raise RuntimeError(
                    f"{str_node} 30 秒内未就绪，见节点各自的 "
                    f"{map_root[str_node] / (str_tag + '-stderr.log')}")
    except Exception:
        for proc in v_procs:
            sp_server.terminate(proc)
        raise
    return v_procs


def _stop_nodes(v_procs) -> None:
    for proc in v_procs:
        sp_server.terminate(proc)


def _use_node_env(monkeypatch, map_root, map_rpc, str_node, v_cluster=None,
                  v_endpoints=None) -> None:
    """让 sp-admin 的引导子进程按该节点的身份/集群配置执行（engine 只继承白名单变量）。

    Args:
        v_cluster: 该节点 CLUSTER_NODES 的节点 ID 列表；缺省为旧的两投票成员 k_voters。
            离线引导只读本地磁盘，但 inspect-state 会把它与已提交 conf 比较来判定 drift，
            因此现场必须用**该节点的真实当前成员集**（不是固定 k_voters），否则初始 3 投票
            检查会误报 drift。
        v_endpoints: CLUSTER_NODE_ENDPOINTS 里的节点 ID 列表；缺省等于 v_cluster。当已提交
            配置含 learner（如 add-learner 后的新 ID）时，现场必须给出含它的完整端点表，
            否则配置校验会以"缺少节点端点"先行失败。
    """

    v_cluster = list(k_voters if v_cluster is None else v_cluster)
    v_endpoints = list(v_cluster if v_endpoints is None else v_endpoints)
    monkeypatch.setenv("STORAGE_ROOT", str(map_root[str_node]))
    monkeypatch.setenv("CLUSTER_ID", "sp-w5cli-cluster")
    monkeypatch.setenv("NODE_ID", str_node)
    monkeypatch.setenv("CLUSTER_NODES", ",".join(v_cluster))
    monkeypatch.setenv("CLUSTER_NODE_ENDPOINTS",
                       ",".join(f"{str_peer}=127.0.0.1:{map_rpc[str_peer]}"
                                for str_peer in v_endpoints))
    monkeypatch.setenv("NODE_RPC_ADDRESS", "127.0.0.1")
    monkeypatch.setenv("NODE_RPC_PORT", str(map_rpc[str_node]))


def _enqueue_on(monkeypatch, map_root, map_rpc, capfd, v_nodes, v_argv) -> None:
    """在指定节点上各入队一条相同目标的命令。

    只有 Leader 能提交配置条目，而离线入队时无法预知谁是 Leader：给每个**当前投票成员**
    都入队，Leader 提交自己那条；其余节点追平后看到 committed 配置等于目标集合，自行清理
    队列项。只入队非 Leader 会让命令一直等不到 Leader。
    """

    for str_peer in v_nodes:
        _use_node_env(monkeypatch, map_root, map_rpc, str_peer)
        n_code, str_out, str_err = _run_cli(v_argv, map_root[str_peer], capfd)
        assert n_code == 0, f"{str_peer} {str_out}{str_err}"
        assert json.loads(str_out).get("status") == "QUEUED", str_out


def test_cluster_status_reports_conf_fields(tmp_path, capfd):
    path_root = tmp_path / "cluster-status"
    path_root.mkdir()
    _boot_once(path_root, "sp-w5cli-status")

    js_membership = _read_membership(path_root, capfd)
    # 播种态：投票集来自首次播种（conf_index=0），没有 learner。
    assert js_membership.get("voters") == ["node-1"], js_membership
    assert js_membership.get("learners") == [], js_membership
    assert js_membership.get("conf_index") == 0, js_membership
    assert js_membership.get("committed_conf_index") == 0, js_membership
    assert js_membership.get("drift") is False, js_membership

    # 人类可读输出必须点名两个索引（不能只给一个含糊的 committed=）。
    n_code = cli_main(["cluster", "status", "--storage-root", str(path_root),
                       "--server-bin", str(sp_server.server_bin())])
    str_text = capfd.readouterr().out
    assert n_code == 0, str_text
    assert "conf_index=0" in str_text, str_text
    assert "committed_conf_index=0" in str_text, str_text
    assert "voters: node-1" in str_text, str_text
    assert "learners:" in str_text, str_text


def test_cluster_add_learner_queue_roundtrip(tmp_path, capfd):
    path_root = tmp_path / "cluster-add-learner"
    path_root.mkdir()
    _boot_once(path_root, "sp-w5cli-add")

    n_code, str_out, str_err = _run_cli(["cluster", "add-learner", "node-2"], path_root, capfd)
    assert n_code == 0, f"{str_out}{str_err}"
    js_queued = json.loads(str_out)
    assert js_queued.get("status") == "QUEUED", js_queued
    assert js_queued.get("queue_seq", 0) >= 1, js_queued
    assert js_queued.get("admin_op_id"), js_queued
    assert "入队" in str(js_queued.get("warning", "")), js_queued

    # 入队 != 生效：重启前仍是旧配置。
    assert _read_membership(path_root, capfd).get("learners") == []

    # 一次只允许一条未完成变更（判别性：去掉检查后这里会返回 0）。
    n_code, str_out, str_err = _run_cli(["cluster", "add-learner", "node-3"], path_root, capfd)
    assert n_code == 2, f"{str_out}{str_err}"
    assert "未完成" in str_err, str_err

    # 启动服务：队列消费器经 Raft 提交；就绪返回时队列应已清空。
    proc, _ = sp_server.launch_distributed_server(path_root, str_log_tag="sp-w5cli-add-run")
    sp_server.terminate(proc)

    js_membership = _read_membership(path_root, capfd)
    assert js_membership.get("voters") == ["node-1"], js_membership
    assert js_membership.get("learners") == ["node-2"], js_membership
    assert js_membership.get("conf_index", 0) >= 1, js_membership
    assert js_membership.get("committed_conf_index") == js_membership.get("conf_index"), \
        js_membership
    # 只加 learner 不改投票集：与 CLUSTER_NODES 一致，不算漂移。
    assert js_membership.get("drift") is False, js_membership

    # 已是 learner：重复加入被拒（幂等命令也不该悄悄成功）。
    n_code, str_out, str_err = _run_cli(["cluster", "add-learner", "node-2"], path_root, capfd)
    assert n_code == 2, f"{str_out}{str_err}"
    assert "learner" in str_err, str_err

    # 不可原地降级：投票成员不能变成 learner（判别性：允许降级时这里返回 0）。
    n_code, str_out, str_err = _run_cli(["cluster", "add-learner", "node-1"], path_root, capfd)
    assert n_code == 2, f"{str_out}{str_err}"
    assert "投票成员" in str_err or "降级" in str_err, str_err


def test_cluster_remove_learner_queue_roundtrip(tmp_path, capfd):
    path_root = tmp_path / "cluster-remove-learner"
    path_root.mkdir()
    _boot_once(path_root, "sp-w5cli-remove")

    n_code, str_out, str_err = _run_cli(["cluster", "add-learner", "node-2"], path_root, capfd)
    assert n_code == 0, f"{str_out}{str_err}"
    proc, _ = sp_server.launch_distributed_server(path_root, str_log_tag="sp-w5cli-remove-run")
    sp_server.terminate(proc)
    assert _read_membership(path_root, capfd).get("learners") == ["node-2"]

    n_code, str_out, str_err = _run_cli(["cluster", "remove", "node-2"], path_root, capfd)
    assert n_code == 0, f"{str_out}{str_err}"
    assert json.loads(str_out).get("status") == "QUEUED", str_out
    # 入队 != 生效。
    assert _read_membership(path_root, capfd).get("learners") == ["node-2"]

    proc, _ = sp_server.launch_distributed_server(path_root, str_log_tag="sp-w5cli-remove-run2")
    sp_server.terminate(proc)
    js_membership = _read_membership(path_root, capfd)
    assert js_membership.get("learners") == [], js_membership
    assert js_membership.get("voters") == ["node-1"], js_membership
    assert js_membership.get("conf_index", 0) >= 2, js_membership


def test_cluster_rejects_unknown_member_and_last_voter(tmp_path, capfd):
    path_root = tmp_path / "cluster-reject"
    path_root.mkdir()
    _boot_once(path_root, "sp-w5cli-reject")

    # 未知成员：不在任何集合里。
    n_code, str_out, str_err = _run_cli(["cluster", "remove", "node-9"], path_root, capfd)
    assert n_code == 2, f"{str_out}{str_err}"
    assert "node-9" in str_err, str_err

    # 移除最后一个投票成员会让集群失去 quorum：参数层拒绝，不入队。
    n_code, str_out, str_err = _run_cli(["cluster", "remove", "node-1"], path_root, capfd)
    assert n_code == 2, f"{str_out}{str_err}"
    assert "最后一个" in str_err or "quorum" in str_err, str_err

    # promote 非 learner（也不在成员表里）必须被拒。
    n_code, str_out, str_err = _run_cli(["cluster", "promote", "node-9"], path_root, capfd)
    assert n_code == 2, f"{str_out}{str_err}"
    assert "learner" in str_err, str_err

    # 三条被拒的命令都不得入队：现场仍是播种态。
    js_membership = _read_membership(path_root, capfd)
    assert js_membership.get("voters") == ["node-1"], js_membership
    assert js_membership.get("learners") == [], js_membership
    assert js_membership.get("conf_index") == 0, js_membership


def test_cluster_promote_learner_to_voter(tmp_path, capfd, monkeypatch):
    """learner → voter：两个真投票节点在线，新三票集合仍有两票可提交。"""

    path_base = tmp_path / "cluster-promote"
    map_root = {str_node: path_base / str_node for str_node in k_voters}
    map_rpc = {str_node: sp_server.free_port() for str_node in k_voters}
    map_http = {str_node: sp_server.free_port() for str_node in k_voters}
    v_procs = []
    try:
        v_procs = _launch_nodes(map_root, map_rpc, map_http, k_voters, "sp-w5cli-promote")
        _stop_nodes(v_procs)
        v_procs = []

        # 播种态：两个投票成员，没有 learner，且与 CLUSTER_NODES 一致。
        _use_node_env(monkeypatch, map_root, map_rpc, "node-1")
        js_membership = _read_membership(map_root["node-1"], capfd)
        assert sorted(js_membership.get("voters")) == k_voters, js_membership
        assert js_membership.get("learners") == [], js_membership
        assert js_membership.get("drift") is False, js_membership

        # 1) 加入 learner node-3：learner 只接收复制、不计 quorum，进程不必存在。
        _enqueue_on(monkeypatch, map_root, map_rpc, capfd, k_voters,
                    ["cluster", "add-learner", "node-3"])
        v_procs = _launch_nodes(map_root, map_rpc, map_http, k_voters, "sp-w5cli-promote")
        _stop_nodes(v_procs)
        v_procs = []
        _use_node_env(monkeypatch, map_root, map_rpc, "node-1")
        js_membership = _read_membership(map_root["node-1"], capfd)
        assert js_membership.get("learners") == ["node-3"], js_membership
        assert sorted(js_membership.get("voters")) == k_voters, js_membership
        n_conf_after_learner = js_membership.get("conf_index", 0)
        assert n_conf_after_learner >= 1, js_membership

        # 2) promote：learner → voter；两票满足三票集合的多数派。
        #    A12 要求被升票的 learner 已追平（matchIndex >= 已提交配置索引），而追平只能发生在
        #    它**在线**时——所以本阶段必须把 node-3 一起启动（它作为 learner 不参与 quorum，
        #    也不会就绪，因此只等两名投票成员 ready）。消费者的首次尝试会被 A12 拒，等 node-3
        #    追上日志后重试即提交。
        map_root["node-3"] = path_base / "node-3"
        map_rpc["node-3"] = sp_server.free_port()
        map_http["node-3"] = sp_server.free_port()
        _enqueue_on(monkeypatch, map_root, map_rpc, capfd, k_voters,
                    ["cluster", "promote", "node-3"])
        # node-3 的空库以唯一 learner 加入（join-learner）：其 CLUSTER_NODES 含自身与现有
        # 投票者；既有投票者的 CLUSTER_NODES 仍是原投票集，只让端点表知道 node-3。投票者
        # 已在盘上有配置，重启不传 seed hint（None = 不设置 RAFT_SEED_MODE）。
        v_join = [*k_voters, "node-3"]
        v_procs = _launch_nodes(
            map_root, map_rpc, map_http, [*k_voters, "node-3"], "sp-w5cli-promote",
            v_wait_ready=k_voters, v_cluster=v_join,
            map_seed_mode={**{str_node: None for str_node in k_voters},
                           "node-3": "join-learner"},
            map_endpoints={str_node: v_join for str_node in v_join},
            map_cluster={**{str_node: list(k_voters) for str_node in k_voters},
                         "node-3": v_join})
        _stop_nodes(v_procs)
        v_procs = []
        _use_node_env(monkeypatch, map_root, map_rpc, "node-1")
        js_membership = _read_membership(map_root["node-1"], capfd)
        assert sorted(js_membership.get("voters")) == ["node-1", "node-2", "node-3"], js_membership
        assert js_membership.get("learners") == [], js_membership
        assert js_membership.get("conf_index", 0) > n_conf_after_learner, js_membership
        # 投票集比 CLUSTER_NODES 多 → 预期漂移；status 仍必须可读（inspect-state 退出码 2）。
        assert js_membership.get("drift") is True, js_membership
    finally:
        _stop_nodes(v_procs)


def test_cluster_remove_voter(tmp_path, capfd, monkeypatch):
    """移除在线投票成员：提交后该节点失去投票权（readiness 不再就绪）。"""

    path_base = tmp_path / "cluster-remove-voter"
    map_root = {str_node: path_base / str_node for str_node in k_voters}
    map_rpc = {str_node: sp_server.free_port() for str_node in k_voters}
    map_http = {str_node: sp_server.free_port() for str_node in k_voters}
    v_procs = []
    try:
        v_procs = _launch_nodes(map_root, map_rpc, map_http, k_voters, "sp-w5cli-rmvoter")
        _stop_nodes(v_procs)
        v_procs = []
        _use_node_env(monkeypatch, map_root, map_rpc, "node-1")
        assert sorted(_read_membership(map_root["node-1"], capfd).get("voters")) == k_voters

        # 三个当前投票成员都入队（此处两个），避免命令落在非 Leader 的节点上。
        _enqueue_on(monkeypatch, map_root, map_rpc, capfd, k_voters,
                    ["cluster", "remove", "node-2"])
        # 只等存活成员 node-1：node-2 在配置提交后不再是投票成员，readiness 必然不就绪。
        v_procs = _launch_nodes(map_root, map_rpc, map_http, k_voters, "sp-w5cli-rmvoter",
                                v_wait_ready=["node-1"])
        _stop_nodes(v_procs)
        v_procs = []
        _use_node_env(monkeypatch, map_root, map_rpc, "node-1")
        js_membership = _read_membership(map_root["node-1"], capfd)
        assert js_membership.get("voters") == ["node-1"], js_membership
        assert js_membership.get("learners") == [], js_membership
        assert js_membership.get("conf_index", 0) >= 1, js_membership
        # 投票集比 CLUSTER_NODES 少 → 预期漂移。
        assert js_membership.get("drift") is True, js_membership
    finally:
        _stop_nodes(v_procs)


def test_cluster_set_queue_roundtrip(tmp_path, capfd):
    """原有入口（完整目标集合）回归：入队 -> 启动提交 -> 停机复查。"""

    path_root = tmp_path / "cluster-set"
    path_root.mkdir()
    _boot_once(path_root, "sp-w5cli-set")

    n_code, str_out, str_err = _run_cli(
        ["cluster", "set", "--voters", "node-1", "--learners", "node-2"], path_root, capfd)
    assert n_code == 0, f"{str_out}{str_err}"
    js_queued = json.loads(str_out)
    assert js_queued.get("status") == "QUEUED", js_queued
    assert js_queued.get("admin_op_id"), js_queued

    # 入队 != 生效：此时只读查询仍是旧配置（无 learner）。
    assert _read_membership(path_root, capfd).get("learners") == []

    proc, _ = sp_server.launch_distributed_server(path_root, str_log_tag="sp-w5cli-set-run")
    sp_server.terminate(proc)

    js_membership = _read_membership(path_root, capfd)
    assert js_membership.get("voters") == ["node-1"], js_membership
    assert js_membership.get("learners") == ["node-2"], js_membership
    assert js_membership.get("conf_index", 0) >= 1, js_membership
    assert js_membership.get("committed_conf_index") == js_membership.get("conf_index"), \
        js_membership
    assert js_membership.get("drift") is False, js_membership


def test_cluster_set_rejects_empty_voters(tmp_path, capfd):
    path_root = tmp_path / "cluster-empty"
    path_root.mkdir()
    _boot_once(path_root, "sp-w5cli-empty")
    n_code, _, _ = _run_cli(["cluster", "set", "--voters", " "], path_root, capfd)
    assert n_code == 2


def _require_node_rpc_for_membership() -> None:
    """成员变更用例需要多节点；未启用节点 RPC 的二进制会直接拒绝多节点配置。
    探测一次：起一个两节点配置的最小进程，若日志里出现 engine.multi_node_requires_rpc 就整模块 skip。
    """
    import tempfile

    path_probe = Path(tempfile.mkdtemp(prefix="sp-membership-rpc-probe-"))
    str_log = path_probe / "probe.log"
    # node-1 的 RPC 端口显式分配并同时用于端点与本节点 NODE_RPC_PORT，确保绑定一致，
    # 让探测走到节点 RPC 的判定而不是先被端口不一致拒绝。
    n_rpc_node1 = sp_server.free_port()
    n_rpc_node2 = sp_server.free_port()
    map_env = {
        **os.environ,
        "STORAGE_ROOT": str(path_probe),
        "NODE_ID": "node-1",
        "CLUSTER_NODES": "node-1,node-2",
        # 与 _launch_nodes 一致：多节点首次播种必须显式声明意图，否则会在播种层先被拒，
        # 探测就看不出构建是否缺少节点 RPC。
        "RAFT_SEED_MODE": "bootstrap",
        # 两节点配置必须给出全部端点，否则配置校验会先失败（与 _launch_nodes 一致）。
        "CLUSTER_NODE_ENDPOINTS": (
            f"node-1=127.0.0.1:{n_rpc_node1},node-2=127.0.0.1:{n_rpc_node2}"),
        "NODE_RPC_ADDRESS": "127.0.0.1",
        "NODE_RPC_PORT": str(n_rpc_node1),
        "LISTEN_ADDRESS": "127.0.0.1",
        "PORT": str(sp_server.free_port()),
        "LOG_PATH": str(str_log),
    }
    proc = subprocess.Popen([str(sp_server.server_bin())], env=map_env,
                            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    try:
        proc.wait(timeout=5)
    except subprocess.TimeoutExpired:
        proc.terminate()
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait(timeout=5)  # 回收僵尸，避免模块导入期残留子进程。
    str_text = ""
    if str_log.exists():
        str_text = str_log.read_text(encoding="utf-8", errors="replace")
    if "multi_node_requires_rpc" in str_text:
        pytest.skip("节点 RPC 未启用（本构建为单节点）：成员变更用例需 gRPC 构建",
                    allow_module_level=True)


_require_node_rpc_for_membership()


def _ready_once(n_port_http) -> tuple:
    """探测一次某节点的 /health/ready，返回 (HTTP 状态码, JSON 体或 None)。"""

    try:
        res = requests.get(f"http://127.0.0.1:{n_port_http}/health/ready", timeout=1)
    except requests.RequestException:
        return None, None
    try:
        return res.status_code, res.json()
    except ValueError:
        return res.status_code, None


def _wait_ready_ok(map_http, v_nodes, n_timeout=90.0) -> None:
    """等一组节点都 /health/ready=200。"""

    tp_deadline = time.monotonic() + n_timeout
    while time.monotonic() < tp_deadline:
        if all(_ready_once(map_http[str_node])[0] == 200 for str_node in v_nodes):
            return
        time.sleep(0.1)
    raise AssertionError(f"{v_nodes} 未在 {n_timeout:.0f}s 内就绪："
                         + repr({n: _ready_once(map_http[n]) for n in v_nodes}))


def _wait_learner_not_ready(map_http, str_node, n_timeout=90.0) -> dict:
    """等 learner 明确以 node_not_member 拒绝就绪（既不就绪、也不是进程没起来）。

    只统计一个稳定的 503 + database_detail=node_not_member 快照；超时视为现场不符合预期。
    """

    tp_deadline = time.monotonic() + n_timeout
    js_last = None
    while time.monotonic() < tp_deadline:
        n_code, js_body = _ready_once(map_http[str_node])
        js_last = (n_code, js_body)
        if n_code == 503 and isinstance(js_body, dict) and \
                js_body.get("database_detail") == "node_not_member":
            return js_body
        time.sleep(0.1)
    raise AssertionError(f"{str_node} 未在 {n_timeout:.0f}s 内呈现 learner 未就绪态：{js_last!r}")


def test_cluster_promote_replacement_three_remove_old_learner_promote(
        tmp_path, capfd, monkeypatch):
    """3 投票 → 移除旧成员（存活 2）→ 新 ID 以 learner 加入 → 受守卫的替换晋升回 3 投票。

    现场一律"停机离线入队 → 启动提交 → 停机复查"，且以**已提交 conf**（不止 QUEUED）为判据：

    1. 三名真投票成员播种；离线在各当前投票成员上各入队一条 remove(node-3)，启动后提交，
       存活的 node-1/node-2 保持两票 quorum(=floor(2/2)+1=2 与旧 3 票相同)。
    2. 新 ID node-4 从真正空库以 RAFT_SEED_MODE=join-learner 加入（CLUSTER_NODES 含当前
       投票者 + 自身，端点表给全部）。先离线在各投票者上 add-learner(node-4)，再让 node-4
       一起在线追赶；运行期断言 node-4 明确以 node_not_member 不就绪（learner 非投票成员）。
    3. 停机在各投票者上入队 promote-replacement --retired node-3 --target node-4：走独立
       原生命令并下发已提交配置索引。启动后只有提交成功、node-4 变投票成员才就绪；复查
       voters=[node-1,node-2,node-4]、node-3 不在任何集合、learners 为空、conf_index 增长。

    Capability 说明：升票侧对 target 的节点命令版本查询（membershipCommandVersion）在本链路
    被真实行使——替换晋升能提交即证明当前投票者能从新 learner 读到其能力。已应用命令版本
    水位 >=5 时要求**全体**目标节点上报能力的分支未在此覆盖：把水位抬到 5 需要在同一集群
    apply 一条 cv>=5 的业务命令（不是成员变更路径），与本用例关注点无关；该分支由版本矩阵/
    引擎单测覆盖。此处标注为已知限制，不假装覆盖。
    """

    k_three = ["node-1", "node-2", "node-3"]
    str_new = "node-4"
    v_survivors = ["node-1", "node-2"]
    v_joiner_cluster = [*v_survivors, str_new]
    path_base = tmp_path / "cluster-replacement"
    map_root = {str_node: path_base / str_node for str_node in [*k_three, str_new]}
    map_rpc = {str_node: sp_server.free_port() for str_node in [*k_three, str_new]}
    map_http = {str_node: sp_server.free_port() for str_node in [*k_three, str_new]}

    def _offline(str_node, v_cluster, v_endpoints):
        """按该节点的真实当前成员集与完整端点表准备离线引导环境。"""

        _use_node_env(monkeypatch, map_root, map_rpc, str_node,
                      v_cluster=v_cluster, v_endpoints=v_endpoints)

    v_procs = []
    try:
        # 0) 三投票成员播种：node-1/node-2/node-3。首次空库显式 bootstrap。
        v_procs = _launch_nodes(map_root, map_rpc, map_http, k_three, "sp-w5cli-repl",
                                v_cluster=k_three)
        _stop_nodes(v_procs)
        v_procs = []
        # 现场成员集是三投票成员；端点表同集，不能沿用固定 k_voters（否则 drift 误判）。
        _offline("node-1", k_three, k_three)
        js_membership = _read_membership(map_root["node-1"], capfd)
        assert sorted(js_membership.get("voters")) == k_three, js_membership
        assert js_membership.get("learners") == [], js_membership
        assert js_membership.get("drift") is False, js_membership

        # 1) 移除 node-3：离线在全部当前投票成员（含 node-3）上各入队一条；启动存活成员提交。
        for str_peer in k_three:
            _offline(str_peer, k_three, k_three)
            n_code, str_out, str_err = _run_cli(
                ["cluster", "remove", "node-3"], map_root[str_peer], capfd)
            assert n_code == 0, f"{str_peer} {str_out}{str_err}"
            assert json.loads(str_out).get("status") == "QUEUED", str_out
        # 入队 != 生效：重启前已提交 conf 仍是三投票成员。
        _offline("node-1", k_three, k_three)
        assert sorted(_read_membership(map_root["node-1"], capfd).get("voters")) == k_three
        # 已播种的重启：不传 seed hint（既有 seedConfState 对已播种库为空操作）。
        v_procs = _launch_nodes(map_root, map_rpc, map_http, v_survivors,
                                "sp-w5cli-repl", v_wait_ready=v_survivors,
                                v_cluster=k_three,
                                map_seed_mode={str_node: None for str_node in v_survivors})
        _stop_nodes(v_procs)
        v_procs = []
        # 已提交投票集现为两名存活成员；端点表仍含 node-3（它仍在 CLUSTER_NODES 内）。
        _offline("node-1", v_survivors, k_three)
        js_after_remove = _read_membership(map_root["node-1"], capfd)
        assert sorted(js_after_remove.get("voters")) == v_survivors, js_after_remove
        assert js_after_remove.get("learners") == [], js_after_remove
        assert js_after_remove.get("conf_index", 0) >= 1, js_after_remove
        assert js_after_remove.get("committed_conf_index") == js_after_remove.get("conf_index"), \
            js_after_remove

        # 2) 新 ID 以 learner 加入：离线在各投票者上 add-learner(node-4)。
        #    离线现场：已提交 voters=存活成员、无 learner；端点表提前含 node-4。
        v_endpoints_all = [*v_survivors, str_new]
        for str_peer in v_survivors:
            _offline(str_peer, v_survivors, v_endpoints_all)
            n_code, str_out, str_err = _run_cli(
                ["cluster", "add-learner", str_new], map_root[str_peer], capfd)
            assert n_code == 0, f"{str_peer} {str_out}{str_err}"
            assert json.loads(str_out).get("status") == "QUEUED", str_out

        # 运行期：node-4 从真正空库以唯一 learner 加入（join-learner）；已播种的存活成员
        # 重启不传 seed hint（配置已被持久化采纳）。投票者端点表含 node-4，其 CLUSTER_NODES
        # 仍是当前投票集；node-4 的 CLUSTER_NODES 含当前投票者 + 自身。
        map_seed_mode_join = {"node-1": None, "node-2": None, str_new: "join-learner"}
        map_cluster_join = {"node-1": v_survivors, "node-2": v_survivors,
                            str_new: v_joiner_cluster}
        map_endpoints_join = {str_node: v_endpoints_all
                              for str_node in [*v_survivors, str_new]}
        v_procs = _launch_nodes(
            map_root, map_rpc, map_http, [*v_survivors, str_new], "sp-w5cli-repl",
            v_wait_ready=v_survivors, v_cluster=v_survivors,
            map_seed_mode=map_seed_mode_join, map_endpoints=map_endpoints_join,
            map_cluster=map_cluster_join)
        # learner 明确以 node_not_member 不就绪：它还不是投票成员，不对外声称就绪。
        _wait_learner_not_ready(map_http, str_new)
        _stop_nodes(v_procs)
        v_procs = []
        # 已提交成员集现含 learner node-4：离线现场 CLUSTER_NODES=存活投票集，端点表含全部。
        _offline("node-1", v_survivors, v_endpoints_all)
        js_after_learner = _read_membership(map_root["node-1"], capfd)
        assert sorted(js_after_learner.get("voters")) == v_survivors, js_after_learner
        assert js_after_learner.get("learners") == [str_new], js_after_learner
        n_conf_after_learner = js_after_learner.get("committed_conf_index")
        assert isinstance(n_conf_after_learner, int) and n_conf_after_learner >= 2, \
            js_after_learner

        # 3) 受守卫的替换晋升：--retired node-3 --target node-4，下发已提交配置索引。
        for str_peer in v_survivors:
            _offline(str_peer, v_survivors, v_endpoints_all)
            n_code, str_out, str_err = _run_cli(
                ["cluster", "promote-replacement",
                 "--retired", "node-3", "--target", str_new], map_root[str_peer], capfd)
            assert n_code == 0, f"{str_peer} {str_out}{str_err}"
            js_queued = json.loads(str_out)
            assert js_queued.get("status") == "QUEUED", js_queued

        # 入队 != 生效：重启前仍是 node-4 learner、投票集尚未出现 node-4。
        _offline("node-1", v_survivors, v_endpoints_all)
        js_before_promote = _read_membership(map_root["node-1"], capfd)
        assert js_before_promote.get("learners") == [str_new], js_before_promote
        assert str_new not in (js_before_promote.get("voters") or []), js_before_promote

        # 启动并等待：node-4 变为投票成员后才会就绪。至此前三节点都已有盘上状态，
        # 一律不传 seed hint（join-learner 只允许从真正空的 Raft 状态加入，重启再传会拒绝）。
        map_seed_mode_restart = {str_node: None for str_node in [*v_survivors, str_new]}
        v_procs = _launch_nodes(
            map_root, map_rpc, map_http, [*v_survivors, str_new], "sp-w5cli-repl",
            v_wait_ready=v_survivors, v_cluster=v_survivors,
            map_seed_mode=map_seed_mode_restart, map_endpoints=map_endpoints_join,
            map_cluster=map_cluster_join)
        _wait_ready_ok(map_http, [str_new])
        _stop_nodes(v_procs)
        v_procs = []

        # 最终已提交投票集为三成员；CLUSTER_NODES（播种列表）仍是原投票集 —— 预期漂移。
        _offline("node-1", v_survivors, v_endpoints_all)
        js_final = _read_membership(map_root["node-1"], capfd)
        assert sorted(js_final.get("voters")) == [*v_survivors, str_new], js_final
        assert js_final.get("learners") == [], js_final
        # 旧 ID 不在任何角色里。
        assert "node-3" not in (js_final.get("voters") or []), js_final
        assert "node-3" not in (js_final.get("learners") or []), js_final
        assert js_final.get("conf_index", 0) > n_conf_after_learner, js_final
        assert js_final.get("committed_conf_index") == js_final.get("conf_index"), js_final
    finally:
        _stop_nodes(v_procs)


def test_multi_node_without_seed_mode_is_refused(tmp_path):
    """生产二进制：多节点 CLUSTER_NODES 但未选 RAFT_SEED_MODE 的空白配置必须拒绝启动。

    外部默认 kAutomatic 只能单节点自举；多节点必须显式 bootstrap / join-learner，不靠空白
    推断。这里用独立临时根与两个端点起步，断言进程非 0 退出且日志点名播种策略，而不是悄悄
    退化成单节点。
    """

    path_root = tmp_path / "cluster-no-seed"
    path_root.mkdir()
    str_log = path_root / "no-seed.log"
    path_out = path_root / "no-seed-stdout.log"
    # node-1 的 RPC 端口显式分配并同时写进端点与本节点的 NODE_RPC_PORT：绑定端口必须一致，
    # 否则会在播种判定之前先以端口不一致失败，掩盖本用例真正要测的判据。
    n_rpc_node1 = sp_server.free_port()
    n_rpc_node2 = sp_server.free_port()
    map_env = {
        **os.environ,
        "STORAGE_ROOT": str(path_root),
        "NODE_ID": "node-1",
        "CLUSTER_NODES": "node-1,node-2",
        "CLUSTER_NODE_ENDPOINTS": (
            f"node-1=127.0.0.1:{n_rpc_node1},node-2=127.0.0.1:{n_rpc_node2}"),
        "NODE_RPC_ADDRESS": "127.0.0.1",
        "NODE_RPC_PORT": str(n_rpc_node1),
        "LISTEN_ADDRESS": "127.0.0.1",
        "PORT": str(sp_server.free_port()),
        "LOG_PATH": str(str_log),
    }
    # 明确不设置 RAFT_SEED_MODE（也不沿用父环境的同名变量，避免外部注入掩盖判据）。
    map_env.pop("RAFT_SEED_MODE", None)
    # stdout/stderr 落盘便于失败时取证（不接 DEVNULL），退出后统一关闭句柄。
    h_out = open(path_out, "w")
    proc = subprocess.Popen([str(sp_server.server_bin())], env=map_env,
                            stdout=h_out, stderr=subprocess.STDOUT)
    try:
        try:
            n_exit = proc.wait(timeout=15)
        except subprocess.TimeoutExpired:
            proc.terminate()
            try:
                proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait(timeout=5)  # 回收僵尸，避免用例残留子进程。
            str_diag = path_out.read_text(encoding="utf-8", errors="replace")
            raise AssertionError(f"多节点空白配置未拒绝启动（进程仍在运行）：{str_diag}")
    finally:
        h_out.close()
    assert n_exit != 0, "多节点空白配置应当拒绝启动"
    str_text = str_log.read_text(encoding="utf-8", errors="replace") if str_log.exists() else ""
    if not str_text:
        str_text = path_out.read_text(encoding="utf-8", errors="replace")
    # 判据是"多节点必须显式选择播种模式"这条拒绝原因，而不是任意含 RAFT_SEED_MODE 的日志行。
    assert "RAFT_SEED_MODE" in str_text and "多台节点" in str_text, str_text
    # 不得悄悄退化成单节点自举，也不应是被"缺少节点 RPC"先行拒绝（那是另一种构建差异）。
    assert "multi_node_requires_rpc" not in str_text, str_text
