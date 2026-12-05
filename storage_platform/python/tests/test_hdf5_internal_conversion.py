"""阶段 0-6：HDF5 内转的阻断级失败 —— 坏样本 → 任务 FAILED 且**不发布任何版本**。

用例经公开 API 上传一个真实损坏的 HDF5（必需流长度不一致）、创建 `hdf5-to-lerobot-v3`
转换任务，并让**真实 Worker**（`python -m sp_worker`）去领取执行。坏样本在结构/长度校验
阶段就失败，因此不触发数据集写入，也就不需要 LeRobot/pandas/Pillow。

契约：方案 §3.0（阻断级问题使整个转换任务失败、不发布正式版本）、客户端架构 §3.3/§4.3。
"""

from __future__ import annotations

import os
import subprocess
import sys
import time
import types
from pathlib import Path

import h5py
import numpy as np
import pytest
import requests

import sp_server
from tests.test_annotation_smoke import _program_session, k_password

k_repo_root = Path(__file__).resolve().parents[2]

# 模块级 gate：缺二进制时跳过；SP_TEST_SERVER_BIN 配错或 SP_REQUIRE_SERVER_BIN=1
#   时为硬错误（语义见 sp_server.server_bin_or_skip）。
sp_server.server_bin_or_skip()


@pytest.fixture(scope="module")
def server(tmp_path_factory):
    path_root = tmp_path_factory.mktemp("hdf5-conv")
    str_project = sp_server.bootstrap_project("hdf5conv", path_root)
    sp_server.bootstrap_user("anna", k_password, [(str_project, True)], path_root)
    proc, str_endpoint = sp_server.launch_distributed_server(
        path_root, str_log_tag="sp-hdf5-conv")
    try:
        yield types.SimpleNamespace(endpoint=str_endpoint, root=path_root, project=str_project)
    finally:
        sp_server.terminate(proc)


def _start_worker(server, path_workdir: Path):
    """启动真实 Worker（复用 §7 的账号登录通道；轮询 1 s）。"""
    path_password = path_workdir / "worker.pass"
    path_password.write_text(k_password + "\n", encoding="utf-8")
    path_password.chmod(0o600)
    env = dict(os.environ,
               PYTHONPATH=os.pathsep.join([str(k_repo_root / "worker"),
                                           str(k_repo_root / "python")]),
               SP_ENDPOINT=server.endpoint, SP_USERNAME="anna",
               SP_PASSWORD_FILE=str(path_password), SP_PROJECT_ID=server.project,
               SP_WORKER_ID="hdf5-conv-worker", SP_POLL_SECONDS="1",
               SP_CONVERT_TIMEOUT_SECONDS="120")
    h_log = open(path_workdir / "worker.log", "w", encoding="utf-8")
    proc = subprocess.Popen([sys.executable, "-m", "sp_worker"], env=env,
                            cwd=str(path_workdir), stdout=h_log, stderr=subprocess.STDOUT)
    return proc, h_log


def _write_bad_hdf5(path_file: Path) -> None:
    """必需流长度不一致（qpos 5 行、actions 4 行）→ 阻断级（§3.0）。"""
    with h5py.File(path_file, "w") as handle:
        handle.attrs["recorder_version"] = "recorder-v0"
        handle.create_dataset("observations/qpos", data=np.zeros((5, 16)))
        handle.create_dataset("actions", data=np.zeros((4, 16)))
        handle.create_dataset("observations/timestamps", data=np.arange(5) * 33.3)
        handle.create_dataset("observations/images/cam_d435", data=np.zeros((5, 4)))


def test_bad_hdf5_conversion_fails_without_publishing(server):
    from sp_client.client import StorageClient
    from sp_client.manifest import build_manifest

    h = _program_session(server)
    path_workdir = server.root / "work"
    path_workdir.mkdir(exist_ok=True)
    path_bad = path_workdir / "episode_386.hdf5"
    _write_bad_hdf5(path_bad)

    with StorageClient(server.endpoint, h["Authorization"].split(" ", 1)[1],
                       str_project=server.project) as client:
        blob = client.upload_file(path_bad)
        package = client.create_package()
        version = client.create_version(package.str_package_id, 0, opt_note="bad hdf5")
        js_manifest = build_manifest([{"path": "hdf5/episode_386.hdf5", "role": "raw",
                                       "blob_id": blob.str_blob_id}])
        res_manifest = client.set_manifest(package.str_package_id, version.n_version, js_manifest)
        client.publish_version(package.str_package_id, version.n_version,
                               res_manifest.str_manifest_digest)
        str_archive, n_archive = package.str_package_id, version.n_version
        v_before = client.list_packages(n_limit=50).v_items

    assert len(v_before) == 1, [p.str_package_id for p in v_before]

    res_task = requests.post(f"{server.endpoint}/v1/conversions",
                             headers={**h, "Idempotency-Key": "bad-hdf5-1"}, timeout=30,
                             json={"source_package_id": str_archive,
                                   "source_version": n_archive,
                                   "converter": "hdf5-to-lerobot-v3", "parameters": {}})
    assert res_task.status_code == 201, res_task.text
    str_task = res_task.json()["task_id"]

    proc_worker, h_log = _start_worker(server, path_workdir)
    try:
        d_end = time.time() + 180.0
        js_task = {}
        while time.time() < d_end:
            res_get = requests.get(f"{server.endpoint}/v1/conversions/{str_task}", headers=h,
                                   timeout=30)
            assert res_get.status_code == 200, res_get.text
            js_task = res_get.json()
            if js_task.get("state") in ("FAILED", "SUCCEEDED", "CANCELED"):
                break
            time.sleep(2.0)
    finally:
        proc_worker.terminate()
        try:
            proc_worker.wait(timeout=15)
        except subprocess.TimeoutExpired:
            proc_worker.kill()
        h_log.close()

    assert js_task.get("state") == "FAILED", js_task
    assert "长度不一致" in str(js_task.get("error")), js_task
    assert not js_task.get("result_package_id"), js_task

    # 未发布任何派生版本：项目里仍然只有 HDF5 归档这一个包（§3.0）。
    with StorageClient(server.endpoint, h["Authorization"].split(" ", 1)[1],
                       str_project=server.project) as client:
        v_after = client.list_packages(n_limit=50).v_items
    assert len(v_after) == 1, [p.str_package_id for p in v_after]
    assert v_after[0].str_package_id == str_archive
