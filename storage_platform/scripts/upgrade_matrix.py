#!/usr/bin/env python3
"""稳定版本升级矩阵：N-1/N-2 → current、当前版本 smoke、快照格式、cv 水位、直接加 voter、冷备回滚。

背景：`python/tests/cluster_rolling_upgrade_drill.py` 是**单场景**真实二进制演练（旧版
cv=5 → 当前工作区 cv=7、三节点回环），它不能表示 N-2、当前版本单独 smoke、快照格式
协商、cv 水位、直接加 voter 与冷备回滚这些彼此独立的判据。本程序只做**编排与产物判据**：

  n-1-to-current   复用 rolling drill CLI（--old-bin 指向 N-1 release）  真实三节点滚动升级
  n-2-to-current   同上，--old-bin 指向 N-2 release                    真实三节点滚动升级
  current-only     当前二进制三节点 smoke：登录、cv=7、业务对象三副本、快照 format:3、重启
  snapshot-format  N-1 起步 → 全量升级 current；记录旧/新快照格式，至少一节点 format:3 且
                   healthy，生成后重启仍可读全部业务对象
  cv-watermark     N-1 起步 → 全量 current，启用 cv=7 命令；各节点 cv 水位全等且重启保留；
                   水位 7 后把旧二进制放回，必须拒绝服务（不得静默继续）
  direct-voter     当前二进制四节点：离线直接入队 4 voter（不经 learner），确认提交、
                   停一台原 voter 仍有 3/4 quorum 写入，重启后配置与对象保留
  cold-rollback    N-1 起步 → 冷备 → 全量 current → 新写入 → 恢复冷备并用旧二进制启动：
                   基线对象可读、备份后对象 404

判据（全部满足才 exit 0）：每个被选中的组合 exit 0 **且**其 JSON 产物通过结构校验。
只看退出码不够：脚本被改成提前 `return 0` 时，字段校验能把“没验证”暴露出来。缺历史
二进制**不是跳过**，而是 exit 2（参数/前置错误）：`--release-dir` 缺 N-1 或 N-2 时，
真实运行会在启动前失败并打印期望的目录布局。

历史二进制目录结构（`--release-dir`）：

    <release-dir>/
      manifest.json                     # 可选；缺省按 n-1/、n-2/ 自动发现
      n-1/storage-server                # N-1 release（可执行）
      n-2/storage-server                # N-2 release（可执行）

`manifest.json` 形式（路径相对 release-dir，也可写绝对路径）：

    {"releases": [
      {"label": "n-1", "path": "v0.0.0-dev/storage-server",
       "version": "v0.0.0-dev", "command_version": 5},
      {"label": "n-2", "path": "v0.0.0-dev-2/storage-server",
       "version": "v0.0.0-dev-2", "command_version": 4}
    ]}

当前二进制解析顺序：`--current-bin`（显式，无效即 exit 2，不回退）→
`build-grpc/storage-server` → `build/storage-server`。

用法：

    python3 scripts/upgrade_matrix.py --dry-run              # 打印矩阵与命令，exit 0
    python3 scripts/upgrade_matrix.py --current-only          # 当前版本 smoke（无需历史二进制）
    python3 scripts/upgrade_matrix.py --release-dir /path/to/releases \\
        --only n-1-to-current,snapshot-format --out /tmp/upgrade-matrix.json

    # 内部探针入口（由编排器以子进程调用，不面向人工）
    python3 scripts/upgrade_matrix.py --probe current-only --current-bin ... --root ... --out ...

退出码：0 全部通过；1 有组合失败/超时/产物字段不达标；2 参数错误或前置缺失
（含缺 N-1/N-2 release 与缺当前二进制）。`--dry-run` 永远 exit 0，缺前置只在计划里标注。
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import shlex
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import time
import uuid
from dataclasses import dataclass, field
from datetime import datetime, timezone
from pathlib import Path
from urllib import error as urlerror
from urllib import request as urlrequest

k_exit_pass = 0
k_exit_fail = 1
k_exit_usage = 2

k_nodes = ["node-1", "node-2", "node-3"]
k_cluster_id = "sp-upgrade-matrix"
k_project = "a" * 32
k_token = "b" * 64
k_admin = "upgrade-matrix-admin"
k_password = "upgrade-matrix-password"
k_admin_id = "d" * 32
k_retry_codes = {"service_unavailable", "database_unavailable"}
k_snapshot_format = 3
# 启用 quality_workflow 是登记在案的 cv=7 命令（include/engine/command.h）；cv 水位因此到 7。
k_quality_workflow_cv = 7
# 文档规定 cv>=6 之后禁止只回退二进制；矩阵以当前 cv=7 命令取证。
k_rollback_watermark = 6
k_tail_chars = 4000

# P0 采集工作流跨版本发布探针：cv16（旧）→ cv22（当前）。旧/新命令版本是发布
# 身份的组成部分，不能只比较二进制摘要；基线提交也必须由调用方显式钉住。
k_collection_old_cv = 16
k_collection_new_cv = 22
# 本命名 P0 用例绑定的旧 cv16 源码重建提交；不是任意 40 位十六进制。
k_collection_old_source_commit = "2e9dc9d5f0bd45625d58ad47ed1eb5a61855e513"
k_collection_required_stages = (
    "all-old-cv16",
    "mixed-cv17-rejected",
    "all-new-cv17-22-writes",
    "feedback-exactly-once",
    "failover-restart",
    "snapshot-install",
)
k_collection_optional_stages = ("complete-upgrade", "old-cv16-reopen-rejected")
k_collection_stage_names = (*k_collection_required_stages, *k_collection_optional_stages)
k_snapshot_export_events = ("engine.raft_snapshot", "engine.raft_snapshot_file")
k_snapshot_install_event = "engine.raft_snapshot_installed_remote"
k_propose_appended_metric = "sp_raft_propose_appended_entries_total"

# 探针用例固定使用这组快照参数：阈值范围是 [100, ...]，最小间隔下限 1000ms。
k_snapshot_env = {"SNAPSHOT_THRESHOLD": "100", "SNAPSHOT_MIN_INTERVAL_MS": "1000",
                  "SNAPSHOT_SEND_FORMAT": "3"}

_opener = urlrequest.build_opener(urlrequest.ProxyHandler({}))


def repo_root() -> Path:
    return Path(__file__).resolve().parents[1]


def resolve_baseline_commit() -> str:
    """候选发布基线提交：只接受显式外部钉住的值，绝不回退到可变的 git HEAD。

    采集工作流探针的结论必须绑定到明确的候选源码提交。缺失时返回空串，由前置
    门控 exit 2，而不是用当时的 HEAD 误标另一个二进制。
    """
    return os.environ.get("SP_UPGRADE_BASELINE_COMMIT", "").strip()


def resolve_candidate_sha256() -> str:
    """候选二进制内容钉住值（显式环境变量；不接受缺省猜测）。"""
    return os.environ.get("SP_UPGRADE_CANDIDATE_SHA256", "").strip().lower()


def _is_full_hex(str_value: str, n_length: int) -> bool:
    return (isinstance(str_value, str) and len(str_value) == n_length
            and all(ch in "0123456789abcdef" for ch in str_value.lower()))


def collection_prerequisite_missing(js_release: Release | None,
                                    str_current_sha: str) -> list[str]:
    """采集工作流发布探针的显式前置：候选提交/SHA + 旧 cv16 来源重建证据。

    只在该组合被选中时调用；旧组合完全不受影响。
    """
    v_missing: list[str] = []
    str_baseline = resolve_baseline_commit()
    str_candidate = resolve_candidate_sha256()
    if not _is_full_hex(str_baseline, 40):
        v_missing.append(
            "collection-cv-upgrade：必须显式设置 SP_UPGRADE_BASELINE_COMMIT 为候选源码的"
            "完整 40 位提交（不得回退到可变 git HEAD）")
    if not _is_full_hex(str_candidate, 64):
        v_missing.append(
            "collection-cv-upgrade：必须显式设置 SP_UPGRADE_CANDIDATE_SHA256 为候选二进制的"
            "完整 64 位 SHA-256")
    elif str_current_sha and str_current_sha != str_candidate:
        v_missing.append(
            "collection-cv-upgrade：候选二进制实际 SHA 与 SP_UPGRADE_CANDIDATE_SHA256 不符"
            f"（实际 {str_current_sha[:12]}，钉住 {str_candidate[:12]}）")
    if js_release is None or js_release.path is None:
        return v_missing
    if js_release.command_version != k_collection_old_cv:
        v_missing.append(
            "collection-cv-upgrade：n-1 release 必须显式声明 command_version="
            f"{k_collection_old_cv}（实际 {js_release.command_version!r}）")
    js_provenance = js_release.provenance or {}
    str_source_commit = str(js_provenance.get("source_commit", "")).lower()
    if str_source_commit != k_collection_old_source_commit:
        v_missing.append(
            "collection-cv-upgrade：n-1 manifest 的 source_commit 必须精确等于 "
            f"{k_collection_old_source_commit}（旧 cv16 源码重建证据），"
            f"实际 {str_source_commit or '<missing>'}")
    if js_provenance.get("checksum_verified") is not True:
        v_missing.append(
            "collection-cv-upgrade：n-1 manifest 的 sha256 必须与旧二进制实际内容校验一致"
            "（checksum_verified=true）")
    return v_missing


def tests_dir() -> Path:
    return repo_root() / "python" / "tests"


def now_iso() -> str:
    return datetime.now(timezone.utc).isoformat(timespec="seconds")


# ---------------------------------------------------------------------------
# 二进制与历史发布目录
# ---------------------------------------------------------------------------

def binary_identity(path_bin: Path) -> dict:
    """校验可执行并记录内容身份；无效时抛 ValueError（消息直接进 exit 2 说明）。"""
    path_bin = Path(path_bin)
    if not path_bin.is_file():
        raise ValueError(f"路径不存在或不是普通文件：{path_bin}")
    if not os.access(path_bin, os.X_OK):
        raise ValueError(f"文件没有可执行权限：{path_bin}")
    with path_bin.open("rb") as h_file:
        str_digest = hashlib.file_digest(h_file, "sha256").hexdigest()
    return {"path": str(path_bin.resolve()), "sha256": str_digest,
            "size": path_bin.stat().st_size}


def resolve_current_bin(str_explicit: str) -> tuple[Path | None, str]:
    """显式配置无效时**不回退**默认路径：否则“指定了 build-grpc”会悄悄用别的二进制。"""
    if str_explicit:
        path_bin = Path(str_explicit)
        try:
            binary_identity(path_bin)
        except ValueError as error:
            return None, f"--current-bin 不可用：{error}（显式配置无效时不回退默认路径）"
        return path_bin.resolve(), ""
    for str_rel in ("build-grpc/storage-server", "build/storage-server"):
        path_bin = repo_root() / str_rel
        try:
            binary_identity(path_bin)
        except ValueError:
            continue
        return path_bin.resolve(), ""
    return None, ("未找到 storage-server：先构建 build-grpc/storage-server（多节点矩阵需要"
                  "启用节点 RPC 的构建），或用 --current-bin 指定")


@dataclass
class Release:
    label: str
    path: Path | None = None
    version: str = ""
    command_version: int | None = None
    source: str = ""
    reason: str = ""
    identity: dict = field(default_factory=dict)
    provenance: dict = field(default_factory=dict)

    def as_json(self) -> dict:
        return {"label": self.label,
                "path": str(self.path) if self.path else "",
                "version": self.version,
                "command_version": self.command_version,
                "source": self.source,
                "available": self.path is not None,
                "sha256": self.identity.get("sha256", ""),
                "size": self.identity.get("size", 0),
                "reason": self.reason, "provenance": dict(self.provenance)}


def _release_from_entry(str_label: str, entry, path_release_dir: Path,
                        str_source: str) -> Release:
    js_entry: dict = {}
    if isinstance(entry, str):
        js_entry = {"path": entry}
    elif isinstance(entry, dict):
        js_entry = dict(entry)
    else:
        return Release(str_label, source=str_source,
                       reason=f"manifest 里 {str_label} 的条目既不是路径字符串也不是对象")
    str_path = str(js_entry.get("path", "") or "").strip()
    n_command_version = js_entry.get("command_version")
    if n_command_version is not None:
        try:
            n_command_version = int(n_command_version)
        except (TypeError, ValueError):
            n_command_version = None
    js_release = Release(str_label, version=str(js_entry.get("version", "") or ""),
                         command_version=n_command_version, source=str_source)
    js_release.provenance = {key: js_entry[key] for key in (
        'source_kind', 'source_commit', 'published_release_evidence', 'compiler',
        'glibc', 'grpc', 'rocksdb') if key in js_entry}
    if not str_path:
        js_release.reason = f"manifest 里 {str_label} 缺少 path"
        return js_release
    path_bin = Path(str_path)
    if not path_bin.is_absolute():
        path_bin = path_release_dir / path_bin
    js_release = _finish_release(js_release, path_bin)
    if 'sha256' in js_entry:
        expected = js_entry['sha256']
        valid = isinstance(expected, str) and len(expected) == 64 and all(value in '0123456789abcdefABCDEF' for value in expected)
        matched = valid and expected.lower() == js_release.identity.get('sha256')
        js_release.provenance['checksum_verified'] = bool(matched)
        if not matched:
            js_release.path = None
            js_release.reason = f'manifest {str_label} SHA256 非法或与实际二进制不符'
    return js_release


def _finish_release(js_release: Release, path_bin: Path) -> Release:
    try:
        js_release.identity = binary_identity(path_bin)
    except ValueError as error:
        js_release.reason = str(error)
        return js_release
    js_release.path = path_bin.resolve()
    return js_release


def _manifest_entries(path_manifest: Path) -> dict:
    try:
        js_data = json.loads(path_manifest.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError) as error:
        raise ValueError(f"manifest.json 不可读或不是合法 JSON：{error}") from error
    if not isinstance(js_data, dict):
        raise ValueError("manifest.json 顶层必须是对象")
    js_releases = js_data.get("releases", js_data)
    if isinstance(js_releases, list):
        map_entries: dict = {}
        for js_item in js_releases:
            if not isinstance(js_item, dict) or not js_item.get("label"):
                raise ValueError("manifest.json 的 releases 列表项必须是带 label 的对象")
            map_entries[str(js_item["label"])] = js_item
        return map_entries
    if isinstance(js_releases, dict):
        return js_releases
    raise ValueError("manifest.json 的 releases 必须是列表或对象")


def expected_release_paths(path_release_dir: Path, str_label: str) -> list[str]:
    if path_release_dir is None:
        return [f"<release-dir>/{str_label}/storage-server"]
    return [str(path_release_dir / str_label / "storage-server"),
            str(path_release_dir / str_label / "bin" / "storage-server"),
            str(path_release_dir / f"storage-server-{str_label}")]


def discover_releases(path_release_dir: Path | None) -> dict[str, Release]:
    """解析 n-1/n-2；缺失或不可执行都保留 reason，交给调用方决定 exit 2。"""
    map_out: dict[str, Release] = {}
    if path_release_dir is None:
        for str_label in ("n-1", "n-2"):
            map_out[str_label] = Release(
                str_label, reason="未提供 --release-dir；历史二进制不可用（真实运行 exit 2，"
                                  "不会 skip 成 0）；期望布局之一："
                                  f"<release-dir>/{str_label}/storage-server")
        return map_out
    path_release_dir = Path(path_release_dir)
    if not path_release_dir.is_dir():
        for str_label in ("n-1", "n-2"):
            map_out[str_label] = Release(
                str_label, reason=f"--release-dir 不存在或不是目录：{path_release_dir}")
        return map_out
    path_manifest = path_release_dir / "manifest.json"
    map_entries: dict = {}
    str_manifest_error = ""
    if path_manifest.is_file():
        try:
            map_entries = _manifest_entries(path_manifest)
        except ValueError as error:
            str_manifest_error = str(error)
    for str_label in ("n-1", "n-2"):
        if str_label in map_entries:
            map_out[str_label] = _release_from_entry(
                str_label, map_entries[str_label], path_release_dir, "manifest.json")
            continue
        if str_manifest_error:
            map_out[str_label] = Release(str_label, source="manifest.json",
                                         reason=str_manifest_error)
            continue
        path_found = None
        for str_candidate in expected_release_paths(path_release_dir, str_label):
            if Path(str_candidate).exists():
                path_found = Path(str_candidate)
                break
        if path_found is None:
            v_expected = expected_release_paths(path_release_dir, str_label)
            map_out[str_label] = Release(
                str_label, source="auto",
                reason="未找到该版本的 storage-server；期望布局之一："
                       + " 或 ".join(v_expected))
            continue
        map_out[str_label] = _finish_release(
            Release(str_label, source="auto"), path_found)
    return map_out


# ---------------------------------------------------------------------------
# 矩阵用例定义
# ---------------------------------------------------------------------------

@dataclass(frozen=True)
class CaseSpec:
    str_name: str
    str_title: str
    str_kind: str              # "drill" | "probe"
    v_requires: tuple[str, ...]  # "current-bin" / "n-1" / "n-2"
    str_shape: str
    str_artifact: str
    str_probe: str = ""
    n_timeout: float = 1800.0


K_CASES: tuple[CaseSpec, ...] = (
    CaseSpec(
        "n-1-to-current", "N-1 → current 滚动升级", "drill", ("current-bin", "n-1"),
        "N-1 三节点全量滚动升级", "passed=true、binaries 新旧摘要不同、acknowledged_objects>0、"
        "verified_physical_replicas_per_object=3、phases 含 all-old 与 all-new-restart、"
        "cold_rollback.restored_baseline_objects>0", n_timeout=5400.0),
    CaseSpec(
        "n-2-to-current", "N-2 → current 滚动升级", "drill", ("current-bin", "n-2"),
        "N-2 三节点全量滚动升级", "同 N-1：passed、对象三副本、阶段齐全、冷备回滚取证",
        n_timeout=5400.0),
    CaseSpec(
        "current-only", "当前版本三节点 smoke", "probe", ("current-bin",),
        "current 三节点（无混合版本）", "watermark 全等且重启保留（>=6）、snapshot.format=3 且 "
        "healthy、每个业务对象 3 份可读副本、重启后对象仍可读", str_probe="current-only",
        n_timeout=1200.0),
    CaseSpec(
        "snapshot-format", "快照格式 v3 升级互通", "probe", ("current-bin", "n-1"),
        "N-1 → current，快照格式", "old_snapshot 已记录、upgraded_snapshot 至少一节点 "
        "format=3 且 healthy、records>0、重启后全部对象可读、三副本", str_probe="snapshot-format",
        n_timeout=2400.0),
    CaseSpec(
        "cv-watermark", "cv 水位与旧二进制回退阻断", "probe", ("current-bin", "n-1"),
        "N-1 → current，cv 水位", "old_watermark 已记录、new_watermark 全等且 >旧值、重启保留、"
        "水位后旧二进制重放必须拒绝服务、对象可读", str_probe="cv-watermark",
        n_timeout=2400.0),
    CaseSpec(
        "direct-voter", "直接加 voter（不经 learner）", "probe", ("current-bin",),
        "current 四节点，离线直接加 voter", "direct_add=true 且 learners 为空、final_voters=4、"
        "conf_index=committed_conf_index>0、停一台原 voter 仍有 quorum 写入、四节点可读、"
        "重启后配置与对象保留", str_probe="direct-voter", n_timeout=1800.0),
    CaseSpec(
        "cold-rollback", "冷备回滚到 N-1", "probe", ("current-bin", "n-1"),
        "N-1 冷备 → current → 恢复", "baseline_objects>0、post_backup_objects>0、恢复后基线可读、"
        "备份后对象全部 404、恢复使用 N-1 二进制、三副本", str_probe="cold-rollback",
        n_timeout=2400.0),
    CaseSpec(
        "collection-cv-upgrade", "采集工作流 cv16 → cv22 耐久发布", "probe",
        ("current-bin", "n-1"),
        "真实 cv16 三节点 → cv22；混合版本拒绝、cv17..22 真实写入、快照安装与"
        "回执/AL 恰好一次、换主重启、旧二进制拒绝重开",
        "complete_identity、六阶段全部 settled、混合 cv17 明确 cluster_version_too_old 且 "
        "propose_appended 增量 0（普通写证明计数有效）、无 promote、cv17..22 各有真实 HTTP "
        "记录且全节点水位 22、回执 record_seq 稳定且 qualified_count=1/重复不计分、快照边界"
        "覆盖回执且 victim 本地安装术语义匹配、换主/重启可读、凭据已脱敏",
        str_probe="collection-cv-upgrade", n_timeout=5400.0),
)

K_CASE_BY_NAME = {js_case.str_name: js_case for js_case in K_CASES}


# ---------------------------------------------------------------------------
# 子进程
# ---------------------------------------------------------------------------

@dataclass
class CommandResult:
    n_code: int
    str_stdout: str
    str_stderr: str
    d_elapsed: float
    b_timed_out: bool = False


def _kill_group(proc: subprocess.Popen) -> None:
    """杀整个进程组：探针会派生 storage-server，只杀父进程会留下孤儿占端口。"""
    try:
        os.killpg(os.getpgid(proc.pid), signal.SIGKILL)
    except (ProcessLookupError, PermissionError):
        try:
            proc.kill()
        except ProcessLookupError:
            pass


def run_command(v_argv: list[str], d_timeout: float, path_cwd: Path,
                map_env: dict) -> CommandResult:
    """唯一子进程入口（单元测试替换它）；超时杀进程组并标记。"""
    tp_start = time.monotonic()
    proc = subprocess.Popen(v_argv, cwd=str(path_cwd), env=map_env, text=True,
                            stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                            start_new_session=True)
    try:
        str_out, str_err = proc.communicate(timeout=d_timeout)
        return CommandResult(int(proc.returncode or 0), str_out or "", str_err or "",
                             time.monotonic() - tp_start)
    except subprocess.TimeoutExpired:
        _kill_group(proc)
        try:
            str_out, str_err = proc.communicate(timeout=30)
        except subprocess.TimeoutExpired:
            str_out, str_err = "", ""
        return CommandResult(-9, str_out or "", str_err or "",
                             time.monotonic() - tp_start, b_timed_out=True)


# ---------------------------------------------------------------------------
# 命令构造与超时
# ---------------------------------------------------------------------------

def case_timeout(js_case: CaseSpec, args: argparse.Namespace) -> float:
    if js_case.str_name in args.case_timeout:
        return float(args.case_timeout[js_case.str_name])
    if args.timeout:
        return float(args.timeout)
    return js_case.n_timeout


def build_case_argv(js_case: CaseSpec, args: argparse.Namespace, path_work: Path,
                    path_current: Path, map_releases: dict[str, Release]) -> list[str]:
    path_out = path_work / f"{js_case.str_name}.json"
    path_root = path_work / f"{js_case.str_name}-root"
    if js_case.str_kind == "drill":
        str_label = "n-1" if js_case.str_name == "n-1-to-current" else "n-2"
        v_argv = [sys.executable, str(tests_dir() / "cluster_rolling_upgrade_drill.py"),
                "--old-bin", str(map_releases[str_label].path),
                "--new-bin", str(path_current),
                "--root", str(path_root), "--out", str(path_out)]
        if map_releases[str_label].command_version is not None:
            v_argv += ["--old-command-version", str(map_releases[str_label].command_version)]
        return v_argv
    v_argv = [sys.executable, str(Path(__file__).resolve()),
              "--probe", js_case.str_probe,
              "--root", str(path_root), "--out", str(path_out),
              "--current-bin", str(path_current)]
    for str_need in js_case.v_requires:
        if str_need in ("n-1", "n-2"):
            v_argv += ["--old-bin", str(map_releases[str_need].path)]
            break
    if js_case.str_probe == "collection-cv-upgrade":
        js_release = map_releases["n-1"]
        v_argv += ["--baseline-commit", resolve_baseline_commit(),
                   "--candidate-sha256", resolve_candidate_sha256()]
        if js_release.command_version is not None:
            v_argv += ["--old-command-version", str(js_release.command_version)]
    return v_argv


def artifact_path(js_case: CaseSpec, path_work: Path) -> Path:
    return path_work / f"{js_case.str_name}.json"


# ---------------------------------------------------------------------------
# 产物校验：退出码只是第一项
# ---------------------------------------------------------------------------

def _check(v_checks: list[dict], str_name: str, b_ok: bool, str_detail: str) -> None:
    v_checks.append({"name": str_name, "ok": bool(b_ok), "detail": str_detail})


def _read_artifact(path_file: Path) -> tuple[dict | None, str]:
    if not path_file.is_file():
        return None, f"缺少 JSON 产物：{path_file}"
    try:
        js_data = json.loads(path_file.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError) as error:
        return None, f"JSON 产物不可读：{path_file}（{error}）"
    if not isinstance(js_data, dict):
        return None, f"JSON 产物不是对象：{path_file}"
    return js_data, ""


def _as_int(n_value):
    """指标是 float 文本；值为整数的 float 统一收敛成 int，None/NaN 保持 None。"""
    if isinstance(n_value, bool):
        return None
    if isinstance(n_value, int):
        return n_value
    if isinstance(n_value, float) and n_value.is_integer():
        return int(n_value)
    return None


def _int_field(js_data: dict, str_key: str):
    return _as_int(js_data.get(str_key))


def _objects_ok(js_objects, n_replicas: int = 3) -> tuple[bool, str]:
    if not isinstance(js_objects, list) or not js_objects:
        return False, "objects 缺失或为空（没有可校验业务对象）"
    v_bad = []
    for js_object in js_objects:
        if not isinstance(js_object, dict):
            v_bad.append("非对象条目")
            continue
        if not js_object.get("blob_id"):
            v_bad.append("缺 blob_id")
        if js_object.get("replicas_verified") != n_replicas:
            v_bad.append(f"{js_object.get('blob_id', '?')}: replicas_verified="
                         f"{js_object.get('replicas_verified')!r}")
    if v_bad:
        return False, "; ".join(v_bad[:5])
    return True, f"{len(js_objects)} 个对象均 {n_replicas} 份可读副本"


def _binaries_distinct(js_data: dict) -> tuple[bool, str]:
    js_bins = js_data.get("binaries")
    if not isinstance(js_bins, dict):
        return False, "binaries 缺失"
    str_old = (js_bins.get("old") or {}).get("sha256", "")
    str_new = (js_bins.get("new") or {}).get("sha256", "")
    if not str_old or not str_new:
        return False, "binaries.old/new.sha256 缺失"
    return str_old != str_new, f"old={str_old[:12]} new={str_new[:12]}"


def validate_drill(js_data: dict, js_expected: dict) -> list[dict]:
    v_checks: list[dict] = []
    _check(v_checks, "passed", js_data.get("passed") is True,
           f"passed={js_data.get('passed')!r}")
    b_ok, str_detail = _binaries_distinct(js_data)
    _check(v_checks, "binaries_distinct", b_ok, str_detail)
    js_bins = js_data.get("binaries") or {}
    str_expect_old = js_expected.get("old_sha256", "")
    str_actual_old = (js_bins.get("old") or {}).get("sha256", "")
    _check(v_checks, "old_binary_matches_release", not str_expect_old
           or str_actual_old == str_expect_old,
           f"产物 old={str_actual_old[:12]} 期望={str_expect_old[:12]}")
    n_objects = _int_field(js_data, "acknowledged_objects")
    _check(v_checks, "acknowledged_objects", n_objects is not None and n_objects > 0,
           f"acknowledged_objects={n_objects!r}")
    n_replicas = _int_field(js_data, "verified_physical_replicas_per_object")
    _check(v_checks, "physical_replicas", n_replicas == 3,
           f"verified_physical_replicas_per_object={n_replicas!r}")
    v_phases = js_data.get("phases")
    v_names = [js_phase.get("phase", "") for js_phase in v_phases
               if isinstance(js_phase, dict)] if isinstance(v_phases, list) else []
    _check(v_checks, "phases", "all-old" in v_names and "all-new-restart" in v_names,
           f"phases={v_names[:8]}")
    js_rollback = js_data.get("cold_rollback")
    _check(v_checks, "cold_rollback",
           isinstance(js_rollback, dict)
           and isinstance(js_rollback.get("restored_baseline_objects"), int)
           and js_rollback.get("restored_baseline_objects") > 0
           and isinstance(js_rollback.get("post_backup_absence_checks"), int)
           and js_rollback.get("post_backup_absence_checks") > 0,
           f"cold_rollback={js_rollback!r}")
    return v_checks


def validate_current_only(js_data: dict, js_expected: dict) -> list[dict]:
    v_checks: list[dict] = []
    _check(v_checks, "scope", js_data.get("scope") == "three-node-current",
           f"scope={js_data.get('scope')!r}")
    str_expect = js_expected.get("current_sha256", "")
    str_actual = ((js_data.get("binaries") or {}).get("current") or {}).get("sha256", "")
    _check(v_checks, "current_binary", not str_expect or str_actual == str_expect,
           f"产物={str_actual[:12]} 期望={str_expect[:12]}")
    _check(v_checks, "nodes", js_data.get("nodes") == k_nodes,
           f"nodes={js_data.get('nodes')!r}")
    _check(v_checks, "ready", js_data.get("ready") is True,
           f"ready={js_data.get('ready')!r}")
    js_watermark = js_data.get("watermark") or {}
    n_value = _int_field(js_watermark, "value")
    _check(v_checks, "watermark",
           js_watermark.get("all_equal") is True and n_value is not None
           and n_value >= k_rollback_watermark,
           f"value={n_value!r} all_equal={js_watermark.get('all_equal')!r}")
    js_snapshot = js_data.get("snapshot") or {}
    _check(v_checks, "snapshot_format",
           js_snapshot.get("has_format_3") is True
           and js_snapshot.get("overall_healthy") is True
           and (_int_field(js_snapshot, "records") or 0) > 0,
           f"has_format_3={js_snapshot.get('has_format_3')!r} "
           f"records={js_snapshot.get('records')!r} "
           f"overall_healthy={js_snapshot.get('overall_healthy')!r}")
    b_ok, str_detail = _objects_ok(js_data.get("objects"), 3)
    _check(v_checks, "objects", b_ok, str_detail)
    js_restart = js_data.get("restart") or {}
    _check(v_checks, "restart", js_restart.get("watermark_persisted") is True
           and js_restart.get("objects_readable") is True,
           f"restart={js_restart!r}")
    return v_checks


def validate_snapshot_format(js_data: dict, js_expected: dict) -> list[dict]:
    v_checks: list[dict] = []
    b_ok, str_detail = _binaries_distinct(js_data)
    _check(v_checks, "binaries_distinct", b_ok, str_detail)
    str_expect_old = js_expected.get("old_sha256", "")
    str_actual_old = ((js_data.get("binaries") or {}).get("old") or {}).get("sha256", "")
    _check(v_checks, "old_binary_matches_release",
           not str_expect_old or str_actual_old == str_expect_old,
           f"产物 old={str_actual_old[:12]} 期望={str_expect_old[:12]}")
    js_old = js_data.get("old_snapshot") or {}
    v_old_nodes = js_old.get("nodes")
    _check(v_checks, "old_snapshot",
           isinstance(v_old_nodes, list) and bool(v_old_nodes)
           and all(isinstance(js_node.get("format"), (int, str)) for js_node in v_old_nodes),
           f"old_snapshot.nodes={len(v_old_nodes) if isinstance(v_old_nodes, list) else 'n/a'}")
    js_new = js_data.get("upgraded_snapshot") or {}
    _check(v_checks, "snapshot_format",
           js_new.get("has_format_3") is True and js_new.get("all_new_healthy") is True,
           f"has_format_3={js_new.get('has_format_3')!r} "
           f"all_new_healthy={js_new.get('all_new_healthy')!r}")
    _check(v_checks, "snapshot_records", (_int_field(js_new, "records") or 0) > 0,
           f"records={js_new.get('records')!r}")
    _check(v_checks, "snapshot_roundtrip_read",
           js_data.get("snapshot_roundtrip_read") is True,
           f"snapshot_roundtrip_read={js_data.get('snapshot_roundtrip_read')!r}")
    b_ok, str_detail = _objects_ok(js_data.get("objects"), 3)
    _check(v_checks, "objects", b_ok, str_detail)
    return v_checks


def validate_cv_watermark(js_data: dict, js_expected: dict) -> list[dict]:
    v_checks: list[dict] = []
    b_ok, str_detail = _binaries_distinct(js_data)
    _check(v_checks, "binaries_distinct", b_ok, str_detail)
    js_old = js_data.get("old_watermark") or {}
    n_old = _int_field(js_old, "value")
    _check(v_checks, "old_watermark", n_old is not None and n_old >= 1,
           f"old_watermark={n_old!r}")
    js_new = js_data.get("new_watermark") or {}
    n_new = _int_field(js_new, "value")
    _check(v_checks, "watermark",
           js_new.get("all_equal") is True and n_new is not None
           and n_new >= k_rollback_watermark and n_old is not None and n_new > n_old,
           f"old={n_old!r} new={n_new!r} all_equal={js_new.get('all_equal')!r}")
    _check(v_checks, "watermark_persisted", js_data.get("persisted") is True,
           f"persisted={js_data.get('persisted')!r}")
    js_replay = js_data.get("old_binary_reintroduced") or {}
    _check(v_checks, "old_binary_replay_rejected",
           js_replay.get("replay_rejected") is True
           and js_replay.get("ready_status") != 200,
           f"replay_rejected={js_replay.get('replay_rejected')!r} "
           f"ready_status={js_replay.get('ready_status')!r}")
    b_ok, str_detail = _objects_ok(js_data.get("objects"), 3)
    _check(v_checks, "objects", b_ok, str_detail)
    return v_checks


def validate_direct_voter(js_data: dict, js_expected: dict) -> list[dict]:
    v_checks: list[dict] = []
    _check(v_checks, "scope", js_data.get("scope") == "four-node-direct-voter",
           f"scope={js_data.get('scope')!r}")
    v_initial = js_data.get("initial_voters")
    v_final = js_data.get("final_voters")
    _check(v_checks, "direct_add",
           js_data.get("direct_add") is True and isinstance(v_initial, list)
           and len(v_initial) == 3 and isinstance(v_final, list) and len(v_final) == 4,
           f"direct_add={js_data.get('direct_add')!r} initial={v_initial!r} "
           f"final={v_final!r}")
    _check(v_checks, "learners", js_data.get("learners") == [],
           f"learners={js_data.get('learners')!r}（直接加 voter 不允许经过 learner）")
    n_conf = _int_field(js_data, "conf_index")
    n_committed = _int_field(js_data, "committed_conf_index")
    _check(v_checks, "conf_index",
           n_conf is not None and n_committed is not None and n_conf == n_committed
           and n_conf > 0, f"conf_index={n_conf!r} committed={n_committed!r}")
    _check(v_checks, "nodes_agree", js_data.get("nodes_agree") is True,
           f"nodes_agree={js_data.get('nodes_agree')!r}")
    b_ok, str_detail = _objects_ok(js_data.get("objects"), 4)
    _check(v_checks, "objects", b_ok, str_detail)
    js_quorum = js_data.get("quorum_write") or {}
    _check(v_checks, "quorum_write",
           js_quorum.get("acknowledged") is True
           and js_quorum.get("offline_voter") in (v_initial or []),
           f"offline_voter={js_quorum.get('offline_voter')!r} "
           f"acknowledged={js_quorum.get('acknowledged')!r}")
    js_restart = js_data.get("restart") or {}
    _check(v_checks, "restart", js_restart.get("voters_persisted") is True
           and js_restart.get("objects_readable") is True,
           f"restart={js_restart!r}")
    return v_checks


def validate_cold_rollback(js_data: dict, js_expected: dict) -> list[dict]:
    v_checks: list[dict] = []
    b_ok, str_detail = _binaries_distinct(js_data)
    _check(v_checks, "binaries_distinct", b_ok, str_detail)
    v_baseline = js_data.get("baseline_objects")
    v_post = js_data.get("post_backup_objects")
    _check(v_checks, "baseline_objects",
           isinstance(v_baseline, list) and bool(v_baseline),
           f"baseline_objects={len(v_baseline) if isinstance(v_baseline, list) else 'n/a'}")
    _check(v_checks, "post_backup_objects",
           isinstance(v_post, list) and bool(v_post),
           f"post_backup_objects={len(v_post) if isinstance(v_post, list) else 'n/a'}")
    _check(v_checks, "restored_baseline_present",
           js_data.get("restored_baseline_present") is True,
           f"restored_baseline_present={js_data.get('restored_baseline_present')!r}")
    _check(v_checks, "post_backup_absent", js_data.get("post_backup_absent") is True,
           f"post_backup_absent={js_data.get('post_backup_absent')!r}")
    str_old = js_expected.get("old_sha256", "")
    str_restored = (js_data.get("restored_binary") or {}).get("sha256", "")
    _check(v_checks, "restored_binary",
           js_data.get("restored_binary", {}).get("sha256")
           and (not str_old or str_restored == str_old),
           f"restored={str_restored[:12]} 期望={str_old[:12]}")
    n_replicas = _int_field(js_data, "replicas_verified")
    _check(v_checks, "replicas_verified", n_replicas == 3,
           f"replicas_verified={n_replicas!r}")
    return v_checks


def _lineage_sha256(js_value) -> str:
    """取一个 dict 里的 sha256：必须是小写 64 位十六进制字符串；否则返回空串。"""
    if not isinstance(js_value, dict):
        return ""
    str_sha = js_value.get("sha256")
    if not isinstance(str_sha, str) or len(str_sha) != 64:
        return ""
    if any(str_char not in "0123456789abcdef" for str_char in str_sha):
        return ""
    return str_sha


def _lineage_lower_hex(js_value) -> str:
    """合规的小写 64 位十六进制 SHA-256，否则空串（类型/大小写都严格）。"""
    if not isinstance(js_value, str):
        return ""
    return js_value if _lineage_sha256({"sha256": js_value}) else ""


def validate_lineage_activation_v1(js_data: dict, js_expected: dict) -> list[dict]:
    """P4 血缘激活 v1 的**离线候选**结构校验（不注册进默认/实时用例或探针）。

    只定义“未来采集器产物”的**必要结构/判别字段**（显式、紧凑的普通 JSON），用于在生产 producer
    或已验证旧产物就位之前先钉住判据。它**不**对 JSON 做真实性/鉴权背书，也**不**声称任何二进制/
    部署的兼容性。两个外部期望 SHA（old/new）从 `js_expected` 提供，是本校验的强制输入。

    关键口径：**公开命令版本（public_cv）在激活前后都保持 11**；只有**持久命令版本水位**在激活后
    变为 13（激活写入 v2 的持久边界，而非提高对外最高版本）。

    Args:
        js_data: 采集器产物（dict）。
        js_expected: `{"old_sha256": str, "new_sha256": str}`（dict）。

    Returns:
        `_check` 记录列表；输入不是 dict 或字段畸形时返回**失败**检查而不是抛异常。
    """
    v_checks: list[dict] = []

    def _obj(js_value) -> dict:
        return js_value if isinstance(js_value, dict) else {}

    def _int(js_value):
        # bool 不是 int：显式拒绝。
        return js_value if isinstance(js_value, int) and not isinstance(js_value, bool) else None

    js_data = _obj(js_data)
    js_expected = _obj(js_expected)

    _check(v_checks, "scope", js_data.get("scope") == "lineage-activation-v1",
           f"scope={js_data.get('scope')!r}")

    # 外部期望 SHA 必须是**严格的**小写 64 位十六进制字符串。
    str_exp_old = _lineage_lower_hex(js_expected.get("old_sha256"))
    str_exp_new = _lineage_lower_hex(js_expected.get("new_sha256"))
    _check(v_checks, "expected_sha_provided", bool(str_exp_old) and bool(str_exp_new),
           f"old={js_expected.get('old_sha256')!r} new={js_expected.get('new_sha256')!r}")
    js_bins = _obj(js_data.get("binaries"))
    str_old = _lineage_sha256(js_bins.get("old"))
    str_new = _lineage_sha256(js_bins.get("new"))
    _check(v_checks, "binaries_match_expected",
           bool(str_old) and bool(str_new) and bool(str_exp_old) and bool(str_exp_new)
           and str_old == str_exp_old and str_new == str_exp_new,
           f"old={str_old[:12]} new={str_new[:12]} 期望={str_exp_old[:12]}/{str_exp_new[:12]}")
    _check(v_checks, "binaries_distinct", bool(str_old) and bool(str_new) and str_old != str_new,
           f"old={str_old[:12]} new={str_new[:12]}")

    # 激活前：恰好 3 条逐节点 JSON 记录（node -> {binary_sha256, public_cv, watermark}）。
    # 每节点 public_cv 严格 11；持久水位严格 1..11（不求恰为 11）；binary_sha256 必须等于 supplied
    # old/new 且两种身份都被代表（拒绝聚合/替换）。记录在同一 activated 前阶段，故 old==new 身份
    # 下不再要求“两种都出现”（外部 SHA 必须互不相同，见上一步）。
    js_pre = _obj(js_data.get("preactivation"))
    js_pre_nodes = _obj(js_pre.get("nodes"))
    v_pre_bad = []
    set_pre_identity = set()
    for str_node, js_node in js_pre_nodes.items():
        js_node = _obj(js_node)
        str_node_sha = _lineage_sha256({"sha256": js_node.get("binary_sha256")})
        n_node_cv = _int(js_node.get("public_cv"))
        n_node_wm = _int(js_node.get("watermark"))
        if not isinstance(str_node, str) or not str_node:
            v_pre_bad.append("空节点 ID")
        elif str_node_sha not in (str_exp_old, str_exp_new):
            v_pre_bad.append(f"{str_node}: binary_sha256 非 supplied 身份")
        elif n_node_cv != 11:
            v_pre_bad.append(f"{str_node}: public_cv={js_node.get('public_cv')!r}")
        elif n_node_wm is None or n_node_wm < 1 or n_node_wm > 11:
            v_pre_bad.append(f"{str_node}: watermark={js_node.get('watermark')!r}")
        else:
            set_pre_identity.add(str_node_sha)
    b_both_ids = str_exp_old != str_exp_new and set_pre_identity == {str_exp_old, str_exp_new}
    _check(v_checks, "preactivation_nodes",
           isinstance(js_pre.get("nodes"), dict) and len(js_pre_nodes) == 3
           and not v_pre_bad and b_both_ids,
           f"节点数={len(js_pre_nodes)} 身份={sorted(s[:8] for s in set_pre_identity)} "
           f"异常={'; '.join(v_pre_bad[:5])}")
    _check(v_checks, "preactivation_no_cv13_committed",
           js_pre.get("cv13_committed") is False, f"cv13_committed={js_pre.get('cv13_committed')!r}")
    _check(v_checks, "preactivation_no_apply_halt",
           js_pre.get("apply_halted") is False, f"apply_halted={js_pre.get('apply_halted')!r}")

    # 激活后：已提交激活条目索引/任期为正；同一组有效节点 ID，每节点为新 SHA、public_cv 仍 11、
    # 仅持久水位 13，并在重启后保持。
    js_act = _obj(js_data.get("activation"))
    n_entry_index = _int(js_act.get("committed_entry_index"))
    n_entry_term = _int(js_act.get("committed_entry_term"))
    _check(v_checks, "activation_committed",
           n_entry_index is not None and n_entry_index > 0
           and n_entry_term is not None and n_entry_term > 0,
           f"entry_index={js_act.get('committed_entry_index')!r} "
           f"entry_term={js_act.get('committed_entry_term')!r}")
    js_act_nodes = _obj(js_act.get("nodes"))
    str_expected_new = str_exp_new if str_exp_new else str_new
    v_act_bad = []
    for str_node, js_node in js_act_nodes.items():
        js_node = _obj(js_node)
        str_node_sha = _lineage_sha256({"sha256": js_node.get("binary_sha256")})
        if not isinstance(str_node, str) or not str_node:
            v_act_bad.append("空节点 ID")
        elif str_node not in js_pre_nodes or not isinstance(js_pre_nodes.get(str_node), dict):
            v_act_bad.append(f"{str_node}: 不在激活前节点集合")
        elif not str_expected_new or str_node_sha != str_expected_new:
            v_act_bad.append(f"{str_node}: binary_sha256 非 new 身份")
        elif _int(js_node.get("public_cv")) != 11:
            v_act_bad.append(f"{str_node}: public_cv={js_node.get('public_cv')!r}")
        elif _int(js_node.get("watermark")) != 13:
            v_act_bad.append(f"{str_node}: watermark={js_node.get('watermark')!r}")
        elif js_node.get("restart_persisted") is not True:
            v_act_bad.append(f"{str_node}: restart_persisted={js_node.get('restart_persisted')!r}")
    _check(v_checks, "activation_nodes_persisted",
           isinstance(js_act.get("nodes"), dict) and len(js_act_nodes) == 3 and not v_act_bad,
           f"节点数={len(js_act_nodes)} 异常={'; '.join(v_act_bad[:5])}")

    # 旧读者负例（彼此独立）：
    # - 激活前水位下、已达提交但本地水位 1..11：须给出**真实 apply 阶段版本停机**事件证据
    #   （event=engine.apply_halted、op=lineage_activate_write_v2、index 与激活条目一致、
    #   supported_command_version=11）；required_cv=13 独立取自已提交目标。不能只给 exit/503。
    #   可选地要求正目标坐标一致（index/term）。
    # - 持久 13：须给出**显式启动拒绝**事件（event=engine.command_version_rejected、
    #   phase=startup、required 13/supported 11），durable watermark=13 且 ready=False；旧服务端
    #   可能从不绑定，故 `ready_status` 缺失可接受；若存在须是严格整数 HTTP 码非 200（非仅 503）。
    js_reader = _obj(js_data.get("old_reader_negative"))
    js_before = _obj(js_reader.get("before_watermark"))
    n_local_wm = _int(js_before.get("local_watermark"))
    js_halt_evt = _obj(js_before.get("apply_halted_event"))
    n_halt_index = _int(js_halt_evt.get("index"))
    b_halt_match = (n_entry_index is not None and n_halt_index == n_entry_index)
    js_before_target = _obj(js_before.get("target"))
    n_target_index = _int(js_before_target.get("entry_index"))
    n_target_term = _int(js_before_target.get("entry_term"))
    b_target_correlated = (n_target_index is not None and n_target_term is not None
                           and n_target_index == n_entry_index and n_target_term == n_entry_term)
    _check(v_checks, "old_before_watermark_binary",
           _lineage_sha256({"sha256": js_before.get("binary_sha256")}) == str_exp_old
           and bool(str_exp_old),
           f"binary_sha256={js_before.get('binary_sha256')!r} 期望 old={str_exp_old[:12]}")
    _check(v_checks, "old_before_watermark_apply_halt",
           js_before.get("expected_target_committed") is True
           and n_local_wm is not None and 1 <= n_local_wm <= 11
           and _int(js_before.get("required_cv")) == 13
           and js_halt_evt.get("event") == "engine.apply_halted"
           and js_halt_evt.get("op") == "lineage_activate_write_v2"
           and b_halt_match
           and _int(js_halt_evt.get("supported_command_version")) == 11
           and b_target_correlated,
           f"committed={js_before.get('expected_target_committed')!r} "
           f"local_watermark={js_before.get('local_watermark')!r} "
           f"required={js_before.get('required_cv')!r} event={js_halt_evt.get('event')!r} "
           f"op={js_halt_evt.get('op')!r} index={js_halt_evt.get('index')!r}/{n_entry_index!r} "
           f"supported={js_halt_evt.get('supported_command_version')!r} "
           f"target={n_target_index!r}/{n_target_term!r}")
    js_durable = _obj(js_reader.get("durable_13"))
    js_start_evt = _obj(js_durable.get("startup_event"))
    n_ready = _int(js_durable.get("ready_status"))
    b_ready = (js_durable.get("ready") is False
               and ("ready_status" not in js_durable
                    or (n_ready is not None and 100 <= n_ready <= 599 and n_ready != 200)))
    _check(v_checks, "old_durable_13_binary",
           _lineage_sha256({"sha256": js_durable.get("binary_sha256")}) == str_exp_old
           and bool(str_exp_old),
           f"binary_sha256={js_durable.get('binary_sha256')!r} 期望 old={str_exp_old[:12]}")
    _check(v_checks, "old_durable_13_startup_rejected",
           js_durable.get("startup_rejected") is True
           and js_start_evt.get("event") == "engine.command_version_rejected"
           and js_start_evt.get("phase") == "startup"
           and _int(js_start_evt.get("required_command_version")) == 13
           and _int(js_start_evt.get("supported_command_version")) == 11
           and _int(js_durable.get("watermark")) == 13
           and b_ready,
           f"startup_rejected={js_durable.get('startup_rejected')!r} "
           f"event={js_start_evt.get('event')!r} phase={js_start_evt.get('phase')!r} "
           f"required={js_start_evt.get('required_command_version')!r} "
           f"supported={js_start_evt.get('supported_command_version')!r} "
           f"watermark={js_durable.get('watermark')!r} ready={js_durable.get('ready')!r} "
           f"ready_status={js_durable.get('ready_status')!r}")

    # 换主正向：不同、均在名册内的领导者；一次**选举后**新写入（新 id 与 checksum）已确认且
    # 3 副本可读，并与选举前基线 id 明确不同（3 副本本身不等于“新”）。
    js_failover = _obj(js_data.get("failover"))
    str_before = js_failover.get("leader_before")
    str_after = js_failover.get("leader_after")
    v_cohort = js_failover.get("cohort")
    _check(v_checks, "failover_distinct_leaders",
           isinstance(v_cohort, list) and len(v_cohort) == 3
           and all(isinstance(node, str) and node for node in v_cohort)
           and set(v_cohort) == set(js_act_nodes)
           and isinstance(str_before, str) and isinstance(str_after, str)
           and bool(str_before) and bool(str_after) and str_before != str_after
           and str_before in v_cohort and str_after in v_cohort,
           f"before={str_before!r} after={str_after!r} cohort={v_cohort!r}")
    js_new_obj = _obj(js_failover.get("new_object"))
    str_obj_sha = _lineage_sha256(js_new_obj)
    str_new_id = js_new_obj.get("blob_id")
    str_base_id = js_failover.get("baseline_object_id")
    _check(v_checks, "failover_new_write",
           isinstance(str_new_id, str) and bool(str_new_id)
           and isinstance(str_base_id, str) and bool(str_base_id) and str_new_id != str_base_id
           and bool(str_obj_sha)
           and js_new_obj.get("acknowledged") is True
           and _int(js_new_obj.get("replicas_verified")) == 3,
           f"blob_id={str_new_id!r} baseline={str_base_id!r} sha={str_obj_sha[:12]} "
           f"ack={js_new_obj.get('acknowledged')!r} "
           f"replicas={js_new_obj.get('replicas_verified')!r}")
    return v_checks


# 注意：`validate_lineage_activation_v1` 是**离线候选**校验，刻意**不**登记于此目录，也不进
# K_CASES/K_PROBES：尚无生产 producer 或已验证旧产物，登记会隐含实时执行路径。它由合成夹具直接
# 调用，等 future collector 与发布裁决就位后再单独接入。


def _cvc_sha(js_value) -> str:
    """严格小写 64 位 SHA-256；否则空串（拒绝大小写混用/非字符串/长度不符）。"""
    return _lineage_lower_hex(js_value)


def _cvc_bool(js_value) -> bool:
    return js_value is True


def _cvc_uint(js_value) -> int | None:
    if isinstance(js_value, bool) or not isinstance(js_value, int):
        return None
    return js_value if js_value > 0 else None


def _cvc_nonneg_int(js_value) -> int | None:
    """配置索引允许 0（proto3 默认值在首次配置变更前合法省略）。"""
    if isinstance(js_value, bool) or not isinstance(js_value, int):
        return None
    return js_value if js_value >= 0 else None


def _cvc_conf_index(js_value) -> int | None:
    """缺失按 proto3 默认值 0 解释；仅非负整数有效。"""
    if js_value is None:
        return 0
    return _cvc_nonneg_int(js_value)


def _cvc_stage_status(js_data: dict, str_name: str) -> str:
    js_stages = js_data.get("stages")
    if not isinstance(js_stages, dict):
        return ""
    js_stage = js_stages.get(str_name)
    if not isinstance(js_stage, dict):
        return ""
    return js_stage.get("status") if isinstance(js_stage.get("status"), str) else ""


def _cvc_nodes_ok(js_nodes, v_expected: list[str]) -> bool:
    return (isinstance(js_nodes, dict) and sorted(js_nodes) == sorted(v_expected))


def validate_collection_cv_upgrade(js_data: dict, js_expected: dict) -> list[dict]:
    """P0 采集工作流 cv16→cv22 耐久发布产物的**严格结构校验**。

    只校验证据形状与判别字段，不替代真实执行。要求：

    - 完整期望身份：基线提交、old/new 二进制 SHA、旧/新命令版本；任一缺失/不符即失败；
    - 六个必需阶段全部 `settled`，缺阶段或未 settled 一律失败；
    - 混合版本拒绝必须是**真实 HTTP 业务拒绝**（`cluster_version_too_old`），且以
      `sp_raft_propose_appended_entries_total` 的 0 增量 + 普通写正增量证明“未 append”，
      成员配置索引不得变化（无 promote）；capability/404/参数校验不足以通过；
    - cv17..cv22 每档都有真实 HTTP 记录与最终全节点水位 22；
    - 回执 `record_seq` 在换新 Idempotency-Key 重放后保持不变，AL qualified_count=1，
      且只追加一条 recollection 记录（不重复计分）；
    - 快照安装以 Leader 的安装应答 + victim 离线边界 + victim 本地快照项/应用边界取证；
      安装术语义必须等于源导出 term（不读应答 term，因为事件没有该字段）；
    - 换主后新写可读、重启后配置/水位/回执/对象可读；
    - 凭据已脱敏。
    """
    v_checks: list[dict] = []

    def check(str_name: str, b_ok: bool, str_detail: str) -> None:
        _check(v_checks, str_name, b_ok, str_detail)

    def obj(js_value) -> dict:
        return js_value if isinstance(js_value, dict) else {}

    js_data = obj(js_data)
    js_expected = obj(js_expected)

    check("scope", js_data.get("scope") == "collection-cv-upgrade",
          f"scope={js_data.get('scope')!r}")

    str_expect_commit = js_expected.get("baseline_commit")
    str_commit = js_data.get("baseline_commit")
    check("baseline_commit",
          isinstance(str_expect_commit, str) and len(str_expect_commit) == 40
          and all(ch in "0123456789abcdef" for ch in str_expect_commit)
          and str_commit == str_expect_commit,
          f"artifact={str_commit!r} expected={str_expect_commit!r}")

    js_bins = obj(js_data.get("binaries"))
    js_old = obj(js_bins.get("old"))
    js_new = obj(js_bins.get("new"))
    str_expect_old = _cvc_sha(js_expected.get("old_sha256"))
    str_expect_new = _cvc_sha(js_expected.get("current_sha256"))
    str_old = _cvc_sha(js_old.get("sha256"))
    str_new = _cvc_sha(js_new.get("sha256"))
    check("binaries_present",
          bool(str_old) and bool(str_new) and bool(str_expect_old) and bool(str_expect_new)
          and str_old != str_new,
          f"old={str_old[:12]} new={str_new[:12]} 期望={str_expect_old[:12]}/"
          f"{str_expect_new[:12]}")
    check("binaries_match_expected",
          bool(str_expect_old) and bool(str_expect_new)
          and str_old == str_expect_old and str_new == str_expect_new,
          f"old={str_old[:12]} new={str_new[:12]}")
    n_expect_old_cv = js_expected.get("old_command_version")
    n_expect_new_cv = js_expected.get("new_command_version")
    check("binaries_command_versions",
          n_expect_old_cv == k_collection_old_cv
          and n_expect_new_cv == k_collection_new_cv
          and js_old.get("command_version") == n_expect_old_cv
          and js_new.get("command_version") == n_expect_new_cv,
          f"old={js_old.get('command_version')!r} new={js_new.get('command_version')!r} "
          f"期望={n_expect_old_cv!r}/{n_expect_new_cv!r}")
    str_expect_candidate = _cvc_sha(js_expected.get("candidate_sha256"))
    check("candidate_sha_pinned",
          bool(str_expect_candidate)
          and _cvc_sha(js_data.get("candidate_sha256")) == str_expect_candidate
          and str_expect_candidate == str_new,
          f"artifact={js_data.get('candidate_sha256')!r} "
          f"expected={str_expect_candidate[:12]} new={str_new[:12]}")

    # ---- 阶段完整性：缺阶段或未 settled 都不能通过 -----------------------
    js_stages = obj(js_data.get("stages"))
    v_stage_bad = []
    for str_stage in k_collection_required_stages:
        str_status = _cvc_stage_status(js_data, str_stage)
        if str_status != "settled":
            js_stage = obj(js_stages.get(str_stage))
            v_stage_bad.append(f"{str_stage}={str_status or 'missing'}"
                               + (f"({js_stage.get('reason')})"
                                  if js_stage.get("reason") else ""))
    check("stages_settled", not v_stage_bad, "; ".join(v_stage_bad[:8]))
    v_unknown = sorted(set(js_stages) - set(k_collection_stage_names))
    check("stages_known", not v_unknown, f"未知阶段={v_unknown[:8]}")

    # ---- 旧集群：真实逐节点 Membership/身份/水位 -------------------------
    js_old_cluster = obj(js_data.get("old_cluster"))
    js_old_nodes = obj(js_old_cluster.get("nodes"))
    v_old_bad = []
    v_old_conf = []
    v_old_watermarks = []
    if not _cvc_nodes_ok(js_old_nodes, k_nodes):
        v_old_bad.append(f"节点集合={sorted(js_old_nodes)}")
    for str_node in k_nodes:
        js_node = obj(js_old_nodes.get(str_node))
        js_membership = obj(js_node.get("membership"))
        v_voters = js_membership.get("voters")
        n_conf = _cvc_conf_index(js_membership.get("conf_index"))
        n_committed = _cvc_conf_index(js_membership.get("committed_conf_index"))
        n_watermark = _cvc_uint(js_node.get("watermark"))
        if _cvc_sha(js_node.get("binary_sha256")) != str_expect_old:
            v_old_bad.append(f"{str_node}: binary_sha256")
        elif js_node.get("command_version") != k_collection_old_cv:
            v_old_bad.append(f"{str_node}: command_version={js_node.get('command_version')!r}")
        elif not isinstance(v_voters, list) or sorted(v_voters) != sorted(k_nodes):
            v_old_bad.append(f"{str_node}: voters={v_voters!r}")
        elif js_membership.get("learners") != []:
            v_old_bad.append(f"{str_node}: learners={js_membership.get('learners')!r}")
        elif n_conf is None or n_committed is None or n_conf != n_committed:
            v_old_bad.append(f"{str_node}: conf={n_conf!r}/{n_committed!r}")
        elif js_membership.get("leader_id") not in k_nodes:
            v_old_bad.append(f"{str_node}: leader_id={js_membership.get('leader_id')!r}")
        elif n_watermark is None or n_watermark > k_collection_old_cv:
            v_old_bad.append(f"{str_node}: watermark={n_watermark!r}")
        else:
            v_old_conf.append(n_conf)
            v_old_watermarks.append(n_watermark)
    check("old_cluster_identity", not v_old_bad, "; ".join(v_old_bad[:8]))
    check("old_cluster_membership_agree",
          js_old_cluster.get("membership_agree") is True
          and bool(v_old_conf) and len(set(v_old_conf)) == 1,
          f"membership_agree={js_old_cluster.get('membership_agree')!r} "
          f"conf={v_old_conf!r}")
    check("old_cluster_watermark",
          bool(v_old_watermarks) and len(set(v_old_watermarks)) == 1,
          f"watermarks={v_old_watermarks!r}")

    # ---- 混合版本：真实业务拒绝 + 未 append + 无 promote -----------------
    js_mixed = obj(js_data.get("mixed"))
    js_versions = obj(js_mixed.get("node_versions"))
    v_values = [js_versions.get(str_node) for str_node in k_nodes]
    v_voters = js_mixed.get("voters")
    str_old_member = js_mixed.get("old_member")
    check("mixed_identity",
          _cvc_nodes_ok(js_versions, k_nodes)
          and set(v_values) == {k_collection_old_cv, k_collection_new_cv}
          and isinstance(v_voters, list) and sorted(v_voters) == sorted(k_nodes)
          and js_mixed.get("learners") == []
          and str_old_member in k_nodes
          and js_versions.get(str_old_member) == k_collection_old_cv
          and js_mixed.get("all_three_live") is True
          and js_mixed.get("old_member_online") is True,
          f"versions={js_versions!r} voters={v_voters!r} old_member={str_old_member!r} "
          f"all_live={js_mixed.get('all_three_live')!r} "
          f"old_online={js_mixed.get('old_member_online')!r}")
    js_old_membership = obj(js_mixed.get("old_member_membership"))
    check("mixed_old_identity_observed",
          js_old_membership.get("command_version") == k_collection_old_cv
          and isinstance(js_old_membership.get("voters"), list)
          and sorted(js_old_membership.get("voters")) == sorted(k_nodes),
          f"old_membership={js_old_membership!r}")
    check("mixed_leader_new",
          js_mixed.get("leader") in k_nodes
          and js_mixed.get("leader_command_version") == k_collection_new_cv
          and _cvc_uint(js_mixed.get("leader_term")) is not None,
          f"leader={js_mixed.get('leader')!r} "
          f"cv={js_mixed.get('leader_command_version')!r} "
          f"term={js_mixed.get('leader_term')!r}")
    js_reject = obj(js_mixed.get("rejection"))
    check("mixed_rejection_business",
          js_reject.get("rejected") is True
          and js_reject.get("code") == "cluster_version_too_old"
          and js_reject.get("status") == 503,
          f"rejected={js_reject.get('rejected')!r} code={js_reject.get('code')!r} "
          f"status={js_reject.get('status')!r}")
    js_no_append = obj(js_mixed.get("no_append"))
    n_term_before = _cvc_uint(js_no_append.get("term_before"))
    n_term_after = _cvc_uint(js_no_append.get("term_after"))
    # 每个已认证请求都会提交一帧 touch_web_session（文档化认证开销）。判据是
    # **观测量**：只读认证 +1、允许普通写 +2（业务 +1）、被拒 create raw +1 且
    # 业务增量 0；不是把 raw 1 硬编码成通过。
    check("mixed_no_append",
          js_no_append.get("metric") == k_propose_appended_metric
          and js_no_append.get("leader") == js_mixed.get("leader")
          and n_term_before is not None and n_term_before == n_term_after
          and js_no_append.get("auth_only_delta") == 1
          and js_no_append.get("business_write_raw_delta") == 2
          and js_no_append.get("business_write_business_delta") == 1
          and js_no_append.get("rejected_raw_delta") == 1
          and js_no_append.get("business_append_delta") == 0,
          f"metric={js_no_append.get('metric')!r} leader={js_no_append.get('leader')!r} "
          f"term={n_term_before!r}/{n_term_after!r} "
          f"auth={js_no_append.get('auth_only_delta')!r} "
          f"write={js_no_append.get('business_write_raw_delta')!r}/"
          f"{js_no_append.get('business_write_business_delta')!r} "
          f"reject={js_no_append.get('rejected_raw_delta')!r} "
          f"business={js_no_append.get('business_append_delta')!r}")
    js_no_promote = obj(js_mixed.get("no_promote"))
    v_promote = [js_no_promote.get(str_key) for str_key in (
        "conf_index_before", "conf_index_after",
        "committed_conf_index_before", "committed_conf_index_after")]
    check("mixed_no_promote",
          all(_cvc_conf_index(value) is not None for value in v_promote)
          and len(set(v_promote)) == 1,
          f"conf={v_promote!r}")
    js_no_mutation = obj(js_mixed.get("no_mutation"))
    js_listing_before = obj(js_no_mutation.get("listing_before"))
    js_listing_after = obj(js_no_mutation.get("listing_after"))
    check("mixed_no_mutation",
          js_no_mutation.get("listing_unchanged") is True
          and isinstance(js_listing_before.get("ids"), list)
          and isinstance(js_listing_after.get("ids"), list)
          and js_listing_before == js_listing_after,
          f"no_mutation={js_no_mutation!r}")

    # ---- cv17..22 真实写入 + 全节点水位 22 -------------------------------
    js_writes = obj(js_data.get("writes"))
    v_write_bad = []
    for n_cv in range(17, 23):
        js_write = obj(js_writes.get(f"cv{n_cv}"))
        n_status = js_write.get("status")
        if not isinstance(n_status, int) or not 200 <= n_status <= 299:
            v_write_bad.append(f"cv{n_cv}: status={n_status!r}")
        elif not isinstance(js_write.get("operation"), str) or not js_write.get("operation"):
            v_write_bad.append(f"cv{n_cv}: operation")
        elif not isinstance(js_write.get("record_id"), str) or not js_write.get("record_id"):
            v_write_bad.append(f"cv{n_cv}: record_id")
    js_cv19 = obj(js_writes.get("cv19"))
    if not (_cvc_sha(js_cv19.get("source_plan_sha256")) and
            js_cv19.get("source_plan_prepared_on_cv16") is True):
        v_write_bad.append("cv19: source plan pin/准备阶段")
    js_cv22 = obj(js_writes.get("cv22"))
    if not (_cvc_uint(js_cv22.get("reported_attempt_count")) is not None
            and js_cv22.get("coverage") in ("complete", "partial")):
        v_write_bad.append("cv22: reported_done 汇总")
    check("all_new_writes", not v_write_bad, "; ".join(v_write_bad[:8]))
    js_all_new = obj(js_data.get("all_new"))
    js_all_new_nodes = obj(js_all_new.get("nodes"))
    v_new_bad = []
    v_new_watermarks = []
    for str_node in k_nodes:
        js_node = obj(js_all_new_nodes.get(str_node))
        n_watermark = _cvc_uint(js_node.get("watermark"))
        if _cvc_sha(js_node.get("binary_sha256")) != str_expect_new:
            v_new_bad.append(f"{str_node}: binary")
        elif js_node.get("command_version") != k_collection_new_cv:
            v_new_bad.append(f"{str_node}: cv={js_node.get('command_version')!r}")
        elif n_watermark != k_collection_new_cv:
            v_new_bad.append(f"{str_node}: watermark={n_watermark!r}")
        else:
            v_new_watermarks.append(n_watermark)
    check("all_new_identity", not v_new_bad, "; ".join(v_new_bad[:8]))
    check("all_new_watermark",
          js_all_new.get("membership_agree") is True
          and len(v_new_watermarks) == len(k_nodes)
          and len(set(v_new_watermarks)) == 1,
          f"watermarks={v_new_watermarks!r} "
          f"membership_agree={js_all_new.get('membership_agree')!r}")

    # ---- 回执/AL 恰好一次 ------------------------------------------------
    js_feedback = obj(js_data.get("feedback"))
    n_record_seq = _cvc_uint(js_feedback.get("record_seq"))
    js_origin = obj(js_feedback.get("origin"))
    js_replay = obj(js_feedback.get("replay"))
    js_ledger = obj(js_feedback.get("ledger"))
    check("feedback_identity",
          n_record_seq is not None
          and isinstance(js_feedback.get("plan_id"), str) and js_feedback.get("plan_id")
          and _cvc_uint(js_feedback.get("revision")) is not None
          and isinstance(js_origin.get("collection_task_id"), str)
          and isinstance(js_origin.get("closure_id"), str)
          and isinstance(js_origin.get("collection_batch_id"), str),
          f"record_seq={n_record_seq!r} plan_id={js_feedback.get('plan_id')!r} "
          f"origin={js_origin!r}")
    check("feedback_qualified_once",
          js_feedback.get("qualified_count_before") == 0
          and js_feedback.get("qualified_count_after") == 1,
          f"before={js_feedback.get('qualified_count_before')!r} "
          f"after={js_feedback.get('qualified_count_after')!r}")
    js_artifact_pin = obj(js_feedback.get("artifact"))
    str_artifact_sha = _cvc_sha(js_feedback.get("artifact_sha256"))
    check("feedback_artifact_pin",
          bool(str_artifact_sha)
          and isinstance(js_artifact_pin.get("package_id"), str)
          and js_artifact_pin.get("package_id")
          and _cvc_uint(js_artifact_pin.get("version")) is not None
          and _cvc_sha(js_artifact_pin.get("manifest_digest"))
          and isinstance(js_artifact_pin.get("path"), str)
          and js_artifact_pin.get("path")
          and js_artifact_pin.get("sha256") == str_artifact_sha,
          f"pin={js_artifact_pin!r} sha={str_artifact_sha[:12]}")
    check("feedback_replay_sticky",
          js_replay.get("new_idempotency_key") is True
          and js_replay.get("record_seq") == n_record_seq
          and js_replay.get("qualified_count") == 1
          and js_replay.get("recollection_records") == 1
          and js_replay.get("same_origin") is True
          and js_replay.get("same_artifact_sha256") is True
          and js_replay.get("first_receipt_artifact_sha256") == str_artifact_sha
          and js_replay.get("replay_receipt_artifact_sha256") == str_artifact_sha,
          f"replay={js_replay!r}")
    n_records_before = _cvc_nonneg_int(js_ledger.get("records_before"))
    check("feedback_no_duplicate_credit",
          n_records_before is not None
          and js_ledger.get("records_after") == n_records_before + 1
          and js_ledger.get("duplicate_credit") is False,
          f"ledger={js_ledger!r}")

    # ---- 快照安装：本地边界 + 术语义 ------------------------------------
    js_snapshot = obj(js_data.get("snapshot"))
    js_export = obj(js_snapshot.get("source_export"))
    n_export_index = _cvc_uint(js_export.get("index"))
    n_export_term = _cvc_uint(js_export.get("term"))
    n_receipt_commit = _cvc_uint(js_snapshot.get("receipt_commit_index"))
    n_leader_applied_after = _cvc_uint(
        js_snapshot.get("leader_applied_after_fill"))
    str_victim = js_snapshot.get("victim")
    check("snapshot_source_export",
          js_snapshot.get("frozen_before_receipt") is True
          and str_victim in k_nodes
          and js_export.get("event") in k_snapshot_export_events
          and n_export_index is not None and n_export_term is not None
          and n_receipt_commit is not None
          and n_export_index > n_receipt_commit
          and n_leader_applied_after is not None
          and n_leader_applied_after >= n_export_index,
          f"victim={str_victim!r} frozen={js_snapshot.get('frozen_before_receipt')!r} "
          f"event={js_export.get('event')!r} index={n_export_index!r} "
          f"term={n_export_term!r} receipt_commit={n_receipt_commit!r} "
          f"leader_applied_after={n_leader_applied_after!r}")
    js_offline = obj(js_snapshot.get("victim_offline"))
    n_offline_last = _cvc_uint(js_offline.get("last_index"))
    check("snapshot_victim_gap",
          js_offline.get("strictly_below") is True
          and n_offline_last is not None and n_export_index is not None
          and n_offline_last < n_export_index
          and n_receipt_commit is not None and n_offline_last < n_receipt_commit,
          f"last_index={n_offline_last!r} export_index={n_export_index!r} "
          f"receipt_commit={n_receipt_commit!r} "
          f"strictly_below={js_offline.get('strictly_below')!r}")
    js_install = obj(js_snapshot.get("install_ack"))
    n_install_index = js_install.get("snapshot_index")
    check("snapshot_install_ack",
          js_install.get("event") == k_snapshot_install_event
          and js_install.get("peer") == str_victim
          and js_install.get("node_id") in k_nodes
          and js_install.get("node_id") != str_victim
          and isinstance(n_install_index, int)
          and n_export_index is not None and n_install_index == n_export_index
          and isinstance(js_install.get("chunked"), bool),
          f"ack={js_install!r} export_index={n_export_index!r}")
    js_after = obj(js_snapshot.get("victim_after"))
    check("snapshot_local_boundary",
          js_after.get("snapshot_index") is not None
          and n_export_index is not None
          and js_after.get("snapshot_index") == n_install_index
          and js_after.get("snapshot_index") == n_export_index
          and js_after.get("snapshot_term") == n_export_term
          and js_after.get("last_applied") is not None
          and js_after.get("last_applied") >= js_after.get("snapshot_index", 0)
          and js_after.get("local_receipt_readable") is True
          and js_after.get("local_qualified_count") == 1
          and js_after.get("local_artifact_matches") is True,
          f"after={js_after!r} export_index={n_export_index!r} "
          f"export_term={n_export_term!r}")
    check("snapshot_term_semantics",
          js_snapshot.get("term_matches_source_export") is True
          and js_snapshot.get("self_export_disabled") is True,
          f"term_matches={js_snapshot.get('term_matches_source_export')!r} "
          f"self_export_disabled={js_snapshot.get('self_export_disabled')!r}")

    # ---- 换主 + 重启 -----------------------------------------------------
    js_failover = obj(js_data.get("failover"))
    str_before = js_failover.get("leader_before")
    str_after = js_failover.get("leader_after")
    js_new_obj = obj(js_failover.get("post_failover_write"))
    js_restart = obj(js_failover.get("restart"))
    js_new_replay = obj(js_failover.get("new_leader_replay"))
    check("failover_distinct",
          str_before in k_nodes and str_after in k_nodes and str_before != str_after,
          f"before={str_before!r} after={str_after!r}")
    check("failover_new_leader_replay",
          js_new_replay.get("record_seq") == n_record_seq
          and js_new_replay.get("receipt_artifact_matches") is True
          and js_new_replay.get("ledger_cardinality_matches") is True
          and js_new_replay.get("recollection_records") == 1
          and js_new_replay.get("qualified_count") == 1,
          f"new_leader_replay={js_new_replay!r}")
    check("failover_write",
          isinstance(js_new_obj.get("blob_id"), str) and js_new_obj.get("blob_id")
          and js_new_obj.get("acknowledged") is True
          and js_new_obj.get("replicas_verified") == 3,
          f"write={js_new_obj!r}")
    check("restart",
          js_restart.get("all_ready") is True
          and js_restart.get("watermark") == k_collection_new_cv
          and js_restart.get("receipt_readable") is True
          and js_restart.get("objects_readable") is True,
          f"restart={js_restart!r}")

    # ---- 旧二进制拒绝重开（可选，但出现就必须 settled 且严格） -----------
    js_reopen = obj(js_data.get("old_reopen"))
    str_reopen_status = _cvc_stage_status(js_data, "old-cv16-reopen-rejected")
    if js_reopen and str_reopen_status == "settled":
        js_startup = obj(js_reopen.get("startup_event"))
        check("old_reopen_rejected",
              js_reopen.get("rejected") is True
              and js_reopen.get("required_command_version") == k_collection_new_cv
              and js_reopen.get("supported_command_version") == k_collection_old_cv
              and js_startup.get("event") == "engine.command_version_rejected",
              f"rejected={js_reopen.get('rejected')!r} "
              f"required={js_reopen.get('required_command_version')!r} "
              f"supported={js_reopen.get('supported_command_version')!r} "
              f"event={js_startup.get('event')!r}")
    elif js_reopen and str_reopen_status not in ("blocked",):
        check("old_reopen_rejected", False,
              f"可选阶段状态非法：{str_reopen_status!r}")

    check("credentials_redacted", js_data.get("credentials_redacted") is True,
          f"credentials_redacted={js_data.get('credentials_redacted')!r}")
    return v_checks


K_VALIDATORS = {
    "n-1-to-current": validate_drill,
    "n-2-to-current": validate_drill,
    "current-only": validate_current_only,
    "snapshot-format": validate_snapshot_format,
    "cv-watermark": validate_cv_watermark,
    "direct-voter": validate_direct_voter,
    "cold-rollback": validate_cold_rollback,
    "collection-cv-upgrade": validate_collection_cv_upgrade,
}


def validate_case(js_case: CaseSpec, result: CommandResult, path_artifact: Path,
                  js_expected: dict) -> list[dict]:
    v_checks: list[dict] = []
    _check(v_checks, "exit_code", result.n_code == 0, f"退出码 {result.n_code}")
    if result.n_code != 0:
        return v_checks
    js_data, str_error = _read_artifact(path_artifact)
    if js_data is None:
        _check(v_checks, "artifact", False, str_error)
        return v_checks
    _check(v_checks, "artifact", True, str(path_artifact))
    v_checks.extend(K_VALIDATORS[js_case.str_name](js_data, js_expected))
    return v_checks


# ---------------------------------------------------------------------------
# 三节点/四节点探针现场（只依赖标准库；供 --probe 使用）
# ---------------------------------------------------------------------------

def _library_path() -> str:
    """本仓库依赖装在 $HOME/opt；只追加实际存在且尚未出现的目录。"""
    v_dirs = [os.environ.get("SP_GRPC_LIB_DIR",
                             str(Path.home() / "opt" / "sp-grpc" / "lib")),
              os.environ.get("SP_ROCKSDB_LIB_DIR",
                             str(Path.home() / "opt" / "rocksdb-8.9" / "lib"))]
    v_existing = [str_dir for str_dir in os.environ.get("LD_LIBRARY_PATH", "").split(":")
                  if str_dir]
    for str_dir in reversed(v_dirs):
        if Path(str_dir).is_dir() and str_dir not in v_existing:
            v_existing.insert(0, str_dir)
    return ":".join(v_existing)


def _child_env(map_extra: dict | None = None) -> dict:
    env = dict(os.environ)
    str_lib = _library_path()
    if str_lib:
        env["LD_LIBRARY_PATH"] = str_lib
    env.update(map_extra or {})
    return env


def free_port() -> int:
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        return int(sock.getsockname()[1])


class ProbeCluster:
    """回环多进程现场：每节点独立目录/端口/二进制，HTTP 用标准库，RPC 只读走 /metrics。"""

    def __init__(self, path_root: Path, map_binary: dict[str, Path], v_nodes: list[str],
                 v_cluster_nodes: list[str] | None = None,
                 map_extra_env: dict | None = None,
                 b_seed_bootstrap: bool = False,
                 map_node_extra: dict | None = None,
                 b_isolate_audit_log: bool = False):
        self.m_path_root = Path(path_root)
        self.map_binary = {str_node: Path(path) for str_node, path in map_binary.items()}
        self.m_v_nodes = list(v_nodes)
        self.map_cluster_nodes = list(v_cluster_nodes or v_nodes)
        self.m_map_extra = dict(map_extra_env or {})
        # 默认 False：既有探针保持原行为。新探针只在“已知的初始空三投票者盘”上
        # 显式 bootstrap；已持久化配置的节点重启不再注入，避免回填未知角色。
        self.m_b_seed_bootstrap = bool(b_seed_bootstrap)
        self.m_b_isolate_audit_log = bool(b_isolate_audit_log)
        self.m_set_seeded: set[str] = set()
        self.m_map_node_extra = {str_node: dict(map_extra)
                                 for str_node, map_extra in (map_node_extra or {}).items()}
        self.m_map_root = {str_node: self.m_path_root / str_node for str_node in v_nodes}
        self.m_map_rpc = {str_node: free_port() for str_node in v_nodes}
        self.m_map_http = {str_node: free_port() for str_node in v_nodes}
        self.m_map_proc: dict[str, subprocess.Popen] = {}
        self.m_map_out = {}
        self.m_map_log_offset: dict[str, int] = {}
        self.m_map_rpc_client: dict[str, object] = {}

    # -- 现场准备 ---------------------------------------------------------
    def _bootstrap_env(self, str_node: str) -> dict:
        map_extra = {"STORAGE_ROOT": str(self.m_map_root[str_node]),
                     "SP_BOOTSTRAP_TOKEN": k_token}
        if self.m_b_isolate_audit_log:
            map_extra["AUDIT_LOG_PATH"] = str(
                self.m_path_root / f"{str_node}-audit.log")
        return _child_env(map_extra)

    def bootstrap_all(self) -> None:
        self.m_path_root.mkdir(parents=True, exist_ok=True)
        for str_node in self.m_v_nodes:
            self.m_map_root[str_node].mkdir(parents=True, exist_ok=True)
            env = self._bootstrap_env(str_node)
            for v_argv in ([str(self.map_binary[str_node]), "bootstrap-project",
                            "upgrade-matrix-demo", "--id", k_project],
                           [str(self.map_binary[str_node]), "bootstrap-token",
                            k_project, "--write"]):
                res = subprocess.run(v_argv, env=env, capture_output=True, text=True,
                                     timeout=120)
                if res.returncode != 0:
                    raise RuntimeError(
                        f"{str_node}: 引导失败 {v_argv[1:]} rc={res.returncode} "
                        f"{res.stderr.strip()[-400:]}")

    def bootstrap_admin(self, str_node: str) -> None:
        """离线创建管理员：写本节点 admin_queue，节点启动后由 Leader 提交。"""
        self._require_stopped(str_node)
        map_extra = {"STORAGE_ROOT": str(self.m_map_root[str_node])}
        if self.m_b_isolate_audit_log:
            map_extra["AUDIT_LOG_PATH"] = str(
                self.m_path_root / f"{str_node}-audit.log")
        env = _child_env(map_extra)
        res = subprocess.run(
            [str(self.map_binary[str_node]), "bootstrap-user", k_admin, "--admin",
             "--id", k_admin_id, "--project", k_project, "--write"],
            env=env, input=k_password + "\n", text=True, capture_output=True, timeout=120)
        if res.returncode != 0:
            raise RuntimeError(f"创建管理员失败 rc={res.returncode} "
                               f"{res.stderr.strip()[-400:]}")

    def _endpoints(self) -> str:
        return ",".join(f"{str_node}=127.0.0.1:{self.m_map_rpc[str_node]}"
                        for str_node in self.m_v_nodes)

    def _env_for(self, str_node: str) -> dict:
        path_log = self.m_path_root / f"{str_node}.log"
        map_env = {
            "STORAGE_ROOT": str(self.m_map_root[str_node]),
            "NODE_ID": str_node,
            "CLUSTER_ID": k_cluster_id,
            "CLUSTER_NODES": ",".join(self.map_cluster_nodes),
            "CLUSTER_NODE_ENDPOINTS": self._endpoints(),
            "NODE_RPC_ADDRESS": "127.0.0.1",
            "NODE_RPC_PORT": str(self.m_map_rpc[str_node]),
            "LISTEN_ADDRESS": "127.0.0.1",
            "PORT": str(self.m_map_http[str_node]),
            "LOG_PATH": str(path_log),
            # 探针用项目令牌直连业务面；账号会话只用于 cv=7 管理命令。
            "AUTH_LEGACY_TOKEN_MODE": "shadow",
            "EXPIRE_SWEEP_SECONDS": "2",
            "METRICS_REFRESH_SECONDS": "1",
            "GC_GRACE_SECONDS": "3600",
            **self.m_map_extra,
            **self.m_map_node_extra.get(str_node, {}),
        }
        if self.m_b_isolate_audit_log:
            map_env["AUDIT_LOG_PATH"] = str(
                self.m_path_root / f"{str_node}-audit.log")
        return map_env

    def start(self, str_node: str) -> None:
        if self.alive(str_node):
            return
        self.m_map_root[str_node].mkdir(parents=True, exist_ok=True)
        path_log = self.m_path_root / f"{str_node}.log"
        self.m_map_log_offset[str_node] = (
            path_log.stat().st_size if path_log.exists() else 0)
        path_out = self.m_path_root / f"{str_node}.out"
        h_out = path_out.open("a")
        self.m_map_out[str_node] = h_out
        self._drop_rpc_client(str_node)
        map_env = _child_env(self._env_for(str_node))
        if self.m_b_seed_bootstrap and str_node not in self.m_set_seeded:
            map_env["RAFT_SEED_MODE"] = "bootstrap"
            self.m_set_seeded.add(str_node)
        self.m_map_proc[str_node] = subprocess.Popen(
            [str(self.map_binary[str_node])], env=map_env,
            stdout=h_out, stderr=subprocess.STDOUT, start_new_session=True)

    def start_all(self, v_nodes: list[str] | None = None) -> None:
        for str_node in (v_nodes if v_nodes is not None else self.m_v_nodes):
            self.start(str_node)

    def _require_stopped(self, str_node: str) -> None:
        if self.alive(str_node):
            raise RuntimeError(f"{str_node}: 该操作要求节点停机")

    def stop(self, str_node: str) -> None:
        proc = self.m_map_proc.pop(str_node, None)
        if proc is not None and proc.poll() is None:
            proc.send_signal(signal.SIGTERM)
            try:
                proc.wait(timeout=20)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait(timeout=10)
        self._drop_rpc_client(str_node)
        h_out = self.m_map_out.pop(str_node, None)
        if h_out is not None:
            try:
                h_out.close()
            except OSError:
                pass

    def stop_all(self) -> None:
        for str_node in list(self.m_map_proc):
            self.stop(str_node)
        for h_out in list(self.m_map_out.values()):
            try:
                h_out.close()
            except OSError:
                pass
        self.m_map_out.clear()

    def close(self) -> None:
        self.stop_all()
        for str_node in list(self.m_map_rpc_client):
            self._drop_rpc_client(str_node)

    def alive(self, str_node: str) -> bool:
        proc = self.m_map_proc.get(str_node)
        return proc is not None and proc.poll() is None

    # -- RPC（Membership / term）：只读，用于真实成员身份与任期证据 -----------
    def _drop_rpc_client(self, str_node: str) -> None:
        client = self.m_map_rpc_client.pop(str_node, None)
        if client is not None:
            try:
                client.close()
            except OSError:
                pass

    def _smoke(self):
        str_tests = str(tests_dir())
        if str_tests not in sys.path:
            sys.path.insert(0, str_tests)
        import cluster_membership_smoke  # noqa: PLC0415 - 仅探针现场需要
        return cluster_membership_smoke

    def rpc_client(self, str_node: str, n_timeout: float = 10.0):
        client = self.m_map_rpc_client.get(str_node)
        if client is None:
            smoke = self._smoke()
            client = smoke.GrpcH2C("127.0.0.1", self.m_map_rpc[str_node], n_timeout)
            self.m_map_rpc_client[str_node] = client
        return client

    def _rpc_unary(self, str_node: str, str_path: str, by_message: bytes):
        try:
            return self.rpc_client(str_node).unary(str_path, by_message)
        except (OSError, ConnectionError, ValueError):
            self._drop_rpc_client(str_node)
            return None

    def probe_membership(self, str_node: str, str_as: str | None = None) -> dict | None:
        smoke = self._smoke()
        by_res = self._rpc_unary(str_node, "/sp.rpc.ControlService/Membership",
                                 smoke.pb_membership(str_as or str_node))
        if by_res is None:
            return None
        return smoke.pb_membership_nodes(by_res)

    def probe_term(self, str_node: str, str_as: str | None = None):
        smoke = self._smoke()
        by_res = self._rpc_unary(str_node, "/sp.rpc.RaftTransport/RequestVote",
                                 smoke.pb_request_vote(str_as or str_node, 0))
        if by_res is None:
            return None
        return smoke.pb_first_varint(by_res, 1)

    # -- HTTP / 指标 ------------------------------------------------------
    def http_url(self, str_node: str, str_path: str) -> str:
        return f"http://127.0.0.1:{self.m_map_http[str_node]}{str_path}"

    def request_raw(self, str_node: str, str_method: str, str_path: str,
                    by_body: bytes | None = None, map_headers: dict | None = None,
                    timeout: float = 30.0):
        map_h = dict(map_headers or {})
        if by_body is not None:
            map_h.setdefault("Content-Type", "application/json")
        req = urlrequest.Request(self.http_url(str_node, str_path), data=by_body,
                                 method=str_method, headers=map_h)
        tp_deadline = time.monotonic() + 10.0
        while True:
            try:
                with _opener.open(req, timeout=timeout) as res:
                    return res.status, res.read()
            except urlerror.HTTPError as exc:
                return exc.code, exc.read()
            except (urlerror.URLError, ConnectionError):
                if time.monotonic() >= tp_deadline:
                    raise
                time.sleep(0.1)

    def request(self, str_node: str, str_method: str, str_path: str, js_body=None,
                map_headers: dict | None = None, timeout: float = 30.0):
        by_body = json.dumps(js_body).encode() if js_body is not None else None
        n_status, by_raw = self.request_raw(str_node, str_method, str_path, by_body,
                                            map_headers, timeout)
        try:
            return n_status, (json.loads(by_raw) if by_raw else {})
        except ValueError:
            return n_status, {"raw": by_raw.decode(errors="replace")}

    def status(self, str_node: str, str_path: str) -> int:
        try:
            return self.request(str_node, "GET", str_path, timeout=3)[0]
        except Exception:
            return 0

    def metrics(self, str_node: str) -> dict:
        try:
            n_status, by_text = self.request_raw(str_node, "GET", "/metrics",
                                                 timeout=5)
        except Exception:
            return {}
        if n_status != 200:
            return {}
        map_out = {}
        for str_line in by_text.decode(errors="replace").splitlines():
            if not str_line or str_line.startswith("#"):
                continue
            v_parts = str_line.split()
            if len(v_parts) < 2:
                continue
            try:
                map_out[v_parts[0]] = float(v_parts[1])
            except ValueError:
                continue
        return map_out

    def metric(self, str_node: str, str_name: str):
        return self.metrics(str_node).get(str_name)

    def log_events(self, str_node: str) -> list[dict]:
        path_log = self.m_path_root / f"{str_node}.log"
        if not path_log.exists():
            return []
        by_new = path_log.read_bytes()[self.m_map_log_offset.get(str_node, 0):]
        v_out = []
        for by_line in by_new.splitlines():
            str_line = by_line.decode(errors="replace").strip()
            if not str_line.startswith("{"):
                continue
            try:
                js_data = json.loads(str_line)
            except json.JSONDecodeError:
                continue
            if isinstance(js_data, dict):
                v_out.append(js_data)
        return v_out

    # -- 就绪 / Leader / 水位 --------------------------------------------
    def ready(self, str_node: str):
        try:
            return self.request(str_node, "GET", "/health/ready", timeout=3)
        except Exception:
            return 0, {}

    def wait_ready(self, v_nodes, n_timeout: float = 120.0) -> bool:
        tp_deadline = time.monotonic() + n_timeout
        set_pending = set(v_nodes)
        while time.monotonic() < tp_deadline and set_pending:
            for str_node in list(set_pending):
                if not self.alive(str_node):
                    return False
                if self.ready(str_node)[0] == 200:
                    set_pending.discard(str_node)
            if set_pending:
                time.sleep(0.3)
        return not set_pending

    def wait_leader(self, v_nodes, n_timeout: float = 90.0) -> str | None:
        tp_deadline = time.monotonic() + n_timeout
        while time.monotonic() < tp_deadline:
            v_leaders = [str_node for str_node in v_nodes
                         if self.alive(str_node)
                         and self.metric(str_node, "sp_raft_is_leader") == 1]
            if len(v_leaders) == 1:
                return v_leaders[0]
            time.sleep(0.3)
        return None

    def wait_watermark(self, v_nodes, n_expected: int, n_timeout: float = 60.0) -> bool:
        tp_deadline = time.monotonic() + n_timeout
        while time.monotonic() < tp_deadline:
            v_values = [self.metric(str_node, "sp_commands_max_version") for str_node in v_nodes]
            # 后续 cv=8 上传可将 cv=7 功能启用水位继续抬高；仍要求所有节点完全一致。
            if (v_values and all(value is not None and value >= n_expected for value in v_values)
                    and len(set(v_values)) == 1):
                return True
            time.sleep(0.3)
        return False

    def watermark_report(self, v_nodes) -> dict:
        map_values = {str_node: _as_int(self.metric(str_node, "sp_commands_max_version"))
                      for str_node in v_nodes}
        v_values = list(map_values.values())
        return {"per_node": map_values,
                "value": v_values[0] if v_values else None,
                "all_equal": (bool(v_values) and None not in v_values
                              and len(set(v_values)) == 1)}

    # -- 业务读写 ---------------------------------------------------------
    def upload(self, map_headers: dict, str_node: str, str_key: str,
               by_data: bytes, n_timeout: float = 60.0) -> dict:
        str_sha = hashlib.sha256(by_data).hexdigest()
        tp_deadline = time.monotonic() + n_timeout
        while True:
            n_status, js_body = self.request(
                str_node, "POST", "/v1/uploads",
                {"size": len(by_data), "sha256": str_sha},
                {**map_headers, "Idempotency-Key": str_key}, timeout=10)
            if n_status in (200, 201):
                break
            if n_status == 503 and time.monotonic() < tp_deadline:
                time.sleep(0.2)
                continue
            raise RuntimeError(f"{str_node}: 创建上传失败 status={n_status} "
                               f"body={json.dumps(js_body)[:300]}")
        str_upload = js_body.get("upload_id", "")
        if not str_upload:
            raise RuntimeError(f"{str_node}: 创建上传响应缺少 upload_id：{js_body}")
        n_status, _ = self.request_raw(
            str_node, "PUT", f"/v1/uploads/{str_upload}/parts/0", by_data,
            {**map_headers, "X-Content-SHA256": str_sha}, timeout=30)
        if n_status not in (200, 201):
            raise RuntimeError(f"{str_node}: 上传分片失败 status={n_status}")
        while True:
            n_status, js_done = self.request(
                str_node, "POST", f"/v1/uploads/{str_upload}/complete", {},
                {**map_headers, "Idempotency-Key": str_key + "-complete"}, timeout=30)
            if n_status == 200:
                break
            if (n_status == 409
                    and js_done.get("error", {}).get("code") == "assembly_in_progress"
                    and time.monotonic() < tp_deadline):
                time.sleep(0.2)
                continue
            if n_status == 503 and time.monotonic() < tp_deadline:
                time.sleep(0.2)
                continue
            raise RuntimeError(f"{str_node}: 完成上传失败 status={n_status} "
                               f"body={json.dumps(js_done)[:300]}")
        return {"blob_id": js_done.get("blob_id", ""), "sha256": str_sha,
                "size": len(by_data)}

    def read_blob_raw(self, map_headers: dict, str_node: str, str_blob_id: str):
        return self.request_raw(str_node, "GET", f"/v1/blobs/{str_blob_id}", None,
                               map_headers, timeout=30)

    def read_blob(self, map_headers: dict, str_node: str, str_blob_id: str,
                  n_timeout: float = 30.0) -> tuple[int, bytes]:
        tp_deadline = time.monotonic() + n_timeout
        while True:
            n_status, by_data = self.read_blob_raw(map_headers, str_node, str_blob_id)
            if n_status == 200:
                return n_status, by_data
            if n_status in (404, 403) or time.monotonic() >= tp_deadline:
                return n_status, by_data
            time.sleep(0.3)

    def chunk_path(self, str_node: str, str_sha: str) -> Path:
        return (self.m_map_root[str_node] / "chunks" / str_sha[:2] / str_sha[2:4]
                / (str_sha + ".chunk"))

    def write_objects(self, map_headers: dict, str_node: str, n_count: int,
                      str_phase: str) -> list[dict]:
        v_objects = []
        for n_index in range(n_count):
            str_key = uuid.uuid4().hex
            by_data = hashlib.sha256(f"{str_phase}-{n_index}-{str_key}".encode()).digest() * 64
            js_object = self.upload(map_headers, str_node, str_key, by_data)
            js_object.update(phase=str_phase, data_sha256=hashlib.sha256(by_data).hexdigest())
            v_objects.append(js_object)
        return v_objects

    def verify_objects(self, map_headers: dict, v_objects: list[dict],
                       v_nodes: list[str], n_timeout: float = 30.0) -> list[dict]:
        """逐节点读回正文并核对磁盘块；replicas_verified 按实际可用节点数记账。"""
        v_out = []
        for js_object in v_objects:
            v_read = []
            for str_node in v_nodes:
                n_status, by_data = self.read_blob(map_headers, str_node,
                                                   js_object["blob_id"], n_timeout)
                if n_status == 200 and hashlib.sha256(by_data).hexdigest() == js_object["sha256"]:
                    v_read.append(str_node)
            v_chunks = []
            tp_deadline = time.monotonic() + n_timeout
            while time.monotonic() < tp_deadline:
                v_chunks = [str_node for str_node in v_nodes
                            if self.chunk_path(str_node,
                                               js_object["sha256"]).is_file()]
                if len(v_chunks) == len(v_nodes):
                    break
                time.sleep(0.2)
            js_out = dict(js_object)
            js_out["replica_nodes"] = v_read
            js_out["chunk_nodes"] = v_chunks
            js_out["replicas_verified"] = len(v_read)
            v_out.append(js_out)
        return v_out

    # -- 离线检查 ---------------------------------------------------------
    def inspect_state(self, str_node: str) -> dict:
        self._require_stopped(str_node)
        res = subprocess.run(
            [str(self.map_binary[str_node]), "inspect-state"],
            env=_child_env(self._env_for(str_node)), capture_output=True, text=True,
            timeout=180)
        map_sections: dict = {}
        for str_line in res.stdout.splitlines():
            if ": " not in str_line:
                continue
            str_key, str_value = str_line.split(": ", 1)
            if str_key not in ("meta_state", "snapshot", "raft_log", "blob_gc",
                               "cancel_resolution", "chunk_gc_v2", "membership",
                               "overall"):
                continue
            try:
                map_sections[str_key] = json.loads(str_value)
            except json.JSONDecodeError:
                continue
        if not map_sections or "overall" not in map_sections:
            raise RuntimeError(
                f"{str_node}: inspect-state 未输出可解析分项 rc={res.returncode} "
                f"stdout={res.stdout[-300:]} stderr={res.stderr[-300:]}")
        # 退出码 2 = 检测完成但有异常分项；分项仍可信，由断言决定是否接受。
        if res.returncode not in (0, 2):
            raise RuntimeError(f"{str_node}: inspect-state rc={res.returncode} "
                               f"stderr={res.stderr[-300:]}")
        return map_sections

    def inspect_queue(self, str_node: str) -> dict:
        self._require_stopped(str_node)
        res = subprocess.run(
            [str(self.map_binary[str_node]), "inspect-admin-queue", "--json"],
            env=_child_env(self._env_for(str_node)), capture_output=True, text=True,
            timeout=120)
        for str_line in res.stdout.splitlines():
            str_line = str_line.strip()
            if not str_line.startswith("{"):
                continue
            try:
                js_data = json.loads(str_line)
            except json.JSONDecodeError:
                continue
            if isinstance(js_data, dict) and "entries" in js_data:
                return js_data
        raise RuntimeError(f"{str_node}: inspect-admin-queue 未输出可解析报告 "
                           f"rc={res.returncode} {res.stderr[-300:]}")

    def enqueue_membership(self, str_node: str, v_voters: list[str],
                           v_learners: list[str] = ()) -> dict:
        self._require_stopped(str_node)
        v_argv = [str(self.map_binary[str_node]), "bootstrap-cluster-membership",
                  "--voters", ",".join(v_voters)]
        if v_learners:
            v_argv += ["--learners", ",".join(v_learners)]
        res = subprocess.run(v_argv, env=_child_env(self._env_for(str_node)),
                             capture_output=True, text=True, timeout=120)
        if res.returncode != 0:
            raise RuntimeError(f"{str_node}: 成员变更入队失败 rc={res.returncode} "
                               f"{res.stderr[-400:]}")
        return self.inspect_queue(str_node)

    def copy_root(self, path_dst: Path) -> None:
        if path_dst.exists():
            raise RuntimeError(f"备份目标已存在：{path_dst}")
        shutil.copytree(self.m_path_root, path_dst)

    def wait_until(self, fn_condition, str_message: str, n_timeout: float = 60.0):
        tp_deadline = time.monotonic() + n_timeout
        while time.monotonic() < tp_deadline:
            if fn_condition():
                return
            time.sleep(0.2)
        raise AssertionError(str_message)

    # -- 管理员会话 -------------------------------------------------------
    def try_login_admin(self) -> dict | None:
        for str_node in self.m_v_nodes:
            if not self.alive(str_node):
                continue
            try:
                n_status, js_login = self.request(
                    str_node, "POST", "/v1/auth/login",
                    {"username": k_admin, "password": k_password, "client": "program"},
                    timeout=10)
            except Exception:
                continue
            if n_status != 200 or not js_login.get("session_token"):
                continue
            map_headers = {"Authorization": "Bearer " + js_login["session_token"],
                           "X-Project-ID": k_project}
            n_status, _ = self.request(str_node, "POST", "/v1/auth/project",
                                       {"project_id": k_project}, map_headers, timeout=10)
            if n_status == 200:
                return map_headers
        return None

    def login_admin(self, n_timeout: float = 90.0) -> dict:
        tp_deadline = time.monotonic() + n_timeout
        while time.monotonic() < tp_deadline:
            map_headers = self.try_login_admin()
            if map_headers is not None:
                return map_headers
            time.sleep(0.5)
        raise AssertionError("管理员会话未建立（bootstrap-user 队列未提交或登录被拒）")


def _prepare_root(str_root: str) -> Path:
    if not str_root:
        raise RuntimeError("探针缺少 --root")
    path_root = Path(str_root)
    if path_root.exists() and any(path_root.iterdir()):
        raise RuntimeError(f"探针现场目录必须为空或不存在：{path_root}")
    path_root.mkdir(parents=True, exist_ok=True)
    return path_root


def _upgrade_all(js_cluster: ProbeCluster, path_current: Path,
                 map_extra_env: dict | None = None) -> list[dict]:
    """逐节点停 → 换二进制 → 起 → 就绪；phase 记录每步的节点与摘要。"""
    v_phases = []
    for str_node in js_cluster.m_v_nodes:
        js_cluster.stop(str_node)
        js_cluster.map_binary[str_node] = Path(path_current)
        if map_extra_env:
            js_cluster.m_map_extra.update(map_extra_env)
        js_cluster.start(str_node)
        if not js_cluster.wait_ready(js_cluster.m_v_nodes, 180):
            raise AssertionError(f"{str_node}: 换二进制后集群未就绪")
        str_leader = js_cluster.wait_leader(js_cluster.m_v_nodes, 90)
        if str_leader is None:
            raise AssertionError(f"{str_node}: 换二进制后未选出唯一 Leader")
        v_phases.append({"phase": f"upgrade-{str_node}", "node": str_node,
                         "binary_sha256": binary_identity(path_current)["sha256"],
                         "leader": str_leader})
    return v_phases


def _snapshot_report(js_cluster: ProbeCluster, map_states: dict) -> dict:
    v_nodes = []
    v_overall = []
    for str_node, map_sections in map_states.items():
        js_snapshot = (map_sections or {}).get("snapshot") or {}
        js_overall = (map_sections or {}).get("overall") or {}
        v_overall.append(js_overall.get("status"))
        v_nodes.append({"node": str_node,
                        "status": js_snapshot.get("status"),
                        "format": js_snapshot.get("format"),
                        "records": js_snapshot.get("records"),
                        "files": len(js_snapshot.get("files") or []),
                        "problems": js_snapshot.get("problems") or []})
    v_formats = [js_node["format"] for js_node in v_nodes]
    return {"nodes": v_nodes, "formats": v_formats,
            "has_format_3": k_snapshot_format in v_formats,
            "all_new_healthy": all(js_node["status"] == "healthy"
                                   for js_node in v_nodes),
            "overall_healthy": bool(v_overall) and all(
                str_status == "healthy" for str_status in v_overall),
            "records": max((js_node["records"] or 0) for js_node in v_nodes)
                       if v_nodes else 0}


def _ensure_snapshot(js_cluster: ProbeCluster, map_headers: dict,
                     fn_write_more, n_tries: int = 4) -> tuple[dict, dict]:
    """停机检查快照；没有 format:3 就重启多写几笔再查。返回 (报告, 停机时的分项)。"""
    map_states: dict = {}
    js_report: dict = {}
    for _ in range(n_tries):
        js_cluster.stop_all()
        map_states = {str_node: js_cluster.inspect_state(str_node)
                      for str_node in js_cluster.m_v_nodes}
        js_report = _snapshot_report(js_cluster, map_states)
        if js_report["has_format_3"]:
            return js_report, map_states
        js_cluster.start_all()
        if not js_cluster.wait_ready(js_cluster.m_v_nodes, 180):
            raise AssertionError("追加快照写入前集群未就绪")
        str_leader = js_cluster.wait_leader(js_cluster.m_v_nodes, 90)
        if str_leader is None:
            raise AssertionError("追加快照写入前未选出唯一 Leader")
        fn_write_more(str_leader)
        time.sleep(2.0)
    return js_report, map_states


def _membership_report(map_states: dict) -> dict:
    v_voters = []
    v_learners = []
    v_conf = []
    v_committed = []
    for map_sections in map_states.values():
        js_membership = (map_sections or {}).get("membership") or {}
        v_voters.append(tuple(sorted(js_membership.get("voters") or [])))
        v_learners.append(tuple(sorted(js_membership.get("learners") or [])))
        v_conf.append(js_membership.get("conf_index"))
        v_committed.append(js_membership.get("committed_conf_index"))
    return {"voters": sorted(v_voters[0]) if v_voters else [],
            "learners": sorted(v_learners[0]) if v_learners else [],
            "conf_index": v_conf[0] if v_conf else None,
            "committed_conf_index": v_committed[0] if v_committed else None,
            "nodes_agree": (bool(v_voters) and len(set(v_voters)) == 1
                            and len(set(v_learners)) == 1
                            and len(set(v_conf)) == 1
                            and len(set(v_committed)) == 1)}


# ---------------------------------------------------------------------------
# 探针：current-only
# ---------------------------------------------------------------------------

def probe_current_only(js_evidence: dict, args: argparse.Namespace) -> None:
    path_bin = Path(args.current_bin).resolve()
    path_root = _prepare_root(args.root)
    js_evidence.update(scope="three-node-current",
                       binaries={"current": binary_identity(path_bin)})
    js_cluster = ProbeCluster(path_root, {str_node: path_bin for str_node in k_nodes},
                              list(k_nodes), map_extra_env=k_snapshot_env)
    try:
        js_cluster.bootstrap_all()
        js_cluster.bootstrap_admin("node-1")
        js_cluster.start_all()
        if not js_cluster.wait_ready(k_nodes, 180):
            raise AssertionError(f"当前版本三节点未就绪："
                                 f"{[(n, js_cluster.ready(n)) for n in k_nodes]}")
        str_leader = js_cluster.wait_leader(k_nodes, 90)
        if str_leader is None:
            raise AssertionError("当前版本三节点未选出唯一 Leader")
        js_evidence.update(nodes=list(k_nodes), ready=True, leader=str_leader)
        map_headers = js_cluster.login_admin()
        n_status, js_feature = js_cluster.request(
            str_leader, "POST", "/v1/admin/features/quality-workflow", {},
            {**map_headers, "Idempotency-Key": uuid.uuid4().hex})
        if n_status != 200 or js_feature.get("enabled") is not True:
            raise AssertionError(f"启用 cv=7 命令失败 status={n_status} {js_feature}")
        if not js_cluster.wait_watermark(k_nodes, k_quality_workflow_cv, 90):
            raise AssertionError(f"cv 水位未到 {k_quality_workflow_cv}："
                                 f"{js_cluster.watermark_report(k_nodes)}")
        v_objects = js_cluster.write_objects(map_headers, str_leader, 20, "current-only")
        v_objects = js_cluster.verify_objects(map_headers, v_objects, k_nodes)
        js_evidence.update(objects=v_objects)
        # 水位必须在集群运行时采样：停机检查阶段 /metrics 不可达，不能拿 None 冒充。
        js_evidence["watermark"] = {
            **js_cluster.watermark_report(k_nodes),
            "required_command_version": k_quality_workflow_cv}

        def write_more(str_node: str) -> None:
            v_more = js_cluster.write_objects(map_headers, str_node, 10, "snapshot-seed")
            js_evidence["objects"].extend(js_cluster.verify_objects(
                map_headers, v_more, k_nodes))

        js_snapshot, _ = _ensure_snapshot(js_cluster, map_headers, write_more)
        js_evidence["snapshot"] = js_snapshot
        if not js_snapshot["has_format_3"]:
            raise AssertionError(f"停机检查未发现 format:{k_snapshot_format} 快照："
                                 f"{js_snapshot['formats']}")
        if not js_snapshot["overall_healthy"]:
            raise AssertionError(f"停机检查 overall 不健康：{js_snapshot['nodes']}")
        # 重启后水位与业务对象都必须保留（快照/日志恢复路径）。
        js_cluster.start_all()
        if not js_cluster.wait_ready(k_nodes, 180):
            raise AssertionError("重启后当前版本三节点未就绪")
        b_watermark = js_cluster.wait_watermark(k_nodes, k_quality_workflow_cv, 90)
        v_reread = js_cluster.verify_objects(map_headers, v_objects, k_nodes)
        js_evidence["restart"] = {
            "watermark_persisted": b_watermark,
            "objects_readable": all(js_object.get("replicas_verified") == 3
                                    for js_object in v_reread),
            "read_nodes": len(k_nodes),
            "watermark": js_cluster.watermark_report(k_nodes),
        }
        js_evidence["objects"] = v_reread
        if not js_evidence["restart"]["watermark_persisted"]:
            raise AssertionError("重启后 cv 水位没有保留")
        if not js_evidence["restart"]["objects_readable"]:
            raise AssertionError("重启后业务对象不能从全部节点读回")
    finally:
        js_cluster.close()


# ---------------------------------------------------------------------------
# 探针：snapshot-format（N-1 → current）
# ---------------------------------------------------------------------------

def probe_snapshot_format(js_evidence: dict, args: argparse.Namespace) -> None:
    path_old = Path(args.old_bin).resolve()
    path_new = Path(args.current_bin).resolve()
    js_old = binary_identity(path_old)
    js_new = binary_identity(path_new)
    if js_old["sha256"] == js_new["sha256"]:
        raise AssertionError("新旧二进制内容相同，不能作为混合版本快照格式演练")
    path_root = _prepare_root(args.root)
    js_evidence.update(scope="mixed-version-snapshot-format",
                       binaries={"old": js_old, "new": js_new})
    js_cluster = ProbeCluster(path_root, {str_node: path_old for str_node in k_nodes},
                              list(k_nodes))
    try:
        js_cluster.bootstrap_all()
        js_cluster.bootstrap_admin("node-1")
        js_cluster.start_all()
        if not js_cluster.wait_ready(k_nodes, 180):
            raise AssertionError("旧版本三节点未就绪")
        str_leader = js_cluster.wait_leader(k_nodes, 90)
        if str_leader is None:
            raise AssertionError("旧版本三节点未选出唯一 Leader")
        # 与真实 rolling drill 同一条旧版业务路径：离线建管理员 → 登录 → 会话写读。
        map_headers = js_cluster.login_admin()
        v_objects = js_cluster.verify_objects(
            map_headers, js_cluster.write_objects(map_headers, str_leader, 2, "all-old"),
            k_nodes)
        js_evidence["objects"] = v_objects
        # 旧版本自己的快照格式：只记录，不预设取值（旧 release 可能是 2 或 unknown）。
        js_cluster.stop_all()
        map_old_states = {str_node: js_cluster.inspect_state(str_node)
                          for str_node in k_nodes}
        js_evidence["old_snapshot"] = _snapshot_report(js_cluster, map_old_states)
        if not js_evidence["old_snapshot"]["nodes"]:
            raise AssertionError("旧版本停机检查未返回 snapshot 分项")
        js_evidence["phases"] = ["all-old"]

        js_cluster.start_all()
        if not js_cluster.wait_ready(k_nodes, 180):
            raise AssertionError("旧版本重启后未就绪")
        js_evidence["phases"].extend(
            js_phase["phase"] for js_phase in
            _upgrade_all(js_cluster, path_new, k_snapshot_env))
        str_leader = js_cluster.wait_leader(k_nodes, 90)
        if str_leader is None:
            raise AssertionError("全量升级后未选出唯一 Leader")
        map_headers = js_cluster.login_admin()

        def write_more(str_node: str) -> None:
            v_more = js_cluster.write_objects(map_headers, str_node, 10, "snapshot-seed")
            js_evidence["objects"].extend(js_cluster.verify_objects(
                map_headers, v_more, k_nodes))

        write_more(str_leader)
        js_snapshot, _ = _ensure_snapshot(js_cluster, map_headers, write_more)
        js_evidence["upgraded_snapshot"] = js_snapshot
        if not js_snapshot["has_format_3"]:
            raise AssertionError(f"升级后未产生 format:{k_snapshot_format} 快照："
                                 f"{js_snapshot['formats']}")
        if not js_snapshot["all_new_healthy"]:
            raise AssertionError(f"升级后快照分项不健康：{js_snapshot['nodes']}")
        # 生成快照后重启：证明 from-snapshot 恢复仍可读全部业务对象。
        js_cluster.start_all()
        if not js_cluster.wait_ready(k_nodes, 180):
            raise AssertionError("快照后重启未就绪")
        str_leader = js_cluster.wait_leader(k_nodes, 90)
        if str_leader is None:
            raise AssertionError("快照后重启未选出唯一 Leader")
        v_reread = js_cluster.verify_objects(map_headers, js_evidence["objects"], k_nodes)
        js_evidence["snapshot_roundtrip_read"] = all(
            js_object.get("replicas_verified") == 3 for js_object in v_reread)
        js_evidence["objects"] = v_reread
        if not js_evidence["snapshot_roundtrip_read"]:
            raise AssertionError("快照生成/重启后业务对象不能从全部节点读回")
        js_evidence["phases"].append("all-new-snapshot-restart")
    finally:
        js_cluster.close()


# ---------------------------------------------------------------------------
# 探针：cv-watermark（N-1 → current，旧二进制回退必须被拒）
# ---------------------------------------------------------------------------

def probe_cv_watermark(js_evidence: dict, args: argparse.Namespace) -> None:
    path_old = Path(args.old_bin).resolve()
    path_new = Path(args.current_bin).resolve()
    js_old = binary_identity(path_old)
    js_new = binary_identity(path_new)
    if js_old["sha256"] == js_new["sha256"]:
        raise AssertionError("新旧二进制内容相同，不能作为混合版本 cv 水位演练")
    path_root = _prepare_root(args.root)
    js_evidence.update(scope="mixed-version-cv-watermark",
                       binaries={"old": js_old, "new": js_new})
    js_cluster = ProbeCluster(path_root, {str_node: path_old for str_node in k_nodes},
                              list(k_nodes))
    try:
        js_cluster.bootstrap_all()
        js_cluster.bootstrap_admin("node-1")
        js_cluster.start_all()
        if not js_cluster.wait_ready(k_nodes, 180):
            raise AssertionError("旧版本三节点未就绪")
        str_leader = js_cluster.wait_leader(k_nodes, 90)
        if str_leader is None:
            raise AssertionError("旧版本三节点未选出唯一 Leader")
        js_evidence["old_watermark"] = js_cluster.watermark_report(k_nodes)
        if js_evidence["old_watermark"]["value"] is None:
            raise AssertionError("旧版本未发布 sp_commands_max_version 指标，无法取证")
        map_headers = js_cluster.login_admin()
        v_objects = js_cluster.verify_objects(
            map_headers, js_cluster.write_objects(map_headers, str_leader, 2, "all-old"),
            k_nodes)
        js_evidence["objects"] = v_objects

        js_evidence["phases"] = ["all-old"]
        js_evidence["phases"].extend(
            js_phase["phase"] for js_phase in _upgrade_all(js_cluster, path_new))
        str_leader = js_cluster.wait_leader(k_nodes, 90)
        if str_leader is None:
            raise AssertionError("升级后未选出唯一 Leader")
        map_headers = js_cluster.login_admin()
        n_status, js_feature = js_cluster.request(
            str_leader, "POST", "/v1/admin/features/quality-workflow", {},
            {**map_headers, "Idempotency-Key": uuid.uuid4().hex})
        if n_status != 200 or js_feature.get("enabled") is not True:
            raise AssertionError(f"启用 cv=7 命令失败 status={n_status} {js_feature}")
        if not js_cluster.wait_watermark(k_nodes, k_quality_workflow_cv, 90):
            raise AssertionError(f"cv 水位未到 {k_quality_workflow_cv}："
                                 f"{js_cluster.watermark_report(k_nodes)}")
        js_evidence["new_watermark"] = {
            **js_cluster.watermark_report(k_nodes),
            "required_command_version": k_quality_workflow_cv}
        v_objects.extend(js_cluster.verify_objects(
            map_headers,
            js_cluster.write_objects(map_headers, str_leader, 2, "post-watermark"),
            k_nodes))
        js_evidence["objects"] = v_objects

        # 重启验证水位持久化。
        js_cluster.stop_all()
        js_cluster.start_all()
        if not js_cluster.wait_ready(k_nodes, 180):
            raise AssertionError("水位验证重启后未就绪")
        js_evidence["persisted"] = js_cluster.wait_watermark(
            k_nodes, k_quality_workflow_cv, 90)

        # 水位 7 后把旧二进制放回 node-1：必须 fail-stop / 拒绝服务，不得静默继续。
        js_cluster.stop_all()
        path_node1 = js_cluster.m_map_root["node-1"]
        path_keep = path_root / "node-1-pre-replay"
        shutil.copytree(path_node1, path_keep)
        js_cluster.map_binary["node-1"] = path_old
        js_cluster.start("node-1")
        # 旧二进制重放已提交的 cv=7 日志需要一点时间；轮询有界窗口里的强信号，
        # 不能用固定 sleep 把“还没来得及 fail-stop”误判成“可以继续服务”。
        tp_replay_deadline = time.monotonic() + 30.0
        n_ready_status, js_ready = 0, {}
        js_metrics: dict = {}
        v_events: list = []
        while time.monotonic() < tp_replay_deadline:
            n_ready_status, js_ready = js_cluster.ready("node-1")
            js_metrics = js_cluster.metrics("node-1")
            v_events = [js_event for js_event in js_cluster.log_events("node-1")
                        if js_event.get("event") in ("engine.apply_halted",
                                                      "engine.command_version_rejected")]
            if (not js_cluster.alive("node-1") or js_metrics.get("sp_apply_halted") == 1
                    or v_events):
                break
            time.sleep(0.3)
        # 判别性：单节点无 quorum 时任何二进制都 503，不能把“没选出 Leader”当成回退
        # 阻断。必须看到 fail-stop（apply_halted / 进程退出 / 版本拒绝事件）才算拒绝。
        b_rejected = (not js_cluster.alive("node-1")
                      or js_metrics.get("sp_apply_halted") == 1
                      or bool(v_events))
        js_evidence["old_binary_reintroduced"] = {
            "node": "node-1",
            "binary_sha256": js_old["sha256"],
            "alive": js_cluster.alive("node-1"),
            "ready_status": n_ready_status,
            "ready_body": js_ready,
            "apply_halted": js_metrics.get("sp_apply_halted"),
            "replay_rejected": b_rejected,
            "events": v_events[:10]}
        js_cluster.stop("node-1")
        shutil.rmtree(path_node1)
        shutil.copytree(path_keep, path_node1)
        js_cluster.map_binary["node-1"] = path_new
        if not b_rejected:
            raise AssertionError("水位达到 7 后未取得旧二进制明确拒绝证据；"
                                 "无 quorum 的 503 不能证明回退阻断")
        js_cluster.start_all()
        if not js_cluster.wait_ready(k_nodes, 180):
            raise AssertionError("旧二进制回退试验后未恢复就绪")
        js_evidence["objects"] = js_cluster.verify_objects(
            map_headers, js_evidence["objects"], k_nodes)
        js_evidence["phases"].append("old-binary-replay-rejected")
    finally:
        js_cluster.close()


# ---------------------------------------------------------------------------
# 探针：direct-voter（当前版本四节点，离线直接加 voter）
# ---------------------------------------------------------------------------

def probe_direct_voter(js_evidence: dict, args: argparse.Namespace) -> None:
    path_bin = Path(args.current_bin).resolve()
    path_root = _prepare_root(args.root)
    v_all = [*k_nodes, "node-4"]
    js_evidence.update(scope="four-node-direct-voter",
                       binaries={"current": binary_identity(path_bin)},
                       initial_voters=list(k_nodes))
    js_cluster = ProbeCluster(path_root, {str_node: path_bin for str_node in v_all},
                              v_all, v_cluster_nodes=list(k_nodes))
    try:
        js_cluster.bootstrap_all()
        js_cluster.bootstrap_admin("node-1")
        js_cluster.start_all(k_nodes)
        if not js_cluster.wait_ready(k_nodes, 180):
            raise AssertionError("三节点未就绪")
        str_leader = js_cluster.wait_leader(k_nodes, 90)
        if str_leader is None:
            raise AssertionError("三节点未选出唯一 Leader")
        map_headers = js_cluster.login_admin()
        v_baseline = js_cluster.verify_objects(
            map_headers, js_cluster.write_objects(map_headers, str_leader, 1, "before-add"),
            k_nodes)
        js_cluster.stop_all()
        js_queue = js_cluster.enqueue_membership("node-1", v_all)
        v_entries = [js_entry for js_entry in js_queue.get("entries") or []
                     if js_entry.get("op") == "cluster_change_membership"]
        js_evidence["queue_entry"] = v_entries[0] if v_entries else {}
        if not v_entries or v_entries[0].get("state") != "pending":
            raise AssertionError(f"直接加 voter 未进入 pending 队列：{js_queue}")
        # 直接入队完整 4-voter 目标集，不经过 learner 阶段。
        js_cluster.map_cluster_nodes = list(v_all)
        js_cluster.start_all(v_all)
        if not js_cluster.wait_ready(v_all, 240):
            raise AssertionError(f"四节点就绪失败："
                                 f"{[(n, js_cluster.ready(n)) for n in v_all]}")
        # 停机核对提交：conf_index 必须已推进且 4 节点一致。未提交时显式重启集群
        # 让 Leader 继续消费队列——不能用 wait_until 在停机状态上连续轮询。
        tp_commit_deadline = time.monotonic() + 120.0
        map_states: dict = {}
        while True:
            js_cluster.stop_all()
            map_states = {str_node: js_cluster.inspect_state(str_node)
                          for str_node in v_all}
            js_report = _membership_report(map_states)
            b_committed = (sorted(js_report["voters"]) == sorted(v_all)
                           and js_report["learners"] == []
                           and js_report["conf_index"] == js_report["committed_conf_index"]
                           and (js_report["conf_index"] or 0) > 0
                           and js_report["nodes_agree"])
            if b_committed or time.monotonic() >= tp_commit_deadline:
                break
            js_cluster.start_all(v_all)
            if not js_cluster.wait_ready(v_all, 120):
                raise AssertionError("等待 4-voter 配置提交时集群未就绪")
            time.sleep(1.0)
        if not js_report["nodes_agree"] or (js_report["conf_index"] or 0) <= 0:
            raise AssertionError(f"直接加 voter 的配置未提交：{js_report}")
        js_evidence.update(final_voters=js_report["voters"],
                           learners=js_report["learners"],
                           conf_index=js_report["conf_index"],
                           committed_conf_index=js_report["committed_conf_index"],
                           nodes_agree=js_report["nodes_agree"], direct_add=True)
        if js_report["learners"]:
            raise AssertionError(f"直接加 voter 不得出现 learner：{js_report['learners']}")

        js_cluster.start_all(v_all)
        if not js_cluster.wait_ready(v_all, 240):
            raise AssertionError("提交后四节点未就绪")
        str_leader = js_cluster.wait_leader(v_all, 90)
        if str_leader is None:
            raise AssertionError("直接加 voter 后未选出唯一 Leader")
        # 停一台**原 voter**，余下 3/4 仍须能提交（新 voter 参与 quorum）。
        str_offline = "node-2"
        v_active = [str_node for str_node in v_all if str_node != str_offline]
        js_cluster.stop(str_offline)
        if not js_cluster.wait_ready(v_active, 120):
            raise AssertionError(f"停 {str_offline} 后其余节点未就绪")
        str_leader = js_cluster.wait_leader(v_active, 90)
        if str_leader is None:
            raise AssertionError(f"停 {str_offline} 后未选出唯一 Leader")
        v_quorum_objects = js_cluster.verify_objects(
            map_headers, js_cluster.write_objects(
                map_headers, str_leader, 2, "quorum-with-offline-voter"), v_active)
        js_cluster.start(str_offline)
        if not js_cluster.wait_ready(v_all, 180):
            raise AssertionError(f"恢复 {str_offline} 后未就绪")
        v_all_objects = js_cluster.verify_objects(
            map_headers, [*v_baseline, *v_quorum_objects], v_all)
        js_evidence["quorum_write"] = {
            "offline_voter": str_offline,
            "active": v_active,
            "acknowledged": all(js_object.get("replicas_verified") >= 3
                                for js_object in v_quorum_objects),
            "objects": [js_object["blob_id"] for js_object in v_quorum_objects]}
        js_evidence["objects"] = v_all_objects
        # 重启后配置与对象都要保留。
        js_cluster.stop_all()
        map_restart_states = {str_node: js_cluster.inspect_state(str_node)
                              for str_node in v_all}
        js_restart_report = _membership_report(map_restart_states)
        js_cluster.start_all(v_all)
        if not js_cluster.wait_ready(v_all, 240):
            raise AssertionError("重启后四节点未就绪")
        v_final = js_cluster.verify_objects(map_headers, js_evidence["objects"], v_all)
        js_evidence["restart"] = {
            "voters_persisted": (sorted(js_restart_report["voters"]) == sorted(v_all)
                                 and js_restart_report["learners"] == []),
            "objects_readable": all(js_object.get("replicas_verified") >= 3
                                    for js_object in v_final),
            "voters": js_restart_report["voters"]}
        js_evidence["objects"] = v_final
        if not js_evidence["restart"]["voters_persisted"]:
            raise AssertionError("重启后 4-voter 配置没有保留")
    finally:
        js_cluster.close()


# ---------------------------------------------------------------------------
# 探针：cold-rollback（冷备 → current → 恢复旧二进制）
# ---------------------------------------------------------------------------

def probe_cold_rollback(js_evidence: dict, args: argparse.Namespace) -> None:
    path_old = Path(args.old_bin).resolve()
    path_new = Path(args.current_bin).resolve()
    js_old = binary_identity(path_old)
    js_new = binary_identity(path_new)
    if js_old["sha256"] == js_new["sha256"]:
        raise AssertionError("新旧二进制内容相同，不能作为混合版本冷备回滚演练")
    path_root = _prepare_root(args.root)
    js_evidence.update(scope="mixed-version-cold-rollback",
                       binaries={"old": js_old, "new": js_new})
    js_cluster = ProbeCluster(path_root, {str_node: path_old for str_node in k_nodes},
                              list(k_nodes))
    js_restored = None
    try:
        js_cluster.bootstrap_all()
        js_cluster.bootstrap_admin("node-1")
        js_cluster.start_all()
        if not js_cluster.wait_ready(k_nodes, 180):
            raise AssertionError("旧版本三节点未就绪")
        str_leader = js_cluster.wait_leader(k_nodes, 90)
        if str_leader is None:
            raise AssertionError("旧版本三节点未选出唯一 Leader")
        map_headers = js_cluster.login_admin()
        v_baseline = js_cluster.verify_objects(
            map_headers, js_cluster.write_objects(map_headers, str_leader, 2, "cold-baseline"),
            k_nodes)
        js_evidence["baseline_objects"] = [js_object["blob_id"]
                                           for js_object in v_baseline]
        js_cluster.stop_all()
        path_backup = path_root / "cold-backup"
        js_cluster.copy_root(path_backup)
        js_evidence["phases"] = ["all-old-cold-backup"]

        js_cluster.start_all()
        if not js_cluster.wait_ready(k_nodes, 180):
            raise AssertionError("冷备后旧版本重启未就绪")
        js_evidence["phases"].extend(
            js_phase["phase"] for js_phase in _upgrade_all(js_cluster, path_new))
        str_leader = js_cluster.wait_leader(k_nodes, 90)
        if str_leader is None:
            raise AssertionError("升级后未选出唯一 Leader")
        map_headers = js_cluster.login_admin()
        v_post = js_cluster.verify_objects(
            map_headers, js_cluster.write_objects(map_headers, str_leader, 2,
                                                  "after-backup"),
            k_nodes)
        js_evidence["post_backup_objects"] = [js_object["blob_id"] for js_object in v_post]
        js_cluster.stop_all()

        # 恢复整集群冷备并用 N-1 二进制启动：只应看到备份时点的对象。
        path_restored = path_root / "restored-old-cluster"
        shutil.copytree(path_backup, path_restored)
        js_restored = ProbeCluster(
            path_restored, {str_node: path_old for str_node in k_nodes}, list(k_nodes))
        js_restored.start_all()
        if not js_restored.wait_ready(k_nodes, 180):
            raise AssertionError("冷备恢复后旧版本三节点未就绪")
        str_leader = js_restored.wait_leader(k_nodes, 90)
        if str_leader is None:
            raise AssertionError("冷备恢复后未选出唯一 Leader")
        map_headers = js_restored.login_admin()
        v_restored = js_restored.verify_objects(map_headers, v_baseline, k_nodes)
        b_baseline = all(js_object.get("replicas_verified") == 3
                         for js_object in v_restored)
        n_absent = 0
        for js_object in v_post:
            for str_node in k_nodes:
                # 恢复后的旧节点可能短暂 503；read_blob 只把 404/403 当终态，
                # 其余非 200 在预算内重试，避免把瞬时不可用误记成“对象仍在”。
                n_status, _ = js_restored.read_blob(
                    map_headers, str_node, js_object["blob_id"], 10.0)
                if n_status == 404:
                    n_absent += 1
        js_evidence.update(
            restored_baseline_present=b_baseline,
            post_backup_absent=n_absent == len(v_post) * len(k_nodes),
            post_backup_absence_checks=n_absent,
            restored_binary={"sha256": js_old["sha256"], "path": str(path_old)},
            replicas_verified=min((js_object.get("replicas_verified", 0)
                                   for js_object in v_restored), default=0))
        js_evidence["phases"].append("cold-restore-old-binary")
        if not b_baseline:
            raise AssertionError("冷备恢复后基线对象不能从全部节点读回")
        if not js_evidence["post_backup_absent"]:
            raise AssertionError(f"冷备恢复后仍能读到备份之后的 {len(v_post)} 个对象")
    finally:
        js_cluster.close()
        if js_restored is not None:
            js_restored.close()


def _sanitize_collection_value(js_value, str_key: str = ""):
    str_lower = str_key.lower()
    if str_key != "credentials_redacted" and any(
            str_marker in str_lower for str_marker in
            ("password", "secret", "token", "authorization", "cookie", "credential")):
        return "[REDACTED]"
    if isinstance(js_value, dict):
        return {str_item_key: _sanitize_collection_value(js_item_value, str_item_key)
                for str_item_key, js_item_value in js_value.items()}
    if isinstance(js_value, list):
        return [_sanitize_collection_value(js_item) for js_item in js_value]
    if isinstance(js_value, str):
        str_out = js_value
        for str_secret in (k_token, k_password):
            if str_secret:
                str_out = str_out.replace(str_secret, "[REDACTED]")
        return str_out
    return js_value


def sanitize_collection_evidence(js_evidence: dict) -> dict:
    """输出前统一脱敏：键名命中凭据语义或正文含固定测试凭据均替换。"""
    js_out = _sanitize_collection_value(js_evidence)
    if isinstance(js_out, dict):
        js_out["credentials_redacted"] = True
    return js_out


def probe_collection_cv_upgrade(js_evidence: dict, args: argparse.Namespace) -> None:
    """薄入口：重逻辑放在 collection_upgrade_probe（复用 ProbeCluster 与真实 HTTP 夹具）。"""
    str_tests = str(tests_dir())
    if str_tests not in sys.path:
        sys.path.insert(0, str_tests)
    # 以脚本方式运行时本模块名为 __main__；让 helper 复用同一个模块实例，避免
    # 二次导入产生两套 ProbeCluster/全局状态。
    sys.modules.setdefault("upgrade_matrix", sys.modules[__name__])
    import collection_upgrade_probe  # noqa: PLC0415 - 避免脚本导入期循环
    collection_upgrade_probe.run(js_evidence, args)


K_PROBES = {
    "current-only": probe_current_only,
    "snapshot-format": probe_snapshot_format,
    "cv-watermark": probe_cv_watermark,
    "direct-voter": probe_direct_voter,
    "cold-rollback": probe_cold_rollback,
    "collection-cv-upgrade": probe_collection_cv_upgrade,
}


def run_probe(args: argparse.Namespace) -> int:
    str_probe = getattr(args, "probe", "")
    if str_probe not in K_PROBES:
        print(f"错误：未知探针 {str_probe!r}（可用：{','.join(K_PROBES)}）",
              file=sys.stderr)
        return k_exit_usage
    path_out = Path(getattr(args, "out", "") or "")
    if not str(path_out) or not getattr(args, "out", ""):
        print("错误：探针必须提供 --out", file=sys.stderr)
        return k_exit_usage
    if not getattr(args, "current_bin", ""):
        print("错误：探针必须提供 --current-bin", file=sys.stderr)
        return k_exit_usage
    if str_probe == "collection-cv-upgrade" and not getattr(args, "old_bin", ""):
        print("错误：collection-cv-upgrade 探针必须提供 --old-bin", file=sys.stderr)
        return k_exit_usage
    js_evidence: dict = {"probe": str_probe, "started_at": now_iso()}
    try:
        K_PROBES[str_probe](js_evidence, args)
        js_evidence["passed"] = True
        n_code = k_exit_pass
    except Exception as errorException:  # noqa: BLE001 - 探针必须把失败写进产物
        js_evidence.update(passed=False,
                           error=f"{type(errorException).__name__}: {errorException}")
        n_code = k_exit_fail
    js_evidence["finished_at"] = now_iso()
    if js_evidence.get("scope") == "collection-cv-upgrade":
        js_evidence = sanitize_collection_evidence(js_evidence)
    if path_out.parent and not path_out.parent.exists():
        path_out.parent.mkdir(parents=True, exist_ok=True)
    path_out.write_text(json.dumps(js_evidence, ensure_ascii=False, indent=2) + "\n",
                        encoding="utf-8")
    print(json.dumps({str_key: js_evidence.get(str_key)
                      for str_key in ("probe", "scope", "passed", "error")},
                     ensure_ascii=False))
    return n_code


# ---------------------------------------------------------------------------
# 编排器
# ---------------------------------------------------------------------------

def _new_summary(args: argparse.Namespace) -> dict:
    return {
        "tool": "upgrade_matrix",
        "schema": 1,
        "started_at": now_iso(),
        "finished_at": "",
        "elapsed_seconds": 0.0,
        "dry_run": bool(args.dry_run),
        "current_only_mode": bool(args.current_only),
        "release_dir": str(args.release_dir or ""),
        "work_dir": "",
        "prerequisites": {},
        "matrix": [],
        "cases": [],
        "counts": {"passed": 0, "failed": 0, "timeout": 0, "blocked": 0, "planned": 0},
        "outcome": "not_run",
    }


def select_cases(args: argparse.Namespace) -> list[CaseSpec]:
    if args.current_only:
        if args.only:
            raise ValueError("--current-only 不能再与 --only 组合")
        return [K_CASE_BY_NAME["current-only"]]
    if not args.only:
        # 默认矩阵保持旧组合不变；collection-cv-upgrade 是窄入口，必须显式 --only
        # 选择（或用 --only all），避免在未钉住候选/旧 release 来源时把旧矩阵变成 exit 2。
        return [js_case for js_case in K_CASES
                if js_case.str_name != "collection-cv-upgrade"]
    v_selected: list[CaseSpec] = []
    for str_item in args.only:
        for str_name in str_item.split(","):
            str_name = str_name.strip()
            if not str_name:
                continue
            if str_name == "all":
                for js_case in K_CASES:
                    if js_case not in v_selected:
                        v_selected.append(js_case)
                continue
            if str_name not in K_CASE_BY_NAME:
                raise ValueError(f"未知组合：{str_name}（可用：{','.join(K_CASE_BY_NAME)} 或 all）")
            js_case = K_CASE_BY_NAME[str_name]
            if js_case not in v_selected:
                v_selected.append(js_case)
    return v_selected


def build_prerequisites(args: argparse.Namespace, path_current: Path | None,
                        str_current_reason: str,
                        map_releases: dict[str, Release],
                        v_cases: list[CaseSpec]) -> dict:
    v_missing: list[str] = []
    if path_current is None:
        v_missing.append(f"current-bin：{str_current_reason}")
    str_current_sha = (binary_identity(path_current)["sha256"]
                       if path_current is not None else "")
    for str_label in ("n-1", "n-2"):
        v_users = [js_case.str_name for js_case in v_cases
                   if str_label in js_case.v_requires]
        if not v_users:
            continue
        js_release = map_releases[str_label]
        str_users = ",".join(v_users)
        if js_release.path is None:
            v_missing.append(f"{str_label}（{str_users} 需要）：{js_release.reason}")
        elif str_current_sha and js_release.identity.get("sha256") == str_current_sha:
            v_missing.append(
                f"{str_label}（{str_users} 需要）：与当前二进制内容相同，不能冒充历史版本"
                "（N-1/N-2 必须是不同的 release）")
    if any(js_case.str_name == "collection-cv-upgrade" for js_case in v_cases):
        v_missing.extend(collection_prerequisite_missing(
            map_releases.get("n-1"), str_current_sha))
    return {
        "current_bin": str(path_current) if path_current else "",
        "current_sha256": (binary_identity(path_current)["sha256"]
                           if path_current is not None else ""),
        "current_reason": str_current_reason,
        "baseline_commit": resolve_baseline_commit(),
        "candidate_sha256": resolve_candidate_sha256(),
        "releases": {str_label: js_release.as_json()
                     for str_label, js_release in map_releases.items()},
        "missing": v_missing,
    }


def _case_plan(js_case: CaseSpec, args: argparse.Namespace, path_work: Path,
               path_current: Path | None, map_releases: dict[str, Release]) -> dict:
    v_reasons = []
    if path_current is None:
        v_reasons.append("缺 current-bin")
    for str_need in js_case.v_requires:
        if str_need in ("n-1", "n-2"):
            js_release = map_releases[str_need]
            if js_release.path is None:
                v_reasons.append(f"缺 {str_need} release")
    if (js_case.str_name == "collection-cv-upgrade" and path_current is not None
            and map_releases.get("n-1") is not None
            and map_releases["n-1"].path is not None):
        str_current_sha = binary_identity(path_current)["sha256"]
        v_reasons.extend(collection_prerequisite_missing(
            map_releases.get("n-1"), str_current_sha))
    js_plan = {
        "name": js_case.str_name,
        "title": js_case.str_title,
        "kind": js_case.str_kind,
        "shape": js_case.str_shape,
        "requires": list(js_case.v_requires),
        "artifact_criteria": js_case.str_artifact,
        "timeout_seconds": case_timeout(js_case, args),
        "runnable": not v_reasons,
        "blocked_reason": "；".join(v_reasons),
        "status": "planned" if not v_reasons else "blocked",
        "argv": [],
    }
    if path_current is not None and not v_reasons:
        js_plan["argv"] = build_case_argv(js_case, args, path_work, path_current,
                                          map_releases)
    return js_plan


def print_matrix_table(v_plans: list[dict]) -> None:
    print("矩阵：")
    print(f"  {'组合':<18s} {'形态':<26s} {'前置':<20s} 产物判据")
    for js_plan in v_plans:
        str_requires = ",".join(js_plan["requires"])
        print(f"  {js_plan['name']:<18s} {js_plan['shape']:<26s} "
              f"{str_requires:<20s} {js_plan['artifact_criteria']}")


def write_summary(js_summary: dict, args: argparse.Namespace) -> None:
    if args.out:
        path_out = Path(args.out)
        if path_out.parent and not path_out.parent.exists():
            path_out.parent.mkdir(parents=True, exist_ok=True)
        path_out.write_text(json.dumps(js_summary, ensure_ascii=False, indent=2) + "\n",
                            encoding="utf-8")
        print(f"汇总写入 {path_out}")
    else:
        print(json.dumps(js_summary, ensure_ascii=False, indent=2))


def _count_cases(js_summary: dict) -> None:
    map_counts = {"passed": 0, "failed": 0, "timeout": 0, "blocked": 0, "planned": 0}
    for js_case in js_summary["cases"]:
        map_counts[js_case["status"]] = map_counts.get(js_case["status"], 0) + 1
    js_summary["counts"] = map_counts


def _print_case_line(n_index: int, n_total: int, js_case: dict) -> None:
    str_tag = {"passed": "PASS", "failed": "FAIL", "timeout": "TIMEOUT",
               "blocked": "BLOCK", "planned": "PLAN"}.get(
                   js_case["status"], js_case["status"].upper())
    print(f"[{n_index}/{n_total}] {str_tag:8s} {js_case['name']:<18s} "
          f"timeout={js_case['timeout_seconds']:.0f}s"
          + (f" rc={js_case['returncode']}" if js_case.get("returncode") is not None else "")
          + (f" {js_case['failure']}" if js_case.get("failure") else ""), flush=True)


def run_case(js_case: CaseSpec, args: argparse.Namespace, path_work: Path,
             path_current: Path, map_releases: dict[str, Release],
             js_expected: dict, map_env: dict) -> dict:
    v_argv = build_case_argv(js_case, args, path_work, path_current, map_releases)
    d_timeout = case_timeout(js_case, args)
    path_artifact = artifact_path(js_case, path_work)
    js_case_out = {
        "name": js_case.str_name,
        "title": js_case.str_title,
        "kind": js_case.str_kind,
        "status": "failed",
        "timeout_seconds": d_timeout,
        "argv": v_argv,
        "artifact": str(path_artifact),
        "checks": [],
        "returncode": None,
        "elapsed_seconds": 0.0,
        "failure": "",
    }
    try:
        result = run_command(v_argv, d_timeout, repo_root(), map_env)
    except FileNotFoundError as error:
        js_case_out["failure"] = f"无法启动命令：{error}"
        return js_case_out
    except OSError as error:
        js_case_out["failure"] = f"启动命令失败：{error}"
        return js_case_out
    js_case_out["returncode"] = result.n_code
    js_case_out["elapsed_seconds"] = round(result.d_elapsed, 3)
    js_case_out["stdout_tail"] = result.str_stdout[-k_tail_chars:]
    js_case_out["stderr_tail"] = result.str_stderr[-k_tail_chars:]
    if result.b_timed_out:
        js_case_out["status"] = "timeout"
        js_case_out["failure"] = (f"组合超时（{d_timeout:.0f}s），已杀进程组；"
                                  f"退出码 {result.n_code}")
        js_case_out["checks"] = [{"name": "timeout", "ok": False,
                                  "detail": js_case_out["failure"]}]
        return js_case_out
    v_checks = validate_case(js_case, result, path_artifact, js_expected)
    js_case_out["checks"] = v_checks
    if result.n_code != 0:
        js_case_out["failure"] = f"子步骤非零退出：{result.n_code}"
        return js_case_out
    v_bad = [js_check for js_check in v_checks if not js_check["ok"]]
    if v_bad:
        js_case_out["failure"] = "；".join(
            f"{js_check['name']}: {js_check['detail']}" for js_check in v_bad)
        return js_case_out
    js_case_out["status"] = "passed"
    return js_case_out


def _blocked_exit(js_summary: dict, v_missing: list[str], args: argparse.Namespace) -> int:
    js_summary["outcome"] = "blocked"
    js_summary["counts"] = {"passed": 0, "failed": 0, "timeout": 0,
                            "blocked": len(js_summary["matrix"]), "planned": 0}
    for js_plan in js_summary["matrix"]:
        js_plan["status"] = "blocked" if not js_plan["runnable"] else "planned"
    js_summary["finished_at"] = now_iso()
    print("错误：升级矩阵前置条件缺失，按约定 exit 2（缺历史二进制不得 skip 成 0）：",
          file=sys.stderr)
    for str_missing in v_missing:
        print(f"  - {str_missing}", file=sys.stderr)
    write_summary(js_summary, args)
    return k_exit_usage


def main(v_argv: list[str] | None = None) -> int:
    args = parse_args(v_argv)
    if getattr(args, "probe", ""):
        return run_probe(args)
    try:
        v_cases = select_cases(args)
    except ValueError as error:
        print(f"错误：{error}", file=sys.stderr)
        return k_exit_usage
    if args.list:
        for js_case in K_CASES:
            print(f"{js_case.str_name:<18s} {js_case.str_kind:<6s} "
                  f"requires={'+'.join(js_case.v_requires):<22s} "
                  f"{js_case.str_artifact}")
        return k_exit_pass

    tp_start = time.monotonic()
    js_summary = _new_summary(args)
    path_current, str_current_reason = resolve_current_bin(args.current_bin)
    map_releases = discover_releases(Path(args.release_dir) if args.release_dir else None)
    js_summary["prerequisites"] = build_prerequisites(
        args, path_current, str_current_reason, map_releases, v_cases)

    if args.work_dir:
        path_work = Path(args.work_dir)
        if not args.dry_run:
            path_work.mkdir(parents=True, exist_ok=True)
    elif args.dry_run:
        path_work = Path(tempfile.gettempdir()) / "sp-upgrade-matrix-dry-run"
    else:
        path_work = Path(tempfile.mkdtemp(prefix="sp-upgrade-matrix-"))
    js_summary["work_dir"] = str(path_work)

    v_plans = [_case_plan(js_case, args, path_work, path_current, map_releases)
               for js_case in v_cases]
    js_summary["matrix"] = v_plans

    if args.dry_run:
        print(f"升级矩阵 dry-run：{len(v_cases)} 个组合，工作目录 {path_work}")
        print(f"当前版本：{path_current or '缺失（' + str_current_reason + '）'}")
        if path_current is not None:
            print(f"          sha256={binary_identity(path_current)['sha256']}")
        print(f"历史版本目录：{args.release_dir or '（未提供 --release-dir）'}")
        for str_label in ("n-1", "n-2"):
            js_release = map_releases[str_label]
            if js_release.path is not None:
                print(f"  {str_label}: {js_release.path} "
                      f"sha256={js_release.identity['sha256']} "
                      f"version={js_release.version or 'unknown'} "
                      f"cv={js_release.command_version if js_release.command_version is not None else 'unknown'}")
            else:
                print(f"  {str_label}: 缺失 —— {js_release.reason}")
        if js_summary["prerequisites"]["missing"]:
            print("前置缺失（真实运行会 exit 2，不会跳过）：")
            for str_missing in js_summary["prerequisites"]["missing"]:
                print(f"  - {str_missing}")
        print_matrix_table(v_plans)
        for n_index, js_plan in enumerate(v_plans, start=1):
            print(f"[{n_index}/{len(v_plans)}] {js_plan['name']}（{js_plan['title']}）"
                  f" timeout={js_plan['timeout_seconds']:.0f}s"
                  + ("" if js_plan["runnable"] else
                     f"  不可运行：{js_plan['blocked_reason']}"))
            if js_plan["argv"]:
                print(f"      {shlex.join(js_plan['argv'])}")
        print("dry-run：以上命令均未执行（exit 0）；去掉 --dry-run 才会启动演练。")
        js_summary["outcome"] = "planned"
        js_summary["counts"] = {"passed": 0, "failed": 0, "timeout": 0,
                                "blocked": sum(1 for js_plan in v_plans
                                               if not js_plan["runnable"]),
                                "planned": len(v_plans)}
        js_summary["elapsed_seconds"] = round(time.monotonic() - tp_start, 3)
        js_summary["finished_at"] = now_iso()
        write_summary(js_summary, args)
        return k_exit_pass

    v_missing = js_summary["prerequisites"]["missing"]
    if v_missing:
        js_summary["elapsed_seconds"] = round(time.monotonic() - tp_start, 3)
        return _blocked_exit(js_summary, v_missing, args)

    map_env = dict(os.environ)
    # 子步骤统一用同一份已解析的二进制与历史 release；探针内部仍会再次校验摘要。
    map_env["SP_UPGRADE_MATRIX_CURRENT_BIN"] = str(path_current)
    for n_index, js_case in enumerate(v_cases, start=1):
        js_expected = {"current_sha256": js_summary["prerequisites"]["current_sha256"]}
        for str_label in ("n-1", "n-2"):
            if str_label in js_case.v_requires:
                js_expected["old_sha256"] = (
                    map_releases[str_label].identity.get("sha256", ""))
                if str_label == "n-1":
                    js_expected["old_command_version"] = (
                        map_releases[str_label].command_version)
        if js_case.str_name == "collection-cv-upgrade":
            js_expected["baseline_commit"] = js_summary["prerequisites"]["baseline_commit"]
            js_expected["candidate_sha256"] = (
                js_summary["prerequisites"]["candidate_sha256"])
            js_expected["old_command_version"] = (
                map_releases["n-1"].command_version)
            js_expected["new_command_version"] = k_collection_new_cv
        js_case_out = run_case(js_case, args, path_work, path_current, map_releases,
                               js_expected, map_env)
        js_summary["cases"].append(js_case_out)
        _print_case_line(n_index, len(v_cases), js_case_out)
    _count_cases(js_summary)
    b_all_pass = (js_summary["counts"]["passed"] == len(v_cases)
                  and js_summary["counts"]["failed"] == 0
                  and js_summary["counts"]["timeout"] == 0)
    js_summary["outcome"] = "passed" if b_all_pass else "failed"
    js_summary["elapsed_seconds"] = round(time.monotonic() - tp_start, 3)
    js_summary["finished_at"] = now_iso()
    print(f"结果：{js_summary['outcome']} "
          f"（{js_summary['counts']['passed']}/{len(v_cases)} 通过，"
          f"总耗时 {js_summary['elapsed_seconds']:.1f}s）")
    write_summary(js_summary, args)
    if not b_all_pass:
        print(f"失败：保留工作目录 {path_work}（含每个组合的 JSON 产物）")
        return k_exit_fail
    if args.keep_work or args.work_dir:
        print(f"保留工作目录 {path_work}")
    elif path_work.exists():
        shutil.rmtree(path_work, ignore_errors=True)
    return k_exit_pass


def parse_args(v_argv: list[str] | None = None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--dry-run", action="store_true",
                        help="只打印矩阵、前置与将执行的命令，不启动任何进程（exit 0）")
    parser.add_argument("--current-only", action="store_true",
                        help="只跑当前版本三节点 smoke（不需要历史二进制；等价 --only current-only）")
    parser.add_argument("--release-dir", default="",
                        help="历史发布目录（n-1/、n-2/ 或 manifest.json）；缺 N-1/N-2 时 exit 2")
    parser.add_argument("--current-bin", default="",
                        help="当前版本 storage-server（缺省 build-grpc/storage-server → "
                             "build/storage-server；显式无效即 exit 2）")
    parser.add_argument("--only", action="append", metavar="NAME[,NAME]",
                        help=f"只跑指定组合（可重复/逗号分隔；可用：{','.join(K_CASE_BY_NAME)} 或 all）")
    parser.add_argument("--out", default="", help="JSON 汇总写入路径（缺省打印到 stdout）")
    parser.add_argument("--timeout", type=float, default=0.0,
                        help="所有组合的默认超时秒数（覆盖内置默认值；0=用内置）")
    parser.add_argument("--case-timeout", action="append", default=[], metavar="NAME=SECONDS",
                        help="单组合超时覆盖，可重复（如 --case-timeout current-only=300）")
    parser.add_argument("--work-dir", default="",
                        help="演练产物/临时根（缺省 mkdtemp；--dry-run 下不创建）")
    parser.add_argument("--keep-work", action="store_true", help="保留临时工作目录")
    parser.add_argument("--list", action="store_true", help="列出组合名、前置与产物判据后退出")
    # 内部探针入口：由本程序的编排器以子进程调用，不面向人工。
    parser.add_argument("--probe", default=argparse.SUPPRESS, help=argparse.SUPPRESS)
    parser.add_argument("--root", default=argparse.SUPPRESS, help=argparse.SUPPRESS)
    parser.add_argument("--old-bin", default=argparse.SUPPRESS, help=argparse.SUPPRESS)
    parser.add_argument("--baseline-commit", default=argparse.SUPPRESS,
                        help=argparse.SUPPRESS)
    parser.add_argument("--old-command-version", default=argparse.SUPPRESS,
                        help=argparse.SUPPRESS)
    parser.add_argument("--candidate-sha256", default=argparse.SUPPRESS,
                        help=argparse.SUPPRESS)
    args = parser.parse_args(v_argv)

    map_case_timeout: dict[str, float] = {}
    for str_item in args.case_timeout:
        if "=" not in str_item:
            parser.error(f"--case-timeout 需要 NAME=SECONDS：{str_item}")
        str_name, str_value = str_item.split("=", 1)
        str_name = str_name.strip()
        if str_name not in K_CASE_BY_NAME:
            parser.error(f"--case-timeout 未知组合：{str_name}")
        try:
            d_value = float(str_value)
        except ValueError:
            parser.error(f"--case-timeout 秒数非法：{str_item}")
        if d_value <= 0:
            parser.error(f"--case-timeout 必须为正：{str_item}")
        map_case_timeout[str_name] = d_value
    args.case_timeout = map_case_timeout
    if args.timeout < 0:
        parser.error("--timeout 不得为负")
    return args


if __name__ == "__main__":
    raise SystemExit(main())
