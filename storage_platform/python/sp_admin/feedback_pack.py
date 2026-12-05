"""线上反馈批次离线打包：sp-admin feedback pack。

见 docs/online-episode-feedback-design.md §4.1–§4.3。机器侧/摆渡端把**已经存在**的
录制与操作员事实 ``episode_summaries.jsonl`` 和操作员显式选定的元数据、原始 HDF5、
日志整理成 §4 的 v1 交接批次。本工具只做文件复制、派生交付方式与核验：

- 不联网、不控制机器人、不读 HDF5 内容，也不从文件名、``result_raw``、
  ``control_mode``/``gate`` 或文件修改时间推断任务结果、控制来源或时间；
- 不生成事实；缺失的稳定身份、时间、结果、模型/部署身份按输入如实保留；
- 不修改源目录，不覆盖已有输出；先在兄弟临时目录完成复制，用与接收端相同的
  ``feedback_bundle.verify_bundle`` 严格核验，通过后才原子改名发布。

支持的命令面（与 cli 注册一致）：

    sp-admin feedback pack --source <DIR> --entries <FILE> \
        --transfer-id <ID> --created-at <RFC3339> --output <NEWDIR> [--json]

``--source`` 必须包含 ``episode_summaries.jsonl``；entries 中的相对路径相对它解析。
``--entries`` 是显式交付清单（不是事实来源），根对象固定为
``{"schema_version": 1, "episodes": [...]}``，每个条目支持
``episode_id``、``metadata_path``、``raw_path``、``log_paths``、``pending_full``。
每个摘要 ``episode_id`` 必须恰好有一个条目，反之亦然。

交付方式按 §2 从摘要中可靠的 ``recording_status``/``outcome``/``events`` 派生；
操作员可在摘要行或条目里显式声明 ``pending_full``（仅用于本应 ``full`` 的已保存异常
项因容量暂不携带原始文件）。所有其他声明与派生不一致时拒绝打包。
"""

from __future__ import annotations

import hashlib
import json
import os
import re
import shutil
import stat
import tempfile
from pathlib import Path
from typing import Dict, List, Optional, Set, Tuple

from .common import AdminError
from . import feedback_bundle as fb

k_exit_ok = 0
k_exit_invalid = 1
k_exit_cli = 2

k_kind = "online_feedback_exchange"
k_max_entries_bytes = 8 * 1024 * 1024

k_code_invalid_entries = "INVALID_ENTRIES"
k_code_invalid_facts = "INVALID_FACTS"
k_code_invalid_metadata = "INVALID_METADATA"
k_code_invalid_reference = "INVALID_REFERENCE"
k_code_path_unsafe = "PATH_UNSAFE"
k_code_path_conflict = "PATH_CONFLICT"
k_code_file_missing = "FILE_MISSING"
k_code_file_unreadable = "FILE_UNREADABLE"
k_code_file_too_large = "FILE_TOO_LARGE"
k_code_file_changed = "FILE_CHANGED"
k_code_classification = "CLASSIFICATION_CONFLICT"
k_code_output_exists = "OUTPUT_EXISTS"
k_code_write_failed = "WRITE_FAILED"
k_code_verify_failed = "VERIFY_FAILED"

k_entry_keys = frozenset((
    "episode_id", "metadata_path", "raw_path", "log_paths", "pending_full",
))
k_root_keys = frozenset(("schema_version", "episodes"))
k_reserved_names = frozenset((
    fb.k_manifest_name, fb.k_checksums_name, fb.k_summaries_name,
))


class FeedbackPackError(AdminError):
    """面向操作者的错误；1=材料/输出条件不满足，2=命令行/环境错误。"""

    def __init__(self, str_message: str, n_exit_code: int = k_exit_cli) -> None:
        super().__init__(str_message)
        self.n_exit_code = n_exit_code


class _Problem(Exception):
    """内部失败：带稳定 code、可读消息与可选相对路径，汇总为报告 issue。"""

    def __init__(self, str_code: str, str_message: str,
                 opt_path: Optional[str] = None) -> None:
        self.code = str_code
        self.message = str_message
        self.path = opt_path


# ---------------------------------------------------------------------------
# 报告与通用校验
# ---------------------------------------------------------------------------

def _new_report() -> dict:
    return {
        "valid": False,
        "kind": k_kind,
        "transfer_id": None,
        "manifest_sha256": None,
        "output": None,
        "files_checked": 0,
        "episodes_checked": 0,
        "episodes": [],
        "issues": [],
    }


def _add_issue(js_report: dict, str_code: str, str_message: str,
               opt_path: Optional[str] = None) -> None:
    js_report["issues"].append({
        "code": str_code,
        "path": opt_path,
        "message": str_message,
    })


def _require_transfer_id(opt_value) -> str:
    # 与 collection_capture / CLI 网关语法保持一致，避免生成无法发布的 transfer。
    if not isinstance(opt_value, str) or re.fullmatch(
            r"[A-Za-z0-9][A-Za-z0-9_-]{0,63}", opt_value) is None:
        raise _Problem(k_code_invalid_reference,
                       f"transfer_id 必须匹配 ^[A-Za-z0-9][A-Za-z0-9_-]{{0,63}}$: "
                       f"{opt_value!r}")
    return opt_value


def _require_created_at(opt_value) -> str:
    if not fb._is_timestamp(opt_value):
        raise _Problem(k_code_invalid_reference,
                       f"created_at 必须是带时区 RFC3339 时间: {opt_value!r}")
    return opt_value


def _pretty_bytes(js_value) -> bytes:
    return (json.dumps(js_value, indent=2, sort_keys=True, ensure_ascii=False)
            + "\n").encode("utf-8")


def _is_within(path_child: Path, path_parent: Path) -> bool:
    try:
        path_child.relative_to(path_parent)
    except ValueError:
        return False
    return True


# ---------------------------------------------------------------------------
# entries 描述文件
# ---------------------------------------------------------------------------

def _normalize_entries(js_entries) -> List[dict]:
    """严格解析显式交付清单；未知字段/重复身份/非法路径一律拒绝。"""

    if not isinstance(js_entries, dict):
        raise _Problem(k_code_invalid_entries, "entries 根必须是 JSON 对象")
    if set(js_entries) != k_root_keys:
        v_missing = sorted(k_root_keys - set(js_entries))
        v_unknown = sorted(set(js_entries) - k_root_keys)
        raise _Problem(
            k_code_invalid_entries,
            f"entries 根字段必须恰为 schema_version/episodes；缺少 {v_missing}，"
            f"未知 {v_unknown}")

    n_version = js_entries.get("schema_version")
    if isinstance(n_version, bool) or not isinstance(n_version, int) or n_version != 1:
        raise _Problem(k_code_invalid_entries, "entries.schema_version 必须是整数 1")

    v_raw_episodes = js_entries.get("episodes")
    if not isinstance(v_raw_episodes, list):
        raise _Problem(k_code_invalid_entries, "entries.episodes 必须是数组")
    if len(v_raw_episodes) > fb.k_max_episodes:
        raise _Problem(k_code_invalid_entries,
                       f"entries.episodes 超过 {fb.k_max_episodes} 条上限")
    if not v_raw_episodes:
        raise _Problem(k_code_invalid_entries, "entries.episodes 不能为空")

    lst_entries: List[dict] = []
    set_episode_ids: Set[str] = set()
    for n_index, js_entry in enumerate(v_raw_episodes):
        str_what = f"entries.episodes[{n_index}]"
        if not isinstance(js_entry, dict):
            raise _Problem(k_code_invalid_entries, f"{str_what} 必须是对象")
        set_unknown = set(js_entry) - k_entry_keys
        if set_unknown:
            raise _Problem(k_code_invalid_entries,
                           f"{str_what} 含未知字段: {sorted(set_unknown)}")
        try:
            str_episode_id = fb._validate_business_id(
                js_entry.get("episode_id"), f"{str_what}.episode_id",
                fb.k_max_episode_id_bytes)
            opt_metadata = fb._optional_rel_path(
                js_entry.get("metadata_path"), f"{str_what}.metadata_path")
            opt_raw = fb._optional_rel_path(
                js_entry.get("raw_path"), f"{str_what}.raw_path")
            lst_logs = fb._optional_rel_path_list(
                js_entry.get("log_paths"), f"{str_what}.log_paths")
        except fb.FeedbackBundleError as exc:
            raise _Problem(k_code_invalid_entries, f"{str_what}: {exc}") from exc
        b_pending = js_entry.get("pending_full", False)
        if not isinstance(b_pending, bool):
            raise _Problem(k_code_invalid_entries,
                           f"{str_what}.pending_full 必须是布尔值")

        if str_episode_id in set_episode_ids:
            raise _Problem(k_code_invalid_entries,
                           f"entries 重复 episode_id: {str_episode_id}")
        set_episode_ids.add(str_episode_id)

        for str_rel in [opt_metadata, opt_raw, *lst_logs]:
            if str_rel is None:
                continue
            if str_rel in k_reserved_names:
                raise _Problem(
                    k_code_invalid_entries,
                    f"{str_what} 不得引用由打包器生成的文件: {str_rel}", str_rel)

        if opt_metadata is not None:
            if "metadata" not in opt_metadata.split("/"):
                raise _Problem(
                    k_code_invalid_entries,
                    f"{str_what}.metadata_path 应位于 metadata/ 目录: {opt_metadata}",
                    opt_metadata)
            if fb._is_raw_path(opt_metadata):
                raise _Problem(
                    k_code_invalid_entries,
                    f"{str_what}.metadata_path 不能是原始产物: {opt_metadata}",
                    opt_metadata)
        if opt_raw is not None:
            str_lower = opt_raw.lower()
            if not (str_lower.endswith(".h5") or str_lower.endswith(".hdf5")):
                raise _Problem(
                    k_code_invalid_entries,
                    f"{str_what}.raw_path 必须是 .h5/.hdf5 文件: {opt_raw}", opt_raw)
            if not fb._is_raw_path(opt_raw):
                raise _Problem(
                    k_code_invalid_entries,
                    f"{str_what}.raw_path 应位于 raw/ 目录: {opt_raw}", opt_raw)
        for str_log in lst_logs:
            if not fb._is_log_path(str_log):
                raise _Problem(
                    k_code_invalid_entries,
                    f"{str_what}.log_paths 应位于 logs/ 目录: {str_log}", str_log)
            if fb._is_raw_path(str_log):
                raise _Problem(
                    k_code_invalid_entries,
                    f"{str_what}.log_paths 不能是原始产物: {str_log}", str_log)

        lst_entries.append({
            "episode_id": str_episode_id,
            "metadata_path": opt_metadata,
            "raw_path": opt_raw,
            "log_paths": lst_logs,
            "pending_full": b_pending,
        })
    return lst_entries


# ---------------------------------------------------------------------------
# 事实（episode_summaries.jsonl）
# ---------------------------------------------------------------------------

def _load_facts(path_source: Path) -> Dict[str, dict]:
    """读取并严格校验录制/操作员事实；不从 HDF5 或文件名补事实。"""

    try:
        by_data = fb._read_file_bytes(path_source / fb.k_summaries_name,
                                      fb.k_summaries_name, fb.k_max_record_bytes)
        lst_rows, lst_line_issues = fb._parse_jsonl_bytes(by_data, fb.k_summaries_name)
    except fb.FeedbackBundleError as exc:
        raise _Problem(k_code_invalid_facts, str(exc), fb.k_summaries_name) from exc
    if lst_line_issues:
        raise _Problem(k_code_invalid_facts, "; ".join(lst_line_issues),
                       fb.k_summaries_name)

    map_facts: Dict[str, dict] = {}
    for n_line, js_row in lst_rows:
        str_what = f"{fb.k_summaries_name} 第 {n_line} 行"
        if not isinstance(js_row, dict):
            raise _Problem(k_code_invalid_facts, f"{str_what} 不是 JSON 对象",
                           fb.k_summaries_name)
        norm, lst_reasons = fb._check_common_record(js_row, str_what, False)
        if lst_reasons:
            raise _Problem(k_code_invalid_facts,
                           f"{str_what} 字段无效: " + "; ".join(lst_reasons),
                           fb.k_summaries_name)
        str_episode_id = norm.get("episode_id")
        lst_identity = fb._check_episode_identity(norm, str_episode_id)
        if lst_identity:
            raise _Problem(k_code_invalid_facts,
                           f"{str_what} 身份无效: " + "; ".join(lst_identity),
                           fb.k_summaries_name)
        if str_episode_id in map_facts:
            raise _Problem(k_code_invalid_facts,
                           f"摘要重复 episode_id: {str_episode_id}",
                           fb.k_summaries_name)
        map_facts[str_episode_id] = {
            "record": js_row,
            "fields": norm,
            "line": n_line,
        }
    if not map_facts:
        raise _Problem(k_code_invalid_facts, "摘要没有可用 episode", fb.k_summaries_name)
    return map_facts


def _require_same_episode_sets(map_facts: Dict[str, dict],
                               lst_entries: List[dict]) -> None:
    set_fact_ids = set(map_facts)
    set_entry_ids = {js_entry["episode_id"] for js_entry in lst_entries}
    if set_fact_ids == set_entry_ids:
        return
    v_missing = sorted(set_fact_ids - set_entry_ids)
    v_extra = sorted(set_entry_ids - set_fact_ids)
    raise _Problem(
        k_code_invalid_reference,
        f"entries 与摘要 episode 集合不一致；摘要缺条目 {v_missing}，"
        f"条目缺摘要 {v_extra}")


# ---------------------------------------------------------------------------
# 交付方式派生与路径选择
# ---------------------------------------------------------------------------

def _derive_delivery(norm: dict) -> str:
    """§2：只用摘要中可靠的保存状态、人工结果与已记录事件派生。"""

    if norm.get("recording_status") == "not_saved":
        return "logs_only"
    lst_events = norm.get("events")
    b_has_events = isinstance(lst_events, list) and len(lst_events) > 0
    b_anomaly = b_has_events or norm.get("outcome") in ("failure", "partial_success")
    return "full" if b_anomaly else "summary_only"


def _resolve_delivery(str_derived: str, opt_declared, b_entry_pending: bool,
                      str_episode_id: str) -> str:
    """保留操作员显式 pending_full；其余声明必须与 §2 派生一致。"""

    str_mode = str_derived
    if opt_declared is not None:
        if opt_declared == str_derived:
            pass
        elif opt_declared == "pending_full" and str_derived == "full":
            str_mode = "pending_full"
        else:
            raise _Problem(
                k_code_classification,
                f"{str_episode_id}: 摘要声明 delivery_mode={opt_declared} 与 §2 "
                f"派生 {str_derived} 不一致")
    if b_entry_pending:
        if str_mode == "full":
            str_mode = "pending_full"
        elif str_mode == "pending_full":
            pass
        else:
            raise _Problem(
                k_code_classification,
                f"{str_episode_id}: pending_full 只适用于本应 full 的已保存异常尝试"
                f"（当前派生 {str_derived}）")
    return str_mode


def _check_mode_paths(js_entry: dict, str_mode: str) -> None:
    str_episode_id = js_entry["episode_id"]
    opt_metadata = js_entry["metadata_path"]
    opt_raw = js_entry["raw_path"]
    lst_logs = js_entry["log_paths"]

    if str_mode == "full":
        if opt_metadata is None:
            raise _Problem(k_code_invalid_reference,
                           f"{str_episode_id}: full 交付缺少 metadata_path")
        if opt_raw is None:
            raise _Problem(k_code_invalid_reference,
                           f"{str_episode_id}: full 交付缺少 raw_path")
    if opt_raw is not None and str_mode != "full":
        raise _Problem(
            k_code_classification,
            f"{str_episode_id}: {str_mode} 交付不得携带原始 HDF5", opt_raw)
    if str_mode == "logs_only" and not lst_logs:
        raise _Problem(
            k_code_file_missing,
            f"{str_episode_id}: logs_only 至少需要一个日志文件")


def _register_path(map_roles: Dict[str, Tuple[str, str]], str_rel: str,
                   str_role: str, str_episode_id: str) -> None:
    """记录路径角色；元数据/原始文件不得跨 episode 共用，日志可按批次共享。"""

    opt_prev = map_roles.get(str_rel)
    if opt_prev is None:
        map_roles[str_rel] = (str_role, str_episode_id)
        return
    str_prev_role, str_prev_episode = opt_prev
    if str_prev_role != str_role:
        raise _Problem(
            k_code_path_conflict,
            f"路径 {str_rel} 同时作为 {str_prev_role}（{str_prev_episode}）与 "
            f"{str_role}（{str_episode_id}）引用", str_rel)
    if str_role in ("metadata", "raw"):
        raise _Problem(
            k_code_path_conflict,
            f"{str_role} 路径被多个 episode 共用: {str_rel}", str_rel)


# ---------------------------------------------------------------------------
# 源文件解析、校验与流式复制
# ---------------------------------------------------------------------------

def _resolve_source_file(path_source: Path, str_rel: str) -> Path:
    module_paths = fb._path_rules()
    try:
        path_file = module_paths.resolve_target_path(path_source, str_rel)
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
        raise _Problem(k_code_path_unsafe, "源文件是符号链接，拒绝跟随", str_rel)
    if not stat.S_ISREG(st_info.st_mode):
        raise _Problem(k_code_path_unsafe, "源路径不是常规文件", str_rel)
    return path_file


def _validate_metadata(path_file: Path, str_rel: str, dict_facts: dict,
                       str_episode_id: str) -> None:
    """配套元数据必须通过 §3.2 schema、身份与摘要绑定核对。"""

    try:
        by_data = fb._read_file_bytes(path_file, str_rel, fb.k_max_record_bytes)
        js_metadata = fb._parse_json_bytes(by_data, str_rel)
    except fb.FeedbackBundleError as exc:
        raise _Problem(k_code_invalid_metadata, f"{str_rel}: {exc}", str_rel) from exc
    if not isinstance(js_metadata, dict):
        raise _Problem(k_code_invalid_metadata,
                       f"{str_rel}: 配套元数据根必须是对象", str_rel)

    lst_reasons = fb._check_metadata_schema(js_metadata)
    norm_metadata, lst_field_reasons = fb._check_common_record(
        js_metadata, str_rel, False)
    lst_reasons.extend(lst_field_reasons)
    lst_reasons.extend(fb._check_episode_identity(norm_metadata, str_episode_id))
    lst_reasons.extend(fb._check_metadata_binding(
        js_metadata, norm_metadata, dict_facts["record"], dict_facts["fields"],
        str_rel))
    if lst_reasons:
        raise _Problem(k_code_invalid_metadata,
                       f"{str_rel}: " + "; ".join(lst_reasons), str_rel)


def _copy_and_hash(path_src: Path, path_dst: Path,
                   n_max_bytes: Optional[int]) -> Tuple[int, str]:
    """流式复制并计算 SHA-256；拒绝符号链接，源文件变化即失败。"""

    try:
        st_before = os.stat(path_src, follow_symlinks=False)
    except OSError as exc:
        raise _Problem(k_code_file_unreadable,
                       f"无法 stat 源文件: {exc}", str(path_src)) from exc
    if stat.S_ISLNK(st_before.st_mode) or not stat.S_ISREG(st_before.st_mode):
        raise _Problem(k_code_path_unsafe, "源文件必须是常规文件（拒绝符号链接）",
                       str(path_src))

    h_hash = hashlib.sha256()
    n_size = 0
    path_dst.parent.mkdir(parents=True, exist_ok=True)
    n_fd = -1
    try:
        n_fd = os.open(path_src, os.O_RDONLY | getattr(os, "O_NOFOLLOW", 0))
        st_open = os.fstat(n_fd)
        if (st_open.st_dev, st_open.st_ino) != (st_before.st_dev, st_before.st_ino):
            raise _Problem(k_code_file_changed,
                           "源文件在打包期间被替换，拒绝生成不稳定批次",
                           str(path_src))
        if not stat.S_ISREG(st_open.st_mode):
            raise _Problem(k_code_path_unsafe, "源文件不是常规文件", str(path_src))
        with os.fdopen(n_fd, "rb", closefd=True) as h_in:
            n_fd = -1
            with path_dst.open("xb") as h_out:
                for by_chunk in iter(lambda: h_in.read(1 << 20), b""):
                    n_size += len(by_chunk)
                    if n_max_bytes is not None and n_size > n_max_bytes:
                        raise _Problem(
                            k_code_file_too_large,
                            f"{path_src} 超过 {n_max_bytes} 字节上限", str(path_src))
                    h_hash.update(by_chunk)
                    h_out.write(by_chunk)
        st_after = os.stat(path_src, follow_symlinks=False)
    except _Problem:
        raise
    except OSError as exc:
        raise _Problem(k_code_file_unreadable, f"复制源文件失败: {exc}",
                       str(path_src)) from exc
    finally:
        if n_fd != -1:
            os.close(n_fd)
    if (st_after.st_dev, st_after.st_ino, st_after.st_size, st_after.st_mtime_ns) != (
            st_before.st_dev, st_before.st_ino, st_before.st_size,
            st_before.st_mtime_ns):
        raise _Problem(k_code_file_changed,
                       "源文件在打包期间发生变化，拒绝生成不稳定批次",
                       str(path_src))
    if n_size != st_before.st_size:
        raise _Problem(k_code_file_changed,
                       "复制字节数与源文件大小不一致，拒绝生成不稳定批次",
                       str(path_src))
    return n_size, h_hash.hexdigest()


# ---------------------------------------------------------------------------
# 打包主流程
# ---------------------------------------------------------------------------

def _prepare_output_path(path_output: Path) -> Path:
    if os.path.lexists(path_output):
        raise _Problem(k_code_output_exists,
                       f"输出目录已存在，拒绝覆盖: {path_output}")
    path_out = path_output.expanduser().resolve()
    if path_out == path_out.parent:
        raise _Problem(k_code_invalid_reference, "--output 不能是文件系统根目录")
    if not path_out.parent.is_dir():
        raise _Problem(k_code_invalid_reference,
                       f"--output 的父目录不存在: {path_out.parent}")
    if os.path.lexists(path_out):
        raise _Problem(k_code_output_exists,
                       f"输出目录已存在，拒绝覆盖: {path_out}")
    return path_out


def _commit_output_no_replace(path_tmp: Path, path_output: Path) -> None:
    """原子发布临时目录；提交瞬间目标已存在则失败且不覆盖。

    复用 SDK 的 ``renameat2(RENAME_NOREPLACE)`` 安装原语，而不是“先 lexists 再
    os.rename”：后者在 Linux 上会用一个新目录替换并发创建的空目录。原语不可用时
    安全失败，不退回可能覆盖的路径。
    """

    try:
        from sp_client import state as client_state
        from sp_client.errors import SpDestinationExistsError, SpLocalPathError
    except ImportError as exc:  # pragma: no cover - 安装不完整时的可诊断出口
        raise _Problem(k_code_write_failed,
                       f"缺少 SDK 原子 no-replace 改名原语: {exc}") from exc

    try:
        n_fd_parent = os.open(
            path_output.parent,
            os.O_RDONLY | getattr(os, "O_DIRECTORY", 0)
            | getattr(os, "O_CLOEXEC", 0))
    except OSError as exc:
        raise _Problem(k_code_write_failed,
                       f"无法打开输出父目录: {exc}") from exc
    try:
        try:
            # 两个名字都在同一父目录下（临时目录由 mkdtemp 在该父目录创建）。
            client_state._rename_no_replace(
                n_fd_parent, path_tmp.name, n_fd_parent, path_output.name,
                path_output)
        except SpDestinationExistsError as exc:
            raise _Problem(
                k_code_output_exists,
                f"输出目录在打包期间被创建，拒绝覆盖: {path_output}") from exc
        except SpLocalPathError as exc:
            raise _Problem(
                k_code_write_failed,
                f"无法原子发布输出目录（拒绝可能覆盖的退路）: {exc}") from exc
    finally:
        try:
            os.close(n_fd_parent)
        except OSError:
            # 改名已成功时，关闭目录句柄失败不应把已发布输出报成失败。
            pass



def pack_feedback(path_source: Path, path_entries: Path, str_transfer_id: str,
                  str_created_at: str, path_output: Path) -> dict:
    """生成并核验一个线上反馈 v1 交换批次；失败时不留输出目录。"""

    js_report = _new_report()
    js_report["transfer_id"] = str_transfer_id
    path_tmp: Optional[Path] = None
    b_moved = False
    try:
        _require_transfer_id(str_transfer_id)
        _require_created_at(str_created_at)
        js_report["transfer_id"] = str_transfer_id

        path_source = Path(path_source).expanduser()
        if path_source.is_symlink() or not path_source.is_dir():
            raise _Problem(k_code_invalid_reference,
                           f"--source 不是已存在的目录: {path_source}")
        path_source = path_source.resolve()

        path_entries = Path(path_entries).expanduser()
        try:
            st_entries = os.stat(path_entries, follow_symlinks=False)
        except OSError as exc:
            raise _Problem(k_code_file_missing,
                           f"--entries 不可读: {path_entries}: {exc}") from exc
        if stat.S_ISLNK(st_entries.st_mode) or not stat.S_ISREG(st_entries.st_mode):
            raise _Problem(k_code_path_unsafe,
                           f"--entries 必须是常规文件: {path_entries}")
        path_entries = path_entries.resolve()

        path_output = Path(path_output).expanduser()
        path_output = _prepare_output_path(path_output)
        if (_is_within(path_output, path_source) or
                _is_within(path_source, path_output)):
            raise _Problem(k_code_invalid_reference,
                           "--output 不得与 --source 目录互相包含")

        try:
            by_entries = fb._read_file_bytes(path_entries, "--entries",
                                             k_max_entries_bytes)
            js_entries = fb._parse_json_bytes(by_entries, "--entries")
        except fb.FeedbackBundleError as exc:
            raise _Problem(k_code_invalid_entries, str(exc)) from exc
        lst_entries = _normalize_entries(js_entries)

        map_facts = _load_facts(path_source)
        _require_same_episode_sets(map_facts, lst_entries)

        map_roles: Dict[str, Tuple[str, str]] = {}
        map_modes: Dict[str, str] = {}
        map_entries: Dict[str, dict] = {}
        for js_entry in lst_entries:
            str_episode_id = js_entry["episode_id"]
            dict_facts = map_facts[str_episode_id]
            str_derived = _derive_delivery(dict_facts["fields"])
            opt_declared = (dict_facts["record"].get("delivery_mode")
                            if "delivery_mode" in dict_facts["record"] else None)
            str_mode = _resolve_delivery(str_derived, opt_declared,
                                         js_entry["pending_full"], str_episode_id)
            _check_mode_paths(js_entry, str_mode)

            map_modes[str_episode_id] = str_mode
            map_entries[str_episode_id] = js_entry
            if js_entry["metadata_path"] is not None:
                _register_path(map_roles, js_entry["metadata_path"],
                               "metadata", str_episode_id)
            if js_entry["raw_path"] is not None:
                _register_path(map_roles, js_entry["raw_path"],
                               "raw", str_episode_id)
            for str_log in js_entry["log_paths"]:
                _register_path(map_roles, str_log, "log", str_episode_id)

        set_all_paths = {fb.k_summaries_name} | set(map_roles)
        try:
            fb._check_path_set(sorted(set_all_paths), "bundle files")
        except fb.FeedbackBundleError as exc:
            raise _Problem(k_code_path_unsafe, str(exc)) from exc

        # 先校验元数据（小文件），避免在无效批次上复制原始 HDF5。
        for str_episode_id, js_entry in map_entries.items():
            opt_metadata = js_entry["metadata_path"]
            if opt_metadata is None:
                continue
            path_metadata = _resolve_source_file(path_source, opt_metadata)
            _validate_metadata(path_metadata, opt_metadata, map_facts[str_episode_id],
                               str_episode_id)

        path_output = _prepare_output_path(path_output)
        path_tmp = Path(tempfile.mkdtemp(
            prefix="." + path_output.name + ".tmp.", dir=str(path_output.parent)))

        map_sizes: Dict[str, int] = {}
        map_shas: Dict[str, str] = {}
        for str_rel, v_role in sorted(map_roles.items()):
            str_role = v_role[0]
            path_src = _resolve_source_file(path_source, str_rel)
            n_max = fb.k_max_record_bytes if str_role == "metadata" else None
            n_size, str_sha = _copy_and_hash(
                path_src, path_tmp.joinpath(*str_rel.split("/")), n_max)
            map_sizes[str_rel] = n_size
            map_shas[str_rel] = str_sha

        # 摘要只补本次 delivery_mode，保留其余事实字段与来源顺序。
        lst_lines: List[str] = []
        for str_episode_id, dict_facts in map_facts.items():
            js_row = dict(dict_facts["record"])
            js_row["delivery_mode"] = map_modes[str_episode_id]
            lst_lines.append(json.dumps(js_row, ensure_ascii=False, sort_keys=True))
        by_summaries = ("\n".join(lst_lines) + "\n").encode("utf-8")
        (path_tmp / fb.k_summaries_name).write_bytes(by_summaries)
        map_sizes[fb.k_summaries_name] = len(by_summaries)
        map_shas[fb.k_summaries_name] = fb._sha256_bytes(by_summaries)

        lst_file_entries = [
            {"path": str_rel, "size_bytes": map_sizes[str_rel],
             "sha256": map_shas[str_rel]}
            for str_rel in sorted(map_sizes)
        ]
        lst_episode_entries: List[dict] = []
        for str_episode_id in sorted(map_modes):
            js_entry = map_entries[str_episode_id]
            js_manifest_entry = {
                "episode_id": str_episode_id,
                "delivery_mode": map_modes[str_episode_id],
                "metadata_path": js_entry["metadata_path"],
                "raw_path": js_entry["raw_path"],
                "priority": map_facts[str_episode_id]["fields"]["priority"],
            }
            if js_entry["log_paths"]:
                js_manifest_entry["log_paths"] = list(js_entry["log_paths"])
            lst_episode_entries.append(js_manifest_entry)

        js_manifest = {
            "schema_version": fb.k_schema_version,
            "transfer_id": str_transfer_id,
            "created_at": str_created_at,
            "episodes": lst_episode_entries,
            "files": lst_file_entries,
        }
        by_manifest = _pretty_bytes(js_manifest)
        (path_tmp / fb.k_manifest_name).write_bytes(by_manifest)

        map_checks = {str_rel: map_shas[str_rel] for str_rel in map_sizes}
        map_checks[fb.k_manifest_name] = fb._sha256_bytes(by_manifest)
        by_checksums = ("\n".join(
            f"{map_checks[str_rel]}  {str_rel}" for str_rel in sorted(map_checks))
            + "\n").encode("utf-8")
        (path_tmp / fb.k_checksums_name).write_bytes(by_checksums)

        try:
            js_verify = fb.verify_bundle(path_tmp)
        except fb.FeedbackBundleError as exc:
            raise _Problem(k_code_verify_failed,
                           f"生成批次未通过核验: {exc}") from exc

        lst_batch_issues = js_verify.get("batch_issues") or []
        if lst_batch_issues:
            raise _Problem(
                k_code_verify_failed,
                "生成批次存在批次级问题: " + "; ".join(
                    f"{js_issue['status']} {js_issue['path']}: {js_issue['reason']}"
                    for js_issue in lst_batch_issues))

        lst_verified: List[dict] = []
        for js_episode in js_verify["episodes"]:
            str_episode_id = js_episode["episode_id"]
            str_mode = map_modes[str_episode_id]
            str_expected = "pending_full" if str_mode == "pending_full" else "ready"
            if js_episode["status"] != str_expected:
                lst_reasons = "; ".join(
                    js_issue["reason"] for js_issue in js_episode["issues"])
                raise _Problem(
                    k_code_verify_failed,
                    f"{str_episode_id}: 核验状态 {js_episode['status']} "
                    f"（期望 {str_expected}）{': ' + lst_reasons if lst_reasons else ''}")
            lst_verified.append({
                "episode_id": str_episode_id,
                "delivery_mode": str_mode,
                "status": js_episode["status"],
            })

        _commit_output_no_replace(path_tmp, path_output)
        b_moved = True
        path_tmp = None

        js_report.update({
            "valid": True,
            "manifest_sha256": js_verify["manifest_sha256"],
            "output": str(path_output),
            "files_checked": len(lst_file_entries),
            "episodes_checked": len(lst_verified),
            "episodes": sorted(lst_verified, key=lambda item: item["episode_id"]),
        })
        return js_report
    except _Problem as exc:
        _add_issue(js_report, exc.code, exc.message, exc.path)
        return js_report
    except fb.FeedbackBundleError as exc:
        _add_issue(js_report, k_code_invalid_facts, str(exc))
        return js_report
    except OSError as exc:
        _add_issue(js_report, k_code_write_failed, f"写入输出目录失败: {exc}")
        return js_report
    finally:
        if path_tmp is not None and not b_moved:
            shutil.rmtree(path_tmp, ignore_errors=True)


# ---------------------------------------------------------------------------
# CLI
# ---------------------------------------------------------------------------

def _require_input_dir(opt_value, str_what: str) -> Path:
    if not isinstance(opt_value, str) or opt_value == "":
        raise FeedbackPackError(f"需要 {str_what} <目录>", k_exit_cli)
    path_dir = Path(opt_value).expanduser()
    if path_dir.is_symlink() or not path_dir.is_dir():
        raise FeedbackPackError(f"{str_what} 不是已存在的目录: {path_dir}", k_exit_cli)
    return path_dir.resolve()


def _require_input_file(opt_value, str_what: str) -> Path:
    if not isinstance(opt_value, str) or opt_value == "":
        raise FeedbackPackError(f"需要 {str_what} <文件>", k_exit_cli)
    path_file = Path(opt_value).expanduser()
    try:
        st_info = os.stat(path_file, follow_symlinks=False)
    except OSError as exc:
        raise FeedbackPackError(f"{str_what} 不可读: {path_file}: {exc}",
                                k_exit_cli) from exc
    if stat.S_ISLNK(st_info.st_mode) or not stat.S_ISREG(st_info.st_mode):
        raise FeedbackPackError(f"{str_what} 必须是常规文件: {path_file}", k_exit_cli)
    return path_file.resolve()


def _require_output_dir(opt_value) -> Path:
    if not isinstance(opt_value, str) or opt_value in ("", "."):
        raise FeedbackPackError("需要 --output <新目录>", k_exit_cli)
    path_out = Path(opt_value).expanduser()
    if path_out.is_symlink():
        raise FeedbackPackError(f"--output 不能是符号链接: {path_out}", k_exit_cli)
    path_out = path_out.resolve()
    if path_out == path_out.parent:
        raise FeedbackPackError("--output 不能是文件系统根目录", k_exit_cli)
    if not path_out.parent.is_dir():
        raise FeedbackPackError(f"--output 的父目录不存在: {path_out.parent}",
                                k_exit_cli)
    return path_out


def _require_transfer_id_cli(opt_value) -> str:
    try:
        return _require_transfer_id(opt_value)
    except _Problem as exc:
        raise FeedbackPackError(exc.message, k_exit_cli) from exc


def _require_created_at_cli(opt_value) -> str:
    try:
        return _require_created_at(opt_value)
    except _Problem as exc:
        raise FeedbackPackError(exc.message, k_exit_cli) from exc


def _print_report(js_report: dict, b_json: bool) -> None:
    if b_json:
        print(json.dumps(js_report, ensure_ascii=False, sort_keys=True))
        return
    str_state = "通过" if js_report.get("valid") else "未通过"
    print(f"线上反馈批次打包：{str_state}")
    print(f"transfer_id: {js_report.get('transfer_id') or '（未知）'}")
    if js_report.get("manifest_sha256"):
        print(f"manifest_sha256: {js_report['manifest_sha256']}")
    if js_report.get("output"):
        print(f"输出目录: {js_report['output']}")
    print(f"files_checked: {js_report.get('files_checked', 0)}；"
          f"episodes_checked: {js_report.get('episodes_checked', 0)}")
    for js_episode in js_report.get("episodes") or []:
        print(f"  - {js_episode['episode_id']}: "
              f"{js_episode['delivery_mode']} / {js_episode['status']}")
    for js_item in js_report.get("issues") or []:
        print(f"  - [{js_item['code']}] {js_item['path'] or '-'}: {js_item['message']}")
    if js_report.get("valid"):
        print("说明：通过只表示本批格式/完整性；不代表采集成功、任务验收合格或已入库。")


def cmd_feedback_pack(args) -> int:
    """feedback pack：生成并核验线上反馈 v1 交换批次。"""

    path_source = _require_input_dir(getattr(args, "source", None), "--source")
    path_entries = _require_input_file(getattr(args, "entries", None), "--entries")
    path_output = _require_output_dir(getattr(args, "output", None))
    str_transfer_id = _require_transfer_id_cli(getattr(args, "transfer_id", None))
    str_created_at = _require_created_at_cli(getattr(args, "created_at", None))
    js_report = pack_feedback(path_source, path_entries, str_transfer_id,
                              str_created_at, path_output)
    _print_report(js_report, bool(getattr(args, "json", False)))
    return k_exit_ok if js_report.get("valid") else k_exit_invalid


__all__ = ["FeedbackPackError", "cmd_feedback_pack", "pack_feedback"]
