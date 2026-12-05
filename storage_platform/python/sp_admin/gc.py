"""不可规范化 GC 墓碑的离线盘点与显式处置命令。

启用 `chunk_gc_v2` 后 GC 只消费 `chunkgc_pending/` 任务。`generation=0`、缺字段或副本
集合损坏的旧墓碑不能被规范化成清理任务（推断删除范围就会删错副本），也没有任何路径
消费它们，只能走「离线只读盘点 → 人工确认 → 显式处置」：

- 盘点：`storage-server inspect-state` 的 `chunk_gc_v2` 分项，只读且脱敏（chunk_id 只留
  前 8 位十六进制与长度，另附墓碑值摘要），并给出「可迁移但尚未迁移」的数量。
- 处置：把 `dispose_chunk_gc_tombstone`（cv=3）写入本节点队列（须停机），节点启动后经
  Raft 提交。apply 只接受不可规范化的墓碑并做完整值 CAS，写只读处置记录
  `chunkgc_disposed/<chunk_id>` 后删除墓碑；不删除任何块文件，也不构造清理任务。
- 退出码：0 只表示成功入队，不表示已处置；结果用队列诊断或再次跑 inspect-state 确认。
- 动作：`delete` 删除墓碑，`quarantine` 保留只读记录作为证据，两者都结束这条未知义务，
  都不推断删除范围。
"""

from __future__ import annotations

from . import projects
from .common import AdminError
from .engine import parse_fields, run_bootstrap_json


def cmd_gc_dispose_tombstone(args) -> int:
    """入队不可规范化 GC 墓碑的显式处置命令（须停机）。

    Args:
        args: CLI 命名空间；使用 chunk_id、action、reason、confirm，以及
            storage_root、server_bin、json。

    Returns:
        退出码 0 表示已入队，不表示已处置。

    Raises:
        AdminError: 缺 `--confirm`、`--reason` 为空，或引擎引导失败。

    Note:
        处置会删除复制墓碑，所以要求先按 inspect-state 的 `chunk_gc_v2` 盘点核对
        chunk_id 与墓碑摘要，再加 `--confirm` 下发。
    """

    if not getattr(args, "confirm", False):
        raise AdminError(
            "拒绝处置：必须先运行 storage-server inspect-state 核对 chunk_gc_v2 盘点"
            "（chunk_id 与 tombstone_sha256），再加 --confirm 表示已人工确认"
        )
    str_reason = (getattr(args, "reason", "") or "").strip()
    if not str_reason:
        raise AdminError("--reason 必填：处置记录要能回答「为什么结束这条未知清理义务」")
    v_argv = [
        "bootstrap-dispose-chunk-gc-tombstone",
        args.chunk_id,
        args.action,
        str_reason,
    ]
    js_result, str_stdout, str_stderr = run_bootstrap_json(
        v_argv, getattr(args, "storage_root", None), getattr(args, "server_bin", None)
    )
    if js_result is None and not parse_fields(str_stdout).get("admin_op_id", ""):
        return projects._print_queued(args, v_argv[0], None, str_stderr)
    if not getattr(args, "json", False):
        print(f"墓碑处置：{args.chunk_id}（{args.action}，cv=3 复制命令）")
        print("说明：处置只写只读处置记录并删除墓碑，不删除任何块文件；"
              "不可规范化墓碑不会被推断成可删除任务。")
    return projects._print_queued(args, v_argv[0], js_result, str_stderr)
