"""sp：存储平台统一命令行入口。

本包只负责把已登记的 HTTP 操作、既有离线任务与 Worker 进程组合成一个
可发现的 ``argparse`` 树；具体路由注册、程序会话和传输条带分别在
:mod:`sp_cli.operations`、:mod:`sp_cli.session`、:mod:`sp_cli.http` 中。

安装后的入口是 ``sp_cli.cli:main``，也可用 ``python -m sp_cli`` 启动。
"""

from __future__ import annotations

kToolVersion = "0.1.0"

__version__ = kToolVersion
__all__ = ["kToolVersion", "__version__", "main"]


def main(v_argv=None):
    """延迟导入 CLI 主函数，避免 ``import sp_cli`` 时拉入 argparse/网络依赖。"""

    from .cli import main as fn_main

    return fn_main(v_argv)
