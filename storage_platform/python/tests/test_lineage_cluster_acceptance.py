"""F0 纯 mock 验收：`cluster_lineage_failover_smoke` 的判据本身不得说谎。

这些用例**不启动任何集群、不连网络、不需要服务端二进制**：只把脚本里的
`cm.http_request` / `sp_server.server_bin` 换成假实现，验证 helper 在以下情形
必须失败而不是报 PASS：

1. 三节点全部 HTTP 200 但取值不一致 → `_wait_consistent` 超时抛错；
2. capability 缺 `enabled` / `registration_seq` / `index_watermark` → 不得算一致；
3. `registration_seq` 不是合法非负整数（bool/负数/字符串）→ 不得算一致；
4. 真正一致时成功返回共识（且字段已校验）；
5. 导入轮询超时 / 终态 FAILED / PARTIAL → `_assert_import_succeeded` 抛错；
6. 导入 SUCCEEDED 但 items 为空、或 evidence GET 非 200 → 仍判失败；
7. `main` 缺少服务端二进制 → 返回非 0（2），不能是 0。

运行（唯一测试槽 task-9 执行）：见交付摘要中的 pytest 命令。
"""
from __future__ import annotations

import hashlib
import json
import sys
from pathlib import Path

import pytest

k_tests_root = Path(__file__).resolve().parent
if str(k_tests_root) not in sys.path:
    sys.path.insert(0, str(k_tests_root))

import cluster_lineage_failover_smoke as smoke  # noqa: E402


def _cap(**kwargs) -> dict:
    """构造一份完整合法的 capability 响应；用 kwargs 覆盖指定字段。"""
    js_out = {"enabled": True, "registration_seq": 7, "index_watermark": 7}
    js_out.update(kwargs)
    return js_out


class _FakeCluster:
    """最小假 Cluster：只提供 helper 需要的 http_url / m_path_root。"""

    def __init__(self):
        self.m_path_root = Path("/nonexistent-sp-lineage-fake")

    def http_url(self, str_node: str, str_path: str) -> str:
        return f"http://127.0.0.1:1/{str_node}{str_path}"


def _node_of(str_url: str) -> str:
    """从 `http://host/<node>/v1/lineage/...` 取回节点名。"""
    v_parts = [str_part for str_part in str_url.split("/") if str_part]
    # ["http:", "127.0.0.1:1", "<node>", "v1", "lineage", ...]
    return v_parts[2]


def _install_capability(monkeypatch, map_by_round):
    """按轮次喂 capability 响应，并把等待类判据切到虚拟时钟。

    `map_by_round` 是 `list[dict[str_node, (status, body)]]`，第 n 次 capability 调用
    取第 n 轮；用尽后重复最后一轮。返回 `(v_calls, clock)`：`v_calls` 记录每轮调用，
    `clock` 是虚拟时钟（`monotonic()` 即虚拟流逝秒数）。
    """
    v_calls: list[int] = []

    def _fake_http_request(str_method, str_url, js_body=None, map_headers=None,
                           timeout=30, b_binary=False, by_raw=None):
        n_round = min(len(v_calls), len(map_by_round) - 1)
        v_calls.append(n_round)
        return map_by_round[n_round][_node_of(str_url)]

    monkeypatch.setattr(smoke.cm, "http_request", _fake_http_request)
    monkeypatch.setattr(smoke, "k_headers", {})
    # 关键：超时轮询用虚拟时间，绝不真 sleep；不改全局 time。
    obj_clock = _install_fake_clock(monkeypatch)
    return v_calls, obj_clock


# ---------------------------------------------------------------------------
# 1) 全 200 但不一致：必须失败
# ---------------------------------------------------------------------------


def test_all_200_but_seq_mismatch_fails(monkeypatch):
    """三节点都 200，但 registration_seq 不同：超时后抛错，绝不返回"最后一次"。"""
    _install_capability(monkeypatch, [
        {"n1": (200, _cap(registration_seq=7)),
         "n2": (200, _cap(registration_seq=8)),
         "n3": (200, _cap(registration_seq=7))},
    ])
    with pytest.raises(smoke.ConsistencyError):
        smoke._wait_consistent(_FakeCluster(), ["n1", "n2", "n3"], n_timeout=0.35, n_poll=0.01)


def test_all_200_but_enabled_mismatch_fails(monkeypatch):
    _install_capability(monkeypatch, [
        {"n1": (200, _cap(enabled=True)),
         "n2": (200, _cap(enabled=False)),
         "n3": (200, _cap(enabled=True))},
    ])
    with pytest.raises(smoke.ConsistencyError):
        smoke._wait_consistent(_FakeCluster(), ["n1", "n2", "n3"], n_timeout=0.35, n_poll=0.01)


def test_all_200_but_watermark_mismatch_fails(monkeypatch):
    _install_capability(monkeypatch, [
        {"n1": (200, _cap(index_watermark=7)),
         "n2": (200, _cap(index_watermark=7)),
         "n3": (200, _cap(index_watermark=6))},
    ])
    with pytest.raises(smoke.ConsistencyError):
        smoke._wait_consistent(_FakeCluster(), ["n1", "n2", "n3"], n_timeout=0.35, n_poll=0.01)


def test_http_error_status_never_consistent(monkeypatch):
    """200+503 混排也一致不了：非 200 不参与"一致"。"""
    _install_capability(monkeypatch, [
        {"n1": (200, _cap()),
         "n2": (503, {"error": "database_unavailable"}),
         "n3": (200, _cap())},
    ])
    with pytest.raises(smoke.ConsistencyError):
        smoke._wait_consistent(_FakeCluster(), ["n1", "n2", "n3"], n_timeout=0.35, n_poll=0.01)


# ---------------------------------------------------------------------------
# 2) 缺字段 / 非法类型：不算一致
# ---------------------------------------------------------------------------


@pytest.mark.parametrize("str_missing", ["enabled", "registration_seq", "index_watermark"])
def test_missing_field_is_not_consistent(monkeypatch, str_missing):
    js_broken = _cap()
    del js_broken[str_missing]
    _install_capability(monkeypatch, [
        {"n1": (200, _cap()), "n2": (200, js_broken), "n3": (200, _cap())},
    ])
    with pytest.raises(smoke.ConsistencyError) as exc_info:
        smoke._wait_consistent(_FakeCluster(), ["n1", "n2", "n3"], n_timeout=0.25, n_poll=0.01)
    assert str_missing in str(exc_info.value)


@pytest.mark.parametrize("illegal", [True, False, -1, "7", 7.5, None])
def test_illegal_seq_type_is_not_consistent(monkeypatch, illegal):
    """registration_seq 只接受非负整数；bool/负数/字符串/浮点/None 全部不合法。"""
    _install_capability(monkeypatch, [
        {"n1": (200, _cap()), "n2": (200, _cap(registration_seq=illegal)), "n3": (200, _cap())},
    ])
    with pytest.raises(smoke.ConsistencyError):
        smoke._wait_consistent(_FakeCluster(), ["n1", "n2", "n3"], n_timeout=0.25, n_poll=0.01)


def test_bool_enabled_type_is_not_consistent(monkeypatch):
    """enabled 必须是 bool；1/0 这类整数不算合法。"""
    _install_capability(monkeypatch, [
        {"n1": (200, _cap()), "n2": (200, _cap(enabled=1)), "n3": (200, _cap())},
    ])
    with pytest.raises(smoke.ConsistencyError):
        smoke._wait_consistent(_FakeCluster(), ["n1", "n2", "n3"], n_timeout=0.25, n_poll=0.01)


# ---------------------------------------------------------------------------
# 3) 真正一致：成功
# ---------------------------------------------------------------------------


def test_truly_consistent_succeeds(monkeypatch):
    _install_capability(monkeypatch, [
        {"n1": (200, _cap()), "n2": (200, _cap()), "n3": (200, _cap())},
    ])
    js_valid, map_last = smoke._wait_consistent(_FakeCluster(), ["n1", "n2", "n3"],
                                                n_timeout=1.0, n_poll=0.01)
    assert js_valid == {"enabled": True, "registration_seq": 7, "index_watermark": 7}
    assert set(map_last) == {"n1", "n2", "n3"}
    # 返回值必须是"已校验"的字段，而不是原始响应里碰巧相等的任意值。
    assert smoke._validate_consensus(map_last) == js_valid


def test_converges_after_retry_succeeds(monkeypatch):
    """先不一致、后一致：应成功，并报告最终共识。"""
    _install_capability(monkeypatch, [
        {"n1": (200, _cap(registration_seq=7)),
         "n2": (200, _cap(registration_seq=8)),
         "n3": (200, _cap(registration_seq=9))},
        {"n1": (200, _cap()), "n2": (200, _cap()), "n3": (200, _cap())},
    ])
    js_valid, _ = smoke._wait_consistent(_FakeCluster(), ["n1", "n2", "n3"],
                                         n_timeout=2.0, n_poll=0.01)
    assert js_valid["registration_seq"] == 7


def test_zero_seq_is_valid_integer(monkeypatch):
    """seq=0 是合法非负整数（功能刚启用），不能与"缺失"混为一谈。"""
    _install_capability(monkeypatch, [
        {"n1": (200, _cap(registration_seq=0, index_watermark=0)),
         "n2": (200, _cap(registration_seq=0, index_watermark=0)),
         "n3": (200, _cap(registration_seq=0, index_watermark=0))},
    ])
    js_valid, _ = smoke._wait_consistent(_FakeCluster(), ["n1", "n2", "n3"],
                                         n_timeout=1.0, n_poll=0.01)
    assert js_valid["registration_seq"] == 0


# ---------------------------------------------------------------------------
# 4) 导入：终态、items、evidence
# ---------------------------------------------------------------------------


def _install_import(monkeypatch, v_states, js_items=None, n_evidence_status=200,
                    str_sha="a" * 64, str_evidence="b" * 32):
    """假导入：`v_states` 依次作为 GET import 的状态；items/evidence 固定返回。"""
    v_calls = {"n": 0}

    def _fake_http_request(str_method, str_url, js_body=None, map_headers=None,
                           timeout=30, b_binary=False, by_raw=None):
        if "/items" in str_url:
            return 200, js_items if js_items is not None else {
                "items": [{"record_sha256": str_sha, "evidence_id": str_evidence}]}
        if "/evidence/" in str_url:
            if n_evidence_status != 200:
                return n_evidence_status, {"error": "not_found"}
            return 200, {"evidence_id": str_evidence, "record_sha256": str_sha}
        n_index = min(v_calls["n"], len(v_states) - 1)
        v_calls["n"] += 1
        return 200, {"import_id": "import-1", "state": v_states[n_index]}

    monkeypatch.setattr(smoke.cm, "http_request", _fake_http_request)
    # 导入轮询同样走虚拟时钟：RUNNING 超时用例不得真等 timeout。
    _install_fake_clock(monkeypatch)
    return v_calls


def test_import_terminal_timeout_fails(monkeypatch):
    """一直 RUNNING：轮询超时抛错，不能把 RUNNING 当结果返回。"""
    _install_import(monkeypatch, ["RUNNING"])
    with pytest.raises(RuntimeError):
        smoke._assert_import_succeeded(_FakeCluster(), {}, "import-1", "n1")
    # 直接验证轮询函数也超时抛错（而不是返回半成品）。
    with pytest.raises(RuntimeError):
        smoke._poll_import(_FakeCluster(), {}, "import-1", "n1", n_timeout=0.3, n_poll=0.01)


@pytest.mark.parametrize("str_state", ["FAILED", "PARTIAL", "CANCELED"])
def test_import_non_succeeded_terminal_fails(monkeypatch, str_state):
    """FAILED/PARTIAL/CANCELED 都是明确失败（PARTIAL 不等于通过）。"""
    _install_import(monkeypatch, [str_state])
    with pytest.raises(RuntimeError) as exc_info:
        smoke._assert_import_succeeded(_FakeCluster(), {}, "import-1", "n1")
    assert str_state in str(exc_info.value)


def test_import_succeeded_but_empty_items_fails(monkeypatch):
    """202/SUCCEEDED 但 items 为空：不得判成功。"""
    _install_import(monkeypatch, ["SUCCEEDED"], js_items={"items": []})
    with pytest.raises(RuntimeError) as exc_info:
        smoke._assert_import_succeeded(_FakeCluster(), {}, "import-1", "n1")
    assert "items" in str(exc_info.value)


def test_import_succeeded_but_evidence_get_not_200_fails(monkeypatch):
    """items 自称有 evidence_id，但 GET evidence 404：不得判成功。"""
    _install_import(monkeypatch, ["SUCCEEDED"], n_evidence_status=404)
    with pytest.raises(RuntimeError) as exc_info:
        smoke._assert_import_succeeded(_FakeCluster(), {}, "import-1", "n1")
    assert "evidence" in str(exc_info.value)


def test_import_succeeded_but_item_missing_sha_fails(monkeypatch):
    _install_import(monkeypatch, ["SUCCEEDED"],
                    js_items={"items": [{"evidence_id": "b" * 32,
                                         "record_sha256": None}]})
    with pytest.raises(RuntimeError):
        smoke._assert_import_succeeded(_FakeCluster(), {}, "import-1", "n1")


@pytest.mark.parametrize("str_bad_sha", [
    "a" * 63,            # 太短
    "a" * 65,            # 太长
    "A" * 64,            # 大写十六进制不接受（工程口径为小写）
    "g" * 64,            # 非十六进制字符
    "a" * 64 + " ",      # 尾随空白
])
def test_import_succeeded_but_sha_not_hex_fails(monkeypatch, str_bad_sha):
    """record_sha256 必须是 64 位小写十六进制，长度够但不是 hex 同样失败。"""
    _install_import(monkeypatch, ["SUCCEEDED"], str_sha=str_bad_sha)
    with pytest.raises(RuntimeError) as exc_info:
        smoke._assert_import_succeeded(_FakeCluster(), {}, "import-1", "n1")
    assert "record_sha256" in str(exc_info.value)


@pytest.mark.parametrize("str_bad_ev", [
    "",                    # 空
    "x" * 32,              # 非十六进制字符
    "b" * 31,              # 太短
    "b" * 33,              # 太长
    "B" * 32,              # 大写不接受
    "-" * 32,
])
def test_import_succeeded_but_evidence_id_not_hex_fails(monkeypatch, str_bad_ev):
    """evidence_id 必须是 32 位小写十六进制；非空但形状不对也必须失败。"""
    _install_import(monkeypatch, ["SUCCEEDED"], str_evidence=str_bad_ev)
    with pytest.raises(RuntimeError) as exc_info:
        smoke._assert_import_succeeded(_FakeCluster(), {}, "import-1", "n1")
    assert "evidence_id" in str(exc_info.value)


def test_evidence_and_sha_validators():
    assert smoke._is_sha256("a" * 64)
    assert not smoke._is_sha256("a" * 63)
    assert not smoke._is_sha256("A" * 64)
    assert not smoke._is_sha256(None)
    assert smoke._is_evidence_id("0123456789abcdef0123456789abcdef")
    assert not smoke._is_evidence_id("0123456789abcdef0123456789abcde")
    assert not smoke._is_evidence_id("0123456789ABCDEF0123456789ABCDEF")
    assert not smoke._is_evidence_id("")


def test_import_succeeded_but_evidence_sha_mismatch_fails(monkeypatch):
    """evidence 的 record_sha256 与 items 不一致：身份不符，判失败。"""

    def _fake_http_request(str_method, str_url, js_body=None, map_headers=None,
                           timeout=30, b_binary=False, by_raw=None):
        if "/items" in str_url:
            return 200, {"items": [{"record_sha256": "a" * 64,
                                    "evidence_id": "b" * 32}]}
        if "/evidence/" in str_url:
            return 200, {"evidence_id": "b" * 32, "record_sha256": "c" * 64}
        return 200, {"import_id": "import-1", "state": "SUCCEEDED"}

    monkeypatch.setattr(smoke.cm, "http_request", _fake_http_request)
    with pytest.raises(RuntimeError):
        smoke._assert_import_succeeded(_FakeCluster(), {}, "import-1", "n1")


def test_import_succeeded_with_valid_items_passes(monkeypatch):
    """真正成功的最小形状：SUCCEEDED + 非空 items + evidence GET 200 且摘要一致。"""
    _install_import(monkeypatch, ["RUNNING", "RUNNING", "SUCCEEDED"])
    js_task, v_items = smoke._assert_import_succeeded(_FakeCluster(), {}, "import-1", "n1")
    assert js_task["state"] == "SUCCEEDED"
    assert len(v_items) == 1


def test_import_requests_go_to_the_given_node(monkeypatch):
    """导入/items/evidence 全部走显式传入的节点，而不是固定 k_nodes[0]。"""
    v_urls: list[str] = []

    def _fake_http_request(str_method, str_url, js_body=None, map_headers=None,
                           timeout=30, b_binary=False, by_raw=None):
        v_urls.append(str_url)
        if "/items" in str_url:
            return 200, {"items": [{"record_sha256": "a" * 64, "evidence_id": "b" * 32}]}
        if "/evidence/" in str_url:
            return 200, {"evidence_id": "b" * 32, "record_sha256": "a" * 64}
        return 200, {"import_id": "import-1", "state": "SUCCEEDED"}

    monkeypatch.setattr(smoke.cm, "http_request", _fake_http_request)
    smoke._assert_import_succeeded(_FakeCluster(), {}, "import-1", "node-2")
    assert v_urls, "没有发出请求"
    assert all("/node-2/" in str_url for str_url in v_urls), v_urls


def test_seed_lineage_returns_two_tuple_and_does_not_enable(monkeypatch):
    """`_seed_lineage` 返回 `(task, items)` 两元组，且**不**重复启用功能（避免 409）。"""
    v_posts: list[str] = []

    def _fake_http_request(str_method, str_url, js_body=None, map_headers=None,
                           timeout=30, b_binary=False, by_raw=None):
        v_posts.append(f"{str_method} {str_url}")
        if "/admin/features/lineage" in str_url:
            raise AssertionError("_seed_lineage 不得调用启用接口")
        if str_method == "POST" and str_url.endswith("/v1/lineage/imports"):
            return 202, {"import_id": "import-1", "state": "QUEUED"}
        if "/items" in str_url:
            return 200, {"items": [{"record_sha256": "a" * 64, "evidence_id": "b" * 32}]}
        if "/evidence/" in str_url:
            return 200, {"evidence_id": "b" * 32, "record_sha256": "a" * 64}
        return 200, {"import_id": "import-1", "state": "SUCCEEDED"}

    monkeypatch.setattr(smoke.cm, "http_request", _fake_http_request)
    monkeypatch.setattr(smoke, "_build_seed_package", lambda *a, **k: {"source_ref": {}})
    result = smoke._seed_lineage(_FakeCluster(), {"Authorization": "Bearer t"}, "boot", "n1")
    assert isinstance(result, tuple) and len(result) == 2, result
    js_task, v_items = result
    assert js_task["import_id"] == "import-1"
    assert len(v_items) == 1
    assert not any("/admin/features/lineage" in str_item for str_item in v_posts)


# ---------------------------------------------------------------------------
# 5) main：缺二进制 / 缺显式配置必须非 0
# ---------------------------------------------------------------------------


def test_main_without_env_returns_2_even_if_default_binary_exists(monkeypatch, tmp_path):
    """F0 要求显式配置：即使默认构建存在，没设 SP_TEST_SERVER_BIN 也必须 NOT_EXECUTED(2)。"""
    path_fake = tmp_path / "storage-server"
    path_fake.write_text("#!/bin/sh\nexit 0\n")
    path_fake.chmod(0o755)
    monkeypatch.delenv("SP_TEST_SERVER_BIN", raising=False)
    # 即使 sp_server.server_bin() 能解析到可执行文件，main 也不得接受。
    monkeypatch.setattr(smoke.sp_server, "server_bin", lambda *a, **k: path_fake)
    assert smoke.main() == 2


def test_main_with_nonexistent_env_returns_2(monkeypatch):
    monkeypatch.setenv("SP_TEST_SERVER_BIN", "/nonexistent/storage-server")
    assert smoke.main() == 2


def test_main_with_non_executable_env_returns_2(monkeypatch, tmp_path):
    path_not_exec = tmp_path / "storage-server"
    path_not_exec.write_text("x")  # 有文件但不可执行
    path_not_exec.chmod(0o644)
    monkeypatch.setenv("SP_TEST_SERVER_BIN", str(path_not_exec))
    assert smoke.main() == 2


def test_main_with_directory_env_returns_2(monkeypatch, tmp_path):
    monkeypatch.setenv("SP_TEST_SERVER_BIN", str(tmp_path))
    assert smoke.main() == 2


def test_resolve_bin_or_exit_returns_none_on_failure(monkeypatch):
    monkeypatch.delenv("SP_TEST_SERVER_BIN", raising=False)
    assert smoke._resolve_bin_or_exit() is None


def test_resolve_bin_or_exit_returns_abspath(monkeypatch, tmp_path):
    path_bin = tmp_path / "storage-server"
    path_bin.write_text("#!/bin/sh\nexit 0\n")
    path_bin.chmod(0o755)
    monkeypatch.setenv("SP_TEST_SERVER_BIN", str(path_bin))
    assert smoke._resolve_bin_or_exit() == str(path_bin)


# ---------------------------------------------------------------------------
# 6) 历史报告比较：比对象与 report_sha256，不受 overlay.checked_at 影响
# ---------------------------------------------------------------------------


def _report(str_sha="d" * 64, str_checked_at="2026-11-17T00:00:00Z"):
    """GET 页形状的报告响应：稳定字段 + 动态 overlay。"""
    return {"query_id": "q" * 32, "report_sha256": str_sha,
            "root": {"kind": "episode", "id": "robot/x/attempt-001"},
            "revision": 1, "next_cursor": None, "has_next_page": False,
            "availability_overlay": {"checked_at": str_checked_at, "items": []}}


def _export_of(js_page):
    """JSON 导出信封：{report, report_sha256, availability_overlay}。"""
    return {"report": smoke._strip_dynamic_overlay(js_page),
            "report_sha256": js_page["report_sha256"],
            "availability_overlay": {"checked_at": "later"}}


def _baseline(js_page):
    """模拟 `_snapshot_history_report` 产出的基线。"""
    return {"query_id": js_page["query_id"], "report_sha256": js_page["report_sha256"],
            "page": smoke._strip_dynamic_overlay(js_page),
            "export": smoke._strip_dynamic_overlay(_export_of(js_page))}


def _install_report(monkeypatch, js_page, js_export):
    def _fake_http_request(str_method, str_url, js_body=None, map_headers=None,
                           timeout=30, b_binary=False, by_raw=None):
        if str_url.endswith("/export"):
            return 200, js_export
        return 200, js_page

    monkeypatch.setattr(smoke.cm, "http_request", _fake_http_request)


def test_history_report_identical_passes(monkeypatch):
    """报告稳定字段与 report_sha256 都一致时通过，返回 query_id。"""
    js_page = _report()
    _install_report(monkeypatch, js_page, _export_of(js_page))
    assert smoke._compare_history_report(_FakeCluster(), {}, _baseline(js_page),
                                        ["n1", "n2"]) == "q" * 32


def test_history_report_dynamic_checked_at_alone_does_not_fail(monkeypatch):
    """只改动态 `availability_overlay.checked_at` 不算漂移（F0 明确剔除该字段）。"""
    js_before = _report(str_checked_at="2026-11-17T00:00:00Z")
    js_after = _report(str_checked_at="2026-11-17T01:02:03Z")
    _install_report(monkeypatch, js_after, _export_of(js_after))
    assert smoke._compare_history_report(_FakeCluster(), {}, _baseline(js_before),
                                        ["n1"]) == "q" * 32


def test_history_report_export_body_drift_fails(monkeypatch):
    """导出正文（report）与基线不同——即使 sha 字段没变——也必须失败。"""
    js_page = _report()
    js_export = _export_of(js_page)
    js_export["report"] = {"query_id": "q" * 32, "changed": True}
    _install_report(monkeypatch, js_page, js_export)
    with pytest.raises(RuntimeError) as exc_info:
        smoke._compare_history_report(_FakeCluster(), {}, _baseline(js_page), ["n1"])
    assert "导出稳定字段" in str(exc_info.value)


def test_history_report_sha_drift_fails(monkeypatch):
    """report_sha256 变了：历史报告被改写，必须失败。"""
    js_after = _report(str_sha="e" * 64)
    _install_report(monkeypatch, js_after, _export_of(js_after))
    with pytest.raises(RuntimeError) as exc_info:
        smoke._compare_history_report(_FakeCluster(), {}, _baseline(_report(str_sha="d" * 64)),
                                      ["n1"])
    assert "report_sha256" in str(exc_info.value)


def test_history_report_stable_field_drift_fails(monkeypatch):
    """sha 相同但稳定字段（root）变了：仍然失败，不能只看摘要。"""
    js_before = _report()
    js_after = _report()
    js_after["root"] = {"kind": "episode", "id": "robot/changed"}
    _install_report(monkeypatch, js_after, _export_of(js_after))
    with pytest.raises(RuntimeError) as exc_info:
        smoke._compare_history_report(_FakeCluster(), {}, _baseline(js_before), ["n1"])
    assert "root" in str(exc_info.value)


def test_history_report_export_sha_drift_fails(monkeypatch):
    """导出信封里的 report_sha256 与基线不符：判失败。"""
    js_page = _report()
    js_export = _export_of(js_page)
    js_export["report_sha256"] = "f" * 64
    _install_report(monkeypatch, js_page, js_export)
    with pytest.raises(RuntimeError) as exc_info:
        smoke._compare_history_report(_FakeCluster(), {}, _baseline(js_page), ["n1"])
    assert "导出" in str(exc_info.value)


def test_history_report_missing_query_id_fails():
    with pytest.raises(KeyError):
        smoke._compare_history_report(_FakeCluster(), {}, {"report_sha256": "d" * 64}, ["n1"])


def test_snapshot_history_report_requires_valid_sha(monkeypatch):
    """基线快照要求 GET 页的 report_sha256 合法，且与导出一致。"""
    _install_report(monkeypatch, _report(str_sha="short"), _export_of(_report()))
    with pytest.raises(RuntimeError):
        smoke._snapshot_history_report(_FakeCluster(), {}, "q" * 32, "n1")


def test_snapshot_history_report_export_mismatch_fails(monkeypatch):
    js_page = _report()
    js_export = _export_of(js_page)
    js_export["report_sha256"] = "f" * 64
    _install_report(monkeypatch, js_page, js_export)
    with pytest.raises(RuntimeError):
        smoke._snapshot_history_report(_FakeCluster(), {}, "q" * 32, "n1")


def test_snapshot_history_report_strips_overlay(monkeypatch):
    js_page = _report(str_checked_at="2026-11-17T09:09:09Z")
    _install_report(monkeypatch, js_page, _export_of(js_page))
    js_baseline = smoke._snapshot_history_report(_FakeCluster(), {}, "q" * 32, "n1")
    assert "availability_overlay" not in js_baseline["page"]
    assert "availability_overlay" not in js_baseline["export"]


def test_strip_dynamic_overlay_is_recursive():
    """overlay 在顶层与嵌套位置都要剔除，其余字段保持原样。"""
    js_value = {"a": 1, "availability_overlay": {"checked_at": "x"},
                "nested": [{"b": 2, "availability_overlay": {"checked_at": "y"}}]}
    assert smoke._strip_dynamic_overlay(js_value) == {"a": 1, "nested": [{"b": 2}]}


# ---------------------------------------------------------------------------
# 7) 非一致辅助：_wait_seq_advanced 超时必须抛错
# ---------------------------------------------------------------------------


def test_wait_seq_advanced_timeout_raises(monkeypatch):
    _install_capability(monkeypatch, [
        {"n1": (200, _cap(registration_seq=0, index_watermark=0)),
         "n2": (200, _cap(registration_seq=0, index_watermark=0)),
         "n3": (200, _cap(registration_seq=0, index_watermark=0))},
    ])
    with pytest.raises(smoke.ConsistencyError):
        smoke._wait_seq_advanced(_FakeCluster(), ["n1", "n2", "n3"], n_floor=1, n_timeout=0.4)


def test_capability_validator_rejects_non_dict():
    with pytest.raises(ValueError):
        smoke._validate_capability("n1", 200, ["not", "a", "dict"])


def test_consensus_validator_rejects_empty():
    with pytest.raises(ValueError):
        smoke._validate_consensus({})


def _page(js_meta, v_nodes=None, v_edges=None, v_gaps=None, v_impacts=None,
          js_next_cursor=None, b_has_next=False):
    """构造一份 GET 页（`query_page`）形状的响应；第 8 节编排桩也复用它。

    这一节的定义位置在 `_orchestration_http`（第 8 节）之前是**必须**的：编排桩在
    runtime 里引用 `_page`，若本函数定义在后面，编排用例会退化成 NameError 而不是
    真实结论。
    """
    js_out = {
        "query_id": js_meta["query_id"],
        "report_sha256": js_meta["report_sha256"],
        "as_of_registration_seq": js_meta["as_of_registration_seq"],
        "counts": js_meta.get("counts", {}),
        "nodes": v_nodes or [], "edges": v_edges or [],
        "gaps": v_gaps or [], "impacts": v_impacts or [],
        "next_cursor": js_next_cursor, "has_next_page": b_has_next,
    }
    return js_out


def _query_value_of(str_url, str_key):
    """从 URL 的 query string 取一个参数值；缺省返回空串（与服务端取法一致）。"""
    str_query = str_url.split("?", 1)[1] if "?" in str_url else ""
    for str_item in str_query.split("&"):
        if str_item.startswith(f"{str_key}="):
            return str_item.split("=", 1)[1]
    return ""


def _query_int_of(str_url, str_key, n_default):
    """从 URL 取整数参数；非十进制或缺省时返回默认值（网关 queryInt 语义）。"""
    str_raw = _query_value_of(str_url, str_key)
    return int(str_raw) if str_raw.isdigit() else n_default


def _seed_page_of(js_report, n_limit, str_cursor):
    """按**真实 `buildPage`** 从一份报告切出一页的 **JSON 文档**（未编码、未包装）。

    `src/engine/engine_lineage.cpp:393-438`：cursor 是四集合（nodes→edges→gaps→
    impacts）拼接后的**绝对偏移**，`nEnd=min(offset+limit,nTotal)`，
    `next_cursor=nEnd`（`nEnd<nTotal` 时），否则为 null。limit 上限 200（`:2782-2783`）。

    **固定元数据必须随切片一起输出**：`query_id`/`report_sha256`/
    `as_of_registration_seq`/`counts` **和 `root`**（`:425-429` 每页都带 root）。
    只返回文档本身——HTTP 的 `(status, body)` 包装由调用方按 `b_binary` 决定，
    任何 `b_binary=False` 都必须是 dict，`True` 才是 bytes。
    越界（`nOffset > nTotal`）返回 `(400, {"error": {...}})` 供调用方原样转成响应。
    """
    n_offset = int(str_cursor) if str_cursor.isdigit() else 0
    n_limit = max(1, min(int(n_limit), smoke.k_max_query_limit))
    v_rows = {str_key: list(js_report.get(str_key) or []) for str_key in smoke.k_page_row_keys}
    n_total = sum(len(v_rows[str_key]) for str_key in smoke.k_page_row_keys)
    if n_offset > n_total:
        return 400, {"error": {"code": "invalid_request", "message": "cursor 越界"}}
    n_end = min(n_offset + n_limit, n_total)
    map_page = {}
    n_base = 0
    for str_key in smoke.k_page_row_keys:
        v_rows_of_key = v_rows[str_key]
        map_page[str_key] = [js_row for n_index, js_row in enumerate(v_rows_of_key)
                            if n_offset <= n_base + n_index < n_end]
        n_base += len(v_rows_of_key)
    js_page = _page({"query_id": js_report["query_id"],
                     "report_sha256": js_report["report_sha256"],
                     "as_of_registration_seq": js_report["as_of_registration_seq"],
                     "counts": js_report["counts"]},
                    v_nodes=map_page["nodes"], v_edges=map_page["edges"],
                    v_gaps=map_page["gaps"], v_impacts=map_page["impacts"],
                    js_next_cursor=str(n_end) if n_end < n_total else None,
                    b_has_next=n_end < n_total)
    if js_report.get("root") is not None:
        js_page["root"] = js_report["root"]
    return 200, js_page


def _seed_http_body(js_doc, b_binary):
    """HTTP 边界唯一出口：把已切好的页文档包成 `_create_trace_report` 期望的类型。

    `cm.http_request` 的真实契约（`cluster_membership_smoke.py:179-184`）是
    **两层**：外层永远是 `(status, body)`，内层 body 由 `b_binary` 决定——
    `True` 给原始 bytes，`False` 给已解析的 dict。因此 helper 只能包一层，
    绝不能把整个 `(200, bytes)` 再塞进 status 位置。
    """
    return json.dumps(js_doc).encode() if b_binary else js_doc


# ---------------------------------------------------------------------------
# 8) main 编排（全 mock，不启集群）：双 seed / 旧 leader=node-1 / enable 一次
# ---------------------------------------------------------------------------

_K_SHA_A = "a" * 64
# impact 报告的 query_id 必须与 trace 区分：前缀固定 `q2`（脚本按 exact id 拉历史报告）。
_K_IMPACT_QUERY_PREFIX = "q2"
# 兜底常量：正常路径一律按记录身份派生 evidence（`_evidence_of_record`），
# 保留它只为兼容孤立 fixture 的显式取值，不代表"所有记录共用一个 evidence"。
_K_EVIDENCE = "b" * 32
# 独立的"缺省"标记：用于区分"调用方没给 counts"（桩可生成本服务端口径的合法 counts）
# 与"显式给 None / absent"（必须原样保留为错误，不得归一成合法 counts）。
_K_UNSET = object()


class _FakeClusterOrchestration:
    """`smoke.cm.Cluster` 的替身：记录 start/stop，模拟 node-1 为旧 Leader。

    只实现 main 用到的接口；任何 HTTP 走 monkeypatch 的假 `cm.http_request`。
    """

    k_nodes = ("node-1", "node-2", "node-3")

    def __init__(self, path_root, path_bin):
        self.m_path_root = Path(str(path_root))
        self.m_path_bin = Path(str(path_bin))
        self.m_map_root = {n: self.m_path_root / n for n in self.k_nodes}
        self.m_map_http = {n: 10000 + n_index for n_index, n in enumerate(self.k_nodes)}
        self.m_path_root.mkdir(parents=True, exist_ok=True)
        for str_node in self.k_nodes:
            self.m_map_root[str_node].mkdir(parents=True, exist_ok=True)
        self.v_stopped: list[str] = []
        self.v_requests: list[str] = []
        self.v_lifecycle: list[tuple[str, str]] = []
        # 换主模型：node-1 是初始 Leader；它被停机后 Leader 稳定交给 node-2，
        # 重启只作为 follower 回归，不得把 Leader 再换回 node-1。
        self.str_leader = "node-1"

    # -- 现场 ------------------------------------------------------------
    def bootstrap_all(self) -> None:
        return None

    def start_all(self) -> None:
        return None

    def start(self, str_node: str) -> None:
        self.v_lifecycle.append(("start", str_node))
        if str_node in self.v_stopped:
            self.v_stopped.remove(str_node)

    def stop(self, str_node: str) -> None:
        self.v_stopped.append(str_node)
        self.v_lifecycle.append(("stop", str_node))
        if str_node == self.str_leader:
            self.str_leader = next(n for n in self.k_nodes if n != str_node)

    def stop_all(self) -> None:
        self.v_requests.append("stop_all")

    def alive(self, str_node: str) -> bool:
        return str_node not in self.v_stopped

    def ready(self, str_node: str):
        return True

    def http_url(self, str_node: str, str_path: str) -> str:
        return f"http://127.0.0.1:{self.m_map_http[str_node]}/{str_node}{str_path}"

    # -- Raft ------------------------------------------------------------
    def wait_ready(self, v_nodes, n_timeout: float = 120.0) -> bool:
        return True

    def wait_leader(self, v_nodes, n_timeout: float = 90.0):
        return self.str_leader if self.str_leader in v_nodes else None

    def probe_membership(self, str_node: str, str_as: str | None = None):
        return {"leader_id": self.str_leader}


class _FakeClock:
    """确定性假时钟：只替换 `cluster_lineage_failover_smoke` 模块内的 time 引用。

    - `monotonic()` 返回虚拟秒数，只随 `sleep()` 前进，不读真实时钟；
    - `sleep()` 直接推进虚拟时间，不真的阻塞。

    这样"等待 seq 达标 / 等待能力一致"这类判据会**立即**得出确定结论：桩已经把状态推到
    目标值就成功，没推到就在极短的真实时间内超时失败，而不是真等 60 秒。
    不去 patch 全局 `time` 模块，避免影响其他测试。
    """

    def __init__(self, d_start=0.0):
        self._d_now = float(d_start)
        self._n_ns_tick = 0
        self.v_sleeps: list[float] = []

    def monotonic(self) -> float:
        return self._d_now

    def sleep(self, d_seconds: float) -> None:
        self.v_sleeps.append(float(d_seconds))
        self._d_now += max(0.0, float(d_seconds))

    def time_ns(self) -> int:
        # 幂等键要求"每次调用不同"：同一虚拟时刻连续调用也必须严格递增，
        # 否则两次 trace 会拿到同一个 Idempotency-Key 而被服务端判成重放。
        self._n_ns_tick += 1
        return int(self._d_now * 1_000_000_000) + self._n_ns_tick


def _install_fake_clock(monkeypatch, smoke_module=None):
    """把脚本模块的 `time` 换成假时钟；返回 fake 以便断言 sleep 次数。"""
    obj_module = smoke_module if smoke_module is not None else smoke
    obj_clock = _FakeClock()
    monkeypatch.setattr(obj_module, "time", obj_clock)
    return obj_clock


def _orchestration_http(monkeypatch, cluster_ref, v_events):
    """按 URL 分派的假 HTTP：enable/import/items/evidence/capability/trace/queries。

    每条请求都追加到 `v_events`，并在最前面并入当前已发生的生命周期事件，
    以便测试精确划定"某节点已停止"的时间窗。

    血缘登记水位由 `cluster_ref["seq"]` 承载：**每次导入到达 SUCCEEDED 时才 +1**，
    与生产"导入成功才推进 registration_seq"的语义一致（不能凭 POST 202 就推进）。
    capability 读取这个真实变化的计数器，因此 `seq >= before+1` 的等待会自然满足。
    """
    cluster_ref.setdefault("seq", 7)

    def _bump_seq(str_import_id: str) -> None:
        # 同一导入只记一次成功，重复轮询 GET 不得重复推高水位。
        v_done = cluster_ref.setdefault("done_imports", set())
        if str_import_id in v_done:
            return
        v_done.add(str_import_id)
        if cluster_ref.get("frozen_seq"):
            # 反例开关：导入报 SUCCEEDED 但登记水位不推进。
            return
        cluster_ref["seq"] = int(cluster_ref["seq"]) + 1

    def _fake_http_request(str_method, str_url, js_body=None, map_headers=None,
                           timeout=30, b_binary=False, by_raw=None):
        str_node = _node_of(str_url)
        fake = cluster_ref.get("cluster")
        if fake is not None:
            for str_kind, str_node_life in fake.v_lifecycle:
                v_events.append({"kind": str_kind, "node": str_node_life})
            fake.v_lifecycle.clear()
        cluster_ref["requests"].append(f"{str_method} {str_url}")
        v_events.append({"kind": "request", "method": str_method, "url": str_url,
                         "node": str_node})
        if "/v1/auth/login" in str_url:
            return 200, {"session_token": "t"}
        if "/admin/features/lineage" in str_url:
            return 200, {"enabled": True}
        if str_method == "POST" and str_url.endswith("/v1/lineage/imports"):
            str_transfer_id = (js_body or {}).get("transfer_id", "x")
            if str_transfer_id not in (cluster_ref.get("seeds") or {}):
                # 未经过 `_build_seed_package` 的 transfer 没有可导入的事实。
                return 404, {"error": "not_found", "message": "transfer 不存在"}
            str_import_id = f"import-{str_transfer_id}"
            # 任务与 transfer 绑定：只有该任务进入 SUCCEEDED 才允许提交其事实。
            cluster_ref.setdefault("tasks", {})[str_import_id] = str_transfer_id
            v_events.append({"kind": "import_created", "node": str_node,
                             "import_id": str_import_id})
            return 202, {"import_id": str_import_id, "state": "QUEUED"}
        if "/v1/lineage/imports/" in str_url and "/items" in str_url:
            str_import_id = str_url.split("/v1/lineage/imports/", 1)[1].split("/", 1)[0]
            str_transfer_id = (cluster_ref.get("tasks") or {}).get(str_import_id)
            js_seed = (cluster_ref.get("seeds") or {}).get(str_transfer_id)
            if js_seed is None or not js_seed.get("committed"):
                # items 只反映**已提交**的事实；未完成/未登记的导入不得冒充。
                return 200, {"items": []}
            # item 身份与真实记录一致（record_type/record_id），evidence 由**该记录身份**
            # 派生——与边上的 evidence_ids 同源，因此可以证伪"命中新记录"。
            return 200, {"items": [
                {"record_type": js_record["record_type"],
                 "record_id": js_record["record_id"],
                 "record_sha256": js_record["record_sha256"],
                 "evidence_id": _evidence_of_record(js_record)}
                for js_record in js_seed["v_records"]]}
        if "/v1/lineage/imports/" in str_url:
            str_import_id = str_url.rsplit("/", 1)[-1]
            str_transfer_id = (cluster_ref.get("tasks") or {}).get(str_import_id)
            if str_transfer_id is None:
                return 404, {"error": "not_found", "message": "导入任务不存在"}
            _bump_seq(str_import_id)
            # 进入 SUCCEEDED 的**那一刻**才登记 run/checkpoint/边（见 `_commit_transfer`）。
            _commit_transfer(cluster_ref, str_transfer_id)
            v_events.append({"kind": "import_succeeded", "node": str_node,
                             "import_id": str_import_id,
                             "seq": int(cluster_ref["seq"])})
            return 200, {"import_id": str_import_id, "state": "SUCCEEDED"}
        if "/v1/lineage/evidence/" in str_url:
            str_evidence = str_url.rsplit("/", 1)[-1]
            # evidence 身份必须与事实一致：只认**已提交记录**派生出来的 evidence。
            map_known = cluster_ref.get("evidence_ids") or {}
            if str_evidence not in map_known:
                return 404, {"error": "not_found", "message": "evidence 不存在"}
            return 200, {"evidence_id": str_evidence,
                         "record_sha256": map_known[str_evidence]}
        if "/v1/lineage/capability" in str_url:
            # `lag_reads`：每次水位推进后，前 N 次 capability 读取仍返回"推进前"的旧值，
            # 模拟"已提交但 follower 尚未追平"。这让等待方**必须**再轮询一轮才能收敛，
            # 从而真实覆盖"轮询 + sleep"路径（且 sleep 走虚拟时钟，不会真等待）。
            n_true = int(cluster_ref["seq"])
            n_lag = int(cluster_ref.get("lag_reads", 0))
            n_visible = n_true
            if n_lag > 0:
                n_pending = int(cluster_ref.get("lag_pending", 0))
                if n_pending <= 0 and cluster_ref.get("lag_seen_seq") != n_true:
                    # 水位刚变化：开始一轮有限的滞后窗口。
                    cluster_ref["lag_seen_seq"] = n_true
                    cluster_ref["lag_pending"] = n_lag
                    n_pending = n_lag
                if n_pending > 0:
                    n_visible = n_true - 1
                    cluster_ref["lag_pending"] = n_pending - 1
            return 200, _cap(registration_seq=int(max(0, n_visible)),
                             index_watermark=int(max(0, n_visible)))
        if str_url.endswith("/v1/lineage/trace") or str_url.endswith("/v1/lineage/impact"):
            # 根必须**已由某次进入 SUCCEEDED 的导入登记**；否则 404（engine_lineage.cpp:2617）。
            # 这里不做任何"默认已登记"假设，也不在构造 payload 时预登记。
            str_direction = "impact" if str_url.endswith("/impact") else "trace"
            js_root = (js_body or {}).get("root") or {}
            set_roots = cluster_ref.get("registered_roots") or set()
            if json.dumps(js_root, sort_keys=True) not in set_roots:
                return 404, {"error": "not_found", "message": "根实体未登记"}
            str_query_id, js_report = _report_for_root(
                cluster_ref, str_direction, js_root, int(cluster_ref["seq"]))
            # 历史报告按 exact query_id 保存；后提交的报告用**新** query_id，绝不覆盖旧的。
            cluster_ref.setdefault("query_reports", {})[str_query_id] = js_report
            st, js_page = _seed_page_of(js_report, smoke.k_post_query_limit, "")
            return st, _seed_http_body(js_page, b_binary)
        if "/v1/lineage/queries/" in str_url and "/export" in str_url:
            # 导出同样按 **exact query_id** 作答，且内容取自该报告（固定快照）。
            str_wanted = str_url.split("/v1/lineage/queries/", 1)[1].split("/", 1)[0]
            js_src = (cluster_ref.get("query_reports") or {}).get(str_wanted)
            if js_src is None:
                return 404, {"error": "not_found", "message": "报告不存在"}
            if "format=csv" in str_url:
                # CSV 走 `_fetch_export_bytes`，那里**显式** b_binary=True 取原字节比较；
                # 导出的 CSV 本身就是字节正文，因此这里始终回 bytes。
                return 200, b"row_type,query_id\nnode,q\n"
            # JSON 信封与其它 JSON 路由同口径：由 `b_binary` 决定 bytes / dict。
            # `_fetch_history_report` **不**传 b_binary（=False），必须拿到 dict；
            # `_fetch_export_bytes` 传 True，拿到原始字节。否则前者会收到 bytes 而失败。
            js_export = {"report": {"query_id": js_src["query_id"],
                                    "report_sha256": js_src["report_sha256"]},
                         "report_sha256": js_src["report_sha256"],
                         "availability_overlay": {"checked_at": "t"}}
            return 200, _seed_http_body(js_export, b_binary)
        if "/v1/lineage/queries/" in str_url:
            v_parts = [str_part for str_part in str_url.split("?")[0].split("/") if str_part]
            str_wanted = v_parts[-1]
            js_recorded = (cluster_ref.get("query_reports") or {}).get(str_wanted)
            if js_recorded is not None:
                # GET 续页同样是 buildPage(report, sha, limit, cursor)：cursor 是四集合
                # 拼接后的绝对偏移（engine_lineage.cpp:393-438）。
                n_limit = _query_int_of(str_url, "limit", 50)
                str_cursor = _query_value_of(str_url, "cursor")
                st, js_page = _seed_page_of(js_recorded, n_limit, str_cursor)
                return st, _seed_http_body(js_page, b_binary)
            # 只按 **exact query_id** 提供已存报告；找不到就是 404，
            # 绝不回落到"任意一份报告"（那会让后提交覆盖/串台历史报告）。
            return 404, {"error": "not_found", "message": "报告不存在"}
        raise AssertionError(f"未预期的请求: {str_method} {str_url}")

    monkeypatch.setattr(smoke.cm, "http_request", _fake_http_request)




def _evidence_of_record(js_record):
    """按**记录身份**确定性派生 evidence_id（32 位小写十六进制）。

    同一条记录恒得同一 id，不同记录必得不同 id（`record_type` + `record_id` 全量参与），
    因此 items、边上的 `evidence_ids`、evidence GET 三处天然同源：
    "命中新记录的 evidence"可以被证伪，而不是靠共用常量。
    """
    str_material = f"{js_record['record_type']}|{js_record['record_id']}"
    return hashlib.sha256(str_material.encode()).hexdigest()[:32]


def _training_run_record_of_seed(js_seed):
    """取该 seed 里**真实**的 training_run 记录身份；没有则 None。"""
    for js_record in js_seed.get("v_records") or []:
        if js_record.get("record_type") == "training_run":
            return js_record
    return None


def _fact_record_id(js_training_run, str_tag):
    """真实 `_build_seed_package` 给 training_run 的 record_id 形状（脚本同一约定）。"""
    return f"{js_training_run['run_id']}/{str_tag}/training/r1"


def _fact_record_identity(js_training_run, str_tag, str_episode_id, js_checkpoint=None):
    """种子包产出的**真实记录身份**（对齐 `_build_seed_package` 的 records 形状）。

    - episode_summary：`record_id = robot-007/{tag}/attempt-001/summary/r1`；
    - training_run（可选）：`record_id = {run_id}/{tag}/training/r1`；只有 payload 的
      `initialization` 非 null 时解析器才产出 `initialized_from` 边，故在此一并记录。
    - checkpoint（可选）：把 initialized_from 的端点登记为 KNOWN，使 impact 可反查；
      `record_id = {checkpoint.run_id}/{tag}/checkpoint/r1`。
    """
    v_records = [{"record_type": "episode_summary",
                  "record_id": f"robot-007/{str_tag}/attempt-001/summary/r1",
                  # 该记录登记出来的就是请求里的 episode 根（导入成功后必被登记）。
                  "episode_id": str_episode_id,
                  "record_sha256": _K_SHA_A}]
    if js_training_run is not None:
        v_records.append({"record_type": "training_run",
                          "record_id": _fact_record_id(js_training_run, str_tag),
                          "record_sha256": _K_SHA_A})
    if js_checkpoint is not None:
        v_records.append({"record_type": "checkpoint",
                          "record_id": f"{js_checkpoint['run_id']}/{str_tag}/checkpoint/r1",
                          "record_sha256": _K_SHA_A})
    return v_records


def _commit_transfer(cluster_ref, str_transfer_id):
    """导入任务进入 SUCCEEDED 时**才**把事实提交进注册表（服务端语义）。

    `src/engine/engine_lineage.cpp:2612-2619`：报告只包含 `first_seq <= as_of` 且本代
    有效的事实；`registration_seq` 也只在导入成功后才推进。因此：
    - run 节点（training_run 的 subject）到此才登记；
    - checkpoint 仅在 `initialization` 非 null 时登记，并连同 `initialized_from` 边一起；
    - 未提交 / 未登记的反例保持 404（绝不默认放行）。
    """
    js_seed = (cluster_ref.get("seeds") or {}).get(str_transfer_id)
    if js_seed is None or js_seed.get("committed"):
        return
    js_seed["committed"] = True
    cluster_ref.setdefault("committed_seeds", []).append(str_transfer_id)
    # 已提交记录的 evidence 进入事实层：items / 边 / evidence GET 共用同一派生口径。
    # **不**受反例开关影响——evidence 属于"已提交事实"，与 root 登记是两件事。
    map_known = cluster_ref.setdefault("evidence_ids", {})
    for js_record in js_seed.get("v_records") or []:
        map_known[_evidence_of_record(js_record)] = js_record["record_sha256"]
    # episode 根：导入成功后**无条件**按实际记录登记（smoke:1241-1243 的 boot 报告根）。
    js_episode_root = {"kind": "episode", "id": js_seed["str_episode_id"]}
    cluster_ref.setdefault("registered_roots", set()).add(
        json.dumps(js_episode_root, sort_keys=True))
    js_training_run = js_seed.get("js_training_run")
    if js_training_run is None:
        return
    js_run_root = {"kind": "run", "id": js_training_run["run_id"]}
    b_suppressed = (json.dumps(js_run_root, sort_keys=True) in
                    (cluster_ref.get("suppressed_run_roots") or set()))
    if cluster_ref.get("suppress_all_run_roots"):
        b_suppressed = True
    if b_suppressed:
        # 反例开关：只抑制 **run** 根的登记（episode 与 evidence 已照常落盘），
        # 以便失败精确落在后续 run trace（smoke:1250）而不是更早的 boot 报告。
        return
    cluster_ref.setdefault("registered_roots", set()).add(
        json.dumps(js_run_root, sort_keys=True))
    js_init = js_training_run.get("initialization")
    if isinstance(js_init, dict):
        cluster_ref.setdefault("registered_roots", set()).add(
            json.dumps(js_init, sort_keys=True))
        # 边随 checkpoint 一起进入事实层（该 seed 的报告从此含 initialized_from）。
        js_seed["edge_at_commit"] = True


def _node_id_of_ref(js_ref):
    """以 ref 的**完整**规范化 JSON 派发 node id（不复刻服务端哈希，但要求无碰撞）。

    取 `json.dumps(sort_keys=True)` 的完整 sha256 前缀，而不是截断原始 JSON 串：
    `"{kind: checkpoint, run_id: ...}"` 这类共享前缀在截断时会把不同端点映射成同一 id，
    使"端点分别精确标识"失效。
    """
    str_material = json.dumps(js_ref, sort_keys=True, separators=(",", ":"))
    return "nid-" + hashlib.sha256(str_material.encode()).hexdigest()


def _report_for_root(cluster_ref, str_direction, js_root, n_seq):
    """按**已提交事实**为 root 构造一份报告，并分配独立的 query_id。

    与真实服务端一致：
    - trace 与 impact 是**不同的查询**，各有自己的 `query_id`（impact 必须以 `q2…`
      开头，不能沿用 trace 的 `q…`）；
    - 图内容只来自已提交事实：边只在某次导入提交了 `initialization` 后才出现；
    - 边上 `evidence_ids` 取该记录**真实的** evidence；
    - 同一 (root, direction, 已提交事实) 反复查询得到**同一** query_id（报告可重复读），
      但不同方向/不同事实集一定是不同 query_id，后提交不会覆盖历史报告。
    """
    v_committed = [cluster_ref["seeds"][str_transfer] for str_transfer
                   in (cluster_ref.get("committed_seeds") or [])]
    js_run_root = None
    v_ckpt_refs = []
    v_edges = []
    # **遍历该 run 的全部已提交记录**，不因第一条同 run 记录提早 break：
    # boot 记录（initialization=null）与随后的 failover 记录共享同一个 run_id，
    # 只有后者才产出 initialized_from 边。真实服务端也是按 as_of 收集全部事实
    # （engine_lineage.cpp:2612-2619），不是"取第一条"。
    for js_seed in v_committed:
        js_training_run = js_seed.get("js_training_run")
        if js_training_run is None:
            continue
        js_this_run = {"kind": "run", "id": js_training_run["run_id"]}
        js_init = js_training_run.get("initialization")
        js_record = _training_run_record_of_seed(js_seed)
        if js_record is None:
            continue
        # evidence 由**该记录身份**派生：edges 与 items/evidence GET 同源。
        str_evidence = _evidence_of_record(js_record)
        if str_direction == "trace":
            if js_root != js_this_run:
                continue
            js_run_root = js_this_run
            if isinstance(js_init, dict):
                v_ckpt_refs.append(js_init)
                v_edges.append({"relation_id": f"rel-{str_evidence[:12]}",
                                "type": "initialized_from",
                                "from_node_id": _node_id_of_ref(js_this_run),
                                "to_node_id": _node_id_of_ref(js_init),
                                "evidence_ids": [str_evidence]})
            continue
        # impact：以 checkpoint 为根，反查产出它的那条 training_run。
        if not isinstance(js_init, dict) or js_root != js_init:
            continue
        js_run_root = js_this_run
        v_ckpt_refs.append(js_init)
        v_edges.append({"relation_id": f"rel-{str_evidence[:12]}",
                        "type": "initialized_from",
                        "from_node_id": _node_id_of_ref(js_this_run),
                        "to_node_id": _node_id_of_ref(js_init),
                        "evidence_ids": [str_evidence]})
    v_nodes = [{"node_id": _node_id_of_ref(js_root), "ref": js_root, "state": "KNOWN"}]
    for js_other in [js_run_root] + v_ckpt_refs:
        if isinstance(js_other, dict) and js_other != js_root:
            v_nodes.append({"node_id": _node_id_of_ref(js_other), "ref": js_other,
                            "state": "KNOWN"})
    # query_id 由 (direction, root, 已提交事实) 决定：impact 前缀固定 `q2`，与 trace 区分。
    # 不同方向/不同事实集必得不同 id；同一查询重复读仍是同一份报告。
    str_prefix = _K_IMPACT_QUERY_PREFIX if str_direction == "impact" else "q"
    str_seed = json.dumps({"direction": str_direction, "root": js_root,
                           "committed": [js_c["str_tag"] for js_c in v_committed],
                           "seq": n_seq}, sort_keys=True)
    str_query_id = (str_prefix + hashlib.sha256(str_seed.encode()).hexdigest())[:32]
    js_report = {"query_id": str_query_id, "report_sha256": "d" * 64, "root": js_root,
                 "direction": "IMPACT" if str_direction == "impact" else "TRACE",
                 "as_of_registration_seq": n_seq,
                 "counts": {"nodes": len(v_nodes), "edges": len(v_edges),
                            "gaps": 0, "impacts": 0},
                 "nodes": v_nodes, "edges": v_edges, "gaps": [], "impacts": []}
    return str_query_id, js_report


def _install_main(monkeypatch, tmp_path, v_events, cluster_ref):
    path_bin = tmp_path / "storage-server"
    path_bin.write_text("#!/bin/sh\nexit 0\n")
    path_bin.chmod(0o755)
    monkeypatch.setenv("SP_TEST_SERVER_BIN", str(path_bin))
    monkeypatch.setattr(smoke, "_retain_dir", lambda path_root: None)
    monkeypatch.setattr(smoke.sp_server, "server_bin", lambda *a, **k: path_bin)
    monkeypatch.setattr(smoke.subprocess, "run", lambda *a, **k: None)
    # 真实 `_build_seed_package` 会走 StorageClient 上传（真网络），编排测试必须桩掉。
    # 签名必须与脚本一致（含 `js_training_run` / `js_checkpoint`）：`_seed_lineage`
    # 以关键字传入它们。
    # 桩只**记录**本次 transfer 的真实身份（records/record_id + training_run 的
    # initialization ref），**不**在此登记任何 root——登记只发生在导入 SUCCEEDED 时
    # （`_commit_transfer`），与服务端"导入成功才落盘/才推进水位"一致。
    def _seed_package_stub(cluster, map_headers, str_tag, str_episode_id, str_node,
                           js_training_run=None, js_checkpoint=None):
        str_transfer_id = f"transfer-failover-{str_tag}"
        cluster_ref.setdefault("seeds", {})[str_transfer_id] = {
            "str_tag": str_tag, "str_node": str_node,
            # 保存**实际**传入的 episode id：服务端导入成功后 episode 必被登记，
            # `main` 随后就从这个 episode 根做 trace（smoke:1241-1243）。
            "str_episode_id": str_episode_id,
            "js_training_run": js_training_run,
            "js_checkpoint": js_checkpoint,
            "v_records": None, "committed": False}
        js_seed = cluster_ref["seeds"][str_transfer_id]
        js_seed["v_records"] = _fact_record_identity(js_training_run, str_tag, str_episode_id,
                                                     js_checkpoint)
        return {"transfer_id": str_transfer_id, "source_ref": {}}

    monkeypatch.setattr(smoke, "_build_seed_package", _seed_package_stub)
    monkeypatch.setattr(smoke.tempfile, "mkdtemp",
                        lambda **k: str(tmp_path / "run"))
    (tmp_path / "run").mkdir(exist_ok=True)

    def _make_cluster(path_root, path_bin_arg):
        fake = _FakeClusterOrchestration(path_root, path_bin_arg)
        cluster_ref["cluster"] = fake
        cluster_ref["requests"] = fake.v_requests
        return fake

    monkeypatch.setattr(smoke.cm, "Cluster", _make_cluster)
    # 不再包装 `_mk_training_run_payload`：**构造 payload 不等于登记事实**。
    # run/checkpoint/边只在导入任务进入 SUCCEEDED 时由 `_commit_transfer` 登记，
    # 因此"换主前边尚不存在"与"未登记 root 必 404"都是真实语义，而不是靠 spy 假装。
    _orchestration_http(monkeypatch, cluster_ref, v_events)
    # 只替换脚本模块自己的 time 引用：等待类判据用虚拟时间推进，绝不真等 60 秒。
    cluster_ref["clock"] = _install_fake_clock(monkeypatch)
    return cluster_ref


def test_main_enables_once_and_seeds_twice(monkeypatch, tmp_path):
    """编排：功能只启用一次；两次导入（boot/failover）各自 SUCCEEDED 并推进水位。"""
    v_events: list = []
    cluster_ref: dict = {}
    _install_main(monkeypatch, tmp_path, v_events, cluster_ref)
    n_code = smoke.main()
    assert n_code == 0, f"预期成功，实际 {n_code}"
    v_urls = [js_event.get("url", "") for js_event in v_events
              if js_event.get("kind") == "request"]
    v_enable = [str_url for str_url in v_urls if "/admin/features/lineage" in str_url]
    assert len(v_enable) == 1, f"启用接口必须恰好调用一次，实际 {len(v_enable)}"
    v_import_posts = [str_url for str_url in v_urls
                      if str_url.endswith("/v1/lineage/imports")]
    assert len(v_import_posts) == 2, f"应发生两次导入，实际 {len(v_import_posts)}"

    # 关键状态变化：两次导入各推高一次水位（7 → 8 → 9），且只由 SUCCEEDED 触发。
    v_succeeded = [js_event for js_event in v_events
                   if js_event.get("kind") == "import_succeeded"]
    assert len(v_succeeded) == 2, v_succeeded
    assert [js_event["seq"] for js_event in v_succeeded] == [8, 9], v_succeeded
    assert cluster_ref["seq"] == 9, cluster_ref["seq"]
    # 每次成功导入只推进一次（重复 GET 不得重复推高）。
    assert len(cluster_ref["done_imports"]) == 2, cluster_ref["done_imports"]


def test_main_wait_uses_fake_clock_not_real_time(monkeypatch, tmp_path):
    """等待类判据走虚拟时间：故意让首次读取落后，必须真走等待且虚拟时钟推进。"""
    import time as real_time

    v_events: list = []
    cluster_ref: dict = {}
    _install_main(monkeypatch, tmp_path, v_events, cluster_ref)
    # 安排"水位刚推进后，前若干次 capability 读取仍未追平"：这样 main 必然进入轮询等待，
    # 而不是首次即收敛——否则这条用例根本没覆盖等待路径。
    cluster_ref["lag_reads"] = 3
    d_started = real_time.monotonic()
    assert smoke.main() == 0
    d_elapsed = real_time.monotonic() - d_started
    # 桩已推进水位，等待应在有限轮内收敛；这里只防"真等 60s"回归。
    assert d_elapsed < 20.0, f"编排测试真等了 {d_elapsed:.1f}s，说明假时钟未生效"
    obj_clock = cluster_ref["clock"]
    # 关键：虚拟时钟必须真的前进过，且至少发生过一次轮询 sleep —— 证明"等待路径"被覆盖。
    assert obj_clock.monotonic() > 0.0, "虚拟时钟没有前进，等待路径未被覆盖"
    assert obj_clock.v_sleeps, "没有发生任何轮询等待，收敛判定过于理想化"
    assert all(d_sleep > 0.0 for d_sleep in obj_clock.v_sleeps), obj_clock.v_sleeps
    # 也确实发生过"落后 → 追平"的状态变化。
    assert cluster_ref["seq"] == 9, cluster_ref["seq"]


def test_main_fails_fast_when_seq_never_advances(monkeypatch, tmp_path):
    """反例：导入成功但不推进水位时，等待必须**快速失败**且不真等满 60 秒。"""
    import time as real_time

    v_events: list = []
    cluster_ref: dict = {}
    _install_main(monkeypatch, tmp_path, v_events, cluster_ref)
    # 让水位永远停在 7：模拟"导入 SUCCEEDED 但登记未推进"的异常现场。
    cluster_ref["frozen_seq"] = True
    monkeypatch.setattr(smoke, "_seed_lineage",
                        lambda cluster, map_headers, str_tag, str_node, js_training_run=None:
                        ({"import_id": f"import-{str_tag}", "state": "SUCCEEDED"},
                         [{"record_sha256": "a" * 64, "evidence_id": "b" * 32}]))
    d_started = real_time.monotonic()
    n_code = smoke.main()
    d_elapsed = real_time.monotonic() - d_started
    assert n_code == 1, f"水位不推进必须失败，实际 {n_code}"
    assert d_elapsed < 20.0, f"失败路径真等了 {d_elapsed:.1f}s，假时钟未覆盖失败路径"


def test_main_requests_never_target_stopped_leader_after_failover(monkeypatch, tmp_path):
    """旧 Leader=node-1：它被停机期间，任何请求都不得再指向 node-1。"""
    v_events: list = []
    cluster_ref: dict = {}
    _install_main(monkeypatch, tmp_path, v_events, cluster_ref)
    assert smoke.main() == 0

    # 按时间线走：node-1 停在 stop 之后、start 之前属于"不可用窗口"。
    b_down = False
    v_offline_hits: list[str] = []
    for js_event in v_events:
        str_kind = js_event.get("kind")
        if str_kind == "stop" and js_event.get("node") == "node-1":
            b_down = True
            continue
        if str_kind == "start" and js_event.get("node") == "node-1":
            b_down = False
            continue
        if str_kind == "request" and b_down and js_event.get("node") == "node-1":
            v_offline_hits.append(js_event.get("url", ""))
    assert not v_offline_hits, f"node-1 停机期间仍被请求: {v_offline_hits}"

    # 第二次（换主后）导入必须落在存活节点上，且不再是 node-1。
    v_import_nodes = [js_event["node"] for js_event in v_events
                      if js_event.get("kind") == "request"
                      and js_event.get("url", "").endswith("/v1/lineage/imports")]
    assert v_import_nodes == ["node-1", "node-2"], v_import_nodes

    # 严格全员门控：旧 Leader 回归事件必须早于第二次导入。缺少已确认成员容量时
    # 不得提交写，更不能把离线期间的读通过冒充成写入成功。
    b_rejoined = False
    v_import_after_rejoin = []
    for js_event in v_events:
        if js_event.get("kind") == "start" and js_event.get("node") == "node-1":
            b_rejoined = True
        elif (js_event.get("kind") == "request"
              and js_event.get("url", "").endswith("/v1/lineage/imports")):
            v_import_after_rejoin.append(b_rejoined)
    assert v_import_after_rejoin == [False, True], v_import_after_rejoin


def test_main_rejects_old_leader_reacquiring_after_restart(monkeypatch, tmp_path):
    """旧 Leader 重启后若重新当选，换主要求的"新 Leader 仍 distinct"即失效，必须失败。"""
    v_events: list = []
    cluster_ref: dict = {}

    def _wait_leader(self, v_nodes, n_timeout: float = 90.0):
        # 停机时 v_rest 不含 node-1 → 报 node-2；重启后全集群含 node-1 且未停机 →
        # 模拟旧 Leader 复位。main 必须拒绝这种"换主后又回到旧 Leader"的结果。
        if "node-1" in v_nodes and "node-1" not in self.v_stopped:
            return "node-1"
        return "node-2"

    monkeypatch.setattr(_FakeClusterOrchestration, "wait_leader", _wait_leader)
    _install_main(monkeypatch, tmp_path, v_events, cluster_ref)
    assert smoke.main() == 1


def test_main_stops_cluster_even_if_bootstrap_user_fails(monkeypatch, tmp_path):
    """bootstrap 阶段失败：外层 finally 仍须 stop_all（不漏 Popen）。"""
    v_events: list = []
    cluster_ref: dict = {}
    _install_main(monkeypatch, tmp_path, v_events, cluster_ref)

    def _boom(*args, **kwargs):
        raise RuntimeError("bootstrap-user 失败")

    monkeypatch.setattr(smoke.subprocess, "run", _boom)
    n_code = smoke.main()
    assert n_code == 1
    assert "stop_all" in cluster_ref["requests"], cluster_ref["requests"]


# ---------------------------------------------------------------------------
# 9) F1：分页完整性 / 导出固定内容 / 新边可达（全部纯 mock）
# ---------------------------------------------------------------------------


def _meta(n_nodes=1, n_edges=1, n_gaps=0):
    """单页元数据；缺省 counts 与"1 个 node + 1 条 edge"的页片段相符。

    `_install_pages` 按真实 `buildPage` 切片，末页收口会比对 counts 分项和，
    因此缺省值必须与实际行数一致（否则会把"想验证的判据"掩盖成收口失败）。
    """
    return {"query_id": "q" * 32, "report_sha256": "d" * 64,
            "as_of_registration_seq": 9,
            "counts": {"nodes": n_nodes, "edges": n_edges, "gaps": n_gaps, "impacts": 0}}


def _install_pages(monkeypatch, v_pages, v_urls=None):
    """按**真实 `buildPage` 语义**回页：`cursor` 是四集合拼接后的绝对偏移，不是下标。

    `src/engine/engine_lineage.cpp:393-438`：`nEnd=min(offset+limit,nTotal)`，切片跨
    集合连续推进。`v_pages` 是若干**页片段**（各自带四集合片段，可带自己的
    `next_cursor`/`has_next_page` 用于负例）；本 fake 把它们按顺序拼成一份完整报告，
    再按 URL 里的 `limit`/`cursor` 切片返回——因此"页片段边界"与"真实偏移步长"
    是两个独立概念，负例才能如实表达"步长错"而不被下标语义掩盖。

    `counts` 口径与真实服务端一致：由**整份报告**的行数分项得出（`js_meta["counts"]`
    若显式给出则以它为准，用于制造 counts 不符的负例）。
    """
    v_doc = {str_key: [] for str_key in smoke.k_page_row_keys}
    for js_page in v_pages:
        for str_key in smoke.k_page_row_keys:
            v_doc[str_key].extend(js_page.get(str_key) or [])
    # 只有"片段里根本没有 counts 键"才生成服务端口径的合法 counts；
    # 显式 `None` / 缺字段 / 错形状都原样保留，交由完整性判据如实报错（不得归一）。
    js_counts_head = v_pages[0].get("counts", _K_UNSET)
    if js_counts_head is _K_UNSET:
        js_counts_head = {str_key: len(v_doc[str_key]) for str_key in smoke.k_page_row_keys}
    js_doc = {"query_id": v_pages[0]["query_id"],
              "report_sha256": v_pages[0]["report_sha256"],
              "as_of_registration_seq": v_pages[0]["as_of_registration_seq"],
              "counts": js_counts_head,
              "nodes": v_doc["nodes"], "edges": v_doc["edges"],
              "gaps": v_doc["gaps"], "impacts": v_doc["impacts"]}

    def _fake_http_request(str_method, str_url, js_body=None, map_headers=None,
                           timeout=30, b_binary=False, by_raw=None):
        if v_urls is not None:
            v_urls.append(str_url)
        n_limit = _query_int_of(str_url, "limit", 50)
        str_cursor = _query_value_of(str_url, "cursor")
        # 先按真实偏移切片拿到"应当"返回的那一段（文档层，未包装）。
        st, js_sliced = _seed_page_of(js_doc, n_limit, str_cursor)
        if st != 200:
            return st, _seed_http_body(js_sliced, b_binary)
        js_actual = dict(js_sliced)
        # 页片段可覆盖本页内容与翻页标记（负例用：错位 cursor / 多余行 / 末页未收口）。
        n_offset = int(str_cursor) if str_cursor.isdigit() else 0
        n_base = 0
        js_overlay = None
        for js_page in v_pages:
            n_size = sum(len(js_page.get(str_key) or []) for str_key in smoke.k_page_row_keys)
            if n_base <= n_offset < n_base + n_size:
                js_overlay = js_page
                break
            n_base += n_size
        if js_overlay is not None:
            for str_key in smoke.k_page_row_keys:
                if str_key in js_overlay:
                    js_actual[str_key] = list(js_overlay[str_key])
            if "next_cursor" in js_overlay:
                js_actual["next_cursor"] = js_overlay["next_cursor"]
            if "has_next_page" in js_overlay:
                js_actual["has_next_page"] = js_overlay["has_next_page"]
            for str_key in ("query_id", "report_sha256", "as_of_registration_seq", "counts",
                            "root"):
                if str_key in js_overlay and js_overlay[str_key] is not None:
                    js_actual[str_key] = js_overlay[str_key]
        return 200, _seed_http_body(js_actual, b_binary)

    monkeypatch.setattr(smoke.cm, "http_request", _fake_http_request)


def test_read_all_pages_concatenates_and_verifies(monkeypatch):
    """limit=1 逐页读到终页：各集合行数齐全、游标前进、元信息一致。

    cursor 步长按 `buildPage` 的实际偏移算术（engine_lineage.cpp:393-438）：
    每页 1 行、`next_cursor` 恰好等于已翻出的行数（1、2），末页收口到 counts 分项和 3。
    """
    js_meta = {"query_id": "q" * 32, "report_sha256": "d" * 64,
               "as_of_registration_seq": 9,
               "counts": {"nodes": 2, "edges": 1, "gaps": 0, "impacts": 0}}
    v_pages = [
        _page(js_meta, v_nodes=[{"node_id": "a"}], js_next_cursor="1", b_has_next=True),
        _page(js_meta, v_nodes=[{"node_id": "b"}], js_next_cursor="2", b_has_next=True),
        _page(js_meta, v_edges=[{"relation_id": "r1"}]),
    ]
    _install_pages(monkeypatch, v_pages)
    map_rows, js_out_meta = smoke._read_all_report_pages(
        _FakeCluster(), {}, "n1", "q" * 32, 1)
    assert [js_row["node_id"] for js_row in map_rows["nodes"]] == ["a", "b"]
    assert [js_row["relation_id"] for js_row in map_rows["edges"]] == ["r1"]
    smoke._assert_pages_complete(map_rows, js_out_meta, "limit=1")


def test_pages_keep_gaps_with_node_id_separate_from_nodes(monkeypatch):
    """真实 Schema 的 query_gap **必带 node_id**（可 null）；分类必须来自集合名。

    `docs/contracts/lineage-v1.schema.json:4739-4777` 要求 query_gap 的
    node_id/evidence_id/code/message 四字段齐全，node_id 可为 null。按字段形状推断分类
    会把带 node_id 的 gap 误算成 node，导致合法报告假失败。
    """
    js_meta = {"query_id": "q" * 32, "report_sha256": "d" * 64,
               "as_of_registration_seq": 9,
               "counts": {"nodes": 1, "edges": 0, "gaps": 2, "impacts": 0}}
    js_gap_with_node = {"node_id": "0123456789abcdef0123456789abcdef",
                        "evidence_id": None, "code": "REFERENCE_MISSING",
                        "message": "字段缺失"}
    js_gap_null_node = {"node_id": None, "evidence_id": "b" * 32,
                        "code": "GLOBAL_GAP", "message": "整体缺口"}
    _install_pages(monkeypatch, [_page(js_meta, v_nodes=[{"node_id": "a"}],
                                       v_gaps=[js_gap_with_node, js_gap_null_node])])
    map_rows, js_out_meta = smoke._read_all_report_pages(
        _FakeCluster(), {}, "n1", "q" * 32, 50)
    assert len(map_rows["nodes"]) == 1, "带 node_id 的 gap 不得被算成 node"
    assert len(map_rows["gaps"]) == 2
    smoke._assert_pages_complete(map_rows, js_out_meta, "gap 分类")


def test_gap_node_id_null_and_node_share_name_are_not_duplicates_across_classes():
    """跨类同值不算重复：同一 node_id 可同时出现在 nodes 与 gaps 里。"""
    str_nid = "0123456789abcdef0123456789abcdef"
    map_rows = {"nodes": [{"node_id": str_nid, "ref": {"kind": "run", "id": "r"},
                           "state": "KNOWN"}],
                "edges": [],
                "gaps": [{"node_id": str_nid, "evidence_id": None,
                          "code": "GAP", "message": "m"}],
                "impacts": []}
    js_meta = {"counts": {"nodes": 1, "edges": 0, "gaps": 1, "impacts": 0}}
    smoke._assert_pages_complete(map_rows, js_meta, "跨类同值")


def test_read_all_pages_rejects_non_advancing_cursor(monkeypatch):
    """游标不前进（重复页）：必须失败，不能静默重复拼接。"""
    js_meta = _meta()
    v_pages = [
        # 首页必须真的翻出一行（按偏移步长），否则会先撞"步长不符"而不是"游标不前进"。
        _page(js_meta, v_nodes=[{"node_id": "a"}], js_next_cursor="0", b_has_next=True),
        _page(js_meta, v_nodes=[{"node_id": "a"}], js_next_cursor="0", b_has_next=True),
    ]
    _install_pages(monkeypatch, v_pages)
    with pytest.raises(RuntimeError) as exc_info:
        smoke._read_all_report_pages(_FakeCluster(), {}, "n1", "q" * 32, 1)
    assert "游标" in str(exc_info.value)


def test_read_all_pages_rejects_query_id_drift(monkeypatch):
    """续页 query_id 漂移：必须在**身份校验**阶段失败（早于步长/收口判定）。"""
    js_meta = _meta()
    js_bad = dict(_page(js_meta, v_nodes=[{"node_id": "b"}]), query_id="z" * 32)
    _install_pages(monkeypatch, [_page(js_meta, v_nodes=[{"node_id": "a"}],
                                       js_next_cursor="1", b_has_next=True), js_bad])
    with pytest.raises(RuntimeError) as exc_info:
        smoke._read_all_report_pages(_FakeCluster(), {}, "n1", "q" * 32, 1)
    assert "query_id" in str(exc_info.value)


def test_read_all_pages_rejects_report_sha_drift(monkeypatch):
    """续页 report_sha256 漂移：必须在**身份校验**阶段失败。"""
    js_meta = _meta()
    js_bad = dict(_page(js_meta, v_nodes=[{"node_id": "b"}]), report_sha256="e" * 64)
    _install_pages(monkeypatch, [_page(js_meta, v_nodes=[{"node_id": "a"}],
                                       js_next_cursor="1", b_has_next=True), js_bad])
    with pytest.raises(RuntimeError) as exc_info:
        smoke._read_all_report_pages(_FakeCluster(), {}, "n1", "q" * 32, 1)
    assert "report_sha256" in str(exc_info.value)


def test_read_all_pages_rejects_bad_cursor_shape(monkeypatch):
    """has_next_page=true 但 next_cursor 非十进制：必须失败。"""
    js_meta = _meta()
    _install_pages(monkeypatch, [_page(js_meta, v_nodes=[{"node_id": "a"}],
                                       js_next_cursor="not-a-number", b_has_next=True)])
    with pytest.raises(RuntimeError) as exc_info:
        smoke._read_all_report_pages(_FakeCluster(), {}, "n1", "q" * 32, 1)
    assert "next_cursor" in str(exc_info.value)


def test_read_all_pages_rejects_last_page_with_cursor(monkeypatch):
    js_meta = _meta()
    _install_pages(monkeypatch, [_page(js_meta, v_nodes=[{"node_id": "a"}],
                                       js_next_cursor="5", b_has_next=False)])
    with pytest.raises(RuntimeError) as exc_info:
        smoke._read_all_report_pages(_FakeCluster(), {}, "n1", "q" * 32, 1)
    assert "末页" in str(exc_info.value)


def test_assert_pages_complete_rejects_empty(monkeypatch):
    """空集合不得假通过。"""
    map_empty = {str_key: [] for str_key in smoke.k_page_row_keys}
    with pytest.raises(RuntimeError) as exc_info:
        smoke._assert_pages_complete(map_empty, _meta(), "x")
    assert "空" in str(exc_info.value)


def test_assert_pages_complete_allows_repeated_gap_rows():
    """合法重复：Schema 的 nodes/edges/gaps/impacts **都没有 uniqueItems**
    （lineage-v1.schema.json:5024-5050），且 gaps 是逐条 push
    （lineage_query.cpp:625），多个事实可累积出全字段相同的 gap。
    因此完全相同的一对 gap 必须被接受——不得自造唯一性约束。
    """
    js_gap = {"node_id": None, "evidence_id": None, "code": "GAP", "message": "同一条"}
    map_rows = {"nodes": [], "edges": [], "gaps": [js_gap, dict(js_gap)], "impacts": []}
    js_meta = {"counts": {"nodes": 0, "edges": 0, "gaps": 2, "impacts": 0}}
    smoke._assert_pages_complete(map_rows, js_meta, "合法重复 gap")


def test_assert_pages_complete_allows_repeated_node_rows():
    """同样地，两个全字段相同的 node 行也不得被判成"分页重复页"。"""
    js_node = {"node_id": "a", "ref": {"kind": "run", "id": "r"}, "state": "KNOWN"}
    map_rows = {"nodes": [js_node, dict(js_node)], "edges": [], "gaps": [], "impacts": []}
    js_meta = {"counts": {"nodes": 2, "edges": 0, "gaps": 0, "impacts": 0}}
    smoke._assert_pages_complete(map_rows, js_meta, "合法重复 node")


def test_assert_pages_complete_rejects_count_mismatch():
    """集合行数与 counts 分项不符（漏页/重页）：必须失败。"""
    map_rows = {"nodes": [{"node_id": "a"}], "edges": [], "gaps": [], "impacts": []}
    js_meta = _meta(n_nodes=2, n_edges=0)
    with pytest.raises(RuntimeError) as exc_info:
        smoke._assert_pages_complete(map_rows, js_meta, "x")
    assert "counts" in str(exc_info.value)


def _install_export(monkeypatch, by_csv, by_json, n_status=200):
    def _fake_http_request(str_method, str_url, js_body=None, map_headers=None,
                           timeout=30, b_binary=False, by_raw=None):
        if n_status != 200:
            return n_status, b""
        if "format=csv" in str_url:
            return 200, by_csv
        return 200, by_json

    monkeypatch.setattr(smoke.cm, "http_request", _fake_http_request)


def test_export_compare_passes_on_identical_csv_and_json(monkeypatch):
    import json as js_module
    by_csv = b"row_type,query_id\nnode,q\n"
    js_json = {"report": {"query_id": "q" * 32}, "report_sha256": "d" * 64,
               "availability_overlay": {"checked_at": "t1"}}
    by_json = js_module.dumps(js_json).encode()
    js_baseline = {"csv": by_csv, "report_sha256": "d" * 64,
                   "json": smoke._strip_dynamic_overlay(js_json)}
    # 只改动态 overlay：JSON 比较必须通过。
    js_json2 = dict(js_json, availability_overlay={"checked_at": "t2"})
    _install_export(monkeypatch, by_csv, js_module.dumps(js_json2).encode())
    smoke._compare_export_against_baseline(_FakeCluster(), {}, ["n1"], "q" * 32, js_baseline)


def test_export_compare_rejects_csv_byte_drift(monkeypatch):
    import json as js_module
    js_json = {"report": {"query_id": "q" * 32}, "report_sha256": "d" * 64,
               "availability_overlay": {"checked_at": "t1"}}
    js_baseline = {"csv": b"row_type,query_id\nnode,q\n", "report_sha256": "d" * 64,
                   "json": smoke._strip_dynamic_overlay(js_json)}
    # CSV 差一个字节（且不是 overlay 能解释的）：必须失败。
    _install_export(monkeypatch, b"row_type,query_id\nnode,X\n",
                    js_module.dumps(js_json).encode())
    with pytest.raises(RuntimeError) as exc_info:
        smoke._compare_export_against_baseline(_FakeCluster(), {}, ["n1"], "q" * 32, js_baseline)
    assert "CSV" in str(exc_info.value)


def test_export_compare_rejects_json_report_sha_drift(monkeypatch):
    import json as js_module
    js_json = {"report": {"query_id": "q" * 32}, "report_sha256": "d" * 64}
    js_baseline = {"csv": b"x", "report_sha256": "d" * 64,
                   "json": smoke._strip_dynamic_overlay(js_json)}
    js_json2 = dict(js_json, report_sha256="e" * 64)
    _install_export(monkeypatch, b"x", js_module.dumps(js_json2).encode())
    with pytest.raises(RuntimeError) as exc_info:
        smoke._compare_export_against_baseline(_FakeCluster(), {}, ["n1"], "q" * 32, js_baseline)
    assert "report_sha256" in str(exc_info.value)


def test_export_compare_rejects_non_200(monkeypatch):
    _install_export(monkeypatch, b"x", b"{}", n_status=404)
    js_baseline = {"csv": b"x", "report_sha256": "d" * 64, "json": {}}
    with pytest.raises(RuntimeError) as exc_info:
        smoke._compare_export_against_baseline(_FakeCluster(), {}, ["n1"], "q" * 32, js_baseline)
    assert "404" in str(exc_info.value)


# ---- 新边：正负用例 -------------------------------------------------------

k_run_ref = {"kind": "run", "id": "train-1"}
k_ckpt_ref = {"kind": "checkpoint", "run_id": "base-1", "attempt_id": "a0",
              "step": 10, "digest": "f" * 64}


def _report_with_edge(str_type="initialized_from", v_evidence=("b" * 32,),
                      str_from="node-run", str_to="node-ckpt"):
    return {"query_id": "q" * 32, "report_sha256": "d" * 64, "root": k_run_ref,
            "nodes": [{"node_id": str_from, "ref": k_run_ref, "state": "KNOWN"},
                      {"node_id": str_to, "ref": k_ckpt_ref, "state": "KNOWN"}],
            "edges": [{"relation_id": "rel-1", "type": str_type,
                       "from_node_id": str_from, "to_node_id": str_to,
                       "evidence_ids": list(v_evidence)}],
            "gaps": [], "impacts": [], "counts": {"nodes": 2, "edges": 1, "gaps": 0,
                                                  "impacts": 0}}


def test_assert_edge_present_accepts_correct_edge():
    js_edge = smoke._assert_edge_present(_report_with_edge(), "initialized_from",
                                         "node-run", "node-ckpt", "t")
    assert js_edge["evidence_ids"] == ["b" * 32]


def test_assert_edge_present_rejects_wrong_direction():
    """方向错（run/checkpoint 对调）不得被当成同一条边。"""
    js_report = _report_with_edge(str_from="node-ckpt", str_to="node-run")
    with pytest.raises(RuntimeError) as exc_info:
        smoke._assert_edge_present(js_report, "initialized_from", "node-run", "node-ckpt", "t")
    assert "缺少" in str(exc_info.value)


def test_assert_edge_present_rejects_empty_evidence():
    with pytest.raises(RuntimeError) as exc_info:
        smoke._assert_edge_present(_report_with_edge(v_evidence=()), "initialized_from",
                                   "node-run", "node-ckpt", "t")
    assert "evidence_ids" in str(exc_info.value)


def test_assert_edge_present_rejects_bad_evidence_id():
    with pytest.raises(RuntimeError) as exc_info:
        smoke._assert_edge_present(_report_with_edge(v_evidence=("not-hex",)),
                                   "initialized_from", "node-run", "node-ckpt", "t")
    assert "非法" in str(exc_info.value)


def test_find_edge_rejects_duplicates():
    js_report = _report_with_edge()
    js_report["edges"].append(dict(js_report["edges"][0], relation_id="rel-2"))
    with pytest.raises(RuntimeError) as exc_info:
        smoke._find_edge(js_report, "initialized_from", "node-run", "node-ckpt")
    assert "重复" in str(exc_info.value)


def test_assert_edge_absent_requires_successful_report():
    """404/查询失败的报告不得用来证明"无边"。"""
    with pytest.raises(RuntimeError) as exc_info:
        smoke._assert_edge_absent({"error": "not_found"}, "initialized_from", "a", "b", "t")
    assert "不能用它证明" in str(exc_info.value)


def test_assert_edge_absent_passes_when_edge_missing():
    js_report = {"query_id": "q" * 32, "report_sha256": "d" * 64,
                 "nodes": [{"node_id": "node-run", "ref": k_run_ref}], "edges": []}
    smoke._assert_edge_absent(js_report, "initialized_from", "node-run", "node-ckpt", "t")


def test_root_node_id_reads_from_report_not_hash():
    """根节点 id 取自报告本身；不依赖测试端复刻 nodeId 哈希。"""
    assert smoke._root_node_id(_report_with_edge()) == "node-run"


def test_node_id_by_ref_returns_none_when_missing():
    assert smoke._node_id_by_ref(_report_with_edge(), {"kind": "run", "id": "other"}) is None


def _install_paged_query_fake(monkeypatch, js_trace_report, js_impact_report=None,
                              v_trace_pages=None, v_impact_pages=None,
                              fn_evidence=None, fn_first_get=None):
    """装一个同时满足 POST / GET 续页的假 HTTP，语义对齐真实 `buildPage`。

    服务端事实（`src/engine/engine_lineage.cpp`）：
    - `:2732-2736` POST 返回 `buildPage(report, sha, kDefaultQueryLimit=50, "", ...)`；
    - `:2780-2786` GET 返回 `buildPage(blob, record.report_sha256, limit, cursor)`；
    - `:393-438` cursor 是四集合拼接后的绝对偏移，`nEnd=min(offset+limit,nTotal)`；
    - `:2612-2619` 报告页总带 `root`（= 查询根）。

    因此本 fake：
    - POST 与非 cursor GET 返回**同一份**首页切片（原始字节），`_create_trace_report`
      会逐字段比对它们（只剔除动态 overlay）；
    - `v_trace_pages`/`v_impact_pages` 给出后按真实偏移切片（顺序对齐、跨集合连续），
      使"根/边只在后页"成为符合服务端规则的合法场景；否则把报告视作单页；
    - `counts` 由**整份报告**的行数分项算出（service 口径），避免 mock 自相矛盾；
    - `b_binary=True` 回 bytes，False 回 dict——与 `cm.http_request` 一致；
    - `fn_first_get(js_doc, n_limit=, str_cursor=, str_kind="POST"|"GET")` 可覆盖
      "POST 或非 cursor GET"的响应（首页漂移 / 元数据漂移负例），`str_kind` 让负例
      只污染需要的这一侧。
    """
    def _pages_of(js_report):
        # **缺省** counts（键不存在）时由 `_doc_of` 生成服务端口径的合法 counts；
        # 显式给出（含 None / 缺字段）时原样保留，交给完整性判据如实报错。
        js_page_counts = _K_UNSET
        if "counts" in js_report:
            js_page_counts = js_report["counts"]
        return [{"query_id": js_report["query_id"],
                 "report_sha256": js_report["report_sha256"],
                 "as_of_registration_seq": js_report.get("as_of_registration_seq", 9),
                 "counts": js_page_counts,
                 "root": js_report.get("root"),
                 "nodes": list(js_report.get("nodes") or []),
                 "edges": list(js_report.get("edges") or []),
                 "gaps": list(js_report.get("gaps") or []),
                 "impacts": list(js_report.get("impacts") or []),
                 "next_cursor": None, "has_next_page": False}]

    v_trace = v_trace_pages if v_trace_pages is not None else _pages_of(js_trace_report)
    v_impact = (v_impact_pages if v_impact_pages is not None
                else (_pages_of(js_impact_report) if js_impact_report is not None else None))

    def _doc_of(v_pages, js_report_src):
        """把页片段拼成整份报告（计数与服务端口径一致：四集合总行数分项）。

        `root` 缺失时从调用方给的报告对象回退——真实 `buildPage` **恒**输出 `root`，
        mock 不能因为页片段没写就把它丢掉。
        """
        map_rows = {str_key: [] for str_key in smoke.k_page_row_keys}
        for js_page in v_pages:
            for str_key in smoke.k_page_row_keys:
                map_rows[str_key].extend(js_page.get(str_key) or [])
        js_head = v_pages[0]
        # 只有"调用方没给 counts"（哨兵 `_K_UNSET`）才生成服务端口径的合法 counts；
        # 显式 absent/null/错形状必须**原样保留**，让判据报出真实错误（不得归一）。
        js_counts = js_head.get("counts", _K_UNSET)
        if js_counts is _K_UNSET:
            js_counts = {str_key: len(map_rows[str_key]) for str_key in smoke.k_page_row_keys}
        js_root = js_head.get("root")
        if js_root is None and isinstance(js_report_src, dict):
            js_root = js_report_src.get("root")
        return {"query_id": js_head["query_id"],
                "report_sha256": js_head["report_sha256"],
                "as_of_registration_seq": js_head.get("as_of_registration_seq", 9),
                "root": js_root,
                "counts": js_counts,
                "nodes": map_rows["nodes"], "edges": map_rows["edges"],
                "gaps": map_rows["gaps"], "impacts": map_rows["impacts"]}

    def _fake_http_request(str_method, str_url, js_body=None, map_headers=None,
                           timeout=30, b_binary=False, by_raw=None):
        if "/v1/lineage/evidence/" in str_url:
            str_evidence = str_url.rsplit("/", 1)[-1]
            if fn_evidence is not None:
                return fn_evidence(str_evidence)
            return 200, {"evidence_id": str_evidence, "record_sha256": "a" * 64}
        # 方向不能只看 URL 后缀：GET 续页 URL 里没有方向，且 trace/impact 各有自己的
        # query_id。因此按 **exact query_id** 找到它属于哪份文档（impact 页必须回它自己的
        # `q2…`，否则 `_read_all_report_pages` 会报 query_id 漂移）。
        b_impact = str_url.endswith("/v1/lineage/impact")
        str_wanted_id = ""
        if "/v1/lineage/queries/" in str_url:
            str_wanted_id = str_url.split("/v1/lineage/queries/", 1)[1].split("/", 1)[0]
            str_wanted_id = str_wanted_id.split("?", 1)[0]
        v_raw_pages = v_impact if b_impact else v_trace
        js_source_report = js_impact_report if b_impact else js_trace_report
        if str_wanted_id and v_impact is not None and js_impact_report is not None:
            if _doc_of(v_impact, js_impact_report).get("query_id") == str_wanted_id:
                v_raw_pages, js_source_report = v_impact, js_impact_report
        if v_raw_pages is None:
            return 404, {"error": "not_found"}
        js_doc = _doc_of(v_raw_pages, js_source_report)
        n_limit = _query_int_of(str_url, "limit", smoke.k_post_query_limit)
        str_cursor = _query_value_of(str_url, "cursor")
        b_post = str_url.endswith("/v1/lineage/trace") or str_url.endswith("/v1/lineage/impact")
        if (b_post or not str_cursor) and fn_first_get is not None:
            # 负例钩子：覆盖"POST 或非 cursor GET"的首页响应。按脚本实际调用形式
            # （关键字 `js_doc`/`n_limit`/`str_cursor`/`str_kind`）传入，便于负例精确
            # 只污染其中一侧（POST 或 GET），而不是两边一起改。
            #
            # 钩子只拿到**文档层**报告（`_doc_of` 不含 `next_cursor`/`has_next_page`），
            # 因此先把它按 buildPage 切成真实首页，再让钩子在**完整页**上只改目标字段：
            # 其余字段（页形、翻页标记、root）一律保持服务端原值。
            st_page, js_real_page = _seed_page_of(js_doc, n_limit,
                                                 "" if b_post else str_cursor)
            if st_page != 200:
                return st_page, _seed_http_body(js_real_page, b_binary)
            st, js_hook = fn_first_get(
                js_real_page, n_limit=n_limit, str_cursor=str_cursor,
                str_kind="POST" if b_post else "GET")
            return st, _seed_http_body(js_hook, b_binary)
        # 单层包装：外层 (status, body)，body 类型只由 b_binary 决定。
        st, js_page = _seed_page_of(js_doc, n_limit, "" if b_post else str_cursor)
        return st, _seed_http_body(js_page, b_binary)

    monkeypatch.setattr(smoke.cm, "http_request", _fake_http_request)


def test_verify_new_edge_reachable_requires_trace_and_impact(monkeypatch):
    """正例：trace 有边、impact 反查到 run，则通过。"""
    js_trace = _report_with_edge()
    js_impact = {"query_id": "q2" + "q" * 30, "report_sha256": "d" * 64, "root": k_ckpt_ref,
                 "nodes": [{"node_id": "node-ckpt", "ref": k_ckpt_ref},
                           {"node_id": "node-run", "ref": k_run_ref}],
                 "edges": [], "gaps": [], "impacts": []}
    _install_paged_query_fake(monkeypatch, js_trace, js_impact)
    smoke._verify_new_edge_reachable(_FakeCluster(), {}, ["n1"], k_run_ref, k_ckpt_ref,
                                     "b" * 32)


def test_verify_new_edge_reachable_fails_when_edge_missing(monkeypatch):
    js_trace = _report_with_edge()
    js_trace["edges"] = []
    # 页形必须与总数自洽：删掉边后 counts.edges 也要归零，否则会先撞"翻页收口失败"，
    # 掩盖本条要验证的"缺少 initialized_from 边"判据。
    js_trace["counts"] = {"nodes": len(js_trace["nodes"]), "edges": 0, "gaps": 0,
                          "impacts": 0}
    _install_paged_query_fake(monkeypatch, js_trace)
    with pytest.raises(RuntimeError) as exc_info:
        smoke._verify_new_edge_reachable(_FakeCluster(), {}, ["n1"], k_run_ref, k_ckpt_ref,
                                         "b" * 32)
    assert "缺少" in str(exc_info.value)


def test_verify_new_edge_reachable_fails_on_evidence_404(monkeypatch):
    js_trace = _report_with_edge()
    js_impact = {"query_id": "q2" + "q" * 30, "report_sha256": "d" * 64, "root": k_ckpt_ref,
                 "nodes": [{"node_id": "node-ckpt", "ref": k_ckpt_ref},
                           {"node_id": "node-run", "ref": k_run_ref}],
                 "edges": [], "gaps": [], "impacts": [],
                 "as_of_registration_seq": 9}
    _install_paged_query_fake(
        monkeypatch, js_trace, js_impact,
        fn_evidence=lambda str_evidence: (404, {"error": "not_found"}))
    with pytest.raises(RuntimeError) as exc_info:
        smoke._verify_new_edge_reachable(_FakeCluster(), {}, ["n1"], k_run_ref, k_ckpt_ref,
                                         "b" * 32)
    assert "404" in str(exc_info.value)


def test_create_trace_report_propagates_404_instead_of_reporting_no_edge(monkeypatch):
    """查询失败必须抛错：不得把 404 变成"没有边"的结论。"""
    def _fake_http_request(str_method, str_url, js_body=None, map_headers=None,
                           timeout=30, b_binary=False, by_raw=None):
        return 404, {"error": "not_found"}

    monkeypatch.setattr(smoke.cm, "http_request", _fake_http_request)
    with pytest.raises(RuntimeError) as exc_info:
        smoke._create_trace_report(_FakeCluster(), {}, k_run_ref, "n1")
    assert "404" in str(exc_info.value)


def test_training_run_payload_shape_matches_contract():
    """training_run payload 严格按 parseTrainingRun 必填集构造（含 checkpoint_ref）。"""
    js_payload = smoke._mk_training_run_payload(
        "run-1", "attempt-001", "snap-1", "a" * 64, "b" * 64, "base-1", "attempt-000", 10,
        "c" * 64)
    for str_key in ("run_id", "attempt_id", "snapshot_id", "snapshot_sha256",
                    "frozen_config_sha256", "training_status", "initialization",
                    "resume_from", "gaps"):
        assert str_key in js_payload, str_key
    assert set(js_payload["initialization"]) == {"kind", "run_id", "attempt_id", "step",
                                                 "digest"}
    assert js_payload["initialization"]["kind"] == "checkpoint"


# ---------------------------------------------------------------------------
# 10) F1 复审修正：根必须真登记 / evidence 必须匹配 / counts 与基线逐类比对
# ---------------------------------------------------------------------------


def test_trace_unregistered_root_returns_404_and_is_not_no_edge(monkeypatch):
    """桩按事实登记：未登记 root 必须 404，且不得被当成"没有边"的结论。"""
    v_events: list = []
    # 直接驱动 fake：未登记 root 应 404（不经过 main 编排）。
    cluster_ref = {"seq": 7, "registered_roots": set(), "requests": []}
    _orchestration_http(monkeypatch, cluster_ref, v_events)
    st, js_out = smoke.cm.http_request(
        "POST", "http://127.0.0.1:1/n1/v1/lineage/trace",
        {"root": {"kind": "run", "id": "never-imported"}}, {"Authorization": "Bearer t"})
    assert st == 404, (st, js_out)


def test_trace_registered_root_succeeds(monkeypatch):
    v_events: list = []
    cluster_ref = {"seq": 7, "requests": [],
                   "registered_roots": {json.dumps({"kind": "run", "id": "r1"},
                                                   sort_keys=True)}}
    _orchestration_http(monkeypatch, cluster_ref, v_events)
    st, js_out = smoke.cm.http_request(
        "POST", "http://127.0.0.1:1/n1/v1/lineage/trace",
        {"root": {"kind": "run", "id": "r1"}}, {"Authorization": "Bearer t"})
    assert st == 200, (st, js_out)
    assert js_out["root"] == {"kind": "run", "id": "r1"}


def test_create_trace_report_raises_on_unregistered_root(monkeypatch):
    """`_create_trace_report` 必须把 404 变成本地异常，而不是返回"空报告"。"""
    v_events: list = []
    cluster_ref = {"seq": 7, "requests": [], "registered_roots": set()}
    _orchestration_http(monkeypatch, cluster_ref, v_events)
    with pytest.raises(RuntimeError) as exc_info:
        smoke._create_trace_report(_FakeCluster(), {}, {"kind": "run", "id": "nope"}, "n1")
    assert "404" in str(exc_info.value)


def test_training_run_payload_can_disable_initialization():
    """boot 记录用 initialization=null：只登记 run 节点，不产生 initialized_from。"""
    js_payload = smoke._mk_training_run_payload(
        "run-1", "attempt-boot", "snap-1", "a" * 64, "b" * 64, "base-1", "attempt-000", 10,
        "c" * 64, js_initialization=None)
    assert js_payload["initialization"] is None
    for str_key in ("run_id", "attempt_id", "snapshot_id", "snapshot_sha256",
                    "frozen_config_sha256", "training_status", "resume_from", "gaps"):
        assert str_key in js_payload


def test_training_run_item_evidence_id_matches_record_identity():
    """按 record_type + record_id 精确取 evidence，不能被其它记录冒充。"""
    v_items = [
        {"record_type": "episode_summary", "record_id": "e/r1", "evidence_id": "a" * 32},
        {"record_type": "training_run", "record_id": "run/failover/training/r1",
         "evidence_id": "b" * 32},
    ]
    assert smoke._training_run_item_evidence_id(
        v_items, "training_run", "run/failover/training/r1") == "b" * 32


def test_training_run_item_evidence_id_rejects_ambiguity():
    v_items = [
        {"record_type": "training_run", "record_id": "x", "evidence_id": "b" * 32},
        {"record_type": "training_run", "record_id": "x", "evidence_id": "c" * 32},
    ]
    with pytest.raises(RuntimeError) as exc_info:
        smoke._training_run_item_evidence_id(v_items, "training_run", "x")
    assert "恰好 1 条" in str(exc_info.value)


def test_training_run_item_evidence_id_rejects_missing():
    with pytest.raises(RuntimeError):
        smoke._training_run_item_evidence_id([], "training_run", "x")


def test_verify_new_edge_reachable_rejects_unrelated_evidence(monkeypatch):
    """边上有一条无关 evidence 也能 GET 200，但不含期望 id：必须失败。"""
    js_trace = _report_with_edge(v_evidence=("a" * 32,))
    js_impact = {"query_id": "q2" + "q" * 30, "report_sha256": "d" * 64, "root": k_ckpt_ref,
                 "nodes": [{"node_id": "node-ckpt", "ref": k_ckpt_ref},
                           {"node_id": "node-run", "ref": k_run_ref}],
                 "edges": [], "gaps": [], "impacts": [],
                 "as_of_registration_seq": 9}
    _install_paged_query_fake(monkeypatch, js_trace, js_impact)
    with pytest.raises(RuntimeError) as exc_info:
        smoke._verify_new_edge_reachable(_FakeCluster(), {}, ["n1"], k_run_ref, k_ckpt_ref,
                                         "b" * 32)
    assert "不含换主后 training_run 的 evidence" in str(exc_info.value)


def test_verify_new_edge_reachable_rejects_evidence_identity_mismatch(monkeypatch):
    """GET 200 但响应 evidence_id 不是请求的那条：必须失败（不能只看状态码）。"""
    js_trace = _report_with_edge(v_evidence=("b" * 32,))
    js_impact = {"query_id": "q2" + "q" * 30, "report_sha256": "d" * 64, "root": k_ckpt_ref,
                 "nodes": [{"node_id": "node-ckpt", "ref": k_ckpt_ref},
                           {"node_id": "node-run", "ref": k_run_ref}],
                 "edges": [], "gaps": [], "impacts": [],
                 "as_of_registration_seq": 9}
    # 200 但返回的是另一条 evidence 的身份
    _install_paged_query_fake(
        monkeypatch, js_trace, js_impact,
        fn_evidence=lambda str_evidence: (200, {"evidence_id": "c" * 32,
                                                "record_sha256": "a" * 64}))

    with pytest.raises(RuntimeError) as exc_info:
        smoke._verify_new_edge_reachable(_FakeCluster(), {}, ["n1"], k_run_ref, k_ckpt_ref,
                                         "b" * 32)
    assert "响应身份不符" in str(exc_info.value)


# ---- counts 与基线逐类比对 ------------------------------------------------

def test_assert_counts_valid_rejects_missing():
    """counts 缺失必须失败，不能静默跳过完整性判定。"""
    with pytest.raises(RuntimeError) as exc_info:
        smoke._assert_counts_valid({"report_sha256": "d" * 64}, "x")
    assert "counts" in str(exc_info.value)


@pytest.mark.parametrize("js_bad", [
    {"nodes": 1, "edges": 0, "gaps": 0},                      # 缺 impacts
    {"nodes": -1, "edges": 0, "gaps": 0, "impacts": 0},       # 负数
    {"nodes": "1", "edges": 0, "gaps": 0, "impacts": 0},      # 非整数
    {"nodes": True, "edges": 0, "gaps": 0, "impacts": 0},     # bool 不算整数
])
def test_assert_counts_valid_rejects_illegal(js_bad):
    with pytest.raises(RuntimeError):
        smoke._assert_counts_valid({"counts": js_bad}, "x")


def test_assert_pages_complete_rejects_missing_counts():
    map_rows = {"nodes": [{"node_id": "a"}], "edges": [], "gaps": [], "impacts": []}
    with pytest.raises(RuntimeError) as exc_info:
        smoke._assert_pages_complete(map_rows, {"counts": None}, "x")
    assert "counts" in str(exc_info.value)


def test_assert_pages_complete_rejects_per_class_mismatch():
    """总数对得上但集合分布不对（一类多一行、另一类少一行）也必须失败。"""
    map_rows = {"nodes": [{"node_id": "a"}, {"node_id": "b"}], "edges": [],
                "gaps": [], "impacts": []}
    js_meta = {"counts": {"nodes": 1, "edges": 1, "gaps": 0, "impacts": 0}}
    with pytest.raises(RuntimeError) as exc_info:
        smoke._assert_pages_complete(map_rows, js_meta, "x")
    assert "集合" in str(exc_info.value)


def test_assert_pages_match_baseline_rejects_replaced_row():
    """行数不变、某一行被替换：逐集合逐值比较必须失败。"""
    map_base = {"nodes": [{"node_id": "a", "ref": {"kind": "run", "id": "r"},
                           "state": "KNOWN"},
                          {"node_id": "b", "ref": {"kind": "run", "id": "s"},
                           "state": "KNOWN"}],
                "edges": [], "gaps": [], "impacts": []}
    map_now = {"nodes": [{"node_id": "a", "ref": {"kind": "run", "id": "r"},
                          "state": "KNOWN"},
                         {"node_id": "b", "ref": {"kind": "run", "id": "s"},
                          "state": "MISSING"}],
               "edges": [], "gaps": [], "impacts": []}
    with pytest.raises(RuntimeError) as exc_info:
        smoke._assert_pages_match_baseline(map_now, map_base, "x")
    assert "nodes[1]" in str(exc_info.value)


def test_assert_pages_match_baseline_detects_class_swap():
    """一条 edge 被换成一条 node（总数不变）：集合行数变化必须被发现。"""
    map_base = {"nodes": [{"node_id": "a"}],
                "edges": [{"relation_id": "r", "from_node_id": "a", "to_node_id": "b"}],
                "gaps": [], "impacts": []}
    map_now = {"nodes": [{"node_id": "a"}, {"node_id": "b"}],
               "edges": [], "gaps": [], "impacts": []}
    with pytest.raises(RuntimeError) as exc_info:
        smoke._assert_pages_match_baseline(map_now, map_base, "x")
    assert "行数" in str(exc_info.value)


def test_assert_pages_match_baseline_detects_reorder():
    """稳定顺序被破坏（内容相同但顺序不同）也必须失败——不排序掩盖。"""
    map_base = {"nodes": [{"node_id": "a"}, {"node_id": "b"}],
                "edges": [], "gaps": [], "impacts": []}
    map_now = {"nodes": [{"node_id": "b"}, {"node_id": "a"}],
               "edges": [], "gaps": [], "impacts": []}
    with pytest.raises(RuntimeError) as exc_info:
        smoke._assert_pages_match_baseline(map_now, map_base, "x")
    assert "nodes[0]" in str(exc_info.value)


def test_assert_pages_match_baseline_passes_on_identical():
    map_rows = {"nodes": [{"node_id": "a"}],
                "edges": [{"relation_id": "r", "from_node_id": "a", "to_node_id": "b"}],
                "gaps": [], "impacts": []}
    smoke._assert_pages_match_baseline(map_rows, json.loads(json.dumps(map_rows)), "x")


def test_read_all_pages_rejects_counts_drift_between_pages(monkeypatch):
    """各页 counts 必须一致。"""
    js_meta = _meta(n_nodes=2, n_edges=0)
    js_meta2 = dict(js_meta, counts={"nodes": 3, "edges": 0, "gaps": 0, "impacts": 0})
    _install_pages(monkeypatch, [
        _page(js_meta, v_nodes=[{"node_id": "a"}], js_next_cursor="1", b_has_next=True),
        _page(js_meta2, v_nodes=[{"node_id": "b"}]),
    ])
    with pytest.raises(RuntimeError) as exc_info:
        smoke._read_all_report_pages(_FakeCluster(), {}, "n1", "q" * 32, 1)
    assert "counts" in str(exc_info.value)


def test_main_fails_when_run_root_never_registered(monkeypatch, tmp_path):
    """编排负例：换主前 run 根未登记（trace 404）时，main 必须失败而不是"没有边"通过。"""
    v_events: list = []
    cluster_ref: dict = {}
    _install_main(monkeypatch, tmp_path, v_events, cluster_ref)
    # 只抑制 **run** 根：episode 根与已提交 evidence 照常落盘，因此 boot 报告
    # （smoke:1241-1243）仍成功后续流程继续走到 run 根的 trace（smoke:1250）并 404。
    # 用显式开关表达（而不是依赖默认"不登记"），默认真实语义是"导入成功即登记"。
    cluster_ref["suppress_all_run_roots"] = True
    n_code = smoke.main()
    assert n_code == 1, f"未登记 root 必须失败，实际 {n_code}"
    v_404 = [js_event for js_event in v_events
             if js_event.get("kind") == "request"
             and js_event.get("url", "").endswith("/v1/lineage/trace")]
    assert v_404, "应当发起过 trace 请求（以证明失败来自 404 而非其他路径）"


# ---------------------------------------------------------------------------
# 11) 根节点必须按 root 精确唯一匹配（nodes 按 node_id 排序，根不在首位）
# ---------------------------------------------------------------------------


def _report_with_nodes(v_nodes, js_root=None):
    return {"query_id": "q" * 32, "report_sha256": "d" * 64,
            "root": js_root if js_root is not None else k_run_ref,
            "nodes": v_nodes, "edges": [], "gaps": [], "impacts": [],
            "counts": {"nodes": len(v_nodes), "edges": 0, "gaps": 0, "impacts": 0}}


def test_root_node_id_matches_exactly_not_first_node():
    """根不在首位（nodes 按 node_id 排序）：必须靠 root 精确匹配，不能取 nodes[0]。"""
    js_report = _report_with_nodes([
        {"node_id": "aaa-first", "ref": {"kind": "run", "id": "other"}},
        {"node_id": "zzz-root", "ref": k_run_ref},
    ])
    assert smoke._root_node_id(js_report) == "zzz-root"


def test_root_node_id_fails_when_root_absent():
    """首节点不是根、且没有任何节点等于 root：必须失败，不得退回第一个。"""
    js_report = _report_with_nodes([
        {"node_id": "aaa-first", "ref": {"kind": "run", "id": "other"}},
    ])
    with pytest.raises(RuntimeError) as exc_info:
        smoke._root_node_id(js_report)
    assert "没有与 root 相等的节点" in str(exc_info.value)


def test_root_node_id_fails_on_duplicate_root_ref():
    """与 root 相等的节点出现两条：无法确定哪条是根，必须失败（不能任取）。

    这是**定位根**所需的唯一性（`node_id = f(ref)`，正常数据不会重复），
    与"集合内行可以合法重复"是两回事——后者依据是没有 uniqueItems。
    """
    js_report = _report_with_nodes([
        {"node_id": "dup-1", "ref": k_run_ref},
        {"node_id": "dup-2", "ref": k_run_ref},
    ])
    with pytest.raises(RuntimeError) as exc_info:
        smoke._root_node_id(js_report)
    assert "重复" in str(exc_info.value)


def test_root_node_id_fails_without_root_reference():
    js_report = {"query_id": "q" * 32, "nodes": [{"node_id": "a", "ref": k_run_ref}]}
    with pytest.raises(RuntimeError) as exc_info:
        smoke._root_node_id(js_report)
    assert "root" in str(exc_info.value)


def test_root_node_id_fails_when_nodes_missing():
    with pytest.raises(RuntimeError) as exc_info:
        smoke._root_node_id({"query_id": "q" * 32, "root": k_run_ref})
    assert "nodes" in str(exc_info.value)


def test_create_trace_report_raises_when_root_not_in_nodes(monkeypatch):
    """查询 200 但报告里没有 root 对应节点：`_create_trace_report` 自己必须失败，不得猜第一个。

    F1：根匹配的校验在设置 `_pages_complete` **之前**完成，因此判据不再是"调用方事后再
    调 `_root_node_id` 才发现"，而是创建阶段就拒绝返回半成品。
    """
    js_report = _report_with_nodes([
        {"node_id": "aaa-first", "ref": {"kind": "run", "id": "other"}}])

    def _fake_http_request(str_method, str_url, js_body=None, map_headers=None,
                           timeout=30, b_binary=False, by_raw=None):
        return 200, js_report

    monkeypatch.setattr(smoke.cm, "http_request", _fake_http_request)
    with pytest.raises(RuntimeError):
        smoke._create_trace_report(_FakeCluster(), {}, k_run_ref, "n1")


def test_pages_gap_only_page_is_not_empty_and_counts_match(monkeypatch):
    """整页只有 gap（且带 node_id）：不得被判成空集合或归类错误。"""
    js_gap = {"node_id": "0123456789abcdef0123456789abcdef", "evidence_id": None,
              "code": "REFERENCE_MISSING", "message": "缺引用"}
    js_meta = {"query_id": "q" * 32, "report_sha256": "d" * 64,
               "as_of_registration_seq": 9,
               "counts": {"nodes": 0, "edges": 0, "gaps": 1, "impacts": 0}}
    _install_pages(monkeypatch, [_page(js_meta, v_gaps=[js_gap])])
    map_rows, js_out_meta = smoke._read_all_report_pages(
        _FakeCluster(), {}, "n1", "q" * 32, 50)
    assert map_rows["gaps"] == [js_gap]
    smoke._assert_pages_complete(map_rows, js_out_meta, "gap-only")


def test_pages_duplicate_page_detected_by_counts_and_baseline(monkeypatch):
    """重复页必须靠"counts 与独立基线"发现，而不是自造的行唯一性。

    场景：报告真实只有 2 条不同 gap；翻页 repeat 了第 1 页，于是读到 3 行。
    按服务端 counts 口径（整份报告 3 行）翻页自身能收口——这正是"重复页"能被读进来的
    原因；必须靠与独立基线（2 条）按序逐值比对，在长度/gaps[2] 处发现。
    """
    js_gap_a = {"node_id": None, "evidence_id": None, "code": "A", "message": "a"}
    js_gap_b = {"node_id": None, "evidence_id": None, "code": "B", "message": "b"}
    # counts 从**合法起始**：先按报告真实 2 条 gap 声明（与其他字段自洽），
    # 再让翻页重复读一次造成"实际 3 行"。`_page()` 对显式 counts 原样输出，
    # 因此这里必须给合法值而不是让它缺省成空 dict。
    js_meta = {"query_id": "q" * 32, "report_sha256": "d" * 64,
               "as_of_registration_seq": 9,
               "counts": {"nodes": 0, "edges": 0, "gaps": 2, "impacts": 0}}
    # 重复页在**服务端真实切片规则**下的现场：cursor 每页按偏移步长前进（0→1→2），
    # 但翻页总共拿到 3 行，而报告实际只有 2 条不同的 gap —— 多出的重复行无法靠
    # 行唯一性识别（Schema 无 uniqueItems），只能靠 counts 与独立基线发现。
    _install_pages(monkeypatch, [
        _page(js_meta, v_gaps=[js_gap_a], js_next_cursor="1", b_has_next=True),
        _page(js_meta, v_gaps=[js_gap_b], js_next_cursor="2", b_has_next=True),
        _page(js_meta, v_gaps=[js_gap_a]),   # 重复页 → 共 3 行
    ])
    # 重复页使实际行数(3) 超过报告自述 counts(2)：收口判据必须当场发现。
    with pytest.raises(RuntimeError) as exc_info0:
        smoke._read_all_report_pages(_FakeCluster(), {}, "n1", "q" * 32, 1)
    assert "收口" in str(exc_info0.value), str(exc_info0.value)
    # 端到端已收住；下面单独验证"即便收口被绕过，独立基线也能发现"。
    map_rows = {"nodes": [], "edges": [],
                "gaps": [js_gap_a, js_gap_b, js_gap_a], "impacts": []}
    js_out_meta = dict(js_meta, counts={"nodes": 0, "edges": 0, "gaps": 3, "impacts": 0})
    # counts 与 3 行自洽，因此完整性检查通过——重复行只能被独立基线发现。
    smoke._assert_pages_complete(map_rows, js_out_meta, "重复页（counts=3）")
    # 但与独立基线（真实只有 2 条 gap）按序逐值比，必须失败。
    map_baseline = {"nodes": [], "edges": [], "gaps": [js_gap_a, js_gap_b], "impacts": []}
    with pytest.raises(RuntimeError) as exc_info2:
        smoke._assert_pages_match_baseline(map_rows, map_baseline, "重复页 vs 基线")
    assert "行数" in str(exc_info2.value)


# ---------------------------------------------------------------------------
# 12) POST 查询只是首页（默认 limit=50）：必须拉完分页再定位 root/edge
# ---------------------------------------------------------------------------


def _page_of(js_report, v_nodes, v_edges=None, js_next_cursor=None, b_has_next=False):
    """一份 GET 页片段；`root` 恒带上——真实 `buildPage` 每页都输出 `root`
    （engine_lineage.cpp:425-429），脚本据此核对"请求 root == 返回 root"。"""
    return {"query_id": js_report["query_id"],
            "report_sha256": js_report["report_sha256"],
            "as_of_registration_seq": js_report.get("as_of_registration_seq", 9),
            "counts": js_report["counts"],
            "root": js_report.get("root"),
            "nodes": v_nodes, "edges": v_edges or [],
            "gaps": [], "impacts": [],
            "next_cursor": js_next_cursor, "has_next_page": b_has_next}


def test_create_trace_report_pulls_all_pages_when_root_on_later_page(monkeypatch):
    """根节点只在后页：`_create_trace_report` 必须拉完分页后才定位到根。

    服务端 POST 直接返回 buildPage(..., kDefaultQueryLimit=50, ...)
    （engine_lineage.cpp:2732-2736），不能假定首页含 root。

    根/边"只在后页"是合法场景：`counts` 由 fake 按四集合总行数算好，第 2 页收口。
    """
    js_report = _report_with_nodes([])
    js_report["counts"] = {"nodes": 2, "edges": 1, "gaps": 0, "impacts": 0}
    js_report["as_of_registration_seq"] = 9
    v_pages = [
        # 第 1 页：只有一个无关节点，且"有下一页"
        _page_of(js_report, [{"node_id": "aaa-first", "ref": {"kind": "run", "id": "other"}}],
                 js_next_cursor="1", b_has_next=True),
        # 第 2 页：根节点与目标边都在这里
        _page_of(js_report,
                 [{"node_id": "zzz-root", "ref": k_run_ref}],
                 [{"relation_id": "rel-1", "type": "initialized_from",
                   "from_node_id": "zzz-root", "to_node_id": "node-ckpt",
                   "evidence_ids": ["b" * 32]}]),
    ]
    _install_paged_query_fake(monkeypatch, js_report, v_trace_pages=v_pages,
                              fn_evidence=lambda str_ev: (200, {"evidence_id": str_ev,
                                                                "record_sha256": "a" * 64}))
    js_full = smoke._create_trace_report(_FakeCluster(), {}, k_run_ref, "n1")
    # 完整视图：根可达且边可见（不是只看首页）。
    assert smoke._root_node_id(js_full) == "zzz-root"
    assert js_full["has_next_page"] is False
    assert len(js_full["nodes"]) == 2
    assert smoke._find_edge(js_full, "initialized_from", "zzz-root", "node-ckpt") is not None


def test_create_trace_report_fails_when_root_absent_from_all_pages(monkeypatch):
    """首页无根且后续页也没有：`_create_trace_report` 自己就必须失败——不得取 nodes[0] 当根。

    F1 要求"输入请求 root 等于返回 root 且唯一匹配"在设置 `_pages_complete` **之前**
    验完，因此这里断言失败发生在 `_create_trace_report` 内部（而不是等调用方事后
    拿 `_root_node_id` 才发现）。
    """
    js_report = _report_with_nodes([])
    js_report["counts"] = {"nodes": 1, "edges": 0, "gaps": 0, "impacts": 0}
    js_report["as_of_registration_seq"] = 9
    v_pages = [_page_of(js_report,
                        [{"node_id": "aaa-first", "ref": {"kind": "run", "id": "other"}}])]
    _install_paged_query_fake(monkeypatch, js_report, v_trace_pages=v_pages)
    with pytest.raises(RuntimeError) as exc_info:
        smoke._create_trace_report(_FakeCluster(), {}, k_run_ref, "n1")
    assert "没有与 root 相等的节点" in str(exc_info.value)


def test_create_trace_report_fails_when_post_first_page_sha_differs(monkeypatch):
    """首页 sha 与分页读到的 sha 不一致：必须失败（防止拼错报告）。

    注意"固定 sha 漂移"不能被切片掩盖：`_seed_page_of` 会统一输出报告自带的
    sha，因此这里用 `fn_first_get` 只改**POST 首页**的 `report_sha256`，
    而 GET 分页仍返回落盘的真值——两者的差异只能由脚本的 sha 判据发现。
    """
    js_meta = _full_report_meta()
    js_doc = _one_page_report(js_meta)

    def _first_get(js_doc_arg, n_limit=0, str_cursor="", str_kind=""):
        if str_kind == "POST":
            return 200, dict(js_doc_arg, report_sha256="e" * 64)
        return 200, js_doc_arg

    _install_paged_query_fake(monkeypatch, js_doc, v_trace_pages=[js_doc],
                              fn_first_get=_first_get)
    with pytest.raises(RuntimeError) as exc_info:
        smoke._create_trace_report(_FakeCluster(), {}, k_run_ref, "n1")
    assert "report_sha256" in str(exc_info.value)


# ---------------------------------------------------------------------------
# 13) F1（R4）：组计数先验完再标完整 / POST 固定元数据对齐 / 首页与同限制 GET 首段 /
#     请求 root 与返回 root 唯一匹配 / 页 cursor 用 buildPage 的实际偏移步长与收口
# ---------------------------------------------------------------------------


def _full_report_meta(**kwargs):
    """一份页大小以内（POST 默认 limit=50 一页就读完）的最小合法报告元数据。"""
    js_meta = {"query_id": "q" * 32, "report_sha256": "d" * 64,
               "as_of_registration_seq": 9,
               "counts": {"nodes": 1, "edges": 0, "gaps": 0, "impacts": 0}}
    js_meta.update(kwargs)
    return js_meta


def _one_page_report(js_meta, js_root=None, v_nodes=None):
    """POST/GET 首页同形的单页报告：root 必带（`buildPage` 恒输出 root），且唯一出现在 nodes。"""
    js_root = js_root if js_root is not None else k_run_ref
    v_nodes = v_nodes if v_nodes is not None else [{"node_id": "zzz-root", "ref": js_root,
                                                    "state": "KNOWN"}]
    return dict(_page(js_meta, v_nodes=v_nodes), root=js_root)


# ---- 13.1 组计数必须在设置 _pages_complete 之前严格验完 ----------------------


# 每种非法 counts 的形状。`counts_absent` 用**显式** `None`（缺省才是"由桩生成合法
# counts"），因此必须原样保留成错误，不能被归一成合法 counts。
_BAD_COUNT_CASES = {
    "missing_impact_field": {"counts": {"nodes": 1, "edges": 0, "gaps": 0}, "why": "counts"},
    "bool_node_count": {"counts": {"nodes": True, "edges": 0, "gaps": 0, "impacts": 0},
                        "why": "非负整数"},
    "counts_explicit_null": {"counts": None, "why": "counts"},
}


@pytest.mark.parametrize("str_case", sorted(_BAD_COUNT_CASES))
def test_create_trace_report_fails_on_illegal_counts_before_marking_complete(monkeypatch,
                                                                            str_case):
    """counts 非法（缺字段/bool/缺失）：`_create_trace_report` 必须抛错。

    旧实现的缺陷是"读完所有 GET 页、只比 hash，就设置 `_pages_complete=True`"——非法的
    counts 根本不会被检查，于是"完整"是自我宣称的。
    """
    js_counts = _BAD_COUNT_CASES[str_case]["counts"]
    js_meta = _full_report_meta(counts=js_counts)
    js_doc = dict(_one_page_report(js_meta), counts=js_counts)
    _install_paged_query_fake(monkeypatch, js_doc, v_trace_pages=[js_doc])
    with pytest.raises(RuntimeError) as exc_info:
        smoke._create_trace_report(_FakeCluster(), {}, k_run_ref, "n1")
    assert _BAD_COUNT_CASES[str_case]["why"] in str(exc_info.value), str(exc_info.value)


def test_create_trace_report_fails_when_rows_do_not_fill_counts(monkeypatch):
    """页里只有 2 行、counts 自述 3 行（漏一行）：翻页收口必须失败。

    注意 mock 的 `counts` 由整份报告算出；要制造"报告自述规模大于实翻行数"，
    必须在页片段上显式带上与行数不符的 counts。
    """
    v_pages = [_page({"query_id": "q" * 32, "report_sha256": "d" * 64,
                      "as_of_registration_seq": 9,
                      "counts": {"nodes": 2, "edges": 1, "gaps": 0, "impacts": 0}},
                     v_nodes=[{"node_id": "zzz-root", "ref": k_run_ref, "state": "KNOWN"}],
                     v_edges=[{"relation_id": "rel-1"}])]
    _install_paged_query_fake(monkeypatch, v_pages[0], v_trace_pages=v_pages)
    with pytest.raises(RuntimeError) as exc_info:
        smoke._create_trace_report(_FakeCluster(), {}, k_run_ref, "n1")
    assert "收口" in str(exc_info.value), str(exc_info.value)


def test_create_trace_report_marks_complete_only_after_counts_verified(monkeypatch):
    """正例：计数与行数严格相符时，才允许设置 `_pages_complete`。"""
    js_meta = _full_report_meta()
    js_doc = _one_page_report(js_meta)
    _install_paged_query_fake(monkeypatch, js_doc, v_trace_pages=[js_doc])
    js_full = smoke._create_trace_report(_FakeCluster(), {}, k_run_ref, "n1")
    assert js_full["_pages_complete"] is True
    assert js_full["root_node_id"] == "zzz-root"
    assert js_full["counts"] == js_meta["counts"]


# ---- 13.2 POST 固定元数据与分页对齐 ----------------------------------------


@pytest.mark.parametrize("str_key,value", [
    ("query_id", "z" * 32),
    ("report_sha256", "e" * 64),
    ("as_of_registration_seq", 8),
])
def test_create_trace_report_rejects_post_meta_drift(monkeypatch, str_key, value):
    """POST 的固定元数据与落盘分页不一致：必须失败，不得只比 hash 就继续。

    只污染 POST 响应的固定字段（GET 侧保持服务端真值），于是分页读到的是落盘报告、
    POST 声称的是另一份——这正是"POST 那份报告不是落盘的那份"的现场。

    `report_sha256` 由 `_create_trace_report` 里更早的"首页 sha vs 分页 sha"判据拦住；
    `query_id`/`as_of` 由 POST 固定元数据对齐拦住。两者都必须在标记完整之前触发。
    """
    js_meta = _full_report_meta()
    js_doc = _one_page_report(js_meta)
    v_pages = [js_doc]

    def _first_get(js_doc_arg, n_limit=0, str_cursor="", str_kind=""):
        # 钩子只返回 **dict 文档**：编码由唯一出口 `_seed_http_body` 按 b_binary 做一次，
        # 避免 bytes 被再序列化（TypeError）。
        if str_kind == "POST":
            return 200, dict(js_doc_arg, **{str_key: value})
        # 续页沿用**落盘**报告的 query_id：伪造的 query_id 不是已存报告，
        # 若让续页也用它就会先撞 404，掩盖"POST 元数据漂移"这条判据。
        return 200, dict(js_doc_arg, query_id=_full_report_meta()["query_id"])

    _install_paged_query_fake(monkeypatch, js_doc, v_trace_pages=v_pages,
                              fn_first_get=_first_get)
    with pytest.raises(RuntimeError) as exc_info:
        smoke._create_trace_report(_FakeCluster(), {}, k_run_ref, "n1")
    assert str_key in str(exc_info.value) or "元数据" in str(exc_info.value), str(exc_info.value)


def test_assert_post_meta_aligned_accepts_matching_meta():
    js_post = {"query_id": "q" * 32, "report_sha256": "d" * 64, "as_of_registration_seq": 9,
               "counts": {"nodes": 1, "edges": 0, "gaps": 0, "impacts": 0}}
    js_meta = {str_key: js_post[str_key] for str_key in smoke.k_post_fixed_meta_keys}
    smoke._assert_post_meta_aligned(js_post, js_meta, "x")


def test_assert_post_meta_aligned_rejects_missing_key():
    js_meta = {"query_id": "q" * 32, "report_sha256": "d" * 64, "as_of_registration_seq": 9}
    with pytest.raises(RuntimeError) as exc_info:
        smoke._assert_post_meta_aligned({"query_id": "q" * 32}, js_meta, "x")
    assert "固定字段" in str(exc_info.value)


# ---- 13.3 首页必须与同 limit 的 GET 首段一致（只排除动态 overlay）-----------


def test_assert_first_page_matches_post_ignores_only_dynamic_overlay():
    js_meta = _full_report_meta()
    js_post = dict(_one_page_report(js_meta),
                   availability_overlay={"checked_at": "2026-11-17T00:00:00Z"})
    js_get = dict(_one_page_report(js_meta),
                  availability_overlay={"checked_at": "2026-11-17T01:02:03Z"})
    smoke._assert_first_page_matches_post(js_post, js_get, smoke.k_post_query_limit)


@pytest.mark.parametrize("str_field", ["root", "as_of_registration_seq", "nodes", "counts",
                                       "observed_at", "next_cursor", "has_next_page"])
def test_assert_first_page_matches_post_rejects_every_non_overlay_difference(str_field):
    """除 overlay 外的任何字段差异都必须失败——不能只看 hash 就认为"同首页"。"""
    js_meta = _full_report_meta()
    js_post = dict(_one_page_report(js_meta), observed_at="2026-11-17T00:00:00Z")
    v_changed = {"root": {"kind": "run", "id": "other"},
                 "as_of_registration_seq": 8,
                 "nodes": [{"node_id": "zzz-root", "ref": k_run_ref, "state": "KNOWN"},
                           {"node_id": "extra", "ref": {"kind": "run", "id": "x"}}],
                 "counts": {"nodes": 2, "edges": 0, "gaps": 0, "impacts": 0},
                 "observed_at": "2026-11-17T09:09:09Z",
                 "next_cursor": "50",
                 "has_next_page": True}
    js_get = dict(js_post, **{str_field: v_changed[str_field]})
    with pytest.raises(RuntimeError) as exc_info:
        smoke._assert_first_page_matches_post(js_post, js_get, smoke.k_post_query_limit)
    assert str_field in str(exc_info.value), str(exc_info.value)


def test_assert_first_page_matches_post_rejects_wrong_limit():
    """比对必须用 POST 的默认页大小：别的 limit 切片不同，比较无意义。"""
    js_meta = _full_report_meta()
    js_doc = _one_page_report(js_meta)
    with pytest.raises(RuntimeError) as exc_info:
        smoke._assert_first_page_matches_post(js_doc, js_doc, 1)
    assert "页大小" in str(exc_info.value)


def test_create_trace_report_rejects_get_first_page_drift(monkeypatch):
    """POST 首页与同限制 GET 首页的 nodes 不同：必须失败（端到端）。"""
    js_meta = _full_report_meta()
    js_doc = _one_page_report(js_meta)
    v_pages = [js_doc]

    def _first_get(js_doc_arg, n_limit=0, str_cursor="", str_kind=""):
        # 钩子只返回 dict；只污染 GET 首页的 nodes：POST 首页仍与服务端一致，
        # 差异只能由脚本的"首页比对"发现（编码由唯一边界做一次）。
        if str_kind != "GET":
            return 200, js_doc_arg
        js_bad = dict(js_doc_arg, nodes=[{"node_id": "zzz-root", "ref": k_run_ref,
                                         "state": "MISSING"}])
        return 200, js_bad

    _install_paged_query_fake(monkeypatch, js_doc, v_trace_pages=v_pages,
                              fn_first_get=_first_get)
    with pytest.raises(RuntimeError) as exc_info:
        smoke._create_trace_report(_FakeCluster(), {}, k_run_ref, "n1")
    assert "首页" in str(exc_info.value), str(exc_info.value)


def test_read_first_page_bytes_rejects_non_json(monkeypatch):
    def _fake_http_request(str_method, str_url, js_body=None, map_headers=None,
                           timeout=30, b_binary=False, by_raw=None):
        return 200, b"not-json"

    monkeypatch.setattr(smoke.cm, "http_request", _fake_http_request)
    with pytest.raises(RuntimeError) as exc_info:
        smoke._read_first_page_bytes(_FakeCluster(), {}, "n1", "q" * 32,
                                     smoke.k_post_query_limit)
    assert "JSON" in str(exc_info.value)


# ---- 13.4 请求 root == 返回 root，且唯一匹配 --------------------------------


def test_assert_root_aligned_rejects_returned_root_different_from_request():
    """返回 root 与**请求** root 不等：查询被改写，必须失败。

    注意这里返回的 root 与它自己的 nodes 是自洽的——只做"返回 root vs nodes"的检查
    发现不了它，因此必须与请求 root 比对。
    """
    js_other = {"kind": "run", "id": "someone-else"}
    js_post = {"root": js_other, "nodes": [{"node_id": "n1", "ref": js_other}]}
    with pytest.raises(RuntimeError) as exc_info:
        smoke._assert_root_aligned(js_post, {"nodes": js_post["nodes"]}, k_run_ref, "trace")
    assert "与请求 root 不等" in str(exc_info.value)


def test_assert_root_aligned_rejects_duplicate_root_node():
    js_post = {"root": k_run_ref,
               "nodes": [{"node_id": "dup-1", "ref": k_run_ref},
                         {"node_id": "dup-2", "ref": k_run_ref}]}
    with pytest.raises(RuntimeError) as exc_info:
        smoke._assert_root_aligned(js_post, {"nodes": js_post["nodes"]}, k_run_ref, "trace")
    assert "重复" in str(exc_info.value)


def test_assert_root_aligned_rejects_missing_root_in_nodes():
    js_post = {"root": k_run_ref, "nodes": [{"node_id": "a", "ref": {"kind": "run",
                                                                    "id": "other"}}]}
    with pytest.raises(RuntimeError) as exc_info:
        smoke._assert_root_aligned(js_post, {"nodes": js_post["nodes"]}, k_run_ref, "trace")
    assert "没有与 root 相等的节点" in str(exc_info.value)


def test_assert_root_aligned_rejects_missing_root_field():
    with pytest.raises(RuntimeError) as exc_info:
        smoke._assert_root_aligned({"nodes": []}, {"nodes": []}, k_run_ref, "trace")
    assert "root" in str(exc_info.value)


def test_assert_root_aligned_ignores_gap_with_same_node_id():
    """gaps 里出现与根同 node_id 的行不算"重复的根"：gap 不是节点（node_id 可 null）。"""
    str_nid = "0123456789abcdef0123456789abcdef"
    js_post = {"root": k_run_ref, "nodes": [{"node_id": str_nid, "ref": k_run_ref}]}
    map_rows = {"nodes": [{"node_id": str_nid, "ref": k_run_ref}], "edges": [],
                "gaps": [{"node_id": str_nid, "evidence_id": None, "code": "G",
                          "message": "m"}], "impacts": []}
    assert smoke._assert_root_aligned(js_post, map_rows, k_run_ref, "trace") == str_nid


# ---- 13.5 页 cursor 用 buildPage 的实际偏移步长、页大小与收口 ----------------


def test_assert_cursor_step_accepts_exact_full_page():
    map_page = {str_key: [] for str_key in smoke.k_page_row_keys}
    map_page["nodes"] = [{"node_id": str(n)} for n in range(3)]
    assert smoke._assert_cursor_step(3, 0, map_page, 3, "x") == 3


def test_assert_cursor_step_rejects_short_page():
    """cursor 声称已翻过 3 行，但本页只给出 1 行：偏移步长不符，必须失败。"""
    map_page = {str_key: [] for str_key in smoke.k_page_row_keys}
    map_page["nodes"] = [{"node_id": "a"}]
    with pytest.raises(RuntimeError) as exc_info:
        smoke._assert_cursor_step(3, 0, map_page, 3, "x")
    assert "偏移步长" in str(exc_info.value)


def test_assert_cursor_step_rejects_oversized_page():
    """本页行数多于步骤配额（贪心补足/重复拼接）：必须失败。"""
    map_page = {str_key: [] for str_key in smoke.k_page_row_keys}
    map_page["gaps"] = [{"node_id": None, "evidence_id": None, "code": "G", "message": "m"}
                        for _ in range(4)]
    with pytest.raises(RuntimeError) as exc_info:
        smoke._assert_cursor_step(4, 0, map_page, 3, "x")
    assert "偏移步长" in str(exc_info.value)


def test_assert_cursor_step_accepts_last_page_shorter_than_limit():
    """末页步长按"剩余行数"算：3 行剩余而 limit=5 时，本页 3 行是合法的。"""
    map_page = {str_key: [] for str_key in smoke.k_page_row_keys}
    map_page["gaps"] = [{"node_id": None, "evidence_id": None, "code": str(n), "message": "m"}
                        for n in range(3)]
    assert smoke._assert_cursor_step(3, 0, map_page, 5, "x") == 3


def test_read_all_pages_accepts_last_page_shorter_than_limit(monkeypatch):
    """末页不足 limit 是合法的：末页步长按"剩余行数"算，且必须收口到 counts。

    4 行、limit=3：第 1 页满 3 行（cursor=3），第 2 页只有 1 行（收口）。
    """
    js_meta = _full_report_meta(counts={"nodes": 2, "edges": 2, "gaps": 0, "impacts": 0})
    # 真值序列（四集合拼接）= nodes a,b → edges r1,r2；阈值直接按偏移表达，
    # 不依赖"第几页片段"的边界，因此与真实 buildPage 切片一致。
    v_pages = [
        _page(js_meta, v_nodes=[{"node_id": "a"}, {"node_id": "b"}],
              v_edges=[{"relation_id": "r1"}], js_next_cursor="3", b_has_next=True),
        _page(js_meta, v_edges=[{"relation_id": "r2"}]),
    ]
    _install_pages(monkeypatch, v_pages)
    map_rows, js_out_meta = smoke._read_all_report_pages(
        _FakeCluster(), {}, "n1", "q" * 32, 3)
    assert len(map_rows["nodes"]) == 2 and len(map_rows["edges"]) == 2
    smoke._assert_pages_complete(map_rows, js_out_meta, "末页不足 limit")


def test_read_all_pages_rejects_cursor_overshooting_actual_step(monkeypatch):
    """cursor 跳得比本页实际行数多（中间被吞掉一行）：步长核对必须失败。"""
    js_meta = _full_report_meta(counts={"nodes": 3, "edges": 0, "gaps": 0, "impacts": 0})
    v_pages = [
        _page(js_meta, v_nodes=[{"node_id": "a"}], js_next_cursor="2", b_has_next=True),
        _page(js_meta, v_nodes=[{"node_id": "b"}, {"node_id": "c"}]),
    ]
    _install_pages(monkeypatch, v_pages)
    with pytest.raises(RuntimeError) as exc_info:
        smoke._read_all_report_pages(_FakeCluster(), {}, "n1", "q" * 32, 2)
    assert "偏移步长" in str(exc_info.value)


def test_read_all_pages_rejects_cursor_short_of_actual_step(monkeypatch):
    """页里给了 2 行却把 cursor 停在 1：会重复读出第 2 行，必须失败。"""
    js_meta = _full_report_meta(counts={"nodes": 3, "edges": 0, "gaps": 0, "impacts": 0})
    v_pages = [
        _page(js_meta, v_nodes=[{"node_id": "a"}, {"node_id": "b"}],
              js_next_cursor="1", b_has_next=True),
        _page(js_meta, v_nodes=[{"node_id": "c"}]),
    ]
    _install_pages(monkeypatch, v_pages)
    with pytest.raises(RuntimeError) as exc_info:
        smoke._read_all_report_pages(_FakeCluster(), {}, "n1", "q" * 32, 2)
    assert "偏移步长" in str(exc_info.value)


def test_read_all_pages_rejects_unclosed_terminal_page(monkeypatch):
    """末页行数与 counts 分项和对不上（明明还有行却没下一页）：收口必须失败。"""
    js_meta = _full_report_meta(counts={"nodes": 2, "edges": 0, "gaps": 0, "impacts": 0})
    _install_pages(monkeypatch, [_page(js_meta, v_nodes=[{"node_id": "a"}])])
    with pytest.raises(RuntimeError) as exc_info:
        smoke._read_all_report_pages(_FakeCluster(), {}, "n1", "q" * 32, 50)
    assert "收口" in str(exc_info.value)


@pytest.mark.parametrize("n_limit", [0, -1, smoke.k_max_query_limit + 1, True, 1.5])
def test_read_all_report_pages_rejects_illegal_limit(n_limit):
    with pytest.raises(RuntimeError) as exc_info:
        smoke._read_all_report_pages(_FakeCluster(), {}, "n1", "q" * 32, n_limit)
    assert "limit" in str(exc_info.value)


def test_pages_keep_repeated_gaps_while_cursor_step_stays_exact(monkeypatch):
    """**不假定 gap 唯一性**：两页里出现全字段相同的 gap 仍合法，步长与 counts 只按偏移算。"""
    js_gap = {"node_id": None, "evidence_id": None, "code": "SAME", "message": "同一条"}
    js_meta = _full_report_meta(counts={"nodes": 0, "edges": 0, "gaps": 2, "impacts": 0})
    v_pages = [
        _page(js_meta, v_gaps=[dict(js_gap)], js_next_cursor="1", b_has_next=True),
        _page(js_meta, v_gaps=[dict(js_gap)]),
    ]
    _install_pages(monkeypatch, v_pages)
    map_rows, js_out_meta = smoke._read_all_report_pages(
        _FakeCluster(), {}, "n1", "q" * 32, 1)
    assert map_rows["gaps"] == [js_gap, js_gap]
    smoke._assert_pages_complete(map_rows, js_out_meta, "重复 gap + 精确步长")


# ---- 13.6 保留根/边只在后页的合法用例（步长与收口都合法时才允许）-----------


def _filler_nodes(n_count, str_prefix="filler"):
    """构造 `n_count` 个与根无关的节点行（用于把根推到 POST 首页之外）。"""
    return [{"node_id": f"{str_prefix}-{n_index:03d}",
             "ref": {"kind": "run", "id": f"{str_prefix}-{n_index:03d}"},
             "state": "KNOWN"} for n_index in range(n_count)]


def test_create_trace_report_root_and_edge_on_later_page_after_step_and_closeout(monkeypatch):
    """根与边只在 POST 首页**之外**的后页：步长精确、逐页收口后仍必须成功。

    真实 `buildPage` 首页是 `limit=kDefaultQueryLimit=50`（engine_lineage.cpp:2732-2736），
    所以要让根落在"后页"，报告的四集合拼接长度必须 > 50：这里 60 个 filler 节点
    把根挤到第 2 页（cursor=50），边留在更后面。这是**合法**场景，不得误杀。
    """
    v_filler = _filler_nodes(60)
    v_nodes = v_filler + [{"node_id": "zzz-root", "ref": k_run_ref, "state": "KNOWN"}]
    v_edges = [{"relation_id": "rel-1", "type": "initialized_from",
                "from_node_id": "zzz-root", "to_node_id": "node-ckpt",
                "evidence_ids": ["b" * 32]}]
    js_meta = _full_report_meta(counts={"nodes": len(v_nodes), "edges": len(v_edges),
                                        "gaps": 0, "impacts": 0})
    # 单页片段即可：fake 按真实偏移切片（首页 50 行、cursor=50 取后页）。
    js_doc = dict(_page(js_meta, v_nodes=v_nodes, v_edges=v_edges), root=k_run_ref)
    _install_paged_query_fake(monkeypatch, js_doc)
    js_full = smoke._create_trace_report(_FakeCluster(), {}, k_run_ref, "n1")
    assert js_full["_pages_complete"] is True
    assert js_full["root_node_id"] == "zzz-root"
    assert len(js_full["nodes"]) == len(v_nodes)
    assert smoke._find_edge(js_full, "initialized_from", "zzz-root", "node-ckpt") is not None


def test_create_trace_report_rejects_later_page_with_wrong_step(monkeypatch):
    """后页 cursor 步长不合法：即便根/边都在后页，也必须失败（不得靠"读到了"就通过）。"""
    v_filler = _filler_nodes(55)
    v_nodes = v_filler + [{"node_id": "zzz-tail", "ref": {"kind": "run", "id": "t"},
                           "state": "KNOWN"}]
    js_meta = _full_report_meta(counts={"nodes": len(v_nodes), "edges": 0, "gaps": 0,
                                        "impacts": 0})
    js_doc = dict(_page(js_meta, v_nodes=v_nodes), root=k_run_ref)
    # 首页按服务端切片给出 50 行（cursor=50）；续页却声称 cursor 已到 55、而本页只给 1 行
    # → 偏移步长与切片不一致（期望 min(50, 55-50)=5 行）。必须在标记完整之前失败。
    v_pages = [dict(js_doc, nodes=v_nodes[:50], edges=[], gaps=[], impacts=[],
                    next_cursor="50", has_next_page=True),
               dict(js_doc, nodes=v_nodes[50:51], edges=[], gaps=[], impacts=[],
                    next_cursor="55", has_next_page=True)]
    _install_paged_query_fake(monkeypatch, js_doc, v_trace_pages=v_pages)
    with pytest.raises(RuntimeError) as exc_info:
        smoke._create_trace_report(_FakeCluster(), {}, k_run_ref, "n1")
    assert ("偏移步长" in str(exc_info.value)
            or "收口" in str(exc_info.value)), str(exc_info.value)
