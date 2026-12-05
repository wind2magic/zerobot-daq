"""P2 cv24/cv25 发布探针的纯函数契约（不启动服务端）。

覆盖：阶段计划、预留夹具与 `feedback_reservation.h::parseReservation` 的字段/标签
形状、混合拒绝的 503+错误码判据、认证 touch/业务 append 拆分、脱敏，以及固定报告
正文哈希忽略动态 overlay 时间。真实三节点场景由 `scripts/p2_upgrade_probe.py`
在验收 lane 执行，不在本文件重复。
"""

from __future__ import annotations

import hashlib
import importlib.util
import inspect
import re
from pathlib import Path

k_repo_root = Path(__file__).resolve().parents[2]
k_probe_path = k_repo_root / "scripts" / "p2_upgrade_probe.py"


def _load_probe():
    obj_spec = importlib.util.spec_from_file_location("p2_upgrade_probe", k_probe_path)
    obj_module = importlib.util.module_from_spec(obj_spec)
    obj_spec.loader.exec_module(obj_module)
    return obj_module


probe = _load_probe()


def test_plan_orders_narrow_scenario_and_baseline_subset():
    v_full = probe.build_plan({"mode": "full"})
    assert [item["name"] for item in v_full] == [
        "all-old", "mixed", "all-new", "failover-restart", "old-restart",
        "legacy-report",
    ]
    v_baseline = probe.build_plan({"mode": "baseline-old"})
    assert [item["name"] for item in v_baseline] == ["all-old"]


def test_contract_missing_requires_new_bin_and_route():
    assert probe.contract_missing({"mode": "full", "new_bin": "",
                                   "feedback_route": ""}) == [
        "完整模式必须提供 --new-bin",
        "完整模式必须提供 --feedback-route",
    ]
    assert probe.contract_missing({"mode": "full", "new_bin": "/x",
                                   "feedback_route": "/v1/feedback/episodes/reserve"}) == []
    assert probe.contract_missing({"mode": "baseline-old"}) == []


def test_feedback_fixture_matches_reservation_header_contract():
    js = probe.feedback_fixture()
    assert re.fullmatch(r"[0-9a-f]{64}", js["raw_sha256"])
    assert js["size_bytes"] == len(probe.k_feedback_raw)
    assert js["raw_path"].endswith(".hdf5")
    assert js["episode_id"] == "robot-p2/batch-p2/attempt-000001"
    assert js["robot_id"] == "robot-p2"
    assert js["collection_batch_id"] == "batch-p2"
    assert js["attempt_index"] == 1
    # parseEpisodeId 只接受 robot/batch/attempt-N 且与三字段一致。
    str_robot, str_batch, str_attempt = js["episode_id"].split("/")
    assert str_robot == js["robot_id"] and str_batch == js["collection_batch_id"]
    assert str_attempt == "attempt-000001"
    # validTags：四个基础标签必须与身份/摘要/来源完全一致。
    assert js["tags"] == {
        "kind": "online_feedback_raw",
        "online_feedback_episode_id": js["episode_id"],
        "online_feedback_raw_sha256": js["raw_sha256"],
        "transfer_id": js["transfer_id"],
    }
    assert set(js["tags"]) <= {
        "kind", "online_feedback_episode_id", "online_feedback_raw_sha256",
        "transfer_id", "online_feedback_source_schema",
    }
    assert re.fullmatch(r"[A-Za-z0-9_-]{1,64}", js["transfer_id"])


def test_feedback_fixture_sha_tracks_bytes():
    js_a = probe.feedback_fixture(b"a")
    js_b = probe.feedback_fixture(b"b")
    assert js_a["raw_sha256"] == hashlib.sha256(b"a").hexdigest()
    assert js_a["size_bytes"] == 1 and js_b["size_bytes"] == 1
    assert js_a["raw_sha256"] != js_b["raw_sha256"]


def test_refusal_requires_503_and_exact_code():
    ok, _ = probe.refusal_ok(503, {"error": {"code": "cluster_version_too_old"}},
                             "cluster_version_too_old", 503)
    assert ok
    ok, str_detail = probe.refusal_ok(
        503, {"error": {"code": "cluster_version_too_old"}},
        "cluster_version_too_old", 409)
    assert not ok and "503" in str_detail
    ok, _ = probe.refusal_ok(409, {"error": {"code": "cluster_version_too_old"}},
                             "cluster_version_too_old", 503)
    assert not ok
    ok, _ = probe.refusal_ok(200, {"ok": True}, "cluster_version_too_old", 503)
    assert not ok
    ok, _ = probe.refusal_ok(503, {"error": {"code": "database_unavailable"}},
                             "cluster_version_too_old", 503)
    assert not ok


def test_append_split_separates_auth_touch_from_business():
    assert probe.append_split(10, 11, 1) == {"raw": 1, "auth_touch": 1,
                                             "business": 0}
    assert probe.append_split(10, 12, 1) == {"raw": 2, "auth_touch": 1,
                                             "business": 1}
    assert probe.append_split(None, 12, 1) is None


def test_claim_verdict_accepts_only_no_business_or_independent_evidence():
    ok, _ = probe.claim_verdict({"raw": 1, "auth_touch": 1, "business": 0}, False)
    assert ok
    ok, _ = probe.claim_verdict({"raw": 2, "auth_touch": 1, "business": 1}, True)
    assert not ok
    ok, _ = probe.claim_verdict(None, True)
    assert ok
    ok, _ = probe.claim_verdict(None, False)
    assert not ok


def test_sanitize_evidence_redacts_secrets_recursively():
    js_raw = {"headers": {"Authorization": "Bearer abc",
                          "X-Project-ID": "p"},
              "session_token": "t",
              "nested": [{"password": "p", "token": "t", "ok": 1}],
              "count": 2}
    js_out = probe.sanitize_evidence(js_raw)
    assert js_out["headers"]["Authorization"] == "<redacted>"
    assert js_out["headers"]["X-Project-ID"] == "p"
    assert js_out["session_token"] == "<redacted>"
    assert js_out["nested"][0] == {"password": "<redacted>",
                                   "token": "<redacted>", "ok": 1}
    assert js_out["count"] == 2


def test_stable_report_sha_ignores_dynamic_overlay_time():
    js_a = {"query_id": "q", "nodes": [1],
            "availability_overlay": {"checked_at": "2026-01-01T00:00:00Z",
                                     "items": []}}
    js_b = {"query_id": "q", "nodes": [1],
            "availability_overlay": {"checked_at": "2026-11-28T00:00:00Z",
                                     "items": []}}
    assert probe.stable_report_sha256(js_a) == probe.stable_report_sha256(js_b)
    js_c = {"query_id": "q", "nodes": [2],
            "availability_overlay": {"checked_at": "2026-01-01T00:00:00Z",
                                     "items": []}}
    assert probe.stable_report_sha256(js_a) != probe.stable_report_sha256(js_c)


def test_contract_from_args_populates_new_bin_for_full_gate():
    args = probe.parse_args([
        "--mode", "full", "--old-bin", "/o", "--new-bin", "/n",
        "--root", "/r", "--out", "/tmp/p2-evidence.json"])
    js_contract = probe._contract_from_args(args)
    assert js_contract["new_bin"] == "/n"
    assert probe.contract_missing(js_contract) == []

    args_missing = probe.parse_args([
        "--mode", "full", "--old-bin", "/o",
        "--root", "/r", "--out", "/tmp/p2-evidence.json"])
    assert probe.contract_missing(probe._contract_from_args(args_missing)) == [
        "完整模式必须提供 --new-bin"]


def test_fresh_root_creates_missing_and_accepts_empty(tmp_path):
    path_missing = tmp_path / "new-root" / "nested"
    assert probe._fresh_root(path_missing) == path_missing.resolve()
    assert path_missing.is_dir()
    path_empty = tmp_path / "empty-root"
    path_empty.mkdir()
    assert probe._fresh_root(path_empty) == path_empty.resolve()


def test_fresh_root_rejects_nonempty_and_preserves_content(tmp_path):
    path_root = tmp_path / "populated"
    path_root.mkdir()
    path_marker = path_root / "evidence.json"
    path_marker.write_text("must survive", encoding="utf-8")
    try:
        probe._fresh_root(path_root)
    except RuntimeError as errorException:
        assert "非空" in str(errorException)
    else:
        raise AssertionError("非空根必须被拒绝")
    assert path_marker.read_text(encoding="utf-8") == "must survive"
    assert path_marker.exists()


def test_fresh_root_rejects_repo_root():
    try:
        probe._fresh_root(probe.matrix.repo_root())
    except RuntimeError as errorException:
        assert "危险" in str(errorException)
    else:
        raise AssertionError("仓库根必须被拒绝")


def test_voter_set_consensus_requires_identical_per_node_sets():
    js_same = probe.voter_set_consensus(
        [["node-1", "node-2", "node-3"], ["node-3", "node-1", "node-2"],
         ["node-2", "node-3", "node-1"]])
    assert js_same["agree"] is True
    assert js_same["consensus"] == ["node-1", "node-2", "node-3"]

    # 一个节点少报成员时，并集仍是三台，但逐节点集合不一致，必须不收敛。
    js_diff = probe.voter_set_consensus(
        [["node-1", "node-2", "node-3"], ["node-1", "node-3"],
         ["node-1", "node-2", "node-3"]])
    assert js_diff["agree"] is False
    assert js_diff["consensus"] == []
    assert js_diff["union"] == ["node-1", "node-2", "node-3"]

    assert probe.voter_set_consensus([])["agree"] is False


def test_pin_matches_requires_manifest_digest_not_just_package_version_state():
    js_expected = {"package_id": "p" * 32, "version": 1,
                   "manifest_digest": "a" * 64}
    js_ok = {"package_id": "p" * 32, "version": 1,
             "manifest_digest": "a" * 64, "state": "published",
             "claimed": True}
    ok, _ = probe.pin_matches(js_expected, js_ok)
    assert ok

    js_wrong_digest = dict(js_ok, manifest_digest="b" * 64)
    ok, str_detail = probe.pin_matches(js_expected, js_wrong_digest)
    assert not ok and "manifest_digest" in str_detail

    js_missing_digest = {"package_id": "p" * 32, "version": 1,
                         "state": "published", "claimed": True}
    ok, _ = probe.pin_matches(js_expected, js_missing_digest)
    assert not ok

    js_not_published = dict(js_ok, state="reserved")
    ok, _ = probe.pin_matches(js_expected, js_not_published)
    assert not ok

    js_not_claimed = dict(js_ok, claimed=False)
    ok, _ = probe.pin_matches(js_expected, js_not_claimed)
    assert not ok


def test_conflict_requires_409_feedback_episode_conflict():
    ok, _ = probe.conflict_ok(
        409, {"error": {"code": "feedback_episode_conflict"}})
    assert ok
    ok, _ = probe.conflict_ok(409, {"error": {"code": "invalid_state"}})
    assert not ok
    ok, _ = probe.conflict_ok(200, {"package_id": "p" * 32})
    assert not ok
    ok, _ = probe.conflict_ok(409, {"error": {"code": ""}})
    assert not ok


def test_version_refusal_requires_structured_event_and_exact_versions():
    v_good = [{"event": "engine.command_version_incompatible",
               "required_command_version": 25,
               "supported_command_version": 23, "phase": "startup"}]
    js_ev = probe.version_refusal_evidence(v_good, 25, 23)
    assert js_ev["observed"] is True
    assert js_ev["event"] == "engine.command_version_incompatible"

    # 冻结 cv23 二进制实际写的是 rejected；结构化字段相同，仍可接受。
    v_legacy = [{"event": "engine.command_version_rejected",
                 "required_command_version": 25,
                 "supported_command_version": 23}]
    assert probe.version_refusal_evidence(v_legacy, 25, 23)["observed"] is True

    v_wrong_versions = [{"event": "engine.command_version_incompatible",
                         "required_command_version": 24,
                         "supported_command_version": 23}]
    assert probe.version_refusal_evidence(v_wrong_versions, 25, 23)["observed"] is False

    v_text_only = [{"event": "engine.startup",
                    "message": "watermark command version unsupported"}]
    assert probe.version_refusal_evidence(v_text_only, 25, 23)["observed"] is False


def test_raft_point_advanced_requires_every_voter_applied_and_commit():
    js_before = {"node-1": {"term": 3, "commit_index": 10, "applied_index": 10,
                            "watermark": 23},
                 "node-2": {"term": 3, "commit_index": 10, "applied_index": 10,
                            "watermark": 23},
                 "node-3": {"term": 3, "commit_index": 10, "applied_index": 10,
                            "watermark": 23}}
    js_after = {"node-1": {"term": 3, "commit_index": 12, "applied_index": 12,
                           "watermark": 24},
                "node-2": {"term": 3, "commit_index": 12, "applied_index": 12,
                           "watermark": 24},
                "node-3": {"term": 3, "commit_index": 12, "applied_index": 12,
                           "watermark": 24}}
    ok, _ = probe._raft_point_advanced(js_before, js_after)
    assert ok

    js_stuck = dict(js_after)
    js_stuck["node-2"] = dict(js_after["node-2"], applied_index=10)
    ok, str_detail = probe._raft_point_advanced(js_before, js_stuck)
    assert not ok and "node-2" in str_detail

    js_missing = dict(js_after)
    js_missing["node-3"] = dict(js_after["node-3"], commit_index=None)
    ok, _ = probe._raft_point_advanced(js_before, js_missing)
    assert not ok


def test_leader_counter_delta_reads_only_actual_leader():
    js_before = {"node-1": {"propose_appended": 5},
                 "node-2": {"propose_appended": 0}}
    js_after = {"node-1": {"propose_appended": 7},
                "node-2": {"propose_appended": 99}}
    ok, _ = probe._leader_counter_delta(js_before, js_after, "node-1")
    assert ok

    js_same = {"node-1": {"propose_appended": 5},
               "node-2": {"propose_appended": 99}}
    ok, str_detail = probe._leader_counter_delta(js_before, js_same, "node-1")
    assert not ok and "node-1" in str_detail

    js_missing = {"node-1": {"propose_appended": None},
                  "node-2": {"propose_appended": 99}}
    ok, _ = probe._leader_counter_delta(js_before, js_missing, "node-1")
    assert not ok


def test_run_full_uses_returned_all_new_watermark_not_evidence_key():
    """回归：all-new 水位曾只放在 all_new.claim.watermark，旧旧重启读顶层 KeyError。"""
    str_run_full = inspect.getsource(probe.run_full)
    assert 'js_new["watermark"]' in str_run_full
    assert 'js_evidence["all_new"]["watermark"]' not in str_run_full
    str_all_new = inspect.getsource(probe.stage_all_new)
    # 顶层 all_new.watermark 与返回值各出现一次，供证据与旧重启共用。
    assert str_all_new.count('"watermark": js_watermark') >= 2
