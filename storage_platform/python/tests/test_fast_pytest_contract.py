"""发布路径快速 pytest 编排（scripts/fast_pytest.sh）的契约回归。

`scripts/make-release.sh` 默认调用 fast_pytest.sh 作为发布测试门禁；它必须能证明
"每一组都真的跑了"，而不是按实际存在的 status/junit 文件 glob 后就宣布通过。

本模块在最小目录上驱动真实脚本（20 个真实 pytest 文件、2 组）：

- 正常：两组都执行，merged.xml 恰好包含 20 条用例，退出 0；
- 缺组：PATH 中的 bash 包装器让 group-0 在写 status/XML 前退出（评审复现的原始
  故障形态），脚本必须非零——旧实现会静默合并 group-1 的 10 条并输出 PASS；
- 收集失败：某个文件导入错误 → 对应组退出码 2，脚本必须非零。

不依赖 storage-server，也不跑仓库真实用例集。
"""

from __future__ import annotations

import os
import subprocess
import xml.etree.ElementTree as ET
from pathlib import Path

k_repo_root = Path(__file__).resolve().parents[2]
k_script = k_repo_root / "scripts" / "fast_pytest.sh"


def _make_root(tmp_path: Path, str_bad_file: str = "") -> Path:
    """构造 20 个真实 pytest 文件的仓库根；str_bad_file 命中时写成导入错误。"""
    path_root = tmp_path / "repo"
    for str_dir in ("python/tests", "worker/tests"):
        (path_root / str_dir).mkdir(parents=True)
    v_files = []
    for i in range(10):
        v_files.append(path_root / "python" / "tests" / f"test_p{i:02d}.py")
        v_files.append(path_root / "worker" / "tests" / f"test_w{i:02d}.py")
    for path_file in v_files:
        if path_file.name == str_bad_file:
            path_file.write_text("import sp_fast_pytest_missing_module_xyz\n")
        else:
            path_file.write_text("def test_ok():\n    assert True\n")
    (path_root / "scripts").mkdir()
    (path_root / "scripts" / "fast_pytest.sh").symlink_to(k_script)
    (path_root / "scripts" / "merge_junit.py").symlink_to(
        k_repo_root / "scripts" / "merge_junit.py")
    return path_root


def _run(tmp_path: Path, path_root: Path, *,
         b_wrap_bash_exit_group_zero: bool = False) -> subprocess.CompletedProcess:
    opt_env = dict(os.environ)
    opt_env["SP_FAST_JOBS"] = "2"
    opt_env["SP_FAST_OUT"] = str(tmp_path / "fast-out")
    opt_env["SP_FAST_ARGS"] = "-q"
    if b_wrap_bash_exit_group_zero:
        path_bin = tmp_path / "bin"
        path_bin.mkdir()
        path_bash = path_bin / "bash"
        # xargs 调用形态：bash -c 'run_group "group-$1"' _ <组号>。
        # 只让 group-0 的启动失败，其余 bash 调用（含脚本自身）透传真 bash。
        path_bash.write_text(
            "#!/bin/bash\n"
            'if [ "${1:-}" = "-c" ] && [ "${3:-}" = "_" ] && [ "${4:-}" = "0" ]; then\n'
            "  exit 97\n"
            "fi\n"
            'exec /bin/bash "$@"\n'
        )
        path_bash.chmod(0o755)
        opt_env["PATH"] = f"{path_bin}:{opt_env.get('PATH', '')}"
    return subprocess.run(
        ["bash", "scripts/fast_pytest.sh"],
        cwd=str(path_root), env=opt_env, capture_output=True, text=True, timeout=180)


def _merged_case_count(tmp_path: Path) -> int:
    path_xml = tmp_path / "fast-out" / "merged.xml"
    assert path_xml.is_file(), "缺少合并后的 junit"
    return len(list(ET.parse(path_xml).iter("testcase")))


def test_fast_pytest_happy_path_runs_every_group(tmp_path: Path) -> None:
    """正常情况：两组都执行、20 条用例全部进入 merged.xml，退出 0。"""

    path_root = _make_root(tmp_path)
    res = _run(tmp_path, path_root)
    assert res.returncode == 0, res.stdout + res.stderr
    assert "结果：PASS" in res.stdout, res.stdout
    assert _merged_case_count(tmp_path) == 20


def test_fast_pytest_missing_group_is_not_a_pass(tmp_path: Path) -> None:
    """整组在写 status/XML 前消失 → 必须非零，绝不能只合并另一组就 PASS。

    旧实现：group-0 没有 status 被 `[ -f ] || continue` 跳过，group-1 的 10 条用例
    合并后输出 PASS、退出 0（评审实测）。
    """

    path_root = _make_root(tmp_path)
    res = _run(tmp_path, path_root, b_wrap_bash_exit_group_zero=True)
    assert res.returncode != 0, res.stdout + res.stderr
    assert "结果：PASS" not in res.stdout, res.stdout
    # 归因必须可诊断：xargs 基础设施失败或缺失分片记录，不能只给一个笼统的 FAIL。
    str_output = res.stdout + res.stderr
    assert "xargs" in str_output or "group-0" in str_output, str_output


def test_fast_pytest_collection_error_fails(tmp_path: Path) -> None:
    """某个文件导入错误（pytest 退出码 2）→ 发布门禁必须非零。"""

    path_root = _make_root(tmp_path, str_bad_file="test_p00.py")
    res = _run(tmp_path, path_root)
    assert res.returncode != 0, res.stdout + res.stderr
    assert "结果：PASS" not in res.stdout, res.stdout
