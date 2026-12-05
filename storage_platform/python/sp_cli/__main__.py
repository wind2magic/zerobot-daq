"""``python -m sp_cli`` 的模块入口。

退出码直接取自 :func:`sp_cli.cli.main`，这里不做映射或吞掉异常。
"""

from __future__ import annotations

import sys

from .cli import main

if __name__ == "__main__":
    sys.exit(main())
