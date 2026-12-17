"""Public-API regressions for annotation QC rounds and immutable training delivery.

The files imitate converter output; these tests validate flow/provenance behavior,
not the accuracy of camera or action-quality rules on physical recordings.
"""
from __future__ import annotations

import hashlib
import json
import types
import uuid
from pathlib import Path

import pytest
import requests
import sp_server
from test_annotation_smoke import _publish_preview
from sp_client.client import StorageClient
from sp_client.manifest import build_manifest

sp_server.server_bin_or_skip()
k_password = "workflow-regression-password"


@pytest.fixture
def server(tmp_path_factory):
    path_root = tmp_path_factory.mktemp("quality-workflow")
    str_project = sp_server.bootstrap_project("quality-main", path_root)
    str_other = sp_server.bootstrap_project("quality-other", path_root)
    str_admin = sp_server.bootstrap_user("flow-admin", k_password, [(str_project, True)], path_root, b_admin=True)
    str_user = sp_server.bootstrap_user("flow-editor", k_password, [(str_project, True)], path_root)
    proc, str_endpoint = sp_server.launch_distributed_server(path_root, map_extra_env={"WEB_LOGIN_RATE_LIMIT_COUNT": "1000"})
    obj = types.SimpleNamespace(root=path_root, endpoint=str_endpoint, project=str_project, other=str_other, admin=str_admin, user=str_user, proc=proc)
    obj.headers = _login(obj, "flow-admin")
    _request(obj, "POST", "/v1/admin/features/quality-workflow", {})
    js_labels = _request(obj, "PUT", "/v1/annotation-labels", {"expected_revision": 0, "labels": [{"name": "抓住", "color": "#123456", "active": True}]}).json()
    obj.label = js_labels["labels"][0]["label_id"]
    try:
        yield obj
    finally:
        sp_server.terminate(obj.proc)


def _login(server, str_name):
    res = requests.post(server.endpoint + "/v1/auth/login", json={"username": str_name, "password": k_password, "client": "program"}, timeout=30)
    assert res.status_code == 200, res.text
    h = {"Authorization": "Bearer " + res.json()["session_token"], "X-Project-ID": server.project}
    res_select = requests.post(server.endpoint + "/v1/auth/project", headers=h, json={"project_id": server.project}, timeout=30)
    assert res_select.status_code == 200, res_select.text
    return h


def _request(server, str_method, str_path, js_body=None, h=None, n_expected=200, str_key=None):
    h_request = dict(h or server.headers)
    if str_method not in ("GET", "HEAD"):
        h_request["Idempotency-Key"] = str_key or uuid.uuid4().hex
    res = requests.request(str_method, server.endpoint + str_path, headers=h_request, json=js_body, timeout=60)
    assert res.status_code == n_expected, (str_method, str_path, res.status_code, res.text)
    return res


def _source(server, str_recording=None, b_al_episode_map=False, opt_raw_pin=None):
    """Publish a converted fixture.

    ``b_al_episode_map`` adds the ``provenance.episode_map`` array expected by
    active-learning recollection evidence while leaving the legacy top-level
    ``episode_map`` object untouched for existing callers.

    ``opt_raw_pin`` is an opt-in test hook: when supplied with the
    ``package_id``/``version``/``path``/``sha256`` of an already published raw
    capture artifact, the synthetic converter output binds to that exact raw
    package instead of creating its own. The default (``None``) path is byte
    for byte the previous behavior.
    """
    str_unique = uuid.uuid4().hex
    with StorageClient(server.endpoint, server.headers["Authorization"].split(" ", 1)[1], str_project=server.project) as client:
        path_tmp = server.root / str_unique
        path_tmp.mkdir()
        def upload(str_path, by_data):
            path_file = path_tmp / Path(str_path).name
            path_file.write_bytes(by_data)
            return client.upload_file(path_file).str_blob_id
        def publish(arr_entries, js_source=None, js_tags=None):
            pkg = client.create_package()
            ver = client.create_version(pkg.str_package_id, 0, opt_source=js_source)
            manifest = build_manifest(arr_entries, opt_tags=js_tags or {})
            result = client.set_manifest(pkg.str_package_id, ver.n_version, manifest)
            client.publish_version(pkg.str_package_id, ver.n_version, result.str_manifest_digest)
            return pkg.str_package_id, ver.n_version
        by_hdf5 = ("fake-recording-" + (str_recording or str_unique)).encode()
        if opt_raw_pin is None:
            str_raw, n_raw = publish([{"path": "episode_0.hdf5", "role": "raw", "blob_id": upload("episode_0.hdf5", by_hdf5)}])
            str_hdf5_digest = hashlib.sha256(by_hdf5).hexdigest()
            str_raw_path = "episode_0.hdf5"
        else:
            # Reuse the real capture publication pin; never copy its raw bytes.
            str_raw = opt_raw_pin["package_id"]
            n_raw = int(opt_raw_pin["version"])
            str_hdf5_digest = opt_raw_pin["sha256"]
            str_raw_path = opt_raw_pin.get("path", "episode_0.hdf5")
        js_info = {"codebase_version": "v3.0", "fps": 30, "features": {"observation.images.cam0": {"dtype": "video"}}}
        map_data = {"ds/meta/info.json": json.dumps(js_info).encode(), "ds/meta/episodes/chunk-000/file-000.parquet": b"episodes", "ds/data/chunk-000/file-000.parquet": b"data", "ds/videos/cam0/chunk-000/file-000.mp4": b"video"}
        arr_entries = [{"path": str_path, "role": "raw", "blob_id": upload(str_path, by_data)} for str_path, by_data in map_data.items()]
        js_provenance = {"hdf5_digest": str_hdf5_digest, "lerobot_digest": "1" * 64}
        if b_al_episode_map:
            js_provenance["episode_map"] = [{"episode_index": 0, "path": str_raw_path}]
        js_report = {"converter": {"name": "hdf5-to-lerobot-v3", "version": "test"}, "provenance": js_provenance, "episode_map": {str_raw_path: 0}}
        arr_entries += [{"path": "conversion/report.json", "role": "auxiliary", "blob_id": upload("report.json", json.dumps(js_report).encode())}, {"path": "control.json", "role": "auxiliary", "blob_id": upload("control.json", json.dumps({"mode": "teleop_only", "episode_index": 0}).encode())}]
        str_package, n_version = publish(arr_entries, {"package_id": str_raw, "version": n_raw}, {"converted_by": "hdf5-to-lerobot-v3@test"})
    js_prep = _request(server, "POST", f"/v1/packages/{str_package}/versions/{n_version}/annotation/prepare", {}, n_expected=202).json()
    str_preview, n_preview = _publish_preview(server, server.headers, str_package, n_version, "previews/episodes/000000/cam0.mp4")
    js_task = _request(server, "POST", "/v1/conversions/claim", {"worker_id": "flow-worker"}).json()
    assert js_task["task_id"] == js_prep["task_id"]
    _request(server, "POST", f"/v1/conversions/{js_task['task_id']}/complete", {"worker_id": "flow-worker", "result_package_id": str_preview, "result_version": n_preview, "converter_version": "test"})
    return str_package, n_version


def _flow(server, str_package):
    return _request(server, "GET", f"/v1/quality/packages/{str_package}/episodes/0").json()


def _action(server, str_package, str_action, js_more=None, h=None, n_expected=200):
    js_flow = _flow(server, str_package)
    js_body = {"expected_revision": js_flow["revision"], "round": js_flow["round"], "qc_ref": js_flow.get("qc_ref", {}), **(js_more or {})}
    return _request(server, "POST", f"/v1/quality/packages/{str_package}/episodes/0/actions/{str_action}", js_body, h=h, n_expected=n_expected).json()


def _submit(server, str_package, str_note="first", h=None):
    h = h or server.headers
    js_claim = _request(server, "POST", f"/v1/packages/{str_package}/annotation/episodes/0/claim", {"purpose": "annotation"}, h=h, n_expected=201).json()
    js_draft = _request(server, "PUT", f"/v1/packages/{str_package}/annotation/episodes/0/draft", {"lease_token": js_claim["lease_token"], "expected_revision": js_claim["draft_revision"], "events": [{"event_id": "one", "kind": "interval", "label_id": server.label, "start_us": 100000, "end_us": 900000, "note": str_note}], "episode": {"ontology_version": "event_v2.0", "outcome": "success", "instruction": {"text": "抓住杯子", "lang": "zh", "source": "annotator"}}}, h=h).json()
    if _flow(server, str_package)["state"] == "RETURNED":
        js_flow = _flow(server, str_package)
        _action(server, str_package, "rework", {"lease_token": js_claim["lease_token"], "rework": {"summary": "修改边界", "responses": [{"issue_id": js_issue["issue_id"], "response": "已经核对并修改"} for js_issue in js_flow["return_issues"]]}}, h=h)
    js_body = {"lease_token": js_claim["lease_token"], "draft_revision": js_draft["draft_revision"], "base_episode_published_version": js_claim["episode_published_version"]}
    str_key = uuid.uuid4().hex
    js_submitted = _request(server, "POST", f"/v1/packages/{str_package}/annotation/episodes/0/submit", js_body, h=h, n_expected=201, str_key=str_key).json()
    js_replay = _request(server, "POST", f"/v1/packages/{str_package}/annotation/episodes/0/submit", js_body, h=h, n_expected=201, str_key=str_key).json()
    assert js_submitted == js_replay
    assert js_submitted["workflow"]["state"] == "QC_QUEUED"
    return js_submitted


def _complete_qc(server, str_package, str_decision="PASS", b_bad=False, b_bad_config=False):
    js_flow = _flow(server, str_package)
    js_task = _request(server, "POST", "/v1/conversions/claim", {"worker_id": "flow-worker"}).json()
    assert js_task["task_id"] == js_flow["task_id"]
    assert js_task["parameters"]["episodes"] == [0]
    assert _flow(server, str_package)["state"] == "QC_RUNNING"
    with StorageClient(server.endpoint, server.headers["Authorization"].split(" ", 1)[1], str_project=server.project) as client:
        info = client.get_version(str_package, js_task["source_version"])
        js_source = requests.get(f"{server.endpoint}/v1/packages/{str_package}/versions/{js_task['source_version']}", headers=server.headers, timeout=30).json()
        str_digest = "0" * 64 if b_bad else js_flow["annotation_digest"]
        js_row = {"episode_index": 0, "decision": str_decision, "annotation_digest": str_digest}
        js_index = {"schema_version": 1, "source": {"package_id": str_package, "version": js_task["source_version"], "manifest_digest": js_source["manifest_digest"]}, "episodes": [js_row], "qc_rule_version": "qc_v2.0", "extractor_version": "fx_v1.3", "ontology_version": "event_v2.0", "binding_digest": hashlib.sha256(b"{}").hexdigest(), "template_versions": {"pick_place_single_arm": "tpl_v1"}, "robot_profile_version": "wrong-profile" if b_bad_config else "robot02_v3", "robot_profile_digest": "c" * 64, "effective_config": {"config_version": "quality_workflow_defaults_v1", "bindings": [], "template": {"template": "pick_place_single_arm", "template_version": "tpl_v1"}, "robot_profile": {"robot_profile_version": "robot02_v3"}}}
        js_report = {**js_row, "issues": [] if str_decision == "PASS" else [{
            "rule": "R02", "severity": "P1", "reason": "核对标注边界",
            "event_id": "one", "jump_to_us": 100000,
        }]}
        path_tmp = server.root / uuid.uuid4().hex
        path_tmp.mkdir()
        arr_entries = [{"path": info.opt_manifest["entries"][0]["path"], "role": "raw", "blob_id": info.opt_manifest["entries"][0]["blob_id"]}]
        for str_path, js_value in {"qc/index.json": js_index, "qc/episodes/000000.json": js_report}.items():
            path_file = path_tmp / Path(str_path).name
            path_file.write_text(json.dumps(js_value), encoding="utf-8")
            blob = client.upload_file(path_file)
            arr_entries.append({"path": str_path, "role": "auxiliary", "blob_id": blob.str_blob_id})
        pkg = client.create_package()
        ver = client.create_version(pkg.str_package_id, 0, opt_source={"package_id": str_package, "version": js_task["source_version"]})
        result = client.set_manifest(pkg.str_package_id, ver.n_version, build_manifest(arr_entries, opt_tags={"converted_by": "lerobot-event-qc@test", "source_task": js_task["task_id"]}))
        client.publish_version(pkg.str_package_id, ver.n_version, result.str_manifest_digest)
    _request(server, "POST", f"/v1/conversions/{js_task['task_id']}/complete", {"worker_id": "flow-worker", "result_package_id": pkg.str_package_id, "result_version": ver.n_version, "converter_version": "test"})
    return _flow(server, str_package)


def _review(server, str_package, str_decision, h=None, *, n_expected=200, opt_claim=None, str_reason="已查看对应视频与证据"):
    h = h or server.headers
    js_claim = opt_claim or _request(server, "POST", f"/v1/packages/{str_package}/annotation/episodes/0/claim", {"purpose": "review"}, h=h, n_expected=201).json()
    js_flow = _flow(server, str_package)
    js_review = {"lease_token": js_claim["lease_token"], "decision": str_decision, "reason": str_reason, "return_issues": [{"reason": "请修正抓取边界", "event_id": "one", "t_us": 100000}]}
    if js_flow.get("issue_summary") is not None:
        # 现代流转（schema=2 投影）：ACCEPT 的逐条覆盖门槛只认 must_handle_ids（engine_workflow.cpp:1846-1875），
        # 必须全量覆盖 M 且每条带非空理由；标准 affirmative 一步到位，故不填上一轮 provenance 的 corrections。
        # 绝不掺 previous_issues：服务端只拿 must_handle_ids 建集合（1850-1852），混入即 422。
        js_review["issue_resolutions"] = [{"issue_id": str_issue_id, "status": "verified", "reason": "逐项核对完成"} for str_issue_id in js_flow.get("must_handle_ids", [])]
        # 规则批量处置与逐条覆盖同批生效：必须恰好覆盖 by_rule 的全部规则（engine_workflow.cpp:1935-1965），
        # 且 status 只能是 verified / false_positive、reason 非空（1958-1964）。
        js_review["rule_resolutions"] = [{"rule": str_rule, "status": "verified", "reason": "已按规则复核"}
                                        for str_rule, n_count in js_flow["issue_summary"].get("by_rule", {}).items()
                                        if n_count > 0]
    else:
        # 旧流转（无 issue_summary）：逐项校验对象是本轮 issues ∪ previous_issues（engine_workflow.cpp:1966-1990），
        # 原行为一字不改，保留真 legacy 兼容回归。
        js_issues = js_flow.get("issues", []) + js_flow.get("previous_issues", [])
        js_review["issue_resolutions"] = [{"issue_id": js_issue["issue_id"], "status": "verified", "reason": "逐项核对完成"} for js_issue in js_issues]
    if str_decision == "ACCEPT":
        # ACCEPT 须逐条覆盖当前已提交事件集（workflow.cpp:validateEventConfirmations）。
        n_ann_ver = js_flow.get("annotation_version")
        if n_ann_ver:
            js_ep = _request(server, "GET", f"/v1/packages/{str_package}/versions/{n_ann_ver}/annotation/episodes/0", h=h).json()
            arr_events = js_ep.get("events", [])
        else:
            arr_events = (js_flow.get("submitted_episode") or {}).get("events", [])
        if arr_events:
            js_review["event_confirmations"] = [{
                "event_id": js_ev["event_id"],
                "semantic_status": "confirmed",
                "start_status": "confirmed",
                "end_status": "confirmed",
                "arm_status": "not_applicable",
                "reason": "已核对视频、边界与语义标签",
                "evidence_ids": [],
            } for js_ev in arr_events]
        else:
            js_review["event_confirmations"] = []
            js_review["empty_event_basis"] = "已逐帧复核整集画面，无待逐条确认的标注事件"
    return _action(server, str_package, "review", js_review, h=h, n_expected=n_expected)


def _evidence(server, str_package, str_batch):
    js_flow = _flow(server, str_package)
    return _action(server, str_package, "evidence-confirm", {"evidence": {"outcome": "success", "control_mode": "teleop_only", "control_evidence": [{"package_id": str_package, "version": js_flow["annotation_version"], "path": "control.json", "coverage": "whole_episode"}], "instruction": "抓住杯子", "instruction_english": "Grasp the cup", "instruction_source": "operator-confirmed", "english_verified": True, "collection_batch_id": str_batch, "robot_id": "robot-one", "task_id": "task-one", "scene_id": "scene-one"}})


def _freeze_sources(server):
    arr_packages = []
    for n in range(3):
        str_package, _ = _source(server)
        _submit(server, str_package)
        _complete_qc(server, str_package, "REVIEW" if n == 0 else "PASS")
        _review(server, str_package, "ACCEPT")
        _evidence(server, str_package, f"independent-batch-{n}")
        assert _flow(server, str_package)["training"]["eligible"] is True
        arr_packages.append(str_package)
    js_draft = _request(server, "POST", "/v1/training/snapshots", {"name": "regression delivery", "members": [{"package_id": str_package, "episode_index": 0} for str_package in arr_packages]}).json()
    js_frozen = _request(server, "POST", f"/v1/training/snapshots/{js_draft['snapshot_id']}/freeze", {"expected_revision": js_draft["revision"]}).json()
    assert js_frozen["state"] == "FROZEN"
    return arr_packages, js_draft, js_frozen


def _stage_export(server, str_snapshot, path_staging):
    js_export = _request(server, "GET", f"/v1/training/snapshots/{str_snapshot}/export").json()
    for str_path, str_bytes in js_export["files"].items():
        path_file = path_staging / str_path
        path_file.parent.mkdir(parents=True, exist_ok=True)
        path_file.write_text(str_bytes, encoding="utf-8")
    return js_export


def test_permissions_and_admin_scope(server):
    js_session = _request(server, "GET", "/v1/auth/session").json()
    assert js_session["user"]["admin"] is True
    assert server.other in {js_project["project_id"] for js_project in js_session["projects"]}
    _request(server, "PATCH", f"/v1/admin/users/{server.admin}", {"admin": False}, n_expected=409)
    _request(server, "PUT", f"/v1/admin/users/{server.user}/projects/{server.project}", {"permissions": ["annotation.edit"]})
    h = _login(server, "flow-editor")
    js_session = _request(server, "GET", "/v1/auth/session", h=h).json()
    assert js_session["projects"][0]["permissions"] == ["data.read", "annotation.edit"]
    _request(server, "GET", "/v1/admin/users", h=h, n_expected=403)
    _request(server, "GET", "/v1/training/episodes", h=h, n_expected=403)
    _request(server, "GET", "/v1/quality/episodes", h={**h, "X-Project-ID": server.other}, n_expected=404)
    _request(server, "POST", "/v1/packages", {}, h=h, n_expected=403)
    _request(server, "PUT", f"/v1/admin/users/{server.user}/projects/{server.project}", {"permissions": []})
    _request(server, "GET", "/v1/quality/episodes", h=h, n_expected=404)


def test_return_recheck_failure_and_four_outcomes(server):
    str_package, _ = _source(server)
    assert _flow(server, str_package)["state"] == "UNSUBMITTED"
    _submit(server, str_package)
    _request(server, "POST", f"/v1/packages/{str_package}/annotation/episodes/0/claim", {"purpose": "annotation"}, n_expected=409)
    js_flow = _complete_qc(server, str_package, b_bad=True)
    assert js_flow["state"] == "QC_FAILED" and "machine_decision" not in js_flow
    js_retry = _action(server, str_package, "retry")
    assert js_retry["round"] == 1 and js_retry["attempt"] == 2
    assert _complete_qc(server, str_package, "REVIEW")["state"] == "AWAITING_REVIEW"
    js_returned = _review(server, str_package, "RETURN_FOR_EDIT")
    assert js_returned["state"] == "RETURNED" and js_returned["assignee_id"] == server.admin
    _submit(server, str_package, "fixed")
    assert _flow(server, str_package)["round"] == 2
    _complete_qc(server, str_package)
    assert _review(server, str_package, "ACCEPT")["state"] == "APPROVED"
    js_history = _request(server, "GET", f"/v1/quality/packages/{str_package}/episodes/0/history").json()
    assert [js_round["round"] for js_round in js_history["items"]] == [1, 2]
    assert js_history["items"][0]["review"]["decision"] == "RETURN_FOR_EDIT"
    assert js_history["items"][1]["review"]["self_review"] is True
    assert _review(server, str_package, "ESCALATE")["state"] == "NEEDS_CONFIRMATION"
    assert _review(server, str_package, "REJECT_DATA")["state"] == "QUARANTINED"
    _request(server, "POST", f"/v1/packages/{str_package}/annotation/episodes/0/claim", {}, n_expected=409)
    js_restored = _action(server, str_package, "restore", {"reason": "确认源数据无损，纠正误判后复检"})
    assert js_restored["state"] == "QC_QUEUED" and js_restored["round"] == 3
    _complete_qc(server, str_package)
    assert _review(server, str_package, "ACCEPT")["state"] == "APPROVED"


def test_actions_require_expected_revision(server):
    """漏带 expected_revision 的流转写操作必须 422：否则两个并发操作会先后都成功，
    后者静默覆盖前者的判定；修订号不匹配仍是 409 workflow_conflict。"""
    str_package, _ = _source(server)
    _submit(server, str_package)
    _complete_qc(server, str_package)
    js_flow = _flow(server, str_package)
    assert js_flow["state"] == "AWAITING_REVIEW"
    str_path = f"/v1/quality/packages/{str_package}/episodes/0/actions/assign"
    _request(server, "POST", str_path,
             {"round": js_flow["round"], "assignee_id": "", "reason": "漏带修订号"}, n_expected=422)
    _request(server, "POST", str_path,
             {"expected_revision": js_flow["revision"] + 5, "round": js_flow["round"],
              "assignee_id": "", "reason": "过期修订号"}, n_expected=409)
    assert _flow(server, str_package)["revision"] == js_flow["revision"], "两次拒绝都不得推进修订号"


def _metric(server, str_name):
    res = requests.get(server.endpoint + "/metrics", timeout=30)
    assert res.status_code == 200, res.text
    for str_line in res.text.splitlines():
        v_parts = str_line.split()
        if len(v_parts) == 2 and v_parts[0] == str_name:
            return float(v_parts[1])
    return 0.0


def test_list_actor_checks_are_request_scoped(server):
    """list 的角色判定必须是每请求常数次（不随条数线性放大），指标可查。

    判别力：把请求作用域提升改回每条流两次判定，本用例按 2n+1 打红。"""
    str_package, _ = _source(server)
    _submit(server, str_package)
    n_before = _metric(server, "sp_workflow_actor_checks_total")
    js_page = _request(server, "GET", "/v1/quality/episodes?limit=50").json()
    assert js_page["items"], "至少一条流才能量化判定次数"
    n_after = _metric(server, "sp_workflow_actor_checks_total")
    assert n_after - n_before <= 4, f"角色判定随条数放大：{n_after - n_before}"
    # 共享服务端：排空本用例制造的检查任务，避免后续用例的 conversions/claim 领到本包任务。
    _complete_qc(server, str_package)


def test_quality_config_and_snapshot_purge_lifecycle(server, tmp_path):
    """方案 C/D/E：配置驱动任务参数；证据拆键交付；purge 释放 pin、保留期门控。"""
    # C：更新配置后 enable 幂等不覆盖，新任务携带新机器人参数版本。
    _request(server, "POST", "/v1/admin/quality/config", {"config": {"robot_profile_version": "robot99_v9"}}, n_expected=200)
    _request(server, "POST", "/v1/admin/features/quality-workflow", {}, n_expected=200)
    str_cfg_pkg, _ = _source(server)
    _submit(server, str_cfg_pkg)
    js_task = _request(server, "POST", "/v1/conversions/claim", {"worker_id": "flow-worker"}).json()
    assert js_task["parameters"]["robot_profile_version"] == "robot99_v9"
    assert js_task["task_id"] == _flow(server, str_cfg_pkg)["task_id"]
    _request(server, "POST", f"/v1/conversions/{js_task['task_id']}/cancel", {"worker_id": "flow-worker", "reason": "配置回归收尾"}, n_expected=200)
    _request(server, "POST", "/v1/admin/quality/config", {"config": {"qc_config_version": "bogus"}}, n_expected=422)
    _request(server, "POST", "/v1/admin/quality/config", {"config": {"robot_profile_version": "robot02_v3"}}, n_expected=200)

    # D+E：三条独立合格流 → 冻结 → 停用 → 保留期内拒绝 → 保留期归零后 purge。
    arr_packages = []
    for n in range(3):
        str_pkg, _ = _source(server)
        _submit(server, str_pkg)
        _complete_qc(server, str_pkg, "PASS")
        _review(server, str_pkg, "ACCEPT")
        _evidence(server, str_pkg, f"purge-batch-{n}")
        arr_packages.append(str_pkg)
    js_draft = _request(server, "POST", "/v1/training/snapshots",
        {"name": "purge lifecycle", "members": [{"package_id": str_pkg, "episode_index": 0} for str_pkg in arr_packages]}).json()
    str_id = js_draft["snapshot_id"]
    js_frozen = _request(server, "POST", f"/v1/training/snapshots/{str_id}/freeze",
        {"expected_revision": js_draft["revision"]}).json()
    js_withdrawn = _request(server, "POST", f"/v1/training/snapshots/{str_id}/withdraw",
        {"expected_revision": js_frozen["revision"], "reason": "引用版本质量问题"}).json()
    assert js_withdrawn["delivery_status"] == "WITHDRAWN" and js_withdrawn["withdrawn_at_ms"] > 0
    # SR1110-R05：重复撤回保留首次起算时间，不重置保留期。
    js_withdrawn_again = _request(server, "POST", f"/v1/training/snapshots/{str_id}/withdraw",
        {"expected_revision": js_withdrawn["revision"], "reason": "重复确认停用"}).json()
    assert js_withdrawn_again["withdrawn_at_ms"] == js_withdrawn["withdrawn_at_ms"]
    assert js_withdrawn_again["withdrawals"][-1]["retention_restarted"] is False
    _request(server, "POST", f"/v1/training/snapshots/{str_id}/purge", {"reason": "未到期"}, n_expected=409)
    _request(server, "POST", "/v1/admin/quality/config", {"config": {"purge_retention_days": 0}}, n_expected=200)
    js_purged = _request(server, "POST", f"/v1/training/snapshots/{str_id}/purge", {}, n_expected=200).json()
    assert js_purged["purged"] is True and js_purged["released_pins"] >= 1
    _request(server, "GET", f"/v1/training/snapshots/{str_id}", n_expected=404)
    _request(server, "GET", f"/v1/training/snapshots/{str_id}/export", n_expected=404)
    _request(server, "POST", f"/v1/training/snapshots/{str_id}/purge", {}, n_expected=404)
    _request(server, "POST", "/v1/admin/quality/config", {"config": {"purge_retention_days": 30}}, n_expected=200)

    # D：证据总量上限入配置——超限整次冻结取消、草稿保留。
    # 跨字段约束：单文件上限不得大于总上限。收紧后超限证据必须在读取/累计阶段被拒绝，
    # 整次冻结取消、草稿保留（409 source_unavailable 或 413 request_too_large 均属拒绝）。
    _request(server, "POST", "/v1/admin/quality/config",
             {"config": {"evidence_max_file_bytes": 1, "evidence_max_total_bytes": 1}}, n_expected=200)
    js_small = _request(server, "POST", "/v1/training/snapshots",
        {"name": "cap probe", "members": [{"package_id": arr_packages[0], "episode_index": 0}]}).json()
    res_cap = requests.post(
        server.endpoint + f"/v1/training/snapshots/{js_small['snapshot_id']}/freeze",
        headers={**server.headers, "Idempotency-Key": uuid.uuid4().hex},
        json={"expected_revision": js_small["revision"]}, timeout=60)
    assert res_cap.status_code in (409, 413), (res_cap.status_code, res_cap.text)
    assert _request(server, "GET", f"/v1/training/snapshots/{js_small['snapshot_id']}").json()["state"] == "DRAFT"
    _request(server, "POST", "/v1/admin/quality/config",
             {"config": {"evidence_max_file_bytes": 4 * 1024 * 1024,
                         "evidence_max_total_bytes": 16 * 1024 * 1024}}, n_expected=200)


def test_config_update_rejects_wrong_types_without_stopping_apply(server):
    """SR1110-R01：入口预检返回 422，不写日志、不停止 apply；随后合法写入与业务写仍可用。"""
    for str_field in ("qc_rule_version", "extractor_version", "ontology_version",
                      "robot_profile_version", "qc_config_version"):
        for bad in (123, True, None, [], {}):
            _request(server, "POST", "/v1/admin/quality/config",
                     {"config": {str_field: bad}}, n_expected=422)
    for js_bad in ({"unknown_field": "x"},
                   {"template_versions": {"tpl": 1}},
                   {"evidence_max_file_bytes": 0},
                   {"purge_retention_days": -1},
                   {"evidence_max_file_bytes": 10, "evidence_max_total_bytes": 5}):
        _request(server, "POST", "/v1/admin/quality/config", {"config": js_bad}, n_expected=422)
    res_ready = requests.get(server.endpoint + "/health/ready", timeout=30)
    assert res_ready.status_code == 200, res_ready.text
    _request(server, "POST", "/v1/admin/quality/config",
             {"config": {"qc_rule_version": "qc_v2.1"}}, n_expected=200)
    _source(server)  # apply 仍在推进：业务写入可用


def test_training_freeze_protection_withdrawal_and_export(server, tmp_path):
    arr_packages, js_draft, js_frozen = _freeze_sources(server)
    str_id = js_draft["snapshot_id"]
    # 方案 D：冻结响应只留摘要索引，正文经 export 按 files_index 校验后交付。
    assert "files" not in js_frozen and js_frozen["files_index"]["splits.json"]["size"] > 0
    js_export = _stage_export(server, str_id, tmp_path)
    js_splits = json.loads(js_export["files"]["splits.json"])
    assert [len(js_splits[str_split]) for str_split in ("train", "val", "test")] == [1, 1, 1]
    _request(server, "POST", f"/v1/training/snapshots/{str_id}/update", {"expected_revision": js_frozen["revision"], "members": []}, n_expected=409)
    str_package = arr_packages[0]
    n_version = _flow(server, str_package)["annotation_version"]
    _request(server, "DELETE", f"/v1/packages/{str_package}/versions/{n_version}", n_expected=409)
    # A stale member invalidates the entire freeze without silently dropping it.
    js_draft2 = _request(server, "POST", "/v1/training/snapshots", {"members": js_draft["members"]}).json()
    _review(server, str_package, "RETURN_FOR_EDIT")
    js_failed = _request(server, "POST", f"/v1/training/snapshots/{js_draft2['snapshot_id']}/freeze", {"expected_revision": js_draft2["revision"]}, n_expected=409).json()
    assert js_failed["details"]["blockers"][0]["package_id"] == str_package
    assert len(_request(server, "GET", f"/v1/training/snapshots/{js_draft2['snapshot_id']}").json()["members"]) == 3
    js_withdrawn = _request(server, "GET", f"/v1/training/snapshots/{str_id}").json()
    assert js_withdrawn["delivery_status"] == "WITHDRAWN"
    # SR1110-R05：自动撤回（RETURN_FOR_EDIT）同样具备确定性起算时间。
    assert js_withdrawn["withdrawn_at_ms"] > 0
    assert js_withdrawn["withdrawals"][-1]["retention_restarted"] is False
    assert js_withdrawn["manifest_digest"] == js_frozen["manifest_digest"]
    _request(server, "GET", f"/v1/training/snapshots/{str_id}/export", n_expected=409)


def test_persistence_and_offline_staging_compatibility(server, tmp_path):
    from sp_admin.export_training import export_training_bundle
    _, js_draft, js_frozen = _freeze_sources(server)
    str_id = js_draft["snapshot_id"]
    path_staging = tmp_path / "staging"
    _stage_export(server, str_id, path_staging)
    _request(server, "POST", f"/v1/training/snapshots/{str_id}/withdraw", {"expected_revision": js_frozen["revision"], "reason": "验证停用状态重启持久性"})
    sp_server.terminate(server.proc)
    # The immutable content remains verifiable offline even if online delivery was withdrawn.
    path_output = tmp_path / "delivery"
    export_training_bundle(path_staging, path_output, server.root)
    assert (path_output / "manifest.json").is_file()
    for str_file in ("snapshot.json", "splits.json", "instructions.jsonl"):
        assert (path_output / str_file).read_bytes() == (path_staging / str_file).read_bytes()
    server.proc, server.endpoint = sp_server.launch_distributed_server(server.root)
    js_snapshot = _request(server, "GET", f"/v1/training/snapshots/{str_id}").json()
    assert js_snapshot["delivery_status"] == "WITHDRAWN"


def test_rework_assignment_permissions_and_three_returns(server):
    _request(server, "PUT", f"/v1/admin/users/{server.user}/projects/{server.project}", {"permissions": ["annotation.edit"]})
    h_editor = _login(server, "flow-editor")
    str_package, _ = _source(server)
    _submit(server, str_package, h=h_editor)
    _complete_qc(server, str_package)
    js_returned = _review(server, str_package, "RETURN_FOR_EDIT")
    assert js_returned["assignee_id"] == server.user
    _request(server, "POST", f"/v1/packages/{str_package}/annotation/episodes/0/claim", {"purpose": "annotation"}, n_expected=409)
    _request(server, "PUT", f"/v1/admin/users/{server.user}/projects/{server.project}", {"permissions": ["data.read"]})
    js_public = _request(server, "GET", "/v1/quality/episodes?state=RETURNED&unassigned=true").json()
    assert str_package in {js_item["package_id"] for js_item in js_public["items"]}
    for n_round in range(2, 4):
        _submit(server, str_package, f"rework-{n_round}")
        _complete_qc(server, str_package)
        js_flow = _review(server, str_package, "RETURN_FOR_EDIT")
        assert js_flow["round"] == n_round
    assert js_flow["state"] == "NEEDS_CONFIRMATION"
    _request(server, "POST", f"/v1/packages/{str_package}/annotation/episodes/0/claim", {"purpose": "annotation"}, n_expected=409)
    _action(server, str_package, "assign", {"reason": "人工确认需要继续修正，重新分配", "assignee_id": server.admin})
    _submit(server, str_package, "final-rework")
    js_flow = _complete_qc(server, str_package, "REJECT")
    js_claim = _request(server, "POST", f"/v1/packages/{str_package}/annotation/episodes/0/claim", {"purpose": "review"}, n_expected=201).json()
    _review(server, str_package, "ACCEPT", n_expected=409, opt_claim=js_claim, str_reason="不能覆盖硬性拒绝")
    _action(server, str_package, "review", {"lease_token": js_claim["lease_token"], "decision": "ESCALATE", "reason": "核实原始数据问题"})
    assert _flow(server, str_package)["state"] == "NEEDS_CONFIRMATION"


def test_submission_and_queue_survive_kill_and_replay(server):
    import signal
    str_package, _ = _source(server)
    js_submitted = _submit(server, str_package)
    server.proc.send_signal(signal.SIGKILL)
    server.proc.wait(timeout=15)
    server.proc, server.endpoint = sp_server.launch_distributed_server(server.root)
    js_flow = _flow(server, str_package)
    assert js_flow["submission_id"] == js_submitted["submission_id"]
    assert js_flow["task_id"] == js_submitted["workflow"]["task_id"]
    assert js_flow["round"] == 1 and js_flow["state"] == "QC_QUEUED"
    _complete_qc(server, str_package)
    assert _review(server, str_package, "ACCEPT")["state"] == "APPROVED"


def test_report_configuration_must_match_task(server):
    str_package, _ = _source(server)
    _submit(server, str_package)
    js_flow = _complete_qc(server, str_package, b_bad_config=True)
    assert js_flow["state"] == "QC_FAILED" and "machine_decision" not in js_flow
    _action(server, str_package, "retry")
    assert _complete_qc(server, str_package)["state"] == "AWAITING_REVIEW"


def _list_page(server, str_path, js_params):
    """GET 列表页：游标经 requests 的 params 传递（由 requests 做常规 URL 编码）。"""
    return requests.get(server.endpoint + str_path, headers=server.headers, params=js_params, timeout=60)


def _page_all_items(server, str_path):
    """limit=1 翻到底，返回 (item 键列表, 实际发送过的游标列表)。

    每页必须只返回一条；带游标的请求必须把 `/` 编码成 `%2F`（编码后仍在 query 里，
    不能落进路径）；翻页必须有界终止，游标停滞直接判失败而不是空转。
    """
    v_keys = []
    v_cursors = []
    str_cursor = None
    for _ in range(16):
        js_params = {"limit": 1}
        if str_cursor is not None:
            js_params["cursor"] = str_cursor
        res = _list_page(server, str_path, js_params)
        assert res.status_code == 200, (str_path, js_params, res.status_code, res.text)
        if str_cursor is not None:
            v_cursors.append(str_cursor)
            assert "%2F" in res.request.url, f"游标未按 URL 编码发送: {res.request.url}"
        js_page = res.json()
        assert len(js_page["items"]) == 1, (str_path, js_page)
        v_keys.extend((js_it["package_id"], js_it["episode_index"]) for js_it in js_page["items"])
        str_cursor = js_page.get("next_cursor")
        if not str_cursor:
            break
    else:
        raise AssertionError(f"{str_path} 翻页未终止（游标未推进）")
    return v_keys, v_cursors


def test_cursor_with_slash_paginates_quality_and_training_lists(server):
    """SR1110-R03：游标是 `package_id/episode_index`，标准 URL 编码后含 `%2F`。

    判别力：旧解析器对 request-target 任何位置的 `%2F` 一律 400，三条流翻到第二页即失败；
    修复后 query 中的 `%2F` 只是参数数据，静态集合必须无遗漏、无重复。
    """
    # 先建齐三条流再统一提交：提交会在队列里留下质检任务，若混在 `_source` 之间，
    # 下一次 conversions/claim 会领到上一条已提交流的任务（与 prepare 任务不符）。
    v_packages = []
    for _ in range(3):
        str_package, _ = _source(server)
        v_packages.append(str_package)
    for str_package in v_packages:
        _submit(server, str_package)
    set_expected = {(str_package, 0) for str_package in v_packages}
    for str_path in ("/v1/quality/episodes", "/v1/training/episodes"):
        v_keys, v_cursors = _page_all_items(server, str_path)
        assert v_cursors, f"{str_path} 应有带游标的后续页（游标含 `/` 才覆盖本次修复）"
        assert all("/" in str_cursor for str_cursor in v_cursors), (str_path, v_cursors)
        assert set(v_keys) == set_expected, (str_path, v_keys)
        assert len(v_keys) == len(set_expected), f"{str_path} 翻页出现重复或遗漏: {v_keys}"
