#!/usr/bin/env bash
# 并行跑 Python 测试（评审方案的全局验证要求之一）。
#
# 为什么需要它：本项目有 50+ 个测试文件、串行跑全套要 6–7 分钟（每次排查都要等）。
# 这些用例彼此隔离（pytest `tmp_path` + 动态端口 free_port），**可以按文件分组成多个
# 独立 pytest 进程并行**，本机 8 路并行把总耗时压到约 100–160 秒。
#
# 为什么不直接用 pytest-xdist：本环境的 pip 受 PEP 668（externally-managed-environment）
# 限制，装不上 xdist；按文件分组用 xargs 已达到同样效果（本仓库没有跨文件的 fixture 依赖）。
#
# **一处例外（必须串行）**：`worker/tests/test_runner.py` 的
# `test_converter_subprocess_leaves_no_lingering_process` 会扫描**全局 /proc** 找
# `sp_worker.converter_child` 进程——与任何并发 pytest 都会互相看到对方的子进程而假失败。
# 因此该文件单独跑，不与其它文件并行。
#
# 收集必须可信：先**独立**跑一次收集（`scripts/_pytest_collect.py`），
# **显式校验其退出码**——收集报错（导入错误 = 2、用法错误 = 4、无测试 = 5）一律立即
# 失败并打印日志，绝不用"进程替换的退出码"顶替 pytest 的退出码，也不从 traceback /
# 自然语言文本里猜文件名。模块级 skip 的文件（如普通构建下的 `test_failpoints.py`）
# 单独统计展示，不被静默丢弃。
#
# 默认禁用外部 pytest 插件自动加载（`PYTEST_DISABLE_PLUGIN_AUTOLOAD=1`，收集与执行
# 一致），避免本环境 ROS 插件造成"部分收集后误报"；确需插件时用 `SP_PYTEST_PLUGINS`
# 以逗号分隔显式列出（收集与执行加载同一组）。
#
# 用法：
#   SP_TEST_SERVER_BIN=$PWD/build/storage-server ./scripts/run_pytest_parallel.sh
#   JOBS=4 SP_TEST_SERVER_BIN=... ./scripts/run_pytest_parallel.sh -q
#   SP_PYTEST_JUNIT=/tmp/pytest.xml ./scripts/run_pytest_parallel.sh -q
#
# 可选合并 junit（SP_PYTEST_JUNIT=<path>）：CI 的跳过预算门禁
# `scripts/check_pytest_skips.py` 只吃单份 `--junitxml`。多个 pytest 进程并发写同一
# 路径会互相截断/覆盖，因此每个进程写自己的分片，结束时用 `scripts/merge_junit.py`
# 合并成单份；分片数与会跑的文件数不一致即失败（少跑一批用例不能看起来像通过）。
# 未设置该变量时行为与之前完全相同（不产生 junit，也不调用合并）。
#
# 退出码：全部通过为 0；收集失败、清单为空/越界、任一文件失败、退出码记录缺失或
# xargs 基础设施失败均为非零（并列出失败文件与其日志路径）。以 pytest 的**退出码**
# 为准（不解析输出文本，避免"0 failed"被误判为失败）。
set -uo pipefail

k_repo_root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$k_repo_root"

n_jobs="${JOBS:-8}"
str_log_dir="$(mktemp -d /tmp/sp-pytest-parallel-XXXXXX)"
str_status="${str_log_dir}/status.txt"
str_collect_out="${str_log_dir}/collect.out"
str_collect_err="${str_log_dir}/collect.err"
: >"$str_status"
mkdir -p "$str_log_dir/tmp" || exit 1

# 合并 junit（可选）：分片落在日志目录下的 junit/，最后合并到 SP_PYTEST_JUNIT。
str_junit="${SP_PYTEST_JUNIT:-}"
str_junit_dir="${str_log_dir}/junit"
if [[ -n "$str_junit" ]]; then
  mkdir -p "$str_junit_dir"
  mkdir -p "$(dirname "$str_junit")"
fi

# 预期测试根（清单里的文件必须落在其中之一；越界即失败）。
v_roots=(python/tests worker/tests)
# 需要独占运行的文件（扫描全局 /proc，与外界的子进程互相干扰）。
k_serial_file="worker/tests/test_runner.py"

# 插件策略：默认禁用自动加载，收集与执行保持一致。
export PYTEST_DISABLE_PLUGIN_AUTOLOAD="${PYTEST_DISABLE_PLUGIN_AUTOLOAD:-1}"

# 拒绝脚本无法等价处理的 pytest 选择参数（只能对全量清单应用过滤，会把全量用例数
# 当成执行结果）。输出类无害参数（如 -q、--tb=short）仍可透传。
for str_arg in "$@"; do
  case "$str_arg" in
    --basetemp|--basetemp=*)
      echo "不支持共享 --basetemp：脚本为每个分片保留独立临时目录" >&2
      exit 2 ;;
    -k|-k*|-m|-m*|--deselect|--deselect=*)
      echo "不支持的选择参数：${str_arg}（脚本按文件分组，无法给出与选择一致的全量清单）" >&2
      exit 2 ;;
    *.py|*::*)
      echo "不支持按文件/节点选择：${str_arg}（请运行全量套件或直接用 pytest）" >&2
      exit 2 ;;
  esac
done

# 预期测试根必须存在。
for str_root in "${v_roots[@]}"; do
  if [[ ! -d "$str_root" ]]; then
    echo "测试根缺失：${str_root}" >&2
    exit 1
  fi
done

# ---- 收集（独立执行，显式校验退出码）----
python3 scripts/_pytest_collect.py "${v_roots[@]}" \
  >"$str_collect_out" 2>"$str_collect_err"
n_collect_rc=$?
if [[ $n_collect_rc -ne 0 ]]; then
  echo "收集失败（pytest 退出码 ${n_collect_rc}）：日志见 ${str_collect_err}" >&2
  sed -n '1,40p' "$str_collect_err" >&2
  exit 1
fi

# 解析机器可读清单（只在收集成功后读；不从人类可读输出里猜）。
mapfile -t v_all_files < <(grep '^SPPFILE' "$str_collect_out" | cut -f2 | sort -u)
mapfile -t v_skipped < <(grep '^SPSKIP' "$str_collect_out" | cut -f2 | sort -u)
n_nodes="$(grep '^SPNODES' "$str_collect_out" | cut -f2)"

if [[ ${#v_all_files[@]} -eq 0 ]]; then
  echo "收集清单为空（无测试文件）：日志见 ${str_collect_err}" >&2
  exit 1
fi

# 清单文件必须在预期测试根内。
for str_f in "${v_all_files[@]}"; do
  b_in_root=0
  for str_root in "${v_roots[@]}"; do
    [[ "$str_f" == "$str_root"/* ]] && b_in_root=1
  done
  if [[ $b_in_root -eq 0 ]]; then
    echo "清单文件不在预期测试根内：${str_f}" >&2
    exit 1
  fi
done

# 拆并行 / 串行两组。
v_parallel=()
b_serial_present=0
for str_f in "${v_all_files[@]}"; do
  if [[ "$str_f" == "$k_serial_file" ]]; then
    b_serial_present=1
    continue
  fi
  v_parallel+=("$str_f")
done

echo "收集：${#v_all_files[@]} 个文件、${n_nodes} 个节点；并行 ${#v_parallel[@]} + 串行 ${b_serial_present}"
if [[ ${#v_skipped[@]} -gt 0 ]]; then
  echo "模块级 skip（未贡献节点，仍计入清单）：${v_skipped[*]}"
fi
echo "日志目录：$str_log_dir"

# 每个文件跑完把 "退出码<TAB>文件名" 追加到 status（并发追加，每行一次 write，够短）。
# 插件参数经环境变量传递（bash 无法导出数组）；空列表即不加载任何 -p，**不能**序列化成
# 一个空字符串参数——pytest 收到空参数会回退成"收集整棵根目录"（把 third_party 也算进来）。
export SP_PYTEST_PLUGIN_LIST="${SP_PYTEST_PLUGINS:-}"
run_one() {
  local str_f="$1"; shift
  local str_safe="${str_f//\//_}"
  local v_plugin_args=()
  local v_junit_args=()
  if [[ -n "${SP_PYTEST_PLUGIN_LIST:-}" ]]; then
    IFS=',' read -r -a v_plugin_args <<<"${SP_PYTEST_PLUGIN_LIST}"
  fi
  if [[ -n "${str_junit:-}" ]]; then
    v_junit_args=("--junitxml=${str_junit_dir}/${str_safe}.xml")
  fi
  # SP_PYTEST_JUNIT 只由本脚本消费：绝不传给子 pytest。否则测试里再调用本脚本
  #（契约用例就是如此）会继承外层变量、期待每个 stub 子进程产出 junit 分片，导致
  # "junit 分片缺失"的假失败（CI 并行套件里实测命中）。
  # 默认 pytest 临时目录只保留少量历史轮次；后续分片会清理已失败分片的现场。
  # 显式隔离到本轮日志目录，同时保留节点输出、证书与故障恢复数据。
  env -u SP_PYTEST_JUNIT python3 -m pytest "$str_f" -p no:cacheprovider \
    "--basetemp=${str_log_dir}/tmp/${str_safe%.py}" \
    "${v_plugin_args[@]}" "${v_junit_args[@]}" "$@" \
    >"$str_log_dir/${str_safe}.log" 2>&1
  printf '%s\t%s\n' "$?" "$str_f" >>"$str_status"
}
export -f run_one
export str_log_dir str_status str_junit str_junit_dir

# 并行段：run_one 恒以 0 退出（真实码写进 status），因此 xargs 非 0 只可能是基础设施失败。
if [[ ${#v_parallel[@]} -gt 0 ]]; then
  printf '%s\n' "${v_parallel[@]}" \
    | xargs -P "$n_jobs" -I{} bash -c 'run_one "$@"' _ {} "$@"
  n_xargs_rc=$?
  if [[ $n_xargs_rc -ne 0 ]]; then
    echo "并行执行基础设施失败（xargs 退出码 ${n_xargs_rc}）：日志见 ${str_log_dir}" >&2
    exit 1
  fi
fi

# 串行段：独占运行（不与并行段重叠）。
if [[ $b_serial_present -eq 1 ]]; then
  run_one "$k_serial_file" "$@"
fi

# 汇总：以退出码为准，并核对"每个预期文件有且仅有一条记录"。
n_failed=0
n_missing=0
n_dup=0
declare -A map_seen=()
echo "--- 失败文件 ---"
while IFS=$'\t' read -r n_code str_f; do
  [[ -z "${str_f:-}" ]] && continue
  if [[ -n "${map_seen[$str_f]:-}" ]]; then
    n_dup=$((n_dup + 1))
    echo "DUPLICATE-RECORD: $str_f"
  fi
  map_seen["$str_f"]=1
  if [[ "$n_code" != "0" ]]; then
    n_failed=$((n_failed + 1))
    local_log="$str_log_dir/${str_f//\//_}.log"
    echo "FAIL(exit=$n_code): $str_f -> $local_log"
    grep -E '[0-9]+ (failed|error)|Error|assert' "$local_log" | tail -3
  fi
done <"$str_status"

for str_f in "${v_all_files[@]}"; do
  if [[ -z "${map_seen[$str_f]:-}" ]]; then
    n_missing=$((n_missing + 1))
    echo "MISSING-RECORD: $str_f（未执行或未记录退出码）"
  fi
done

# 合并 junit 放在判定之前：即使有文件失败也要产出单份报告，供跳过门禁/失败日志对账。
# 分片数必须等于会跑的文件数——缺分片说明某个文件根本没执行，不能静默放过。
if [[ -n "$str_junit" ]]; then
  shopt -s nullglob
  v_junit_shards=("$str_junit_dir"/*.xml)
  shopt -u nullglob
  if [[ ${#v_junit_shards[@]} -ne ${#v_all_files[@]} ]]; then
    echo "junit 分片缺失：${#v_junit_shards[@]} 个，预期 ${#v_all_files[@]} 个（日志目录 $str_log_dir）" >&2
    exit 1
  fi
  python3 scripts/merge_junit.py "$str_junit" "${v_junit_shards[@]}" || exit 1
fi

if [[ $n_failed -eq 0 && $n_missing -eq 0 && $n_dup -eq 0 ]]; then
  echo "全部通过（${#v_all_files[@]} 个文件；日志：$str_log_dir）"
  exit 0
fi
echo "失败：${n_failed} 个文件、${n_missing} 个缺记录、${n_dup} 个重复记录（日志：$str_log_dir）"
exit 1
