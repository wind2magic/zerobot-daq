#!/usr/bin/env python3
"""third_party 依赖清单校验：清单 ↔ 树内版本 ↔ 实际引用（整改条目 P1-3）。

为什么需要它：third_party/ 下的依赖是整棵「拷进树里」的，版本只能靠人去读 configure.ac /
version.h；同一目录里还有几百个受跟踪文件，谁真正参与构建、谁只是躺着，没人能一眼看出来。
清单（third_party/VERSION）是唯一事实来源，本脚本让下面四种情况在 CI 上立刻失败：

  1. 代码里升级了依赖、清单没改（清单写 X、树内是 Y）；
  2. 删了依赖目录、清单没改（或反之：清单登记了不存在的目录）；
  3. 引用标记与实际不符（referenced=no 却在构建路径命中引用，或标了 yes 却零命中）；
  4. 清单登记了一个没人校验的依赖（没有版本提取器 → 拒绝，避免「写了但不校验」的假安全）。

校验口径：
- 版本一致：清单 version 必须等于 evidence 文件解析出的版本。nlohmann/json 取
  NLOHMANN_JSON_VERSION_MAJOR/_MINOR/_PATCH，并与合并单头 json.hpp 的头注释交叉核对；
  log4cplus 取 LOG4CPLUS_MAKE_VERSION_STR，并与 configure.ac 的 AC_INIT 交叉核对。
  交叉核对能抓住「只改了一处」的半升级。
- 引用一致：referenced=yes 必须在检测范围（k_reference_scope）命中，referenced=no 必须零命中。
  范围是构建与运行路径，**不含** docs/ 与 third_party/ 自身：文档提到某个依赖不代表它在用；
  校验脚本自身因登记提取器会提到依赖名，因此扫描时排除它自己（k_script_relpath）。
- 目录一致：third_party/ 下的受跟踪依赖目录与清单一一对应。Git 根可能位于本目录的上级
  （本仓库的 storage_platform/ 就在上级 Git 根内），因此用 `git rev-parse --show-toplevel`
  解析，并把查询路径拼回仓库相对路径。rocksdb/protobuf 是受跟踪源码树；grpc 是 Git
  gitlink（子模块），版本锁定为 HEAD 记录的 commit。脚本只读索引/HEAD，不初始化、不修改
  vendor checkout。
- 归档限制：`git archive` 产物没有 Git 索引，也不含 gitlink。源码树仍逐项校验版本与引用；
  gitlink pin 无法核对时必须显式标记 SKIP，绝不能报告成“已全部一致”。

确定性：不联网、不写临时文件、不打印时间戳与绝对路径，输出按依赖名排序。同一 commit 两次
全新检出（git archive 到 /tmp/b1、/tmp/b2）输出逐字节相同，`diff` 为空。

判别性自测（造错必须非零退出，不需要真实构建）：

    tmp="$(mktemp -d)"
    git archive HEAD | tar -x -C "$tmp"
    python3 scripts/check_third_party_versions.py --root "$tmp"          # exit 0

    sed -i 's/^version    = 3.12.0$/version    = 3.12.1/' "$tmp/third_party/VERSION"
    python3 scripts/check_third_party_versions.py --root "$tmp"          # exit 1：清单 3.12.1 ≠ 树内 3.12.0

    sed -i 's/^referenced = yes$/referenced = no/' "$tmp/third_party/VERSION"
    python3 scripts/check_third_party_versions.py --root "$tmp"          # exit 1：在用依赖被标成未引用

    sed -i 's/^dir        = log4cplus$/dir        = log4cplus-x/' "$tmp/third_party/VERSION"
    python3 scripts/check_third_party_versions.py --root "$tmp"          # exit 1：清单与目录不一致

退出码：0＝已核对的依赖全部一致（归档缺少 gitlink 时输出 [SKIP] 并在结论中说明未核对项，
不代表全部验证通过）；1＝清单与树内不一致（版本/引用/目录/未登记提取器）；2＝用法或环境错误
（清单缺失、格式损坏、--root 不存在）。
"""

from __future__ import annotations

import argparse
import re
import sys
from dataclasses import dataclass
from pathlib import Path

k_script_path = Path(__file__).resolve()
# 本脚本相对仓库根的路径：扫描时排除它自己（它的提取器注册表必然出现依赖名）。
k_script_relpath = k_script_path.relative_to(k_script_path.parents[1]).as_posix()
k_default_root = k_script_path.parents[1]

k_manifest_relpath = "third_party/VERSION"
k_third_party_relpath = "third_party"

k_block_marker = "[[dep]]"
k_required_keys = ("dir", "name", "version", "upstream", "purpose", "referenced", "needle", "evidence")

# 引用检测范围：构建与运行路径。docs/ 与 third_party/ 自身不计（见模块 docstring）。
k_reference_scope = ("CMakeLists.txt", "src", "scripts", "python", "worker", "web", "proto", "deploy")

# 兼容旧口径：现在 rocksdb/protobuf 源码与 grpc gitlink 都已被 Git 跟踪，全部进入清单。
# 保留空集合是给非 git 归档检出的目录枚举分支用的（归档里每个存在的目录都算受跟踪）。
k_untracked_dirs = frozenset()

# 扫描时跳过的生成物/缓存目录：否则 node_modules、构建产物会被当成引用证据。
k_skip_dir_names = frozenset(
    {
        ".git",
        ".venv",
        "venv",
        "__pycache__",
        ".pytest_cache",
        ".mypy_cache",
        "node_modules",
        "dist",
        "dist-release",
        "site-packages",
    }
)


class ManifestError(Exception):
    """清单格式/环境错误（退出码 2）。版本提取器也用同一异常报解析失败，那一类按依赖项计入
    「清单与树内不一致」（退出码 1）——两者都是失败，但排查方向不同：改清单 vs 改提取器。"""


@dataclass(frozen=True)
class Dep:
    """清单里的一项依赖。字段与 third_party/VERSION 的 key 一一对应。"""

    str_dir: str
    str_name: str
    str_version: str
    str_upstream: str
    str_purpose: str
    str_referenced: str
    str_needle: str
    str_evidence: str


def _read_text(path_file: Path) -> str:
    try:
        return path_file.read_text(encoding="utf-8", errors="replace")
    except OSError as exc:
        raise ManifestError(f"读取失败：{path_file.as_posix()}（{exc}）") from exc


def _extract_nlohmann(path_root: Path) -> tuple[str, str]:
    """返回 (树内版本, 取证文件相对路径)。"""
    str_rel = "third_party/nlohmann/detail/abi_macros.hpp"
    str_text = _read_text(path_root / str_rel)
    v_parts: list[str] = []
    for str_suffix in ("MAJOR", "MINOR", "PATCH"):
        m_match = re.search(
            rf"^#define\s+NLOHMANN_JSON_VERSION_{str_suffix}\s+(\d+)", str_text, re.MULTILINE
        )
        if m_match is None:
            raise ManifestError(f"{str_rel}：找不到 NLOHMANN_JSON_VERSION_{str_suffix}（版本宏形态变了？）")
        v_parts.append(m_match.group(1))
    str_version = ".".join(v_parts)

    # 交叉核对：合并单头的头注释也写着版本；两处不一致说明树被手工改过或只升级了一半。
    str_header = "\n".join(_read_text(path_root / "third_party/nlohmann/json.hpp").splitlines()[:8])
    m_header = re.search(r"\bversion\s+(\d+\.\d+\.\d+)\b", str_header)
    if m_header is None:
        raise ManifestError("third_party/nlohmann/json.hpp：头注释里找不到 version X.Y.Z")
    if m_header.group(1) != str_version:
        raise ManifestError(
            f"树内版本自相矛盾：abi_macros.hpp 是 {str_version}，"
            f"json.hpp 头注释是 {m_header.group(1)}"
        )
    return str_version, str_rel


def _extract_log4cplus(path_root: Path) -> tuple[str, str]:
    """返回 (树内版本, 取证文件相对路径)。"""
    str_rel = "third_party/log4cplus/include/log4cplus/version.h"
    str_text = _read_text(path_root / str_rel)
    m_ver = re.search(
        r"^#define\s+LOG4CPLUS_VERSION_STR\s+LOG4CPLUS_MAKE_VERSION_STR"
        r"\(\s*(\d+)\s*,\s*(\d+)\s*,\s*(\d+)\s*\)\s*$",
        str_text,
        re.MULTILINE,
    )
    if m_ver is None:
        raise ManifestError(f"{str_rel}：找不到 LOG4CPLUS_MAKE_VERSION_STR(major, minor, patch)")
    str_version = ".".join(m_ver.groups())

    # 交叉核对：autotools 构建入口的 AC_INIT 是同一份版本的另一处声明。
    str_ac_rel = "third_party/log4cplus/configure.ac"
    m_ac = re.search(
        r"^AC_INIT\(\s*\[log4cplus\]\s*,\s*\[(\d+\.\d+\.\d+)\]\s*\)\s*$",
        _read_text(path_root / str_ac_rel),
        re.MULTILINE,
    )
    if m_ac is None:
        raise ManifestError(f"{str_ac_rel}：找不到 AC_INIT([log4cplus],[X.Y.Z])")
    if m_ac.group(1) != str_version:
        raise ManifestError(
            f"树内版本自相矛盾：version.h 是 {str_version}，configure.ac 是 {m_ac.group(1)}"
        )
    return str_version, str_rel


def _extract_protobuf(path_root: Path) -> tuple[str, str]:
    """返回 (树内版本, 取证文件相对路径)。"""
    str_rel = "third_party/protobuf/CMakeLists.txt"
    str_text = _read_text(path_root / str_rel)
    m_ver = re.search(
        r'^set\(protobuf_VERSION_STRING\s+"([0-9]+\.[0-9]+\.[0-9]+)"\)\s*$',
        str_text,
        re.MULTILINE,
    )
    if m_ver is None:
        raise ManifestError(f"{str_rel}：找不到 set(protobuf_VERSION_STRING \"X.Y.Z\")")
    return m_ver.group(1), str_rel


def _extract_rocksdb(path_root: Path) -> tuple[str, str]:
    """返回 (树内版本, 取证文件相对路径)。"""
    str_rel = "third_party/rocksdb/include/rocksdb/version.h"
    str_text = _read_text(path_root / str_rel)
    v_parts: list[str] = []
    for str_suffix in ("MAJOR", "MINOR", "PATCH"):
        m_match = re.search(
            rf"^#define\s+ROCKSDB_{str_suffix}\s+(\d+)", str_text, re.MULTILINE)
        if m_match is None:
            raise ManifestError(f"{str_rel}：找不到 ROCKSDB_{str_suffix}")
        v_parts.append(m_match.group(1))
    return ".".join(v_parts), str_rel


def _extract_gitlink(path_root: Path, str_dir: str) -> tuple[str, str]:
    """返回 (Git index 记录的 gitlink commit, evidence 标识)。

    Note:
        版本锁定的是 Git 索引里的子模块 commit，不需要初始化或修改 vendor checkout。
        非 git 检出（git archive）没有 gitlink 信息，调用方必须先按 ``_git_toplevel``
        判断并显式跳过，不能把“无法核对”伪装成通过。
    """
    path_top = _git_toplevel(path_root)
    if path_top is None:
        raise ManifestError(
            f"third_party/{str_dir}/ 是 gitlink，但当前检出没有 Git 索引，无法核对 pin")
    import subprocess

    str_prefix = _git_prefix(path_root, path_top)
    str_query = (f"{str_prefix}/{k_third_party_relpath}/{str_dir}"
                 if str_prefix else f"{k_third_party_relpath}/{str_dir}")
    try:
        obj_proc = subprocess.run(
            ["git", "-C", str(path_top), "ls-tree", "HEAD", "--", str_query],
            check=True,
            capture_output=True,
            text=True,
        )
    except (OSError, subprocess.CalledProcessError) as exc:
        raise ManifestError(f"无法读取 third_party/{str_dir}/ 的 gitlink pin: {exc}") from exc
    for str_line in obj_proc.stdout.splitlines():
        str_meta, _, _str_path = str_line.partition("\t")
        v_fields = str_meta.split()
        if len(v_fields) >= 3 and v_fields[0] == "160000":
            return v_fields[2], f"gitlink:{k_third_party_relpath}/{str_dir}"
    raise ManifestError(
        f"third_party/{str_dir}/ 在 HEAD 中不是 gitlink（清单声明为子模块）")


def _extract_grpc(path_root: Path) -> tuple[str, str]:
    return _extract_gitlink(path_root, "grpc")


# 依赖名 → 版本提取器。新增依赖必须在这里登记，否则清单里那一项会被判为「无人校验」。
k_version_extractors = {
    "log4cplus": _extract_log4cplus,
    "nlohmann/json": _extract_nlohmann,
    "protobuf": _extract_protobuf,
    "rocksdb": _extract_rocksdb,
    "grpc": _extract_grpc,
}

# 只存在于 Git index 的 gitlink 依赖：归档检出无法核对 pin，必须显式跳过而不是误报通过。
k_gitlink_dirs = frozenset({"grpc"})


def _parse_manifest(path_manifest: Path) -> list[Dep]:
    v_deps: list[Dep] = []
    dct_fields: dict[str, str] = {}
    n_block_line = 0
    n_last_line = 0

    def _finish_block(n_line: int) -> None:
        v_missing = [str_key for str_key in k_required_keys if str_key not in dct_fields]
        if v_missing:
            raise ManifestError(f"{k_manifest_relpath}:{n_block_line}：[[dep]] 块缺字段 {', '.join(v_missing)}")
        if dct_fields["referenced"] not in ("yes", "no"):
            raise ManifestError(
                f"{k_manifest_relpath}:{n_line}：referenced 只能是 yes / no，实际是 "
                f"{dct_fields['referenced']!r}"
            )
        for str_key in ("dir", "name", "version", "needle", "evidence", "purpose", "upstream"):
            if not dct_fields[str_key].strip():
                raise ManifestError(f"{k_manifest_relpath}:{n_line}：{str_key} 不能为空")
        v_deps.append(
            Dep(
                str_dir=dct_fields["dir"],
                str_name=dct_fields["name"],
                str_version=dct_fields["version"],
                str_upstream=dct_fields["upstream"],
                str_purpose=dct_fields["purpose"],
                str_referenced=dct_fields["referenced"],
                str_needle=dct_fields["needle"],
                str_evidence=dct_fields["evidence"],
            )
        )

    for n_line, str_line in enumerate(path_manifest.read_text(encoding="utf-8").splitlines(), 1):
        n_last_line = n_line
        str_stripped = str_line.strip()
        if not str_stripped or str_stripped.startswith("#"):
            continue
        if str_stripped == k_block_marker:
            if dct_fields:
                _finish_block(n_line)
            dct_fields = {}
            n_block_line = n_line
            continue
        if "=" not in str_stripped:
            raise ManifestError(f"{k_manifest_relpath}:{n_line}：既不是 {k_block_marker} 也不是 key = value")
        str_key, str_value = str_stripped.split("=", 1)
        str_key = str_key.strip()
        str_value = str_value.strip()
        if str_key not in k_required_keys:
            raise ManifestError(
                f"{k_manifest_relpath}:{n_line}：未知字段 {str_key!r}（允许：{', '.join(k_required_keys)}）"
            )
        if str_key in dct_fields:
            raise ManifestError(f"{k_manifest_relpath}:{n_line}：字段 {str_key!r} 重复")
        dct_fields[str_key] = str_value

    if dct_fields:
        _finish_block(n_last_line)
    if not v_deps:
        raise ManifestError(f"{k_manifest_relpath}：没有任何 [[dep]] 块")

    v_names = [dep.str_name for dep in v_deps]
    v_dups = sorted({str_name for str_name in v_names if v_names.count(str_name) > 1})
    if v_dups:
        raise ManifestError(f"{k_manifest_relpath}：依赖名重复 {', '.join(v_dups)}")
    return v_deps


def _git_toplevel(path_root: Path) -> Path | None:
    """解析 path_root 所属 Git 根；非 git 检出（git archive）返回 None。

    不能只看 ``path_root/.git``：项目位于更大的仓库子目录时（本仓库的
    ``storage_platform/`` 就在上级 Git 根内），那样会误判成“无索引”并跳过所有受跟踪
    依赖。这里用 ``git rev-parse --show-toplevel`` 向上解析，且要求结果确实是
    path_root 的祖先/自身。
    """
    import subprocess

    try:
        obj_proc = subprocess.run(
            ["git", "-C", str(path_root), "rev-parse", "--show-toplevel"],
            check=True,
            capture_output=True,
            text=True,
        )
    except (OSError, subprocess.CalledProcessError):
        return None
    str_top = obj_proc.stdout.strip()
    if not str_top:
        return None
    path_top = Path(str_top).resolve()
    try:
        path_root.resolve().relative_to(path_top)
    except ValueError:
        return None
    return path_top


def _git_prefix(path_root: Path, path_top: Path) -> str:
    """path_root 相对 Git 根的 POSIX 前缀（Git 根本身为空串）。"""
    str_rel = path_root.resolve().relative_to(path_top).as_posix()
    return "" if str_rel == "." else str_rel


def _git_ls_files(path_root: Path, v_paths: tuple[str, ...]) -> list[str] | None:
    """受跟踪文件（相对 path_root 的路径）。非 git 检出（git archive）返回 None。

    只用本地 git、不联网：能读到索引时，「引用」的口径就与 `git grep` 完全一致（只算受跟踪
    文件），不会被工作区里未跟踪的临时文件影响。Git 根可能位于 path_root 的上级；
    查询路径按 Git 根拼接前缀后再剥回 path_root 相对路径。
    """
    path_top = _git_toplevel(path_root)
    if path_top is None:
        return None
    import subprocess

    str_prefix = _git_prefix(path_root, path_top)
    v_query = [f"{str_prefix}/{str_rel}" if str_prefix else str_rel for str_rel in v_paths]
    try:
        obj_proc = subprocess.run(
            ["git", "-C", str(path_top), "ls-files", "-z", "--", *v_query],
            check=True,
            capture_output=True,
        )
    except (OSError, subprocess.CalledProcessError):
        return None
    v_out: list[str] = []
    str_lead = f"{str_prefix}/" if str_prefix else ""
    for str_rel in obj_proc.stdout.decode("utf-8", "replace").split("\0"):
        if not str_rel:
            continue
        if str_lead:
            if not str_rel.startswith(str_lead):
                continue
            str_rel = str_rel[len(str_lead):]
        v_out.append(str_rel)
    return v_out


def _gitlink_dirs(path_root: Path) -> set[str]:
    """third_party/ 下由 Git index 记录为 gitlink（子模块）的一级目录。"""
    path_top = _git_toplevel(path_root)
    if path_top is None:
        return set()
    import subprocess

    str_prefix = _git_prefix(path_root, path_top)
    str_query = f"{str_prefix}/{k_third_party_relpath}" if str_prefix else k_third_party_relpath
    try:
        obj_proc = subprocess.run(
            ["git", "-C", str(path_top), "ls-files", "-s", "-z", "--", str_query],
            check=True,
            capture_output=True,
        )
    except (OSError, subprocess.CalledProcessError):
        return set()
    v_dirs: set[str] = set()
    str_lead = (f"{str_prefix}/{k_third_party_relpath}/"
                if str_prefix else f"{k_third_party_relpath}/")
    for by_entry in obj_proc.stdout.split(b"\0"):
        if not by_entry:
            continue
        str_entry = by_entry.decode("utf-8", "replace")
        # 格式：<mode> <object> <stage>\t<path>
        str_meta, _, str_path = str_entry.partition("\t")
        if not str_path.startswith(str_lead):
            continue
        if str_meta.split(" ", 1)[0] != "160000":
            continue
        str_dir = str_path[len(str_lead):].split("/", 1)[0]
        if str_dir:
            v_dirs.add(str_dir)
    return v_dirs


def _tracked_dep_dirs(path_root: Path) -> set[str] | None:
    """third_party/ 下含受跟踪文件或 gitlink 的一级目录。非 git 检出返回 None。"""
    v_tracked = _git_ls_files(path_root, (k_third_party_relpath,))
    if v_tracked is None:
        return None
    v_dirs: set[str] = set()
    for str_rel in v_tracked:
        v_parts = str_rel.split("/")
        if len(v_parts) >= 3 and v_parts[0] == k_third_party_relpath:
            v_dirs.add(v_parts[1])
    # gitlink 本身在 ls-files 中就是一条路径（grpc），上面的 len>=3 判断已覆盖；
    # 这里保留显式合并，便于将来 gitlink 以其他形式出现时不静默漏掉。
    v_dirs |= _gitlink_dirs(path_root)
    return v_dirs


def _scan_files(path_root: Path) -> list[Path]:
    """检测范围里的源码文件（跳过生成物/缓存目录与校验脚本自身）。

    有 git 索引时只取受跟踪文件（与 `git grep` 同口径）；git archive 出来的目录没有索引，
    此时目录里每个文件按定义都是受跟踪文件，直接遍历即可——两条路径对同一 commit 结果相同。
    """
    v_tracked = _git_ls_files(path_root, k_reference_scope)
    if v_tracked is None:
        v_relpaths: list[str] = []
        for str_entry in k_reference_scope:
            path_entry = path_root / str_entry
            if path_entry.is_file():
                v_relpaths.append(str_entry)
                continue
            if not path_entry.is_dir():
                continue
            for path_file in sorted(path_entry.rglob("*")):
                if path_file.is_file():
                    v_relpaths.append(path_file.relative_to(path_root).as_posix())
    else:
        v_relpaths = v_tracked

    v_files: list[Path] = []
    for str_rel in sorted(set(v_relpaths)):
        if str_rel == k_script_relpath:  # 本脚本的提取器注册表必然出现依赖名
            continue
        v_parts = str_rel.split("/")[:-1]
        if any(str_part in k_skip_dir_names or str_part.startswith("build") for str_part in v_parts):
            continue
        path_file = path_root / str_rel
        if not path_file.is_file():
            continue
        v_files.append(path_file)
    return v_files


def _find_hits(path_root: Path, v_files: list[Path], str_needle: str) -> tuple[int, list[str]]:
    """返回 (命中行数, ['路径:行号', ...])；大小写不敏感，按路径排序，路径为仓库内相对路径。"""
    b_needle = str_needle.lower().encode("utf-8")
    n_lines_total = 0
    v_hits: list[str] = []
    for path_file in v_files:
        try:
            b_data = path_file.read_bytes().lower()
        except OSError:
            continue
        if b_needle not in b_data:
            continue
        for n_line, b_line in enumerate(b_data.splitlines(), 1):
            if b_needle in b_line:
                n_lines_total += 1
                if len(v_hits) < 12:
                    v_hits.append(f"{path_file.relative_to(path_root).as_posix()}:{n_line}")
    return n_lines_total, v_hits


def main(argv: list[str]) -> int:
    obj_parser = argparse.ArgumentParser(
        prog="check_third_party_versions.py",
        description="校验 third_party/VERSION 与树内依赖版本、实际引用是否一致（P1-3）。",
    )
    obj_parser.add_argument("--root", default=str(k_default_root), help="仓库根目录（默认：本脚本所在仓库）")
    obj_args = obj_parser.parse_args(argv)
    path_root = Path(obj_args.root).resolve()

    path_manifest = path_root / k_manifest_relpath
    if not path_manifest.is_file():
        print(f"错误：找不到清单 {k_manifest_relpath}（--root {obj_args.root}）", file=sys.stderr)
        return 2
    if not (path_root / k_third_party_relpath).is_dir():
        print(f"错误：{k_third_party_relpath}/ 不存在（--root {obj_args.root}）", file=sys.stderr)
        return 2

    try:
        v_deps = _parse_manifest(path_manifest)
    except ManifestError as exc:
        print(f"错误：{exc}", file=sys.stderr)
        return 2

    v_deps_sorted = sorted(v_deps, key=lambda dep: dep.str_name)
    v_files = _scan_files(path_root)
    v_failures: list[str] = []
    v_report: list[str] = []
    v_skips: list[str] = []

    # 目录一致：受跟踪依赖目录 ↔ 清单。
    set_tracked = _tracked_dep_dirs(path_root)
    set_manifest_dirs = {dep.str_dir for dep in v_deps}
    if set_tracked is not None:
        set_present = set_tracked
        # .gitignore 忽略的本地源码树不该被跟踪；被跟踪说明有人 git add 了它，清单需要更新。
        for str_dir in sorted(k_untracked_dirs & set_tracked):
            v_failures.append(
                f"目录 {k_third_party_relpath}/{str_dir}/ 被 .gitignore 忽略却出现在 git 索引里："
                f"要么从索引移除，要么写进 {k_manifest_relpath} 并从脚本 k_untracked_dirs 删掉"
            )
    else:
        set_present = {
            path_dir.name
            for path_dir in sorted((path_root / k_third_party_relpath).iterdir())
            if path_dir.is_dir() and path_dir.name not in k_untracked_dirs
        }
    for str_dir in sorted(set_present - set_manifest_dirs):
        v_failures.append(
            f"目录 {k_third_party_relpath}/{str_dir}/ 在树内但不在 {k_manifest_relpath} 里："
            f"新增依赖必须同时登记清单与版本提取器"
        )
    for str_dir in sorted(set_manifest_dirs - set_present):
        # 非 git 检出（git archive）不含 gitlink 条目；只能显式跳过，不能当成目录缺失失败，
        # 也不能因为“没报错”就声称 pin 已核对。
        if set_tracked is None and str_dir in k_gitlink_dirs:
            continue
        v_failures.append(
            f"{k_manifest_relpath} 登记了 dir = {str_dir}，但 {k_third_party_relpath}/{str_dir}/ "
            f"不存在或没有受跟踪文件（删目录忘了改清单，或目录名写错）"
        )

    # 版本与引用一致：逐项校验。
    for dep in v_deps_sorted:
        n_fail_before = len(v_failures)
        if dep.str_dir in k_gitlink_dirs and set_tracked is None:
            str_reason = (
                f"{dep.str_name}：归档/非 git 检出没有 Git 索引，无法核对 gitlink pin "
                f"{dep.str_version}（不是通过项）")
            v_skips.append(str_reason)
            v_report.append(f"  [skip] {dep.str_name} {dep.str_version}  {str_reason}")
            continue
        obj_extractor = k_version_extractors.get(dep.str_name)
        if obj_extractor is None:
            v_failures.append(
                f"{dep.str_name}：没有登记版本提取器 —— 在 scripts/check_third_party_versions.py 的 "
                f"k_version_extractors 里补上，否则这一项等于没人校验"
            )
            v_report.append(f"  [FAIL] {dep.str_name} {dep.str_version}  未登记版本提取器")
            continue
        try:
            str_found, str_evidence = obj_extractor(path_root)
        except ManifestError as exc:
            v_failures.append(f"{dep.str_name}：{exc}")
            v_report.append(f"  [FAIL] {dep.str_name} {dep.str_version}  版本取证失败：{exc}")
            continue
        if dep.str_evidence != str_evidence:
            v_failures.append(
                f"{dep.str_name}：清单 evidence = {dep.str_evidence}，"
                f"但提取器解析的是 {str_evidence}（声明与校验必须指向同一文件）"
            )
        if dep.str_version != str_found:
            v_failures.append(
                f"{dep.str_name}：清单写 {dep.str_version}，树内 {str_evidence} 解析为 {str_found}"
            )

        n_hits, v_hits = _find_hits(path_root, v_files, dep.str_needle)
        str_scope = ", ".join(k_reference_scope)
        if dep.str_referenced == "yes" and n_hits == 0:
            v_failures.append(
                f"{dep.str_name}：referenced=yes，但检测范围（{str_scope}）里找不到 "
                f"{dep.str_needle!r} 的任何引用（依赖已删除或从未接入？）"
            )
        elif dep.str_referenced == "no" and n_hits > 0:
            v_failures.append(
                f"{dep.str_name}：referenced=no，但检测范围（{str_scope}）里命中 "
                f"{n_hits} 处引用：{', '.join(v_hits)} —— 接进构建就把它改成 referenced=yes，"
                f"否则不该有引用"
            )

        if dep.str_referenced == "yes":
            str_ref = f"{'referenced=yes':<15}范围内 {n_hits} 处引用"
            v_lines = [f"    {v_hit}" for v_hit in v_hits]
            if n_hits > len(v_hits):
                v_lines.append(f"    …（共 {n_hits} 处，只列前 {len(v_hits)} 处）")
        else:
            str_ref = f"{'referenced=no':<15}范围内 {n_hits} 处引用（要求 0）"
            v_lines = []
        v_report.append(
            f"  [{'ok  ' if len(v_failures) == n_fail_before else 'FAIL'}] "
            f"{dep.str_name} {dep.str_version}  evidence {dep.str_evidence} → {str_found}  {str_ref}"
        )
        v_report.extend(v_lines)

    print(f"third_party 依赖清单校验：清单 {k_manifest_relpath}，依赖 {len(v_deps_sorted)} 项")
    print(f"引用检测范围：{', '.join(k_reference_scope)}（docs/ 与 {k_third_party_relpath}/ 自身不计）")
    print("")
    for str_line in v_report:
        print(str_line)
    if v_skips:
        print("")
        print(f"未核对（{len(v_skips)} 项，归档限制；不计为通过）：")
        for str_line in v_skips:
            print(f"  [SKIP] {str_line}")
    if v_failures:
        print("")
        print(f"不一致（{len(v_failures)}）：")
        for str_line in v_failures:
            print(f"  [FAIL] {str_line}")
        print("")
        print(f"结论：{len(v_failures)} 项不一致（exit 1）")
        return 1
    print("")
    n_verified = len(v_deps_sorted) - len(v_skips)
    if v_skips:
        print(f"结论：已核对 {n_verified} 项依赖的清单、树内版本与引用标记一致；"
              f"{len(v_skips)} 项因归档/非 git 检出无法核对（exit 0，但不代表全部依赖已验证）")
    else:
        print(f"结论：{len(v_deps_sorted)} 项依赖的清单、树内版本与引用标记全部一致（exit 0）")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
