"""项目与令牌管理（设计文档 §4）；后端是分布式引擎的离线引导子命令。

改状态命令的入队语义：

- 改状态命令只入队：退出码 0 表示成功入队，提示语一律是「已入队，将在节点启动后经
  Raft 提交」，不出现「已吊销 / 已禁用 / 已撤销 / 已生效」。
- 结果优先取引擎结构化协议（bootstrap-* --json）里的 admin_op_id / queue_seq；旧二进制
  没有该协议时输出「无法确认生效状态」，不推定已生效，也不吞掉底层告警（转发前脱敏）。
- 项目查询支持 --include-pending：同一停机窗口内可引用队列中更早的待创建目标；默认列表
  仍只有当前有效项目。

标识与凭据：

- 项目 ID 为引擎生成的 32 位小写十六进制随机值。
- 令牌明文 32 字节随机 → 64 位十六进制，由引擎生成，只在签发时输出一次。
- 引擎只保存 SHA-256 摘要，list 永不显示明文。
"""

from __future__ import annotations

import json

from .common import AdminError, kDigestPattern, kIdPattern, token_digest
from .engine import (parse_fields, parse_json_object, parse_rows, run_bootstrap,
                     run_bootstrap_json, sanitize_text)

k_queued_notice = "已入队，将在节点启动后经 Raft 提交对全集群生效"
k_unconfirmed_notice = "无法确认生效状态（引擎未提供结构化入队结果协议）"


# 引导子命令的公共参数来源：命令行 --storage-root/--server-bin 覆盖环境变量。
def _run(v_argv, args) -> str:
    return run_bootstrap(v_argv, getattr(args, "storage_root", None),
                         getattr(args, "server_bin", None))


def _normalize_project_id(str_project_id: str) -> str:
    str_value = (str_project_id or "").strip().lower()
    if not kIdPattern.match(str_value):
        raise AdminError(f"非法项目 ID（应为 32 位小写十六进制）：{str_project_id!r}")
    return str_value


def _list_project_entries(args, b_include_pending: bool = True):
    """按序返回项目条目与 pending 协议是否可用的标志。

    Args:
        args: CLI 命名空间；使用 storage_root 与 server_bin。
        b_include_pending: 是否要求引擎附带队列中的待创建项目。

    Returns:
        (条目列表, 协议是否可用)；条目形如
        {"project_id", "name", "state": "applied"|"pending", "queue_seq": int|None}。

    Note:
        旧二进制忽略 --json 并输出人类可读行时，回退结果只有已应用项目，pending 不可见；
        调用方据此决定还能否引用本停机窗口内的待创建目标。
    """

    v_argv = ["bootstrap-list-projects", "--json"]
    if b_include_pending:
        v_argv.append("--include-pending")
    str_stdout = _run(v_argv, args)
    js_result = parse_json_object(str_stdout)
    if js_result is not None and isinstance(js_result.get("projects"), list):
        return list(js_result["projects"]), True
    # 旧二进制兼容：人类可读行 "<project_id> <name>"（pending 不可见）。
    v_entries = [{"project_id": v_row[0],
                  "name": v_row[1] if len(v_row) > 1 else "",
                  "state": "applied",
                  "queue_seq": None}
                 for v_row in parse_rows(str_stdout) if v_row]
    return v_entries, False


def _list_project_ids(args) -> dict:
    """返回 {project_id: name}（**只含已应用项目**，供默认列表与既有调用方使用）。"""

    v_entries, _ = _list_project_entries(args, b_include_pending=False)
    return {entry["project_id"]: entry.get("name", "") for entry in v_entries
            if entry.get("state") != "pending"}


def _require_project(args, str_project_id: str) -> str:
    """规范化并校验项目可引用：已应用项目与队列中更早的待创建项目都算（§10.2）。

    Args:
        args: CLI 命名空间；使用 storage_root 与 server_bin。
        str_project_id: 待校验的项目 ID 文本。

    Returns:
        规范化后的小写项目 ID。

    Raises:
        AdminError: ID 格式非法，或项目既不在已应用集也不在待创建集。

    Note:
        客户端预检查只保证 ID 格式与依赖顺序看起来成立；存在性由 apply 按 Raft 顺序裁决。
        引用 pending 项目时若前序创建最终失败，整条链留在队列里，可由队列诊断定位。
    """

    str_value = _normalize_project_id(str_project_id)
    v_entries, b_pending_supported = _list_project_entries(args, b_include_pending=True)
    for entry in v_entries:
        if entry.get("project_id") == str_value:
            return str_value
    if not b_pending_supported:
        raise AdminError(
            f"项目不存在：{str_value}（本引擎二进制不支持 --include-pending，无法引用本停机"
            "窗口内尚未提交的待创建项目）")
    raise AdminError(f"项目不存在：{str_value}")


def _parse_queued_result(args, v_argv, opt_stdin=None):
    """跑改状态子命令：优先结构化结果，旧二进制回退人类可读输出（不推定已生效）。"""

    js_result, str_stdout, str_stderr = run_bootstrap_json(
        v_argv, getattr(args, "storage_root", None), getattr(args, "server_bin", None),
        opt_stdin=opt_stdin)
    return js_result, parse_fields(str_stdout), sanitize_text(str_stderr)


def _print_queued(args, str_action: str, js_result, str_stderr: str) -> int:
    """打印入队结果：区分「已入队」与「已生效」，并转发脱敏后的引擎告警。"""

    if js_result is None:
        # 旧二进制：没有可验证的结果协议 → 既不推断已生效，也不吞掉底层告警。
        if getattr(args, "json", False):
            print(json.dumps({"status": "UNCONFIRMED", "action": str_action,
                              "notice": k_unconfirmed_notice}, ensure_ascii=False))
        else:
            print(f"{k_unconfirmed_notice}：{str_action}")
        if str_stderr.strip():
            print(f"引擎输出：{str_stderr.strip()}")
        return 0
    v_commands = list(js_result.get("commands") or [])
    if getattr(args, "json", False):
        js_out = dict(js_result)
        js_out.setdefault("action", str_action)
        print(json.dumps(js_out, ensure_ascii=False))
        return 0
    print(f"{k_queued_notice}：{str_action}")
    str_op_id = str(js_result.get("admin_op_id", ""))
    if str_op_id:
        print(f"admin_op_id: {str_op_id}")
    if js_result.get("queue_seq") is not None:
        print(f"queue_seq: {js_result['queue_seq']}")
    if len(v_commands) > 1:
        # 多条依赖命令必须全部可见（只给最后一条会让运维误判链长与顺序）。
        print(f"命令数：{len(v_commands)}（按入队顺序）")
        for n_index, js_command in enumerate(v_commands, start=1):
            print(f"  [{n_index}] {js_command.get('action', '')} "
                  f"admin_op_id={js_command.get('admin_op_id', '')} "
                  f"queue_seq={js_command.get('queue_seq', '')}")
    if str_stderr.strip():
        print(f"引擎告警：{str_stderr.strip()}")
    print("注意：退出码 0 只表示成功入队，不表示已生效；实际结果用队列诊断或复制的管理结果查询确认。")
    return 0


def cmd_project_create(args) -> int:
    """入队项目创建命令；显式 --id 让重试复现同一条命令。"""
    str_name = (args.name or "").strip()
    if not str_name:
        raise AdminError("项目名不能为空")
    v_argv = ["bootstrap-project", str_name]
    # 显式 --id 让"重试仍是同一命令"可操作（§10.2：重试不得悄悄改 admin_op_id/载荷）。
    str_id_arg = (getattr(args, "project_id", "") or "").strip().lower()
    if str_id_arg:
        v_argv += ["--id", _normalize_project_id(str_id_arg)]
    js_result, map_fields, str_stderr = _parse_queued_result(args, v_argv)
    if js_result is None and not map_fields.get("project_id", ""):
        raise AdminError("引擎未返回项目 ID，也无法确认入队结果")
    return _print_queued(args, "bootstrap-project", js_result, str_stderr)


def cmd_project_list(args) -> int:
    """列出当前有效项目；--include-pending 时一并列出队列中的待创建项目。"""
    b_include_pending = bool(getattr(args, "include_pending", False))
    v_entries, b_pending_supported = _list_project_entries(
        args, b_include_pending=b_include_pending)
    if b_include_pending and not b_pending_supported:
        raise AdminError("本引擎二进制不支持 --include-pending（无法列出队列中待创建的项目）")
    if getattr(args, "json", False):
        print(json.dumps({"projects": v_entries}, ensure_ascii=False))
        return 0
    if not v_entries:
        print("没有项目")
        return 0
    print(f"{'project_id':<34} {'state':<8} name")
    n_pending = 0
    for entry in v_entries:
        str_state = entry.get("state", "applied")
        if str_state == "pending":
            n_pending += 1
        str_suffix = ""
        if entry.get("queue_seq") is not None:
            str_suffix = f" (queue_seq={entry['queue_seq']})"
        print(f"{entry.get('project_id', ''):<34} {str_state:<8} "
              f"{entry.get('name', '')}{str_suffix}")
    print(f"共 {len(v_entries)} 个项目（其中待创建 {n_pending} 个）")
    return 0


def cmd_token_issue(args) -> int:
    """按项目入队令牌签发命令，并在签发成功后打印一次明文。"""
    str_project_id = _require_project(args, args.project)
    # 令牌由引擎生成（不经命令行，避免明文进入 shell history 与进程列表）。
    v_argv = ["bootstrap-token", str_project_id]
    if args.write:
        v_argv.append("--write")
    js_result, map_fields, str_stderr = _parse_queued_result(args, v_argv)
    if js_result is None:
        if not map_fields.get("token", ""):
            raise AdminError("引擎未返回令牌明文，也无法确认入队结果")
        return _print_queued(args, "bootstrap-token", None, str_stderr)
    str_token = str(js_result.get("token", ""))
    if not str_token:
        raise AdminError("引擎未返回令牌明文（结构化结果里没有 token 字段）")
    return _print_token_issued(args, str_token, str_project_id, js_result)


def _print_token_issued(args, str_token: str, str_project_id: str, js_result) -> int:
    """令牌明文只在此处出现一次；随后与其它入队结果一起说明尚未生效。"""

    str_digest = token_digest(str_token)
    if getattr(args, "json", False):
        js_out = dict(js_result)
        js_out["token"] = str_token
        js_out["digest"] = str_digest
        js_out["project_id"] = str_project_id
        js_out["can_write"] = bool(args.write)
        print(json.dumps(js_out, ensure_ascii=False))
        return 0
    print("注意：令牌明文只显示这一次，请立即保存到安全位置；引擎只保存 SHA-256 摘要。")
    print(f"token: {str_token}")
    print(f"digest: {str_digest}")
    print(f"project_id: {str_project_id}")
    print(f"can_write: {'true' if args.write else 'false'}")
    return _print_queued(args, "bootstrap-token", js_result, "")


def cmd_token_list(args) -> int:
    """列出项目下的令牌摘要与权限、状态；明文不可恢复。"""
    str_project_id = _require_project(args, args.project)
    print(f"项目 {str_project_id} 的令牌（只显示摘要，明文不可恢复）")
    v_rows = parse_rows(_run(["bootstrap-list-tokens", str_project_id], args))
    if not v_rows:
        print("  无令牌")
        return 0
    for v_row in v_rows:
        # <digest> <write|read> <active|revoked>
        str_digest = v_row[0]
        str_perm = v_row[1] if len(v_row) > 1 else "read"
        str_state = "已吊销" if len(v_row) > 2 and v_row[2] == "revoked" else "有效"
        print(f"  {str_digest}  {str_perm:>5}  {str_state:<6}")
    return 0


def cmd_token_revoke(args) -> int:
    """按摘要入队单个令牌的吊销命令。"""
    str_digest = (args.digest or "").strip().lower()
    if not kDigestPattern.match(str_digest):
        raise AdminError(f"非法令牌摘要（应为 64 位小写十六进制）：{args.digest!r}")
    js_result, map_fields, str_stderr = _parse_queued_result(
        args, ["bootstrap-revoke-token", str_digest])
    return _print_queued(args, "bootstrap-revoke-token", js_result, str_stderr)


def cmd_token_revoke_all(args) -> int:
    """批量吊销令牌（§11.3 第 6 步：恢复后按策略吊销并重签）。"""

    str_project_id = (args.project or "").strip().lower()
    if str_project_id:
        str_project_id = _require_project(args, str_project_id)
        return _revoke_all_for_project(args, str_project_id)
    n_scopes = 0
    for str_scope in _list_project_ids(args):
        _revoke_all_for_project(args, str_scope)
        n_scopes += 1
    if getattr(args, "json", False):
        print(json.dumps({"status": "QUEUED", "action": "bootstrap-revoke-all-tokens",
                          "scopes": n_scopes}, ensure_ascii=False))
        return 0
    print("请为仍在使用的项目重新签发令牌（sp-admin token issue）。")
    return 0


def _revoke_all_for_project(args, str_project_id: str) -> int:
    """为单个项目入队全量吊销命令并打印结果。"""
    js_result, map_fields, str_stderr = _parse_queued_result(
        args, ["bootstrap-revoke-all-tokens", str_project_id])
    return _print_queued(args, "bootstrap-revoke-all-tokens", js_result, str_stderr)
