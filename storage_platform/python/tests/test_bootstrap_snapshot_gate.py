"""P0-2 最终形态：`bootstrap-*` 改状态命令改为"入队 → 启动后经 Raft 提交"（评审方案 §5.9）。

背景（docs/code-review-remediation-plan.md §2 P0-2 与 §5.9「管理操作的在线化」）：

- 旧形态：`bootstrap-*` 直接写本地 MetaState、不经 Raft；启动时只要 `snapshot_index != 0`
  就整体 restore（先删光各 CF 旧键再写快照），离线写入既不在快照里也不在日志里——重启
  即被撤销。过渡措施曾是"有快照时拒绝改状态的引导命令"。
- 现行（本波次 §5.9）：`bootstrap-*` **不再直写状态机**，而是把完整的管理命令写入本节点
  队列 `admin_queue/<seq>`（与 Raft 日志同库、独立键空间、**不进快照**）。节点启动后由
  消费器按序经 Raft 提交，命令随 Raft 复制到全集群，因此**有快照也能生效**（快照恢复不碰
  队列）。过渡门禁 BootstrapCheckWriteGate 随之退役。

本模块用真实 storage-server 端到端覆盖：

1. 有快照的节点上停服执行 `bootstrap-token --write`：**入队成功**（退出码 0、输出 token
   行），且命令不在本地 MetaState 里（不直写）——只读 `bootstrap-list-tokens` 看不到它；
2. 该节点重启消费后，命令经 Raft 生效：新令牌的可经 HTTP 使用（或至少出现在令牌列表）；
3. 只读命令（list-*）不受限制。

判别性：
- 把入队改回"有快照即拒绝" → 用例 1 的"退出码 0"断言失败；
- 把入队改回直写 MetaState → 用例 1 的"重启前 list-tokens 看不到"断言失败；
- 消费器不删队列项/不提交 → 用例 2 的"重启后令牌生效"断言失败。

需要已编译的 storage-server；缺失时按 sp_server.server_bin_or_skip 跳过/硬错误。
"""

from __future__ import annotations

import hashlib
import os
import subprocess
import time
from pathlib import Path

import requests

import sp_server

# 模块级 gate：缺二进制时跳过；SP_TEST_SERVER_BIN 配错或 SP_REQUIRE_SERVER_BIN=1
#   时为硬错误（语义见 sp_server.server_bin_or_skip）。
sp_server.server_bin_or_skip()


def _run_bootstrap(path_root: Path, v_args: list, map_env: dict | None = None):
    """直接跑引导子命令（不经 sp_admin），返回 CompletedProcess。"""
    return subprocess.run(
        [str(sp_server.server_bin()), *v_args],
        env={**os.environ, "STORAGE_ROOT": str(path_root), **(map_env or {})},
        capture_output=True, text=True, timeout=120)


def _wait_for_snapshot(str_log_tag: str, n_timeout: float = 60.0) -> bool:
    """等维护轮把快照写进日志（LOG_PATH=/tmp/<tag>.log，见 launch_distributed_server）。

    调用方必须传入**本次运行唯一**的 tag，并先删除同名日志：日志是追加打开，
    固定 tag 会命中上次运行的残留行，导致"快照已生成"被误判。
    """
    path_log = Path(f"/tmp/{str_log_tag}.log")
    tp_deadline = time.monotonic() + n_timeout
    while time.monotonic() < tp_deadline:
        if path_log.exists() and "engine.raft_snapshot" in path_log.read_text(
                encoding="utf-8", errors="replace"):
            return True
        time.sleep(0.3)
    return False


def _make_uploads(str_endpoint: str, str_token: str, n_count: int) -> None:
    """连续创建上传会话：每条 POST /v1/uploads 都经 Raft 落一条命令。"""
    v_headers = {"Authorization": f"Bearer {str_token}"}
    for n_index in range(n_count):
        res = requests.post(
            f"{str_endpoint}/v1/uploads",
            headers={**v_headers, "Idempotency-Key": f"bsnap-{n_index}"},
            json={"size": 1, "sha256": "a" * 64}, timeout=10)
        assert res.status_code == 201, res.text


def test_bootstrap_enqueue_takes_effect_across_snapshot(tmp_path):
    """有快照的节点：bootstrap-token 入队成功，重启消费后经 Raft 生效（P0-2 §5.9）。

    判别性：改回"有快照即拒绝" → 入队断言失败；改回直写状态机 → "重启前不可见"断言失败；
    消费器不提交 → "重启后生效"断言失败。
    """
    path_root = tmp_path / "bsnap"
    path_root.mkdir()
    str_project = sp_server.create_project("bsnap", path_root)
    str_token = sp_server.issue_token(str_project, path_root, b_write=True)

    str_tag = f"sp-bsnap-{os.getpid()}-{int(time.time())}"
    # 日志是追加打开：先删除同名残留，避免把上次运行的行当成"本次已生成快照"。
    for str_suffix in (".log", "-stderr.log"):
        Path(f"/tmp/{str_tag}{str_suffix}").unlink(missing_ok=True)
    # 阈值取配置下限 100、快照间隔取下限 1000ms、维护轮 1s：百余次命令内必生成快照。
    proc, str_endpoint = sp_server.launch_server(
        path_root,
        map_extra_env={"SNAPSHOT_THRESHOLD": "100", "SNAPSHOT_MIN_INTERVAL_MS": "1000",
                       "EXPIRE_SWEEP_SECONDS": "1"},
        str_log_tag=str_tag)
    try:
        _make_uploads(str_endpoint, str_token, 130)
        assert _wait_for_snapshot(str_tag), (
            "维护轮未在超时内生成快照（检查 SNAPSHOT_THRESHOLD/SNAPSHOT_MIN_INTERVAL_MS）；"
            "本用例依赖 snapshot_index != 0 的现场")
    finally:
        sp_server.terminate(proc)

    # 停服后签发新令牌：入队成功、输出 token 行（sp_admin 依赖 field: value 解析）。
    str_new_token = "c" * 64
    res = _run_bootstrap(path_root, ["bootstrap-token", str_project, "--write"],
                         {"SP_BOOTSTRAP_TOKEN": str_new_token})
    assert res.returncode == 0, (
        f"有快照时 bootstrap-token 应入队成功（命令经 Raft 生效、不受快照恢复影响），"
        f"实际退出码 {res.returncode}，stderr={res.stderr!r}")
    assert f"token: {str_new_token}" in res.stdout, res.stdout
    assert f"project_id: {str_project}" in res.stdout, res.stdout
    # 提示应说明"经 Raft 提交生效"，而不是旧过渡措施的"只在本节点生效、安装快照会丢失"。
    assert "Raft" in res.stderr, res.stderr

    # 判别性核心：入队不直写状态机——重启消费前，本地 list-tokens 看不到新令牌。
    str_new_digest = hashlib.sha256(str_new_token.encode()).hexdigest()
    res_list = _run_bootstrap(path_root, ["bootstrap-list-tokens", str_project])
    assert res_list.returncode == 0, res_list.stderr
    assert str_new_digest not in res_list.stdout, (
        "引导直写了本地状态机（入队路径不应在重启前可见）", res_list.stdout)
    # 原有令牌仍在且有效（本用例的现场没有被破坏）。
    assert "active" in res_list.stdout, res_list.stdout

    # 重启节点：消费器把队列命令经 Raft 提交，新令牌随之对全集群生效。
    str_tag2 = f"sp-bsnap2-{os.getpid()}-{int(time.time())}"
    for str_suffix in (".log", "-stderr.log"):
        Path(f"/tmp/{str_tag2}{str_suffix}").unlink(missing_ok=True)
    proc2, str_endpoint2 = sp_server.launch_server(path_root, str_log_tag=str_tag2)
    try:
        # HTTP 使用新令牌：能列出项目即说明令牌已登记且有效。
        res_api = requests.get(f"{str_endpoint2}/v1/packages",
                               headers={"Authorization": f"Bearer {str_new_token}",
                                        "X-Project-ID": str_project}, timeout=10)
        assert res_api.status_code == 200, (
            f"重启消费后新令牌应生效（经 Raft 提交），实际 {res_api.status_code}: "
            f"{res_api.text}")
    finally:
        sp_server.terminate(proc2)

    # 停机只读核对：令牌摘要已在本地状态机（Raft 结果已复制/应用）。
    res_final = _run_bootstrap(path_root, ["bootstrap-list-tokens", str_project])
    assert res_final.returncode == 0, res_final.stderr
    assert str_new_digest in res_final.stdout, (
        f"重启消费后令牌摘要应出现在列表里：{res_final.stdout!r}")
    # 只读命令不受限制：list-projects 仍可读本地 MetaState。
    res_projects = _run_bootstrap(path_root, ["bootstrap-list-projects"])
    assert res_projects.returncode == 0, res_projects.stderr
    assert str_project in res_projects.stdout, res_projects.stdout


def test_bootstrap_enqueue_stays_pending_until_consumed(tmp_path):
    """入队后、节点启动消费前：命令只在队列里（不进本地状态机、也不被误报生效）。

    判别性：若引导改回直写 MetaState，"重启前 list-tokens 可见"断言失败；若消费器不把
    命令经 Raft 提交，"重启后 HTTP 可用"断言失败。
    """
    path_root = tmp_path / "bwarn"
    path_root.mkdir()
    str_project = sp_server.create_project("bwarn", path_root)
    str_token = sp_server.issue_token(str_project, path_root, b_write=True)

    # 默认阈值 10000：少量命令不会生成快照，但 Raft 日志已非空。
    proc, str_endpoint = sp_server.launch_server(path_root, str_log_tag="sp-bwarn")
    try:
        _make_uploads(str_endpoint, str_token, 2)
    finally:
        sp_server.terminate(proc)

    str_new_token = "d" * 64
    res = _run_bootstrap(path_root, ["bootstrap-token", str_project, "--write"],
                         {"SP_BOOTSTRAP_TOKEN": str_new_token})
    assert res.returncode == 0, (
        f"入队应成功，实际退出码 {res.returncode}，stderr={res.stderr!r}")
    assert f"token: {str_new_token}" in res.stdout, res.stdout
    assert f"project_id: {str_project}" in res.stdout, res.stdout

    # 入队未消费前不可见（不直写状态机）。
    res_list = _run_bootstrap(path_root, ["bootstrap-list-tokens", str_project])
    str_new_digest = hashlib.sha256(str_new_token.encode()).hexdigest()
    assert str_new_digest not in res_list.stdout, res_list.stdout

    # 启动消费后生效。
    proc2, str_endpoint2 = sp_server.launch_server(path_root, str_log_tag="sp-bwarn2")
    try:
        res_api = requests.get(f"{str_endpoint2}/v1/packages",
                               headers={"Authorization": f"Bearer {str_new_token}",
                                        "X-Project-ID": str_project}, timeout=10)
        assert res_api.status_code == 200, res_api.text
    finally:
        sp_server.terminate(proc2)
