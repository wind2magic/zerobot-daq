"""third_party 依赖清单校验：嵌套 Git 根、gitlink 与归档限制。

评审发现脚本只认 ``storage_platform/.git``：本仓库的 Git 根在上一级，脚本因此误走
“无索引”分支，把已跟踪的 gRPC gitlink 与 protobuf/RocksDB 源码排除在外，报告只
2 项一致。这里在临时仓库里复现真实布局（Git 根在 storage_platform 上级），并同时
覆盖 git archive 检出：源码树仍核对，gitlink pin 必须显式 SKIP，不能误报全部通过。
"""

from __future__ import annotations

import io
import subprocess
import sys
import tarfile
from pathlib import Path

kRepoRoot = Path(__file__).resolve().parents[2]
kScript = kRepoRoot / "scripts" / "check_third_party_versions.py"
kGrpcPin = "816d41355f831fdaec27e3d4cb4e5d3fe0d55637"


def _write(path: Path, text: str) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text, encoding="utf-8")


def _make_repo(path_repo: Path) -> None:
    root = path_repo / "storage_platform"
    _write(root / "CMakeLists.txt",
           "# log4cplus nlohmann third_party/rocksdb\n"
           "add_subdirectory(third_party/log4cplus)\n"
           "target_include_directories(sp_core PRIVATE third_party)\n"
           "option(SP_USE_BUNDLED_ROCKSDB \"third_party/rocksdb\" OFF)\n")
    _write(root / "src" / "placeholder.cpp", "// build path\n")
    _write(root / "third_party" / "log4cplus" / "include" / "log4cplus" / "version.h",
           "#define LOG4CPLUS_VERSION_STR LOG4CPLUS_MAKE_VERSION_STR(3, 0, 0)\n")
    _write(root / "third_party" / "log4cplus" / "configure.ac",
           "AC_INIT([log4cplus],[3.0.0])\n")
    _write(root / "third_party" / "nlohmann" / "detail" / "abi_macros.hpp",
           "#define NLOHMANN_JSON_VERSION_MAJOR 3\n"
           "#define NLOHMANN_JSON_VERSION_MINOR 12\n"
           "#define NLOHMANN_JSON_VERSION_PATCH 0\n")
    _write(root / "third_party" / "nlohmann" / "json.hpp",
           "// version 3.12.0\n")
    _write(root / "third_party" / "protobuf" / "CMakeLists.txt",
           'set(protobuf_VERSION_STRING "7.37.0")\n')
    _write(root / "third_party" / "rocksdb" / "include" / "rocksdb" / "version.h",
           "#define ROCKSDB_MAJOR 11\n"
           "#define ROCKSDB_MINOR 12\n"
           "#define ROCKSDB_PATCH 0\n")
    _write(root / "third_party" / "VERSION", f"""\
[[dep]]
dir        = log4cplus
name       = log4cplus
version    = 3.0.0
upstream   = local
purpose    = test
referenced = yes
needle     = log4cplus
evidence   = third_party/log4cplus/include/log4cplus/version.h

[[dep]]
dir        = nlohmann
name       = nlohmann/json
version    = 3.12.0
upstream   = local
purpose    = test
referenced = yes
needle     = nlohmann
evidence   = third_party/nlohmann/detail/abi_macros.hpp

[[dep]]
dir        = protobuf
name       = protobuf
version    = 7.37.0
upstream   = local
purpose    = reference only
referenced = no
needle     = third_party/protobuf
evidence   = third_party/protobuf/CMakeLists.txt

[[dep]]
dir        = rocksdb
name       = rocksdb
version    = 11.12.0
upstream   = local
purpose    = optional bundled build
referenced = yes
needle     = third_party/rocksdb
evidence   = third_party/rocksdb/include/rocksdb/version.h

[[dep]]
dir        = grpc
name       = grpc
version    = {kGrpcPin}
upstream   = gitlink
purpose    = reference only
referenced = no
needle     = third_party/grpc
evidence   = gitlink:third_party/grpc
""")

    def _git(*v_args: str) -> None:
        subprocess.run(["git", "-C", str(path_repo), *v_args], check=True,
                       capture_output=True, text=True)

    _git("init", "-q")
    _git("config", "user.email", "deps-test@example.invalid")
    _git("config", "user.name", "deps-test")
    _git("add", ".")
    _git("update-index", "--add", "--cacheinfo",
         f"160000,{kGrpcPin},storage_platform/third_party/grpc")
    _git("commit", "-q", "-m", "deps fixture")


def _run(path_root: Path) -> subprocess.CompletedProcess:
    return subprocess.run(
        [sys.executable, str(kScript), "--root", str(path_root)],
        capture_output=True, text=True, timeout=120, check=False)


def test_nested_git_root_and_gitlink_are_checked(tmp_path):
    _make_repo(tmp_path / "repo")
    proc = _run(tmp_path / "repo" / "storage_platform")
    assert proc.returncode == 0, proc.stdout + proc.stderr
    assert "依赖 5 项" in proc.stdout
    assert "grpc " + kGrpcPin in proc.stdout
    assert "protobuf 7.37.0" in proc.stdout
    assert "rocksdb 11.12.0" in proc.stdout
    assert "全部一致" in proc.stdout


def test_archive_source_is_checked_and_gitlink_is_honestly_skipped(tmp_path):
    _make_repo(tmp_path / "repo")
    path_archive = tmp_path / "archive"
    path_archive.mkdir()
    obj_archive = subprocess.run(
        ["git", "-C", str(tmp_path / "repo"), "archive", "HEAD"],
        check=True, capture_output=True)
    with tarfile.open(fileobj=io.BytesIO(obj_archive.stdout), mode="r:") as tar:
        try:  # 3.12+ 支持 filter；旧解释器回退到普通解包（自建归档，路径可控）。
            tar.extractall(path_archive, filter="data")
        except TypeError:
            tar.extractall(path_archive)

    proc = _run(path_archive / "storage_platform")
    assert proc.returncode == 0, proc.stdout + proc.stderr
    assert "[skip] grpc" in proc.stdout
    assert "已核对 4 项" in proc.stdout
    assert "全部一致" not in proc.stdout, "归档缺少 gitlink 时不得报告全部一致"
    # 源码树依赖仍必须实际核对，而不是因为无索引就整体跳过。
    assert "protobuf 7.37.0" in proc.stdout
    assert "rocksdb 11.12.0" in proc.stdout
