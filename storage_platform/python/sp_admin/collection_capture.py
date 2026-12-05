"""采集物理包离线打包与联网发布：sp-admin collection pack-capture / publish-capture。

- pack-capture：在隔离采集端执行，纯文件操作、不联网。输入是已核验的 platform
  outbound 目录、操作者提供的 facts JSON，以及显式选择的 raw HDF5/provenance/control/
  attempt 描述文件；输出 credential-free 便携目录（manifest.json + checksums.sha256
  + 选定文件原字节）。
- publish-capture：在联网机器执行。先完整核验便携目录（manifest/checksums、逐文件
  大小与 SHA-256、无符号链接/额外文件/未知路径），再用 StorageClient 发布：
    1. capture 包：saved episode 的 HDF5 role=raw，provenance/control exact bytes 为
       auxiliary；provenance 绑定固定任务/执行单引用，control.evidence_ref 指向同包内
       相对路径与摘要。
    2. return 包：用 collection.pack_return 协议生成 return manifest 与 pinned Episode
       描述文件；只补 original/provenance_ref 的 package pin，不生成 derived/QC/
       qualification。manifest.json 以 role=raw 入包，仅为满足平台“至少一个 raw”规则。
  发布后只打印 artifact 与 transfer_id，不调用 /returns 自动提交（上传令牌不是用户会话）。

便携 manifest 固定形状（files 不含 manifest/checksums 自身）：

    {"kind":"collection_capture","schema_version":1,"transfer_id":...,
     "created_at":...,"outbound_transfer_id":...,
     "collection_task_ref":...,"execution_order_ref":...,
     "files":[{"path","size_bytes","sha256"}],
     "episodes":[{"episode_id","recording_status","raw_path"?,
                  "provenance_path"?,"attempt_path"}],
     "execution_events":[...]}

每个 episode 必须显式选择 attempt_path；saved 还需 raw_path/provenance_path，缺失时
打包直接失败，不在生成 return 包时静默丢弃。

恢复日志：``--state-dir`` 下的 credential-free JSON 记录 scope、包/版本/清单摘要与已
上传 blob。create package/version、set manifest、publish 使用按 endpoint/project/
task/transfer/manifest SHA 派生的确定性 Idempotency-Key。已知 id 继续复用；创建阶段
丢失 id 且超过 ``--recovery-ttl-seconds``（默认 86400）时停止，不另建新对象。
"""

from __future__ import annotations

import fcntl
import hashlib
import json
import os
import re
import shutil
import stat
import tempfile
import time
from datetime import datetime
from urllib.parse import urlsplit, urlunsplit
from pathlib import Path
from typing import Dict, List, Optional, Sequence, Tuple

from .common import AdminError
from . import collection

k_exit_ok = 0
k_exit_invalid = 1
k_exit_cli = 2

k_kind = "collection_capture"
k_schema_version = 1
k_manifest_name = "manifest.json"
k_checksums_name = "checksums.sha256"
k_journal_dir = "collection_capture"
k_journal_schema_version = 2
k_journal_direction = "collection_capture"

k_max_manifest_bytes = 8 * 1024 * 1024
k_max_facts_bytes = 8 * 1024 * 1024
k_max_small_file_bytes = 16 * 1024 * 1024
k_max_episodes = 16
k_max_files = 64
# 与平台 return 导入上限保持一致，避免打包出服务端必然拒绝的事件集合。
k_max_events = collection.k_max_events
k_max_business_id_bytes = 256
# 引擎对 Evidence 字符串的实际上限是 4096 字节；instruction 是自由文本。
k_max_evidence_string_bytes = 4096
k_default_recovery_ttl_seconds = 86400

k_allowed_recording = ("saved", "not_saved")
k_allowed_event_types = collection.k_allowed_event_types

k_code_invalid_manifest = "INVALID_CAPTURE_MANIFEST"
k_code_invalid_facts = "INVALID_CAPTURE_FACTS"
k_code_invalid_checksums = "INVALID_CHECKSUMS"
k_code_invalid_reference = "INVALID_REFERENCE"
k_code_invalid_event = "INVALID_EVENT"
k_code_duplicate_path = "DUPLICATE_PATH"
k_code_duplicate_record = "DUPLICATE_RECORD"
k_code_path_unsafe = "PATH_UNSAFE"
k_code_unlisted_file = "UNLISTED_FILE"
k_code_file_missing = "FILE_MISSING"
k_code_file_unreadable = "FILE_UNREADABLE"
k_code_size_mismatch = "SIZE_MISMATCH"
k_code_hash_mismatch = "HASH_MISMATCH"
k_code_file_too_large = "FILE_TOO_LARGE"
k_code_output_exists = "OUTPUT_EXISTS"
k_code_write_failed = "WRITE_FAILED"
k_code_upload_mismatch = "UPLOAD_MISMATCH"
k_code_recovery_expired = "RECOVERY_EXPIRED"
k_code_journal_invalid = "JOURNAL_INVALID"

_re_time_rfc3339 = re.compile(
    r"^\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}(?:\.\d{1,9})?(?:Z|[+-]\d{2}:\d{2})$")
_re_sha256 = re.compile(r"[0-9a-f]{64}")
_re_transfer_id = re.compile(r"[A-Za-z0-9][A-Za-z0-9_-]{0,63}")
_re_control_char = re.compile(r"[\x00-\x1f\x7f]")

_module_path_rules = None


class CaptureToolError(AdminError):
    """面向操作者的错误；1=材料/恢复条件不满足，2=命令行/环境错误。"""

    def __init__(self, str_message: str, n_exit_code: int = k_exit_invalid) -> None:
        super().__init__(str_message)
        self.n_exit_code = n_exit_code


class _Problem(Exception):
    def __init__(self, str_code: str, str_message: str,
                 opt_path: Optional[str] = None) -> None:
        super().__init__(str_message)
        self.code = str_code
        self.message = str_message
        self.path = opt_path


# ---------------------------------------------------------------------------
# 通用：JSON、路径、摘要、时间
# ---------------------------------------------------------------------------

def _path_rules():
    global _module_path_rules
    if _module_path_rules is None:
        try:
            import sp_client.paths as module_paths
        except ImportError as exc:  # pragma: no cover
            raise CaptureToolError(
                f"缺少 sp_client 路径规则模块（安装不完整）: {exc}", k_exit_cli) from exc
        _module_path_rules = module_paths
    return _module_path_rules


def _path_problem(opt_value) -> Optional[str]:
    module_paths = _path_rules()
    if not isinstance(opt_value, str) or opt_value == "":
        return "路径必须是非空字符串"
    try:
        module_paths.validate_manifest_path(opt_value)
    except module_paths.SpLocalPathError as exc:
        return getattr(exc, "str_message", None) or str(exc)
    return None


def _check_path_set(v_paths: Sequence[str], str_what: str) -> None:
    module_paths = _path_rules()
    try:
        module_paths.check_manifest_path_set(v_paths)
    except module_paths.SpLocalPathError as exc:
        raise _Problem(k_code_path_unsafe,
                       f"{str_what} 路径集合不合法: "
                       f"{getattr(exc, 'str_message', None) or str(exc)}") from exc


def _resolve_source_file(path_root: Path, str_rel: str) -> Path:
    module_paths = _path_rules()
    try:
        path_file = module_paths.resolve_target_path(path_root, str_rel)
    except module_paths.SpLocalPathError as exc:
        raise _Problem(k_code_path_unsafe,
                       getattr(exc, "str_message", None) or str(exc), str_rel) from exc
    except OSError as exc:
        raise _Problem(k_code_file_unreadable, f"无法解析路径: {exc}", str_rel) from exc
    try:
        st_info = os.stat(path_file, follow_symlinks=False)
    except FileNotFoundError as exc:
        raise _Problem(k_code_file_missing, "文件不存在", str_rel) from exc
    except OSError as exc:
        raise _Problem(k_code_file_unreadable, f"无法 stat 文件: {exc}", str_rel) from exc
    if stat.S_ISLNK(st_info.st_mode):
        raise _Problem(k_code_path_unsafe, "目标文件是符号链接，拒绝跟随", str_rel)
    if not stat.S_ISREG(st_info.st_mode):
        raise _Problem(k_code_path_unsafe, "目标不是常规文件", str_rel)
    return path_file


def _sha256_bytes(by_data: bytes) -> str:
    return hashlib.sha256(by_data).hexdigest()


def _hash_and_size(path_file: Path) -> Tuple[int, str]:
    h_hash = hashlib.sha256()
    n_size = 0
    with path_file.open("rb") as h_in:
        for by_chunk in iter(lambda: h_in.read(1 << 20), b""):
            n_size += len(by_chunk)
            h_hash.update(by_chunk)
    return n_size, h_hash.hexdigest()


def _pretty_bytes(js_value) -> bytes:
    return (json.dumps(js_value, indent=2, sort_keys=True, ensure_ascii=False)
            + "\n").encode("utf-8")


def _reject_duplicate_keys(v_pairs):
    map_out = {}
    for str_key, js_value in v_pairs:
        if str_key in map_out:
            raise ValueError("重复键: " + str_key)
        map_out[str_key] = js_value
    return map_out


def _reject_constant(str_value: str):
    raise ValueError("非有限 JSON 数值: " + str_value)


def _check_json_values(js_value, str_what: str) -> None:
    v_stack: List[object] = [js_value]
    while v_stack:
        js_item = v_stack.pop()
        if isinstance(js_item, dict):
            for str_key, js_child in js_item.items():
                if not isinstance(str_key, str):
                    raise _Problem(k_code_invalid_facts, f"{str_what} 含非字符串对象键")
                try:
                    str_key.encode("utf-8")
                except UnicodeEncodeError as exc:
                    raise _Problem(k_code_invalid_facts,
                                   f"{str_what} 含非法 Unicode 键") from exc
                v_stack.append(js_child)
        elif isinstance(js_item, list):
            v_stack.extend(js_item)
        elif isinstance(js_item, str):
            try:
                js_item.encode("utf-8")
            except UnicodeEncodeError as exc:
                raise _Problem(k_code_invalid_facts,
                               f"{str_what} 含非法 Unicode 字符串") from exc
        elif isinstance(js_item, float):
            if js_item != js_item or js_item in (float("inf"), float("-inf")):
                raise _Problem(k_code_invalid_facts, f"{str_what} 含非有限数值")
        elif isinstance(js_item, int) and not isinstance(js_item, bool):
            if abs(js_item) > 2 ** 53 - 1:
                raise _Problem(k_code_invalid_facts,
                               f"{str_what} 含超出 ±(2^53−1) 的整数")


def _parse_json_bytes(by_data: bytes, str_what: str,
                      str_code: str = k_code_invalid_facts):
    try:
        str_text = by_data.decode("utf-8")
    except UnicodeDecodeError as exc:
        raise _Problem(str_code, f"{str_what} 不是合法 UTF-8: {exc}") from exc
    try:
        js_value = json.loads(str_text, object_pairs_hook=_reject_duplicate_keys,
                              parse_constant=_reject_constant)
    except (ValueError, RecursionError) as exc:
        raise _Problem(str_code, f"{str_what} 不是合法 JSON: {exc}") from exc
    _check_json_values(js_value, str_what)
    return js_value


def _read_bounded(path_file: Path, n_max_bytes: int, str_what: str,
                  str_code: str = k_code_file_unreadable) -> bytes:
    try:
        with path_file.open("rb") as h_in:
            by_data = h_in.read(n_max_bytes + 1)
    except OSError as exc:
        raise _Problem(str_code, f"无法读取{str_what}: {exc}", str(path_file)) from exc
    if len(by_data) > n_max_bytes:
        raise _Problem(k_code_file_too_large,
                       f"{str_what} 超过 {n_max_bytes} 字节上限", str(path_file))
    return by_data


def _is_business_id(opt_value) -> bool:
    if not isinstance(opt_value, str) or opt_value == "":
        return False
    if len(opt_value.encode("utf-8", errors="replace")) > k_max_business_id_bytes:
        return False
    return _re_control_char.search(opt_value) is None


def _require_business_id(opt_value, str_what: str, str_code: str = k_code_invalid_facts) -> str:
    if not _is_business_id(opt_value):
        raise _Problem(str_code,
                       f"{str_what} 必须是 1..{k_max_business_id_bytes} 字节、无控制字符的字符串")
    return opt_value


def _is_timestamp(opt_value) -> bool:
    if not isinstance(opt_value, str) or _re_time_rfc3339.fullmatch(opt_value) is None:
        return False
    str_parse = opt_value[:-1] + "+00:00" if opt_value.endswith("Z") else opt_value
    try:
        datetime.fromisoformat(str_parse)
    except ValueError:
        return False
    return True


def _require_timestamp(opt_value, str_what: str,
                       str_code: str = k_code_invalid_manifest) -> str:
    if not _is_timestamp(opt_value):
        raise _Problem(str_code, f"{str_what} 不是 RFC 3339 带时区时间戳: {opt_value!r}")
    return opt_value


def _timestamp_moment(opt_value: str) -> datetime:
    str_parse = opt_value[:-1] + "+00:00" if opt_value.endswith("Z") else opt_value
    return datetime.fromisoformat(str_parse)


def _require_evidence_text(opt_value, str_what: str,
                           str_code: str = k_code_invalid_manifest) -> str:
    """引擎接受的非空有界字符串（instruction 等自由文本，不含控制字符）。"""

    if not isinstance(opt_value, str) or opt_value == "":
        raise _Problem(str_code, f"{str_what} 必须是非空字符串")
    try:
        n_size = len(opt_value.encode("utf-8"))
    except UnicodeEncodeError as exc:
        raise _Problem(str_code, f"{str_what} 含非法 Unicode") from exc
    if n_size > k_max_evidence_string_bytes:
        raise _Problem(str_code,
                       f"{str_what} 超过 {k_max_evidence_string_bytes} 字节上限")
    if _re_control_char.search(opt_value) is not None:
        raise _Problem(str_code, f"{str_what} 含控制字符")
    return opt_value


def _require_transfer_id(opt_value, str_what: str,
                         str_code: str = k_code_invalid_reference) -> str:
    if not isinstance(opt_value, str) or _re_transfer_id.fullmatch(opt_value) is None:
        raise _Problem(str_code,
                       f"{str_what} 必须匹配 ^[A-Za-z0-9][A-Za-z0-9_-]{{0,63}}$: {opt_value!r}")
    return opt_value


def _require_sha(opt_value, str_what: str) -> str:
    if not isinstance(opt_value, str) or _re_sha256.fullmatch(opt_value) is None:
        raise _Problem(k_code_invalid_reference,
                       f"{str_what} 必须是 64 位小写十六进制 SHA-256")
    return opt_value


def _require_ref(opt_value, str_id_key: str, str_what: str) -> dict:
    if not isinstance(opt_value, dict) or set(opt_value) != {str_id_key, "revision", "sha256"}:
        raise _Problem(k_code_invalid_reference,
                       f"{str_what} 必须恰好包含 {str_id_key}/revision/sha256")
    str_id = _require_business_id(opt_value[str_id_key], f"{str_what}.{str_id_key}",
                                  k_code_invalid_reference)
    n_revision = opt_value["revision"]
    if isinstance(n_revision, bool) or not isinstance(n_revision, int) or n_revision < 1:
        raise _Problem(k_code_invalid_reference, f"{str_what}.revision 必须是正整数")
    str_sha = _require_sha(opt_value["sha256"], f"{str_what}.sha256")
    return {str_id_key: str_id, "revision": n_revision, "sha256": str_sha}


def _new_report() -> dict:
    return {"valid": False, "kind": k_kind, "transfer_id": None, "manifest_sha256": None,
            "files_checked": 0, "episodes_checked": 0, "issues": []}


def _add_issue(js_report: dict, str_code: str, str_message: str,
               opt_path: Optional[str] = None) -> None:
    str_path = opt_path if isinstance(opt_path, str) and _path_problem(opt_path) is None else None
    js_report["issues"].append({"code": str_code, "path": str_path, "message": str_message})


# ---------------------------------------------------------------------------
# facts / manifest 结构
# ---------------------------------------------------------------------------

def _normalize_facts(js_facts: dict) -> Tuple[List[dict], List[dict]]:
    """把操作者 facts 归一成 episode 选择与执行事件；不做文件复制。"""

    if not isinstance(js_facts, dict):
        raise _Problem(k_code_invalid_facts, "facts 必须是 JSON 对象")
    if js_facts.get("schema_version") != k_schema_version:
        raise _Problem(k_code_invalid_facts, "facts.schema_version 必须为 1")
    v_raw_episodes = js_facts.get("episodes")
    if not isinstance(v_raw_episodes, list) or len(v_raw_episodes) > k_max_episodes:
        raise _Problem(k_code_invalid_facts,
                       f"facts.episodes 必须是不超过 {k_max_episodes} 项的数组")
    v_episodes = []
    set_ids = set()
    set_selected = set()
    for js_raw in v_raw_episodes:
        if not isinstance(js_raw, dict):
            raise _Problem(k_code_invalid_facts, "facts.episodes 条目必须是对象")
        str_id = _require_business_id(js_raw.get("episode_id"), "episode_id")
        if str_id in set_ids:
            raise _Problem(k_code_duplicate_record, "episode_id 重复", str_id)
        set_ids.add(str_id)
        str_status = js_raw.get("recording_status")
        if str_status not in k_allowed_recording:
            raise _Problem(k_code_invalid_facts,
                           "recording_status 必须是 saved 或 not_saved", str_id)
        map_fields = {}
        for str_key in ("raw_path", "provenance_path", "control_path", "attempt_path"):
            opt_value = js_raw.get(str_key)
            if opt_value is None:
                map_fields[str_key] = None
                continue
            str_problem = _path_problem(opt_value)
            if str_problem is not None:
                raise _Problem(k_code_path_unsafe,
                               f"{str_key} 路径不合法: {str_problem}",
                               opt_value if isinstance(opt_value, str) else None)
            if opt_value in (k_manifest_name, k_checksums_name):
                raise _Problem(k_code_path_unsafe,
                               f"{str_key} 不得占用 {opt_value}", opt_value)
            map_fields[str_key] = opt_value
        # 每个 episode 都必须有 attempt 描述；否则 return 包只能静默丢弃该条记录。
        if map_fields["attempt_path"] is None:
            raise _Problem(k_code_invalid_facts,
                           "每个 episode 必须显式选择 attempt_path（不得静默丢弃）",
                           str_id)
        if str_status == "saved":
            for str_key in ("raw_path", "provenance_path", "control_path"):
                if map_fields[str_key] is None:
                    raise _Problem(k_code_invalid_facts,
                                   f"saved episode 必须显式选择 {str_key}", str_id)
            str_suffix = Path(map_fields["raw_path"]).suffix.lower()
            if str_suffix not in (".hdf5", ".h5"):
                raise _Problem(k_code_invalid_facts,
                               "raw_path 必须是 .hdf5 或 .h5 文件", map_fields["raw_path"])
        elif map_fields["raw_path"] is not None:
            raise _Problem(k_code_invalid_facts,
                           "not_saved episode 不得声明 raw_path（绝不能伪造原始文件）",
                           map_fields["raw_path"])
        for str_key in ("raw_path", "provenance_path", "control_path", "attempt_path"):
            str_rel = map_fields[str_key]
            if str_rel is None:
                continue
            if str_rel in set_selected:
                raise _Problem(k_code_duplicate_path,
                               "同一文件被多个 episode/角色重复选择", str_rel)
            set_selected.add(str_rel)
        v_episodes.append({"episode_id": str_id, "recording_status": str_status,
                           **map_fields})
    if len(set_selected) > k_max_files:
        raise _Problem(k_code_invalid_facts, f"选择文件超过 {k_max_files} 个上限")
    _check_path_set(list(set_selected), "facts selected files")

    v_raw_events = js_facts.get("execution_events") or []
    if not isinstance(v_raw_events, list) or len(v_raw_events) > k_max_events:
        raise _Problem(k_code_invalid_event, "facts.execution_events 必须是有界数组")
    return v_episodes, v_raw_events


def _normalize_event_local(js_event, js_order_ref: dict) -> dict:
    """把 collection 的事件校验错误转成本模块的包装类型，避免越出 CLI 捕获边界。"""

    try:
        return collection.normalize_execution_event(js_event, js_order_ref)
    except collection._Problem as exc:  # noqa: SLF001 - 同包协作，保留稳定错误码
        raise _Problem(exc.code, exc.message, exc.path) from exc


def _normalize_facts_events(v_raw_events, js_order_ref: dict) -> List[dict]:
    v_events = []
    set_records = set()
    map_seq = {}
    for js_event in v_raw_events:
        if isinstance(js_event, dict) and "schema_version" in js_event and \
                js_event["schema_version"] != k_schema_version:
            raise _Problem(k_code_invalid_event, "执行事件 schema_version 必须为 1")
        js_norm = _normalize_event_local(js_event, js_order_ref)
        str_record = js_norm["record_id"]
        if str_record in set_records:
            raise _Problem(k_code_duplicate_record, "执行事件 record_id 重复", str_record)
        set_records.add(str_record)
        if js_norm["event_seq"] in map_seq:
            raise _Problem(k_code_duplicate_record,
                           "同一执行单的 event_seq 重复", str_record)
        map_seq[js_norm["event_seq"]] = str_record
        v_events.append(js_norm)
    v_events.sort(key=lambda js_event: (js_event["event_seq"], js_event["record_id"]))
    return v_events


def _validate_episode_entries(js_manifest: dict, map_files: Dict[str, dict]) -> None:
    v_episodes = js_manifest.get("episodes")
    if not isinstance(v_episodes, list) or len(v_episodes) > k_max_episodes:
        raise _Problem(k_code_invalid_manifest,
                       f"manifest.episodes 必须是不超过 {k_max_episodes} 项的数组")
    set_ids = set()
    set_episode_paths = set()
    for js_episode in v_episodes:
        if not isinstance(js_episode, dict):
            raise _Problem(k_code_invalid_manifest, "episode 条目必须是对象")
        v_allowed = {"episode_id", "recording_status", "raw_path",
                     "provenance_path", "attempt_path"}
        if not set(js_episode).issubset(v_allowed):
            raise _Problem(k_code_invalid_manifest, "episode 条目含未知字段")
        str_id = _require_business_id(js_episode.get("episode_id"),
                                      "episode_id", k_code_invalid_manifest)
        if str_id in set_ids:
            raise _Problem(k_code_duplicate_record, "episode_id 重复", str_id)
        set_ids.add(str_id)
        str_status = js_episode.get("recording_status")
        if str_status not in k_allowed_recording:
            raise _Problem(k_code_invalid_manifest,
                           "recording_status 必须是 saved/not_saved", str_id)
        for str_key in ("raw_path", "provenance_path", "attempt_path"):
            opt_path = js_episode.get(str_key)
            if opt_path is None:
                continue
            if not isinstance(opt_path, str) or opt_path not in map_files:
                raise _Problem(k_code_invalid_manifest,
                               f"episode.{str_key} 未在 manifest.files 声明",
                               opt_path if isinstance(opt_path, str) else None)
            if opt_path in set_episode_paths:
                raise _Problem(k_code_duplicate_path,
                               "多个 episode 重复选择同一文件", opt_path)
            set_episode_paths.add(opt_path)
        if js_episode.get("attempt_path") is None:
            raise _Problem(k_code_invalid_manifest,
                           "每个 episode 必须声明 attempt_path（不得静默丢弃）", str_id)
        if str_status == "saved":
            if js_episode.get("raw_path") is None or js_episode.get("provenance_path") is None:
                raise _Problem(k_code_invalid_manifest,
                               "saved episode 必须声明 raw_path/provenance_path", str_id)
        elif js_episode.get("raw_path") is not None:
            raise _Problem(k_code_invalid_manifest,
                           "not_saved episode 不得声明 raw_path", str_id)


def _validate_manifest(js_manifest: dict) -> Dict[str, dict]:
    if not isinstance(js_manifest, dict):
        raise _Problem(k_code_invalid_manifest, "manifest.json 必须是 JSON 对象")
    v_keys = {"kind", "schema_version", "transfer_id", "created_at",
              "outbound_transfer_id", "collection_task_ref", "execution_order_ref",
              "files", "episodes", "execution_events"}
    if set(js_manifest) != v_keys:
        raise _Problem(k_code_invalid_manifest,
                       "manifest.json 字段不符合固定契约（不接受凭据或扩展字段）")
    if js_manifest.get("kind") != k_kind:
        raise _Problem(k_code_invalid_manifest, f"manifest.kind 必须是 {k_kind!r}")
    if js_manifest.get("schema_version") != k_schema_version:
        raise _Problem(k_code_invalid_manifest, "manifest.schema_version 必须为 1")
    _require_transfer_id(js_manifest.get("transfer_id"), "manifest.transfer_id")
    _require_timestamp(js_manifest.get("created_at"), "manifest.created_at")
    _require_transfer_id(js_manifest.get("outbound_transfer_id"),
                         "manifest.outbound_transfer_id")
    _require_ref(js_manifest.get("collection_task_ref"), "collection_task_id",
                 "manifest.collection_task_ref")
    _require_ref(js_manifest.get("execution_order_ref"), "execution_order_id",
                 "manifest.execution_order_ref")

    v_files = js_manifest.get("files")
    if not isinstance(v_files, list) or len(v_files) > k_max_files:
        raise _Problem(k_code_invalid_manifest,
                       f"manifest.files 必须是不超过 {k_max_files} 项的数组")
    map_files: Dict[str, dict] = {}
    v_paths = []
    for js_entry in v_files:
        if not isinstance(js_entry, dict) or set(js_entry) != {"path", "size_bytes", "sha256"}:
            raise _Problem(k_code_invalid_manifest,
                           "manifest.files 条目必须恰好包含 path/size_bytes/sha256")
        str_rel = js_entry["path"]
        str_problem = _path_problem(str_rel)
        if str_problem is not None:
            raise _Problem(k_code_path_unsafe,
                           f"manifest.files 路径不合法: {str_problem}",
                           str_rel if isinstance(str_rel, str) else None)
        if str_rel in (k_manifest_name, k_checksums_name):
            raise _Problem(k_code_invalid_manifest,
                           f"manifest.files 不得包含 {str_rel}", str_rel)
        n_size = js_entry["size_bytes"]
        if isinstance(n_size, bool) or not isinstance(n_size, int) or n_size < 0:
            raise _Problem(k_code_invalid_manifest,
                           "manifest.files.size_bytes 必须是非负整数", str_rel)
        _require_sha(js_entry["sha256"], f"{str_rel}.sha256")
        if str_rel in map_files:
            raise _Problem(k_code_duplicate_path, "manifest.files 重复声明同一路径", str_rel)
        map_files[str_rel] = {"path": str_rel, "size_bytes": n_size,
                              "sha256": js_entry["sha256"]}
        v_paths.append(str_rel)
    _check_path_set(v_paths + [k_manifest_name, k_checksums_name], "manifest.files")
    _validate_episode_entries(js_manifest, map_files)

    v_events = js_manifest.get("execution_events")
    if not isinstance(v_events, list) or len(v_events) > k_max_events:
        raise _Problem(k_code_invalid_manifest, "manifest.execution_events 必须是有界数组")
    set_records = set()
    map_seq = {}
    js_order_ref = js_manifest["execution_order_ref"]
    for js_event in v_events:
        js_norm = _normalize_event_local(js_event, js_order_ref)
        # manifest 事件必须是固定字段投影，不接受额外字段（包括 signed/认证声明）；
        # cancel_request_id 只在 cancel_received 上允许，且 legacy 缺失时不得补造。
        v_event_keys = {"record_id", "producer", "event_seq", "event_type",
                        "occurred_at", "operator_id", "robot_id",
                        "execution_order_ref"}
        v_allowed = set(v_event_keys)
        if js_norm["event_type"] == "cancel_received":
            v_allowed.add("cancel_request_id")
        if js_norm["event_type"] == "reported_done":
            v_allowed |= {"reported_attempt_count", "reported_saved_count",
                          "coverage", "attempt_ids", "supersedes_report_id"}
        if not (v_event_keys.issubset(set(js_event)) and
                set(js_event).issubset(v_allowed)):
            raise _Problem(k_code_invalid_event, "manifest 执行事件字段不符合固定契约")
        str_record = js_norm["record_id"]
        if str_record in set_records:
            raise _Problem(k_code_duplicate_record, "execution_events record_id 重复",
                           str_record)
        set_records.add(str_record)
        if js_norm["event_seq"] in map_seq:
            raise _Problem(k_code_duplicate_record, "同一执行单的 event_seq 重复",
                           str_record)
        map_seq[js_norm["event_seq"]] = str_record
    return map_files


# ---------------------------------------------------------------------------
# 内容语义：provenance / control / raw canonical source / attempt 描述
# ---------------------------------------------------------------------------

def _read_doc(path_root: Path, str_rel: str, str_what: str,
              n_max_bytes: int = k_max_small_file_bytes):
    return _parse_json_bytes(_read_bounded(_resolve_source_file(path_root, str_rel),
                                           n_max_bytes, str_what),
                             str_what, k_code_invalid_manifest)


def _validate_episode_semantics(path_root: Path, js_episode: dict,
                                map_files: Dict[str, dict],
                                js_task_ref: dict, js_order_ref: dict,
                                opt_binding: Optional[dict] = None) -> set:
    """核验单个 episode 的 raw/provenance/control/attempt 关系；返回被引用文件集合。

    ``opt_binding`` 是 pack 时从 outbound 任务/执行单读到的实际绑定
    （task_id/scene_id/instruction/operator_id/robot_id）。它只在 pack 阶段可用，
    用于阻止把不属于该执行单的物理采集包上传。
    """

    str_id = js_episode["episode_id"]
    set_refs = set()
    str_status = js_episode["recording_status"]
    str_raw = js_episode.get("raw_path")
    str_prov = js_episode.get("provenance_path")
    str_attempt = js_episode.get("attempt_path")
    if str_raw is not None:
        set_refs.add(str_raw)
    if str_prov is not None:
        set_refs.add(str_prov)
    if str_attempt is None:
        raise _Problem(k_code_invalid_manifest,
                       "episode 缺少 attempt_path（拒绝静默丢弃）", str_id)
    set_refs.add(str_attempt)

    js_attempt = _read_doc(path_root, str_attempt, "attempt descriptor")
    if not isinstance(js_attempt, dict):
        raise _Problem(k_code_invalid_manifest,
                       "attempt 描述文件必须是 JSON 对象", str_attempt)
    if js_attempt.get("schema_version") != k_schema_version:
        raise _Problem(k_code_invalid_manifest,
                       "attempt 描述 schema_version 必须为 1", str_attempt)
    if js_attempt.get("episode_id") != str_id:
        raise _Problem(k_code_invalid_manifest,
                       "attempt.episode_id 与 episode 不一致", str_attempt)
    if js_attempt.get("recording_status") != str_status:
        raise _Problem(k_code_invalid_manifest,
                       "attempt.recording_status 与 episode 不一致", str_attempt)
    for str_key, js_expected in (("collection_task_ref", js_task_ref),
                                 ("execution_order_ref", js_order_ref)):
        if str_key not in js_attempt:
            raise _Problem(k_code_invalid_reference,
                           f"attempt 缺少 {str_key}，不能按目录猜测归属", str_attempt)
        js_declared = _require_ref(js_attempt[str_key],
                                   "collection_task_id" if str_key == "collection_task_ref"
                                   else "execution_order_id",
                                   f"attempt.{str_key}")
        if js_declared != js_expected:
            raise _Problem(k_code_invalid_reference,
                           f"attempt.{str_key} 与已核验签发要求不一致", str_attempt)
    # 引擎要求描述文件自带身份三元组；缺失时不能依赖目录/清单补猜。
    for str_key in ("task_id", "scene_id", "collection_batch_id"):
        _require_business_id(js_attempt.get(str_key), f"attempt.{str_key}",
                             k_code_invalid_manifest)

    if str_status == "not_saved":
        # 未保存尝试没有 provenance，描述文件就是实际事实来源；引擎要求这些字段齐全。
        _require_business_id(js_attempt.get("operator_id"), "attempt.operator_id",
                             k_code_invalid_manifest)
        _require_business_id(js_attempt.get("robot_id"), "attempt.robot_id",
                             k_code_invalid_manifest)
        _require_evidence_text(js_attempt.get("instruction"), "attempt.instruction")
        _require_timestamp(js_attempt.get("started_at"), "attempt.started_at")
        if opt_binding:
            for str_key in ("task_id", "scene_id", "operator_id", "robot_id",
                            "instruction"):
                str_expected = opt_binding.get(str_key)
                if str_expected is not None and js_attempt[str_key] != str_expected:
                    raise _Problem(
                        k_code_invalid_manifest,
                        f"attempt.{str_key} 与已核验执行单/任务绑定不一致",
                        str_attempt)
        return set_refs

    # saved：实际 raw 文件的 SHA 是规范 source_group_id。
    str_raw_sha = map_files[str_raw]["sha256"]
    if str_prov is None:
        raise _Problem(k_code_invalid_manifest, "saved episode 缺少 provenance_path", str_id)
    js_prov = _read_doc(path_root, str_prov, "provenance")
    if not isinstance(js_prov, dict):
        raise _Problem(k_code_invalid_manifest, "provenance 必须是 JSON 对象", str_prov)
    if js_prov.get("schema_version") != k_schema_version:
        raise _Problem(k_code_invalid_manifest, "provenance.schema_version 必须为 1",
                       str_prov)
    if js_prov.get("episode_id") != str_id:
        raise _Problem(k_code_invalid_manifest, "provenance.episode_id 与 episode 不一致",
                       str_prov)
    if js_prov.get("recording_status") != "saved":
        raise _Problem(k_code_invalid_manifest,
                       "saved episode 的 provenance.recording_status 必须为 saved", str_prov)
    if js_prov.get("source_group_id") != str_raw_sha:
        raise _Problem(k_code_invalid_manifest,
                       "provenance.source_group_id 必须等于实际 raw HDF5 的 SHA-256",
                       str_prov)
    # provenance 的实际身份/人员/设备/指令必须齐全；不允许用描述文件或目录伪造。
    map_prov_binding = {
        "task_id": _require_business_id(
            js_prov.get("task_id"), "provenance.task_id", k_code_invalid_manifest),
        "scene_id": _require_business_id(
            js_prov.get("scene_id"), "provenance.scene_id", k_code_invalid_manifest),
        "collection_batch_id": _require_business_id(
            js_prov.get("collection_batch_id"), "provenance.collection_batch_id",
            k_code_invalid_manifest),
        "operator_id": _require_business_id(
            js_prov.get("operator_id"), "provenance.operator_id",
            k_code_invalid_manifest),
        "robot_id": _require_business_id(
            js_prov.get("robot_id"), "provenance.robot_id", k_code_invalid_manifest),
        "instruction": _require_evidence_text(
            js_prov.get("instruction"), "provenance.instruction"),
        "started_at": _require_timestamp(
            js_prov.get("started_at"), "provenance.started_at"),
    }
    for str_key in ("task_id", "scene_id", "collection_batch_id"):
        if js_attempt[str_key] != map_prov_binding[str_key]:
            raise _Problem(k_code_invalid_manifest,
                           f"attempt.{str_key} 与实际 provenance 不一致", str_attempt)
    for str_key in ("operator_id", "robot_id", "instruction"):
        opt_value = js_attempt.get(str_key)
        if opt_value is None or opt_value == "":
            continue
        str_value = (_require_evidence_text(opt_value, f"attempt.{str_key}")
                     if str_key == "instruction"
                     else _require_business_id(opt_value, f"attempt.{str_key}",
                                               k_code_invalid_manifest))
        if str_value != map_prov_binding[str_key]:
            raise _Problem(k_code_invalid_manifest,
                           f"attempt.{str_key} 与实际 provenance 不一致", str_attempt)
    opt_descriptor_started = js_attempt.get("started_at")
    if opt_descriptor_started not in (None, ""):
        _require_timestamp(opt_descriptor_started, "attempt.started_at",
                           k_code_invalid_manifest)
        if _timestamp_moment(opt_descriptor_started) != \
                _timestamp_moment(map_prov_binding["started_at"]):
            raise _Problem(k_code_invalid_manifest,
                           "attempt.started_at 与实际 provenance 不一致", str_attempt)
    if opt_binding:
        for str_key in ("task_id", "scene_id", "operator_id", "robot_id",
                        "instruction"):
            str_expected = opt_binding.get(str_key)
            if str_expected is not None and map_prov_binding[str_key] != str_expected:
                raise _Problem(
                    k_code_invalid_manifest,
                    f"provenance.{str_key} 与已核验执行单/任务绑定不一致", str_prov)
    for str_key, js_expected in (("collection_task_ref", js_task_ref),
                                 ("execution_order_ref", js_order_ref)):
        js_declared = _require_ref(js_prov.get(str_key),
                                   "collection_task_id" if str_key == "collection_task_ref"
                                   else "execution_order_id",
                                   f"provenance.{str_key}")
        if js_declared != js_expected:
            raise _Problem(k_code_invalid_reference,
                           f"provenance.{str_key} 与已核验签发要求不一致", str_prov)
    js_control = js_prov.get("control")
    if not isinstance(js_control, dict):
        raise _Problem(k_code_invalid_manifest,
                       "saved provenance 缺少 control 证据块", str_prov)
    js_control_ref = js_control.get("evidence_ref")
    if not isinstance(js_control_ref, dict):
        raise _Problem(k_code_invalid_manifest,
                       "provenance.control.evidence_ref 缺失", str_prov)
    str_control = js_control_ref.get("path")
    if not isinstance(str_control, str) or _path_problem(str_control) is not None:
        raise _Problem(k_code_invalid_manifest,
                       "control.evidence_ref.path 非法", str_prov)
    if str_control not in map_files:
        raise _Problem(k_code_invalid_manifest,
                       "control.evidence_ref 指向的文件未在 manifest.files 声明",
                       str_control)
    if js_control_ref.get("sha256") != map_files[str_control]["sha256"]:
        raise _Problem(k_code_hash_mismatch,
                       "control.evidence_ref.sha256 与实际选择文件不一致", str_control)
    if "size_bytes" in js_control_ref and \
            js_control_ref["size_bytes"] != map_files[str_control]["size_bytes"]:
        raise _Problem(k_code_size_mismatch,
                       "control.evidence_ref.size_bytes 与实际选择文件不一致", str_control)
    set_refs.add(str_control)

    if js_attempt.get("source_group_id") != str_raw_sha:
        raise _Problem(k_code_invalid_manifest,
                       "attempt.source_group_id 必须等于实际 raw HDF5 的 SHA-256",
                       str_attempt)
    return set_refs


def _validate_semantics(path_root: Path, js_manifest: dict,
                        map_files: Dict[str, dict],
                        opt_binding: Optional[dict] = None) -> None:
    set_referenced = set()
    for js_episode in js_manifest["episodes"]:
        set_referenced.update(_validate_episode_semantics(
            path_root, js_episode, map_files, js_manifest["collection_task_ref"],
            js_manifest["execution_order_ref"], opt_binding))
    set_declared = set(map_files)
    if set_referenced != set_declared:
        v_unknown = sorted(set_declared - set_referenced)
        v_missing = sorted(set_referenced - set_declared)
        raise _Problem(k_code_invalid_manifest,
                       f"manifest.files 与 episode 实际引用不一致：未引用 {v_unknown[:5]}，"
                       f"缺声明 {v_missing[:5]}")


# ---------------------------------------------------------------------------
# 目录核验
# ---------------------------------------------------------------------------

def _parse_checksums(str_text: str) -> Dict[str, str]:
    map_out: Dict[str, str] = {}
    for str_line in str_text.split("\n"):
        str_line = str_line.rstrip("\r")
        if str_line == "":
            continue
        if len(str_line) < 67 or str_line[64:66] != "  ":
            raise _Problem(k_code_invalid_checksums,
                           "校验行必须是 <64位小写十六进制><两个空格><相对路径>")
        str_sha = str_line[:64]
        str_rel = str_line[66:]
        if _re_sha256.fullmatch(str_sha) is None:
            raise _Problem(k_code_invalid_checksums,
                           "校验行的摘要不是 64 位小写十六进制（大小写敏感）")
        if _path_problem(str_rel) is not None:
            raise _Problem(k_code_path_unsafe, "校验文件含非法路径")
        if str_rel in map_out:
            raise _Problem(k_code_duplicate_path, "校验文件重复列出同一路径", str_rel)
        map_out[str_rel] = str_sha
    return map_out


def _walk_entries(path_root: Path, js_report: dict) -> set:
    set_files = set()
    v_stack = [("", path_root)]
    while v_stack:
        str_rel_dir, path_dir = v_stack.pop()
        try:
            with os.scandir(path_dir) as it_entries:
                v_children = list(it_entries)
        except OSError as exc:
            _add_issue(js_report, k_code_file_unreadable, f"无法列目录: {exc}",
                       str_rel_dir or None)
            continue
        for obj_entry in v_children:
            str_rel = f"{str_rel_dir}/{obj_entry.name}" if str_rel_dir else obj_entry.name
            try:
                st_info = os.stat(obj_entry.path, follow_symlinks=False)
            except OSError as exc:
                _add_issue(js_report, k_code_file_unreadable, f"无法 stat 条目: {exc}",
                           str_rel)
                continue
            if stat.S_ISLNK(st_info.st_mode):
                _add_issue(js_report, k_code_path_unsafe,
                           "目录含符号链接，拒绝跟随", str_rel)
            elif stat.S_ISDIR(st_info.st_mode):
                v_stack.append((str_rel, Path(obj_entry.path)))
            elif stat.S_ISREG(st_info.st_mode):
                set_files.add(str_rel)
            else:
                _add_issue(js_report, k_code_path_unsafe,
                           "目录含特殊文件，拒绝接收", str_rel)
    return set_files


def _load_outbound_binding(path_outbound: Path) -> dict:
    """读取 outbound 任务/执行单里的实际绑定字段；缺字段时不猜测。"""

    map_out = {}
    try:
        js_task = _parse_json_bytes(
            _read_bounded(path_outbound / collection.k_task_path,
                          k_max_small_file_bytes, "outbound task"),
            "outbound task", k_code_invalid_reference)
        js_order = _parse_json_bytes(
            _read_bounded(path_outbound / collection.k_order_path,
                          k_max_small_file_bytes, "outbound order"),
            "outbound order", k_code_invalid_reference)
    except _Problem as exc:
        raise _Problem(k_code_invalid_reference,
                       f"无法读取 outbound 实际绑定: {exc.message}",
                       exc.path) from exc
    for str_key in ("task_id", "scene_id", "instruction"):
        if isinstance(js_task, dict) and isinstance(js_task.get(str_key), str) \
                and js_task[str_key] != "":
            map_out[str_key] = js_task[str_key]
    for str_key in ("operator_id", "robot_id"):
        if isinstance(js_order, dict) and isinstance(js_order.get(str_key), str) \
                and js_order[str_key] != "":
            map_out[str_key] = js_order[str_key]
    return map_out


def verify_capture_directory(path_root: Path,
                             opt_binding: Optional[dict] = None) -> dict:
    """只读核验整个便携采集目录；失败返回 issues，不抛材料异常。"""

    path_root = Path(path_root)
    js_report = _new_report()
    if path_root.is_symlink() or not path_root.is_dir():
        _add_issue(js_report, k_code_path_unsafe, "采集目录不存在或是符号链接")
        return js_report
    path_manifest = path_root / k_manifest_name
    try:
        st_info = os.stat(path_manifest, follow_symlinks=False)
        if stat.S_ISLNK(st_info.st_mode) or not stat.S_ISREG(st_info.st_mode):
            raise _Problem(k_code_path_unsafe, "manifest.json 不是常规文件")
        by_manifest = _read_bounded(path_manifest, k_max_manifest_bytes, "manifest.json")
        js_manifest = _parse_json_bytes(by_manifest, "manifest.json",
                                        k_code_invalid_manifest)
        map_files = _validate_manifest(js_manifest)
    except FileNotFoundError:
        _add_issue(js_report, k_code_file_missing,
                   "采集目录缺少 manifest.json", k_manifest_name)
        return js_report
    except _Problem as exc:
        _add_issue(js_report, exc.code, exc.message, exc.path or k_manifest_name)
        return js_report

    js_report["transfer_id"] = js_manifest["transfer_id"]
    js_report["manifest_sha256"] = _sha256_bytes(by_manifest)
    js_report["episodes_checked"] = len(js_manifest["episodes"])

    path_checksums = path_root / k_checksums_name
    try:
        st_info = os.stat(path_checksums, follow_symlinks=False)
        if stat.S_ISLNK(st_info.st_mode) or not stat.S_ISREG(st_info.st_mode):
            raise _Problem(k_code_path_unsafe, "checksums.sha256 不是常规文件")
        map_checks = _parse_checksums(
            _read_bounded(path_checksums, k_max_manifest_bytes,
                          "checksums.sha256", k_code_invalid_checksums).decode("utf-8"))
    except UnicodeDecodeError as exc:
        _add_issue(js_report, k_code_invalid_checksums,
                   f"checksums.sha256 不是合法 UTF-8: {exc}", k_checksums_name)
        return js_report
    except FileNotFoundError:
        _add_issue(js_report, k_code_file_missing,
                   "采集目录缺少 checksums.sha256", k_checksums_name)
        return js_report
    except _Problem as exc:
        _add_issue(js_report, exc.code, exc.message, exc.path or k_checksums_name)
        return js_report

    set_expected = set(map_files) | {k_manifest_name}
    if set(map_checks) != set_expected:
        _add_issue(js_report, k_code_invalid_checksums,
                   "checksums 覆盖集合与 manifest 声明不一致")
    if map_checks.get(k_manifest_name) != _sha256_bytes(by_manifest):
        _add_issue(js_report, k_code_hash_mismatch,
                   "manifest.json 实际摘要与 checksums 不一致", k_manifest_name)

    set_verified = set()
    for str_rel, js_entry in map_files.items():
        try:
            if map_checks.get(str_rel) != js_entry["sha256"]:
                raise _Problem(k_code_hash_mismatch,
                               "checksums 对文件的摘要与清单不一致", str_rel)
            path_file = _resolve_source_file(path_root, str_rel)
            try:
                n_size, str_sha = _hash_and_size(path_file)
            except OSError as exc:
                raise _Problem(k_code_file_unreadable,
                               f"无法读取文件: {exc}", str_rel) from exc
            if n_size != js_entry["size_bytes"]:
                raise _Problem(k_code_size_mismatch,
                               f"文件为 {n_size} 字节，清单声明 "
                               f"{js_entry['size_bytes']} 字节", str_rel)
            if str_sha != js_entry["sha256"]:
                raise _Problem(k_code_hash_mismatch,
                               "文件摘要与清单声明不一致", str_rel)
        except _Problem as exc:
            _add_issue(js_report, exc.code, exc.message, str_rel)
            continue
        set_verified.add(str_rel)
    js_report["files_checked"] = len(set_verified)

    if len(set_verified) == len(map_files):
        try:
            _validate_semantics(path_root, js_manifest, map_files, opt_binding)
        except _Problem as exc:
            _add_issue(js_report, exc.code, exc.message, exc.path)
    else:
        _add_issue(js_report, k_code_file_missing,
                   "存在未通过字节核验的文件，跳过语义核验")

    set_actual = _walk_entries(path_root, js_report)
    for str_rel in sorted(set_actual - (set(map_files) | {k_manifest_name,
                                                          k_checksums_name})):
        _add_issue(js_report, k_code_unlisted_file,
                   "采集目录含清单未声明的文件", str_rel)
    js_report["valid"] = not js_report["issues"]
    return js_report


# ---------------------------------------------------------------------------
# pack-capture
# ---------------------------------------------------------------------------

def _copy_and_hash(path_src: Path, path_dst: Path,
                   n_max_bytes: Optional[int]) -> Tuple[int, str]:
    try:
        st_before = os.stat(path_src, follow_symlinks=False)
    except OSError as exc:
        raise _Problem(k_code_file_unreadable, f"无法 stat 源文件: {exc}", str(path_src)) from exc
    if stat.S_ISLNK(st_before.st_mode) or not stat.S_ISREG(st_before.st_mode):
        raise _Problem(k_code_path_unsafe, "源文件必须是常规文件（拒绝符号链接）",
                       str(path_src))
    h_hash = hashlib.sha256()
    n_size = 0
    path_dst.parent.mkdir(parents=True, exist_ok=True)
    try:
        with path_src.open("rb") as h_in, path_dst.open("xb") as h_out:
            for by_chunk in iter(lambda: h_in.read(1 << 20), b""):
                n_size += len(by_chunk)
                if n_max_bytes is not None and n_size > n_max_bytes:
                    raise _Problem(k_code_file_too_large,
                                   f"{path_src} 超过 {n_max_bytes} 字节上限")
                h_hash.update(by_chunk)
                h_out.write(by_chunk)
        st_after = os.stat(path_src, follow_symlinks=False)
    except OSError as exc:
        raise _Problem(k_code_file_unreadable, f"复制源文件失败: {exc}",
                       str(path_src)) from exc
    if (st_before.st_size != st_after.st_size or
            st_before.st_mtime_ns != st_after.st_mtime_ns or
            n_size != st_before.st_size):
        raise _Problem(k_code_invalid_facts,
                       "源文件在打包期间发生变化，拒绝生成不稳定采集包", str(path_src))
    return n_size, h_hash.hexdigest()


def pack_capture(path_outbound: Path, path_facts: Path, path_source: Path,
                 path_output: Path, str_transfer_id: str,
                 str_created_at: str) -> dict:
    """核验 outbound、读取 facts、原子生成 credential-free 便携采集目录。"""

    js_report = _new_report()
    js_report["transfer_id"] = str_transfer_id
    try:
        _require_transfer_id(str_transfer_id, "transfer_id",
                             k_code_invalid_reference)
        _require_timestamp(str_created_at, "created_at", k_code_invalid_manifest)
        if _is_within(path_output, path_source) or _is_within(path_source, path_output):
            raise _Problem(k_code_invalid_facts,
                           "--output 不得与 --source 目录互相包含")
        if _is_within(path_output, path_outbound) or _is_within(path_outbound, path_output):
            raise _Problem(k_code_invalid_facts,
                           "--output 不得与 --outbound 目录互相包含")
        js_out_report = collection.verify_directory(path_outbound, "outbound")
        if not js_out_report["valid"]:
            for js_issue in js_out_report["issues"]:
                _add_issue(js_report, js_issue["code"], js_issue["message"],
                           js_issue["path"])
            raise _Problem(k_code_invalid_reference,
                           "platform outbound 未通过核验，拒绝打包")
        by_out_manifest = _read_bounded(path_outbound / k_manifest_name,
                                        k_max_manifest_bytes, "outbound manifest")
        js_out_manifest = _parse_json_bytes(by_out_manifest, "outbound manifest",
                                            k_code_invalid_manifest)
        js_task_ref = _require_ref(js_out_manifest.get("collection_task_ref"),
                                   "collection_task_id", "collection_task_ref")
        js_order_ref = _require_ref(js_out_manifest.get("execution_order_ref"),
                                    "execution_order_id", "execution_order_ref")
        str_outbound_transfer_id = _require_transfer_id(
            js_out_manifest.get("transfer_id"), "outbound_transfer_id",
            k_code_invalid_reference)
        js_binding = _load_outbound_binding(path_outbound)

        js_facts = _parse_json_bytes(
            _read_bounded(path_facts, k_max_facts_bytes, "facts"), "facts",
            k_code_invalid_facts)
        v_episodes, v_raw_events = _normalize_facts(js_facts)
        v_events = _normalize_facts_events(v_raw_events, js_order_ref)

        if os.path.lexists(path_output):
            raise _Problem(k_code_output_exists,
                           f"输出目录已存在，拒绝覆盖: {path_output}")

        path_tmp: Optional[Path] = None
        b_moved = False
        try:
            path_tmp = Path(tempfile.mkdtemp(prefix="." + path_output.name + ".tmp.",
                                             dir=str(path_output.parent)))
            map_sources: Dict[str, Path] = {}
            map_sizes: Dict[str, int] = {}
            map_shas: Dict[str, str] = {}
            for js_episode in v_episodes:
                for str_key in ("raw_path", "provenance_path", "control_path",
                                "attempt_path"):
                    str_rel = js_episode.get(str_key)
                    if str_rel is None or str_rel in map_sources:
                        continue
                    path_src = _resolve_source_file(path_source, str_rel)
                    n_max = (None if str_key == "raw_path"
                             else k_max_small_file_bytes)
                    n_size, str_sha = _copy_and_hash(
                        path_src, path_tmp.joinpath(*str_rel.split("/")), n_max)
                    map_sources[str_rel] = path_src
                    map_sizes[str_rel] = n_size
                    map_shas[str_rel] = str_sha

            v_file_entries = [
                {"path": str_rel, "size_bytes": map_sizes[str_rel],
                 "sha256": map_shas[str_rel]}
                for str_rel in sorted(map_sources)
            ]
            v_episode_entries = []
            for js_episode in sorted(v_episodes, key=lambda item: item["episode_id"]):
                js_entry = {"episode_id": js_episode["episode_id"],
                            "recording_status": js_episode["recording_status"]}
                for str_key in ("raw_path", "provenance_path", "attempt_path"):
                    if js_episode.get(str_key) is not None:
                        js_entry[str_key] = js_episode[str_key]
                v_episode_entries.append(js_entry)
            js_manifest = {
                "kind": k_kind,
                "schema_version": k_schema_version,
                "transfer_id": str_transfer_id,
                "created_at": str_created_at,
                "outbound_transfer_id": str_outbound_transfer_id,
                "collection_task_ref": js_task_ref,
                "execution_order_ref": js_order_ref,
                "files": v_file_entries,
                "episodes": v_episode_entries,
                "execution_events": v_events,
            }
            by_manifest = _pretty_bytes(js_manifest)
            map_checks = {js_entry["path"]: js_entry["sha256"]
                          for js_entry in v_file_entries}
            map_checks[k_manifest_name] = _sha256_bytes(by_manifest)
            by_checksums = ("\n".join(f"{map_checks[str_rel]}  {str_rel}"
                                      for str_rel in sorted(map_checks))
                            + "\n").encode("utf-8")
            (path_tmp / k_manifest_name).write_bytes(by_manifest)
            (path_tmp / k_checksums_name).write_bytes(by_checksums)
            js_self = verify_capture_directory(path_tmp, opt_binding=js_binding)
            if not js_self["valid"]:
                return js_self
            if os.path.lexists(path_output):
                raise _Problem(k_code_output_exists,
                               f"输出目录在打包期间被创建，拒绝覆盖: {path_output}")
            os.rename(str(path_tmp), str(path_output))
            b_moved = True
            js_self["output"] = str(path_output)
            return js_self
        finally:
            if path_tmp is not None and not b_moved:
                shutil.rmtree(path_tmp, ignore_errors=True)
    except _Problem as exc:
        if not js_report["issues"] or js_report["issues"][-1]["message"] != exc.message:
            _add_issue(js_report, exc.code, exc.message, exc.path)
        return js_report
    except OSError as exc:
        _add_issue(js_report, k_code_write_failed, f"写便携采集目录失败: {exc}")
        return js_report


# ---------------------------------------------------------------------------
# 恢复日志与幂等发布
# ---------------------------------------------------------------------------

def _is_within(path_child: Path, path_parent: Path) -> bool:
    try:
        path_child.relative_to(path_parent)
    except ValueError:
        return False
    return True


def _normalize_endpoint(str_endpoint: str) -> str:
    if not isinstance(str_endpoint, str) or not str_endpoint.strip():
        raise CaptureToolError("需要 --endpoint 或 SP_ENDPOINT", k_exit_cli)
    js_url = urlsplit(str_endpoint.strip())
    if js_url.scheme not in ("http", "https") or not js_url.netloc:
        raise CaptureToolError(
            "--endpoint 必须是 http(s) URL，例如 http://127.0.0.1:8080", k_exit_cli)
    if js_url.username or js_url.password:
        raise CaptureToolError(
            "--endpoint 不得包含用户信息（凭据只从 token 环境读取）", k_exit_cli)
    # 只保留 scheme/host/path；query/fragment 可能携带凭据，不写入日志或 scope。
    return urlunsplit((js_url.scheme, js_url.netloc,
                       js_url.path.rstrip("/"), "", ""))


def _identity_digest(str_endpoint: str, str_project: str, str_transfer_id: str) -> str:
    """日志/锁身份只由 endpoint+project+direction+transfer_id 决定。

    不包含 refs、清单内容或重序列化字节；同一 transfer 的不同内容必须命中同一
    日志并因精确 manifest SHA/refs 不一致而失败，不能分叉出新包。
    """

    str_material = "\n".join([
        str_endpoint, str_project, k_journal_direction, str_transfer_id,
    ])
    return _sha256_bytes(str_material.encode("utf-8"))


def _journal_path(path_state_dir: Path, str_identity_sha: str) -> Path:
    return path_state_dir / k_journal_dir / f"{str_identity_sha}.json"


def _lock_path(path_journal: Path) -> Path:
    return path_journal.with_suffix(path_journal.suffix + ".lock")


class _IdentityLock:
    """按日志身份跨进程串行化整个发布阶段；锁文件不写凭据。"""

    def __init__(self, path_file: Path) -> None:
        self.path_file = path_file
        self.m_h_file = None

    def __enter__(self) -> "_IdentityLock":
        self.path_file.parent.mkdir(parents=True, exist_ok=True)
        if self.path_file.is_symlink():
            raise CaptureToolError(
                f"发布锁不能是符号链接: {self.path_file}", k_exit_invalid)
        self.m_h_file = self.path_file.open("a+")
        try:
            fcntl.flock(self.m_h_file.fileno(), fcntl.LOCK_EX)
        except OSError as exc:
            self.m_h_file.close()
            self.m_h_file = None
            raise CaptureToolError(
                f"无法获取发布锁 {self.path_file}: {exc}", k_exit_invalid) from exc
        return self

    def __exit__(self, opt_exc_type, opt_exc, opt_tb) -> None:
        if self.m_h_file is not None:
            try:
                fcntl.flock(self.m_h_file.fileno(), fcntl.LOCK_UN)
            finally:
                self.m_h_file.close()
                self.m_h_file = None


def _atomic_write_json(path_file: Path, js_value) -> None:
    path_file.parent.mkdir(parents=True, exist_ok=True)
    if path_file.is_symlink():
        raise CaptureToolError(f"恢复日志不能是符号链接: {path_file}", k_exit_invalid)
    by_data = _pretty_bytes(js_value)
    fd_tmp, str_tmp = tempfile.mkstemp(prefix="." + path_file.name + ".tmp.",
                                       dir=str(path_file.parent))
    try:
        with os.fdopen(fd_tmp, "wb") as h_out:
            h_out.write(by_data)
            h_out.flush()
            os.fsync(h_out.fileno())
        os.replace(str_tmp, str(path_file))
        try:
            fd_dir = os.open(str(path_file.parent), os.O_RDONLY)
            try:
                os.fsync(fd_dir)
            finally:
                os.close(fd_dir)
        except OSError:
            pass
    finally:
        if os.path.exists(str_tmp):
            os.unlink(str_tmp)


class _Journal:
    """credential-free、原子写入的采集发布恢复日志（不做凭据持久化）。

    日志文件名只由 endpoint+project+direction+transfer_id 的 identity 决定；日志内部
    保存**已核验 manifest 文件的实际字节 SHA-256**与固定 refs。同一 transfer 的内容或
    refs 变化会命中同一文件并在上传前失败，不能分叉出第二个包。
    """

    def __init__(self, path_state_dir: Path, str_identity_sha: str,
                 str_endpoint: str, str_project: str, str_transfer_id: str,
                 str_manifest_sha256: str, js_task_ref: dict, js_order_ref: dict,
                 str_outbound_transfer_id: str,
                 n_recovery_ttl_seconds: int) -> None:
        self.path_file = _journal_path(path_state_dir, str_identity_sha)
        self.str_identity_sha = str_identity_sha
        self.n_ttl = max(1, int(n_recovery_ttl_seconds))
        self.js_data = {
            "schema_version": k_journal_schema_version,
            "identity_sha256": str_identity_sha,
            "direction": k_journal_direction,
            "endpoint": str_endpoint,
            "project_id": str_project,
            "transfer_id": str_transfer_id,
            "outbound_transfer_id": str_outbound_transfer_id,
            "manifest_sha256": str_manifest_sha256,
            "collection_task_ref": js_task_ref,
            "execution_order_ref": js_order_ref,
            "created_at": int(time.time()),
            "updated_at": int(time.time()),
            "ttl_seconds": self.n_ttl,
            "packages": {},
        }
        if self.path_file.exists():
            self._load()

    def _load(self) -> None:
        if self.path_file.is_symlink():
            raise CaptureToolError(
                f"恢复日志不能是符号链接: {self.path_file}", k_exit_invalid)
        try:
            js = _parse_json_bytes(self.path_file.read_bytes(), "recovery journal",
                                   k_code_journal_invalid)
        except (_Problem, OSError) as exc:
            raise CaptureToolError(
                f"无法读取恢复日志（拒绝在未知状态上继续）: {self.path_file}: {exc}",
                k_exit_invalid) from exc
        if not isinstance(js, dict) or \
                js.get("schema_version") != k_journal_schema_version:
            raise CaptureToolError(
                f"恢复日志版本/结构无效（旧版日志不会静默复用）: {self.path_file}",
                k_exit_invalid)
        for str_key in ("identity_sha256", "direction", "endpoint", "project_id",
                        "transfer_id", "outbound_transfer_id", "manifest_sha256"):
            if js.get(str_key) != self.js_data[str_key]:
                if str_key == "manifest_sha256":
                    str_detail = "采集清单摘要发生变化"
                else:
                    str_detail = f"身份/内容不一致（{str_key}）"
                raise CaptureToolError(
                    f"同一 transfer 的恢复日志{str_detail}，"
                    f"拒绝复用旧发布日志: {self.path_file}", k_exit_invalid)
        # refs 也是身份的一部分；内容 SHA 相同但 refs 不同同样不能复用。
        if js.get("collection_task_ref") != self.js_data["collection_task_ref"] or \
                js.get("execution_order_ref") != self.js_data["execution_order_ref"]:
            raise CaptureToolError(
                f"同一 transfer 的任务/执行单固定引用发生变化，"
                f"拒绝复用旧发布日志: {self.path_file}", k_exit_invalid)
        # 重放不得把恢复窗口延长到持久化 TTL 之外；只取 min(persisted, current)。
        n_persisted = js.get("ttl_seconds")
        if isinstance(n_persisted, bool) or not isinstance(n_persisted, int) or n_persisted < 1:
            raise CaptureToolError(
                f"恢复日志 ttl_seconds 无效: {self.path_file}", k_exit_invalid)
        b_ttl_reduced = self.n_ttl < n_persisted
        self.n_ttl = min(self.n_ttl, n_persisted)
        # 日志绝不能携带凭据；出现 token 相关键直接停止而不是继续使用。
        for str_key in ("token", "password", "authorization", "secret"):
            if str_key in js:
                raise CaptureToolError(
                    f"恢复日志含凭据字段 {str_key!r}，拒绝使用: {self.path_file}",
                    k_exit_invalid)
        js["ttl_seconds"] = self.n_ttl
        self.js_data = js
        self.js_data.setdefault("packages", {})
        if b_ttl_reduced:
            # 立即把缩减后的 TTL 持久化，后续重放不能把窗口再调大。
            _atomic_write_json(self.path_file, self.js_data)

    def save(self) -> None:
        self.js_data["updated_at"] = int(time.time())
        self.js_data["ttl_seconds"] = self.n_ttl
        _atomic_write_json(self.path_file, self.js_data)

    def entry(self, str_role: str) -> dict:
        map_packages = self.js_data.setdefault("packages", {})
        if str_role not in map_packages:
            map_packages[str_role] = {"stage": "new", "started_at": int(time.time())}
        return map_packages[str_role]

    def expired(self, js_entry: dict) -> bool:
        return (int(time.time()) - int(js_entry.get("started_at", 0))) > self.n_ttl


def _reject_legacy_journals(path_state_dir: Path, path_current: Path,
                            str_identity_sha: str, str_endpoint: str,
                            str_project: str, str_transfer_id: str) -> None:
    """拒绝同一身份的其他日志，以及旧版未身份化日志，避免静默分叉。"""

    path_dir = path_state_dir / k_journal_dir
    if not path_dir.is_dir():
        return
    str_current = os.path.realpath(path_current)
    for path_file in sorted(path_dir.glob("*.json")):
        if os.path.realpath(path_file) == str_current:
            continue
        if path_file.is_symlink():
            raise CaptureToolError(
                f"恢复日志目录含符号链接，拒绝继续: {path_file}", k_exit_invalid)
        try:
            js = _parse_json_bytes(path_file.read_bytes(), "recovery journal",
                                   k_code_journal_invalid)
        except (_Problem, OSError):
            continue
        if not isinstance(js, dict):
            continue
        if js.get("identity_sha256") == str_identity_sha:
            raise CaptureToolError(
                f"同一身份存在多个恢复日志，拒绝猜测哪一份有效: {path_file}",
                k_exit_invalid)
        if js.get("schema_version") != k_journal_schema_version and \
                js.get("endpoint") == str_endpoint and \
                js.get("project_id") == str_project and \
                js.get("transfer_id") == str_transfer_id:
            raise CaptureToolError(
                f"发现旧版未身份化恢复日志（同一 endpoint/project/transfer）；"
                f"请人工核对并清理后再发布: {path_file}", k_exit_invalid)


def _idempotency_keys(str_scope_sha: str, str_role: str) -> Dict[str, str]:
    # 128 字节上限内保持可读、稳定；scope SHA 的前 32 位已足够区分本地作用域。
    str_base = f"cap:{str_scope_sha[:32]}:{str_role[:3]}"
    return {
        "package": str_base + ":pkg",
        "version": str_base + ":ver",
        "manifest": str_base + ":man",
        "publish": str_base + ":pub",
        "upload": str_base + ":up",
    }


def _set_manifest_with_key(client, str_package_id: str, n_version: int,
                           js_manifest: dict, str_key: str):
    from sp_client.manifest import validate_manifest
    validate_manifest(js_manifest)
    try:
        from sp_client.models import ManifestResult
    except ImportError:  # pragma: no cover
        ManifestResult = None
    transport = getattr(client, "transport", None)
    if ManifestResult is not None and transport is not None and \
            hasattr(transport, "request_json"):
        # SDK 的 set_manifest 没有幂等键参数；直接走同一 Transport 发送 PUT 并带上
        # 确定性键。PUT 本身是全量替换，重复同一字节/键不会产生第二个版本。
        js_res = transport.request_json(
            "PUT",
            f"/v1/packages/{str_package_id}/versions/{int(n_version)}/manifest",
            opt_json=js_manifest,
            map_headers={"Idempotency-Key": str_key},
        )
        return ManifestResult.from_json(js_res)
    return client.set_manifest(str_package_id, int(n_version), js_manifest)


def _ensure_package(client, journal: _Journal, str_role: str,
                    v_files: List[dict], opt_metadata: Optional[dict] = None) -> dict:
    """发布一个包并返回 pin；用日志与确定性幂等键支持安全重试。"""

    from sp_client.manifest import build_manifest
    from sp_client.models import BlobRef

    str_identity = journal.str_identity_sha
    map_keys = _idempotency_keys(str_identity, str_role)
    js_entry = journal.entry(str_role)
    if js_entry.get("stage") == "published" and js_entry.get("artifact"):
        js_art = js_entry["artifact"]
        if not all(js_art.get(str_key) for str_key in
                   ("package_id", "version", "manifest_digest")):
            raise CaptureToolError("恢复日志中的 published pin 不完整", k_exit_invalid)
        return js_art

    map_blobs = js_entry.setdefault("blobs", {})
    v_entries = []
    for js_file in sorted(v_files, key=lambda item: item["path"]):
        str_rel = js_file["path"]
        str_sha = js_file["sha256"]
        n_size = js_file["size"]
        str_cache_key = str_rel + "@" + str_sha
        js_cached = map_blobs.get(str_cache_key)
        if js_cached:
            str_blob_id = js_cached["blob_id"]
            if js_cached.get("sha256") != str_sha or js_cached.get("size") != n_size:
                raise CaptureToolError("恢复日志中的 blob 记录与文件不一致",
                                       k_exit_invalid)
        else:
            blob = client.upload_file(
                js_file["path_file"],
                opt_idempotency_key=f"{map_keys['upload']}:{str_sha[:16]}",
            )
            if not isinstance(blob, BlobRef):
                raise CaptureToolError("上传返回不是 BlobRef", k_exit_invalid)
            if int(blob.n_size) != n_size or blob.str_sha256 != str_sha:
                raise CaptureToolError(
                    f"上传返回大小/摘要与本地文件不一致: {str_rel}", k_exit_invalid)
            str_blob_id = blob.str_blob_id
            map_blobs[str_cache_key] = {"blob_id": str_blob_id, "sha256": str_sha,
                                        "size": n_size}
            journal.save()
        v_entries.append({"path": str_rel, "role": js_file["role"],
                          "blob_id": str_blob_id})

    if not js_entry.get("package_id"):
        if js_entry.get("stage") == "creating_package" and journal.expired(js_entry):
            raise CaptureToolError(
                f"恢复日志显示 {str_role} 包创建状态未知且已超过 "
                f"{journal.n_ttl} 秒 TTL；拒绝新建第二个包，请人工核对后在原作用域重试",
                k_exit_invalid)
        js_entry["stage"] = "creating_package"
        js_entry["started_at"] = int(time.time())
        journal.save()
        pkg = client.create_package(opt_idempotency_key=map_keys["package"])
        js_entry["package_id"] = pkg.str_package_id
        js_entry["stage"] = "package_created"
        journal.save()
    str_package_id = js_entry["package_id"]

    if not js_entry.get("version"):
        if js_entry.get("stage") == "creating_version" and journal.expired(js_entry):
            raise CaptureToolError(
                f"恢复日志显示 {str_role} 版本创建状态未知且已超过 "
                f"{journal.n_ttl} 秒 TTL；拒绝新建第二个版本，请人工核对后在原作用域重试",
                k_exit_invalid)
        js_entry["stage"] = "creating_version"
        js_entry["started_at"] = int(time.time())
        journal.save()
        ver = client.create_version(
            str_package_id, 0,
            opt_note=f"collection capture {str_role}",
            opt_idempotency_key=map_keys["version"],
        )
        js_entry["version"] = int(ver.n_version)
        js_entry["stage"] = "version_created"
        journal.save()
    n_version = int(js_entry["version"])

    js_manifest = build_manifest(
        v_entries,
        opt_device=(opt_metadata or {}).get("device"),
        opt_task=(opt_metadata or {}).get("task"),
        opt_captured_at=(opt_metadata or {}).get("captured_at"),
        opt_tags=(opt_metadata or {}).get("tags"),
    )
    res = _set_manifest_with_key(client, str_package_id, n_version, js_manifest,
                                 map_keys["manifest"])
    if js_entry.get("manifest_digest") and \
            js_entry["manifest_digest"] != res.str_manifest_digest:
        raise CaptureToolError(
            "同一恢复记录出现不同 manifest digest，停止以免拆分发布", k_exit_invalid)
    js_entry["manifest_digest"] = res.str_manifest_digest
    js_entry["stage"] = "manifest_set"
    journal.save()

    client.publish_version(str_package_id, n_version, res.str_manifest_digest,
                           opt_idempotency_key=map_keys["publish"])
    js_entry["stage"] = "published"
    js_entry["artifact"] = {"package_id": str_package_id, "version": n_version,
                            "manifest_digest": res.str_manifest_digest}
    journal.save()
    return js_entry["artifact"]


# ---------------------------------------------------------------------------
# publish-capture
# ---------------------------------------------------------------------------

def _saved_episode_files(path_root: Path, js_manifest: dict,
                         map_files: Dict[str, dict]) -> List[dict]:
    map_out: Dict[str, dict] = {}

    def _add(str_rel: str, str_role: str) -> None:
        if str_rel not in map_files:
            raise CaptureToolError(f"文件未在清单声明: {str_rel}", k_exit_invalid)
        map_out[str_rel] = {"path": str_rel,
                            "size": map_files[str_rel]["size_bytes"],
                            "sha256": map_files[str_rel]["sha256"],
                            "role": str_role,
                            "path_file": path_root.joinpath(*str_rel.split("/"))}

    for js_episode in js_manifest["episodes"]:
        if js_episode["recording_status"] != "saved":
            continue
        _add(js_episode["raw_path"], "raw")
        _add(js_episode["provenance_path"], "auxiliary")
        js_prov = _read_doc(path_root, js_episode["provenance_path"], "provenance")
        str_control = js_prov["control"]["evidence_ref"]["path"]
        _add(str_control, "auxiliary")
    return list(map_out.values())


def _build_return_bundle(path_input: Path, path_state_dir: Path, js_manifest: dict,
                         js_capture_pin: Optional[dict]) -> Tuple[Path, dict]:
    """生成 return 目录（含 pinned Episode 描述），返回 (目录, 报告)。"""

    path_tmp = Path(tempfile.mkdtemp(prefix=".capture-return.",
                                     dir=str(path_state_dir)))
    v_episode_files = []
    map_files = {js_entry["path"]: js_entry for js_entry in js_manifest["files"]}
    v_episodes = sorted(js_manifest["episodes"], key=lambda item: item["episode_id"])
    for n_index, js_episode in enumerate(v_episodes, start=1):
        str_attempt = js_episode.get("attempt_path")
        if str_attempt is None:
            raise CaptureToolError(
                f"episode 缺少 attempt 描述文件，拒绝静默丢弃: "
                f"{js_episode['episode_id']}", k_exit_invalid)
        path_src = path_input.joinpath(*str_attempt.split("/"))
        by_attempt = _read_bounded(path_src, k_max_small_file_bytes, "attempt descriptor")
        js_attempt = _parse_json_bytes(by_attempt, "attempt descriptor",
                                       k_code_invalid_manifest)
        if js_episode["recording_status"] == "saved":
            if js_capture_pin is None:
                raise CaptureToolError("saved episode 缺少 capture 包 pin", k_exit_invalid)
            str_raw = js_episode["raw_path"]
            str_prov = js_episode["provenance_path"]
            str_raw_sha = map_files[str_raw]["sha256"]
            str_prov_sha = map_files[str_prov]["sha256"]
            for str_key, str_path, str_sha in (
                    ("original", str_raw, str_raw_sha),
                    ("provenance_ref", str_prov, str_prov_sha)):
                js_existing = js_attempt.get(str_key)
                if isinstance(js_existing, dict):
                    if js_existing.get("path") not in (None, str_path) or \
                            js_existing.get("sha256") not in (None, str_sha):
                        raise CaptureToolError(
                            f"attempt.{str_key} 与已核验物理文件不一致", k_exit_invalid)
                js_attempt[str_key] = {
                    "package_id": js_capture_pin["package_id"],
                    "version": js_capture_pin["version"],
                    "manifest_digest": js_capture_pin["manifest_digest"],
                    "path": str_path,
                    "sha256": str_sha,
                }
            by_out = _pretty_bytes(js_attempt)
        else:
            by_out = by_attempt
        str_rel = f"episodes/episode-{n_index:04d}.json"
        path_file = path_tmp.joinpath(*str_rel.split("/"))
        path_file.parent.mkdir(parents=True, exist_ok=True)
        path_file.write_bytes(by_out)
        v_episode_files.append(path_file)

    path_events: Optional[Path] = None
    if js_manifest["execution_events"]:
        path_events = path_tmp / "execution-events.json"
        path_events.write_bytes(_pretty_bytes(js_manifest["execution_events"]))
    path_ret = path_tmp / "return"
    js_report = collection.pack_return(
        path_ret,
        js_manifest["transfer_id"],
        js_manifest["created_at"],
        None, None, None,
        v_episode_files,
        [path_events] if path_events is not None else [],
        js_manifest["outbound_transfer_id"],
        opt_refs=(js_manifest["collection_task_ref"],
                  js_manifest["execution_order_ref"]),
    )
    return path_tmp, js_report


def _return_package_files(path_return: Path, js_manifest: dict) -> List[dict]:
    from sp_client.paths import check_manifest_path_set
    v_paths = []
    for path_file in sorted(path_return.rglob("*")):
        if path_file.is_file():
            v_paths.append(str(path_file.relative_to(path_return)).replace(os.sep, "/"))
    # manifest.json 以 role=raw 入包，仅为满足平台“至少一个 raw”规则。
    v_entries = []
    for str_rel in v_paths:
        path_file = path_return.joinpath(*str_rel.split("/"))
        n_size, str_sha = _hash_and_size(path_file)
        v_entries.append({"path": str_rel, "size": n_size, "sha256": str_sha,
                          "role": "raw" if str_rel == k_manifest_name else "auxiliary",
                          "path_file": path_file})
    check_manifest_path_set([js_entry["path"] for js_entry in v_entries])
    return v_entries


def publish_capture(path_input: Path, path_state_dir: Path, *,
                    opt_client=None, str_endpoint: Optional[str] = None,
                    str_project: Optional[str] = None,
                    n_recovery_ttl_seconds: int = k_default_recovery_ttl_seconds) -> dict:
    """完整核验后发布 capture/return 包；返回 artifact 与 pin 摘要。"""

    js_verify = verify_capture_directory(path_input)
    if not js_verify["valid"]:
        str_detail = "; ".join(f"[{item['code']}] {item['message']}"
                               for item in js_verify["issues"][:5])
        raise CaptureToolError(f"采集目录核验失败，拒绝上传: {str_detail}", k_exit_invalid)
    by_manifest = _read_bounded(path_input / k_manifest_name, k_max_manifest_bytes,
                                "manifest.json")
    js_manifest = _parse_json_bytes(by_manifest, "manifest.json",
                                    k_code_invalid_manifest)
    map_files = {js_entry["path"]: js_entry for js_entry in js_manifest["files"]}

    path_state_dir = Path(path_state_dir).expanduser()
    if path_state_dir.is_symlink():
        raise CaptureToolError("--state-dir 不能是符号链接", k_exit_cli)
    path_state_dir.mkdir(parents=True, exist_ok=True)

    if opt_client is None:
        if str_endpoint is None:
            str_endpoint = os.environ.get("SP_ENDPOINT")
        if str_project is None:
            str_project = os.environ.get("SP_PROJECT")
        str_endpoint = _normalize_endpoint(str_endpoint or "")
        if not str_project:
            raise CaptureToolError("需要 --project 或 SP_PROJECT", k_exit_cli)
        from sp_client.client import StorageClient
        client = StorageClient(
            str_endpoint, None, str_project=str_project,
            path_state_dir=str(path_state_dir / "sp_client"),
        )
    else:
        client = opt_client
        str_endpoint = _normalize_endpoint(str(getattr(client, "endpoint", str_endpoint or "")))
        str_project = str_project or str(getattr(client, "project", ""))
        if not str_project:
            raise CaptureToolError("客户端缺少 project", k_exit_cli)

    str_manifest_sha256 = _sha256_bytes(by_manifest)
    if js_verify.get("manifest_sha256") != str_manifest_sha256:
        raise CaptureToolError(
            "采集 manifest 在核验后发生变化，拒绝按新旧混合内容发布", k_exit_invalid)

    str_identity = _identity_digest(str_endpoint, str_project,
                                    js_manifest["transfer_id"])
    path_journal = _journal_path(path_state_dir, str_identity)
    # 锁覆盖日志读取、capture/return 两个包的创建/清单/发布与 return 构建。
    with _IdentityLock(_lock_path(path_journal)):
        _reject_legacy_journals(path_state_dir, path_journal, str_identity,
                                str_endpoint, str_project,
                                js_manifest["transfer_id"])
        journal = _Journal(
            path_state_dir, str_identity, str_endpoint, str_project,
            js_manifest["transfer_id"], str_manifest_sha256,
            js_manifest["collection_task_ref"],
            js_manifest["execution_order_ref"],
            js_manifest["outbound_transfer_id"], n_recovery_ttl_seconds,
        )

        v_saved_files = _saved_episode_files(path_input, js_manifest, map_files)
        js_capture_pin = None
        if v_saved_files:
            js_capture_pin = _ensure_package(
                client, journal, "capture", v_saved_files,
                {"tags": {"kind": k_kind, "transfer_id": js_manifest["transfer_id"]}},
            )

        path_bundle: Optional[Path] = None
        try:
            path_bundle, js_return_report = _build_return_bundle(
                path_input, path_state_dir, js_manifest, js_capture_pin)
            if not js_return_report["valid"]:
                str_detail = "; ".join(f"[{item['code']}] {item['message']}"
                                       for item in js_return_report["issues"][:5])
                raise CaptureToolError(f"return 包构建失败: {str_detail}", k_exit_invalid)
            path_return = path_bundle / "return"
            v_return_files = _return_package_files(path_return, js_return_report)
            js_return_pin = _ensure_package(
                client, journal, "return", v_return_files,
                {"tags": {"kind": k_kind, "transfer_id": js_manifest["transfer_id"]}},
            )
            str_return_manifest_sha = _sha256_bytes(
                (path_return / k_manifest_name).read_bytes())
            artifact = {
                "package_id": js_return_pin["package_id"],
                "version": js_return_pin["version"],
                "manifest_digest": js_return_pin["manifest_digest"],
                "path": k_manifest_name,
                "sha256": str_return_manifest_sha,
            }
            return {
                "valid": True,
                "kind": k_kind,
                "transfer_id": js_manifest["transfer_id"],
                "manifest_sha256": str_manifest_sha256,
                "capture_package": js_capture_pin,
                "return_package": js_return_pin,
                "artifact": artifact,
            }
        finally:
            if path_bundle is not None:
                shutil.rmtree(path_bundle, ignore_errors=True)


# ---------------------------------------------------------------------------
# CLI
# ---------------------------------------------------------------------------

def _print_report(js_report: dict, b_json: bool) -> None:
    if b_json:
        print(json.dumps(js_report, ensure_ascii=False))
        return
    str_state = "通过" if js_report.get("valid") else "未通过"
    print(f"采集便携目录核验：{str_state}")
    print(f"transfer_id: {js_report.get('transfer_id') or '（未知）'}")
    print(f"files_checked: {js_report.get('files_checked', 0)}；"
          f"episodes_checked: {js_report.get('episodes_checked', 0)}")
    for js_item in js_report.get("issues") or []:
        print(f"  - [{js_item['code']}] {js_item['path'] or '-'}: {js_item['message']}")
    if js_report.get("artifact"):
        print(f"artifact: {json.dumps(js_report['artifact'], ensure_ascii=False, sort_keys=True)}")
    if js_report.get("output"):
        print(f"已生成采集目录: {js_report['output']}")


def _require_input_dir(opt_value, str_what: str) -> Path:
    if not isinstance(opt_value, str) or opt_value == "":
        raise CaptureToolError(f"需要 {str_what} <目录>", k_exit_cli)
    path_dir = Path(opt_value).expanduser()
    if path_dir.is_symlink() or not path_dir.is_dir():
        raise CaptureToolError(f"{str_what} 不是已存在的目录: {path_dir}", k_exit_cli)
    return path_dir.resolve()


def _require_input_file(opt_value, str_what: str) -> Path:
    if not isinstance(opt_value, str) or opt_value == "":
        raise CaptureToolError(f"需要 {str_what} <文件>", k_exit_cli)
    path_file = Path(opt_value).expanduser()
    try:
        st_info = os.stat(path_file, follow_symlinks=False)
    except OSError as exc:
        raise CaptureToolError(f"{str_what} 不可读: {path_file}: {exc}",
                               k_exit_cli) from exc
    if stat.S_ISLNK(st_info.st_mode) or not stat.S_ISREG(st_info.st_mode):
        raise CaptureToolError(f"{str_what} 必须是常规文件: {path_file}", k_exit_cli)
    return path_file.resolve()


def _require_output_dir(opt_value) -> Path:
    if not isinstance(opt_value, str) or opt_value in ("", "."):
        raise CaptureToolError("需要 --output <新目录>", k_exit_cli)
    path_out = Path(opt_value).expanduser().resolve()
    if path_out == path_out.parent:
        raise CaptureToolError("--output 不能是文件系统根目录", k_exit_cli)
    if not path_out.parent.is_dir():
        raise CaptureToolError(
            f"--output 的父目录不存在: {path_out.parent}", k_exit_cli)
    return path_out


def _require_transfer_id_cli(opt_value, str_what: str) -> str:
    if not isinstance(opt_value, str) or _re_transfer_id.fullmatch(opt_value) is None:
        raise CaptureToolError(
            f"{str_what} 必须匹配 ^[A-Za-z0-9][A-Za-z0-9_-]{{0,63}}$: {opt_value!r}",
            k_exit_cli)
    return opt_value


def _require_timestamp_cli(opt_value, str_what: str) -> str:
    if not _is_timestamp(opt_value):
        raise CaptureToolError(
            f"需要 {str_what}（RFC 3339，带时区）: {opt_value!r}", k_exit_cli)
    return opt_value


def cmd_collection_pack_capture(args) -> int:
    path_outbound = _require_input_dir(getattr(args, "outbound", None), "--outbound")
    path_facts = _require_input_file(getattr(args, "facts", None), "--facts")
    path_source = _require_input_dir(getattr(args, "source", None), "--source")
    path_output = _require_output_dir(getattr(args, "output", None))
    str_transfer_id = _require_transfer_id_cli(getattr(args, "transfer_id", None),
                                               "--transfer-id")
    str_created_at = _require_timestamp_cli(getattr(args, "created_at", None),
                                            "--created-at")
    js_report = pack_capture(path_outbound, path_facts, path_source, path_output,
                             str_transfer_id, str_created_at)
    _print_report(js_report, bool(getattr(args, "json", False)))
    return k_exit_ok if js_report.get("valid") else k_exit_invalid


def cmd_collection_publish_capture(args) -> int:
    path_input = _require_input_dir(getattr(args, "input", None), "--input")
    if not getattr(args, "state_dir", None):
        raise CaptureToolError("需要 --state-dir <已连接的恢复目录>", k_exit_cli)
    path_state_dir = Path(args.state_dir).expanduser().resolve()
    str_token = getattr(args, "token", None)
    if getattr(args, "token_file", None):
        path_token = _require_input_file(args.token_file, "--token-file")
        str_token = path_token.read_text("utf-8").strip()
    str_endpoint = getattr(args, "endpoint", None)
    str_project = getattr(args, "project", None)
    try:
        from sp_client.client import StorageClient
        if str_endpoint is None:
            str_endpoint = os.environ.get("SP_ENDPOINT")
        if str_project is None:
            str_project = os.environ.get("SP_PROJECT")
        str_endpoint = _normalize_endpoint(str_endpoint or "")
        if not str_project:
            raise CaptureToolError("需要 --project 或 SP_PROJECT", k_exit_cli)
        if not str_token and not (os.environ.get("SP_TOKEN") or os.environ.get("SP_API_TOKEN")):
            raise CaptureToolError("需要 --token/--token-file 或 SP_TOKEN", k_exit_cli)
        client = StorageClient(
            str_endpoint, str_token, str_project=str_project,
            path_state_dir=str(path_state_dir / "sp_client"),
        )
        js_report = publish_capture(
            path_input, path_state_dir, opt_client=client,
            str_endpoint=str_endpoint, str_project=str_project,
            n_recovery_ttl_seconds=int(getattr(args, "recovery_ttl_seconds", 0)
                                       or k_default_recovery_ttl_seconds),
        )
    except CaptureToolError:
        raise
    except Exception as exc:
        raise CaptureToolError(f"发布失败: {type(exc).__name__}: {exc}",
                               k_exit_invalid) from exc
    _print_report(js_report, bool(getattr(args, "json", False)))
    return k_exit_ok


__all__ = ["CaptureToolError", "cmd_collection_pack_capture",
           "cmd_collection_publish_capture", "pack_capture", "publish_capture",
           "verify_capture_directory"]
