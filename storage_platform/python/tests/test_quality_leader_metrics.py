"""Follower HTTP requests and per-process QC counters on a real Raft cluster."""
from __future__ import annotations

import json
import shutil
import subprocess
import types

import cluster_membership_smoke as smoke
import qc_multimodal_flow as multimodal
import sp_server
from test_quality_workflow import _flow, _login, _request, k_password


k_recheck = "sp_quality_recheck_total"
k_late_result = "sp_quality_late_result_total"


def test_quality_metrics_belong_to_committing_leader(tmp_path):
    server_bin = sp_server.server_bin_or_skip()
    seeder = server_bin.with_name("engine-workflow-unit")
    assert seeder.is_file(), f"Build engine-workflow-unit alongside {server_bin}"
    cluster = smoke.Cluster(tmp_path / "cluster", server_bin)
    evidence = {}
    try:
        cluster.bootstrap_all()
        seed = cluster.m_map_root[smoke.k_nodes[0]]
        sp_server.bootstrap_user("qc-metric-admin", k_password, [(smoke.k_project, True)],
                                 seed, b_admin=True)
        subprocess.run([str(seeder), "--seed-late-quality-task", str(seed), smoke.k_project],
                       check=True, timeout=30)
        for node in smoke.k_nodes[1:]:
            shutil.copytree(seed, cluster.m_map_root[node], dirs_exist_ok=True)

        cluster.start_all()
        assert cluster.wait_ready(smoke.k_nodes)
        leader = cluster.wait_leader(smoke.k_nodes)
        assert leader is not None
        follower = next(node for node in smoke.k_nodes if node != leader)
        nodes = {
            node: types.SimpleNamespace(
                root=tmp_path, endpoint=cluster.http_url(node, ""), project=smoke.k_project)
            for node in smoke.k_nodes
        }
        headers = _login(nodes[leader], "qc-metric-admin")
        for server in nodes.values():
            server.headers = headers
        fixture = multimodal.seed_awaiting_review(nodes[leader], headers)
        evidence["leader"] = leader
        evidence["follower"] = follower
        evidence["process_ids"] = {node: proc.pid for node, proc in cluster.m_map_proc.items()}
        assert len(set(evidence["process_ids"].values())) == len(smoke.k_nodes)

        evidence["http_endpoints"] = {node: server.endpoint for node, server in nodes.items()}

        def counters():
            snapshots = {}
            for node in smoke.k_nodes:
                metrics = cluster.metrics(node)
                assert k_recheck in metrics and k_late_result in metrics, (node, metrics)
                snapshots[node] = {name: metrics[name] for name in (k_recheck, k_late_result)}
            return snapshots

        def expect_counts(stage, recheck, late):
            evidence[stage] = counters()
            expected = {
                node: {k_recheck: values[k_recheck] + (recheck if node == leader else 0),
                       k_late_result: values[k_late_result] + (late if node == leader else 0)}
                for node, values in evidence["before"].items()
            }
            assert evidence[stage] == expected, evidence
            assert cluster.wait_leader(smoke.k_nodes, n_timeout=5) == leader

        evidence["before"] = counters()
        current = fixture["flow"]
        recheck_path = f"/v1/quality/packages/{fixture['package_id']}/episodes/0/actions/recheck"
        recheck_body = {"expected_revision": current["revision"], "round": current["round"],
                        "qc_ref": current["qc_ref"], "reason": "verify forwarded recheck"}
        result = _request(nodes[follower], "POST", recheck_path, recheck_body,
                          str_key="leader-metric-recheck").json()
        assert result["generation"] == current["generation"] + 1
        assert result["task_id"] != current["task_id"]
        assert "recheck_created" not in result
        expect_counts("after_recheck", 1, 0)
        replay = _request(nodes[follower], "POST", recheck_path, recheck_body,
                          str_key="leader-metric-recheck").json()
        assert replay == result
        expect_counts("after_replay", 1, 0)

        # This result package belongs to another task. The old task's completion settles
        # as FAILED, while the newer round keeps its own task and state.
        old_task = "a" * 32
        late_package = "c" * 32
        before_flow = _flow(nodes[leader], late_package)
        complete_path = f"/v1/conversions/{old_task}/complete"
        complete_body = {"worker_id": "late-qc-worker", "result_package_id": fixture["qc_package"],
                         "result_version": fixture["qc_version"],
                         "converter_version": multimodal.k_converter_version}
        late = _request(nodes[follower], "POST", complete_path, complete_body).json()
        assert late["task_id"] == old_task and late["state"] == "FAILED"
        assert "late_result" not in late
        for server in nodes.values():
            assert _flow(server, late_package) == before_flow
            stored = _request(server, "GET", f"/v1/conversions/{old_task}").json()
            assert stored["state"] == "FAILED"
        expect_counts("after_late_result", 1, 1)
        _request(nodes[follower], "POST", complete_path, complete_body, n_expected=409)
        expect_counts("after_late_retry", 1, 1)
    finally:
        cluster.stop_all()
        (tmp_path / "quality-leader-metrics.json").write_text(json.dumps(evidence, indent=2) + "\n")
