"""采集端离线事实适配器：``python -m sp_admin.recorder_facts``。

本模块只处理**已经显式记录**的采集端事实，把它们投影成平台现有离线工具可直接
消费的 v1 事实文件；不联网、不控制机器人、不读 HDF5 内容、不修改输入目录，也
不从视频、文件名、``result_raw``、固定 ``control_mode``/``gate``、文件修改时间或
当前时钟推断身份、任务结果、控制覆盖或运行时身份。

输入（全部显式；缺失即显式报告，不补默认值）：

- ``--attempts``：录制尝试索引，``schema_version=1``，根对象
  ``{"schema_version":1,"robot_id":?,"collection_batch_id":?,"defaults":{...},
  "attempts":[...]}``。每个尝试给出 ``attempt_index``（同批次内不复用）、
  ``recording_status``、``started_at``/``ended_at``/``retention_expires_at``、
  ``task``/``scene``、``result_raw``（**仅录制器声明**）、``events``、``priority``、
  可选 ``episode_id``、``raw_path``/``raw_sha256`` 与采集器/配置版本。
- ``--control``：**观测到的**控制切换与**生产者声明的覆盖区间**，
  ``{"schema_version":1,"coverage":[{"episode_id"|"attempt_index",
  "started_at","observed_through_at","source","producer"}],
  "transitions":[{"attempt_index"|"episode_id","at","mode":"teleop"|"autonomous"|
  "policy","source"}]}``。只有覆盖区间**同时**覆盖 ``[started_at, ended_at]``
  且首个切换不晚于 ``started_at`` 时，才记 ``coverage=complete`` 和
  ``whole_episode=true``；否则记 ``partial``/``unknown``，``mode`` 归为
  ``unknown``（另记 ``observed_mode``），绝不声称纯遥操作可准入。
- ``--session``：**实际固定的**运行时会话（可为夹具），``schema_version=1``，
  单会话或 ``sessions[]``。会话必须显式关联本尝试（``episode_id`` 或唯一的
  ``attempt_index``），不得用全局默认/预期版本；``verified`` 还要求
  ``identity_source=bound_runtime_session`` 且 ``bound_at`` 落在本尝试时间段内。
  未绑定或未提供时写显式 ``identity_status=missing`` 与原因，不因此拒绝接收。
- ``--operator``：**操作员**结果，``{"schema_version":1,"results":[
  {"attempt_index"|"episode_id","outcome","outcome_source":"operator",
  "marked_by","marked_at","failure_reasons"}]}``。未标记的尝试写
  ``outcome=ambiguous`` / ``outcome_source=null``，绝不从 ``result_raw`` 推导。
  尝试索引里若出现 ``outcome``/``outcome_source``/``marked_by``/``marked_at``/
  ``failure_reasons`` 一律拒绝，确保操作员结果与录制器声明分离。

输出写入一个**新**目录 ``--output``（不得已存在）：

- ``episode_summaries.jsonl``：现有 ``sp-admin feedback pack`` 的事实行；
- ``metadata/attempt-NNNNNN.json``：§3.2 配套元数据（含控制证据块）；
- ``logs/attempt-NNNNNN.jsonl``：仅当尝试有显式事件时生成；
- ``control/attempt-NNNNNN.jsonl``：观测切换的规范化证据，供元数据
  ``control.evidence_ref`` 固定引用，并带 ``verification.status=
  producer_declared`` / ``platform_confirmed=false``；
- 可选 ``--collection``（需要尝试自带 ``task_id``/``scene_id``/``instruction``/
  ``operator_id``/``collection_task_ref``/``execution_order_ref``）：同时写
  ``facts.json``、``episodes/attempt-NNNNNN.json`` 与
  ``provenance/attempt-NNNNNN.json``，供 ``collection pack-capture`` 读取。
  本工具**不复制任何原始 HDF5**；``raw_path`` 按输入原样引用，调用方需在一次性
  打包源中提供该相对路径，让 pack-capture 完成唯一一次字节复制。

稳定身份：显式合法 ``episode_id`` 原样保留并核对组成；否则由
``robot_id/collection_batch_id/attempt_index`` 投影为 ``robot/batch/attempt-%06d``。
``transfer_id`` 不参与身份，因此重放或换摆渡批次不会重编号。重复的
``(robot_id, collection_batch_id, attempt_index)`` 直接拒绝。

退出码：0=事实生成且通过现有校验；1=输入事实/输出条件无效；2=命令行参数或环境错误。
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import shutil
import stat
import sys
from pathlib import Path
from typing import Dict, List, Optional, Sequence, Set, Tuple

from .common import AdminError
from . import feedback_bundle as fb

k_exit_ok = 0
k_exit_invalid = 1
k_exit_cli = 2

k_kind = "recorder_facts"
k_schema_version = 1
k_max_input_bytes = 16 * 1024 * 1024
k_max_attempts = 4096
k_max_transitions = 65536
k_max_events = 4096

k_record_statuses = ("saved", "not_saved")
k_outcomes = ("success", "partial_success", "failure", "ambiguous")
k_priorities = ("urgent", "normal")
k_control_segment_modes = ("teleop", "autonomous", "policy")
k_machine_modes = ("autonomous", "policy")

k_operator_claim_keys = (
    "outcome", "outcome_source", "marked_by", "marked_at", "failure_reasons",
)

k_code_invalid_input = "INVALID_INPUT"
k_code_invalid_identity = "INVALID_IDENTITY"
k_code_duplicate_attempt = "DUPLICATE_ATTEMPT"
k_code_missing_field = "MISSING_FIELD"
k_code_recorder_claim = "RECORDER_CLAIM_REJECTED"
k_code_digest_mismatch = "RAW_DIGEST_MISMATCH"
k_code_raw_missing = "RAW_FILE_MISSING"
k_code_control_mode = "UNSUPPORTED_CONTROL_MODE"
k_code_control_reference = "CONTROL_REFERENCE_INVALID"
k_code_control_coverage = "CONTROL_COVERAGE_INVALID"
k_code_session = "UNSUPPORTED_SESSION"
k_code_collection = "COLLECTION_FACTS_INVALID"
k_code_output_exists = "OUTPUT_EXISTS"
k_code_write_failed = "WRITE_FAILED"

k_verification = {"status": "producer_declared", "platform_confirmed": False}

_re_episode_id = fb._re_episode_id


class RecorderFactsError(AdminError):
    """面向操作者的错误；1=事实/输出条件不满足，2=命令行/环境错误。"""

    def __init__(self, str_message: str, n_exit_code: int = k_exit_cli) -> None:
        super().__init__(str_message)
        self.n_exit_code = n_exit_code


class _Problem(Exception):
    """内部失败：稳定 code、可读消息与可选路径。"""

    def __init__(self, str_code: str, str_message: str,
                 opt_path: Optional[str] = None) -> None:
        self.code = str_code
        self.message = str_message
        self.path = opt_path


# ---------------------------------------------------------------------------
# 通用读取与校验
# ---------------------------------------------------------------------------

def _new_report() -> dict:
    return {
        "valid": False,
        "kind": k_kind,
        "output": None,
        "attempts_checked": 0,
        "episodes": [],
        "collection_facts": False,
        "issues": [],
    }


def _add_issue(js_report: dict, str_code: str, str_message: str,
               opt_path: Optional[str] = None) -> None:
    js_report["issues"].append({
        "code": str_code,
        "path": opt_path,
        "message": str_message,
    })


def _read_json(path_file: Path, str_what: str):
    try:
        by_data = fb._read_file_bytes(path_file, str_what, k_max_input_bytes)
    except fb.FeedbackBundleError as exc:
        raise _Problem(k_code_invalid_input, f"{str_what}: {exc}",
                       str(path_file)) from exc
    try:
        return fb._parse_json_bytes(by_data, str_what)
    except fb.FeedbackBundleError as exc:
        raise _Problem(k_code_invalid_input, f"{str_what}: {exc}",
                       str(path_file)) from exc


def _require_text(opt_value, str_what: str, str_code: str = k_code_invalid_input) -> str:
    if not fb._is_text(opt_value, fb.k_max_business_id_bytes):
        raise _Problem(str_code,
                       f"{str_what} 必须是 1..{fb.k_max_business_id_bytes} 字节、"
                       "无控制字符的字符串")
    return opt_value


def _require_timestamp(opt_value, str_what: str) -> str:
    if not fb._is_timestamp(opt_value):
        raise _Problem(k_code_missing_field,
                       f"{str_what} 必须是显式给出、带时区的 RFC3339 时间")
    return opt_value


def _require_object(opt_value, str_what: str) -> dict:
    if not isinstance(opt_value, dict):
        raise _Problem(k_code_invalid_input, f"{str_what} 必须是 JSON 对象")
    return opt_value


def _reject_operator_claims(js_attempt: dict, str_episode_id: str) -> None:
    for str_key in k_operator_claim_keys:
        if str_key in js_attempt:
            raise _Problem(
                k_code_recorder_claim,
                f"{str_episode_id}: 尝试索引不得声明操作员字段 {str_key}；"
                "操作员结果只能来自 --operator",
                str_key)


def _normalize_events(v_raw_events, str_episode_id: str) -> List[dict]:
    if v_raw_events is None:
        return []
    if not isinstance(v_raw_events, list):
        raise _Problem(k_code_invalid_input, f"{str_episode_id}: events 必须是数组")
    if len(v_raw_events) > k_max_events:
        raise _Problem(k_code_invalid_input,
                       f"{str_episode_id}: events 超过 {k_max_events} 条上限")
    lst_events: List[dict] = []
    for n_index, js_event in enumerate(v_raw_events):
        if not isinstance(js_event, dict):
            raise _Problem(k_code_invalid_input,
                           f"{str_episode_id}: events[{n_index}] 必须是对象")
        str_type = _require_text(js_event.get("type"),
                                 f"{str_episode_id}.events[{n_index}].type")
        str_source = _require_text(js_event.get("source"),
                                   f"{str_episode_id}.events[{n_index}].source")
        str_at = _require_timestamp(js_event.get("at"),
                                    f"{str_episode_id}.events[{n_index}].at")
        lst_events.append({"type": str_type, "at": str_at, "source": str_source})
    lst_events.sort(key=lambda js_event: (fb._parse_timestamp(js_event["at"]),
                                          js_event["type"], js_event["source"]))
    return lst_events


# ---------------------------------------------------------------------------
# 录制尝试索引
# ---------------------------------------------------------------------------

def _load_attempts(path_attempts: Path) -> List[dict]:
    js_root = _require_object(_read_json(path_attempts, "--attempts"), "--attempts")
    if js_root.get("schema_version") != k_schema_version:
        raise _Problem(k_code_invalid_input, "--attempts.schema_version 必须为 1")
    v_raw = js_root.get("attempts")
    if not isinstance(v_raw, list) or not v_raw:
        raise _Problem(k_code_invalid_input,
                       "--attempts.attempts 必须是非空数组")
    if len(v_raw) > k_max_attempts:
        raise _Problem(k_code_invalid_input,
                       f"--attempts 超过 {k_max_attempts} 个尝试上限")

    js_defaults = js_root.get("defaults")
    if js_defaults is not None and not isinstance(js_defaults, dict):
        raise _Problem(k_code_invalid_input, "--attempts.defaults 必须是对象")

    str_default_robot = js_root.get("robot_id")
    str_default_batch = js_root.get("collection_batch_id")

    lst_attempts: List[dict] = []
    set_indices: Set[Tuple[str, str, int]] = set()
    set_ids: Set[str] = set()
    for n_pos, js_raw in enumerate(v_raw):
        if not isinstance(js_raw, dict):
            raise _Problem(k_code_invalid_input,
                           f"--attempts.attempts[{n_pos}] 必须是对象")
        js_attempt = dict(js_defaults or {})
        js_attempt.update(js_raw)

        str_robot = js_attempt.get("robot_id", str_default_robot)
        str_batch = js_attempt.get("collection_batch_id", str_default_batch)
        if not fb._is_text(str_robot, fb.k_max_business_id_bytes):
            raise _Problem(k_code_invalid_identity,
                           f"--attempts.attempts[{n_pos}] 缺少显式 robot_id")
        if not fb._is_text(str_batch, fb.k_max_business_id_bytes):
            raise _Problem(k_code_invalid_identity,
                           f"--attempts.attempts[{n_pos}] 缺少显式 collection_batch_id")

        n_attempt = js_attempt.get("attempt_index")
        if isinstance(n_attempt, bool) or not isinstance(n_attempt, int) or n_attempt < 0:
            raise _Problem(k_code_invalid_identity,
                           f"--attempts.attempts[{n_pos}] attempt_index 必须是非负整数")

        str_derived_id = f"{str_robot}/{str_batch}/attempt-{n_attempt:06d}"
        opt_explicit_id = js_attempt.get("episode_id")
        if opt_explicit_id is None:
            str_episode_id = str_derived_id
        else:
            if not fb._is_text(opt_explicit_id, fb.k_max_episode_id_bytes):
                raise _Problem(k_code_invalid_identity,
                               f"--attempts.attempts[{n_pos}] episode_id 不合法")
            v_match = _re_episode_id.fullmatch(opt_explicit_id)
            if v_match is None:
                raise _Problem(
                    k_code_invalid_identity,
                    f"--attempts.attempts[{n_pos}] episode_id 必须是 "
                    "robot_id/collection_batch_id/attempt-N")
            if (v_match.group(1) != str_robot or v_match.group(2) != str_batch or
                    int(v_match.group(3)) != n_attempt):
                raise _Problem(
                    k_code_invalid_identity,
                    f"--attempts.attempts[{n_pos}] episode_id 与 "
                    "robot_id/collection_batch_id/attempt_index 不一致")
            str_episode_id = opt_explicit_id

        v_key = (str_robot, str_batch, n_attempt)
        if v_key in set_indices:
            raise _Problem(k_code_duplicate_attempt,
                           f"重复的尝试身份: {str_episode_id}")
        if str_episode_id in set_ids:
            raise _Problem(k_code_duplicate_attempt,
                           f"重复的 episode_id: {str_episode_id}")
        set_indices.add(v_key)
        set_ids.add(str_episode_id)

        _reject_operator_claims(js_attempt, str_episode_id)

        str_status = js_attempt.get("recording_status")
        if str_status not in k_record_statuses:
            raise _Problem(k_code_invalid_input,
                           f"{str_episode_id}: recording_status 必须是 saved/not_saved")
        str_started = _require_timestamp(js_attempt.get("started_at"),
                                         f"{str_episode_id}.started_at")
        str_ended = _require_timestamp(js_attempt.get("ended_at"),
                                       f"{str_episode_id}.ended_at")
        if fb._parse_timestamp(str_ended) < fb._parse_timestamp(str_started):
            raise _Problem(k_code_invalid_input,
                           f"{str_episode_id}: ended_at 早于 started_at")
        str_retention = _require_timestamp(
            js_attempt.get("retention_expires_at"),
            f"{str_episode_id}.retention_expires_at")

        str_priority = js_attempt.get("priority")
        if str_priority not in k_priorities:
            raise _Problem(k_code_missing_field,
                           f"{str_episode_id}: priority 必须是 urgent/normal")
        lst_events = _normalize_events(js_attempt.get("events"), str_episode_id)

        opt_raw_path = js_attempt.get("raw_path")
        opt_raw_sha = js_attempt.get("raw_sha256")
        if opt_raw_path is not None:
            if str_status != "saved":
                raise _Problem(k_code_invalid_input,
                               f"{str_episode_id}: not_saved 尝试不得声明 raw_path")
            if not isinstance(opt_raw_path, str) or opt_raw_path == "":
                raise _Problem(k_code_invalid_input,
                               f"{str_episode_id}: raw_path 必须是非空字符串")
            if Path(opt_raw_path).is_absolute() or ".." in Path(opt_raw_path).parts:
                raise _Problem(k_code_invalid_input,
                               f"{str_episode_id}: raw_path 必须是安全相对路径")
        if opt_raw_sha is not None and not fb._is_sha256(opt_raw_sha):
            raise _Problem(k_code_invalid_input,
                           f"{str_episode_id}: raw_sha256 必须是 64 位小写十六进制")

        dict_attempt = {
            "episode_id": str_episode_id,
            "robot_id": str_robot,
            "collection_batch_id": str_batch,
            "attempt_index": n_attempt,
            "recording_status": str_status,
            "started_at": str_started,
            "ended_at": str_ended,
            "retention_expires_at": str_retention,
            "priority": str_priority,
            "events": lst_events,
            "raw_path": opt_raw_path if str_status == "saved" else None,
            "raw_sha256_declared": opt_raw_sha,
            "task": js_attempt.get("task"),
            "scene": js_attempt.get("scene"),
            "instruction": js_attempt.get("instruction"),
            "operator_id": js_attempt.get("operator_id"),
            "task_id": js_attempt.get("task_id"),
            "scene_id": js_attempt.get("scene_id"),
            "result_raw": js_attempt.get("result_raw"),
            "recorder_version": js_attempt.get("recorder_version"),
            "profile_version": js_attempt.get("profile_version"),
            "collection_mode": js_attempt.get("collection_mode"),
            "model_version": js_attempt.get("model_version"),
            "model_sha256": js_attempt.get("model_sha256"),
            "model_digest_scope": js_attempt.get("model_digest_scope"),
            "collection_task_ref": js_attempt.get("collection_task_ref"),
            "execution_order_ref": js_attempt.get("execution_order_ref"),
        }
        for str_key in ("task", "scene", "instruction", "operator_id",
                        "task_id", "scene_id", "result_raw", "recorder_version",
                        "profile_version", "collection_mode", "model_version",
                        "model_digest_scope"):
            opt_value = dict_attempt[str_key]
            if opt_value is not None and not isinstance(opt_value, str):
                raise _Problem(k_code_invalid_input,
                               f"{str_episode_id}: {str_key} 必须是字符串或空值")
        if dict_attempt["model_sha256"] is not None and \
                not fb._is_sha256(dict_attempt["model_sha256"]):
            raise _Problem(k_code_invalid_input,
                           f"{str_episode_id}: model_sha256 必须是 64 位小写十六进制")
        for str_key in ("collection_task_ref", "execution_order_ref"):
            opt_ref = dict_attempt[str_key]
            if opt_ref is not None and not isinstance(opt_ref, dict):
                raise _Problem(k_code_invalid_input,
                               f"{str_episode_id}: {str_key} 必须是对象")
        lst_attempts.append(dict_attempt)
    return lst_attempts


# ---------------------------------------------------------------------------
# 控制切换、覆盖区间与整段证据
# ---------------------------------------------------------------------------

def _resolve_control_key(js_raw: dict, n_pos: int, str_what: str,
                         map_by_id: Dict[str, dict],
                         map_by_index: Dict[int, List[str]]) -> str:
    opt_id = js_raw.get("episode_id")
    if opt_id is not None:
        if not isinstance(opt_id, str) or opt_id not in map_by_id:
            raise _Problem(k_code_control_reference,
                           f"{str_what}[{n_pos}] 引用未知 episode_id: {opt_id!r}")
        return opt_id
    n_attempt = js_raw.get("attempt_index")
    if isinstance(n_attempt, bool) or not isinstance(n_attempt, int):
        raise _Problem(k_code_control_reference,
                       f"{str_what}[{n_pos}] 缺少 episode_id 或 attempt_index")
    v_candidates = map_by_index.get(n_attempt, [])
    if len(v_candidates) != 1:
        raise _Problem(
            k_code_control_reference,
            f"{str_what}[{n_pos}] attempt_index {n_attempt} 对应 "
            f"{len(v_candidates)} 个尝试；请改用 episode_id")
    return v_candidates[0]


def _load_control(path_control: Optional[Path],
                  lst_attempts: List[dict]) -> Tuple[Dict[str, List[dict]],
                                                     Dict[str, dict]]:
    """读取观测切换与生产者覆盖区间；按 episode_id 归组。"""

    if path_control is None:
        return {}, {}
    js_root = _require_object(_read_json(path_control, "--control"), "--control")
    if js_root.get("schema_version") != k_schema_version:
        raise _Problem(k_code_invalid_input, "--control.schema_version 必须为 1")

    map_by_id = {dict_attempt["episode_id"]: dict_attempt for dict_attempt in lst_attempts}
    map_by_index: Dict[int, List[str]] = {}
    for dict_attempt in lst_attempts:
        map_by_index.setdefault(dict_attempt["attempt_index"], []).append(
            dict_attempt["episode_id"])

    v_raw_coverage = js_root.get("coverage")
    if v_raw_coverage is None:
        v_raw_coverage = []
    if not isinstance(v_raw_coverage, list):
        raise _Problem(k_code_control_coverage, "--control.coverage 必须是数组")
    map_coverage: Dict[str, dict] = {}
    for n_pos, js_raw in enumerate(v_raw_coverage):
        if not isinstance(js_raw, dict):
            raise _Problem(k_code_control_coverage,
                           f"--control.coverage[{n_pos}] 必须是对象")
        str_episode_id = _resolve_control_key(
            js_raw, n_pos, "--control.coverage", map_by_id, map_by_index)
        if str_episode_id in map_coverage:
            raise _Problem(k_code_control_coverage,
                           f"--control.coverage 重复声明: {str_episode_id}")
        str_started = _require_timestamp(js_raw.get("started_at"),
                                         f"--control.coverage[{n_pos}].started_at")
        str_through = _require_timestamp(
            js_raw.get("observed_through_at"),
            f"--control.coverage[{n_pos}].observed_through_at")
        if fb._parse_timestamp(str_through) < fb._parse_timestamp(str_started):
            raise _Problem(k_code_control_coverage,
                           f"--control.coverage[{n_pos}] observed_through_at "
                           "早于 started_at")
        opt_source = js_raw.get("source")
        if opt_source is not None:
            _require_text(opt_source, f"--control.coverage[{n_pos}].source")
        opt_producer = js_raw.get("producer")
        if opt_producer is not None and not isinstance(opt_producer, dict):
            raise _Problem(k_code_control_coverage,
                           f"--control.coverage[{n_pos}].producer 必须是对象")
        map_coverage[str_episode_id] = {
            "started_at": str_started,
            "observed_through_at": str_through,
            "source": opt_source,
            "producer": opt_producer,
        }

    v_raw = js_root.get("transitions")
    if v_raw is None:
        v_raw = []
    if not isinstance(v_raw, list):
        raise _Problem(k_code_invalid_input, "--control.transitions 必须是数组")
    if len(v_raw) > k_max_transitions:
        raise _Problem(k_code_invalid_input,
                       f"--control 超过 {k_max_transitions} 条切换上限")

    map_groups: Dict[str, List[dict]] = {str_id: [] for str_id in map_by_id}
    for n_pos, js_raw in enumerate(v_raw):
        if not isinstance(js_raw, dict):
            raise _Problem(k_code_invalid_input,
                           f"--control.transitions[{n_pos}] 必须是对象")
        str_episode_id = _resolve_control_key(
            js_raw, n_pos, "--control.transitions", map_by_id, map_by_index)
        str_mode = js_raw.get("mode")
        if str_mode not in k_control_segment_modes:
            raise _Problem(
                k_code_control_mode,
                f"--control.transitions[{n_pos}] mode 不支持: {str_mode!r}；"
                f"只接受 {', '.join(k_control_segment_modes)}")
        str_source = _require_text(js_raw.get("source"),
                                   f"--control.transitions[{n_pos}].source")
        str_at = _require_timestamp(js_raw.get("at"),
                                    f"--control.transitions[{n_pos}].at")
        map_groups[str_episode_id].append({
            "at": str_at, "mode": str_mode, "source": str_source,
        })
    for lst_rows in map_groups.values():
        lst_rows.sort(key=lambda js_row: fb._parse_timestamp(js_row["at"]))
    return ({str_id: lst_rows for str_id, lst_rows in map_groups.items()
             if lst_rows}, map_coverage)


def _span_covers(dict_attempt: dict, dict_span: dict) -> bool:
    return (fb._parse_timestamp(dict_span["started_at"]) <=
            fb._parse_timestamp(dict_attempt["started_at"]) and
            fb._parse_timestamp(dict_span["observed_through_at"]) >=
            fb._parse_timestamp(dict_attempt["ended_at"]))


def _derive_control(dict_attempt: dict, lst_transitions: List[dict],
                    opt_span: Optional[dict],
                    str_relative_path: str) -> Tuple[Optional[dict], Optional[bytes], str]:
    """由观测切换 + 生产者覆盖区间推导控制证据；不完整时不得声称 complete。"""

    if not lst_transitions:
        return None, None, "missing_transitions"

    str_started = dict_attempt["started_at"]
    str_ended = dict_attempt["ended_at"]
    dt_start = fb._parse_timestamp(str_started)
    dt_end = fb._parse_timestamp(str_ended)

    v_in_window = [js_row for js_row in lst_transitions
                   if fb._parse_timestamp(js_row["at"]) <= dt_end]
    if not v_in_window:
        return None, None, "out_of_window"

    # 首个不晚于开始时间的切换决定起始模式；更晚的切换只证明其后片段。
    opt_initial = None
    for js_row in v_in_window:
        if fb._parse_timestamp(js_row["at"]) <= dt_start:
            opt_initial = js_row
    b_initial_known = opt_initial is not None
    b_span_covers = opt_span is not None and _span_covers(dict_attempt, opt_span)
    if opt_span is None:
        str_coverage = "unknown"
    elif not b_span_covers:
        str_coverage = "partial"
    elif b_initial_known:
        str_coverage = "complete"
    else:
        str_coverage = "partial"
    b_whole = str_coverage == "complete"

    lst_segments: List[Tuple[str, str]] = []
    dt_cursor = dt_start
    opt_mode = opt_initial["mode"] if opt_initial is not None else None
    for js_row in v_in_window:
        dt_at = fb._parse_timestamp(js_row["at"])
        if opt_mode is not None and dt_at > dt_cursor:
            lst_segments.append((opt_mode, js_row["at"]))
        if dt_at > dt_cursor:
            dt_cursor = dt_at
        opt_mode = js_row["mode"]
    if opt_mode is not None and dt_end >= dt_cursor:
        lst_segments.append((opt_mode, str_ended))

    set_modes = {str_mode for str_mode, _ in lst_segments}
    b_teleop = "teleop" in set_modes
    b_machine = any(str_mode in k_machine_modes for str_mode in set_modes)
    if b_teleop and b_machine:
        str_observed_mode = "mixed"
    elif b_teleop:
        str_observed_mode = "teleop_only"
    elif b_machine:
        str_observed_mode = "policy_eval"
    else:
        str_observed_mode = "unknown"

    n_autonomous = sum(1 for str_mode, _ in lst_segments
                       if str_mode in k_machine_modes)
    n_takeover = 0
    opt_prev = opt_initial["mode"] if opt_initial is not None else None
    for js_row in v_in_window:
        str_mode = js_row["mode"]
        if (opt_prev in k_machine_modes and str_mode == "teleop" and
                fb._parse_timestamp(js_row["at"]) >= dt_start):
            n_takeover += 1
        opt_prev = str_mode

    # 覆盖不完整时不得输出可被误读为可准入的 teleop_only/policy_eval。
    str_mode = str_observed_mode if b_whole else "unknown"

    lst_lines: List[str] = []
    for n_seq, js_row in enumerate(v_in_window, 1):
        lst_lines.append(json.dumps({
            "seq": n_seq,
            "at": js_row["at"],
            "mode": js_row["mode"],
            "source": js_row["source"],
        }, ensure_ascii=False, sort_keys=True))
    by_evidence = ("\n".join(lst_lines) + "\n").encode("utf-8")
    str_sha = hashlib.sha256(by_evidence).hexdigest()
    dict_block = {
        "mode": str_mode,
        "observed_mode": str_observed_mode,
        "coverage": str_coverage,
        "autonomous_intervals": n_autonomous,
        "takeover_count": n_takeover,
        "whole_episode": b_whole,
        "coverage_span": dict(opt_span) if opt_span is not None else None,
        "verification": dict(k_verification),
        "evidence_ref": {"path": str_relative_path, "sha256": str_sha},
    }
    str_status = "derived" if b_whole else f"coverage_{str_coverage}"
    return dict_block, by_evidence, str_status


# ---------------------------------------------------------------------------
# 运行时会话与操作员结果
# ---------------------------------------------------------------------------

def _normalize_session(js_session: dict, str_what: str) -> dict:
    if not isinstance(js_session, dict):
        raise _Problem(k_code_session, f"{str_what} 必须是对象")
    js_binding = {
        str_key: js_session.get(str_key)
        for str_key in (fb.k_binding_fields + ("identity_status", "missing_reason",
                                               "service_id"))
    }
    opt_status = js_session.get("identity_status")
    if opt_status is None:
        # 未声明身份：显式 missing，不拒绝；不把其它字段拼成 verified。
        js_binding = {
            "identity_status": "missing",
            "missing_reason": "runtime_session_identity_status_not_declared",
        }
    opt_model_version = js_session.get("model_version")
    opt_model_sha = js_session.get("model_sha256")
    opt_model_scope = js_session.get("model_digest_scope")
    js_view, lst_reasons = fb._check_deployment_ref(
        {"deployment_ref": js_binding, "model_version": opt_model_version,
         "model_sha256": opt_model_sha, "model_digest_scope": opt_model_scope},
        opt_model_version, opt_model_sha, opt_model_scope)
    if lst_reasons:
        raise _Problem(k_code_session,
                       f"{str_what}: " + "; ".join(lst_reasons))
    return {
        "episode_id": js_session.get("episode_id"),
        "attempt_index": js_session.get("attempt_index"),
        "robot_id": js_session.get("robot_id"),
        "collection_batch_id": js_session.get("collection_batch_id"),
        "deployment": js_view,
        "model_version": opt_model_version,
        "model_sha256": opt_model_sha,
        "model_digest_scope": opt_model_scope,
        "bound_through_at": js_session.get("bound_through_at"),
    }


def _load_sessions(path_session: Optional[Path]) -> List[dict]:
    if path_session is None:
        return []
    js_root = _require_object(_read_json(path_session, "--session"), "--session")
    if js_root.get("schema_version") != k_schema_version:
        raise _Problem(k_code_invalid_input, "--session.schema_version 必须为 1")
    if "sessions" in js_root:
        v_raw = js_root.get("sessions")
        if not isinstance(v_raw, list):
            raise _Problem(k_code_session, "--session.sessions 必须是数组")
        return [_normalize_session(js_item, f"--session.sessions[{n_pos}]")
                for n_pos, js_item in enumerate(v_raw)]
    if "session" in js_root:
        return [_normalize_session(js_root["session"], "--session.session")]
    return [_normalize_session(js_root, "--session")]


def _select_session(lst_sessions: List[dict], dict_attempt: dict,
                    map_index_unique: Dict[int, bool]) -> Tuple[Optional[dict], str]:
    str_episode_id = dict_attempt["episode_id"]
    n_attempt = dict_attempt["attempt_index"]
    str_robot = dict_attempt["robot_id"]
    str_batch = dict_attempt["collection_batch_id"]

    v_matched = [js_session for js_session in lst_sessions
                 if js_session.get("episode_id") == str_episode_id]
    if not v_matched:
        for js_session in lst_sessions:
            if js_session.get("episode_id") is not None:
                continue
            if js_session.get("attempt_index") != n_attempt:
                continue
            if not map_index_unique.get(n_attempt, False):
                raise _Problem(
                    k_code_session,
                    f"{str_episode_id}: attempt_index {n_attempt} 在尝试索引中不唯一，"
                    "运行时会话必须用 episode_id 绑定")
            if (js_session.get("robot_id") is not None and
                    js_session.get("robot_id") != str_robot):
                continue
            if (js_session.get("collection_batch_id") is not None and
                    js_session.get("collection_batch_id") != str_batch):
                continue
            v_matched.append(js_session)
    if len(v_matched) > 1:
        raise _Problem(k_code_session,
                       f"{str_episode_id}: 匹配到多个运行时会话，拒绝猜测")
    if len(v_matched) != 1:
        # 未提供绑定不等于数据不可接收；显式 missing，不用全局预期版本。
        return None, "not_bound"

    js_session = v_matched[0]
    if js_session["deployment"].get("identity_status") == "verified":
        str_bound_at = js_session["deployment"].get("bound_at")
        if (fb._parse_timestamp(str_bound_at) <
                fb._parse_timestamp(dict_attempt["started_at"]) or
                fb._parse_timestamp(str_bound_at) >
                fb._parse_timestamp(dict_attempt["ended_at"])):
            raise _Problem(
                k_code_session,
                f"{str_episode_id}: verified 会话 bound_at 不在本尝试时间段内")
        opt_bound_through = js_session.get("bound_through_at")
        if opt_bound_through is not None:
            _require_timestamp(opt_bound_through,
                               f"{str_episode_id}.session.bound_through_at")
            if (fb._parse_timestamp(opt_bound_through) <
                    fb._parse_timestamp(dict_attempt["ended_at"])):
                raise _Problem(
                    k_code_session,
                    f"{str_episode_id}: 会话 bound_through_at 未覆盖尝试结束时间")
    return js_session, "bound"


def _load_operator_results(path_operator: Optional[Path],
                           lst_attempts: List[dict]) -> Dict[str, dict]:
    if path_operator is None:
        return {}
    js_root = _require_object(_read_json(path_operator, "--operator"), "--operator")
    if js_root.get("schema_version") != k_schema_version:
        raise _Problem(k_code_invalid_input, "--operator.schema_version 必须为 1")
    v_raw = js_root.get("results")
    if not isinstance(v_raw, list):
        raise _Problem(k_code_invalid_input, "--operator.results 必须是数组")
    map_by_id = {dict_attempt["episode_id"]: dict_attempt for dict_attempt in lst_attempts}
    map_by_index: Dict[int, List[str]] = {}
    for dict_attempt in lst_attempts:
        map_by_index.setdefault(dict_attempt["attempt_index"], []).append(
            dict_attempt["episode_id"])

    map_results: Dict[str, dict] = {}
    for n_pos, js_raw in enumerate(v_raw):
        if not isinstance(js_raw, dict):
            raise _Problem(k_code_invalid_input,
                           f"--operator.results[{n_pos}] 必须是对象")
        opt_id = js_raw.get("episode_id")
        if opt_id is not None:
            if not isinstance(opt_id, str) or opt_id not in map_by_id:
                raise _Problem(k_code_invalid_input,
                               f"--operator.results[{n_pos}] 引用未知 episode_id: "
                               f"{opt_id!r}")
            str_episode_id = opt_id
        else:
            n_attempt = js_raw.get("attempt_index")
            if isinstance(n_attempt, bool) or not isinstance(n_attempt, int):
                raise _Problem(k_code_invalid_input,
                               f"--operator.results[{n_pos}] 缺少 episode_id 或 "
                               "attempt_index")
            v_candidates = map_by_index.get(n_attempt, [])
            if len(v_candidates) != 1:
                raise _Problem(k_code_invalid_input,
                               f"--operator.results[{n_pos}] attempt_index {n_attempt} "
                               f"对应 {len(v_candidates)} 个尝试；请改用 episode_id")
            str_episode_id = v_candidates[0]
        if str_episode_id in map_results:
            raise _Problem(k_code_invalid_input,
                           f"--operator 重复结果: {str_episode_id}")

        str_outcome = js_raw.get("outcome")
        if str_outcome not in k_outcomes:
            raise _Problem(k_code_invalid_input,
                           f"--operator {str_episode_id}: outcome 不在词表内")
        opt_source = js_raw.get("outcome_source")
        if opt_source not in (None, "operator"):
            raise _Problem(k_code_invalid_input,
                           f"--operator {str_episode_id}: outcome_source 只接受 "
                           "operator 或空")
        opt_marked_by = js_raw.get("marked_by")
        opt_marked_at = js_raw.get("marked_at")
        if opt_source == "operator":
            _require_text(opt_marked_by,
                          f"--operator {str_episode_id}.marked_by")
            _require_timestamp(opt_marked_at,
                               f"--operator {str_episode_id}.marked_at")
        else:
            if str_outcome != "ambiguous":
                raise _Problem(k_code_invalid_input,
                               f"--operator {str_episode_id}: 未确认来源时 outcome "
                               "必须为 ambiguous")
            if opt_marked_by is not None or opt_marked_at is not None:
                raise _Problem(k_code_invalid_input,
                               f"--operator {str_episode_id}: 未确认来源时 "
                               "marked_by/marked_at 必须为空")
        opt_reasons = js_raw.get("failure_reasons")
        if opt_reasons is None:
            lst_reasons: List[str] = []
        elif not isinstance(opt_reasons, list):
            raise _Problem(k_code_invalid_input,
                           f"--operator {str_episode_id}: failure_reasons 必须是数组")
        else:
            lst_reasons = [
                _require_text(opt_reason,
                              f"--operator {str_episode_id}.failure_reasons[{n_index}]")
                for n_index, opt_reason in enumerate(opt_reasons)]
        map_results[str_episode_id] = {
            "outcome": str_outcome,
            "outcome_source": opt_source,
            "marked_by": opt_marked_by,
            "marked_at": opt_marked_at,
            "failure_reasons": lst_reasons,
        }
    return map_results


# ---------------------------------------------------------------------------
# 原始文件摘要
# ---------------------------------------------------------------------------

def _resolve_raw_digest(dict_attempt: dict,
                        opt_raw_root: Optional[Path]) -> Tuple[Optional[str], str]:
    """校验/计算保存尝试的原始摘要；不读取 HDF5 内容、不复制文件。"""

    opt_raw_path = dict_attempt["raw_path"]
    if opt_raw_path is None:
        return None, "absent"
    if opt_raw_root is None:
        if dict_attempt["raw_sha256_declared"] is not None:
            raise _Problem(k_code_raw_missing,
                           f"{dict_attempt['episode_id']}: 声明了 raw_sha256 但未提供 "
                           "--raw-root，无法校验")
        return None, "missing_root"
    path_raw = opt_raw_root / Path(opt_raw_path)
    try:
        st_info = os.stat(path_raw, follow_symlinks=False)
    except OSError as exc:
        raise _Problem(k_code_raw_missing,
                       f"{dict_attempt['episode_id']}: 原始文件不可读 {opt_raw_path}: "
                       f"{exc}") from exc
    if stat.S_ISLNK(st_info.st_mode) or not stat.S_ISREG(st_info.st_mode):
        raise _Problem(k_code_raw_missing,
                       f"{dict_attempt['episode_id']}: 原始路径必须是常规文件: "
                       f"{opt_raw_path}")
    str_actual = fb._sha256_file(path_raw)
    opt_declared = dict_attempt["raw_sha256_declared"]
    if opt_declared is not None and opt_declared != str_actual:
        raise _Problem(k_code_digest_mismatch,
                       f"{dict_attempt['episode_id']}: 声明的 raw_sha256 与实际文件不符")
    return str_actual, "verified"


# ---------------------------------------------------------------------------
# 事实投影
# ---------------------------------------------------------------------------

def _build_summary(dict_attempt: dict, map_session: Optional[dict],
                   str_session_state: str, opt_operator: Optional[dict],
                   opt_control: Optional[dict], opt_raw_sha: Optional[str],
                   str_raw_state: str) -> dict:
    str_episode_id = dict_attempt["episode_id"]
    if map_session is not None:
        js_deployment = map_session["deployment"]
        opt_model_version = (dict_attempt["model_version"]
                             if dict_attempt["model_version"] is not None
                             else map_session["model_version"])
        opt_model_sha = (dict_attempt["model_sha256"]
                         if dict_attempt["model_sha256"] is not None
                         else map_session["model_sha256"])
        opt_model_scope = (dict_attempt["model_digest_scope"]
                           if dict_attempt["model_digest_scope"] is not None
                           else map_session["model_digest_scope"])
        for opt_left, opt_right in (
                (dict_attempt["model_version"], map_session["model_version"]),
                (dict_attempt["model_sha256"], map_session["model_sha256"]),
                (dict_attempt["model_digest_scope"], map_session["model_digest_scope"])):
            if opt_left is not None and opt_right is not None and opt_left != opt_right:
                raise _Problem(k_code_session,
                               f"{str_episode_id}: 尝试与运行时会话的模型字段不一致")
    else:
        js_deployment = fb._binding_view(
            "missing", f"runtime_session_not_bound:{str_session_state}")
        opt_model_version = dict_attempt["model_version"]
        opt_model_sha = dict_attempt["model_sha256"]
        opt_model_scope = dict_attempt["model_digest_scope"]

    # 用最终模型字段重新核对部署身份，避免只验证夹具而放过组合冲突。
    _, lst_binding_reasons = fb._check_deployment_ref(
        {"deployment_ref": js_deployment, "model_version": opt_model_version,
         "model_sha256": opt_model_sha, "model_digest_scope": opt_model_scope},
        opt_model_version, opt_model_sha, opt_model_scope)
    if lst_binding_reasons:
        raise _Problem(k_code_session,
                       f"{str_episode_id}: " + "; ".join(lst_binding_reasons))

    if opt_operator is not None:
        js_operator = opt_operator
    else:
        js_operator = {
            "outcome": "ambiguous",
            "outcome_source": None,
            "marked_by": None,
            "marked_at": None,
            "failure_reasons": [],
        }

    dict_summary = {
        "episode_id": str_episode_id,
        "robot_id": dict_attempt["robot_id"],
        "collection_batch_id": dict_attempt["collection_batch_id"],
        "attempt_index": dict_attempt["attempt_index"],
        "started_at": dict_attempt["started_at"],
        "ended_at": dict_attempt["ended_at"],
        "recording_status": dict_attempt["recording_status"],
        "task": dict_attempt["task"],
        "scene": dict_attempt["scene"],
        "model_version": opt_model_version,
        "model_sha256": opt_model_sha,
        "model_digest_scope": opt_model_scope,
        "deployment_ref": js_deployment,
        "recorder_version": dict_attempt["recorder_version"],
        "profile_version": dict_attempt["profile_version"],
        "collection_mode": dict_attempt["collection_mode"],
        "result_raw": dict_attempt["result_raw"],
        "outcome": js_operator["outcome"],
        "outcome_source": js_operator["outcome_source"],
        "marked_by": js_operator["marked_by"],
        "marked_at": js_operator["marked_at"],
        "failure_reasons": js_operator["failure_reasons"],
        "events": dict_attempt["events"],
        "priority": dict_attempt["priority"],
        "retention_expires_at": dict_attempt["retention_expires_at"],
        "raw_digest": opt_raw_sha,
        "raw_digest_status": str_raw_state,
    }
    if opt_control is not None:
        dict_summary["control"] = opt_control
        dict_summary["evidence_verification"] = dict(k_verification)
    return dict_summary


def _validate_summary(dict_summary: dict) -> dict:
    str_episode_id = dict_summary["episode_id"]
    norm, lst_reasons = fb._check_common_record(
        dict_summary, f"摘要 {str_episode_id}", False)
    lst_reasons.extend(fb._check_episode_identity(norm, str_episode_id))
    if lst_reasons:
        raise _Problem(k_code_invalid_input,
                       f"{str_episode_id}: " + "; ".join(lst_reasons))
    return norm


def _validate_metadata(dict_metadata: dict, dict_summary: dict,
                       norm_summary: dict, str_relative_path: str) -> None:
    lst_reasons = fb._check_metadata_schema(dict_metadata)
    norm_metadata, lst_field_reasons = fb._check_common_record(
        dict_metadata, str_relative_path, False)
    lst_reasons.extend(lst_field_reasons)
    str_episode_id = dict_metadata["episode_id"]
    lst_reasons.extend(fb._check_episode_identity(norm_metadata, str_episode_id))
    lst_reasons.extend(fb._check_metadata_binding(
        dict_metadata, norm_metadata, dict_summary, norm_summary, str_relative_path))
    if lst_reasons:
        raise _Problem(k_code_invalid_input,
                       f"{str_relative_path}: " + "; ".join(lst_reasons))


# ---------------------------------------------------------------------------
# 输出
# ---------------------------------------------------------------------------

def _pretty_bytes(js_value) -> bytes:
    return (json.dumps(js_value, ensure_ascii=False, indent=2, sort_keys=True)
            + "\n").encode("utf-8")


def _relative_attempt_path(str_prefix: str, n_attempt: int, str_suffix: str) -> str:
    return f"{str_prefix}/attempt-{n_attempt:06d}.{str_suffix}"


def _normalize_ref(opt_ref, str_id_key: str, str_episode_id: str) -> dict:
    if not isinstance(opt_ref, dict):
        raise _Problem(k_code_collection,
                       f"{str_episode_id}: 需要 {str_id_key} 引用对象")
    if not fb._is_text(opt_ref.get(str_id_key), fb.k_max_business_id_bytes):
        raise _Problem(k_code_collection,
                       f"{str_episode_id}: {str_id_key} 引用缺少合法 {str_id_key}")
    return dict(opt_ref)


def _collection_descriptor(dict_attempt: dict, opt_raw_sha: Optional[str],
                           opt_control: Optional[dict]) -> Tuple[dict, Optional[dict]]:
    str_episode_id = dict_attempt["episode_id"]
    for str_key in ("task_id", "scene_id", "instruction", "operator_id",
                    "collection_task_ref", "execution_order_ref"):
        opt_value = dict_attempt[str_key]
        if opt_value is None or opt_value == "":
            raise _Problem(k_code_collection,
                           f"{str_episode_id}: --collection 需要显式 {str_key}")
    js_task_ref = _normalize_ref(dict_attempt["collection_task_ref"],
                                 "collection_task_id", str_episode_id)
    js_order_ref = _normalize_ref(dict_attempt["execution_order_ref"],
                                  "execution_order_id", str_episode_id)
    dict_attempt_doc = {
        "schema_version": k_schema_version,
        "episode_id": str_episode_id,
        "collection_batch_id": dict_attempt["collection_batch_id"],
        "task_id": dict_attempt["task_id"],
        "scene_id": dict_attempt["scene_id"],
        "started_at": dict_attempt["started_at"],
        "recording_status": dict_attempt["recording_status"],
        "operator_id": dict_attempt["operator_id"],
        "robot_id": dict_attempt["robot_id"],
        "instruction": dict_attempt["instruction"],
        "collection_task_ref": js_task_ref,
        "execution_order_ref": js_order_ref,
    }
    if dict_attempt["recording_status"] != "saved":
        return dict_attempt_doc, None
    if opt_raw_sha is None:
        raise _Problem(k_code_collection,
                       f"{str_episode_id}: --collection 的 saved 尝试需要可校验的 raw")
    if opt_control is None:
        raise _Problem(k_code_collection,
                       f"{str_episode_id}: --collection 的 saved 尝试需要观测控制证据")
    dict_attempt_doc["source_group_id"] = opt_raw_sha
    dict_prov = {
        "schema_version": k_schema_version,
        "episode_id": str_episode_id,
        "collection_batch_id": dict_attempt["collection_batch_id"],
        "task_id": dict_attempt["task_id"],
        "scene_id": dict_attempt["scene_id"],
        "instruction": dict_attempt["instruction"],
        "operator_id": dict_attempt["operator_id"],
        "robot_id": dict_attempt["robot_id"],
        "started_at": dict_attempt["started_at"],
        "recording_status": "saved",
        "source_group_id": opt_raw_sha,
        "collection_task_ref": js_task_ref,
        "execution_order_ref": js_order_ref,
        "control": dict(opt_control),
    }
    return dict_attempt_doc, dict_prov


def _build_records(lst_attempts: List[dict],
                   map_transitions: Dict[str, List[dict]],
                   map_coverage: Dict[str, dict],
                   lst_sessions: List[dict], map_operator: Dict[str, dict],
                   opt_raw_root: Optional[Path],
                   b_collection: bool) -> List[dict]:
    map_index_counts: Dict[int, int] = {}
    for dict_attempt in lst_attempts:
        n_attempt = dict_attempt["attempt_index"]
        map_index_counts[n_attempt] = map_index_counts.get(n_attempt, 0) + 1
    map_index_unique = {n_attempt: n_count == 1
                        for n_attempt, n_count in map_index_counts.items()}

    lst_records: List[dict] = []
    for dict_attempt in lst_attempts:
        str_episode_id = dict_attempt["episode_id"]
        opt_raw_sha, str_raw_state = _resolve_raw_digest(dict_attempt, opt_raw_root)

        str_control_rel = _relative_attempt_path(
            "control", dict_attempt["attempt_index"], "jsonl")
        opt_control, opt_control_bytes, str_control_state = _derive_control(
            dict_attempt, map_transitions.get(str_episode_id, []),
            map_coverage.get(str_episode_id), str_control_rel)

        map_session, str_session_state = _select_session(
            lst_sessions, dict_attempt, map_index_unique)
        opt_operator = map_operator.get(str_episode_id)

        dict_summary = _build_summary(
            dict_attempt, map_session, str_session_state, opt_operator,
            opt_control, opt_raw_sha, str_raw_state)
        norm_summary = _validate_summary(dict_summary)

        dict_metadata = {"schema_version": k_schema_version, **dict_summary}
        str_metadata_rel = _relative_attempt_path(
            "metadata", dict_attempt["attempt_index"], "json")
        _validate_metadata(dict_metadata, dict_summary, norm_summary,
                           str_metadata_rel)

        str_log_rel = _relative_attempt_path(
            "logs", dict_attempt["attempt_index"], "jsonl")
        opt_log_bytes = None
        if dict_attempt["events"]:
            opt_log_bytes = ("\n".join(
                json.dumps(js_event, ensure_ascii=False, sort_keys=True)
                for js_event in dict_attempt["events"]) + "\n").encode("utf-8")

        dict_record = {
            "attempt": dict_attempt,
            "summary": dict_summary,
            "metadata": dict_metadata,
            "metadata_rel": str_metadata_rel,
            "control": opt_control,
            "control_bytes": opt_control_bytes,
            "control_rel": str_control_rel if opt_control_bytes is not None else None,
            "control_status": str_control_state,
            "log_bytes": opt_log_bytes,
            "log_rel": str_log_rel if opt_log_bytes is not None else None,
            "raw_sha": opt_raw_sha,
            "raw_status": str_raw_state,
            "session_state": str_session_state,
            "collection_attempt": None,
            "collection_provenance": None,
        }
        if b_collection:
            dict_attempt_doc, opt_prov = _collection_descriptor(
                dict_attempt, opt_raw_sha, opt_control)
            dict_record["collection_attempt"] = dict_attempt_doc
            dict_record["collection_provenance"] = opt_prov
        lst_records.append(dict_record)
    return lst_records


def _write_records(path_output: Path, lst_records: List[dict],
                   b_collection: bool) -> None:
    if path_output.exists() or path_output.is_symlink():
        raise _Problem(k_code_output_exists,
                       f"--output 已存在，拒绝覆盖: {path_output}")
    if not path_output.parent.is_dir():
        raise _Problem(k_code_output_exists,
                       f"--output 的父目录不存在: {path_output.parent}")

    # 先在内存里算好全部内容，再一次性创建输出目录；校验失败不留下半成品。
    lst_summary_lines = [
        json.dumps(dict_record["summary"], ensure_ascii=False, sort_keys=True)
        for dict_record in lst_records]
    by_summaries = ("\n".join(lst_summary_lines) + "\n").encode("utf-8")

    try:
        path_output.mkdir()
    except OSError as exc:
        raise _Problem(k_code_write_failed,
                       f"创建输出目录失败: {exc}", str(path_output)) from exc

    try:
        (path_output / "episode_summaries.jsonl").write_bytes(by_summaries)
        for dict_record in lst_records:
            dict_attempt = dict_record["attempt"]
            n_attempt = dict_attempt["attempt_index"]

            path_metadata = path_output.joinpath(*dict_record["metadata_rel"].split("/"))
            path_metadata.parent.mkdir(parents=True, exist_ok=True)
            path_metadata.write_bytes(_pretty_bytes(dict_record["metadata"]))

            if dict_record["control_bytes"] is not None:
                path_control = path_output.joinpath(*dict_record["control_rel"].split("/"))
                path_control.parent.mkdir(parents=True, exist_ok=True)
                path_control.write_bytes(dict_record["control_bytes"])

            if dict_record["log_bytes"] is not None:
                path_log = path_output.joinpath(*dict_record["log_rel"].split("/"))
                path_log.parent.mkdir(parents=True, exist_ok=True)
                path_log.write_bytes(dict_record["log_bytes"])

            if not b_collection:
                continue
            path_attempt_doc = path_output / _relative_attempt_path(
                "episodes", n_attempt, "json")
            path_attempt_doc.parent.mkdir(parents=True, exist_ok=True)
            path_attempt_doc.write_bytes(_pretty_bytes(
                dict_record["collection_attempt"]))
            opt_prov = dict_record["collection_provenance"]
            if opt_prov is not None:
                path_prov = path_output / _relative_attempt_path(
                    "provenance", n_attempt, "json")
                path_prov.parent.mkdir(parents=True, exist_ok=True)
                path_prov.write_bytes(_pretty_bytes(opt_prov))

        if b_collection:
            lst_facts: List[dict] = []
            for dict_record in lst_records:
                dict_attempt = dict_record["attempt"]
                n_attempt = dict_attempt["attempt_index"]
                js_facts_episode = {
                    "episode_id": dict_attempt["episode_id"],
                    "recording_status": dict_attempt["recording_status"],
                    "attempt_path": _relative_attempt_path(
                        "episodes", n_attempt, "json"),
                }
                if dict_attempt["recording_status"] == "saved":
                    js_facts_episode["raw_path"] = dict_attempt["raw_path"]
                    js_facts_episode["provenance_path"] = _relative_attempt_path(
                        "provenance", n_attempt, "json")
                    if dict_record["control_rel"] is not None:
                        js_facts_episode["control_path"] = dict_record["control_rel"]
                lst_facts.append(js_facts_episode)
            (path_output / "facts.json").write_bytes(_pretty_bytes({
                "schema_version": k_schema_version,
                "episodes": lst_facts,
                "execution_events": [],
            }))
    except (OSError, _Problem) as exc:
        shutil.rmtree(path_output, ignore_errors=True)
        if isinstance(exc, _Problem):
            raise
        raise _Problem(k_code_write_failed,
                       f"写入输出目录失败: {exc}", str(path_output)) from exc


# ---------------------------------------------------------------------------
# 主流程
# ---------------------------------------------------------------------------

def _require_input_file(opt_value, str_what: str) -> Path:
    if not isinstance(opt_value, str) or opt_value == "":
        raise RecorderFactsError(f"需要 {str_what} <文件>", k_exit_cli)
    path_file = Path(opt_value).expanduser()
    try:
        st_info = os.stat(path_file, follow_symlinks=False)
    except OSError as exc:
        raise RecorderFactsError(f"{str_what} 不可读: {path_file}: {exc}",
                                 k_exit_cli) from exc
    if stat.S_ISLNK(st_info.st_mode) or not stat.S_ISREG(st_info.st_mode):
        raise RecorderFactsError(f"{str_what} 必须是常规文件: {path_file}",
                                 k_exit_cli)
    return path_file.resolve()


def _require_optional_dir(opt_value, str_what: str) -> Optional[Path]:
    if opt_value is None:
        return None
    path_dir = Path(opt_value).expanduser()
    if path_dir.is_symlink() or not path_dir.is_dir():
        raise RecorderFactsError(f"{str_what} 不是已存在的目录: {path_dir}",
                                 k_exit_cli)
    return path_dir.resolve()


def _require_output(opt_value) -> Path:
    if not isinstance(opt_value, str) or opt_value in ("", "."):
        raise RecorderFactsError("需要 --output <新目录>", k_exit_cli)
    path_out = Path(opt_value).expanduser()
    if path_out.is_symlink():
        raise RecorderFactsError(f"--output 不能是符号链接: {path_out}", k_exit_cli)
    path_out = path_out.resolve()
    if path_out == path_out.parent:
        raise RecorderFactsError("--output 不能是文件系统根目录", k_exit_cli)
    if path_out.exists():
        raise RecorderFactsError(f"--output 已存在，拒绝覆盖: {path_out}",
                                 k_exit_cli)
    if not path_out.parent.is_dir():
        raise RecorderFactsError(f"--output 的父目录不存在: {path_out.parent}",
                                 k_exit_cli)
    return path_out


def generate(path_output: Path, path_attempts: Path,
             path_control: Optional[Path] = None,
             path_session: Optional[Path] = None,
             path_operator: Optional[Path] = None,
             path_raw_root: Optional[Path] = None,
             b_collection: bool = False) -> dict:
    """投影并写出采集端事实；返回可直接打印/断言的报告。"""

    js_report = _new_report()
    try:
        lst_attempts = _load_attempts(path_attempts)
        map_transitions, map_coverage = _load_control(path_control, lst_attempts)
        lst_sessions = _load_sessions(path_session)
        map_operator = _load_operator_results(path_operator, lst_attempts)
        lst_records = _build_records(
            lst_attempts, map_transitions, map_coverage, lst_sessions,
            map_operator, path_raw_root, b_collection)
        _write_records(path_output, lst_records, b_collection)

        js_report.update({
            "valid": True,
            "output": str(path_output),
            "attempts_checked": len(lst_records),
            "collection_facts": bool(b_collection),
            "episodes": [{
                "episode_id": dict_record["attempt"]["episode_id"],
                "recording_status": dict_record["attempt"]["recording_status"],
                "outcome": dict_record["summary"]["outcome"],
                "raw_digest": dict_record["raw_sha"],
                "raw_digest_status": dict_record["raw_status"],
                "control_status": dict_record["control_status"],
                "control": dict_record["control"],
                "deployment_identity": dict_record["summary"]["deployment_ref"],
                "quality_evidence_status": (
                    dict_record["summary"].get("evidence_verification")
                    or dict(k_verification))["status"],
            } for dict_record in lst_records],
        })
        return js_report
    except _Problem as exc:
        _add_issue(js_report, exc.code, exc.message, exc.path)
        return js_report
    except OSError as exc:
        _add_issue(js_report, k_code_write_failed, f"输出失败: {exc}")
        return js_report


def _print_report(js_report: dict, b_json: bool) -> None:
    if b_json:
        print(json.dumps(js_report, ensure_ascii=False, sort_keys=True))
        return
    str_state = "通过" if js_report.get("valid") else "未通过"
    print(f"采集端离线事实：{str_state}")
    if js_report.get("output"):
        print(f"输出目录: {js_report['output']}")
    print(f"attempts_checked: {js_report.get('attempts_checked', 0)}")
    for js_episode in js_report.get("episodes") or []:
        str_control = js_episode.get("control_status") or "missing"
        js_control = js_episode.get("control")
        if isinstance(js_control, dict):
            str_control = f"{js_control.get('mode')}/{js_control.get('coverage')}"
        print(f"  - {js_episode['episode_id']}: {js_episode['recording_status']} / "
              f"{js_episode['outcome']} / control={str_control} / "
              f"raw={js_episode.get('raw_digest_status')}")
    for js_item in js_report.get("issues") or []:
        print(f"  - [{js_item['code']}] {js_item['path'] or '-'}: "
              f"{js_item['message']}")
    if js_report.get("valid"):
        print("说明：通过只表示事实文件格式与既有校验；不代表采集成功、"
              "任务验收合格或已入库。")


# ---------------------------------------------------------------------------
# 参数与命令（供 sp-cli / sp-admin 复用，不重复定义参数）
# ---------------------------------------------------------------------------

def add_recorder_facts_arguments(parser: argparse.ArgumentParser) -> argparse.ArgumentParser:
    """把 recorder-facts 的全部参数挂到调用方 parser 上并返回它。"""

    parser.add_argument("--attempts", required=True,
                        help="录制尝试索引 JSON（schema_version=1）")
    parser.add_argument("--control", default=None,
                        help="观测控制切换与覆盖区间 JSON（可选）")
    parser.add_argument("--session", default=None,
                        help="实际固定且绑定到本尝试的运行时会话 JSON（可选）")
    parser.add_argument("--operator", default=None,
                        help="操作员结果 JSON（可选；缺失即 ambiguous）")
    parser.add_argument("--raw-root", dest="raw_root", default=None,
                        help="保存尝试 raw_path 的只读根目录（可选，用于摘要校验）")
    parser.add_argument("--output", required=True,
                        help="新的输出目录（须不存在）")
    parser.add_argument("--collection", action="store_true",
                        help="同时生成 collection pack-capture 的 facts/描述文件"
                             "（不复制原始 HDF5）")
    parser.add_argument("--json", action="store_true",
                        help="输出 JSON 报告")
    return parser


def _make_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        prog="python -m sp_admin.recorder_facts",
        description="把采集端显式尝试索引、观测控制切换/覆盖区间、"
                    "绑定运行时会话与操作员结果投影成现有离线工具可消费的 v1 事实。")
    return add_recorder_facts_arguments(parser)


def cmd_recorder_facts(args) -> int:
    """命令入口：接受已由 argparse 解析的 args，返回进程退出码。"""

    try:
        path_attempts = _require_input_file(getattr(args, "attempts", None), "--attempts")
        opt_control = getattr(args, "control", None)
        opt_session = getattr(args, "session", None)
        opt_operator = getattr(args, "operator", None)
        path_control = _require_input_file(opt_control, "--control") if opt_control else None
        path_session = _require_input_file(opt_session, "--session") if opt_session else None
        path_operator = (_require_input_file(opt_operator, "--operator")
                         if opt_operator else None)
        path_raw_root = _require_optional_dir(getattr(args, "raw_root", None), "--raw-root")
        path_output = _require_output(getattr(args, "output", None))
    except RecorderFactsError as exc:
        print(str(exc), file=sys.stderr)
        return exc.n_exit_code

    js_report = generate(path_output, path_attempts, path_control, path_session,
                         path_operator, path_raw_root,
                         bool(getattr(args, "collection", False)))
    _print_report(js_report, bool(getattr(args, "json", False)))
    return k_exit_ok if js_report.get("valid") else k_exit_invalid


def main(argv: Optional[Sequence[str]] = None) -> int:
    return cmd_recorder_facts(_make_parser().parse_args(argv))


if __name__ == "__main__":
    sys.exit(main())


__all__ = [
    "RecorderFactsError",
    "add_recorder_facts_arguments",
    "cmd_recorder_facts",
    "generate",
    "main",
]
