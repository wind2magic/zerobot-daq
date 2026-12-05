"""离线血缘工具：sp-admin lineage check / pack。

见 docs/data-lineage-design.md §15.1（命令、退出码与 JSON 输出）、§5.1/§5.2（交接目录与
轻量索引）、§10.2（解析器注册表与定位）、§10.3（承诺文件）、§12.1（输入上限与路径规则）、
§16（开发顺序）。契约的机器定义见
docs/contracts/lineage-v1.schema.json 与 docs/examples/lineage-v1/parser-registry.json。

- check：只读核验一个交接目录的 manifest.json、checksums.sha256 与 lineage-index.json；
  逐条核验清单承诺文件的存在性/大小/摘要、Schema、解析器注册（record_type 与
  payload_schema_version）以及每条记录 source locator 是否能选中单个业务对象。清单里
  明示未携带的 external_refs 记成 gaps（不是失败）。只解析清单列入的文件：未列入的文件
  不读内容，只作为交付问题报出。
- pack：按 pack_records 描述把明确声明的业务文件与依赖元数据以原字节复制到新目录，生成
  固定 index/manifest/checksums；不递归收集权重，未声明的材料文件不打包也不解析；符号链接
  与路径逃逸拒绝。输出目录必须不存在：先在兄弟位置建临时目录，自检通过后原子改名，失败
  只清理自己的临时目录，绝不覆盖原数据。
- 纯文件操作：不联网、不读 DB、不调训练框架、不读当前时钟（时间只来自 --created-at 或
  清单里已声明的值）。
- 退出码（§15.1）：0 = 本批格式/完整性通过（不代表训练/发布成功，也不代表外部引用齐全）；
  1 = 无效材料/缺少承诺文件/拒绝覆盖或写入失败；2 = 命令行参数或工具环境错误。

实现决定（设计文档未逐字规定，按最小惊讶原则固定，改动须同步 Schema/样例）：

1. 契约文件位置（§15.1 要求不运行时下载），优先级从高到低：
   a) SP_LINEAGE_CONTRACT_DIR：显式目录，最高优先。目录不存在/不可读/缺文件时直接按
      工具环境错误（退出 2）报错，**不**静默降级，避免"写错路径却在读别的版本"。
   b) 随包资源 sp_admin/data（importlib.resources，wheel 安装时可用）。
   c) 源码树 docs/contracts 与 docs/examples/lineage-v1：仅开发环境；发行包未装该路径
      时不会命中，因此不会掩盖 wheel 漏打包。
   relation-registry.json 不参与离线工具：关系由平台解析器在登记时生成，offline
   pack/check 不产出关系。
2. 退出码 1 的边界：材料/完整性/写入类问题（含输出目录已存在）都是 1；只有命令行参数本身
   不可用（缺参、--input 不存在、--records 读不出或不符合 pack_records、--created-at 或
   --transfer-id 非法、--output 父目录不存在）才是 2。--output 已存在属于现场前提不满足而
   不是参数笔误，且必须保证不覆盖既有数据，故记 1。
3. 索引里的重复路径、父子冲突、逃逸、保留段一律拒绝（沿用 sp_client.paths 的平台规则）；
   目录里出现未列入清单的文件按交付问题记 UNLISTED_FILE，不做启发式解析。
4. §10.3 的承诺文件（checkpoint.inventory_file、evaluation.report、
   candidate.approval.evidence、model_release.model_inventory、runtime_manifest.files_index）
   必须在本批 manifest.files 内且摘要一致；只校验字节完整性，不深挖清单内部语义（清单被改动
   后的准入判定属于平台解析器）。pack 不生成 README.txt：§15.1 只要求 index/manifest/
   checksums，多写一个未声明文件会破坏 manifest.files 的覆盖关系。
5. tool_report 自身也要符合 Schema：tool_issue.path 只填合法相对路径，逃逸/绝对路径等非法
   值放进 message，其余置 null；message 按 UTF-8 字节截断到 512 以内。
"""

from __future__ import annotations

import copy
import hashlib
import json
import math
import os
import re
import shutil
import stat
import tempfile
from datetime import datetime
from pathlib import Path
from typing import Dict, List, Optional, Tuple

from .common import AdminError

# ---------------------------------------------------------------------------
# 常量：退出码、固定文件名、上限与稳定问题码
# ---------------------------------------------------------------------------

k_exit_ok = 0
k_exit_invalid = 1
k_exit_cli = 2

k_schema_version = 1
k_manifest_name = "manifest.json"
k_index_name = "lineage-index.json"
k_checksums_name = "checksums.sha256"
# pack 自己生成的文件名；业务材料与 metadata_files 不得占用，否则会自覆盖或形成摘要循环。
v_generated_names = (k_manifest_name, k_index_name, k_checksums_name)

k_schema_file = "lineage-v1.schema.json"
k_parser_registry_file = "parser-registry.json"
k_contract_dir_env = "SP_LINEAGE_CONTRACT_DIR"
# 与 pyproject.toml 的 [project].name 一致：开发树 fallback 用它复核"是本项目仓库"。
kDistributionName = "storage-platform"

# 契约文件自身的读取上限：契约是仓库/发行包里的固定小文件，超过即视为装错。
k_max_contract_bytes = 4 * 1024 * 1024
# 契约为小文件；分块读取只为"越限立即停"——不把巨型文件整份读进内存再判断。
k_contract_read_chunk_bytes = 64 * 1024
# §12.1：UTF-8 索引 ≤ 8 MiB、单条 payload ≤ 1 MiB、单个可解析业务文件 ≤ 64 MiB、
# metadata 文件合计 ≤ 256 MiB。
k_max_index_bytes = 8 * 1024 * 1024
k_max_payload_bytes = 1024 * 1024
k_max_business_bytes = 64 * 1024 * 1024
k_max_metadata_bytes = 256 * 1024 * 1024
# JSON 安全整数上界（§9.3）：超出即拒绝，避免不同实现各自取整。
k_max_json_int = 2 ** 53 - 1

k_max_message_bytes = 512
k_max_path_bytes = 1024
k_max_business_id_bytes = 256

# 稳定问题码（tool_issue.code）。前段沿用 §11.2 冻结的 reason_code 词汇，其余是离线
# 工具自身的容器级问题；码值一旦发布不得改指别的含义。
k_code_invalid_manifest = "INVALID_MANIFEST"
k_code_invalid_index = "INVALID_INDEX"
k_code_invalid_checksums = "INVALID_CHECKSUMS"
k_code_invalid_payload = "INVALID_PAYLOAD"
k_code_unsupported_parser = "UNSUPPORTED_PARSER"
k_code_unsupported_version = "UNSUPPORTED_PAYLOAD_VERSION"
k_code_forbidden_record_type = "FORBIDDEN_RECORD_TYPE"
k_code_path_unsafe = "PATH_UNSAFE"
k_code_duplicate_path = "DUPLICATE_PATH"
k_code_duplicate_record = "DUPLICATE_RECORD"
k_code_unlisted_file = "UNLISTED_FILE"
k_code_file_missing = "FILE_MISSING"
k_code_file_unreadable = "FILE_UNREADABLE"
k_code_size_mismatch = "SIZE_MISMATCH"
k_code_hash_mismatch = "HASH_MISMATCH"
k_code_file_too_large = "FILE_TOO_LARGE"
k_code_reference_missing = "REFERENCE_MISSING"
k_code_transfer_mismatch = "TRANSFER_MISMATCH"
k_code_output_exists = "OUTPUT_EXISTS"
k_code_write_failed = "WRITE_FAILED"
k_code_external_not_carried = "EXTERNAL_REFERENCE_NOT_CARRIED"

k_manifest_definition = "transfer_manifest"
k_index_definition = "lineage_index"
k_records_definition = "pack_records"

_re_time_rfc3339 = re.compile(
    r"^\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}(?:\.\d{1,9})?(?:Z|[+-]\d{2}:\d{2})$")
_re_pointer_array_index = re.compile(r"0|[1-9][0-9]*")
_re_sha256 = re.compile(r"[0-9a-f]{64}")
# 控制字符不得出现在业务身份/引用字符串里；报告字段只保留可打印文本（§9.3）。
_re_control_char = re.compile(r"[\x00-\x1f\x7f]")

# 进程内缓存：契约只随发行包变化，重复调用不必反复读盘。
_js_schema_registry: Optional[dict] = None
_map_payload_validators: Dict[str, object] = {}
_map_parser_entries: Optional[Dict[Tuple[str, int], dict]] = None
_set_native_record_types: Optional[set] = None
_module_path_rules = None


class LineageToolError(AdminError):
    """带退出码的工具级错误（2：命令行参数或工具环境）。"""

    def __init__(self, str_message: str, n_exit_code: int = k_exit_cli) -> None:
        super().__init__(str_message)
        self.n_exit_code = n_exit_code


class _Problem(Exception):
    """内核发现的单点问题：调用方决定记成 issue 还是直接中止。"""

    def __init__(self, str_code: str, str_message: str) -> None:
        super().__init__(str_message)
        self.code = str_code
        self.message = str_message


class _SkipRecord(Exception):
    """记录依赖的源文件本身已报问题，不再从记录层重复报同一件事。"""


# ---------------------------------------------------------------------------
# 工具环境：平台路径规则与随包契约
# ---------------------------------------------------------------------------

def _path_rules():
    """取平台 SDK 的清单路径规则（与下载端同一口径，不在本模块复制一套）。

    Raises:
        LineageToolError: sp_client 不可导入（安装不完整），按工具环境错误退出 2。

    Note:
        延迟导入：sp_admin 的其余子命令不依赖 sp_client，不该因为本模块缺包而整体不可用。
    """

    global _module_path_rules
    if _module_path_rules is None:
        try:
            import sp_client.paths as module_paths
        except ImportError as exc:  # pragma: no cover - 发行包缺件时的可诊断出口
            raise LineageToolError(
                f"缺少 sp_client 路径规则模块（安装不完整）: {exc}", k_exit_cli) from exc
        _module_path_rules = module_paths
    return _module_path_rules


def _read_bounded_handle(handle, str_what: str) -> bytes:
    """从已打开的二进制流按块读，超过 k_max_contract_bytes 立即中止。

    所有契约来源（随包 Traversable、override 目录文件、源码树文件）都走这里：
    - 不先 ``stat()`` 再 `read_bytes()`：文件可在两次调用之间增长，先 stat 后全读会
      整份载入超限内容；分块读+累计判断没有这个竞态窗口。
    - 超过上限抛 ``_Problem(FILE_TOO_LARGE)``，由调用方统一转成工具错误（退出 2）。

    Raises:
        _Problem: 内容超过上限。
        OSError: 读取失败（由调用方决定语义）。
    """

    v_chunks: List[bytes] = []
    n_total = 0
    while True:
        by_chunk = handle.read(k_contract_read_chunk_bytes)
        if not by_chunk:
            break
        n_total += len(by_chunk)
        if n_total > k_max_contract_bytes:
            raise _Problem(
                k_code_file_too_large,
                f"{str_what} 超过 {k_max_contract_bytes} 字节上限")
        v_chunks.append(by_chunk)
    return b"".join(v_chunks)


def _read_bounded_path(path_file: Path, str_what: str) -> bytes:
    """按块读本地文件（override / 源码树共用），不做 stat-then-read。"""

    with path_file.open("rb") as handle:
        return _read_bounded_handle(handle, str_what)


def _contract_bytes_traversable(str_name: str) -> Optional[bytes]:
    """从随包资源读契约文件的字节；未随包/读不出时返回 None。

    Note:
        用 ``importlib.resources.files`` 的 Traversable 读字节，**不**调用
        ``as_file``——zipimport 等非本地资源在上下文结束后 Path 即失效，把这种 Path
        返给调用方会得到"时好时坏"的读取。这里直接取 bytes，生命周期只在本函数内。
    """

    try:
        from importlib.resources import files as _res_files
    except ImportError:  # pragma: no cover - Python 3.9+ 均可用
        return None
    try:
        js_resource = _res_files("sp_admin.data").joinpath(str_name)
        if not js_resource.is_file():
            return None
        # 与其它来源共用同一有界读取（含 4MiB 上限与分块中止）。
        with js_resource.open("rb") as handle:
            return _read_bounded_handle(handle, f"随包契约 {str_name}")
    except _Problem:
        raise
    except (ImportError, ModuleNotFoundError, OSError, AttributeError):
        return None


def _is_development_tree() -> bool:
    """当前 sp_admin 是否确实来自**本项目**的源码树（而不是安装后的 wheel/别的项目）。

    只认"路径像仓库 + 有 pyproject"不够：别的项目也可能恰好把包放在 ``.../python``
    并带一个 ``pyproject.toml``。因此要求可复核的项目身份同时成立：

      1. ``sp_admin`` 位于 ``<repo>/python/sp_admin``；
      2. ``<repo>/pyproject.toml`` 存在，且其 ``[project].name`` 等于本包的发行名
         ``kDistributionName``；
      3. ``<repo>/docs/contracts/<schema>`` 与
         ``<repo>/docs/examples/lineage-v1/<registry>`` 两份契约都存在。

    不满足任一条即返回 False（fail-closed，不猜）。wheel 安装的父目录是
    site-packages，必然不满足 1；这里只断言"能证明是开发树时才启用 fallback"，
    不对外部环境做绝对断言。
    """

    path_pkg = Path(__file__).resolve().parent
    try:
        path_python_root = path_pkg.parent
        path_repo = path_python_root.parent
    except (IndexError, OSError):  # pragma: no cover - 极少见的畸形安装
        return False
    if path_pkg.name != "sp_admin" or path_python_root.name != "python":
        return False
    path_pyproject = path_repo / "pyproject.toml"
    if not path_pyproject.is_file():
        return False
    try:
        str_text = path_pyproject.read_text(encoding="utf-8")
    except OSError:
        return False
    if not re.search(
            r'^\s*name\s*=\s*"' + re.escape(kDistributionName) + r'"\s*$',
            str_text, re.MULTILINE):
        return False
    if not (path_repo / "docs" / "contracts" / k_schema_file).is_file():
        return False
    return (path_repo / "docs" / "examples" / "lineage-v1" / k_parser_registry_file).is_file()


def _contract_bytes_repo() -> Optional[Tuple[bytes, bytes]]:
    """从源码树读两份契约（**仅**真实开发仓库）；任一缺失或非开发环境返回 None。"""

    if not _is_development_tree():
        return None
    path_repo = Path(__file__).resolve().parents[2]
    path_schema = path_repo / "docs" / "contracts" / k_schema_file
    path_registry = path_repo / "docs" / "examples" / "lineage-v1" / k_parser_registry_file
    try:
        by_schema = _read_bounded_path(path_schema, f"源码树契约 {path_schema.name}")
        by_registry = _read_bounded_path(path_registry, f"源码树契约 {path_registry.name}")
    except OSError:
        # 不是开发仓库/文件不存在：fallback 不适用（由调用方 fail-closed）。
        return None
    return by_schema, by_registry


def _read_contract_bytes() -> Tuple[bytes, bytes, str]:
    """按优先级读 (Schema 字节, 注册表字节, 来源标签)；不联网下载。

    优先级（§15.1：发行包不运行时下载）：
      1. ``SP_LINEAGE_CONTRACT_DIR``：**显式**指定，最高优先。目录不存在、不可读、
         或缺少必需文件时直接按工具环境错误退出 2，**不**静默降级到随包/源码树
         （否则 override 写错会表现为"看起来正常但读的是别的版本"）。
      2. 随包资源 ``sp_admin/data``（importlib.resources）。
      3. 源码树 ``docs/...``：**仅**确认运行在真实开发仓库时启用
         （``sp_admin`` 父目录是 ``<repo>/python`` 且 ``<repo>/pyproject.toml`` 存在）。
         wheel/安装环境的父目录是 site-packages，永远不命中；两份契约都读不到时
         fail-closed 退出 2，绝不猜测别的目录。

    Raises:
        LineageToolError: override 显式但无效，或三级都取不到契约（退出码 2）。
        _Problem: 打包资源超过体积上限（由调用方转成工具错误）。
    """

    str_override = os.environ.get(k_contract_dir_env, "")
    if str_override:
        path_dir = Path(str_override).expanduser()
        if not path_dir.is_dir():
            raise LineageToolError(
                f"{k_contract_dir_env} 指向的目录不存在或不是目录: {path_dir}", k_exit_cli)
        v_pairs = []
        for str_name in (k_schema_file, k_parser_registry_file):
            path_file = path_dir / str_name
            try:
                # override 指向任意目录：始终走有界分块读取，不用 stat 预判
                # （文件可能在 stat 与 read 之间增长）。
                v_pairs.append(_read_bounded_path(
                    path_file, f"{k_contract_dir_env} 的 {str_name}"))
            except _Problem as exc:
                raise LineageToolError(exc.message, k_exit_cli) from exc
            except OSError as exc:
                raise LineageToolError(
                    f"{k_contract_dir_env} 目录缺少可读的 {str_name}: {path_file}（{exc}）",
                    k_exit_cli) from exc
        return v_pairs[0], v_pairs[1], f"override:{path_dir}"

    by_schema = _contract_bytes_traversable(k_schema_file)
    by_registry = _contract_bytes_traversable(k_parser_registry_file)
    if by_schema is not None and by_registry is not None:
        return by_schema, by_registry, "packaged:sp_admin.data"

    v_repo = _contract_bytes_repo()
    if v_repo is not None:
        return v_repo[0], v_repo[1], "repo:docs"

    raise LineageToolError(
        "找不到血缘契约文件：随包资源 sp_admin/data 缺失，源码树 docs 也不存在；"
        f"可用 {k_contract_dir_env} 指向同时含 {k_schema_file} 与 {k_parser_registry_file} 的目录",
        k_exit_cli)


def _contract_files() -> Tuple[Path, Path]:
    """返回 (Schema 文件, 解析器注册表) 的**路径**；仅保留给既有诊断/测试。

    真正的读取走 `_read_contract_bytes`：随包资源可能是 zip 内非本地条目，Path 不保证
    有效，因此主路径一律读字节。这里按 `_read_contract_bytes` 的来源还原成可读路径，
    供需要"给操作者看是哪个文件"的场景使用；资源为打包态时返回随包文件路径。
    """

    str_override = os.environ.get(k_contract_dir_env, "")
    if str_override:
        path_dir = Path(str_override).expanduser()
        return path_dir / k_schema_file, path_dir / k_parser_registry_file
    path_repo = Path(__file__).resolve().parents[2]
    path_pkg = Path(__file__).resolve().parent / "data"
    path_schema = path_pkg / k_schema_file
    path_registry = path_pkg / k_parser_registry_file
    if path_schema.is_file() and path_registry.is_file():
        return path_schema, path_registry
    return (path_repo / "docs" / "contracts" / k_schema_file,
            path_repo / "docs" / "examples" / "lineage-v1" / k_parser_registry_file)


def _load_contract_bytes() -> Tuple[bytes, bytes, str]:
    """`_read_contract_bytes` 的工具级包装：任何读取期问题都收敛为退出码 2。

    契约越限（`_Problem(FILE_TOO_LARGE)`）等读取期异常可能在 `_schema_registry` /
    `_parser_lookup` 的 try 之外发生；若直接冒泡就是未捕获异常（CLI 退 1/栈回溯），
    与"工具环境错误 → 2"的约定不符。所有契约读取必须经过这里。

    Raises:
        LineageToolError: 退出码 2（override 无效、越限、缺件）。
    """

    try:
        return _read_contract_bytes()
    except LineageToolError:
        raise
    except _Problem as exc:
        raise LineageToolError(exc.message, k_exit_cli) from exc
    except OSError as exc:
        raise LineageToolError(f"读取血缘契约失败: {exc}", k_exit_cli) from exc


def _jsonschema_module():
    """延迟导入 jsonschema；缺失时按工具环境错误退出 2。"""

    try:
        import jsonschema
    except ImportError as exc:  # pragma: no cover - 开发环境已带该依赖
        raise LineageToolError(
            f"缺少 jsonschema 依赖，无法核验 Schema: {exc}", k_exit_cli) from exc
    return jsonschema


def _schema_registry() -> dict:
    """读取并缓存血缘 Schema 的 $defs 容器。"""

    global _js_schema_registry
    if _js_schema_registry is None:
        by_schema, _, str_source = _load_contract_bytes()
        try:
            js_value = _parse_contract_bytes(by_schema, f"血缘 Schema（{str_source}）",
                                             k_code_invalid_manifest)
        except _Problem as exc:
            raise LineageToolError(
                f"无法读取血缘契约（{str_source}）: {exc.message}", k_exit_cli) from exc
        if not isinstance(js_value, dict) or not isinstance(js_value.get("$defs"), dict):
            raise LineageToolError(
                f"血缘契约（{str_source}）缺少 $defs（Schema 版本不符）", k_exit_cli)
        jsonschema = _jsonschema_module()
        try:
            jsonschema.Draft202012Validator.check_schema(js_value)
        except jsonschema.exceptions.SchemaError as exc:
            raise LineageToolError(
                f"血缘契约（{str_source}）自身不是合法 Schema: {exc.message}", k_exit_cli) from exc
        _js_schema_registry = js_value
    return _js_schema_registry


def _validator(str_definition: str):
    """按 $defs 里的命名定义取（并缓存）一个 Draft 2020-12 校验器。"""

    if str_definition in _map_payload_validators:
        return _map_payload_validators[str_definition]
    js_registry = _schema_registry()
    if str_definition not in js_registry["$defs"]:
        raise LineageToolError(
            f"随包契约缺少定义 {str_definition}（Schema/注册表版本不一致）", k_exit_cli)
    jsonschema = _jsonschema_module()
    js_schema = {
        "$schema": js_registry.get("$schema", "https://json-schema.org/draft/2020-12/schema"),
        "$defs": js_registry["$defs"],
        "$ref": "#/$defs/" + str_definition,
    }
    v_validator = jsonschema.Draft202012Validator(
        js_schema, format_checker=jsonschema.FormatChecker())
    _map_payload_validators[str_definition] = v_validator
    return v_validator


def _schema_error(str_definition: str, js_value) -> Optional[str]:
    """按命名定义校验一个对象；通过返回 None，否则返回带路径的首条错误。"""

    jsonschema = _jsonschema_module()
    try:
        _validator(str_definition).validate(js_value)
    except jsonschema.exceptions.ValidationError as exc:
        str_where = "/".join(str(js_part) for js_part in exc.absolute_path) or "<root>"
        return f"{str_where}: {exc.message}"
    return None


def _parser_lookup() -> Tuple[Dict[Tuple[str, int], dict], set]:
    """读取解析器注册表，返回 ((record_type, version) -> 条目, 平台内部 record_type 集合)。

    Raises:
        LineageToolError: 注册表读不出、不符合 parser_registry，或引用了未知 payload 定义。
    """

    global _map_parser_entries, _set_native_record_types
    if _map_parser_entries is not None and _set_native_record_types is not None:
        return _map_parser_entries, _set_native_record_types
    _, by_registry, str_source = _load_contract_bytes()
    try:
        js_registry = _parse_contract_bytes(by_registry, f"解析器注册表（{str_source}）",
                                            k_code_invalid_payload)
    except _Problem as exc:
        raise LineageToolError(
            f"无法读取解析器注册表（{str_source}）: {exc.message}", k_exit_cli) from exc
    str_err = _schema_error("parser_registry", js_registry)
    if str_err:
        raise LineageToolError(
            f"随包解析器注册表不符合 parser_registry: {str_err}", k_exit_cli)
    js_definitions = _schema_registry()["$defs"]
    map_entries: Dict[Tuple[str, int], dict] = {}
    set_native: set = set()
    for js_item in js_registry["items"]:
        if js_item["payload_definition"] not in js_definitions:
            raise LineageToolError(
                f"解析器注册表引用了未知 payload 定义: {js_item['payload_definition']}",
                k_exit_cli)
        map_entries[(js_item["record_type"], js_item["payload_schema_version"])] = js_item
        if js_item["origin"] == "NATIVE":
            set_native.add(js_item["record_type"])
    _map_parser_entries = map_entries
    _set_native_record_types = set_native
    return map_entries, set_native


# ---------------------------------------------------------------------------
# 文本与 JSON 基础工具
# ---------------------------------------------------------------------------

def _clip_text(str_text: str, n_max_bytes: int = k_max_message_bytes) -> str:
    """按 UTF-8 字节上限截断文本，不截半个码点；结果保证非空。"""

    by_text = str_text.encode("utf-8", errors="replace")
    if len(by_text) <= n_max_bytes:
        return str_text
    str_cut = by_text[:n_max_bytes].decode("utf-8", errors="ignore")
    return str_cut or "…"


def _sha256_bytes(by_data: bytes) -> str:
    """字节串的 SHA-256 十六进制摘要。"""

    return hashlib.sha256(by_data).hexdigest()


def _sha256_file(path_file: Path) -> str:
    """按 1 MiB 分块计算文件 SHA-256（覆盖实际字节，不做任何规范化）。"""

    h_hash = hashlib.sha256()
    with path_file.open("rb") as h_in:
        for by_chunk in iter(lambda: h_in.read(1 << 20), b""):
            h_hash.update(by_chunk)
    return h_hash.hexdigest()


def _compact_json_bytes(js_value) -> bytes:
    """紧凑 JSON 字节（键升序、UTF-8）。

    仅用于 §12.1 的 payload 体积核算；血缘事实摘要由平台按 RFC 8785 计算，工具不参与。
    """

    return json.dumps(js_value, sort_keys=True, separators=(",", ":"),
                      ensure_ascii=False).encode("utf-8")


def _pretty_bytes(js_value) -> bytes:
    """输出键升序、两空格缩进的 UTF-8 JSON 字节（末尾带换行），保证同一输入逐字节相同。"""

    return (json.dumps(js_value, indent=2, sort_keys=True, ensure_ascii=False)
            + "\n").encode("utf-8")


def _reject_duplicate_keys(v_pairs):
    """JSON 对象重复键即视为不可信记录（与服务端 parseJsonStrict 同口径）。"""

    map_out = {}
    for str_key, js_value in v_pairs:
        if str_key in map_out:
            raise ValueError("重复键: " + str_key)
        map_out[str_key] = js_value
    return map_out


def _reject_constant(str_value: str):
    """拒绝 NaN/Infinity：它们不是合法 JSON，也不允许进入摘要。"""

    raise ValueError("非有限 JSON 数值: " + str_value)


def _check_json_values(js_value, str_what: str, str_code: str) -> None:
    """拒绝非法 Unicode、非有限浮点与超出 ±(2^53−1) 的整数（§9.3）。

    Note:
        用显式栈遍历，避免恶意深嵌套 JSON 触发 RecursionError。
    """

    v_stack: List[object] = [js_value]
    while v_stack:
        js_item = v_stack.pop()
        if isinstance(js_item, dict):
            for str_key, js_child in js_item.items():
                if not isinstance(str_key, str):
                    raise _Problem(str_code, f"{str_what} 含非字符串对象键")
                try:
                    str_key.encode("utf-8")
                except UnicodeEncodeError as exc:
                    raise _Problem(str_code, f"{str_what} 含非法 Unicode 键") from exc
                v_stack.append(js_child)
        elif isinstance(js_item, list):
            v_stack.extend(js_item)
        elif isinstance(js_item, str):
            try:
                js_item.encode("utf-8")
            except UnicodeEncodeError as exc:
                raise _Problem(str_code, f"{str_what} 含非法 Unicode 字符串") from exc
        elif isinstance(js_item, float):
            if not math.isfinite(js_item):
                raise _Problem(str_code, f"{str_what} 含非有限数值")
        elif isinstance(js_item, int) and not isinstance(js_item, bool):
            if abs(js_item) > k_max_json_int:
                raise _Problem(str_code, f"{str_what} 含超出 ±(2^53−1) 的整数")


def _parse_contract_bytes(by_data: bytes, str_what: str, str_code: str):
    """解析已读入内存的契约字节（随包资源/override 都可能不是本地文件）。

    与 `_load_json_file` 同一套上限、UTF-8 与严格 JSON 规则，只是数据源是 bytes：
    随包资源经 importlib.resources 取得时不保证有稳定的本地路径。
    """

    if len(by_data) > k_max_contract_bytes:
        raise _Problem(k_code_file_too_large,
                       f"{str_what} 为 {len(by_data)} 字节，超过 {k_max_contract_bytes} 字节上限")
    try:
        str_text = by_data.decode("utf-8")
    except UnicodeDecodeError as exc:
        raise _Problem(str_code, f"{str_what} 不是合法 UTF-8: {exc}") from exc
    return _parse_json_text(str_text, str_what, str_code)


def _parse_json_text(str_text: str, str_what: str, str_code: str):
    """严格解析 JSON 文本：唯一键、无 NaN/Infinity、值域合法。"""

    try:
        js_value = json.loads(str_text, object_pairs_hook=_reject_duplicate_keys,
                              parse_constant=_reject_constant)
    except (ValueError, RecursionError) as exc:
        raise _Problem(str_code, f"{str_what} 不是合法 JSON: {exc}") from exc
    _check_json_values(js_value, str_what, str_code)
    return js_value


def _load_json_file(path_file: Path, str_what: str, str_code: str, n_max_bytes: int):
    """读取并严格解析一个 UTF-8 JSON 文件。

    Raises:
        _Problem: 读不出（FILE_UNREADABLE）、超过体积上限（FILE_TOO_LARGE）、
            非法 UTF-8/JSON 或值域不合法（str_code）。
    """

    try:
        by_data = path_file.read_bytes()
    except OSError as exc:
        raise _Problem(k_code_file_unreadable, f"无法读取{str_what}: {exc}") from exc
    if len(by_data) > n_max_bytes:
        raise _Problem(k_code_file_too_large,
                       f"{str_what} 为 {len(by_data)} 字节，超过 {n_max_bytes} 字节上限")
    try:
        str_text = by_data.decode("utf-8")
    except UnicodeDecodeError as exc:
        raise _Problem(str_code, f"{str_what} 不是合法 UTF-8: {exc}") from exc
    return _parse_json_text(str_text, str_what, str_code)


# ---------------------------------------------------------------------------
# 路径规则与文件读取
# ---------------------------------------------------------------------------

def _path_error_text(exc: Exception) -> str:
    """取 SDK 路径错误的可读正文（SpError.__str__ 会带类名前缀，消息里不需要）。"""

    str_text = getattr(exc, "str_message", None)
    return str_text if isinstance(str_text, str) and str_text else str(exc)


def _path_problem(str_rel) -> Optional[str]:
    """按平台清单路径规则校验单个相对路径；合法返回 None，否则返回原因。"""

    module_paths = _path_rules()
    if not isinstance(str_rel, str) or str_rel == "":
        return "路径必须是非空字符串"
    try:
        module_paths.validate_manifest_path(str_rel)
    except module_paths.SpLocalPathError as exc:
        return _path_error_text(exc)
    return None


def _safe_report_path(str_rel) -> Optional[str]:
    """tool_issue.path 只填符合 Schema 的相对路径；非法值（逃逸/绝对/超长）置 null。"""

    if _path_problem(str_rel) is not None:
        return None
    if len(str_rel.encode("utf-8", errors="replace")) > k_max_path_bytes:
        return None
    return str_rel


def _safe_report_id(str_value) -> Optional[str]:
    """tool_issue.record_id 只填 1..256 字节的字符串，其余置 null。"""

    if not isinstance(str_value, str) or str_value == "":
        return None
    by_value = str_value.encode("utf-8", errors="replace")
    if len(by_value) > k_max_business_id_bytes:
        return None
    if _re_control_char.search(str_value):
        return None
    return str_value


def _resolve_input_file(path_root: Path, str_rel: str) -> Path:
    """把清单/索引里的相对路径解析到材料目录内的常规文件。

    Raises:
        _Problem: 路径非法或逃逸/中间组件是符号链接（PATH_UNSAFE）、文件不存在
            （FILE_MISSING）、不是常规文件或无法 stat（FILE_UNREADABLE）。

    Note:
        直接复用平台 SDK 的 resolve_target_path：逐段检查已存在的中间组件不能是符号链接，
        父目录真实路径必须仍在根目录内。这样清单里的链接和攻击者预置的链接都会被拒绝。
    """

    module_paths = _path_rules()
    try:
        path_file = module_paths.resolve_target_path(path_root, str_rel)
    except module_paths.SpLocalPathError as exc:
        raise _Problem(k_code_path_unsafe, _path_error_text(exc)) from exc
    except OSError as exc:
        raise _Problem(k_code_file_unreadable, f"无法解析路径 {str_rel}: {exc}") from exc
    try:
        st_info = os.stat(path_file, follow_symlinks=False)
    except FileNotFoundError as exc:
        raise _Problem(k_code_file_missing, "清单承诺的文件不存在") from exc
    except OSError as exc:
        raise _Problem(k_code_file_unreadable, f"无法 stat 文件: {exc}") from exc
    if stat.S_ISLNK(st_info.st_mode):
        raise _Problem(k_code_path_unsafe, "目标文件是符号链接，拒绝跟随")
    if not stat.S_ISREG(st_info.st_mode):
        raise _Problem(k_code_path_unsafe, "目标不是常规文件")
    return path_file


def _walk_entries(path_root: Path, js_report: dict) -> Tuple[List[str], List[str]]:
    """列出目录下全部条目的相对路径（只读目录元数据，不读文件内容）。

    Returns:
        (常规文件相对路径, 符号链接或特殊文件相对路径)，均按字节序排序。
    """

    v_files: List[str] = []
    v_links: List[str] = []
    v_stack: List[Tuple[str, Path]] = [("", path_root)]
    while v_stack:
        str_rel_dir, path_dir = v_stack.pop()
        try:
            with os.scandir(path_dir) as it_entries:
                v_children = list(it_entries)
        except OSError as exc:
            _add_issue(js_report, k_code_file_unreadable,
                       f"无法列目录: {exc}", path=str_rel_dir or None)
            continue
        for entry in v_children:
            str_rel = f"{str_rel_dir}/{entry.name}" if str_rel_dir else entry.name
            try:
                if entry.is_symlink():
                    v_links.append(str_rel)
                elif entry.is_dir(follow_symlinks=False):
                    v_stack.append((str_rel, Path(entry.path)))
                elif entry.is_file(follow_symlinks=False):
                    v_files.append(str_rel)
                else:
                    # FIFO/设备文件/悬空条目：一律当不可信条目，不打开。
                    v_links.append(str_rel)
            except OSError as exc:
                _add_issue(js_report, k_code_file_unreadable,
                           f"无法读取目录条目: {exc}", path=str_rel)
    v_files.sort(key=lambda str_item: str_item.encode("utf-8", errors="replace"))
    v_links.sort(key=lambda str_item: str_item.encode("utf-8", errors="replace"))
    return v_files, v_links


# ---------------------------------------------------------------------------
# report 构造
# ---------------------------------------------------------------------------

def _new_report(opt_transfer_id: Optional[str] = None) -> dict:
    """构造一个空的 tool_report（字段顺序与 Schema 一致）。"""

    return {
        "schema_version": k_schema_version,
        "valid": False,
        "transfer_id": opt_transfer_id if _safe_report_id(opt_transfer_id) else None,
        "files_checked": 0,
        "records_checked": 0,
        "issues": [],
        "gaps": [],
    }


def _add_issue(js_report: dict, str_code: str, str_message: str,
               path: Optional[str] = None, record_id: Optional[str] = None) -> None:
    """追加一条 tool_issue；path/record_id 只保留 Schema 允许的形态。"""

    js_report["issues"].append({
        "path": _safe_report_path(path),
        "record_id": _safe_report_id(record_id),
        "code": str_code,
        "message": _clip_text(str_message),
    })


def _add_gap(js_report: dict, str_code: str, str_message: str,
             path: Optional[str] = None, record_id: Optional[str] = None) -> None:
    """追加一条 gap（非致命缺口，不影响 valid）。"""

    js_report["gaps"].append({
        "path": _safe_report_path(path),
        "record_id": _safe_report_id(record_id),
        "code": str_code,
        "message": _clip_text(str_message),
    })


def _check_paths(v_paths: List[str], js_report: dict, str_where: str) -> bool:
    """逐条 + 集合级核验一组相对路径；返回是否全部合法。

    Note:
        集合级检查拦截父子文件冲突（同一路径既是文件又是目录前缀）与保留段；重复路径单独
        报 DUPLICATE_PATH，便于和"路径本身非法"区分。
    """

    b_ok = True
    set_seen: set = set()
    for str_rel in v_paths:
        str_problem = _path_problem(str_rel)
        if str_problem is not None:
            _add_issue(js_report, k_code_path_unsafe,
                       f"{str_where} 路径不合法（{_clip_text(str_rel, 80)!r}）: {str_problem}")
            b_ok = False
            continue
        if str_rel in set_seen:
            _add_issue(js_report, k_code_duplicate_path,
                       f"{str_where} 重复列出同一路径（同名覆盖会丢失其一）", path=str_rel)
            b_ok = False
        set_seen.add(str_rel)
    if not b_ok:
        return False
    module_paths = _path_rules()
    try:
        module_paths.check_manifest_path_set(v_paths)
    except module_paths.SpLocalPathError as exc:
        _add_issue(js_report, k_code_path_unsafe,
                   f"{str_where} 集合不合法: {_path_error_text(exc)}")
        return False
    return True


def _raw_manifest_paths(js_manifest) -> Optional[List[str]]:
    """尽力取出 manifest.files 的路径列表，供 Schema 之前先做路径安全检查。

    Returns:
        路径列表；结构还认不出来时返回 None，交给 Schema 报结构错误。

    Note:
        逃逸/绝对路径/上跳是安全边界问题，必须先报明确的 PATH_UNSAFE / DUPLICATE_PATH
        语义码，而不是笼统的“清单结构不合法”；同时保证任何非法路径都不会进入后续文件访问。
    """

    if not isinstance(js_manifest, dict):
        return None
    js_files = js_manifest.get("files")
    if not isinstance(js_files, list):
        return None
    v_paths: List[str] = []
    for js_entry in js_files:
        if not isinstance(js_entry, dict) or not isinstance(js_entry.get("path"), str):
            return None
        v_paths.append(js_entry["path"])
    return v_paths


def _verify_manifest(path_root: Path, js_report: dict) -> Tuple[Optional[dict], bool]:
    """读取并校验 manifest.json；返回 (清单对象, 是否可继续后续核验)。

    Note:
        清单是交接目录的根文件：它自身不出现在 manifest.files 里，也不由 checksums 之外
        的对象声明。结构不合法时立即停止，避免用不可信结构继续拼路径。
    """

    path_file = path_root / k_manifest_name
    try:
        st_info = os.stat(path_file, follow_symlinks=False)
    except FileNotFoundError:
        _add_issue(js_report, k_code_file_missing,
                   "交接目录缺少 manifest.json（批次根清单是必需材料）", path=k_manifest_name)
        return None, False
    except OSError as exc:
        _add_issue(js_report, k_code_file_unreadable,
                   f"无法 stat manifest.json: {exc}", path=k_manifest_name)
        return None, False
    if stat.S_ISLNK(st_info.st_mode) or not stat.S_ISREG(st_info.st_mode):
        _add_issue(js_report, k_code_path_unsafe,
                   "manifest.json 不是常规文件（拒绝符号链接/特殊文件）", path=k_manifest_name)
        return None, False
    try:
        js_manifest = _load_json_file(path_file, "manifest.json", k_code_invalid_manifest,
                                      k_max_index_bytes)
    except _Problem as exc:
        _add_issue(js_report, exc.code, exc.message, path=k_manifest_name)
        return None, False
    v_paths = _raw_manifest_paths(js_manifest)
    if v_paths is not None and not _check_paths(v_paths, js_report, "manifest.files"):
        return None, False
    str_err = _schema_error(k_manifest_definition, js_manifest)
    if str_err:
        _add_issue(js_report, k_code_invalid_manifest,
                   f"manifest.json 不符合 transfer_manifest: {str_err}", path=k_manifest_name)
        return None, False
    str_transfer_id = js_manifest["transfer_id"]
    if _safe_report_id(str_transfer_id):
        js_report["transfer_id"] = str_transfer_id
    for str_reserved in (k_manifest_name, k_checksums_name):
        if any(js_entry["path"] == str_reserved for js_entry in js_manifest["files"]):
            _add_issue(js_report, k_code_invalid_manifest,
                       f"manifest.files 不得包含 {str_reserved}（会形成摘要循环）",
                       path=str_reserved)
            return None, False
    return js_manifest, True


def _parse_checksums(str_text: str) -> Dict[str, str]:
    """解析 sha256sum 格式的校验文件；空行忽略，任意格式错误即拒绝整个文件。"""

    map_out: Dict[str, str] = {}
    for str_line in str_text.split("\n"):
        str_line = str_line.rstrip("\r")
        if str_line == "":
            continue
        if len(str_line) < 67 or str_line[64:66] != "  ":
            raise _Problem(k_code_invalid_checksums,
                           "校验行必须是 <64位小写十六进制><两个空格><相对路径>")
        str_sha = str_line[:64]
        str_rel = str_line[66:]
        if _re_sha256.fullmatch(str_sha) is None:
            raise _Problem(k_code_invalid_checksums,
                           f"校验行的摘要不是 64 位小写十六进制: {str_sha[:16]}…")
        if _path_problem(str_rel) is not None:
            raise _Problem(k_code_path_unsafe,
                           f"校验文件含非法路径: {_clip_text(str_rel, 80)!r}")
        if str_rel in map_out:
            raise _Problem(k_code_duplicate_path, f"校验文件重复列出同一路径: {str_rel}")
        map_out[str_rel] = str_sha
    return map_out


def _verify_files(path_root: Path, js_manifest: dict, js_report: dict) -> set:
    """核验 checksums 覆盖关系与每个承诺文件的大小/摘要；返回通过核验的相对路径集合。"""

    map_checksums: Dict[str, str] = {}
    b_checksums_loaded = False
    path_checksums = path_root / k_checksums_name
    try:
        st_info = os.stat(path_checksums, follow_symlinks=False)
        if stat.S_ISLNK(st_info.st_mode) or not stat.S_ISREG(st_info.st_mode):
            raise _Problem(k_code_path_unsafe,
                           "checksums.sha256 不是常规文件（拒绝符号链接/特殊文件）")
        if st_info.st_size > k_max_index_bytes:
            raise _Problem(k_code_file_too_large,
                           f"checksums.sha256 为 {st_info.st_size} 字节，超过上限")
        str_text = path_checksums.read_bytes().decode("utf-8")
        map_checksums = _parse_checksums(str_text)
        b_checksums_loaded = True
    except FileNotFoundError:
        _add_issue(js_report, k_code_file_missing,
                   "交接目录缺少 checksums.sha256（批次根校验文件是必需材料）",
                   path=k_checksums_name)
    except UnicodeDecodeError as exc:
        _add_issue(js_report, k_code_invalid_checksums,
                   f"checksums.sha256 不是合法 UTF-8: {exc}", path=k_checksums_name)
    except _Problem as exc:
        _add_issue(js_report, exc.code, exc.message, path=k_checksums_name)
    except OSError as exc:
        _add_issue(js_report, k_code_file_unreadable,
                   f"无法读取 checksums.sha256: {exc}", path=k_checksums_name)

    map_listed_sha = {js_entry["path"]: js_entry["sha256"] for js_entry in js_manifest["files"]}
    set_expected = set(map_listed_sha) | {k_manifest_name}
    if b_checksums_loaded:
        set_actual = set(map_checksums)
        if set_actual != set_expected:
            v_missing = sorted(set_expected - set_actual)
            v_extra = sorted(set_actual - set_expected)
            _add_issue(js_report, k_code_invalid_checksums,
                       f"checksums 覆盖集合与清单不一致：缺少 {v_missing[:5]}（共 {len(v_missing)} 项），"
                       f"多出 {v_extra[:5]}（共 {len(v_extra)} 项）")
        for str_rel, str_sha in map_listed_sha.items():
            if str_rel in map_checksums and map_checksums[str_rel] != str_sha:
                _add_issue(js_report, k_code_hash_mismatch,
                           "manifest.files 与 checksums.sha256 对同一路径声明了不同摘要",
                           path=str_rel)

    set_verified: set = set()
    n_declared_bytes = 0
    for js_entry in js_manifest["files"]:
        str_rel = js_entry["path"]
        n_size = js_entry["size_bytes"]
        str_sha = js_entry["sha256"]
        n_declared_bytes += n_size
        try:
            path_file = _resolve_input_file(path_root, str_rel)
            n_actual = os.stat(path_file, follow_symlinks=False).st_size
            if n_actual != n_size:
                raise _Problem(k_code_size_mismatch,
                               f"文件为 {n_actual} 字节，清单声明 {n_size} 字节")
            str_actual = _sha256_file(path_file)
            if str_actual != str_sha:
                raise _Problem(k_code_hash_mismatch,
                               f"文件摘要为 {str_actual}，清单声明 {str_sha}")
        except _Problem as exc:
            _add_issue(js_report, exc.code, exc.message, path=str_rel)
            continue
        except OSError as exc:
            _add_issue(js_report, k_code_file_unreadable,
                       f"无法读取文件: {exc}", path=str_rel)
            continue
        set_verified.add(str_rel)
        js_report["files_checked"] += 1

    # 批次根清单自身：其摘要只由 checksums 声明，没有 size 声明可比。
    if k_manifest_name in map_checksums:
        try:
            str_actual = _sha256_file(path_root / k_manifest_name)
        except OSError as exc:
            _add_issue(js_report, k_code_file_unreadable,
                       f"无法读取 manifest.json: {exc}", path=k_manifest_name)
        else:
            if str_actual != map_checksums[k_manifest_name]:
                _add_issue(js_report, k_code_hash_mismatch,
                           f"manifest.json 摘要为 {str_actual}，checksums 声明 "
                           f"{map_checksums[k_manifest_name]}", path=k_manifest_name)
            else:
                js_report["files_checked"] += 1

    if n_declared_bytes > k_max_metadata_bytes:
        _add_issue(js_report, k_code_file_too_large,
                   f"清单文件合计 {n_declared_bytes} 字节，超过 {k_max_metadata_bytes} 字节上限（§12.1）")
    return set_verified


def _resolve_pointer(js_document, str_pointer: str, str_what: str):
    """按 RFC 6901 解析 JSON Pointer（只取单个对象，不做查询表达式）。"""

    if str_pointer == "":
        return js_document
    if not str_pointer.startswith("/"):
        raise _Problem(k_code_invalid_payload, f"{str_what} 的 JSON Pointer 必须以 / 开头")
    js_current = js_document
    for str_token in str_pointer.split("/")[1:]:
        if re.search(r"~(?![01])", str_token) is not None:
            raise _Problem(k_code_invalid_payload, f"{str_what} 的 JSON Pointer 含非法转义")
        str_token = str_token.replace("~1", "/").replace("~0", "~")
        if isinstance(js_current, list):
            if _re_pointer_array_index.fullmatch(str_token) is None:
                raise _Problem(k_code_invalid_payload,
                               f"{str_what} 的 JSON Pointer 数组下标非法: {str_token!r}")
            n_index = int(str_token)
            if n_index >= len(js_current):
                raise _Problem(k_code_invalid_payload,
                               f"{str_what} 的 JSON Pointer 下标越界: {n_index}")
            js_current = js_current[n_index]
        elif isinstance(js_current, dict):
            if str_token not in js_current:
                raise _Problem(k_code_invalid_payload,
                               f"{str_what} 的 JSON Pointer 路径不存在: {str_token}")
            js_current = js_current[str_token]
        else:
            raise _Problem(k_code_invalid_payload,
                           f"{str_what} 的 JSON Pointer 穿过非容器值: {str_token}")
    return js_current


def resolve_source_payload(path_file: Path, js_locator: dict, str_what: str) -> dict:
    """按 source.locator 从未改写的源文件里选出一个完整业务对象。

    Args:
        path_file: 已通过摘要核验的源文件。
        js_locator: {"kind": "json_pointer"|"jsonl_line", "value": ...}。
        str_what: 出现在错误信息里的记录描述。

    Returns:
        定位到的业务对象（dict）。

    Raises:
        _Problem: 文件过大、非 UTF-8、JSONL 行号不存在/为空行、Pointer 非法或越界、
            选中的不是对象，或 payload 超过 1 MiB。

    Note:
        文件内容一律不改写、不修复；JSONL 行号从 1 开始且空行也占行号（§10.2）。
    """

    try:
        by_data = path_file.read_bytes()
    except OSError as exc:
        raise _Problem(k_code_file_unreadable, f"{str_what} 无法读取: {exc}") from exc
    if len(by_data) > k_max_business_bytes:
        raise _Problem(k_code_file_too_large,
                       f"{str_what} 为 {len(by_data)} 字节，超过 {k_max_business_bytes} 字节上限")
    try:
        str_text = by_data.decode("utf-8")
    except UnicodeDecodeError as exc:
        raise _Problem(k_code_invalid_payload, f"{str_what} 不是合法 UTF-8: {exc}") from exc
    str_kind = js_locator["kind"]
    if str_kind == "jsonl_line":
        n_line = js_locator["value"]
        v_lines = str_text.split("\n")
        if str_text.endswith("\n"):
            v_lines.pop()
        if n_line < 1 or n_line > len(v_lines):
            raise _Problem(k_code_invalid_payload,
                           f"{str_what} 的 JSONL 行号 {n_line} 超出实际行数 {len(v_lines)}")
        js_value = _parse_json_text(v_lines[n_line - 1],
                                    f"{str_what} 第 {n_line} 行", k_code_invalid_payload)
    else:
        js_document = _parse_json_text(str_text, str_what, k_code_invalid_payload)
        js_value = _resolve_pointer(js_document, js_locator["value"], str_what)
    if not isinstance(js_value, dict):
        raise _Problem(k_code_invalid_payload, f"{str_what} 的 locator 必须选中一个 JSON 对象")
    if len(_compact_json_bytes(js_value)) > k_max_payload_bytes:
        raise _Problem(k_code_file_too_large,
                       f"{str_what} 选中的 payload 超过 {k_max_payload_bytes} 字节上限（§12.1）")
    return js_value


# ---------------------------------------------------------------------------
# 记录核验
# ---------------------------------------------------------------------------

def _file_ref(js_ref) -> Optional[Tuple[str, str]]:
    """把 file_ref（{file, sha256}）折成 (路径, 摘要)；形态不对时返回 None。"""

    if not isinstance(js_ref, dict):
        return None
    str_file = js_ref.get("file")
    str_sha = js_ref.get("sha256")
    if not isinstance(str_file, str) or not isinstance(str_sha, str):
        return None
    return str_file, str_sha


def _dependent_refs(str_definition: str, js_payload: dict) -> List[Tuple[str, str]]:
    """§10.3 要求随批携带并核对的载荷文件引用。

    Note:
        只列注册表里冻结的这五个字段；权重/原始视频不是本模块解析对象，也不在这里递归收集。
    """

    if str_definition == "checkpoint":
        str_file = js_payload.get("inventory_file")
        str_sha = js_payload.get("inventory_sha256")
        return [(str_file, str_sha)] if isinstance(str_file, str) and isinstance(str_sha, str) else []
    if str_definition == "evaluation":
        js_ref = _file_ref(js_payload.get("report"))
        return [js_ref] if js_ref else []
    if str_definition == "candidate":
        js_approval = js_payload.get("approval") or {}
        js_ref = _file_ref(js_approval.get("evidence") if isinstance(js_approval, dict) else None)
        return [js_ref] if js_ref else []
    if str_definition == "model_release":
        js_ref = _file_ref(js_payload.get("model_inventory"))
        return [js_ref] if js_ref else []
    if str_definition == "runtime_manifest":
        js_ref = _file_ref(js_payload.get("files_index"))
        return [js_ref] if js_ref else []
    return []


def _check_one_record(path_root: Path, js_record: dict, map_parsers: Dict[Tuple[str, int], dict],
                      set_native: set, set_seen_ids: set, map_listed: dict,
                      set_verified: set) -> None:
    """核验一条 index 记录；首个问题即抛出（同一记录不重复报）。"""

    str_record_id = js_record["record_id"]
    str_record_type = js_record["record_type"]
    n_version = js_record["payload_schema_version"]
    if str_record_id in set_seen_ids:
        raise _Problem(k_code_duplicate_record,
                       f"索引内 record_id 重复（同一事实身份被声明两次）: {str_record_id}")
    set_seen_ids.add(str_record_id)
    if js_record["producer"]["component"].startswith("platform/"):
        raise _Problem(k_code_forbidden_record_type,
                       "外部索引不得使用保留前缀 platform/ 的 producer 命名空间（§9.3）")
    if str_record_type in set_native:
        raise _Problem(k_code_forbidden_record_type,
                       f"{str_record_type} 是平台内部专用 record_type，外部索引不得声明")
    js_entry = map_parsers.get((str_record_type, n_version))
    if js_entry is None:
        v_supported = sorted({n_item for (str_item, n_item) in map_parsers
                              if str_item == str_record_type})
        if v_supported:
            raise _Problem(k_code_unsupported_version,
                           f"{str_record_type} 已注册的 payload_schema_version 为 "
                           f"{v_supported}，本记录声明 {n_version}（不支持的版本保留文件、停止解析）")
        raise _Problem(k_code_unsupported_parser,
                       f"record_type 未在解析器注册表注册: {str_record_type}")

    js_source = js_record["source"]
    str_rel = js_source["path"]
    if str_rel not in map_listed:
        raise _Problem(k_code_reference_missing,
                       f"记录源文件未列入 manifest.files（未列入的文件不解析）: {str_rel}")
    if str_rel not in set_verified:
        # 文件层（缺失/摘要不符/路径非法）已经报过问题，不在记录层重复同一件事。
        raise _SkipRecord()
    if js_source["sha256"] != map_listed[str_rel]["sha256"]:
        raise _Problem(k_code_hash_mismatch,
                       f"记录声明的 source.sha256 与 manifest.files 对 {str_rel} 的声明不一致")

    path_file = _resolve_input_file(path_root, str_rel)
    js_payload = resolve_source_payload(path_file, js_source["locator"],
                                        f"记录 {str_record_id} 的源文件")
    if js_payload.get("schema_version") != n_version:
        raise _Problem(k_code_invalid_payload,
                       f"payload.schema_version={js_payload.get('schema_version')!r} 与"
                       f" payload_schema_version={n_version} 不一致（§10.2）")
    str_err = _schema_error(js_entry["payload_definition"], js_payload)
    if str_err:
        raise _Problem(k_code_invalid_payload,
                       f"payload 不符合 {js_entry['payload_definition']}: {str_err}")
    if str_record_type == "runtime_loaded" and js_payload.get("event_type") != "loaded":
        raise _Problem(k_code_invalid_payload,
                       "runtime_loaded 只接受 event_type=loaded（§10.2 的兼容名）")
    for str_file, str_sha in _dependent_refs(js_entry["payload_definition"], js_payload):
        if str_file not in map_listed:
            raise _Problem(k_code_reference_missing,
                           f"载荷引用的文件未随本批携带（必须列入 manifest.files）: {str_file}")
        if map_listed[str_file]["sha256"] != str_sha:
            raise _Problem(k_code_hash_mismatch,
                           f"载荷引用的文件摘要与清单声明不一致: {str_file}")


def _check_records(path_root: Path, js_index: dict, map_listed: dict,
                   set_verified: set, js_report: dict) -> None:
    """逐条核验索引记录，累计 records_checked（只统计整条通过核验的记录）。"""

    map_parsers, set_native = _parser_lookup()
    set_seen_ids: set = set()
    for js_record in js_index["records"]:
        try:
            _check_one_record(path_root, js_record, map_parsers, set_native,
                              set_seen_ids, map_listed, set_verified)
        except _SkipRecord:
            continue
        except _Problem as exc:
            _add_issue(js_report, exc.code, exc.message,
                       record_id=js_record.get("record_id"))
            continue
        js_report["records_checked"] += 1


def _verify_index(path_root: Path, js_manifest: dict, map_listed: dict,
                  set_verified: set, js_report: dict) -> bool:
    """读取并核验 lineage-index.json；返回索引是否被解析（未列入清单时不解析）。"""

    if k_index_name not in map_listed:
        _add_issue(js_report, k_code_invalid_index,
                   "lineage-index.json 未列入 manifest.files；按“未列入的文件不解析”规则"
                   "跳过记录核验", path=k_index_name)
        return False
    if k_index_name not in set_verified:
        # 索引文件的缺失/摘要问题已在文件层报出，内容不可信，不解析。
        return False
    try:
        js_index = _load_json_file(path_root / k_index_name, "lineage-index.json",
                                   k_code_invalid_index, k_max_index_bytes)
    except _Problem as exc:
        _add_issue(js_report, exc.code, exc.message, path=k_index_name)
        return False
    str_err = _schema_error(k_index_definition, js_index)
    if str_err:
        _add_issue(js_report, k_code_invalid_index,
                   f"lineage-index.json 不符合 lineage_index: {str_err}", path=k_index_name)
        return False
    if js_index["transfer_id"] != js_manifest["transfer_id"]:
        _add_issue(js_report, k_code_transfer_mismatch,
                   f"索引 transfer_id={js_index['transfer_id']!r} 与清单 "
                   f"{js_manifest['transfer_id']!r} 不一致", path=k_index_name)
    if js_index["created_at"] != js_manifest["created_at"]:
        _add_issue(js_report, k_code_transfer_mismatch,
                   f"索引 created_at={js_index['created_at']!r} 与清单 "
                   f"{js_manifest['created_at']!r} 不一致", path=k_index_name)
    _check_records(path_root, js_index, map_listed, set_verified, js_report)
    return True


def _verify_directory_contents(path_root: Path, set_listed: set, b_index_listed: bool,
                               js_report: dict) -> None:
    """核验交接目录的实际条目集合：未列入的文件与符号链接都是交付问题。"""

    set_expected = set(set_listed) | {k_manifest_name, k_checksums_name}
    v_files, v_links = _walk_entries(path_root, js_report)
    for str_rel in v_links:
        if str_rel in set_expected:
            # 清单列入的条目若是符号链接，文件层已按 PATH_UNSAFE 报过。
            continue
        _add_issue(js_report, k_code_path_unsafe,
                   "交接目录含符号链接或特殊文件（不跟随、不打开）", path=str_rel)
    for str_rel in v_files:
        if str_rel in set_expected:
            continue
        if str_rel == k_index_name and not b_index_listed:
            # 索引未列入清单的问题已在索引核验里报过，这里不再重复。
            continue
        _add_issue(js_report, k_code_unlisted_file,
                   "文件未列入 manifest.files，未解析（不静默处理未声明材料）", path=str_rel)


def _collect_external_gaps(js_manifest: dict, js_report: dict) -> None:
    """清单明示未携带的外部引用记成 gaps：保留身份与摘要口径，但不是失败。"""

    for js_ref in js_manifest["external_refs"]:
        str_retained = js_ref["retained_at"] or "未注明"
        _add_gap(js_report, k_code_external_not_carried,
                 f"{js_ref['purpose']}: 未随本批携带"
                 f"（digest_scope={js_ref['digest_scope']}，保留位置：{str_retained}）；"
                 f"平台未独立核验其字节")


def verify_batch(path_root: Path) -> dict:
    """校验一个交接目录并返回 tool_report。

    Args:
        path_root: 交接目录（已由调用方确认存在且是目录）。

    Returns:
        tool_report 对象；valid=issues 为空。gaps 不影响 valid。

    Raises:
        LineageToolError: 随包契约/依赖不可用（工具环境问题，退出 2）。

    Note:
        只解析清单列入的文件；未列入的文件只做条目发现，不读内容。材料级问题一律进 issues，
        本函数不抛材料异常，便于 CLI 始终输出一份完整报告。
    """

    path_root = Path(path_root)
    js_report = _new_report()
    js_manifest, b_ok = _verify_manifest(path_root, js_report)
    if not b_ok or js_manifest is None:
        return js_report
    map_listed = {js_entry["path"]: js_entry for js_entry in js_manifest["files"]}
    set_verified = _verify_files(path_root, js_manifest, js_report)
    b_index_listed = k_index_name in map_listed
    _verify_index(path_root, js_manifest, map_listed, set_verified, js_report)
    _verify_directory_contents(path_root, set(map_listed), b_index_listed, js_report)
    _collect_external_gaps(js_manifest, js_report)
    js_report["valid"] = not js_report["issues"]
    return js_report


# ---------------------------------------------------------------------------
# pack
# ---------------------------------------------------------------------------

def _is_within(path_child: Path, path_parent: Path) -> bool:
    """判断 path_child 是否等于或位于 path_parent 之内（两者须已绝对化）。"""

    try:
        path_child.relative_to(path_parent)
    except ValueError:
        return False
    return True


def _require_business_id(opt_value, str_what: str) -> str:
    """校验 1..256 字节、无控制字符的稳定身份字符串（§9.3 的 business_id）。"""

    if not isinstance(opt_value, str) or opt_value == "":
        raise LineageToolError(f"需要 {str_what}", k_exit_cli)
    by_value = opt_value.encode("utf-8", errors="replace")
    if len(by_value) > k_max_business_id_bytes:
        raise LineageToolError(
            f"{str_what} 超过 {k_max_business_id_bytes} 字节上限", k_exit_cli)
    if _re_control_char.search(opt_value):
        raise LineageToolError(f"{str_what} 含控制字符", k_exit_cli)
    return opt_value


def _require_timestamp(opt_value, str_what: str) -> str:
    """校验 RFC 3339 带时区时间戳（--created-at 是唯一的时间来源）。"""

    if not isinstance(opt_value, str) or opt_value == "":
        raise LineageToolError(f"需要 {str_what}（RFC 3339，带时区）", k_exit_cli)
    if _re_time_rfc3339.fullmatch(opt_value) is None:
        raise LineageToolError(
            f"{str_what} 不是 RFC 3339 带时区时间戳: {opt_value}", k_exit_cli)
    str_parse = opt_value[:-1] + "+00:00" if opt_value.endswith("Z") else opt_value
    try:
        datetime.fromisoformat(str_parse)
    except ValueError as exc:
        raise LineageToolError(f"{str_what} 不是合法时间戳: {exc}", k_exit_cli) from exc
    return opt_value


def _require_input_dir(opt_value, str_what: str = "--input") -> Path:
    """校验输入目录存在且可读，返回解析后的绝对路径。"""

    if not isinstance(opt_value, str) or opt_value == "":
        raise LineageToolError(f"需要 {str_what} <目录>", k_exit_cli)
    path_dir = Path(opt_value).expanduser()
    if not path_dir.is_dir():
        raise LineageToolError(f"{str_what} 不是已存在的目录: {path_dir}", k_exit_cli)
    return path_dir.resolve()


def _require_records_file(opt_value, str_what: str = "--records") -> Path:
    """校验 pack 的记录描述文件存在且是常规文件（不能是符号链接）。"""

    if not isinstance(opt_value, str) or opt_value == "":
        raise LineageToolError(f"需要 {str_what} <记录描述 JSON>", k_exit_cli)
    path_file = Path(opt_value).expanduser()
    try:
        st_info = os.stat(path_file, follow_symlinks=False)
    except OSError as exc:
        raise LineageToolError(f"{str_what} 不可读: {path_file}: {exc}", k_exit_cli) from exc
    if stat.S_ISLNK(st_info.st_mode) or not stat.S_ISREG(st_info.st_mode):
        raise LineageToolError(f"{str_what} 必须是常规文件: {path_file}", k_exit_cli)
    return path_file.resolve()


def _require_output_dir(opt_value, str_what: str = "--output") -> Path:
    """校验输出目录参数本身可用：父目录必须已存在，才能建兄弟临时目录。"""

    if not isinstance(opt_value, str) or opt_value in ("", "."):
        raise LineageToolError(f"需要 {str_what} <新目录>", k_exit_cli)
    path_out = Path(opt_value).expanduser().resolve()
    if path_out == path_out.parent:
        raise LineageToolError(f"{str_what} 不能是文件系统根目录: {path_out}", k_exit_cli)
    if not path_out.parent.is_dir():
        raise LineageToolError(
            f"{str_what} 的父目录不存在，无法创建兄弟临时目录: {path_out.parent}", k_exit_cli)
    return path_out


def _load_records_document(path_records: Path) -> dict:
    """读取操作者的 pack_records 描述文档；任何不可用都按命令行输入错误退出 2。"""

    try:
        js_value = _load_json_file(path_records, "records 描述文档", k_code_invalid_payload,
                                   k_max_index_bytes)
    except _Problem as exc:
        raise LineageToolError(f"records 描述文档不可用: {exc.message}", k_exit_cli) from exc
    str_err = _schema_error(k_records_definition, js_value)
    if str_err:
        raise LineageToolError(
            f"records 描述文档不符合 pack_records: {str_err}", k_exit_cli)
    return js_value


def pack_batch(path_input: Path, path_records: Path, str_transfer_id: str,
               str_created_at: str, path_output: Path) -> Tuple[dict, Optional[Path]]:
    """把声明的业务材料打成新交接目录。

    Args:
        path_input: 业务材料目录（只读；不递归收集未声明的文件）。
        path_records: pack_records 描述文档。
        str_transfer_id: 摆渡身份（写入 index 与 manifest）。
        str_created_at: 打包时间（唯一的时间来源；不读当前时钟）。
        path_output: 输出目录，必须不存在。

    Returns:
        (tool_report, 输出目录或 None)。报告来自对临时目录的自检，valid=False 时输出为 None。

    Raises:
        LineageToolError: 参数或描述文档不可用（退出 2）。

    Note:
        先在输出目录的兄弟位置建临时目录，写完后用与 check 相同的核验函数自检，通过才原子
        改名；任何失败都只清理自己的临时目录，不覆盖原数据。源文件字节原样复制并复核摘要，
        不保留 mtime/权限等元数据，保证同一输入产出逐字节相同的交接目录。
    """

    js_pack = _load_records_document(path_records)
    js_report = _new_report(str_transfer_id)
    if _is_within(path_output, path_input) or _is_within(path_input, path_output):
        raise LineageToolError(
            "--output 不得与 --input 目录互相包含（避免把交付目录建进材料目录或反过来）",
            k_exit_cli)
    if os.path.lexists(path_output):
        # 绝不覆盖既有目录：重命名会替换空目录，先在这里明确拒绝。
        _add_issue(js_report, k_code_output_exists,
                   f"输出目录已存在，拒绝覆盖: {path_output}")
        return js_report, None

    v_sources = [js_record["source"]["path"] for js_record in js_pack["records"]]
    v_metadata = list(js_pack["metadata_files"])
    set_sources = set(v_sources)
    v_carried = sorted(set(v_sources) | set(v_metadata))
    for str_rel in v_carried:
        str_problem = _path_problem(str_rel)
        if str_problem is not None:
            _add_issue(js_report, k_code_path_unsafe,
                       f"声明路径不合法（{_clip_text(str_rel, 80)!r}）: {str_problem}")
        elif str_rel in v_generated_names:
            _add_issue(js_report, k_code_path_unsafe,
                       "声明路径占用了 pack 生成的文件名（会自覆盖或形成摘要循环）",
                       path=str_rel)
    module_paths = _path_rules()
    if not js_report["issues"]:
        try:
            module_paths.check_manifest_path_set(
                v_carried + [k_manifest_name, k_index_name, k_checksums_name])
        except module_paths.SpLocalPathError as exc:
            _add_issue(js_report, k_code_path_unsafe,
                       f"声明文件集合不合法: {_path_error_text(exc)}")
    if js_report["issues"]:
        return js_report, None

    map_paths: Dict[str, Path] = {}
    map_sizes: Dict[str, int] = {}
    map_shas: Dict[str, str] = {}
    for str_rel in v_carried:
        try:
            path_file = _resolve_input_file(path_input, str_rel)
            n_size = os.stat(path_file, follow_symlinks=False).st_size
            if str_rel in set_sources and n_size > k_max_business_bytes:
                raise _Problem(k_code_file_too_large,
                               f"业务文件为 {n_size} 字节，超过 {k_max_business_bytes} 字节上限"
                               "（§12.1；权重/原始视频不属于可解析业务文件）")
            map_shas[str_rel] = _sha256_file(path_file)
        except _Problem as exc:
            _add_issue(js_report, exc.code, exc.message, path=str_rel)
            continue
        except OSError as exc:
            _add_issue(js_report, k_code_file_unreadable,
                       f"无法读取文件: {exc}", path=str_rel)
            continue
        map_paths[str_rel] = path_file
        map_sizes[str_rel] = n_size
    n_metadata_bytes = sum(map_sizes[str_rel] for str_rel in v_metadata
                           if str_rel in map_sizes)
    if n_metadata_bytes > k_max_metadata_bytes:
        _add_issue(js_report, k_code_file_too_large,
                   f"metadata_files 合计 {n_metadata_bytes} 字节，超过 "
                   f"{k_max_metadata_bytes} 字节上限（§12.1）")
    if js_report["issues"]:
        return js_report, None

    # 声明的 source.sha256 必须与真实字节一致：index 里写实算值，不把占位摘要当真。
    for js_record in js_pack["records"]:
        str_rel = js_record["source"]["path"]
        if map_shas[str_rel] != js_record["source"]["sha256"]:
            _add_issue(js_report, k_code_hash_mismatch,
                       f"声明的 source.sha256 与实际字节不符（实算 {map_shas[str_rel]}）",
                       path=str_rel, record_id=js_record["record_id"])
    if js_report["issues"]:
        return js_report, None

    v_records = []
    for js_record in js_pack["records"]:
        js_copy = copy.deepcopy(js_record)
        js_copy["source"]["sha256"] = map_shas[js_copy["source"]["path"]]
        v_records.append(js_copy)
    js_index = {
        "schema_version": k_schema_version,
        "transfer_id": str_transfer_id,
        "created_at": str_created_at,
        "records": v_records,
    }
    by_index = _pretty_bytes(js_index)
    if len(by_index) > k_max_index_bytes:
        _add_issue(js_report, k_code_file_too_large,
                   f"生成的 lineage-index.json 超过 {k_max_index_bytes} 字节上限（§12.1）")
        return js_report, None

    v_entries = [{"path": k_index_name, "size_bytes": len(by_index),
                  "sha256": _sha256_bytes(by_index)}]
    for str_rel in v_carried:
        v_entries.append({"path": str_rel, "size_bytes": map_sizes[str_rel],
                          "sha256": map_shas[str_rel]})
    v_entries.sort(key=lambda js_entry: js_entry["path"].encode("utf-8", errors="replace"))
    js_manifest = {
        "schema_version": k_schema_version,
        "transfer_id": str_transfer_id,
        "created_at": str_created_at,
        "files": v_entries,
        "external_refs": js_pack["external_refs"],
    }
    by_manifest = _pretty_bytes(js_manifest)
    map_checks = {js_entry["path"]: js_entry["sha256"] for js_entry in v_entries}
    map_checks[k_manifest_name] = _sha256_bytes(by_manifest)
    by_checksums = ("\n".join(f"{map_checks[str_rel]}  {str_rel}"
                              for str_rel in sorted(map_checks)) + "\n").encode("utf-8")

    path_tmp: Optional[Path] = None
    b_moved = False
    try:
        path_tmp = Path(tempfile.mkdtemp(
            prefix="." + path_output.name + ".tmp.", dir=str(path_output.parent)))
        for str_rel in v_carried:
            path_dst = path_tmp.joinpath(*str_rel.split("/"))
            path_dst.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(map_paths[str_rel], path_dst)
            if _sha256_file(path_dst) != map_shas[str_rel]:
                raise _Problem(k_code_write_failed,
                               f"复制后字节与原文件不一致（写入可能被截断）: {str_rel}")
        (path_tmp / k_index_name).write_bytes(by_index)
        (path_tmp / k_manifest_name).write_bytes(by_manifest)
        (path_tmp / k_checksums_name).write_bytes(by_checksums)
        js_self = verify_batch(path_tmp)
        if not js_self["valid"]:
            # 自检不通过：不发布半成品，把自检发现的问题原样交回。
            return js_self, None
        if os.path.lexists(path_output):
            raise _Problem(k_code_output_exists,
                           f"输出目录在打包期间被创建，拒绝覆盖: {path_output}")
        os.rename(str(path_tmp), str(path_output))
        b_moved = True
        return js_self, path_output
    except _Problem as exc:
        _add_issue(js_report, exc.code, exc.message)
        return js_report, None
    except OSError as exc:
        _add_issue(js_report, k_code_write_failed, f"写交接目录失败: {exc}")
        return js_report, None
    finally:
        if path_tmp is not None and not b_moved:
            shutil.rmtree(path_tmp, ignore_errors=True)


# ---------------------------------------------------------------------------
# CLI
# ---------------------------------------------------------------------------

def _print_report(js_report: dict, b_json: bool) -> None:
    """打印 tool_report：--json 输出单个可解析对象，否则输出人读摘要。"""

    if b_json:
        print(json.dumps(js_report, ensure_ascii=False))
        return
    str_state = "通过" if js_report["valid"] else "未通过"
    print(f"血缘交接核验：{str_state}")
    print(f"transfer_id: {js_report['transfer_id'] or '（未知）'}")
    print(f"files_checked: {js_report['files_checked']}；"
          f"records_checked: {js_report['records_checked']}")
    for str_name, str_key in (("问题 issues", "issues"), ("缺口 gaps", "gaps")):
        v_items = js_report[str_key]
        print(f"{str_name}（{len(v_items)}）:")
        for js_item in v_items:
            str_where = js_item["path"] or js_item["record_id"] or "-"
            print(f"  - [{js_item['code']}] {str_where}: {js_item['message']}")
    print("说明：通过只表示本批格式/完整性；不表示训练或发布成功，"
          "外部明确未携带项仍是缺口。")


def cmd_lineage_check(args) -> int:
    """lineage check：校验交接目录并输出 tool_report。"""

    path_input = _require_input_dir(getattr(args, "input", None))
    js_report = verify_batch(path_input)
    _print_report(js_report, bool(getattr(args, "json", False)))
    return k_exit_ok if js_report["valid"] else k_exit_invalid


def cmd_lineage_pack(args) -> int:
    """lineage pack：按 pack_records 生成新的交接目录并输出 tool_report。"""

    path_input = _require_input_dir(getattr(args, "input", None))
    str_transfer_id = _require_business_id(getattr(args, "transfer_id", None), "--transfer-id")
    str_created_at = _require_timestamp(getattr(args, "created_at", None), "--created-at")
    path_records = _require_records_file(getattr(args, "records", None))
    path_output = _require_output_dir(getattr(args, "output", None))
    js_report, opt_output = pack_batch(path_input, path_records, str_transfer_id,
                                       str_created_at, path_output)
    if getattr(args, "json", False):
        print(json.dumps(js_report, ensure_ascii=False))
    else:
        _print_report(js_report, False)
        if opt_output is not None:
            print(f"已生成交接目录: {opt_output}")
            print(f"校验: cd {opt_output} && sha256sum -c {k_checksums_name}")
    return k_exit_ok if js_report["valid"] else k_exit_invalid


__all__ = ["LineageToolError", "cmd_lineage_check", "cmd_lineage_pack",
           "pack_batch", "resolve_source_payload", "verify_batch"]
