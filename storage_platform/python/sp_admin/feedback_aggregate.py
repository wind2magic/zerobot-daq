"""线上反馈离线聚合报告：sp-admin feedback aggregate。

输入只有两种已记录事实，统一归一化为同一个 evidence record：
- ``verified_bundle``：``feedback pack`` 生成、``feedback_bundle.verify_bundle``
  核验的批次目录；
- ``fixed_facts``：录制端写入批次的 ``episode_summaries.jsonl`` 或等价
  ``{"schema_version":1,"episodes":[...]}`` JSON，用 ``feedback_bundle`` 的严格
  解析/字段校验器读取。

不联网、不读模型、不解析 HDF5/日志、不修改输入、不读当前时钟。报告只按任务×场景
和 producer 声明的 service_run/release 分组；稳定尝试身份是
``robot_id/collection_batch_id/数值 attempt_index``，跨 transfer 去重，事实或 raw/
metadata 摘要冲突时显式记 ``conflict``。结果分母只含
``success/partial_success/failure``；``ambiguous/not_assessed`` 单列，比率分母为 0
时为 ``null``。接管只认显式事件，事件缺失为 unknown，不推断为零。完整轨迹缺失单列，
不改变结果分母。报告是诊断资料，不能作为 ``offline_validation`` 自动复采。
"""

from __future__ import annotations

import hashlib
import json
import re
from datetime import timezone
from pathlib import Path
from typing import Dict, List, Optional, Tuple

from .common import AdminError
from . import feedback_bundle as fb

k_schema_version = 1
k_kind = "online_feedback_evidence_report"
k_bundle = "verified_bundle"
k_facts = "fixed_facts"
k_takeover_types = frozenset((
    "takeover", "manual_takeover", "human_takeover",
    "operator_takeover", "remote_takeover",
))
k_confirmed = ("success", "partial_success", "failure")
k_outcomes = k_confirmed + ("ambiguous",)
k_facts_fields = (
    "robot_id", "collection_batch_id", "attempt_index", "started_at", "ended_at",
    "recording_status", "task", "scene", "model_version", "model_sha256",
    "model_digest_scope", "recorder_version", "profile_version", "collection_mode",
    "result_raw", "outcome", "outcome_source", "marked_by", "marked_at",
    "failure_reasons", "events", "priority", "retention_expires_at",
)
_re_eid = re.compile(r"^([^/]+)/([^/]+)/attempt-([0-9]+)$")

k_ok, k_missing, k_checksum_failed, k_conflict = (
    "ok", "missing", "checksum_failed", "conflict")
k_complete, k_partial, k_no_data = "complete", "partial", "no_data"


class FeedbackAggregateError(AdminError):
    """输入不满足离线聚合前提。"""

    def __init__(self, str_message: str, n_exit_code: int = 1) -> None:
        super().__init__(str_message)
        self.n_exit_code = n_exit_code


# ---------------------------------------------------------------------------
# 通用
# ---------------------------------------------------------------------------

def _canonical(js_value) -> str:
    return json.dumps(js_value, ensure_ascii=False, sort_keys=True,
                      separators=(",", ":"))


def _sha256(by_data: bytes) -> str:
    return hashlib.sha256(by_data).hexdigest()


def _text(opt_value) -> str:
    return "" if opt_value is None else str(opt_value)


def _ratio(n_value: int, n_total: int):
    return None if n_total <= 0 else n_value / n_total


def _timestamp(opt_value):
    if not fb._is_timestamp(opt_value):
        return opt_value
    return fb._parse_timestamp(opt_value).astimezone(timezone.utc).isoformat()


def _require_timestamp(opt_value, str_what: str) -> str:
    if not fb._is_timestamp(opt_value):
        raise FeedbackAggregateError(f"{str_what} 必须是 RFC3339 时间", 2)
    return opt_value


def _stable_key(opt_norm) -> Tuple[str, str, int]:
    if not isinstance(opt_norm, dict):
        return ("", "", -1)
    str_robot = opt_norm.get("robot_id")
    str_batch = opt_norm.get("collection_batch_id")
    n_attempt = opt_norm.get("attempt_index")
    if (isinstance(str_robot, str) and str_robot and isinstance(str_batch, str)
            and str_batch and isinstance(n_attempt, int)
            and not isinstance(n_attempt, bool) and n_attempt >= 0):
        return (str_robot, str_batch, int(n_attempt))
    return (str_robot or "", str_batch or "", -1)


def _canonical_eid(opt_norm) -> Optional[str]:
    tuple_key = _stable_key(opt_norm)
    if tuple_key[2] >= 0 and tuple_key[0] and tuple_key[1]:
        return f"{tuple_key[0]}/{tuple_key[1]}/attempt-{tuple_key[2]}"
    return opt_norm.get("episode_id") if isinstance(opt_norm, dict) else None


def _event_view(opt_event) -> dict:
    if not isinstance(opt_event, dict):
        return {"type": None, "source": None, "at": None}
    return {"type": opt_event.get("type"), "source": opt_event.get("source"),
            "at": _timestamp(opt_event.get("at"))}


def _binding_fp(opt_binding) -> Optional[dict]:
    if not isinstance(opt_binding, dict):
        return None
    return {str_key: (_timestamp(opt_binding.get(str_key))
                      if str_key == "bound_at" else opt_binding.get(str_key))
            for str_key in ("identity_status", "missing_reason", *fb.k_binding_fields)}


def _facts_fp(norm: dict) -> str:
    dict_view = {str_key: norm.get(str_key) for str_key in k_facts_fields}
    dict_view["attempt_index"] = (
        int(norm["attempt_index"]) if isinstance(norm.get("attempt_index"), int)
        and not isinstance(norm.get("attempt_index"), bool)
        and norm["attempt_index"] >= 0 else None)
    for str_key in ("started_at", "ended_at", "marked_at", "retention_expires_at"):
        dict_view[str_key] = _timestamp(dict_view.get(str_key))
    lst_events = norm.get("events")
    dict_view["events"] = (
        sorted((_event_view(item) for item in lst_events), key=_canonical)
        if isinstance(lst_events, list) else None)
    dict_view["deployment_ref"] = _binding_fp(norm.get("deployment"))
    dict_view["canonical_episode_id"] = _canonical_eid(norm)
    return _sha256(_canonical(dict_view).encode("utf-8"))


# ---------------------------------------------------------------------------
# 输入：批次或固定事实 -> 同一 evidence record
# ---------------------------------------------------------------------------

def _record(norm: dict, *, js_input: dict, summary_line, metadata_norm, binding,
            raw_file, raw_verified, metadata_file, metadata_verified, delivery,
            bundle_status, facts_status, issues) -> dict:
    return {
        "episode_id": norm.get("episode_id"),
        "canonical_episode_id": _canonical_eid(norm),
        "key": _stable_key(norm),
        "facts": norm,
        "metadata": metadata_norm,
        "binding": binding,
        "raw_file": raw_file,
        "raw_verified": raw_verified,
        "metadata_file": metadata_file,
        "metadata_verified": metadata_verified,
        "delivery": delivery,
        "bundle_status": bundle_status,
        "facts_status": facts_status,
        "issues": list(issues or []),
        "source": {
            "input_index": js_input["index"],
            "input_ref": js_input["ref"],
            "source_kind": js_input["kind"],
            "transfer_id": js_input.get("transfer_id"),
            "manifest_sha256": js_input.get("manifest_sha256"),
            "summary_line": summary_line,
        },
        "conflicted": False,
        "conflict_reasons": [],
        "variants": [],
        "deduped": 1,
        "sources": [],
    }


def _facts_status(js_episode: dict) -> str:
    if not isinstance(js_episode.get("summary_fields"), dict):
        return k_missing
    set_paths = {fb.k_summaries_name, js_episode.get("episode_id")}
    str_worst = k_ok
    for js_issue in js_episode.get("issues") or []:
        str_path = js_issue.get("path") or ""
        if str_path not in set_paths and str_path != "":
            continue
        str_state = js_issue.get("status")
        if str_state == fb.k_status_conflict:
            return k_conflict
        if str_state == fb.k_status_checksum_failed:
            str_worst = k_checksum_failed
        elif str_state == fb.k_status_missing and str_worst == k_ok:
            str_worst = k_missing
    return str_worst


def _bundle_records(js_verify: dict, js_input: dict) -> List[dict]:
    lst_out = []
    for js_ep in js_verify.get("episodes") or []:
        norm = js_ep.get("summary_fields") \
            if isinstance(js_ep.get("summary_fields"), dict) else None
        if norm is None:
            # 摘要不可读时仍需登记这次尝试，不能静默丢弃。
            norm = {"episode_id": js_ep.get("episode_id")}
        js_raw = js_ep.get("raw_file") if isinstance(
            js_ep.get("raw_file"), dict) else None
        js_meta = js_ep.get("metadata_file") if isinstance(
            js_ep.get("metadata_file"), dict) else None
        lst_out.append(_record(
            norm, js_input=js_input, summary_line=js_ep.get("summary_line"),
            metadata_norm=js_ep.get("metadata_fields")
            if isinstance(js_ep.get("metadata_fields"), dict) else None,
            binding=js_ep.get("deployment_identity")
            if isinstance(js_ep.get("deployment_identity"), dict) else None,
            raw_file=js_raw,
            raw_verified=bool(js_ep.get("raw_path") and js_raw and
                              js_raw.get("status") == fb.k_file_verified),
            metadata_file=js_meta,
            metadata_verified=bool(js_ep.get("metadata_path") and js_meta and
                                   js_meta.get("status") == fb.k_file_verified),
            delivery=js_ep.get("delivery_mode"), bundle_status=js_ep.get("status"),
            facts_status=_facts_status(js_ep), issues=js_ep.get("issues")))
    return lst_out


def _load_bundle(js_input: dict) -> Tuple[dict, List[dict], List[dict]]:
    try:
        js_verify = fb.verify_bundle(js_input["path"])
    except fb.FeedbackBundleError as exc:
        raise FeedbackAggregateError(str(exc)) from exc
    js_input = dict(js_input, transfer_id=js_verify.get("transfer_id"),
                    manifest_sha256=js_verify.get("manifest_sha256"))
    lst_records = _bundle_records(js_verify, js_input)
    js_record = {
        "input_index": js_input["index"], "source_kind": k_bundle,
        "ref": js_input["ref"], "integrity": "checksum_verified_bundle",
        "producer_identity_verified": False,
        "transfer_id": js_verify.get("transfer_id"),
        "manifest_sha256": js_verify.get("manifest_sha256"),
        "checksums_sha256": js_verify.get("checksums_sha256"),
        "created_at": js_verify.get("created_at"),
        "episode_count": len(lst_records),
        "batch_issue_count": len(js_verify.get("batch_issues") or []),
    }
    return js_record, lst_records, list(js_verify.get("batch_issues") or [])


def _facts_rows(path_input: Path) -> Tuple[List[Tuple[int, object]], bytes]:
    path_file = path_input / fb.k_summaries_name if path_input.is_dir() else path_input
    try:
        by_data = fb._read_file_bytes(path_file, str(path_file.name),
                                      fb.k_max_record_bytes)
    except fb.FeedbackBundleError as exc:
        raise FeedbackAggregateError(str(exc)) from exc
    if path_file.suffix.lower() == ".json":
        try:
            js_root = fb._parse_json_bytes(by_data, str(path_file.name))
        except fb.FeedbackBundleError as exc:
            raise FeedbackAggregateError(str(exc)) from exc
        if not isinstance(js_root, dict) or not isinstance(
                js_root.get("episodes"), list):
            raise FeedbackAggregateError(
                f"{path_file.name} 根必须是含 episodes 数组的对象")
        return [(n_index + 1, item)
                for n_index, item in enumerate(js_root["episodes"])], by_data
    try:
        lst_rows, lst_issues = fb._parse_jsonl_bytes(by_data, str(path_file.name))
    except fb.FeedbackBundleError as exc:
        raise FeedbackAggregateError(str(exc)) from exc
    if lst_issues:
        raise FeedbackAggregateError("; ".join(lst_issues))
    return lst_rows, by_data


def _load_facts(js_input: dict) -> Tuple[dict, List[dict]]:
    lst_rows, by_data = _facts_rows(js_input["path"])
    lst_records = []
    for n_line, js_row in lst_rows:
        str_what = f"{js_input['path'].name} 第 {n_line} 行"
        if not isinstance(js_row, dict):
            raise FeedbackAggregateError(f"{str_what} 不是 JSON 对象")
        norm, lst_reasons = fb._check_common_record(js_row, str_what, False)
        if lst_reasons:
            raise FeedbackAggregateError(f"{str_what} 字段无效: "
                                         + "; ".join(lst_reasons))
        lst_identity = fb._check_episode_identity(norm, norm.get("episode_id"))
        if lst_identity:
            raise FeedbackAggregateError(f"{str_what} 身份无效: "
                                         + "; ".join(lst_identity))
        lst_records.append(_record(
            norm, js_input=js_input, summary_line=n_line, metadata_norm=None,
            binding=norm.get("deployment"), raw_file=None, raw_verified=False,
            metadata_file=None, metadata_verified=False,
            delivery=norm.get("delivery_mode") or "facts_only",
            bundle_status="facts_only", facts_status=k_ok, issues=[]))
    if not lst_records:
        raise FeedbackAggregateError(f"固定事实没有可用 episode: {js_input['path']}")
    js_record = {
        "input_index": js_input["index"], "source_kind": k_facts,
        "ref": js_input["ref"], "integrity": "source_sha256_only",
        "producer_identity_verified": False,
        "source_sha256": _sha256(by_data),
        "episode_count": len(lst_records), "batch_issue_count": 0,
    }
    return js_record, lst_records


def _normalise_inputs(inputs) -> List[dict]:
    if isinstance(inputs, (str, Path, dict)):
        inputs = [inputs]
    if not inputs:
        raise FeedbackAggregateError("至少需要一个输入", 2)
    lst_out = []
    for n_index, js_raw in enumerate(inputs):
        if isinstance(js_raw, (str, Path)):
            path_input, str_kind, opt_ref = Path(js_raw), None, None
        elif isinstance(js_raw, dict):
            if set(js_raw) - {"kind", "path", "ref"}:
                raise FeedbackAggregateError(
                    f"inputs[{n_index}] 含未知字段", 2)
            path_input = Path(js_raw.get("path") or "")
            str_kind, opt_ref = js_raw.get("kind"), js_raw.get("ref")
        else:
            raise FeedbackAggregateError(f"inputs[{n_index}] 类型无效", 2)
        if not path_input.exists():
            raise FeedbackAggregateError(f"inputs[{n_index}] 路径不存在")
        if str_kind is None:
            if path_input.is_dir() and (path_input / fb.k_manifest_name).is_file():
                str_kind = k_bundle
            elif path_input.is_dir() and (path_input / fb.k_summaries_name).is_file():
                str_kind = k_facts
            elif path_input.is_file():
                str_kind = k_facts
        if str_kind not in (k_bundle, k_facts):
            raise FeedbackAggregateError(f"inputs[{n_index}] 无法识别输入类型", 2)
        lst_out.append({"kind": str_kind, "path": path_input, "index": n_index,
                        "ref": opt_ref or f"{str_kind}-{n_index}"})
    return lst_out


# ---------------------------------------------------------------------------
# 去重/冲突
# ---------------------------------------------------------------------------

def _source_ref(rec: dict) -> dict:
    js_raw = rec.get("raw_file") or {}
    js_meta = rec.get("metadata_file") or {}
    return {**rec["source"], "raw_sha256": js_raw.get("sha256"),
            "raw_size_bytes": js_raw.get("size_bytes"),
            "metadata_sha256": js_meta.get("sha256")}


def _variant(rec: dict) -> dict:
    norm = rec["facts"]
    js_ref = _source_ref(rec)
    return {**rec["source"], "facts_status": rec["facts_status"],
            "delivery_mode": rec["delivery"], "outcome": norm.get("outcome"),
            "recording_status": norm.get("recording_status"),
            "started_at": norm.get("started_at"),
            "raw_sha256": js_ref["raw_sha256"],
            "metadata_sha256": js_ref["metadata_sha256"]}


def _raw_sha(rec: dict) -> Optional[str]:
    return (rec.get("raw_file") or {}).get("sha256") \
        if isinstance(rec.get("raw_file"), dict) else None


def _meta_sha(rec: dict) -> Optional[str]:
    return (rec.get("metadata_file") or {}).get("sha256") \
        if isinstance(rec.get("metadata_file"), dict) else None


def _conflict(lst_records: List[dict], lst_reasons: List[str]) -> dict:
    dict_out = dict(lst_records[0])
    dict_out.update({
        "conflicted": True, "conflict_reasons": list(lst_reasons),
        "variants": sorted((_variant(rec) for rec in lst_records),
                           key=lambda item: (item["input_index"],
                                             _text(item["summary_line"]))),
        "sources": sorted((_source_ref(rec) for rec in lst_records),
                          key=lambda item: (item["input_index"],
                                            _text(item["summary_line"]))),
        "deduped": len(lst_records), "facts_status": k_conflict,
        "raw_verified": False, "metadata_verified": False,
    })
    return dict_out


def _merge(lst_records: List[dict]) -> dict:
    dict_out = dict(lst_records[0])
    dict_out.update({
        "sources": sorted((_source_ref(rec) for rec in lst_records),
                          key=lambda item: (item["input_index"],
                                            _text(item["summary_line"]))),
        "deduped": len(lst_records),
        "raw_verified": any(rec.get("raw_verified") for rec in lst_records),
        "metadata_verified": any(rec.get("metadata_verified")
                                 for rec in lst_records),
    })
    for str_role in ("raw", "metadata"):
        dict_rec = next((rec for rec in lst_records if rec.get(f"{str_role}_verified")),
                        next((rec for rec in lst_records if rec.get(f"{str_role}_file")),
                             None))
        if dict_rec is not None:
            dict_out[f"{str_role}_file"] = dict_rec.get(f"{str_role}_file")
    if dict_out["raw_verified"]:
        dict_out["delivery"] = "full"
    dict_out["facts_status"] = max(
        (rec.get("facts_status") or k_ok for rec in lst_records),
        key=lambda item: {k_ok: 0, k_missing: 1,
                          k_checksum_failed: 2, k_conflict: 3}[item])
    return dict_out


def _consolidate(lst_candidates: List[dict]) -> List[dict]:
    map_key: Dict[Tuple, List[dict]] = {}
    for rec in lst_candidates:
        map_key.setdefault(rec["key"], []).append(rec)
    lst_out = []
    for tuple_key in sorted(map_key, key=lambda item: (item[0], item[1], item[2])):
        lst_records = map_key[tuple_key]
        map_fp: Dict[str, List[dict]] = {}
        for rec in lst_records:
            map_fp.setdefault(_facts_fp(rec["facts"]), []).append(rec)
        lst_reasons = []
        if len(map_fp) > 1:
            lst_reasons.append("conflicting_facts")
        if any(rec["facts_status"] == k_conflict for rec in lst_records):
            lst_reasons.append("source_facts_conflict")
        if len({_raw_sha(rec) for rec in lst_records if _raw_sha(rec)}) > 1:
            lst_reasons.append("conflicting_raw_sha256")
        if len({_meta_sha(rec) for rec in lst_records if _meta_sha(rec)}) > 1:
            lst_reasons.append("conflicting_metadata_sha256")
        if lst_reasons:
            lst_out.append(_conflict(lst_records, lst_reasons))
        else:
            lst_out.append(_merge(next(iter(map_fp.values()))))
    return lst_out


# ---------------------------------------------------------------------------
# 分类
# ---------------------------------------------------------------------------

def _is_anomaly(norm: dict) -> bool:
    return (bool(norm.get("events")) if isinstance(norm.get("events"), list) else False) \
        or norm.get("outcome") in ("failure", "partial_success")


def _takeover(norm: dict) -> str:
    if not isinstance(norm.get("events"), list):
        return "unknown"
    for js_event in norm["events"]:
        str_type = js_event.get("type") if isinstance(js_event, dict) else None
        if isinstance(str_type, str) and str_type.lower() in k_takeover_types:
            return "takeover"
    return "none"


def _trajectory(rec: dict) -> str:
    if rec.get("conflicted"):
        return "conflict"
    if rec["facts_status"] != k_ok:
        return "unknown"
    norm = rec["facts"]
    str_recording = norm.get("recording_status")
    if str_recording == "not_saved":
        return "not_applicable"
    if str_recording != "saved":
        return "unknown"
    b_expected = _is_anomaly(norm)
    b_delivered = bool(rec.get("raw_verified"))
    if b_expected:
        return "delivered" if b_delivered else "missing"
    return "unexpected" if b_delivered else "not_applicable"


def _lineage(rec: dict) -> dict:
    norm, js_meta = rec["facts"], rec.get("metadata")
    js_sum_bind = norm.get("deployment") if isinstance(norm, dict) else None
    js_meta_bind = js_meta.get("deployment") if isinstance(js_meta, dict) else None
    dict_out = {"producer_declared": True, "platform_confirmed": False,
                "producer_identity_verified": False,
                "deployment_identity_status": (js_sum_bind or {}).get(
                    "identity_status") if isinstance(js_sum_bind, dict) else None}
    if not isinstance(js_meta, dict):
        dict_out["match_status"] = "not_delivered"
        return dict_out
    if not isinstance(js_sum_bind, dict) or not isinstance(js_meta_bind, dict):
        dict_out["match_status"] = "missing"
        return dict_out
    str_sum, str_meta = (js_sum_bind.get("identity_status"),
                         js_meta_bind.get("identity_status"))
    if str_sum != str_meta:
        dict_out["match_status"] = "mismatch"
    elif str_sum == "not_applicable":
        dict_out["match_status"] = "not_applicable"
    elif str_sum == "missing":
        dict_out["match_status"] = "missing"
    elif str_sum != "verified":
        dict_out["match_status"] = "missing"
    else:
        b_match = all(js_sum_bind.get(str_key) == js_meta_bind.get(str_key)
                      for str_key in fb.k_binding_fields)
        for str_key in fb.k_model_fields:
            if (norm.get(str_key) is not None and js_meta.get(str_key) is not None
                    and norm.get(str_key) != js_meta.get(str_key)):
                b_match = False
        dict_out["match_status"] = "match" if b_match else "mismatch"
    return dict_out


# ---------------------------------------------------------------------------
# 分组/计数
# ---------------------------------------------------------------------------

def _group_identity(rec: dict) -> dict:
    js_binding = rec.get("binding") or {}
    str_status = js_binding.get("identity_status") or "missing"
    dict_out = {"identity_status": str_status, "declaration_source": "producer",
                "service_run_id": None, "release_id": None, "release_sha256": None,
                "deployment_id": None, "runtime_id": None,
                "missing_reason": js_binding.get("missing_reason")}
    if str_status == "verified":
        for str_key in ("service_run_id", "release_id", "release_sha256",
                        "deployment_id", "runtime_id"):
            dict_out[str_key] = js_binding.get(str_key)
        dict_out["missing_reason"] = None
    elif str_status == "missing" and not dict_out["missing_reason"]:
        dict_out["missing_reason"] = "unknown"
    return dict_out


def _group_key(rec: dict):
    js_identity = _group_identity(rec)
    return ((js_identity["identity_status"], _text(js_identity["service_run_id"]),
             _text(js_identity["release_id"]), _text(js_identity["release_sha256"]),
             _text(js_identity["missing_reason"])),
            rec["facts"].get("task"), rec["facts"].get("scene"))


def _bucket() -> dict:
    return {
        "attempts_total": 0, "assessable_attempts": 0, "conflict_attempts": 0,
        "outcome_counts": {"success": 0, "partial_success": 0, "failure": 0,
                           "ambiguous": 0, "not_assessed": 0},
        "recording_counts": {"saved": 0, "not_saved": 0, "unknown": 0},
        "takeover": {"takeover_attempts": 0, "no_takeover_attempts": 0,
                     "unknown_attempts": 0, "numerator": 0, "denominator": 0,
                     "rate": None, "coverage_ratio": None},
        "trajectory": {"expected_full_attempts": 0, "delivered_full_attempts": 0,
                       "missing_full_attempts": 0, "not_applicable_attempts": 0,
                       "unexpected_full_attempts": 0, "unknown_attempts": 0,
                       "conflict_attempts": 0, "delivery_rate": None,
                       "complete": True, "missing_episode_ids": []},
        "lineage": {"match": 0, "mismatch": 0, "missing": 0,
                    "not_delivered": 0, "not_applicable": 0, "conflict": 0},
        "data_quality": {"facts_missing_attempts": 0,
                         "facts_checksum_failed_attempts": 0,
                         "facts_conflict_attempts": 0,
                         "recording_unknown_attempts": 0,
                         "duplicate_sources_merged": 0},
    }


def _add(bucket: dict, rec: dict) -> None:
    bucket["attempts_total"] += 1
    bucket["data_quality"]["duplicate_sources_merged"] += max(0, rec["deduped"] - 1)
    norm = rec["facts"]
    str_recording = norm.get("recording_status")
    if str_recording in ("saved", "not_saved"):
        bucket["recording_counts"][str_recording] += 1
    else:
        bucket["recording_counts"]["unknown"] += 1
        bucket["data_quality"]["recording_unknown_attempts"] += 1
    if rec["conflicted"]:
        bucket["conflict_attempts"] += 1
        bucket["data_quality"]["facts_conflict_attempts"] += 1
        bucket["lineage"]["conflict"] += 1
    else:
        if rec["facts_status"] == k_missing:
            bucket["data_quality"]["facts_missing_attempts"] += 1
        elif rec["facts_status"] == k_checksum_failed:
            bucket["data_quality"]["facts_checksum_failed_attempts"] += 1
        if rec["facts_status"] == k_ok:
            bucket["assessable_attempts"] += 1
            str_outcome = norm.get("outcome")
            bucket["outcome_counts"][
                str_outcome if str_outcome in k_outcomes else "not_assessed"] += 1
        else:
            bucket["outcome_counts"]["not_assessed"] += 1
        str_match = _lineage(rec)["match_status"]
        if str_match in bucket["lineage"]:
            bucket["lineage"][str_match] += 1
        else:
            bucket["lineage"]["missing"] += 1
    str_takeover = "unknown" if rec["conflicted"] else _takeover(norm)
    if str_takeover == "takeover":
        bucket["takeover"]["takeover_attempts"] += 1
    elif str_takeover == "none":
        bucket["takeover"]["no_takeover_attempts"] += 1
    else:
        bucket["takeover"]["unknown_attempts"] += 1
    str_trajectory = _trajectory(rec)
    js_tr = bucket["trajectory"]
    if str_trajectory == "conflict":
        js_tr["conflict_attempts"] += 1
    elif str_trajectory == "unknown":
        js_tr["unknown_attempts"] += 1
    elif str_trajectory == "not_applicable":
        js_tr["not_applicable_attempts"] += 1
    else:
        if _is_anomaly(norm) and norm.get("recording_status") == "saved":
            js_tr["expected_full_attempts"] += 1
        if str_trajectory == "delivered":
            js_tr["delivered_full_attempts"] += 1
        elif str_trajectory == "missing":
            js_tr["missing_full_attempts"] += 1
            js_tr["missing_episode_ids"].append(rec["episode_id"])
        elif str_trajectory == "unexpected":
            js_tr["unexpected_full_attempts"] += 1


def _finalise(bucket: dict) -> dict:
    js_out = bucket["outcome_counts"]
    n_confirmed = sum(js_out[str_key] for str_key in k_confirmed)
    bucket["denominators"] = {
        "attempts_total": bucket["attempts_total"],
        "assessable_attempts": bucket["assessable_attempts"],
        "conflict_attempts": bucket["conflict_attempts"],
        "confirmed_outcomes": n_confirmed,
        "unconfirmed_outcomes": js_out["ambiguous"] + js_out["not_assessed"],
        "result_confirmation_coverage": _ratio(
            n_confirmed, bucket["attempts_total"]),
    }
    bucket["success_rate"] = _ratio(js_out["success"], n_confirmed)
    js_takeover = bucket["takeover"]
    n_coverage = js_takeover["takeover_attempts"] + js_takeover["no_takeover_attempts"]
    js_takeover.update({"numerator": js_takeover["takeover_attempts"],
                        "denominator": n_coverage,
                        "rate": _ratio(js_takeover["takeover_attempts"], n_coverage),
                        "coverage_ratio": _ratio(n_coverage, bucket["attempts_total"])})
    js_tr = bucket["trajectory"]
    js_tr["missing_episode_ids"] = sorted(
        {str(item) for item in js_tr["missing_episode_ids"] if item is not None})
    js_tr["delivery_rate"] = _ratio(js_tr["delivered_full_attempts"],
                                    js_tr["expected_full_attempts"])
    js_tr["complete"] = not (js_tr["missing_full_attempts"]
                             or js_tr["unexpected_full_attempts"]
                             or js_tr["unknown_attempts"]
                             or js_tr["conflict_attempts"])
    return bucket


def _status(bucket: dict) -> str:
    if bucket["attempts_total"] == 0:
        return k_no_data
    if bucket["conflict_attempts"]:
        return k_conflict
    js_tr = bucket["trajectory"]
    js_quality = bucket["data_quality"]
    if (js_quality["facts_missing_attempts"]
            or js_quality["facts_checksum_failed_attempts"]
            or js_tr["missing_full_attempts"]
            or js_tr["unexpected_full_attempts"]
            or js_tr["unknown_attempts"]):
        return k_partial
    return k_complete


def _assessment(bucket: dict) -> str:
    if bucket["attempts_total"] == 0:
        return "not_assessed"
    n_unknown = (bucket["outcome_counts"]["ambiguous"]
                 + bucket["outcome_counts"]["not_assessed"]
                 + bucket["conflict_attempts"])
    if n_unknown == 0:
        return "assessed"
    return "not_assessed" if n_unknown >= bucket["attempts_total"] else "partial"


# ---------------------------------------------------------------------------
# 可选期望名单（只做漏供检测，独立于结果分母）
# ---------------------------------------------------------------------------

def _roster_key(js_entry) -> Tuple[Tuple[str, str, int], str]:
    if isinstance(js_entry, str):
        v_match = _re_eid.fullmatch(js_entry)
        if v_match is None:
            raise FeedbackAggregateError(f"期望名单 episode_id 非法: {js_entry!r}")
        return ((v_match.group(1), v_match.group(2), int(v_match.group(3))),
                js_entry)
    if not isinstance(js_entry, dict):
        raise FeedbackAggregateError("期望名单条目必须是字符串或对象")
    tuple_key = _stable_key(js_entry)
    if tuple_key[2] < 0 or not tuple_key[0] or not tuple_key[1]:
        str_eid = js_entry.get("episode_id")
        if isinstance(str_eid, str):
            return _roster_key(str_eid)
        raise FeedbackAggregateError("期望名单条目缺少稳定身份")
    return tuple_key, f"{tuple_key[0]}/{tuple_key[1]}/attempt-{tuple_key[2]}"


def _load_roster(roster) -> dict:
    if isinstance(roster, dict):
        js_root = roster
        by_data = _canonical(roster).encode("utf-8")
    else:
        path_file = Path(roster)
        try:
            by_data = fb._read_file_bytes(path_file, path_file.name,
                                          fb.k_max_record_bytes)
        except fb.FeedbackBundleError as exc:
            raise FeedbackAggregateError(str(exc)) from exc
        try:
            if path_file.suffix.lower() == ".json":
                js_root = fb._parse_json_bytes(by_data, path_file.name)
            else:
                lst_rows, lst_issues = fb._parse_jsonl_bytes(
                    by_data, path_file.name)
                if lst_issues:
                    raise FeedbackAggregateError("; ".join(lst_issues))
                js_root = {"expected_attempts": [item for _, item in lst_rows]}
        except fb.FeedbackBundleError as exc:
            raise FeedbackAggregateError(str(exc)) from exc
    if not isinstance(js_root, dict) or not isinstance(
            js_root.get("expected_attempts"), list):
        raise FeedbackAggregateError("期望名单根必须是含 expected_attempts 的对象")
    b_complete = js_root.get("complete", False)
    if not isinstance(b_complete, bool):
        raise FeedbackAggregateError("期望名单 complete 必须是布尔值")
    js_window = js_root.get("window")
    if js_window is not None:
        if (not isinstance(js_window, dict)
                or not fb._is_timestamp(js_window.get("start"))
                or not fb._is_timestamp(js_window.get("end"))):
            raise FeedbackAggregateError("期望名单 window 必须是 start/end RFC3339")
    set_keys = set()
    lst_expected = []
    for js_entry in js_root["expected_attempts"]:
        tuple_key, str_eid = _roster_key(js_entry)
        if tuple_key in set_keys:
            raise FeedbackAggregateError(f"期望名单重复尝试: {str_eid}")
        set_keys.add(tuple_key)
        lst_expected.append({"key": tuple_key, "episode_id": str_eid})
    return {"complete": b_complete, "window": js_window,
            "expected": lst_expected, "source_sha256": _sha256(by_data)}


def _coverage(roster: Optional[dict], lst_records: List[dict],
              window_start: str, window_end: str) -> dict:
    if roster is None:
        return {
            "scope": "supplied_attempts_only",
            "operational_window_complete": False,
            "expected_attempts_supplied": False,
            "expected_attempt_count": None,
            "observed_attempt_count": len(lst_records),
            "missing_attempt_count": None,
            "unexpected_attempt_count": None,
            "missing_attempts": [],
            "unexpected_attempts": [],
            "roster_ref": None,
            "note": "未提供独立期望名单：只覆盖已提供尝试；缺失数未知（null），不是 0。",
        }
    set_expected = {tuple(item["key"]) for item in roster["expected"]}
    set_observed = {rec["key"] for rec in lst_records}
    lst_missing = sorted(
        (item for item in roster["expected"]
         if tuple(item["key"]) not in set_observed),
        key=lambda item: (item["key"][0], item["key"][1], item["key"][2]))
    lst_unexpected = sorted(
        (rec for rec in lst_records if rec["key"] not in set_expected),
        key=lambda rec: (rec["key"][0], rec["key"][1], rec["key"][2]))
    b_window_ok = True
    if isinstance(roster.get("window"), dict):
        b_window_ok = (
            fb._parse_timestamp(roster["window"]["start"])
            == fb._parse_timestamp(window_start)
            and fb._parse_timestamp(roster["window"]["end"])
            == fb._parse_timestamp(window_end))
    b_complete = (roster["complete"] and b_window_ok
                  and not lst_missing and not lst_unexpected)
    return {
        "scope": "independent_roster_complete" if b_complete
        else "independent_roster_incomplete",
        "operational_window_complete": b_complete,
        "expected_attempts_supplied": True,
        "expected_attempt_count": len(roster["expected"]),
        "observed_attempt_count": len(lst_records),
        "missing_attempt_count": len(lst_missing),
        "unexpected_attempt_count": len(lst_unexpected),
        "missing_attempts": lst_missing,
        "unexpected_attempts": [
            {"key": list(rec["key"]), "episode_id": rec["episode_id"]}
            for rec in lst_unexpected],
        "roster_ref": {"source_sha256": roster["source_sha256"],
                       "complete": roster["complete"],
                       "window": roster.get("window")},
        "note": "期望名单只做漏供检测，不改变结果分母。",
    }


# ---------------------------------------------------------------------------
# 主流程
# ---------------------------------------------------------------------------

def aggregate_feedback(inputs, *, window_start: str, window_end: str,
                       expected_roster=None) -> dict:
    """从已核验批次或固定事实生成确定性诊断报告。"""

    _require_timestamp(window_start, "window_start")
    _require_timestamp(window_end, "window_end")
    dt_start = fb._parse_timestamp(window_start)
    dt_end = fb._parse_timestamp(window_end)
    if dt_end <= dt_start:
        raise FeedbackAggregateError("window_end 必须晚于 window_start", 2)

    lst_inputs = _normalise_inputs(inputs)
    lst_input_records, lst_candidates, lst_batch_issues = [], [], []
    for js_input in lst_inputs:
        if js_input["kind"] == k_bundle:
            js_record, lst_records, lst_issues = _load_bundle(js_input)
            for js_issue in lst_issues:
                lst_batch_issues.append({**js_issue, "input_index": js_input["index"],
                                         "input_ref": js_input["ref"]})
        else:
            js_record, lst_records = _load_facts(js_input)
        lst_input_records.append(js_record)
        lst_candidates.extend(lst_records)

    lst_records = _consolidate(lst_candidates)
    lst_window, lst_outside, lst_unknown_time = [], [], []
    for rec in lst_records:
        opt_started = rec["facts"].get("started_at")
        if not fb._is_timestamp(opt_started):
            lst_unknown_time.append(rec)
        elif not (dt_start <= fb._parse_timestamp(opt_started) < dt_end):
            lst_outside.append(rec)
        else:
            lst_window.append(rec)

    lst_window.sort(key=lambda rec: (_text(rec["facts"].get("started_at")),
                                     _text(rec["episode_id"])))
    map_groups: Dict[Tuple, List[dict]] = {}
    for rec in lst_window:
        map_groups.setdefault(_group_key(rec), []).append(rec)

    lst_groups, map_rec_group = [], {}
    for n_index, tuple_key in enumerate(sorted(
            map_groups, key=lambda item: (
                item[0], _text(item[1]), _text(item[2])))):
        str_group_id = f"g{n_index + 1:03d}"
        lst_group_records = map_groups[tuple_key]
        dict_bucket = _bucket()
        for rec in lst_group_records:
            _add(dict_bucket, rec)
            map_rec_group[id(rec)] = str_group_id
        _finalise(dict_bucket)
        js_identity = _group_identity(lst_group_records[0])
        lst_groups.append({
            "group_id": str_group_id, "identity": js_identity,
            "task": lst_group_records[0]["facts"].get("task"),
            "scene": lst_group_records[0]["facts"].get("scene"),
            "mapping_status": "mapped" if (
                lst_group_records[0]["facts"].get("task")
                and lst_group_records[0]["facts"].get("scene")) else "unmapped",
            "status": _status(dict_bucket),
            "assessment_status": _assessment(dict_bucket),
            "attempt_refs": sorted({str(rec["episode_id"])
                                    for rec in lst_group_records}),
            "counts": dict_bucket,
        })

    dict_totals = _bucket()
    for rec in lst_window:
        _add(dict_totals, rec)
    _finalise(dict_totals)

    js_roster = _load_roster(expected_roster) if expected_roster is not None else None
    js_coverage = _coverage(js_roster, lst_window, window_start, window_end)

    lst_attempts = []
    for rec in lst_window:
        norm = rec["facts"]
        lst_attempts.append({
            "episode_id": rec["episode_id"],
            "canonical_episode_id": rec["canonical_episode_id"],
            "key": list(rec["key"]), "group_id": map_rec_group.get(id(rec)),
            "task": norm.get("task"), "scene": norm.get("scene"),
            "started_at": norm.get("started_at"), "ended_at": norm.get("ended_at"),
            "recording_status": norm.get("recording_status"),
            "outcome": norm.get("outcome"), "delivery_mode": rec["delivery"],
            "facts_status": rec["facts_status"], "bundle_status": rec["bundle_status"],
            "deployment_identity_status": (rec.get("binding") or {}).get(
                "identity_status"),
            "takeover_status": "unknown" if rec["conflicted"] else _takeover(norm),
            "trajectory_status": _trajectory(rec),
            "lineage_match_status": _lineage(rec)["match_status"],
            "conflicted": rec["conflicted"],
            "conflict_reasons": list(rec["conflict_reasons"]),
            "deduped_sources": rec["deduped"],
            "sources": rec["sources"],
        })

    lst_conflicts = [{
        "episode_id": rec["episode_id"],
        "canonical_episode_id": rec["canonical_episode_id"],
        "key": list(rec["key"]), "group_id": map_rec_group.get(id(rec)),
        "reasons": list(rec["conflict_reasons"]), "variants": rec["variants"],
    } for rec in lst_records if rec["conflicted"]]

    lst_missing_full = [{
        "episode_id": rec["episode_id"], "group_id": map_rec_group.get(id(rec)),
        "delivery_mode": rec["delivery"], "bundle_status": rec["bundle_status"],
        "reason": "saved_anomaly_full_trajectory_not_delivered",
    } for rec in lst_window if _trajectory(rec) == "missing"]
    lst_missing_payloads = [{
        "episode_id": rec["episode_id"], "group_id": map_rec_group.get(id(rec)),
        "facts_status": rec["facts_status"], "issues": rec["issues"],
    } for rec in lst_window if rec["facts_status"] in (k_missing, k_checksum_failed)]

    js_report = {
        "schema_version": k_schema_version, "kind": k_kind,
        "report_mode": "diagnostic", "source_kind": "online_feedback",
        "dataset_role": "diagnostic", "platform_confirmed": False,
        "producer_declaration_only": True,
        "eligible_for_auto_recollection": False,
        "must_not_be_used_as": ["offline_validation"],
        "window": {"start": window_start, "end": window_end,
                   "basis": "started_at", "interval": "[start,end)"},
        "inputs": lst_input_records,
        "coverage": js_coverage,
        "completeness_scope": "supplied_attempts",
        "status": _status(dict_totals),
        "assessment_status": _assessment(dict_totals),
        "totals": dict_totals,
        "groups": lst_groups,
        "attempts": lst_attempts,
        "conflicts": lst_conflicts,
        "missing": {"missing_full_trajectory": lst_missing_full,
                    "missing_input_payloads": lst_missing_payloads},
        "excluded": {
            "outside_window_count": len(lst_outside),
            "outside_window_episode_ids": sorted(
                str(rec["episode_id"]) for rec in lst_outside),
            "unknown_started_at_count": len(lst_unknown_time),
            "unknown_started_at_episode_ids": sorted(
                str(rec["episode_id"]) for rec in lst_unknown_time),
        },
        "batch_issues": sorted(
            lst_batch_issues, key=lambda item: (
                item.get("input_index", -1), _text(item.get("status")),
                _text(item.get("path")), _text(item.get("reason")))),
        "lineage": {"producer_declared": True, "platform_confirmed": False,
                    "producer_identity_verified": False,
                    "note": "producer 声明不等于外部核验；离线不提升为平台确认。"},
        "notes": [
            "仅诊断：不是 offline_validation，不得自动触发复采。",
            "接管只统计显式事件；缺失记 unknown，不推断为零。",
            "完整轨迹缺失单列，不改变结果分母。",
            "未提供期望名单时，只覆盖已提供尝试，不声称运营窗口完整。",
        ],
    }
    return js_report


# ---------------------------------------------------------------------------
# CLI 共享参数与处理
# ---------------------------------------------------------------------------

def add_aggregate_arguments(parser):
    """给父级 CLI parser 添加 feedback aggregate 参数；方便测试共用。"""

    parser.add_argument("--bundle", action="append", default=None, metavar="PATH",
                        help="已核验反馈批次目录；可重复")
    parser.add_argument("--facts", action="append", default=None, metavar="PATH",
                        help="固定事实目录/episode_summaries.jsonl/JSON；可重复")
    parser.add_argument("--expected-roster", dest="expected_roster", default=None,
                        metavar="PATH",
                        help="可选独立期望尝试名单，只做漏供检测")
    parser.add_argument("--window-start", dest="window_start", required=True,
                        help="观察窗口起点（RFC3339，含）")
    parser.add_argument("--window-end", dest="window_end", required=True,
                        help="观察窗口终点（RFC3339，不含）")
    parser.add_argument("--output", default=None, help="写入 JSON 报告（不覆盖已有文件）")
    parser.add_argument("--json", action="store_true", help="输出 JSON 到 stdout")
    return parser


def _write_report(path_output: Path, js_report: dict) -> None:
    if path_output.is_symlink() or path_output.exists():
        raise FeedbackAggregateError(f"--output 已存在，拒绝覆盖: {path_output}")
    by_data = (json.dumps(js_report, ensure_ascii=False, sort_keys=True, indent=2)
               + "\n").encode("utf-8")
    try:
        with path_output.open("xb") as h_out:
            h_out.write(by_data)
    except FileExistsError as exc:
        raise FeedbackAggregateError(
            f"--output 已存在，拒绝覆盖: {path_output}") from exc
    except OSError as exc:
        raise FeedbackAggregateError(f"写入 --output 失败: {exc}") from exc


def cmd_feedback_aggregate(args) -> int:
    """CLI 入口；父级只负责注册该 handler。"""

    lst_inputs = []
    for n_index, str_path in enumerate(getattr(args, "bundle", None) or []):
        lst_inputs.append({"kind": k_bundle, "path": str_path,
                           "ref": f"bundle-{n_index}"})
    for n_index, str_path in enumerate(getattr(args, "facts", None) or []):
        lst_inputs.append({"kind": k_facts, "path": str_path,
                           "ref": f"facts-{n_index}"})
    if not lst_inputs:
        raise FeedbackAggregateError("至少需要一个 --bundle 或 --facts", 2)
    js_report = aggregate_feedback(
        lst_inputs, window_start=getattr(args, "window_start", None),
        window_end=getattr(args, "window_end", None),
        expected_roster=getattr(args, "expected_roster", None))
    path_output = getattr(args, "output", None)
    if path_output:
        _write_report(Path(path_output).expanduser(), js_report)
    if bool(getattr(args, "json", False)):
        print(json.dumps(js_report, ensure_ascii=False, sort_keys=True))
    elif not path_output:
        _print_report(js_report)
    return 0


def _print_report(js_report: dict) -> None:
    js_window, js_totals = js_report["window"], js_report["totals"]
    js_out, js_tr = js_totals["outcome_counts"], js_totals["trajectory"]
    print(f"线上证据聚合（诊断）：{js_report['status']}；"
          f"window={js_window['start']}..{js_window['end']}")
    print(f"attempts={js_totals['attempts_total']} "
          f"confirmed={js_totals['denominators']['confirmed_outcomes']} "
          f"success={js_out['success']} failure={js_out['failure']} "
          f"ambiguous={js_out['ambiguous']} 未评估={js_out['not_assessed']}")
    print(f"trajectory: expected={js_tr['expected_full_attempts']} "
          f"delivered={js_tr['delivered_full_attempts']} "
          f"missing={js_tr['missing_full_attempts']}；"
          f"coverage={js_report['coverage']['scope']}")
    for js_group in js_report["groups"]:
        print(f"  {js_group['group_id']} {js_group['task'] or '<unmapped>'}/"
              f"{js_group['scene'] or '<unmapped>'}: {js_group['status']}")
    print("说明：仅诊断；不是 offline_validation，不得自动触发复采。")


__all__ = ["FeedbackAggregateError", "add_aggregate_arguments",
           "aggregate_feedback", "cmd_feedback_aggregate"]
