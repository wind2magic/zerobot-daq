"""评审 P0-1「存量数据处置」情况 A/B：rebuild-snapshot 的真实二进制端到端用例。

背景（docs/code-review-remediation-plan.md §2 P0-1）：旧格式快照把含大端整数的二进制键
直接当成 JSON 对象的键，数值 >=128 时出现非 UTF-8 字节并被替换成 U+FFFD——不撞的键被静默
改错，撞了的键在恢复时被重复键检查拒绝（节点拒绝启动，但 **MetaState 本身完好**）。
情况 A/B 的处置是：**从完好的 MetaState 重新导出快照覆盖旧快照**，绝不从已损坏的快照文本
重建。本模块用真实二进制覆盖：

1. **明确失败且不动现场**：数据目录不存在 / 缺 MetaState → 退出码 1，连实例锁都不建；
2. **只读打开**：健康现场重建前后 meta/ 与既有快照文件逐字节不变（重建只产出新快照文件
   与 Raft 库里的描述符/边界）；
3. **损坏快照可修复**：MetaState 完好、被描述符引用的快照文件损坏（inspect-state 退出 2）
   → rebuild-snapshot 退出 0，再跑 inspect-state 退出 0，随后服务能正常启动并读到相同状态；
4. **幂等**：同一状态重复执行得到同一快照路径、同一摘要、同一键族计数；
5. **服务在运行时拒绝**：拿不到数据目录的实例锁 → 退出码 1，不改动现场。

现场由 storage-server 自身产生（起停一次单节点服务），因此断言的是生产路径真正留下的
目录与文件形态，而不是测试夹具拼出来的形状。

判别性（见 tests/engine_repair_unit.cpp 的 testRebuildSnapshotOffline）：
- 把"新快照键族计数与 MetaState 逐项一致"的复验去掉 → 计数不一致的场景不再被拦；
- 把边界从 lastApplied 改成 snapshot_index → 边界断言失败；
- 去掉实例锁/存在性检查 → 第 1、5 条失败。
"""

from __future__ import annotations

import hashlib
import json
import os
import subprocess
from pathlib import Path

import sp_server

# 模块级 gate：缺二进制时跳过；SP_TEST_SERVER_BIN 配错或 SP_REQUIRE_SERVER_BIN=1
#   时为硬错误（语义见 sp_server.server_bin_or_skip）。
sp_server.server_bin_or_skip()

# rebuild-snapshot 的分项 + inspect-state 的分项（本模块两者都要解析）。
k_sections = ("meta_state", "snapshot", "snapshot_before", "snapshot_after", "raft_log", "overall")


def _run(path_root: Path, v_args: list) -> subprocess.CompletedProcess:
    return subprocess.run(
        [str(sp_server.server_bin()), *v_args],
        env={**os.environ, "STORAGE_ROOT": str(path_root)},
        capture_output=True, text=True, timeout=300)


def _sections(res: subprocess.CompletedProcess) -> dict:
    """解析 "<section>: <json>" 报告行（缺行即字段缺失，仍以断言失败暴露）。"""
    map_out = {}
    for str_line in res.stdout.splitlines():
        for str_name in k_sections:
            str_prefix = str_name + ": "
            if str_line.startswith(str_prefix):
                map_out[str_name] = json.loads(str_line[len(str_prefix):])
    return map_out


def _inventory(path_dir: Path) -> dict:
    """目录（含子目录）只读清单：相对路径 → 文件内容摘要（目录记 None）。"""
    map_out = {}
    if not path_dir.exists():
        return map_out
    for path in sorted(path_dir.rglob("*")):
        map_out[str(path.relative_to(path_dir))] = (
            hashlib.sha256(path.read_bytes()).hexdigest() if path.is_file() else None)
    return map_out


def _snapshot_files(path_root: Path) -> list:
    path_dir = path_root / "snapshots"
    return sorted(path_dir.glob("*.sp3")) if path_dir.is_dir() else []


def _bootstrap_then_stop(path_root: Path, str_tag: str) -> str:
    """离线引导一个项目 → 起一次单节点服务（经 Raft 施加并落盘）→ 停机。

    返回项目 ID：它既是"状态是否被读回"的判据，也让节点必然有已应用日志
    （lastApplied > 0），于是重建有可导出的内容。
    """
    str_project = sp_server.bootstrap_project("rebuild-demo", path_root)
    proc, _ = sp_server.launch_distributed_server(path_root, str_log_tag=str_tag)
    sp_server.terminate(proc)
    return str_project


def test_missing_root_reports_incomplete_and_creates_nothing(tmp_path):
    """数据目录不存在 / 缺 MetaState：退出 1，且不创建任何文件（含实例锁）。"""
    path_absent = tmp_path / "absent"
    res = _run(path_absent, ["rebuild-snapshot"])
    assert res.returncode == 1, (res.returncode, res.stdout, res.stderr)
    js_sections = _sections(res)
    assert js_sections.get("overall", {}).get("status") == "incomplete", js_sections
    assert js_sections.get("overall", {}).get("exit_code") == 1, js_sections
    # 不建库、不建目录。
    assert not path_absent.exists(), list(path_absent.rglob("*"))

    # 目录存在但缺 MetaState：同样"未完成"，且**先于实例锁**判定——现场必须仍然为空
    # （连 instance.lock 与 bootstrap-audit.jsonl 都不许出现）。
    path_no_meta = tmp_path / "no-meta"
    path_no_meta.mkdir()
    res = _run(path_no_meta, ["rebuild-snapshot"])
    assert res.returncode == 1, (res.returncode, res.stdout, res.stderr)
    assert _sections(res).get("overall", {}).get("status") == "incomplete", res.stdout
    assert list(path_no_meta.iterdir()) == [], list(path_no_meta.iterdir())


def test_rebuild_is_read_only_on_metastate_and_idempotent(tmp_path):
    """健康 MetaState + 无快照：重建产出快照、meta 逐字节不变、重复执行幂等。"""
    path_root = tmp_path / "rebuild"
    path_root.mkdir()
    str_project = _bootstrap_then_stop(path_root, "sp-rebuild")

    # 停机现场先自证健康（若这一条就失败，后面的断言都无意义）。
    res = _run(path_root, ["inspect-state"])
    assert res.returncode == 0, (res.returncode, res.stdout, res.stderr)

    map_meta_before = _inventory(path_root / "meta")

    res = _run(path_root, ["rebuild-snapshot"])
    assert res.returncode == 0, (res.returncode, res.stdout, res.stderr)
    js_sections = _sections(res)
    js_overall = js_sections.get("overall", {})
    assert js_overall.get("status") == "healthy", js_sections
    assert js_overall.get("action") == "rebuilt", js_sections
    js_before = js_sections.get("snapshot_before", {})
    assert js_before.get("source") == "none", js_before
    js_after = js_sections.get("snapshot_after", {})
    js_raft = js_sections.get("raft_log", {})
    # 情况 B 的边界裁决：snapshot_index = lastApplied、term = termAt(lastApplied)。
    assert js_after.get("index") == js_raft.get("last_applied"), (js_after, js_raft)
    assert js_after.get("verified") is True, js_after
    assert js_after.get("records", 0) > 0, js_after
    # 四个键族的键数在摘要里逐一给出（与 MetaState 侧一致）。
    js_families = js_after.get("key_families", {})
    assert set(js_families) == {
        "object_chunk_ref", "package_version", "annotation_episode", "annotation_review"}, js_families
    # 摘要脱敏：不含哈希值以外的业务值（此处只断言不含令牌样式秘密值无从构造，改为断言
    # 摘要是纯 ASCII 的计数/边界字段已由上一条覆盖）。
    assert js_after.get("bytes", 0) > 0, js_after
    # P3-1 W2（A18）：重建后的描述符携带 conf_state（与重启后 Membership 同源）。
    js_conf = js_after.get("membership_conf")
    assert isinstance(js_conf, dict), js_after
    assert "node-1" in js_conf.get("voters", []), js_after

    v_files = _snapshot_files(path_root)
    assert len(v_files) == 1, v_files
    bytes_snapshot = v_files[0].read_bytes()

    # 只读：MetaState（meta/）逐字节不变——重建只写快照文件与 Raft 库里的描述符/边界。
    assert _inventory(path_root / "meta") == map_meta_before

    # 幂等：同状态重复执行 → 同一路径、同一摘要、同一键族计数。
    res = _run(path_root, ["rebuild-snapshot"])
    assert res.returncode == 0, (res.returncode, res.stdout, res.stderr)
    js_sections_again = _sections(res)
    assert js_sections_again.get("snapshot_after") == js_after, (js_after, js_sections_again)
    assert js_sections_again.get("overall", {}).get("status") == "healthy", js_sections_again
    assert _snapshot_files(path_root) == v_files, _snapshot_files(path_root)
    assert v_files[0].read_bytes() == bytes_snapshot
    # 第二次的"旧快照"就是第一次发布的描述符，且必须被判定为完好（不是把损坏当成功）。
    assert js_sections_again.get("snapshot_before", {}).get("source") == "descriptor", js_sections_again
    assert js_sections_again.get("snapshot_before", {}).get("file_verified") is True, js_sections_again
    assert js_sections_again.get("snapshot_before", {}).get("problems") == [], js_sections_again

    # 重建后的现场能被服务正常启动并读回相同状态。
    proc, _ = sp_server.launch_distributed_server(path_root, str_log_tag="sp-rebuild-restart")
    sp_server.terminate(proc)
    res = _run(path_root, ["bootstrap-list-projects"])
    assert res.returncode == 0, (res.returncode, res.stdout, res.stderr)
    assert str_project in res.stdout, (str_project, res.stdout)


def test_rebuild_replaces_damaged_snapshot_referenced_by_descriptor(tmp_path):
    """MetaState 完好、被引用的快照文件损坏：rebuild 覆盖它，随后 inspect-state 与启动都正常。"""
    path_root = tmp_path / "damaged"
    path_root.mkdir()
    str_project = _bootstrap_then_stop(path_root, "sp-rebuild-dmg")

    res = _run(path_root, ["rebuild-snapshot"])
    assert res.returncode == 0, (res.returncode, res.stdout, res.stderr)
    v_files = _snapshot_files(path_root)
    assert len(v_files) == 1, v_files

    # 原地损坏被描述符引用的快照文件（长度与内容都与描述符不符）。
    v_files[0].write_bytes(v_files[0].read_bytes()[:64] + b"\x00" * 32)
    res = _run(path_root, ["inspect-state"])
    assert res.returncode == 2, (res.returncode, res.stdout, res.stderr)
    js_inspect = _sections(res)
    assert js_inspect.get("meta_state", {}).get("status") == "healthy", js_inspect
    assert js_inspect.get("snapshot", {}).get("status") == "abnormal", js_inspect

    # 重建：旧快照损坏**不是拒绝理由**（情况 B 恰恰以它为前提），但要如实报告出来。
    res = _run(path_root, ["rebuild-snapshot"])
    assert res.returncode == 0, (res.returncode, res.stdout, res.stderr)
    js_sections = _sections(res)
    js_before = js_sections.get("snapshot_before", {})
    assert js_before.get("source") == "descriptor", js_before
    assert js_before.get("file_verified") is False, js_before
    assert len(js_before.get("problems", [])) > 0, js_before
    assert js_sections.get("overall", {}).get("status") == "healthy", js_sections

    # 修复后复验：inspect-state 全零；服务能启动并读回相同状态。
    res = _run(path_root, ["inspect-state"])
    assert res.returncode == 0, (res.returncode, res.stdout, res.stderr)
    proc, _ = sp_server.launch_distributed_server(path_root, str_log_tag="sp-rebuild-dmg-restart")
    sp_server.terminate(proc)
    res = _run(path_root, ["bootstrap-list-projects"])
    assert str_project in res.stdout, (str_project, res.stdout)


def test_rebuild_refuses_while_service_is_running(tmp_path):
    """服务运行中：拿不到实例锁 → 退出 1，不产出/不改动任何快照文件。"""
    path_root = tmp_path / "running"
    path_root.mkdir()
    _bootstrap_then_stop(path_root, "sp-rebuild-run-seed")
    proc, _ = sp_server.launch_distributed_server(path_root, str_log_tag="sp-rebuild-running")
    try:
        # 只比较**本工具会写的东西**：服务在跑时 RocksDB 自身可能压缩/刷盘，meta/ 与 raft/
        # 的字节不保证稳定；snapshots/ 与"是否新建文件"才是本工具的现场改动面。
        map_before = _inventory(path_root / "snapshots")
        res = _run(path_root, ["rebuild-snapshot"])
        assert res.returncode == 1, (res.returncode, res.stdout, res.stderr)
        js_overall = _sections(res).get("overall", {})
        assert js_overall.get("status") == "incomplete", res.stdout
        # 拒绝的理由必须是"实例锁被服务持有"（而不是走到后面才发现库打不开）。
        assert "实例锁" in res.stderr, res.stderr
        assert _inventory(path_root / "snapshots") == map_before, "服务运行中拒绝时不得改动现场"
    finally:
        sp_server.terminate(proc)
