"""线上反馈批次接收：sp-admin feedback receive / receipts。

本模块把一次人工摆渡的线上反馈目录（manifest.json、episode_summaries.jsonl、
metadata/、raw/、logs/、checksums.sha256）核验结果登记为可重放的接收回执：

- 完整项的原始 HDF5 单独发布为一个 raw 包（一个版本恰好一个 raw 条目），
  摘要/日志/配套元数据与 ``receipt.json`` 另发布为 tagged
  ``kind=online_feedback_receipt`` 的不可变证据包；证据包不携带 HDF5，不会被当作
  可标注数据集，也不会自动触发转换。
- 摘要/日志项只有在证据包成功发布后才记为 ``summary_received`` /
  ``logs_received``；发布失败显式记为 ``publish_failed``，保留已发布的 raw pin。
- 同一 ``transfer_id`` 绑定清单字节摘要；不同字节直接登记为冲突，不再发布。
  同一项目内相同 episode 身份与相同 raw 摘要复用既有 raw 包（即使新摆渡的
  相对路径不同）；不同 raw 字节登记冲突，不上传、不覆盖。
- 血缘只使用证据包内生成的规范化 ``episode_summary`` 源载荷，记录固定证据版本，
  不把任意日志或模型版本字符串当成运行时事实，也不承诺服务加载已核验。

恢复日志写在 ``--state-dir``（credential-free、原子写入、按 endpoint/project 使用
单把 flock）。episode raw pin 与 SHA-256 摘要已由服务端 reserve API 按物理尝试身份协调；
transfer 回执、血缘 claim 冲突历史和证据包恢复日志仍保存在本地 ``--state-dir``，尚无服务端
列表/查询台账。工具不读写引擎 RocksDB，只使用公开 HTTP API。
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
from datetime import datetime, timezone
from pathlib import Path
from typing import Dict, List, Optional, Tuple
from urllib.parse import urlsplit, urlunsplit

from .common import AdminError

k_exit_ok = 0
k_exit_invalid = 1
k_exit_cli = 2

k_kind = "online_feedback_receipt"
k_state_dir_name = "online_feedback"
k_state_schema_version = 1
k_recovery_ttl_seconds = 86400
k_max_recovery_ttl_seconds = 86400
k_max_small_file_bytes = 64 * 1024 * 1024
k_max_summary_bytes = 64 * 1024 * 1024
# 首个已发布 raw 包内保留的唯一线上元数据辅助路径。内容只是 producer 声明，
# 不提升为平台确认；超过上限时省略侧车并记录缺口，不阻断 raw 发布。
k_source_metadata_path = "online-feedback/source.json"
k_source_metadata_schema_version = 1
k_max_source_metadata_bytes = 8 * 1024 * 1024
# 只有本轮真的把辅助文件写进 raw 包时才写该标签；P0 的 kind/episode/raw tags 不能单独
# 代表侧车格式，避免历史包被误判为需要 fail-closed 的新格式。
k_source_metadata_schema_tag = "online_feedback_source_schema"
k_source_metadata_schema_tag_value = "1"

k_re_transfer_id = re.compile(r"[A-Za-z0-9][A-Za-z0-9_-]{0,63}")
k_re_sha256 = re.compile(r"[0-9a-f]{64}")
k_re_rfc3339 = re.compile(
    r"^\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}(?:\.\d{1,9})?(?:Z|[+-]\d{2}:\d{2})$")

k_delivery_modes = ("full", "summary_only", "logs_only", "pending_full")
k_bundle_statuses = ("ready", "pending_full", "missing", "checksum_failed", "conflict")
k_accepted_statuses = ("imported", "already_received", "summary_received", "logs_received")
k_receipt_statuses = (
    "imported", "already_received", "summary_received", "logs_received",
    "pending_full", "missing", "checksum_failed", "conflict", "publish_failed",
)

k_code_invalid_input = "INVALID_INPUT"
k_code_invalid_state = "INVALID_STATE"
k_code_manifest_conflict = "MANIFEST_CONFLICT"
k_code_identity_conflict = "IDENTITY_CONFLICT"
k_code_raw_conflict = "RAW_CONTENT_CONFLICT"
k_code_publish_failed = "PUBLISH_FAILED"
k_code_evidence_failed = "EVIDENCE_PUBLISH_FAILED"
k_code_published_raw_unavailable = "PUBLISHED_RAW_UNAVAILABLE"
k_code_lineage_conflict = "LINEAGE_CLAIM_CONFLICT"

# 旧 state-dir pin 迁移的本地扫描上限。只枚举明确位于本项目 scope 下的 JSON
# 记录，不递归目录、不跟随符号链接、不读取任意包历史。
k_migrate_max_entries = 100000
k_migrate_max_file_bytes = k_max_small_file_bytes
k_migrate_max_pins = 10000


class FeedbackError(AdminError):
    """面向操作员的错误；1=材料/恢复条件不满足，2=命令行/环境错误。"""

    def __init__(self, str_message: str, n_exit_code: int = k_exit_invalid) -> None:
        super().__init__(str_message)
        self.n_exit_code = n_exit_code


# ---------------------------------------------------------------------------
# 小工具
# ---------------------------------------------------------------------------

def _recovery_ttl_seconds() -> int:
    """未决创建窗口；保守上限 86400，且不得大于服务端 IDEMPOTENCY_TTL_SECONDS。

    可用 ``SP_FEEDBACK_RECOVERY_TTL_SECONDS`` 调小；非法值按默认值处理。
    """

    str_value = os.environ.get("SP_FEEDBACK_RECOVERY_TTL_SECONDS")
    if not str_value:
        return k_recovery_ttl_seconds
    try:
        n_value = int(str_value)
    except ValueError:
        return k_recovery_ttl_seconds
    return max(1, min(n_value, k_max_recovery_ttl_seconds))


def _sha256_bytes(by_data: bytes) -> str:
    return hashlib.sha256(by_data).hexdigest()


def _sha256_file(path_file: Path) -> str:
    digest = hashlib.sha256()
    with path_file.open("rb") as h_in:
        for by_chunk in iter(lambda: h_in.read(1024 * 1024), b""):
            digest.update(by_chunk)
    return digest.hexdigest()


def _hash_and_size(path_file: Path) -> Tuple[int, str]:
    digest = hashlib.sha256()
    n_size = 0
    with path_file.open("rb") as h_in:
        for by_chunk in iter(lambda: h_in.read(1024 * 1024), b""):
            n_size += len(by_chunk)
            digest.update(by_chunk)
    return n_size, digest.hexdigest()


def _compact_bytes(js_value) -> bytes:
    return json.dumps(js_value, ensure_ascii=False, sort_keys=True,
                      separators=(",", ":")).encode("utf-8")


def _pretty_bytes(js_value) -> bytes:
    return (json.dumps(js_value, ensure_ascii=False, sort_keys=True, indent=2)
            + "\n").encode("utf-8")


def _now_rfc3339() -> str:
    return datetime.now(timezone.utc).replace(microsecond=0).isoformat().replace(
        "+00:00", "Z")


def _is_rfc3339(opt_value) -> bool:
    if not isinstance(opt_value, str) or k_re_rfc3339.fullmatch(opt_value) is None:
        return False
    try:
        datetime.fromisoformat(opt_value.replace("Z", "+00:00"))
    except ValueError:
        return False
    return True


def _reject_duplicate_keys(v_pairs):
    js_out = {}
    for str_key, js_value in v_pairs:
        if str_key in js_out:
            raise ValueError(f"JSON 对象存在重复键: {str_key}")
        js_out[str_key] = js_value
    return js_out


def _load_json_file(path_file: Path, n_max_bytes: int, str_what: str) -> object:
    try:
        by_data = path_file.read_bytes()
    except OSError as exc:
        raise FeedbackError(f"无法读取{str_what}: {path_file}: {exc}") from exc
    if len(by_data) > n_max_bytes:
        raise FeedbackError(f"{str_what}超过 {n_max_bytes} 字节: {path_file}")
    try:
        return json.loads(by_data.decode("utf-8"),
                          object_pairs_hook=_reject_duplicate_keys)
    except (UnicodeDecodeError, ValueError) as exc:
        raise FeedbackError(f"{str_what}不是合法 JSON: {path_file}: {exc}") from exc


def _load_regular_json_file(path_file: Path, n_max_bytes: int, str_what: str) -> object:
    """只读常规文件并拒绝符号链接/非普通文件；迁移扫描不使用跟随链接的打开方式。"""

    path_file = Path(path_file)
    try:
        st_info = os.stat(path_file, follow_symlinks=False)
    except OSError as exc:
        raise FeedbackError(f"无法读取{str_what}: {path_file}: {exc}") from exc
    if stat.S_ISLNK(st_info.st_mode):
        raise FeedbackError(f"{str_what}不能是符号链接: {path_file}")
    if not stat.S_ISREG(st_info.st_mode):
        raise FeedbackError(f"{str_what}必须是常规文件: {path_file}")
    if int(st_info.st_size) > int(n_max_bytes):
        raise FeedbackError(f"{str_what}超过 {n_max_bytes} 字节: {path_file}")
    fd_in = None
    try:
        fd_in = os.open(str(path_file),
                        os.O_RDONLY | getattr(os, "O_NOFOLLOW", 0) |
                        getattr(os, "O_NONBLOCK", 0))
        st_fd = os.fstat(fd_in)
        if not stat.S_ISREG(st_fd.st_mode):
            raise FeedbackError(f"{str_what}必须是常规文件: {path_file}")
        if int(st_fd.st_size) > int(n_max_bytes):
            raise FeedbackError(f"{str_what}超过 {n_max_bytes} 字节: {path_file}")
        with os.fdopen(fd_in, "rb") as h_in:
            fd_in = None
            by_data = h_in.read(int(n_max_bytes) + 1)
    except OSError as exc:
        raise FeedbackError(f"无法读取{str_what}: {path_file}: {exc}") from exc
    finally:
        if fd_in is not None:
            os.close(fd_in)
    if len(by_data) > int(n_max_bytes):
        raise FeedbackError(f"{str_what}超过 {n_max_bytes} 字节: {path_file}")
    try:
        return json.loads(by_data.decode("utf-8"),
                          object_pairs_hook=_reject_duplicate_keys)
    except (UnicodeDecodeError, ValueError) as exc:
        raise FeedbackError(f"{str_what}不是合法 JSON: {path_file}: {exc}") from exc


def _iter_regular_json_files(path_dir: Path, str_what: str,
                             list_seen: List[Path]) -> List[Path]:
    """列出目录内顶层 .json 常规文件；拒绝符号链接/非普通文件并限制总数。

    ``os.scandir`` 逐项扫描，先计入包括非 JSON 在内的所有目录项，再在排序前应用
    上限；不会先把无界目录整体读入内存。
    """

    if path_dir.is_symlink():
        raise FeedbackError(f"{str_what}目录不能是符号链接: {path_dir}")
    if not path_dir.is_dir():
        raise FeedbackError(f"{str_what}目录不存在: {path_dir}")
    v_paths: List[Path] = []
    try:
        with os.scandir(path_dir) as it_entries:
            for entry in it_entries:
                if len(list_seen) >= k_migrate_max_entries:
                    raise FeedbackError(
                        f"{str_what}目录条目超过扫描上限 {k_migrate_max_entries}")
                path_entry = Path(entry.path)
                try:
                    st_info = entry.stat(follow_symlinks=False)
                except OSError as exc:
                    raise FeedbackError(
                        f"无法读取{str_what}条目 {path_entry}: {exc}") from exc
                if stat.S_ISLNK(st_info.st_mode):
                    raise FeedbackError(
                        f"{str_what}条目不能是符号链接: {path_entry}")
                if not stat.S_ISREG(st_info.st_mode):
                    raise FeedbackError(
                        f"{str_what}条目必须是常规文件: {path_entry}")
                list_seen.append(path_entry)
                if entry.name.endswith(".json"):
                    v_paths.append(path_entry)
    except OSError as exc:
        raise FeedbackError(f"无法枚举{str_what}目录 {path_dir}: {exc}") from exc
    return sorted(v_paths)


def _parse_episode_identity(opt_value) -> Optional[Tuple[str, str, int]]:
    """解析服务端认可的 robot/batch/attempt-N 身份；前导零归一到数值 attempt。"""

    if not isinstance(opt_value, str) or not opt_value:
        return None
    if len(opt_value.encode("utf-8")) > 256:
        return None
    v_parts = opt_value.split("/")
    if len(v_parts) != 3:
        return None
    str_robot, str_batch, str_suffix = v_parts
    if not str_robot or not str_batch or not str_suffix.startswith("attempt-"):
        return None
    str_digits = str_suffix[len("attempt-"):]
    # 必须与 cv=25 服务端 parseEpisodeId 完全一致：ASCII 十进制、最多 18 个字符、
    # 取值 0..999999999999999999。更长的历史/别名 ID 不支持，扫描时阻断而不是迁移。
    if re.fullmatch(r"[0-9]{1,18}", str_digits) is None:
        return None
    n_attempt = int(str_digits)
    if n_attempt > 999999999999999999:
        return None
    return str_robot, str_batch, n_attempt
def _canonical_episode_id(str_episode_id: str) -> str:
    """将服务端认可的 episode 别名映射为数值 attempt 身份。"""

    identity = _parse_episode_identity(str_episode_id)
    if identity is None:
        return str_episode_id
    str_robot, str_batch, n_attempt = identity
    return f"{str_robot}/{str_batch}/attempt-{n_attempt}"


def _normalized_identity_key(js_pin: dict) -> Tuple[str, str, int]:
    return (str(js_pin["robot_id"]), str(js_pin["collection_batch_id"]),
            int(js_pin["attempt_index"]))


def _normalize_endpoint(opt_value) -> str:
    if not isinstance(opt_value, str) or not opt_value.strip():
        raise FeedbackError("需要 --endpoint 或 SP_ENDPOINT", k_exit_cli)
    js_url = urlsplit(opt_value.strip())
    if js_url.scheme not in ("http", "https") or not js_url.netloc:
        raise FeedbackError(
            "--endpoint 必须是 http(s) URL，例如 http://127.0.0.1:8080", k_exit_cli)
    if js_url.username or js_url.password:
        raise FeedbackError(
            "--endpoint 不得包含用户信息（凭据只从专用用户会话读取）", k_exit_cli)
    return urlunsplit((js_url.scheme, js_url.netloc,
                       js_url.path.rstrip("/"), "", ""))


def _scope_sha(*v_parts: str) -> str:
    return _sha256_bytes("\n".join(v_parts).encode("utf-8"))


def _is_within(path_child: Path, path_parent: Path) -> bool:
    try:
        path_child.resolve().relative_to(path_parent.resolve())
    except ValueError:
        return False
    return True


def _require_input_dir(opt_value, str_what: str = "--input") -> Path:
    if not isinstance(opt_value, str) or opt_value == "":
        raise FeedbackError(f"需要 {str_what} <目录>", k_exit_cli)
    path_dir = Path(opt_value).expanduser()
    if path_dir.is_symlink() or not path_dir.is_dir():
        raise FeedbackError(f"{str_what} 不是已存在的目录: {path_dir}", k_exit_cli)
    return path_dir.resolve()


def _require_token_path(opt_value) -> Optional[Path]:
    if not opt_value:
        return None
    path_file = Path(opt_value).expanduser()
    try:
        st_info = os.stat(path_file, follow_symlinks=False)
    except OSError as exc:
        raise FeedbackError(f"--token-file 不可读: {path_file}: {exc}", k_exit_cli) from exc
    if stat.S_ISLNK(st_info.st_mode) or not stat.S_ISREG(st_info.st_mode):
        raise FeedbackError(f"--token-file 必须是常规文件: {path_file}", k_exit_cli)
    return path_file.resolve()


def _issue(str_status: str, opt_path, str_reason: str) -> dict:
    return {"status": str_status,
            "path": opt_path if isinstance(opt_path, str) and opt_path else None,
            "reason": str(str_reason)}


def _normalize_issues(v_raw) -> List[dict]:
    v_out = []
    if not isinstance(v_raw, list):
        return v_out
    for js_item in v_raw:
        if not isinstance(js_item, dict):
            continue
        str_status = js_item.get("status")
        str_reason = js_item.get("reason")
        if not isinstance(str_status, str) or not str_status:
            continue
        v_out.append(_issue(str_status, js_item.get("path"),
                            str_reason if isinstance(str_reason, str) else str_status))
    return _dedupe_issues(v_out)


def _dedupe_issues(v_issues: List[dict]) -> List[dict]:
    set_seen = set()
    v_out = []
    for js_issue in sorted(v_issues, key=lambda item: (
            item["status"], item["path"] or "", item["reason"])):
        str_key = json.dumps(js_issue, ensure_ascii=False, sort_keys=True)
        if str_key in set_seen:
            continue
        set_seen.add(str_key)
        v_out.append(js_issue)
    return v_out


def _merge_issues(*v_lists) -> List[dict]:
    v_all = []
    for v_list in v_lists:
        v_all.extend(v_list or [])
    return _dedupe_issues(v_all)


def _safe_relative(opt_rel, str_what: str) -> str:
    from sp_client.paths import validate_manifest_path

    if not isinstance(opt_rel, str) or not opt_rel:
        raise FeedbackError(f"{str_what} 缺少相对路径", k_exit_invalid)
    try:
        validate_manifest_path(opt_rel)
    except Exception as exc:
        raise FeedbackError(f"{str_what} 不是合法相对路径: {opt_rel}: {exc}",
                            k_exit_invalid) from exc
    return opt_rel


def _resolve_source(path_root: Path, str_rel: str, str_what: str) -> Path:
    str_rel = _safe_relative(str_rel, str_what)
    path_file = path_root.joinpath(*str_rel.split("/"))
    try:
        st_info = os.stat(path_file, follow_symlinks=False)
    except OSError as exc:
        raise FeedbackError(f"{str_what} 不可读: {path_file}: {exc}",
                            k_exit_invalid) from exc
    if stat.S_ISLNK(st_info.st_mode) or not stat.S_ISREG(st_info.st_mode):
        raise FeedbackError(f"{str_what} 必须是常规文件: {path_file}", k_exit_invalid)
    if not _is_within(path_file, path_root):
        raise FeedbackError(f"{str_what} 逃出输入目录: {str_rel}", k_exit_invalid)
    return path_file


def _basename(str_rel: str) -> str:
    return str_rel.rsplit("/", 1)[-1]


# ---------------------------------------------------------------------------
# 状态目录
# ---------------------------------------------------------------------------

class _ProjectLock:
    """按 endpoint/project 串行化整个接收阶段；锁文件不写凭据。"""

    def __init__(self, path_file: Path) -> None:
        self.path_file = path_file
        self.m_h_file = None

    def __enter__(self) -> "_ProjectLock":
        self.path_file.parent.mkdir(parents=True, exist_ok=True)
        if self.path_file.is_symlink():
            raise FeedbackError(f"状态锁不能是符号链接: {self.path_file}",
                                k_exit_invalid)
        self.m_h_file = self.path_file.open("a+")
        try:
            fcntl.flock(self.m_h_file.fileno(), fcntl.LOCK_EX)
        except OSError as exc:
            self.m_h_file.close()
            self.m_h_file = None
            raise FeedbackError(f"无法获取状态锁 {self.path_file}: {exc}",
                                k_exit_invalid) from exc
        return self

    def __exit__(self, opt_exc_type, opt_exc, opt_tb) -> None:
        if self.m_h_file is not None:
            try:
                fcntl.flock(self.m_h_file.fileno(), fcntl.LOCK_UN)
            finally:
                self.m_h_file.close()
                self.m_h_file = None


class _ExistingProjectLock:
    """迁移只复用已存在的 project.lock；不得在旧 state-dir 新建任何文件。"""

    def __init__(self, path_file: Path) -> None:
        self.path_file = path_file
        self.m_n_fd = None

    def __enter__(self) -> "_ExistingProjectLock":
        try:
            st_info = os.stat(self.path_file, follow_symlinks=False)
        except OSError as exc:
            raise FeedbackError(
                f"state-dir 缺少 project.lock，无法证明接收已静止；先停止接收并重试:"
                f" {self.path_file}: {exc}", k_exit_invalid) from exc
        if stat.S_ISLNK(st_info.st_mode) or not stat.S_ISREG(st_info.st_mode):
            raise FeedbackError(f"project.lock 必须是常规文件: {self.path_file}",
                                k_exit_invalid)
        try:
            self.m_n_fd = os.open(
                str(self.path_file),
                os.O_RDONLY | getattr(os, "O_NOFOLLOW", 0) |
                getattr(os, "O_NONBLOCK", 0))
            fcntl.flock(self.m_n_fd, fcntl.LOCK_EX)
        except OSError as exc:
            if self.m_n_fd is not None:
                os.close(self.m_n_fd)
                self.m_n_fd = None
            raise FeedbackError(
                f"无法获取状态锁 {self.path_file}: {exc}", k_exit_invalid) from exc
        return self

    def __exit__(self, opt_exc_type, opt_exc, opt_tb) -> None:
        if self.m_n_fd is not None:
            try:
                fcntl.flock(self.m_n_fd, fcntl.LOCK_UN)
            finally:
                os.close(self.m_n_fd)
                self.m_n_fd = None


def _atomic_write_json(path_file: Path, js_value) -> None:
    path_file.parent.mkdir(parents=True, exist_ok=True)
    if path_file.is_symlink():
        raise FeedbackError(f"状态文件不能是符号链接: {path_file}", k_exit_invalid)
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


class _StateStore:
    """同一 endpoint/project 的唯一权威操作员状态。"""

    def __init__(self, path_state_dir: Path, str_endpoint: str, str_project: str) -> None:
        self.path_state_dir = path_state_dir
        self.str_endpoint = str_endpoint
        self.str_project = str_project
        self.str_scope = _scope_sha("feedback", str_endpoint, str_project)
        self.path_root = path_state_dir / k_state_dir_name / self.str_scope
        self.path_transfers = self.path_root / "transfers"
        self.path_episodes = self.path_root / "episodes"
        self.path_lock = self.path_root / "project.lock"
        self.path_history = self.path_root / "history.jsonl"

    def ensure(self) -> None:
        for path_dir in (self.path_root, self.path_transfers, self.path_episodes):
            if path_dir.is_symlink():
                raise FeedbackError(f"状态目录不能是符号链接: {path_dir}",
                                    k_exit_invalid)
            path_dir.mkdir(parents=True, exist_ok=True)

    def lock(self) -> _ProjectLock:
        return _ProjectLock(self.path_lock)

    def transfer_path(self, str_transfer_id: str) -> Path:
        return self.path_transfers / f"{_scope_sha(self.str_scope, str_transfer_id)}.json"

    def episode_path(self, str_episode_id: str) -> Path:
        str_key = _canonical_episode_id(str_episode_id)
        return self.path_episodes / f"{_sha256_bytes(str_key.encode('utf-8'))}.json"

    def load_transfer(self, str_transfer_id: str) -> Optional[dict]:
        path_file = self.transfer_path(str_transfer_id)
        if not path_file.exists():
            return None
        js = _load_json_file(path_file, k_max_small_file_bytes, "恢复日志")
        if not isinstance(js, dict) or js.get("schema_version") != k_state_schema_version:
            raise FeedbackError(f"恢复日志版本/结构无效: {path_file}", k_exit_invalid)
        for str_key, str_expected in (("endpoint", self.str_endpoint),
                                      ("project_id", self.str_project),
                                      ("transfer_id", str_transfer_id)):
            if js.get(str_key) != str_expected:
                raise FeedbackError(
                    f"恢复日志身份不一致（{str_key}），拒绝复用: {path_file}",
                    k_exit_invalid)
        for str_key in ("token", "password", "authorization", "secret"):
            if str_key in js:
                raise FeedbackError(f"恢复日志含凭据字段 {str_key!r}，拒绝使用",
                                    k_exit_invalid)
        return js

    def save_transfer(self, js_journal: dict) -> None:
        js_journal["updated_at"] = int(time.time())
        path_file = self.transfer_path(js_journal["transfer_id"])
        if js_journal.get("state_path"):
            path_candidate = Path(js_journal["state_path"]).expanduser().resolve()
            if not _is_within(path_candidate, self.path_transfers):
                raise FeedbackError("恢复日志路径逃出 transfers 目录", k_exit_invalid)
            path_file = path_candidate
        _atomic_write_json(path_file, js_journal)

    def load_episode(self, str_episode_id: str) -> Optional[dict]:
        path_file = self.episode_path(str_episode_id)
        if not path_file.exists():
            str_identity = _canonical_episode_id(str_episode_id)
            v_matches = []
            for path_legacy in _iter_regular_json_files(
                    self.path_episodes, "episode 索引", []):
                js_legacy = _load_json_file(
                    path_legacy, k_max_small_file_bytes, "episode 索引")
                if (isinstance(js_legacy, dict) and
                        js_legacy.get("schema_version") == 1 and
                        _canonical_episode_id(js_legacy.get("episode_id", "")) ==
                        str_identity):
                    v_matches.append((path_legacy, js_legacy))
            if len(v_matches) > 1:
                raise FeedbackError(
                    f"存在多个同身份 episode 索引，拒绝复用: {str_episode_id}",
                    k_exit_invalid)
            if not v_matches:
                return None
            return v_matches[0][1]
        js = _load_json_file(path_file, k_max_small_file_bytes, "episode 索引")
        if not isinstance(js, dict) or js.get("schema_version") != 1:
            raise FeedbackError(f"episode 索引结构无效: {path_file}", k_exit_invalid)
        return js

    def save_episode(self, js_entry: dict) -> None:
        js_entry["updated_at"] = int(time.time())
        _atomic_write_json(self.episode_path(js_entry["episode_id"]), js_entry)

    def append_history(self, js_event: dict) -> None:
        self.path_root.mkdir(parents=True, exist_ok=True)
        if self.path_history.is_symlink():
            raise FeedbackError(f"历史文件不能是符号链接: {self.path_history}",
                                k_exit_invalid)
        by_line = _compact_bytes(js_event) + b"\n"
        fd_out = os.open(self.path_history,
                         os.O_WRONLY | os.O_CREAT | os.O_APPEND, 0o600)
        try:
            os.write(fd_out, by_line)
            os.fsync(fd_out)
        finally:
            os.close(fd_out)


def _new_journal(str_endpoint: str, str_project: str, str_transfer_id: str,
                 str_manifest_sha: str, str_created_at: str,
                 str_received_by: str, str_handed_over_by: str) -> dict:
    n_now = int(time.time())
    return {
        "schema_version": k_state_schema_version,
        "kind": k_kind,
        "endpoint": str_endpoint,
        "project_id": str_project,
        "transfer_id": str_transfer_id,
        "manifest_sha256": str_manifest_sha,
        "manifest_created_at": str_created_at,
        "created_at": n_now,
        "updated_at": n_now,
        "last_checked_at": n_now,
        "received_by": str_received_by,
        "handed_over_by": str_handed_over_by,
        "episodes": {},
        "raw_ops": {},
        "evidence": {"stage": "new", "started_at": n_now, "versions": []},
        "lineage": {},
        "lineage_history": [],
        "last_error": None,
    }


# ---------------------------------------------------------------------------
# 输入核验报告
# ---------------------------------------------------------------------------

def _load_verified_bundle(path_input: Path) -> dict:
    """调用 feedback_bundle.verify_bundle（独立 owner）并校验所需结构。"""

    try:
        from . import feedback_bundle
    except ImportError as exc:  # pragma: no cover - 集成时由另一 owner 提供
        raise FeedbackError(
            "缺少 sp_admin.feedback_bundle（反馈目录核验器尚未集成）",
            k_exit_cli) from exc
    try:
        js_report = feedback_bundle.verify_bundle(path_input)
    except ValueError as exc:
        raise FeedbackError(f"反馈目录根无效: {exc}", k_exit_cli) from exc
    except FeedbackError:
        raise
    except Exception as exc:
        raise FeedbackError(f"反馈目录核验异常: {type(exc).__name__}: {exc}",
                            k_exit_invalid) from exc
    if not isinstance(js_report, dict):
        raise FeedbackError("反馈目录核验器未返回对象", k_exit_cli)
    return js_report


def _normalize_report(path_input: Path, js_report: dict) -> dict:
    str_transfer_id = js_report.get("transfer_id")
    if not isinstance(str_transfer_id, str) or \
            k_re_transfer_id.fullmatch(str_transfer_id) is None:
        raise FeedbackError("清单缺少合法 transfer_id", k_exit_cli)
    str_manifest_sha = js_report.get("manifest_sha256")
    if not isinstance(str_manifest_sha, str) or \
            k_re_sha256.fullmatch(str_manifest_sha) is None:
        raise FeedbackError("核验报告缺少合法 manifest_sha256", k_exit_cli)
    str_created_at = js_report.get("created_at")
    if not _is_rfc3339(str_created_at):
        raise FeedbackError("核验报告缺少合法 created_at（RFC 3339）", k_exit_cli)
    js_files_raw = js_report.get("files")
    if not isinstance(js_files_raw, dict) or not js_files_raw:
        raise FeedbackError("核验报告缺少 files 映射", k_exit_cli)
    js_episodes_raw = js_report.get("episodes")
    if not isinstance(js_episodes_raw, list):
        raise FeedbackError("核验报告缺少 episodes 数组", k_exit_cli)

    map_files: Dict[str, dict] = {}
    for str_rel, js_info in js_files_raw.items():
        if not isinstance(str_rel, str) or not isinstance(js_info, dict):
            raise FeedbackError("files 映射条目必须是 路径->对象", k_exit_cli)
        str_rel = _safe_relative(str_rel, "清单文件")
        str_sha = js_info.get("sha256")
        str_status = js_info.get("status")
        if not isinstance(str_status, str) or not str_status:
            raise FeedbackError(f"文件缺少状态: {str_rel}", k_exit_cli)
        if str_sha is not None and (
                not isinstance(str_sha, str) or
                k_re_sha256.fullmatch(str_sha) is None):
            raise FeedbackError(f"文件 sha256 非法: {str_rel}", k_exit_cli)
        n_size = js_info.get("size_bytes", js_info.get("size"))
        if n_size is not None and (
                isinstance(n_size, bool) or not isinstance(n_size, int) or
                n_size < 0):
            raise FeedbackError(f"文件 size_bytes 非法: {str_rel}", k_exit_cli)
        if str_status == "verified" and (str_sha is None or n_size is None):
            raise FeedbackError(f"已验证文件缺少 sha256/size_bytes: {str_rel}",
                                k_exit_cli)
        path_file = js_info.get("path_file")
        if path_file is None:
            path_file = path_input.joinpath(*str_rel.split("/"))
        path_file = Path(path_file).expanduser()
        if not path_file.is_absolute():
            path_file = path_input / path_file
        path_file = path_file.resolve()
        if not _is_within(path_file, path_input):
            raise FeedbackError(f"文件路径逃出输入目录: {str_rel}", k_exit_cli)
        map_files[str_rel] = {
            "path": str_rel,
            "path_file": path_file,
            "sha256": str_sha,
            "size_bytes": n_size,
            "status": str_status,
        }

    v_episodes = []
    set_seen = set()
    for js_ep_raw in js_episodes_raw:
        if not isinstance(js_ep_raw, dict):
            raise FeedbackError("episodes 条目必须是对象", k_exit_cli)
        str_episode_id = js_ep_raw.get("episode_id")
        if not isinstance(str_episode_id, str) or not str_episode_id:
            raise FeedbackError("episode 缺少 episode_id", k_exit_cli)
        if str_episode_id in set_seen:
            raise FeedbackError(f"同一批次 episode_id 重复: {str_episode_id}",
                                k_exit_cli)
        set_seen.add(str_episode_id)
        str_mode = js_ep_raw.get("delivery_mode")
        if str_mode not in k_delivery_modes:
            raise FeedbackError(
                f"episode {str_episode_id} 的 delivery_mode 非法: {str_mode!r}",
                k_exit_cli)
        str_status = js_ep_raw.get("status")
        if str_status not in k_bundle_statuses:
            raise FeedbackError(
                f"episode {str_episode_id} 的核验状态非法: {str_status!r}",
                k_exit_cli)
        v_logs = js_ep_raw.get("log_paths")
        if v_logs is None:
            v_logs = []
        if not isinstance(v_logs, list) or any(not isinstance(item, str) for item in v_logs):
            raise FeedbackError(f"episode {str_episode_id} 的 log_paths 非法",
                                k_exit_cli)
        v_episodes.append({
            "episode_id": str_episode_id,
            "delivery_mode": str_mode,
            "status": str_status,
            "issues": _normalize_issues(js_ep_raw.get("issues")),
            "summary": js_ep_raw.get("summary") if isinstance(
                js_ep_raw.get("summary"), dict) else None,
            "summary_line": js_ep_raw.get("summary_line")
            if isinstance(js_ep_raw.get("summary_line"), int) and
            not isinstance(js_ep_raw.get("summary_line"), bool) else None,
            "metadata": js_ep_raw.get("metadata") if isinstance(
                js_ep_raw.get("metadata"), dict) else None,
            "deployment_identity": js_ep_raw.get("deployment_identity")
            if isinstance(js_ep_raw.get("deployment_identity"), dict) else None,
            "raw_path": js_ep_raw.get("raw_path"),
            "metadata_path": js_ep_raw.get("metadata_path"),
            "log_paths": v_logs,
        })

    return {
        "transfer_id": str_transfer_id,
        "manifest_sha256": str_manifest_sha,
        "checksums_sha256": js_report.get("checksums_sha256"),
        "created_at": str_created_at,
        "files": map_files,
        "episodes": v_episodes,
        "batch_issues": _normalize_issues(js_report.get("batch_issues")),
    }


# ---------------------------------------------------------------------------
# episode 事实与血缘载荷
# ---------------------------------------------------------------------------

def _pick_field(js_metadata, js_summary, str_key, v_issues, str_episode_id):
    js_left = js_metadata.get(str_key) if isinstance(js_metadata, dict) else None
    js_right = js_summary.get(str_key) if isinstance(js_summary, dict) else None
    if js_left is not None and js_right is not None and \
            _compact_bytes(js_left) != _compact_bytes(js_right):
        v_issues.append(_issue(
            "conflict", None,
            f"episode_identity_mismatch:{str_key}:{str_episode_id}"))
        return js_left, True
    return (js_left if js_left is not None else js_right), False


def _deployment_binding(opt_binding, str_fallback_reason: str):
    """只接受哈希核验侧车中明确声明的绑定；不合成 session，不用模型版本顶替。"""

    if not isinstance(opt_binding, dict):
        return {"identity_status": "missing",
                "missing_reason": str_fallback_reason}, None
    str_status = opt_binding.get("identity_status")
    if str_status == "not_applicable":
        return {"identity_status": "not_applicable"}, None
    if str_status == "missing":
        str_reason = opt_binding.get("missing_reason")
        if not isinstance(str_reason, str) or not str_reason:
            str_reason = str_fallback_reason
        return {"identity_status": "missing",
                "missing_reason": str_reason[:512]}, None
    if str_status != "verified":
        return {"identity_status": "missing",
                "missing_reason": str_fallback_reason}, _issue(
            "conflict", None, f"deployment_identity_status_unknown:{str_status!r}")
    str_service_run = opt_binding.get("service_run_id")
    if not isinstance(str_service_run, str) or not str_service_run:
        # service_id 不是实际会话；缺 service_run_id 时明确记缺口，不合成。
        return {"identity_status": "missing",
                "missing_reason": "deployment_binding_missing_service_run_id"}, None
    str_release_id = opt_binding.get("release_id")
    str_release_sha = opt_binding.get("release_sha256")
    if not isinstance(str_release_id, str) or not str_release_id or \
            not isinstance(str_release_sha, str) or \
            k_re_sha256.fullmatch(str_release_sha) is None:
        return {"identity_status": "missing",
                "missing_reason": "deployment_binding_incomplete"}, _issue(
            "conflict", None, "deployment_binding_incomplete")
    js_out = {
        "identity_status": "verified",
        "service_run_id": str_service_run,
        "release_id": str_release_id,
        "release_sha256": str_release_sha,
    }
    for str_field in ("deployment_id", "runtime_id", "runtime_manifest_sha256",
                      "bound_at"):
        js_value = opt_binding.get(str_field)
        if isinstance(js_value, str) and js_value:
            js_out[str_field] = js_value
    if opt_binding.get("identity_source") == "bound_runtime_session":
        js_out["identity_source"] = "bound_runtime_session"
    return js_out, None


def _normalized_episode_payload(str_episode_id: str, js_stable: dict,
                                js_binding: dict) -> Tuple[Optional[dict], List[dict]]:
    v_issues = []
    str_robot_id = js_stable.get("robot_id")
    str_recording_status = js_stable.get("recording_status")
    str_ended_at = js_stable.get("ended_at")
    if len(str_episode_id.encode("utf-8")) > 256:
        v_issues.append(_issue("missing", None, "lineage_episode_id_too_long"))
    if not isinstance(str_robot_id, str) or not str_robot_id:
        v_issues.append(_issue("missing", None, "lineage_missing_robot_id"))
    elif len(str_robot_id.encode("utf-8")) > 256:
        v_issues.append(_issue("missing", None, "lineage_robot_id_too_long"))
    if str_recording_status not in ("saved", "not_saved"):
        v_issues.append(_issue("missing", None, "lineage_missing_recording_status"))
    if not _is_rfc3339(str_ended_at):
        v_issues.append(_issue("missing", None, "lineage_missing_ended_at"))
    if v_issues:
        return None, v_issues
    js_payload = {
        "schema_version": 1,
        "episode_id": str_episode_id,
        "robot_id": str_robot_id,
        "recording_status": str_recording_status,
        "deployment_ref": js_binding,
    }
    return js_payload, []


def _lineage_record_id(str_episode_id: str) -> str:
    str_canonical = _canonical_episode_id(str_episode_id)
    return "online-feedback/summary/" + _sha256_bytes(
        str_canonical.encode("utf-8"))[:32]


# ---------------------------------------------------------------------------
# 包发布
# ---------------------------------------------------------------------------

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
        js_res = transport.request_json(
            "PUT",
            f"/v1/packages/{str_package_id}/versions/{int(n_version)}/manifest",
            opt_json=js_manifest,
            map_headers={"Idempotency-Key": str_key},
        )
        return ManifestResult.from_json(js_res)
    return client.set_manifest(str_package_id, int(n_version), js_manifest)


def _keys(str_scope: str, str_role: str) -> Dict[str, str]:
    # 对完整 scope（含 :v<parent> 等后缀）取摘要；直接截断前 32 字符会把版本后缀丢掉，
    # 导致不同版本复用同一幂等键并被服务端判为 idempotency_conflict。
    str_scope_sha = _sha256_bytes(str_scope.encode("utf-8"))[:32]
    str_base = f"fb:{str_scope_sha}:{str_role[:3]}"
    return {
        "package": str_base + ":pkg",
        "version": str_base + ":ver",
        "manifest": str_base + ":man",
        "publish": str_base + ":pub",
        "upload": str_base + ":up",
    }


def _get_version_opt(client, str_package_id: str, n_version: int):
    from sp_client.errors import SpGoneError, SpNotFoundError

    try:
        return client.get_version(str_package_id, n_version)
    except (SpGoneError, SpNotFoundError):
        return None


def _verify_version_entries(js_version, v_files: List[dict]) -> bool:
    if js_version is None or js_version.str_state not in ("PUBLISHED", "published"):
        return False
    map_entries = {js_entry.get("path"): js_entry for js_entry in js_version.entries()}
    if set(map_entries) != {js_file["path"] for js_file in v_files}:
        return False
    for js_file in v_files:
        js_entry = map_entries.get(js_file["path"])
        if not js_entry:
            return False
        if js_entry.get("sha256") != js_file["sha256"]:
            return False
        if int(js_entry.get("size") or js_entry.get("size_bytes") or -1) != \
                int(js_file["size_bytes"]):
            return False
    return True


def _checkpoint(store: "_StateStore", journal: dict) -> None:
    """把已发生的发布阶段/上传检查点原子落盘，便于崩溃后恢复。"""

    if journal.pop("_dirty", False):
        store.save_transfer(journal)


def _version_matches_manifest(js_version, js_manifest: dict) -> bool:
    """已 checkpoint 的 manifest 是否与当前暂存字节/tags 完全一致。"""

    if js_version is None or not isinstance(js_version.opt_manifest, dict):
        return False
    map_got = {
        str(js_entry.get("path")): (js_entry.get("role"), js_entry.get("blob_id"))
        for js_entry in js_version.entries()
    }
    map_want = {
        str(js_entry.get("path")): (js_entry.get("role"), js_entry.get("blob_id"))
        for js_entry in js_manifest.get("entries") or []
    }
    if map_got != map_want:
        return False
    return _compact_bytes(js_version.opt_manifest.get("metadata") or {}) == \
        _compact_bytes(js_manifest.get("metadata") or {})


def _upload_files(client, journal: dict, js_op: dict, v_files: List[dict],
                  str_scope: str, store: "_StateStore") -> Dict[str, str]:
    map_keys = _keys(str_scope, js_op.get("role", "raw"))
    map_blobs: Dict[str, dict] = js_op.setdefault("blobs", {})
    map_blob_ids: Dict[str, str] = {}
    for js_file in sorted(v_files, key=lambda item: item["path"]):
        str_rel = js_file["path"]
        str_sha = js_file["sha256"]
        n_size = js_file["size_bytes"]
        str_cache_key = str_rel + "@" + str_sha
        js_cached = map_blobs.get(str_cache_key)
        if js_cached is not None:
            if js_cached.get("sha256") != str_sha or js_cached.get("size") != n_size:
                raise FeedbackError("恢复日志中的 blob 记录与文件不一致",
                                    k_exit_invalid)
            map_blob_ids[str_rel] = js_cached["blob_id"]
            continue
        blob = client.upload_file(
            js_file["path_file"],
            opt_idempotency_key=f"{map_keys['upload']}:{str_sha[:16]}",
        )
        if int(getattr(blob, "n_size", -1)) != int(n_size) or \
                getattr(blob, "str_sha256", None) != str_sha:
            raise FeedbackError(
                f"上传返回大小/摘要与本地文件不一致: {str_rel}", k_exit_invalid)
        map_blobs[str_cache_key] = {
            "blob_id": blob.str_blob_id,
            "sha256": str_sha,
            "size": n_size,
        }
        map_blob_ids[str_rel] = blob.str_blob_id
        journal["_dirty"] = True
        _checkpoint(store, journal)
    return map_blob_ids


def _ensure_created(client, journal: dict, js_op: dict, str_scope: str,
                    store: "_StateStore") -> Tuple[str, int]:
    """创建/恢复包与版本；创建结果未知超过 TTL 时 fail closed。"""

    map_keys = _keys(str_scope, js_op.get("role", "raw"))
    if not js_op.get("package_id"):
        if js_op.get("stage") == "creating_package" and \
                int(time.time()) - int(js_op.get("started_at", 0)) > _recovery_ttl_seconds():
            raise FeedbackError(
                "包创建结果未知且已超过恢复 TTL；拒绝新建第二个包，请人工核对",
                k_exit_invalid)
        if js_op.get("stage") != "creating_package" or not js_op.get("started_at"):
            js_op["started_at"] = int(time.time())
        js_op["stage"] = "creating_package"
        journal["_dirty"] = True
        _checkpoint(store, journal)
        pkg = client.create_package(opt_idempotency_key=map_keys["package"])
        js_op["package_id"] = pkg.str_package_id
        js_op["stage"] = "package_created"
        journal["_dirty"] = True
        _checkpoint(store, journal)
    str_package_id = js_op["package_id"]
    if not js_op.get("version"):
        if js_op.get("stage") == "creating_version" and \
                int(time.time()) - int(js_op.get("started_at", 0)) > _recovery_ttl_seconds():
            raise FeedbackError(
                "版本创建结果未知且已超过恢复 TTL；拒绝新建第二个版本，请人工核对",
                k_exit_invalid)
        if js_op.get("stage") != "creating_version" or not js_op.get("started_at"):
            js_op["started_at"] = int(time.time())
        js_op["stage"] = "creating_version"
        journal["_dirty"] = True
        _checkpoint(store, journal)
        ver = client.create_version(
            str_package_id, 0,
            opt_note=js_op.get("note") or "online feedback",
            opt_idempotency_key=map_keys["version"],
        )
        js_op["version"] = int(ver.n_version)
        js_op["stage"] = "version_created"
        journal["_dirty"] = True
        _checkpoint(store, journal)
    return str_package_id, int(js_op["version"])


def _publish_package(client, journal: dict, js_op: dict,
                     v_files: List[dict], js_tags: dict,
                     str_scope: str, str_note: str,
                     store: "_StateStore") -> dict:
    """发布一个单版本包；重放时按 journal + get_version 恢复。"""

    from sp_client.manifest import build_manifest

    js_op["role"] = js_op.get("role", "raw")
    js_op["note"] = str_note
    if js_op.get("stage") == "published" and js_op.get("pin"):
        js_pin = js_op["pin"]
        if not all(js_pin.get(str_key) for str_key in
                   ("package_id", "version", "manifest_digest", "package_path")):
            raise FeedbackError("恢复日志中的 published pin 不完整", k_exit_invalid)
        return js_pin

    str_package_id, n_version = _ensure_created(client, journal, js_op, str_scope, store)
    # 清单与发布键按具体版本命名；同一版本的恢复重放不会落到另一版本。
    map_keys = _keys(str_scope + ":v" + str(n_version), js_op["role"])
    map_blob_ids = _upload_files(client, journal, js_op, v_files, str_scope, store)
    v_entries = [
        {"path": js_file["path"], "role": js_file["role"],
         "blob_id": map_blob_ids[js_file["path"]]}
        for js_file in sorted(v_files, key=lambda item: item["path"])
    ]
    js_manifest = build_manifest(
        v_entries,
        opt_tags=js_tags,
        opt_captured_at=js_op.get("captured_at"),
    )

    js_version = None
    try:
        js_version = client.get_version(str_package_id, n_version)
    except Exception:
        js_version = None
    b_published = js_version is not None and \
        js_version.str_state in ("PUBLISHED", "published")
    if b_published:
        if not _verify_version_entries(js_version, v_files):
            raise FeedbackError(
                "已存在的已发布版本与本次文件/摘要不一致，拒绝覆盖",
                k_exit_invalid)
        if js_op.get("manifest_digest") and \
                js_version.opt_manifest_digest != js_op["manifest_digest"]:
            raise FeedbackError(
                "已发布版本的 manifest digest 与恢复日志不一致，拒绝继续",
                k_exit_invalid)
        js_op["manifest_digest"] = js_version.opt_manifest_digest
        js_op["stage"] = "published"
        js_op["pin"] = {
            "package_id": str_package_id,
            "version": n_version,
            "manifest_digest": js_op["manifest_digest"],
            "package_path": v_files[0]["path"],
            "sha256": v_files[0]["sha256"],
            "size_bytes": v_files[0]["size_bytes"],
        }
        journal["_dirty"] = True
        _checkpoint(store, journal)
        return js_op["pin"]

    if js_op.get("manifest_digest"):
        # 上次已知 manifest digest：只有服务端仍是同一摘要且条目/tags 与当前暂存内容
        # 完全一致时才复用；否则 fail closed，绝不把旧摘要发布成新回执/新内容。
        if js_version is None or \
                js_version.opt_manifest_digest != js_op["manifest_digest"] or \
                not _version_matches_manifest(js_version, js_manifest):
            raise FeedbackError(
                "checkpointed manifest digest 与当前暂存内容不一致；"
                "拒绝发布旧摘要，请人工核对恢复状态", k_exit_invalid)
        str_manifest_digest = js_op["manifest_digest"]
    else:
        js_op["stage"] = "setting_manifest"
        journal["_dirty"] = True
        _checkpoint(store, journal)
        res = _set_manifest_with_key(client, str_package_id, n_version,
                                     js_manifest, map_keys["manifest"])
        str_manifest_digest = res.str_manifest_digest
        js_op["manifest_digest"] = str_manifest_digest
        js_op["stage"] = "manifest_set"
        journal["_dirty"] = True
        _checkpoint(store, journal)

    js_op["stage"] = "publishing"
    journal["_dirty"] = True
    _checkpoint(store, journal)
    client.publish_version(str_package_id, n_version, str_manifest_digest,
                           opt_idempotency_key=map_keys["publish"])
    js_op["stage"] = "published"
    js_op["pin"] = {
        "package_id": str_package_id,
        "version": n_version,
        "manifest_digest": str_manifest_digest,
        "package_path": v_files[0]["path"],
        "sha256": v_files[0]["sha256"],
        "size_bytes": v_files[0]["size_bytes"],
    }
    journal["_dirty"] = True
    _checkpoint(store, journal)
    return js_op["pin"]


def _reserved_pin(js_reserved: dict, str_digest: str) -> dict:
    return {
        "package_id": js_reserved["package_id"],
        "version": int(js_reserved["version"]),
        "manifest_digest": str_digest,
        "package_path": js_reserved["raw_path"],
        "sha256": js_reserved["raw_sha256"],
        "size_bytes": int(js_reserved["size_bytes"]),
    }


def _publish_reserved_package(client, journal: dict, js_op: dict,
                              js_reserved: dict, v_files: List[dict],
                              js_tags: dict, store: "_StateStore") -> dict:
    """在服务端已固定的预留包/版本上发布，不创建第二个包。

    - 已发布：以服务端版本为权威 pin 直接返回，不再上传/写清单。
    - 尚未写清单：上传本地字节后写首个规范清单；并发写入者先到时不覆盖，读取其
      摘要继续发布。
    - 已有清单：只按现有摘要发布，不重写清单；raw 路径必须等于预留的规范路径。
    """

    from sp_client.manifest import build_manifest

    str_package_id = js_reserved["package_id"]
    n_version = int(js_reserved["version"])
    str_canonical_path = js_reserved["raw_path"]
    js_version = _get_version_opt(client, str_package_id, n_version)
    if js_version is None:
        raise FeedbackError("反馈预留引用的版本不存在", k_exit_invalid)
    if js_version.str_state in ("PUBLISHED", "published"):
        str_digest = js_version.opt_manifest_digest or js_reserved.get("manifest_digest")
        if not str_digest:
            raise FeedbackError("已发布预留版本缺少 manifest digest", k_exit_invalid)
        if js_reserved.get("manifest_digest") and \
                str_digest != js_reserved["manifest_digest"]:
            raise FeedbackError("已发布预留版本摘要与预留不一致", k_exit_invalid)
        return _reserved_pin(js_reserved, str_digest)
    if js_version.str_state not in ("DRAFT", "draft"):
        raise FeedbackError("预留版本状态不可发布", k_exit_invalid)

    map_keys = _keys("reserved:" + str_package_id + ":v" + str(n_version), "raw")
    if js_version.opt_manifest is None:
        map_blob_ids = _upload_files(client, journal, {"role": "raw", "blobs": {}},
                                     v_files, "reserved", store)
        v_entries = [
            {"path": str_canonical_path if js_file["role"] == "raw" else js_file["path"],
             "role": js_file["role"], "blob_id": map_blob_ids[js_file["path"]]}
            for js_file in sorted(v_files, key=lambda item: item["path"])
        ]
        js_manifest = build_manifest(v_entries, opt_tags=js_tags,
                                     opt_captured_at=js_op.get("captured_at"))
        try:
            res = _set_manifest_with_key(client, str_package_id, n_version,
                                         js_manifest, map_keys["manifest"])
            str_digest = res.str_manifest_digest
        except Exception as exc:
            # 并发接收者已写首个清单：不覆盖，读取其摘要继续；只接受规范 raw 路径。
            if not _is_conflict(exc):
                raise
            js_version = _get_version_opt(client, str_package_id, n_version)
            if js_version is None or js_version.opt_manifest is None:
                raise FeedbackError(
                    "预留清单并发写入后无法读取，拒绝继续", k_exit_invalid)
            str_digest = js_version.opt_manifest_digest
    else:
        v_raw = [js_entry for js_entry in js_version.entries()
                 if js_entry.get("role") == "raw"]
        if len(v_raw) != 1 or v_raw[0].get("path") != str_canonical_path:
            raise FeedbackError("现有预留清单的 raw 路径不是规范路径",
                                k_exit_invalid)
        str_sha = v_raw[0].get("sha256")
        if str_sha and str_sha != js_reserved["raw_sha256"]:
            raise FeedbackError("现有预留清单的 raw 摘要与预留不一致",
                                k_exit_invalid)
        n_size = v_raw[0].get("size_bytes") or v_raw[0].get("size")
        if n_size is not None and int(n_size) != int(js_reserved["size_bytes"]):
            raise FeedbackError("现有预留清单的 raw 字节数与预留不一致",
                                k_exit_invalid)
        str_digest = js_version.opt_manifest_digest

    if not str_digest:
        raise FeedbackError("预留版本缺少 manifest digest", k_exit_invalid)
    try:
        client.publish_version(str_package_id, n_version, str_digest,
                               opt_idempotency_key=map_keys["publish"])
    except Exception as exc:
        if not _is_conflict(exc):
            raise
        js_version = _get_version_opt(client, str_package_id, n_version)
        if js_version is None or js_version.str_state not in ("PUBLISHED", "published"):
            raise
        str_digest = js_version.opt_manifest_digest or str_digest
    return _reserved_pin(js_reserved, str_digest)


def _is_conflict(exc: Exception) -> bool:
    """是否为服务端业务冲突（409）；只按状态/稳定 code 判定。"""

    if getattr(exc, "opt_status", None) == 409:
        return True
    return getattr(exc, "opt_code", None) in (
        "invalid_state", "version_conflict", "feedback_episode_conflict",
        "invalid_manifest", k_code_raw_conflict)


def _conflict_reason(exc: Exception) -> str:
    """把服务端冲突映射为稳定、无自由文本的回执原因。"""

    str_code = getattr(exc, "opt_code", None)
    if str_code == "feedback_episode_conflict":
        return k_code_identity_conflict
    if str_code in ("invalid_manifest", "version_conflict", k_code_raw_conflict):
        return k_code_raw_conflict
    if str_code == "invalid_state":
        return k_code_publish_failed
    return k_code_raw_conflict


def _verify_raw_pin(client, js_pin: dict) -> Tuple[bool, Optional[str]]:
    if not isinstance(js_pin, dict):
        return False, k_code_published_raw_unavailable
    try:
        js_version = client.get_version(js_pin.get("package_id"),
                                        int(js_pin.get("version") or 0))
    except Exception:
        return False, k_code_published_raw_unavailable
    if js_version is None or js_version.str_state not in ("PUBLISHED", "published"):
        return False, k_code_published_raw_unavailable
    if js_pin.get("manifest_digest") and \
            js_version.opt_manifest_digest != js_pin["manifest_digest"]:
        return False, k_code_published_raw_unavailable
    str_package_path = js_pin.get("package_path") or js_pin.get("transfer_path")
    for js_entry in js_version.entries():
        if js_entry.get("path") != str_package_path:
            continue
        if js_entry.get("sha256") != js_pin.get("sha256"):
            return False, k_code_raw_conflict
        if int(js_entry.get("size") or js_entry.get("size_bytes") or -1) != \
                int(js_pin.get("size_bytes") or -1):
            return False, k_code_raw_conflict
        return True, None
    return False, k_code_published_raw_unavailable


def _evidence_content_digest(map_files: Dict[str, dict]) -> str:
    lines = []
    for str_path in sorted(map_files):
        js_file = map_files[str_path]
        lines.append(f"{str_path}\n{js_file['sha256']}\n{js_file['size_bytes']}\n")
    return _sha256_bytes("".join(lines).encode("utf-8"))


def _publish_evidence(client, journal: dict, map_files: Dict[str, dict],
                      js_tags: dict, store: "_StateStore") -> Tuple[Optional[dict], bool]:
    """发布或重放证据包；返回 (pin, replayed)。"""

    js_evidence = journal.setdefault("evidence", {})
    v_versions = js_evidence.setdefault("versions", [])
    str_content = _evidence_content_digest(map_files)
    if v_versions and v_versions[-1].get("content_digest") == str_content:
        js_last = v_versions[-1]
        js_version = _get_version_opt(client, js_last.get("package_id"),
                                      int(js_last.get("version") or 0))
        if _verify_version_entries(
                js_version,
                [{"path": str_path,
                  "sha256": js_file["sha256"],
                  "size_bytes": js_file["size_bytes"]}
                 for str_path, js_file in sorted(map_files.items())]):
            return {
                "package_id": js_last["package_id"],
                "version": js_last["version"],
                "manifest_digest": js_last["manifest_digest"],
                "receipt_sha256": js_last["receipt_sha256"],
                "path": "receipt.json",
            }, True

    js_op = js_evidence.setdefault("op", {"stage": "new", "started_at": int(time.time())})
    js_op["role"] = "evidence"
    # 版本号由服务端分配；创建键按 transfer 作用域固定，重试不会新建第二个包。
    # 冲突尝试使用独立 scope（evidence_scope_key），不把冲突版本混入原 transfer 证据包。
    v_scope_material = [journal["endpoint"], journal["project_id"],
                        "evidence", journal["transfer_id"]]
    if journal.get("evidence_scope_key"):
        v_scope_material.append(str(journal["evidence_scope_key"]))
    str_scope = _scope_sha(*v_scope_material)
    if not js_op.get("package_id"):
        if js_op.get("stage") == "creating_package" and \
                int(time.time()) - int(js_op.get("started_at", 0)) > _recovery_ttl_seconds():
            raise FeedbackError(
                "证据包创建结果未知且已超过恢复 TTL；拒绝新建第二个包",
                k_exit_invalid)
        if js_op.get("stage") != "creating_package" or not js_op.get("started_at"):
            js_op["started_at"] = int(time.time())
        js_op["stage"] = "creating_package"
        journal["_dirty"] = True
        _checkpoint(store, journal)
        pkg = client.create_package(opt_idempotency_key=_keys(str_scope, "evidence")["package"])
        js_op["package_id"] = pkg.str_package_id
        js_op["stage"] = "package_created"
        journal["_dirty"] = True
        _checkpoint(store, journal)
    str_package_id = js_op["package_id"]
    v_files = [
        {"path": str_path, "role": js_file["role"],
         "sha256": js_file["sha256"], "size_bytes": js_file["size_bytes"],
         "path_file": js_file["path_file"]}
        for str_path, js_file in sorted(map_files.items())
    ]
    # 崩溃发生在“已发布但尚未追加版本记录”时：同内容则补记并重放；内容已变则
    # 新建下一版本，绝不在已发布版本上重写。
    if js_op.get("stage") == "published" and js_op.get("version") and js_op.get("pin"):
        n_published = int(js_op["version"])
        js_published = _get_version_opt(client, str_package_id, n_published)
        if _verify_version_entries(js_published, v_files):
            str_receipt_sha = map_files["receipt.json"]["sha256"]
            if not v_versions or v_versions[-1].get("version") != n_published:
                v_versions.append({
                    "version": n_published,
                    "package_id": str_package_id,
                    "manifest_digest": js_op["pin"]["manifest_digest"],
                    "content_digest": str_content,
                    "receipt_sha256": str_receipt_sha,
                    "created_at": int(time.time()),
                })
            js_pin = dict(js_op["pin"])
            js_op["version"] = None
            js_op["manifest_digest"] = None
            js_op["stage"] = "idle"
            journal["_dirty"] = True
            _checkpoint(store, journal)
            return {
                "package_id": str_package_id,
                "version": n_published,
                "manifest_digest": js_pin["manifest_digest"],
                "receipt_sha256": str_receipt_sha,
                "path": "receipt.json",
            }, False
        js_op["version"] = None
        js_op["manifest_digest"] = None
        js_op["pin"] = None
        js_op["stage"] = "idle"
        journal["_dirty"] = True
        _checkpoint(store, journal)
    n_parent = int(v_versions[-1]["version"]) if v_versions else 0
    # version 只表示“正在创建/发布的那个版本”；成功追加版本记录后清空。
    if not js_op.get("version") or int(js_op["version"]) <= n_parent:
        if js_op.get("stage") == "creating_version" and \
                int(time.time()) - int(js_op.get("started_at", 0)) > _recovery_ttl_seconds():
            raise FeedbackError(
                "证据版本创建结果未知且已超过恢复 TTL；拒绝新建第二个版本",
                k_exit_invalid)
        if js_op.get("stage") != "creating_version" or not js_op.get("started_at"):
            js_op["started_at"] = int(time.time())
        js_op["stage"] = "creating_version"
        journal["_dirty"] = True
        _checkpoint(store, journal)
        ver = client.create_version(
            str_package_id, n_parent,
            opt_note=f"online feedback receipt {journal['transfer_id']}",
            opt_idempotency_key=_keys(str_scope + ":v" + str(n_parent),
                                      "evidence")["version"],
        )
        js_op["version"] = int(ver.n_version)
        js_op["stage"] = "version_created"
        js_op["manifest_digest"] = None
        journal["_dirty"] = True
        _checkpoint(store, journal)
    n_version = int(js_op["version"])

    js_pin = _publish_package(client, journal, js_op, v_files, js_tags,
                              str_scope, "online feedback receipt", store)
    js_version = client.get_version(str_package_id, n_version)
    if not _verify_version_entries(js_version, v_files):
        raise FeedbackError(
            "已存在/刚发布的证据版本与本次内容不一致，拒绝覆盖或错误追加",
            k_exit_invalid)
    str_receipt_sha = None
    for js_entry in js_version.entries():
        if js_entry.get("path") == "receipt.json":
            str_receipt_sha = js_entry.get("sha256")
            break
    if not str_receipt_sha:
        raise FeedbackError("证据包缺少 receipt.json", k_exit_invalid)
    js_version_entry = {
        "version": n_version,
        "package_id": str_package_id,
        "manifest_digest": js_pin["manifest_digest"],
        "content_digest": str_content,
        "receipt_sha256": str_receipt_sha,
        "created_at": int(time.time()),
    }
    if not v_versions or v_versions[-1].get("version") != n_version:
        v_versions.append(js_version_entry)
    js_op["version"] = None
    js_op["manifest_digest"] = None
    js_op["stage"] = "idle"
    journal["_dirty"] = True
    _checkpoint(store, journal)
    return {
        "package_id": str_package_id,
        "version": n_version,
        "manifest_digest": js_pin["manifest_digest"],
        "receipt_sha256": str_receipt_sha,
        "path": "receipt.json",
    }, False


# ---------------------------------------------------------------------------
# 证据目录与血缘文件
# ---------------------------------------------------------------------------

def _copy_evidence_file(path_src: Path, path_dst: Path) -> dict:
    path_dst.parent.mkdir(parents=True, exist_ok=True)
    n_size = 0
    digest = hashlib.sha256()
    with path_src.open("rb") as h_in, path_dst.open("wb") as h_out:
        for by_chunk in iter(lambda: h_in.read(1024 * 1024), b""):
            n_size += len(by_chunk)
            digest.update(by_chunk)
            h_out.write(by_chunk)
    return {"path": None, "path_file": path_dst, "sha256": digest.hexdigest(),
            "size_bytes": n_size}


def _stage_evidence(path_tmp: Path, path_input: Path, js_report: dict,
                    map_files: Dict[str, dict], map_summary_files: Dict[str, dict],
                    map_planned: Dict[str, dict]) -> Dict[str, dict]:
    map_out: Dict[str, dict] = {}

    def _add(str_dst: str, str_src_rel: str, str_what: str) -> None:
        str_dst = _safe_relative(str_dst, "证据路径")
        if str_dst in map_out:
            return
        js_info = map_files.get(str_src_rel)
        if js_info is None or js_info["status"] != "verified":
            return
        path_src = _resolve_source(path_input, str_src_rel, str_what)
        if path_src.stat().st_size != js_info["size_bytes"]:
            raise FeedbackError(f"{str_what} 在核验后大小变化: {str_src_rel}",
                                k_exit_invalid)
        js_copied = _copy_evidence_file(path_src, path_tmp.joinpath(
            *str_dst.split("/")))
        if js_copied["sha256"] != js_info["sha256"] or \
                js_copied["size_bytes"] != js_info["size_bytes"]:
            raise FeedbackError(f"{str_what} 在核验后内容变化: {str_src_rel}",
                                k_exit_invalid)
        js_copied["path"] = str_dst
        js_copied["role"] = "auxiliary"
        map_out[str_dst] = js_copied

    # 原始清单与校验和：只保存核验通过的副本。
    if "manifest.json" in map_files:
        _add("manifest.json", "manifest.json", "原始清单")
    if "checksums.sha256" in map_files:
        _add("checksums.sha256", "checksums.sha256", "原始校验和")
    # 摘要源文件：保留原始 JSONL 引用。
    for str_rel in sorted(map_summary_files):
        str_dst = "summaries/" + _basename(str_rel)
        if str_dst in map_out:
            str_dst = "summaries/" + _sha256_bytes(
                str_rel.encode("utf-8"))[:12] + "-" + _basename(str_rel)
        _add(str_dst, str_rel, "摘要 JSONL")
        for js_planned in map_planned.values():
            js_summary = js_planned.get("summary")
            if js_summary and js_summary.get("transfer_path") == str_rel:
                js_summary["evidence_path"] = str_dst
    # 配套元数据与日志：只复制已验证文件。
    for str_episode_id, js_planned in sorted(map_planned.items()):
        js_metadata = js_planned.get("metadata")
        if js_metadata:
            str_dst = "metadata/" + _sha256_bytes(
                str_episode_id.encode("utf-8"))[:16] + ".json"
            _add(str_dst, js_metadata["transfer_path"], "配套元数据")
            js_metadata["evidence_path"] = str_dst
        for js_log in js_planned.get("logs") or []:
            str_reason_src = js_log["transfer_path"]
            str_dst = "logs/" + js_log["sha256"][:12] + "-" + _basename(str_reason_src)
            if str_dst in map_out and \
                    map_out[str_dst]["sha256"] != js_log["sha256"]:
                str_dst = "logs/" + js_log["sha256"][:12] + "-" + \
                    _sha256_bytes(str_reason_src.encode("utf-8"))[:12] + "-" + \
                    _basename(str_reason_src)
            _add(str_dst, str_reason_src, "异常日志")
            js_log["evidence_path"] = str_dst
    return map_out


def _write_file(path_file: Path, by_data: bytes) -> dict:
    path_file.parent.mkdir(parents=True, exist_ok=True)
    path_file.write_bytes(by_data)
    return {"path": None, "path_file": path_file,
            "sha256": _sha256_bytes(by_data), "size_bytes": len(by_data)}


def _build_lineage_files(path_tmp: Path, js_report: dict,
                         map_planned: Dict[str, dict],
                         map_evidence: Dict[str, dict]) -> dict:
    """生成规范化 episode_summary 源载荷、索引、清单与校验和。"""

    v_records = []
    v_payload_files = []
    n_index = 0
    for str_episode_id in sorted(map_planned):
        js_planned = map_planned[str_episode_id]
        js_payload = js_planned.get("lineage_payload")
        if js_payload is None:
            continue
        n_index += 1
        str_rel = f"lineage/summary-{n_index:04d}.json"
        js_written = _write_file(
            path_tmp.joinpath(*str_rel.split("/")),
            _compact_bytes(js_payload) + b"\n")
        js_written["role"] = "auxiliary"
        js_written["path"] = str_rel
        map_evidence[str_rel] = js_written
        v_payload_files.append(js_written)
        v_records.append({
            "record_type": "episode_summary",
            "payload_schema_version": 1,
            "record_id": js_planned["lineage_record_id"],
            "producer": {"component": "online-feedback", "version": "1"},
            "occurred_at": js_planned["stable_identity"]["ended_at"],
            "event_seq": None,
            "source": {
                "path": str_rel,
                "sha256": js_written["sha256"],
                "locator": {"kind": "json_pointer", "value": ""},
            },
            "correction": None,
        })
    if not v_records:
        return {"records": [], "index": None, "manifest": None, "checksums": None}

    js_index = {
        "schema_version": 1,
        "transfer_id": js_report["transfer_id"],
        "created_at": js_report["created_at"],
        "records": v_records,
    }
    js_index_written = _write_file(
        path_tmp / "lineage-index.json", _pretty_bytes(js_index))
    js_index_written["role"] = "auxiliary"
    js_index_written["path"] = "lineage-index.json"
    map_evidence["lineage-index.json"] = js_index_written

    v_manifest_files = [{
        "path": js_index_written["path"],
        "size_bytes": js_index_written["size_bytes"],
        "sha256": js_index_written["sha256"],
    }]
    for js_file in sorted(v_payload_files, key=lambda item: item["path"]):
        v_manifest_files.append({
            "path": js_file["path"],
            "size_bytes": js_file["size_bytes"],
            "sha256": js_file["sha256"],
        })
    js_manifest = {
        "schema_version": 1,
        "transfer_id": js_report["transfer_id"],
        "created_at": js_report["created_at"],
        "files": v_manifest_files,
        "external_refs": [],
    }
    js_manifest_written = _write_file(
        path_tmp / "lineage-transfer-manifest.json", _pretty_bytes(js_manifest))
    js_manifest_written["role"] = "auxiliary"
    js_manifest_written["path"] = "lineage-transfer-manifest.json"
    map_evidence["lineage-transfer-manifest.json"] = js_manifest_written

    v_checksum_lines = []
    for js_file in [js_manifest_written, js_index_written] + v_payload_files:
        v_checksum_lines.append(
            f"{js_file['sha256']}  {js_file['path']}\n")
    by_checksums = "".join(sorted(v_checksum_lines)).encode("utf-8")
    js_checksums = _write_file(path_tmp / "lineage-checksums.sha256", by_checksums)
    js_checksums["role"] = "auxiliary"
    js_checksums["path"] = "lineage-checksums.sha256"
    map_evidence["lineage-checksums.sha256"] = js_checksums

    return {
        "records": v_records,
        "index": {"path": js_index_written["path"],
                  "sha256": js_index_written["sha256"],
                  "size_bytes": js_index_written["size_bytes"]},
        "manifest": {"path": js_manifest_written["path"],
                     "sha256": js_manifest_written["sha256"],
                     "size_bytes": js_manifest_written["size_bytes"]},
        "checksums": {"path": js_checksums["path"],
                      "sha256": js_checksums["sha256"],
                      "size_bytes": js_checksums["size_bytes"]},
    }


def _sanitize_error(exc: Exception) -> dict:
    js_out = {"type": type(exc).__name__,
              "message": str(exc)[:512]}
    for str_attr, str_key in (("opt_code", "code"), ("opt_status", "status")):
        if getattr(exc, str_attr, None) is not None:
            js_out[str_key] = getattr(exc, str_attr)
    return js_out


def _error_tag(exc: Exception) -> str:
    js_error = _sanitize_error(exc)
    str_tag = js_error["type"]
    if js_error.get("code"):
        str_tag += ":" + str(js_error["code"])
    if js_error.get("status") is not None:
        str_tag += ":" + str(js_error["status"])
    return str_tag


def _submit_lineage(client, js_evidence: dict, js_lineage_files: dict,
                    str_transfer_id: str) -> dict:
    """提交固定证据版本；202/QUEUED 不是接收成功。"""

    from sp_client.lineage import LineageClient

    str_index_path = js_lineage_files["index"]["path"]
    str_index_sha = js_lineage_files["index"]["sha256"]
    str_manifest_path = js_lineage_files["manifest"]["path"]
    str_manifest_sha = js_lineage_files["manifest"]["sha256"]
    js_source_ref = {
        "package_id": js_evidence["package_id"],
        "version": int(js_evidence["version"]),
        "manifest_digest": js_evidence["manifest_digest"],
    }
    lineage = LineageClient(client.transport, client.project)
    try:
        js_cap = lineage.capability()
    except Exception as exc:
        return {"status": "capability_failed", "terminal": False,
                "issues": [
            _issue("publish_failed", None,
                   "lineage_capability_failed:" + _error_tag(exc))],
            "error": _sanitize_error(exc)}
    if not isinstance(js_cap, dict) or js_cap.get("enabled") is not True:
        return {"status": "disabled", "terminal": False,
                "issues": [], "source_ref": js_source_ref,
                "index_path": str_index_path, "index_sha256": str_index_sha,
                "transfer_manifest_path": str_manifest_path,
                "transfer_manifest_sha256": str_manifest_sha}
    str_key = _scope_sha("lineage", client.endpoint, client.project,
                         str_transfer_id, str_index_sha,
                         str_manifest_sha)[:40]
    try:
        js_result = lineage.create_import(
            js_source_ref, str_index_path, str_index_sha,
            str_manifest_path, str_manifest_sha, str_transfer_id,
            opt_idempotency_key="fb:lin:" + str_key,
        )
    except Exception as exc:
        return {"status": "submission_failed", "terminal": False,
            "issues": [
            _issue("publish_failed", None,
                   "lineage_submission_failed:" + _error_tag(exc))],
            "error": _sanitize_error(exc),
            "source_ref": js_source_ref,
            "index_path": str_index_path, "index_sha256": str_index_sha,
            "transfer_manifest_path": str_manifest_path,
            "transfer_manifest_sha256": str_manifest_sha}
    str_import_id = js_result.get("import_id") if isinstance(js_result, dict) else None
    str_state = js_result.get("state") if isinstance(js_result, dict) else None
    return {
        "status": "submitted",
        "import_id": str_import_id,
        "state": str_state,
        "queued": str_state == "QUEUED",
        "terminal": str_state in ("SUCCEEDED", "PARTIAL", "FAILED", "CANCELED"),
        "issues": [],
        "source_ref": js_source_ref,
        "index_path": str_index_path, "index_sha256": str_index_sha,
        "transfer_manifest_path": str_manifest_path,
        "transfer_manifest_sha256": str_manifest_sha,
        "submitted_at": _now_rfc3339(),
    }


# ---------------------------------------------------------------------------
# 回执
# ---------------------------------------------------------------------------

def _retry_action(str_status: str) -> Optional[str]:
    if str_status == "missing":
        return "retransfer_missing_files"
    if str_status == "checksum_failed":
        return "retransfer_verified_bytes"
    if str_status == "conflict":
        return "manual_identity_or_content_review"
    if str_status == "publish_failed":
        return "retry_publish_from_state_dir"
    if str_status == "pending_full":
        return "deliver_full_hdf5_in_later_transfer"
    return None


def _receipt_item(js_entry: dict) -> dict:
    js_out = {
        "episode_id": js_entry["episode_id"],
        "delivery_mode": js_entry["delivery_mode"],
        "receipt_status": js_entry["receipt_status"],
        "retry_action": _retry_action(js_entry["receipt_status"]),
        "issues": js_entry.get("issues") or [],
        "raw": js_entry.get("raw"),
        "deployment_identity": js_entry.get("deployment_identity"),
        "summary": js_entry.get("summary"),
        "metadata": js_entry.get("metadata"),
        "logs": js_entry.get("logs") or [],
        "lineage": js_entry.get("lineage"),
        "first_received_at": js_entry.get("first_received_at"),
        "status_at": js_entry.get("status_at"),
    }
    return js_out


def _entry_fingerprint(js_entry: dict) -> str:
    """回执内容的稳定指纹：只含进入 receipt.json 的逐项事实，不含检查时间。"""

    return _sha256_bytes(_compact_bytes({
        "receipt_status": js_entry.get("receipt_status"),
        "issues": js_entry.get("issues") or [],
        "stable_identity": js_entry.get("stable_identity"),
        "deployment_identity": js_entry.get("deployment_identity"),
        "raw": js_entry.get("raw"),
        "summary": js_entry.get("summary"),
        "metadata": js_entry.get("metadata"),
        "logs": js_entry.get("logs") or [],
        "lineage": js_entry.get("lineage"),
    }))


def _merge_planned_entry(js_journal: dict, js_planned: dict,
                         str_now: str) -> bool:
    """把逐项计划写入 journal；返回回执事实是否发生实质变化。"""

    str_episode_id = js_planned["episode_id"]
    js_entry = (js_journal.get("episodes") or {}).get(str_episode_id) or {}
    str_old_fingerprint = js_entry.get("fingerprint")
    str_old_status = js_entry.get("receipt_status")
    js_entry.update({
        "episode_id": str_episode_id,
        "delivery_mode": js_planned["delivery_mode"],
        "receipt_status": js_planned["receipt_status"],
        "issues": js_planned["issues"],
        "stable_identity": js_planned["stable_identity"],
        "deployment_identity": js_planned.get("deployment_identity"),
        "raw": js_planned.get("raw"),
        "summary": js_planned.get("summary"),
        "metadata": js_planned.get("metadata"),
        "logs": js_planned.get("logs") or [],
        "lineage": js_planned.get("lineage"),
        "first_received_at": js_entry.get("first_received_at") or str_now,
        "status_at": str_now if str_old_status != js_planned["receipt_status"]
        else (js_entry.get("status_at") or str_now),
    })
    js_entry["fingerprint"] = _entry_fingerprint(js_entry)
    js_journal.setdefault("episodes", {})[str_episode_id] = js_entry
    return str_old_fingerprint != js_entry["fingerprint"]


def _compute_batch_status(v_items: List[dict], v_batch_issues: List[dict],
                          js_lineage: Optional[dict],
                          b_evidence_present: bool = True) -> str:
    v_statuses = [js_item["receipt_status"] for js_item in v_items]
    b_bad_issue = any(
        js_issue.get("status") in ("missing", "checksum_failed", "conflict",
                                   "publish_failed")
        for js_issue in (v_batch_issues or []))
    str_lineage_status = (js_lineage or {}).get("status")
    b_lineage_step_failed = str_lineage_status in ("submission_failed",
                                                   "capability_failed", "disabled",
                                                   "pending")
    if not b_evidence_present:
        return "partial"
    if all(str_status in k_accepted_statuses for str_status in v_statuses) and \
            not b_bad_issue and not b_lineage_step_failed:
        return "complete"
    return "partial"


def _build_receipt(journal: dict, js_lineage: Optional[dict],
                   v_batch_issues: List[dict]) -> dict:
    v_items = []
    for str_episode_id in sorted(journal.get("episodes") or {}):
        js_entry = journal["episodes"][str_episode_id]
        v_items.append(_receipt_item(js_entry))
    js_receipt = {
        "schema_version": 1,
        "kind": k_kind,
        "transfer_id": journal["transfer_id"],
        "manifest_sha256": journal["manifest_sha256"],
        "checksums_sha256": journal.get("checksums_sha256"),
        "manifest_created_at": journal["manifest_created_at"],
        "received_at": journal.get("received_at") or _now_rfc3339(),
        "updated_at": journal.get("receipt_updated_at") or
                      journal.get("received_at") or _now_rfc3339(),
        "received_by": journal["received_by"],
        "handed_over_by": journal["handed_over_by"],
        "endpoint": journal["endpoint"],
        "project_id": journal["project_id"],
        "batch_status": _compute_batch_status(v_items, v_batch_issues, js_lineage),
        "batch_issues": _dedupe_issues(v_batch_issues),
        "items": v_items,
        "lineage": js_lineage,
    }
    return js_receipt


def _report_from_journal(journal: dict, js_evidence: Optional[dict],
                         js_lineage: Optional[dict], v_batch_issues: List[dict],
                         b_replayed: bool, b_retry: bool) -> dict:
    v_items = [_receipt_item(journal["episodes"][str_episode_id])
               for str_episode_id in sorted(journal.get("episodes") or {})]
    # 证据发布失败仍是 partial，且 retry_required=True，便于调用方区分“已部分签收”
    # 和“输入被拒绝”；根/清单冲突在更早分支单独返回 rejected。
    str_batch = _compute_batch_status(
        v_items, v_batch_issues, js_lineage, js_evidence is not None)
    return {
        "valid": js_evidence is not None,
        "retry_required": bool(b_retry),
        "kind": k_kind,
        "transfer_id": journal["transfer_id"],
        "manifest_sha256": journal["manifest_sha256"],
        "checksums_sha256": journal.get("checksums_sha256"),
        "created_at": journal["manifest_created_at"],
        "received_at": journal.get("received_at"),
        "received_by": journal["received_by"],
        "handed_over_by": journal["handed_over_by"],
        "endpoint": journal["endpoint"],
        "project_id": journal["project_id"],
        "batch_status": str_batch,
        "items": v_items,
        "batch_issues": _dedupe_issues(v_batch_issues),
        "evidence": js_evidence,
        "lineage": js_lineage,
        "replayed": bool(b_replayed),
    }


# ---------------------------------------------------------------------------
# 接收主流程
# ---------------------------------------------------------------------------

def _preflight_session(client, str_project: str) -> dict:
    """在任何状态写入/发布前验证专用程序用户会话与当前项目。"""

    try:
        js_session = client.session()
    except Exception as exc:
        raise FeedbackError(
            "接收要求专用程序用户会话；GET /v1/auth/session 失败，"
            "旧项目 Token 不能证明项目范围。请用专用用户会话登录并选择项目后重试。"
            f" ({_sanitize_error(exc)})", k_exit_cli) from exc
    if not isinstance(js_session, dict):
        raise FeedbackError("GET /v1/auth/session 未返回对象", k_exit_cli)
    str_current = js_session.get("current_project_id")
    if not isinstance(str_current, str) or not str_current:
        raise FeedbackError(
            "程序会话尚未选择当前项目；请先用专用用户会话 POST /v1/auth/project "
            "选择目标项目。本工具不会自动切换项目。", k_exit_cli)
    if str_current != str_project:
        raise FeedbackError(
            f"程序会话当前项目 {str_current} 与 --project {str_project} 不一致；"
            "拒绝写入。请改用绑定目标项目的专用程序会话，不要共享会切换项目的 CLI。",
            k_exit_cli)
    v_projects = js_session.get("projects")
    if not isinstance(v_projects, list):
        raise FeedbackError("程序会话缺少 projects 列表，无法核验项目授权",
                            k_exit_cli)
    for js_row in v_projects:
        if isinstance(js_row, dict) and js_row.get("project_id") == str_project:
            if js_row.get("can_write") is False:
                raise FeedbackError("专用程序会话对目标项目没有写权限", k_exit_cli)
            return js_session
    raise FeedbackError("程序会话 projects 列表不含目标项目，拒绝写入",
                        k_exit_cli)


def _file_issue(js_info: Optional[dict], str_rel: str, str_what: str) -> Optional[dict]:
    if js_info is None:
        return _issue("missing", str_rel, f"{str_what}_not_listed")
    if js_info["status"] != "verified":
        str_status = js_info["status"]
        if str_status == "missing":
            return _issue("missing", str_rel, f"{str_what}_file_missing")
        if str_status == "conflict":
            return _issue("conflict", str_rel, f"{str_what}_file_conflict")
        return _issue("checksum_failed", str_rel, f"{str_what}_file_{str_status}")
    path_file = js_info["path_file"]
    try:
        st_info = os.stat(path_file, follow_symlinks=False)
    except OSError:
        return _issue("missing", str_rel, f"{str_what}_file_unreadable")
    if stat.S_ISLNK(st_info.st_mode) or not stat.S_ISREG(st_info.st_mode):
        return _issue("checksum_failed", str_rel, f"{str_what}_not_regular_file")
    if int(st_info.st_size) != int(js_info["size_bytes"]):
        return _issue("checksum_failed", str_rel, f"{str_what}_size_changed")
    return None


def _load_metadata_doc(path_input: Path, js_episode: dict, map_files: Dict[str, dict],
                       v_issues: List[dict]) -> Optional[dict]:
    str_rel = js_episode.get("metadata_path")
    if str_rel is None:
        if js_episode.get("delivery_mode") == "full":
            v_issues.append(_issue("missing", None, "metadata_path_missing"))
        return None
    if not isinstance(str_rel, str):
        v_issues.append(_issue("conflict", None, "metadata_path_invalid"))
        return None
    js_info = map_files.get(str_rel)
    js_file_issue = _file_issue(js_info, str_rel, "metadata")
    if js_file_issue:
        v_issues.append(js_file_issue)
        return None
    if js_episode.get("metadata") is not None:
        return js_episode["metadata"]
    try:
        js_doc = _load_json_file(js_info["path_file"], k_max_small_file_bytes,
                                 "配套元数据")
    except FeedbackError:
        v_issues.append(_issue("conflict", str_rel, "metadata_invalid"))
        return None
    if not isinstance(js_doc, dict):
        v_issues.append(_issue("conflict", str_rel, "metadata_not_object"))
        return None
    return js_doc


def _raw_op_allows_source_metadata(js_op: dict) -> bool:
    """判断当前 raw 操作是否可按新格式包含线上元数据侧车。

    旧版本暂存的 raw 操作（已处于 creating/uploading/manifest/publishing 等阶段且没有
    侧车标记）必须保持原 manifest/检查点语义继续收尾，不能临时追加条目导致已 checkpoint
    的摘要与暂存内容不一致。只有全新操作，或本次操作已经登记过侧车时才启用。
    """

    if js_op.get("source_metadata"):
        return True
    if js_op.get("stage") not in (None, "new"):
        return False
    # 兼容缺少 stage 的历史恢复日志：任何创建/上传/摘要进度都按旧格式收尾。
    return not any(js_op.get(str_key) for str_key in
                   ("package_id", "version", "manifest_digest", "blobs", "pin"))


def _raw_package_tags(str_episode_id: str, str_raw_sha: str,
                      str_transfer_id: str, b_source_metadata: bool) -> dict:
    """raw 包标签：P0 三标签恒定；只有实际发布辅助文件时才加 schema 标签。"""

    js_tags = {
        "online_feedback_episode_id": str_episode_id,
        "online_feedback_raw_sha256": str_raw_sha,
        "kind": "online_feedback_raw",
        "transfer_id": str_transfer_id,
    }
    if b_source_metadata:
        js_tags[k_source_metadata_schema_tag] = k_source_metadata_schema_tag_value
    return js_tags


def _build_source_metadata_sidecar(
        str_episode_id: str, str_package_path: str, js_raw: dict,
        opt_metadata: Optional[dict],
        opt_metadata_info: Optional[dict]) -> Tuple[Optional[bytes], Optional[dict]]:
    """把已核验配套元数据包装成 raw 包内固定辅助证据。

    Returns:
        `(bytes, issue)`：`bytes` 为确定性 JSON；无元数据时 `(None, None)`；超过上限时
        `(None, issue)`，调用方只记录缺口，不阻断 raw 发布。
    """

    if not isinstance(opt_metadata, dict):
        return None, None
    js_payload = {
        "schema_version": k_source_metadata_schema_version,
        "kind": "online_feedback_source",
        "episode_id": str_episode_id,
        "raw": {
            "path": str_package_path,
            "sha256": js_raw["sha256"],
            "size_bytes": js_raw["size_bytes"],
        },
        "producer": {
            "component": "online-feedback",
            "version": "1",
        },
        # 明确标注来源只是 producer 声明，不能当作平台核验/训练准入/服务状态。
        "verification": {
            "status": "producer_declared",
            "platform_confirmed": False,
        },
        "metadata": opt_metadata,
    }
    if isinstance(opt_metadata_info, dict):
        js_payload["producer"]["metadata"] = {
            "transfer_path": opt_metadata_info.get("transfer_path"),
            "sha256": opt_metadata_info.get("sha256"),
            "size_bytes": opt_metadata_info.get("size_bytes"),
        }
    by_data = _pretty_bytes(js_payload)
    if len(by_data) > k_max_source_metadata_bytes:
        return None, _issue("missing", None,
                            "source_metadata_sidecar_too_large")
    return by_data, None


def _verify_reserved_published(client, js_reserved: dict) -> Tuple[bool, Optional[str]]:
    """以服务端已发布版本为权威 pin；不信任本地/请求里的状态提示。"""

    js_version = _get_version_opt(client, js_reserved.get("package_id"),
                                  int(js_reserved.get("version") or 0))
    if js_version is None or js_version.str_state not in ("PUBLISHED", "published"):
        return False, k_code_published_raw_unavailable
    str_digest = js_version.opt_manifest_digest or ""
    if not str_digest or str_digest != (js_reserved.get("manifest_digest") or ""):
        return False, k_code_published_raw_unavailable
    v_raw = [js_entry for js_entry in js_version.entries()
             if js_entry.get("role") == "raw"]
    if len(v_raw) != 1 or v_raw[0].get("path") != js_reserved.get("raw_path"):
        return False, k_code_published_raw_unavailable
    return True, None


def _reservation_request(js_stable: dict, js_info: dict, str_raw_rel: str,
                         str_transfer_id: str) -> dict:
    """构造服务端预留请求；tags 只含四个基础标签，来源侧车在发布时可选决定。"""

    return {
        "episode_id": js_stable["episode_id"],
        "robot_id": js_stable["robot_id"],
        "collection_batch_id": js_stable["collection_batch_id"],
        "attempt_index": int(js_stable["attempt_index"]),
        "raw_sha256": js_info["sha256"],
        "size_bytes": int(js_info["size_bytes"]),
        "raw_path": str_raw_rel,
        "transfer_id": str_transfer_id,
        "tags": _raw_package_tags(js_stable["episode_id"], js_info["sha256"],
                                  str_transfer_id, False),
    }


def _process_full_raw(client, store: _StateStore, journal: dict,
                      js_episode: dict, map_files: Dict[str, dict],
                      v_issues: List[dict], js_stable: dict,
                      opt_metadata: Optional[dict],
                      opt_metadata_info: Optional[dict] = None) -> dict:
    """在服务端固定预留包/版本上发布 raw；返回权威 pin 或失败标记。

    - 服务端 episode 索引是唯一去重权威：不同 state-dir、重启与幂等 TTL 到期后，
      同项目/身份/raw SHA/字节数返回同一包、版本、规范原始路径与发布意图。
    - 同身份不同字节是冲突；绝不新建第二个包，也不回退到旧 create 路径。
    - P1 旧本地 raw pin 通过 adopt 接管：必须先由服务端证明既有版本已发布、唯一且
      身份/字节/tags 一致；歧义或不可验证即失败。
    - 来源侧车是发布时可选内容：已有清单只按清单发布，不重写；后到的侧车修订只进入
      回执证据包，避免首个接收者在上传前退出导致其他同 raw 接收者永久卡住。
    """

    str_episode_id = js_episode["episode_id"]
    str_raw_rel = js_episode.get("raw_path")
    if not isinstance(str_raw_rel, str) or not str_raw_rel:
        v_issues.append(_issue("missing", None, "raw_path_missing"))
        return {}
    js_info = map_files.get(str_raw_rel)
    js_file_issue = _file_issue(js_info, str_raw_rel, "raw")
    if js_file_issue:
        v_issues.append(js_file_issue)
        return {}
    if js_info["sha256"] is None:
        v_issues.append(_issue("checksum_failed", str_raw_rel, "raw_sha_missing"))
        return {}

    str_robot = js_stable.get("robot_id")
    str_batch = js_stable.get("collection_batch_id")
    n_attempt = js_stable.get("attempt_index")
    if not (isinstance(str_robot, str) and str_robot and
            isinstance(str_batch, str) and str_batch and
            isinstance(n_attempt, int) and n_attempt >= 0):
        v_issues.append(_issue("conflict", None, "episode_identity_incomplete"))
        return {"conflict": True}

    js_existing = store.load_episode(str_episode_id)
    if js_existing is None:
        js_existing = {
            "schema_version": 1,
            "episode_id": str_episode_id,
            "stable_identity": js_stable,
            "first_transfer_id": journal["transfer_id"],
            "first_received_at": _now_rfc3339(),
        }
    js_existing["stable_identity"] = js_stable

    js_request = _reservation_request(js_stable, js_info, str_raw_rel,
                                      journal["transfer_id"])
    js_adopt = None
    js_prior_raw = js_existing.get("raw")
    if isinstance(js_prior_raw, dict) and not js_existing.get("server_reservation"):
        # P1 本地已发布 pin：只有完整固定 pin 才可请求接管；歧义/缺失即失败。
        if all(js_prior_raw.get(str_key) for str_key in
               ("package_id", "version", "manifest_digest")):
            js_adopt = {
                "package_id": js_prior_raw["package_id"],
                "version": int(js_prior_raw["version"]),
                "manifest_digest": js_prior_raw["manifest_digest"],
            }
        else:
            v_issues.append(_issue("publish_failed", str_raw_rel,
                                   "legacy_raw_pin_incomplete"))
            return {"unavailable": True}
    elif not js_existing.get("server_reservation"):
        # 升级前在途的本地 raw 操作：用固定 package/version（及已 checkpoint 的摘要）
        # 请求服务端接管。缺版本号等歧义状态显式 fail closed，不静默新建第二个包。
        js_prior_op = (journal.get("raw_ops") or {}).get(str_episode_id)
        if isinstance(js_prior_op, dict) and js_prior_op.get("package_id"):
            if js_prior_op.get("version") and js_prior_op.get("manifest_digest"):
                js_adopt = {
                    "package_id": js_prior_op["package_id"],
                    "version": int(js_prior_op["version"]),
                    "manifest_digest": js_prior_op["manifest_digest"],
                }
            elif js_prior_op.get("version"):
                # 升级前的裸 DRAFT（尚无固定清单）无法证明身份/字节：不接管，另建
                # cv25 预留；旧草稿保持未发布。升级操作须按设计文档 §5.4 先完成回填。
                js_existing["legacy_unbound_draft"] = {
                    "package_id": js_prior_op["package_id"],
                    "version": int(js_prior_op["version"]),
                }
            else:
                v_issues.append(_issue("publish_failed", str_raw_rel,
                                       "legacy_raw_op_incomplete"))
                return {"unavailable": True}
    if js_adopt:
        js_request["adopt"] = js_adopt

    try:
        js_reserved = client.reserve_feedback_raw(
            js_request,
            opt_idempotency_key=journal.get("reservation_key") or None)
    except Exception as exc:
        if _is_conflict(exc):
            v_issues.append(_issue("conflict", str_raw_rel,
                                   _conflict_reason(exc)))
            return {"conflict": True}
        v_issues.append(_issue("publish_failed", str_raw_rel,
                               "raw_reservation_failed:" + _error_tag(exc)))
        js_existing["reservation"] = {"stage": "failed",
                                      "error": _error_tag(exc)}
        store.save_episode(js_existing)
        return {"unavailable": True}

    if not isinstance(js_reserved, dict) or \
            not js_reserved.get("package_id") or not js_reserved.get("version") or \
            not js_reserved.get("raw_sha256") or not js_reserved.get("raw_path"):
        v_issues.append(_issue("publish_failed", str_raw_rel,
                               "raw_reservation_incomplete"))
        return {"unavailable": True}
    if js_reserved.get("raw_sha256") != js_info["sha256"] or \
            int(js_reserved.get("size_bytes") or -1) != int(js_info["size_bytes"]):
        v_issues.append(_issue("conflict", str_raw_rel, k_code_raw_conflict))
        return {"conflict": True}

    js_existing["server_reservation"] = dict(js_reserved)
    js_existing["raw_path"] = js_reserved["raw_path"]
    js_existing["raw_sha256"] = js_reserved["raw_sha256"]
    js_existing["size_bytes"] = int(js_reserved["size_bytes"])
    js_existing["owner_transfer_id"] = js_reserved.get("transfer_id") or \
        journal["transfer_id"]
    js_existing["last_attempt_transfer_id"] = journal["transfer_id"]

    if js_reserved.get("state") == "published":
        b_ok, str_reason = _verify_reserved_published(client, js_reserved)
        if not b_ok:
            v_issues.append(_issue("publish_failed", str_raw_rel,
                                   str_reason or k_code_published_raw_unavailable))
            return {"unavailable": True}
        js_pin = _reserved_pin(js_reserved, js_reserved["manifest_digest"])
        js_pin["transfer_path"] = str_raw_rel
        js_existing["raw"] = js_pin
        js_existing["reservation"] = {"stage": "published",
                                      "transfer_id": js_existing["owner_transfer_id"],
                                      "published_at": _now_rfc3339()}
        store.save_episode(js_existing)
        # 是否“已接收”只由首个 transfer 身份与显式 adopt 决定；服务端 claimed=true
        # 也包含同一 transfer 的重放，不能据此把首次 imported 翻成 already_received
        # (那会改变回执内容，使同批重放被误判为新证据)。
        return dict(js_pin, _recovered_owner=bool(js_adopt),
                    _already_received=bool(
                        js_adopt or
                        (js_reserved.get("transfer_id") or journal["transfer_id"]) !=
                        journal["transfer_id"]))

    js_op = journal.setdefault("raw_ops", {}).setdefault(
        str_episode_id, {"stage": "new", "started_at": int(time.time())})
    # 侧车是否允许由本次操作的原始阶段决定；package/version 是服务端预留结果，
    # 不能在判定前写入，否则会把全新操作误判为既有检查点。
    b_allow_source_metadata = bool(js_op.get("source_metadata")) or \
        not js_op.get("manifest_digest")
    js_op["package_id"] = js_reserved["package_id"]
    js_op["version"] = int(js_reserved["version"])
    js_op["role"] = "raw"
    str_canonical_path = js_reserved["raw_path"]
    v_files = [{
        "path": str_canonical_path,
        "role": "raw",
        "sha256": js_info["sha256"],
        "size_bytes": int(js_info["size_bytes"]),
        "path_file": js_info["path_file"],
    }]
    path_sidecar_tmp: Optional[Path] = None
    b_source_metadata = False
    try:
        # 只在本次要写首个清单时才把来源侧车加入 raw 包；已有清单不重写。
        if not js_reserved.get("manifest_set") and b_allow_source_metadata:
            by_sidecar, js_sidecar_issue = _build_source_metadata_sidecar(
                str_episode_id, str_canonical_path, js_info, opt_metadata,
                opt_metadata_info)
            if js_sidecar_issue:
                v_issues.append(js_sidecar_issue)
            if by_sidecar is not None:
                path_tmp = Path(tempfile.mkdtemp(prefix=".feedback-source.",
                                                 dir=str(store.path_root)))
                path_sidecar_tmp = path_tmp / "source.json"
                path_sidecar_tmp.write_bytes(by_sidecar)
                b_source_metadata = True
                v_files.append({
                    "path": k_source_metadata_path,
                    "role": "auxiliary",
                    "sha256": _sha256_bytes(by_sidecar),
                    "size_bytes": len(by_sidecar),
                    "path_file": path_sidecar_tmp,
                })
        js_tags = dict(js_reserved.get("tags") or {})
        if b_source_metadata:
            js_tags[k_source_metadata_schema_tag] = k_source_metadata_schema_tag_value
        js_pin = _publish_reserved_package(
            client, journal, js_op, js_reserved, v_files, js_tags, store)
    except Exception as exc:
        v_issues.append(_issue("publish_failed", str_raw_rel,
                               "raw_publish_failed:" + _error_tag(exc)))
        js_existing["reservation"] = {"stage": "failed",
                                      "error": _error_tag(exc)}
        store.save_episode(js_existing)
        return {"unavailable": True}
    finally:
        if path_sidecar_tmp is not None:
            shutil.rmtree(path_sidecar_tmp.parent, ignore_errors=True)

    js_pin = dict(js_pin)
    js_pin["transfer_path"] = str_raw_rel
    js_pin["_already_received"] = bool(
        (js_reserved.get("transfer_id") or journal["transfer_id"]) !=
        journal["transfer_id"])
    js_existing["raw_path"] = js_pin.get("package_path") or str_canonical_path
    js_existing["raw"] = js_pin
    js_existing["reservation"] = {"stage": "published",
                                  "transfer_id": js_existing["owner_transfer_id"],
                                  "published_at": _now_rfc3339()}
    store.save_episode(js_existing)
    return js_pin
def _plan_episode(js_episode: dict, js_summary_entry: Optional[dict],
                  opt_metadata: Optional[dict], map_files: Dict[str, dict],
                  path_input: Path, v_issues: List[dict]) -> dict:
    """从侧车计算稳定身份、摘要/日志证据与血缘载荷（不做网络发布）。"""

    str_episode_id = js_episode["episode_id"]
    js_summary = js_summary_entry["object"] if js_summary_entry else js_episode.get("summary")
    v_identity_issues: List[dict] = []
    js_stable = {}
    for str_key in ("robot_id", "collection_batch_id", "attempt_index"):
        js_value, b_conflict = _pick_field(opt_metadata, js_summary, str_key,
                                           v_identity_issues, str_episode_id)
        js_stable[str_key] = js_value
        if b_conflict:
            v_issues.extend(v_identity_issues)
            v_identity_issues = []
    for str_key in ("recording_status", "ended_at"):
        js_value, b_conflict = _pick_field(opt_metadata, js_summary, str_key,
                                           v_identity_issues, str_episode_id)
        js_stable[str_key] = js_value
        if b_conflict:
            v_issues.extend(v_identity_issues)
            v_identity_issues = []
    # episode_id 自身也必须一致。
    for str_source, js_doc in (("metadata", opt_metadata), ("summary", js_summary)):
        if isinstance(js_doc, dict) and js_doc.get("episode_id") not in (
                None, str_episode_id):
            v_issues.append(_issue(
                "conflict", None, f"episode_identity_conflict:episode_id:{str_source}"))
    js_stable["episode_id"] = str_episode_id

    js_summary_out = None
    if js_summary_entry is not None:
        js_info = map_files.get(js_summary_entry.get("path"))
        if js_info is not None:
            js_summary_out = {
                "transfer_path": js_summary_entry["path"],
                "sha256": js_info["sha256"],
                "size_bytes": js_info["size_bytes"],
                "evidence_path": None,
                "line": js_summary_entry.get("line"),
            }
        else:
            v_issues.append(_issue("missing", None, "summary_source_missing"))
    elif js_episode.get("summary") is not None:
        # 上报摘要但没有原始 JSONL 引用：保留对象但明确来源缺口。
        v_issues.append(_issue("missing", None, "summary_source_missing"))

    if js_summary is None and js_episode["delivery_mode"] in (
            "summary_only", "logs_only", "pending_full"):
        v_issues.append(_issue("missing", None, "summary_missing"))

    js_metadata_out = None
    if isinstance(opt_metadata, dict) and js_episode.get("metadata_path"):
        str_rel = js_episode["metadata_path"]
        js_info = map_files.get(str_rel)
        if js_info is not None:
            js_metadata_out = {
                "transfer_path": str_rel,
                "sha256": js_info["sha256"],
                "size_bytes": js_info["size_bytes"],
                "evidence_path": None,
            }

    v_logs_out = []
    v_log_paths = []
    for str_rel in js_episode.get("log_paths") or []:
        if str_rel in v_log_paths:
            continue
        v_log_paths.append(str_rel)
        js_info = map_files.get(str_rel)
        js_file_issue = _file_issue(js_info, str_rel, "log")
        if js_file_issue:
            v_issues.append(js_file_issue)
            continue
        v_logs_out.append({
            "transfer_path": str_rel,
            "sha256": js_info["sha256"],
            "size_bytes": js_info["size_bytes"],
            "evidence_path": None,
        })

    # 绑定来源：只用核验器已按 §3.2 检查过的归一化视图；不自行从模型版本推断。
    js_binding_raw = js_episode.get("deployment_identity")
    if isinstance(js_binding_raw, dict):
        str_fallback = "deployment_ref_absent"
    elif js_episode["delivery_mode"] == "full":
        js_binding_raw = opt_metadata.get("deployment_ref") if isinstance(
            opt_metadata, dict) else None
        str_fallback = "metadata_without_deployment_ref"
    else:
        js_binding_raw = js_summary.get("deployment_ref") if isinstance(
            js_summary, dict) else None
        str_fallback = ("summary_without_runtime_binding"
                        if js_episode["delivery_mode"] == "summary_only"
                        else "logs_without_runtime_binding")
    js_binding, js_binding_issue = _deployment_binding(js_binding_raw, str_fallback)
    if js_binding_issue:
        v_issues.append(js_binding_issue)

    js_payload = None
    v_lineage_issues: List[dict] = []
    if js_episode["status"] in ("ready", "pending_full") or \
            js_episode["delivery_mode"] == "pending_full":
        js_payload, v_lineage_issues = _normalized_episode_payload(
            str_episode_id, js_stable, js_binding)
    return {
        "episode_id": str_episode_id,
        "delivery_mode": js_episode["delivery_mode"],
        "stable_identity": js_stable,
        "deployment_identity": js_episode.get("deployment_identity"),
        "summary": js_summary_out,
        "metadata": js_metadata_out,
        "logs": v_logs_out,
        "lineage_payload": js_payload,
        "lineage_issues": v_lineage_issues,
        "lineage_record_id": _lineage_record_id(str_episode_id),
    }


def _status_from_bundle(js_episode: dict, v_issues: List[dict],
                        map_files: Dict[str, dict]) -> str:
    """把核验器状态映射为回执状态；不把失败项表示成已导入。"""

    str_status = js_episode["status"]
    if js_episode["delivery_mode"] == "pending_full" or str_status == "pending_full":
        return "pending_full"
    if str_status == "missing":
        return "missing"
    if str_status == "checksum_failed":
        return "checksum_failed"
    if str_status == "conflict":
        return "conflict"
    # ready 仍可能被逐项证据缺口降级。
    for js_issue in v_issues:
        if js_issue["status"] in ("conflict", "checksum_failed", "missing"):
            return js_issue["status"]
    return "ready"


def _receive_manifest_conflict(path_input: Path, path_state_dir: Path,
                               js_report: dict, str_endpoint: str,
                               str_project: str, journal: dict, client,
                               store: _StateStore, received_by: str,
                               handed_over_by: str) -> dict:
    """同一 transfer 的清单字节已变化：登记冲突回执，但不发布/覆盖任何 raw。"""

    str_now = _now_rfc3339()
    str_conflict_reason = f"manifest_bytes_changed:{journal['manifest_sha256']}"
    map_files = js_report["files"]
    map_summary_files = {
        str_rel: js_info for str_rel, js_info in map_files.items()
        if _basename(str_rel) == "episode_summaries.jsonl" and
        js_info.get("status") == "verified"
    }
    str_summary_rel = None
    if "episode_summaries.jsonl" in map_summary_files:
        str_summary_rel = "episode_summaries.jsonl"
    elif map_summary_files:
        str_summary_rel = sorted(map_summary_files)[0]
    map_summary: Dict[str, dict] = {}
    for js_episode in js_report["episodes"]:
        if js_episode.get("summary") is not None and \
                js_episode.get("summary_line") is not None:
            map_summary[js_episode["episode_id"]] = {
                "object": js_episode["summary"],
                "path": str_summary_rel,
                "line": js_episode["summary_line"],
            }

    v_batch_issues = list(js_report["batch_issues"])
    v_batch_issues.append(_issue("conflict", "manifest.json", str_conflict_reason))
    map_planned: Dict[str, dict] = {}
    for js_episode in js_report["episodes"]:
        v_issues = list(js_episode["issues"])
        v_issues.append(_issue("conflict", "manifest.json", str_conflict_reason))
        opt_metadata = _load_metadata_doc(path_input, js_episode, map_files, v_issues)
        js_planned = _plan_episode(
            js_episode, map_summary.get(js_episode["episode_id"]),
            opt_metadata, map_files, path_input, v_issues)
        js_planned["issues"] = _dedupe_issues(v_issues)
        js_planned["receipt_status"] = "conflict"
        js_planned["raw"] = None
        js_planned["lineage"] = None
        js_planned["lineage_payload"] = None
        map_planned[js_episode["episode_id"]] = js_planned

    path_transfer = store.transfer_path(journal["transfer_id"])
    path_conflict = path_transfer.with_name(
        f"{path_transfer.stem}.conflict.{js_report['manifest_sha256']}.json")
    js_conflict_journal = None
    if path_conflict.exists():
        js_loaded = _load_json_file(path_conflict, k_max_small_file_bytes,
                                    "冲突恢复日志")
        if not isinstance(js_loaded, dict) or \
                js_loaded.get("schema_version") != k_state_schema_version or \
                js_loaded.get("endpoint") != str_endpoint or \
                js_loaded.get("project_id") != str_project or \
                js_loaded.get("transfer_id") != journal["transfer_id"] or \
                js_loaded.get("manifest_sha256") != js_report["manifest_sha256"] or \
                js_loaded.get("conflict_of_manifest_sha256") != \
                journal["manifest_sha256"]:
            raise FeedbackError(
                f"冲突恢复日志身份/版本不一致，拒绝复用: {path_conflict}",
                k_exit_invalid)
        js_conflict_journal = js_loaded
    if js_conflict_journal is None:
        js_conflict_journal = {
            "schema_version": k_state_schema_version,
            "kind": k_kind,
            "endpoint": str_endpoint,
            "project_id": str_project,
            "transfer_id": journal["transfer_id"],
            "manifest_sha256": js_report["manifest_sha256"],
            "conflict_of_manifest_sha256": journal["manifest_sha256"],
            "manifest_created_at": js_report["created_at"],
            "received_at": journal.get("received_at") or str_now,
            "receipt_updated_at": str_now,
            "received_by": received_by,
            "handed_over_by": handed_over_by,
            "episodes": {},
            "raw_ops": {},
            "evidence": {"stage": "new", "versions": []},
            "lineage": None,
            "lineage_history": [],
            "evidence_scope_key": "conflict:" + js_report["manifest_sha256"],
        }
    js_conflict_journal["state_path"] = str(path_conflict)
    b_material = False
    for js_planned in map_planned.values():
        if _merge_planned_entry(js_conflict_journal, js_planned, str_now):
            b_material = True
    if b_material or not js_conflict_journal.get("receipt_updated_at"):
        js_conflict_journal["receipt_updated_at"] = str_now

    path_tmp = Path(tempfile.mkdtemp(prefix=".feedback-conflict.",
                                     dir=str(path_state_dir)))
    try:
        map_evidence = _stage_evidence(
            path_tmp, path_input, js_report, map_files,
            map_summary_files, map_planned)
        js_written = _write_file(
            path_tmp / "receipt.json",
            _pretty_bytes(_build_receipt(js_conflict_journal, None,
                                        v_batch_issues)))
        js_written["role"] = "raw"
        js_written["path"] = "receipt.json"
        map_evidence["receipt.json"] = js_written
        js_tags = {
            "kind": k_kind,
            "transfer_id": journal["transfer_id"],
            "manifest_sha256": js_report["manifest_sha256"],
            "conflict_of_manifest_sha256": journal["manifest_sha256"],
        }
        try:
            js_evidence, b_replayed = _publish_evidence(
                client, js_conflict_journal, map_evidence, js_tags, store)
        except Exception as exc:
            v_batch_issues.append(_issue(
                "publish_failed", "receipt.json",
                "evidence_publish_failed:" + _error_tag(exc)))
            store.append_history({
                "at": _now_rfc3339(),
                "event": "manifest_conflict",
                "transfer_id": journal["transfer_id"],
                "existing_manifest_sha256": journal["manifest_sha256"],
                "incoming_manifest_sha256": js_report["manifest_sha256"],
                "evidence": None,
                "error": _sanitize_error(exc),
            })
            return _report_from_journal(
                js_conflict_journal, None, None, v_batch_issues, False, True)
        store.append_history({
            "at": _now_rfc3339(),
            "event": "manifest_conflict",
            "transfer_id": journal["transfer_id"],
            "existing_manifest_sha256": journal["manifest_sha256"],
            "incoming_manifest_sha256": js_report["manifest_sha256"],
            "evidence": js_evidence,
            "replayed": bool(b_replayed),
        })
        return _report_from_journal(
            js_conflict_journal, js_evidence, None, v_batch_issues,
            bool(b_replayed), False)
    finally:
        shutil.rmtree(path_tmp, ignore_errors=True)


def receive_feedback(path_input, path_state_dir: Path, *, client,
                     received_by: str, handed_over_by: str,
                     register_lineage: bool = True) -> dict:
    """核验并登记一次线上反馈批次；返回固定形状的回执报告。"""

    if not isinstance(received_by, str) or not received_by.strip():
        raise FeedbackError("需要 --received-by", k_exit_cli)
    if not isinstance(handed_over_by, str) or not handed_over_by.strip():
        raise FeedbackError("需要 --handed-over-by", k_exit_cli)
    path_input = Path(path_input).expanduser().resolve()
    if not path_input.is_dir():
        raise FeedbackError(f"--input 不是目录: {path_input}", k_exit_cli)
    path_state_dir = Path(path_state_dir).expanduser().resolve()
    if _is_within(path_state_dir, path_input):
        raise FeedbackError("--state-dir 不能在反馈输入目录内", k_exit_cli)
    if _is_within(path_input, path_state_dir):
        raise FeedbackError("反馈输入目录不能在 --state-dir 内", k_exit_cli)

    js_report = _normalize_report(path_input, _load_verified_bundle(path_input))
    try:
        str_endpoint = _normalize_endpoint(getattr(client, "endpoint", ""))
    except FeedbackError:
        raise
    str_project = getattr(client, "project", "")
    if not str_project:
        raise FeedbackError("客户端缺少 project", k_exit_cli)
    # 关键顺序：会话预检先于任何 state-dir 写入、上传或包创建。
    _preflight_session(client, str_project)

    store = _StateStore(path_state_dir, str_endpoint, str_project)
    with store.lock():
        store.ensure()
        journal = store.load_transfer(js_report["transfer_id"])
        if journal is None:
            journal = _new_journal(str_endpoint, str_project,
                                   js_report["transfer_id"],
                                   js_report["manifest_sha256"],
                                   js_report["created_at"],
                                   received_by, handed_over_by)
            journal["received_at"] = _now_rfc3339()
            journal["receipt_updated_at"] = journal["received_at"]
            journal["episodes"] = {}
        elif journal["manifest_sha256"] != js_report["manifest_sha256"]:
            return _receive_manifest_conflict(
                path_input, path_state_dir, js_report, str_endpoint,
                str_project, journal, client, store, received_by,
                handed_over_by)

        journal["checksums_sha256"] = js_report.get("checksums_sha256")
        journal["received_by"] = received_by
        journal["handed_over_by"] = handed_over_by
        journal["last_checked_at"] = int(time.time())
        map_files = js_report["files"]
        map_summary_files = {
            str_rel: js_info for str_rel, js_info in map_files.items()
            if _basename(str_rel) == "episode_summaries.jsonl" and
            js_info.get("status") == "verified"
        }
        str_summary_rel = None
        if "episode_summaries.jsonl" in map_summary_files:
            str_summary_rel = "episode_summaries.jsonl"
        elif map_summary_files:
            str_summary_rel = sorted(map_summary_files)[0]
        map_summary: Dict[str, dict] = {}
        for js_episode in js_report["episodes"]:
            if js_episode.get("summary") is not None and \
                    js_episode.get("summary_line") is not None:
                map_summary[js_episode["episode_id"]] = {
                    "object": js_episode["summary"],
                    "path": str_summary_rel,
                    "line": js_episode["summary_line"],
                }

        v_batch_issues = list(js_report["batch_issues"])
        map_planned: Dict[str, dict] = {}

        for js_episode in js_report["episodes"]:
            str_episode_id = js_episode["episode_id"]
            v_issues = list(js_episode["issues"])
            opt_metadata = _load_metadata_doc(path_input, js_episode, map_files,
                                              v_issues)
            js_summary_entry = map_summary.get(str_episode_id)
            if js_summary_entry and js_summary_entry.get("conflicts"):
                v_issues.append(_issue("conflict", js_summary_entry["path"],
                                       "summary_duplicate_episode_id"))
            js_planned = _plan_episode(
                js_episode, js_summary_entry, opt_metadata, map_files,
                path_input, v_issues)
            js_planned["issues"] = _dedupe_issues(v_issues)
            js_planned["receipt_status"] = _status_from_bundle(
                js_episode, v_issues, map_files)

            # 失败项不发布 raw。
            if js_planned["receipt_status"] in ("missing", "checksum_failed",
                                                "conflict", "pending_full"):
                js_planned["raw"] = None
            elif js_episode["delivery_mode"] == "full":
                if js_planned["receipt_status"] == "ready":
                    js_prior_entry = store.load_episode(str_episode_id)
                    b_prior_raw = bool(js_prior_entry and
                                       js_prior_entry.get("raw"))
                    str_prior_owner = (js_prior_entry or {}).get(
                        "owner_transfer_id")
                    js_pin = _process_full_raw(
                        client, store, journal, js_episode, map_files,
                        js_planned["issues"], js_planned["stable_identity"],
                        opt_metadata, js_planned.get("metadata"))
                    if js_pin.get("conflict"):
                        js_planned["receipt_status"] = "conflict"
                        js_planned["raw"] = None
                    elif js_pin.get("unavailable"):
                        js_planned["receipt_status"] = "publish_failed"
                        js_planned["raw"] = None
                    elif js_pin:
                        js_planned["raw"] = {
                            "transfer_path": js_pin.get("transfer_path"),
                            "package_path": js_pin.get("package_path"),
                            "sha256": js_pin.get("sha256"),
                            "size_bytes": js_pin.get("size_bytes"),
                            "package_id": js_pin.get("package_id"),
                            "version": js_pin.get("version"),
                            "manifest_digest": js_pin.get("manifest_digest"),
                        }
                        # 只有“本次之前项目里已有 raw pin 且属于别的 transfer”
                        # 或从 owner 已发布 op 恢复，才是 already_received；首次 raw
                        # 即使之前只有 pending_full/summary claim 也必须记 imported。
                        b_already = bool(
                            js_pin.get("_recovered_owner") or
                            js_pin.get("_already_received") or
                            (b_prior_raw and
                             str_prior_owner != journal["transfer_id"]))
                        js_planned["receipt_status"] = (
                            "already_received" if b_already else "imported")
                    else:
                        js_planned["receipt_status"] = "checksum_failed"
                else:
                    js_planned["raw"] = None
            else:
                js_planned["raw"] = None

            # 摘要/日志状态先按 planned 设置；证据发布失败时统一改成 publish_failed。
            if js_episode["delivery_mode"] == "summary_only" and \
                    js_planned["receipt_status"] == "ready":
                js_planned["receipt_status"] = "summary_received"
            elif js_episode["delivery_mode"] == "logs_only" and \
                    js_planned["receipt_status"] == "ready":
                if js_planned["logs"]:
                    js_planned["receipt_status"] = "logs_received"
                else:
                    js_planned["receipt_status"] = "missing"
                    js_planned["issues"].append(
                        _issue("missing", None, "logs_missing"))
            map_planned[str_episode_id] = js_planned

        # 失败项不生成血缘声明；pending_full 仍保留摘要事实。
        for js_planned in map_planned.values():
            if js_planned["receipt_status"] not in (
                    "imported", "already_received", "summary_received",
                    "logs_received", "pending_full"):
                js_planned["lineage_payload"] = None

        # 血缘 claim 冲突：不同 transfer 对同一稳定 episode 给出不同规范化事实时，
        # 不静默覆盖既有声明，只保留新侧车并提示走既有修正流程。
        for str_episode_id, js_planned in map_planned.items():
            js_payload = js_planned.get("lineage_payload")
            if js_payload is None:
                continue
            js_existing = store.load_episode(str_episode_id)
            # 保留首条 claim 的节点拼写；同一数值 attempt 的补零别名仍复用相同声明。
            if js_existing and js_existing.get("lineage_payload_sha256"):
                js_payload["episode_id"] = js_existing["episode_id"]
            str_new_sha = _sha256_bytes(_compact_bytes(js_payload))
            js_planned["lineage_payload_sha256"] = str_new_sha
            if js_existing and js_existing.get("lineage_payload_sha256") and \
                    js_existing["lineage_payload_sha256"] != str_new_sha:
                js_planned["lineage_payload"] = None
                js_planned["lineage_payload_sha256"] = None
                js_planned["lineage_issue"] = _issue(
                    "conflict", None, "lineage_claim_conflict")
                js_planned["issues"].append(_issue(
                    "conflict", None, "lineage_claim_conflict"))
                v_batch_issues.append(_issue(
                    "conflict", None,
                    "lineage_claim_conflict:" + str_episode_id))
        # 同一 transfer 重放时，如果服务端已登记过该 record_id/摘要，不重复提交；
        # 仅当摘要一致才使用既有状态。
        for str_episode_id, js_planned in map_planned.items():
            if js_planned.get("lineage_payload") is None:
                continue
            js_existing = store.load_episode(str_episode_id)
            str_sha = js_planned["lineage_payload_sha256"]
            js_planned["lineage"] = {
                "record_id": js_planned["lineage_record_id"],
                "payload_sha256": str_sha,
                "status": "pending" if register_lineage else "skipped",
                "issues": _dedupe_issues(js_planned.get("lineage_issues") or []),
            }
        # 证据包：所有已验证的清单、摘要源、侧车与日志；不携带 HDF5。
        path_tmp = Path(tempfile.mkdtemp(prefix=".feedback-evidence.",
                                         dir=str(path_state_dir)))
        try:
            map_evidence = _stage_evidence(
                path_tmp, path_input, js_report, map_files,
                map_summary_files, map_planned)
            js_lineage_files = _build_lineage_files(
                path_tmp, js_report, map_planned, map_evidence)
            js_lineage = None
            js_lineage_prior = journal.get("lineage") or {}
            str_index_sha = (js_lineage_files["index"] or {}).get("sha256")                 if js_lineage_files["records"] else None
            str_manifest_sha = (js_lineage_files["manifest"] or {}).get("sha256")                 if js_lineage_files["records"] else None
            if not js_lineage_files["records"]:
                js_lineage = {"status": "no_records", "issues": [],
                              "index_path": None, "index_sha256": None,
                              "transfer_manifest_path": None,
                              "transfer_manifest_sha256": None,
                              "evidence": None}
            elif js_lineage_prior.get("status") == "submitted" and \
                    js_lineage_prior.get("index_sha256") == str_index_sha and \
                    js_lineage_prior.get("transfer_manifest_sha256") == str_manifest_sha:
                # 同一固定证据材料的既有导入任务：重放，不再提交第二个导入。
                js_lineage = js_lineage_prior
            elif (not register_lineage) and \
                    js_lineage_prior.get("status") == "disabled" and \
                    js_lineage_prior.get("index_sha256") == str_index_sha and \
                    js_lineage_prior.get("transfer_manifest_sha256") == str_manifest_sha:
                # 未请求导入时保留上次 disabled 事实；显式请求时继续重试 capability。
                js_lineage = js_lineage_prior
            elif not register_lineage:
                js_lineage = {
                    "status": "skipped",
                    "issues": [],
                    "index_path": js_lineage_files["index"]["path"],
                    "index_sha256": js_lineage_files["index"]["sha256"],
                    "transfer_manifest_path": js_lineage_files["manifest"]["path"],
                    "transfer_manifest_sha256": js_lineage_files["manifest"]["sha256"],
                    "evidence": None,
                }

            # 逐项血缘状态与本次选定的固定证据/导入结果保持一致，避免重放时漂移。
            if js_lineage is not None:
                for js_planned in map_planned.values():
                    if not js_planned.get("lineage"):
                        continue
                    js_planned["lineage"]["status"] = js_lineage.get("status")
                    if js_lineage.get("import_id"):
                        js_planned["lineage"]["import_id"] = js_lineage["import_id"]
                    js_planned["lineage"]["issues"] = _merge_issues(
                        js_planned["lineage"].get("issues") or [],
                        js_lineage.get("issues") or [])

            # 先写 receipt（lineage 状态按 pending/skipped/no_records），再发布证据。
            str_now = _now_rfc3339()
            b_material = False
            for js_planned in map_planned.values():
                if _merge_planned_entry(journal, js_planned, str_now):
                    b_material = True
            if b_material or not journal.get("receipt_updated_at"):
                journal["receipt_updated_at"] = str_now

            if js_lineage is not None:
                js_receipt = _build_receipt(journal, js_lineage, v_batch_issues)
            else:
                js_receipt = _build_receipt(
                    journal,
                    {"status": "pending" if js_lineage_files["records"] else "no_records",
                     "issues": []},
                    v_batch_issues)
            js_written = _write_file(path_tmp / "receipt.json",
                                     _pretty_bytes(js_receipt))
            js_written["role"] = "raw"
            js_written["path"] = "receipt.json"
            map_evidence["receipt.json"] = js_written

            # 证据包内所有路径与角色：receipt.json 是唯一 raw，其余 auxiliary。
            for str_path, js_file in map_evidence.items():
                js_file["role"] = "raw" if str_path == "receipt.json" else "auxiliary"
            js_tags = {
                "kind": k_kind,
                "transfer_id": js_report["transfer_id"],
                "manifest_sha256": js_report["manifest_sha256"],
            }
            try:
                js_evidence, b_replayed = _publish_evidence(
                    client, journal, map_evidence, js_tags, store)
            except Exception as exc:
                v_batch_issues.append(_issue(
                    "publish_failed", "receipt.json",
                    "evidence_publish_failed:" + _error_tag(exc)))
                for str_episode_id, js_planned in map_planned.items():
                    if js_planned["receipt_status"] in (
                            "summary_received", "logs_received"):
                        js_planned["receipt_status"] = "publish_failed"
                        journal["episodes"][str_episode_id]["receipt_status"] = \
                            "publish_failed"
                        journal["episodes"][str_episode_id]["status_at"] = _now_rfc3339()
                journal["last_error"] = _sanitize_error(exc)
                journal["receipt_updated_at"] = _now_rfc3339()
                store.save_transfer(journal)
                store.append_history({
                    "at": _now_rfc3339(),
                    "event": "evidence_publish_failed",
                    "transfer_id": journal["transfer_id"],
                    "manifest_sha256": journal["manifest_sha256"],
                    "error": journal["last_error"],
                })
                return _report_from_journal(
                    journal, None, js_lineage, v_batch_issues, False, True)

            # 证据发布成功后，登记 raw pin 与已接受的血缘 claim（摘要/日志也持久化）。
            for str_episode_id, js_planned in map_planned.items():
                js_raw = js_planned.get("raw")
                str_claim_sha = js_planned.get("lineage_payload_sha256")
                if not js_raw and not str_claim_sha:
                    continue
                js_entry = store.load_episode(str_episode_id) or {
                    "schema_version": 1,
                    "episode_id": str_episode_id,
                    "first_transfer_id": journal["transfer_id"],
                    "first_received_at": _now_rfc3339(),
                }
                js_entry["stable_identity"] = js_planned["stable_identity"]
                if js_raw:
                    js_entry["raw_sha256"] = js_raw["sha256"]
                    js_entry["size_bytes"] = js_raw["size_bytes"]
                    js_entry["raw"] = js_raw
                if str_claim_sha:
                    str_old_claim = js_entry.get("lineage_payload_sha256")
                    if not str_old_claim or str_old_claim == str_claim_sha:
                        js_entry["lineage_payload_sha256"] = str_claim_sha
                        js_entry["lineage_record_id"] = \
                            js_planned["lineage_record_id"]
                store.save_episode(js_entry)

            if register_lineage and js_lineage_files["records"] and js_lineage is None:
                js_lineage = _submit_lineage(
                    client, js_evidence, js_lineage_files, journal["transfer_id"])
                journal.setdefault("lineage_history", []).append(dict(js_lineage))
                for js_entry in (journal.get("episodes") or {}).values():
                    if not js_entry.get("lineage"):
                        continue
                    js_entry["lineage"]["status"] = js_lineage.get("status")
                    if js_lineage.get("import_id"):
                        js_entry["lineage"]["import_id"] = js_lineage["import_id"]
                    js_entry["lineage"]["issues"] = _merge_issues(
                        js_entry["lineage"].get("issues") or [],
                        js_lineage.get("issues") or [])
                    js_entry["fingerprint"] = _entry_fingerprint(js_entry)
                journal["receipt_updated_at"] = _now_rfc3339()
                # 把提交结果写进新的证据版本，保持“回执即证据”的不可变快照。
                js_receipt_result = _build_receipt(
                    journal, js_lineage, v_batch_issues)
                js_written_result = _write_file(
                    path_tmp / "receipt.json", _pretty_bytes(js_receipt_result))
                js_written_result["role"] = "raw"
                js_written_result["path"] = "receipt.json"
                map_evidence["receipt.json"] = js_written_result
                try:
                    js_evidence_result, b_replayed_result = _publish_evidence(
                        client, journal, map_evidence, js_tags, store)
                except Exception as exc:
                    v_batch_issues.append(_issue(
                        "publish_failed", "receipt.json",
                        "lineage_result_receipt_failed:" +
                        _error_tag(exc)))
                    journal["last_error"] = _sanitize_error(exc)
                    journal["lineage"] = js_lineage
                    journal["receipt_updated_at"] = _now_rfc3339()
                    store.save_transfer(journal)
                    store.append_history({
                        "at": _now_rfc3339(),
                        "event": "lineage_result_receipt_failed",
                        "transfer_id": journal["transfer_id"],
                        "manifest_sha256": journal["manifest_sha256"],
                        "lineage_status": js_lineage.get("status"),
                        "error": journal["last_error"],
                    })
                    return _report_from_journal(
                        journal, js_evidence, js_lineage, v_batch_issues,
                        bool(b_replayed), True)
                if js_evidence_result:
                    js_evidence = js_evidence_result
                    b_replayed = b_replayed and b_replayed_result
                # 只把 import ID 写到确实进入本次固定索引进而提交的 episode。
                if js_lineage.get("status") == "submitted" and \
                        js_lineage.get("import_id"):
                    set_submitted_records = {
                        js_record.get("record_id")
                        for js_record in js_lineage_files.get("records") or []
                    }
                    for str_episode_id, js_planned in map_planned.items():
                        if js_planned.get("lineage_record_id") not in \
                                set_submitted_records:
                            continue
                        js_entry = store.load_episode(str_episode_id) or {
                            "schema_version": 1,
                            "episode_id": str_episode_id,
                            "first_transfer_id": journal["transfer_id"],
                            "first_received_at": _now_rfc3339(),
                        }
                        js_entry["lineage_import_id"] = js_lineage["import_id"]
                        js_entry["lineage_import_state"] = js_lineage.get("state")
                        js_entry["lineage_terminal"] = bool(
                            js_lineage.get("terminal"))
                        store.save_episode(js_entry)

            if js_lineage is None:
                if not register_lineage and js_lineage_files["records"]:
                    js_lineage = {"status": "skipped", "issues": []}
                else:
                    js_lineage = {"status": "no_records", "issues": []}
            journal["lineage"] = js_lineage
            journal["last_error"] = None
            store.save_transfer(journal)
            store.append_history({
                "at": _now_rfc3339(),
                "event": "receipt_published",
                "transfer_id": journal["transfer_id"],
                "manifest_sha256": journal["manifest_sha256"],
                "evidence": js_evidence,
                "lineage_status": js_lineage.get("status"),
                "statuses": {js_item["episode_id"]: js_item["receipt_status"]
                             for js_item in
                             [_receipt_item(js_entry) for js_entry in
                              journal["episodes"].values()]},
                "replayed": bool(b_replayed),
            })
            b_retry = any(
                js_entry.get("receipt_status") == "publish_failed"
                for js_entry in journal["episodes"].values())
            if (js_lineage or {}).get("status") in (
                    "submission_failed", "capability_failed", "disabled", "pending"):
                b_retry = True
            return _report_from_journal(
                journal, js_evidence, js_lineage, v_batch_issues,
                bool(b_replayed), b_retry)
        finally:
            shutil.rmtree(path_tmp, ignore_errors=True)


# ---------------------------------------------------------------------------
# 旧本地 raw pin 迁移（adopt 回填）
# ---------------------------------------------------------------------------

def _migration_scope_path(path_state_dir: Path, str_endpoint: str,
                          str_project: str) -> Path:
    return path_state_dir / k_state_dir_name / _scope_sha(
        "feedback", str_endpoint, str_project)


def _pin_key(js_pin: dict) -> Tuple[str, int, str]:
    return (str(js_pin["package_id"]), int(js_pin["version"]),
            str(js_pin["manifest_digest"]))


def _parse_local_raw_pin(opt_raw) -> Tuple[Optional[dict], Optional[str]]:
    """校验一个旧本地已发布 pin 的固定字段；不完整/歧义一律拒绝。"""

    if not isinstance(opt_raw, dict):
        return None, "raw_pin_not_object"
    str_package_id = opt_raw.get("package_id")
    n_version = opt_raw.get("version")
    str_digest = opt_raw.get("manifest_digest")
    str_path = opt_raw.get("package_path") or opt_raw.get("path")
    str_sha = opt_raw.get("sha256")
    n_size = opt_raw.get("size_bytes", opt_raw.get("size"))
    if not isinstance(str_package_id, str) or \
            re.fullmatch(r"[0-9a-f]{32}", str_package_id) is None:
        return None, "raw_pin_package_id_invalid"
    if isinstance(n_version, bool) or not isinstance(n_version, int) or n_version <= 0:
        return None, "raw_pin_version_invalid"
    if not isinstance(str_digest, str) or k_re_sha256.fullmatch(str_digest) is None:
        return None, "raw_pin_manifest_digest_invalid"
    if not isinstance(str_sha, str) or k_re_sha256.fullmatch(str_sha) is None:
        return None, "raw_pin_sha256_invalid"
    if isinstance(n_size, bool) or not isinstance(n_size, int) or n_size <= 0:
        return None, "raw_pin_size_invalid"
    if not isinstance(str_path, str) or not str_path:
        return None, "raw_pin_path_invalid"
    try:
        from sp_client.paths import validate_manifest_path
        validate_manifest_path(str_path)
    except Exception:
        return None, "raw_pin_path_invalid"
    return {
        "package_id": str_package_id,
        "version": int(n_version),
        "manifest_digest": str_digest,
        "package_path": str_path,
        "sha256": str_sha,
        "size_bytes": int(n_size),
    }, None


def _valid_transfer_id(opt_value) -> bool:
    return isinstance(opt_value, str) and \
        k_re_transfer_id.fullmatch(opt_value) is not None


def _scan_migration_pins(store: "_StateStore", str_endpoint: str,
                         str_project: str) -> dict:
    """扫描精确 scope 的旧 state-dir；任何可能隐藏 pin 的歧义都整体阻断。"""

    v_issues: List[dict] = []
    v_skipped: List[dict] = []
    map_pins: Dict[Tuple[str, str, int], dict] = {}
    map_ref_to_identity: Dict[Tuple[str, int], dict] = {}
    map_journal_by_identity: Dict[Tuple[str, str, int], dict] = {}
    map_owner_by_fixed: Dict[Tuple[str, int, str], dict] = {}
    v_ops: List[dict] = []
    v_seen: List[Path] = []
    b_structural_ok = True

    def _issue(str_status: str, str_reason: str,
               opt_episode_id=None, opt_path=None) -> None:
        nonlocal b_structural_ok
        b_structural_ok = False
        v_issues.append({
            "status": str_status,
            "reason": str_reason,
            "episode_id": opt_episode_id if isinstance(opt_episode_id, str) else None,
            "path": opt_path if isinstance(opt_path, str) else None,
        })

    def _pin_signature(js_pin: dict) -> Tuple[str, int, str]:
        return (str(js_pin["sha256"]), int(js_pin["size_bytes"]),
                str(js_pin["package_path"]))

    def _record_signature(js_record: dict) -> Tuple[str, int, str]:
        return (str(js_record["sha256"]), int(js_record["size_bytes"]),
                str(js_record["raw_path"]))

    def _register_ref(js_pin: dict, t_identity: Tuple[str, str, int],
                      str_owner, str_source: str, opt_episode, opt_path) -> None:
        """同一个 package/version 只能对应一个摘要、身份与原始元数据。"""

        t_key = (str(js_pin["package_id"]), int(js_pin["version"]))
        js_prior = map_ref_to_identity.get(t_key)
        if js_prior is not None:
            if js_prior["manifest_digest"] != js_pin["manifest_digest"]:
                _issue("ambiguous", "package_version_digest_conflict",
                       opt_episode_id=opt_episode, opt_path=opt_path)
            elif js_prior["identity"] != t_identity:
                _issue("ambiguous", "package_version_identity_conflict",
                       opt_episode_id=opt_episode, opt_path=opt_path)
            elif js_prior["signature"] != _pin_signature(js_pin):
                _issue("ambiguous", "package_version_metadata_conflict",
                       opt_episode_id=opt_episode, opt_path=opt_path)
            elif js_prior.get("owner") is not None and \
                    str_owner is not None and js_prior["owner"] != str_owner:
                _issue("ambiguous", "raw_pin_owner_ambiguous",
                       opt_episode_id=opt_episode, opt_path=opt_path)
            elif js_prior.get("owner") is None and str_owner is not None:
                js_prior["owner"] = str_owner
            return
        map_ref_to_identity[t_key] = {
            "manifest_digest": js_pin["manifest_digest"],
            "identity": t_identity,
            "signature": _pin_signature(js_pin),
            "owner": str_owner,
            "source": str_source,
        }

    try:
        v_journal_paths = _iter_regular_json_files(
            store.path_transfers, "恢复日志", v_seen)
    except FeedbackError as exc:
        raise FeedbackError(str(exc), k_exit_invalid) from exc
    for path_file in v_journal_paths:
        try:
            js_journal = _load_regular_json_file(
                path_file, k_migrate_max_file_bytes, "恢复日志")
        except FeedbackError:
            _issue("invalid", "journal_unreadable", opt_path=path_file.name)
            continue
        if not isinstance(js_journal, dict):
            _issue("invalid", "journal_not_object", opt_path=path_file.name)
            continue
        if js_journal.get("schema_version") != k_state_schema_version:
            _issue("invalid", "journal_schema_version_unsupported",
                   opt_path=path_file.name)
            continue
        if js_journal.get("endpoint") != str_endpoint:
            _issue("invalid", "journal_endpoint_mismatch", opt_path=path_file.name)
            continue
        if js_journal.get("project_id") != str_project:
            _issue("invalid", "journal_project_mismatch", opt_path=path_file.name)
            continue
        str_transfer = js_journal.get("transfer_id")
        if not _valid_transfer_id(str_transfer):
            _issue("invalid", "journal_transfer_id_invalid", opt_path=path_file.name)
            continue
        js_episodes = js_journal.get("episodes")
        if js_episodes is None:
            js_episodes = {}
        if not isinstance(js_episodes, dict):
            _issue("invalid", "journal_episodes_not_object", opt_path=path_file.name)
            js_episodes = {}
        js_raw_ops = js_journal.get("raw_ops")
        if js_raw_ops is None:
            js_raw_ops = {}
        if not isinstance(js_raw_ops, dict):
            _issue("invalid", "journal_raw_ops_not_object", opt_path=path_file.name)
            js_raw_ops = {}
        for str_op_episode, js_op in js_raw_ops.items():
            t_identity = _parse_episode_identity(str_op_episode)
            if t_identity is None:
                _issue("invalid", "raw_op_episode_id_invalid",
                       opt_episode_id=str_op_episode, opt_path=path_file.name)
                continue
            if not isinstance(js_op, dict):
                _issue("invalid", "raw_op_not_object",
                       opt_episode_id=str_op_episode, opt_path=path_file.name)
                continue
            v_ops.append({
                "identity": t_identity,
                "episode_id": str_op_episode,
                "transfer_id": str_transfer,
                "op": js_op,
                "path": path_file.name,
            })
        for str_episode, js_entry in js_episodes.items():
            if not isinstance(str_episode, str) or not isinstance(js_entry, dict):
                _issue("invalid", "journal_episode_entry_invalid",
                       opt_episode_id=str_episode if isinstance(str_episode, str)
                       else None, opt_path=path_file.name)
                continue
            # 只有显式 imported 的 raw 才是本 transfer 实际发布的 pin；summary/
            # already_received/pending 不参与 owner 推断。
            if js_entry.get("receipt_status") != "imported" or \
                    js_entry.get("raw") is None:
                continue
            js_pin, str_reason = _parse_local_raw_pin(js_entry.get("raw"))
            if js_pin is None:
                _issue("invalid", str_reason or "journal_raw_pin_invalid",
                       opt_episode_id=str_episode, opt_path=path_file.name)
                continue
            t_identity = _parse_episode_identity(str_episode)
            if t_identity is None:
                _issue("invalid", "journal_pin_episode_id_invalid",
                       opt_episode_id=str_episode, opt_path=path_file.name)
                continue
            _register_ref(js_pin, t_identity, str_transfer, "journal",
                          str_episode, path_file.name)
            js_prior = map_journal_by_identity.get(t_identity)
            if js_prior is not None:
                if _pin_key(js_prior["pin"]) != _pin_key(js_pin) or \
                        _pin_signature(js_prior["pin"]) != _pin_signature(js_pin) or \
                        js_prior["owner"] != str_transfer:
                    _issue("ambiguous", "journal_pin_mismatch",
                           opt_episode_id=str_episode, opt_path=path_file.name)
            else:
                map_journal_by_identity[t_identity] = {
                    "pin": js_pin, "owner": str_transfer,
                }
            str_key = _pin_key(js_pin)
            js_owner = map_owner_by_fixed.get(str_key)
            if js_owner is not None:
                if js_owner["signature"] != _pin_signature(js_pin) or \
                        js_owner["identity"] != t_identity or \
                        js_owner["owner"] != str_transfer:
                    _issue("ambiguous", "journal_pin_mismatch",
                           opt_episode_id=str_episode, opt_path=path_file.name)
            else:
                map_owner_by_fixed[str_key] = {
                    "signature": _pin_signature(js_pin),
                    "identity": t_identity,
                    "owner": str_transfer,
                }

    try:
        v_episode_paths = _iter_regular_json_files(
            store.path_episodes, "episode 索引", v_seen)
    except FeedbackError as exc:
        raise FeedbackError(str(exc), k_exit_invalid) from exc
    for path_file in v_episode_paths:
        try:
            js_entry = _load_regular_json_file(
                path_file, k_migrate_max_file_bytes, "episode 索引")
        except FeedbackError:
            _issue("invalid", "episode_index_unreadable", opt_path=path_file.name)
            continue
        if not isinstance(js_entry, dict):
            _issue("invalid", "episode_index_not_object", opt_path=path_file.name)
            continue
        if js_entry.get("schema_version") != 1:
            _issue("invalid", "episode_index_schema_version_unsupported",
                   opt_path=path_file.name)
            continue
        str_episode = js_entry.get("episode_id")
        js_reservation = js_entry.get("server_reservation")
        b_raw_intent = (
            js_entry.get("raw") is not None or
            "raw_sha256" in js_entry or "size_bytes" in js_entry or
            isinstance(js_reservation, dict))
        if not b_raw_intent:
            # 摘要/日志/pending 等非 raw 项可在缺少 stable raw 字段时跳过；
            # 它们不会被记为已迁移，也不参与去重。
            v_skipped.append({
                "episode_id": str_episode if isinstance(str_episode, str) else None,
                "reason": "no_raw_pin",
            })
            continue
        t_identity = _parse_episode_identity(str_episode)
        if t_identity is None:
            _issue("invalid", "episode_id_invalid", opt_path=path_file.name)
            continue
        js_stable = js_entry.get("stable_identity")
        if not isinstance(js_stable, dict):
            _issue("invalid", "stable_identity_missing",
                   opt_episode_id=str_episode, opt_path=path_file.name)
            continue
        str_robot = js_stable.get("robot_id")
        str_batch = js_stable.get("collection_batch_id")
        n_attempt = js_stable.get("attempt_index")
        if not isinstance(str_robot, str) or not str_robot or \
                not isinstance(str_batch, str) or not str_batch or \
                isinstance(n_attempt, bool) or not isinstance(n_attempt, int) or \
                n_attempt < 0 or \
                (str_robot, str_batch, int(n_attempt)) != t_identity:
            _issue("invalid", "stable_identity_mismatch",
                   opt_episode_id=str_episode, opt_path=path_file.name)
            continue
        if js_stable.get("episode_id") not in (None, str_episode):
            _issue("invalid", "stable_identity_episode_id_mismatch",
                   opt_episode_id=str_episode, opt_path=path_file.name)
            continue
        if isinstance(js_reservation, dict):
            # 不能在无已完成 pin 时把预留当成已迁移；它可能仍有未完成发布。
            if js_entry.get("raw") is None:
                _issue("in_flight", "server_reservation_without_completed_pin",
                       opt_episode_id=str_episode, opt_path=path_file.name)
                continue
        elif js_entry.get("raw") is None:
            _issue("invalid", "raw_pin_missing",
                   opt_episode_id=str_episode, opt_path=path_file.name)
            continue
        js_pin, str_reason = _parse_local_raw_pin(js_entry.get("raw"))
        if js_pin is None:
            _issue("invalid", str_reason or "raw_pin_invalid",
                   opt_episode_id=str_episode, opt_path=path_file.name)
            continue
        for str_field, str_pin_field in (("raw_sha256", "sha256"),
                                         ("size_bytes", "size_bytes")):
            if str_field in js_entry and \
                    js_entry.get(str_field) != js_pin[str_pin_field]:
                _issue("invalid", "raw_pin_metadata_mismatch:" + str_field,
                       opt_episode_id=str_episode, opt_path=path_file.name)
        if isinstance(js_reservation, dict):
            for str_field, str_pin_field in (
                    ("package_id", "package_id"), ("version", "version"),
                    ("raw_sha256", "sha256"), ("size_bytes", "size_bytes"),
                    ("raw_path", "package_path")):
                if str_field not in js_reservation:
                    _issue("invalid", "server_reservation_incomplete:" + str_field,
                           opt_episode_id=str_episode, opt_path=path_file.name)
                    continue
                if js_reservation.get(str_field) != js_pin[str_pin_field]:
                    _issue("ambiguous", "server_reservation_pin_mismatch:" + str_field,
                           opt_episode_id=str_episode, opt_path=path_file.name)
            if js_reservation.get("manifest_digest") not in (None, "") and \
                    js_reservation.get("manifest_digest") != js_pin["manifest_digest"]:
                _issue("ambiguous", "server_reservation_pin_mismatch:manifest_digest",
                       opt_episode_id=str_episode, opt_path=path_file.name)
        str_key = _pin_key(js_pin)
        _register_ref(js_pin, t_identity, None, "episode",
                      str_episode, path_file.name)
        str_owner = None
        for opt_owner in (js_entry.get("owner_transfer_id"),
                          js_pin.get("owner_transfer_id")):
            if opt_owner is None:
                continue
            if not _valid_transfer_id(opt_owner):
                _issue("invalid", "raw_pin_owner_invalid",
                       opt_episode_id=str_episode, opt_path=path_file.name)
                continue
            if str_owner is not None and str_owner != opt_owner:
                _issue("ambiguous", "raw_pin_owner_ambiguous",
                       opt_episode_id=str_episode, opt_path=path_file.name)
                continue
            str_owner = opt_owner
        js_journal_pin = map_journal_by_identity.get(t_identity)
        if js_journal_pin is not None:
            if _pin_key(js_journal_pin["pin"]) != str_key or \
                    _pin_signature(js_journal_pin["pin"]) != _pin_signature(js_pin):
                _issue("ambiguous", "journal_pin_mismatch",
                       opt_episode_id=str_episode, opt_path=path_file.name)
            elif str_owner is not None and str_owner != js_journal_pin["owner"]:
                _issue("ambiguous", "raw_pin_owner_ambiguous",
                       opt_episode_id=str_episode, opt_path=path_file.name)
            else:
                str_owner = js_journal_pin["owner"]
        str_journal_owner = map_owner_by_fixed.get(str_key)
        if str_journal_owner is not None:
            if str_journal_owner["signature"] != _pin_signature(js_pin) or \
                    str_journal_owner["identity"] != t_identity:
                _issue("ambiguous", "journal_pin_mismatch",
                       opt_episode_id=str_episode, opt_path=path_file.name)
            elif str_owner is not None and str_owner != str_journal_owner["owner"]:
                _issue("ambiguous", "raw_pin_owner_ambiguous",
                       opt_episode_id=str_episode, opt_path=path_file.name)
            elif str_owner is None:
                str_owner = str_journal_owner["owner"]

        js_prev = map_pins.get(t_identity)
        if js_prev is not None:
            js_prev_signature = (js_prev["sha256"], int(js_prev["size_bytes"]),
                                js_prev["raw_path"])
            if _pin_key(js_prev) != str_key or \
                    js_prev_signature != _pin_signature(js_pin):
                _issue("ambiguous", "duplicate_canonical_identity",
                       opt_episode_id=str_episode, opt_path=path_file.name)
                continue
            # 同一规范身份与完全相同 pin（含 SHA/字节数/路径）才确定性折叠。
            if str_owner is not None and js_prev.get("owner_transfer_id") is not None \
                    and js_prev["owner_transfer_id"] != str_owner:
                _issue("ambiguous", "raw_pin_owner_ambiguous",
                       opt_episode_id=str_episode, opt_path=path_file.name)
            elif str_owner is not None:
                js_prev["owner_transfer_id"] = str_owner
            js_prev["duplicate_episode_ids"].append(str_episode)
            continue
        map_pins[t_identity] = {
            "episode_id": str_episode,
            "robot_id": t_identity[0],
            "collection_batch_id": t_identity[1],
            "attempt_index": t_identity[2],
            "package_id": js_pin["package_id"],
            "version": js_pin["version"],
            "manifest_digest": js_pin["manifest_digest"],
            "raw_path": js_pin["package_path"],
            "sha256": js_pin["sha256"],
            "size_bytes": js_pin["size_bytes"],
            "owner_transfer_id": str_owner,
            "duplicate_episode_ids": [],
        }

    for t_identity, js_journal_pin in map_journal_by_identity.items():
        if t_identity not in map_pins:
            _issue("in_flight", "journal_pin_without_episode_index",
                   opt_episode_id=js_journal_pin["pin"].get("episode_id"))

    for js_op in v_ops:
        t_identity = js_op["identity"]
        js_pin = map_pins.get(t_identity)
        if js_pin is None:
            _issue("in_flight", "unresolved_raw_op_without_completed_pin",
                   opt_episode_id=js_op["episode_id"], opt_path=js_op["path"])
            continue
        js_raw_op = js_op["op"]
        js_op_pin = js_raw_op.get("pin")
        if js_op_pin is not None and not isinstance(js_op_pin, dict):
            _issue("invalid", "raw_op_pin_not_object",
                   opt_episode_id=js_op["episode_id"], opt_path=js_op["path"])
            continue
        js_op_pin_parsed = None
        if isinstance(js_op_pin, dict):
            js_op_pin_parsed, str_reason = _parse_local_raw_pin(js_op_pin)
            if js_op_pin_parsed is None:
                _issue("in_flight", "raw_op_pin_incomplete",
                       opt_episode_id=js_op["episode_id"], opt_path=js_op["path"])
                continue
        # 顶层字段与 op.pin 可互相补齐，但两者都出现的字段必须一致。
        for str_field in ("package_id", "version", "manifest_digest"):
            if str_field in js_raw_op and js_op_pin_parsed is not None:
                js_left = js_raw_op.get(str_field)
                js_right = js_op_pin_parsed.get(
                    "package_id" if str_field == "package_id" else
                    "version" if str_field == "version" else "manifest_digest")
                if js_left != js_right:
                    _issue("ambiguous", "raw_op_pin_fields_contradict:" + str_field,
                           opt_episode_id=js_op["episode_id"],
                           opt_path=js_op["path"])
                    break
        else:
            str_pkg = js_raw_op.get("package_id")
            n_ver = js_raw_op.get("version")
            str_digest = js_raw_op.get("manifest_digest")
            if js_op_pin_parsed is not None:
                str_pkg = str_pkg if str_pkg is not None else \
                    js_op_pin_parsed["package_id"]
                n_ver = n_ver if n_ver is not None else \
                    js_op_pin_parsed["version"]
                str_digest = str_digest if str_digest is not None else \
                    js_op_pin_parsed["manifest_digest"]
            if not isinstance(str_pkg, str) or \
                    isinstance(n_ver, bool) or not isinstance(n_ver, int) or \
                    not isinstance(str_digest, str):
                _issue("in_flight", "unresolved_raw_op_without_fixed_ref",
                       opt_episode_id=js_op["episode_id"], opt_path=js_op["path"])
                continue
            if (str_pkg, int(n_ver), str_digest) != _pin_key(js_pin):
                _issue("ambiguous", "raw_op_pin_conflict",
                       opt_episode_id=js_op["episode_id"], opt_path=js_op["path"])
                continue
            if js_op_pin_parsed is not None and \
                    _pin_signature(js_op_pin_parsed) != _record_signature(js_pin):
                _issue("ambiguous", "raw_op_pin_conflict",
                       opt_episode_id=js_op["episode_id"], opt_path=js_op["path"])
                continue
            # 只有固定 ref 与首个 raw owner transfer 都一致，才能证明该在途 op
            # 就是已完成 pin，而不是同身份下的另一个包/版本。
            if js_pin.get("owner_transfer_id") is None or \
                    js_op["transfer_id"] != js_pin["owner_transfer_id"]:
                _issue("in_flight", "raw_op_not_proven_same_owner_transfer",
                       opt_episode_id=js_op["episode_id"], opt_path=js_op["path"])

    if len(map_pins) > k_migrate_max_pins:
        raise FeedbackError(
            f"迁移 pin 数量超过上限 {k_migrate_max_pins}", k_exit_invalid)
    v_pins = [map_pins[t_key] for t_key in sorted(map_pins)]
    return {
        "valid": bool(b_structural_ok),
        "pins": v_pins,
        "skipped": v_skipped,
        "issues": v_issues,
    }


def _manifest_owner_for_pin(js_version, js_pin: dict) -> Tuple[Optional[str], Optional[str]]:
    """以已发布固定 Manifest 为权威，复核 pin 与 raw owner transfer。"""

    if js_version is None or js_version.str_state not in ("PUBLISHED", "published"):
        return None, "not_published"
    if js_version.opt_manifest_digest != js_pin["manifest_digest"]:
        return None, "manifest_digest_mismatch"
    v_entries = list(js_version.entries())
    v_raw = [js_entry for js_entry in v_entries
             if isinstance(js_entry, dict) and js_entry.get("role") == "raw"]
    if len(v_raw) != 1:
        return None, "raw_entry_not_unique"
    js_raw = v_raw[0]
    if js_raw.get("path") != js_pin["raw_path"]:
        return None, "raw_path_mismatch"
    if js_raw.get("sha256") != js_pin["sha256"]:
        return None, "raw_sha256_mismatch"
    n_size = js_raw.get("size", js_raw.get("size_bytes"))
    if isinstance(n_size, bool) or not isinstance(n_size, int) or \
            int(n_size) != int(js_pin["size_bytes"]):
        return None, "raw_size_mismatch"
    js_manifest = js_version.opt_manifest if isinstance(
        js_version.opt_manifest, dict) else {}
    js_tags = ((js_manifest.get("metadata") or {}).get("tags") or {})
    if not isinstance(js_tags, dict):
        return None, "manifest_tags_missing"
    if js_tags.get("kind") != "online_feedback_raw":
        return None, "manifest_kind_mismatch"
    if js_tags.get("online_feedback_raw_sha256") != js_pin["sha256"]:
        return None, "manifest_raw_sha256_mismatch"
    t_tags_identity = _parse_episode_identity(
        js_tags.get("online_feedback_episode_id"))
    if t_tags_identity is None or \
            t_tags_identity != _normalized_identity_key(js_pin):
        return None, "manifest_episode_identity_mismatch"
    str_owner = js_tags.get("transfer_id")
    if not _valid_transfer_id(str_owner):
        return None, "manifest_transfer_id_invalid"
    if js_pin.get("owner_transfer_id") is not None and \
            js_pin["owner_transfer_id"] != str_owner:
        return None, "transfer_owner_mismatch"
    return str_owner, None


def _reservation_matches_pin(js_reserved, js_pin: dict,
                             str_owner: str) -> Optional[str]:
    if not isinstance(js_reserved, dict):
        return "reservation_not_object"
    if js_reserved.get("state") != "published":
        return "reservation_not_published"
    for str_key in ("package_id", "version", "manifest_digest", "raw_path",
                    "raw_sha256", "size_bytes"):
        if str_key not in js_reserved:
            return "reservation_missing:" + str_key
    if js_reserved.get("package_id") != js_pin["package_id"]:
        return "reservation_package_id_mismatch"
    if int(js_reserved.get("version") or 0) != int(js_pin["version"]):
        return "reservation_version_mismatch"
    if js_reserved.get("manifest_digest") != js_pin["manifest_digest"]:
        return "reservation_digest_mismatch"
    if js_reserved.get("raw_path") != js_pin["raw_path"]:
        return "reservation_raw_path_mismatch"
    if js_reserved.get("raw_sha256") != js_pin["sha256"]:
        return "reservation_raw_sha256_mismatch"
    if int(js_reserved.get("size_bytes") or 0) != int(js_pin["size_bytes"]):
        return "reservation_size_mismatch"
    t_identity = _parse_episode_identity(js_reserved.get("episode_id"))
    if t_identity != _normalized_identity_key(js_pin):
        return "reservation_episode_identity_mismatch"
    js_tags = js_reserved.get("tags")
    if not isinstance(js_tags, dict):
        return "reservation_tags_missing"
    if js_tags.get("transfer_id") != str_owner:
        return "reservation_transfer_owner_mismatch"
    if js_tags.get("online_feedback_raw_sha256") != js_pin["sha256"]:
        return "reservation_raw_sha256_tag_mismatch"
    t_tag_identity = _parse_episode_identity(
        js_tags.get("online_feedback_episode_id"))
    if t_tag_identity != _normalized_identity_key(js_pin):
        return "reservation_episode_tag_mismatch"
    return None


def _migration_request(js_pin: dict, str_owner: str,
                       str_episode_id: str) -> dict:
    return {
        "episode_id": str_episode_id,
        "robot_id": js_pin["robot_id"],
        "collection_batch_id": js_pin["collection_batch_id"],
        "attempt_index": int(js_pin["attempt_index"]),
        "raw_sha256": js_pin["sha256"],
        "size_bytes": int(js_pin["size_bytes"]),
        "raw_path": js_pin["raw_path"],
        "transfer_id": str_owner,
        "tags": {
            "kind": "online_feedback_raw",
            "online_feedback_episode_id": str_episode_id,
            "online_feedback_raw_sha256": js_pin["sha256"],
            "transfer_id": str_owner,
        },
        "adopt": {
            "package_id": js_pin["package_id"],
            "version": int(js_pin["version"]),
            "manifest_digest": js_pin["manifest_digest"],
        },
    }


def _apply_one_migration_pin(client, js_pin: dict, str_endpoint: str,
                             str_project: str) -> dict:
    """对一个已完成 pin 做只读预检 + adopt；只返回稳定原因码，不带异常正文。"""

    js_result = {
        "episode_id": js_pin["episode_id"],
        "robot_id": js_pin["robot_id"],
        "collection_batch_id": js_pin["collection_batch_id"],
        "attempt_index": int(js_pin["attempt_index"]),
        "package_id": js_pin["package_id"],
        "version": int(js_pin["version"]),
        "manifest_digest": js_pin["manifest_digest"],
        "raw_path": js_pin["raw_path"],
        "sha256": js_pin["sha256"],
        "size_bytes": int(js_pin["size_bytes"]),
        "owner_transfer_id": js_pin.get("owner_transfer_id"),
        "status": "failed",
        "reason": None,
    }
    try:
        js_version = client.get_version(js_pin["package_id"],
                                        int(js_pin["version"]))
    except Exception as exc:
        js_result["reason"] = "preflight_get_failed:" + _error_tag(exc)
        return js_result
    str_owner, str_reason = _manifest_owner_for_pin(js_version, js_pin)
    if str_reason is not None or str_owner is None:
        js_result["reason"] = str_reason or "manifest_owner_unknown"
        return js_result
    # 请求必须使用固定 Manifest 中的字面 episode_id/tags，迁移不能用首个摘要
    # transfer 或本地跳跃猜测覆盖原 raw owner。
    js_manifest = js_version.opt_manifest if isinstance(
        js_version.opt_manifest, dict) else {}
    js_tags = ((js_manifest.get("metadata") or {}).get("tags") or {})
    str_episode_id = js_tags.get("online_feedback_episode_id")
    js_request = _migration_request(js_pin, str_owner, str_episode_id)
    str_idem = "fb:migrate:" + _sha256_bytes(
        (str_endpoint + "\n" + str_project + "\n" +
         js_pin["package_id"] + "\n" + str(js_pin["version"]) + "\n" +
         js_pin["manifest_digest"]).encode("utf-8"))[:40]
    try:
        js_reserved = client.reserve_feedback_raw(
            js_request, opt_idempotency_key=str_idem)
    except Exception as exc:
        js_result["reason"] = "reserve_failed:" + _error_tag(exc)
        return js_result
    str_reason = _reservation_matches_pin(js_reserved, js_pin, str_owner)
    if str_reason is not None:
        js_result["reason"] = str_reason
        return js_result
    js_result["owner_transfer_id"] = str_owner
    js_result["status"] = "migrated"
    js_result["reason"] = None
    return js_result


def migrate_feedback_pins(path_state_dir, *, str_endpoint: str, str_project: str,
                          opt_client=None, apply: bool = False) -> dict:
    """把精确 endpoint/project scope 的已完成旧 pin 逐个 adopt 到 cv25 索引。

    - 默认只做本地清点（不联系服务端、不写任何 state-dir 文件）。
    - ``apply=True`` 时要求 ``opt_client``；先获取旧 state-dir 已有的
      ``project.lock`` 排他锁，再全量扫描；任何结构/歧义/在途旧 raw_op 都使整个写
      阶段在首个 POST 前失败，不会迁移“能看到的部分”。
    - 每个 pin 先 GET 固定版本确认 PUBLISHED，再 POST 现有预留路由的 adopt；响应必须
      回到同一 published pin。失败项逐个报告，之前成功的项保留，重跑由服务端幂等重试。
    """

    path_state_dir = Path(path_state_dir).expanduser().resolve()
    str_endpoint = _normalize_endpoint(str_endpoint)
    if not isinstance(str_project, str) or not str_project:
        raise FeedbackError("需要 --project", k_exit_cli)
    if apply and opt_client is None:
        raise FeedbackError("apply 需要已认证客户端", k_exit_cli)
    if opt_client is not None:
        try:
            str_client_endpoint = _normalize_endpoint(
                getattr(opt_client, "endpoint", ""))
        except FeedbackError as exc:
            raise FeedbackError(str(exc), k_exit_cli) from exc
        if str_client_endpoint != str_endpoint:
            raise FeedbackError("客户端 endpoint 与 --endpoint 不一致", k_exit_cli)
        if getattr(opt_client, "project", "") != str_project:
            raise FeedbackError("客户端 project 与 --project 不一致", k_exit_cli)

    store = _StateStore(path_state_dir, str_endpoint, str_project)
    path_scope = store.path_root
    if not path_scope.exists():
        raise FeedbackError(
            f"state-dir 中不存在该 endpoint/project 的反馈 scope: {path_scope}",
            k_exit_invalid)
    if path_scope.is_symlink() or not path_scope.is_dir():
        raise FeedbackError(f"反馈 scope 不是常规目录: {path_scope}", k_exit_invalid)
    if not store.path_lock.exists():
        raise FeedbackError(
            f"state-dir 缺少 project.lock，无法证明接收已静止；先停止接收并重试:"
            f" {store.path_lock}", k_exit_invalid)

    with _ExistingProjectLock(store.path_lock):
        js_scan = _scan_migration_pins(store, str_endpoint, str_project)
        v_pins = js_scan["pins"]
        v_results: List[dict] = []
        if not js_scan["valid"]:
            # 结构性阻断时连“可看到的 pin”也不进入写阶段；逐项明确标为 blocked。
            for js_pin in v_pins:
                v_results.append({
                    "episode_id": js_pin["episode_id"],
                    "robot_id": js_pin["robot_id"],
                    "collection_batch_id": js_pin["collection_batch_id"],
                    "attempt_index": int(js_pin["attempt_index"]),
                    "package_id": js_pin["package_id"],
                    "version": int(js_pin["version"]),
                    "manifest_digest": js_pin["manifest_digest"],
                    "raw_path": js_pin["raw_path"],
                    "sha256": js_pin["sha256"],
                    "size_bytes": int(js_pin["size_bytes"]),
                    "owner_transfer_id": js_pin.get("owner_transfer_id"),
                    "status": "blocked",
                    "reason": "migration_blocked_by_scan_issues",
                })
        elif apply:
            _preflight_session(opt_client, str_project)
            for js_pin in v_pins:
                try:
                    v_results.append(_apply_one_migration_pin(
                        opt_client, js_pin, str_endpoint, str_project))
                except Exception as exc:  # 不让单个 pin 中断后续与已成功结果
                    v_results.append({
                        "episode_id": js_pin["episode_id"],
                        "robot_id": js_pin["robot_id"],
                        "collection_batch_id": js_pin["collection_batch_id"],
                        "attempt_index": int(js_pin["attempt_index"]),
                        "package_id": js_pin["package_id"],
                        "version": int(js_pin["version"]),
                        "manifest_digest": js_pin["manifest_digest"],
                        "raw_path": js_pin["raw_path"],
                        "sha256": js_pin["sha256"],
                        "size_bytes": int(js_pin["size_bytes"]),
                        "owner_transfer_id": js_pin.get("owner_transfer_id"),
                        "status": "failed",
                        "reason": "unexpected_error:" + _error_tag(exc),
                    })
        else:
            for js_pin in v_pins:
                v_results.append({
                    "episode_id": js_pin["episode_id"],
                    "robot_id": js_pin["robot_id"],
                    "collection_batch_id": js_pin["collection_batch_id"],
                    "attempt_index": int(js_pin["attempt_index"]),
                    "package_id": js_pin["package_id"],
                    "version": int(js_pin["version"]),
                    "manifest_digest": js_pin["manifest_digest"],
                    "raw_path": js_pin["raw_path"],
                    "sha256": js_pin["sha256"],
                    "size_bytes": int(js_pin["size_bytes"]),
                    "owner_transfer_id": js_pin.get("owner_transfer_id"),
                    "status": "ready",
                    "reason": None,
                })

    n_migrated = sum(1 for js_item in v_results if js_item["status"] == "migrated")
    n_failed = sum(1 for js_item in v_results if js_item["status"] == "failed")
    n_blocked = len(js_scan["issues"])
    b_partial = bool(apply and n_failed > 0)
    b_success = bool(
        js_scan["valid"] and v_pins and
        (not apply or (n_failed == 0 and n_migrated == len(v_pins))))
    return {
        "schema_version": 1,
        "command": "feedback migrate-pins",
        "apply": bool(apply),
        "valid": bool(js_scan["valid"]),
        "success": b_success,
        "partial": b_partial,
        "endpoint": str_endpoint,
        "project_id": str_project,
        "scope_path": str(path_scope),
        "counts": {
            "pins": len(v_pins),
            "migrated": n_migrated,
            "failed": n_failed,
            "blocked": n_blocked,
            "skipped": len(js_scan["skipped"]),
            "issues": len(js_scan["issues"]),
        },
        "pins": v_results,
        "skipped": js_scan["skipped"],
        "issues": js_scan["issues"],
    }


# ---------------------------------------------------------------------------
# 本地回执查询
# ---------------------------------------------------------------------------

def list_receipts(path_state_dir, *, opt_endpoint: Optional[str] = None,
                  opt_project: Optional[str] = None,
                  opt_transfer_id: Optional[str] = None) -> dict:
    """只读列出本地恢复日志；不联系服务端。"""

    path_state_dir = Path(path_state_dir).expanduser().resolve()
    path_base = path_state_dir / k_state_dir_name
    if not path_base.is_dir():
        return {"receipts": [], "count": 0}
    v_receipts = []
    if opt_endpoint is not None and opt_project is not None:
        str_endpoint = _normalize_endpoint(opt_endpoint)
        str_scope = _scope_sha("feedback", str_endpoint, opt_project)
        v_dirs = [path_base / str_scope]
    else:
        v_dirs = sorted(path for path in path_base.iterdir() if path.is_dir())
    for path_dir in v_dirs:
        if path_dir.is_symlink() or not path_dir.is_dir():
            continue
        path_transfers = path_dir / "transfers"
        if not path_transfers.is_dir():
            continue
        for path_file in sorted(path_transfers.glob("*.json")):
            if path_file.is_symlink():
                continue
            try:
                js = _load_json_file(path_file, k_max_small_file_bytes, "恢复日志")
            except FeedbackError:
                continue
            if not isinstance(js, dict):
                continue
            if opt_transfer_id and js.get("transfer_id") != opt_transfer_id:
                continue
            v_versions = (js.get("evidence") or {}).get("versions") or []
            js_last = v_versions[-1] if v_versions else None
            v_statuses = [js_entry.get("receipt_status")
                          for js_entry in (js.get("episodes") or {}).values()]
            if js_last is None:
                str_batch = "rejected"
            elif all(str_status in k_accepted_statuses for str_status in v_statuses):
                str_batch = "complete"
            else:
                str_batch = "partial"
            v_receipts.append({
                "transfer_id": js.get("transfer_id"),
                "manifest_sha256": js.get("manifest_sha256"),
                "checksums_sha256": js.get("checksums_sha256"),
                "created_at": js.get("manifest_created_at"),
                "received_at": js.get("received_at"),
                "received_by": js.get("received_by"),
                "handed_over_by": js.get("handed_over_by"),
                "endpoint": js.get("endpoint"),
                "project_id": js.get("project_id"),
                "evidence": {
                    "package_id": js_last.get("package_id"),
                    "version": js_last.get("version"),
                    "manifest_digest": js_last.get("manifest_digest"),
                    "receipt_sha256": js_last.get("receipt_sha256"),
                } if js_last else None,
                "batch_status": str_batch,
                "last_error": js.get("last_error"),
                "lineage": js.get("lineage"),
                "episodes": [
                    {"episode_id": str_episode_id,
                     "receipt_status": js_entry.get("receipt_status")}
                    for str_episode_id, js_entry in
                    sorted((js.get("episodes") or {}).items())
                ],
            })
    v_receipts.sort(key=lambda item: (item.get("received_at") or "",
                                      item.get("transfer_id") or ""))
    return {"receipts": v_receipts, "count": len(v_receipts)}


# ---------------------------------------------------------------------------
# CLI
# ---------------------------------------------------------------------------

def _print_report(js_report: dict, b_json: bool) -> None:
    if b_json:
        print(json.dumps(js_report, ensure_ascii=False))
        return
    print(f"线上反馈接收：{js_report.get('batch_status')}")
    print(f"transfer_id: {js_report.get('transfer_id')}")
    print(f"manifest_sha256: {js_report.get('manifest_sha256')}")
    if js_report.get("evidence"):
        js_evidence = js_report["evidence"]
        print(f"evidence: package_id={js_evidence.get('package_id')} "
              f"version={js_evidence.get('version')} "
              f"manifest_digest={js_evidence.get('manifest_digest')}")
    else:
        print("evidence: （未发布）")
    for js_item in js_report.get("items") or []:
        print(f"  - {js_item['episode_id']} [{js_item['delivery_mode']}] "
              f"{js_item['receipt_status']}")
        if js_item.get("raw"):
            js_raw = js_item["raw"]
            print(f"      raw package={js_raw.get('package_id')} "
                  f"v{js_raw.get('version')} path={js_raw.get('package_path')}")
        for js_issue in js_item.get("issues") or []:
            print(f"      [{js_issue['status']}] {js_issue.get('path') or '-'}: "
                  f"{js_issue['reason']}")
    for js_issue in js_report.get("batch_issues") or []:
        print(f"  batch [{js_issue['status']}] {js_issue.get('path') or '-'}: "
              f"{js_issue['reason']}")
    js_lineage = js_report.get("lineage")
    if js_lineage:
        print(f"lineage: {js_lineage.get('status')}"
              + (f" import_id={js_lineage.get('import_id')}"
                 if js_lineage.get("import_id") else ""))
    if js_report.get("retry_required"):
        print("需要重试：证据或发布失败；原始 pin 已保留。")


def _print_receipts(js_report: dict, b_json: bool) -> None:
    if b_json:
        print(json.dumps(js_report, ensure_ascii=False))
        return
    print(f"本地回执：{js_report.get('count', 0)} 条")
    for js_item in js_report.get("receipts") or []:
        print(f"- {js_item.get('transfer_id')}  {js_item.get('received_at')}  "
              f"{js_item.get('batch_status', '')}")
        js_evidence = js_item.get("evidence")
        if js_evidence:
            print(f"    evidence: {js_evidence.get('package_id')} "
                  f"v{js_evidence.get('version')}")
        for js_episode in js_item.get("episodes") or []:
            print(f"    {js_episode['episode_id']}: "
                  f"{js_episode['receipt_status']}")


def cmd_feedback_receive(args) -> int:
    path_input = _require_input_dir(getattr(args, "input", None), "--input")
    str_state_dir = getattr(args, "state_dir", None) or \
        os.environ.get("SP_FEEDBACK_STATE_DIR")
    if not str_state_dir:
        raise FeedbackError("需要 --state-dir 或 SP_FEEDBACK_STATE_DIR", k_exit_cli)
    path_state_dir = Path(str_state_dir).expanduser().resolve()
    if _is_within(path_state_dir, path_input):
        raise FeedbackError("--state-dir 不能在反馈输入目录内", k_exit_cli)
    path_token = _require_token_path(getattr(args, "token_file", None))
    if path_token is not None and _is_within(path_token, path_input):
        raise FeedbackError("--token-file 不能在反馈输入目录内（输入目录只读）",
                            k_exit_cli)
    str_endpoint = getattr(args, "endpoint", None) or os.environ.get("SP_ENDPOINT")
    str_project = getattr(args, "project", None) or os.environ.get("SP_PROJECT")
    try:
        from sp_client.client import StorageClient
        str_endpoint = _normalize_endpoint(str_endpoint or "")
        if not str_project:
            raise FeedbackError("需要 --project 或 SP_PROJECT", k_exit_cli)
        str_token = None
        if path_token is not None:
            str_token = path_token.read_text("utf-8").strip()
        if not str_token:
            str_token = os.environ.get("SP_TOKEN") or os.environ.get("SP_API_TOKEN")
        if not str_token:
            raise FeedbackError(
                "需要专用程序用户会话（--token-file 或 SP_TOKEN）；"
                "旧项目 Token 不能证明项目范围", k_exit_cli)
        client = StorageClient(
            str_endpoint, str_token, str_project=str_project,
            path_state_dir=str(path_state_dir / "sp_client"),
        )
        js_report = receive_feedback(
            path_input, path_state_dir, client=client,
            received_by=getattr(args, "received_by", ""),
            handed_over_by=getattr(args, "handed_over_by", ""),
            register_lineage=not bool(getattr(args, "skip_lineage", False)),
        )
    except FeedbackError:
        raise
    except Exception as exc:
        raise FeedbackError(f"接收失败: {type(exc).__name__}: {exc}",
                            k_exit_invalid) from exc
    _print_report(js_report, bool(getattr(args, "json", False)))
    # 0 只表示整批 complete 且没有请求步骤失败；partial/rejected 仍打印完整 pin 与逐项
    # 状态，但返回 1，避免脚本把“已部分签收”当成完整签收。
    if js_report.get("batch_status") in ("partial", "rejected") or \
            js_report.get("retry_required"):
        return k_exit_invalid
    return k_exit_ok


def cmd_feedback_receipts(args) -> int:
    str_state_dir = getattr(args, "state_dir", None) or \
        os.environ.get("SP_FEEDBACK_STATE_DIR")
    if not str_state_dir:
        raise FeedbackError("需要 --state-dir 或 SP_FEEDBACK_STATE_DIR", k_exit_cli)
    str_endpoint = getattr(args, "endpoint", None)
    str_project = getattr(args, "project", None)
    if bool(str_endpoint) != bool(str_project):
        raise FeedbackError("--endpoint 与 --project 需同时提供（或都不提供）",
                            k_exit_cli)
    js_report = list_receipts(
        str_state_dir,
        opt_endpoint=str_endpoint,
        opt_project=str_project,
        opt_transfer_id=getattr(args, "transfer_id", None),
    )
    _print_receipts(js_report, bool(getattr(args, "json", False)))
    if getattr(args, "transfer_id", None) and not js_report.get("receipts"):
        return k_exit_invalid
    return k_exit_ok


def _print_migration_report(js_report: dict, b_json: bool) -> None:
    if b_json:
        print(json.dumps(js_report, ensure_ascii=False))
        return
    print(f"旧 pin 迁移{'（已应用）' if js_report.get('apply') else '（试运行，不写服务端）'}")
    print(f"endpoint: {js_report.get('endpoint')}")
    print(f"project_id: {js_report.get('project_id')}")
    print(f"scope: {js_report.get('scope_path')}")
    js_counts = js_report.get("counts") or {}
    print(f"pins={js_counts.get('pins', 0)} migrated={js_counts.get('migrated', 0)} "
          f"failed={js_counts.get('failed', 0)} blocked={js_counts.get('blocked', 0)} "
          f"skipped={js_counts.get('skipped', 0)}")
    for js_item in js_report.get("pins") or []:
        str_reason = f" ({js_item['reason']})" if js_item.get("reason") else ""
        print(f"  - {js_item['episode_id']} {js_item['status']}{str_reason}")
        print(f"      package={js_item['package_id']} v{js_item['version']} "
              f"digest={js_item['manifest_digest']} path={js_item['raw_path']}")
        if js_item.get("owner_transfer_id"):
            print(f"      raw_owner_transfer={js_item['owner_transfer_id']}")
    for js_issue in js_report.get("issues") or []:
        print(f"  [{js_issue['status']}] {js_issue.get('episode_id') or '-'}: "
              f"{js_issue['reason']}")
    if not js_report.get("valid"):
        print("本地清点发现结构/歧义/在途问题：整个写阶段未执行，先按问题清单处理。")
    elif not (js_report.get("counts") or {}).get("pins"):
        print("该 scope 没有可迁移的已完成 raw pin；未做任何写入。")
    if js_report.get("partial"):
        print("部分 pin 迁移失败：已成功的 pin 保留；修复后重跑会经服务端幂等重试。")


def cmd_feedback_migrate_pins(args) -> int:
    str_state_dir = getattr(args, "state_dir", None) or \
        os.environ.get("SP_FEEDBACK_STATE_DIR")
    if not str_state_dir:
        raise FeedbackError("需要 --state-dir 或 SP_FEEDBACK_STATE_DIR", k_exit_cli)
    path_state_dir = Path(str_state_dir).expanduser().resolve()
    str_endpoint = getattr(args, "endpoint", None) or os.environ.get("SP_ENDPOINT")
    str_project = getattr(args, "project", None) or os.environ.get("SP_PROJECT")
    if not str_endpoint:
        raise FeedbackError("需要 --endpoint 或 SP_ENDPOINT", k_exit_cli)
    if not str_project:
        raise FeedbackError("需要 --project 或 SP_PROJECT", k_exit_cli)
    b_apply = bool(getattr(args, "apply", False))
    if b_apply:
        path_token = _require_token_path(getattr(args, "token_file", None))
        str_token = None
        if path_token is not None:
            str_token = path_token.read_text("utf-8").strip()
        if not str_token:
            str_token = os.environ.get("SP_TOKEN") or os.environ.get("SP_API_TOKEN")
        if not str_token:
            raise FeedbackError(
                "apply 需要专用程序用户会话（--token-file 或 SP_TOKEN）；"
                "旧项目 Token 不能证明项目范围", k_exit_cli)
        from sp_client.client import StorageClient
        str_endpoint = _normalize_endpoint(str_endpoint)
        # SDK 恢复缓存必须放在旧 state-dir 之外，迁移不向源目录写任何缓存/锁/日志。
        with tempfile.TemporaryDirectory(
                prefix="sp-feedback-migrate-client.") as str_client_state:
            with StorageClient(
                    str_endpoint, str_token, str_project=str_project,
                    path_state_dir=str_client_state) as client:
                js_report = migrate_feedback_pins(
                    path_state_dir, str_endpoint=str_endpoint,
                    str_project=str_project, opt_client=client, apply=True)
    else:
        js_report = migrate_feedback_pins(
            path_state_dir, str_endpoint=str_endpoint,
            str_project=str_project, apply=False)
    _print_migration_report(js_report, bool(getattr(args, "json", False)))
    if not js_report.get("valid") or \
            not (js_report.get("counts") or {}).get("pins"):
        return k_exit_invalid
    if b_apply and (js_report.get("counts") or {}).get("failed"):
        return k_exit_invalid
    return k_exit_ok


__all__ = ["FeedbackError", "cmd_feedback_receive", "cmd_feedback_receipts",
           "cmd_feedback_migrate_pins", "list_receipts",
           "migrate_feedback_pins", "receive_feedback"]
