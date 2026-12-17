#!/usr/bin/env python3
"""CV45 全局 atomic-outbox 激活标记：真实本地进程冒烟（opt-in）。

本文件只验证冻结在 ``docs/contracts/lineage-v1.schema.json`` 与
``python/sp_client/lineage.py`` 里的 CV45 激活契约：

    POST /v1/admin/features/lineage
      Idempotency-Key: <非空>
      {"expected_revision": N, "enabled": <bool>, "atomic_outbox": true}

- 当且仅当**全部投票成员与 learner**都能理解 CV45 时，该请求把全局
  ``atomic_outbox`` 标记单调置为 true；``GET /v1/lineage/capability`` 回显该标记。
- 请求省略 ``atomic_outbox`` 或显式传 false **永不**清除已经置位的标记。
- 同一幂等键的完全重放先于 revision 检查；revision 不匹配或同键换内容按既有错误码拒绝。
- 存在只支持较低命令版本的真实成员时，激活不得成功（成员保留就绪，不允许用测试缝或
  伪造的低版本上报替代）；在已确认就绪的 Leader 上必须是精确
  ``503 / error.code == cluster_version_too_old``，不能用泛化 503 冒充混合版本证明。
- 该拒绝发生在任何标记落盘之前时，全局 revision 必须保持原值：把不兼容成员同数据根升级
  到 CV45 后，用**原始 expected_revision** 再次激活必须成功。若运行期尚不支持该后续激活，
  则以原生版本单测为主要证据，本脚本记 ``NOT_EXECUTED``，不臆造替代断言。
- 原生包 outbox 只以精确 TRACE（root=package id/version/digest）取回该包自己的
  ``platform_package`` 证据为准：证据必须含精确 record_id、``PACKAGE_MANIFEST``
  native_ref 与 source；外部 import 成功、capability seq 或保存过的报告都不算。
- lineage 关闭期间发布的独立包不得在重新启用后被回填；随后发布的包必须再次 drain，
  作为正向后续边界。重启同数据根后，先重放原激活幂等键并核对原响应体，再做新 CAS。

## 运行方式与退出码

本文件**不**被 pytest 自动收集，必须显式运行::

    SP_TEST_SERVER_BIN=/abs/path/storage-server \\
      python3 python/tests/cluster_lineage_outbox_smoke.py \\
      [--lower-cv-server-bin /abs/path/older-storage-server]

    # 或使用已验证的 venv / gRPC 库目录
    LD_LIBRARY_PATH=/home/user/opt/sp-grpc/lib \\
    SP_TEST_SERVER_BIN=/tmp/opencode/.../storage-server \\
      /tmp/opencode/p0-p4-venv/bin/python \\
      python/tests/cluster_lineage_outbox_smoke.py

退出码：

- ``0``：所有**可用**用例均真实执行并通过（含真实低 CV 投票成员与 learner 用例）。
- ``1``：至少一个已执行断言失败。
- ``2``：没有失败，但契约用例未执行（例如主二进制仍是 CV44、未提供真实低 CV 二进制、
  二进制未链接 gRPC、磁盘余量不足）。**不得**把 2 当成通过。

## 取证边界（不发明测试缝）

- 只用显式给出的真实二进制；缺失/无效时 ``NOT_EXECUTED``，绝不回退到仓库默认构建。
- 低 CV 成员只接受 ``--lower-cv-server-bin``（或 ``SP_LOWER_CV_SERVER_BIN``）指向的
  真实旧二进制。**不使用** failpoint、``SP_REPORT_COMMAND_VERSION`` 或任何伪造上报。
- 若没有真实低 CV 二进制，成员不兼容用例（voter 与 learner）记为 ``NOT_EXECUTED``，
  不计入通过。
- 主二进制没有 CV45 能力时，激活/重放/单调标记/重启保持用例全部 ``NOT_EXECUTED``；
  仍会用同一真实进程跑一遍“旧 CV 基线”，证明本脚本的集群、登录、后台管理请求与真实
  血缘导入夹具可执行，但该基线**不是** CV45 证据。
- learner 用例复用既有 add-learner 流程：三名 CV45 voter 停机入队，新增第 4 个真实低 CV
  进程以 ``RAFT_SEED_MODE=join-learner`` 加入。learner 本来就不会 ``/health/ready=200``，
  因此只断言其进程存活、Membership 上报低版本、且已被提交配置接纳为 learner；不得把
  learner 未就绪误当成“成员不在线”。
- 上述 learner 用例只有在主二进制已全部 CV45 时才执行；否则 learner/revision 保持用例
  均 ``NOT_EXECUTED``，revision 未变以原生版本单测为主要证据。快照安装 / 旧命令守卫不在
  本文件范围，不能据本文件推断其结论。

复用：

- ``cluster_membership_smoke.Cluster``：真实三节点目录、动态端口、子进程、离线
  ``enqueue_change``（add-learner 的既有入队入口）与只读 gRPC 探测。
- ``cluster_lineage_failover_smoke``：账号引导、登录契约与既有本地血缘导入夹具
  （真实 package/version/manifest/import/evidence 生产路径，不接外部设备）。
- ``test_cluster_membership_admin.py`` 的 add-learner 现场口径：停机入队、启动后由
  Leader 提交、`join-learner` 新节点以自身+现有 voter 的成员表加入。这里只复用同一流程
  约定，不导入该 pytest 模块（避免其导入期 skip/设置副作用）。
- ``cluster_lineage_snapshot_smoke`` 的历史报告/快照口径只作为背景，不复用为 CV45 证据。
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import shutil
import signal
import subprocess
import sys
import tempfile
import time
import traceback
from pathlib import Path

# 脚本直接运行时，tests 目录即 sys.path[0]（与其它 cluster_* 脚本一致）。
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

import cluster_membership_smoke as cm  # noqa: E402
import cluster_lineage_failover_smoke as fl  # noqa: E402

# CV45 是本次契约的固定复制边界；不要复用 kCurrentCommandVersion（会随二进制漂移）。
k_cv45 = 45
k_marker_key = "atomic_outbox"
k_legacy_uint_fields = ("registration_seq", "index_watermark")
k_lower_cv_exit_reason = "缺少真实低 CV 二进制（--lower-cv-server-bin）"
k_learner_node = "node-4"
# `select_project` 的确定性复核 op（`select_web_project_v2`）是 login/select 路径的
# 有意维护写；它的 cv=39 必须先应用到全部 voter/learner 才能录 same-term 基线。
k_project_select_command_version = 39
# 三/四节点真实集群 + 临时包/快照夹具的保守下限；低于它先报 NOT_EXECUTED。
k_min_free_bytes = 2 * 1024**3


class OutboxSmokeError(RuntimeError):
    """已执行断言失败；调用方统一打印现场并返回 1。"""


class NotExecutedError(RuntimeError):
    """现场前置条件不成立（例如提供的不是低 CV 二进制）；不得计为通过或产品失败。"""


class _Unset:
    """区分“未传字段”与“显式 false”。"""

    def __repr__(self) -> str:
        return "<unset>"


_UNSET = _Unset()


def _is_uint(value) -> bool:
    """合法非负整数：排除 bool（bool 是 int 子类）、负数、浮点和字符串。"""
    return isinstance(value, int) and not isinstance(value, bool) and value >= 0


def _err_code(js_body) -> str:
    if not isinstance(js_body, dict):
        return ""
    js_error = js_body.get("error")
    if not isinstance(js_error, dict):
        return ""
    str_code = js_error.get("code")
    return str_code if isinstance(str_code, str) else ""


def _short(value, n_limit=300) -> str:
    try:
        return json.dumps(value, ensure_ascii=False, sort_keys=True)[:n_limit]
    except (TypeError, ValueError):
        return repr(value)[:n_limit]


def _resolve_explicit_bin(str_value: str, str_label: str) -> Path | None:
    """只接受显式路径；缺失返回 None，显式但不可用抛 ValueError。"""
    str_value = (str_value or "").strip()
    if not str_value:
        return None
    path_bin = Path(str_value).expanduser()
    if not path_bin.is_file():
        raise ValueError(f"{str_label} 不是普通文件：{path_bin}")
    if not os.access(path_bin, os.X_OK):
        raise ValueError(f"{str_label} 没有可执行权限：{path_bin}")
    return path_bin.resolve()


def _has_grpc(path_bin: Path) -> bool:
    """保守检查节点 RPC 依赖；ldd 不可用时按“具备”处理，不阻止真实启动。"""
    try:
        res = subprocess.run(["ldd", str(path_bin)], capture_output=True, text=True,
                             timeout=30)
    except (OSError, subprocess.SubprocessError):
        return True
    return res.returncode != 0 or "libgrpc" in res.stdout


def _check_disk(path_root: Path) -> bool:
    """打印并检查现场磁盘余量；不足时由调用方返回 NOT_EXECUTED。"""
    try:
        usage = shutil.disk_usage(path_root)
    except OSError as exc:
        print(f"NOT_EXECUTED: 无法读取磁盘余量 {path_root}: {exc}", file=sys.stderr)
        return False
    print(f"磁盘可用: {usage.free / (1024 ** 3):.1f} GiB（下限 "
          f"{k_min_free_bytes / (1024 ** 3):.1f} GiB）")
    if usage.free < k_min_free_bytes:
        print(f"NOT_EXECUTED: 磁盘余量不足（{usage.free} < {k_min_free_bytes} 字节）",
              file=sys.stderr)
        return False
    return True


# ---------------------------------------------------------------------------
# 能力 / 版本 / 管理请求
# ---------------------------------------------------------------------------


def _validated_capability(str_node: str, n_status: int, js_body, b_require_marker: bool) -> dict:
    """校验 capability 的既有字段；CV45 用例额外要求 atomic_outbox 必须存在且为 bool。"""
    if n_status != 200:
        raise OutboxSmokeError(f"{str_node}: capability HTTP {n_status}: {_short(js_body)}")
    if not isinstance(js_body, dict):
        raise OutboxSmokeError(f"{str_node}: capability 不是 JSON 对象: {_short(js_body)}")
    if not isinstance(js_body.get("enabled"), bool):
        raise OutboxSmokeError(
            f"{str_node}: capability.enabled 必须是 bool，实际 {js_body.get('enabled')!r}")
    for str_field in k_legacy_uint_fields:
        if not _is_uint(js_body.get(str_field)):
            raise OutboxSmokeError(
                f"{str_node}: capability.{str_field} 必须是非负整数，实际 "
                f"{js_body.get(str_field)!r}")
    js_out = {
        "enabled": js_body["enabled"],
        "registration_seq": int(js_body["registration_seq"]),
        "index_watermark": int(js_body["index_watermark"]),
        "marker": None,
    }
    if k_marker_key in js_body:
        if not isinstance(js_body[k_marker_key], bool):
            raise OutboxSmokeError(
                f"{str_node}: capability.{k_marker_key} 必须是 bool，实际 "
                f"{js_body[k_marker_key]!r}")
        js_out["marker"] = js_body[k_marker_key]
    elif b_require_marker:
        raise OutboxSmokeError(
            f"{str_node}: CV45 capability 缺少 {k_marker_key}（不能把“未暴露”当成 false）")
    return js_out


def _capability(cluster, str_node: str, map_headers: dict) -> tuple[int, object]:
    return cm.http_request(
        "GET", cluster.http_url(str_node, "/v1/lineage/capability"),
        map_headers=map_headers, timeout=15)


def _validated_capabilities(cluster, v_nodes, map_headers,
                            b_require_marker: bool) -> dict:
    map_out = {}
    for str_node in v_nodes:
        n_status, js_body = _capability(cluster, str_node, map_headers)
        map_out[str_node] = _validated_capability(str_node, n_status, js_body,
                                                  b_require_marker)
    return map_out


def _wait_capabilities(cluster, v_nodes, map_headers, b_require_marker: bool,
                       opt_enabled=None, opt_marker=None, n_timeout=90.0,
                       n_poll=0.3) -> dict:
    """轮询到全部节点能力字段合法且满足期望；超时抛错并携带最后一次读数。"""
    tp_deadline = time.monotonic() + float(n_timeout)
    js_last = None
    str_why = "未发起轮询"
    while time.monotonic() < tp_deadline:
        try:
            map_caps = _validated_capabilities(cluster, v_nodes, map_headers,
                                               b_require_marker)
        except OutboxSmokeError as exc:
            str_why = str(exc)
            time.sleep(n_poll)
            continue
        js_last = map_caps
        v_problems = []
        for str_node, js_cap in map_caps.items():
            if opt_enabled is not None and js_cap["enabled"] != opt_enabled:
                v_problems.append(f"{str_node}.enabled={js_cap['enabled']} != {opt_enabled}")
            if opt_marker is not None and js_cap["marker"] is not opt_marker:
                v_problems.append(f"{str_node}.{k_marker_key}={js_cap['marker']} != {opt_marker}")
        if not v_problems:
            return map_caps
        str_why = "；".join(v_problems)
        time.sleep(n_poll)
    raise OutboxSmokeError(
        f"{n_timeout:g}s 内能力未达到期望（{str_why}）；最后一次读数={_short(js_last)}")


def _command_version(cluster, str_node: str) -> int:
    """从 ControlService.Membership 读节点自报的最高命令版本；失败即抛错。"""
    js_membership = cluster.probe_membership(str_node)
    if not isinstance(js_membership, dict):
        raise OutboxSmokeError(f"{str_node}: Membership 探测失败，无法确认命令版本")
    n_version = js_membership.get("command_version")
    if not _is_uint(n_version):
        raise OutboxSmokeError(
            f"{str_node}: Membership.command_version 不是非负整数：{n_version!r}")
    return int(n_version)


def _command_versions(cluster, v_nodes) -> dict:
    return {str_node: _command_version(cluster, str_node) for str_node in v_nodes}


def _login_and_select(cluster, str_node: str) -> dict:
    """登录并显式选择项目。

    当前认证契约里 `client=program` 登录的 `current_project_id` 可能为 null；
    lineage 路由按会话当前项目收窄，若不显式选择，capability 会 404。这里走生产入口
    `POST /v1/auth/project`，不伪造 Cookie / 头。
    """
    n_status, js_login = cm.http_request(
        "POST", cluster.http_url(str_node, "/v1/auth/login"),
        {"username": fl.k_username, "password": fl.k_password, "client": "program"},
        timeout=15)
    if n_status != 200 or not isinstance(js_login, dict) or not js_login.get("session_token"):
        raise OutboxSmokeError(f"登录失败 {n_status}: {_short(js_login)}")
    map_headers = {"Authorization": "Bearer " + js_login["session_token"]}
    if js_login.get("current_project_id") != cm.k_project:
        n_status, js_project = cm.http_request(
            "POST", cluster.http_url(str_node, "/v1/auth/project"),
            {"project_id": cm.k_project}, map_headers, timeout=15)
        if (n_status != 200 or not isinstance(js_project, dict) or
                js_project.get("current_project_id") != cm.k_project):
            raise OutboxSmokeError(
                f"选择项目失败 {n_status}: {_short(js_project)}")
    return {**map_headers, "X-Project-ID": cm.k_project}


def _feature_request_body(n_expected: int, b_enabled: bool, atomic=_UNSET) -> dict:
    js_body = {"expected_revision": int(n_expected), "enabled": bool(b_enabled)}
    if atomic is not _UNSET:
        if not isinstance(atomic, bool):
            raise ValueError(f"atomic_outbox 必须是 bool，实际 {atomic!r}")
        js_body[k_marker_key] = atomic
    return js_body


def _feature_write(cluster, str_node: str, map_headers: dict, n_expected: int,
                   b_enabled: bool, str_idem_key: str, atomic=_UNSET):
    js_body = _feature_request_body(n_expected, b_enabled, atomic)
    n_status, js_res = cm.http_request(
        "POST", cluster.http_url(str_node, "/v1/admin/features/lineage"), js_body,
        {**map_headers, "Idempotency-Key": str_idem_key}, timeout=30)
    return n_status, js_res, js_body


def _expect_write_ok(n_status: int, js_res, n_expected: int, b_enabled: bool,
                     str_label: str) -> int:
    if n_status != 200:
        raise OutboxSmokeError(
            f"{str_label}: 期望 200，实际 {n_status} {_short(js_res)}")
    if not isinstance(js_res, dict):
        raise OutboxSmokeError(f"{str_label}: 响应不是对象: {_short(js_res)}")
    if js_res.get("enabled") is not b_enabled:
        raise OutboxSmokeError(
            f"{str_label}: 响应 enabled={js_res.get('enabled')!r} != {b_enabled}")
    if not _is_uint(js_res.get("revision")):
        raise OutboxSmokeError(
            f"{str_label}: 响应 revision 不是非负整数: {js_res.get('revision')!r}")
    n_revision = int(js_res["revision"])
    if n_revision != n_expected + 1:
        raise OutboxSmokeError(
            f"{str_label}: revision={n_revision}，期望 {n_expected + 1}")
    return n_revision


def _expect_write_error(n_status: int, js_res, n_want_status: int, str_want_code: str,
                        str_label: str) -> str:
    str_code = _err_code(js_res)
    if n_status != n_want_status or str_code != str_want_code:
        raise OutboxSmokeError(
            f"{str_label}: 期望 {n_want_status}/{str_want_code}，实际 "
            f"{n_status}/{str_code or '<no-code>'} {_short(js_res)}")
    return str_code


# ---------------------------------------------------------------------------
# 集群引导 / 低 CV 成员
# ---------------------------------------------------------------------------


class MixedCluster(cm.Cluster):
    """按节点覆盖二进制；只用于“一个真实旧版本成员”的现场。

    ``cm.Cluster.start`` 的其余行为（首次播种、日志偏移、端口、环境）逐行保持一致；
    共享 helper 不被修改，避免影响其它三节点用例。
    """

    def __init__(self, path_root, path_bin, map_node_bin):
        super().__init__(path_root, path_bin)
        self.m_map_node_bin = {str_node: Path(path_bin_node)
                               for str_node, path_bin_node in map_node_bin.items()}
        # 额外成员的 RPC 端点（如第 4 个 learner）：既有 voter 的 CLUSTER_NODES 不变，
        # 但端点表必须能让 Leader 直连复制目标。
        self.m_map_extra_rpc = {}

    def _endpoints(self) -> str:
        str_base = super()._endpoints()
        for str_node, n_port in self.m_map_extra_rpc.items():
            str_base += f",{str_node}=127.0.0.1:{int(n_port)}"
        return str_base

    def start(self, str_node: str) -> None:
        if str_node in self.m_map_proc:
            return
        path_bin = self.m_map_node_bin.get(str_node, self.m_path_bin)
        path_log = self.m_path_root / f"{str_node}.log"
        self.m_map_log_size[str_node] = path_log.stat().st_size if path_log.exists() else 0
        env = cm._child_env({
            "STORAGE_ROOT": str(self.m_map_root[str_node]),
            "AUTH_LEGACY_TOKEN_MODE": "shadow",
            "NODE_ID": str_node,
            "CLUSTER_ID": cm.k_cluster_id,
            "CLUSTER_NODES": ",".join(cm.k_nodes),
            "CLUSTER_NODE_ENDPOINTS": self._endpoints(),
            "NODE_RPC_ADDRESS": "127.0.0.1",
            "NODE_RPC_PORT": str(self.m_map_rpc[str_node]),
            "LISTEN_ADDRESS": "127.0.0.1",
            "PORT": str(self.m_map_http[str_node]),
            "LOG_PATH": str(path_log),
            "EXPIRE_SWEEP_SECONDS": "2",
            "METRICS_REFRESH_SECONDS": "1",
            "GC_GRACE_SECONDS": "2",
        })
        env.update(self.m_map_extra)
        if str_node not in self.m_set_seeded:
            env["RAFT_SEED_MODE"] = "bootstrap"
            self.m_set_seeded.add(str_node)
        h_out = open(self.m_path_root / f"{str_node}.out", "w")
        self.m_map_out[str_node] = h_out
        self.m_map_proc[str_node] = subprocess.Popen(
            [str(path_bin)], env=env, stdout=h_out, stderr=subprocess.STDOUT)


def _bootstrap_and_start(cluster) -> None:
    cluster.bootstrap_all()
    # 账号/授权只需入队一次，由 Raft 复制；bootstrap 命令始终用现场主二进制。
    fl._bootstrap_user(cluster)
    cluster.start_all()


def _membership_roles_at(cluster, str_node: str):
    """读 MembershipResponse 的已提交 voters/learners（cm 的解析器不填 learners）。

    ``cluster_membership_smoke.pb_membership_nodes`` 只解析 leader/self version/nodes
    与 voter 节点；protobuf 的 learners 是字段 11。这里在同一响应上补解析，避免把
    “没有 learners 字段”误判成“没有 learner”。
    """
    by_res = cluster._unary(str_node, "/sp.rpc.ControlService/Membership",
                            cm.pb_membership(str_node))
    if by_res is None:
        return None
    js_out = cm.pb_membership_nodes(by_res)
    v_learners = []
    for n_field, n_wire, value in cm.pb_parse(by_res):
        if n_wire == 2 and n_field == 11:
            v_learners.append(value.decode())
    if not v_learners:
        # 旧响应可能没有显式 learners 字段；用 nodes 里的非 voter 成员兜底。
        v_learners = [js_node.get("node_id", "") for js_node in js_out.get("nodes", [])
                      if not js_node.get("voter") and js_node.get("node_id")]
    js_out["learners"] = sorted(v_learners)
    return js_out


def _metrics_at(n_http_port: int) -> dict:
    """读取指定 HTTP 端口的 /metrics（learner 不在 cm.Cluster 的端口表里）。"""
    try:
        n_status, by_text = cm.http_request(
            "GET", f"http://127.0.0.1:{int(n_http_port)}/metrics", timeout=5,
            b_binary=True)
    except Exception:  # noqa: BLE001 - 启动竞态按“暂无样本”处理
        return {}
    if n_status != 200:
        return {}
    map_out = {}
    for str_line in bytes(by_text).decode(errors="replace").splitlines():
        if not str_line or str_line.startswith("#"):
            continue
        v_parts = str_line.split()
        if len(v_parts) < 2:
            continue
        try:
            map_out[v_parts[0]] = float(v_parts[1])
        except ValueError:
            continue
    return map_out


def _raft_appended_entries(cluster, str_node: str):
    """按同名无标签/带标签样本求和 propose append 计数器；缺失返回 None。"""
    str_name = "sp_raft_propose_appended_entries_total"
    n_total = 0
    b_found = False
    for str_key, d_value in cluster.metrics(str_node).items():
        if str_key == str_name or str_key.startswith(str_name + "{"):
            n_total += int(d_value)
            b_found = True
    return n_total if b_found else None


def _wait_raft_appended_quiet(cluster, str_node: str, n_timeout=6.0):
    """等 append 计数连续稳定；指标缺失或窗口内未稳定返回 None。"""
    tp_deadline = time.monotonic() + float(n_timeout)
    n_last = None
    n_quiet = 0
    while time.monotonic() < tp_deadline:
        n_current = _raft_appended_entries(cluster, str_node)
        if n_current is None:
            return None
        if n_current == n_last:
            n_quiet += 1
            if n_quiet >= 3:
                return n_current
        else:
            n_quiet = 0
        n_last = n_current
        time.sleep(0.2)
    return None


def _capture_append_quiet(cluster, str_node: str):
    """返回 (append 计数或 None, term, Leader 节点)。"""
    return (_wait_raft_appended_quiet(cluster, str_node),
            cluster.metric(str_node, "sp_raft_term"))


def _settle_intentional_watermark(cluster, v_nodes, opt_learner=None,
                                  n_floor=k_project_select_command_version,
                                  n_timeout=30.0, n_stable=3) -> int:
    """等 login/select 的有意维护写应用到全部 voter（及可选 learner）并稳定。

    `select_web_project_v2` 是 cv39；若只等 append quiet 而在它应用前录基线，follower 的
    `sp_commands_max_version` 会在观察窗内从 2 跳到 39，看起来像拒绝请求追加了命令。
    这里同时要求：所有节点 max_command_version 一致且 >= floor；voter 的 applied_index
    已追上 commit_index；连续 n_stable 次快照不变。指标缺失/超时按 NOT_EXECUTED 处理。
    """
    tp_deadline = time.monotonic() + float(n_timeout)
    tuple_last = None
    n_quiet = 0
    str_last = "未采样"
    while time.monotonic() < tp_deadline:
        map_ver = {str_node: cluster.metric(str_node, "sp_commands_max_version")
                   for str_node in v_nodes}
        map_app = {str_node: cluster.metric(str_node, "sp_raft_applied_index")
                   for str_node in v_nodes}
        map_commit = {str_node: cluster.metric(str_node, "sp_raft_commit_index")
                      for str_node in v_nodes}
        if opt_learner is not None:
            map_metrics = opt_learner.metrics()
            map_ver[k_learner_node] = map_metrics.get("sp_commands_max_version")
        if any(value is None for value in map_ver.values()):
            tuple_last = None
            n_quiet = 0
            str_last = f"版本指标缺失: {map_ver}"
            time.sleep(0.3)
            continue
        map_ver_int = {str_node: int(value) for str_node, value in map_ver.items()}
        b_metrics = all(map_app[str_node] is not None and
                        map_commit[str_node] is not None for str_node in v_nodes)
        if not b_metrics:
            tuple_last = None
            n_quiet = 0
            str_last = f"applied/commit 指标缺失: applied={map_app} commit={map_commit}"
            time.sleep(0.3)
            continue
        map_app_int = {str_node: int(map_app[str_node]) for str_node in v_nodes}
        map_commit_int = {str_node: int(map_commit[str_node]) for str_node in v_nodes}
        b_applied = all(map_app_int[str_node] >= map_commit_int[str_node]
                        for str_node in v_nodes)
        b_floor = all(value >= int(n_floor) for value in map_ver_int.values())
        b_same = len(set(map_ver_int.values())) == 1
        snapshot = (tuple(sorted(map_ver_int.items())),
                    tuple(sorted(map_app_int.items())),
                    tuple(sorted(map_commit_int.items())))
        if b_floor and b_same and b_applied:
            if snapshot == tuple_last:
                n_quiet += 1
                if n_quiet >= n_stable:
                    return int(next(iter(map_ver_int.values())))
            else:
                n_quiet = 0
            tuple_last = snapshot
        else:
            n_quiet = 0
            tuple_last = None
        str_last = (f"versions={map_ver_int} applied={map_app_int} "
                    f"commit={map_commit_int}")
        time.sleep(0.3)
    raise NotExecutedError(
        f"{n_timeout:g}s 内未 settle 到 max_command_version>={n_floor} 且 applied==commit："
        f"{str_last}")


def _assert_append_quiet(cluster, str_node: str, n_before, n_term_before,
                         str_label: str, b_require_metric: bool = True) -> bool:
    """同一 Leader/term 内 rejected mixed 请求不得增加 append 条目。

    正式场景默认 ``b_require_metric=True``：缺少 append 计数或 term 采样时按
    ``NOT_EXECUTED`` 处理，不能把“无法观测”当通过。``b_require_metric=False`` 仅供
    隔离诊断保留旧降级文本。
    """
    n_after = _raft_appended_entries(cluster, str_node)
    n_term_after = cluster.metric(str_node, "sp_raft_term")
    if (n_before is None or n_after is None or
            n_term_before is None or n_term_after is None):
        str_why = (f"before={n_before!r} after={n_after!r} "
                   f"term_before={n_term_before!r} term_after={n_term_after!r}")
        if b_require_metric:
            raise NotExecutedError(
                f"{str_label}: 未取得 same-term quiet append 证据"
                f"（append/term 指标缺失或计数未稳定；{str_why}）")
        print(f"NOTE: {str_label}: append/term 指标不可用，仅作隔离诊断："
              f"只保留“无应用版本水位前进”证据（{str_why}）")
        return False
    if n_term_after != n_term_before:
        raise OutboxSmokeError(
            f"{str_label}: Leader term 变化 {n_term_before} -> {n_term_after}，"
            "无法归因 append 计数")
    if n_after != n_before:
        raise OutboxSmokeError(
            f"{str_label}: 静默混合版本拒绝仍追加了 Raft 条目 "
            f"({n_before} -> {n_after})")
    return True


class _LearnerProcess:
    """第 4 个真实进程：以 ``RAFT_SEED_MODE=join-learner`` 加入现有三 voter 集群。

    只复用 ``cm.Cluster`` 的 voter 端口/根目录与 ``cluster_membership_smoke`` 的 gRPC
    protobuf 小工具；learner 自己的端口、根目录、日志和进程在本类内管理。
    """

    def __init__(self, cluster, path_bin):
        self.m_cluster = cluster
        self.m_path_bin = Path(path_bin)
        self.m_path_root = cluster.m_path_root / k_learner_node
        self.m_path_log = cluster.m_path_root / f"{k_learner_node}.log"
        self.m_n_rpc = cm.free_port()
        self.m_n_http = cm.free_port()
        self.m_proc = None
        self.m_h_out = None
        self.m_rpc_client = None

    def _endpoints(self) -> str:
        v_parts = [f"{n}=127.0.0.1:{self.m_cluster.m_map_rpc[n]}" for n in cm.k_nodes]
        v_parts.append(f"{k_learner_node}=127.0.0.1:{self.m_n_rpc}")
        return ",".join(v_parts)

    def start(self, opt_seed_mode="join-learner", opt_path_bin=None) -> None:
        if self.m_proc is not None and self.m_proc.poll() is None:
            return
        if opt_path_bin is not None:
            self.m_path_bin = Path(opt_path_bin)
        self.m_path_root.mkdir(parents=True, exist_ok=True)
        env = cm._child_env({
            "STORAGE_ROOT": str(self.m_path_root),
            "AUTH_LEGACY_TOKEN_MODE": "shadow",
            "NODE_ID": k_learner_node,
            "CLUSTER_ID": cm.k_cluster_id,
            "CLUSTER_NODES": ",".join([*cm.k_nodes, k_learner_node]),
            "CLUSTER_NODE_ENDPOINTS": self._endpoints(),
            "NODE_RPC_ADDRESS": "127.0.0.1",
            "NODE_RPC_PORT": str(self.m_n_rpc),
            "LISTEN_ADDRESS": "127.0.0.1",
            "PORT": str(self.m_n_http),
            "LOG_PATH": str(self.m_path_log),
            "EXPIRE_SWEEP_SECONDS": "2",
            "METRICS_REFRESH_SECONDS": "1",
            "GC_GRACE_SECONDS": "2",
        })
        if opt_seed_mode is not None:
            # 空库首次加入才用 join-learner；同数据根升级重启不设置播种提示。
            env["RAFT_SEED_MODE"] = str(opt_seed_mode)
        self.m_h_out = open(self.m_path_log, "a")
        self.m_proc = subprocess.Popen(
            [str(self.m_path_bin)], env=env, stdout=self.m_h_out,
            stderr=subprocess.STDOUT)

    def alive(self) -> bool:
        return self.m_proc is not None and self.m_proc.poll() is None

    def stop(self) -> None:
        proc = self.m_proc
        self.m_proc = None
        self._drop_client()
        if proc is not None and proc.poll() is None:
            proc.send_signal(signal.SIGTERM)
            try:
                proc.wait(timeout=15)
            except subprocess.TimeoutExpired:
                proc.kill()
                try:
                    proc.wait(timeout=10)
                except subprocess.TimeoutExpired:
                    pass
        if self.m_h_out is not None:
            try:
                self.m_h_out.close()
            except OSError:
                pass
            self.m_h_out = None

    def ready(self):
        try:
            return cm.http_request(
                "GET", f"http://127.0.0.1:{self.m_n_http}/health/ready", timeout=3)
        except Exception:  # noqa: BLE001 - 探测失败按未就绪
            return 0, {}

    def wait_live(self, n_timeout=120.0) -> bool:
        tp_deadline = time.monotonic() + float(n_timeout)
        while time.monotonic() < tp_deadline:
            if not self.alive():
                return False
            try:
                n_status, _ = cm.http_request(
                    "GET", f"http://127.0.0.1:{self.m_n_http}/health/live", timeout=3)
                if n_status == 200:
                    return True
            except Exception:  # noqa: BLE001 - 连接竞态
                pass
            time.sleep(0.2)
        return False

    def metrics(self) -> dict:
        return _metrics_at(self.m_n_http)

    def _drop_client(self) -> None:
        client = self.m_rpc_client
        self.m_rpc_client = None
        if client is not None:
            try:
                client.close()
            except OSError:
                pass

    def probe_membership(self):
        if self.m_rpc_client is None:
            self.m_rpc_client = cm.GrpcH2C("127.0.0.1", self.m_n_rpc)
        try:
            by_res = self.m_rpc_client.unary(
                "/sp.rpc.ControlService/Membership", cm.pb_membership(k_learner_node))
        except (OSError, ConnectionError, ValueError):
            self._drop_client()
            return None
        if by_res is None:
            return None
        return cm.pb_membership_nodes(by_res)


def _wait_membership_roles(cluster, str_node: str, v_voters, v_learners,
                           n_timeout=120.0) -> dict:
    """轮询已提交成员集合；返回最后一份 Membership 视图。"""
    v_want_voters = sorted(v_voters)
    v_want_learners = sorted(v_learners)
    tp_deadline = time.monotonic() + float(n_timeout)
    js_last = None
    while time.monotonic() < tp_deadline:
        js_last = _membership_roles_at(cluster, str_node)
        if isinstance(js_last, dict):
            if (sorted(js_last.get("voters") or []) == v_want_voters and
                    sorted(js_last.get("learners") or []) == v_want_learners):
                return js_last
        time.sleep(0.3)
    raise OutboxSmokeError(
        f"{n_timeout:g}s 内 {str_node} 的成员集合未到 voters={v_want_voters} "
        f"learners={v_want_learners}；最后={_short(js_last)}")


def _wait_learner_admitted(cluster, learner: _LearnerProcess, str_leader: str,
                           n_timeout=180.0, b_below_cv45: bool = True) -> dict:
    """等 learner 被已提交配置接纳、进程存活、Membership 上报期望版本且已施加日志。"""
    tp_deadline = time.monotonic() + float(n_timeout)
    js_last = {}
    while time.monotonic() < tp_deadline:
        if not learner.alive():
            raise OutboxSmokeError("低 CV learner 进程提前退出，无法建立在线成员现场")
        js_voter = _membership_roles_at(cluster, str_leader)
        js_learner = learner.probe_membership()
        map_metrics = learner.metrics()
        js_last = {"voter": js_voter, "learner": js_learner,
                   "max_version": map_metrics.get("sp_commands_max_version")}
        b_version_ok = False
        if isinstance(js_learner, dict) and _is_uint(js_learner.get("command_version")):
            n_learner_version = int(js_learner["command_version"])
            b_version_ok = (n_learner_version < k_cv45 if b_below_cv45
                            else n_learner_version >= k_cv45)
        if (isinstance(js_voter, dict) and
                sorted(js_voter.get("learners") or []) == [k_learner_node] and
                sorted(js_voter.get("voters") or []) == sorted(cm.k_nodes) and
                b_version_ok and
                map_metrics.get("sp_commands_max_version", 0) > 0):
            return js_learner
        time.sleep(0.3)
    raise OutboxSmokeError(
        f"{n_timeout:g}s 内未确认低 CV learner 已被接纳并上报：{_short(js_last)}")


def _require_ready_leader(cluster, str_label: str, opt_forbidden: str | None = None) -> str:
    """确认当前 Leader 已选出且 /health/ready=200；不满足时按现场未建立处理。"""
    str_leader = cluster.wait_leader(cm.k_nodes, 60)
    if not str_leader:
        raise NotExecutedError(f"{str_label}: 集群未选出 Leader")
    if opt_forbidden is not None and str_leader == opt_forbidden:
        raise NotExecutedError(
            f"{str_label}: Leader 是 {opt_forbidden}，不能作为混合版本门控的确认 Leader")
    n_status, js_ready = cluster.ready(str_leader)
    if n_status != 200:
        raise NotExecutedError(
            f"{str_label}: Leader {str_leader} 未持有就绪：{n_status} {_short(js_ready)}")
    return str_leader


def _wait_leader_not(cluster, str_forbidden: str, n_timeout=120.0) -> str:
    """确保 Leader 不是 ``str_forbidden``；必要时停/启该成员并等待重新选主。

    低 CV 成员必须保持在线且就绪，因此这里只在它意外当选时做一次有界重启；重启沿用
    已持久化的数据根，不重新播种。无法建立新 Leader 时抛出，不掩盖为通过。
    """
    str_leader = cluster.wait_leader(cm.k_nodes, n_timeout)
    if not str_leader:
        raise OutboxSmokeError("集群未选出 Leader")
    if str_leader != str_forbidden:
        return str_leader
    v_rest = [str_node for str_node in cm.k_nodes if str_node != str_forbidden]
    cluster.stop(str_forbidden)
    if not cluster.wait_ready(v_rest, n_timeout):
        raise OutboxSmokeError(f"临时停掉 {str_forbidden} 后其余节点未就绪")
    str_new = cluster.wait_leader(v_rest, n_timeout)
    if not str_new:
        raise OutboxSmokeError(f"临时停掉 {str_forbidden} 后未选出新 Leader")
    cluster.start(str_forbidden)
    if not cluster.wait_ready([str_forbidden], n_timeout):
        raise OutboxSmokeError(f"低 CV 成员 {str_forbidden} 重启后未就绪")
    str_final = cluster.wait_leader(cm.k_nodes, n_timeout)
    if not str_final or str_final == str_forbidden:
        raise OutboxSmokeError(
            f"低 CV 成员 {str_forbidden} 重启后仍被报为 Leader（{str_final!r}）")
    return str_final


def _membership_snapshot(cluster, str_node: str) -> dict:
    js_membership = cluster.probe_membership(str_node)
    if not isinstance(js_membership, dict):
        raise OutboxSmokeError(f"{str_node}: Membership 探测失败")
    return js_membership


# ---------------------------------------------------------------------------
# 旧 CV 基线（证明脚本与真实生产路径可运行；不是 CV45 证据）
# ---------------------------------------------------------------------------


def _run_legacy_baseline(cluster, map_headers, str_leader: str, check) -> None:
    map_caps = _wait_capabilities(cluster, cm.k_nodes, map_headers,
                                  b_require_marker=False, opt_enabled=False,
                                  n_timeout=30)
    if any(js_cap["marker"] is True for js_cap in map_caps.values()):
        raise OutboxSmokeError("旧 CV 基线启动时 atomic_outbox 已为 true，现场不干净")
    check(True, "BASELINE 三节点能力合法（旧 CV 语义：enabled=false，无/未置位标记）")

    n_status, js_res, _ = _feature_write(
        cluster, str_leader, map_headers, 0, True, "outbox-baseline-enable")
    n_revision = _expect_write_ok(n_status, js_res, 0, True, "BASELINE 旧 CV 启用")
    check(True, f"BASELINE 旧 CV 管理入口启用血缘成功（revision={n_revision}）")

    n_status, js_replay, _ = _feature_write(
        cluster, str_leader, map_headers, 0, True, "outbox-baseline-enable")
    if n_status != 200 or js_replay != js_res:
        raise OutboxSmokeError(
            f"BASELINE 同键完全重放未回放原响应：{n_status} {_short(js_replay)} != "
            f"{_short(js_res)}")
    check(True, "BASELINE 同幂等键完全重放返回同一响应（旧 CV 既有行为）")

    n_status, js_conflict, _ = _feature_write(
        cluster, str_leader, map_headers, 0, False, "outbox-baseline-enable")
    _expect_write_error(n_status, js_conflict, 409, "idempotency_conflict",
                        "BASELINE 同键不同内容")
    check(True, "BASELINE 同幂等键不同内容被 409 idempotency_conflict 拒绝")

    n_status, js_stale, _ = _feature_write(
        cluster, str_leader, map_headers, 0, True, "outbox-baseline-stale")
    _expect_write_error(n_status, js_stale, 409, "lineage_revision_conflict",
                        "BASELINE 过期 revision")
    check(True, "BASELINE 过期 expected_revision 被 409 lineage_revision_conflict 拒绝")

    js_task, v_items = fl._seed_lineage(cluster, map_headers, "baseline", str_leader)
    if not v_items:
        raise OutboxSmokeError("BASELINE 导入 items 为空")
    _wait_seq_floor(cluster, map_headers, cm.k_nodes, 1, n_timeout=60)
    map_caps = _wait_capabilities(cluster, cm.k_nodes, map_headers,
                                  b_require_marker=False, opt_enabled=True,
                                  n_timeout=30)
    if any(js_cap["marker"] is True for js_cap in map_caps.values()):
        raise OutboxSmokeError("BASELINE 旧 CV 导入后 atomic_outbox 不应为 true")
    check(True, f"BASELINE 真实本地血缘导入 {js_task['import_id']} SUCCEEDED，"
                f"items={len(v_items)}，三节点水位已前进")


def _wait_seq_floor(cluster, map_headers, v_nodes, n_floor: int, n_timeout=60.0) -> dict:
    tp_deadline = time.monotonic() + float(n_timeout)
    str_why = "未发起轮询"
    while time.monotonic() < tp_deadline:
        try:
            map_caps = _validated_capabilities(cluster, v_nodes, map_headers,
                                               b_require_marker=False)
        except OutboxSmokeError as exc:
            str_why = str(exc)
            time.sleep(0.3)
            continue
        v_low = [f"{str_node}={js_cap['registration_seq']}"
                 for str_node, js_cap in map_caps.items()
                 if js_cap["registration_seq"] < n_floor]
        if not v_low:
            return map_caps
        str_why = f"registration_seq 未达到 {n_floor}: {', '.join(v_low)}"
        time.sleep(0.3)
    raise OutboxSmokeError(f"{n_timeout:g}s 内三节点水位未到 {n_floor}: {str_why}")


# ---------------------------------------------------------------------------
# CV45 契约用例（仅在全部节点都确认 CV45 且 capability 暴露标记时执行）
# ---------------------------------------------------------------------------


def _publish_native_package(cluster, map_headers, str_tag: str, str_node: str) -> dict:
    """发布一个独立的本地原生包（不经 import），供 outbox 事实取证。

    使用 online-feedback 标签把唯一 raw HDF5 绑定到 episode，使
    ``platform_package`` 事实带一条 ``stored_as`` 边；这样 TRACE(package) 能拿到该事实
    自己的 evidence_id，而不是靠全局 seq 或导入任务猜测。
    """
    from sp_client.client import StorageClient
    from sp_client.manifest import build_manifest

    path_tmp = cluster.m_path_root / f"native-package-{str_tag}"
    path_tmp.mkdir(parents=True, exist_ok=True)
    by_raw = (f"native-package-{str_tag}-raw\n").encode() * 4
    path_raw = path_tmp / f"episode-{str_tag}.hdf5"
    path_raw.write_bytes(by_raw)
    str_raw_sha = hashlib.sha256(by_raw).hexdigest()
    str_episode = f"native-pkg/{str_tag}/episode-001"
    str_token = map_headers["Authorization"].split(" ", 1)[1]
    with StorageClient(
            f"http://127.0.0.1:{cluster.m_map_http[str_node]}", str_token,
            str_project=cm.k_project, path_state_dir=str(path_tmp / "client-state")) as client:
        client.select_project(cm.k_project)
        blob = client.upload_file(path_raw)
        if blob.str_sha256 != str_raw_sha:
            raise OutboxSmokeError(
                f"{str_tag}: 上传 Blob 摘要 {blob.str_sha256} != 本地 {str_raw_sha}")
        pkg = client.create_package()
        ver = client.create_version(pkg.str_package_id, 0,
                                    opt_note=f"native outbox {str_tag}")
        js_manifest = build_manifest(
            [{"path": path_raw.name, "role": "raw", "blob_id": blob.str_blob_id}],
            opt_device="robot-native", opt_task="outbox",
            opt_tags={"online_feedback_episode_id": str_episode,
                      "online_feedback_raw_sha256": blob.str_sha256})
        res = client.set_manifest(pkg.str_package_id, ver.n_version, js_manifest)
        pub = client.publish_version(pkg.str_package_id, ver.n_version,
                                     res.str_manifest_digest)
        if pub.str_state != "PUBLISHED":
            raise OutboxSmokeError(
                f"{str_tag}: 发布状态 {pub.str_state!r} != PUBLISHED")
        ver_pub = client.get_version(pkg.str_package_id, ver.n_version)
        if ver_pub.str_state != "PUBLISHED":
            raise OutboxSmokeError(
                f"{str_tag}: 固定版本回读状态 {ver_pub.str_state!r} != PUBLISHED")
    return {"package_id": pkg.str_package_id, "version": ver.n_version,
            "manifest_digest": res.str_manifest_digest, "episode_id": str_episode,
            "raw_sha256": str_raw_sha, "tag": str_tag}


def _package_root(js_pkg: dict) -> dict:
    return {"kind": "package", "id": js_pkg["package_id"],
            "version": js_pkg["version"], "digest": js_pkg["manifest_digest"]}


def _assert_native_package_fact(cluster, map_headers, js_pkg: dict, str_node: str,
                                str_label: str) -> dict:
    """TRACE 精确包版本，必须取回该包自己的 platform_package 原生事实/证据。"""
    js_root = _package_root(js_pkg)
    js_report = fl._create_trace_report(cluster, map_headers, js_root, str_node)
    if js_report.get("root") != js_root:
        raise OutboxSmokeError(
            f"{str_label}: TRACE 返回 root 与请求精确包版本不等："
            f"{_short(js_report.get('root'))} != {_short(js_root)}")
    js_counts = js_report.get("counts")
    if (not isinstance(js_counts, dict) or js_report.get("truncated") is not False or
            not _is_uint(js_counts.get("nodes")) or
            not _is_uint(js_counts.get("edges")) or
            int(js_counts["nodes"]) > 100 or int(js_counts["edges"]) > 100):
        raise OutboxSmokeError(
            f"{str_label}: 精确包 TRACE 不是有界完整报告："
            f"counts={_short(js_counts)} truncated={js_report.get('truncated')!r}")
    str_pkg_node = fl._root_node_id(js_report)
    v_root_nodes = [js_node for js_node in (js_report.get("nodes") or [])
                    if isinstance(js_node, dict) and js_node.get("node_id") == str_pkg_node]
    if len(v_root_nodes) != 1 or v_root_nodes[0].get("state") != "KNOWN":
        raise OutboxSmokeError(
            f"{str_label}: 包节点不是唯一 KNOWN 节点：{_short(v_root_nodes)}")
    js_episode_ref = {"kind": "episode", "id": js_pkg["episode_id"]}
    str_episode_node = fl._node_id_by_ref(js_report, js_episode_ref)
    if not str_episode_node:
        raise OutboxSmokeError(
            f"{str_label}: TRACE 报告中缺少 stored_as 的 episode 端 "
            f"{js_pkg['episode_id']!r}")
    v_edges = [js_edge for js_edge in (js_report.get("edges") or [])
               if isinstance(js_edge, dict) and js_edge.get("type") == "stored_as"
               and {js_edge.get("from_node_id"), js_edge.get("to_node_id")} ==
               {str_pkg_node, str_episode_node}]
    if len(v_edges) != 1:
        raise OutboxSmokeError(
            f"{str_label}: stored_as 边命中 {len(v_edges)} 条（要求恰好 1 条）；"
            f"root={str_pkg_node} episode={str_episode_node}")
    v_evidence = v_edges[0].get("evidence_ids")
    if not isinstance(v_evidence, list) or not v_evidence:
        raise OutboxSmokeError(f"{str_label}: stored_as 边没有 evidence_ids")
    str_native_id = (f"platform_package/{js_pkg['package_id']}/v"
                     f"{int(js_pkg['version'])}/published")
    js_match = None
    for str_evidence in v_evidence:
        if not fl._is_evidence_id(str_evidence):
            raise OutboxSmokeError(f"{str_label}: 非法 evidence_id {str_evidence!r}")
        n_status, js_ev = cm.http_request(
            "GET", cluster.http_url(str_node, f"/v1/lineage/evidence/{str_evidence}"),
            map_headers=map_headers, timeout=15)
        if n_status != 200 or not isinstance(js_ev, dict):
            raise OutboxSmokeError(
                f"{str_label}: evidence {str_evidence} GET {n_status}: {_short(js_ev)}")
        if js_ev.get("evidence_id") != str_evidence:
            raise OutboxSmokeError(
                f"{str_label}: evidence 响应身份 {js_ev.get('evidence_id')!r} "
                f"!= {str_evidence!r}")
        if js_ev.get("record_type") == "platform_package":
            if js_match is not None:
                raise OutboxSmokeError(
                    f"{str_label}: 同一 stored_as 边命中多条 platform_package 证据")
            js_match = js_ev
    if js_match is None:
        raise OutboxSmokeError(
            f"{str_label}: stored_as 边的 evidence_ids 不含 platform_package")
    if js_match.get("record_id") != str_native_id:
        raise OutboxSmokeError(
            f"{str_label}: record_id {js_match.get('record_id')!r} != {str_native_id!r}")
    if not fl._is_sha256(js_match.get("record_sha256")):
        raise OutboxSmokeError(
            f"{str_label}: record_sha256 非法 {js_match.get('record_sha256')!r}")
    js_native = js_match.get("native_ref")
    if not isinstance(js_native, dict):
        raise OutboxSmokeError(f"{str_label}: 缺少 native_ref")
    if (js_native.get("kind") != "PACKAGE_MANIFEST" or
            js_native.get("package_id") != js_pkg["package_id"] or
            js_native.get("version") != js_pkg["version"] or
            js_native.get("manifest_digest") != js_pkg["manifest_digest"] or
            not fl._is_sha256(js_native.get("sha256"))):
        raise OutboxSmokeError(
            f"{str_label}: native_ref 与发布包版本不一致：{_short(js_native)}")
    js_source = js_match.get("source")
    if (not isinstance(js_source, dict) or js_source.get("path") != "manifest.json" or
            js_source.get("sha256") != js_native.get("sha256")):
        raise OutboxSmokeError(
            f"{str_label}: source 不是匹配的 manifest.json：{_short(js_source)}")
    js_locator = js_source.get("locator")
    if (not isinstance(js_locator, dict) or js_locator.get("kind") != "json_pointer" or
            js_locator.get("value") != ""):
        raise OutboxSmokeError(
            f"{str_label}: manifest source locator 非 json_pointer/空指针："
            f"{_short(js_locator)}")
    if js_match.get("source_ref", "missing") is not None:
        raise OutboxSmokeError(
            f"{str_label}: platform_package source_ref 必须为 null："
            f"{_short(js_match.get('source_ref'))}")
    js_producer = js_match.get("producer")
    if (not isinstance(js_producer, dict) or
            js_producer.get("component") != "platform/platform_package"):
        raise OutboxSmokeError(
            f"{str_label}: producer 不是 platform/platform_package：{_short(js_producer)}")
    return js_match


def _wait_native_package_fact(cluster, map_headers, js_pkg: dict, str_node: str,
                              str_label: str, n_timeout=15.0) -> dict:
    """有界地重复“精确 TRACE + evidence”直到事实出现；只以事实本身为判据。"""
    tp_deadline = time.monotonic() + float(n_timeout)
    str_last = "未尝试"
    while time.monotonic() < tp_deadline:
        try:
            return _assert_native_package_fact(cluster, map_headers, js_pkg, str_node,
                                               str_label)
        except RuntimeError as exc:
            str_last = str(exc)
        time.sleep(0.25)
    raise OutboxSmokeError(f"{str_label}: {n_timeout:g}s 内未出现精确原生事实；"
                           f"最后一次：{str_last}")


def _assert_package_trace_absent(cluster, map_headers, js_pkg: dict, str_node: str,
                                 str_label: str) -> None:
    """对未登记包做全新 TRACE：必须 404/not_found，不能把旧报告或 seq 当证据。"""
    js_root = _package_root(js_pkg)
    n_status, js_body = cm.http_request(
        "POST", cluster.http_url(str_node, "/v1/lineage/trace"),
        {"root": js_root, "max_depth": 2, "max_nodes": 50, "max_edges": 50},
        {**map_headers,
         "Idempotency-Key": f"outbox-absent-{js_pkg['tag']}-{time.time_ns()}"},
        timeout=30)
    str_code = _err_code(js_body)
    if n_status != 404 or str_code != "not_found":
        raise OutboxSmokeError(
            f"{str_label}: 未登记包 TRACE 应 404/not_found，实际 "
            f"{n_status}/{str_code or '<no-code>'} {_short(js_body)}")


def _run_cv45_cases(cluster, map_headers, str_leader: str, check) -> None:
    _wait_capabilities(cluster, cm.k_nodes, map_headers,
                       b_require_marker=True, opt_enabled=False,
                       opt_marker=False, n_timeout=60)
    check(True, "CV45 前置：三节点 capability 暴露 atomic_outbox=false，enabled=false")

    str_activate_key = "outbox-cv45-activate"
    n_status, js_activate, _ = _feature_write(
        cluster, str_leader, map_headers, 0, True, str_activate_key, atomic=True)
    n_revision = _expect_write_ok(n_status, js_activate, 0, True, "CV45 激活")
    _wait_capabilities(cluster, cm.k_nodes, map_headers,
                       b_require_marker=True, opt_enabled=True,
                       opt_marker=True, n_timeout=90)
    check(True, f"CV45 激活成功（revision={n_revision}），三节点 capability "
                f"atomic_outbox=true 且 enabled=true")

    # 原生包 outbox：独立于 import 的 package publish -> platform_package 事实。
    str_leader = _require_ready_leader(cluster, "CV45 原生包 A 前")
    js_pkg_a = _publish_native_package(cluster, map_headers, "enabled-a", str_leader)
    js_fact_a = _wait_native_package_fact(
        cluster, map_headers, js_pkg_a, str_leader, "CV45 原生包 A")
    check(True, f"CV45 原生包 A（package={js_pkg_a['package_id']} v"
                f"{js_pkg_a['version']}）的 outbox 已 drain：TRACE 取回精确 "
                f"platform_package 证据 {js_fact_a['evidence_id']}，"
                f"record_id={js_fact_a['record_id']}，native_ref=PACKAGE_MANIFEST")

    # 完全重放必须发生在 revision 检查之前：当前 revision 已经是 1，原请求仍带 0。
    n_status, js_replay, _ = _feature_write(
        cluster, str_leader, map_headers, 0, True, str_activate_key, atomic=True)
    if n_status != 200 or js_replay != js_activate:
        raise OutboxSmokeError(
            f"CV45 幂等重放未先于 revision 检查：{n_status} {_short(js_replay)} != "
            f"{_short(js_activate)}")
    _wait_capabilities(cluster, cm.k_nodes, map_headers, b_require_marker=True,
                       opt_enabled=True, opt_marker=True, n_timeout=30)
    check(True, "CV45 同幂等键完全重放返回原响应（重放先于 revision 检查）")

    n_status, js_same_key, _ = _feature_write(
        cluster, str_leader, map_headers, 0, False, str_activate_key)
    _expect_write_error(n_status, js_same_key, 409, "idempotency_conflict",
                        "CV45 同键换内容")
    check(True, "CV45 同幂等键不同内容被 409 idempotency_conflict 拒绝")

    n_status, js_stale, _ = _feature_write(
        cluster, str_leader, map_headers, 0, True, "outbox-cv45-stale", atomic=True)
    _expect_write_error(n_status, js_stale, 409, "lineage_revision_conflict",
                        "CV45 过期 revision")
    _wait_capabilities(cluster, cm.k_nodes, map_headers, b_require_marker=True,
                       opt_enabled=True, opt_marker=True, n_timeout=30)
    check(True, "CV45 过期 revision 被 409 lineage_revision_conflict 拒绝，标记保持 true")

    n_status, js_omit, _ = _feature_write(
        cluster, str_leader, map_headers, n_revision, True, "outbox-cv45-omit")
    n_revision = _expect_write_ok(n_status, js_omit, n_revision, True,
                                  "CV45 省略 atomic_outbox")
    _wait_capabilities(cluster, cm.k_nodes, map_headers, b_require_marker=True,
                       opt_enabled=True, opt_marker=True, n_timeout=60)
    check(True, f"CV45 请求省略 atomic_outbox 不会清除标记（revision={n_revision}）")

    n_status, js_false, _ = _feature_write(
        cluster, str_leader, map_headers, n_revision, True, "outbox-cv45-false",
        atomic=False)
    n_revision = _expect_write_ok(n_status, js_false, n_revision, True,
                                  "CV45 atomic_outbox=false")
    _wait_capabilities(cluster, cm.k_nodes, map_headers, b_require_marker=True,
                       opt_enabled=True, opt_marker=True, n_timeout=60)
    check(True, f"CV45 请求 atomic_outbox=false 不会清除标记（revision={n_revision}）")

    # 外部导入只作为既有生产路径回归；它本身不证明 native package outbox 已 drain。
    js_task, v_items = fl._seed_lineage(cluster, map_headers, "outbox", str_leader)
    if not v_items:
        raise OutboxSmokeError("CV45 外部导入 items 为空")
    _wait_seq_floor(cluster, map_headers, cm.k_nodes, 1, n_timeout=90)
    _wait_capabilities(cluster, cm.k_nodes, map_headers, b_require_marker=True,
                       opt_enabled=True, opt_marker=True, n_timeout=60)
    check(True, f"CV45 外部导入 {js_task['import_id']} SUCCEEDED，items={len(v_items)}"
                f"（仅外部导入路径回归，不作为 native package outbox 证据）")

    n_status, js_disable, _ = _feature_write(
        cluster, str_leader, map_headers, n_revision, False, "outbox-cv45-disable")
    n_revision = _expect_write_ok(n_status, js_disable, n_revision, False,
                                  "CV45 关闭开关")
    _wait_capabilities(cluster, cm.k_nodes, map_headers, b_require_marker=True,
                       opt_enabled=False, opt_marker=True, n_timeout=60)
    check(True, f"CV45 关闭 enabled 后标记仍为 true（revision={n_revision}）")

    # 关闭期间发布的包不得累积 native outbox；重新启用不得回填它。
    js_pkg_b = _publish_native_package(cluster, map_headers, "disabled-b", str_leader)
    check(True, f"lineage 关闭期间成功发布独立包 B（package={js_pkg_b['package_id']}）")

    n_status, js_reenable, _ = _feature_write(
        cluster, str_leader, map_headers, n_revision, True, "outbox-cv45-reenable")
    n_revision = _expect_write_ok(n_status, js_reenable, n_revision, True,
                                  "CV45 重新启用")
    _wait_capabilities(cluster, cm.k_nodes, map_headers, b_require_marker=True,
                       opt_enabled=True, opt_marker=True, n_timeout=60)
    str_leader = _require_ready_leader(cluster, "CV45 包 B 负向断言前")
    _assert_package_trace_absent(cluster, map_headers, js_pkg_b, str_leader,
                                 "重新启用后不得回填关闭期包 B")
    check(True, f"重新启用后包 B 仍无 platform_package 事实（TRACE 404/not_found），"
                f"revision={n_revision}")

    # 正向后续边界：重新启用后发布的包 C 必须再次 drain，证明不是全局 drain 失效。
    js_pkg_c = _publish_native_package(cluster, map_headers, "enabled-c", str_leader)
    js_fact_c = _wait_native_package_fact(
        cluster, map_headers, js_pkg_c, str_leader, "CV45 原生包 C")
    check(True, f"重新启用后的正向包 C 已 drain：精确 platform_package 证据 "
                f"{js_fact_c['evidence_id']}（package={js_pkg_c['package_id']} v"
                f"{js_pkg_c['version']}）")
    str_leader = _require_ready_leader(cluster, "CV45 包 C 后负向断言前")
    _assert_package_trace_absent(cluster, map_headers, js_pkg_b, str_leader,
                                 "包 C drain 后包 B 仍不得被回填")
    check(True, "包 C 的正向 drain 生效后，包 B 仍无 native 事实（no backfill）")

    n_status, js_disable2, _ = _feature_write(
        cluster, str_leader, map_headers, n_revision, False,
        "outbox-cv45-disable-before-restart")
    n_revision = _expect_write_ok(n_status, js_disable2, n_revision, False,
                                  "CV45 重启前关闭开关")
    _wait_capabilities(cluster, cm.k_nodes, map_headers, b_require_marker=True,
                       opt_enabled=False, opt_marker=True, n_timeout=60)
    check(True, f"CV45 重启前 enabled=false、marker=true（revision={n_revision}）")

    # 同数据根重启：不重新 bootstrap；先重放原激活键，再做任何新的 feature CAS。
    str_leader_before = str_leader
    cluster.stop_all()
    cluster.start_all()
    if not cluster.wait_ready(cm.k_nodes, 180):
        raise OutboxSmokeError("CV45 同数据根重启后三节点未就绪")
    str_leader_after = cluster.wait_leader(cm.k_nodes, 120)
    if not str_leader_after:
        raise OutboxSmokeError("CV45 同数据根重启后未选出 Leader")
    map_headers_after = _login_and_select(cluster, str_leader_after)
    _wait_capabilities(cluster, cm.k_nodes, map_headers_after, b_require_marker=True,
                       opt_enabled=False, opt_marker=True, n_timeout=120)
    n_status, js_replay_after, _ = _feature_write(
        cluster, str_leader_after, map_headers_after, 0, True, str_activate_key,
        atomic=True)
    if n_status != 200 or js_replay_after != js_activate:
        raise OutboxSmokeError(
            f"重启后首次 feature 请求未重放原激活响应："
            f"{n_status} {_short(js_replay_after)} != {_short(js_activate)}")
    _wait_capabilities(cluster, cm.k_nodes, map_headers_after, b_require_marker=True,
                       opt_enabled=False, opt_marker=True, n_timeout=60)
    check(True, f"同数据根重启后先重放原 CV45 激活键，返回原响应 "
                f"{_short(js_activate)}；当前 enabled 保持 false、marker 保持 true")

    # 重放不改 revision：用重启前的已知 revision 做一次 CAS，证明该值随盘保留。
    n_revision_before_cas = n_revision
    n_status, js_after, _ = _feature_write(
        cluster, str_leader_after, map_headers_after, n_revision, False,
        "outbox-cv45-after-restart")
    n_revision = _expect_write_ok(n_status, js_after, n_revision, False,
                                  "CV45 重启后 revision CAS")
    _wait_capabilities(cluster, cm.k_nodes, map_headers_after, b_require_marker=True,
                       opt_enabled=False, opt_marker=True, n_timeout=60)
    check(True, f"CV45 同数据根重启后标记/开关保持，revision 从 {n_revision_before_cas} "
                f"CAS 到 {n_revision}（重启前 Leader={str_leader_before}，"
                f"重启后={str_leader_after}）")


# ---------------------------------------------------------------------------
# 真实低 CV 成员（可选；只接受显式真实旧二进制）
# ---------------------------------------------------------------------------


def _run_lower_cv_case(path_root: Path, path_main: Path, path_lower: Path, check) -> str:
    """真实低 CV voter 阻止激活；同数据根升级后以原始 revision 再激活。"""
    cluster = MixedCluster(path_root / "lower-cv", path_main, {"node-3": path_lower})
    try:
        _bootstrap_and_start(cluster)
        if not cluster.wait_ready(cm.k_nodes, 120):
            raise OutboxSmokeError("低 CV 现场三节点未就绪")
        str_leader = _wait_leader_not(cluster, "node-3")
        n_leader_ready, js_leader_ready = cluster.ready(str_leader)
        if n_leader_ready != 200:
            raise NotExecutedError(
                f"Leader {str_leader} 未持有就绪，无法作为已确认 Leader 发请求："
                f"{n_leader_ready} {_short(js_leader_ready)}")
        map_headers = _login_and_select(cluster, str_leader)

        map_versions = _command_versions(cluster, cm.k_nodes)
        if map_versions["node-3"] >= k_cv45:
            raise NotExecutedError(
                f"低 CV 成员实际上报 {map_versions['node-3']} >= {k_cv45}；"
                f"提供的不是低 CV 二进制")
        v_new = [str_node for str_node in cm.k_nodes
                 if str_node != "node-3" and map_versions[str_node] >= k_cv45]
        if len(v_new) != 2:
            raise NotExecutedError(
                f"主二进制节点未全部上报 CV45：{map_versions}")
        js_membership = _membership_snapshot(cluster, str_leader)
        v_voters = set(js_membership.get("voters") or [])
        if not set(cm.k_nodes).issubset(v_voters):
            raise NotExecutedError(
                f"低 CV 成员不是投票成员，无法覆盖“全部 voters”：{sorted(v_voters)}")
        n_status, js_ready = cluster.ready("node-3")
        if n_status != 200:
            raise NotExecutedError(
                f"低 CV 成员未持有就绪，无法观察“就绪成员阻止激活”："
                f"{n_status} {_short(js_ready)}")
        check(True, f"低 CV 前置：三节点均为 voter；node-3 真实旧版本 "
                    f"cv={map_versions['node-3']} 且 /health/ready=200；"
                    f"主节点 cv={ {n: map_versions[n] for n in v_new} }；"
                    f"Leader={str_leader} 且 /health/ready=200")

        # 三节点 capability 都合法；新节点必须暴露标记，旧节点允许旧形状。
        map_caps = _wait_capabilities(cluster, v_new, map_headers,
                                      b_require_marker=True, opt_enabled=False,
                                      n_timeout=30)
        if any(js_cap["marker"] is not False for js_cap in map_caps.values()):
            raise OutboxSmokeError("低 CV 激活前新节点标记不是 false")
        n_old_status, js_old_cap = _capability(cluster, "node-3", map_headers)
        js_old = _validated_capability("node-3", n_old_status, js_old_cap,
                                       b_require_marker=False)
        if js_old["marker"] is True:
            raise OutboxSmokeError("低 CV 激活前 node-3 标记已为 true")
        check(True, "低 CV 前置：新节点标记均为 false，旧成员未暴露/未置位标记")

        # 有界稳定窗口：先等 login/select 的 cv39 维护写在全部 voter 应用完成，并让
        # append 计数静默；再录 same-term 基线。否则 follower 的 applied watermark 会在
        # 观察窗内从 2 跳到 39，被误判成拒绝请求追加了命令。
        time.sleep(3.0)
        str_leader = _require_ready_leader(cluster, "低 CV voter 激活前", "node-3")
        n_settled_cv = _settle_intentional_watermark(cluster, cm.k_nodes)
        check(True, f"低 CV voter 前置：全部 voter 的 max_command_version 已 settled 到 "
                    f"cv={n_settled_cv}（含 select_web_project_v2），"
                    f"applied>=commit")
        n_appended_before, n_term_before = _capture_append_quiet(cluster, str_leader)
        n_maxv_before = cluster.metric("node-3", "sp_commands_max_version")
        if n_maxv_before is None or int(n_maxv_before) != n_settled_cv:
            raise OutboxSmokeError(
                f"低 CV voter 基线水位不可采/未保持 settled：{n_maxv_before!r} "
                f"!= {n_settled_cv}")

        n_status, js_res, _ = _feature_write(
            cluster, str_leader, map_headers, 0, True, "outbox-lower-cv-activate",
            atomic=True)
        _expect_write_error(n_status, js_res, 503, "cluster_version_too_old",
                            "低 CV voter 激活")
        _assert_append_quiet(
            cluster, str_leader, n_appended_before, n_term_before, "低 CV voter 拒绝")
        check(True, "低 CV voter 存在时激活被精确 503/cluster_version_too_old 拒绝"
                    "；Leader append 计数未增长（same-term quiet）")

        # 有界观察：不得有任何节点把标记置为 true（含旧成员），也不得有部分启用的效果。
        tp_deadline = time.monotonic() + 3.0
        map_seen = {}
        while time.monotonic() < tp_deadline:
            map_seen = _validated_capabilities(cluster, cm.k_nodes, map_headers,
                                               b_require_marker=False)
            if any(js_cap["marker"] is True for js_cap in map_seen.values()):
                raise OutboxSmokeError(
                    f"激活被拒后仍有节点标记为 true：{_short(map_seen)}")
            if any(js_cap["enabled"] for js_cap in map_seen.values()):
                raise OutboxSmokeError(
                    f"激活被拒后仍有节点 enabled=true（拒绝不是原子失败）：{_short(map_seen)}")
            time.sleep(0.3)
        check(True, "低 CV 拒绝后 3s 观察窗内三节点标记均未被置位且 enabled 仍为 false")

        # 拒绝必须是干净门控：新节点仍在服务且低 CV 成员仍就绪，不是集群被打挂。
        if not cluster.wait_ready(v_new, 60):
            raise OutboxSmokeError("激活被拒后新节点不再就绪（拒绝不是干净的版本门控）")
        str_leader_after = cluster.wait_leader(cm.k_nodes, 60)
        if not str_leader_after:
            raise OutboxSmokeError("激活被拒后集群不再有 Leader")
        n_old_status, js_old_ready = cluster.ready("node-3")
        if n_old_status != 200:
            raise OutboxSmokeError(
                f"激活被拒后低 CV 成员不再就绪，无法证明“成员保持就绪仍阻止激活”："
                f"{n_old_status} {_short(js_old_ready)}")
        map_versions_rejected = _command_versions(cluster, cm.k_nodes)
        if map_versions_rejected["node-3"] >= k_cv45:
            raise OutboxSmokeError(
                f"低 CV voter 拒绝后上报版本反而达到 CV45：{map_versions_rejected}")
        n_maxv_after = cluster.metric("node-3", "sp_commands_max_version")
        if n_maxv_before is None or n_maxv_after is None:
            raise OutboxSmokeError(
                f"低 CV voter 拒绝前后 max_command_version 不可采样："
                f"{n_maxv_before!r} -> {n_maxv_after!r}")
        if int(n_maxv_after) != int(n_maxv_before):
            raise OutboxSmokeError(
                f"低 CV voter 拒绝前后应用水位不相等："
                f"{n_maxv_before} -> {n_maxv_after}（不能证明请求未追加 CV45 激活）")
        if int(n_maxv_after) >= k_cv45:
            raise OutboxSmokeError(
                f"低 CV voter 的应用水位达到 CV45：{n_maxv_after}")
        check(True, f"低 CV 拒绝后集群仍有 Leader={str_leader_after}，新节点与旧成员均保持"
                    f" /health/ready=200，旧成员仍上报 cv="
                    f"{map_versions_rejected['node-3']}、应用水位保持 "
                    f"cv={n_maxv_before}（前后相等）")

        # 后升级同 revision：把 node-3 换成主二进制、沿用同一数据根重启；仍用原始 0 激活。
        cluster.stop("node-3")
        cluster.m_map_node_bin["node-3"] = path_main
        cluster.start("node-3")
        if not cluster.wait_ready(cm.k_nodes, 180):
            raise OutboxSmokeError("低 CV voter 升级为 CV45 后三节点未就绪")
        str_leader_up = _require_ready_leader(
            cluster, "低 CV voter 升级后激活前")
        map_versions_up = _command_versions(cluster, cm.k_nodes)
        if any(n_version < k_cv45 for n_version in map_versions_up.values()):
            raise OutboxSmokeError(
                f"低 CV voter 升级后版本未全部达到 CV45：{map_versions_up}")
        map_headers_up = _login_and_select(cluster, str_leader_up)
        _wait_capabilities(cluster, cm.k_nodes, map_headers_up, b_require_marker=True,
                           opt_enabled=False, opt_marker=False, n_timeout=60)
        time.sleep(3.0)
        n_status, js_upgrade, _ = _feature_write(
            cluster, str_leader_up, map_headers_up, 0, True,
            "outbox-voter-upgraded-activate", atomic=True)
        n_revision = _expect_write_ok(
            n_status, js_upgrade, 0, True, "低 CV voter 升级后原始 revision 激活")
        _wait_capabilities(cluster, cm.k_nodes, map_headers_up, b_require_marker=True,
                           opt_enabled=True, opt_marker=True, n_timeout=90)
        check(True, f"低 CV voter 升级为 CV45 后，以原始 expected_revision=0 激活成功"
                    f"（revision={n_revision}）；证明首次拒绝未改 revision、未落标记")
        return "passed"
    finally:
        cluster.stop_all()


# ---------------------------------------------------------------------------
# 入口
# ---------------------------------------------------------------------------


def _run_lower_cv_learner_case(path_root: Path, path_main: Path, path_lower: Path,
                               check) -> str:
    """真实低 CV learner 阻止首次激活，并证明拒绝未改 revision。

    流程与既有 add-learner 夹具一致：三 voter 停机入队 -> 启动由 Leader 提交 ->
    第 4 个空库进程以 ``join-learner`` 加入。额外把 learner 的 RPC 端点告诉 voter，
    否则 Leader 无法复制到它、也就无法观察到它的真实低版本。

    首次拒绝必须在任何标记落盘之前；随后把 learner **同数据根升级为主 CV45 二进制**，
    再用**原始 expected_revision=0** 激活。第二次成功才证明第一次拒绝没有推进 revision。
    """
    cluster = MixedCluster(path_root / "lower-cv-learner", path_main, {})
    learner = _LearnerProcess(cluster, path_lower)
    cluster.m_map_extra_rpc = {k_learner_node: learner.m_n_rpc}
    try:
        _bootstrap_and_start(cluster)
        if not cluster.wait_ready(cm.k_nodes, 120):
            raise OutboxSmokeError("低 CV learner 现场三 voter 未就绪")
        str_leader = cluster.wait_leader(cm.k_nodes, 120)
        if not str_leader:
            raise OutboxSmokeError("低 CV learner 现场未选出 Leader")
        map_versions = _command_versions(cluster, cm.k_nodes)
        if any(n_version < k_cv45 for n_version in map_versions.values()):
            raise NotExecutedError(
                f"主二进制 voter 未全部达到 CV45：{map_versions}")
        check(True, f"低 CV learner 前置：三 voter 均 CV45，Leader={str_leader}")

        # 与既有 add-learner 夹具相同的离线入队：每个当前 voter 各入队一次。
        cluster.stop_all()
        for str_node in cm.k_nodes:
            n_rc, str_out, str_err = cluster.enqueue_change(
                str_node, cm.k_nodes, [k_learner_node])
            if n_rc != 0:
                raise OutboxSmokeError(
                    f"{str_node}: add-learner {k_learner_node} 入队失败 rc={n_rc} "
                    f"{str_out} {str_err}")
        cluster.start_all()
        # 若本现场已应用过较高 cv 的命令，成员变更门控会要求 learner 上报能力；
        # 因此先启动 learner，再等 voter ready（ready 的队列门控本身会等提交完成）。
        learner.start()
        if not learner.wait_live(120):
            raise OutboxSmokeError("低 CV learner 进程未启动（/health/live 非 200）")
        if not cluster.wait_ready(cm.k_nodes, 180):
            raise OutboxSmokeError("add-learner 提交后三 voter 未就绪")
        str_leader = cluster.wait_leader(cm.k_nodes, 120)
        if not str_leader:
            raise OutboxSmokeError("add-learner 提交后未选出 Leader")
        js_learner = _wait_learner_admitted(cluster, learner, str_leader, n_timeout=180)
        _wait_membership_roles(cluster, str_leader, cm.k_nodes, [k_learner_node],
                               n_timeout=60)
        map_headers = _login_and_select(cluster, str_leader)
        n_leader_ready, js_leader_ready = cluster.ready(str_leader)
        if n_leader_ready != 200:
            raise NotExecutedError(
                f"Leader {str_leader} 未持有就绪，无法作为已确认 Leader 发请求："
                f"{n_leader_ready} {_short(js_leader_ready)}")
        n_ready, js_ready = learner.ready()
        if n_ready == 200:
            raise OutboxSmokeError(
                f"低 CV learner 不应以 voter 身份就绪：{_short(js_ready)}")
        check(True, f"低 CV learner 前置：{k_learner_node} 以真实 cv="
                    f"{js_learner['command_version']} 被接纳为 learner，voters 不变，"
                    f"进程存活且已施加日志（/health/ready={n_ready}）")

        # 首次激活发生在低 CV learner 仍在线、仍被已提交配置接纳时。
        _wait_capabilities(cluster, cm.k_nodes, map_headers, b_require_marker=True,
                           opt_enabled=False, opt_marker=False, n_timeout=30)
        time.sleep(3.0)
        str_leader = _require_ready_leader(
            cluster, "低 CV learner 首次激活前", k_learner_node)
        n_settled_cv = _settle_intentional_watermark(
            cluster, cm.k_nodes, opt_learner=learner)
        check(True, f"低 CV learner 前置：全部 voter 与 learner 的 "
                    f"max_command_version 已 settled 到 cv={n_settled_cv}"
                    f"（含 select_web_project_v2），voter applied>=commit")
        n_appended_before, n_term_before = _capture_append_quiet(cluster, str_leader)
        n_maxv_before = learner.metrics().get("sp_commands_max_version")
        if n_maxv_before is None or int(n_maxv_before) != n_settled_cv:
            raise OutboxSmokeError(
                f"低 CV learner 基线水位不可采/未保持 settled：{n_maxv_before!r} "
                f"!= {n_settled_cv}")
        n_status, js_res, _ = _feature_write(
            cluster, str_leader, map_headers, 0, True, "outbox-learner-activate",
            atomic=True)
        _expect_write_error(n_status, js_res, 503, "cluster_version_too_old",
                            "低 CV learner 首次激活")
        _assert_append_quiet(
            cluster, str_leader, n_appended_before, n_term_before,
            "低 CV learner 拒绝")
        check(True, "低 CV learner 在线时首次激活被精确 "
                    "503/cluster_version_too_old 拒绝；Leader append 计数未增长"
                    "（same-term quiet）")

        # 拒绝必须发生在任何标记落盘之前：有界观察 voter 无标记、无部分启用。
        tp_deadline = time.monotonic() + 3.0
        map_seen = {}
        while time.monotonic() < tp_deadline:
            if not learner.alive():
                raise OutboxSmokeError("首次激活被拒后低 CV learner 进程退出")
            map_seen = _validated_capabilities(cluster, cm.k_nodes, map_headers,
                                               b_require_marker=True)
            if any(js_cap["marker"] is True for js_cap in map_seen.values()):
                raise OutboxSmokeError(
                    f"首次激活被拒后 voter 仍出现 atomic_outbox=true：{_short(map_seen)}")
            if any(js_cap["enabled"] for js_cap in map_seen.values()):
                raise OutboxSmokeError(
                    f"首次激活被拒后 voter 仍出现 enabled=true（非原子失败）："
                    f"{_short(map_seen)}")
            time.sleep(0.3)
        js_learner_after = learner.probe_membership()
        if (not isinstance(js_learner_after, dict) or
                not _is_uint(js_learner_after.get("command_version")) or
                int(js_learner_after["command_version"]) >= k_cv45):
            raise OutboxSmokeError(
                f"低 CV learner 拒绝后版本意外变化：{_short(js_learner_after)}")
        n_maxv_after = learner.metrics().get("sp_commands_max_version")
        if n_maxv_before is None or n_maxv_after is None:
            raise OutboxSmokeError(
                f"低 CV learner 拒绝前后 max_command_version 不可采样："
                f"{n_maxv_before!r} -> {n_maxv_after!r}")
        if int(n_maxv_after) != int(n_maxv_before):
            raise OutboxSmokeError(
                f"低 CV learner 拒绝前后应用水位不相等："
                f"{n_maxv_before} -> {n_maxv_after}（不能证明请求未追加 CV45 激活）")
        if int(n_maxv_after) >= k_cv45:
            raise OutboxSmokeError(
                f"低 CV learner 的应用水位达到 CV45：{n_maxv_after}")
        _wait_membership_roles(cluster, str_leader, cm.k_nodes, [k_learner_node],
                               n_timeout=60)
        check(True, "低 CV learner 拒绝后 3s 内 voter 无标记/无部分启用，"
                    "learner 仍在线、版本未升、应用水位前后相等、"
                    "且仍是已提交 learner")

        # 后升级同 revision：learner 同数据根换主 CV45 二进制重启，不再重新加入。
        learner.stop()
        learner.start(opt_seed_mode=None, opt_path_bin=path_main)
        if not learner.wait_live(180):
            raise OutboxSmokeError("低 CV learner 同数据根升级为 CV45 后进程未启动")
        str_leader_after = cluster.wait_leader(cm.k_nodes, 120)
        if not str_leader_after:
            raise OutboxSmokeError("低 CV learner 升级后未选出 Leader")
        js_upgraded = _wait_learner_admitted(
            cluster, learner, str_leader_after, n_timeout=180, b_below_cv45=False)
        _wait_membership_roles(cluster, str_leader_after, cm.k_nodes,
                               [k_learner_node], n_timeout=60)
        map_versions_up = _command_versions(cluster, cm.k_nodes)
        if any(n_version < k_cv45 for n_version in map_versions_up.values()):
            raise OutboxSmokeError(
                f"learner 升级后 voter 版本异常：{map_versions_up}")
        map_headers_up = _login_and_select(cluster, str_leader_after)
        _wait_capabilities(cluster, cm.k_nodes, map_headers_up, b_require_marker=True,
                           opt_enabled=False, opt_marker=False, n_timeout=60)
        time.sleep(3.0)
        str_leader_up = _require_ready_leader(
            cluster, "低 CV learner 升级后激活前", k_learner_node)
        n_status, js_second, _ = _feature_write(
            cluster, str_leader_up, map_headers_up, 0, True,
            "outbox-learner-upgraded-activate", atomic=True)
        n_revision = _expect_write_ok(
            n_status, js_second, 0, True, "learner 升级后原始 revision 激活")
        _wait_capabilities(cluster, cm.k_nodes, map_headers_up, b_require_marker=True,
                           opt_enabled=True, opt_marker=True, n_timeout=90)
        check(True, f"低 CV learner 同数据根升级为 CV45（cv="
                    f"{js_upgraded['command_version']}）后，以原始 expected_revision=0 "
                    f"激活成功（revision={n_revision}）；证明首次拒绝未改 revision、"
                    f"未落标记")
        return "passed"
    finally:
        learner.stop()
        cluster.stop_all()


def _self_test() -> int:
    """纯 helper 自检：不启动进程，不产生 CV45 证据。"""
    v_checks = []

    def check(b_cond, str_what):
        v_checks.append((bool(b_cond), str_what))
        print(("PASS " if b_cond else "FAIL ") + "SELFTEST " + str_what)

    js_legacy = {"enabled": True, "registration_seq": 0, "index_watermark": 0}
    js_new = {**js_legacy, k_marker_key: True}
    try:
        _validated_capability("n", 200, js_legacy, True)
        check(False, "CV45 capability 缺标记必须失败")
    except OutboxSmokeError:
        check(True, "CV45 capability 缺标记必须失败")
    check(_validated_capability("n", 200, js_new, True)["marker"] is True,
          "新 capability 标记原样解析")
    check(_validated_capability("n", 200, js_legacy, False)["marker"] is None,
          "旧 capability 缺标记按 None")
    try:
        _validated_capability("n", 200, {**js_new, k_marker_key: 1}, True)
        check(False, "非 bool 标记必须失败")
    except OutboxSmokeError:
        check(True, "非 bool 标记必须失败")
    check(_feature_request_body(0, True, True)[k_marker_key] is True,
          "显式 true 写入请求体")
    check(k_marker_key not in _feature_request_body(0, True),
          "省略标记时请求体不含该字段")
    check(k_marker_key in _feature_request_body(0, True, False) and
          _feature_request_body(0, True, False)[k_marker_key] is False,
          "显式 false 写入请求体")
    try:
        _feature_request_body(0, True, "true")
        check(False, "字符串标记必须被拒绝")
    except ValueError:
        check(True, "字符串标记必须被拒绝")
    check(_err_code({"error": {"code": "cluster_version_too_old"}}) ==
          "cluster_version_too_old", "error.code 提取")
    _expect_write_error(503, {"error": {"code": "cluster_version_too_old"}},
                        503, "cluster_version_too_old", "selftest")
    try:
        _expect_write_error(503, {"error": {"code": "service_unavailable"}},
                            503, "cluster_version_too_old", "selftest")
        check(False, "泛化 503 不得通过精确版本门控断言")
    except OutboxSmokeError:
        check(True, "泛化 503 不得通过精确版本门控断言")

    # MembershipResponse 的 learners 是字段 11；cm 的既有解析器不填它。
    by_membership = (cm._pb_bytes(2, cm._pb_bytes(1, b"node-1") + cm._pb_varint(4, 1))
                     + cm._pb_bytes(10, b"node-1") + cm._pb_bytes(11, b"node-4"))

    class _FakeRpc:
        @staticmethod
        def _unary(_str_node, _str_path, _by_message):
            return by_membership

    js_roles = _membership_roles_at(_FakeRpc(), "node-1")
    check(js_roles.get("voters") == ["node-1"], "self Membership voters 解析")
    check(js_roles.get("learners") == ["node-4"], "Membership learners 字段 11 解析")

    class _FakeLeader:
        def __init__(self, str_leader, n_status=200):
            self.m_str_leader = str_leader
            self.m_n_status = n_status

        def wait_leader(self, _v_nodes, _n_timeout):
            return self.m_str_leader

        def ready(self, _str_node):
            return self.m_n_status, {"status": "ok"}

    check(_require_ready_leader(_FakeLeader("node-1"), "selftest") == "node-1",
          "ready Leader 解析")
    try:
        _require_ready_leader(_FakeLeader("node-3"), "selftest", "node-3")
        check(False, "禁止的 Leader 必须按现场未建立处理")
    except NotExecutedError:
        check(True, "禁止的 Leader 必须按现场未建立处理")
    try:
        _require_ready_leader(_FakeLeader("node-1", 503), "selftest")
        check(False, "未就绪 Leader 必须按现场未建立处理")
    except NotExecutedError:
        check(True, "未就绪 Leader 必须按现场未建立处理")

    js_pkg = {"package_id": "d" * 32, "version": 7,
              "manifest_digest": "e" * 64, "episode_id": "episode/1",
              "tag": "selftest"}
    check(_package_root(js_pkg) == {"kind": "package", "id": "d" * 32,
                                    "version": 7, "digest": "e" * 64},
          "native package root 固定 id/version/digest")

    str_pkg_node = "1" * 32
    str_ep_node = "2" * 32
    str_evidence = "3" * 32
    str_native_sha = "4" * 64
    js_pkg_report = {
        "root": _package_root(js_pkg),
        "nodes": [
            {"node_id": str_pkg_node, "ref": _package_root(js_pkg), "state": "KNOWN"},
            {"node_id": str_ep_node,
             "ref": {"kind": "episode", "id": js_pkg["episode_id"]},
             "state": "PENDING_REFERENCE"},
        ],
        "edges": [{
            "relation_id": "5" * 32, "type": "stored_as",
            "from_node_id": str_ep_node, "to_node_id": str_pkg_node,
            "evidence_ids": [str_evidence], "fact_sha256": "6" * 64,
            "scope": "RECORD", "input_roles": [], "valid_from_seq": 1,
            "valid_to_seq": None,
        }],
        "counts": {"nodes": 2, "edges": 1, "gaps": 0, "impacts": 0},
        "truncated": False,
    }
    js_native_evidence = {
        "evidence_id": str_evidence,
        "record_type": "platform_package",
        "record_id": f"platform_package/{js_pkg['package_id']}/v7/published",
        "record_sha256": "7" * 64,
        "source_ref": None,
        "producer": {"component": "platform/platform_package", "version": "native-v1"},
        "native_ref": {
            "kind": "PACKAGE_MANIFEST", "package_id": js_pkg["package_id"],
            "version": 7, "manifest_digest": js_pkg["manifest_digest"],
            "sha256": str_native_sha,
        },
        "source": {"path": "manifest.json", "sha256": str_native_sha,
                   "locator": {"kind": "json_pointer", "value": ""}},
    }

    class _FakeEvidenceCluster:
        @staticmethod
        def http_url(_str_node, str_path):
            return "http://127.0.0.1:1" + str_path

    _fn_trace_orig = fl._create_trace_report
    _fn_http_orig = cm.http_request
    try:
        fl._create_trace_report = lambda *_a, **_k: js_pkg_report
        cm.http_request = lambda *_a, **_k: (200, js_native_evidence)
        js_fact = _assert_native_package_fact(
            _FakeEvidenceCluster(), {}, js_pkg, "node-1", "selftest")
        check(js_fact.get("evidence_id") == str_evidence and
              js_fact.get("record_type") == "platform_package",
              "精确 platform_package TRACE/evidence 解析")
        js_bad = dict(js_native_evidence)
        js_bad["record_type"] = "platform_conversion"
        cm.http_request = lambda *_a, **_k: (200, js_bad)
        try:
            _assert_native_package_fact(
                _FakeEvidenceCluster(), {}, js_pkg, "node-1", "selftest")
            check(False, "非 platform_package 证据必须失败")
        except OutboxSmokeError:
            check(True, "非 platform_package 证据必须失败")
    finally:
        fl._create_trace_report = _fn_trace_orig
        cm.http_request = _fn_http_orig

    class _FakeMetricCluster:
        def __init__(self, n_counter, n_term=3):
            self.m_n_counter = n_counter
            self.m_n_term = n_term

        def metrics(self, _str_node):
            if self.m_n_counter is None:
                return {}
            return {"sp_raft_propose_appended_entries_total": self.m_n_counter}

        def metric(self, _str_node, str_name):
            return self.m_n_term if str_name == "sp_raft_term" else None

    check(_assert_append_quiet(_FakeMetricCluster(10), "n", 10, 3, "selftest"),
          "append 计数稳定时允许无追加判据")
    try:
        _assert_append_quiet(_FakeMetricCluster(11), "n", 10, 3, "selftest")
        check(False, "append 计数增长必须失败")
    except OutboxSmokeError:
        check(True, "append 计数增长必须失败")
    try:
        _assert_append_quiet(_FakeMetricCluster(10, 4), "n", 10, 3, "selftest")
        check(False, "Leader term 变化必须失败")
    except OutboxSmokeError:
        check(True, "Leader term 变化必须失败")
    try:
        _assert_append_quiet(_FakeMetricCluster(None), "n", 10, 3, "selftest")
        check(False, "正式场景 append 指标缺失必须按 NOT_EXECUTED")
    except NotExecutedError:
        check(True, "正式场景 append 指标缺失必须按 NOT_EXECUTED")
    try:
        _assert_append_quiet(_FakeMetricCluster(10, None), "n", 10, 3, "selftest")
        check(False, "正式场景 term 指标缺失必须按 NOT_EXECUTED")
    except NotExecutedError:
        check(True, "正式场景 term 指标缺失必须按 NOT_EXECUTED")
    check(not _assert_append_quiet(_FakeMetricCluster(None), "n", 10, 3,
                                   "selftest", b_require_metric=False),
          "隔离诊断保留 append 指标缺失的降级返回")

    class _FakeSettleCluster:
        def __init__(self, n_ver=39, n_applied=100, n_commit=100):
            self.m_n_ver = n_ver
            self.m_n_applied = n_applied
            self.m_n_commit = n_commit

        def metric(self, _str_node, str_name):
            if str_name == "sp_commands_max_version":
                return self.m_n_ver
            if str_name == "sp_raft_applied_index":
                return self.m_n_applied
            if str_name == "sp_raft_commit_index":
                return self.m_n_commit
            return None

    check(_settle_intentional_watermark(
        _FakeSettleCluster(), ["node-1"], n_timeout=1.0, n_stable=1) == 39,
        "有意维护写 cv39 settled 后才返回基线")
    try:
        _settle_intentional_watermark(
            _FakeSettleCluster(n_ver=2), ["node-1"], n_timeout=0.5, n_stable=1)
        check(False, "未达到 cv39 的基线必须 NOT_EXECUTED")
    except NotExecutedError:
        check(True, "未达到 cv39 的基线必须 NOT_EXECUTED")

    class _FakeTraceCluster:
        @staticmethod
        def http_url(_str_node, str_path):
            return "http://127.0.0.1:1" + str_path

    _fn_http_orig = cm.http_request
    try:
        cm.http_request = lambda *_a, **_k: (404, {"error": {"code": "not_found"}})
        _assert_package_trace_absent(_FakeTraceCluster(), {}, js_pkg, "node-1",
                                     "selftest")
        check(True, "未登记包 fresh TRACE 404/not_found 可作为 no-backfill 证据")
        cm.http_request = lambda *_a, **_k: (200, {"query_id": "q"})
        try:
            _assert_package_trace_absent(_FakeTraceCluster(), {}, js_pkg, "node-1",
                                         "selftest")
            check(False, "已登记包 TRACE 200 必须使 no-backfill 失败")
        except OutboxSmokeError:
            check(True, "已登记包 TRACE 200 必须使 no-backfill 失败")
    finally:
        cm.http_request = _fn_http_orig

    n_rev = _expect_write_ok(200, {"enabled": True, "revision": 3}, 2, True, "selftest")
    check(n_rev == 3, "成功写响应 revision 校验")
    _expect_write_error(409, {"error": {"code": "lineage_revision_conflict"}},
                        409, "lineage_revision_conflict", "selftest")
    check(True, "错误响应状态/码校验")
    return 0 if all(b_ok for b_ok, _ in v_checks) else 1


def _retain_dir(path_root: Path) -> None:
    str_base = os.environ.get("SP_TEST_RETAIN_DIR", "").strip() or os.path.join(
        tempfile.gettempdir(), "sp-lineage-outbox-retained")
    path_dst = os.path.join(str_base, f"lineage-outbox-{path_root.name}-{time.time_ns()}")
    try:
        os.makedirs(str_base, exist_ok=True)
        shutil.copytree(path_root, path_dst)
        print(f"失败现场已保留: {path_dst}")
    except OSError as exc:
        print(f"保留失败现场出错（现场仍在 {path_root}）: {exc}")


def main(v_argv=None) -> int:
    pipe = argparse.ArgumentParser(description="CV45 atomic-outbox 本地真实进程冒烟")
    pipe.add_argument("--server-bin", default="", help="显式主二进制（否则读 SP_TEST_SERVER_BIN）")
    pipe.add_argument("--lower-cv-server-bin", default="",
                      help="显式真实低 CV 二进制（否则读 SP_LOWER_CV_SERVER_BIN）")
    pipe.add_argument("--root", default=os.environ.get("SP_LINEAGE_OUTBOX_IT_ROOT", ""),
                      help="现场根目录；缺省为系统临时目录")
    pipe.add_argument("--keep", action="store_true", help="成功时也保留现场")
    pipe.add_argument("--self-test", action="store_true", help="只跑纯 helper 自检")
    args = pipe.parse_args(v_argv)

    if args.self_test:
        return _self_test()

    # 本脚本只接受真实版本差异；用测试缝伪造版本/故障注入的现场不得冒充 CV45 证据。
    for str_seam in ("SP_REPORT_COMMAND_VERSION", "STORAGE_FAILPOINT"):
        if os.environ.get(str_seam, "").strip():
            print(f"NOT_EXECUTED: 检测到测试缝环境变量 {str_seam}；本脚本只接受真实二进制版本"
                  "差异，不接受伪造上报或故障注入", file=sys.stderr)
            return 2

    str_main = (args.server_bin or os.environ.get("SP_TEST_SERVER_BIN", "")).strip()
    try:
        path_main = _resolve_explicit_bin(str_main, "主二进制")
    except ValueError as exc:
        print(f"NOT_EXECUTED: {exc}", file=sys.stderr)
        return 2
    if path_main is None:
        print("NOT_EXECUTED: 未显式设置主二进制（--server-bin 或 SP_TEST_SERVER_BIN）；"
              "不回退到默认构建", file=sys.stderr)
        return 2
    if not _has_grpc(path_main):
        print(f"NOT_EXECUTED: 主二进制未链接 libgrpc（节点 RPC 不可用）：{path_main}",
              file=sys.stderr)
        return 2

    str_lower = (args.lower_cv_server_bin or
                 os.environ.get("SP_LOWER_CV_SERVER_BIN", "")).strip()
    try:
        path_lower = _resolve_explicit_bin(str_lower, "低 CV 二进制")
    except ValueError as exc:
        print(f"NOT_EXECUTED: {exc}", file=sys.stderr)
        return 2
    if path_lower is not None and not _has_grpc(path_lower):
        print(f"NOT_EXECUTED: 低 CV 二进制未链接 libgrpc：{path_lower}", file=sys.stderr)
        return 2

    if args.root:
        path_root = Path(args.root).expanduser().resolve()
        path_root.mkdir(parents=True, exist_ok=True)
    else:
        path_root = Path(tempfile.mkdtemp(prefix="sp-lineage-outbox-"))

    print(f"主二进制: {path_main}")
    print(f"低 CV 二进制: {path_lower or '<未提供>'}")
    print(f"现场根: {path_root}")
    if not _check_disk(path_root):
        if not args.root:
            shutil.rmtree(path_root, ignore_errors=True)
        return 2

    v_failures: list[str] = []
    v_not_executed: list[str] = []

    def check(b_cond, str_what):
        print(("PASS " if b_cond else "FAIL ") + str_what)
        if not b_cond:
            v_failures.append(str_what)

    def note_not_executed(str_case: str, str_reason: str):
        print(f"NOT_EXECUTED {str_case}: {str_reason}")
        v_not_executed.append(f"{str_case}: {str_reason}")

    b_ok = False
    cluster = None
    try:
        cluster = cm.Cluster(path_root / "all-new", path_main)
        _bootstrap_and_start(cluster)
        if not cluster.wait_ready(cm.k_nodes, 120):
            raise OutboxSmokeError("三节点未就绪")
        str_leader = cluster.wait_leader(cm.k_nodes, 120)
        if not str_leader:
            raise OutboxSmokeError("三节点未选出 Leader")
        map_headers = _login_and_select(cluster, str_leader)
        map_versions = _command_versions(cluster, cm.k_nodes)
        b_all_new = all(n_version >= k_cv45 for n_version in map_versions.values())
        print(f"节点命令版本: {map_versions}；Leader={str_leader}")

        if b_all_new:
            _run_cv45_cases(cluster, map_headers, str_leader, check)
            b_contract_executed = True
            # 契约用例内部会重启同一数据根并重新登录；后续低 CV 用例使用独立现场。
        else:
            b_contract_executed = False
            note_not_executed(
                "CV45 激活/重放/revision/单调标记/重启保持",
                f"主二进制上报 {map_versions}，未全部达到 CV45={k_cv45}；"
                "CV45 服务端集成尚未编译，本次只跑旧 CV 基线")
            _run_legacy_baseline(cluster, map_headers, str_leader, check)

        # 低 CV 成员：主二进制必须已全部 CV45，且显式提供真实旧二进制。
        if not b_all_new:
            note_not_executed("低 CV voter 阻止激活", "主二进制不是 CV45，无法观察 CV45 激活")
            note_not_executed("低 CV learner 阻止激活", "主二进制不是 CV45，无法观察 CV45 激活")
        elif path_lower is None:
            note_not_executed("低 CV voter 阻止激活", k_lower_cv_exit_reason)
            note_not_executed("低 CV learner 阻止激活", k_lower_cv_exit_reason)
        else:
            # 两套低 CV 现场各自独立；先收敛全 CV45 现场，避免同时跑多套进程。
            cluster.stop_all()
            cluster = None
            for fn_case, str_label in (
                    (_run_lower_cv_case, "低 CV voter 阻止激活"),
                    (_run_lower_cv_learner_case, "低 CV learner 阻止激活"),
            ):
                try:
                    str_result = fn_case(path_root, path_main, path_lower, check)
                    if str_result != "passed":
                        raise OutboxSmokeError(f"{str_label} 未返回 passed")
                except NotExecutedError as exc:
                    note_not_executed(str_label, str(exc))
                except OutboxSmokeError as exc:
                    print(f"FAIL {str_label}: {exc}")
                    v_failures.append(f"{str_label}: {exc}")

        if not b_contract_executed:
            print("NOTE: 本次没有产生 CV45 契约证据；旧 CV 基线只证明脚本/夹具可运行。")
        b_ok = not v_failures and not v_not_executed
        return 0 if b_ok else (1 if v_failures else 2)
    except OutboxSmokeError as exc:
        print(f"FAIL: {exc}")
        v_failures.append(str(exc))
        return 1
    except NotExecutedError as exc:
        print(f"NOT_EXECUTED: {exc}")
        v_not_executed.append(str(exc))
        return 1 if v_failures else 2
    except Exception as exc:  # noqa: BLE001 - 顶层兜底，保留现场
        print(f"FAIL: 未预期异常 {type(exc).__name__}: {exc}")
        traceback.print_exc()
        v_failures.append(f"{type(exc).__name__}: {exc}")
        return 1
    finally:
        if cluster is not None:
            try:
                cluster.stop_all()
            except Exception as exc:  # noqa: BLE001 - 清理不得掩盖原始失败
                print(f"WARN: 集群清理出错: {exc}")
        if v_failures and not args.keep:
            _retain_dir(path_root)
        elif not args.keep:
            shutil.rmtree(path_root, ignore_errors=True)
        if v_not_executed:
            print("NOT_EXECUTED 汇总：")
            for str_item in v_not_executed:
                print(f"- {str_item}")


if __name__ == "__main__":
    raise SystemExit(main())
