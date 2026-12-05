"""nightly_drills 编排器的单元测试：fake 子进程，不启动真实集群、不依赖 storage-server。

覆盖：dry-run 只打印不执行、缺二进制/缺产物/非零退出/超时/RTO 超阈值/产物字段不达标
都必须非零（反向断言"失败不会被吞"），以及解析出的二进制经 SP_TEST_SERVER_BIN 传给子演练。
"""

from __future__ import annotations

import json
from pathlib import Path

import pytest


@pytest.fixture()
def drill(monkeypatch):
    monkeypatch.syspath_prepend(str(Path(__file__).resolve().parents[2] / "scripts"))
    import nightly_drills

    return nightly_drills


@pytest.fixture()
def fake_bin(tmp_path):
    path_bin = tmp_path / "storage-server"
    path_bin.write_text("#!/bin/sh\nexit 0\n", encoding="utf-8")
    path_bin.chmod(0o755)
    return path_bin


def chaos_ok() -> dict:
    return {"status": "passed", "seed": 1,
            "acknowledged": [{"blob_id": "blob-1", "sha256": "a" * 64}],
            "counters": {"write_attempts": 1, "acknowledged": 1, "verified": 3},
            "fault_counts": {"kill": 1},
            "requests": {"count": 20, "max_seconds": .1, "timeouts": 0},
            "final_nodes": {name: {"ready": True, "apply_halted": 0, "apply_lag": 0,
                                   "verified": 1, "summary_sha256": 'b' * 64}
                            for name in ('node-1', 'node-2', 'node-3')},
            "monitoring": {name: {"metrics_samples": 10, "apply_halted_max": 0,
                                  "apply_lag_max": 2, "not_ready_max_seconds": 3}
                           for name in ('node-1', 'node-2', 'node-3')}}


def failover_ok(n_rounds: int = 2, d_rto: float = 3.0, b_integrity: bool = True) -> dict:
    return {"bin": "storage-server", "nodes": ["node-1", "node-2", "node-3"],
            "baseline_blob": "blob-0",
            "rounds": [{"round": n_index, "killed": "node-1", "new_leader": "node-2",
                        "rto_election_s": d_rto / 2, "rto_write_s": d_rto,
                        "integrity_ok": b_integrity}
                       for n_index in range(n_rounds)]}


@pytest.mark.parametrize('field', ['final_nodes', 'monitoring', 'fault_counts', 'requests', 'counters'])
def test_chaos_requires_complete_evidence(drill, monkeypatch, tmp_path, env_ok, field):
    raw = chaos_ok()
    raw.pop(field)
    install_fake_run(drill, monkeypatch, {'cluster_chaos.py': {'json': raw}})
    assert drill.main(['--only', 'chaos', '--out', str(tmp_path / 'report.json'),
                       '--work-dir', str(tmp_path / 'work'), '--keep-work']) == 1


def test_chaos_rejects_mismatched_final_summary(drill, monkeypatch, tmp_path, env_ok):
    raw = chaos_ok()
    raw['final_nodes']['node-3']['summary_sha256'] = 'c' * 64
    install_fake_run(drill, monkeypatch, {'cluster_chaos.py': {'json': raw}})
    assert drill.main(['--only', 'chaos', '--out', str(tmp_path / 'report.json'),
                       '--work-dir', str(tmp_path / 'work'), '--keep-work']) == 1


def rotate_ok() -> dict:
    return {"scope": "single-host-loopback", "root": "/tmp/x", "old_ca_rejected": True,
            "objects": 3, "phases": ["initial", "same-ca", "double-ca"]}


def install_fake_run(module, monkeypatch, map_behavior: dict, v_calls: list | None = None):
    """替换 run_command：按脚本名返回预置结果，并按 --out 写出预置 JSON。"""

    def fake_run(v_argv, d_timeout, path_cwd, map_env):
        if v_calls is not None:
            v_calls.append({"argv": list(v_argv), "timeout": d_timeout, "env": dict(map_env)})
        str_script = Path(v_argv[1]).name
        js_behavior = map_behavior[str_script]
        if "raise" in js_behavior:
            raise js_behavior["raise"]
        path_out = None
        if "--out" in v_argv:
            path_out = Path(v_argv[v_argv.index("--out") + 1])
        if "json" in js_behavior and path_out is not None:
            path_out.parent.mkdir(parents=True, exist_ok=True)
            path_out.write_text(json.dumps(js_behavior["json"]), encoding="utf-8")
        return module.CommandResult(
            js_behavior.get("code", 0), js_behavior.get("stdout", ""),
            js_behavior.get("stderr", ""), js_behavior.get("elapsed", 0.01),
            js_behavior.get("timed_out", False))

    monkeypatch.setattr(module, "run_command", fake_run)


@pytest.fixture()
def env_ok(monkeypatch, fake_bin):
    import nightly_drills as module

    monkeypatch.setattr(module, "resolve_server_bin", lambda: (fake_bin, ""))
    monkeypatch.setattr(module, "resolve_openssl", lambda: "/usr/bin/openssl")
    return fake_bin


def test_dry_run_plans_commands_without_running(drill, monkeypatch, tmp_path, env_ok, capsys):
    v_calls: list = []
    monkeypatch.setattr(drill, "run_command",
                        lambda *v_args, **map_kwargs: pytest.fail("dry-run 不得启动子进程"))
    path_out = tmp_path / "plan.json"
    code = drill.main(["--dry-run", "--only", "chaos,failover-rto",
                       "--work-dir", str(tmp_path / "work"), "--out", str(path_out)])
    assert code == 0
    js_plan = json.loads(path_out.read_text(encoding="utf-8"))
    assert js_plan["dry_run"] is True
    assert js_plan["outcome"] == "planned"
    assert [js_step["name"] for js_step in js_plan["steps"]] == ["chaos", "failover-rto"]
    assert all(js_step["status"] == "planned" for js_step in js_plan["steps"])
    assert v_calls == []
    str_stdout = capsys.readouterr().out
    assert "cluster_chaos.py" in str_stdout and "failover_rto_drill.py" in str_stdout
    assert "dry-run：以上命令均未执行" in str_stdout


def test_direct_loopback_env_removes_all_proxy_variants(drill, monkeypatch):
    monkeypatch.setenv("http_proxy", "http://proxy.invalid:1")
    monkeypatch.setenv("HTTPS_PROXY", "http://proxy.invalid:2")
    monkeypatch.setenv("all_proxy", "socks5://proxy.invalid:3")
    monkeypatch.setenv("no_proxy", "127.*")
    js_env = drill.direct_loopback_env()
    assert all(str_name not in js_env for str_name in (
        "http_proxy", "https_proxy", "all_proxy",
        "HTTP_PROXY", "HTTPS_PROXY", "ALL_PROXY",
    ))
    assert js_env["NO_PROXY"] == "*"
    assert js_env["no_proxy"] == "*"


def test_dry_run_still_exits_zero_when_binary_missing(drill, monkeypatch, tmp_path):
    monkeypatch.setattr(drill, "resolve_server_bin", lambda: (None, "未找到 storage-server"))
    monkeypatch.setattr(drill, "resolve_openssl", lambda: "")
    monkeypatch.setattr(drill, "run_command",
                        lambda *v_args, **map_kwargs: pytest.fail("dry-run 不得启动子进程"))
    path_out = tmp_path / "plan.json"
    code = drill.main(["--dry-run", "--only", "rotate-certs",
                       "--work-dir", str(tmp_path / "work"), "--out", str(path_out)])
    assert code == 0
    js_plan = json.loads(path_out.read_text(encoding="utf-8"))
    assert js_plan["prerequisites"]["server_bin"] == ""
    assert js_plan["prerequisites"]["missing"]
    assert "storage-server" in js_plan["steps"][0]["failure"]
    assert "openssl" in js_plan["steps"][0]["failure"]


def test_list_prints_steps_and_exits_zero(drill, capsys):
    assert drill.main(["--list"]) == 0
    str_stdout = capsys.readouterr().out
    for str_name in ("chaos", "failover-rto", "rebuild", "rotate-certs"):
        assert str_name in str_stdout


def test_unknown_only_is_usage_error(drill, tmp_path):
    assert drill.main(["--dry-run", "--only", "chaos,nope",
                       "--work-dir", str(tmp_path)]) == drill.k_exit_usage


def test_missing_binary_fails_instead_of_skipping(drill, monkeypatch, tmp_path):
    monkeypatch.setattr(drill, "resolve_server_bin", lambda: (None, "未找到 storage-server"))
    monkeypatch.setattr(drill, "resolve_openssl", lambda: "/usr/bin/openssl")
    monkeypatch.setattr(drill, "run_command",
                        lambda *v_args, **map_kwargs: pytest.fail("缺二进制时不应启动进程"))
    path_out = tmp_path / "summary.json"
    code = drill.main(["--only", "chaos", "--out", str(path_out),
                       "--work-dir", str(tmp_path / "work")])
    assert code == drill.k_exit_fail
    js_summary = json.loads(path_out.read_text(encoding="utf-8"))
    js_step = js_summary["steps"][0]
    assert js_step["status"] == "failed"
    assert "缺前置条件" in js_step["failure"]
    assert "storage-server" in js_step["failure"]
    assert js_summary["counts"]["failed"] == 1
    assert js_summary["outcome"] == "failed"


def test_nonzero_step_exit_is_failure(drill, monkeypatch, tmp_path, env_ok):
    install_fake_run(drill, monkeypatch, {"cluster_chaos.py": {
        "code": 1, "stdout": "boom", "stderr": "演练内部错误"}})
    path_out = tmp_path / "summary.json"
    code = drill.main(["--only", "chaos", "--out", str(path_out),
                       "--work-dir", str(tmp_path / "work")])
    assert code == drill.k_exit_fail
    js_step = json.loads(path_out.read_text(encoding="utf-8"))["steps"][0]
    assert js_step["status"] == "failed"
    assert js_step["returncode"] == 1
    assert "非零退出" in js_step["failure"]
    assert "演练内部错误" in js_step["stderr_tail"]


def test_timeout_is_reported_and_nonzero(drill, monkeypatch, tmp_path, env_ok):
    install_fake_run(drill, monkeypatch, {"cluster_chaos.py": {
        "timed_out": True, "code": -9, "elapsed": 12.5}})
    path_out = tmp_path / "summary.json"
    code = drill.main(["--only", "chaos", "--step-timeout", "chaos=5",
                       "--out", str(path_out), "--work-dir", str(tmp_path / "work")])
    assert code == drill.k_exit_fail
    js_step = json.loads(path_out.read_text(encoding="utf-8"))["steps"][0]
    assert js_step["status"] == "timeout"
    assert js_step["timeout_seconds"] == 5
    assert "超时" in js_step["failure"]


def test_rto_over_threshold_fails_even_with_zero_exit(drill, monkeypatch, tmp_path, env_ok):
    install_fake_run(drill, monkeypatch, {
        "cluster_chaos.py": {"json": chaos_ok()},
        "failover_rto_drill.py": {"json": failover_ok(d_rto=1000.0)},
    })
    path_out = tmp_path / "summary.json"
    code = drill.main(["--only", "chaos,failover-rto", "--rto-threshold-s", "900",
                       "--out", str(path_out), "--work-dir", str(tmp_path / "work")])
    assert code == drill.k_exit_fail
    js_steps = {js_step["name"]: js_step
                for js_step in json.loads(path_out.read_text(encoding="utf-8"))["steps"]}
    assert js_steps["chaos"]["status"] == "passed"
    assert js_steps["failover-rto"]["status"] == "failed"
    assert "rto_threshold" in js_steps["failover-rto"]["failure"]


def test_rto_integrity_failure_fails(drill, monkeypatch, tmp_path, env_ok):
    install_fake_run(drill, monkeypatch, {
        "failover_rto_drill.py": {"json": failover_ok(b_integrity=False)}})
    path_out = tmp_path / "summary.json"
    code = drill.main(["--only", "failover-rto", "--out", str(path_out),
                       "--work-dir", str(tmp_path / "work")])
    assert code == drill.k_exit_fail
    js_step = json.loads(path_out.read_text(encoding="utf-8"))["steps"][0]
    assert "integrity" in js_step["failure"]


def test_fewer_rounds_than_requested_fails(drill, monkeypatch, tmp_path, env_ok):
    install_fake_run(drill, monkeypatch, {
        "failover_rto_drill.py": {"json": failover_ok(n_rounds=1)}})
    path_out = tmp_path / "summary.json"
    code = drill.main(["--only", "failover-rto", "--rto-rounds", "2", "--out", str(path_out),
                       "--work-dir", str(tmp_path / "work")])
    assert code == drill.k_exit_fail
    assert "rounds_expected" in json.loads(
        path_out.read_text(encoding="utf-8"))["steps"][0]["failure"]


def test_chaos_json_status_failed_fails(drill, monkeypatch, tmp_path, env_ok):
    inst = chaos_ok()
    inst["status"] = "failed"
    install_fake_run(drill, monkeypatch, {"cluster_chaos.py": {"json": inst}})
    path_out = tmp_path / "summary.json"
    code = drill.main(["--only", "chaos", "--out", str(path_out),
                       "--work-dir", str(tmp_path / "work")])
    assert code == drill.k_exit_fail
    assert "chaos_status" in json.loads(
        path_out.read_text(encoding="utf-8"))["steps"][0]["failure"]


def test_missing_artifact_is_failure(drill, monkeypatch, tmp_path, env_ok):
    install_fake_run(drill, monkeypatch, {"cluster_chaos.py": {"code": 0, "stdout": "ok"}})
    path_out = tmp_path / "summary.json"
    code = drill.main(["--only", "chaos", "--out", str(path_out),
                       "--work-dir", str(tmp_path / "work")])
    assert code == drill.k_exit_fail
    js_step = json.loads(path_out.read_text(encoding="utf-8"))["steps"][0]
    assert js_step["status"] == "failed"
    assert "缺少 JSON 产物" in js_step["failure"]


def test_rebuild_requires_all_pass_marker(drill, monkeypatch, tmp_path, env_ok):
    install_fake_run(drill, monkeypatch, {"rebuild_empty_node_drill.py": {
        "code": 0, "stdout": "=== 汇总 ===\nsnapshot: FAIL ['x']"}})
    path_out = tmp_path / "summary.json"
    code = drill.main(["--only", "rebuild", "--out", str(path_out),
                       "--work-dir", str(tmp_path / "work")])
    assert code == drill.k_exit_fail
    assert "all_pass" in json.loads(
        path_out.read_text(encoding="utf-8"))["steps"][0]["failure"]


def test_rotate_requires_old_ca_rejected(drill, monkeypatch, tmp_path, env_ok):
    js_rotate = rotate_ok()
    js_rotate["old_ca_rejected"] = False
    install_fake_run(drill, monkeypatch, {"rotate_node_certificates_drill.py":
                                          {"json": js_rotate}})
    path_out = tmp_path / "summary.json"
    code = drill.main(["--only", "rotate-certs", "--out", str(path_out),
                       "--work-dir", str(tmp_path / "work")])
    assert code == drill.k_exit_fail
    assert "old_ca_rejected" in json.loads(
        path_out.read_text(encoding="utf-8"))["steps"][0]["failure"]


@pytest.mark.parametrize("inherited_binary", [None, "/unvalidated/inherited/storage-server"])
def test_all_steps_pass_is_zero_and_exports_resolved_binary(
        drill, monkeypatch, tmp_path, env_ok, inherited_binary):
    if inherited_binary is None:
        monkeypatch.delenv("SP_TEST_SERVER_BIN", raising=False)
    else:
        monkeypatch.setenv("SP_TEST_SERVER_BIN", inherited_binary)
    v_calls: list = []
    install_fake_run(drill, monkeypatch, {
        "cluster_chaos.py": {"json": chaos_ok()},
        "failover_rto_drill.py": {"json": failover_ok()},
        "rebuild_empty_node_drill.py": {"code": 0, "stdout": "...\nALL PASS\n"},
        "rotate_node_certificates_drill.py": {"json": rotate_ok()},
    }, v_calls)
    path_out = tmp_path / "summary.json"
    code = drill.main(["--out", str(path_out), "--work-dir", str(tmp_path / "work")])
    assert code == drill.k_exit_pass
    js_summary = json.loads(path_out.read_text(encoding="utf-8"))
    assert js_summary["outcome"] == "passed"
    assert js_summary["counts"]["passed"] == 4
    assert len(v_calls) == 4
    # 解析出的二进制要显式传给子演练，避免某一步回退到 build/ 的非 RPC 构建。
    assert all(v_call["env"]["SP_TEST_SERVER_BIN"] == str(env_ok) for v_call in v_calls)
    assert [v_call["timeout"] for v_call in v_calls] == [2400.0, 1800.0, 2700.0, 1200.0]
