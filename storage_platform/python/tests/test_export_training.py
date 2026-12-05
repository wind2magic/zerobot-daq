"""训练交付导出 CLI（sp-admin export-training）的契约用例。

判据（命令 + 预期退出码 + 关键输出）：

- 停机：服务运行中执行 python -m sp_admin export-training ... → 退出码 2，
  stderr 含“实例锁被占用”，输出目录不落地。
- 确定性：同一暂存目录导出两次 → 两份交付目录的每个文件 SHA-256 相同。
- 清单与内容一致：sha256sum -c checksums.sha256 退出码 0；payload-index 的
  size/sha256 与真实文件一致；snapshot/manifest 的内部摘要互相钉住。
- 空数据集：零 episode 的快照也能确定性导出（episode_count=0、README 明示不可训练）。
- 含标注/转换产物：标注 JSONL、QC 报告、转换报告进入 payload-index，
  来源包版本与 manifest 条目可追溯，原始 HDF5 只做血缘校验、不复制。
- 来源版本/内容不符：块摘要不符或标注摘要不在来源版本清单 → 退出码 4，不产出交付目录。

用例先于实现编写：未接线/占位实现下本模块应整体失败（导入即 NotImplementedError 与
export-training 不是子命令）。
"""

from __future__ import annotations

import hashlib
import json
import os
import subprocess
import sys
from pathlib import Path

import pytest

k_repo_root = Path(__file__).resolve().parents[2]
k_python_root = k_repo_root / "python"
if str(k_python_root) not in sys.path:
    sys.path.insert(0, str(k_python_root))

from sp_admin import cli  # noqa: E402

# 来源包/版本身份（32 位十六进制与版本号）。
k_pkg_lerobot = "a" * 32
k_n_lerobot_version = 6
k_pkg_raw = "b" * 32
k_n_raw_version = 1
k_pkg_qc = "c" * 32
k_n_qc_version = 2
k_snapshot_id = "snapshot-dr02-20261014-001"
k_transfer_id = "transfer-train-20261014-001"
k_created_at = "2026-10-14T03:00:00Z"

k_required_output = (
    "manifest.json", "snapshot.json", "splits.json", "instructions.jsonl",
    "payload-index.json", "checksums.sha256", "README.txt",
)


# ---------------------------------------------------------------------------
# 工具
# ---------------------------------------------------------------------------


def _canonical_json(js_obj) -> str:
    """与服务端 canonicalJson 同形的规范 JSON（键升序、紧凑、UTF-8）。"""
    return json.dumps(js_obj, sort_keys=True, separators=(",", ":"), ensure_ascii=False)


def _sha256_bytes(by_data: bytes) -> str:
    return hashlib.sha256(by_data).hexdigest()


def _sha256_file(path_file: Path) -> str:
    h_hash = hashlib.sha256()
    with path_file.open("rb") as h_in:
        for by_chunk in iter(lambda: h_in.read(1 << 20), b""):
            h_hash.update(by_chunk)
    return h_hash.hexdigest()


def _tree_hashes(path_root: Path) -> dict:
    """数据目录只读清单：相对路径 → 文件内容摘要（只比文件，不比目录）。"""
    return {path.relative_to(path_root).as_posix(): _sha256_file(path)
            for path in sorted(path_root.rglob("*"), key=lambda p: p.as_posix())
            if path.is_file()}


def _write_json(path_file: Path, js_obj) -> None:
    path_file.parent.mkdir(parents=True, exist_ok=True)
    path_file.write_text(
        json.dumps(js_obj, indent=2, ensure_ascii=False, sort_keys=True) + "\n",
        encoding="utf-8")


def _put_chunk(path_root: Path, by_data: bytes) -> dict:
    """按 ChunkStore 的内容寻址布局写一个块；返回 Manifest 条目所需的字段。"""
    str_sha = _sha256_bytes(by_data)
    path_chunk = path_root / "chunks" / str_sha[:2] / str_sha[2:4] / (str_sha + ".chunk")
    path_chunk.parent.mkdir(parents=True, exist_ok=True)
    path_chunk.write_bytes(by_data)
    return {"path": "", "role": "", "blob_id": str_sha[:32],
            "size": len(by_data), "sha256": str_sha}


def _write_version_record(path_manifests: Path, str_pkg: str, n_ver: int,
                          v_entries: list) -> dict:
    """写一份 GET /v1/packages/{p}/versions/{v} 的存档，返回记录本身。

    manifest_digest 按服务端口径计算：只含 path/role/blob_id 的规范 Manifest；
    响应里的 size/sha256 是服务端事后补齐的字段，不参与摘要。
    """
    js_metadata = {"device": "robot-dr02", "task": "pick_cup",
                   "captured_at": "2026-10-14T01:00:00Z", "tags": {"scene": "table_01"}}
    js_submitted = {
        "metadata": js_metadata,
        "entries": [{"path": js_entry["path"], "role": js_entry["role"],
                     "blob_id": js_entry["blob_id"]} for js_entry in v_entries],
    }
    str_digest = _sha256_bytes(_canonical_json(js_submitted).encode("utf-8"))
    js_record = {
        "package_id": str_pkg,
        "version": n_ver,
        "state": "PUBLISHED",
        "manifest_digest": str_digest,
        "manifest": {
            "metadata": js_metadata,
            "entries": [{"path": js_entry["path"], "role": js_entry["role"],
                         "blob_id": js_entry["blob_id"],
                         "size": js_entry["size"], "sha256": js_entry["sha256"]}
                        for js_entry in v_entries],
        },
    }
    _write_json(path_manifests / (str_pkg + "-v" + str(n_ver) + ".json"), js_record)
    return js_record


def _run_cli(v_args: list, path_root: Path) -> subprocess.CompletedProcess:
    map_env = dict(os.environ)
    map_env["STORAGE_ROOT"] = str(path_root)
    map_env["PYTHONPATH"] = str(k_python_root) + os.pathsep + map_env.get("PYTHONPATH", "")
    return subprocess.run([sys.executable, "-m", "sp_admin", *v_args], env=map_env,
                          capture_output=True, text=True, check=False)


def _truthy(str_key: str) -> bool:
    return os.environ.get(str_key, "").strip().lower() in {"1", "true", "yes", "on"}


def _server_bin_or_skip() -> Path:
    import sp_server

    try:
        return sp_server.server_bin()
    except FileNotFoundError:
        if _truthy("SP_REQUIRE_SERVER_BIN"):
            raise
        pytest.skip("需要已编译的 build/storage-server（先 cmake --build build，"
                    "或用 SP_TEST_SERVER_BIN 指定）")


# ---------------------------------------------------------------------------
# 夹具：暂存快照（transfer/snapshot/splits/instructions/evidence/manifests）
# ---------------------------------------------------------------------------


def _make_empty_staging(tmp_path: Path):
    path_root = tmp_path / "root"
    path_root.mkdir()
    (path_root / "instance.lock").write_bytes(b"")
    path_in = tmp_path / "staging"
    (path_in / "evidence").mkdir(parents=True)
    (path_in / "manifests").mkdir()
    _write_json(path_in / "transfer.json", {
        "schema_version": 1, "transfer_id": k_transfer_id,
        "created_by": "data_admin_001", "created_at": k_created_at,
        "raw_hdf5_included": False,
    })
    _write_json(path_in / "snapshot.json", {
        "schema_version": 1, "snapshot_id": k_snapshot_id,
        "created_at": "2026-10-14T02:00:00Z", "created_by": "data_admin_001",
        "admission_policy": "successful_pure_teleop_v1", "replay_required": False,
        "episodes": [],
    })
    _write_json(path_in / "splits.json", {
        "schema_version": 1, "snapshot_id": k_snapshot_id,
        "seed": 42, "train": [], "val": [], "test": [],
    })
    (path_in / "instructions.jsonl").write_bytes(b"")
    return path_in, path_root


def _make_staging(tmp_path: Path, n_episodes: int = 3,
                  str_carried_hdf5: str | None = None):
    """构造一份含 LeRobot 包、标注、QC、转换报告与原始 HDF5 血缘的快照暂存目录。"""
    path_root = tmp_path / "root"
    path_root.mkdir()
    (path_root / "instance.lock").write_bytes(b"")
    path_in = tmp_path / "staging"
    (path_in / "evidence").mkdir(parents=True)
    (path_in / "manifests").mkdir()

    # 原始 HDF5：只做血缘校验，不进训练交付。
    by_raw = b"HDF5-EPISODE-386-BYTES\n"
    js_raw_entry = _put_chunk(path_root, by_raw)
    js_raw_entry.update({"path": "episode_386.hdf5", "role": "raw"})
    js_raw_record = _write_version_record(
        path_in / "manifests", k_pkg_raw, k_n_raw_version, [js_raw_entry])

    # LeRobot 转换产物（不含转换报告；报告由转换器在产物之后写入）。
    map_data = {
        "meta/info.json": b'{"robot_type": "dr02", "fps": 30}\n',
        "meta/episodes/chunk-000/file-000.parquet": b"EPISODES-PARQUET\n",
        "data/chunk-000/file-000.parquet": b"FRAMES-PARQUET\n",
        "videos/observation.images.front/chunk-000/file-000.mp4": b"MP4-BYTES\n",
    }
    for n_index in range(n_episodes):
        map_data["annotations/lerobot_events/v2/episode-%06d.jsonl" % n_index] = (
            json.dumps({"episode_index": n_index, "events": [
                {"event_id": "evt-%d" % n_index, "kind": "interval",
                 "label_name": "grasp", "start_us": 0, "end_us": 1000}]},
                ensure_ascii=False) + "\n").encode("utf-8")

    # 转换报告的 lerobot_digest：产物（不含报告）的 (path,size,sha256) 规范摘要。
    v_digest_files = [{"path": str_rel, "size": len(by_data),
                       "sha256": _sha256_bytes(by_data)}
                      for str_rel, by_data in sorted(map_data.items())]
    str_lerobot_digest = _sha256_bytes(_canonical_json(v_digest_files).encode("utf-8"))
    by_report = (json.dumps({
        "converter": {"name": "hdf5-to-lerobot-v3", "version": "1.0.0"},
        "provenance": {"hdf5_digest": js_raw_entry["sha256"],
                       "lerobot_digest": str_lerobot_digest,
                       "mapping_config_version": "mapping-v1"},
    }, ensure_ascii=False, sort_keys=True) + "\n").encode("utf-8")
    map_data["conversion/report.json"] = by_report

    v_entries = []
    for str_rel, by_data in sorted(map_data.items()):
        js_entry = _put_chunk(path_root, by_data)
        js_entry.update({"path": str_rel,
                         "role": ("annotation" if str_rel.startswith("annotations/")
                                  else ("auxiliary" if str_rel == "conversion/report.json"
                                        else "raw"))})
        v_entries.append(js_entry)
    if str_carried_hdf5 is not None:
        v_entries.append({**js_raw_entry, "path": str_carried_hdf5})
    js_lerobot_record = _write_version_record(
        path_in / "manifests", k_pkg_lerobot, k_n_lerobot_version, v_entries)

    # QC 报告包版本：只登记来源身份；报告正文以证据文件交付。
    by_qc_report = b'{"decision": "PASS", "rules": "qc_v2.0"}\n'
    js_qc_entry = _put_chunk(path_root, by_qc_report)
    js_qc_entry.update({"path": "qc/report.json", "role": "auxiliary"})
    js_qc_record = _write_version_record(
        path_in / "manifests", k_pkg_qc, k_n_qc_version, [js_qc_entry])

    v_episodes = []
    v_instruction_lines = []
    v_splits = {"train": [], "val": [], "test": []}
    v_split_names = ("train", "val", "test")
    for n_index in range(n_episodes):
        str_episode = "episode-%03d" % n_index
        str_split = v_split_names[n_index % len(v_split_names)]
        str_batch = "batch-" + str_split
        str_annotation_rel = "evidence/a%02d-annotation.jsonl" % n_index
        by_annotation = map_data[
            "annotations/lerobot_events/v2/episode-%06d.jsonl" % n_index]
        (path_in / str_annotation_rel).write_bytes(by_annotation)
        str_qc_rel = "evidence/a%02d-qc.json" % n_index
        (path_in / str_qc_rel).write_bytes(by_qc_report)
        str_control_rel = "evidence/a%02d-control.json" % n_index
        (path_in / str_control_rel).write_text(
            json.dumps({"mode": "teleop_only", "episode": str_episode},
                       ensure_ascii=False) + "\n", encoding="utf-8")

        str_instruction_id = "instruction-%03d" % n_index
        str_task_rel = "evidence/task-%03d.json" % n_index
        v_instruction_lines.append({
            "instruction_id": str_instruction_id, "task_id": "pick_cup",
            "original": "把杯子放到托盘上。", "english": "Place the cup on the tray.",
            "source": "operator_task_record",
            "source_record_file": str_task_rel,
            "verified_by": "reviewer_001", "verified_at": "2026-10-14T01:00:00Z",
        })
        (path_in / str_task_rel).write_text(
            json.dumps({"instruction_id": str_instruction_id}, ensure_ascii=False) + "\n",
            encoding="utf-8")

        js_evidence = {
            "schema_version": 1,
            "episode_id": str_episode,
            "robot_id": "robot_007",
            "collection_batch_id": str_batch,
            "source_group_id": "source-%03d" % n_index,
            "task_id": "pick_cup",
            "scene_id": "table_01",
            "raw": {"package_id": k_pkg_raw, "version": k_n_raw_version,
                    "manifest_digest": js_raw_record["manifest_digest"],
                    "hdf5_path": "episode_386.hdf5",
                    "hdf5_sha256": _sha256_bytes(by_raw)},
            "lerobot": {"package_id": k_pkg_lerobot, "version": k_n_lerobot_version,
                        "manifest_digest": js_lerobot_record["manifest_digest"],
                        "data_digest": str_lerobot_digest,
                        "episode_index": n_index,
                        "payload_root": "packages/lerobot-v%d/" % k_n_lerobot_version,
                        "frame_count": 100},
            "annotation": {"package_version": k_n_lerobot_version,
                           "file": str_annotation_rel,
                           "digest": _sha256_bytes(by_annotation)},
            "qc": {"package_id": k_pkg_qc, "version": k_n_qc_version,
                   "report_file": str_qc_rel,
                   "report_sha256": _sha256_bytes(by_qc_report),
                   "decision": "PASS"},
            "review": {"review_id": "d" * 32, "review_seq": 1, "decision": "ACCEPT",
                       "reviewer_id": "reviewer_001",
                       "recorded_at": "2026-10-14T01:00:00Z",
                       "qc_package_id": k_pkg_qc, "qc_version": k_n_qc_version,
                       "annotation_digest": _sha256_bytes(by_annotation),
                       "unresolved_issues": []},
            "instruction_id": str_instruction_id,
            "control": {"mode": "teleop_only", "evidence_file": str_control_rel,
                        "confirmed_by": "reviewer_001",
                        "confirmed_at": "2026-10-14T01:00:00Z"},
            "replay": {"status": "not_performed", "evidence_file": None},
            "source_record_files": [str_qc_rel],
        }
        _write_json(path_in / "evidence" / ("a%02d.json" % n_index), js_evidence)

        v_episodes.append({
            "episode_id": str_episode, "collection_batch_id": str_batch,
            "source_group_id": "source-%03d" % n_index,
            "evidence_file": "evidence/a%02d.json" % n_index,
        })
        v_splits[str_split].append(str_episode)

    # 快照成员故意乱序：导出必须稳定排序。
    _write_json(path_in / "snapshot.json", {
        "schema_version": 1, "snapshot_id": k_snapshot_id,
        "created_at": "2026-10-14T02:00:00Z", "created_by": "data_admin_001",
        "admission_policy": "successful_pure_teleop_v1", "replay_required": False,
        "episodes": list(reversed(v_episodes)),
    })
    _write_json(path_in / "splits.json", {
        "schema_version": 1, "snapshot_id": k_snapshot_id, "seed": 42,
        "grouping_policy": "collection_batch_and_source_union_v1",
        "batch_assignment": dict(("batch-" + name, name) for name in v_split_names),
        "train": sorted(v_splits["train"]), "val": sorted(v_splits["val"]),
        "test": sorted(v_splits["test"]),
    })
    (path_in / "instructions.jsonl").write_text(
        "\n".join(json.dumps(js_line, ensure_ascii=False)
                  for js_line in v_instruction_lines) + "\n", encoding="utf-8")
    _write_json(path_in / "transfer.json", {
        "schema_version": 1, "transfer_id": k_transfer_id,
        "created_by": "data_admin_001", "created_at": k_created_at,
        "media_id": "USB-001", "raw_hdf5_included": False,
    })
    return path_in, path_root, {
        "lerobot_digest": js_lerobot_record["manifest_digest"],
        "raw_digest": js_raw_record["manifest_digest"],
        "report_digest": str_lerobot_digest,
        "qc_digest": js_qc_record["manifest_digest"],
    }


# ---------------------------------------------------------------------------
# 第 1 部分：接线与停机门
# ---------------------------------------------------------------------------


def test_export_training_is_registered_and_help_lists_contract():
    """export-training 是顶层叶子命令，--help 列出输入/输出/停机与退出码约定。"""

    parser = cli.build_parser()
    v_top = next(action for action in parser._actions
                 if action.__class__.__name__ == "_SubParsersAction")
    assert "export-training" in v_top.choices

    res = subprocess.run(
        [sys.executable, "-m", "sp_admin", "export-training", "--help"],
        env=dict(os.environ, PYTHONPATH=str(k_python_root)
                 + os.pathsep + os.environ.get("PYTHONPATH", "")),
        capture_output=True, text=True, check=False)
    assert res.returncode == 0, res.stderr
    for str_flag in ("--input", "--output", "--force", "--json", "--storage-root"):
        assert str_flag in res.stdout, res.stdout
    assert "须停机" in res.stdout, res.stdout


def test_refused_while_service_runs_and_readonly_after_stop(tmp_path):
    """服务运行中拒绝（退出 2，不产出）；停机后从真实 ChunkStore 导出且不改数据目录。"""

    path_bin = _server_bin_or_skip()
    import sp_server
    from sp_client.client import StorageClient
    from sp_client.manifest import build_manifest

    path_root = tmp_path / "root"
    path_root.mkdir()
    str_project = sp_server.create_project("export-live", path_root)
    str_token = sp_server.issue_token(str_project, path_root, b_write=True)
    path_in = tmp_path / "staging"
    (path_in / "evidence").mkdir(parents=True)
    (path_in / "manifests").mkdir()

    proc, str_endpoint = sp_server.launch_server(
        path_root, path_bin=path_bin, str_log_tag="sp-export-live")
    try:
        with StorageClient(str_endpoint, str_token, str_project=str_project,
                           path_state_dir=str(tmp_path / "client-state")) as obj_client:
            path_files = tmp_path / "files"
            map_files = {
                "meta/info.json": b'{"robot_type": "dr02"}\n',
                "data/chunk-000/file-000.parquet": b"PARQUET-BYTES\n",
                "videos/front.mp4": b"MP4-BYTES\n",
            }
            v_entries = []
            for str_rel, by_data in sorted(map_files.items()):
                path_file = path_files / str_rel
                path_file.parent.mkdir(parents=True, exist_ok=True)
                path_file.write_bytes(by_data)
                obj_blob = obj_client.upload_file(path_file)
                v_entries.append({"path": str_rel, "role": "raw",
                                  "blob_id": obj_blob.str_blob_id})
            obj_pkg = obj_client.create_package()
            obj_ver = obj_client.create_version(obj_pkg.str_package_id, 0,
                                                opt_note="export-live")
            obj_manifest = obj_client.set_manifest(
                obj_pkg.str_package_id, obj_ver.n_version, build_manifest(v_entries))
            obj_client.publish_version(obj_pkg.str_package_id, obj_ver.n_version,
                                       obj_manifest.str_manifest_digest)
            obj_info = obj_client.get_version(obj_pkg.str_package_id, obj_ver.n_version)
            _write_json(path_in / "manifests" /
                        (obj_pkg.str_package_id + "-v1.json"), {
                            "package_id": obj_pkg.str_package_id, "version": 1,
                            "state": "PUBLISHED",
                            "manifest_digest": obj_manifest.str_manifest_digest,
                            "manifest": obj_info.opt_manifest,
                        })
            str_pkg = obj_pkg.str_package_id
            str_manifest_digest = obj_manifest.str_manifest_digest

        str_instruction_id = "instruction-live-001"
        _write_json(path_in / "evidence" / "a00-qc.json", {"decision": "PASS"})
        (path_in / "evidence" / "a00-control.json").write_text(
            '{"mode": "teleop_only"}\n', encoding="utf-8")
        _write_json(path_in / "evidence" / "a00.json", {
            "schema_version": 1, "episode_id": "episode-000",
            "collection_batch_id": "batch-a", "source_group_id": "source-a",
            "task_id": "pick_cup", "scene_id": "table_01",
            "lerobot": {"package_id": str_pkg, "version": 1,
                        "manifest_digest": str_manifest_digest,
                        "episode_index": 0,
                        "payload_root": "packages/live-v1/", "frame_count": 100},
            "instruction_id": str_instruction_id,
            "control": {"mode": "teleop_only", "evidence_file":
                        "evidence/a00-control.json"},
            "source_record_files": ["evidence/a00-qc.json"],
        })
        _write_json(path_in / "snapshot.json", {
            "schema_version": 1, "snapshot_id": "snapshot-live-001",
            "created_at": "2026-10-14T02:00:00Z", "created_by": "data_admin_001",
            "admission_policy": "successful_pure_teleop_v1", "replay_required": False,
            "episodes": [{"episode_id": "episode-000",
                          "collection_batch_id": "batch-a",
                          "source_group_id": "source-a",
                          "evidence_file": "evidence/a00.json"}],
        })
        _write_json(path_in / "splits.json", {
            "schema_version": 1, "snapshot_id": "snapshot-live-001",
            "train": ["episode-000"], "val": [], "test": [],
        })
        (path_in / "instructions.jsonl").write_text(
            json.dumps({"instruction_id": str_instruction_id,
                        "original": "把杯子放好。", "english": "Place the cup.",
                        "source": "operator_task_record",
                        "verified_by": "reviewer_001",
                        "verified_at": "2026-10-14T01:00:00Z"},
                       ensure_ascii=False) + "\n", encoding="utf-8")
        _write_json(path_in / "transfer.json", {
            "schema_version": 1, "transfer_id": "transfer-live-001",
            "created_by": "data_admin_001", "created_at": k_created_at,
            "raw_hdf5_included": False,
        })

        # 服务运行中：必须拒绝，且不创建输出目录。
        path_out_busy = tmp_path / "out-rejected"
        res_busy = _run_cli(["export-training", "--input", str(path_in),
                             "--output", str(path_out_busy)], path_root)
        assert res_busy.returncode == 2, (res_busy.returncode, res_busy.stdout,
                                          res_busy.stderr)
        assert "实例锁被占用" in res_busy.stderr, res_busy.stderr
        assert "storage-server" in res_busy.stderr, res_busy.stderr
        assert not path_out_busy.exists(), list(path_out_busy.rglob("*"))
    finally:
        sp_server.terminate(proc)

    # 停机后：真实 ChunkStore 读出的字节必须与来源一致，且数据目录逐字节不变。
    map_before = _tree_hashes(path_root)
    path_out = tmp_path / "out-live"
    res_ok = _run_cli(["export-training", "--input", str(path_in),
                       "--output", str(path_out), "--json"], path_root)
    assert res_ok.returncode == 0, (res_ok.returncode, res_ok.stdout, res_ok.stderr)
    js_summary = json.loads(res_ok.stdout.strip().splitlines()[-1])
    assert js_summary["status"] == "EXPORTED", js_summary
    assert js_summary["episode_count"] == 1, js_summary
    assert (path_out / "packages" / "live-v1" / "meta" / "info.json").read_bytes() == \
        map_files["meta/info.json"]
    assert (path_out / "packages" / "live-v1" / "data" / "chunk-000" /
            "file-000.parquet").read_bytes() == map_files["data/chunk-000/file-000.parquet"]
    assert _tree_hashes(path_root) == map_before, "导出不得改动 STORAGE_ROOT（含业务键与块）"
    res_sha = subprocess.run(["sha256sum", "-c", "checksums.sha256"], cwd=str(path_out),
                             capture_output=True, text=True, check=False)
    assert res_sha.returncode == 0, (res_sha.stdout, res_sha.stderr)


# ---------------------------------------------------------------------------
# 第 2 部分：确定性、清单一致性与只读
# ---------------------------------------------------------------------------


def test_export_is_deterministic_and_manifest_matches_content(tmp_path):
    """同一输入两次导出逐文件相同；清单、payload-index、checksums 与实际字节互相钉住。"""

    path_in, path_root, _map_digests = _make_staging(tmp_path)
    map_root_before = _tree_hashes(path_root)
    path_out_a = tmp_path / "out-a"
    path_out_b = tmp_path / "out-b"
    res_a = _run_cli(["export-training", "--input", str(path_in),
                      "--output", str(path_out_a), "--json"], path_root)
    res_b = _run_cli(["export-training", "--input", str(path_in),
                      "--output", str(path_out_b), "--json"], path_root)
    assert res_a.returncode == 0, res_a.stderr
    assert res_b.returncode == 0, res_b.stderr
    assert json.loads(res_a.stdout.strip())["file_count"] == \
        json.loads(res_b.stdout.strip())["file_count"]

    map_a = _tree_hashes(path_out_a)
    map_b = _tree_hashes(path_out_b)
    assert map_a == map_b, "同输入两次导出必须逐字节相同"
    for str_name in k_required_output:
        assert str_name in map_a, str_name

    # --force 是"先完整构建临时目录、再替换"：覆盖同一路径后仍逐字节相同。
    res_force = _run_cli(["export-training", "--input", str(path_in),
                          "--output", str(path_out_a), "--force"], path_root)
    assert res_force.returncode == 0, res_force.stderr
    assert _tree_hashes(path_out_a) == map_a

    # checksums.sha256 覆盖除自身外的全部文件，逐条与真实字节一致。
    v_lines = (path_out_a / "checksums.sha256").read_text(encoding="utf-8").splitlines()
    map_sums = {}
    for str_line in v_lines:
        str_digest, str_rel = str_line.split("  ", 1)
        map_sums[str_rel] = str_digest
    assert sorted(map_sums) == sorted(set(map_a) - {"checksums.sha256"}), map_sums
    for str_rel, str_digest in map_sums.items():
        assert _sha256_file(path_out_a / str_rel) == str_digest, str_rel
    res_sha = subprocess.run(["sha256sum", "-c", "checksums.sha256"], cwd=str(path_out_a),
                             capture_output=True, text=True, check=False)
    assert res_sha.returncode == 0, (res_sha.stdout, res_sha.stderr)

    # manifest / snapshot / payload-index 内部摘要闭包。
    js_manifest = json.loads((path_out_a / "manifest.json").read_text(encoding="utf-8"))
    assert js_manifest["transfer_id"] == k_transfer_id
    assert js_manifest["snapshot_id"] == k_snapshot_id
    assert js_manifest["episode_count"] == 3
    assert js_manifest["created_at"] == k_created_at
    assert js_manifest["raw_hdf5_included"] is False
    js_snapshot = json.loads((path_out_a / "snapshot.json").read_text(encoding="utf-8"))
    assert js_snapshot["snapshot_id"] == k_snapshot_id
    assert [js_ep["episode_id"] for js_ep in js_snapshot["episodes"]] == [
        "episode-000", "episode-001", "episode-002"]
    assert js_snapshot["splits_sha256"] == _sha256_file(path_out_a / "splits.json")
    assert js_snapshot["instruction_sha256"] == _sha256_file(
        path_out_a / "instructions.jsonl")
    assert js_snapshot["payload_index_sha256"] == _sha256_file(
        path_out_a / "payload-index.json")
    assert js_manifest["snapshot_sha256"] == _sha256_file(path_out_a / "snapshot.json")
    assert js_manifest["splits_sha256"] == _sha256_file(path_out_a / "splits.json")
    json_splits = json.loads((path_out_a / "splits.json").read_text(encoding="utf-8"))
    assert json_splits["actual_episode_counts"] == {"train": 1, "val": 1, "test": 1}
    assert json_splits["train"] == ["episode-000"]
    assert json_splits["val"] == ["episode-001"]
    assert json_splits["test"] == ["episode-002"]

    # payload-index：条目、大小、sha256 与来源版本均与文件及 Manifest 记录一致。
    js_index = json.loads((path_out_a / "payload-index.json").read_text(encoding="utf-8"))
    assert js_index["snapshot_id"] == k_snapshot_id
    map_index = {js_entry["path"]: js_entry for js_entry in js_index["files"]}
    assert len(map_index) == len(js_index["files"]), "payload-index 路径必须唯一"
    for str_rel, js_entry in map_index.items():
        path_file = path_out_a / str_rel
        assert path_file.is_file(), str_rel
        assert js_entry["size_bytes"] == path_file.stat().st_size, str_rel
        assert js_entry["sha256"] == _sha256_file(path_file), str_rel
    str_meta = "packages/lerobot-v6/meta/info.json"
    assert map_index[str_meta]["source"]["package_id"] == k_pkg_lerobot
    assert map_index[str_meta]["source"]["version"] == k_n_lerobot_version
    assert map_index[str_meta]["source"]["manifest_path"] == "meta/info.json"
    assert map_index[str_meta]["episodes"] == [
        "episode-000", "episode-001", "episode-002"]
    str_annotation = "evidence/a00-annotation.jsonl"
    assert map_index[str_annotation]["source"] is None
    assert map_index[str_annotation]["episodes"] == ["episode-000"]
    # 原始 HDF5 只作血缘：既不出现在交付目录，也不进 payload-index。
    assert not any(str_rel.endswith(".hdf5") for str_rel in map_index), sorted(map_index)
    assert not list(path_out_a.rglob("*.hdf5"))

    # 只读：导出前后 STORAGE_ROOT 逐字节不变。
    assert _tree_hashes(path_root) == map_root_before


@pytest.mark.parametrize("str_hdf5_path", [
    "hdf5/episode.hdf5", "hdf5/episode.h5", "hdf5/episode.HDF5", "hdf5/episode.H5"])
@pytest.mark.parametrize("b_include_raw", [False, True], ids=["lineage-only", "explicit-include"])
def test_carried_hdf5_obeys_delivery_policy(tmp_path, str_hdf5_path, b_include_raw):
    path_in, path_root, digests = _make_staging(tmp_path, str_carried_hdf5=str_hdf5_path)
    transfer = json.loads((path_in / "transfer.json").read_text())
    transfer["raw_hdf5_included"] = b_include_raw
    _write_json(path_in / "transfer.json", transfer)
    root_before = _tree_hashes(path_root)
    source_before = _tree_hashes(path_in)
    outputs = [tmp_path / "out-a", tmp_path / "out-b"]
    for output in outputs:
        res = _run_cli(["export-training", "--input", str(path_in),
                        "--output", str(output)], path_root)
        assert res.returncode == 0, res.stderr
        index = json.loads((output / "payload-index.json").read_text())
        entries = {entry["path"]: entry for entry in index["files"]}
        relative = "packages/lerobot-v6/" + str_hdf5_path
        assert (relative in entries) is b_include_raw
        assert (output / relative).is_file() is b_include_raw
        if b_include_raw:
            assert entries[relative]["sha256"] == _sha256_file(output / relative)
            assert entries[relative]["source"]["manifest_path"] == str_hdf5_path
        package = index["packages"][0]
        assert package["manifest_digest"] == digests["lerobot_digest"]
        assert package["file_count"] == sum(path.startswith(package["payload_root"]) for path in entries)
        for path, entry in entries.items():
            assert (output / path).stat().st_size == entry["size_bytes"]
            assert _sha256_file(output / path) == entry["sha256"]
        assert subprocess.run(["sha256sum", "-c", "checksums.sha256"],
            cwd=output, capture_output=True).returncode == 0
    assert _tree_hashes(outputs[0]) == _tree_hashes(outputs[1])
    assert _tree_hashes(path_root) == root_before
    assert _tree_hashes(path_in) == source_before


def test_carried_hdf5_exclusion_still_requires_readable_lineage(tmp_path):
    path_in, path_root, _ = _make_staging(tmp_path, str_carried_hdf5="hdf5/source.h5")
    record = json.loads((path_in / "manifests" /
        f"{k_pkg_raw}-v{k_n_raw_version}.json").read_text())
    digest = record["manifest"]["entries"][0]["sha256"]
    (path_root / "chunks" / digest[:2] / digest[2:4] / (digest + ".chunk")).unlink()
    output = tmp_path / "missing-lineage"
    res = _run_cli(["export-training", "--input", str(path_in), "--output", str(output)], path_root)
    assert res.returncode == 4, res.stderr
    assert not output.exists()


def test_chunk_digest_mismatch_is_refused_with_exit_4(tmp_path):
    """块内容与 Manifest 的 sha256 不符：退出 4，且不落下半成品交付目录。"""

    path_in, path_root, _map = _make_staging(tmp_path)
    str_meta = "meta/info.json"
    js_manifest = json.loads((path_in / "manifests" /
                              (k_pkg_lerobot + "-v" + str(k_n_lerobot_version) +
                               ".json")).read_text(encoding="utf-8"))
    str_sha = next(js_entry["sha256"] for js_entry in js_manifest["manifest"]["entries"]
                   if js_entry["path"] == str_meta)
    path_chunk = (path_root / "chunks" / str_sha[:2] / str_sha[2:4] /
                  (str_sha + ".chunk"))
    # 等长篡改：先命中 SHA-256 复算（而不是大小检查）。
    by_tampered = bytearray(path_chunk.read_bytes())
    by_tampered[0] ^= 0xFF
    path_chunk.write_bytes(bytes(by_tampered))

    path_out = tmp_path / "out-corrupt"
    res = _run_cli(["export-training", "--input", str(path_in),
                    "--output", str(path_out)], path_root)
    assert res.returncode == 4, (res.returncode, res.stdout, res.stderr)
    assert "摘要不符" in res.stderr or "块摘要" in res.stderr, res.stderr
    assert not path_out.exists(), list(path_out.rglob("*"))


def test_annotation_digest_must_match_source_version(tmp_path):
    """标注文件摘要不在来源版本 Manifest 中：退出 4（来源版本不可追溯）。"""

    path_in, path_root, _map = _make_staging(tmp_path)
    path_annotation = path_in / "evidence" / "a00-annotation.jsonl"
    path_annotation.write_bytes(path_annotation.read_bytes() + b'{"extra": true}\n')

    path_out = tmp_path / "out-bad-annotation"
    res = _run_cli(["export-training", "--input", str(path_in),
                    "--output", str(path_out)], path_root)
    assert res.returncode == 4, (res.returncode, res.stdout, res.stderr)
    assert "标注" in res.stderr, res.stderr
    assert not path_out.exists()


# ---------------------------------------------------------------------------
# 第 3 部分：空数据集与含标注/转换产物的数据集
# ---------------------------------------------------------------------------


def test_empty_snapshot_exports_deterministic_empty_bundle(tmp_path):
    """零 episode：仍按同一布局导出（episode_count=0），README 明示不可用于正式训练。"""

    path_in, path_root = _make_empty_staging(tmp_path)
    path_out_a = tmp_path / "out-empty-a"
    path_out_b = tmp_path / "out-empty-b"
    res_a = _run_cli(["export-training", "--input", str(path_in),
                      "--output", str(path_out_a), "--json"], path_root)
    res_b = _run_cli(["export-training", "--input", str(path_in),
                      "--output", str(path_out_b), "--json"], path_root)
    assert res_a.returncode == 0, res_a.stderr
    assert res_b.returncode == 0, res_b.stderr
    assert json.loads(res_a.stdout.strip())["episode_count"] == 0
    assert _tree_hashes(path_out_a) == _tree_hashes(path_out_b)
    js_manifest = json.loads((path_out_a / "manifest.json").read_text(encoding="utf-8"))
    assert js_manifest["episode_count"] == 0
    js_snapshot = json.loads((path_out_a / "snapshot.json").read_text(encoding="utf-8"))
    assert js_snapshot["episodes"] == []
    js_index = json.loads((path_out_a / "payload-index.json").read_text(encoding="utf-8"))
    assert [js_entry["path"] for js_entry in js_index["files"]] == ["instructions.jsonl"]
    assert "空快照" in (path_out_a / "README.txt").read_text(encoding="utf-8")
    res_sha = subprocess.run(["sha256sum", "-c", "checksums.sha256"], cwd=str(path_out_a),
                             capture_output=True, text=True, check=False)
    assert res_sha.returncode == 0, (res_sha.stdout, res_sha.stderr)


def test_annotated_converted_dataset_is_fully_indexed(tmp_path):
    """标注/QC/转换产物逐项进入交付与清单，转换报告与原始血缘可追溯。"""

    path_in, path_root, map_digests = _make_staging(tmp_path)
    path_out = tmp_path / "out-annotated"
    res = _run_cli(["export-training", "--input", str(path_in),
                    "--output", str(path_out), "--json"], path_root)
    assert res.returncode == 0, res.stderr
    js_summary = json.loads(res.stdout.strip())
    assert js_summary["package_count"] == 1, js_summary

    js_index = json.loads((path_out / "payload-index.json").read_text(encoding="utf-8"))
    map_index = {js_entry["path"]: js_entry for js_entry in js_index["files"]}
    # 转换报告：属于 LeRobot 包版本，role=auxiliary，可追溯到 Manifest 条目。
    str_report = "packages/lerobot-v6/conversion/report.json"
    assert map_index[str_report]["source"]["role"] == "auxiliary"
    assert map_index[str_report]["source"]["manifest_path"] == "conversion/report.json"
    # 标注 JSONL：作为证据交付，并关联到具体 episode。
    str_annotation = "evidence/a01-annotation.jsonl"
    assert map_index[str_annotation]["episodes"] == ["episode-001"]
    # 逐 episode 证据、QC 报告、控制记录与任务侧记录全部登记。
    for str_rel in ("evidence/a00.json", "evidence/a00-qc.json",
                    "evidence/a00-control.json", "evidence/task-000.json"):
        assert str_rel in map_index, str_rel
    # 来源版本摘要：snapshot 的 payload-index 摘要与真实文件一致。
    js_snapshot = json.loads((path_out / "snapshot.json").read_text(encoding="utf-8"))
    assert js_snapshot["payload_index_sha256"] == _sha256_file(
        path_out / "payload-index.json")
    # 转换报告里的血缘摘要必须与 evidence 的 raw/lerobot 引用一致。
    js_report = json.loads((path_out / str_report).read_text(encoding="utf-8"))
    assert js_report["provenance"]["hdf5_digest"] == _sha256_bytes(
        b"HDF5-EPISODE-386-BYTES\n")
    assert js_report["provenance"]["lerobot_digest"] == map_digests["report_digest"]


def test_existing_output_requires_force_and_output_inside_storage_root_is_refused(tmp_path):
    """输出已存在 → 退出 3；输出落在 STORAGE_ROOT 内 → 退出 2（不写任何文件）。"""

    path_in, path_root = _make_empty_staging(tmp_path)
    path_out = tmp_path / "out-exists"
    path_out.mkdir()
    (path_out / "keep.txt").write_text("keep\n", encoding="utf-8")

    res = _run_cli(["export-training", "--input", str(path_in),
                    "--output", str(path_out)], path_root)
    assert res.returncode == 3, (res.returncode, res.stdout, res.stderr)
    assert "已存在" in res.stderr, res.stderr
    assert (path_out / "keep.txt").read_text(encoding="utf-8") == "keep\n"

    path_inside = path_root / "export-out"
    res_inside = _run_cli(["export-training", "--input", str(path_in),
                           "--output", str(path_inside)], path_root)
    assert res_inside.returncode == 2, (res_inside.returncode, res_inside.stdout,
                                        res_inside.stderr)
    assert "STORAGE_ROOT" in res_inside.stderr, res_inside.stderr
    assert not path_inside.exists()


# ---------------------------------------------------------------------------
# 跨块 Blob：有序块映射（评审 P1：整文件摘要不是单块 ID）
# ---------------------------------------------------------------------------


def _rewrite_lerobot_entry(path_in: Path, str_path: str,
                           map_replace: dict) -> dict:
    """改写来源版本记录里某条目的字段（不改 blob_id，故 manifest_digest 仍成立）。"""
    path_record = (path_in / "manifests" /
                   (k_pkg_lerobot + "-v" + str(k_n_lerobot_version) + ".json"))
    js_record = json.loads(path_record.read_text(encoding="utf-8"))
    for js_entry in js_record["manifest"]["entries"]:
        if js_entry["path"] == str_path:
            js_entry.update(map_replace)
            _write_json(path_record, js_record)
            return js_entry
    raise AssertionError("来源版本记录里没有条目: " + str_path)


def _put_blob_chunks(path_root: Path, by_data: bytes, v_lengths: list) -> list:
    """按给定切分把正文写成多个内容寻址块，返回有序块映射。"""
    v_chunks = []
    n_offset = 0
    for n_length in v_lengths:
        by_chunk = by_data[n_offset:n_offset + n_length]
        assert len(by_chunk) == n_length
        str_chunk_id = _sha256_bytes(by_chunk)
        path_chunk = (path_root / "chunks" / str_chunk_id[:2] /
                      str_chunk_id[2:4] / (str_chunk_id + ".chunk"))
        path_chunk.parent.mkdir(parents=True, exist_ok=True)
        path_chunk.write_bytes(by_chunk)
        v_chunks.append({"index": len(v_chunks), "chunk_id": str_chunk_id,
                         "length": n_length})
        n_offset += n_length
    return v_chunks


k_multi_chunk_path = "meta/episodes/chunk-000/file-000.parquet"


def test_multi_chunk_blob_is_assembled_from_ordered_chunk_map(tmp_path):
    """跨块条目按 `chunks` 顺序重组：整文件摘要与大小都由块序列复核。

    判别性：把块映射当成"整文件摘要就是一个块 ID"（旧实现）时，这个条目在本地
    ChunkStore 里找不到 `<整文件SHA>.chunk`，导出会误报"块缺失"。
    """

    path_in, path_root, _map = _make_staging(tmp_path)
    # 用真实的多块正文替换该条目：切分点由块映射给出，不依赖引擎块大小常量。
    by_payload = b"PARQUET-HEAD|SECOND-BLOCK|TAIL"
    v_lengths = [13, 12, 5]
    assert sum(v_lengths) == len(by_payload)
    v_chunks = _put_blob_chunks(path_root, by_payload, v_lengths)
    _rewrite_lerobot_entry(path_in, k_multi_chunk_path, {
        "size": len(by_payload),
        "sha256": _sha256_bytes(by_payload),
        "chunks": v_chunks,
    })

    path_out = tmp_path / "out-multi-chunk"
    res = _run_cli(["export-training", "--input", str(path_in),
                    "--output", str(path_out)], path_root)
    assert res.returncode == 0, (res.returncode, res.stdout, res.stderr)
    path_delivered = path_out / "packages" / ("lerobot-v%d" % k_n_lerobot_version)
    path_target = path_delivered / k_multi_chunk_path
    assert path_target.is_file(), sorted(p.as_posix() for p in path_out.rglob("*"))
    assert path_target.read_bytes() == by_payload


def test_multi_chunk_blob_without_chunk_map_is_refused_with_contract_reason(tmp_path):
    """遗留记录缺 `chunks` 且必然跨块：退出 4 并说明缺块映射，不误报"块缺失"。"""

    path_in, path_root, _map = _make_staging(tmp_path)
    from sp_admin import export_training

    n_size = export_training.k_engine_chunk_size + 4
    str_sha = "d" * 64
    _rewrite_lerobot_entry(path_in, k_multi_chunk_path, {
        "size": n_size, "sha256": str_sha,
    })

    path_out = tmp_path / "out-legacy-multi-chunk"
    res = _run_cli(["export-training", "--input", str(path_in),
                    "--output", str(path_out)], path_root)
    assert res.returncode == 4, (res.returncode, res.stdout, res.stderr)
    assert "有序块映射" in res.stderr, res.stderr
    assert "块缺失" not in res.stderr, res.stderr
    assert not path_out.exists(), list(path_out.rglob("*"))


def test_multi_chunk_map_rejects_tampered_chunk_and_wrong_order(tmp_path):
    """块被替换或块序被改：逐块摘要校验必须拒绝（退出 4）。"""

    path_in, path_root, _map = _make_staging(tmp_path)
    by_payload = b"BLOCK-ONE-BYTES|BLOCK-TWO"
    v_lengths = [15, 10]
    v_chunks = _put_blob_chunks(path_root, by_payload, v_lengths)
    _rewrite_lerobot_entry(path_in, k_multi_chunk_path, {
        "size": len(by_payload),
        "sha256": _sha256_bytes(by_payload),
        "chunks": list(reversed(v_chunks)),
    })

    path_out = tmp_path / "out-bad-order"
    res = _run_cli(["export-training", "--input", str(path_in),
                    "--output", str(path_out)], path_root)
    assert res.returncode == 4, (res.returncode, res.stdout, res.stderr)
    assert not path_out.exists(), list(path_out.rglob("*"))


# ---------------------------------------------------------------------------
# 冻结快照新分支：evidence_sha256 钉住、immutable 原字节导出、缺文件报错
# ---------------------------------------------------------------------------


def _pin_snapshot_immutable(path_in: Path) -> None:
    js_snapshot = json.loads((path_in / "snapshot.json").read_text(encoding="utf-8"))
    js_snapshot["immutable"] = True
    _write_json(path_in / "snapshot.json", js_snapshot)


def test_frozen_evidence_sha256_mismatch_refuses_with_exit_4(tmp_path):
    """快照声明 evidence_sha256 且与证据文件不符 → 退出 4（完整性），不产出目录。"""

    path_in, path_root, _map = _make_staging(tmp_path)
    js_snapshot = json.loads((path_in / "snapshot.json").read_text(encoding="utf-8"))
    js_snapshot["episodes"][0]["evidence_sha256"] = "0" * 64  # 必然不符
    _write_json(path_in / "snapshot.json", js_snapshot)

    path_out = tmp_path / "out-digest-mismatch"
    res = _run_cli(["export-training", "--input", str(path_in),
                    "--output", str(path_out)], path_root)
    assert res.returncode == 4, (res.returncode, res.stdout, res.stderr)
    assert "冻结证据摘要不符" in res.stderr, res.stderr
    assert not path_out.exists(), list(path_out.rglob("*"))


def test_frozen_evidence_sha256_match_allows_export(tmp_path):
    """摘要钉住且一致 → 正常导出；未钉住的 episode 不受影响（向后兼容）。"""

    path_in, path_root, _map = _make_staging(tmp_path)
    js_snapshot = json.loads((path_in / "snapshot.json").read_text(encoding="utf-8"))
    # 只钉第一个 episode；其余保持无摘要（旧快照路径）。
    js_snapshot["episodes"][0]["evidence_sha256"] = _sha256_file(
        path_in / js_snapshot["episodes"][0]["evidence_file"])
    _write_json(path_in / "snapshot.json", js_snapshot)

    path_out = tmp_path / "out-digest-match"
    res = _run_cli(["export-training", "--input", str(path_in),
                    "--output", str(path_out), "--json"], path_root)
    assert res.returncode == 0, (res.returncode, res.stdout, res.stderr)
    assert json.loads(res.stdout.strip().splitlines()[-1])["episode_count"] == 3


def test_immutable_snapshot_exports_splits_and_instructions_verbatim(tmp_path):
    """immutable=true：splits.json 与 instructions.jsonl 按输入原字节交付，不改写。"""

    path_in, path_root, _map = _make_staging(tmp_path)
    _pin_snapshot_immutable(path_in)

    # 故意写成与规范化输出不同的形态：缩进/键序/乱序 + 非 ASCII 转义。
    js_splits = json.loads((path_in / "splits.json").read_text(encoding="utf-8"))
    by_splits_raw = json.dumps(js_splits, ensure_ascii=True, indent=2).encode("utf-8")
    (path_in / "splits.json").write_bytes(by_splits_raw)
    v_lines = (path_in / "instructions.jsonl").read_text(
        encoding="utf-8").splitlines()[::-1]
    by_instructions_raw = ("\n".join(
        json.dumps(json.loads(str_line), ensure_ascii=True) for str_line in v_lines
    ) + "\n").encode("utf-8")
    (path_in / "instructions.jsonl").write_bytes(by_instructions_raw)

    path_out = tmp_path / "out-immutable"
    res = _run_cli(["export-training", "--input", str(path_in),
                    "--output", str(path_out)], path_root)
    assert res.returncode == 0, (res.returncode, res.stdout, res.stderr)
    assert (path_out / "splits.json").read_bytes() == by_splits_raw, \
        "immutable 快照的 splits.json 必须逐字节保留"
    assert (path_out / "instructions.jsonl").read_bytes() == by_instructions_raw, \
        "immutable 快照的 instructions.jsonl 必须逐字节保留"

    # 对照：同一输入去掉 immutable → 走规范化契约，输出与原字节不同。
    (tmp_path / "control").mkdir()
    path_in2, path_root2, _map2 = _make_staging(tmp_path / "control")
    (path_in2 / "splits.json").write_bytes(by_splits_raw)
    (path_in2 / "instructions.jsonl").write_bytes(by_instructions_raw)
    path_out2 = tmp_path / "out-normalized"
    res2 = _run_cli(["export-training", "--input", str(path_in2),
                     "--output", str(path_out2)], path_root2)
    assert res2.returncode == 0, (res2.returncode, res2.stdout, res2.stderr)
    assert (path_out2 / "splits.json").read_bytes() != by_splits_raw, \
        "非 immutable 输入仍按规范化输出（缩进/键序被规范化）"
    assert (path_out2 / "instructions.jsonl").read_bytes() != by_instructions_raw, \
        "非 immutable 输入的指令行按 instruction_id 排序、非 ASCII 不转义"


def test_immutable_snapshot_missing_frozen_file_fails_closed(tmp_path, monkeypatch):
    """immutable 冻结文件在装载后缺失 → 退出 2（输入损坏），不裸抛 OSError。"""

    from sp_admin import export_training

    path_in, path_root, _map = _make_staging(tmp_path)
    _pin_snapshot_immutable(path_in)

    load_original = export_training._load_instructions

    def _load_then_delete(path_input: Path):
        js_result = load_original(path_input)
        # 模拟装载与打包之间文件丢失（磁盘/人为损坏窗口）。
        (path_input / "instructions.jsonl").unlink()
        return js_result

    monkeypatch.setattr(export_training, "_load_instructions", _load_then_delete)
    path_out = tmp_path / "out-missing-frozen"
    with pytest.raises(export_training.ExportTrainingError) as exc_info:
        export_training.export_training_bundle(path_in, path_out, path_root)
    assert exc_info.value.n_exit_code == export_training.k_exit_invalid, \
        exc_info.value.n_exit_code
    assert "冻结清单缺少文件 instructions.jsonl" in str(exc_info.value), exc_info.value
    assert not path_out.exists(), list(path_out.rglob("*"))
