"""pytest 公共设施：sys.path、假服务端与客户端夹具。"""

from __future__ import annotations

import os
import sys
from pathlib import Path

import pytest

# 测试只访问本机/回环服务，且会从本进程环境派生 Worker 子进程。宿主设置
# http_proxy/https_proxy 时 requests 仍可能把 127.0.0.1 交给代理（`no_proxy` 里的
# `127.*` 不是标准通配写法），本地用例因此随机 ProxyError。测试进程统一禁用代理。
os.environ["NO_PROXY"] = "*"
os.environ["no_proxy"] = "*"

k_python_root = Path(__file__).resolve().parents[1]
if str(k_python_root) not in sys.path:
    sys.path.insert(0, str(k_python_root))
# `python/tests` 是常规包时，pytest 只把 `python/` 放进 sys.path，裸导入（`import sp_server`）
# 会找不到；这里把本目录也放进 sys.path，两种导入风格在任何解释器下都可用。
k_tests_dir = Path(__file__).resolve().parent
if str(k_tests_dir) not in sys.path:
    sys.path.insert(0, str(k_tests_dir))

from fake_server import FakeStorageServer  # noqa: E402
from sp_client.client import StorageClient  # noqa: E402
from sp_client.retry import RetryPolicy  # noqa: E402


@pytest.fixture()
def fake_server():
    with FakeStorageServer(n_part_size=64) as server:
        yield server


@pytest.fixture()
def make_client(tmp_path):
    """构造使用快速退避的客户端；测试结束统一关闭。"""

    v_clients = []

    def _make(server, **kwargs):
        client = StorageClient(
            server.endpoint,
            "test-token",
            str_project="p" * 32,
            path_state_dir=str(tmp_path / "state"),
            opt_retry_policy=RetryPolicy(n_max_retries=5, d_base_delay=0.01, d_max_delay=0.05),
            **kwargs,
        )
        v_clients.append(client)
        return client

    yield _make
    for client in v_clients:
        client.close()
