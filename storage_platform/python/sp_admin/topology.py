"""停机拓扑操作。

- 修改类子命令只把命令写入本节点队列；退出码 0 表示已入队，不表示已应用。
- 生效需启动节点让 Raft 提交，之后再次停机用 status 子命令复查。
- 只读的 status 子命令同样须停机：服务运行期间引擎持实例锁，引导会被拒绝。
"""
from __future__ import annotations

import json

from .engine import run_bootstrap


def cmd_topology(ns_args) -> int:
    """把拓扑动作翻译成 bootstrap-topology 引导命令并打印结果。

    Args:
        ns_args: 已解析的 CLI 命名空间；带 command / subcommand 与可选
            nodes / base_nodes / task，以及 storage_root、server_bin、json。

    Returns:
        退出码 0。已入队但未生效的情况另有一行提示，仅非 --json 时打印。
    """
    v_argv = ["bootstrap-topology", "--action", f"{ns_args.command}-{ns_args.subcommand}"]
    for str_name in ("nodes", "base_nodes", "task"):
        str_value = getattr(ns_args, str_name, "")
        if str_value:
            v_argv.extend(["--" + str_name.replace("_", "-"), str_value])
    js_result = json.loads(run_bootstrap(v_argv, ns_args.storage_root, ns_args.server_bin))
    print(json.dumps(js_result, ensure_ascii=False, sort_keys=True))
    if ns_args.subcommand != "status" and not ns_args.json:
        print("已入队；服务启动后经 Raft 生效。请再次停机查询已应用状态。")
    return 0
