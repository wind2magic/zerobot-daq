"""T23：公开 HTTP 提交/领取/完成在“已提交但客户端丢响应 + 进程重启”后的收敛。

单节点真实 loopback：
1. 新版标注 submit 经一次性转发器提交成功（上游 201 完整读走），客户端零字节；
   SIGKILL 自有进程、同根重启；同 key+同 body 重放必须字节级返回首响应，且只产生
   一个版本/轮次/任务并保留冻结输入与配置；同 key 异 body 必须 409。
2. 转换 claim 是非幂等公开接口：首个 claim 200 丢响应；重启后租约未到期时另一
   Worker 只得 204、attempts 仍为 1；租约到期重排后同一任务 attempts+1、换新租约，
   不生成重复任务。
3. 转换 complete 200 丢响应；重启后任务 SUCCEEDED、当前 flow 为 AWAITING_REVIEW，
   task/flow qc_ref、报告、索引与非空证据附件逐项一致；被活动 flow 引用的结果版本
   删除必须 409 referenced_by_quality_flow 且 flow/task/证据不变；再次完成得 409，
   flow/task/history 不变。

只操作自有进程与隔离根；证据不写 headers/token。真实 Worker LOST 读回由 f4bc590
单独覆盖。
"""

from __future__ import annotations

import hashlib
import json
import time
import types
import uuid
from pathlib import Path

import requests

import qc_multimodal_flow as multimodal
import sp_server
from test_quality_recheck_failover import (
    _OneShotForwarder, _build_raw_request, _post_raw_direct,
    _send_expect_no_response,
)

k_password = "t23-task-response-pw-01"
k_admin = "t23-task-response-admin"
k_cluster_id = "t23-task-response-loss"
k_lease_seconds = 15
k_max_attempts = 3


def _view(str_endpoint: str, path_root: Path, str_project: str):
    return types.SimpleNamespace(endpoint=str_endpoint, root=Path(path_root),
                                 project=str_project)


def _get_json(server, str_path: str, headers: dict, n_expected: int = 200) -> dict:
    res = requests.get(f"{server.endpoint}{str_path}", headers=headers, timeout=30)
    assert res.status_code == n_expected, (str_path, res.status_code, res.text[:400])
    return res.json()


def _get_bytes(server, str_blob: str, headers: dict) -> bytes:
    res = requests.get(f"{server.endpoint}/v1/blobs/{str_blob}", headers=headers,
                       timeout=60)
    assert res.status_code == 200, (str_blob, res.status_code)
    return res.content


def _entry(js_info: dict, str_path: str) -> dict:
    for js_entry in (js_info.get("manifest") or {}).get("entries", []):
        if js_entry.get("path") == str_path:
            return js_entry
    raise AssertionError(f"版本缺少清单条目：{str_path}")


def _assert_annotation_manifest(server, headers: dict, str_package: str,
                                js_flow: dict, js_task: dict, str_config_id: str,
                                str_config_digest: str, js_config: dict) -> dict:
    """submit 的 annotation 条目/Blob 正文与 flow/task 冻结引用逐项一致。"""

    n_version = int(js_flow["annotation_version"])
    js_info = _get_json(server, f"/v1/packages/{str_package}/versions/{n_version}",
                        headers)
    js_entry = _entry(js_info, "annotations/lerobot_events/v2/episode-000000.jsonl")
    if js_flow.get("annotation_path"):
        assert js_entry["path"] == js_flow["annotation_path"], js_entry
    assert int(js_entry.get("size", 0)) > 0, js_entry
    by_body = _get_bytes(server, js_entry["blob_id"], headers)
    assert len(by_body) == int(js_entry["size"]), js_entry
    str_sha = hashlib.sha256(by_body).hexdigest()
    assert str_sha == js_entry["sha256"], "annotation Blob 摘要与清单不符"
    assert str_sha == js_flow["annotation_digest"]
    v_lines = [str_line for str_line in by_body.decode("utf-8").splitlines()
               if str_line.strip()]
    assert v_lines
    for str_line in v_lines:
        json.loads(str_line)

    js_params = js_task.get("parameters") or {}
    assert js_task["source_package_id"] == str_package
    assert int(js_task["source_version"]) == n_version
    assert js_params.get("annotation_digest") == str_sha
    assert int(js_params.get("derived_version", 0)) == n_version
    assert js_params.get("derived_digest") == js_info["manifest_digest"]
    assert js_task.get("quality_mode") == js_config["mode"], js_task
    assert js_task.get("quality_config_id") == str_config_id, js_task
    assert js_task.get("quality_config_digest") == str_config_digest, js_task
    assert js_flow.get("quality_mode") == js_config["mode"], js_flow
    assert js_flow.get("quality_config_id") == str_config_id, js_flow
    assert js_flow.get("quality_config_digest") == str_config_digest, js_flow
    return js_info


def _launch(path_root: Path, path_bin: Path, path_log: Path):
    return sp_server.launch_distributed_server(
        path_root,
        map_extra_env={
            "CLUSTER_ID": k_cluster_id,
            "CONVERSION_LEASE_SECONDS": str(k_lease_seconds),
            "CONVERSION_MAX_ATTEMPTS": str(k_max_attempts),
            "EXPIRE_SWEEP_SECONDS": "1",
            "WEB_LOGIN_RATE_LIMIT": "1000/min",
            "LOG_PATH": str(path_log),
        },
        path_bin=path_bin, str_log_tag=path_log.stem)


def _kill_and_restart(proc, path_root: Path, path_bin: Path, path_log: Path):
    """只杀本用例持有的进程；同根、同 NODE_ID/CLUSTER_ID 重启。"""
    if proc is not None and proc.poll() is None:
        proc.kill()
    if proc is not None:
        try:
            proc.wait(timeout=15)
        except Exception:  # noqa: BLE001 - 已尝试 kill，后续以新进程就绪为准
            pass
    return _launch(path_root, path_bin, path_log)


def _lose_response(n_port: int, str_path: str, by_request: bytes,
                   n_status: int) -> _OneShotForwarder:
    forwarder = _OneShotForwarder("127.0.0.1", n_port, str_path)
    forwarder.start()
    try:
        _send_expect_no_response(forwarder.m_n_port, by_request)
        forwarder.wait()
    finally:
        forwarder.close()
    assert forwarder.error is None, str(forwarder.error)
    assert forwarder.n_requests == 1, forwarder.n_requests
    assert forwarder.request == by_request, "转发器收到的请求字节被改写"
    assert forwarder.oracle_status == n_status, (
        forwarder.oracle_status, forwarder.oracle_body[:400] if forwarder.oracle_body else b"")
    assert forwarder.oracle_body is not None
    return forwarder


def _qc_capabilities(js_config: dict) -> dict:
    return {
        "converters": [{"name": "lerobot-event-qc",
                        "version": multimodal.k_converter_version}],
        "modes": [multimodal.k_mode if hasattr(multimodal, "k_mode")
                  else "annotated_multimodal_v1"],
        "report_schema_versions": ["2"],
        "qc_rule_versions": [js_config["rules_version"]],
        "extractor_versions": [js_config["extractor_version"]],
        "config_contract_versions": [js_config.get("config_contract_version", "0")],
    }


def _publish_qc_result(server, headers: dict, js_task: dict, js_flow: dict,
                       str_config_id: str, str_config_digest: str,
                       js_config: dict) -> tuple[str, int, dict, str, bytes]:
    """只在完成请求前发布结果包；完成动作本身由用例经转发器发送。"""
    from sp_client.client import StorageClient
    from sp_client.manifest import build_manifest

    str_source = js_task["source_package_id"]
    n_source_version = int(js_task["source_version"])
    with StorageClient(server.endpoint, headers["Authorization"].split(" ", 1)[1],
                       str_project=server.project) as client:
        info = client.get_version(str_source, n_source_version)
        js_source_version = {"package_id": str_source, "version": n_source_version,
                             "manifest_digest": info.opt_manifest_digest}
        js_index, js_report = multimodal.build_qc_report(
            js_task, js_source_version, js_flow, str_config_id, str_config_digest,
            js_config)
        str_raw_path = info.opt_manifest["entries"][0]["path"]
        str_evidence_path = "qc/evidence/000000/evidence-1.txt"
        by_evidence = b"t23 response-loss evidence frame 0\n"
        # lineage_adapters 的 platform_qc 适配器从报告顶层读 episode_index；schema=2
        # Worker 报告把它放在 identity。补同一事实不改变服务端 schema=2 校验口径。
        js_report["episode_index"] = 0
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
                "package_id": js_task["source_package_id"],
                "version": js_task["source_version"],
                "path": str_raw_path,
                "range_us": [100000, 200000],
                "manifest_digest": js_source_version["manifest_digest"],
            }],
            "config_digest": str_config_digest,
            "extractor_version": js_config["extractor_version"],
        }]
        path_tmp = server.root / f"t23-result-{uuid.uuid4().hex}"
        path_tmp.mkdir(parents=True, exist_ok=True)
        arr_entries = [{"path": str_raw_path, "role": "raw",
                        "blob_id": info.opt_manifest["entries"][0]["blob_id"]}]
        for str_path, by_value in (("qc/index.json",
                                    json.dumps(js_index).encode("utf-8")),
                                   ("qc/episodes/000000.json",
                                    json.dumps(js_report).encode("utf-8")),
                                   (str_evidence_path, by_evidence)):
            path_file = path_tmp / Path(str_path).name
            path_file.write_bytes(by_value)
            blob = client.upload_file(path_file)
            arr_entries.append({"path": str_path, "role": "auxiliary",
                                "blob_id": blob.str_blob_id})
        pkg = client.create_package()
        ver = client.create_version(
            pkg.str_package_id, 0,
            opt_source={"package_id": str_source, "version": n_source_version})
        manifest = build_manifest(
            arr_entries,
            opt_tags={"converted_by": f"lerobot-event-qc@{multimodal.k_converter_version}",
                      "source_task": js_task["task_id"]})
        result = client.set_manifest(pkg.str_package_id, ver.n_version, manifest)
        client.publish_version(pkg.str_package_id, ver.n_version,
                               result.str_manifest_digest)
    return pkg.str_package_id, ver.n_version, js_report, str_evidence_path, by_evidence


def _delete_qc_version(server, headers: dict, str_package: str, n_version: int) -> None:
    res = requests.delete(
        f"{server.endpoint}/v1/packages/{str_package}/versions/{n_version}",
        headers={**headers, "Idempotency-Key": f"t23-delete-{uuid.uuid4().hex}"},
        timeout=30)
    assert res.status_code == 409, (res.status_code, res.text[:500])
    assert res.json().get("error", {}).get("code") == "referenced_by_quality_flow", \
        res.text[:500]


def _wait_task(server, headers: dict, str_task: str, fn_ok, n_timeout: float = 40.0) -> dict:
    deadline = time.monotonic() + n_timeout
    js_last: dict = {}
    while time.monotonic() < deadline:
        js_last = _get_json(server, f"/v1/conversions/{str_task}", headers)
        if fn_ok(js_last):
            return js_last
        time.sleep(0.5)
    raise AssertionError(f"任务未在 {n_timeout}s 内达到预期：{json.dumps(js_last)[:800]}")


def test_quality_task_response_loss_restart(tmp_path):
    path_bin = sp_server.server_bin()
    path_root = tmp_path / "node"
    path_root.mkdir(parents=True)
    str_project = sp_server.bootstrap_project("quality-task-response", path_root)
    sp_server.bootstrap_user(k_admin, k_password, [(str_project, True)], path_root,
                             b_admin=True)
    path_log = tmp_path / "server-0.log"
    proc, str_endpoint = _launch(path_root, path_bin, path_log)
    server = _view(str_endpoint, path_root, str_project)
    try:
        headers = multimodal.login(server, k_admin, k_password)
        headers["X-Project-ID"] = str_project

        js_cap = multimodal.capability(server, headers)
        assert js_cap.get("quality_mode") is None, js_cap
        if not js_cap.get("enabled"):
            res = requests.post(f"{server.endpoint}/v1/admin/features/quality-workflow",
                                headers=multimodal.write_headers(headers), json={},
                                timeout=30)
            assert res.status_code == 200, res.text
        js_config = multimodal.project_config()
        js_record = multimodal.create_project_config(server, headers, js_config)
        multimodal.activate(server, headers, js_record)
        str_label = multimodal.patch_labels(server, headers)

        str_source, n_source_version, _ = multimodal.publish_source_package(server, headers)
        str_preview, n_preview = multimodal.publish_preview_package(
            server, headers, str_source, n_source_version)
        str_prep = multimodal.prepare_annotation(server, headers, str_source,
                                                 n_source_version)
        multimodal.complete_preview_task(server, headers, str_prep, str_preview, n_preview)

        # ---- 1) modern annotation submit：201 丢失，重启后同 key/body 字节级重放 ----
        res_claim = requests.post(
            f"{server.endpoint}/v1/packages/{str_source}/annotation/episodes/0/claim",
            headers=headers, json={"purpose": "annotation"}, timeout=30)
        assert res_claim.status_code == 201, res_claim.text
        js_claim = res_claim.json()
        res_draft = requests.put(
            f"{server.endpoint}/v1/packages/{str_source}/annotation/episodes/0/draft",
            headers=headers, timeout=30,
            json={"lease_token": js_claim["lease_token"],
                  "expected_revision": js_claim["draft_revision"],
                  "events": [{"event_id": "e1", "kind": "interval",
                              "label_id": str_label, "start_us": 100000,
                              "end_us": 900000}],
                  "episode": {"ontology_version": "event_v2.0", "outcome": "success",
                              "instruction": {"text": "抓住杯子", "lang": "zh",
                                              "source": "annotator"}}})
        assert res_draft.status_code == 200, res_draft.text
        js_draft = res_draft.json()
        js_submit = {"lease_token": js_claim["lease_token"],
                     "draft_revision": js_draft["draft_revision"],
                     "base_episode_published_version":
                         js_claim["episode_published_version"]}
        str_submit_path = f"/v1/packages/{str_source}/annotation/episodes/0/submit"
        str_submit_key = f"t23-submit-{uuid.uuid4().hex}"
        by_submit = _build_raw_request(
            str_submit_path, f"127.0.0.1:{server.endpoint.rsplit(':', 1)[1]}",
            headers["Authorization"], str_submit_key, js_submit)
        lost_submit = _lose_response(
            int(server.endpoint.rsplit(":", 1)[1]), str_submit_path, by_submit, 201)
        js_flow_submitted = multimodal.flow(server, headers, str_source)
        assert js_flow_submitted["state"] == "QC_QUEUED", js_flow_submitted
        str_task = js_flow_submitted["task_id"]
        js_task_submitted = _get_json(
            server, f"/v1/conversions/{str_task}", headers)
        js_annotation_info_t2 = _assert_annotation_manifest(
            server, headers, str_source, js_flow_submitted, js_task_submitted,
            js_record["config_id"], js_record["config_digest"], js_config)
        js_submit_identity = {
            "task_id": str_task,
            "annotation_version": js_flow_submitted["annotation_version"],
            "round": js_flow_submitted["round"],
            "generation": js_flow_submitted["generation"],
            "config_id": js_flow_submitted["quality_config_id"],
            "config_digest": js_flow_submitted["quality_config_digest"],
            "annotation_digest": js_flow_submitted["annotation_digest"],
            "task_parameters": js_task_submitted.get("parameters"),
        }
        proc, str_endpoint = _kill_and_restart(proc, path_root, path_bin,
                                               tmp_path / "server-1.log")
        server = _view(str_endpoint, path_root, str_project)
        n_status, by_submit_replay = _post_raw_direct(
            int(server.endpoint.rsplit(":", 1)[1]), by_submit)
        assert n_status == 201, (n_status, by_submit_replay[:400])
        assert by_submit_replay == lost_submit.oracle_body, "submit 重放响应不是首次原文"
        js_flow_after_submit = multimodal.flow(server, headers, str_source)
        js_task_after_submit = _get_json(server, f"/v1/conversions/{str_task}", headers)
        assert js_task_after_submit == js_task_submitted, "submit 重放改写了任务"
        assert {
            "task_id": js_flow_after_submit["task_id"],
            "annotation_version": js_flow_after_submit["annotation_version"],
            "round": js_flow_after_submit["round"],
            "generation": js_flow_after_submit["generation"],
            "config_id": js_flow_after_submit["quality_config_id"],
            "config_digest": js_flow_after_submit["quality_config_digest"],
            "annotation_digest": js_flow_after_submit["annotation_digest"],
            "task_parameters": js_task_after_submit.get("parameters"),
        } == js_submit_identity, "submit 重放改变了版本/轮次/任务或冻结身份"
        assert _assert_annotation_manifest(
            server, headers, str_source, js_flow_after_submit, js_task_after_submit,
            js_record["config_id"], js_record["config_digest"], js_config) == \
            js_annotation_info_t2, "submit 重放改写了 annotation Manifest 或引用"

        # 同 key 异 body：在幂等指纹处拒绝；不得改写任务/流转。
        js_diff_submit = {**js_submit,
                          "review": {"decision": "ADJUST",
                                     "reason": "t23 differing submit body"}}
        by_diff_submit = _build_raw_request(
            str_submit_path, f"127.0.0.1:{server.endpoint.rsplit(':', 1)[1]}",
            headers["Authorization"], str_submit_key, js_diff_submit)
        n_status, by_diff_body = _post_raw_direct(
            int(server.endpoint.rsplit(":", 1)[1]), by_diff_submit)
        assert n_status == 409, (n_status, by_diff_body[:400])
        assert json.loads(by_diff_body).get("error", {}).get("code") == \
            "idempotency_conflict", by_diff_body[:400]
        assert multimodal.flow(server, headers, str_source) == js_flow_after_submit
        assert _get_json(server, f"/v1/conversions/{str_task}", headers) == \
            js_task_after_submit

        # ---- 2) conversion claim：200 丢失，租约未到期 204，到期后同一任务 attempts+1 ----
        js_caps = _qc_capabilities(js_config)
        str_claim_path = "/v1/conversions/claim"
        js_claim_body = {"worker_id": "t23-claim-lost", "capabilities": js_caps}
        by_claim = _build_raw_request(
            str_claim_path, f"127.0.0.1:{server.endpoint.rsplit(':', 1)[1]}",
            headers["Authorization"], f"t23-claim-{uuid.uuid4().hex}", js_claim_body)
        lost_claim = _lose_response(
            int(server.endpoint.rsplit(":", 1)[1]), str_claim_path, by_claim, 200)
        js_claim_oracle = json.loads(lost_claim.oracle_body)
        assert js_claim_oracle["task_id"] == str_task, js_claim_oracle
        i64_first_lease = int(js_claim_oracle["lease_expires_ms"])
        assert i64_first_lease > int(js_claim_oracle["server_now_ms"]), js_claim_oracle
        proc, str_endpoint = _kill_and_restart(proc, path_root, path_bin,
                                               tmp_path / "server-2.log")
        server = _view(str_endpoint, path_root, str_project)

        res_early = requests.post(f"{server.endpoint}/v1/conversions/claim",
                                  headers=headers, timeout=30,
                                  json={"worker_id": "t23-claim-early",
                                        "capabilities": js_caps})
        assert res_early.status_code == 204, (res_early.status_code, res_early.text)
        js_task_running = _get_json(server, f"/v1/conversions/{str_task}", headers)
        assert js_task_running["state"] == "RUNNING", js_task_running
        assert int(js_task_running["attempts"]) == 1, js_task_running
        assert js_task_running["worker_id"] == "t23-claim-lost", js_task_running

        js_task_requeued = _wait_task(
            server, headers, str_task,
            lambda js: js.get("state") == "QUEUED", n_timeout=k_lease_seconds + 30)
        assert int(js_task_requeued["attempts"]) == 1, js_task_requeued
        res_second = requests.post(f"{server.endpoint}/v1/conversions/claim",
                                   headers=headers, timeout=30,
                                   json={"worker_id": "t23-claim-second",
                                         "capabilities": js_caps})
        assert res_second.status_code == 200, (res_second.status_code, res_second.text)
        js_claim_second = res_second.json()
        assert js_claim_second["task_id"] == str_task, js_claim_second
        assert int(js_claim_second["attempts"]) == 2, js_claim_second
        assert js_claim_second["worker_id"] == "t23-claim-second", js_claim_second
        assert int(js_claim_second["lease_expires_ms"]) > i64_first_lease, js_claim_second
        assert int(js_claim_second["lease_expires_ms"]) > \
            int(js_claim_second["server_now_ms"]), js_claim_second
        js_tasks = requests.get(
            f"{server.endpoint}/v1/conversions", headers=headers,
            params={"package_id": str_source}, timeout=30).json()
        assert sum(1 for js in js_tasks.get("items", [])
                   if js.get("task_id") == str_task) == 1, js_tasks

        # ---- 3) conversion complete：200 丢失，重启后 SUCCEEDED + 当前 AWAITING_REVIEW ----
        js_task_ready = _get_json(server, f"/v1/conversions/{str_task}", headers)
        js_flow_ready = multimodal.flow(server, headers, str_source)
        assert js_task_ready["state"] == "RUNNING", js_task_ready
        assert js_flow_ready["state"] == "QC_RUNNING", js_flow_ready
        (str_qc_pkg, n_qc_ver, js_qc_report,
         str_evidence_path, by_evidence) = _publish_qc_result(
            server, headers, js_task_ready, js_flow_ready,
            js_record["config_id"], js_record["config_digest"], js_config)
        js_complete = {"worker_id": "t23-claim-second",
                       "result_package_id": str_qc_pkg,
                       "result_version": n_qc_ver,
                       "converter_version": multimodal.k_converter_version}
        str_complete_path = f"/v1/conversions/{str_task}/complete"
        str_complete_key = f"t23-complete-{uuid.uuid4().hex}"
        by_complete = _build_raw_request(
            str_complete_path, f"127.0.0.1:{server.endpoint.rsplit(':', 1)[1]}",
            headers["Authorization"], str_complete_key, js_complete)
        lost_complete = _lose_response(
            int(server.endpoint.rsplit(":", 1)[1]), str_complete_path,
            by_complete, 200)
        js_complete_oracle = json.loads(lost_complete.oracle_body)
        proc, str_endpoint = _kill_and_restart(proc, path_root, path_bin,
                                               tmp_path / "server-3.log")
        server = _view(str_endpoint, path_root, str_project)

        # complete 不是可重放接口：重启后必须直接读回已持久化的终态，且与首次
        # 上游 200 正文的关键字段一致；再次 complete 只能得到 409。
        js_task_done = _wait_task(
            server, headers, str_task,
            lambda js: js.get("state") == "SUCCEEDED", n_timeout=30)
        js_flow_done = multimodal.flow(server, headers, str_source)
        assert js_flow_done["state"] == "AWAITING_REVIEW", js_flow_done
        assert js_task_done["state"] == js_complete_oracle["state"] == "SUCCEEDED"
        assert js_task_done["result_package_id"] == str_qc_pkg
        assert int(js_task_done["result_version"]) == n_qc_ver
        assert js_complete_oracle.get("result_package_id") == str_qc_pkg
        assert int(js_complete_oracle.get("result_version") or 0) == n_qc_ver
        for str_field in ("state", "progress", "result_package_id", "result_version",
                          "converter_version", "attempts", "worker_id"):
            assert js_task_done.get(str_field) == js_complete_oracle.get(str_field), \
                (str_field, js_task_done.get(str_field), js_complete_oracle.get(str_field))
        js_qc_ref = js_flow_done["qc_ref"]
        assert js_qc_ref["package_id"] == str_qc_pkg, js_qc_ref
        assert int(js_qc_ref["version"]) == n_qc_ver, js_qc_ref
        assert (js_task_done.get("quality_result") or {}).get("qc_ref") == js_qc_ref, \
            "persisted task quality_result.qc_ref 与 flow qc_ref 不一致"

        js_info = _get_json(
            server, f"/v1/packages/{str_qc_pkg}/versions/{n_qc_ver}", headers)
        js_report_entry = _entry(js_info, "qc/episodes/000000.json")
        js_index_entry = _entry(js_info, "qc/index.json")
        js_evidence_entry = _entry(js_info, str_evidence_path)
        by_report = _get_bytes(server, js_report_entry["blob_id"], headers)
        by_index = _get_bytes(server, js_index_entry["blob_id"], headers)
        by_evidence_read = _get_bytes(server, js_evidence_entry["blob_id"], headers)
        for js_entry, by_body in ((js_report_entry, by_report),
                                  (js_index_entry, by_index),
                                  (js_evidence_entry, by_evidence_read)):
            assert hashlib.sha256(by_body).hexdigest() == js_entry["sha256"], js_entry
            assert len(by_body) == int(js_entry["size"]), js_entry
        assert js_qc_ref["report_blob_id"] == js_report_entry["blob_id"]
        assert js_qc_ref["report_sha256"] == js_report_entry["sha256"]
        assert by_evidence_read == by_evidence, "证据正文与发布字节不一致"

        js_report = json.loads(by_report)
        js_index = json.loads(by_index)
        # 报告身份/输入/配置必须与提交时冻结的流转逐项一致，证明重启没有改写依据；
        # 引用由清单实际 blob 长度与摘要界定，不信任报告自述。
        assert js_report["identity"]["task_id"] == str_task
        assert js_report["identity"]["submission_id"] == \
            js_task_done["parameters"]["submission_id"]
        assert js_report["identity"]["round"] == js_flow_done["round"]
        assert js_report["identity"]["generation"] == js_flow_done["generation"]
        assert js_report["identity"]["attempt"] == js_task_done.get("quality_attempt")
        assert int(js_report["inputs"]["raw"]["version"]) == \
            int(js_task_done["source_version"])
        assert js_report["inputs"]["raw"]["digest"] == js_flow_done["raw_digest"]
        assert int(js_report["inputs"]["annotation"]["version"]) == \
            int(js_flow_done["annotation_version"])
        assert js_report["inputs"]["annotation"]["digest"] == \
            js_flow_done["annotation_digest"]
        assert js_report["configuration"]["config_id"] == \
            js_flow_done["quality_config_id"]
        assert js_report["configuration"]["config_digest"] == \
            js_flow_done["quality_config_digest"]
        assert js_report["configuration"]["mode"] == js_flow_done["quality_mode"]
        assert js_index["source"]["package_id"] == str_source
        assert int(js_index["source"]["version"]) == int(js_task_done["source_version"])
        assert js_index["source"]["manifest_digest"] == \
            js_task_done["parameters"]["derived_digest"]
        assert js_index["episodes"][0]["annotation_digest"] == \
            js_flow_done["annotation_digest"]
        assert js_index["episodes"][0]["decision"] == js_flow_done["machine_decision"]
        assert js_report["coverage"], js_report
        # 本用例发布非空证据：正文、摘要、大小与报告索引逐项核对。
        assert js_report.get("evidence_index"), "本用例必须发布非空证据索引"
        assert js_report["evidence_index"][0]["path"] == str_evidence_path
        assert js_report["evidence_index"][0]["sha256"] == js_evidence_entry["sha256"]
        assert int(js_report["evidence_index"][0]["size"]) == \
            int(js_evidence_entry["size"])
        assert js_report.get("issues") == []
        assert js_report.get("decision") == "PASS"

        # 活动 flow 引用的结果版本不可删除；失败后 flow/task/证据不变。
        js_task_before_delete = _get_json(
            server, f"/v1/conversions/{str_task}", headers)
        js_flow_before_delete = multimodal.flow(server, headers, str_source)
        _delete_qc_version(server, headers, str_qc_pkg, n_qc_ver)
        assert multimodal.flow(server, headers, str_source) == js_flow_before_delete
        assert _get_json(server, f"/v1/conversions/{str_task}", headers) == \
            js_task_before_delete
        assert _get_bytes(server, js_evidence_entry["blob_id"], headers) == by_evidence

        js_flow_before_repeat = multimodal.flow(server, headers, str_source)
        js_task_before_repeat = _get_json(
            server, f"/v1/conversions/{str_task}", headers)
        js_history_before_repeat = _get_json(
            server, f"/v1/quality/packages/{str_source}/episodes/0/history",
            headers)
        n_status, by_repeat_body = _post_raw_direct(
            int(server.endpoint.rsplit(":", 1)[1]), by_complete)
        assert n_status == 409, (n_status, by_repeat_body[:400])
        assert multimodal.flow(server, headers, str_source) == js_flow_before_repeat
        assert _get_json(server, f"/v1/conversions/{str_task}", headers) == \
            js_task_before_repeat
        assert _get_json(
            server, f"/v1/quality/packages/{str_source}/episodes/0/history",
            headers) == js_history_before_repeat
    finally:
        if proc is not None and proc.poll() is None:
            proc.kill()
        if proc is not None:
            try:
                proc.wait(timeout=15)
            except Exception:  # noqa: BLE001
                pass
