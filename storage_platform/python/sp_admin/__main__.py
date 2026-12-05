"""python -m sp_admin 的模块入口。

- 进程退出码取自 cli.main()，此处不做映射或兜底。
"""

import sys

from .cli import main

sys.exit(main())
