"""血缘离线工具（sp-admin lineage check / pack）的契约用例。

判据（命令 + 预期退出码 + 关键输出，见 docs/data-lineage-design.md §15.1）：

- check 通过：完整小批次 → 退出码 0，tool_report 结构合法（valid=true、files_checked/
  records_checked 计数、external_refs 明示未携带项是 gaps 而不是 issues）。
- check 失败：已列文件被改写（摘要不符）→ 1 且 HASH_MISMATCH；清单承诺的文件缺失 → 1 且
  FILE_MISSING；清单路径越出目录 → 1 且 PATH_UNSAFE（tool_issue.path 必须为 null）；
  重复清单路径 → 1 且 DUPLICATE_PATH；未注册 record_type / 不受支持的
  payload_schema_version → 1 且 UNSUPPORTED_PARSER / UNSUPPORTED_PAYLOAD_VERSION；
  目录里多出未列入清单的文件 → 1 且 UNLISTED_FILE（未列入的文件不解析内容）。
- check 只读：核验前后材料目录每个文件的路径/大小/摘要完全不变。
- pack：退出码 0；index/manifest/checksums 三者无循环摘要且互相覆盖；业务文件与元数据
  原字节复制；未声明的材料（权重目录）不打包；同一输入两次打包逐字节相同；自检通过
  （对输出再跑 check 也是 0）。输出目录已存在 → 1 且 OUTPUT_EXISTS，既有目录不被改动，
  不留临时目录。声明摘要与实际字节不符 → 1 且 HASH_MISMATCH。符号链接源文件 → 1 且
  PATH_UNSAFE。
- 参数错误 → 2：缺 --input（argparse）、--input 不存在、--created-at 非 RFC 3339、
  --records 不存在。

用例只用 tmp_path 构造材料，不启服务端、不联网、不访问仓库外的数据；参考工具报告
（docs/examples/lineage-v1/tool-report.json）的计数口径也被本文件间接固定。
"""

from __future__ import annotations

import hashlib
import json
import os
import sys
from pathlib import Path

import pytest

k_repo_root = Path(__file__).resolve().parents[2]
k_python_root = k_repo_root / "python"
if str(k_python_root) not in sys.path:
    sys.path.insert(0, str(k_python_root))

jsonschema = pytest.importorskip("jsonschema")

from sp_admin import cli  # noqa: E402
from sp_admin import lineage as lineage_tool  # noqa: E402

k_schema_path = k_repo_root / "docs" / "contracts" / "lineage-v1.schema.json"
k_transfer_id = "transfer-tool-001"
k_created_at = "2026-11-10T00:00:00Z"
k_run_id = "run-tool-001"
k_external_refs = [{
    "entity": {"kind": "snapshot", "id": "snapshot-tool-001", "digest": "a" * 64},
    "purpose": "training_input",
    "digest_scope": "snapshot_file",
    "sha256": "a" * 64,
    "retained_at": "平台已冻结清单",
    "reason": "NOT_CARRIED",
}]


# ---------------------------------------------------------------------------
# 工具：独立构造交接目录，不复用被测实现的序列化
# ---------------------------------------------------------------------------

def _sha(by_data: bytes) -> str:
    return hashlib.sha256(by_data).hexdigest()


def _pretty(js_value) -> bytes:
    """与 pack 无关的独立 JSON 序列化：键升序、两空格缩进、末尾换行。"""

    return (json.dumps(js_value, indent=2, sort_keys=True, ensure_ascii=False)
            + "\n").encode("utf-8")


def _read_json(path_file: Path):
    return json.loads(path_file.read_text(encoding="utf-8"))


def _write_bytes(path_file: Path, by_data: bytes) -> None:
    path_file.parent.mkdir(parents=True, exist_ok=True)
    path_file.write_bytes(by_data)


def _jsonl(v_objects: list) -> bytes:
    """紧凑单行 JSONL 字节（每行一个对象，末尾带换行）。"""

    return b"".join(
        json.dumps(js_item, sort_keys=True, separators=(",", ":"),
                   ensure_ascii=False).encode("utf-8") + b"\n"
        for js_item in v_objects)


def _fixture_payloads() -> dict:
    """构造最小业务的 payload 字节：run、checkpoint 及其清单依赖文件。"""

    by_inventory = _pretty({
        "schema_version": 1,
        "files": [{"path": "weights/params.bin", "size_bytes": 4096, "sha256": "c" * 64}],
    })
    js_checkpoint = {
        "schema_version": 1,
        "run_id": k_run_id,
        "attempt_id": "attempt-001",
        "step": 1000,
        "inventory_file": "checkpoint-files.json",
        "inventory_sha256": _sha(by_inventory),
    }
    js_run = {
        "schema_version": 1,
        "run_id": k_run_id,
        "attempt_id": "attempt-001",
        "snapshot_id": "snapshot-tool-001",
        "snapshot_sha256": "a" * 64,
        "frozen_config_sha256": "b" * 64,
        "training_status": "succeeded",
        "initialization": None,
        "resume_from": None,
        "gaps": [],
    }
    return {
        "run-record.json": _pretty(js_run),
        "checkpoint.json": _pretty(js_checkpoint),
        "checkpoint-files.json": by_inventory,
    }


def _fixture_records(map_payloads: dict) -> list:
    """两条记录：training_run 与带清单依赖的 checkpoint；source.sha256 由真实字节填。"""

    return [
        {
            "record_type": "training_run",
            "payload_schema_version": 1,
            "record_id": f"{k_run_id}/source/r1",
            "producer": {"component": "training-tool/export", "version": "synthetic-001"},
            "occurred_at": k_created_at,
            "event_seq": None,
            "source": {"path": "run-record.json", "sha256": "0" * 64,
                       "locator": {"kind": "json_pointer", "value": ""}},
            "correction": None,
        },
        {
            "record_type": "checkpoint",
            "payload_schema_version": 1,
            "record_id": f"{k_run_id}/attempt-001/checkpoint/1000",
            "producer": {"component": "training-tool/export", "version": "synthetic-001"},
            "occurred_at": None,
            "event_seq": None,
            "source": {"path": "checkpoint.json", "sha256": "0" * 64,
                       "locator": {"kind": "json_pointer", "value": ""}},
            "correction": None,
        },
    ]


def _write_manifest_and_checksums(path_dir: Path, js_manifest: dict) -> None:
    """按给定清单重写 manifest.json 与 checksums.sha256（覆盖清单与全部 files）。"""

    by_manifest = _pretty(js_manifest)
    _write_bytes(path_dir / "manifest.json", by_manifest)
    map_checks = {js_entry["path"]: js_entry["sha256"] for js_entry in js_manifest["files"]}
    map_checks["manifest.json"] = _sha(by_manifest)
    str_lines = "".join(f"{map_checks[str_rel]}  {str_rel}\n" for str_rel in sorted(map_checks))
    _write_bytes(path_dir / "checksums.sha256", str_lines.encode("utf-8"))


def _make_batch(path_dir: Path, map_payloads: dict = None, v_records: list = None) -> dict:
    """构造一个通过 check 的最小交接目录（§5.1/§5.2 的形状）。"""

    map_payloads = _fixture_payloads() if map_payloads is None else map_payloads
    v_records = _fixture_records(map_payloads) if v_records is None else v_records
    path_dir.mkdir(parents=True, exist_ok=True)
    map_files = {}
    for str_rel, by_data in map_payloads.items():
        _write_bytes(path_dir / str_rel, by_data)
        map_files[str_rel] = (len(by_data), _sha(by_data))
    for js_record in v_records:
        js_record["source"]["sha256"] = map_files[js_record["source"]["path"]][1]
    by_index = _pretty({
        "schema_version": 1,
        "transfer_id": k_transfer_id,
        "created_at": k_created_at,
        "records": v_records,
    })
    _write_bytes(path_dir / "lineage-index.json", by_index)
    map_files["lineage-index.json"] = (len(by_index), _sha(by_index))
    js_manifest = {
        "schema_version": 1,
        "transfer_id": k_transfer_id,
        "created_at": k_created_at,
        "files": [{"path": str_rel, "size_bytes": n_size, "sha256": str_sha}
                  for str_rel, (n_size, str_sha) in sorted(map_files.items())],
        "external_refs": list(k_external_refs),
    }
    _write_manifest_and_checksums(path_dir, js_manifest)
    return map_files


def _reseal(path_dir: Path) -> None:
    """按当前字节重封清单里 lineage-index.json 的摘要并重写校验和。

    这样构造的反例只有"记录内容不合法"一个问题，不会被清单摘要不符掩盖。
    """

    js_manifest = _read_json(path_dir / "manifest.json")
    by_index = (path_dir / "lineage-index.json").read_bytes()
    for js_entry in js_manifest["files"]:
        if js_entry["path"] == "lineage-index.json":
            js_entry["size_bytes"] = len(by_index)
            js_entry["sha256"] = _sha(by_index)
    _write_manifest_and_checksums(path_dir, js_manifest)


def _rewrite_index(path_dir: Path, v_records: list, opt_transfer_id: str = None,
                   opt_created_at: str = None) -> None:
    """重写索引记录（不重封摘要，调用方决定是否 _reseal）。"""

    js_index = _read_json(path_dir / "lineage-index.json")
    js_index["records"] = v_records
    if opt_transfer_id is not None:
        js_index["transfer_id"] = opt_transfer_id
    if opt_created_at is not None:
        js_index["created_at"] = opt_created_at
    _write_bytes(path_dir / "lineage-index.json", _pretty(js_index))


# ---------------------------------------------------------------------------
# 工具：CLI 调用与 report 校验
# ---------------------------------------------------------------------------

def _validate_definition(str_definition: str, js_value) -> None:
    """按仓库 Schema 的命名定义校验（独立于被测模块的加载逻辑）。"""

    js_registry = json.loads(k_schema_path.read_text(encoding="utf-8"))
    jsonschema.Draft202012Validator(
        {"$schema": js_registry["$schema"], "$defs": js_registry["$defs"],
         "$ref": "#/$defs/" + str_definition},
        format_checker=jsonschema.FormatChecker(),
    ).validate(js_value)


def test_atomic_outbox_schema_fields_are_optional():
    """新旧服务端/客户端兼容：可选全局标记缺失与出现都必须合法。"""

    _validate_definition("feature_write", {"expected_revision": 0, "enabled": True})
    _validate_definition(
        "feature_write",
        {"expected_revision": 1, "enabled": True, "atomic_outbox": True},
    )
    _validate_definition(
        "feature_record",
        {
            "revision": 1,
            "enabled": True,
            "updated_at": k_created_at,
            "updated_by": "a" * 32,
        },
    )
    _validate_definition(
        "feature_record",
        {
            "revision": 2,
            "enabled": True,
            "atomic_outbox": True,
            "updated_at": k_created_at,
            "updated_by": "a" * 32,
        },
    )
    js_limits = {
        "max_depth_default": 16,
        "max_depth": 32,
        "max_nodes_default": 1000,
        "max_nodes": 5000,
        "max_edges_default": 5000,
        "max_edges": 20000,
        "max_scan_edges": 100000,
        "query_timeout_ms": 2000,
        "max_report_bytes": 16777216,
        "max_index_bytes": 8388608,
        "max_records_per_import": 10000,
    }
    js_capability = {
        "enabled": True,
        "command_version": 11,
        "automatic_registration": True,
        "external_import": True,
        "supported_kinds": ["episode"],
        "limits": js_limits,
        "registration_seq": 0,
        "index_watermark": 0,
        "backfill_state": "NOT_STARTED",
    }
    _validate_definition("capability", js_capability)
    _validate_definition("capability", {**js_capability, "atomic_outbox": True})


def _run_json(capsys, v_argv: list):
    """执行 CLI，返回 (退出码, 解析后的 tool_report)；报告必须符合 Schema。"""

    n_code = cli.main(v_argv)
    str_out = capsys.readouterr().out
    js_report = json.loads(str_out)
    _validate_definition("tool_report", js_report)
    return n_code, js_report


def _run_check(capsys, path_dir: Path):
    return _run_json(capsys, ["lineage", "check", "--input", str(path_dir), "--json"])


def _codes(js_report: dict, str_key: str = "issues") -> list:
    return [js_item["code"] for js_item in js_report[str_key]]


def _snapshot_tree(path_dir: Path) -> dict:
    """记录目录下每个文件的相对路径、大小与摘要，用于断言 check 只读。"""

    map_out = {}
    for path_file in sorted(path_dir.rglob("*")):
        if path_file.is_file():
            by_data = path_file.read_bytes()
            map_out[path_file.relative_to(path_dir).as_posix()] = (len(by_data), _sha(by_data))
    return map_out


# ---------------------------------------------------------------------------
# 命令注册
# ---------------------------------------------------------------------------

def test_lineage_group_is_registered_with_check_and_pack():
    """lineage 组暴露 check/pack 两个叶子并绑定处理函数名。"""

    parser = cli.build_parser()
    args = parser.parse_args(["lineage", "check", "--input", "/tmp/x"])
    assert args.fn == "cmd_lineage_check"
    assert args.input == "/tmp/x"
    assert args.json is False

    args = parser.parse_args([
        "lineage", "pack", "--input", "/tmp/in", "--records", "/tmp/records.json",
        "--transfer-id", k_transfer_id, "--created-at", k_created_at,
        "--output", "/tmp/out", "--json"])
    assert args.fn == "cmd_lineage_pack"
    assert (args.input, args.records, args.transfer_id, args.created_at, args.output) == (
        "/tmp/in", "/tmp/records.json", k_transfer_id, k_created_at, "/tmp/out")
    assert args.json is True
    assert cli.resolve_handler("cmd_lineage_check") is lineage_tool.cmd_lineage_check
    assert cli.resolve_handler("cmd_lineage_pack") is lineage_tool.cmd_lineage_pack


# ---------------------------------------------------------------------------
# check：通过路径
# ---------------------------------------------------------------------------

def test_check_accepts_minimal_batch(tmp_path, capsys):
    """完整小批次：退出码 0；计数口径与参考向量一致；外部未携带项只进 gaps。"""

    path_dir = tmp_path / "batch"
    _make_batch(path_dir)
    n_code, js_report = _run_check(capsys, path_dir)
    assert n_code == 0
    assert js_report["valid"] is True
    assert js_report["transfer_id"] == k_transfer_id
    # 3 个业务文件 + 索引 + 清单本身；checksums 只被解析、不自校验。
    assert js_report["files_checked"] == 5
    assert js_report["records_checked"] == 2
    assert js_report["issues"] == []
    assert _codes(js_report, "gaps") == [lineage_tool.k_code_external_not_carried]


def test_check_does_not_modify_the_batch(tmp_path, capsys):
    """check 是只读操作：核验前后材料目录逐文件字节不变。"""

    path_dir = tmp_path / "batch"
    _make_batch(path_dir)
    map_before = _snapshot_tree(path_dir)
    n_code, _ = _run_check(capsys, path_dir)
    assert n_code == 0
    assert _snapshot_tree(path_dir) == map_before
    assert sorted(path_file.name for path_file in path_dir.iterdir()) == [
        "checkpoint-files.json", "checkpoint.json", "checksums.sha256",
        "lineage-index.json", "manifest.json", "run-record.json"]


def test_check_reports_unlisted_file_without_parsing_it(tmp_path, capsys):
    """目录里多出的未列入文件：UNLISTED_FILE；即使内容是坏 JSON 也不被解析。"""

    path_dir = tmp_path / "batch"
    _make_batch(path_dir)
    (path_dir / "stray.json").write_text("{not json", encoding="utf-8")
    n_code, js_report = _run_check(capsys, path_dir)
    assert n_code == 1
    assert _codes(js_report) == [lineage_tool.k_code_unlisted_file]
    assert js_report["issues"][0]["path"] == "stray.json"
    # 记录仍全部通过：坏 JSON 从未进入解析路径。
    assert js_report["records_checked"] == 2


# ---------------------------------------------------------------------------
# check：材料与完整性反例
# ---------------------------------------------------------------------------

def test_check_rejects_tampered_payload_digest(tmp_path, capsys):
    """等长改写 payload：大小不变、摘要改变 → 1 且 HASH_MISMATCH。"""

    path_dir = tmp_path / "batch"
    map_files = _make_batch(path_dir)
    by_data = (path_dir / "run-record.json").read_bytes()
    by_tampered = by_data.replace(b"run-tool-001", b"run-tool-002")
    assert len(by_tampered) == len(by_data) and by_tampered != by_data
    (path_dir / "run-record.json").write_bytes(by_tampered)
    n_code, js_report = _run_check(capsys, path_dir)
    assert n_code == 1
    assert _codes(js_report) == [lineage_tool.k_code_hash_mismatch]
    assert js_report["issues"][0]["path"] == "run-record.json"
    # 源文件未通过核验的记录不再从记录层重复报；另一个文件正常，故只确认 1 条记录。
    assert js_report["files_checked"] == 4
    assert js_report["records_checked"] == 1
    assert map_files["run-record.json"][1] != _sha(by_tampered)


def test_check_rejects_missing_promised_file(tmp_path, capsys):
    """清单承诺携带的文件被删 → 1 且 FILE_MISSING（不是"未列入"）。"""

    path_dir = tmp_path / "batch"
    _make_batch(path_dir)
    (path_dir / "checkpoint-files.json").unlink()
    n_code, js_report = _run_check(capsys, path_dir)
    assert n_code == 1
    assert _codes(js_report) == [lineage_tool.k_code_file_missing]
    assert js_report["issues"][0]["path"] == "checkpoint-files.json"


def test_check_rejects_unsafe_manifest_path(tmp_path, capsys):
    """清单路径越出交接目录 → 1 且 PATH_UNSAFE；非法路径不能进 tool_issue.path。"""

    path_dir = tmp_path / "batch"
    _make_batch(path_dir)
    js_manifest = _read_json(path_dir / "manifest.json")
    js_manifest["files"].append({"path": "../escape.json", "size_bytes": 1, "sha256": "d" * 64})
    _write_manifest_and_checksums(path_dir, js_manifest)
    n_code, js_report = _run_check(capsys, path_dir)
    assert n_code == 1
    assert lineage_tool.k_code_path_unsafe in _codes(js_report)
    assert all(js_item["path"] is None for js_item in js_report["issues"]), \
        "tool_issue.path 只允许 Schema 合法的相对路径"
    assert js_report["files_checked"] == 0 and js_report["records_checked"] == 0


def test_check_rejects_duplicate_manifest_entry(tmp_path, capsys):
    """清单重复列出同一路径（同名覆盖）→ 1 且 DUPLICATE_PATH。"""

    path_dir = tmp_path / "batch"
    _make_batch(path_dir)
    js_manifest = _read_json(path_dir / "manifest.json")
    js_manifest["files"].append(dict(js_manifest["files"][0]))
    _write_manifest_and_checksums(path_dir, js_manifest)
    n_code, js_report = _run_check(capsys, path_dir)
    assert n_code == 1
    assert _codes(js_report) == [lineage_tool.k_code_duplicate_path]
    assert js_report["issues"][0]["path"] == js_manifest["files"][0]["path"]


def test_check_rejects_index_and_manifest_transfer_mismatch(tmp_path, capsys):
    """索引与清单的 transfer 身份不一致 → 1 且 TRANSFER_MISMATCH。"""

    path_dir = tmp_path / "batch"
    _make_batch(path_dir)
    _rewrite_index(path_dir, _read_json(path_dir / "lineage-index.json")["records"],
                   opt_transfer_id="transfer-other-001")
    _reseal(path_dir)
    n_code, js_report = _run_check(capsys, path_dir)
    assert n_code == 1
    assert _codes(js_report) == [lineage_tool.k_code_transfer_mismatch]


def test_check_rejects_manifest_checksum_mismatch(tmp_path, capsys):
    """清单自身被改写（校验和不再匹配）→ 1 且 HASH_MISMATCH，且不再计入 files_checked。"""

    path_dir = tmp_path / "batch"
    _make_batch(path_dir)
    by_manifest = (path_dir / "manifest.json").read_bytes()
    (path_dir / "manifest.json").write_bytes(by_manifest + b"\n")
    n_code, js_report = _run_check(capsys, path_dir)
    assert n_code == 1
    assert _codes(js_report) == [lineage_tool.k_code_hash_mismatch]
    assert js_report["issues"][0]["path"] == "manifest.json"
    assert js_report["files_checked"] == 4


def test_check_requires_index_listed_in_manifest(tmp_path, capsys):
    """索引未列入清单 → 1 且 INVALID_INDEX；按"未列入的文件不解析"跳过记录核验。"""

    path_dir = tmp_path / "batch"
    _make_batch(path_dir)
    js_manifest = _read_json(path_dir / "manifest.json")
    js_manifest["files"] = [js_entry for js_entry in js_manifest["files"]
                            if js_entry["path"] != "lineage-index.json"]
    _write_manifest_and_checksums(path_dir, js_manifest)
    n_code, js_report = _run_check(capsys, path_dir)
    assert n_code == 1
    assert _codes(js_report) == [lineage_tool.k_code_invalid_index]
    assert js_report["records_checked"] == 0
    assert js_report["issues"][0]["path"] == "lineage-index.json"


# ---------------------------------------------------------------------------
# check：解析器注册与 payload
# ---------------------------------------------------------------------------

def test_check_rejects_unknown_record_type_and_payload_version(tmp_path, capsys):
    """未注册 record_type / 不受支持的 payload_schema_version 分别报稳定码。"""

    path_dir = tmp_path / "batch"
    _make_batch(path_dir)
    v_records = _read_json(path_dir / "lineage-index.json")["records"]
    v_records[0]["record_type"] = "mystery_record"
    v_records[1]["payload_schema_version"] = 9
    _rewrite_index(path_dir, v_records)
    _reseal(path_dir)
    n_code, js_report = _run_check(capsys, path_dir)
    assert n_code == 1
    assert _codes(js_report) == [lineage_tool.k_code_unsupported_parser,
                                 lineage_tool.k_code_unsupported_version]
    assert [js_item["record_id"] for js_item in js_report["issues"]] == [
        v_records[0]["record_id"], v_records[1]["record_id"]]
    assert js_report["records_checked"] == 0


def test_check_rejects_payload_version_mismatch_with_registry(tmp_path, capsys):
    """payload.schema_version 与索引描述值必须相同（§10.2）。"""

    path_dir = tmp_path / "batch"
    map_payloads = _fixture_payloads()
    v_records = _fixture_records(map_payloads)
    js_run = json.loads(map_payloads["run-record.json"].decode("utf-8"))
    js_run["schema_version"] = 2
    map_payloads["run-record.json"] = _pretty(js_run)
    _make_batch(path_dir, map_payloads, v_records)
    n_code, js_report = _run_check(capsys, path_dir)
    assert n_code == 1
    assert _codes(js_report) == [lineage_tool.k_code_invalid_payload]
    assert js_report["issues"][0]["record_id"] == v_records[0]["record_id"]


def test_check_rejects_forbidden_platform_namespace(tmp_path, capsys):
    """外部索引冒用平台内部 record_type / producer 命名空间 → FORBIDDEN_RECORD_TYPE。"""

    path_dir = tmp_path / "batch"
    _make_batch(path_dir)
    v_records = _read_json(path_dir / "lineage-index.json")["records"]
    v_records[0]["producer"]["component"] = "platform/lineage"
    v_records[1]["record_type"] = "platform_snapshot"
    _rewrite_index(path_dir, v_records)
    _reseal(path_dir)
    n_code, js_report = _run_check(capsys, path_dir)
    assert n_code == 1
    assert _codes(js_report) == [lineage_tool.k_code_forbidden_record_type,
                                 lineage_tool.k_code_forbidden_record_type]


def test_check_rejects_locator_outside_file(tmp_path, capsys):
    """JSONL 行号越界 → 1 且 INVALID_PAYLOAD（定位必须真正选中对象）。"""

    path_dir = tmp_path / "batch"
    map_payloads = _fixture_payloads()
    map_payloads["episodes.jsonl"] = _jsonl([
        {"schema_version": 1, "episode_id": "robot/online/attempt-001"},
        {"schema_version": 1, "episode_id": "robot/online/attempt-002"},
    ])
    v_records = _fixture_records(map_payloads)
    v_records[0]["source"] = {"path": "episodes.jsonl", "sha256": "0" * 64,
                              "locator": {"kind": "jsonl_line", "value": 9}}
    _make_batch(path_dir, map_payloads, v_records)
    n_code, js_report = _run_check(capsys, path_dir)
    assert n_code == 1
    assert _codes(js_report) == [lineage_tool.k_code_invalid_payload]


def test_check_accepts_jsonl_line_locator(tmp_path, capsys):
    """JSONL 行号定位可用；空行同样占行号（§10.2），业务对象在第 2 行。"""

    path_dir = tmp_path / "batch"
    js_run = json.loads(_fixture_payloads()["run-record.json"].decode("utf-8"))
    map_payloads = {"episodes.jsonl": b"\n" + _jsonl([js_run])}
    v_records = _fixture_records(map_payloads)[:1]
    v_records[0]["source"] = {"path": "episodes.jsonl", "sha256": "0" * 64,
                              "locator": {"kind": "jsonl_line", "value": 2}}
    _make_batch(path_dir, map_payloads, v_records)
    n_code, js_report = _run_check(capsys, path_dir)
    assert n_code == 0
    assert js_report["records_checked"] == 1


# ---------------------------------------------------------------------------
# pack
# ---------------------------------------------------------------------------

def _pack_fixture(tmp_path: Path) -> tuple:
    """构造 pack 的输入：材料目录、records 文档与输出路径。"""

    path_input = tmp_path / "materials"
    _write_bytes(path_input / "run-record.json", _pretty(json.loads(
        _fixture_payloads()["run-record.json"].decode("utf-8"))))
    _write_bytes(path_input / "run-config.json", _pretty({"seed": 42, "max_steps": 1000}))
    # 未声明的权重文件：不得被递归收集。
    _write_bytes(path_input / "weights" / "params.bin", b"\x00weights\x01")
    by_run = (path_input / "run-record.json").read_bytes()
    js_records = {
        "records": [{
            "record_type": "training_run",
            "payload_schema_version": 1,
            "record_id": f"{k_run_id}/source/r1",
            "producer": {"component": "training-tool/export", "version": "synthetic-001"},
            "occurred_at": k_created_at,
            "event_seq": None,
            "source": {"path": "run-record.json", "sha256": _sha(by_run),
                       "locator": {"kind": "json_pointer", "value": ""}},
            "correction": None,
        }],
        "external_refs": list(k_external_refs),
        "metadata_files": ["run-config.json"],
    }
    path_records = tmp_path / "records.json"
    _write_bytes(path_records, _pretty(js_records))
    return path_input, path_records, tmp_path / "packed"


def _pack(capsys, path_input: Path, path_records: Path, path_output: Path,
          str_transfer_id: str = k_transfer_id):
    return _run_json(capsys, [
        "lineage", "pack", "--input", str(path_input), "--records", str(path_records),
        "--transfer-id", str_transfer_id, "--created-at", k_created_at,
        "--output", str(path_output), "--json"])


def test_pack_builds_self_consistent_batch(tmp_path, capsys):
    """pack 成功：index/manifest/checksums 互相覆盖且无循环摘要，业务文件字节不变。"""

    path_input, path_records, path_output = _pack_fixture(tmp_path)
    n_code, js_report = _pack(capsys, path_input, path_records, path_output)
    assert n_code == 0
    assert js_report["valid"] is True
    assert js_report["transfer_id"] == k_transfer_id
    assert js_report["records_checked"] == 1
    # 2 个携带文件 + 索引 + 清单本身。
    assert js_report["files_checked"] == 4
    assert _codes(js_report, "gaps") == [lineage_tool.k_code_external_not_carried]

    path_out = path_output
    assert sorted(path_file.relative_to(path_out).as_posix()
                  for path_file in path_out.rglob("*") if path_file.is_file()) == [
        "checksums.sha256", "lineage-index.json", "manifest.json",
        "run-config.json", "run-record.json"]
    # 未声明的权重不打包，也不进入清单。
    assert not (path_out / "weights").exists()

    assert (path_out / "run-record.json").read_bytes() == (path_input / "run-record.json").read_bytes()
    assert (path_out / "run-config.json").read_bytes() == (path_input / "run-config.json").read_bytes()

    js_index = _read_json(path_out / "lineage-index.json")
    assert [js_index[str_key] for str_key in ("schema_version", "transfer_id", "created_at")] == [
        1, k_transfer_id, k_created_at]
    assert len(js_index["records"]) == 1
    assert "sha256" not in js_index, "index 不得包含自身摘要"
    js_record = js_index["records"][0]
    assert js_record["source"]["sha256"] == _sha((path_out / "run-record.json").read_bytes())
    assert js_record["record_id"] == f"{k_run_id}/source/r1"

    js_manifest = _read_json(path_out / "manifest.json")
    v_paths = [js_entry["path"] for js_entry in js_manifest["files"]]
    assert v_paths == sorted(v_paths)
    assert "lineage-index.json" in v_paths
    assert "manifest.json" not in v_paths and "checksums.sha256" not in v_paths
    assert js_manifest["external_refs"] == list(k_external_refs)
    for js_entry in js_manifest["files"]:
        by_data = (path_out / js_entry["path"]).read_bytes()
        assert js_entry["size_bytes"] == len(by_data)
        assert js_entry["sha256"] == _sha(by_data)

    map_checks = {}
    for str_line in (path_out / "checksums.sha256").read_text(encoding="utf-8").splitlines():
        str_sha, str_rel = str_line.split("  ", 1)
        map_checks[str_rel] = str_sha
    assert set(map_checks) == set(v_paths) | {"manifest.json"}
    assert "checksums.sha256" not in map_checks, "checksums 不得覆盖自身（避免循环摘要）"
    for str_rel, str_sha in map_checks.items():
        assert str_sha == _sha((path_out / str_rel).read_bytes())

    # 输出再过一遍 check：自检口径与离线校验一致。
    n_code, js_checked = _run_check(capsys, path_out)
    assert n_code == 0 and js_checked["valid"] is True


def test_pack_is_deterministic_and_leaves_no_temp_directory(tmp_path, capsys):
    """同一输入两次打包逐字节相同；成功后不残留兄弟临时目录。"""

    path_input, path_records, path_output = _pack_fixture(tmp_path)
    n_code, _ = _pack(capsys, path_input, path_records, path_output)
    assert n_code == 0
    n_code, _ = _pack(capsys, path_input, path_records, tmp_path / "packed-again")
    assert n_code == 0

    def _tree(path_dir: Path) -> dict:
        return {path_file.relative_to(path_dir).as_posix(): _sha(path_file.read_bytes())
                for path_file in path_dir.rglob("*") if path_file.is_file()}

    assert _tree(path_output) == _tree(tmp_path / "packed-again")
    assert not [path_item.name for path_item in tmp_path.iterdir()
                if ".tmp." in path_item.name]


def test_pack_refuses_existing_output_without_touching_it(tmp_path, capsys):
    """输出目录已存在 → 1 且 OUTPUT_EXISTS；既有目录内容不变，不留临时目录。"""

    path_input, path_records, path_output = _pack_fixture(tmp_path)
    path_output.mkdir()
    (path_output / "keep.txt").write_text("operator data", encoding="utf-8")
    n_code, js_report = _pack(capsys, path_input, path_records, path_output)
    assert n_code == 1
    assert _codes(js_report) == [lineage_tool.k_code_output_exists]
    assert (path_output / "keep.txt").read_text(encoding="utf-8") == "operator data"
    assert sorted(path_item.name for path_item in path_output.iterdir()) == ["keep.txt"]
    assert not [path_item.name for path_item in tmp_path.iterdir()
                if ".tmp." in path_item.name]


def test_pack_rejects_declared_source_digest_mismatch(tmp_path, capsys):
    """声明的 source.sha256 与实际字节不符 → 1 且 HASH_MISMATCH，不生成输出目录。"""

    path_input, path_records, path_output = _pack_fixture(tmp_path)
    js_records = _read_json(path_records)
    js_records["records"][0]["source"]["sha256"] = "d" * 64
    _write_bytes(path_records, _pretty(js_records))
    n_code, js_report = _pack(capsys, path_input, path_records, path_output)
    assert n_code == 1
    assert _codes(js_report) == [lineage_tool.k_code_hash_mismatch]
    assert js_report["issues"][0]["path"] == "run-record.json"
    assert js_report["issues"][0]["record_id"] == f"{k_run_id}/source/r1"
    assert not path_output.exists()


def test_pack_rejects_symlinked_source_file(tmp_path, capsys):
    """材料目录里的源文件是符号链接 → 1 且 PATH_UNSAFE（不跟随链接）。"""

    path_input, path_records, path_output = _pack_fixture(tmp_path)
    path_target = tmp_path / "outside.json"
    _write_bytes(path_target, (path_input / "run-config.json").read_bytes())
    (path_input / "run-config.json").unlink()
    try:
        os.symlink(path_target, path_input / "run-config.json")
    except (OSError, NotImplementedError):  # pragma: no cover - 平台不支持软链
        pytest.skip("当前平台不支持符号链接")
    n_code, js_report = _pack(capsys, path_input, path_records, path_output)
    assert n_code == 1
    assert lineage_tool.k_code_path_unsafe in _codes(js_report)
    assert not path_output.exists()
    assert not [path_item.name for path_item in tmp_path.iterdir()
                if ".tmp." in path_item.name]


def test_pack_human_output_names_the_output_directory(tmp_path, capsys):
    """非 --json 模式打印人读摘要与输出目录，便于交接记录。"""

    path_input, path_records, path_output = _pack_fixture(tmp_path)
    n_code = cli.main(["lineage", "pack", "--input", str(path_input),
                       "--records", str(path_records), "--transfer-id", k_transfer_id,
                       "--created-at", k_created_at, "--output", str(path_output)])
    str_out = capsys.readouterr().out
    assert n_code == 0
    assert "血缘交接核验：通过" in str_out
    assert f"已生成交接目录: {path_output}" in str_out
    assert "sha256sum -c checksums.sha256" in str_out


def test_check_reports_tool_environment_error_when_contracts_are_missing(tmp_path, capsys,
                                                                        monkeypatch):
    """随包契约缺失（安装不完整）→ 2 且不输出报告，不把材料判成无效。"""

    path_dir = tmp_path / "batch"
    _make_batch(path_dir)
    # 不用 patch 内部函数伪造路径：契约解析已改为"override → 随包 → 源码树"三级，
    # 只有真正走 override 才能证明 CLI 的失败路径。这里给一个显式但无效的目录，
    # 按约定必须直接退出 2，不静默降级到随包/源码树。
    monkeypatch.setenv("SP_LINEAGE_CONTRACT_DIR", str(tmp_path / "no-contracts-here"))
    monkeypatch.setattr(lineage_tool, "_js_schema_registry", None)
    monkeypatch.setattr(lineage_tool, "_map_payload_validators", {})
    monkeypatch.setattr(lineage_tool, "_map_parser_entries", None)
    assert cli.main(["lineage", "check", "--input", str(path_dir), "--json"]) == 2
    assert capsys.readouterr().out == ""


# ---------------------------------------------------------------------------
# 退出码 2：命令行参数/工具输入
# ---------------------------------------------------------------------------

def test_cli_argument_errors_use_exit_code_2(tmp_path, capsys):
    """缺参（argparse）、--input 不存在、--created-at 非法、--records 不存在 → 2。"""

    with pytest.raises(SystemExit) as exc_info:
        cli.main(["lineage", "check"])
    assert exc_info.value.code == 2

    assert cli.main(["lineage", "check", "--input", str(tmp_path / "missing")]) == 2

    path_input, path_records, path_output = _pack_fixture(tmp_path)
    assert cli.main(["lineage", "pack", "--input", str(path_input),
                     "--records", str(path_records), "--transfer-id", k_transfer_id,
                     "--created-at", "2026-11-10", "--output", str(path_output)]) == 2
    assert cli.main(["lineage", "pack", "--input", str(path_input),
                     "--records", str(tmp_path / "no-records.json"),
                     "--transfer-id", k_transfer_id, "--created-at", k_created_at,
                     "--output", str(path_output)]) == 2
    assert not path_output.exists()
