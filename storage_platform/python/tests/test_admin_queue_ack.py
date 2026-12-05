"""B4-R08 §10.2/§10.3：离线管理队列的失败诊断与确认处置（真实二进制）。

背景：批次 4 R08 前半（§10.1）把"确定性业务失败"从"删除条目当成功"改成"保留原条目、
落盘 blocked 诊断、停止自动重试、readiness 非 200"。但那条失败**没有任何处置入口**：
它会永远堵住后续入队命令，重启也不解除，只能人工删库。§10.2 要求一个离线、
停机执行的确认处置面：

1. `storage-server inspect-admin-queue`：只读列出 `admin_queue/<seq>` 的条目
   （序号、op、状态、原因码、入队/施加时间、是否队首阻塞项），脱敏、支持按状态过滤
   与 `--json`；服务运行中（取不到实例锁）退出码 2，与 audit-manifests 同口径；
2. `storage-server ack-admin-queue-failure --seq N`：只接受 blocked/failed 条目，
   与归档、移除条目、移除诊断**同一 sync WriteBatch**；幂等且不改首次确认时间；
   未知序号明确失败；pending/applied 拒绝；不实现自动重试或丢弃业务命令；
3. `sp-admin queue inspect` / `sp-admin queue ack-failure`：同一语义的 CLI 封装。

本模块用真实二进制覆盖 §10.3 的后半段（§10.3 前半段见 test_admin_queue_blocked.py）：

- 停机入队：建项目 A(seq1) → 禁用**不存在**的用户 U(seq2，not_found) → 建项目 B(seq3)
  → 签发令牌 T(seq4)；启动后 seq2 blocked、seq3/seq4 不执行；
- 运行中：inspect 与 ack 都必须退出码 2（实例锁被服务持有）；
- 停机：inspect 看到 blocked 与原因码（脱敏、可按状态过滤、--json 结构化）；
- ack 前置条件：pending（seq3）拒绝、未知序号（99）拒绝、参数错误非零；
- ack(seq2) 成功 → 重启后队列继续推进、项目 B 建立、令牌 T 可用；
- 幂等：重复 ack(seq2) 成功且首次确认时间不变；inspect 显示 acked；
- sp-admin 封装：`queue inspect` 透传同一 JSON，`queue ack-failure` 同样幂等。

判别性（撤销关键判据必须再失败）：
- inspect/ack 不取实例锁（服务运行中也照常执行）→ "运行中 exit 2"断言失败；
- ack 接受 pending → "pending 拒绝"断言失败；
- ack 只删条目不写归档 → "inspect 显示 acked / 幂等首次时间"断言失败；
- ack 不删除诊断键 → "inspect 里仍有 blocked"断言失败（或重启后仍 blocked）。

需要已编译的 storage-server；缺失时按 sp_server.server_bin_or_skip 跳过/硬错误。
"""

from __future__ import annotations

import hashlib
import json
import os
import subprocess
import sys
import time
import uuid
from pathlib import Path

import requests

import sp_server

# 模块级 gate：缺二进制时跳过；SP_TEST_SERVER_BIN 配错或 SP_REQUIRE_SERVER_BIN=1
# 时为硬错误（语义见 sp_server.server_bin_or_skip）。
sp_server.server_bin_or_skip()

k_password = "r08-queue-ack-password"
k_python_root = Path(__file__).resolve().parents[1]


def _run_engine(path_root: Path, v_args: list):
    """直接跑引擎离线子命令（不经 sp_admin），返回 CompletedProcess（不 check）。"""
    return subprocess.run(
        [str(sp_server.server_bin()), *v_args],
        env={**os.environ, "STORAGE_ROOT": str(path_root)},
        capture_output=True, text=True, timeout=120)


def _run_sp_admin(path_root: Path, v_args: list):
    """跑 sp-admin CLI（python -m sp_admin）；STORAGE_ROOT/SP_SERVER_BIN 显式传入。"""
    map_env = {
        **os.environ,
        "STORAGE_ROOT": str(path_root),
        "SP_SERVER_BIN": str(sp_server.server_bin()),
        "PYTHONPATH": str(k_python_root) + os.pathsep + os.environ.get("PYTHONPATH", ""),
    }
    return subprocess.run([sys.executable, "-m", "sp_admin", *v_args], env=map_env,
                          capture_output=True, text=True, timeout=120)


def _launch(path_root: Path, str_log_tag: str):
    """启动单节点服务并等到 /health/live 可用（ready 在 blocked 时恒非 200）。"""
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
    """等 readiness 报出 blocked 诊断；ready 变 200 立即返回（调用方据此报错）。"""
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


def _unlink_logs(str_tag: str) -> None:
    for str_suffix in (".log", "-stderr.log"):
        Path(f"/tmp/{str_tag}{str_suffix}").unlink(missing_ok=True)


def _inspect_json(path_root: Path) -> dict:
    res = _run_engine(path_root, ["inspect-admin-queue", "--json"])
    assert res.returncode == 0, (res.returncode, res.stdout, res.stderr)
    js = json.loads(res.stdout.strip())
    assert isinstance(js, dict), res.stdout
    return js


def _entries_by_seq(js: dict) -> dict:
    return {int(item["seq"]): item for item in js.get("entries", [])}


def _seed_blocked_queue(path_root: Path, str_suffix: str):
    """停机按序入队：seq1 建项目 A、seq2 禁用不存在用户、seq3 建项目 B、seq4 签发令牌。

    返回 (项目 A id, 项目 B id, 项目 B 名, 令牌明文, 被禁用的用户 id)。
    """
    str_name_a = f"aq-ack-a-{str_suffix}"
    str_name_b = f"aq-ack-b-{str_suffix}"
    str_user_missing = uuid.uuid4().hex
    assert len(str_user_missing) == 32
    str_project_a = sp_server.create_project(str_name_a, path_root)
    res_disable = _run_engine(path_root, ["bootstrap-disable-user", str_user_missing])
    assert res_disable.returncode == 0, res_disable.stderr
    str_project_b = sp_server.create_project(str_name_b, path_root)
    str_token_late = sp_server.issue_token(str_project_a, path_root, b_write=True)
    assert str_project_a != str_project_b
    return str_project_a, str_project_b, str_name_b, str_token_late, str_user_missing


def test_inspect_and_ack_admin_queue_unblocks_restart(tmp_path):
    """§10.2/§10.3：blocked 条目可见、可确认处置；处置后重启队列继续推进。"""

    path_root = tmp_path / "aq-ack"
    path_root.mkdir()
    str_suffix = uuid.uuid4().hex[:8]
    (str_project_a, str_project_b, str_name_b,
     str_token_late, str_user_missing) = _seed_blocked_queue(path_root, str_suffix)
    str_token_digest = hashlib.sha256(str_token_late.encode("ascii")).hexdigest()

    # ---- 第一次启动：seq1 成功、seq2 blocked、seq3/seq4 不执行 ----
    str_tag1 = f"sp-aq-ack-{os.getpid()}-{int(time.time())}"
    _unlink_logs(str_tag1)
    proc, str_endpoint = _launch(path_root, str_tag1)
    try:
        res_ready = _wait_blocked(str_endpoint)
        str_detail = res_ready.json().get("database_detail", "") if res_ready.content else ""
        assert res_ready.status_code == 503 and "not_found" in str_detail, (
            f"前置：seq2 必须处于 blocked 且 ready 非 200：{res_ready.status_code} {str_detail!r}")

        # 服务运行中：实例锁被服务持有 → 两条命令都必须退出码 2（与 audit-manifests 同口径）。
        res_inspect_busy = _run_engine(path_root, ["inspect-admin-queue"])
        assert res_inspect_busy.returncode == 2, (
            f"服务运行中 inspect-admin-queue 必须 exit 2，实际 {res_inspect_busy.returncode}: "
            f"{res_inspect_busy.stdout} {res_inspect_busy.stderr}")
        res_ack_busy = _run_engine(path_root, ["ack-admin-queue-failure", "--seq", "2"])
        assert res_ack_busy.returncode == 2, (
            f"服务运行中 ack-admin-queue-failure 必须 exit 2，实际 {res_ack_busy.returncode}: "
            f"{res_ack_busy.stdout} {res_ack_busy.stderr}")
        res_sp_busy = _run_sp_admin(path_root, ["queue", "inspect"])
        assert res_sp_busy.returncode == 2, (
            f"sp-admin queue inspect 在服务运行中必须 exit 2：{res_sp_busy.returncode} "
            f"{res_sp_busy.stdout} {res_sp_busy.stderr}")
    finally:
        sp_server.terminate(proc)

    # ---- 停机只读诊断：blocked 在 seq2、原因码 not_found、队首阻塞项是 seq2 ----
    res_text = _run_engine(path_root, ["inspect-admin-queue"])
    assert res_text.returncode == 0, (res_text.returncode, res_text.stdout, res_text.stderr)
    assert "seq=2" in res_text.stdout and "state=blocked" in res_text.stdout, res_text.stdout
    assert "code=not_found" in res_text.stdout, res_text.stdout
    assert "head_blocked: " in res_text.stdout, res_text.stdout
    assert "state=pending" in res_text.stdout, res_text.stdout
    assert "overall:" in res_text.stdout, res_text.stdout

    js_inspect = _inspect_json(path_root)
    map_entries = _entries_by_seq(js_inspect)
    assert set(map_entries) >= {2, 3, 4}, f"队列条目序列号：{sorted(map_entries)}"
    assert map_entries[2]["state"] == "blocked", map_entries[2]
    assert map_entries[2]["code"] == "not_found", map_entries[2]
    assert map_entries[2]["op"] == "set_web_user_disabled", map_entries[2]
    assert map_entries[2]["head_blocked"] is True, map_entries[2]
    assert map_entries[2]["enqueued_at_ms"] and map_entries[2]["enqueued_at_ms"] > 0, map_entries[2]
    assert map_entries[3]["state"] == "pending" and map_entries[4]["state"] == "pending", map_entries
    assert map_entries[3]["head_blocked"] is False, map_entries[3]
    assert js_inspect["head_blocked_seq"] == 2, js_inspect.get("head_blocked_seq")
    assert js_inspect["counts"]["blocked"] == 1 and js_inspect["counts"]["pending"] == 2, (
        js_inspect["counts"])

    # 脱敏：令牌摘要、口令、命令原文都不得出现在诊断输出中（只给原因码与计数）。
    for str_blob in (res_text.stdout, json.dumps(js_inspect, ensure_ascii=False)):
        assert str_token_digest not in str_blob, "inspect 输出了令牌摘要原文"
        assert str_token_late not in str_blob, "inspect 输出了令牌明文"
        assert k_password not in str_blob, "inspect 输出了口令明文"
        assert "<redacted>" in str_blob, "inspect 未对目标做脱敏（对照断言）"

    # 状态过滤：--status blocked 只给阻塞条目；非法状态是参数错误（非零）。
    res_filtered = _run_engine(path_root, ["inspect-admin-queue", "--status", "blocked", "--json"])
    assert res_filtered.returncode == 0, res_filtered.stderr
    js_filtered = json.loads(res_filtered.stdout.strip())
    assert {int(i["seq"]) for i in js_filtered["entries"]} == {2}, js_filtered["entries"]
    res_bad_status = _run_engine(path_root, ["inspect-admin-queue", "--status", "bogus"])
    assert res_bad_status.returncode != 0, (
        f"非法 --status 必须非零退出：{res_bad_status.returncode} {res_bad_status.stdout}")
    res_bad_arg = _run_engine(path_root, ["ack-admin-queue-failure"])
    assert res_bad_arg.returncode != 0, res_bad_arg.stdout

    # ---- ack 前置条件：pending 拒绝、未知序号明确失败、op id 不符拒绝 ----
    res_pending = _run_engine(path_root, ["ack-admin-queue-failure", "--seq", "3"])
    assert res_pending.returncode != 0, (
        f"pending 条目不得被确认处置：{res_pending.returncode} {res_pending.stdout}")
    assert "pending" in (res_pending.stdout + res_pending.stderr), (
        res_pending.stdout + res_pending.stderr)
    res_unknown = _run_engine(path_root, ["ack-admin-queue-failure", "--seq", "99"])
    assert res_unknown.returncode != 0, res_unknown.stdout
    assert "不存在" in (res_unknown.stdout + res_unknown.stderr), (
        res_unknown.stdout + res_unknown.stderr)
    res_wrong_op = _run_engine(
        path_root, ["ack-admin-queue-failure", "--seq", "2", "--admin-op-id", "0" * 32])
    assert res_wrong_op.returncode != 0, res_wrong_op.stdout
    js_before = _inspect_json(path_root)
    assert _entries_by_seq(js_before)[2]["state"] == "blocked", "拒绝路径不得改动任何状态"

    # ---- ack(seq2) 成功：归档 + 移除条目与诊断（同一 sync 批次） ----
    res_ack = _run_engine(path_root, ["ack-admin-queue-failure", "--seq", "2", "--json"])
    assert res_ack.returncode == 0, (res_ack.returncode, res_ack.stdout, res_ack.stderr)
    js_ack = json.loads(res_ack.stdout.strip())
    assert js_ack["state"] == "acked", js_ack
    assert js_ack["seq"] == 2 and js_ack["idempotent"] is False, js_ack
    assert js_ack["ack_source"] == "offline_ack", js_ack
    assert js_ack["acked_by"], js_ack
    assert isinstance(js_ack["acked_at_ms"], int) and js_ack["acked_at_ms"] > 0, js_ack
    assert js_ack["first_acked_at_ms"] == js_ack["acked_at_ms"], js_ack
    n_first_acked = js_ack["acked_at_ms"]

    # 幂等：重复确认成功，且**不改首次确认时间**。
    res_ack_again = _run_engine(path_root, ["ack-admin-queue-failure", "--seq", "2", "--json"])
    assert res_ack_again.returncode == 0, (res_ack_again.returncode, res_ack_again.stdout,
                                           res_ack_again.stderr)
    js_ack_again = json.loads(res_ack_again.stdout.strip())
    assert js_ack_again["idempotent"] is True, js_ack_again
    assert js_ack_again["acked_at_ms"] == n_first_acked, js_ack_again
    assert js_ack_again["first_acked_at_ms"] == n_first_acked, js_ack_again

    # 处置后 inspect 显示"已确认"，且队首阻塞项消失。
    js_acked = _inspect_json(path_root)
    map_acked = _entries_by_seq(js_acked)
    assert map_acked[2]["state"] == "acked", map_acked[2]
    assert map_acked[2]["acked_at_ms"] == n_first_acked, map_acked[2]
    assert map_acked[2]["head_blocked"] is False, map_acked[2]
    assert js_acked["head_blocked_seq"] is None, js_acked.get("head_blocked_seq")
    assert map_acked[3]["state"] == "pending", map_acked[3]

    # ---- 重启：队列继续推进（seq3 建项目 B、seq4 签令牌），ready 回 200 ----
    str_tag2 = f"sp-aq-ack2-{os.getpid()}-{int(time.time())}"
    _unlink_logs(str_tag2)
    proc2, str_endpoint2 = _launch(path_root, str_tag2)
    try:
        tp_deadline = time.monotonic() + 30.0
        n_status = 0
        while time.monotonic() < tp_deadline:
            n_status = requests.get(f"{str_endpoint2}/health/ready", timeout=2).status_code
            if n_status == 200:
                break
            time.sleep(0.2)
        assert n_status == 200, f"处置后重启必须恢复 ready（实际 {n_status}）"
        res_token = requests.get(f"{str_endpoint2}/v1/packages",
                                 headers={"Authorization": f"Bearer {str_token_late}",
                                          "X-Project-ID": str_project_a}, timeout=5)
        assert res_token.status_code == 200, (
            f"确认处置后 seq4 的令牌命令必须生效（实际 {res_token.status_code}）")
    finally:
        sp_server.terminate(proc2)

    res_list = _run_engine(path_root, ["bootstrap-list-projects"])
    assert res_list.returncode == 0, res_list.stderr
    assert str_name_b in res_list.stdout, f"确认处置后 seq3 建项目命令必须生效：{res_list.stdout!r}"

    # 归档在重启后仍保留（处置记录不被消费器清掉），且队列已空。
    js_final = _inspect_json(path_root)
    map_final = _entries_by_seq(js_final)
    assert map_final[2]["state"] == "acked", map_final.get(2)
    assert all(item["state"] == "acked" for item in map_final.values()), map_final
    assert js_final["counts"]["pending"] == 0, js_final["counts"]

    # ---- sp-admin 封装：queue inspect 透传同一结构；queue ack-failure 幂等 ----
    res_sp_inspect = _run_sp_admin(path_root, ["queue", "inspect", "--json"])
    assert res_sp_inspect.returncode == 0, (res_sp_inspect.returncode, res_sp_inspect.stdout,
                                            res_sp_inspect.stderr)
    js_sp_inspect = json.loads(res_sp_inspect.stdout.strip())
    assert js_sp_inspect["entries"] == js_final["entries"], js_sp_inspect["entries"]
    res_sp_ack = _run_sp_admin(path_root, ["queue", "ack-failure", "--seq", "2", "--json"])
    assert res_sp_ack.returncode == 0, (res_sp_ack.returncode, res_sp_ack.stdout,
                                        res_sp_ack.stderr)
    js_sp_ack = json.loads(res_sp_ack.stdout.strip())
    assert js_sp_ack["idempotent"] is True and js_sp_ack["acked_at_ms"] == n_first_acked, js_sp_ack


def test_inspect_refuses_missing_root_without_creating_it(tmp_path):
    """只读诊断在数据目录缺失时"未完成"（退出码 1），绝不建库/写键。"""

    path_root = tmp_path / "aq-missing"
    res = _run_engine(path_root, ["inspect-admin-queue", "--json"])
    assert res.returncode == 1, (res.returncode, res.stdout, res.stderr)
    assert not path_root.exists(), "只读诊断不得创建数据目录"
    js = json.loads(res.stdout.strip())
    assert js["overall"]["exit_code"] == 1, js


def test_ack_reports_lock_and_missing_entry_exit_codes(tmp_path):
    """ack 在数据目录缺失时明确失败；失败的处置不得创建数据目录。"""

    path_root = tmp_path / "aq-ack-missing"
    res = _run_engine(path_root, ["ack-admin-queue-failure", "--seq", "1"])
    assert res.returncode != 0, (res.returncode, res.stdout, res.stderr)
    assert not path_root.exists(), "失败的处置不得创建数据目录"
