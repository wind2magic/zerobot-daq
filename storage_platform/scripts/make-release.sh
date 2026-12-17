#!/usr/bin/env bash
# 发布构建（独立基线）：从**指定 commit** 导出发布源码基线到独立临时目录，在**独立构建
# 目录**构建后端与 Web，逐项断言多节点原型能力实际启用，再于临时输出目录组装完整包并
# 校验，最后发布到目标目录。产物对应验收版本，可直接用于验收（docs/release-acceptance.md）。
#
# 用法：
#   scripts/make-release.sh [选项] [版本号]
#     --commit <rev>        源码基线 commit（默认 HEAD）
#     --release-type <t>    stable（默认）| prototype
#     --force               允许覆盖已存在的同名发布目录（默认拒绝）
#     -h | --help           显示帮助
#   省略版本号时取 `git describe --tags --always --dirty`（无 tag 时回落短 commit）。
#
# 工具链/依赖前缀通过环境变量传入（不硬编码任何用户家目录）：
#   SP_GRPC_PREFIX        gRPC/Protobuf 预构建前缀；自动注入 PATH(lib/pkgconfig, bin)、
#                         PKG_CONFIG_PATH、CMAKE_PREFIX_PATH、LD_LIBRARY_PATH。
#   SP_PKG_CONFIG_PATH    追加到 PKG_CONFIG_PATH（如 RocksDB 的 lib/pkgconfig）。
#   SP_CMAKE_PREFIX_PATH  追加到 CMAKE_PREFIX_PATH（如 libargon2 前缀）。
#   SP_LD_LIBRARY_PATH    追加到 LD_LIBRARY_PATH。
#   SP_RELEASE_ALLOW_DIRTY=1  脏工作区的显式逃生口（会告警；产物非可复现稳定基线）。
#   SP_RELEASE_OUT_DIR    发布输出根目录（默认 <repo>/dist-release）。
#   SP_RELEASE_WORK_DIR   独立构建/基线/临时包目录的父目录（默认 TMPDIR）；脚本在其中
#                         创建本次独占子目录，退出时只清理该子目录。
#   SP_RELEASE_KEEP_WORK=1 保留本次工作子目录用于排查（默认清理）。
#
# 退出码：2 用法/参数错误；3 脏工作区（稳定发布）；4 同名目录已存在（未 --force）；
#         5 能力断言失败（gRPC RPC / Argon2 登录 / failpoints 关闭 任一不满足）；
#         6 构建或打包步骤失败。
set -euo pipefail

# —— 仓库根目录（脚本位于 scripts/ 下）——
str_repo_root="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"

str_usage() {
  sed -n '2,27p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'
}

# —— 参数解析 ——
str_version=""
str_commit="HEAD"
str_release_type="stable"
b_force=0
while [[ $# -gt 0 ]]; do
  case "$1" in
    --commit)      [[ $# -ge 2 ]] || { echo "错误：--commit 缺少参数。" >&2; exit 2; }; str_commit="$2"; shift 2 ;;
    --release-type) [[ $# -ge 2 ]] || { echo "错误：--release-type 缺少参数。" >&2; exit 2; }; str_release_type="$2"; shift 2 ;;
    --force)       b_force=1; shift ;;
    -h|--help)     str_usage; exit 0 ;;
    --)            shift; break ;;
    -*)            echo "错误：未知选项 '$1'。" >&2; str_usage >&2; exit 2 ;;
    *)             if [[ -z "$str_version" ]]; then str_version="$1"; shift; else echo "错误：多余的参数 '$1'。" >&2; exit 2; fi ;;
  esac
done

case "$str_release_type" in
  stable|prototype) ;;
  *) echo "错误：--release-type 只能是 stable 或 prototype（收到 '$str_release_type'）。" >&2; exit 2 ;;
esac

cd "$str_repo_root"

command -v git >/dev/null 2>&1 && git rev-parse --git-dir >/dev/null 2>&1 \
  || { echo "错误：当前目录不是 git 仓库，无法导出源码基线。" >&2; exit 2; }

# —— 版本号：参数优先，否则 git describe ——
if [[ -z "$str_version" ]]; then
  str_version="$(git describe --tags --always --dirty 2>/dev/null || git rev-parse --short HEAD)"
fi
# 版本号会拼进路径：只允许安全字符，禁止目录穿越/空值。
if [[ -z "$str_version" || ! "$str_version" =~ ^[0-9A-Za-z][0-9A-Za-z._+-]*$ ]]; then
  echo "错误：非法版本号 '$str_version'（须以字母/数字开头，仅含 [A-Za-z0-9._+-]，不得含 '/' 或 '..'）。" >&2
  exit 2
fi

# —— 源码 commit 解析 ——
if ! str_commit_full="$(git rev-parse --verify --quiet "${str_commit}^{commit}")"; then
  echo "错误：无法解析源码 commit '$str_commit'。" >&2
  exit 2
fi

# —— 工作区洁净度：稳定发布拒绝脏工作区（保留显式逃生口并告警）——
str_dirty="yes"
if [[ -z "$(git status --porcelain)" ]]; then str_dirty="no"; fi
if [[ "$str_dirty" == "yes" ]]; then
  if [[ "$str_release_type" == "prototype" || "${SP_RELEASE_ALLOW_DIRTY:-0}" == "1" ]]; then
    echo "警告：工作区存在未提交改动；本次允许继续（type=$str_release_type"
    [[ "${SP_RELEASE_ALLOW_DIRTY:-0}" == "1" ]] && echo -n "，SP_RELEASE_ALLOW_DIRTY=1"
    echo "）。产物基线为 commit ${str_commit_full}，不含未提交改动，非可复现稳定基线。" >&2
  else
    echo "错误：工作区存在未提交改动，不能作为稳定发布基线。" >&2
    echo "      请提交或 stash 后重试；确需临时基线可设 SP_RELEASE_ALLOW_DIRTY=1（告警后放行）" >&2
    echo "      或 --release-type prototype。" >&2
    exit 3
  fi
fi

# —— 输出目录：默认拒绝覆盖同名版本；--force 也只是标记，旧包保留到新包校验通过 ——
str_out_root="${SP_RELEASE_OUT_DIR:-$str_repo_root/dist-release}"
str_out_dir="$str_out_root/$str_version"
if [[ ( -e "$str_out_dir" || -L "$str_out_dir" ) && "$b_force" -eq 0 ]]; then
  echo "错误：发布目录已存在：$str_out_dir" >&2
  echo "      同名版本默认拒绝覆盖；确认无误后用 --force 覆盖。" >&2
  exit 4
fi
[[ -e "$str_out_dir" || -L "$str_out_dir" ]] \
  && echo "提示：--force 将在新包校验通过后替换 $str_out_dir"

# —— 工作目录：SP_RELEASE_WORK_DIR 是**父目录**，本作业在其中创建独占子目录 ——
str_work_parent="${SP_RELEASE_WORK_DIR:-${TMPDIR:-/tmp}}"

# --force 会把旧发布目录移到恢复副本后删除；若工作父目录等于/位于该发布目录内，
# 本次构建现场会被当作旧包一起递归删掉。必须在任何 mkdir/mktemp/构建之前拒绝。
# 用 realpath -m 统一符号链接别名与 ..，它不会创建路径，失败按参数错误处理。
str_work_parent_real="$(realpath -m -- "$str_work_parent" 2>/dev/null)" || {
  echo "错误：无法规范化工作父目录：$str_work_parent" >&2; exit 2; }
str_out_dir_real="$(realpath -m -- "$str_out_dir" 2>/dev/null)" || {
  echo "错误：无法规范化发布目录：$str_out_dir" >&2; exit 2; }
if [[ "$str_work_parent_real" == "$str_out_dir_real" ]]; then
  echo "错误：SP_RELEASE_WORK_DIR 不能等于最终发布目录 $str_out_dir。" >&2
  echo "      请改用发布目录之外的上级或兄弟目录作为工作父目录。" >&2
  exit 2
fi
case "$str_work_parent_real/" in
  "$str_out_dir_real"/*)
    echo "错误：SP_RELEASE_WORK_DIR 不能位于最终发布目录 $str_out_dir 内。" >&2
    echo "      --force 切换旧包时会连同工作目录一起移走/删除；请改用发布目录之外的上级或兄弟目录。" >&2
    exit 2
    ;;
esac

mkdir -p "$str_work_parent"
str_work_dir="$(mktemp -d "$str_work_parent/sp-release-XXXXXX")"
str_base_dir="$str_work_dir/src"          # 发布源码基线（git archive 导出）
str_cmake_dir="$str_work_dir/build"       # 后端独立构建目录
str_stage_dir="$str_work_dir/stage/$str_version"  # 临时发布包
str_publish_tmp=""                        # 输出根下的同文件系统暂存目录
str_publish_keep=0                        # 最终 rename 失败时保留新包现场
str_swap_backup=""                        # 旧发布包的恢复副本

cleanup() {
  local nStatus=$?
  trap - EXIT
  if [[ "${SP_RELEASE_KEEP_WORK:-0}" == "1" ]]; then
    echo "提示：SP_RELEASE_KEEP_WORK=1，保留工作目录 $str_work_dir" >&2
  else
    rm -rf "$str_work_dir"
  fi
  if [[ -n "$str_publish_tmp" && -d "$str_publish_tmp" ]]; then
    if [[ "$str_publish_keep" == "1" ]]; then
      echo "提示：保留未发布的校验包 $str_publish_tmp（可手工恢复/重试）" >&2
    else
      rm -rf "$str_publish_tmp"
    fi
  fi
  if [[ -n "$str_swap_backup" && -d "$str_swap_backup" ]]; then
    # 只有成功切换后才会清空该变量；走到这里说明旧包仍是唯一恢复副本，绝不能删。
    echo "提示：旧发布包恢复副本保留在 $str_swap_backup" >&2
  fi
  exit "$nStatus"
}
trap cleanup EXIT

echo "== 发布构建 =="
echo "  版本号:    $str_version"
echo "  发布类型:  $str_release_type"
echo "  源码 commit: $str_commit_full"
echo "  工作目录:  $str_work_dir"

# —— 工具链前缀注入（不硬编码家目录）——
if [[ -n "${SP_GRPC_PREFIX:-}" ]]; then
  export PATH="$SP_GRPC_PREFIX/bin:${PATH}"
  export PKG_CONFIG_PATH="$SP_GRPC_PREFIX/lib/pkgconfig:$SP_GRPC_PREFIX/lib64/pkgconfig:${PKG_CONFIG_PATH:-}"
  export CMAKE_PREFIX_PATH="$SP_GRPC_PREFIX:${CMAKE_PREFIX_PATH:-}"
  export LD_LIBRARY_PATH="$SP_GRPC_PREFIX/lib:$SP_GRPC_PREFIX/lib64:${LD_LIBRARY_PATH:-}"
fi
[[ -n "${SP_PKG_CONFIG_PATH:-}" ]] && export PKG_CONFIG_PATH="$SP_PKG_CONFIG_PATH:${PKG_CONFIG_PATH:-}"
[[ -n "${SP_CMAKE_PREFIX_PATH:-}" ]] && export CMAKE_PREFIX_PATH="$SP_CMAKE_PREFIX_PATH:${CMAKE_PREFIX_PATH:-}"
[[ -n "${SP_LD_LIBRARY_PATH:-}" ]] && export LD_LIBRARY_PATH="$SP_LD_LIBRARY_PATH:${LD_LIBRARY_PATH:-}"

# —— 1. 导出发布源码基线到独立目录 ——
echo "-- 导出源码基线 -> $str_base_dir"
mkdir -p "$str_base_dir"
if ! git archive --format=tar "$str_commit_full" | tar -x -C "$str_base_dir"; then
  echo "错误：从 commit $str_commit_full 导出源码基线失败。" >&2
  exit 6
fi

# —— 2. 独立构建后端 ——
echo "-- 配置后端（独立构建目录 $str_cmake_dir）"
cmake -S "$str_base_dir" -B "$str_cmake_dir" -DCMAKE_BUILD_TYPE=Release \
  > "$str_work_dir/configure.log" 2>&1 || {
    echo "错误：CMake 配置失败。日志尾部：" >&2
    tail -30 "$str_work_dir/configure.log" >&2
    echo "      若因缺少 gRPC/Protobuf，请设置 SP_GRPC_PREFIX；缺少 Argon2 用 SP_CMAKE_PREFIX_PATH；" >&2
    echo "      RocksDB 用 SP_PKG_CONFIG_PATH 指向其 lib/pkgconfig。" >&2
    exit 6
  }

echo "-- 断言多节点原型能力实际启用"
str_cache="$str_cmake_dir/CMakeCache.txt"
[[ -f "$str_cache" ]] || { echo "错误：未生成 CMakeCache.txt，无法确认构建能力。" >&2; exit 5; }
# 解析缓存项；未找到返回空。
str_cache_val() { grep -E "^$1:" "$str_cache" 2>/dev/null | head -1 | cut -d= -f2- || true; }
b_caps_ok=1
# (a) failpoints 必须关闭
str_failpoints="$(str_cache_val SP_ENABLE_FAILPOINTS)"
if [[ "$str_failpoints" == "OFF" || ( -z "$str_failpoints" && -z "$(grep -E '^SP_ENABLE_FAILPOINTS' "$str_cache")" ) ]]; then
  echo "  ok  SP_ENABLE_FAILPOINTS=$([[ -z "$str_failpoints" ]] && echo 'OFF(缺省)' || echo "$str_failpoints")"
else
  echo "FAIL  SP_ENABLE_FAILPOINTS=$str_failpoints（生产发布必须 OFF）" >&2; b_caps_ok=0
fi
# (b) Argon2：库与头文件都必须解析为真实路径
str_argon2="$(str_cache_val SP_ARGON2_LIBRARY)"
str_argon2_hdr="$(str_cache_val SP_ARGON2_HEADER)"
if [[ -n "$str_argon2" && "$str_argon2" != *NOTFOUND* && -n "$str_argon2_hdr" && "$str_argon2_hdr" != *NOTFOUND* ]]; then
  echo "  ok  账号登录启用（Argon2: $str_argon2）"
else
  echo "FAIL  未找到 Argon2（SP_ARGON2_LIBRARY='${str_argon2:-<空>}'）；账号登录将被禁用，多节点原型要求启用。" >&2
  b_caps_ok=0
fi
# (c) 节点间 RPC：gRPC 判定 + protoc/plugin 必须为真实路径
str_grpcpp_found="$(str_cache_val GRPCPP_FOUND)"
str_protoc="$(str_cache_val SP_PROTOC)"
str_grpc_plugin="$(str_cache_val SP_GRPC_CPP_PLUGIN)"
if [[ "$str_grpcpp_found" == "1" && -n "$str_protoc" && "$str_protoc" != *NOTFOUND* \
      && -n "$str_grpc_plugin" && "$str_grpc_plugin" != *NOTFOUND* ]]; then
  echo "  ok  节点间 RPC 启用（grpc++ $(str_cache_val GRPCPP_VERSION)，protoc=$str_protoc）"
else
  echo "FAIL  节点间 RPC 未启用（GRPCPP_FOUND='${str_grpcpp_found:-<空>}'，protoc='${str_protoc:-<空>}'）。" >&2
  b_caps_ok=0
fi
# 交叉确认 configure 输出（能力无法确认即失败，不能只写进 MANIFEST）。
grep -q "节点 RPC: 启用" "$str_work_dir/configure.log" || {
  echo "FAIL  configure 输出未确认「节点 RPC: 启用」。" >&2; b_caps_ok=0; }
grep -qE "^-- Argon2: /" "$str_work_dir/configure.log" || {
  echo "FAIL  configure 输出未确认 Argon2 已找到。" >&2; b_caps_ok=0; }
[[ "$b_caps_ok" -eq 1 ]] || {
  echo "错误：多节点原型能力断言失败，拒绝产出发布包。" >&2
  exit 5
}

echo "-- 构建后端 storage-server"
if ! cmake --build "$str_cmake_dir" --target storage-server -j > "$str_work_dir/build.log" 2>&1; then
  echo "错误：后端构建失败。日志尾部：" >&2
  tail -30 "$str_work_dir/build.log" >&2
  exit 6
fi
str_server_bin="$str_cmake_dir/storage-server"
[[ -x "$str_server_bin" ]] || { echo "错误：构建结束但未找到 storage-server。" >&2; exit 6; }

# —— 3. 构建 Web（多节点原型必需项，缺失即失败）——
str_web_src="$str_base_dir/web"
[[ -f "$str_web_src/package.json" ]] || { echo "错误：源码基线缺少 web/package.json。" >&2; exit 6; }
echo "-- 构建 Web（$str_web_src）"
( cd "$str_web_src" \
  && if [[ -f package-lock.json ]]; then npm ci; else npm install; fi \
  && npm run build ) > "$str_work_dir/web-build.log" 2>&1 || {
    echo "错误：Web 构建失败（原型必需）。日志尾部：" >&2
    tail -30 "$str_work_dir/web-build.log" >&2
    exit 6
  }
str_web_dist="$str_web_src/dist"
[[ -d "$str_web_dist" && -n "$(ls -A "$str_web_dist" 2>/dev/null)" ]] || {
  echo "错误：Web 构建未产出 web/dist（原型必需）。" >&2; exit 6; }

# —— 3.5 测试门禁：全绿才允许组装发布包（docs/release-acceptance.md 要求）——
echo "-- 测试门禁"
if ! cmake --build "$str_cmake_dir" --target storage-unit -j > "$str_work_dir/build-unit.log" 2>&1; then
  echo "错误：storage-unit 构建失败。日志尾部：" >&2
  tail -30 "$str_work_dir/build-unit.log" >&2
  exit 6
fi

# ctest 注册了多个测试可执行文件：少建任何一个都会让 ctest 报「Not Run」并使门禁失败。
# 引擎单测已按域拆成多个目标（P0-6），逐个列举容易漏项，这里统一构建全部目标；
# storage-server / storage-unit 已在上一步构建过，属于增量空跑。
if ! cmake --build "$str_cmake_dir" -j > "$str_work_dir/build-tests.log" 2>&1; then
  echo "错误：测试目标构建失败。日志尾部：" >&2
  tail -30 "$str_work_dir/build-tests.log" >&2
  exit 6
fi
if ! SP_ENGINE_UNIT_ROOT="$str_cmake_dir/engine-unit" \
     ctest --test-dir "$str_cmake_dir" --output-on-failure; then
  echo "错误：ctest 失败，中止发布。" >&2
  exit 6
fi
# sp-admin 会剥离引导子进程的 LD_*：非系统前缀（如 ~/opt/sp-grpc）构建时必须用固定变量名显式
# 给出库路径，否则 sp-admin 相关用例会因 dynamic loader 找不到 libupb_wire_lib.so 而失败。
# 同时 sp-admin 按 --server-bin > SP_SERVER_BIN > 仓库 build/ 解析二进制，而**导出基线里没有
# build/**，必须显式给出，否则所有 sp-admin 用例都报「未找到 storage-server 二进制」。
# 注意：这些变量要在 if 之外 export——把赋值写在命令续行里再跟注释，会让该赋值失效。
build_admin_ld_library_path() {
  local str_admin_ld="${SP_ADMIN_LD_LIBRARY_PATH:-}"
  if [[ -n "${SP_GRPC_PREFIX:-}" ]]; then
    str_admin_ld="$SP_GRPC_PREFIX/lib:$SP_GRPC_PREFIX/lib64${str_admin_ld:+:$str_admin_ld}"
  fi
  if [[ -n "${SP_LD_LIBRARY_PATH:-}" ]]; then
    str_admin_ld="$SP_LD_LIBRARY_PATH${str_admin_ld:+:$str_admin_ld}"
  fi
  printf '%s\n' "$str_admin_ld"
}
export SP_ADMIN_LD_LIBRARY_PATH="$(build_admin_ld_library_path)"
export SP_SERVER_BIN="$str_server_bin"
# 用例可以并行跑：轻量文件按 8 组并行、负载敏感的集群/成员变更用例仍串行，最后把分片
# junit 合并交跳过预算检查器（scripts/fast_pytest.sh 负责这套编排）。实测 656 用例 222 秒，
# 串行是 728 秒。设 SP_RELEASE_SERIAL_TESTS=1 可退回全串行（排查顺序相关问题时用）。
if [ ${SP_RELEASE_SERIAL_TESTS:-0} = "1" ]; then
  if ! ( cd "$str_base_dir" && \
         SP_TEST_SERVER_BIN="$str_server_bin" SP_REQUIRE_SERVER_BIN=1 \
         python3 -m pytest python/tests/ worker/tests/ -q \
           --ignore=python/tests/test_failpoints.py ); then
    echo "错误：pytest 失败，中止发布。" >&2
    exit 6
  fi
else
  if ! ( cd "$str_base_dir" && \
         SP_TEST_SERVER_BIN="$str_server_bin" SP_REQUIRE_SERVER_BIN=1 \
         scripts/fast_pytest.sh ); then
    echo "错误：pytest 失败，中止发布。" >&2
    exit 6
  fi
  # 跳过预算：并行分片合并后的单份 junit 必须与基线自洽（未登记的新跳过会让 CI 变红）。
  if ! ( cd "$str_base_dir" && \
         python3 scripts/check_pytest_skips.py /tmp/sp-fast-pytest/merged.xml \
           python/tests/skip_baseline.txt ); then
    echo "错误：跳过预算检查失败（新增/过期的 skip 需登记或修复），中止发布。" >&2
    exit 6
  fi
fi
if ! ( cd "$str_web_src" && npm test ); then
  echo "错误：Web 契约测试失败，中止发布。" >&2
  exit 6
fi
echo "-- 测试门禁通过"

# —— 4. 组装临时发布包 ——
echo "-- 组装临时发布包 -> $str_stage_dir"
mkdir -p "$str_stage_dir"
cp -p "$str_server_bin" "$str_stage_dir/storage-server"
cp -rp "$str_web_dist" "$str_stage_dir/web-dist"

# Python SDK / 统一 CLI / 运维 CLI 与 Worker 交付物：deploy/README.md 要求试用方
# `pip install -e python -e worker`，只给二进制会让 Worker、sp 与 sp-admin 无法部署。
for str_f in python/sp_client python/sp_admin python/sp_cli \
             worker/sp_worker worker/qc \
             pyproject.toml worker/pyproject.toml; do
  [[ -e "$str_base_dir/$str_f" ]] || {
    echo "错误：源码基线缺少交付物 $str_f。" >&2; exit 6; }
done
mkdir -p "$str_stage_dir/python" "$str_stage_dir/worker"
cp -rp "$str_base_dir/python/sp_client" "$str_base_dir/python/sp_admin" \
       "$str_base_dir/python/sp_cli" "$str_stage_dir/python/"
cp -p "$str_base_dir/pyproject.toml" "$str_stage_dir/python/pyproject.toml"
# 包内布局是 python/sp_client（而非仓库根的 python/sp_client），where 必须改为 "."。
sed -i 's/where = \["python"\]/where = ["."]/' "$str_stage_dir/python/pyproject.toml"
cp -rp "$str_base_dir/worker/sp_worker" "$str_base_dir/worker/qc" "$str_stage_dir/worker/"
cp -p "$str_base_dir/worker/pyproject.toml" "$str_stage_dir/worker/pyproject.toml"

# 轻量打包冒烟：确认 stage 内统一 CLI 的包布局与入口树可构建。只读本地模块，
# 不联网、不启动服务，也不写 __pycache__ 污染待校验的发布文件。
if ! PYTHONDONTWRITEBYTECODE=1 PYTHONPATH="$str_stage_dir/python" \
     python3 -m sp_cli --help > /dev/null 2>&1; then
  echo "错误：临时发布包中的 sp_cli 无法导入或构建统一 CLI。" >&2; exit 6
fi

# 权威契约文档（缺失即失败）。
for str_f in proto/engine.proto docs/api.md docs/cli.md; do
  [[ -f "$str_base_dir/$str_f" ]] || { echo "错误：源码基线缺少契约文件 $str_f。" >&2; exit 6; }
  mkdir -p "$str_stage_dir/$(dirname "$str_f")"
  cp -p "$str_base_dir/$str_f" "$str_stage_dir/$str_f"
done

# 验收文档（缺失即失败）。优先取源码基线；若基线未包含（例如本文档尚未提交），
# 退回工作区副本并告警——验收文档是发布内容而非构建产物，但仍应尽快纳入冻结基线。
mkdir -p "$str_stage_dir/docs"
if [[ -f "$str_base_dir/docs/release-acceptance.md" ]]; then
  cp -p "$str_base_dir/docs/release-acceptance.md" "$str_stage_dir/docs/release-acceptance.md"
elif [[ -f "$str_repo_root/docs/release-acceptance.md" ]]; then
  echo "警告：源码基线 $str_commit_full 未包含 docs/release-acceptance.md，改用工作区副本（请尽快纳入基线）。" >&2
  cp -p "$str_repo_root/docs/release-acceptance.md" "$str_stage_dir/docs/release-acceptance.md"
else
  echo "错误：未找到 docs/release-acceptance.md（基线与工作区均缺失）。" >&2; exit 6
fi

# 部署样例（deploy/ 下的样例文件；缺失即失败）。
[[ -d "$str_base_dir/deploy" ]] || { echo "错误：源码基线缺少 deploy/。" >&2; exit 6; }
mkdir -p "$str_stage_dir/deploy"
cp -rp "$str_base_dir/deploy/." "$str_stage_dir/deploy/"

# —— 5. 记录工具链 / 架构 / 依赖 / 构建结果 ——
str_ver_first_line() { "$@" 2>/dev/null | head -1 || echo "<不可用>"; }
str_gcc_ver="$(str_ver_first_line gcc --version)"
str_cmake_ver="$(str_ver_first_line cmake --version)"
str_node_ver="$(str_ver_first_line node --version)"
str_npm_ver="$(str_ver_first_line npm --version)"
str_arch="$(uname -m)"
str_gcc_target="$(gcc -dumpmachine 2>/dev/null || echo "<不可用>")"
str_grpc_ver="$(str_cache_val GRPCPP_VERSION)"; [[ -n "$str_grpc_ver" ]] || str_grpc_ver="<未启用>"
str_icu_ver="$(sed -n 's/^-- ICU: //p' "$str_work_dir/configure.log" 2>/dev/null | head -1 || true)"
[[ -n "$str_icu_ver" ]] || str_icu_ver="<未记录>"
str_rocksdb_ver="$(PKG_CONFIG_PATH="${PKG_CONFIG_PATH:-}" pkg-config --modversion rocksdb 2>/dev/null || echo '<未记录>')"
str_openssl_ver="$(sed -nE 's/.*\[v([0-9][0-9.]*).*/\1/p' <<<"$(str_cache_val FIND_PACKAGE_MESSAGE_DETAILS_OpenSSL)" | head -1 || true)"
[[ -n "$str_openssl_ver" ]] || str_openssl_ver="<未记录>"

# —— 6. MANIFEST.txt ——
{
  echo "storage-platform 发布包"
  echo "版本:        $str_version"
  echo "发布类型:    $str_release_type"
  echo "打包时间:    $(date -u '+%Y-%m-%dT%H:%M:%SZ')"
  echo "源码 commit: $str_commit_full"
  echo "工作区:      $([[ "$str_dirty" == "yes" ]] && echo '脏（含未提交改动，非稳定基线）' || echo '干净')"
  echo
  echo "== 工具链 =="
  echo "gcc:     $str_gcc_ver"
  echo "cmake:   $str_cmake_ver"
  echo "node:    $str_node_ver"
  echo "npm:     $str_npm_ver"
  echo "编译目标: $str_gcc_target"
  echo "架构:    $str_arch"
  echo
  echo "== 多节点原型能力（构建期断言，全部满足才产出本包）=="
  echo "节点间 RPC:            启用（grpc++ $str_grpc_ver）"
  echo "账号登录（Argon2）:     启用（$str_argon2）"
  echo "SP_ENABLE_FAILPOINTS:  OFF"
  echo
  echo "== 依赖版本 =="
  echo "OpenSSL:  $str_openssl_ver"
  echo "ICU:      $str_icu_ver"
  echo "RocksDB:  $str_rocksdb_ver"
  echo "gRPC/Protobuf: $str_grpc_ver（protoc: $str_protoc）"
  echo
  echo "== 内容 =="
  echo "- storage-server              服务端二进制"
  echo "- web-dist/                   前端静态产物"
  echo "- proto/engine.proto          节点间 gRPC 契约"
  echo "- docs/api.md                 HTTP API 契约"
  echo "- docs/release-acceptance.md  验收与发布判定"
  echo "- deploy/                     部署样例（systemd/env/prometheus/nginx）"
  echo "- SHA256SUMS                  各文件 sha256 校验和（不含自身）"
  echo
  echo "== 校验 =="
  echo "在解包目录内执行：sha256sum -c SHA256SUMS"
} > "$str_stage_dir/MANIFEST.txt"

# —— 7. SHA256SUMS（覆盖 Manifest 及其他全部发布文件；摘要自身除外）——
(
  cd "$str_stage_dir"
  find . -type f ! -name SHA256SUMS -print0 | sort -z | xargs -0 sha256sum > SHA256SUMS
)

# —— 8. 先在临时包内校验，再复制到输出根下的同文件系统兄弟目录复验 ——
echo "-- 校验临时包（sha256sum -c）"
( cd "$str_stage_dir" && sha256sum -c SHA256SUMS >/dev/null ) || {
  echo "错误：临时发布包校验失败，拒绝发布。" >&2; exit 6; }

mkdir -p "$str_out_root"
# 工作目录可能位于 /tmp 等另一文件系统；最终 rename 必须与输出目录同盘才有原子性。
str_publish_tmp="$(mktemp -d "$str_out_root/.${str_version}.publish-XXXXXX")"
cp -a "$str_stage_dir"/. "$str_publish_tmp"/
echo "-- 校验输出文件系统上的发布包（sha256sum -c）"
( cd "$str_publish_tmp" && sha256sum -c SHA256SUMS >/dev/null ) || {
  echo "错误：输出目录中的发布包复验失败，拒绝发布。" >&2; exit 6; }

# 串行化“检查目标 → 移开旧包 → 安装新包 → 失败则回滚”的切换窗口。
# 锁文件常驻在输出根，不删除（删除会让等待者与新建同名锁的进程同时持锁）。
str_release_lock="$str_out_root/.${str_version}.release.lock"
exec {n_release_lock_fd}>"$str_release_lock"
flock -x "$n_release_lock_fd"

if [[ ( -e "$str_out_dir" || -L "$str_out_dir" ) && "$b_force" -eq 0 ]]; then
  echo "错误：发布目标在组装期间被占用：$str_out_dir" >&2; exit 4
fi

if [[ -e "$str_out_dir" || -L "$str_out_dir" ]]; then
  # 只替换普通目录。符号链接/普通文件若继续执行，`mv` 的“目标是目录则移入其中”
  # 语义可能把新包放进竞争进程刚创建的目录里并成功返回；直接在切换前拒绝。
  if [[ -L "$str_out_dir" || ! -d "$str_out_dir" ]]; then
    echo "错误：已有发布目标不是普通目录（符号链接或非目录）：$str_out_dir；拒绝切换。" >&2
    str_publish_keep=1
    exit 6
  fi
  # 旧包先移到同文件系统恢复副本；新包 rename 成功后才删除副本。
  str_swap_backup="$(mktemp -d "$str_out_root/.${str_version}.previous-XXXXXX")"
  if ! mv -T "$str_out_dir" "$str_swap_backup/previous"; then
    echo "错误：无法移开旧发布包 $str_out_dir；新包保留在 $str_publish_tmp。" >&2
    str_publish_keep=1
    # 恢复副本仍是空目录，不能误导性地留在 cleanup 的“旧包恢复副本”提示里。
    rmdir "$str_swap_backup" 2>/dev/null || true
    str_swap_backup=""
    exit 6
  fi
  # 立即打印恢复副本位置：若进程随后被信号/断电中断，这是唯一可手工恢复的线索。
  echo "-- 旧发布包已移到恢复副本：$str_swap_backup/previous"
fi

# -T/--no-target-directory：目标若在竞争窗口里被建成目录，rename 必须失败，
# 绝不能把候选包“移进”该目录后返回成功（那样目标目录里仍是旧/空内容）。
if ! mv -T "$str_publish_tmp" "$str_out_dir"; then
  echo "错误：安装新发布包失败（$str_publish_tmp -> $str_out_dir）。" >&2
  str_publish_keep=1
  if [[ -n "$str_swap_backup" && -d "$str_swap_backup/previous" ]]; then
    if mv -T "$str_swap_backup/previous" "$str_out_dir"; then
      echo "已回滚旧发布包：$str_out_dir" >&2
      # 旧包已恢复，不再需要恢复副本；新包仍保留供排查。
      rm -rf "$str_swap_backup"
      str_swap_backup=""
    else
      echo "错误：旧发布包回滚失败，恢复副本保留在 $str_swap_backup/previous。" >&2
    fi
  fi
  exit 6
fi
str_publish_tmp=""

# 切换成功后删除旧包恢复副本；失败只告警，不影响已成功发布的新包。
if [[ -n "$str_swap_backup" ]]; then
  if rm -rf "$str_swap_backup"; then
    str_swap_backup=""
  else
    echo "警告：新包已发布，但无法删除旧包恢复副本 $str_swap_backup。" >&2
  fi
fi

echo "发布包已生成：$str_out_dir"
echo "  - storage-server / web-dist / proto / docs / deploy"
echo "  - MANIFEST.txt (commit $str_commit_full)"
echo "  - SHA256SUMS"
exit 0
