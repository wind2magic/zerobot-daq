"""时间标注后端端到端冒烟（distributed，docs/lerobot-annotation-design.md §5/§6）。

只依赖已编译的 storage-server：项目/账号经引导子命令建立，源包与预览包经公开
上传/发布接口创建。真实预览转换器需要 LeRobot v3 解析库与 ffmpeg（本环境通常
缺失），因此本用例用一个"已发布的预览包 + 索引"代替转换产物，并通过公开的
Worker 接口把预览转换任务回报为 SUCCEEDED——这只绕过媒体生成，不绕过服务端的
任何标注状态机、校验或提交原子性。

覆盖：能力识别、标签 CAS、准备幂等、领取排他/轮换、草稿修订号、提交发布新版本、
历史读取与媒体 Range 语义。
"""

from __future__ import annotations

import base64
import json
import types
from pathlib import Path

import pytest
import requests

import sp_server
k_password = "annotation-smoke-pw-01"

# 模块级 gate：缺二进制时跳过；SP_TEST_SERVER_BIN 配错或 SP_REQUIRE_SERVER_BIN=1
#   时为硬错误（语义见 sp_server.server_bin_or_skip）。
sp_server.server_bin_or_skip()


@pytest.fixture(scope="module")
def server(tmp_path_factory):
    path_root = tmp_path_factory.mktemp("annot-storage")
    str_project = sp_server.bootstrap_project("annot", path_root)
    # §11：媒体播放未绑定请求项目——第二个项目用于验证 project_id 参数优先于会话当前项目
    # （跨项目播放第一项目素材），同一账号同时获授两个项目。
    str_project_alt = sp_server.bootstrap_project("annot-alt", path_root)
    sp_server.bootstrap_user(
        "anna", k_password, [(str_project, True), (str_project_alt, True)], path_root)
    proc, str_endpoint = sp_server.launch_distributed_server(
        path_root, str_log_tag="sp-annot-server")
    try:
        yield types.SimpleNamespace(endpoint=str_endpoint, root=path_root, project=str_project,
                                    project_alt=str_project_alt)
    finally:
        sp_server.terminate(proc)


def _program_session(server) -> dict:
    res = requests.post(f"{server.endpoint}/v1/auth/login", timeout=30,
                        json={"username": "anna", "password": k_password, "client": "program"})
    assert res.status_code == 200, res.text
    str_session = res.json()["session_token"]
    res_project = requests.post(
        f"{server.endpoint}/v1/auth/project", timeout=30,
        headers={"Authorization": f"Bearer {str_session}"},
        json={"project_id": server.project})
    assert res_project.status_code == 200, res_project.text
    return {"Authorization": f"Bearer {str_session}"}


def _browser_session(server) -> tuple[dict, str]:
    """浏览器登录：返回 (Cookie 头, csrf)。

    Cookie 带 Secure，Python cookiejar 不会经明文 HTTP 回传，故手动取出 Cookie 值
    以 Cookie 头发送（与 test_web_auth_integration 一致）。
    """
    res_login = requests.post(f"{server.endpoint}/v1/auth/login", timeout=30,
                              json={"username": "anna", "password": k_password,
                                    "client": "browser"})
    assert res_login.status_code == 200, res_login.text
    str_cookie = res_login.headers["Set-Cookie"].split(";", 1)[0]
    return {"Cookie": str_cookie}, res_login.json()["csrf_token"]


def _browser_select_project(server, hdr_cookie: dict, str_csrf: str, str_project: str) -> str:
    """切换浏览器会话的当前项目；返回刷新后的 csrf。"""
    res_select = requests.post(f"{server.endpoint}/v1/auth/project", timeout=30,
                               headers={**hdr_cookie, "X-CSRF-Token": str_csrf},
                               json={"project_id": str_project})
    assert res_select.status_code == 200, res_select.text
    return res_select.json().get("csrf_token", str_csrf)


def _publish_v3_source(server, h: dict) -> tuple[str, int]:
    """上传并发布一个 LeRobot v3 形状的源包；返回 (package_id, version)。"""
    from sp_client.client import StorageClient
    from sp_client.manifest import build_manifest

    with StorageClient(server.endpoint, h["Authorization"].split(" ", 1)[1],
                       str_project=server.project) as client:
        v_uploaded = {}
        for str_path, by_data in {
            "ds/meta/info.json": json.dumps({
                "codebase_version": "v3.0", "fps": 30,
                "features": {"observation.images.cam0": {"dtype": "video"}}}).encode(),
            "ds/meta/episodes/chunk-000/file-000.parquet": b"episodes-parquet",
            "ds/data/chunk-000/file-000.parquet": b"data-parquet",
            "ds/videos/cam0/chunk-000/file-000.mp4": b"\x00\x00\x00\x18ftypmp42video",
        }.items():
            path_tmp = server.root / "upload-tmp"
            path_tmp.mkdir(exist_ok=True)
            path_file = path_tmp / Path(str_path).name
            path_file.write_bytes(by_data)
            v_uploaded[str_path] = client.upload_file(path_file)
        # 0-7：派生包必须带内转标记、source 指向 HDF5 归档并携带转换报告。
        v_entries, js_tags, js_source = sp_server.derive_materials(
            client, [{"path": p, "role": "raw", "blob_id": b.str_blob_id}
                     for p, b in v_uploaded.items()])
        pkg = client.create_package()
        ver = client.create_version(pkg.str_package_id, 0, opt_note="annot source",
                                    opt_source=js_source)
        js_manifest = build_manifest(
            v_entries,
            opt_device="robot-annot", opt_task="task-annot",
            opt_captured_at="2026-09-24T03:00:00Z", opt_tags={**js_tags, "scene": "annot"})
        res_manifest = client.set_manifest(pkg.str_package_id, ver.n_version, js_manifest)
        client.publish_version(pkg.str_package_id, ver.n_version, res_manifest.str_manifest_digest)
        return pkg.str_package_id, ver.n_version


def _publish_preview(server, h: dict, str_source_package: str, n_source_version: int,
                     str_camera_data_path: str,
                     opt_frame_timestamps_us: list[int] | None = None) -> tuple[str, int]:
    """发布一个预览包（索引 + 一路相机视频 + raw 锚点）；返回 (package_id, version)。

    `opt_frame_timestamps_us` 是 opt-in：默认仍写旧索引的 `[33333, 66666, 1000000]`
    （三十帧、1 s），所有既有调用方逐字不变。传入时按「首帧为 0」的逐帧相对时间
    写索引（B3 曲线夹具需要与 sidecar 的 `t_us` 同轴），帧数与时长从该数组推导，
    仍走真实索引校验/发布 HTTP，不新增路由或 mock。
    """
    from sp_client.client import StorageClient
    from sp_client.manifest import build_manifest

    if opt_frame_timestamps_us is None:
        n_frame_count = 30
        n_duration_us = 1_000_000
        v_frame_timestamps_us = [33333, 66666, 1000000]
    else:
        v_frame_timestamps_us = [int(n_value) for n_value in opt_frame_timestamps_us]
        if not v_frame_timestamps_us:
            raise ValueError("opt_frame_timestamps_us 不能为空")
        n_frame_count = len(v_frame_timestamps_us)
        # 末帧展示一个标称间隔，且不低于旧的 1 s：既有的 100000..900000 事件
        # 夹具仍能通过 episode 时长上界校验；时长本身不参与曲线对齐。
        n_duration_us = max(1_000_000, v_frame_timestamps_us[-1] + (
            v_frame_timestamps_us[-1] - v_frame_timestamps_us[-2]
            if len(v_frame_timestamps_us) > 1 else 33333))

    js_index = {
        "schema_version": 1,
        "source": {"package_id": str_source_package, "version": n_source_version},
        "cameras": ["cam0"],
        "episodes": [{"episode_index": 0, "frame_count": n_frame_count,
                      "duration_us": n_duration_us,
                      "frame_timestamps_us": v_frame_timestamps_us,
                      "cameras": {"cam0": str_camera_data_path}}],
    }
    with StorageClient(server.endpoint, h["Authorization"].split(" ", 1)[1],
                       str_project=server.project) as client:
        path_tmp = server.root / "preview-tmp"
        path_tmp.mkdir(exist_ok=True)
        path_index = path_tmp / "index.json"
        path_index.write_text(json.dumps(js_index), encoding="utf-8")
        blob_index = client.upload_file(path_index)
        path_mp4 = path_tmp / "cam0.mp4"
        by_mp4 = bytes(range(256)) * 40
        path_mp4.write_bytes(by_mp4)
        blob_mp4 = client.upload_file(path_mp4)
        # raw 锚点：引用源包 info.json 的 Blob（重新上传同内容以简化）。
        path_info = path_tmp / "info.json"
        path_info.write_bytes(json.dumps({
            "codebase_version": "v3.0", "fps": 30,
            "features": {"observation.images.cam0": {"dtype": "video"}}}).encode())
        blob_info = client.upload_file(path_info)
        pkg = client.create_package()
        ver = client.create_version(pkg.str_package_id, 0, opt_note="preview")
        js_manifest = build_manifest(
            [{"path": "meta/info.json", "role": "raw", "blob_id": blob_info.str_blob_id},
             {"path": "previews/index.json", "role": "auxiliary", "blob_id": blob_index.str_blob_id},
             {"path": str_camera_data_path, "role": "auxiliary", "blob_id": blob_mp4.str_blob_id}],
            opt_device="robot-annot", opt_task="task-annot")
        res_manifest = client.set_manifest(pkg.str_package_id, ver.n_version, js_manifest)
        client.publish_version(pkg.str_package_id, ver.n_version, res_manifest.str_manifest_digest)
        return pkg.str_package_id, ver.n_version


def test_annotation_full_flow(server):
    h = _program_session(server)
    exercise_annotation_flow(server, h)


def test_annotation_media_project_param(server):
    """§11：媒体路由可选 project_id 仅用于寻址；参数优先、会话不变、越权统一 404。

    覆盖：缺省参数沿用会话当前项目（(b) 旧行为）、授权项目参数 200（(a)）、
    跨项目参数优先于会话当前项目、参数不改会话、未授权/非浏览器会话统一 404（(c)）。
    """
    h = _program_session(server)
    # 在第一项目（server.project）内建立一个可读的预览包。
    str_source, n_version = _publish_v3_source(server, h)
    js_prep = requests.post(
        f"{server.endpoint}/v1/packages/{str_source}/versions/{n_version}/annotation/prepare",
        headers={**h, "Idempotency-Key": "prep-media-project"}, json={}, timeout=30).json()
    str_preview, n_preview_version = _publish_preview(
        server, h, str_source, n_version, "previews/episodes/000000/cam0.mp4")
    requests.post(f"{server.endpoint}/v1/conversions/claim", headers=h,
                  json={"worker_id": "media-worker"}, timeout=30)
    res_complete = requests.post(
        f"{server.endpoint}/v1/conversions/{js_prep['task_id']}/complete", headers=h, timeout=30,
        json={"worker_id": "media-worker", "result_package_id": str_preview,
              "result_version": n_preview_version, "converter_version": "test"})
    assert res_complete.status_code == 200, res_complete.text

    str_media_url = (f"{server.endpoint}/v1/annotation-previews/{str_preview}"
                     f"/versions/{n_preview_version}/episodes/0/cameras/cam0")

    hdr_cookie, str_csrf = _browser_session(server)
    str_csrf = _browser_select_project(server, hdr_cookie, str_csrf, server.project)

    # (b) 缺省参数：按会话当前项目（第一项目）寻址，旧行为不变 → 200。
    res_default = requests.get(str_media_url, headers=hdr_cookie, timeout=30)
    assert res_default.status_code == 200, res_default.text

    # (a) 授权项目参数：显式 project_id=第一项目 → 200。
    res_same = requests.get(f"{str_media_url}?project_id={server.project}",
                            headers=hdr_cookie, timeout=30)
    assert res_same.status_code == 200, res_same.text
    assert res_same.headers["Content-Type"] == "video/mp4"

    # 把会话当前项目切到第二项目；缺省请求此时寻址第二项目 → 预览不可见。
    str_csrf = _browser_select_project(server, hdr_cookie, str_csrf, server.project_alt)
    res_default_alt = requests.get(str_media_url, headers=hdr_cookie, timeout=30)
    assert res_default_alt.status_code == 404, res_default_alt.text

    # 参数优先：当前项目为第二项目，project_id=第一项目 → 200（跨项目播放）。
    res_cross = requests.get(f"{str_media_url}?project_id={server.project}",
                             headers=hdr_cookie, timeout=30)
    assert res_cross.status_code == 200, res_cross.text

    # 参数不修改会话：当前项目仍为第二项目。
    res_session = requests.get(f"{server.endpoint}/v1/auth/session",
                               headers=hdr_cookie, timeout=30)
    assert res_session.status_code == 200, res_session.text
    assert res_session.json()["current_project_id"] == server.project_alt, res_session.text

    # (c) 未授权项目：统一 404（不泄露项目是否存在）。
    res_denied = requests.get(f"{str_media_url}?project_id={'deadbeef' * 4}",
                              headers=hdr_cookie, timeout=30)
    assert res_denied.status_code == 404, res_denied.text

    # 非浏览器会话不得使用 project_id 参数 → 同样 404。
    res_program = requests.get(f"{str_media_url}?project_id={server.project}",
                               headers=h, timeout=30)
    assert res_program.status_code == 404, res_program.text

    # (d) 会话尚未选择当前项目时，授权项目参数仍可用（§3.2：先授权再设请求上下文，
    # 不先触发 project_required）。全新浏览器会话的 current_project_id 为 null。
    hdr_cookie_new, _str_csrf_new = _browser_session(server)
    res_no_current = requests.get(f"{str_media_url}?project_id={server.project}",
                                  headers=hdr_cookie_new, timeout=30)
    assert res_no_current.status_code == 200, res_no_current.text
    # 参数冲突（显式 X-Project-ID 与 query 不同）→ 400 invalid_request，不静默择一。
    res_conflict = requests.get(f"{str_media_url}?project_id={server.project}",
                                headers={**hdr_cookie_new, "X-Project-ID": server.project_alt},
                                timeout=30)
    assert res_conflict.status_code == 400, res_conflict.text
    assert res_conflict.json()["error"]["code"] == "invalid_request", res_conflict.text
    # 其他路由不泛化 query 覆盖：?project_id= 对非媒体路由无效果（仍按会话当前项目）。
    res_non_media = requests.get(
        f"{server.endpoint}/v1/packages?project_id={server.project_alt}",
        headers={**hdr_cookie_new, "X-Project-ID": server.project}, timeout=30)
    assert res_non_media.status_code == 200, res_non_media.text


def exercise_annotation_flow(server, h: dict) -> None:
    """标注全链路（两种后端共用）。server 需含 endpoint/root/project。"""
    str_source, n_version = _publish_v3_source(server, h)

    # 1) 能力识别：合法 v3 源包 enabled=true，准备状态 UNPREPARED。
    res_cap = requests.get(
        f"{server.endpoint}/v1/packages/{str_source}/versions/{n_version}/annotation",
        headers=h, timeout=30)
    assert res_cap.status_code == 200, res_cap.text
    js_cap = res_cap.json()
    assert js_cap["enabled"] is True, js_cap
    assert js_cap["preparation"]["state"] == "UNPREPARED", js_cap

    # 非 v3（无 meta/info.json）的候选版本：enabled=false 且给出原因。
    pkg_plain = requests.post(f"{server.endpoint}/v1/packages", headers={**h, "Idempotency-Key": "plain-1"},
                              json={}, timeout=30).json()
    from sp_client.client import StorageClient
    from sp_client.manifest import build_manifest
    with StorageClient(server.endpoint, h["Authorization"].split(" ", 1)[1],
                       str_project=server.project) as client:
        path_tmp = server.root / "plain"
        path_tmp.mkdir(exist_ok=True)
        (path_tmp / "x.bin").write_bytes(b"x")
        blob = client.upload_file(path_tmp / "x.bin")
        ver_plain = client.create_version(pkg_plain["package_id"], 0, opt_note="plain")
        mf = build_manifest([{"path": "raw/x.bin", "role": "raw", "blob_id": blob.str_blob_id}])
        rm = client.set_manifest(pkg_plain["package_id"], ver_plain.n_version, mf)
        client.publish_version(pkg_plain["package_id"], ver_plain.n_version, rm.str_manifest_digest)
    js_bad = requests.get(
        f"{server.endpoint}/v1/packages/{pkg_plain['package_id']}/versions/{ver_plain.n_version}/annotation",
        headers=h, timeout=30).json()
    assert js_bad["enabled"] is False and js_bad["reason"], js_bad

    # 2) 标签 CRUD 与修订号 CAS。
    js_labels = requests.get(f"{server.endpoint}/v1/annotation-labels", headers=h, timeout=30).json()
    assert js_labels["revision"] == 0 and js_labels["labels"] == []
    res_put = requests.put(f"{server.endpoint}/v1/annotation-labels", headers=h, timeout=30,
                           json={"expected_revision": 0,
                                 "labels": [{"name": "抓取", "color": "#ff0000", "active": True},
                                            {"name": "放置", "color": "#00ff00", "active": True}]})
    assert res_put.status_code == 200, res_put.text
    js_after = res_put.json()
    assert js_after["revision"] == 1 and len(js_after["labels"]) == 2
    assert all(len(item["label_id"]) == 32 for item in js_after["labels"])
    # 响应不保证标签顺序；按名称定位（不依赖后端排序）。
    str_label_id = next(item["label_id"] for item in js_after["labels"]
                        if item["name"] == "抓取")
    # 陈旧修订号 → 409 label_conflict。
    res_conflict = requests.put(
        f"{server.endpoint}/v1/annotation-labels", headers=h, timeout=30,
        json={"expected_revision": 0, "labels": [{"name": "x", "color": "#123456"}]})
    assert res_conflict.status_code == 409
    assert res_conflict.json()["error"]["code"] == "label_conflict"

    # 3) 准备：创建预览转换任务（幂等），状态 QUEUED。
    res_prep = requests.post(
        f"{server.endpoint}/v1/packages/{str_source}/versions/{n_version}/annotation/prepare",
        headers={**h, "Idempotency-Key": "prep-1"}, json={}, timeout=30)
    assert res_prep.status_code == 202, res_prep.text
    js_prep = res_prep.json()
    assert js_prep["state"] == "QUEUED" and js_prep["task_id"]
    str_task = js_prep["task_id"]
    # 幂等重放：同幂等键返回同一任务。
    js_prep2 = requests.post(
        f"{server.endpoint}/v1/packages/{str_source}/versions/{n_version}/annotation/prepare",
        headers={**h, "Idempotency-Key": "prep-1"}, json={}, timeout=30).json()
    assert js_prep2["task_id"] == str_task

    # 准备未就绪时领取必须被拒绝。
    res_claim_early = requests.post(
        f"{server.endpoint}/v1/packages/{str_source}/annotation/episodes/0/claim",
        headers=h, json={}, timeout=30)
    assert res_claim_early.status_code == 409, res_claim_early.text

    # 4) 用公开 Worker 接口把任务回报为 SUCCEEDED，结果指向我们的预览包。
    str_camera_path = "previews/episodes/000000/cam0.mp4"
    str_preview, n_preview_version = _publish_preview(server, h, str_source, n_version,
                                                      str_camera_path)
    res_claim_task = requests.post(f"{server.endpoint}/v1/conversions/claim", headers=h,
                                   json={"worker_id": "smoke-worker"}, timeout=30)
    assert res_claim_task.status_code == 200, res_claim_task.text
    res_complete = requests.post(
        f"{server.endpoint}/v1/conversions/{str_task}/complete", headers=h, timeout=30,
        json={"worker_id": "smoke-worker", "result_package_id": str_preview,
              "result_version": n_preview_version, "converter_version": "test"})
    assert res_complete.status_code == 200, res_complete.text

    # 状态推进为 READY（懒状态机校验预览包与索引一致性）。
    js_ready = requests.get(
        f"{server.endpoint}/v1/packages/{str_source}/versions/{n_version}/annotation",
        headers=h, timeout=30).json()
    assert js_ready["preparation"]["state"] == "READY", js_ready
    assert js_ready["preparation"]["preview_package_id"] == str_preview

    # 浏览器预览索引分段：摘要不传每集帧时间戳，单集端点只传当前集。
    res_preview = requests.get(
        f"{server.endpoint}/v1/packages/{str_source}/versions/{n_version}/annotation/preview",
        headers=h, timeout=30)
    assert res_preview.status_code == 200, res_preview.text
    js_preview = res_preview.json()
    assert js_preview["source_version"] == n_version, js_preview
    assert js_preview["episodes"][0]["episode_index"] == 0, js_preview
    assert "frame_timestamps_us" not in js_preview["episodes"][0], js_preview
    assert js_preview["episodes"][0]["frame_count"] == 30, js_preview
    res_preview_episode = requests.get(
        f"{server.endpoint}/v1/packages/{str_source}/versions/{n_version}"
        "/annotation/episodes/0/preview", headers=h, timeout=30)
    assert res_preview_episode.status_code == 200, res_preview_episode.text
    js_preview_episode = res_preview_episode.json()["episode"]
    assert js_preview_episode["frame_timestamps_us"] == [33333, 66666, 1000000], js_preview_episode
    assert requests.get(
        f"{server.endpoint}/v1/packages/{str_source}/versions/{n_version}"
        "/annotation/episodes/99/preview", headers=h, timeout=30).status_code == 404
    assert requests.get(
        f"{server.endpoint}/v1/packages/{str_source}/versions/{n_version + 1}"
        "/annotation/preview", headers=h, timeout=30).status_code == 409

    # 5) 领取 → 草稿 → 提交。
    res_claim = requests.post(
        f"{server.endpoint}/v1/packages/{str_source}/annotation/episodes/0/claim",
        headers=h, json={}, timeout=30)
    assert res_claim.status_code == 201, res_claim.text
    js_claim = res_claim.json()
    assert js_claim["draft_revision"] == 0 and js_claim["episode_published_version"] == 0
    assert js_claim["draft"] == []
    str_lease = js_claim["lease_token"]
    # A2-a（§11.1）：claim 响应带 episode 对象；此刻既无草稿也无已发布标注，
    # 因此由最新已发布内容初始化后各字段为 null。
    assert "episode" in js_claim, js_claim
    assert js_claim["episode"]["instruction"] is None, js_claim["episode"]
    assert js_claim["episode"]["outcome"] is None, js_claim["episode"]
    js_episode = {"ontology_version": "event_v2.0",
                  "instruction": {"text": "把红色杯子放到盒子里。", "lang": "zh",
                                  "source": "annotator"},
                  "outcome": "success"}

    js_events = [{"event_id": "e1", "kind": "interval", "label_id": str_label_id,
                  "start_us": 100000, "end_us": 900000, "note": "抓取物体"},
                 {"event_id": "e2", "kind": "point", "label_id": str_label_id,
                  "start_us": 1000000, "end_us": 1000000}]
    res_draft = requests.put(
        f"{server.endpoint}/v1/packages/{str_source}/annotation/episodes/0/draft", headers=h,
        timeout=30, json={"lease_token": str_lease, "expected_revision": 0, "events": js_events,
                          "episode": js_episode})
    assert res_draft.status_code == 200, res_draft.text
    assert res_draft.json()["draft_revision"] == 1

    # 陈旧修订号 → 409 draft_conflict。
    res_draft_stale = requests.put(
        f"{server.endpoint}/v1/packages/{str_source}/annotation/episodes/0/draft", headers=h,
        timeout=30, json={"lease_token": str_lease, "expected_revision": 0, "events": []})
    assert res_draft_stale.status_code == 409
    assert res_draft_stale.json()["error"]["code"] == "draft_conflict"

    # 非法事件（区间起点不小于终点）→ 422 invalid_annotation。
    res_bad = requests.put(
        f"{server.endpoint}/v1/packages/{str_source}/annotation/episodes/0/draft", headers=h,
        timeout=30, json={"lease_token": str_lease, "expected_revision": 1, "events": [
            {"event_id": "x", "kind": "interval", "label_id": str_label_id,
             "start_us": 900000, "end_us": 100000}]})
    assert res_bad.status_code == 422
    assert res_bad.json()["error"]["code"] == "invalid_annotation"

    # episode 记录同样在**草稿阶段**校验（§11.1）：未知字段 422（修复"草稿里有、发布后没有"）。
    res_bad_episode = requests.put(
        f"{server.endpoint}/v1/packages/{str_source}/annotation/episodes/0/draft", headers=h,
        timeout=30, json={"lease_token": str_lease, "expected_revision": 1, "events": js_events,
                          "episode": {"whatever": 1}})
    assert res_bad_episode.status_code == 422, res_bad_episode.text
    assert res_bad_episode.json()["error"]["code"] == "invalid_annotation"

    # §6.3：失败原因取服务端固定词表（自造取值 422，而不是静默接受）。
    res_bad_reason = requests.put(
        f"{server.endpoint}/v1/packages/{str_source}/annotation/episodes/0/draft", headers=h,
        timeout=30, json={"lease_token": str_lease, "expected_revision": 1, "events": js_events,
                          "episode": {"outcome": "failure",
                                      "failures": [{"reason": "not_in_vocab"}]}})
    assert res_bad_reason.status_code == 422, res_bad_reason.text
    assert res_bad_reason.json()["error"]["code"] == "invalid_annotation"

    res_submit = requests.post(
        f"{server.endpoint}/v1/packages/{str_source}/annotation/episodes/0/submit",
        headers={**h, "Idempotency-Key": "submit-1"}, timeout=30,
        json={"lease_token": str_lease, "draft_revision": 1,
              "base_episode_published_version": 0})
    assert res_submit.status_code == 201, res_submit.text
    js_submit = res_submit.json()
    assert js_submit["version"] == n_version + 1 and js_submit["manifest_digest"]
    assert js_submit["submission_id"] and js_submit["published_at"]
    n_new_version = js_submit["version"]

    # 新版本的 source 指向**提交前的发布头**（标注设计 §6 第 4 步）。
    js_new_ver = requests.get(
        f"{server.endpoint}/v1/packages/{str_source}/versions/{n_new_version}",
        headers=h, timeout=30).json()
    assert js_new_ver.get("source") == {"package_id": str_source, "version": n_version}, \
        f"新版本 source 未指向提交前发布头：{js_new_ver.get('source')}"

    # A2-a（§11.1）：提交一律写 v2 路径，且**不得**留下同 episode 的 v1 条目。
    # §6 第 4 步：提交必须把包发布头推进到新版本（否则后续提交会复用版本号）。
    assert js_new_ver.get("latest_version") == n_new_version, js_new_ver.get("latest_version")
    v_new_paths = [e.get("path") for e in (js_new_ver.get("manifest") or {}).get("entries") or []]
    assert "annotations/lerobot_events/v2/episode-000000.jsonl" in v_new_paths, v_new_paths
    assert "annotations/lerobot_events/v1/episode-000000.jsonl" not in v_new_paths, v_new_paths

    # 幂等重放：同幂等键返回同一版本。
    js_replay = requests.post(
        f"{server.endpoint}/v1/packages/{str_source}/annotation/episodes/0/submit",
        headers={**h, "Idempotency-Key": "submit-1"}, timeout=30,
        json={"lease_token": str_lease, "draft_revision": 1,
              "base_episode_published_version": 0}).json()
    assert js_replay["version"] == n_new_version

    # 同键不同内容必须 409 idempotency_conflict（标注设计已知差异 1：原先只按键回放，
    # 同键异内容会静默返回旧结果）。
    res_conflict = requests.post(
        f"{server.endpoint}/v1/packages/{str_source}/annotation/episodes/0/submit",
        headers={**h, "Idempotency-Key": "submit-1"}, timeout=30,
        json={"lease_token": str_lease, "draft_revision": 2,
              "base_episode_published_version": 0})
    assert res_conflict.status_code == 409, res_conflict.text
    assert res_conflict.json()["error"]["code"] == "idempotency_conflict", res_conflict.text

    # 6) 历史读取：新版本 manifest 含标注路径；事件与固化名称正确。
    res_eps = requests.get(
        f"{server.endpoint}/v1/packages/{str_source}/versions/{n_new_version}"
        f"/annotation/episodes/0", headers=h, timeout=30)
    assert res_eps.status_code == 200, res_eps.text
    js_eps = res_eps.json()
    assert js_eps["published_version"] == n_new_version
    assert len(js_eps["events"]) == 2
    assert js_eps["events"][0]["label_name"] == "抓取"
    assert js_eps["events"][0]["start_us"] == 100000
    # A2-a（§11.1）：GET 的 episode 对象取自 v2 首行 episode 记录（提交时由草稿带入）。
    assert js_eps["episode"]["outcome"] == "success", js_eps["episode"]
    assert js_eps["episode"]["ontology_version"] == "event_v2.0"
    assert js_eps["episode"]["instruction"]["text"] == "把红色杯子放到盒子里。"
    # 旧版本（提交前）无标注条目：空事件、published_version=0。
    js_old = requests.get(
        f"{server.endpoint}/v1/packages/{str_source}/versions/{n_version}"
        f"/annotation/episodes/0", headers=h, timeout=30).json()
    assert js_old["events"] == [] and js_old["published_version"] == 0
    # 无条目的旧版本：episode 上转换形状（各字段 null）。
    assert js_old["episode"]["instruction"] is None and js_old["episode"]["outcome"] is None

    # 7) 媒体接口：真实 Range 语义。
    res_media = requests.get(
        f"{server.endpoint}/v1/annotation-previews/{str_preview}/versions/{n_preview_version}"
        f"/episodes/0/cameras/cam0", headers=h, timeout=30)
    assert res_media.status_code == 200, res_media.text
    assert res_media.headers["Content-Type"] == "video/mp4"
    assert res_media.headers["Accept-Ranges"] == "bytes"
    assert int(res_media.headers["Content-Length"]) == len(res_media.content)
    res_range = requests.get(
        f"{server.endpoint}/v1/annotation-previews/{str_preview}/versions/{n_preview_version}"
        f"/episodes/0/cameras/cam0", headers={**h, "Range": "bytes=10-19"}, timeout=30)
    assert res_range.status_code == 206, res_range.text
    assert res_range.content == res_media.content[10:20]
    res_head = requests.head(
        f"{server.endpoint}/v1/annotation-previews/{str_preview}/versions/{n_preview_version}"
        f"/episodes/0/cameras/cam0", headers=h, timeout=30)
    assert res_head.status_code == 200 and res_head.content == b""
    # 未知相机：404。
    res_missing = requests.get(
        f"{server.endpoint}/v1/annotation-previews/{str_preview}/versions/{n_preview_version}"
        f"/episodes/0/cameras/nope", headers=h, timeout=30)
    assert res_missing.status_code == 404

    # 8) A2-b（§4.4/§5）：带 review 的二次提交、独立审核决策与 reviews 两端点。
    # 服务端的"当前已发布标注摘要"= 该版本 Manifest 里标注条目的 sha256。
    js_ann_entry = next(e for e in js_new_ver["manifest"]["entries"]
                        if e["path"] == "annotations/lerobot_events/v2/episode-000000.jsonl")
    str_old_digest = js_ann_entry["sha256"]
    assert len(str_old_digest) == 64

    res_claim2 = requests.post(
        f"{server.endpoint}/v1/packages/{str_source}/annotation/episodes/0/claim",
        headers=h, json={}, timeout=30)
    assert res_claim2.status_code == 201, res_claim2.text
    js_claim2 = res_claim2.json()
    str_lease2 = js_claim2["lease_token"]
    n_rev2 = js_claim2["draft_revision"]
    js_events2 = [dict(js_events[0], note="抓取物体（复核修正）"), js_events[1]]
    res_draft2 = requests.put(
        f"{server.endpoint}/v1/packages/{str_source}/annotation/episodes/0/draft", headers=h,
        timeout=30, json={"lease_token": str_lease2, "expected_revision": n_rev2,
                          "events": js_events2})
    assert res_draft2.status_code == 200, res_draft2.text
    n_rev2 = res_draft2.json()["draft_revision"]

    # 8a) submit 的 review 只接受 ADJUST/RELABEL；ACCEPT 属独立接口 → 422 invalid_review。
    res_bad_review = requests.post(
        f"{server.endpoint}/v1/packages/{str_source}/annotation/episodes/0/submit",
        headers={**h, "Idempotency-Key": "submit-r-bad"}, timeout=30,
        json={"lease_token": str_lease2, "draft_revision": n_rev2,
              "base_episode_published_version": n_new_version,
              "review": {"decision": "ACCEPT"}})
    assert res_bad_review.status_code == 422, res_bad_review.text
    assert res_bad_review.json()["error"]["code"] == "invalid_review"

    # 8b) QC 依据过期（qc_ref.annotation_digest 与服务端当前已发布摘要不符）→ 409 qc_stale，
    #     草稿保留（随后仍能用同一草稿修订号提交）。
    res_stale = requests.post(
        f"{server.endpoint}/v1/packages/{str_source}/annotation/episodes/0/submit",
        headers={**h, "Idempotency-Key": "submit-r-stale"}, timeout=30,
        json={"lease_token": str_lease2, "draft_revision": n_rev2,
              "base_episode_published_version": n_new_version,
              "review": {"decision": "RELABEL", "rule_ids": ["R06"],
                         "reason": "证据窗口被遮挡",
                         "qc_ref": {"package_id": str_source, "version": n_new_version,
                                    "annotation_digest": "0" * 64}}})
    assert res_stale.status_code == 409, res_stale.text
    assert res_stale.json()["error"]["code"] == "qc_stale"

    # 8c) 正常带 review 的提交：审核记录与源包新版本在同一次 apply 内写入。
    res_submit2 = requests.post(
        f"{server.endpoint}/v1/packages/{str_source}/annotation/episodes/0/submit",
        headers={**h, "Idempotency-Key": "submit-r-1"}, timeout=30,
        json={"lease_token": str_lease2, "draft_revision": n_rev2,
              "base_episode_published_version": n_new_version,
              "review": {"decision": "RELABEL", "rule_ids": ["R06"],
                         "adjust_basis": "evidence",
                         "reason": "证据窗口被遮挡，事件边界修正",
                         "qc_ref": {"package_id": str_source, "version": n_new_version,
                                    "annotation_digest": str_old_digest}}})
    assert res_submit2.status_code == 201, res_submit2.text
    js_submit2 = res_submit2.json()
    assert js_submit2["version"] == n_new_version + 1
    n_v3 = js_submit2["version"]

    res_reviews = requests.get(
        f"{server.endpoint}/v1/packages/{str_source}/annotation/episodes/0/reviews",
        headers=h, timeout=30)
    assert res_reviews.status_code == 200, res_reviews.text
    js_reviews = res_reviews.json()
    assert len(js_reviews["items"]) == 1, js_reviews
    js_r1 = js_reviews["items"][0]
    assert js_r1["review_seq"] == 1 and js_r1["decision"] == "RELABEL"
    assert js_r1["rule_ids"] == ["R06"] and js_r1["adjust_basis"] == "evidence"
    # 服务端填写字段：reviewer_id/annotator_id/双摘要/submission_id/created_at。
    assert js_r1["reviewer_id"] and js_r1["created_at"], js_r1
    assert js_r1["old_annotation_digest"] == str_old_digest, js_r1
    assert js_r1["new_annotation_digest"] != str_old_digest, js_r1
    assert js_r1["submission_id"] == js_submit2["submission_id"], js_r1
    # reviewer_id 是会话用户；本次提交的作者（annotator_id）在审核记录里是"上一次提交者"。
    assert js_r1["reviewer_id"] == js_r1["annotator_id"] or js_r1["annotator_id"] == ""

    # 8d) 独立审核决策（不改事件）：ACCEPT → review_seq 递增；同键同指纹重放、异内容 409。
    res_claim3 = requests.post(
        f"{server.endpoint}/v1/packages/{str_source}/annotation/episodes/0/claim",
        headers=h, json={}, timeout=30)
    assert res_claim3.status_code == 201, res_claim3.text
    str_lease3 = res_claim3.json()["lease_token"]
    str_reviews_url = (f"{server.endpoint}/v1/packages/{str_source}"
                       f"/annotation/episodes/0/reviews")
    js_review_body = {"lease_token": str_lease3, "decision": "ACCEPT", "rule_ids": ["R06"],
                      "reason": "证据窗口遮挡已确认，标注无误"}
    res_review = requests.post(str_reviews_url, headers={**h, "Idempotency-Key": "review-1"},
                               timeout=30, json=js_review_body)
    assert res_review.status_code == 201, res_review.text
    js_review = res_review.json()
    assert js_review["review_seq"] == 2 and js_review["review_id"], js_review
    assert js_review["recorded_at"], js_review
    res_review_replay = requests.post(str_reviews_url,
                                      headers={**h, "Idempotency-Key": "review-1"}, timeout=30,
                                      json=js_review_body)
    assert res_review_replay.status_code == 201, res_review_replay.text
    assert res_review_replay.json()["review_id"] == js_review["review_id"]
    res_review_conflict = requests.post(
        str_reviews_url, headers={**h, "Idempotency-Key": "review-1"}, timeout=30,
        json={**js_review_body, "decision": "ESCALATE"})
    assert res_review_conflict.status_code == 409, res_review_conflict.text
    assert res_review_conflict.json()["error"]["code"] == "idempotency_conflict"

    js_reviews2 = requests.get(str_reviews_url, headers=h, timeout=30).json()
    assert [r["review_seq"] for r in js_reviews2["items"]] == [1, 2], js_reviews2
    assert js_reviews2["items"][1]["decision"] == "ACCEPT"
    # 独立决策不改事件：前后摘要一致。
    assert js_reviews2["items"][1]["old_annotation_digest"] ==         js_reviews2["items"][1]["new_annotation_digest"]

    # 8e) 提交内容与基准已发布内容相同（未改事件却带 review）→ **422 invalid_review**。
    #     评审 P2-6：此前该分支的状态码被映射成默认 409；且旧用例只用空事件集，
    #     恒走 201，根本没覆盖这条分支。这里把 8c 已发布的同一组事件（js_events2）原样写回
    #     草稿，序列化结果与基准逐字节相同，才真正命中"内容相同"判定。
    res_claim4 = requests.post(
        f"{server.endpoint}/v1/packages/{str_source}/annotation/episodes/0/claim",
        headers=h, json={}, timeout=30)
    str_lease4 = res_claim4.json()["lease_token"]
    n_rev4 = res_claim4.json()["draft_revision"]
    js_draft4 = requests.put(
        f"{server.endpoint}/v1/packages/{str_source}/annotation/episodes/0/draft", headers=h,
        timeout=30,
        json={"lease_token": str_lease4, "expected_revision": n_rev4, "events": js_events2})
    assert js_draft4.status_code == 200, js_draft4.text
    n_rev4 = js_draft4.json()["draft_revision"]
    res_same = requests.post(
        f"{server.endpoint}/v1/packages/{str_source}/annotation/episodes/0/submit",
        headers={**h, "Idempotency-Key": "submit-r-same"}, timeout=30,
        json={"lease_token": str_lease4, "draft_revision": n_rev4,
              "base_episode_published_version": n_v3,
              "review": {"decision": "ADJUST", "adjust_basis": "visual"}})
    assert res_same.status_code == 422, res_same.text
    assert res_same.json()["error"]["code"] == "invalid_review"

    # 9) c1（方案 §11.8）：同一个幂等键分别用于 submit 与 reviews 时**互不回放**。
    str_shared_key = "shared-key-across-interfaces"
    res_claim5 = requests.post(
        f"{server.endpoint}/v1/packages/{str_source}/annotation/episodes/0/claim",
        headers=h, json={}, timeout=30)
    assert res_claim5.status_code == 201, res_claim5.text
    js_claim5 = res_claim5.json()
    res_draft5 = requests.put(
        f"{server.endpoint}/v1/packages/{str_source}/annotation/episodes/0/draft", headers=h,
        timeout=30, json={"lease_token": js_claim5["lease_token"],
                          "expected_revision": js_claim5["draft_revision"],
                          "events": [dict(js_events[0], note="c1 幂等隔离检查"), js_events[1]]})
    assert res_draft5.status_code == 200, res_draft5.text
    res_submit5 = requests.post(
        f"{server.endpoint}/v1/packages/{str_source}/annotation/episodes/0/submit",
        headers={**h, "Idempotency-Key": str_shared_key}, timeout=30,
        json={"lease_token": js_claim5["lease_token"],
              "draft_revision": res_draft5.json()["draft_revision"],
              "base_episode_published_version": js_claim5["episode_published_version"]})
    assert res_submit5.status_code == 201, res_submit5.text
    assert "version" in res_submit5.json() and "review_id" not in res_submit5.json()

    # 同键走独立审核接口：必须真的写出审核记录，而不是回放上面那次提交的响应。
    res_claim6 = requests.post(
        f"{server.endpoint}/v1/packages/{str_source}/annotation/episodes/0/claim",
        headers=h, json={}, timeout=30)
    assert res_claim6.status_code == 201, res_claim6.text
    res_review_shared = requests.post(
        f"{server.endpoint}/v1/packages/{str_source}/annotation/episodes/0/reviews",
        headers={**h, "Idempotency-Key": str_shared_key}, timeout=30,
        json={"lease_token": res_claim6.json()["lease_token"], "decision": "ACCEPT",
              "reason": "c1 隔离检查：同键跨接口不得回放提交结果"})
    assert res_review_shared.status_code == 201, res_review_shared.text
    js_review_shared = res_review_shared.json()
    assert "review_id" in js_review_shared and "review_seq" in js_review_shared, js_review_shared
    assert "version" not in js_review_shared and "manifest_digest" not in js_review_shared, \
        js_review_shared

    # 10) c5：按 episode 列出状态（审核队列的数据来源）。
    res_episodes = requests.get(
        f"{server.endpoint}/v1/packages/{str_source}/annotation/episodes", headers=h, timeout=30)
    assert res_episodes.status_code == 200, res_episodes.text
    js_episodes = res_episodes.json()
    assert [e["episode_index"] for e in js_episodes["items"]] == [0], js_episodes
    assert js_episodes["next_cursor"] is None
    js_ep0 = js_episodes["items"][0]
    assert js_ep0["episode_published_version"] >= n_new_version, js_ep0
    assert js_ep0["review_seq"] >= 1, js_ep0
    assert js_ep0["annotator_id"], js_ep0
    assert js_ep0["has_draft"] is False, js_ep0
    # 绝不返回令牌或草稿正文；只给展示名与到期时间。
    str_item = json.dumps(js_ep0, ensure_ascii=False)
    assert "lease_token" not in str_item and "draft" not in js_ep0, js_ep0
    assert js_ep0["lease"].get("display_name"), js_ep0


def test_annotation_lease_is_exclusive(server):
    """同一 episode 的排他领取：第二个用户租约有效时收到 lease_conflict。"""
    h = _program_session(server)
    str_source, n_version = _publish_v3_source(server, h)
    # 建立并直接置 READY（复用上述流程的简化版）。
    js_prep = requests.post(
        f"{server.endpoint}/v1/packages/{str_source}/versions/{n_version}/annotation/prepare",
        headers={**h, "Idempotency-Key": "prep-lease"}, json={}, timeout=30).json()
    str_task = js_prep["task_id"]
    str_camera_path = "previews/episodes/000000/cam0.mp4"
    str_preview, n_pv = _publish_preview(server, h, str_source, n_version, str_camera_path)
    requests.post(f"{server.endpoint}/v1/conversions/claim", headers=h,
                  json={"worker_id": "w"}, timeout=30)
    requests.post(f"{server.endpoint}/v1/conversions/{str_task}/complete", headers=h, timeout=30,
                  json={"worker_id": "w", "result_package_id": str_preview,
                        "result_version": n_pv, "converter_version": "t"})
    res_claim = requests.post(
        f"{server.endpoint}/v1/packages/{str_source}/annotation/episodes/0/claim",
        headers=h, json={}, timeout=30)
    assert res_claim.status_code == 201, res_claim.text
    # 同一用户重新领取：成功且轮换令牌（旧令牌失效）。
    str_old_lease = res_claim.json()["lease_token"]
    res_reclaim = requests.post(
        f"{server.endpoint}/v1/packages/{str_source}/annotation/episodes/0/claim",
        headers=h, json={}, timeout=30)
    assert res_reclaim.status_code == 201
    str_new_lease = res_reclaim.json()["lease_token"]
    assert str_new_lease != str_old_lease
    # 旧令牌写草稿 → 409 lease_conflict。
    res_stale = requests.put(
        f"{server.endpoint}/v1/packages/{str_source}/annotation/episodes/0/draft", headers=h,
        timeout=30, json={"lease_token": str_old_lease, "expected_revision": 0, "events": []})
    assert res_stale.status_code == 409
    assert res_stale.json()["error"]["code"] == "lease_conflict"


def test_annotation_review_pagination_http(server):
    """SR1110-R04：真实 HTTP 上按 limit=1 翻完静态审核集合，必须无遗漏、无重复。

    旧实现把 next_cursor 推进到"最后扫描到"的序号（含本页窥视但未返回的记录）：
    序号 1..N、limit=1 时会返回 1、3、5…。这里先建立 N 条连续审核记录，再逐页合并，
    断言结果恰为 1..N，且 next_cursor 每页严格推进、最后一页为 null。
    """
    h = _program_session(server)
    str_source, n_version = _publish_v3_source(server, h)
    # 建立并置 READY（与 test_annotation_lease_is_exclusive 同一简化路径）。
    js_prep = requests.post(
        f"{server.endpoint}/v1/packages/{str_source}/versions/{n_version}/annotation/prepare",
        headers={**h, "Idempotency-Key": "prep-review-page"}, json={}, timeout=30).json()
    str_task = js_prep["task_id"]
    str_preview, n_pv = _publish_preview(
        server, h, str_source, n_version, "previews/episodes/000000/cam0.mp4")
    requests.post(f"{server.endpoint}/v1/conversions/claim", headers=h,
                  json={"worker_id": "w-page"}, timeout=30)
    res_complete = requests.post(
        f"{server.endpoint}/v1/conversions/{str_task}/complete", headers=h, timeout=30,
        json={"worker_id": "w-page", "result_package_id": str_preview,
              "result_version": n_pv, "converter_version": "t"})
    assert res_complete.status_code == 200, res_complete.text

    # 静态集合：连续写入 N 条独立审核记录（review_seq = 1..N）。
    n_reviews = 5
    for n_seq in range(1, n_reviews + 1):
        res_claim = requests.post(
            f"{server.endpoint}/v1/packages/{str_source}/annotation/episodes/0/claim",
            headers=h, json={}, timeout=30)
        assert res_claim.status_code == 201, res_claim.text
        res_review = requests.post(
            f"{server.endpoint}/v1/packages/{str_source}/annotation/episodes/0/reviews",
            headers={**h, "Idempotency-Key": f"review-page-{n_seq}"}, timeout=30,
            json={"lease_token": res_claim.json()["lease_token"], "decision": "ACCEPT",
                  "reason": f"分页静态集合第 {n_seq} 条"})
        assert res_review.status_code == 201, res_review.text
        assert res_review.json()["review_seq"] == n_seq, res_review.text

    str_url = (f"{server.endpoint}/v1/packages/{str_source}"
               f"/annotation/episodes/0/reviews")

    def _walk(n_limit: int) -> list[int]:
        """按 limit 翻到底，返回逐页合并的 review_seq；顺带断言游标严格推进。"""
        v_seqs: list[int] = []
        v_cursors: list[str] = []
        str_cursor = None
        for _ in range(n_reviews * 2 + 2):  # 有界：静态集合翻完必然在此页数内终止
            params = {"limit": n_limit}
            if str_cursor is not None:
                params["cursor"] = str_cursor
            res = requests.get(str_url, headers=h, params=params, timeout=30)
            assert res.status_code == 200, res.text
            js_page = res.json()
            # 每页不得超过 limit；静态集合无损坏记录，非末页应为满页或至多一页余量。
            assert len(js_page["items"]) <= n_limit, js_page
            v_seqs.extend(item["review_seq"] for item in js_page["items"])
            str_next = js_page["next_cursor"]
            if str_next is None:
                return v_seqs
            assert str_next not in v_cursors, f"next_cursor 未推进：{str_next}"
            v_cursors.append(str_next)
            str_cursor = str_next
        pytest.fail("审核分页未在预期页数内终止")

    v_expected = list(range(1, n_reviews + 1))
    assert _walk(1) == v_expected, "limit=1 逐页合并必须无遗漏、无重复"
    assert _walk(2) == v_expected, "limit=2 逐页合并必须无遗漏、无重复"

    # limit 覆盖全量：恰好一页，next_cursor 为 null。
    js_single = requests.get(str_url, headers=h, params={"limit": 50}, timeout=30).json()
    assert [item["review_seq"] for item in js_single["items"]] == v_expected, js_single
    assert js_single["next_cursor"] is None, js_single

    # 绑定错误的游标仍返回 400 invalid_request（真实 HTTP 的游标校验）。
    str_foreign_cursor = base64.urlsafe_b64encode(
        b"other-package|0:1").decode("ascii").rstrip("=")
    res_bad = requests.get(str_url, headers=h,
                           params={"limit": 1, "cursor": str_foreign_cursor}, timeout=30)
    assert res_bad.status_code == 400, res_bad.text
    assert res_bad.json()["error"]["code"] == "invalid_request", res_bad.text
