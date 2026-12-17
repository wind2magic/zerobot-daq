"""端到端采集便携包验收：真实 HTTP 签发 -> CLI unpack -> pack/publish -> 真回流。

本用例只证明平台链路本身，不复刻机器人：

1. 用当前 storage-server 的真实 HTTP 接口签发 outbound（``_issue``/``_assignment``），
   平台返回的任务/执行单固定引用与文件字节原样交给 ``collection unpack-issue``。
2. 生成 **synthetic** 物理采集事实：一个 saved（HDF5 魔数字节 + provenance + control）
   和一个 not_saved 尝试；操作员/控制块都是测试夹具，内容显式标注 ``fixture=synthetic``，
   绝不来自真实机器人。
3. ``collection pack-capture`` 生成 credential-free 便携目录，``publish-capture`` 只发布
   capture/return 两个包，不自动提交 /returns。
4. 用 publish-capture 输出的 artifact 真实 POST /returns，验收 delivered_count=1、
   not_saved_count=1、qualified_count=0；不同 Idempotency-Key 重放得到同一回执且
   计数/state_version 不变。
"""

from __future__ import annotations

import hashlib
import json
import os
from datetime import datetime, timezone
from pathlib import Path
from types import SimpleNamespace

import requests

from sp_admin import cli as admin_cli
from sp_admin import collection_export
from sp_client.client import StorageClient
from test_active_learning_recollection_recheck import (
    _evidence_with_identity,
    _plan,
    _raw_source,
    _started_at,
    _wait_for_command_after,
)
from test_active_learning_workflow import _fixed_bundle
from test_collection_handover import _issue
from test_collection_plan_feedback import (
    _DATA_PATH,
    _artifact_doc,
    _assign_sourced_task,
    _feedback,
    _prepare_confirmed_plan,
    _receipt,
    _template,
)
from test_collection_tasks import _act, _assignment, _get, _post, server
from test_quality_workflow import _complete_qc, _flow, _review, _source, _submit

__all__ = [
    "test_collection_capture_saved_and_not_saved_round_trip",
    "test_synthetic_same_batch_capture_to_al_acceptance",
]


def _sha(by_data: bytes) -> str:
    return hashlib.sha256(by_data).hexdigest()


def _pretty(js_value) -> bytes:
    return (json.dumps(js_value, indent=2, sort_keys=True, ensure_ascii=False)
            + "\n").encode("utf-8")


def _run_json(capsys, v_args):
    """运行 sp-admin 子命令并解析其 --json 输出，返回 (退出码, 报告)。"""

    capsys.readouterr()
    n_rc = admin_cli.main(["collection", *v_args])
    str_out = capsys.readouterr().out.strip()
    return n_rc, (json.loads(str_out) if str_out else None)


def _make_synthetic_capture_source(path_root: Path, path_outbound: Path,
                                   opt_started_at: str | None = None):
    """按真实 outbound 绑定生成 synthetic saved + not_saved 物理事实。"""

    js_task = json.loads((path_outbound / "tasks" / "task.json").read_text("utf-8"))
    js_order = json.loads((path_outbound / "orders" / "order.json").read_text("utf-8"))
    js_task_ref = js_task["ref"]
    js_order_ref = js_order["ref"]
    str_batch = "synthetic-batch-capture-001"
    str_saved_id = "synthetic-saved-attempt-001"
    str_not_saved_id = "synthetic-not-saved-attempt-001"
    # 实际采集开始时间必须晚于任务确认/执行单创建；测试在签发之后生成。
    # ``opt_started_at`` 供同批验收显式保证 AL 计划确认之后（严格晚于确认秒）。
    str_started_at = opt_started_at or datetime.now(timezone.utc).isoformat(
        timespec="seconds")

    # 可选真实录制只替换原始字节；现场身份、结果与控制证据仍是模拟的。
    str_recording = os.environ.get("SP_DATA_LOOP_HDF5")
    by_raw = (Path(str_recording).read_bytes() if str_recording else
              b"\x89HDF\r\n\x1a\n" + b"synthetic-physical-capture-bytes-v1")
    assert by_raw.startswith(b"\x89HDF\r\n\x1a\n")
    by_control = (json.dumps({"fixture": "synthetic", "control": "teleop_only",
                              "coverage": "complete", "autonomous_intervals": 0,
                              "takeover_count": 0, "seq": 1},
                             sort_keys=True) + "\n").encode("utf-8")

    str_raw_rel = "raw/attempt-000001.hdf5"
    str_prov_rel = "provenance/attempt-000001.json"
    str_control_rel = "control/attempt-000001.jsonl"
    str_saved_attempt_rel = "episodes/attempt-000001.json"
    str_not_saved_attempt_rel = "episodes/attempt-000002.json"

    js_provenance = {
        "schema_version": 1,
        "fixture": "synthetic",
        "episode_id": str_saved_id,
        "collection_batch_id": str_batch,
        "task_id": js_task["task_id"],
        "scene_id": js_task["scene_id"],
        "instruction": js_task["instruction"],
        "started_at": str_started_at,
        "recording_status": "saved",
        "outcome": "success",
        "outcome_source": "operator",
        "operator_id": js_order["operator_id"],
        "robot_id": js_order["robot_id"],
        "marked_by": js_order["operator_id"],
        "marked_at": str_started_at,
        "source_group_id": _sha(by_raw),
        "collection_task_ref": js_task_ref,
        "execution_order_ref": js_order_ref,
        "control": {
            "mode": "teleop_only",
            "coverage": "complete",
            "autonomous_intervals": 0,
            "takeover_count": 0,
            "evidence_ref": {"path": str_control_rel, "sha256": _sha(by_control)},
        },
    }
    js_saved_attempt = {
        "schema_version": 1,
        "fixture": "synthetic",
        "episode_id": str_saved_id,
        "collection_batch_id": str_batch,
        "task_id": js_task["task_id"],
        "scene_id": js_task["scene_id"],
        "started_at": str_started_at,
        "recording_status": "saved",
        "operator_id": js_order["operator_id"],
        "robot_id": js_order["robot_id"],
        "instruction": js_task["instruction"],
        "source_group_id": _sha(by_raw),
        "collection_task_ref": js_task_ref,
        "execution_order_ref": js_order_ref,
        # 故意不带包 pin：publish-capture 只从已验证的 capture 包补 original/provenance。
    }
    js_not_saved_attempt = {
        "schema_version": 1,
        "fixture": "synthetic",
        "episode_id": str_not_saved_id,
        "collection_batch_id": str_batch,
        "task_id": js_task["task_id"],
        "scene_id": js_task["scene_id"],
        "started_at": str_started_at,
        "recording_status": "not_saved",
        "operator_id": js_order["operator_id"],
        "robot_id": js_order["robot_id"],
        "instruction": js_task["instruction"],
        "collection_task_ref": js_task_ref,
        "execution_order_ref": js_order_ref,
    }

    map_files = {
        str_raw_rel: by_raw,
        str_prov_rel: _pretty(js_provenance),
        str_control_rel: by_control,
        str_saved_attempt_rel: _pretty(js_saved_attempt),
        str_not_saved_attempt_rel: _pretty(js_not_saved_attempt),
    }
    for str_rel, by_data in map_files.items():
        path_file = path_root.joinpath(*str_rel.split("/"))
        path_file.parent.mkdir(parents=True, exist_ok=True)
        path_file.write_bytes(by_data)

    path_facts = path_root.parent / "capture-facts.json"
    path_facts.write_bytes(_pretty({
        "schema_version": 1,
        "episodes": [
            {"episode_id": str_saved_id, "recording_status": "saved",
             "raw_path": str_raw_rel, "provenance_path": str_prov_rel,
             "control_path": str_control_rel, "attempt_path": str_saved_attempt_rel},
            {"episode_id": str_not_saved_id, "recording_status": "not_saved",
             "attempt_path": str_not_saved_attempt_rel},
        ],
        "execution_events": [],
    }))
    return SimpleNamespace(root=path_root, facts=path_facts, files=map_files,
                           saved_id=str_saved_id, not_saved_id=str_not_saved_id,
                           task_ref=js_task_ref, order_ref=js_order_ref)


def test_collection_capture_saved_and_not_saved_round_trip(server, tmp_path, capsys):
    # ---- 1. 真实 HTTP 签发 -> CLI unpack-issue（精确字节） -----------------
    task = _assignment(server, "capture-integration-task")
    order = task["orders"][0]
    str_suffix = f"/{task['collection_task_id']}"
    outbound = _issue(server, task, order, "outbound-capture-integration")

    path_envelope = tmp_path / "issue-envelope.json"
    path_envelope.write_text(json.dumps(outbound, ensure_ascii=False), encoding="utf-8")
    path_outbound = tmp_path / "outbound"
    n_rc, js_report = _run_json(capsys, [
        "unpack-issue", "--envelope", str(path_envelope),
        "--output", str(path_outbound), "--json",
    ])
    assert n_rc == 0, js_report
    assert js_report["valid"] is True, js_report
    for str_rel, str_text in outbound["files"].items():
        assert (path_outbound / str_rel).read_text("utf-8") == str_text

    # ---- 2. synthetic saved + not_saved -> CLI pack-capture ----------------
    fixture = _make_synthetic_capture_source(tmp_path / "physical", path_outbound)
    str_created_at = datetime.now(timezone.utc).isoformat(timespec="seconds")
    path_capture = tmp_path / "capture"
    n_rc, js_pack = _run_json(capsys, [
        "pack-capture", "--outbound", str(path_outbound),
        "--facts", str(fixture.facts), "--source", str(fixture.root),
        "--output", str(path_capture), "--transfer-id", "capture-integration-001",
        "--created-at", str_created_at, "--json",
    ])
    assert n_rc == 0, js_pack
    assert js_pack["valid"] is True, js_pack
    js_capture_manifest = json.loads((path_capture / "manifest.json").read_text("utf-8"))
    assert js_capture_manifest["collection_task_ref"] == task["ref"]
    assert js_capture_manifest["execution_order_ref"] == order["ref"]
    assert {row["path"] for row in js_capture_manifest["files"]} == set(fixture.files)
    for str_rel, by_data in fixture.files.items():
        assert (path_capture / str_rel).read_bytes() == by_data
    assert {row["recording_status"] for row in js_capture_manifest["episodes"]} == {
        "saved", "not_saved"}

    # ---- 3. CLI publish-capture（不自动提交 /returns） --------------------
    path_state = tmp_path / "state"
    n_rc, js_publish = _run_json(capsys, [
        "publish-capture", "--input", str(path_capture),
        "--state-dir", str(path_state), "--endpoint", server.endpoint,
        "--project", server.project, "--token", server.token, "--json",
    ])
    assert n_rc == 0, js_publish
    assert js_publish["valid"] is True, js_publish
    assert js_publish["capture_package"] is not None
    assert js_publish["transfer_id"] == "capture-integration-001"
    artifact = js_publish["artifact"]
    assert artifact["path"] == "manifest.json"

    # publish-capture 只发布，不替操作者提交回流。
    _get(server, f"{str_suffix}/returns/capture-integration-001", n_status=404)

    # ---- 4. 真实 POST /returns 与计数 -------------------------------------
    js_receipt = _post(server, f"{str_suffix}/returns", {"artifact": artifact},
                       str_key="capture-integration-return")
    assert js_receipt["transfer_id"] == "capture-integration-001"
    js_by_episode = {item["episode_id"]: item for item in js_receipt["items"]}
    assert js_by_episode[fixture.saved_id]["status"] == "accepted", js_by_episode
    assert js_by_episode[fixture.not_saved_id]["status"] == "accepted", js_by_episode

    js_observed = _get(server, str_suffix)
    js_counts = js_observed["counts"]
    js_episode_by_id = {row["episode_id"]: row for row in js_observed["episodes"]}
    assert js_episode_by_id[fixture.saved_id]["delivered"] is True
    assert js_episode_by_id[fixture.saved_id]["qualification"] == "pending"
    assert js_episode_by_id[fixture.not_saved_id]["delivered"] is False
    assert js_counts["delivered_count"] == 1, js_observed["episodes"]
    assert js_counts["not_saved_count"] == 1, js_observed["episodes"]
    assert js_counts["qualified_count"] == 0, js_observed["episodes"]
    assert js_counts["saved_count"] == 1
    assert js_counts["registered_attempt_count"] == 2

    # ---- 5. 不同幂等键重放：同一回执且不重复计数 --------------------------
    n_state_version = js_observed["state_version"]
    js_replay = _post(server, f"{str_suffix}/returns", {"artifact": artifact},
                      str_key="capture-integration-return-replay")
    assert js_replay["received_at"] == js_receipt["received_at"]
    assert js_replay["items"] == js_receipt["items"]
    js_after = _get(server, str_suffix)
    assert js_after["state_version"] == n_state_version
    assert js_after["counts"] == js_counts
    assert _get(server, f"{str_suffix}/returns/{js_receipt['transfer_id']}")["items"] == \
        js_receipt["items"]


def test_synthetic_same_batch_capture_to_al_acceptance(server, tmp_path, capsys):
    """合成同批次验收：采集便携包 -> 真实 /returns -> 派生/QC -> 结项导出 -> AL 回灌。

    这是**合成**验收，不是现场/机器人验收：控制块、原始 HDF5、派生/预览/QC 输出均由
    测试夹具生成，显式标注 ``fixture=synthetic``；只验证真实 storage-server 上的
    持久化、API、CLI 与状态机，不宣称机器人或转换器性能。
    """

    js_evidence = {
        "fixture": "synthetic",
        "note": "synthetic acceptance gate; no robot or field evidence claimed",
        "real_recording_bytes": bool(os.environ.get("SP_DATA_LOOP_HDF5")),
    }
    with StorageClient(
        server.endpoint,
        server.token,
        str_project=server.project,
        path_state_dir=tmp_path / "uploads",
    ) as client:
        # ---- 1. 已确认 AL 计划/组 -> 有源采集任务与执行单 ---------------
        str_plan_id, plan_ref, _plan_payload, str_confirmed_at = _prepare_confirmed_plan(
            server, client, tmp_path
        )
        js_evidence.update({
            "plan_id": str_plan_id,
            "plan_ref_sha256": plan_ref["sha256"],
            "plan_confirmed_at": str_confirmed_at,
        })
        source = {"kind": "active_learning", "plan_ref": plan_ref}
        task = _assign_sourced_task(server, "synthetic-acceptance-task", source)
        order = task["orders"][0]
        str_task_id = task["collection_task_id"]
        str_suffix = f"/{str_task_id}"
        assert task["source"]["kind"] == "active_learning"
        js_evidence.update({
            "collection_task_id": str_task_id,
            "collection_task_ref": task["ref"],
            "execution_order_id": order["execution_order_id"],
            "execution_order_ref": order["ref"],
        })

        # ---- 2. 真实 HTTP 签发 -> CLI unpack -> synthetic pack-capture ----
        outbound = _issue(server, task, order, "outbound-synthetic-acceptance")
        path_envelope = tmp_path / "issue-envelope.json"
        path_envelope.write_text(json.dumps(outbound, ensure_ascii=False), encoding="utf-8")
        path_outbound = tmp_path / "outbound"
        n_rc, js_report = _run_json(capsys, [
            "unpack-issue", "--envelope", str(path_envelope),
            "--output", str(path_outbound), "--json",
        ])
        assert n_rc == 0, js_report
        assert js_report["valid"] is True, js_report

        fixture = _make_synthetic_capture_source(
            tmp_path / "physical", path_outbound,
            opt_started_at=_started_at(str_confirmed_at),
        )
        str_created_at = datetime.now(timezone.utc).isoformat(timespec="seconds")
        path_capture = tmp_path / "capture"
        n_rc, js_pack = _run_json(capsys, [
            "pack-capture", "--outbound", str(path_outbound),
            "--facts", str(fixture.facts), "--source", str(fixture.root),
            "--output", str(path_capture), "--transfer-id", "synthetic-acceptance-001",
            "--created-at", str_created_at, "--json",
        ])
        assert n_rc == 0, js_pack
        assert js_pack["valid"] is True, js_pack

        # ---- 3. CLI publish-capture（真实上传 capture/return 两个包） -----
        path_state = tmp_path / "state"
        n_rc, js_publish = _run_json(capsys, [
            "publish-capture", "--input", str(path_capture),
            "--state-dir", str(path_state), "--endpoint", server.endpoint,
            "--project", server.project, "--token", server.token, "--json",
        ])
        assert n_rc == 0, js_publish
        assert js_publish["valid"] is True, js_publish
        assert js_publish["transfer_id"] == "synthetic-acceptance-001"
        capture_pin = js_publish["capture_package"]
        assert capture_pin["package_id"] and int(capture_pin["version"]) >= 1
        _get(server, f"{str_suffix}/returns/synthetic-acceptance-001", n_status=404)

        # ---- 4. 真实 POST /returns：saved 交付、not_saved 不计分 ----------
        artifact = js_publish["artifact"]
        js_receipt = _post(server, f"{str_suffix}/returns", {"artifact": artifact},
                           str_key="synthetic-acceptance-return")
        assert js_receipt["transfer_id"] == "synthetic-acceptance-001"
        js_by_episode = {item["episode_id"]: item for item in js_receipt["items"]}
        assert js_by_episode[fixture.saved_id]["status"] == "accepted", js_by_episode
        assert js_by_episode[fixture.not_saved_id]["status"] == "accepted", js_by_episode

        js_observed = _get(server, str_suffix)
        assert js_observed["counts"]["delivered_count"] == 1, js_observed["episodes"]
        assert js_observed["counts"]["not_saved_count"] == 1, js_observed["episodes"]
        assert js_observed["counts"]["qualified_count"] == 0, js_observed["episodes"]
        js_episode_by_id = {row["episode_id"]: row for row in js_observed["episodes"]}
        assert js_episode_by_id[fixture.saved_id]["delivered"] is True
        assert js_episode_by_id[fixture.saved_id]["qualification"] == "pending"
        assert js_episode_by_id[fixture.not_saved_id]["delivered"] is False
        assert js_episode_by_id[fixture.not_saved_id]["qualification"] == "excluded"

        # 同一 artifact、不同 Idempotency-Key 重放：同一回执时间/条目，计数与版本不推进。
        n_state_version = js_observed["state_version"]
        js_counts = js_observed["counts"]
        js_replay_receipt = _post(
            server, f"{str_suffix}/returns", {"artifact": artifact},
            str_key="synthetic-acceptance-return-replay",
        )
        assert js_replay_receipt["received_at"] == js_receipt["received_at"]
        assert js_replay_receipt["items"] == js_receipt["items"]
        assert js_replay_receipt.get("transfer_id") == js_receipt.get("transfer_id")
        assert js_replay_receipt.get("status") == js_receipt.get("status")
        js_after_replay = _get(server, str_suffix)
        assert js_after_replay["state_version"] == n_state_version
        assert js_after_replay["counts"] == js_counts
        assert _get(
            server, f"{str_suffix}/returns/{js_receipt['transfer_id']}"
        )["items"] == js_receipt["items"]

        # 先显式处置执行单，再尝试结项：必须越过执行单闸门并精确返回 target_not_met，
        # 证明不是靠“执行单未处置”的 invalid_state 挡住提前质检/结项。
        js_disposed_before_qc = _act(
            server, js_after_replay, "dispositions",
            execution_order_id=order["execution_order_id"],
            disposition="reported_done",
            reason="合成验收：质检前先收到本轮结束报告",
        )
        assert js_disposed_before_qc["orders"][0]["status"] == "closed"
        assert js_disposed_before_qc["orders"][0]["disposition"] == "reported_done"
        js_close_blocked = _act(
            server, js_disposed_before_qc, "close", n_status=409,
            reason="合成验收：质检前不得结项",
        )
        assert js_close_blocked["error"]["code"] == "target_not_met", js_close_blocked
        js_evidence["close_before_qc_status"] = 409
        js_evidence["close_before_qc_code"] = js_close_blocked["error"]["code"]
        js_evidence["disposition_before_qc"] = {
            "status": js_disposed_before_qc["orders"][0]["status"],
            "disposition": js_disposed_before_qc["orders"][0]["disposition"],
        }
        js_evidence["returns_receipt"] = {
            "transfer_id": js_receipt["transfer_id"],
            "status": js_receipt["status"],
            "counts": js_counts,
        }
        js_evidence["returns_replay"] = {
            "received_at": js_replay_receipt["received_at"],
            "items": js_replay_receipt["items"],
            "state_version_unchanged": js_after_replay["state_version"],
            "counts_unchanged": js_after_replay["counts"],
        }

        # ---- 5. 派生/预览/QC 夹具精确绑定发布后的原始 artifact ------------
        js_capture_manifest = json.loads((path_capture / "manifest.json").read_text("utf-8"))
        map_capture_files = {row["path"]: row for row in js_capture_manifest["files"]}
        js_saved_capture = next(
            row for row in js_capture_manifest["episodes"]
            if row["recording_status"] == "saved"
        )
        str_raw_path = js_saved_capture["raw_path"]
        str_provenance_path = js_saved_capture["provenance_path"]
        str_raw_sha = map_capture_files[str_raw_path]["sha256"]
        str_provenance_sha = map_capture_files[str_provenance_path]["sha256"]
        assert str_raw_sha == _sha(fixture.files[str_raw_path])
        assert str_provenance_sha == _sha(fixture.files[str_provenance_path])
        js_provenance = json.loads(fixture.files[str_provenance_path].decode("utf-8"))
        str_batch = js_provenance["collection_batch_id"]
        str_started_at = js_provenance["started_at"]
        assert str_batch == "synthetic-batch-capture-001"
        assert js_provenance["episode_id"] == fixture.saved_id
        assert js_provenance["fixture"] == "synthetic"

        raw_pin = {
            "package_id": capture_pin["package_id"],
            "version": int(capture_pin["version"]),
            "manifest_digest": capture_pin["manifest_digest"],
            "path": str_raw_path,
            "sha256": str_raw_sha,
        }
        provenance_pin = {
            "package_id": capture_pin["package_id"],
            "version": int(capture_pin["version"]),
            "manifest_digest": capture_pin["manifest_digest"],
            "path": str_provenance_path,
            "sha256": str_provenance_sha,
        }

        # 合成转换/预览/QC 输出，只消费上一步真实发布的原始包。
        str_package, _n_source_version = _source(
            server, b_al_episode_map=True, opt_raw_pin=raw_pin
        )
        _submit(server, str_package)
        _complete_qc(server, str_package)
        assert _review(server, str_package, "ACCEPT")["state"] == "APPROVED"
        _evidence_with_identity(server, str_package, str_batch)
        js_flow = _flow(server, str_package)
        assert js_flow["training"]["eligible"] is True
        n_annotation_version = int(js_flow["annotation_version"])
        js_derived = client.get_version(str_package, n_annotation_version)
        assert js_derived.str_state == "PUBLISHED"
        js_raw_source = _raw_source(client, str_package, js_derived)
        assert js_raw_source["package_id"] == capture_pin["package_id"]
        assert int(js_raw_source["version"]) == int(capture_pin["version"])
        js_raw = client.get_version(
            js_raw_source["package_id"], int(js_raw_source["version"])
        )
        assert js_raw.opt_manifest_digest == capture_pin["manifest_digest"]
        js_raw_entry = next(
            row for row in js_raw.entries() if row["path"] == str_raw_path
        )
        assert js_raw_entry["sha256"] == str_raw_sha
        js_data_entry = next(
            row for row in js_derived.entries() if row["path"] == _DATA_PATH
        )
        str_data_sha = js_data_entry["sha256"]
        js_evidence.update({
            "capture_package": {
                "package_id": capture_pin["package_id"],
                "version": int(capture_pin["version"]),
                "manifest_digest": capture_pin["manifest_digest"],
            },
            "raw_artifact": {"path": str_raw_path, "sha256": str_raw_sha},
            "synthetic_derived_package": {
                "package_id": str_package,
                "annotation_version": n_annotation_version,
                "manifest_digest": js_derived.opt_manifest_digest,
                "data_sha256": str_data_sha,
            },
            "batch_id": str_batch,
            "saved_episode_id": fixture.saved_id,
            "not_saved_episode_id": fixture.not_saved_id,
        })

        # ---- 6. 同批次重新 pin 同一 Episode（同一执行单） ----------------
        _wait_for_command_after(str_started_at)
        facts = {
            "schema_version": 1,
            "episode_id": fixture.saved_id,
            "task_id": task["task_id"],
            "scene_id": task["scene_id"],
            "collection_batch_id": str_batch,
            "collection_task_ref": task["ref"],
            "execution_order_ref": order["ref"],
            "operator_id": order["operator_id"],
            "robot_id": order["robot_id"],
            "instruction": task["instruction"],
            "started_at": str_started_at,
            "recording_status": "saved",
        }
        doc = {
            **facts,
            "source_group_id": str_raw_sha,
            "original": dict(raw_pin),
            "derived": {
                "package_id": str_package,
                "version": n_annotation_version,
                "manifest_digest": js_derived.opt_manifest_digest,
                "path": _DATA_PATH,
                "sha256": str_data_sha,
                "episode_index": 0,
                "data_entry_ref": {"path": _DATA_PATH, "sha256": str_data_sha},
            },
            "provenance_ref": dict(provenance_pin),
        }
        js_attempt = _artifact_doc(client, tmp_path, "attempt-bundle", doc)

        current = _get(server, str_suffix)
        registered = _act(
            server, current, "episodes",
            execution_order_id=order["execution_order_id"], artifact=js_attempt,
        )
        assert registered["counts"]["qualified_count"] == 1, registered["episodes"]
        assert registered["counts"]["delivered_count"] == 1, registered["episodes"]
        assert registered["counts"]["not_saved_count"] == 1, registered["episodes"]
        assert registered["counts"]["registered_attempt_count"] == 2
        assert registered["target_met"] is True

        # 同一 ExecutionOrder 内 repin 同一 Episode：内容一致，允许更新固定入口，
        # 但不得产生第二条 Episode 或第二个合格计数。
        repinned = _act(
            server, registered, "episodes",
            execution_order_id=order["execution_order_id"], artifact=js_attempt,
        )
        assert repinned["counts"]["qualified_count"] == 1, repinned["episodes"]
        assert repinned["counts"]["registered_attempt_count"] == 2
        assert len([row for row in repinned["episodes"]
                    if row["episode_id"] == fixture.saved_id]) == 1
        js_evidence["repin_after_reported_done"] = {
            "qualified_count": repinned["counts"]["qualified_count"],
            "registered_attempt_count": repinned["counts"]["registered_attempt_count"],
            "saved_episode_occurrences": len(
                [row for row in repinned["episodes"]
                 if row["episode_id"] == fixture.saved_id]),
        }

        # refresh 重新核验后仍应恰好 1 个合格，not_saved 继续 0 credit。
        refreshed = _act(server, repinned, "refresh")
        assert refreshed["counts"]["qualified_count"] == 1, refreshed["episodes"]
        assert refreshed["counts"]["delivered_count"] == 1
        assert refreshed["counts"]["not_saved_count"] == 1
        assert refreshed["counts"]["registered_attempt_count"] == 2
        js_refreshed_by_id = {row["episode_id"]: row for row in refreshed["episodes"]}
        assert js_refreshed_by_id[fixture.saved_id]["qualification"] == "qualified"
        assert js_refreshed_by_id[fixture.not_saved_id]["qualification"] == "excluded"
        js_evidence["post_refresh_counts"] = refreshed["counts"]

        # ---- 7. 复用质检前已处置的执行单 -> 结项 -> 真实 export CLI ---------
        # 执行单在 /returns 后、QC 前已 disposed=reported_done；这里不再重复处置。
        assert refreshed["orders"][0]["status"] == "closed"
        assert refreshed["orders"][0]["disposition"] == "reported_done"
        closed = _act(server, refreshed, "close", reason="合成验收：核对固定批次后结项")
        assert closed["status"] == "completed"
        assert len(closed["closures"]) == 1
        assert closed["orders"][0]["status"] == "closed"
        assert closed["orders"][0]["disposition"] == "reported_done"
        closure = closed["closures"][0]
        assert closure["counts"]["qualified_count"] == 1
        assert closure["episode_evidence_count"] == 2
        assert len(closure["remaining_order_dispositions"]) == 1
        assert closure["remaining_order_dispositions"][0]["disposition"] == "reported_done"
        js_evidence.update({
            "closure_id": closure["closure_id"],
            "closure_counts": closure["counts"],
            "closure_episode_evidence_sha256": closure["episode_evidence_sha256"],
            "closure_remaining_order_dispositions":
                closure["remaining_order_dispositions"],
        })

        res_export = requests.get(
            f"{server.endpoint}/v1/collection-tasks/{str_task_id}"
            f"/closures/{closure['closure_id']}/export",
            headers=server.reader, timeout=30,
        )
        assert res_export.status_code == 200, res_export.text
        path_export_input = tmp_path / "closure-export.json"
        path_export_input.write_bytes(res_export.content)
        path_export_output = tmp_path / "closure-export"
        args = SimpleNamespace(
            input=str(path_export_input), output=str(path_export_output),
            manifest=False, json=False,
        )
        assert collection_export.cmd_collection_export(args) == 0
        js_export = json.loads(res_export.content)
        assert js_export["kind"] == "closure"
        assert js_export["closure_id"] == closure["closure_id"]
        assert js_export["collection_task_ref"] == closure["task_ref"]
        assert js_export["counts"] == closure["counts"]
        assert js_export["episode_evidence_count"] == len(js_export["episodes"]) == 2
        assert {row["episode_id"] for row in js_export["episodes"]} == {
            fixture.saved_id, fixture.not_saved_id}
        assert collection_export.canonical_json_sha256(js_export["episodes"]) == \
            closure["episode_evidence_sha256"]
        assert (path_export_output / "evidence.json").read_bytes() == res_export.content

        # ---- 8. 真实结项模板 -> AL feedback -> 新 HTTP key 重放 -----------
        template = _template(server, str_task_id, closure["closure_id"], str_batch)
        assert template.status_code == 200, template.text
        js_template = template.json()
        assert js_template.get("batch_id") == str_batch, js_template
        assert js_template.get("closure_id") == closure["closure_id"], js_template
        assert js_template.get("collection_task_id") == str_task_id, js_template
        js_template_plan_ref = js_template.get("plan_ref")
        assert isinstance(js_template_plan_ref, dict), js_template
        assert js_template_plan_ref.get("plan_id") == str_plan_id, js_template
        assert int(js_template_plan_ref.get("revision", 0)) == 1, js_template
        assert js_template_plan_ref.get("sha256") == plan_ref["sha256"], js_template
        artifact_bytes = json.dumps(
            js_template["artifact"], sort_keys=True, separators=(",", ":"),
            ensure_ascii=False,
        ).encode("utf-8")
        full, _relative = _fixed_bundle(
            client, tmp_path / "plan-feedback-template",
            {"plan-feedback.json": artifact_bytes}, "plan-feedback.json",
        )
        js_body = {
            "batch_id": str_batch,
            "artifact": full["plan-feedback.json"],
            "reason": "合成验收：按同一不可变结项批次回填 AL 复采结果",
        }

        _wait_for_command_after(str_started_at)
        first = _feedback(
            server, str_task_id, closure["closure_id"],
            "synthetic-acceptance-feedback", js_body,
        )
        assert first.status_code in (200, 201), first.text
        js_first = first.json()
        assert "record_seq" in js_first, js_first
        n_record_seq = int(js_first["record_seq"])

        receipt = _receipt(server, str_task_id, closure["closure_id"], str_batch)
        assert receipt.status_code == 200, receipt.text
        assert int(receipt.json()["record_seq"]) == n_record_seq
        js_plan_after = _plan(server.endpoint, server.reader, str_plan_id, 1)
        js_progress = js_plan_after["recollection_progress"][0]
        assert js_progress["historical_qualified_count"] == 1, (
            js_progress,
            [record.get("credit") for record in js_plan_after.get("records", [])],
        )
        assert js_progress["qualified_count"] == 1, js_progress
        js_record = next(
            record for record in js_plan_after["records"]
            if int(record.get("seq", 0)) == n_record_seq
        )
        assert js_record["counts_toward_target"] is True, js_record
        assert len(js_record["credit"]["credited"]) == 1, js_record
        credited = js_record["credit"]["credited"][0]
        assert credited["episode_id"] == fixture.saved_id
        assert credited["collection_batch_id"] == str_batch
        origin = js_record["collection_feedback_origin"]
        assert origin["collection_task_id"] == str_task_id
        assert origin["closure_id"] == closure["closure_id"]
        assert origin["collection_batch_id"] == str_batch

        replay = _feedback(
            server, str_task_id, closure["closure_id"],
            "synthetic-acceptance-feedback-replay", js_body,
        )
        assert replay.status_code in (200, 201), replay.text
        js_replay = replay.json()
        assert int(js_replay["record_seq"]) == n_record_seq, js_replay
        replay_receipt = _receipt(server, str_task_id, closure["closure_id"], str_batch)
        assert replay_receipt.status_code == 200, replay_receipt.text
        assert int(replay_receipt.json()["record_seq"]) == n_record_seq
        js_plan_replay = _plan(server.endpoint, server.reader, str_plan_id, 1)
        assert js_plan_replay["recollection_progress"][0][
            "historical_qualified_count"] == 1
        assert len([record for record in js_plan_replay["records"]
                    if record.get("kind") == "recollection"]) == 1

        js_evidence.update({
            "al_record_seq": n_record_seq,
            "al_replay_record_seq": int(js_replay["record_seq"]),
            "al_historical_qualified_count": js_plan_replay[
                "recollection_progress"][0]["historical_qualified_count"],
            "al_recollection_record_count": len(
                [record for record in js_plan_replay["records"]
                 if record.get("kind") == "recollection"]),
            "al_credited_episode_ids": [
                item["episode_id"] for item in js_record["credit"]["credited"]],
        })

    path_log = tmp_path / "synthetic-acceptance-evidence.json"
    path_log.write_text(
        json.dumps(js_evidence, indent=2, sort_keys=True, ensure_ascii=False) + "\n",
        encoding="utf-8",
    )
    print("SYNTHETIC_ACCEPTANCE_EVIDENCE "
          + json.dumps(js_evidence, sort_keys=True, ensure_ascii=False))
