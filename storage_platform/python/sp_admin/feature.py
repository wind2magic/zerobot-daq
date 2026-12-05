"""复制功能标记的查询与启用。

这些标记没有别的生产入口：`feature/safe_blob_gc` 让 Manifest / 发布复核休眠，
`feature/chunkref_index` 让反向索引的启用与回填无法开始，
`feature/conversion_cancel_resolution` 让「取消请求按当前记录裁决终态与租约回收」的复制
边界无法建立。本模块把它们接到管理命令层：

- `feature status`：只读查询本节点已应用的标记；查询走离线引导，引擎在服务运行期间持
  实例锁，因此须先停服。结果不含任何凭据。
- `enable-safe-blob-gc` / `enable-chunkref-index` /
  `enable-conversion-cancel-resolution` / `enable-resumable-upload-assembly` /
  `enable-credential-order-v1`：把启用命令写入本节点队列（须停机），节点启动后由队列
  消费器经 Raft 提交。提交侧受命令版本门控（safe_blob_gc=cv3、chunkref_index=cv2、
  conversion_cancel_resolution=cv3、resumable_upload_assembly=cv3、
  credential_order_v1=cv3），需多数派支持才可能提交；apply 内完成管理员复核、
  adminop/ 去重与 admin_audit/ 审计。
- credential_order_v1 的影响报告（需重签令牌数、需重登会话数）只在在线查询
  GET /v1/admin/features 的 impact 字段可见，本模块不新开只读路径。
- 退出码 0 只表示成功入队，不表示已生效。是否生效用 `feature status` 或
  GET /v1/admin/features 确认；提示措辞不得写成「已启用 / 已生效」。
"""

from __future__ import annotations

from . import projects
from .common import AdminError
from .engine import parse_fields, run_bootstrap, run_bootstrap_json


def _run(v_argv, args) -> str:
    return run_bootstrap(v_argv, getattr(args, "storage_root", None),
                         getattr(args, "server_bin", None))


def _status_fields(args) -> dict:
    map_out = parse_fields(_run(["bootstrap-feature-status"], args))
    if not map_out:
        raise AdminError("引擎未返回功能标记状态")
    return map_out


def _as_bool(str_value: str) -> bool:
    return str_value.strip().lower() in ("true", "1", "yes")


def cmd_feature_status(args) -> int:
    """打印本节点已应用的功能标记状态（只读；须停机）。"""

    map_out = _status_fields(args)
    b_safe = _as_bool(map_out.get("safe_blob_gc_enabled", "false"))
    b_ref = _as_bool(map_out.get("chunkref_index_enabled", "false"))
    b_backfill = _as_bool(map_out.get("chunkref_index_backfill_complete", "false"))
    b_cancel = _as_bool(map_out.get("conversion_cancel_resolution_enabled", "false"))
    b_assembly = _as_bool(map_out.get("resumable_upload_assembly_enabled", "false"))
    b_cred_order = _as_bool(map_out.get("credential_order_v1_enabled", "false"))
    str_safe_state = "已启用" if b_safe else "未启用"
    str_ref_state = "已启用" if b_ref else "未启用"
    str_backfill_state = "已完成" if b_backfill else "未完成"
    str_cancel_state = "已启用" if b_cancel else "未启用"
    print(f"safe_blob_gc: {str_safe_state}")
    print(f"chunkref_index: {str_ref_state}（回填{str_backfill_state}）")
    # 没有从属字段：该标记只表达"取消裁决的复制边界已建立"。
    print(f"conversion_cancel_resolution: {str_cancel_state}")
    # 装配所有权（epoch / 租约 / 总期限）的复制边界：同样没有从属字段。
    print(f"resumable_upload_assembly: {'已启用' if b_assembly else '未启用'}")
    # 撤销顺序语义的复制边界：同样没有从属字段（影响报告是启用前的只读评估，见在线查询）。
    print(f"credential_order_v1: {'已启用' if b_cred_order else '未启用'}")
    if not b_ref:
        print("提示：chunkref_index 未启用时索引维护与回填都不会开始（只查索引的判定退化为全量复核）。")
    print("说明：这是本节点已应用的标记；启用与否是复制状态，以 Raft 提交结果为准。")
    return 0


def _enable(args, v_subcmd: list, str_feature: str, str_version: str) -> int:
    """把启用命令入队并打印结果；旧二进制无结果协议时不推定已生效。"""
    # 与其它改状态子命令同一协议：优先结构化入队结果。旧二进制没有结果协议时输出
    # 「无法确认生效状态」，绝不推定已生效，并转发脱敏后的底层告警。
    js_result, str_stdout, str_stderr = run_bootstrap_json(
        v_subcmd, getattr(args, "storage_root", None), getattr(args, "server_bin", None))
    if js_result is None and not parse_fields(str_stdout).get("admin_op_id", ""):
        return projects._print_queued(args, v_subcmd[0], None, str_stderr)
    if not getattr(args, "json", False):
        print(f"功能标记：{str_feature}（{str_version} 多数派门控）")
    return projects._print_queued(args, v_subcmd[0], js_result, str_stderr)


def cmd_feature_enable_safe_blob_gc(args) -> int:
    return _enable(args, ["bootstrap-enable-safe-blob-gc"], "safe_blob_gc", "cv=3")


def cmd_feature_enable_chunkref_index(args) -> int:
    return _enable(args, ["bootstrap-enable-chunkref-index"], "chunkref_index", "cv=2")


def cmd_feature_enable_conversion_cancel_resolution(args) -> int:
    return _enable(args, ["bootstrap-enable-conversion-cancel-resolution"],
                   "conversion_cancel_resolution", "cv=3")


def cmd_feature_enable_resumable_upload_assembly(args) -> int:
    return _enable(args, ["bootstrap-enable-resumable-upload-assembly"],
                   "resumable_upload_assembly", "cv=3")


def cmd_feature_enable_credential_order_v1(args) -> int:
    return _enable(args, ["bootstrap-enable-credential-order-v1"],
                   "credential_order_v1", "cv=3")
