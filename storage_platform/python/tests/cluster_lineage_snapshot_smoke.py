#!/usr/bin/env python3
"""血缘既有事实 + 历史报告「随 Raft 快照安装恢复」冒烟（独立脚本，只验这一条路径）。

Leader 复审结论：本文件按复审意见修正，**始终未运行**（未跑脚本/测试/构建/集群）。
版本轨迹（均未进 git，故无 git blob diff，只能给可比哈希）：
  * cf87ccbcc018d71dd07ad1644cd0cfca737d82f4c58e69d951ef8180ac4a1a2b —— 首版（不可执行）
  * 540414f89c213b8bb3fc6ef31061125d57b2eb54ca88ec2f320efe038580ba7c —— 二审修正版
  * 本版：修 `transfer_manifest_path` 清单漏项、重启窗口独立偏移与 chunked/format2
    核验、并把全部结论口径收窄为"安装后既有事实仍可用，不证明来自快照"。

本阶段（Leader 指定）验一条，且**结论口径必须收窄**（见下"能/不能证明"）：

    follower（原盘）离线期间，多数派提交的**既有命令**使日志推进并被压缩；follower
    以同一 node_id/端口/**原盘**重启，Leader 侧出现对它的 InstallSnapshot **安装成功
    应答**，且重启后其**本地**仍能读到停机前已存在的血缘事实与固定历史报告（sha/分页/
    导出一致，精确证据可读）。

**本脚本能证明**：Follower 从"不干净状态"（离线期间落后的日志、被压缩边界越过）经
快照安装路径恢复，且其**本地**既有事实/报告可用（结果与停机前基线一致）。

**本脚本不能证明**（不得由本脚本的 PASS 推断）：
  * 那些事实/报告**来自快照**而不是日志补齐——目标事实在停机前已由全员（含 victim）
    持有，两者产生同一结果，脚本无法区分。
  * 补齐了**原本不存在**的本地值——victim 离线前就已有该事实，故"恢复出"不等于"补上"。
  要主张"快照包含它"，必须把选中的快照内容与目标 key / 报告引用直接绑定，或新增
  独立阶段先确证 victim 先前缺该值再合法准入；**本阶段刻意不扩大**，两者都不做。

显式**未验收**（不得据本脚本 PASS 视为通过，脚本结尾原样打印）：
  冲突决定 / generation / 配额（quota）/ pin（记录保留）、快照格式 3 专项、
  cutover 兼容、**离线期间的血缘新写**（cv11 的 voter+learner 提交门控在一员离线时
  不支持可靠新血缘写；这是后续"激活协议"验收的内容）、victim 为 Leader、
  victim 磁盘被清空。

判据（全部 PASS 才算通过；任一 FAIL / 工具不足 / 清理失败都以**非零**退出）：

  A. 独占目录 + 独占端口（按 `scripts/rebuild_empty_node_drill.py` 的 `free_ports`
     做法：全部 socket 一直持有到选完整组才关闭，再走一次 bind 探测）；三节点就绪，
     恰有一个 Leader，另两个明确不是 Leader。构建未链接 gRPC 时直接失败。
  B. **全员在线**时创建目标血缘事实（可产生确定关系的夹具，见"夹具"），导入
     SUCCEEDED，全部线程（voter+learner）水位一致并 >= 目标水位。**此时事实已在
     全部节点存在**（含随后被停的 victim）——这是 F/H 结论收窄的前提，不是漏洞。
  C. 同一（全员在线、全部追平的）时刻冻结历史报告基线：limit=1 翻完所有页，
     记录行数、逐类计数、逐行内容摘要（剔除动态 `availability_overlay`）、
     `report_sha256` 与 JSON/CSV 导出摘要。
  D. 停一个**非 Leader** 的 victim（保留原盘，目录内容必须逐项不变；不删 RocksDB）。
  E. 再用**既有、可在多数派提交、且不携带血缘副作用**的命令（`POST /v1/packages`：
     只写 package 正本 + 幂等记录，不触发 lineage 投影）制造日志缺口，直到 Leader
     出现**本次新增**的快照导出事件（`engine.raft_snapshot_file` /
     `engine.raft_snapshot`），且其 `index` 覆盖目标下界：
        下界 = max(捕获到的 Leader applied, 冻结历史报告时的 commit 水位)（须 > 0）
     并在重启前确认"发布/压缩覆盖下界"（导出后 applied 仍 >= 下界）。
  F. 重启 victim：**分别有界等待**（`--install-timeout`）本次重启之后、指定 peer 与
     index 达标的 `engine.raft_snapshot_installed_remote` 成功应答，以及
     （`--ready-timeout`）victim `/health/ready`=200。两者都在**同一次**重启窗口内
     读取，**不**要求契约未保证的先后顺序。victim 自己导出的 `engine.raft_snapshot*`
     （`node_id`=victim）单独列出并排除——本地自导不得冒充安装证据。
  G. 追平：victim applied_index >= max(安装的 snapshot_index, 冻结时的 commit 水位)
     且 > 0，并 >= Leader 当时 commit_index。
  H. victim **本地**核对**停机前既已存在**的血缘事实与报告：精确 evidence_id（按夹具
     期望的 record_type/record_id 定位，不挑第一条）GET 200；报告 `report_sha256`
     不变、分页行数/逐行摘要与基线一致、导出摘要一致；报告中按**完整 `ref`**（kind+id）
     **唯一**解析出 episode(E) 与 service(S) 的散列 `node_id`（业务 id 不等于 `node_id`），
     并存在一条 `type == "used_by_episode"`、`from_node_id == S`、`to_node_id == E`、
     `evidence_ids` 精确包含目标 evidence 的边（边字段是 `type`，无 `relation_type`）。
     导出按真实格式分开取：CSV 以**真实非空原字节** SHA-256（要求带固定表头），不做 JSON
     解析；JSON 仍严格解析信封并核对 `report.query_id` 与合法 `report_sha256`，摘要沿用
     "剔除动态 `availability_overlay`"语义。非 200/空体/形状不符一律失败。
     **口径**：这证明"同盘 follower 安装后既有事实与报告仍可用"，**不**证明来自快照。
  I. 条件结束时 victim 侧无快照恢复失败 / apply 停止 / append 落盘失败事件。

夹具（可产生**确定**关系；逐项已核对源码）：

  两条 `episode_summary`，payload 用 `deployment_ref.identity_status="verified"`
  （`src/engine/lineage_external.cpp:899-944`）：
    记录 1（目标事实）episode_id=E，绑定 service_run_id=S、release_id=R、
    release_sha256、identity_source="bound_runtime_session" →
    subject = episode(E)，边 `used_by_episode`：service(S) → episode(E)
    （注册表 `src/engine/lineage.cpp:546`：{service}→{episode}，IN/OUT，RECORD 身份）。
    记录 2（对端）episode_id=E、service_run_id=S、release_id=R、release_sha256 相同
    （**不带** identity_source，故只产生一条 `deployment_ref.identity_source` 缺口，
    不影响节点/边）→ 同一 service(S)、同一 episode(E) 被两条记录共同说明，
    使"边确实连到目标两端"可验证，而不是只信单条记录的声明。
  注意 `identity_status="not_applicable"` 的函数会**直接 return true**（不建边、不补
  缺口，`lineage_external.cpp:958`），因此旧设计里"用 not_applicable 再指望证据出现在
  边上"必然失败——本版不再使用它。

  证据定位（不挑第一条）：`GET /v1/lineage/imports/{id}/items` 里按
  `record_type == "episode_summary"` 且 `record_id == "<夹具 record_id>"` 精确匹配，
  必须**恰有一条**；分页报告里按 `nodes[].node_id` 与 `edges[].from_node_id /
  to_node_id` 精确断言目标两端与边。

上传与夹具来源（复用已实证路径，不重造裸上传路由）：
  优先 `sp_client.client.StorageClient.upload_file / create_package / create_version /
  set_manifest / publish_version` + `sp_client.manifest.build_manifest`（
  `python/tests/cluster_lineage_failover_smoke.py::_build_seed_package` 已实证的路径）。
  若 `sp_client` 不可导入（用户态未 `pip install -e .`），或 login 契约不接受
  `client: "program"`（需要 `edge_connect` 应答头）导致取证失败，则**非零退出并给出
  明确原因**（工具不足），绝不静默改用未实证的裸 HTTP 上传。

**本脚本不设置 `SNAPSHOT_SEND_FORMAT`**（保持默认 2，格式 3 专项不在本阶段验收）；
不设任何 failpoint、不伪造日志行或 fixture 证明。

读取界限（写进日志与断言说明）：
  * 引擎读路径带 `ensureFreshRead()`（`src/engine/distributed_engine.cpp:475-503`）：
    Leader 用当前任期 ReadIndex；Follower 先向 Leader 取已提交索引、再等本地状态机
    追平（最多 2s）。因此"在 victim 上读到"= **本地状态机已追平**，不是纯本地快照。
  * 阶段 B/C 一律经 **Leader** 读（权威提交水位）；阶段 H 在 **victim 本地**读，
    用来证明其本地恢复；两者只在 F/G 追平后对比，不允许用 Leader 的读值代替 victim 的。

日志证据（字段已核 `src/engine/raftnode_replication.cpp:809-812`、
`src/engine/raftnode_runtime.cpp:419` / `:459`）：
  * `engine.raft_snapshot_installed_remote`：`node_id`(Leader)、`peer`、`snapshot_index`、
    `chunked` —— 由 **Leader** 在收到对端安装成功应答时打印。
  * `engine.raft_snapshot_file` / `engine.raft_snapshot`：`node_id`、`index`、`term`
    （前者另有 `bytes`）—— 导出发布点，`index` 即被压缩的快照边界。
  * 本脚本只用**本次启动偏移之后**的日志行，绝不把历史行当本次证据。

下界与"压缩确实发生"（**间接**证据，如实标注）：`maybeSnapshot()` 在持 Raft 锁期间
导出（`src/engine/raftnode_runtime.cpp:274-420`），导出期间新 apply 批次取不到条目，
故"导出前后 applied 都 >= 下界"⇒ 该导出边界覆盖下界。事件本身不含"因果"字段，脚本只
断言 index 不等式，并在输出里写明是间接证明。"先证压缩、再重启"由 E 阶段顺序保证。

工具/协议不足（`ToolGap`）：日志事件缺 `index` / `snapshot_index`、读不到 applied
gauge、`sp_client` 不可用、victim 侧读不到证据等，一律**非零**退出并保留现场。

用法：

  SP_TEST_SERVER_BIN=<abs>/build-grpc/storage-server \\
      python3 python/tests/cluster_lineage_snapshot_smoke.py

  环境变量：`SP_TEST_SERVER_BIN`（**必需**：未设置或路径不可用一律非零，不做
  "缺失即 SKIP"的温和退化）；`SP_LINEAGE_SNAPSHOT_ROOT`（可选，必须为空或不存在）；
  `SP_LINEAGE_SNAPSHOT_KEEP=1` 保留全部日志与数据目录（默认成功才删自有临时目录）。
  参数：`--ready-timeout`(120) `--install-timeout`(120) `--fill-timeout`(180)
  `--catchup-timeout`(120)。

可选 `--atomic-outbox`（默认关闭，仍走原 cv11 启用请求体）：阶段B 显式携带
`atomic_outbox:true`，保存原激活响应与同一幂等键；阶段D 停 victim 后**仅在命令门控允许
时**尝试关闭 lineage 并推进 revision；阶段G 安装/追平后先确认 marker 已存在（缺失时
拒绝用重放补激活），再原键/原体重放、核对原响应，并用当前 revision 的 CAS 证明其未变。
此项只增加 feature marker/replay/revision 的安装后状态断言，不改变既有“事实/报告可能
来自日志补齐、不能证明来自快照”的结论。

清理：**只**通过本脚本自己 Popen 的句柄终止（`Cluster` 记录的 Popen，逐个 SIGTERM
并在超时后 SIGKILL，等待退出）。不扫描 `/proc`、不按命令行/环境变量匹配、不 kill 他人
进程。清理失败（进程在 SIGKILL 后仍存活 / 退出码非预期）→ 显式 FAIL、非零退出、
保留目录与日志，并打印残留 pid 供人工处理。

共用（非私有）helper，只列被真实复用的部分：
  * `sp_server.server_bin`：唯一二进制解析（`SP_TEST_SERVER_BIN` → `<repo>/build`）；
    本脚本把它包成"缺失或不可用即 exit 2"，不用它的 `SKIP` 分支。
  * `cluster_membership_smoke.Cluster`：节点目录/端口/子进程、`/metrics` gauge、按本次
    启动偏移读 JSON 日志行、`http_url`；以及常量 `k_nodes`/`k_project`/`k_token`/
    `k_cluster_id` 与 `_child_env`（`LD_LIBRARY_PATH` 补丁）。
  * `cluster_membership_smoke.http_request`：取证用的固定 HTTP 形状（含连接竞态重试）。
  * `scripts/rebuild_empty_node_drill.py::free_ports`：端口**整组持有**再关闭的做法。
刻意**不**作为依赖：`cluster_lineage_failover_smoke`（导入尚不稳定的重依赖；
其记录信封与状态口径仍作为语义参照）。未修改任何现有脚本/夹具/helper/生产代码。
"""

from __future__ import annotations

from pathlib import Path

import argparse
import hashlib
import importlib.util
import json
import os
import re
import secrets
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import time
import traceback
import urllib.error
import urllib.parse
import urllib.request
import uuid

# `python/tests` 是常规包时裸导入（`import sp_server`）需要本目录在 sys.path 上；
# pytest 的 conftest 会处理，脚本直接运行时由这里处理（与 cluster_* 脚本一致）。
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

import sp_server  # noqa: E402
import cluster_membership_smoke as cm  # noqa: E402

k_repo_root = Path(__file__).resolve().parents[2]

# ---------------------------------------------------------------------------
# 常量
# ---------------------------------------------------------------------------

k_event_snapshot_file = "engine.raft_snapshot_file"   # 引擎导出（发布点，含 index/term/bytes）
k_event_snapshot_json = "engine.raft_snapshot"        # 引擎导出（旧 JSON 正文路径，含 index/term）
k_event_snapshot_install = "engine.raft_snapshot_installed_remote"  # Leader 收到安装成功应答
k_snapshot_events = (k_event_snapshot_file, k_event_snapshot_json)
k_victim_forbidden_events = (
    "engine.raft_snapshot_restore_failed",
    "engine.raft_snapshot_install_corrupt",
    "engine.raft_snapshot_invalid",
    "engine.raft_snapshot_file_invalid",
    "engine.raft_snapshot_save_failed",
    "engine.raft_snapshot_conf_invalid",
    "engine.raft_snapshot_conf_missing",
    "engine.raft_apply_failed",
    "engine.raft_append_persist_failed",
)

k_page_row_keys = ("nodes", "edges", "gaps", "impacts")
k_page_meta_keys = ("query_id", "report_sha256", "as_of_registration_seq", "counts")
k_dynamic_overlay_key = "availability_overlay"
k_max_page_count = 512
k_terminal_states = ("SUCCEEDED", "PARTIAL", "FAILED", "CANCELED")
k_re_sha256 = re.compile(r"^[0-9a-f]{64}$")
k_re_evidence_id = re.compile(r"^[0-9a-f]{32}$")
# CSV 导出固定表头（`src/engine/engine_lineage.cpp:479-482` 的 kCsvHeader）。
k_csv_header = ("row_type,query_id,as_of_registration_seq,observed_at,entity_json,"
                "classification,training_basis,runtime_basis,is_inherited,path_json,"
                "evidence_ids_json,gap_codes_json,truncated,"
                "truncation_reasons_json")

# 快照阈值下限（config.cpp 的 envUint64 校验范围是 100..10000000）。
k_snapshot_threshold = "100"
k_snapshot_min_interval_ms = "1000"
# 只推送快照、复用默认发送格式；格式 3 专项不在本脚本验收范围，故**不**设 SNAPSHOT_SEND_FORMAT。
k_disable_unrelated_retention = {"ADMIN_RETENTION_ENABLED": "0",
                                 "ADMIN_AUDIT_RETENTION_DAYS": "0"}
# bounded 填充命令的条数上限（避免无限跑）。
k_fill_limit = 240

# 用户/账号（血缘管理面走账号会话）。
k_user_id = "e" * 32
k_username = "lineage-snapshot-admin"
k_password = "lineage-snapshot-pass"

k_headers: dict = {}


class SmokeFailure(RuntimeError):
    """断言失败（FAIL，非零退出）。"""


class ToolGap(SmokeFailure):
    """工具/协议不足（日志事件缺字段、HTTP 面缺能力、依赖不可用等），同样非零退出。"""


def say(str_line: str) -> None:
    print(str_line, flush=True)


def check(b_cond: bool, str_what: str) -> bool:
    """打印并返回结论；调用方**必须**处理返回值（PASS 不代表后续可继续）。"""
    say(("PASS " if b_cond else "FAIL ") + str_what)
    return bool(b_cond)


def check_or_raise(b_cond: bool, str_what: str, str_reason: str) -> None:
    if not check(b_cond, str_what):
        raise SmokeFailure(str_reason)


def fact(str_what: str) -> None:
    say("  · " + str_what)


# ---------------------------------------------------------------------------
# 小工具
# ---------------------------------------------------------------------------


def is_uint(value) -> bool:
    return isinstance(value, int) and not isinstance(value, bool) and value >= 0


def is_sha256(value) -> bool:
    return isinstance(value, str) and bool(k_re_sha256.match(value))


def is_evidence_id(value) -> bool:
    return isinstance(value, str) and bool(k_re_evidence_id.match(value))


def jcs(obj) -> str:
    """RFC 8785 子集：无空白、键按 UTF-16 码元排序、数字原样输出（服务端回显不清洗）。"""
    if obj is None:
        return "null"
    if obj is True:
        return "true"
    if obj is False:
        return "false"
    if isinstance(obj, (int, float)):
        if isinstance(obj, float) and obj != obj:
            raise SmokeFailure("报告出现 NaN，无法规范化")
        return json.dumps(obj, allow_nan=False)
    if isinstance(obj, str):
        return json.dumps(obj, ensure_ascii=False)
    if isinstance(obj, (list, tuple)):
        return "[" + ",".join(jcs(v) for v in obj) + "]"
    if isinstance(obj, dict):
        v_items = list(obj.items())
        v_items.sort(key=lambda kv: str(kv[0]).encode("utf-16-be"))
        return "{" + ",".join(jcs(k) + ":" + jcs(v) for k, v in v_items) + "}"
    raise SmokeFailure(f"不支持的 JSON 类型 {type(obj)}\n")


def strip_overlay(obj):
    """递归剔除动态 `availability_overlay`（含每次读取都会变的 `checked_at`）。"""
    if isinstance(obj, dict):
        return {k: strip_overlay(v) for k, v in obj.items() if k != k_dynamic_overlay_key}
    if isinstance(obj, list):
        return [strip_overlay(v) for v in obj]
    return obj


def digest(obj) -> str:
    return hashlib.sha256(jcs(strip_overlay(obj)).encode()).hexdigest()


def read_log_bytes(path_log: Path) -> bytes:
    try:
        return path_log.read_bytes()
    except OSError:
        return b""


def parse_log_lines(by_blob: bytes) -> list[dict]:
    v_out = []
    for str_line in by_blob.decode("utf-8", errors="replace").splitlines():
        str_line = str_line.strip()
        if not str_line.startswith("{"):
            continue  # 偏移可能落在某行中间：只接受能整体解析的完整 JSON 行。
        try:
            js = json.loads(str_line)
        except json.JSONDecodeError:
            continue
        if isinstance(js, dict):
            v_out.append(js)
    return v_out


def new_log_events(str_root: str, str_node: str, n_offset: int) -> list[dict]:
    """节点日志自 `n_offset` 起新增的 JSON 行（只允许这些行当作本次证据）。"""
    by_new = read_log_bytes(Path(str_root) / f"{str_node}.log")[n_offset:]
    return parse_log_lines(by_new)


def snapshot_boundary_of(js: dict):
    """快照导出事件的边界（`index`）；缺失或类型不对返回 None（调用方判 ToolGap）。"""
    if js.get("event") not in k_snapshot_events:
        return None
    n_index = js.get("index")
    return n_index if is_uint(n_index) else None


def http(str_method: str, str_url: str, js_body=None, map_headers=None, timeout: float = 30.0,
         raw: bytes | None = None,
         b_binary: bool = False) -> tuple[int, object]:
    """独立 HTTP：连接级错误在 10s 窗口内重试，超时返回 -1（不抛）。

    入参与出参是两个**互不重叠**的开关，避免混淆：
      * `raw`：**请求体**原字节（上传分片）。
      * `b_binary`：**响应**按原字节返回（`bytes`，不做 JSON 解析）。用于 CSV 导出这类
        非 JSON 正文；空正文保持空 `bytes`，不替换成 `{}`。
    非二进制时保持既有约定：2xx 且正文非空 → 解析后的 JSON；错误状态与非 JSON 正文 →
    `{...}` 字典（失败分支仍可能解析成 JSON），绝不把错误状态当作成功。
    """
    by_data = raw if raw is not None else (
        json.dumps(js_body).encode() if js_body is not None else None)
    map_h = dict(map_headers or {})
    if by_data is not None and raw is None:
        map_h["Content-Type"] = "application/json"
    req = urllib.request.Request(str_url, data=by_data, method=str_method, headers=map_h)
    tp_deadline = time.monotonic() + 10.0
    while True:
        try:
            with urllib.request.urlopen(req, timeout=timeout) as res:
                by_out = res.read()
                if b_binary:
                    return res.status, by_out
                return res.status, (json.loads(by_out) if by_out else {})
        except urllib.error.HTTPError as exc:
            by_out = exc.read()
            if b_binary:
                return exc.code, by_out
            try:
                return exc.code, json.loads(by_out)
            except Exception:
                return exc.code, {"raw": by_out.decode(errors="replace")}
        except (urllib.error.URLError, ConnectionError, socket.timeout, TimeoutError) as exc:
            if time.monotonic() >= tp_deadline:
                return -1, (b"" if b_binary else {"error": f"{type(exc).__name__}: {exc}"})
            time.sleep(0.1)


def load_free_ports():
    """复用 `scripts/rebuild_empty_node_drill.py::free_ports`（整组持有后才关闭）。"""
    path_module = k_repo_root / "scripts" / "rebuild_empty_node_drill.py"
    if not path_module.is_file():
        raise ToolGap(f"找不到端口 helper 来源：{path_module}")
    spec = importlib.util.spec_from_file_location("rebuild_empty_node_drill", path_module)
    if spec is None or spec.loader is None:
        raise ToolGap(f"无法加载 {path_module}")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    fn_free_ports = getattr(module, "free_ports", None)
    if not callable(fn_free_ports):
        raise ToolGap(f"{path_module} 未提供 free_ports")
    return fn_free_ports


def port_is_free(n_port: int) -> bool:
    """整组选好后再做一次探测：探测失败即重新分配（不是"任意端口都行"）。"""
    with socket.socket() as sock_probe:
        sock_probe.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        try:
            sock_probe.bind(("127.0.0.1", n_port))
            return True
        except OSError:
            return False


# ---------------------------------------------------------------------------
# 现场
# ---------------------------------------------------------------------------


def cluster_env() -> dict:
    return {
        "SNAPSHOT_THRESHOLD": k_snapshot_threshold,
        "SNAPSHOT_MIN_INTERVAL_MS": k_snapshot_min_interval_ms,
        # 无关的保留期回收（adminop/admin_audit）关闭：与血缘无关，只制造噪声。
        **k_disable_unrelated_retention,
    }


def new_cluster(str_root: str, path_bin: Path):
    """独占端口：`free_ports` 整组持有 → 关闭 → bind 探测；不通过则整组重选。"""
    fn_free_ports = load_free_ports()
    for _ in range(20):
        cluster = cm.Cluster(str_root, path_bin, cluster_env())
        # Cluster 构造时的端口只是占位：这里整组重选并覆盖，保证 RPC/HTTP 互不相同。
        v_ports = list(fn_free_ports(2 * len(cm.k_nodes)))
        if len(set(v_ports)) != len(v_ports):
            continue
        if not all(port_is_free(p) for p in v_ports):
            continue
        cluster.m_map_rpc = dict(zip(cm.k_nodes, v_ports[:len(cm.k_nodes)]))
        cluster.m_map_http = dict(zip(cm.k_nodes, v_ports[len(cm.k_nodes):]))
        return cluster
    raise SmokeFailure("连续 20 次都没拿到互不相同且空闲的整组端口")


def bootstrap_project_and_token(cluster) -> None:
    cluster.m_path_root.mkdir(parents=True, exist_ok=True)
    for str_node in cm.k_nodes:
        cluster.m_map_root[str_node].mkdir(parents=True, exist_ok=True)
        env = cm._child_env({"STORAGE_ROOT": str(cluster.m_map_root[str_node]),
                             "SP_BOOTSTRAP_TOKEN": cm.k_token})
        for v_argv in (["bootstrap-project", "lineage-snapshot", "--id", cm.k_project],
                       ["bootstrap-token", cm.k_project, "--write"]):
            res = subprocess.run([str(cluster.m_path_bin), *v_argv], env=env,
                                 capture_output=True, text=True)
            if res.returncode != 0:
                raise SmokeFailure(f"{str_node} {' '.join(v_argv)} 失败：{res.stderr.strip()}")


def bootstrap_user(cluster) -> None:
    """用户/授权只入队一次，由 Raft 复制到全部节点。"""
    str_node = cm.k_nodes[0]
    env = cm._child_env({"STORAGE_ROOT": str(cluster.m_map_root[str_node]),
                         "SP_BOOTSTRAP_TOKEN": cm.k_token})
    res = subprocess.run([str(cluster.m_path_bin), "bootstrap-user", k_username,
                          "--project", cm.k_project, "--write", "--admin",
                          "--id", k_user_id],
                         env=env, input=(k_password + "\n").encode(), capture_output=True)
    if res.returncode != 0:
        raise SmokeFailure("bootstrap-user 失败："
                           f"{res.stderr.decode(errors='replace').strip()}")


def login(cluster, str_node: str) -> dict:
    st, js = http("POST", cluster.http_url(str_node, "/v1/auth/login"),
                  {"username": k_username, "password": k_password, "client": "program"},
                  timeout=15)
    if st != 200 or not isinstance(js, dict) or not js.get("session_token"):
        raise ToolGap(f"账号会话登录失败 {st}: {js!r}（血缘管理面需要账号会话；"
                      "若契约要求 edge_connect 应答头，本脚本不伪造该头，按工具不足处理）")
    return {"Authorization": "Bearer " + js["session_token"], "X-Project-ID": cm.k_project}


def select_project(cluster, str_node: str) -> None:
    """为按会话当前项目收窄的 lineage 路由显式选项目；失败即失败，不伪造项目视图。"""
    st, js = http("POST", cluster.http_url(str_node, "/v1/auth/project"),
                  {"project_id": cm.k_project}, map_headers=k_headers, timeout=15)
    if (st != 200 or not isinstance(js, dict) or
            js.get("current_project_id") != cm.k_project):
        raise SmokeFailure(f"选择项目失败 {st}: {_brief_err(js)}")


def feature_write(cluster, str_node: str, js_body: dict, str_key: str,
                  n_timeout: float = 20.0) -> tuple[int, object]:
    """管理端 feature CAS 写；调用方必须自己处理状态码/错误码。"""
    return http("POST", cluster.http_url(str_node, "/v1/admin/features/lineage"),
                js_body, {**k_headers, "Idempotency-Key": str_key},
                timeout=n_timeout)


def enable_lineage(cluster, str_node: str, b_atomic_outbox: bool = False) -> dict:
    """血缘功能只启用一次（重复 POST 会因 revision 冲突 409）。

    ``b_atomic_outbox`` 为真时显式携带 ``atomic_outbox:true``，并返回原请求/响应/幂等键，
    供后续安装/追平阶段原样重放；默认路径的请求体与旧行为逐字节一致。
    """
    js_body = {"enabled": True, "expected_revision": 0}
    if b_atomic_outbox:
        js_body["atomic_outbox"] = True
    str_key = f"snap-enable-{uuid.uuid4().hex}"
    st, js = feature_write(cluster, str_node, js_body, str_key)
    if st != 200:
        raise SmokeFailure(f"启用血缘失败 {st}: {_brief_err(js)}")
    if (not isinstance(js, dict) or js.get("enabled") is not True or
            not is_uint(js.get("revision"))):
        raise SmokeFailure(f"启用血缘响应形状非法: {js!r}")
    return {"key": str_key, "body": js_body, "response": js}


def leader_of(cluster, v_nodes: list[str]) -> str:
    v_leaders = [str_node for str_node in v_nodes
                 if cluster.metrics(str_node).get("sp_raft_is_leader") == 1]
    return v_leaders[0] if len(v_leaders) == 1 else ""


def wait_single_leader(cluster, v_nodes: list[str], n_timeout: float) -> str:
    tp_deadline = time.monotonic() + n_timeout
    while time.monotonic() < tp_deadline:
        str_leader = leader_of(cluster, v_nodes)
        if str_leader:
            return str_leader
        time.sleep(0.5)
    return ""


def raft_gauge(cluster, str_node: str, str_gauge: str):
    value = cluster.metrics(str_node).get(str_gauge)
    return int(value) if isinstance(value, float) else None


def refreshed_gauge(cluster, str_node: str, str_gauge: str):
    """gauge 由网关维护循环按 METRICS_REFRESH_SECONDS（默认 5s，本脚本不覆盖）刷新；
    跨一个刷新窗口再读一次取较大值，避免读到上一轮的空值/旧值。"""
    n_first = raft_gauge(cluster, str_node, str_gauge)
    time.sleep(2.5)
    n_second = raft_gauge(cluster, str_node, str_gauge)
    v_vals = [v for v in (n_first, n_second) if v is not None]
    return max(v_vals) if v_vals else None


def log_offset(cluster, str_node: str) -> int:
    path_log = cluster.m_path_root / f"{str_node}.log"
    return path_log.stat().st_size if path_log.exists() else 0


# ---------------------------------------------------------------------------
# 血缘：夹具（StorageClient）+ 导入 / 报告 / 证据
# ---------------------------------------------------------------------------


def load_storage_client():
    """优先复用已实证的 SDK 上传路径；不可用则按工具不足处理（不重造裸上传路由）。"""
    try:
        from sp_client.client import StorageClient  # noqa: PLC0415
        from sp_client.manifest import build_manifest  # noqa: PLC0415
    except ImportError as exc:
        raise ToolGap(
            f"无法导入 sp_client（{exc}）。上传/建包请先 `python3 -m pip install -e .`；"
            "本脚本不提供未实证的裸 HTTP 上传替代路径") from exc
    return StorageClient, build_manifest


def build_fixture_files(str_tag: str) -> dict:
    """构造两条 `episode_summary`（见模块"夹具"）：目标记录建边，对端记录确认同一两端。"""
    str_service_run = f"svcrun-{str_tag}"
    str_release = f"rel-{str_tag}"
    str_release_sha = hashlib.sha256(f"release-{str_tag}".encode()).hexdigest()
    str_episode = f"robot/{str_tag}/attempt-001"

    js_target = {"schema_version": 1, "episode_id": str_episode, "robot_id": "robot-007",
                 "recording_status": "saved",
                 "deployment_ref": {"identity_status": "verified",
                                    "service_run_id": str_service_run,
                                    "release_id": str_release,
                                    "release_sha256": str_release_sha,
                                    "identity_source": "bound_runtime_session"}}
    js_peer = {"schema_version": 1, "episode_id": str_episode, "robot_id": "robot-007",
               "recording_status": "saved",
               "deployment_ref": {"identity_status": "verified",
                                  "service_run_id": str_service_run,
                                  "release_id": str_release,
                                  "release_sha256": str_release_sha}}
    map_files = {"records/target.jsonl": js_target, "records/peer.jsonl": js_peer}
    map_bytes = {str_path: (json.dumps(js, ensure_ascii=False) + "\n").encode()
                 for str_path, js in map_files.items()}
    str_new_record_id = f"{str_episode}/{str_tag}/summary/target"
    str_peer_record_id = f"{str_episode}/{str_tag}/summary/peer"
    v_records = [
        {"record_type": "episode_summary", "payload_schema_version": 1,
         "record_id": str_new_record_id,
         "producer": {"component": "robot_007/collector", "version": "collector-1"},
         "occurred_at": "2026-11-18T00:00:01Z", "event_seq": 1,
         "source": {"path": "records/target.jsonl",
                    "sha256": hashlib.sha256(map_bytes["records/target.jsonl"]).hexdigest(),
                    "locator": {"kind": "jsonl_line", "value": 1}},
         "correction": None},
        {"record_type": "episode_summary", "payload_schema_version": 1,
         "record_id": str_peer_record_id,
         "producer": {"component": "robot_007/collector", "version": "collector-1"},
         "occurred_at": "2026-11-18T00:00:02Z", "event_seq": 2,
         "source": {"path": "records/peer.jsonl",
                    "sha256": hashlib.sha256(map_bytes["records/peer.jsonl"]).hexdigest(),
                    "locator": {"kind": "jsonl_line", "value": 1}},
         "correction": None},
    ]
    js_index = {"schema_version": 1, "transfer_id": f"transfer-{str_tag}",
                "created_at": "2026-11-18T00:00:00Z", "records": v_records}
    by_index = json.dumps(js_index, ensure_ascii=False).encode()
    js_manifest = {"schema_version": 1, "transfer_id": f"transfer-{str_tag}",
                   "created_at": "2026-11-18T00:00:00Z",
                   "files": [{"path": str_path, "size_bytes": len(by_data),
                              "sha256": hashlib.sha256(by_data).hexdigest()}
                             for str_path, by_data in map_bytes.items()]
                   + [{"path": "lineage-index.json", "size_bytes": len(by_index),
                       "sha256": hashlib.sha256(by_index).hexdigest()}],
                   "external_refs": []}
    by_manifest = json.dumps(js_manifest, ensure_ascii=False).encode()
    return {"map_bytes": map_bytes, "by_index": by_index, "by_manifest": by_manifest,
            "target_record_id": str_new_record_id, "peer_record_id": str_peer_record_id,
            "service_run_id": str_service_run, "release_id": str_release,
            "episode_id": str_episode}


def seed_fixture_import(cluster, str_node: str, str_token: str, str_tag: str) -> dict:
    """经 StorageClient 上传夹具并提交血缘导入；返回 task/items/夹具描述。"""
    StorageClient, build_manifest = load_storage_client()
    js_fixture = build_fixture_files(str_tag)
    path_tmp = cluster.m_path_root / f"fixture-{str_tag}"
    (path_tmp / "records").mkdir(parents=True, exist_ok=True)
    for str_path, by_data in js_fixture["map_bytes"].items():
        path_file = path_tmp / str_path
        path_file.write_bytes(by_data)
    (path_tmp / "lineage-index.json").write_bytes(js_fixture["by_index"])
    (path_tmp / "manifest.json").write_bytes(js_fixture["by_manifest"])
    v_upload: dict[str, str] = {}
    with StorageClient(f"http://127.0.0.1:{cluster.m_map_http[str_node]}", str_token,
                       str_project=cm.k_project) as client:
        client.select_project(cm.k_project)
        # 交接清单本身也必须上传并进入版本清单：引擎在
        # `src/engine/engine_lineage.cpp:3045-3052` 按 `transfer_manifest_path` 在
        # `entries` 里精确查找，缺条目即 `lineage_invalid_index`（源版本缺少索引或交接清单
        # 条目）。`lineage-index.json` 与 `manifest.json` 都是 auxiliary。
        for str_path in list(js_fixture["map_bytes"]) + ["lineage-index.json", "manifest.json"]:
            v_upload[str_path] = client.upload_file(path_tmp / str_path).str_blob_id
        pkg = client.create_package()
        ver = client.create_version(pkg.str_package_id, 0, opt_note=f"snapshot fixture {str_tag}")
        pkg_manifest = build_manifest(
            [{"path": str_path, "role": "raw" if str_path.startswith("records/") else "auxiliary",
              "blob_id": str_blob} for str_path, str_blob in v_upload.items()],
            opt_device="robot-lineage", opt_task="snapshot")
        res = client.set_manifest(pkg.str_package_id, ver.n_version, pkg_manifest)
        client.publish_version(pkg.str_package_id, ver.n_version, res.str_manifest_digest)
    # 上传/清单条目的自检：两条索引类文件都必须有 blob 且出现在版本清单里，否则导入必然
    # 在引擎侧被拒（fail-fast，避免把"清单漏项"误读成血缘缺陷）。
    for str_need in ("lineage-index.json", "manifest.json"):
        if str_need not in v_upload:
            raise SmokeFailure(f"夹具自检失败：{str_need} 未上传")
        if not any(js_entry.get("path") == str_need
                   for js_entry in (pkg_manifest.get("entries") or [])):
            raise SmokeFailure(f"夹具自检失败：{str_need} 未进入版本清单 entries")
    fact(f"夹具版本清单含 {sorted(v_upload)}")
    map_h = {"Authorization": f"Bearer {str_token}", "X-Project-ID": cm.k_project}
    js_body = {"source_ref": {"package_id": pkg.str_package_id, "version": ver.n_version,
                              "manifest_digest": res.str_manifest_digest},
               "index_path": "lineage-index.json",
               "index_sha256": hashlib.sha256(js_fixture["by_index"]).hexdigest(),
               "transfer_manifest_path": "manifest.json",
               "transfer_manifest_sha256": hashlib.sha256(js_fixture["by_manifest"]).hexdigest(),
               "transfer_id": f"transfer-{str_tag}"}
    st, js_task = http("POST", cluster.http_url(str_node, "/v1/lineage/imports"), js_body,
                       {**map_h, "Idempotency-Key": f"snap-{str_tag}-import"}, timeout=30)
    if st != 202:
        raise SmokeFailure(f"创建血缘导入失败 {st}: {js_task!r}")
    str_import_id = js_task.get("import_id")
    if not isinstance(str_import_id, str) or not str_import_id:
        raise SmokeFailure(f"创建导入响应缺少 import_id: {js_task!r}")
    js_task, v_items = assert_import_succeeded(cluster, str_node, map_h, str_import_id)
    js_fixture.update({"task": js_task, "items": v_items, "headers": map_h})
    return js_fixture


def poll_import(cluster, str_node: str, map_h: dict, str_import_id: str,
                n_timeout: float = 120.0) -> dict:
    tp_deadline = time.monotonic() + n_timeout
    js_last: dict = {}
    while time.monotonic() < tp_deadline:
        st, js_last = http("GET",
                           cluster.http_url(str_node, f"/v1/lineage/imports/{str_import_id}"),
                           map_headers=map_h, timeout=10)
        if st == 200 and isinstance(js_last, dict) and js_last.get("state") in k_terminal_states:
            return js_last
        time.sleep(0.3)
    raise SmokeFailure(f"导入 {str_import_id} 在 {n_timeout:g}s 内未到终态；最后一次 {js_last!r}")


def assert_import_succeeded(cluster, str_node: str, map_h: dict,
                            str_import_id: str) -> tuple[dict, list[dict]]:
    js_task = poll_import(cluster, str_node, map_h, str_import_id)
    if js_task.get("state") != "SUCCEEDED":
        raise SmokeFailure(f"导入 {str_import_id} 终态 {js_task.get('state')!r}"
                           f"（要求 SUCCEEDED）: {js_task!r}")
    st, js_items = http("GET",
                        cluster.http_url(str_node,
                                         f"/v1/lineage/imports/{str_import_id}/items"),
                        map_headers=map_h, timeout=10)
    if st != 200:
        raise SmokeFailure(f"导入 items 读取失败 {st}: {js_items!r}")
    v_items = js_items.get("items") if isinstance(js_items, dict) else None
    if not isinstance(v_items, list) or not v_items:
        raise SmokeFailure(f"导入 {str_import_id} 的 items 为空: {js_items!r}")
    for n_index, js_item in enumerate(v_items):
        if not isinstance(js_item, dict):
            raise SmokeFailure(f"items[{n_index}] 不是对象")
        if not is_sha256(js_item.get("record_sha256")):
            raise SmokeFailure(f"items[{n_index}].record_sha256 非法: "
                               f"{js_item.get('record_sha256')!r}")
        if not is_evidence_id(js_item.get("evidence_id")):
            raise SmokeFailure(f"items[{n_index}].evidence_id 非法: "
                               f"{js_item.get('evidence_id')!r}")
    return js_task, v_items


def evidence_by_exact_record(v_items: list[dict], str_record_type: str,
                             str_record_id: str) -> dict:
    """按 record_type + record_id **精确**定位证据；必须恰有一条（不挑第一条）。"""
    v_hits = [js_item for js_item in v_items
              if js_item.get("record_type") == str_record_type
              and js_item.get("record_id") == str_record_id]
    if len(v_hits) != 1:
        raise SmokeFailure(
            f"夹具证据定位失败：record_type={str_record_type!r} record_id={str_record_id!r} "
            f"命中 {len(v_hits)} 条（要求恰好 1 条）；items 摘要="
            f"{[(i.get('record_type'), i.get('record_id')) for i in v_items]}")
    js_hit = v_hits[0]
    if not is_evidence_id(js_hit.get("evidence_id")):
        raise SmokeFailure(f"目标 evidence_id 非法: {js_hit.get('evidence_id')!r}")
    return js_hit


def assert_evidence_readable(cluster, str_node: str, str_evidence: str,
                             str_expect_sha: str, str_label: str) -> None:
    st, js_ev = http("GET", cluster.http_url(str_node, f"/v1/lineage/evidence/{str_evidence}"),
                     map_headers=k_headers, timeout=15)
    if st != 200:
        raise SmokeFailure(f"{str_label}：evidence {str_evidence} 在 {str_node} 上 GET {st}:"
                           f" {js_ev!r}")
    if not isinstance(js_ev, dict) or js_ev.get("evidence_id") != str_evidence:
        raise SmokeFailure(f"{str_label}：evidence {str_evidence} 响应身份不符: {js_ev!r}")
    if js_ev.get("record_sha256") != str_expect_sha:
        raise SmokeFailure(f"{str_label}：evidence {str_evidence} 的 record_sha256 不一致")


def capability_seq(cluster, str_node: str) -> int:
    st, js = http("GET", cluster.http_url(str_node, "/v1/lineage/capability"),
                  map_headers=k_headers, timeout=10)
    if st != 200 or not isinstance(js, dict) or not is_uint(js.get("registration_seq")):
        raise SmokeFailure(f"{str_node} capability 读取失败 {st}: {js!r}")
    return int(js["registration_seq"])


def capability_state(cluster, str_node: str, str_label: str) -> dict:
    """读取 optional atomic-outbox 所需的开关/标记/水位；标记缺失保留 None。"""
    st, js = http("GET", cluster.http_url(str_node, "/v1/lineage/capability"),
                  map_headers=k_headers, timeout=10)
    if st != 200 or not isinstance(js, dict):
        raise SmokeFailure(f"{str_label}: capability 读取失败 {st}: {_brief_err(js)}")
    if not isinstance(js.get("enabled"), bool):
        raise SmokeFailure(f"{str_label}: capability.enabled 非布尔: {js!r}")
    if not is_uint(js.get("registration_seq")):
        raise SmokeFailure(f"{str_label}: capability.registration_seq 非非负整数: {js!r}")
    js_out = dict(js)
    if "atomic_outbox" in js and not isinstance(js["atomic_outbox"], bool):
        raise SmokeFailure(f"{str_label}: capability.atomic_outbox 非布尔: {js!r}")
    return js_out


def wait_seq_floor_all(cluster, v_nodes: list[str], n_floor: int,
                       n_timeout: float = 120.0) -> dict:
    """等**全部**线程（voter+learner）水位一致且 >= n_floor。"""
    tp_deadline = time.monotonic() + n_timeout
    str_last = "未轮询"
    while time.monotonic() < tp_deadline:
        map_seq = {str_node: capability_seq(cluster, str_node) for str_node in v_nodes}
        if len(set(map_seq.values())) != 1:
            str_last = f"水位不一致 {map_seq}"
        elif next(iter(map_seq.values())) < n_floor:
            str_last = f"水位 {next(iter(map_seq.values()))} < 下限 {n_floor}"
        else:
            return map_seq
        time.sleep(0.3)
    raise SmokeFailure(f"等待 {v_nodes} 水位 >= {n_floor} 超时：{str_last}")


def read_all_pages(cluster, str_node: str, str_query_id: str, n_limit: int) -> tuple[dict, dict]:
    """按 limit 翻完报告所有页；返回 ({key: [行…]}, 首页元数据)。

    游标规则取服务端 `buildPage` 的偏移算术（`src/engine/engine_lineage.cpp:393-438`）：
    cursor 是四集合拼接后的绝对偏移，`next_cursor == offset + 本页行数`，末页收口到
    counts 之和。任一页失败/形状不对/游标不前进都抛错——不把"读了首页"当完整。
    """
    if not is_uint(n_limit) or n_limit < 1:
        raise SmokeFailure(f"limit 非法: {n_limit!r}")
    map_rows = {str_key: [] for str_key in k_page_row_keys}
    js_meta = None
    str_cursor = ""
    n_offset = 0
    for n_page in range(k_max_page_count):
        str_path = f"/v1/lineage/queries/{str_query_id}?limit={n_limit}"
        if str_cursor:
            str_path += "&cursor=" + urllib.parse.quote(str_cursor, safe="")
        st, js_page = http("GET", cluster.http_url(str_node, str_path),
                           map_headers=k_headers, timeout=15)
        if st != 200 or not isinstance(js_page, dict):
            raise SmokeFailure(f"{str_node}: 报告第 {n_page} 页读取失败 {st}: {js_page!r}")
        if js_page.get("query_id") != str_query_id:
            raise SmokeFailure(f"{str_node}: 第 {n_page} 页 query_id 漂移:"
                               f" {js_page.get('query_id')!r}")
        if js_meta is None:
            js_meta = {key: js_page.get(key) for key in k_page_meta_keys}
            if not is_sha256(js_meta["report_sha256"]):
                raise SmokeFailure(f"{str_node}: 首页 report_sha256 非法 {js_meta!r}")
            if not is_uint(js_meta["as_of_registration_seq"]):
                raise SmokeFailure(f"{str_node}: 首页 as_of_registration_seq 非法 {js_meta!r}")
            js_counts = js_meta.get("counts")
            if not isinstance(js_counts, dict) or not all(
                    is_uint(js_counts.get(key)) for key in k_page_row_keys):
                raise SmokeFailure(f"{str_node}: 首页 counts 非法 {js_meta!r}")
        else:
            for str_key in ("report_sha256", "as_of_registration_seq", "counts"):
                if js_page.get(str_key) != js_meta[str_key]:
                    raise SmokeFailure(f"{str_node}: 第 {n_page} 页 {str_key} 与首页不一致")
        n_page_rows = 0
        for str_key in k_page_row_keys:
            v_part = js_page.get(str_key)
            if not isinstance(v_part, list):
                raise SmokeFailure(f"{str_node}: 第 {n_page} 页缺少数组 {str_key}")
            for js_row in v_part:
                if not isinstance(js_row, dict):
                    raise SmokeFailure(f"{str_node}: 第 {n_page} 页 {str_key} 行不是对象")
                map_rows[str_key].append(js_row)
                n_page_rows += 1
        b_has_next = js_page.get("has_next_page")
        if not isinstance(b_has_next, bool):
            raise SmokeFailure(f"{str_node}: 第 {n_page} 页 has_next_page 非布尔")
        if b_has_next:
            js_next = js_page.get("next_cursor")
            if not isinstance(js_next, str) or not js_next.isdigit():
                raise SmokeFailure(f"{str_node}: 第 {n_page} 页 next_cursor 非法: {js_next!r}")
            n_next = int(js_next)
            if n_page_rows == 0 or n_next != n_offset + n_page_rows:
                raise SmokeFailure(f"{str_node}: 第 {n_page} 页游标步长不符：offset={n_offset} "
                                   f"本页 {n_page_rows} 行 next_cursor={n_next}")
            n_offset = n_next
            str_cursor = js_next
            continue
        if js_page.get("next_cursor") is not None:
            raise SmokeFailure(f"{str_node}: 末页 next_cursor 必须为 null")
        n_total_rows = sum(len(map_rows[key]) for key in k_page_row_keys)
        n_total_counts = sum(int(js_meta["counts"][key]) for key in k_page_row_keys)
        if n_total_rows != n_total_counts:
            raise SmokeFailure(f"{str_node}: 翻页收口失败：{n_total_rows} 行 != counts 之和 "
                               f"{n_total_counts}")
        return map_rows, js_meta
    raise SmokeFailure(f"{str_node}: 翻页超过 {k_max_page_count} 页仍未到终页")


def page_digests(map_rows: dict) -> dict:
    return {key: [digest(js_row) for js_row in map_rows[key]] for key in k_page_row_keys}


def page_shape(map_rows: dict) -> dict:
    return {key: len(map_rows[key]) for key in k_page_row_keys}


def create_trace_report(cluster, str_node: str, js_root: dict) -> dict:
    """POST /v1/lineage/trace 并拉完全部页，返回合并视图。"""
    st, js_first = http("POST", cluster.http_url(str_node, "/v1/lineage/trace"),
                        {"root": js_root},
                        {**k_headers, "Idempotency-Key": f"snap-trace-{uuid.uuid4().hex}"},
                        timeout=30)
    if st != 200 or not isinstance(js_first, dict):
        raise SmokeFailure(f"trace 查询失败 {st}: {js_first!r}")
    str_query_id = js_first.get("query_id")
    if not isinstance(str_query_id, str) or not str_query_id:
        raise SmokeFailure(f"trace 响应缺少 query_id: {js_first!r}")
    map_rows, js_meta = read_all_pages(cluster, str_node, str_query_id, 50)
    js_view = dict(js_first)
    for key in k_page_row_keys:
        js_view[key] = map_rows[key]
    js_view["counts"] = js_meta["counts"]
    js_view["report_sha256"] = js_meta["report_sha256"]
    js_view["as_of_registration_seq"] = js_meta["as_of_registration_seq"]
    return js_view


def _export_url(cluster, str_node: str, str_query_id: str, str_format: str) -> str:
    return cluster.http_url(str_node, f"/v1/lineage/queries/{str_query_id}"
                                       f"/export?format={str_format}")


def _brief_err(js_err) -> str:
    """错误摘要：只保留状态码与错误码/消息，不打印任何凭据或整包正文。"""
    if not isinstance(js_err, dict):
        return type(js_err).__name__
    js_error = js_err.get("error")
    if isinstance(js_error, dict):
        return f"code={js_error.get('code')!r} message={js_error.get('message')!r}"
    if isinstance(js_error, str):
        return f"error={js_error!r}"
    return f"keys={sorted(js_err)[:6]}"


def _error_code(js_err) -> str:
    if not isinstance(js_err, dict):
        return ""
    js_error = js_err.get("error")
    if not isinstance(js_error, dict):
        return ""
    str_code = js_error.get("code")
    return str_code if isinstance(str_code, str) else ""


def fetch_export(cluster, str_node: str, str_query_id: str, str_format: str) -> str:
    """读取固定报告导出并返回其**内容摘要**；按真实格式分别处理，绝不互相冒充。

    * `csv`：正文是 `text/csv`（`engine_lineage.cpp:2874/2938`），按**原字节**取
      SHA-256；必须是真实非空正文（空体不算成功、不替换成 `{}`），且必须带 CSV 表头
      行（`kCsvHeader`，`engine_lineage.cpp:479-482`）——防止把错误页/JSON 当 CSV 通过。
    * `json`：正文是含 `report` 的信封（`engine_lineage.cpp:2860-2866`），严格解析；
      校验信封内 `report.query_id` 等于请求的 `query_id`、`report_sha256` 是合法
      sha256 且与信封一致、`availability_overlay.items` 形状可选但若存在须为列表；
      摘要沿用既有"剔除动态 `availability_overlay`"语义（`digest`）。
    * 非 200（含连接失败 `-1`）：一律失败，打印状态码 + 错误码/消息（不含凭据），
      不进入成功分支。
    """
    if str_format not in ("json", "csv"):
        raise SmokeFailure(f"不支持的导出格式 {str_format!r}（只允许 json/csv）")
    str_url = _export_url(cluster, str_node, str_query_id, str_format)
    if str_format == "csv":
        st, by_body = http("GET", str_url, map_headers=k_headers, timeout=20, b_binary=True)
        if st != 200:
            str_detail = ""
            if isinstance(by_body, bytes) and by_body:
                try:
                    str_detail = " " + _brief_err(json.loads(by_body.decode("utf-8")))
                except (UnicodeDecodeError, json.JSONDecodeError):
                    str_detail = f"（非 JSON 错误正文 {len(by_body)} 字节）"
            raise SmokeFailure(f"{str_node}: csv 导出失败 status={st}{str_detail}")
        if not isinstance(by_body, bytes):
            raise SmokeFailure(f"{str_node}: csv 导出内部错误：二进制模式返回了 "
                               f"{type(by_body).__name__}")
        if not by_body:
            raise SmokeFailure(f"{str_node}: csv 导出正文为空（status=200 但无字节，"
                               "不接受空体作为成功）")
        try:
            str_text = by_body.decode("utf-8")
        except UnicodeDecodeError as exc:
            raise SmokeFailure(f"{str_node}: csv 导出不是 UTF-8：{exc}") from exc
        if not str_text.startswith(k_csv_header):
            str_head = str_text.splitlines()[0][:80] if str_text.splitlines() else ""
            raise SmokeFailure(f"{str_node}: csv 导出首行不是既定表头（实际前缀 {str_head!r}）")
        return hashlib.sha256(by_body).hexdigest()
    st, js_body = http("GET", str_url, map_headers=k_headers, timeout=20)
    if st != 200:
        raise SmokeFailure(f"{str_node}: json 导出失败 status={st} {_brief_err(js_body)}")
    if not isinstance(js_body, dict) or "report" not in js_body:
        raise SmokeFailure(f"{str_node}: json 导出不是含 report 的信封（实际类型 "
                           f"{type(js_body).__name__}）")
    js_report = js_body.get("report")
    if not isinstance(js_report, dict):
        raise SmokeFailure(f"{str_node}: json 导出信封的 report 不是对象")
    if js_report.get("query_id") != str_query_id:
        raise SmokeFailure(f"{str_node}: json 导出 report.query_id 与请求不符 "
                           f"{js_report.get('query_id')!r} != {str_query_id!r}")
    str_report_sha = js_body.get("report_sha256")
    if not is_sha256(str_report_sha):
        raise SmokeFailure(f"{str_node}: json 导出 report_sha256 非法 {str_report_sha!r}")
    js_overlay = js_body.get(k_dynamic_overlay_key)
    if js_overlay is not None and not isinstance(js_overlay, dict):
        raise SmokeFailure(f"{str_node}: json 导出 {k_dynamic_overlay_key} 形状异常 "
                           f"（{type(js_overlay).__name__}）")
    return digest(js_body)


def _ref_of(js_row: dict):
    """行的实体引用 `ref`：`{kind, id[, digest]}`（`lineage_external.cpp:425-435`
    的 namedRef）。缺失或形状不对返回 None。"""
    js_ref = js_row.get("ref")
    if not isinstance(js_ref, dict):
        return None
    if not isinstance(js_ref.get("kind"), str) or not isinstance(js_ref.get("id"), str):
        return None
    return js_ref


def _ref_desc(js_ref) -> str:
    if isinstance(js_ref, dict):
        return f"{js_ref.get('kind')}:{js_ref.get('id')}"
    return repr(js_ref)


def resolve_node_by_ref(js_view: dict, str_kind: str, str_id: str) -> dict:
    """按**完整 `ref`**（kind + id）在报告节点里唯一解析；返回该行。

    不能用业务 id 直接比 `node_id`：报告里的 `node_id` 是
    `sha256({project_id, identity})` 的 32 位散列（`lineage.cpp:491-494`），
    与 `episode_id`/`service_run_id` 这类业务 id 永远不相等。这里只认
    `ref.kind` 与 `ref.id` 同时命中，且必须**恰好一个**节点（0 个或重复都失败）。
    """
    v_nodes = [js_node for js_node in js_view.get("nodes") or []
               if isinstance(js_node, dict)]
    v_hit = [js_node for js_node in v_nodes
             if (js_ref := _ref_of(js_node)) is not None
             and js_ref["kind"] == str_kind and js_ref["id"] == str_id]
    if len(v_hit) != 1:
        raise SmokeFailure(
            f"报告中按 ref={{kind:{str_kind!r}, id:{str_id!r}}} 命中 {len(v_hit)} 个节点"
            f"（要求恰好 1 个）；全部节点 ref="
            + json.dumps([_ref_desc(n.get("ref")) for n in v_nodes], ensure_ascii=False))
    js_node = v_hit[0]
    if not isinstance(js_node.get("node_id"), str) or not js_node["node_id"]:
        raise SmokeFailure(f"命中节点缺少 node_id：{js_node!r}")
    return js_node


def verify_report_edges(js_view: dict, js_fixture: dict, str_evidence: str) -> str:
    """精确断言 `used_by_episode`：service(S) → episode(E)，且该边证据含目标证据。

    判定（全部通过才返回描述）：
      ① 目标是报告节点之一——按 `ref={kind:"episode", id:E}` **唯一**解析得到 E 的
         `node_id`（散列值），而不是拿业务 `episode_id` 去比 `node_id`；
      ② 边字段读 `type`（不是 `relation_type`），必须**恰好** `used_by_episode`；
      ③ 端点是解析出的散列 `node_id`：`to_node_id == E.node_id`、
         `from_node_id == S.node_id`（S 同样按 `ref={kind:"service", id:S}` 唯一解析），
         方向与注册表 `lineage.cpp:546`（{service}→{episode}）一致；
      ④ 该边的 `evidence_ids` **精确包含**目标记录的 evidence（不做前缀/包含式匹配）。
    多端点重合的边（例如同一 relation_id 的另一 scope 行）不会被合并，必须逐条满足。
    """
    js_target = resolve_node_by_ref(js_view, "episode", js_fixture["episode_id"])
    js_service = resolve_node_by_ref(js_view, "service", js_fixture["service_run_id"])
    str_target_id = js_target["node_id"]
    str_service_id = js_service["node_id"]
    if str_target_id == str_service_id:
        raise SmokeFailure("episode 与 service 解析到同一个 node_id（数据异常）")
    v_edges = [js_edge for js_edge in js_view.get("edges") or [] if isinstance(js_edge, dict)]
    v_hit = [js_edge for js_edge in v_edges
             if js_edge.get("type") == "used_by_episode"
             and js_edge.get("to_node_id") == str_target_id
             and js_edge.get("from_node_id") == str_service_id
             and str_evidence in (js_edge.get("evidence_ids") or [])]
    if not v_hit:
        v_edge_desc = [(e.get("type"), e.get("from_node_id"), e.get("to_node_id"),
                        e.get("evidence_ids")) for e in v_edges]
        raise SmokeFailure(
            "报告中不存在 type=used_by_episode 且 "
            f"from_node_id={str_service_id}(service:{js_fixture['service_run_id']}) → "
            f"to_node_id={str_target_id}(episode:{js_fixture['episode_id']}) 且 evidence_ids "
            f"精确包含 {str_evidence} 的边；边={v_edge_desc}")
    return (f"used_by_episode service:{js_fixture['service_run_id']}({str_service_id[:8]}…) → "
            f"episode:{js_fixture['episode_id']}({str_target_id[:8]}…)，"
            f"evidence={str_evidence}")


# ---------------------------------------------------------------------------
# 主流程
# ---------------------------------------------------------------------------


def try_offline_feature_disable(cluster, str_node: str, js_activation: dict) -> dict:
    """victim 离线时尝试关闭 lineage 并推进 feature revision。

    只在命令门控允许时使用；拒绝时诚实回退到“原状态未变”的较弱断言，不伪造离线写入。
    """
    js_cap = capability_state(cluster, str_node, "阶段D+ Leader")
    if js_cap.get("atomic_outbox") is not True:
        raise SmokeFailure("阶段D+ Leader capability 缺少 atomic_outbox=true；"
                           "拒绝在可选模式下继续")
    if js_cap.get("enabled") is not True:
        raise SmokeFailure(f"阶段D+ 预期激活后 enabled=true，实际 {js_cap.get('enabled')!r}")
    n_original = int(js_activation["response"]["revision"])
    js_body = {"enabled": False, "expected_revision": n_original}
    str_key = f"snap-offline-disable-{uuid.uuid4().hex}"
    st, js = feature_write(cluster, str_node, js_body, str_key)
    if st == 200:
        if (not isinstance(js, dict) or js.get("enabled") is not False or
                js.get("revision") != n_original + 1):
            raise SmokeFailure(f"阶段D+ 离线关闭响应形状非法: {js!r}")
        check(True, f"阶段D+ atomic-outbox：victim 离线期间命令门控允许，"
                    f"关闭 lineage 并推进 revision {n_original}→{n_original + 1}")
        return {"allowed": True, "revision": n_original + 1, "enabled": False}
    str_code = _error_code(js)
    if st == 503 and str_code in ("cluster_version_too_old", "node_not_member"):
        say(f"阶段D+ atomic-outbox：victim 离线期间关闭被命令门控拒绝"
            f"（{st}/{str_code}），保留原状态；后续只做原激活重放/revision 保持断言")
        return {"allowed": False, "revision": n_original, "enabled": True}
    raise SmokeFailure(f"阶段D+ 离线 feature 写失败 {st}/{str_code or '<no-code>'}："
                       f"{_brief_err(js)}")


def assert_atomic_outbox_after_install(cluster, str_leader: str, str_victim: str,
                                       js_activation: dict, js_offline: dict) -> None:
    """安装/追平后：marker + 原激活键重放 + 当前 revision 未变。

    不在 marker 缺失时用重放去“补激活”；重放失败绝不回退成新激活。
    """
    js_resp = js_activation["response"]
    n_original = int(js_resp["revision"])
    js_cap_leader = capability_state(cluster, str_leader, "阶段G+ Leader")
    js_cap_victim = capability_state(cluster, str_victim, "阶段G+ victim")
    if (js_cap_leader.get("atomic_outbox") is not True or
            js_cap_victim.get("atomic_outbox") is not True):
        raise SmokeFailure(
            "阶段G+ 安装/追平后 atomic_outbox 标记缺失或非 true；"
            "按契约拒绝通过幂等重放补做激活")
    check(True, "阶段G+ 安装/追平后 Leader 与 victim 均暴露 atomic_outbox=true")

    if js_offline.get("allowed"):
        n_current = int(js_offline["revision"])
        b_enabled = False
        str_scope = "victim 离线期间写入了 enabled=false 与新 revision"
    else:
        n_current = n_original
        b_enabled = True
        str_scope = "离线写入未被命令门控允许，保留激活后原状态"
    if (js_cap_leader.get("enabled") is not b_enabled or
            js_cap_victim.get("enabled") is not b_enabled):
        raise SmokeFailure(
            f"阶段G+ 当前 enabled 与现场预期不符（Leader={js_cap_leader.get('enabled')!r} "
            f"victim={js_cap_victim.get('enabled')!r}，预期 {b_enabled}；{str_scope}）")
    check(True, f"阶段G+ 当前 enabled={b_enabled} 与 {str_scope} 一致")

    st, js_replay = feature_write(cluster, str_leader, js_activation["body"],
                                  js_activation["key"])
    if st != 200 or js_replay != js_resp:
        raise SmokeFailure(
            f"阶段G+ 原激活键/体重放未返回原响应：{st} {_brief_err(js_replay)}；"
            f"原响应={js_resp!r}")
    check(True, f"阶段G+ 原激活键/体重放返回原响应 {js_resp!r}；"
                f"当前 enabled 仍为 {b_enabled}")

    n_cas = n_current + 1
    st, js_cas = feature_write(
        cluster, str_leader,
        {"enabled": b_enabled, "expected_revision": n_current},
        f"snap-atomic-after-install-{uuid.uuid4().hex}")
    if (st != 200 or not isinstance(js_cas, dict) or
            js_cas.get("revision") != n_cas or
            js_cas.get("enabled") is not b_enabled):
        raise SmokeFailure(
            f"阶段G+ 当前 revision 不是 {n_current}（CAS 未成功）："
            f"{st} {_brief_err(js_cas)}")
    check(True, f"阶段G+ 当前 revision 保持 {n_current}（CAS {n_current}→{n_cas} 成功）")

    js_cap_leader_after = capability_state(cluster, str_leader, "阶段G+ CAS 后 Leader")
    js_cap_victim_after = capability_state(cluster, str_victim, "阶段G+ CAS 后 victim")
    if (js_cap_leader_after.get("atomic_outbox") is not True or
            js_cap_victim_after.get("atomic_outbox") is not True):
        raise SmokeFailure("阶段G+ CAS 后 atomic_outbox 标记不再为 true")
    if not b_enabled:
        n_reenable = n_cas + 1
        st, js_reenable = feature_write(
            cluster, str_leader,
            {"enabled": True, "expected_revision": n_cas},
            f"snap-atomic-reenable-{uuid.uuid4().hex}")
        if (st != 200 or not isinstance(js_reenable, dict) or
                js_reenable.get("enabled") is not True or
                js_reenable.get("revision") != n_reenable):
            raise SmokeFailure(
                f"阶段G+ 为后续报告读取重新启用失败：{st} {_brief_err(js_reenable)}")
        js_cap_leader_reenabled = capability_state(cluster, str_leader, "阶段G+ 重启用后 Leader")
        js_cap_victim_reenabled = capability_state(cluster, str_victim, "阶段G+ 重启用后 victim")
        if (js_cap_leader_reenabled.get("atomic_outbox") is not True or
                js_cap_victim_reenabled.get("atomic_outbox") is not True):
            raise SmokeFailure("阶段G+ 重新启用后 atomic_outbox 标记不再为 true")
        check(True, f"阶段G+ 为后续报告读取重新启用 lineage，"
                    f"revision {n_cas}→{n_reenable}，标记保持 true")
    fact("阶段G+ 只断言安装/追平后的 feature marker/原键重放/revision 状态；"
         "不把本段当作图/报告字节来自快照的证明，原 disk-kept 限制不变")


def run(cluster, args) -> None:
    global k_headers
    str_root = str(cluster.m_path_root)
    b_atomic_outbox = bool(getattr(args, "atomic_outbox", False))
    js_activation = None
    js_offline = {"allowed": False, "revision": 0, "enabled": True}

    # ---- A：三节点就绪 + 唯一 Leader ------------------------------------
    cluster.start_all()
    say(f"启动三节点：RPC={cluster.m_map_rpc} HTTP={cluster.m_map_http} 根={str_root}")
    if not cluster.wait_ready(cm.k_nodes, args.ready_timeout):
        raise SmokeFailure(f"三节点未在 {args.ready_timeout:g}s 内就绪；"
                           + json.dumps({n: read_log_bytes(cluster.m_path_root / f"{n}.log")
                                        .decode(errors="replace")[-500:] for n in cm.k_nodes},
                                        ensure_ascii=False))
    check_or_raise(True, f"阶段A 三节点 /health/ready=200（{args.ready_timeout:g}s 内）",
                   "阶段A 失败")
    str_leader = wait_single_leader(cluster, cm.k_nodes, 60)
    if not str_leader:
        raise SmokeFailure("阶段A 集群未选出唯一 Leader；sp_raft_*="
                           + json.dumps({n: {k: v for k, v in cluster.metrics(n).items()
                                             if k.startswith("sp_raft_")} for n in cm.k_nodes},
                                        ensure_ascii=False))
    v_followers = [n for n in cm.k_nodes if n != str_leader]
    check_or_raise(len(v_followers) == 2 and all(
        cluster.metrics(n).get("sp_raft_is_leader") != 1 for n in v_followers),
        f"阶段A Leader={str_leader}，其余 {v_followers} 明确不是 Leader", "阶段A 失败")

    # ---- B：全员在线创建目标血缘事实 -------------------------------------
    k_headers = login(cluster, str_leader)
    if b_atomic_outbox:
        # optional 模式的激活后 capability 读发生在 fixture SDK 选项目之前；显式选项目，
        # 避免会话 current_project_id=null 导致 lineage 路由 404。默认基线路径不变。
        select_project(cluster, str_leader)
    js_activation = enable_lineage(cluster, str_leader, b_atomic_outbox)
    if b_atomic_outbox:
        js_cap = capability_state(cluster, str_leader, "阶段B 激活后 Leader")
        if js_cap.get("atomic_outbox") is not True:
            raise SmokeFailure("阶段B 显式 atomic_outbox:true 激活后 capability 未暴露 true")
        check(True, "阶段B atomic-outbox 模式：显式激活成功，Leader 暴露 atomic_outbox=true；"
                    f"已保存原激活响应 {js_activation['response']!r} 与同作用域幂等键")
    str_tag = "snapsmoke" + secrets.token_hex(4)
    js_fixture = seed_fixture_import(cluster, str_leader, k_headers["Authorization"].split()[1],
                                    str_tag)
    js_target_item = evidence_by_exact_record(js_fixture["items"], "episode_summary",
                                              js_fixture["target_record_id"])
    js_peer_item = evidence_by_exact_record(js_fixture["items"], "episode_summary",
                                             js_fixture["peer_record_id"])
    str_evidence = js_target_item["evidence_id"]
    str_evidence_sha = js_target_item["record_sha256"]
    say(f"阶段B 导入 {js_fixture['task'].get('import_id')} SUCCEEDED；目标证据 "
        f"{str_evidence}（record_id={js_fixture['target_record_id']}）、对端证据 "
        f"{js_peer_item['evidence_id']}（record_id={js_fixture['peer_record_id']}）")
    js_trace = create_trace_report(cluster, str_leader,
                                   {"kind": "episode", "id": js_fixture["episode_id"]})
    str_edge_desc = verify_report_edges(js_trace, js_fixture, str_evidence)
    check(True, f"阶段B 目标 fact 已全员在线成立（{str_edge_desc}；query_id="
                f"{js_trace.get('query_id')}）——注意：停机前 victim 也持有它，"
                "后续 H 的'仍可读'不证明它来自快照")
    n_target_seq = capability_seq(cluster, str_leader)
    map_seq_all = wait_seq_floor_all(cluster, cm.k_nodes, n_target_seq, args.catchup_timeout)
    check_or_raise(True, f"阶段B 全员（voter+learner）水位一致且 >= 目标水位 {n_target_seq}："
                         f"{map_seq_all}", "阶段B 未全员追平")

    # ---- C：同一时刻冻结历史报告基线 -------------------------------------
    n_commit_watermark = refreshed_gauge(cluster, str_leader, "sp_raft_commit_index")
    if n_commit_watermark is None or n_commit_watermark <= 0:
        raise ToolGap("阶段C 读不到 Leader 的 sp_raft_commit_index（无法记录提交水位）")
    map_rows_base, js_meta_base = read_all_pages(cluster, str_leader,
                                                 js_trace["query_id"], 1)
    map_digest_base = page_digests(map_rows_base)
    map_shape_base = page_shape(map_rows_base)
    str_report_sha = js_meta_base["report_sha256"]
    map_export_base = {fmt: fetch_export(cluster, str_leader, js_trace["query_id"], fmt)
                       for fmt in ("json", "csv")}
    fact(f"阶段C 基线（经 Leader 读，权威水位）：query_id={js_trace['query_id']} "
         f"sha={str_report_sha[:12]}… 行数={map_shape_base} "
         f"as_of_seq={js_meta_base['as_of_registration_seq']} commit 水位={n_commit_watermark}")
    fact("阶段C 导出基线（json=去 overlay 的规范化摘要；csv=真实非空原字节 SHA-256）："
         + "，".join(f"{fmt}={sha[:12]}…" for fmt, sha in sorted(map_export_base.items())))
    check(True, "阶段C 历史报告基线已冻结（逐类计数 + 逐行摘要 + report_sha256 + 导出摘要）")

    # ---- D：停一个非 Leader（保留原盘） ----------------------------------
    str_victim = v_followers[0]
    v_before = sorted(p.name for p in cluster.m_map_root[str_victim].iterdir())
    n_victim_applied_before = refreshed_gauge(cluster, str_victim, "sp_raft_applied_index")
    cluster.stop(str_victim)
    b_disk_kept = (not cluster.alive(str_victim) and cluster.m_map_root[str_victim].is_dir()
                   and sorted(p.name for p in cluster.m_map_root[str_victim].iterdir())
                   == v_before and bool(v_before))
    check_or_raise(b_disk_kept, f"阶段D victim={str_victim} 已停止且原盘保留（目录内容不变："
                                f"{v_before}）", "阶段D：victim 未停或数据目录被改动")
    if n_victim_applied_before is None:
        raise ToolGap("阶段D 读不到 victim 离线前的 sp_raft_applied_index，无法设下界")
    fact(f"victim 离线前已应用≈{n_victim_applied_before}")
    v_majority = [n for n in cm.k_nodes if n != str_victim]
    check_or_raise(cluster.wait_ready(v_majority, 60),
                   f"阶段D 剩余多数派 {v_majority} 就绪", "阶段D 多数派未就绪")
    str_leader2 = wait_single_leader(cluster, v_majority, 60)
    check_or_raise(bool(str_leader2), f"阶段D 多数派仍有唯一 Leader（{str_leader2}）",
                   "阶段D 多数派失去 Leader")
    if b_atomic_outbox:
        js_offline = try_offline_feature_disable(cluster, str_leader2, js_activation)
    else:
        js_offline = {"allowed": False,
                      "revision": int(js_activation["response"]["revision"]),
                      "enabled": True}

    # ---- E：既有无血缘副作用命令制造缺口 → 压缩覆盖下界 ------------------
    # 下界 = max(捕获的 Leader applied, 冻结历史报告时的 commit 水位)，须 > 0。
    n_leader_applied = refreshed_gauge(cluster, str_leader2, "sp_raft_applied_index")
    if n_leader_applied is None:
        raise ToolGap("阶段E 读不到 Leader 的 sp_raft_applied_index（无法捕获下界）")
    n_lower_bound = max(n_leader_applied, n_commit_watermark)
    check_or_raise(n_lower_bound > 0, f"阶段E 下界 > 0：max(applied={n_leader_applied}, "
                                      f"commit 水位={n_commit_watermark}) = {n_lower_bound}",
                   "阶段E 下界非正数")
    n_trigger_floor = max(n_lower_bound, n_victim_applied_before or 0) + 1
    fact(f"阶段E 要求快照边界 >= {n_trigger_floor}（> 下界 {n_lower_bound}，"
         f"> victim 离线前已应用 {n_victim_applied_before}）")
    n_leader_log = log_offset(cluster, str_leader2)
    map_h = {"Authorization": k_headers["Authorization"], "X-Project-ID": cm.k_project}
    n_fill = 0
    n_boundary = None
    js_boundary_event = None
    tp_deadline = time.monotonic() + args.fill_timeout
    while time.monotonic() < tp_deadline and n_fill < k_fill_limit:
        # POST /v1/packages：只写 package 正本 + 幂等记录，不经 lineage 投影（已核
        # engine_package.cpp 的 lineage 引用只在 publish/QC 路径）。属既有、可在多数派
        # 提交、不携带血缘副作用的命令。
        st, js = http("POST", cluster.http_url(str_leader2, "/v1/packages"), {},
                      {**map_h, "Idempotency-Key": f"snap-fill-{str_tag}-{n_fill}"},
                      timeout=30)
        if st != 201:
            raise SmokeFailure(f"阶段E 填充命令失败 {st}: {js!r}")
        n_fill += 1
        v_events = new_log_events(str_root, str_leader2, n_leader_log)
        for js_ev in v_events:
            n_index = snapshot_boundary_of(js_ev)
            if n_index is not None and n_index >= n_trigger_floor:
                n_boundary, js_boundary_event = n_index, js_ev
                break
        if n_boundary is not None:
            break
    v_boundary_events = [(js_ev.get("event"), js_ev.get("index"))
                         for js_ev in new_log_events(str_root, str_leader2, n_leader_log)
                         if js_ev.get("event") in k_snapshot_events]
    say(f"阶段E 已提交 {n_fill} 条填充命令；Leader 本次新增导出事件={v_boundary_events}")
    if n_boundary is None:
        v_missing = [js_ev.get("event") for js_ev in
                     new_log_events(str_root, str_leader2, n_leader_log)
                     if str(js_ev.get("event", "")).startswith("engine.raft_snapshot")
                     and snapshot_boundary_of(js_ev) is None]
        if v_missing:
            raise ToolGap(f"阶段E 出现快照导出事件但缺少可用 `index`：{v_missing[:4]}")
        raise SmokeFailure(f"阶段E 在 {args.fill_timeout:g}s / {k_fill_limit} 条填充内未观察到"
                           f"边界 >= {n_trigger_floor} 的导出（压缩未发生，不能继续）")
    n_applied_after_export = refreshed_gauge(cluster, str_leader2, "sp_raft_applied_index")
    check_or_raise(n_boundary >= n_trigger_floor and n_applied_after_export is not None
                   and n_applied_after_export >= n_lower_bound,
                   f"阶段E **压缩已覆盖目标下界**：Leader 导出边界={n_boundary} >= "
                   f"{n_trigger_floor}；导出后 applied={n_applied_after_export} >= 下界 "
                   f"{n_lower_bound}（事件只给边界，覆盖关系为间接证明，见模块说明）",
                   "阶段E 压缩未覆盖下界")
    fact(f"触发事件={js_boundary_event.get('event')} index={js_boundary_event.get('index')} "
         f"term={js_boundary_event.get('term')}")

    # ---- F：重启 victim；分别有界等待安装应答与就绪 ----------------------
    # 两个偏移各管各的，均在本阶段**重启之前**捕获，不能复用填充前的 `n_leader_log`
    # （它会包含压缩期间的行，失去"本次重启之后"的独立性）：
    #   * `n_leader_log_at_restart`：Leader 日志，只用于"本次重启之后的安装应答"。
    #   * `n_victim_log_at_restart`：victim 自己的日志，只用于对其本次重启后的事件。
    n_leader_log_at_restart = log_offset(cluster, str_leader2)
    n_victim_log_at_restart = log_offset(cluster, str_victim)
    cluster.start(str_victim)

    def find_install_event(str_peer: str, n_min_index: int) -> dict | None:
        """本次重启之后、指定 peer 且 index 达标的安装成功应答。

        逐项核对事件字段：`peer` 必须等于 victim、`snapshot_index` 必须是 >= 边界的非负
        整数、`chunked` 必须是布尔。本脚本不设 `SNAPSHOT_SEND_FORMAT`（默认 2），因此
        若跑出 `chunked=true` 说明发送格式与预期不符（属**预期违背**，非工具缺口）：
        直接 FAIL，不把它当成"装上了"。
        """
        for js_ev in new_log_events(str_root, str_leader2, n_leader_log_at_restart):
            if js_ev.get("event") != k_event_snapshot_install:
                continue
            if js_ev.get("peer") != str_peer:
                continue
            n_snap = js_ev.get("snapshot_index")
            if not is_uint(n_snap):
                raise ToolGap(f"{k_event_snapshot_install} 缺少合法 snapshot_index: {js_ev!r}")
            if not isinstance(js_ev.get("chunked"), bool):
                raise ToolGap(f"{k_event_snapshot_install} 缺少合法 chunked: {js_ev!r}")
            if js_ev["chunked"]:
                raise SmokeFailure(
                    f"{k_event_snapshot_install} 报告 chunked=true（node_id="
                    f"{js_ev.get('node_id')!r} peer={str_peer} index={n_snap}），但本脚本"
                    "未设置 SNAPSHOT_SEND_FORMAT（默认 2，应走 v2 正文路径）；"
                    "发送格式与预期不符，本次结论不成立")
            if n_snap >= n_min_index:
                return js_ev
        return None

    # ① 安装应答：独立预算 --install-timeout（不依赖 ready 是否已 200）。
    js_install = None
    tp_deadline = time.monotonic() + args.install_timeout
    while time.monotonic() < tp_deadline:
        js_install = find_install_event(str_victim, n_boundary)
        if js_install is not None:
            break
        time.sleep(0.3)
    # ② 就绪：独立预算 --ready-timeout。
    b_ready = False
    tp_deadline = time.monotonic() + args.ready_timeout
    while time.monotonic() < tp_deadline:
        if cluster.ready(str_victim)[0] == 200:
            b_ready = True
            break
        time.sleep(0.3)

    v_victim_events = new_log_events(str_root, str_victim, n_victim_log_at_restart)
    v_victim_self_export = [(js_ev.get("event"), js_ev.get("index")) for js_ev in v_victim_events
                            if js_ev.get("event") in k_snapshot_events]
    if v_victim_self_export:
        fact(f"victim 重启后自行导出 {v_victim_self_export}（本地自导，已排除，不作安装证据）")
    v_all_install = [(js_ev.get("peer"), js_ev.get("snapshot_index"),
                      js_ev.get("chunked"))
                     for js_ev in new_log_events(str_root, str_leader2, n_leader_log_at_restart)
                     if js_ev.get("event") == k_event_snapshot_install]
    check_or_raise(js_install is not None,
                   f"阶段F 本次重启后 {k_event_snapshot_install}：peer={str_victim} "
                   f"snapshot_index={js_install.get('snapshot_index') if js_install else None} "
                   f">= {n_boundary}；chunked={js_install.get('chunked') if js_install else None}"
                   f"（默认 format2 路径；重启前 Leader 日志偏移={n_leader_log_at_restart}）；"
                   f"{args.install_timeout:g}s 内）",
                   f"阶段F 在 {args.install_timeout:g}s 内没等到 peer={str_victim} 且 index>="
                   f"{n_boundary} 的安装应答（全部={v_all_install}）；无法证明经 InstallSnapshot 恢复")
    check_or_raise(b_ready, f"阶段F victim {str_victim} /health/ready=200"
                            f"（{args.ready_timeout:g}s 内）",
                   "阶段F victim 未就绪；日志尾部："
                   + read_log_bytes(cluster.m_path_root / f"{str_victim}.log")
                   .decode(errors="replace")[-800:])

    # ---- G：追平（分别断言，不合并成一个宽松条件） -----------------------
    n_need = max(int(js_install["snapshot_index"]), n_commit_watermark)
    n_applied = None
    n_commit_now = None
    tp_deadline = time.monotonic() + args.catchup_timeout
    while time.monotonic() < tp_deadline:
        n_applied = raft_gauge(cluster, str_victim, "sp_raft_applied_index")
        n_commit_now = raft_gauge(cluster, str_leader2, "sp_raft_commit_index")
        if (n_applied is not None and n_applied >= n_need and n_applied > 0
                and n_commit_now is not None and n_applied >= n_commit_now):
            break
        time.sleep(0.5)
    check_or_raise(n_applied is not None and n_applied > 0 and n_applied >= n_need,
                   f"阶段G victim 恢复到 applied_index={n_applied} >= max(安装 snapshot_index="
                   f"{js_install['snapshot_index']}, 冻结时 commit 水位={n_commit_watermark})"
                   f"={n_need} 且 > 0", "阶段G victim 未追到目标下界")
    check_or_raise(n_commit_now is not None and n_applied >= n_commit_now,
                   f"阶段G victim applied_index={n_applied} >= Leader 当前 commit_index="
                   f"{n_commit_now}", "阶段G victim 未追上 Leader 当前 commit")
    if b_atomic_outbox:
        str_leader_after_install = wait_single_leader(cluster, cm.k_nodes, 60)
        if not str_leader_after_install:
            raise SmokeFailure("阶段G+ 安装/追平后未识别唯一 Leader；无法安全重放原激活键")
        assert_atomic_outbox_after_install(cluster, str_leader_after_install, str_victim,
                                          js_activation, js_offline)

    # ---- H：victim **本地**核对既有事实与报告 ----------------------------
    assert_evidence_readable(cluster, str_victim, str_evidence, str_evidence_sha,
                             "阶段H 目标证据")
    assert_evidence_readable(cluster, str_victim, js_peer_item["evidence_id"],
                             js_peer_item["record_sha256"], "阶段H 对端证据")
    check(True, f"阶段H victim 本地按精确 record 定位的两条证据均可读：{str_evidence}、"
                f"{js_peer_item['evidence_id']}（均为停机前既有事实）")
    for n_limit in (1, 2):
        map_rows, js_meta = read_all_pages(cluster, str_victim, js_trace["query_id"], n_limit)
        if js_meta["report_sha256"] != str_report_sha:
            raise SmokeFailure(f"阶段H limit={n_limit} report_sha256 漂移 "
                               f"{js_meta['report_sha256']!r} != {str_report_sha!r}")
        if page_shape(map_rows) != map_shape_base:
            raise SmokeFailure(f"阶段H limit={n_limit} 行数不符 {page_shape(map_rows)} != "
                               f"{map_shape_base}")
        if page_digests(map_rows) != map_digest_base:
            raise SmokeFailure(f"阶段H limit={n_limit} 逐行摘要与基线不一致"
                               "（已剔除动态 availability_overlay）")
        str_edge_desc_after = verify_report_edges(
            {key: map_rows[key] for key in k_page_row_keys}, js_fixture, str_evidence)
        fact(f"阶段H limit={n_limit} victim 本地翻页一致；目标边={str_edge_desc_after}")
    check(True, "阶段H victim 本地历史报告分页与基线一致（sha/行数/逐行摘要）——"
                "口径：'同盘 follower 安装后既有报告仍可用'，不证明来自快照")
    for str_fmt in ("json", "csv"):
        str_now = fetch_export(cluster, str_victim, js_trace["query_id"], str_fmt)
        if str_now != map_export_base[str_fmt]:
            raise SmokeFailure(f"阶段H {str_fmt} 导出摘要不一致 status=200 {str_now[:12]}… 与基线"
                               f" {map_export_base[str_fmt][:12]}…")
        fact(f"阶段H victim 本地 {str_fmt} 导出 status=200 摘要={str_now[:12]}… 与基线一致")
    check(True, "阶段H victim 本地 JSON/CSV 导出（去 overlay）与基线一致")

    # ---- I：victim 侧无失败事件 -----------------------------------------
    v_victim_events = new_log_events(str_root, str_victim, n_victim_log_at_restart)
    map_bad = {str_ev: sum(1 for js_ev in v_victim_events if js_ev.get("event") == str_ev)
               for str_ev in k_victim_forbidden_events}
    map_bad = {k: v for k, v in map_bad.items() if v}
    check_or_raise(not map_bad, f"阶段I victim 侧无恢复失败/apply 停止/append 落盘失败事件"
                                f"（异常计数={map_bad}）", "阶段I victim 侧出现失败事件")


def print_limitations(b_atomic_outbox: bool = False) -> None:
    say("")
    say("=== 本脚本显式**未验收**（不得据 PASS 视为通过）===")
    for str_item in (
        "离线期间的图/事实新写（cv11 voter+learner 门控在一员离线时不做可靠新图事实写；"
        "--atomic-outbox 只尝试 feature 开关/revision，不是图事实新写）",
        "冲突决定（CONFLICT 决定 / 历史投影）",
        "generation（代际/发布代次）",
        "配额（quota）与 pin（记录保留）",
        "快照格式 3 专项（v3 文件导出字节级校验与兼容）——本脚本不设 SNAPSHOT_SEND_FORMAT",
        "cutover（切主）兼容",
        "victim 为 Leader、victim 磁盘被清空的替换路径（本脚本只验原路 disk-kept 重启）",
    ):
        say("  - 未验收：" + str_item)
    if b_atomic_outbox:
        say("  - 可选 --atomic-outbox 模式只增加安装/追平后的 feature marker、原激活键重放与"
            "当前 revision 状态断言；")
        say("    它不证明图/报告字节来自快照，也不改变上面的 disk-kept 限制。")


def dump_context(cluster) -> None:
    if cluster is None:
        return
    for str_node in cm.k_nodes:
        map_m = cluster.metrics(str_node)
        say(f"  · {str_node}: ready={cluster.ready(str_node)[0]} alive={cluster.alive(str_node)} "
            + json.dumps({k: v for k, v in map_m.items() if k.startswith("sp_raft_")},
                         ensure_ascii=False))
        str_tail = read_log_bytes(cluster.m_path_root / f"{str_node}.log") \
            .decode(errors="replace")[-800:]
        say(f"  · {str_node} 日志尾部：{str_tail.strip()}")


def stop_owned(cluster) -> list[str]:
    """**只**终止本脚本 Popen 的进程：SIGTERM → 等待 → SIGKILL → 等待。

    返回失败说明（空列表 = 全部按预期退出）。
    """
    v_problems: list[str] = []
    if cluster is None:
        return v_problems
    v_owned = list(cluster.m_map_proc.items())
    for str_node, proc in v_owned:
        if proc.poll() is None:
            proc.send_signal(signal.SIGTERM)
    for str_node, proc in v_owned:
        try:
            proc.wait(timeout=15)
        except subprocess.TimeoutExpired:
            proc.kill()
            try:
                proc.wait(timeout=10)
            except subprocess.TimeoutExpired:
                v_problems.append(f"{str_node} pid={proc.pid} SIGKILL 后仍存活")
                continue
        if proc.poll() not in (0, -signal.SIGTERM, -signal.SIGKILL, 143, 137):
            v_problems.append(f"{str_node} pid={proc.pid} 退出码={proc.returncode}")
    cluster.m_map_proc = {}
    for h_out in list(cluster.m_map_out.values()):
        try:
            h_out.close()
        except OSError:
            pass
    cluster.m_map_out.clear()
    return v_problems


def resolve_bin_or_exit():
    """缺失或不可用一律非零（不做"缺二进制就 SKIP"的温和退化）。"""
    try:
        return sp_server.server_bin()
    except FileNotFoundError as exc:
        print(f"FAIL 缺少服务端可执行文件：{exc}\n"
              "      三节点快照用例必须显式可用；先 cmake --build build-grpc，"
              "或设置 SP_TEST_SERVER_BIN=<abs>/build-grpc/storage-server", file=sys.stderr)
        return None
    except RuntimeError as exc:
        print(f"FAIL SP_TEST_SERVER_BIN 不可用：{exc}", file=sys.stderr)
        return None


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(
        description="血缘既有事实与历史报告随 Raft 快照安装恢复（独立冒烟）")
    parser.add_argument("--ready-timeout", type=float, default=120.0)
    parser.add_argument("--install-timeout", type=float, default=120.0)
    parser.add_argument("--fill-timeout", type=float, default=180.0)
    parser.add_argument("--catchup-timeout", type=float, default=120.0)
    parser.add_argument("--atomic-outbox", action="store_true",
                        help="可选 CV45 模式：显式 atomic_outbox 激活；安装/追平后"
                             "重放原激活键并核验 marker/当前 revision")
    parser.add_argument("--keep", action="store_true",
                        help="保留临时目录（等价 SP_LINEAGE_SNAPSHOT_KEEP=1）")
    args = parser.parse_args(argv)

    path_bin = resolve_bin_or_exit()
    if path_bin is None:
        return 2
    b_keep = bool(args.keep or os.environ.get("SP_LINEAGE_SNAPSHOT_KEEP"))
    str_root_env = os.environ.get("SP_LINEAGE_SNAPSHOT_ROOT", "")
    if str_root_env:
        path_root = Path(str_root_env)
        if path_root.exists() and any(path_root.iterdir()):
            say(f"FAIL SP_LINEAGE_SNAPSHOT_ROOT 必须为空目录或不存在：{path_root}")
            return 2
        path_root.mkdir(parents=True, exist_ok=True)
        str_root = str(path_root)
        b_own_tmp = False
    else:
        str_root = tempfile.mkdtemp(prefix="sp-lineage-snapshot-")
        b_own_tmp = True
    say(f"storage-server: {path_bin}")
    say(f"临时根: {str_root}")

    cluster = None
    n_result = 1
    try:
        cluster = new_cluster(str_root, path_bin)
        bootstrap_project_and_token(cluster)
        bootstrap_user(cluster)
        run(cluster, args)
        n_result = 0
    except ToolGap as exc:
        say(f"TOOL-GAP {exc}")
        dump_context(cluster)
    except SmokeFailure as exc:
        say(f"FAIL {exc}")
        dump_context(cluster)
    except Exception as exc:  # noqa: BLE001 - 失败现场必须保留
        say(f"FAIL 未预期异常 {type(exc).__name__}: {exc}")
        traceback.print_exc()
        dump_context(cluster)
    finally:
        # 清理失败本身也是 FAIL：显式非零并保留现场。
        v_problems = stop_owned(cluster)
        if v_problems:
            n_result = n_result or 1
            say("FAIL 清理失败（自有进程未按预期退出；现场已保留）：" + "；".join(v_problems))
        print_limitations(getattr(args, "atomic_outbox", False))
        if n_result == 0 and not b_keep and b_own_tmp:
            shutil.rmtree(str_root, ignore_errors=True)
            say(f"已删除临时目录 {str_root}")
        else:
            say(f"保留临时目录 {str_root}（日志 {str_root}/<node>.log 与数据目录均保留）")
        if n_result == 0:
            say("")
            say("=== 结论口径（务必连同下面两条一起转述）===")
            say("  能证明：follower 原盘重启后经 InstallSnapshot 安装成功应答，且其本地"
                "停机前既有的血缘事实与历史报告仍可用（sha/分页/导出与基线一致）。")
            say("  不能证明：① 这些事实/报告来自快照而非日志补齐（停机前全员已持有，无法区分）；")
            say("            ② 补齐了原本不存在的本地值（本阶段刻意不扩大）。")
        say("\n=== 汇总：" + ("ALL PASS（口径收窄：快照安装路径 + 既有事实可用；"
                             "不证明数据来源为快照；其余能力见上方未验收列表）"
                             if n_result == 0 else "FAIL（非零退出）") + " ===")
    return n_result


if __name__ == "__main__":
    raise SystemExit(main())
