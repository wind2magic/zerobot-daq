"""sp-admin 子进程环境白名单（批次 5 §7.1，验收矩阵 B5-6.7-01 / B5-6.7-09）。

覆盖：run_bootstrap 只把精确白名单变量传给引擎子进程，父进程里导出的
SP_BOOTSTRAP_TOKEN、代理、动态库注入、PYTHONPATH、failpoint 与任意 SP_/CLUSTER_
变量都不会泄漏；STORAGE_ROOT 由解析后的参数设置；USER/LOGNAME 由运行账号解析。
"""

from __future__ import annotations

import os
import subprocess
from pathlib import Path

import pytest

from sp_admin import engine

# 记录子进程环境的假 storage-server 脚本：把指定变量写到内嵌路径的 JSON 供断言。
# 捕获路径内嵌在脚本里（白名单不含任意捕获变量，无法经环境传入）。
k_recorder_template = """#!/usr/bin/env python3
import json, os, sys
path_out = {str_path!r}
keys = [
    "STORAGE_ROOT", "PATH", "LANG", "LC_ALL", "LC_CTYPE", "TZ",
    "CLUSTER_ID", "NODE_ID", "CLUSTER_NODES", "CLUSTER_NODE_ENDPOINTS",
    "NODE_RPC_ADDRESS", "NODE_RPC_PORT", "CLUSTER_CA_CERT", "NODE_CERT", "NODE_KEY",
    "USER", "LOGNAME",
    "SP_BOOTSTRAP_TOKEN", "SP_TOKEN", "SP_API_TOKEN", "HTTP_PROXY", "HTTPS_PROXY",
    "LD_PRELOAD", "PYTHONPATH", "STORAGE_FAILPOINT", "SP_SECRET", "CLUSTER_SECRET",
]
with open(path_out, "w", encoding="utf-8") as h:
    json.dump({{k: os.environ.get(k) for k in keys}}, h)
sys.stdout.write("project_id: %s\\nname: demo\\n" % ("a" * 32))
"""


@pytest.fixture()
def path_capture(tmp_path: Path):
    path_capture_file = tmp_path / "env.json"
    path_script = tmp_path / "fake-server"
    path_script.write_text(
        k_recorder_template.format(str_path=str(path_capture_file)), encoding="utf-8")
    path_script.chmod(0o755)
    yield path_script, path_capture_file


def _pollute(monkeypatch) -> None:
    monkeypatch.setenv("SP_BOOTSTRAP_TOKEN", "c" * 64)
    monkeypatch.setenv("SP_TOKEN", "leak-token")
    monkeypatch.setenv("SP_API_TOKEN", "leak-api")
    monkeypatch.setenv("HTTP_PROXY", "http://proxy.invalid:3128")
    monkeypatch.setenv("HTTPS_PROXY", "http://proxy.invalid:3128")
    monkeypatch.setenv("LD_PRELOAD", "/evil/inject.so")
    monkeypatch.setenv("PYTHONPATH", "/evil/py")
    monkeypatch.setenv("STORAGE_FAILPOINT", "chunk_durable_before_put_chunk")
    monkeypatch.setenv("SP_SECRET", "nope")
    monkeypatch.setenv("CLUSTER_SECRET", "nope")
    monkeypatch.setenv("CLUSTER_ID", "cluster-x")
    monkeypatch.setenv("NODE_ID", "node-7")
    monkeypatch.setenv("LANG", "C.UTF-8")


def test_bootstrap_env_is_exact_whitelist(path_capture, monkeypatch, tmp_path):
    """父进程被污染时，子进程只收到白名单变量；敏感变量一个都不进。"""

    path_script, path_capture_file = path_capture
    _pollute(monkeypatch)
    monkeypatch.setenv("STORAGE_ROOT", "/should/not/win")

    path_root = tmp_path / "storage"
    path_root.mkdir()
    engine.run_bootstrap(["bootstrap-project", "demo"], str(path_root),
                         opt_server_bin=str(path_script))

    import json

    js_env = json.loads(path_capture_file.read_text(encoding="utf-8"))
    # STORAGE_ROOT 由解析后的参数决定，不继承父环境的值。
    assert js_env["STORAGE_ROOT"] == str(path_root.resolve())
    # 白名单内且在父环境中存在的变量被继承。
    assert js_env["LANG"] == "C.UTF-8"
    assert js_env["CLUSTER_ID"] == "cluster-x"
    assert js_env["NODE_ID"] == "node-7"
    # USER/LOGNAME 由运行账号解析（非空），不是父环境任意值。
    assert js_env["USER"]
    assert js_env["LOGNAME"] == js_env["USER"]
    # 敏感/注入类变量一律不继承。
    for str_key in ("SP_BOOTSTRAP_TOKEN", "SP_TOKEN", "SP_API_TOKEN", "HTTP_PROXY",
                    "HTTPS_PROXY", "LD_PRELOAD", "PYTHONPATH", "STORAGE_FAILPOINT",
                    "SP_SECRET", "CLUSTER_SECRET"):
        assert js_env[str_key] is None, f"不应继承 {str_key}"


def test_bootstrap_env_key_set_is_bounded(path_capture, monkeypatch, tmp_path):
    """断言实际 env 的键集合：白名单 + STORAGE_ROOT + USER/LOGNAME，不含其它。"""

    path_script, path_capture_file = path_capture
    _pollute(monkeypatch)
    path_root = tmp_path / "storage"
    path_root.mkdir()
    engine.run_bootstrap(["bootstrap-project", "demo"], str(path_root),
                         opt_server_bin=str(path_script))

    import json

    js_env = json.loads(path_capture_file.read_text(encoding="utf-8"))
    # 只断言被捕获键中"应当存在"的集合；敏感键必须全部为 None（见上一个用例）。
    assert set(k for k, v in js_env.items() if v is not None) <= {
        "STORAGE_ROOT", "USER", "LOGNAME", "LANG", "LC_ALL", "LC_CTYPE", "TZ",
        "CLUSTER_ID", "NODE_ID", "CLUSTER_NODES", "CLUSTER_NODE_ENDPOINTS",
        "NODE_RPC_ADDRESS", "NODE_RPC_PORT", "CLUSTER_CA_CERT", "NODE_CERT",
        "NODE_KEY", "PATH",
    }


def test_bootstrap_token_not_leaked_from_parent_env(tmp_path, monkeypatch):
    """污染父环境下签发两次必须得到不同令牌（假引擎复刻真实 env/random 语义）。

    引擎真实语义（src/main.cpp）：环境里有 SP_BOOTSTRAP_TOKEN 就签发该已知令牌，
    否则随机生成。这里用假引擎复刻该分支；白名单让环境变量到不了子进程，因此两次
    都是随机的、互不相同。若不继承白名单（旧 dict(os.environ, ...)），两次都会等于
    父环境预置的令牌，直接暴露污染签发缺陷。
    """

    str_script = r"""#!/usr/bin/env python3
import os, secrets, sys
token = os.environ.get("SP_BOOTSTRAP_TOKEN") or secrets.token_hex(32)
sys.stdout.write("token: %s\nproject_id: %s\ncan_write: true\n" % (token, "a" * 32))
"""
    path_script = tmp_path / "fake-issue-server"
    path_script.write_text(str_script, encoding="utf-8")
    path_script.chmod(0o755)

    monkeypatch.setenv("SP_BOOTSTRAP_TOKEN", "d" * 64)
    path_root = tmp_path / "storage"
    path_root.mkdir()

    str_out_a = engine.run_bootstrap(["bootstrap-token", "a" * 32, "--write"],
                                     str(path_root), opt_server_bin=str(path_script))
    str_out_b = engine.run_bootstrap(["bootstrap-token", "a" * 32, "--write"],
                                     str(path_root), opt_server_bin=str(path_script))
    v_tokens = [line.split(": ", 1)[1].strip() for line in (str_out_a + str_out_b).splitlines()
                if line.startswith("token:")]
    assert len(v_tokens) == 2
    assert all(str_token != "d" * 64 for str_token in v_tokens), \
        "不得签发父环境里预置的已知令牌"
    assert v_tokens[0] != v_tokens[1], "污染环境不影响引擎随机生成令牌"


def _resolve_real_server_bin() -> Path:
    """与 sp-admin 的 resolve_server_bin 同序：SP_SERVER_BIN > SP_TEST_SERVER_BIN > build/。

    本测试没有 --server-bin 入口，故从环境变量开始。显式配置无效时**硬失败**而不是
    跳过：配错路径却"静默通过"会让文档层的白名单核验看起来跑过、实际没跑。
    """
    for str_env in ("SP_SERVER_BIN", "SP_TEST_SERVER_BIN"):
        str_value = os.environ.get(str_env, "").strip()
        if not str_value:
            continue
        path_bin = Path(str_value).expanduser()
        if not path_bin.is_file() or not os.access(path_bin, os.X_OK):
            pytest.fail(f"{str_env} 指定的 storage-server 不可用：{path_bin}"
                        "（显式配置无效时不会静默跳过）")
        return path_bin.resolve()
    return Path(__file__).resolve().parents[2] / "build" / "storage-server"


def test_bootstrap_env_real_binary_issues_fresh_tokens(tmp_path, monkeypatch):
    """真实引擎：污染父环境不改变随机签发（二进制不可加载时跳过并说明）。"""

    path_bin = _resolve_real_server_bin()
    if not path_bin.is_file():
        pytest.skip("需要已编译的 build/storage-server，或用 SP_TEST_SERVER_BIN 指定")

    path_root = tmp_path / "storage"
    path_root.mkdir()
    # 先探测真实引擎能否在本环境加载（开发机构建缺 RUNPATH 时依赖 LD_LIBRARY_PATH，
    # 而白名单按设计不继承 LD_*）；不能加载则跳过并给出原因，不让环境问题伪装成败。
    res_probe = subprocess.run(
        [str(path_bin), "bootstrap-list-projects"],
        env=engine._bootstrap_env(str(path_root)), capture_output=True, text=True, check=False)
    if res_probe.returncode == 127 or "shared libraries" in (res_probe.stderr or ""):
        pytest.skip("storage-server 在本环境需 LD_LIBRARY_PATH，白名单按设计不继承 LD_*；"
                    "请在带 RUNPATH/系统库的部署环境运行该核验")

    monkeypatch.setenv("SP_BOOTSTRAP_TOKEN", "d" * 64)

    # 用测试对象自身的引导通路（同一环境白名单、同一二进制解析结果）建项目，
    # 避免 sp_server 只认 SP_TEST_SERVER_BIN 而与上面 SP_SERVER_BIN 的解析分叉。
    str_project = engine.parse_fields(engine.run_bootstrap(
        ["bootstrap-project", "polluted"], str(path_root),
        opt_server_bin=str(path_bin)))["project_id"]
    v_tokens = []
    for _ in range(2):
        str_out = engine.run_bootstrap(["bootstrap-token", str_project, "--write"],
                                       str(path_root), opt_server_bin=str(path_bin))
        v_tokens += [line.split(": ", 1)[1].strip() for line in str_out.splitlines()
                     if line.startswith("token:")]
    assert all(str_token != "d" * 64 for str_token in v_tokens)
    assert v_tokens[0] != v_tokens[1]


def test_sp_admin_has_only_documented_command_groups():
    """sp_admin 的 CLI 组是白名单：十二组 + backup/restore/export-training；
    collection/feedback 是采集交接与线上反馈工具（含纯文件子命令与联网接收/发布子命令），
    placement/repair 只入队（须停机），lineage 只做离线 check/pack；
    真正的迁移与巡检执行仍由服务端维护循环承担。"""

    import argparse

    import sp_admin.cli as cli

    parser = cli.build_parser()
    v_choices = set()
    for v_action in parser._actions:
        if isinstance(v_action, argparse._SubParsersAction):
            v_choices.update(v_action.choices.keys())
    assert v_choices == {"project", "token", "user", "feature", "queue", "gc",
                         "backup", "restore", "export-training", "cluster",
                         "placement", "repair", "lineage", "collection", "feedback"}
    for str_absent in ("migrate", "inspect", "reclaim"):
        assert str_absent not in v_choices
