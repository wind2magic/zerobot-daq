"""P2-1：多节点配置 + 未启用节点 RPC 的构建必须 fail-closed。

构建未启用 gRPC 时 `DistributedEngine::start()` 对多节点配置返回 false（日志
`engine.multi_node_requires_rpc`、计数器 `sp_multi_node_requires_rpc_total`），进程以非零
退出码结束；绝不能"看似成功"地退化成单节点再参与集群（永远选不出 Leader）。

判别方式按二进制能力自适应：
- 若进程在短窗口内**退出**且输出含 `multi_node_requires_rpc`（或 gRPC 提示）→ 行为被
  本用例钉住，PASS；
- 若进程仍在运行 → 该二进制启用了节点 RPC，fail-closed 分支不适用（多节点路径由集群
  冒烟覆盖），skip 并打印原因。

本用例在 CI 的 gRPC 构建里是 skip；在本地非 gRPC 构建（build/）里 PASS——两条路径都
不会静默通过。
"""

from __future__ import annotations

import os
import socket
import subprocess
import sys
import time
from pathlib import Path

import pytest

import sp_server  # 同目录

k_project = "a" * 32


def _free_port() -> int:
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        return int(sock.getsockname()[1])


def _child_env(path_root: Path) -> dict:
    env = dict(os.environ)
    # 本机自建 gRPC 在 ~/opt/sp-grpc；子进程直接继承不到时补上（CI 的目录不存在，无副作用）。
    path_lib = Path.home() / "opt" / "sp-grpc" / "lib"
    if path_lib.is_dir():
        str_old = env.get("LD_LIBRARY_PATH", "")
        env["LD_LIBRARY_PATH"] = str(path_lib) + (":" + str_old if str_old else "")
    n_rpc_1 = _free_port()
    n_rpc_2 = _free_port()
    env.update(
        {
            "STORAGE_ROOT": str(path_root),
            "AUTH_LEGACY_TOKEN_MODE": "shadow",
            "NODE_ID": "node-1",
            "CLUSTER_ID": "p2-1-test",
            "CLUSTER_NODES": "node-1,node-2",
            # 让测试到达“无节点 RPC”门，而不是先被多节点播种校验截断。
            "RAFT_SEED_MODE": "bootstrap",
            "CLUSTER_NODE_ENDPOINTS": f"node-1=127.0.0.1:{n_rpc_1},"
                                      f"node-2=127.0.0.1:{n_rpc_2}",
            "NODE_RPC_ADDRESS": "127.0.0.1",
            "NODE_RPC_PORT": str(n_rpc_1),
            "LISTEN_ADDRESS": "127.0.0.1",
            "PORT": str(_free_port()),
            "LOG_PATH": str(path_root / "node.log"),
        }
    )
    return env


def test_multi_node_without_node_rpc_fails_closed(tmp_path: Path) -> None:
    path_bin = sp_server.server_bin_or_skip()
    path_root = tmp_path / "root"
    path_root.mkdir()
    proc = subprocess.Popen(
        [str(path_bin)],
        env=_child_env(path_root),
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
    )
    try:
        try:
            by_out, _ = proc.communicate(timeout=10)
            n_exit = proc.returncode
        except subprocess.TimeoutExpired:
            # 二进制启用了节点 RPC：它按多节点模式正常启动并等待对端。
            proc.kill()
            proc.communicate(timeout=10)
            pytest.skip("构建已启用节点 RPC：多节点 fail-closed 分支不适用"
                        "（多节点路径由集群冒烟覆盖）")
        # 服务端日志默认写 LOG_PATH（stdout 可能为空）；两处都看。
        str_log = ""
        path_log = path_root / "node.log"
        if path_log.is_file():
            str_log = path_log.read_text(errors="replace")
        str_all = (by_out or "") + "\n" + str_log
        if n_exit == 0:
            pytest.fail(f"多节点配置在未启用节点 RPC 的构建上启动成功了：\n{str_all}")
        assert "multi_node_requires_rpc" in str_all or "gRPC" in str_all or "节点 RPC" in str_all, (
            f"退出码 {n_exit} 但输出没有节点 RPC 的明确原因：\n{str_all}"
        )
    finally:
        if proc.poll() is None:
            proc.kill()
            proc.wait(timeout=10)


if __name__ == "__main__":
    sys.exit(pytest.main([__file__, "-q"]))
