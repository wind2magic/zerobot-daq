"""Browser review ACCEPT on an empty-event modern flow with one camera blocker.

Uses `test_quality_workflow.server` (`flow-admin` / `quality-main`) and the fixed
`web/smoke_quality_review.mjs`, which parses its JSON contract from `argv[2]`.
Evidence is fixture-built; this validates workflow/contract shapes, not QC accuracy.

B3 lane: the same real-browser scenario opts into one known curve sidecar. The sidecar
and preview frame array are published through the ordinary package/version HTTP APIs.
Python passes the real manifest `blob_id`; the browser waits for that exact blob GET and
the current QC version GET, checks the fetched SHA/size plus t_us/gaps, and asserts the
visible `本集运动曲线` panel, row groups, and recorded/command SVG paths.
The curve fixture is declarative (non-zero source times mapped to first-frame-relative
values); it does not claim real media or Worker curve detection.
"""

from __future__ import annotations

import hashlib
import json
import os
import subprocess
import tempfile
from pathlib import Path

import requests
import sp_server
from sp_client.client import StorageClient
from sp_client.manifest import build_manifest

from qc_multimodal_flow import k_curves_path, seed_awaiting_review
from test_quality_workflow import _flow, _request, k_password, server  # noqa: F401

k_repo_root = Path(__file__).resolve().parents[2]
k_script = k_repo_root / "web" / "smoke_quality_review.mjs"
k_empty_basis = "已逐帧查看完整 episode，确认没有任何可标注事件"
k_camera_blocker = "camera_missing:right_wrist"


def _redact(str_text: str) -> str:
    return str(str_text).replace(k_password, "***")


def _control_evidence(server, tmp_path) -> tuple[str, int]:
    """Publish a real whole-episode control-evidence version (fixture declaration)."""

    path_control = tmp_path / "control.json"
    path_control.write_text('{"mode":"teleop_only","coverage":"whole_episode"}\n', encoding="utf-8")
    with StorageClient(server.endpoint,
                       server.headers["Authorization"].split(" ", 1)[1],
                       str_project=server.project) as client:
        blob = client.upload_file(path_control)
        package = client.create_package()
        version = client.create_version(package.str_package_id, 0)
        manifest = client.set_manifest(package.str_package_id, version.n_version,
            build_manifest([{"path": "control.json", "role": "raw",
                             "blob_id": blob.str_blob_id}]))
        client.publish_version(package.str_package_id, version.n_version, manifest.str_manifest_digest)
    return package.str_package_id, version.n_version


def _action_bound(server, str_package: str, str_action: str, js_more: dict) -> dict:
    """Modern-bound action POST (`_action` lacks the required generation)."""

    js_flow = _flow(server, str_package)
    js_body = {"expected_revision": js_flow["revision"], "round": js_flow["round"],
               "generation": js_flow["generation"], "qc_ref": js_flow.get("qc_ref", {}),
               **js_more}
    return _request(server, "POST",
                    f"/v1/quality/packages/{str_package}/episodes/0/actions/{str_action}",
                    js_body).json()


def _qc_manifest_entries(server, str_package: str, n_version: int) -> dict[str, dict]:
    """按结果版本清单读条目；sidecar 必须与报告在同一版本里。"""

    with StorageClient(server.endpoint,
                       server.headers["Authorization"].split(" ", 1)[1],
                       str_project=server.project) as client:
        info = client.get_version(str_package, n_version)
    return {js_entry["path"]: js_entry for js_entry in info.opt_manifest["entries"]}


def _read_published_blob(server, js_entry: dict) -> bytes:
    """走通用 Blob GET 读实际发布字节（不是本地文件、不是 mock）。"""

    res = requests.get(f"{server.endpoint}/v1/blobs/{js_entry['blob_id']}",
                       headers=server.headers, timeout=30)
    assert res.status_code == 200, res.text
    return res.content


def test_browser_review_accept_empty_events_isolates_camera_training_blocker(
        server, tmp_path):
    js_seed = seed_awaiting_review(
        server, server.headers, str_label_id=server.label, v_events=[],
        v_training_blockers=[k_camera_blocker], b_curves=True)
    str_package = js_seed["package_id"]
    js_flow = _flow(server, str_package)
    assert (js_flow["state"], js_flow["quality_mode"],
            js_flow["quality_report_schema_version"], js_flow["machine_decision"]) \
        == ("AWAITING_REVIEW", "annotated_multimodal_v1", "2", "PASS"), js_flow
    assert js_flow["training_blockers"] == [k_camera_blocker], js_flow
    js_annotation = _request(
        server, "GET",
        f"/v1/packages/{str_package}/versions/{js_flow['annotation_version']}"
        "/annotation/episodes/0").json()
    assert js_annotation["events"] == [], js_annotation
    assert js_annotation["published_version"] == js_flow["annotation_version"], js_annotation

    # B3 fixture: the sidecar is real published bytes in the same QC result version, and
    # the report's curves_ref points at that exact path/hash/size. Preview metadata uses
    # the same first-frame-relative times (source origin was non-zero, mapped explicitly).
    js_curves = js_seed["curves"]
    js_curves_ref = js_seed["curves_ref"]
    assert js_curves is not None and js_curves_ref is not None, js_seed
    assert (js_curves_ref["path"], js_curves_ref["schema_version"]) \
        == (k_curves_path, 1), js_curves_ref
    assert (js_curves["t_us"][0], js_curves["t_us"]) \
        == (0, js_seed["preview_frames_us"]), js_curves["t_us"]
    assert all(n_cur < n_next for n_cur, n_next
               in zip(js_curves["t_us"], js_curves["t_us"][1:])), js_curves["t_us"]
    map_entries = _qc_manifest_entries(server, js_seed["qc_package"],
                                       js_seed["qc_version"])
    assert map_entries[k_curves_path]["role"] == "auxiliary", map_entries[k_curves_path]
    by_curves = _read_published_blob(server, map_entries[k_curves_path])
    assert len(by_curves) == js_curves_ref["size"], (len(by_curves), js_curves_ref)
    assert hashlib.sha256(by_curves).hexdigest() == js_curves_ref["sha256"], js_curves_ref
    js_report = json.loads(_read_published_blob(
        server, map_entries["qc/episodes/000000.json"]))
    assert js_report["schema_version"] == 2, js_report.get("schema_version")
    assert "curves_unavailable_reason" not in js_report, js_report
    assert js_report["curves_ref"] == js_curves_ref, js_report.get("curves_ref")
    v_t02 = [js_cov for js_cov in js_report["coverage"]
             if (js_cov["stream"], js_cov["rule"]) == ("time_axis", "MM-T02")]
    assert len(v_t02) == 1, v_t02
    assert (v_t02[0]["gaps_us"], v_t02[0]["sample_count"]) \
        == (js_curves["gaps_us"], len(js_curves["t_us"])), v_t02[0]

    js_expected = {str_key: js_flow[str_key] for str_key in
                   ("revision", "round", "generation", "qc_ref")}

    fd, str_secret = tempfile.mkstemp(prefix=".flow-admin-", suffix=".pass", dir=tmp_path)
    path_secret = Path(str_secret)
    try:
        os.write(fd, (k_password + "\n").encode("utf-8"))
        os.close(fd)
        fd = -1
        assert (path_secret.stat().st_mode & 0o777) == 0o600
        js_input = {
            "endpoint": server.endpoint, "ui_port": sp_server.free_port(),
            "username": "flow-admin", "password_file": str(path_secret),
            "project_name": "quality-main", "package_id": str_package,
            "annotation_version": js_flow["annotation_version"], "episode_index": 0,
            "expected": js_expected, "empty_basis": k_empty_basis,
            "screenshot_path": str(tmp_path / "quality-review.png"),
            "report_path": str(tmp_path / "quality-review.json"),
            "curves": {
                **js_curves_ref,
                "qc_package_id": js_seed["qc_package"],
                "qc_version": js_seed["qc_version"],
                # Real manifest entry id: the browser waits for this exact blob GET,
                # instead of scanning every blob response.
                "blob_id": map_entries[k_curves_path]["blob_id"],
                "t_us": js_curves["t_us"], "gaps_us": js_curves["gaps_us"],
                "series": [{"stream": js_series["stream"],
                            "kind": js_series["kind"],
                            "dims": js_series["dims"]}
                           for js_series in js_curves["series"]],
            }}
        proc = subprocess.run(
            ["node", str(k_script), json.dumps(js_input, ensure_ascii=False)],
            cwd=k_repo_root / "web", capture_output=True, text=True, timeout=180)
        assert proc.returncode == 0, _redact(
            f"browser exit={proc.returncode}\nstdout:\n{proc.stdout}\nstderr:\n{proc.stderr}")
        js_browser = json.loads((tmp_path / "quality-review.json").read_text(encoding="utf-8"))
    finally:
        if fd >= 0:
            os.close(fd)
        path_secret.unlink(missing_ok=True)
    assert not path_secret.exists(), "password file must be removed"
    assert (js_browser["complete"], js_browser["review_status"]) == (True, 200), \
        _redact(json.dumps(js_browser, ensure_ascii=False))
    js_browser_curves = js_browser["curves"]
    str_curves_blob = map_entries[k_curves_path]["blob_id"]
    assert js_browser_curves["request_seen"] is True, js_browser_curves
    assert js_browser_curves["manifest_seen"] is True, js_browser_curves
    assert (js_browser_curves["blob_id"], js_browser_curves["path"]) \
        == (str_curves_blob, f"/v1/blobs/{str_curves_blob}"), js_browser_curves
    assert (js_browser_curves["size"], js_browser_curves["sha256"]) \
        == (js_curves_ref["size"], js_curves_ref["sha256"]), js_browser_curves
    assert (js_browser_curves["t_us_count"], js_browser_curves["gaps_us"]) \
        == (len(js_curves["t_us"]), js_curves["gaps_us"]), js_browser_curves
    v_expected_paths = [
        f"review-curves-path-{js_series['stream'].replace('/', '-')}-"
        f"{js_series['kind']}-{n_dim}"
        for js_series in js_curves["series"]
        for n_dim in range(len(js_series["dims"]))]
    assert js_browser_curves["svg_paths"] == v_expected_paths, js_browser_curves
    assert js_browser_curves["video_alignment"] == "fixture-exact", js_browser_curves
    js_approved = _flow(server, str_package)
    assert js_approved["state"] == "APPROVED", js_approved
    js_review = js_approved["review"]
    assert (js_review["decision"], js_review["empty_event_basis"]) \
        == ("ACCEPT", k_empty_basis), js_review
    for str_key in ("round", "generation", "qc_ref"):
        assert js_review[str_key] == js_expected[str_key] == js_approved[str_key], js_approved
    assert js_approved["revision"] == js_expected["revision"] + 1, js_approved

    str_control, n_control_version = _control_evidence(server, tmp_path)
    js_confirmed = _action_bound(server, str_package, "evidence-confirm", {"evidence": {
        "outcome": "success", "control_mode": "teleop_only", "english_verified": True,
        "control_evidence": [{"package_id": str_control, "version": n_control_version,
                              "path": "control.json", "coverage": "whole_episode"}],
        "instruction": "抓住杯子", "instruction_english": "Grasp the cup",
        "instruction_source": "browser-e2e-fixture",
        "collection_batch_id": "browser-review-e2e-batch", "robot_id": "test-robot",
        "task_id": "test-task", "scene_id": "test-scene"}})
    assert js_confirmed["state"] == "APPROVED", js_confirmed
    js_training = _flow(server, str_package)["training"]
    assert js_training["eligible"] is False, js_training
    assert [js_blocker["code"] for js_blocker in js_training["blockers"]] \
        == [k_camera_blocker], js_training["blockers"]
    assert js_training["blockers"][0]["category"] == "camera_incomplete", js_training["blockers"][0]
    assert [str_reason for str_reason in js_training["reasons"]
            if not str_reason.startswith("训练阻断：")] == [], js_training
    v_members = [{"package_id": str_package, "episode_index": 0}]
    js_draft = _request(server, "POST", "/v1/training/snapshots", {
        "name": "browser review camera blocker", "members": v_members}).json()
    assert js_draft["state"] == "DRAFT" and js_draft["members"] == v_members, js_draft
    str_draft = js_draft["snapshot_id"]
    js_before = _request(server, "GET", f"/v1/training/snapshots/{str_draft}").json()
    assert js_before["state"] == "DRAFT", js_before
    js_failed = _request(server, "POST", f"/v1/training/snapshots/{str_draft}/freeze",
                         {"expected_revision": js_draft["revision"]},
                         n_expected=409).json()
    assert js_failed["error"]["code"] == "training_ineligible", js_failed
    v_freeze_blockers = js_failed["details"]["blockers"]
    assert len(v_freeze_blockers) == 1, js_failed
    assert (v_freeze_blockers[0]["package_id"],
            v_freeze_blockers[0]["episode_index"]) == (str_package, 0), v_freeze_blockers[0]
    assert any(k_camera_blocker in str_reason
               for str_reason in v_freeze_blockers[0]["reasons"]), v_freeze_blockers[0]
    js_after = _request(server, "GET", f"/v1/training/snapshots/{str_draft}").json()
    assert js_after == js_before, js_after
