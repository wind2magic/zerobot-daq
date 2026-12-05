"""collection pack-capture / publish-capture focused tests.

只用合成文件与本机 HTTP；不运行机器人、不推断未知来源。
"""

from __future__ import annotations

import hashlib
import json
import threading
from concurrent.futures import ThreadPoolExecutor
from datetime import datetime, timezone
from pathlib import Path
from types import SimpleNamespace
from uuid import uuid4

import pytest
import requests

from sp_admin import cli as admin_cli
from sp_admin import collection as collection_tool
from sp_admin import collection_capture
from test_collection_handover_cli import _make_outbound
from sp_client.client import StorageClient
from sp_client.models import BlobRef

_ROUTE = "/v1/collection-tasks"


def _sha(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def _pretty(js_value) -> bytes:
    return (json.dumps(js_value, indent=2, sort_keys=True, ensure_ascii=False)
            + "\n").encode("utf-8")


def _make_capture_source(tmp_path: Path, *, b_saved: bool = True,
                         b_include_not_saved: bool = False,
                         js_task_ref=None, js_order_ref=None,
                         task_id: str = "pick_cup", scene_id: str = "table_01",
                         instruction: str = "抓住杯子",
                         operator_id: str = "operator_001",
                         robot_id: str = "robot_007",
                         batch_id: str = "batch-20261126-001",
                         started_at: str = "2026-11-26T08:00:00Z",
                         marked_at: str = "2026-11-26T08:02:00Z",
                         n_raw_bytes: int = 0):
    path_src = tmp_path / "physical"
    path_src.mkdir(parents=True, exist_ok=True)
    js_task_ref = js_task_ref or {"collection_task_id": "collect-demo-20261126-001",
                                  "revision": 1, "sha256": "a" * 64}
    js_order_ref = js_order_ref or {"execution_order_id": "collect-order-20261126-a",
                                    "revision": 1, "sha256": "b" * 64}
    map_files = {}
    v_facts_episodes = []
    map_episode_ids = {}
    map_paths = {}
    js_event = {
        "schema_version": 1,
        "record_id": f"{js_order_ref['execution_order_id']}/received/1",
        "producer": {"component": f"{robot_id}/collection", "version": "v1"},
        "event_seq": 1, "event_type": "received",
        "occurred_at": started_at,
        "operator_id": operator_id, "robot_id": robot_id,
        "execution_order_ref": js_order_ref,
    }
    if b_saved:
        str_raw = "raw/attempt-000001.hdf5"
        str_prov = "provenance/attempt-000001.json"
        str_control = "control/attempt-000001.jsonl"
        str_attempt = "episodes/attempt-000001.json"
        by_raw = (b"\x89HDF\r\n\x1a\n" + b"physical-capture-bytes"
                  + b"\x00" * n_raw_bytes)
        by_control = b'{"control":"teleop_only","seq":1}\n'
        str_episode = f"{robot_id}/{batch_id}/attempt-000001"
        js_prov = {
            "schema_version": 1,
            "episode_id": str_episode,
            "collection_batch_id": batch_id,
            "task_id": task_id,
            "scene_id": scene_id,
            "instruction": instruction,
            "operator_id": operator_id,
            "robot_id": robot_id,
            "started_at": started_at,
            "recording_status": "saved",
            "outcome": "success",
            "outcome_source": "operator",
            "marked_by": operator_id,
            "marked_at": marked_at,
            "source_group_id": _sha(by_raw),
            "collection_task_ref": js_task_ref,
            "execution_order_ref": js_order_ref,
            "control": {
                "mode": "teleop_only", "coverage": "complete",
                "autonomous_intervals": 0, "takeover_count": 0,
                "evidence_ref": {"path": str_control, "sha256": _sha(by_control)},
            },
        }
        by_prov = _pretty(js_prov)
        js_attempt = {
            "schema_version": 1,
            "episode_id": str_episode,
            "collection_batch_id": batch_id,
            "task_id": task_id,
            "scene_id": scene_id,
            "started_at": started_at,
            "recording_status": "saved",
            "operator_id": operator_id,
            "robot_id": robot_id,
            "instruction": instruction,
            "source_group_id": _sha(by_raw),
            "collection_task_ref": js_task_ref,
            "execution_order_ref": js_order_ref,
            # 故意不写 package pin：publish-capture 只从已验证的包补 original/provenance_ref。
        }
        by_attempt = _pretty(js_attempt)
        map_files.update({str_raw: by_raw, str_prov: by_prov,
                          str_control: by_control, str_attempt: by_attempt})
        v_facts_episodes.append({
            "episode_id": str_episode,
            "recording_status": "saved", "raw_path": str_raw,
            "provenance_path": str_prov, "control_path": str_control,
            "attempt_path": str_attempt,
        })
        map_episode_ids["saved"] = str_episode
        map_paths.update({"raw": str_raw, "provenance": str_prov,
                          "control": str_control, "attempt": str_attempt})
    if not b_saved or b_include_not_saved:
        str_ns_attempt = ("episodes/attempt-000002.json" if b_saved
                          else "episodes/attempt-000001.json")
        str_ns_episode = (f"{robot_id}/{batch_id}/attempt-000002" if b_saved
                          else f"{robot_id}/{batch_id}/attempt-000001")
        js_ns_attempt = {
            "schema_version": 1,
            "episode_id": str_ns_episode,
            "collection_batch_id": batch_id,
            "task_id": task_id,
            "scene_id": scene_id,
            "started_at": started_at,
            "recording_status": "not_saved",
            "operator_id": operator_id,
            "robot_id": robot_id,
            "instruction": instruction,
            "collection_task_ref": js_task_ref,
            "execution_order_ref": js_order_ref,
        }
        map_files[str_ns_attempt] = _pretty(js_ns_attempt)
        v_facts_episodes.append({
            "episode_id": str_ns_episode,
            "recording_status": "not_saved", "attempt_path": str_ns_attempt,
        })
        map_episode_ids["not_saved"] = str_ns_episode
        map_paths["not_saved_attempt"] = str_ns_attempt
    for str_rel, by_data in map_files.items():
        path_file = path_src.joinpath(*str_rel.split("/"))
        path_file.parent.mkdir(parents=True, exist_ok=True)
        path_file.write_bytes(by_data)
    path_facts = tmp_path / "facts.json"
    path_facts.write_bytes(_pretty({
        "schema_version": 1,
        "episodes": v_facts_episodes,
        "execution_events": [js_event],
    }))
    path_outbound = tmp_path / "outbound"
    path_outbound.mkdir()
    _make_outbound(path_outbound)
    js_out_manifest = json.loads((path_outbound / "manifest.json").read_text("utf-8"))
    return SimpleNamespace(
        source=path_src, facts=path_facts, outbound=path_outbound,
        manifest=js_out_manifest, map_files=map_files,
        task_ref=js_out_manifest["collection_task_ref"],
        order_ref=js_out_manifest["execution_order_ref"],
        episode_ids=map_episode_ids, paths=map_paths,
    )


def _pack(fixture, tmp_path: Path, str_name: str = "capture",
          str_transfer_id: str = "capture-20261126-001",
          str_created_at: str = "2026-11-26T10:00:00Z") -> Path:
    path_out = tmp_path / str_name
    rc = admin_cli.main([
        "collection", "pack-capture", "--outbound", str(fixture.outbound),
        "--facts", str(fixture.facts), "--source", str(fixture.source),
        "--output", str(path_out), "--transfer-id", str_transfer_id,
        "--created-at", str_created_at, "--json",
    ])
    assert rc == 0
    return path_out


def test_pack_capture_roundtrip_exact_bytes_and_no_credentials(tmp_path, capsys):
    fixture = _make_capture_source(tmp_path, b_saved=True)
    path_capture = _pack(fixture, tmp_path)
    js_report = json.loads(capsys.readouterr().out.strip())
    assert js_report["valid"] is True
    js_manifest = json.loads((path_capture / "manifest.json").read_text("utf-8"))
    assert js_manifest["kind"] == "collection_capture"
    assert js_manifest["collection_task_ref"] == fixture.task_ref
    assert js_manifest["execution_order_ref"] == fixture.order_ref
    assert {entry["path"] for entry in js_manifest["files"]} == set(fixture.map_files)
    for str_rel, by_data in fixture.map_files.items():
        assert (path_capture / str_rel).read_bytes() == by_data
    for str_key in ("token", "password", "authorization"):
        assert str_key not in json.dumps(js_manifest).lower()

    capsys.readouterr()
    assert collection_capture.verify_capture_directory(path_capture)["valid"] is True

    (path_capture / "unknown.bin").write_bytes(b"not-selected")
    js_extra = collection_capture.verify_capture_directory(path_capture)
    assert js_extra["valid"] is False
    assert any(item["code"] == "UNLISTED_FILE" for item in js_extra["issues"])
    (path_capture / "unknown.bin").unlink()

    # 物理字节任一变化都必须让整个便携目录核验失败。
    path_raw = path_capture / "raw" / "attempt-000001.hdf5"
    path_raw.write_bytes(path_raw.read_bytes() + b"x")
    js_bad = collection_capture.verify_capture_directory(path_capture)
    assert js_bad["valid"] is False
    assert any(item["code"] in {"HASH_MISMATCH", "SIZE_MISMATCH"}
               for item in js_bad["issues"])


def test_pack_capture_rejects_malicious_paths_duplicates_and_not_saved_raw(tmp_path):
    fixture = _make_capture_source(tmp_path, b_saved=True)
    js_facts = json.loads(fixture.facts.read_text("utf-8"))

    path_bad = tmp_path / "bad"
    js_facts["episodes"][0]["raw_path"] = "../escape.hdf5"
    fixture.facts.write_bytes(_pretty(js_facts))
    rc = admin_cli.main([
        "collection", "pack-capture", "--outbound", str(fixture.outbound),
        "--facts", str(fixture.facts), "--source", str(fixture.source),
        "--output", str(path_bad), "--transfer-id", "capture-20261126-002",
        "--created-at", "2026-11-26T10:00:00Z",
    ])
    assert rc == 1
    assert not path_bad.exists()

    # 恢复 facts，改用符号链接源文件。
    js_facts = json.loads(fixture.facts.read_text("utf-8"))
    js_facts["episodes"][0]["raw_path"] = "raw/attempt-000001.hdf5"
    fixture.facts.write_bytes(_pretty(js_facts))
    path_link = fixture.source / "raw" / "linked.hdf5"
    path_link.symlink_to(fixture.source / "raw" / "attempt-000001.hdf5")
    js_facts["episodes"][0]["raw_path"] = "raw/linked.hdf5"
    fixture.facts.write_bytes(_pretty(js_facts))
    rc = admin_cli.main([
        "collection", "pack-capture", "--outbound", str(fixture.outbound),
        "--facts", str(fixture.facts), "--source", str(fixture.source),
        "--output", str(path_bad), "--transfer-id", "capture-20261126-003",
        "--created-at", "2026-11-26T10:00:00Z",
    ])
    assert rc == 1
    assert not path_bad.exists()

    # 同一路径被多个角色重复选择必须拒绝。
    fixture_dup = _make_capture_source(tmp_path / "dup", b_saved=True)
    js_facts = json.loads(fixture_dup.facts.read_text("utf-8"))
    js_facts["episodes"][0]["attempt_path"] = js_facts["episodes"][0]["provenance_path"]
    fixture_dup.facts.write_bytes(_pretty(js_facts))
    rc = admin_cli.main([
        "collection", "pack-capture", "--outbound", str(fixture_dup.outbound),
        "--facts", str(fixture_dup.facts), "--source", str(fixture_dup.source),
        "--output", str(tmp_path / "dup-out"), "--transfer-id", "capture-20261126-005",
        "--created-at", "2026-11-26T10:00:00Z",
    ])
    assert rc == 1
    assert not (tmp_path / "dup-out").exists()

    # not_saved 声明 raw_path 必须拒绝。
    fixture_ns = _make_capture_source(tmp_path / "ns", b_saved=False)
    js_facts = json.loads(fixture_ns.facts.read_text("utf-8"))
    js_facts["episodes"][0]["raw_path"] = "raw/fake.hdf5"
    fixture_ns.facts.write_bytes(_pretty(js_facts))
    rc = admin_cli.main([
        "collection", "pack-capture", "--outbound", str(fixture_ns.outbound),
        "--facts", str(fixture_ns.facts), "--source", str(fixture_ns.source),
        "--output", str(tmp_path / "ns-out"), "--transfer-id", "capture-20261126-004",
        "--created-at", "2026-11-26T10:00:00Z",
    ])
    assert rc == 1
    assert not (tmp_path / "ns-out").exists()


def test_publish_capture_not_saved_bypasses_raw_package(fake_server, tmp_path, capsys):
    fixture = _make_capture_source(tmp_path, b_saved=False)
    path_capture = _pack(fixture, tmp_path, "capture-ns")
    path_state = tmp_path / "state"
    capsys.readouterr()
    rc = admin_cli.main([
        "collection", "publish-capture", "--input", str(path_capture),
        "--state-dir", str(path_state), "--endpoint", fake_server.endpoint,
        "--project", "p" * 32, "--token", "test-token", "--json",
    ])
    assert rc == 0, capsys.readouterr().err
    js_result = json.loads(capsys.readouterr().out.strip())
    assert js_result["valid"] is True
    assert js_result["capture_package"] is None
    assert js_result["artifact"]["path"] == "manifest.json"
    with fake_server.state.mtx:
        assert len(fake_server.state.packages) == 1
        js_pkg = next(iter(fake_server.state.packages.values()))
        js_version = next(iter(js_pkg["versions"].values()))
        v_entries = js_version["manifest"]["entries"]
    assert [entry["path"] for entry in v_entries] == sorted(
        entry["path"] for entry in v_entries)
    assert any(entry["path"] == "manifest.json" and entry["role"] == "raw"
               for entry in v_entries)
    assert not any(entry["path"].endswith(".hdf5") for entry in v_entries)
    assert not any(request["path"].endswith("/returns")
                   for request in fake_server.state.requests)

    # 同 scope 重跑必须复用已发布 artifact，不新建包。
    capsys.readouterr()
    assert admin_cli.main([
        "collection", "publish-capture", "--input", str(path_capture),
        "--state-dir", str(path_state), "--endpoint", fake_server.endpoint,
        "--project", "p" * 32, "--token", "test-token", "--json",
    ]) == 0
    js_again = json.loads(capsys.readouterr().out.strip())
    assert js_again["artifact"] == js_result["artifact"]
    with fake_server.state.mtx:
        assert len(fake_server.state.packages) == 1


class _FlakyClient:
    def __init__(self) -> None:
        self.endpoint = "http://127.0.0.1:9"
        self.project = "p" * 32
        self.packages: list[str] = []
        self.version_keys: list[str] = []
        self.fail_version_once = True
        self.manifest_digests: dict[str, int] = {}

    def upload_file(self, path_file, *, opt_idempotency_key=None, **kwargs):
        by_data = Path(path_file).read_bytes()
        return BlobRef(str_blob_id=_sha(by_data)[:32],
                       n_size=len(by_data), str_sha256=_sha(by_data))

    def create_package(self, *, opt_idempotency_key=None):
        str_pkg = _sha((opt_idempotency_key or "").encode())[:32]
        self.packages.append(str_pkg)
        return SimpleNamespace(str_package_id=str_pkg, n_version=0)

    def create_version(self, str_package_id, n_expected_parent_version,
                       opt_note=None, opt_source=None, *, opt_idempotency_key=None):
        self.version_keys.append(opt_idempotency_key or "")
        if self.fail_version_once:
            self.fail_version_once = False
            raise RuntimeError("injected create_version failure")
        return SimpleNamespace(n_version=1, str_package_id=str_package_id)

    def set_manifest(self, str_package_id, n_version, js_manifest):
        str_digest = _sha(json.dumps(js_manifest, sort_keys=True,
                                     separators=(",", ":")).encode())
        self.manifest_digests[str_package_id] = n_version
        return SimpleNamespace(str_manifest_digest=str_digest)

    def publish_version(self, str_package_id, n_version, str_manifest_digest,
                        *, opt_idempotency_key=None):
        return SimpleNamespace(str_package_id=str_package_id, n_version=n_version)


def test_publish_capture_retry_reuses_package_and_keys(tmp_path):
    fixture = _make_capture_source(tmp_path, b_saved=True)
    path_capture = _pack(fixture, tmp_path, "capture-retry")
    client = _FlakyClient()
    path_state = tmp_path / "state-retry"
    with pytest.raises(RuntimeError):
        collection_capture.publish_capture(
            path_capture, path_state, opt_client=client,
            n_recovery_ttl_seconds=60)
    assert len(client.packages) == 1
    assert client.version_keys
    str_first_pkg = client.packages[0]
    str_first_key = client.version_keys[0]

    js_result = collection_capture.publish_capture(
        path_capture, path_state, opt_client=client, n_recovery_ttl_seconds=60)
    assert js_result["valid"] is True
    assert client.packages[0] == str_first_pkg
    assert client.version_keys[1] == str_first_key
    assert len(client.packages) == 2  # capture + return

    path_changed = _pack(fixture, tmp_path, "capture-changed",
                         str_created_at="2026-11-26T10:01:00Z")
    n_version_calls = len(client.version_keys)
    with pytest.raises(collection_capture.CaptureToolError, match="清单摘要发生变化"):
        collection_capture.publish_capture(path_changed, path_state, opt_client=client)
    assert len(client.packages) == 2
    assert len(client.version_keys) == n_version_calls


def test_publish_capture_expired_unknown_creation_stops(tmp_path):
    fixture = _make_capture_source(tmp_path, b_saved=True)
    path_capture = _pack(fixture, tmp_path, "capture-expired")
    client = _FlakyClient()
    path_state = tmp_path / "state-expired"
    with pytest.raises(RuntimeError):
        collection_capture.publish_capture(
            path_capture, path_state, opt_client=client,
            n_recovery_ttl_seconds=60)
    path_journal = next((path_state / "collection_capture").glob("*.json"))
    js_journal = json.loads(path_journal.read_text("utf-8"))
    assert js_journal["ttl_seconds"] == 60
    js_journal["packages"]["capture"]["started_at"] -= 3600
    path_journal.write_text(json.dumps(js_journal), encoding="utf-8")
    n_versions = len(client.version_keys)
    # 即使重放时把 --recovery-ttl-seconds 调大，也只能使用持久化的 60 秒。
    with pytest.raises(collection_capture.CaptureToolError) as exc_info:
        collection_capture.publish_capture(
            path_capture, path_state, opt_client=client,
            n_recovery_ttl_seconds=10000)
    assert "TTL" in str(exc_info.value) or "超" in str(exc_info.value)
    assert len(client.version_keys) == n_versions


def test_publish_capture_rejects_same_transfer_changed_bytes_and_facts(tmp_path):
    fixture = _make_capture_source(tmp_path, b_saved=True)
    path_capture = _pack(fixture, tmp_path, "capture-identity-base")
    client = _FlakyClient()
    client.fail_version_once = False
    path_state = tmp_path / "state-identity"
    first = collection_capture.publish_capture(path_capture, path_state,
                                               opt_client=client)
    assert first["valid"] is True
    n_packages = len(client.packages)
    n_versions = len(client.version_keys)

    # 同一 endpoint/project/transfer，raw 字节不同 -> manifest SHA 不同，必须同一日志拒绝。
    fixture_bytes = _make_capture_source(tmp_path / "changed-bytes",
                                         b_saved=True, n_raw_bytes=7)
    path_bytes = _pack(fixture_bytes, tmp_path, "capture-identity-bytes")
    with pytest.raises(collection_capture.CaptureToolError,
                       match="清单摘要发生变化"):
        collection_capture.publish_capture(path_bytes, path_state, opt_client=client)
    assert len(client.packages) == n_packages
    assert len(client.version_keys) == n_versions

    # 同一物理字节但 facts 执行事件变化 -> manifest SHA 不同，同样拒绝。
    fixture_facts = _make_capture_source(tmp_path / "changed-facts", b_saved=True)
    js_facts = json.loads(fixture_facts.facts.read_text("utf-8"))
    js_facts["execution_events"].append({
        **js_facts["execution_events"][0],
        "record_id": "collect-order-20261126-a/reported-done/2",
        "event_seq": 2, "event_type": "reported_done",
    })
    fixture_facts.facts.write_bytes(_pretty(js_facts))
    path_facts = _pack(fixture_facts, tmp_path, "capture-identity-facts")
    with pytest.raises(collection_capture.CaptureToolError,
                       match="清单摘要发生变化"):
        collection_capture.publish_capture(path_facts, path_state, opt_client=client)
    assert len(client.packages) == n_packages
    assert len(client.version_keys) == n_versions

    # 清单字节未变但持久化 refs 被改成另一份：必须在任何上传前拒绝。
    path_journal = next((path_state / "collection_capture").glob("*.json"))
    js_journal = json.loads(path_journal.read_text("utf-8"))
    js_journal["collection_task_ref"]["sha256"] = "f" * 64
    path_journal.write_text(json.dumps(js_journal), encoding="utf-8")
    with pytest.raises(collection_capture.CaptureToolError, match="固定引用"):
        collection_capture.publish_capture(path_capture, path_state, opt_client=client)
    assert len(client.packages) == n_packages
    assert len(client.version_keys) == n_versions


def test_publish_capture_concurrent_runs_serialize_on_identity_lock(fake_server, tmp_path):
    fixture = _make_capture_source(tmp_path, b_saved=True)
    path_capture = _pack(fixture, tmp_path, "capture-concurrent")
    path_state = tmp_path / "state-concurrent"
    barrier = threading.Barrier(2)

    def _run(n_index: int):
        barrier.wait(timeout=10)
        with StorageClient(fake_server.endpoint, "test-token",
                           str_project="p" * 32,
                           path_state_dir=str(tmp_path / f"client-{n_index}")) as client:
            return collection_capture.publish_capture(
                path_capture, path_state, opt_client=client,
                str_endpoint=fake_server.endpoint, str_project="p" * 32)

    with ThreadPoolExecutor(max_workers=2) as ex:
        v_results = [fut.result(timeout=60) for fut in
                     [ex.submit(_run, 0), ex.submit(_run, 1)]]
    assert all(item["valid"] is True for item in v_results)
    assert v_results[0]["artifact"] == v_results[1]["artifact"]
    with fake_server.state.mtx:
        assert len(fake_server.state.packages) == 2


def test_publish_capture_rejects_legacy_journal_same_identity(tmp_path):
    fixture = _make_capture_source(tmp_path, b_saved=True)
    path_capture = _pack(fixture, tmp_path, "capture-legacy")
    path_state = tmp_path / "state-legacy"
    path_dir = path_state / "collection_capture"
    path_dir.mkdir(parents=True)
    js_capture = json.loads((path_capture / "manifest.json").read_text("utf-8"))
    (path_dir / "legacy.json").write_text(json.dumps({
        "schema_version": 1,
        "endpoint": "http://127.0.0.1:9",
        "project_id": "p" * 32,
        "transfer_id": js_capture["transfer_id"],
    }), encoding="utf-8")
    client = _FlakyClient()
    client.fail_version_once = False
    with pytest.raises(collection_capture.CaptureToolError, match="旧版"):
        collection_capture.publish_capture(path_capture, path_state, opt_client=client)
    assert client.packages == []


def test_pack_capture_cancel_request_id_exact_and_validation(tmp_path, capsys):
    fixture = _make_capture_source(tmp_path, b_saved=False)
    js_facts = json.loads(fixture.facts.read_text("utf-8"))
    js_facts["execution_events"] = [{
        **js_facts["execution_events"][0],
        "record_id": "collect-order-20261126-a/cancel-received/2",
        "event_seq": 2, "event_type": "cancel_received",
        "cancel_request_id": "cancel-20261126-001",
    }]
    fixture.facts.write_bytes(_pretty(js_facts))
    path_capture = _pack(fixture, tmp_path, "capture-cancel")
    capsys.readouterr()
    js_manifest = json.loads((path_capture / "manifest.json").read_text("utf-8"))
    assert js_manifest["execution_events"][0]["cancel_request_id"] == \
        "cancel-20261126-001"

    # legacy cancel_received 不补造 ID。
    js_facts["execution_events"][0].pop("cancel_request_id")
    fixture.facts.write_bytes(_pretty(js_facts))
    path_legacy = _pack(fixture, tmp_path, "capture-cancel-legacy")
    capsys.readouterr()
    js_legacy = json.loads((path_legacy / "manifest.json").read_text("utf-8"))
    assert "cancel_request_id" not in js_legacy["execution_events"][0]

    # 非 cancel_received 携带 ID、或 ID 不合法都必须拒绝。
    for js_bad, str_out in (({
            **js_facts["execution_events"][0], "event_type": "received",
            "cancel_request_id": "cancel-20261126-001"}, "capture-bad-type"),
            ({**js_facts["execution_events"][0],
              "cancel_request_id": "bad/id"}, "capture-bad-id")):
        fixture.facts.write_bytes(_pretty({
            "schema_version": 1, "episodes": js_facts["episodes"],
            "execution_events": [js_bad],
        }))
        path_out = tmp_path / str_out
        assert admin_cli.main([
            "collection", "pack-capture", "--outbound", str(fixture.outbound),
            "--facts", str(fixture.facts), "--source", str(fixture.source),
            "--output", str(path_out), "--transfer-id", "capture-20261126-001",
            "--created-at", "2026-11-26T10:00:00Z",
        ]) == 1
        assert not path_out.exists()
    capsys.readouterr()


def test_pack_capture_reported_done_summary_exact_and_validation(tmp_path, capsys):
    fixture = _make_capture_source(tmp_path, b_saved=False)
    js_facts = json.loads(fixture.facts.read_text("utf-8"))
    js_facts["execution_events"] = [{
        **js_facts["execution_events"][0],
        "record_id": "collect-order-20261126-a/reported-done/2",
        "event_seq": 2, "event_type": "reported_done",
        "reported_attempt_count": 4,
        "reported_saved_count": 3,
        "coverage": "complete",
        "attempt_ids": ["attempt-1", "attempt-2", "attempt-3", "attempt-4"],
    }]
    fixture.facts.write_bytes(_pretty(js_facts))
    path_capture = _pack(fixture, tmp_path, "capture-report")
    capsys.readouterr()
    js_manifest = json.loads((path_capture / "manifest.json").read_text("utf-8"))
    js_event = js_manifest["execution_events"][0]
    assert js_event["reported_attempt_count"] == 4
    assert js_event["reported_saved_count"] == 3
    assert js_event["coverage"] == "complete"
    assert js_event["attempt_ids"] == ["attempt-1", "attempt-2", "attempt-3",
                                       "attempt-4"]

    # saved>attempt、coverage=unknown、非 reported_done 携带汇总都必须拒绝。
    for js_bad, str_out in (
            ({**js_facts["execution_events"][0], "reported_saved_count": 5},
             "capture-bad-saved"),
            ({**js_facts["execution_events"][0], "coverage": "unknown"},
             "capture-bad-coverage"),
            ({**js_facts["execution_events"][0], "event_type": "received"},
             "capture-bad-summary-type")):
        fixture.facts.write_bytes(_pretty({
            "schema_version": 1, "episodes": js_facts["episodes"],
            "execution_events": [js_bad],
        }))
        path_out = tmp_path / str_out
        assert admin_cli.main([
            "collection", "pack-capture", "--outbound", str(fixture.outbound),
            "--facts", str(fixture.facts), "--source", str(fixture.source),
            "--output", str(path_out), "--transfer-id", "capture-20261126-001",
            "--created-at", "2026-11-26T10:00:00Z",
        ]) == 1
        assert not path_out.exists()
    capsys.readouterr()


def test_publish_capture_rejects_upload_sha_mismatch(tmp_path):
    fixture = _make_capture_source(tmp_path, b_saved=True)
    path_capture = _pack(fixture, tmp_path, "capture-upload-mismatch")

    class _BadUploadClient(_FlakyClient):
        def upload_file(self, path_file, *, opt_idempotency_key=None, **kwargs):
            blob = super().upload_file(path_file)
            return BlobRef(str_blob_id=blob.str_blob_id, n_size=blob.n_size,
                           str_sha256="f" * 64)

    client = _BadUploadClient()
    with pytest.raises(collection_capture.CaptureToolError):
        collection_capture.publish_capture(
            path_capture, tmp_path / "state-upload-mismatch", opt_client=client)
    assert client.packages == []


def test_publish_capture_rejects_tamper_before_upload(tmp_path):
    fixture = _make_capture_source(tmp_path, b_saved=True)
    path_capture = _pack(fixture, tmp_path, "capture-tamper")
    (path_capture / "raw" / "attempt-000001.hdf5").write_bytes(b"tampered")
    client = _FlakyClient()
    with pytest.raises(collection_capture.CaptureToolError):
        collection_capture.publish_capture(
            path_capture, tmp_path / "state-tamper", opt_client=client)
    assert client.packages == []


def test_publish_capture_real_storageclient_publication(tmp_path, capsys):
    import sp_server

    sp_server.server_bin_or_skip()
    path_root = tmp_path / "server"
    str_project = sp_server.bootstrap_project("capture-real", path_root)
    str_token = sp_server.issue_token(str_project, path_root, b_write=True)
    proc, str_endpoint = sp_server.launch_distributed_server(
        path_root, str_log_tag="sp-capture-real")
    try:
        fixture = _make_capture_source(tmp_path, b_saved=True)
        path_capture = _pack(fixture, tmp_path, "capture-real")
        capsys.readouterr()
        path_state = tmp_path / "state-real"
        rc = admin_cli.main([
            "collection", "publish-capture", "--input", str(path_capture),
            "--state-dir", str(path_state), "--endpoint", str_endpoint,
            "--project", str_project, "--token", str_token, "--json",
        ])
        assert rc == 0
        js_result = json.loads(capsys.readouterr().out.strip())
        assert js_result["valid"] is True
        assert js_result["transfer_id"] == "capture-20261126-001"
        assert js_result["artifact"]["path"] == "manifest.json"
        artifact = js_result["artifact"]
        assert artifact["path"] == "manifest.json"
        assert js_result["capture_package"] is not None

        with StorageClient(str_endpoint, str_token, str_project=str_project,
                           path_state_dir=str(tmp_path / "verify-client")) as client:
            js_capture = client.get_version(
                js_result["capture_package"]["package_id"],
                js_result["capture_package"]["version"])
            assert js_capture.str_state == "PUBLISHED"
            map_capture_entries = {entry["path"]: entry
                                   for entry in (js_capture.opt_manifest or {}).get("entries", [])}
            assert map_capture_entries["raw/attempt-000001.hdf5"]["role"] == "raw"
            assert map_capture_entries["provenance/attempt-000001.json"]["role"] == "auxiliary"
            assert map_capture_entries["control/attempt-000001.jsonl"]["role"] == "auxiliary"
            assert map_capture_entries["raw/attempt-000001.hdf5"]["sha256"] == _sha(
                fixture.map_files["raw/attempt-000001.hdf5"])

            js_return = client.get_version(artifact["package_id"], artifact["version"])
            assert js_return.str_state == "PUBLISHED"
            map_return_entries = {entry["path"]: entry
                                  for entry in (js_return.opt_manifest or {}).get("entries", [])}
            assert map_return_entries["manifest.json"]["role"] == "raw"
            assert map_return_entries["checksums.sha256"]["role"] == "auxiliary"
            path_manifest = tmp_path / "downloaded-return-manifest.json"
            client.download_blob(map_return_entries["manifest.json"]["blob_id"],
                                 path_manifest)
            by_manifest = path_manifest.read_bytes()
            assert _sha(by_manifest) == artifact["sha256"]
            js_manifest = json.loads(by_manifest)
            assert js_manifest["collection_task_ref"] == fixture.task_ref
            assert js_manifest["execution_order_ref"] == fixture.order_ref
            assert len(js_manifest["episodes"]) == 1
            path_episode = tmp_path / "downloaded-episode.json"
            entry_episode = map_return_entries[js_manifest["episodes"][0]["path"]]
            client.download_blob(entry_episode["blob_id"], path_episode)
            js_episode = json.loads(path_episode.read_bytes())
            assert js_episode["original"]["package_id"] == \
                js_result["capture_package"]["package_id"]
            assert js_episode["provenance_ref"]["package_id"] == \
                js_result["capture_package"]["package_id"]
            assert "derived" not in js_episode
            assert "qualification" not in js_episode

            # 同 scope 重跑：不新增包。
            n_before = len(client.list_packages().v_items)
            js_again = collection_capture.publish_capture(
                path_capture, path_state, opt_client=client,
                str_endpoint=str_endpoint, str_project=str_project)
            assert js_again["artifact"] == artifact
            assert len(client.list_packages().v_items) == n_before == 2
    finally:
        sp_server.terminate(proc)


def _pack_rc(fixture, path_out: Path) -> int:
    return admin_cli.main([
        "collection", "pack-capture", "--outbound", str(fixture.outbound),
        "--facts", str(fixture.facts), "--source", str(fixture.source),
        "--output", str(path_out), "--transfer-id", "capture-20261126-001",
        "--created-at", "2026-11-26T10:00:00Z",
    ])


def test_pack_capture_rejects_missing_or_conflicting_actual_provenance(tmp_path):
    # provenance 缺少实际人员：不得靠描述文件/目录猜补。
    fixture = _make_capture_source(tmp_path / "missing-operator", b_saved=True)
    path_prov = fixture.source / fixture.paths["provenance"]
    js_prov = json.loads(path_prov.read_text("utf-8"))
    js_prov.pop("operator_id")
    path_prov.write_bytes(_pretty(js_prov))
    path_out = tmp_path / "missing-operator-out"
    assert _pack_rc(fixture, path_out) == 1
    assert not path_out.exists()

    # 描述文件与 provenance 的 instruction 冲突。
    fixture = _make_capture_source(tmp_path / "conflict-instruction", b_saved=True)
    path_attempt = fixture.source / fixture.paths["attempt"]
    js_attempt = json.loads(path_attempt.read_text("utf-8"))
    js_attempt["instruction"] = "另一个指令"
    path_attempt.write_bytes(_pretty(js_attempt))
    path_out = tmp_path / "conflict-instruction-out"
    assert _pack_rc(fixture, path_out) == 1
    assert not path_out.exists()

    # provenance 与描述文件互相一致，但人员不是执行单实际绑定的人。
    fixture = _make_capture_source(tmp_path / "wrong-operator", b_saved=True)
    for str_key in ("provenance", "attempt"):
        path_doc = fixture.source / fixture.paths[str_key]
        js_doc = json.loads(path_doc.read_text("utf-8"))
        js_doc["operator_id"] = "operator_other"
        if str_key == "provenance":
            js_doc["marked_by"] = "operator_other"
        path_doc.write_bytes(_pretty(js_doc))
    path_out = tmp_path / "wrong-operator-out"
    assert _pack_rc(fixture, path_out) == 1
    assert not path_out.exists()

    # 未保存尝试缺少引擎必需的实际字段。
    fixture = _make_capture_source(tmp_path / "ns-missing", b_saved=False)
    path_attempt = fixture.source / fixture.paths["not_saved_attempt"]
    js_attempt = json.loads(path_attempt.read_text("utf-8"))
    js_attempt.pop("instruction")
    path_attempt.write_bytes(_pretty(js_attempt))
    path_out = tmp_path / "ns-missing-out"
    assert _pack_rc(fixture, path_out) == 1
    assert not path_out.exists()


def test_pack_capture_requires_attempt_and_verify_blocks_missing(tmp_path, capsys):
    fixture = _make_capture_source(tmp_path / "no-attempt", b_saved=True)
    js_facts = json.loads(fixture.facts.read_text("utf-8"))
    js_facts["episodes"][0].pop("attempt_path")
    fixture.facts.write_bytes(_pretty(js_facts))
    path_out = tmp_path / "no-attempt-out"
    assert _pack_rc(fixture, path_out) == 1
    assert not path_out.exists()

    # 便携清单若被删掉 attempt_path，verify 与 publish 都必须在任何上传前拒绝。
    fixture = _make_capture_source(tmp_path / "tamper-attempt", b_saved=True)
    path_capture = _pack(fixture, tmp_path, "capture-tamper-attempt")
    path_manifest = path_capture / "manifest.json"
    js_manifest = json.loads(path_manifest.read_text("utf-8"))
    js_manifest["episodes"][0].pop("attempt_path")
    path_manifest.write_bytes(_pretty(js_manifest))
    js_report = collection_capture.verify_capture_directory(path_capture)
    assert js_report["valid"] is False
    assert any(item["code"] == "INVALID_CAPTURE_MANIFEST"
               and "attempt" in item["message"]
               for item in js_report["issues"])
    client = _FlakyClient()
    with pytest.raises(collection_capture.CaptureToolError):
        collection_capture.publish_capture(
            path_capture, tmp_path / "state-tamper-attempt", opt_client=client)
    assert client.packages == []
    assert client.version_keys == []
    capsys.readouterr()


_PASSWORD = "capture-e2e-password"


def _login(str_endpoint: str, str_user: str, str_project: str) -> dict:
    res = requests.post(f"{str_endpoint}/v1/auth/login", timeout=15, json={
        "username": str_user, "password": _PASSWORD, "client": "program",
    })
    assert res.status_code == 200, res.text
    headers = {"Authorization": f"Bearer {res.json()['session_token']}"}
    res = requests.post(f"{str_endpoint}/v1/auth/project", timeout=15,
                        headers=headers, json={"project_id": str_project})
    assert res.status_code == 200, res.text
    return headers


@pytest.fixture
def collection_server(tmp_path):
    import sp_server

    sp_server.server_bin_or_skip()
    str_project = sp_server.bootstrap_project("capture-e2e", tmp_path)
    sp_server.bootstrap_user("capture-admin", _PASSWORD, [(str_project, True)],
                             tmp_path, b_admin=True)
    str_token = sp_server.issue_token(str_project, tmp_path, b_write=True)
    proc, str_endpoint = sp_server.launch_distributed_server(
        tmp_path, map_extra_env={"WEB_LOGIN_RATE_LIMIT_COUNT": "1000"},
        str_log_tag="sp-capture-e2e")
    try:
        yield SimpleNamespace(root=tmp_path, endpoint=str_endpoint,
                              project=str_project, token=str_token,
                              headers=_login(str_endpoint, "capture-admin", str_project))
    finally:
        sp_server.terminate(proc)


def _collect_post(server, str_suffix, js_body, *, n_status=200, str_key=None):
    headers = {**server.headers, "Idempotency-Key": str_key or uuid4().hex}
    res = requests.post(server.endpoint + _ROUTE + str_suffix, headers=headers,
                        json=js_body, timeout=30)
    assert res.status_code == n_status, (str_suffix, res.status_code, res.text)
    return res.json()


def _collect_act(server, js_task, str_action, **fields):
    return _collect_post(server, f"/{js_task['collection_task_id']}/{str_action}", {
        "expected_state_version": js_task["state_version"], **fields,
    })


def _assign_capture_task(server, str_key: str):
    task = _collect_post(server, "", {
        "task_id": "pick_cup", "scene_id": "table_01",
        "instruction": "抓住杯子", "owner_id": "collector-lead",
        "target_count": 1, "reason": "采集端真实批次验收",
    }, n_status=201, str_key=str_key)
    task = _collect_act(server, task, "confirm")
    return _collect_act(server, task, "orders", operator_id="operator-one",
                        robot_id="robot-one", allocated_count=1)


def test_real_capture_pack_publish_return_admissions_and_replay(
        collection_server, tmp_path, capsys):
    """真实签发 outbound -> pack-capture -> publish-capture -> POST /returns。

    覆盖 saved + not_saved 的实际准入、交付/待定计数，以及同 scope 重跑不重复建包、
    回执重放不推进任务状态。raw 使用 >8 MiB 真实文件，证明大文件不被描述性上限截断。
    """

    server = collection_server
    task = _assign_capture_task(server, "capture-e2e-task")
    order = task["orders"][0]
    str_suffix = f"/{task['collection_task_id']}"
    outbound = _collect_act(
        server, task, "handovers",
        execution_order_id=order["execution_order_id"],
        transfer_id="outbound-capture-e2e")

    path_envelope = tmp_path / "issue-envelope.json"
    path_envelope.write_text(json.dumps(outbound, ensure_ascii=False), encoding="utf-8")
    path_outbound = tmp_path / "server-outbound"
    js_unpack = collection_tool.unpack_issue_envelope(path_envelope, path_outbound)
    assert js_unpack["valid"] is True, js_unpack

    now = datetime.now(timezone.utc).isoformat(timespec="seconds")
    fixture = _make_capture_source(
        tmp_path, b_saved=True, b_include_not_saved=True,
        js_task_ref=task["ref"], js_order_ref=order["ref"],
        task_id=task["task_id"], scene_id=task["scene_id"],
        instruction=task["instruction"], operator_id=order["operator_id"],
        robot_id=order["robot_id"], batch_id="capture-batch-e2e",
        started_at=now, marked_at=now,
        n_raw_bytes=8 * 1024 * 1024)
    fixture.outbound = path_outbound

    path_capture = _pack(fixture, tmp_path, "capture-real-1",
                         str_created_at=now)
    js_pack = json.loads(capsys.readouterr().out.strip())
    assert js_pack["valid"] is True
    path_raw = path_capture / fixture.paths["raw"]
    assert path_raw.stat().st_size > 8 * 1024 * 1024
    js_capture_manifest = json.loads(
        (path_capture / "manifest.json").read_text("utf-8"))
    map_capture_files = {entry["path"]: entry
                         for entry in js_capture_manifest["files"]}
    assert map_capture_files[fixture.paths["raw"]]["sha256"] == \
        _sha(path_raw.read_bytes())

    path_state = tmp_path / "state-real"
    assert admin_cli.main([
        "collection", "publish-capture", "--input", str(path_capture),
        "--state-dir", str(path_state), "--endpoint", server.endpoint,
        "--project", server.project, "--token", server.token, "--json",
    ]) == 0
    js_publish = json.loads(capsys.readouterr().out.strip())
    assert js_publish["valid"] is True
    artifact = js_publish["artifact"]

    receipt = _collect_post(server, f"{str_suffix}/returns",
                            {"artifact": artifact}, str_key="capture-e2e-return")
    assert receipt["transfer_id"] == "capture-20261126-001"
    map_items = {item["episode_id"]: item for item in receipt["items"]}
    assert map_items[fixture.episode_ids["saved"]]["status"] == "accepted", \
        receipt["items"]
    assert map_items[fixture.episode_ids["not_saved"]]["status"] == "accepted", \
        receipt["items"]

    detail = requests.get(server.endpoint + _ROUTE + str_suffix,
                          headers=server.headers, timeout=15).json()
    counts = detail["counts"]
    assert counts["registered_attempt_count"] == 2
    assert counts["saved_count"] == 1
    assert counts["not_saved_count"] == 1
    assert counts["delivered_count"] == 1
    assert counts["delivery_pending_count"] == 0
    assert counts["pending_count"] == 1
    assert counts["qualified_count"] == 0
    assert detail["target_met"] is False
    map_episodes = {item["episode_id"]: item for item in detail["episodes"]}
    saved_episode = map_episodes[fixture.episode_ids["saved"]]
    assert saved_episode["delivered"] is True
    assert saved_episode["qualification"] == "pending"
    assert saved_episode["operator_id"] == order["operator_id"]
    assert saved_episode["robot_id"] == order["robot_id"]
    assert saved_episode["instruction"] == task["instruction"]
    assert saved_episode["task_id"] == task["task_id"]
    assert saved_episode["scene_id"] == task["scene_id"]
    assert saved_episode["source_group_id"] == _sha(path_raw.read_bytes())
    not_saved_episode = map_episodes[fixture.episode_ids["not_saved"]]
    assert not_saved_episode["delivered"] is False
    assert not_saved_episode["qualification"] == "excluded"
    assert "not_saved" in not_saved_episode["reason_codes"]

    # 同 scope 重跑：重新 pack 出相同清单，publish 复用已发布包，不新增对象。
    path_capture_again = _pack(fixture, tmp_path, "capture-real-2",
                               str_created_at=now)
    assert (path_capture_again / "manifest.json").read_bytes() == \
        (path_capture / "manifest.json").read_bytes()
    capsys.readouterr()
    assert admin_cli.main([
        "collection", "publish-capture", "--input", str(path_capture_again),
        "--state-dir", str(path_state), "--endpoint", server.endpoint,
        "--project", server.project, "--token", server.token, "--json",
    ]) == 0
    js_again = json.loads(capsys.readouterr().out.strip())
    assert js_again["artifact"] == artifact

    with StorageClient(server.endpoint, server.token, str_project=server.project,
                       path_state_dir=tmp_path / "verify-client") as client:
        assert len(client.list_packages().v_items) == 2

    # 回执重放：同一 artifact 不产生第二个回执，也不推进任务状态。
    n_state_version = detail["state_version"]
    replayed = _collect_post(server, f"{str_suffix}/returns",
                             {"artifact": artifact}, str_key="capture-e2e-replay")
    assert replayed["received_at"] == receipt["received_at"]
    assert replayed["items"] == receipt["items"]
    observed = requests.get(server.endpoint + _ROUTE + str_suffix,
                            headers=server.headers, timeout=15).json()
    assert observed["state_version"] == n_state_version
    assert observed["counts"] == counts
    receipt_get = requests.get(server.endpoint + _ROUTE + str_suffix +
                               f"/returns/{receipt['transfer_id']}",
                               headers=server.headers, timeout=15).json()
    assert receipt_get["items"] == receipt["items"]


def _reported_done_fact(js_order_ref: dict, **overrides) -> dict:
    js_event = {
        "schema_version": 1,
        "record_id": f"{js_order_ref['execution_order_id']}/reported-done/2",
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


def test_capture_reported_done_summary_roundtrip_through_publish(
        fake_server, tmp_path, capsys):
    """facts 的计数/覆盖/identity 经 pack-capture -> publish-capture -> pack_return 原样保留。"""

    fixture = _make_capture_source(tmp_path, b_saved=True)
    js_facts = json.loads(fixture.facts.read_text("utf-8"))
    js_reported = _reported_done_fact(
        fixture.order_ref,
        record_id=f"{fixture.order_ref['execution_order_id']}/reported-done/3",
        event_seq=3,
        supersedes_report_id=(
            f"{fixture.order_ref['execution_order_id']}/reported-done/2"))
    js_facts["execution_events"] = [js_facts["execution_events"][0], js_reported]
    fixture.facts.write_bytes(_pretty(js_facts))
    v_expected = [
        {key: value for key, value in js_facts["execution_events"][0].items()
         if key != "schema_version"},
        {key: value for key, value in js_reported.items()
         if key != "schema_version"},
    ]

    path_capture = _pack(fixture, tmp_path, "capture-summary")
    capsys.readouterr()
    js_capture_manifest = json.loads(
        (path_capture / "manifest.json").read_text("utf-8"))
    assert js_capture_manifest["execution_events"] == v_expected
    js_capture_event = js_capture_manifest["execution_events"][1]
    assert js_capture_event["reported_attempt_count"] == 3
    assert js_capture_event["reported_saved_count"] == 2
    assert js_capture_event["coverage"] == "complete"
    assert js_capture_event["attempt_ids"] == js_reported["attempt_ids"]
    assert js_capture_event["supersedes_report_id"] == \
        js_reported["supersedes_report_id"]
    assert collection_capture.verify_capture_directory(path_capture)["valid"] is True

    path_state = tmp_path / "state-summary"
    assert admin_cli.main([
        "collection", "publish-capture", "--input", str(path_capture),
        "--state-dir", str(path_state), "--endpoint", fake_server.endpoint,
        "--project", "p" * 32, "--token", "test-token", "--json",
    ]) == 0
    js_publish = json.loads(capsys.readouterr().out.strip())
    assert js_publish["valid"] is True

    # 找到 return 包的 manifest.json 文件字节，核对其 execution_events 原样透传。
    with fake_server.state.mtx:
        v_package_manifests = [
            js_version["manifest"]
            for js_package in fake_server.state.packages.values()
            for js_version in js_package["versions"].values()
            if js_version.get("manifest")
        ]
        js_return_package = next(
            js_manifest for js_manifest in v_package_manifests
            if any(js_entry["path"] == "manifest.json"
                   for js_entry in js_manifest["entries"]))
        js_entry = next(js_entry for js_entry in js_return_package["entries"]
                        if js_entry["path"] == "manifest.json")
        by_return_manifest = fake_server.state.blobs[js_entry["blob_id"]]
    js_return = json.loads(by_return_manifest)
    assert js_return["direction"] == "return"
    assert js_return["execution_events"] == v_expected
    js_return_event = js_return["execution_events"][1]
    assert js_return_event["reported_attempt_count"] == 3
    assert js_return_event["reported_saved_count"] == 2
    assert js_return_event["coverage"] == "complete"
    assert js_return_event["attempt_ids"] == js_reported["attempt_ids"]
    assert js_return_event["supersedes_report_id"] == \
        js_reported["supersedes_report_id"]


def test_pack_capture_rejects_bad_reported_done_summary(tmp_path, capsys):
    v_bad = [
        ("wrong-status", {"event_type": "received"}),
        ("saved-over-attempt",
         {"reported_attempt_count": 2, "reported_saved_count": 3,
          "attempt_ids": ["a", "b"]}),
        ("negative-attempt",
         {"reported_attempt_count": -1, "reported_saved_count": 0,
          "attempt_ids": []}),
        ("non-integer-attempt",
         {"reported_attempt_count": 3.5, "attempt_ids": ["a", "b", "c"]}),
        ("bad-coverage", {"coverage": "unknown"}),
        ("complete-length-mismatch", {"attempt_ids": ["a", "b"]}),
        ("duplicate-ids", {"attempt_ids": ["a", "a", "b"]}),
        ("ids-not-list", {"attempt_ids": "a"}),
        ("supersedes-non-reported",
         {"event_type": "received",
          "supersedes_report_id":
              "collect-order-20261126-a/reported-done/1"}),
        ("supersedes-self",
         {"supersedes_report_id":
              "collect-order-20261126-a/reported-done/2"}),
        ("supersedes-invalid",
         {"supersedes_report_id": "report/\x01id"}),
        ("supersedes-non-string", {"supersedes_report_id": 3}),
    ]
    for str_label, map_override in v_bad:
        fixture = _make_capture_source(tmp_path / str_label, b_saved=False)
        js_facts = json.loads(fixture.facts.read_text("utf-8"))
        js_facts["execution_events"] = [
            _reported_done_fact(fixture.order_ref, **map_override)]
        fixture.facts.write_bytes(_pretty(js_facts))
        path_out = tmp_path / f"{str_label}-out"
        assert _pack_rc(fixture, path_out) == 1, str_label
        assert not path_out.exists(), str_label

    # 0/0 合法；缺省 attempt_ids 时不得补造 identity。
    fixture = _make_capture_source(tmp_path / "zero", b_saved=False)
    js_facts = json.loads(fixture.facts.read_text("utf-8"))
    js_zero = _reported_done_fact(
        fixture.order_ref, reported_attempt_count=0,
        reported_saved_count=0, coverage="complete")
    js_zero.pop("attempt_ids")
    js_facts["execution_events"] = [js_zero]
    fixture.facts.write_bytes(_pretty(js_facts))
    path_zero = tmp_path / "zero-out"
    assert _pack_rc(fixture, path_zero) == 0
    js_zero_manifest = json.loads(
        (path_zero / "manifest.json").read_text("utf-8"))
    js_zero_event = js_zero_manifest["execution_events"][0]
    assert js_zero_event["reported_attempt_count"] == 0
    assert js_zero_event["reported_saved_count"] == 0
    assert "attempt_ids" not in js_zero_event
    capsys.readouterr()
