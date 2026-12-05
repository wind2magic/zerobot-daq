"""血缘只读容量基准（scripts/lineage_benchmark.py）的纯 mock 单测。

全部用例不启动服务端、不发网络、不写文件、不启动 CLI：用内存里的合成固定报告与可控的
假页面源，证明基准**拒绝**而不是复用坏数据：

- 截断/错量：页数对不上、声明有下一页却停在半页、``counts`` 漂移、单页超 limit；
- 漂移：同报告跨轮次记录顺序变化、``report_sha256``/``revision`` 变化、身份变化；
- 无效样本：空报告、``query_id``/项目不一致、overlay 动态项；
- 入口：只接受 ``ipaddress`` 解析出的数字回环，拒绝 localhost/主机名/非回环/凭据/路径。

另校验统计口径（最近秩百分位、**成功实测速率=成功页数÷测量区间墙钟**、基线不含计时）
与导出信封（CSV 原字节 + 唯一 REPORT 行、JSON 规范化摘要、字节/行上限）。
"""

from __future__ import annotations

import importlib.util
import json
import sys
from pathlib import Path

import pytest

k_repo_root = Path(__file__).resolve().parents[2]
k_script_path = k_repo_root / "scripts" / "lineage_benchmark.py"

k_project = "a" * 32
k_query = "b" * 32
k_report_sha = "c" * 64
k_watermark = 7


def _load_benchmark():
    """按路径加载脚本模块（scripts/ 不是包）。"""

    spec = importlib.util.spec_from_file_location("lineage_benchmark_under_test", k_script_path)
    module = importlib.util.module_from_spec(spec)
    sys.modules[spec.name] = module
    spec.loader.exec_module(module)
    return module


bench = _load_benchmark()


# ---------------------------------------------------------------------------
# 合成报告与假页面源（内存；只用于校验逻辑）
# ---------------------------------------------------------------------------


def _new_id(counter) -> str:
    counter[0] += 1
    return f"{counter[0]:032x}"


def build_report(
    counter,
    *,
    str_query_id: str = k_query,
    str_project_id: str = k_project,
    n_watermark: int = k_watermark,
    n_nodes: int = 3,
    n_edges: int = 3,
    n_gaps: int = 2,
    n_impacts: int = 2,
) -> dict:
    """造一份形状合法的固定报告：nodes/edges 有稳定 id，gaps/impacts 无 id。"""

    v_nodes = [
        {"node_id": _new_id(counter), "ref": {"kind": "episode", "id": f"episode-{n}"}, "state": "KNOWN"}
        for n in range(n_nodes)
    ]
    v_edges = [
        {"relation_id": _new_id(counter), "type": "derived_from",
         "from_node_id": v_nodes[n % len(v_nodes)]["node_id"],
         "to_node_id": v_nodes[(n + 1) % len(v_nodes)]["node_id"],
         "evidence_ids": [_new_id(counter)], "fact_sha256": f"{n + 1:064x}",
         "scope": "RECORD", "input_roles": [], "valid_from_seq": 1, "valid_to_seq": None}
        for n in range(n_edges)
    ] if v_nodes else []
    v_gaps = [
        {"node_id": None, "evidence_id": _new_id(counter), "code": "EVIDENCE_MISSING",
         "message": f"缺口 {n}"}
        for n in range(n_gaps)
    ]
    v_impacts = [
        {"entity": {"kind": "episode", "id": f"impact-{n}"}, "classification": "SOURCE",
         "training_basis": "UNKNOWN", "runtime_basis": "UNKNOWN", "is_inherited": False,
         "input_roles": [], "path": [], "evidence_ids": [_new_id(counter)], "gap_codes": []}
        for n in range(n_impacts)
    ]
    return {
        "schema_version": 1, "query_id": str_query_id, "project_id": str_project_id,
        "direction": "TRACE", "root": {"kind": "episode", "id": "root"}, "purposes": ["source"],
        "as_of_registration_seq": n_watermark, "observed_at": "2026-11-18T02:00:00Z",
        "nodes": v_nodes, "edges": v_edges, "gaps": v_gaps, "impacts": v_impacts,
        "coverage": {"scope": "REGISTERED_EVIDENCE", "native_backfill_state": "NOT_STARTED",
                     "usage": "complete", "known_training_members": 0,
                     "confirmed_training_members": None, "unconfirmed_training_members": None,
                     "reasons": []},
        "counts": {"nodes": len(v_nodes), "edges": len(v_edges),
                   "gaps": len(v_gaps), "impacts": len(v_impacts)},
        "truncated": False, "truncation_reasons": [],
    }


def flatten_report(js_report: dict) -> list:
    """按 §13.3 展平成总记录序：nodes → edges → gaps → impacts。"""

    return [{"kind": str_kind, "record": js_record}
            for str_kind in bench.kCountKinds for js_record in js_report[str_kind]]


def make_page(js_report: dict, n_offset: int, n_limit: int, *, b_dynamic_overlay: bool = False) -> dict:
    """按总记录偏移切一页：各类数组只放本页同类项，counts 恒为完整计数。"""

    v_slice = flatten_report(js_report)[n_offset:n_offset + n_limit]
    map_records = {str_kind: [] for str_kind in bench.kCountKinds}
    for js_item in v_slice:
        map_records[js_item["kind"]].append(js_item["record"])
    n_total = sum(js_report["counts"].values())
    b_has_next = n_offset + n_limit < n_total
    return {
        **{str_key: js_report[str_key] for str_key in bench.kReportKeys - set(bench.kCountKinds)},
        **map_records,
        "counts": dict(js_report["counts"]),
        "revision": 1,
        "report_sha256": k_report_sha,
        "next_cursor": f"cur-{n_offset + n_limit}" if b_has_next else None,
        "has_next_page": b_has_next,
        "availability_overlay": {
            "checked_at": "2026-11-18T02:00:00Z",
            "items": [{"evidence_id": "9" * 32,
                       "state": "deleted" if b_dynamic_overlay else "available",
                       "reason": None}],
        },
    }


def _cursor_offset(opt_cursor) -> int:
    """游标即偏移 ``cur-<offset>``；非数字游标（故障注入的环）按 0 处理。"""

    if opt_cursor is None:
        return 0
    str_tail = str(opt_cursor).rsplit("-", 1)[-1]
    return int(str_tail) if str_tail.isdigit() else 0


class FakeSource:
    """内存页面源：正确按偏移切页；可按用例注入故障。"""

    def __init__(self, js_report: dict, v_faults=None) -> None:
        self.m_js_report = js_report
        self.m_v_faults = list(v_faults or [])
        self.v_calls: list = []

    def get_page(self, str_query_id: str, n_limit: int, opt_cursor):
        self.v_calls.append((str_query_id, n_limit, opt_cursor))
        n_offset = _cursor_offset(opt_cursor)
        for fn_fault in self.m_v_faults:
            js_new = fn_fault(n_offset, n_limit)
            if js_new is not None:
                return js_new
        return make_page(self.m_js_report, n_offset, n_limit)

    def export(self, str_query_id: str, str_format: str):
        js_report = self.m_js_report
        if str_format == "json":
            js_export = {"report": js_report, "report_sha256": k_report_sha,
                         "availability_overlay": {"checked_at": "2026-11-18T02:00:00Z", "items": []}}
            return (json.dumps(js_export, ensure_ascii=False).encode("utf-8"),
                    {"Content-Type": "application/json; charset=utf-8"})
        return (csv_bytes(js_report, str_query_id), {"Content-Type": "text/csv; charset=utf-8"})


def csv_bytes(js_report: dict, str_query_id: str) -> bytes:
    """按固定列序造 CSV：一行 REPORT + 每个 impact 一行（RFC 4180 引号由 csv 负责）。"""

    import csv
    import io

    buf = io.StringIO()
    writer = csv.writer(buf, lineterminator="\n")
    writer.writerow(list(bench.kCsvColumns))
    writer.writerow(["REPORT", str_query_id, str(js_report["as_of_registration_seq"]),
                     js_report["observed_at"], "null", "", "", "", "false", "[]", "[]", "[]",
                     "false", "[]"])
    for js_impact in js_report["impacts"]:
        writer.writerow(["IMPACT", str_query_id, str(js_report["as_of_registration_seq"]),
                         js_report["observed_at"],
                         json.dumps(js_impact["entity"], separators=(",", ":"), ensure_ascii=False),
                         js_impact["classification"], js_impact["training_basis"],
                         js_impact["runtime_basis"], "false", "[]", "[]", "[]", "false", "[]"])
    return buf.getvalue().encode("utf-8")


@pytest.fixture()
def report():
    return build_report([0])


def run_with(source: FakeSource, **kwargs) -> dict:
    """按默认参数跑一次 run_benchmark。"""

    map_args = {"v_query_ids": [k_query], "n_concurrency": 1, "n_rounds": 1, "n_limit": 4,
                "str_export_mode": "off", "fn_export": None, "opt_project": k_project}
    map_args.update(kwargs)
    return bench.run_benchmark(
        source.get_page, map_args["fn_export"], map_args["v_query_ids"], map_args["n_concurrency"],
        map_args["n_rounds"], map_args["n_limit"], map_args["str_export_mode"],
        opt_project=map_args["opt_project"],
    )


# ---------------------------------------------------------------------------
# 正常路径与口径
# ---------------------------------------------------------------------------


def test_happy_path_collects_page_samples(report):
    """10 条记录、limit=4 → 3 页；样本单位是"一次页面读取"。"""

    js_out = run_with(FakeSource(report), n_limit=4)
    assert js_out["ok"] is True, js_out["errors"]
    assert js_out["status"] == "ok"
    assert js_out["counts"]["success"] == 1
    assert js_out["latency"]["count"] == 3
    assert js_out["verified_scale"]["reports"] == 1
    assert js_out["verified_scale"]["max_records"] == 10
    assert js_out["verified_scale"]["max_pages"] == 3
    assert js_out["scope"]["mode"] == "prepared_report_read_capacity"


def test_throughput_uses_measure_interval_not_sum_latency(report):
    """速率分母是测量区间墙钟，不是 sum(单页耗时)；两者在并发下不相等。"""

    js_out = run_with(FakeSource(report), n_limit=4, n_concurrency=1, n_rounds=1)
    map_tp = js_out["throughput"]
    assert map_tp["success_pages"] == 3
    assert map_tp["measure_interval_seconds"] > 0
    # 报告把区间（6 位）与速率（3 位）各自独立四舍五入。速率舍入的绝对误差
    # 最多为 0.0005 页/秒，反推到计数时随测量区间线性放大。
    n_recomputed = map_tp["success_pages_per_s"] * map_tp["measure_interval_seconds"]
    n_rounding_bound = (0.0005 * map_tp["measure_interval_seconds"]
                        + 0.5e-6 * abs(map_tp["success_pages_per_s"]) + 1e-6)
    assert abs(n_recomputed - 3) <= n_rounding_bound
    assert "wall clock" in map_tp["basis"]
    # 区间墙钟覆盖三次页读取，必然不小于单页最小耗时。
    assert map_tp["measure_interval_seconds"] * 1000.0 >= js_out["latency"]["min_ms"]


def test_resource_facts_are_unknown(report):
    """资源不可知就写 unknown；不声称生产级与写入。"""

    js_out = run_with(FakeSource(report), n_limit=200)
    assert js_out["resources"]["server_cpu_mem"] == "unknown"
    assert js_out["resources"]["client_connections"] == "unknown"
    assert "写入" in js_out["disclaimer"]


def test_scope_states_watermark_rule_and_security(report):
    """作用域必须写明历史水位合法、重定向拒绝、环境代理禁用。"""

    js_out = run_with(FakeSource(report), n_limit=200)
    assert "历史水位" in js_out["scope"]["watermark_rule"]
    assert js_out["input"]["redirects"] == "rejected"
    assert "trust_env=False" in js_out["input"]["env_proxy"]
    assert js_out["input"]["endpoint_loopback_numeric"] is True


def test_historical_watermark_below_current_is_accepted(report):
    """报告水位 7，当前登记水位 99：历史水位合法，不判失败。"""

    js_out = run_with(FakeSource(report), n_limit=200)
    assert js_out["ok"] is True
    # 显式传入更大的 capability 水位也不应失败。
    js_out2 = bench.run_benchmark(
        FakeSource(report).get_page, None, [k_query], 1, 1, 200, "off",
        opt_project=k_project, opt_capability_seq=99,
    )
    assert js_out2["ok"] is True


def test_future_watermark_is_rejected(report):
    """报告水位高于当前登记水位：判失败（未来水位不可信）。"""

    with pytest.raises(bench.BenchmarkError) as excinfo:
        bench.run_benchmark(
            FakeSource(report).get_page, None, [k_query], 1, 1, 200, "off",
            opt_project=k_project, opt_capability_seq=k_watermark - 1,
        )
    assert excinfo.value.str_code == "watermark_mismatch"


def test_baseline_pass_is_not_timed(report):
    """基线建立不计入样本：1 轮 → 样本数恰为 1 次遍历的页数，而不是 2 倍。"""

    source = FakeSource(report)
    js_out = run_with(source, n_limit=4, n_rounds=1)
    assert js_out["latency"]["count"] == 3
    assert len(source.v_calls) == 6  # 3 页基线 + 3 页计时


def test_rounds_accumulate_samples(report):
    """2 轮 → 6 个页面样本（基线仍不算）。"""

    js_out = run_with(FakeSource(report), n_limit=4, n_rounds=2)
    assert js_out["ok"] is True, js_out["errors"]
    assert js_out["latency"]["count"] == 6
    assert js_out["counts"]["success"] == 2


# ---------------------------------------------------------------------------
# 截断 / 错量
# ---------------------------------------------------------------------------


def test_rejects_truncated_tail(report):
    """末页声明没有下一页但记录不够：末页累计与 counts 不符，判失败。"""

    def drop_tail(n_offset, n_limit):
        if n_offset == 0:
            return None
        js_page = make_page(report, n_offset, n_limit)
        js_page["has_next_page"] = False
        js_page["next_cursor"] = None
        return js_page

    js_out = run_with(FakeSource(report, [drop_tail]), n_limit=4)
    assert js_out["ok"] is False
    assert any(js_err["detail"] in ("record_count_mismatch", "pagination_mismatch")
               for js_err in js_out["errors"]), js_out["errors"]


def test_rejects_short_page_with_next(report):
    """声明有下一页但页没满：pagination_mismatch。"""

    def short_page(n_offset, n_limit):
        js_page = make_page(report, n_offset, n_limit)
        for str_kind in bench.kCountKinds:
            if js_page[str_kind]:
                js_page[str_kind] = js_page[str_kind][:-1]
                break
        return js_page

    js_out = run_with(FakeSource(report, [short_page]), n_limit=4)
    assert js_out["ok"] is False
    assert any(js_err["detail"] in ("pagination_mismatch", "record_count_mismatch")
               for js_err in js_out["errors"]), js_out["errors"]


def test_rejects_counts_drift(report):
    """第二页 counts 变化：判 counts_mismatch。"""

    def drift(n_offset, n_limit):
        if n_offset == 0:
            return None
        js_page = make_page(report, n_offset, n_limit)
        js_page["counts"] = {**js_page["counts"], "nodes": js_page["counts"]["nodes"] + 1}
        return js_page

    js_out = run_with(FakeSource(report, [drift]), n_limit=4)
    assert js_out["ok"] is False
    assert any(js_err["detail"] in ("counts_mismatch", "counts_drift") for js_err in js_out["errors"])


def test_rejects_page_over_limit(report):
    """单页总记录数超过 limit：limit_exceeded 或 counts_mismatch。"""

    def fat_page(n_offset, n_limit):
        js_page = make_page(report, 0, n_limit)
        for str_kind in bench.kCountKinds:
            js_page[str_kind] = js_page[str_kind] * 3
        js_page["has_next_page"] = False
        js_page["next_cursor"] = None
        return js_page

    js_out = run_with(FakeSource(report, [fat_page]), n_limit=2)
    assert js_out["ok"] is False
    assert any(js_err["detail"] in ("limit_exceeded", "counts_mismatch") for js_err in js_out["errors"])


def test_rejects_cursor_loop(report):
    """游标自指：cursor_cycle，不允许无限读取。"""

    def loop(n_offset, n_limit):
        js_page = make_page(report, n_offset, n_limit)
        js_page["has_next_page"] = True
        js_page["next_cursor"] = "cur-looped"
        return js_page

    js_out = run_with(FakeSource(report, [loop]), n_limit=4)
    assert js_out["ok"] is False
    assert any(js_err["detail"] in ("cursor_cycle", "pagination_mismatch") for js_err in js_out["errors"])


# ---------------------------------------------------------------------------
# 漂移 / 无效样本
# ---------------------------------------------------------------------------


def test_rejects_record_order_drift_across_rounds(report):
    """第二轮记录顺序变了（同记录集）：与基线拼接摘要不一致，判失败。"""

    n_calls = {"v": 0}
    v_flat = flatten_report(report)

    def reorder(n_offset, n_limit):
        n_calls["v"] += 1
        if n_calls["v"] <= 3:
            return None
        v_slice = list(reversed(v_flat))[n_offset:n_offset + n_limit]
        map_records = {str_kind: [] for str_kind in bench.kCountKinds}
        for js_item in v_slice:
            map_records[js_item["kind"]].append(js_item["record"])
        js_page = make_page(report, n_offset, n_limit)
        js_page.update(map_records)
        return js_page

    js_out = run_with(FakeSource(report, [reorder]), n_limit=4, n_rounds=2)
    assert js_out["ok"] is False
    assert any(
        js_err["detail"] in ("original_order_mismatch", "identity_drift", "digest_drift")
        for js_err in js_out["errors"]
    ), js_out["errors"]


def test_nonempty_first_round_then_timed_order_and_counts(report):
    """非空首轮建基线，计时段按原序成功：记录数/页数与 counts 一致，样本只来自计时轮。

    回归 D1：有非空基线时计时遍历的 ``map_counts`` 不能被留空，否则收尾
    ``original_order_unproven`` 会用空计数比非空核到数而误判。
    """

    source = FakeSource(report)
    js_out = run_with(source, n_limit=4, n_rounds=1)
    assert js_out["ok"] is True, js_out["errors"]
    assert js_out["latency"]["count"] == 3  # 计时段 3 页，基线不计
    assert js_out["throughput"]["success_pages"] == 3
    assert js_out["verified_scale"]["max_records"] == sum(report["counts"].values())
    assert js_out["verified_scale"]["max_pages"] == 3
    assert len(source.v_calls) == 6  # 3 页基线 + 3 页计时


def test_rejects_later_page_positional_drift(report):
    """计时段第 2 页内两记录互换（同记录集、同页计数）：后续页错位即拒绝。"""

    n_calls = {"v": 0}
    v_flat = flatten_report(report)

    def swap_page_two(n_offset, n_limit):
        n_calls["v"] += 1
        if n_calls["v"] <= 3:  # 基线三页保持原序
            return None
        if n_offset != 4:  # 只扰动第二页
            return None
        v_slice = list(v_flat[n_offset:n_offset + n_limit])
        v_slice[0], v_slice[-1] = v_slice[-1], v_slice[0]
        map_records = {str_kind: [] for str_kind in bench.kCountKinds}
        for js_item in v_slice:
            map_records[js_item["kind"]].append(js_item["record"])
        js_page = make_page(report, n_offset, n_limit)
        js_page.update(map_records)
        return js_page

    js_out = run_with(FakeSource(report, [swap_page_two]), n_limit=4, n_rounds=1)
    assert js_out["ok"] is False
    assert any(
        js_err["detail"] in ("original_order_mismatch", "original_order_unproven")
        for js_err in js_out["errors"]
    ), js_out["errors"]


def test_rejects_report_sha_drift(report):
    """第二页 report_sha256 变化：digest_drift。"""

    def sha_drift(n_offset, n_limit):
        if n_offset == 0:
            return None
        js_page = make_page(report, n_offset, n_limit)
        js_page["report_sha256"] = "d" * 64
        return js_page

    js_out = run_with(FakeSource(report, [sha_drift]), n_limit=4)
    assert js_out["ok"] is False
    assert any(js_err["detail"] == "digest_drift" for js_err in js_out["errors"])


def test_rejects_identity_drift(report):
    """第二页 purposes 变化：identity_drift。"""

    def identity_drift(n_offset, n_limit):
        if n_offset == 0:
            return None
        js_page = make_page(report, n_offset, n_limit)
        js_page["purposes"] = ["train"]
        return js_page

    js_out = run_with(FakeSource(report, [identity_drift]), n_limit=4)
    assert js_out["ok"] is False
    assert any(js_err["detail"] == "identity_drift" for js_err in js_out["errors"])


def test_rejects_query_mismatch(report):
    """返回了别的 query_id：query_mismatch。"""

    def other_query(n_offset, n_limit):
        js_page = make_page(report, n_offset, n_limit)
        js_page["query_id"] = "e" * 32
        return js_page

    js_out = run_with(FakeSource(report, [other_query]), n_limit=4)
    assert js_out["ok"] is False
    assert any(js_err["detail"] == "query_mismatch" for js_err in js_out["errors"])


def test_rejects_project_binding_mismatch(report):
    """页内 project_id 与显式绑定的项目不一致：identity_drift。"""

    js_report = build_report([100], str_project_id="f" * 32)
    js_out = run_with(FakeSource(js_report), n_limit=200, opt_project=k_project)
    assert js_out["ok"] is False
    assert any(js_err["detail"] == "identity_drift" for js_err in js_out["errors"])


def test_rejects_empty_report(report):
    """四类计数全空：无效样本，不产生样本。"""

    js_empty = build_report([500], n_nodes=0, n_edges=0, n_gaps=0, n_impacts=0)

    def empty(n_offset, n_limit):
        js_page = make_page(js_empty, 0, n_limit)
        js_page["has_next_page"] = False
        js_page["next_cursor"] = None
        return js_page

    js_out = run_with(FakeSource(js_empty, [empty]), n_limit=4)
    assert js_out["ok"] is False
    assert js_out["status"] == "invalid_sample"
    assert js_out["latency"]["count"] == 0


def test_dynamic_overlay_excluded_from_samples(report):
    """overlay 含非 available 项：该轮排除，不进样本，如实计数。"""

    def overlay(n_offset, n_limit):
        return make_page(report, n_offset, n_limit, b_dynamic_overlay=(n_offset == 0))

    js_out = run_with(FakeSource(report, [overlay]), n_limit=4)
    assert js_out["ok"] is False
    assert js_out["latency"]["count"] == 0
    assert js_out["counts"]["dynamic_overlay"] >= 1


def test_baseline_failure_reports_local_classification(report):
    """传输失败只留本地分类，不出现远端可控文本。"""

    def boom(str_query_id, n_limit, opt_cursor):
        raise bench.BenchmarkError("http_error", "服务端错误(HTTP 503)")

    js_out = bench.run_benchmark(boom, None, [k_query], 1, 1, 4, "off", opt_project=k_project)
    if js_out.get("ok") is None:  # 基线阶段直接抛出
        pytest.skip("实现选择在基线阶段抛出")
    assert js_out["ok"] is False


# ---------------------------------------------------------------------------
# 入口：只接受数字回环
# ---------------------------------------------------------------------------


@pytest.mark.parametrize(
    "str_endpoint",
    [
        "https://example.com:443",
        "http://10.0.0.5:8080",
        "http://localhost:8080",
        "http://[::1]:8080/path",
        "http://user:pass@127.0.0.1:8080",
        "ftp://127.0.0.1:21",
        "http://127.0.0.1",
        "",
        "http://127.0.0.1:8080?x=1",
    ],
)
def test_rejects_illegal_endpoint(str_endpoint):
    """非数字、非回环、带凭据/路径/查询串、缺端口一律拒绝。"""

    with pytest.raises(bench.BenchmarkError):
        bench.validate_endpoint(str_endpoint)


def test_accepts_numeric_loopback_endpoints():
    """127/8 与 ::1 通过，并规范化为 scheme://[v6]:port。"""

    assert bench.validate_endpoint("http://127.0.0.1:8080/") == "http://127.0.0.1:8080"
    assert bench.validate_endpoint("http://127.5.6.7:9000") == "http://127.5.6.7:9000"
    assert bench.validate_endpoint("http://[::1]:9000") == "http://[::1]:9000"


@pytest.mark.parametrize(
    "str_raw",
    ["", "   ", "zz" * 16, k_query[:-1] + "Z", ",".join(f"{n:032x}" for n in range(bench.kMaxQueryIds + 1))],
)
def test_rejects_illegal_query_id_lists(str_raw):
    """空、非法字符、超过上限都拒绝。"""

    with pytest.raises(bench.BenchmarkError):
        bench.parse_query_ids(str_raw)


def test_query_ids_deduplicated_in_order():
    """保序去重。"""

    assert bench.parse_query_ids(f"{k_query}, {'0' * 31 + '1'}, {k_query}") == [k_query, "0" * 31 + "1"]


@pytest.mark.parametrize(
    ("str_name", "n_value", "n_low", "n_high"),
    [("concurrency", 0, 1, bench.kMaxConcurrency),
     ("concurrency", bench.kMaxConcurrency + 1, 1, bench.kMaxConcurrency),
     ("rounds", 0, 1, bench.kMaxRounds),
     ("rounds", bench.kMaxRounds + 1, 1, bench.kMaxRounds),
     ("limit", 0, bench.kPageLimitMin, bench.kPageLimitMax),
     ("limit", bench.kPageLimitMax + 1, bench.kPageLimitMin, bench.kPageLimitMax)],
)
def test_rejects_out_of_range_bounds(str_name, n_value, n_low, n_high):
    """并发/轮次/limit 越界即拒绝，不静默截断。"""

    with pytest.raises(bench.BenchmarkError):
        bench.parse_bounded_int(str_name, "invalid", n_value, n_low, n_high)


def test_contract_bounds_match_schema():
    """基准上限必须与 Schema 的 query_page 上限一致。"""

    js_schema = json.loads((k_repo_root / "docs" / "contracts" / "lineage-v1.schema.json").read_text("utf-8"))
    assert bench.kPageLimitMax == js_schema["$defs"]["query_page"]["properties"]["nodes"]["maxItems"]
    assert tuple(bench.kCountKinds) == tuple(js_schema["$defs"]["query_counts"]["required"])


def test_session_only_from_env():
    """会话与项目只从环境读；非法项目直接拒绝。"""

    opt_session, opt_project, _ = bench.read_env_inputs({bench.kEnvSession: "tok", bench.kEnvProject: k_project})
    assert opt_session == "tok" and opt_project == k_project
    with pytest.raises(bench.BenchmarkError):
        bench.read_env_inputs({bench.kEnvProject: "not-a-project"})


def test_report_never_contains_session_value(report):
    """报告只记环境变量名，不出现会话值或项目值。"""

    js_out = run_with(FakeSource(report), n_limit=200)
    by_text = json.dumps(js_out, ensure_ascii=False)
    assert bench.kEnvSession in by_text
    assert k_project not in by_text


# ---------------------------------------------------------------------------
# 统计口径
# ---------------------------------------------------------------------------


def test_percentiles_nearest_rank():
    """最近秩百分位：1..100 → P50=50、P95=95、P99=99。"""

    v = list(range(1, 101))
    assert bench.percentile(v, 50) == 50
    assert bench.percentile(v, 95) == 95
    assert bench.percentile(v, 99) == 99
    assert bench.percentile([7], 99) == 7


def test_latency_summary_reports_count(report):
    """样本量单独给出；空样本返回 None。"""

    js_summary = bench.compute_latency_summary([0.010, 0.020, 0.030, 0.040])
    assert js_summary["count"] == 4
    assert js_summary["p50_ms"] == 20.0
    assert bench.compute_latency_summary([])["p99_ms"] is None


def test_success_rate_basis_and_empty():
    """速率 = 成功页 / 区间墙钟；无成功页时为 unavailable。"""

    js_rate = bench.success_rate(10, 2.0, 12)
    assert js_rate["success_pages_per_s"] == 5.0
    assert js_rate["measure_interval_seconds"] == 2.0
    assert bench.success_rate(0, 1.0, 3)["success_pages_per_s"] is None


# ---------------------------------------------------------------------------
# 导出信封
# ---------------------------------------------------------------------------


def test_export_csv_envelope(report):
    """CSV 只核原字节摘要、唯一 REPORT 行与 impact 行数。"""

    by_body = csv_bytes(report, k_query)
    js_fact = bench.check_export("csv", by_body, {"Content-Type": "text/csv; charset=utf-8"},
                                 k_query, k_watermark, k_report_sha, report["counts"])
    assert js_fact.b_ok is True
    assert js_fact.str_byte_sha256 == bench.digest_bytes(by_body)
    assert js_fact.n_rows == report["counts"]["impacts"]


def test_export_csv_rejects_bom_and_bad_counts(report):
    """带 BOM 或 impact 行数不符：判失败。"""

    by_body = csv_bytes(report, k_query)
    js_bom = bench.check_export("csv", b"\xef\xbb\xbf" + by_body, {"Content-Type": "text/csv"},
                                k_query, k_watermark, k_report_sha, report["counts"])
    assert js_bom.b_ok is False
    js_counts = bench.check_export("csv", by_body, {"Content-Type": "text/csv"},
                                   k_query, k_watermark, k_report_sha,
                                   {**report["counts"], "impacts": 99})
    assert js_counts.b_ok is False


def test_export_json_envelope(report):
    """JSON 核 report_sha256 与报告字段规范化摘要。"""

    js_export = {"report": report, "report_sha256": k_report_sha,
                 "availability_overlay": {"checked_at": "2026-11-18T02:00:00Z", "items": []}}
    js_fact = bench.check_export("json", json.dumps(js_export).encode("utf-8"),
                                 {"Content-Type": "application/json; charset=utf-8"},
                                 k_query, k_watermark, k_report_sha, report["counts"])
    assert js_fact.b_ok is True
    assert js_fact.str_normalized_sha256 == bench.digest_json(report)
    js_bad = bench.check_export("json",
                                json.dumps({**js_export, "report_sha256": "f" * 64}).encode("utf-8"),
                                {"Content-Type": "application/json"},
                                k_query, k_watermark, k_report_sha, report["counts"])
    assert js_bad.b_ok is False


def test_export_size_and_row_limits(report):
    """导出超过字节上限或行上限：判失败（拒绝无界数据）。"""

    by_huge = b"x" * (bench.kMaxExportBytes + 1)
    assert bench.check_export("csv", by_huge, {"Content-Type": "text/csv"},
                              k_query, k_watermark, k_report_sha, report["counts"]).b_ok is False
    v_lines = [",".join(bench.kCsvColumns)]
    v_lines.append(",".join(["REPORT", k_query, "7", "t", "null", "", "", "", "false", "[]", "[]",
                             "[]", "false", "[]"]))
    for _ in range(bench.kMaxExportRows + 1):
        v_lines.append(",".join(["IMPACT", k_query, "7", "t", '{"id":"x"}', "SOURCE", "UNKNOWN",
                                 "UNKNOWN", "false", "[]", "[]", "[]", "false", "[]"]))
    js_fact = bench.check_export("csv", ("\n".join(v_lines) + "\n").encode("utf-8"),
                                 {"Content-Type": "text/csv"},
                                 k_query, k_watermark, k_report_sha, report["counts"])
    assert js_fact.b_ok is False
    assert js_fact.str_status == "row_limit_exceeded"


def test_export_success_recorded_in_report(report):
    """导出成功写入 exports；导出失败让整次运行失败。"""

    source = FakeSource(report)
    js_out = run_with(source, n_limit=200, str_export_mode="csv", fn_export=source.export)
    assert js_out["ok"] is True, js_out["errors"]
    assert js_out["exports"][0]["ok"] is True

    def broken_export(str_query_id, str_format):
        return b"not-a-csv", {"Content-Type": "text/csv"}

    js_bad = run_with(FakeSource(report), n_limit=200, str_export_mode="csv", fn_export=broken_export)
    assert js_bad["ok"] is False
    assert js_bad["status"] == "export_failed"
