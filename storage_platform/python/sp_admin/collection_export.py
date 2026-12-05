"""采集任务证据导出 CLI：把后端证据导出响应渲染为离线归档。

见 docs/collection-task-management-design.md §4.2（计数与缺口）、§7.2（导出记录）。

输入是固定证据导出接口返回的 JSON 根对象，形状由本工具与后端约定：

    {
      "schema_version": 1,
      "collection_task_ref": {"collection_task_id": ..., "revision": ..., "sha256": ...},
      "observed_at": "...RFC3339 带时区...",
      "state_version": 1,
      "kind": "closure" | "observation",
      "closure_id": "...",                     # 仅 closure
      "episode_evidence_sha256": "...64 位小写十六进制...",
      "counts": {...},
      "episodes": [{...}]
    }

本工具只做三件事：

1. 原样保存后端证据响应为 ``evidence.json``（逐字节复制，不重新序列化、不接受人工
   改写）；所有校验只读输入，校验失败时一个输出文件也不创建。
2. 由同一份证据派生人读工作清单 ``worklist.csv``。``qualification`` 等验收结论逐字
   取自后端，不在客户端重新判定“合格”；CSV 单元格做公式注入防护。
3. 生成 ``checksums.sha256``；``--manifest`` 时另生成确定性 ``manifest.json``
   （不含当前时钟，清单不摘要自身与 checksums）。

``episode_evidence_sha256`` 只按仓库/服务端同形的 canonical JSON（对象键升序、紧凑、
UTF-8）对 ``episodes`` 数组重算，不按 CSV、也不按 ``evidence.json`` 的文件字节。对
observation 还要求固定 ``state_version``/``observed_at`` 且名单未截断：登记数必须等于
实际 episode 数，且不得出现 ``truncated=true``/非空 ``next_cursor`` 等标志。

退出码：0=已生成并通过自检；1=证据不完整/清单不一致/输出已存在或写入失败；
2=命令行参数或工具环境错误。工具不联网、不读存储目录、不读当前时钟。
"""

from __future__ import annotations

import csv
import hashlib
import io
import json
import os
import re
import shutil
import stat
import tempfile
from datetime import datetime
from pathlib import Path
from typing import Dict, List, Optional

from .common import AdminError

k_exit_ok = 0
k_exit_invalid = 1
k_exit_cli = 2

k_schema_version = 1
k_evidence_name = "evidence.json"
k_worklist_name = "worklist.csv"
k_manifest_name = "manifest.json"
k_checksums_name = "checksums.sha256"

# 与采集任务 API 的“单任务最多登记 512 次尝试”同口径；超出即视为截断/异常输入。
k_max_episodes = 512
k_max_reason_codes = 32
k_max_input_bytes = 16 * 1024 * 1024
k_max_business_id_bytes = 256
k_max_episode_id_bytes = 512
k_max_path_bytes = 1024
k_max_json_int = 2 ** 53 - 1

k_kind_closure = "closure"
k_kind_observation = "observation"
k_recording_statuses = ("saved", "not_saved")
k_qualifications = ("qualified", "pending", "rejected", "excluded")

# §4.2 的计数口径；reported_attempt_count 允许缺失或为 null（外部声明未知）。
k_required_counts = ("target_count", "assigned_quota", "registered_attempt_count",
                     "saved_count", "not_saved_count", "delivered_count",
                     "delivery_pending_count", "qualified_count", "pending_count",
                     "rejected_count", "excluded_count", "shortfall", "surplus")

k_worklist_columns = (
    "episode_id",
    "execution_order_id",
    "recording_status",
    "delivered",
    "qualification",
    "reason_codes",
    "artifact_package_id",
    "artifact_version",
    "artifact_manifest_digest",
    "artifact_path",
    "artifact_sha256",
    "collection_batch_id",
    "task_id",
    "scene_id",
    "instruction",
    "operator_id",
    "robot_id",
    "started_at",
    "source_group_id",
    "observed_at",
    "observation_status",
)

# 稳定问题码；沿用采集交接工具已发布的容器级词汇，新增仅限本工具。
k_code_invalid_evidence = "INVALID_EVIDENCE"
k_code_invalid_reference = "INVALID_REFERENCE"
k_code_invalid_counts = "INVALID_COUNTS"
k_code_digest_mismatch = "DIGEST_MISMATCH"
k_code_episode_limit = "EPISODE_LIMIT"
k_code_incomplete_input = "INCOMPLETE_INPUT"
k_code_path_unsafe = "PATH_UNSAFE"
k_code_file_missing = "FILE_MISSING"
k_code_file_unreadable = "FILE_UNREADABLE"
k_code_file_too_large = "FILE_TOO_LARGE"
k_code_output_exists = "OUTPUT_EXISTS"
k_code_output_invalid = "OUTPUT_INVALID"
k_code_write_failed = "WRITE_FAILED"

_re_time_rfc3339 = re.compile(
    r"^\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}(?:\.\d{1,9})?(?:Z|[+-]\d{2}:\d{2})$")
_re_sha256 = re.compile(r"[0-9a-f]{64}")
_re_control_char = re.compile(r"[\x00-\x1f\x7f]")
# 电子表格把以这些字符开头的单元格当公式/命令解释。
k_csv_formula_prefixes = ("=", "+", "-", "@", "\t", "\r", "\n")


class CollectionExportError(AdminError):
    """带退出码的工具级错误（2：命令行参数或工具环境）。"""

    def __init__(self, str_message: str, n_exit_code: int = k_exit_cli) -> None:
        super().__init__(str_message)
        self.n_exit_code = n_exit_code


class _Problem(Exception):
    """内核发现的单点证据问题；处理器把它转成 issues 并中止输出。"""

    def __init__(self, str_code: str, str_message: str,
                 opt_path: Optional[str] = None) -> None:
        super().__init__(str_message)
        self.code = str_code
        self.message = str_message
        self.path = opt_path


# ---------------------------------------------------------------------------
# 通用：严格 JSON、canonical JSON、摘要、时间与字段
# ---------------------------------------------------------------------------

def _reject_duplicate_keys(v_pairs):
    map_out = {}
    for str_key, js_value in v_pairs:
        if str_key in map_out:
            raise ValueError("重复键: " + str_key)
        map_out[str_key] = js_value
    return map_out


def _reject_constant(str_value: str):
    raise ValueError("非有限 JSON 数值: " + str_value)


def _check_json_values(js_value, str_what: str, str_code: str) -> None:
    """拒绝非法 Unicode、非有限浮点与超出 ±(2^53−1) 的整数。"""

    v_stack: List[object] = [js_value]
    while v_stack:
        js_item = v_stack.pop()
        if isinstance(js_item, dict):
            for str_key, js_child in js_item.items():
                if not isinstance(str_key, str):
                    raise _Problem(str_code, f"{str_what} 含非字符串对象键")
                try:
                    str_key.encode("utf-8")
                except UnicodeEncodeError as exc:
                    raise _Problem(str_code, f"{str_what} 含非法 Unicode 键") from exc
                v_stack.append(js_child)
        elif isinstance(js_item, list):
            v_stack.extend(js_item)
        elif isinstance(js_item, str):
            try:
                js_item.encode("utf-8")
            except UnicodeEncodeError as exc:
                raise _Problem(str_code, f"{str_what} 含非法 Unicode 字符串") from exc
        elif isinstance(js_item, float):
            if js_item != js_item or js_item in (float("inf"), float("-inf")):
                raise _Problem(str_code, f"{str_what} 含非有限数值")
        elif isinstance(js_item, int) and not isinstance(js_item, bool):
            if abs(js_item) > k_max_json_int:
                raise _Problem(str_code, f"{str_what} 含超出 ±(2^53−1) 的整数")


def _parse_json_bytes(by_data: bytes, str_what: str, str_code: str):
    try:
        str_text = by_data.decode("utf-8")
    except UnicodeDecodeError as exc:
        raise _Problem(str_code, f"{str_what} 不是合法 UTF-8: {exc}") from exc
    try:
        js_value = json.loads(str_text, object_pairs_hook=_reject_duplicate_keys,
                              parse_constant=_reject_constant)
    except (ValueError, RecursionError) as exc:
        raise _Problem(str_code, f"{str_what} 不是合法 JSON: {exc}") from exc
    _check_json_values(js_value, str_what, str_code)
    return js_value


def canonical_json_text(js_value) -> str:
    """与服务端 ``canonicalJson`` 同形：对象键升序、紧凑、UTF-8、无多余空白。

    证据摘要只认这个规范化结果；CSV 行序、``evidence.json`` 的缩进和空白都不参与
    摘要，因此不能通过改 CSV 或重排展示影响服务端摘录的核对。
    """

    return json.dumps(js_value, sort_keys=True, separators=(",", ":"),
                      ensure_ascii=False)


def canonical_json_sha256(js_value) -> str:
    """规范 JSON 的 SHA-256（小写十六进制）。"""

    return _sha256_bytes(canonical_json_text(js_value).encode("utf-8"))


def _pretty_bytes(js_value) -> bytes:
    """键升序、两空格缩进、UTF-8、末尾换行的确定性 JSON 字节。"""

    return (json.dumps(js_value, indent=2, sort_keys=True, ensure_ascii=False)
            + "\n").encode("utf-8")


def _sha256_bytes(by_data: bytes) -> str:
    return hashlib.sha256(by_data).hexdigest()


def _sha256_file(path_file: Path) -> str:
    h_hash = hashlib.sha256()
    with path_file.open("rb") as h_in:
        for by_chunk in iter(lambda: h_in.read(1 << 20), b""):
            h_hash.update(by_chunk)
    return h_hash.hexdigest()


def _read_bounded(path_file: Path, n_max_bytes: int, str_what: str) -> bytes:
    try:
        with path_file.open("rb") as h_in:
            by_data = h_in.read(n_max_bytes + 1)
    except OSError as exc:
        raise _Problem(k_code_file_unreadable, f"无法读取{str_what}: {exc}",
                       str(path_file)) from exc
    if len(by_data) > n_max_bytes:
        raise _Problem(k_code_file_too_large,
                       f"{str_what} 超过 {n_max_bytes} 字节上限", str(path_file))
    return by_data


def _require_business_id(opt_value, str_what: str,
                         str_code: str = k_code_invalid_reference,
                         n_max_bytes: int = k_max_business_id_bytes) -> str:
    if (not isinstance(opt_value, str) or opt_value == "" or
            len(opt_value.encode("utf-8", errors="replace")) > n_max_bytes or
            _re_control_char.search(opt_value) is not None):
        raise _Problem(
            str_code,
            f"{str_what} 必须是 1..{n_max_bytes} 字节、无控制字符的字符串")
    return opt_value


def _require_text(opt_value, str_what: str, n_max_bytes: int = k_max_path_bytes) -> str:
    if (not isinstance(opt_value, str) or opt_value == "" or
            len(opt_value.encode("utf-8", errors="replace")) > n_max_bytes or
            _re_control_char.search(opt_value) is not None):
        raise _Problem(k_code_invalid_reference,
                       f"{str_what} 必须是 1..{n_max_bytes} 字节、无控制字符的字符串")
    return opt_value


def _require_sha(opt_value, str_what: str) -> str:
    if not isinstance(opt_value, str) or _re_sha256.fullmatch(opt_value) is None:
        raise _Problem(k_code_invalid_reference,
                       f"{str_what} 必须是 64 位小写十六进制 SHA-256")
    return opt_value


def _require_ref(opt_value, str_id_key: str, str_what: str) -> dict:
    """规范固定引用：恰好 {id, revision, sha256}，revision 为正整数。"""

    if not isinstance(opt_value, dict) or set(opt_value) != {str_id_key, "revision", "sha256"}:
        raise _Problem(k_code_invalid_reference,
                       f"{str_what} 必须恰好包含 {str_id_key}/revision/sha256")
    str_id = _require_business_id(opt_value[str_id_key], f"{str_what}.{str_id_key}")
    n_revision = opt_value["revision"]
    if isinstance(n_revision, bool) or not isinstance(n_revision, int) or n_revision < 1:
        raise _Problem(k_code_invalid_reference, f"{str_what}.revision 必须是正整数")
    str_sha = _require_sha(opt_value["sha256"], f"{str_what}.sha256")
    return {str_id_key: str_id, "revision": n_revision, "sha256": str_sha}


def _require_uint(js_obj: dict, str_key: str, str_what: str,
                  b_positive: bool = False) -> int:
    n_value = js_obj.get(str_key)
    if isinstance(n_value, bool) or not isinstance(n_value, int):
        raise _Problem(k_code_invalid_counts, f"{str_what} 必须是整数")
    if n_value < (1 if b_positive else 0):
        raise _Problem(k_code_invalid_counts,
                       f"{str_what} 必须是{'正' if b_positive else '非负'}整数")
    return n_value


def _is_timestamp(opt_value) -> bool:
    if not isinstance(opt_value, str) or _re_time_rfc3339.fullmatch(opt_value) is None:
        return False
    str_parse = opt_value[:-1] + "+00:00" if opt_value.endswith("Z") else opt_value
    try:
        datetime.fromisoformat(str_parse)
    except ValueError:
        return False
    return True


def _require_timestamp(opt_value, str_what: str) -> str:
    if not _is_timestamp(opt_value):
        raise _Problem(k_code_invalid_evidence,
                       f"{str_what} 不是 RFC 3339 带时区时间戳: {opt_value!r}")
    return opt_value


# ---------------------------------------------------------------------------
# 证据响应校验
# ---------------------------------------------------------------------------

def _validate_artifact(js_artifact, str_episode: str, b_required: bool) -> None:
    if js_artifact is None:
        if b_required:
            raise _Problem(k_code_invalid_evidence,
                           f"Episode {str_episode} 已交付但缺少 artifact 固定引用")
        return
    if not isinstance(js_artifact, dict):
        raise _Problem(k_code_invalid_evidence,
                       f"Episode {str_episode} 的 artifact 必须是对象或 null")
    if not b_required:
        return
    _require_business_id(js_artifact.get("package_id"),
                         f"Episode {str_episode}.artifact.package_id",
                         k_code_invalid_evidence)
    _require_uint(js_artifact, "version",
                  f"Episode {str_episode}.artifact.version", b_positive=True)
    _require_sha(js_artifact.get("manifest_digest"),
                 f"Episode {str_episode}.artifact.manifest_digest")
    _require_text(js_artifact.get("path"),
                  f"Episode {str_episode}.artifact.path")
    _require_sha(js_artifact.get("sha256"),
                 f"Episode {str_episode}.artifact.sha256")


def _validate_episode(js_episode, js_task_ref: dict, set_ids: set) -> dict:
    if not isinstance(js_episode, dict):
        raise _Problem(k_code_invalid_evidence, "episodes 条目必须是 JSON 对象")
    str_id = _require_business_id(js_episode.get("episode_id"),
                                  "episode.episode_id", k_code_invalid_evidence,
                                  k_max_episode_id_bytes)
    str_order = _require_business_id(js_episode.get("execution_order_id"),
                                     f"Episode {str_id}.execution_order_id",
                                     k_code_invalid_evidence)
    if str_id in set_ids:
        raise _Problem(k_code_invalid_evidence, f"episode_id 重复: {str_id}")
    set_ids.add(str_id)

    str_recording = js_episode.get("recording_status")
    if str_recording not in k_recording_statuses:
        raise _Problem(k_code_invalid_evidence,
                       f"Episode {str_id}.recording_status 必须是 saved/not_saved")
    b_delivered = js_episode.get("delivered")
    if not isinstance(b_delivered, bool):
        raise _Problem(k_code_invalid_evidence,
                       f"Episode {str_id}.delivered 必须是布尔值")
    if str_recording == "not_saved" and b_delivered:
        raise _Problem(k_code_invalid_evidence,
                       f"Episode {str_id} 未保存却声称已交付")
    str_qualification = js_episode.get("qualification")
    if str_qualification not in k_qualifications:
        raise _Problem(k_code_invalid_evidence,
                       f"Episode {str_id}.qualification 取值无效")
    if not b_delivered and str_qualification == "qualified":
        raise _Problem(k_code_invalid_evidence,
                       f"Episode {str_id} 未交付却声称合格（不能由客户端造合格）")
    v_reasons = js_episode.get("reason_codes")
    if not isinstance(v_reasons, list):
        raise _Problem(k_code_invalid_evidence,
                       f"Episode {str_id}.reason_codes 必须是数组")
    if len(v_reasons) > k_max_reason_codes:
        raise _Problem(k_code_invalid_evidence,
                       f"Episode {str_id}.reason_codes 超过 {k_max_reason_codes} 条上限")
    for js_code in v_reasons:
        _require_business_id(js_code, f"Episode {str_id}.reason_codes[]",
                             k_code_invalid_evidence)
    _validate_artifact(js_episode.get("artifact"), str_id, b_delivered)

    if "collection_task_ref" in js_episode:
        js_declared = _require_ref(js_episode["collection_task_ref"], "collection_task_id",
                                   f"Episode {str_id}.collection_task_ref")
        if js_declared != js_task_ref:
            raise _Problem(k_code_invalid_reference,
                           f"Episode {str_id}.collection_task_ref 与根任务引用不一致")
    if "execution_order_ref" in js_episode:
        js_order_ref = _require_ref(js_episode["execution_order_ref"], "execution_order_id",
                                    f"Episode {str_id}.execution_order_ref")
        if js_order_ref["execution_order_id"] != str_order:
            raise _Problem(k_code_invalid_reference,
                           f"Episode {str_id}.execution_order_ref 与 execution_order_id 不一致")
    if "observation_status" in js_episode:
        if not isinstance(js_episode["observation_status"], str):
            raise _Problem(k_code_invalid_evidence,
                           f"Episode {str_id}.observation_status 必须是字符串")

    js_out = dict(js_episode)
    js_out["episode_id"] = str_id
    js_out["execution_order_id"] = str_order
    js_out["recording_status"] = str_recording
    js_out["delivered"] = b_delivered
    js_out["qualification"] = str_qualification
    js_out["reason_codes"] = list(v_reasons)
    return js_out


def _validate_counts(js_counts, v_episodes: List[dict]) -> dict:
    if not isinstance(js_counts, dict):
        raise _Problem(k_code_invalid_counts, "counts 必须是 JSON 对象")
    for str_key in k_required_counts:
        if str_key not in js_counts:
            raise _Problem(k_code_incomplete_input, f"counts 缺少字段 {str_key}")
    for str_key in k_required_counts:
        _require_uint(js_counts, str_key, f"counts.{str_key}")
    _require_uint(js_counts, "target_count", "counts.target_count", b_positive=True)
    if "reported_attempt_count" in js_counts and js_counts["reported_attempt_count"] is not None:
        _require_uint(js_counts, "reported_attempt_count", "counts.reported_attempt_count")

    n_saved = 0
    n_not_saved = 0
    n_delivered = 0
    n_delivery_pending = 0
    n_qualified = 0
    n_pending = 0
    n_rejected = 0
    n_excluded = 0
    for js_episode in v_episodes:
        str_recording = js_episode["recording_status"]
        b_delivered = js_episode["delivered"]
        if str_recording == "saved":
            n_saved += 1
            if not b_delivered:
                n_delivery_pending += 1
        else:
            n_not_saved += 1
        if not b_delivered:
            continue
        n_delivered += 1
        # 与服务端 ctComputeCounts 相同：当前无法复核的历史行降为待处理。
        if js_episode.get("observation_status") == "unavailable":
            n_pending += 1
            continue
        str_qualification = js_episode["qualification"]
        if str_qualification == "qualified":
            n_qualified += 1
        elif str_qualification == "rejected":
            n_rejected += 1
        elif str_qualification == "excluded":
            n_excluded += 1
        else:
            n_pending += 1

    n_target = js_counts["target_count"]
    map_expect = {
        "registered_attempt_count": len(v_episodes),
        "saved_count": n_saved,
        "not_saved_count": n_not_saved,
        "delivered_count": n_delivered,
        "delivery_pending_count": n_delivery_pending,
        "qualified_count": n_qualified,
        "pending_count": n_pending,
        "rejected_count": n_rejected,
        "excluded_count": n_excluded,
        "shortfall": max(n_target - n_qualified, 0),
        "surplus": max(n_qualified - n_target, 0),
    }
    for str_key, n_expected in map_expect.items():
        if js_counts[str_key] != n_expected:
            raise _Problem(k_code_invalid_counts,
                           f"counts.{str_key}={js_counts[str_key]} 与 episodes 实际 {n_expected} 不一致")
    return js_counts


def validate_export_response(js_root) -> dict:
    """校验证据导出根对象并返回只读投影；不修改输入，不生成输出。

    Returns:
        含 ``kind``、``collection_task_ref``、``observed_at``、``state_version``、
        ``closure_id``、``episode_evidence_sha256``、``counts`` 与 ``episodes`` 的字典。

    Raises:
        _Problem: 任一固定字段、计数、摘要、截断标志或 episode 不满足契约。
    """

    if not isinstance(js_root, dict):
        raise _Problem(k_code_invalid_evidence, "证据导出响应必须是 JSON 对象")
    if isinstance(js_root.get("schema_version"), bool) or \
            js_root.get("schema_version") != k_schema_version:
        raise _Problem(k_code_invalid_evidence, "schema_version 必须为 1")

    js_task_ref = _require_ref(js_root.get("collection_task_ref"),
                               "collection_task_id", "collection_task_ref")
    str_observed_at = _require_timestamp(js_root.get("observed_at"), "observed_at")
    n_state_version = js_root.get("state_version")
    if isinstance(n_state_version, bool) or not isinstance(n_state_version, int) or \
            n_state_version < 1:
        raise _Problem(k_code_incomplete_input, "state_version 必须是正整数（固定观察水位）")

    str_kind = js_root.get("kind")
    if str_kind not in (k_kind_closure, k_kind_observation):
        raise _Problem(k_code_invalid_evidence, "kind 必须是 closure 或 observation")
    str_closure_id = js_root.get("closure_id")
    if str_kind == k_kind_closure:
        str_closure_id = _require_business_id(str_closure_id, "closure_id",
                                              k_code_incomplete_input)
    else:
        if str_closure_id not in (None, ""):
            raise _Problem(k_code_invalid_evidence,
                           "observation 不得携带 closure_id")
        str_closure_id = None
        # observation 允许服务端带完整标志；任一表明截断/未知覆盖的字段都必须为完整态。
        if js_root.get("truncated") not in (None, False):
            raise _Problem(k_code_incomplete_input,
                           "observation 被截断（truncated=true），拒绝导出伪完整名单")
        if js_root.get("next_cursor") not in (None, ""):
            raise _Problem(k_code_incomplete_input,
                           "observation 还有下一页（next_cursor 非空），拒绝导出")
        if js_root.get("has_more") not in (None, False):
            raise _Problem(k_code_incomplete_input,
                           "observation 仍有未返回条目（has_more=true），拒绝导出")
        if js_root.get("observation_complete") not in (None, True):
            raise _Problem(k_code_incomplete_input,
                           "observation_complete 不为 true，拒绝导出")

    v_episodes_in = js_root.get("episodes")
    if not isinstance(v_episodes_in, list):
        raise _Problem(k_code_invalid_evidence, "episodes 必须是数组")
    if len(v_episodes_in) > k_max_episodes:
        raise _Problem(k_code_episode_limit,
                       f"episodes 超过 {k_max_episodes} 条上限，拒绝截断导出")
    if "episode_evidence_count" in js_root:
        n_declared = js_root["episode_evidence_count"]
        if isinstance(n_declared, bool) or not isinstance(n_declared, int) or \
                n_declared != len(v_episodes_in):
            raise _Problem(k_code_incomplete_input,
                           "episode_evidence_count 与实际 episodes 数量不一致")

    set_ids: set = set()
    v_episodes = [_validate_episode(js_episode, js_task_ref, set_ids)
                  for js_episode in v_episodes_in]
    js_counts = _validate_counts(js_root.get("counts"), v_episodes)

    str_digest = _require_sha(js_root.get("episode_evidence_sha256"),
                              "episode_evidence_sha256")
    str_actual = canonical_json_sha256(v_episodes_in)
    if str_digest != str_actual:
        raise _Problem(k_code_digest_mismatch,
                       "episode_evidence_sha256 与 episodes 的 canonical JSON 摘要不一致")

    return {
        "kind": str_kind,
        "collection_task_ref": js_task_ref,
        "observed_at": str_observed_at,
        "state_version": n_state_version,
        "closure_id": str_closure_id,
        "episode_evidence_sha256": str_digest,
        "counts": js_counts,
        "episodes": v_episodes,
    }


# ---------------------------------------------------------------------------
# 渲染：安全 CSV 与确定性 manifest
# ---------------------------------------------------------------------------

def _csv_safe(opt_value) -> str:
    """把值渲染为单元格文本，并中和公式注入前缀。

    以 ``= + - @``（以及制表/换行）开头的电子表格单元格可能被解释为公式或外部命令；
    在真实文本前加一个单引号，保留人读内容又不触发执行。
    """

    if opt_value is None:
        return ""
    if isinstance(opt_value, bool):
        return "true" if opt_value else "false"
    if isinstance(opt_value, int):
        return str(opt_value)
    str_text = str(opt_value)
    if str_text and str_text.lstrip()[:1] in k_csv_formula_prefixes:
        return "'" + str_text
    return str_text


def build_worklist_csv(js_evidence: dict) -> bytes:
    """由已校验证据生成确定性人读工作清单（UTF-8、LF、RFC 4180 转义）。

    先按执行单与 episode_id 的 UTF-8 顺序稳定排序；``qualification`` 等结论原样来自
    证据，本函数只做展示，不重新判定合格。
    """

    v_episodes = sorted(
        js_evidence["episodes"],
        key=lambda js_item: (js_item["execution_order_id"].encode("utf-8"),
                             js_item["episode_id"].encode("utf-8")))
    h_out = io.StringIO(newline="")
    writer = csv.writer(h_out, lineterminator="\n", quoting=csv.QUOTE_MINIMAL)
    writer.writerow(k_worklist_columns)
    for js_episode in v_episodes:
        js_artifact = js_episode.get("artifact")
        if not isinstance(js_artifact, dict):
            js_artifact = {}
        writer.writerow([
            _csv_safe(js_episode["episode_id"]),
            _csv_safe(js_episode["execution_order_id"]),
            _csv_safe(js_episode["recording_status"]),
            _csv_safe(js_episode["delivered"]),
            _csv_safe(js_episode["qualification"]),
            _csv_safe(";".join(js_episode["reason_codes"])),
            _csv_safe(js_artifact.get("package_id")),
            _csv_safe(js_artifact.get("version")),
            _csv_safe(js_artifact.get("manifest_digest")),
            _csv_safe(js_artifact.get("path")),
            _csv_safe(js_artifact.get("sha256")),
            _csv_safe(js_episode.get("collection_batch_id")),
            _csv_safe(js_episode.get("task_id")),
            _csv_safe(js_episode.get("scene_id")),
            _csv_safe(js_episode.get("instruction")),
            _csv_safe(js_episode.get("operator_id")),
            _csv_safe(js_episode.get("robot_id")),
            _csv_safe(js_episode.get("started_at")),
            _csv_safe(js_episode.get("source_group_id")),
            _csv_safe(js_episode.get("observed_at")),
            _csv_safe(js_episode.get("observation_status")),
        ])
    return h_out.getvalue().encode("utf-8")


def _file_entries(map_files: Dict[str, bytes]) -> List[dict]:
    return [{"path": str_name, "size_bytes": len(by_data),
             "sha256": _sha256_bytes(by_data)}
            for str_name, by_data in sorted(map_files.items(),
                                            key=lambda pair: pair[0].encode("utf-8"))]


def build_manifest(js_evidence: dict, map_files: Dict[str, bytes]) -> bytes:
    """生成确定性 manifest：固定引用、观察水位、counts 与业务文件摘要。

    ``manifest.files`` 不包含自身和 ``checksums.sha256``，避免摘要循环；不写入当前
    时钟，``observed_at`` 是唯一的观察时间来源。
    """

    js_manifest = {
        "schema_version": k_schema_version,
        "kind": js_evidence["kind"],
        "collection_task_ref": js_evidence["collection_task_ref"],
        "observed_at": js_evidence["observed_at"],
        "state_version": js_evidence["state_version"],
        "episode_evidence_sha256": js_evidence["episode_evidence_sha256"],
        "episode_count": len(js_evidence["episodes"]),
        "truncated": False,
        "counts": js_evidence["counts"],
        "files": _file_entries(map_files),
    }
    if js_evidence["closure_id"] is not None:
        js_manifest["closure_id"] = js_evidence["closure_id"]
    return _pretty_bytes(js_manifest)


def build_checksums(map_files: Dict[str, bytes]) -> bytes:
    """生成 checksums.sha256；遵循 ``<sha><两个空格><相对路径>``，不含自身。"""

    v_lines = [f"{_sha256_bytes(by_data)}  {str_name}"
               for str_name, by_data in sorted(map_files.items(),
                                               key=lambda pair: pair[0].encode("utf-8"))]
    return ("\n".join(v_lines) + "\n").encode("utf-8")


# ---------------------------------------------------------------------------
# 输出与 CLI
# ---------------------------------------------------------------------------

def _new_report() -> dict:
    return {
        "valid": False,
        "kind": None,
        "collection_task_ref": None,
        "observed_at": None,
        "state_version": None,
        "closure_id": None,
        "episode_count": 0,
        "output": None,
        "files": [],
        "issues": [],
    }


def _add_issue(js_report: dict, str_code: str, str_message: str,
               opt_path: Optional[str] = None) -> None:
    js_report["issues"].append({"code": str_code, "path": opt_path,
                                "message": str_message})


def _require_input_file(opt_value, str_what: str) -> Path:
    if not isinstance(opt_value, (str, os.PathLike)) or str(opt_value) == "":
        raise CollectionExportError(f"需要 {str_what} <文件>", k_exit_cli)
    path_file = Path(opt_value).expanduser()
    try:
        st_info = os.stat(path_file, follow_symlinks=False)
    except OSError as exc:
        raise CollectionExportError(f"{str_what} 不可读: {path_file}: {exc}",
                                    k_exit_cli) from exc
    if stat.S_ISLNK(st_info.st_mode) or not stat.S_ISREG(st_info.st_mode):
        raise CollectionExportError(f"{str_what} 必须是常规文件: {path_file}", k_exit_cli)
    return path_file.resolve()


def _require_output_dir(opt_value, str_what: str = "--output") -> Path:
    if not isinstance(opt_value, (str, os.PathLike)) or str(opt_value) in ("", "."):
        raise CollectionExportError(f"需要 {str_what} <新目录>", k_exit_cli)
    # 不解析最终路径的符号链接：已存在的链接（含悬空链接）必须保持可见，由
    # lexists 拒绝覆盖，而不是把写入落到链接目标上。
    path_out = Path(os.path.abspath(os.path.expanduser(str(opt_value))))
    if path_out == path_out.parent:
        raise CollectionExportError(f"{str_what} 不能是文件系统根目录: {path_out}",
                                    k_exit_cli)
    if not path_out.parent.is_dir():
        raise CollectionExportError(
            f"{str_what} 的父目录不存在，无法创建兄弟临时目录: {path_out.parent}",
            k_exit_cli)
    return path_out


def _verify_written(path_dir: Path, map_files: Dict[str, bytes]) -> None:
    for str_name, by_data in map_files.items():
        path_file = path_dir / str_name
        st_info = os.stat(path_file, follow_symlinks=False)
        if stat.S_ISLNK(st_info.st_mode) or not stat.S_ISREG(st_info.st_mode):
            raise _Problem(k_code_write_failed, f"输出条目不是常规文件: {str_name}")
        if st_info.st_size != len(by_data):
            raise _Problem(k_code_write_failed, f"输出大小与待写内容不一致: {str_name}")
        if _sha256_file(path_file) != _sha256_bytes(by_data):
            raise _Problem(k_code_write_failed, f"输出摘要与待写内容不一致: {str_name}")


def export_evidence(path_input, path_output, b_manifest: bool = False) -> dict:
    """校验证据响应并原子创建输出目录。

    Args:
        path_input: 后端证据导出响应 JSON 文件（常规文件，不跟随符号链接）。
        path_output: 新的输出目录；已存在（含符号链接）则拒绝覆盖。
        b_manifest: 是否另写 ``manifest.json``。

    Returns:
        报告字典；``valid=True`` 时 ``output`` 为最终目录。任何证据问题都不创建输出。
    """

    js_report = _new_report()
    try:
        path_input = _require_input_file(path_input, "--input")
        path_output = _require_output_dir(path_output)
        by_input = _read_bounded(path_input, k_max_input_bytes, "证据导出响应")
        js_root = _parse_json_bytes(by_input, "证据导出响应", k_code_invalid_evidence)
        js_evidence = validate_export_response(js_root)
    except CollectionExportError:
        raise
    except _Problem as exc:
        _add_issue(js_report, exc.code, exc.message, exc.path)
        return js_report
    except OSError as exc:
        _add_issue(js_report, k_code_file_unreadable, f"读取输入失败: {exc}")
        return js_report

    js_report["kind"] = js_evidence["kind"]
    js_report["collection_task_ref"] = js_evidence["collection_task_ref"]
    js_report["observed_at"] = js_evidence["observed_at"]
    js_report["state_version"] = js_evidence["state_version"]
    js_report["closure_id"] = js_evidence["closure_id"]
    js_report["episode_count"] = len(js_evidence["episodes"])

    if os.path.lexists(path_output):
        _add_issue(js_report, k_code_output_exists,
                   f"输出目录已存在，拒绝覆盖: {path_output}")
        return js_report

    by_worklist = build_worklist_csv(js_evidence)
    map_files: Dict[str, bytes] = {
        k_evidence_name: by_input,
        k_worklist_name: by_worklist,
    }
    if b_manifest:
        map_files[k_manifest_name] = build_manifest(js_evidence, map_files)
    map_checksums = dict(map_files)
    map_checksums[k_checksums_name] = build_checksums(map_files)

    path_tmp: Optional[Path] = None
    b_moved = False
    try:
        path_tmp = Path(tempfile.mkdtemp(prefix="." + path_output.name + ".tmp.",
                                         dir=str(path_output.parent)))
        for str_name, by_data in map_checksums.items():
            path_dst = path_tmp / str_name
            path_dst.write_bytes(by_data)
        _verify_written(path_tmp, map_checksums)
        if os.path.lexists(path_output):
            raise _Problem(k_code_output_exists,
                           f"输出目录在导出期间被创建，拒绝覆盖: {path_output}")
        os.rename(str(path_tmp), str(path_output))
        b_moved = True
    except _Problem as exc:
        _add_issue(js_report, exc.code, exc.message)
        return js_report
    except OSError as exc:
        _add_issue(js_report, k_code_write_failed, f"写输出目录失败: {exc}")
        return js_report
    finally:
        if path_tmp is not None and not b_moved:
            shutil.rmtree(path_tmp, ignore_errors=True)

    js_report["valid"] = True
    js_report["output"] = str(path_output)
    js_report["files"] = sorted(map_checksums, key=lambda name: name.encode("utf-8"))
    return js_report


def _print_report(js_report: dict, b_json: bool) -> None:
    if b_json:
        print(json.dumps(js_report, ensure_ascii=False, sort_keys=True))
        return
    str_state = "通过" if js_report["valid"] else "未通过"
    print(f"采集任务证据导出：{str_state}")
    print(f"kind: {js_report['kind'] or '（未知）'}；"
          f"task: {(js_report['collection_task_ref'] or {}).get('collection_task_id', '（未知）')}；"
          f"observed_at: {js_report['observed_at'] or '（未知）'}；"
          f"state_version: {js_report['state_version'] if js_report['state_version'] is not None else '（未知）'}")
    print(f"episodes: {js_report['episode_count']}；输出: {js_report['output'] or '（未创建）'}")
    v_issues = js_report["issues"]
    print(f"问题 issues（{len(v_issues)}）:")
    for js_item in v_issues:
        print(f"  - [{js_item['code']}] {js_item['path'] or '-'}: {js_item['message']}")
    if js_report["valid"]:
        print("说明：qualification 等验收结论逐字来自后端证据；本工具不生成或修改合格判定。")


def cmd_collection_export(args) -> int:
    """CLI 处理函数：``sp-admin collection export --input ... --output ...``。

    参数绑定待 cli.py 注册；在此之前可直接用 argparse 解析结果或测试传入等价命名空间。
    """

    path_input = _require_input_file(getattr(args, "input", None), "--input")
    path_output = _require_output_dir(getattr(args, "output", None))
    js_report = export_evidence(path_input, path_output,
                                bool(getattr(args, "manifest", False)))
    _print_report(js_report, bool(getattr(args, "json", False)))
    return k_exit_ok if js_report["valid"] else k_exit_invalid


__all__ = ["CollectionExportError", "build_checksums", "build_manifest",
           "build_worklist_csv", "canonical_json_sha256", "canonical_json_text",
           "cmd_collection_export", "export_evidence", "validate_export_response"]
