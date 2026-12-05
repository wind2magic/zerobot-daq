"""Worker 测试公共设施：把仓库 python/ 与 python/tests 加入 sys.path。"""

from __future__ import annotations

import sys
from pathlib import Path

import pytest

k_worker_root = Path(__file__).resolve().parents[1]
k_repo_root = k_worker_root.parent
k_python_root = k_repo_root / "python"
for str_path in (str(k_python_root), str(k_python_root / "tests"), str(k_worker_root)):
    if str_path not in sys.path:
        sys.path.insert(0, str_path)


@pytest.fixture()
def fake_server():
    from fake_server import FakeStorageServer

    with FakeStorageServer(n_part_size=64) as server:
        yield server
