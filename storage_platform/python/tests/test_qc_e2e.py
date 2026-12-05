"""阶段 B 端到端：真实 Worker 跑 `lerobot-event-qc`，产出独立 QC 派生包。

链路：HDF5 归档 → `hdf5-to-lerobot-v3` 内转（真实 Worker）→ 在派生包上创建
`lerobot-event-qc` 任务 → 真实 Worker 转换 → QC 派生包发布（qc/index.json +
qc/episodes/NNNNNN.json）。断言 §7.0 闸门放行内转产物，且 QC 不改写/不推进源包版本。

输入默认在临时目录生成，不依赖仓库外真实样本；SP_QC_E2E_HDF5 可指定真实录制补充验收。
Worker 需用装有 LeRobot/pandas 的 python（`SP_E2E_WORKER_PYTHON` 或 ~/opt/lerobot-venv）。
本用例因此在两套解释器下都必须能收集：LeRobot venv 的 site-packages 里存在与仓库 `python/tests`
同名的常规包 `tests`（常规包优先于命名空间包），故此处对环境做兼容导入（见下方 try/except）。
"""

from __future__ import annotations

import importlib.util
import json
import os
import subprocess
import sys
import time
import types
import uuid
import hashlib
from pathlib import Path

import pytest
import requests

try:  # 常规路径：仓库 pytest 配置把 python/ 放进 sys.path（python/tests 是命名空间包）
    from tests import sp_server
except ImportError:  # LeRobot venv 里 site-packages 有同名的常规包 tests，会抢先解析
    import importlib.util as _importlib_util

    _path_helpers = Path(__file__).resolve().parent / "sp_server.py"
    _obj_spec = _importlib_util.spec_from_file_location("sp_server", _path_helpers)
    sp_server = _importlib_util.module_from_spec(_obj_spec)
    _obj_spec.loader.exec_module(sp_server)  # type: ignore[union-attr]
from test_annotation_smoke import _program_session, k_password

k_repo_root = Path(__file__).resolve().parents[2]
k_worker_python = os.environ.get("SP_E2E_WORKER_PYTHON",
                                 str(Path.home() / "opt" / "lerobot-venv" / "bin" / "python"))
if "SP_E2E_WORKER_PYTHON" in os.environ and not Path(k_worker_python).is_file():
    raise RuntimeError(f"SP_E2E_WORKER_PYTHON 不存在：{k_worker_python}")
if not Path(k_worker_python).is_file() and importlib.util.find_spec("lerobot") is not None:
    k_worker_python = sys.executable

# 模块级 gate：缺二进制时跳过；SP_TEST_SERVER_BIN 配错或 SP_REQUIRE_SERVER_BIN=1
#   时为硬错误（语义见 sp_server.server_bin_or_skip）。
sp_server.server_bin_or_skip()

pytestmark = [
    pytest.mark.skipif(not Path(k_worker_python).is_file(),
                       reason="需要装有 LeRobot 的 Worker python（SP_E2E_WORKER_PYTHON）"),
]


@pytest.fixture
def path_qc_hdf5(tmp_path):
    str_recording = os.environ.get("SP_QC_E2E_HDF5")
    if str_recording:
        path_recording = Path(str_recording).resolve()
        assert path_recording.is_file(), f"SP_QC_E2E_HDF5 不存在：{path_recording}"
        return path_recording
    path_sample = tmp_path / "episode_386_synthetic.hdf5"
    subprocess.run([k_worker_python, str(k_repo_root / "scripts" / "make_hdf5_fixture.py"),
                    "--qc-e2e", "--output", str(path_sample)],
                   check=True, capture_output=True, text=True)
    assert path_sample.stat().st_size < 1024 * 1024
    return path_sample


@pytest.fixture(scope="module")
def server(tmp_path_factory):
    path_root = tmp_path_factory.mktemp("qc-e2e")
    str_project = sp_server.bootstrap_project("qce2e", path_root)
    sp_server.bootstrap_user("anna", k_password, [(str_project, True)], path_root)
    proc, str_endpoint = sp_server.launch_distributed_server(path_root, str_log_tag="sp-qc-e2e")
    try:
        yield types.SimpleNamespace(endpoint=str_endpoint, root=path_root, project=str_project)
    finally:
        sp_server.terminate(proc)


def _start_worker(server, path_workdir: Path, str_tag: str,
                  str_username: str = "anna", str_password: str = k_password):
    path_password = path_workdir / "worker.pass"
    path_password.write_text(str_password + "\n", encoding="utf-8")
    path_password.chmod(0o600)
    env = dict(os.environ,
               PYTHONPATH=os.pathsep.join([str(k_repo_root / "worker"),
                                           str(k_repo_root / "python")]),
               SP_ENDPOINT=server.endpoint, SP_USERNAME=str_username,
               SP_PASSWORD_FILE=str(path_password), SP_PROJECT_ID=server.project,
               SP_WORKER_ID=f"qc-e2e-{str_tag}", SP_POLL_SECONDS="1",
               SP_CONVERT_TIMEOUT_SECONDS="300")
    h_log = open(path_workdir / f"worker-{str_tag}.log", "w", encoding="utf-8")
    proc = subprocess.Popen([k_worker_python, "-m", "sp_worker"], env=env,
                            cwd=str(path_workdir), stdout=h_log, stderr=subprocess.STDOUT)
    return proc, h_log


def _stop_worker(proc, h_log):
    proc.terminate()
    try:
        proc.wait(timeout=20)
    except subprocess.TimeoutExpired:
        proc.kill()
        proc.wait(timeout=10)
    h_log.close()


def _wait_task(server, h, str_task, d_timeout):
    d_end = time.time() + d_timeout
    js_task = {}
    while time.time() < d_end:
        res = requests.get(f"{server.endpoint}/v1/conversions/{str_task}", headers=h, timeout=30)
        assert res.status_code == 200, res.text
        js_task = res.json()
        if js_task.get("state") in ("FAILED", "SUCCEEDED", "CANCELED"):
            return js_task
        time.sleep(2.0)
    return js_task


def _download_checked(client, entry, path_output):
    client.download_blob(entry['blob_id'], path_output, b_overwrite=True)
    digest = hashlib.sha256(path_output.read_bytes()).hexdigest()
    head = client.head_blob(entry['blob_id'])
    assert digest == head.str_sha256, (entry['path'], digest, head.str_sha256)
    if entry.get('sha256'):
        assert digest == entry['sha256'], entry['path']
    return {'path': entry['path'], 'blob_id': entry['blob_id'], 'sha256': digest,
            'bytes': path_output.stat().st_size}


def test_qc_end_to_end_publishes_qc_package(server, path_qc_hdf5):
    from sp_client.client import StorageClient
    from sp_client.manifest import build_manifest

    h = _program_session(server)
    path_workdir = server.root / "work"
    path_workdir.mkdir(exist_ok=True)
    artifacts = []

    # 合成输入也必须经过真实上传、内转和 QC 发布；不能用预制派生包跳过内转契约。
    with StorageClient(server.endpoint, h["Authorization"].split(" ", 1)[1],
                       str_project=server.project) as client:
        blob = client.upload_file(path_qc_hdf5)
        package = client.create_package()
        version = client.create_version(package.str_package_id, 0, opt_note="hdf5 archive")
        js_manifest = build_manifest([{"path": f"hdf5/{path_qc_hdf5.name}", "role": "raw",
                                       "blob_id": blob.str_blob_id}])
        res_manifest = client.set_manifest(package.str_package_id, version.n_version, js_manifest)
        client.publish_version(package.str_package_id, version.n_version,
                               res_manifest.str_manifest_digest)
        str_archive, n_archive = package.str_package_id, version.n_version

    # 2) 内转：真实 Worker 把 HDF5 转成 LeRobot v3 派生包。
    res_task = requests.post(f"{server.endpoint}/v1/conversions",
                             headers={**h, "Idempotency-Key": f"qc-e2e-conv-{uuid.uuid4().hex}"},
                             timeout=30,
                             json={"source_package_id": str_archive, "source_version": n_archive,
                                   "converter": "hdf5-to-lerobot-v3", "parameters": {}})
    assert res_task.status_code == 201, res_task.text
    str_conv_task = res_task.json()["task_id"]

    proc, h_log = _start_worker(server, path_workdir, "conv")
    try:
        js_conv = _wait_task(server, h, str_conv_task, 600.0)
    finally:
        _stop_worker(proc, h_log)
    assert js_conv.get("state") == "SUCCEEDED", json.dumps(js_conv, ensure_ascii=False)
    str_derived, n_derived = js_conv["result_package_id"], int(js_conv["result_version"])

    # 3) 在派生包上创建 QC 任务：闸门应放行（内转产物 + 双摘要）。
    res_qc = requests.post(f"{server.endpoint}/v1/conversions",
                           headers={**h, "Idempotency-Key": f"qc-e2e-qc-{uuid.uuid4().hex}"},
                           timeout=30,
                           json={"source_package_id": str_derived, "source_version": n_derived,
                                 "converter": "lerobot-event-qc",
                                 "parameters": {"bindings": {"bindings": []}}})
    assert res_qc.status_code == 201, res_qc.text
    str_qc_task = res_qc.json()["task_id"]

    proc2, h_log2 = _start_worker(server, path_workdir, "qc")
    try:
        js_qc = _wait_task(server, h, str_qc_task, 600.0)
    finally:
        _stop_worker(proc2, h_log2)
    assert js_qc.get("state") == "SUCCEEDED", json.dumps(js_qc, ensure_ascii=False)
    str_qc_pkg, n_qc_ver = js_qc["result_package_id"], int(js_qc["result_version"])

    # 4) QC 包内容：meta/info.json（raw carry）+ qc/index.json + 逐 episode 报告。
    with StorageClient(server.endpoint, h["Authorization"].split(" ", 1)[1],
                       str_project=server.project) as client:
        info = client.get_version(str_qc_pkg, n_qc_ver)
        v_paths = {e.get("path") for e in (info.opt_manifest or {}).get("entries", [])}
        assert "qc/index.json" in v_paths, v_paths
        assert any(str(p).startswith("qc/episodes/") for p in v_paths), v_paths
        # source 指向被检的 LeRobot 版本（§11.2）。
        js_src = info.opt_source or {}
        assert js_src.get("package_id") == str_derived and js_src.get("version") == n_derived

        # 读取 qc/index.json 校验结构与逐 episode 判定。
        entry = next(e for e in info.opt_manifest["entries"] if e["path"] == "qc/index.json")
        path_index = path_workdir / "qc-index.json"
        artifacts.append(_download_checked(client, entry, path_index))
        js_index = json.loads(path_index.read_text(encoding="utf-8"))
        assert js_index["schema_version"] == 1
        assert js_index["source"]["package_id"] == str_derived
        assert js_index["source"]["version"] == n_derived
        assert js_index["source"]["manifest_digest"] == client.get_version(
            str_derived, n_derived).opt_manifest_digest
        assert len(js_index["episodes"]) == 1
        assert js_index["episodes"][0]["decision"] in ("PASS", "REVIEW", "REJECT")
        for row in js_index['episodes']:
            report_path = f"qc/episodes/{row['episode_index']:06d}.json"
            entry_report = next(item for item in info.opt_manifest['entries'] if item['path'] == report_path)
            local = path_workdir / f"episode-{row['episode_index']}.json"
            artifacts.append(_download_checked(client, entry_report, local))
            report = json.loads(local.read_text())
            assert report['episode_index'] == row['episode_index']
            assert report['decision'] == row['decision']
            assert report['annotation_digest'] == row['annotation_digest']

        # C-3：QC 包同时产出抽检与置信区间报表（§10.2），池计数必须与索引判定一致。
        assert "qc/sampling.json" in v_paths, v_paths
        entry_sampling = next(e for e in info.opt_manifest["entries"]
                              if e["path"] == "qc/sampling.json")
        path_sampling = path_workdir / "qc-sampling.json"
        artifacts.append(_download_checked(client, entry_sampling, path_sampling))
        js_sampling = json.loads(path_sampling.read_text(encoding="utf-8"))
        assert js_sampling["schema_version"] == 1
        assert set(js_sampling) >= {"stage", "ratios", "pools", "audited", "errors",
                                    "acceptance", "selected", "blind", "adjust_basis",
                                    "layers", "episodes"}
        map_pool = {"PASS": "pass", "REJECT": "reject", "REVIEW": "review"}
        for str_decision, str_pool in map_pool.items():
            assert js_sampling["pools"][str_pool] == sum(
                1 for js_row in js_index["episodes"] if js_row["decision"] == str_decision)
        assert len(js_sampling["episodes"]) == len(js_index["episodes"])

        # 源包版本未被 QC 推进（QC 是独立派生包，§11.2）。
        src_info = client.get_version(str_derived, n_derived)
        assert src_info.opt_latest_version == n_derived, src_info.opt_latest_version
    if os.environ.get('SP_QC_E2E_REPORT'):
        report = {'status': 'passed', 'input': str(path_qc_hdf5),
                  'input_kind': 'external-recording' if os.environ.get('SP_QC_E2E_HDF5') else 'synthetic',
                  'input_sha256': hashlib.sha256(path_qc_hdf5.read_bytes()).hexdigest(),
                  'archive': {'package_id': str_archive, 'version': n_archive},
                  'derived': {'package_id': str_derived, 'version': n_derived},
                  'qc': {'package_id': str_qc_pkg, 'version': n_qc_ver},
                  'conversion_task': str_conv_task, 'qc_task': str_qc_task,
                  'artifacts': artifacts, 'work_dir': str(server.root)}
        output = Path(os.environ['SP_QC_E2E_REPORT'])
        output.parent.mkdir(parents=True, exist_ok=True)
        output.write_text(json.dumps(report, indent=2) + '\n')
