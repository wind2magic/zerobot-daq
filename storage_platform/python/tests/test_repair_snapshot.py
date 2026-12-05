"""评审 P0-1「存量数据处置」情况 D：repair-snapshot 的真实二进制端到端用例。

背景（docs/code-review-remediation-plan.md §2 P0-1「存量数据处置（决策）」情况 D 与 §7.1
批次 1 的「第二个修复版本」）：健康节点不足多数派 / 已提交条目只存在于被污染的节点 / 所有
节点都被污染，且**没有停机冷备份**时，最后手段是从**已损坏的快照文本**重建四个数值键族的
原键（用值重建），写回 v2 后正常启动（restore + 日志重放）。**残余风险**：污染发生到该快照
之间，针对这些记录的删除与更新可能丢失、已删除的记录可能复活——工具必须输出差异报告并交
业务方确认后才能启用。

本模块用真实二进制覆盖：

1. **修复前起不来（负对照）**：损坏的旧格式正文（含 U+FFFD）被 restore 拒绝 → 启动失败；
   同时只读检测报告 MetaState 已被污染（坏键非零）——这正是"不能拿 MetaState 当源"的情况 D；
2. **dry-run 只报告**：退出码 2，现场（meta/ + raft/ + snapshots/）逐字节不变；
3. **--apply 写回 v2**：退出码 0；随后服务能正常启动（restore + 重放快照之后的日志），
   停机后 inspect-state 全零健康、四个键族计数与预置值逐项一致、未被缺陷影响的普通记录
   （项目记录）仍读得到；
4. **明确失败且不建任何文件**：数据目录 / meta / raft 缺失 → 退出码 1；未知参数 → 用法错误；
5. **服务运行中拒绝**：拿不到同一把实例锁 → 退出码 1，不改动现场。

现场由 storage-unit（测试二进制）预置：生产二进制没有任何写**旧格式**快照的路径（v2 一律
base64），因此只能由测试二进制代劳，见 tests/support/engine_unit_entrypoints.cpp 的 seedRepairSnapshotForTest。
需要已编译的 storage-server 与 storage-unit；缺失时按 sp_server.server_bin_or_skip 跳过。

判别性（见 tests/engine_repair_unit.cpp 的 testRepairSnapshotOffline）：
- 把容忍重复键的 SAX 解析换回 parseJsonStrict → 撞键现场（版本 128/129）解析失败，第 3 条失败；
- 去掉 dry-run 分支（无条件写回）→ 第 2 条"现场逐字节不变"失败；
- 去掉"污染键与重建键逐字节对照" → 冲突现场被静默写成错误的键。
"""

from __future__ import annotations

import hashlib
import json
import os
import subprocess
import uuid
from pathlib import Path

import pytest

import sp_server

# 模块级 gate：缺二进制时跳过；SP_TEST_SERVER_BIN 配错或 SP_REQUIRE_SERVER_BIN=1
#   时为硬错误（语义见 sp_server.server_bin_or_skip）。
sp_server.server_bin_or_skip()

k_sections = ("legacy_snapshot", "raft_log", "key_families", "conflicts", "residual_risk",
              "snapshot_after", "overall")


def _storage_unit() -> Path:
    """定位 storage-unit（损坏快照现场预置器）。与 storage-server 同目录（build/）。"""
    return sp_server.server_bin().parent / "storage-unit"


def _seed_damaged_node(path_root: Path, str_project_id: str) -> dict:
    """用 storage-unit 预置情况 D 的现场：被污染的 MetaState + 损坏的旧格式正文 + 日志。

    返回预置器给出的四个键族期望计数（python 侧不硬编码，避免与预置器漂移）。
    """
    path_unit = _storage_unit()
    assert path_unit.is_file(), f"未找到 storage-unit：{path_unit}"
    res = subprocess.run(
        [str(path_unit)],
        env={**os.environ,
             # storage-unit 内部的 testConfig 会覆写 STORAGE_ROOT，故目标目录用独立变量。
             "STORAGE_ROOT": str(path_root),
             "SP_TEST_SEED_REPAIR_ROOT": str(path_root),
             "SP_TEST_SEED_REPAIR_SNAPSHOT": str(str_project_id)},
        capture_output=True, text=True, timeout=300)
    # 不校验退出码：storage-unit 的主体会先跑完整套单测（与本次预置无关，重负载下偶有
    # 环境相关的抖动）。以 seeded: / seeded_families: 行 + 随后的断言为准。
    assert f"seeded: {str_project_id}" in res.stdout, res.stdout + res.stderr
    str_prefix = "seeded_families: "
    str_line = next(line for line in res.stdout.splitlines() if line.startswith(str_prefix))
    return json.loads(str_line[len(str_prefix):])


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


def _inspect_sections(path_root: Path) -> dict:
    """跑一次只读检测并解析分项（本模块用到 meta_state / snapshot 两项）。"""
    res = _run(path_root, ["inspect-state"])
    map_out = {"__returncode": res.returncode, "__stdout": res.stdout, "__stderr": res.stderr}
    for str_line in res.stdout.splitlines():
        for str_name in ("meta_state", "snapshot", "raft_log", "overall"):
            if str_line.startswith(str_name + ": "):
                map_out[str_name] = json.loads(str_line[len(str_name) + 2:])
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


def _inventory_excluding_lock(path_root: Path) -> dict:
    """现场清单（去掉 instance.lock）。

    工具按契约要取与服务同一把实例锁，而 lock 文件不存在时只能由它创建（0 字节，与
    服务启动时创建的完全是同一个文件）；除它之外，dry-run 不得新增或改写任何文件。
    """
    map_out = _inventory(path_root)
    map_out.pop("instance.lock", None)
    return map_out


def _healthy_stopped_node(tmp_path: Path, str_name: str) -> Path:
    """起一次单节点服务并停掉：得到真实的、可正常启动的停机现场（实例锁/用法用例）。"""
    path_root = tmp_path / str_name
    path_root.mkdir()
    proc, _ = sp_server.launch_distributed_server(path_root, str_log_tag="sp-repair-seed")
    sp_server.terminate(proc)
    return path_root


def _log_text(str_tag: str) -> str:
    """服务启动失败时的两份日志（stdout 重定向与 LOG_PATH）合并文本。"""
    str_out = ""
    for str_path in (f"/tmp/{str_tag}-stderr.log", f"/tmp/{str_tag}.log"):
        path_log = Path(str_path)
        if path_log.is_file():
            str_out += path_log.read_text(errors="replace")
    return str_out


def test_seeded_node_fails_to_start_and_dry_run_changes_nothing(tmp_path):
    """负对照 + dry-run：修复前起不来（MetaState 已被污染）；dry-run 只报告、不写盘。"""
    path_root = tmp_path / "damaged"
    path_root.mkdir()
    str_project_id = uuid.uuid4().hex
    js_expect = _seed_damaged_node(path_root, str_project_id)

    # 只读检测：MetaState 已被污染（坏键非零）、快照正文含 U+FFFD —— 情况 D 的现场形态。
    map_inspect = _inspect_sections(path_root)
    assert map_inspect["__returncode"] == 2, map_inspect
    assert map_inspect["meta_state"]["bad_suffix_total"] > 0, map_inspect["meta_state"]
    json_snapshot = map_inspect["snapshot"]
    assert json_snapshot["status"] == "abnormal", json_snapshot
    assert json_snapshot["source"] == "raft_body" and json_snapshot["format"] == "unknown", json_snapshot
    assert any("U+FFFD" in str_problem for str_problem in json_snapshot["problems"]), json_snapshot

    # 修复前服务起不来：旧格式正文含 U+FFFD，启动路径 restore 拒绝（fail-closed）。
    with pytest.raises(RuntimeError) as exc_info:
        sp_server.launch_distributed_server(path_root, str_log_tag="sp-repair-before")
    assert "提前退出" in str(exc_info.value), exc_info.value
    assert "快照恢复失败" in _log_text("sp-repair-before"), _log_text("sp-repair-before")[-2000:]

    # 实例锁文件在负对照那次启动里已被服务创建（0 字节），因此比较现场时只看除它以外的
    # 全部文件（见 _inventory_excluding_lock）。
    map_before = _inventory_excluding_lock(path_root)
    res = _run(path_root, ["repair-snapshot"])
    assert res.returncode == 2, (res.returncode, res.stdout, res.stderr)
    js_sections = _sections(res)
    js_overall = js_sections.get("overall", {})
    assert js_overall.get("status") == "abnormal", js_sections
    assert js_overall.get("needs_repair") is True and js_overall.get("applied") is False, js_sections
    js_legacy = js_sections.get("legacy_snapshot", {})
    assert js_legacy.get("source") == "raft_body" and js_legacy.get("has_ufffd") is True, js_sections
    # P0-1 的撞键形态：版本 128/129 与块序号 128/129 各被替换成同一段键文本（两处）。
    assert js_legacy.get("duplicate_key_texts") == 2, js_sections
    assert js_legacy.get("polluted_entries") == sum(js_expect.values()), js_sections
    js_families = js_sections.get("key_families", {})
    assert set(js_families) == set(js_expect), js_families
    for str_family, n_expect in js_expect.items():
        assert js_families[str_family]["entries"] == n_expect, js_families
        assert js_families[str_family]["damaged"] == n_expect, js_families
        assert js_families[str_family]["rebuilt"] == n_expect, js_families
        assert js_families[str_family]["unrebuildable"] == 0, js_families
        assert js_families[str_family]["intact"] == 0, js_families
        assert js_families[str_family]["rebuilt_key_samples"], js_families
    js_conflicts = js_sections.get("conflicts", {})
    assert js_conflicts.get("by_form", {}).get("duplicate_polluted_key_text") == 2, js_sections
    assert js_conflicts.get("blocking") == 0, js_sections
    js_risk = js_sections.get("residual_risk", {})
    assert js_risk.get("requires_business_confirmation") is True, js_sections
    assert js_risk.get("deleted_records_may_resurrect") is True, js_sections
    assert js_risk.get("updates_since_pollution_may_be_lost") is True, js_sections
    assert js_sections.get("snapshot_after", {}).get("written") is False, js_sections
    # 摘要脱敏：不含业务标识明文（只给十六进制/摘要）。
    assert str_project_id not in res.stdout, res.stdout
    # dry-run 不写盘：现场逐字节不变（含 raft/ 里的正文与 meta/）；工具唯一创建的文件是
    # 那把 0 字节实例锁。
    assert _inventory_excluding_lock(path_root) == map_before, "dry-run 必须不写任何文件"
    path_lock = path_root / "instance.lock"
    assert path_lock.is_file() and path_lock.stat().st_size == 0, list(path_root.iterdir())


def test_apply_writes_v2_and_state_reads_back(tmp_path):
    """--apply 写回 v2：随后服务正常启动（restore + 重放），四族键数与预置值逐项一致。"""
    path_root = tmp_path / "repair-apply"
    path_root.mkdir()
    str_project_id = uuid.uuid4().hex
    js_expect = _seed_damaged_node(path_root, str_project_id)

    res = _run(path_root, ["repair-snapshot", "--apply"])
    assert res.returncode == 0, (res.returncode, res.stdout, res.stderr)
    js_sections = _sections(res)
    js_overall = js_sections.get("overall", {})
    assert js_overall.get("status") == "healthy", js_sections
    assert js_overall.get("action") == "repaired", js_sections
    js_after = js_sections.get("snapshot_after", {})
    assert js_after.get("written") is True and js_after.get("verified") is True, js_sections
    assert js_after.get("format") == 2 and js_after.get("bad_keys") == 0, js_sections
    # 写回的 v2 四族键数 = 完好 + 重建 = 预置器给出的期望值。
    assert js_after.get("key_families") == js_expect, (js_after, js_expect)
    assert str_project_id not in res.stdout, res.stdout
    assert "残余风险" in res.stderr, res.stderr

    # 修复后服务能正常启动（restore + 重放快照之后的日志）。
    proc, _ = sp_server.launch_distributed_server(path_root, str_log_tag="sp-repair-after")
    sp_server.terminate(proc)

    # 停机后复验：inspect-state 全零健康、四族键计数 = 预置值、普通记录仍读得到。
    map_inspect = _inspect_sections(path_root)
    assert map_inspect["__returncode"] == 0, map_inspect
    js_meta = map_inspect["meta_state"]
    assert js_meta["status"] == "healthy" and js_meta["bad_suffix_total"] == 0, js_meta
    for str_family, n_expect in js_expect.items():
        assert js_meta["meta_keys"][str_family]["keys"] == n_expect, js_meta
    assert map_inspect["snapshot"]["status"] == "healthy", map_inspect["snapshot"]

    # 未被缺陷影响的普通记录（项目记录）在修复 + 恢复 + 重放之后仍读得到。
    res = _run(path_root, ["bootstrap-list-projects"])
    assert res.returncode == 0, (res.returncode, res.stdout, res.stderr)
    assert str_project_id in res.stdout, res.stdout


def test_missing_dirs_fail_and_create_nothing(tmp_path):
    """数据目录 / meta / raft 缺失：退出 1，且不创建任何文件（含实例锁）。"""
    path_absent = tmp_path / "absent"
    res = _run(path_absent, ["repair-snapshot", "--apply"])
    assert res.returncode == 1, (res.returncode, res.stdout, res.stderr)
    assert _sections(res).get("overall", {}).get("status") == "incomplete", res.stdout
    assert not path_absent.exists(), list(path_absent.rglob("*"))

    path_no_meta = tmp_path / "no-meta"
    path_no_meta.mkdir()
    res = _run(path_no_meta, ["repair-snapshot", "--apply"])
    assert res.returncode == 1, (res.returncode, res.stdout, res.stderr)
    assert list(path_no_meta.iterdir()) == [], list(path_no_meta.iterdir())

    path_no_raft = tmp_path / "no-raft"
    (path_no_raft / "meta").mkdir(parents=True)
    res = _run(path_no_raft, ["repair-snapshot", "--apply"])
    assert res.returncode == 1, (res.returncode, res.stdout, res.stderr)
    assert sorted(p.name for p in path_no_raft.iterdir()) == ["meta"], list(path_no_raft.iterdir())

    # 未知参数：用法错误（退出 2），不动现场。
    path_healthy = _healthy_stopped_node(tmp_path, "healthy-usage")
    map_before = _inventory(path_healthy)
    res = _run(path_healthy, ["repair-snapshot", "--force"])
    assert res.returncode == 2, (res.returncode, res.stdout, res.stderr)
    assert "用法" in res.stderr, res.stderr
    assert _inventory(path_healthy) == map_before, "用法错误不得改动现场"


def test_refuses_while_service_is_running(tmp_path):
    """服务运行中：拿不到实例锁 → 退出 1，不改动现场。"""
    path_root = _healthy_stopped_node(tmp_path, "running")
    proc, _ = sp_server.launch_distributed_server(path_root, str_log_tag="sp-repair-running")
    try:
        map_before = _inventory(path_root / "snapshots")
        res = _run(path_root, ["repair-snapshot", "--apply"])
        assert res.returncode == 1, (res.returncode, res.stdout, res.stderr)
        js_overall = _sections(res).get("overall", {})
        assert js_overall.get("status") == "incomplete", res.stdout
        assert "实例锁" in res.stderr, res.stderr
        assert _inventory(path_root / "snapshots") == map_before, "服务运行中拒绝时不得改动现场"
    finally:
        sp_server.terminate(proc)
