"""upgrade_matrix 编排器与产物判据的单元测试：fake 子进程/临时目录，不启动真实集群。

覆盖：默认矩阵顺序、dry-run 只打印不执行、缺 N-1/N-2 必须 exit 2（不得 skip 成 0）、
子步骤失败/超时向汇总传播、退出码 0 但产物缺字段仍判 FAIL、--current-only 不需要历史
二进制、manifest/自动发现两种 release 目录布局。

真实三节点 smoke 由 ``python3 scripts/upgrade_matrix.py --current-only`` 单独执行；本文件
只验证编排语义，替换 ``run_command`` 后不会派生任何 storage-server。
"""

from __future__ import annotations

import hashlib
import json
import os
from pathlib import Path
from types import SimpleNamespace

import pytest

k_case_names = ["n-1-to-current", "n-2-to-current", "current-only", "snapshot-format",
                "cv-watermark", "direct-voter", "cold-rollback"]
k_collection_case = "collection-cv-upgrade"
k_all_case_names = [*k_case_names, k_collection_case]


@pytest.fixture()
def matrix(monkeypatch):
    monkeypatch.syspath_prepend(str(Path(__file__).resolve().parents[2] / "scripts"))
    import upgrade_matrix

    return upgrade_matrix


def sha256_file(path_file: Path) -> str:
    return hashlib.sha256(Path(path_file).read_bytes()).hexdigest()


@pytest.fixture()
def current_bin(tmp_path):
    path_bin = tmp_path / "current-storage-server"
    path_bin.write_text("#!/bin/sh\nexit 0\n", encoding="utf-8")
    path_bin.chmod(0o755)
    return path_bin


@pytest.fixture()
def release_dir(tmp_path):
    path_dir = tmp_path / "releases"
    for str_label, str_content in (("n-1", "#!/bin/sh\nexit 0\n# n-1\n"),
                                   ("n-2", "#!/bin/sh\nexit 0\n# n-2\n")):
        path_node = path_dir / str_label
        path_node.mkdir(parents=True)
        path_bin = path_node / "storage-server"
        path_bin.write_text(str_content, encoding="utf-8")
        path_bin.chmod(0o755)
    return path_dir


def set_collection_prereqs(monkeypatch, release_dir: Path, current_bin: Path) -> str:
    """写入带旧 cv16 来源重建证据的 manifest，并钉住候选提交/二进制 SHA。"""
    str_old = sha256_file(release_dir / "n-1" / "storage-server")
    (release_dir / "manifest.json").write_text(json.dumps({"releases": [
        {"label": "n-1", "path": "n-1/storage-server", "sha256": str_old,
         "command_version": 16,
         "source_commit": "2e9dc9d5f0bd45625d58ad47ed1eb5a61855e513",
         "source_kind": "historical-source-build"},
        {"label": "n-2", "path": "n-2/storage-server"}]}), encoding="utf-8")
    monkeypatch.setenv("SP_UPGRADE_BASELINE_COMMIT", "a" * 40)
    monkeypatch.setenv("SP_UPGRADE_CANDIDATE_SHA256", sha256_file(current_bin))
    return str_old


def valid_artifact(str_name: str, path_current: Path, path_release: Path | None) -> dict:
    """每个组合一份满足全部结构判据的最小产物；字段名与探针/演练一致。"""
    str_new = sha256_file(path_current)
    str_old = sha256_file(path_release) if path_release else "0" * 64
    js_objects = [{"blob_id": "blob-1", "sha256": "a" * 64, "size": 128,
                   "replicas_verified": 3, "replica_nodes": ["node-1", "node-2", "node-3"]},
                  {"blob_id": "blob-2", "sha256": "b" * 64, "size": 128,
                   "replicas_verified": 3, "replica_nodes": ["node-1", "node-2", "node-3"]}]
    if str_name in ("n-1-to-current", "n-2-to-current"):
        return {"passed": True,
                "binaries": {"old": {"sha256": str_old}, "new": {"sha256": str_new}},
                "acknowledged_objects": 5,
                "verified_physical_replicas_per_object": 3,
                "phases": [{"phase": "all-old"}, {"phase": "upgrade-node-1-ready"},
                           {"phase": "all-new-restart"}],
                "cold_rollback": {"restored_baseline_objects": 2,
                                  "post_backup_acknowledged_objects_not_restored": 3,
                                  "post_backup_absence_checks": 9}}
    if str_name == "current-only":
        return {"scope": "three-node-current",
                "binaries": {"current": {"sha256": str_new}},
                "nodes": ["node-1", "node-2", "node-3"], "ready": True,
                "leader": "node-1",
                "watermark": {"value": 7, "all_equal": True,
                              "per_node": {"node-1": 7, "node-2": 7, "node-3": 7}},
                "snapshot": {"has_format_3": True, "overall_healthy": True,
                             "all_new_healthy": True, "records": 123,
                             "formats": [3, 2, 2],
                             "nodes": [{"node": "node-1", "status": "healthy",
                                        "format": 3, "records": 123}]},
                "objects": js_objects,
                "restart": {"watermark_persisted": True, "objects_readable": True,
                            "read_nodes": 3}}
    if str_name == "snapshot-format":
        return {"scope": "mixed-version-snapshot-format",
                "binaries": {"old": {"sha256": str_old}, "new": {"sha256": str_new}},
                "old_snapshot": {"nodes": [{"node": "node-1", "format": 2,
                                            "status": "healthy", "records": 40}]},
                "upgraded_snapshot": {"nodes": [{"node": "node-1", "format": 3,
                                                 "status": "healthy", "records": 120}],
                                      "formats": [3, 2, 2], "has_format_3": True,
                                      "all_new_healthy": True, "records": 120},
                "snapshot_roundtrip_read": True,
                "objects": js_objects,
                "phases": ["all-old", "upgrade-node-1", "all-new-snapshot-restart"]}
    if str_name == "cv-watermark":
        return {"scope": "mixed-version-cv-watermark",
                "binaries": {"old": {"sha256": str_old}, "new": {"sha256": str_new}},
                "old_watermark": {"value": 2, "all_equal": True},
                "new_watermark": {"value": 7, "all_equal": True,
                                  "per_node": {"node-1": 7, "node-2": 7, "node-3": 7}},
                "persisted": True,
                "old_binary_reintroduced": {"node": "node-1", "ready_status": 503,
                                            "apply_halted": 1, "replay_rejected": True},
                "objects": js_objects,
                "phases": ["all-old", "upgrade-node-1", "old-binary-replay-rejected"]}
    if str_name == "direct-voter":
        return {"scope": "four-node-direct-voter",
                "binaries": {"current": {"sha256": str_new}},
                "initial_voters": ["node-1", "node-2", "node-3"],
                "final_voters": ["node-1", "node-2", "node-3", "node-4"],
                "learners": [], "direct_add": True, "conf_index": 18,
                "committed_conf_index": 18, "nodes_agree": True,
                "queue_entry": {"op": "cluster_change_membership", "state": "pending"},
                "objects": [{**js_object, "replicas_verified": 4} for js_object in js_objects],
                "quorum_write": {"offline_voter": "node-2",
                                 "active": ["node-1", "node-3", "node-4"],
                                 "acknowledged": True, "objects": ["blob-1"]},
                "restart": {"voters_persisted": True, "objects_readable": True}}
    if str_name == "cold-rollback":
        return {"scope": "mixed-version-cold-rollback",
                "binaries": {"old": {"sha256": str_old}, "new": {"sha256": str_new}},
                "baseline_objects": ["blob-1"], "post_backup_objects": ["blob-2"],
                "restored_baseline_present": True, "post_backup_absent": True,
                "post_backup_absence_checks": 6,
                "restored_binary": {"sha256": str_old},
                "replicas_verified": 3,
                "phases": ["all-old-cold-backup", "upgrade-node-1",
                           "cold-restore-old-binary"]}
    raise AssertionError(f"unknown case {str_name}")


def collection_artifact(js_matrix, str_baseline: str, str_old: str, str_new: str) -> dict:
    """满足 P0 collection-cv-upgrade 全部结构判据的合成产物（仅校验器单元范围）。"""
    v_nodes = ["node-1", "node-2", "node-3"]

    def node(str_sha: str, n_cv: int, n_watermark: int, str_leader: str = "node-1") -> dict:
        return {"binary_sha256": str_sha, "command_version": n_cv,
                "watermark": n_watermark,
                "membership": {"voters": list(v_nodes), "learners": [],
                               "leader_id": str_leader, "conf_index": 5,
                               "committed_conf_index": 5}}

    js_stages = {str_name: {"status": "settled"}
                 for str_name in js_matrix.k_collection_required_stages}
    js_stages["old-cv16-reopen-rejected"] = {"status": "settled"}
    str_artifact_sha = "d" * 64
    js_artifact_pin = {"package_id": "pkg-feedback", "version": 1,
                       "manifest_digest": "e" * 64,
                       "path": "plan-feedback.json",
                       "sha256": str_artifact_sha}
    return {
        "scope": "collection-cv-upgrade",
        "baseline_commit": str_baseline,
        "candidate_sha256": str_new,
        "binaries": {"old": {"sha256": str_old, "command_version": 16},
                     "new": {"sha256": str_new, "command_version": 22}},
        "stages": js_stages,
        "old_cluster": {"nodes": {str_node: node(str_old, 16, 16)
                                  for str_node in v_nodes},
                        "membership_agree": True, "leader": "node-1",
                        "watermark_all_equal": True},
        "mixed": {
            "voters": list(v_nodes), "learners": [],
            "node_versions": {"node-1": 16, "node-2": 22, "node-3": 22},
            "leader": "node-2", "leader_command_version": 22,
            "leader_term": 7,
            "old_member": "node-1", "old_member_online": True,
            "all_three_live": True,
            "old_member_membership": {"command_version": 16,
                                      "voters": list(v_nodes),
                                      "learners": [],
                                      "conf_index": 5,
                                      "committed_conf_index": 5},
            "rejection": {"rejected": True, "status": 503,
                          "code": "cluster_version_too_old"},
            "no_append": {"metric": js_matrix.k_propose_appended_metric,
                          "leader": "node-2", "term_before": 7, "term_after": 7,
                          "auth_only_delta": 1,
                          "business_write_raw_delta": 2,
                          "business_write_business_delta": 1,
                          "rejected_raw_delta": 1,
                          "business_append_delta": 0},
            "no_promote": {"conf_index_before": 5, "conf_index_after": 5,
                           "committed_conf_index_before": 5,
                           "committed_conf_index_after": 5},
            "no_mutation": {"listing_before": {"count": 0, "ids": []},
                            "listing_after": {"count": 0, "ids": []},
                            "listing_unchanged": True}},
        "writes": {
            "cv17": {"operation": "collection_task_v1", "status": 201,
                     "record_id": "task-17"},
            "cv18": {"operation": "collection_task_v2", "status": 200,
                     "record_id": "task-18"},
            "cv19": {"operation": "collection_task_plan_v1", "status": 201,
                     "record_id": "task-19",
                     "source_plan_sha256": "c" * 64,
                     "source_plan_prepared_on_cv16": True},
            "cv20": {"operation": "collection_task_attribution_v1", "status": 200,
                     "record_id": "attr-20"},
            "cv21": {"operation": "collection_task_attribution_v2", "status": 200,
                     "record_id": "attr-21"},
            "cv22": {"operation": "collection_task_order_report_v1", "status": 200,
                     "record_id": "report-22", "reported_attempt_count": 2,
                     "coverage": "partial"}},
        "all_new": {"nodes": {str_node: node(str_new, 22, 22, "node-2")
                              for str_node in v_nodes},
                    "membership_agree": True, "leader": "node-2",
                    "watermark": {"value": 22, "all_equal": True}},
        "feedback": {
            "record_seq": 9, "plan_id": "plan-1", "revision": 1,
            "origin": {"collection_task_id": "task-19",
                       "collection_task_revision": 1,
                       "closure_id": "closure-1",
                       "collection_batch_id": "batch-1"},
            "artifact": js_artifact_pin,
            "artifact_sha256": str_artifact_sha,
            "qualified_count_before": 0, "qualified_count_after": 1,
            "replay": {"new_idempotency_key": True, "record_seq": 9,
                       "qualified_count": 1, "recollection_records": 1,
                       "same_origin": True, "same_artifact_sha256": True,
                       "first_receipt_artifact_sha256": str_artifact_sha,
                       "replay_receipt_artifact_sha256": str_artifact_sha},
            "ledger": {"records_before": 3, "records_after": 4,
                       "duplicate_credit": False}},
        "snapshot": {
            "victim": "node-3", "frozen_before_receipt": True,
            "source_export": {"event": "engine.raft_snapshot", "index": 120,
                              "term": 7},
            "receipt_commit_index": 110,
            "leader_applied_at_receipt": 110,
            "leader_applied_after_fill": 120,
            "leader_commit_after_fill": 120,
            "victim_offline": {"last_index": 80, "last_applied": 80,
                               "snapshot_index": 0, "snapshot_term": 0,
                               "strictly_below": True},
            "install_ack": {"event": js_matrix.k_snapshot_install_event,
                            "node_id": "node-2", "peer": "node-3",
                            "snapshot_index": 120, "chunked": False},
            "victim_after": {"snapshot_index": 120, "snapshot_term": 7,
                             "last_applied": 120,
                             "local_receipt_readable": True,
                             "local_qualified_count": 1,
                             "local_artifact_matches": True},
            "term_matches_source_export": True, "self_export_disabled": True},
        "failover": {
            "leader_before": "node-2", "leader_after": "node-1",
            "new_leader_replay": {"record_seq": 9,
                                  "receipt_artifact_matches": True,
                                  "ledger_cardinality_matches": True,
                                  "recollection_records": 1,
                                  "qualified_count": 1},
            "post_failover_write": {"blob_id": "blob-failover",
                                    "acknowledged": True,
                                    "replicas_verified": 3},
            "restart": {"all_ready": True, "watermark": 22,
                        "receipt_readable": True, "objects_readable": True}},
        "old_reopen": {"rejected": True, "required_command_version": 22,
                       "supported_command_version": 16,
                       "startup_event": {"event": "engine.command_version_rejected"}},
        "credentials_redacted": True,
    }


def collection_expected(str_old: str, str_new: str,
                        str_baseline: str = "a" * 40) -> dict:
    return {"old_sha256": str_old, "current_sha256": str_new,
            "candidate_sha256": str_new, "baseline_commit": str_baseline,
            "old_command_version": 16, "new_command_version": 22}


def install_fake_run(matrix, monkeypatch, v_calls: list, path_current: Path,
                     path_release: Path | None, map_mutator: dict | None = None,
                     map_code: dict | None = None, map_timed_out: dict | None = None,
                     n_default_code: int = 0, b_write: bool = True,
                     map_release: dict | None = None):
    """替换唯一子进程入口：按 --out 文件名写产物，并记录 argv/超时/环境。"""

    def fake_run(v_argv, d_timeout, path_cwd, map_env):
        v_calls.append({"argv": list(v_argv), "timeout": d_timeout,
                        "cwd": str(path_cwd), "env": dict(map_env)})
        path_out = None
        if "--out" in v_argv:
            path_out = Path(v_argv[v_argv.index("--out") + 1])
        str_name = path_out.stem if path_out is not None else ""
        if b_write and path_out is not None and str_name in k_all_case_names:
            path_old = (map_release or {}).get(str_name, path_release)
            if str_name == k_collection_case:
                js_artifact = collection_artifact(
                    matrix,
                    os.environ.get("SP_UPGRADE_BASELINE_COMMIT", "a" * 40),
                    sha256_file(path_old),
                    sha256_file(path_current))
            else:
                js_artifact = valid_artifact(str_name, path_current, path_old)
            if map_mutator and str_name in map_mutator:
                js_mutated = map_mutator[str_name](js_artifact)
                if isinstance(js_mutated, dict):
                    js_artifact = js_mutated
            path_out.parent.mkdir(parents=True, exist_ok=True)
            path_out.write_text(json.dumps(js_artifact), encoding="utf-8")
        return matrix.CommandResult((map_code or {}).get(str_name, n_default_code),
                                    "stdout-" + str_name, "", 0.01,
                                    (map_timed_out or {}).get(str_name, False))

    monkeypatch.setattr(matrix, "run_command", fake_run)


def read_summary(path_out: Path) -> dict:
    return json.loads(path_out.read_text(encoding="utf-8"))


# ---------------------------------------------------------------------------
# dry-run / 前置门控
# ---------------------------------------------------------------------------

def test_dry_run_plans_full_matrix_without_running(matrix, monkeypatch, tmp_path,
                                                   current_bin, release_dir, capsys):
    v_calls: list = []
    monkeypatch.setattr(matrix, "run_command",
                        lambda *v_args, **map_kwargs: pytest.fail("dry-run 不得启动子进程"))
    path_out = tmp_path / "plan.json"
    n_code = matrix.main(["--dry-run", "--release-dir", str(release_dir),
                          "--current-bin", str(current_bin),
                          "--work-dir", str(tmp_path / "work"), "--out", str(path_out)])
    assert n_code == 0
    js_plan = read_summary(path_out)
    assert js_plan["dry_run"] is True
    assert js_plan["outcome"] == "planned"
    assert [js_case["name"] for js_case in js_plan["matrix"]] == k_case_names
    assert all(js_case["runnable"] for js_case in js_plan["matrix"])
    assert all(js_case["argv"] for js_case in js_plan["matrix"])
    assert not (tmp_path / "work").exists()
    str_stdout = capsys.readouterr().out
    for str_marker in ("N-1", "N-2", "快照", "cv", "voter", "回滚",
                       "dry-run：以上命令均未执行"):
        assert str_marker in str_stdout
    assert v_calls == []


def test_dry_run_marks_missing_releases_but_still_exits_zero(matrix, monkeypatch, tmp_path,
                                                             current_bin, capsys):
    monkeypatch.setattr(matrix, "run_command",
                        lambda *v_args, **map_kwargs: pytest.fail("dry-run 不得启动子进程"))
    path_out = tmp_path / "plan.json"
    n_code = matrix.main(["--dry-run", "--current-bin", str(current_bin),
                          "--work-dir", str(tmp_path / "work"), "--out", str(path_out)])
    assert n_code == 0
    js_plan = read_summary(path_out)
    map_plans = {js_case["name"]: js_case for js_case in js_plan["matrix"]}
    assert map_plans["n-1-to-current"]["runnable"] is False
    assert "n-1" in map_plans["n-1-to-current"]["blocked_reason"]
    assert map_plans["current-only"]["runnable"] is True
    assert js_plan["prerequisites"]["missing"]
    str_stdout = capsys.readouterr().out
    assert "前置缺失" in str_stdout
    assert "exit 2" in str_stdout


def test_missing_release_dir_exits_two_before_running(matrix, monkeypatch, tmp_path,
                                                       current_bin, capsys):
    monkeypatch.setattr(matrix, "run_command",
                        lambda *v_args, **map_kwargs: pytest.fail("缺前置时不得启动子进程"))
    path_out = tmp_path / "summary.json"
    n_code = matrix.main(["--current-bin", str(current_bin),
                          "--work-dir", str(tmp_path / "work"), "--out", str(path_out)])
    assert n_code == matrix.k_exit_usage
    js_summary = read_summary(path_out)
    assert js_summary["outcome"] == "blocked"
    assert any("n-1" in str_missing
               for str_missing in js_summary["prerequisites"]["missing"])
    assert any("n-1/storage-server" in str_missing
               for str_missing in js_summary["prerequisites"]["missing"])
    str_stderr = capsys.readouterr().err
    assert "exit 2" in str_stderr and "n-1" in str_stderr


def test_dry_run_with_missing_current_bin_still_exits_zero(matrix, monkeypatch, tmp_path,
                                                           capsys):
    monkeypatch.setattr(matrix, "run_command",
                        lambda *v_args, **map_kwargs: pytest.fail("dry-run 不得启动子进程"))
    path_out = tmp_path / "plan.json"
    n_code = matrix.main(["--dry-run", "--current-bin", str(tmp_path / "nope"),
                          "--work-dir", str(tmp_path / "work"), "--out", str(path_out)])
    assert n_code == 0
    js_plan = read_summary(path_out)
    assert all(js_case["runnable"] is False for js_case in js_plan["matrix"])
    assert "current-bin" in " ".join(js_plan["prerequisites"]["missing"])
    assert "exit 2" in capsys.readouterr().out


def test_missing_current_bin_exits_two(matrix, monkeypatch, tmp_path, capsys):
    monkeypatch.setattr(matrix, "run_command",
                        lambda *v_args, **map_kwargs: pytest.fail("缺当前二进制时不得启动"))
    n_code = matrix.main(["--current-only", "--current-bin", str(tmp_path / "nope"),
                          "--work-dir", str(tmp_path / "work")])
    assert n_code == matrix.k_exit_usage
    assert "current-bin" in capsys.readouterr().err


def test_selected_n2_is_gated_independently_of_n1(matrix, monkeypatch, tmp_path,
                                                  current_bin, release_dir, capsys):
    # 只有 n-1 的目录：选中 N-2 必须 exit 2，不能因为另一条组合能跑就放过。
    (release_dir / "n-2" / "storage-server").unlink()
    v_calls: list = []
    install_fake_run(matrix, monkeypatch, v_calls, current_bin,
                     release_dir / "n-1" / "storage-server")
    path_out = tmp_path / "summary.json"
    n_code = matrix.main(["--only", "n-2-to-current", "--release-dir", str(release_dir),
                          "--current-bin", str(current_bin),
                          "--work-dir", str(tmp_path / "work"), "--out", str(path_out)])
    assert n_code == matrix.k_exit_usage
    assert v_calls == []
    js_summary = read_summary(path_out)
    assert any("n-2" in str_missing
               for str_missing in js_summary["prerequisites"]["missing"])


# ---------------------------------------------------------------------------
# current-only / direct-voter：不需要历史二进制
# ---------------------------------------------------------------------------

def test_current_only_runs_without_release_dir(matrix, monkeypatch, tmp_path,
                                               current_bin, capsys):
    v_calls: list = []
    install_fake_run(matrix, monkeypatch, v_calls, current_bin, None)
    path_out = tmp_path / "summary.json"
    n_code = matrix.main(["--current-only", "--current-bin", str(current_bin),
                          "--work-dir", str(tmp_path / "work"), "--out", str(path_out)])
    assert n_code == 0
    assert len(v_calls) == 1
    v_argv = v_calls[0]["argv"]
    assert "--probe" in v_argv and "current-only" in v_argv
    assert "--release-dir" not in v_argv
    js_summary = read_summary(path_out)
    assert [js_case["name"] for js_case in js_summary["cases"]] == ["current-only"]
    assert js_summary["cases"][0]["status"] == "passed"
    assert js_summary["outcome"] == "passed"


def test_direct_voter_runs_without_historical_binaries(matrix, monkeypatch, tmp_path,
                                                       current_bin, capsys):
    v_calls: list = []
    install_fake_run(matrix, monkeypatch, v_calls, current_bin, None)
    path_out = tmp_path / "summary.json"
    n_code = matrix.main(["--only", "direct-voter", "--current-bin", str(current_bin),
                          "--work-dir", str(tmp_path / "work"), "--out", str(path_out)])
    assert n_code == 0
    assert v_calls[0]["argv"][v_calls[0]["argv"].index("--probe") + 1] == "direct-voter"
    assert read_summary(path_out)["cases"][0]["status"] == "passed"


def test_current_only_conflicts_with_only(matrix, current_bin, capsys):
    n_code = matrix.main(["--current-only", "--only", "direct-voter",
                          "--current-bin", str(current_bin)])
    assert n_code == matrix.k_exit_usage
    assert "--current-only" in capsys.readouterr().err


# ---------------------------------------------------------------------------
# 编排顺序与失败传播
# ---------------------------------------------------------------------------

def test_full_orchestration_order_and_commands(matrix, monkeypatch, tmp_path,
                                               current_bin, release_dir, capsys):
    v_calls: list = []
    map_release = {str_name: release_dir / str_label / "storage-server"
                   for str_name, str_label in (
                       ("n-1-to-current", "n-1"), ("n-2-to-current", "n-2"),
                       ("snapshot-format", "n-1"), ("cv-watermark", "n-1"),
                       ("cold-rollback", "n-1"))}
    install_fake_run(matrix, monkeypatch, v_calls, current_bin,
                     release_dir / "n-1" / "storage-server", map_release=map_release)
    path_out = tmp_path / "summary.json"
    n_code = matrix.main(["--release-dir", str(release_dir),
                          "--current-bin", str(current_bin),
                          "--work-dir", str(tmp_path / "work"), "--out", str(path_out)])
    assert n_code == 0
    assert [Path(call["argv"][1]).name for call in v_calls] == [
        "cluster_rolling_upgrade_drill.py", "cluster_rolling_upgrade_drill.py",
        "upgrade_matrix.py", "upgrade_matrix.py", "upgrade_matrix.py",
        "upgrade_matrix.py", "upgrade_matrix.py"]
    js_summary = read_summary(path_out)
    assert [js_case["name"] for js_case in js_summary["cases"]] == k_case_names
    assert js_summary["counts"]["passed"] == len(k_case_names)
    map_cases = {js_case["name"]: js_case for js_case in js_summary["cases"]}
    for str_name in k_case_names:
        assert map_cases[str_name]["status"] == "passed"
        assert map_cases[str_name]["argv"][map_cases[str_name]["argv"].index("--out") + 1]
        assert map_cases[str_name]["checks"][0]["name"] == "exit_code"
        assert all(js_check["ok"] for js_check in map_cases[str_name]["checks"])
    # N-1/N-2 各自把 --old-bin 指向对应 release，不能两条都误用 N-1。
    assert "--old-bin" in v_calls[0]["argv"]
    assert v_calls[0]["argv"][v_calls[0]["argv"].index("--old-bin") + 1] == str(
        (release_dir / "n-1" / "storage-server").resolve())
    assert v_calls[1]["argv"][v_calls[1]["argv"].index("--old-bin") + 1] == str(
        (release_dir / "n-2" / "storage-server").resolve())


def test_substep_nonzero_exit_fails_and_later_cases_still_run(matrix, monkeypatch, tmp_path,
                                                              current_bin, release_dir,
                                                              capsys):
    v_calls: list = []
    install_fake_run(matrix, monkeypatch, v_calls, current_bin,
                     release_dir / "n-1" / "storage-server",
                     map_code={"n-1-to-current": 1})
    path_out = tmp_path / "summary.json"
    n_code = matrix.main(["--only", "n-1-to-current,current-only",
                          "--release-dir", str(release_dir),
                          "--current-bin", str(current_bin),
                          "--work-dir", str(tmp_path / "work"), "--out", str(path_out)])
    assert n_code == matrix.k_exit_fail
    js_summary = read_summary(path_out)
    map_cases = {js_case["name"]: js_case for js_case in js_summary["cases"]}
    assert map_cases["n-1-to-current"]["status"] == "failed"
    assert "非零退出" in map_cases["n-1-to-current"]["failure"]
    assert map_cases["current-only"]["status"] == "passed"
    assert js_summary["counts"] == {"passed": 1, "failed": 1, "timeout": 0,
                                    "blocked": 0, "planned": 0}


def test_missing_artifact_is_failure_even_with_zero_exit(matrix, monkeypatch, tmp_path,
                                                          current_bin, capsys):
    v_calls: list = []
    install_fake_run(matrix, monkeypatch, v_calls, current_bin, None, b_write=False)
    path_out = tmp_path / "summary.json"
    n_code = matrix.main(["--only", "current-only", "--current-bin", str(current_bin),
                          "--work-dir", str(tmp_path / "work"), "--out", str(path_out)])
    assert n_code == matrix.k_exit_fail
    js_case = read_summary(path_out)["cases"][0]
    assert js_case["status"] == "failed"
    assert "缺少 JSON 产物" in js_case["failure"]


def test_timeout_is_failure_and_kills_substep(matrix, monkeypatch, tmp_path,
                                              current_bin, capsys):
    v_calls: list = []
    install_fake_run(matrix, monkeypatch, v_calls, current_bin, None,
                     map_timed_out={"current-only": True})
    path_out = tmp_path / "summary.json"
    n_code = matrix.main(["--only", "current-only", "--current-bin", str(current_bin),
                          "--case-timeout", "current-only=5",
                          "--work-dir", str(tmp_path / "work"), "--out", str(path_out)])
    assert n_code == matrix.k_exit_fail
    js_case = read_summary(path_out)["cases"][0]
    assert js_case["status"] == "timeout"
    assert js_case["timeout_seconds"] == 5
    assert "超时" in js_case["failure"]


# ---------------------------------------------------------------------------
# 产物字段不足：exit 0 也必须判 FAIL
# ---------------------------------------------------------------------------

def test_insufficient_drill_artifact_fields_fail(matrix, monkeypatch, tmp_path,
                                                 current_bin, release_dir, capsys):
    def drop_replicas(js_artifact):
        js_artifact.pop("verified_physical_replicas_per_object")
        return js_artifact

    def zero_objects(js_artifact):
        js_artifact["acknowledged_objects"] = 0
        return js_artifact

    for fn_mutator, str_expect in ((drop_replicas, "physical_replicas"),
                                   (zero_objects, "acknowledged_objects")):
        v_calls: list = []
        install_fake_run(matrix, monkeypatch, v_calls, current_bin,
                         release_dir / "n-1" / "storage-server",
                         map_mutator={"n-1-to-current": fn_mutator})
        path_out = tmp_path / f"summary-{str_expect}.json"
        n_code = matrix.main(["--only", "n-1-to-current",
                              "--release-dir", str(release_dir),
                              "--current-bin", str(current_bin),
                              "--work-dir", str(tmp_path / f"work-{str_expect}"),
                              "--out", str(path_out)])
        assert n_code == matrix.k_exit_fail
        js_case = read_summary(path_out)["cases"][0]
        assert js_case["status"] == "failed"
        assert str_expect in js_case["failure"]


@pytest.mark.parametrize("str_case,fn_mutator,str_expect", [
    ("current-only",
     lambda js: js["snapshot"].update(has_format_3=False), "snapshot_format"),
    ("current-only",
     lambda js: js["watermark"].update(all_equal=False), "watermark"),
    ("snapshot-format",
     lambda js: js["upgraded_snapshot"].update(has_format_3=False), "snapshot_format"),
    ("snapshot-format",
     lambda js: js.update(snapshot_roundtrip_read=False), "snapshot_roundtrip_read"),
    ("cv-watermark",
     lambda js: js["new_watermark"].update(value=3), "watermark"),
    ("cv-watermark",
     lambda js: js["old_binary_reintroduced"].update(replay_rejected=False),
     "old_binary_replay_rejected"),
    ("direct-voter",
     lambda js: js.update(final_voters=["node-1", "node-2", "node-3"]), "direct_add"),
    ("direct-voter",
     lambda js: js.update(learners=["node-4"]), "learners"),
    ("cold-rollback",
     lambda js: js.update(post_backup_absent=False), "post_backup_absent"),
    ("cold-rollback",
     lambda js: js.update(replicas_verified=1), "replicas_verified"),
])
def test_probe_artifact_fields_are_enforced(matrix, monkeypatch, tmp_path, current_bin,
                                            release_dir, capsys, str_case, fn_mutator,
                                            str_expect):
    v_calls: list = []
    install_fake_run(matrix, monkeypatch, v_calls, current_bin,
                     release_dir / "n-1" / "storage-server",
                     map_mutator={str_case: fn_mutator})
    path_out = tmp_path / "summary.json"
    n_code = matrix.main(["--only", str_case, "--release-dir", str(release_dir),
                          "--current-bin", str(current_bin),
                          "--work-dir", str(tmp_path / "work"), "--out", str(path_out)])
    assert n_code == matrix.k_exit_fail
    js_case = read_summary(path_out)["cases"][0]
    assert js_case["status"] == "failed"
    assert str_expect in js_case["failure"]


# ---------------------------------------------------------------------------
# release 目录布局
# ---------------------------------------------------------------------------

def test_release_identical_to_current_binary_exits_two(matrix, monkeypatch, tmp_path,
                                                       release_dir, capsys):
    # 历史版本与 current 是同一份内容：矩阵不能拿它冒充 N-1 混合版本演练。
    path_current = release_dir / "n-1" / "storage-server"
    monkeypatch.setattr(matrix, "run_command",
                        lambda *v_args, **map_kwargs: pytest.fail("同内容时不得启动"))
    path_out = tmp_path / "summary.json"
    n_code = matrix.main(["--only", "n-1-to-current", "--release-dir", str(release_dir),
                          "--current-bin", str(path_current),
                          "--work-dir", str(tmp_path / "work"), "--out", str(path_out)])
    assert n_code == matrix.k_exit_usage
    assert any("内容相同" in str_missing
               for str_missing in read_summary(path_out)["prerequisites"]["missing"])


@pytest.mark.parametrize('checksum', ['0' * 64, 'bad-checksum'])
def test_manifest_checksum_mismatch_blocks_before_execution(matrix, monkeypatch, tmp_path,
                                                           current_bin, release_dir, checksum):
    (release_dir / 'manifest.json').write_text(json.dumps({'releases': [
        {'label': 'n-1', 'path': 'n-1/storage-server', 'sha256': checksum}]}))
    monkeypatch.setattr(matrix, 'run_command', lambda *args, **kwargs: pytest.fail('坏 SHA 不得运行'))
    assert matrix.main(['--only', 'n-1-to-current', '--release-dir', str(release_dir),
                        '--current-bin', str(current_bin), '--out', str(tmp_path / 'report.json')]) == 2


def test_manifest_verified_checksum_preserves_provenance(matrix, release_dir):
    checksum = sha256_file(release_dir / 'n-1/storage-server')
    (release_dir / 'manifest.json').write_text(json.dumps({'releases': [
        {'label': 'n-1', 'path': 'n-1/storage-server', 'sha256': checksum,
         'source_kind': 'historical-source-build', 'published_release_evidence': False}]}))
    release = matrix.discover_releases(release_dir)['n-1']
    assert release.path is not None
    assert release.as_json()['provenance'] == {'checksum_verified': True,
        'source_kind': 'historical-source-build', 'published_release_evidence': False}


def test_manifest_release_dir_is_supported(matrix, monkeypatch, tmp_path, current_bin,
                                           capsys):
    path_dir = tmp_path / "releases-manifest"
    for str_label, str_rel, str_content in (
            ("n-1", "v0.0.0-dev/storage-server", "#!/bin/sh\nexit 0\n# manifest n-1\n"),
            ("n-2", "v0.0.0-dev-2/storage-server", "#!/bin/sh\nexit 0\n# manifest n-2\n")):
        path_bin = path_dir / str_rel
        path_bin.parent.mkdir(parents=True)
        path_bin.write_text(str_content, encoding="utf-8")
        path_bin.chmod(0o755)
    (path_dir / "manifest.json").write_text(json.dumps({"releases": [
        {"label": "n-1", "path": "v0.0.0-dev/storage-server",
         "version": "v0.0.0-dev", "command_version": 5},
        {"label": "n-2", "path": "v0.0.0-dev-2/storage-server",
         "version": "v0.0.0-dev-2", "command_version": 4}]}), encoding="utf-8")
    path_out = tmp_path / "plan.json"
    n_code = matrix.main(["--dry-run", "--release-dir", str(path_dir),
                          "--current-bin", str(current_bin),
                          "--work-dir", str(tmp_path / "work"), "--out", str(path_out)])
    assert n_code == 0
    js_plan = read_summary(path_out)
    js_n1 = js_plan["prerequisites"]["releases"]["n-1"]
    assert js_n1["available"] is True
    assert js_n1["version"] == "v0.0.0-dev"
    assert js_n1["command_version"] == 5
    assert js_n1["source"] == "manifest.json"
    for str_label, n_version in (("n-1", 5), ("n-2", 4)):
        js_case = next(case for case in js_plan["matrix"]
                       if case["name"] == f"{str_label}-to-current")
        assert js_case["argv"][js_case["argv"].index("--old-command-version") + 1] == str(n_version)
    assert all(js_case["runnable"] for js_case in js_plan["matrix"])


def test_release_binary_without_exec_permission_exits_two(matrix, monkeypatch, tmp_path,
                                                           current_bin, release_dir, capsys):
    (release_dir / "n-1" / "storage-server").chmod(0o644)
    monkeypatch.setattr(matrix, "run_command",
                        lambda *v_args, **map_kwargs: pytest.fail("不可执行时不得启动"))
    path_out = tmp_path / "summary.json"
    n_code = matrix.main(["--only", "n-1-to-current", "--release-dir", str(release_dir),
                          "--current-bin", str(current_bin),
                          "--work-dir", str(tmp_path / "work"), "--out", str(path_out)])
    assert n_code == matrix.k_exit_usage
    assert any("可执行权限" in str_missing
               for str_missing in read_summary(path_out)["prerequisites"]["missing"])


def test_malformed_manifest_blocks_releases(matrix, monkeypatch, tmp_path, current_bin,
                                            capsys):
    path_dir = tmp_path / "releases-bad"
    path_dir.mkdir()
    (path_dir / "manifest.json").write_text("{not-json", encoding="utf-8")
    monkeypatch.setattr(matrix, "run_command",
                        lambda *v_args, **map_kwargs: pytest.fail("manifest 损坏时不得启动"))
    n_code = matrix.main(["--only", "n-1-to-current", "--release-dir", str(path_dir),
                          "--current-bin", str(current_bin),
                          "--work-dir", str(tmp_path / "work")])
    assert n_code == matrix.k_exit_usage
    assert "manifest" in capsys.readouterr().err


# ---------------------------------------------------------------------------
# 其它接口
# ---------------------------------------------------------------------------

def test_case_timeout_override_is_reported(matrix, current_bin, release_dir, monkeypatch,
                                           tmp_path, capsys):
    monkeypatch.setattr(matrix, "run_command",
                        lambda *v_args, **map_kwargs: pytest.fail("dry-run 不得启动子进程"))
    path_out = tmp_path / "plan.json"
    n_code = matrix.main(["--dry-run", "--release-dir", str(release_dir),
                          "--current-bin", str(current_bin),
                          "--case-timeout", "snapshot-format=42",
                          "--work-dir", str(tmp_path / "work"), "--out", str(path_out)])
    assert n_code == 0
    map_plans = {js_case["name"]: js_case
                 for js_case in read_summary(path_out)["matrix"]}
    assert map_plans["snapshot-format"]["timeout_seconds"] == 42
    assert map_plans["n-1-to-current"]["timeout_seconds"] == 5400


def test_unknown_only_is_usage_error(matrix, current_bin):
    assert matrix.main(["--only", "nope", "--current-bin", str(current_bin)]) == \
        matrix.k_exit_usage


def test_unknown_case_timeout_is_usage_error(matrix, current_bin):
    with pytest.raises(SystemExit) as exc_info:
        matrix.parse_args(["--case-timeout", "nope=5", "--current-bin", str(current_bin)])
    assert exc_info.value.code == 2


def test_list_prints_cases(matrix, capsys):
    assert matrix.main(["--list"]) == 0
    str_stdout = capsys.readouterr().out
    for str_name in k_all_case_names:
        assert str_name in str_stdout


# ---------------------------------------------------------------------------
# P0 collection-cv-upgrade：显式前置、窄入口与默认矩阵兼容
# ---------------------------------------------------------------------------

def test_default_matrix_keeps_old_cases_and_excludes_collection(matrix, monkeypatch,
                                                                tmp_path, current_bin,
                                                                release_dir):
    monkeypatch.setattr(matrix, "run_command",
                        lambda *v_args, **map_kwargs: pytest.fail("dry-run 不得启动子进程"))
    path_out = tmp_path / "plan.json"
    assert matrix.main(["--dry-run", "--release-dir", str(release_dir),
                        "--current-bin", str(current_bin),
                        "--work-dir", str(tmp_path / "work"),
                        "--out", str(path_out)]) == 0
    js_plan = read_summary(path_out)
    assert [js_case["name"] for js_case in js_plan["matrix"]] == k_case_names
    assert k_collection_case not in [js_case["name"] for js_case in js_plan["matrix"]]


def test_collection_case_requires_explicit_pinned_prereqs(matrix, monkeypatch, tmp_path,
                                                          current_bin, release_dir):
    monkeypatch.delenv("SP_UPGRADE_BASELINE_COMMIT", raising=False)
    monkeypatch.delenv("SP_UPGRADE_CANDIDATE_SHA256", raising=False)
    monkeypatch.setattr(matrix, "run_command",
                        lambda *v_args, **map_kwargs: pytest.fail("缺前置时不得启动"))
    path_out = tmp_path / "summary.json"
    n_code = matrix.main(["--only", k_collection_case,
                          "--release-dir", str(release_dir),
                          "--current-bin", str(current_bin),
                          "--work-dir", str(tmp_path / "work"),
                          "--out", str(path_out)])
    assert n_code == matrix.k_exit_usage
    js_summary = read_summary(path_out)
    assert any("SP_UPGRADE_BASELINE_COMMIT" in item
               for item in js_summary["prerequisites"]["missing"])
    assert any("SP_UPGRADE_CANDIDATE_SHA256" in item
               for item in js_summary["prerequisites"]["missing"])


def test_collection_case_requires_exact_old_source_commit(matrix, monkeypatch, tmp_path,
                                                         current_bin, release_dir):
    set_collection_prereqs(monkeypatch, release_dir, current_bin)
    (release_dir / "manifest.json").write_text(json.dumps({"releases": [
        {"label": "n-1", "path": "n-1/storage-server",
         "sha256": sha256_file(release_dir / "n-1" / "storage-server"),
         "command_version": 16, "source_commit": "c" * 40,
         "source_kind": "historical-source-build"}]}), encoding="utf-8")
    monkeypatch.setattr(matrix, "run_command",
                        lambda *v_args, **map_kwargs: pytest.fail("错误旧提交不得启动"))
    path_out = tmp_path / "summary.json"
    n_code = matrix.main(["--only", k_collection_case,
                          "--release-dir", str(release_dir),
                          "--current-bin", str(current_bin),
                          "--work-dir", str(tmp_path / "work"),
                          "--out", str(path_out)])
    assert n_code == matrix.k_exit_usage
    v_missing = read_summary(path_out)["prerequisites"]["missing"]
    assert any(matrix.k_collection_old_source_commit in item for item in v_missing)


def test_collection_case_rejects_candidate_sha_mismatch(matrix, monkeypatch, tmp_path,
                                                       current_bin, release_dir):
    set_collection_prereqs(monkeypatch, release_dir, current_bin)
    monkeypatch.setenv("SP_UPGRADE_CANDIDATE_SHA256", "0" * 64)
    monkeypatch.setattr(matrix, "run_command",
                        lambda *v_args, **map_kwargs: pytest.fail("SHA 不符不得启动"))
    path_out = tmp_path / "summary.json"
    assert matrix.main(["--only", k_collection_case,
                        "--release-dir", str(release_dir),
                        "--current-bin", str(current_bin),
                        "--work-dir", str(tmp_path / "work"),
                        "--out", str(path_out)]) == matrix.k_exit_usage
    assert any("不符" in item for item in
               read_summary(path_out)["prerequisites"]["missing"])


def test_collection_case_requires_old_cv16_source_rebuild_evidence(matrix, monkeypatch,
                                                                  tmp_path, current_bin,
                                                                  release_dir):
    str_old = sha256_file(release_dir / "n-1" / "storage-server")
    (release_dir / "manifest.json").write_text(json.dumps({"releases": [
        {"label": "n-1", "path": "n-1/storage-server", "sha256": str_old,
         "command_version": 17}]}), encoding="utf-8")
    monkeypatch.setenv("SP_UPGRADE_BASELINE_COMMIT", "a" * 40)
    monkeypatch.setenv("SP_UPGRADE_CANDIDATE_SHA256", sha256_file(current_bin))
    monkeypatch.setattr(matrix, "run_command",
                        lambda *v_args, **map_kwargs: pytest.fail("旧来源证据不足不得启动"))
    path_out = tmp_path / "summary.json"
    assert matrix.main(["--only", k_collection_case,
                        "--release-dir", str(release_dir),
                        "--current-bin", str(current_bin),
                        "--work-dir", str(tmp_path / "work"),
                        "--out", str(path_out)]) == matrix.k_exit_usage
    v_missing = read_summary(path_out)["prerequisites"]["missing"]
    assert any("command_version=16" in item for item in v_missing)
    assert any("source_commit" in item for item in v_missing)


def test_collection_case_dry_run_plans_with_pinned_identity(matrix, monkeypatch, tmp_path,
                                                            current_bin, release_dir,
                                                            capsys):
    set_collection_prereqs(monkeypatch, release_dir, current_bin)
    monkeypatch.setattr(matrix, "run_command",
                        lambda *v_args, **map_kwargs: pytest.fail("dry-run 不得启动子进程"))
    path_out = tmp_path / "plan.json"
    assert matrix.main(["--dry-run", "--only", k_collection_case,
                        "--release-dir", str(release_dir),
                        "--current-bin", str(current_bin),
                        "--work-dir", str(tmp_path / "work"),
                        "--out", str(path_out)]) == 0
    js_case = read_summary(path_out)["matrix"][0]
    assert js_case["name"] == k_collection_case
    assert js_case["runnable"] is True
    v_argv = js_case["argv"]
    assert v_argv[v_argv.index("--baseline-commit") + 1] == "a" * 40
    assert v_argv[v_argv.index("--candidate-sha256") + 1] == sha256_file(current_bin)
    assert v_argv[v_argv.index("--old-command-version") + 1] == "16"
    assert v_argv[v_argv.index("--old-bin") + 1] == str(
        (release_dir / "n-1" / "storage-server").resolve())


def test_collection_case_runs_and_validator_passes(matrix, monkeypatch, tmp_path,
                                                   current_bin, release_dir, capsys):
    set_collection_prereqs(monkeypatch, release_dir, current_bin)
    v_calls: list = []
    install_fake_run(matrix, monkeypatch, v_calls, current_bin,
                     release_dir / "n-1" / "storage-server",
                     map_release={k_collection_case:
                                  release_dir / "n-1" / "storage-server"})
    path_out = tmp_path / "summary.json"
    n_code = matrix.main(["--only", k_collection_case,
                          "--release-dir", str(release_dir),
                          "--current-bin", str(current_bin),
                          "--work-dir", str(tmp_path / "work"),
                          "--out", str(path_out)])
    assert n_code == 0
    js_case = read_summary(path_out)["cases"][0]
    assert js_case["status"] == "passed"
    assert all(js_check["ok"] for js_check in js_case["checks"])
    assert "--candidate-sha256" in v_calls[0]["argv"]


def test_only_all_includes_collection_and_is_gated_by_prereqs(matrix, monkeypatch, tmp_path,
                                                              current_bin, release_dir):
    monkeypatch.delenv("SP_UPGRADE_BASELINE_COMMIT", raising=False)
    monkeypatch.delenv("SP_UPGRADE_CANDIDATE_SHA256", raising=False)
    monkeypatch.setattr(matrix, "run_command",
                        lambda *v_args, **map_kwargs: pytest.fail("缺前置时不得启动"))
    path_out = tmp_path / "summary.json"
    assert matrix.main(["--only", "all", "--release-dir", str(release_dir),
                        "--current-bin", str(current_bin),
                        "--work-dir", str(tmp_path / "work"),
                        "--out", str(path_out)]) == matrix.k_exit_usage
    js_summary = read_summary(path_out)
    assert any("collection-cv-upgrade" in item
               for item in js_summary["prerequisites"]["missing"])


# ---------------------------------------------------------------------------
# validators：合成产物只服务校验器单元范围
# ---------------------------------------------------------------------------

def _collection_fixture(matrix) -> tuple[dict, dict]:
    js_artifact = collection_artifact(matrix, "a" * 40, "1" * 64, "2" * 64)
    return js_artifact, collection_expected("1" * 64, "2" * 64, "a" * 40)


def _collection_failed(matrix, js_data: dict, js_expected: dict | None = None) -> set:
    js_expected = js_expected or collection_expected("1" * 64, "2" * 64, "a" * 40)
    v_checks = matrix.validate_collection_cv_upgrade(js_data, js_expected)
    return {js_check["name"] for js_check in v_checks if not js_check["ok"]}


def test_collection_artifact_valid_fixture_passes(matrix):
    js_data, js_expected = _collection_fixture(matrix)
    v_checks = matrix.validate_collection_cv_upgrade(js_data, js_expected)
    assert v_checks and all(js_check["ok"] for js_check in v_checks), v_checks


@pytest.mark.parametrize("fn_mutate,str_expect", [
    # 阶段缺失/未 settled。
    (lambda d: d["stages"].pop("snapshot-install"), "stages_settled"),
    (lambda d: d["stages"]["mixed-cv17-rejected"].update(status="blocked"),
     "stages_settled"),
    (lambda d: d["stages"].update({"unknown-stage": {"status": "settled"}}),
     "stages_known"),
    # 完整期望身份。
    (lambda d: d.update(baseline_commit="b" * 40), "baseline_commit"),
    (lambda d: d.update(candidate_sha256="3" * 64), "candidate_sha_pinned"),
    (lambda d: d["binaries"]["old"].update(sha256="3" * 64),
     "binaries_match_expected"),
    (lambda d: d["binaries"]["old"].update(command_version=17),
     "binaries_command_versions"),
    (lambda d: d["binaries"]["new"].update(sha256="A" * 64),
     "binaries_match_expected"),
    # 混合版本：capability/404 不够；必须业务拒绝 + 未 append + 无 promote。
    (lambda d: d["mixed"]["rejection"].update(code="not_found", status=404),
     "mixed_rejection_business"),
    (lambda d: d["mixed"]["rejection"].update(code="cluster_version_too_old",
                                              status=500),
     "mixed_rejection_business"),
    (lambda d: d["mixed"]["rejection"].update(rejected=False),
     "mixed_rejection_business"),
    (lambda d: d["mixed"]["no_append"].update(business_append_delta=1),
     "mixed_no_append"),
    (lambda d: d["mixed"]["no_append"].update(auth_only_delta=0),
     "mixed_no_append"),
    (lambda d: d["mixed"]["no_append"].update(rejected_raw_delta=2),
     "mixed_no_append"),
    (lambda d: d["mixed"]["no_append"].update(business_write_business_delta=0),
     "mixed_no_append"),
    (lambda d: d["mixed"]["no_append"].update(term_after=8), "mixed_no_append"),
    (lambda d: d["mixed"]["no_promote"].update(conf_index_after=6),
     "mixed_no_promote"),
    (lambda d: d["mixed"].update(all_three_live=False), "mixed_identity"),
    (lambda d: d["mixed"].update(old_member_online=False), "mixed_identity"),
    (lambda d: d["mixed"]["old_member_membership"].update(command_version=17),
     "mixed_old_identity_observed"),
    (lambda d: d["mixed"]["no_mutation"].update(listing_unchanged=False),
     "mixed_no_mutation"),
    # 完整固定包 pin 与真实回执比较。
    (lambda d: d["feedback"]["artifact"].update(sha256="f" * 64),
     "feedback_artifact_pin"),
    (lambda d: d["feedback"]["replay"].update(first_receipt_artifact_sha256="f" * 64),
     "feedback_replay_sticky"),
    # cv17..22 每档真实记录 + 水位 22。
    (lambda d: d["writes"].pop("cv20"), "all_new_writes"),
    (lambda d: d["writes"]["cv19"].update(source_plan_prepared_on_cv16=False),
     "all_new_writes"),
    (lambda d: d["writes"]["cv22"].update(coverage="unknown"),
     "all_new_writes"),
    (lambda d: d["all_new"]["nodes"]["node-2"].update(watermark=21),
     "all_new_watermark"),
    (lambda d: d["all_new"]["nodes"]["node-2"].update(command_version=21),
     "all_new_identity"),
    # 回执/AL 恰好一次。
    (lambda d: d["feedback"]["replay"].update(record_seq=10),
     "feedback_replay_sticky"),
    (lambda d: d["feedback"]["replay"].update(recollection_records=2),
     "feedback_replay_sticky"),
    (lambda d: d["feedback"]["ledger"].update(records_after=5),
     "feedback_no_duplicate_credit"),
    (lambda d: d["feedback"].update(qualified_count_after=2),
     "feedback_qualified_once"),
    # 快照安装：本地边界/术语义，不读应答 term。
    (lambda d: d["snapshot"]["victim_offline"].update(last_index=120),
     "snapshot_victim_gap"),
    (lambda d: d["snapshot"].update(source_export={"event": "engine.raft_snapshot",
                                                   "index": 110, "term": 7}),
     "snapshot_source_export"),
    (lambda d: d["snapshot"].update(leader_applied_after_fill=119),
     "snapshot_source_export"),
    (lambda d: d["snapshot"]["victim_after"].update(local_artifact_matches=False),
     "snapshot_local_boundary"),
    (lambda d: d["snapshot"]["install_ack"].update(peer="node-2"),
     "snapshot_install_ack"),
    (lambda d: d["snapshot"]["install_ack"].update(node_id="node-3"),
     "snapshot_install_ack"),
    (lambda d: d["snapshot"]["install_ack"].update(snapshot_index=119),
     "snapshot_install_ack"),
    (lambda d: d["snapshot"]["victim_after"].update(snapshot_index=119),
     "snapshot_local_boundary"),
    (lambda d: d["snapshot"]["install_ack"].update(chunked="yes"),
     "snapshot_install_ack"),
    (lambda d: d["snapshot"]["victim_after"].update(snapshot_term=8),
     "snapshot_local_boundary"),
    (lambda d: d["snapshot"]["victim_after"].update(local_qualified_count=2),
     "snapshot_local_boundary"),
    (lambda d: d["snapshot"].update(term_matches_source_export=False),
     "snapshot_term_semantics"),
    (lambda d: d["snapshot"].update(self_export_disabled=False),
     "snapshot_term_semantics"),
    # 换主/重启。
    (lambda d: d["failover"].update(leader_after="node-2"), "failover_distinct"),
    (lambda d: d["failover"]["new_leader_replay"].update(
        receipt_artifact_matches=False), "failover_new_leader_replay"),
    (lambda d: d["failover"]["restart"].update(receipt_readable=False), "restart"),
    (lambda d: d["failover"]["post_failover_write"].update(replicas_verified=2),
     "failover_write"),
    # 旧二进制拒绝重开。
    (lambda d: d["old_reopen"].update(supported_command_version=17),
     "old_reopen_rejected"),
    # 凭据。
    (lambda d: d.update(credentials_redacted=False), "credentials_redacted"),
])
def test_collection_artifact_mutations_are_rejected(matrix, fn_mutate, str_expect):
    js_data, js_expected = _collection_fixture(matrix)
    fn_mutate(js_data)
    assert str_expect in _collection_failed(matrix, js_data, js_expected), str_expect


def test_collection_zero_conf_index_seed_is_accepted(matrix):
    """proto3 默认值：未发生配置变更时 conf/committed 为 0 且省略，必须接受。"""
    js_data, js_expected = _collection_fixture(matrix)
    for str_node, js_node in js_data["old_cluster"]["nodes"].items():
        js_node["membership"]["conf_index"] = 0
        js_node["membership"]["committed_conf_index"] = 0
    js_data["mixed"]["old_member_membership"].update(
        conf_index=0, committed_conf_index=0)
    js_data["mixed"]["no_promote"] = {"conf_index_before": 0,
                                      "conf_index_after": 0,
                                      "committed_conf_index_before": 0,
                                      "committed_conf_index_after": 0}
    assert _collection_failed(matrix, js_data, js_expected) == set()


def test_collection_zero_records_before_first_credit_is_accepted(matrix):
    """新确认计划在首次 CT 回填前账本为空：records_before=0 必须合法。"""
    js_data, js_expected = _collection_fixture(matrix)
    js_data["feedback"]["ledger"] = {"records_before": 0, "records_after": 1,
                                     "duplicate_credit": False}
    assert _collection_failed(matrix, js_data, js_expected) == set()


def test_collection_optional_old_reopen_blocked_is_accepted(matrix):
    """旧二进制重开是可选目标：显式 blocked 应保留证据但不否决主证据。"""
    js_data, js_expected = _collection_fixture(matrix)
    js_data["stages"]["old-cv16-reopen-rejected"] = {
        "status": "blocked", "reason": "旧二进制不可用"}
    js_data["old_reopen"] = {"rejected": False,
                             "required_command_version": 22,
                             "supported_command_version": 16}
    assert _collection_failed(matrix, js_data, js_expected) == set()


def test_collection_missing_expected_identity_fails_without_throw(matrix):
    js_data, _ = _collection_fixture(matrix)
    v_checks = matrix.validate_collection_cv_upgrade(js_data, {})
    assert {js_check["name"] for js_check in v_checks if not js_check["ok"]} >= {
        "baseline_commit", "binaries_present", "binaries_command_versions",
        "candidate_sha_pinned"}


@pytest.mark.parametrize("js_data,js_expected", [
    (None, collection_expected("1" * 64, "2" * 64)),
    ({}, None),
    (["not", "a", "dict"], collection_expected("1" * 64, "2" * 64)),
])
def test_collection_malformed_inputs_return_failed_checks(matrix, js_data, js_expected):
    v_checks = matrix.validate_collection_cv_upgrade(js_data, js_expected)
    assert isinstance(v_checks, list) and v_checks
    assert any(not js_check["ok"] for js_check in v_checks)


def test_collection_sanitizer_redacts_credentials(matrix):
    js_evidence = {
        "scope": "collection-cv-upgrade",
        "credentials_redacted": True,
        "note": f"token={matrix.k_token} password={matrix.k_password}",
        "nested": {"Authorization": "Bearer secret", "session_token": "abc",
                   "password": "pw", "safe": "ok"},
        "items": [{"secret": "x", "value": matrix.k_token}],
    }
    js_sanitized = matrix.sanitize_collection_evidence(js_evidence)
    str_dump = json.dumps(js_sanitized)
    assert matrix.k_token not in str_dump
    assert matrix.k_password not in str_dump
    assert "Bearer secret" not in str_dump
    assert js_sanitized["credentials_redacted"] is True
    assert js_sanitized["nested"]["safe"] == "ok"


def test_collection_case_is_registered_as_case_probe_and_validator(matrix):
    assert k_collection_case in matrix.K_CASE_BY_NAME
    assert k_collection_case in matrix.K_PROBES
    assert k_collection_case in matrix.K_VALIDATORS
    assert matrix.K_CASE_BY_NAME[k_collection_case].v_requires == (
        "current-bin", "n-1")


def test_collection_probe_isolates_audit_log_from_ambient(matrix, monkeypatch, tmp_path,
                                                          current_bin):
    str_ambient = "/tmp/opencode/ambient-audit.log"
    monkeypatch.setenv("AUDIT_LOG_PATH", str_ambient)
    cluster = matrix.ProbeCluster(tmp_path, {"node-1": current_bin}, ["node-1"],
                                  b_isolate_audit_log=True)
    str_private = str(tmp_path / "node-1-audit.log")
    assert cluster._env_for("node-1")["AUDIT_LOG_PATH"] == str_private
    v_captured: list = []

    def fake_run(v_argv, env=None, **map_kwargs):
        v_captured.append(dict(env or {}))
        return SimpleNamespace(returncode=0, stdout="", stderr="")

    monkeypatch.setattr(matrix.subprocess, "run", fake_run)
    cluster.bootstrap_all()
    assert v_captured
    assert all(js_env.get("AUDIT_LOG_PATH") == str_private
               for js_env in v_captured)
    default = matrix.ProbeCluster(tmp_path, {"node-1": current_bin}, ["node-1"])
    assert "AUDIT_LOG_PATH" not in default._env_for("node-1")


def test_binary_identity_records_content(matrix, current_bin):
    js_identity = matrix.binary_identity(current_bin)
    assert js_identity["sha256"] == sha256_file(current_bin)
    assert js_identity["size"] == current_bin.stat().st_size
    assert js_identity["path"] == str(current_bin.resolve())


def test_run_probe_requires_out(matrix, current_bin):
    args = matrix.parse_args(["--probe", "current-only", "--current-bin", str(current_bin),
                              "--root", "/tmp/x"])
    assert matrix.run_probe(args) == matrix.k_exit_usage


@pytest.mark.parametrize('values, expected', [
    ([7, 7, 7], True), ([8, 8, 8], True),
    ([7, 8, 8], False), ([8, 8, None], False), ([6, 6, 6], False),
])
def test_watermark_wait_requires_convergence_without_rejecting_newer_protocol(matrix, monkeypatch, values, expected):
    from types import SimpleNamespace
    ticks = iter([0.0, 0.0, 1.0])
    monkeypatch.setattr(matrix.time, 'monotonic', lambda: next(ticks))
    monkeypatch.setattr(matrix.time, 'sleep', lambda _: None)
    cluster = SimpleNamespace(metric=lambda node, _: values[int(node)])
    assert matrix.ProbeCluster.wait_watermark(cluster, ['0', '1', '2'], 7, .1) is expected


# ---------------------------------------------------------------------------
# P4：离线候选校验 validate_lineage_activation_v1（合成夹具；不注册进默认/实时目录或探针）
# ---------------------------------------------------------------------------

k_lineage_old_sha = "1" * 64
k_lineage_new_sha = "2" * 64
k_lineage_activation_index = 7
k_lineage_activation_term = 3


def lineage_artifact() -> dict:
    """满足全部必要结构判据的最小离线产物（普通 JSON；非真实性/兼容性背书）。

    口径：**公开命令版本 public_cv 在激活前后都保持 11**；只有**持久命令版本水位**在激活后为 13。
    """
    return {
        "scope": "lineage-activation-v1",
        "binaries": {"old": {"sha256": k_lineage_old_sha},
                     "new": {"sha256": k_lineage_new_sha}},
        "preactivation": {
            # 恰好 3 条逐节点记录；两种二进制身份都被代表（1 old + 2 new）。
            "nodes": {
                "node-1": {"binary_sha256": k_lineage_old_sha, "public_cv": 11, "watermark": 9},
                "node-2": {"binary_sha256": k_lineage_new_sha, "public_cv": 11, "watermark": 11},
                "node-3": {"binary_sha256": k_lineage_new_sha, "public_cv": 11, "watermark": 1},
            },
            "cv13_committed": False,
            "apply_halted": False,
        },
        "activation": {
            "committed_entry_index": k_lineage_activation_index,
            "committed_entry_term": k_lineage_activation_term,
            "nodes": {
                "node-1": {"binary_sha256": k_lineage_new_sha, "public_cv": 11,
                           "watermark": 13, "restart_persisted": True},
                "node-2": {"binary_sha256": k_lineage_new_sha, "public_cv": 11,
                           "watermark": 13, "restart_persisted": True},
                "node-3": {"binary_sha256": k_lineage_new_sha, "public_cv": 11,
                           "watermark": 13, "restart_persisted": True},
            },
        },
        "old_reader_negative": {
            "before_watermark": {
                "binary_sha256": k_lineage_old_sha,
                "expected_target_committed": True,
                "local_watermark": 11,
                "required_cv": 13,
                "target": {"entry_index": k_lineage_activation_index,
                           "entry_term": k_lineage_activation_term},
                "apply_halted_event": {"event": "engine.apply_halted",
                                       "op": "lineage_activate_write_v2",
                                       "index": k_lineage_activation_index,
                                       "supported_command_version": 11},
            },
            "durable_13": {
                "binary_sha256": k_lineage_old_sha,
                "startup_rejected": True,
                "watermark": 13,
                "ready": False,
                "startup_event": {"event": "engine.command_version_rejected",
                                  "phase": "startup",
                                  "required_command_version": 13,
                                  "supported_command_version": 11},
            },
        },
        "failover": {
            "cohort": ["node-1", "node-2", "node-3"],
            "leader_before": "node-1",
            "leader_after": "node-2",
            "baseline_object_id": "obj-before-failover",
            "new_object": {"blob_id": "obj-after-failover", "sha256": "c" * 64,
                           "acknowledged": True, "replicas_verified": 3},
        },
    }


def lineage_expected() -> dict:
    return {"old_sha256": k_lineage_old_sha, "new_sha256": k_lineage_new_sha}


def _failing_names(matrix, js_data: dict, js_expected: dict | None = None) -> set:
    js_expected = lineage_expected() if js_expected is None else js_expected
    v_checks = matrix.validate_lineage_activation_v1(js_data, js_expected)
    return {js_check["name"] for js_check in v_checks if not js_check["ok"]}


def test_lineage_validator_is_not_registered_as_case_or_probe(matrix):
    assert "lineage-activation-v1" not in matrix.K_VALIDATORS
    assert "lineage-activation-v1" not in matrix.K_PROBES
    assert "lineage-activation-v1" not in [js_case.str_name for js_case in matrix.K_CASES]


def test_lineage_artifact_valid_fixture_passes(matrix):
    v_checks = matrix.validate_lineage_activation_v1(lineage_artifact(), lineage_expected())
    assert v_checks and all(js_check["ok"] for js_check in v_checks), v_checks


@pytest.mark.parametrize("js_mutate, str_expect", [
    # 身份：外部 SHA 严格小写；产物 old/new 精确匹配且互不相同。
    (lambda d: d["binaries"]["old"].update({"sha256": "3" * 64}), "binaries_match_expected"),
    (lambda d: d["binaries"]["new"].update({"sha256": d["binaries"]["old"]["sha256"]}),
     "binaries_distinct"),
    (lambda d: d["binaries"]["old"].update({"sha256": "A" * 64}), "binaries_match_expected"),
    # public_cv 在激活前后都必须保持 11（只有持久水位为 13）。
    (lambda d: d["activation"]["nodes"]["node-1"].update({"public_cv": 13}),
     "activation_nodes_persisted"),
    (lambda d: d["preactivation"]["nodes"]["node-2"].update({"public_cv": 13}),
     "preactivation_nodes"),
    # 激活前必须双身份都出现（只留 new -> 缺 old）。
    (lambda d: d["preactivation"]["nodes"]["node-1"].update({"binary_sha256": k_lineage_new_sha}),
     "preactivation_nodes"),
    # 聚合/替换：watermark 布尔/越界。
    (lambda d: d["preactivation"]["nodes"]["node-2"].update({"watermark": True}),
     "preactivation_nodes"),
    (lambda d: d["preactivation"]["nodes"]["node-2"].update({"watermark": 12}),
     "preactivation_nodes"),
    # 激活后：水位不 13 / 旧身份 / 未重启持久。
    (lambda d: d["activation"]["nodes"]["node-1"].update({"watermark": 12}),
     "activation_nodes_persisted"),
    (lambda d: d["activation"]["nodes"]["node-1"].update({"binary_sha256": k_lineage_old_sha}),
     "activation_nodes_persisted"),
    (lambda d: d["activation"]["nodes"]["node-1"].update({"restart_persisted": False}),
     "activation_nodes_persisted"),
    # 旧读者 apply 负例：相位/op/index/supported/坐标/本地水位/绑定身份。
    (lambda d: d["old_reader_negative"]["before_watermark"]["apply_halted_event"]
        .update({"op": "put_object"}), "old_before_watermark_apply_halt"),
    (lambda d: d["old_reader_negative"]["before_watermark"]["apply_halted_event"]
        .update({"index": 999}), "old_before_watermark_apply_halt"),
    (lambda d: d["old_reader_negative"]["before_watermark"]["apply_halted_event"]
        .update({"event": "engine.command_version_rejected"}),
     "old_before_watermark_apply_halt"),
    (lambda d: d["old_reader_negative"]["before_watermark"].update({"local_watermark": 13}),
     "old_before_watermark_apply_halt"),
    (lambda d: d["old_reader_negative"]["before_watermark"].update({"target": {}}),
     "old_before_watermark_apply_halt"),
    (lambda d: d["old_reader_negative"]["before_watermark"].update(
        {"binary_sha256": k_lineage_new_sha}), "old_before_watermark_binary"),
    # 旧读者 durable 负例：仅 503 / 缺显式启动拒绝 / 事件错 / ready 200。
    (lambda d: d["old_reader_negative"]["durable_13"].update(
        {"startup_rejected": False, "ready_status": 503}),
     "old_durable_13_startup_rejected"),
    (lambda d: d["old_reader_negative"]["durable_13"]["startup_event"]
        .update({"event": "engine.apply_halted"}), "old_durable_13_startup_rejected"),
    (lambda d: d["old_reader_negative"]["durable_13"]["startup_event"]
        .update({"phase": "apply"}), "old_durable_13_startup_rejected"),
    (lambda d: d["old_reader_negative"]["durable_13"].update({"ready": True}),
     "old_durable_13_startup_rejected"),
    (lambda d: d["old_reader_negative"]["durable_13"].update({"ready_status": "503"}),
     "old_durable_13_startup_rejected"),
    (lambda d: d["old_reader_negative"]["durable_13"].update({"watermark": 11}),
     "old_durable_13_startup_rejected"),
    # 正确启动拒绝但无 HTTP 响应（ready_status 缺失）应通过（旧服务端从不绑定）。
    # 该正例在单独测试中覆盖（见下）。
    # 换主：相同/空/越界领导、无新写入、与基线同 id、未确认。
    (lambda d: d["failover"].update({"leader_after": d["failover"]["leader_before"]}),
     "failover_distinct_leaders"),
    (lambda d: d["failover"].update({"leader_after": "node-9"}), "failover_distinct_leaders"),
    (lambda d: d["failover"].update({"cohort": ["node-1", "node-2", "node-9"]}),
     "failover_distinct_leaders"),
    (lambda d: d["failover"].pop("new_object"), "failover_new_write"),
    (lambda d: d["failover"]["new_object"].update(
        {"blob_id": d["failover"]["baseline_object_id"]}), "failover_new_write"),
    (lambda d: d["failover"]["new_object"].update({"replicas_verified": 2}), "failover_new_write"),
    (lambda d: d["failover"]["new_object"].update({"acknowledged": False}), "failover_new_write"),
])
def test_lineage_artifact_mutations_are_rejected(matrix, js_mutate, str_expect):
    js_data = lineage_artifact()
    js_mutate(js_data)
    assert str_expect in _failing_names(matrix, js_data), str_expect


def test_lineage_durable_startup_with_valid_http_status_passes(matrix):
    js_data = lineage_artifact()
    js_data["old_reader_negative"]["durable_13"]["ready_status"] = 503
    assert _failing_names(matrix, js_data) == set(), _failing_names(matrix, js_data)


def test_lineage_missing_expected_sha_fails_without_throw(matrix):
    v_checks = matrix.validate_lineage_activation_v1(lineage_artifact(), {})
    assert {c["name"] for c in v_checks if not c["ok"]} >= {"expected_sha_provided"}


@pytest.mark.parametrize("js_data, js_expected", [
    (None, lineage_expected()),
    (lineage_artifact(), None),
    (["not", "a", "dict"], lineage_expected()),
    (lineage_artifact(), "not-a-dict"),
    ({}, {}),
])
def test_lineage_malformed_inputs_return_failed_checks_not_raise(matrix, js_data, js_expected):
    v_checks = matrix.validate_lineage_activation_v1(js_data, js_expected)
    assert isinstance(v_checks, list) and v_checks
    assert any(not c["ok"] for c in v_checks)
