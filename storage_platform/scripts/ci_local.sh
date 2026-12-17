#!/usr/bin/env bash
# 本地按 .github/workflows/ci.yml 的 build-test 作业顺序跑一遍，并给出逐步 PASS/FAIL 汇总。
#
# 为什么需要它：release 验收里的 CI 真跑依赖 GitHub runner；本机没有 runner 时，至少要
# 能用同一条命令顺序暴露构建能力（节点 RPC + Argon2）、Web、C++、Python、故障注入与
# 集群验收的本地差异。它不是 CI 的替代品：runner 镜像、缓存、密钥与真实网络仍由 CI 提供
# （见 docs/acceptance-toolkit.md）。
#
# 用法：
#   scripts/ci_local.sh
#   SP_CI_SKIP_HEAVY=1 scripts/ci_local.sh        # 跳过最慢的几项，汇总表明确标 SKIP
#   SP_CI_PYTEST_MODE=serial scripts/ci_local.sh  # 与 CI 一样串行 pytest + skip 预算
#
# 环境变量：
#   SP_CI_SKIP_HEAVY=1       跳过独立 gRPC 构建门禁、ctest、故障注入构建/用例、管理标记
#                            冒烟与全部集群验收；跳过项标 SKIP，默认以退出码 3 返回 PARTIAL，
#                            设 SP_CI_PARTIAL_OK=1 才允许 0。
#   SP_CI_PYTEST_MODE        parallel（默认，scripts/run_pytest_parallel.sh）或 serial
#                            （与 CI 相同；会执行 scripts/check_pytest_skips.py）。
#   SP_CI_SKIP_BUILD=1       复用已有构建产物（仅当二进制已存在），构建步骤标 SKIP。
#   SP_CI_JOBS               并行度，默认 nproc。
#   SP_CI_BUILD_DIR          生产构建目录，默认 build；绝对路径原样使用，相对路径相对仓库根。
#   SP_CI_GRPC_BUILD_DIR     独立 gRPC 门禁构建目录，默认 build-grpc；路径规则同上。
#   SP_CI_FP_BUILD_DIR       故障注入构建目录，默认 build-fp；路径规则同上。
#   SP_CI_GRPC_PREFIX        gRPC/Protobuf 前缀，默认 $HOME/opt/sp-grpc；不存在时回落到系统包。
#   SP_CI_ARGON2_PREFIX      libargon2 前缀，默认 $HOME/opt/argon2；不存在时回落到系统库。
#   SP_CI_ROCKSDB_PREFIX     RocksDB 前缀；默认依次探测 $HOME/opt/rocksdb-8.9、$HOME/opt/rocksdb，
#                            否则用系统 pkg-config。
#   SP_CI_RUN_DIR            运行目录（日志、集群临时现场与 Web 构建输出），默认
#                            /tmp/sp-ci-local-XXXXXX；相对路径相对仓库根。
#   SP_CI_KEEP_RUN=1         保留集群/备份演练临时目录，便于复跑取证。
#
# 退出码：0 全部执行且通过；1 任一步骤 FAIL；2 用法/环境错误；3 有 SKIP（PARTIAL，默认）。
# 注意：本机没有 GitHub runner 的缓存、apt 依赖和服务；这里 PASS 不等于 CI 真跑通过。
set -uo pipefail

k_repo_root="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$k_repo_root" || exit 2

# —— 构建目录解析 ——
# 只区分绝对与相对：绝对路径原样保留（含 ..、符号链接与尾随 /，交由 OS 解析），
# 相对路径按仓库根拼接。不能一律拼 $k_repo_root，否则 SP_CI_BUILD_DIR=/tmp/x 会变成
# <repo>/tmp/x；也不做词法归一化，避免把 a/symlink/../x 收窄成与 OS 不同的路径。
resolve_build_dir() {
  local str_dir="$1"
  case "$str_dir" in
    /*) printf '%s\n' "$str_dir" ;;
    *) printf '%s\n' "$k_repo_root/$str_dir" ;;
  esac
}

str_build_dir="$(resolve_build_dir "${SP_CI_BUILD_DIR:-build}")"
str_grpc_build_dir="$(resolve_build_dir "${SP_CI_GRPC_BUILD_DIR:-build-grpc}")"
str_fp_build_dir="$(resolve_build_dir "${SP_CI_FP_BUILD_DIR:-build-fp}")"
str_grpc_prefix="${SP_CI_GRPC_PREFIX:-${HOME:-}/opt/sp-grpc}"
str_argon2_prefix="${SP_CI_ARGON2_PREFIX:-${HOME:-}/opt/argon2}"
str_rocksdb_prefix="${SP_CI_ROCKSDB_PREFIX:-}"
str_pytest_mode="${SP_CI_PYTEST_MODE:-parallel}"
n_jobs="${SP_CI_JOBS:-$(nproc 2>/dev/null || echo 4)}"
# 并行 pytest 与本机其它 worktree 同时构建时，12 路会把集群用例压出假 503；
# 默认上限 8，与 scripts/run_pytest_parallel.sh 的既有默认一致。
if [[ "$n_jobs" =~ ^[0-9]+$ ]] && [[ "$n_jobs" -gt 8 ]]; then n_jobs=8; fi
b_skip_heavy=0
b_skip_build=0
case "${SP_CI_SKIP_HEAVY:-0}" in
  1|true|TRUE|yes|YES|on|ON) b_skip_heavy=1 ;;
esac
case "${SP_CI_SKIP_BUILD:-0}" in
  1|true|TRUE|yes|YES|on|ON) b_skip_build=1 ;;
esac

case "$str_pytest_mode" in
  parallel|serial) ;;
  *) echo "错误：SP_CI_PYTEST_MODE 只能是 parallel 或 serial（收到 '$str_pytest_mode'）。" >&2; exit 2 ;;
esac
for str_cmd in cmake python3 ctest; do
  command -v "$str_cmd" >/dev/null 2>&1 || { echo "错误：缺少命令 $str_cmd。" >&2; exit 2; }
done
[[ -f "$k_repo_root/CMakeLists.txt" ]] || { echo "错误：找不到 CMakeLists.txt，脚本须放在仓库 scripts/ 下。" >&2; exit 2; }

# —— 运行目录与日志 ——
if [[ -n "${SP_CI_RUN_DIR:-}" ]]; then
  str_run_dir="$SP_CI_RUN_DIR"
  # 相对路径以脚本初始 cwd（仓库根）为基准。后续 step_web_build 会 cd web/，
  # 必须先把运行目录定成绝对路径，日志与 Web 输出才不会落到别处。
  case "$str_run_dir" in
    /*) ;;
    *) str_run_dir="$k_repo_root/$str_run_dir" ;;
  esac
  mkdir -p "$str_run_dir" || exit 2
else
  str_run_dir="$(mktemp -d /tmp/sp-ci-local-XXXXXX)" || exit 2
fi
str_log_dir="$str_run_dir/logs"
mkdir -p "$str_log_dir"
# Web 严格构建只写运行目录下的唯一空子目录；仓库内 web/dist 受版本控制，
# 本脚本绝不覆盖。子目录天然为空，Vite 无需 --emptyOutDir。
str_web_dist="$(mktemp -d "$str_run_dir/web-dist.XXXXXX")" || exit 2

v_step_names=()
v_step_status=()
v_step_notes=()
v_step_secs=()

record_step() {
  v_step_names+=("$1")
  v_step_status+=("$2")
  v_step_notes+=("$3")
  v_step_secs+=("$4")
}

tail_log() {
  local str_log="$1"
  [[ -f "$str_log" ]] || return 0
  echo "----- $str_log（末尾 25 行） -----" >&2
  tail -n 25 "$str_log" >&2 || true
}

# 运行一个步骤；命令的输出写日志，失败时打印末尾。环境变量由调用方经 env 传入。
run_step() {
  local str_name="$1" str_log="$2" str_note="$3"; shift 3
  local n_start n_rc n_dur
  n_start=$(date +%s)
  if ( "$@" ) >"$str_log" 2>&1; then n_rc=0; else n_rc=$?; fi
  n_dur=$(( $(date +%s) - n_start ))
  if [[ $n_rc -eq 0 ]]; then
    record_step "$str_name" PASS "${str_note:-exit=0}" "$n_dur"
  else
    record_step "$str_name" FAIL "exit=$n_rc" "$n_dur"
    tail_log "$str_log"
  fi
  return "$n_rc"
}

skip_step() {
  record_step "$1" SKIP "$2" 0
}

na_step() {
  record_step "$1" "N/A" "$2" 0
}

is_truthy() {
  case "${1:-0}" in
    1|true|TRUE|yes|YES|on|ON) return 0 ;;
    *) return 1 ;;
  esac
}

# —— 工具链前缀 ——
if [[ -d "$str_grpc_prefix/lib/cmake/grpc" ]]; then
  export PATH="$str_grpc_prefix/bin:${PATH:-}"
  export PKG_CONFIG_PATH="$str_grpc_prefix/lib/pkgconfig:$str_grpc_prefix/lib64/pkgconfig:${PKG_CONFIG_PATH:-}"
  export CMAKE_PREFIX_PATH="$str_grpc_prefix"
  export LD_LIBRARY_PATH="$str_grpc_prefix/lib:$str_grpc_prefix/lib64:${LD_LIBRARY_PATH:-}"
else
  echo "提示：未找到 $str_grpc_prefix/lib/cmake/grpc，回落到系统 gRPC/Protobuf；构建能力断言仍会检查。" >&2
fi

if [[ -z "$str_rocksdb_prefix" ]]; then
  for str_cand in "${HOME:-}/opt/rocksdb-8.9" "${HOME:-}/opt/rocksdb"; do
    if [[ -f "$str_cand/lib/pkgconfig/rocksdb.pc" ]]; then str_rocksdb_prefix="$str_cand"; break; fi
  done
fi
if [[ -n "$str_rocksdb_prefix" && -f "$str_rocksdb_prefix/lib/pkgconfig/rocksdb.pc" ]]; then
  export PKG_CONFIG_PATH="$str_rocksdb_prefix/lib/pkgconfig:${PKG_CONFIG_PATH:-}"
  export CMAKE_PREFIX_PATH="$str_rocksdb_prefix;$str_grpc_prefix"
fi
# 本脚本固定 -DSP_USE_BUNDLED_ROCKSDB=OFF，没有树内 RocksDB 的退路；找不到系统
# pkg-config 时提前失败，而不是等到 CMake 阶段报一个难归因的错误。
if ! pkg-config --exists rocksdb 2>/dev/null; then
  echo "错误：pkg-config 找不到 rocksdb；请设置 SP_CI_ROCKSDB_PREFIX 或安装 librocksdb-dev。" >&2
  exit 2
fi

# sp-admin 会剥离 LD_*；非系统前缀构建时必须用固定变量名显式提供运行库路径。
export SP_ADMIN_LD_LIBRARY_PATH="$str_grpc_prefix/lib:$str_grpc_prefix/lib64"
export SP_TEST_SERVER_BIN="$str_build_dir/storage-server"
export SP_SERVER_BIN="$SP_TEST_SERVER_BIN"
export SP_REQUIRE_SERVER_BIN=1
export NO_PROXY='*'
export no_proxy='*'
export PYTHONDONTWRITEBYTECODE=1

unset_proxy_env() {
  env -u http_proxy -u https_proxy -u HTTP_PROXY -u HTTPS_PROXY "$@"
}

# —— CMake 参数 ——
# 显式关闭树内 RocksDB：README 说明 third_party/rocksdb（11.x）与当前打开接口不兼容，
# 必须用系统/前缀提供的 8.9.1。写成 -D 而不是依赖默认值，避免复用旧构建目录时
# CMakeCache.txt 里的 SP_USE_BUNDLED_ROCKSDB=ON 覆盖受支持依赖。
v_base_cmake_args=(-S "$k_repo_root" -DCMAKE_BUILD_TYPE=Release -DSP_ENABLE_NODE_RPC=ON
                   -DSP_USE_BUNDLED_ROCKSDB=OFF)
if [[ -d "$str_grpc_prefix/lib/cmake/grpc" ]]; then
  v_base_cmake_args+=(
    -DProtobuf_DIR="$str_grpc_prefix/lib/cmake/protobuf"
    -DgRPC_DIR="$str_grpc_prefix/lib/cmake/grpc"
    -Dabsl_DIR="$str_grpc_prefix/lib/cmake/absl"
    -DSP_PROTOC="$str_grpc_prefix/bin/protoc"
    -DSP_GRPC_CPP_PLUGIN="$str_grpc_prefix/bin/grpc_cpp_plugin"
    -DProtobuf_PROTOC_EXECUTABLE="$str_grpc_prefix/bin/protoc"
    -Dprotobuf_MODULE_COMPATIBLE=ON
  )
  # pkgconf 1.8 在 absl 的 .pc 循环依赖上会指数级遍历（本机 --exists grpc++ 可挂起）；
  # 限制遍历深度 10 仍能拿到完整 grpc++ 链接库列表。CI 的 pkg-config 不支持该选项时不加。
  if pkg-config --help 2>&1 | grep -q -- '--maximum-traverse-depth'; then
    v_base_cmake_args+=(-DPKG_CONFIG_ARGN=--maximum-traverse-depth=8)
  fi
fi
str_argon2_lib=""
str_argon2_hdr=""
for str_cand in "$str_argon2_prefix/lib/libargon2.a" "$str_argon2_prefix/lib/libargon2.so"; do
  if [[ -f "$str_cand" ]]; then str_argon2_lib="$str_cand"; break; fi
done
if [[ -f "$str_argon2_prefix/include/argon2.h" ]]; then str_argon2_hdr="$str_argon2_prefix/include/argon2.h"; fi
if [[ -n "$str_argon2_lib" && -n "$str_argon2_hdr" ]]; then
  v_base_cmake_args+=(-DSP_ARGON2_LIBRARY="$str_argon2_lib" -DSP_ARGON2_HEADER="$str_argon2_hdr")
fi
str_prefix_path=""
if [[ -d "$str_grpc_prefix/lib/cmake/grpc" ]]; then
  str_prefix_path="$str_grpc_prefix"
fi
if [[ -n "$str_rocksdb_prefix" ]]; then
  if [[ -n "$str_prefix_path" ]]; then
    str_prefix_path="$str_prefix_path;$str_rocksdb_prefix"
  else
    str_prefix_path="$str_rocksdb_prefix"
  fi
fi
v_base_cmake_args+=(-DCMAKE_PREFIX_PATH="$str_prefix_path")

v_cmake_args=("${v_base_cmake_args[@]}" -B "$str_build_dir")
v_grpc_cmake_args=("${v_base_cmake_args[@]}" -B "$str_grpc_build_dir")
v_fp_cmake_args=("${v_base_cmake_args[@]}" -B "$str_fp_build_dir"
                 -DSP_ENABLE_FAILPOINTS=ON -DCMAKE_BUILD_TYPE=RelWithDebInfo)

# —— 清理：只杀本目录构建出的 storage-server，避免影响同机其它 worktree ——
v_server_bins=("$str_build_dir/storage-server" "$str_grpc_build_dir/storage-server"
               "$str_fp_build_dir/storage-server")
cleanup() {
  local n_rc=$?
  trap - EXIT INT TERM
  local str_exe
  for str_exe in "${v_server_bins[@]}"; do
    [[ -x "$str_exe" ]] || continue
    local str_resolved
    str_resolved="$(readlink -f "$str_exe" 2>/dev/null || echo "$str_exe")"
    local str_pid str_proc
    for str_proc in /proc/[0-9]*; do
      [[ -d "$str_proc" ]] || continue
      str_pid="${str_proc##*/}"
      local str_proc_exe
      str_proc_exe="$(readlink -f "$str_proc/exe" 2>/dev/null || true)"
      if [[ "$str_proc_exe" == "$str_resolved" ]]; then
        kill -TERM "$str_pid" 2>/dev/null || true
      fi
    done
  done
  sleep 0.5
  for str_exe in "${v_server_bins[@]}"; do
    [[ -x "$str_exe" ]] || continue
    local str_resolved
    str_resolved="$(readlink -f "$str_exe" 2>/dev/null || echo "$str_exe")"
    local str_pid str_proc
    for str_proc in /proc/[0-9]*; do
      [[ -d "$str_proc" ]] || continue
      str_pid="${str_proc##*/}"
      local str_proc_exe
      str_proc_exe="$(readlink -f "$str_proc/exe" 2>/dev/null || true)"
      if [[ "$str_proc_exe" == "$str_resolved" ]]; then
        kill -KILL "$str_pid" 2>/dev/null || true
      fi
    done
  done
  if ! is_truthy "${SP_CI_KEEP_RUN:-0}"; then
    rm -rf "$str_run_dir/cluster" "$str_run_dir/tls" "$str_run_dir/backup-drill" \
           "$str_run_dir/admin-flags" "$str_run_dir/engine-unit" 2>/dev/null || true
  fi
  echo "日志目录：$str_log_dir" >&2
  exit "$n_rc"
}
trap cleanup EXIT INT TERM

echo "== CI 本地等价执行 =="
echo "  仓库:       $k_repo_root"
echo "  生产构建:   $str_build_dir"
echo "  gRPC 前缀:  $str_grpc_prefix"
echo "  Argon2:     ${str_argon2_lib:-<系统库>}"
echo "  RocksDB:    ${str_rocksdb_prefix:-<系统 pkg-config>}"
echo "  测试模式:   $str_pytest_mode"
echo "  SKIP_HEAVY: $b_skip_heavy"
echo "  日志目录:   $str_log_dir"

# —— 1. 生产构建配置（必须启用节点 RPC + Argon2，且 failpoints 关闭）——
step_configure() {
  cmake "${v_cmake_args[@]}" 2>&1 || return $?
  grep -q "节点 RPC: 启用" "$str_log_dir/configure.log" || {
    echo "配置输出未确认「节点 RPC: 启用」。" >&2; return 1; }
  grep -qE '^-- Argon2: /' "$str_log_dir/configure.log" || {
    echo "配置输出未确认 Argon2 已找到。" >&2; return 1; }
  grep -q "SP_ENABLE_FAILPOINTS:BOOL=ON" "$str_build_dir/CMakeCache.txt" && {
    echo "生产构建目录开启了 SP_ENABLE_FAILPOINTS=ON。" >&2; return 1; }
  return 0
}
if run_step "配置（RPC+Argon2）" "$str_log_dir/configure.log" "RPC 启用 / Argon2 找到" step_configure; then
  b_configure_ok=1
else
  b_configure_ok=0
fi

# —— 2. 生产构建 ——
if [[ $b_configure_ok -ne 1 ]]; then
  skip_step "构建（生产）" "前置配置失败"
  b_build_ok=0
elif [[ $b_skip_build -eq 1 ]]; then
  if [[ -x "$str_build_dir/storage-server" ]]; then
    skip_step "构建（生产）" "SP_CI_SKIP_BUILD=1，复用已有 storage-server"
    b_build_ok=1
  else
    record_step "构建（生产）" FAIL "SP_CI_SKIP_BUILD=1 但二进制不存在" 0
    b_build_ok=0
  fi
else
  if run_step "构建（生产）" "$str_log_dir/build.log" "cmake --build -j$n_jobs" \
       cmake --build "$str_build_dir" -j"$n_jobs"; then
    b_build_ok=1
  else
    b_build_ok=0
  fi
fi

# —— 3. gRPC 构建门禁（独立目录；CI 用 build-grpc）——
step_grpc_gate() {
  cmake "${v_grpc_cmake_args[@]}" 2>&1 || return $?
  grep -q "节点 RPC: 启用" "$str_log_dir/grpc-gate.log" || {
    echo "gRPC 门禁配置未启用节点 RPC。" >&2; return 1; }
  cmake --build "$str_grpc_build_dir" -j"$n_jobs" 2>&1
}
if is_truthy "$b_skip_heavy"; then
  skip_step "gRPC 构建门禁" "SP_CI_SKIP_HEAVY=1"
elif [[ $b_build_ok -ne 1 ]]; then
  skip_step "gRPC 构建门禁" "生产构建未通过"
else
  run_step "gRPC 构建门禁" "$str_log_dir/grpc-gate.log" "独立目录构建成功" step_grpc_gate
fi

# —— 4/5. Web 契约测试与严格构建 ——
step_web_test() {
  cd "$k_repo_root/web" || return 1
  if [[ ! -d node_modules ]]; then
    unset_proxy_env npm ci 2>&1 || return $?
  fi
  unset_proxy_env npm test 2>&1
}
step_web_build() {
  cd "$k_repo_root/web" || return 1
  # 保留 npm 脚本里的 tsc -b；仅把 Vite 产物改到运行目录，避免覆盖受版本控制的
  # web/dist。npm 会把 -- 之后的参数追加给脚本最后一条命令（vite build）。
  unset_proxy_env npm run build -- --outDir "$str_web_dist" 2>&1
}
if ! command -v npm >/dev/null 2>&1; then
  record_step "Web 契约测试" FAIL "缺少 npm" 0
  record_step "Web 严格构建" FAIL "缺少 npm" 0
else
  if run_step "Web 契约测试" "$str_log_dir/web-test.log" "npm test" step_web_test; then
    b_web_test_ok=1
  else
    b_web_test_ok=0
  fi
  if [[ $b_web_test_ok -eq 1 ]]; then
    run_step "Web 严格构建" "$str_log_dir/web-build.log" "npm run build" step_web_build
  else
    skip_step "Web 严格构建" "Web 契约测试失败"
  fi
fi

# —— 6. C++ 单元测试 ——
if is_truthy "$b_skip_heavy"; then
  skip_step "C++ 单元测试（ctest）" "SP_CI_SKIP_HEAVY=1"
elif [[ $b_build_ok -ne 1 ]]; then
  skip_step "C++ 单元测试（ctest）" "生产构建未通过"
else
  run_step "C++ 单元测试（ctest）" "$str_log_dir/ctest.log" "ctest --output-on-failure" \
    env SP_ENGINE_UNIT_ROOT="$str_run_dir/engine-unit" \
        ctest --test-dir "$str_build_dir" --output-on-failure
fi

# —— 7. Python SDK / Worker 测试 ——
step_pytest() {
  export SP_TEST_SERVER_BIN="$str_build_dir/storage-server"
  export SP_SERVER_BIN="$SP_TEST_SERVER_BIN"
  export SP_REQUIRE_SERVER_BIN=1
  export SP_ADMIN_LD_LIBRARY_PATH="$str_grpc_prefix/lib:$str_grpc_prefix/lib64"
  if [[ "$str_pytest_mode" == "serial" ]]; then
    python3 -m pytest python/tests/ worker/tests/ -q -rs --strict-markers \
      --junitxml="$str_run_dir/pytest.xml" 2>&1
  else
    JOBS="$n_jobs" bash scripts/run_pytest_parallel.sh -q 2>&1
  fi
}
if [[ $b_build_ok -ne 1 ]]; then
  skip_step "Python 测试（$str_pytest_mode）" "生产构建未通过"
  b_pytest_ok=0
else
  if run_step "Python 测试（$str_pytest_mode）" "$str_log_dir/pytest.log" \
       "python/tests + worker/tests" step_pytest; then
    b_pytest_ok=1
  else
    b_pytest_ok=0
  fi
fi

# —— 8. 跳过预算（只有串行模式产出 CI 使用的 JUnit）——
if [[ "$str_pytest_mode" != "serial" ]]; then
  na_step "跳过预算（JUnit）" "并行模式不产出单份 JUnit；serial 模式执行"
elif [[ $b_pytest_ok -ne 1 ]]; then
  skip_step "跳过预算（JUnit）" "pytest 未通过"
else
  run_step "跳过预算（JUnit）" "$str_log_dir/skip-budget.log" \
    "check_pytest_skips.py" \
    python3 scripts/check_pytest_skips.py "$str_run_dir/pytest.xml" python/tests/skip_baseline.txt
fi

# —— 9/10. 故障注入构建与用例（含成员变更注入点）——
step_fp_build() {
  cmake "${v_fp_cmake_args[@]}" 2>&1 || return $?
  grep -q "SP_ENABLE_FAILPOINTS:BOOL=ON" "$str_fp_build_dir/CMakeCache.txt" || {
    echo "build-fp 未开启 SP_ENABLE_FAILPOINTS。" >&2; return 1; }
  grep -q "节点 RPC: 启用" "$str_log_dir/failpoint-build.log" || {
    echo "build-fp 未启用节点 RPC（成员变更注入点需要）。" >&2; return 1; }
  cmake --build "$str_fp_build_dir" -j"$n_jobs" 2>&1
}
if is_truthy "$b_skip_heavy"; then
  skip_step "故障注入构建" "SP_CI_SKIP_HEAVY=1"
  skip_step "故障注入用例（含成员变更）" "SP_CI_SKIP_HEAVY=1"
  skip_step "管理标记 cv 门控冒烟" "SP_CI_SKIP_HEAVY=1"
  b_fp_ok=0
elif [[ $b_build_ok -ne 1 ]]; then
  skip_step "故障注入构建" "生产构建未通过"
  skip_step "故障注入用例（含成员变更）" "生产构建未通过"
  skip_step "管理标记 cv 门控冒烟" "生产构建未通过"
  b_fp_ok=0
else
  if run_step "故障注入构建" "$str_log_dir/failpoint-build.log" \
       "build-fp（failpoints + RPC）" step_fp_build; then
    b_fp_ok=1
  else
    b_fp_ok=0
  fi
  if [[ $b_fp_ok -eq 1 ]]; then
    run_step "故障注入用例（含成员变更）" "$str_log_dir/failpoints.log" "test_failpoints.py" \
      env SP_FAILPOINT_TEST=1 SP_REQUIRE_SERVER_BIN=1 \
          SP_TEST_SERVER_BIN="$str_fp_build_dir/storage-server" \
          python3 -m pytest python/tests/test_failpoints.py \
            python/tests/test_placement_auto_failpoints.py -q
    run_step "管理标记 cv 门控冒烟" "$str_log_dir/admin-flags.log" "cluster_admin_flags_smoke.py" \
      env SP_REQUIRE_SERVER_BIN=1 \
          SP_TEST_SERVER_BIN="$str_fp_build_dir/storage-server" \
          python3 python/tests/cluster_admin_flags_smoke.py
  else
    skip_step "故障注入用例（含成员变更）" "故障注入构建失败"
    skip_step "管理标记 cv 门控冒烟" "故障注入构建失败"
  fi
fi

# —— 11-16. 集群验收（脚本不是 test_*.py，CI 显式执行）——
run_cluster_script() {
  local str_script="$1" str_name="$2"
  local str_root="$str_run_dir/cluster/$str_name"
  local str_tls_root="$str_run_dir/tls/$str_name"
  rm -rf "$str_root" "$str_tls_root"
  mkdir -p "$str_root" "$str_tls_root"
  env -u http_proxy -u https_proxy -u HTTP_PROXY -u HTTPS_PROXY \
      SP_CLUSTER_IT_ROOT="$str_root" SP_CLUSTER_TLS_ROOT="$str_tls_root" \
      SP_REQUIRE_SERVER_BIN=1 \
      SP_TEST_SERVER_BIN="$str_build_dir/storage-server" \
      python3 "python/tests/$str_script" 2>&1
}
cluster_step() {
  local str_script="$1" str_name="$2" str_title="$3"
  if is_truthy "$b_skip_heavy"; then
    skip_step "$str_title" "SP_CI_SKIP_HEAVY=1"
  elif [[ $b_build_ok -ne 1 ]]; then
    skip_step "$str_title" "生产构建未通过"
  else
    local str_log="$str_log_dir/cluster-$str_name.log"
    if run_step "$str_title" "$str_log" "$str_script" \
         run_cluster_script "$str_script" "$str_name"; then :; fi
    if [[ -f "$str_log" ]] && grep -qE '^SKIP( |$)' "$str_log"; then
      local n_last=$(( ${#v_step_status[@]} - 1 ))
      if [[ "${v_step_status[$n_last]}" == "PASS" ]]; then
        v_step_status[$n_last]="FAIL"
        v_step_notes[$n_last]="脚本以 SKIP 结束，CI 要求实际执行"
      fi
    fi
  fi
}

cluster_step "cluster_smoke.py" "smoke" "三节点集群冒烟"
cluster_step "cluster_tls_smoke.py" "tls" "双向 TLS 冒烟"
cluster_step "cluster_tls_negative_smoke.py" "tls-negative" "TLS 负向证书冒烟"
cluster_step "cluster_nonpg_access_smoke.py" "nonpg" "非 PG 访问冒烟"
if is_truthy "$b_skip_heavy"; then
  skip_step "三节点停机备份/恢复演练" "SP_CI_SKIP_HEAVY=1"
  skip_step "三节点成员变更验收" "SP_CI_SKIP_HEAVY=1"
elif [[ $b_build_ok -ne 1 ]]; then
  skip_step "三节点停机备份/恢复演练" "生产构建未通过"
  skip_step "三节点成员变更验收" "生产构建未通过"
else
  run_step "三节点停机备份/恢复演练" "$str_log_dir/backup-drill.log" "45 项判据" \
    env -u http_proxy -u https_proxy -u HTTP_PROXY -u HTTPS_PROXY \
        SP_BACKUP_DRILL_ROOT="$str_run_dir/backup-drill" SP_REQUIRE_SERVER_BIN=1 \
        SP_TEST_SERVER_BIN="$str_build_dir/storage-server" \
        python3 python/tests/cluster_backup_restore_drill.py
  run_step "三节点成员变更验收" "$str_log_dir/membership.log" "A8/A9/A15" \
    env -u http_proxy -u https_proxy -u HTTP_PROXY -u HTTPS_PROXY \
        SP_CLUSTER_IT_ROOT="$str_run_dir/cluster/membership" SP_REQUIRE_SERVER_BIN=1 \
        SP_TEST_SERVER_BIN="$str_build_dir/storage-server" \
        python3 python/tests/cluster_membership_smoke.py
fi

# —— 汇总 ——
# 按终端显示宽度对齐（中文字符占两列）。printf 的 %-Ns 按字节补空格，中英混排的步骤名
# 会把表格挤歪，评审无法逐列对账；python3 是脚本已依赖的命令，缺失时退回定宽 printf。
# 下面 -c 传入的 python 片段必须保持左对齐——给字符串加缩进会直接改变其语义。
print_summary_table() {
  local n_i
  if command -v python3 >/dev/null 2>&1; then
    {
      printf '步骤\t结果\t耗时(s)\t备注\n'
      for n_i in "${!v_step_names[@]}"; do
        printf '%s\t%s\t%s\t%s\n' "${v_step_names[$n_i]}" "${v_step_status[$n_i]}" \
          "${v_step_secs[$n_i]}" "${v_step_notes[$n_i]}"
      done
    } | python3 -c '
import sys
import unicodedata


def n_width(str_text):
    return sum(2 if unicodedata.east_asian_width(str_char) in ("W", "F") else 1
               for str_char in str_text)


# 只切前三列：备注列若含制表符，不能把它挤成多列后被静默截断。
v_rows = [str_line.rstrip("\n").split("\t", 3) for str_line in sys.stdin if str_line.strip()]
n_cols = len(v_rows[0])
v_widths = [max(n_width(str_row[n_i]) for str_row in v_rows) for n_i in range(n_cols)]
for str_row in v_rows:
    v_cells = []
    for n_i, str_cell in enumerate(str_row):
        n_pad = v_widths[n_i] - n_width(str_cell)
        # 耗时列右对齐，其余左对齐。
        v_cells.append(" " * n_pad + str_cell if n_i == 2 else str_cell + " " * n_pad)
    print("  ".join(v_cells).rstrip())
'
  else
    printf '%-32s %-6s %8s  %s\n' "步骤" "结果" "耗时(s)" "备注"
    for n_i in "${!v_step_names[@]}"; do
      printf '%-32s %-6s %8s  %s\n' "${v_step_names[$n_i]}" "${v_step_status[$n_i]}" \
        "${v_step_secs[$n_i]}" "${v_step_notes[$n_i]}"
    done
  fi
}

echo
echo "================ CI 本地执行汇总 ================"
print_summary_table
n_pass=0
n_fail=0
n_skip=0
n_na=0
for n_i in "${!v_step_names[@]}"; do
  case "${v_step_status[$n_i]}" in
    PASS) n_pass=$((n_pass + 1)) ;;
    FAIL) n_fail=$((n_fail + 1)) ;;
    SKIP) n_skip=$((n_skip + 1)) ;;
    *) n_na=$((n_na + 1)) ;;
  esac
done
echo "--------------------------------------------------"
echo "合计：PASS=$n_pass FAIL=$n_fail SKIP=$n_skip N/A=$n_na"
echo "日志：$str_log_dir"

if [[ $n_fail -gt 0 ]]; then
  echo "结果：FAIL（存在失败步骤）"
  exit 1
fi
if [[ $n_skip -gt 0 ]]; then
  if is_truthy "${SP_CI_PARTIAL_OK:-0}"; then
    echo "结果：PARTIAL（已跳过 $n_skip 项；SP_CI_PARTIAL_OK=1 接受）"
    exit 0
  fi
  echo "结果：PARTIAL（已跳过 $n_skip 项，不等于 CI 全绿；需要全量请勿设 SP_CI_SKIP_HEAVY，接受部分结果设 SP_CI_PARTIAL_OK=1）"
  exit 3
fi
echo "结果：PASS（全部已执行步骤通过）"
exit 0
