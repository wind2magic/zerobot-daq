"""新版质检（annotated_multimodal_v1）流转夹具：纯公开 HTTP，不依赖 Worker。

为什么单独成模块（而不是复用 test_quality_workflow.py 的夹具）：

- 那边的夹具只启用旧总开关（`POST /v1/admin/features/quality-workflow`），提交走
  `submit_annotation_episode_v2`（cv=7），流转没有 `quality_mode`。显式复检
  `recheck` 在 apply 里硬性要求 `quality_mode == annotated_multimodal_v1`
  （`src/engine/engine_workflow.cpp:2140-2145`），因此那套产物**不能**直接拿来做
  recheck，必须新建项目质量配置并激活（`docs/api.md`「项目质量配置与激活（cv=10）」）。
- 本模块只做「造出合法的新版流转」，不做断言、不碰故障注入，供：
  `test_failpoints_quality.py`（提交前崩溃）与后续浏览器/流程用例复用。

契约来源（逐条实读源码，不凭文档推断）：

- 配置结构：`src/engine/workflow.cpp:2453` `validateProjectConfigV1`
  （顶层字段白名单、cameras 1–3、arms 至少一侧、grippers 归一化、time.streams、
  thresholds 侧必须在 layout 与 robot 里都声明、evidence 0..5000000）。
- 配置身份：`src/engine/workflow.cpp:49-50` —— `config_digest = sha256(canonical_json)`，
  `config_id = digest[:32]`。规范化 JSON 的键序/分隔符由服务端决定，所以这里**创建后
  读回**返回的 `config_id/config_digest`，绝不自己算。
- 激活：`engine_workflow.cpp:2489-2535`（`expected_revision` CAS；启用必须带
  `config_id`+`config_digest`）。
- 提交冻结：`workflow.cpp:189-223`（apply 从激活记录重读配置并复核摘要）+
  `engine_annotation_api.cpp:1955-1975`（`submit_annotation_episode_v3`，task 顶层写
  `quality_mode/quality_config_id/quality_config_digest/quality_report_schema_version`）。
- QC 报告核验：`engine_workflow.cpp:364` `verifyWorkflowQc` → `workflow.cpp:1711`
  `validateMmReport`（identity 八字段、inputs 三组、configuration 五项+契约版本、
  execution.status、coverage 必须覆盖冻结配置要求的每一路、结论与事实一致性）。
- 逐路覆盖要求由冻结配置推出：`engine_workflow.cpp:105-127`
  （`cameras/<role>|MM-C01`、`arm/<side>|MM-J01`、`gripper/<side>|MM-G01`），
  另加恒需的 `time_axis/MM-T01`、`time_axis/MM-T02`。

失败信息全部带响应正文，避免"403/409 但不知道缺什么"。
"""

from __future__ import annotations

import hashlib
import json
import uuid
from pathlib import Path

import requests

# 账号密码（只用于 program 会话；不得用于任何生产环境）。
k_password = "qc-failpoint-pw-01"

# 报告 schema=2 的固定运行身份：三方（完成回报 / 结果包标签 / 报告 execution）必须一致，
# 见 `engine_workflow.cpp:390-425`。
k_converter_version = "test-qc-1.0.0"
k_worker_id = "qc-fp-worker"

# B3 曲线夹具的固定路径与时间轴。
#
# 原始源集帧时间故意从非零绝对时间（10 s）开始；sidecar 与预览索引只保存首帧相对
# 时间。转换是显式的：每个 t_us = 原始时间 - 原始首帧。这样浏览器既能验证
# 「非零原始起点」的换算，又能和真实预览元数据逐帧对齐（允许契约里的 1µs 取整差）。
k_curves_path = "qc/episodes/000000.curves.json"
k_curve_source_frame_times_us = (10_000_000, 10_033_333, 10_066_666,
                                 10_500_000, 10_533_333)
k_curve_t_us = tuple(n_time - k_curve_source_frame_times_us[0]
                     for n_time in k_curve_source_frame_times_us)
# 第 3/4 帧之间是已核验缺口：报告 MM-T02 coverage 与 sidecar 写同一对相邻源帧时间。
k_curve_gaps_us = [[k_curve_t_us[2], k_curve_t_us[3]]]


def curves_bytes(js_curves: dict) -> bytes:
    """sidecar 的精确发布字节；`curves_ref.sha256/size` 绑的就是这串字节。

    序列化格式与 Worker 的附件文本同口径（`ensure_ascii=False, indent=1` + 末尾
    换行，见 `worker/qc/evidence.py:evidence_text`）：夹具产物与真实转换器一致，
    不是为测试另造一种字节布局。
    """

    return (json.dumps(js_curves, ensure_ascii=False, indent=1) + "\n").encode("utf-8")


def curves_ref(js_curves: dict) -> dict:
    """构造 schema=2 报告里的 `curves_ref`（固定路径 + 实际字节摘要/长度）。"""

    by_curves = curves_bytes(js_curves)
    return {"path": k_curves_path,
            "sha256": hashlib.sha256(by_curves).hexdigest(),
            "size": len(by_curves),
            "schema_version": 1}


def build_curves_fixture(js_config: dict) -> dict:
    """已知 B3 sidecar 夹具（仅用于审核展示；不代表真实 Worker 检测结果）。

    - `t_us` 首项 0、严格递增，由上面的非零原始帧时间显式换算。
    - `timebase` 三项非空字段取自冻结配置，不硬编码推断。
    - 左右侧只写配置声明的左侧；记录与目标分成不同 `(stream, kind)`。
    - 夹爪记录值在缺口后缺一项（null），用于验证「缺值断线」。
    """

    str_reference = js_config["time"]["alignment"]["reference_stream"]
    js_stream = js_config["time"]["streams"][str_reference]
    v_t_us = list(k_curve_t_us)
    return {
        "schema_version": 1,
        "episode_index": 0,
        "timebase": {"unit": "us",
                     "clock_domain": js_stream["clock_domain"],
                     "timestamp_kind": js_stream["timestamp_kind"],
                     "reference_stream": str_reference},
        "t_us": v_t_us,
        "gaps_us": [list(v_pair) for v_pair in k_curve_gaps_us],
        "series": [
            # values 是时间主序（每行对应一个 t_us，列对应 dims），不是通道主序。
            {"stream": "arm/left", "kind": "recorded", "dims": ["l1", "l2"],
             "values": [[0.10, 1.00],
                        [0.20, 1.10],
                        [0.30, 1.20],
                        [0.40, 1.30],
                        [0.50, 1.40]]},
            {"stream": "arm/left", "kind": "command", "dims": ["l1", "l2"],
             "values": [[0.11, 1.01],
                        [0.21, 1.11],
                        [0.31, 1.21],
                        [0.41, 1.31],
                        [0.51, 1.41]]},
            {"stream": "gripper/left", "kind": "recorded", "dims": ["left_gripper"],
             "values": [[0.00], [0.20], [0.40], [None], [0.80]]},
            {"stream": "gripper/left", "kind": "command", "dims": ["left_gripper"],
             "values": [[0.00], [0.25], [0.50], [0.75], [1.00]]},
        ],
    }


def project_config(f_camera_required: bool = True) -> dict:
    """一份能通过 `validateProjectConfigV1` 的最小合法配置。

    刻意只声明**必要**结构，把可选项（robot.limits/wrap、thresholds 具体数值、
    labels、training、evidence 子项）留空或少写：失败注入用例关心的是流转与任务身份，
    不关心规则参数；但时间轴与覆盖要求必须成立，否则报告核验会先失败。
    """

    return {
        "config_contract_version": "1",
        "mode": "annotated_multimodal_v1",
        # 报告 configuration.qc_rule_version / extractor_version 必须落在任务的
        # required_capabilities 集合里（`workflow.cpp:1788-1793`），而能力集合来自
        # 这里的两个版本字段。
        "rules_version": "rules_v1",
        "extractor_version": "extractor_v1",
        # 新版只接受报告格式 "2"（`workflow.cpp:2467`）。
        "report_schema_version": "2",
        "mapping_version": "mapping_v1",
        "labels": [],
        "layout": {
            # cameras 1–3 个，role/feature 唯一；required=true 的每一路都会要求
            # `cameras/<role>|MM-C01` 覆盖项。
            "cameras": [{"role": "head",
                         "feature": "observation.images.head_0_rgb",
                         "required": f_camera_required}],
            # arms 至少一侧；grippers 可选，出现才要求 `gripper/<side>|MM-G01`。
            "arms": {"left": {"recorded": {"column": "observation.state",
                                           "indices": [0, 1],
                                           "joint_names": ["l1", "l2"]},
                              "command": {"column": "action",
                                          "indices": [0, 1],
                                          "joint_names": ["l1", "l2"]}}},
            "grippers": {"left": {"recorded": {"column": "observation.state",
                                               "indices": [2],
                                               "joint_names": ["left_gripper"]},
                                  "command": {"column": "action",
                                              "indices": [2],
                                              "joint_names": ["left_gripper"]},
                                  "normalization": {"closed_value": 0.0,
                                                    "open_value": 1.0}}},
        },
        "robot": {"arms": {"left": {"control_mode": "position",
                                    "joints": [{"name": "l1", "type": "revolute",
                                                "input_unit": "rad"},
                                               {"name": "l2", "type": "revolute",
                                                "input_unit": "rad"}]}}},
        "time": {
            "streams": {"state": {"timestamp_column": "timestamp", "unit": "s",
                                  "clock_domain": "host_monotonic",
                                  "timestamp_kind": "recorded"}},
            "alignment": {"reference_stream": "state",
                          "transform": {"scale": 1.0, "offset_us": 0},
                          "max_error_us": 20000,
                          # 未确认：Worker 侧只会记 unknown/limitation，不会硬判。
                          "confirmed": False},
        },
        # 侧必须在 layout 与 robot 里都声明；这里不写具体数值阈值，避免把规则参数
        # 绑进崩溃用例。
        "thresholds": {"arms": {"left": {"l1": {"confirmed": False}}},
                       "grippers": {"left": {"confirmed": False}}},
        "training": {"required_streams": [], "required_rules": []},
        "evidence": {},
    }


def _json(res: requests.Response) -> dict:
    try:
        return res.json()
    except Exception:  # noqa: BLE001 - 非 JSON 正文按空对象处理，错误信息里带原文
        return {}


def _expect(res: requests.Response, n_status: int, str_what: str, v_ok: tuple = ()) -> dict:
    """断言状态码并返回 JSON；失败时带完整正文，便于定位缺哪个前置条件。"""

    if n_status == 0:
        b_ok = res.status_code in v_ok
        if not b_ok:
            raise AssertionError(f"{str_what}：期望状态码 {v_ok}，实际 {res.status_code}：{res.text[:800]}")
        return _json(res)
    if res.status_code != n_status:
        raise AssertionError(f"{str_what}：期望 {n_status}，实际 {res.status_code}：{res.text[:800]}")
    return _json(res)


def login(server, str_username: str, str_password: str = k_password) -> dict:
    """program 会话并切到 `server.project`；返回可直接用于请求的头部。

    凭据链（实读源码）：
    - 账号由 `sp_server.bootstrap_user(name, password, [(project, True)], root,
      b_admin=True)` 离线创建：密码经 stdin 传入（`sp_server.py:169-190`），用户名即账号名。
    - `POST /v1/auth/login {username, password, client:"program"}`，只有 **program** 会话在
      JSON 正文里返回 `session_token`；browser 会话把它放 `Set-Cookie`、正文里删掉
      （`src/api/auth_handlers.cpp:247-253`）。所以这里必须用 `client: "program"`。
    - `POST /v1/auth/project {project_id}` 才能绑定工作项目：登录响应的
      `current_project_id` 为 null（`auth_handlers.cpp:280-282`）。
    - **不返回 CSRF**：program 会话免 CSRF；CSRF 只对浏览器会话的写请求要求，本模块全部
      走 program 会话，因此不取也不发 `X-CSRF-Token`。
    """

    res = requests.post(f"{server.endpoint}/v1/auth/login", timeout=30,
                        json={"username": str_username, "password": str_password,
                              "client": "program"})
    js_login = _expect(res, 200, f"登录 {str_username}")
    h = {"Authorization": "Bearer " + js_login["session_token"]}
    res_select = requests.post(f"{server.endpoint}/v1/auth/project", headers=h, timeout=30,
                               json={"project_id": server.project})
    _expect(res_select, 200, "选择项目")
    return h


def write_headers(h: dict, str_key: str | None = None) -> dict:
    """写请求头：流转写命令都必须带 Idempotency-Key（`engine_workflow.cpp:1150-1153`）。"""

    return {**h, "Idempotency-Key": str_key or uuid.uuid4().hex}


def capability(server, h: dict, str_project: str | None = None) -> dict:
    h = {**h, "X-Project-ID": str_project or server.project}
    return _expect(requests.get(f"{server.endpoint}/v1/quality/capability", headers=h,
                                timeout=30), 200, "质检能力")


def create_project_config(server, h: dict, js_config: dict | None = None) -> dict:
    """创建不可变项目配置；返回服务端记录的 `config_id/config_digest/config`。

    不自己计算摘要：规范化 JSON 的键序由服务端决定，客户端复算容易与服务端不一致，
    而 `config_digest` 会被激活与提交逐字比对。
    """

    js_config = js_config or project_config()
    res = requests.post(f"{server.endpoint}/v1/admin/quality/project-configs",
                        headers=write_headers(h), timeout=30, json={"config": js_config})
    js_record = _expect(res, 200, "创建项目质量配置")
    for str_field in ("config_id", "config_digest"):
        if not js_record.get(str_field):
            raise AssertionError(f"项目配置响应缺少 {str_field}：{js_record}")
    return js_record


def activate(server, h: dict, js_record: dict) -> dict:
    """启用配置（CAS 从 revision 0 起）；返回激活记录。"""

    res_get = requests.get(f"{server.endpoint}/v1/admin/quality/activation", headers=h,
                           timeout=30)
    n_revision = int(_expect(res_get, 200, "读取激活记录").get("revision", 0))
    res = requests.post(f"{server.endpoint}/v1/admin/quality/activation",
                        headers=write_headers(h), timeout=30,
                        json={"expected_revision": n_revision, "enabled": True,
                              "config_id": js_record["config_id"],
                              "config_digest": js_record["config_digest"]})
    js_activation = _expect(res, 200, "启用项目质量配置")
    if js_activation.get("enabled") is not True:
        raise AssertionError(f"激活后 enabled 不为 true：{js_activation}")
    return js_activation


def patch_labels(server, h: dict, str_name: str = "抓取") -> str:
    """建立一个 active 标签并返回 label_id（标注 draft 必须引用 active 标签）。"""

    res = requests.put(f"{server.endpoint}/v1/annotation-labels",
                       headers=write_headers(h), timeout=30,
                       json={"expected_revision": 0,
                             "labels": [{"name": str_name, "color": "#123456",
                                         "active": True}]})
    js_labels = _expect(res, 200, "写入标注标签")
    return js_labels["labels"][0]["label_id"]


def publish_source_package(server, h: dict) -> tuple[str, int, str]:
    """上传并发布一个「由 HDF5 内转产生」的 LeRobot v3 派生包。

    0-7 上游闸门要求：派生包 `source` 指向 HDF5 归档、manifest 带
    `converted_by` 标签、并携带 `conversion/report.json`。这里复用
    `sp_server.derive_materials`（与 `test_annotation_smoke.py:85` 同口径）。

    Returns:
        `(package_id, version, info_json_digest)`
    """

    from sp_client.client import StorageClient
    from sp_client.manifest import build_manifest
    import sp_server

    path_tmp_root = Path(server.root) / f"src-{uuid.uuid4().hex}"
    path_tmp_root.mkdir(parents=True, exist_ok=True)
    js_info = {"codebase_version": "v3.0", "fps": 30,
               "features": {"observation.images.head_0_rgb": {"dtype": "video"}}}
    map_files = {
        "ds/meta/info.json": json.dumps(js_info).encode(),
        "ds/meta/episodes/chunk-000/file-000.parquet": b"episodes-parquet",
        "ds/data/chunk-000/file-000.parquet": b"data-parquet",
        "ds/videos/head/chunk-000/file-000.mp4": b"\x00\x00\x00\x18ftypmp42video",
    }
    with StorageClient(server.endpoint, h["Authorization"].split(" ", 1)[1],
                       str_project=server.project) as client:
        v_entries = []
        for str_path, by_data in map_files.items():
            path_file = path_tmp_root / Path(str_path).name
            path_file.write_bytes(by_data)
            v_entries.append({"path": str_path, "role": "raw",
                              "blob_id": client.upload_file(path_file).str_blob_id})
        v_entries, js_tags, js_source = sp_server.derive_materials(client, v_entries)
        pkg = client.create_package()
        ver = client.create_version(pkg.str_package_id, 0, opt_note="qc fp source",
                                    opt_source=js_source)
        js_manifest = build_manifest(v_entries, opt_device="robot-qc",
                                     opt_task="task-qc",
                                     opt_captured_at="2026-09-24T03:00:00Z",
                                     opt_tags={**js_tags, "scene": "qc-fp"})
        res_manifest = client.set_manifest(pkg.str_package_id, ver.n_version, js_manifest)
        client.publish_version(pkg.str_package_id, ver.n_version,
                               res_manifest.str_manifest_digest)
        return pkg.str_package_id, ver.n_version, res_manifest.str_manifest_digest


def publish_preview_package(server, h: dict, str_source: str, n_version: int,
                            opt_frame_timestamps_us: list[int] | None = None) -> tuple[str, int]:
    """发布预览包（索引 + 一路相机视频 + raw 锚点）。

    复用 `test_annotation_smoke._publish_preview`：服务端在 prepare 推进 READY 时会真实
    校验索引结构与 source 一致性，这里不绕过该校验。`opt_frame_timestamps_us` 只在
    B3 曲线夹具里传入，默认调用方的旧预览索引逐字不变。
    """

    from test_annotation_smoke import _publish_preview

    return _publish_preview(server, h, str_source, n_version,
                            "previews/episodes/000000/head.mp4",
                            opt_frame_timestamps_us=opt_frame_timestamps_us)


def prepare_annotation(server, h: dict, str_source: str, n_version: int) -> str:
    """`annotation/prepare`（202）→ 返回预览转换任务 ID。"""

    res = requests.post(
        f"{server.endpoint}/v1/packages/{str_source}/versions/{n_version}/annotation/prepare",
        headers=write_headers(h), timeout=30, json={})
    js_prep = _expect(res, 202, "annotation/prepare")
    return js_prep["task_id"]


def complete_preview_task(server, h: dict, str_task: str, str_preview: str,
                          n_preview_version: int) -> None:
    """经公开 Worker 接口把预览任务回报为 SUCCEEDED（只绕过媒体生成）。"""

    res_claim = requests.post(f"{server.endpoint}/v1/conversions/claim", headers=h,
                              timeout=30, json={"worker_id": "preview-worker"})
    js_claim = _expect(res_claim, 200, "领取预览转换任务")
    if js_claim.get("task_id") != str_task:
        raise AssertionError(f"领取到的不是预览任务：{js_claim.get('task_id')} != {str_task}")
    res = requests.post(f"{server.endpoint}/v1/conversions/{str_task}/complete", headers=h,
                        timeout=30,
                        json={"worker_id": "preview-worker",
                              "result_package_id": str_preview,
                              "result_version": n_preview_version,
                              "converter_version": "test"})
    _expect(res, 200, "预览任务完成回报")


def submit_annotation(server, h: dict, str_source: str, str_label: str,
                      str_key: str | None = None,
                      v_events: list[dict] | None = None) -> dict:
    """claim → draft → submit；返回 submit 的响应正文。

    新版模式下 submit 走 `submit_annotation_episode_v3`，响应带 `workflow`。

    `v_events` 是 opt-in 夹具参数：
    - `None`（默认）保持既有单事件，所有旧调用方行为不变；
    - 显式 `[]` 提交合法空事件集（设计明确允许，且与「未提交」不同），仍走真实
      draft/submit，不绕过服务端校验。
    """

    str_episode = f"{server.endpoint}/v1/packages/{str_source}/annotation/episodes/0"
    js_claim = _expect(requests.post(str_episode + "/claim", headers=h, timeout=30,
                                     json={"purpose": "annotation"}),
                       201, "领取标注")
    js_draft = _expect(
        requests.put(str_episode + "/draft", headers=h, timeout=30,
                     json={"lease_token": js_claim["lease_token"],
                           "expected_revision": js_claim["draft_revision"],
                           "events": ([{"event_id": "e1", "kind": "interval",
                                        "label_id": str_label,
                                        "start_us": 100000, "end_us": 900000}]
                                      if v_events is None else list(v_events)),
                           "episode": {"ontology_version": "event_v2.0",
                                       "outcome": "success",
                                       "instruction": {"text": "抓住杯子", "lang": "zh",
                                                       "source": "annotator"}}}),
        200, "保存草稿")
    return _expect(
        requests.post(str_episode + "/submit", headers=write_headers(h, str_key),
                      timeout=60,
                      json={"lease_token": js_claim["lease_token"],
                            "draft_revision": js_draft["draft_revision"],
                            "base_episode_published_version":
                                js_claim["episode_published_version"]}),
        201, "提交标注")


def flow(server, h: dict, str_package: str, n_episode: int = 0) -> dict:
    """读取流转详情（附带 `progress`）。"""

    return _expect(
        requests.get(f"{server.endpoint}/v1/quality/packages/{str_package}"
                     f"/episodes/{n_episode}", headers=h, timeout=30),
        200, "读取流转")


def history(server, h: dict, str_package: str, n_episode: int = 0) -> dict:
    """读取公开历史：`{items: [轮次快照], actions: [业务动作]}`。

    - 形状依据 `src/engine/engine_workflow.cpp:934-946`（`history` 分支）：`items` 是
      `quality/round/...` 的轮次快照（按 round 升序），`actions` 是
      `quality/action/<project>/<sha256(Idempotency-Key)>` 的业务动作记录（按 revision 升序）。
    - `actions` 是**对外可见的业务动作历史**，**不是**内部审计记录：审计是
      `quality/audit/<sha256(Idempotency-Key)>`（`engine_workflow.cpp:2429-2430`），没有 HTTP
      读接口。本夹具从不把它当审计直读，也不声称能读到审计。
    """

    return _expect(
        requests.get(f"{server.endpoint}/v1/quality/packages/{str_package}"
                     f"/episodes/{n_episode}/history", headers=h, timeout=30),
        200, "读取流转历史")


def conversion_task(server, h: dict, str_task: str) -> requests.Response:
    """`GET /v1/conversions/{id}`：任务存在时 200，不存在 404（不做断言）。"""

    return requests.get(f"{server.endpoint}/v1/conversions/{str_task}", headers=h, timeout=30)


def build_qc_report(js_task: dict, js_source_version: dict, js_flow: dict,
                    str_config_id: str, str_config_digest: str,
                    js_config: dict, str_decision: str = "PASS",
                    v_training_blockers: list[str] | None = None,
                    opt_curves: dict | None = None) -> tuple[dict, dict]:
    """按 schema=2 契约造 `(qc/index.json, qc/episodes/000000.json)`。

    `opt_curves` 是 B3 曲线的 opt-in 参数：默认 `None` 时报告完全保持原样（无
    `curves_ref`，历史/无曲线调用方的断言不变）；传入已知 sidecar 时，报告追加
    `curves_ref`（固定路径、实际序列化字节的 SHA-256 与长度），并让唯一
    `time_axis/MM-T02` 覆盖项写明同一 `gaps_us` 与 `sample_count`。

    每个字段都能在源码里找到依据：

    - `identity` 八字段与任务冻结值逐项相等（`workflow.cpp:1722-1748`）：
      project_id/package_id/episode_index/submission_id/round/generation/attempt/task_id。
    - `inputs` 三组 version+digest（`workflow.cpp:1750-1770`）：
      raw 取任务 source_version 与提交冻结的原始录制摘要；
      derived 取任务参数的 derived_version/derived_digest；
      annotation 取流转 annotation_version/annotation_digest。
    - `configuration` 五项非空并与冻结值相等（`workflow.cpp:1772-1802`）：
      mode/config_id/config_digest/qc_rule_version/extractor_version + 契约版本。
    - `execution.status == "completed"`（`workflow.cpp:1804-1808`），且三方 converter
      版本必须一致（`engine_workflow.cpp:390-425`）。
    - `coverage` 必须覆盖冻结配置要求的每一路（`engine_workflow.cpp:105-127`）加
      `time_axis/MM-T01`、`time_axis/MM-T02`（`workflow.cpp:1863-1864`）。
    - `evidence_index` 必须是数组（schema=2 只接受 `path` 引用，本版留空）。
    - 结论由事实推导：空 issues + 全 clear → PASS（`workflow.cpp:1985-2001`）。
    - `training_blockers` 是 schema=2 的补充事实：默认空数组；显式传入时原样写入，
      由服务端的训练准入把字符串码转成结构化阻断（`workflow.cpp` `admission`）。
    """

    js_params = js_task.get("parameters") or {}
    map_identity = {
        "project_id": js_task["project_id"],
        "package_id": js_task["source_package_id"],
        "episode_index": 0,
        "submission_id": js_params.get("submission_id", ""),
        "round": js_params.get("workflow_round"),
        "generation": js_task.get("quality_generation"),
        "attempt": js_task.get("quality_attempt"),
        "task_id": js_task["task_id"],
    }
    js_inputs = {
        "raw": {"version": js_task["source_version"],
                "digest": js_flow["raw_digest"]},
        "derived": {"version": js_params.get("derived_version"),
                    "digest": js_params.get("derived_digest")},
        "annotation": {"version": js_flow.get("annotation_version"),
                       "digest": js_flow.get("annotation_digest")},
    }
    js_configuration = {
        "mode": "annotated_multimodal_v1",
        "config_id": str_config_id,
        "config_digest": str_config_digest,
        "qc_rule_version": js_config["rules_version"],
        "extractor_version": js_config["extractor_version"],
        "config_contract_version": js_config["config_contract_version"],
    }
    js_execution = {"status": "completed", "worker_version": k_worker_version(),
                    "converter_version": k_converter_version}
    # 覆盖要求：从冻结配置推出，和 `engine_workflow.cpp:105-127` 同一规则。
    v_coverage = []
    for js_camera in js_config["layout"].get("cameras", []):
        if js_camera.get("required"):
            v_coverage.append(_coverage("cameras/" + js_camera["role"], "MM-C01"))
    for str_side in (js_config["layout"].get("arms") or {}):
        v_coverage.append(_coverage("arm/" + str_side, "MM-J01"))
    for str_side in (js_config["layout"].get("grippers") or {}):
        v_coverage.append(_coverage("gripper/" + str_side, "MM-G01"))
    v_coverage.append(_coverage("time_axis", "MM-T01"))
    js_t02_coverage = _coverage("time_axis", "MM-T02")
    if opt_curves is not None:
        # 契约要求 sidecar.gaps_us 等于唯一 MM-T02 coverage 的 gaps_us，
        # sample_count 等于 t_us 长度；两项都从同一夹具读出，避免两处手写漂移。
        js_t02_coverage["gaps_us"] = opt_curves["gaps_us"]
        js_t02_coverage["sample_count"] = len(opt_curves["t_us"])
    v_coverage.append(js_t02_coverage)
    js_report = {
        "schema_version": 2,
        "mode": "annotated_multimodal_v1",
        "identity": map_identity,
        "inputs": js_inputs,
        "configuration": js_configuration,
        "execution": js_execution,
        "coverage": v_coverage,
        "decision": str_decision,
        "decision_reasons": [],
        "issues": [],
        "evidence_index": [],
        "limitations": [],
        "training_blockers": list(v_training_blockers or []),
    }
    if opt_curves is not None:
        js_report["curves_ref"] = curves_ref(opt_curves)
    js_index = {
        "schema_version": 2,
        "source": {"package_id": js_task["source_package_id"],
                   "version": js_task["source_version"],
                   "manifest_digest": js_source_version["manifest_digest"]},
        "episodes": [{"episode_index": 0,
                      "annotation_digest": js_flow.get("annotation_digest"),
                      "decision": str_decision}],
    }
    return js_index, js_report


def _coverage(str_stream: str, str_rule: str) -> dict:
    """一条 completed + clear 的覆盖项（值域见 `worker/qc/report/mm_report.py:115-121`）。"""

    return {"stream": str_stream, "rule": str_rule,
            "execution": "completed", "result": "clear"}


def k_worker_version() -> str:
    """报告 execution.worker_version（非契约字段，仅用于追溯）。"""

    return "test-worker-1.0.0"


def publish_qc_result(server, h: dict, str_source: str, str_task: dict,
                      js_source_version: dict, js_flow: dict, str_config_id: str,
                      str_config_digest: str, js_config: dict,
                      str_decision: str = "PASS",
                      v_training_blockers: list[str] | None = None,
                      opt_curves: dict | None = None) -> tuple[str, int]:
    """发布结果包并用公开 Worker 接口完成 QC 任务；返回 `(package_id, version)`。

    结果包必须：source 指向被检源版本、tags 带 `source_task` 与
    `converted_by=lerobot-event-qc@<版本>`（`engine_workflow.cpp:370-373`）。
    `v_training_blockers` 原样进入 schema=2 报告的补充事实，默认空数组。
    `opt_curves` 仅在 B3 夹具传入：sidecar 作为同一结果版本 manifest 的 auxiliary
    文件上传，报告里的 `curves_ref` 指向这串实际字节。
    """

    from sp_client.client import StorageClient
    from sp_client.manifest import build_manifest

    js_index, js_report = build_qc_report(str_task, js_source_version, js_flow,
                                          str_config_id, str_config_digest, js_config,
                                          str_decision, v_training_blockers,
                                          opt_curves=opt_curves)
    path_tmp = Path(server.root) / f"qc-{uuid.uuid4().hex}"
    path_tmp.mkdir(parents=True, exist_ok=True)
    map_files = {"qc/index.json": json.dumps(js_index).encode("utf-8"),
                 "qc/episodes/000000.json": json.dumps(js_report).encode("utf-8")}
    if opt_curves is not None:
        # 写的就是 curves_ref 摘要所覆盖的精确字节（同一序列化函数）。
        map_files[k_curves_path] = curves_bytes(opt_curves)
    with StorageClient(server.endpoint, h["Authorization"].split(" ", 1)[1],
                       str_project=server.project) as client:
        # 结果包必须保留被检版本的 raw 锚点：报告核验只从该版本清单取文件
        # （`engine_workflow.cpp:378-397`）。
        info = client.get_version(str_source, str_task["source_version"])
        arr_entries = [{"path": info.opt_manifest["entries"][0]["path"], "role": "raw",
                        "blob_id": info.opt_manifest["entries"][0]["blob_id"]}]
        for str_path, by_value in map_files.items():
            path_file = path_tmp / Path(str_path).name
            path_file.write_bytes(by_value)
            blob = client.upload_file(path_file)
            arr_entries.append({"path": str_path, "role": "auxiliary",
                                "blob_id": blob.str_blob_id})
        pkg = client.create_package()
        ver = client.create_version(pkg.str_package_id, 0, opt_note="qc fp result",
                                    opt_source={"package_id": str_source,
                                                "version": str_task["source_version"]})
        js_manifest = build_manifest(
            arr_entries,
            opt_tags={"converted_by": f"lerobot-event-qc@{k_converter_version}",
                      "source_task": str_task["task_id"]})
        res_manifest = client.set_manifest(pkg.str_package_id, ver.n_version, js_manifest)
        client.publish_version(pkg.str_package_id, ver.n_version,
                               res_manifest.str_manifest_digest)
    js_capabilities = {
        "converters": [{"name": "lerobot-event-qc", "version": k_converter_version}],
        "modes": ["annotated_multimodal_v1"],
        "report_schema_versions": ["2"],
        "qc_rule_versions": [js_config["rules_version"]],
        "extractor_versions": [js_config["extractor_version"]],
        "config_contract_versions": [js_config.get("config_contract_version", "0")],
    }
    str_claim_path = f"{server.endpoint}/v1/conversions/claim"
    js_wrong_contract = {**js_capabilities, "config_contract_versions": ["incompatible"]}
    _expect(requests.post(str_claim_path, headers=h, timeout=30,
                          json={"worker_id": k_worker_id, "capabilities": js_wrong_contract}),
            204, "拒绝配置契约版本不匹配的 Worker")
    res_claim = requests.post(str_claim_path, headers=h, timeout=30,
                              json={"worker_id": k_worker_id, "capabilities": js_capabilities})
    js_claim = _expect(res_claim, 200, "领取 QC 任务")
    if js_claim.get("task_id") != str_task["task_id"]:
        raise AssertionError(f"领取到的不是 QC 任务：{js_claim.get('task_id')}")
    res = requests.post(f"{server.endpoint}/v1/conversions/{str_task['task_id']}/complete",
                        headers=h, timeout=60,
                        json={"worker_id": k_worker_id,
                              "result_package_id": pkg.str_package_id,
                              "result_version": ver.n_version,
                              "converter_version": k_converter_version})
    _expect(res, 200, "QC 任务完成回报")
    return pkg.str_package_id, ver.n_version


def seed_awaiting_review(server, h: dict, str_admin_key: str | None = None,
                         v_events: list[dict] | None = None,
                         v_training_blockers: list[str] | None = None,
                         str_label_id: str | None = None,
                         b_curves: bool = False) -> dict:
    """把项目从零走到「新版模式 + 流转 AWAITING_REVIEW」。

    这是本仓库里唯一能合法进入 recheck 前置状态的路径（旧总开关那条走不通，见模块
    docstring）。返回一个字典，含后续用例要用的全部身份。

    `v_events` / `v_training_blockers` 是 opt-in 夹具参数，默认（`None`）保持既有
    单事件与空阻断列表。`str_label_id` 可复用调用方已有标签（如
    `test_quality_workflow.server.label`），避免再次改标签集合；缺省时按原逻辑新建。

    `b_curves` 是 B3 曲线夹具的 opt-in 开关：默认 `False` 时索引/报告/结果包与旧
    调用方逐字一致（无 sidecar、无 `curves_ref`、预览时间仍是旧数组）。为 `True`
    时用 `build_curves_fixture` 生成已知 sidecar，并让预览索引使用同一个首帧相对
    `t_us`，两者都通过真实 HTTP 发布；不发新路由、不 mock。

    Returns:
        `{package_id, source_version, config_id, config_digest, config, task_id,
        qc_package, qc_version, flow, label_id, curves, curves_ref, preview_frames_us}`
    """

    js_cap = capability(server, h)
    if js_cap.get("quality_mode") is not None:
        raise AssertionError(f"项目已处于新版模式，seed 只用于干净项目：{js_cap}")
    if not js_cap.get("enabled"):
        _expect(requests.post(f"{server.endpoint}/v1/admin/features/quality-workflow",
                              headers=write_headers(h), json={}, timeout=30),
                200, "启用流转写操作")
    js_config = project_config()
    js_record = create_project_config(server, h, js_config)
    activate(server, h, js_record)
    str_label = str_label_id or patch_labels(server, h)

    js_curves = build_curves_fixture(js_config) if b_curves else None
    v_preview_frames_us = list(js_curves["t_us"]) if js_curves is not None else None
    str_source, n_version, _str_manifest = publish_source_package(server, h)
    str_preview, n_preview = publish_preview_package(
        server, h, str_source, n_version,
        opt_frame_timestamps_us=v_preview_frames_us)
    str_prep_task = prepare_annotation(server, h, str_source, n_version)
    complete_preview_task(server, h, str_prep_task, str_preview, n_preview)

    js_submitted = submit_annotation(server, h, str_source, str_label,
                                     v_events=v_events)
    js_flow = js_submitted.get("workflow") or {}
    if js_flow.get("quality_mode") != "annotated_multimodal_v1":
        raise AssertionError(f"提交后未进入新版模式：{json.dumps(js_flow, ensure_ascii=False)[:600]}")
    if js_flow.get("state") != "QC_QUEUED":
        raise AssertionError(f"提交后流转状态应为 QC_QUEUED：{js_flow.get('state')}")

    str_task = js_flow["task_id"]
    js_task = _expect(conversion_task(server, h, str_task), 200, "读取 QC 任务")
    from sp_client.client import StorageClient

    with StorageClient(server.endpoint, h["Authorization"].split(" ", 1)[1],
                       str_project=server.project) as client:
        n_qc_source_version = js_task["source_version"]
        info = client.get_version(str_source, n_qc_source_version)
        js_source_version = {"package_id": str_source, "version": n_qc_source_version,
                             "manifest_digest": info.opt_manifest_digest}
    str_qc_pkg, n_qc_ver = publish_qc_result(
        server, h, str_source, js_task, js_source_version, js_flow,
        js_record["config_id"], js_record["config_digest"], js_config,
        v_training_blockers=v_training_blockers, opt_curves=js_curves)

    js_flow = flow(server, h, str_source)
    if js_flow.get("state") != "AWAITING_REVIEW":
        raise AssertionError(
            "完成回报后流转未进入 AWAITING_REVIEW：" +
            json.dumps(js_flow, ensure_ascii=False)[:800])
    if js_flow.get("quality_mode") != "annotated_multimodal_v1":
        raise AssertionError(f"流转缺少新版模式：{js_flow.get('quality_mode')}")
    return {"package_id": str_source, "source_version": n_version,
            "config_id": js_record["config_id"],
            "config_digest": js_record["config_digest"], "config": js_config,
            "task_id": str_task, "qc_package": str_qc_pkg, "qc_version": n_qc_ver,
            "flow": js_flow, "label_id": str_label,
            "curves": js_curves,
            "curves_ref": curves_ref(js_curves) if js_curves is not None else None,
            "preview_frames_us": v_preview_frames_us}