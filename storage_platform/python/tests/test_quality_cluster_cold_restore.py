"""T23：三节点 QC 集群冷备份/恢复（真实 CLI + 真实三进程 storage-server）。

范围限定：
- 三个独立本机 loopback 进程用同一份离线引导根启动；公开 HTTP 完成 modern QC
  seed、review ACCEPT 与一次 recheck，然后**停掉全部三个进程**再做冷备份。
- 对每个节点执行真实 `sp_admin backup`、`backup --verify`、`restore`，保留同一
  NODE_ID / CLUSTER_ID，恢复到三个互不相同且预先不存在的根。
- 原运行根保持停机、只读参与备份，不删除、不重启、不写入；恢复后只启动恢复根。
- 恢复后的三个进程必须 pid 不同、选出 Leader，并在每个节点读回原始/新任务、配置、
  activation、历史、旧审核、QC 清单与实际 report/curves 字节。

边界：本用例只证明三节点冷备份/恢复后的 QC 事实与正文可用，不声称 100% 灾备、
生产就绪、T24 或备份期间的在线服务能力。不扫描/终止无关进程，不读取或记录令牌。
"""

from __future__ import annotations

import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import time
import types
import uuid
from pathlib import Path

import pytest

import cluster_membership_smoke as smoke
import qc_multimodal_flow as multimodal
import sp_server

if os.environ.get("SP_QC_CLUSTER_COLD_TEST", "").strip().lower() not in {
        "1", "true", "yes", "on"}:
    pytest.skip("未设置 SP_QC_CLUSTER_COLD_TEST=1：三节点冷备份/恢复需显式 opt-in",
                allow_module_level=True)
if os.environ.get("STORAGE_FAILPOINT", ""):
    raise RuntimeError("T23 集群冷备份测试禁止 STORAGE_FAILPOINT")
try:
    k_bin = sp_server.server_bin()
except FileNotFoundError as exc:
    raise RuntimeError(f"SP_QC_CLUSTER_COLD_TEST=1 但服务端二进制缺失：{exc}") from exc

k_repo_root = Path(__file__).resolve().parents[2]
k_password = "t23-cluster-cold-pw-01"
k_admin = "t23-cluster-cold-admin"
k_empty_basis = "已逐帧查看完整 episode，确认没有任何可标注事件"
k_reason_prefix = "T23 cluster cold backup"


def _view(cluster, str_node: str, path_root: Path):
    return types.SimpleNamespace(endpoint=cluster.http_url(str_node, ""),
                                 root=Path(path_root), project=smoke.k_project)


def _entry(js_info: dict, str_path: str) -> dict:
    for js_entry in (js_info.get("manifest") or {}).get("entries", []):
        if js_entry.get("path") == str_path:
            return js_entry
    raise AssertionError(f"QC 版本缺少清单条目：{str_path}")


def _get_json(cluster, str_node: str, str_path: str, headers: dict,
              n_expected: int = 200) -> dict:
    n_status, js_body = cluster.request(str_node, "GET", str_path, None, headers,
                                        timeout=60)
    assert n_status == n_expected, (str_node, str_path, n_status, js_body)
    return js_body


def _get_bytes(cluster, str_node: str, str_blob: str, headers: dict) -> bytes:
    n_status, by_body = cluster.request(
        str_node, "GET", f"/v1/blobs/{str_blob}", None, headers,
        timeout=60, b_binary=True)
    assert n_status == 200, (str_node, str_blob, n_status)
    return by_body


def _wait_get_equal(cluster, str_node: str, str_path: str, headers: dict,
                    js_expect: dict, n_timeout: float = 60.0) -> dict:
    """有界重试读取，直到正文与冻结基线逐字段相等；只用于恢复后的追赶窗口。"""
    tp_end = time.monotonic() + n_timeout
    js_last: dict = {}
    while time.monotonic() < tp_end:
        n_status, js_last = cluster.request(str_node, "GET", str_path, None,
                                            headers, timeout=20)
        if n_status == 200 and js_last == js_expect:
            return js_last
        time.sleep(0.2)
    raise AssertionError(f"{str_node}{str_path} 未恢复到冻结基线："
                         f"{json.dumps(js_last, ensure_ascii=False)[:800]}")


def _accept_empty_review(cluster, str_leader: str, headers: dict,
                         str_package: str) -> dict:
    n_status, js_claim = cluster.request(
        str_leader, "POST",
        f"/v1/packages/{str_package}/annotation/episodes/0/claim",
        {"purpose": "review"}, headers)
    assert n_status == 201, (n_status, js_claim)
    view = _view(cluster, str_leader, cluster.m_path_root / "review-work")
    js_flow = multimodal.flow(view, headers, str_package)
    js_body = {
        "lease_token": js_claim["lease_token"],
        "decision": "ACCEPT",
        "reason": f"{k_reason_prefix} baseline review",
        "expected_revision": js_flow["revision"],
        "round": js_flow["round"],
        "generation": js_flow["generation"],
        "qc_ref": js_flow["qc_ref"],
        "empty_event_basis": k_empty_basis,
        "event_confirmations": [],
    }
    n_status, js_resp = cluster.request(
        str_leader, "POST",
        f"/v1/quality/packages/{str_package}/episodes/0/actions/review",
        js_body, {**headers, "Idempotency-Key": f"t23-cluster-cold-review-{uuid.uuid4().hex}"})
    assert n_status == 200, (n_status, js_resp)
    assert js_resp.get("state") == "APPROVED", js_resp
    assert (js_resp.get("review") or {}).get("decision") == "ACCEPT", js_resp
    return js_resp


def _recheck(cluster, str_leader: str, headers: dict, str_package: str) -> dict:
    view = _view(cluster, str_leader, cluster.m_path_root / "recheck-work")
    js_flow = multimodal.flow(view, headers, str_package)
    n_status, js_resp = cluster.request(
        str_leader, "POST",
        f"/v1/quality/packages/{str_package}/episodes/0/actions/recheck",
        {"expected_revision": js_flow["revision"],
         "round": js_flow["round"], "qc_ref": js_flow["qc_ref"],
         "reason": f"{k_reason_prefix} recheck"},
        {**headers, "Idempotency-Key": f"t23-cluster-cold-recheck-{uuid.uuid4().hex}"})
    assert n_status == 200, (n_status, js_resp)
    assert js_resp.get("state") == "QC_QUEUED", js_resp
    assert int(js_resp.get("generation") or 0) == int(js_flow["generation"]) + 1, js_resp
    return js_resp


def _task(cluster, str_node: str, headers: dict, str_task: str) -> dict:
    return _get_json(cluster, str_node, f"/v1/conversions/{str_task}", headers)


def _cli_env(path_root: Path, str_node: str) -> dict:
    env = dict(os.environ)
    env["PYTHONPATH"] = os.pathsep.join(
        [str(k_repo_root / "python")] +
        ([env["PYTHONPATH"]] if env.get("PYTHONPATH") else []))
    env["PYTHONDONTWRITEBYTECODE"] = "1"
    env["STORAGE_ROOT"] = str(path_root)
    env["NODE_ID"] = str_node
    env["CLUSTER_ID"] = smoke.k_cluster_id
    env["CLUSTER_NODES"] = ",".join(smoke.k_nodes)
    env.pop("LD_LIBRARY_PATH", None)
    env.pop("STORAGE_FAILPOINT", None)
    env.pop("SP_ALLOW_RESTORE_IDENTITY_MISMATCH", None)
    return env


def _run_cli(v_args: list[str], env: dict) -> subprocess.CompletedProcess:
    return subprocess.run(
        [sys.executable, "-m", "sp_admin", *v_args],
        cwd=str(k_repo_root), env=env, capture_output=True, text=True,
        timeout=300)


def _tree_signature(path_root: Path) -> dict:
    """原根只读指纹：相对路径、类型、大小与内容摘要；不跟随链接。"""
    js_out: dict = {}
    for path_entry in sorted(Path(path_root).rglob("*")):
        str_rel = path_entry.relative_to(path_root).as_posix()
        if path_entry.is_symlink():
            js_out[str_rel] = ["link", os.readlink(path_entry)]
        elif path_entry.is_file():
            js_out[str_rel] = [path_entry.stat().st_size,
                               hashlib.sha256(path_entry.read_bytes()).hexdigest()]
    return js_out


def _backup_files(str_stdout: str) -> int:
    js_match = re.search(r"\bfiles=(\d+)\b", str_stdout)
    return int(js_match.group(1)) if js_match else -1


def test_quality_cluster_cold_restore(tmp_path):
    cluster = smoke.Cluster(
        tmp_path / "originals", k_bin,
        map_extra_env={"SNAPSHOT_THRESHOLD": "100",
                       "SNAPSHOT_MIN_INTERVAL_MS": "1000",
                       "METRICS_REFRESH_SECONDS": "1"})
    restored = None
    path_stage = tmp_path / "t23-qc-cluster-cold"
    path_stage.mkdir(parents=True, exist_ok=True)
    evidence = {
        "scope": "three-node loopback cold backup/restore; not production/T24",
        "binary": str(k_bin),
        "binary_sha256": hashlib.sha256(k_bin.read_bytes()).hexdigest(),
        "cluster_id": smoke.k_cluster_id,
        "project": smoke.k_project,
        "backups": {},
        "restored": {},
        "tokens_recorded": False,
    }
    try:
        # 三个节点使用同一离线引导现场；admin 账号在 node-1 根创建后复制到其余节点。
        cluster.bootstrap_all()
        path_seed = cluster.m_map_root[smoke.k_nodes[0]]
        sp_server.bootstrap_user(
            k_admin, k_password, [(smoke.k_project, True)], path_seed, b_admin=True)
        for str_node in smoke.k_nodes[1:]:
            shutil.copytree(path_seed, cluster.m_map_root[str_node], dirs_exist_ok=True)
        cluster.start_all()
        assert cluster.wait_ready(smoke.k_nodes, 120), "三节点未全部 ready"
        str_leader = cluster.wait_leader(smoke.k_nodes, 90)
        assert str_leader is not None, "三节点未选出统一 Leader"
        pids_before = {n: p.pid for n, p in cluster.m_map_proc.items()}
        assert len(set(pids_before.values())) == 3, pids_before
        evidence["originals"] = {"leader": str_leader, "pids": pids_before}

        view = _view(cluster, str_leader, path_stage / "seed-work")
        Path(view.root).mkdir(parents=True, exist_ok=True)
        headers = multimodal.login(view, k_admin, k_password)
        headers["X-Project-ID"] = smoke.k_project

        # 1) 真实 modern QC（report + curves）、公开 ACCEPT 与 recheck。
        fixture = multimodal.seed_awaiting_review(
            view, headers, v_events=[], b_curves=True)
        str_package = fixture["package_id"]
        _accept_empty_review(cluster, str_leader, headers, str_package)
        js_flow_reviewed = multimodal.flow(view, headers, str_package)
        assert js_flow_reviewed.get("state") == "APPROVED", js_flow_reviewed
        js_old_review = js_flow_reviewed.get("review") or {}
        assert js_old_review.get("decision") == "ACCEPT", js_old_review
        str_old_task = fixture["task_id"]
        js_old_task = _task(cluster, str_leader, headers, str_old_task)
        assert js_old_task.get("state") == "SUCCEEDED", js_old_task
        js_flow_rechecked = _recheck(
            cluster, str_leader, headers, str_package)
        str_new_task = js_flow_rechecked["task_id"]
        assert str_new_task != str_old_task
        js_new_task = _task(cluster, str_leader, headers, str_new_task)
        assert js_new_task.get("state") == "QUEUED", js_new_task

        js_flow_base = multimodal.flow(view, headers, str_package)
        assert js_flow_base.get("state") == "QC_QUEUED", js_flow_base
        assert (js_flow_base.get("previous_review") or {}).get("review_id") == \
            js_old_review.get("review_id"), js_flow_base
        js_history_base = multimodal.history(view, headers, str_package)
        js_reviews_base = _get_json(
            cluster, str_leader,
            f"/v1/packages/{str_package}/annotation/episodes/0/reviews", headers)
        js_config_base = _get_json(
            cluster, str_leader,
            f"/v1/admin/quality/project-configs/{fixture['config_id']}", headers)
        js_activation_base = _get_json(
            cluster, str_leader, "/v1/admin/quality/activation", headers)
        js_qc_ref = js_flow_reviewed["qc_ref"]
        js_info_base = _get_json(
            cluster, str_leader,
            f"/v1/packages/{js_qc_ref['package_id']}/versions/{js_qc_ref['version']}",
            headers)
        js_report_entry = _entry(js_info_base, "qc/episodes/000000.json")
        js_curves_entry = _entry(js_info_base, fixture["curves_ref"]["path"])
        js_index_entry = _entry(js_info_base, "qc/index.json")
        by_report_base = _get_bytes(
            cluster, str_leader, js_report_entry["blob_id"], headers)
        by_curves_base = _get_bytes(
            cluster, str_leader, js_curves_entry["blob_id"], headers)
        assert hashlib.sha256(by_report_base).hexdigest() == \
            js_qc_ref["report_sha256"]
        assert hashlib.sha256(by_curves_base).hexdigest() == \
            fixture["curves_ref"]["sha256"]
        evidence["facts"] = {
            "source": str_package,
            "config_id": fixture["config_id"],
            "config_digest": fixture["config_digest"],
            "qc_package": js_qc_ref["package_id"],
            "qc_version": js_qc_ref["version"],
            "report_sha256": js_qc_ref["report_sha256"],
            "report_bytes": len(by_report_base),
            "curves_sha256": fixture["curves_ref"]["sha256"],
            "curves_bytes": len(by_curves_base),
            "old_task": str_old_task,
            "new_task": str_new_task,
            "old_review_id": js_old_review.get("review_id"),
            "flow_generation": js_flow_base.get("generation"),
            "activation_revision": js_activation_base.get("revision"),
            "manifest_digest": js_info_base.get("manifest_digest"),
        }

        # 2) 停掉全部三个进程；原根保留，只让 CLI 读取。
        cluster.stop_all()
        assert all(not cluster.alive(n) for n in smoke.k_nodes)
        for str_node in smoke.k_nodes:
            assert (cluster.m_map_root[str_node] / "meta").is_dir()
            assert (cluster.m_map_root[str_node] / "raft").is_dir()
        map_original_sig = {
            n: _tree_signature(cluster.m_map_root[n]) for n in smoke.k_nodes}

        # 3) 每个节点独立冷备份、校验、恢复到预先不存在的新根。
        path_backups = path_stage / "backups"
        path_backups.mkdir(parents=True, exist_ok=True)
        path_restored_root = path_stage / "restored-roots"
        path_restored_root.mkdir(parents=True, exist_ok=True)
        map_restored: dict[str, Path] = {}
        for str_node in smoke.k_nodes:
            path_backup = path_backups / str_node
            assert not path_backup.exists()
            env = _cli_env(cluster.m_map_root[str_node], str_node)
            res_backup = _run_cli(
                ["backup", "--storage-root", str(cluster.m_map_root[str_node]),
                 "--output", str(path_backup)], env)
            assert res_backup.returncode == 0, (
                res_backup.returncode, res_backup.stdout, res_backup.stderr)
            js_manifest = json.loads(
                (path_backup / "manifest.json").read_text(encoding="utf-8"))
            assert js_manifest.get("node_id") == str_node, js_manifest
            assert js_manifest.get("cluster_id") == smoke.k_cluster_id, js_manifest
            res_verify = _run_cli(
                ["backup", "--verify", str(path_backup)], env)
            assert res_verify.returncode == 0, (
                res_verify.returncode, res_verify.stdout, res_verify.stderr)
            path_restored = path_restored_root / str_node
            assert not path_restored.exists()
            res_restore = _run_cli(
                ["restore", "--input", str(path_backup),
                 "--storage-root", str(path_restored)], env)
            assert res_restore.returncode == 0, (
                res_restore.returncode, res_restore.stdout, res_restore.stderr)
            assert (path_restored / "meta").is_dir()
            assert (path_restored / "raft").is_dir()
            map_restored[str_node] = path_restored
            evidence["backups"][str_node] = {
                "files": _backup_files(res_backup.stdout),
                "bytes": js_manifest.get("total_bytes"),
                "verified": True,
                "restored_files": _backup_files(res_restore.stdout),
            }

        # 原根仍停机且存在；不删除、不重启、不作为恢复目标。
        assert all(not cluster.alive(n) for n in smoke.k_nodes)
        for str_node in smoke.k_nodes:
            assert cluster.m_map_root[str_node].is_dir()
            assert cluster.m_map_root[str_node] != map_restored[str_node]
            assert _tree_signature(cluster.m_map_root[str_node]) == \
                map_original_sig[str_node], f"原运行根被修改：{str_node}"
        evidence["originals"]["untouched"] = True

        # 4) 只启动三个恢复根；动态端口重新分配，cluster/node 身份保持不变。
        restored = smoke.Cluster(
            path_stage / "restored-cluster", k_bin,
            map_extra_env={"SNAPSHOT_THRESHOLD": "100",
                           "SNAPSHOT_MIN_INTERVAL_MS": "1000",
                           "METRICS_REFRESH_SECONDS": "1"})
        restored.m_map_root = map_restored
        restored.m_path_root.mkdir(parents=True, exist_ok=True)
        restored.start_all()
        assert restored.wait_ready(smoke.k_nodes, 180), "恢复集群未全部 ready"
        str_restored_leader = restored.wait_leader(smoke.k_nodes, 120)
        assert str_restored_leader is not None, "恢复集群未选出 Leader"
        pids_after = {n: p.pid for n, p in restored.m_map_proc.items()}
        assert len(set(pids_after.values())) == 3, pids_after
        assert not (set(pids_after.values()) & set(pids_before.values()))
        evidence["restored"] = {
            "leader": str_restored_leader,
            "pids": pids_after,
            "nodes": list(smoke.k_nodes),
        }

        view_restored = _view(
            restored, str_restored_leader, path_stage / "restored-work")
        Path(view_restored.root).mkdir(parents=True, exist_ok=True)
        headers_restored = multimodal.login(
            view_restored, k_admin, k_password)
        headers_restored["X-Project-ID"] = smoke.k_project

        # 5) 三个恢复节点逐项读回同一套 QC 事实与正文。
        for str_node in smoke.k_nodes:
            _wait_get_equal(
                restored, str_node,
                f"/v1/quality/packages/{str_package}/episodes/0",
                headers_restored, js_flow_base)
            _wait_get_equal(
                restored, str_node,
                f"/v1/quality/packages/{str_package}/episodes/0/history",
                headers_restored, js_history_base)
            _wait_get_equal(
                restored, str_node,
                f"/v1/packages/{str_package}/annotation/episodes/0/reviews",
                headers_restored, js_reviews_base)
            _wait_get_equal(
                restored, str_node,
                f"/v1/admin/quality/project-configs/{fixture['config_id']}",
                headers_restored, js_config_base)
            _wait_get_equal(
                restored, str_node, "/v1/admin/quality/activation",
                headers_restored, js_activation_base)
            _wait_get_equal(
                restored, str_node, f"/v1/conversions/{str_old_task}",
                headers_restored, js_old_task)
            _wait_get_equal(
                restored, str_node, f"/v1/conversions/{str_new_task}",
                headers_restored, js_new_task)
            js_flow_node = _get_json(
                restored, str_node,
                f"/v1/quality/packages/{str_package}/episodes/0",
                headers_restored)
            assert (js_flow_node.get("previous_review") or {}).get("review_id") == \
                js_old_review.get("review_id"), js_flow_node
            js_info_node = _get_json(
                restored, str_node,
                f"/v1/packages/{js_qc_ref['package_id']}/versions/{js_qc_ref['version']}",
                headers_restored)
            assert js_info_node.get("manifest_digest") == \
                js_info_base.get("manifest_digest"), js_info_node
            assert _entry(js_info_node, "qc/episodes/000000.json") == js_report_entry
            assert _entry(js_info_node, fixture["curves_ref"]["path"]) == js_curves_entry
            assert _entry(js_info_node, "qc/index.json") == js_index_entry
            assert _get_bytes(
                restored, str_node, js_report_entry["blob_id"],
                headers_restored) == by_report_base
            assert _get_bytes(
                restored, str_node, js_curves_entry["blob_id"],
                headers_restored) == by_curves_base

        evidence["complete"] = True
    finally:
        if restored is not None:
            restored.stop_all()
        cluster.stop_all()
        (path_stage / "t23-qc-cluster-cold-evidence.json").write_text(
            json.dumps(evidence, indent=2, ensure_ascii=False) + "\n",
            encoding="utf-8")
