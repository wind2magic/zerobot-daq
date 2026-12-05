"""Real Worker delivery lifecycle using three distinct test recordings.

Generated recordings and scripted review decisions validate transport and workflow,
not QC accuracy against human truth. SP_DELIVERY_E2E_HDF5 can supply one recording;
the other two remain explicitly generated independent fixture inputs.
"""
from __future__ import annotations

import hashlib
import json
import os
from pathlib import Path
import subprocess
import zipfile

import pytest
import sp_server
from sp_client.client import StorageClient
from sp_client.manifest import build_manifest
from sp_admin.export_training import ExportTrainingError, export_training_bundle
from test_quality_workflow import (
    _action, _flow, _request, _review, _stage_export, _submit, k_password, server,
)
from test_qc_e2e import _start_worker, _stop_worker, _wait_task, k_repo_root, k_worker_python


def _tree(path_root):
    return {str(path.relative_to(path_root)): hashlib.sha256(path.read_bytes()).hexdigest()
            for path in path_root.rglob("*") if path.is_file()}


def _qc(server, package):
    flow = _flow(server, package)
    task = _wait_task(server, server.headers, flow["task_id"], 180)
    assert task["state"] == "SUCCEEDED", task
    assert task["converter"] == "lerobot-event-qc"
    assert task["worker_id"] == "qc-e2e-delivery"
    flow = _flow(server, package)
    assert flow["state"] == "AWAITING_REVIEW", flow
    assert flow["machine_decision"] in ("PASS", "REVIEW"), flow
    ref = flow["qc_ref"]
    version = _request(server, "GET",
        f"/v1/packages/{ref['package_id']}/versions/{ref['version']}").json()
    assert version["source"] == {"package_id": package, "version": flow["annotation_version"]}
    entries = {item["path"]: item for item in version["manifest"]["entries"]}
    assert {"qc/index.json", "qc/episodes/000000.json", "qc/sampling.json"} <= entries.keys()
    blobs = {}
    for name in ("qc/index.json", "qc/episodes/000000.json", "qc/sampling.json"):
        content = _request(server, "GET", "/v1/blobs/" + entries[name]["blob_id"]).content
        blobs[name] = json.loads(content)
        if name == "qc/episodes/000000.json":
            assert hashlib.sha256(content).hexdigest() == ref["report_sha256"]
    index = blobs["qc/index.json"]
    report = blobs["qc/episodes/000000.json"]
    source = _request(server, "GET",
        f"/v1/packages/{package}/versions/{flow['annotation_version']}").json()
    assert index["source"]["manifest_digest"] == source["manifest_digest"]
    assert report["annotation_digest"] == ref["annotation_digest"] == flow["annotation_digest"]
    assert report["decision"] == index["episodes"][0]["decision"] == flow["machine_decision"]
    return flow


def test_real_worker_rework_freeze_and_export(server, tmp_path):
    work = server.root / "delivery-worker"
    work.mkdir()
    result = {"complete": False, "inputs": [], "episodes": [],
              "human_truth_accuracy": "not evaluated"}
    proc, log = _start_worker(server, work, "delivery", "flow-admin", k_password)
    try:
        members = []
        for index in range(3):
            external = os.environ.get("SP_DELIVERY_E2E_HDF5") if index == 0 else None
            if external:
                recording = Path(external).resolve()
                assert recording.is_file()
            else:
                import h5py
                recording = tmp_path / f"episode_{index}.hdf5"
                subprocess.run([k_worker_python, str(k_repo_root / "scripts/make_hdf5_fixture.py"),
                    "--qc-e2e", "--output", str(recording)], check=True, capture_output=True)
                with h5py.File(recording, "r+") as handle:
                    handle.attrs["fixture_collection_id"] = f"generated-collection-{index}"
                    handle["observations/qpos"][:, 0] += index * 0.001
            input_digest = hashlib.sha256(recording.read_bytes()).hexdigest()
            result["inputs"].append({"path": str(recording), "sha256": input_digest,
                "bytes": recording.stat().st_size, "kind": "external-recording" if external else "synthetic"})
            control = tmp_path / f"control-{index}.json"
            control.write_text(json.dumps({"mode": "teleop_only", "coverage": "whole_episode",
                "fixture": True, "asserted_for": "workflow-test-only",
                "source_sha256": input_digest}) + "\n")
            with StorageClient(server.endpoint, server.headers["Authorization"].split(" ", 1)[1],
                               str_project=server.project) as client:
                raw = client.upload_file(recording)
                proof = client.upload_file(control)
                package = client.create_package()
                version = client.create_version(package.str_package_id, 0)
                manifest = client.set_manifest(package.str_package_id, version.n_version, build_manifest([
                    {"path": "hdf5/" + recording.name, "role": "raw", "blob_id": raw.str_blob_id},
                    {"path": "control.json", "role": "auxiliary", "blob_id": proof.str_blob_id}]))
                client.publish_version(package.str_package_id, version.n_version, manifest.str_manifest_digest)
            task = _request(server, "POST", "/v1/conversions", {
                "source_package_id": package.str_package_id, "source_version": version.n_version,
                "converter": "hdf5-to-lerobot-v3", "parameters": {}}, n_expected=201).json()
            converted = _wait_task(server, server.headers, task["task_id"], 300)
            assert converted["state"] == "SUCCEEDED", converted
            assert converted["worker_id"] == "qc-e2e-delivery"
            derived, derived_version = converted["result_package_id"], converted["result_version"]
            info = _request(server, "GET", f"/v1/packages/{derived}/versions/{derived_version}").json()
            assert info["source"] == {"package_id": package.str_package_id, "version": version.n_version}
            entry = next(item for item in info["manifest"]["entries"]
                         if item["path"] == "conversion/report.json")
            provenance = _request(server, "GET", "/v1/blobs/" + entry["blob_id"]).json()
            assert provenance["provenance"]["hdf5_digest"] == input_digest
            assert provenance["provenance"]["lerobot_digest"]
            prepared = _request(server, "POST",
                f"/v1/packages/{derived}/versions/{derived_version}/annotation/prepare", {}, n_expected=202).json()
            preview = _wait_task(server, server.headers, prepared["task_id"], 180)
            assert preview["state"] == "SUCCEEDED" and preview["converter"] == "lerobot-v3-preview", preview
            _submit(server, derived, "first real Worker round")
            first = _qc(server, derived)
            if index == 0:
                returned = _review(server, derived, "RETURN_FOR_EDIT")
                assert returned["state"] == "RETURNED"
                _submit(server, derived, "corrected after explicit return")
                final = _qc(server, derived)
                assert final["round"] == first["round"] + 1
                assert final["annotation_digest"] != first["annotation_digest"]
                assert final["qc_ref"]["package_id"] != first["qc_ref"]["package_id"]
                assert final["qc_ref"]["annotation_digest"] == final["annotation_digest"]
            else:
                final = first
            assert _review(server, derived, "ACCEPT")["state"] == "APPROVED"
            confirmed = _action(server, derived, "evidence-confirm", {"evidence": {
                "outcome": "success", "control_mode": "teleop_only",
                "control_evidence": [{"package_id": package.str_package_id,
                    "version": version.n_version, "path": "control.json", "coverage": "whole_episode"}],
                "instruction": "Grasp the cup", "instruction_english": "Grasp the cup",
                "instruction_source": "scripted-test-review", "english_verified": True,
                "collection_batch_id": f"delivery-fixture-{index}",
                "robot_id": "test-robot", "task_id": "test-task", "scene_id": "test-scene"}})
            current = _flow(server, derived)
            assert current["revision"] == confirmed["revision"]
            assert current["training"]["eligible"] is True, current
            history = _request(server, "GET", f"/v1/quality/packages/{derived}/episodes/0/history").json()
            if index == 0:
                assert [item["review"]["decision"] for item in history["items"]] == ["RETURN_FOR_EDIT", "ACCEPT"]
                assert history["items"][1]["submitted_rework"]["responses"]
            result["episodes"].append({"package_id": derived, "round": final["round"],
                "annotation_digest": final["annotation_digest"], "qc_ref": final["qc_ref"],
                "review": confirmed["review"]})
            members.append({"package_id": derived, "episode_index": 0})
        assert len({item["sha256"] for item in result["inputs"]}) == 3
        browser_input = {"endpoint": server.endpoint, "members": members,
            "password_file": str(work / "worker.pass"), "ui_port": sp_server.free_port(),
            "zip_path": str(tmp_path / "browser-staging.zip"),
            "screenshot_path": str(tmp_path / "browser-training.png"),
            "report_path": str(tmp_path / "browser-delivery.json")}
        browser_fixture = tmp_path / "browser-input.json"
        browser_fixture.write_text(json.dumps(browser_input))
        browser = subprocess.run(["node", "smoke_training_delivery.mjs", str(browser_fixture)],
            cwd=k_repo_root / "web", capture_output=True, text=True, timeout=180)
        assert browser.returncode == 0, (browser.stdout, browser.stderr)
        browser_report = json.loads(Path(browser_input["report_path"]).read_text())
        assert browser_report["complete"] is True
        frozen = _request(server, "GET",
            f"/v1/training/snapshots/{browser_report['snapshot_id']}").json()
        assert frozen["state"] == "FROZEN"
        exported = _request(server, "GET",
            f"/v1/training/snapshots/{frozen['snapshot_id']}/export").json()
        with zipfile.ZipFile(browser_input["zip_path"]) as archive:
            assert archive.testzip() is None
            assert set(archive.namelist()) == set(exported["files"])
            for name, content in exported["files"].items():
                assert archive.read(name) == content.encode()
        result["browser"] = browser_report
        staging = tmp_path / "staging"
        _stage_export(server, frozen["snapshot_id"], staging)
        for reference in frozen["references"]:
            _request(server, "DELETE",
                f"/v1/packages/{reference['package_id']}/versions/{reference['version']}", n_expected=409)
        with pytest.raises(ExportTrainingError) as busy:
            export_training_bundle(staging, tmp_path / "live-export", server.root)
        assert busy.value.n_exit_code == 2
    finally:
        _stop_worker(proc, log)
        (tmp_path / "delivery-e2e.json").write_text(json.dumps(result, indent=2) + "\n")
    sp_server.terminate(server.proc)
    out_a, out_b = tmp_path / "export-a", tmp_path / "export-b"
    export_training_bundle(staging, out_a, server.root)
    export_training_bundle(staging, out_b, server.root)
    hashes = _tree(out_a)
    assert hashes == _tree(out_b)
    for line in (out_a / "checksums.sha256").read_text().splitlines():
        digest, name = line.split("  ", 1)
        assert hashes[name] == digest
    payload_index = json.loads((out_a / "payload-index.json").read_text())
    for entry in payload_index["files"]:
        target = out_a / entry["path"]
        assert target.stat().st_size == entry["size_bytes"]
        assert hashes[entry["path"]] == entry["sha256"]
    assert any(entry["path"].endswith(".parquet") for entry in payload_index["files"])
    assert any(entry["path"].endswith(".mp4") for entry in payload_index["files"])
    assert not any(name.endswith(".hdf5") for name in hashes)
    server.proc, server.endpoint = sp_server.launch_distributed_server(server.root)
    assert _request(server, "GET", f"/v1/training/snapshots/{frozen['snapshot_id']}/export").json()["files"] == exported["files"]
    result.update(complete=True, snapshot_id=frozen["snapshot_id"],
                  export_files=hashes, payload_files=len(payload_index["files"]),
                  export_bytes=sum(path.stat().st_size for path in out_a.rglob("*") if path.is_file()))
    (tmp_path / "delivery-e2e.json").write_text(json.dumps(result, indent=2) + "\n")
