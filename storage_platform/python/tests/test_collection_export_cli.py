"""采集任务证据导出（collection export）纯文件测试。

覆盖 docs/collection-task-management-design.md §4.2/§7.2：
- 后端证据响应逐字节保存为 evidence.json，CSV 工作清单派生但不反写证据；
- episode 摘要按 canonical JSON 重算，计数必须与名单一致，observation 无截断；
- CSV 公式注入中和、512 条上限、输出目录/符号链接拒绝覆盖；
- checksums.sha256 与可选 manifest 的确定性内容。
"""

from __future__ import annotations

import csv
import hashlib
import io
import json
import os
from pathlib import Path
from types import SimpleNamespace

import pytest

from sp_admin import cli as admin_cli
from sp_admin import collection_export


def _canonical(js_value) -> bytes:
    return json.dumps(js_value, sort_keys=True, separators=(",", ":"),
                      ensure_ascii=False).encode("utf-8")


def _sha(by_data: bytes) -> str:
    return hashlib.sha256(by_data).hexdigest()


def _artifact(str_suffix: str = "1") -> dict:
    return {
        "package_id": f"pkg-{str_suffix}",
        "version": 2,
        "manifest_digest": "c" * 64,
        "path": f"episodes/{str_suffix}.json",
        "sha256": "d" * 64,
    }


def _episode(str_id: str, str_order: str = "order-a", str_status: str = "saved",
             b_delivered: bool = True, str_qualification: str = "qualified", **extra):
    js_episode = {
        "episode_id": str_id,
        "execution_order_id": str_order,
        "recording_status": str_status,
        "delivered": b_delivered,
        "qualification": str_qualification,
        "reason_codes": [],
        "artifact": _artifact(str_id) if b_delivered or str_status == "saved" else None,
        "collection_batch_id": "batch-1",
        "task_id": "pick_cup",
        "scene_id": "table_01",
        "instruction": "抓住杯子",
        "operator_id": "operator_001",
        "robot_id": "robot_007",
        "started_at": "2026-11-26T06:00:00Z",
        "source_group_id": "e" * 64,
        "observed_at": "2026-11-26T07:00:00Z",
        "observation_status": "verified",
    }
    js_episode.update(extra)
    return js_episode


def _counts(v_episodes: list[dict], n_target: int = 1) -> dict:
    n_saved = sum(row["recording_status"] == "saved" for row in v_episodes)
    n_not_saved = len(v_episodes) - n_saved
    n_delivered = sum(row["delivered"] for row in v_episodes)
    n_pending_delivery = sum(row["recording_status"] == "saved" and not row["delivered"]
                             for row in v_episodes)
    n_qualified = n_pending = n_rejected = n_excluded = 0
    for row in v_episodes:
        if not row["delivered"]:
            continue
        if row.get("observation_status") == "unavailable":
            n_pending += 1
        elif row["qualification"] == "qualified":
            n_qualified += 1
        elif row["qualification"] == "rejected":
            n_rejected += 1
        elif row["qualification"] == "excluded":
            n_excluded += 1
        else:
            n_pending += 1
    return {
        "target_count": n_target,
        "assigned_quota": 2,
        "registered_attempt_count": len(v_episodes),
        "saved_count": n_saved,
        "not_saved_count": n_not_saved,
        "delivered_count": n_delivered,
        "delivery_pending_count": n_pending_delivery,
        "qualified_count": n_qualified,
        "pending_count": n_pending,
        "rejected_count": n_rejected,
        "excluded_count": n_excluded,
        "shortfall": max(n_target - n_qualified, 0),
        "surplus": max(n_qualified - n_target, 0),
    }


def _response(v_episodes: list[dict], *, str_kind: str = "observation",
              n_target: int = 1, **overrides) -> dict:
    js_task_ref = {"collection_task_id": "collect-demo-20261126-001",
                   "revision": 1, "sha256": "a" * 64}
    js_root = {
        "schema_version": 1,
        "collection_task_ref": js_task_ref,
        "observed_at": "2026-11-26T08:00:00Z",
        "state_version": 7,
        "kind": str_kind,
        "episode_evidence_sha256": _sha(_canonical(v_episodes)),
        "counts": _counts(v_episodes, n_target),
        "episodes": v_episodes,
    }
    if str_kind == "closure":
        js_root["closure_id"] = "closure-20261126-001"
        js_root["closure_seq"] = 1
    js_root.update(overrides)
    return js_root


def _write_input(path_file: Path, js_root: dict, *, b_tight: bool = False) -> bytes:
    if b_tight:
        by_data = _canonical(js_root)
    else:
        by_data = (json.dumps(js_root, indent=4, ensure_ascii=False) + "\n").encode("utf-8")
    path_file.write_bytes(by_data)
    return by_data


def _run(path_input: Path, path_output: Path, *, b_manifest: bool = False,
         b_json: bool = False) -> int:
    args = SimpleNamespace(input=str(path_input), output=str(path_output),
                           manifest=b_manifest, json=b_json)
    return collection_export.cmd_collection_export(args)


def _read_checksums(path_dir: Path) -> dict[str, str]:
    map_out = {}
    for str_line in (path_dir / "checksums.sha256").read_text("utf-8").splitlines():
        str_sha, str_rel = str_line.split("  ", 1)
        map_out[str_rel] = str_sha
    return map_out


def test_export_exact_evidence_safe_csv_checksums_and_manifest(tmp_path, capsys):
    v_episodes = [
        _episode("episode-1", str_qualification="qualified"),
        _episode("episode-2", str_qualification="rejected"),
    ]
    js_root = _response(v_episodes, str_kind="closure", n_target=1)
    js_root["counts"]["rejected_count"] = 1
    js_root["episode_evidence_sha256"] = _sha(_canonical(v_episodes))
    path_input = tmp_path / "response.json"
    by_input = _write_input(path_input, js_root)
    path_out = tmp_path / "archive"

    capsys.readouterr()
    assert _run(path_input, path_out, b_manifest=True, b_json=True) == 0
    js_report = json.loads(capsys.readouterr().out.strip())
    assert js_report["valid"] is True
    assert js_report["kind"] == "closure"
    assert js_report["closure_id"] == "closure-20261126-001"
    assert js_report["episode_count"] == 2

    # 证据原字节保存；不因 CSV 或格式化重写。
    assert (path_out / "evidence.json").read_bytes() == by_input
    assert set(os.listdir(path_out)) == {
        "evidence.json", "worklist.csv", "manifest.json", "checksums.sha256"}

    with (path_out / "worklist.csv").open("r", encoding="utf-8", newline="") as h_in:
        v_rows = list(csv.reader(h_in))
    assert tuple(v_rows[0]) == collection_export.k_worklist_columns
    assert [row[0] for row in v_rows[1:]] == ["episode-1", "episode-2"]
    assert v_rows[1][3] == "true"
    assert v_rows[2][4] == "rejected"

    map_checks = _read_checksums(path_out)
    assert set(map_checks) == {"manifest.json", "worklist.csv", "evidence.json"}
    for str_name, str_sha in map_checks.items():
        assert _sha((path_out / str_name).read_bytes()) == str_sha
    assert list(map_checks) == sorted(map_checks)

    js_manifest = json.loads((path_out / "manifest.json").read_text("utf-8"))
    assert js_manifest["kind"] == "closure"
    assert js_manifest["truncated"] is False
    assert js_manifest["episode_evidence_sha256"] == _sha(_canonical(v_episodes))
    assert js_manifest["episode_evidence_sha256"] == js_root["episode_evidence_sha256"]
    assert js_manifest["episode_count"] == 2
    assert {entry["path"] for entry in js_manifest["files"]} == {
        "evidence.json", "worklist.csv"}
    assert {entry["path"] for entry in js_manifest["files"]} & {
        "manifest.json", "checksums.sha256"} == set()


def test_manifest_is_optional_and_checksums_cover_exact_two_files(tmp_path, capsys):
    js_root = _response([_episode("episode-1")])
    path_input = tmp_path / "response.json"
    _write_input(path_input, js_root)
    path_out = tmp_path / "archive"

    capsys.readouterr()
    assert _run(path_input, path_out, b_json=True) == 0
    assert json.loads(capsys.readouterr().out.strip())["valid"] is True
    assert set(os.listdir(path_out)) == {
        "evidence.json", "worklist.csv", "checksums.sha256"}
    assert set(_read_checksums(path_out)) == {"evidence.json", "worklist.csv"}


def test_canonical_digest_mismatch_and_count_mismatch_fail_without_output(tmp_path, capsys):
    v_episodes = [_episode("episode-1")]
    js_bad_digest = _response(v_episodes, episode_evidence_sha256="f" * 64)
    path_input = tmp_path / "bad-digest.json"
    _write_input(path_input, js_bad_digest)
    path_out = tmp_path / "out-digest"

    capsys.readouterr()
    assert _run(path_input, path_out, b_json=True) == 1
    js_report = json.loads(capsys.readouterr().out.strip())
    assert js_report["valid"] is False
    assert any(js["code"] == "DIGEST_MISMATCH" for js in js_report["issues"])
    assert not path_out.exists()

    js_bad_counts = _response(v_episodes)
    js_bad_counts["counts"]["registered_attempt_count"] = 2
    path_input = tmp_path / "bad-counts.json"
    _write_input(path_input, js_bad_counts)
    path_out = tmp_path / "out-counts"
    capsys.readouterr()
    assert _run(path_input, path_out, b_json=True) == 1
    js_report = json.loads(capsys.readouterr().out.strip())
    assert any(js["code"] == "INVALID_COUNTS" for js in js_report["issues"])
    assert not path_out.exists()


@pytest.mark.parametrize("str_flag,js_value", [
    ("truncated", True),
    ("next_cursor", "page-2"),
    ("has_more", True),
    ("observation_complete", False),
])
def test_observation_rejects_truncation_flags(tmp_path, capsys, str_flag, js_value):
    js_root = _response([_episode("episode-1")], **{str_flag: js_value})
    path_input = tmp_path / f"{str_flag}.json"
    _write_input(path_input, js_root)
    path_out = tmp_path / f"out-{str_flag}"

    capsys.readouterr()
    assert _run(path_input, path_out, b_json=True) == 1
    js_report = json.loads(capsys.readouterr().out.strip())
    assert any(js["code"] == "INCOMPLETE_INPUT" for js in js_report["issues"])
    assert not path_out.exists()


def test_closure_and_observation_kind_fields(tmp_path, capsys):
    v_episodes = [_episode("episode-1")]
    path_input = tmp_path / "closure-missing.json"
    js_root = _response(v_episodes, str_kind="closure")
    del js_root["closure_id"]
    _write_input(path_input, js_root)
    capsys.readouterr()
    assert _run(path_input, tmp_path / "out-a", b_json=True) == 1
    assert any(js["code"] == "INCOMPLETE_INPUT"
               for js in json.loads(capsys.readouterr().out.strip())["issues"])

    path_input = tmp_path / "obs-closure.json"
    js_root = _response(v_episodes, str_kind="observation", closure_id="nope")
    _write_input(path_input, js_root)
    capsys.readouterr()
    assert _run(path_input, tmp_path / "out-b", b_json=True) == 1
    assert any(js["code"] == "INVALID_EVIDENCE"
               for js in json.loads(capsys.readouterr().out.strip())["issues"])

    path_input = tmp_path / "closure-ok.json"
    js_root = _response(v_episodes, str_kind="closure")
    _write_input(path_input, js_root)
    path_out = tmp_path / "out-ok"
    capsys.readouterr()
    assert _run(path_input, path_out, b_manifest=True, b_json=True) == 0
    js_manifest = json.loads((path_out / "manifest.json").read_text("utf-8"))
    assert js_manifest["closure_id"] == "closure-20261126-001"


def test_episode_limit_duplicate_and_untruthful_delivery(tmp_path, capsys):
    v_many = [_episode(f"episode-{n_index:04d}", str_status="not_saved",
                       b_delivered=False, str_qualification="excluded",
                       artifact=None)
              for n_index in range(collection_export.k_max_episodes + 1)]
    js_root = _response(v_many, n_target=1)
    path_input = tmp_path / "too-many.json"
    _write_input(path_input, js_root)
    capsys.readouterr()
    assert _run(path_input, tmp_path / "out-many", b_json=True) == 1
    assert any(js["code"] == "EPISODE_LIMIT"
               for js in json.loads(capsys.readouterr().out.strip())["issues"])

    v_dup = [_episode("same"), _episode("same")]
    path_input = tmp_path / "dup.json"
    _write_input(path_input, _response(v_dup))
    capsys.readouterr()
    assert _run(path_input, tmp_path / "out-dup", b_json=True) == 1
    assert any(js["code"] == "INVALID_EVIDENCE"
               for js in json.loads(capsys.readouterr().out.strip())["issues"])

    v_not_saved = [_episode("unsaved", str_status="not_saved", b_delivered=True,
                            str_qualification="excluded")]
    path_input = tmp_path / "unsaved.json"
    _write_input(path_input, _response(v_not_saved))
    capsys.readouterr()
    assert _run(path_input, tmp_path / "out-unsaved", b_json=True) == 1
    assert any("未保存" in js["message"]
               for js in json.loads(capsys.readouterr().out.strip())["issues"])

    v_self_qualified = [_episode("no-delivery", b_delivered=False,
                                 str_qualification="qualified")]
    path_input = tmp_path / "self-qualified.json"
    _write_input(path_input, _response(v_self_qualified))
    capsys.readouterr()
    assert _run(path_input, tmp_path / "out-self", b_json=True) == 1
    assert any("不能由客户端造合格" in js["message"]
               for js in json.loads(capsys.readouterr().out.strip())["issues"])


def test_csv_formula_injection_is_neutralized(tmp_path, capsys):
    v_episodes = [
        _episode("=HYPERLINK(\"http://evil\")", str_order="+order",
                 instruction="@SUM(1,2)", reason_codes=["-1+1"],
                 artifact={**_artifact("formula"), "path": "=cmd|' /C calc'!A0"}),
    ]
    path_input = tmp_path / "formula.json"
    _write_input(path_input, _response(v_episodes))
    path_out = tmp_path / "formula-out"
    capsys.readouterr()
    assert _run(path_input, path_out, b_json=True) == 0

    with (path_out / "worklist.csv").open("r", encoding="utf-8", newline="") as h_in:
        row = list(csv.DictReader(h_in))[0]
    assert row["episode_id"].startswith("'=HYPERLINK")
    assert row["execution_order_id"].startswith("'+order")
    assert row["instruction"].startswith("'@SUM")
    assert row["reason_codes"].startswith("'-1+1")
    assert row["artifact_path"].startswith("'=cmd")


def test_output_exists_symlink_and_input_symlink_are_refused(tmp_path, capsys):
    js_root = _response([_episode("episode-1")])
    path_input = tmp_path / "response.json"
    _write_input(path_input, js_root)

    path_out = tmp_path / "existing"
    path_out.mkdir()
    (path_out / "sentinel.txt").write_text("keep", "utf-8")
    capsys.readouterr()
    assert _run(path_input, path_out, b_json=True) == 1
    assert any(js["code"] == "OUTPUT_EXISTS"
               for js in json.loads(capsys.readouterr().out.strip())["issues"])
    assert (path_out / "sentinel.txt").read_text("utf-8") == "keep"
    assert set(os.listdir(path_out)) == {"sentinel.txt"}

    path_target = tmp_path / "target"
    path_target.mkdir()
    path_link = tmp_path / "link-out"
    os.symlink(path_target, path_link)
    capsys.readouterr()
    assert _run(path_input, path_link, b_json=True) == 1
    assert any(js["code"] == "OUTPUT_EXISTS"
               for js in json.loads(capsys.readouterr().out.strip())["issues"])
    assert set(os.listdir(path_target)) == set()

    path_input_link = tmp_path / "input-link.json"
    os.symlink(path_input, path_input_link)
    path_out = tmp_path / "from-link"
    with pytest.raises(collection_export.CollectionExportError) as exc_info:
        _run(path_input_link, path_out)
    assert exc_info.value.n_exit_code == 2
    assert not path_out.exists()


def test_invalid_json_duplicate_keys_and_bad_state_version(tmp_path, capsys):
    path_input = tmp_path / "not-json.json"
    path_input.write_text("{not json", "utf-8")
    capsys.readouterr()
    assert _run(path_input, tmp_path / "out-json", b_json=True) == 1
    assert any(js["code"] == "INVALID_EVIDENCE"
               for js in json.loads(capsys.readouterr().out.strip())["issues"])

    path_input = tmp_path / "duplicate.json"
    path_input.write_text(
        '{"schema_version":1,"schema_version":1}', "utf-8")
    capsys.readouterr()
    assert _run(path_input, tmp_path / "out-dup-keys", b_json=True) == 1
    assert any(js["code"] == "INVALID_EVIDENCE"
               for js in json.loads(capsys.readouterr().out.strip())["issues"])

    js_root = _response([_episode("episode-1")], state_version=0)
    path_input = tmp_path / "bad-waterline.json"
    _write_input(path_input, js_root)
    capsys.readouterr()
    assert _run(path_input, tmp_path / "out-waterline", b_json=True) == 1
    assert any(js["code"] == "INCOMPLETE_INPUT"
               for js in json.loads(capsys.readouterr().out.strip())["issues"])


def test_canonical_json_matches_backend_closure_digest_shape():
    """引擎用 sha256Hex(canonicalJson(episodes)) 持久化 closure 摘要。

    canonicalJson 是 nlohmann ``dump(-1, ' ', false, strict)``：对象键升序、紧凑无空白、
    UTF-8 直接输出、布尔/null 为小写。本工具的 Python 实现必须逐字节同形，否则同一份
    证据会被误判为摘要不符。这里用固定字面量锁定跨语言细节。
    """

    v_episodes = [{"z": "中文", "a": 1, "m": ["x", True, None]}]
    str_expected = '[{"a":1,"m":["x",true,null],"z":"中文"}]'
    assert collection_export.canonical_json_text(v_episodes) == str_expected
    assert collection_export.canonical_json_sha256(v_episodes) == _sha(
        str_expected.encode("utf-8"))
    assert collection_export.canonical_json_text({"b": "line\nbreak", "a": 'q"uote'}) == \
        '{"a":"q\\"uote","b":"line\\nbreak"}'


def test_cli_parser_registers_collection_export():
    parser = admin_cli.build_parser()
    args = parser.parse_args([
        "collection", "export", "--input", "response.json", "--output", "archive",
        "--manifest", "--json"])
    assert args.fn == "cmd_collection_export"
    assert args.subcommand == "export"
    assert (args.input, args.output) == ("response.json", "archive")
    assert args.manifest is True and args.json is True
    assert admin_cli.resolve_handler(args.fn) is collection_export.cmd_collection_export


def test_cli_main_invokes_export_with_exact_exits(tmp_path, capsys):
    v_episodes = [_episode("episode-1")]
    js_root = _response(v_episodes, str_kind="closure")
    path_input = tmp_path / "response.json"
    by_input = _write_input(path_input, js_root, b_tight=True)
    path_out = tmp_path / "archive"

    capsys.readouterr()
    assert admin_cli.main([
        "collection", "export", "--input", str(path_input), "--output", str(path_out),
        "--manifest", "--json"]) == 0
    js_report = json.loads(capsys.readouterr().out.strip())
    assert js_report["valid"] is True
    assert js_report["kind"] == "closure"
    assert (path_out / "evidence.json").read_bytes() == by_input
    assert (path_out / "manifest.json").is_file()

    js_bad = _response(v_episodes, episode_evidence_sha256="f" * 64)
    path_bad = tmp_path / "bad.json"
    _write_input(path_bad, js_bad)
    path_bad_out = tmp_path / "bad-out"
    capsys.readouterr()
    assert admin_cli.main([
        "collection", "export", "--input", str(path_bad), "--output", str(path_bad_out),
        "--json"]) == 1
    assert json.loads(capsys.readouterr().out.strip())["valid"] is False
    assert not path_bad_out.exists()

    with pytest.raises(SystemExit) as exc_info:
        admin_cli.main(["collection", "export", "--input", str(path_input)])
    assert exc_info.value.code == 2


def test_yaml_shaped_input_is_not_accepted_as_evidence(tmp_path, capsys):
    path_input = tmp_path / "response.yaml"
    path_input.write_text(
        "schema_version: 1\ncollection_task_ref: {}\nepisodes: []\n", "utf-8")
    capsys.readouterr()
    assert _run(path_input, tmp_path / "out-yaml", b_json=True) == 1
    assert any(js["code"] == "INVALID_EVIDENCE"
               for js in json.loads(capsys.readouterr().out.strip())["issues"])
    assert not (tmp_path / "out-yaml").exists()
