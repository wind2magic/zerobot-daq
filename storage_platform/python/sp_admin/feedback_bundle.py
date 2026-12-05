"""线上反馈摆渡批次的只读校验（人工接收登记前的事实核对）。

见 docs/online-episode-feedback-design.md §3–§5。接收人拿到
``online_feedback_<transfer_id>/`` 后，先按本工具核对清单、校验和、摘要、配套元数据
与原始 HDF5 的对应关系，再把逐项结论登记到交接表；本工具**不联网、不上传、不发布、
不写回**批次目录，只返回一份可直接用于人工登记的核对回执。

批次根目录的信任边界：以下任一情况说明“这一包不能作为可信交付物”，抛
``FeedbackBundleError``（``ValueError`` 子类），不返回部分结论：

- 缺少/无法解析 ``manifest.json`` 或 ``checksums.sha256``；
- 清单根字段、文件条目或 episode 条目不是 §4 字面格式（重复
  ``episode_id``/路径、非法交付方式/优先级、绝对路径、``..``、符号链接等）；
- ``checksums.sha256`` 未逐字覆盖 ``manifest.json`` 与清单全部文件，或同路径摘要
  与清单不一致；
- 批次目录任意位置存在清单未声明的原始 HDF5/raw 产物或符号链接（多机器人
  ``*/raw/`` 嵌套目录同样适用）。

单个已声明文件缺失/摘要不符、摘要或元数据内容问题、episode 身份冲突等属于**逐项
结论**，不使整包不可信：健康条目照常给出 ``ready``，问题记在对应条目的 ``issues``
里；只有共享的摘要/日志问题会连带影响依赖它的条目。原始 HDF5 按不透明普通文件处理
（只核对扩展名 ``.h5``/``.hdf5``、字节数与 SHA-256），不依赖 HDF5 库、不解析内容；
扩展名或 ``raw`` 目录段会统一归为原始产物，不能当作日志或配套元数据附件。
日志目录同时支持 ``logs/`` 与多机器人 ``*/logs/``。

返回结构（约定）：

    {
      "transfer_id": str, "manifest_sha256": str, "created_at": str,
      "files": {rel: {"path_file": Path, "sha256": str|None,
                      "size_bytes": int|None, "status": str,
                      "declared_sha256": str|None, "declared_size_bytes": int|None}},
      "episodes": [{"episode_id": str, "delivery_mode": str, "status": str,
                    "issues": [{"status": str, "path": str, "reason": str}],
                    "summary": dict|None, "summary_fields": dict|None,
                    "summary_line": int|None,
                    "metadata": dict|None, "metadata_fields": dict|None,
                    "raw_path": str|None, "metadata_path": str|None,
                    "log_paths": [str], "deployment_identity": dict|None, ...}],
      "batch_issues": [{"status": str, "path": str, "reason": str}]
    }

逐项 ``status`` 取值：``ready / pending_full / missing / checksum_failed /
conflict``。``summary``/``metadata`` 保留解析出的原对象，不做改写；``*_fields`` 是
本工具归一化后的只读视图。部署身份缺失是合法事实（历史记录、纯遥操作），在
``deployment_identity`` 里显式给出原因；声称 ``verified`` 却不满足 §3.2 完整实际
绑定时记 ``conflict``，不静默降级为 missing。
"""

from __future__ import annotations

import hashlib
import json
import os
import re
from datetime import datetime
from pathlib import Path
from typing import Dict, List, Optional, Set, Tuple

k_manifest_name = "manifest.json"
k_checksums_name = "checksums.sha256"
k_summaries_name = "episode_summaries.jsonl"

k_schema_version = 1

# 单条目状态；issue.status 复用同一词汇。
k_status_ready = "ready"
k_status_pending_full = "pending_full"
k_status_missing = "missing"
k_status_checksum_failed = "checksum_failed"
k_status_conflict = "conflict"

k_file_verified = "verified"
k_file_missing = "missing"
k_file_checksum_failed = "checksum_failed"
k_file_unreadable = "unreadable"

k_delivery_modes = ("full", "summary_only", "logs_only", "pending_full")
k_recording_statuses = ("saved", "not_saved")
k_outcomes = ("success", "partial_success", "failure", "ambiguous")
k_priorities = ("urgent", "normal")
k_identity_statuses = ("verified", "missing", "not_applicable")

k_max_manifest_bytes = 4 * 1024 * 1024
k_max_checksums_bytes = 4 * 1024 * 1024
k_max_record_bytes = 16 * 1024 * 1024
k_max_path_bytes = 1024
k_max_business_id_bytes = 256
k_max_episode_id_bytes = 256
k_max_episodes = 4096
k_max_json_int = 2 ** 53 - 1

k_reason_deployment_ref_absent = "deployment_ref_absent"

_re_sha256 = re.compile(r"[0-9a-f]{64}")
_re_checksum_line = re.compile(r"([0-9a-f]{64}) (?: |\*)(.+)")
_re_timestamp = re.compile(
    r"^\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}(?:\.\d{1,9})?(?:Z|[+-]\d{2}:\d{2})$")
_re_control_char = re.compile(r"[\x00-\x1f\x7f]")
_re_drive_prefix = re.compile(r"^[A-Za-z]:")
_module_path_rules = None
# §3.2：episode_id = robot_id/collection_batch_id/attempt-<本批次内不复用编号>。
_re_episode_id = re.compile(r"^([^/]+)/([^/]+)/attempt-(\d+)$")
# 部署实际身份字段；比较摘要与配套元数据时逐个核对已出现的值。
k_binding_fields = (
    "release_id",
    "release_sha256",
    "deployment_id",
    "service_run_id",
    "runtime_id",
    "runtime_manifest_sha256",
    "bound_at",
    "identity_source",
)
# 稳定身份与模型实际身份；摘要/元数据都出现时不得互相矛盾。
k_identity_fields = ("episode_id", "robot_id", "collection_batch_id", "attempt_index")
k_model_fields = ("model_version", "model_sha256", "model_digest_scope")
k_summary_required_fields = (
    "episode_id", "robot_id", "collection_batch_id", "attempt_index",
    "started_at", "ended_at", "recording_status", "task", "scene",
    "model_version", "outcome", "outcome_source", "marked_by", "marked_at",
    "events", "priority", "retention_expires_at",
)


class FeedbackBundleError(ValueError):
    """批次根不可信（缺清单/校验和、格式或路径不安全）；调用方不得据此登记入库。"""


# ---------------------------------------------------------------------------
# 通用：严格 JSON、摘要、时间与字段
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


def _parse_json_bytes(by_data: bytes, str_what: str):
    """严格解析 UTF-8 JSON：拒绝重复键、非有限数值与非法 Unicode。"""

    try:
        str_text = by_data.decode("utf-8")
    except UnicodeDecodeError as exc:
        raise FeedbackBundleError(f"{str_what} 不是合法 UTF-8: {exc}") from exc
    try:
        js_value = json.loads(str_text, object_pairs_hook=_reject_duplicate_keys,
                              parse_constant=_reject_constant)
    except (ValueError, RecursionError) as exc:
        raise FeedbackBundleError(f"{str_what} 不是合法 JSON: {exc}") from exc
    _check_json_values(js_value, str_what)
    return js_value


def _check_json_values(js_value, str_what: str) -> None:
    v_stack: List[object] = [js_value]
    while v_stack:
        js_item = v_stack.pop()
        if isinstance(js_item, dict):
            for str_key, js_child in js_item.items():
                if not isinstance(str_key, str):
                    raise FeedbackBundleError(f"{str_what} 含非字符串对象键")
                v_stack.append(js_child)
        elif isinstance(js_item, list):
            v_stack.extend(js_item)
        elif isinstance(js_item, str):
            try:
                js_item.encode("utf-8")
            except UnicodeEncodeError as exc:
                raise FeedbackBundleError(f"{str_what} 含非法 Unicode 字符串") from exc
        elif isinstance(js_item, float):
            if js_item != js_item or js_item in (float("inf"), float("-inf")):
                raise FeedbackBundleError(f"{str_what} 含非有限数值")
        elif isinstance(js_item, int) and not isinstance(js_item, bool):
            if abs(js_item) > k_max_json_int:
                raise FeedbackBundleError(f"{str_what} 含超出 ±(2^53−1) 的整数")


def _parse_jsonl_bytes(by_data: bytes,
                       str_what: str) -> Tuple[List[Tuple[int, object]], List[str]]:
    """逐行解析 JSONL；非法行作为批次级问题返回，不阻断其余合法行。"""

    try:
        str_text = by_data.decode("utf-8")
    except UnicodeDecodeError as exc:
        raise FeedbackBundleError(f"{str_what} 不是合法 UTF-8: {exc}") from exc
    lst_rows: List[Tuple[int, object]] = []
    lst_issues: List[str] = []
    for n_index, str_line in enumerate(str_text.split("\n"), 1):
        if str_line == "":
            continue
        if str_line.strip() == "":
            lst_issues.append(f"{str_what} 第 {n_index} 行为空白行")
            continue
        try:
            js_value = json.loads(str_line, object_pairs_hook=_reject_duplicate_keys,
                                  parse_constant=_reject_constant)
        except (ValueError, RecursionError) as exc:
            lst_issues.append(f"{str_what} 第 {n_index} 行不是合法 JSON: {exc}")
            continue
        try:
            _check_json_values(js_value, f"{str_what} 第 {n_index} 行")
        except FeedbackBundleError as exc:
            lst_issues.append(str(exc))
            continue
        lst_rows.append((n_index, js_value))
    return lst_rows, lst_issues


def _sha256_bytes(by_data: bytes) -> str:
    return hashlib.sha256(by_data).hexdigest()


def _sha256_file(path_file: Path) -> str:
    h_hash = hashlib.sha256()
    with path_file.open("rb") as h_in:
        for by_chunk in iter(lambda: h_in.read(1 << 20), b""):
            h_hash.update(by_chunk)
    return h_hash.hexdigest()


def _is_timestamp(opt_value) -> bool:
    if not isinstance(opt_value, str) or _re_timestamp.fullmatch(opt_value) is None:
        return False
    str_parse = opt_value[:-1] + "+00:00" if opt_value.endswith("Z") else opt_value
    try:
        datetime.fromisoformat(str_parse)
    except ValueError:
        return False
    return True


def _parse_timestamp(str_value: str) -> datetime:
    return datetime.fromisoformat(str_value[:-1] + "+00:00"
                                  if str_value.endswith("Z") else str_value)


def _is_sha256(opt_value) -> bool:
    return isinstance(opt_value, str) and _re_sha256.fullmatch(opt_value) is not None


def _is_text(opt_value, n_max_bytes: int) -> bool:
    return (isinstance(opt_value, str) and opt_value != "" and
            len(opt_value.encode("utf-8", errors="replace")) <= n_max_bytes and
            _re_control_char.search(opt_value) is None)


def _validate_business_id(opt_value, str_what: str,
                          n_max_bytes: int = k_max_business_id_bytes) -> str:
    if not _is_text(opt_value, n_max_bytes):
        raise FeedbackBundleError(
            f"{str_what} 必须是 1..{n_max_bytes} 字节、无控制字符的字符串")
    return opt_value


def _path_rules():
    """取平台 SDK 的清单路径规则（与上传/发布端同一口径）。"""

    global _module_path_rules
    if _module_path_rules is None:
        try:
            import sp_client.paths as module_paths
        except ImportError as exc:  # pragma: no cover - 发行包缺件时的可诊断出口
            raise FeedbackBundleError(
                f"缺少 sp_client 路径规则模块（安装不完整）: {exc}") from exc
        _module_path_rules = module_paths
    return _module_path_rules


def _validate_rel_path(opt_value, str_what: str) -> str:
    """接收端可读、且能通过平台发布路径规则（SDK 同口径）的相对路径。"""

    if not _is_text(opt_value, k_max_path_bytes):
        raise FeedbackBundleError(
            f"{str_what} 必须是 1..{k_max_path_bytes} 字节、无控制字符的字符串")
    module_paths = _path_rules()
    try:
        module_paths.validate_manifest_path(opt_value)
    except module_paths.SpLocalPathError as exc:
        raise FeedbackBundleError(f"{str_what}: {exc}") from exc
    str_path = opt_value
    for str_part in str_path.split("/"):
        if str_part != str_part.strip():
            raise FeedbackBundleError(f"{str_what} 段首尾不得有空白: {str_path!r}")
    return str_path


def _check_path_set(lst_paths: List[str], str_what: str) -> None:
    """整组声明文件路径：不重复、不占保留目录、无文件/目录前缀冲突。"""

    module_paths = _path_rules()
    try:
        module_paths.check_manifest_path_set(lst_paths)
    except module_paths.SpLocalPathError as exc:
        raise FeedbackBundleError(f"{str_what}: {exc}") from exc


def _is_raw_path(str_rel: str) -> bool:
    """原始产物按扩展名或 ``raw`` 目录段统一分类，不因所在位置不同而漂移。"""

    return (str_rel.lower().endswith((".h5", ".hdf5")) or
            "raw" in str_rel.split("/"))


def _is_log_path(str_rel: str) -> bool:
    """``logs/`` 与多机器人子目录下的 ``*/logs/`` 都是批次共享日志目录。"""

    return "logs" in str_rel.split("/")


def _join_bundle(root: Path, str_rel: str) -> Path:
    path_out = root
    for str_part in str_rel.split("/"):
        path_out = path_out / str_part
    return path_out


def _has_symlink_component(path_root: Path, str_rel: str) -> bool:
    path_cur = path_root
    for str_part in str_rel.split("/"):
        path_cur = path_cur / str_part
        if path_cur.is_symlink():
            return True
    return False


def _read_file_bytes(path_file: Path, str_what: str, n_max_bytes: int) -> bytes:
    if path_file.is_symlink():
        raise FeedbackBundleError(f"{str_what} 是符号链接，拒绝跟随")
    if not path_file.exists():
        raise FeedbackBundleError(f"{str_what} 不存在")
    if not path_file.is_file():
        raise FeedbackBundleError(f"{str_what} 不是普通文件")
    try:
        with path_file.open("rb") as h_in:
            by_data = h_in.read(n_max_bytes + 1)
    except OSError as exc:
        raise FeedbackBundleError(f"无法读取{str_what}: {exc}") from exc
    if len(by_data) > n_max_bytes:
        raise FeedbackBundleError(f"{str_what} 超过 {n_max_bytes} 字节上限")
    return by_data


# ---------------------------------------------------------------------------
# 清单与校验和
# ---------------------------------------------------------------------------

def _parse_manifest(by_manifest: bytes) -> dict:
    js_manifest = _parse_json_bytes(by_manifest, k_manifest_name)
    if not isinstance(js_manifest, dict):
        raise FeedbackBundleError("manifest.json 根必须是对象")
    n_schema_version = js_manifest.get("schema_version")
    if (isinstance(n_schema_version, bool) or not isinstance(n_schema_version, int) or
            n_schema_version != k_schema_version):
        raise FeedbackBundleError("manifest.json.schema_version 必须是整数 1")
    str_transfer_id = _validate_business_id(js_manifest.get("transfer_id"),
                                            "manifest.transfer_id")
    if not _is_timestamp(js_manifest.get("created_at")):
        raise FeedbackBundleError("manifest.created_at 必须是带时区 RFC3339 时间")

    lst_raw_files = js_manifest.get("files")
    if not isinstance(lst_raw_files, list):
        raise FeedbackBundleError("manifest.files 必须是数组")
    map_files: Dict[str, dict] = {}
    for n_index, js_entry in enumerate(lst_raw_files):
        str_what = f"manifest.files[{n_index}]"
        if not isinstance(js_entry, dict):
            raise FeedbackBundleError(f"{str_what} 必须是对象")
        str_path = _validate_rel_path(js_entry.get("path"), f"{str_what}.path")
        if str_path in (k_manifest_name, k_checksums_name):
            raise FeedbackBundleError(f"{str_what} 不得列出清单/校验和自身")
        if str_path in map_files:
            raise FeedbackBundleError(f"manifest.files 重复路径: {str_path}")
        n_size = js_entry.get("size_bytes")
        if isinstance(n_size, bool) or not isinstance(n_size, int) or n_size < 0:
            raise FeedbackBundleError(f"{str_what}.size_bytes 必须是非负整数")
        str_sha = js_entry.get("sha256")
        if not _is_sha256(str_sha):
            raise FeedbackBundleError(f"{str_what}.sha256 必须是 64 位小写十六进制")
        map_files[str_path] = {"size_bytes": n_size, "sha256": str_sha}
    _check_path_set(list(map_files), "manifest.files")

    lst_raw_episodes = js_manifest.get("episodes")
    if not isinstance(lst_raw_episodes, list):
        raise FeedbackBundleError("manifest.episodes 必须是数组")
    if len(lst_raw_episodes) > k_max_episodes:
        raise FeedbackBundleError(f"manifest.episodes 超过 {k_max_episodes} 条上限")
    lst_episodes: List[dict] = []
    set_episode_ids: Set[str] = set()
    for n_index, js_entry in enumerate(lst_raw_episodes):
        str_what = f"manifest.episodes[{n_index}]"
        if not isinstance(js_entry, dict):
            raise FeedbackBundleError(f"{str_what} 必须是对象")
        str_episode_id = _validate_business_id(
            js_entry.get("episode_id"), f"{str_what}.episode_id", k_max_episode_id_bytes)
        if str_episode_id in set_episode_ids:
            raise FeedbackBundleError(f"manifest.episodes 重复 episode_id: {str_episode_id}")
        set_episode_ids.add(str_episode_id)
        str_mode = js_entry.get("delivery_mode")
        if str_mode not in k_delivery_modes:
            raise FeedbackBundleError(f"{str_what}.delivery_mode 不在 §4 词表内")
        str_priority = js_entry.get("priority")
        if str_priority is not None and str_priority not in k_priorities:
            raise FeedbackBundleError(f"{str_what}.priority 必须是 urgent/normal")
        opt_metadata = _optional_rel_path(js_entry.get("metadata_path"),
                                          f"{str_what}.metadata_path")
        opt_raw = _optional_rel_path(js_entry.get("raw_path"), f"{str_what}.raw_path")
        lst_log_paths = _optional_rel_path_list(js_entry.get("log_paths"),
                                                f"{str_what}.log_paths")
        lst_episodes.append({
            "episode_id": str_episode_id,
            "delivery_mode": str_mode,
            "metadata_path": opt_metadata,
            "raw_path": opt_raw,
            "priority": str_priority,
            "log_paths": lst_log_paths,
            "index": n_index,
        })
    return {
        "transfer_id": str_transfer_id,
        "created_at": js_manifest["created_at"],
        "files": map_files,
        "episodes": lst_episodes,
    }


def _optional_rel_path(opt_value, str_what: str) -> Optional[str]:
    if opt_value is None:
        return None
    return _validate_rel_path(opt_value, str_what)


def _optional_rel_path_list(opt_value, str_what: str) -> List[str]:
    if opt_value is None:
        return []
    if not isinstance(opt_value, list):
        raise FeedbackBundleError(f"{str_what} 必须是数组")
    lst_paths: List[str] = []
    for n_index, js_path in enumerate(opt_value):
        str_path = _validate_rel_path(js_path, f"{str_what}[{n_index}]")
        if str_path in lst_paths:
            raise FeedbackBundleError(f"{str_what} 重复路径: {str_path}")
        lst_paths.append(str_path)
    return lst_paths


def _parse_checksums(by_checksums: bytes) -> Dict[str, str]:
    try:
        str_text = by_checksums.decode("utf-8")
    except UnicodeDecodeError as exc:
        raise FeedbackBundleError(f"checksums.sha256 不是合法 UTF-8: {exc}") from exc
    map_sha: Dict[str, str] = {}
    for n_index, str_line in enumerate(str_text.split("\n"), 1):
        if str_line.endswith("\r"):
            str_line = str_line[:-1]
        if str_line == "":
            continue
        str_what = f"checksums.sha256 第 {n_index} 行"
        v_match = _re_checksum_line.fullmatch(str_line)
        if v_match is None:
            raise FeedbackBundleError(f"{str_what} 不符合 `<sha256>  <path>` 格式")
        str_sha, str_path = v_match.group(1), v_match.group(2)
        str_path = _validate_rel_path(str_path, f"{str_what} 路径")
        if str_path == k_checksums_name:
            raise FeedbackBundleError("checksums.sha256 不得摘要自身")
        if str_path in map_sha:
            raise FeedbackBundleError(f"checksums.sha256 重复路径: {str_path}")
        map_sha[str_path] = str_sha
    return map_sha


def _check_coverage(map_manifest_files: Dict[str, dict], map_checksums: Dict[str, str],
                    str_manifest_sha: str) -> None:
    """校验和必须逐字覆盖 manifest.json 与清单全部文件，且摘要与清单一致。"""

    set_expected = {k_manifest_name} | set(map_manifest_files)
    set_actual = set(map_checksums)
    if set_expected - set_actual:
        raise FeedbackBundleError(
            "checksums.sha256 未覆盖: " + ", ".join(sorted(set_expected - set_actual)))
    if set_actual - set_expected:
        raise FeedbackBundleError(
            "checksums.sha256 含清单未声明的路径: " +
            ", ".join(sorted(set_actual - set_expected)))
    if map_checksums[k_manifest_name] != str_manifest_sha:
        raise FeedbackBundleError("checksums.sha256 的 manifest.json 摘要与实际文件不符")
    for str_path, js_declared in map_manifest_files.items():
        if map_checksums[str_path] != js_declared["sha256"]:
            raise FeedbackBundleError(
                f"checksums.sha256 与 manifest.json 对 {str_path} 的摘要不一致")


# ---------------------------------------------------------------------------
# 声明文件核对
# ---------------------------------------------------------------------------

def _file_record(root: Path, str_rel: str, js_declared: Optional[dict]) -> dict:
    path_file = _join_bundle(root, str_rel)
    dict_record = {
        "path_file": path_file,
        "relative_path": str_rel,
        "declared_sha256": None if js_declared is None else js_declared["sha256"],
        "declared_size_bytes": None if js_declared is None else js_declared["size_bytes"],
        "sha256": None,
        "size_bytes": None,
        "status": k_file_missing,
        "reason": None,
    }
    if _has_symlink_component(root, str_rel) or path_file.is_symlink():
        raise FeedbackBundleError(f"声明文件路径含符号链接，拒绝跟随: {str_rel}")
    if not path_file.exists():
        dict_record["reason"] = "文件不存在"
        return dict_record
    if not path_file.is_file():
        dict_record["status"] = k_file_checksum_failed
        dict_record["reason"] = "不是普通文件"
        return dict_record
    try:
        n_size = path_file.stat().st_size
        str_sha = _sha256_file(path_file)
    except OSError as exc:
        dict_record["status"] = k_file_unreadable
        dict_record["reason"] = f"无法读取: {exc}"
        return dict_record
    dict_record["size_bytes"] = n_size
    dict_record["sha256"] = str_sha
    if js_declared is None:
        dict_record["status"] = k_file_verified
        return dict_record
    if n_size != js_declared["size_bytes"]:
        dict_record["status"] = k_file_checksum_failed
        dict_record["reason"] = (
            f"字节数不符（声明 {js_declared['size_bytes']}，实际 {n_size}）")
        return dict_record
    if str_sha != js_declared["sha256"]:
        dict_record["status"] = k_file_checksum_failed
        dict_record["reason"] = "SHA-256 与清单不符"
        return dict_record
    dict_record["status"] = k_file_verified
    return dict_record


def _scan_bundle_tree(root: Path, set_declared: Set[str]) -> None:
    """整个批次目录不得有符号链接或未声明原始产物（含多机器人嵌套 `raw/`）。"""

    for str_dirpath, lst_dirnames, lst_filenames in os.walk(root, followlinks=False):
        list_dir = Path(str_dirpath)
        for str_name in list(lst_dirnames):
            path_child = list_dir / str_name
            if path_child.is_symlink():
                raise FeedbackBundleError(
                    "批次目录存在符号链接，拒绝跟随: " +
                    path_child.relative_to(root).as_posix())
        for str_name in lst_filenames:
            path_child = list_dir / str_name
            if path_child.is_symlink():
                raise FeedbackBundleError(
                    "批次目录存在符号链接，拒绝跟随: " +
                    path_child.relative_to(root).as_posix())
            str_rel = path_child.relative_to(root).as_posix()
            if str_rel in (k_manifest_name, k_checksums_name):
                continue
            if str_rel not in set_declared and _is_raw_path(str_rel):
                raise FeedbackBundleError(
                    f"批次目录存在清单未声明的原始文件: {str_rel}")


# ---------------------------------------------------------------------------
# 摘要与配套元数据
# ---------------------------------------------------------------------------

def _issue(str_status: str, str_path: Optional[str], str_reason: str) -> dict:
    return {"status": str_status, "path": str_path or "", "reason": str_reason}


def _check_common_record(js_record: dict, str_what: str,
                         b_require_delivery_mode: bool) -> Tuple[dict, List[str]]:
    """§3.2/§4.2 字段核对；返回归一化视图与原因列表（不改写原对象）。"""

    lst_reasons: List[str] = []

    def note(str_reason: str) -> None:
        lst_reasons.append(str_reason)

    for str_field in k_summary_required_fields:
        if str_field not in js_record:
            note(f"缺少字段 {str_field}")
    if b_require_delivery_mode and "delivery_mode" not in js_record:
        note("缺少字段 delivery_mode")

    norm: dict = {str_key: js_record.get(str_key) for str_key in (
        "episode_id", "robot_id", "collection_batch_id", "attempt_index",
        "started_at", "ended_at", "recording_status", "task", "scene",
        "model_version", "model_sha256", "model_digest_scope", "recorder_version",
        "profile_version", "collection_mode", "result_raw", "outcome",
        "outcome_source", "marked_by", "marked_at", "failure_reasons", "events",
        "priority", "retention_expires_at", "delivery_mode")}

    str_episode_id = js_record.get("episode_id")
    if not _is_text(str_episode_id, k_max_episode_id_bytes):
        note("episode_id 必须是 1..256 字节字符串")
        norm["episode_id"] = None
    for str_field in ("robot_id", "collection_batch_id"):
        if not _is_text(js_record.get(str_field), k_max_business_id_bytes):
            note(f"{str_field} 必须是 1..256 字节字符串")
            norm[str_field] = None
    n_attempt = js_record.get("attempt_index")
    if isinstance(n_attempt, bool) or not isinstance(n_attempt, int) or n_attempt < 0:
        note("attempt_index 必须是非负整数")
        norm["attempt_index"] = None
    for str_field in ("started_at", "ended_at", "marked_at", "retention_expires_at"):
        opt_value = js_record.get(str_field)
        if opt_value is not None and not _is_timestamp(opt_value):
            note(f"{str_field} 必须是带时区 RFC3339 时间")
            norm[str_field] = None
        elif opt_value is None and str_field in ("started_at", "ended_at",
                                                 "retention_expires_at"):
            note(f"{str_field} 不得为空")
    if (_is_timestamp(js_record.get("started_at")) and
            _is_timestamp(js_record.get("ended_at")) and
            _parse_timestamp(js_record["ended_at"]) < _parse_timestamp(js_record["started_at"])):
        note("ended_at 早于 started_at")

    if js_record.get("recording_status") not in k_recording_statuses:
        note("recording_status 必须是 saved/not_saved")
        norm["recording_status"] = None
    if js_record.get("outcome") not in k_outcomes:
        note("outcome 不在 success/partial_success/failure/ambiguous 词表内")
        norm["outcome"] = None
    if js_record.get("priority") not in k_priorities:
        note("priority 必须是 urgent/normal")
        norm["priority"] = None
    if b_require_delivery_mode or "delivery_mode" in js_record:
        if js_record.get("delivery_mode") not in k_delivery_modes:
            note("delivery_mode 不在 §4 词表内")
            norm["delivery_mode"] = None

    opt_source = js_record.get("outcome_source")
    if opt_source not in (None, "operator"):
        note("outcome_source 第一版只接受 operator 或空")
        norm["outcome_source"] = None
    if opt_source == "operator":
        if not _is_text(js_record.get("marked_by"), k_max_business_id_bytes):
            note("outcome_source=operator 时 marked_by 不得为空")
        if not _is_timestamp(js_record.get("marked_at")):
            note("outcome_source=operator 时 marked_at 必须是带时区 RFC3339 时间")
    elif opt_source is None:
        # §3.2：确认来源为 operator，未确认时来源为空；未确认结果只能记 ambiguous。
        if js_record.get("outcome") in k_outcomes and js_record["outcome"] != "ambiguous":
            note("outcome_source 为空表示结果未确认，outcome 必须为 ambiguous")
        if (js_record.get("marked_by") is not None or
                js_record.get("marked_at") is not None):
            note("outcome_source 为空时 marked_by/marked_at 必须为空")
    for str_field in ("task", "scene", "model_version", "recorder_version",
                      "profile_version", "collection_mode", "result_raw"):
        opt_value = js_record.get(str_field)
        if opt_value is not None and not _is_text(opt_value, k_max_business_id_bytes):
            note(f"{str_field} 必须是字符串或空值")
            norm[str_field] = None
    if js_record.get("model_sha256") is not None and not _is_sha256(js_record.get("model_sha256")):
        note("model_sha256 必须是 64 位小写十六进制或空值")
        norm["model_sha256"] = None
    if (js_record.get("model_digest_scope") is not None and
            not _is_text(js_record.get("model_digest_scope"), k_max_business_id_bytes)):
        note("model_digest_scope 必须是字符串或空值")
        norm["model_digest_scope"] = None

    lst_failure_reasons = js_record.get("failure_reasons")
    if lst_failure_reasons is not None:
        if not isinstance(lst_failure_reasons, list):
            note("failure_reasons 必须是数组")
            norm["failure_reasons"] = None
        else:
            for n_index, opt_reason in enumerate(lst_failure_reasons):
                if not _is_text(opt_reason, k_max_business_id_bytes):
                    note(f"failure_reasons[{n_index}] 必须是非空字符串")
    lst_events = js_record.get("events")
    if not isinstance(lst_events, list):
        note("events 必须是数组")
        norm["events"] = None
    else:
        for n_index, js_event in enumerate(lst_events):
            if not isinstance(js_event, dict):
                note(f"events[{n_index}] 必须是对象")
                continue
            for str_field in ("type", "source"):
                if not _is_text(js_event.get(str_field), k_max_business_id_bytes):
                    note(f"events[{n_index}].{str_field} 必须是非空字符串")
            if not _is_timestamp(js_event.get("at")):
                note(f"events[{n_index}].at 必须是带时区 RFC3339 时间")

    norm["deployment"], lst_binding_reasons = _check_deployment_ref(
        js_record, js_record.get("model_version"), js_record.get("model_sha256"),
        js_record.get("model_digest_scope"))
    lst_reasons.extend(lst_binding_reasons)
    return norm, lst_reasons


def _check_deployment_ref(js_record: dict, opt_model_version, opt_model_sha256,
                          opt_model_scope) -> Tuple[dict, List[str]]:
    """§3.2 部署身份：missing 需原因，not_applicable 需无模型引用，verified 需完整绑定。"""

    lst_reasons: List[str] = []
    js_binding = js_record.get("deployment_ref")
    if js_binding is None:
        # 历史摘要/元数据可以完全没有 deployment_ref；按缺失处理并显式记录原因。
        return _binding_view("missing", k_reason_deployment_ref_absent), lst_reasons
    if not isinstance(js_binding, dict):
        return (_binding_view("missing", "invalid_deployment_ref"),
                ["deployment_ref 必须是对象"])
    str_status = js_binding.get("identity_status")
    if str_status == "missing":
        str_reason = js_binding.get("missing_reason")
        if not _is_text(str_reason, k_max_business_id_bytes):
            lst_reasons.append("identity_status=missing 时 missing_reason 不得为空")
            return _binding_view("missing", "invalid_missing_reason"), lst_reasons
        return _binding_view("missing", str_reason), lst_reasons
    if str_status == "not_applicable":
        if (opt_model_version is not None or opt_model_sha256 is not None or
                opt_model_scope is not None):
            lst_reasons.append(
                "identity_status=not_applicable 时模型引用必须为空，不能回填目标版本")
        return _binding_view("not_applicable", None), lst_reasons
    if str_status != "verified":
        lst_reasons.append("deployment_ref.identity_status 不在 verified/missing/not_applicable")
        return _binding_view("missing", "invalid_identity_status"), lst_reasons

    # 声称 verified：必须给出 §3.2 的完整实际会话绑定，缺一即冲突，不降级为 missing。
    dict_view: dict = {"identity_status": "verified", "missing_reason": None}
    for str_field in k_binding_fields:
        dict_view[str_field] = js_binding.get(str_field)
    str_service_run = js_binding.get("service_run_id")
    str_service_id = js_binding.get("service_id")
    if str_service_run is None and str_service_id is not None:
        str_service_run = str_service_id
        dict_view["service_run_id"] = str_service_id
    elif (str_service_run is not None and str_service_id is not None and
          str_service_run != str_service_id):
        lst_reasons.append("deployment_ref.service_id 与 service_run_id 不一致")
    for str_field in ("release_id", "deployment_id"):
        if not _is_text(dict_view.get(str_field), k_max_business_id_bytes):
            lst_reasons.append(f"identity_status=verified 缺少 {str_field}")
    if not _is_text(str_service_run, k_max_business_id_bytes):
        lst_reasons.append("identity_status=verified 缺少 service_run_id")
    for str_field in ("release_sha256", "runtime_manifest_sha256"):
        if not _is_sha256(dict_view.get(str_field)):
            lst_reasons.append(f"identity_status=verified 缺少合法 {str_field}")
    if not _is_text(dict_view.get("runtime_id"), k_max_business_id_bytes):
        lst_reasons.append("identity_status=verified 缺少 runtime_id")
    if not _is_timestamp(dict_view.get("bound_at")):
        lst_reasons.append("identity_status=verified 缺少带时区 bound_at")
    if dict_view.get("identity_source") != "bound_runtime_session":
        lst_reasons.append(
            "identity_status=verified 的 identity_source 必须是 bound_runtime_session")
    if not _is_text(opt_model_version, k_max_business_id_bytes):
        lst_reasons.append("identity_status=verified 需要非空 model_version")
    if not _is_sha256(opt_model_sha256):
        lst_reasons.append("identity_status=verified 需要 model_sha256")
    if opt_model_scope != "deployment_model_file_inventory":
        lst_reasons.append(
            "identity_status=verified 的 model_digest_scope 必须是 deployment_model_file_inventory")
    return dict_view, lst_reasons


def _binding_view(str_status: str, opt_reason: Optional[str]) -> dict:
    dict_view: dict = {"identity_status": str_status, "missing_reason": opt_reason}
    for str_field in k_binding_fields:
        dict_view[str_field] = None
    return dict_view


def _check_episode_identity(norm: dict, str_expected_id: str) -> List[str]:
    """episode_id 必须由 robot/batch/attempt 组成，不能从文件名或目标配置推断。"""

    lst_reasons: List[str] = []
    str_episode_id = norm.get("episode_id")
    if str_episode_id is None:
        return lst_reasons
    if str_episode_id != str_expected_id:
        lst_reasons.append(
            f"摘要 episode_id {str_episode_id!r} 与清单 {str_expected_id!r} 不一致")
    v_match = _re_episode_id.fullmatch(str_episode_id)
    if v_match is None:
        lst_reasons.append("episode_id 不符合 robot_id/collection_batch_id/attempt-N 组成")
        return lst_reasons
    if v_match.group(1) != norm.get("robot_id"):
        lst_reasons.append("episode_id 中 robot_id 与机器人字段不一致")
    if v_match.group(2) != norm.get("collection_batch_id"):
        lst_reasons.append("episode_id 中 collection_batch_id 与批次字段不一致")
    n_attempt = norm.get("attempt_index")
    if isinstance(n_attempt, int) and int(v_match.group(3)) != n_attempt:
        lst_reasons.append("episode_id 中 attempt 编号与 attempt_index 不一致")
    return lst_reasons


def _compare_records(norm_left: dict, norm_right: dict,
                     str_left_what: str, str_right_what: str,
                     js_left_raw: Optional[dict] = None,
                     js_right_raw: Optional[dict] = None) -> List[str]:
    """严格比较双方都显式给出的稳定身份、结果、模型身份与实际会话字段。"""

    lst_reasons: List[str] = []
    for str_field in k_identity_fields + ("recording_status",) + k_model_fields:
        v_left = norm_left.get(str_field)
        v_right = norm_right.get(str_field)
        if v_left is not None and v_right is not None and v_left != v_right:
            lst_reasons.append(
                f"{str_left_what}.{str_field}={v_left!r} 与 "
                f"{str_right_what}.{str_field}={v_right!r} 不一致")
    lst_reasons.extend(_compare_outcome_fields(
        norm_left, norm_right, str_left_what, str_right_what,
        js_left_raw or {}, js_right_raw or {}))
    js_left = norm_left.get("deployment") or {}
    js_right = norm_right.get("deployment") or {}
    str_left_status = js_left.get("identity_status")
    str_right_status = js_right.get("identity_status")
    if str_left_status != str_right_status:
        # 历史摘要可以真正省略 deployment_ref；只有完整 verified sidecar 能补齐，
        # 显式 missing 或字段不完整仍按冲突处理，且不伪造任何运行引用。
        b_left_omitted = (isinstance(js_left_raw, dict) and
                          "deployment_ref" not in js_left_raw)
        if not (b_left_omitted and str_right_status == "verified" and
                _binding_complete(norm_right)):
            lst_reasons.append(
                f"{str_left_what} 部署身份为 {str_left_status}，"
                f"{str_right_what} 为 {str_right_status}")
    elif str_left_status == "verified":
        for str_field in k_binding_fields:
            if js_left.get(str_field) != js_right.get(str_field):
                lst_reasons.append(
                    f"{str_left_what}.deployment_ref.{str_field} 与 "
                    f"{str_right_what} 的实际会话字段不一致")
    return lst_reasons


def _binding_complete(norm: dict) -> bool:
    """sidecar 的 verified 绑定是否完整（用于决定能否补齐省略 deployment_ref 的摘要）。"""

    js_binding = norm.get("deployment") or {}
    return (js_binding.get("identity_status") == "verified" and
            all(js_binding.get(str_field) is not None for str_field in k_binding_fields) and
            js_binding.get("identity_source") == "bound_runtime_session" and
            _is_sha256(norm.get("model_sha256")) and
            norm.get("model_digest_scope") == "deployment_model_file_inventory")


def _compare_outcome_fields(norm_left: dict, norm_right: dict,
                            str_left_what: str, str_right_what: str,
                            js_left: dict, js_right: dict) -> List[str]:
    """只比较双方都显式出现的任务结果/来源/标记者；sidecar 独有可选字段不参与。"""

    lst_reasons: List[str] = []
    if "outcome" in js_left and "outcome" in js_right:
        v_left = norm_left.get("outcome")
        v_right = norm_right.get("outcome")
        if v_left is not None and v_right is not None and v_left != v_right:
            lst_reasons.append(
                f"{str_left_what}.outcome={v_left!r} 与 "
                f"{str_right_what}.outcome={v_right!r} 不一致")
    if "outcome_source" in js_left and "outcome_source" in js_right:
        v_left = js_left.get("outcome_source")
        v_right = js_right.get("outcome_source")
        if v_left in (None, "operator") and v_right in (None, "operator") and v_left != v_right:
            lst_reasons.append(
                f"{str_left_what}.outcome_source={v_left!r} 与 "
                f"{str_right_what}.outcome_source={v_right!r} 不一致")
    if "marked_by" in js_left and "marked_by" in js_right:
        v_left = js_left.get("marked_by")
        v_right = js_right.get("marked_by")
        b_left_ok = v_left is None or _is_text(v_left, k_max_business_id_bytes)
        b_right_ok = v_right is None or _is_text(v_right, k_max_business_id_bytes)
        if b_left_ok and b_right_ok and v_left != v_right:
            lst_reasons.append(
                f"{str_left_what}.marked_by={v_left!r} 与 "
                f"{str_right_what}.marked_by={v_right!r} 不一致")
    if "marked_at" in js_left and "marked_at" in js_right:
        v_left = js_left.get("marked_at")
        v_right = js_right.get("marked_at")
        if v_left is None and v_right is None:
            pass
        elif _is_timestamp(v_left) and _is_timestamp(v_right):
            if _parse_timestamp(v_left) != _parse_timestamp(v_right):
                lst_reasons.append(
                    f"{str_left_what}.marked_at 与 {str_right_what}.marked_at 不一致")
        elif v_left is None or v_right is None:
            lst_reasons.append(
                f"{str_left_what}.marked_at={v_left!r} 与 "
                f"{str_right_what}.marked_at={v_right!r} 不一致")
    return lst_reasons


# ---------------------------------------------------------------------------
# 主流程
# ---------------------------------------------------------------------------

def verify_bundle(path_input: Path) -> dict:
    """只读核对一个线上反馈摆渡批次；根不可信时抛 ``FeedbackBundleError``。"""

    path_root = Path(path_input)
    if path_root.is_symlink():
        path_root = path_root.resolve()
    if not path_root.exists():
        raise FeedbackBundleError(f"批次目录不存在: {path_root}")
    if not path_root.is_dir():
        raise FeedbackBundleError(f"批次路径不是目录: {path_root}")
    path_root = path_root.resolve()

    path_manifest = path_root / k_manifest_name
    if _has_symlink_component(path_root, k_manifest_name):
        raise FeedbackBundleError("manifest.json 路径含符号链接，拒绝跟随")
    if _has_symlink_component(path_root, k_checksums_name):
        raise FeedbackBundleError("checksums.sha256 路径含符号链接，拒绝跟随")
    by_manifest = _read_file_bytes(path_manifest, k_manifest_name, k_max_manifest_bytes)
    str_manifest_sha = _sha256_bytes(by_manifest)
    js_manifest = _parse_manifest(by_manifest)
    map_declared: Dict[str, dict] = js_manifest["files"]

    path_checksums = path_root / k_checksums_name
    by_checksums = _read_file_bytes(path_checksums, k_checksums_name, k_max_checksums_bytes)
    map_checksums = _parse_checksums(by_checksums)
    _check_coverage(map_declared, map_checksums, str_manifest_sha)
    _scan_bundle_tree(path_root, set(map_declared))

    # 清单声明的文件逐个核对字节数与摘要；manifest/checksums 也进回执。
    dict_files: Dict[str, dict] = {}
    for str_rel, js_declared in map_declared.items():
        dict_files[str_rel] = _file_record(path_root, str_rel, js_declared)
    dict_files[k_manifest_name] = _file_record(
        path_root, k_manifest_name, {"size_bytes": len(by_manifest),
                                     "sha256": str_manifest_sha})
    dict_files[k_checksums_name] = _file_record(path_root, k_checksums_name, None)

    # 共享摘要：文件级问题会影响所有依赖摘要的条目，但健康条目不受无关 raw/元数据影响。
    dict_summary_state = _load_summaries(path_root, dict_files, js_manifest["episodes"])

    lst_batch_issues: List[dict] = []
    lst_episodes: List[dict] = []
    set_referenced: Set[str] = set()
    if k_summaries_name in map_declared:
        set_referenced.add(k_summaries_name)
    map_raw_owners: Dict[str, List[str]] = {}
    map_metadata_owners: Dict[str, List[str]] = {}
    for js_entry in js_manifest["episodes"]:
        if js_entry["raw_path"]:
            map_raw_owners.setdefault(js_entry["raw_path"], []).append(js_entry["episode_id"])
        if js_entry["metadata_path"]:
            map_metadata_owners.setdefault(
                js_entry["metadata_path"], []).append(js_entry["episode_id"])

    lst_batch_logs = sorted(
        str_rel for str_rel in dict_files
        if _is_log_path(str_rel) and not _is_raw_path(str_rel))

    for js_entry in js_manifest["episodes"]:
        dict_episode = _evaluate_episode(
            path_root, js_entry, dict_files, dict_summary_state, lst_batch_logs,
            map_raw_owners, map_metadata_owners, map_declared)
        set_referenced.update(dict_episode["_referenced"])
        lst_episodes.append(dict_episode)
        del dict_episode["_referenced"]

    lst_batch_issues.extend(
        _batch_issues(dict_files, dict_summary_state, set_referenced))

    return {
        "schema_version": k_schema_version,
        "transfer_id": js_manifest["transfer_id"],
        "manifest_sha256": str_manifest_sha,
        "checksums_sha256": dict_files[k_checksums_name]["sha256"],
        "created_at": js_manifest["created_at"],
        "files": dict_files,
        "episodes": lst_episodes,
        "batch_issues": lst_batch_issues,
    }


def _load_summaries(path_root: Path, dict_files: Dict[str, dict],
                    lst_entries: List[dict]) -> dict:
    dict_state = {
        "declared": k_summaries_name in dict_files,
        "batch_status": None,
        "batch_reason": None,
        "map": {},
        "duplicate_ids": set(),
        "unknown_ids": [],
        "line_issues": [],
    }
    dict_record = dict_files.get(k_summaries_name)
    if dict_record is None:
        dict_state["batch_status"] = k_status_missing
        dict_state["batch_reason"] = "清单未声明 episode_summaries.jsonl"
        return dict_state
    if dict_record["status"] == k_file_missing:
        dict_state["batch_status"] = k_status_missing
        dict_state["batch_reason"] = "摘要文件缺失"
        return dict_state
    if dict_record["status"] in (k_file_checksum_failed, k_file_unreadable):
        dict_state["batch_status"] = k_status_checksum_failed
        dict_state["batch_reason"] = "摘要文件校验失败: " + str(dict_record.get("reason"))
        return dict_state
    try:
        by_data = _read_file_bytes(dict_record["path_file"], k_summaries_name,
                                   k_max_record_bytes)
        lst_rows, lst_line_issues = _parse_jsonl_bytes(by_data, k_summaries_name)
    except FeedbackBundleError as exc:
        dict_state["batch_status"] = k_status_checksum_failed
        dict_state["batch_reason"] = str(exc)
        return dict_state
    dict_state["line_issues"].extend(lst_line_issues)

    set_manifest_ids = {js_entry["episode_id"] for js_entry in lst_entries}
    for n_line, js_row in lst_rows:
        if not isinstance(js_row, dict):
            dict_state["line_issues"].append(f"第 {n_line} 行不是 JSON 对象")
            continue
        str_episode_id = js_row.get("episode_id")
        if not _is_text(str_episode_id, k_max_episode_id_bytes):
            dict_state["line_issues"].append(f"第 {n_line} 行缺少合法 episode_id")
            continue
        norm, lst_reasons = _check_common_record(js_row, k_summaries_name, True)
        dict_row = {
            "record": js_row,
            "fields": norm,
            "reasons": lst_reasons,
            "line": n_line,
        }
        if str_episode_id in dict_state["map"]:
            dict_state["duplicate_ids"].add(str_episode_id)
        else:
            dict_state["map"][str_episode_id] = dict_row
        if str_episode_id not in set_manifest_ids:
            dict_state["unknown_ids"].append(str_episode_id)
    return dict_state


def _evaluate_episode(path_root: Path, js_entry: dict, dict_files: Dict[str, dict],
                      dict_summary_state: dict, lst_batch_logs: List[str],
                      map_raw_owners: Dict[str, List[str]],
                      map_metadata_owners: Dict[str, List[str]],
                      map_declared: Dict[str, dict]) -> dict:
    str_episode_id = js_entry["episode_id"]
    str_mode = js_entry["delivery_mode"]
    lst_issues: List[dict] = []
    set_referenced: Set[str] = set()

    # ---- 共享摘要 ----
    js_summary = None
    norm_summary = None
    opt_summary_line = None
    if dict_summary_state["batch_status"] is not None:
        lst_issues.append(_issue(dict_summary_state["batch_status"], k_summaries_name,
                                 str(dict_summary_state["batch_reason"])))
    elif str_episode_id in dict_summary_state["duplicate_ids"]:
        lst_issues.append(_issue(k_status_conflict, k_summaries_name,
                                 "摘要中该 episode_id 出现多行，无法唯一登记"))
        js_summary = dict_summary_state["map"][str_episode_id]["record"]
        norm_summary = dict_summary_state["map"][str_episode_id]["fields"]
    elif str_episode_id not in dict_summary_state["map"]:
        lst_issues.append(_issue(k_status_missing, k_summaries_name,
                                 "摘要缺少该 episode_id 的条目"))
    else:
        dict_row = dict_summary_state["map"][str_episode_id]
        js_summary = dict_row["record"]
        norm_summary = dict_row["fields"]
        opt_summary_line = dict_row["line"]
        set_referenced.add(k_summaries_name)
        for str_reason in dict_row["reasons"]:
            lst_issues.append(_issue(k_status_conflict, k_summaries_name, str_reason))
        for str_reason in _check_episode_identity(dict_row["fields"], str_episode_id):
            lst_issues.append(_issue(k_status_conflict, k_summaries_name, str_reason))
        if (norm_summary.get("delivery_mode") is not None and
                norm_summary["delivery_mode"] != str_mode):
            lst_issues.append(_issue(
                k_status_conflict, k_summaries_name,
                f"摘要 delivery_mode={norm_summary['delivery_mode']} 与清单 {str_mode} 不一致"))
        _check_delivery_decision(str_mode, norm_summary, str_episode_id, lst_issues)

    # ---- 配套元数据（full 必须有；其他模式声明了也核对）----
    js_metadata = None
    norm_metadata = None
    str_metadata_path = js_entry["metadata_path"]
    if str_metadata_path is not None and _is_raw_path(str_metadata_path):
        lst_issues.append(_issue(
            k_status_conflict, str_metadata_path,
            "原始 HDF5/raw 产物不能作为配套元数据附件"))
    elif str_metadata_path is not None:
        set_referenced.add(str_metadata_path)
        if str_metadata_path not in map_declared:
            lst_issues.append(_issue(k_status_missing, str_metadata_path,
                                     "清单 files 未声明该 metadata_path"))
        else:
            dict_record = dict_files[str_metadata_path]
            lst_issues.extend(_file_issues(dict_record, str_metadata_path))
            if dict_record["status"] == k_file_verified:
                js_metadata, lst_metadata_issues = _load_metadata(
                    dict_record["path_file"], str_metadata_path)
                if js_metadata is not None:
                    norm_metadata, lst_field_reasons = _check_common_record(
                        js_metadata, str_metadata_path, False)
                    lst_metadata_issues.extend(lst_field_reasons)
                    lst_metadata_issues.extend(_check_metadata_schema(js_metadata))
                    lst_metadata_issues.extend(
                        _check_episode_identity(norm_metadata, str_episode_id))
                    lst_metadata_issues.extend(_check_metadata_binding(
                        js_metadata, norm_metadata, js_summary, norm_summary,
                        str_metadata_path))
                for str_reason in lst_metadata_issues:
                    lst_issues.append(_issue(k_status_conflict, str_metadata_path,
                                             str_reason))
    elif str_mode == "full":
        lst_issues.append(_issue(k_status_missing, "metadata_path",
                                 "full 交付缺少配套元数据"))

    # ---- 原始 HDF5（仅 full 允许携带）----
    str_raw_path = js_entry["raw_path"]
    if str_raw_path is not None:
        set_referenced.add(str_raw_path)
    if str_mode != "full":
        if str_raw_path is not None:
            lst_issues.append(_issue(
                k_status_conflict, str_raw_path,
                f"{str_mode} 交付不得携带原始 HDF5（成功摘要/未保存尝试暂留机器侧）"))
    elif str_raw_path is None:
        lst_issues.append(_issue(k_status_missing, "raw_path",
                                 "full 交付缺少 raw_path"))
    else:
        _check_raw(path_root, str_raw_path, dict_files, map_declared, lst_issues)

    # ---- 日志 ----
    lst_verified_logs: List[str] = []
    lst_declared_logs = js_entry["log_paths"]
    for str_log_path in lst_declared_logs:
        if _is_raw_path(str_log_path):
            lst_issues.append(_issue(
                k_status_conflict, str_log_path,
                "原始 HDF5/raw 产物不能作为日志附件，也不能满足 logs_only"))
            continue
        set_referenced.add(str_log_path)
        if str_log_path not in map_declared:
            lst_issues.append(_issue(k_status_missing, str_log_path,
                                     "清单 files 未声明该 log_path"))
            continue
        dict_record = dict_files[str_log_path]
        lst_issues.extend(_file_issues(dict_record, str_log_path))
        if dict_record["status"] == k_file_verified:
            lst_verified_logs.append(str_log_path)
    if not lst_declared_logs:
        # logs/ 是批次共享目录；未逐条声明时按批次全部日志归档，问题连带依赖项。
        lst_verified_logs = [str_rel for str_rel in lst_batch_logs
                             if dict_files[str_rel]["status"] == k_file_verified]
        if str_mode == "logs_only":
            for str_rel in lst_batch_logs:
                lst_issues.extend(_file_issues(dict_files[str_rel], str_rel))
    if str_mode == "logs_only" and not lst_verified_logs:
        lst_issues.append(_issue(k_status_missing, "logs",
                                 "logs_only 缺少可校验的异常日志文件"))

    # ---- 原始/元数据被多个 episode 共用 ----
    if str_raw_path is not None and len(map_raw_owners.get(str_raw_path, [])) > 1:
        lst_issues.append(_issue(k_status_conflict, str_raw_path,
                                 "同一 raw 路径被多个 episode 引用，身份无法唯一确定"))
    if (str_metadata_path is not None and
            len(map_metadata_owners.get(str_metadata_path, [])) > 1):
        lst_issues.append(_issue(k_status_conflict, str_metadata_path,
                                 "同一 metadata 路径被多个 episode 引用，身份无法唯一确定"))

    str_status = _derive_status(lst_issues, str_mode)
    dict_episode = {
        "episode_id": str_episode_id,
        "delivery_mode": str_mode,
        "status": str_status,
        "issues": lst_issues,
        "summary": js_summary,
        "summary_fields": norm_summary,
        "summary_line": opt_summary_line,
        "metadata": js_metadata,
        "metadata_fields": norm_metadata,
        "raw_path": str_raw_path,
        "metadata_path": str_metadata_path,
        "log_paths": lst_verified_logs,
        "declared_log_paths": list(lst_declared_logs),
        "priority": js_entry["priority"],
        "recording_status": _first_not_none(
            norm_summary, norm_metadata, "recording_status"),
        "outcome": _first_not_none(norm_summary, norm_metadata, "outcome"),
        "outcome_source": _first_not_none(
            norm_summary, norm_metadata, "outcome_source"),
        "deployment_identity": _first_not_none(
            norm_metadata, norm_summary, "deployment"),
        "raw_file": _file_view(dict_files, str_raw_path),
        "metadata_file": _file_view(dict_files, str_metadata_path),
        "_referenced": set_referenced,
    }
    return dict_episode


def _check_delivery_decision(str_mode: str, norm: dict, str_episode_id: str,
                             lst_issues: List[dict]) -> None:
    """§2 交付方式与字段事实的一致性；不解析 HDF5，也不从 result_raw 推断结果。"""

    str_recorded = norm.get("recording_status")
    str_outcome = norm.get("outcome")
    lst_events = norm.get("events")
    b_has_events = isinstance(lst_events, list) and len(lst_events) > 0
    if str_recorded == "not_saved":
        if str_mode != "logs_only":
            lst_issues.append(_issue(
                k_status_conflict, str_episode_id,
                "未正常保存的尝试只能 logs_only（摘要+异常日志，不回流临时文件）"))
        return
    if str_recorded != "saved":
        return
    if str_mode == "logs_only":
        lst_issues.append(_issue(
            k_status_conflict, str_episode_id,
            "logs_only 表示未正常保存；已保存尝试不得登记为 logs_only"))
        return
    b_has_anomaly = b_has_events or str_outcome in ("failure", "partial_success")
    if b_has_anomaly and str_mode == "summary_only":
        lst_issues.append(_issue(
            k_status_conflict, str_episode_id,
            "已保存的失败/部分成功或已记录异常事件应按 full/pending_full 回流"))
    elif not b_has_anomaly and str_mode in ("full", "pending_full"):
        lst_issues.append(_issue(
            k_status_conflict, str_episode_id,
            "成功且无记录异常的已保存尝试只回流摘要，原始 HDF5 暂留机器侧"))


def _check_raw(path_root: Path, str_raw_path: str, dict_files: Dict[str, dict],
               map_declared: Dict[str, dict], lst_issues: List[dict]) -> None:
    str_lower = str_raw_path.lower()
    if not (str_lower.endswith(".h5") or str_lower.endswith(".hdf5")):
        lst_issues.append(_issue(k_status_conflict, str_raw_path,
                                 "原始数据必须是 .h5/.hdf5 文件"))
    if str_raw_path not in map_declared:
        lst_issues.append(_issue(k_status_missing, str_raw_path,
                                 "清单 files 未声明该 raw_path"))
        return
    dict_record = dict_files[str_raw_path]
    lst_issues.extend(_file_issues(dict_record, str_raw_path))
    if dict_record["status"] == k_file_verified and not dict_record["size_bytes"]:
        # 不解析 HDF5，但零字节对象显然不是“正常保存的完整 HDF5”。
        lst_issues.append(_issue(k_status_conflict, str_raw_path,
                                 "原始 HDF5 为空文件"))


def _load_metadata(path_file: Path, str_rel: str) -> Tuple[Optional[dict], List[str]]:
    try:
        by_data = _read_file_bytes(path_file, str_rel, k_max_record_bytes)
        js_metadata = _parse_json_bytes(by_data, str_rel)
    except FeedbackBundleError as exc:
        return None, [str(exc)]
    if not isinstance(js_metadata, dict):
        return None, ["配套元数据根必须是对象"]
    return js_metadata, []


def _check_metadata_schema(js_metadata: dict) -> List[str]:
    """§3.2：配套元数据 schema_version 第一版固定为 1（不是 HDF5 schema 版本）。"""

    n_version = js_metadata.get("schema_version")
    if isinstance(n_version, bool) or not isinstance(n_version, int) or n_version != 1:
        return ["配套元数据 schema_version 必须是整数 1"]
    return []


def _check_metadata_binding(js_metadata: dict, norm_metadata: dict,
                            opt_js_summary, opt_norm_summary,
                            str_what: str) -> List[str]:
    if opt_norm_summary is None:
        return []
    return _compare_records(opt_norm_summary, norm_metadata,
                            k_summaries_name, str_what,
                            opt_js_summary, js_metadata)


def _file_issues(dict_record: dict, str_rel: str) -> List[dict]:
    str_status = dict_record["status"]
    if str_status == k_file_verified:
        return []
    if str_status == k_file_missing:
        return [_issue(k_status_missing, str_rel, "声明文件缺失")]
    if str_status == k_file_checksum_failed:
        return [_issue(k_status_checksum_failed, str_rel,
                       str(dict_record.get("reason") or "字节数/SHA-256 与清单不符"))]
    return [_issue(k_status_checksum_failed, str_rel,
                   str(dict_record.get("reason") or "文件不可读"))]


def _derive_status(lst_issues: List[dict], str_mode: str) -> str:
    set_statuses = {dict_issue["status"] for dict_issue in lst_issues}
    if k_status_conflict in set_statuses:
        return k_status_conflict
    if k_status_checksum_failed in set_statuses:
        return k_status_checksum_failed
    if k_status_missing in set_statuses:
        return k_status_missing
    if str_mode == "pending_full":
        return k_status_pending_full
    return k_status_ready


def _first_not_none(opt_left: Optional[dict], opt_right: Optional[dict], str_key: str):
    if opt_left is not None and opt_left.get(str_key) is not None:
        return opt_left[str_key]
    if opt_right is not None and opt_right.get(str_key) is not None:
        return opt_right[str_key]
    return None


def _file_view(dict_files: Dict[str, dict], opt_rel: Optional[str]) -> Optional[dict]:
    if opt_rel is None or opt_rel not in dict_files:
        return None
    dict_record = dict_files[opt_rel]
    return {str_key: dict_record[str_key] for str_key in (
        "relative_path", "status", "sha256", "size_bytes",
        "declared_sha256", "declared_size_bytes")}


def _batch_issues(dict_files: Dict[str, dict], dict_summary_state: dict,
                  set_referenced: Set[str]) -> List[dict]:
    """批次级问题：共享摘要、共享日志失败、未归属文件。"""

    lst_issues: List[dict] = []
    if dict_summary_state["batch_status"] is not None:
        lst_issues.append(_issue(dict_summary_state["batch_status"], k_summaries_name,
                                 str(dict_summary_state["batch_reason"])))
    for str_reason in dict_summary_state["line_issues"]:
        lst_issues.append(_issue(k_status_conflict, k_summaries_name, str_reason))
    for str_episode_id in sorted(dict_summary_state["duplicate_ids"]):
        lst_issues.append(_issue(k_status_conflict, k_summaries_name,
                                 f"摘要重复 episode_id: {str_episode_id}"))
    for str_episode_id in dict_summary_state["unknown_ids"]:
        lst_issues.append(_issue(k_status_conflict, k_summaries_name,
                                 f"摘要包含清单未交付的 episode_id: {str_episode_id}"))

    for str_rel, dict_record in dict_files.items():
        if str_rel in (k_manifest_name, k_checksums_name, k_summaries_name):
            continue
        if _is_log_path(str_rel) and not _is_raw_path(str_rel):
            # logs/ 是批次共享目录，条目可覆盖多个尝试；逐条保留失败日志问题。
            if dict_record["status"] != k_file_verified:
                lst_issues.extend(_file_issues(dict_record, str_rel))
            continue
        if str_rel in set_referenced:
            continue
        if _is_raw_path(str_rel):
            lst_issues.append(_issue(k_status_conflict, str_rel,
                                     "清单声明的原始文件未被任何 episode 引用"))
        elif str_rel.startswith("metadata/"):
            lst_issues.append(_issue(k_status_conflict, str_rel,
                                     "清单声明的元数据文件未被任何 episode 引用"))
        if dict_record["status"] != k_file_verified:
            lst_issues.extend(_file_issues(dict_record, str_rel))
    return lst_issues
