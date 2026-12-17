"""`scripts/ci_local.sh` 的依赖选择契约。

README 明确：树内 `third_party/rocksdb`（11.x）与当前数据库打开接口不兼容，必须使用
已安装的 RocksDB 8.9.1，不得启用 `SP_USE_BUNDLED_ROCKSDB`。

旧的 `ci_local.sh` 只在缓存为空时依赖 CMake 默认值；复用已有 `build/CMakeCache.txt`
（其中 `SP_USE_BUNDLED_ROCKSDB=ON`）时会悄悄选回树内 11.x，构建很久后才失败。
本回归锁定：三个 CI 构建目录共用的基参数必须显式 `-DSP_USE_BUNDLED_ROCKSDB=OFF`。

同时锁定构建目录的路径语义：`SP_CI_*_BUILD_DIR` 的绝对路径必须原样保留，相对路径
才拼仓库根，且配置/构建/ctest/选二进制/清理共用同一解析结果。

Web 严格构建则锁定为：保留 npm 脚本的 `tsc -b`，但 Vite 产物写入 `SP_CI_RUN_DIR`
下的唯一子目录，不覆盖受版本控制的 `web/dist`。
"""

from __future__ import annotations

import re
import shlex
import shutil
import subprocess
from pathlib import Path

import pytest

k_repo_root = Path(__file__).resolve().parents[2]
k_path_script = k_repo_root / "scripts" / "ci_local.sh"


def _base_args_block() -> str:
    """取出 `v_base_cmake_args=( ... )` 的赋值块（到行首 `)` 为止）。"""
    str_src = k_path_script.read_text(encoding="utf-8")
    match = re.search(r"v_base_cmake_args=\((.*?)\)", str_src, re.DOTALL)
    assert match, "找不到 v_base_cmake_args 数组定义"
    return match.group(1)


def test_base_args_force_supported_rocksdb() -> None:
    """基参数必须显式关闭树内 RocksDB，旧缓存不能翻回 ON。"""
    assert "-DSP_USE_BUNDLED_ROCKSDB=OFF" in _base_args_block()


def test_all_ci_build_dirs_share_base_args() -> None:
    """生产 / gRPC / 故障注入三个目录都必须从基参数派生。"""
    str_src = k_path_script.read_text(encoding="utf-8")
    str_suffix = r'=\("\$\{v_base_cmake_args\[@\]\}"'
    for str_name in ("v_cmake_args", "v_grpc_cmake_args", "v_fp_cmake_args"):
        assert re.search(re.escape(str_name) + str_suffix, str_src), (
            f"{str_name} 未从 v_base_cmake_args 派生，可能漏掉 RocksDB 约束")


# —— 构建目录路径语义 ——
# 回归：SP_CI_BUILD_DIR=/tmp/x 曾被无条件拼成 <repo>/tmp/x，随后配置/构建/ctest/选
# 二进制/清理各走各的路径。这里把脚本里的 resolve_build_dir 原样取出，在受控
# k_repo_root 下执行，只验证纯路径语义，不触发任何构建。


def _function_block(str_name: str) -> str:
    """取出脚本中名为 str_name 的 shell 函数定义（到行首 `}` 为止）。"""
    str_src = k_path_script.read_text(encoding="utf-8")
    match = re.search(rf"^{re.escape(str_name)}\(\) \{{.*?^\}}$", str_src,
                      re.MULTILINE | re.DOTALL)
    assert match, f"找不到 {str_name} 函数定义"
    return match.group(0)


def _resolve_build_dir(str_value: str, str_fake_root: str = "/repo/root") -> str:
    """用脚本自带的 resolve_build_dir 解析 str_value。"""
    if shutil.which("bash") is None:
        pytest.skip("缺少 bash，无法验证 shell 路径语义")
    str_harness = "\n".join([
        "set -uo pipefail",
        f"k_repo_root={shlex.quote(str_fake_root)}",
        _function_block("resolve_build_dir"),
        'printf "%s\\n" "$(resolve_build_dir "$1")"',
    ])
    result = subprocess.run(["bash", "-c", str_harness, "bash", str_value],
                            check=True, capture_output=True, text=True)
    return result.stdout.strip()


@pytest.mark.parametrize(("str_value", "str_expected"), [
    # 默认/相对：只拼仓库根，不做词法归一化。
    ("build", "/repo/root/build"),
    ("build-grpc", "/repo/root/build-grpc"),
    ("build-fp", "/repo/root/build-fp"),
    ("my build", "/repo/root/my build"),
    # 绝对：原样保留；..、尾随 / 与空格交由 OS 解析，不提前收窄。
    ("/tmp/opencode/p0-p4-build", "/tmp/opencode/p0-p4-build"),
    ("/tmp/opencode/p0-p4-build/", "/tmp/opencode/p0-p4-build/"),
    ("/tmp/opencode/build-link/../p0-p4-build", "/tmp/opencode/build-link/../p0-p4-build"),
    ("/tmp/opencode/p0 p4-build", "/tmp/opencode/p0 p4-build"),
])
def test_build_dir_path_semantics(str_value: str, str_expected: str) -> None:
    """绝对路径不得再拼仓库根；相对路径拼仓库根；其余原样保留。"""
    assert _resolve_build_dir(str_value) == str_expected


def test_build_dir_assignments_use_resolver() -> None:
    """三个目录都必须经 resolve_build_dir 解析，默认值保持不变。"""
    str_src = k_path_script.read_text(encoding="utf-8")
    v_cases = (
        ("str_build_dir", "SP_CI_BUILD_DIR", "build"),
        ("str_grpc_build_dir", "SP_CI_GRPC_BUILD_DIR", "build-grpc"),
        ("str_fp_build_dir", "SP_CI_FP_BUILD_DIR", "build-fp"),
    )
    for str_var, str_env, str_default in v_cases:
        str_expected = (
            f'{str_var}="$(resolve_build_dir "${{{str_env}:-{str_default}}}")"')
        assert str_expected in str_src, f"{str_var} 未经 resolve_build_dir 解析"


def test_no_use_site_prepends_repo_root() -> None:
    """使用点不得再拼 $k_repo_root/，否则绝对路径语义会再次被破坏。"""
    str_src = k_path_script.read_text(encoding="utf-8")
    for str_var in ("str_build_dir", "str_grpc_build_dir", "str_fp_build_dir"):
        assert f'"$k_repo_root/${str_var}' not in str_src, (
            f"仍有 \"$k_repo_root/${str_var}\" 使用点；绝对路径会被错误拼接")


# —— Web 构建输出目录 ——
# 回归：本地验证曾直接 `npm run build`，把受版本控制的 web/dist 覆盖掉。构建必须
# 保留 npm 脚本里的 tsc -b，并把 Vite 产物写到运行目录下的唯一子目录。


def test_web_build_writes_under_resolved_run_dir() -> None:
    """Web 产物落在运行目录唯一子目录；运行目录先绝对化，且不启用空目录选项。"""
    str_src = k_path_script.read_text(encoding="utf-8")
    assert 'str_web_dist="$(mktemp -d "$str_run_dir/web-dist.XXXXXX")"' in str_src
    # 相对 SP_CI_RUN_DIR 必须在 cd web/ 之前按仓库根绝对化。
    assert 'str_run_dir="$k_repo_root/$str_run_dir"' in str_src
    assert (str_src.index('str_run_dir="$k_repo_root/$str_run_dir"')
            < str_src.index("str_web_dist="))

    match = re.search(r"^step_web_build\(\) \{.*?^\}$", str_src,
                      re.MULTILINE | re.DOTALL)
    assert match, "找不到 step_web_build 函数定义"
    str_block = match.group(0)
    assert 'npm run build -- --outDir "$str_web_dist"' in str_block, (
        "Web 构建未使用 npm 脚本并把产物指向运行目录")
    assert "--emptyOutDir" not in str_block, (
        "不应对运行目录输出启用 --emptyOutDir")


def test_make_release_propagates_grpc_prefix_to_admin_ld_path() -> None:
    """发布脚本必须把 SP_GRPC_PREFIX 与 SP_LD_LIBRARY_PATH 传入 SP_ADMIN_LD_LIBRARY_PATH。"""
    if shutil.which("bash") is None:
        pytest.skip("缺少 bash，无法验证发布脚本路径构造")
    path_release = k_repo_root / "scripts" / "make-release.sh"
    str_src = path_release.read_text(encoding="utf-8")
    match = re.search(r"^build_admin_ld_library_path\(\) \{.*?^\}", str_src,
                      re.MULTILINE | re.DOTALL)
    assert match, "make-release.sh 缺少 build_admin_ld_library_path 函数"
    assert 'SP_ADMIN_LD_LIBRARY_PATH="$(build_admin_ld_library_path)"' in str_src
    str_harness = "\n".join([
        "set -uo pipefail",
        match.group(0),
        'SP_GRPC_PREFIX=/opt/custom-grpc SP_LD_LIBRARY_PATH=/opt/extra-lib SP_ADMIN_LD_LIBRARY_PATH="" build_admin_ld_library_path',
        'SP_GRPC_PREFIX=/opt/custom-grpc SP_LD_LIBRARY_PATH="" SP_ADMIN_LD_LIBRARY_PATH="" build_admin_ld_library_path',
    ])
    res = subprocess.run(["bash", "-c", str_harness], check=True, capture_output=True, text=True)
    v_lines = [line.strip() for line in res.stdout.strip().splitlines()]
    assert v_lines == [
        "/opt/extra-lib:/opt/custom-grpc/lib:/opt/custom-grpc/lib64",
        "/opt/custom-grpc/lib:/opt/custom-grpc/lib64",
    ], v_lines
