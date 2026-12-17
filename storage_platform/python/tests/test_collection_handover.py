"""Real HTTP coverage for an offline issue/return cycle and replay boundaries."""

from concurrent.futures import ThreadPoolExecutor
from datetime import datetime, timezone
import hashlib
import json

import pytest

from sp_admin import collection as collection_tool
from sp_client.client import StorageClient
from test_active_learning_workflow import _fixed_bundle
from test_collection_tasks import _act, _assignment, _attempt, _get, _post, server


def _bytes(doc):
    return (json.dumps(doc, ensure_ascii=False, sort_keys=True) + "\n").encode()


def _hash(data):
    return hashlib.sha256(data).hexdigest()


def _assert_outbound_integrity(bundle, task, order):
    files = {name: text.encode() for name, text in bundle["files"].items()}
    manifest = json.loads(files["manifest.json"])
    assert bundle["manifest"] == manifest
    assert manifest["direction"] == "outbound"
    assert manifest["episodes"] == []
    assert manifest["collection_task_ref"] == task["ref"]
    assert manifest["execution_order_ref"] == order["ref"]
    assert {row["path"] for row in manifest["files"]} == {"tasks/task.json", "orders/order.json"}
    for row in manifest["files"]:
        data = files[row["path"]]
        assert row["size_bytes"] == len(data)
        assert row["sha256"] == _hash(data)
    checksums = dict(line.split("  ", 1)[::-1] for line in files.pop("checksums.sha256").decode().splitlines())
    assert checksums == {path: _hash(data) for path, data in files.items()}


def _publish_return(client, root, outbound, transfer, attempts, *, event=None, corrupt_file=False,
                    tamper_checksums=False, extra_files=None):
    manifest = {
        "schema_version": 1,
        "direction": "return",
        "transfer_id": transfer,
        "created_at": datetime.now(timezone.utc).isoformat(timespec="seconds"),
        "outbound_transfer_id": outbound["transfer_id"],
        "collection_task_ref": outbound["manifest"]["collection_task_ref"],
        "execution_order_ref": outbound["manifest"]["execution_order_ref"],
        "files": [],
        "episodes": [],
        "execution_events": [event] if event else [],
    }
    files = {}
    for n, attempt in enumerate(attempts):
        path = f"episodes/{n}.json"
        data = files[path] = _bytes(attempt)
        digest = _hash(data)
        if corrupt_file and n == 0:
            digest = "f" * 64
        manifest["files"].append({"path": path, "size_bytes": len(data), "sha256": digest})
        manifest["episodes"].append({"episode_id": attempt["episode_id"], "path": path, "sha256": digest})
    files["manifest.json"] = _bytes(manifest)
    checksums = "".join(f"{_hash(data)}  {path}\n" for path, data in sorted(files.items()))
    if tamper_checksums:
        first = "episodes/0.json"
        checksums = checksums.replace(f"{_hash(files[first])}  {first}\n",
                                      f"{'e' * 64}  {first}\n")
    files["checksums.sha256"] = checksums.encode()
    # Undeclared package entries must fail package-closure verification before
    # any manifest or per-episode receipt is written.
    files.update(extra_files or {})
    return _fixed_bundle(client, root, files, "manifest.json")[0]["manifest.json"]


def _receive_event(order):
    return {
        "record_id": "recorder-offline/received/1",
        "producer": {"component": "robot-one/recorder", "version": "1"},
        "event_seq": 1,
        "event_type": "received",
        "occurred_at": datetime.now(timezone.utc).isoformat(timespec="seconds"),
        "operator_id": order["operator_id"],
        "robot_id": order["robot_id"],
        "execution_order_ref": order["ref"],
    }


def _issue(server, task, order, transfer):
    return _act(server, task, "handovers", execution_order_id=order["execution_order_id"], transfer_id=transfer)


def _dir_files(path_root):
    return {str(path.relative_to(path_root)): path.read_bytes()
            for path in sorted(path_root.rglob("*")) if path.is_file()}


def _cli_event_return(client, root, outbound, transfer, events):
    """Real CLI unpack -> pack events-only return -> publish; no fixture shortcut."""
    root.mkdir(parents=True, exist_ok=True)
    envelope = root / "issue.json"
    envelope.write_text(json.dumps(outbound, ensure_ascii=False), encoding="utf-8")
    outbound_dir = root / "outbound"
    assert collection_tool.unpack_issue_envelope(envelope, outbound_dir)["valid"]
    event_path = root / "events.json"
    event_path.write_text(json.dumps(events, ensure_ascii=False), encoding="utf-8")
    return_dir = root / "return"
    report = collection_tool.pack_return(
        return_dir, transfer, datetime.now(timezone.utc).isoformat(timespec="seconds"),
        outbound_dir, None, None, [], [event_path], None)
    assert report["valid"], report
    return _fixed_bundle(client, root / "upload", _dir_files(return_dir),
                         "manifest.json")[0]["manifest.json"]


def test_offline_handover_return_is_fixed_and_resumable(server, tmp_path):
    capability = _get(server, "/capability")
    assert capability["enabled"] is True
    assert capability["handover_enabled"] is True
    task = _assignment(server, "offline-task")
    order = task["orders"][0]
    suffix = f"/{task['collection_task_id']}"
    outbound = _issue(server, task, order, "outbound-1")
    _assert_outbound_integrity(outbound, task, order)
    assert _get(server, f"{suffix}/handovers/outbound-1")["files"] == outbound["files"]
    assert _issue(server, task, order, "outbound-1")["files"] == outbound["files"]
    _get(server, f"{suffix}/handovers/outbound-1", headers=server.other, n_status=404)
    _issue(server, task, order, "outbound-2")
    first = _get(server, f"{suffix}/handovers?limit=1", headers=server.reader)
    assert [item["transfer_id"] for item in first["items"]] == ["outbound-1"]
    second = _get(server, f"{suffix}/handovers?limit=1&cursor={first['next_cursor']}")
    assert [item["transfer_id"] for item in second["items"]] == ["outbound-2"]
    assert second["next_cursor"] is None
    _get(server, f"{suffix}/returns?cursor={first['next_cursor']}", n_status=400)
    _get(server, f"{suffix}/handovers", headers=server.other, n_status=404)

    valid = _attempt(task, order, "return-valid", "collection-batch", str_status="not_saved")
    wrong = {**valid, "episode_id": "return-wrong", "robot_id": "different-robot"}
    event = _receive_event(order)
    with StorageClient(server.endpoint, server.token, str_project=server.project,
                       path_state_dir=tmp_path / "uploads-offline") as client:
        artifact = _publish_return(client, tmp_path / "first-return", outbound, "return-1", [valid, wrong], event=event)
        _post(server, f"{suffix}/returns", {"artifact": artifact}, n_status=403, headers=server.reader)
        receipt = _post(server, f"{suffix}/returns", {"artifact": artifact}, str_key="first-return")
        assert receipt["transfer_id"] == "return-1"
        assert receipt["status"] == "partial"
        outcomes = {item["episode_id"]: item for item in receipt["items"]}
        assert outcomes["return-valid"]["status"] == "accepted"
        assert outcomes["return-wrong"] == {
            "episode_id": "return-wrong", "status": "conflict", "code": "reference_mismatch",
        }
        received, = receipt["execution_events"]
        assert (received["event_type"], received["status"]) == ("received", "accepted")
        observed = _get(server, suffix)
        assert observed["counts"]["not_saved_count"] == 1
        assert observed["counts"]["qualified_count"] == 0
        assert observed["orders"][0]["status"] == "open"  # receipt doesn't assert real-world state

        def replay(key):
            return _post(server, f"{suffix}/returns", {"artifact": artifact}, str_key=key)

        with ThreadPoolExecutor(max_workers=2) as pool:
            for result in pool.map(replay, ["duplicate-return-1", "duplicate-return-2"]):
                assert result["received_at"] == receipt["received_at"]
                assert result["items"] == receipt["items"]
        assert _get(server, f"{suffix}/returns/return-1")["items"] == receipt["items"]
        returns = _get(server, f"{suffix}/returns", headers=server.reader)
        assert [(item["transfer_id"], item["status"]) for item in returns["items"]] == [
            ("return-1", "partial")]
        assert _get(server, suffix)["state_version"] == observed["state_version"]
        _get(server, f"{suffix}/returns/return-1", headers=server.other, n_status=404)

        altered = _publish_return(client, tmp_path / "altered-return", outbound, "return-1", [valid])
        _post(server, f"{suffix}/returns", {"artifact": altered}, n_status=409)

        corrupted = _publish_return(client, tmp_path / "corrupt-return", outbound, "return-corrupt", [valid],
                                    corrupt_file=True)
        error = _post(server, f"{suffix}/returns", {"artifact": corrupted}, n_status=422)
        assert error["error"]["code"]
        _get(server, f"{suffix}/returns/return-corrupt", n_status=404)

        bad_checksums = _publish_return(client, tmp_path / "checksum-return", outbound,
                                        "return-checksum", [valid], tamper_checksums=True)
        error = _post(server, f"{suffix}/returns", {"artifact": bad_checksums}, n_status=422)
        assert error["error"]["code"] == "checksum_mismatch"
        _get(server, f"{suffix}/returns/return-checksum", n_status=404)

        undeclared = _publish_return(client, tmp_path / "undeclared-return", outbound,
                                     "return-undeclared", [valid],
                                     extra_files={"rogue/extra.json": b"{}\n"})
        error = _post(server, f"{suffix}/returns", {"artifact": undeclared}, n_status=422)
        assert error["error"]["code"] == "manifest_invalid"
        _get(server, f"{suffix}/returns/return-undeclared", n_status=404)

        disposed = _act(server, observed, "dispositions", execution_order_id=order["execution_order_id"],
                        disposition="cancel_unconfirmed", reason="取消未确认，继续保留迟到记录")
        late = {**valid, "episode_id": "late-return"}
        cancel_event = {**event, "record_id": "recorder-offline/cancel/2",
                        "event_seq": 2, "event_type": "cancel_received"}
        late_artifact = _publish_return(client, tmp_path / "late-return", outbound, "return-late", [late],
                                        event=cancel_event)
        late_receipt = _post(server, f"{suffix}/returns", {"artifact": late_artifact})
        assert late_receipt["items"][0]["status"] == "rejected"
        assert late_receipt["items"][0]["code"] == "order_cancelled"
        cancel_received, = late_receipt["execution_events"]
        assert (cancel_received["event_type"], cancel_received["status"]) == ("cancel_received", "accepted")
        assert _get(server, f"{suffix}/returns/return-late") == late_receipt

        # Only the exact same transfer may return the recorded receipt; a new
        # transfer cannot reuse the persisted event identity.
        replayed = _post(server, f"{suffix}/returns", {"artifact": late_artifact})
        assert replayed["execution_events"][0]["status"] == "accepted"
        repeated = _publish_return(client, tmp_path / "repeat-cancel", outbound, "return-repeat-cancel", [],
                                   event=cancel_event)
        replayed = _post(server, f"{suffix}/returns", {"artifact": repeated})
        assert replayed["execution_events"][0]["status"] == "conflict"
        assert replayed["execution_events"][0]["code"] == "event_conflict"
        changed = _publish_return(client, tmp_path / "change-cancel", outbound, "return-change-cancel", [],
                                  event={**cancel_event, "event_type": "reported_done"})
        conflict = _post(server, f"{suffix}/returns", {"artifact": changed})
        assert conflict["execution_events"][0]["status"] == "conflict"
        assert conflict["execution_events"][0]["code"] == "event_conflict"
        assert _get(server, f"{suffix}/returns/return-late") == late_receipt
        observed_late = _get(server, suffix)
        assert observed_late["orders"] == disposed["orders"]
        assert observed_late["state_version"] == disposed["state_version"]
        assert observed_late["counts"] == disposed["counts"]
        assert observed_late["counts"]["qualified_count"] == 0
        assert observed_late["counts"]["not_saved_count"] == 1


def test_reported_done_accepts_but_cancelled_rejects(server, tmp_path):
    reported = _assignment(server, "reported-done-task")
    reported_order = reported["orders"][0]
    reported_suffix = f"/{reported['collection_task_id']}"
    reported_outbound = _issue(server, reported, reported_order, "outbound-reported")
    reported = _act(server, reported, "dispositions",
                    execution_order_id=reported_order["execution_order_id"],
                    disposition="reported_done", reason="收到本轮结束报告")
    assert reported["orders"][0]["status"] == "closed"
    reported_attempt = _attempt(reported, reported_order, "reported-done-episode",
                                "batch-reported", str_status="not_saved")
    with StorageClient(server.endpoint, server.token, str_project=server.project,
                       path_state_dir=tmp_path / "reported-uploads") as client:
        artifact = _publish_return(client, tmp_path / "reported-return", reported_outbound,
                                   "return-reported", [reported_attempt])
        receipt = _post(server, f"{reported_suffix}/returns", {"artifact": artifact})
    assert receipt["items"][0]["status"] == "accepted"
    observed = _get(server, reported_suffix)
    assert observed["counts"]["not_saved_count"] == 1
    assert observed["counts"]["qualified_count"] == 0

    cancelled = _assignment(server, "cancelled-task")
    cancelled_order = cancelled["orders"][0]
    cancelled_suffix = f"/{cancelled['collection_task_id']}"
    cancelled_outbound = _issue(server, cancelled, cancelled_order, "outbound-cancelled")
    cancelled = _act(server, cancelled, "dispositions",
                     execution_order_id=cancelled_order["execution_order_id"],
                     disposition="cancel_unconfirmed", reason="取消未确认，保留迟到记录")
    cancelled_attempt = _attempt(cancelled, cancelled_order, "cancelled-episode",
                                 "batch-cancelled", str_status="not_saved")
    with StorageClient(server.endpoint, server.token, str_project=server.project,
                       path_state_dir=tmp_path / "cancelled-uploads") as client:
        artifact = _publish_return(client, tmp_path / "cancelled-return", cancelled_outbound,
                                   "return-cancelled", [cancelled_attempt])
        receipt = _post(server, f"{cancelled_suffix}/returns", {"artifact": artifact})
    assert receipt["items"][0]["status"] == "rejected"
    assert receipt["items"][0]["code"] == "order_cancelled"
    observed = _get(server, cancelled_suffix)
    assert observed["counts"]["not_saved_count"] == 0
    assert observed["counts"]["qualified_count"] == 0


def test_reported_done_summary_projects_order_and_conflicts(server, tmp_path):
    task = _assignment(server, "reported-summary-task")
    order = task["orders"][0]
    suffix = f"/{task['collection_task_id']}"
    outbound = _issue(server, task, order, "outbound-summary")
    capability = _get(server, "/capability")
    assert capability["order_report_enabled"] is True
    event = {
        **_receive_event(order),
        "record_id": "recorder-offline/reported-done/2",
        "event_seq": 2,
        "event_type": "reported_done",
        "reported_attempt_count": 4,
        "reported_saved_count": 3,
        "coverage": "complete",
        "attempt_ids": ["summary-attempt-1", "summary-attempt-2",
                        "summary-attempt-3", "summary-attempt-4"],
    }
    attempt = _attempt(task, order, "summary-episode", "batch-summary",
                       str_status="not_saved")
    with StorageClient(server.endpoint, server.token, str_project=server.project,
                       path_state_dir=tmp_path / "summary-uploads") as client:
        artifact = _publish_return(client, tmp_path / "summary-return", outbound,
                                   "return-summary", [attempt], event=event)
        receipt = _post(server, f"{suffix}/returns", {"artifact": artifact})
        assert receipt["execution_events"][0]["status"] == "accepted"
        observed = _get(server, suffix)
        row = observed["orders"][0]
        assert row["reported_attempt_count"] == 4
        assert row["reported_saved_count"] == 3
        assert row["coverage"] == "complete"
        assert row["report_record_id"] == event["record_id"]
        assert datetime.fromisoformat(row["reported_at"]) == \
            datetime.fromisoformat(event["occurred_at"])
        assert row["observed_attempt_count"] == 1
        assert row["remaining_allocated_count"] == max(
            row["allocated_count"] - 1, 0)

        conflicting = {
            **event,
            "record_id": "recorder-offline/reported-done/3",
            "event_seq": 3,
            "reported_attempt_count": 5,
            # complete 若枚举 identity，长度必须与总数一致；否则会在清单校验
            # 阶段被判 manifest_invalid，而不会走到报告竞争。
            "attempt_ids": event["attempt_ids"] + ["summary-attempt-5"],
        }
        conflict_artifact = _publish_return(
            client, tmp_path / "summary-conflict-return", outbound,
            "return-summary-conflict", [], event=conflicting)
        conflict = _post(server, f"{suffix}/returns",
                         {"artifact": conflict_artifact})
        assert conflict["execution_events"][0]["status"] == "conflict"
        assert conflict["execution_events"][0]["code"] == "report_conflict"
        after = _get(server, suffix)
        assert after["orders"][0]["reported_attempt_count"] == 4
        assert after["orders"][0]["report_record_id"] == event["record_id"]

        superseding = {
            **event,
            "record_id": "recorder-offline/reported-done/4",
            "event_seq": 4,
            "occurred_at": datetime.now(timezone.utc).isoformat(timespec="seconds"),
            "reported_attempt_count": 5,
            "reported_saved_count": 4,
            "coverage": "partial",
            "supersedes_report_id": event["record_id"],
        }
        supersede_artifact = _publish_return(
            client, tmp_path / "summary-supersede-return", outbound,
            "return-summary-supersede", [], event=superseding)
        superseded = _post(server, f"{suffix}/returns",
                           {"artifact": supersede_artifact})
        assert superseded["execution_events"][0]["status"] == "accepted"
        final = _get(server, suffix)
        assert final["orders"][0]["reported_attempt_count"] == 5
        assert final["orders"][0]["reported_saved_count"] == 4
        assert final["orders"][0]["coverage"] == "partial"
        assert final["orders"][0]["report_record_id"] == superseding["record_id"]


def test_cli_reported_done_zero_then_supersede_preserves_report_id(server, tmp_path):
    task = _assignment(server, "cli-report-succession")
    order = task["orders"][0]
    suffix = f"/{task['collection_task_id']}"
    outbound = _issue(server, task, order, "cli-report-outbound")

    first = _reported_done_event(
        order, "cli/report/1", 2, "2026-10-16T06:00:00Z",
        attempts=0, saved=0, coverage="complete")
    with StorageClient(server.endpoint, server.token, str_project=server.project,
                       path_state_dir=tmp_path / "cli-report-uploads-1") as client:
        artifact = _cli_event_return(client, tmp_path / "cli-report-return-1",
                                     outbound, "cli-report-return-1", first)
        first_receipt = _post(server, f"{suffix}/returns", {"artifact": artifact})
    assert first_receipt["execution_events"][0]["status"] == "accepted"
    first_detail = _get(server, suffix)
    first_order = first_detail["orders"][0]
    assert (first_order["reported_attempt_count"],
            first_order["reported_saved_count"],
            first_order["coverage"]) == (0, 0, "complete")
    assert first_detail["counts"]["reported_attempt_count"] == 0
    assert first_detail["counts"]["reported_saved_count"] == 0

    # Same event identity with different payload must conflict, not overwrite.
    changed = {**first, "reported_attempt_count": 1, "reported_saved_count": 1}
    with StorageClient(server.endpoint, server.token, str_project=server.project,
                       path_state_dir=tmp_path / "cli-report-uploads-conflict") as client:
        conflict_artifact = _cli_event_return(
            client, tmp_path / "cli-report-return-conflict", outbound,
            "cli-report-return-conflict", changed)
        conflict = _post(server, f"{suffix}/returns", {"artifact": conflict_artifact})
    assert conflict["execution_events"][0]["status"] == "conflict"
    assert conflict["execution_events"][0]["code"] == "content_conflict"

    second = _reported_done_event(
        order, "cli/report/2", 3, "2026-10-16T07:00:00Z",
        attempts=1, saved=1, coverage="complete",
        attempt_ids=["robot-one/cli-report/attempt-1"],
        supersedes="cli/report/1")
    with StorageClient(server.endpoint, server.token, str_project=server.project,
                       path_state_dir=tmp_path / "cli-report-uploads-2") as client:
        artifact = _cli_event_return(client, tmp_path / "cli-report-return-2",
                                     outbound, "cli-report-return-2", second)
        second_receipt = _post(server, f"{suffix}/returns", {"artifact": artifact})
    assert second_receipt["execution_events"][0]["status"] == "accepted"
    second_detail = _get(server, suffix)
    second_order = second_detail["orders"][0]
    assert second_order["report_record_id"] == "cli/report/2"
    assert second_order["report_supersedes_report_id"] == "cli/report/1"
    assert (second_order["reported_attempt_count"],
            second_order["reported_saved_count"],
            second_order["coverage"]) == (1, 1, "complete")

    disposed = _act(server, second_detail, "dispositions",
                    execution_order_id=order["execution_order_id"],
                    disposition="cancel_unconfirmed", reason="取消未确认，保留报告事实")
    assert disposed["orders"][0]["status"] == "cancelled"
    assert disposed["orders"][0]["disposition"] == "cancel_unconfirmed"
    before_replay_counts = disposed["counts"]
    # A different transfer cannot re-deliver an already persisted event; the
    # identity is bound to its original task/order/transfer.
    with StorageClient(server.endpoint, server.token, str_project=server.project,
                       path_state_dir=tmp_path / "cli-report-uploads-replay") as client:
        replay_artifact = _cli_event_return(
            client, tmp_path / "cli-report-return-replay", outbound,
            "cli-report-return-replay", second)
        replayed = _post(server, f"{suffix}/returns", {"artifact": replay_artifact})
    assert replayed["execution_events"][0]["status"] == "conflict"
    assert replayed["execution_events"][0]["code"] == "content_conflict"
    after_replay = _get(server, suffix)
    assert after_replay["orders"][0]["status"] == "cancelled"
    assert after_replay["orders"][0]["disposition"] == "cancel_unconfirmed"
    assert after_replay["counts"] == before_replay_counts


def test_transfer_ids_are_unique_per_project_and_direction(server, tmp_path):
    first = _assignment(server, "collision-first")
    first_order = first["orders"][0]
    first_suffix = f"/{first['collection_task_id']}"
    first_outbound = _issue(server, first, first_order, "shared-outbound")

    second = _assignment(server, "collision-second")
    second_order = second["orders"][0]
    second_suffix = f"/{second['collection_task_id']}"
    error = _act(server, second, "handovers", n_status=409,
                 execution_order_id=second_order["execution_order_id"],
                 transfer_id="shared-outbound")
    assert error["error"]["code"] == "transfer_conflict"
    second_outbound = _issue(server, second, second_order, "outbound-second")

    first_attempt = _attempt(first, first_order, "collision-episode-first",
                             "batch-first", str_status="not_saved")
    second_attempt = _attempt(second, second_order, "collision-episode-second",
                              "batch-second", str_status="not_saved")
    with StorageClient(server.endpoint, server.token, str_project=server.project,
                       path_state_dir=tmp_path / "collision-uploads") as client:
        first_return = _publish_return(client, tmp_path / "collision-first-return",
                                       first_outbound, "shared-return", [first_attempt])
        first_receipt = _post(server, f"{first_suffix}/returns", {"artifact": first_return})
        assert first_receipt["transfer_id"] == "shared-return"
        second_return = _publish_return(client, tmp_path / "collision-second-return",
                                        second_outbound, "shared-return", [second_attempt])
        error = _post(server, f"{second_suffix}/returns", {"artifact": second_return},
                      n_status=409)
    assert error["error"]["code"] == "transfer_conflict"


def test_cli_round_trip_uses_actual_issue_response(server, tmp_path):
    """Real HTTP issue -> sp-admin unpack-issue -> pack-return -> HTTP return.

    The CLI must consume the platform response bytes, not a hand-written fixture:
    embedded task/order refs are platform canonical digests, while the manifest
    covers exact file bytes. A fixture that replaces either side hides the bug
    this test exists to prevent.
    """
    task = _assignment(server, "cli-roundtrip-task")
    order = task["orders"][0]
    suffix = f"/{task['collection_task_id']}"
    outbound = _issue(server, task, order, "outbound-cli")
    _assert_outbound_integrity(outbound, task, order)

    envelope = tmp_path / "issue-envelope.json"
    envelope.write_text(json.dumps(outbound, ensure_ascii=False), encoding="utf-8")
    outbound_dir = tmp_path / "outbound"
    report = collection_tool.unpack_issue_envelope(envelope, outbound_dir)
    assert report["valid"] is True, report
    # unpack-issue must preserve the exact response texts, not re-render them.
    assert {path: (outbound_dir / path).read_text(encoding="utf-8") for path in outbound["files"]} == outbound["files"]

    attempt = _attempt(task, order, "cli-return-episode", "collection-batch", str_status="not_saved")
    episode_path = tmp_path / "cli-return-episode.json"
    episode_path.write_text(json.dumps(attempt, ensure_ascii=False), encoding="utf-8")
    event_path = tmp_path / "cli-return-event.json"
    event_path.write_text(json.dumps(_receive_event(order), ensure_ascii=False), encoding="utf-8")
    return_dir = tmp_path / "return"
    report = collection_tool.pack_return(
        return_dir, "return-cli", datetime.now(timezone.utc).isoformat(timespec="seconds"),
        outbound_dir, None, None, [episode_path], [event_path], None)
    assert report["valid"] is True, report
    manifest = json.loads((return_dir / "manifest.json").read_text(encoding="utf-8"))
    assert manifest["collection_task_ref"] == task["ref"]
    assert manifest["execution_order_ref"] == order["ref"]
    assert manifest["outbound_transfer_id"] == "outbound-cli"

    # A wrong binding must be refused by the CLI, keeping the manual mixed
    # valid+invalid fixture in the sibling test honest.
    bad = {**attempt, "execution_order_ref": {**order["ref"], "sha256": "f" * 64}}
    bad_path = tmp_path / "cli-return-bad.json"
    bad_path.write_text(json.dumps(bad, ensure_ascii=False), encoding="utf-8")
    with pytest.raises(collection_tool.CollectionToolError):
        collection_tool.pack_return(
            tmp_path / "return-bad", "return-bad",
            datetime.now(timezone.utc).isoformat(timespec="seconds"),
            outbound_dir, None, None, [bad_path], [], None)

    files = _dir_files(return_dir)
    with StorageClient(server.endpoint, server.token, str_project=server.project,
                       path_state_dir=tmp_path / "cli-uploads") as client:
        artifact = _fixed_bundle(client, tmp_path / "cli-return-publish", files,
                                 "manifest.json")[0]["manifest.json"]
        receipt = _post(server, f"{suffix}/returns", {"artifact": artifact}, str_key="cli-return")
    assert receipt["transfer_id"] == "return-cli"
    assert [item["status"] for item in receipt["items"]] == ["accepted"]
    assert _get(server, f"{suffix}/returns/return-cli")["items"] == receipt["items"]
    observed = _get(server, suffix)
    assert observed["counts"]["not_saved_count"] == 1
    assert observed["counts"]["qualified_count"] == 0


def _reported_done_event(order, record_id, event_seq, occurred_at, *, attempts, saved,
                         coverage, attempt_ids=None, supersedes=None, producer=None):
    event = {
        "record_id": record_id,
        "producer": producer or {"component": "robot-one/recorder", "version": "1"},
        "event_seq": event_seq,
        "event_type": "reported_done",
        "occurred_at": occurred_at,
        "operator_id": order["operator_id"],
        "robot_id": order["robot_id"],
        "execution_order_ref": order["ref"],
        "reported_attempt_count": attempts,
        "reported_saved_count": saved,
        "coverage": coverage,
    }
    if attempt_ids is not None:
        event["attempt_ids"] = attempt_ids
    if supersedes is not None:
        event["supersedes_report_id"] = supersedes
    return event


def test_reported_done_succession_updates_only_latest_report_projection(server, tmp_path):
    """Partial -> newer complete report without rewriting events or observed counts.

    The order's reported_* fields are a latest-report projection. A new report must
    name the exact current report, strictly increase event_seq and never move
    occurred_at backwards; stale/competing reports conflict without touching the
    current projection. Registering an episode, disposition and cancel state stay
    independent facts and are never reset by a report.
    """
    task = _assignment(server, "order-report-task")
    order = task["orders"][0]
    suffix = f"/{task['collection_task_id']}"
    outbound = _issue(server, task, order, "outbound-order-report")

    initial = _get(server, suffix)["orders"][0]
    assert initial["reported_attempt_count"] is None
    assert initial["reported_saved_count"] is None
    assert initial["coverage"] == "unknown"
    assert initial["report_record_id"] is None
    assert initial["observed_attempt_count"] == 0
    assert initial["remaining_allocated_count"] == order["allocated_count"]

    attempt = _attempt(task, order, "report-episode", "batch-report", str_status="not_saved")
    first_event = _reported_done_event(
        order, "order/report/1", 2, "2026-10-16T06:00:00Z",
        attempts=1, saved=0, coverage="partial",
        attempt_ids=["robot-one/batch-report/attempt-1"])
    with StorageClient(server.endpoint, server.token, str_project=server.project,
                       path_state_dir=tmp_path / "order-report-uploads-1") as client:
        artifact = _publish_return(client, tmp_path / "order-report-return-1", outbound,
                                   "return-order-report-1", [attempt], event=first_event)
        first_receipt = _post(server, f"{suffix}/returns", {"artifact": artifact})
    assert first_receipt["items"][0]["status"] == "accepted"
    assert first_receipt["execution_events"][0]["status"] == "accepted"
    assert first_receipt["execution_events"][0]["report_only"] is True
    assert first_receipt["execution_events"][0]["affects_counts"] is False

    first = _get(server, suffix)
    first_order = first["orders"][0]
    assert first_order["reported_attempt_count"] == 1
    assert first_order["reported_saved_count"] == 0
    assert first_order["coverage"] == "partial"
    assert first_order["report_record_id"] == "order/report/1"
    assert first_order["report_event_seq"] == 2
    assert first_order["report_only"] is True
    assert first_order["observed_attempt_count"] == 1
    assert first_order["remaining_allocated_count"] == 0
    assert first_order["status"] == "open"
    assert first_order["disposition"] is None
    assert first["counts"]["qualified_count"] == 0
    assert first["counts"]["not_saved_count"] == 1
    assert first["counts"]["registered_attempt_count"] == 1
    assert first["counts"]["reported_attempt_count"] == 1
    assert first["counts"]["reported_saved_count"] == 0
    assert first["counts"]["coverage"] == "partial"

    supersede_event = _reported_done_event(
        order, "order/report/2", 3, "2026-10-16T07:00:00Z",
        attempts=2, saved=1, coverage="complete",
        attempt_ids=["robot-one/batch-report/attempt-1",
                     "robot-one/batch-report/attempt-2"],
        supersedes="order/report/1")
    with StorageClient(server.endpoint, server.token, str_project=server.project,
                       path_state_dir=tmp_path / "order-report-uploads-2") as client:
        artifact = _publish_return(client, tmp_path / "order-report-return-2", outbound,
                                   "return-order-report-2", [], event=supersede_event)
        second_receipt = _post(server, f"{suffix}/returns", {"artifact": artifact})
    assert second_receipt["execution_events"][0]["status"] == "accepted"
    second = _get(server, suffix)
    second_order = second["orders"][0]
    assert second_order["reported_attempt_count"] == 2
    assert second_order["reported_saved_count"] == 1
    assert second_order["coverage"] == "complete"
    assert second_order["report_record_id"] == "order/report/2"
    assert second_order["report_event_seq"] == 3
    assert second_order["report_supersedes_report_id"] == "order/report/1"
    # Reports never become observed attempts, delivery or qualification.
    assert second_order["observed_attempt_count"] == 1
    assert second_order["remaining_allocated_count"] == 0
    assert second["counts"]["qualified_count"] == 0
    assert second["counts"]["not_saved_count"] == 1
    assert second["counts"]["registered_attempt_count"] == 1
    assert second["counts"]["delivered_count"] == 0
    assert second["counts"]["reported_attempt_count"] == 2
    assert second["counts"]["reported_saved_count"] == 1
    assert second["counts"]["coverage"] == "complete"

    stale_cases = [
        (_reported_done_event(
            order, "order/report/stale-predecessor", 4, "2026-10-16T08:00:00Z",
            attempts=3, saved=2, coverage="complete",
            supersedes="order/report/1"), "predecessor_conflict"),
        (_reported_done_event(
            order, "order/report/stale-seq", 3, "2026-10-16T09:00:00Z",
            attempts=3, saved=2, coverage="complete",
            supersedes="order/report/2"), "report_conflict"),
        (_reported_done_event(
            order, "order/report/stale-time", 4, "2026-10-16T05:00:00Z",
            attempts=3, saved=2, coverage="complete",
            supersedes="order/report/2"), "report_conflict"),
    ]
    for n_index, (event, expected_code) in enumerate(stale_cases, start=1):
        with StorageClient(server.endpoint, server.token, str_project=server.project,
                           path_state_dir=tmp_path / f"order-report-stale-uploads-{n_index}") as client:
            artifact = _publish_return(
                client, tmp_path / f"order-report-stale-return-{n_index}", outbound,
                f"return-order-report-stale-{n_index}", [], event=event)
            receipt = _post(server, f"{suffix}/returns", {"artifact": artifact})
        assert receipt["execution_events"][0]["status"] == "conflict"
        assert receipt["execution_events"][0]["code"] == expected_code
        unchanged = _get(server, suffix)
        assert unchanged["orders"] == second["orders"]
        assert unchanged["counts"] == second["counts"]
        assert unchanged["state_version"] == second["state_version"]

    disposed = _act(server, second, "dispositions",
                    execution_order_id=order["execution_order_id"],
                    disposition="reported_done", reason="收到本轮结束报告")
    disposed_order = disposed["orders"][0]
    assert disposed_order["status"] == "closed"
    assert disposed_order["disposition"] == "reported_done"
    disposed_at = disposed_order["disposed_at"]

    final_event = _reported_done_event(
        order, "order/report/3", 6, "2026-10-16T10:00:00Z",
        attempts=3, saved=2, coverage="complete",
        attempt_ids=["robot-one/batch-report/attempt-1",
                     "robot-one/batch-report/attempt-2",
                     "robot-one/batch-report/attempt-3"],
        supersedes="order/report/2")
    with StorageClient(server.endpoint, server.token, str_project=server.project,
                       path_state_dir=tmp_path / "order-report-uploads-3") as client:
        artifact = _publish_return(client, tmp_path / "order-report-return-3", outbound,
                                   "return-order-report-3", [], event=final_event)
        final_receipt = _post(server, f"{suffix}/returns", {"artifact": artifact})
    assert final_receipt["execution_events"][0]["status"] == "accepted"
    final = _get(server, suffix)
    final_order = final["orders"][0]
    assert final_order["reported_attempt_count"] == 3
    assert final_order["reported_saved_count"] == 2
    assert final_order["report_record_id"] == "order/report/3"
    assert final_order["report_event_seq"] == 6
    assert final_order["report_supersedes_report_id"] == "order/report/2"
    # Accepting a report must never reset the human disposition or observed facts.
    assert final_order["status"] == "closed"
    assert final_order["disposition"] == "reported_done"
    assert final_order["disposed_at"] == disposed_at
    assert final_order["observed_attempt_count"] == 1
    assert final_order["remaining_allocated_count"] == 0
    assert final["counts"]["qualified_count"] == 0
    assert final["counts"]["not_saved_count"] == 1
    assert final["counts"]["registered_attempt_count"] == 1
    assert final["counts"]["reported_attempt_count"] == 3

    # A new transfer cannot re-deliver an older already persisted report event;
    # the immutable binding differs even though the payload is identical.
    with StorageClient(server.endpoint, server.token, str_project=server.project,
                       path_state_dir=tmp_path / "order-report-replay-uploads") as client:
        artifact = _publish_return(client, tmp_path / "order-report-replay-return", outbound,
                                   "return-order-report-replay", [], event=first_event)
        replayed = _post(server, f"{suffix}/returns", {"artifact": artifact})
    assert replayed["execution_events"][0]["status"] == "conflict"
    assert replayed["execution_events"][0]["code"] == "content_conflict"
    after_replay = _get(server, suffix)
    assert after_replay["orders"] == final["orders"]
    assert after_replay["counts"] == final["counts"]
    assert after_replay["state_version"] == final["state_version"]
    assert after_replay["orders"][0]["report_record_id"] == "order/report/3"


def test_reported_done_summary_zero_attempts_is_complete_not_unknown(server, tmp_path):
    """A real 0/0 complete report is a declared zero, not a missing/unknown value."""
    task = _assignment(server, "order-zero-report-task")
    order = task["orders"][0]
    suffix = f"/{task['collection_task_id']}"
    outbound = _issue(server, task, order, "outbound-order-zero-report")

    initial = _get(server, suffix)
    assert initial["orders"][0]["reported_attempt_count"] is None
    assert initial["orders"][0]["reported_saved_count"] is None
    assert initial["orders"][0]["coverage"] == "unknown"
    assert initial["counts"]["reported_attempt_count"] is None
    assert initial["counts"]["reported_saved_count"] is None
    assert initial["counts"]["coverage"] == "unknown"

    zero_event = _reported_done_event(
        order, "order/report/zero", 2, "2026-10-16T06:00:00Z",
        attempts=0, saved=0, coverage="complete")
    with StorageClient(server.endpoint, server.token, str_project=server.project,
                       path_state_dir=tmp_path / "order-zero-report-uploads") as client:
        artifact = _publish_return(client, tmp_path / "order-zero-report-return", outbound,
                                   "return-order-zero-report", [], event=zero_event)
        receipt = _post(server, f"{suffix}/returns", {"artifact": artifact})
    assert receipt["execution_events"][0]["status"] == "accepted"

    detail = _get(server, suffix)
    row = detail["orders"][0]
    assert row["reported_attempt_count"] == 0
    assert row["reported_saved_count"] == 0
    assert row["coverage"] == "complete"
    assert row["report_record_id"] == "order/report/zero"
    assert row["report_event_seq"] == 2
    assert row["report_attempt_ids"] == []
    assert row["observed_attempt_count"] == 0
    assert row["remaining_allocated_count"] == order["allocated_count"]
    assert detail["counts"]["reported_attempt_count"] == 0
    assert detail["counts"]["reported_saved_count"] == 0
    assert detail["counts"]["coverage"] == "complete"
    assert detail["counts"]["registered_attempt_count"] == 0
    assert detail["counts"]["qualified_count"] == 0


def test_reported_done_complete_attempt_ids_must_match_count(server, tmp_path):
    """complete 汇总若枚举 attempt_ids，长度必须与 reported_attempt_count 一致。"""
    task = _assignment(server, "order-ids-mismatch-task")
    order = task["orders"][0]
    suffix = f"/{task['collection_task_id']}"
    outbound = _issue(server, task, order, "outbound-order-ids-mismatch")
    initial = _get(server, suffix)

    mismatch = _reported_done_event(
        order, "order/report/ids-mismatch", 2, "2026-10-16T06:00:00Z",
        attempts=2, saved=1, coverage="complete",
        attempt_ids=["robot-one/batch-report/attempt-1"])
    with StorageClient(server.endpoint, server.token, str_project=server.project,
                       path_state_dir=tmp_path / "order-ids-mismatch-uploads") as client:
        artifact = _publish_return(client, tmp_path / "order-ids-mismatch-return",
                                   outbound, "return-order-ids-mismatch", [],
                                   event=mismatch)
        error = _post(server, f"{suffix}/returns", {"artifact": artifact},
                      n_status=422)
    assert error["error"]["code"] == "manifest_invalid"

    # 完整清单被拒绝时，既不能写入 current，也不能改动已观察/分配口径。
    after = _get(server, suffix)
    assert after["orders"] == initial["orders"]
    assert after["counts"] == initial["counts"]
    assert after["state_version"] == initial["state_version"]


def test_reported_done_cross_component_cannot_supersede(server, tmp_path):
    """event_seq is producer-local; another component cannot inherit the domain."""
    task = _assignment(server, "order-cross-producer-task")
    order = task["orders"][0]
    suffix = f"/{task['collection_task_id']}"
    outbound = _issue(server, task, order, "outbound-cross-producer")

    owner_event = _reported_done_event(
        order, "order/report/owner", 2, "2026-10-16T06:00:00Z",
        attempts=0, saved=0, coverage="complete")
    with StorageClient(server.endpoint, server.token, str_project=server.project,
                       path_state_dir=tmp_path / "cross-producer-uploads-1") as client:
        artifact = _publish_return(client, tmp_path / "cross-producer-return-1",
                                   outbound, "return-cross-producer-1", [],
                                   event=owner_event)
        first = _post(server, f"{suffix}/returns", {"artifact": artifact})
    assert first["execution_events"][0]["status"] == "accepted"
    before = _get(server, suffix)
    assert before["orders"][0]["report_record_id"] == "order/report/owner"
    assert before["orders"][0]["report_producer"]["component"] == "robot-one/recorder"

    other_event = _reported_done_event(
        order, "order/report/other", 99, "2026-10-16T07:00:00Z",
        attempts=1, saved=1, coverage="complete",
        attempt_ids=["robot-two/batch/attempt-1"],
        supersedes="order/report/owner",
        producer={"component": "robot-two/recorder", "version": "1"})
    with StorageClient(server.endpoint, server.token, str_project=server.project,
                       path_state_dir=tmp_path / "cross-producer-uploads-2") as client:
        artifact = _publish_return(client, tmp_path / "cross-producer-return-2",
                                   outbound, "return-cross-producer-2", [],
                                   event=other_event)
        receipt = _post(server, f"{suffix}/returns", {"artifact": artifact})
    assert receipt["execution_events"][0]["status"] == "conflict"
    assert receipt["execution_events"][0]["code"] == "predecessor_conflict"

    after = _get(server, suffix)
    assert after["orders"] == before["orders"]
    assert after["counts"] == before["counts"]
    assert after["state_version"] == before["state_version"]
    assert after["orders"][0]["report_record_id"] == "order/report/owner"


def test_reported_done_event_identity_cannot_cross_order_or_transfer(server, tmp_path):
    """A producer record_id is an identity, not a token reusable by another order.

    The same record_id + report summary is accepted once for order A. Reusing that
    identity for order B (another task/order) must conflict, whether it arrives under
    transfer A's id or a fresh transfer id, and must leave B's report projection
    unknown with unchanged observed/qualified counts. Reusing it under a second
    transfer for order A must also conflict instead of masquerading as a replay.
    A reported_done claim never moves the persisted order status away from open.
    """
    task_a = _assignment(server, "identity-order-a")
    task_b = _assignment(server, "identity-order-b")
    order_a = task_a["orders"][0]
    order_b = task_b["orders"][0]
    suffix_a = f"/{task_a['collection_task_id']}"
    suffix_b = f"/{task_b['collection_task_id']}"
    outbound_a = _issue(server, task_a, order_a, "outbound-identity-a")
    outbound_b = _issue(server, task_b, order_b, "outbound-identity-b")

    shared_record_id = "robot-one/recorder/shared-report/1"
    occurred_at = "2026-10-16T06:00:00Z"

    def report(order):
        return _reported_done_event(
            order, shared_record_id, 2, occurred_at,
            attempts=1, saved=0, coverage="partial",
            attempt_ids=["robot-one/batch-shared/attempt-1"])

    attempt_a = _attempt(task_a, order_a, "identity-episode-a", "batch-shared",
                         str_status="not_saved")
    with StorageClient(server.endpoint, server.token, str_project=server.project,
                       path_state_dir=tmp_path / "identity-uploads-a") as client:
        artifact_a = _publish_return(client, tmp_path / "identity-return-a", outbound_a,
                                     "return-identity-shared", [attempt_a],
                                     event=report(order_a))
        receipt_a = _post(server, f"{suffix_a}/returns", {"artifact": artifact_a})
    assert receipt_a["execution_events"][0]["status"] == "accepted"

    before_a = _get(server, suffix_a)
    before_b = _get(server, suffix_b)
    assert before_a["orders"][0]["report_record_id"] == shared_record_id
    assert before_a["orders"][0]["status"] == "open"
    assert before_a["counts"]["not_saved_count"] == 1
    assert before_b["orders"][0]["report_record_id"] is None
    assert before_b["orders"][0]["reported_attempt_count"] is None
    assert before_b["orders"][0]["reported_saved_count"] is None
    assert before_b["orders"][0]["coverage"] == "unknown"
    assert before_b["orders"][0]["observed_attempt_count"] == 0
    assert before_b["orders"][0]["remaining_allocated_count"] == \
        order_b["allocated_count"]
    assert before_b["counts"]["not_saved_count"] == 0
    assert before_b["counts"]["qualified_count"] == 0

    # (1) Same return transfer_id already bound to order A: rejected before commit.
    with StorageClient(server.endpoint, server.token, str_project=server.project,
                       path_state_dir=tmp_path / "identity-uploads-b-shared") as client:
        artifact_b_shared = _publish_return(
            client, tmp_path / "identity-return-b-shared", outbound_b,
            "return-identity-shared", [], event=report(order_b))
        conflict_shared = _post(server, f"{suffix_b}/returns",
                                {"artifact": artifact_b_shared}, n_status=409)
    assert conflict_shared["error"]["code"] == "transfer_conflict"
    after_b = _get(server, suffix_b)
    assert after_b["orders"] == before_b["orders"]
    assert after_b["counts"] == before_b["counts"]
    assert after_b["state_version"] == before_b["state_version"]

    # (2) A fresh transfer for order B still collides on the producer identity.
    with StorageClient(server.endpoint, server.token, str_project=server.project,
                       path_state_dir=tmp_path / "identity-uploads-b") as client:
        artifact_b = _publish_return(client, tmp_path / "identity-return-b", outbound_b,
                                     "return-identity-b", [], event=report(order_b))
        conflict_b = _post(server, f"{suffix_b}/returns", {"artifact": artifact_b})
    assert conflict_b["execution_events"][0]["status"] == "conflict"
    assert conflict_b["execution_events"][0]["code"] == "content_conflict"
    after_b = _get(server, suffix_b)
    assert after_b["orders"] == before_b["orders"]
    assert after_b["counts"] == before_b["counts"]
    assert after_b["state_version"] == before_b["state_version"]
    assert after_b["orders"][0]["report_record_id"] is None
    assert after_b["orders"][0]["coverage"] == "unknown"
    assert after_b["orders"][0]["observed_attempt_count"] == 0

    # (3) The same event content under a second transfer for order A is not a
    # replay: transfer is part of the immutable binding and must conflict.
    outbound_a2 = _issue(server, before_a, order_a, "outbound-identity-a2")
    with StorageClient(server.endpoint, server.token, str_project=server.project,
                       path_state_dir=tmp_path / "identity-uploads-a2") as client:
        artifact_a2 = _publish_return(client, tmp_path / "identity-return-a2", outbound_a2,
                                      "return-identity-a2", [], event=report(order_a))
        conflict_a2 = _post(server, f"{suffix_a}/returns", {"artifact": artifact_a2})
    assert conflict_a2["execution_events"][0]["status"] == "conflict"
    assert conflict_a2["execution_events"][0]["code"] == "content_conflict"
    after_a = _get(server, suffix_a)
    assert after_a["orders"] == before_a["orders"]
    assert after_a["counts"] == before_a["counts"]
    assert after_a["state_version"] == before_a["state_version"]

    # Order A's report and status are unchanged by the foreign attempts; the
    # accepted claim never turned the order into a terminal/device transition.
    assert after_a["orders"][0]["report_record_id"] == shared_record_id
    assert after_a["orders"][0]["status"] == "open"
    assert after_a["orders"][0]["disposition"] is None
    assert after_a["orders"][0]["observed_attempt_count"] == 1
    assert after_a["counts"]["qualified_count"] == 0
