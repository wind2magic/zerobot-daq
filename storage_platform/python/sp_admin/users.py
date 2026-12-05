"""用户账号与项目授权管理（docs/ui-username-password-auth-design.md §7）。

后端是分布式引擎的离线引导子命令。改状态命令的入队语义：

- 改状态命令只入队：退出码 0 表示成功入队，提示语一律「已入队，将在节点启动后经 Raft
  提交」，不出现「已禁用 / 已启用 / 已撤销 / 已生效」。
- 结果优先取引擎结构化协议（--json：admin_op_id / queue_seq / commands）；旧二进制没有
  该协议时输出「无法确认生效状态」，不推定已生效，也不吞掉底层告警（转发前脱敏）。
- 用户查询支持 --include-pending：同一停机窗口内可引用队列中更早的待创建用户；默认列表
  仍只有当前有效用户。

凭据与规范化：

- 密码只经交互式 TTY 隐藏输入或一次性 stdin 读取，禁止命令行参数、环境变量、日志与
  shell history；本模块只接受 cli 层读入的密码字符串，经 stdin 传给引擎。
- 用户名规范化与 C++ 服务一致：裁剪 ASCII 首尾空白 + Unicode NFC + case-fold；唯一性由
  引擎按该规范化键判定。
- 密码哈希由引擎（Argon2id）完成；Python 侧不接触哈希，也不打印密码。
"""

from __future__ import annotations

import json
import sys
import unicodedata

from . import projects
from .common import AdminError, kIdPattern
from .engine import parse_fields, parse_json_object, parse_rows, run_bootstrap, run_bootstrap_json

kMinUsernameScalars = 4
kMaxUsernameScalars = 64


def _run(v_argv, args, opt_stdin: str | None = None) -> str:
    return run_bootstrap(v_argv, getattr(args, "storage_root", None),
                         getattr(args, "server_bin", None), opt_stdin=opt_stdin)


def normalize_username(str_username: str) -> str:
    """与 C++ normalizeUsername 一致：裁剪 ASCII 空白 -> NFC -> case-fold。"""
    str_trimmed = str_username.strip(" \t\n\r\f\v")
    str_nfc = unicodedata.normalize("NFC", str_trimmed)
    return str_nfc.casefold()


def _validate_username(str_username: str) -> str:
    str_value = (str_username or "")
    str_trimmed = str_value.strip(" \t\n\r\f\v")
    n_scalars = len(str_trimmed)
    if n_scalars < kMinUsernameScalars or n_scalars > kMaxUsernameScalars:
        raise AdminError("用户名长度必须为 4–64 个字符")
    for c_char in str_trimmed:
        if c_char.isascii():
            if not (c_char.isalnum() or c_char in "._-@"):
                raise AdminError(f"用户名包含非法字符：{c_char!r}")
        elif c_char.isspace() or unicodedata.category(c_char).startswith("C"):
            raise AdminError("用户名不能包含空白或控制字符")
    return str_trimmed


def _validate_password(str_password: str) -> str:
    if str_password is None or str_password == "":
        raise AdminError("密码不能为空")
    if any(unicodedata.category(c) == "Cc" for c in str_password):
        raise AdminError("密码不能包含控制字符")
    return str_password


def _list_user_entries(args, b_include_pending: bool = True):
    """按序返回用户条目与 pending 协议是否可用的标志。

    Args:
        args: CLI 命名空间；使用 storage_root 与 server_bin。
        b_include_pending: 是否要求引擎附带队列中的待创建用户。

    Returns:
        (条目列表, 协议是否可用)；条目形如
        {"user_id", "username", "name_normalized", "state", "queue_seq"}，state 取
        applied / disabled / pending。

    Note:
        旧二进制没有结构化协议时回退人类可读行，结果只有已应用用户，pending 不可见。
    """

    v_argv = ["bootstrap-list-users", "--json"]
    if b_include_pending:
        v_argv.append("--include-pending")
    str_stdout = _run(v_argv, args)
    js_result = parse_json_object(str_stdout)
    if js_result is not None and isinstance(js_result.get("users"), list):
        return list(js_result["users"]), True
    v_entries = []
    for v_row in parse_rows(str_stdout):
        if len(v_row) < 2:
            continue
        v_entries.append({"user_id": v_row[0],
                          "username": v_row[1],
                          "name_normalized": normalize_username(v_row[1]),
                          "state": v_row[2] if len(v_row) > 2 else "applied",
                          "queue_seq": None})
    return v_entries, False


def _find_user_entry(args, str_username: str):
    """按规范化用户名定位用户条目；同名重复时明确失败（不任意挑一个，§10.2）。

    Args:
        args: CLI 命名空间；使用 storage_root 与 server_bin。
        str_username: 用户名原始文本，比较前先规范化。

    Returns:
        条目 dict；state 可能为 pending，调用方据此说明该用户尚在队列中。

    Raises:
        AdminError: 存在多条同名条目，或没有匹配条目。
    """

    str_wanted = normalize_username(str_username)
    v_matches = [entry for entry, b_pending in
                 ((entry, entry.get("state") == "pending")
                  for entry in _list_user_entries(args, b_include_pending=True)[0])
                 if normalize_username(entry.get("username", "")) == str_wanted]
    if len(v_matches) > 1:
        raise AdminError(f"同名用户冲突：{str_username}（请先用 user list --include-pending 消歧）")
    if not v_matches:
        raise AdminError(f"用户不存在：{str_username}")
    return v_matches[0]


def _find_user_id(args, str_username: str) -> str:
    """经引擎列出用户，按规范化用户名定位 user_id（允许引用队列中的待创建用户）。"""

    return _find_user_entry(args, str_username)["user_id"]


def _parse_queued_result(args, v_argv, opt_stdin=None):
    """跑改状态子命令：优先结构化结果，旧二进制回退人类可读输出（不推定已生效）。"""

    js_result, str_stdout, str_stderr = run_bootstrap_json(
        v_argv, getattr(args, "storage_root", None), getattr(args, "server_bin", None),
        opt_stdin=opt_stdin)
    return js_result, parse_fields(str_stdout), str_stderr


def _print_queued(args, str_action: str, js_result, str_stderr: str = "") -> int:
    """与 projects 包一致的入队输出（共用语义，避免两处措辞漂移）。"""

    from .engine import sanitize_text

    return projects._print_queued(args, str_action, js_result, sanitize_text(str_stderr))


def cmd_user_create(args) -> int:
    """入队用户创建命令，密码经 stdin 传给引擎。"""
    str_username = _validate_username(args.username)
    str_password = _validate_password(getattr(args, "password", None) or "")
    v_projects = list(args.project or [])
    if not v_projects:
        raise AdminError("user create 必须显式指定至少一个 --project")
    # 规范化后再传给引擎：大写/带空白的 ID 与引擎键不一致，透传会让 create 成功
    # 却写出一条永远匹配不上的授权（engine 按规范化后的键比较，见 §4.2.2）。
    v_projects = [projects._normalize_project_id(str_project_id) for str_project_id in v_projects]
    v_argv = ["bootstrap-user", str_username]
    # 三节点必须逐台使用同一显式用户 ID（docs/ui-username-password-auth-design.md §7）：
    # 不传 --id 时引擎每次生成随机 ID，各节点账号/授权/撤权会分叉；显式 --id 同时让
    # "重试仍是同一命令"可操作（§10.2）。
    str_user_id_arg = (getattr(args, "user_id", "") or "").strip()
    if str_user_id_arg:
        if not kIdPattern.match(str_user_id_arg.lower()):
            raise AdminError(f"非法用户 ID：{str_user_id_arg!r}")
        v_argv += ["--id", str_user_id_arg.lower()]
    str_display_name = getattr(args, "display_name", None)
    if str_display_name:
        v_argv += ["--display-name", str_display_name]
    for str_project_id in v_projects:
        v_argv += ["--project", str_project_id]
        if getattr(args, "write", False):
            v_argv.append("--write")
    # 密码经 stdin 传入引擎，不经命令行（不进 shell history / 进程列表）。
    js_result, map_fields, str_stderr = _parse_queued_result(
        args, v_argv, opt_stdin=str_password + "\n")
    if js_result is None and not map_fields.get("user_id", ""):
        # 旧二进制且输出里没有 user_id：无法确认，但命令确实已受理（退出码 0）。
        return _print_queued(args, "bootstrap-user", None, str_stderr)
    return _print_queued(args, "bootstrap-user", js_result, str_stderr)


def cmd_user_list(args) -> int:
    """列出当前有效用户；--include-pending 时一并列出队列中的待创建用户。"""
    b_include_pending = bool(getattr(args, "include_pending", False))
    v_entries, b_pending_supported = _list_user_entries(args, b_include_pending=b_include_pending)
    if b_include_pending and not b_pending_supported:
        raise AdminError("本引擎二进制不支持 --include-pending（无法列出队列中待创建的用户）")
    if getattr(args, "json", False):
        print(json.dumps({"users": v_entries}, ensure_ascii=False))
        return 0
    if not v_entries:
        print("没有用户")
        return 0
    print(f"{'user_id':<34} {'state':<9} username")
    n_pending = 0
    for entry in v_entries:
        str_state = entry.get("state", "applied")
        if str_state == "pending":
            n_pending += 1
        str_suffix = ""
        if entry.get("queue_seq") is not None:
            str_suffix = f" (queue_seq={entry['queue_seq']})"
        print(f"{entry.get('user_id', ''):<34} {str_state:<9} "
              f"{entry.get('username', '')}{str_suffix}")
    print(f"共 {len(v_entries)} 个用户（其中待创建 {n_pending} 个）")
    return 0


def cmd_user_grant_project(args) -> int:
    """入队用户对单个项目的授权命令。"""
    entry = _find_user_entry(args, args.username)
    # 规范化并校验项目可引用（允许引用队列中更早的待创建项目）：引擎按规范化后的 project_id
    # 写授权键，透传原始 ID（大写/带空白）会写出一条永远匹配不上的授权（§4.2.2）。
    str_project_id = projects._require_project(args, args.project)
    v_argv = ["bootstrap-grant-project", entry["user_id"], str_project_id]
    if getattr(args, "write", False):
        v_argv.append("--write")
    js_result, map_fields, str_stderr = _parse_queued_result(args, v_argv)
    if entry.get("state") == "pending":
        # --json 时 stdout 必须是单个 JSON 对象：提示改写 stderr，避免调用方
        # json.loads(stdout) 因多出一行提示而失败。
        print(f"注意：用户 {args.username} 自身仍在队列中（queue_seq={entry.get('queue_seq')}），"
              "本授权按其后的队列顺序提交。",
              file=sys.stderr if getattr(args, "json", False) else sys.stdout)
    return _print_queued(args, "bootstrap-grant-project", js_result, str_stderr)


def cmd_user_revoke_project(args) -> int:
    """入队用户对单个项目的撤权命令。"""
    entry = _find_user_entry(args, args.username)
    # 同样规范化 + 可引用性校验：引擎的 revoke 对不存在的键也返回成功，若不校验，打错或
    # 大写 ID 时 CLI 会提示成功而真实授权仍在（§4.2.2）。
    str_project_id = projects._require_project(args, args.project)
    js_result, map_fields, str_stderr = _parse_queued_result(
        args, ["bootstrap-revoke-project", entry["user_id"], str_project_id])
    return _print_queued(args, "bootstrap-revoke-project", js_result, str_stderr)


def cmd_user_disable(args) -> int:
    """按用户名入队禁用命令。"""
    # 只按用户名定位（允许引用队列中的待创建用户）；pending 信息由授权类命令单独展示。
    str_user_id = _find_user_id(args, args.username)
    js_result, map_fields, str_stderr = _parse_queued_result(
        args, ["bootstrap-disable-user", str_user_id])
    return _print_queued(args, "bootstrap-disable-user", js_result, str_stderr)


def cmd_user_enable(args) -> int:
    """按用户名入队启用命令。"""
    str_user_id = _find_user_id(args, args.username)
    js_result, map_fields, str_stderr = _parse_queued_result(
        args, ["bootstrap-enable-user", str_user_id])
    return _print_queued(args, "bootstrap-enable-user", js_result, str_stderr)


def cmd_user_revoke_sessions(args) -> int:
    """按用户名入队会话吊销命令。"""
    str_user_id = _find_user_id(args, args.username)
    js_result, map_fields, str_stderr = _parse_queued_result(
        args, ["bootstrap-revoke-user-sessions", str_user_id])
    return _print_queued(args, "bootstrap-revoke-user-sessions", js_result, str_stderr)
