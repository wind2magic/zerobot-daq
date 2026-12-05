"""D4 第三波：sp-admin `gc dispose-tombstone` 的人工确认门与接线。

修复前：不可规范化 GC 墓碑（generation=0 / 缺字段 / 坏副本集合）没有任何处置入口——
启用 `chunk_gc_v2` 后旧 purge 不再认领它们，也不被任何完成命令消费，只能永久滞留。
本用例只覆盖"显式处置"的**入口约束**（不需要服务二进制）：

- 没有 `--confirm` 一律拒绝（处置会删除复制墓碑，必须先按 `inspect-state` 的
  `chunk_gc_v2` 盘点核对现场）；
- `--reason` 必填（只读处置记录要能回答"为什么结束这条未知清理义务"）；
- argparse 已注册 `gc dispose-tombstone`，handler 名可解析；
- 成功路径只**入队**（退出码 0 不等于已处置），并把动作与理由原样交给
  `bootstrap-dispose-chunk-gc-tombstone`。
"""

from __future__ import annotations

import argparse
import sys
from pathlib import Path

import pytest

k_repo_root = Path(__file__).resolve().parents[2]
k_python_root = k_repo_root / "python"
if str(k_python_root) not in sys.path:
    sys.path.insert(0, str(k_python_root))

from sp_admin import cli, gc  # noqa: E402

k_chunk_id = "a" * 64


def _make_args(**kwargs) -> argparse.Namespace:
    map_base = {
        "chunk_id": k_chunk_id,
        "action": "delete",
        "reason": "operator-confirmed-no-scope",
        "confirm": True,
        "storage_root": "/nonexistent-storage-root",
        "server_bin": None,
        "json": False,
    }
    map_base.update(kwargs)
    return argparse.Namespace(**map_base)


def test_dispose_requires_confirm() -> None:
    """没有 --confirm：拒绝（处置是删除复制墓碑，不能靠默认值放行）。"""

    with pytest.raises(gc.AdminError):
        gc.cmd_gc_dispose_tombstone(_make_args(confirm=False))


def test_dispose_requires_reason() -> None:
    """理由必填：空理由的处置等于静默删除，无法审计。"""

    with pytest.raises(gc.AdminError):
        gc.cmd_gc_dispose_tombstone(_make_args(reason="   "))


def test_cli_registers_gc_dispose() -> None:
    """argparse 注册 + handler 解析（接线判据，不依赖真实二进制）。"""

    parser = cli.build_parser()
    ns_args = parser.parse_args(
        [
            "gc",
            "dispose-tombstone",
            "--chunk-id",
            k_chunk_id,
            "--action",
            "quarantine",
            "--reason",
            "keep-as-evidence",
            "--confirm",
        ]
    )
    assert ns_args.fn == "cmd_gc_dispose_tombstone"
    assert cli.resolve_handler(ns_args.fn) is gc.cmd_gc_dispose_tombstone


def test_dispose_enqueues_with_action_and_reason(monkeypatch) -> None:
    """成功路径只入队：argv 指向 bootstrap 子命令，动作与理由原样传递，输出不含"已生效"。"""

    v_seen: list = []

    def _fake_run(v_argv, str_root, opt_bin):
        v_seen.append(list(v_argv))
        return {"status": "QUEUED", "admin_op_id": "op-1", "queue_seq": 7}, "", ""

    monkeypatch.setattr(gc, "run_bootstrap_json", _fake_run)
    ns_args = _make_args(action="quarantine")
    assert gc.cmd_gc_dispose_tombstone(ns_args) == 0
    assert v_seen and v_seen[0][0] == "bootstrap-dispose-chunk-gc-tombstone"
    assert v_seen[0][1] == k_chunk_id
    assert v_seen[0][2] == "quarantine"
    assert v_seen[0][3] == "operator-confirmed-no-scope"
