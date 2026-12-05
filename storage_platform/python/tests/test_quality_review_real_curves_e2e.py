"""真实录制（episode_386 HDF5）的审核曲线端到端证据。

链路（全部走公开 HTTP + 真实 Worker，不使用预置派生包）：

HDF5 归档 → 真实 `hdf5-to-lerobot-v3` 内转 → 真实 `lerobot-v3-preview`
→ 真实 `lerobot-event-qc` 产出 schema=2 报告与逐集曲线 sidecar
→ 真实 Chromium/Vite 审核台读取曲线并与时间轴联动。

为什么需要显式 opt-in：
- 真实样本不在仓库内，也不能在代码里写机器绝对路径。只有设置
  `SP_REAL_CURVES_HDF5=<path>` 才运行；未设置时跳过并说明。
- 已设置但路径不存在是硬失败，不能用 skip 掩盖配置错误。
- Worker 进程由本用例显式带 `SP_QC_MM_MODE=1` 启动，因此领取能力里包含
  `annotated_multimodal_v1` / report schema `2` / 配置契约版本；QC 任务的
  worker_id、converter 与 schema=2 报告共同证明这是真实 Worker 产物。

边界（不要过度解读）：
- 只验证真实样本的传输/曲线/预览/审核台联动；不验证人工 QC 真值或质检准确率。
- `gaps_us` 是 Worker 按配置声明的 `expected_rate_hz`（取自 HDF5 原始 `fps` 属性）
  算出的连续性缺口，不是人工标注的“真实缺口”。
- 原始 `episode_386` 的 recorder-v0-force 时间轴是 non_canonical：由
  `observations/force_sensor_time_ms + observations/force_sensor_age_ms` 重建。
  本用例把配置描述为 recorder wall clock 的 derived 时间，且 alignment.confirmed=false；
  不把该来源说成规范对齐时间，也不声明人工确认过同步。
"""

from __future__ import annotations

import hashlib
import json
import os
import subprocess
import tempfile
import time
import types
from pathlib import Path

import pytest
import requests

import sp_server
from sp_client.client import StorageClient
from sp_client.manifest import build_manifest

from qc_multimodal_flow import (activate, capability, create_project_config,
                                k_curves_path, login, patch_labels,
                                prepare_annotation, submit_annotation,
                                conversion_task, flow, write_headers, _expect)
from test_annotation_smoke import k_password as k_annotation_password
from test_qc_e2e import (_download_checked, _start_worker, _stop_worker,
                         _wait_task, k_repo_root, k_worker_python)

sp_server.server_bin_or_skip()

k_password = "real-curves-pw-01"
k_project_name = "real-curves"
# `test_qc_e2e._start_worker` 固定派生 worker_id 为 `qc-e2e-<tag>`。
k_worker_id = "qc-e2e-real-curves"
k_expected_reference = "state"
# 真实 episode_386 的 16 维状态布局（C++ 配置契约 §2.3 与真实 HDF5 一致）。
k_arm_joints = {"left": [f"l{i}" for i in range(7)],
                "right": [f"r{i}" for i in range(7)]}
k_arm_indices = {"left": list(range(0, 7)), "right": list(range(8, 15))}
k_gripper_indices = {"left": [7], "right": [15]}
k_gripper_names = {"left": ["left_gripper"], "right": ["right_gripper"]}
k_camera_features = {
    "head": "observation.images.base_0_rgb",
    "left_wrist": "observation.images.left_wrist_0_rgb",
    "right_wrist": "observation.images.right_wrist_0_rgb",
}
# 预览索引的相机键是去掉 `observation.images.` 前缀后的短名（Worker §3.2）。
k_preview_cameras = ("base_0_rgb", "left_wrist_0_rgb", "right_wrist_0_rgb")
# 内转报告记录的是原始 HDF5 相机键 → LeRobot 特征名（`worker/sp_worker/hdf5_lerobot.py`）。
k_conversion_camera_features = {
    "cam_d435": "observation.images.base_0_rgb",
    "cam_d405_left": "observation.images.left_wrist_0_rgb",
    "cam_d405_right": "observation.images.right_wrist_0_rgb",
}
k_expected_series = {
    "arm/left": ("recorded", "command"),
    "arm/right": ("recorded", "command"),
    "gripper/left": ("recorded", "command"),
    "gripper/right": ("recorded", "command"),
}


@pytest.fixture(scope="module")
def path_real_hdf5() -> Path:
    """显式 opt-in 的真实 HDF5；缺省跳过，配置错误硬失败。"""

    str_path = (os.environ.get("SP_REAL_CURVES_HDF5") or "").strip()
    if not str_path:
        pytest.skip("未设置 SP_REAL_CURVES_HDF5；该用例只对显式指定的真实 HDF5 运行")
    path_hdf5 = Path(str_path).expanduser().resolve()
    if not path_hdf5.is_file():
        pytest.fail(f"SP_REAL_CURVES_HDF5 指向的文件不存在：{path_hdf5}")
    if not Path(k_worker_python).is_file():
        pytest.skip(f"需要装有 LeRobot/ffmpeg 的 Worker python：{k_worker_python}")
    return path_hdf5


@pytest.fixture(scope="module")
def server(tmp_path_factory, path_real_hdf5: Path):
    path_root = tmp_path_factory.mktemp("real-curves-e2e")
    str_project = sp_server.bootstrap_project(k_project_name, path_root)
    sp_server.bootstrap_user("real-curves-admin", k_password, [(str_project, True)],
                             path_root, b_admin=True)
    proc, str_endpoint = sp_server.launch_distributed_server(
        path_root, map_extra_env={"WEB_LOGIN_RATE_LIMIT_COUNT": "1000"},
        str_log_tag="sp-real-curves")
    try:
        yield types.SimpleNamespace(endpoint=str_endpoint, root=path_root,
                                    project=str_project, project_name=k_project_name)
    finally:
        sp_server.terminate(proc)


def _real_config(f_fps: float) -> dict:
    """通过 C++ 配置契约校验、同时描述真实 16 维布局的冻结配置。

    `time.streams.state` 的 `clock_domain/timestamp_kind` 明确标注为采样机墙钟的派生时间；
    `alignment.confirmed` 保持 false。`expected_rate_hz` 只取 HDF5 原始 `fps` 属性，
    用来让 MM-T02 给出可核对的连续性覆盖（不据此声称人工验证）。
    """

    return {
        "config_contract_version": "1",
        "mode": "annotated_multimodal_v1",
        "rules_version": "qc_v2.0",
        "extractor_version": "fx_v1.3",
        "report_schema_version": "2",
        "mapping_version": "real-episode-386-v1",
        "labels": [],
        "layout": {
            "cameras": [{"role": str_role, "feature": str_feature, "required": True}
                        for str_role, str_feature in k_camera_features.items()],
            "arms": {str_side: {
                "recorded": {"column": "observation.state",
                             "indices": k_arm_indices[str_side],
                             "joint_names": k_arm_joints[str_side]},
                "command": {"column": "action",
                            "indices": k_arm_indices[str_side],
                            "joint_names": k_arm_joints[str_side]},
            } for str_side in ("left", "right")},
            "grippers": {str_side: {
                "recorded": {"column": "observation.state",
                             "indices": k_gripper_indices[str_side],
                             "joint_names": k_gripper_names[str_side]},
                "command": {"column": "action",
                            "indices": k_gripper_indices[str_side],
                            "joint_names": k_gripper_names[str_side]},
                "normalization": {"closed_value": 0.0, "open_value": 1.0},
            } for str_side in ("left", "right")},
        },
        "robot": {"arms": {
            str_side: {"control_mode": "position",
                       "joints": [{"name": str_joint, "type": "revolute",
                                   "input_unit": "rad"}
                                  for str_joint in k_arm_joints[str_side]]}
            for str_side in ("left", "right")}},
        "time": {
            "streams": {"state": {
                "timestamp_column": "timestamp", "unit": "s",
                "clock_domain": "recorder_wall_clock",
                "timestamp_kind": "derived",
                "expected_rate_hz": float(f_fps),
            }},
            "alignment": {
                "reference_stream": k_expected_reference,
                "transform": {"scale": 1.0, "offset_us": 0},
                "max_error_us": 20000,
                # 原始样本没有规范对齐键；不声明人工确认。
                "confirmed": False,
            },
        },
        # 阈值留空：真实样本的人工阈值不在本用例里编造，规则会以 insufficient/unknown 呈现。
        "thresholds": {},
        "training": {"required_streams": [], "required_rules": []},
        "evidence": {},
    }


def _start_mm_worker(server, path_workdir: Path):
    """用现有 Worker 启动器启动进程，并让该进程真实继承 SP_QC_MM_MODE=1。"""

    str_previous = os.environ.get("SP_QC_MM_MODE")
    os.environ["SP_QC_MM_MODE"] = "1"
    try:
        return _start_worker(server, path_workdir, "real-curves",
                             str_username="real-curves-admin", str_password=k_password)
    finally:
        if str_previous is None:
            os.environ.pop("SP_QC_MM_MODE", None)
        else:
            os.environ["SP_QC_MM_MODE"] = str_previous


def _read_json_blob(h: dict, server, str_blob_id: str) -> tuple[dict, bytes]:
    res = requests.get(f"{server.endpoint}/v1/blobs/{str_blob_id}", headers=h, timeout=60)
    assert res.status_code == 200, res.text
    return json.loads(res.content), res.content


def _entry(info, str_path: str) -> dict:
    for js_entry in info.opt_manifest.get("entries", []):
        if js_entry.get("path") == str_path:
            return js_entry
    raise AssertionError(f"版本清单缺少 {str_path}：{[e.get('path') for e in info.opt_manifest.get('entries', [])]}")


def _wait_annotation_ready(server, h: dict, str_package: str, n_version: int) -> dict:
    d_end = time.time() + 60.0
    js_last = {}
    while time.time() < d_end:
        res = requests.get(
            f"{server.endpoint}/v1/packages/{str_package}/versions/{n_version}/annotation",
            headers=h, timeout=30)
        assert res.status_code == 200, res.text
        js_last = res.json()
        js_prep = js_last.get("preparation") or {}
        if js_prep.get("state") == "READY":
            return js_last
        if js_prep.get("state") == "FAILED":
            raise AssertionError(f"预览准备失败：{json.dumps(js_prep, ensure_ascii=False)}")
        time.sleep(1.0)
    raise AssertionError(f"预览准备未在 60s 内 READY：{json.dumps(js_last, ensure_ascii=False)[:800]}")


def _preview_frames(js_index: dict, n_episode: int = 0) -> list[int]:
    js_episode = next((js for js in js_index.get("episodes", [])
                       if js.get("episode_index") == n_episode), None)
    assert js_episode is not None, js_index
    v_frames = js_episode.get("frame_timestamps_us")
    assert isinstance(v_frames, list) and len(v_frames) >= 2, js_episode
    return [int(n_value) for n_value in v_frames]


def test_real_hdf5_review_curves_schema2_and_browser(
        server, path_real_hdf5: Path, tmp_path):
    import h5py
    import numpy as np

    # 只读真实 HDF5：帧数、fps、替代时间轴与误差上界都由文件本身给出。
    with h5py.File(path_real_hdf5, "r") as h5:
        n_frames = int(h5["observations/qpos"].shape[0])
        f_fps = float(h5.attrs.get("fps") or 30.0)
        arr_force_ms = np.asarray(h5["observations/force_sensor_time_ms"][:n_frames],
                                  dtype=np.float64)
        arr_age_ms = np.asarray(h5["observations/force_sensor_age_ms"][:n_frames],
                                dtype=np.float64)
        arr_expected_us = np.rint(
            (arr_force_ms + arr_age_ms - (arr_force_ms + arr_age_ms)[0]) * 1000.0
        ).astype(np.int64)
    n_expected_frames = len(arr_expected_us)
    assert n_expected_frames == n_frames >= 2
    f_error_bound_ms = float(np.max(np.abs(arr_age_ms))) if n_frames else 0.0
    str_input_sha = hashlib.sha256(path_real_hdf5.read_bytes()).hexdigest()

    h = login(server, "real-curves-admin", k_password)
    h["X-Project-ID"] = server.project
    js_cap = capability(server, h)
    if not js_cap.get("enabled"):
        _expect(requests.post(f"{server.endpoint}/v1/admin/features/quality-workflow",
                              headers=write_headers(h), json={}, timeout=30),
                200, "启用流转写操作")
    js_config = _real_config(f_fps)
    js_record = create_project_config(server, h, js_config)
    activate(server, h, js_record)
    str_label = patch_labels(server, h)

    path_workdir = tmp_path / "worker"
    path_workdir.mkdir()
    path_worker_pass = path_workdir / "worker.pass"
    proc, h_worker_log = _start_mm_worker(server, path_workdir)
    result = {"complete": False, "input": str(path_real_hdf5),
              "input_sha256": str_input_sha, "input_kind": "real-hdf5",
              "human_truth_accuracy": "not evaluated",
              "gaps_meaning": "threshold-derived from HDF5 fps, not human ground truth"}
    try:
        # 直接读子进程环境，证明 MM 模式来自真实进程而不是测试侧假装的报告。
        path_environ = Path(f"/proc/{proc.pid}/environ")
        assert path_environ.is_file(), "无法核验 Worker 进程环境（/proc 不可用）"
        assert b"SP_QC_MM_MODE=1" in path_environ.read_bytes(), \
            "Worker 进程环境缺少 SP_QC_MM_MODE=1"
        # 1) 上传并发布 HDF5 归档（与真实内转链路口径一致）。
        with StorageClient(server.endpoint, h["Authorization"].split(" ", 1)[1],
                           str_project=server.project) as client:
            blob = client.upload_file(path_real_hdf5)
            package = client.create_package()
            version = client.create_version(package.str_package_id, 0,
                                            opt_note="real episode hdf5")
            manifest = client.set_manifest(
                package.str_package_id, version.n_version,
                build_manifest([{"path": f"hdf5/{path_real_hdf5.name}", "role": "raw",
                                 "blob_id": blob.str_blob_id}]))
            client.publish_version(package.str_package_id, version.n_version,
                                   manifest.str_manifest_digest)
        str_archive, n_archive = package.str_package_id, version.n_version

        # 2) 真实 Worker 内转。claim 能力由进程内 SP_QC_MM_MODE=1 构造。
        res_conv = requests.post(
            f"{server.endpoint}/v1/conversions",
            headers=write_headers(h),
            timeout=30,
            json={"source_package_id": str_archive, "source_version": n_archive,
                  "converter": "hdf5-to-lerobot-v3", "parameters": {}})
        assert res_conv.status_code == 201, res_conv.text
        str_conv_task = res_conv.json()["task_id"]
        js_conv = _wait_task(server, h, str_conv_task, 1200.0)
        assert js_conv.get("state") == "SUCCEEDED", json.dumps(js_conv, ensure_ascii=False)
        assert js_conv.get("converter") == "hdf5-to-lerobot-v3", js_conv
        assert js_conv.get("worker_id") == k_worker_id, js_conv
        str_derived, n_derived = js_conv["result_package_id"], int(js_conv["result_version"])

        with StorageClient(server.endpoint, h["Authorization"].split(" ", 1)[1],
                           str_project=server.project) as client:
            info_derived = client.get_version(str_derived, n_derived)
        entry_report = _entry(info_derived, "conversion/report.json")
        js_conv_report, by_conv_report = _read_json_blob(h, server, entry_report["blob_id"])
        js_prov = js_conv_report.get("provenance") or {}
        js_time_prov = js_prov.get("time_axis") or {}
        assert js_conv_report.get("source", {}).get("hdf5_digest") == str_input_sha
        assert js_prov.get("hdf5_digest") == str_input_sha
        assert js_prov.get("recorder_profile") == "recorder-v0-force", js_prov
        assert js_prov.get("profile_source") == "structure", js_prov
        assert js_time_prov.get("time_axis") == "non_canonical", js_time_prov
        assert js_time_prov.get("substitute_source") == [
            "observations/force_sensor_time_ms",
            "observations/force_sensor_age_ms"], js_time_prov
        assert float(js_time_prov.get("error_bound_ms")) == f_error_bound_ms, js_time_prov
        assert any("非规范时间轴" in str(str_warning)
                   for str_warning in js_time_prov.get("warnings") or []), js_time_prov
        assert js_prov.get("camera_features") == k_conversion_camera_features, \
            js_prov.get("camera_features")
        assert float(js_prov.get("fps")) == f_fps, js_prov.get("fps")
        assert [int(n_value) for n_value in js_time_prov.get("frame_time_us") or []] \
            == [int(n_value) for n_value in arr_expected_us], js_time_prov
        # Regression discriminator: the conversion report's content digest is NOT the
        # package-version manifest digest. A contract fix must not alias these values.
        assert js_prov.get("lerobot_digest"), js_prov
        assert js_prov["lerobot_digest"] != info_derived.opt_manifest_digest, (
            "fixture must keep provenance.lerobot_digest distinct from the manifest digest",
            js_prov.get("lerobot_digest"), info_derived.opt_manifest_digest)

        # 3) 真实预览：任务由同一启用多模态的 Worker 完成。
        str_prep_task = prepare_annotation(server, h, str_derived, n_derived)
        js_preview = _wait_task(server, h, str_prep_task, 1200.0)
        assert js_preview.get("state") == "SUCCEEDED", json.dumps(js_preview, ensure_ascii=False)
        assert js_preview.get("converter") == "lerobot-v3-preview", js_preview
        assert js_preview.get("worker_id") == k_worker_id, js_preview
        str_preview_pkg = js_preview["result_package_id"]
        n_preview_ver = int(js_preview["result_version"])
        js_ready = _wait_annotation_ready(server, h, str_derived, n_derived)
        assert js_ready["preparation"]["preview_package_id"] == str_preview_pkg
        assert js_ready["preparation"]["preview_version"] == n_preview_ver

        with StorageClient(server.endpoint, h["Authorization"].split(" ", 1)[1],
                           str_project=server.project) as client:
            info_preview = client.get_version(str_preview_pkg, n_preview_ver)
        entry_index = _entry(info_preview, "previews/index.json")
        js_preview_index, by_preview_index = _read_json_blob(h, server, entry_index["blob_id"])
        assert js_preview_index.get("source", {}).get("package_id") == str_derived
        assert js_preview_index.get("source", {}).get("version") == n_derived
        assert set(js_preview_index.get("cameras") or []) == set(k_preview_cameras)
        v_preview_frames = _preview_frames(js_preview_index, 0)
        assert len(v_preview_frames) == n_expected_frames, (len(v_preview_frames), n_expected_frames)
        assert v_preview_frames[0] == 0
        assert all(abs(int(n_frame) - int(n_expected)) <= 1
                   for n_frame, n_expected in zip(v_preview_frames, arr_expected_us)), \
            "预览帧时间必须与真实源集逐帧一致（允许 1µs 取整）"
        js_preview_ep = js_preview_index["episodes"][0]
        assert int(js_preview_ep.get("frame_count")) == n_frames
        assert abs(int(js_preview_ep.get("duration_us")) - int(arr_expected_us[-1])) <= 1
        assert set(js_preview_ep.get("cameras") or {}) == set(k_preview_cameras)
        assert set(js_preview_ep.get("camera_durations_us") or {}) \
            == set(k_preview_cameras)
        for str_camera, str_rel in (js_preview_ep.get("cameras") or {}).items():
            js_entry_video = _entry(info_preview, str_rel)
            assert js_entry_video["role"] == "auxiliary", js_entry_video
            assert int(js_entry_video.get("size") or 0) > 0, js_entry_video

        # 4) 提交标注 → 真实 multimodal schema=2 QC。
        js_submitted = submit_annotation(server, h, str_derived, str_label)
        js_flow = js_submitted.get("workflow") or {}
        assert js_flow.get("quality_mode") == "annotated_multimodal_v1", js_flow
        assert js_flow.get("state") == "QC_QUEUED", js_flow
        str_qc_task = js_flow["task_id"]
        js_task = _expect(conversion_task(server, h, str_qc_task), 200, "读取 QC 任务")
        js_task_params = js_task.get("parameters") or {}
        assert (js_task.get("quality_mode") or js_task_params.get("quality_mode")) \
            == "annotated_multimodal_v1", js_task
        assert (js_task.get("quality_config_id") or js_task_params.get("quality_config_id")) \
            == js_record["config_id"], js_task
        assert (js_task.get("quality_report_schema_version")
                or js_task_params.get("quality_report_schema_version")) == "2", js_task
        js_qc = _wait_task(server, h, str_qc_task, 1200.0)
        assert js_qc.get("state") == "SUCCEEDED", json.dumps(js_qc, ensure_ascii=False)
        assert js_qc.get("converter") == "lerobot-event-qc", js_qc
        assert js_qc.get("worker_id") == k_worker_id, js_qc
        js_flow = flow(server, h, str_derived)
        assert js_flow.get("state") == "AWAITING_REVIEW", js_flow
        assert js_flow.get("quality_mode") == "annotated_multimodal_v1", js_flow
        assert js_flow.get("quality_report_schema_version") == "2", js_flow
        assert js_flow.get("machine_decision") in ("PASS", "REVIEW"), js_flow

        # 5) 报告 + 同版本 manifest + 实际字节。
        js_qc_ref = js_flow["qc_ref"]
        str_qc_pkg, n_qc_ver = js_qc_ref["package_id"], int(js_qc_ref["version"])
        assert (str_qc_pkg, n_qc_ver) == (js_qc["result_package_id"],
                                          int(js_qc["result_version"])), js_qc_ref
        with StorageClient(server.endpoint, h["Authorization"].split(" ", 1)[1],
                           str_project=server.project) as client:
            info_qc = client.get_version(str_qc_pkg, n_qc_ver)
        js_report, by_report = _read_json_blob(
            h, server, _entry(info_qc, "qc/episodes/000000.json")["blob_id"])
        assert hashlib.sha256(by_report).hexdigest() == js_qc_ref["report_sha256"]
        assert js_report.get("schema_version") == 2, js_report
        assert js_report.get("mode") == "annotated_multimodal_v1", js_report
        assert js_report.get("execution", {}).get("status") == "completed", js_report

        # Positive public-API contract: the episode report inputs must equal the
        # completed task's frozen values and the persisted flow, not a re-derived alias.
        js_frozen_task = js_qc.get("parameters") or {}
        str_frozen_derived_digest = str(js_frozen_task.get("derived_digest") or "")
        assert str_frozen_derived_digest, js_frozen_task
        assert js_frozen_task.get("derived_version") is not None, js_frozen_task
        js_rep_inputs = js_report.get("inputs") or {}
        assert int(js_rep_inputs["derived"]["version"]) \
            == int(js_frozen_task["derived_version"]), (js_rep_inputs, js_frozen_task)
        assert js_rep_inputs["derived"]["digest"] == str_frozen_derived_digest, \
            (js_rep_inputs, js_frozen_task)
        # The frozen derived input is the submitted annotation version, not the earlier
        # base conversion version (which remains n_derived = 0 in this fixture).
        assert int(js_frozen_task["derived_version"]) == int(js_flow["annotation_version"]), \
            (js_frozen_task, js_flow.get("annotation_version"))
        # The old (buggy) report reused conversion provenance.lerobot_digest as the
        # derived digest; keep the fixture's values distinct so this catches a relapse.
        assert js_prov["lerobot_digest"] != str_frozen_derived_digest, js_frozen_task

        assert js_rep_inputs["raw"]["digest"] == js_flow["raw_digest"], \
            (js_rep_inputs.get("raw"), js_flow.get("raw_digest"))
        for js_task_source in (js_qc, js_frozen_task):
            str_frozen_raw = str(js_task_source.get("raw_digest") or "")
            if str_frozen_raw:
                assert js_rep_inputs["raw"]["digest"] == str_frozen_raw, \
                    (js_rep_inputs.get("raw"), js_task_source)
        assert int(js_rep_inputs["annotation"]["version"]) \
            == int(js_flow["annotation_version"]), (js_rep_inputs, js_flow)
        assert js_rep_inputs["annotation"]["digest"] == js_flow["annotation_digest"], \
            (js_rep_inputs.get("annotation"), js_flow.get("annotation_digest"))
        str_frozen_annotation_digest = str(js_frozen_task.get("annotation_digest") or "")
        if str_frozen_annotation_digest:
            assert js_rep_inputs["annotation"]["digest"] == str_frozen_annotation_digest, \
                (js_rep_inputs.get("annotation"), js_frozen_task)

        # Published qc/index.json via the result version manifest + actual blob.
        js_index, by_index = _read_json_blob(
            h, server, _entry(info_qc, "qc/index.json")["blob_id"])
        assert js_index.get("schema_version") == 2, js_index
        assert js_index.get("mode") == "annotated_multimodal_v1", js_index
        js_index_source = js_index.get("source") or {}
        assert js_index_source.get("package_id") == str_derived, js_index_source
        assert int(js_index_source.get("version")) == int(js_flow["annotation_version"]), \
            js_index_source
        assert js_index_source.get("manifest_digest") == str_frozen_derived_digest, \
            (js_index_source, js_frozen_task)
        assert js_index_source.get("raw_digest") == js_flow["raw_digest"], \
            (js_index_source, js_flow.get("raw_digest"))
        assert js_index_source.get("lerobot_digest") == js_prov["lerobot_digest"], \
            (js_index_source, js_prov.get("lerobot_digest"))
        assert (js_index_source.get("hdf5_source") or {}).get("hdf5_digest") \
            == str_input_sha, js_index_source
        assert js_index.get("inputs") == js_rep_inputs, (js_index.get("inputs"), js_rep_inputs)
        js_index_identity = js_index.get("identity") or {}
        assert js_index_identity.get("package_id") == str_derived, js_index_identity
        assert js_index_identity.get("episode_indices") == [0], js_index_identity
        assert js_index["episodes"][0]["annotation_digest"] == js_flow["annotation_digest"], \
            js_index["episodes"][0]
        assert js_index["episodes"][0]["decision"] == js_report["decision"], \
            js_index["episodes"][0]

        js_ref = js_report["curves_ref"]
        assert js_ref["path"] == k_curves_path, js_ref
        js_entry_curves = _entry(info_qc, k_curves_path)
        assert js_entry_curves["role"] == "auxiliary", js_entry_curves
        assert js_entry_curves["sha256"] == js_ref["sha256"], js_entry_curves
        assert int(js_entry_curves["size"]) == int(js_ref["size"]), js_entry_curves
        js_curves, by_curves = _read_json_blob(h, server, js_entry_curves["blob_id"])
        assert len(by_curves) == int(js_ref["size"])
        assert hashlib.sha256(by_curves).hexdigest() == js_ref["sha256"]

        # 6) Worker 产出的时间轴 / 缺口 / 四组流与真实预览逐帧对齐。
        v_t_us = [int(n_value) for n_value in js_curves["t_us"]]
        assert v_t_us[0] == 0 and all(n_cur < n_next for n_cur, n_next
                                      in zip(v_t_us, v_t_us[1:])), v_t_us[:5]
        assert len(v_t_us) == n_frames, (len(v_t_us), n_frames)
        assert all(abs(int(n_curve) - int(n_preview)) <= 1
                   for n_curve, n_preview in zip(v_t_us, v_preview_frames)), \
            "曲线 t_us 必须与真实预览帧时间逐帧一致（允许 1µs 取整）"
        assert js_curves.get("schema_version") == 1
        assert int(js_curves.get("episode_index")) == 0
        js_timebase = js_curves.get("timebase") or {}
        assert js_timebase == {"unit": "us", "clock_domain": "recorder_wall_clock",
                               "timestamp_kind": "derived",
                               "reference_stream": k_expected_reference}, js_timebase

        v_coverage = js_report.get("coverage") or []
        for str_stream, str_rule in [
            *[(f"cameras/{str_role}", "MM-C01") for str_role in k_camera_features],
            ("arm/left", "MM-J01"), ("arm/right", "MM-J01"),
            ("gripper/left", "MM-G01"), ("gripper/right", "MM-G01"),
            ("time_axis", "MM-T01"), ("time_axis", "MM-T02")]:
            assert any(js_cov.get("stream") == str_stream and js_cov.get("rule") == str_rule
                       for js_cov in v_coverage), (str_stream, str_rule)
        v_t02 = [js_cov for js_cov in v_coverage
                 if js_cov.get("stream") == "time_axis" and js_cov.get("rule") == "MM-T02"]
        assert len(v_t02) == 1, v_t02
        assert v_t02[0].get("sample_count") == len(v_t_us), v_t02[0]
        assert v_t02[0].get("gaps_us") == js_curves.get("gaps_us"), v_t02[0]

        v_series = js_curves.get("series") or []
        map_series = {(js_series["stream"], js_series["kind"]): js_series
                      for js_series in v_series}
        assert len(v_series) == len(map_series) == 8, v_series
        assert set(map_series) == {(str_stream, str_kind)
                                   for str_stream, v_kinds in k_expected_series.items()
                                   for str_kind in v_kinds}, sorted(map_series)
        for str_stream, str_kind in map_series:
            js_series = map_series[(str_stream, str_kind)]
            v_expected_dims = (k_arm_joints[str_stream.split("/")[1]]
                               if str_stream.startswith("arm/")
                               else k_gripper_names[str_stream.split("/")[1]])
            assert js_series.get("dims") == v_expected_dims, (str_stream, str_kind,
                                                              js_series.get("dims"))
            v_rows = js_series.get("values") or []
            assert len(v_rows) == len(v_t_us), (str_stream, str_kind, len(v_rows))
            assert all(len(v_row) == len(v_expected_dims) for v_row in v_rows)
            assert any(value is not None for v_row in v_rows for value in v_row), \
                (str_stream, str_kind)
        for str_stream in k_expected_series:
            v_rec = [value for js_row in map_series[(str_stream, "recorded")]["values"]
                     for value in js_row]
            v_cmd = [value for js_row in map_series[(str_stream, "command")]["values"]
                     for value in js_row]
            assert v_rec != v_cmd, f"{str_stream} 的记录值与目标值不能互相回填"

        # 7) 真实 Chromium：审核台曲线面板 + 点击/方向键与时间轴共用播放头。
        fd, str_secret = tempfile.mkstemp(prefix=".real-curves-", suffix=".pass", dir=tmp_path)
        path_secret = Path(str_secret)
        try:
            os.write(fd, (k_password + "\n").encode("utf-8"))
            os.close(fd)
            fd = -1
            assert (path_secret.stat().st_mode & 0o777) == 0o600
            js_browser_input = {
                "endpoint": server.endpoint, "ui_port": sp_server.free_port(),
                "username": "real-curves-admin", "password_file": str(path_secret),
                "project_name": k_project_name,
                "package_id": str_derived, "annotation_version": js_flow["annotation_version"],
                "episode_index": 0,
                "qc_package_id": str_qc_pkg, "qc_version": n_qc_ver,
                "curves_blob_id": js_entry_curves["blob_id"],
                "curves_sha256": js_ref["sha256"], "curves_size": int(js_ref["size"]),
                "t_us_count": len(v_t_us),
                "series": [{"stream": js_series["stream"],
                            "kind": js_series["kind"],
                            "dims": js_series["dims"]}
                           for js_series in js_curves["series"]],
                "screenshot_path": str(tmp_path / "real-curves-review.png"),
                "report_path": str(tmp_path / "real-curves-browser.json"),
            }
            proc_browser = subprocess.run(
                ["node", "smoke_quality_review_real.mjs",
                 json.dumps(js_browser_input, ensure_ascii=False)],
                cwd=str(k_repo_root / "web"), capture_output=True, text=True, timeout=240)
            assert proc_browser.returncode == 0, _redact(
                f"browser exit={proc_browser.returncode}\nstdout:\n{proc_browser.stdout}\n"
                f"stderr:\n{proc_browser.stderr}")
            js_browser = json.loads(
                Path(js_browser_input["report_path"]).read_text(encoding="utf-8"))
        finally:
            if fd >= 0:
                os.close(fd)
            path_secret.unlink(missing_ok=True)
        assert not path_secret.exists()
        assert js_browser.get("complete") is True, _redact(json.dumps(js_browser,
                                                                      ensure_ascii=False))
        js_curves_ui = js_browser["curves"]
        assert js_curves_ui["request_seen"] is True, js_curves_ui
        assert js_curves_ui["manifest_seen"] is True, js_curves_ui
        assert (js_curves_ui["size"], js_curves_ui["sha256"]) \
            == (int(js_ref["size"]), js_ref["sha256"]), js_curves_ui
        assert js_curves_ui["t_us_count"] == len(v_t_us), js_curves_ui
        assert js_curves_ui["row_streams"] == sorted(k_expected_series), js_curves_ui
        assert len(js_curves_ui["svg_paths"]) == sum(
            len(js_series["dims"]) for js_series in js_curves["series"]), js_curves_ui
        assert js_curves_ui["alignment_notice"] is False, js_curves_ui
        js_click = js_curves_ui["click"]
        js_right = js_curves_ui["arrow_right"]
        js_left = js_curves_ui["arrow_left"]
        assert 0 < js_click["frame"] < len(v_t_us) - 1, js_click
        assert js_right["frame"] > js_click["frame"], (js_click, js_right)
        assert js_left["frame"] < js_right["frame"], (js_right, js_left)
        for js_pos in (js_click, js_right, js_left):
            assert js_pos["readout_matches_selected"] is True, js_pos

        result.update({
            "complete": True,
            "conversion_task": str_conv_task,
            "derived": {"package_id": str_derived, "version": n_derived},
            "preview": {"package_id": str_preview_pkg, "version": n_preview_ver,
                        "task_id": str_prep_task,
                        "cameras": list(k_preview_cameras),
                        "frames": len(v_preview_frames),
                        "preview_index_sha256": hashlib.sha256(by_preview_index).hexdigest()},
            "qc": {"package_id": str_qc_pkg, "version": n_qc_ver,
                   "task_id": str_qc_task, "decision": js_flow["machine_decision"],
                   "curves": {"path": k_curves_path, "sha256": js_ref["sha256"],
                              "size": int(js_ref["size"]), "t_us_count": len(v_t_us),
                              "gaps_us": js_curves.get("gaps_us"),
                              "series": sorted(f"{s}/{k}" for s, k in map_series)}},
            "conversion_provenance": {
                "recorder_profile": js_prov.get("recorder_profile"),
                "profile_source": js_prov.get("profile_source"),
                "time_axis": js_time_prov.get("time_axis"),
                "substitute_source": js_time_prov.get("substitute_source"),
                "error_bound_ms": js_time_prov.get("error_bound_ms"),
                "alignment_confirmed": js_config["time"]["alignment"]["confirmed"],
            },
            "browser": js_browser,
            "artifacts": {
                "conversion_report": {"sha256": hashlib.sha256(by_conv_report).hexdigest(),
                                      "bytes": len(by_conv_report)},
                "preview_index": {"sha256": hashlib.sha256(by_preview_index).hexdigest(),
                                  "bytes": len(by_preview_index)},
                "qc_index": {"sha256": hashlib.sha256(by_index).hexdigest(),
                             "bytes": len(by_index)},
                "qc_report": {"sha256": hashlib.sha256(by_report).hexdigest(),
                              "bytes": len(by_report)},
                "qc_curves": {"sha256": hashlib.sha256(by_curves).hexdigest(),
                              "bytes": len(by_curves)},
            },
        })
        # 下载关键产物到 pytest tmpdir，父会话可据 TMPDIR 持久化。
        with StorageClient(server.endpoint, h["Authorization"].split(" ", 1)[1],
                           str_project=server.project) as client:
            result["artifacts"]["conversion_report"]["path"] = _download_checked(
                client, entry_report, tmp_path / "conversion-report.json")["path"]
            result["artifacts"]["preview_index"]["path"] = _download_checked(
                client, entry_index, tmp_path / "preview-index.json")["path"]
            result["artifacts"]["qc_index"]["path"] = _download_checked(
                client, _entry(info_qc, "qc/index.json"), tmp_path / "qc-index.json")["path"]
            result["artifacts"]["qc_report"]["path"] = _download_checked(
                client, _entry(info_qc, "qc/episodes/000000.json"),
                tmp_path / "qc-report.json")["path"]
            result["artifacts"]["qc_curves"]["path"] = _download_checked(
                client, js_entry_curves, tmp_path / "qc-curves.json")["path"]
    finally:
        _stop_worker(proc, h_worker_log)
        path_worker_pass.unlink(missing_ok=True)
        (tmp_path / "real-curves-e2e.json").write_text(
            json.dumps(result, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")


def _redact(str_text: str) -> str:
    return str(str_text).replace(k_password, "***").replace(k_annotation_password, "***")
