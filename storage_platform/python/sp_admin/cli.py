"""sp-admin 命令行入口。

- 后端为分布式引擎（Raft + RocksDB + ChunkStore）；改状态命令经 storage-server 的离线
  引导子命令写入本节点队列，须停机，节点启动后由消费器经 Raft 提交生效。
- 命令范围：项目、令牌、用户账号与项目授权、复制功能标记、管理队列的失败诊断与确认
  处置、离线冷备份/恢复、训练交付导出、血缘交接目录的离线校验与打包。
- 改状态命令返回 0 只表示成功入队，不表示已生效；生效与否用 project list
  --include-pending、user list --include-pending、feature status 或 cluster status 确认。
- 旧二进制不提供结构化入队结果协议时输出"无法确认生效状态"，不推定已生效。
- 引擎巡检、回收与快照由服务进程的后台维护循环自动执行，不提供独立 CLI。
- backup / restore 须停机，见 docs/backup-restore-procedure.md；export-training 须停机、
  只读、确定性，见 docs/distributed-operations.md 的「训练交付导出」。
"""

from __future__ import annotations

import argparse
import sys
from typing import List, Optional

from . import __tool_version__
from .adminqueue import k_allowed_states
from .common import AdminError, get_logger, setup_logging


def build_parser() -> argparse.ArgumentParser:
    """构造 sp-admin 的 argparse 解析器，并为每个子命令绑定处理函数名。"""

    parser = argparse.ArgumentParser(
        prog="sp-admin",
        description="采集数据存储平台运维工具（项目/令牌/用户/功能标记；后端为分布式引擎）",
        epilog=(
            "退出码语义：改状态子命令（create/issue/revoke/disable/enable/grant/"
            "revoke-project/feature enable-*/cluster set/add-learner/promote/remove/"
            "promote-replacement）返回 0 只"
            "表示管理命令已写入本节点队列，将在节点启动后经 Raft 提交对全集群生效——不代表"
            "已经生效。请用 project list --include-pending / user list --include-pending / "
            "feature status / cluster status（voters/learners/conf_index）或管理结果查询确认；"
            "旧二进制没有结构化结果协议时会明确输出“无法确认生效状态”。所有改状态命令都"
            "必须在服务停止时执行（引擎持有实例锁）。成员变更的运维口径见 "
            "docs/distributed-operations.md「成员变更运维」：一次只允许一条未完成变更，"
            "加入走 learner -> 追平 -> promote；成员变更不自动迁移 Placement，"
            "需单独触发手动迁移，不可原地降级。"))
    parser.add_argument("--version", action="version", version=f"sp-admin {__tool_version__}")
    parser.add_argument("--log-level", default="info", choices=["debug", "info", "warning", "error"])
    sub = parser.add_subparsers(dest="command", required=True)

    def with_common(p: argparse.ArgumentParser) -> argparse.ArgumentParser:
        """给子命令补上通用的存储根、二进制路径与输出选项。"""

        p.add_argument("--storage-root", default=None,
                       help="引擎数据目录；缺省读取 STORAGE_ROOT 环境变量")
        p.add_argument("--server-bin", default=None,
                       help="storage-server 二进制路径；缺省读取 SP_SERVER_BIN 或 build/storage-server")
        # --json 只承诺输出可解析；入队与生效的区分见 --help 尾注。
        p.add_argument("--json", action="store_true",
                       help="输出 JSON（机器可读）；改状态命令只保证已入队，见 --help 尾注")
        p.add_argument("--include-pending", action="store_true",
                       help="查询时同时输出队列中更早的待创建目标（pending；不混入默认列表）")
        return p

    p_project = sub.add_parser("project", help="项目管理")
    project_sub = p_project.add_subparsers(dest="subcommand", required=True)
    p_project_create = with_common(project_sub.add_parser(
        "create", help="创建项目（只入队；退出码 0 不代表已生效）"))
    p_project_create.add_argument("--name", required=True)
    p_project_create.add_argument(
        "--id", dest="project_id", default="",
        help="固定项目 ID（32 位小写十六进制）：重试同一操作时复用它，避免新建重复项目")
    p_project_create.set_defaults(fn="cmd_project_create")
    p_project_list = with_common(project_sub.add_parser(
        "list", help="列出已应用项目；--include-pending 追加队列中更早的待创建项目"))
    p_project_list.set_defaults(fn="cmd_project_list")

    p_token = sub.add_parser("token", help="令牌管理")
    token_sub = p_token.add_subparsers(dest="subcommand", required=True)
    p_token_issue = with_common(token_sub.add_parser("issue", help="签发令牌（明文只显示一次）"))
    p_token_issue.add_argument("--project", required=True, help="项目 ID")
    p_token_issue.add_argument("--write", action="store_true", help="授予写权限（含读）")
    p_token_issue.set_defaults(fn="cmd_token_issue")
    p_token_list = with_common(token_sub.add_parser("list", help="列出项目令牌（只显示摘要）"))
    p_token_list.add_argument("--project", required=True)
    p_token_list.set_defaults(fn="cmd_token_list")
    p_token_revoke = with_common(token_sub.add_parser("revoke", help="吊销令牌"))
    p_token_revoke.add_argument("--digest", required=True, help="令牌摘要（64 位十六进制）")
    p_token_revoke.set_defaults(fn="cmd_token_revoke")
    p_token_revoke_all = with_common(token_sub.add_parser(
        "revoke-all", help="批量吊销有效令牌（恢复后按策略重签，§11.3 第 6 步）"))
    p_token_revoke_all.add_argument("--project", default=None,
                                    help="只吊销该项目；缺省吊销所有项目的有效令牌")
    p_token_revoke_all.set_defaults(fn="cmd_token_revoke_all")

    # 用户账号与项目授权，见 docs/ui-username-password-auth-design.md §7。
    # 密码只从 stdin 读取（管道或 TTY），不作为命令行参数。
    p_user = sub.add_parser("user", help="用户账号与项目授权管理")
    user_sub = p_user.add_subparsers(dest="subcommand", required=True)
    p_user_create = with_common(user_sub.add_parser(
        "create", help="创建用户（每个用户独立命名空间；密码从 stdin 读取）"))
    p_user_create.add_argument("--username", required=True)
    p_user_create.add_argument("--project", action="append", required=True,
                               help="授权项目 ID；可重复指定多个")
    p_user_create.add_argument("--write", action="store_true", help="授予写权限（含读）")
    p_user_create.add_argument("--display-name", default="")
    p_user_create.add_argument(
        "--id", dest="user_id", default="",
        help="固定用户 ID（32 位小写十六进制）；三节点必须逐台使用同一 ID，否则各节点账号分叉")
    p_user_create.set_defaults(fn="cmd_user_create")
    p_user_list = with_common(user_sub.add_parser(
        "list", help="列出已应用用户（只显示 ID 与用户名）；--include-pending 追加待创建用户"))
    p_user_list.set_defaults(fn="cmd_user_list")
    p_user_grant = with_common(user_sub.add_parser("grant-project", help="授予/更新项目权限"))
    p_user_grant.add_argument("--username", required=True)
    p_user_grant.add_argument("--project", required=True)
    p_user_grant.add_argument("--write", action="store_true")
    p_user_grant.set_defaults(fn="cmd_user_grant_project")
    p_user_revoke = with_common(user_sub.add_parser("revoke-project", help="撤销项目权限"))
    p_user_revoke.add_argument("--username", required=True)
    p_user_revoke.add_argument("--project", required=True)
    p_user_revoke.set_defaults(fn="cmd_user_revoke_project")
    p_user_disable = with_common(user_sub.add_parser(
        "disable", help="禁用用户并撤销其全部会话"))
    p_user_disable.add_argument("--username", required=True)
    p_user_disable.set_defaults(fn="cmd_user_disable")
    p_user_enable = with_common(user_sub.add_parser(
        "enable", help="启用被禁用的用户（与 bootstrap-enable-user 对齐）"))
    p_user_enable.add_argument("--username", required=True)
    p_user_enable.set_defaults(fn="cmd_user_enable")
    p_user_sessions = with_common(user_sub.add_parser(
        "revoke-sessions", help="撤销用户全部会话（浏览器/程序）"))
    p_user_sessions.add_argument("--username", required=True)
    p_user_sessions.set_defaults(fn="cmd_user_revoke_sessions")

    # 复制功能标记：查询只读本节点已应用的标记；启用是离线入队（须停机），
    # 节点启动后经 Raft 提交。退出码 0 只表示成功入队，不代表已生效。
    p_feature = sub.add_parser(
        "feature", help="复制功能标记（查询已应用状态 / 入队启用命令）")
    feature_sub = p_feature.add_subparsers(dest="subcommand", required=True)
    p_feature_status = with_common(feature_sub.add_parser(
        "status", help="查询本节点已应用的标记（只读，须停机；不输出任何凭据）"))
    p_feature_status.set_defaults(fn="cmd_feature_status")
    p_feature_safe = with_common(feature_sub.add_parser(
        "enable-safe-blob-gc",
        help="入队 safe_blob_gc 启用命令（cv=3 复制边界；须停机，节点启动后经 Raft 提交）"))
    p_feature_safe.set_defaults(fn="cmd_feature_enable_safe_blob_gc")
    p_feature_ref = with_common(feature_sub.add_parser(
        "enable-chunkref-index",
        help="入队 chunkref 反向索引启用命令（cv=2；须停机，回填由节点审计任务随后推进）"))
    p_feature_ref.set_defaults(fn="cmd_feature_enable_chunkref_index")
    p_feature_cancel = with_common(feature_sub.add_parser(
        "enable-conversion-cancel-resolution",
        help="入队 conversion_cancel_resolution 启用命令"
             "（cv=3 复制边界；须停机，节点启动后经 Raft 提交）"))
    p_feature_cancel.set_defaults(fn="cmd_feature_enable_conversion_cancel_resolution")
    p_feature_assembly = with_common(feature_sub.add_parser(
        "enable-resumable-upload-assembly",
        help="入队 resumable_upload_assembly 启用命令"
             "（cv=3 复制边界：装配所有权 epoch/租约/总期限；须停机，节点启动后经 Raft 提交）"))
    p_feature_assembly.set_defaults(fn="cmd_feature_enable_resumable_upload_assembly")
    p_feature_cred_order = with_common(feature_sub.add_parser(
        "enable-credential-order-v1",
        help="入队 credential_order_v1 启用命令"
             "（cv=3 复制边界：撤销按 Raft 顺序裁决；须停机，节点启动后经 Raft 提交）"))
    p_feature_cred_order.set_defaults(fn="cmd_feature_enable_credential_order_v1")

    # 管理队列的失败诊断与确认处置，见 docs/distributed-operations.md §10.2。两个叶子都
    # 须停机：inspect 只读、不写任何键；ack-failure 归档并解除阻塞（幂等）。退出码 0 只
    # 表示命令完成，确认处置不等于原业务动作已成功；要完成原动作须用新的 admin_op_id
    # 重新入队。
    p_queue = sub.add_parser(
        "queue", help="管理命令队列（失败诊断 / 确认处置；须停机）")
    queue_sub = p_queue.add_subparsers(dest="subcommand", required=True)
    p_queue_inspect = with_common(queue_sub.add_parser(
        "inspect", help="只读列出队列条目（状态/原因码/时间/队首阻塞项；脱敏）"))
    p_queue_inspect.add_argument("--status", action="append", choices=list(k_allowed_states),
                                 default=None,
                                 help="只列指定状态（可重复）：pending/applied/failed/blocked/acked")
    p_queue_inspect.set_defaults(fn="cmd_queue_inspect")
    p_queue_ack = with_common(queue_sub.add_parser(
        "ack-failure", help="确认处置 blocked/failed 条目并解除对后续条目的阻塞（幂等）"))
    p_queue_ack.add_argument("--seq", required=True, help="队列序号（admin_queue/<seq>）")
    p_queue_ack.add_argument("--admin-op-id", default="",
                             help="可选的期望去重键：不符即拒绝，防止 seq 复用后误处置")
    p_queue_ack.set_defaults(fn="cmd_queue_ack_failure")

    # 不可规范化 GC 墓碑的显式处置（退出路径）。先盘点（storage-server inspect-state 的
    # chunk_gc_v2 分项）再处置；--confirm 是人工确认门，缺了它一律拒绝。处置只写只读
    # 记录并删墓碑，不动任何块文件。
    p_gc = sub.add_parser(
        "gc", help="跨代 GC 运维（不可规范化墓碑的显式处置；须停机）")
    gc_sub = p_gc.add_subparsers(dest="subcommand", required=True)
    p_gc_dispose = with_common(gc_sub.add_parser(
        "dispose-tombstone",
        help="入队不可规范化 GC 墓碑的处置命令（delete|quarantine；须先盘点并加 --confirm）"))
    p_gc_dispose.add_argument("--chunk-id", required=True,
                              help="墓碑对应的 chunk_id（64 位十六进制）")
    p_gc_dispose.add_argument("--action", required=True, choices=["delete", "quarantine"],
                              help="delete=删除墓碑；quarantine=保留只读证据（都结束未知义务）")
    p_gc_dispose.add_argument("--reason", required=True,
                              help="人工理由（写进只读处置记录，便于事后审计）")
    p_gc_dispose.add_argument("--confirm", action="store_true",
                              help="确认已按 inspect-state 的 chunk_gc_v2 盘点核对过现场")
    p_gc_dispose.set_defaults(fn="cmd_gc_dispose_tombstone")

    # 冷备份/恢复：须停机，取 STORAGE_ROOT/instance.lock 的同一把 flock。
    p_backup = sub.add_parser(
        "backup", help="冷备份或校验已有备份（须停机；不改业务键）")
    p_backup.add_argument("--output", default=None, help="备份输出目录")
    p_backup.add_argument("--verify", default=None, metavar="DIR",
                          help="只校验已有备份目录（不写任何文件）")
    p_backup.add_argument("--force", action="store_true",
                          help="覆盖已存在的备份目录")
    p_backup.add_argument("--include-staging", action="store_true",
                          help="包含 staging/（默认排除）")
    p_backup.add_argument("--storage-root", default=None,
                          help="引擎数据目录；缺省读取 STORAGE_ROOT 环境变量")
    p_backup.set_defaults(fn="cmd_backup")

    p_restore = sub.add_parser(
        "restore", help="从冷备份恢复（须停机；默认拒绝覆盖非空目录）")
    p_restore.add_argument("--input", required=True, help="备份目录")
    p_restore.add_argument("--force", action="store_true",
                           help="先把现有业务子项移到 <root>.failed.<stamp> 再恢复"
                                "（根目录与 instance.lock 原地保留，锁不中断）")
    p_restore.add_argument("--storage-root", default=None,
                           help="引擎数据目录；缺省读取 STORAGE_ROOT 环境变量")
    p_restore.set_defaults(fn="cmd_restore")

    # 训练交付导出：须停机、只读、确定性。输入是经公开 API 冻结到本机的快照暂存目录；
    # 输出是 docs/training-pipeline-design.md §3-4 的离线交换包。字节取自本机
    # ChunkStore（只读），不打开 RocksDB、不写业务键、不访问网络。
    p_export = sub.add_parser(
        "export-training",
        help="导出训练交付包（须停机；只读输入与 ChunkStore；确定性输出）",
        description="把经公开 API 冻结到本机的训练快照暂存目录封装成离线交付包。"
                    "须停机执行（取 STORAGE_ROOT/instance.lock 的同一把 flock）；"
                    "只读 STORAGE_ROOT/chunks 与暂存目录，不写业务键、不访问网络。"
                    "输出确定性：同一输入两次导出逐字节相同，时间戳取自记录而非当前时钟。",
        epilog="输入暂存目录需含 transfer.json、snapshot.json、splits.json、"
               "instructions.jsonl、manifests/*.json（GET version 原始响应）与 evidence/。"
               "退出码：0 成功；2 参数/停机/输入校验失败；3 输出目录已存在（--force 覆盖）；"
               "4 来源版本或文件摘要不一致；5 写输出失败。")
    p_export.add_argument("--input", required=True,
                          help="快照暂存目录（transfer/snapshot/splits/instructions/"
                               "manifests/evidence）")
    p_export.add_argument("--output", required=True,
                          help="交付输出目录（已存在须加 --force）")
    p_export.add_argument("--force", action="store_true",
                          help="覆盖已存在的输出目录（先完整构建临时目录再替换）")
    p_export.add_argument("--storage-root", default=None,
                          help="引擎数据目录；缺省读取 STORAGE_ROOT 环境变量")
    p_export.add_argument("--json", action="store_true",
                          help="输出 JSON 摘要（机器可读）")
    p_export.set_defaults(fn="cmd_export_training")

    # 血缘离线工具：纯文件操作，不读存储根、不启动服务端、不联网；见
    # docs/data-lineage-design.md §15.1。退出码与其它子命令不同，因此单列说明：
    # 0=本批格式/完整性通过（不代表训练/发布成功、也不代表外部引用齐全）；
    # 1=无效材料/缺少承诺文件/拒绝覆盖；2=命令行参数或工具环境错误。
    p_lineage = sub.add_parser(
        "lineage", help="血缘离线工具（check 校验交接目录 / pack 打包新交接目录）")
    lineage_sub = p_lineage.add_subparsers(dest="subcommand", required=True)
    p_lineage_check = lineage_sub.add_parser(
        "check", help="只读校验交接目录（清单/校验和/索引/Schema/记录定位；退出码 0/1/2）",
        description="核验一个血缘交接目录：manifest.json、checksums.sha256、"
                    "lineage-index.json 的结构与覆盖关系，清单承诺文件的存在性/大小/SHA-256，"
                    "每条记录的解析器注册、payload Schema 与 source 定位。只解析清单列入的"
                    "文件；清单 external_refs 明示未携带的项记成 gaps（不是失败）。",
        epilog="输出 tool_report；退出码：0=本批格式/完整性通过（不表示训练或发布成功，"
               "也不表示外部引用齐全）；1=无效材料/缺少承诺文件；2=命令行参数错误。")
    p_lineage_check.add_argument("--input", required=True, help="待校验的交接目录")
    p_lineage_check.add_argument("--json", action="store_true",
                                 help="输出 tool_report JSON（机器可读）")
    p_lineage_check.set_defaults(fn="cmd_lineage_check")
    p_lineage_pack = lineage_sub.add_parser(
        "pack", help="按记录描述打包新交接目录（输出目录必须不存在；原字节复制）",
        description="把明确声明的业务文件与依赖元数据原字节复制到新交接目录，生成固定的 "
                    "lineage-index.json、manifest.json 与 checksums.sha256。不递归收集权重，"
                    "未声明的材料文件不打包也不解析，符号链接/路径逃逸拒绝。输出目录必须不"
                    "存在：先建兄弟临时目录，自检通过后原子改名，失败只清理自己的临时目录。",
        epilog="records 文档形状为 pack_records={records,external_refs,metadata_files}；"
               "index 不含自身摘要，manifest.files 含 index 及全部携带文件（排除 manifest/"
               "checksums），checksums 覆盖 manifest 与全部文件。退出码：0=已生成并通过自检；"
               "1=声明材料无效/摘要不符/输出已存在/写失败；2=命令行参数或 records 文档不可用。")
    p_lineage_pack.add_argument("--input", required=True, help="业务材料目录（只读）")
    p_lineage_pack.add_argument("--records", required=True,
                                help="记录描述 JSON（pack_records）")
    p_lineage_pack.add_argument("--transfer-id", dest="transfer_id", required=True,
                                help="本次摆渡身份（1..256 字节）")
    p_lineage_pack.add_argument("--created-at", dest="created_at", required=True,
                                help="索引创建时间（RFC 3339 带时区；唯一的时间来源）")
    p_lineage_pack.add_argument("--output", required=True, help="新的交接输出目录（须不存在）")
    p_lineage_pack.add_argument("--json", action="store_true",
                                help="输出 tool_report JSON（机器可读）")
    p_lineage_pack.set_defaults(fn="cmd_lineage_pack")

    # 采集任务离线交接工具：纯文件操作，不读存储根、不启动服务端、不联网；见
    # docs/collection-task-management-design.md §5-6 与
    # docs/online-episode-feedback-design.md §4.2。退出码：
    # 0=本批格式/完整性通过（不代表采集成功、任务验收合格或已入库）；
    # 1=无效材料/缺少文件/拒绝覆盖或写失败；2=命令行参数或工具环境错误。
    p_collection = sub.add_parser(
        "collection", help="采集任务离线交接、采集与证据导出工具")
    collection_sub = p_collection.add_subparsers(dest="subcommand", required=True)
    p_collection_unpack = collection_sub.add_parser(
        "unpack-issue",
        help="核验平台签发响应并在通过后创建 outbound 交接目录",
        description="读取平台签发响应 JSON 的 files 对象（相对路径 -> 精确 UTF-8 文本），"
                    "先在内存中核对 outbound manifest、固定引用、逐文件字节数与 SHA-256 及 "
                    "checksums 覆盖关系，全部通过后才创建输出目录；已存在则拒绝覆盖。",
        epilog="退出码：0=已创建并通过自检；1=响应材料无效/输出已存在/写失败；"
               "2=命令行参数或工具环境错误。")
    p_collection_unpack.add_argument("--envelope", required=True,
                                     help="平台签发响应 JSON 文件（含 files 对象）")
    p_collection_unpack.add_argument("--output", required=True,
                                     help="新的 outbound 交接目录（须不存在）")
    p_collection_unpack.add_argument("--json", action="store_true",
                                     help="输出核验报告 JSON（机器可读）")
    p_collection_unpack.set_defaults(fn="cmd_collection_unpack_issue")
    p_collection_verify = collection_sub.add_parser(
        "verify",
        help="只读核验 outbound/return 交接目录（清单/校验和/固定引用/事件）",
        description="核验 manifest.json 与 checksums.sha256 的结构、覆盖关系、固定引用、"
                    "Episode/执行事件字段，以及每个声明文件的实际字节数与 SHA-256。拒绝"
                    "绝对路径/穿越/符号链接和清单未声明的文件；不联网、不读当前时钟。",
        epilog="退出码：0=本批格式/完整性通过（不代表采集成功或验收合格）；"
               "1=无效材料/缺少文件；2=命令行参数错误。")
    p_collection_verify.add_argument("--input", required=True, help="待核验的交接目录")
    p_collection_verify.add_argument("--direction", choices=["auto", "outbound", "return"],
                                     default="auto", help="期望方向；缺省按 manifest 自动")
    p_collection_verify.add_argument("--json", action="store_true",
                                     help="输出核验报告 JSON（机器可读）")
    p_collection_verify.set_defaults(fn="cmd_collection_verify")
    p_collection_return = collection_sub.add_parser(
        "pack-return",
        help="按签发要求打包 return 交接目录（Episode 描述原字节复制；不携带原始数据）",
        description="从已核验的 outbound 目录（或显式 --task/--order）读取固定要求，"
                    "提取并要求内嵌 collection_task_ref/execution_order_ref 固定引用；"
                    "复制最多 16 个 Episode JSON 描述文件原字节，解析可选执行事件 JSON/JSONL，"
                    "生成 return manifest 与 checksums。原始 HDF5/control/provenance/derived "
                    "不复制，只保留描述文件中的固定平台引用。",
        epilog="退出码：0=已生成并通过自检；1=材料无效/事件或 Episode 重复/输出已存在/"
               "写失败；2=命令行参数或工具环境错误。")
    p_collection_return.add_argument("--input", default=None,
                                     help="已核验的 outbound 交接目录（读取任务/执行单与 transfer_id）")
    p_collection_return.add_argument("--task", default=None,
                                     help="显式任务要求 JSON（无 --input 时必填）")
    p_collection_return.add_argument("--order", default=None,
                                     help="显式执行单 JSON（无 --input 时必填）")
    p_collection_return.add_argument("--episode", action="append", default=None,
                                     help="Episode JSON 描述文件；可重复，最多 16 个")
    p_collection_return.add_argument("--episode-dir", dest="episode_dir", default=None,
                                     help="从目录选取顶层 *.json Episode 描述文件（不递归）")
    p_collection_return.add_argument("--events", action="append", default=None,
                                     help="执行事件 JSON/JSONL；可重复，解析进 manifest")
    p_collection_return.add_argument("--transfer-id", dest="transfer_id", required=True,
                                     help="本次 return 摆渡身份（网关语法）")
    p_collection_return.add_argument("--created-at", dest="created_at", required=True,
                                     help="清单创建时间（RFC 3339 带时区；唯一时间来源）")
    p_collection_return.add_argument("--outbound-transfer-id", dest="outbound_transfer_id",
                                     default=None,
                                     help="对应 outbound transfer_id；有 --input 时可省略")
    p_collection_return.add_argument("--output", required=True,
                                     help="新的 return 交接目录（须不存在）")
    p_collection_return.add_argument("--json", action="store_true",
                                     help="输出核验报告 JSON（机器可读）")
    p_collection_return.set_defaults(fn="cmd_collection_pack_return")

    # 证据导出（§4.2/§7.2）：输入是固定证据导出接口的响应根对象，逐字节保存为
    # evidence.json；CSV/manifest/checksums 只从该证据派生，qualification 等验收结论
    # 原样透传，不在客户端重新判定。输入与输出都是纯文件，不联网、不读当前时钟。
    p_collection_export = collection_sub.add_parser(
        "export",
        help="校验后端证据导出响应并生成 evidence.json、CSV 工作清单与 checksums",
        description="读取固定证据导出接口返回的 JSON 根对象（schema_version=1、"
                    "collection_task_ref、observed_at、state_version、kind、counts、"
                    "episode_evidence_sha256、episodes）。逐字节保存 evidence.json；"
                    "按 canonical JSON 重算 episodes 摘要；要求计数与名单一致、"
                    "observation 未被截断；由证据派生安全 CSV 工作清单、checksums，"
                    "--manifest 时另写确定性 manifest.json。输出目录须不存在，拒绝覆盖。",
        epilog="退出码：0=已生成并通过自检；1=证据不完整/计数或摘要不一致/输出已存在/"
               "写失败；2=命令行参数或工具环境错误。")
    p_collection_export.add_argument("--input", required=True,
                                     help="后端证据导出响应 JSON 文件")
    p_collection_export.add_argument("--output", required=True,
                                     help="新的输出目录（须不存在）")
    p_collection_export.add_argument("--manifest", action="store_true",
                                     help="另写确定性 manifest.json（不含当前时钟）")
    p_collection_export.add_argument("--json", action="store_true",
                                     help="输出导出报告 JSON（机器可读）")
    p_collection_export.set_defaults(fn="cmd_collection_export")

    # 采集物理包（Pass 1b）：pack-capture 在隔离端离线打包；publish-capture 在联网端
    # 完整核验后用 StorageClient 发布两个包，只打印 artifact/transfer_id，不自动 /returns。
    p_capture = collection_sub.add_parser(
        "pack-capture",
        help="从已核验 outbound + facts + 显式选文件生成 credential-free 便携采集目录",
        description="核验 platform outbound 后，按操作者 facts 显式选择的 raw HDF5、"
                    "provenance、control 与 attempt 描述文件原字节复制到新目录，生成 "
                    "collection_capture manifest、checksums 与执行事件。不联网、不读当前"
                    "时钟；not_saved 不携带虚构 raw。")
    p_capture.add_argument("--outbound", required=True,
                           help="已核验的 platform outbound 交接目录")
    p_capture.add_argument("--facts", required=True,
                           help="操作者 facts JSON（episodes 选择与可选 execution_events）")
    p_capture.add_argument("--source", required=True,
                           help="实际物理捕获源目录（只读；facts 路径相对它）")
    p_capture.add_argument("--output", required=True,
                           help="新的便携采集目录（须不存在）")
    p_capture.add_argument("--transfer-id", dest="transfer_id", required=True,
                           help="本次采集摆渡身份（网关语法）")
    p_capture.add_argument("--created-at", dest="created_at", required=True,
                           help="manifest 创建时间（RFC 3339 带时区；唯一时间来源）")
    p_capture.add_argument("--json", action="store_true",
                           help="输出核验报告 JSON（机器可读）")
    p_capture.set_defaults(fn="cmd_collection_pack_capture")
    p_publish = collection_sub.add_parser(
        "publish-capture",
        help="完整核验便携采集目录并用 StorageClient 发布 capture/return 两个包",
        description="上传前先核验 manifest/checksums、逐文件大小与 SHA-256、无符号链接/"
                    "未知文件；发布 capture 包（HDF5 role=raw + provenance/control）与 "
                    "return 包（pack_return 协议、pinned original/provenance refs，"
                    "manifest.json role=raw 仅满足包规则）。不调用 /returns。")
    p_publish.add_argument("--input", required=True, help="便携采集目录")
    p_publish.add_argument("--state-dir", dest="state_dir", required=True,
                           help="已连接机器的本地恢复目录（credential-free 原子日志）")
    p_publish.add_argument("--endpoint", default=None,
                           help="平台地址；缺省读取 SP_ENDPOINT")
    p_publish.add_argument("--project", default=None,
                           help="项目 ID；缺省读取 SP_PROJECT")
    p_publish.add_argument("--token", default=None,
                           help="上传令牌（也可用 SP_TOKEN；不会写入日志或输出）")
    p_publish.add_argument("--token-file", dest="token_file", default=None,
                           help="从文件读取上传令牌（避免命令行历史）")
    p_publish.add_argument("--recovery-ttl-seconds", dest="recovery_ttl_seconds",
                           type=int, default=86400,
                           help="创建阶段未知 id 的恢复 TTL（默认 86400；超时停止不新建）")
    p_publish.add_argument("--json", action="store_true",
                           help="输出发布结果 JSON（含 artifact 与 transfer_id）")
    p_publish.set_defaults(fn="cmd_collection_publish_capture")

    # 线上反馈：pack 在机器侧/摆渡端离线生成并核验 v1 批次；receive 人工接收并发布；
    # receipts 只读本地 state-dir。写入必须使用绑定目标项目的专用程序用户会话。
    p_feedback = sub.add_parser(
        "feedback", help="线上反馈批次打包、接收与本地回执查询")
    feedback_sub = p_feedback.add_subparsers(dest="subcommand", required=True)
    p_feedback_receive = feedback_sub.add_parser(
        "receive",
        help="核验并接收一次线上反馈批次（完整项发布 raw，摘要/日志发布证据包）",
        description="调用反馈目录核验器，逐项登记缺失/校验失败/冲突；完整项发布独立 raw 包，"
                    "摘要、日志、配套元数据与 receipt.json 发布为不可变证据包。"
                    "state-dir 必须位于反馈输入目录之外，且是同一 endpoint/project 的唯一"
                    "权威操作员状态。退出码：0=整批 complete；1=partial/rejected 或仍需"
                    "在线发布重试（仍会打印完整 pin）；2=参数/root/认证失败。")
    p_feedback_receive.add_argument("--input", required=True,
                                    help="反馈摆渡目录（只读；核验与发布期间不写入）")
    p_feedback_receive.add_argument("--state-dir", dest="state_dir", default=None,
                                    help="本地恢复/回执目录（也可用 SP_FEEDBACK_STATE_DIR）")
    p_feedback_receive.add_argument("--endpoint", default=None,
                                    help="平台地址；缺省读取 SP_ENDPOINT")
    p_feedback_receive.add_argument("--project", default=None,
                                    help="项目 ID；缺省读取 SP_PROJECT")
    p_feedback_receive.add_argument("--received-by", dest="received_by", required=True,
                                    help="接收人")
    p_feedback_receive.add_argument("--handed-over-by", dest="handed_over_by",
                                    required=True, help="交接人")
    p_feedback_receive.add_argument("--token-file", dest="token_file", default=None,
                                    help="专用程序用户会话令牌文件（须在输入目录之外；"
                                         "也可用 SP_TOKEN/SP_API_TOKEN）")
    p_feedback_receive.add_argument("--skip-lineage", dest="skip_lineage",
                                    action="store_true",
                                    help="本次只接收并发布证据，不提交血缘导入；"
                                         "随后用同一固定证据版本重跑即可提交")
    p_feedback_receive.add_argument("--json", action="store_true",
                                    help="输出 JSON（含逐项 receipt_status 与固定 pin）")
    p_feedback_receive.set_defaults(fn="cmd_feedback_receive")
    p_feedback_receipts = feedback_sub.add_parser(
        "receipts",
        help="只读列出本地反馈回执（不联系服务端）")
    p_feedback_receipts.add_argument("--state-dir", dest="state_dir", default=None,
                                     help="本地恢复/回执目录（也可用 SP_FEEDBACK_STATE_DIR）")
    p_feedback_receipts.add_argument("--endpoint", default=None,
                                     help="只查该 endpoint 的范围；需同时给 --project")
    p_feedback_receipts.add_argument("--project", default=None,
                                     help="只查该项目；需同时给 --endpoint")
    p_feedback_receipts.add_argument("--transfer-id", dest="transfer_id", default=None,
                                     help="只查指定 transfer_id")
    p_feedback_receipts.add_argument("--json", action="store_true",
                                     help="输出 JSON（本地历史）")
    p_feedback_receipts.set_defaults(fn="cmd_feedback_receipts")
    p_feedback_migrate = feedback_sub.add_parser(
        "migrate-pins",
        help="把旧 state-dir 已完成 raw pin 显式 adopt 到 cv25 预留索引（默认试运行）",
        description="只读取 --state-dir 中精确 endpoint/project scope 的旧回执和 episode "
                    "索引，把每个已完成、字段固定且 Manifest 已发布的 raw pin 通过现有 "
                    "POST /v1/feedback/episodes/reserve 的 adopt 接管到服务端复制索引。"
                    "默认只打印计划，不联系服务端、不写 state-dir；只有显式 --apply 才写。"
                    "不扫描任意项目包历史、不从文件名推断、不修改旧回执。任何结构错误/"
                    "歧义重复身份/无对应已完成 pin 的在途 raw_op 都会在首个 POST 前阻断整个"
                    "写阶段并逐项报告。退出码：0=试运行无阻断且有 pin，或 apply 全部成功；"
                    "1=阻断/无已完成 pin/部分失败（已成功 pin 保留）；2=参数/认证/环境错误。",
        epilog="apply 使用绑定目标项目的专用程序用户会话；先 GET 固定版本确认 PUBLISHED "
               "后才 adopt，DRAFT/摘要或标签不符一律失败。旧 state-dir 必须已有接收留下的 "
               "project.lock，迁移复用该排他锁且不新建任何源目录文件。")
    p_feedback_migrate.add_argument("--state-dir", dest="state_dir", default=None,
                                    help="旧本地恢复/回执目录（也可用 SP_FEEDBACK_STATE_DIR）")
    p_feedback_migrate.add_argument("--endpoint", default=None,
                                    help="只迁移该 endpoint 的精确 scope；缺省读取 SP_ENDPOINT")
    p_feedback_migrate.add_argument("--project", default=None,
                                    help="只迁移该项目的精确 scope；缺省读取 SP_PROJECT")
    p_feedback_migrate.add_argument("--token-file", dest="token_file", default=None,
                                    help="apply 用的专用程序用户会话令牌文件"
                                         "（也可用 SP_TOKEN/SP_API_TOKEN）")
    p_feedback_migrate.add_argument("--apply", action="store_true",
                                    help="实际执行 adopt（缺省只试运行，不联系服务端、不写）")
    p_feedback_migrate.add_argument("--json", action="store_true",
                                    help="输出迁移计划/结果 JSON（不含令牌或异常正文）")
    p_feedback_migrate.set_defaults(fn="cmd_feedback_migrate_pins")
    p_feedback_pack = feedback_sub.add_parser(
        "pack",
        help="由显式 facts 与选定文件离线生成并核验线上反馈 v1 交换批次",
        description="读取 --source 中已存在的 episode_summaries.jsonl 与 --entries 显式"
                    "选择的 metadata/raw/log 相对路径，按 §2 派生 delivery_mode（保留显式 "
                    "pending_full），流式复制原字节并生成 manifest/checksums，先用 "
                    "feedback_bundle.verify_bundle 严格核验，通过后才原子创建新输出目录。"
                    "不联网、不控制机器人、不读 HDF5 内容、不修改源目录、不覆盖输出。"
                    "退出码：0=已生成且通过核验；1=事实/条目/文件/分类无效、输出已存在"
                    "或写失败；2=命令行参数或工具环境错误。",
        epilog="0 只表示本批格式/完整性通过，不代表采集成功、任务验收合格或已入库。")
    p_feedback_pack.add_argument("--source", required=True,
                                 help="包含 episode_summaries.jsonl 的只读源目录")
    p_feedback_pack.add_argument("--entries", required=True,
                                 help="显式交付清单 JSON（episodes[]：episode_id 与选定相对路径）")
    p_feedback_pack.add_argument("--transfer-id", dest="transfer_id", required=True,
                                 help="本次摆渡身份（网关语法）")
    p_feedback_pack.add_argument("--created-at", dest="created_at", required=True,
                                 help="清单创建时间（RFC 3339 带时区；唯一时间来源）")
    p_feedback_pack.add_argument("--output", required=True,
                                 help="新的交换批次目录（须不存在）")
    p_feedback_pack.add_argument("--json", action="store_true",
                                 help="输出打包与核验报告 JSON（机器可读）")
    p_feedback_pack.set_defaults(fn="cmd_feedback_pack")

    from .feedback_aggregate import add_aggregate_arguments
    from .recorder_facts import add_recorder_facts_arguments

    p_recorder_facts = feedback_sub.add_parser(
        "recorder-facts", help="由 recorder 明示事实生成离线采集和反馈描述")
    add_recorder_facts_arguments(p_recorder_facts)
    p_recorder_facts.set_defaults(fn="cmd_recorder_facts")

    p_feedback_aggregate = feedback_sub.add_parser(
        "aggregate", help="按固定时间窗汇总线上尝试，仅用于诊断")
    add_aggregate_arguments(p_feedback_aggregate)
    p_feedback_aggregate.set_defaults(fn="cmd_feedback_aggregate")

    # Raft 成员配置：入队成功不等于已生效。四组语义见
    # docs/distributed-operations.md 的「成员变更运维」：status 只读；add-learner /
    # promote / remove / set 一律入队，由节点启动后的消费器经 Raft 提交。
    p_cluster = sub.add_parser(
        "cluster", help="Raft 成员配置（status 只读；add-learner/promote/remove/set 只入队）")
    cluster_sub = p_cluster.add_subparsers(dest="subcommand", required=True)
    p_cluster_status = with_common(cluster_sub.add_parser(
        "status",
        help="只读已提交的 voters/learners 与 conf_index/committed_conf_index（须停机）",
        description="只读当前持久化（已提交）的成员配置，须先停止服务。输出 "
                    "conf_index、committed_conf_index、voters 与 learners；drift=True 表示 "
                    "CLUSTER_NODES 与已提交配置不一致（成员变更后的预期状态，投票集以 conf 为准）。"))
    p_cluster_status.set_defaults(fn="cmd_cluster_status")
    p_cluster_set = with_common(cluster_sub.add_parser(
        "set",
        help="入队完整目标集合（一次仅一条在途；退出码 0 只表示已入队）",
        description="按给定的完整目标集合入队一条成员变更。退出码 0 只表示已入队：须启动"
                    "节点由 Leader 经 Raft 提交，再用 cluster status 复查。一次只允许一条"
                    "未完成的成员变更。"))
    p_cluster_set.add_argument("--voters", required=True,
                               help="新的投票集（逗号分隔，含本节点）")
    p_cluster_set.add_argument("--learners", default="",
                               help="新的 learner 集（逗号分隔；不得与 voters 重叠）")
    p_cluster_set.set_defaults(fn="cmd_cluster_set")
    p_cluster_add = with_common(cluster_sub.add_parser(
        "add-learner",
        help="入队：把节点加入 learner 集（退出码 0 只表示已入队；不可原地降级）",
        description="按当前已提交配置算出目标集合并入队一条成员变更：把 <node> 加入 learner 集。"
                    "退出码 0 只表示已入队，节点启动后由 Leader 经 Raft 提交，再用 cluster status "
                    "复查。已是投票成员的节点不能原地降级为 learner（只能先 remove 再加入）。"
                    "一次只允许一条未完成的成员变更。"))
    p_cluster_add.add_argument("node", help="节点 ID（须在 CLUSTER_NODE_ENDPOINTS 里有 RPC 端点"
                                            "，learner 才能追平日志）")
    p_cluster_add.set_defaults(fn="cmd_cluster_add_learner")
    p_cluster_promote = with_common(cluster_sub.add_parser(
        "promote",
        help="入队：把 learner 升为投票成员（退出码 0 只表示已入队）",
        description="按当前已提交配置算出目标集合并入队一条成员变更：把 learner <node> 升为"
                    "投票成员。加入流程是 add-learner -> 追平 -> promote；promote 前应确认该"
                    "节点已追平（否则新投票集会拖慢提交）。退出码 0 只表示已入队，须启动节点"
                    "提交后用 cluster status 复查。一次只允许一条未完成的成员变更。"))
    p_cluster_promote.add_argument("node", help="节点 ID（必须是当前配置里的 learner）")
    p_cluster_promote.set_defaults(fn="cmd_cluster_promote")
    p_cluster_remove = with_common(cluster_sub.add_parser(
        "remove",
        help="入队：从投票集或 learner 集移除节点（退出码 0 只表示已入队；不可降级）",
        description="按当前已提交配置算出目标集合并入队一条成员变更：把 <node> 从投票集或 "
                    "learner 集移除（没有降级为 learner 的选项）。不能移除最后一个投票成员。"
                    "移除只改投票集，不自动迁移 Placement 副本；手动迁移须另行入队；被移除的投票节点在配置提交后"
                    "写请求返回 503 node_not_member、readiness 失败，liveness 仍 200。退出码 0 "
                    "只表示已入队。一次只允许一条未完成的成员变更。"))
    p_cluster_remove.add_argument("node", help="节点 ID（当前投票成员或 learner）")
    p_cluster_remove.set_defaults(fn="cmd_cluster_remove")
    p_cluster_replacement = with_common(cluster_sub.add_parser(
        "promote-replacement",
        help="入队：用已追平的 learner 替换已退休的投票成员（须保持 quorum 不变）",
        description="按当前已提交配置入队一条替换投票成员的变更：退休节点 <retired> 必须已"
                    "不在已提交的 voters/learners 里，目标 <target> 必须只出现在 learners 里。"
                    "目标投票集 = 旧 voters + target，target 从 learners 移除；晋升后 quorum "
                    "必须与旧 voters 的 quorum 相同（替换不改变多数派门槛）。走独立的原生 "
                    "bootstrap-cluster-promote-replacement 命令并下发已提交配置索引，旧二进制"
                    "会明确失败，绝不把无法确认当成成功。退出码 0 只表示已入队，须启动节点提交"
                    "后用 cluster status 复查。一次只允许一条未完成的成员变更。"))
    p_cluster_replacement.add_argument("--retired", required=True,
                                       help="已退休、不再在已提交配置里的旧投票成员 ID")
    p_cluster_replacement.add_argument("--target", required=True,
                                       help="新晋升的 learner 节点 ID（须已追平）")
    p_cluster_replacement.set_defaults(fn="cmd_cluster_promote_replacement")

    for str_group in ("placement", "repair"):
        p_group = sub.add_parser(str_group, help="拓扑/修复任务（须停机；修改只入队）")
        group_sub = p_group.add_subparsers(dest="subcommand", required=True)
        for str_action in (("status", "migrate") if str_group == "placement" else ("status", "retry", "cancel")):
            p_action = with_common(group_sub.add_parser(str_action))
            if str_action == "migrate":
                p_action.add_argument("--nodes", required=True, help="已 promote 的目标节点，逗号分隔")
                p_action.add_argument("--base-nodes", default="", help="首次迁移必须显式给出原 Placement 节点")
            elif str_group == "repair":
                p_action.add_argument("--task", required=str_action != "status", default="",
                                      help="任务 ID；status 时为上一页的 next_cursor")
            p_action.set_defaults(fn="cmd_topology")

    return parser


def _read_password_once() -> str:
    """读取一次新密码。

    Returns:
        去掉行尾换行的密码文本。

    Raises:
        AdminError: TTY 下两次输入不一致，或非交互环境的 stdin 没有内容。

    Note:
        密码不回显，不进命令行参数、日志与 shell 历史；设计见
        docs/ui-username-password-auth-design.md §7。
    """

    import getpass
    import sys

    if sys.stdin is not None and sys.stdin.isatty():
        str_first = getpass.getpass("新密码: ")
        str_second = getpass.getpass("再次输入: ")
        if str_first != str_second:
            raise AdminError("两次输入的密码不一致")
        return str_first
    # 非 TTY（CI 的受保护管道）：从 stdin 读一行，不做二次确认。
    str_line = sys.stdin.readline()
    if not str_line:
        raise AdminError("未能从 stdin 读取密码（非交互环境需通过受保护管道提供）")
    return str_line.rstrip("\n")


# 子命令处理函数所在的模块：handler 名 -> 模块名。
# 不维护 fn -> handler 硬编码整表（缺项会变成运行时 KeyError）；这里按模块归属把 handler
# 名解析成模块属性，新增子命令只需在对应模块里定义函数。
k_handler_modules = ("projects", "users", "feature", "adminqueue", "gc", "backup",
                     "cluster", "export_training", "topology", "lineage", "collection",
                     "collection_capture", "collection_export", "feedback",
                     "feedback_pack", "recorder_facts", "feedback_aggregate")


def resolve_handler(str_fn: str):
    """按属性名在子命令模块里解析处理函数。

    Args:
        str_fn: argparse 绑定的处理函数名，如 "cmd_project_create"。

    Returns:
        可调用的处理函数。

    Raises:
        AdminError: 各模块都没有该属性（cli 与模块不一致）。
    """

    from importlib import import_module

    for str_module in k_handler_modules:
        fn_handler = getattr(import_module(f".{str_module}", __package__), str_fn, None)
        if callable(fn_handler):
            return fn_handler
    raise AdminError(f"未知子命令处理函数：{str_fn!r}（cli 与模块不一致）")


def main(v_argv: Optional[List[str]] = None) -> int:
    """解析命令行并分发到子命令处理函数。

    Args:
        v_argv: 参数列表；None 时 argparse 取 sys.argv[1:]。

    Returns:
        进程退出码：处理函数返回值，AdminError 用其 n_exit_code（缺省 2），被中断为 130。
    """

    parser = build_parser()
    args = parser.parse_args(v_argv)
    setup_logging(args.log_level)
    logger = get_logger()

    try:
        # 密码只在创建用户时读取，不进入 args 解析结果，避免出现在 ps 与历史里。
        if getattr(args, "fn", "") == "cmd_user_create":
            args.password = _read_password_once()
        fn_handler = resolve_handler(args.fn)
        return int(fn_handler(args) or 0)
    except AdminError as exc:
        logger.error("%s", exc)
        return int(getattr(exc, "n_exit_code", 2))
    except KeyboardInterrupt:
        logger.error("被操作者中断")
        return 130


if __name__ == "__main__":
    sys.exit(main())
