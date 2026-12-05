"""评审 B123-R05：inspect-state 按键布局检测与 MetaState / 快照分项诊断的端到端用例。

背景（docs/batch1-3-review-remediation-plan.md §8）：旧检测把 "anno/" 当标注键前缀
（实际是 "annotation/episode/" 与 "annotation/review/"），并用 rfind('/') 取后缀长度，
导致合法数值键被误报、标注键整族漏检；它还用 MetaState::open / RaftLog::open 打开现场，
在数据目录不存在时**建库并返回全零健康报告**。本模块用**真实二进制**覆盖：

1. **只读**：检测不创建数据目录、不创建 raft/，业务键与快照文件字节不变；
2. **明确失败**：数据目录不存在 → 退出码 1（检测未完成），不返回全零健康报告；
3. **分项判定**：MetaState 完好但快照文件损坏 → 退出码 2，MetaState 分项仍健康；
4. 退出码约定：0 = 完成且健康、2 = 完成但异常、1 = 检测未完成。

停机现场由 storage-server 自身产生（起一次单节点服务、收到 SIGTERM 后退出），因此
用例断言的是生产路径真正留下的目录与文件，而不是测试夹具拼出来的形状。

判别性：
- 把只读检测换回 MetaState::open / RaftLog::open（create_if_missing）→ 只读断言失败；
- 去掉快照体检 → 退出码仍为 0、snapshot 分项缺失，第三条用例失败。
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

# blob_gc：safe_blob_gc 启用前的只读检查分项（B123-R01 §4.3）——存活 Manifest 是否
# 引用缺失 / 非 COMMITTED 的 Blob，脱敏报告，不自动回收、不改墓碑。
# cancel_resolution：conversion_cancel_resolution 启用边界前的历史记录只读诊断
# （B123-R06 §9）——统计 FAILED + cancel_requested=true 的存量记录（脱敏），只诊断、
# 不批量改写历史结果，也不因此把 overall 判为异常。
k_sections = ("meta_state", "snapshot", "raft_log", "blob_gc", "cancel_resolution",
              "membership", "overall")


def _run(path_root: Path, v_args: list) -> subprocess.CompletedProcess:
    return subprocess.run(
        [str(sp_server.server_bin()), *v_args],
        env={**os.environ, "STORAGE_ROOT": str(path_root)},
        capture_output=True, text=True, timeout=120)


def _sections(res: subprocess.CompletedProcess) -> dict:
    """解析 "<section>: <json>" 报告行（缺行即字段缺失，仍以断言失败暴露）。"""
    map_out = {}
    for str_line in res.stdout.splitlines():
        for str_name in k_sections:
            str_prefix = str_name + ": "
            if str_line.startswith(str_prefix):
                map_out[str_name] = json.loads(str_line[len(str_prefix):])
    return map_out


def _inventory(path_root: Path) -> dict:
    """数据目录只读清单：相对路径 → 文件内容摘要（目录记 None）。"""
    map_out = {}
    if not path_root.exists():
        return map_out
    for path in sorted(path_root.rglob("*")):
        map_out[str(path.relative_to(path_root))] = (
            hashlib.sha256(path.read_bytes()).hexdigest() if path.is_file() else None)
    return map_out


def _stopped_node_root(tmp_path: Path, str_name: str) -> Path:
    """起一次单节点服务并停掉：得到真实的停机现场（meta/ + raft/ 均已落盘）。"""
    path_root = tmp_path / str_name
    path_root.mkdir()
    proc, _ = sp_server.launch_distributed_server(path_root, str_log_tag="sp-inspect")
    sp_server.terminate(proc)
    return path_root


def test_missing_root_reports_incomplete_and_creates_nothing(tmp_path):
    """数据目录不存在：退出 1、分项标注未完成，且不得创建任何目录。"""
    path_root = tmp_path / "absent"
    res = _run(path_root, ["inspect-state"])
    assert res.returncode == 1, (res.returncode, res.stdout, res.stderr)
    js_sections = _sections(res)
    assert js_sections.get("overall", {}).get("status") == "incomplete", js_sections
    assert js_sections.get("overall", {}).get("exit_code") == 1, js_sections
    # “不返回全零健康报告”：MetaState 分项必须显式未完成，不得给出计数。
    assert js_sections.get("meta_state", {}).get("status") == "not_completed", js_sections
    assert "meta_keys" not in js_sections.get("meta_state", {}), js_sections
    # 只读：检测不得创建数据目录。
    assert not path_root.exists(), list(path_root.rglob("*"))


def test_inspect_is_read_only_and_reports_healthy(tmp_path):
    """停机节点现场：退出 0，MetaState / Raft 分项健康，且检测前后数据目录逐字节不变。"""
    path_root = _stopped_node_root(tmp_path, "healthy")

    map_before = _inventory(path_root)
    res = _run(path_root, ["inspect-state"])
    assert res.returncode == 0, (res.returncode, res.stdout, res.stderr)
    js_sections = _sections(res)
    assert js_sections.get("meta_state", {}).get("status") == "healthy", js_sections
    # 真实服务写下的键不得被误判为坏键/坏值/无法判定。
    assert js_sections.get("meta_state", {}).get("bad_suffix_total") == 0, js_sections
    assert js_sections.get("meta_state", {}).get("bad_values_total") == 0, js_sections
    assert js_sections.get("raft_log", {}).get("status") == "healthy", js_sections
    assert js_sections.get("raft_log", {}).get("contiguous") is True, js_sections
    assert js_sections.get("overall", {}).get("status") == "healthy", js_sections
    assert js_sections.get("overall", {}).get("exit_code") == 0, js_sections
    # Blob 回收前置检查：无存活 Manifest 引用异常 Blob 时健康，且报告启用状态。
    assert js_sections.get("blob_gc", {}).get("status") == "healthy", js_sections
    assert js_sections.get("blob_gc", {}).get("problems_count") == 0, js_sections
    # 取消裁决历史诊断（B123-R06 §9）：无存量 FAILED+cancel_requested 记录，只诊断不改写。
    assert js_sections.get("cancel_resolution", {}).get("status") == "healthy", js_sections
    assert js_sections.get("cancel_resolution", {}).get(
        "legacy_failed_cancel_requested") == 0, js_sections
    assert js_sections.get("cancel_resolution", {}).get(
        "action") == "diagnose_only", js_sections
    # 成员配置（P3-1 W1）：真实服务首次启动由 CLUSTER_NODES 播种，inspect 只读上报。
    assert js_sections.get("membership", {}).get("status") == "healthy", js_sections
    assert js_sections.get("membership", {}).get("source") == "conf", js_sections
    assert "node-1" in js_sections.get("membership", {}).get("voters", []), js_sections
    assert js_sections.get("membership", {}).get("drift") is False, js_sections
    assert js_sections.get("membership", {}).get("downgrade_blocked") is False, js_sections

    # 只读：目录清单（含是否新增目录/文件）与文件内容摘要必须完全一致。
    assert _inventory(path_root) == map_before


def test_snapshot_corruption_detected_while_meta_healthy(tmp_path):
    """MetaState 完好但快照文件损坏：MetaState 分项健康、快照分项异常、退出 2。"""
    path_root = _stopped_node_root(tmp_path, "corrupt-snapshot")
    path_snapshot_dir = path_root / "snapshots"
    path_snapshot_dir.mkdir(exist_ok=True)
    # 形状像 format:3（magic + version:3），但正文与末尾校验缺失 → 文件不完整。
    path_file = path_snapshot_dir / "snapshot-1-1-0123456789abcdef.sp3"
    path_file.write_bytes(b"SPSNAP3\n" + b"\x00\x00\x00\x03" + b"\x00" * 40)

    bytes_before = path_file.read_bytes()
    map_before = _inventory(path_root)
    res = _run(path_root, ["inspect-state"])
    assert res.returncode == 2, (res.returncode, res.stdout, res.stderr)
    js_sections = _sections(res)
    # 分项必须**分开**报告：MetaState 健康不能被快照损坏连带判定为异常，反之亦然；
    # 也不能由 snapshot_index 非零/为零推断快照健康。
    assert js_sections.get("meta_state", {}).get("status") == "healthy", js_sections
    assert js_sections.get("snapshot", {}).get("status") == "abnormal", js_sections
    assert js_sections.get("overall", {}).get("status") == "abnormal", js_sections
    assert js_sections.get("overall", {}).get("exit_code") == 2, js_sections
    # 只读：损坏的快照文件与数据目录都不得被检测修改或清理。
    assert path_file.read_bytes() == bytes_before
    assert _inventory(path_root) == map_before
