"""B5-6.1-07（决策设计 D1）：Manifest 路径入口校验的契约与历史兼容回归。

覆盖：

1. **契约（新提交）**：`PUT .../manifest` 对非法单路径返回 400 `invalid_path`，对完全
   重复与非相邻前缀冲突返回 422 `invalid_manifest`；合法中文路径原样接受；被拒绝的清单
   不写入（GET 读回的仍是上一条合法清单）。
2. **历史兼容**：含旧非法路径的**历史版本读取**、**旧日志重放**与**快照恢复**都不得被
   新增的入口检查追溯拒绝。现场由 storage-unit 预置（生产二进制没有任何写非法清单的路径），
   见 tests/support/engine_unit_entrypoints.cpp 的 seedLegacyManifestForTest：一个根目录靠"旧日志重放"恢复，
   另一个靠"快照恢复 + 边界之后重放"。
3. **G1 存量审计**：`storage-server audit-manifests` 只读报告存量分类计数、含业务值
   泄露检查；服务运行中拒绝（退出码 2）。审计**不因发现存量非法路径而失败**。
4. **入口与历史并存**：同一个进程里，历史非法版本读得到，而同一份清单重新 PUT 被 400 拒绝。

判别性：
- 撤销 setManifest 的校验调用 → 第 1 段全部返回 200（本模块前四条断言失败）；
- 把校验搬进读取/apply/restore 任一路径 → 第 2 段的历史读取失败（服务要么起不来、
  要么 GET 返回 400/422）；
- audit-manifests 改成"发现非法即失败"或输出业务值 → 第 3 段断言失败。

需要已编译的 storage-server 与 storage-unit；缺失时按 sp_server.server_bin_or_skip 跳过。
"""

from __future__ import annotations

import json
import os
import subprocess
import uuid
from pathlib import Path

import pytest
import requests

import sp_server

# 模块级 gate：缺二进制时跳过；SP_TEST_SERVER_BIN 配错或 SP_REQUIRE_SERVER_BIN=1
#   时为硬错误（语义见 sp_server.server_bin_or_skip）。
sp_server.server_bin_or_skip()

# 预置器写进现场的旧非法路径（与 tests/engine_annotation_unit.cpp 的 testHistoricalManifestPathCompatibility 常量一致）。
k_seed_log_path = "raw/../legacy-log.bin"
k_seed_snapshot_path = "raw\\legacy:snapshot.bin"
k_seed_draft_path = "raw/./legacy-draft.bin"

k_audit_sections = ("meta_state", "manifest_paths", "overall")


def _storage_unit() -> Path:
    """定位 storage-unit（历史非法清单预置器）。与 storage-server 同目录（build/）。"""
    return sp_server.server_bin().parent / "storage-unit"


def _seed_legacy_manifest(path_root: Path, str_project_id: str, str_package_id: str) -> None:
    """用 storage-unit 预置"升级前旧节点写下的非法清单"现场。

    预置两个根：
      - `<path_root>` 本身：旧日志重放（无快照），版本 1 含 `raw/../legacy-log.bin`；
      - `<path_root>/snapshot-root`：快照恢复，快照内含 `raw\\legacy:snapshot.bin`。
    """
    path_unit = _storage_unit()
    assert path_unit.is_file(), f"未找到 storage-unit：{path_unit}"
    res = subprocess.run(
        [str(path_unit)],
        env={**os.environ,
             # storage-unit 内部的 testConfig 会覆写 STORAGE_ROOT，故目标目录用独立变量。
             "STORAGE_ROOT": str(path_root),
             "SP_TEST_SEED_LEGACY_MANIFEST_ROOT": str(path_root),
             "SP_TEST_SEED_LEGACY_MANIFEST": f"{str_project_id}:{str_package_id}"},
        capture_output=True, text=True, timeout=300)
    # 不校验退出码：storage-unit 的主体会先跑完整套单测（与本次预置无关，重负载下偶有
    # 环境相关的抖动）。以 seeded_manifest: 行 + 随后的读取断言为准。
    assert f"seeded_manifest: {str_project_id}:{str_package_id}" in res.stdout, (
        res.stdout + res.stderr)


def _run(path_root: Path, v_args: list) -> subprocess.CompletedProcess:
    return subprocess.run(
        [str(sp_server.server_bin()), *v_args],
        env={**os.environ, "STORAGE_ROOT": str(path_root)},
        capture_output=True, text=True, timeout=300)


def _sections(res: subprocess.CompletedProcess) -> dict:
    """解析 "<section>: <json>" 报告行（缺行即字段缺失，仍以断言失败暴露）。"""
    map_out = {}
    for str_line in res.stdout.splitlines():
        for str_name in k_audit_sections:
            str_prefix = str_name + ": "
            if str_line.startswith(str_prefix):
                map_out[str_name] = json.loads(str_line[len(str_prefix):])
    return map_out


def _manifest_paths(js_version_body: dict) -> list:
    """版本详情里的条目路径列表（形状不符合契约时返回空列表，由断言暴露）。"""
    js_manifest = (js_version_body or {}).get("manifest")
    if not isinstance(js_manifest, dict):
        return []
    v_entries = js_manifest.get("entries")
    if not isinstance(v_entries, list):
        return []
    return [js_entry.get("path") for js_entry in v_entries if isinstance(js_entry, dict)]


def _get_version(str_endpoint: str, map_headers: dict, str_package_id: str, n_version: int):
    return requests.get(
        f"{str_endpoint}/v1/packages/{str_package_id}/versions/{n_version}",
        headers=map_headers, timeout=30)


def _put_manifest(str_endpoint: str, map_headers: dict, str_package_id: str, n_version: int,
                  js_entries: list):
    """直接发 PUT（不经 SDK —— SDK 的本地校验会先拒掉非法清单，测不到服务端行为）。"""
    return requests.put(
        f"{str_endpoint}/v1/packages/{str_package_id}/versions/{n_version}/manifest",
        headers=map_headers, timeout=30,
        json={"metadata": {"device": "d-pathcheck"}, "entries": js_entries})


@pytest.fixture(scope="module")
def server(tmp_path_factory):
    """真实单节点服务 + 历史非法清单现场（两个根目录）。"""
    path_root = tmp_path_factory.mktemp("manifest-path")
    str_project = sp_server.create_project("manifest-path", path_root)
    str_token = sp_server.issue_token(str_project, path_root, b_write=True)
    str_pkg = "pkg-legacy-" + uuid.uuid4().hex[:8]
    _seed_legacy_manifest(path_root, str_project, str_pkg)
    proc, str_endpoint = sp_server.launch_server(
        path_root, map_extra_env={"AUTH_LEGACY_TOKEN_MODE": "shadow"},
        str_log_tag="sp-manifest-path")
    yield {"endpoint": str_endpoint, "root": path_root, "project": str_project,
           "token": str_token, "package": str_pkg,
           "snapshot_root": path_root / "snapshot-root"}
    sp_server.terminate(proc)


@pytest.fixture()
def headers(server):
    return {"Authorization": f"Bearer {server['token']}",
            "X-Project-ID": server["project"]}


def test_new_submission_rejects_illegal_paths_and_keeps_valid_ones(server, headers, tmp_path):
    """D1 契约：非法单路径 400 invalid_path、重复/前缀冲突 422 invalid_manifest。"""
    from sp_client.client import StorageClient
    from sp_client.manifest import build_manifest

    with StorageClient(server["endpoint"], server["token"], str_project=server["project"],
                       path_state_dir=tmp_path / "state") as client:
        path_raw = tmp_path / "session.mcap"
        path_raw.write_bytes(b"legacy-blob-content")
        blob = client.upload_file(path_raw)
        pkg = client.create_package()
        ver = client.create_version(pkg.str_package_id, 0, opt_note="路径校验契约")
        str_pkg_id = pkg.str_package_id
        n_version = ver.n_version

    # ① 合法中文路径：200，并按原文写回。
    res_ok = _put_manifest(server["endpoint"], headers, str_pkg_id, n_version,
                           [{"path": "标注/session.mcap", "role": "raw",
                             "blob_id": blob.str_blob_id}])
    assert res_ok.status_code == 200, res_ok.text
    res_read = _get_version(server["endpoint"], headers, str_pkg_id, n_version)
    assert res_read.status_code == 200 and _manifest_paths(res_read.json()) == ["标注/session.mcap"], (
        res_read.text)

    # ② 非法单路径 → 400 invalid_path，且不写入（读回仍是上一条合法清单）。
    res_bad = _put_manifest(server["endpoint"], headers, str_pkg_id, n_version,
                            [{"path": "raw/../escape.bin", "role": "raw",
                              "blob_id": blob.str_blob_id}])
    assert res_bad.status_code == 400, res_bad.text
    assert res_bad.json()["error"]["code"] == "invalid_path", res_bad.text
    res_after = _get_version(server["endpoint"], headers, str_pkg_id, n_version)
    assert _manifest_paths(res_after.json()) == ["标注/session.mcap"], "被拒绝的清单不得写入"

    # ③ 完全重复 → 422 invalid_manifest。
    res_dup = _put_manifest(server["endpoint"], headers, str_pkg_id, n_version,
                            [{"path": "raw/a.bin", "role": "raw", "blob_id": blob.str_blob_id},
                             {"path": "raw/a.bin", "role": "raw", "blob_id": blob.str_blob_id}])
    assert res_dup.status_code == 422, res_dup.text
    assert res_dup.json()["error"]["code"] == "invalid_manifest", res_dup.text

    # ④ 非相邻前缀冲突 {"a","a-b","a/c"} → 422 invalid_manifest（旧算法只比排序相邻项会漏检）。
    res_prefix = _put_manifest(
        server["endpoint"], headers, str_pkg_id, n_version,
        [{"path": "a", "role": "raw", "blob_id": blob.str_blob_id},
         {"path": "a-b", "role": "raw", "blob_id": blob.str_blob_id},
         {"path": "a/c", "role": "raw", "blob_id": blob.str_blob_id}])
    assert res_prefix.status_code == 422, res_prefix.text
    assert res_prefix.json()["error"]["code"] == "invalid_manifest", res_prefix.text

    # ⑤ 结构错误：缺少 entries / path 非字符串 → 400 invalid_request（不是 500）。
    res_missing = requests.put(
        f"{server['endpoint']}/v1/packages/{str_pkg_id}/versions/{n_version}/manifest",
        headers=headers, timeout=30, json={"metadata": {"device": "d"}})
    assert res_missing.status_code == 400 and (
        res_missing.json()["error"]["code"] == "invalid_request"), res_missing.text
    res_type = _put_manifest(server["endpoint"], headers, str_pkg_id, n_version,
                             [{"path": 42, "role": "raw", "blob_id": blob.str_blob_id}])
    assert res_type.status_code == 400 and (
        res_type.json()["error"]["code"] == "invalid_request"), res_type.text

    # ⑥ 路径校验先于 Blob 引用查询：非法路径 + 不存在的 blob 仍是 invalid_path。
    res_order = _put_manifest(server["endpoint"], headers, str_pkg_id, n_version,
                              [{"path": "/etc/passwd", "role": "raw",
                                "blob_id": "0" * 32}])
    assert res_order.status_code == 400 and (
        res_order.json()["error"]["code"] == "invalid_path"), res_order.text

    # 合法清单用 SDK 的本地构建再走一遍（补齐"合法请求按实际构造流程可用"这一条）。
    res_built = _put_manifest(
        server["endpoint"], headers, str_pkg_id, n_version,
        build_manifest([{"path": "raw/session.mcap", "role": "raw",
                         "blob_id": blob.str_blob_id}],
                       opt_device="robot-path")["entries"])
    assert res_built.status_code == 200, res_built.text


def test_historical_versions_survive_replay_restore_and_audit(server, headers, tmp_path):
    """历史兼容 + G1：读取/旧日志重放/快照恢复不被追溯拒绝；审计只读数不阻断。"""
    str_project = server["project"]
    str_pkg = server["package"]

    # ① 旧日志重放：服务启动时从 index 0 重放了两条旧命令，其中版本 1 的路径非法。
    res_log = _get_version(server["endpoint"], headers, str_pkg, 1)
    assert res_log.status_code == 200, res_log.text
    assert _manifest_paths(res_log.json()) == [k_seed_log_path], res_log.text

    # ② 快照恢复：另一个根目录在启动时先 restore 快照、再重放边界之后的 noop，
    #    快照里的版本 1 含另一条非法路径（反斜杠 + 冒号），必须同样可读。
    #    令牌与项目都在停机窗口离线解析（服务运行中持有 RocksDB LOCK）。
    res_projects = _run(server["snapshot_root"], ["bootstrap-list-projects"])
    assert res_projects.returncode == 0, res_projects.stderr
    str_snap_project = res_projects.stdout.split()[0]
    str_snap_token = next(
        line.split(": ", 1)[1]
        for line in _run(server["snapshot_root"], ["bootstrap-token", str_snap_project, "--write"]
                         ).stdout.splitlines()
        if line.startswith("token:"))
    proc, str_snap_endpoint = sp_server.launch_server(
        server["snapshot_root"], map_extra_env={"AUTH_LEGACY_TOKEN_MODE": "shadow"},
        str_log_tag="sp-manifest-snap")
    try:
        map_snap_headers = {"Authorization": f"Bearer {str_snap_token}",
                            "X-Project-ID": str_snap_project}
        res_snap = _get_version(str_snap_endpoint, map_snap_headers, str_pkg, 1)
        assert res_snap.status_code == 200, res_snap.text
        assert _manifest_paths(res_snap.json()) == [k_seed_snapshot_path], res_snap.text
        # 同一进程里入口检查同样生效：对快照现场里的草稿版本（版本 2）重新 PUT
        # 同一份非法清单被拒（版本 1 已发布，先撞 409 invalid_state）。
        res_snap_reput = _put_manifest(str_snap_endpoint, map_snap_headers, str_pkg, 2,
                                       [{"path": k_seed_snapshot_path, "role": "raw",
                                         "blob_id": "0" * 32}])
        assert res_snap_reput.status_code == 400, res_snap_reput.text
        assert res_snap_reput.json()["error"]["code"] == "invalid_path", res_snap_reput.text
    finally:
        sp_server.terminate(proc)

    # ②b 旧日志里的**草稿**版本（版本 2）同样可读；D1 的"重新 PUT 按新规则校验"就落在它上。
    res_draft = _get_version(server["endpoint"], headers, str_pkg, 2)
    assert res_draft.status_code == 200, res_draft.text
    assert _manifest_paths(res_draft.json()) == [k_seed_draft_path], res_draft.text

    # ③ 入口检查在同一进程里确实生效：对既有草稿重新 PUT 同一份非法清单被 400 拒绝。
    res_reput = _put_manifest(
        server["endpoint"], headers, str_pkg, 2,
        [{"path": k_seed_log_path, "role": "raw", "blob_id": "0" * 32}])
    assert res_reput.status_code == 400, res_reput.text
    assert res_reput.json()["error"]["code"] == "invalid_path", res_reput.text
    # 重新 PUT 被拒后历史版本仍读得到（没有被"顺带"改写）。
    res_after = _get_version(server["endpoint"], headers, str_pkg, 2)
    assert res_after.status_code == 200 and (
        _manifest_paths(res_after.json()) == [k_seed_draft_path]), res_after.text

    # ④ G1 存量审计（服务运行中）：拿不到实例锁 → 退出码 2、不改动现场、不静默通过。
    res_busy = _run(server["root"], ["audit-manifests"])
    assert res_busy.returncode == 2, (res_busy.returncode, res_busy.stdout, res_busy.stderr)
    assert _sections(res_busy)["overall"]["instance_lock_held"] is False, res_busy.stdout


def test_stock_audit_reports_counts_without_blocking(tmp_path):
    """G1：停机窗口的存量审计只报告分类计数，脱敏且不因存量非法而失败。"""
    path_root = tmp_path / "audit"
    path_root.mkdir()
    str_project = sp_server.create_project("audit", path_root)
    str_pkg = "pkg-audit-" + uuid.uuid4().hex[:8]
    _seed_legacy_manifest(path_root, str_project, str_pkg)

    res = _run(path_root, ["audit-manifests"])
    assert res.returncode == 0, (res.returncode, res.stdout, res.stderr)
    js = _sections(res)
    assert js["overall"]["status"] == "complete", js
    assert js["overall"]["instance_lock_held"] is True, js
    js_paths = js["manifest_paths"]
    # 停机审计看到的是"快照恢复 + 已落盘状态"，**尚未重放日志**（重放要等开服）。
    # 存量现场（由 storage-unit 直写状态机，绕开入口）：版本 3 合法
    # （raw/ok-a.bin、raw/ok-b.bin）、版本 4 非法单路径（raw/./bad.bin）、
    # 版本 5 完全重复（raw/dup.bin ×2）、版本 6 非相邻前缀冲突（a 与 a/c 被 a-b 隔开）。
    # 版本 1/2 只在 Raft 日志里，开服重放后才出现（见第 4 段断言）。
    assert js_paths["versions_with_manifest"] == 4, js_paths
    assert js_paths["affected_versions"] == 3, js_paths
    assert js_paths["invalid_single_paths"] == 1, js_paths
    assert js_paths["versions_with_invalid_path"] == 1, js_paths
    assert js_paths["duplicate_paths"] == 1, js_paths
    assert js_paths["versions_with_duplicate_path"] == 1, js_paths
    assert js_paths["prefix_conflicts"] == 1, js_paths
    assert js_paths["versions_with_prefix_conflict"] == 1, js_paths
    assert js_paths["path_type_errors"] == 0 and js_paths["manifest_missing"] == 0, js_paths
    assert js_paths["entries_total"] == 8, js_paths
    # 脱敏：报告里不得出现项目/包标识或路径明文。
    for str_secret in (str_project, str_pkg, k_seed_log_path, k_seed_draft_path, "legacy"):
        assert str_secret not in res.stdout, (str_secret, res.stdout)

    # 服务能在同一现场正常启动并读到历史版本（审计不改动任何键）。
    str_token = sp_server.issue_token(str_project, path_root, b_write=True)
    proc, str_endpoint = sp_server.launch_server(
        path_root, map_extra_env={"AUTH_LEGACY_TOKEN_MODE": "shadow"},
        str_log_tag="sp-manifest-audit")
    try:
        res_read = _get_version(
            str_endpoint,
            {"Authorization": f"Bearer {str_token}", "X-Project-ID": str_project},
            str_pkg, 1)
        assert res_read.status_code == 200 and (
            _manifest_paths(res_read.json()) == [k_seed_log_path]), res_read.text
    finally:
        sp_server.terminate(proc)

    # ④ 再次停机审计：现场多了"开服重放出来的版本 1/2"，两者路径非法，计数随之增加。
    #    这同时证明审计是**只读**的（否则它会把重放结果写进现场、或把日志当成已应用）。
    res_again = _run(path_root, ["audit-manifests"])
    assert res_again.returncode == 0, (res_again.returncode, res_again.stdout, res_again.stderr)
    js_again = _sections(res_again)["manifest_paths"]
    assert js_again["versions_with_manifest"] == 6, js_again
    assert js_again["invalid_single_paths"] == 3, js_again
    assert js_again["versions_with_invalid_path"] == 3, js_again
    assert js_again["affected_versions"] == 5, js_again
    assert js_again["duplicate_paths"] == 1 and js_again["prefix_conflicts"] == 1, js_again
    assert js_again["entries_total"] == 10, js_again
