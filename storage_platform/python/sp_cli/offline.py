"""统一 `sp offline` 入口：旧 sp-admin 叶子命令与固定的原生离线工具。

本模块只负责**分派**，不重新实现业务规则：

- 旧 `sp-admin` 的全部已登记叶子命令原样转发到 :func:`sp_admin.cli.main`，输出、
  提示语、退出码与历史行为保持不变（含历史上混合离线文件与在线发布的
  `collection` / `feedback` 子命令）。叶子集合直接从 sp-admin 解析器推导，不在
  本模块重复维护命令表。
- 新增/开放的原生停机工具使用**固定名称与精确参数**转发给 `storage-server`：
  `inspect-state`、`audit-manifests`、`rebuild-snapshot`、`repair-snapshot`、
  `migrate-state`。子进程环境复用 :mod:`sp_admin.engine` 的解析与白名单，不继承
  任意 `LD_*`/令牌变量。
- 首批管理员用 `bootstrap-admin` 创建：密码只从受保护文件、stdin 或 `getpass`
  读取，绝不出现在 argv；底层仍调用原生 `bootstrap-user ... --admin`。
- 本机 AI key 初始化用 `ai-configure-key`，延迟导入 `sp_worker.ai_configure_key`；
  未安装 Worker 时给出安装提示，不联网、不接触密钥明文日志。

安全边界：

- 不提供 `sp offline native <任意子命令> ...` 之类的透传口；未知的原生命令名一律
  拒绝，不会被转发给 `storage-server`。
- 不隐式启动服务；所有原生工具与写命令都遵循引擎自己的实例锁规则。
- `collection publish-capture`、`feedback receive`、`feedback migrate-pins --apply`
  在统一离线入口一律拒绝并指向顶层在线命令；`feedback migrate-pins` 仅保留 dry-run。
  `--apply` 的 argparse 长选项缩写（如 `--ap`）也被识别并拒绝。
- `repair-snapshot` 默认 dry-run（与原生一致），只有显式 `--apply`/`--confirm`
  才写回；本模块不会替操作者补上危险参数。
- `sp offline token issue` 必须显式给出 `--secret-output`：先创建 0600 私有暂存文件，
  令牌只写该文件，stdout 只保留去掉 token 的 QUEUED 元数据；直接使用
  `sp-admin token issue` 仍保留历史的“明文打印一次”契约。
"""

from __future__ import annotations

import argparse
import getpass
import re
import subprocess
import sys
import unicodedata
from functools import lru_cache
from typing import Dict, List, Optional, Sequence, Tuple

from sp_admin import cli as sp_admin_cli
from sp_admin import engine as sp_admin_engine
from sp_admin.common import AdminError, kIdPattern

from .http import HttpCliError, _ExclusiveSink

# 原生离线工具：固定名称 -> 精确参数。未列出的 storage-server 子命令不可达。
k_native_commands: Tuple[str, ...] = (
    "inspect-state",
    "audit-manifests",
    "rebuild-snapshot",
    "repair-snapshot",
    "migrate-state",
)

# 混合历史工作流的在线要求（只用于帮助文本；实际行为仍由原命令决定）。
k_online_requirements: Dict[Tuple[str, str], str] = {
    ("collection", "publish-capture"):
        "sp offline 不提供；请改用顶层 `sp collection publish-capture`（在线）。",
    ("feedback", "receive"):
        "sp offline 不提供；请改用顶层 `sp feedback receive`（在线）。",
    ("feedback", "migrate-pins"):
        "sp offline 仅保留 dry-run；--apply（含 --ap 等缩写）请改用顶层 "
        "`sp feedback migrate-pins --apply`。",
    ("feedback", "receipts"):
        "本地只读：只读 state-dir，不联系服务端。",
    ("feedback", "pack"):
        "离线纯文件：不联网、不读 HDF5 内容、不修改源目录。",
    ("feedback", "recorder-facts"):
        "离线纯文件：按明确的采集尝试、控制变化和操作员事实生成现有回流格式。",
    ("feedback", "aggregate"):
        "离线纯文件：聚合已核验的线上尝试证据，仅作诊断，不生成自动复采结论。",
    ("collection", "unpack-issue"):
        "离线纯文件：核验签发响应后创建 outbound 目录。",
    ("collection", "verify"):
        "离线纯文件：只读核验交接目录。",
    ("collection", "pack-return"):
        "离线纯文件：按签发要求打包 return 目录。",
    ("collection", "export"):
        "离线纯文件：由证据导出响应生成 evidence/CSV/checksums。",
    ("collection", "pack-capture"):
        "离线纯文件：生成 credential-free 便携采集目录。",
    ("lineage", "check"):
        "离线纯文件：只读校验血缘交接目录。",
    ("lineage", "pack"):
        "离线纯文件：原字节复制并生成新的血缘交接目录。",
}

_TOKEN_RE = re.compile(r"^[0-9a-f]{64}$")
_SECRET_OUTPUT_OPTION = "--secret-output"


@lru_cache(maxsize=1)
def _legacy_leaf_paths() -> Tuple[Tuple[str, ...], ...]:
    """从当前 sp-admin 解析器推导叶子路径，避免在统一入口重复维护命令表。"""

    v_paths: List[Tuple[str, ...]] = []

    def _walk(parser: argparse.ArgumentParser, v_prefix: Tuple[str, ...]) -> None:
        v_subs = [action for action in parser._actions
                  if isinstance(action, argparse._SubParsersAction)]
        if not v_subs:
            v_paths.append(v_prefix)
            return
        for action in v_subs:
            for str_name, child in action.choices.items():
                _walk(child, v_prefix + (str_name,))

    _walk(sp_admin_cli.build_parser(), ())
    return tuple(v_paths)


@lru_cache(maxsize=1)
def _legacy_groups() -> Dict[str, Tuple[str, ...]]:
    """叶子路径首词 -> 该组叶子（保持解析器顺序）。"""

    map_groups: Dict[str, List[str]] = {}
    for v_path in _legacy_leaf_paths():
        if len(v_path) > 1:
            map_groups.setdefault(v_path[0], []).append(v_path[1])
    return {str_group: tuple(v_leaves) for str_group, v_leaves in map_groups.items()}


@lru_cache(maxsize=1)
def _legacy_top_leaves() -> Tuple[str, ...]:
    """无子解析器的顶层叶子命令（如 backup/restore/export-training）。"""

    return tuple(v_path[0] for v_path in _legacy_leaf_paths() if len(v_path) == 1)


def _legacy_help_lines() -> List[str]:
    """按组渲染旧 sp-admin 叶子命令，含混合工作流的在线要求。"""

    v_lines = [
        f"旧 sp-admin 叶子命令（共 {len(_legacy_leaf_paths())} 个；原样转发，"
        "在线便利别名除外）:",
    ]
    for str_group, v_leaves in _legacy_groups().items():
        v_lines.append(f"  {str_group}  " + " | ".join(v_leaves))
        for str_leaf in v_leaves:
            str_note = k_online_requirements.get((str_group, str_leaf))
            if str_note:
                v_lines.append(f"      {str_group} {str_leaf}: {str_note}")
    for str_leaf in _legacy_top_leaves():
        v_lines.append(f"  {str_leaf}")
    v_lines.extend([
        "  其余 project/token/user/feature/queue/gc/cluster/placement/repair 及",
        "  backup/restore/export-training 都是停机离线命令：改状态只入队，查询读本节点",
        "  已应用状态；引擎实例锁由 storage-server 自己执行。sp-admin token issue 的",
        "  明文只在 stdout 出现一次；sp offline token issue 必须 --secret-output（见下）。",
        "  在线别名 `collection publish-capture` / `feedback receive` /",
        "  `feedback migrate-pins --apply` 在 sp offline 一律拒绝并指向顶层 sp 命令。",
    ])
    return v_lines


def offline_help() -> str:
    """返回 `sp offline --help` 的帮助文本。"""

    v_lines = [
        "用法: sp offline <命令> [参数...]",
        "",
        "停机/离线运维入口。分派到旧 sp-admin 叶子命令或固定名称的原生工具；",
        "不隐式启动 storage-server，也不透传任意原生参数。",
        "",
    ]
    v_lines.extend(_legacy_help_lines())
    v_lines.extend([
        "",
        "原生离线工具（固定名称、精确参数；均要求服务停止）:",
        "  inspect-state       只读体检。退出码 0=完成且健康，2=完成但现场异常",
        "                      （stdout/stderr 原样输出，2 不是用法错误），1=检测未完成。",
        "  audit-manifests     只读清单路径存量审计；退出码 2 表示未取得实例锁。",
        "  rebuild-snapshot    从完好的 MetaState 重建快照；无额外参数。",
        "  repair-snapshot [--apply|--confirm]",
        "                      默认 dry-run（不写文件）；显式 --apply/--confirm 才写回。",
        "  migrate-state [--dry-run]",
        "                      项目记录键空间迁移；--dry-run 只列计划、零写入。",
        "",
        "首批管理员与本地密钥:",
        "  bootstrap-admin --project <id> [--project <id> ...] [--write]",
        "                  [--username bootstrap-admin] [--display-name <name>]",
        "                  [--id <32hex>] [--password-file <0600 文件>] [--json]",
        "                  密码也可从 stdin 或 TTY getpass 读取；绝不接受 argv 明文。",
        "  ai-configure-key --key-file <绝对路径>",
        "                  本地交互式写入 owner-only AI API key；需要已安装 Worker。",
        "  token issue ... --secret-output <路径>",
        "                  统一 CLI 必填：先预留 0600 文件，明文令牌只写该文件，",
        "                  stdout 只保留 QUEUED 元数据；sp-admin 直接调用行为不变。",
        "",
        "公共选项（原生工具）: --storage-root <目录>  --server-bin <路径>",
        "缺省分别读取 STORAGE_ROOT / SP_SERVER_BIN。",
        "",
        "注意: 本入口不会自行启动 storage-server；三个在线便利别名",
        "`collection publish-capture`、`feedback receive`、`feedback migrate-pins --apply`",
        "在 sp offline 被拒绝，请改用顶层 `sp collection publish-capture`、",
        "`sp feedback receive`、`sp feedback migrate-pins --apply`。",
    ])
    return "\n".join(v_lines) + "\n"


def _split_leading_globals(v_argv: Sequence[str]) -> int:
    """返回第一个非全局选项的下标；只跳过 sp-admin 顶层支持的全局选项。"""

    n_index = 0
    while n_index < len(v_argv):
        str_arg = v_argv[n_index]
        if str_arg == "--log-level":
            n_index += 2 if n_index + 1 < len(v_argv) else 1
            continue
        if str_arg.startswith("--log-level="):
            n_index += 1
            continue
        break
    return n_index


def _parse_or_exit(parser: argparse.ArgumentParser, v_argv: Sequence[str]):
    """解析参数；argparse 的 SystemExit 转成 (None, 退出码)，保持 run_* 返回 int。"""

    try:
        return parser.parse_args(list(v_argv)), None
    except SystemExit as exc:
        n_code = exc.code if isinstance(exc.code, int) else 2
        return None, int(n_code)


def _harden_parser_errors(parser: argparse.ArgumentParser) -> None:
    """让 argparse 错误只报固定文案，不回显任何可能被误当秘密的 argv 值。"""

    def _safe_error(_message: str) -> None:
        parser.print_usage(sys.stderr)
        parser.exit(2, f"{parser.prog}: error: invalid arguments\n")

    parser.error = _safe_error  # type: ignore[method-assign]
    for action in parser._actions:
        if isinstance(action, argparse._SubParsersAction):
            for child in action.choices.values():
                _harden_parser_errors(child)


def _run_native_process(v_argv: Sequence[str], opt_storage_root: Optional[str],
                        opt_server_bin: Optional[str],
                        opt_stdin: Optional[str] = None) -> int:
    """运行白名单原生命令：复用 sp_admin 的解析/环境，原样转发 stdout/stderr/退出码。"""

    try:
        path_bin = sp_admin_engine.resolve_server_bin(opt_server_bin)
        path_root = sp_admin_engine.resolve_storage_root(opt_storage_root)
        map_env = sp_admin_engine._bootstrap_env(str(path_root))
        res = subprocess.run(
            [str(path_bin), *v_argv],
            env=map_env,
            input=opt_stdin,
            capture_output=True,
            text=True,
            check=False,
        )
    except AdminError as exc:
        print(f"sp offline: {exc}", file=sys.stderr)
        return 2
    except OSError as exc:
        print(f"sp offline: 无法执行原生工具：{exc}", file=sys.stderr)
        return 2

    # 原样转发：尤其 inspect-state/rebuild-snapshot/repair-snapshot 的退出码 2
    # 表示“完成但现场异常”，不能在这里改写成异常或成功。
    if res.stdout:
        sys.stdout.write(res.stdout)
        sys.stdout.flush()
    if res.stderr:
        sys.stderr.write(res.stderr)
        sys.stderr.flush()
    return int(res.returncode)


def _native_parser(str_command: str) -> argparse.ArgumentParser:
    """构造单个原生命令的精确参数解析器。"""

    descriptions = {
        "inspect-state": "只读体检；退出码 2 表示完成但现场异常。",
        "audit-manifests": "只读清单路径存量审计；须停机。",
        "rebuild-snapshot": "从完好的 MetaState 重建快照；须停机。",
        "repair-snapshot": "默认 dry-run；--apply/--confirm 才写回 v2 快照。",
        "migrate-state": "项目记录键空间迁移；--dry-run 只列计划。",
    }
    parser = argparse.ArgumentParser(
        prog=f"sp offline {str_command}",
        description=descriptions[str_command],
        allow_abbrev=False,
    )
    parser.add_argument("--storage-root", default=None,
                        help="引擎数据目录；缺省读取 STORAGE_ROOT")
    parser.add_argument("--server-bin", default=None,
                        help="storage-server 路径；缺省读取 SP_SERVER_BIN")
    if str_command == "repair-snapshot":
        group = parser.add_mutually_exclusive_group()
        group.add_argument("--apply", action="store_true",
                           help="写回重建结果；默认 dry-run")
        group.add_argument("--confirm", action="store_true",
                           help="与 --apply 同义的原生确认别名")
    elif str_command == "migrate-state":
        parser.add_argument("--dry-run", action="store_true",
                            help="只列出将迁移的记录，不写任何键")
    return parser


def _run_native_command(str_command: str, v_argv: Sequence[str]) -> int:
    """解析并执行一个固定名称的原生命令。"""

    parser = _native_parser(str_command)
    args, n_exit = _parse_or_exit(parser, v_argv)
    if args is None:
        return int(n_exit)
    v_native = [str_command]
    if str_command == "repair-snapshot":
        if args.apply:
            v_native.append("--apply")
        elif args.confirm:
            v_native.append("--confirm")
    elif str_command == "migrate-state" and args.dry_run:
        v_native.append("--dry-run")
    return _run_native_process(v_native, args.storage_root, args.server_bin)


def _validate_password_text(str_password: str) -> str:
    """与 sp-admin 账号入口一致：非空且不含控制字符。"""

    if not isinstance(str_password, str) or str_password == "":
        raise AdminError("密码不能为空")
    if any(unicodedata.category(str_char) == "Cc" for str_char in str_password):
        raise AdminError("密码不能包含控制字符")
    return str_password


def _read_password_file(str_path: str) -> str:
    """复用统一 CLI 的私有文件读取器（no-follow/属主/0600/硬链接门禁）。"""

    from .session import CliError, read_private_text

    try:
        str_text = read_private_text(str_path, n_max_bytes=4096)
    except CliError as exc:
        raise AdminError(f"密码文件不可用：{exc}") from None
    except FileNotFoundError:
        raise AdminError(f"密码文件不存在：{str_path}") from None
    str_line = str_text.split("\n", 1)[0]
    if str_line.endswith("\r"):
        str_line = str_line[:-1]
    return _validate_password_text(str_line)


def _read_stdin_password() -> str:
    """从非 TTY stdin 读取一行密码（受保护管道/CI）。"""

    if sys.stdin is None:
        raise AdminError("未能从 stdin 读取密码")
    str_line = sys.stdin.readline()
    if not str_line:
        raise AdminError("未能从 stdin 读取密码（非交互环境需通过受保护管道提供）")
    if str_line.endswith("\n"):
        str_line = str_line[:-1]
    if str_line.endswith("\r"):
        str_line = str_line[:-1]
    return _validate_password_text(str_line)


def _read_interactive_password() -> str:
    """TTY 下 getpass 两次；失败/不一致即拒绝，不回显。"""

    try:
        str_first = getpass.getpass("管理员密码: ")
        str_second = getpass.getpass("再次输入: ")
    except (EOFError, KeyboardInterrupt):
        raise AdminError("已取消密码输入") from None
    if str_first != str_second:
        raise AdminError("两次输入的密码不一致")
    return _validate_password_text(str_first)


def _read_admin_password(args: argparse.Namespace) -> str:
    """按 --password-file > 非 TTY stdin > TTY getpass 的顺序读取密码。"""

    if args.password_file:
        return _read_password_file(args.password_file)
    if sys.stdin is not None and not sys.stdin.isatty():
        return _read_stdin_password()
    return _read_interactive_password()


def _bootstrap_admin_parser() -> argparse.ArgumentParser:
    """首批管理员：密码通道有意不提供任何 argv 明文选项。"""

    class _SafetyArgumentParser(argparse.ArgumentParser):
        """绝不回显可能被误当参数传入的秘密值。"""

        def error(self, message: str) -> None:
            self.print_usage(sys.stderr)
            self.exit(2, f"{self.prog}: error: invalid arguments\n")

    parser = _SafetyArgumentParser(
        prog="sp offline bootstrap-admin",
        description=("创建首个管理员账号（底层 bootstrap-user --admin）。密码只从"
                     "--password-file、stdin 或 TTY getpass 读取，绝不接受命令行明文。"),
        allow_abbrev=False,
    )
    parser.add_argument("--project", action="append", required=True,
                        help="授权项目 ID；可重复指定多个")
    parser.add_argument("--write", action="store_true",
                        help="给上述全部项目授予写权限")
    parser.add_argument("--username", default="bootstrap-admin",
                        help="账号用户名（默认 bootstrap-admin）")
    parser.add_argument("--display-name", default="",
                        help="显示名（可选）")
    parser.add_argument("--id", dest="user_id", default="",
                        help="固定用户 ID（32 位小写十六进制；多节点须一致）")
    parser.add_argument("--password-file", default=None,
                        help="从 0600 普通文件读取密码（避免 stdin 交互）")
    parser.add_argument("--json", action="store_true",
                        help="透传原生结构化 QUEUED 回执（含 targets/commands）")
    parser.add_argument("--storage-root", default=None,
                        help="引擎数据目录；缺省读取 STORAGE_ROOT")
    parser.add_argument("--server-bin", default=None,
                        help="storage-server 路径；缺省读取 SP_SERVER_BIN")
    return parser


def _run_bootstrap_admin(v_argv: Sequence[str]) -> int:
    """创建首个管理员：密码进 stdin，不进 argv；输出/退出码沿用原生。"""

    parser = _bootstrap_admin_parser()
    args, n_exit = _parse_or_exit(parser, v_argv)
    if args is None:
        return int(n_exit)
    try:
        v_projects = []
        for str_project in args.project or []:
            str_normalized = (str_project or "").strip().lower()
            if not kIdPattern.match(str_normalized):
                raise AdminError(
                    f"非法项目 ID（应为 32 位小写十六进制）：{str_project!r}")
            v_projects.append(str_normalized)
        str_user_id = (args.user_id or "").strip().lower()
        if str_user_id and not kIdPattern.match(str_user_id):
            raise AdminError(f"非法用户 ID：{args.user_id!r}")
        str_password = _read_admin_password(args)
    except AdminError as exc:
        print(f"sp offline bootstrap-admin: {exc}", file=sys.stderr)
        return 2

    # 用户名不做本层额外限制：交给 sp_admin/native 的现行校验，避免两套规则漂移。
    v_native = ["bootstrap-user", args.username]
    for str_project in v_projects:
        v_native += ["--project", str_project]
        if args.write:
            v_native.append("--write")
    if args.display_name:
        v_native += ["--display-name", args.display_name]
    if str_user_id:
        v_native += ["--id", str_user_id]
    if args.json:
        v_native.append("--json")
    # 首批管理员必须带 --admin；不提供关闭开关，避免误建普通账号。
    v_native.append("--admin")
    return _run_native_process(v_native, args.storage_root, args.server_bin,
                               opt_stdin=str_password + "\n")


def _worker_import_error(str_feature: str, exc: BaseException) -> int:
    """Worker 未安装时的固定诊断：给出可操作安装方式，不回显敏感上下文。"""

    print(
        f"sp offline {str_feature}: 需要 sp_worker 包（{type(exc).__name__}）。\n"
        " 安装方式: python3 -m pip install -e ./worker\n"
        " 或临时: PYTHONPATH=<repo>/storage_platform/worker python3 -m sp_cli ...",
        file=sys.stderr,
    )
    return 2


def _run_ai_configure_key(v_argv: Sequence[str]) -> int:
    """延迟导入本地 AI key 初始化器；不联网、不读取 argv 中的 key。"""

    try:
        from sp_worker.ai_configure_key import main as fn_main
    except ImportError as exc:
        return _worker_import_error("ai-configure-key", exc)
    try:
        return int(fn_main(list(v_argv)) or 0)
    except SystemExit as exc:
        return int(exc.code) if isinstance(exc.code, int) else 2
    except KeyboardInterrupt:
        return 130


def _is_allowed_legacy(v_rel: Sequence[str]) -> bool:
    """判断命令路径是否在当前 sp-admin 叶子集合内（集合由解析器实时推导）。

    - 顶层叶子：首词必须在解析器给出的无子命令叶子里。
    - 分组叶子：首词是已知组；只传组名或 ``-h/--help`` 时放行给 sp-admin 打组帮助，
      其余第二词必须是该组当前登记的叶子。这样新增/未知叶子不会在统一入口里静默可达。
    """

    if not v_rel:
        return False
    str_head = v_rel[0]
    if str_head in _legacy_top_leaves():
        return True
    map_groups = _legacy_groups()
    if str_head not in map_groups:
        return False
    if len(v_rel) == 1 or v_rel[1] in ("-h", "--help"):
        return True
    return v_rel[1] in map_groups[str_head]


def _apply_requested(v_rest: Sequence[str]) -> bool:
    """识别 `--apply` 及其 argparse 长选项缩写（如 --ap/--app/--a）。

    统一 CLI 不依赖字面量比较：旧 sp-admin 的 argparse 允许前缀缩写，若只拦
    ``--apply``，``sp offline feedback migrate-pins --ap`` 仍会触发在线 apply。
    """

    for str_arg in v_rest:
        if not str_arg.startswith("--"):
            continue
        str_name = str_arg.split("=", 1)[0]
        if len(str_name) >= 3 and "--apply".startswith(str_name):
            return True
    return False


def _deny_online_alias(v_rel: Sequence[str]) -> Optional[int]:
    """拒绝三个只应由顶层在线 CLI 提供的便利别名；返回 None 表示继续转发。"""

    if len(v_rel) < 2:
        return None
    str_group = v_rel[0]
    str_leaf = v_rel[1]
    if str_group == "collection" and str_leaf == "publish-capture":
        print("sp offline collection publish-capture 已停用；"
              "请改用顶层 `sp collection publish-capture`（在线上传）。",
              file=sys.stderr)
        return 2
    if str_group == "feedback" and str_leaf == "receive":
        print("sp offline feedback receive 已停用；"
              "请改用顶层 `sp feedback receive`（在线发布/血缘导入）。",
              file=sys.stderr)
        return 2
    if (str_group == "feedback" and str_leaf == "migrate-pins"
            and _apply_requested(v_rel[2:])):
        print("sp offline feedback migrate-pins --apply 已停用；"
              "请改用顶层 `sp feedback migrate-pins --apply`。"
              "sp offline 只保留不带 --apply 的 dry-run。",
              file=sys.stderr)
        return 2
    return None


def _has_secret_output(v_argv: Sequence[str]) -> bool:
    return any(str_arg == _SECRET_OUTPUT_OPTION
               or str_arg.startswith(_SECRET_OUTPUT_OPTION + "=")
               for str_arg in v_argv)


def _strip_secret_output(v_argv: Sequence[str]) -> Tuple[List[str], str]:
    """取出并移除 `--secret-output`，供旧 token issue 保持原参数形状。"""

    v_legacy: List[str] = []
    opt_path: Optional[str] = None
    n_index = 0
    while n_index < len(v_argv):
        str_arg = v_argv[n_index]
        if str_arg == _SECRET_OUTPUT_OPTION:
            if n_index + 1 >= len(v_argv):
                raise AdminError("--secret-output 需要文件路径")
            if opt_path is not None:
                raise AdminError("--secret-output 只能指定一次")
            opt_path = v_argv[n_index + 1]
            n_index += 2
            continue
        if str_arg.startswith(_SECRET_OUTPUT_OPTION + "="):
            if opt_path is not None:
                raise AdminError("--secret-output 只能指定一次")
            opt_path = str_arg.split("=", 1)[1]
            n_index += 1
            continue
        v_legacy.append(str_arg)
        n_index += 1
    if not opt_path:
        raise AdminError("--secret-output 需要文件路径")
    return v_legacy, opt_path


def _run_token_issue_secret_output(v_argv: Sequence[str]) -> int:
    """旧 token issue 的安全输出变体：令牌只进 --secret-output，stdout 只留元数据。"""

    try:
        v_legacy, str_path = _strip_secret_output(v_argv)
    except AdminError as exc:
        print(f"sp offline token issue: {exc}", file=sys.stderr)
        return 2

    # 先按旧 sp-admin 解析器校验参数：--help 与参数错误都保持历史行为，且不创建文件。
    # 解析器错误文案固定化，避免把误传的 --token/其它秘密值回显到 stderr。
    parser = sp_admin_cli.build_parser()
    _harden_parser_errors(parser)
    try:
        args = parser.parse_args(v_legacy)
    except SystemExit as exc:
        return int(exc.code) if isinstance(exc.code, int) else 2
    if getattr(args, "fn", "") != "cmd_token_issue":
        print("sp offline token issue: 解析结果不是 token issue；拒绝继续",
              file=sys.stderr)
        return 2

    # 在签发前预留输出；HTTP 侧同一 helper 负责 staged/hardlink/0600 与不覆盖语义。
    try:
        sink = _ExclusiveSink(str_path, private=True)
    except HttpCliError as exc:
        print(f"sp offline token issue: {exc}", file=sys.stderr)
        return 2

    from sp_admin import projects
    from sp_admin.common import token_digest

    try:
        str_project_id = projects._require_project(args, args.project)
        v_native = ["bootstrap-token", str_project_id]
        if args.write:
            v_native.append("--write")
        js_result, map_fields, str_stderr = projects._parse_queued_result(
            args, v_native)
    except AdminError:
        sink.abort()
        # run_bootstrap_json 的异常可能拼接了原生 stdout；这里只给固定文案，
        # 绝不把失败 stdout/stderr（可能含令牌）转发给终端或日志。
        print("sp offline token issue: 签发失败（错误详情已抑制，避免令牌泄漏）；"
              "未写 --secret-output", file=sys.stderr)
        return 2

    if js_result is not None:
        str_token = str(js_result.get("token", ""))
    else:
        # 旧二进制没有结构化回执：仍按历史 parse_fields 的 token 行处理。
        str_token = str(map_fields.get("token", ""))
    if _TOKEN_RE.fullmatch(str_token) is None:
        sink.abort()
        print("sp offline token issue: 引擎未返回合法令牌；未写 --secret-output",
              file=sys.stderr)
        return 2

    try:
        sink.write_bytes((str_token + "\n").encode("ascii"))
    except (HttpCliError, OSError) as exc:
        sink.abort()
        print(f"sp offline token issue: 写入 --secret-output 失败（{type(exc).__name__}）",
              file=sys.stderr)
        return 1
    try:
        sink.commit()
    except HttpCliError as exc:
        # 不 abort：helper 在发布冲突时保留私有 staged 凭据，不能删掉唯一副本。
        print(f"sp offline token issue: {exc}", file=sys.stderr)
        return 1
    except OSError:
        print("sp offline token issue: 发布 --secret-output 失败", file=sys.stderr)
        return 1

    str_digest = token_digest(str_token)
    str_token_file = str(sink.path_target)
    str_safe_stderr = sp_admin_engine.sanitize_text(str_stderr)
    if js_result is not None:
        js_safe = dict(js_result)
        js_safe.pop("token", None)
        for str_key in ("warning", "error"):
            if isinstance(js_safe.get(str_key), str):
                js_safe[str_key] = sp_admin_engine.sanitize_text(js_safe[str_key])
        js_safe["digest"] = str_digest
        js_safe["project_id"] = str_project_id
        js_safe["can_write"] = bool(args.write)
        js_safe["token_file"] = str_token_file
        projects._print_queued(args, "bootstrap-token", js_safe, str_safe_stderr)
        if not getattr(args, "json", False):
            print(f"digest: {str_digest}")
            print(f"project_id: {str_project_id}")
            print(f"can_write: {'true' if args.write else 'false'}")
            print(f"token_file: {str_token_file}")
        return 0

    # 明确保留“旧二进制没有结构化回执”的告警路径（stderr 已脱敏）。
    projects._print_queued(args, "bootstrap-token", None, str_safe_stderr)
    print(f"digest: {str_digest}")
    print(f"project_id: {str_project_id}")
    print(f"can_write: {'true' if args.write else 'false'}")
    print(f"token_file: {str_token_file}")
    return 0


def _run_offline_token_issue(v_argv: Sequence[str], v_rel: Sequence[str]) -> int:
    """`sp offline token issue` 必须显式给出 --secret-output；帮助不创建文件。"""

    v_rest = list(v_rel[2:])
    if any(str_arg in ("-h", "--help") for str_arg in v_rest):
        # help 路径只调用固定的 help 参数：不解析/回显用户提供的任何值，
        # 也绝不创建或预留 secret-output。
        n_exit = _invoke_legacy(["token", "issue", "--help"])
        if n_exit == 0:
            print("sp offline 扩展：token issue 必须指定 --secret-output <路径>；"
                  "明文令牌只写该文件，不打印到 stdout。")
        return int(n_exit)
    if not _has_secret_output(v_argv):
        print("sp offline token issue: 必须指定 --secret-output <路径>；"
              "统一 CLI 不会把令牌明文打印到 stdout。"
              "（直接使用 sp-admin token issue 仍保留历史行为。）",
              file=sys.stderr)
        return 2
    return _run_token_issue_secret_output(v_argv)


def run_offline(argv: List[str]) -> int:
    """运行 `sp offline ...`；返回进程退出码。

    Args:
        argv: 统一 CLI 分派器传入的**剩余参数**（不含首词 ``offline``），例如
            ``["project", "list", "--json"]``。

    Returns:
        与旧 sp-admin / 原生工具一致的退出码；参数错误为 2。
    """

    v_argv = list(argv)
    n_cmd = _split_leading_globals(v_argv)
    v_rel = v_argv[n_cmd:]
    str_head = v_rel[0] if v_rel else ""

    if str_head in ("-h", "--help", "help"):
        sys.stdout.write(offline_help())
        sys.stdout.flush()
        return 0
    if str_head == "--version":
        # 保持旧 sp-admin 的版本输出契约；不另造版本号。
        return _invoke_legacy(v_argv)

    if str_head in k_native_commands:
        return _run_native_command(str_head, v_rel[1:])
    if str_head == "bootstrap-admin":
        return _run_bootstrap_admin(v_rel[1:])
    if str_head == "ai-configure-key":
        return _run_ai_configure_key(v_rel[1:])
    if _is_allowed_legacy(v_rel):
        n_denied = _deny_online_alias(v_rel)
        if n_denied is not None:
            return int(n_denied)
        if str_head == "token" and len(v_rel) > 1 and v_rel[1] == "issue":
            return _run_offline_token_issue(v_argv, v_rel)
        # 整段原始 argv（含 --log-level）交给 sp-admin：help、错误与退出码都不变。
        return _invoke_legacy(v_argv)

    if not str_head:
        sys.stderr.write(offline_help())
        sys.stderr.flush()
        return 2
    print(
        f"sp offline: 未知命令 {str_head!r}。只转发 sp-admin 当前叶子命令与"
        "原生离线工具白名单；不会把任意参数传给 storage-server。\n"
        "用 `sp offline --help` 查看可用的命令。",
        file=sys.stderr,
    )
    return 2


def _invoke_legacy(v_argv: Sequence[str]) -> int:
    """调用旧 sp-admin 入口，并把 argparse 的 SystemExit 收敛成整数退出码。"""

    try:
        return int(sp_admin_cli.main(list(v_argv)) or 0)
    except SystemExit as exc:
        return int(exc.code) if isinstance(exc.code, int) else 2
    except KeyboardInterrupt:
        return 130


def worker_help() -> str:
    """返回 `sp worker --help` 的帮助文本。"""

    return "\n".join([
        "用法: sp worker <conversion|ai> [原生参数...]",
        "",
        "运行既有 Worker 入口；本层不解析业务参数，帮助/错误/退出码/信号语义都由",
        "原生命令决定，也不隐式启动 storage-server。",
        "",
        "  conversion  等同于 `python -m sp_worker`：认证、严格沙箱、领取并执行转换任务。",
        "              覆盖 protocol 路由：POST /v1/conversions/claim、",
        "              /v1/conversions/{id}/heartbeat、/complete、/fail。",
        "  ai          等同于 `python -m sp_worker.ai_task_cli`：一次性 AI 任务或常驻 QC。",
        "              覆盖 protocol 路由：POST /v1/ai-tasks/{id}/claim、",
        "              /v1/ai-tasks/{id}/windows/{window}/begin-call、/result，",
        "              以及 GET /v1/ai-tasks/next-qc。",
        "",
        "每个子命令只暴露该原生入口自己的参数；不提供任意路由/任意 URL 选择口。",
        "SIGTERM/SIGINT 行为沿用原生入口（conversion 请求停止循环；ai 的 Ctrl+C 返回 130）。",
        "本地 AI key 初始化请用 `sp offline ai-configure-key --key-file <绝对路径>`。",
    ]) + "\n"


def _run_native_worker(str_module: str, str_attr: str, str_label: str,
                       v_argv: Sequence[str]) -> int:
    """延迟导入并调用原生 Worker 入口。"""

    from importlib import import_module

    try:
        module = import_module(str_module)
        fn_main = getattr(module, str_attr)
    except (ImportError, AttributeError) as exc:
        print(
            f"sp worker {str_label}: 需要已安装的 Worker 包（{type(exc).__name__}）。\n"
            " 安装方式: python3 -m pip install -e ./worker\n"
            " 或临时: PYTHONPATH=<repo>/storage_platform/worker",
            file=sys.stderr,
        )
        return 2
    try:
        return int(fn_main(list(v_argv)) or 0)
    except SystemExit as exc:
        return int(exc.code) if isinstance(exc.code, int) else 2
    except KeyboardInterrupt:
        return 130


def run_worker(argv: List[str]) -> int:
    """运行 `sp worker ...`；返回原生入口的退出码。

    Args:
        argv: 统一 CLI 分派器传入的**剩余参数**（不含首词 ``worker``）。
    """

    v_argv = list(argv)
    if not v_argv:
        sys.stderr.write(worker_help())
        sys.stderr.flush()
        return 2
    str_command = v_argv[0]
    v_rest = v_argv[1:]
    if str_command in ("-h", "--help", "help"):
        sys.stdout.write(worker_help())
        sys.stdout.flush()
        return 0
    if str_command == "conversion":
        return _run_native_worker("sp_worker.__main__", "main", "conversion", v_rest)
    if str_command == "ai":
        return _run_native_worker("sp_worker.ai_task_cli", "main", "ai", v_rest)
    print(
        f"sp worker: 未知子命令 {str_command!r}。只提供 conversion 与 ai；"
        "不会猜测或拼接其它 protocol 路由。\n"
        "用 `sp worker --help` 查看原生入口说明。",
        file=sys.stderr,
    )
    return 2


__all__ = [
    "k_native_commands",
    "k_online_requirements",
    "offline_help",
    "run_offline",
    "run_worker",
    "worker_help",
]
