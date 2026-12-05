"""T04 剩余相机故障：零视频、坏文件/解码失败、短文件的真实服务端链路。

范围与真实度
------------
本用例只补 T04 矩阵里除「缺一路已配置相机」之外的三个确定性故障夹具，全部走
真实服务端任务、真实 schema=2 报告核验与真实训练准入：

- 零视频：任务输入计划里没有任何视频条目。Worker 的相机规则对配置要求且未规划
  的每一路相机产出 ``cameras/<role> MM-C01 insufficient/unknown
  video_plan_missing`` 与 ``stream_insufficient:cameras/<role>``；服务端核验落盘后
  训练准入把每一路都归为 ``camera_incomplete``。
- 坏文件/解码失败：计划条目指向一个存在但 OpenCV 打不开的文件。真实 Worker 入口
  ``qc.pipeline.run_qc_package`` 抛 ``QcError(video_open_failed)``，不产出报告、
  不伪造 clear 覆盖；随后通过公开 Worker 失败接口回报，服务端流转必须是
  ``QC_FAILED``，没有 ``qc_ref``/``machine_decision``/``coverage``。
- 短文件：视频可打开、能解码，但最后一帧早于目标段止点超过 100ms。真实相机规则
  产出 ``MM-C01 finding``，原因同时含 ``video_ends_early`` 与 ``derived_artifact``；
  服务端核验并持久化该 finding，审核时它不能被当作「可接受限制」放行。

工程边界
--------
- 故障输入是确定性合成夹具，不证明真实相机画质、遮挡、pilot 精度或采集质量。
- 每个用例自启一个仅监听 127.0.0.1、动态端口的服务端进程，数据根在其独占的
  pytest 临时目录内，结束时干净终止。
- 不修改 verifier / 报告模型 / 训练准入，也不往报告里手工塞训练阻断。相机
  ``derived_artifact`` 在当前报告契约里只有 ``must_handle`` 问题、没有
  ``stream_insufficient`` 阻断码；因此短文件用例断言的是「该派生产物必须修复，
  审核不能用限制放行、退回修改后训练仍不合格」，而不是编造一个报告里不存在的
  阻断码。若后续产品把短文件升级为独立训练阻断，这里应同步断言新码。
- 复用 ``test_quality_missing_camera_e2e`` 的公开 HTTP 夹具与本地数据构造助手，
  只调用其函数，不写入或复用其模块级可变状态，也不改变它覆盖的「缺一路相机」路径。

阈值形状：配置沿用 ``_camera_config`` 的规范 ``thresholds.arms.<side>.joints.<joint>``
与已确认 30Hz，与服务端/Worker 当前契约一致。
"""

from __future__ import annotations

import hashlib
import json
import os
import shutil
import sys
import types
import uuid
from pathlib import Path

import pytest
import requests

k_repo_root = Path(__file__).resolve().parents[2]
for str_path in (str(k_repo_root / "python"), str(k_repo_root / "worker"),
                 str(k_repo_root / "python" / "tests")):
    if str_path not in sys.path:
        sys.path.insert(0, str_path)

import sp_server
from qc.pipeline import QcError, run_qc_package
from qc_multimodal_flow import (
    activate,
    complete_preview_task,
    create_project_config,
    patch_labels,
    prepare_annotation,
    publish_preview_package,
    publish_source_package,
    submit_annotation,
)
from test_quality_missing_camera_e2e import (
    _action_bound,
    _camera_config,
    _control_evidence,
    _entries,
    _flow,
    _login,
    _pipeline_params,
    _publish_and_complete,
    _read_blob,
    _request,
    _video_pts_complete,
    k_converter,
    k_empty_basis,
    k_worker_id,
    k_password as k_base_password,
)

k_project_name = "t04-camera-fault"
k_admin = "t04-fault-admin"
k_modes = ["annotated_multimodal_v1"]

# 模块级 gate：缺二进制时按 sp_server 语义跳过或硬错误（SP_REQUIRE_SERVER_BIN=1）。
k_server_bin = sp_server.server_bin_or_skip()


@pytest.fixture
def qc_server(tmp_path):
    """启动本用例独占的 loopback 服务端，结束后终止并归档 stderr 日志。"""

    path_root = tmp_path / "qc-root"
    path_work = tmp_path / "qc-work"
    path_root.mkdir()
    path_work.mkdir()
    str_log_env = os.environ.get("SP_QC_TEST_LOG_DIR", "").strip()
    path_log = Path(str_log_env) if str_log_env else tmp_path / "logs"
    path_log.mkdir(parents=True, exist_ok=True)
    str_tag = f"qc-t04-{uuid.uuid4().hex[:10]}"

    str_project = sp_server.bootstrap_project(k_project_name, path_root)
    sp_server.bootstrap_user(k_admin, k_base_password, [(str_project, True)],
                             path_root, b_admin=True)
    proc, str_endpoint = sp_server.launch_distributed_server(
        path_root,
        map_extra_env={"STORAGE_FAILPOINT": "",
                       "LOG_PATH": str(path_log / f"server-{str_tag}.log")},
        path_bin=k_server_bin,
        str_log_tag=str_tag)
    # 只允许测试自有的 loopback 动态端口，不能误连外部服务。
    assert str_endpoint.startswith("http://127.0.0.1:"), str_endpoint
    server = types.SimpleNamespace(root=path_root, work=path_work,
                                   endpoint=str_endpoint, project=str_project,
                                   log_dir=path_log, log_tag=str_tag)
    server.headers = _login(server, k_admin)
    try:
        yield server
    finally:
        sp_server.terminate(proc)
        # sp_server 把子进程 stderr 固定写到 /tmp/<tag>-stderr.log；归档到本次日志目录。
        path_stderr = Path(f"/tmp/{str_tag}-stderr.log")
        if path_stderr.is_file():
            shutil.move(str(path_stderr),
                        str(path_log / f"server-{str_tag}-stderr.log"))


def _required_camera_features(js_config: dict) -> list[str]:
    """配置要求且必需的相机特征名，按 layout 顺序。"""

    return [str(js_cam["feature"]) for js_cam in js_config["layout"]["cameras"]
            if js_cam.get("required")]


def _capabilities(js_config: dict) -> dict:
    """与冻结配置一致的真实 Worker 能力声明。"""

    return {
        "converters": [{"name": "lerobot-event-qc", "version": k_converter}],
        "modes": list(k_modes),
        "report_schema_versions": ["2"],
        "qc_rule_versions": [js_config["rules_version"]],
        "extractor_versions": [js_config["extractor_version"]],
        "config_contract_versions": [js_config["config_contract_version"]],
    }


def _seed_qc_task(server) -> dict:
    """从零建立新版流转并领取真实 QC 任务。

    Returns:
        `{config, record, label_id, package_id, source_version, task, flow}`。
    """

    h = server.headers
    _request(server, "POST", "/v1/admin/features/quality-workflow", {}, h=h)
    js_config = _camera_config()
    js_record = create_project_config(server, h, js_config)
    activate(server, h, js_record)
    str_label = patch_labels(server, h)

    str_source, n_version, _str_manifest = publish_source_package(server, h)
    str_preview, n_preview = publish_preview_package(server, h, str_source, n_version)
    str_prep = prepare_annotation(server, h, str_source, n_version)
    complete_preview_task(server, h, str_prep, str_preview, n_preview)
    js_submitted = submit_annotation(server, h, str_source, str_label, v_events=[])
    js_flow = js_submitted.get("workflow") or {}
    assert (js_flow.get("state"), js_flow.get("quality_mode")) \
        == ("QC_QUEUED", "annotated_multimodal_v1"), js_flow
    str_task = js_flow["task_id"]

    res_claim = _request(server, "POST", "/v1/conversions/claim",
                         {"worker_id": k_worker_id,
                          "capabilities": _capabilities(js_config)}, h=h)
    js_task = res_claim.json()
    assert js_task["task_id"] == str_task, js_task
    return {"config": js_config, "record": js_record, "label_id": str_label,
            "package_id": str_source, "source_version": n_version,
            "task": js_task, "flow": js_flow}


def _source_binding(server, js_ctx: dict, h: dict) -> dict:
    """任务冻结的源版本与清单摘要；缺失时按公开客户端读回。"""

    js_flow = js_ctx["flow"]
    js_task = js_ctx["task"]
    js_source = {"version": js_task["source_version"],
                 "manifest_digest": js_flow.get("input_manifest_digest") or ""}
    if js_source["manifest_digest"]:
        return js_source
    from sp_client.client import StorageClient

    with StorageClient(server.endpoint, h["Authorization"].split(" ", 1)[1],
                       str_project=server.project) as client:
        info = client.get_version(js_ctx["package_id"], js_task["source_version"])
        js_source["manifest_digest"] = info.opt_manifest_digest
    return js_source


def _write_state_dataset(path_root: Path) -> dict:
    """写最小真实 LeRobot v3 数据（30 帧 state/action）与标注，不写视频。

    与 ``test_quality_missing_camera_e2e._write_dataset`` 保持同一数据形状，但把
    视频留给各故障用例显式构造，避免零视频/坏文件用例被视频编码器可用性连带跳过。
    """

    pandas = pytest.importorskip("pandas")

    (path_root / "meta/episodes/chunk-000").mkdir(parents=True)
    (path_root / "data/chunk-000").mkdir(parents=True)
    (path_root / "meta/info.json").write_text(
        json.dumps({"codebase_version": "v3.0", "fps": 30}), encoding="utf-8")
    pandas.DataFrame([{"episode_index": 0, "length": 30,
                       "dataset_from_index": 0, "dataset_to_index": 30,
                       "data/chunk_index": 0, "data/file_index": 0}]).to_parquet(
        path_root / "meta/episodes/chunk-000/file-000.parquet")

    v_rows = []
    for n_index in range(30):
        state = [0.0] * 16
        state[0] = 0.10 * n_index
        state[1] = 0.05 * (n_index % 5)
        state[2] = 0.5
        v_rows.append({"index": n_index, "frame_index": n_index,
                       "timestamp": n_index / 30.0,
                       "observation.state": state, "action": list(state)})
    pandas.DataFrame(v_rows).to_parquet(
        path_root / "data/chunk-000/file-000.parquet")

    path_annotation = path_root / "annotations/lerobot_events/v2/episode-000000.jsonl"
    path_annotation.parent.mkdir(parents=True)
    path_annotation.write_text(json.dumps({
        "schema_version": 2, "record": "episode", "episode_index": 0,
        "outcome": "success", "instruction": {"text": "plug"}},
        ensure_ascii=False) + "\n", encoding="utf-8")

    return {"report": {
        "converter": {"name": "hdf5_lerobot", "version": "fixture-converter"},
        "provenance": {
            "hdf5_digest": "h" * 64,
            "lerobot_digest": "l" * 64,
            "recorder_profile": "recorder-v0-force",
            "fps": 30.0,
            "gripper_feedback_source": "feedback",
            "camera_features": {
                "head": "observation.images.head_0_rgb",
                "left_wrist": "observation.images.left_wrist_0_rgb",
            },
            "features": {"observation.images.head_0_rgb": {"dtype": "video"},
                         "observation.images.left_wrist_0_rgb": {"dtype": "video"}},
        },
    }}


def _write_short_video(path_root: Path, n_frames: int = 10) -> str:
    """写一段可完整解码、但不足目标段时长的真实视频；返回文件名。

    MJPG 在系统 cv2 4.6 与 LeRobot venv cv2 4.13 下都能完整读回 PTS；FFV1/MKV
    只作为 MJPG 不可用时的后备，仍须通过同一 PTS 验证。编码器都不可用时跳过，
    并在原因里说明是测试环境不可用，不静默当成通过。
    """

    cv2 = pytest.importorskip("cv2")
    numpy = pytest.importorskip("numpy")
    rng = numpy.random.RandomState(11)
    v_frames = [rng.randint(0, 255, (48, 64, 3), dtype=numpy.uint8)
                for _ in range(n_frames)]
    for str_codec, str_suffix in (("MJPG", ".avi"), ("FFV1", ".mkv")):
        path_video = path_root / f"short{str_suffix}"
        writer = cv2.VideoWriter(str(path_video),
                                 cv2.VideoWriter_fourcc(*str_codec),
                                 30.0, (64, 48))
        if not writer.isOpened():
            writer.release()
            path_video.unlink(missing_ok=True)
            continue
        try:
            for arr_frame in v_frames:
                writer.write(arr_frame)
        finally:
            writer.release()
        if _video_pts_complete(cv2, path_video, n_frames):
            return path_video.name
        path_video.unlink(missing_ok=True)
    pytest.skip("短片段编码器不可用：MJPG/FFV1 均写不出可通过完整 PTS 验证的视频")


def _write_short_videos(path_root: Path, v_features: list[str],
                        n_frames: int = 10) -> dict[str, str]:
    """为每路必需相机写一段不同路径、内容相同且可完整解码的短片段。

    Returns:
        `{feature: 文件名}`；同一路径不能在一个真实输入计划里重复引用，所以每路
        相机各有一个文件。
    """

    str_first = _write_short_video(path_root, n_frames)
    map_out = {v_features[0]: str_first}
    path_first = path_root / str_first
    for n_index, str_feature in enumerate(v_features[1:], start=1):
        path_copy = path_root / f"short-cam{n_index}{path_first.suffix}"
        shutil.copyfile(path_first, path_copy)
        map_out[str_feature] = path_copy.name
    return map_out


def _write_broken_videos(path_root: Path, v_features: list[str]) -> dict[str, str]:
    """为每路必需相机写一个独立路径、存在但无法解码的坏文件。

    Returns:
        `{feature: 文件名}`。
    """

    map_out = {}
    for n_index, str_feature in enumerate(v_features):
        str_name = f"broken-cam{n_index}.avi"
        (path_root / str_name).write_bytes(b"not a video" * 100)
        map_out[str_feature] = str_name
    return map_out


def _video_plan(map_feature_video: dict[str, str],
                n_start_us: int = 0, n_end_us: int = 1_000_000) -> dict:
    """两阶段输入计划：每路相机一个独立视频条目。"""

    return {
        "episode_index": 0,
        "items": [{"path": str_video, "kind": "video", "feature": str_feature,
                   "range_us": [n_start_us, n_end_us]}
                  for str_feature, str_video in map_feature_video.items()],
        "insufficient": [],
    }


def _run_pipeline(js_ctx: dict, js_source: dict, path_dataset: Path,
                  js_plan: dict, js_fixture: dict) -> dict:
    """调用 Worker 实际使用的包级入口，参数来自真实任务冻结值。"""

    js_params = _pipeline_params(js_ctx["task"], js_ctx["flow"], js_source, "")
    js_params["input_plan"] = js_plan
    return run_qc_package(
        path_dataset, "", _entries(js_ctx["flow"]["annotation_digest"]),
        js_params, js_fixture["report"],
        str_quality_mode="annotated_multimodal_v1",
        str_converter_version=k_converter)


def test_zero_video_all_required_cameras_insufficient_and_training_blocked(
        qc_server, tmp_path):
    """零视频：必需相机逐路 insufficient，落盘后始终阻断训练。"""

    server = qc_server
    h = server.headers
    js_ctx = _seed_qc_task(server)
    js_config = js_ctx["config"]
    v_features = _required_camera_features(js_config)

    path_dataset = tmp_path / "dataset-zero"
    js_fixture = _write_state_dataset(path_dataset)
    js_source = _source_binding(server, js_ctx, h)
    js_result = _run_pipeline(
        js_ctx, js_source, path_dataset,
        {"episode_index": 0, "items": [], "insufficient": []}, js_fixture)

    js_report = js_result["reports"][0]
    assert js_result["index"]["schema_version"] == 2, js_result["index"]
    assert js_report["schema_version"] == 2, js_report
    assert js_report["decision"] == "REVIEW", js_report
    assert js_report["issues"] == [], js_report["issues"]
    map_cov = {(js_item["stream"], js_item["rule"]): js_item
               for js_item in js_report["coverage"]}
    v_roles = ("head", "left_wrist")
    assert v_features == ["observation.images.head_0_rgb",
                          "observation.images.left_wrist_0_rgb"], v_features
    for str_role in v_roles:
        js_cov = map_cov[(f"cameras/{str_role}", "MM-C01")]
        assert (js_cov["execution"], js_cov["result"], js_cov["reason"],
                js_cov["sample_count"]) == (
                    "insufficient", "unknown", "video_plan_missing", None), js_cov
    v_blockers = [f"stream_insufficient:cameras/{str_role}" for str_role in v_roles]
    assert js_report["training_blockers"] == v_blockers, \
        js_report["training_blockers"]

    str_qc_pkg, n_qc_ver, map_entries = _publish_and_complete(
        server, h, js_ctx["task"], js_result, js_ctx["package_id"], js_source)
    js_flow = _flow(server, js_ctx["package_id"])
    assert js_flow["state"] == "AWAITING_REVIEW", js_flow
    assert js_flow["machine_decision"] == "REVIEW", js_flow
    assert js_flow["training_blockers"] == v_blockers, js_flow
    assert (js_flow["qc_ref"]["package_id"], js_flow["qc_ref"]["version"]) \
        == (str_qc_pkg, n_qc_ver), js_flow["qc_ref"]
    map_flow_cov = {(js_item["stream"], js_item["rule"]): js_item
                    for js_item in js_flow["coverage"]}
    for str_role in v_roles:
        js_cov = map_flow_cov[(f"cameras/{str_role}", "MM-C01")]
        assert (js_cov["execution"], js_cov["result"], js_cov["reason"]) \
            == ("insufficient", "unknown", "video_plan_missing"), js_cov

    js_persisted = json.loads(_read_blob(
        server, h, map_entries["qc/episodes/000000.json"]))
    assert js_persisted["decision"] == "REVIEW", js_persisted
    assert js_persisted["training_blockers"] == v_blockers, js_persisted
    assert js_persisted["issues"] == [], js_persisted["issues"]

    # 空事件依据的真实审核 ACCEPT：缺相机不是需处理问题，审核本身可以通过。
    res_lease = _request(
        server, "POST",
        f"/v1/packages/{js_ctx['package_id']}/annotation/episodes/0/claim",
        {"purpose": "review"}, h=h, n_expected=201)
    js_lease = res_lease.json()
    js_approved = _action_bound(
        server, h, js_ctx["package_id"], "review",
        {"lease_token": js_lease["lease_token"], "decision": "ACCEPT",
         "reason": "T04 零视频审核：逐路相机不足已由训练阻断承接",
         "empty_event_basis": k_empty_basis, "event_confirmations": []})
    assert js_approved["state"] == "APPROVED", js_approved
    js_training = _flow(server, js_ctx["package_id"])["training"]
    assert js_training["eligible"] is False, js_training
    assert [js_blocker["code"] for js_blocker in js_training["blockers"]] \
        == v_blockers, js_training

    # 有效控制证据仍不能解除逐路相机阻断。
    str_control, n_control = _control_evidence(server, h, tmp_path)
    js_confirmed = _action_bound(server, h, js_ctx["package_id"], "evidence-confirm", {
        "evidence": {
            "outcome": "success", "control_mode": "teleop_only",
            "english_verified": True,
            "control_evidence": [{"package_id": str_control,
                                  "version": n_control,
                                  "path": "control.json",
                                  "coverage": "whole_episode"}],
            "instruction": "抓住杯子", "instruction_english": "Grasp the cup",
            "instruction_source": "t04-camera-fault-fixture",
            "collection_batch_id": "t04-batch", "robot_id": "t04-robot",
            "task_id": "t04-task", "scene_id": "t04-scene"}})
    assert js_confirmed["state"] == "APPROVED", js_confirmed
    js_final = _flow(server, js_ctx["package_id"])
    js_training = js_final["training"]
    assert js_training["eligible"] is False, js_training
    assert [js_blocker["code"] for js_blocker in js_training["blockers"]] \
        == v_blockers, js_training
    assert [js_blocker["category"] for js_blocker in js_training["blockers"]] \
        == ["camera_incomplete", "camera_incomplete"], js_training
    assert [str_reason for str_reason in js_training["reasons"]
            if not str_reason.startswith("训练阻断：")] == [], js_training


def test_unopenable_camera_file_leaves_task_qc_failed_without_report(
        qc_server, tmp_path):
    """坏文件/解码失败：Worker 任务失败，服务端不得落报告或 clear 覆盖。"""

    server = qc_server
    h = server.headers
    js_ctx = _seed_qc_task(server)
    v_features = _required_camera_features(js_ctx["config"])

    path_dataset = tmp_path / "dataset-broken"
    js_fixture = _write_state_dataset(path_dataset)
    map_video = _write_broken_videos(path_dataset, v_features)
    js_source = _source_binding(server, js_ctx, h)

    # 真实 Worker 入口：文件存在但 VideoCapture 打不开 → 任务级 QcError，不写报告。
    with pytest.raises(QcError, match="video_open_failed") as exc_info:
        _run_pipeline(js_ctx, js_source, path_dataset,
                      _video_plan(map_video), js_fixture)
    # 与真实 runner 同一错误格式（`类型: 正文`）经公开失败接口回报。
    str_error = f"{type(exc_info.value).__name__}: {exc_info.value}"
    res_fail = _request(server, "POST",
                        f"/v1/conversions/{js_ctx['task']['task_id']}/fail",
                        {"worker_id": k_worker_id, "error": str_error}, h=h)
    assert res_fail.status_code == 200, res_fail.text

    js_flow = _flow(server, js_ctx["package_id"])
    assert js_flow["state"] == "QC_FAILED", js_flow
    assert not js_flow.get("qc_ref"), js_flow
    assert "machine_decision" not in js_flow, js_flow
    assert "coverage" not in js_flow, js_flow
    assert "training_blockers" not in js_flow, js_flow
    assert str_error in str(js_flow.get("error") or ""), js_flow
    js_training = js_flow["training"]
    assert js_training["eligible"] is False, js_training
    assert js_training["blockers"] == [], js_training
    assert "尚未质检合格" in js_training["reasons"], js_training

    # 任务记录本身也是 FAILED，没有任何结果版本被核验。
    js_task = _request(server, "GET",
                       f"/v1/conversions/{js_ctx['task']['task_id']}", h=h).json()
    assert js_task["state"] == "FAILED", js_task
    assert "video_open_failed" in str(js_task.get("error") or ""), js_task
    assert not js_task.get("result_package_id"), js_task
    assert not js_task.get("result_version"), js_task


def test_short_clip_persists_derived_artifact_finding_and_blocks_clearance(
        qc_server, tmp_path):
    """短文件：真实 MM-C01 finding 落盘，且不能被审核当作可接受限制放行。"""

    server = qc_server
    h = server.headers
    js_ctx = _seed_qc_task(server)
    js_config = js_ctx["config"]
    v_features = _required_camera_features(js_config)

    path_dataset = tmp_path / "dataset-short"
    js_fixture = _write_state_dataset(path_dataset)
    map_video = _write_short_videos(path_dataset, v_features, n_frames=10)
    js_source = _source_binding(server, js_ctx, h)
    js_result = _run_pipeline(
        js_ctx, js_source, path_dataset, _video_plan(map_video), js_fixture)

    js_report = js_result["reports"][0]
    assert js_result["index"]["schema_version"] == 2, js_result["index"]
    assert js_report["decision"] == "REVIEW", js_report
    # 当前报告契约不为相机 finding 生成 stream_insufficient 阻断码；这里如实断言
    # 空列表，绝不手工塞一个假阻断。
    assert js_report["training_blockers"] == [], js_report["training_blockers"]

    map_cov = {(js_item["stream"], js_item["rule"]): js_item
               for js_item in js_report["coverage"]}
    v_camera_issues = [js_issue for js_issue in js_report["issues"]
                       if js_issue["rule"] == "MM-C01"]
    assert len(v_camera_issues) == 2, js_report["issues"]
    for str_role in ("head", "left_wrist"):
        js_cov = map_cov[(f"cameras/{str_role}", "MM-C01")]
        assert (js_cov["execution"], js_cov["result"]) \
            == ("completed", "finding"), js_cov
        assert "video_ends_early" in js_cov["reason"], js_cov
        assert "derived_artifact" in js_cov["reason"], js_cov
        assert js_cov["sample_count"] == 10, js_cov
        assert 250_000 <= int(js_cov["valid_end_us"]) <= 350_000, js_cov
    for js_issue in v_camera_issues:
        assert js_issue["category"] == "camera", js_issue
        assert js_issue["must_handle"] is True, js_issue
        assert js_issue["acceptable_limitation"] is False, js_issue
        assert "training_impact" not in js_issue, js_issue
        assert "video_ends_early" in js_issue["reason"], js_issue
        assert "derived_artifact" in js_issue["reason"], js_issue
        assert js_issue["window_us"][1] == 1_000_000, js_issue

    str_qc_pkg, n_qc_ver, map_entries = _publish_and_complete(
        server, h, js_ctx["task"], js_result, js_ctx["package_id"], js_source)
    js_flow = _flow(server, js_ctx["package_id"])
    assert js_flow["state"] == "AWAITING_REVIEW", js_flow
    assert js_flow["machine_decision"] == "REVIEW", js_flow
    assert js_flow["training_blockers"] == [], js_flow
    assert (js_flow["qc_ref"]["package_id"], js_flow["qc_ref"]["version"]) \
        == (str_qc_pkg, n_qc_ver), js_flow["qc_ref"]
    map_flow_cov = {(js_item["stream"], js_item["rule"]): js_item
                    for js_item in js_flow["coverage"]}
    for str_role in ("head", "left_wrist"):
        assert map_flow_cov[(f"cameras/{str_role}", "MM-C01")]["result"] \
            == "finding", map_flow_cov[(f"cameras/{str_role}", "MM-C01")]
    assert js_flow["issue_summary"]["by_rule"] == {"MM-C01": 2}, \
        js_flow["issue_summary"]
    v_must_ids = list(js_flow["must_handle_ids"])
    assert len(v_must_ids) == 2, js_flow["must_handle_ids"]
    assert js_flow["training"]["eligible"] is False, js_flow["training"]

    js_persisted = json.loads(_read_blob(
        server, h, map_entries["qc/episodes/000000.json"]))
    v_persisted = [js_issue for js_issue in js_persisted["issues"]
                   if js_issue["rule"] == "MM-C01"]
    assert len(v_persisted) == 2, js_persisted["issues"]
    assert all("video_ends_early" in js_issue["reason"]
               and "derived_artifact" in js_issue["reason"]
               for js_issue in v_persisted), v_persisted

    # 审核不能把派生产物损坏当作「可接受限制」直接放行：服务端先按报告标记拒绝。
    res_lease = _request(
        server, "POST",
        f"/v1/packages/{js_ctx['package_id']}/annotation/episodes/0/claim",
        {"purpose": "review"}, h=h, n_expected=201)
    js_lease = res_lease.json()
    js_report_entry = map_entries["qc/episodes/000000.json"]
    by_report = _read_blob(server, h, js_report_entry)
    js_bad_resolution = {
        "issue_id": v_must_ids[0], "status": "accepted_limitation",
        "reason": "尝试把短文件按数据限制放行",
        "window_us": [300_000, 1_000_000],
        "confirmed_facts": ["视频在 300ms 后无帧"],
        "unknown_facts": [],
        "training_impact": "blocks",
        "evidence": [{"path": "qc/episodes/000000.json",
                      "sha256": hashlib.sha256(by_report).hexdigest(),
                      "size": len(by_report)}],
    }
    v_bad_resolutions = [js_bad_resolution] + [
        {"issue_id": str_issue_id, "status": "verified",
         "reason": "已核对另一路派生产物损坏"}
        for str_issue_id in v_must_ids[1:]]
    res_bad = requests.post(
        f"{server.endpoint}/v1/quality/packages/{js_ctx['package_id']}"
        f"/episodes/0/actions/review",
        headers={**h, "Idempotency-Key": uuid.uuid4().hex},
        json={"expected_revision": js_flow["revision"],
              "round": js_flow["round"], "generation": js_flow["generation"],
              "qc_ref": js_flow["qc_ref"], "lease_token": js_lease["lease_token"],
              "decision": "ACCEPT", "reason": "尝试按限制批准",
              "empty_event_basis": k_empty_basis, "event_confirmations": [],
              "issue_resolutions": v_bad_resolutions},
        timeout=60)
    assert res_bad.status_code == 422, (res_bad.status_code, res_bad.text)
    assert "未被报告标记为可接受限制" in res_bad.text, res_bad.text

    # 允许的审核路径是退回修复（派生产物必须重新生成），不是用限制换取批准。
    js_returned = _action_bound(server, h, js_ctx["package_id"], "review", {
        "lease_token": js_lease["lease_token"], "decision": "RETURN_FOR_EDIT",
        "reason": "短片段是派生产物损坏，请重新生成视频后复检",
        "return_issues": [{"reason": "重新生成覆盖完整 episode 的视频",
                           "issue_id": v_must_ids[0], "t_us": 300_000}]})
    assert js_returned["state"] == "RETURNED", js_returned
    js_after = _flow(server, js_ctx["package_id"])
    assert js_after["state"] == "RETURNED", js_after
    assert js_after["training"]["eligible"] is False, js_after["training"]
    assert "尚未质检合格" in js_after["training"]["reasons"], js_after["training"]
    # 当前契约不为相机派生产物生成训练阻断码；不合格由未批准状态承载，不能因为
    # 审核动作而把 finding 抹掉或伪造一个报告里没有的阻断。
    assert js_after["training"]["blockers"] == [], js_after["training"]
    assert not [str_reason for str_reason in js_after["training"]["reasons"]
                if str_reason.startswith("训练阻断：")], js_after["training"]
    assert not js_after.get("limitations"), js_after
    assert js_after["qc_ref"] == js_flow["qc_ref"], js_after["qc_ref"]
    map_after_cov = {(js_item["stream"], js_item["rule"]): js_item
                     for js_item in js_after["coverage"]}
    assert map_after_cov[("cameras/head", "MM-C01")]["result"] == "finding", \
        map_after_cov[("cameras/head", "MM-C01")]
    js_persisted_after = json.loads(_read_blob(
        server, h, map_entries["qc/episodes/000000.json"]))
    assert any("derived_artifact" in js_issue["reason"]
               for js_issue in js_persisted_after["issues"]), js_persisted_after
