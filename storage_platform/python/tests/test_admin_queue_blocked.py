"""B4-R08 §10.1/§10.3：离线管理队列的失败保留、blocked 诊断与 readiness（真实二进制）。

背景（docs/batch4-review-remediation-plan.md §10）：`bootstrap-*` 改状态命令停机时写入本
节点队列 `admin_queue/<seq>`，节点启动后按序经 Raft 提交。旧消费器把"提交成功"当成
"业务成功"——确定性的业务失败（如"禁用不存在的用户"）也会把队列项删掉并让 /health/ready
回到 200，既丢掉了运维可见的失败，也让排在其后的命令在新条件下被静默重放。

本波次（§10.1）把消费结果分成四类，其中"确定性业务失败/命中失败缓存"必须：保留原条目、
落盘 blocked 诊断（本节点 Raft 库 `admin_queue_status/<seq>`）、**停止自动重试**、不越过该
序号、readiness 非 200 且给出可读诊断；进程重启不自动解除 blocked。

本模块用真实 storage-server 端到端覆盖 §10.3 的前半段：

1. 停机入队：建项目 A（成功）→ 禁用**不存在**的用户 U（确定性失败 not_found）→ 建项目 B
   与签发令牌 T（必须**不执行**）。启动后 A 生效、B 未建、T 不可用（401），
   /health/ready 非 200 且 `database_detail` 给出含 `seq=2` 与 `not_found` 的诊断；
2. 停服后只读核对：A 在状态机里、B 不在（证明"不越过该序号"）；
3. 重启：仍 blocked、ready 仍非 200、B 仍未建（blocked 持久化，不自动解除、不重放同一确定失败）；
4. 目标后来创建：把"创建用户 U"的命令排在后面（seq5），重启后旧条目仍是原来的 not_found
   失败，U 没有被创建、更没有被"成功禁用"——修正必须显式处置旧失败并换新 admin_op_id（§10.2）；
5. 脱敏：数据目录全部文件与服务日志里都不出现口令明文与令牌明文。

判别性：
- 把"提交成功"当"业务成功"（旧行为：ok=false 也删条目）→ 用例的 blocked 与
  "ready 非 200"断言失败（基线实测：ready=200、项目 B 被建、令牌可用）；
- blocked 只留在内存（重启即重试）→ "重启后仍 blocked"断言失败；
- 诊断复制整个命令对象 → 脱敏断言失败。

需要已编译的 storage-server；缺失时按 sp_server.server_bin_or_skip 跳过/硬错误。
"""

from __future__ import annotations

import os
import subprocess
import time
import uuid
from pathlib import Path

import requests

import sp_server

# 模块级 gate：缺二进制时跳过；SP_TEST_SERVER_BIN 配错或 SP_REQUIRE_SERVER_BIN=1
#   时为硬错误（语义见 sp_server.server_bin_or_skip）。
sp_server.server_bin_or_skip()

k_password = "r08-queue-blocked-password"


def _run_bootstrap(path_root: Path, v_args: list, str_stdin: str | None = None):
    """直接跑引导子命令（不经 sp_admin），返回 CompletedProcess（不 check，便于断言）。"""
    return subprocess.run(
        [str(sp_server.server_bin()), *v_args],
        env={**os.environ, "STORAGE_ROOT": str(path_root)},
        input=str_stdin, capture_output=True, text=True, timeout=120)


def _launch(path_root: Path, str_log_tag: str):
    """启动单节点服务并等到 `/health/live` 可用。

    不能用 sp_server.launch_server：它等 `/health/ready`==200，而本用例的**预期**就是
    ready 永远非 200（队列被 blocked 卡住）。liveness 不受 readiness 门控影响，用它判断
    "进程起来了、端口可连"。
    """
    n_port = sp_server.free_port()
    map_env = {
        **os.environ,
        "STORAGE_ROOT": str(path_root),
        "NODE_ID": "node-1",
        "CLUSTER_NODES": "node-1",
        "LISTEN_ADDRESS": "127.0.0.1",
        "PORT": str(n_port),
        "LOG_PATH": f"/tmp/{str_log_tag}.log",
        "AUTH_LEGACY_TOKEN_MODE": "shadow",
        "WEB_LOGIN_RATE_LIMIT": "600/min",
    }
    path_stderr = Path(f"/tmp/{str_log_tag}-stderr.log")
    h_log = open(path_stderr, "w")
    proc = subprocess.Popen([str(sp_server.server_bin())], env=map_env,
                            stdout=h_log, stderr=subprocess.STDOUT)
    h_log.close()
    str_endpoint = f"http://127.0.0.1:{n_port}"
    tp_deadline = time.monotonic() + 30.0
    while time.monotonic() < tp_deadline:
        if proc.poll() is not None:
            raise RuntimeError(f"storage-server 提前退出（code={proc.returncode}），见 {path_stderr}")
        try:
            if requests.get(f"{str_endpoint}/health/live", timeout=1).status_code == 200:
                return proc, str_endpoint
        except requests.RequestException:
            pass
        time.sleep(0.2)
    sp_server.terminate(proc)
    raise RuntimeError(f"storage-server 30 秒内未响应 /health/live，见 {path_stderr}")


def _wait_blocked(str_endpoint: str, n_timeout: float = 30.0):
    """等 readiness 报出"队列失败条目"诊断；ready 变 200 立即返回（调用方据此报错）。"""
    res_last = None
    tp_deadline = time.monotonic() + n_timeout
    while time.monotonic() < tp_deadline:
        res_last = requests.get(f"{str_endpoint}/health/ready", timeout=2)
        if res_last.status_code == 200:
            return res_last
        try:
            str_detail = res_last.json().get("database_detail", "")
        except ValueError:
            str_detail = ""
        if "not_found" in str_detail:
            return res_last
        time.sleep(0.2)
    assert res_last is not None
    return res_last


def _metric_value(str_metrics: str, str_name: str) -> int | None:
    """从 Prometheus 文本里取一个 gauge 的值（缺行返回 None）。"""
    for str_line in str_metrics.splitlines():
        v_parts = str_line.split()
        if len(v_parts) == 2 and v_parts[0] == str_name:
            try:
                return int(float(v_parts[1]))
            except ValueError:
                return None
    return None


def _read_all_files(path_root: Path, v_extra: list) -> str:
    """把数据目录下的全部文件与给定日志拼成一个大字符串（脱敏扫描用）。"""
    v_parts = []
    for path_file in sorted(path_root.rglob("*")):
        if path_file.is_file():
            v_parts.append(path_file.read_bytes().decode("utf-8", errors="replace"))
    for str_extra in v_extra:
        path_extra = Path(str_extra)
        if path_extra.is_file():
            v_parts.append(path_extra.read_text(encoding="utf-8", errors="replace"))
    return "\n".join(v_parts)


def _unlink_logs(str_tag: str) -> None:
    """日志是追加打开：先删同名残留，避免把上次运行的行当成本次现场。"""
    for str_suffix in (".log", "-stderr.log"):
        Path(f"/tmp/{str_tag}{str_suffix}").unlink(missing_ok=True)


def test_admin_queue_blocked_keeps_entry_and_unready(tmp_path):
    """§10.3：不存在的用户的禁用条目入队 → 启动后保持 blocked、ready 非 200、后续条目不执行；
    重启仍保留；目标后来创建也不会把旧 ID 变成功；队列与诊断日志脱敏。
    """
    path_root = tmp_path / "aq-blocked"
    path_root.mkdir()
    str_suffix = uuid.uuid4().hex[:8]
    str_name_a = f"aq-a-{str_suffix}"
    str_name_b = f"aq-b-{str_suffix}"
    # 禁用目标：32 位十六进制用户 ID（不存在）。
    str_user_missing = uuid.uuid4().hex
    assert len(str_user_missing) == 32

    # ---- 停机入队（按序）：seq1 建项目 A、seq2 禁用不存在的用户 U、seq3 建项目 B、seq4 签发令牌 ----
    str_project_a = sp_server.create_project(str_name_a, path_root)
    res_disable = _run_bootstrap(path_root, ["bootstrap-disable-user", str_user_missing])
    assert res_disable.returncode == 0, res_disable.stderr
    str_project_b = sp_server.create_project(str_name_b, path_root)
    str_token_late = sp_server.issue_token(str_project_a, path_root, b_write=True)
    assert str_project_a != str_project_b

    # ---- 第一次启动：seq1 成功；seq2 确定性失败 → blocked；seq3/seq4 不得执行 ----
    str_tag1 = f"sp-aq-blocked-{os.getpid()}-{int(time.time())}"
    _unlink_logs(str_tag1)
    proc, str_endpoint = _launch(path_root, str_tag1)
    try:
        res_ready = _wait_blocked(str_endpoint)
        str_detail = res_ready.json().get("database_detail", "") if res_ready.content else ""
        assert res_ready.status_code == 503, (
            f"存在 blocked 条目时 /health/ready 必须非 200；实际 {res_ready.status_code}: "
            f"{res_ready.text}")
        assert "not_found" in str_detail and "seq=2" in str_detail, (
            f"readiness 必须给出可读的 blocked 诊断（含 seq 与失败码），实际 {str_detail!r}")
        # 后续条目未执行：seq4 的令牌不可用。
        res_token = requests.get(f"{str_endpoint}/v1/packages",
                                 headers={"Authorization": f"Bearer {str_token_late}",
                                          "X-Project-ID": str_project_a}, timeout=5)
        assert res_token.status_code == 401, (
            f"blocked 序号之后的令牌命令不得执行（令牌应无效），实际 {res_token.status_code}")
        # 指标暴露 blocked 与待办数（编排器/告警可见）。
        str_metrics = requests.get(f"{str_endpoint}/metrics", timeout=5).text
        n_blocked = _metric_value(str_metrics, "sp_admin_queue_blocked")
        n_pending = _metric_value(str_metrics, "sp_admin_queue_pending")
        assert n_blocked == 1, f"缺少 sp_admin_queue_blocked=1 指标：{n_blocked!r}"
        assert n_pending is not None and n_pending >= 3, (
            f"seq2/3/4 三条仍在队列里，pending 应至少为 3：{n_pending!r}")
        # liveness 不受影响（不触发无意义重启）。
        assert requests.get(f"{str_endpoint}/health/live", timeout=5).status_code == 200
    finally:
        sp_server.terminate(proc)

    # ---- 停服只读核对：seq1 已生效、seq3 未执行（不越过失败序号） ----
    res_list = _run_bootstrap(path_root, ["bootstrap-list-projects"])
    assert res_list.returncode == 0, res_list.stderr
    assert str_name_a in res_list.stdout, f"seq1 的项目应已生效：{res_list.stdout!r}"
    assert str_name_b not in res_list.stdout, (
        f"blocked 序号之后的建项目命令不得执行：{res_list.stdout!r}")

    # ---- 重启：blocked 不自动解除（诊断持久化），后续条目仍不执行 ----
    str_tag2 = f"sp-aq-blocked2-{os.getpid()}-{int(time.time())}"
    _unlink_logs(str_tag2)
    proc2, str_endpoint2 = _launch(path_root, str_tag2)
    try:
        res_ready2 = _wait_blocked(str_endpoint2)
        str_detail2 = res_ready2.json().get("database_detail", "") if res_ready2.content else ""
        assert res_ready2.status_code == 503 and "not_found" in str_detail2, (
            f"重启后必须仍 blocked（不自动解除）：{res_ready2.status_code} {str_detail2!r}")
        assert "seq=2" in str_detail2, (
            f"重启后诊断仍指向原始失败条目 seq=2：{str_detail2!r}")
    finally:
        sp_server.terminate(proc2)
    res_list2 = _run_bootstrap(path_root, ["bootstrap-list-projects"])
    assert res_list2.returncode == 0, res_list2.stderr
    assert str_name_b not in res_list2.stdout, (
        f"重启后 blocked 序号之后的命令仍不得执行：{res_list2.stdout!r}")

    # ---- 目标后来创建：把"创建用户 U"排在后面。旧条目仍是原失败，U 不被创建、更不被禁用 ----
    res_create_u = _run_bootstrap(
        path_root,
        ["bootstrap-user", "later-user-r08", "--project", str_project_a, "--write",
         "--id", str_user_missing],
        str_stdin=k_password + "\n")
    assert res_create_u.returncode == 0, res_create_u.stderr
    str_tag3 = f"sp-aq-blocked3-{os.getpid()}-{int(time.time())}"
    _unlink_logs(str_tag3)
    proc3, str_endpoint3 = _launch(path_root, str_tag3)
    try:
        res_ready3 = _wait_blocked(str_endpoint3)
        str_detail3 = res_ready3.json().get("database_detail", "") if res_ready3.content else ""
        assert (res_ready3.status_code == 503 and "seq=2" in str_detail3
                and "not_found" in str_detail3), (
            "目标后来被创建后，旧条目仍必须是原来的 not_found 失败（不得转成功）："
            f"{res_ready3.status_code} {str_detail3!r}")
    finally:
        sp_server.terminate(proc3)
    res_users = _run_bootstrap(path_root, ["bootstrap-list-users"])
    assert res_users.returncode == 0, res_users.stderr
    assert str_user_missing not in res_users.stdout, (
        f"排在被阻断条目之后的建用户命令不得执行：{res_users.stdout!r}")
    res_list3 = _run_bootstrap(path_root, ["bootstrap-list-projects"])
    assert str_name_b not in res_list3.stdout, res_list3.stdout

    # ---- 脱敏：队列内容与诊断日志里都不出现口令/令牌明文 ----
    str_all = _read_all_files(
        path_root,
        [f"/tmp/{str_tag1}.log", f"/tmp/{str_tag1}-stderr.log",
         f"/tmp/{str_tag2}.log", f"/tmp/{str_tag2}-stderr.log",
         f"/tmp/{str_tag3}.log", f"/tmp/{str_tag3}-stderr.log"])
    assert k_password not in str_all, "数据目录/日志里出现了口令明文"
    assert str_token_late not in str_all, "数据目录/日志里出现了令牌明文"
    assert str_user_missing in str_all, (
        "对照：被阻断条目/诊断本身应当出现在数据目录里（否则上面的脱敏断言是空断言）")
