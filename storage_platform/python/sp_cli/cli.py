"""统一 ``sp`` 命令的 argparse 树与分发。

HTTP 命令只来自 :data:`sp_cli.operations.ROUTES`；认证路由交给
:mod:`sp_cli.session`；上传/下载便利命令由 :func:`sp_cli.transfer.register_commands`
注册；顶层 ``offline`` 与 ``worker`` 在解析前直接交给 :mod:`sp_cli.offline`，但仍
出现在主帮助中。
"""

from __future__ import annotations

import argparse
import sys
from typing import Any, Callable, Iterable, Optional

from . import offline, operations, session, transfer, workflows
from .http import (
    HttpCliError,
    path_dest,
    path_option,
    path_variable_names,
    run_route,
    safe_error_text,
)

kToolVersion = "0.1.0"
kGroupCommands = ("offline", "worker")
kTopLevelLabels = {
    "auth": "账号登录、会话与项目选择",
    "admin": "在线管理员 HTTP 接口",
    "active-learning": "主动学习 HTTP 接口",
    "collection": "采集任务 HTTP 接口与在线工作流",
    "lineage": "数据血缘 HTTP 接口",
    "ai": "AI 任务 HTTP 接口",
    "quality": "质检 HTTP 接口",
    "training": "训练交付 HTTP 接口",
    "upload": "上传 HTTP 接口与 SDK 断点传输",
    "blob": "Blob HTTP 接口与 SDK 下载",
    "package": "数据包 HTTP 接口与整包下载",
    "feedback": "反馈 HTTP 接口与在线接收工作流",
    "conversion": "转换任务 HTTP 接口",
    "annotation": "时间标注 HTTP 接口",
    "status": "健康、指标与摘要探针",
    "offline": "离线/停机运维（offline.run_offline；主解析器只列帮助）",
    "worker": "Worker 进程（offline.run_worker；主解析器只列帮助）",
}


class CliError(Exception):
    """命令行自身的可读错误；文本不得包含秘密。"""


def route_command(route: Any) -> tuple[str, ...]:
    return tuple(str(part) for part in route.command)


def _is_auth_route(route: Any) -> bool:
    command = route_command(route)
    return route.path.startswith("/v1/auth/") or (bool(command) and command[0] == "auth")


def _auth_command_last(route: Any) -> str:
    command = route_command(route)
    if command:
        return command[-1]
    str_path = route.path.rstrip("/")
    return str_path.rsplit("/", 1)[-1] if str_path else ""


def _group_help(str_name: str) -> str:
    return kTopLevelLabels.get(str_name, str_name.replace("-", " ").replace("_", " "))


def _add_nested_command(root: argparse.ArgumentParser,
                        sub_root: argparse._SubParsersAction,
                        parsers: dict[tuple[str, ...], argparse.ArgumentParser],
                        groups: dict[tuple[str, ...], argparse._SubParsersAction],
                        path_tuple: tuple[str, ...],
                        str_help: str = "") -> argparse.ArgumentParser:
    """创建/复用嵌套命令解析器并返回叶子。"""

    if not path_tuple:
        raise CliError("命令路径不能为空")
    for n_index in range(len(path_tuple) - 1):
        tuple_parent = path_tuple[:n_index + 1]
        if tuple_parent in parsers:
            continue
        tuple_prefix = path_tuple[:n_index]
        parser_parent = parsers.get(tuple_prefix, root)
        sub_parent = groups.get(tuple_prefix, sub_root)
        parser_group = sub_parent.add_parser(
            path_tuple[n_index], help=_group_help(path_tuple[n_index]),
            allow_abbrev=False)
        parser_group.set_defaults(_sp_parser=parser_group)
        parsers[tuple_parent] = parser_group
        groups[tuple_parent] = parser_group.add_subparsers(
            dest=f"_sp_sub_{n_index}", required=False, metavar="COMMAND")

    tuple_leaf = path_tuple
    if tuple_leaf not in parsers:
        parser_parent = parsers.get(tuple_leaf[:-1], root)
        sub_parent = groups.get(tuple_leaf[:-1], sub_root)
        parser_leaf = sub_parent.add_parser(
            path_tuple[-1], help=str_help or _group_help(path_tuple[-1]),
            description=str_help or None, allow_abbrev=False)
        parser_leaf.set_defaults(_sp_parser=parser_leaf)
        parsers[tuple_leaf] = parser_leaf
    return parsers[tuple_leaf]


def _decorate_route(parser: argparse.ArgumentParser, route: Any) -> None:
    """添加登记项声明的路径变量、正文/响应选项并绑定处理器。"""

    if _is_auth_route(route):
        str_command_last = _auth_command_last(route)
        session.add_auth_options(parser, str_command_last)
        parser.set_defaults(
            handler=lambda args, cl=str_command_last: session.run_auth(args, cl))
        return

    for str_name in path_variable_names(route.path):
        map_kwargs = {
            "dest": path_dest(str_name),
            "required": True,
            "metavar": str_name.upper(),
            "help": f"{str_name.replace('_', ' ')}（URL 路径段，自动百分号编码）",
        }
        if str_name == "action" and route.action_choices:
            map_kwargs["choices"] = tuple(route.action_choices)
        parser.add_argument(path_option(str_name), **map_kwargs)

    parser.add_argument(
        "--query", action="append", default=[], metavar="NAME=VALUE",
        help="查询参数，可重复以保留同名重复项；cursor 也用 --query 显式传递")
    parser.add_argument(
        "--request-id", dest="request_id", default=None, metavar="ID",
        help="发送 X-Request-ID（1–64 个可打印字符）")

    if route.method in ("POST", "PUT", "PATCH", "DELETE"):
        parser.add_argument(
            "--idempotency-key", dest="idempotency_key", default=None, metavar="KEY",
            help="写请求幂等键；缺省在本次调用内生成（写请求不会自动重试）")

    if route.body == "json":
        parser.add_argument(
            "--body-file", dest="body_file", default=None, metavar="FILE",
            help="JSON 正文文件；'-' 表示 stdin。省略时发送 {}；含凭据时必须用 '-' 或 0600 文件")
    elif route.body == "binary":
        parser.add_argument(
            "--input", dest="input", required=True, metavar="FILE",
            help="原始二进制上传文件；长度与 X-Content-SHA256 由 SDK 流式计算")
        parser.add_argument(
            "--sha256", "--content-sha256", dest="sha256", default=None,
            metavar="HEX64",
            help="显式 X-Content-SHA256（64 位小写十六进制）；缺省按实际字节计算")

    if route.response == "binary":
        parser.add_argument(
            "--output", dest="output", default=None, metavar="FILE",
            help="二进制响应输出；先写同目录暂存，再以无覆盖 hardlink 发布，绝不覆盖既有文件")
        parser.add_argument("--range", dest="range", default=None, metavar="BYTES",
                            help="Range 请求头")
        parser.add_argument("--if-range", dest="if_range", default=None, metavar="ETAG",
                            help="If-Range 请求头")
        parser.add_argument("--if-none-match", dest="if_none_match", default=None,
                            metavar="ETAG", help="If-None-Match 请求头")
    elif route.method == "HEAD":
        # HEAD 与对应二进制 GET 接受相同的条件请求参数（服务端忽略 Range 正文）。
        parser.add_argument("--range", dest="range", default=None, metavar="BYTES",
                            help="Range 请求头（HEAD 无正文）")
        parser.add_argument("--if-range", dest="if_range", default=None, metavar="ETAG",
                            help="If-Range 请求头")
        parser.add_argument("--if-none-match", dest="if_none_match", default=None,
                            metavar="ETAG", help="If-None-Match 请求头")

    if route.path == "/metrics":
        parser.add_argument(
            "--metrics-token-file", dest="metrics_token_file", default=None,
            metavar="FILE",
            help="METRICS_TOKEN 文件（0600）；不会回落到账号会话令牌")

    if route.secret_output:
        parser.add_argument(
            "--secret-output", dest="secret_output", default=None, metavar="FILE",
            help="秘密响应必须写入的排他文件（0600，不回显 stdout）")

    parser.set_defaults(handler=lambda args, r=route: run_route(r, args))


def build_parser() -> argparse.ArgumentParser:
    """构造完整主解析器。"""

    parser_root = argparse.ArgumentParser(
        prog="sp",
        description="采集数据存储平台统一 CLI（HTTP 操作、离线任务与 Worker）",
        allow_abbrev=False,
        epilog=(
            "HTTP 命令只调用 operations.ROUTES 登记的路由；路径变量自动百分号编码。"
            "写请求不自动重试；含凭据的 JSON 只接受 stdin 或 0600 文件；"
            "token/凭据签发类响应只写 --secret-output 排他文件。"
            "退出码：0 成功，1 运行期失败/readiness 未就绪，2 参数/输入/认证错误，130 被中断。"))
    parser_root.add_argument("--version", action="version", version=f"sp {kToolVersion}")
    session.add_global_options(parser_root)

    sub_root = parser_root.add_subparsers(
        dest="command", required=True, metavar="COMMAND", title="commands")
    parsers: dict[tuple[str, ...], argparse.ArgumentParser] = {}
    groups: dict[tuple[str, ...], argparse._SubParsersAction] = {}

    def add_command(path_tuple: Iterable[str], help_text: str = "") -> argparse.ArgumentParser:
        tuple_path = (path_tuple,) if isinstance(path_tuple, str) else tuple(path_tuple)
        return _add_nested_command(
            parser_root, sub_root, parsers, groups,
            tuple(str(part) for part in tuple_path), str(help_text or ""))

    for route in operations.ROUTES:
        tuple_command = route_command(route)
        if not tuple_command:
            continue
        _decorate_route(add_command(tuple_command, route.help), route)

    transfer.register_commands(add_command)

    # 工作流便利命令（collection publish-capture、feedback receive/migrate-pins）
    # 与在线登记路由共用同一棵树；实现由 workflows 模块负责。
    workflows.register_commands(add_command)

    for str_group in kGroupCommands:
        if (str_group,) in parsers:
            continue
        parser_group = sub_root.add_parser(
            str_group, help=kTopLevelLabels[str_group], allow_abbrev=False)
        parser_group.set_defaults(_sp_parser=parser_group)
        parsers[(str_group,)] = parser_group

    return parser_root


def _dispatch_group(str_group: str, v_argv: list[str]) -> int:
    fn_run: Optional[Callable] = getattr(offline, f"run_{str_group}", None)
    if not callable(fn_run):
        raise CliError(f"sp_cli.offline 未提供 run_{str_group}")
    return int(fn_run(v_argv) or 0)

def main(v_argv: Optional[list[str]] = None) -> int:
    """解析并分发一次 ``sp`` 调用；返回进程退出码。"""

    v_args = list(sys.argv[1:] if v_argv is None else v_argv)

    if v_args and v_args[0] in kGroupCommands:
        try:
            return _dispatch_group(v_args[0], v_args[1:])
        except KeyboardInterrupt:
            print("sp: 已中断", file=sys.stderr)
            return 130
        except session.CliError as exc:
            print(f"sp: {exc}", file=sys.stderr)
            return int(getattr(exc, "exit_code", 2))
        except CliError as exc:
            print(f"sp: {exc}", file=sys.stderr)
            return 2
        except Exception as exc:  # noqa: BLE001 不输出内部细节或秘密
            print(f"sp: 运行失败（{type(exc).__name__}）", file=sys.stderr)
            return 1

    args = build_parser().parse_args(v_args)
    fn_handler = getattr(args, "handler", None)
    if not callable(fn_handler):
        parser_used = getattr(args, "_sp_parser", None)
        (parser_used or build_parser()).print_help()
        return 0

    try:
        return int(fn_handler(args) or 0)
    except KeyboardInterrupt:
        print("sp: 已中断", file=sys.stderr)
        return 130
    except session.CliError as exc:
        print(f"sp: {exc}", file=sys.stderr)
        return int(getattr(exc, "exit_code", 2))
    except (HttpCliError, CliError) as exc:
        print(f"sp: {exc}", file=sys.stderr)
        return 2
    except Exception as exc:  # noqa: BLE001 统一做安全诊断
        from sp_client.errors import SpError

        if isinstance(exc, SpError):
            print(f"sp: {safe_error_text(exc)}", file=sys.stderr)
            return 1
        if isinstance(exc, OSError):
            print(f"sp: 本地 I/O 错误（{type(exc).__name__}）", file=sys.stderr)
            return 2
        print(f"sp: 内部错误（{type(exc).__name__}）", file=sys.stderr)
        return 1
