"""接收器恢复边界：raw 预留/pin 独立于证据、claim 不被冲突覆盖、disabled 会重试。

这些用例只使用 ``sp_admin.feedback`` 的公开接收 API 与一个内存假客户端；不启动服务端、
不依赖另一 owner 的集成测试夹具，重点固定 release blocker 的回归条件。
"""

from __future__ import annotations

import hashlib
import json
import sys
import time
import types
from pathlib import Path

import pytest

from sp_admin import feedback
from sp_admin import cli as admin_cli
from sp_client.errors import SpConflictError
from sp_client.models import BlobRef, ManifestResult, PackageInfo, PublishResult, VersionInfo


k_project = "p" * 32


def _sha(by_data: bytes) -> str:
    return hashlib.sha256(by_data).hexdigest()


def _bundle(path_root: Path, str_transfer: str, str_raw_rel: str,
            by_raw: bytes, *, str_episode: str = "robot-1/batch-1/attempt-1",
            opt_binding=None, str_mode: str = "full",
            str_status: str = "ready"):
    path_root.mkdir(parents=True, exist_ok=True)
    (path_root / "metadata").mkdir(parents=True, exist_ok=True)
    path_raw = path_root / str_raw_rel
    path_raw.parent.mkdir(parents=True, exist_ok=True)
    path_raw.write_bytes(by_raw)
    js_binding = opt_binding or {
        "identity_status": "missing",
        "missing_reason": "legacy_record_without_runtime_session",
    }
    # episode_id 与 robot/batch/attempt 字段必须自洽；允许 attempt 前导零别名。
    v_parts = str_episode.split("/")
    if len(v_parts) != 3 or not v_parts[2].startswith("attempt-") or \
            not v_parts[2][len("attempt-"):].isdigit():
        raise AssertionError("测试 episode_id 必须是 robot/batch/attempt-N: " +
                             str_episode)
    js_summary = {
        "episode_id": str_episode,
        "robot_id": v_parts[0],
        "collection_batch_id": v_parts[1],
        "attempt_index": int(v_parts[2][len("attempt-"):]),
        "started_at": "2026-11-27T09:00:00Z",
        "ended_at": "2026-11-27T09:01:00Z",
        "recording_status": "saved",
        "deployment_ref": js_binding,
    }
    js_metadata = dict(js_summary, schema_version=1)
    (path_root / "episode_summaries.jsonl").write_bytes(
        (json.dumps(js_summary, sort_keys=True) + "\n").encode())
    (path_root / "metadata/attempt-1.json").write_bytes(
        json.dumps(js_metadata, sort_keys=True).encode())
    (path_root / "manifest.json").write_bytes(b"{}\n")
    (path_root / "checksums.sha256").write_bytes(b"not-used-by-fake-bundle\n")

    map_files = {}
    for str_rel in ("manifest.json", "checksums.sha256",
                    "episode_summaries.jsonl", "metadata/attempt-1.json",
                    str_raw_rel):
        path_file = path_root / str_rel
        by_data = path_file.read_bytes()
        map_files[str_rel] = {
            "path_file": path_file,
            "sha256": _sha(by_data),
            "size_bytes": len(by_data),
            "status": "verified",
        }
    js_report = {
        "transfer_id": str_transfer,
        "manifest_sha256": _sha(("manifest-" + str_transfer).encode()),
        "checksums_sha256": _sha(("checksums-" + str_transfer).encode()),
        "created_at": "2026-11-27T10:00:00Z",
        "files": map_files,
        "episodes": [{
            "episode_id": str_episode,
            "delivery_mode": str_mode,
            "status": str_status,
            "issues": [],
            "summary": js_summary,
            "summary_line": 1,
            "metadata": js_metadata,
            "deployment_identity": js_binding,
            "raw_path": str_raw_rel if str_mode == "full" else None,
            "metadata_path": ("metadata/attempt-1.json"
                              if str_mode == "full" else None),
            "log_paths": [],
        }],
        "batch_issues": [],
    }
    return js_report


def _install_bundle(monkeypatch, js_report: dict) -> None:
    mod = types.ModuleType("sp_admin.feedback_bundle")
    mod.verify_bundle = lambda path_input: js_report
    monkeypatch.setitem(sys.modules, "sp_admin.feedback_bundle", mod)
    import sp_admin

    monkeypatch.setattr(sp_admin, "feedback_bundle", mod, raising=False)


class _FakeClient:
    def __init__(self) -> None:
        self.endpoint = "http://127.0.0.1:1"
        self.project = k_project
        self.packages = {}
        self.versions = {}
        self.n_pkg = 0
        self.upload_paths = []
        self.fail_evidence = False
        self.blob_sizes = {}
        self.blob_shas = {}
        # 服务端 episode 预留：规范身份 -> 固定包/版本/首个发布意图。
        self.reservations = {}
        self.res_versions = {}
        self.raw_packages = []
        self.n_set_manifest = 0
        self.manifest_calls = []
        self.reserve_calls = []
        self.fail_reserve_package = None

    def _canonical(self, js_request):
        return (str(js_request["robot_id"]),
                str(js_request["collection_batch_id"]),
                int(js_request["attempt_index"]))

    def _reservation_view(self, js_reserved):
        js_out = dict(js_reserved)
        js_version = self.versions.get((js_reserved["package_id"],
                                        int(js_reserved["version"])))
        if js_version is not None:
            js_out["version_state"] = js_version["state"]
            js_out["manifest_set"] = js_version["manifest"] is not None
            if js_version.get("digest"):
                js_out["manifest_digest"] = js_version["digest"]
            if js_version["state"] == "PUBLISHED":
                js_out["state"] = "published"
        return js_out

    def reserve_feedback_raw(self, js_request, opt_idempotency_key=None):
        self.reserve_calls.append(dict(js_request))
        js_adopt = js_request.get("adopt")
        if isinstance(js_adopt, dict) and \
                js_adopt.get("package_id") == self.fail_reserve_package:
            raise RuntimeError("simulated server failure token=SECRET-TOKEN")
        key = self._canonical(js_request)
        if isinstance(js_adopt, dict):
            str_pkg = js_adopt["package_id"]
            n_ver = int(js_adopt["version"])
            js_version = self.versions.get((str_pkg, n_ver))
            if js_version is None or js_version["state"] not in ("PUBLISHED", "DRAFT"):
                raise SpConflictError("接管版本状态不可接管",
                                      opt_status=409, opt_code="invalid_state")
            existing = self.reservations.get(key)
            if existing is not None:
                if existing["package_id"] != str_pkg or \
                        int(existing["version"]) != n_ver:
                    raise SpConflictError("已由其他包接管",
                                          opt_status=409,
                                          opt_code="feedback_episode_conflict")
                return dict(self._reservation_view(existing), claimed=True)
            str_digest = js_version.get("digest") or ""
            str_adopt_digest = js_adopt.get("manifest_digest") or ""
            if str_adopt_digest and str_adopt_digest != str_digest:
                raise SpConflictError("接管版本摘要不一致",
                                      opt_status=409, opt_code="invalid_state")
            js_manifest = js_version.get("manifest")
            str_raw_path = js_request["raw_path"]
            js_tags = dict(js_request["tags"])
            str_transfer = js_request["transfer_id"]
            if isinstance(js_manifest, dict):
                js_manifest_tags = ((js_manifest.get("metadata") or {}).get("tags") or {})
                v_raw = [entry for entry in js_manifest.get("entries") or []
                         if entry.get("role") == "raw"]
                if len(v_raw) != 1:
                    raise SpConflictError("接管清单 raw 不唯一",
                                          opt_status=422, opt_code="invalid_manifest")
                str_raw_path = v_raw[0]["path"]
                js_tags = {k: js_manifest_tags[k] for k in
                           ("kind", "online_feedback_episode_id",
                            "online_feedback_raw_sha256", "transfer_id")}
                str_transfer = js_tags["transfer_id"]
            res = {
                "episode_id": js_request["episode_id"],
                "state": "published" if js_version["state"] == "PUBLISHED" else "reserved",
                "package_id": str_pkg,
                "version": n_ver,
                "raw_path": str_raw_path,
                "raw_sha256": js_request["raw_sha256"],
                "size_bytes": int(js_request["size_bytes"]),
                "transfer_id": str_transfer,
                "tags": js_tags,
                "manifest_digest": str_digest,
                "manifest_set": js_manifest is not None,
                "version_state": js_version["state"],
                "claimed": False,
                "created_at": "2026-11-27T10:00:00Z",
                "published_at": "2026-11-27T10:01:00Z"
                if js_version["state"] == "PUBLISHED" else None,
            }
            self.reservations[key] = res
            self.res_versions[(str_pkg, n_ver)] = key
            return dict(res)
        existing = self.reservations.get(key)
        if existing is not None:
            if existing["raw_sha256"] != js_request["raw_sha256"] or \
                    int(existing["size_bytes"]) != int(js_request["size_bytes"]):
                raise SpConflictError(
                    "同一 episode 身份已预留不同的原始字节",
                    opt_status=409, opt_code="feedback_episode_conflict")
            return dict(self._reservation_view(existing), claimed=True)
        self.n_pkg += 1
        str_pkg = f"{self.n_pkg:032x}"
        self.packages[str_pkg] = {"latest": 0}
        self.versions[(str_pkg, 1)] = {
            "state": "DRAFT", "manifest": None, "digest": None}
        res = {
            "episode_id": js_request["episode_id"],
            "state": "reserved",
            "package_id": str_pkg,
            "version": 1,
            "raw_path": js_request["raw_path"],
            "raw_sha256": js_request["raw_sha256"],
            "size_bytes": int(js_request["size_bytes"]),
            "transfer_id": js_request["transfer_id"],
            "tags": dict(js_request["tags"]),
            "manifest_digest": None,
            "manifest_set": False,
            "version_state": "DRAFT",
            "claimed": False,
            "created_at": "2026-11-27T10:00:00Z",
            "published_at": None,
        }
        self.reservations[key] = res
        self.res_versions[(str_pkg, 1)] = key
        self.raw_packages.append(str_pkg)
        return dict(res)

    def session(self):
        return {"current_project_id": self.project,
                "projects": [{"project_id": self.project, "can_write": True}]}

    def upload_file(self, path, opt_idempotency_key=None):
        path_file = Path(path)
        self.upload_paths.append(str(path_file))
        digest = _sha(path_file.read_bytes())
        ref = BlobRef(digest[:32], path_file.stat().st_size, digest)
        self.blob_sizes[ref.str_blob_id] = ref.n_size
        self.blob_shas[ref.str_blob_id] = ref.str_sha256
        return ref

    def create_package(self, opt_idempotency_key=None):
        if self.fail_evidence and ":evi:" in str(opt_idempotency_key):
            raise RuntimeError("simulated evidence publish failure")
        self.n_pkg += 1
        str_pkg = f"{self.n_pkg:032x}"
        self.packages[str_pkg] = {"latest": 0}
        return PackageInfo(str_pkg, 0)

    def create_version(self, str_pkg, n_parent, opt_note=None, opt_source=None,
                       opt_idempotency_key=None):
        assert n_parent == self.packages[str_pkg]["latest"], (n_parent, self.packages)
        n_version = n_parent + 1
        self.packages[str_pkg]["latest"] = n_version
        self.versions[(str_pkg, n_version)] = {
            "state": "DRAFT", "manifest": None, "digest": None}
        return VersionInfo(str_pkg, n_version, "DRAFT", opt_latest_version=n_version)

    def set_manifest(self, str_pkg, n_version, js_manifest):
        from sp_client.manifest import validate_manifest

        validate_manifest(js_manifest)
        self.n_set_manifest += 1
        self.manifest_calls.append(str_pkg)
        js_version = self.versions[(str_pkg, n_version)]
        if js_version["manifest"] is not None:
            raise SpConflictError("预留目标已有并发清单，拒绝覆盖",
                                  opt_status=409, opt_code="invalid_state")
        digest = _sha(json.dumps(js_manifest, sort_keys=True,
                                 separators=(",", ":")).encode())
        js_version["manifest"] = js_manifest
        js_version["digest"] = digest
        return ManifestResult(str_pkg, n_version, "DRAFT", digest,
                              len(js_manifest["entries"]))

    def publish_version(self, str_pkg, n_version, str_digest,
                        opt_idempotency_key=None):
        js_version = self.versions[(str_pkg, n_version)]
        js_version["state"] = "PUBLISHED"
        str_key = self.res_versions.get((str_pkg, n_version))
        if str_key is not None:
            js_res = self.reservations[str_key]
            js_res["state"] = "published"
            js_res["manifest_digest"] = js_version.get("digest")
        return PublishResult(str_pkg, n_version, "PUBLISHED", n_version)

    def get_version(self, str_pkg, n_version):
        from sp_client.errors import SpNotFoundError

        js_version = self.versions.get((str_pkg, n_version))
        if js_version is None:
            raise SpNotFoundError("not found", opt_status=404)
        opt_manifest = None
        if js_version["manifest"] is not None:
            v_entries = [
                dict(js_entry,
                     size=self.blob_sizes.get(js_entry["blob_id"], 0),
                     sha256=self.blob_shas.get(js_entry["blob_id"]))
                for js_entry in js_version["manifest"]["entries"]
            ]
            opt_manifest = {"entries": v_entries}
            if js_version["manifest"].get("metadata") is not None:
                opt_manifest["metadata"] = js_version["manifest"]["metadata"]
        return VersionInfo(str_pkg, n_version, js_version["state"],
                           opt_manifest_digest=js_version["digest"],
                           opt_manifest=opt_manifest)


def _receive(path_root: Path, path_state: Path, client: _FakeClient, *,
             b_register_lineage: bool = False):
    return feedback.receive_feedback(
        path_root, path_state, client=client,
        received_by="receiver-001", handed_over_by="operator-007",
        register_lineage=b_register_lineage,
    )


def test_raw_pin_survives_evidence_failure_and_new_transfer_reuses(
        monkeypatch, tmp_path):
    """证据失败不丢 raw pin；同 SHA 新 transfer 复用，异 SHA 冲突且不上传。"""

    client = _FakeClient()
    path_state = tmp_path / "state"
    root_one = tmp_path / "bundle-one"
    _install_bundle(monkeypatch, _bundle(
        root_one, "transfer-one", "raw/a.hdf5", b"RAW-A"))
    client.fail_evidence = True
    js_first = _receive(root_one, path_state, client)
    js_item = js_first["items"][0]
    assert js_item["receipt_status"] == "imported", js_item
    assert js_item["raw"] is not None, js_item
    assert js_first["evidence"] is None, js_first
    str_raw_pkg = js_item["raw"]["package_id"]

    client.fail_evidence = False
    root_reuse = tmp_path / "bundle-reuse"
    _install_bundle(monkeypatch, _bundle(
        root_reuse, "transfer-reuse", "nested/other.hdf5", b"RAW-A"))
    v_uploads_before = len(client.upload_paths)
    js_reuse = _receive(root_reuse, path_state, client)
    js_reuse_item = js_reuse["items"][0]
    assert js_reuse_item["receipt_status"] == "already_received", js_reuse_item
    assert js_reuse_item["raw"]["package_id"] == str_raw_pkg, js_reuse_item
    assert js_reuse_item["raw"]["package_path"] == "raw/a.hdf5", js_reuse_item
    assert js_reuse_item["raw"]["transfer_path"] == "nested/other.hdf5", js_reuse_item
    assert not any(str(path).endswith("nested/other.hdf5")
                   for path in client.upload_paths[v_uploads_before:]), client.upload_paths

    root_conflict = tmp_path / "bundle-conflict"
    _install_bundle(monkeypatch, _bundle(
        root_conflict, "transfer-conflict", "raw/changed.hdf5", b"RAW-B"))
    v_uploads_before = len(client.upload_paths)
    js_conflict = _receive(root_conflict, path_state, client)
    js_conflict_item = js_conflict["items"][0]
    assert js_conflict_item["receipt_status"] == "conflict", js_conflict_item
    assert js_conflict_item["raw"] is None, js_conflict_item
    assert not any(str(path).endswith("raw/changed.hdf5")
                   for path in client.upload_paths[v_uploads_before:]), client.upload_paths


def test_lineage_claim_conflict_keeps_first_accepted_claim(
        monkeypatch, tmp_path):
    """同物理 episode 的变更绑定只登记冲突，不覆盖既有规范化 claim。"""

    client = _FakeClient()
    path_state = tmp_path / "state"
    root_one = tmp_path / "bundle-one"
    _install_bundle(monkeypatch, _bundle(
        root_one, "transfer-one", "raw/a.hdf5", b"RAW-A"))
    js_first = _receive(root_one, path_state, client)
    assert js_first["items"][0]["lineage"]["payload_sha256"], js_first
    str_first_claim = js_first["items"][0]["lineage"]["payload_sha256"]
    store = feedback._StateStore(path_state, client.endpoint, client.project)
    str_before = store.load_episode(
        "robot-1/batch-1/attempt-1")["lineage_payload_sha256"]

    root_alias = tmp_path / "bundle-alias"
    _install_bundle(monkeypatch, _bundle(
        root_alias, "transfer-alias", "raw/alias.hdf5", b"RAW-A"))
    js_alias = _receive(root_alias, path_state, client)["items"][0]
    assert js_alias["receipt_status"] == "already_received", js_alias
    assert js_alias["lineage"]["payload_sha256"] == str_first_claim
    assert not any(issue["reason"] == "lineage_claim_conflict"
                   for issue in js_alias["issues"]), js_alias
    root_second = tmp_path / "bundle-second"
    _install_bundle(monkeypatch, _bundle(
        root_second, "transfer-second", "raw/b.hdf5", b"RAW-A",
        str_episode="robot-1/batch-1/attempt-000001",
        opt_binding={"identity_status": "not_applicable"}))
    assert feedback._lineage_record_id(
        "robot-1/batch-1/attempt-1") == feedback._lineage_record_id(
            "robot-1/batch-1/attempt-000001")
    js_second = _receive(root_second, path_state, client)
    js_item = js_second["items"][0]
    assert js_item["receipt_status"] == "already_received", js_item
    assert any(js_issue["reason"] == "lineage_claim_conflict"
               for js_issue in js_item["issues"]), js_item
    assert js_item["lineage"] is None, js_item
    str_after = store.load_episode(
        "robot-1/batch-1/attempt-1")["lineage_payload_sha256"]
    assert str_after == str_before == str_first_claim


def test_legacy_episode_index_is_found_through_padded_attempt_alias(tmp_path):
    client = _FakeClient()
    path_state = tmp_path / "state"
    store = feedback._StateStore(path_state, client.endpoint, client.project)
    store.ensure()
    js_legacy = {
        "schema_version": 1,
        "episode_id": "robot-1/batch-1/attempt-3",
        "raw": {"package_id": "legacy-package"},
    }
    path_legacy = store.path_episodes / (
        _sha(b"robot-1/batch-1/attempt-3") + ".json")
    path_legacy.write_text(json.dumps(js_legacy), encoding="utf-8")

    assert store.load_episode(
        "robot-1/batch-1/attempt-000003") == js_legacy


def test_disabled_lineage_retries_and_requires_retry(monkeypatch, tmp_path):
    """显式请求血缘时 disabled 不是终态：下一次接收继续尝试，且 CLI 语义为需重试。"""

    client = _FakeClient()
    path_state = tmp_path / "state"
    root_one = tmp_path / "bundle-one"
    _install_bundle(monkeypatch, _bundle(
        root_one, "transfer-one", "raw/a.hdf5", b"RAW-A"))
    monkeypatch.setattr(feedback, "_submit_lineage",
                        lambda *args, **kwargs: {
                            "status": "disabled", "terminal": False, "issues": []})
    js_disabled = _receive(root_one, path_state, client, b_register_lineage=True)
    assert js_disabled["lineage"]["status"] == "disabled", js_disabled
    assert js_disabled["batch_status"] == "partial", js_disabled
    assert js_disabled["retry_required"] is True, js_disabled
    str_evidence_version = js_disabled["evidence"]["version"]
    str_raw_pkg = js_disabled["items"][0]["raw"]["package_id"]

    monkeypatch.setattr(feedback, "_submit_lineage",
                        lambda *args, **kwargs: {
                            "status": "submitted", "terminal": False,
                            "import_id": "a" * 32, "state": "QUEUED",
                            "queued": True, "issues": [],
                            "submitted_at": "2026-11-27T10:05:00Z",
                            "index_path": "lineage-index.json",
                            "index_sha256": "b" * 64,
                            "transfer_manifest_path": "lineage-transfer-manifest.json",
                            "transfer_manifest_sha256": "c" * 64})
    js_retry = _receive(root_one, path_state, client, b_register_lineage=True)
    assert js_retry["lineage"]["status"] == "submitted", js_retry
    assert js_retry["lineage"]["import_id"] == "a" * 32, js_retry
    assert js_retry["evidence"]["version"] > str_evidence_version, js_retry
    assert js_retry["items"][0]["raw"]["package_id"] == str_raw_pkg, js_retry
    assert js_retry["retry_required"] is False, js_retry


def test_uncertain_create_ttl_is_not_extended_on_retry(monkeypatch, tmp_path):
    """重复进入 creating_* 不得刷新 started_at，否则 TTL 永远不会到期。"""

    client = _FakeClient()
    store = feedback._StateStore(tmp_path / "state", client.endpoint, client.project)
    store.ensure()
    journal = {
        "schema_version": feedback.k_state_schema_version,
        "endpoint": client.endpoint,
        "project_id": client.project,
        "transfer_id": "transfer-ttl",
        "raw_ops": {},
    }
    js_op = {"stage": "creating_package", "started_at": 0}
    with pytest.raises(feedback.FeedbackError):
        feedback._ensure_created(client, journal, js_op, "ttl-scope", store)

    n_started = int(time.time()) - 10
    js_op = {"stage": "creating_package", "started_at": n_started}

    def _fail_create(opt_idempotency_key=None):
        raise RuntimeError("simulated uncertain create")

    monkeypatch.setattr(client, "create_package", _fail_create)
    with pytest.raises(RuntimeError):
        feedback._ensure_created(client, journal, js_op, "ttl-scope", store)
    assert js_op["started_at"] == n_started, js_op

    # 证据版本同样：旧 started_at 超过 TTL 必须 fail closed，且不调用 create_version。
    js_evidence_journal = {
        "schema_version": feedback.k_state_schema_version,
        "endpoint": client.endpoint,
        "project_id": client.project,
        "transfer_id": "transfer-ttl-evidence",
        "evidence": {
            "op": {"package_id": "1" * 32, "stage": "creating_version",
                   "started_at": 0},
            "versions": [],
        },
    }
    monkeypatch.setattr(client, "create_version",
                        lambda *args, **kwargs: pytest.fail("must not create"))
    with pytest.raises(feedback.FeedbackError):
        feedback._publish_evidence(
            client, js_evidence_journal,
            {"receipt.json": {"path_file": tmp_path / "receipt.json",
                              "sha256": "a" * 64, "size_bytes": 1,
                              "role": "raw"}},
            {}, store)


def test_checkpointed_manifest_digest_must_match_staged_bytes(
        monkeypatch, tmp_path):
    """已 checkpoint 的旧摘要不能在新暂存内容上发布；必须 fail closed。"""

    client = _FakeClient()
    store = feedback._StateStore(tmp_path / "state", client.endpoint, client.project)
    store.ensure()
    path_raw = tmp_path / "raw.bin"
    by_raw = b"new-staged-bytes"
    path_raw.write_bytes(by_raw)
    str_pkg = "2" * 32
    client.packages[str_pkg] = {"latest": 1}
    client.versions[(str_pkg, 1)] = {
        "state": "DRAFT",
        "manifest": {"metadata": {"tags": {"kind": "old"}}, "entries": []},
        "digest": "o" * 64,
    }
    journal = {
        "schema_version": feedback.k_state_schema_version,
        "endpoint": client.endpoint,
        "project_id": client.project,
        "transfer_id": "transfer-stale",
        "raw_ops": {},
    }
    js_op = {
        "role": "raw",
        "package_id": str_pkg,
        "version": 1,
        "stage": "manifest_set",
        "manifest_digest": "d" * 64,
        "blobs": {},
    }
    v_files = [{
        "path": "raw/new.bin",
        "role": "raw",
        "sha256": _sha(by_raw),
        "size_bytes": len(by_raw),
        "path_file": path_raw,
    }]
    monkeypatch.setattr(client, "publish_version",
                        lambda *args, **kwargs: pytest.fail("must not publish old digest"))
    with pytest.raises(feedback.FeedbackError):
        feedback._publish_package(
            client, journal, js_op, v_files, {"kind": "new"}, "stale-scope",
            "stale", store)


def test_pending_full_then_full_is_first_raw_and_owner_pin_recovery(
        monkeypatch, tmp_path):
    """pending_full→full 首次 raw 记 imported；owner 已发布 op 先持久化 pin 再复用。"""

    client = _FakeClient()
    path_state = tmp_path / "state"
    str_episode = "robot-1/batch-1/attempt-2"
    root_pending = tmp_path / "bundle-pending"
    _install_bundle(monkeypatch, _bundle(
        root_pending, "transfer-pending", "raw/pending.hdf5", b"RAW-P",
        str_episode=str_episode, str_mode="pending_full",
        str_status="pending_full"))
    js_pending = _receive(root_pending, path_state, client)
    assert js_pending["items"][0]["receipt_status"] == "pending_full", js_pending
    assert js_pending["items"][0]["raw"] is None, js_pending

    root_full = tmp_path / "bundle-full-after-pending"
    _install_bundle(monkeypatch, _bundle(
        root_full, "transfer-full-after-pending", "raw/full.hdf5", b"RAW-P",
        str_episode=str_episode))
    js_first_raw = _receive(root_full, path_state, client)
    assert js_first_raw["items"][0]["receipt_status"] == "imported", js_first_raw
    assert js_first_raw["items"][0]["raw"] is not None, js_first_raw

    # 同 episode/同 raw 的新 transfer 由服务端 episode 索引恢复固定 pin：
    # 不上传第二个 raw、不新建包，回执记 already_received。
    str_owner_episode = "robot-1/batch-1/attempt-3"
    root_owner = tmp_path / "bundle-owner"
    _install_bundle(monkeypatch, _bundle(
        root_owner, "transfer-owner", "raw/owner.hdf5", b"RAW-OWNER",
        str_episode=str_owner_episode))
    js_owner = _receive(root_owner, path_state, client)
    js_owner_pin = js_owner["items"][0]["raw"]
    assert js_owner_pin is not None, js_owner
    n_packages_before = len(client.raw_packages)

    root_replay = tmp_path / "bundle-owner-replay"
    _install_bundle(monkeypatch, _bundle(
        root_replay, "transfer-owner-replay", "nested/owner-copy.hdf5",
        b"RAW-OWNER", str_episode="robot-1/batch-1/attempt-000003"))
    v_uploads_before = len(client.upload_paths)
    js_replay = _receive(root_replay, path_state, client)
    js_replay_item = js_replay["items"][0]
    assert js_replay_item["receipt_status"] == "already_received", js_replay_item
    assert js_replay_item["raw"]["package_id"] == js_owner_pin["package_id"],         js_replay_item
    assert js_replay_item["raw"]["package_path"] == "raw/owner.hdf5", js_replay_item
    assert len(client.raw_packages) == n_packages_before, client.raw_packages
    assert not any(str(path).endswith("nested/owner-copy.hdf5")
                   for path in client.upload_paths[v_uploads_before:]), client.upload_paths


def test_distinct_state_dirs_same_raw_reuse_and_different_raw_conflict(
        monkeypatch, tmp_path):
    """不同 state-dir 的精确重放必须复用服务端 pin；异字节 409 且不上传。"""

    client = _FakeClient()
    root_one = tmp_path / "bundle-one"
    _install_bundle(monkeypatch, _bundle(
        root_one, "transfer-one", "raw/a.hdf5", b"RAW-A"))
    js_one = _receive(root_one, tmp_path / "state-one", client)
    js_one_item = js_one["items"][0]
    assert js_one_item["receipt_status"] == "imported", js_one_item
    str_pkg = js_one_item["raw"]["package_id"]
    n_packages_before = len(client.raw_packages)

    root_two = tmp_path / "bundle-two"
    _install_bundle(monkeypatch, _bundle(
        root_two, "transfer-two", "nested/other.hdf5", b"RAW-A"))
    v_uploads_before = len(client.upload_paths)
    js_two = _receive(root_two, tmp_path / "state-two", client)
    js_two_item = js_two["items"][0]
    assert js_two_item["receipt_status"] == "already_received", js_two_item
    assert js_two_item["raw"]["package_id"] == str_pkg, js_two_item
    assert js_two_item["raw"]["package_path"] == "raw/a.hdf5", js_two_item
    assert js_two_item["raw"]["transfer_path"] == "nested/other.hdf5", js_two_item
    assert len(client.raw_packages) == n_packages_before, client.raw_packages
    assert not any(str(path).endswith("nested/other.hdf5")
                   for path in client.upload_paths[v_uploads_before:]), client.upload_paths

    root_three = tmp_path / "bundle-three"
    _install_bundle(monkeypatch, _bundle(
        root_three, "transfer-three", "raw/changed.hdf5", b"RAW-B"))
    v_uploads_before = len(client.upload_paths)
    js_three = _receive(root_three, tmp_path / "state-three", client)
    js_three_item = js_three["items"][0]
    assert js_three_item["receipt_status"] == "conflict", js_three_item
    assert js_three_item["raw"] is None, js_three_item
    assert not any(str(path).endswith("raw/changed.hdf5")
                   for path in client.upload_paths[v_uploads_before:]), client.upload_paths


def test_padded_attempt_alias_is_same_physical_episode(monkeypatch, tmp_path):
    """attempt-3 与 attempt-000003 是同一规范身份，不得创建第二个 raw 包。"""

    client = _FakeClient()
    root_one = tmp_path / "bundle-one"
    _install_bundle(monkeypatch, _bundle(
        root_one, "transfer-one", "raw/a.hdf5", b"RAW-A",
        str_episode="robot-1/batch-1/attempt-3"))
    js_one = _receive(root_one, tmp_path / "state-one", client)
    str_pkg = js_one["items"][0]["raw"]["package_id"]

    root_two = tmp_path / "bundle-two"
    _install_bundle(monkeypatch, _bundle(
        root_two, "transfer-two", "raw/b.hdf5", b"RAW-A",
        str_episode="robot-1/batch-1/attempt-000003"))
    js_two = _receive(root_two, tmp_path / "state-two", client)
    js_item = js_two["items"][0]
    assert js_item["receipt_status"] == "already_received", js_item
    assert js_item["raw"]["package_id"] == str_pkg, js_item


def test_published_reservation_recovers_without_upload(monkeypatch, tmp_path):
    """已发布 pin 的恢复只读服务端版本，不上传、不写清单。"""

    client = _FakeClient()
    root_one = tmp_path / "bundle-one"
    _install_bundle(monkeypatch, _bundle(
        root_one, "transfer-one", "raw/a.hdf5", b"RAW-A"))
    js_one = _receive(root_one, tmp_path / "state-one", client)
    js_pin = js_one["items"][0]["raw"]
    assert js_pin is not None, js_one
    v_manifest_calls = list(client.manifest_calls)

    root_two = tmp_path / "bundle-two"
    _install_bundle(monkeypatch, _bundle(
        root_two, "transfer-two", "raw/replay.hdf5", b"RAW-A"))
    v_uploads_before = len(client.upload_paths)
    js_two = _receive(root_two, tmp_path / "state-two", client)
    js_item = js_two["items"][0]
    assert js_item["receipt_status"] == "already_received", js_item
    assert js_item["raw"]["package_id"] == js_pin["package_id"], js_item
    assert js_item["raw"]["manifest_digest"] == js_pin["manifest_digest"], js_item
    assert not any(str(path).endswith("raw/replay.hdf5")
                   for path in client.upload_paths[v_uploads_before:]), client.upload_paths
    assert js_pin["package_id"] not in client.manifest_calls[len(v_manifest_calls):], \
        client.manifest_calls


def test_legacy_local_raw_pin_is_adopted_not_duplicated(monkeypatch, tmp_path):
    """P1 本地已发布 pin 经 adopt 接管，复用同一版本，不新建第二个 raw。"""

    client = _FakeClient()
    path_state = tmp_path / "state"
    store = feedback._StateStore(path_state, client.endpoint, client.project)
    store.ensure()
    str_pkg = "9" * 32
    str_raw_rel = "raw/legacy.hdf5"
    by_raw = b"RAW-LEGACY"
    digest = _sha(b"legacy-manifest")
    js_manifest = {
        "metadata": {"tags": {
            "kind": "online_feedback_raw",
            "online_feedback_episode_id": "robot-1/batch-1/attempt-1",
            "online_feedback_raw_sha256": _sha(by_raw),
            "transfer_id": "transfer-legacy",
        }},
        "entries": [{"path": str_raw_rel, "role": "raw", "blob_id": "a" * 32}],
    }
    client.packages[str_pkg] = {"latest": 1}
    client.versions[(str_pkg, 1)] = {
        "state": "PUBLISHED", "manifest": js_manifest, "digest": digest}
    client.blob_shas["a" * 32] = _sha(by_raw)
    client.blob_sizes["a" * 32] = len(by_raw)
    store.save_episode({
        "schema_version": 1,
        "episode_id": "robot-1/batch-1/attempt-1",
        "stable_identity": {"robot_id": "robot-1", "collection_batch_id": "batch-1",
                            "attempt_index": 1},
        "raw_sha256": _sha(by_raw),
        "size_bytes": len(by_raw),
        "raw": {
            "package_id": str_pkg, "version": 1, "manifest_digest": digest,
            "package_path": str_raw_rel, "sha256": _sha(by_raw),
            "size_bytes": len(by_raw),
        },
    })
    root = tmp_path / "bundle-legacy"
    _install_bundle(monkeypatch, _bundle(
        root, "transfer-legacy", str_raw_rel, by_raw))
    n_packages_before = len(client.raw_packages)
    v_uploads_before = len(client.upload_paths)
    js_out = _receive(root, path_state, client)
    js_item = js_out["items"][0]
    assert js_item["receipt_status"] == "already_received", js_item
    assert js_item["raw"]["package_id"] == str_pkg, js_item
    assert len(client.raw_packages) == n_packages_before, client.raw_packages
    assert not any(str(path).endswith(str_raw_rel)
                   for path in client.upload_paths[v_uploads_before:]), client.upload_paths


def test_existing_reserved_manifest_is_not_overwritten(monkeypatch, tmp_path):
    """并发写入的首个清单不被覆盖：后续接收者按现有摘要发布。"""

    client = _FakeClient()
    path_state = tmp_path / "state"
    store = feedback._StateStore(path_state, client.endpoint, client.project)
    store.ensure()
    by_raw = b"RAW-SHARED"
    str_raw_rel = "raw/first.hdf5"
    str_pkg = "8" * 32
    js_manifest = {
        "metadata": {"tags": {
            "kind": "online_feedback_raw",
            "online_feedback_episode_id": "robot-1/batch-1/attempt-1",
            "online_feedback_raw_sha256": _sha(by_raw),
            "transfer_id": "transfer-first",
        }},
        "entries": [{"path": str_raw_rel, "role": "raw", "blob_id": "b" * 32}],
    }
    digest = _sha(b"first-manifest")
    client.packages[str_pkg] = {"latest": 1}
    client.versions[(str_pkg, 1)] = {
        "state": "DRAFT", "manifest": js_manifest, "digest": digest}
    client.blob_shas["b" * 32] = _sha(by_raw)
    client.blob_sizes["b" * 32] = len(by_raw)
    client.reservations[("robot-1", "batch-1", 1)] = {
        "episode_id": "robot-1/batch-1/attempt-1",
        "state": "reserved", "package_id": str_pkg, "version": 1,
        "raw_path": str_raw_rel, "raw_sha256": _sha(by_raw),
        "size_bytes": len(by_raw), "transfer_id": "transfer-first",
        "tags": dict(js_manifest["metadata"]["tags"]),
        "manifest_digest": None, "manifest_set": False,
        "version_state": "DRAFT", "claimed": False,
        "created_at": "2026-11-27T10:00:00Z", "published_at": None,
    }
    client.res_versions[(str_pkg, 1)] = ("robot-1", "batch-1", 1)
    root = tmp_path / "bundle-second"
    _install_bundle(monkeypatch, _bundle(
        root, "transfer-second", "raw/second.hdf5", by_raw))
    v_manifest_calls = list(client.manifest_calls)
    js_out = _receive(root, path_state, client)
    js_item = js_out["items"][0]
    assert js_item["raw"]["package_id"] == str_pkg, js_item
    assert js_item["raw"]["manifest_digest"] == digest, js_item
    assert str_pkg not in client.manifest_calls[len(v_manifest_calls):], \
        client.manifest_calls


# ---------------------------------------------------------------------------
# 旧 state-dir pin 迁移（migrate-pins）
# ---------------------------------------------------------------------------

def _legacy_pin(str_pkg: str, str_raw_path: str, by_raw: bytes, str_digest: str) -> dict:
    return {
        "package_id": str_pkg,
        "version": 1,
        "manifest_digest": str_digest,
        "package_path": str_raw_path,
        "sha256": _sha(by_raw),
        "size_bytes": len(by_raw),
    }


def _install_fake_published_pin(client: _FakeClient, str_pkg: str,
                                str_episode: str, str_raw_path: str,
                                by_raw: bytes, *, str_owner: str,
                                str_state: str = "PUBLISHED",
                                opt_tags_sha: str | None = None) -> dict:
    str_digest = _sha(("manifest-" + str_pkg).encode())
    str_blob_id = str_pkg
    client.packages[str_pkg] = {"latest": 1}
    client.versions[(str_pkg, 1)] = {
        "state": str_state,
        "manifest": {
            "metadata": {"tags": {
                "kind": "online_feedback_raw",
                "online_feedback_episode_id": str_episode,
                "online_feedback_raw_sha256": opt_tags_sha or _sha(by_raw),
                "transfer_id": str_owner,
            }},
            "entries": [{"path": str_raw_path, "role": "raw",
                         "blob_id": str_blob_id}],
        },
        "digest": str_digest,
    }
    client.blob_shas[str_blob_id] = _sha(by_raw)
    client.blob_sizes[str_blob_id] = len(by_raw)
    return _legacy_pin(str_pkg, str_raw_path, by_raw, str_digest)


def _write_legacy_state(path_state: Path, client: _FakeClient,
                        v_episodes: list[dict], *,
                        map_raw_ops: dict | None = None,
                        map_journal_pin_override: dict | None = None,
                        opt_journal_endpoint: str | None = None) -> Path:
    str_scope = feedback._scope_sha("feedback", client.endpoint, client.project)
    path_root = Path(path_state) / feedback.k_state_dir_name / str_scope
    (path_root / "transfers").mkdir(parents=True, exist_ok=True)
    (path_root / "episodes").mkdir(parents=True, exist_ok=True)
    (path_root / "project.lock").write_bytes(b"")

    map_journals: dict[str, dict] = {}
    for js_episode in v_episodes:
        str_episode = js_episode["episode_id"]
        str_owner = js_episode["owner_transfer_id"]
        js_pin = js_episode["pin"]
        path_episode = path_root / "episodes" / (
            _sha(str_episode.encode()) + ".json")
        js_record = {
            "schema_version": 1,
            "episode_id": str_episode,
            "stable_identity": {
                "episode_id": str_episode,
                "robot_id": js_pin["robot_id"],
                "collection_batch_id": js_pin["collection_batch_id"],
                "attempt_index": js_pin["attempt_index"],
            },
            "first_transfer_id": js_episode.get("first_transfer_id",
                                                "transfer-summary-first"),
            "owner_transfer_id": str_owner,
            "raw_sha256": js_pin["sha256"],
            "size_bytes": js_pin["size_bytes"],
            "raw": js_pin,
        }
        if "server_reservation" in js_episode:
            js_record["server_reservation"] = js_episode["server_reservation"]
        path_episode.write_text(json.dumps(js_record, sort_keys=True),
                                encoding="utf-8")
        js_journal_pin = (map_journal_pin_override or {}).get(
            str_episode, js_pin)
        js_journal = map_journals.setdefault(str_owner, {
            "schema_version": feedback.k_state_schema_version,
            "kind": feedback.k_kind,
            "endpoint": opt_journal_endpoint or client.endpoint,
            "project_id": client.project,
            "transfer_id": str_owner,
            "manifest_sha256": "a" * 64,
            "manifest_created_at": "2026-11-27T10:00:00Z",
            "episodes": {},
            "raw_ops": {},
        })
        js_journal["episodes"][str_episode] = {
            "episode_id": str_episode,
            "receipt_status": "imported",
            "raw": js_journal_pin,
        }
    if map_raw_ops:
        for str_transfer, js_ops in map_raw_ops.items():
            js_journal = map_journals.setdefault(str_transfer, {
                "schema_version": feedback.k_state_schema_version,
                "kind": feedback.k_kind,
                "endpoint": client.endpoint,
                "project_id": client.project,
                "transfer_id": str_transfer,
                "manifest_sha256": "b" * 64,
                "manifest_created_at": "2026-11-27T10:00:00Z",
                "episodes": {},
                "raw_ops": {},
            })
            js_journal["raw_ops"].update(js_ops)
    for str_transfer, js_journal in map_journals.items():
        path_journal = path_root / "transfers" / (
            _sha((str_scope + str_transfer).encode()) + ".json")
        path_journal.write_text(json.dumps(js_journal, sort_keys=True),
                                encoding="utf-8")
    return path_root


def _episode_record(str_episode: str, js_pin: dict, str_owner: str,
                    **kwargs) -> dict:
    v_parts = str_episode.split("/")
    js_pin = dict(js_pin)
    js_pin["episode_id"] = str_episode
    js_pin["robot_id"] = v_parts[0]
    js_pin["collection_batch_id"] = v_parts[1]
    js_pin["attempt_index"] = int(v_parts[2][len("attempt-"):])
    return {"episode_id": str_episode, "pin": js_pin,
            "owner_transfer_id": str_owner, **kwargs}


def _state_snapshot(path_root: Path) -> dict:
    return {
        str(path.relative_to(path_root)): path.read_bytes()
        for path in sorted(path_root.rglob("*")) if path.is_file()
    }


def test_migrate_pins_dry_run_is_read_only_and_never_calls_server(tmp_path):
    client = _FakeClient()
    by_raw = b"LEGACY-RAW-A"
    str_episode = "robot-1/batch-1/attempt-1"
    js_pin = _install_fake_published_pin(
        client, "7" * 32, str_episode, "raw/legacy.hdf5", by_raw,
        str_owner="transfer-raw-owner")
    path_state = tmp_path / "state"
    _write_legacy_state(path_state, client, [
        _episode_record(str_episode, js_pin, "transfer-raw-owner")])
    before = _state_snapshot(path_state)

    js_report = feedback.migrate_feedback_pins(
        path_state, str_endpoint=client.endpoint, str_project=client.project)

    assert js_report["valid"] is True, js_report
    assert js_report["success"] is True, js_report
    assert js_report["apply"] is False, js_report
    assert js_report["counts"]["pins"] == 1, js_report
    assert js_report["pins"][0]["status"] == "ready", js_report
    assert js_report["pins"][0]["owner_transfer_id"] == "transfer-raw-owner", js_report
    assert client.reserve_calls == [], client.reserve_calls
    assert _state_snapshot(path_state) == before
    assert not (path_state / "sp_client").exists()


def test_migrate_pins_partial_then_retest_all_via_idempotency(tmp_path):
    client = _FakeClient()
    js_pin_one = _install_fake_published_pin(
        client, "1" * 32, "robot-1/batch-1/attempt-1", "raw/a.hdf5",
        b"LEGACY-A", str_owner="transfer-owner-a")
    js_pin_two = _install_fake_published_pin(
        client, "2" * 32, "robot-1/batch-1/attempt-2", "raw/b.hdf5",
        b"LEGACY-B", str_owner="transfer-owner-b")
    path_state = tmp_path / "state"
    _write_legacy_state(path_state, client, [
        _episode_record("robot-1/batch-1/attempt-1", js_pin_one,
                        "transfer-owner-a"),
        _episode_record("robot-1/batch-1/attempt-2", js_pin_two,
                        "transfer-owner-b"),
    ])

    client.fail_reserve_package = js_pin_two["package_id"]
    js_first = feedback.migrate_feedback_pins(
        path_state, str_endpoint=client.endpoint, str_project=client.project,
        opt_client=client, apply=True)
    assert js_first["valid"] is True, js_first
    assert js_first["partial"] is True, js_first
    assert js_first["counts"]["migrated"] == 1, js_first
    assert js_first["counts"]["failed"] == 1, js_first
    map_status = {item["episode_id"]: item["status"] for item in js_first["pins"]}
    assert map_status["robot-1/batch-1/attempt-1"] == "migrated", js_first
    assert map_status["robot-1/batch-1/attempt-2"] == "failed", js_first
    assert "SECRET-TOKEN" not in json.dumps(js_first), js_first
    n_calls_first = len(client.reserve_calls)
    assert n_calls_first == 2, client.reserve_calls

    client.fail_reserve_package = None
    js_second = feedback.migrate_feedback_pins(
        path_state, str_endpoint=client.endpoint, str_project=client.project,
        opt_client=client, apply=True)
    assert js_second["valid"] is True, js_second
    assert js_second["partial"] is False, js_second
    assert js_second["counts"]["migrated"] == 2, js_second
    assert js_second["counts"]["failed"] == 0, js_second
    # 重跑会重新测试已成功的 pin；服务端 episode 索引/idempotency 返回同一 pin。
    assert len(client.reserve_calls) == n_calls_first + 2, client.reserve_calls
    map_pins = {item["episode_id"]: item for item in js_second["pins"]}
    assert map_pins["robot-1/batch-1/attempt-1"]["package_id"] == "1" * 32
    assert map_pins["robot-1/batch-1/attempt-2"]["package_id"] == "2" * 32


def test_migrate_pins_in_flight_raw_op_blocks_all_before_any_post(tmp_path):
    client = _FakeClient()
    js_pin = _install_fake_published_pin(
        client, "3" * 32, "robot-1/batch-1/attempt-1", "raw/a.hdf5",
        b"LEGACY-A", str_owner="transfer-owner-a")
    path_state = tmp_path / "state"
    _write_legacy_state(
        path_state, client,
        [_episode_record("robot-1/batch-1/attempt-1", js_pin,
                         "transfer-owner-a")],
        map_raw_ops={"transfer-inflight": {
            "robot-1/batch-1/attempt-9": {
                "stage": "creating_package",
                "package_id": "9" * 32,
            }}},
    )

    js_report = feedback.migrate_feedback_pins(
        path_state, str_endpoint=client.endpoint, str_project=client.project,
        opt_client=client, apply=True)
    assert js_report["valid"] is False, js_report
    assert js_report["counts"]["blocked"] >= 1, js_report
    assert js_report["pins"][0]["status"] == "blocked", js_report
    assert any(issue["reason"] == "unresolved_raw_op_without_completed_pin"
               for issue in js_report["issues"]), js_report
    assert client.reserve_calls == [], client.reserve_calls


def test_migrate_pins_ambiguous_duplicate_identity_blocks_all(tmp_path):
    client = _FakeClient()
    js_pin_one = _install_fake_published_pin(
        client, "4" * 32, "robot-1/batch-1/attempt-1", "raw/a.hdf5",
        b"LEGACY-A", str_owner="transfer-owner-a")
    js_pin_two = _install_fake_published_pin(
        client, "5" * 32, "robot-1/batch-1/attempt-000001", "raw/b.hdf5",
        b"LEGACY-B", str_owner="transfer-owner-b")
    path_state = tmp_path / "state"
    _write_legacy_state(path_state, client, [
        _episode_record("robot-1/batch-1/attempt-1", js_pin_one,
                        "transfer-owner-a"),
        _episode_record("robot-1/batch-1/attempt-000001", js_pin_two,
                        "transfer-owner-b"),
    ])

    js_report = feedback.migrate_feedback_pins(
        path_state, str_endpoint=client.endpoint, str_project=client.project,
        opt_client=client, apply=True)
    assert js_report["valid"] is False, js_report
    assert any(issue["reason"] == "duplicate_canonical_identity"
               for issue in js_report["issues"]), js_report
    assert client.reserve_calls == [], client.reserve_calls


def test_migrate_pins_exact_duplicate_collapses_deterministically(tmp_path):
    client = _FakeClient()
    js_pin = _install_fake_published_pin(
        client, "6" * 32, "robot-1/batch-1/attempt-1", "raw/a.hdf5",
        b"LEGACY-A", str_owner="transfer-owner-a")
    path_state = tmp_path / "state"
    _write_legacy_state(path_state, client, [
        _episode_record("robot-1/batch-1/attempt-1", js_pin,
                        "transfer-owner-a"),
        _episode_record("robot-1/batch-1/attempt-000001", js_pin,
                        "transfer-owner-a"),
    ])

    js_report = feedback.migrate_feedback_pins(
        path_state, str_endpoint=client.endpoint, str_project=client.project)
    assert js_report["valid"] is True, js_report
    assert js_report["counts"]["pins"] == 1, js_report


def test_migrate_pins_manifest_tag_mismatch_fails_closed_without_adopt(tmp_path):
    client = _FakeClient()
    str_episode = "robot-1/batch-1/attempt-1"
    js_pin = _install_fake_published_pin(
        client, "8" * 32, str_episode, "raw/a.hdf5", b"LEGACY-A",
        str_owner="transfer-owner-a", opt_tags_sha="f" * 64)
    path_state = tmp_path / "state"
    _write_legacy_state(path_state, client, [
        _episode_record(str_episode, js_pin, "transfer-owner-a")])

    js_report = feedback.migrate_feedback_pins(
        path_state, str_endpoint=client.endpoint, str_project=client.project,
        opt_client=client, apply=True)
    assert js_report["valid"] is True, js_report
    assert js_report["partial"] is True, js_report
    assert js_report["pins"][0]["status"] == "failed", js_report
    assert js_report["pins"][0]["reason"] == "manifest_raw_sha256_mismatch", js_report
    assert client.reserve_calls == [], client.reserve_calls


def test_migrate_pins_draft_pin_is_not_promoted(tmp_path):
    client = _FakeClient()
    str_episode = "robot-1/batch-1/attempt-1"
    js_pin = _install_fake_published_pin(
        client, "a" * 32, str_episode, "raw/a.hdf5", b"LEGACY-A",
        str_owner="transfer-owner-a", str_state="DRAFT")
    path_state = tmp_path / "state"
    _write_legacy_state(path_state, client, [
        _episode_record(str_episode, js_pin, "transfer-owner-a")])

    js_report = feedback.migrate_feedback_pins(
        path_state, str_endpoint=client.endpoint, str_project=client.project,
        opt_client=client, apply=True)
    assert js_report["pins"][0]["status"] == "failed", js_report
    assert js_report["pins"][0]["reason"] == "not_published", js_report
    assert client.reserve_calls == [], client.reserve_calls


def test_migrate_pins_journal_scope_mismatch_blocks_all(tmp_path):
    client = _FakeClient()
    js_pin = _install_fake_published_pin(
        client, "b" * 32, "robot-1/batch-1/attempt-1", "raw/a.hdf5",
        b"LEGACY-A", str_owner="transfer-owner-a")
    path_state = tmp_path / "state"
    _write_legacy_state(
        path_state, client,
        [_episode_record("robot-1/batch-1/attempt-1", js_pin,
                         "transfer-owner-a")],
        opt_journal_endpoint="http://other.invalid:1")

    js_report = feedback.migrate_feedback_pins(
        path_state, str_endpoint=client.endpoint, str_project=client.project,
        opt_client=client, apply=True)
    assert js_report["valid"] is False, js_report
    assert any(issue["reason"] == "journal_endpoint_mismatch"
               for issue in js_report["issues"]), js_report
    assert client.reserve_calls == [], client.reserve_calls


def test_migrate_pins_missing_scope_or_lock_is_not_success(tmp_path):
    client = _FakeClient()
    with pytest.raises(feedback.FeedbackError):
        feedback.migrate_feedback_pins(
            tmp_path / "empty", str_endpoint=client.endpoint,
            str_project=client.project)

    path_state = tmp_path / "state"
    str_scope = feedback._scope_sha("feedback", client.endpoint, client.project)
    path_root = path_state / feedback.k_state_dir_name / str_scope
    (path_root / "transfers").mkdir(parents=True)
    (path_root / "episodes").mkdir(parents=True)
    with pytest.raises(feedback.FeedbackError):
        feedback.migrate_feedback_pins(
            path_state, str_endpoint=client.endpoint, str_project=client.project)


def test_migrate_pins_rejects_symlinked_source_entry(tmp_path):
    client = _FakeClient()
    js_pin = _install_fake_published_pin(
        client, "c" * 32, "robot-1/batch-1/attempt-1", "raw/a.hdf5",
        b"LEGACY-A", str_owner="transfer-owner-a")
    path_state = tmp_path / "state"
    path_root = _write_legacy_state(path_state, client, [
        _episode_record("robot-1/batch-1/attempt-1", js_pin,
                        "transfer-owner-a")])
    path_link = path_root / "episodes" / ("d" * 64 + ".json")
    path_link.symlink_to(path_root / "episodes" / (
        _sha("robot-1/batch-1/attempt-1".encode()) + ".json"))

    with pytest.raises(feedback.FeedbackError):
        feedback.migrate_feedback_pins(
            path_state, str_endpoint=client.endpoint, str_project=client.project)
    assert client.reserve_calls == [], client.reserve_calls


def test_migrate_pins_parser_matches_cv25_ascii_18_digit_bounds():
    assert feedback._parse_episode_identity("r/b/attempt-000003") == ("r", "b", 3)
    assert feedback._parse_episode_identity(
        "r/b/attempt-000000000000000003") == ("r", "b", 3)
    # cv25 服务端上限：18 字符、999999999999999999。
    assert feedback._parse_episode_identity(
        "r/b/attempt-999999999999999999") == (
            "r", "b", 999999999999999999)
    # 19 字符（即使数值上仍可放入 int64）在固定服务端不受支持，扫描必须阻断。
    assert feedback._parse_episode_identity(
        "r/b/attempt-1000000000000000000") is None
    assert feedback._parse_episode_identity(
        "r/b/attempt-0000000000000000001") is None
    assert feedback._parse_episode_identity("r/b/attempt-０００３") is None
    assert feedback._parse_episode_identity("r/b/attempt-¹") is None
    assert feedback._parse_episode_identity(
        "r/b/attempt-9223372036854775807") is None


def test_migrate_pins_competing_journal_pin_blocks_all(tmp_path):
    client = _FakeClient()
    str_episode = "robot-1/batch-1/attempt-1"
    js_pin_a = _install_fake_published_pin(
        client, "d" * 32, str_episode, "raw/a.hdf5", b"LEGACY-A",
        str_owner="transfer-owner-a")
    js_pin_b = _install_fake_published_pin(
        client, "e" * 32, str_episode, "raw/b.hdf5", b"LEGACY-B",
        str_owner="transfer-owner-a")
    path_state = tmp_path / "state"
    _write_legacy_state(
        path_state, client,
        [_episode_record(str_episode, js_pin_a, "transfer-owner-a")],
        map_journal_pin_override={str_episode: js_pin_b})

    js_report = feedback.migrate_feedback_pins(
        path_state, str_endpoint=client.endpoint, str_project=client.project,
        opt_client=client, apply=True)
    assert js_report["valid"] is False, js_report
    assert any(issue["reason"] == "journal_pin_mismatch"
               for issue in js_report["issues"]), js_report
    assert client.reserve_calls == [], client.reserve_calls


def test_migrate_pins_different_identity_same_package_version_blocks(tmp_path):
    client = _FakeClient()
    str_pkg = "f" * 32
    js_pin_one = _install_fake_published_pin(
        client, str_pkg, "robot-1/batch-1/attempt-1", "raw/a.hdf5",
        b"LEGACY-A", str_owner="transfer-owner-a")
    js_pin_two = _install_fake_published_pin(
        client, str_pkg, "robot-1/batch-1/attempt-2", "raw/b.hdf5",
        b"LEGACY-B", str_owner="transfer-owner-b")
    path_state = tmp_path / "state"
    _write_legacy_state(path_state, client, [
        _episode_record("robot-1/batch-1/attempt-1", js_pin_one,
                        "transfer-owner-a"),
        _episode_record("robot-1/batch-1/attempt-2", js_pin_two,
                        "transfer-owner-b"),
    ])

    js_report = feedback.migrate_feedback_pins(
        path_state, str_endpoint=client.endpoint, str_project=client.project,
        opt_client=client, apply=True)
    assert js_report["valid"] is False, js_report
    assert any(issue["reason"] in ("package_version_digest_conflict",
                                   "package_version_identity_conflict",
                                   "package_version_metadata_conflict")
               for issue in js_report["issues"]), js_report
    assert client.reserve_calls == [], client.reserve_calls


def test_migrate_pins_alias_same_ref_different_metadata_blocks(tmp_path):
    client = _FakeClient()
    str_pkg = "1" * 32
    js_pin_one = _install_fake_published_pin(
        client, str_pkg, "robot-1/batch-1/attempt-1", "raw/a.hdf5",
        b"LEGACY-A", str_owner="transfer-owner-a")
    js_pin_two = _install_fake_published_pin(
        client, str_pkg, "robot-1/batch-1/attempt-000001", "raw/b.hdf5",
        b"LEGACY-B", str_owner="transfer-owner-a")
    path_state = tmp_path / "state"
    _write_legacy_state(path_state, client, [
        _episode_record("robot-1/batch-1/attempt-1", js_pin_one,
                        "transfer-owner-a"),
        _episode_record("robot-1/batch-1/attempt-000001", js_pin_two,
                        "transfer-owner-a"),
    ])

    js_report = feedback.migrate_feedback_pins(
        path_state, str_endpoint=client.endpoint, str_project=client.project)
    assert js_report["valid"] is False, js_report
    assert any(issue["reason"] == "package_version_metadata_conflict"
               for issue in js_report["issues"]), js_report


def test_migrate_pins_cv25_entry_is_reverified_and_raw_op_proven(tmp_path):
    client = _FakeClient()
    str_episode = "robot-1/batch-1/attempt-1"
    js_pin = _install_fake_published_pin(
        client, "2" * 32, str_episode, "raw/a.hdf5", b"LEGACY-A",
        str_owner="transfer-owner-a")
    js_server_reservation = {
        "package_id": js_pin["package_id"],
        "version": js_pin["version"],
        "raw_sha256": js_pin["sha256"],
        "size_bytes": js_pin["size_bytes"],
        "raw_path": js_pin["package_path"],
        "manifest_digest": None,
    }
    js_raw_op = {
        "stage": "published",
        "package_id": js_pin["package_id"],
        "version": js_pin["version"],
        "manifest_digest": js_pin["manifest_digest"],
        "pin": {
            "package_id": js_pin["package_id"],
            "version": js_pin["version"],
            "manifest_digest": js_pin["manifest_digest"],
            "package_path": js_pin["package_path"],
            "sha256": js_pin["sha256"],
            "size_bytes": js_pin["size_bytes"],
        },
    }
    path_state = tmp_path / "state"
    _write_legacy_state(
        path_state, client,
        [_episode_record(str_episode, js_pin, "transfer-owner-a",
                         server_reservation=js_server_reservation)],
        map_raw_ops={"transfer-owner-a": {str_episode: js_raw_op}})

    js_report = feedback.migrate_feedback_pins(
        path_state, str_endpoint=client.endpoint, str_project=client.project,
        opt_client=client, apply=True)
    assert js_report["valid"] is True, js_report
    assert js_report["counts"]["migrated"] == 1, js_report
    assert js_report["counts"]["issues"] == 0, js_report
    assert len(client.reserve_calls) == 1, client.reserve_calls


def test_migrate_pins_server_reservation_without_pin_blocks(tmp_path):
    client = _FakeClient()
    str_episode = "robot-1/batch-1/attempt-1"
    js_pin = _install_fake_published_pin(
        client, "3" * 32, str_episode, "raw/a.hdf5", b"LEGACY-A",
        str_owner="transfer-owner-a")
    path_state = tmp_path / "state"
    path_root = _write_legacy_state(path_state, client, [])
    path_episode = path_root / "episodes" / (
        _sha(str_episode.encode()) + ".json")
    path_episode.write_text(json.dumps({
        "schema_version": 1,
        "episode_id": str_episode,
        "stable_identity": {
            "episode_id": str_episode,
            "robot_id": "robot-1",
            "collection_batch_id": "batch-1",
            "attempt_index": 1,
        },
        "server_reservation": {
            "package_id": js_pin["package_id"],
            "version": js_pin["version"],
            "raw_sha256": js_pin["sha256"],
            "size_bytes": js_pin["size_bytes"],
            "raw_path": js_pin["package_path"],
        },
    }, sort_keys=True), encoding="utf-8")

    js_report = feedback.migrate_feedback_pins(
        path_state, str_endpoint=client.endpoint, str_project=client.project,
        opt_client=client, apply=True)
    assert js_report["valid"] is False, js_report
    assert any(issue["reason"] == "server_reservation_without_completed_pin"
               for issue in js_report["issues"]), js_report
    assert client.reserve_calls == [], client.reserve_calls


def test_migrate_pins_partial_raw_op_fields_block(tmp_path):
    client = _FakeClient()
    str_episode = "robot-1/batch-1/attempt-1"
    js_pin = _install_fake_published_pin(
        client, "4" * 32, str_episode, "raw/a.hdf5", b"LEGACY-A",
        str_owner="transfer-owner-a")
    path_state = tmp_path / "state"
    _write_legacy_state(
        path_state, client,
        [_episode_record(str_episode, js_pin, "transfer-owner-a")],
        map_raw_ops={"transfer-owner-a": {str_episode: {
            "stage": "creating_version",
            "package_id": js_pin["package_id"],
            "version": js_pin["version"],
        }}})

    js_report = feedback.migrate_feedback_pins(
        path_state, str_endpoint=client.endpoint, str_project=client.project,
        opt_client=client, apply=True)
    assert js_report["valid"] is False, js_report
    assert any(issue["reason"] == "unresolved_raw_op_without_fixed_ref"
               for issue in js_report["issues"]), js_report
    assert client.reserve_calls == [], client.reserve_calls


def test_migrate_pins_contradicting_raw_op_blocks(tmp_path):
    client = _FakeClient()
    str_episode = "robot-1/batch-1/attempt-1"
    js_pin = _install_fake_published_pin(
        client, "5" * 32, str_episode, "raw/a.hdf5", b"LEGACY-A",
        str_owner="transfer-owner-a")
    path_state = tmp_path / "state"
    _write_legacy_state(
        path_state, client,
        [_episode_record(str_episode, js_pin, "transfer-owner-a")],
        map_raw_ops={"transfer-owner-a": {str_episode: {
            "stage": "published",
            "package_id": "6" * 32,
            "version": 1,
            "manifest_digest": "a" * 64,
        }}})

    js_report = feedback.migrate_feedback_pins(
        path_state, str_endpoint=client.endpoint, str_project=client.project,
        opt_client=client, apply=True)
    assert js_report["valid"] is False, js_report
    assert any(issue["reason"] == "raw_op_pin_conflict"
               for issue in js_report["issues"]), js_report
    assert client.reserve_calls == [], client.reserve_calls


def test_migrate_pins_nonraw_entry_without_stable_identity_skips(tmp_path):
    client = _FakeClient()
    js_pin = _install_fake_published_pin(
        client, "7" * 32, "robot-1/batch-1/attempt-1", "raw/a.hdf5",
        b"LEGACY-A", str_owner="transfer-owner-a")
    path_state = tmp_path / "state"
    path_root = _write_legacy_state(path_state, client, [
        _episode_record("robot-1/batch-1/attempt-1", js_pin,
                        "transfer-owner-a")])
    path_nonraw = path_root / "episodes" / (
        _sha(b"robot-1/batch-1/attempt-5") + ".json")
    path_nonraw.write_text(json.dumps({
        "schema_version": 1,
        "episode_id": "robot-1/batch-1/attempt-5",
    }, sort_keys=True), encoding="utf-8")

    js_report = feedback.migrate_feedback_pins(
        path_state, str_endpoint=client.endpoint, str_project=client.project)
    assert js_report["valid"] is True, js_report
    assert js_report["counts"]["pins"] == 1, js_report
    assert js_report["counts"]["skipped"] == 1, js_report


def test_migrate_pins_cli_dry_run_and_missing_scope_option_exit(
        monkeypatch, tmp_path, capsys):
    client = _FakeClient()
    js_pin = _install_fake_published_pin(
        client, "8" * 32, "robot-1/batch-1/attempt-1", "raw/a.hdf5",
        b"LEGACY-A", str_owner="transfer-owner-a")
    path_state = tmp_path / "state"
    _write_legacy_state(path_state, client, [
        _episode_record("robot-1/batch-1/attempt-1", js_pin,
                        "transfer-owner-a")])
    monkeypatch.delenv("SP_ENDPOINT", raising=False)
    monkeypatch.delenv("SP_PROJECT", raising=False)
    capsys.readouterr()

    rc = admin_cli.main([
        "feedback", "migrate-pins",
        "--state-dir", str(path_state),
        "--endpoint", client.endpoint,
        "--project", client.project,
        "--json",
    ])
    captured = capsys.readouterr()
    assert rc == 0, (rc, captured.err)
    js_report = json.loads(captured.out)
    assert js_report["command"] == "feedback migrate-pins", js_report
    assert js_report["apply"] is False, js_report
    assert js_report["counts"]["pins"] == 1, js_report
    assert client.reserve_calls == [], client.reserve_calls

    rc_missing = admin_cli.main([
        "feedback", "migrate-pins",
        "--state-dir", str(path_state),
        "--project", client.project,
        "--json",
    ])
    assert rc_missing == 2, rc_missing


def test_migrate_pins_19_digit_episode_is_blocked_not_migrated(tmp_path):
    """旧 19 位 attempt 不受 cv25 服务端支持：整个写阶段阻断，不尝试迁移。"""

    client = _FakeClient()
    str_episode = "robot-1/batch-1/attempt-0000000000000000001"
    js_pin = _install_fake_published_pin(
        client, "9" * 32, str_episode, "raw/a.hdf5", b"LEGACY-A",
        str_owner="transfer-owner-a")
    path_state = tmp_path / "state"
    _write_legacy_state(path_state, client, [
        _episode_record(str_episode, js_pin, "transfer-owner-a")])

    js_report = feedback.migrate_feedback_pins(
        path_state, str_endpoint=client.endpoint, str_project=client.project,
        opt_client=client, apply=True)
    assert js_report["valid"] is False, js_report
    assert any(issue["reason"] in ("episode_id_invalid",
                                   "journal_pin_episode_id_invalid")
               for issue in js_report["issues"]), js_report
    assert client.reserve_calls == [], client.reserve_calls
