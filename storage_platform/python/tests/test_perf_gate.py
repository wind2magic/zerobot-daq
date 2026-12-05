"""perf_gate 门禁的单元测试：只喂 JSON 结果与 fake 子进程，不跑真实压测。

覆盖：--record-only 写/合并基线、--gate 缺基线必须明确失败、相对容差与绝对阈值的
通过/失败、指标消失不得当作没退化、显式选中但缺前置条件必须 exit 2、以及
record-only 的压测进程失败不得被吞。
"""

from __future__ import annotations

import json
from pathlib import Path
from types import SimpleNamespace

import pytest


@pytest.fixture()
def perf(monkeypatch):
    monkeypatch.syspath_prepend(str(Path(__file__).resolve().parents[2] / "scripts"))
    import perf_gate

    return perf_gate


def write_result_p99(p99: float = 100.0, d_ops: float = 10.0, n_failed: int = 0,
                     b_apply_lag: bool = True, n_concurrency: int = 2) -> dict:
    """构造 bench_write_path 风格的 JSON（字段与 scripts/bench_write_path.py 一致）。"""
    js_result = {
        "binary": "storage-server", "root": "/tmp/sp-bench", "duration_sec": 60.0,
        "levels": [{"concurrency": 1 + 3 * n_index, "ok": 100, "failed": n_failed,
                    "ops_per_sec": d_ops, "p50_ms": p99 / 2, "p99_ms": p99,
                    "p999_ms": p99 * 1.5, "apply_lag": 0.1, "failure_status": {},
                    "read_probe": None}
                   for n_index in range(n_concurrency)],
        "leader": "node-1",
    }
    if b_apply_lag:
        js_result["apply_lag"] = {"max": 0.5, "last": 0.2}
    return js_result


def write_json(path_file: Path, js_data: dict) -> Path:
    path_file.write_text(json.dumps(js_data), encoding="utf-8")
    return path_file


def baseline_of(perf, js_result: dict, str_probe: str = "write-path") -> dict:
    """用被测模块自己的提取函数生成基线，保证指标键与门禁比较完全一致。"""
    map_metrics, map_params = perf.K_PROBES[str_probe].extract(js_result)
    return {"tool": "perf_gate", "schema": 1, "created_at": "2026-01-01T00:00:00+00:00",
            "environment": {}, "probes": {str_probe: {
                "recorded_at": "2026-01-01T00:00:00+00:00", "source": "--result",
                "result_path": "baseline.json", "argv": [], "params": map_params,
                "metrics": map_metrics, "acceptance": {"status": "accepted",
                    "runs": ["a" * 64, "b" * 64, "c" * 64]}}}}


def test_failure_rates_use_attempts_not_absolute_counts(perf):
    raw = write_result_p99(n_failed=10, n_concurrency=1)
    first, _ = perf.metrics_write_path(raw)
    raw['levels'][0]['ok'] = 200
    raw['levels'][0]['failed'] = 20
    second, _ = perf.metrics_write_path(raw)
    assert first['failure_rate'] == second['failure_rate'] == 10 / 110
    assert perf.direction_for('failed_total') == 'info'
    assert perf.direction_for('level_c1_failed') == 'info'
    assert perf.direction_for('level_c1_failure_rate') == 'lower'


def test_retry_after_alone_does_not_qualify_backpressure(perf):
    raw = write_result_p99(n_failed=5, n_concurrency=1)
    raw['levels'][0]['failure_classes'] = {'backpressure_candidate': 5}
    metrics, _ = perf.metrics_write_path(raw)
    assert metrics['hard_failure_rate'] == 5 / 105
    raw['backpressure_qualification'] = {'queue_bounded': True,
        'client_backoff_verified': True, 'reviewed_by': 'operator', 'evidence': ['queue.json']}
    metrics, _ = perf.metrics_write_path(raw)
    assert metrics['hard_failure_rate'] == 0
    raw['levels'][0]['failure_classes'] = {'backpressure_candidate': 4, 'database_unavailable': 1}
    metrics, _ = perf.metrics_write_path(raw)
    assert metrics['hard_failure_rate'] == 1 / 105


def test_recorded_candidate_cannot_pass_as_accepted_baseline(perf, tmp_path):
    source = write_json(tmp_path / 'source.json', write_result_p99())
    baseline = tmp_path / 'baseline.json'
    assert perf.main(['--record-only', '--baseline', str(baseline),
                      '--result', f'write-path={source}']) == 0
    report = tmp_path / 'report.json'
    assert perf.main(['--gate', '--baseline', str(baseline),
                      '--result', f'write-path={source}', '--report', str(report)]) == 1
    names = {item.get('metric') for item in json.loads(report.read_text())['violations']}
    assert {'baseline_acceptance', 'independent_result'} <= names
    assert json.loads(report.read_text())['probes'][0]['status'] == 'violated'


def test_hard_failures_cannot_be_accepted_by_matching_bad_baseline(perf, tmp_path):
    raw = write_result_p99(n_failed=1)
    baseline = write_json(tmp_path / 'baseline.json', baseline_of(perf, raw))
    source = write_json(tmp_path / 'source.json', raw)
    assert perf.main(['--gate', '--baseline', str(baseline),
                      '--result', f'write-path={source}']) == 1


def test_same_run_cannot_bypass_identity_by_changing_result_metadata(perf, tmp_path):
    raw = write_result_p99()
    raw['run_id'] = '1' * 32
    base = baseline_of(perf, raw)
    probe = base['probes']['write-path']
    probe['result_run_id'] = raw['run_id']
    probe['acceptance']['run_ids'] = ['1' * 32, '2' * 32, '3' * 32]
    path_baseline = write_json(tmp_path / 'baseline.json', base)
    raw['extra_review_note'] = 'metadata changed, same physical run'
    source = write_json(tmp_path / 'current.json', raw)
    report = tmp_path / 'report.json'
    assert perf.main(['--gate', '--baseline', str(path_baseline), '--result',
                      f'write-path={source}', '--report', str(report)]) == 1
    assert any(item.get('metric') == 'independent_result' for item in json.loads(report.read_text())['violations'])


def test_benchmark_retains_retry_and_error_detail(monkeypatch):
    monkeypatch.syspath_prepend(str(Path(__file__).resolve().parents[2] / 'scripts'))
    import bench_write_path as bench
    response = SimpleNamespace(status=503, getheader=lambda key: {
        'X-Request-ID': 'request-7', 'Retry-After': '2'}.get(key))
    records = []
    bench.capture_response(records, response, b'{"error":{"code":"service_unavailable","detail":"queue-full"}}', 'POST /v1/uploads')
    assert records[0]['detail'] == 'queue-full'
    assert records[0]['request_id'] == 'request-7'
    assert bench.failure_class(503, records[0]['code'], records[0]['retry_after']) == 'backpressure_candidate'
    assert bench.failure_class(503, 'service_unavailable', None) == 'service_unavailable_unqualified'
    assert bench.failure_class(503, 'database_unavailable', '2') == 'database_unavailable'


def test_benchmark_interrupt_joins_writers_before_evidence_closes(monkeypatch):
    import io
    import threading

    monkeypatch.syspath_prepend(str(Path(__file__).resolve().parents[2] / 'scripts'))
    import bench_write_path as bench

    entered = threading.Event()
    release = threading.Event()
    connections = []

    class Connection:
        closed = False

        def __init__(self, *args, **kwargs):
            connections.append(self)

        def close(self):
            self.closed = True

    def write(conn, token, data, sha, seq, responses):
        entered.set()
        assert release.wait(2)
        responses.append({'status': 201})
        return True, 201, ''

    def interrupt(duration):
        assert entered.wait(2)
        release.set()
        raise KeyboardInterrupt()

    monkeypatch.setattr(bench.http.client, 'HTTPConnection', Connection)
    monkeypatch.setattr(bench, 'do_write', write)
    monkeypatch.setattr(bench.time, 'sleep', interrupt)
    output = io.StringIO()
    with pytest.raises(KeyboardInterrupt):
        bench.run_level('http://localhost:1234', 'token', 1, 60, b'', '', [], [],
                        1000, evidence_file=output)
    assert connections and all(conn.closed for conn in connections)
    assert json.loads(output.getvalue().splitlines()[0])['status'] == 201


def test_record_only_from_result_writes_baseline(perf, tmp_path):
    path_result = write_json(tmp_path / "bench.json", write_result_p99(p99=120.0))
    path_baseline = tmp_path / "baseline.json"
    code = perf.main(["--record-only", "--baseline", str(path_baseline),
                      "--result", f"write-path={path_result}"])
    assert code == perf.k_exit_pass
    js_baseline = json.loads(path_baseline.read_text(encoding="utf-8"))
    assert js_baseline["tool"] == "perf_gate"
    js_probe = js_baseline["probes"]["write-path"]
    assert js_probe["metrics"]["max_p99_ms"] == 120.0
    assert js_probe["metrics"]["min_ops_per_sec"] == 10.0
    assert "level_c1_p99_ms" in js_probe["metrics"]


def test_record_only_merges_existing_baseline(perf, tmp_path):
    path_baseline = tmp_path / "baseline.json"
    js_seed = baseline_of(perf, write_result_p99(p99=100.0), "write-path")
    js_seed["probes"]["read-share"] = {"recorded_at": "x", "metrics": {"requests": 10.0},
                                       "params": {}, "source": "x", "result_path": "x",
                                       "argv": []}
    write_json(path_baseline, js_seed)
    path_result = write_json(tmp_path / "bench2.json", write_result_p99(p99=130.0))
    code = perf.main(["--record-only", "--baseline", str(path_baseline),
                      "--result", f"write-path={path_result}"])
    assert code == perf.k_exit_pass
    js_baseline = json.loads(path_baseline.read_text(encoding="utf-8"))
    assert js_baseline["probes"]["write-path"]["metrics"]["max_p99_ms"] == 130.0
    # 未参与本次记录的 probe 必须保留：整份基线被覆盖会悄悄丢掉其它门禁项。
    assert "read-share" in js_baseline["probes"]


def test_gate_without_baseline_fails_explicitly(perf, tmp_path):
    path_report = tmp_path / "report.json"
    code = perf.main(["--gate", "--baseline", str(tmp_path / "missing.json"),
                      "--result", f"write-path={write_json(tmp_path / 'b.json', write_result_p99())}",
                      "--report", str(path_report)])
    assert code == perf.k_exit_usage
    js_report = json.loads(path_report.read_text(encoding="utf-8"))
    assert js_report["outcome"] == "no_baseline"
    assert "缺基线" in js_report["skip_reason"]


def test_gate_detects_regression(perf, tmp_path):
    path_baseline = write_json(tmp_path / "baseline.json",
                               baseline_of(perf, write_result_p99(p99=100.0)))
    path_current = write_json(tmp_path / "current.json", write_result_p99(p99=200.0))
    path_report = tmp_path / "report.json"
    code = perf.main(["--gate", "--baseline", str(path_baseline),
                      "--result", f"write-path={path_current}",
                      "--report", str(path_report)])
    assert code == perf.k_exit_fail
    js_report = json.loads(path_report.read_text(encoding="utf-8"))
    assert js_report["outcome"] == "failed"
    v_metrics = [js_entry["metric"] for js_entry in js_report["violations"]]
    assert "max_p99_ms" in v_metrics
    assert "level_c1_p99_ms" in v_metrics


def test_gate_passes_within_tolerance(perf, tmp_path):
    path_baseline = write_json(tmp_path / "baseline.json",
                               baseline_of(perf, write_result_p99(p99=100.0)))
    # 容差 0.25 → 上限 125ms；124ms 必须通过，且吞吐不变。
    path_current = write_json(tmp_path / "current.json", write_result_p99(p99=124.0))
    path_report = tmp_path / "report.json"
    code = perf.main(["--gate", "--baseline", str(path_baseline),
                      "--result", f"write-path={path_current}",
                      "--report", str(path_report)])
    assert code == perf.k_exit_pass
    assert json.loads(path_report.read_text(encoding="utf-8"))["outcome"] == "passed"


def test_gate_detects_throughput_regression(perf, tmp_path):
    path_baseline = write_json(tmp_path / "baseline.json",
                               baseline_of(perf, write_result_p99(d_ops=10.0)))
    path_current = write_json(tmp_path / "current.json", write_result_p99(d_ops=5.0))
    code = perf.main(["--gate", "--baseline", str(path_baseline),
                      "--result", f"write-path={path_current}"])
    assert code == perf.k_exit_fail


def test_gate_fails_when_metric_disappears(perf, tmp_path):
    path_baseline = write_json(tmp_path / "baseline.json",
                               baseline_of(perf, write_result_p99(b_apply_lag=True)))
    path_current = write_json(tmp_path / "current.json", write_result_p99(b_apply_lag=False))
    path_report = tmp_path / "report.json"
    code = perf.main(["--gate", "--baseline", str(path_baseline),
                      "--result", f"write-path={path_current}", "--report", str(path_report)])
    assert code == perf.k_exit_fail
    v_missing = [js_entry for js_entry in json.loads(
        path_report.read_text(encoding="utf-8"))["violations"]
        if js_entry["metric"] == "apply_lag_max"]
    assert v_missing and "缺少" in v_missing[0]["reason"]


def test_absolute_threshold_violation_fails(perf, tmp_path):
    path_baseline = write_json(tmp_path / "baseline.json",
                               baseline_of(perf, write_result_p99(p99=100.0)))
    path_current = write_json(tmp_path / "current.json", write_result_p99(p99=100.0))
    path_thresholds = write_json(tmp_path / "thresholds.json",
                                 {"write-path": {"max_p99_ms": {"max": 50}}})
    path_report = tmp_path / "report.json"
    code = perf.main(["--gate", "--baseline", str(path_baseline),
                      "--result", f"write-path={path_current}",
                      "--thresholds", str(path_thresholds), "--report", str(path_report)])
    assert code == perf.k_exit_fail
    assert any(js_entry["metric"] == "threshold:max_p99_ms"
               for js_entry in json.loads(path_report.read_text(encoding="utf-8"))["violations"])


def test_unknown_threshold_metric_is_config_error(perf, tmp_path):
    path_baseline = write_json(tmp_path / "baseline.json",
                               baseline_of(perf, write_result_p99()))
    path_current = write_json(tmp_path / "current.json", write_result_p99())
    path_thresholds = write_json(tmp_path / "thresholds.json",
                                 {"write-path": {"max_p99_msec": {"max": 50}}})
    assert perf.main(["--gate", "--baseline", str(path_baseline),
                      "--result", f"write-path={path_current}",
                      "--thresholds", str(path_thresholds)]) == perf.k_exit_usage


def test_explicit_probe_without_endpoint_is_exit_2(perf, tmp_path):
    path_baseline = tmp_path / "baseline.json"
    code = perf.main(["--record-only", "--baseline", str(path_baseline),
                      "--probe", "http-concurrency"])
    assert code == perf.k_exit_usage
    assert not path_baseline.exists()


def test_no_available_probe_is_exit_2(perf, monkeypatch, tmp_path):
    monkeypatch.setattr(perf, "resolve_server_bin", lambda: (None, "缺 storage-server"))
    code = perf.main(["--record-only", "--baseline", str(tmp_path / "baseline.json")])
    assert code == perf.k_exit_usage


def test_record_only_probe_failure_is_not_swallowed(perf, monkeypatch, tmp_path):
    monkeypatch.setattr(perf, "resolve_server_bin", lambda: (tmp_path / "bin", ""))

    def fake_run(v_argv, d_timeout, path_cwd, map_env):
        return SimpleNamespace(n_code=2, str_stdout="", str_stderr="FAIL 三节点未全部就绪",
                               d_elapsed=0.1, b_timed_out=False)

    monkeypatch.setattr(perf, "run_command", fake_run)
    path_baseline = tmp_path / "baseline.json"
    path_report = tmp_path / "report.json"
    code = perf.main(["--record-only", "--baseline", str(path_baseline),
                      "--probe", "write-path", "--report", str(path_report)])
    assert code == perf.k_exit_fail
    assert not path_baseline.exists()
    js_report = json.loads(path_report.read_text(encoding="utf-8"))
    assert js_report["probes"][0]["status"] == "failed"
    assert "非零退出 2" in js_report["probes"][0]["failure"]


def test_record_only_executes_probe_and_reads_output(perf, monkeypatch, tmp_path):
    monkeypatch.setattr(perf, "resolve_server_bin", lambda: (tmp_path / "bin", ""))

    def fake_run(v_argv, d_timeout, path_cwd, map_env):
        path_out = Path(v_argv[v_argv.index("--out") + 1])
        path_out.write_text(json.dumps(write_result_p99(p99=55.0)), encoding="utf-8")
        return SimpleNamespace(n_code=0, str_stdout="ok", str_stderr="",
                               d_elapsed=0.5, b_timed_out=False)

    monkeypatch.setattr(perf, "run_command", fake_run)
    path_baseline = tmp_path / "baseline.json"
    code = perf.main(["--record-only", "--baseline", str(path_baseline),
                      "--probe", "write-path", "--duration", "5"])
    assert code == perf.k_exit_pass
    js_baseline = json.loads(path_baseline.read_text(encoding="utf-8"))
    assert js_baseline["probes"]["write-path"]["source"] == "executed"
    assert js_baseline["probes"]["write-path"]["metrics"]["max_p99_ms"] == 55.0


def test_executed_probe_uses_direct_loopback_environment(perf, monkeypatch, tmp_path):
    monkeypatch.setenv("HTTP_PROXY", "http://proxy.invalid:3128")
    monkeypatch.setenv("no_proxy", "127.*")
    monkeypatch.setattr(perf, "resolve_server_bin", lambda: (tmp_path / "bin", ""))
    v_seen_env = []

    def fake_run(v_argv, d_timeout, path_cwd, map_env):
        v_seen_env.append(dict(map_env))
        path_out = Path(v_argv[v_argv.index("--out") + 1])
        path_out.write_text(json.dumps(write_result_p99()), encoding="utf-8")
        return SimpleNamespace(n_code=0, str_stdout="ok", str_stderr="",
                               d_elapsed=0.1, b_timed_out=False)

    monkeypatch.setattr(perf, "run_command", fake_run)
    code = perf.main(["--record-only", "--baseline", str(tmp_path / "baseline.json"),
                      "--probe", "write-path", "--duration", "1"])
    assert code == perf.k_exit_pass
    assert v_seen_env
    assert "HTTP_PROXY" not in v_seen_env[0]
    assert v_seen_env[0]["NO_PROXY"] == "*"
    assert v_seen_env[0]["no_proxy"] == "*"


def test_read_share_records_info_metrics_without_gating(perf, tmp_path):
    js_result = {"requests": 100, "reads": 70, "read_ratio": 0.7, "by_route": {},
                 "lease_read_review_triggered": True}
    path_result = write_json(tmp_path / "read_share.json", js_result)
    path_baseline = tmp_path / "baseline.json"
    assert perf.main(["--record-only", "--baseline", str(path_baseline),
                      "--result", f"read-share={path_result}"]) == perf.k_exit_pass
    map_metrics, _ = perf.K_PROBES["read-share"].extract(js_result)
    assert map_metrics["read_ratio"] == 0.7
    assert perf.direction_for("read_ratio") == "info"

    # read_ratio 是工作负载属性（只记录），0.7→0.95 不构成回归；requests 仍受门禁。
    js_current = dict(js_result, read_ratio=0.95)
    path_current = write_json(tmp_path / "read_share2.json", js_current)
    path_report = tmp_path / "report.json"
    code = perf.main(["--gate", "--baseline", str(path_baseline),
                      "--result", f"read-share={path_current}", "--report", str(path_report)])
    assert code == perf.k_exit_pass
    js_report = json.loads(path_report.read_text(encoding="utf-8"))
    v_ratio = [js_entry for js_entry in js_report["probes"][0]["entries"]
               if js_entry["metric"] == "read_ratio"]
    assert v_ratio and v_ratio[0]["gated"] is False


def test_write_path_metrics_contract_rejects_incomplete_result(perf):
    with pytest.raises(ValueError):
        perf.metrics_write_path({})
    with pytest.raises(ValueError):
        perf.metrics_write_path({"levels": [{"concurrency": 1, "p99_ms": None,
                                             "p50_ms": 1.0, "ops_per_sec": 1.0,
                                             "failed": 0}]})


@pytest.mark.parametrize('key,value', [('ok', 1.5), ('failed', .5), ('concurrency', 0), ('concurrency', 1.5)])
def test_write_path_rejects_inconsistent_counts_and_levels(perf, key, value):
    raw = write_result_p99(n_concurrency=1)
    raw['levels'][0][key] = value
    with pytest.raises(ValueError):
        perf.metrics_write_path(raw)


def test_write_path_rejects_duplicate_concurrency(perf):
    raw = write_result_p99()
    raw['levels'][1]['concurrency'] = raw['levels'][0]['concurrency']
    with pytest.raises(ValueError):
        perf.metrics_write_path(raw)


def test_dry_run_writes_nothing_and_runs_nothing(perf, monkeypatch, tmp_path):
    monkeypatch.setattr(perf, "run_command",
                        lambda *v_args, **map_kwargs: pytest.fail("dry-run 不得启动压测"))
    path_baseline = tmp_path / "baseline.json"
    code = perf.main(["--dry-run", "--record-only", "--baseline", str(path_baseline),
                      "--work-dir", str(tmp_path / "work")])
    assert code == perf.k_exit_pass
    assert not path_baseline.exists()


def test_mixed_payload_run_rotates_sizes_and_records_each_class(monkeypatch):
    import hashlib
    import io
    import threading
    monkeypatch.syspath_prepend(str(Path(__file__).resolve().parents[2] / 'scripts'))
    import bench_write_path as bench
    entered = threading.Event()
    release = threading.Event()
    observed = []

    class Connection:
        def __init__(self, *args, **kwargs):
            pass

        def close(self):
            pass

    def write(conn, token, data, sha, seq, responses):
        assert hashlib.sha256(data).hexdigest() == sha
        observed.append((len(data), sha))
        responses.append({'status': 200})
        if len(observed) >= 6:
            entered.set()
            assert release.wait(2)
        return True, 200, ''

    def finish(duration):
        assert entered.wait(2)
        release.set()

    monkeypatch.setattr(bench.http.client, 'HTTPConnection', Connection)
    monkeypatch.setattr(bench, 'do_write', write)
    monkeypatch.setattr(bench.time, 'sleep', finish)
    output = io.StringIO()
    diagnostics = {}
    ok, failed, _ = bench.run_level('http://unused', 'token', 1, 60, b'', '', [], [],
        1000, output, diagnostics, [17, 1024, 4096])
    assert [size for size, _ in observed[:6]] == [17, 1024, 4096, 17, 1024, 4096]
    assert len({sha for _, sha in observed}) == len(observed), 'each operation needs unique content'
    assert ok >= 6 and failed == 0
    assert set(diagnostics['payloads']) == {'17', '1024', '4096'}
    assert all(sample['ok'] >= 2 and sample['failed'] == 0 for sample in diagnostics['payloads'].values())
    assert {json.loads(line)['payload_bytes'] for line in output.getvalue().splitlines()} == {17, 1024, 4096}


def test_mixed_workload_does_not_match_default_accepted_baseline(perf, tmp_path):
    baseline = write_result_p99(n_concurrency=1)
    path_baseline = write_json(tmp_path / 'baseline.json', baseline_of(perf, baseline))
    current = write_result_p99(n_concurrency=1)
    current['environment'] = {'mixed_workload': {'payload_bytes': [1024, 1048576, 4194304], 'read_probe_threads': 4}}
    current['levels'][0]['read_probe'] = {'baseline_ok': 10, 'baseline_fail': 0,
                                        'under_load_ok': 100, 'under_load_fail': 0}
    path_current = write_json(tmp_path / 'mixed.json', current)
    path_report = tmp_path / 'report.json'
    assert perf.main(['--gate', '--baseline', str(path_baseline), '--result',
        f'write-path={path_current}', '--report', str(path_report)]) == perf.k_exit_fail
    assert 'workload:workload' in path_report.read_text()


@pytest.mark.parametrize('status,body_kind,expected_ok', [
    (206, 'correct', 1), (206, 'corrupt', 0),
    (206, 'short', 0), (200, 'correct', 0),
    (503, 'unavailable', 0), (0, 'transport', 0),
])
def test_read_probe_checks_exact_content(monkeypatch, status, body_kind, expected_ok):
    import hashlib
    import io
    import threading
    monkeypatch.syspath_prepend(str(Path(__file__).resolve().parents[2] / 'scripts'))
    import bench_write_path as bench
    stop = threading.Event()
    expected = hashlib.sha256(b'read-probe').digest() * 32
    body = {'correct': expected, 'corrupt': b'x' * 1024, 'short': expected[:-1],
            'unavailable': b'{"error":{"code":"database_unavailable","detail":"read unavailable"}}',
            'transport': b''}[body_kind]
    evidence = io.StringIO()

    class Connection:
        def __init__(self, *args, **kwargs):
            pass

        def request(self, method, url, headers):
            assert method == 'GET' and url == '/v1/blobs/probe'
            assert headers['Range'] == 'bytes=0-1023'

        def getresponse(self):
            if body_kind == 'transport':
                stop.set()
                raise BrokenPipeError('connection lost')
            def read():
                stop.set()
                return body
            return SimpleNamespace(status=status, read=read, getheader=lambda name: {
                'X-Request-ID': 'read-request', 'Retry-After': '1'}.get(name))

        def close(self):
            pass

    monkeypatch.setattr(bench.http.client, 'HTTPConnection', Connection)
    samples, ok, failed, threads = bench.probe_readers('http://unused', 'probe', 1, stop, evidence)
    bench.stop_probe_readers(stop, threads)
    assert ok == [expected_ok] and failed == [1 - expected_ok]
    assert len(samples) == expected_ok
    records = [json.loads(line) for line in evidence.getvalue().splitlines()]
    assert len(records) == 1 - expected_ok
    if records:
        assert records[0]['route'] == 'GET /v1/blobs/{id}'
        assert records[0]['status'] == status
        assert records[0]['read_elapsed_ms'] >= 0
        if status == 206:
            assert records[0]['code'] == 'read_integrity_mismatch'
            assert records[0]['actual_bytes'] == len(body)
        elif status == 503:
            assert records[0]['code'] == 'database_unavailable'
            assert records[0]['detail'] == 'read unavailable'
            assert records[0]['request_id'] == 'read-request'
            assert records[0]['retry_after'] == '1'
        elif status == 0:
            assert records[0]['code'] == 'BrokenPipeError'


@pytest.mark.parametrize('field,value,expected_ok', [
    ('sha256', 'expected', True), ('sha256', 'wrong', False),
    ('size', 4, False), ('blob_id', '', False),
])
def test_benchmark_verifies_upload_acknowledgement(monkeypatch, field, value, expected_ok):
    monkeypatch.syspath_prepend(str(Path(__file__).resolve().parents[2] / 'scripts'))
    import bench_write_path as bench
    complete = {'blob_id': 'blob', 'size': 3, 'sha256': 'expected'}
    complete[field] = value
    responses = iter([(201, {'upload_id': 'upload'}), (200, {}), (200, complete)])

    class Connection:
        def request(self, *args, **kwargs):
            pass

        def getresponse(self):
            status, body = next(responses)
            return SimpleNamespace(status=status, read=lambda: json.dumps(body).encode(),
                                   getheader=lambda name: None)

    evidence = []
    ok, status, code = bench.do_write(Connection(), 'token', b'abc', 'expected', 1, evidence)
    assert ok is expected_ok and status == 200
    assert code == ('' if expected_ok else 'invalid_acknowledgement')
    if not expected_ok:
        assert evidence[-1]['code'] == code


def test_read_probe_failures_cannot_be_accepted_by_matching_baseline(perf, tmp_path):
    raw = write_result_p99(n_concurrency=1)
    raw['levels'][0]['read_probe'] = {'baseline_ok': 10, 'baseline_fail': 0,
                                    'under_load_ok': 99, 'under_load_fail': 1}
    baseline = write_json(tmp_path / 'baseline.json', baseline_of(perf, raw))
    current = write_json(tmp_path / 'current.json', raw)
    report = tmp_path / 'report.json'
    assert perf.main(['--gate', '--baseline', str(baseline), '--result',
                     f'write-path={current}', '--report', str(report)]) == 1
    assert any(item.get('metric') == 'read_failure_rate'
               for item in json.loads(report.read_text())['violations'])


@pytest.mark.parametrize('read_probe', [None, {},
    {'baseline_ok': 0, 'baseline_fail': 0, 'under_load_ok': 1, 'under_load_fail': 0},
    {'baseline_ok': 1, 'baseline_fail': 0, 'under_load_ok': 1.5, 'under_load_fail': 0},
])
def test_mixed_workload_requires_complete_read_evidence(perf, read_probe):
    raw = write_result_p99(n_concurrency=1)
    raw['environment'] = {'mixed_workload': {'payload_bytes': [1024], 'read_probe_threads': 1}}
    raw['levels'][0]['read_probe'] = read_probe
    with pytest.raises(ValueError):
        perf.metrics_write_path(raw)


@pytest.mark.parametrize('wall_jump,suspend_gap', [(0, 0), (170, 0), (170, 170), (-170, 0)])
def test_benchmark_clock_evidence_distinguishes_suspend_and_clock_adjustment(
        monkeypatch, wall_jump, suspend_gap):
    monkeypatch.syspath_prepend(str(Path(__file__).resolve().parents[2] / 'scripts'))
    import bench_write_path as bench
    samples = [dict(monotonic=10, wall_time=1000, boottime=20),
               dict(monotonic=11, wall_time=1001 + wall_jump, boottime=21 + suspend_gap)]
    result = bench.summarize_clocks(samples)
    assert result['samples'] == 2
    assert result['max_sample_gap_sec'] == 1
    assert result['max_wall_discontinuity_sec'] == abs(wall_jump)
    assert result['max_suspend_gap_sec'] == suspend_gap
    assert bool(result['discontinuities']) == bool(wall_jump or suspend_gap)
    if result['discontinuities']:
        assert result['discontinuities'][0]['wall_discontinuity_sec'] == wall_jump


@pytest.mark.parametrize('reverse', [False, True])
def test_benchmark_histogram_aggregates_selected_series(monkeypatch, reverse):
    monkeypatch.syspath_prepend(str(Path(__file__).resolve().parents[2] / 'scripts'))
    import bench_write_path as bench
    series = [
        'latency_bucket{op="a",le="0.005"} 1\n'
        'latency_bucket{op="a",le="0.01"} 2\n'
        'latency_bucket{op="a",le="0.02"} 2\n'
        'latency_bucket{op="a",le="+Inf"} 2\n'
        'latency_sum{op="a"} 0.015\nlatency_count{op="a"} 2\n',
        'latency_bucket{op="b",le="0.005"} 0\n'
        'latency_bucket{op="b",le="0.01"} 1\n'
        'latency_bucket{op="b",le="0.02"} 3\n'
        'latency_bucket{op="b",le="+Inf"} 3\n'
        'latency_sum{op="b"} 0.045\nlatency_count{op="b"} 3\n',
    ]
    text = ''.join(reversed(series) if reverse else series)
    total, count = bench.parse_histogram_sum_count(text, 'latency', '')
    assert total == pytest.approx(0.06)
    assert count == 5
    assert bench.parse_histogram_quantile(text, 'latency', '', 0.5) == pytest.approx(0.00875)
    assert bench.parse_histogram_sum_count(text, 'latency', 'op="a"') == (0.015, 2)
    assert bench.parse_histogram_quantile(text, 'latency', 'op="a"', 0.5) == pytest.approx(0.005)


def test_benchmark_histogram_rejects_similar_metric_names(monkeypatch):
    monkeypatch.syspath_prepend(str(Path(__file__).resolve().parents[2] / 'scripts'))
    import bench_write_path as bench
    text = 'latency_sum 1\nlatency_count 2\nlatency_count_other 999\n'
    assert bench.parse_histogram_sum_count(text, 'latency', '') == (1, 2)


def test_benchmark_clock_evidence_does_not_invent_missing_boot_clock(monkeypatch):
    monkeypatch.syspath_prepend(str(Path(__file__).resolve().parents[2] / 'scripts'))
    import bench_write_path as bench
    assert bench.summarize_clocks([])['samples'] == 0
    result = bench.summarize_clocks([dict(monotonic=10, wall_time=1000),
                                    dict(monotonic=12, wall_time=1002)])
    assert result['max_suspend_gap_sec'] is None
    assert result['discontinuities'] == []
