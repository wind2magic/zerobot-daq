"""离线管理队列的失败诊断与确认处置（两个子命令都须停机）。

- 确定性业务失败保留条目、写 blocked 诊断并停止自动重试；没有处置入口时该条目会永久
  堵住后续入队命令。
- `queue inspect`：只读列出本节点队列条目（序号 / op / 状态 / 原因码 / 入队与施加时间 /
  是否队首阻塞项），脱敏（不打印命令原文、口令、令牌明文或摘要原文），支持状态过滤与
  `--json`。
- `queue ack-failure --seq N`：确认处置 blocked / failed 条目。引擎在同一 sync 批次内
  归档失败结果并移除原条目与诊断；幂等，不改首次确认时间；pending / applied 与未知序号
  一律失败；不自动重试，不丢弃业务命令。
- 退出码：0 = 命令完成；非零 = 引擎拒绝或未完成，引擎诊断原文转发到 stderr；参数错误由
  argparse 或本模块以 2 退出。服务运行期间取不到实例锁，子命令以非零退出。
- 确认处置不等于业务成功：要完成原动作须修正条件后用新的 admin_op_id 重新入队，归档里
  写明该后续要求。
"""

from __future__ import annotations

from .common import AdminError
from .engine import run_bootstrap

# 与引擎 inspect-admin-queue 的 --status 取值集合一致（参数层即拒绝未知取值）。
k_allowed_states = ("pending", "applied", "failed", "blocked", "acked")


def _run(v_argv, args) -> str:
    return run_bootstrap(v_argv, getattr(args, "storage_root", None),
                         getattr(args, "server_bin", None))


def _print_passthrough(str_stdout: str) -> None:
    # 引擎输出已脱敏且机器可读：JSON 模式是一行 JSON 对象，人类可读模式是逐条 + 汇总。
    # CLI 不改写字段，改写会让 --json 与引擎口径漂移。
    str_text = str_stdout.strip()
    if str_text:
        print(str_text)


def cmd_queue_inspect(args) -> int:
    """只读列出本节点队列条目（须停机；脱敏）。"""

    v_argv = ["inspect-admin-queue"]
    for str_state in getattr(args, "status", None) or []:
        if str_state not in k_allowed_states:
            raise AdminError(f"非法状态过滤：{str_state!r}（允许：{'/'.join(k_allowed_states)}）")
        v_argv += ["--status", str_state]
    if getattr(args, "json", False):
        v_argv.append("--json")
    _print_passthrough(_run(v_argv, args))
    return 0


def cmd_queue_ack_failure(args) -> int:
    """确认处置 blocked/failed 条目（须停机；幂等；队列继续推进）。"""

    str_seq = str(getattr(args, "seq", "")).strip()
    if not str_seq.isdigit() or int(str_seq) <= 0:
        raise AdminError(f"--seq 必须是正整数序号（实际 {str_seq!r}）")
    v_argv = ["ack-admin-queue-failure", "--seq", str(int(str_seq))]
    str_op_id = (getattr(args, "admin_op_id", "") or "").strip()
    if str_op_id:
        v_argv += ["--admin-op-id", str_op_id]
    if getattr(args, "json", False):
        v_argv.append("--json")
    _print_passthrough(_run(v_argv, args))
    return 0
