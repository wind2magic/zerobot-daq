"""质检写命令提交前故障注入：submission / claim / complete。

被测注入点
==========

`quality_write_before_commit:<operation>`（operation ∈ submit|claim|complete）在 Leader
把命令组装完毕之后、`commit()` **之前** `_exit(86)`：

- submission：`src/engine/engine_annotation_api.cpp`（`annotationSubmit`，v3 新版模式）；
- claim：`src/engine/engine_package.cpp`（`claimConversion`，仅顶层
  `quality_mode == annotated_multimodal_v1` 的新版 QC 任务）；
- complete：`src/engine/engine_package.cpp`（`completeConversion`，同一严格门控；
  注入点早于本次操作的所有持久化写入，包括补偿性血缘投影）。

因此这是**提交前崩溃**：命令从未进入 Raft，状态机里没有本次操作的任何痕迹。与
"apply 后丢响应"不同——后者的命令已落盘、同键重试是幂等重放；本模块的判别式是
`(崩溃前快照) == (重启后快照)` **且** 同键/同请求重试为**第一次真正执行**。

前置（未满足即跳过，满足后任何不一致都是硬失败）
================================================

    cmake -S . -B build-qc-precommit-fp -DSP_ENABLE_FAILPOINTS=ON \
        -DSP_ENABLE_NODE_RPC=ON ... && cmake --build build-qc-precommit-fp -j
    SP_FAILPOINT_TEST=1 SP_TEST_SERVER_BIN=$PWD/build-qc-precommit-fp/storage-server \
        python3 -m pytest python/tests/test_quality_precommit_faults.py -q --override-ini=addopts=

`SP_FAILPOINT_TEST=1` 一旦设置，二进制缺失/路径配错/注入点未编译都是硬错误，不静默跳过。
每个用例启动前先读 `/metrics` 的 `sp_failpoints_enabled 1`，硬验证被测二进制确实编译了注入点。

断言口径
========

- 只用真实 HTTP 与 pytest 自有 loopback 进程（动态端口、独立 data root）。
- submit：v3 合法项目；崩溃后 annotation 版本列表、流转、转换计数完全不变；同
  Idempotency-Key 首次真正执行并只增加一次 annotation 版本；同键重放不再写任何东西。
- claim：seed 一个 QUEUED 新版 QC 任务；崩溃后仍 QUEUED、attempts 不变；同 worker
  首次 claim 成功且 attempts 只 +1 一次；重启后租约字段与首次响应相等，早期 204
  不改写租约。
- complete：真实已领取任务；崩溃后仍 RUNNING、无结果字段、flow 不变，且未投影
  platform_qc 血缘事实；同一完成回报首次成功后才出现血缘事实。成功后核对
  task/flow qc_ref、报告与索引清单、非空证据正文，并验证删除被引用结果版本返回
  409 `referenced_by_quality_flow` 且 flow/task/证据不变。
- 负向门控：普通非 QC 转换任务在 scoped claim/complete 注入环境下不退出；带
  `workflow_round` 但顶层无 `quality_mode` 的旧版任务也不命中新 hook。
"""

from __future__ import annotations

import hashlib
import json
import os
import time
import uuid
from pathlib import Path

import pytest
import requests

import sp_server
from sp_client.client import StorageClient
from sp_client.manifest import build_manifest
from sp_server import launch_server, terminate

# 模块级 gate：显式指定的二进制无效 → 硬错误；未开故障注入测试 → 跳过。
sp_server.server_bin_or_skip()
if os.environ.get("SP_FAILPOINT_TEST", "").strip().lower() not in {"1", "true", "yes", "on"}:
    pytest.skip("未设置 SP_FAILPOINT_TEST=1：故障注入用例需要 -DSP_ENABLE_FAILPOINTS=ON "
                "构建的二进制（见模块 docstring）", allow_module_level=True)

import qc_multimodal_flow as flow_helpers  # noqa: E402

k_nFailpointExit = 86
k_pointSubmit = "quality_write_before_commit:submit"
k_pointClaim = "quality_write_before_commit:claim"
k_pointComplete = "quality_write_before_commit:complete"
k_password = flow_helpers.k_password
k_worker_id = flow_helpers.k_worker_id


class _ServerView:
    """`qc_multimodal_flow` 期望的最小服务端视图（endpoint/root/project）。"""

    def __init__(self, str_endpoint: str, path_root: Path, str_project: str,
                 str_user: str) -> None:
        self.endpoint = str_endpoint
        self.root = path_root
        self.project = str_project
        self.user = str_user


def _login(server: _ServerView) -> dict:
    return flow_helpers.login(server, server.user)


def _assert_failpoints_enabled(str_endpoint: str) -> None:
    """硬验证二进制编译了注入点；否则注入永不触发（假通过或卡死）。"""

    res = requests.get(f"{str_endpoint}/metrics", timeout=10)
    assert res.status_code == 200, res.text
    assert "sp_failpoints_enabled 1" in res.text, (
        "被测二进制未启用故障注入点（sp_failpoints_enabled=0）："
        "请用 -DSP_ENABLE_FAILPOINTS=ON 构建，并用 SP_TEST_SERVER_BIN 指向它")


def _wait_exit(proc, n_timeout_seconds: float = 30.0) -> int | None:
    """等注入点把进程打死，返回退出码（超时返回 None）。"""

    tp_deadline = time.monotonic() + n_timeout_seconds
    while time.monotonic() < tp_deadline:
        if proc.poll() is not None:
            return proc.returncode
        time.sleep(0.1)
    return None


def _bootstrap(path_root: Path, str_tag: str) -> tuple[str, str]:
    str_project = sp_server.bootstrap_project(str_tag, path_root)
    str_user = f"{str_tag}-admin"
    sp_server.bootstrap_user(str_user, k_password, [(str_project, True)],
                             path_root, b_admin=True)
    return str_project, str_user


def _enable_quality(server: _ServerView, h: dict) -> None:
    js_cap = flow_helpers.capability(server, h)
    if js_cap.get("quality_mode") is not None:
        raise AssertionError(f"项目已处于新版模式，seed 只用于干净项目：{js_cap}")
    if not js_cap.get("enabled"):
        res = requests.post(f"{server.endpoint}/v1/admin/features/quality-workflow",
                            headers=flow_helpers.write_headers(h), json={}, timeout=30)
        assert res.status_code == 200, res.text


def _seed_ready_to_submit(server: _ServerView, h: dict) -> dict:
    """把项目造到「新版模式已激活、草稿已保存、尚未 submit」。"""

    _enable_quality(server, h)
    js_config = flow_helpers.project_config()
    js_record = flow_helpers.create_project_config(server, h, js_config)
    flow_helpers.activate(server, h, js_record)
    js_cap = flow_helpers.capability(server, h)
    assert js_cap.get("quality_mode") == flow_helpers.project_config()["mode"], js_cap
    str_label = flow_helpers.patch_labels(server, h)

    str_source, n_version, _ = flow_helpers.publish_source_package(server, h)
    str_preview, n_preview = flow_helpers.publish_preview_package(server, h, str_source,
                                                                  n_version)
    str_prep_task = flow_helpers.prepare_annotation(server, h, str_source, n_version)
    flow_helpers.complete_preview_task(server, h, str_prep_task, str_preview, n_preview)

    str_episode = f"{server.endpoint}/v1/packages/{str_source}/annotation/episodes/0"
    res_claim = requests.post(str_episode + "/claim", headers=h, timeout=30,
                              json={"purpose": "annotation"})
    assert res_claim.status_code == 201, res_claim.text
    js_claim = res_claim.json()
    res_draft = requests.put(
        str_episode + "/draft", headers=h, timeout=30,
        json={"lease_token": js_claim["lease_token"],
              "expected_revision": js_claim["draft_revision"],
              "events": [{"event_id": "e1", "kind": "interval", "label_id": str_label,
                          "start_us": 100000, "end_us": 900000}],
              "episode": {"ontology_version": "event_v2.0",
                          "outcome": "success",
                          "instruction": {"text": "抓住杯子", "lang": "zh",
                                          "source": "annotator"}}})
    assert res_draft.status_code == 200, res_draft.text
    js_draft = res_draft.json()
    return {
        "package_id": str_source,
        "source_version": n_version,
        "config_id": js_record["config_id"],
        "config_digest": js_record["config_digest"],
        "config": js_config,
        "label_id": str_label,
        "lease_token": js_claim["lease_token"],
        "submit_body": {
            "lease_token": js_claim["lease_token"],
            "draft_revision": js_draft["draft_revision"],
            "base_episode_published_version": js_claim["episode_published_version"],
        },
    }


def _submit(server: _ServerView, h: dict, seed: dict, str_key: str) -> requests.Response:
    return requests.post(
        f"{server.endpoint}/v1/packages/{seed['package_id']}/annotation/episodes/0/submit",
        headers=flow_helpers.write_headers(h, str_key), json=seed["submit_body"],
        timeout=60)


def _versions(server: _ServerView, h: dict, str_package: str) -> dict:
    res = requests.get(f"{server.endpoint}/v1/packages/{str_package}/versions",
                       headers=h, timeout=30)
    assert res.status_code == 200, res.text
    return res.json()


def _summary(server: _ServerView, h: dict) -> dict:
    res = requests.get(f"{server.endpoint}/v1/summary", headers=h, timeout=30)
    assert res.status_code == 200, res.text
    return res.json()


def _flow_response(server: _ServerView, h: dict, str_package: str) -> requests.Response:
    return requests.get(f"{server.endpoint}/v1/quality/packages/{str_package}"
                        "/episodes/0", headers=h, timeout=30)


def _task_response(server: _ServerView, h: dict, str_task: str) -> requests.Response:
    return requests.get(f"{server.endpoint}/v1/conversions/{str_task}",
                        headers=h, timeout=30)


def _get_json(server: _ServerView, h: dict, str_path: str) -> dict:
    res = requests.get(f"{server.endpoint}{str_path}", headers=h, timeout=30)
    assert res.status_code == 200, (str_path, res.status_code, res.text[:500])
    return res.json()


def _get_bytes(server: _ServerView, h: dict, str_blob: str) -> bytes:
    res = requests.get(f"{server.endpoint}/v1/blobs/{str_blob}", headers=h, timeout=60)
    assert res.status_code == 200, (str_blob, res.status_code, res.text[:300])
    return res.content


def _manifest_entry(js_info: dict, str_path: str | None = None,
                    str_role: str | None = None) -> dict:
    for js_entry in (js_info.get("manifest") or {}).get("entries", []):
        if str_path is not None and js_entry.get("path") != str_path:
            continue
        if str_role is not None and js_entry.get("role") != str_role:
            continue
        return js_entry
    raise AssertionError(f"版本清单缺少条目 path={str_path} role={str_role}")


def _jcs_sha256(js_value: dict) -> str:
    """服务端 `canonicalJson` 对当前测试 JSON（无浮点）的等价摘要。"""

    return hashlib.sha256(
        json.dumps(js_value, sort_keys=True, separators=(",", ":"),
                   ensure_ascii=False).encode("utf-8")).hexdigest()


def _assert_annotation_manifest(server: _ServerView, h: dict, seed: dict,
                                js_flow: dict, js_task: dict) -> dict:
    """submit 的 annotation Manifest 条目、Blob 正文与 flow/task 冻结引用逐项一致。"""

    str_package = seed["package_id"]
    n_version = int(js_flow["annotation_version"])
    js_info = _get_json(server, h,
                        f"/v1/packages/{str_package}/versions/{n_version}")
    js_entry = _manifest_entry(js_info, str_role="annotation")
    if js_flow.get("annotation_path"):
        assert js_entry["path"] == js_flow["annotation_path"], js_entry
    assert js_entry["path"].startswith("annotations/lerobot_events/v2/"), js_entry
    assert js_entry["path"].endswith("episode-000000.jsonl"), js_entry
    str_sha = js_entry.get("sha256") or ""
    assert len(str_sha) == 64, js_entry
    assert int(js_entry.get("size", 0)) > 0, js_entry
    by_body = _get_bytes(server, h, js_entry["blob_id"])
    assert len(by_body) == int(js_entry["size"]), js_entry
    assert hashlib.sha256(by_body).hexdigest() == str_sha, "annotation Blob 摘要与清单不符"
    assert str_sha == js_flow["annotation_digest"]

    v_lines = [str_line for str_line in by_body.decode("utf-8").splitlines()
               if str_line.strip()]
    assert v_lines, "annotation JSONL 不应为空"
    for str_line in v_lines:
        json.loads(str_line)

    js_params = js_task.get("parameters") or {}
    assert js_task["source_package_id"] == str_package
    assert int(js_task["source_version"]) == n_version
    assert js_params.get("annotation_digest") == str_sha
    assert int(js_params.get("derived_version", 0)) == n_version
    assert js_params.get("derived_digest") == js_info["manifest_digest"]

    assert js_task.get("quality_mode") == seed["config"]["mode"], js_task
    assert js_task.get("quality_config_id") == seed["config_id"], js_task
    assert js_task.get("quality_config_digest") == seed["config_digest"], js_task
    assert js_flow.get("quality_mode") == seed["config"]["mode"], js_flow
    assert js_flow.get("quality_config_id") == seed["config_id"], js_flow
    assert js_flow.get("quality_config_digest") == seed["config_digest"], js_flow
    return js_info


def _enable_lineage(server: _ServerView, h: dict) -> None:
    res = requests.post(f"{server.endpoint}/v1/admin/features/lineage",
                        headers=flow_helpers.write_headers(h), timeout=30,
                        json={"enabled": True, "expected_revision": 0})
    assert res.status_code == 200, res.text


def _trace_qc(server: _ServerView, h: dict, str_package: str, n_version: int,
              str_digest: str) -> requests.Response:
    return requests.post(
        f"{server.endpoint}/v1/lineage/trace",
        headers=flow_helpers.write_headers(h), timeout=60,
        json={"root": {"kind": "qc", "id": str_package, "version": n_version,
                       "episode_index": 0, "digest": str_digest}})


def _claim_as(server: _ServerView, h: dict, str_worker: str,
              js_capabilities: dict | None = None) -> requests.Response:
    js_body = {"worker_id": str_worker}
    if js_capabilities is not None:
        js_body["capabilities"] = js_capabilities
    return requests.post(f"{server.endpoint}/v1/conversions/claim", headers=h,
                         timeout=30, json=js_body)


def _complete(server: _ServerView, h: dict, str_task: str, str_worker: str,
              str_result_pkg: str, n_result_ver: int,
              str_converter: str = flow_helpers.k_converter_version) -> requests.Response:
    return requests.post(
        f"{server.endpoint}/v1/conversions/{str_task}/complete", headers=h, timeout=60,
        json={"worker_id": str_worker, "result_package_id": str_result_pkg,
              "result_version": n_result_ver, "converter_version": str_converter})


def _capabilities(seed: dict) -> dict:
    """由冻结配置推出 Worker 能力声明（与 `qc_multimodal_flow.publish_qc_result` 同口径）。"""

    js_config = seed["config"]
    return {
        "converters": [{"name": "lerobot-event-qc",
                        "version": flow_helpers.k_converter_version}],
        "modes": [js_config["mode"]],
        "report_schema_versions": [js_config["report_schema_version"]],
        "qc_rule_versions": [js_config["rules_version"]],
        "extractor_versions": [js_config["extractor_version"]],
        "config_contract_versions": [js_config.get("config_contract_version", "0")],
    }


def _claim(server: _ServerView, h: dict, seed: dict) -> requests.Response:
    return requests.post(f"{server.endpoint}/v1/conversions/claim", headers=h, timeout=30,
                         json={"worker_id": k_worker_id,
                               "capabilities": _capabilities(seed)})


def _publish_qc_result_package(server: _ServerView, h: dict, seed: dict,
                               js_task: dict, js_flow: dict) -> tuple[str, int, dict, str, bytes]:
    """发布完成回报所需的结果包（含非空证据附件），不领取、不完成。"""

    with StorageClient(server.endpoint, h["Authorization"].split(" ", 1)[1],
                       str_project=server.project) as client:
        info = client.get_version(seed["package_id"], js_task["source_version"])
        str_raw_path = info.opt_manifest["entries"][0]["path"]
        js_source_version = {"package_id": seed["package_id"],
                             "version": js_task["source_version"],
                             "manifest_digest": info.opt_manifest_digest}
        js_index, js_report = flow_helpers.build_qc_report(
            js_task, js_source_version, js_flow, seed["config_id"],
            seed["config_digest"], seed["config"])
        str_evidence_path = "qc/evidence/000000/evidence-1.txt"
        by_evidence = b"t23 qc evidence frame 0\n"
        js_report["evidence_index"] = [{
            "path": str_evidence_path,
            "sha256": hashlib.sha256(by_evidence).hexdigest(),
            "size": len(by_evidence),
            "evidence_id": "e1-evidence",
            "kind": "frame",
            "episode_index": 0,
            "event_id": "e1",
            "streams": ["state"],
            "range_us": [100000, 200000],
            "timebase": {"unit": "us", "clock_domain": "host_monotonic",
                         "timestamp_kind": "recorded", "reference_stream": "state"},
            "source_refs": [{
                "package_id": seed["package_id"],
                "version": js_task["source_version"],
                "path": str_raw_path,
                "range_us": [100000, 200000],
                "manifest_digest": js_source_version["manifest_digest"],
            }],
            "config_digest": seed["config_digest"],
            "extractor_version": seed["config"]["extractor_version"],
        }]
        path_tmp = Path(server.root) / f"qc-result-{uuid.uuid4().hex}"
        path_tmp.mkdir(parents=True, exist_ok=True)
        map_files = {"qc/index.json": json.dumps(js_index).encode("utf-8"),
                     "qc/episodes/000000.json": json.dumps(js_report).encode("utf-8"),
                     str_evidence_path: by_evidence}
        arr_entries = [{"path": str_raw_path, "role": "raw",
                        "blob_id": info.opt_manifest["entries"][0]["blob_id"]}]
        for str_path, by_value in map_files.items():
            path_file = path_tmp / Path(str_path).name
            path_file.write_bytes(by_value)
            blob = client.upload_file(path_file)
            arr_entries.append({"path": str_path, "role": "auxiliary",
                                "blob_id": blob.str_blob_id})
        pkg = client.create_package()
        ver = client.create_version(pkg.str_package_id, 0, opt_note="qc precommit result",
                                    opt_source={"package_id": seed["package_id"],
                                                "version": js_task["source_version"]})
        js_manifest = build_manifest(
            arr_entries,
            opt_tags={"converted_by": f"lerobot-event-qc@{flow_helpers.k_converter_version}",
                      "source_task": js_task["task_id"]})
        res_manifest = client.set_manifest(pkg.str_package_id, ver.n_version, js_manifest)
        client.publish_version(pkg.str_package_id, ver.n_version,
                               res_manifest.str_manifest_digest)
        return pkg.str_package_id, ver.n_version, js_report, str_evidence_path, by_evidence


def _start(path_root: Path, str_tag: str, map_extra_env: dict | None = None):
    return launch_server(path_root, map_extra_env=map_extra_env,
                         str_log_tag=str_tag)


def _seed_conversion_task(server: _ServerView, h: dict) -> dict:
    """建立一个普通（非 QC）预览转换任务，保持 QUEUED 供 claim 负向用例使用。"""

    str_source, n_version, _ = flow_helpers.publish_source_package(server, h)
    str_preview, n_preview = flow_helpers.publish_preview_package(server, h, str_source,
                                                                  n_version)
    str_task = flow_helpers.prepare_annotation(server, h, str_source, n_version)
    js_task = _get_json(server, h, f"/v1/conversions/{str_task}")
    assert js_task.get("state") == "QUEUED", js_task
    assert "quality_mode" not in js_task, js_task
    return {"package_id": str_source, "preview_package_id": str_preview,
            "preview_version": n_preview, "task_id": str_task}


def _seed_legacy_workflow_task(server: _ServerView, h: dict) -> dict:
    """旧版 QC 流转任务：带 parameters.workflow_round，但顶层没有 quality_mode。"""

    js_cap = flow_helpers.capability(server, h)
    assert js_cap.get("quality_mode") is None, js_cap
    if not js_cap.get("enabled"):
        res = requests.post(f"{server.endpoint}/v1/admin/features/quality-workflow",
                            headers=flow_helpers.write_headers(h), json={}, timeout=30)
        assert res.status_code == 200, res.text
    str_label = flow_helpers.patch_labels(server, h)
    str_source, n_version, _ = flow_helpers.publish_source_package(server, h)
    str_preview, n_preview = flow_helpers.publish_preview_package(server, h, str_source,
                                                                  n_version)
    str_prep = flow_helpers.prepare_annotation(server, h, str_source, n_version)
    flow_helpers.complete_preview_task(server, h, str_prep, str_preview, n_preview)
    str_episode = f"{server.endpoint}/v1/packages/{str_source}/annotation/episodes/0"
    js_claim = requests.post(str_episode + "/claim", headers=h, timeout=30,
                             json={"purpose": "annotation"}).json()
    js_draft = requests.put(
        str_episode + "/draft", headers=h, timeout=30,
        json={"lease_token": js_claim["lease_token"],
              "expected_revision": js_claim["draft_revision"],
              "events": [{"event_id": "e1", "kind": "interval", "label_id": str_label,
                          "start_us": 100000, "end_us": 900000}],
              "episode": {"ontology_version": "event_v2.0", "outcome": "success",
                          "instruction": {"text": "抓住杯子", "lang": "zh",
                                          "source": "annotator"}}}).json()
    res_submit = requests.post(
        str_episode + "/submit",
        headers=flow_helpers.write_headers(h, f"legacy-{uuid.uuid4().hex}"), timeout=60,
        json={"lease_token": js_claim["lease_token"],
              "draft_revision": js_draft["draft_revision"],
              "base_episode_published_version": js_claim["episode_published_version"]})
    assert res_submit.status_code == 201, res_submit.text
    js_flow = res_submit.json().get("workflow") or {}
    assert js_flow.get("state") == "QC_QUEUED", js_flow
    str_task = js_flow["task_id"]
    js_task = _get_json(server, h, f"/v1/conversions/{str_task}")
    assert "workflow_round" in (js_task.get("parameters") or {}), js_task
    assert "quality_mode" not in js_task, js_task
    return {"package_id": str_source, "task_id": str_task}


def test_submit_before_commit_crash(tmp_path: Path) -> None:
    """submit 在提交前崩溃：无新 annotation 版本/流转/任务；同键首次真执行且只增一次。"""

    path_root = tmp_path / "root"
    path_root.mkdir()
    str_project, str_user = _bootstrap(path_root, "qc-precommit-submit")

    proc, endpoint = _start(path_root, "qc-precommit-submit-seed")
    try:
        _assert_failpoints_enabled(endpoint)
        server = _ServerView(endpoint, path_root, str_project, str_user)
        h = _login(server)
        seed = _seed_ready_to_submit(server, h)
    finally:
        terminate(proc)

    str_key = f"qc-precommit-submit-{os.getpid()}-{uuid.uuid4().hex}"

    # T0：在注入进程里取崩溃前快照；此时命令尚未提交。
    proc, endpoint = _start(path_root, "qc-precommit-submit-armed",
                            map_extra_env={"STORAGE_FAILPOINT": k_pointSubmit})
    try:
        server = _ServerView(endpoint, path_root, str_project, str_user)
        h = _login(server)
        js_versions_t0 = _versions(server, h, seed["package_id"])
        js_summary_t0 = _summary(server, h)
        res_flow_t0 = _flow_response(server, h, seed["package_id"])
        assert res_flow_t0.status_code == 200, res_flow_t0.text
        js_flow_t0 = res_flow_t0.json()
        assert js_flow_t0.get("state") == "UNSUBMITTED", js_flow_t0
        assert js_flow_t0.get("round") == 0, js_flow_t0

        with pytest.raises(requests.exceptions.RequestException):
            _submit(server, h, seed, str_key)
        assert _wait_exit(proc) == k_nFailpointExit, (
            f"注入点 {k_pointSubmit} 应让进程以 {k_nFailpointExit} 退出")
    finally:
        if proc.poll() is None:
            terminate(proc)

    # T1：同根重启（不再注入）后，提交前的一切都必须停在 T0。
    proc, endpoint = _start(path_root, "qc-precommit-submit-recover")
    try:
        server = _ServerView(endpoint, path_root, str_project, str_user)
        h = _login(server)
        assert _versions(server, h, seed["package_id"]) == js_versions_t0, (
            "提交前崩溃不得新增 annotation 版本")
        assert _summary(server, h) == js_summary_t0, (
            "提交前崩溃不得新增转换任务/改变计数")
        assert _flow_response(server, h, seed["package_id"]).json() == js_flow_t0, (
            "提交前崩溃不得改动流转记录或轮次")

        # ---- 同 Idempotency-Key 重试 = 第一次真正执行 ----
        res_retry = _submit(server, h, seed, str_key)
        assert res_retry.status_code == 201, res_retry.text
        js_submit = res_retry.json()
        js_flow_t2 = js_submit.get("workflow") or {}
        assert js_flow_t2.get("state") == "QC_QUEUED", js_flow_t2
        assert js_flow_t2.get("quality_mode") == seed["config"]["mode"], js_flow_t2
        assert int(js_flow_t2.get("round", 0)) == 1, js_flow_t2
        n_version_t2 = int(js_flow_t2["annotation_version"])
        assert n_version_t2 == int(js_versions_t0["latest_version"]) + 1, (
            f"首次提交应只增加一个 annotation 版本：{n_version_t2}")

        js_versions_t2 = _versions(server, h, seed["package_id"])
        assert int(js_versions_t2["latest_version"]) == int(js_versions_t0["latest_version"]) + 1
        assert len(js_versions_t2["items"]) == len(js_versions_t0["items"]) + 1
        js_flow_t2_get = _flow_response(server, h, seed["package_id"]).json()
        assert js_flow_t2_get.get("state") == "QC_QUEUED", js_flow_t2_get

        str_task = js_flow_t2["task_id"]
        res_task_t2 = _task_response(server, h, str_task)
        assert res_task_t2.status_code == 200, res_task_t2.text
        js_task_t2 = res_task_t2.json()
        assert js_task_t2.get("state") == "QUEUED", js_task_t2
        assert "workflow_round" in (js_task_t2.get("parameters") or {})
        js_annotation_info_t2 = _assert_annotation_manifest(
            server, h, seed, js_flow_t2_get, js_task_t2)

        # ---- 同键重放：返回首次结果原文，且不再写任何东西 ----
        res_replay = _submit(server, h, seed, str_key)
        assert res_replay.status_code == 201, res_replay.text
        assert res_replay.json() == js_submit, "同键重放必须返回首次结果原文"
        assert _versions(server, h, seed["package_id"]) == js_versions_t2, (
            "同键重放不得再增加 annotation 版本")
        assert _flow_response(server, h, seed["package_id"]).json() == js_flow_t2_get, (
            "同键重放不得改动流转")
        assert _task_response(server, h, str_task).json() == js_task_t2, (
            "同键重放不得改动任务")
        assert _assert_annotation_manifest(
            server, h, seed, js_flow_t2_get, js_task_t2) == js_annotation_info_t2, (
            "同键重放不得改写 annotation Manifest 或其引用")
    finally:
        terminate(proc)


def test_claim_before_commit_crash(tmp_path: Path) -> None:
    """claim 在提交前崩溃：重启仍 QUEUED、attempts 不变；首次 claim 只 +1 一次。"""

    path_root = tmp_path / "root"
    path_root.mkdir()
    str_project, str_user = _bootstrap(path_root, "qc-precommit-claim")

    proc, endpoint = _start(path_root, "qc-precommit-claim-seed")
    try:
        _assert_failpoints_enabled(endpoint)
        server = _ServerView(endpoint, path_root, str_project, str_user)
        h = _login(server)
        seed = _seed_ready_to_submit(server, h)
        res_submit = _submit(server, h, seed, f"qc-precommit-claim-seed-{uuid.uuid4().hex}")
        assert res_submit.status_code == 201, res_submit.text
        str_task = res_submit.json()["workflow"]["task_id"]
        js_task_t0 = _task_response(server, h, str_task).json()
        assert js_task_t0.get("state") == "QUEUED", js_task_t0
        assert int(js_task_t0.get("attempts", 0)) == 0, js_task_t0
    finally:
        terminate(proc)

    # 注入进程：真实 Worker claim 在 commit 前崩溃。
    proc, endpoint = _start(path_root, "qc-precommit-claim-armed",
                            map_extra_env={"STORAGE_FAILPOINT": k_pointClaim})
    try:
        server = _ServerView(endpoint, path_root, str_project, str_user)
        h = _login(server)
        with pytest.raises(requests.exceptions.RequestException):
            _claim(server, h, seed)
        assert _wait_exit(proc) == k_nFailpointExit, (
            f"注入点 {k_pointClaim} 应让进程以 {k_nFailpointExit} 退出")
    finally:
        if proc.poll() is None:
            terminate(proc)

    # 重启：任务必须仍停在 QUEUED，attempts 未消耗。
    proc, endpoint = _start(path_root, "qc-precommit-claim-recover")
    try:
        server = _ServerView(endpoint, path_root, str_project, str_user)
        h = _login(server)
        js_task_t1 = _task_response(server, h, str_task).json()
        assert js_task_t1 == js_task_t0, "提交前崩溃不得改动任务状态或 attempts"

        # ---- 同 worker 首次 claim 成功，attempts 只 +1 一次 ----
        res_claim = _claim(server, h, seed)
        assert res_claim.status_code == 200, res_claim.text
        js_claimed = res_claim.json()
        assert js_claimed.get("task_id") == str_task, js_claimed
        assert js_claimed.get("state") == "RUNNING", js_claimed
        assert js_claimed.get("worker_id") == k_worker_id, js_claimed
        n_attempts_t2 = int(js_task_t0.get("attempts", 0)) + 1
        assert int(js_claimed.get("attempts", 0)) == n_attempts_t2
        assert int(js_claimed["lease_expires_ms"]) > int(js_claimed["server_now_ms"]), (
            "首次 claim 响应必须给出未到期的租约")
    finally:
        terminate(proc)

    # 再次重启：已持久化的租约字段必须与首次响应逐项相等；早期 204 不得改写租约。
    proc, endpoint = _start(path_root, "qc-precommit-claim-lease")
    try:
        server = _ServerView(endpoint, path_root, str_project, str_user)
        h = _login(server)
        js_task_restart = _task_response(server, h, str_task).json()
        for str_field in ("state", "worker_id", "attempts", "lease_expires_ms",
                          "server_now_ms"):
            assert js_task_restart.get(str_field) == js_claimed.get(str_field), (
                str_field, js_task_restart.get(str_field), js_claimed.get(str_field))

        res_early = _claim_as(server, h, "late-worker", _capabilities(seed))
        assert res_early.status_code == 204, (res_early.status_code, res_early.text)
        assert _task_response(server, h, str_task).json() == js_task_restart, (
            "早期 204 不得改写已持久化的租约或 attempts")
    finally:
        terminate(proc)


def test_complete_before_commit_crash(tmp_path: Path) -> None:
    """complete 在提交前崩溃：重启仍 RUNNING、无结果字段；同一回报首次成功。"""

    path_root = tmp_path / "root"
    path_root.mkdir()
    str_project, str_user = _bootstrap(path_root, "qc-precommit-complete")

    proc, endpoint = _start(path_root, "qc-precommit-complete-seed")
    try:
        _assert_failpoints_enabled(endpoint)
        server = _ServerView(endpoint, path_root, str_project, str_user)
        h = _login(server)
        seed = _seed_ready_to_submit(server, h)
        res_submit = _submit(server, h, seed,
                             f"qc-precommit-complete-seed-{uuid.uuid4().hex}")
        assert res_submit.status_code == 201, res_submit.text
        str_task = res_submit.json()["workflow"]["task_id"]

        res_claim = _claim(server, h, seed)
        assert res_claim.status_code == 200, res_claim.text
        assert res_claim.json().get("state") == "RUNNING", res_claim.text
        js_task_running = _task_response(server, h, str_task).json()
        assert js_task_running.get("state") == "RUNNING", js_task_running
        js_flow_running = _flow_response(server, h, seed["package_id"]).json()
        assert js_flow_running.get("state") == "QC_RUNNING", js_flow_running

        _enable_lineage(server, h)
        (str_result_pkg, n_result_ver, js_qc_report,
         str_evidence_path, by_evidence) = _publish_qc_result_package(
            server, h, seed, js_task_running, js_flow_running)
        str_qc_digest = _jcs_sha256(js_qc_report)
        # 血缘关闭时序的前置：业务尚未提交时，platform_qc 根实体不存在。
        assert _trace_qc(server, h, str_result_pkg, n_result_ver,
                         str_qc_digest).status_code == 404, "完成前不应存在 platform_qc 事实"
        js_complete_body = {"worker_id": k_worker_id,
                            "result_package_id": str_result_pkg,
                            "result_version": n_result_ver,
                            "converter_version": flow_helpers.k_converter_version}
        js_task_t0 = _task_response(server, h, str_task).json()
        js_flow_t0 = _flow_response(server, h, seed["package_id"]).json()
        for str_field in ("quality_result", "completed_at", "result_package_id",
                          "result_version"):
            assert str_field not in js_task_t0, f"崩溃前任务不应带 {str_field}"
    finally:
        terminate(proc)

    # 注入进程：真实完成回报在 commit 前崩溃。
    proc, endpoint = _start(path_root, "qc-precommit-complete-armed",
                            map_extra_env={"STORAGE_FAILPOINT": k_pointComplete})
    try:
        server = _ServerView(endpoint, path_root, str_project, str_user)
        h = _login(server)
        with pytest.raises(requests.exceptions.RequestException):
            requests.post(f"{server.endpoint}/v1/conversions/{str_task}/complete",
                          headers=h, json=js_complete_body, timeout=60)
        assert _wait_exit(proc) == k_nFailpointExit, (
            f"注入点 {k_pointComplete} 应让进程以 {k_nFailpointExit} 退出")
    finally:
        if proc.poll() is None:
            terminate(proc)

    # 重启：任务仍 RUNNING，无结果字段；flow 不变。
    proc, endpoint = _start(path_root, "qc-precommit-complete-recover")
    try:
        server = _ServerView(endpoint, path_root, str_project, str_user)
        h = _login(server)
        assert _task_response(server, h, str_task).json() == js_task_t0, (
            "提交前崩溃不得改动任务状态、attempts 或写入结果字段")
        assert _flow_response(server, h, seed["package_id"]).json() == js_flow_t0, (
            "提交前崩溃不得改动 flow")
        assert _trace_qc(server, h, str_result_pkg, n_result_ver,
                         str_qc_digest).status_code == 404, (
            "提交前崩溃不得投影 platform_qc 血缘事实（含补偿投影）")

        # ---- 同一完成回报首次正常成功 ----
        res_complete = requests.post(
            f"{server.endpoint}/v1/conversions/{str_task}/complete",
            headers=h, json=js_complete_body, timeout=60)
        assert res_complete.status_code == 200, res_complete.text
        js_task_t2 = _task_response(server, h, str_task).json()
        assert js_task_t2.get("state") == "SUCCEEDED", js_task_t2
        assert js_task_t2.get("result_package_id") == str_result_pkg, js_task_t2
        assert int(js_task_t2.get("result_version", 0)) == n_result_ver
        assert int(js_task_t2.get("attempts", 0)) == int(js_task_t0.get("attempts", 0)), (
            "完成回报不得再消耗 attempts")
        js_flow_t2 = _flow_response(server, h, seed["package_id"]).json()
        assert js_flow_t2.get("state") == "AWAITING_REVIEW", js_flow_t2

        # ---- 持久化 task 的 quality_result.qc_ref 必须与 flow/report/index 同源 ----
        js_qc_ref_task = (js_task_t2.get("quality_result") or {}).get("qc_ref") or {}
        js_qc_ref_flow = js_flow_t2.get("qc_ref") or {}
        assert js_qc_ref_task == js_qc_ref_flow, "task/flow qc_ref 不一致"
        assert js_qc_ref_flow.get("package_id") == str_result_pkg, js_qc_ref_flow
        assert int(js_qc_ref_flow.get("version", 0)) == n_result_ver, js_qc_ref_flow

        js_info = _get_json(server, h,
                            f"/v1/packages/{str_result_pkg}/versions/{n_result_ver}")
        js_report_entry = _manifest_entry(js_info, "qc/episodes/000000.json")
        js_index_entry = _manifest_entry(js_info, "qc/index.json")
        js_evidence_entry = _manifest_entry(js_info, str_evidence_path)
        by_report = _get_bytes(server, h, js_report_entry["blob_id"])
        by_index = _get_bytes(server, h, js_index_entry["blob_id"])
        by_evidence_read = _get_bytes(server, h, js_evidence_entry["blob_id"])
        for js_entry, by_body in ((js_report_entry, by_report),
                                  (js_index_entry, by_index),
                                  (js_evidence_entry, by_evidence_read)):
            assert len(by_body) == int(js_entry["size"]), js_entry
            assert hashlib.sha256(by_body).hexdigest() == js_entry["sha256"], js_entry
        assert by_evidence_read == by_evidence, "证据正文与发布字节不一致"

        js_report = json.loads(by_report)
        js_index = json.loads(by_index)
        assert js_qc_ref_flow.get("report_blob_id") == js_report_entry["blob_id"]
        assert js_qc_ref_flow.get("report_sha256") == js_report_entry["sha256"]
        assert js_index["source"]["package_id"] == seed["package_id"]
        assert int(js_index["source"]["version"]) == int(js_task_t2["source_version"])
        assert js_index["source"]["manifest_digest"] == \
            js_task_t2["parameters"]["derived_digest"]
        assert js_index["episodes"][0]["annotation_digest"] == \
            js_flow_t2["annotation_digest"]
        assert js_index["episodes"][0]["decision"] == js_flow_t2["machine_decision"]
        assert js_report["identity"]["task_id"] == str_task
        assert js_report["identity"]["submission_id"] == \
            js_task_t2["parameters"]["submission_id"]
        assert int(js_report["identity"]["round"]) == int(js_flow_t2["round"])
        assert int(js_report["identity"]["generation"]) == int(js_flow_t2["generation"])
        assert int(js_report["inputs"]["annotation"]["version"]) == \
            int(js_flow_t2["annotation_version"])
        assert js_report["inputs"]["annotation"]["digest"] == \
            js_flow_t2["annotation_digest"]
        assert js_report["configuration"]["config_id"] == seed["config_id"]
        assert js_report["configuration"]["config_digest"] == seed["config_digest"]
        assert js_report["configuration"]["mode"] == seed["config"]["mode"]
        assert js_report["evidence_index"], "本用例必须发布非空证据索引"
        assert js_report["evidence_index"][0]["path"] == str_evidence_path
        assert js_report["evidence_index"][0]["sha256"] == js_evidence_entry["sha256"]
        assert int(js_report["evidence_index"][0]["size"]) == int(js_evidence_entry["size"])

        # ---- 引用保护：活动 flow 引用的结果版本不可删除，且失败不改状态 ----
        js_task_before_delete = _task_response(server, h, str_task).json()
        js_flow_before_delete = _flow_response(server, h, seed["package_id"]).json()
        res_delete = requests.delete(
            f"{server.endpoint}/v1/packages/{str_result_pkg}/versions/{n_result_ver}",
            headers=flow_helpers.write_headers(h), timeout=30)
        assert res_delete.status_code == 409, (res_delete.status_code, res_delete.text)
        assert res_delete.json().get("error", {}).get("code") == \
            "referenced_by_quality_flow", res_delete.text[:500]
        assert _task_response(server, h, str_task).json() == js_task_before_delete
        assert _flow_response(server, h, seed["package_id"]).json() == js_flow_before_delete
        assert _get_bytes(server, h, js_evidence_entry["blob_id"]) == by_evidence, (
            "删除被引用版本被拒后，证据正文必须仍可读")

        # ---- 血缘补偿在 transition apply 之后：成功后 platform_qc 根实体可 trace ----
        res_trace = _trace_qc(server, h, str_result_pkg, n_result_ver, str_qc_digest)
        assert res_trace.status_code == 200, (res_trace.status_code, res_trace.text[:800])
        js_trace = res_trace.json()
        js_expected_qc_ref = {"kind": "qc", "id": str_result_pkg,
                              "version": n_result_ver, "episode_index": 0,
                              "digest": str_qc_digest}
        js_expected_annotation_ref = {
            "kind": "annotation", "id": seed["package_id"],
            "version": int(js_flow_t2["annotation_version"]), "episode_index": 0,
            "digest": js_flow_t2["annotation_digest"],
        }
        js_nodes_by_id = {js_node["node_id"]: js_node.get("ref", {})
                          for js_node in js_trace.get("nodes", [])}
        v_refs = list(js_nodes_by_id.values())
        assert js_expected_qc_ref in v_refs, js_trace
        assert js_expected_annotation_ref in v_refs, js_trace
        v_checked_by = [js_edge for js_edge in js_trace.get("edges", [])
                        if js_edge.get("type") == "checked_by"]
        assert len(v_checked_by) == 1, js_trace
        js_edge = v_checked_by[0]
        assert js_nodes_by_id.get(js_edge["from_node_id"]) == \
            js_expected_annotation_ref, js_trace
        assert js_nodes_by_id.get(js_edge["to_node_id"]) == \
            js_expected_qc_ref, js_trace
        # trace 报告的 gaps 是项目级全局集合，可能来自与本次 QC 无关的包事实；
        # 这里只以本 QC 根节点 + 唯一 checked_by 边证明正确集号/摘要/关系。
        # 根引用摘要来自完整报告对象 JCS，不是报告字节摘要；报告引用此前已与清单
        # report_blob_id/report_sha256 对齐。
        assert js_expected_qc_ref["digest"] == _jcs_sha256(js_qc_report)
        assert js_flow_t2["qc_ref"]["report_sha256"] != js_expected_qc_ref["digest"]
    finally:
        terminate(proc)


def test_non_qc_conversion_does_not_hit_scoped_failpoints(tmp_path: Path) -> None:
    """普通（非 QC）转换任务在 scoped claim/complete 注入环境下不退出。"""

    path_root = tmp_path / "root"
    path_root.mkdir()
    str_project, str_user = _bootstrap(path_root, "qc-precommit-nonqc")

    proc, endpoint = _start(path_root, "qc-precommit-nonqc-seed")
    try:
        _assert_failpoints_enabled(endpoint)
        server = _ServerView(endpoint, path_root, str_project, str_user)
        h = _login(server)
        seed = _seed_conversion_task(server, h)
    finally:
        terminate(proc)

    proc, endpoint = _start(path_root, "qc-precommit-nonqc-claim",
                            map_extra_env={"STORAGE_FAILPOINT": k_pointClaim})
    try:
        server = _ServerView(endpoint, path_root, str_project, str_user)
        h = _login(server)
        res_claim = _claim_as(server, h, "ordinary-worker")
        assert res_claim.status_code == 200, res_claim.text
        assert res_claim.json().get("state") == "RUNNING", res_claim.text
        assert proc.poll() is None, "普通转换 claim 不应命中 QC scoped failpoint"
    finally:
        terminate(proc)

    proc, endpoint = _start(path_root, "qc-precommit-nonqc-complete",
                            map_extra_env={"STORAGE_FAILPOINT": k_pointComplete})
    try:
        server = _ServerView(endpoint, path_root, str_project, str_user)
        h = _login(server)
        res_complete = _complete(server, h, seed["task_id"], "ordinary-worker",
                                 seed["preview_package_id"], seed["preview_version"],
                                 "test")
        assert res_complete.status_code == 200, res_complete.text
        assert proc.poll() is None, "普通转换 complete 不应命中 QC scoped failpoint"
        js_task = _get_json(server, h, f"/v1/conversions/{seed['task_id']}")
        assert js_task.get("state") == "SUCCEEDED", js_task
    finally:
        terminate(proc)


def test_legacy_workflow_round_task_does_not_hit_claim_failpoint(tmp_path: Path) -> None:
    """带 workflow_round 的旧版 QC 任务顶层没有 quality_mode，不得命中新 scoped hook。"""

    path_root = tmp_path / "root"
    path_root.mkdir()
    str_project, str_user = _bootstrap(path_root, "qc-precommit-legacy")

    proc, endpoint = _start(path_root, "qc-precommit-legacy-seed")
    try:
        _assert_failpoints_enabled(endpoint)
        server = _ServerView(endpoint, path_root, str_project, str_user)
        h = _login(server)
        seed = _seed_legacy_workflow_task(server, h)
    finally:
        terminate(proc)

    proc, endpoint = _start(path_root, "qc-precommit-legacy-claim",
                            map_extra_env={"STORAGE_FAILPOINT": k_pointClaim})
    try:
        server = _ServerView(endpoint, path_root, str_project, str_user)
        h = _login(server)
        res_claim = _claim_as(server, h, "legacy-worker")
        assert res_claim.status_code == 200, res_claim.text
        assert res_claim.json().get("state") == "RUNNING", res_claim.text
        assert proc.poll() is None, "旧版 workflow_round 任务不应命中新版 QC hook"
        js_task = _get_json(server, h, f"/v1/conversions/{seed['task_id']}")
        assert js_task.get("state") == "RUNNING", js_task
        assert "quality_mode" not in js_task, js_task
    finally:
        terminate(proc)
