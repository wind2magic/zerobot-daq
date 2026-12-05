"""训练交付导出 CLI：sp-admin export-training。

- 输出是 docs/training-pipeline-design.md §3-4 的离线交换包：manifest.json、
  snapshot.json、splits.json、instructions.jsonl、payload-index.json、packages/、
  evidence/、checksums.sha256 与 README.txt。
- 输入是经公开 API 冻结到本机的暂存目录：transfer.json、snapshot.json、splits.json、
  instructions.jsonl、manifests/*.json（GET version 原始响应）与 evidence/。
- 须停机：取 STORAGE_ROOT/instance.lock 的同一把 flock，服务运行中拿不到即拒绝
  （退出 2）；只读打开锁文件，不在数据目录里创建或改写文件。
- 只读：只读输入暂存目录与 STORAGE_ROOT/chunks，不打开 RocksDB、不写业务键，不访问
  网络。
- 确定性：不读当前时钟，时间戳取自 transfer.json 与 snapshot.json；清单按路径/ID 稳定
  排序，JSON 按键升序加固定缩进，同一输入两次导出逐字节相同。
- 来源可追溯：payload-index.json 记录每个交付文件的大小、SHA-256、所属包 ID/版本/
  Manifest 条目与依赖的 episode；条目摘要来自 GET version 响应，写入时逐块重算比对，
  缺块或摘要不符即停止（退出 4），不回退到最新版本、不联网补下载。
- 原始 HDF5 只做血缘：只校验来源版本与块可读，不复制到交付目录；训练输入只有 LeRobot
  包与证据文件。
- 退出码：0 成功；2 参数/停机/输入校验；3 输出目录已存在（--force 覆盖）；
  4 来源版本或文件摘要不一致；5 写输出失败。
"""

from __future__ import annotations

import fcntl
import hashlib
import json
import os
import re
import shutil
from datetime import datetime
from pathlib import Path
from typing import Dict, List, Optional, Set, Tuple

from .common import AdminError, kInstanceLockName, resolve_storage_root

k_schema_version = 1

k_transfer_file = "transfer.json"
k_snapshot_file = "snapshot.json"
k_splits_file = "splits.json"
k_instructions_file = "instructions.jsonl"
k_manifest_file = "manifest.json"
k_payload_index_file = "payload-index.json"
k_checksums_file = "checksums.sha256"
k_readme_file = "README.txt"
k_evidence_dir = "evidence"
k_packages_dir = "packages"
k_source_manifests_dir = "manifests"

k_exit_invalid = 2
k_exit_output_exists = 3
k_exit_integrity = 4
k_exit_write = 5

_re_hex32 = re.compile(r"^[0-9a-f]{32}$")
_re_hex64 = re.compile(r"^[0-9a-f]{64}$")
_re_token_id = re.compile(r"^[A-Za-z0-9][A-Za-z0-9._:-]{0,127}$")
_re_timestamp = re.compile(
    r"^\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}(?:\.\d{1,9})?(?:Z|[+-]\d{2}:\d{2})$")
_re_episode_id = re.compile(r"^[^\x00-\x1f\x7f]{1,256}$")
k_split_names = ("train", "val", "test")
# 引擎块大小，与 include/engine/types.h 的 kChunkSize 同源：对象正文按此边界切块，
# 块 ID 是各块自身内容的 SHA-256。只用于判定旧记录缺块映射时是否必然单块；重组顺序
# 由版本记录的 chunks 列表决定，不从常量推断布局。
k_engine_chunk_size = 256 * 1024 * 1024


class ExportTrainingError(AdminError):
    """带退出码的导出错误（2 校验/停机、3 输出已存在、4 摘要/来源、5 写失败）。"""

    def __init__(self, str_message: str, n_exit_code: int = k_exit_invalid) -> None:
        super().__init__(str_message)
        self.n_exit_code = n_exit_code


# ---------------------------------------------------------------------------
# 基础工具：JSON、摘要、路径与字段校验
# ---------------------------------------------------------------------------


def _reject_duplicate_keys(v_pairs):
    """JSON 对象重复键即视为不可信记录（与服务端 parseJsonStrict 同口径）。"""
    map_out = {}
    for str_key, js_value in v_pairs:
        if str_key in map_out:
            raise ValueError("重复键: " + str_key)
        map_out[str_key] = js_value
    return map_out


def _read_json(path_file: Path, str_what: str) -> dict:
    """读取并解析一个 JSON 对象文件，重复键视为不可信记录。

    Args:
        path_file: 待读文件。
        str_what: 出现在错误信息里的对象名，如 "交付记录 transfer.json"。

    Returns:
        解析出的顶层对象。

    Raises:
        ExportTrainingError: 读取失败、非法 JSON、含重复键，或顶层不是对象（退出 2）。
    """

    try:
        str_text = path_file.read_text(encoding="utf-8")
    except OSError as exc:
        raise ExportTrainingError(f"无法读取{str_what} {path_file}: {exc}",
                                  k_exit_invalid) from exc
    try:
        js_value = json.loads(str_text, object_pairs_hook=_reject_duplicate_keys)
    except ValueError as exc:
        raise ExportTrainingError(f"{str_what}不是合法 JSON（{path_file}）: {exc}",
                                  k_exit_invalid) from exc
    if not isinstance(js_value, dict):
        raise ExportTrainingError(f"{str_what}必须是 JSON 对象: {path_file}",
                                  k_exit_invalid)
    return js_value


def _canonical_json(js_value) -> str:
    """与服务端 canonicalJson 同形：对象键升序、紧凑、UTF-8、无多余空白。"""
    return json.dumps(js_value, sort_keys=True, separators=(",", ":"),
                      ensure_ascii=False)


def _pretty_bytes(js_value) -> bytes:
    """输出键升序、两空格缩进的 UTF-8 JSON 字节（末尾带换行）。"""

    return (json.dumps(js_value, indent=2, sort_keys=True, ensure_ascii=False)
            + "\n").encode("utf-8")


def _sha256_bytes(by_data: bytes) -> str:
    """返回字节串的 SHA-256 十六进制摘要。"""

    return hashlib.sha256(by_data).hexdigest()


def _sha256_file(path_file: Path) -> str:
    """按 1 MiB 分块计算文件 SHA-256。"""

    h_hash = hashlib.sha256()
    with path_file.open("rb") as h_in:
        for by_chunk in iter(lambda: h_in.read(1 << 20), b""):
            h_hash.update(by_chunk)
    return h_hash.hexdigest()


def _require_object(js_obj: dict, str_key: str, str_what: str) -> dict:
    """要求字段是 JSON 对象。

    Raises:
        ExportTrainingError: 字段缺失或不是对象（退出 2）。
    """

    js_value = js_obj.get(str_key)
    if not isinstance(js_value, dict):
        raise ExportTrainingError(f"{str_what} 缺少对象字段 {str_key}", k_exit_invalid)
    return js_value


def _require_list(js_obj: dict, str_key: str, str_what: str) -> list:
    """要求字段是 JSON 数组。

    Raises:
        ExportTrainingError: 字段缺失或不是数组（退出 2）。
    """

    js_value = js_obj.get(str_key)
    if not isinstance(js_value, list):
        raise ExportTrainingError(f"{str_what} 缺少数组字段 {str_key}", k_exit_invalid)
    return js_value


def _require_string(js_obj: dict, str_key: str, str_what: str,
                    n_max: int = 256) -> str:
    """要求字段是非空字符串，长度上限 n_max 字节，且不含控制字符。

    Raises:
        ExportTrainingError: 字段缺失、为空、超长或含控制字符（退出 2）。
    """

    js_value = js_obj.get(str_key)
    if not isinstance(js_value, str) or not js_value:
        raise ExportTrainingError(f"{str_what} 缺少非空字符串字段 {str_key}",
                                  k_exit_invalid)
    if len(js_value) > n_max:
        raise ExportTrainingError(f"{str_what} 的 {str_key} 超过 {n_max} 字节",
                                  k_exit_invalid)
    if any(ord(str_char) < 0x20 or ord(str_char) == 0x7f for str_char in js_value):
        raise ExportTrainingError(f"{str_what} 的 {str_key} 含控制字符",
                                  k_exit_invalid)
    return js_value


def _require_uint(js_obj: dict, str_key: str, str_what: str,
                  n_min: int = 0) -> int:
    """要求字段是非负整数（bool 不算整数），且不小于 n_min。

    Raises:
        ExportTrainingError: 字段不是整数或小于 n_min（退出 2）。
    """

    js_value = js_obj.get(str_key)
    if isinstance(js_value, bool) or not isinstance(js_value, int):
        raise ExportTrainingError(f"{str_what} 的 {str_key} 必须是整数",
                                  k_exit_invalid)
    if js_value < n_min:
        raise ExportTrainingError(f"{str_what} 的 {str_key} 必须 >= {n_min}",
                                  k_exit_invalid)
    return js_value


def _require_bool(js_obj: dict, str_key: str, str_what: str,
                  b_default: bool = False) -> bool:
    """要求字段是布尔值；缺失时取 b_default。

    Raises:
        ExportTrainingError: 字段存在但不是布尔值（退出 2）。
    """

    js_value = js_obj.get(str_key, b_default)
    if not isinstance(js_value, bool):
        raise ExportTrainingError(f"{str_what} 的 {str_key} 必须是布尔值",
                                  k_exit_invalid)
    return js_value


def _require_timestamp(js_obj: dict, str_key: str, str_what: str) -> str:
    """要求字段是 RFC 3339 时间戳，并确认能被 fromisoformat 解析。

    Raises:
        ExportTrainingError: 格式或取值不是合法时间戳（退出 2）。
    """

    str_value = _require_string(js_obj, str_key, str_what, n_max=64)
    if not _re_timestamp.fullmatch(str_value):
        raise ExportTrainingError(
            f"{str_what} 的 {str_key} 不是 RFC 3339 时间戳: {str_value}",
            k_exit_invalid)
    str_parse = str_value[:-1] + "+00:00" if str_value.endswith("Z") else str_value
    try:
        datetime.fromisoformat(str_parse)
    except ValueError as exc:
        raise ExportTrainingError(f"{str_what} 的 {str_key} 不是合法时间戳: {exc}",
                                  k_exit_invalid) from exc
    return str_value


def _require_token_id(js_obj: dict, str_key: str, str_what: str) -> str:
    """要求字段是可作 ID 的短令牌（字母数字与 . _ : -，不超过 128 字节）。

    Raises:
        ExportTrainingError: 字段缺失或含非法字符（退出 2）。
    """

    str_value = _require_string(js_obj, str_key, str_what, n_max=128)
    if not _re_token_id.fullmatch(str_value):
        raise ExportTrainingError(
            f"{str_what} 的 {str_key} 只能由字母数字与 . _ : - 组成: {str_value}",
            k_exit_invalid)
    return str_value


def _require_hex(js_obj: dict, str_key: str, str_what: str, n_len: int) -> str:
    """要求字段是 n_len 位十六进制，返回小写形式。

    Raises:
        ExportTrainingError: 字段缺失或长度/字符不符（退出 2）。
    """

    str_value = _require_string(js_obj, str_key, str_what, n_max=n_len)
    str_value = str_value.lower()
    if (n_len == 32 and not _re_hex32.fullmatch(str_value)) or (
            n_len == 64 and not _re_hex64.fullmatch(str_value)):
        raise ExportTrainingError(f"{str_what} 的 {str_key} 不是 {n_len} 位小写十六进制",
                                  k_exit_invalid)
    return str_value


def _require_episode_id(js_obj: dict, str_key: str, str_what: str) -> str:
    """要求字段是 episode ID：可打印、无首尾空白、不超过 256 字节。

    Raises:
        ExportTrainingError: 字段缺失或不符合取值规则（退出 2）。
    """

    str_value = _require_string(js_obj, str_key, str_what, n_max=256)
    if not _re_episode_id.fullmatch(str_value) or str_value != str_value.strip():
        raise ExportTrainingError(f"{str_what} 的 {str_key} 不是合法 episode ID",
                                  k_exit_invalid)
    return str_value


def _normalise_relative_path(str_path: str, str_what: str,
                             b_allow_dir: bool = False) -> str:
    """校验并规范化相对路径；拒绝绝对路径、反斜杠、空段、. 与 ..、控制字符。"""
    if not isinstance(str_path, str) or not str_path:
        raise ExportTrainingError(f"{str_what} 缺少路径字符串", k_exit_invalid)
    if len(str_path) > 1024:
        raise ExportTrainingError(f"{str_what} 路径超过 1024 字节", k_exit_invalid)
    if "\\" in str_path or ":" in str_path:
        raise ExportTrainingError(f"{str_what} 路径含非法字符（反斜杠/冒号）: {str_path}",
                                  k_exit_invalid)
    if any(ord(str_char) < 0x20 or ord(str_char) == 0x7f for str_char in str_path):
        raise ExportTrainingError(f"{str_what} 路径含控制字符: {str_path}",
                                  k_exit_invalid)
    if str_path.startswith("/"):
        raise ExportTrainingError(f"{str_what} 不能是绝对路径: {str_path}",
                                  k_exit_invalid)
    v_parts = str_path.split("/")
    b_dir = v_parts[-1] == ""
    if b_dir:
        v_parts = v_parts[:-1]
        if not b_allow_dir:
            raise ExportTrainingError(f"{str_what} 不能是目录: {str_path}",
                                      k_exit_invalid)
    if not v_parts or any(str_part in ("", ".", "..") for str_part in v_parts):
        raise ExportTrainingError(f"{str_what} 路径含空段或越界: {str_path}",
                                  k_exit_invalid)
    str_norm = "/".join(v_parts)
    return str_norm + "/" if b_dir else str_norm


def _check_unique_paths(v_paths: List[str], str_what: str) -> None:
    """路径唯一且不存在文件/后代前缀冲突（同时写文件与目录会失败）。"""
    set_paths = set()
    for str_path in v_paths:
        if str_path in set_paths:
            raise ExportTrainingError(f"{str_what} 含重复路径: {str_path}",
                                      k_exit_invalid)
        set_paths.add(str_path)
    for str_path in v_paths:
        v_parts = str_path.split("/")
        for n_index in range(1, len(v_parts)):
            str_prefix = "/".join(v_parts[:n_index])
            if str_prefix in set_paths:
                raise ExportTrainingError(
                    f"{str_what} 含文件/后代前缀冲突: {str_prefix} 与 {str_path}",
                    k_exit_invalid)


def _check_manifest_digest(js_manifest: dict, str_expected: str, str_what: str) -> None:
    """校验来源版本的 manifest_digest。

    Args:
        js_manifest: GET version 响应里的 manifest 对象。
        str_expected: 记录中的 manifest_digest（64 位小写十六进制）。
        str_what: 错误信息里的来源标识，如 "pkg v3"。

    Raises:
        ExportTrainingError: entries 结构非法，或实算摘要与声明不符（退出 4）。

    Note:
        manifest_digest = SHA-256(canonicalJson(提交时的 Manifest))。服务端会为每条
        entry 补齐 size/sha256（来自 Blob 元数据），这两个字段不参与摘要；其余字段按
        服务端存储的规范 JSON 原样参与。
    """
    js_norm = {str_key: js_value for str_key, js_value in js_manifest.items()
               if str_key != "entries"}
    v_entries = js_manifest.get("entries")
    if not isinstance(v_entries, list):
        raise ExportTrainingError(f"{str_what} 的 manifest.entries 不是数组",
                                  k_exit_invalid)
    v_norm_entries = []
    for js_entry in v_entries:
        if not isinstance(js_entry, dict):
            raise ExportTrainingError(f"{str_what} 的 manifest 条目不是对象",
                                      k_exit_invalid)
        v_norm_entries.append({
            "path": js_entry.get("path"),
            "role": js_entry.get("role"),
            "blob_id": js_entry.get("blob_id"),
        })
    js_norm["entries"] = v_norm_entries
    str_actual = _sha256_bytes(_canonical_json(js_norm).encode("utf-8"))
    if str_actual != str_expected:
        raise ExportTrainingError(
            f"来源版本清单摘要不符（{str_what}）：记录 {str_expected}，实算 {str_actual}",
            k_exit_integrity)


# ---------------------------------------------------------------------------
# 停机门
# ---------------------------------------------------------------------------


class _StopGate:
    """与服务同一把 flock：拿不到即说明 storage-server 仍在运行。

    - 只读打开 instance.lock（O_RDONLY），不创建、不截断、不写数据目录。
    - 文件缺失或锁被占用一律按退出 2 报错，不做重试。
    """

    def __init__(self, path_root: Path) -> None:
        self.m_path_lock = path_root / kInstanceLockName
        self.m_h_fd: Optional[int] = None

    def acquire(self) -> None:
        """取实例锁；锁文件缺失或被占用时抛 ExportTrainingError（退出 2）。"""

        if not self.m_path_lock.is_file():
            raise ExportTrainingError(
                f"数据目录缺少实例锁 {self.m_path_lock}：无法确认 storage-server 已停止；"
                f"请用 --storage-root 指向真实数据目录", k_exit_invalid)
        try:
            self.m_h_fd = os.open(self.m_path_lock,
                                  os.O_RDONLY | getattr(os, "O_CLOEXEC", 0))
        except OSError as exc:
            raise ExportTrainingError(
                f"无法打开实例锁 {self.m_path_lock}: {exc}", k_exit_invalid) from exc
        try:
            fcntl.flock(self.m_h_fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except OSError as exc:
            os.close(self.m_h_fd)
            self.m_h_fd = None
            raise ExportTrainingError(
                f"实例锁被占用（{self.m_path_lock}）：storage-server 可能仍在运行，"
                f"请先停止服务再导出训练交付包", k_exit_invalid) from exc

    def release(self) -> None:
        if self.m_h_fd is not None:
            fcntl.flock(self.m_h_fd, fcntl.LOCK_UN)
            os.close(self.m_h_fd)
            self.m_h_fd = None

    def __enter__(self) -> "_StopGate":
        self.acquire()
        return self

    def __exit__(self, *_args) -> None:
        self.release()


def _chunk_path(path_root: Path, str_sha: str) -> Path:
    """块文件路径：chunks/<前 2 位>/<次 2 位>/<摘要>.chunk。"""

    return path_root / "chunks" / str_sha[:2] / str_sha[2:4] / (str_sha + ".chunk")


# ---------------------------------------------------------------------------
# 输入：transfer / snapshot / splits / instructions / manifests / evidence
# ---------------------------------------------------------------------------


def _load_transfer(path_input: Path) -> dict:
    """读取并校验 transfer.json。

    Returns:
        transfer 记录；schema_version 必须为 1。

    Raises:
        ExportTrainingError: 文件缺失、字段缺失或取值非法（退出 2）。
    """

    path_file = path_input / k_transfer_file
    if not path_file.is_file():
        raise ExportTrainingError(f"缺少交付记录: {path_file}", k_exit_invalid)
    js = _read_json(path_file, "交付记录 transfer.json")
    if js.get("schema_version") != k_schema_version:
        raise ExportTrainingError("transfer.json 的 schema_version 必须为 1",
                                  k_exit_invalid)
    _require_token_id(js, "transfer_id", "transfer.json")
    _require_string(js, "created_by", "transfer.json")
    _require_timestamp(js, "created_at", "transfer.json")
    if js.get("media_id") is not None:
        _require_string(js, "media_id", "transfer.json")
    _require_bool(js, "raw_hdf5_included", "transfer.json", b_default=False)
    return js


def _load_snapshot(path_input: Path) -> Tuple[dict, str, Dict[str, dict]]:
    """读取并校验 snapshot.json，建立 episode 索引。

    Returns:
        (快照对象, snapshot_id, episode_id 到单条 episode 的映射)。

    Raises:
        ExportTrainingError: schema 版本不符、episode 重复，或 evidence_file 越界
            （退出 2）。
    """

    path_file = path_input / k_snapshot_file
    if not path_file.is_file():
        raise ExportTrainingError(f"缺少快照: {path_file}", k_exit_invalid)
    js = _read_json(path_file, "快照 snapshot.json")
    if js.get("schema_version") != k_schema_version:
        raise ExportTrainingError("snapshot.json 的 schema_version 必须为 1",
                                  k_exit_invalid)
    str_snapshot_id = _require_token_id(js, "snapshot_id", "snapshot.json")
    _require_timestamp(js, "created_at", "snapshot.json")
    _require_string(js, "created_by", "snapshot.json")

    map_episodes: Dict[str, dict] = {}
    for js_episode in _require_list(js, "episodes", "snapshot.json"):
        if not isinstance(js_episode, dict):
            raise ExportTrainingError("snapshot.json 的 episodes 条目必须是对象",
                                      k_exit_invalid)
        str_episode_id = _require_episode_id(js_episode, "episode_id",
                                             "snapshot.json 的 episode")
        if str_episode_id in map_episodes:
            raise ExportTrainingError(f"snapshot.json 含重复 episode: {str_episode_id}",
                                      k_exit_invalid)
        str_batch = _require_string(js_episode, "collection_batch_id",
                                    f"episode {str_episode_id}", n_max=128)
        str_source = _require_string(js_episode, "source_group_id",
                                     f"episode {str_episode_id}", n_max=128)
        str_evidence = _normalise_relative_path(
            js_episode.get("evidence_file", ""),
            f"episode {str_episode_id} 的 evidence_file")
        if not str_evidence.startswith(k_evidence_dir + "/"):
            raise ExportTrainingError(
                f"episode {str_episode_id} 的 evidence_file 必须位于 "
                f"{k_evidence_dir}/: {str_evidence}", k_exit_invalid)
        map_episodes[str_episode_id] = {
            "episode_id": str_episode_id,
            "collection_batch_id": str_batch,
            "source_group_id": str_source,
            "evidence_file": str_evidence,
            "evidence_sha256": js_episode.get("evidence_sha256"),
        }
    return js, str_snapshot_id, map_episodes


def _load_splits(path_input: Path, str_snapshot_id: str,
                 map_episodes: Dict[str, dict]) -> Tuple[dict, Dict[str, str]]:
    """读取并校验 splits.json，映射每个 episode 所属集合。

    Args:
        path_input: 输入暂存目录。
        str_snapshot_id: snapshot.json 的 ID，用于一致性核对。
        map_episodes: snapshot 里登记的 episode 映射。

    Returns:
        (splits 对象, batch_id 到集合名的映射)。

    Raises:
        ExportTrainingError: 成员与 snapshot 不一致、批次跨集合，或 batch_assignment
            与实际分配冲突（退出 2）。
    """

    path_file = path_input / k_splits_file
    if not path_file.is_file():
        raise ExportTrainingError(f"缺少划分文件: {path_file}", k_exit_invalid)
    js = _read_json(path_file, "划分 splits.json")
    if js.get("schema_version") != k_schema_version:
        raise ExportTrainingError("splits.json 的 schema_version 必须为 1",
                                  k_exit_invalid)
    if "snapshot_id" in js and js["snapshot_id"] not in (None, str_snapshot_id):
        raise ExportTrainingError(
            f"splits.json 的 snapshot_id 与 snapshot.json 不一致: {js['snapshot_id']}",
            k_exit_invalid)

    map_member: Dict[str, str] = {}
    for str_split in k_split_names:
        v_members = js.get(str_split)
        if not isinstance(v_members, list):
            raise ExportTrainingError(f"splits.json 缺少数组字段 {str_split}",
                                      k_exit_invalid)
        v_seen = set()
        for js_member in v_members:
            if not isinstance(js_member, str) or js_member not in map_episodes:
                raise ExportTrainingError(
                    f"splits.json 的 {str_split} 含未知 episode: {js_member!r}",
                    k_exit_invalid)
            if js_member in v_seen:
                raise ExportTrainingError(
                    f"splits.json 的 {str_split} 含重复 episode: {js_member}",
                    k_exit_invalid)
            if js_member in map_member:
                raise ExportTrainingError(
                    f"episode 同时出现在 {map_member[js_member]} 与 {str_split}: "
                    f"{js_member}", k_exit_invalid)
            v_seen.add(js_member)
            map_member[js_member] = str_split

    if set(map_member) != set(map_episodes):
        raise ExportTrainingError(
            "splits.json 的成员与 snapshot.json 的 episodes 不一致："
            f"缺少 {sorted(set(map_episodes) - set(map_member))}，"
            f"多出 {sorted(set(map_member) - set(map_episodes))}", k_exit_invalid)

    # 批次隔离：同一 collection_batch_id 只能落在一个集合；batch_assignment 若给出，
    # 必须与逐 episode 的分配一致。
    map_batch_split: Dict[str, str] = {}
    for str_episode_id, js_episode in map_episodes.items():
        str_batch = js_episode["collection_batch_id"]
        str_split = map_member[str_episode_id]
        if str_batch in map_batch_split and map_batch_split[str_batch] != str_split:
            raise ExportTrainingError(
                f"采集批次跨集合: {str_batch} 同时映射到 "
                f"{map_batch_split[str_batch]} 与 {str_split}", k_exit_invalid)
        map_batch_split[str_batch] = str_split

    js_batch_assignment = js.get("batch_assignment")
    if js_batch_assignment is not None:
        if not isinstance(js_batch_assignment, dict):
            raise ExportTrainingError("splits.json 的 batch_assignment 必须是对象",
                                      k_exit_invalid)
        for str_batch, str_split in js_batch_assignment.items():
            if str_split not in k_split_names:
                raise ExportTrainingError(
                    f"batch_assignment 的目标集合非法: {str_batch} -> {str_split}",
                    k_exit_invalid)
            if map_batch_split.get(str_batch) != str_split:
                raise ExportTrainingError(
                    f"batch_assignment 与 episode 实际分配不一致: "
                    f"{str_batch} -> {str_split}", k_exit_invalid)
        for str_batch in map_batch_split:
            if str_batch not in js_batch_assignment:
                raise ExportTrainingError(
                    f"batch_assignment 缺少采集批次: {str_batch}", k_exit_invalid)
    return js, map_batch_split


def _collect_evidence_refs(js_value, v_out: List[str]) -> None:
    """递归收集记录里以 evidence/ 开头的字符串引用。"""
    if isinstance(js_value, str):
        if js_value.startswith(k_evidence_dir + "/"):
            v_out.append(js_value)
    elif isinstance(js_value, dict):
        for js_item in js_value.values():
            _collect_evidence_refs(js_item, v_out)
    elif isinstance(js_value, list):
        for js_item in js_value:
            _collect_evidence_refs(js_item, v_out)


def _load_instructions(path_input: Path) -> Tuple[dict, bytes]:
    """读取 instructions.jsonl，逐行校验并生成规范字节。

    Returns:
        (instruction_id 到行的映射, 按 instruction_id 排序后的规范 JSONL 字节)。

    Raises:
        ExportTrainingError: 行非法 JSON、重复 instruction_id 或字段缺失（退出 2）。
    """

    path_file = path_input / k_instructions_file
    if not path_file.is_file():
        raise ExportTrainingError(f"缺少指令文件: {path_file}", k_exit_invalid)
    try:
        v_lines = path_file.read_text(encoding="utf-8").splitlines()
    except OSError as exc:
        raise ExportTrainingError(f"无法读取 instructions.jsonl: {exc}",
                                  k_exit_invalid) from exc
    map_instructions: Dict[str, dict] = {}
    for n_line, str_line in enumerate(v_lines, 1):
        if not str_line.strip():
            continue
        try:
            js_line = json.loads(str_line, object_pairs_hook=_reject_duplicate_keys)
        except ValueError as exc:
            raise ExportTrainingError(
                f"instructions.jsonl 第 {n_line} 行不是合法 JSON: {exc}",
                k_exit_invalid) from exc
        if not isinstance(js_line, dict):
            raise ExportTrainingError(
                f"instructions.jsonl 第 {n_line} 行必须是 JSON 对象", k_exit_invalid)
        str_instruction_id = _require_string(js_line, "instruction_id",
                                             f"instructions.jsonl 第 {n_line} 行",
                                             n_max=128)
        if str_instruction_id in map_instructions:
            raise ExportTrainingError(
                f"instructions.jsonl 含重复 instruction_id: {str_instruction_id}",
                k_exit_invalid)
        for str_field in ("original", "english", "source", "verified_by"):
            _require_string(js_line, str_field, f"instruction {str_instruction_id}")
        _require_timestamp(js_line, "verified_at", f"instruction {str_instruction_id}")
        map_instructions[str_instruction_id] = js_line
    v_sorted = sorted(map_instructions.values(), key=lambda js: js["instruction_id"])
    by_data = ("\n".join(_canonical_json(js_line) for js_line in v_sorted)
               + ("\n" if v_sorted else "")).encode("utf-8")
    return map_instructions, by_data


def _load_source_versions(path_input: Path) -> Dict[Tuple[str, int], dict]:
    """读取 manifests/ 下的来源版本记录，按 (package_id, version) 索引。

    Returns:
        版本记录映射；manifests/ 不存在时返回空字典。

    Raises:
        ExportTrainingError: 记录结构非法、状态不是 PUBLISHED，或清单摘要不符。
    """

    path_dir = path_input / k_source_manifests_dir
    if not path_dir.is_dir():
        return {}
    v_files = sorted(path_dir.glob("*.json"), key=lambda p: p.name)
    map_out: Dict[Tuple[str, int], dict] = {}
    for path_file in v_files:
        js = _read_json(path_file, "来源版本记录")
        str_pkg = _require_hex(js, "package_id", f"来源版本 {path_file.name}", 32)
        n_ver = _require_uint(js, "version", f"来源版本 {path_file.name}", n_min=1)
        if js.get("state") != "PUBLISHED":
            raise ExportTrainingError(
                f"来源版本不是 PUBLISHED（{str_pkg} v{n_ver}）: {js.get('state')!r}",
                k_exit_integrity)
        str_digest = _require_hex(js, "manifest_digest",
                                  f"来源版本 {str_pkg} v{n_ver}", 64)
        js_manifest = _require_object(js, "manifest", f"来源版本 {str_pkg} v{n_ver}")
        _require_object(js_manifest, "metadata", f"来源版本 {str_pkg} v{n_ver}")
        v_raw_entries = _require_list(js_manifest, "entries",
                                      f"来源版本 {str_pkg} v{n_ver}")

        v_entries = []
        for js_raw_entry in v_raw_entries:
            if not isinstance(js_raw_entry, dict):
                raise ExportTrainingError(
                    f"来源版本 {str_pkg} v{n_ver} 的 Manifest 条目不是对象",
                    k_exit_invalid)
            str_what = (f"来源版本 {str_pkg} v{n_ver} 的条目 "
                        f"{js_raw_entry.get('path')!r}")
            str_path = _normalise_relative_path(js_raw_entry.get("path", ""),
                                                f"来源版本 {str_pkg} v{n_ver} 的条目路径")
            str_role = js_raw_entry.get("role")
            if str_role not in ("raw", "annotation", "auxiliary"):
                raise ExportTrainingError(
                    f"来源版本 {str_pkg} v{n_ver} 的条目 role 非法: {str_role!r}",
                    k_exit_invalid)
            str_blob = _require_hex(js_raw_entry, "blob_id",
                                    f"来源版本 {str_pkg} v{n_ver} 的条目 {str_path}", 32)
            str_sha = _require_hex(js_raw_entry, "sha256",
                                   f"来源版本 {str_pkg} v{n_ver} 的条目 {str_path}", 64)
            n_size = _require_uint(js_raw_entry, "size",
                                   f"来源版本 {str_pkg} v{n_ver} 的条目 {str_path}")
            js_entry = {"path": str_path, "role": str_role,
                        "blob_id": str_blob,
                        "sha256": str_sha, "size": n_size}
            # 有序块映射随版本响应一并冻结（见 docs/api.md 的版本 GET）；缺字段的遗留
            # 记录保留无映射状态，由 _chunk_plan 判断是否必然单块。
            opt_chunks = _normalise_entry_chunks(
                {**js_raw_entry, "sha256": str_sha, "size": n_size}, str_what)
            if opt_chunks is not None:
                js_entry["chunks"] = opt_chunks
            v_entries.append(js_entry)
        _check_unique_paths([js_entry["path"] for js_entry in v_entries],
                            f"来源版本 {str_pkg} v{n_ver} 的 Manifest")
        _check_manifest_digest(js_manifest, str_digest, f"{str_pkg} v{n_ver}")

        key = (str_pkg, n_ver)
        if key in map_out:
            raise ExportTrainingError(f"重复的来源版本记录: {str_pkg} v{n_ver}",
                                      k_exit_invalid)
        map_out[key] = {
            "package_id": str_pkg,
            "version": n_ver,
            "manifest_digest": str_digest,
            "entries": v_entries,
            "by_path": {js_entry["path"]: js_entry for js_entry in v_entries},
        }
    return map_out


def _resolve_evidence_path(path_input: Path, str_rel: str,
                           str_what: str) -> Path:
    """把证据相对路径校验后解析成输入目录下的文件路径。

    Raises:
        ExportTrainingError: 路径不在 evidence/ 下，或文件不存在（退出 2）。
    """

    str_norm = _normalise_relative_path(str_rel, str_what)
    if not str_norm.startswith(k_evidence_dir + "/"):
        raise ExportTrainingError(
            f"{str_what} 必须位于 {k_evidence_dir}/: {str_norm}", k_exit_invalid)
    path_file = path_input / str_norm
    if not path_file.is_file():
        raise ExportTrainingError(f"{str_what} 指向的证据文件不存在: {path_file}",
                                  k_exit_invalid)
    return path_file


def _require_version_record(map_versions: Dict[Tuple[str, int], dict],
                            str_pkg: str, n_ver: int, str_what: str) -> dict:
    """取来源版本记录。

    Raises:
        ExportTrainingError: 记录不在 manifests/ 中（退出 4）。
    """

    js_record = map_versions.get((str_pkg, n_ver))
    if js_record is None:
        raise ExportTrainingError(
            f"{str_what} 引用的来源版本不在 manifests/ 中: {str_pkg} v{n_ver}",
            k_exit_integrity)
    return js_record


def _normalise_entry_chunks(js_entry: dict, str_what: str) -> Optional[List[dict]]:
    """把版本记录里的有序块映射规范化。

    Returns:
        块列表，每项 {chunk_id, length}；字段缺失时返回 None（遗留记录）。

    Raises:
        ExportTrainingError: 块结构非法、块长度和与条目大小不符，或含空尾块。
    """

    if "chunks" not in js_entry:
        return None
    v_raw = js_entry["chunks"]
    if not isinstance(v_raw, list):
        raise ExportTrainingError(f"{str_what} 的 chunks 不是数组", k_exit_invalid)
    v_out: List[dict] = []
    for js_chunk in v_raw:
        if not isinstance(js_chunk, dict):
            raise ExportTrainingError(f"{str_what} 的 chunks 条目不是对象",
                                      k_exit_invalid)
        str_chunk_id = _require_hex(js_chunk, "chunk_id", f"{str_what} 的块", 64)
        n_length = _require_uint(js_chunk, "length", f"{str_what} 的块")
        v_out.append({"chunk_id": str_chunk_id, "length": n_length})
    n_total = sum(js_chunk["length"] for js_chunk in v_out)
    if n_total != js_entry["size"]:
        raise ExportTrainingError(
            f"{str_what} 的块长度之和 {n_total} 与条目大小 {js_entry['size']} 不符",
            k_exit_integrity)
    if v_out and v_out[-1]["length"] == 0 and len(v_out) > 1:
        raise ExportTrainingError(f"{str_what} 的块映射含空尾块", k_exit_integrity)
    return v_out


def _chunk_plan(js_entry: dict, str_what: str) -> List[dict]:
    """由条目算出按序复制的块列表。

    Args:
        js_entry: 来源版本的一条 Manifest 条目，含 sha256、size 与可选 chunks。
        str_what: 错误信息里的条目标识。

    Returns:
        有序块列表，每项 {chunk_id, length}；空文件返回空列表。

    Raises:
        ExportTrainingError: 跨块 Blob 缺少有序块映射（退出 4）。

    Note:
        顺序与切分边界只能来自版本记录的 chunks：块 ID 是各块自身内容的 SHA-256，仅凭
        整文件摘要无法反推块名。遗留记录没有该字段时，只有整文件必然单块（空文件，或
        不大于引擎块大小）才能按"块 ID == 整文件摘要"成立。跨块 Blob 必须明确失败并
        给出契约原因，不能报成块缺失，以免被误判为历史数据已回收。
    """
    opt_chunks = _normalise_entry_chunks(js_entry, str_what)
    if opt_chunks is not None:
        return opt_chunks
    n_size = int(js_entry["size"])
    if n_size == 0:
        return []
    if n_size <= k_engine_chunk_size:
        return [{"chunk_id": js_entry["sha256"], "length": n_size}]
    raise ExportTrainingError(
        f"{str_what} 是跨块 Blob（{n_size} 字节），但来源版本记录缺少有序块映射 "
        f"(entries[].chunks)：块 ID 是各块内容的摘要，无法由整文件摘要反推，"
        f"停机只读导出也就无法按序重组。请用包含 chunks 字段的版本响应"
        f"（GET /v1/packages/{{package_id}}/versions/{{version}}）重新冻结暂存目录",
        k_exit_integrity)


def _require_chunk_available(path_root: Path, js_entry: dict, str_what: str) -> None:
    """血缘只读校验：每个块都在本地 ChunkStore，且实际长度与块映射一致。"""
    for js_chunk in _chunk_plan(js_entry, str_what):
        path_chunk = _chunk_path(path_root, js_chunk["chunk_id"])
        if not path_chunk.is_file():
            raise ExportTrainingError(
                f"{str_what} 的块缺失（历史版本不可读或已被回收）: "
                f"{js_chunk['chunk_id']} ({path_chunk})", k_exit_integrity)
        n_size = path_chunk.stat().st_size
        if n_size != js_chunk["length"]:
            raise ExportTrainingError(
                f"{str_what} 的块大小不符: {js_chunk['chunk_id']} "
                f"({n_size} != {js_chunk['length']})", k_exit_integrity)


def _load_evidence(path_input: Path, path_root: Path,
                   map_episodes: Dict[str, dict],
                   map_versions: Dict[Tuple[str, int], dict],
                   map_instructions: Dict[str, dict]) -> dict:
    """读取逐 episode 证据，校验引用闭包与来源版本。

    Args:
        path_input: 输入暂存目录。
        path_root: STORAGE_ROOT，用于只读校验块存在。
        map_episodes: snapshot 登记的 episode 映射。
        map_versions: manifests/ 里的来源版本记录。
        map_instructions: instructions.jsonl 的行。

    Returns:
        含 evidence、refs、package_roots、package_episodes 的上下文映射。

    Raises:
        ExportTrainingError: 证据字段、引用闭包、批次隔离或来源版本不一致。
    """
    if not (path_input / k_evidence_dir).is_dir():
        raise ExportTrainingError(
            f"缺少证据目录: {path_input / k_evidence_dir}", k_exit_invalid)
    map_evidence: Dict[str, dict] = {}
    map_refs: Dict[str, Set[str]] = {}
    map_instruction_episodes: Dict[str, Set[str]] = {}
    map_package_roots: Dict[Tuple[str, int], str] = {}
    map_pkg_episodes: Dict[Tuple[str, int], Set[str]] = {}
    map_root_package: Dict[str, Tuple[str, int]] = {}

    def _add_ref(str_rel: str, str_episode_id: str) -> None:
        str_norm = _normalise_relative_path(str_rel, "证据引用")
        if not str_norm.startswith(k_evidence_dir + "/"):
            raise ExportTrainingError(
                f"证据引用必须位于 {k_evidence_dir}/: {str_norm}", k_exit_invalid)
        if not (path_input / str_norm).is_file():
            raise ExportTrainingError(f"证据引用的文件不存在: {str_norm}",
                                      k_exit_invalid)
        map_refs.setdefault(str_norm, set()).add(str_episode_id)

    for str_episode_id in sorted(map_episodes):
        js_episode = map_episodes[str_episode_id]
        path_evidence = path_input / js_episode["evidence_file"]
        if not path_evidence.is_file():
            raise ExportTrainingError(
                f"episode {str_episode_id} 的 evidence_file 不存在: "
                f"{path_evidence}", k_exit_invalid)
        if js_episode.get("evidence_sha256") and js_episode["evidence_sha256"] != _sha256_file(path_evidence):
            raise ExportTrainingError(f"episode {str_episode_id} 的冻结证据摘要不符", k_exit_integrity)
        js = _read_json(path_evidence, f"episode {str_episode_id} 的证据")
        if js.get("schema_version") != k_schema_version:
            raise ExportTrainingError(
                f"episode {str_episode_id} 证据的 schema_version 必须为 1",
                k_exit_invalid)
        if js.get("episode_id") != str_episode_id:
            raise ExportTrainingError(
                f"证据的 episode_id 与快照不一致: {js.get('episode_id')!r} != "
                f"{str_episode_id}", k_exit_invalid)
        if js.get("collection_batch_id") != js_episode["collection_batch_id"]:
            raise ExportTrainingError(
                f"episode {str_episode_id} 的采集批次与快照不一致",
                k_exit_invalid)
        if js.get("source_group_id") != js_episode["source_group_id"]:
            raise ExportTrainingError(
                f"episode {str_episode_id} 的来源组与快照不一致",
                k_exit_invalid)
        str_instruction_id = _require_string(js, "instruction_id",
                                             f"episode {str_episode_id} 证据",
                                             n_max=128)
        if str_instruction_id not in map_instructions:
            raise ExportTrainingError(
                f"episode {str_episode_id} 引用未知 instruction_id: "
                f"{str_instruction_id}", k_exit_invalid)
        map_instruction_episodes.setdefault(str_instruction_id, set()).add(
            str_episode_id)

        js_lerobot = _require_object(js, "lerobot", f"episode {str_episode_id} 证据")
        str_pkg = _require_hex(js_lerobot, "package_id",
                               f"episode {str_episode_id} 的 lerobot", 32)
        n_ver = _require_uint(js_lerobot, "version",
                              f"episode {str_episode_id} 的 lerobot", n_min=1)
        js_record = _require_version_record(
            map_versions, str_pkg, n_ver, f"episode {str_episode_id} 的 lerobot")
        if js_lerobot.get("manifest_digest"):
            if str(js_lerobot["manifest_digest"]).lower() != js_record["manifest_digest"]:
                raise ExportTrainingError(
                    f"episode {str_episode_id} 的 lerobot.manifest_digest 与来源版本"
                    f"记录不一致", k_exit_integrity)
        _require_uint(js_lerobot, "episode_index",
                      f"episode {str_episode_id} 的 lerobot")
        str_root = _normalise_relative_path(js_lerobot.get("payload_root", ""),
                                            f"episode {str_episode_id} 的 payload_root",
                                            b_allow_dir=True)
        if not str_root.endswith("/") or not str_root.startswith(k_packages_dir + "/") \
                or str_root == k_packages_dir + "/":
            raise ExportTrainingError(
                f"episode {str_episode_id} 的 payload_root 必须是 "
                f"{k_packages_dir}/<name>/: {str_root}", k_exit_invalid)
        key_pkg = (str_pkg, n_ver)
        if key_pkg in map_package_roots and map_package_roots[key_pkg] != str_root:
            raise ExportTrainingError(
                f"同一来源版本使用了不同 payload_root: {str_pkg} v{n_ver}",
                k_exit_invalid)
        if str_root in map_root_package and map_root_package[str_root] != key_pkg:
            raise ExportTrainingError(
                f"payload_root 被多个来源版本复用: {str_root}", k_exit_invalid)
        map_package_roots[key_pkg] = str_root
        map_root_package[str_root] = key_pkg
        map_pkg_episodes.setdefault(key_pkg, set()).add(str_episode_id)

        v_roots = sorted(map_package_roots.values())
        for n_index in range(1, len(v_roots)):
            if v_roots[n_index].startswith(v_roots[n_index - 1]):
                raise ExportTrainingError(
                    f"payload_root 不能互相嵌套: {v_roots[n_index - 1]} 与 "
                    f"{v_roots[n_index]}", k_exit_invalid)

        js_raw = js.get("raw")
        if js_raw is not None:
            if not isinstance(js_raw, dict):
                raise ExportTrainingError(
                    f"episode {str_episode_id} 的 raw 必须是对象", k_exit_invalid)
            str_raw_pkg = _require_hex(js_raw, "package_id",
                                       f"episode {str_episode_id} 的 raw", 32)
            n_raw_ver = _require_uint(js_raw, "version",
                                      f"episode {str_episode_id} 的 raw", n_min=1)
            js_raw_record = _require_version_record(
                map_versions, str_raw_pkg, n_raw_ver,
                f"episode {str_episode_id} 的 raw")
            str_hdf5_path = _normalise_relative_path(
                js_raw.get("hdf5_path", ""),
                f"episode {str_episode_id} 的 raw.hdf5_path")
            str_hdf5_sha = _require_hex(js_raw, "hdf5_sha256",
                                        f"episode {str_episode_id} 的 raw", 64)
            js_hdf5_entry = js_raw_record["by_path"].get(str_hdf5_path)
            if js_hdf5_entry is None:
                raise ExportTrainingError(
                    f"原始版本 Manifest 不含 {str_hdf5_path}: {str_raw_pkg} "
                    f"v{n_raw_ver}", k_exit_integrity)
            if js_hdf5_entry["sha256"] != str_hdf5_sha:
                raise ExportTrainingError(
                    f"原始 HDF5 摘要与版本 Manifest 不符: {str_hdf5_path}",
                    k_exit_integrity)
            _require_chunk_available(
                path_root, js_hdf5_entry, f"episode {str_episode_id} 的原始 HDF5")

        js_annotation = js.get("annotation")
        if js_annotation is not None:
            if not isinstance(js_annotation, dict):
                raise ExportTrainingError(
                    f"episode {str_episode_id} 的 annotation 必须是对象",
                    k_exit_invalid)
            str_annotation_rel = _normalise_relative_path(
                js_annotation.get("file", ""),
                f"episode {str_episode_id} 的 annotation.file")
            path_annotation = _resolve_evidence_path(
                path_input, str_annotation_rel,
                f"episode {str_episode_id} 的 annotation.file")
            str_digest = _require_hex(js_annotation, "digest",
                                      f"episode {str_episode_id} 的 annotation", 64)
            if _sha256_file(path_annotation) != str_digest:
                raise ExportTrainingError(
                    f"episode {str_episode_id} 的标注文件摘要不符: "
                    f"{str_annotation_rel}", k_exit_integrity)
            _add_ref(str_annotation_rel, str_episode_id)
            if js_annotation.get("package_version"):
                str_ann_pkg = js_annotation.get("package_id") or str_pkg
                str_ann_pkg = str(str_ann_pkg).lower()
                n_ann_ver = _require_uint(js_annotation, "package_version",
                                          f"episode {str_episode_id} 的 annotation",
                                          n_min=1)
                js_ann_record = _require_version_record(
                    map_versions, str_ann_pkg, n_ann_ver,
                    f"episode {str_episode_id} 的 annotation")
                if not any(js_entry.get("role") == "annotation" and
                           js_entry.get("sha256") == str_digest
                           for js_entry in js_ann_record["entries"]):
                    raise ExportTrainingError(
                        f"episode {str_episode_id} 的标注摘要不在来源版本 "
                        f"{str_ann_pkg} v{n_ann_ver} 的 Manifest 中", k_exit_integrity)

        js_qc = js.get("qc")
        if js_qc is not None:
            if not isinstance(js_qc, dict):
                raise ExportTrainingError(
                    f"episode {str_episode_id} 的 qc 必须是对象", k_exit_invalid)
            if js_qc.get("report_file"):
                str_qc_rel = _normalise_relative_path(
                    js_qc["report_file"],
                    f"episode {str_episode_id} 的 qc.report_file")
                path_qc = _resolve_evidence_path(
                    path_input, str_qc_rel,
                    f"episode {str_episode_id} 的 qc.report_file")
                _add_ref(str_qc_rel, str_episode_id)
                if js_qc.get("report_sha256"):
                    str_qc_sha = _require_hex(js_qc, "report_sha256",
                                              f"episode {str_episode_id} 的 qc", 64)
                    if _sha256_file(path_qc) != str_qc_sha:
                        raise ExportTrainingError(
                            f"episode {str_episode_id} 的 QC 报告摘要不符: "
                            f"{str_qc_rel}", k_exit_integrity)
            if js_qc.get("package_id") and js_qc.get("version"):
                str_qc_pkg = _require_hex(js_qc, "package_id",
                                          f"episode {str_episode_id} 的 qc", 32)
                n_qc_ver = _require_uint(js_qc, "version",
                                         f"episode {str_episode_id} 的 qc", n_min=1)
                _require_version_record(map_versions, str_qc_pkg, n_qc_ver,
                                        f"episode {str_episode_id} 的 qc")

        js_review = js.get("review")
        if js_review is not None:
            if not isinstance(js_review, dict):
                raise ExportTrainingError(
                    f"episode {str_episode_id} 的 review 必须是对象", k_exit_invalid)
            if js_review.get("qc_package_id") and js_review.get("qc_version"):
                str_rev_pkg = _require_hex(js_review, "qc_package_id",
                                           f"episode {str_episode_id} 的 review", 32)
                n_rev_ver = _require_uint(js_review, "qc_version",
                                          f"episode {str_episode_id} 的 review", n_min=1)
                _require_version_record(map_versions, str_rev_pkg, n_rev_ver,
                                        f"episode {str_episode_id} 的 review")

        js_control = js.get("control")
        if isinstance(js_control, dict) and js_control.get("evidence_file"):
            _add_ref(js_control["evidence_file"], str_episode_id)
        js_replay = js.get("replay")
        if isinstance(js_replay, dict) and js_replay.get("evidence_file"):
            _add_ref(js_replay["evidence_file"], str_episode_id)
        v_source_records = js.get("source_record_files") or []
        if not isinstance(v_source_records, list):
            raise ExportTrainingError(
                f"episode {str_episode_id} 的 source_record_files 必须是数组",
                k_exit_invalid)
        for js_source in v_source_records:
            if not isinstance(js_source, str):
                raise ExportTrainingError(
                    f"episode {str_episode_id} 的 source_record_files 含非字符串",
                    k_exit_invalid)
            _add_ref(js_source, str_episode_id)

        v_refs: List[str] = []
        _collect_evidence_refs(js, v_refs)
        for str_ref in v_refs:
            _add_ref(str_ref, str_episode_id)
        map_evidence[str_episode_id] = js
        _add_ref(js_episode["evidence_file"], str_episode_id)

    # instructions.jsonl 自身的证据引用，归属到使用该 instruction 的 episode。
    for str_instruction_id, js_line in map_instructions.items():
        v_refs = []
        _collect_evidence_refs(js_line, v_refs)
        for str_ref in v_refs:
            for str_episode_id in map_instruction_episodes.get(
                    str_instruction_id, set()):
                _add_ref(str_ref, str_episode_id)

    if not map_episodes and map_instructions:
        raise ExportTrainingError(
            "空快照不得携带未登记的 instructions.jsonl 行", k_exit_invalid)

    # evidence/ 下不允许有未登记文件（根目录不能夹带未登记的训练输入）。
    v_untracked = []
    for path_file in sorted((path_input / k_evidence_dir).rglob("*")):
        if not path_file.is_file():
            continue
        str_rel = path_file.relative_to(path_input).as_posix()
        if str_rel not in map_refs:
            v_untracked.append(str_rel)
    if v_untracked:
        raise ExportTrainingError(
            f"{k_evidence_dir}/ 下存在未被任何 episode 引用的文件: "
            + ", ".join(v_untracked[:5]), k_exit_invalid)

    return {
        "evidence": map_evidence,
        "refs": map_refs,
        "package_roots": map_package_roots,
        "package_episodes": map_pkg_episodes,
    }


# ---------------------------------------------------------------------------
# 输出：复制、清单与校验和
# ---------------------------------------------------------------------------


def _copy_chunk_verified(path_root: Path, js_entry: dict, path_dst: Path,
                         str_what: str) -> Tuple[int, str]:
    """按块映射顺序重组条目正文，逐块核摘要，最后复核整文件大小与摘要。

    Args:
        path_root: STORAGE_ROOT，块文件只读来源。
        js_entry: 来源版本的一条 Manifest 条目。
        path_dst: 输出文件路径；校验失败时删除。
        str_what: 错误信息里的条目标识。

    Returns:
        (重组后的字节数, 整文件 SHA-256)。

    Raises:
        ExportTrainingError: 块缺失、块长度或摘要不符、整文件不一致（退出 4），写失败。

    Note:
        逐块校验抓的是某个块被替换或截断；整文件复核抓的是块序或块集合被拼错。两层都
        通过才声明交付文件与来源版本逐字节一致。
    """
    str_sha = js_entry["sha256"]
    n_size = int(js_entry["size"])
    h_file = hashlib.sha256()
    n_total = 0
    try:
        path_dst.parent.mkdir(parents=True, exist_ok=True)
        with path_dst.open("wb") as h_out:
            for js_chunk in _chunk_plan(js_entry, str_what):
                path_src = _chunk_path(path_root, js_chunk["chunk_id"])
                if not path_src.is_file():
                    raise ExportTrainingError(
                        f"块缺失（历史版本不可读或已被回收）: "
                        f"{js_chunk['chunk_id']} ({path_src})", k_exit_integrity)
                h_chunk = hashlib.sha256()
                n_chunk = 0
                with path_src.open("rb") as h_in:
                    for by_chunk in iter(lambda: h_in.read(1 << 20), b""):
                        h_out.write(by_chunk)
                        h_chunk.update(by_chunk)
                        h_file.update(by_chunk)
                        n_chunk += len(by_chunk)
                if n_chunk != js_chunk["length"]:
                    raise ExportTrainingError(
                        f"块大小不符: {js_chunk['chunk_id']} "
                        f"({n_chunk} != {js_chunk['length']})", k_exit_integrity)
                str_chunk_actual = h_chunk.hexdigest()
                if str_chunk_actual != js_chunk["chunk_id"]:
                    raise ExportTrainingError(
                        f"块摘要不符: {js_chunk['chunk_id']} "
                        f"(实算 {str_chunk_actual})", k_exit_integrity)
                n_total += n_chunk
    except OSError as exc:
        if path_dst.exists():
            path_dst.unlink()
        raise ExportTrainingError(f"复制块失败 {str_what}: {exc}",
                                  k_exit_integrity) from exc
    except BaseException:
        if path_dst.exists():
            path_dst.unlink()
        raise
    str_actual = h_file.hexdigest()
    if n_total != n_size or str_actual != str_sha:
        path_dst.unlink()
        raise ExportTrainingError(
            f"{str_what} 重组后的整文件与来源版本不一致: "
            f"size={n_total}/{n_size} sha256={str_actual}/{str_sha}",
            k_exit_integrity)
    return n_total, str_actual


def _write_output_bytes(path_tmp: Path, str_rel: str, by_data: bytes,
                        map_files: Dict[str, Tuple[int, str]]) -> None:
    """把字节写入临时输出目录，并登记相对路径、大小与 SHA-256。

    Raises:
        ExportTrainingError: 写失败（退出 5）。
    """

    path_dst = path_tmp / str_rel
    try:
        path_dst.parent.mkdir(parents=True, exist_ok=True)
        path_dst.write_bytes(by_data)
    except OSError as exc:
        raise ExportTrainingError(f"写输出文件失败 {str_rel}: {exc}",
                                  k_exit_write) from exc
    map_files[str_rel] = (len(by_data), _sha256_bytes(by_data))


def _copy_evidence_files(path_input: Path, path_tmp: Path,
                         map_files: Dict[str, Tuple[int, str]]) -> None:
    """逐字节复制 evidence/ 下的证据文件，不做规范化改写。"""

    for path_file in sorted((path_input / k_evidence_dir).rglob("*")):
        if not path_file.is_file():
            continue
        str_rel = path_file.relative_to(path_input).as_posix()
        try:
            by_data = path_file.read_bytes()
        except OSError as exc:
            raise ExportTrainingError(f"读取证据文件失败 {str_rel}: {exc}",
                                      k_exit_invalid) from exc
        _write_output_bytes(path_tmp, str_rel, by_data, map_files)


def _is_raw_hdf5_entry(js_entry: dict) -> bool:
    """判断条目是否为原始 HDF5：role=raw 且扩展名为 .hdf5 或 .h5。"""

    return (js_entry["role"] == "raw"
            and js_entry["path"].lower().endswith((".hdf5", ".h5")))


def _materialize_packages(path_root: Path, path_tmp: Path, js_context: dict,
                          map_files: Dict[str, Tuple[int, str]],
                          b_include_raw_hdf5: bool = False) -> List[dict]:
    """按来源版本把包条目从 ChunkStore 复制到临时输出目录。

    Args:
        path_root: STORAGE_ROOT。
        path_tmp: 临时输出目录。
        js_context: 证据上下文，含 package_roots、versions、package_episodes。
        map_files: 输出文件登记表，按相对路径记录 (size, sha256)。
        b_include_raw_hdf5: 是否把原始 HDF5 复制进交付目录。

    Returns:
        每个包的 {package_id, version, manifest_digest, payload_root, file_count,
        episodes}。

    Raises:
        ExportTrainingError: 块缺失、摘要不符或写失败。
    """

    v_summary = []
    for key_pkg in sorted(js_context["package_roots"]):
        str_pkg, n_ver = key_pkg
        js_record = js_context["versions"][key_pkg]
        str_root = js_context["package_roots"][key_pkg]
        v_episodes = sorted(js_context["package_episodes"].get(key_pkg, set()))
        (path_tmp / str_root).mkdir(parents=True, exist_ok=True)
        n_files = 0
        for js_entry in sorted(js_record["entries"], key=lambda e: e["path"]):
            # 转换包里的原始 HDF5 只作血缘，不进训练负载：只校验可读，不复制。
            if not b_include_raw_hdf5 and _is_raw_hdf5_entry(js_entry):
                _require_chunk_available(path_root, js_entry,
                    f"来源版本 {str_pkg} v{n_ver} 的原始 HDF5 {js_entry['path']}")
                continue
            str_rel = str_root + js_entry["path"]
            n_size, str_sha = _copy_chunk_verified(
                path_root, js_entry, path_tmp / str_rel,
                f"来源版本 {str_pkg} v{n_ver} 的条目 {js_entry['path']}")
            map_files[str_rel] = (n_size, str_sha)
            n_files += 1
        v_summary.append({
            "package_id": str_pkg,
            "version": n_ver,
            "manifest_digest": js_record["manifest_digest"],
            "payload_root": str_root,
            "file_count": n_files,
            "episodes": v_episodes,
        })
    return v_summary


def _check_conversion_reports(path_tmp: Path, js_context: dict) -> None:
    """转换报告里的血缘摘要必须与 evidence 的 raw/lerobot 引用一致。

    Raises:
        ExportTrainingError: provenance 不是对象，或摘要与证据不一致（退出 4）。
    """
    for key_pkg in sorted(js_context["package_roots"]):
        str_root = js_context["package_roots"][key_pkg]
        path_report = path_tmp / str_root / "conversion" / "report.json"
        if not path_report.is_file():
            continue
        js_report = _read_json(path_report, f"{str_root}conversion/report.json")
        js_prov = js_report.get("provenance")
        if js_prov is None:
            continue
        if not isinstance(js_prov, dict):
            raise ExportTrainingError(
                f"转换报告的 provenance 必须是对象: {str_root}", k_exit_integrity)
        for str_episode_id in sorted(js_context["package_episodes"].get(key_pkg, set())):
            js_evidence = js_context["evidence"][str_episode_id]
            js_raw = js_evidence.get("raw")
            if isinstance(js_raw, dict) and js_prov.get("hdf5_digest") and \
                    js_raw.get("hdf5_sha256") and \
                    js_prov["hdf5_digest"] != js_raw["hdf5_sha256"]:
                raise ExportTrainingError(
                    f"episode {str_episode_id} 的原始 HDF5 摘要与转换报告不一致",
                    k_exit_integrity)
            js_lerobot = js_evidence.get("lerobot")
            if isinstance(js_lerobot, dict) and js_prov.get("lerobot_digest") and \
                    js_lerobot.get("data_digest") and \
                    js_prov["lerobot_digest"] != js_lerobot["data_digest"]:
                raise ExportTrainingError(
                    f"episode {str_episode_id} 的 LeRobot 数据摘要与转换报告不一致",
                    k_exit_integrity)


def _build_payload_index(str_snapshot_id: str, v_packages: List[dict],
                         js_context: dict,
                         map_files: Dict[str, Tuple[int, str]],
                         b_include_raw_hdf5: bool = False) -> bytes:
    """生成 payload-index.json 的字节，固定全部数据/证据文件与来源版本。

    Args:
        str_snapshot_id: 快照 ID。
        v_packages: 包摘要列表。
        js_context: 证据上下文。
        map_files: 已写文件的大小与摘要。
        b_include_raw_hdf5: 原始 HDF5 是否在交付内。

    Returns:
        键升序、两空格缩进的 UTF-8 字节。

    Raises:
        ExportTrainingError: 交付路径重复，或存在文件/目录前缀冲突。
    """

    v_entries = []
    for key_pkg in sorted(js_context["package_roots"]):
        str_pkg, n_ver = key_pkg
        js_record = js_context["versions"][key_pkg]
        str_root = js_context["package_roots"][key_pkg]
        v_episodes = sorted(js_context["package_episodes"].get(key_pkg, set()))
        for js_entry in sorted(js_record["entries"], key=lambda e: e["path"]):
            if not b_include_raw_hdf5 and _is_raw_hdf5_entry(js_entry):
                continue
            str_rel = str_root + js_entry["path"]
            n_size, str_sha = map_files[str_rel]
            v_entries.append({
                "path": str_rel,
                "size_bytes": n_size,
                "sha256": str_sha,
                "source": {
                    "package_id": str_pkg,
                    "version": n_ver,
                    "manifest_digest": js_record["manifest_digest"],
                    "manifest_path": js_entry["path"],
                    "role": js_entry["role"],
                },
                "episodes": v_episodes,
            })
    for str_rel in sorted(js_context["refs"]):
        n_size, str_sha = map_files[str_rel]
        v_entries.append({
            "path": str_rel,
            "size_bytes": n_size,
            "sha256": str_sha,
            "source": None,
            "episodes": sorted(js_context["refs"][str_rel]),
        })
    n_size, str_sha = map_files[k_instructions_file]
    v_entries.append({
        "path": k_instructions_file,
        "size_bytes": n_size,
        "sha256": str_sha,
        "source": None,
        "episodes": sorted(js_context["episodes"]),
    })
    v_entries.sort(key=lambda js_entry: js_entry["path"])
    _check_unique_paths([js_entry["path"] for js_entry in v_entries],
                        "payload-index")
    js_index = {
        "schema_version": k_schema_version,
        "snapshot_id": str_snapshot_id,
        "packages": v_packages,
        "files": v_entries,
    }
    return _pretty_bytes(js_index)


def _fill_or_check_digest(js_obj: dict, str_key: str, str_actual: str,
                          str_what: str) -> None:
    """摘要字段为空时跳过，已有非零值时与实际值核对。

    Args:
        js_obj: 待补全的记录，如 snapshot.json。
        str_key: 摘要字段名。
        str_actual: 实际文件的 SHA-256。
        str_what: 错误信息里的记录名。

    Raises:
        ExportTrainingError: 声明值不是字符串，或与实际文件不符（退出 4）。

    Note:
        空串与全 0 的占位值都按未填写处理。
    """

    str_declared = js_obj.get(str_key)
    if str_declared in (None, ""):
        return
    if not isinstance(str_declared, str):
        raise ExportTrainingError(f"{str_what} 的 {str_key} 必须是字符串",
                                  k_exit_invalid)
    str_declared = str_declared.lower()
    if set(str_declared) == {"0"}:
        return
    if str_declared != str_actual:
        raise ExportTrainingError(
            f"{str_what} 的 {str_key} 与实际文件不符：声明 {str_declared}，"
            f"实算 {str_actual}", k_exit_integrity)


def _check_checksums(path_tmp: Path, map_files: Dict[str, Tuple[int, str]]) -> str:
    """写 checksums.sha256，并核对交付目录的文件集合与清单一致。

    Returns:
        checksums.sha256 自身的 SHA-256。

    Raises:
        ExportTrainingError: 写失败（退出 5），或目录里有多余、缺失文件（退出 4）。
    """

    v_lines = [f"{str_sha}  {str_rel}"
               for str_rel, (_n_size, str_sha) in sorted(map_files.items())]
    by_checksums = ("\n".join(v_lines) + ("\n" if v_lines else "")).encode("utf-8")
    path_checksums = path_tmp / k_checksums_file
    try:
        path_checksums.write_bytes(by_checksums)
    except OSError as exc:
        raise ExportTrainingError(f"写 {k_checksums_file} 失败: {exc}",
                                  k_exit_write) from exc
    str_checksums_sha = _sha256_bytes(by_checksums)

    v_expected = set(map_files) | {k_checksums_file}
    v_actual = set()
    for path_file in sorted(path_tmp.rglob("*")):
        if path_file.is_file():
            v_actual.add(path_file.relative_to(path_tmp).as_posix())
    v_extra = sorted(v_actual - v_expected)
    v_missing = sorted(v_expected - v_actual)
    if v_extra or v_missing:
        raise ExportTrainingError(
            f"交付目录文件集合与清单不一致：多余 {v_extra[:5]}，缺失 {v_missing[:5]}",
            k_exit_integrity)
    return str_checksums_sha


def _render_readme(js_transfer: dict, str_snapshot_id: str, n_episodes: int,
                   n_packages: int, js_splits: dict) -> bytes:
    """生成 README.txt 的交接说明；内容只取自记录，不含当前时钟。"""

    v_lines = [
        "训练数据交付包",
        "==============",
        "",
        f"transfer_id: {js_transfer['transfer_id']}",
        f"snapshot_id: {str_snapshot_id}",
        f"created_by: {js_transfer['created_by']}",
        f"created_at: {js_transfer['created_at']}",
    ]
    if js_transfer.get("media_id"):
        v_lines.append(f"media_id: {js_transfer['media_id']}")
    v_lines.extend([
        f"episodes: {n_episodes}"
        + "（train={} / val={} / test={}）".format(
            len(js_splits.get("train") or []), len(js_splits.get("val") or []),
            len(js_splits.get("test") or [])),
        f"packages: {n_packages}",
        f"raw_hdf5_included: {str(bool(js_transfer['raw_hdf5_included'])).lower()}",
        "",
        "校验（在交付目录内执行）：",
        "  sha256sum -c checksums.sha256",
        "",
        "说明：",
        "- 本目录由 sp-admin export-training 在停机窗口生成；只读 STORAGE_ROOT 的",
        "  chunks 与 instance.lock，不写任何业务键，不访问网络。",
        "- payload-index.json 记录每个数据/证据文件的大小、SHA-256、来源包版本、",
        "  Manifest 条目与依赖的 episode；checksums.sha256 覆盖除自身外全部文件。",
    ])
    if js_transfer["raw_hdf5_included"]:
        v_lines.append(
            "- 原始 HDF5 按 transfer 记录包含在本目录，仅作血缘与复现引用，"
            "不自动进入训练输入。")
    else:
        v_lines.append("- 原始 HDF5 只作血缘引用，未作为训练输入复制到本目录。")
    if n_episodes == 0:
        v_lines.append(
            "- 空快照（episodes=0）不可用于正式训练：训练准入要求 train/val/test "
            "三个非空集合。")
    return ("\n".join(v_lines) + "\n").encode("utf-8")


# ---------------------------------------------------------------------------
# 主流程
# ---------------------------------------------------------------------------


def _prepare_paths(path_input: Path, path_output: Path, path_root: Path) -> None:
    """校验输入、输出与 STORAGE_ROOT 的目录关系。

    Raises:
        ExportTrainingError: 目录缺失（退出 2）；输出与输入或 STORAGE_ROOT 互相包含；
            输出路径已存在但不是目录（退出 3）。
    """

    if not path_input.is_dir():
        raise ExportTrainingError(f"输入暂存目录不存在: {path_input}", k_exit_invalid)
    if not path_root.is_dir():
        raise ExportTrainingError(f"数据目录不存在: {path_root}", k_exit_invalid)
    if path_output == path_root or path_output.is_relative_to(path_root):
        raise ExportTrainingError(
            f"输出目录不能位于 STORAGE_ROOT 内: {path_output}", k_exit_invalid)
    if path_root.is_relative_to(path_output):
        raise ExportTrainingError(
            f"输出目录不能包含 STORAGE_ROOT: {path_output}", k_exit_invalid)
    if path_output == path_input or path_output.is_relative_to(path_input):
        raise ExportTrainingError(
            f"输出目录不能位于输入暂存目录内: {path_output}", k_exit_invalid)
    if path_input.is_relative_to(path_output):
        raise ExportTrainingError(
            f"输出目录不能包含输入暂存目录: {path_output}", k_exit_invalid)
    if path_output.exists() and not path_output.is_dir():
        raise ExportTrainingError(f"输出路径已存在且不是目录: {path_output}",
                                  k_exit_output_exists)


def _build_bundle(path_input: Path, path_tmp: Path, path_root: Path,
                  js_transfer: dict, js_snapshot: dict, str_snapshot_id: str,
                  map_episodes: Dict[str, dict], js_splits: dict,
                  map_batch_split: Dict[str, str],
                  js_instructions_bytes: bytes,
                  js_evidence_context: dict) -> dict:
    """在临时目录里构建完整交付包。

    Args:
        path_input: 输入暂存目录。
        path_tmp: 临时输出目录，构建完成后整体改名为输出目录。
        path_root: STORAGE_ROOT。
        js_transfer: transfer.json。
        js_snapshot: snapshot.json。
        str_snapshot_id: 快照 ID。
        map_episodes: episode 映射。
        js_splits: splits.json。
        map_batch_split: batch_id 到集合名的映射。
        js_instructions_bytes: 规范化的 instructions.jsonl 字节。
        js_evidence_context: 证据上下文。

    Returns:
        导出摘要：status、transfer_id、snapshot_id、各项计数、总字节数与校验和摘要。

    Raises:
        ExportTrainingError: 任一构建步骤校验失败。
    """

    map_files: Dict[str, Tuple[int, str]] = {}

    (path_tmp / k_packages_dir).mkdir()
    (path_tmp / k_evidence_dir).mkdir()

    b_immutable = js_snapshot.get("immutable") is True
    # 在线冻结的文件保持原有字节：导出元数据绑定新的 payload-index，不重写已审批的
    # 交付选择；遗留暂存目录继续按规范化契约生成。
    def _immutable_bytes(path_file: Path) -> bytes:
        # 冻结清单声明的文件缺失属于交付输入损坏，按既有出口码报错，不能裸抛 OSError。
        try:
            return path_file.read_bytes()
        except OSError as err_read:
            raise ExportTrainingError(
                f"冻结清单缺少文件 {path_file.name}: {err_read}", k_exit_invalid) from err_read

    # 1) splits.json：稳定排序 + 实际计数（保留输入里的 seed/算法/比例字段）。
    js_splits_out = dict(js_splits)
    for str_split in k_split_names:
        js_splits_out[str_split] = sorted(js_splits[str_split])
    js_splits_out["actual_episode_counts"] = {
        str_split: len(js_splits_out[str_split]) for str_split in k_split_names}
    js_splits_out["snapshot_id"] = str_snapshot_id
    js_splits_out["batch_assignment"] = dict(sorted(map_batch_split.items()))
    by_splits = (_immutable_bytes(path_input / k_splits_file) if b_immutable
                 else _pretty_bytes(js_splits_out))
    _write_output_bytes(path_tmp, k_splits_file, by_splits, map_files)

    # 2) instructions.jsonl：按 instruction_id 稳定排序、规范行。
    by_instructions = (_immutable_bytes(path_input / k_instructions_file) if b_immutable
                       else js_instructions_bytes)
    _write_output_bytes(path_tmp, k_instructions_file, by_instructions, map_files)

    # 3) packages/：逐个 Manifest 条目从 ChunkStore 复制并复算摘要。
    v_packages = _materialize_packages(path_root, path_tmp, js_evidence_context,
                                       map_files, js_transfer["raw_hdf5_included"])

    # 4) evidence/：证据文件逐字节交付（人工记录不被改写）。
    _copy_evidence_files(path_input, path_tmp, map_files)

    # 5) 转换报告与 evidence 的血缘摘要交叉校验。
    _check_conversion_reports(path_tmp, js_evidence_context)

    v_hdf5 = sorted(str_rel for str_rel in map_files
                    if str_rel.lower().endswith((".hdf5", ".h5")))
    if bool(js_transfer["raw_hdf5_included"]) != bool(v_hdf5):
        raise ExportTrainingError(
            "transfer.json 的 raw_hdf5_included 与实际交付内容不一致：声明 "
            f"{bool(js_transfer['raw_hdf5_included'])}，实际 HDF5 {v_hdf5[:5]}",
            k_exit_integrity)

    # 6) payload-index.json：固定全部数据/证据文件与来源版本。
    by_payload_index = _build_payload_index(
        str_snapshot_id, v_packages, js_evidence_context, map_files,
        js_transfer["raw_hdf5_included"])
    _write_output_bytes(path_tmp, k_payload_index_file, by_payload_index, map_files)
    str_payload_index_sha = _sha256_file(path_tmp / k_payload_index_file)

    # 7) snapshot.json：补全三个摘要字段；输入里已有非零值时按实算核对。
    _fill_or_check_digest(js_snapshot, "splits_sha256",
                          _sha256_file(path_tmp / k_splits_file), "snapshot.json")
    _fill_or_check_digest(js_snapshot, "instruction_sha256",
                          _sha256_file(path_tmp / k_instructions_file), "snapshot.json")
    _fill_or_check_digest(js_snapshot, "payload_index_sha256", str_payload_index_sha,
                          "snapshot.json")
    js_snapshot_out = dict(js_snapshot)
    js_snapshot_out["episodes"] = sorted(
        js_snapshot.get("episodes") or [],
        key=lambda js_episode: js_episode["episode_id"])
    js_snapshot_out["splits_file"] = k_splits_file
    js_snapshot_out["splits_sha256"] = _sha256_file(path_tmp / k_splits_file)
    js_snapshot_out["instruction_file"] = k_instructions_file
    js_snapshot_out["instruction_sha256"] = _sha256_file(
        path_tmp / k_instructions_file)
    js_snapshot_out["payload_index_file"] = k_payload_index_file
    js_snapshot_out["payload_index_sha256"] = str_payload_index_sha
    by_snapshot = (_immutable_bytes(path_input / k_snapshot_file) if b_immutable
                   else _pretty_bytes(js_snapshot_out))
    _write_output_bytes(path_tmp, k_snapshot_file, by_snapshot, map_files)

    # 8) manifest.json：交付身份 + 快照/划分/负载索引摘要。
    js_manifest = {
        "schema_version": k_schema_version,
        "transfer_id": js_transfer["transfer_id"],
        "snapshot_id": str_snapshot_id,
        "snapshot_file": k_snapshot_file,
        "snapshot_sha256": _sha256_file(path_tmp / k_snapshot_file),
        "splits_sha256": _sha256_file(path_tmp / k_splits_file),
        "payload_index_file": k_payload_index_file,
        "checksums_file": k_checksums_file,
        "created_by": js_transfer["created_by"],
        "created_at": js_transfer["created_at"],
        "episode_count": len(map_episodes),
        "raw_hdf5_included": bool(js_transfer["raw_hdf5_included"]),
    }
    _write_output_bytes(path_tmp, k_manifest_file, _pretty_bytes(js_manifest), map_files)

    # 9) README.txt：交接说明；随后 checksums.sha256 覆盖全部交付文件（自身除外）。
    by_readme = _render_readme(
        js_transfer, str_snapshot_id, len(map_episodes), len(v_packages),
        js_splits_out)
    _write_output_bytes(path_tmp, k_readme_file, by_readme, map_files)
    str_checksums_sha = _check_checksums(path_tmp, map_files)
    n_total_bytes = sum(n_size for n_size, _str_sha in map_files.values()) \
        + (path_tmp / k_checksums_file).stat().st_size

    return {
        "status": "EXPORTED",
        "transfer_id": js_transfer["transfer_id"],
        "snapshot_id": str_snapshot_id,
        "episode_count": len(map_episodes),
        "package_count": len(v_packages),
        "file_count": len(map_files) + 1,
        "total_bytes": n_total_bytes,
        "checksums_sha256": str_checksums_sha,
    }


def export_training_bundle(path_input: Path, path_output: Path, path_root: Path,
                           b_force: bool = False) -> dict:
    """导出训练交付包。

    Args:
        path_input: 输入暂存目录的绝对路径。
        path_output: 输出目录的绝对路径，父目录须存在。
        path_root: STORAGE_ROOT 的绝对路径。
        b_force: 是否覆盖已存在的输出目录。

    Returns:
        导出摘要，含 output 字段。

    Raises:
        ExportTrainingError: 参数、停机、输入校验、摘要或写输出失败。

    Note:
        调用方负责把路径解析成绝对路径。交付内容先完整构建到
        <output>.tmp.<pid>，再整体改名；中途失败不留半成品。
    """
    _prepare_paths(path_input, path_output, path_root)
    if path_output.exists() and not b_force:
        # 空目录同样视为已存在：避免把内容混进上一次留下的目录。
        raise ExportTrainingError(
            f"输出目录已存在（--force 覆盖）: {path_output}", k_exit_output_exists)

    with _StopGate(path_root):
        js_transfer = _load_transfer(path_input)
        js_snapshot, str_snapshot_id, map_episodes = _load_snapshot(path_input)
        js_splits, map_batch_split = _load_splits(path_input, str_snapshot_id,
                                                  map_episodes)
        map_instructions, by_instructions = _load_instructions(path_input)
        map_versions = _load_source_versions(path_input)
        js_evidence_context = _load_evidence(
            path_input, path_root, map_episodes, map_versions, map_instructions)
        js_evidence_context["versions"] = map_versions
        js_evidence_context["episodes"] = map_episodes

        path_tmp = path_output.parent / ("." + path_output.name + ".tmp." +
                                         str(os.getpid()))
        if path_tmp.exists():
            shutil.rmtree(path_tmp)
        try:
            path_tmp.mkdir(parents=True)
            js_summary = _build_bundle(
                path_input, path_tmp, path_root, js_transfer, js_snapshot,
                str_snapshot_id, map_episodes, js_splits, map_batch_split,
                by_instructions, js_evidence_context)
            if path_output.exists():
                if not b_force:
                    raise ExportTrainingError(
                        f"输出目录已存在（--force 覆盖）: {path_output}",
                        k_exit_output_exists)
                shutil.rmtree(path_output)
            os.replace(path_tmp, path_output)
        except BaseException:
            shutil.rmtree(path_tmp, ignore_errors=True)
            raise

    js_summary["output"] = str(path_output)
    return js_summary


def cmd_export_training(args) -> int:
    """export-training 子命令入口：解析路径、导出并打印摘要。"""

    str_input = getattr(args, "input", None)
    str_output = getattr(args, "output", None)
    if not str_input or not str_output:
        raise ExportTrainingError("需要 --input <dir> 与 --output <dir>",
                                  k_exit_invalid)
    path_input = Path(str_input).expanduser().resolve()
    path_output = Path(str_output).expanduser().resolve()
    path_root = resolve_storage_root(getattr(args, "storage_root", None))
    js_summary = export_training_bundle(path_input, path_output, path_root,
                                        b_force=bool(getattr(args, "force", False)))
    if getattr(args, "json", False):
        print(json.dumps(js_summary, ensure_ascii=False))
    else:
        print(f"已导出训练交付包: {js_summary['output']}")
        print(f"transfer_id: {js_summary['transfer_id']}；"
              f"snapshot_id: {js_summary['snapshot_id']}")
        print(f"episodes: {js_summary['episode_count']}；"
              f"packages: {js_summary['package_count']}；"
              f"files: {js_summary['file_count']}；"
              f"bytes: {js_summary['total_bytes']}")
        print(f"校验: cd {js_summary['output']} && "
              f"sha256sum -c {k_checksums_file}")
    return 0


__all__ = ["ExportTrainingError", "cmd_export_training", "export_training_bundle"]
