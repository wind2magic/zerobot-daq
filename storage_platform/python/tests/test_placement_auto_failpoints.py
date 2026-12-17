"""P3 自动 Placement 的注入构建用例（module-level opt-in）。

需要 `-DSP_ENABLE_FAILPOINTS=ON` 的二进制。普通全量套件在未设置 `SP_FAILPOINT_TEST=1`
时只记一个模块级 skip，不占用 `scripts/ci_local.sh` 的串行 skip 预算。

复用 `test_placement_migration` 的三→四 voter、128 对象现场与自动迁移驱动；本模块只提供
受控样本/崩溃注入的入口。普通手动迁移与 Membership 容量字段用例仍在该普通模块中。
"""
from __future__ import annotations

import os

import pytest

import sp_server

from test_placement_migration import _run_placement_migration

sp_server.server_bin_or_skip()
if os.environ.get("SP_FAILPOINT_TEST", "").strip().lower() not in {"1", "true", "yes", "on"}:
    pytest.skip("自动 Placement 注入用例需要 SP_FAILPOINT_TEST=1 与 failpoint 构建",
                allow_module_level=True)


def test_auto_placement_success(tmp_path, monkeypatch, capfd):
    _run_placement_migration(tmp_path, monkeypatch, capfd, str_mode="auto_success")


def test_auto_placement_default_budget_no_begin(tmp_path, monkeypatch, capfd):
    _run_placement_migration(tmp_path, monkeypatch, capfd, str_mode="auto_disabled")


def test_auto_placement_stale_sample_no_begin(tmp_path, monkeypatch, capfd):
    _run_placement_migration(tmp_path, monkeypatch, capfd, str_mode="auto_stale")


def test_auto_placement_missing_sample_no_begin(tmp_path, monkeypatch, capfd):
    _run_placement_migration(tmp_path, monkeypatch, capfd, str_mode="auto_missing")


def test_auto_placement_usage_increase_during_scan_aborts(tmp_path, monkeypatch, capfd):
    _run_placement_migration(tmp_path, monkeypatch, capfd,
                             str_mode="auto_inflate_during_scan")


def test_auto_placement_resumes_planning_after_leader_crash(tmp_path, monkeypatch, capfd):
    _run_placement_migration(tmp_path, monkeypatch, capfd, str_mode="auto_crash_planning")


def test_auto_placement_offline_peer_can_clear_planning(tmp_path, monkeypatch, capfd):
    _run_placement_migration(tmp_path, monkeypatch, capfd,
                             str_mode="auto_crash_planning_offline_peer")


def test_cv47_report_post_pauses_during_planning(tmp_path, monkeypatch, capfd):
    """PLANNING 期间真实 report POST 必须 503 reservation_stale，恢复后同 key 成功。"""
    _run_placement_migration(tmp_path, monkeypatch, capfd, str_mode="cv47_report_pause")
