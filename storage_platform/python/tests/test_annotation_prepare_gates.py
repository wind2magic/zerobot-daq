"""准备工作区前的判定闸门（docs/lerobot-annotation-design.md §1/§4.3）。

三条契约（此前都不成立）：
- 标注命名空间被非 annotation 条目占用 → **能力检查即报冲突**（原先要等提交才失败）；
- 创建工作区前检查 `当前条目数 + 未出现过的 episode 数 ≤ MAX_MANIFEST_ENTRIES` → 413 带结构化数字；
- 首期 episode 上限：`claim` 也复核（原先只有 READY 后的能力接口按索引判）；
  转换任务把上限下发给 Worker，超出即在**转码前**失败。
"""

from __future__ import annotations

import json
import types
from pathlib import Path

import pytest
import requests

import sp_server
from tests.test_annotation_prepare_retry import _publish_v3_source_with_blobs
from tests.test_annotation_smoke import _program_session, k_password


# 模块级 gate：缺二进制时跳过；SP_TEST_SERVER_BIN 配错或 SP_REQUIRE_SERVER_BIN=1
#   时为硬错误（语义见 sp_server.server_bin_or_skip）。
sp_server.server_bin_or_skip()


@pytest.fixture(scope="module")
def server(tmp_path_factory):
    path_root = tmp_path_factory.mktemp("annot-gates")
    str_project = sp_server.bootstrap_project("gates", path_root)
    sp_server.bootstrap_user("anna", k_password, [(str_project, True)], path_root)
    proc, str_endpoint = sp_server.launch_distributed_server(
        path_root,
        map_extra_env={"MAX_MANIFEST_ENTRIES": "4", "ANNOTATION_MAX_EPISODES": "1"},
        str_log_tag="sp-annot-gates")
    try:
        yield types.SimpleNamespace(endpoint=str_endpoint, root=path_root, project=str_project)
    finally:
        sp_server.terminate(proc)


@pytest.fixture(scope="module")
def server_roomy(tmp_path_factory):
    """条目上限放宽、但首期 episode 上限仍为 1：用于验证 claim 的规模复核。"""
    path_root = tmp_path_factory.mktemp("annot-gates-roomy")
    str_project = sp_server.bootstrap_project("roomy", path_root)
    sp_server.bootstrap_user("anna", k_password, [(str_project, True)], path_root)
    proc, str_endpoint = sp_server.launch_distributed_server(
        path_root, map_extra_env={"ANNOTATION_MAX_EPISODES": "1"},
        str_log_tag="sp-annot-roomy")
    try:
        yield types.SimpleNamespace(endpoint=str_endpoint, root=path_root, project=str_project)
    finally:
        sp_server.terminate(proc)


def _publish_extra_entry_version(server, h: dict, str_pkg: str, n_parent: int,
                                 v_entries: list, str_extra_path: str, str_role: str) -> int:
    """在同一包上再发一版，追加一个指定路径/角色的条目（用于制造命名空间冲突）。"""
    from sp_client.client import StorageClient
    from sp_client.manifest import build_manifest

    with StorageClient(server.endpoint, h["Authorization"].split(" ", 1)[1],
                       str_project=server.project) as client:
        path_tmp = server.root / "extra-entry.txt"
        path_tmp.write_bytes(b"conflicting-entry")
        blob = client.upload_file(path_tmp)
        v_new = list(v_entries) + [{"path": str_extra_path, "role": str_role,
                                    "blob_id": blob.str_blob_id}]
        v_new, js_tags, js_source = sp_server.derive_materials(client, v_new)
        ver = client.create_version(str_pkg, n_parent, opt_note="conflict entry",
                                    opt_source=js_source)
        js_manifest = build_manifest(v_new, opt_device="robot-annot", opt_task="task-annot",
                                     opt_tags=js_tags)
        res = client.set_manifest(str_pkg, ver.n_version, js_manifest)
        client.publish_version(str_pkg, ver.n_version, res.str_manifest_digest)
        return ver.n_version


def _publish_preview_two_episodes(server, h: dict, str_pkg: str, n_ver: int) -> tuple[str, int]:
    """发布一个含 **2 个 episode** 的预览包（用于触发首期规模上限）。"""
    from sp_client.client import StorageClient
    from sp_client.manifest import build_manifest

    with StorageClient(server.endpoint, h["Authorization"].split(" ", 1)[1],
                       str_project=server.project) as client:
        path_tmp = server.root / "preview2-tmp"
        path_tmp.mkdir(exist_ok=True)
        v_entries = []
        v_episodes = []
        for n_index in (0, 1):
            str_rel = f"previews/episodes/{n_index:06d}/cam0.mp4"
            path_mp4 = path_tmp / f"cam0-{n_index}.mp4"
            path_mp4.write_bytes(bytes(range(256)) * 40)
            blob_mp4 = client.upload_file(path_mp4)
            v_entries.append({"path": str_rel, "role": "auxiliary",
                              "blob_id": blob_mp4.str_blob_id})
            v_episodes.append({"episode_index": n_index, "frame_count": 30,
                               "duration_us": 1_000_000,
                               "frame_timestamps_us": [33333, 66666, 1000000],
                               "cameras": {"cam0": str_rel}})
        path_info = path_tmp / "info.json"
        path_info.write_bytes(json.dumps({
            "codebase_version": "v3.0", "fps": 30,
            "features": {"observation.images.cam0": {"dtype": "video"}}}).encode())
        blob_info = client.upload_file(path_info)
        js_index = {"schema_version": 1,
                    "source": {"package_id": str_pkg, "version": n_ver},
                    "cameras": ["cam0"],
                    "episodes": v_episodes}
        path_index = path_tmp / "index.json"
        path_index.write_text(json.dumps(js_index), encoding="utf-8")
        blob_index = client.upload_file(path_index)
        v_entries.append({"path": "meta/info.json", "role": "raw",
                          "blob_id": blob_info.str_blob_id})
        v_entries.append({"path": "previews/index.json", "role": "auxiliary",
                          "blob_id": blob_index.str_blob_id})
        pkg = client.create_package()
        ver = client.create_version(pkg.str_package_id, 0, opt_note="preview2")
        js_manifest = build_manifest(v_entries, opt_device="robot-annot", opt_task="task-annot")
        res = client.set_manifest(pkg.str_package_id, ver.n_version, js_manifest)
        client.publish_version(pkg.str_package_id, ver.n_version, res.str_manifest_digest)
        return pkg.str_package_id, ver.n_version


def test_capability_reports_annotation_namespace_conflict(server):
    """§4.3：非 annotation 条目占了标注命名空间 → 能力检查即报冲突、准备直接 409。"""
    h = _program_session(server)
    str_pkg, n_ver, v_entries = _publish_v3_source_with_blobs(server, h)
    n_conflict = _publish_extra_entry_version(
        server, h, str_pkg, n_ver, v_entries,
        "annotations/lerobot_events/v1/hijacked.jsonl", "auxiliary")

    js_cap = requests.get(
        f"{server.endpoint}/v1/packages/{str_pkg}/versions/{n_conflict}/annotation",
        headers=h, timeout=30).json()
    assert js_cap["enabled"] is False, js_cap
    assert "命名空间" in js_cap.get("reason", ""), js_cap

    res_prep = requests.post(
        f"{server.endpoint}/v1/packages/{str_pkg}/versions/{n_conflict}/annotation/prepare",
        headers={**h, "Idempotency-Key": f"conflict-{str_pkg}"}, json={}, timeout=30)
    assert res_prep.status_code == 409, res_prep.text
    assert res_prep.json()["error"]["code"] == "invalid_state", res_prep.text


def test_prepare_rejected_with_structured_capacity_digits(server):
    """§4.3：准备工作区前按条目上限判定，413 附当前/所需/上限三个数字。"""
    h = _program_session(server)
    str_pkg, n_ver, _ = _publish_v3_source_with_blobs(server, h)
    res_prep = requests.post(
        f"{server.endpoint}/v1/packages/{str_pkg}/versions/{n_ver}/annotation/prepare",
        headers={**h, "Idempotency-Key": f"cap-{str_pkg}"}, json={}, timeout=30)
    assert res_prep.status_code == 413, res_prep.text
    js_error = res_prep.json()
    assert js_error["error"]["code"] == "manifest_capacity_exceeded", js_error
    assert js_error["limit"] == 4, js_error
    assert js_error["required_entries"] > js_error["limit"], js_error
    # 派生包另带一个非数据集条目（conversion/report.json），故当前条目数为 5。
    assert js_error["current_entries"] == 5, js_error


def test_claim_rechecks_episode_cap(server_roomy):
    """§1：claim 复核首期规模——预览索引有 2 个 episode 而上限为 1 时必须拒绝。"""
    server = server_roomy  # 该用例用条目上限放宽的实例，避免先撞容量闸门
    h = _program_session(server)
    str_pkg, n_ver, _ = _publish_v3_source_with_blobs(server, h)
    res_prep = requests.post(
        f"{server.endpoint}/v1/packages/{str_pkg}/versions/{n_ver}/annotation/prepare",
        headers={**h, "Idempotency-Key": f"cap2-{str_pkg}"}, json={}, timeout=30)
    assert res_prep.status_code == 202, res_prep.text
    str_task = res_prep.json()["task_id"]
    str_preview, n_preview = _publish_preview_two_episodes(server, h, str_pkg, n_ver)
    requests.post(f"{server.endpoint}/v1/conversions/claim", headers=h,
                  json={"worker_id": "gate-worker"}, timeout=30)
    res_complete = requests.post(
        f"{server.endpoint}/v1/conversions/{str_task}/complete", headers=h, timeout=30,
        json={"worker_id": "gate-worker", "result_package_id": str_preview,
              "result_version": n_preview, "converter_version": "test"})
    assert res_complete.status_code == 200, res_complete.text

    res_claim = requests.post(
        f"{server.endpoint}/v1/packages/{str_pkg}/annotation/episodes/0/claim",
        headers=h, json={}, timeout=30)
    assert res_claim.status_code == 409, res_claim.text
    assert "上限" in res_claim.json()["error"]["message"], res_claim.text


def test_capability_rejects_direct_upload_without_internal_conversion(server):
    """0-7：直接上传的 LeRobot v3 包（无内转标记/转换报告/来源）不得进入标注。"""
    from sp_client.client import StorageClient
    from sp_client.manifest import build_manifest

    h = _program_session(server)
    with StorageClient(server.endpoint, h["Authorization"].split(" ", 1)[1],
                       str_project=server.project) as client:
        v_entries = []
        for str_path, by_data in {
            "ds/meta/info.json": json.dumps({
                "codebase_version": "v3.0", "fps": 30,
                "features": {"observation.images.cam0": {"dtype": "video"}}}).encode(),
            "ds/meta/episodes/chunk-000/file-000.parquet": b"episodes-parquet",
            "ds/data/chunk-000/file-000.parquet": b"data-parquet",
            "ds/videos/cam0/chunk-000/file-000.mp4": b"\x00\x00\x00\x18ftypmp42video",
        }.items():
            path_tmp = server.root / "direct-upload"
            path_tmp.mkdir(exist_ok=True)
            path_file = path_tmp / Path(str_path).name
            path_file.write_bytes(by_data)
            blob = client.upload_file(path_file)
            v_entries.append({"path": str_path, "role": "raw", "blob_id": blob.str_blob_id})
        # 故意不加 converted_by 标记、不发 source、不带转换报告
        pkg = client.create_package()
        ver = client.create_version(pkg.str_package_id, 0, opt_note="direct upload")
        js_manifest = build_manifest(v_entries, opt_device="robot-annot", opt_task="task-annot")
        res = client.set_manifest(pkg.str_package_id, ver.n_version, js_manifest)
        client.publish_version(pkg.str_package_id, ver.n_version, res.str_manifest_digest)
        str_pkg, n_ver = pkg.str_package_id, ver.n_version

    res_cap = requests.get(
        f"{server.endpoint}/v1/packages/{str_pkg}/versions/{n_ver}/annotation",
        headers=h, timeout=30)
    assert res_cap.status_code == 200, res_cap.text
    js_cap = res_cap.json()
    assert js_cap["enabled"] is False, js_cap
    assert "hdf5-to-lerobot-v3" in js_cap.get("reason", ""), js_cap
    assert set(js_cap.keys()) == {"enabled", "package_id", "version", "reason"}, js_cap
