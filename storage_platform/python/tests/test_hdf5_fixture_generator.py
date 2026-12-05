"""HDF5 合成 fixture 生成器：可重复、逐字节稳定、体积受限。

fixture 是三条依赖真实样本的用例（`test_converters` 两条 profile 用例 +
`test_hdf5_link_guard` 的样本用例）在干净检出/CI 上的替代输入，因此生成器必须：

- 幂等：重复运行得到逐字节相同的文件（否则 CI 的 `--check` 与仓库内容会漂移）；
- 小：远小于 1 MiB（真实样本约 143 MB，不能入库）；
- 与仓库里已提交的 fixture 一致（生成逻辑或断言口径改动时必须同步重生成）。
"""

from __future__ import annotations

import subprocess
import sys
from pathlib import Path

import pytest

k_repo_root = Path(__file__).resolve().parents[2]
k_script = k_repo_root / "scripts" / "make_hdf5_fixture.py"
k_fixture = (k_repo_root / "python" / "tests" / "fixtures" / "hdf5"
             / "episode_386_synthetic.hdf5")
k_max_fixture_bytes = 1024 * 1024


def _generate(path_output: Path) -> None:
    res = subprocess.run([sys.executable, str(k_script), "--output", str(path_output)],
                         capture_output=True, text=True, check=False)
    assert res.returncode == 0, res.stderr or res.stdout


def test_generator_is_idempotent_and_small(tmp_path):
    """两次生成的字节完全相同，且远小于 1 MiB。"""
    path_a = tmp_path / "a.hdf5"
    path_b = tmp_path / "b.hdf5"
    _generate(path_a)
    _generate(path_b)
    assert path_a.read_bytes() == path_b.read_bytes(), "生成器必须逐字节可重复"
    assert path_a.stat().st_size < k_max_fixture_bytes, path_a.stat().st_size


def test_committed_fixture_matches_generator(tmp_path):
    """仓库里的 fixture 必须与当前生成逻辑一致（防止改结构后忘记重生成）。"""
    if not k_fixture.is_file():
        pytest.skip(f"仓库未提交 fixture：{k_fixture}")
    path_out = tmp_path / "check.hdf5"
    _generate(path_out)
    assert path_out.read_bytes() == k_fixture.read_bytes(), \
        "已提交 fixture 与 scripts/make_hdf5_fixture.py 的输出不一致，请重新生成"

    # --check 是 CI 使用的校验入口，退出码必须为 0。
    res = subprocess.run([sys.executable, str(k_script), "--check"],
                         capture_output=True, text=True, check=False)
    assert res.returncode == 0, res.stderr or res.stdout
