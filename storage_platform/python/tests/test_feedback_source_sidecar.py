"""线上反馈首发布 raw 包内的元数据辅助证据（``online-feedback/source.json``）。

只使用 ``sp_admin.feedback`` 的公开接收 API 与内存假客户端；不启动服务端。重点固定：
- 完整 raw 首次发布时把已核验 producer 元数据包装成唯一预留辅助路径；
- 重复接收/元数据修订只追加证据版本，不改写已发布 raw 包的来源字节；
- 旧版本已在途的 raw 操作不会被临时追加侧车而破坏检查点恢复语义。
"""

from __future__ import annotations

import json
from pathlib import Path

from sp_admin import feedback
from test_feedback_recovery import (_FakeClient, _bundle, _install_bundle,
                                    _receive, _sha)


class _CapturingClient(_FakeClient):
    """保留上传字节，便于核对 raw 包内辅助证据与源文件逐字节一致。"""

    def __init__(self) -> None:
        super().__init__()
        self.blobs: dict[str, bytes] = {}

    def upload_file(self, path, opt_idempotency_key=None):
        ref = super().upload_file(path, opt_idempotency_key=opt_idempotency_key)
        self.blobs[ref.str_blob_id] = Path(path).read_bytes()
        return ref

    def get_version(self, str_pkg, n_version):
        """补回 fake `get_version` 丢掉的 Manifest metadata，供恢复比较。"""

        info = super().get_version(str_pkg, n_version)
        js_version = self.versions.get((str_pkg, int(n_version)))
        if isinstance(info.opt_manifest, dict) and \
                isinstance(js_version, dict):
            info.opt_manifest["metadata"] = \
                (js_version.get("manifest") or {}).get("metadata")
        return info


def _entries(client: _CapturingClient, raw: dict) -> dict[str, dict]:
    js_version = client.get_version(raw["package_id"], int(raw["version"]))
    assert js_version.str_state == "PUBLISHED", js_version
    return {entry["path"]: entry for entry in js_version.entries()}


def _sidecar_bytes(client: _CapturingClient, entries: dict[str, dict]) -> bytes:
    entry = entries[feedback.k_source_metadata_path]
    assert entry["role"] == "auxiliary", entry
    by_data = client.blobs[entry["blob_id"]]
    assert _sha(by_data) == entry["sha256"], (entry, len(by_data))
    assert len(by_data) == entry["size"], (entry, len(by_data))
    return by_data


def _raw_package_ids(client: _FakeClient) -> set[str]:
    """统计含 HDF5 raw 条目的已发布包，排除回执证据包。"""

    v_ids: set[str] = set()
    for (str_pkg, _n_version), js_version in client.versions.items():
        if js_version.get("state") != "PUBLISHED":
            continue
        for js_entry in (js_version.get("manifest") or {}).get("entries") or []:
            str_path = str(js_entry.get("path") or "")
            if js_entry.get("role") == "raw" and \
                    str_path.lower().endswith((".hdf5", ".h5")):
                v_ids.add(str_pkg)
                break
    return v_ids


def _raw_tags(client: _FakeClient, raw: dict) -> dict:
    js_version = client.versions[(raw["package_id"], int(raw["version"]))]
    return ((js_version.get("manifest") or {}).get("metadata") or {}).get(
        "tags") or {}


def test_first_full_publish_includes_bounded_source_metadata(
        monkeypatch, tmp_path):
    """首发布 raw 包 = 一个 raw HDF5 + 唯一预留辅助路径；声明不升级为平台确认。"""

    client = _CapturingClient()
    path_state = tmp_path / "state"
    path_bundle = tmp_path / "bundle"
    js_report = _bundle(path_bundle, "transfer-sidecar", "raw/a.hdf5", b"RAW-A")
    _install_bundle(monkeypatch, js_report)

    js_result = _receive(path_bundle, path_state, client)
    js_item = js_result["items"][0]
    assert js_item["receipt_status"] == "imported", js_item
    raw = js_item["raw"]
    assert raw is not None, js_item

    entries = _entries(client, raw)
    assert set(entries) == {"raw/a.hdf5", feedback.k_source_metadata_path}, entries
    v_raw = [entry for entry in entries.values() if entry["role"] == "raw"]
    assert [entry["path"] for entry in v_raw] == ["raw/a.hdf5"], v_raw
    assert raw["package_path"] == "raw/a.hdf5", raw
    assert raw["sha256"] == _sha(b"RAW-A"), raw
    js_tags = _raw_tags(client, raw)
    assert js_tags[feedback.k_source_metadata_schema_tag] == \
        feedback.k_source_metadata_schema_tag_value, js_tags

    by_sidecar = _sidecar_bytes(client, entries)
    js_sidecar = json.loads(by_sidecar)
    js_metadata = js_report["episodes"][0]["metadata"]
    assert js_sidecar["schema_version"] == feedback.k_source_metadata_schema_version
    assert js_sidecar["episode_id"] == "robot-1/batch-1/attempt-1"
    assert js_sidecar["raw"] == {
        "path": "raw/a.hdf5",
        "sha256": _sha(b"RAW-A"),
        "size_bytes": len(b"RAW-A"),
    }, js_sidecar["raw"]
    # producer 声明原样保留，不增删字段、不改成平台确认事实。
    assert js_sidecar["metadata"] == js_metadata, js_sidecar["metadata"]
    assert js_sidecar["producer"]["component"] == "online-feedback"
    assert js_sidecar["verification"] == {
        "status": "producer_declared", "platform_confirmed": False,
    }, js_sidecar["verification"]


def test_repeated_receipt_keeps_published_raw_sidecar_and_appends_evidence(
        monkeypatch, tmp_path):
    """同一 raw 的元数据修订只进证据包；已发布 raw 的来源字节不被替换。"""

    client = _CapturingClient()
    path_state = tmp_path / "state"
    path_bundle = tmp_path / "bundle"
    js_report = _bundle(path_bundle, "transfer-revised", "raw/a.hdf5", b"RAW-A")
    _install_bundle(monkeypatch, js_report)
    js_first = _receive(path_bundle, path_state, client)
    raw_first = js_first["items"][0]["raw"]
    assert raw_first is not None, js_first
    entries_first = _entries(client, raw_first)
    by_sidecar_first = _sidecar_bytes(client, entries_first)
    assert js_first["evidence"] is not None

    # 同一 transfer 的元数据合法修订：只有侧车文件字节/摘要变化，raw 字节不变。
    js_metadata = dict(js_report["episodes"][0]["metadata"])
    js_metadata["operator_note"] = "revised after handover"
    js_report["episodes"][0]["metadata"] = js_metadata
    path_metadata = path_bundle / "metadata/attempt-1.json"
    path_metadata.write_bytes(json.dumps(js_metadata, sort_keys=True).encode("utf-8"))
    by_metadata = path_metadata.read_bytes()
    js_report["files"]["metadata/attempt-1.json"]["sha256"] = _sha(by_metadata)
    js_report["files"]["metadata/attempt-1.json"]["size_bytes"] = len(by_metadata)
    _install_bundle(monkeypatch, js_report)

    js_second = _receive(path_bundle, path_state, client)
    js_item = js_second["items"][0]
    # 同一 transfer 重跑按既有语义仍记为 imported；关键是 raw 引用与包内来源字节不变。
    assert js_item["receipt_status"] in {"imported", "already_received"}, js_item
    raw_second = js_item["raw"]
    assert raw_second["package_id"] == raw_first["package_id"], raw_second
    assert raw_second["version"] == raw_first["version"], raw_second
    assert raw_second["manifest_digest"] == raw_first["manifest_digest"], raw_second
    # 已发布 raw 包的辅助证据字节保持不变；修订只体现在新的证据版本。
    assert _sidecar_bytes(client, _entries(client, raw_second)) == by_sidecar_first
    assert js_second["evidence"]["package_id"] == js_first["evidence"]["package_id"]
    assert js_second["evidence"]["version"] > js_first["evidence"]["version"], (
        js_first["evidence"], js_second["evidence"])


def test_sidecar_staging_failure_records_publish_failed_and_retries_one_raw(
        monkeypatch, tmp_path):
    """mkdtemp 后写侧车失败也要记 publish_failed、清理临时目录，重放只建一个 raw 包。"""

    client = _CapturingClient()
    path_state = tmp_path / "state"
    path_bundle = tmp_path / "bundle"
    js_report = _bundle(path_bundle, "transfer-stage-fail",
                        "raw/a.hdf5", b"RAW-A")
    _install_bundle(monkeypatch, js_report)

    path_write_bytes = Path.write_bytes

    def _fail_sidecar(self, by_data):
        if self.name == "source.json":
            raise OSError("simulated sidecar write failure")
        return path_write_bytes(self, by_data)

    with monkeypatch.context() as m:
        m.setattr(Path, "write_bytes", _fail_sidecar)
        js_failed = _receive(path_bundle, path_state, client)
    js_item = js_failed["items"][0]
    assert js_item["receipt_status"] == "publish_failed", js_item
    assert js_item["raw"] is None, js_item
    assert any(js_issue.get("status") == "publish_failed"
               for js_issue in js_item["issues"]), js_item
    assert _raw_package_ids(client) == set()
    assert not list(Path(path_state).rglob(".feedback-source.*")), \
        "失败后必须清理侧车临时目录"

    # 同一 transfer 重放：失败尝试没有留下第二个 raw 包，恢复后只发布一个。
    js_retry = _receive(path_bundle, path_state, client)
    js_item = js_retry["items"][0]
    assert js_item["receipt_status"] == "imported", js_item
    raw = js_item["raw"]
    assert raw is not None, js_item
    assert _raw_package_ids(client) == {raw["package_id"]}
    entries = _entries(client, raw)
    assert set(entries) == {"raw/a.hdf5", feedback.k_source_metadata_path}, entries
    assert json.loads(_sidecar_bytes(client, entries))["episode_id"] == \
        "robot-1/batch-1/attempt-1"


def test_sidecar_too_large_omits_schema_tag(monkeypatch, tmp_path):
    """超过上限而未发布侧车时，raw 包不得写新格式 schema 标签。"""

    monkeypatch.setattr(feedback, "k_max_source_metadata_bytes", 1)
    client = _CapturingClient()
    path_state = tmp_path / "state"
    path_bundle = tmp_path / "bundle"
    js_report = _bundle(path_bundle, "transfer-too-large",
                        "raw/a.hdf5", b"RAW-A")
    _install_bundle(monkeypatch, js_report)

    js_result = _receive(path_bundle, path_state, client)
    js_item = js_result["items"][0]
    assert js_item["receipt_status"] == "imported", js_item
    raw = js_item["raw"]
    assert raw is not None, js_item
    assert _raw_tags(client, raw) == feedback._raw_package_tags(
        "robot-1/batch-1/attempt-1", _sha(b"RAW-A"), "transfer-too-large",
        False)
    assert feedback.k_source_metadata_schema_tag not in _raw_tags(client, raw)
    assert feedback.k_source_metadata_path not in _entries(client, raw)
    assert any(js_issue.get("reason") == "source_metadata_sidecar_too_large"
               for js_issue in js_item["issues"]), js_item


def test_resumed_pre_upgrade_manifest_tags_unchanged(monkeypatch, tmp_path):
    """旧版本已暂存的 raw 操作恢复发布时，P0 标签集合保持不变。"""

    from sp_client.manifest import build_manifest

    client = _CapturingClient()
    path_state = tmp_path / "state"
    path_bundle = tmp_path / "bundle"
    js_report = _bundle(path_bundle, "transfer-resume", "raw/a.hdf5", b"RAW-A")
    _install_bundle(monkeypatch, js_report)

    by_raw = b"RAW-A"
    str_raw_sha = _sha(by_raw)
    blob = client.upload_file(path_bundle / "raw/a.hdf5")
    pkg = client.create_package()
    ver = client.create_version(pkg.str_package_id, 0)
    js_manifest = build_manifest(
        [{"path": "raw/a.hdf5", "role": "raw", "blob_id": blob.str_blob_id}],
        opt_tags=feedback._raw_package_tags(
            "robot-1/batch-1/attempt-1", str_raw_sha, "transfer-resume", False))
    res = client.set_manifest(pkg.str_package_id, ver.n_version, js_manifest)

    store = feedback._StateStore(path_state, client.endpoint, client.project)
    store.ensure()
    journal = feedback._new_journal(
        client.endpoint, client.project, "transfer-resume",
        js_report["manifest_sha256"], js_report["created_at"], "r", "o")
    journal["raw_ops"]["robot-1/batch-1/attempt-1"] = {
        "role": "raw",
        "package_id": pkg.str_package_id,
        "version": int(ver.n_version),
        "stage": "manifest_set",
        "manifest_digest": res.str_manifest_digest,
        "blobs": {f"raw/a.hdf5@{str_raw_sha}": {
            "blob_id": blob.str_blob_id,
            "sha256": str_raw_sha,
            "size": len(by_raw),
        }},
    }
    store.save_transfer(journal)

    js_result = _receive(path_bundle, path_state, client)
    js_item = js_result["items"][0]
    assert js_item["receipt_status"] == "imported", js_item
    raw = js_item["raw"]
    assert raw["package_id"] == pkg.str_package_id, raw
    assert raw["version"] == ver.n_version, raw
    assert _raw_tags(client, raw) == feedback._raw_package_tags(
        "robot-1/batch-1/attempt-1", str_raw_sha, "transfer-resume", False)
    assert feedback.k_source_metadata_schema_tag not in _raw_tags(client, raw)
    assert feedback.k_source_metadata_path not in _entries(client, raw)


def test_default_sidecar_cap_omits_and_does_not_tag():
    """实际 8MiB 上限：超限侧车不生成，标签构造也不得带 schema。"""

    js_metadata = {
        "episode_id": "robot-1/batch-1/attempt-1",
        "robot_id": "robot-1",
        "recording_status": "saved",
        "ended_at": "2026-11-27T09:01:00Z",
        "padding": "x" * feedback.k_max_source_metadata_bytes,
    }
    by_sidecar, js_issue = feedback._build_source_metadata_sidecar(
        "robot-1/batch-1/attempt-1", "raw/a.hdf5",
        {"sha256": "a" * 64, "size_bytes": 1}, js_metadata, None)
    assert by_sidecar is None, len(by_sidecar or b"")
    assert js_issue is not None and \
        js_issue["reason"] == "source_metadata_sidecar_too_large"
    js_tags = feedback._raw_package_tags(
        "robot-1/batch-1/attempt-1", "a" * 64, "transfer-large", False)
    assert feedback.k_source_metadata_schema_tag not in js_tags


def test_pre_sidecar_inflight_raw_op_stays_legacy():
    """旧版本已暂存的 raw 操作不会被临时追加侧车；只有新操作/已登记侧车才启用。"""

    assert feedback._raw_op_allows_source_metadata({}) is True
    assert feedback._raw_op_allows_source_metadata({"stage": "new"}) is True
    assert feedback._raw_op_allows_source_metadata(
        {"stage": "manifest_set", "manifest_digest": "d" * 64}) is False
    assert feedback._raw_op_allows_source_metadata(
        {"stage": "publishing", "manifest_digest": "d" * 64}) is False
    assert feedback._raw_op_allows_source_metadata(
        {"package_id": "p" * 32}) is False
    assert feedback._raw_op_allows_source_metadata(
        {"stage": "manifest_set", "source_metadata": {"sha256": "e" * 64}}) is True
