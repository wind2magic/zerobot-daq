"""提交与范围四条契约（docs/lerobot-annotation-design.md §4.3/§5）。

- `episode_index` 越界（不在预览索引内）→ claim/draft/submit 都 404；
- 重交同一 episode 只**替换**条目、不增加条目数（预检不再按"条目数 + 1"拒绝）；
- 提交接口的 413 返回结构化数字 `current_entries`/`required_entries`/`limit`；
- 草稿正文超限用独立错误码 `draft_too_large`（不再借用 Manifest 容量码）。
"""

from __future__ import annotations

import types

import pytest
import requests

import sp_server
from tests.test_annotation_prepare_gates import _publish_extra_entry_version
from tests.test_annotation_prepare_retry import _publish_v3_source_with_blobs
from tests.test_annotation_smoke import _program_session, _publish_preview, k_password


# 模块级 gate：缺二进制时跳过；SP_TEST_SERVER_BIN 配错或 SP_REQUIRE_SERVER_BIN=1
#   时为硬错误（语义见 sp_server.server_bin_or_skip）。
sp_server.server_bin_or_skip()


@pytest.fixture(scope="module")
def server(tmp_path_factory):
    path_root = tmp_path_factory.mktemp("annot-submit-limits")
    str_project = sp_server.bootstrap_project("submit-limits", path_root)
    sp_server.bootstrap_user("anna", k_password, [(str_project, True)], path_root)
    proc, str_endpoint = sp_server.launch_distributed_server(
        path_root,
        # 源包 Manifest 4 条 + 1 个 episode 文件 = 准备闸门正好通过（5 ≤ 5）；
        # 提交新增 1 条后正好到上限——重交必须是"替换"，否则会误报 413。
        # 派生包比纯数据集多一个 conversion/report.json 条目，上限相应放宽 1。
        map_extra_env={"MAX_MANIFEST_ENTRIES": "6", "ANNOTATION_MAX_DRAFT_BYTES": "4096"},
        str_log_tag="sp-annot-limits")
    try:
        yield types.SimpleNamespace(endpoint=str_endpoint, root=path_root, project=str_project)
    finally:
        sp_server.terminate(proc)


def _ready_source_with_entries(server, h: dict, str_prefix: str) -> tuple[str, int, list]:
    """发源包（返回其 raw 条目）+ 准备 + 回报 SUCCEEDED，返回 (包, 版本, 条目)。"""
    str_pkg, n_ver, v_entries = _publish_v3_source_with_blobs(server, h)
    res_prep = requests.post(
        f"{server.endpoint}/v1/packages/{str_pkg}/versions/{n_ver}/annotation/prepare",
        headers={**h, "Idempotency-Key": f"{str_prefix}-prep"}, json={}, timeout=30)
    assert res_prep.status_code == 202, res_prep.text
    str_task = res_prep.json()["task_id"]
    str_preview, n_preview = _publish_preview(server, h, str_pkg, n_ver,
                                              "previews/episodes/000000/cam0.mp4")
    requests.post(f"{server.endpoint}/v1/conversions/claim", headers=h,
                  json={"worker_id": "limits-worker"}, timeout=30)
    res_complete = requests.post(
        f"{server.endpoint}/v1/conversions/{str_task}/complete", headers=h, timeout=30,
        json={"worker_id": "limits-worker", "result_package_id": str_preview,
              "result_version": n_preview, "converter_version": "test"})
    assert res_complete.status_code == 200, res_complete.text
    return str_pkg, n_ver, v_entries


def _label_id(server, h: dict) -> str:
    res = requests.put(f"{server.endpoint}/v1/annotation-labels", headers=h, timeout=30,
                       json={"expected_revision": 0,
                             "labels": [{"name": "抓取", "color": "#ff0000", "active": True}]})
    assert res.status_code == 200, res.text
    return next(item["label_id"] for item in res.json()["labels"] if item["name"] == "抓取")


def _claim(server, h: dict, str_pkg: str, n_episode: int = 0) -> tuple[str, int, int]:
    res = requests.post(
        f"{server.endpoint}/v1/packages/{str_pkg}/annotation/episodes/{n_episode}/claim",
        headers=h, json={}, timeout=30)
    assert res.status_code == 201, res.text
    return (res.json()["lease_token"], res.json()["episode_published_version"],
            res.json()["draft_revision"])


def _submit(server, h: dict, str_pkg: str, str_lease: str, str_key: str,
            n_base: int = 0, n_draft_rev: int = 0, n_episode: int = 0) -> requests.Response:
    return requests.post(
        f"{server.endpoint}/v1/packages/{str_pkg}/annotation/episodes/{n_episode}/submit",
        headers={**h, "Idempotency-Key": str_key}, timeout=30,
        json={"lease_token": str_lease, "draft_revision": n_draft_rev,
              "base_episode_published_version": n_base})


def test_out_of_range_episode_is_rejected(server):
    """§5：episode 不在索引范围内 → claim/draft/submit 都 404。"""
    h = _program_session(server)
    str_pkg, _, _ = _ready_source_with_entries(server, h, "oor")

    res_claim = requests.post(
        f"{server.endpoint}/v1/packages/{str_pkg}/annotation/episodes/7/claim",
        headers=h, json={}, timeout=30)
    assert res_claim.status_code == 404, res_claim.text
    assert res_claim.json()["error"]["code"] == "not_found", res_claim.text

    res_draft = requests.put(
        f"{server.endpoint}/v1/packages/{str_pkg}/annotation/episodes/7/draft",
        headers=h, timeout=30,
        json={"lease_token": "0" * 32, "expected_revision": 0, "events": []})
    assert res_draft.status_code == 404, res_draft.text

    res_submit = requests.post(
        f"{server.endpoint}/v1/packages/{str_pkg}/annotation/episodes/7/submit",
        headers={**h, "Idempotency-Key": "oor-submit"}, timeout=30,
        json={"lease_token": "0" * 32, "draft_revision": 0,
              "base_episode_published_version": 0})
    assert res_submit.status_code == 404, res_submit.text


def test_resubmit_replaces_entry_without_growing(server):
    """§4.3：重交同一 episode 只替换条目；预检按"是否替换"判定，不误报 413。"""
    h = _program_session(server)
    str_pkg, n_ver, _ = _ready_source_with_entries(server, h, "rep")

    n_last = 0
    for n_round in (1, 2):
        str_lease, n_base, n_draft_rev = _claim(server, h, str_pkg)
        res_submit = _submit(server, h, str_pkg, str_lease, f"rep-submit-{n_round}", n_base,
                            n_draft_rev)
        assert res_submit.status_code == 201, res_submit.text
        n_last = res_submit.json()["version"]
    assert n_last == n_ver + 2


def test_submit_capacity_error_has_structured_digits(server):
    """§4.3：提交触发条目上限时 413 附当前/所需/上限三个数字。"""
    h = _program_session(server)
    str_pkg, n_ver, v_entries = _ready_source_with_entries(server, h, "digits")
    # 源包再发一版追加一个 auxiliary 条目（不改 raw 指纹）→ 最新 5 条，提交必然新增第 6 条。
    _publish_extra_entry_version(server, h, str_pkg, n_ver, v_entries,
                                 "previews/extra.json", "auxiliary")
    str_lease, n_base, n_draft_rev = _claim(server, h, str_pkg)
    res_submit = _submit(server, h, str_pkg, str_lease, "digits-submit", n_base, n_draft_rev)
    assert res_submit.status_code == 413, res_submit.text
    js_error = res_submit.json()
    assert js_error["error"]["code"] == "manifest_capacity_exceeded", js_error
    assert js_error["limit"] == 6, js_error
    assert js_error["required_entries"] > js_error["limit"], js_error
    assert js_error["current_entries"] >= 6, js_error


def test_draft_too_large_uses_dedicated_code(server):
    """§4.3：草稿超限返回 413 `draft_too_large`（不再借用 `manifest_capacity_exceeded`）。"""
    h = _program_session(server)
    str_pkg, _, _ = _ready_source_with_entries(server, h, "big")
    str_label = _label_id(server, h)
    str_lease, _, _ = _claim(server, h, str_pkg)
    v_events = [{"event_id": f"e{n}", "kind": "point", "label_id": str_label,
                 "start_us": n * 1000, "end_us": n * 1000, "note": "x" * 300}
                for n in range(20)]
    res_draft = requests.put(
        f"{server.endpoint}/v1/packages/{str_pkg}/annotation/episodes/0/draft",
        headers=h, timeout=30,
        json={"lease_token": str_lease, "expected_revision": 0, "events": v_events})
    assert res_draft.status_code == 413, res_draft.text
    assert res_draft.json()["error"]["code"] == "draft_too_large", res_draft.text
