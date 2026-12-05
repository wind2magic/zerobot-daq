"""试点 QC 证据门测试：纯降级语义 + Worker result 边界一次性提交。

全部使用纯内存夹具和 fake adapter/executor stub；不联网、不读密钥、不启动服务、
不调用模型、不接触真实任务/项目数据。
"""

from __future__ import annotations

import copy
import dataclasses
import hashlib
import sys
from pathlib import Path
from types import SimpleNamespace
from typing import Any, Dict, List, Optional

import pytest

k_repo_root = Path(__file__).resolve().parents[2]
for str_path in (str(k_repo_root / "python"), str(k_repo_root / "worker")):
    if str_path not in sys.path:
        sys.path.insert(0, str_path)

from qc.config_contract import canonical_json

from sp_worker import ai_evidence_receipt as evidence_receipt
from sp_worker import ai_pilot_qc_evidence as pilot
from sp_worker import ai_prompts as prompts
from sp_worker import ai_responses_protocol as protocol
from sp_worker import ai_task_plan as task_plan
from sp_worker import ai_window_executor as executor
from sp_worker import ai_worker_port as worker_port

k_project = "project-a"
k_user = "worker-user"
k_session = "e" * 64
k_task = "1" * 32
k_window = "2" * 32
k_pilot_event = "a" * 32
k_other_event = "b" * 32
k_second_pilot_event = "c" * 32
k_pilot_label = pilot.K_PILOT_LIFT_LABEL_ID
k_other_label = "9" * 32
k_evidence = "8" * 32
k_request_digest = "d" * 64
k_call_key = "c" * 32
k_model = "gpt-4o-mini"


def _segment(event_id: str, label_id: str, label_name: str) -> Dict[str, Any]:
    return {
        "event_id": event_id,
        "kind": "interval",
        "label_id": label_id,
        "label_name": label_name,
        "start_us": 100_000,
        "end_us": 900_000,
        "attrs": {"arm": "left", "object_id": None},
    }


def _model_profile() -> Dict[str, Any]:
    return {
        "protocol": "responses",
        "output_mode": "json_schema",
        "base_url": protocol.k_default_base_url,
        "model": k_model,
        "expected_response_model": k_model,
        "max_output_tokens": 1024,
        "temperature": None,
        "chat_token_field": "max_tokens",
    }


def _qc_plan(segments: List[Dict[str, Any]]) -> task_plan.ExecutionPlan:
    return task_plan.parse_execution_snapshot({
        "task_id": k_task,
        "window_id": k_window,
        "task_kind": task_plan.k_task_qc,
        "episode_id": "386",
        "start_us": 0,
        "end_us": 1_000_000,
        "source": {
            "package_id": "pkg-source", "version": 3,
            "manifest_digest": "a" * 64,
        },
        "preview": {
            "package_id": "pkg-preview", "version": 4,
            "manifest_digest": "b" * 64,
        },
        "preview_source_version": 1,
        "preview_index": {"blob_id": "e" * 32, "sha256": "c" * 64},
        "camera": {
            "camera_key": "front", "preview_blob_id": "f" * 32,
            "preview_sha256": "d" * 64,
        },
        "input_manifest_digest": "1" * 64,
        "workspace_raw_digest": "2" * 64,
        "model_profile": _model_profile(),
        "labels": {},
        "label_names": {},
        "arms": [],
        "qc_segments": segments,
        "qc_annotation": {
            "path": "annotations/episode-386.json",
            "blob_id": "3" * 32,
            "sha256": "e" * 64,
        },
    })


def _pilot_plan() -> task_plan.ExecutionPlan:
    return _qc_plan([
        _segment(k_pilot_event, k_pilot_label, "举升"),
        _segment(k_other_event, k_other_label, "抓取"),
        _segment(k_second_pilot_event, k_pilot_label, "举升"),
    ])


def _other_plan() -> task_plan.ExecutionPlan:
    return _qc_plan([_segment(k_other_event, k_other_label, "抓取")])


def _item(event_id: str, status: str, *, evidence_ids=None,
          confidence: Any = 0.8, conclusion: str = "现有片段与证据一致。",
          recommendation: Optional[str] = None) -> Dict[str, Any]:
    if evidence_ids is None:
        evidence_ids = [k_evidence]
    return {
        "event_id": event_id,
        "status": status,
        "conclusion": conclusion,
        "evidence_ids": list(evidence_ids),
        "recommendation": recommendation,
        "confidence": confidence,
    }


def _result(items: List[Dict[str, Any]]) -> Dict[str, Any]:
    return {
        "schema_version": prompts.k_schema_version_qc_review,
        "task_kind": prompts.k_task_qc_review,
        "episode_id": "386",
        "window_id": k_window,
        "items": items,
        "limitations": [],
    }


def test_pilot_guard_downgrades_only_exact_supported_item() -> None:
    plan = _pilot_plan()
    result = _result([
        _item(k_pilot_event, prompts.k_status_supported, confidence=0.9),
        _item(k_other_event, prompts.k_status_supported, confidence=0.7,
              evidence_ids=[k_evidence]),
        _item(k_second_pilot_event, prompts.k_status_problem,
              confidence=0.4, conclusion="边界偏移。", recommendation="请修正。"),
    ])
    snapshot = copy.deepcopy(result)

    out = pilot.apply_pilot_qc_evidence_gate(plan, result)

    assert out is not result
    assert result == snapshot  # 输入未被修改
    assert set(out.keys()) == set(result.keys())
    assert [item["event_id"] for item in out["items"]] == [
        k_pilot_event, k_other_event, k_second_pilot_event]

    js_first = out["items"][0]
    assert js_first["status"] == prompts.k_status_insufficient_evidence
    assert js_first["confidence"] is None
    assert js_first["conclusion"] == pilot.K_DOWNGRADE_CONCLUSION
    assert js_first["recommendation"] == pilot.K_DOWNGRADE_RECOMMENDATION
    assert js_first["event_id"] == k_pilot_event
    assert js_first["evidence_ids"] == [k_evidence]

    # 其它标签的 SUPPORTED 和试点标签的 PROBLEM 都原样保留。
    assert out["items"][1] is result["items"][1]
    assert out["items"][2] is result["items"][2]
    assert out["items"][1]["status"] == prompts.k_status_supported
    assert out["items"][2]["status"] == prompts.k_status_problem


def test_pilot_guard_leaves_insufficient_and_other_labels_untouched() -> None:
    plan = _pilot_plan()
    result = _result([
        _item(k_pilot_event, prompts.k_status_insufficient_evidence,
              confidence=None, conclusion="帧遮挡。"),
        _item(k_other_event, prompts.k_status_supported),
        _item(k_second_pilot_event, prompts.k_status_insufficient_evidence,
              confidence=None, conclusion="信号不足。"),
    ])
    snapshot = copy.deepcopy(result)

    out = pilot.apply_pilot_qc_evidence_gate(plan, result)

    assert out is result
    assert result == snapshot


def test_pilot_guard_no_matching_label_returns_same_dict() -> None:
    plan = _other_plan()
    result = _result([_item(k_other_event, prompts.k_status_supported)])

    out = pilot.apply_pilot_qc_evidence_gate(plan, result)

    assert out is result


def test_pilot_guard_is_idempotent_after_downgrade() -> None:
    plan = _pilot_plan()
    result = _result([_item(k_pilot_event, prompts.k_status_supported)])

    first = pilot.apply_pilot_qc_evidence_gate(plan, result)
    second = pilot.apply_pilot_qc_evidence_gate(plan, first)

    assert first is not result
    assert second is first
    assert second["items"][0]["status"] == \
        prompts.k_status_insufficient_evidence


@pytest.mark.parametrize("bad", [
    "not-a-mapping",
    [],
    {**_result([]), "extra": True},
    {**_result([]), "schema_version": 1},
    {**_result([]), "schema_version": 2.0},
    {**_result([]), "schema_version": True},
    {**_result([]), "task_kind": prompts.k_task_qc_review + "X"},
    {**_result([]), "items": {}},
    {**_result([]), "window_id": "f" * 32},
    {**_result([]), "episode_id": "387"},
])
def test_pilot_guard_rejects_malformed_envelope_without_repair(
        bad: Any) -> None:
    plan = _pilot_plan()
    if isinstance(bad, dict):
        # 保证 malformed 结果里仍出现命中试点标签的 event。
        bad = {**bad, "items": bad.get("items", [])}
    with pytest.raises(pilot.AiPilotQcEvidenceError) as exc:
        pilot.apply_pilot_qc_evidence_gate(plan, bad)  # type: ignore[arg-type]
    assert exc.value.code == pilot.k_err_invalid_input


@pytest.mark.parametrize("item", [
    {"event_id": k_pilot_event},
    {**_item(k_pilot_event, prompts.k_status_supported), "extra": True},
    {**_item(k_pilot_event, prompts.k_status_supported),
     "event_id": "not-an-id"},
    {**_item(k_pilot_event, prompts.k_status_supported), "status": "MAYBE"},
    {**_item(k_pilot_event, prompts.k_status_supported), "status": []},
    {**_item(k_pilot_event, prompts.k_status_supported), "status": True},
    {**_item(k_pilot_event, prompts.k_status_supported), "evidence_ids": []},
    {**_item(k_pilot_event, prompts.k_status_supported),
     "evidence_ids": ["not-an-id"]},
    {**_item(k_pilot_event, prompts.k_status_supported),
     "evidence_ids": [k_evidence, k_evidence]},
])
def test_pilot_guard_rejects_malformed_target_item_without_repair(
        item: Dict[str, Any]) -> None:
    plan = _pilot_plan()
    result = _result([item])
    snapshot = copy.deepcopy(result)

    with pytest.raises(pilot.AiPilotQcEvidenceError) as exc:
        pilot.apply_pilot_qc_evidence_gate(plan, result)

    assert exc.value.code == pilot.k_err_invalid_input
    assert result == snapshot


def test_pilot_guard_rejects_non_plan_input() -> None:
    result = _result([_item(k_pilot_event, prompts.k_status_supported)])
    with pytest.raises(pilot.AiPilotQcEvidenceError) as exc:
        pilot.apply_pilot_qc_evidence_gate(  # type: ignore[arg-type]
            SimpleNamespace(qc_segments=(), task_kind=task_plan.k_task_qc),
            result)
    assert exc.value.code == pilot.k_err_invalid_input


# ---------------------------------------------------------------------------
# Worker result 边界：executor 语义校验之后、backend record_result 之前降级
# ---------------------------------------------------------------------------

def _scope() -> worker_port.ProgramSessionScope:
    return worker_port.ProgramSessionScope(
        project_id=k_project, user_id=k_user, session_digest=k_session)


def _claim() -> worker_port.ClaimGrant:
    return worker_port.ClaimGrant(
        project_id=k_project,
        task_id=k_task,
        attempt=1,
        revision=2,
        lease_digest=hashlib.sha256(b"lease-token").hexdigest(),
        lease_expires_ms=1_300_000,
        server_now_ms=1_000_000,
        replayed=False,
    )


def _fake_proof() -> evidence_receipt.EvidenceReceipt:
    manifest = {
        "schema_version": evidence_receipt.k_manifest_schema_version,
        "task_id": k_task,
    }
    str_digest = hashlib.sha256(
        canonical_json(manifest).encode("utf-8")).hexdigest()
    return evidence_receipt.EvidenceReceipt(
        manifest=manifest,
        evidence_digest=str_digest,
        request_digest=k_request_digest,
    )


def _result_success_body() -> Dict[str, Any]:
    return {
        "task_id": k_task,
        "window_id": k_window,
        "outcome": "SUCCEEDED",
        "window_state": "SUCCEEDED",
        "task_state": "SUCCEEDED",
        "revision": 4,
        "replayed": False,
        "result_digest": "1" * 64,
    }


class _FakeAdapter:
    def __init__(self) -> None:
        self.calls: List[tuple[Any, str, Dict[str, Any]]] = []

    def __call__(self, scope: Any, path: str,
                 body: Dict[str, Any]) -> worker_port.PlatformHttpResponse:
        self.calls.append((scope, path, dict(body)))
        return worker_port.PlatformHttpResponse(200, _result_success_body())


class _NoSend:
    def __call__(self, receipt: Any, request_body: bytes) -> bytes:
        raise AssertionError("executor stub must not send")


def _patch_boundary(monkeypatch, result: Dict[str, Any]):
    proof = _fake_proof()
    monkeypatch.setattr(
        worker_port, "build_window_receipt",
        lambda *_args, **_kwargs: proof)

    def _fake_execute(**_kwargs: Any) -> executor.WindowExecutionOutcome:
        return executor.WindowExecutionOutcome(
            success=True, code=None, possibly_sent=True,
            request_digest=k_request_digest, model=k_model,
            response_id="resp-fake", result=result,
            provider_response_received=True)

    monkeypatch.setattr(
        worker_port.executor, "execute_prepared_window", _fake_execute)
    return proof


def _prompt_bundle() -> prompts.PromptBundle:
    """边界测试只走 stub；这里只提供类型正确的占位 PromptBundle。"""
    return prompts.PromptBundle(
        task_kind=prompts.k_task_qc_review,
        schema_name=prompts.k_schema_name_qc_review,
        schema_version=prompts.k_schema_version_qc_review,
        instructions="test",
        user_text="test",
        json_schema={},
        evidence=(),
        allowed_arms=(),
    )


def _prepared_for(
    plan: task_plan.ExecutionPlan,
    *,
    expected_event_ids: Any = None,
) -> executor.PreparedPromptWindow:
    if expected_event_ids is None:
        expected_event_ids = {segment.event_id
                              for segment in plan.qc_segments}
    return executor.PreparedPromptWindow(
        task_id=plan.task_id,
        task_kind=plan.task_kind,
        episode_id=plan.episode_id,
        window_id=plan.window_id,
        window_start_us=plan.start_us,
        window_end_us=plan.end_us,
        prompt=_prompt_bundle(),
        evidence_parts=(),
        expected_event_ids=expected_event_ids,
    )


def _run_boundary(monkeypatch, *, pilot_plan, result):
    _patch_boundary(monkeypatch, result)
    adapter = _FakeAdapter()
    port = worker_port.AiWorkerPort(_scope(), adapter)
    outcome, receipt = worker_port.execute_prepared_window_with_receipt(
        port=port, profile=object(), prepared=_prepared_for(pilot_plan),
        result=object(), pinned=object(), claim=_claim(),
        send=_NoSend(), call_key=k_call_key, pilot_plan=pilot_plan)
    return outcome, receipt, adapter


def test_boundary_posts_same_downgraded_result_once(monkeypatch) -> None:
    plan = _pilot_plan()
    result = _result([_item(k_pilot_event, prompts.k_status_supported,
                            confidence=0.9)])
    snapshot = copy.deepcopy(result)

    outcome, receipt, adapter = _run_boundary(
        monkeypatch, pilot_plan=plan, result=result)

    assert receipt is not None and receipt.outcome == "SUCCEEDED"
    assert len(adapter.calls) == 1
    _scope_seen, path, body = adapter.calls[0]
    assert path == f"/v1/ai-tasks/{k_task}/windows/{k_window}/result"
    assert body["outcome"] == "SUCCEEDED"
    # 提交与本地返回是同一个已降级结果对象。
    assert body["result"] is outcome.result
    assert body["result"] == outcome.result
    assert outcome.result["items"][0]["status"] == \
        prompts.k_status_insufficient_evidence
    assert outcome.result["items"][0]["confidence"] is None
    assert outcome.result["items"][0]["conclusion"] == \
        pilot.K_DOWNGRADE_CONCLUSION
    assert outcome.result["items"][0]["recommendation"] == \
        pilot.K_DOWNGRADE_RECOMMENDATION
    assert outcome.result["items"][0]["event_id"] == k_pilot_event
    assert outcome.result["items"][0]["evidence_ids"] == [k_evidence]
    assert result == snapshot


def test_boundary_without_pilot_match_posts_original_result(monkeypatch) -> None:
    plan = _other_plan()
    result = _result([_item(k_other_event, prompts.k_status_supported)])

    outcome, receipt, adapter = _run_boundary(
        monkeypatch, pilot_plan=plan, result=result)

    assert receipt is not None and receipt.outcome == "SUCCEEDED"
    assert outcome.result is result
    assert len(adapter.calls) == 1
    assert adapter.calls[0][2]["result"] is result


def test_boundary_malformed_result_is_rejected_without_post(monkeypatch) -> None:
    plan = _pilot_plan()
    result = {"schema_version": 2, "task_kind": prompts.k_task_qc_review,
              "episode_id": "386", "window_id": k_window,
              "items": [{"event_id": k_pilot_event}], "limitations": []}

    _patch_boundary(monkeypatch, result)
    adapter = _FakeAdapter()
    port = worker_port.AiWorkerPort(_scope(), adapter)
    with pytest.raises(worker_port.AiWorkerPortError) as exc:
        worker_port.execute_prepared_window_with_receipt(
            port=port, profile=object(),
            prepared=_prepared_for(plan),
            result=object(), pinned=object(), claim=_claim(),
            send=_NoSend(), call_key=k_call_key, pilot_plan=plan)
    assert exc.value.code == worker_port.k_err_result_request
    assert adapter.calls == []


@pytest.mark.parametrize("case", [
    "type", "task", "window", "kind", "episode", "start", "end", "events",
])
def test_boundary_rejects_mismatched_pilot_plan_before_build_begin_send(
        monkeypatch, case: str) -> None:
    plan = _pilot_plan()
    prepared = _prepared_for(plan)
    bad_plan: Any = plan
    if case == "type":
        bad_plan = SimpleNamespace(
            task_id=plan.task_id, window_id=plan.window_id)
    elif case == "task":
        bad_plan = dataclasses.replace(plan, task_id="9" * 32)
    elif case == "window":
        bad_plan = dataclasses.replace(plan, window_id="9" * 32)
    elif case == "kind":
        bad_plan = dataclasses.replace(
            plan, task_kind=task_plan.k_task_annotation)
    elif case == "episode":
        bad_plan = dataclasses.replace(plan, episode_id="387")
    elif case == "start":
        bad_plan = dataclasses.replace(plan, start_us=1)
    elif case == "end":
        bad_plan = dataclasses.replace(plan, end_us=999_999)
    elif case == "events":
        prepared = _prepared_for(
            plan, expected_event_ids={k_pilot_event})

    calls = {"build": 0, "execute": 0}
    proof = _fake_proof()

    def _build(*_args: Any, **_kwargs: Any):
        calls["build"] += 1
        return proof

    def _execute(**_kwargs: Any):
        calls["execute"] += 1
        raise AssertionError("executor must not run for mismatched plan")

    monkeypatch.setattr(worker_port, "build_window_receipt", _build)
    monkeypatch.setattr(
        worker_port.executor, "execute_prepared_window", _execute)
    adapter = _FakeAdapter()
    port = worker_port.AiWorkerPort(_scope(), adapter)

    with pytest.raises(worker_port.AiWorkerPortError) as exc:
        worker_port.execute_prepared_window_with_receipt(
            port=port, profile=object(), prepared=prepared,
            result=object(), pinned=object(), claim=_claim(),
            send=_NoSend(), call_key=k_call_key, pilot_plan=bad_plan)

    assert exc.value.code == worker_port.k_err_result_request
    assert calls == {"build": 0, "execute": 0}
    assert adapter.calls == []
