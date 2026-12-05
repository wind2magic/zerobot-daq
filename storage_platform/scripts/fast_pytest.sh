#!/usr/bin/env bash
# 快速回归：轻量用例并行（默认 8 组），**负载敏感**的集群/成员变更用例串行，
# 最后把分片 junit 合并成单份供 scripts/check_pytest_skips.py 使用。
#
# 为什么不是全并行：集群类用例各自起多个 storage-server 进程并抢 CPU/端口，
# 在高负载下会出现与改动无关的假红（实测 A9 的 503、smoke 的 ConnectionRefused）。
# 因此它们固定串行，其余文件按文件分组并行——仓库没有跨文件的 fixture 依赖。
#
# 环境变量：
#   SP_FAST_JOBS   并行组数（默认 8）
#   SP_FAST_OUT    工作目录（默认 /tmp/sp-fast-pytest）
#   SP_FAST_ARGS   追加给 pytest 的参数（默认 -q）
set -uo pipefail

n_jobs="${SP_FAST_JOBS:-8}"
str_out="${SP_FAST_OUT:-/tmp/sp-fast-pytest}"
str_args="${SP_FAST_ARGS:--q}"
v_roots=(python/tests worker/tests)

rm -rf "$str_out"
mkdir -p "$str_out"

# 1) 文件清单：直接按 pytest 的收集规则枚举（test_*.py）。
#    此前的 _pytest_collect.py 在本环境把大量文件判成 0 节点（分类不可靠），而它的价值是
#    "不静默丢文件"——这里用显式枚举达到同一目的：漏跑会表现为分片内文件缺失，收集错误则
#    让分片非零退出。
#    test_failpoints.py 必须排除：它的模块级 skip 会中断整组的收集（实测整组只剩
#    "1 skipped in 0.01s"），而它本来就该用故障注入构建单独跑。
find python/tests worker/tests -maxdepth 1 -name 'test_*.py' \
  ! -name 'test_failpoints.py' | sort > "$str_out/all.txt"
n_all=$(wc -l < "$str_out/all.txt")
if [ "$n_all" -lt 20 ]; then
  echo "错误：收集到的用例文件只有 $n_all 个，明显异常" >&2
  exit 2
fi

# 2) 串行清单：集群/成员变更/备份演练/进程扫描类
cat > "$str_out/serial.txt" <<'LIST'
python/tests/cluster_smoke.py
python/tests/cluster_tls_smoke.py
python/tests/cluster_membership_smoke.py
python/tests/test_cluster_membership_smoke.py
python/tests/test_cluster_membership_admin.py
python/tests/cluster_admin_flags_smoke.py
python/tests/cluster_nonpg_access_smoke.py
python/tests/cluster_backup_restore_drill.py
python/tests/test_distributed_smoke.py
worker/tests/test_runner.py
LIST

v_serial=()
v_parallel=()
while IFS= read -r str_f; do
  if grep -qxF "$str_f" "$str_out/serial.txt"; then
    v_serial+=("$str_f")
  else
    v_parallel+=("$str_f")
  fi
done < "$str_out/all.txt"

# 3) 并行段：按组切片，每组一个 pytest 进程，各自写 junit
n_total=${#v_parallel[@]}
echo "并行 $n_total 个文件（$n_jobs 组），串行 ${#v_serial[@]} 个文件"
python3 - "$str_out" "$n_jobs" "${v_parallel[@]}" <<'PY'
import sys
from pathlib import Path

str_out = Path(sys.argv[1])
n_jobs = int(sys.argv[2])
v_files = sys.argv[3:]
for i in range(n_jobs):
    chunk = v_files[i::n_jobs]
    (str_out / f"group-{i}.txt").write_text("\n".join(chunk), encoding="utf-8")
print(f"切成 {n_jobs} 组")
PY

# 预期分片清单：只有非空组会产生 status/junit。汇总与合并只认这份清单，
# 不按实际存在的文件 glob——否则"整组没有启动"会被当成"没有这一组"。
v_groups=()
for ((i = 0; i < n_jobs; i++)); do
  [ -s "$str_out/group-$i.txt" ] && v_groups+=("group-$i")
done

run_group() {
  local str_group="$1"
  local str_list="$str_out/$str_group.txt"
  [ -s "$str_list" ] || return 0
  mapfile -t v_files < "$str_list"
  if python3 -m pytest "${v_files[@]}" $str_args \
       --junitxml="$str_out/junit-$str_group.xml" > "$str_out/$str_group.log" 2>&1; then
    echo "0" > "$str_out/$str_group.status"
  else
    echo "$?" > "$str_out/$str_group.status"
  fi
}
export -f run_group
export str_out str_args

seq 0 $((n_jobs - 1)) | xargs -P "$n_jobs" -I{} bash -c 'run_group "group-$1"' _ {}
n_xargs_rc=$?
if [ "$n_xargs_rc" -ne 0 ]; then
  # run_group 恒以 0 退出并把 pytest 退出码写进 status，因此 xargs 非 0 只可能是
  # 基础设施失败（分组 shell 未启动/被杀/参数错误）。这种情况绝不能继续汇总。
  echo "错误：并行执行基础设施失败（xargs 退出码 $n_xargs_rc，日志目录 $str_out）" >&2
  exit 4
fi

# 4) 串行段
if [ ${#v_serial[@]} -gt 0 ]; then
  if python3 -m pytest "${v_serial[@]}" $str_args \
       --junitxml="$str_out/junit-serial.xml" > "$str_out/serial.log" 2>&1; then
    echo "0" > "$str_out/serial.status"
  else
    echo "$?" > "$str_out/serial.status"
  fi
fi

# 5) 汇总：每个**预期**非空分片必须有且仅有一条 status 与一份 junit；退出码必须是
#    整数。缺记录说明该组根本没跑（发布门禁不得把它算成通过）。
n_bad=0
v_shards=()
check_shard() {
  local str_group="$1"
  local str_status="$str_out/$str_group.status"
  local str_xml="$str_out/junit-$str_group.xml"
  if [ ! -f "$str_status" ]; then
    echo "失败：预期分片 $str_group 没有退出码记录（该组未启动或未写 status）" >&2
    n_bad=1
  else
    n_rc=$(cat "$str_status")
    case "$n_rc" in
      ''|*[!0-9]*)
        echo "失败：分片 $str_group 的退出码非法：'$n_rc'" >&2
        n_bad=1 ;;
      *)
        if [ "$n_rc" != "0" ]; then
          echo "失败：$str_group 退出码 $n_rc（日志 $str_out/$str_group.log）" >&2
          n_bad=1
        fi ;;
    esac
  fi
  if [ ! -f "$str_xml" ]; then
    echo "失败：预期分片 $str_group 没有 junit 报告（用例清单不可核对）" >&2
    n_bad=1
  else
    v_shards+=("$str_xml")
  fi
}

for str_group in "${v_groups[@]}"; do
  check_shard "$str_group"
done
if [ ${#v_serial[@]} -gt 0 ]; then
  check_shard "serial"
fi

# 不允许出现预期之外的分片记录（重复执行/脏目录会让"少跑一组"看起来像全跑）。
n_expected_shards=${#v_groups[@]}
[ ${#v_serial[@]} -gt 0 ] && n_expected_shards=$((n_expected_shards + 1))
shopt -s nullglob
v_status_all=("$str_out"/*.status)
shopt -u nullglob
if [ ${#v_status_all[@]} -ne "$n_expected_shards" ]; then
  echo "失败：status 记录数 ${#v_status_all[@]} 与预期分片数 $n_expected_shards 不一致" >&2
  n_bad=1
fi

# 每个分片必须覆盖它自己的文件清单：组进程"启动成功但漏跑了文件"同样不算通过。
if ! python3 - "$str_out" "${#v_groups[@]}" "${v_groups[@]}" "${v_serial[@]}" <<'PY'
import sys
import xml.etree.ElementTree as ET
from collections import Counter
from pathlib import Path

str_out = Path(sys.argv[1])
n_groups = int(sys.argv[2])
v_args = sys.argv[3:]
v_groups = v_args[:n_groups]
v_serial_files = v_args[n_groups:]
v_failures = []


def _case_stems(js_case) -> list[str]:
    """用例归属的模块名候选：优先 file 属性，否则用 classname 的模块段。

    pytest 默认 xunit2 不带 file 属性（classname 形如 python.tests.test_x 或
    python.tests.test_x.TestClass），因此两种形态都要能对上文件名。
    """
    v_stems = []
    str_file = (js_case.get("file") or "").replace("\\", "/")
    if str_file.startswith("./"):
        str_file = str_file[2:]
    if str_file:
        str_name = str_file.rsplit("/", 1)[-1]
        v_stems.append(str_name[:-3] if str_name.endswith(".py") else str_name)
    for str_seg in (js_case.get("classname") or "").split("."):
        if str_seg:
            v_stems.append(str_seg)
    return v_stems


def _check(str_shard: str, v_files: list[str]) -> None:
    path_xml = str_out / f"junit-{str_shard}.xml"
    if path_xml.is_file():
        v_cases = list(ET.parse(path_xml).iter("testcase"))
    else:
        v_cases = []
    map_expected = Counter(Path(str_f).name[:-3] if str_f.endswith(".py") else Path(str_f).name
                           for str_f in v_files)
    map_seen = Counter()
    for js_case in v_cases:
        for str_stem in set(_case_stems(js_case)):
            map_seen[str_stem] += 1
    for str_stem, n_needed in map_expected.items():
        if map_seen[str_stem] < n_needed:
            v_failures.append(
                f"{str_shard}: {str_stem}.py 在 junit 中没有任何用例")
    if len(v_cases) < len(v_files):
        v_failures.append(f"{str_shard}: 用例数 {len(v_cases)} < 预期文件数 {len(v_files)}")


for str_group in v_groups:
    v_lines = (str_out / f"{str_group}.txt").read_text(encoding="utf-8").splitlines()
    _check(str_group, [x.strip() for x in v_lines if x.strip()])
if v_serial_files:
    _check("serial", v_serial_files)

for str_failure in v_failures:
    print(f"失败：{str_failure}", file=sys.stderr)
raise SystemExit(1 if v_failures else 0)
PY
then
  n_bad=1
fi

python3 scripts/merge_junit.py "$str_out/merged.xml" "${v_shards[@]}" || exit 3

if [ "$n_bad" != "0" ]; then
  echo "结果：FAIL（分片缺失/失败，详见上方日志与 $str_out）"
  exit 1
fi
echo "结果：PASS（合并 junit：$str_out/merged.xml）"
exit 0
