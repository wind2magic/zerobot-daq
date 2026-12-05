"""T23：单节点 QC 冷备份/恢复（真实 CLI + 真实 storage-server）。

流程：真实单节点 loopback 服务上 seed modern QC（报告 + curves），完成公开
review ACCEPT 与一次 recheck；停机后运行真实的
`python -m sp_admin backup|backup --verify|restore`，把备份恢复到一个全新的
disposable 根，再用同一 NODE_ID/CLUSTER_ID、显式单节点无 peer 配置启动，
逐项比较 config/activation、flow/history/reviews、original/new task、
previous_review、旧 schema2 manifest/report/curves 引用与实际字节。

负向检查：
- 原服务仍在运行时 `backup` 必须被实例锁拒绝（退出 2）；
- 用错误的 NODE_ID 恢复必须被身份门禁拒绝（退出 2），且不创建目标根；
- 不使用 `SP_ALLOW_RESTORE_IDENTITY_MISMATCH`、不使用 `--force`。

边界：单节点冷备份只验证该节点离线恢复与 QC 事实保留，不声称三节点灾备；
CLI 只使用临时 loopback 根与本地子进程，不触碰真实录制或外部网络。
"""

from __future__ import annotations

import hashlib
import json
import os
import socket
import subprocess
import sys
import time
import types
from pathlib import Path
from urllib.parse import urlparse

import requests

import qc_multimodal_flow as multimodal
import sp_server

k_repo_root = Path(__file__).resolve().parents[2]
k_password = "t23-cold-qc-pw-01"
k_admin = "t23-cold-qc-admin"
k_node = "node-1"
k_cluster = "t23-qc-cold-cluster"
k_empty_basis = "已逐帧查看完整 episode，确认没有任何可标注事件"


def _view(str_endpoint: str, path_root: Path):
    return types.SimpleNamespace(endpoint=str_endpoint, root=Path(path_root),
                                 project="")


def _get_json(str_endpoint: str, str_path: str, headers: dict) -> dict:
    res = requests.get(f"{str_endpoint}{str_path}", headers=headers, timeout=60)
    assert res.status_code == 200, (str_path, res.status_code, res.text[:400])
    return res.json()


def _get_bytes(str_endpoint: str, str_blob: str, headers: dict) -> bytes:
    res = requests.get(f"{str_endpoint}/v1/blobs/{str_blob}", headers=headers,
                       timeout=60)
    assert res.status_code == 200, (str_blob, res.status_code)
    return res.content


def _entry(js_info: dict, str_path: str) -> dict:
    for js_entry in (js_info.get("manifest") or {}).get("entries", []):
        if js_entry.get("path") == str_path:
            return js_entry
    raise AssertionError(f"版本缺少清单条目：{str_path}")


def _flow(str_endpoint: str, headers: dict, str_package: str) -> dict:
    return _get_json(str_endpoint,
                     f"/v1/quality/packages/{str_package}/episodes/0", headers)


def _history(str_endpoint: str, headers: dict, str_package: str) -> dict:
    return _get_json(str_endpoint,
                     f"/v1/quality/packages/{str_package}/episodes/0/history",
                     headers)


def _reviews(str_endpoint: str, headers: dict, str_package: str) -> dict:
    return _get_json(
        str_endpoint,
        f"/v1/packages/{str_package}/annotation/episodes/0/reviews", headers)


def _task(str_endpoint: str, headers: dict, str_task: str) -> dict:
    return _get_json(str_endpoint, f"/v1/conversions/{str_task}", headers)


def _accept_empty_review(str_endpoint: str, headers: dict, str_package: str) -> dict:
    res = requests.post(
        f"{str_endpoint}/v1/packages/{str_package}/annotation/episodes/0/claim",
        headers=headers, json={"purpose": "review"}, timeout=30)
    assert res.status_code == 201, (res.status_code, res.text[:400])
    js_claim = res.json()
    js_flow = _flow(str_endpoint, headers, str_package)
    body = {
        "lease_token": js_claim["lease_token"],
        "decision": "ACCEPT",
        "reason": "T23 cold backup baseline review",
        "expected_revision": js_flow["revision"],
        "round": js_flow["round"],
        "generation": js_flow["generation"],
        "qc_ref": js_flow["qc_ref"],
        "empty_event_basis": k_empty_basis,
        "event_confirmations": [],
    }
    res = requests.post(
        f"{str_endpoint}/v1/quality/packages/{str_package}/episodes/0/actions/review",
        headers=multimodal.write_headers(headers, "t23-cold-review"),
        json=body, timeout=60)
    assert res.status_code == 200, (res.status_code, res.text[:400])
    js_out = res.json()
    assert js_out.get("state") == "APPROVED", js_out
    assert (js_out.get("review") or {}).get("decision") == "ACCEPT", js_out
    return js_out


def _recheck(str_endpoint: str, headers: dict, str_package: str,
             js_flow: dict) -> dict:
    res = requests.post(
        f"{str_endpoint}/v1/quality/packages/{str_package}/episodes/0/actions/recheck",
        headers=multimodal.write_headers(headers, "t23-cold-recheck"),
        json={"expected_revision": js_flow["revision"],
              "round": js_flow["round"], "qc_ref": js_flow["qc_ref"],
              "reason": "T23 cold backup recheck"}, timeout=60)
    assert res.status_code == 200, (res.status_code, res.text[:400])
    return res.json()


def _cli_env(path_root: Path, str_node: str = k_node) -> dict:
    env = dict(os.environ)
    env["PYTHONPATH"] = os.pathsep.join(
        [str(k_repo_root / "python")] +
        ([env["PYTHONPATH"]] if env.get("PYTHONPATH") else []))
    env["PYTHONDONTWRITEBYTECODE"] = "1"
    env["STORAGE_ROOT"] = str(path_root)
    env["NODE_ID"] = str_node
    env["CLUSTER_ID"] = k_cluster
    env["CLUSTER_NODES"] = k_node
    env["CLUSTER_NODE_ENDPOINTS"] = ""
    env.pop("SP_ALLOW_RESTORE_IDENTITY_MISMATCH", None)
    return env


def _run_cli(v_argv: list[str], env: dict) -> subprocess.CompletedProcess:
    return subprocess.run([sys.executable, "-m", "sp_admin", *v_argv],
                          cwd=str(k_repo_root), env=env, capture_output=True,
                          text=True, timeout=180)


def _wait_port_closed(str_endpoint: str, n_timeout: float = 10.0) -> None:
    path = urlparse(str_endpoint)
    n_port = int(path.port or 0)
    assert n_port > 0
    tp_end = time.monotonic() + n_timeout
    while time.monotonic() < tp_end:
        with socket.socket() as sock:
            sock.settimeout(0.5)
            if sock.connect_ex(("127.0.0.1", n_port)) != 0:
                return
        time.sleep(0.1)
    raise AssertionError(f"原 loopback 端口仍在监听：{n_port}")


def _signature(path_root: Path):
    map_files = {}
    for path_entry in sorted(path_root.rglob("*")):
        str_rel = path_entry.relative_to(path_root).as_posix()
        if str_rel == "instance.lock":
            continue
        if path_entry.is_symlink():
            map_files[str_rel] = ["link", os.readlink(path_entry)]
        elif path_entry.is_file():
            map_files[str_rel] = [
                "file", path_entry.stat().st_size,
                hashlib.sha256(path_entry.read_bytes()).hexdigest()]
    st_lock = (path_root / "instance.lock").stat()
    return map_files, {"ino": st_lock.st_ino, "size": st_lock.st_size,
                       "mode": st_lock.st_mode}


def test_backup_restore_qc_single_node(tmp_path):
    path_bin = sp_server.server_bin_or_skip()
    path_original = tmp_path / "original-root"
    path_original.mkdir()
    str_project = sp_server.bootstrap_project("t23-qc-cold", path_original)
    sp_server.bootstrap_user(k_admin, k_password, [(str_project, True)],
                             path_original, b_admin=True)
    evidence = {
        "test": "t23-qc-cold-backup-restore",
        "complete": False,
        "limits": {
            "scope": "single-node cold backup/restore; not cluster disaster recovery",
            "identity_override_used": False,
            "restore_force_used": False,
            "tokens_recorded": False,
        },
        "cli": {},
        "facts": {},
    }
    proc = None
    proc_restored = None
    try:
        proc, str_endpoint = sp_server.launch_distributed_server(
            path_original,
            map_extra_env={"NODE_ID": k_node, "CLUSTER_ID": k_cluster,
                           "CLUSTER_NODES": k_node,
                           "CLUSTER_NODE_ENDPOINTS": "",
                           "LOG_PATH": str(tmp_path / "original-server.log")},
            path_bin=path_bin, str_log_tag="t23-qc-cold-original")
        server = _view(str_endpoint, tmp_path / "seed-work")
        Path(server.root).mkdir(parents=True, exist_ok=True)
        server.project = str_project
        headers = multimodal.login(server, k_admin, k_password)

        fixture = multimodal.seed_awaiting_review(
            server, headers, v_events=[], b_curves=True)
        str_package = fixture["package_id"]
        _accept_empty_review(str_endpoint, headers, str_package)
        js_flow_approved = _flow(str_endpoint, headers, str_package)
        assert js_flow_approved["state"] == "APPROVED", js_flow_approved
        js_old_review = js_flow_approved["review"]
        assert js_old_review["decision"] == "ACCEPT", js_old_review
        str_old_task = fixture["task_id"]
        js_old_task = _task(str_endpoint, headers, str_old_task)
        assert js_old_task["state"] == "SUCCEEDED", js_old_task
        js_old_qc_ref = js_flow_approved["qc_ref"]
        assert js_old_task.get("result_package_id") == js_old_qc_ref["package_id"]
        assert int(js_old_task.get("result_version") or 0) == int(js_old_qc_ref["version"])
        js_qc_info = _get_json(
            str_endpoint,
            f"/v1/packages/{js_old_qc_ref['package_id']}/versions/{js_old_qc_ref['version']}",
            headers)
        js_report_entry = _entry(js_qc_info, "qc/episodes/000000.json")
        js_curves_entry = _entry(js_qc_info, fixture["curves_ref"]["path"])
        js_index_entry = _entry(js_qc_info, "qc/index.json")
        by_report = _get_bytes(str_endpoint, js_report_entry["blob_id"], headers)
        by_curves = _get_bytes(str_endpoint, js_curves_entry["blob_id"], headers)
        assert hashlib.sha256(by_report).hexdigest() == js_old_qc_ref["report_sha256"]
        assert hashlib.sha256(by_curves).hexdigest() == \
            fixture["curves_ref"]["sha256"]
        assert len(by_curves) == fixture["curves_ref"]["size"]

        # 真实 recheck：保留旧 review 为 previous_review，并产生新代次任务。
        n_new_generation = int(js_flow_approved["generation"]) + 1
        js_flow_rechecked = _recheck(str_endpoint, headers, str_package,
                                     js_flow_approved)
        assert js_flow_rechecked["state"] == "QC_QUEUED", js_flow_rechecked
        assert int(js_flow_rechecked["generation"]) == n_new_generation
        assert js_flow_rechecked["previous_review"]["review_id"] == \
            js_old_review["review_id"]
        str_new_task = js_flow_rechecked["task_id"]
        assert str_new_task != str_old_task
        js_new_task = _task(str_endpoint, headers, str_new_task)
        assert js_new_task["state"] == "QUEUED", js_new_task

        js_flow_base = _flow(str_endpoint, headers, str_package)
        js_history_base = _history(str_endpoint, headers, str_package)
        js_reviews_base = _reviews(str_endpoint, headers, str_package)
        js_config_base = _get_json(
            str_endpoint,
            f"/v1/admin/quality/project-configs/{fixture['config_id']}", headers)
        js_activation_base = _get_json(
            str_endpoint, "/v1/admin/quality/activation", headers)
        assert js_flow_base["previous_review"]["review_id"] == js_old_review["review_id"]

        # 运行中备份必须被实例锁拒绝（真实服务持有同一把 flock）。
        path_running_backup = tmp_path / "backup-while-running"
        js_running = _run_cli(
            ["backup", "--storage-root", str(path_original),
             "--output", str(path_running_backup)], _cli_env(path_original))
        evidence["cli"]["backup_while_running"] = js_running.returncode
        assert js_running.returncode == 2, (js_running.returncode,
                                            js_running.stdout, js_running.stderr)
        assert "取不到实例锁" in js_running.stderr, js_running.stderr
        evidence["cli"]["running_rejected_by_instance_lock"] = True
        assert not path_running_backup.exists()

        sp_server.terminate(proc)
        proc = None
        _wait_port_closed(str_endpoint)
        map_original, js_lock_original = _signature(path_original)

        path_backup = tmp_path / "backup"
        js_backup = _run_cli(
            ["backup", "--storage-root", str(path_original),
             "--output", str(path_backup)], _cli_env(path_original))
        evidence["cli"]["backup"] = js_backup.returncode
        assert js_backup.returncode == 0, (js_backup.stdout, js_backup.stderr)
        js_verify = _run_cli(["backup", "--verify", str(path_backup)],
                             _cli_env(path_original))
        evidence["cli"]["verify"] = js_verify.returncode
        assert js_verify.returncode == 0, (js_verify.stdout, js_verify.stderr)
        js_manifest = json.loads(
            (path_backup / "manifest.json").read_text(encoding="utf-8"))
        assert js_manifest["node_id"] == k_node
        assert js_manifest["cluster_id"] == k_cluster
        assert js_manifest["files"]
        assert all(js_item.get("path") != "instance.lock"
                   for js_item in js_manifest["files"])

        path_wrong = tmp_path / "wrong-identity-restore"
        js_wrong = _run_cli(
            ["restore", "--storage-root", str(path_wrong),
             "--input", str(path_backup)],
            _cli_env(path_wrong, str_node="node-2"))
        evidence["cli"]["restore_wrong_identity"] = js_wrong.returncode
        assert js_wrong.returncode == 2, (js_wrong.returncode, js_wrong.stderr)
        assert "备份身份与当前节点不一致" in js_wrong.stderr and \
            "NODE_ID: 备份=node-1 当前=node-2" in js_wrong.stderr, js_wrong.stderr
        evidence["cli"]["restore_rejected_by_node_id"] = True
        assert not path_wrong.exists()

        path_restored = tmp_path / "restored-root"
        js_restore = _run_cli(
            ["restore", "--storage-root", str(path_restored),
             "--input", str(path_backup)], _cli_env(path_restored))
        evidence["cli"]["restore"] = js_restore.returncode
        assert js_restore.returncode == 0, (js_restore.stdout, js_restore.stderr)
        assert (path_restored / "meta").is_dir()
        assert (path_restored / "raft").is_dir()

        proc_restored, str_endpoint_restored = sp_server.launch_distributed_server(
            path_restored,
            map_extra_env={"NODE_ID": k_node, "CLUSTER_ID": k_cluster,
                           "CLUSTER_NODES": k_node,
                           "CLUSTER_NODE_ENDPOINTS": "",
                           "LOG_PATH": str(tmp_path / "restored-server.log")},
            path_bin=path_bin, str_log_tag="t23-qc-cold-restored")
        server_restored = _view(str_endpoint_restored, path_restored)
        server_restored.project = str_project
        headers_restored = multimodal.login(server_restored, k_admin, k_password)

        js_flow_restored = _flow(str_endpoint_restored, headers_restored, str_package)
        assert js_flow_restored == js_flow_base, js_flow_restored
        assert _history(str_endpoint_restored, headers_restored, str_package) == \
            js_history_base
        assert _reviews(str_endpoint_restored, headers_restored, str_package) == \
            js_reviews_base
        assert _get_json(
            str_endpoint_restored,
            f"/v1/admin/quality/project-configs/{fixture['config_id']}",
            headers_restored) == js_config_base
        assert _get_json(
            str_endpoint_restored, "/v1/admin/quality/activation",
            headers_restored) == js_activation_base
        assert _task(str_endpoint_restored, headers_restored, str_old_task) == \
            js_old_task
        assert _task(str_endpoint_restored, headers_restored, str_new_task) == \
            js_new_task

        js_qc_info_restored = _get_json(
            str_endpoint_restored,
            f"/v1/packages/{js_old_qc_ref['package_id']}/versions/{js_old_qc_ref['version']}",
            headers_restored)
        assert js_qc_info_restored["manifest_digest"] == js_qc_info["manifest_digest"]
        assert _entry(js_qc_info_restored, "qc/episodes/000000.json") == js_report_entry
        assert _entry(js_qc_info_restored, fixture["curves_ref"]["path"]) == \
            js_curves_entry
        assert _entry(js_qc_info_restored, "qc/index.json") == js_index_entry
        assert _get_bytes(str_endpoint_restored, js_report_entry["blob_id"],
                          headers_restored) == by_report
        assert _get_bytes(str_endpoint_restored, js_curves_entry["blob_id"],
                          headers_restored) == by_curves

        evidence["facts"] = {
            "project_id": str_project,
            "package_id": str_package,
            "config_id": fixture["config_id"],
            "config_digest": fixture["config_digest"],
            "flow_state": js_flow_base["state"],
            "generation": js_flow_base["generation"],
            "previous_review_id": js_old_review["review_id"],
            "old_task": {"task_id": str_old_task, "state": js_old_task["state"],
                         "result_package_id": js_old_task.get("result_package_id"),
                         "result_version": js_old_task.get("result_version")},
            "new_task": {"task_id": str_new_task, "state": js_new_task["state"]},
            "qc_package": js_old_qc_ref["package_id"],
            "qc_version": js_old_qc_ref["version"],
            "report_sha256": hashlib.sha256(by_report).hexdigest(),
            "report_bytes": len(by_report),
            "curves_sha256": hashlib.sha256(by_curves).hexdigest(),
            "curves_bytes": len(by_curves),
            "backup_files": len(js_manifest["files"]),
            "backup_bytes": js_manifest["total_bytes"],
            "lock_original": js_lock_original,
        }

        sp_server.terminate(proc_restored)
        proc_restored = None
        map_after, js_lock_after = _signature(path_original)
        assert map_after == map_original, "原停机数据根文件签名不得变化"
        assert js_lock_after == js_lock_original, "原实例锁 inode/状态不得变化"
        evidence["complete"] = True
    finally:
        if proc_restored is not None:
            sp_server.terminate(proc_restored)
        if proc is not None:
            sp_server.terminate(proc)
        (tmp_path / "t23-qc-cold-evidence.json").write_text(
            json.dumps(evidence, indent=2, ensure_ascii=False) + "\n",
            encoding="utf-8")
