"""sp_tmp_bytes 的统计范围与采集失败处理（批次 5 §6.2-06，决策设计 D5）。

判据：sp_tmp_bytes 汇总 HTTP 临时目录 + 既有 tmp 目录 + 引擎 staging 的普通文件逻辑字节；
目录不存在按 0；扫描失败不得输出部分总量或沿用旧值——该次输出 Prometheus NaN 并计入
sp_tmp_bytes_collection_errors_total，其他健康指标仍可读；恢复后回到整数样本。readiness 的
status/database/storage/*_detail 字段与 200/503 语义不变。

需要已编译的 storage-server；未满足时跳过。
"""

from __future__ import annotations

import os
import re
import time
import uuid
from pathlib import Path

import pytest
import requests as rq

import sp_server

sp_server.server_bin_or_skip()


def _metric_sample(str_text: str, str_name: str) -> str | None:
    for str_line in str_text.splitlines():
        if str_line.startswith(str_name + " "):
            return str_line.split(" ", 1)[1].strip()
    return None


@pytest.fixture(scope="module")
def server(tmp_path_factory):
    path_root = tmp_path_factory.mktemp("storage-tmpbytes")
    proc, str_endpoint = sp_server.launch_server(path_root, {"METRICS_REFRESH_SECONDS": "1"}, str_log_tag="sp-tmpbytes")
    yield {"endpoint": str_endpoint, "root": path_root}
    sp_server.terminate(proc)


def _wait_metrics(str_endpoint, fn_predicate):
    deadline = time.monotonic() + 15
    text = ""
    while time.monotonic() < deadline:
        response = rq.get(f"{str_endpoint}/metrics", timeout=5)
        assert response.status_code == 200
        text = response.text
        if fn_predicate(text):
            return text
        time.sleep(.1)
    raise AssertionError("后台采样未达到预期: " + text)


def test_tmp_bytes_covers_tmp_http_and_staging(server):
    str_endpoint = server["endpoint"]
    path_root = Path(server["root"])
    str_before = _metric_sample(_wait_metrics(str_endpoint,
        lambda text: _metric_sample(text, "sp_tmp_bytes") not in (None, "NaN")), "sp_tmp_bytes")
    assert str_before is not None and str_before != "NaN", str_before
    n_before = int(str_before)

    (path_root / "tmp").mkdir(exist_ok=True)
    (path_root / "http").mkdir(exist_ok=True)
    (path_root / "staging" / "req-1").mkdir(parents=True, exist_ok=True)
    (path_root / "tmp" / "upload-1.part").write_bytes(b"a" * 10)
    (path_root / "http" / f"body-{uuid.uuid4().hex}.tmp").write_bytes(b"b" * 5)
    (path_root / "staging" / "req-1" / "chunk.tmp").write_bytes(b"c" * 7)
    # 符号链接不得跟随计入（只统计普通文件）。
    os.symlink(path_root / "tmp" / "upload-1.part", path_root / "http" / "link.tmp")

    str_after = _metric_sample(_wait_metrics(str_endpoint,
        lambda text: _metric_sample(text, "sp_tmp_bytes") == str(n_before + 22)), "sp_tmp_bytes")
    assert str_after is not None, str_after
    assert int(str_after) == n_before + 22, (str_before, str_after)


def test_scan_failure_renders_nan_and_counts_error(server):
    str_endpoint = server["endpoint"]
    path_root = Path(server["root"])
    path_http = path_root / "http"
    path_http.chmod(0o000)
    try:
        text = _wait_metrics(str_endpoint, lambda text: _metric_sample(text, "sp_tmp_bytes") == "NaN")
        n_errors_before = float(_metric_sample(text,
                                               "sp_tmp_bytes_collection_errors_total") or 0)
        text2 = _wait_metrics(str_endpoint, lambda text: float(_metric_sample(text,
            "sp_tmp_bytes_collection_errors_total") or 0) > n_errors_before)
        # 同一次抓取里其他健康指标仍可读（不是整个端点失败）。
        assert _metric_sample(text2, "sp_disk_available_ratio") is not None
    finally:
        path_http.chmod(0o755)

    str_recovered = _metric_sample(_wait_metrics(str_endpoint,
        lambda text: _metric_sample(text, "sp_tmp_bytes") not in (None, "NaN")), "sp_tmp_bytes")
    assert str_recovered is not None and str_recovered != "NaN", str_recovered


def test_readiness_fields_are_unchanged(server):
    str_endpoint = server["endpoint"]
    res = rq.get(f"{str_endpoint}/health/ready", timeout=30)
    assert res.status_code == 200, res.text
    js_body = res.json()
    for str_field in ("status", "database", "storage", "database_detail", "storage_detail"):
        assert str_field in js_body, js_body
    assert js_body["storage"] is True and js_body["storage_detail"] == "ok", js_body
    d_ratio = js_body.get("disk_free_ratio")
    assert isinstance(d_ratio, (int, float)) and 0.0 <= d_ratio <= 1.0, js_body

