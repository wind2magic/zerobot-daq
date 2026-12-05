"""并行测试入口的契约回归（评审 B123-R09）。

`scripts/run_pytest_parallel.sh` 是"我们是否真的跑了全部测试"的唯一入口，它的失败
模式必须能被测出来。本模块用**受控的 python3 stub**在最小目录上驱动脚本：

- 收集退出码 2（导入错误）/ 4（用法错误）/ 5（无测试）→ 脚本必须非零并打印日志位置；
- 收集先输出有效清单、随后报错 → 仍必须非零（不能"看到文件就跑、忽略错误"）；
- 清单为空、清单文件越界、测试根缺失、执行阶段失败 → 非零；
- 脚本无法等价处理的选择参数（-k/-m/文件路径）→ 拒绝。

判别性：把脚本改回"从收集输出 grep 文件名、不看退出码"的旧实现时，前两类用例失败。

脚本的收集阶段调用 `scripts/_pytest_collect.py`，执行阶段调用 `python3 -m pytest <file>`；
stub 按这两点分流。不依赖真实测试集，也不需要 storage-server。
"""

from __future__ import annotations

import os
import subprocess
from pathlib import Path

import pytest

k_repo_root = Path(__file__).resolve().parents[2]
k_script = k_repo_root / "scripts" / "run_pytest_parallel.sh"


def _make_root(tmp_path: Path) -> Path:
    """构造脚本预期的两个测试根（各一个占位文件）与 scripts 目录（symlink 到真实脚本）。"""
    path_root = tmp_path / "repo"
    (path_root / "python" / "tests").mkdir(parents=True)
    (path_root / "worker" / "tests").mkdir(parents=True)
    (path_root / "python" / "tests" / "test_a.py").write_text("def test_a():\n    pass\n")
    (path_root / "worker" / "tests" / "test_b.py").write_text("def test_b():\n    pass\n")
    (path_root / "scripts").mkdir()
    (path_root / "scripts" / "_pytest_collect.py").symlink_to(
        k_repo_root / "scripts" / "_pytest_collect.py")
    (path_root / "scripts" / "run_pytest_parallel.sh").symlink_to(k_script)
    return path_root


def _write_stub(tmp_path: Path, str_collect: str, str_run: str) -> Path:
    """造 `bin/python3`：收集阶段（参数含 `_pytest_collect.py`）走 str_collect，其余走 str_run。"""
    path_bin = tmp_path / "bin"
    path_bin.mkdir()
    path_py = path_bin / "python3"
    path_py.write_text(
        "#!/usr/bin/env bash\n"
        'if [[ "$*" == *"_pytest_collect.py"* ]]; then\n'
        f"{str_collect}\n"
        "fi\n"
        f"{str_run}\n"
    )
    path_py.chmod(0o755)
    return path_bin


def _run(path_root: Path, path_bin: Path, *v_args: str) -> subprocess.CompletedProcess:
    opt_env = dict(os.environ)
    opt_env["PATH"] = f"{path_bin}:{opt_env.get('PATH', '')}"
    # 本用例只验证编排契约：外层 CI 可能设置 SP_PYTEST_JUNIT，若传给脚本，脚本会
    # 要求每个 stub 子进程产出 junit 分片（stub 不会）→ 假失败。脚本侧也已对子
    # 进程 unset（双保险），这里再显式隔离一次，保证用例在任意环境可复跑。
    opt_env.pop("SP_PYTEST_JUNIT", None)
    return subprocess.run(
        ["bash", str(k_script), *v_args],
        cwd=str(path_root), env=opt_env, capture_output=True, text=True, timeout=120)


@pytest.mark.parametrize("n_rc", [2, 4, 5])
def test_collect_error_is_nonzero(tmp_path: Path, n_rc: int) -> None:
    """收集报错（导入/用法/无测试）→ 脚本非零并指出日志。判别性核心：旧实现无视退出码。"""
    path_root = _make_root(tmp_path)
    path_bin = _write_stub(tmp_path, f'echo "collect rc={n_rc}" >&2; exit {n_rc}', "exit 0")
    res = _run(path_root, path_bin)
    assert res.returncode != 0, res.stdout + res.stderr
    assert "收集失败" in res.stderr, res.stderr


def test_valid_manifest_then_collect_error_is_nonzero(tmp_path: Path) -> None:
    """收集先输出有效清单、随后报错 → 仍非零（不能看到文件就忽略错误）。"""
    path_root = _make_root(tmp_path)
    path_bin = _write_stub(
        tmp_path,
        "printf 'SPPFILE\\tpython/tests/test_a.py\\t1\\n'\n"
        "printf 'SPNODES\\t1\\n'\n"
        'echo "late collection error" >&2; exit 2',
        "exit 0")
    res = _run(path_root, path_bin)
    assert res.returncode != 0, res.stdout + res.stderr
    assert "收集失败" in res.stderr, res.stderr


def test_empty_manifest_is_nonzero(tmp_path: Path) -> None:
    """收集成功但清单为空 → 非零。"""
    path_root = _make_root(tmp_path)
    path_bin = _write_stub(tmp_path, "printf 'SPNODES\\t0\\n'; exit 0", "exit 0")
    res = _run(path_root, path_bin)
    assert res.returncode != 0, res.stdout + res.stderr
    assert "清单为空" in res.stderr, res.stderr


def test_manifest_outside_root_is_nonzero(tmp_path: Path) -> None:
    """清单含预期测试根之外的文件 → 非零。"""
    path_root = _make_root(tmp_path)
    path_bin = _write_stub(
        tmp_path,
        "printf 'SPPFILE\\tother/tests/test_x.py\\t1\\n'\nprintf 'SPNODES\\t1\\n'; exit 0",
        "exit 0")
    res = _run(path_root, path_bin)
    assert res.returncode != 0, res.stdout + res.stderr
    assert "不在预期测试根内" in res.stderr, res.stderr


def test_missing_root_is_nonzero(tmp_path: Path) -> None:
    """预期测试根缺失 → 非零（由根存在性检查或空清单检查拦截，两者都是正确的非零路径）。"""
    path_root = tmp_path / "repo"
    (path_root / "python" / "tests").mkdir(parents=True)
    (path_root / "scripts").mkdir()
    (path_root / "scripts" / "_pytest_collect.py").symlink_to(
        k_repo_root / "scripts" / "_pytest_collect.py")
    (path_root / "scripts" / "run_pytest_parallel.sh").symlink_to(k_script)
    path_bin = _write_stub(tmp_path, "exit 0", "exit 0")
    res = _run(path_root, path_bin)
    assert res.returncode != 0, res.stdout + res.stderr
    assert ("测试根缺失" in res.stderr) or ("清单为空" in res.stderr), res.stderr


def test_unsupported_selection_args_are_rejected(tmp_path: Path) -> None:
    """-k / 文件路径等选择参数必须拒绝（脚本按文件分组，无法给出与选择一致的全量清单）。"""
    path_root = _make_root(tmp_path)
    path_bin = _write_stub(tmp_path, "exit 0", "exit 0")
    for v_bad in (["-k", "x"], ["-m", "slow"], ["python/tests/test_a.py"],
                  ["--basetemp", "/tmp/shared"], ["--basetemp=/tmp/shared"]):
        res = _run(path_root, path_bin, *v_bad)
        assert res.returncode == 2, (v_bad, res.stdout + res.stderr)
        assert "不支持" in res.stderr, res.stderr


def test_per_file_failure_propagates_and_lists_file(tmp_path: Path) -> None:
    """某文件执行失败 → 脚本非零并在失败清单里列出该文件。"""
    path_root = _make_root(tmp_path)
    # 收集：两个文件；执行：test_a.py 返回 1（其余 0）。
    path_bin = _write_stub(
        tmp_path,
        "printf 'SPPFILE\\tpython/tests/test_a.py\\t1\\n'\n"
        "printf 'SPPFILE\\tworker/tests/test_b.py\\t1\\n'\n"
        "printf 'SPNODES\\t2\\n'; exit 0",
        'if [[ "$*" == *"test_a.py"* ]]; then echo "boom"; exit 1; fi\nexit 0')
    res = _run(path_root, path_bin)
    assert res.returncode != 0, res.stdout + res.stderr
    assert "test_a.py" in res.stdout, res.stdout
    assert "MISSING-RECORD" not in res.stdout, res.stdout


def test_all_pass_is_zero_and_covers_every_file(tmp_path: Path) -> None:
    """全部通过 → 0，且正常路径覆盖清单里的每个文件。"""
    path_root = _make_root(tmp_path)
    path_bin = _write_stub(
        tmp_path,
        "printf 'SPPFILE\\tpython/tests/test_a.py\\t1\\n'\n"
        "printf 'SPPFILE\\tworker/tests/test_b.py\\t1\\n'\n"
        "printf 'SPNODES\\t2\\n'; exit 0",
        "exit 0")
    res = _run(path_root, path_bin)
    assert res.returncode == 0, res.stdout + res.stderr
    assert "全部通过" in res.stdout, res.stdout


def test_shard_temp_dirs_are_distinct_and_retained_on_failure(tmp_path: Path) -> None:
    path_root = _make_root(tmp_path)
    path_bin = _write_stub(
        tmp_path,
        "printf 'SPPFILE\\tpython/tests/test_a.py\\t1\\n'\n"
        "printf 'SPPFILE\\tworker/tests/test_b.py\\t1\\n'\n"
        "printf 'SPNODES\\t2\\n'; exit 0",
        'for arg in "$@"; do\n'
        '  case "$arg" in\n'
        '    --basetemp=*) path_temp="${arg#--basetemp=}" ;;\n'
        '  esac\n'
        'done\n'
        '[[ -n "${path_temp:-}" ]] || exit 97\n'
        '[[ -d "${path_temp%/*}" ]] || exit 96\n'
        'mkdir -p "$path_temp"\n'
        'printf "%s\\n" "$3" > "$path_temp/evidence.txt"\n'
        '[[ "$3" != python/tests/test_a.py ]]')
    res = _run(path_root, path_bin)
    assert res.returncode != 0, res.stdout + res.stderr
    str_log_dir = next(line.removeprefix("日志目录：") for line in res.stdout.splitlines()
                       if line.startswith("日志目录："))
    path_temps = Path(str_log_dir) / "tmp"
    assert (path_temps / "python_tests_test_a" / "evidence.txt").read_text().strip() == \
        "python/tests/test_a.py"
    assert (path_temps / "worker_tests_test_b" / "evidence.txt").read_text().strip() == \
        "worker/tests/test_b.py"
