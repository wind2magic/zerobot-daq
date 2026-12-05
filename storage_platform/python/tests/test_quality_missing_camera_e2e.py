"""T04：真实 schema=2 QC 报告（缺一路已配置相机）驱动服务端训练阻断。

范围与真实度
------------
本用例不复刻浏览器/Worker 子进程，而是直接调用 Worker 实际使用的受支持入口
``qc.pipeline.run_qc_package``（与 ``lerobot-event-qc`` 转换器同一函数），在确定性
本地数据集上执行真实的逐流检查：时间轴、左臂 J01、左夹爪 G01 与 head 相机均有真实
帧或真实 MJPG 视频；配置要求的 ``left_wrist`` 相机没有视频计划条目，由真实相机规则产出
``cameras/left_wrist MM-C01`` insufficient 与 ``stream_insufficient:cameras/left_wrist``
训练阻断（不是手工往报告里塞 blocker）。

服务端拓扑（项目配置、源包、预览包、标注提交）复用仓库稳定的公开 HTTP 夹具；QC
规则输入目录是本地确定性数据集，不是从服务端下载的媒体。因此本用例验证的是
「真实 QC 规则 → 真实 schema=2 报告 → 服务端核验/流转/训练准入」是否闭合，而不是
端到端下载/解码真实发布媒体。

随后整条服务端链路都走公开 HTTP：
- 提交空事件标注 → 领取 QC 任务 → 用公开完成接口提交上面生成的报告；
- 服务端 ``verifyWorkflowQc`` 重新核验 identity/inputs/configuration/coverage/decision
  与三方 converter 证据后落盘；
- 审核 ACCEPT（同一真实租约、空事件依据），再提交真实发布过的控制证据包；
- 断言 APPROVED 后仍因缺相机阻断而 ``training.eligible == false``，且相机阻断类别为
  ``camera_incomplete``。

不声称：真实录制、真实相机标定/画面质量、pilot 精度、Worker 子进程调度或 GPU 解码。
数据是确定性合成夹具。

阈值形状：本用例发布规范 ``thresholds.arms.<side>.joints.<joint>``；历史平铺
``thresholds.arms.<side>.<joint>`` 由服务端/Worker 兼容，Worker 单测覆盖其执行。
"""

from __future__ import annotations

import json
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
from qc.pipeline import run_qc_package
from qc_multimodal_flow import (
    complete_preview_task,
    create_project_config,
    activate,
    patch_labels,
    prepare_annotation,
    publish_preview_package,
    publish_source_package,
    project_config,
    submit_annotation,
)
from test_quality_workflow import k_password

k_converter = "t04-qc-1.0.0"
k_worker_id = "t04-qc-worker"
k_empty_basis = "已逐帧查看完整 episode，确认没有任何可标注事件"
k_missing_stream = "cameras/left_wrist"
k_blocker = f"stream_insufficient:{k_missing_stream}"

# 模块级 gate：缺二进制时按 sp_server 语义跳过或硬错误（SP_REQUIRE_SERVER_BIN=1）。
k_server_bin = sp_server.server_bin_or_skip()


def _login(server, str_user: str) -> dict:
    res = requests.post(f"{server.endpoint}/v1/auth/login",
                        json={"username": str_user, "password": k_password,
                              "client": "program"}, timeout=30)
    assert res.status_code == 200, res.text
    h = {"Authorization": "Bearer " + res.json()["session_token"],
         "X-Project-ID": server.project}
    res_select = requests.post(f"{server.endpoint}/v1/auth/project", headers=h,
                               json={"project_id": server.project}, timeout=30)
    assert res_select.status_code == 200, res_select.text
    return h


def _request(server, str_method: str, str_path: str, js_body=None, h=None,
             n_expected: int = 200):
    headers = dict(h or server.headers)
    if str_method not in ("GET", "HEAD"):
        headers["Idempotency-Key"] = uuid.uuid4().hex
    res = requests.request(str_method, server.endpoint + str_path, headers=headers,
                           json=js_body, timeout=90)
    assert res.status_code == n_expected, (str_method, str_path, res.status_code,
                                           res.text)
    return res


def _flow(server, str_package: str) -> dict:
    return _request(server, "GET",
                    f"/v1/quality/packages/{str_package}/episodes/0").json()


def _camera_config() -> dict:
    """在原项目配置上补成「两路必选相机 + 已确认 30Hz」。

    - ``head`` 由真实 MJPG 视频覆盖；``left_wrist`` 在输入计划中缺失，交给真实相机规则。
    - 规则/提取器版本用 Worker 模块实际执行的 ``qc_v2.0``/``fx_v1.3``，否则报告
      的 ``configuration`` 会落在任务能力集之外。
    - 确认频率与对齐容差，避免时间轴因「未配置」再产生额外阻断。
    - 左臂/左夹爪补齐命令列与已确认限位/阈值；关节阈值用规范
      ``thresholds.arms.<side>.joints.<joint>``，让 J01–J04 都能执行。
    """

    js_config = project_config()
    js_config["rules_version"] = "qc_v2.0"
    js_config["extractor_version"] = "fx_v1.3"
    js_config["layout"]["cameras"] = [
        {"role": "head", "feature": "observation.images.head_0_rgb",
         "required": True},
        {"role": "left_wrist", "feature": "observation.images.left_wrist_0_rgb",
         "required": True},
    ]
    js_config["time"]["streams"]["state"]["expected_rate_hz"] = 30.0
    js_config["time"]["alignment"]["confirmed"] = True
    js_config["time"]["alignment"]["source_ref"] = "state"
    js_config["time"]["alignment"]["max_error_us"] = 20000
    js_config["layout"]["arms"]["left"]["command"] = {
        "column": "action", "indices": [0, 1], "joint_names": ["l1", "l2"]}
    js_config["robot"]["arms"]["left"]["joints"] = [
        {"name": "l1", "type": "revolute", "input_unit": "rad",
         "limits": {"min": -3.2, "max": 3.2, "confirmed": True,
                    "source_ref": "t04-fixture"}},
        {"name": "l2", "type": "revolute", "input_unit": "rad",
         "limits": {"min": -3.2, "max": 3.2, "confirmed": True,
                    "source_ref": "t04-fixture"}},
    ]
    js_config["thresholds"]["arms"] = {"left": {"joints": {
        str_joint: {"confirmed": True, "source_ref": "t04-fixture",
                    "velocity_max": 100.0, "acceleration_max": 10000.0,
                    "follow_error_max": 1.0}
        for str_joint in ("l1", "l2")}}}
    js_config["thresholds"]["grippers"] = {"left": {
        "confirmed": True, "source_ref": "t04-fixture",
        "hysteresis": 0.2, "change_delta": 0.05, "follow_error": 1.0,
        "min_hold_ms": 20, "oscillation_count": 4}}
    return js_config


def _video_pts_complete(cv2, path_video: Path, n_frames: int,
                        f_fps: float = 30.0) -> bool:
    """确认解码出的末帧 PTS 接近理论时长，而不是在中途退化成 0。

    OpenCV 4.6（系统 Python 实测）对 mp4v / FFV1 / HFYU 在约第 20 帧后把
    ``CAP_PROP_POS_MSEC`` 读成 0；下游会据此判 ``video_ends_early``。写完后先
    自己解码验证，避免把编码器/后端差异带进 QC 规则断言。
    """

    cap = cv2.VideoCapture(str(path_video))
    if not cap.isOpened():
        return False
    v_pts = []
    try:
        for _ in range(n_frames + 5):
            b_ok, _arr_frame = cap.read()
            if not b_ok:
                break
            v_pts.append(float(cap.get(cv2.CAP_PROP_POS_MSEC)))
    finally:
        cap.release()
    if len(v_pts) < n_frames:
        return False
    # CAP_PROP_POS_MSEC 的单位是毫秒；阈值也按毫秒算，避免把 966ms 当成 966µs。
    f_expected_ms = (n_frames - 1) / f_fps * 1000
    return v_pts[-1] >= 0.9 * f_expected_ms


def _write_clear_head_video(path_root: Path, n_frames: int = 30) -> str:
    """写一段能在不同 OpenCV 构建下完整解码 PTS 的真实视频，返回相对路径。

    MJPG 在系统 cv2 4.6 与 LeRobot venv cv2 4.13 下都能逐帧读回 0..966ms；
    mp4v 和 FFV1/HFYU 在 4.6 下后半段 PTS 变 0（见 ``_video_pts_complete``）。
    编码器不可用或写出的文件验证不过时继续尝试下一组合，最终才跳过；FFV1/MKV
    只作为 MJPG 不可用时的后备，仍须通过同一 PTS 验证。
    """

    cv2 = pytest.importorskip("cv2")
    numpy = pytest.importorskip("numpy")
    rng = numpy.random.RandomState(4)
    v_frames = [rng.randint(0, 255, (48, 64, 3), dtype=numpy.uint8)
                for _ in range(n_frames)]
    for str_codec, str_suffix in (("MJPG", ".avi"), ("MJPG", ".mp4"),
                                  ("FFV1", ".mkv")):
        path_video = path_root / f"head{str_suffix}"
        writer = cv2.VideoWriter(str(path_video),
                                 cv2.VideoWriter_fourcc(*str_codec),
                                 30.0, (64, 48))
        if not writer.isOpened():
            writer.release()
            continue
        try:
            for arr_frame in v_frames:
                writer.write(arr_frame)
        finally:
            writer.release()
        if _video_pts_complete(cv2, path_video, n_frames):
            return path_video.name
        path_video.unlink(missing_ok=True)
    pytest.skip("没有写出并通过完整 PTS 验证的真实视频编码器（MJPG/FFV1 均不可用）")


def _write_dataset(path_root: Path) -> dict:
    """写最小真实 LeRobot v3 数据：30 帧 state/action + 一路可解码 MJPG 视频。

    Returns:
        `{"video": 相对路径, "report": 真实 ``lerobot-event-qc`` 转换报告}`；
        报告含相机特征登记表与 provenance。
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
    pandas.DataFrame(v_rows).to_parquet(path_root / "data/chunk-000/file-000.parquet")

    str_video = _write_clear_head_video(path_root)

    path_annotation = path_root / "annotations/lerobot_events/v2/episode-000000.jsonl"
    path_annotation.parent.mkdir(parents=True)
    path_annotation.write_text(json.dumps({
        "schema_version": 2, "record": "episode", "episode_index": 0,
        "outcome": "success", "instruction": {"text": "plug"}},
        ensure_ascii=False) + "\n", encoding="utf-8")

    return {"video": str_video, "report": {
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


def _entries(str_annotation_digest: str) -> list:
    """构造与本地目录一致的输入清单条目；标注摘要取服务端提交值。"""

    return [
        {"path": "meta/info.json", "role": "raw", "blob_id": "blob-info"},
        {"path": "data/chunk-000/file-000.parquet", "role": "raw",
         "blob_id": "blob-data"},
        {"path": "conversion/report.json", "role": "auxiliary",
         "blob_id": "blob-report"},
        {"path": "annotations/lerobot_events/v2/episode-000000.jsonl",
         "role": "annotation", "blob_id": "blob-annotation",
         "sha256": str_annotation_digest},
    ]


def _pipeline_params(task: dict, flow: dict, js_source: dict,
                     str_video: str) -> dict:
    """把真实任务记录与流转冻结值拼成 Worker 包级入口的参数。"""

    js_params = dict(task)
    js_params.update(task.get("parameters") or {})
    js_params.update({
        "episodes": [0],
        "raw_digest": flow["raw_digest"],
        "annotation_version": flow["annotation_version"],
        "annotation_digest": flow["annotation_digest"],
        "manifest_digest": js_source["manifest_digest"],
        "worker_version": "t04-worker-1.0.0",
        "input_plan": {
            "episode_index": 0,
            "items": [{
                "path": str_video, "kind": "video",
                "feature": "observation.images.head_0_rgb",
                "range_us": [0, 1_000_000],
            }],
            "insufficient": [],
        },
    })
    return js_params


def _publish_and_complete(server, h: dict, task: dict,
                          js_result: dict, str_source: str,
                          js_source: dict) -> tuple[str, int]:
    """按转换器实际产物形状发布结果包，并经公开完成接口回报。"""

    from sp_client.client import StorageClient
    from sp_client.manifest import build_manifest

    path_tmp = Path(server.root) / f"t04-result-{uuid.uuid4().hex}"
    path_tmp.mkdir(parents=True, exist_ok=True)
    map_files = {
        "qc/index.json": (json.dumps(js_result["index"], ensure_ascii=False,
                                     indent=1) + "\n").encode("utf-8"),
        "qc/episodes/000000.json": (json.dumps(js_result["reports"][0],
                                              ensure_ascii=False,
                                              indent=1) + "\n").encode("utf-8"),
    }
    # 转换器把附件文本原样写入，报告里的 ref 摘要/大小与这些字节一一对应。
    for js_attachment in js_result.get("attachments") or ():
        map_files[js_attachment["path"]] = js_attachment["text"].encode("utf-8")

    with StorageClient(server.endpoint,
                       h["Authorization"].split(" ", 1)[1],
                       str_project=server.project) as client:
        info = client.get_version(str_source, js_source["version"])
        raw_entry = next(js_entry for js_entry in info.opt_manifest["entries"]
                         if js_entry.get("role") == "raw")
        v_entries = [{"path": raw_entry["path"], "role": "raw",
                      "blob_id": raw_entry["blob_id"]}]
        for str_path, by_value in map_files.items():
            path_file = path_tmp / Path(str_path).name
            path_file.write_bytes(by_value)
            blob = client.upload_file(path_file)
            v_entries.append({"path": str_path, "role": "auxiliary",
                              "blob_id": blob.str_blob_id})
        pkg = client.create_package()
        ver = client.create_version(
            pkg.str_package_id, 0, opt_note="t04 real qc report",
            opt_source={"package_id": str_source,
                        "version": js_source["version"]})
        js_manifest = build_manifest(
            v_entries,
            opt_tags={"converted_by": f"lerobot-event-qc@{k_converter}",
                      "source_task": task["task_id"]})
        res_manifest = client.set_manifest(pkg.str_package_id, ver.n_version,
                                           js_manifest)
        client.publish_version(pkg.str_package_id, ver.n_version,
                               res_manifest.str_manifest_digest)
        js_version = client.get_version(pkg.str_package_id, ver.n_version)
        map_entries = {js_entry["path"]: js_entry
                       for js_entry in js_version.opt_manifest["entries"]}

    res = _request(server, "POST",
                   f"/v1/conversions/{task['task_id']}/complete",
                   {"worker_id": k_worker_id,
                    "result_package_id": pkg.str_package_id,
                    "result_version": ver.n_version,
                    "converter_version": k_converter})
    assert res.status_code == 200, res.text
    return pkg.str_package_id, ver.n_version, map_entries


def _read_blob(server, h: dict, js_entry: dict) -> bytes:
    res = requests.get(f"{server.endpoint}/v1/blobs/{js_entry['blob_id']}",
                       headers=h, timeout=30)
    assert res.status_code == 200, res.text
    return res.content


def _control_evidence(server, h: dict, path_tmp: Path) -> tuple[str, int]:
    """发布一份真实的全程纯遥操作控制证据包（fixture 声明，不 mock 服务端校验）。"""

    from sp_client.client import StorageClient
    from sp_client.manifest import build_manifest

    path_control = path_tmp / "control.json"
    path_control.write_text('{"mode":"teleop_only","coverage":"whole_episode"}\n',
                            encoding="utf-8")
    with StorageClient(server.endpoint,
                       h["Authorization"].split(" ", 1)[1],
                       str_project=server.project) as client:
        blob = client.upload_file(path_control)
        pkg = client.create_package()
        ver = client.create_version(pkg.str_package_id, 0)
        manifest = client.set_manifest(pkg.str_package_id, ver.n_version,
            build_manifest([{"path": "control.json", "role": "raw",
                             "blob_id": blob.str_blob_id}]))
        client.publish_version(pkg.str_package_id, ver.n_version,
                               manifest.str_manifest_digest)
    return pkg.str_package_id, ver.n_version


def _action_bound(server, h: dict, str_package: str, str_action: str,
                  js_more: dict) -> dict:
    js_flow = _flow(server, str_package)
    js_body = {"expected_revision": js_flow["revision"],
               "round": js_flow["round"],
               "generation": js_flow["generation"],
               "qc_ref": js_flow.get("qc_ref", {}), **js_more}
    return _request(server, "POST",
                    f"/v1/quality/packages/{str_package}/episodes/0/actions/"
                    f"{str_action}", js_body, h=h).json()


def test_missing_camera_real_qc_report_blocks_training(tmp_path):
    path_root = tmp_path / "t04-root"
    path_work = tmp_path / "t04-work"
    path_work.mkdir()
    path_root.mkdir()
    str_project = sp_server.bootstrap_project("t04", path_root)
    sp_server.bootstrap_user("t04-admin", k_password, [(str_project, True)],
                             path_root, b_admin=True)
    proc, str_endpoint = sp_server.launch_distributed_server(
        path_root,
        map_extra_env={"STORAGE_FAILPOINT": "",
                       "LOG_PATH": str(path_work / "server.log")},
        path_bin=k_server_bin, str_log_tag="t04-qc")
    server = types.SimpleNamespace(root=path_root, endpoint=str_endpoint,
                                   project=str_project)
    server.headers = _login(server, "t04-admin")
    try:
        h = server.headers
        _request(server, "POST", "/v1/admin/features/quality-workflow", {}, h=h)
        js_config = _camera_config()
        js_record = create_project_config(server, h, js_config)
        # 兼容回归：同一份配置换成历史平铺关节阈值也必须被服务端接受；只创建不激活，
        # 正式流程仍用上面的规范形状。
        js_flat_config = json.loads(json.dumps(js_config))
        js_flat_config["thresholds"]["arms"]["left"] = \
            js_flat_config["thresholds"]["arms"]["left"]["joints"]
        js_flat_record = create_project_config(server, h, js_flat_config)
        assert js_flat_record["config_digest"] != js_record["config_digest"]
        activate(server, h, js_record)
        str_label = patch_labels(server, h)

        str_source, n_version, _str_manifest = publish_source_package(server, h)
        str_preview, n_preview = publish_preview_package(server, h, str_source,
                                                         n_version)
        str_prep = prepare_annotation(server, h, str_source, n_version)
        complete_preview_task(server, h, str_prep, str_preview, n_preview)
        js_submitted = submit_annotation(server, h, str_source, str_label,
                                         v_events=[])
        js_flow = js_submitted.get("workflow") or {}
        assert (js_flow.get("state"), js_flow.get("quality_mode")) \
            == ("QC_QUEUED", "annotated_multimodal_v1"), js_flow
        str_task = js_flow["task_id"]

        js_caps = {
            "converters": [{"name": "lerobot-event-qc", "version": k_converter}],
            "modes": ["annotated_multimodal_v1"],
            "report_schema_versions": ["2"],
            "qc_rule_versions": [js_config["rules_version"]],
            "extractor_versions": [js_config["extractor_version"]],
            "config_contract_versions": [js_config["config_contract_version"]],
        }
        res_claim = _request(server, "POST", "/v1/conversions/claim",
                             {"worker_id": k_worker_id,
                              "capabilities": js_caps}, h=h)
        task = res_claim.json()
        assert task["task_id"] == str_task, task

        # ---- 真实 Worker 入口：在确定性本地数据集上执行 schema=2 检查 ----
        path_dataset = tmp_path / "dataset"
        js_fixture = _write_dataset(path_dataset)
        js_source = {"version": task["source_version"],
                     "manifest_digest": js_flow.get("input_manifest_digest") or ""}
        if not js_source["manifest_digest"]:
            from sp_client.client import StorageClient
            with StorageClient(server.endpoint,
                               h["Authorization"].split(" ", 1)[1],
                               str_project=server.project) as client:
                info = client.get_version(str_source, task["source_version"])
                js_source["manifest_digest"] = info.opt_manifest_digest
        js_params = _pipeline_params(task, js_flow, js_source, js_fixture["video"])
        js_result = run_qc_package(
            path_dataset, "", _entries(js_flow["annotation_digest"]),
            js_params, js_fixture["report"],
            str_quality_mode="annotated_multimodal_v1",
            str_converter_version=k_converter)

        js_report = js_result["reports"][0]
        assert js_result["index"]["schema_version"] == 2, js_result["index"]
        assert js_result["index"]["episodes"][0]["decision"] == "REVIEW", \
            js_result["index"]["episodes"][0]
        assert js_report["schema_version"] == 2, js_report
        assert js_report["decision"] == "REVIEW", js_report
        assert js_report["identity"]["task_id"] == str_task, js_report["identity"]
        assert js_report["configuration"]["config_digest"] \
            == js_record["config_digest"], js_report["configuration"]
        assert js_report["execution"]["converter_version"] == k_converter, \
            js_report["execution"]
        map_coverage = {(js_item["stream"], js_item["rule"]): js_item
                        for js_item in js_report["coverage"]}
        js_head = map_coverage[("cameras/head", "MM-C01")]
        js_missing = map_coverage[(k_missing_stream, "MM-C01")]
        assert (js_head["execution"], js_head["result"],
                js_head["sample_count"]) == ("completed", "clear", 30), js_head
        assert (js_missing["execution"], js_missing["result"],
                js_missing["reason"]) == ("insufficient", "unknown",
                                          "video_plan_missing"), js_missing
        assert js_report["training_blockers"] == [k_blocker], \
            js_report["training_blockers"]
        assert (map_coverage[("time_axis", "MM-T01")]["execution"],
                map_coverage[("time_axis", "MM-T01")]["result"]) == \
            ("completed", "clear"), map_coverage[("time_axis", "MM-T01")]
        assert (map_coverage[("time_axis", "MM-T02")]["execution"],
                map_coverage[("time_axis", "MM-T02")]["result"]) == \
            ("completed", "clear"), map_coverage[("time_axis", "MM-T02")]
        for str_rule in ("MM-J01", "MM-J02", "MM-J03", "MM-J04"):
            js_item = map_coverage[("arm/left", str_rule)]
            assert (js_item["execution"], js_item["result"],
                    js_item["sample_count"]) == ("completed", "clear", 30), \
                (str_rule, js_item)
        assert js_report["decision_reasons"], js_report

        str_qc_pkg, n_qc_ver, map_entries = _publish_and_complete(
            server, h, task, js_result, str_source, js_source)

        # 服务端核验后落盘：流转进入 AWAITING_REVIEW，报告原因/阻断持久化。
        js_flow = _flow(server, str_source)
        assert js_flow["state"] == "AWAITING_REVIEW", js_flow
        assert js_flow["machine_decision"] == "REVIEW", js_flow
        assert js_flow["training_blockers"] == [k_blocker], js_flow
        assert (js_flow["qc_ref"]["package_id"], js_flow["qc_ref"]["version"]) \
            == (str_qc_pkg, n_qc_ver), js_flow["qc_ref"]
        js_flow_cov = {(js_item["stream"], js_item["rule"]): js_item
                       for js_item in js_flow["coverage"]}
        assert js_flow_cov[(k_missing_stream, "MM-C01")]["reason"] \
            == "video_plan_missing"
        js_persisted = json.loads(_read_blob(
            server, h, map_entries["qc/episodes/000000.json"]))
        assert js_persisted["decision"] == "REVIEW", js_persisted
        assert js_persisted["training_blockers"] == [k_blocker], js_persisted
        assert any("覆盖不足" in str_reason and k_missing_stream in str_reason
                   for str_reason in js_persisted["decision_reasons"]), \
            js_persisted["decision_reasons"]

        # ---- 审核 ACCEPT：同一真实租约、空事件依据，理由持久化 ----
        res_lease = _request(server, "POST",
                             f"/v1/packages/{str_source}/annotation/episodes/0/claim",
                             {"purpose": "review"}, h=h, n_expected=201)
        js_lease = res_lease.json()
        str_review_reason = "T04 空事件审核：缺 left_wrist 已由训练阻断承接"
        js_approved = _action_bound(
            server, h, str_source, "review",
            {"lease_token": js_lease["lease_token"], "decision": "ACCEPT",
             "reason": str_review_reason, "empty_event_basis": k_empty_basis,
             "event_confirmations": []})
        assert js_approved["state"] == "APPROVED", js_approved
        assert js_approved["review"]["decision"] == "ACCEPT", js_approved
        assert js_approved["review"]["reason"] == str_review_reason, js_approved
        assert js_approved["review"]["empty_event_basis"] == k_empty_basis

        # 审核通过但缺相机阻断仍在：训练尚不可用。
        js_training = _flow(server, str_source)["training"]
        assert js_training["eligible"] is False, js_training
        assert [js_blocker["code"] for js_blocker in js_training["blockers"]] \
            == [k_blocker], js_training

        # ---- 有效控制证据：仍 APPROVED，但因真实 QC 阻断保持不eligible ----
        str_control, n_control = _control_evidence(server, h, tmp_path)
        js_confirmed = _action_bound(server, h, str_source, "evidence-confirm", {
            "evidence": {
                "outcome": "success", "control_mode": "teleop_only",
                "english_verified": True,
                "control_evidence": [{"package_id": str_control,
                                      "version": n_control,
                                      "path": "control.json",
                                      "coverage": "whole_episode"}],
                "instruction": "抓住杯子", "instruction_english": "Grasp the cup",
                "instruction_source": "t04-real-qc-fixture",
                "collection_batch_id": "t04-batch", "robot_id": "t04-robot",
                "task_id": "t04-task", "scene_id": "t04-scene"}})
        assert js_confirmed["state"] == "APPROVED", js_confirmed
        js_final = _flow(server, str_source)
        js_training = js_final["training"]
        assert js_training["eligible"] is False, js_training
        assert [js_blocker["code"] for js_blocker in js_training["blockers"]] \
            == [k_blocker], js_training
        assert js_training["blockers"][0]["category"] == "camera_incomplete", \
            js_training["blockers"][0]
        assert [str_reason for str_reason in js_training["reasons"]
                if not str_reason.startswith("训练阻断：")] == [], js_training
    finally:
        sp_server.terminate(proc)
