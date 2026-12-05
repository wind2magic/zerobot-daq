"""部署产物契约：`deploy/storage-server.env.example` 与 `config.cpp` 双向对齐。

- `config.cpp` 读取的每个环境变量都必须出现在样例中；
- 样例不得出现 `config.cpp` 不读取的旋钮（白名单仅限已标注“未接线”的两个历史项）；
- 样例不得使用会被启动期拒绝的 `METRICS_TOKEN` 占位值。
"""

from __future__ import annotations

import re
from pathlib import Path

k_repo_root = Path(__file__).resolve().parents[2]
k_path_config = k_repo_root / "src/common/config.cpp"
k_path_example = k_repo_root / "deploy/storage-server.env.example"

# 样例保留但代码不读取的历史旋钮（样例中已标注“未接线”）。
k_allow_example_only = {"BLOB_RETENTION_DAYS", "INSPECT_BATCH_LIMIT"}


def _config_env_names() -> set[str]:
    str_src = k_path_config.read_text(encoding="utf-8")
    return set(re.findall(r'env[A-Za-z0-9]+\("([A-Z_0-9]+)"', str_src))


def _example_names() -> set[str]:
    set_out: set[str] = set()
    for str_line in k_path_example.read_text(encoding="utf-8").splitlines():
        str_line = str_line.strip()
        if not str_line or str_line.startswith("#") or "=" not in str_line:
            continue
        set_out.add(str_line.split("=", 1)[0].strip())
    return set_out


def test_env_example_matches_config():
    set_config = _config_env_names()
    set_example = _example_names()

    assert set_config - set_example == set(), (
        f"env 样例缺少 config.cpp 读取的变量：{sorted(set_config - set_example)}")
    set_extra = set_example - set_config
    assert set_extra == k_allow_example_only, (
        f"env 样例存在未接线变量（白名单外）：{sorted(set_extra - k_allow_example_only)}")


def test_metrics_token_sample_is_not_forbidden_placeholder():
    str_sample = k_path_example.read_text(encoding="utf-8")
    assert "CHANGE_ME_metrics_token" not in str_sample, (
        "样例不得使用会被启动期拒绝的 METRICS_TOKEN 占位值")
