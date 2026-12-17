"""成员变更三节点集群验收的 pytest 入口（A8 / A9 / A15）。

判据与现场构造全部在 `cluster_membership_smoke.py`（独立脚本，也可直接运行）；
这里只把三个场景各暴露为一条用例，便于用 pytest 选择器单独跑、并在 CI 的 pytest
作业里被自动收集。

需要**启用节点 RPC** 的构建（configure 必须打印 `节点 RPC: 启用`）：
多节点 Raft 无 gRPC 事实无法成 quorum，本用例会直接失败而不是跳过。
二进制经 `SP_TEST_SERVER_BIN` 指定（缺失时按 sp_server 的既有口径跳过）。

A8 的"被移除节点写请求必须是终态 503 `node_not_member`（docs/api.md）"在基线上
**未满足**：实际返回可重试的 503 `service_unavailable`。这里不对整条用例打
xfail——只在**失败项恰好是这一条已知契约缺陷**时用 `pytest.xfail` 标注，
其它任何回归仍然照常打红。清单写在 `k_map_known_defects`，缺陷修好后该用例自动转绿。
"""

from __future__ import annotations

import cluster_membership_smoke as smoke
import pytest
import sp_server

sp_server.server_bin_or_skip()
smoke.node_rpc_or_skip()

# 已知基线缺陷 → 期望的失败前缀。只允许"恰好这些项失败"时转 xfail。
k_map_known_defects = {
    "a8": (
        "A8 被移除旧 Leader 的写请求 503 node_not_member",
        "已知契约缺陷：认证阶段的 ensureFreshRead() 在被移除节点上先失败并返回可重试的 "
        "503 service_unavailable，永远到不了 commit() 的 node_not_member 门；"
        "契约见 docs/api.md「被移除节点（503 node_not_member）」。",
    ),
}


def _run_scenario(tmp_path, str_name: str) -> None:
    v_failures: list[str] = []

    def check(b_cond, str_what):
        if not b_cond:
            v_failures.append(str_what)

    smoke.k_scenarios[str_name](tmp_path / str_name, sp_server.server_bin(), check)
    if not v_failures:
        return
    opt_known = k_map_known_defects.get(str_name)
    if opt_known is not None:
        str_prefix, str_reason = opt_known
        v_other = [str_item for str_item in v_failures if not str_item.startswith(str_prefix)]
        if not v_other:
            pytest.xfail(str_reason + " 失败项：" + "；".join(v_failures))
    assert not v_failures, "以下判据失败：\n- " + "\n- ".join(v_failures)


def test_a8_remove_current_leader_self(tmp_path):
    """A8：Leader 提交对自身的移除后，其余两节点选出新 Leader 并继续读写。"""
    _run_scenario(tmp_path, "a8")


def test_a9_removed_node_reconnect_does_not_raise_term(tmp_path):
    """A9：被移除节点重连后自增 term 不抬高现集群 current_term，RPC 在身份层被拒。"""
    _run_scenario(tmp_path, "a9")


def test_a15_membership_change_keeps_placement_bytes(tmp_path):
    """A15：成员变更前后全部 4096 个 PG 的 QueryPlacement 输出逐字节相同。"""
    _run_scenario(tmp_path, "a15")


def test_follower_queued_membership_change_hands_off_to_new_leader(tmp_path):
    """原节点重启成 Follower 后，离线入队的成员变更应跨 Leader 转交生效并清空队列。"""
    import time

    cl = smoke.Cluster(tmp_path / "handoff", sp_server.server_bin())
    cl.bootstrap_all()
    try:
        cl.start_all()
        assert cl.wait_ready(smoke.k_nodes, 60)
        old = cl.wait_leader(smoke.k_nodes, 30)
        assert old in smoke.k_nodes
        remain = [n for n in smoke.k_nodes if n != old]

        cl.stop_all()
        rc, out, err = cl.enqueue_change(old, remain)
        assert rc == 0, f"enqueue_change failed: rc={rc} out={out} err={err}"

        for n in remain:
            cl.start(n)
        new_leader = cl.wait_leader(remain, 30)
        assert new_leader in remain

        cl.start(old)
        tp_deadline = time.monotonic() + 20.0
        b_converged = False
        while time.monotonic() < tp_deadline:
            mem = cl.probe_membership(remain[0])
            st_old, body_old = cl.ready(old)
            m_old = cl.metrics(old)
            if (
                mem is not None
                and sorted(mem.get("voters", [])) == sorted(remain)
                and m_old.get("sp_admin_queue_pending") == 0.0
                and st_old == 503
                and body_old.get("database_detail") == "node_not_member"
            ):
                b_converged = True
                break
            time.sleep(0.25)
        assert b_converged, (
            f"handoff did not converge: mem={cl.probe_membership(remain[0])} "
            f"ready={cl.ready(old)} metrics={cl.metrics(old)}"
        )
    finally:
        cl.stop_all()
