#!/usr/bin/env bash
# G4 目标主机部署探针（只读）：核对严格沙箱 Worker 在目标主机上的部署前置。
#
# 这不是"已验收"：它只把能机器判定的条件逐项标 PASS/FAIL/WARN。任何 FAIL 时退出 1；
# 目标服务账号、systemd 单元、Python/venv、unshare+Landlock、工作目录与磁盘、TLS 证书/
# 私钥、/proc/sys 关键项都会检查。脚本不 start/stop/reload 服务，不写 /etc，不修改单元。
#
# 用法：
#   sudo scripts/probe_deploy_host.sh \
#     --unit sp-worker.service --service-user sp-worker \
#     --workdir /var/lib/sp-worker --min-free-gb 5 \
#     --tls-cert /etc/sp/tls/server.crt --tls-key /etc/sp/tls/server.key
#
# 常用选项：
#   --unit NAME          systemd 单元（默认 sp-worker.service；也可指向 storage-server.service）
#   --service-user USER  服务账号；缺省从单元的 User= 读取，再缺省 sp-worker
#   --workdir DIR        工作目录；缺省从单元的 WorkingDirectory= 读取
#   --storage-root DIR   额外检查一个存储根目录（可选）
#   --env-file FILE      EnvironmentFile；缺省从单元读取（用于发现 TLS_CERT/TLS_KEY）
#   --tls-cert FILE / --tls-key FILE  显式指定证书/私钥（优先于 EnvironmentFile）
#   --min-free-gb N      工作目录所在文件系统最小可用空间（默认 5 GiB）
#   --no-sandbox-probe   跳过实际 unshare/Landlock 探测（该项标 SKIP，不算通过）
#   -h | --help          显示帮助
#
# 环境变量：SP_PROBE_MIN_FREE_GB 可替代 --min-free-gb。
# 退出码：0 无 FAIL；1 至少一项 FAIL；2 用法错误。
# 依赖：bash、coreutils、python3；systemd 主机上还需 systemctl。实际隔离探针需要目标
# 服务账号可切换（root 用 runuser，非 root 用免密 sudo -n），并且 Worker 包可导入；
# 缺 Worker 包时只能做基础 unshare 探针，并在结果里标明。
set -uo pipefail

k_unit="sp-worker.service"
str_service_user=""
str_workdir=""
str_storage_root=""
str_env_file=""
str_tls_cert=""
str_tls_key=""
n_min_free_gb="$(printenv SP_PROBE_MIN_FREE_GB 2>/dev/null || true)"
[ -n "$n_min_free_gb" ] || n_min_free_gb=5
b_skip_sandbox=0
k_repo_root="$(cd -- "$(dirname -- "$0")/.." && pwd)"

usage() {
  # 只打印文件头注释，遇到第一行非注释即停：硬编码行号会在维护后把代码行漏进 --help。
  awk 'NR > 1 && /^#/ { sub(/^# ?/, ""); print; next } NR > 1 { exit }' "$0"
}

while [ $# -gt 0 ]; do
  case "$1" in
    --unit) k_unit="$2"; shift 2 ;;
    --service-user) str_service_user="$2"; shift 2 ;;
    --workdir) str_workdir="$2"; shift 2 ;;
    --storage-root) str_storage_root="$2"; shift 2 ;;
    --env-file) str_env_file="$2"; shift 2 ;;
    --tls-cert) str_tls_cert="$2"; shift 2 ;;
    --tls-key) str_tls_key="$2"; shift 2 ;;
    --min-free-gb) n_min_free_gb="$2"; shift 2 ;;
    --no-sandbox-probe) b_skip_sandbox=1; shift ;;
    -h|--help) usage; exit 0 ;;
    *) echo "错误：未知参数 '$1'。" >&2; usage >&2; exit 2 ;;
  esac
done
case "$n_min_free_gb" in
  ''|*[!0-9]*) echo "错误：--min-free-gb 必须是整数。" >&2; exit 2 ;;
esac

str_probe_dir=""
str_results_file="$(mktemp /tmp/sp-deploy-probe-XXXXXX)" || exit 2
str_probe_err="$(mktemp /tmp/sp-deploy-probe-err-XXXXXX)" || exit 2
cleanup() {
  rm -f "$str_results_file" "$str_probe_err" 2>/dev/null || true
  if [ -n "$str_probe_dir" ]; then
    run_as_service rm -rf "$str_probe_dir" >/dev/null 2>&1 || true
  fi
}
trap cleanup EXIT INT TERM

n_pass=0; n_fail=0; n_warn=0; n_skip=0; n_info=0
# 逐项结果先按 TSV 落盘，汇总时统一按**显示宽度**对齐：printf 的 %-Ns 按字节补空格，
# 中英混排的检查项（每字 3 字节、占 2 列）会被挤歪，评审无法逐项对账。
record() {
  printf '%s\t%s\t%s\n' "$1" "$2" "$3" >>"$str_results_file"
  case "$1" in
    PASS) n_pass=$((n_pass + 1)) ;;
    FAIL) n_fail=$((n_fail + 1)) ;;
    WARN) n_warn=$((n_warn + 1)) ;;
    SKIP) n_skip=$((n_skip + 1)) ;;
    *) n_info=$((n_info + 1)) ;;
  esac
}

# 按终端显示宽度对齐（中日韩字符占两列）。python3 在文件头已列为依赖；缺失时退回原始
# TSV，不影响逐项结论与退出码。
print_results_table() {
  if command -v python3 >/dev/null 2>&1; then
    python3 - "$str_results_file" <<'PY'
import sys
import unicodedata


def n_width(str_text):
    return sum(2 if unicodedata.east_asian_width(str_char) in ("W", "F") else 1
               for str_char in str_text)


with open(sys.argv[1], encoding="utf-8") as h_file:
    # 只切前两列：说明列若含制表符，不能把它挤成多列后被静默截断。
    v_rows = [str_line.rstrip("\n").split("\t", 2)
              for str_line in h_file if str_line.strip()]
v_rows.insert(0, ["结果", "检查项", "说明"])
n_col0 = max(n_width(v_row[0]) for v_row in v_rows)
n_col1 = max(n_width(v_row[1]) for v_row in v_rows)
for v_row in v_rows:
    print(v_row[0] + " " * (n_col0 - n_width(v_row[0]) + 2)
          + v_row[1] + " " * (n_col1 - n_width(v_row[1]) + 2)
          + v_row[2])
PY
  else
    cat "$str_results_file"
  fi
}

k_uid="$(id -u)"
k_user_name="$(id -un)"

find_unit_file() {
  local str_candidate=""
  if command -v systemctl >/dev/null 2>&1; then
    str_candidate="$(timeout 5 systemctl show -p FragmentPath --value "$k_unit" 2>/dev/null || true)"
    if [ -n "$str_candidate" ] && [ -f "$str_candidate" ]; then
      printf '%s\n' "$str_candidate"; return 0
    fi
  fi
  for str_candidate in "/etc/systemd/system/$k_unit" "/run/systemd/system/$k_unit" \
                       "/usr/lib/systemd/system/$k_unit" "/lib/systemd/system/$k_unit"; do
    if [ -f "$str_candidate" ]; then printf '%s\n' "$str_candidate"; return 0; fi
  done
  return 1
}

unit_value() {
  local str_key="$1"
  if command -v systemctl >/dev/null 2>&1; then
    local str_show=""
    str_show="$(timeout 5 systemctl show -p "$str_key" --value "$k_unit" 2>/dev/null || true)"
    if [ -n "$str_show" ]; then printf '%s\n' "$str_show"; return 0; fi
  fi
  [ -n "$str_unit_file" ] || return 1
  grep -m1 -E "^$str_key=" "$str_unit_file" 2>/dev/null | cut -d= -f2- \
    | sed -e 's/^"//' -e 's/"$//'
}

is_enabled() {
  local str_out="" str_link=""
  if command -v systemctl >/dev/null 2>&1; then
    str_out="$(timeout 5 systemctl is-enabled "$k_unit" 2>/dev/null || true)"
    if [ "$str_out" = "enabled" ] || [ "$str_out" = "enabled-runtime" ]; then
      return 0
    fi
    if [ -n "$str_out" ] && [ "$str_out" != "not-found" ]; then
      return 1
    fi
  fi
  for str_link in "/etc/systemd/system/multi-user.target.wants/$k_unit" \
                  "/etc/systemd/system/graphical.target.wants/$k_unit"; do
    [ -L "$str_link" ] && return 0
  done
  return 1
}

str_unit_file="$(find_unit_file 2>/dev/null || true)"
if [ -n "$str_unit_file" ]; then
  str_unit_path_note="$str_unit_file"
else
  str_unit_path_note="未找到单元文件"
fi

if [ -z "$str_service_user" ]; then
  str_service_user="$(unit_value User 2>/dev/null || true)"
  [ -n "$str_service_user" ] || str_service_user="sp-worker"
fi
if [ -z "$str_workdir" ]; then
  str_workdir="$(unit_value WorkingDirectory 2>/dev/null || true)"
  str_workdir="$(printf '%s' "$str_workdir" | sed 's/^-//')"
  [ -n "$str_workdir" ] || str_workdir="/var/lib/sp-worker"
fi
if [ -z "$str_env_file" ]; then
  str_env_raw="$(unit_value EnvironmentFile 2>/dev/null || true)"
  str_env_file="$(printf '%s' "$str_env_raw" | awk '{print $1}')"
  str_env_file="$(printf '%s' "$str_env_file" | sed 's/^-//')"
fi
if [ -z "$str_tls_cert" ] && [ -n "$str_env_file" ] && [ -r "$str_env_file" ]; then
  str_tls_cert="$(grep -m1 -E '^[[:space:]]*(export[[:space:]]+)?TLS_CERT=' "$str_env_file" 2>/dev/null \
    | sed -E 's/^[[:space:]]*(export[[:space:]]+)?TLS_CERT=//; s/^"//; s/"$//' || true)"
fi
if [ -z "$str_tls_key" ] && [ -n "$str_env_file" ] && [ -r "$str_env_file" ]; then
  str_tls_key="$(grep -m1 -E '^[[:space:]]*(export[[:space:]]+)?TLS_KEY=' "$str_env_file" 2>/dev/null \
    | sed -E 's/^[[:space:]]*(export[[:space:]]+)?TLS_KEY=//; s/^"//; s/"$//' || true)"
fi

b_can_service=0
str_switch_method=""
if id "$str_service_user" >/dev/null 2>&1; then
  if [ "$k_uid" -eq 0 ] && command -v runuser >/dev/null 2>&1; then
    if runuser -u "$str_service_user" -- true >/dev/null 2>&1; then
      b_can_service=1; str_switch_method="runuser"
    fi
  elif [ "$k_user_name" = "$str_service_user" ]; then
    b_can_service=1; str_switch_method="current-user"
  elif command -v sudo >/dev/null 2>&1; then
    if sudo -n -u "$str_service_user" -- true >/dev/null 2>&1; then
      b_can_service=1; str_switch_method="sudo -n"
    fi
  fi
fi

str_service_home="$(getent passwd "$str_service_user" 2>/dev/null | cut -d: -f6 || true)"
str_probe_pythonpath=""

run_as_service() {
  if [ "$str_switch_method" = "runuser" ]; then
    runuser -u "$str_service_user" -- env PYTHONDONTWRITEBYTECODE=1 HOME="$str_service_home" PYTHONPATH="$str_probe_pythonpath" "$@"
  elif [ "$str_switch_method" = "sudo -n" ]; then
    sudo -n -u "$str_service_user" -- env PYTHONDONTWRITEBYTECODE=1 HOME="$str_service_home" PYTHONPATH="$str_probe_pythonpath" "$@"
  else
    env PYTHONDONTWRITEBYTECODE=1 HOME="$str_service_home" PYTHONPATH="$str_probe_pythonpath" "$@"
  fi
}

# —— 1. 服务账号 ——
if ! id "$str_service_user" >/dev/null 2>&1; then
  record FAIL "服务账号 $str_service_user" "账号不存在"
else
  n_uid="$(id -u "$str_service_user")"
  str_groups="$(id -G "$str_service_user" 2>/dev/null || true)"
  if [ "$n_uid" -eq 0 ]; then
    record FAIL "服务账号 $str_service_user" "uid=0（禁止以 root 运行 Worker）"
  else
    record PASS "服务账号 $str_service_user" "uid=$n_uid，非 root"
  fi
  case " $str_groups " in
    *" 0 "*) record WARN "服务账号附加组" "包含 root 组（$str_groups）" ;;
    *) record PASS "服务账号附加组" "不含 root 组" ;;
  esac
  if [ -n "$str_service_home" ] && [ -d "$str_service_home" ]; then
    record PASS "服务账号 HOME" "$str_service_home 存在"
  else
    record WARN "服务账号 HOME" "未设置或不存在（Worker 不依赖 HOME，但部分 Python 工具会写缓存）"
  fi
fi
if [ "$k_uid" -eq 0 ]; then
  record INFO "执行身份" "root（使用 runuser 切换到服务账号做实际探针）"
elif [ "$k_user_name" = "$str_service_user" ]; then
  record INFO "执行身份" "当前即服务账号 $str_service_user"
else
  record INFO "执行身份" "当前 $k_user_name；切换到 $str_service_user 的方式：${str_switch_method:-无（账号不存在或不可切换）}"
fi

# —— 2. systemd 单元 ——
if [ -z "$str_unit_file" ]; then
  record FAIL "systemd 单元 $k_unit" "$str_unit_path_note"
else
  record PASS "systemd 单元 $k_unit" "$str_unit_path_note"
  if is_enabled; then
    record PASS "单元已 enable" "$k_unit"
  else
    record FAIL "单元已 enable" "systemctl is-enabled 非 enabled 且无 wants 链接"
  fi
  str_unit_user="$(unit_value User 2>/dev/null || true)"
  if [ -n "$str_unit_user" ]; then
    if [ "$str_unit_user" = "root" ] || [ "$str_unit_user" = "0" ]; then
      record FAIL "单元 User=" "root（必须使用独立服务账号）"
    elif [ "$str_unit_user" != "$str_service_user" ]; then
      record WARN "单元 User=" "$str_unit_user（与探针 --service-user=$str_service_user 不同）"
    else
      record PASS "单元 User=" "$str_unit_user"
    fi
  else
    record FAIL "单元 User=" "未设置（服务将以 root 运行）"
  fi
  str_unit_wd="$(unit_value WorkingDirectory 2>/dev/null || true)"
  str_unit_wd="$(printf '%s' "$str_unit_wd" | sed 's/^-//')"
  if [ -n "$str_unit_wd" ] && [ "$str_unit_wd" != "$str_workdir" ]; then
    record WARN "单元 WorkingDirectory=" "$str_unit_wd（与探针 --workdir=$str_workdir 不同）"
  fi
  if [ "$(unit_value PrivateNetwork 2>/dev/null || true)" = "yes" ]; then
    record FAIL "单元 PrivateNetwork=" "yes（会同时切断任务 API 与数据传输，Worker 单元禁止）"
  else
    record PASS "单元 PrivateNetwork=" "未启用（Worker 主进程需要网络）"
  fi
  if [ "$(unit_value PrivateTmp 2>/dev/null || true)" = "yes" ]; then
    record PASS "单元 PrivateTmp=" "yes（缩小共享 /tmp 暴露）"
  else
    record WARN "单元 PrivateTmp=" "非 yes（残留共享 /tmp 风险，worker/README.md 建议启用）"
  fi
  if [ "$(unit_value NoNewPrivileges 2>/dev/null || true)" = "yes" ]; then
    record PASS "单元 NoNewPrivileges=" "yes"
  else
    record WARN "单元 NoNewPrivileges=" "非 yes"
  fi
  str_exec="$(unit_value ExecStart 2>/dev/null || true)"
  str_exec="$(printf '%s' "$str_exec" | sed 's/^[-@+!]*//')"
  str_exec_bin="$(printf '%s' "$str_exec" | awk '{print $1}')"
  if [ -z "$str_exec_bin" ]; then
    record FAIL "单元 ExecStart=" "未设置"
  elif [ -x "$str_exec_bin" ]; then
    record PASS "单元 ExecStart=" "$str_exec_bin 可执行"
  else
    record FAIL "单元 ExecStart=" "$str_exec_bin 不存在或不可执行"
  fi
  str_unit_envfile="$(unit_value EnvironmentFile 2>/dev/null || true)"
  if [ -n "$str_unit_envfile" ]; then
    for str_candidate in $str_unit_envfile; do
      str_candidate="$(printf '%s' "$str_candidate" | sed 's/^-//')"
      [ -n "$str_candidate" ] || continue
      if [ ! -f "$str_candidate" ]; then
        record FAIL "EnvironmentFile" "$str_candidate 不存在"
        continue
      fi
      str_stat="$(stat -c '%a %U %G' "$str_candidate" 2>/dev/null || true)"
      read -r str_mode str_owner str_group <<<"$str_stat"
      case "$str_mode" in
        ''|*[!0-7]*) record WARN "EnvironmentFile 权限" "$str_candidate stat 无法读取"; continue ;;
      esac
      n_mode=$((8#$str_mode))
      if (( n_mode & 63 )); then
        record FAIL "EnvironmentFile 权限" "$str_candidate mode=$str_mode（组/其他有权限；文档要求 0600）"
      elif [ "$str_owner" != "root" ]; then
        record WARN "EnvironmentFile 属主" "$str_candidate $str_owner:$str_group（文档要求 root:root 0600）"
      elif [ "$str_mode" != "600" ]; then
        record WARN "EnvironmentFile 权限" "$str_candidate mode=$str_mode（文档要求 0600）"
      else
        record PASS "EnvironmentFile 权限" "$str_candidate root:root 0600"
      fi
    done
  else
    record WARN "EnvironmentFile" "单元未声明（凭据必须经受保护注入，不得写入命令行）"
  fi
  if command -v systemctl >/dev/null 2>&1; then
    str_active="$(timeout 5 systemctl is-active "$k_unit" 2>/dev/null || true)"
    if [ "$str_active" = "active" ]; then
      record PASS "单元运行状态" "active"
    else
      record WARN "单元运行状态" "$str_active（探针不启动服务）"
    fi
  fi
fi

# —— 3. Python 与 venv ——
if ! command -v python3 >/dev/null 2>&1; then
  record FAIL "python3" "命令不存在"
else
  str_py_ver="$(python3 -c 'import sys; print("%d.%d.%d" % sys.version_info[:3])' 2>/dev/null || true)"
  if python3 -c 'import sys; raise SystemExit(0 if sys.version_info >= (3, 10) else 1)' 2>/dev/null; then
    record PASS "python3 版本" "$str_py_ver（>=3.10）"
  else
    record FAIL "python3 版本" "$str_py_ver（<3.10，pyproject requires-python 不满足）"
  fi
  if python3 -c 'import venv, ensurepip; print("ok")' >/dev/null 2>&1; then
    record PASS "venv/ensurepip" "python3 -m venv 可用"
  elif python3 -c 'import venv' >/dev/null 2>&1; then
    record WARN "venv/ensurepip" "venv 可导入但 ensurepip 不可用（离线安装可能失败）"
  else
    record FAIL "venv/ensurepip" "python3 -m venv 不可用"
  fi
  b_worker_import=0
  if [ "$b_can_service" -eq 1 ]; then
    if run_as_service python3 -c 'import sp_worker' >/dev/null 2>&1; then
      b_worker_import=1
      record PASS "Worker 包导入" "服务账号可 import sp_worker（已安装）"
    else
      str_probe_pythonpath="$k_repo_root/worker"
      if run_as_service python3 -c 'import sp_worker' >/dev/null 2>&1; then
        b_worker_import=1
        record WARN "Worker 包导入" "仅源码树 $k_repo_root/worker 可导入；目标机应安装 sp-worker 包"
      else
        record FAIL "Worker 包导入" "服务账号无法 import sp_worker（systemd 单元无法运行）"
      fi
    fi
  else
    record FAIL "Worker 包导入" "无法切换到服务账号 $str_service_user，未验证"
  fi
  if [ "$b_worker_import" -eq 1 ] && [ "$b_can_service" -eq 1 ]; then
    if run_as_service python3 -c 'import requests; print("ok")' >/dev/null 2>&1; then
      record PASS "Python 依赖 requests" "可导入"
    else
      record WARN "Python 依赖 requests" "不可导入（SDK/Worker 运行需要）"
    fi
    if run_as_service python3 -c 'import pyarrow, pandas; print("ok")' >/dev/null 2>&1; then
      record PASS "QC 依赖 pyarrow/pandas" "可导入"
    else
      record WARN "QC 依赖 pyarrow/pandas" "不可导入（QC/LeRobot 转换需要，基础转换可运行）"
    fi
  fi
fi

# —— 4. 沙箱隔离（按 worker/sp_worker/sandbox.py 的实际实现核对）——
if [ "$b_skip_sandbox" -eq 1 ]; then
  record SKIP "沙箱实际探测" "--no-sandbox-probe（不算通过）"
else
  if [ "$b_can_service" -ne 1 ]; then
    record FAIL "沙箱实际探测" "无法切换到服务账号 $str_service_user；不能以当前用户替代"
  else
    if ! run_as_service sh -c 'command -v unshare >/dev/null 2>&1'; then
      record FAIL "unshare 可用" "服务账号 PATH 中找不到 unshare"
    else
      str_unshare_path="$(run_as_service sh -c 'command -v unshare' 2>/dev/null || true)"
      record PASS "unshare 可用" "$str_unshare_path"
      str_landlock="$(run_as_service python3 -c 'import ctypes; libc=ctypes.CDLL("libc.so.6"); print(int(libc.syscall(444,0,0,1)))' 2>/dev/null || true)"
      case "$str_landlock" in
        ''|*[!0-9]*) record FAIL "Landlock ABI" "无法查询（内核不支持 Landlock）" ;;
        *) if [ "$str_landlock" -ge 3 ]; then
             record PASS "Landlock ABI" "$str_landlock（>=3）"
           else
             record FAIL "Landlock ABI" "$str_landlock（需要 >=3；worker/sandbox_child.py 最低 ABI 3）"
           fi ;;
      esac
      if run_as_service python3 -c 'import ctypes,sys; libc=ctypes.CDLL("libc.so.6", use_errno=True); sys.exit(0 if libc.prctl(4,0,0,0,0)==0 and libc.prctl(3,0,0,0,0)==0 else 1)' >/dev/null 2>&1; then
        record PASS "PR_SET_DUMPABLE=0" "prctl 设置并读回成功"
      else
        record FAIL "PR_SET_DUMPABLE=0" "prctl 不可用或读回非 0"
      fi
      str_probe_dir="$(run_as_service mktemp -d /tmp/sp-deploy-probe-XXXXXX 2>/dev/null || true)"
      if [ -z "$str_probe_dir" ]; then
        record FAIL "沙箱工作目录" "服务账号无法在 /tmp 创建探测目录"
      else
        if run_as_service env PYTHONPATH="$k_repo_root/worker" timeout 20 unshare --user --map-root-user --net \
             python3 -m sp_worker.sandbox_child --probe "$str_probe_dir" >/dev/null 2>"$str_probe_err"; then
          record PASS "unshare+Landlock 实际探测" "worker.sandbox_child --probe 成功（含 /tmp、/dev/shm、/etc/passwd 与 /etc/sp 拒绝、lo-only）"
        else
          str_probe_tail="$(tail -n 3 "$str_probe_err" 2>/dev/null | tr '\n' ' ' || true)"
          record FAIL "unshare+Landlock 实际探测" "$str_probe_tail"
        fi
        run_as_service rm -rf "$str_probe_dir" >/dev/null 2>&1 || true
        str_probe_dir=""
      fi
    fi
  fi
  if command -v bwrap >/dev/null 2>&1; then
    record INFO "bubblewrap" "$(command -v bwrap)（当前 Worker 不使用 bwrap；仅记录）"
  else
    record INFO "bubblewrap" "未安装（当前 Worker 不使用 bwrap；不作为失败）"
  fi
  str_seccomp="$(awk -F'[:[:space:]]+' '/^Seccomp:/ {print $2; exit}' /proc/self/status 2>/dev/null || true)"
  record INFO "seccomp" "$str_seccomp（当前 Worker 不依赖 seccomp；仅记录）"
fi

# —— 5. 工作目录与磁盘 ——
if [ ! -d "$str_workdir" ]; then
  record FAIL "工作目录" "$str_workdir 不存在"
else
  if [ "$b_can_service" -ne 1 ]; then
    record FAIL "工作目录可写" "无法切换到服务账号 $str_service_user，未验证"
  elif run_as_service test -w "$str_workdir"; then
    record PASS "工作目录可写" "$str_workdir"
  else
    record FAIL "工作目录可写" "$str_workdir 对 $str_service_user 不可写"
  fi
fi

check_disk() {
  local str_path="$1" str_label="$2" str_df="" n_avail_kb="" n_total_kb=""
  [ -d "$str_path" ] || { record FAIL "$str_label 磁盘" "$str_path 不存在"; return; }
  str_df="$(df -Pk "$str_path" 2>/dev/null | awk 'NR==2 {print $4" "$2}')"
  read -r n_avail_kb n_total_kb <<<"$str_df"
  if [ -z "$n_avail_kb" ] || [ -z "$n_total_kb" ]; then
    record WARN "$str_label 磁盘" "df 无法读取 $str_path"
    return
  fi
  local n_avail_gb=$(( n_avail_kb / 1024 / 1024 ))
  if (( n_avail_kb < n_min_free_gb * 1024 * 1024 )); then
    record FAIL "$str_label 磁盘余量" "可用 $n_avail_gb GiB < $n_min_free_gb GiB（$str_path）"
  else
    record PASS "$str_label 磁盘余量" "可用 $n_avail_gb GiB >= $n_min_free_gb GiB（$str_path）"
  fi
  local n_inode_avail="" n_inode_total=""
  read -r n_inode_avail n_inode_total < <(df -Pi "$str_path" 2>/dev/null | awk 'NR==2 {print $4" "$2}')
  if [ -n "$n_inode_avail" ] && [ -n "$n_inode_total" ] && [ "$n_inode_total" -gt 0 ]; then
    if (( n_inode_avail * 100 / n_inode_total < 5 )); then
      record WARN "$str_label inode" "可用 $n_inode_avail/$n_inode_total（<5%）"
    else
      record PASS "$str_label inode" "可用 $n_inode_avail/$n_inode_total"
    fi
  fi
}
if [ -d "$str_workdir" ]; then check_disk "$str_workdir" "工作目录"; fi
if [ -n "$str_storage_root" ]; then
  if [ -d "$str_storage_root" ]; then
    if [ "$b_can_service" -eq 1 ] && run_as_service test -w "$str_storage_root"; then
      record PASS "存储根目录可写" "$str_storage_root"
    else
      record FAIL "存储根目录可写" "$str_storage_root 对 $str_service_user 不可写"
    fi
    check_disk "$str_storage_root" "存储根目录"
  else
    record FAIL "存储根目录" "$str_storage_root 不存在"
  fi
fi

# —— 6. TLS 证书与私钥 ——
if [ -z "$str_tls_cert" ] && [ -z "$str_tls_key" ]; then
  record WARN "TLS 证书/私钥" "未指定且 EnvironmentFile 未发现 TLS_CERT/TLS_KEY；本次未验证（Worker 主机可无服务端证书）"
elif [ -z "$str_tls_cert" ] || [ -z "$str_tls_key" ]; then
  record FAIL "TLS 证书/私钥" "只提供了一项（cert='$str_tls_cert' key='$str_tls_key'）"
else
  for str_kind in CERT KEY; do
    if [ "$str_kind" = "CERT" ]; then str_file="$str_tls_cert"; else str_file="$str_tls_key"; fi
    if [ ! -f "$str_file" ]; then
      record FAIL "TLS $str_kind" "$str_file 不存在"
      continue
    fi
    if [ "$b_can_service" -eq 1 ] && ! run_as_service test -r "$str_file"; then
      record FAIL "TLS $str_kind 可读" "$str_file 对 $str_service_user 不可读"
      continue
    fi
    str_stat="$(stat -c '%a %U %G' "$str_file" 2>/dev/null || true)"
    read -r str_mode str_owner str_group <<<"$str_stat"
    case "$str_mode" in
      ''|*[!0-7]*) record FAIL "TLS $str_kind 权限" "$str_file stat 无法读取"; continue ;;
    esac
    n_mode=$((8#$str_mode))
    if [ "$str_kind" = "KEY" ]; then
      if (( n_mode & 63 )); then
        record FAIL "TLS KEY 权限" "$str_file mode=$str_mode（组/其他可访问；必须 0600）"
      elif [ "$str_owner" != "root" ] && [ "$str_owner" != "$str_service_user" ]; then
        record FAIL "TLS KEY 属主" "$str_file $str_owner:$str_group（应为 root 或 $str_service_user）"
      else
        record PASS "TLS KEY 权限" "$str_file $str_mode $str_owner:$str_group"
      fi
    else
      if (( n_mode & 2 )); then
        record FAIL "TLS CERT 权限" "$str_file mode=$str_mode（其他用户可写）"
      else
        record PASS "TLS CERT 可读" "$str_file mode=$str_mode $str_owner:$str_group"
      fi
    fi
  done
  if command -v openssl >/dev/null 2>&1; then
    if timeout 10 openssl x509 -in "$str_tls_cert" -noout -checkend 0 >/dev/null 2>&1; then
      record PASS "TLS 证书有效期" "当前未过期"
      if ! timeout 10 openssl x509 -in "$str_tls_cert" -noout -checkend 2592000 >/dev/null 2>&1; then
        record WARN "TLS 证书有效期" "30 天内到期"
      fi
    else
      record FAIL "TLS 证书有效期" "已过期或无法解析 $str_tls_cert"
    fi
    str_cert_pub="$(timeout 10 openssl x509 -in "$str_tls_cert" -noout -pubkey 2>/dev/null || true)"
    str_key_pub="$(timeout 10 openssl pkey -in "$str_tls_key" -pubout 2>/dev/null || true)"
    if [ -n "$str_cert_pub" ] && [ "$str_cert_pub" = "$str_key_pub" ]; then
      record PASS "TLS 证书/私钥配对" "公钥一致"
    elif [ -z "$str_key_pub" ]; then
      record WARN "TLS 证书/私钥配对" "私钥无法在非交互下读取（可能加密），未验证配对"
    else
      record FAIL "TLS 证书/私钥配对" "公钥不一致"
    fi
  else
    record WARN "TLS 证书解析" "缺少 openssl，未验证有效期与配对"
  fi
fi

# —— 7. /proc/sys 关键项 ——
check_sysctl() {
  local str_path="$1" str_label="$2" str_expect="$3" str_bad_status="$4" str_bad_detail="$5"
  local str_file="" str_val=""
  str_file="/proc/sys/$(printf '%s' "$str_path" | tr '.' '/')"
  if [ ! -f "$str_file" ]; then
    record WARN "$str_label" "$str_path 不存在（内核版本差异）"
    return
  fi
  str_val="$(cat "$str_file" 2>/dev/null || true)"
  if [ "$str_val" = "$str_expect" ]; then
    record PASS "$str_label" "$str_path=$str_val"
  else
    record "$str_bad_status" "$str_label" "$str_path=$str_val（$str_bad_detail）"
  fi
}
if [ -f /proc/sys/kernel/unprivileged_userns_clone ]; then
  check_sysctl "kernel.unprivileged_userns_clone" "unprivileged userns" "1" "FAIL" "必须为 1"
else
  record WARN "unprivileged userns" "kernel.unprivileged_userns_clone 不存在（内核版本差异）"
fi
str_max_userns="$(cat /proc/sys/user/max_user_namespaces 2>/dev/null || true)"
if [ -n "$str_max_userns" ] && [ "$str_max_userns" -gt 0 ]; then
  record PASS "max_user_namespaces" "user.max_user_namespaces=$str_max_userns"
else
  record FAIL "max_user_namespaces" "user.max_user_namespaces=$str_max_userns（必须 >0；空值表示缺失）"
fi
str_apparmor="$(cat /proc/sys/kernel/apparmor_restrict_unprivileged_userns 2>/dev/null || true)"
if [ -z "$str_apparmor" ]; then
  record INFO "AppArmor userns 限制" "无该 sysctl（旧内核/未启用）"
elif [ "$str_apparmor" = "0" ]; then
  record PASS "AppArmor userns 限制" "apparmor_restrict_unprivileged_userns=0"
else
  record WARN "AppArmor userns 限制" "apparmor_restrict_unprivileged_userns=$str_apparmor（以实际 unshare 探针为准）"
fi
str_ptrace="$(cat /proc/sys/kernel/yama/ptrace_scope 2>/dev/null || true)"
if [ -n "$str_ptrace" ]; then
  if [ "$str_ptrace" -ge 1 ]; then
    record PASS "Yama ptrace_scope" "kernel.yama.ptrace_scope=$str_ptrace"
  else
    record WARN "Yama ptrace_scope" "kernel.yama.ptrace_scope=0（同 UID 调试面更大；PR_SET_DUMPABLE 仍生效）"
  fi
fi
for str_file in /proc/sys/fs/protected_hardlinks /proc/sys/fs/protected_symlinks; do
  if [ -f "$str_file" ]; then
    str_val="$(cat "$str_file" 2>/dev/null || true)"
    if [ "$str_val" = "1" ]; then
      record PASS "fs.$(basename "$str_file")" "$str_val"
    else
      record WARN "fs.$(basename "$str_file")" "$str_val（建议 1）"
    fi
  fi
done

# —— 8. 可选工具（当前实现不使用，但影响验收脚本可执行性）——
if command -v openssl >/dev/null 2>&1; then
  record INFO "openssl" "$(openssl version 2>/dev/null | head -1)"
else
  record WARN "openssl" "缺失（TLS 冒烟/证书检查需要）"
fi
if command -v systemctl >/dev/null 2>&1; then
  record INFO "systemd" "$(timeout 5 systemctl --version 2>/dev/null | head -1 || true)"
else
  record WARN "systemd" "systemctl 不存在（本机可能不是 systemd 主机）"
fi

# —— 汇总 ——
echo
echo "================ 目标主机部署探针 ================"
echo "单元: $k_unit；服务账号: $str_service_user；工作目录: $str_workdir"
print_results_table
echo "--------------------------------------------------"
echo "合计：PASS=$n_pass FAIL=$n_fail WARN=$n_warn SKIP=$n_skip INFO=$n_info"
if [ "$n_fail" -gt 0 ]; then
  echo "结果：FAIL（存在 $n_fail 项未满足；本机不能作为严格沙箱目标主机）"
  exit 1
fi
echo "结果：PASS（无 FAIL；WARN/SKIP 仍须人工确认，不能据此宣称 G4 已验收）"
exit 0
