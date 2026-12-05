"""B3 独立端到端：训练交付不复制审核曲线 sidecar 正文。

本用例只走公开 HTTP/冻结/离线 export API：

1. 用现有公开流转夹具 API 造 3 个带曲线、可训练的审核集（每包独立 HDF5 来源）；
2. 空事件依据 ACCEPT + 独立 control 证据 + evidence-confirm，确认三者均为
   eligible；
3. 冻结含 3 个独立采集组的快照；QC 结果包的版本清单确实含
   `qc/episodes/000000.curves.json` auxiliary 条目，逐集报告含 `curves_ref`；
4. 从冻结快照生成暂存文件（`GET /training/snapshots/{id}/export`），再运行
   离线 `sp-admin export-training`；
5. 检查暂存文件集的测试 ZIP 和 CLI 生成的交付目录及其索引：
   - 可以有 `manifests/*.json` 中的 curves path + blob id；
   - 不得出现 curves sidecar 文件、其正文或 sentinel 字节；
   - `evidence/*-qc.json` 只保留报告（内含 `curves_ref`）。

边界：曲线和训练数据均由既有测试夹具构造，证明的是导出边界，不是真实质检准确率。
"""

from __future__ import annotations

import hashlib
import json
import subprocess
import sys
import uuid
import zipfile
from pathlib import Path

import qc_multimodal_flow as multimodal
import sp_server
from sp_client.client import StorageClient
from sp_client.manifest import build_manifest

from test_quality_workflow import (
    _action, _flow, _request, _stage_export, server,
)

k_empty_basis = "已逐帧查看完整 episode，确认没有任何可标注事件"
k_curves_path = "qc/episodes/000000.curves.json"


def _curves_for_index(js_config: dict, n_index: int) -> dict:
    """每个包使用不同数值，确保 sidecar 正文 sentinel 可区分。"""

    js_curves = multimodal.build_curves_fixture(js_config)
    if n_index:
        for js_series in js_curves["series"]:
            for arr_row in js_series["values"]:
                for n_pos, opt_value in enumerate(arr_row):
                    if opt_value is not None:
                        arr_row[n_pos] = round(float(opt_value) + n_index * 0.013, 6)
    return js_curves


def _publish_curve_source(server, h: dict, n_index: int) -> tuple[str, int]:
    """发布一个带独立 HDF5 来源的派生包，并让转换报告的血缘摘要与之一致。

    共享 `publish_source_package` 固定复用同一 HDF5 blob，冻结时三包会被归入同一
    采集组；这里仅替换源材料字节并显式传入其摘要，仍走同一真实/公开发布链。
    """

    path_tmp = server.root / f"curves-src-{uuid.uuid4().hex}"
    path_tmp.mkdir(parents=True, exist_ok=True)
    by_hdf5 = f"HDF5-ARCHIVE-{uuid.uuid4().hex}".encode()
    str_hdf5_sha = hashlib.sha256(by_hdf5).hexdigest()
    str_lerobot_digest = hashlib.sha256(
        f"lerobot-curves-{n_index}-{uuid.uuid4().hex}".encode()).hexdigest()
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
        # 独立 HDF5 归档：文件字节唯一，冻结的采集组才互不合并。
        path_hdf5 = path_tmp / "episode_386.hdf5"
        path_hdf5.write_bytes(by_hdf5)
        raw_pkg = client.create_package()
        raw_ver = client.create_version(raw_pkg.str_package_id, 0,
                                        opt_note="curves export hdf5")
        raw_manifest = client.set_manifest(
            raw_pkg.str_package_id, raw_ver.n_version,
            build_manifest([{"path": path_hdf5.name, "role": "raw",
                             "blob_id": client.upload_file(path_hdf5).str_blob_id}]))
        client.publish_version(raw_pkg.str_package_id, raw_ver.n_version,
                               raw_manifest.str_manifest_digest)

        v_entries = []
        for str_path, by_data in map_files.items():
            path_file = path_tmp / Path(str_path).name
            path_file.write_bytes(by_data)
            v_entries.append({"path": str_path, "role": "raw",
                              "blob_id": client.upload_file(path_file).str_blob_id})
        js_report = {
            "converter": {"name": "hdf5-to-lerobot-v3", "version": "1.0.0"},
            "provenance": {"hdf5_digest": str_hdf5_sha,
                           "lerobot_digest": str_lerobot_digest,
                           "lerobot_content_digest": str_lerobot_digest,
                           "recorder_profile": "recorder-v0-force",
                           "mapping_config_version": "1"},
        }
        path_report = path_tmp / "report.json"
        path_report.write_text(json.dumps(js_report, ensure_ascii=False),
                               encoding="utf-8")
        v_entries.append({"path": "conversion/report.json", "role": "auxiliary",
                          "blob_id": client.upload_file(path_report).str_blob_id})
        package = client.create_package()
        version = client.create_version(
            package.str_package_id, 0, opt_note="curves export source",
            opt_source={"package_id": raw_pkg.str_package_id,
                        "version": raw_ver.n_version})
        manifest = build_manifest(
            v_entries, opt_device="robot-qc", opt_task="task-qc",
            opt_captured_at="2026-09-24T03:00:00Z",
            opt_tags={"converted_by": "hdf5-to-lerobot-v3@1.0.0",
                      "scene": "curves-export"})
        result = client.set_manifest(package.str_package_id, version.n_version,
                                     manifest)
        client.publish_version(package.str_package_id, version.n_version,
                               result.str_manifest_digest)
    return package.str_package_id, version.n_version


def _seed_curve_package(server, h: dict, js_config: dict,
                        str_config_id: str, str_config_digest: str,
                        str_label: str, n_index: int) -> dict:
    """在同一已激活新版配置下造一个带曲线、AWAITING_REVIEW 的包。"""

    js_curves = _curves_for_index(js_config, n_index)
    v_t_us = list(js_curves["t_us"])
    str_source, n_version = _publish_curve_source(server, h, n_index)
    str_preview, n_preview = multimodal.publish_preview_package(
        server, h, str_source, n_version, opt_frame_timestamps_us=v_t_us)
    str_prep = multimodal.prepare_annotation(server, h, str_source, n_version)
    multimodal.complete_preview_task(server, h, str_prep, str_preview, n_preview)
    js_submitted = multimodal.submit_annotation(server, h, str_source, str_label,
                                                v_events=[])
    js_flow = js_submitted.get("workflow") or {}
    assert js_flow.get("state") == "QC_QUEUED", js_flow
    js_task = multimodal.conversion_task(server, h, js_flow["task_id"]).json()
    with StorageClient(server.endpoint, h["Authorization"].split(" ", 1)[1],
                       str_project=server.project) as client:
        info = client.get_version(str_source, js_task["source_version"])
        js_source_version = {"package_id": str_source,
                             "version": js_task["source_version"],
                             "manifest_digest": info.opt_manifest_digest}
    str_qc_pkg, n_qc_ver = multimodal.publish_qc_result(
        server, h, str_source, js_task, js_source_version, js_flow,
        str_config_id, str_config_digest, js_config, opt_curves=js_curves)
    js_flow = multimodal.flow(server, h, str_source)
    assert js_flow["state"] == "AWAITING_REVIEW", js_flow
    return {"package_id": str_source, "source_version": n_version,
            "task_id": js_flow["task_id"], "qc_package": str_qc_pkg,
            "qc_version": n_qc_ver, "curves": js_curves,
            "curves_ref": multimodal.curves_ref(js_curves)}


def _accept_empty_review(server, str_package: str) -> dict:
    js_claim = _request(
        server, "POST", f"/v1/packages/{str_package}/annotation/episodes/0/claim",
        {"purpose": "review"}, n_expected=201).json()
    js_flow = _flow(server, str_package)
    _request(
        server, "POST",
        f"/v1/quality/packages/{str_package}/episodes/0/actions/review",
        {"lease_token": js_claim["lease_token"], "decision": "ACCEPT",
         "reason": "T23 curve export fixture review",
         "expected_revision": js_flow["revision"], "round": js_flow["round"],
         "generation": js_flow["generation"], "qc_ref": js_flow["qc_ref"],
         "empty_event_basis": k_empty_basis, "event_confirmations": []})
    js_flow = _flow(server, str_package)
    assert js_flow["state"] == "APPROVED", js_flow
    assert js_flow["review"]["decision"] == "ACCEPT", js_flow["review"]
    return js_flow


def _confirm_evidence(server, str_package: str, str_control_pkg: str,
                      n_control_version: int, str_batch: str) -> dict:
    js_flow = _flow(server, str_package)
    js_confirmed = _action(server, str_package, "evidence-confirm", {"evidence": {
        "outcome": "success", "control_mode": "teleop_only",
        "control_evidence": [{"package_id": str_control_pkg,
                              "version": n_control_version,
                              "path": "control.json",
                              "coverage": "whole_episode"}],
        "instruction": "抓住杯子",
        "instruction_english": "Grasp the cup",
        "instruction_source": "curves-export-isolation-fixture",
        "english_verified": True,
        "collection_batch_id": str_batch,
        "robot_id": "test-robot", "task_id": "test-task", "scene_id": "test-scene",
    }})
    assert js_confirmed["state"] == "APPROVED", js_confirmed
    js_flow = _flow(server, str_package)
    assert js_flow["training"]["eligible"] is True, js_flow["training"]
    return js_flow


def _publish_control(server, path_tmp: Path) -> tuple[str, int]:
    path_control = path_tmp / "control.json"
    path_control.write_text(
        json.dumps({"mode": "teleop_only", "coverage": "whole_episode",
                    "fixture": True}, ensure_ascii=False) + "\n", encoding="utf-8")
    with StorageClient(server.endpoint,
                       server.headers["Authorization"].split(" ", 1)[1],
                       str_project=server.project) as client:
        blob = client.upload_file(path_control)
        package = client.create_package()
        version = client.create_version(package.str_package_id, 0)
        manifest = client.set_manifest(
            package.str_package_id, version.n_version,
            build_manifest([{"path": "control.json", "role": "raw",
                             "blob_id": blob.str_blob_id}]))
        client.publish_version(package.str_package_id, version.n_version,
                               manifest.str_manifest_digest)
    return package.str_package_id, version.n_version


def _read_blob(server, str_blob_id: str) -> bytes:
    return _request(server, "GET", f"/v1/blobs/{str_blob_id}").content


def _zip_tree(path_zip: Path) -> dict[str, bytes]:
    with zipfile.ZipFile(path_zip) as archive:
        assert archive.testzip() is None
        return {name: archive.read(name) for name in archive.namelist()}


def _assert_no_curves_payload(map_files: dict[str, bytes],
                              v_sidecars: list[bytes],
                              str_context: str) -> None:
    for str_path, by_data in map_files.items():
        assert not str_path.endswith(".curves.json"), (str_context, str_path)
        assert "qc/episodes/" not in str_path, (str_context, str_path)
        for by_sidecar in v_sidecars:
            assert by_data != by_sidecar, (str_context, str_path,
                                           hashlib.sha256(by_data).hexdigest())
        # 报告/清单可带 ref，但任何交付文件都不得包含 sidecar 的 t_us 正文结构。
        assert b'"t_us"' not in by_data, (str_context, str_path)


def test_curves_are_referenced_but_not_exported(server, tmp_path):
    h = server.headers
    # 1) 激活新版质量配置；三个包各用一个独立 HDF5 来源 / 批次。
    js_config = multimodal.project_config()
    js_record = multimodal.create_project_config(server, h, js_config)
    multimodal.activate(server, h, js_record)
    # 复用 fixture 已创建并启用的标签，避免与既有标签 revision 冲突。
    str_label = server.label
    packages = [
        _seed_curve_package(server, h, js_config, js_record["config_id"],
                            js_record["config_digest"], str_label, n_index)
        for n_index in (0, 1, 2)]

    str_control_pkg, n_control_version = _publish_control(server, tmp_path)

    # 3) 每个包：空事件 ACCEPT + control 证据 + 训练资格。
    qc_identities = []
    for n_index, js_pkg in enumerate(packages):
        str_package = js_pkg["package_id"]
        _accept_empty_review(server, str_package)
        _confirm_evidence(server, str_package, str_control_pkg, n_control_version,
                          f"curves-export-batch-{n_index}")
        js_flow = _flow(server, str_package)
        assert js_flow["training"]["eligible"] is True, js_flow["training"]
        js_qc_ref = js_flow["qc_ref"]
        js_qc_info = _request(
            server, "GET",
            f"/v1/packages/{js_qc_ref['package_id']}/versions/{js_qc_ref['version']}").json()
        map_entries = {js_entry["path"]: js_entry
                       for js_entry in js_qc_info["manifest"]["entries"]}
        assert k_curves_path in map_entries, sorted(map_entries)
        assert map_entries[k_curves_path]["role"] == "auxiliary"
        by_report = _read_blob(server, map_entries["qc/episodes/000000.json"]["blob_id"])
        js_report = json.loads(by_report)
        js_curves_ref = js_report.get("curves_ref") or {}
        assert js_curves_ref.get("path") == k_curves_path, js_curves_ref
        by_sidecar = _read_blob(server, map_entries[k_curves_path]["blob_id"])
        assert hashlib.sha256(by_sidecar).hexdigest() == js_curves_ref["sha256"]
        assert len(by_sidecar) == int(js_curves_ref["size"])
        # 源版本（导出实际复制的包）本身没有 QC 审核 sidecar。
        js_source_info = _request(
            server, "GET",
            f"/v1/packages/{str_package}/versions/{js_flow['annotation_version']}").json()
        assert k_curves_path not in {
            js_entry["path"] for js_entry in js_source_info["manifest"]["entries"]}
        qc_identities.append({
            "package_id": str_package,
            "annotation_version": js_flow["annotation_version"],
            "qc_package": js_qc_ref["package_id"],
            "qc_version": js_qc_ref["version"],
            "curves_ref": js_curves_ref,
            "report_bytes": by_report,
            "sidecar_bytes": by_sidecar,
        })

    # 4) 冻结三组；写 UI 暂存（与下载证据包同一 GET 文件集），再停服务离线导出。
    members = [{"package_id": js_pkg["package_id"], "episode_index": 0}
               for js_pkg in packages]
    js_draft = _request(server, "POST", "/v1/training/snapshots",
                        {"name": "curves export isolation",
                         "members": members}).json()
    assert js_draft["state"] == "DRAFT", js_draft
    js_frozen = _request(
        server, "POST", f"/v1/training/snapshots/{js_draft['snapshot_id']}/freeze",
        {"expected_revision": js_draft["revision"]}).json()
    assert js_frozen["state"] == "FROZEN", js_frozen
    str_snapshot = js_frozen["snapshot_id"]
    path_staging = tmp_path / "staging"
    _stage_export(server, str_snapshot, path_staging)
    # 暂存里的 QC manifest 可以保留 pointer；证据报告只能有 curves_ref。
    for js_identity in qc_identities:
        str_qc = js_identity["qc_package"]
        n_ver = int(js_identity["qc_version"])
        path_manifest = path_staging / "manifests" / f"{str_qc}-v{n_ver}.json"
        assert path_manifest.is_file(), path_manifest
        js_manifest = json.loads(path_manifest.read_text(encoding="utf-8"))
        map_entries = {js_entry["path"]: js_entry
                       for js_entry in js_manifest["manifest"]["entries"]}
        assert map_entries[k_curves_path]["blob_id"], map_entries[k_curves_path]
        path_qc_report = path_staging / "evidence" / (
            f"{js_identity['package_id']}-0-qc.json")
        assert path_qc_report.read_bytes() == js_identity["report_bytes"]
        js_report = json.loads(path_qc_report.read_bytes())
        assert js_report.get("curves_ref", {}).get("path") == k_curves_path
        assert "t_us" not in js_report and "series" not in js_report
    # 暂存目录本身也不能有 sidecar 文件。
    v_stage_files = [str(path.relative_to(path_staging))
                     for path in path_staging.rglob("*") if path.is_file()]
    assert not any(str_path.endswith(".curves.json") for str_path in v_stage_files)
    path_stage_zip = tmp_path / "staging-evidence.zip"
    with zipfile.ZipFile(path_stage_zip, "w", compression=zipfile.ZIP_DEFLATED) as archive:
        for path_file in sorted(path_staging.rglob("*")):
            if path_file.is_file():
                archive.write(path_file, str(path_file.relative_to(path_staging)))
    v_sidecars = [js_identity["sidecar_bytes"] for js_identity in qc_identities]
    _assert_no_curves_payload(_zip_tree(path_stage_zip),
                              v_sidecars, "staging zip")

    sp_server.terminate(server.proc)
    path_output = tmp_path / "training-export"
    proc_export = subprocess.run(
        [sys.executable, "-m", "sp_admin", "export-training", "--input", str(path_staging),
         "--output", str(path_output), "--storage-root", str(server.root)],
        capture_output=True, text=True, timeout=60, check=False)
    assert proc_export.returncode == 0, (proc_export.stdout, proc_export.stderr)
    map_output = {str(path.relative_to(path_output)): path.read_bytes()
                  for path in path_output.rglob("*") if path.is_file()}
    _assert_no_curves_payload(map_output, v_sidecars, "export directory")

    js_payload = json.loads(map_output["payload-index.json"])
    assert not any(str_entry["path"].endswith(".curves.json")
                   for str_entry in js_payload["files"])
    str_checksums = map_output["checksums.sha256"].decode()
    assert ".curves.json" not in str_checksums
    for js_identity in qc_identities:
        path_qc = path_output / "evidence" / (
            f"{js_identity['package_id']}-0-qc.json")
        assert path_qc.is_file()
        assert path_qc.read_bytes() == js_identity["report_bytes"]
        js_report = json.loads(path_qc.read_bytes())
        assert js_report.get("curves_ref", {}).get("path") == k_curves_path
        assert js_report["curves_ref"]["sha256"] == js_identity["curves_ref"]["sha256"]
        str_root = f"packages/{js_identity['package_id']}-v{js_identity['annotation_version']}/"
        v_package_files = [str_path for str_path in map_output if str_path.startswith(str_root)]
        assert v_package_files, js_identity
        assert not any(str_path.endswith(".curves.json") for str_path in v_package_files)
        assert all(by_data != js_identity["sidecar_bytes"]
                   for str_path, by_data in map_output.items())

    # 报告仍保留可追溯的 ref；manifest pointer 只允许出现在暂存清单中。
    assert any(b'"curves_ref"' in by_data for by_data in map_output.values())
    assert not any(b'"t_us"' in by_data for by_data in map_output.values())
