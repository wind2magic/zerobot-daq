"""发布脚本工作目录、--force 保留与切换语义回归（评审 P1 / P2）。

用临时 Git 仓库 + PATH 假命令实际执行脚本，不接触真实构建：
- ``SP_RELEASE_WORK_DIR`` 作为父目录时只创建并清理本次独占子目录；
- ``--force`` 在构建失败、包校验失败、最终 rename 失败时都不提前删除旧发布包；
- 最终 rename 失败必须回滚旧包，并保留新包与恢复副本现场；
- 成功时才原子替换旧包。
"""

from __future__ import annotations

import os
import shutil
import subprocess
from pathlib import Path

import pytest

kRepoRoot = Path(__file__).resolve().parents[2]
kScript = kRepoRoot / "scripts" / "make-release.sh"

kStub = r"""#!/usr/bin/env bash
set -u
name="$(basename "$0")"
mode="${SP_RELEASE_FAKE_MODE:-success}"
case "$name" in
  cmake)
    if [[ "$mode" == "build_fail" ]]; then exit 1; fi
    if [[ " $* " == *" -S "* ]]; then
      src=""; build=""
      while [[ $# -gt 0 ]]; do
        case "$1" in
          -S) src="$2"; shift 2 ;;
          -B) build="$2"; shift 2 ;;
          *) shift ;;
        esac
      done
      if [[ ! -f "$src/CMakeLists.txt" ]]; then
        echo "源码基线根缺少 CMakeLists.txt: $src" >&2
        exit 1
      fi
      work="$(dirname "$build")"
      mkdir -p "$build" "$work"
      {
        echo 'SP_ENABLE_FAILPOINTS:STRING=OFF'
        echo 'SP_ARGON2_LIBRARY:FILEPATH=/fake/libargon2.so'
        echo 'SP_ARGON2_HEADER:FILEPATH=/fake/argon2.h'
        echo 'GRPCPP_FOUND:INTERNAL=1'
        echo 'SP_PROTOC:FILEPATH=/fake/protoc'
        echo 'SP_GRPC_CPP_PLUGIN:FILEPATH=/fake/grpc_cpp_plugin'
        echo 'GRPCPP_VERSION:STRING=1.0.0'
      } > "$build/CMakeCache.txt"
      {
        echo '-- 节点 RPC: 启用'
        echo '-- Argon2: /fake/libargon2.so'
        echo '-- ICU: fake'
      } > "$work/configure.log"
      exit 0
    fi
    if [[ " $* " == *" --build "* ]]; then
      build="$2"
      if [[ " $* " == *" storage-server "* ]]; then
        printf '#!/usr/bin/env bash\nexit 0\n' > "$build/storage-server"
        chmod +x "$build/storage-server"
      fi
      exit 0
    fi
    exit 0
    ;;
  mv)
    if [[ "$mode" == "rename_fail" && " $* " == *".publish-"* ]]; then exit 1; fi
    exec /usr/bin/mv "$@"
    ;;
  sha256sum)
    if [[ "$mode" == "checksum_fail" && "${1:-}" == "-c" ]]; then exit 1; fi
    exec /usr/bin/sha256sum "$@"
    ;;
  npm)
    case "${1:-}" in
      run) mkdir -p dist; echo ok > dist/index.html ;;
      *) : ;;
    esac
    exit 0
    ;;
  gcc)
    if [[ "${1:-}" == "--version" ]]; then echo 'gcc (fake) 13'; fi
    if [[ "${1:-}" == "-dumpmachine" ]]; then echo 'x86_64-linux-gnu'; fi
    exit 0
    ;;
  node) echo 'v20.0.0'; exit 0 ;;
  pkg-config) echo '8.9.1'; exit 0 ;;
  ctest) exit 0 ;;
  *) exit 0 ;;
esac
"""


def _git(path_repo: Path, *v_args: str) -> None:
    subprocess.run(["git", "-C", str(path_repo), *v_args], check=True,
                   capture_output=True, text=True)


def _make_fake_repo(tmp_path: Path, b_nested: bool = True) -> Path:
    path_repo = tmp_path / "repo"
    # 默认复现真实布局：Git 根在上一级，发布脚本位于 storage_platform/scripts。
    path_platform = path_repo / "storage_platform" if b_nested else path_repo
    (path_platform / "scripts").mkdir(parents=True)
    shutil.copy2(kScript, path_platform / "scripts" / "make-release.sh")

    def write(str_rel: str, str_text: str, n_mode: int = 0o644) -> None:
        path_file = path_platform / str_rel
        path_file.parent.mkdir(parents=True, exist_ok=True)
        path_file.write_text(str_text, encoding="utf-8")
        path_file.chmod(n_mode)

    write("CMakeLists.txt", "cmake_minimum_required(VERSION 3.20)\n")
    write("README.md", "fixture\n")
    write("web/package.json", '{"scripts": {"build": "true", "test": "true"}}\n')
    write("python/sp_client/__init__.py", "")
    write("python/sp_admin/__init__.py", "")
    write("python/sp_cli/__init__.py", "")
    write("python/sp_cli/__main__.py", "print('sp help')\n")
    write("worker/sp_worker/__init__.py", "")
    write("worker/qc/__init__.py", "")
    write("pyproject.toml",
          '[build-system]\nrequires = ["setuptools>=68"]\n'
          '[tool.setuptools.packages.find]\nwhere = ["python"]\n')
    write("worker/pyproject.toml", '[build-system]\nrequires = ["setuptools>=68"]\n')
    write("scripts/fast_pytest.sh", "#!/usr/bin/env bash\nexit 0\n", 0o755)
    write("scripts/check_pytest_skips.py", "raise SystemExit(0)\n")
    write("proto/engine.proto", 'syntax = "proto3";\n')
    write("docs/api.md", "# api\n")
    write("docs/cli.md", "# cli\n")
    write("docs/release-acceptance.md", "# release\n")
    write("deploy/README.md", "# deploy\n")

    _git(path_repo, "init", "-q")
    _git(path_repo, "config", "user.email", "release-test@example.invalid")
    _git(path_repo, "config", "user.name", "release-test")
    _git(path_repo, "add", ".")
    _git(path_repo, "commit", "-q", "-m", "fixture")
    return path_platform


def _run_release(tmp_path: Path, str_mode: str, str_target_kind: str = "dir",
                 b_nested: bool = True, str_work_relation: str = "sibling",
                 b_keep_work: bool = False):
    path_platform = _make_fake_repo(tmp_path, b_nested=b_nested)
    path_bin = tmp_path / "bin"
    path_bin.mkdir()
    path_stub = path_bin / "stub"
    path_stub.write_text(kStub, encoding="utf-8")
    path_stub.chmod(0o755)
    for str_name in ("cmake", "mv", "sha256sum", "npm", "gcc", "node", "pkg-config",
                     "ctest"):
        (path_bin / str_name).symlink_to(path_stub)

    path_out_root = tmp_path / "out"
    path_old = path_out_root / "v1"
    if str_target_kind == "dangling_symlink":
        path_out_root.mkdir(parents=True)
        path_old.symlink_to(path_out_root / "missing-target")
    else:
        path_old.mkdir(parents=True)
        (path_old / "old.txt").write_text("keep me\n", encoding="utf-8")
    if str_work_relation == "equal":
        path_work_parent = path_old
        path_work_parent.mkdir(parents=True, exist_ok=True)
    elif str_work_relation == "descendant":
        path_work_parent = path_old / "work"
        path_work_parent.mkdir(parents=True)
    elif str_work_relation == "symlink":
        path_real_work = path_old / "work"
        path_real_work.mkdir(parents=True)
        path_work_parent = tmp_path / "work-link"
        path_work_parent.symlink_to(path_real_work)
    elif str_work_relation == "above":
        path_work_parent = tmp_path
    else:
        path_work_parent = tmp_path / "work-parent"
        path_work_parent.mkdir()
    path_sentinel = path_work_parent / "other-job.txt"
    path_sentinel.write_text("do not delete\n", encoding="utf-8")

    js_env = dict(os.environ)
    js_env["PATH"] = f"{path_bin}:{js_env.get('PATH', '')}"
    js_env["SP_RELEASE_WORK_DIR"] = str(path_work_parent)
    js_env["SP_RELEASE_OUT_DIR"] = str(path_out_root)
    js_env["SP_RELEASE_FAKE_MODE"] = str_mode
    if b_keep_work:
        js_env["SP_RELEASE_KEEP_WORK"] = "1"
    proc = subprocess.run(
        ["bash", str(path_platform / "scripts" / "make-release.sh"),
         "--force", "--release-type", "prototype", "v1"],
        cwd=str(path_platform), env=js_env, capture_output=True, text=True, timeout=180,
        check=False)
    return proc, path_out_root, path_old, path_work_parent, path_sentinel


def _assert_work_parent_clean(path_work_parent: Path, path_sentinel: Path) -> None:
    assert path_sentinel.read_text(encoding="utf-8") == "do not delete\n"
    assert [p.name for p in path_work_parent.iterdir()] == ["other-job.txt"], (
        "只允许清理脚本自己创建的工作子目录")


@pytest.mark.parametrize("str_mode", ["build_fail", "checksum_fail"])
def test_force_preserves_old_release_on_build_or_checksum_failure(tmp_path, str_mode):
    proc, _path_out_root, path_old, path_work_parent, path_sentinel = _run_release(
        tmp_path, str_mode)
    assert proc.returncode == 6, f"stdout={proc.stdout}\nstderr={proc.stderr}"
    assert (path_old / "old.txt").read_text(encoding="utf-8") == "keep me\n"
    _assert_work_parent_clean(path_work_parent, path_sentinel)


def test_force_rolls_back_and_preserves_recovery_on_final_rename_failure(tmp_path):
    proc, path_out_root, path_old, path_work_parent, path_sentinel = _run_release(
        tmp_path, "rename_fail")
    assert proc.returncode == 6, f"stdout={proc.stdout}\nstderr={proc.stderr}"
    # 旧包已回滚到原路径；新包作为可重试候选保留，恢复副本在回滚成功后删除。
    assert (path_old / "old.txt").read_text(encoding="utf-8") == "keep me\n"
    v_candidates = sorted(path_out_root.glob(".v1.publish-*"))
    assert len(v_candidates) == 1, "最终 rename 失败应保留已校验的新包候选"
    assert (v_candidates[0] / "SHA256SUMS").is_file()
    assert not list(path_out_root.glob(".v1.previous-*")), "回滚成功后应清理恢复副本"
    _assert_work_parent_clean(path_work_parent, path_sentinel)


def test_force_rejects_dangling_symlink_target_without_swapping(tmp_path):
    """--force 目标若是悬空符号链接，必须保守拒绝，不能顺着链接切换。"""
    proc, path_out_root, path_old, path_work_parent, path_sentinel = _run_release(
        tmp_path, "success", str_target_kind="dangling_symlink")
    assert proc.returncode == 6, f"stdout={proc.stdout}\nstderr={proc.stderr}"
    assert path_old.is_symlink()
    assert not (path_out_root / "missing-target").exists()
    # 新包保留为可重试候选，旧路径本身没有被替换。
    assert len(list(path_out_root.glob(".v1.publish-*"))) == 1
    _assert_work_parent_clean(path_work_parent, path_sentinel)


def test_force_replaces_old_release_only_after_new_package_is_ready(tmp_path):
    proc, path_out_root, path_old, path_work_parent, path_sentinel = _run_release(
        tmp_path, "success")
    assert proc.returncode == 0, f"stdout={proc.stdout}\nstderr={proc.stderr}"
    assert not (path_old / "old.txt").exists()
    assert (path_old / "MANIFEST.txt").is_file()
    assert (path_old / "SHA256SUMS").is_file()
    assert not list(path_out_root.glob(".v1.publish-*"))
    assert not list(path_out_root.glob(".v1.previous-*"))
    _assert_work_parent_clean(path_work_parent, path_sentinel)


@pytest.mark.parametrize("str_relation", ["equal", "descendant", "symlink"])
def test_force_rejects_work_parent_equal_or_inside_release_target(tmp_path, str_relation):
    """工作父目录等于/位于最终发布目录内时，--force 不能先建/移工作现场。

    KEEP_WORK=1 也必须无副作用保留 sentinel 与旧包：拒绝必须发生在 mkdir/mktemp/构建前。
    """
    proc, _path_out_root, path_old, path_work_parent, path_sentinel = _run_release(
        tmp_path, "success", str_work_relation=str_relation, b_keep_work=True)
    assert proc.returncode == 2, f"stdout={proc.stdout}\nstderr={proc.stderr}"
    assert path_sentinel.read_text(encoding="utf-8") == "do not delete\n"
    assert (path_old / "old.txt").read_text(encoding="utf-8") == "keep me\n"
    assert not list(path_work_parent.glob("sp-release-*")), "拒绝前不得创建本次工作目录"


def test_work_parent_above_output_is_allowed(tmp_path):
    """工作父目录是发布目录的上级时允许（不能过度拒绝合法布局）。"""
    proc, _path_out_root, path_old, path_work_parent, path_sentinel = _run_release(
        tmp_path, "success", str_work_relation="above")
    assert proc.returncode == 0, f"stdout={proc.stdout}\nstderr={proc.stderr}"
    assert (path_old / "MANIFEST.txt").is_file()
    assert path_sentinel.read_text(encoding="utf-8") == "do not delete\n"
    assert not list(path_work_parent.glob("sp-release-*"))


def test_release_from_repo_root_layout_still_works(tmp_path):
    """脚本位于 Git 根（prefix 为空）时保持原有导出行为。"""
    proc, path_out_root, path_old, _path_work_parent, _path_sentinel = _run_release(
        tmp_path, "success", b_nested=False)
    assert proc.returncode == 0, f"stdout={proc.stdout}\nstderr={proc.stderr}"
    assert (path_old / "MANIFEST.txt").is_file()
    assert (path_old / "SHA256SUMS").is_file()
    assert not list(path_out_root.glob(".v1.publish-*"))
