"""`ai_task_plan` 的纯解析测试：闭键、边界、身份/时间/类型一致性与错误保密。

全部为内存字典；不联网、不读密钥、不调用模型、不访问真实项目数据。
"""

from __future__ import annotations

import copy
import sys
from pathlib import Path

import pytest

k_repo_root = Path(__file__).resolve().parents[2]
for str_path in (str(k_repo_root / "python"), str(k_repo_root / "worker")):
    if str_path not in sys.path:
        sys.path.insert(0, str_path)

from sp_worker import ai_task_plan as plan

k_task_id = "1" * 32
k_window_id = "2" * 32
k_label_interval = "9" * 32
k_label_point = "8" * 32
k_qc_event_1 = "a" * 32
k_qc_event_2 = "b" * 32
k_source_digest = "a" * 64
k_preview_digest = "b" * 64
k_index_sha = "d" * 64
k_camera_sha = "f" * 64
k_input_digest = "1" * 64
k_raw_digest = "2" * 64
k_annotation_path = "annotations/episode_000007.jsonl"
k_annotation_sha = "4" * 64
k_label_name = "pick"
k_object_id = "obj-1"


def _snapshot(task_kind: str = plan.k_task_annotation) -> dict:
    js = {
        "task_id": k_task_id,
        "window_id": k_window_id,
        "task_kind": task_kind,
        "episode_id": "7",
        "start_us": 200_000,
        "end_us": 600_000,
        "source": {
            "package_id": "pkg-source",
            "version": 3,
            "manifest_digest": k_source_digest,
        },
        "preview": {
            "package_id": "pkg-preview",
            "version": 4,
            "manifest_digest": k_preview_digest,
        },
        "preview_source_version": 1,
        "preview_index": {"blob_id": "c" * 32, "sha256": k_index_sha},
        "camera": {
            "camera_key": "front",
            "preview_blob_id": "e" * 32,
            "preview_sha256": k_camera_sha,
        },
        "input_manifest_digest": k_input_digest,
        "workspace_raw_digest": k_raw_digest,
        "model_profile": {
            "protocol": "openai_response",
            "output_mode": "prompt_json",
            "base_url": "https://api.openai.com/v1",
            "model": "gpt-4o-mini",
            "expected_response_model": "gpt-4o-mini-2024",
            "max_output_tokens": 1024,
            "temperature": 0.2,
            "chat_token_field": "max_tokens",
        },
        "labels": {
            "interval": [k_label_interval],
            "point": [],
        },
        "label_names": {k_label_interval: k_label_name},
        "arms": ["left", "both"],
        "qc_segments": [],
        "qc_annotation": None,
    }
    if task_kind == plan.k_task_qc:
        js["labels"] = {}
        js["label_names"] = {}
        js["arms"] = []
        js["qc_segments"] = [
            {
                "event_id": k_qc_event_2,
                "kind": "interval",
                "label_id": k_label_interval,
                "label_name": k_label_name,
                "start_us": 350_000,
                "end_us": 500_000,
                "attrs": {"arm": None, "object_id": None},
            },
            {
                "event_id": k_qc_event_1,
                "kind": "interval",
                "label_id": k_label_interval,
                "label_name": k_label_name,
                "start_us": 220_000,
                "end_us": 300_000,
                "attrs": {"arm": "left", "object_id": k_object_id},
            },
        ]
        js["qc_annotation"] = {
            "path": k_annotation_path,
            "blob_id": "3" * 32,
            "sha256": k_annotation_sha,
        }
    return js


def _unique_ids(n_count: int, n_seed: int = 0) -> list:
    return [format(n_seed * 1_000_000 + n_index, "032x")
            for n_index in range(n_count)]


def _qc_segments(n_count: int, n_start: int = 210_000,
                 n_end: int = 220_000) -> list:
    return [{
        "event_id": str_id,
        "kind": "interval",
        "label_id": k_label_interval,
        "label_name": k_label_name,
        "start_us": n_start,
        "end_us": n_end,
        "attrs": {"arm": None, "object_id": None},
    } for str_id in _unique_ids(n_count)]


def _set_path(js: dict, v_path: tuple, value) -> None:
    node = js
    for str_key in v_path[:-1]:
        node = node[str_key]
    node[v_path[-1]] = value


def test_annotation_snapshot_normalizes() -> None:
    parsed = plan.parse_execution_snapshot(_snapshot())
    assert parsed.task_id == k_task_id
    assert parsed.window_id == k_window_id
    assert parsed.task_kind == plan.k_task_annotation
    assert parsed.episode_id == "7"
    assert (parsed.start_us, parsed.end_us) == (200_000, 600_000)
    assert parsed.source == plan.PinnedSource(
        "pkg-source", 3, k_source_digest)
    assert parsed.preview == plan.PinnedPreview(
        "pkg-preview", 4, k_preview_digest)
    assert parsed.preview_source_version == 1
    assert parsed.preview_source_version != parsed.source.version
    assert parsed.preview_index == plan.PinnedPreviewIndex(
        "c" * 32, k_index_sha)
    assert parsed.camera == plan.PinnedCamera(
        "front", "e" * 32, k_camera_sha)
    assert parsed.model_profile.protocol == "responses"
    assert parsed.model_profile.base_url == "https://api.openai.com/v1"
    assert parsed.model_profile.model == "gpt-4o-mini"
    assert parsed.model_profile.expected_response_model == \
        "gpt-4o-mini-2024"
    assert parsed.model_profile.max_output_tokens == 1024
    assert parsed.model_profile.temperature == 0.2
    assert parsed.model_profile.chat_token_field == "max_tokens"
    assert dict(parsed.labels) == {
        "interval": (k_label_interval,), "point": ()}
    assert dict(parsed.label_names) == {k_label_interval: k_label_name}
    assert parsed.arms == ("both", "left")
    assert parsed.qc_segments == ()
    assert parsed.qc_annotation is None


def test_annotation_snapshot_accepts_empty_label_set() -> None:
    """标注计划允许没有任何预设标签：两类都为空、label_names 也空。"""
    js = _snapshot()
    js["labels"] = {"interval": [], "point": []}
    js["label_names"] = {}

    parsed = plan.parse_execution_snapshot(js)

    assert dict(parsed.labels) == {"interval": (), "point": ()}
    assert dict(parsed.label_names) == {}
    assert parsed.arms == ("both", "left")
    assert parsed.qc_segments == ()
    assert parsed.qc_annotation is None


def test_qc_snapshot_normalizes_and_sorts_segments() -> None:
    parsed = plan.parse_execution_snapshot(_snapshot(plan.k_task_qc))
    assert parsed.task_kind == plan.k_task_qc
    assert parsed.labels == {}
    assert parsed.label_names == {}
    assert parsed.arms == ()
    assert [segment.event_id for segment in parsed.qc_segments] == [
        k_qc_event_1, k_qc_event_2]
    assert parsed.qc_segments[0] == plan.QcSegment(
        event_id=k_qc_event_1,
        kind="interval",
        label_id=k_label_interval,
        label_name=k_label_name,
        start_us=220_000,
        end_us=300_000,
        attrs=plan.QcAttrs(arm="left", object_id=k_object_id),
    )
    assert parsed.qc_segments[1].attrs == plan.QcAttrs(
        arm=None, object_id=None)
    assert parsed.qc_annotation == plan.QcAnnotation(
        k_annotation_path, "3" * 32, k_annotation_sha)


@pytest.mark.parametrize("str_protocol", [
    "responses", "openai_response", "chat_completions"])
def test_supported_protocols_normalize(str_protocol: str) -> None:
    js = _snapshot()
    js["model_profile"]["protocol"] = str_protocol
    parsed = plan.parse_execution_snapshot(js)
    expected = ("responses" if str_protocol == "openai_response"
                else str_protocol)
    assert parsed.model_profile.protocol == expected


@pytest.mark.parametrize("str_token_field", [
    "max_tokens", "max_completion_tokens"])
def test_responses_accepts_supported_chat_token_fields(
        str_token_field: str) -> None:
    js = _snapshot()
    js["model_profile"]["chat_token_field"] = str_token_field
    parsed = plan.parse_execution_snapshot(js)
    assert parsed.model_profile.chat_token_field == str_token_field


@pytest.mark.parametrize("str_token_field", [
    "max_tokens", "max_completion_tokens"])
def test_chat_official_accepts_supported_chat_token_fields(
        str_token_field: str) -> None:
    js = _snapshot()
    js["model_profile"]["protocol"] = "chat_completions"
    js["model_profile"]["chat_token_field"] = str_token_field
    parsed = plan.parse_execution_snapshot(js)
    assert parsed.model_profile.protocol == "chat_completions"
    assert parsed.model_profile.chat_token_field == str_token_field


def test_chat_r4_requires_max_tokens() -> None:
    js = _snapshot()
    js["model_profile"]["protocol"] = "chat_completions"
    js["model_profile"]["base_url"] = "https://api.r4.codes/v1"
    js["model_profile"]["chat_token_field"] = "max_completion_tokens"
    with pytest.raises(plan.AiTaskPlanError) as exc:
        plan.parse_execution_snapshot(js)
    assert exc.value.code == plan.k_err_model_profile

    js["model_profile"]["chat_token_field"] = "max_tokens"
    parsed = plan.parse_execution_snapshot(js)
    assert parsed.model_profile.base_url == "https://api.r4.codes/v1"
    assert parsed.model_profile.chat_token_field == "max_tokens"


def test_r4_with_responses_protocol_keeps_explicit_token_field() -> None:
    js = _snapshot()
    js["model_profile"]["base_url"] = "https://api.r4.codes/v1"
    js["model_profile"]["chat_token_field"] = "max_completion_tokens"
    parsed = plan.parse_execution_snapshot(js)
    assert parsed.model_profile.protocol == "responses"
    assert parsed.model_profile.chat_token_field == "max_completion_tokens"


def test_optional_reasoning_effort_is_parsed_and_default_is_dropped() -> None:
    js = _snapshot()
    assert plan.parse_execution_snapshot(js).model_profile.reasoning_effort is None

    for str_effort in ("none", "low", "medium", "high"):
        js = _snapshot()
        js["model_profile"]["reasoning_effort"] = str_effort
        assert plan.parse_execution_snapshot(
            js).model_profile.reasoning_effort == str_effort

    js = _snapshot()
    js["model_profile"]["reasoning_effort"] = "default"
    assert plan.parse_execution_snapshot(js).model_profile.reasoning_effort is None


def test_optional_reasoning_effort_rejects_unknown_values_and_extra_keys() -> None:
    for bad in ("minimal", "", None, 1, True):
        js = _snapshot()
        js["model_profile"]["reasoning_effort"] = bad
        with pytest.raises(plan.AiTaskPlanError) as exc:
            plan.parse_execution_snapshot(js)
        assert exc.value.code == plan.k_err_model_profile


def test_input_snapshot_is_not_mutated() -> None:
    js = _snapshot(plan.k_task_qc)
    before = copy.deepcopy(js)
    plan.parse_execution_snapshot(js)
    assert js == before


def test_claim_response_parses_wrapper() -> None:
    js = {"server_now_ms": 1_000_000, "execution": _snapshot()}
    n_server_now_ms, parsed = plan.parse_claim_response(js)
    assert n_server_now_ms == 1_000_000
    assert parsed.task_id == k_task_id


@pytest.mark.parametrize("mutator,code", [
    # 顶层闭键/类型。
    (lambda js: js.__setitem__("extra", 1), plan.k_err_invalid),
    (lambda js: js.pop("task_id"), plan.k_err_invalid),
    (lambda js: js.__setitem__("task_id", "1" * 31), plan.k_err_identity),
    (lambda js: js.__setitem__("task_id", "A" * 32), plan.k_err_identity),
    (lambda js: js.__setitem__("window_id", 2), plan.k_err_identity),
    (lambda js: js.__setitem__("task_kind", "QC"), plan.k_err_kind),
    (lambda js: js.__setitem__("task_kind", 1), plan.k_err_kind),
    (lambda js: js.__setitem__("episode_id", "07"), plan.k_err_identity),
    (lambda js: js.__setitem__("episode_id", 7), plan.k_err_identity),
    (lambda js: js.__setitem__(
        "episode_id", str(plan.k_max_safe_integer + 1)),
     plan.k_err_identity),
    # 时间。
    (lambda js: _set_path(js, ("start_us",), -1), plan.k_err_time),
    (lambda js: _set_path(js, ("start_us",), 600_000), plan.k_err_time),
    (lambda js: _set_path(js, ("end_us",), 200_000), plan.k_err_time),
    (lambda js: _set_path(js, ("end_us",), 60_200_001), plan.k_err_time),
    (lambda js: _set_path(js, ("start_us",), True), plan.k_err_time),
    # source / preview 身份。
    (lambda js: js["source"].__setitem__("extra", 1), plan.k_err_invalid),
    (lambda js: js["source"].__setitem__("version", 0), plan.k_err_identity),
    (lambda js: js["source"].__setitem__(
        "manifest_digest", "A" * 64), plan.k_err_identity),
    (lambda js: js["preview"].__setitem__(
        "package_id", "pkg/source"), plan.k_err_identity),
    # preview index / camera。
    (lambda js: js["preview_index"].__setitem__(
        "blob_id", "c" * 31), plan.k_err_identity),
    (lambda js: js["camera"].__setitem__("extra", 1), plan.k_err_invalid),
    (lambda js: js.__setitem__("camera", [js["camera"]]),
     plan.k_err_invalid),
    (lambda js: js["camera"].__setitem__(
        "camera_key", "../front"), plan.k_err_identity),
    (lambda js: js["camera"].__setitem__(
        "preview_sha256", "f" * 63), plan.k_err_identity),
    # 摘要。
    (lambda js: js.__setitem__(
        "input_manifest_digest", "1" * 63), plan.k_err_identity),
    (lambda js: js.__setitem__(
        "workspace_raw_digest", "Z" * 64), plan.k_err_identity),
    (lambda js: js.pop("preview_source_version"), plan.k_err_invalid),
    (lambda js: js.__setitem__("preview_source_version", 0),
     plan.k_err_identity),
    (lambda js: js.__setitem__("preview_source_version", True),
     plan.k_err_identity),
    # 模型 Profile。
    (lambda js: js["model_profile"].__setitem__("extra", 1),
     plan.k_err_invalid),
    (lambda js: js["model_profile"].__setitem__(
        "protocol", "completions"), plan.k_err_model_profile),
    (lambda js: js["model_profile"].__setitem__(
        "output_mode", "json"), plan.k_err_model_profile),
    (lambda js: js["model_profile"].__setitem__(
        "base_url", "https://evil.example/v1"), plan.k_err_model_profile),
    (lambda js: js["model_profile"].__setitem__(
        "base_url", "https://api.r4.codes/v1/"), plan.k_err_model_profile),
    (lambda js: js["model_profile"].__setitem__("model", ""),
     plan.k_err_model_profile),
    (lambda js: js["model_profile"].__setitem__("model", "gpt-latest"),
     plan.k_err_model_profile),
    (lambda js: js["model_profile"].__setitem__(
        "expected_response_model", "gpt-latest"), plan.k_err_model_profile),
    (lambda js: js["model_profile"].__setitem__("max_output_tokens", 0),
     plan.k_err_model_profile),
    (lambda js: js["model_profile"].__setitem__(
        "max_output_tokens", 32769), plan.k_err_model_profile),
    (lambda js: js["model_profile"].__setitem__("max_output_tokens", True),
     plan.k_err_model_profile),
    (lambda js: js["model_profile"].__setitem__("temperature", 2.5),
     plan.k_err_model_profile),
    (lambda js: js["model_profile"].__setitem__(
        "temperature", float("nan")), plan.k_err_model_profile),
    (lambda js: js["model_profile"].pop("chat_token_field"),
     plan.k_err_invalid),
    (lambda js: js["model_profile"].__setitem__(
        "chat_token_field", "max_new_tokens"), plan.k_err_model_profile),
    (lambda js: js["model_profile"].__setitem__(
        "chat_token_field", None), plan.k_err_model_profile),
    (lambda js: js["model_profile"].__setitem__(
        "chat_token_field", 1), plan.k_err_model_profile),
    # labels / arms。
    (lambda js: js.__setitem__(
        "labels", {"interval": [k_label_interval], "grab": []}),
     plan.k_err_invalid),
    (lambda js: js.__setitem__(
        "labels", {"interval": [k_label_interval]}), plan.k_err_invalid),
    (lambda js: js.__setitem__(
        "labels", {"interval": [k_label_interval, k_label_interval],
                   "point": []}), plan.k_err_identity),
    (lambda js: js.__setitem__(
        "labels", {"interval": ["not-hex"], "point": []}),
     plan.k_err_identity),
    (lambda js: js.__setitem__(
        "labels", {"interval": k_label_interval, "point": []}),
     plan.k_err_identity),
    (lambda js: js.__setitem__("arms", []), plan.k_err_identity),
    (lambda js: js.__setitem__("arms", ["bogus"]), plan.k_err_identity),
    (lambda js: js.__setitem__("arms", ["left", "left"]),
     plan.k_err_identity),
    # label_names 精确覆盖允许标签。
    (lambda js: js.pop("label_names"), plan.k_err_invalid),
    (lambda js: js.__setitem__("label_names", {}), plan.k_err_identity),
    (lambda js: js.__setitem__(
        "label_names", {k_label_interval: k_label_name, "8" * 32: "x"}),
     plan.k_err_identity),
    (lambda js: js.__setitem__(
        "label_names", {k_label_interval: ""}), plan.k_err_identity),
    (lambda js: js.__setitem__(
        "label_names", {k_label_interval: 1}), plan.k_err_identity),
    (lambda js: js.__setitem__(
        "label_names", {k_label_interval: "x" * 129}),
     plan.k_err_identity),
    (lambda js: js.__setitem__("label_names", []), plan.k_err_invalid),
    # 标注分支不接受 QC 字段。
    (lambda js: js.__setitem__("qc_segments", _qc_segments(1)),
     plan.k_err_kind),
    (lambda js: js.__setitem__("qc_annotation", {
        "path": k_annotation_path, "blob_id": "3" * 32,
        "sha256": k_annotation_sha}), plan.k_err_kind),
])
def test_rejects_invalid_annotation_snapshot(mutator, code: str) -> None:
    js = _snapshot()
    mutator(js)
    with pytest.raises(plan.AiTaskPlanError) as exc:
        plan.parse_execution_snapshot(js)
    assert exc.value.code == code


@pytest.mark.parametrize("mutator,code", [
    (lambda js: js.__setitem__("labels", {"interval": [k_label_interval]}),
     plan.k_err_kind),
    (lambda js: js.__setitem__("label_names", {k_label_interval: "pick"}),
     plan.k_err_kind),
    (lambda js: js.pop("label_names"), plan.k_err_invalid),
    (lambda js: js.__setitem__("arms", ["left"]), plan.k_err_kind),
    (lambda js: js.__setitem__("qc_segments", []), plan.k_err_identity),
    (lambda js: js.__setitem__("qc_annotation", None),
     plan.k_err_identity),
    (lambda js: js.__setitem__("qc_annotation", {
        "path": "../escape.jsonl", "blob_id": "3" * 32,
        "sha256": k_annotation_sha}), plan.k_err_identity),
    (lambda js: js.__setitem__("qc_annotation", {
        "path": "/abs.jsonl", "blob_id": "3" * 32,
        "sha256": k_annotation_sha}), plan.k_err_identity),
    (lambda js: js["qc_annotation"].__setitem__(
        "blob_id", "3" * 31), plan.k_err_identity),
    (lambda js: js["qc_annotation"].__setitem__(
        "sha256", "4" * 63), plan.k_err_identity),
    (lambda js: js["qc_annotation"].__setitem__("extra", 1),
     plan.k_err_identity),
    (lambda js: js["qc_segments"][0].__setitem__(
        "event_id", k_qc_event_1), plan.k_err_identity),
    (lambda js: js["qc_segments"][0].__setitem__("extra", 1),
     plan.k_err_invalid),
    (lambda js: js["qc_segments"][0].pop("kind"), plan.k_err_invalid),
    (lambda js: js["qc_segments"][0].__setitem__("kind", "grab"),
     plan.k_err_kind),
    (lambda js: js["qc_segments"][0].__setitem__("label_id", "not-hex"),
     plan.k_err_identity),
    (lambda js: js["qc_segments"][0].__setitem__("label_name", ""),
     plan.k_err_identity),
    (lambda js: js["qc_segments"][0].__setitem__(
        "attrs", {"arm": "left"}), plan.k_err_invalid),
    (lambda js: js["qc_segments"][0].__setitem__(
        "attrs", {"arm": None, "object_id": None, "extra": 1}),
     plan.k_err_invalid),
    (lambda js: js["qc_segments"][0].__setitem__(
        "attrs", {"arm": "bogus", "object_id": None}), plan.k_err_identity),
    (lambda js: js["qc_segments"][0].__setitem__(
        "attrs", {"arm": None, "object_id": "bad/id"}),
     plan.k_err_identity),
    (lambda js: js["qc_segments"][0].__setitem__("attrs", None),
     plan.k_err_invalid),
    (lambda js: js["qc_segments"][0].__setitem__("end_us", 220_000),
     plan.k_err_time),
    (lambda js: js["qc_segments"][0].__setitem__("end_us", 350_000),
     plan.k_err_time),
    (lambda js: js["qc_segments"][0].__setitem__("kind", "point"),
     plan.k_err_time),
    (lambda js: js["qc_segments"][0].__setitem__("start_us", 190_000),
     plan.k_err_time),
    (lambda js: js["qc_segments"][1].__setitem__("end_us", 610_000),
     plan.k_err_time),
    (lambda js: js["qc_segments"][0].__setitem__("start_us", True),
     plan.k_err_time),
])
def test_rejects_invalid_qc_snapshot(mutator, code: str) -> None:
    js = _snapshot(plan.k_task_qc)
    mutator(js)
    with pytest.raises(plan.AiTaskPlanError) as exc:
        plan.parse_execution_snapshot(js)
    assert exc.value.code == code


def test_qc_point_segment_requires_equal_times() -> None:
    js = _snapshot(plan.k_task_qc)
    js["qc_segments"][0]["kind"] = "point"
    js["qc_segments"][0]["start_us"] = 350_000
    js["qc_segments"][0]["end_us"] = 350_000
    parsed = plan.parse_execution_snapshot(js)
    segment = next(item for item in parsed.qc_segments
                   if item.event_id == k_qc_event_2)
    assert (segment.kind, segment.start_us, segment.end_us) == (
        "point", 350_000, 350_000)


def test_rejects_qc_segment_capacity() -> None:
    js = _snapshot(plan.k_task_qc)
    js["qc_segments"] = _qc_segments(plan.k_max_qc_segments + 1)
    with pytest.raises(plan.AiTaskPlanError) as exc:
        plan.parse_execution_snapshot(js)
    assert exc.value.code == plan.k_err_capacity


def test_rejects_label_capacity() -> None:
    js = _snapshot()
    js["labels"]["interval"] = _unique_ids(plan.k_max_labels_per_kind + 1)
    with pytest.raises(plan.AiTaskPlanError) as exc:
        plan.parse_execution_snapshot(js)
    assert exc.value.code == plan.k_err_capacity


@pytest.mark.parametrize("js,code", [
    ({"server_now_ms": 1}, plan.k_err_claim_response),
    ({"server_now_ms": 0, "execution": _snapshot()},
     plan.k_err_claim_response),
    ({"server_now_ms": True, "execution": _snapshot()},
     plan.k_err_claim_response),
    ({"server_now_ms": "1", "execution": _snapshot()},
     plan.k_err_claim_response),
    ({"server_now_ms": 1, "execution": _snapshot(), "extra": 1},
     plan.k_err_claim_response),
    ({"server_now_ms": 1, "execution": {}}, plan.k_err_invalid),
])
def test_claim_response_rejections(js: dict, code: str) -> None:
    with pytest.raises(plan.AiTaskPlanError) as exc:
        plan.parse_claim_response(js)
    assert exc.value.code == code


def test_claim_response_propagates_execution_identity_error() -> None:
    js = {"server_now_ms": 1, "execution": _snapshot()}
    js["execution"]["task_id"] = "not-an-id"
    with pytest.raises(plan.AiTaskPlanError) as exc:
        plan.parse_claim_response(js)
    assert exc.value.code == plan.k_err_identity


def test_error_text_is_secret_free() -> None:
    js = _snapshot()
    js["model_profile"]["model"] = "TOPSECRET VALUE"
    with pytest.raises(plan.AiTaskPlanError) as exc:
        plan.parse_execution_snapshot(js)
    assert "TOPSECRET" not in str(exc.value)
    assert "TOPSECRET" not in repr(exc.value)
    assert exc.value.code == plan.k_err_model_profile
