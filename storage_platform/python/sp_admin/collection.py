"""采集任务离线交接工具：sp-admin collection unpack-issue / verify / pack-return。

见 docs/collection-task-management-design.md §5-6（字段契约、离线目录与清单）与
docs/online-episode-feedback-design.md §4.2（manifest/checksums 约定）。

- unpack-issue：把一个平台签发响应里的 ``files`` 对象（相对路径 -> 精确 UTF-8 文本）
  先在内存中核对 outbound 清单、固定引用、逐文件大小与 SHA-256，全部通过后才创建目录。
  不联网、不启动服务端、不读取当前时钟。
- verify：只读核验 outbound/return 交接目录。manifest.files 只列业务文件，不含
  manifest.json 与 checksums.sha256；checksums 覆盖 manifest 与全部声明文件；目录中
  不得有未声明的常规文件，也不跟随任何符号链接。
- pack-return：从已签发的 outbound 目录（或显式 task/order 路径）读取固定要求，提取
  任务/执行单文件内嵌的固定 ``ref``（不按文件字节重算业务摘要；文件字节仅由 outbound
  manifest/checksums 核验），复制最多 16 个 Episode JSON 描述文件原字节，解析可选执行
  事件 JSON/JSONL，生成 return manifest 与 checksums。原始 HDF5、control、provenance、derived 不复制，只保留描述
  文件里的固定平台引用；不伪造执行结果、控制来源、机器人或人员事实。

transfer_id 与 outbound_transfer_id 使用网关语法 ``^[A-Za-z0-9][A-Za-z0-9_-]{0,63}$``。
所有 SHA-256 按 64 位小写十六进制比较（大小写敏感）。退出码：0 通过；1 材料无效、
目录已存在或写入失败；2 命令行参数/工具环境不可用。
"""

from __future__ import annotations

import hashlib
import json
import os
import re
import shutil
import stat
import tempfile
from datetime import datetime
from pathlib import Path
from typing import Dict, List, Optional, Sequence, Tuple

from .common import AdminError

k_exit_ok = 0
k_exit_invalid = 1
k_exit_cli = 2

k_schema_version = 1
k_manifest_name = "manifest.json"
k_checksums_name = "checksums.sha256"
k_task_path = "tasks/task.json"
k_order_path = "orders/order.json"
k_outbound_files = (k_task_path, k_order_path)

k_allowed_event_types = ("received", "started", "reported_done", "cancel_received")

# 描述文件与事件都是小 JSON；原始数据不由本工具携带。
k_max_manifest_bytes = 8 * 1024 * 1024
k_max_envelope_bytes = 64 * 1024 * 1024
k_max_requirement_bytes = 4 * 1024 * 1024
k_max_episode_file_bytes = 4 * 1024 * 1024
k_max_episode_total_bytes = 16 * 1024 * 1024
k_max_episode_files = 16
k_max_events_bytes = 16 * 1024 * 1024
# 与回流 API capability 中的 max_execution_events 对齐；超限应在离线打包时发现。
k_max_events = 256
k_max_business_id_bytes = 256
k_max_json_int = 2 ** 53 - 1

# 稳定问题码：沿用血缘离线工具已发布的容器级词汇，新增仅限本工具。
k_code_invalid_manifest = "INVALID_MANIFEST"
k_code_invalid_envelope = "INVALID_ENVELOPE"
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

_re_time_rfc3339 = re.compile(
    r"^\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}(?:\.\d{1,9})?(?:Z|[+-]\d{2}:\d{2})$")
_re_sha256 = re.compile(r"[0-9a-f]{64}")
_re_transfer_id = re.compile(r"[A-Za-z0-9][A-Za-z0-9_-]{0,63}")
_re_control_char = re.compile(r"[\x00-\x1f\x7f]")

_module_path_rules = None


class CollectionToolError(AdminError):
    """带退出码的工具级错误（2：命令行参数或工具环境）。"""

    def __init__(self, str_message: str, n_exit_code: int = k_exit_cli) -> None:
        super().__init__(str_message)
        self.n_exit_code = n_exit_code


class _Problem(Exception):
    """内核发现的单点问题；verify 收集为 issues，pack/unpack 中止。"""

    def __init__(self, str_code: str, str_message: str,
                 opt_path: Optional[str] = None) -> None:
        super().__init__(str_message)
        self.code = str_code
        self.message = str_message
        self.path = opt_path


# ---------------------------------------------------------------------------
# 通用：路径、摘要、严格 JSON 与时间
# ---------------------------------------------------------------------------

def _path_rules():
    """取平台 SDK 的清单路径规则（与下载端同一口径）。"""

    global _module_path_rules
    if _module_path_rules is None:
        try:
            import sp_client.paths as module_paths
        except ImportError as exc:  # pragma: no cover - 发行包缺件时的可诊断出口
            raise CollectionToolError(
                f"缺少 sp_client 路径规则模块（安装不完整）: {exc}", k_exit_cli) from exc
        _module_path_rules = module_paths
    return _module_path_rules


def _path_problem(opt_value) -> Optional[str]:
    """按平台清单规则校验单个相对路径；合法返回 None。"""

    module_paths = _path_rules()
    if not isinstance(opt_value, str) or opt_value == "":
        return "路径必须是非空字符串"
    try:
        module_paths.validate_manifest_path(opt_value)
    except module_paths.SpLocalPathError as exc:
        return getattr(exc, "str_message", None) or str(exc)
    return None


def _is_within(path_child: Path, path_parent: Path) -> bool:
    """判断 path_child 是否等于或位于 path_parent 之内（两者须已绝对化）。"""

    try:
        path_child.relative_to(path_parent)
    except ValueError:
        return False
    return True


def _check_path_set(v_paths: Sequence[str], str_what: str) -> None:
    """校验一组清单路径：单条合法、不重复、无文件/目录前缀冲突。"""

    module_paths = _path_rules()
    try:
        module_paths.check_manifest_path_set(v_paths)
    except module_paths.SpLocalPathError as exc:
        raise _Problem(k_code_path_unsafe,
                       f"{str_what} 路径集合不合法: "
                       f"{getattr(exc, 'str_message', None) or str(exc)}") from exc


def _resolve_input_file(path_root: Path, str_rel: str) -> Path:
    """把清单相对路径解析到根目录内的常规文件；拒绝符号链接与逃逸。"""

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
        raise _Problem(k_code_file_missing, "清单承诺的文件不存在", str_rel) from exc
    except OSError as exc:
        raise _Problem(k_code_file_unreadable, f"无法 stat 文件: {exc}", str_rel) from exc
    if stat.S_ISLNK(st_info.st_mode):
        raise _Problem(k_code_path_unsafe, "目标文件是符号链接，拒绝跟随", str_rel)
    if not stat.S_ISREG(st_info.st_mode):
        raise _Problem(k_code_path_unsafe, "目标不是常规文件", str_rel)
    return path_file


def _sha256_bytes(by_data: bytes) -> str:
    return hashlib.sha256(by_data).hexdigest()


def _sha256_file(path_file: Path) -> str:
    h_hash = hashlib.sha256()
    with path_file.open("rb") as h_in:
        for by_chunk in iter(lambda: h_in.read(1 << 20), b""):
            h_hash.update(by_chunk)
    return h_hash.hexdigest()


def _pretty_bytes(js_value) -> bytes:
    """键升序、两空格缩进、UTF-8、末尾换行的确定性 JSON 字节。"""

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


def _read_bounded(path_file: Path, n_max_bytes: int, str_what: str,
                  str_code: str = k_code_file_unreadable) -> bytes:
    """按上限读取常规文件；符号链接在调用方已拒绝。"""

    try:
        with path_file.open("rb") as h_in:
            by_data = h_in.read(n_max_bytes + 1)
    except OSError as exc:
        raise _Problem(str_code, f"无法读取{str_what}: {exc}", str(path_file)) from exc
    if len(by_data) > n_max_bytes:
        raise _Problem(k_code_file_too_large,
                       f"{str_what} 超过 {n_max_bytes} 字节上限", str(path_file))
    return by_data


def _load_json_file(path_file: Path, str_what: str, n_max_bytes: int,
                    str_code: str = k_code_invalid_manifest):
    by_data = _read_bounded(path_file, n_max_bytes, str_what)
    return _parse_json_bytes(by_data, str_what, str_code), by_data


def _is_business_id(opt_value) -> bool:
    if not isinstance(opt_value, str) or opt_value == "":
        return False
    if len(opt_value.encode("utf-8", errors="replace")) > k_max_business_id_bytes:
        return False
    return _re_control_char.search(opt_value) is None


def _require_business_id(opt_value, str_what: str) -> str:
    if not _is_business_id(opt_value):
        raise _Problem(k_code_invalid_reference,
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


def _require_timestamp(opt_value, str_what: str, str_code: str = k_code_invalid_manifest) -> str:
    if not _is_timestamp(opt_value):
        raise _Problem(str_code, f"{str_what} 不是 RFC 3339 带时区时间戳: {opt_value!r}")
    return opt_value


def _require_transfer_id(opt_value, str_what: str) -> str:
    if not isinstance(opt_value, str) or _re_transfer_id.fullmatch(opt_value) is None:
        raise _Problem(k_code_invalid_reference,
                       f"{str_what} 必须匹配 ^[A-Za-z0-9][A-Za-z0-9_-]{{0,63}}$: {opt_value!r}")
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


# ---------------------------------------------------------------------------
# manifest 结构、文件与事件
# ---------------------------------------------------------------------------

def _validate_file_entries(js_manifest: dict) -> Dict[str, dict]:
    v_entries = js_manifest.get("files")
    if not isinstance(v_entries, list):
        raise _Problem(k_code_invalid_manifest, "manifest.files 必须是数组")
    map_out: Dict[str, dict] = {}
    v_paths: List[str] = []
    for js_entry in v_entries:
        if not isinstance(js_entry, dict) or set(js_entry) != {"path", "size_bytes", "sha256"}:
            raise _Problem(k_code_invalid_manifest,
                           "manifest.files 条目必须恰好包含 path/size_bytes/sha256")
        str_rel = js_entry["path"]
        str_problem = _path_problem(str_rel)
        if str_problem is not None:
            raise _Problem(k_code_path_unsafe,
                           f"manifest.files 路径不合法: {str_problem}", str_rel if isinstance(str_rel, str) else None)
        if str_rel in (k_manifest_name, k_checksums_name):
            raise _Problem(k_code_invalid_manifest,
                           f"manifest.files 不得包含 {str_rel}（会形成摘要循环）", str_rel)
        n_size = js_entry["size_bytes"]
        if isinstance(n_size, bool) or not isinstance(n_size, int) or n_size < 0:
            raise _Problem(k_code_invalid_manifest,
                           "manifest.files.size_bytes 必须是非负整数", str_rel)
        _require_sha(js_entry["sha256"], f"{str_rel}.sha256")
        if str_rel in map_out:
            raise _Problem(k_code_duplicate_path, "manifest.files 重复声明同一路径", str_rel)
        map_out[str_rel] = {"path": str_rel, "size_bytes": n_size, "sha256": js_entry["sha256"]}
        v_paths.append(str_rel)
    _check_path_set(v_paths + [k_manifest_name, k_checksums_name], "manifest.files")
    return map_out


def _validate_episodes(js_manifest: dict, map_files: Dict[str, dict]) -> None:
    v_episodes = js_manifest.get("episodes")
    if not isinstance(v_episodes, list):
        raise _Problem(k_code_invalid_manifest, "manifest.episodes 必须是数组")
    if js_manifest["direction"] == "outbound":
        if v_episodes:
            raise _Problem(k_code_invalid_manifest, "outbound manifest 的 episodes 必须为空")
        return
    if len(v_episodes) > k_max_episode_files:
        raise _Problem(k_code_invalid_manifest,
                       f"return episodes 超过 {k_max_episode_files} 个上限")
    set_ids = set()
    set_paths = set()
    for js_episode in v_episodes:
        if not isinstance(js_episode, dict) or set(js_episode) != {"episode_id", "path", "sha256"}:
            raise _Problem(k_code_invalid_manifest,
                           "manifest.episodes 条目必须恰好包含 episode_id/path/sha256")
        str_id = _require_business_id(js_episode["episode_id"], "episode_id")
        str_rel = js_episode["path"]
        str_problem = _path_problem(str_rel)
        if str_problem is not None:
            raise _Problem(k_code_path_unsafe,
                           f"episode 路径不合法: {str_problem}",
                           str_rel if isinstance(str_rel, str) else None)
        if str_rel not in map_files:
            raise _Problem(k_code_invalid_manifest,
                           "episode.path 未出现在 manifest.files", str_rel)
        if _require_sha(js_episode["sha256"], f"{str_id}.sha256") != map_files[str_rel]["sha256"]:
            raise _Problem(k_code_hash_mismatch,
                           "episode.sha256 与 manifest.files 对同一路径的摘要不一致", str_rel)
        if str_id in set_ids:
            raise _Problem(k_code_duplicate_record, "episode_id 重复", str_rel)
        if str_rel in set_paths:
            raise _Problem(k_code_duplicate_path, "多个 episode 指向同一描述文件", str_rel)
        set_ids.add(str_id)
        set_paths.add(str_rel)


def _validate_event(js_event, js_order_ref: dict, b_manifest: bool = False) -> dict:
    if not isinstance(js_event, dict):
        raise _Problem(k_code_invalid_event, "执行事件必须是 JSON 对象")
    v_keys = {"record_id", "producer", "event_seq", "event_type", "occurred_at",
              "operator_id", "robot_id", "execution_order_ref"}
    if not v_keys.issubset(set(js_event)):
        raise _Problem(k_code_invalid_event, "执行事件缺少固定契约字段")
    if "schema_version" in js_event and js_event["schema_version"] != k_schema_version:
        raise _Problem(k_code_invalid_event, "执行事件 schema_version 必须为 1")
    str_record = _require_business_id(js_event["record_id"], "record_id")
    js_producer = js_event["producer"]
    if not isinstance(js_producer, dict) or set(js_producer) != {"component", "version"}:
        raise _Problem(k_code_invalid_event,
                       "producer 必须恰好包含 component/version", str_record)
    str_component = _require_business_id(js_producer["component"], "producer.component")
    str_version = _require_business_id(js_producer["version"], "producer.version")
    n_seq = js_event["event_seq"]
    if isinstance(n_seq, bool) or not isinstance(n_seq, int) or n_seq < 1:
        raise _Problem(k_code_invalid_event, "event_seq 必须是正整数", str_record)
    str_type = js_event["event_type"]
    if str_type not in k_allowed_event_types:
        raise _Problem(k_code_invalid_event,
                       f"event_type 必须是 {', '.join(k_allowed_event_types)} 之一", str_record)
    v_summary_keys = {"reported_attempt_count", "reported_saved_count", "coverage",
                      "attempt_ids", "supersedes_report_id"}
    b_has_summary = any(key in js_event for key in v_summary_keys)
    opt_summary: Optional[dict] = None
    if b_has_summary:
        if str_type != "reported_done":
            raise _Problem(k_code_invalid_event,
                           "reported_done 汇总字段只允许出现在 reported_done 事件",
                           str_record)
        n_attempt = js_event.get("reported_attempt_count")
        n_saved = js_event.get("reported_saved_count")
        str_coverage = js_event.get("coverage")
        if (isinstance(n_attempt, bool) or not isinstance(n_attempt, int) or
                n_attempt < 0):
            raise _Problem(k_code_invalid_event,
                           "reported_attempt_count 必须是非负整数", str_record)
        if (isinstance(n_saved, bool) or not isinstance(n_saved, int) or
                n_saved < 0 or n_saved > n_attempt):
            raise _Problem(k_code_invalid_event,
                           "reported_saved_count 必须是 0..attempt 的整数", str_record)
        if str_coverage not in ("complete", "partial"):
            raise _Problem(k_code_invalid_event,
                           "coverage 必须是 complete/partial", str_record)
        opt_summary = {"reported_attempt_count": n_attempt,
                       "reported_saved_count": n_saved,
                       "coverage": str_coverage}
        if "attempt_ids" in js_event:
            v_attempt_ids = js_event["attempt_ids"]
            if not isinstance(v_attempt_ids, list) or len(v_attempt_ids) > 512:
                raise _Problem(k_code_invalid_event,
                               "attempt_ids 必须是不超过 512 项的数组", str_record)
            v_seen_ids = set()
            for str_attempt_id in v_attempt_ids:
                # identity 与引擎 ctValidText(…, 256, allow_slash=true) 同口径：
                # 非空、≤256 字节、无控制字符且互不重复。
                if not _is_business_id(str_attempt_id) or \
                        str_attempt_id in v_seen_ids:
                    raise _Problem(k_code_invalid_event,
                                   "attempt_ids 条目无效或重复", str_record)
                v_seen_ids.add(str_attempt_id)
            # complete 表示已枚举全部尝试；既然给了 total，长度必须与之一致。
            # partial/unknown 允许只列出部分 identity，不补造缺失项。
            if str_coverage == "complete" and len(v_attempt_ids) != n_attempt:
                raise _Problem(
                    k_code_invalid_event,
                    "coverage=complete 时 attempt_ids 长度必须等于 "
                    "reported_attempt_count", str_record)
            opt_summary["attempt_ids"] = list(v_attempt_ids)
        if "supersedes_report_id" in js_event:
            # 与引擎 collection_order_report.h 同口径：被替换报告身份必须是非空、
            # ≤256 字节、无控制字符的字符串，且不能指向事件自身。事件身份按
            # producer+record_id 由服务端裁决；当前报告是否确实等于该 ID、
            # event_seq/occurred_at 是否前进也只能在接收时由服务端判断。
            str_supersedes = _require_business_id(
                js_event["supersedes_report_id"], "supersedes_report_id")
            if str_supersedes == str_record:
                raise _Problem(k_code_invalid_event,
                               "supersedes_report_id 不能指向事件自身", str_record)
            opt_summary["supersedes_report_id"] = str_supersedes
    opt_cancel_request_id: Optional[str] = None
    if "cancel_request_id" in js_event:
        if str_type != "cancel_received":
            raise _Problem(k_code_invalid_event,
                           "cancel_request_id 只允许出现在 cancel_received 事件", str_record)
        opt_value = js_event["cancel_request_id"]
        if not isinstance(opt_value, str) or _re_transfer_id.fullmatch(opt_value) is None:
            raise _Problem(k_code_invalid_event,
                           "cancel_request_id 必须匹配 "
                           "^[A-Za-z0-9][A-Za-z0-9_-]{0,63}$", str_record)
        opt_cancel_request_id = opt_value
    if b_manifest:
        v_allowed = set(v_keys)
        if str_type == "cancel_received":
            v_allowed.add("cancel_request_id")
        if str_type == "reported_done":
            v_allowed |= v_summary_keys
        if not (v_keys.issubset(set(js_event)) and
                set(js_event).issubset(v_allowed)):
            raise _Problem(k_code_invalid_event, "manifest 执行事件字段不符合固定契约")
    str_occurred = _require_timestamp(js_event["occurred_at"], "occurred_at", k_code_invalid_event)
    str_operator = _require_business_id(js_event["operator_id"], "operator_id")
    str_robot = _require_business_id(js_event["robot_id"], "robot_id")
    js_ref = _require_ref(js_event["execution_order_ref"], "execution_order_id",
                          "execution_order_ref")
    if js_ref != js_order_ref:
        raise _Problem(k_code_invalid_event,
                       "执行事件的 execution_order_ref 与清单不一致", str_record)
    js_out = {
        "record_id": str_record,
        "producer": {"component": str_component, "version": str_version},
        "event_seq": n_seq,
        "event_type": str_type,
        "occurred_at": str_occurred,
        "operator_id": str_operator,
        "robot_id": str_robot,
        "execution_order_ref": js_ref,
    }
    if opt_cancel_request_id is not None:
        js_out["cancel_request_id"] = opt_cancel_request_id
    if opt_summary is not None:
        js_out.update(opt_summary)
    return js_out


def _validate_events(js_manifest: dict) -> None:
    if js_manifest["direction"] != "return":
        if "execution_events" in js_manifest:
            raise _Problem(k_code_invalid_manifest, "outbound manifest 不得声明 execution_events")
        if "outbound_transfer_id" in js_manifest:
            raise _Problem(k_code_invalid_manifest,
                           "outbound manifest 不得声明 outbound_transfer_id")
        return
    v_events = js_manifest.get("execution_events")
    if not isinstance(v_events, list):
        raise _Problem(k_code_invalid_manifest, "return manifest 缺少 execution_events 数组")
    if len(v_events) > k_max_events:
        raise _Problem(k_code_invalid_manifest, f"execution_events 超过 {k_max_events} 条上限")
    js_order_ref = js_manifest["execution_order_ref"]
    set_records = set()
    map_seq = {}
    for js_event in v_events:
        js_norm = _validate_event(js_event, js_order_ref, b_manifest=True)
        str_record = js_norm["record_id"]
        if str_record in set_records:
            raise _Problem(k_code_duplicate_record, "execution_events record_id 重复", str_record)
        set_records.add(str_record)
        n_seq = js_norm["event_seq"]
        if n_seq in map_seq:
            raise _Problem(k_code_duplicate_record,
                           "同一执行单的 event_seq 重复", str_record)
        map_seq[n_seq] = str_record


def _validate_manifest(js_manifest, str_expected_direction: Optional[str] = None) -> dict:
    if not isinstance(js_manifest, dict):
        raise _Problem(k_code_invalid_manifest, "manifest.json 必须是 JSON 对象")
    n_version = js_manifest.get("schema_version")
    if isinstance(n_version, bool) or n_version != k_schema_version:
        raise _Problem(k_code_invalid_manifest, "manifest.schema_version 必须为 1")
    str_direction = js_manifest.get("direction")
    if str_direction not in ("outbound", "return"):
        raise _Problem(k_code_invalid_manifest, "manifest.direction 必须是 outbound 或 return")
    if str_expected_direction is not None and str_direction != str_expected_direction:
        raise _Problem(k_code_invalid_manifest,
                       f"manifest.direction={str_direction!r}，期望 {str_expected_direction!r}")
    _require_transfer_id(js_manifest.get("transfer_id"), "manifest.transfer_id")
    _require_timestamp(js_manifest.get("created_at"), "manifest.created_at")
    _require_ref(js_manifest.get("collection_task_ref"), "collection_task_id",
                 "manifest.collection_task_ref")
    _require_ref(js_manifest.get("execution_order_ref"), "execution_order_id",
                 "manifest.execution_order_ref")
    map_files = _validate_file_entries(js_manifest)
    _validate_episodes(js_manifest, map_files)
    if str_direction == "outbound":
        set_paths = set(map_files)
        if set_paths != set(k_outbound_files):
            raise _Problem(k_code_invalid_manifest,
                           "outbound manifest.files 必须恰好是 tasks/task.json 与 orders/order.json")
    else:
        _require_transfer_id(js_manifest.get("outbound_transfer_id"),
                             "manifest.outbound_transfer_id")
    _validate_events(js_manifest)
    return js_manifest


# ---------------------------------------------------------------------------
# 目录核验
# ---------------------------------------------------------------------------

def _new_report() -> dict:
    return {
        "valid": False,
        "direction": None,
        "transfer_id": None,
        "files_checked": 0,
        "episodes_checked": 0,
        "events_checked": 0,
        "issues": [],
    }


def _add_issue(js_report: dict, str_code: str, str_message: str,
               opt_path: Optional[str] = None) -> None:
    str_path = opt_path if isinstance(opt_path, str) and _path_problem(opt_path) is None else None
    js_report["issues"].append({"code": str_code, "path": str_path,
                                "message": str_message})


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
        str_problem = _path_problem(str_rel)
        if str_problem is not None:
            raise _Problem(k_code_path_unsafe,
                           f"校验文件含非法路径: {str_problem}")
        if str_rel in map_out:
            raise _Problem(k_code_duplicate_path, "校验文件重复列出同一路径", str_rel)
        map_out[str_rel] = str_sha
    return map_out


def _walk_entries(path_root: Path, js_report: dict) -> set:
    """列出全部常规文件相对路径；符号链接/特殊文件直接记为问题。"""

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


def _verify_files(path_root: Path, js_manifest: dict, map_files: Dict[str, dict],
                  js_report: dict) -> set:
    path_checksums = path_root / k_checksums_name
    try:
        st_info = os.stat(path_checksums, follow_symlinks=False)
        if stat.S_ISLNK(st_info.st_mode) or not stat.S_ISREG(st_info.st_mode):
            raise _Problem(k_code_path_unsafe, "checksums.sha256 不是常规文件")
        by_checks = _read_bounded(path_checksums, k_max_manifest_bytes, "checksums.sha256",
                                  k_code_invalid_checksums)
        map_checks = _parse_checksums(by_checks.decode("utf-8"))
    except UnicodeDecodeError as exc:
        _add_issue(js_report, k_code_invalid_checksums,
                   f"checksums.sha256 不是合法 UTF-8: {exc}", k_checksums_name)
        return set()
    except _Problem as exc:
        _add_issue(js_report, exc.code, exc.message, k_checksums_name)
        return set()

    set_expected = set(map_files) | {k_manifest_name}
    if set(map_checks) != set_expected:
        v_missing = sorted(set_expected - set(map_checks))
        v_extra = sorted(set(map_checks) - set_expected)
        _add_issue(js_report, k_code_invalid_checksums,
                   f"checksums 覆盖集合与清单不一致：缺少 {v_missing[:5]}（共 {len(v_missing)}），"
                   f"多出 {v_extra[:5]}（共 {len(v_extra)}）")
    for str_rel, js_entry in map_files.items():
        if str_rel in map_checks and map_checks[str_rel] != js_entry["sha256"]:
            _add_issue(js_report, k_code_hash_mismatch,
                       "manifest.files 与 checksums.sha256 对同一路径声明了不同摘要", str_rel)
    path_manifest = path_root / k_manifest_name
    try:
        str_manifest_sha = _sha256_file(path_manifest)
    except OSError as exc:
        _add_issue(js_report, k_code_file_unreadable,
                   f"无法读取 manifest.json: {exc}", k_manifest_name)
        return set()
    if k_manifest_name in map_checks and map_checks[k_manifest_name] != str_manifest_sha:
        _add_issue(js_report, k_code_hash_mismatch,
                   "manifest.json 实际摘要与 checksums.sha256 不一致", k_manifest_name)

    set_verified = set()
    for str_rel, js_entry in map_files.items():
        try:
            path_file = _resolve_input_file(path_root, str_rel)
            n_actual = os.stat(path_file, follow_symlinks=False).st_size
            if n_actual != js_entry["size_bytes"]:
                raise _Problem(k_code_size_mismatch,
                               f"文件为 {n_actual} 字节，清单声明 "
                               f"{js_entry['size_bytes']} 字节", str_rel)
            str_actual = _sha256_file(path_file)
            if str_actual != js_entry["sha256"]:
                raise _Problem(k_code_hash_mismatch,
                               f"文件摘要为 {str_actual}，清单声明 "
                               f"{js_entry['sha256']}", str_rel)
        except _Problem as exc:
            _add_issue(js_report, exc.code, exc.message, str_rel)
            continue
        set_verified.add(str_rel)
    return set_verified


def _verify_outbound_requirements(path_root: Path, js_manifest: dict,
                                  set_verified: set, js_report: dict) -> None:
    """outbound 目录必须让内嵌 ref 与清单固定引用逐项一致。"""

    if js_manifest["direction"] != "outbound":
        return
    if not set(k_outbound_files).issubset(set_verified):
        return
    try:
        by_task = _read_bounded(_resolve_input_file(path_root, k_task_path),
                                k_max_requirement_bytes, k_task_path)
        by_order = _read_bounded(_resolve_input_file(path_root, k_order_path),
                                 k_max_requirement_bytes, k_order_path)
        js_task_ref, js_order_ref = _requirements_from_bytes(
            by_task, by_order, k_task_path, k_order_path)
    except _Problem as exc:
        _add_issue(js_report, exc.code, exc.message, exc.path)
        return
    if js_task_ref != js_manifest["collection_task_ref"]:
        _add_issue(js_report, k_code_invalid_reference,
                   "tasks/task.json 内嵌 ref 与 outbound manifest.collection_task_ref 不一致",
                   k_task_path)
    if js_order_ref != js_manifest["execution_order_ref"]:
        _add_issue(js_report, k_code_invalid_reference,
                   "orders/order.json 内嵌 ref 与 outbound manifest.execution_order_ref 不一致",
                   k_order_path)


def verify_directory(path_root: Path, str_expected_direction: Optional[str] = None) -> dict:
    """只读核验一个交接目录并返回报告；材料问题进 issues，不抛异常。"""

    path_root = Path(path_root)
    js_report = _new_report()
    if path_root.is_symlink() or not path_root.is_dir():
        _add_issue(js_report, k_code_path_unsafe, "交接目录不存在或是符号链接")
        return js_report
    path_manifest = path_root / k_manifest_name
    try:
        st_info = os.stat(path_manifest, follow_symlinks=False)
        if stat.S_ISLNK(st_info.st_mode) or not stat.S_ISREG(st_info.st_mode):
            raise _Problem(k_code_path_unsafe, "manifest.json 不是常规文件")
        js_manifest, _ = _load_json_file(path_manifest, "manifest.json", k_max_manifest_bytes)
        if isinstance(js_manifest, dict):
            js_report["direction"] = js_manifest.get("direction")
            if isinstance(js_manifest.get("transfer_id"), str):
                js_report["transfer_id"] = js_manifest.get("transfer_id")
        js_manifest = _validate_manifest(js_manifest, str_expected_direction)
    except FileNotFoundError:
        _add_issue(js_report, k_code_file_missing,
                   "交接目录缺少 manifest.json（批次清单是必需材料）", k_manifest_name)
        return js_report
    except _Problem as exc:
        _add_issue(js_report, exc.code, exc.message, exc.path or k_manifest_name)
        return js_report

    map_files = {js_entry["path"]: js_entry for js_entry in js_manifest["files"]}
    set_verified = _verify_files(path_root, js_manifest, map_files, js_report)
    _verify_outbound_requirements(path_root, js_manifest, set_verified, js_report)
    set_expected = set(map_files) | {k_manifest_name, k_checksums_name}
    set_actual = _walk_entries(path_root, js_report)
    for str_rel in sorted(set_actual - set_expected):
        _add_issue(js_report, k_code_unlisted_file,
                   "目录含清单未声明的文件，拒绝接收", str_rel)
    js_report["files_checked"] = len(set_verified)
    js_report["episodes_checked"] = len(js_manifest.get("episodes") or [])
    js_report["events_checked"] = len(js_manifest.get("execution_events") or [])
    js_report["valid"] = not js_report["issues"]
    return js_report


# ---------------------------------------------------------------------------
# unpack-issue：平台签发响应 -> outbound 目录
# ---------------------------------------------------------------------------

def _verify_envelope_map(map_files_in: Dict[str, str]) -> Tuple[dict, Dict[str, bytes]]:
    """在内存中核验签发响应的文件集合；返回 (manifest, 路径 -> 字节)。"""

    if not isinstance(map_files_in, dict) or not map_files_in:
        raise _Problem(k_code_invalid_envelope, "签发响应的 files 必须是非空对象")
    map_bytes: Dict[str, bytes] = {}
    for str_rel, str_text in map_files_in.items():
        str_problem = _path_problem(str_rel)
        if str_problem is not None:
            raise _Problem(k_code_path_unsafe,
                           f"签发响应路径不合法: {str_problem}",
                           str_rel if isinstance(str_rel, str) else None)
        if not isinstance(str_text, str):
            raise _Problem(k_code_invalid_envelope,
                           "签发响应的文件内容必须是 UTF-8 文本", str_rel)
        try:
            map_bytes[str_rel] = str_text.encode("utf-8")
        except UnicodeEncodeError as exc:
            raise _Problem(k_code_invalid_envelope,
                           f"文件内容不是合法 UTF-8: {exc}", str_rel) from exc
    _check_path_set(list(map_bytes), "签发响应")

    set_required = {k_manifest_name, k_checksums_name, *k_outbound_files}
    if set(map_bytes) != set_required:
        raise _Problem(k_code_invalid_envelope,
                       f"outbound 签发响应必须恰好包含 {sorted(set_required)}，"
                       f"实际 {sorted(map_bytes)}")
    js_manifest = _parse_json_bytes(map_bytes[k_manifest_name], "manifest.json",
                                    k_code_invalid_manifest)
    js_manifest = _validate_manifest(js_manifest, "outbound")
    map_files = {js_entry["path"]: js_entry for js_entry in js_manifest["files"]}
    if set(map_files) != set(k_outbound_files):
        raise _Problem(k_code_invalid_manifest,
                       "outbound manifest.files 必须恰好是 tasks/task.json 与 orders/order.json")
    for str_rel, js_entry in map_files.items():
        by_data = map_bytes[str_rel]
        if len(by_data) != js_entry["size_bytes"]:
            raise _Problem(k_code_size_mismatch,
                           f"文件为 {len(by_data)} 字节，清单声明 "
                           f"{js_entry['size_bytes']} 字节", str_rel)
        if _sha256_bytes(by_data) != js_entry["sha256"]:
            raise _Problem(k_code_hash_mismatch, "文件摘要与清单声明不一致", str_rel)
    map_checks = _parse_checksums(map_bytes[k_checksums_name].decode("utf-8"))
    set_expected = set(map_files) | {k_manifest_name}
    if set(map_checks) != set_expected:
        raise _Problem(k_code_invalid_checksums,
                       "checksums 覆盖集合与 outbound 清单不一致")
    if map_checks[k_manifest_name] != _sha256_bytes(map_bytes[k_manifest_name]):
        raise _Problem(k_code_hash_mismatch, "manifest.json 摘要与 checksums 不一致")
    for str_rel, js_entry in map_files.items():
        if map_checks.get(str_rel) != js_entry["sha256"]:
            raise _Problem(k_code_hash_mismatch,
                           "checksums 对文件的摘要与清单不一致", str_rel)
    js_task_ref, js_order_ref = _requirements_from_bytes(
        map_bytes[k_task_path], map_bytes[k_order_path], k_task_path, k_order_path)
    if js_task_ref != js_manifest["collection_task_ref"]:
        raise _Problem(k_code_invalid_reference,
                       "manifest.collection_task_ref 与 tasks/task.json 内嵌 ref 不一致")
    if js_order_ref != js_manifest["execution_order_ref"]:
        raise _Problem(k_code_invalid_reference,
                       "manifest.execution_order_ref 与 orders/order.json 内嵌 ref 不一致")
    return js_manifest, map_bytes


def unpack_issue_envelope(path_envelope: Path, path_output: Path) -> dict:
    """核验平台签发响应并在通过后创建 outbound 目录。"""

    js_report = _new_report()
    js_report["direction"] = "outbound"
    try:
        path_envelope = Path(path_envelope)
        st_info = os.stat(path_envelope, follow_symlinks=False)
        if stat.S_ISLNK(st_info.st_mode) or not stat.S_ISREG(st_info.st_mode):
            raise _Problem(k_code_path_unsafe, "--envelope 必须是常规文件")
        by_envelope = _read_bounded(path_envelope, k_max_envelope_bytes,
                                    "签发响应", k_code_invalid_envelope)
        js_envelope = _parse_json_bytes(by_envelope, "签发响应", k_code_invalid_envelope)
        if not isinstance(js_envelope, dict) or "files" not in js_envelope:
            raise _Problem(k_code_invalid_envelope, "签发响应必须是含 files 对象的 JSON")
        js_manifest, map_bytes = _verify_envelope_map(js_envelope["files"])
    except _Problem as exc:
        _add_issue(js_report, exc.code, exc.message, exc.path)
        return js_report

    js_report["transfer_id"] = js_manifest["transfer_id"]
    if os.path.lexists(path_output):
        _add_issue(js_report, k_code_output_exists,
                   f"输出目录已存在，拒绝覆盖: {path_output}")
        return js_report

    path_tmp: Optional[Path] = None
    b_moved = False
    try:
        path_tmp = Path(tempfile.mkdtemp(prefix="." + path_output.name + ".tmp.",
                                         dir=str(path_output.parent)))
        for str_rel, by_data in sorted(map_bytes.items()):
            path_dst = path_tmp.joinpath(*str_rel.split("/"))
            path_dst.parent.mkdir(parents=True, exist_ok=True)
            path_dst.write_bytes(by_data)
            if _sha256_file(path_dst) != _sha256_bytes(by_data):
                raise _Problem(k_code_write_failed,
                               f"写入后字节不一致: {str_rel}")
        js_self = verify_directory(path_tmp, "outbound")
        if not js_self["valid"]:
            return js_self
        if os.path.lexists(path_output):
            raise _Problem(k_code_output_exists,
                           f"输出目录在核验期间被创建，拒绝覆盖: {path_output}")
        os.rename(str(path_tmp), str(path_output))
        b_moved = True
        js_self["output"] = str(path_output)
        return js_self
    except _Problem as exc:
        _add_issue(js_report, exc.code, exc.message, exc.path)
        return js_report
    except OSError as exc:
        _add_issue(js_report, k_code_write_failed, f"写 outbound 目录失败: {exc}")
        return js_report
    finally:
        if path_tmp is not None and not b_moved:
            shutil.rmtree(path_tmp, ignore_errors=True)


# ---------------------------------------------------------------------------
# pack-return：固定要求 + Episode 描述 + 可选执行事件 -> return 目录
# ---------------------------------------------------------------------------

def _requirements_from_bytes(by_task: bytes, by_order: bytes,
                             str_task_what: str, str_order_what: str) -> Tuple[dict, dict]:
    """从签发要求文件里提取平台已冻结的 ``ref``；不按文件字节重算业务摘要。

    任务/执行单的 ``ref.sha256`` 是平台对要求正文的规范摘要（canonical JSON），与文件
    实际字节 SHA-256 是两个口径；后者只由 outbound manifest/checksums 逐字节核验。
    """

    js_task = _parse_json_bytes(by_task, str_task_what, k_code_invalid_reference)
    js_order = _parse_json_bytes(by_order, str_order_what, k_code_invalid_reference)
    if not isinstance(js_task, dict) or js_task.get("schema_version") != k_schema_version:
        raise _Problem(k_code_invalid_reference,
                       f"{str_task_what} 必须是 schema_version=1 的 JSON 对象")
    if not isinstance(js_order, dict) or js_order.get("schema_version") != k_schema_version:
        raise _Problem(k_code_invalid_reference,
                       f"{str_order_what} 必须是 schema_version=1 的 JSON 对象")
    str_task_id = _require_business_id(js_task.get("collection_task_id"),
                                       f"{str_task_what}.collection_task_id")
    n_task_rev = js_task.get("revision")
    if isinstance(n_task_rev, bool) or not isinstance(n_task_rev, int) or n_task_rev < 1:
        raise _Problem(k_code_invalid_reference,
                       f"{str_task_what}.revision 必须是正整数")
    str_order_id = _require_business_id(js_order.get("execution_order_id"),
                                        f"{str_order_what}.execution_order_id")
    n_order_rev = js_order.get("revision")
    if isinstance(n_order_rev, bool) or not isinstance(n_order_rev, int) or n_order_rev < 1:
        raise _Problem(k_code_invalid_reference,
                       f"{str_order_what}.revision 必须是正整数")

    js_task_ref = _require_ref(js_task.get("ref"), "collection_task_id",
                               f"{str_task_what}.ref")
    js_order_ref = _require_ref(js_order.get("ref"), "execution_order_id",
                                f"{str_order_what}.ref")
    if (js_task_ref["collection_task_id"] != str_task_id or
            js_task_ref["revision"] != n_task_rev):
        raise _Problem(k_code_invalid_reference,
                       f"{str_task_what}.ref 与文件身份/修订不一致")
    if (js_order_ref["execution_order_id"] != str_order_id or
            js_order_ref["revision"] != n_order_rev):
        raise _Problem(k_code_invalid_reference,
                       f"{str_order_what}.ref 与文件身份/修订不一致")

    js_declared = _require_ref(js_order.get("collection_task_ref"), "collection_task_id",
                               f"{str_order_what}.collection_task_ref")
    if js_declared != js_task_ref:
        raise _Problem(k_code_invalid_reference,
                       f"{str_order_what}.collection_task_ref 与任务文件内嵌 ref 不一致")
    str_order_task_id = _require_business_id(js_order.get("collection_task_id"),
                                             f"{str_order_what}.collection_task_id")
    if str_order_task_id != js_task_ref["collection_task_id"]:
        raise _Problem(k_code_invalid_reference,
                       f"{str_order_what}.collection_task_id 与任务文件内嵌 ref 不一致")
    return js_task_ref, js_order_ref


def _collect_episode_paths(v_explicit: Sequence[str], opt_dir: Optional[Path]) -> List[Path]:
    v_paths = [Path(str_path).expanduser() for str_path in v_explicit]
    if opt_dir is not None:
        try:
            with os.scandir(opt_dir) as it_entries:
                v_children = sorted(it_entries, key=lambda obj: obj.name)
        except OSError as exc:
            raise CollectionToolError(f"--episode-dir 无法列出: {exc}", k_exit_cli) from exc
        for obj_entry in v_children:
            try:
                st_info = os.stat(obj_entry.path, follow_symlinks=False)
            except OSError as exc:
                raise CollectionToolError(
                    f"--episode-dir 条目不可读: {obj_entry.path}: {exc}",
                    k_exit_cli) from exc
            if stat.S_ISLNK(st_info.st_mode):
                raise CollectionToolError(
                    f"--episode-dir 含符号链接，拒绝: {obj_entry.path}", k_exit_cli)
            if stat.S_ISREG(st_info.st_mode) and obj_entry.name.endswith(".json"):
                v_paths.append(Path(obj_entry.path))
    set_seen = set()
    for path_file in v_paths:
        str_key = os.path.realpath(path_file)
        if str_key in set_seen:
            raise CollectionToolError(f"Episode 描述文件重复指定: {path_file}", k_exit_cli)
        set_seen.add(str_key)
    return v_paths


def _load_episodes(v_paths: Sequence[Path], js_task_ref: dict, js_order_ref: dict):
    if len(v_paths) > k_max_episode_files:
        raise CollectionToolError(
            f"Episode 描述文件最多 {k_max_episode_files} 个，实际 {len(v_paths)}",
            k_exit_invalid)
    v_items = []
    n_total = 0
    for path_file in v_paths:
        try:
            st_info = os.stat(path_file, follow_symlinks=False)
        except OSError as exc:
            raise CollectionToolError(f"Episode 描述文件不可读: {path_file}: {exc}",
                                      k_exit_cli) from exc
        if stat.S_ISLNK(st_info.st_mode) or not stat.S_ISREG(st_info.st_mode):
            raise CollectionToolError(f"Episode 描述文件必须是常规文件: {path_file}",
                                      k_exit_invalid)
        if st_info.st_size > k_max_episode_file_bytes:
            raise CollectionToolError(
                f"Episode 描述文件超过 {k_max_episode_file_bytes} 字节上限: {path_file}",
                k_exit_invalid)
        by_data = _read_bounded(path_file, k_max_episode_file_bytes,
                                "Episode 描述文件", k_code_file_unreadable)
        n_total += len(by_data)
        if n_total > k_max_episode_total_bytes:
            raise CollectionToolError(
                f"Episode 描述文件合计超过 {k_max_episode_total_bytes} 字节上限",
                k_exit_invalid)
        js_episode = _parse_json_bytes(by_data, "Episode 描述文件", k_code_invalid_reference)
        if not isinstance(js_episode, dict):
            raise CollectionToolError(f"Episode 描述文件必须是 JSON 对象: {path_file}",
                                      k_exit_invalid)
        str_id = _require_business_id(js_episode.get("episode_id"),
                                      "episode_id（Episode 描述文件）")
        for str_key, js_ref in (("collection_task_ref", js_task_ref),
                                ("execution_order_ref", js_order_ref)):
            if str_key in js_episode:
                js_declared = _require_ref(js_episode[str_key],
                                           "collection_task_id" if str_key == "collection_task_ref"
                                           else "execution_order_id",
                                           f"episode.{str_key}")
                if js_declared != js_ref:
                    raise CollectionToolError(
                        f"Episode {str_id} 的 {str_key} 与签发要求不一致",
                        k_exit_invalid)
        v_items.append({"episode_id": str_id, "bytes": by_data,
                        "sha256": _sha256_bytes(by_data)})
    set_ids = set()
    for js_item in v_items:
        if js_item["episode_id"] in set_ids:
            raise CollectionToolError(
                f"episode_id 重复: {js_item['episode_id']}", k_exit_invalid)
        set_ids.add(js_item["episode_id"])
    # 按 episode_id 的 UTF-8 字节排序；输出名只取决于集合，不依赖命令行顺序。
    v_items.sort(key=lambda js_item: js_item["episode_id"].encode("utf-8"))
    return v_items


def _load_events_file(path_file: Path, js_order_ref: dict) -> List[dict]:
    try:
        st_info = os.stat(path_file, follow_symlinks=False)
    except OSError as exc:
        raise CollectionToolError(f"执行事件文件不可读: {path_file}: {exc}",
                                  k_exit_cli) from exc
    if stat.S_ISLNK(st_info.st_mode) or not stat.S_ISREG(st_info.st_mode):
        raise CollectionToolError(f"执行事件文件必须是常规文件: {path_file}", k_exit_invalid)
    by_data = _read_bounded(path_file, k_max_events_bytes, "执行事件文件",
                            k_code_file_unreadable)
    v_raw: List[object] = []
    str_suffix = path_file.suffix.lower()
    if str_suffix == ".jsonl":
        try:
            str_text = by_data.decode("utf-8")
        except UnicodeDecodeError as exc:
            raise CollectionToolError(
                f"执行事件 JSONL 不是合法 UTF-8: {exc}", k_exit_invalid) from exc
        for str_line in str_text.split("\n"):
            str_line = str_line.rstrip("\r")
            if str_line == "":
                continue
            v_raw.append(_parse_json_bytes(str_line.encode("utf-8"),
                                           "执行事件行", k_code_invalid_event))
    else:
        js_value = _parse_json_bytes(by_data, "执行事件文件", k_code_invalid_event)
        v_raw = js_value if isinstance(js_value, list) else [js_value]
    v_out = []
    for js_event in v_raw:
        v_out.append(_validate_event(js_event, js_order_ref))
    return v_out


def _read_requirement_file(path_file: Path, str_what: str) -> bytes:
    try:
        st_info = os.stat(path_file, follow_symlinks=False)
    except OSError as exc:
        raise CollectionToolError(f"{str_what} 不可读: {path_file}: {exc}",
                                  k_exit_cli) from exc
    if stat.S_ISLNK(st_info.st_mode) or not stat.S_ISREG(st_info.st_mode):
        raise CollectionToolError(f"{str_what} 必须是常规文件: {path_file}", k_exit_cli)
    return _read_bounded(path_file, k_max_requirement_bytes, str_what,
                         k_code_file_unreadable)


def pack_return(path_output: Path, str_transfer_id: str, str_created_at: str,
                opt_input: Optional[Path], opt_task: Optional[Path],
                opt_order: Optional[Path], v_episode_paths: Sequence[Path],
                v_event_paths: Sequence[Path],
                opt_outbound_transfer_id: Optional[str],
                opt_refs: Optional[Tuple[dict, dict]] = None) -> dict:
    """生成 return 交接目录；固定引用从签发要求内嵌 ref 提取并逐字传递。

    ``opt_refs`` 供已核验过签发要求的上层（如 collection capture）直接传入
    ``(collection_task_ref, execution_order_ref)``；仍然要求是规范固定引用，不按字节重算。
    """

    js_report = _new_report()
    js_report["direction"] = "return"
    js_report["transfer_id"] = str_transfer_id
    try:
        _require_transfer_id(str_transfer_id, "--transfer-id")
        _require_timestamp(str_created_at, "--created-at")
        if opt_input is not None:
            if opt_task is not None or opt_order is not None or opt_refs is not None:
                raise CollectionToolError(
                    "--input 与 --task/--order/opt_refs 不能同时使用", k_exit_cli)
            if _is_within(path_output, opt_input) or _is_within(opt_input, path_output):
                raise CollectionToolError(
                    "--output 不得与 --input 目录互相包含（避免把交付目录建进材料目录或反过来）",
                    k_exit_cli)
            js_out = verify_directory(opt_input, "outbound")
            if not js_out["valid"]:
                js_report["issues"].extend(js_out["issues"])
                return js_report
            path_task = opt_input / k_task_path
            path_order = opt_input / k_order_path
            js_out_manifest, _ = _load_json_file(opt_input / k_manifest_name,
                                                  "manifest.json", k_max_manifest_bytes)
            str_out_id = js_out_manifest["transfer_id"]
            if opt_outbound_transfer_id is not None and opt_outbound_transfer_id != str_out_id:
                raise _Problem(k_code_invalid_reference,
                               "--outbound-transfer-id 与 --input 的 manifest 不一致")
            str_outbound_transfer_id = str_out_id
            by_task = _read_requirement_file(path_task, "--task")
            by_order = _read_requirement_file(path_order, "--order")
            js_task_ref, js_order_ref = _requirements_from_bytes(
                by_task, by_order, "--task", "--order")
            if (js_task_ref != js_out_manifest["collection_task_ref"] or
                    js_order_ref != js_out_manifest["execution_order_ref"]):
                raise _Problem(k_code_invalid_reference,
                               "签发要求文件在核验后发生变化，拒绝按已变化内容打包")
        elif opt_refs is not None:
            if opt_task is not None or opt_order is not None:
                raise CollectionToolError(
                    "opt_refs 与 --task/--order 不能同时使用", k_exit_cli)
            js_task_ref = _require_ref(opt_refs[0], "collection_task_id",
                                       "collection_task_ref")
            js_order_ref = _require_ref(opt_refs[1], "execution_order_id",
                                        "execution_order_ref")
            if opt_outbound_transfer_id is None:
                raise CollectionToolError(
                    "使用已核验 refs 时必须提供 --outbound-transfer-id", k_exit_cli)
            str_outbound_transfer_id = opt_outbound_transfer_id
        else:
            if opt_task is None or opt_order is None:
                raise CollectionToolError(
                    "需要 --input，或同时提供 --task 与 --order", k_exit_cli)
            path_task, path_order = opt_task, opt_order
            if opt_outbound_transfer_id is None:
                raise CollectionToolError(
                    "无 --input 时必须提供 --outbound-transfer-id", k_exit_cli)
            str_outbound_transfer_id = opt_outbound_transfer_id
            by_task = _read_requirement_file(path_task, "--task")
            by_order = _read_requirement_file(path_order, "--order")
            js_task_ref, js_order_ref = _requirements_from_bytes(
                by_task, by_order, "--task", "--order")
        _require_transfer_id(str_outbound_transfer_id, "--outbound-transfer-id")
        js_report["collection_task_ref"] = js_task_ref
        js_report["execution_order_ref"] = js_order_ref

        v_episodes = _load_episodes(v_episode_paths, js_task_ref, js_order_ref)
        v_events: List[dict] = []
        for path_event in v_event_paths:
            v_events.extend(_load_events_file(path_event, js_order_ref))
        set_records = set()
        map_seq = {}
        for js_event in v_events:
            if js_event["record_id"] in set_records:
                raise CollectionToolError(
                    f"执行事件 record_id 重复: {js_event['record_id']}", k_exit_invalid)
            set_records.add(js_event["record_id"])
            if js_event["event_seq"] in map_seq:
                raise CollectionToolError(
                    f"同一执行单的 event_seq 重复: {js_event['event_seq']}",
                    k_exit_invalid)
            map_seq[js_event["event_seq"]] = js_event["record_id"]
        if len(v_events) > k_max_events:
            raise CollectionToolError(
                f"执行事件超过 {k_max_events} 条上限", k_exit_invalid)
        v_events.sort(key=lambda js_event: (js_event["event_seq"], js_event["record_id"]))
    except _Problem as exc:
        _add_issue(js_report, exc.code, exc.message, exc.path)
        return js_report

    v_file_entries = []
    v_episode_entries = []
    for n_index, js_item in enumerate(v_episodes, start=1):
        str_rel = f"episodes/episode-{n_index:04d}.json"
        v_file_entries.append({"path": str_rel, "size_bytes": len(js_item["bytes"]),
                               "sha256": js_item["sha256"]})
        v_episode_entries.append({"episode_id": js_item["episode_id"], "path": str_rel,
                                  "sha256": js_item["sha256"]})
    v_file_entries.sort(key=lambda js_entry: js_entry["path"].encode("utf-8"))

    js_manifest = {
        "schema_version": k_schema_version,
        "direction": "return",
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
    map_checks = {js_entry["path"]: js_entry["sha256"] for js_entry in v_file_entries}
    map_checks[k_manifest_name] = _sha256_bytes(by_manifest)
    by_checksums = ("\n".join(f"{map_checks[str_rel]}  {str_rel}"
                              for str_rel in sorted(map_checks)) + "\n").encode("utf-8")

    if os.path.lexists(path_output):
        _add_issue(js_report, k_code_output_exists,
                   f"输出目录已存在，拒绝覆盖: {path_output}")
        return js_report
    path_tmp: Optional[Path] = None
    b_moved = False
    try:
        path_tmp = Path(tempfile.mkdtemp(prefix="." + path_output.name + ".tmp.",
                                         dir=str(path_output.parent)))
        for n_index, js_item in enumerate(v_episodes, start=1):
            path_dst = path_tmp / "episodes" / f"episode-{n_index:04d}.json"
            path_dst.parent.mkdir(parents=True, exist_ok=True)
            path_dst.write_bytes(js_item["bytes"])
            if _sha256_file(path_dst) != js_item["sha256"]:
                raise _Problem(k_code_write_failed,
                               f"Episode 写入后字节不一致: {path_dst.name}")
        (path_tmp / k_manifest_name).write_bytes(by_manifest)
        (path_tmp / k_checksums_name).write_bytes(by_checksums)
        js_self = verify_directory(path_tmp, "return")
        if not js_self["valid"]:
            return js_self
        if os.path.lexists(path_output):
            raise _Problem(k_code_output_exists,
                           f"输出目录在打包期间被创建，拒绝覆盖: {path_output}")
        os.rename(str(path_tmp), str(path_output))
        b_moved = True
        js_self["output"] = str(path_output)
        return js_self
    except _Problem as exc:
        _add_issue(js_report, exc.code, exc.message, exc.path)
        return js_report
    except OSError as exc:
        _add_issue(js_report, k_code_write_failed, f"写 return 目录失败: {exc}")
        return js_report
    finally:
        if path_tmp is not None and not b_moved:
            shutil.rmtree(path_tmp, ignore_errors=True)


# ---------------------------------------------------------------------------
# CLI 入口
# ---------------------------------------------------------------------------

def _require_input_dir(opt_value, str_what: str) -> Path:
    if not isinstance(opt_value, str) or opt_value == "":
        raise CollectionToolError(f"需要 {str_what} <目录>", k_exit_cli)
    path_dir = Path(opt_value).expanduser()
    if path_dir.is_symlink() or not path_dir.is_dir():
        raise CollectionToolError(f"{str_what} 不是已存在的目录: {path_dir}", k_exit_cli)
    return path_dir.resolve()


def _require_input_file(opt_value, str_what: str) -> Path:
    if not isinstance(opt_value, str) or opt_value == "":
        raise CollectionToolError(f"需要 {str_what} <文件>", k_exit_cli)
    path_file = Path(opt_value).expanduser()
    try:
        st_info = os.stat(path_file, follow_symlinks=False)
    except OSError as exc:
        raise CollectionToolError(f"{str_what} 不可读: {path_file}: {exc}",
                                  k_exit_cli) from exc
    if stat.S_ISLNK(st_info.st_mode) or not stat.S_ISREG(st_info.st_mode):
        raise CollectionToolError(f"{str_what} 必须是常规文件: {path_file}", k_exit_cli)
    return path_file.resolve()


def _require_output_dir(opt_value, str_what: str = "--output") -> Path:
    if not isinstance(opt_value, str) or opt_value in ("", "."):
        raise CollectionToolError(f"需要 {str_what} <新目录>", k_exit_cli)
    path_out = Path(opt_value).expanduser().resolve()
    if path_out == path_out.parent:
        raise CollectionToolError(f"{str_what} 不能是文件系统根目录: {path_out}", k_exit_cli)
    if not path_out.parent.is_dir():
        raise CollectionToolError(
            f"{str_what} 的父目录不存在，无法创建兄弟临时目录: {path_out.parent}",
            k_exit_cli)
    return path_out


def _require_timestamp_cli(opt_value, str_what: str) -> str:
    if not _is_timestamp(opt_value):
        raise CollectionToolError(
            f"需要 {str_what}（RFC 3339，带时区）: {opt_value!r}", k_exit_cli)
    return opt_value


def _require_transfer_id_cli(opt_value, str_what: str) -> str:
    if not isinstance(opt_value, str) or _re_transfer_id.fullmatch(opt_value) is None:
        raise CollectionToolError(
            f"{str_what} 必须匹配 ^[A-Za-z0-9][A-Za-z0-9_-]{{0,63}}$: {opt_value!r}",
            k_exit_cli)
    return opt_value


def _print_report(js_report: dict, b_json: bool) -> None:
    if b_json:
        print(json.dumps(js_report, ensure_ascii=False))
        return
    str_state = "通过" if js_report["valid"] else "未通过"
    print(f"采集交接核验：{str_state}")
    print(f"direction: {js_report['direction'] or '（未知）'}；"
          f"transfer_id: {js_report['transfer_id'] or '（未知）'}")
    print(f"files_checked: {js_report['files_checked']}；"
          f"episodes_checked: {js_report['episodes_checked']}；"
          f"events_checked: {js_report['events_checked']}")
    v_issues = js_report["issues"]
    print(f"问题 issues（{len(v_issues)}）:")
    for js_item in v_issues:
        print(f"  - [{js_item['code']}] {js_item['path'] or '-'}: {js_item['message']}")
    if js_report["valid"]:
        print("说明：通过只表示本批格式/完整性；不代表采集成功、任务验收合格或已入库。")


def cmd_collection_unpack_issue(args) -> int:
    path_envelope = _require_input_file(getattr(args, "envelope", None), "--envelope")
    path_output = _require_output_dir(getattr(args, "output", None))
    js_report = unpack_issue_envelope(path_envelope, path_output)
    _print_report(js_report, bool(getattr(args, "json", False)))
    return k_exit_ok if js_report["valid"] else k_exit_invalid


def cmd_collection_verify(args) -> int:
    path_input = _require_input_dir(getattr(args, "input", None), "--input")
    str_direction = getattr(args, "direction", "auto")
    js_report = verify_directory(path_input, None if str_direction == "auto" else str_direction)
    _print_report(js_report, bool(getattr(args, "json", False)))
    return k_exit_ok if js_report["valid"] else k_exit_invalid


def cmd_collection_pack_return(args) -> int:
    str_transfer_id = _require_transfer_id_cli(getattr(args, "transfer_id", None),
                                               "--transfer-id")
    str_created_at = _require_timestamp_cli(getattr(args, "created_at", None), "--created-at")
    path_output = _require_output_dir(getattr(args, "output", None))
    opt_input = (None if getattr(args, "input", None) is None
                 else _require_input_dir(args.input, "--input"))
    opt_task = (None if getattr(args, "task", None) is None
                else _require_input_file(args.task, "--task"))
    opt_order = (None if getattr(args, "order", None) is None
                 else _require_input_file(args.order, "--order"))
    opt_episode_dir = (None if getattr(args, "episode_dir", None) is None
                       else _require_input_dir(args.episode_dir, "--episode-dir"))
    v_episode_paths = _collect_episode_paths(getattr(args, "episode", None) or [],
                                             opt_episode_dir)
    v_event_paths = [Path(str_path).expanduser()
                     for str_path in (getattr(args, "events", None) or [])]
    str_outbound_id = getattr(args, "outbound_transfer_id", None)
    if str_outbound_id is not None:
        str_outbound_id = _require_transfer_id_cli(str_outbound_id,
                                                   "--outbound-transfer-id")
    js_report = pack_return(path_output, str_transfer_id, str_created_at, opt_input,
                            opt_task, opt_order, v_episode_paths, v_event_paths,
                            str_outbound_id)
    _print_report(js_report, bool(getattr(args, "json", False)))
    if not getattr(args, "json", False) and js_report["valid"] and js_report.get("output"):
        print(f"已生成 return 交接目录: {js_report['output']}")
    return k_exit_ok if js_report["valid"] else k_exit_invalid


def normalize_execution_event(js_event, js_order_ref: dict) -> dict:
    """校验并规范化一条执行事件（供 capture 模块复用同一事件契约）。"""

    return _validate_event(js_event, js_order_ref)


__all__ = ["CollectionToolError", "cmd_collection_pack_return",
           "cmd_collection_unpack_issue", "cmd_collection_verify",
           "normalize_execution_event", "pack_return",
           "unpack_issue_envelope", "verify_directory"]
