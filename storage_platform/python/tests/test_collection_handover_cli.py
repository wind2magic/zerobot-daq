"""采集任务离线交接 CLI 的纯文件测试（不联网、不启动服务端）。

覆盖 docs/collection-task-management-design.md §5-6 的首版载体：
- 平台签发响应精确文本 -> outbound 目录，逐字节往返并在篡改后拒绝；
- outbound/return 目录大小+SHA-256、固定引用、恶意路径、未声明文件与符号链接；
- return pack 复制 Episode 描述原字节、透传固定引用、拒绝重复事件身份。
"""

from __future__ import annotations

import hashlib
import json
from pathlib import Path

from sp_admin import cli as admin_cli
from sp_admin import collection


def _pretty(js_value) -> bytes:
    return (json.dumps(js_value, indent=2, sort_keys=True, ensure_ascii=False)
            + "\n").encode("utf-8")


def _canonical(js_value) -> bytes:
    return json.dumps(js_value, sort_keys=True, separators=(",", ":"),
                      ensure_ascii=False).encode("utf-8")


def _sha(by_data: bytes) -> str:
    return hashlib.sha256(by_data).hexdigest()


def _write_checksums(path_root: Path, map_files: dict, by_manifest: bytes) -> None:
    map_checks = {str_rel: _sha(by_data) for str_rel, by_data in map_files.items()}
    map_checks["manifest.json"] = _sha(by_manifest)
    (path_root / "checksums.sha256").write_bytes(
        ("\n".join(f"{map_checks[str_rel]}  {str_rel}"
                   for str_rel in sorted(map_checks)) + "\n").encode("utf-8"))


def _make_outbound(path_root: Path, str_transfer_id: str = "issue-20261126-001"):
    """生成一个可被工具核验的 outbound 目录，返回 (task_ref, order_ref, manifest)。

    任务/执行单内嵌的 ``ref`` 是平台业务要求摘要，故意不等于文件实际字节的 SHA-256；
    文件字节完整性只由 outbound manifest/checksums 负责。
    """

    js_task_ref = {"collection_task_id": "collect-demo-20261126-001",
                   "revision": 1, "sha256": "a" * 64}
    js_task = {
        "schema_version": 1,
        "collection_task_id": js_task_ref["collection_task_id"],
        "revision": 1,
        "ref": js_task_ref,
        "task_id": "pick_cup",
        "scene_id": "table_01",
        "task": "将杯子放到指定托盘",
    }
    by_task = _pretty(js_task)
    js_order_ref = {"execution_order_id": "collect-order-20261126-a",
                    "revision": 1, "sha256": "b" * 64}
    js_order = {
        "schema_version": 1,
        "collection_task_id": js_task_ref["collection_task_id"],
        "execution_order_id": js_order_ref["execution_order_id"],
        "revision": 1,
        "ref": js_order_ref,
        "collection_task_ref": js_task_ref,
        "allocated_count": 3,
        "operator_id": "operator_001",
        "robot_id": "robot_007",
    }
    by_order = _pretty(js_order)
    assert js_task_ref["sha256"] != _sha(by_task)
    assert js_order_ref["sha256"] != _sha(by_order)
    map_files = {"tasks/task.json": by_task, "orders/order.json": by_order}
    js_manifest = {
        "schema_version": 1,
        "direction": "outbound",
        "transfer_id": str_transfer_id,
        "created_at": "2026-11-26T08:00:00Z",
        "collection_task_ref": js_task_ref,
        "execution_order_ref": js_order_ref,
        "files": [{"path": str_rel, "size_bytes": len(by_data), "sha256": _sha(by_data)}
                  for str_rel, by_data in sorted(map_files.items())],
        "episodes": [],
    }
    by_manifest = _pretty(js_manifest)
    for str_rel, by_data in map_files.items():
        path_file = path_root.joinpath(*str_rel.split("/"))
        path_file.parent.mkdir(parents=True, exist_ok=True)
        path_file.write_bytes(by_data)
    (path_root / "manifest.json").write_bytes(by_manifest)
    _write_checksums(path_root, map_files, by_manifest)
    return js_task_ref, js_order_ref, js_manifest


def _make_envelope(path_outbound: Path, path_envelope: Path,
                   opt_override: dict | None = None) -> None:
    map_files = {}
    for path_file in sorted(path_outbound.rglob("*")):
        if path_file.is_file():
            map_files[str(path_file.relative_to(path_outbound)).replace("\\", "/")] = (
                path_file.read_bytes().decode("utf-8"))
    if opt_override:
        map_files.update(opt_override)
    js_manifest = json.loads(map_files["manifest.json"]) if "manifest.json" in map_files else {}
    path_envelope.write_bytes(_pretty({
        "transfer_id": js_manifest.get("transfer_id", "issue-20261126-001"),
        "status": "issued",
        "created_at": js_manifest.get("created_at"),
        "manifest_sha256": _sha(map_files["manifest.json"].encode("utf-8"))
        if "manifest.json" in map_files else None,
        "manifest": js_manifest,
        "files": map_files,
    }))


def _run(*args: str) -> int:
    return admin_cli.main(["collection", *args])


def test_unpack_issue_exact_bytes_and_tamper(tmp_path, capsys):
    path_src = tmp_path / "issued"
    path_src.mkdir()
    _make_outbound(path_src)
    path_envelope = tmp_path / "envelope.json"
    _make_envelope(path_src, path_envelope)
    path_out = tmp_path / "unpacked"

    assert _run("unpack-issue", "--envelope", str(path_envelope),
                "--output", str(path_out), "--json") == 0
    for path_file in sorted(path_src.rglob("*")):
        if path_file.is_file():
            str_rel = path_file.relative_to(path_src)
            assert (path_out / str_rel).read_bytes() == path_file.read_bytes()

    capsys.readouterr()
    assert _run("verify", "--input", str(path_out), "--direction", "outbound",
                "--json") == 0
    js_report = json.loads(capsys.readouterr().out.strip())
    assert js_report["valid"] is True
    assert js_report["direction"] == "outbound"
    js_manifest = json.loads((path_out / "manifest.json").read_text("utf-8"))
    assert js_manifest["collection_task_ref"]["sha256"] != _sha(
        (path_out / "tasks" / "task.json").read_bytes())
    assert js_manifest["execution_order_ref"]["sha256"] != _sha(
        (path_out / "orders" / "order.json").read_bytes())

    # 精确字节的任一改动都必须被大小/SHA 核验抓住。
    (path_out / "tasks" / "task.json").write_bytes(
        (path_out / "tasks" / "task.json").read_bytes() + b"\n")
    capsys.readouterr()
    assert _run("verify", "--input", str(path_out), "--json") == 1
    js_bad = json.loads(capsys.readouterr().out.strip())
    assert js_bad["valid"] is False
    assert {js["code"] for js in js_bad["issues"]} & {"SIZE_MISMATCH", "HASH_MISMATCH"}

    # 重复 unpack 到已存在目录必须拒绝覆盖。
    capsys.readouterr()
    assert _run("unpack-issue", "--envelope", str(path_envelope),
                "--output", str(path_out), "--json") == 1
    assert any(js["code"] == "OUTPUT_EXISTS"
               for js in json.loads(capsys.readouterr().out.strip())["issues"])


def test_unpack_accepts_server_canonical_issue_shape(tmp_path, capsys):
    """对齐 server ctBuildTaskFile/ctBuildOrderFile：内嵌 ref 而非文件字节摘要。"""

    js_task_req = {
        "schema_version": 1,
        "collection_task_id": "collect-demo-20261126-003",
        "project_id": "p" * 32,
        "revision": 1,
        "task_id": "pick_cup",
        "scene_id": "table_01",
        "instruction": "抓住杯子",
        "owner_id": "owner-1",
        "target_count": 3,
        "reason": "补采",
    }
    js_task_ref = {"collection_task_id": js_task_req["collection_task_id"],
                   "revision": 1, "sha256": _sha(_canonical(js_task_req))}
    js_task_file = {
        "schema_version": 1,
        "project_id": js_task_req["project_id"],
        "collection_task_id": js_task_req["collection_task_id"],
        "revision": 1,
        "ref": js_task_ref,
        "task_id": js_task_req["task_id"],
        "scene_id": js_task_req["scene_id"],
        "instruction": js_task_req["instruction"],
        "owner_id": js_task_req["owner_id"],
        "target_count": js_task_req["target_count"],
        "reason": js_task_req["reason"],
        "created_at": "2026-11-26T07:00:00Z",
        "confirmed_at": "2026-11-26T07:10:00Z",
    }
    by_task = _canonical(js_task_file)
    js_order_req = {
        "schema_version": 1,
        "project_id": js_task_req["project_id"],
        "collection_task_id": js_task_req["collection_task_id"],
        "collection_task_ref_sha256": js_task_ref["sha256"],
        "execution_order_id": "collect-order-20261126-c",
        "revision": 1,
        "operator_id": "operator_001",
        "robot_id": "robot_007",
        "allocated_count": 3,
        "planned_start_at": None,
        "planned_end_at": None,
        "created_at": "2026-11-26T07:20:00Z",
    }
    js_order_ref = {"execution_order_id": js_order_req["execution_order_id"],
                    "revision": 1, "sha256": _sha(_canonical(js_order_req))}
    js_order_file = {
        "schema_version": 1,
        "project_id": js_order_req["project_id"],
        "collection_task_id": js_order_req["collection_task_id"],
        "execution_order_id": js_order_req["execution_order_id"],
        "revision": 1,
        "ref": js_order_ref,
        "collection_task_ref": js_task_ref,
        "operator_id": js_order_req["operator_id"],
        "robot_id": js_order_req["robot_id"],
        "allocated_count": js_order_req["allocated_count"],
        "planned_start_at": None,
        "planned_end_at": None,
        "status": "open",
        "created_at": js_order_req["created_at"],
    }
    by_order = _canonical(js_order_file)
    map_files = {"tasks/task.json": by_task, "orders/order.json": by_order}
    js_manifest = {
        "schema_version": 1,
        "direction": "outbound",
        "transfer_id": "issue-20261126-003",
        "created_at": "2026-11-26T08:00:00Z",
        "collection_task_ref": js_task_ref,
        "execution_order_ref": js_order_ref,
        "files": [{"path": str_rel, "size_bytes": len(by_data), "sha256": _sha(by_data)}
                  for str_rel, by_data in sorted(map_files.items())],
        "episodes": [],
    }
    by_manifest = _canonical(js_manifest)
    path_src = tmp_path / "server-issued"
    for str_rel, by_data in map_files.items():
        path_file = path_src.joinpath(*str_rel.split("/"))
        path_file.parent.mkdir(parents=True, exist_ok=True)
        path_file.write_bytes(by_data)
    (path_src / "manifest.json").write_bytes(by_manifest)
    _write_checksums(path_src, map_files, by_manifest)
    path_envelope = tmp_path / "server-envelope.json"
    _make_envelope(path_src, path_envelope)
    path_out = tmp_path / "server-unpacked"

    capsys.readouterr()
    assert _run("unpack-issue", "--envelope", str(path_envelope),
                "--output", str(path_out), "--json") == 0
    js_out_manifest = json.loads((path_out / "manifest.json").read_text("utf-8"))
    assert js_out_manifest["collection_task_ref"] == js_task_ref
    assert js_out_manifest["execution_order_ref"] == js_order_ref
    assert js_task_ref["sha256"] != _sha(by_task)
    assert js_order_ref["sha256"] != _sha(by_order)


def test_unpack_rejects_malicious_path_before_create(tmp_path):
    path_src = tmp_path / "issued"
    path_src.mkdir()
    _make_outbound(path_src)
    path_envelope = tmp_path / "envelope.json"
    _make_envelope(path_src, path_envelope,
                   {"../escape.json": "{}"})
    path_out = tmp_path / "unpacked"
    assert _run("unpack-issue", "--envelope", str(path_envelope),
                "--output", str(path_out)) == 1
    assert not path_out.exists()

    _make_envelope(path_src, path_envelope, {"/absolute.json": "{}"})
    assert _run("unpack-issue", "--envelope", str(path_envelope),
                "--output", str(path_out)) == 1
    assert not path_out.exists()


def test_verify_rejects_extra_file_symlink_and_uppercase_checksums(tmp_path):
    path_root = tmp_path / "return-like"
    path_root.mkdir()
    _make_outbound(path_root)

    (path_root / "raw").mkdir()
    (path_root / "raw" / "episode.hdf5").write_bytes(b"not-declared")
    js_report = collection.verify_directory(path_root, "outbound")
    assert js_report["valid"] is False
    assert any(js["code"] == "UNLISTED_FILE" for js in js_report["issues"])

    (path_root / "raw" / "episode.hdf5").unlink()
    (path_root / "raw" / "link.hdf5").symlink_to(path_root / "tasks" / "task.json")
    js_report = collection.verify_directory(path_root, "outbound")
    assert js_report["valid"] is False
    assert any(js["code"] == "PATH_UNSAFE" for js in js_report["issues"])

    (path_root / "raw" / "link.hdf5").unlink()
    str_checksums = (path_root / "checksums.sha256").read_text("utf-8")
    (path_root / "checksums.sha256").write_text(
        str_checksums.upper().replace("MANIFEST.JSON", "manifest.json")
        .replace("TASKS/TASK.JSON", "tasks/task.json")
        .replace("ORDERS/ORDER.JSON", "orders/order.json"), "utf-8")
    js_report = collection.verify_directory(path_root, "outbound")
    assert js_report["valid"] is False
    assert any(js["code"] == "INVALID_CHECKSUMS" for js in js_report["issues"])

    # transfer_id 网关语法在 outbound/return 清单上都生效。
    path_bad = tmp_path / "bad-id"
    path_bad.mkdir()
    _make_outbound(path_bad, str_transfer_id="bad/../id")
    js_report = collection.verify_directory(path_bad, "outbound")
    assert js_report["valid"] is False
    assert any(js["code"] == "INVALID_REFERENCE" for js in js_report["issues"])


def test_pack_return_passthrough_and_exact_descriptor_bytes(tmp_path, capsys):
    path_outbound = tmp_path / "issued"
    path_outbound.mkdir()
    js_task_ref, js_order_ref, js_out_manifest = _make_outbound(path_outbound)
    path_episode = tmp_path / "attempt-000001.json"
    by_episode = ("{\r\n  \"schema_version\": 1,"
                  "  \"episode_id\": \"robot_007/batch-a/attempt-000001\","
                  "  \"collection_task_ref\": " + json.dumps(js_task_ref, ensure_ascii=False) +
                  ",\r\n  \"execution_order_ref\": " + json.dumps(js_order_ref, ensure_ascii=False) +
                  ",\r\n  \"task\": \"抓住杯子 🫙\","
                  "  \"recording_status\": \"saved\"\r\n}\r\n").encode("utf-8")
    path_episode.write_bytes(by_episode)
    path_events = tmp_path / "events.jsonl"
    path_events.write_text("\n".join([
        json.dumps({"schema_version": 1,
                    "record_id": "collect-order-20261126-a/received/1",
                    "producer": {"component": "robot_007/collection", "version": "v1"},
                    "event_seq": 1, "event_type": "received",
                    "occurred_at": "2026-11-26T08:01:00Z",
                    "operator_id": "operator_001", "robot_id": "robot_007",
                    "execution_order_ref": js_order_ref}, ensure_ascii=False),
        json.dumps({"schema_version": 1,
                    "record_id": "collect-order-20261126-a/reported-done/2",
                    "producer": {"component": "robot_007/collection", "version": "v1"},
                    "event_seq": 2, "event_type": "reported_done",
                    "occurred_at": "2026-11-26T09:00:00Z",
                    "operator_id": "operator_001", "robot_id": "robot_007",
                    "execution_order_ref": js_order_ref}, ensure_ascii=False),
    ]) + "\n", encoding="utf-8")
    path_return = tmp_path / "returned"

    capsys.readouterr()
    assert _run("pack-return", "--input", str(path_outbound),
                "--episode", str(path_episode), "--events", str(path_events),
                "--transfer-id", "return-20261126-001",
                "--created-at", "2026-11-26T10:00:00Z",
                "--output", str(path_return), "--json") == 0
    assert json.loads(capsys.readouterr().out.strip())["valid"] is True

    js_manifest = json.loads((path_return / "manifest.json").read_text("utf-8"))
    assert js_manifest["schema_version"] == 1
    assert js_manifest["direction"] == "return"
    assert js_manifest["outbound_transfer_id"] == js_out_manifest["transfer_id"]
    assert js_manifest["collection_task_ref"] == js_task_ref
    assert js_manifest["execution_order_ref"] == js_order_ref
    assert js_manifest["episodes"][0]["episode_id"] == \
        "robot_007/batch-a/attempt-000001"
    assert [js["event_type"] for js in js_manifest["execution_events"]] == \
        ["received", "reported_done"]
    assert (path_return / js_manifest["episodes"][0]["path"]).read_bytes() == by_episode

    capsys.readouterr()
    assert _run("verify", "--input", str(path_return), "--direction", "return",
                "--json") == 0
    assert json.loads(capsys.readouterr().out.strip())["valid"] is True

    # 篡改 Episode 描述字节后，return 目录核验失败。
    (path_return / js_manifest["episodes"][0]["path"]).write_bytes(
        (path_return / js_manifest["episodes"][0]["path"]).read_bytes() + b" ")
    assert _run("verify", "--input", str(path_return), "--direction", "return",
                "--json") == 1


def test_pack_return_rejects_duplicate_event_and_cross_ref(tmp_path):
    path_outbound = tmp_path / "issued"
    path_outbound.mkdir()
    js_task_ref, js_order_ref, _ = _make_outbound(path_outbound)
    path_episode = tmp_path / "attempt.json"
    path_episode.write_text(json.dumps({
        "schema_version": 1,
        "episode_id": "robot_007/batch-a/attempt-000001",
        "collection_task_ref": js_task_ref,
        "execution_order_ref": js_order_ref,
    }), encoding="utf-8")
    js_event = {
        "schema_version": 1,
        "record_id": "order-a/received/1",
        "producer": {"component": "robot_007/collection", "version": "v1"},
        "event_seq": 1, "event_type": "received",
        "occurred_at": "2026-11-26T08:01:00Z",
        "operator_id": "operator_001", "robot_id": "robot_007",
        "execution_order_ref": js_order_ref,
    }
    path_events = tmp_path / "events.json"
    path_events.write_text(json.dumps([js_event, js_event]), encoding="utf-8")

    assert _run("pack-return", "--input", str(path_outbound),
                "--episode", str(path_episode), "--events", str(path_events),
                "--transfer-id", "return-20261126-002",
                "--created-at", "2026-11-26T10:00:00Z",
                "--output", str(tmp_path / "returned-dup")) == 1
    assert not (tmp_path / "returned-dup").exists()

    path_bad_episode = tmp_path / "attempt-bad.json"
    js_bad = {
        "schema_version": 1,
        "episode_id": "robot_007/batch-a/attempt-000002",
        "collection_task_ref": js_task_ref,
        "execution_order_ref": {**js_order_ref, "revision": 9},
    }
    path_bad_episode.write_text(json.dumps(js_bad), encoding="utf-8")
    assert _run("pack-return", "--input", str(path_outbound),
                "--episode", str(path_bad_episode),
                "--transfer-id", "return-20261126-003",
                "--created-at", "2026-11-26T10:00:00Z",
                "--output", str(tmp_path / "returned-bad")) == 1
    assert not (tmp_path / "returned-bad").exists()


def test_pack_return_enforces_server_execution_event_limit(tmp_path):
    path_outbound = tmp_path / "issued"
    path_outbound.mkdir()
    _, js_order_ref, _ = _make_outbound(path_outbound)
    path_events = tmp_path / "events.json"
    js_event = {
        "producer": {"component": "recorder", "version": "1"},
        "event_type": "received",
        "occurred_at": "2026-11-26T08:01:00Z",
        "operator_id": "operator_001",
        "robot_id": "robot_007",
        "execution_order_ref": js_order_ref,
    }
    v_events = [{**js_event, "record_id": f"recorder/{n}", "event_seq": n}
                for n in range(1, 258)]

    def pack(n_count):
        path_events.write_text(json.dumps(v_events[:n_count]), encoding="utf-8")
        path_output = tmp_path / f"return-{n_count}"
        n_result = _run("pack-return", "--input", str(path_outbound),
                        "--events", str(path_events), "--transfer-id", f"return-{n_count}",
                        "--created-at", "2026-11-26T10:00:00Z", "--output", str(path_output))
        return n_result, path_output

    n_result, path_output = pack(256)
    assert n_result == 0
    assert len(json.loads((path_output / "manifest.json").read_bytes())["execution_events"]) == 256
    n_result, path_output = pack(257)
    assert n_result == 1
    assert not path_output.exists()


def test_pack_return_rejects_tampered_outbound(tmp_path):
    path_outbound = tmp_path / "issued"
    path_outbound.mkdir()
    _make_outbound(path_outbound)
    (path_outbound / "tasks" / "task.json").write_bytes(
        (path_outbound / "tasks" / "task.json").read_bytes().replace(
            b"pick_cup", b"pick_plate"))
    path_episode = tmp_path / "attempt.json"
    path_episode.write_text(json.dumps({"schema_version": 1,
                                       "episode_id": "a/b/attempt-1"}),
                            encoding="utf-8")
    assert _run("pack-return", "--input", str(path_outbound),
                "--episode", str(path_episode),
                "--transfer-id", "return-20261126-004",
                "--created-at", "2026-11-26T10:00:00Z",
                "--output", str(tmp_path / "returned")) == 1
    assert not (tmp_path / "returned").exists()


def test_explicit_requirements_require_embedded_refs(tmp_path):
    """显式 --task/--order 没有内嵌 ref 时必须拒绝，绝不按文件字节补算业务摘要。"""

    js_task_ref = {"collection_task_id": "collect-demo-20261126-002",
                   "revision": 1, "sha256": "d" * 64}
    path_task = tmp_path / "task.json"
    path_task.write_bytes(_pretty({
        "schema_version": 1,
        "collection_task_id": js_task_ref["collection_task_id"],
        "revision": 1,
        "task_id": "pick_cup",
        "scene_id": "table_01",
    }))
    path_order = tmp_path / "order.json"
    path_order.write_bytes(_pretty({
        "schema_version": 1,
        "collection_task_id": js_task_ref["collection_task_id"],
        "execution_order_id": "collect-order-20261126-b",
        "revision": 1,
        "collection_task_ref": js_task_ref,
        "operator_id": "operator_001",
        "robot_id": "robot_007",
    }))
    path_episode = tmp_path / "attempt.json"
    path_episode.write_text(json.dumps({"schema_version": 1,
                                       "episode_id": "a/b/attempt-1"}),
                            encoding="utf-8")
    assert _run("pack-return", "--task", str(path_task), "--order", str(path_order),
                "--outbound-transfer-id", "issue-20261126-001",
                "--episode", str(path_episode),
                "--transfer-id", "return-20261126-005",
                "--created-at", "2026-11-26T10:00:00Z",
                "--output", str(tmp_path / "returned-no-ref")) == 1
    assert not (tmp_path / "returned-no-ref").exists()

    # 补上显式内嵌 ref 后可打包；ref.sha256 仍不等于文件实际字节的 SHA-256。
    js_order_ref = {"execution_order_id": "collect-order-20261126-b",
                    "revision": 1, "sha256": "e" * 64}
    js_task = json.loads(path_task.read_text("utf-8"))
    js_task["ref"] = js_task_ref
    path_task.write_bytes(_pretty(js_task))
    js_order = json.loads(path_order.read_text("utf-8"))
    js_order["ref"] = js_order_ref
    path_order.write_bytes(_pretty(js_order))
    path_out = tmp_path / "returned-with-ref"
    assert _run("pack-return", "--task", str(path_task), "--order", str(path_order),
                "--outbound-transfer-id", "issue-20261126-001",
                "--episode", str(path_episode),
                "--transfer-id", "return-20261126-006",
                "--created-at", "2026-11-26T10:00:00Z",
                "--output", str(path_out), "--json") == 0
    js_manifest = json.loads((path_out / "manifest.json").read_text("utf-8"))
    assert js_manifest["collection_task_ref"] == js_task_ref
    assert js_manifest["execution_order_ref"] == js_order_ref
    assert js_task_ref["sha256"] != _sha(path_task.read_bytes())
    assert js_order_ref["sha256"] != _sha(path_order.read_bytes())


def test_verify_rejects_mismatched_embedded_refs_with_valid_bytes(tmp_path):
    """文件字节与 checksums 全部自洽，但内嵌业务 ref 交叉不一致仍必须拒绝。"""

    path_outbound = tmp_path / "issued"
    path_outbound.mkdir()
    js_task_ref, js_order_ref, _ = _make_outbound(path_outbound)
    by_task = (path_outbound / "tasks" / "task.json").read_bytes()
    js_order = json.loads((path_outbound / "orders" / "order.json").read_text("utf-8"))
    # 保持执行单自身 ref 不变，只把它对任务固定引用的声明改成另一个摘要。
    js_order["collection_task_ref"] = {**js_task_ref, "sha256": "c" * 64}
    by_order = _pretty(js_order)
    (path_outbound / "orders" / "order.json").write_bytes(by_order)

    js_manifest = json.loads((path_outbound / "manifest.json").read_text("utf-8"))
    for js_entry in js_manifest["files"]:
        if js_entry["path"] == "orders/order.json":
            js_entry["size_bytes"] = len(by_order)
            js_entry["sha256"] = _sha(by_order)
    by_manifest = _pretty(js_manifest)
    (path_outbound / "manifest.json").write_bytes(by_manifest)
    _write_checksums(path_outbound, {"tasks/task.json": by_task,
                                     "orders/order.json": by_order}, by_manifest)
    # 先确认字节/摘要全部一致，失败只能来自内嵌 ref 交叉校验。
    js_report = collection.verify_directory(path_outbound, "outbound")
    assert js_report["valid"] is False
    assert any(js["code"] == "INVALID_REFERENCE" for js in js_report["issues"])
    assert not any(js["code"] in {"SIZE_MISMATCH", "HASH_MISMATCH", "INVALID_CHECKSUMS"}
                   for js in js_report["issues"])
    assert js_order_ref["sha256"] != _sha(by_order)


def test_pack_return_cancel_request_id_exact_legacy_and_validation(tmp_path, capsys):
    path_outbound = tmp_path / "issued"
    path_outbound.mkdir()
    _, js_order_ref, _ = _make_outbound(path_outbound)
    js_event = {
        "schema_version": 1,
        "record_id": "collect-order-20261126-a/cancel-received/2",
        "producer": {"component": "robot_007/collection", "version": "v1"},
        "event_seq": 2, "event_type": "cancel_received",
        "occurred_at": "2026-11-26T09:00:00Z",
        "operator_id": "operator_001", "robot_id": "robot_007",
        "execution_order_ref": js_order_ref,
        "cancel_request_id": "cancel-20261126-001",
    }
    path_events = tmp_path / "events.jsonl"
    path_events.write_text(json.dumps(js_event) + "\n", encoding="utf-8")
    path_return = tmp_path / "returned-cancel"
    assert _run("pack-return", "--input", str(path_outbound),
                "--events", str(path_events),
                "--transfer-id", "return-20261126-010",
                "--created-at", "2026-11-26T10:00:00Z",
                "--output", str(path_return), "--json") == 0
    capsys.readouterr()
    js_manifest = json.loads((path_return / "manifest.json").read_text("utf-8"))
    assert js_manifest["execution_events"][0]["cancel_request_id"] == \
        "cancel-20261126-001"
    assert collection.verify_directory(path_return, "return")["valid"] is True

    # legacy cancel_received 没有 ID：保持缺失，不补造。
    js_legacy = {key: value for key, value in js_event.items()
                 if key != "cancel_request_id"}
    path_events.write_text(json.dumps(js_legacy) + "\n", encoding="utf-8")
    path_legacy = tmp_path / "returned-cancel-legacy"
    assert _run("pack-return", "--input", str(path_outbound),
                "--events", str(path_events),
                "--transfer-id", "return-20261126-011",
                "--created-at", "2026-11-26T10:00:00Z",
                "--output", str(path_legacy), "--json") == 0
    capsys.readouterr()
    js_legacy_manifest = json.loads((path_legacy / "manifest.json").read_text("utf-8"))
    assert "cancel_request_id" not in js_legacy_manifest["execution_events"][0]

    for js_bad, str_name in (
            ({**js_event, "cancel_request_id": "bad/id"}, "returned-bad-id"),
            ({**js_event, "event_type": "received"}, "returned-bad-type")):
        path_events.write_text(json.dumps(js_bad) + "\n", encoding="utf-8")
        path_bad = tmp_path / str_name
        assert _run("pack-return", "--input", str(path_outbound),
                    "--events", str(path_events),
                    "--transfer-id", "return-20261126-012",
                    "--created-at", "2026-11-26T10:00:00Z",
                    "--output", str(path_bad)) == 1
        assert not path_bad.exists()
    capsys.readouterr()


def _reported_done_event(js_order_ref: dict, **overrides) -> dict:
    js_event = {
        "schema_version": 1,
        "record_id": "collect-order-20261126-a/reported-done/2",
        "producer": {"component": "robot_007/collection", "version": "v1"},
        "event_seq": 2,
        "event_type": "reported_done",
        "occurred_at": "2026-11-26T09:00:00Z",
        "operator_id": "operator_001",
        "robot_id": "robot_007",
        "execution_order_ref": js_order_ref,
        "reported_attempt_count": 3,
        "reported_saved_count": 2,
        "coverage": "complete",
        "attempt_ids": [
            "robot_007/batch-a/attempt-000001",
            "robot_007/batch-a/attempt-000002",
            "robot_007/batch-a/attempt-000003",
        ],
    }
    js_event.update(overrides)
    return js_event


def test_pack_return_reported_done_summary_exact_roundtrip(tmp_path):
    path_outbound = tmp_path / "issued"
    path_outbound.mkdir()
    _, js_order_ref, _ = _make_outbound(path_outbound)
    path_events = tmp_path / "events.json"

    js_event = _reported_done_event(js_order_ref)
    path_events.write_text(json.dumps([js_event]), encoding="utf-8")
    path_return = tmp_path / "returned-summary"
    assert _run("pack-return", "--input", str(path_outbound),
                "--events", str(path_events),
                "--transfer-id", "return-20261126-020",
                "--created-at", "2026-11-26T10:00:00Z",
                "--output", str(path_return), "--json") == 0
    js_manifest = json.loads((path_return / "manifest.json").read_text("utf-8"))
    js_out = js_manifest["execution_events"][0]
    # 固定字段投影不增不减：schema_version 由事件契约隐式，其余逐字保留。
    assert js_out == {key: value for key, value in js_event.items()
                      if key != "schema_version"}
    assert js_out["reported_attempt_count"] == 3
    assert js_out["reported_saved_count"] == 2
    assert js_out["coverage"] == "complete"
    assert js_out["attempt_ids"] == js_event["attempt_ids"]
    assert collection.verify_directory(path_return, "return")["valid"] is True

    # 0/0 是合法声明；缺省 attempt_ids 时保持缺失，不补造 identity。
    js_zero = _reported_done_event(
        js_order_ref, record_id="collect-order-20261126-a/reported-done/3",
        event_seq=3, reported_attempt_count=0, reported_saved_count=0,
        coverage="complete")
    js_zero.pop("attempt_ids")
    path_events.write_text(json.dumps([js_zero]), encoding="utf-8")
    path_zero = tmp_path / "returned-zero"
    assert _run("pack-return", "--input", str(path_outbound),
                "--events", str(path_events),
                "--transfer-id", "return-20261126-021",
                "--created-at", "2026-11-26T10:00:00Z",
                "--output", str(path_zero), "--json") == 0
    js_zero_out = json.loads((path_zero / "manifest.json").read_text("utf-8"))[
        "execution_events"][0]
    assert js_zero_out["reported_attempt_count"] == 0
    assert js_zero_out["reported_saved_count"] == 0
    assert "attempt_ids" not in js_zero_out

    # partial 允许只列出部分 identity，不得因长度不足而补造。
    js_partial = _reported_done_event(
        js_order_ref, record_id="collect-order-20261126-a/reported-done/4",
        event_seq=4, reported_saved_count=1, coverage="partial",
        attempt_ids=["robot_007/batch-a/attempt-000001"])
    path_events.write_text(json.dumps([js_partial]), encoding="utf-8")
    path_partial = tmp_path / "returned-partial"
    assert _run("pack-return", "--input", str(path_outbound),
                "--events", str(path_events),
                "--transfer-id", "return-20261126-022",
                "--created-at", "2026-11-26T10:00:00Z",
                "--output", str(path_partial), "--json") == 0
    js_partial_out = json.loads(
        (path_partial / "manifest.json").read_text("utf-8"))["execution_events"][0]
    assert js_partial_out["coverage"] == "partial"
    assert js_partial_out["attempt_ids"] == ["robot_007/batch-a/attempt-000001"]


def test_pack_return_rejects_bad_reported_done_summary(tmp_path):
    path_outbound = tmp_path / "issued"
    path_outbound.mkdir()
    _, js_order_ref, _ = _make_outbound(path_outbound)
    path_events = tmp_path / "events.json"
    v_bad = [
        ("wrong-status",
         _reported_done_event(js_order_ref, event_type="received")),
        ("saved-over-attempt",
         _reported_done_event(js_order_ref, reported_attempt_count=2,
                              reported_saved_count=3,
                              attempt_ids=["a", "b"])),
        ("negative-attempt",
         _reported_done_event(js_order_ref, reported_attempt_count=-1,
                              reported_saved_count=0, attempt_ids=[])),
        ("non-integer-attempt",
         _reported_done_event(js_order_ref, reported_attempt_count=3.5,
                              attempt_ids=["a", "b", "c"])),
        ("bad-coverage",
         _reported_done_event(js_order_ref, coverage="unknown")),
        ("complete-length-mismatch",
         _reported_done_event(js_order_ref, attempt_ids=["a", "b"])),
        ("duplicate-ids",
         _reported_done_event(js_order_ref, attempt_ids=["a", "a", "b"])),
        ("ids-not-list",
         _reported_done_event(js_order_ref, attempt_ids="a")),
        ("ids-non-string",
         _reported_done_event(js_order_ref, attempt_ids=["a", "b", 3])),
        ("id-too-long",
         _reported_done_event(js_order_ref,
                              attempt_ids=["a" * 257, "b", "c"])),
        ("id-control-char",
         _reported_done_event(js_order_ref,
                              attempt_ids=["a\x01b", "b", "c"])),
        ("ids-too-many",
         _reported_done_event(
             js_order_ref, reported_attempt_count=513,
             reported_saved_count=0,
             attempt_ids=[f"attempt-{n_index:04d}" for n_index in range(513)])),
    ]
    for n_index, (str_label, js_event) in enumerate(v_bad):
        path_events.write_text(json.dumps([js_event]), encoding="utf-8")
        path_bad = tmp_path / f"bad-{str_label}"
        assert _run(
            "pack-return", "--input", str(path_outbound),
            "--events", str(path_events),
            "--transfer-id", f"return-20261126-{30 + n_index:03d}",
            "--created-at", "2026-11-26T10:00:00Z",
            "--output", str(path_bad)) == 1, str_label
        assert not path_bad.exists(), str_label


def test_pack_return_reported_done_supersedes_exact_roundtrip(tmp_path):
    """显式报告替换 ID 必须逐字透传；invalid/自身/非 reported_done 必须拒绝。"""

    path_outbound = tmp_path / "issued"
    path_outbound.mkdir()
    _, js_order_ref, _ = _make_outbound(path_outbound)
    path_events = tmp_path / "events.json"

    # 文档与引擎示例中的 report 身份包含 '/'，不是 transfer_id 语法；必须按业务 ID
    # （1..256 字节、无控制字符）原样透传，而不是被 CLI 误判为非法路径。
    js_event = _reported_done_event(
        js_order_ref,
        record_id="collect-order-20261126-a/reported-done/3",
        event_seq=3,
        supersedes_report_id="collect-order-20261126-a/reported-done/2")
    path_events.write_text(json.dumps([js_event]), encoding="utf-8")
    path_return = tmp_path / "returned-supersede"
    assert _run(
        "pack-return", "--input", str(path_outbound),
        "--events", str(path_events),
        "--transfer-id", "return-20261126-040",
        "--created-at", "2026-11-26T10:00:00Z",
        "--output", str(path_return), "--json") == 0
    js_out = json.loads((path_return / "manifest.json").read_text("utf-8"))[
        "execution_events"][0]
    assert js_out == {key: value for key, value in js_event.items()
                      if key != "schema_version"}
    assert js_out["supersedes_report_id"] == \
        "collect-order-20261126-a/reported-done/2"
    assert collection.verify_directory(path_return, "return")["valid"] is True

    v_bad = [
        # 汇总字段（含仅 supersedes）只允许 reported_done。
        ("supersedes-non-reported",
         {**_reported_done_event(js_order_ref), "event_type": "received"}),
        # 不能指向事件自身。
        ("supersedes-self",
         _reported_done_event(
             js_order_ref,
             supersedes_report_id="collect-order-20261126-a/reported-done/2")),
        # 非字符串、空串、控制字符与超长都必须拒绝。
        ("supersedes-non-string",
         _reported_done_event(js_order_ref, supersedes_report_id=3)),
        ("supersedes-empty",
         _reported_done_event(js_order_ref, supersedes_report_id="")),
        ("supersedes-control-char",
         _reported_done_event(js_order_ref,
                              supersedes_report_id="report/\x01id")),
        ("supersedes-too-long",
         _reported_done_event(js_order_ref, supersedes_report_id="a" * 257)),
        # 只有 supersedes 而缺少三个计数/覆盖字段：汇总不完整。
        ("supersedes-without-counts", {
            key: value for key, value in _reported_done_event(
                js_order_ref,
                supersedes_report_id="collect-order-20261126-a/reported-done/1"
            ).items()
            if key not in ("reported_attempt_count", "reported_saved_count",
                           "coverage", "attempt_ids")}),
    ]
    for n_index, (str_label, js_event) in enumerate(v_bad):
        path_events.write_text(json.dumps([js_event]), encoding="utf-8")
        path_bad = tmp_path / f"bad-supersedes-{str_label}"
        assert _run(
            "pack-return", "--input", str(path_outbound),
            "--events", str(path_events),
            "--transfer-id", f"return-20261126-{50 + n_index:03d}",
            "--created-at", "2026-11-26T10:00:00Z",
            "--output", str(path_bad)) == 1, str_label
        assert not path_bad.exists(), str_label
