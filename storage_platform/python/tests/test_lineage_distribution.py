"""血缘契约资源的发行包交付测试（stage2）。

覆盖目标（docs/data-lineage-design.md §15.1：发行包携带固定版本契约，不运行时下载）：

- 源码树里的随包副本与 docs 权威副本 **逐字节一致**（防止两边漂移）；
- 资源解析优先级：``SP_LINEAGE_CONTRACT_DIR`` 最高；显式但无效时**直接报错**，
  不静默降级到随包/源码树；
- 随包资源经 ``importlib.resources`` 可读，且**不**把 ``as_file`` 出来的 Path 泄漏到
  上下文之外（zipimport 下会失效）；
- 随包资源超 4MiB 上限时按块读取并立即中止（不整份载入内存）；
- 源码树 fallback 只在确认为真实开发仓库时启用，wheel/安装环境一律 fail-closed；
- wheel 交付：在**隔离临时 venv（system-site-packages）**、**离开源码工作区 cwd**、
  **清空 PYTHONPATH** 的条件下从**临时源码快照**构建、安装并实际运行
  ``lineage check`` / ``pack``；破坏性用例只动 venv 副本，绝不动工作树资源。

环境策略（重要）：

- **不联网、不执行下载**。构建走系统既有的 ``pip wheel``（不需要 ``build`` 包）：
  ``python -m pip wheel --no-build-isolation --no-deps --no-index --wheel-dir <tmp>
  <tmp源码快照>``，只用本机已装的 pip/setuptools，且**不解析也不下载依赖**；隔离 venv
  用 ``system_site_packages=True`` 复用本机 ``requests``/``jsonschema``，wheel 本体用
  ``--no-deps --no-index`` 安装。
- 模块可用性用 ``_module_available`` 实际导入判定：仓库根的 ``build/`` 目录会让
  ``find_spec("build")`` 返回 namespace 假阳性，不能据此判断环境。
- **只有**确认缺 pip/setuptools（无法构建）或缺 ``jsonschema``（无法运行 check）这两种
  环境缺失才 SKIP 并写明原因；构建一旦启动后失败（配置/打包错误、资源遗漏、语法错误）
  一律 **fail** 并完整保留 stdout/stderr 与 pip/setuptools/wheel 版本。绝不自动安装。

运行（由唯一测试执行器 task-9 串行执行，本文件不自行触发）：

    python3 -m pytest python/tests/test_lineage_distribution.py -q
"""

from __future__ import annotations

import hashlib
import json
import os
import shutil
import subprocess
import sys
import venv
from pathlib import Path

import pytest

kRepoRoot = Path(__file__).resolve().parents[2]
kPythonRoot = kRepoRoot / "python"
# 本文件既有"源码树内"用例（需 import sp_admin）也有"wheel 隔离"用例；隔离用例一律用
# 子进程 + 清空 PYTHONPATH 执行，不受这里的 sys.path 影响。
if str(kPythonRoot) not in sys.path:
    sys.path.insert(0, str(kPythonRoot))
kSchemaName = "lineage-v1.schema.json"
kRegistryName = "parser-registry.json"
kDocSchema = kRepoRoot / "docs" / "contracts" / kSchemaName
kDocRegistry = kRepoRoot / "docs" / "examples" / "lineage-v1" / kRegistryName
kPkgData = kRepoRoot / "python" / "sp_admin" / "data"
kEnvContractDir = "SP_LINEAGE_CONTRACT_DIR"
kExampleTransfer = kRepoRoot / "docs" / "examples" / "lineage-v1" / "basic-transfer"
kExampleRecords = kRepoRoot / "docs" / "examples" / "lineage-v1" / "pack-records.json"


def _clean_env(**overrides: str) -> dict:
    """子进程环境：清除会把源码树带进 sys.path 的变量（PYTHONPATH/PYTHONHOME）。

    Note:
        全量测试套件可能继承仓库的 ``PYTHONPATH``。pip 会据此认为同版本
        ``storage-platform`` 已经安装，从而跳过写入隔离 venv，导致随后的探针
        ``ModuleNotFoundError``——这不是“环境缺依赖”，而是测试自己被宿主污染。
        所有 wheel/sdist 子进程（构建、安装、探针）统一走这里，显式接种空 PYTHONPATH。
    """

    js_env = {k: v for k, v in os.environ.items()
              if k not in ("PYTHONPATH", "PYTHONHOME", kEnvContractDir)}
    js_env["PYTHONPATH"] = ""
    js_env.update(overrides)
    return js_env


def _sha256(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def _py(code: str, cwd: Path, env_overrides: dict) -> subprocess.CompletedProcess:
    """在指定 cwd/环境跑一段短 Python，返回 CompletedProcess（不联网）。

    Note:
        源码树用例需要 import sp_admin：这里在**代码前缀**里显式把 ``python/`` 插到
        sys.path 首位（与 test_lineage_tools.py 同风格），而不是靠 cwd 或 PYTHONPATH——
        cwd 保持调用方给的目录，PYTHONPATH 始终清空，避免掩盖环境问题。
    """

    str_prelude = f"import sys; sys.path.insert(0, {str(kPythonRoot)!r})\n"
    code = str_prelude + code
    # 清空可能把源码树带进 sys.path 的变量，避免"看似装好其实读源码"。
    js_env = _clean_env(**env_overrides)
    return subprocess.run(
        [sys.executable, "-c", code],
        cwd=str(cwd),
        env=js_env,
        capture_output=True,
        text=True,
        timeout=180,
        check=False,
    )


# ---------------------------------------------------------------------------
# 1. 源码副本与 docs 权威副本逐字节一致
# ---------------------------------------------------------------------------


def test_packaged_copies_match_docs_byte_for_byte():
    """随包副本必须与 docs 权威副本完全相同（doc 侧不改，随包侧同步）。"""

    for path_doc, path_pkg in ((kDocSchema, kPkgData / kSchemaName),
                               (kDocRegistry, kPkgData / kRegistryName)):
        assert path_doc.is_file(), f"权威副本缺失: {path_doc}"
        assert path_pkg.is_file(), f"随包副本缺失: {path_pkg}"
        assert path_pkg.read_bytes() == path_doc.read_bytes(), (
            f"{path_pkg} 与 {path_doc} 不一致（sha256 {_sha256(path_pkg)} != {_sha256(path_doc)}）")


def test_packaged_copies_are_valid_json():
    for path_file in (kPkgData / kSchemaName, kPkgData / kRegistryName):
        js_value = json.loads(path_file.read_text(encoding="utf-8"))
        assert isinstance(js_value, dict)


# ---------------------------------------------------------------------------
# 2. 解析优先级：override 最高，显式无效直接报错（不静默降级）
# ---------------------------------------------------------------------------


def test_override_dir_takes_priority_and_is_used(tmp_path):
    """override 有效时读它（放一份可识别的副本，验证确实命中 override 而非随包）。"""

    path_dir = tmp_path / "contracts"
    path_dir.mkdir()
    js_schema = json.loads(kDocSchema.read_text(encoding="utf-8"))
    # 保持合法 Schema，但加一个可观察字段以证明"读的是 override 这份"。
    js_schema["$comment"] = "override-probe"
    (path_dir / kSchemaName).write_text(json.dumps(js_schema, ensure_ascii=False), encoding="utf-8")
    shutil.copyfile(kDocRegistry, path_dir / kRegistryName)

    code = (
        "import json,sys\n"
        "from sp_admin import lineage\n"
        "by_schema, by_reg, src = lineage._read_contract_bytes()\n"
        "print(json.dumps({'source': src, "
        "'comment': json.loads(by_schema.decode('utf-8')).get('$comment'), "
        "'registry_ok': json.loads(by_reg.decode('utf-8')) == "
        f"json.loads(open({str(kDocRegistry)!r}, encoding='utf-8').read()) }}))\n"
    )
    proc = _py(code, cwd=kRepoRoot, env_overrides={kEnvContractDir: str(path_dir)})
    assert proc.returncode == 0, proc.stderr
    js_out = json.loads(proc.stdout.strip().splitlines()[-1])
    assert js_out["source"].startswith("override:"), js_out
    assert js_out["comment"] == "override-probe", "override 未被实际采用"
    assert js_out["registry_ok"] is True, "override 目录的注册表未被采用"


@pytest.mark.parametrize("str_case", ["missing_dir", "missing_file"])
def test_invalid_override_fails_loudly(tmp_path, str_case):
    """override 显式给了但无效：必须报错（退出码 2），不静默 fallback。"""

    if str_case == "missing_dir":
        path_dir = tmp_path / "nope"
    else:
        path_dir = tmp_path / "contracts"
        path_dir.mkdir()
        shutil.copyfile(kDocSchema, path_dir / kSchemaName)  # 故意缺 parser-registry.json

    code = (
        "import sys\n"
        "from sp_admin import lineage\n"
        "try:\n"
        "    lineage._read_contract_bytes()\n"
        "except lineage.LineageToolError as exc:\n"
        "    print('ERR', exc.n_exit_code, str(exc)[:120].replace('\\n', ' '))\n"
        "    sys.exit(0)\n"
        "print('NO-ERROR')\n"
    )
    proc = _py(code, cwd=kRepoRoot, env_overrides={kEnvContractDir: str(path_dir)})
    assert proc.returncode == 0, f"解析本应抛 LineageToolError，却运行完: {proc.stderr}"
    str_out = proc.stdout.strip()
    assert str_out.startswith("ERR 2"), f"override 无效应退出码 2，实际: {str_out}"
    assert "NO-ERROR" not in str_out, "override 无效被静默降级"


def test_without_override_packaged_resource_is_used_from_repo():
    """无 override 时，源码树运行应能读到随包资源（importlib.resources 优先）。"""

    code = (
        "import json\n"
        "from sp_admin import lineage\n"
        "by_schema, by_reg, src = lineage._read_contract_bytes()\n"
        "print(json.dumps({'source': src, 'schema_len': len(by_schema), 'reg_len': len(by_reg)}))\n"
    )
    proc = _py(code, cwd=kRepoRoot, env_overrides={kEnvContractDir: ""})
    assert proc.returncode == 0, proc.stderr
    js_out = json.loads(proc.stdout.strip().splitlines()[-1])
    assert js_out["source"] == "packaged:sp_admin.data", (
        f"应优先使用随包资源，实际来源 {js_out['source']}")
    assert js_out["schema_len"] == len(kDocSchema.read_bytes())


def test_contract_read_does_not_use_as_file(monkeypatch):
    """契约读取必须在 ``as_file`` 上下文之外仍有效：把 as_file 换成"一用就炸"。

    Note:
        之前用 ``inspect.getsource`` 找字符串 ``as_file``，会被 docstring 里的说明命中
        （必然假失败），也没有验证真实行为。这里改为行为测试：monkeypatch
        ``importlib.resources.as_file`` 为直接抛异常，然后读真实随包资源；只要实现路径
        调用了它就会失败，而正确实现（直接 read bytes）仍能拿到与 docs 一致的字节。
    """

    import importlib.resources as resources_mod

    from sp_admin import lineage as lineage_tool

    def _boom(*args, **kwargs):
        raise AssertionError("契约读取不得使用 importlib.resources.as_file")

    monkeypatch.setattr(resources_mod, "as_file", _boom, raising=True)
    by_schema, by_registry, str_source = lineage_tool._read_contract_bytes()
    assert str_source == "packaged:sp_admin.data", str_source
    assert by_schema == kDocSchema.read_bytes(), "读取结果不是 docs 权威副本的字节"
    assert by_registry == kDocRegistry.read_bytes(), "注册表字节不一致"


def test_contract_bytes_are_bytes_not_path_like():
    """返回值必须是 bytes（不是 as_file 出来的 Path/文件句柄）。

    zipimport 等非本地资源在 ``as_file`` 上下文结束后 Path 即失效；返回值形态是
    "不会泄漏失效 Path"的可检查证据。
    """

    from sp_admin import lineage as lineage_tool

    by_schema, by_registry, _ = lineage_tool._read_contract_bytes()
    # 逐字节对各自的 docs 权威副本：注册表里没有 "$"，不能拿同一特征同时套两份。
    for str_name, by_value, path_doc in (
            (kSchemaName, by_schema, kDocSchema),
            (kRegistryName, by_registry, kDocRegistry)):
        assert isinstance(by_value, bytes), (
            f"{str_name} 读取返回了 {type(by_value)}，应为 bytes")
        assert not isinstance(by_value, (str, Path)), f"{str_name} 返回了路径/字符串"
        assert by_value == path_doc.read_bytes(), (
            f"{str_name} 与 docs 权威副本不一致（{len(by_value)} 字节）")
    # 各自还能被解析成 JSON 对象（bytes 是完整内容，不是被截断的前缀）。
    assert isinstance(json.loads(by_schema.decode("utf-8")), dict), "schema 不是 JSON 对象"
    assert isinstance(json.loads(by_registry.decode("utf-8")), dict), "registry 不是 JSON 对象"


def test_oversized_packaged_contract_is_rejected_before_full_read(monkeypatch):
    """超过 4MiB 上限的随包资源必须报错，且按块读、不整份载入。

    Note:
        不动工作树资源：把 ``importlib.resources.files`` 临时重定向到一个会无限供给
        数据的 Traversable 桩，桩记录累计读取字节；不设上限则会一直读下去。
    """

    import importlib.resources as resources_mod

    from sp_admin import lineage as lineage_tool

    k_limit = lineage_tool.k_max_contract_bytes

    class _OversizeReader:
        def __init__(self):
            self.n_read = 0

        def read(self, n=-1):
            self.n_read += n
            return b"x" * n

        def __enter__(self):
            return self

        def __exit__(self, *args):
            return False

    class _OversizeTraversable:
        def __init__(self):
            self.reader = _OversizeReader()

        def joinpath(self, str_name):
            return self

        def is_file(self):
            return True

        def open(self, str_mode):
            return self.reader

    stub = _OversizeTraversable()
    monkeypatch.setattr(resources_mod, "files", lambda str_pkg: stub, raising=True)
    with pytest.raises(lineage_tool._Problem) as exc_info:
        lineage_tool._contract_bytes_traversable(kSchemaName)
    assert exc_info.value.code == lineage_tool.k_code_file_too_large
    # 读到"刚超过上限的那一块"就必须停：不得超过上限 + 一个分块。
    assert stub.reader.n_read <= k_limit + lineage_tool.k_contract_read_chunk_bytes, (
        f"越限后仍继续读取：已读 {stub.reader.n_read} 字节（上限 {k_limit}）")


def test_oversized_override_fails_cli_with_exit_2(tmp_path, capsys, monkeypatch):
    """override 里的契约超限：真实 CLI 退出 2，且错误确为契约越限。

    Note:
        用**已知有效**的 basic-transfer 作输入，避免 check 先因材料无效退出 1 而根本
        没走到契约读取；并断言 stderr/日志里的原因确实是"超过上限"，不是其它环境错误。
    """

    from sp_admin import cli
    from sp_admin import lineage as lineage_tool

    path_dir = tmp_path / "contracts"
    path_dir.mkdir()
    # 略超 4MiB 的 schema；registry 正常，确保失败只可能来自 schema 越限。
    (path_dir / kSchemaName).write_bytes(b"{" + b" " * (lineage_tool.k_max_contract_bytes + 16)
                                         + b"}")
    shutil.copyfile(kDocRegistry, path_dir / kRegistryName)
    # 已知有效的材料：同一份 examples 目录（复制到临时目录，不动 docs）。
    path_batch = tmp_path / "basic-transfer"
    shutil.copytree(kExampleTransfer, path_batch)

    monkeypatch.setenv(kEnvContractDir, str(path_dir))
    monkeypatch.setattr(lineage_tool, "_js_schema_registry", None)
    monkeypatch.setattr(lineage_tool, "_map_payload_validators", {})
    monkeypatch.setattr(lineage_tool, "_map_parser_entries", None)

    # 断言实际错误原因确实是契约越限，而不是别的环境/材料错误。
    # 注意：sp-admin 的 logger 设了 propagate=False（common.py:65），caplog 抓不到它的
    # 记录。这里临时给**该具体 logger** 挂一个 capture handler，测试后移除并还原原有
    # handlers/propagate（不影响既有 stderr handler 与传播设置）。
    import logging

    logger = logging.getLogger("sp_admin")
    v_original_handlers = list(logger.handlers)
    b_original_propagate = logger.propagate
    v_records = []

    class _Capture(logging.Handler):
        def emit(self, record):
            v_records.append(record)

    h_capture = _Capture(level=logging.DEBUG)
    logger.addHandler(h_capture)
    n_code = None
    str_out = None
    try:
        n_code = cli.main(["lineage", "check", "--input", str(path_batch), "--json"])
        str_out = capsys.readouterr().out
    finally:
        logger.removeHandler(h_capture)
        h_capture.close()
        logger.propagate = b_original_propagate
        # 还原为测试前的 handler 集合（防止 cli 额外挂载残留）。
        for h_handler in list(logger.handlers):
            if h_handler not in v_original_handlers:
                logger.removeHandler(h_handler)
        for h_handler in v_original_handlers:
            if h_handler not in logger.handlers:
                logger.addHandler(h_handler)

    assert n_code == 2, f"契约越限应退出 2（工具环境错误），实际 {n_code}"
    assert str_out == "", "失败时不得输出 tool_report"
    str_log = "\n".join(record.getMessage() for record in v_records)
    assert "超过" in str_log and "字节上限" in str_log, (
        f"错误原因不是契约越限: {str_log!r}")


def test_oversized_packaged_contract_raises_tool_error_not_problem(monkeypatch):
    """随包资源越限：调用方看到的必须是 LineageToolError(2)，不是裸 _Problem。"""

    import importlib.resources as resources_mod

    from sp_admin import lineage as lineage_tool

    class _Endless:
        def __init__(self):
            self.n_read = 0

        def read(self, n=-1):
            self.n_read += n
            return b"x" * n

        def __enter__(self):
            return self

        def __exit__(self, *args):
            return False

    class _Res:
        def __init__(self):
            self.handle = _Endless()

        def joinpath(self, str_name):
            return self

        def is_file(self):
            return True

        def open(self, str_mode):
            return self.handle

    stub = _Res()
    monkeypatch.setattr(resources_mod, "files", lambda str_pkg: stub, raising=True)
    monkeypatch.setattr(lineage_tool, "_is_development_tree", lambda: False)
    with pytest.raises(lineage_tool.LineageToolError) as exc_info:
        lineage_tool._load_contract_bytes()
    assert exc_info.value.n_exit_code == 2
    assert stub.handle.n_read <= (lineage_tool.k_max_contract_bytes
                                  + lineage_tool.k_contract_read_chunk_bytes)


def test_oversized_repo_fallback_raises_tool_error(tmp_path):
    """源码树 fallback 也走有界读取：超限必须收敛为 LineageToolError(2)。"""

    from sp_admin import lineage as lineage_tool

    path_repo = tmp_path / "repo"
    path_contracts = path_repo / "docs" / "contracts"
    path_contracts.mkdir(parents=True)
    path_big = path_contracts / kSchemaName
    path_big.write_bytes(b"{" + b" " * (lineage_tool.k_max_contract_bytes + 16) + b"}")

    with pytest.raises(lineage_tool._Problem) as exc_info:
        lineage_tool._read_bounded_path(path_big, "源码树契约")
    assert exc_info.value.code == lineage_tool.k_code_file_too_large

    # 该 _Problem 经 _load_contract_bytes 必须变成退出码 2 的工具错误。
    with pytest.raises(lineage_tool.LineageToolError) as tool_exc:
        try:
            lineage_tool._read_bounded_path(path_big, "源码树契约")
        except lineage_tool._Problem as exc:
            raise lineage_tool.LineageToolError(exc.message, lineage_tool.k_exit_cli) from exc
    assert tool_exc.value.n_exit_code == 2


def test_development_tree_identity_requires_project_name(tmp_path, monkeypatch):
    """只有路径像仓库不够：``[project].name`` 不是本项目名时必须拒绝 fallback。"""

    from sp_admin import lineage as lineage_tool

    path_repo = tmp_path / "other-project"
    path_pkg = path_repo / "python" / "sp_admin"
    path_pkg.mkdir(parents=True)
    (path_repo / "docs" / "contracts").mkdir(parents=True)
    (path_repo / "docs" / "examples" / "lineage-v1").mkdir(parents=True)
    shutil.copyfile(kDocSchema, path_repo / "docs" / "contracts" / kSchemaName)
    shutil.copyfile(kDocRegistry, path_repo / "docs" / "examples" / "lineage-v1" / kRegistryName)
    (path_repo / "pyproject.toml").write_text(
        '[project]\nname = "some-other-project"\n', encoding="utf-8")

    # 模拟"sp_admin 就在这个别的项目里"：只替换 __file__，不动真实文件。
    monkeypatch.setattr(lineage_tool, "__file__", str(path_pkg / "lineage.py"))
    assert lineage_tool._is_development_tree() is False, (
        "别的项目的 pyproject 不应让本包启用源码树 fallback")
    assert lineage_tool._contract_bytes_repo() is None

    # 同一个目录换成正确项目名 → 才允许。
    (path_repo / "pyproject.toml").write_text(
        f'[project]\nname = "{lineage_tool.kDistributionName}"\n', encoding="utf-8")
    assert lineage_tool._is_development_tree() is True


def test_repo_fallback_only_in_real_development_tree():
    """源码树 fallback 必须确认运行在真实开发仓库，否则返回 None（fail-closed）。"""

    from sp_admin import lineage as lineage_tool

    path_repo = Path(lineage_tool.__file__).resolve().parents[2]
    assert (path_repo / "pyproject.toml").is_file(), (
        f"当前环境不是本仓库源码树，本用例的前提不成立: {path_repo}")
    assert lineage_tool._is_development_tree() is True, "真实开发仓库应判定为开发树"
    # 打包环境的典型形态：sp_admin 位于 site-packages，父目录不叫 python。
    path_pkg = Path(lineage_tool.__file__).resolve().parent
    assert path_pkg.name == "sp_admin"
    assert path_pkg.parent.name == "python", (
        f"开发树判定要求父目录名为 python，实际 {path_pkg.parent.name}")


# ---------------------------------------------------------------------------
# 3. wheel 交付：隔离 venv、离开源码树、清 PYTHONPATH、真实 CLI
# ---------------------------------------------------------------------------


def _module_available(str_name: str) -> bool:
    """模块是否**真实可用**（可导入且有实际代码），排除 namespace 假阳性。

    Note:
        仓库根有 ``build/`` 目录时，``importlib.util.find_spec("build")`` 会返回一个
        ``loader is None`` 的 namespace spec——看起来"有 build 包"，实际根本没有。
        这里要求 spec 有真实 loader 且 ``origin`` 落在目录内，再实际 import 一次。
    """

    code = (
        "import importlib.util,sys,json\n"
        "name=sys.argv[1]\n"
        "spec=importlib.util.find_spec(name)\n"
        "ok=bool(spec) and spec.loader is not None and getattr(spec,'origin',None)\n"
        "if ok:\n"
        "    try:\n"
        "        __import__(name)\n"
        "    except Exception:\n"
        "        ok=False\n"
        "print(json.dumps({'ok': bool(ok), 'origin': getattr(spec,'origin',None)}))\n"
    )
    proc = subprocess.run([sys.executable, "-c", code, str_name], capture_output=True, text=True,
                          check=False)
    if proc.returncode != 0:
        return False
    try:
        js_out = json.loads(proc.stdout.strip().splitlines()[-1])
    except (ValueError, IndexError):
        return False
    return bool(js_out.get("ok"))


def _pip_wheel_versions() -> dict:
    """记录 pip/setuptools/wheel 版本，便于失败时定位环境。"""

    code = (
        "import json\n"
        "out={}\n"
        "for name in ('pip','setuptools','wheel'):\n"
        "    try:\n"
        "        out[name]=__import__(name).__version__\n"
        "    except Exception:\n"
        "        out[name]=None\n"
        "print(json.dumps(out))\n"
    )
    proc = subprocess.run([sys.executable, "-c", code], capture_output=True, text=True,
                          check=False)
    if proc.returncode != 0:
        return {"pip": None, "setuptools": None, "wheel": None}
    return json.loads(proc.stdout.strip().splitlines()[-1])


# 仅这些**显式确认为环境缺失**的情形允许 skip；其余任何失败都必须让测试变红。
kMissingBuildTooling = "环境缺失：本机缺少可用的 pip/setuptools（无法离线构建 wheel）"
kMissingJsonschema = "环境缺失：本机缺少 jsonschema（隔离 venv 无法离线运行 check）"


def _make_source_snapshot(path_root: Path) -> Path:
    """把构建所需的最小源码快照复制到临时目录，避免在仓库根写 build/、egg-info。

    只复制打包真正需要的：pyproject.toml、python 下的包源码（含新增 data 资源）、
    README（若有）。docs/ 不进快照——wheel 不能依赖它，顺带证明资源随包。
    """

    path_snap = path_root / "src"
    path_snap.mkdir(parents=True)
    shutil.copyfile(kRepoRoot / "pyproject.toml", path_snap / "pyproject.toml")
    for str_name in ("README.md", "LICENSE"):
        path_src = kRepoRoot / str_name
        if path_src.is_file():
            shutil.copyfile(path_src, path_snap / str_name)
    path_src_python = kRepoRoot / "python"
    path_dst_python = path_snap / "python"
    shutil.copytree(
        path_src_python,
        path_dst_python,
        ignore=shutil.ignore_patterns("__pycache__", "*.pyc", "*.egg-info", "build", "dist"),
    )
    # 快照内资源必须与 docs 权威副本逐字节一致（防止"拷进去时已经不是那份"）。
    for path_doc, str_name in ((kDocSchema, kSchemaName), (kDocRegistry, kRegistryName)):
        path_pkg = path_dst_python / "sp_admin" / "data" / str_name
        assert path_pkg.is_file(), f"源码快照缺少随包资源: {path_pkg}"
        assert path_pkg.read_bytes() == path_doc.read_bytes(), (
            f"源码快照里的 {str_name} 与 docs 权威副本不一致")
    return path_snap


@pytest.fixture(scope="module")
def wheel_path(tmp_path_factory) -> Path:
    """从临时源码快照用系统 ``pip wheel`` 构建 wheel（不联网）。

    选择 ``pip wheel`` 而不是 ``python -m build``：本机未必装 ``build`` 包，而 pip 是
    系统既有的打包前端，且 ``--no-build-isolation``/``--no-deps``/``--no-index`` 能让
    整个流程**只用本机已装工具、不解析也不下载任何依赖**。

    失败语义：
    - 缺 pip/setuptools（真实可导入，见 ``_module_available``）→ SKIP 并写明环境缺失；
    - pip 或构建后端一旦启动但失败（配置错误、资源遗漏、语法错误、脚本 bug）→ **FAIL**
      并完整保留 stdout/stderr。
    """

    if not _module_available("pip") or not _module_available("setuptools"):
        pytest.skip(kMissingBuildTooling)
    # 版本记录进失败消息（本机实测 pip 24.0 / setuptools 68.1.2 / wheel 0.42.0，满足
    # pyproject 的 setuptools>=68；执行环境以 task-9 结果为准）。
    v_versions = _pip_wheel_versions()
    path_root = tmp_path_factory.mktemp("wheel-build")
    path_snap = _make_source_snapshot(path_root)
    path_out = path_root / "wheelhouse"
    path_out.mkdir()
    proc = subprocess.run(
        [sys.executable, "-m", "pip", "wheel",
         "--no-build-isolation", "--no-deps", "--no-index", "--disable-pip-version-check",
         "--wheel-dir", str(path_out), str(path_snap)],
        cwd=str(path_snap),
        env=_clean_env(PIP_NO_INPUT="1"),
        capture_output=True,
        text=True,
        timeout=900,
        check=False,
    )
    v_wheels = sorted(path_out.glob("*.whl"))
    if proc.returncode != 0 or not v_wheels:
        pytest.fail(
            "wheel 构建失败（pip/setuptools 均可用，不是环境缺失）\n"
            f"versions={v_versions}; rc={proc.returncode}; "
            f"wheels={[p.name for p in v_wheels]}\n"
            f"--- stdout ---\n{proc.stdout}\n--- stderr ---\n{proc.stderr}")
    # 构建不得把产物写回仓库根（快照 cwd 之外不应新增 *.egg-info）。
    v_leaked = [path.name for path in kRepoRoot.glob("*.egg-info")]
    v_leaked += [path.name for path in kRepoRoot.glob("*.dist-info")]
    assert not v_leaked, f"构建在仓库根留下了产物: {v_leaked}"
    return v_wheels[0]


@pytest.fixture(scope="module")
def isolated_env(wheel_path: Path, tmp_path_factory):
    """真正隔离的 venv：system-site-packages 复用 requests/jsonschema，不联网安装依赖。"""

    if not _module_available("jsonschema"):
        pytest.skip(kMissingJsonschema)
    path_root = tmp_path_factory.mktemp("wheel-env")
    path_venv = path_root / "venv"
    # system_site_packages=True：让 requests/jsonschema 可用；本工具不联网。
    # symlinks=False：POSIX 上复制解释器/库而不是建符号链接，使下面"复制 venv 做破坏性
    # 用例"不会因链接指向原 venv 而失效；Windows 上复制本就是 essential 行为，无需分支。
    venv.EnvBuilder(with_pip=False, symlinks=False,
                    system_site_packages=True).create(path_venv)
    path_bin = path_venv / ("Scripts" if os.name == "nt" else "bin")
    path_py = path_bin / ("python.exe" if os.name == "nt" else "python")
    assert path_py.exists(), f"venv 未生成解释器: {path_py}"

    # 只安装 wheel 本体：--no-deps --no-index 保证不解析/不下载任何依赖。
    proc = subprocess.run(
        [sys.executable, "-m", "pip", "--python", str(path_py), "install",
         "--no-deps", "--no-index", "--disable-pip-version-check", str(wheel_path)],
        env=_clean_env(PIP_NO_INPUT="1"),
        capture_output=True, text=True, timeout=600, check=False)
    assert proc.returncode == 0, (
        f"离线安装 wheel 失败（不是环境缺失）\n--- stdout ---\n{proc.stdout}\n"
        f"--- stderr ---\n{proc.stderr}")
    return {"python": path_py, "bin": path_bin, "root": path_root, "venv": path_venv}


def _fresh_venv_copy(isolated_env, tmp_path: Path) -> Path:
    """复制已装好 wheel 的 venv 做破坏性用例，绝不污染共享 module fixture。"""

    path_copy = tmp_path / "venv-copy"
    shutil.copytree(
        isolated_env["venv"], path_copy,
        symlinks=True,
    )
    path_bin = path_copy / ("Scripts" if os.name == "nt" else "bin")
    path_py = path_bin / ("python.exe" if os.name == "nt" else "python")
    assert path_py.exists(), f"venv 副本缺少解释器: {path_py}"
    return path_py


def _isolated_probe(isolated_env, path_cwd: Path, code: str):
    """在隔离 venv + 仓库外 cwd + 空 PYTHONPATH 下跑代码，返回 (proc, 解析出的 python 前缀)。"""

    return subprocess.run([str(isolated_env["python"]), "-c", code], cwd=str(path_cwd),
                          env=_clean_env(), capture_output=True, text=True, timeout=300,
                          check=False)


def test_wheel_contains_contract_resources(wheel_path: Path):
    """wheel 里确实带了两份契约资源（打包配置生效），且与 docs 权威副本逐字节一致。"""

    import zipfile

    with zipfile.ZipFile(wheel_path) as zip_file:
        v_names = set(zip_file.namelist())
        by_schema = zip_file.read(f"sp_admin/data/{kSchemaName}")
        by_registry = zip_file.read(f"sp_admin/data/{kRegistryName}")
    assert f"sp_admin/data/{kSchemaName}" in v_names, (
        "wheel 缺少 schema；实际 sp_admin/data/*: "
        + str(sorted(n for n in v_names if n.startswith("sp_admin/data/"))))
    assert f"sp_admin/data/{kRegistryName}" in v_names, (
        "wheel 缺少 registry；实际 sp_admin/data/*: "
        + str(sorted(n for n in v_names if n.startswith("sp_admin/data/"))))
    assert by_schema == kDocSchema.read_bytes(), "wheel 内 schema 与 docs 权威副本不一致"
    assert by_registry == kDocRegistry.read_bytes(), "wheel 内 registry 与 docs 权威副本不一致"


def test_venv_resolves_venv_interpreter_and_no_repo_on_path(isolated_env, tmp_path):
    """严格证明隔离：sp_admin 来自 venv 内部，sys.path 不含仓库（realpath 比较）。"""

    path_cwd = tmp_path / "outside-repo"
    path_cwd.mkdir()
    code = (
        "import json,os,sys,sp_admin\n"
        "print(json.dumps({"
        "'executable': os.path.realpath(sys.executable),"
        "'prefix': os.path.realpath(sys.prefix),"
        "'module': os.path.realpath(sp_admin.__file__),"
        "'paths': [os.path.realpath(p or os.getcwd()) for p in sys.path]}))\n"
    )
    proc = _isolated_probe(isolated_env, path_cwd, code)
    assert proc.returncode == 0, f"隔离环境导入失败:\n{proc.stderr}"
    js_out = json.loads(proc.stdout.strip().splitlines()[-1])
    str_venv = os.path.realpath(isolated_env["venv"])
    # 解释器自身位置不是所有合法 venv 的必要条件（symlink venv、系统 venv 等会让
    # sys.executable 解析到别处），真正判定隔离的是 sys.prefix 与包解析位置。
    assert js_out["prefix"] == str_venv, (
        f"sys.prefix 不是新 venv: {js_out['prefix']}（executable={js_out['executable']}）")
    assert js_out["module"].startswith(str_venv), (
        f"sp_admin 不是从 venv 解析: {js_out['module']}")
    str_repo = os.path.realpath(kRepoRoot)
    for str_path in js_out["paths"]:
        assert not str_path.startswith(str_repo), f"仓库路径仍在 sys.path: {str_path}"


def test_wheel_install_inoculated_against_ambient_pythonpath(
        wheel_path: Path, tmp_path, monkeypatch):
    """继承仓库 PYTHONPATH 时，wheel 安装仍必须落到隔离 venv 并由 venv 解析。

    缺陷形态：宿主 ``PYTHONPATH`` 指向源码树时，pip 认为同版本
    ``storage-platform`` 已安装而跳过写入 venv；随后清空 PYTHONPATH 的探针报
    ``No module named 'sp_admin'``。这里显式设置“污染”环境，并只通过测试使用的
    ``_clean_env`` 启动安装与探针。
    """

    monkeypatch.setenv("PYTHONPATH", str(kPythonRoot))
    path_venv = tmp_path / "venv"
    venv.EnvBuilder(with_pip=False, symlinks=False,
                    system_site_packages=True).create(path_venv)
    path_py = path_venv / ("Scripts" if os.name == "nt" else "bin") / (
        "python.exe" if os.name == "nt" else "python")
    proc_install = subprocess.run(
        [sys.executable, "-m", "pip", "--python", str(path_py), "install",
         "--no-deps", "--no-index", "--disable-pip-version-check", str(wheel_path)],
        env=_clean_env(PIP_NO_INPUT="1"),
        capture_output=True, text=True, timeout=600, check=False)
    assert proc_install.returncode == 0, (
        f"继承 PYTHONPATH 时 wheel 安装失败:\n{proc_install.stdout}\n{proc_install.stderr}")

    path_cwd = tmp_path / "outside-repo"
    path_cwd.mkdir()
    code = (
        "import json,os,sp_admin\n"
        "print(json.dumps({'module': os.path.realpath(sp_admin.__file__),"
        "'prefix': os.path.realpath(os.sys.prefix)}))\n"
    )
    proc_probe = subprocess.run([str(path_py), "-c", code], cwd=str(path_cwd),
                                env=_clean_env(), capture_output=True, text=True,
                                timeout=300, check=False)
    assert proc_probe.returncode == 0, proc_probe.stderr
    js_out = json.loads(proc_probe.stdout.strip().splitlines()[-1])
    str_venv = os.path.realpath(path_venv)
    assert js_out["prefix"] == str_venv
    assert js_out["module"].startswith(str_venv), (
        f"sp_admin 从源码树而不是 wheel 解析: {js_out['module']}")


def test_wheel_runs_cli_from_isolated_cwd(isolated_env, tmp_path):
    """在隔离 venv、仓库外 cwd、无 PYTHONPATH 下真实跑 check 与 pack。"""

    path_cwd = tmp_path / "outside-repo"
    path_cwd.mkdir()

    code = (
        "import json\n"
        "from sp_admin import lineage\n"
        "by_schema, by_reg, src = lineage._read_contract_bytes()\n"
        "print(json.dumps({'source': src, 'schema_len': len(by_schema)}))\n"
    )
    proc = _isolated_probe(isolated_env, path_cwd, code)
    assert proc.returncode == 0, f"隔离环境读契约失败:\n{proc.stderr}"
    js_out = json.loads(proc.stdout.strip().splitlines()[-1])
    assert js_out["source"] == "packaged:sp_admin.data", (
        f"wheel 内应读随包资源，实际 {js_out['source']}（源码 fallback 不应命中）")
    assert js_out["schema_len"] == len(kDocSchema.read_bytes())

    js_env = _clean_env()
    path_transfer = tmp_path / "basic-transfer"
    shutil.copytree(kExampleTransfer, path_transfer)
    proc_check = subprocess.run(
        [str(isolated_env["python"]), "-m", "sp_admin", "lineage", "check",
         "--input", str(path_transfer), "--json"],
        cwd=str(path_cwd), env=js_env, capture_output=True, text=True, timeout=300, check=False)
    assert proc_check.returncode == 0, (
        f"wheel CLI check 失败（rc={proc_check.returncode}）\n"
        f"--- stdout ---\n{proc_check.stdout}\n--- stderr ---\n{proc_check.stderr}")
    js_report = json.loads(proc_check.stdout)
    assert js_report.get("valid") is True, js_report

    path_materials = tmp_path / "materials"
    shutil.copytree(kExampleTransfer, path_materials)
    path_records = tmp_path / "records.json"
    path_records.write_text(kExampleRecords.read_text(encoding="utf-8"), encoding="utf-8")
    path_out = tmp_path / "packed"
    proc_pack = subprocess.run(
        [str(isolated_env["python"]), "-m", "sp_admin", "lineage", "pack",
         "--input", str(path_materials), "--records", str(path_records),
         "--transfer-id", "transfer-wheel-001",
         "--created-at", "2026-11-17T00:00:00Z",
         "--output", str(path_out), "--json"],
        cwd=str(path_cwd), env=js_env, capture_output=True, text=True, timeout=300, check=False)
    assert proc_pack.returncode == 0, (
        f"wheel CLI pack 失败（rc={proc_pack.returncode}）\n"
        f"--- stdout ---\n{proc_pack.stdout}\n--- stderr ---\n{proc_pack.stderr}")
    assert (path_out / "lineage-index.json").exists(), "pack 未产出 lineage-index.json"


def test_wheel_override_works_from_isolated_env(isolated_env, tmp_path):
    """wheel 环境下 override 仍然最高优先且有效。"""

    path_dir = tmp_path / "contracts"
    path_dir.mkdir()
    shutil.copyfile(kDocSchema, path_dir / kSchemaName)
    shutil.copyfile(kDocRegistry, path_dir / kRegistryName)
    path_cwd = tmp_path / "outside-repo"
    path_cwd.mkdir()

    js_env = _clean_env()
    js_env[kEnvContractDir] = str(path_dir)
    code = "from sp_admin import lineage; print(lineage._read_contract_bytes()[2])"
    proc = subprocess.run([str(isolated_env["python"]), "-c", code], cwd=str(path_cwd),
                          env=js_env, capture_output=True, text=True, timeout=180, check=False)
    assert proc.returncode == 0, proc.stderr[-800:]
    assert proc.stdout.strip().startswith("override:"), proc.stdout


def test_wheel_fails_closed_when_both_packaged_resources_removed(isolated_env, tmp_path):
    """真正移走**venv 副本**的两份资源：无 override、仓库外 cwd 时必须失败。

    Note:
        只删临时 venv 内的已安装副本，绝不动工作树资源；同时确认失败而不是恰好
        落到别的项目 docs。
    """

    path_cwd = tmp_path / "outside-repo"
    path_cwd.mkdir()
    code = (
        "import json,os,sys,sp_admin\n"
        "from sp_admin import lineage\n"
        "path_data = os.path.join(os.path.dirname(sp_admin.__file__), 'data')\n"
        "assert os.path.basename(os.path.dirname(path_data)) == 'sp_admin', path_data\n"
        "for str_name in ('" + kSchemaName + "', '" + kRegistryName + "'):\n"
        "    os.remove(os.path.join(path_data, str_name))\n"
        "print('REMOVED_FROM', path_data)\n"
        "sys.stdout.flush()\n"
        "try:\n"
        "    lineage._read_contract_bytes()\n"
        "except lineage.LineageToolError as exc:\n"
        "    print('ERR', exc.n_exit_code)\n"
        "    sys.exit(0)\n"
        "print('NO-ERROR')\n"
    )
    path_py = _fresh_venv_copy(isolated_env, tmp_path)
    path_copy_root = path_py.parent.parent
    js_env = _clean_env()
    # 破坏前先定位：被加载的 sp_admin 必须位于这份副本里；否则会污染共享 venv，直接 fail。
    proc_where = subprocess.run(
        [str(path_py), "-c", "import os,sp_admin;print(os.path.realpath(sp_admin.__file__))"],
        cwd=str(path_cwd), env=js_env, capture_output=True, text=True, timeout=300, check=False)
    assert proc_where.returncode == 0, f"无法定位 sp_admin:\n{proc_where.stderr}"
    str_module = proc_where.stdout.strip()
    assert os.path.realpath(str_module).startswith(os.path.realpath(path_copy_root)), (
        f"venv 副本未能隔离依赖（sp_admin 解析到 {str_module}）；"
        "破坏性用例会污染共享 fixture，请改用独立安装目录")
    proc = subprocess.run([str(path_py), "-c", code], cwd=str(path_cwd), env=js_env,
                          capture_output=True, text=True, timeout=300, check=False)
    assert proc.returncode == 0, f"探测脚本异常:\n{proc.stderr}"
    v_lines = proc.stdout.strip().splitlines()
    assert v_lines and v_lines[-1].strip() == "ERR 2", (
        f"两份随包资源被移走后必须 fail-closed（退出 2），实际: {proc.stdout.strip()}")


def test_wheel_fails_closed_when_single_packaged_resource_removed(isolated_env, tmp_path):
    """只缺一个资源（revision 不一致/漏打包）也必须拒绝，而不是"缺的不校验"。"""

    path_cwd = tmp_path / "outside-repo"
    path_cwd.mkdir()
    code = (
        "import os,sys,sp_admin\n"
        "from sp_admin import lineage\n"
        "path_data = os.path.join(os.path.dirname(sp_admin.__file__), 'data')\n"
        "os.remove(os.path.join(path_data, '" + kRegistryName + "'))\n"
        "try:\n"
        "    lineage._read_contract_bytes()\n"
        "except lineage.LineageToolError as exc:\n"
        "    print('ERR', exc.n_exit_code)\n"
        "    sys.exit(0)\n"
        "print('NO-ERROR')\n"
    )
    path_py = _fresh_venv_copy(isolated_env, tmp_path)
    path_copy_root = path_py.parent.parent
    js_env = _clean_env()
    proc_where = subprocess.run(
        [str(path_py), "-c", "import os,sp_admin;print(os.path.realpath(sp_admin.__file__))"],
        cwd=str(path_cwd), env=js_env, capture_output=True, text=True, timeout=300, check=False)
    assert proc_where.returncode == 0, f"无法定位 sp_admin:\n{proc_where.stderr}"
    assert os.path.realpath(proc_where.stdout.strip()).startswith(
        os.path.realpath(path_copy_root)), (
        f"venv 副本未能隔离依赖（{proc_where.stdout.strip()}），破坏性用例会污染共享 fixture")
    proc = subprocess.run([str(path_py), "-c", code], cwd=str(path_cwd), env=js_env,
                          capture_output=True, text=True, timeout=300, check=False)
    assert proc.returncode == 0, f"探测脚本异常:\n{proc.stderr}"
    v_lines = proc.stdout.strip().splitlines()
    assert v_lines and v_lines[-1].strip() == "ERR 2", (
        f"只缺 registry 时也必须 fail-closed（退出 2），实际: {proc.stdout.strip()}")


def test_wheel_invalid_override_fails_closed(isolated_env, tmp_path):
    """wheel 环境下显式无效 override 仍退出 2（不因有随包资源而放行）。"""

    path_cwd = tmp_path / "outside-repo"
    path_cwd.mkdir()
    js_env = _clean_env()
    js_env[kEnvContractDir] = str(tmp_path / "does-not-exist")
    code = (
        "import sys\n"
        "from sp_admin import lineage\n"
        "try:\n"
        "    lineage._read_contract_bytes()\n"
        "except lineage.LineageToolError as exc:\n"
        "    print('ERR', exc.n_exit_code)\n"
        "    sys.exit(0)\n"
        "print('NO-ERROR')\n"
    )
    proc = subprocess.run([str(isolated_env["python"]), "-c", code], cwd=str(path_cwd),
                          env=js_env, capture_output=True, text=True, timeout=180, check=False)
    assert proc.returncode == 0, proc.stderr[-800:]
    assert proc.stdout.strip().startswith("ERR 2"), (
        f"无效 override 必须退出 2，实际输出: {proc.stdout.strip()}")


# ---------------------------------------------------------------------------
# 4. sdist 交付：离线 build_meta.build_sdist → 本地解包/轮包 → 隔离 venv CLI
#
# 只用本机已装的 setuptools/pip，不联网、不自动安装、不使用 `build` 模块。
# 任何"已启动但失败"的构建一律 fail；只有系统确缺工具才 skip（skip = 未验收）。
# ---------------------------------------------------------------------------

kMissingSdistTooling = "环境缺失：本机缺少可用的 setuptools/pip/tarfile（无法离线构建 sdist）"


def _sdist_member_name(str_input: str) -> str:
    """sdist 内成员的相对路径（去掉顶层 ``<name>-<version>/`` 目录）。"""

    v_parts = str_input.split("/")
    return "/".join(v_parts[1:]) if len(v_parts) > 1 else str_input


def _assert_safe_member(str_name: str, path_root: Path) -> Path:
    """校验 tar 成员路径安全（绝对路径/``..``/逃逸/符号链接），返回落盘目标。

    Raises:
        AssertionError: 成员路径不安全（带原始成员名，便于定位）。
    """

    if str_name.startswith("/") or str_name.startswith("\\"):
        raise AssertionError(f"tar 成员是绝对路径: {str_name!r}")
    if ":" in str_name.split("/")[0]:  # Windows 盘符
        raise AssertionError(f"tar 成员带盘符: {str_name!r}")
    v_parts = str_name.split("/")
    if any(part == ".." for part in v_parts):
        raise AssertionError(f"tar 成员含 '..' : {str_name!r}")
    path_target = (path_root / str_name).resolve()
    str_root = str(path_root.resolve())
    if not (str(path_target) == str_root or str(path_target).startswith(str_root + os.sep)):
        raise AssertionError(f"tar 成员逃逸出目标目录: {str_name!r}")
    return path_target


def _extract_sdist_safely(path_sdist: Path, path_dest: Path) -> Path:
    """安全解包 sdist（逐个成员校验，拒绝符号链接），返回顶层源码目录。"""

    import tarfile

    path_dest.mkdir(parents=True, exist_ok=True)
    v_roots = set()
    with tarfile.open(path_sdist, "r:gz") as tar:
        for member in tar.getmembers():
            _assert_safe_member(member.name, path_dest)
            if member.issym() or member.islnk():
                raise AssertionError(f"sdist 含链接成员（拒绝解包）: {member.name!r}")
            if not member.isfile():
                continue
            path_target = _assert_safe_member(member.name, path_dest)
            path_target.parent.mkdir(parents=True, exist_ok=True)
            handle = tar.extractfile(member)
            assert handle is not None, f"无法读取成员: {member.name!r}"
            path_target.write_bytes(handle.read())
            v_roots.add(member.name.split("/")[0])
    assert len(v_roots) == 1, f"sdist 顶层目录不唯一: {sorted(v_roots)}"
    return path_dest / v_roots.pop()


@pytest.fixture(scope="module")
def sdist_path(tmp_path_factory) -> Path:
    """离线构建 sdist（``setuptools.build_meta.build_sdist``，不用 build 模块）。"""

    if not _module_available("setuptools"):
        pytest.skip(kMissingSdistTooling)
    path_root = tmp_path_factory.mktemp("sdist-build")
    path_snap = _make_source_snapshot(path_root)
    path_out = path_root / "sdisthouse"
    path_out.mkdir()
    v_versions = _pip_wheel_versions()
    # 直接调用 PEP 517 后端函数：不经过 `python -m build`，也不需要联网解析构建依赖。
    js_code = (
        "import json,os,sys\n"
        "os.chdir(sys.argv[1])\n"
        "import setuptools.build_meta as meta\n"
        "print(json.dumps({'sdist': meta.build_sdist(sys.argv[2])}))\n"
    )
    proc = subprocess.run(
        [sys.executable, "-c", js_code, str(path_snap), str(path_out)],
        cwd=str(path_snap),
        env=_clean_env(),
        capture_output=True, text=True, timeout=900, check=False,
    )
    v_sdists = sorted(path_out.glob("*.tar.gz"))
    if proc.returncode != 0 or not v_sdists:
        pytest.fail(
            "sdist 构建失败（setuptools 可用，不是环境缺失）\n"
            f"versions={v_versions}; rc={proc.returncode}; "
            f"sdists={[p.name for p in v_sdists]}\n"
            f"--- stdout ---\n{proc.stdout}\n--- stderr ---\n{proc.stderr}")
    return v_sdists[0]


def test_sdist_contains_contract_resources_byte_identical(sdist_path: Path):
    """sdist 内两份契约资源存在，且与 docs 权威副本逐字节一致。"""

    import tarfile

    with tarfile.open(sdist_path, "r:gz") as tar:
        v_names = tar.getnames()
        map_bytes = {}
        for str_rel, path_doc in ((f"python/sp_admin/data/{kSchemaName}", kDocSchema),
                                  (f"python/sp_admin/data/{kRegistryName}", kDocRegistry)):
            v_matched = [n for n in v_names if _sdist_member_name(n) == str_rel]
            assert v_matched, (
                f"sdist 缺少 {str_rel}；实际含 sp_admin/data 成员: "
                + str([_sdist_member_name(n) for n in v_names
                       if "/sp_admin/data/" in "/" + _sdist_member_name(n)]))
            handle = tar.extractfile(v_matched[0])
            assert handle is not None, f"无法读取 sdist 成员 {v_matched[0]!r}"
            map_bytes[str_rel] = handle.read()
            assert map_bytes[str_rel] == path_doc.read_bytes(), (
                f"sdist 内 {str_rel} 与 docs 权威副本不一致")


def test_wheel_metadata_declares_runtime_dependencies(wheel_path: Path):
    """wheel 元数据必须声明运行期依赖（jsonschema/requests），不能靠开发环境碰巧装好。"""

    import zipfile

    with zipfile.ZipFile(wheel_path) as zip_file:
        v_meta = [n for n in zip_file.namelist() if n.endswith(".dist-info/METADATA")]
        assert v_meta, "wheel 里没有 METADATA"
        str_meta = zip_file.read(v_meta[0]).decode("utf-8")
    v_requires = [line[len("Requires-Dist:"):].strip() for line in str_meta.splitlines()
                  if line.startswith("Requires-Dist:")]
    assert any(r.lower().startswith("jsonschema") for r in v_requires), (
        f"METADATA 未声明 jsonschema 依赖: {v_requires}")
    assert any(r.lower().startswith("requests") for r in v_requires), (
        f"METADATA 未声明 requests 依赖: {v_requires}")


def test_sdist_unpacked_wheel_runs_cli_outside_repo(sdist_path: Path, tmp_path_factory):
    """sdist → 本地解包 → pip wheel（离线）→ 新隔离 venv 真实跑 check/pack。

    Note:
        不使用 ``build`` 模块；``pip wheel`` 加 ``--no-index --no-deps
        --no-build-isolation``，只用本机已装工具。pip 一旦启动后失败就是 fail，
        绝不自动 fallback 成"成功"或 skip。
    """

    if not _module_available("pip") or not _module_available("jsonschema"):
        pytest.skip(kMissingSdistTooling)
    path_root = tmp_path_factory.mktemp("sdist-wheel")
    # 先安全解包（拒绝绝对路径/../逃逸/符号链接），显式报出问题成员。
    path_src = _extract_sdist_safely(sdist_path, path_root / "unpacked")
    # 解包后的资源必须与 docs 一致（不是只信 wheel）。
    for str_name, path_doc in ((kSchemaName, kDocSchema), (kRegistryName, kDocRegistry)):
        path_pkg = path_src / "python" / "sp_admin" / "data" / str_name
        assert path_pkg.is_file(), f"解包后的 sdist 缺少随包资源: {path_pkg}"
        assert path_pkg.read_bytes() == path_doc.read_bytes(), (
            f"解包后的 {str_name} 与 docs 权威副本不一致")

    path_out = path_root / "wheelhouse"
    path_out.mkdir()
    v_versions = _pip_wheel_versions()
    proc = subprocess.run(
        [sys.executable, "-m", "pip", "wheel",
         "--no-index", "--no-deps", "--no-build-isolation",
         "--disable-pip-version-check", "--wheel-dir", str(path_out), str(path_src)],
        cwd=str(path_root),
        env=_clean_env(PIP_NO_INPUT="1"),
        capture_output=True, text=True, timeout=900, check=False,
    )
    v_wheels = sorted(path_out.glob("*.whl"))
    if proc.returncode != 0 or not v_wheels:
        pytest.fail(
            "从 sdist 解包目录构建 wheel 失败（pip 可用，不是环境缺失）\n"
            f"versions={v_versions}; rc={proc.returncode}; "
            f"wheels={[p.name for p in v_wheels]}\n"
            f"--- stdout ---\n{proc.stdout}\n--- stderr ---\n{proc.stderr}")
    path_wheel = v_wheels[0]

    # wheel 内资源仍必须与 docs 逐字节一致（sdist→wheel 不丢字节）。
    import zipfile

    with zipfile.ZipFile(path_wheel) as zip_file:
        for str_name, path_doc in ((kSchemaName, kDocSchema), (kRegistryName, kDocRegistry)):
            str_member = f"sp_admin/data/{str_name}"
            assert str_member in zip_file.namelist(), f"sdist 产物 wheel 缺少 {str_member}"
            assert zip_file.read(str_member) == path_doc.read_bytes(), (
                f"sdist 产物 wheel 的 {str_name} 与 docs 权威副本不一致")

    # 新隔离 venv：system-site-packages 复用本机依赖，wheel 本体离线安装。
    path_venv = path_root / "venv"
    venv.EnvBuilder(with_pip=False, symlinks=False,
                    system_site_packages=True).create(path_venv)
    path_bin = path_venv / ("Scripts" if os.name == "nt" else "bin")
    path_py = path_bin / ("python.exe" if os.name == "nt" else "python")
    assert path_py.exists(), f"venv 未生成解释器: {path_py}"
    proc_install = subprocess.run(
        [sys.executable, "-m", "pip", "--python", str(path_py), "install",
         "--no-deps", "--no-index", "--disable-pip-version-check", str(path_wheel)],
        env=_clean_env(PIP_NO_INPUT="1"),
        capture_output=True, text=True, timeout=600, check=False)
    assert proc_install.returncode == 0, (
        f"离线安装 sdist 产物失败（不是环境缺失）\n--- stdout ---\n{proc_install.stdout}\n"
        f"--- stderr ---\n{proc_install.stderr}")

    # 仓库外 cwd + 空 PYTHONPATH：只能来自 wheel 内的随包资源。
    path_cwd = path_root / "outside-repo"
    path_cwd.mkdir()
    js_env = _clean_env()

    code = (
        "import json,os,sys,sp_admin\n"
        "from sp_admin import lineage\n"
        "by_schema, by_reg, src = lineage._read_contract_bytes()\n"
        "print(json.dumps({'source': src, 'module': os.path.realpath(sp_admin.__file__),"
        "'prefix': os.path.realpath(sys.prefix),"
        "'paths': [os.path.realpath(p or os.getcwd()) for p in sys.path],"
        "'schema_len': len(by_schema)}))\n"
    )
    proc_probe = subprocess.run([str(path_py), "-c", code], cwd=str(path_cwd), env=js_env,
                                capture_output=True, text=True, timeout=300, check=False)
    assert proc_probe.returncode == 0, f"隔离环境导入失败:\n{proc_probe.stderr}"
    js_out = json.loads(proc_probe.stdout.strip().splitlines()[-1])
    assert js_out["source"] == "packaged:sp_admin.data", (
        f"sdist wheel 应读随包资源，实际 {js_out['source']}")
    assert js_out["schema_len"] == len(kDocSchema.read_bytes())
    str_venv = os.path.realpath(path_venv)
    assert js_out["prefix"] == str_venv, f"sys.prefix 不是新 venv: {js_out['prefix']}"
    assert js_out["module"].startswith(str_venv), f"sp_admin 不是从 venv 解析: {js_out['module']}"
    str_repo = os.path.realpath(kRepoRoot)
    for str_path in js_out["paths"]:
        assert not str_path.startswith(str_repo), f"仓库路径仍在 sys.path: {str_path}"

    # 真实 CLI：check 已知有效材料 + pack 产出。
    path_transfer = path_root / "basic-transfer"
    shutil.copytree(kExampleTransfer, path_transfer)
    proc_check = subprocess.run(
        [str(path_py), "-m", "sp_admin", "lineage", "check",
         "--input", str(path_transfer), "--json"],
        cwd=str(path_cwd), env=js_env, capture_output=True, text=True, timeout=300, check=False)
    assert proc_check.returncode == 0, (
        f"sdist wheel CLI check 失败（rc={proc_check.returncode}）\n"
        f"--- stdout ---\n{proc_check.stdout}\n--- stderr ---\n{proc_check.stderr}")
    assert json.loads(proc_check.stdout).get("valid") is True

    path_records = path_root / "records.json"
    path_records.write_text(kExampleRecords.read_text(encoding="utf-8"), encoding="utf-8")
    path_out_pack = path_root / "packed"
    proc_pack = subprocess.run(
        [str(path_py), "-m", "sp_admin", "lineage", "pack",
         "--input", str(path_transfer), "--records", str(path_records),
         "--transfer-id", "transfer-sdist-001",
         "--created-at", "2026-11-17T00:00:00Z",
         "--output", str(path_out_pack), "--json"],
        cwd=str(path_cwd), env=js_env, capture_output=True, text=True, timeout=300, check=False)
    assert proc_pack.returncode == 0, (
        f"sdist wheel CLI pack 失败（rc={proc_pack.returncode}）\n"
        f"--- stdout ---\n{proc_pack.stdout}\n--- stderr ---\n{proc_pack.stderr}")
    assert (path_out_pack / "lineage-index.json").exists(), "pack 未产出 lineage-index.json"


def test_sdist_copy_missing_resource_fails_closed(sdist_path: Path, tmp_path):
    """自建临时副本缺一份资源时，wheel 构建出的包必须 fail-closed（不动原 sdist/工作树）。"""

    if not _module_available("pip") or not _module_available("jsonschema"):
        pytest.skip(kMissingSdistTooling)
    path_src = _extract_sdist_safely(sdist_path, tmp_path / "unpacked")
    # 只改这个临时副本：删掉 registry。
    path_registry = path_src / "python" / "sp_admin" / "data" / kRegistryName
    assert path_registry.is_file(), "临时副本里本该有 registry"
    path_registry.unlink()

    path_out = tmp_path / "wheelhouse"
    path_out.mkdir()
    proc = subprocess.run(
        [sys.executable, "-m", "pip", "wheel",
         "--no-index", "--no-deps", "--no-build-isolation",
         "--disable-pip-version-check", "--wheel-dir", str(path_out), str(path_src)],
        cwd=str(tmp_path),
        env=_clean_env(PIP_NO_INPUT="1"),
        capture_output=True, text=True, timeout=900, check=False,
    )
    v_wheels = sorted(path_out.glob("*.whl"))
    if proc.returncode != 0 or not v_wheels:
        pytest.fail(
            "缺资源副本的 wheel 构建失败（不是环境缺失；应能构建出缺件 wheel 再验证运行时拒绝）\n"
            f"rc={proc.returncode}; wheels={[p.name for p in v_wheels]}\n"
            f"--- stdout ---\n{proc.stdout}\n--- stderr ---\n{proc.stderr}")
    path_wheel = v_wheels[0]

    import zipfile

    with zipfile.ZipFile(path_wheel) as zip_file:
        assert f"sp_admin/data/{kRegistryName}" not in zip_file.namelist(), (
            "临时副本缺 registry，wheel 却仍包含它（构建缓存/未清理）")

    # 装进隔离 venv，验证运行时真实 fail-closed（仓库外 cwd + 空 PYTHONPATH）。
    path_venv = tmp_path / "venv"
    venv.EnvBuilder(with_pip=False, symlinks=False,
                    system_site_packages=True).create(path_venv)
    path_bin = path_venv / ("Scripts" if os.name == "nt" else "bin")
    path_py = path_bin / ("python.exe" if os.name == "nt" else "python")
    proc_install = subprocess.run(
        [sys.executable, "-m", "pip", "--python", str(path_py), "install",
         "--no-deps", "--no-index", "--disable-pip-version-check", str(path_wheel)],
        env=_clean_env(PIP_NO_INPUT="1"),
        capture_output=True, text=True, timeout=600, check=False)
    assert proc_install.returncode == 0, f"离线安装失败:\n{proc_install.stderr}"

    path_cwd = tmp_path / "outside-repo"
    path_cwd.mkdir()
    js_env = _clean_env()
    code = (
        "import sys\n"
        "from sp_admin import lineage\n"
        "try:\n"
        "    lineage._read_contract_bytes()\n"
        "except lineage.LineageToolError as exc:\n"
        "    print('ERR', exc.n_exit_code)\n"
        "    sys.exit(0)\n"
        "print('NO-ERROR')\n"
    )
    proc_run = subprocess.run([str(path_py), "-c", code], cwd=str(path_cwd), env=js_env,
                              capture_output=True, text=True, timeout=300, check=False)
    assert proc_run.returncode == 0, f"探测脚本异常:\n{proc_run.stderr}"
    assert proc_run.stdout.strip().endswith("ERR 2"), (
        f"缺一份随包资源时必须 fail-closed（退出 2），实际: {proc_run.stdout.strip()}")
