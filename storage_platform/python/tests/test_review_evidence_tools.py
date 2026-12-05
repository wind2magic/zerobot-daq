"""证据工具不得把缺样本、重置或历史上下文误判为通过。"""
from __future__ import annotations
import importlib.util
import threading
from pathlib import Path

import pytest


def load_tool(str_name):
    path = Path(__file__).resolve().parents[2] / "scripts" / (str_name + ".py")
    spec = importlib.util.spec_from_file_location(str_name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def test_read_share_uses_counts_and_rejects_reset():
    tool = load_tool("measure_read_share")
    before = 'sp_requests_total{route="GET /v1/blobs/{id}",status="200"} 10\nsp_requests_total{route="POST /v1/uploads",status="201"} 10\n'
    after = 'sp_requests_total{route="GET /v1/blobs/{id}",status="200"} 90\nsp_requests_total{route="POST /v1/uploads",status="201"} 30\n'
    assert tool.read_share(before, after)["read_ratio"] == .8
    assert tool.read_share(before, after)["lease_read_review_triggered"]
    with pytest.raises(ValueError, match="重置"):
        tool.read_share(after, before)
    with pytest.raises(ValueError, match="没有业务请求"):
        tool.read_share(before, before)
    with pytest.raises(ValueError, match="缺少"):
        tool.read_share("", "")
    # 同一路由的另一状态码增长不能掩盖原序列重置。
    before = 'sp_requests_total{route="GET /v1/a",status="200"} 100\nsp_requests_total{route="GET /v1/a",status="503"} 0\n'
    after = 'sp_requests_total{route="GET /v1/a",status="200"} 1\nsp_requests_total{route="GET /v1/a",status="503"} 200\n'
    with pytest.raises(ValueError, match="重置"):
        tool.read_share(before, after)


def test_comment_gate_only_new_lines():
    tool = load_tool("check_review_comments")
    assert tool.added_numbered_comments("+++ b/src/a.cpp\n-// 评审 P1-2\n+// 约束见设计文档\n") == []
    assert len(tool.added_numbered_comments("+++ b/src/a.cpp\n+// 评审 B123-1\n+// 评审 P1-2\n")) == 2


def test_read_probe_stops_and_joins_active_threads():
    tool = load_tool("bench_write_path")
    event_stop = threading.Event()
    thread = threading.Thread(target=event_stop.wait)
    thread.start()
    try:
        tool.stop_probe_readers(event_stop, [thread])
        assert event_stop.is_set() and not thread.is_alive()
    finally:
        event_stop.set()
        thread.join(timeout=1)


def test_read_probe_rejects_an_unclosed_window():
    tool = load_tool("bench_write_path")

    class BlockedProbe:
        def join(self, timeout):
            pass

        def is_alive(self):
            return True

    with pytest.raises(RuntimeError, match="重叠窗口"):
        tool.stop_probe_readers(threading.Event(), [BlockedProbe()])
