"""引擎引导客户端：经 storage-server 的引导子命令操作分布式引擎。

- 存储后端是唯一的分布式引擎（Raft + RocksDB + ChunkStore），不接外部数据库。
- 管理操作直接调用引擎的离线引导子命令，写入引擎本地状态机，不经网络。
- 二进制来源：--server-bin > SP_SERVER_BIN > 仓库 build/storage-server。
- 数据目录来源：--storage-root > STORAGE_ROOT。
- 服务运行期间引擎持有实例锁，引导会被拒绝；管理操作须在服务停止时执行，口径见
  docs/distributed-operations.md。
"""

from __future__ import annotations

import json
import os
import re
import subprocess
from pathlib import Path
from typing import Dict, List

from .common import AdminError, get_logger, resolve_storage_root

kServerBinEnv = "SP_SERVER_BIN"
kDefaultServerRelPath = Path("build") / "storage-server"

# 子进程环境只传精确白名单。透传整个 os.environ 时，shell 里导出的
# SP_BOOTSTRAP_TOKEN 会随环境进入引擎，使 `token issue` 签发一个已知令牌、
# 甚至恢复已吊销的值。这里只继承引擎集群与本地化真正需要的变量。
k_inherit_env_names = (
    "PATH",
    "LANG",
    "LC_ALL",
    "LC_CTYPE",
    "TZ",
    "CLUSTER_ID",
    "NODE_ID",
    "CLUSTER_NODES",
    "CLUSTER_NODE_ENDPOINTS",
    "NODE_RPC_ADDRESS",
    "NODE_RPC_PORT",
    "CLUSTER_CA_CERT",
    "NODE_CERT",
    "NODE_KEY",
)


def _bootstrap_env(str_storage_root: str) -> Dict[str, str]:
    """构造引导子进程环境：精确白名单加解析后的 STORAGE_ROOT。

    Args:
        str_storage_root: 已解析的数据目录绝对路径。

    Returns:
        传给引擎子进程的环境变量映射。

    Note:
        USER/LOGNAME 由当前运行账号解析后设置，供既有运维审计使用，不继承 shell 里
        任意指定的值。不继承 SP_BOOTSTRAP_TOKEN、密码/令牌、代理、LD_*、PYTHONPATH
        与 failpoint。

        SP_ADMIN_LD_LIBRARY_PATH 是唯一例外：第三方依赖装在非系统前缀时，引导子进程
        需要它，因此只映射这一个固定变量名到 LD_LIBRARY_PATH。
    """

    map_env = {str_key: os.environ[str_key] for str_key in k_inherit_env_names
               if str_key in os.environ}
    # 显式 opt-in：gRPC/RocksDB 等第三方库装在非系统前缀时，子进程必须能找到。
    # 只认这一个固定变量名，不继承 shell 里任意的 LD_*。
    str_ld_path = os.environ.get("SP_ADMIN_LD_LIBRARY_PATH")
    if str_ld_path:
        map_env["LD_LIBRARY_PATH"] = str_ld_path
    map_env["STORAGE_ROOT"] = str_storage_root
    try:
        import pwd

        str_user = pwd.getpwuid(os.getuid()).pw_name
    except (ImportError, KeyError, OSError):
        str_user = os.environ.get("USER") or os.environ.get("LOGNAME") or ""
    if str_user:
        map_env["USER"] = str_user
        map_env["LOGNAME"] = str_user
    return map_env


def resolve_server_bin(opt_bin: str | None) -> Path:
    """定位 storage-server 二进制。

    Args:
        opt_bin: --server-bin 的取值；为空时回落到 SP_SERVER_BIN 与仓库 build/。

    Returns:
        二进制的绝对路径。

    Raises:
        AdminError: 路径不是普通文件。
    """

    if opt_bin:
        path_bin = Path(opt_bin).expanduser()
    elif os.environ.get(kServerBinEnv):
        path_bin = Path(os.environ[kServerBinEnv]).expanduser()
    else:
        path_bin = Path(__file__).resolve().parents[2] / kDefaultServerRelPath
    if not path_bin.is_file():
        raise AdminError(
            f"未找到 storage-server 二进制：{path_bin}（请先 cmake --build build，"
            f"或用 --server-bin / {kServerBinEnv} 指定）")
    return path_bin.resolve()


def run_bootstrap(v_argv: List[str], str_storage_root: str | None,
                  opt_server_bin: str | None = None,
                  opt_stdin: str | None = None,
                  n_allow_exit: int = 0) -> str:
    """运行 `storage-server bootstrap-*`，返回 stdout。

    Args:
        v_argv: 传给二进制的子命令与参数，如 ["inspect-state"]。
        str_storage_root: 数据目录；None 时按 STORAGE_ROOT 解析。
        opt_server_bin: 二进制路径覆盖；None 时按优先级解析。
        opt_stdin: 需要从 stdin 传入的正文，如迁移清单；无则 None。
        n_allow_exit: 除 0 之外额外接受的退出码，默认只接受 0。

    Returns:
        子进程 stdout。

    Raises:
        AdminError: 二进制缺失、无法执行，或退出码不在接受范围内。

    Note:
        引导写入引擎本地状态机，不经网络。令牌明文不作为命令行参数传递，避免进入
        shell history 与 /proc/<pid>/cmdline；签发时由引擎生成并经 stdout 返回。
        子进程环境是精确白名单，父进程导出的 SP_BOOTSTRAP_TOKEN 不会泄漏进来。

        n_allow_exit 只用于只读诊断：inspect-state 在成员漂移（CLUSTER_NODES 与已提交
        conf 不一致）等检测完成但现场异常的情况下以退出码 2 结束，输出分项仍然完整。
        退出码 1（检测未完成）始终失败。
    """
    path_bin = resolve_server_bin(opt_server_bin)
    path_root = resolve_storage_root(str_storage_root)
    try:
        res = subprocess.run(
            [str(path_bin), *v_argv],
            env=_bootstrap_env(str(path_root)),
            input=opt_stdin,
            capture_output=True, text=True, check=False)
    except OSError as exc:
        raise AdminError(f"无法执行 {path_bin}：{exc}") from None
    if res.returncode != 0 and res.returncode != n_allow_exit:
        str_detail = (res.stderr or res.stdout or "").strip() or f"退出码 {res.returncode}"
        raise AdminError(f"引擎引导失败（{' '.join(v_argv)}）：{str_detail}")
    get_logger().debug("执行 %s，返回 %d 字节", " ".join(v_argv), len(res.stdout))
    return res.stdout


class QueuedResult:
    """改状态引导子命令的结构化入队结果。

    - str_status：固定 "QUEUED"，表示成功入队，不代表已生效。
    - str_admin_op_id：主命令的去重键。
    - opt_queue_seq：主命令的本地队列序号，缺失时为 None。
    - v_commands：全部依赖命令的 [{admin_op_id, queue_seq, action}]，创建用户时多于一条。
    - map_targets / map_extra：目标 ID 与其它字段（如令牌明文、feature 名）。
    - str_warning：底层告警，脱敏后转发，不得吞掉。
    """

    def __init__(self, js_result: dict, str_stdout: str):
        self.js_result = js_result
        self.str_stdout = str_stdout
        self.str_status = str(js_result.get("status", ""))
        self.v_commands = list(js_result.get("commands") or [])
        self.map_targets = dict(js_result.get("targets") or {})
        self.str_warning = str(js_result.get("warning") or "")
        self.map_extra = {str_key: js_value for str_key, js_value in js_result.items()
                          if str_key not in ("status", "commands", "targets", "warning",
                                             "command_count")}

    @property
    def str_admin_op_id(self) -> str:
        return str(self.js_result.get("admin_op_id", ""))

    @property
    def opt_queue_seq(self):
        js_seq = self.js_result.get("queue_seq")
        return int(js_seq) if isinstance(js_seq, int) else None


def run_bootstrap_json(v_argv: List[str], str_storage_root: str | None,
                       opt_server_bin: str | None = None,
                       opt_stdin: str | None = None):
    """以 `--json` 运行改状态引导子命令，解析结构化入队结果。

    Args:
        v_argv: 传给二进制的子命令与参数。
        str_storage_root: 数据目录；None 时按 STORAGE_ROOT 解析。
        opt_server_bin: 二进制路径覆盖。
        opt_stdin: 需要从 stdin 传入的正文。

    Returns:
        (obj_result, str_stdout, str_stderr)。obj_result 非空表示引擎给出了结果协议
        （status/admin_op_id/queue_seq/commands）。

    Raises:
        AdminError: 二进制缺失、无法执行，或退出码非 0。

    Note:
        obj_result 为 None 表示旧二进制没有结果协议：它忽略未知的 --json 并照旧输出
        人类可读文本。调用方必须输出"无法确认生效状态"，不推定已生效。
    """

    path_bin = resolve_server_bin(opt_server_bin)
    path_root = resolve_storage_root(str_storage_root)
    try:
        res = subprocess.run(
            [str(path_bin), *v_argv, "--json"],
            env=_bootstrap_env(str(path_root)),
            input=opt_stdin,
            capture_output=True, text=True, check=False)
    except OSError as exc:
        raise AdminError(f"无法执行 {path_bin}：{exc}") from None
    if res.returncode != 0:
        str_detail = (res.stderr or res.stdout or "").strip() or f"退出码 {res.returncode}"
        raise AdminError(f"引擎引导失败（{' '.join(v_argv)}）：{str_detail}")
    get_logger().debug("执行 %s --json，返回 %d 字节", " ".join(v_argv), len(res.stdout))
    js_parsed = parse_json_object(res.stdout)
    obj_result = js_parsed if (js_parsed is not None and "status" in js_parsed) else None
    return obj_result, res.stdout, res.stderr or ""


def parse_json_object(str_stdout: str):
    """取子命令 stdout 里第一个成行的 JSON 对象。

    Args:
        str_stdout: 子命令 stdout。

    Returns:
        解析出的字典；没有整行 JSON 对象时返回 None（旧二进制忽略 --json）。

    Note:
        只认"整行就是一个 JSON 对象"的输出，不从人类可读文本里猜字段：CLI 一律用结构化
        结果，不从自然语言告警推断状态。
    """

    for str_line in str_stdout.splitlines():
        str_line = str_line.strip()
        if not str_line.startswith("{"):
            continue
        try:
            js_parsed = json.loads(str_line)
        except json.JSONDecodeError:
            continue
        if isinstance(js_parsed, dict):
            return js_parsed
    return None


def sanitize_text(str_text: str) -> str:
    """脱敏转发底层输出：去掉控制字符，把长十六进制串替换为 <redacted>。

    Args:
        str_text: 底层子命令的告警或输出。

    Returns:
        可安全写入日志与终端的文本。

    Note:
        32/64 位十六进制串覆盖令牌、摘要与口令哈希，它们不能经模板告警进入日志与终端。
    """

    str_clean = "".join(c_char for c_char in str_text if c_char == "\n" or c_char >= " ")
    return re.sub(r"\b[0-9a-fA-F]{32,64}\b", "<redacted>", str_clean)


def parse_fields(str_stdout: str) -> Dict[str, str]:
    """解析引导输出的 `key: value` 行，首个冒号后全部内容为值。"""
    map_out: Dict[str, str] = {}
    for str_line in str_stdout.splitlines():
        if ": " in str_line:
            str_key, str_value = str_line.split(": ", 1)
            map_out[str_key.strip()] = str_value.strip()
    return map_out


def parse_rows(str_stdout: str) -> List[List[str]]:
    """解析空格分隔的多行表。

    Note:
        用于 list-projects、list-users 与 list-tokens 的输出。
    """
    return [str_line.split() for str_line in str_stdout.splitlines() if str_line.strip()]
