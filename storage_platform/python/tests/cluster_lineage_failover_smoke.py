"""血缘三节点换主冒烟（F0）：能力一致 + 导入终态 + 历史报告字节。

复用 cluster_membership_smoke 的三节点现场（动态端口、独立目录、项目令牌直连）。

F0 判据（本文件只做这些，不含 InstallSnapshot / 容量基准 / 故障注入）：

- `_wait_consistent` 把 `enabled` / `registration_seq` / `index_watermark` 当作**必有且
  必需合法**的字段：缺失、类型不对、或不是合法非负整数（bool 不算整数）直接判不一致；
  轮询超时 `raise`，不再把"最后一次读到的响应"当成本次一致的证据返回。
- 调用者不得仅凭 HTTP 200 报 PASS：一致性只认 `_wait_consistent` 成功返回，导入只认
  `SUCCEEDED` + 非空 items + 每项有合法 `record_sha256`(64 hex)/`evidence_id`(32 hex)
  + 实际 GET evidence 200。`FAILED`/`PARTIAL`/`CANCELED` 与轮询超时都是明确失败。
- `main` 缺少/无效 `SP_TEST_SERVER_BIN` 时以 2 退出（NOT_EXECUTED），绝不返回 0，
  即使默认路径存在二进制也不接受（F0 要求显式配置）。
- 失败现场保留目录与日志；`finally` 只停本次 Cluster 启动过的进程（含 bootstrap 阶段
  失败的情形），不 pkill。
- 历史报告按 `query_id` 固定：比较剔除动态 `availability_overlay` 后的稳定字段与
  `report_sha256`，**不**比较整包（`checked_at` 每次读取都会变）。
- CV26+ 的复制边界要求全体成员可确认：旧 Leader 离线期间只验证新 Leader/剩余节点的
  能力与历史读连续；写入前必须把旧 Leader 作为 follower 拉起，并确认新 Leader 仍是
  换主后的节点（没有复位），然后才提交新事实与验证新边。缺少成员容量时不声称写入成功。

已知不完整（不得据此称强验收）：换主后只验证 `initialized_from` 一条新边（trace +
impact + evidence），未覆盖冲突决定/generation/配额/pin，也未做 follower 长期离线/
日志压缩的 InstallSnapshot 路径验证。这些属于后续任务，不在 F0。
"""
from __future__ import annotations

import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import time
import traceback

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import sp_server  # noqa: E402
import cluster_membership_smoke as cm  # noqa: E402

k_user_id = "c" * 32
k_username = "lineage-admin"
k_password = "lineage-admin-pass"

# 一致性比较的字段：全部必有，且必须是合法的非负整数/布尔。
k_capability_bool_fields = ("enabled",)
k_capability_uint_fields = ("registration_seq", "index_watermark")

k_terminal_states = ("SUCCEEDED", "PARTIAL", "FAILED", "CANCELED")

# record_sha256 是 sha256 十六进制；evidence_id 是 32 位十六进制（工程内统一口径）。
k_re_sha256 = re.compile(r"^[0-9a-f]{64}$")
k_re_evidence_id = re.compile(r"^[0-9a-f]{32}$")


class _Unset:
    """区分"未传参数"与"显式传 None"（后者表示 initialization=null）。"""

    def __repr__(self) -> str:
        return "<unset>"


_UNSET = _Unset()


class ConsistencyError(RuntimeError):
    """`_wait_consistent` 在超时或字段非法时抛出。"""


def _is_uint(value) -> bool:
    """合法的非负整数：排除 bool（Python 里 bool 是 int 的子类）与负数/浮点/字符串。"""
    return isinstance(value, int) and not isinstance(value, bool) and value >= 0


def _is_sha256(value) -> bool:
    return isinstance(value, str) and k_re_sha256.match(value) is not None


def _is_evidence_id(value) -> bool:
    return isinstance(value, str) and k_re_evidence_id.match(value) is not None


def _validate_capability(str_node: str, n_status: int, js_body) -> dict:
    """校验单个节点的 capability 响应；不合法时抛 ValueError（带节点与字段名）。"""
    if n_status != 200:
        raise ValueError(f"{str_node}: capability HTTP {n_status}: {js_body}")
    if not isinstance(js_body, dict):
        raise ValueError(f"{str_node}: capability 响应不是 JSON 对象: {js_body!r}")
    js_out = {}
    for str_field in k_capability_bool_fields:
        if str_field not in js_body:
            raise ValueError(f"{str_node}: capability 缺少字段 {str_field}")
        if not isinstance(js_body[str_field], bool):
            raise ValueError(
                f"{str_node}: capability.{str_field} 必须是 bool，实际为 "
                f"{type(js_body[str_field]).__name__}: {js_body[str_field]!r}")
        js_out[str_field] = js_body[str_field]
    for str_field in k_capability_uint_fields:
        if str_field not in js_body:
            raise ValueError(f"{str_node}: capability 缺少字段 {str_field}")
        if not _is_uint(js_body[str_field]):
            raise ValueError(
                f"{str_node}: capability.{str_field} 必须是非负整数（bool 不接受），实际为 "
                f"{type(js_body[str_field]).__name__}: {js_body[str_field]!r}")
        js_out[str_field] = int(js_body[str_field])
    return js_out


def _validate_consensus(map_responses: dict) -> dict:
    """把各节点已校验的 capability 合成一个共识值；不一致时抛 ValueError。

    `map_responses` 是 `{node: (status, body)}`。返回共识字段字典。
    """
    map_valid = {str_node: _validate_capability(str_node, n_status, js_body)
                 for str_node, (n_status, js_body) in map_responses.items()}
    if not map_valid:
        raise ValueError("没有节点响应，无法判定一致")
    for str_field in k_capability_bool_fields + k_capability_uint_fields:
        v_values = {js_valid[str_field] for js_valid in map_valid.values()}
        if len(v_values) != 1:
            raise ValueError(
                f"字段 {str_field} 各节点不一致: "
                f"{ {str_node: js_valid[str_field] for str_node, js_valid in map_valid.items()} }")
    return map_valid[next(iter(map_valid))]


k_headers = {}


def _capability(cluster, str_node):
    return cm.http_request(
        "GET", cluster.http_url(str_node, "/v1/lineage/capability"),
        map_headers=k_headers, timeout=10)


def _wait_consistent(cluster, v_nodes, n_timeout=60.0, n_poll=0.3):
    """轮询到全部节点 capability 字段必有、合法且取值一致为止。

    成功返回 `(map_valid, map_last)`：`map_valid` 是已校验的共识字段，`map_last` 是该轮
    原始 `{node: (status, body)}` 供调用方记录。超时就抛 `ConsistencyError`，
    **绝不**返回最后一次的不一致结果——那会让调用者把"从未一致"当成通过。
    """
    tp_deadline = time.monotonic() + float(n_timeout)
    map_last = {}
    str_why = "未发起轮询（超时窗口为 0）"
    while time.monotonic() < tp_deadline:
        map_last = {str_node: _capability(cluster, str_node) for str_node in v_nodes}
        try:
            js_valid = _validate_consensus(map_last)
        except ValueError as exc:
            str_why = str(exc)
            time.sleep(n_poll)
            continue
        return js_valid, map_last
    raise ConsistencyError(
        f"{n_timeout:g}s 内 {list(v_nodes)} 的 capability 未达到一致：{str_why}；"
        f"最后一次原始响应: {map_last!r}")


def _bootstrap_user(cluster):
    # 项目记录与令牌是每节点本地引导；用户/授权只需入队一次，由 Raft 复制到全部节点。
    str_node = cm.k_nodes[0]
    env = cm._child_env({"STORAGE_ROOT": str(cluster.m_map_root[str_node]),
                         "SP_BOOTSTRAP_TOKEN": cm.k_token})
    subprocess.run([str(cluster.m_path_bin), "bootstrap-user", k_username,
                    "--project", cm.k_project, "--write", "--admin", "--id", k_user_id],
                   env=env, input=(k_password + "\n").encode(), check=True,
                   capture_output=True)


def _login(cluster, str_node):
    st, js = cm.http_request("POST", cluster.http_url(str_node, "/v1/auth/login"),
                             {"username": k_username, "password": k_password,
                              "client": "program"}, timeout=10)
    if st != 200:
        raise RuntimeError(f"login failed {st} {js}")
    return {"Authorization": "Bearer " + js["session_token"],
            "X-Project-ID": cm.k_project}


def _enable_lineage(cluster, map_headers, str_node):
    """启用血缘；**由 main 在种子导入前调用一次**，不要在每次导入里重复。"""
    st, js = cm.http_request("POST", cluster.http_url(str_node, "/v1/admin/features/lineage"),
                             {"enabled": True, "expected_revision": 0},
                             {**map_headers, "Idempotency-Key": "lineage-failover-enable"},
                             timeout=15)
    if st != 200:
        raise RuntimeError(f"enable lineage failed {st} {js}")


def _build_seed_package(cluster, map_headers, str_tag, str_episode_id, str_node,
                        js_training_run=None, js_checkpoint=None):
    """上传一个来源包并返回导入请求体（`str_tag` 用于区分多次种子导入）。

    `js_training_run` 非空时追加一条 `training_run` 记录：其 payload 带
    `initialization` checkpoint_ref，解析器据此产出 `initialized_from` 边
    （run → checkpoint；注册表 `lineage.cpp:523` 定义 trace=OUT / impact=IN）。
    这使得"换主后新增一条可遍历的真实图关系"可被断言。

    `js_checkpoint` 非空时追加一条 `checkpoint` 记录，把同一 checkpoint_ref 登记为
    **KNOWN** 节点。仅靠 training_run 的 initialization 只是引用了一个
    PENDING_REFERENCE 端点；`src/engine/lineage_query.cpp` 明确"不通过非 KNOWN 端点
    继续传播"，因此 impact 以该 checkpoint 为根时无法反查到 run。补一条真实
    checkpoint 事实既保留 `initialized_from` 边，又让反向遍历可证。
    """
    from sp_client.client import StorageClient
    from sp_client.manifest import build_manifest
    path_tmp = cluster.m_path_root / f"lineage-seed-{str_tag}"
    (path_tmp / "records").mkdir(parents=True, exist_ok=True)
    js_payload = {"schema_version": 1, "episode_id": str_episode_id,
                  "robot_id": "robot-007", "recording_status": "saved",
                  "deployment_ref": {"identity_status": "not_applicable"}}
    by_record = (json.dumps(js_payload) + "\n").encode()
    (path_tmp / "records" / "episode.jsonl").write_bytes(by_record)
    str_record_id = f"robot-007/{str_tag}/attempt-001/summary/r1"
    v_records = [{"record_type": "episode_summary", "payload_schema_version": 1,
                  "record_id": str_record_id,
                  "producer": {"component": "robot_007/collector",
                               "version": "collector-1"},
                  "occurred_at": "2026-11-17T00:00:01Z",
                  "event_seq": 1,
                  "source": {"path": "records/episode.jsonl",
                             "sha256": hashlib.sha256(by_record).hexdigest(),
                             "locator": {"kind": "jsonl_line", "value": 1}},
                  "correction": None}]
    v_files = [{"path": "records/episode.jsonl", "size_bytes": len(by_record),
                "sha256": hashlib.sha256(by_record).hexdigest()}]
    if js_training_run is not None:
        # training_run 的 payload 走独立 jsonl 文件；其必填集见
        # src/engine/lineage_external.cpp parseTrainingRun（run_id/attempt_id/snapshot_id/
        # snapshot_sha256/frozen_config_sha256/training_status + initialization/resume_from/gaps）。
        by_train = (json.dumps(js_training_run) + "\n").encode()
        (path_tmp / "records" / "training.jsonl").write_bytes(by_train)
        v_records.append({"record_type": "training_run", "payload_schema_version": 1,
                          "record_id": f"{js_training_run['run_id']}/{str_tag}/training/r1",
                          "producer": {"component": "trainer", "version": "trainer-1"},
                          "occurred_at": "2026-11-17T00:00:02Z",
                          "event_seq": 1,
                          "source": {"path": "records/training.jsonl",
                                     "sha256": hashlib.sha256(by_train).hexdigest(),
                                     "locator": {"kind": "jsonl_line", "value": 1}},
                          "correction": None})
        v_files.append({"path": "records/training.jsonl", "size_bytes": len(by_train),
                        "sha256": hashlib.sha256(by_train).hexdigest()})
    if js_checkpoint is not None:
        by_ckpt = (json.dumps(js_checkpoint) + "\n").encode()
        (path_tmp / "records" / "checkpoint.jsonl").write_bytes(by_ckpt)
        v_records.append({"record_type": "checkpoint", "payload_schema_version": 1,
                          "record_id": f"{js_checkpoint['run_id']}/{str_tag}/checkpoint/r1",
                          "producer": {"component": "trainer", "version": "trainer-1"},
                          "occurred_at": "2026-11-17T00:00:03Z",
                          "event_seq": 1,
                          "source": {"path": "records/checkpoint.jsonl",
                                     "sha256": hashlib.sha256(by_ckpt).hexdigest(),
                                     "locator": {"kind": "jsonl_line", "value": 1}},
                          "correction": None})
        v_files.append({"path": "records/checkpoint.jsonl", "size_bytes": len(by_ckpt),
                        "sha256": hashlib.sha256(by_ckpt).hexdigest()})
    # event_seq 在记录信封里可空（null 合法）；这里给整数 1 只是让事实具备事件序号，
    # 并不暗示 null 会被判 invalid。nullability 见 src/engine/lineage_import.cpp
    # （occurred_at/event_seq/correction 通过 null 表达可空语义）。
    js_index = {"schema_version": 1, "transfer_id": f"transfer-failover-{str_tag}",
                "created_at": "2026-11-17T00:00:00Z", "records": v_records}
    by_index = json.dumps(js_index).encode()
    js_manifest = {"schema_version": 1, "transfer_id": f"transfer-failover-{str_tag}",
                   "created_at": "2026-11-17T00:00:00Z",
                   "files": v_files + [{"path": "lineage-index.json",
                                        "size_bytes": len(by_index),
                                        "sha256": hashlib.sha256(by_index).hexdigest()}],
                   "external_refs": []}
    by_manifest = json.dumps(js_manifest).encode()
    (path_tmp / "lineage-index.json").write_bytes(by_index)
    (path_tmp / "manifest.json").write_bytes(by_manifest)
    token = map_headers["Authorization"].split(" ", 1)[1]
    with StorageClient(f"http://127.0.0.1:{cluster.m_map_http[str_node]}", token,
                       str_project=cm.k_project) as client:
        client.select_project(cm.k_project)
        v_manifest_files = [
            {"path": "records/episode.jsonl", "role": "raw",
             "blob_id": client.upload_file(path_tmp / "records" / "episode.jsonl").str_blob_id}]
        if js_training_run is not None:
            v_manifest_files.append(
                {"path": "records/training.jsonl", "role": "raw",
                 "blob_id": client.upload_file(
                     path_tmp / "records" / "training.jsonl").str_blob_id})
        if js_checkpoint is not None:
            v_manifest_files.append(
                {"path": "records/checkpoint.jsonl", "role": "raw",
                 "blob_id": client.upload_file(
                     path_tmp / "records" / "checkpoint.jsonl").str_blob_id})
        v_manifest_files.append(
            {"path": "lineage-index.json", "role": "auxiliary",
             "blob_id": client.upload_file(path_tmp / "lineage-index.json").str_blob_id})
        v_manifest_files.append(
            {"path": "manifest.json", "role": "auxiliary",
             "blob_id": client.upload_file(path_tmp / "manifest.json").str_blob_id})
        pkg = client.create_package()
        ver = client.create_version(pkg.str_package_id, 0, opt_note=f"failover seed {str_tag}")
        pkg_manifest = build_manifest(v_manifest_files,
                                      opt_device="robot-lineage", opt_task="failover")
        res = client.set_manifest(pkg.str_package_id, ver.n_version, pkg_manifest)
        client.publish_version(pkg.str_package_id, ver.n_version, res.str_manifest_digest)
    return {"source_ref": {"package_id": pkg.str_package_id, "version": ver.n_version,
                           "manifest_digest": res.str_manifest_digest},
            "index_path": "lineage-index.json",
            "index_sha256": hashlib.sha256(by_index).hexdigest(),
            "transfer_manifest_path": "manifest.json",
            "transfer_manifest_sha256": hashlib.sha256(by_manifest).hexdigest(),
            "transfer_id": f"transfer-failover-{str_tag}"}


def _mk_training_run_payload(str_run_id, str_attempt_id, str_snapshot_id, str_snapshot_sha,
                             str_config_sha, str_ckpt_run_id, str_ckpt_attempt_id,
                             n_ckpt_step, str_ckpt_digest, js_initialization=_UNSET):
    """构造 `training_run` payload。

    字段严格按 `parseTrainingRun` 必填集（`src/engine/lineage_external.cpp:962-1013`）：
    `schema_version/run_id/attempt_id/snapshot_id/snapshot_sha256/frozen_config_sha256/
    training_status` + `initialization`/`resume_from`/`gaps` 三键必须出现（值可为 null）。
    `schema_version` 由 `requirePayloadObject` 强制为 1（同上 `:798-802`），文档契约
    `docs/contracts/lineage-v1.schema.json` 也把它列为 required；漏掉会被判 INVALID_PAYLOAD。

    - 默认产出带 checkpoint_ref 的 `initialization` → 解析器为该记录产出
      `initialized_from`(run→checkpoint) 边。
    - 传 `js_initialization=None` → 只登记 run 节点与 `declared_input_of_run` 边，
      **不产出** `initialized_from`；用于换主前"根已存在但目标边尚不存在"的合法基线。
    - checkpoint_ref 是严格 entity_ref：`{kind,run_id,attempt_id,step,digest}` 全必填
      （`src/engine/lineage.cpp:444`）。
    """
    if js_initialization is _UNSET:
        js_initialization = {"kind": "checkpoint", "run_id": str_ckpt_run_id,
                             "attempt_id": str_ckpt_attempt_id, "step": int(n_ckpt_step),
                             "digest": str_ckpt_digest}
    return {"schema_version": 1,
            "run_id": str_run_id, "attempt_id": str_attempt_id,
            "snapshot_id": str_snapshot_id, "snapshot_sha256": str_snapshot_sha,
            "frozen_config_sha256": str_config_sha, "training_status": "succeeded",
            "initialization": js_initialization,
            "resume_from": None, "gaps": []}


def _poll_import(cluster, map_headers, str_import_id, str_node, n_timeout=60.0, n_poll=0.3):
    """轮询导入到终态；超时抛 RuntimeError（不把非终态当成结果返回）。"""
    tp_deadline = time.monotonic() + float(n_timeout)
    js_last = {}
    while time.monotonic() < tp_deadline:
        st, js_last = cm.http_request(
            "GET", cluster.http_url(str_node, f"/v1/lineage/imports/{str_import_id}"),
            map_headers=map_headers, timeout=10)
        if st != 200:
            time.sleep(n_poll)
            continue
        if isinstance(js_last, dict) and js_last.get("state") in k_terminal_states:
            return js_last
        time.sleep(n_poll)
    raise RuntimeError(
        f"导入 {str_import_id} 在 {n_timeout:g}s 内未到终态（节点 {str_node}）；"
        f"最后一次: {js_last!r}")


def _assert_import_succeeded(cluster, map_headers, str_import_id, str_node):
    """导入必须 SUCCEEDED、items 非空、每项凭据合法，且 evidence 可 GET。

    返回 `(task, items)`。任何一项不满足都抛 RuntimeError，调用方据此判失败——
    不能因为任务创建返回 202 或 registration_seq>0 就当导入成功。
    """
    js_task = _poll_import(cluster, map_headers, str_import_id, str_node)
    str_state = str(js_task.get("state"))
    if str_state != "SUCCEEDED":
        raise RuntimeError(f"导入 {str_import_id} 终态为 {str_state!r}（要求 SUCCEEDED）: "
                           f"{js_task!r}")
    st, js_items = cm.http_request(
        "GET", cluster.http_url(str_node, f"/v1/lineage/imports/{str_import_id}/items"),
        map_headers=map_headers, timeout=10)
    if st != 200:
        raise RuntimeError(f"导入 {str_import_id} 的 items 读取失败 {st}: {js_items!r}")
    v_items = js_items.get("items") if isinstance(js_items, dict) else None
    if not isinstance(v_items, list) or not v_items:
        raise RuntimeError(f"导入 {str_import_id} 的 items 为空: {js_items!r}")
    for n_index, js_item in enumerate(v_items):
        if not isinstance(js_item, dict):
            raise RuntimeError(f"导入 {str_import_id} 的 items[{n_index}] 不是对象")
        str_sha = js_item.get("record_sha256")
        str_evidence = js_item.get("evidence_id")
        if not _is_sha256(str_sha):
            raise RuntimeError(
                f"导入 {str_import_id} 的 items[{n_index}].record_sha256 不是 64 位小写十六进制: "
                f"{str_sha!r}")
        if not _is_evidence_id(str_evidence):
            raise RuntimeError(
                f"导入 {str_import_id} 的 items[{n_index}].evidence_id 不是 32 位小写十六进制: "
                f"{str_evidence!r}")
        st, js_evidence = cm.http_request(
            "GET", cluster.http_url(str_node, f"/v1/lineage/evidence/{str_evidence}"),
            map_headers=map_headers, timeout=10)
        if st != 200:
            raise RuntimeError(
                f"evidence {str_evidence} GET 返回 {st}（要求 200）: {js_evidence!r}")
        if not isinstance(js_evidence, dict) or js_evidence.get("evidence_id") != str_evidence:
            raise RuntimeError(f"evidence {str_evidence} 响应身份不符: {js_evidence!r}")
        if js_evidence.get("record_sha256") != str_sha:
            raise RuntimeError(
                f"evidence {str_evidence} 的 record_sha256 与 items 不一致: "
                f"{js_evidence.get('record_sha256')!r} != {str_sha!r}")
    return js_task, v_items


def _seed_lineage(cluster, map_headers, str_tag, str_node, js_training_run=None,
                  js_checkpoint=None):
    """导入事实到 `str_node`；返回 `(task, items)`。

    只做"提交导入 + 等待终态 + 校验 evidence"，**不**启用功能：启用由 `main` 在第一次
    导入前显式调用一次（重复 `POST /v1/admin/features/lineage` 会因 revision 冲突 409）。
    `js_training_run` 非空时同一包内再导入一条 training_run，产出 run→checkpoint 边；
    `js_checkpoint` 非空时再导入 checkpoint 事实，使该端点成为 KNOWN 以支持 impact 反查。
    """
    body = _build_seed_package(cluster, map_headers, str_tag,
                              f"robot/failover/{str_tag}/attempt-001", str_node,
                              js_training_run=js_training_run,
                              js_checkpoint=js_checkpoint)
    st, js_task = cm.http_request("POST", cluster.http_url(str_node, "/v1/lineage/imports"),
                                  body, {**map_headers,
                                         "Idempotency-Key": f"lineage-failover-import-{str_tag}"},
                                  timeout=30)
    if st != 202:
        raise RuntimeError(f"create import failed {st} {js_task}")
    js_task, v_items = _assert_import_succeeded(cluster, map_headers,
                                                js_task["import_id"], str_node)
    return js_task, v_items


def _wait_seq_advanced(cluster, v_nodes, n_floor, n_timeout=60.0):
    """等到各节点一致且 registration_seq 至少为 `n_floor`（导入后已落盘）。

    返回共识与原始响应。超时抛 ConsistencyError（继承自 RuntimeError）。
    """
    tp_deadline = time.monotonic() + float(n_timeout)
    str_why = "未发起轮询"
    while time.monotonic() < tp_deadline:
        try:
            d_remaining = max(1.0, tp_deadline - time.monotonic())
            js_valid, map_last = _wait_consistent(cluster, v_nodes, n_timeout=d_remaining)
        except ConsistencyError as exc:
            str_why = str(exc)
            continue
        if js_valid["registration_seq"] >= n_floor:
            return js_valid, map_last
        str_why = (f"registration_seq={js_valid['registration_seq']} 未达到导入后的下限 {n_floor}")
        time.sleep(0.3)
    raise ConsistencyError(f"等待 {list(v_nodes)} 一致且 seq>={n_floor} 超时：{str_why}")


def _create_trace_report(cluster, map_headers, js_root, str_node, str_direction="trace"):
    """提交一次 trace/impact 查询，返回**完整**报告视图（已拉完所有分页）。

    失败一律抛错（**不**把 404/非 200 当成"没有边"），调用方据此区分"根不存在"与
    "根存在但该关系尚未出现"。

    注意：POST 返回的只是**首页**——服务端用 `buildPage(jsReport, strReportSha,
    kDefaultQueryLimit=50, "", ...)`（`src/engine/engine_lineage.cpp:2732-2736`，默认
    limit 见 `:79`）。根节点与目标边都可能落在后续页，因此这里按 `query_id` 把所有页
    拉完（沿用四集合分组、逐页校验 query_id/report_sha256/as_of/counts），再合成一个
    与 POST 首页同形的完整视图（`nodes/edges/gaps/impacts` 为全量，其余元字段取首页）。

    判定顺序（全部通过才返回、才设置 `_pages_complete`）：
    ① POST 200 且带 query_id；② 逐页拉完且游标步长符合 `buildPage` 偏移算术；
    ③ POST 固定元数据（query_id/report_sha256/as_of）与分页一致；
    ④ 组计数严格验完（非空 + 逐集合等于 counts + 收口）；⑤ 同 limit 的 GET 首页与
    POST 首页逐字段一致（只剔除动态 overlay）；⑥ 请求 root == 返回 root 且唯一命中节点。
    """
    st, by_first = cm.http_request(
        "POST", cluster.http_url(str_node, f"/v1/lineage/{str_direction}"), {"root": js_root},
        {**map_headers, "Idempotency-Key": f"lineage-failover-{str_direction}-{time.time_ns()}"},
        timeout=30, b_binary=True)
    if st != 200:
        raise RuntimeError(f"{str_direction} 查询失败 {st}: {by_first!r}")
    try:
        # 按**原始字节**解析：与"同限制 GET 首页"比较时两边都是真实响应体。
        js_first = json.loads(bytes(by_first).decode("utf-8")) if by_first else {}
    except (TypeError, UnicodeDecodeError, json.JSONDecodeError) as exc:
        raise RuntimeError(f"{str_direction} 响应不是合法 JSON: {exc}") from exc
    if not isinstance(js_first, dict) or not js_first.get("query_id"):
        raise RuntimeError(f"{str_direction} 响应缺少 query_id: {js_first!r}")
    str_query_id = js_first["query_id"]
    map_rows, js_meta = _read_all_report_pages(cluster, map_headers, str_node, str_query_id,
                                              k_post_query_limit)
    if js_meta.get("report_sha256") != js_first.get("report_sha256"):
        raise RuntimeError(
            f"{str_direction} 首页 report_sha256 {js_first.get('report_sha256')!r} 与分页 "
            f"{js_meta.get('report_sha256')!r} 不一致")
    # POST 的固定元数据（query_id/report_sha256/as_of）必须与分页读到的一致。
    _assert_post_meta_aligned(js_first, js_meta, f"{str_direction} POST 元数据")
    # 组计数严格验完（非空 + 逐集合等于 counts + 分项和收口），**在**标记完整之前。
    _assert_pages_complete(map_rows, js_meta, f"{str_direction} 分页")
    # 首页必须与"同 limit 的 GET 首段"逐字段一致（只排除动态 overlay）。
    js_get_first = _read_first_page_bytes(cluster, map_headers, str_node, str_query_id,
                                          k_post_query_limit)
    _assert_first_page_matches_post(js_first, js_get_first, k_post_query_limit)
    # 请求 root == 返回 root，且在四集合里唯一匹配到一个节点。
    str_root_node = _assert_root_aligned(js_first, map_rows, js_root, str_direction)
    js_full = dict(js_first)
    for str_key in k_page_row_keys:
        js_full[str_key] = map_rows[str_key]
    js_full["counts"] = js_meta.get("counts")
    js_full["has_next_page"] = False
    js_full["next_cursor"] = None
    js_full["root_node_id"] = str_root_node
    js_full["_pages_complete"] = True
    return js_full


k_dynamic_overlay_key = "availability_overlay"


def _strip_dynamic_overlay(js_value):
    """递归去掉动态 `availability_overlay`（含 `checked_at`），其余字段原样保留。

    服务端在读路径上注入该 overlay（GET 页与 JSON 导出都会），其 `checked_at` 是
    每次读取的实时时间，天然会变。因此历史报告比较必须剔除它，否则会误报漂移。
    """
    if isinstance(js_value, dict):
        return {str_key: _strip_dynamic_overlay(js_sub)
                for str_key, js_sub in js_value.items() if str_key != k_dynamic_overlay_key}
    if isinstance(js_value, list):
        return [_strip_dynamic_overlay(js_sub) for js_sub in js_value]
    return js_value


def _fetch_history_report(cluster, map_headers, str_node, str_query_id):
    """按 query_id 读取历史报告页（GET 形状），并取回导出信封。失败抛 RuntimeError。"""
    st, js_page = cm.http_request(
        "GET", cluster.http_url(str_node, f"/v1/lineage/queries/{str_query_id}"),
        map_headers=map_headers, timeout=10)
    if st != 200:
        raise RuntimeError(f"{str_node}: 历史报告读取失败 {st}: {js_page!r}")
    if not isinstance(js_page, dict) or js_page.get("query_id") != str_query_id:
        raise RuntimeError(f"{str_node}: 历史报告形状/身份不符: {js_page!r}")
    st, js_export = cm.http_request(
        "GET", cluster.http_url(str_node, f"/v1/lineage/queries/{str_query_id}/export"),
        map_headers=map_headers, timeout=10)
    if st != 200:
        raise RuntimeError(f"{str_node}: 导出读取失败 {st}: {js_export!r}")
    if not isinstance(js_export, dict) or "report" not in js_export:
        raise RuntimeError(f"{str_node}: 导出不是含 report 的 JSON 对象: {js_export!r}")
    return js_page, js_export


def _snapshot_history_report(cluster, map_headers, str_query_id, str_node):
    """换主前拍一次基线：GET 页 + 导出信封（两边都剔除动态 overlay 后比较）。"""
    js_page, js_export = _fetch_history_report(cluster, map_headers, str_node, str_query_id)
    str_sha = js_page.get("report_sha256")
    if not _is_sha256(str_sha):
        raise RuntimeError(f"历史报告缺少合法 report_sha256: {js_page!r}")
    if js_export.get("report_sha256") != str_sha:
        raise RuntimeError(
            f"导出 report_sha256 与报告页不符: {js_export.get('report_sha256')!r} != {str_sha!r}")
    return {"query_id": str_query_id, "report_sha256": str_sha,
            "page": _strip_dynamic_overlay(js_page),
            "export": _strip_dynamic_overlay(js_export)}


def _compare_history_report(cluster, map_headers, js_baseline, v_nodes):
    """逐节点核对历史报告：`report_sha256` 不变，且剔除动态 overlay 后 GET 页一致。

    基线来自换主前的 **GET 页**（不是 trace POST 响应——两者形状不同：GET 页带分页
    字段与 `availability_overlay`）。导出信封的 `report_sha256` 与正文也必须与基线相同。
    动态 `availability_overlay.checked_at` 每次读取都会变，故比较前剔除。
    """
    str_query_id = js_baseline["query_id"]
    str_sha_before = js_baseline["report_sha256"]
    js_page_before = js_baseline["page"]
    v_problems = []
    for str_node in v_nodes:
        try:
            js_page, js_export = _fetch_history_report(cluster, map_headers, str_node,
                                                       str_query_id)
        except RuntimeError as exc:
            v_problems.append(str(exc))
            continue
        if js_page.get("report_sha256") != str_sha_before:
            v_problems.append(
                f"{str_node}: report_sha256 漂移 "
                f"{js_page.get('report_sha256')!r} != {str_sha_before!r}")
        js_stable_after = _strip_dynamic_overlay(js_page)
        if js_stable_after != js_page_before:
            v_keys = sorted(set(js_page_before) | set(js_stable_after))
            v_keys = [str_key for str_key in v_keys
                      if js_page_before.get(str_key) != js_stable_after.get(str_key)]
            v_problems.append(f"{str_node}: 报告稳定字段与换主基线不同，差异键 {v_keys}")
        if js_export.get("report_sha256") != str_sha_before:
            v_problems.append(
                f"{str_node}: 导出 report_sha256 不符 "
                f"{js_export.get('report_sha256')!r} != {str_sha_before!r}")
        js_export_stable = _strip_dynamic_overlay(js_export)
        if js_export_stable != js_baseline["export"]:
            v_keys = sorted(set(js_baseline["export"]) | set(js_export_stable))
            v_keys = [str_key for str_key in v_keys
                      if js_baseline["export"].get(str_key) != js_export_stable.get(str_key)]
            v_problems.append(f"{str_node}: 导出稳定字段与换主基线不同，差异键 {v_keys}")
    if v_problems:
        raise RuntimeError("历史报告跨节点不一致：\n- " + "\n- ".join(v_problems))
    return str_query_id


k_page_row_keys = ("nodes", "edges", "gaps", "impacts")
k_max_page_count = 512
# POST 查询的默认页大小是服务端 kDefaultQueryLimit=50（engine_lineage.cpp:79）。
# 拉全分页时显式用小页，既能覆盖"根/边只出现在后页"，也减少单页体积。
k_post_query_limit = 50
# GET 续页的页大小上限是 kMaxQueryLimit=200（engine_lineage.cpp:80，clamp 见 :2782-2783）。
k_max_query_limit = 200
# POST 首页与分页必须对齐的**固定**元数据（`query_page` 里不随切片变化的字段）。
# 刻意排除 next_cursor/has_next_page/availability_overlay：它们是"本页切片"的属性。
k_post_fixed_meta_keys = ("query_id", "report_sha256", "as_of_registration_seq")


def _shape_of_page(map_rows):
    """一页的四集合行数分布；与 `buildPage` 的四集合单序列切片一一对应。"""
    return {str_key: len(map_rows[str_key]) for str_key in k_page_row_keys}


def _assert_cursor_step(n_offset, n_prev_offset, map_rows, n_limit, str_label=""):
    """游标步长必须**逐页精确**等于服务端 `buildPage` 的实际偏移算术。

    `src/engine/engine_lineage.cpp:393-438`：`cursor` 是四集合拼接后的**绝对偏移**
    （nodes→edges→gaps→impacts），`nEnd = min(nOffset + nLimit, nTotal)`，且
    `next_cursor = nEnd`（`nEnd < nTotal` 时）。因此本页翻出的行数必须**恰好**是
    `min(nLimit, nTotal - nOffset)`——不是"至少一页"、也不是"没卡住就够"：
    与它不符说明服务端切片与游标步长不同步（漏行/重行/贪心补足），必须失败。

    **不假定 gap 唯一性**：步长只由偏移与 limit 决定，与行内容是否重复无关；
    完全相同的 gap 行在整个序列里本就合法。
    """
    n_shape = sum(_shape_of_page(map_rows).values())
    n_expected = min(int(n_limit), max(0, int(n_offset) - int(n_prev_offset)))
    if n_shape != n_expected:
        raise RuntimeError(
            f"{str_label}: 游标 {n_prev_offset}→{n_offset} 的这一页实际 {n_shape} 行，"
            f"按 buildPage 的偏移步长应为 min(limit={n_limit}, 剩余={n_offset - n_prev_offset})"
            f"={n_expected}（四集合分布 {_shape_of_page(map_rows)}）")
    return n_expected


def _read_all_report_pages(cluster, map_headers, str_node, str_query_id, n_limit):
    """按 limit 迭代到终页，返回 `(map_rows_by_collection, js_meta)`。

    分类来源是**页面上的数组字段名**（`nodes`/`edges`/`gaps`/`impacts`），不是行内
    字段形状——`query_gap` 同样有 `node_id`，按形状猜会把它误判为 node。

    每页都校验：`query_id`/`report_sha256`/`as_of_registration_seq`/`counts` 与首页一致，
    `next_cursor` 严格前进且为十进制偏移，页数不超过 `k_max_page_count`。

    游标规则用服务端 `buildPage` 的**实际**偏移步长（`src/engine/engine_lineage.cpp:393-438`）：
    `cursor` 是四集合拼接后的绝对偏移，本页行数必须恰好 `min(limit, nTotal-offset)`，
    `next_cursor` 必须恰好等于 `offset + 本页行数`，末页必须 `offset + 本页行数 == nTotal`
    并与 `counts` 分项和收口。这套判据**不假定 gap 唯一性**（重复 gap 行本属合法数据）。

    各集合的行按服务端原序追加（不排序），以保留"同位置行被替换"的可检测性。
    """
    if not _is_uint(n_limit) or n_limit < 1 or n_limit > k_max_query_limit:
        raise RuntimeError(
            f"limit 必须是 1..{k_max_query_limit} 的整数（服务端 clamp 见 "
            f"engine_lineage.cpp:2782-2783），实际 {n_limit!r}")
    n_limit = int(n_limit)
    map_rows = {str_key: [] for str_key in k_page_row_keys}
    js_meta = None
    str_cursor = ""
    n_offset = 0
    for n_page in range(k_max_page_count):
        str_path = f"/v1/lineage/queries/{str_query_id}?limit={n_limit}"
        if str_cursor:
            str_path += f"&cursor={str_cursor}"
        st, js_page = cm.http_request("GET", cluster.http_url(str_node, str_path),
                                      map_headers=map_headers, timeout=10)
        if st != 200:
            raise RuntimeError(f"{str_node}: 报告第 {n_page} 页读取失败 {st}: {js_page!r}")
        if not isinstance(js_page, dict):
            raise RuntimeError(f"{str_node}: 报告第 {n_page} 页不是 JSON 对象")
        if js_page.get("query_id") != str_query_id:
            raise RuntimeError(f"{str_node}: 第 {n_page} 页 query_id 漂移 "
                               f"{js_page.get('query_id')!r} != {str_query_id!r}")
        if js_meta is None:
            js_meta = {"query_id": js_page.get("query_id"),
                       "report_sha256": js_page.get("report_sha256"),
                       "as_of_registration_seq": js_page.get("as_of_registration_seq"),
                       "counts": js_page.get("counts")}
            # 首页就必须有合法的四字段 counts：缺失不得静默跳过完整性判定。
            _assert_counts_valid(js_meta, f"{str_node} 第 0 页")
        else:
            for str_key in ("report_sha256", "as_of_registration_seq", "counts"):
                if js_page.get(str_key) != js_meta[str_key]:
                    raise RuntimeError(
                        f"{str_node}: 第 {n_page} 页 {str_key} 与首页不一致 "
                        f"{js_page.get(str_key)!r} != {js_meta[str_key]!r}")
        map_page = {str_key: [] for str_key in k_page_row_keys}
        for str_key in k_page_row_keys:
            v_part = js_page.get(str_key)
            if not isinstance(v_part, list):
                raise RuntimeError(f"{str_node}: 第 {n_page} 页缺少数组字段 {str_key}")
            for js_row in v_part:
                if not isinstance(js_row, dict):
                    raise RuntimeError(f"{str_node}: 第 {n_page} 页 {str_key} 行不是对象: "
                                       f"{js_row!r}")
                # 分类随行保存：来源是集合名，不是行形状。
                map_page[str_key].append(js_row)
        b_has_next = js_page.get("has_next_page")
        js_next = js_page.get("next_cursor")
        if b_has_next is not True and b_has_next is not False:
            raise RuntimeError(f"{str_node}: 第 {n_page} 页 has_next_page 非布尔: {b_has_next!r}")
        n_seen = 0
        if b_has_next is True:
            if not isinstance(js_next, str) or not js_next.isdigit():
                raise RuntimeError(
                    f"{str_node}: 第 {n_page} 页 has_next_page=true 但 next_cursor 非法: {js_next!r}")
            n_seen = int(js_next)
            if n_seen <= n_offset:
                raise RuntimeError(
                    f"{str_node}: 游标未前进 {n_offset} -> {n_seen}（第 {n_page} 页），"
                    f"可能重复页/死循环")
            # 偏移步长：本页必须恰好翻出 min(limit, 剩余) 行，且 cursor 恰好 = 起点 + 本页行数。
            _assert_cursor_step(n_seen, n_offset, map_page, n_limit,
                                f"{str_node} 第 {n_page} 页")
        else:
            if js_next is not None:
                raise RuntimeError(f"{str_node}: 末页 next_cursor 必须为 null，实际 {js_next!r}")
        for str_key in k_page_row_keys:
            map_rows[str_key].extend(map_page[str_key])
        if b_has_next is True:
            n_offset = n_seen
            str_cursor = js_next
            continue
        # 末页收口：offset + 本页行数必须恰好等于 counts 分项和，
        # 否则就是"翻到终页但行数与报告自述的规模不符"。
        n_total_rows = sum(len(map_rows[str_key]) for str_key in k_page_row_keys)
        n_total_counts = sum(int(js_meta["counts"][str_key]) for str_key in k_page_row_keys)
        if n_total_rows != n_total_counts:
            raise RuntimeError(
                f"{str_node}: 翻页收口失败：末页 offset={n_offset} + 本页 "
                f"{sum(_shape_of_page(map_page).values())} 行 = {n_total_rows} 行，"
                f"与 counts 分项和 {n_total_counts} 不符")
        return map_rows, js_meta
    raise RuntimeError(
        f"{str_node}: 翻页超过上限 {k_max_page_count} 页仍未到终页（query={str_query_id}）")


def _assert_first_page_matches_post(js_post, map_first, n_post_limit):
    """GET `limit=<POST 默认页大小>` 的首页必须与 POST 返回的首页**逐字段**一致。

    服务端 POST 响应就是 `buildPage(jsReport, sha, kDefaultQueryLimit=50, "", ...)`
    （`src/engine/engine_lineage.cpp:2732-2736`），GET 首页是
    `buildPage(jsReportBody, record.report_sha256, limit, "", ...)`（`:2780-2786`）。
    两者对同一份报告字节做同一切片，因此除动态 `availability_overlay` 外应当完全相等：
    任何差异都说明 POST 报告与落盘报告不是同一份，或首页切片规则不同步。

    `n_post_limit` 必须是本次 GET 实际使用的 limit（= `k_post_query_limit`），
    否则切片不同，比较无意义。
    """
    if n_post_limit != k_post_query_limit:
        raise RuntimeError(
            f"GET 首页比对必须使用 POST 的默认页大小 {k_post_query_limit}，实际 {n_post_limit}")
    js_post_stable = _strip_dynamic_overlay(js_post)
    js_first_stable = _strip_dynamic_overlay(map_first)
    if js_post_stable == js_first_stable:
        return
    v_keys = sorted(set(js_post_stable) | set(js_first_stable))
    v_diff = [str_key for str_key in v_keys
              if js_post_stable.get(str_key) != js_first_stable.get(str_key)]
    v_details = []
    for str_key in v_diff:
        js_a = js_post_stable.get(str_key)
        js_b = js_first_stable.get(str_key)
        v_details.append(f"{str_key}: POST={json.dumps(js_a, sort_keys=True)[:160]} "
                         f"GET={json.dumps(js_b, sort_keys=True)[:160]}")
    raise RuntimeError(
        f"POST 首页与同限制 GET 首页（limit={n_post_limit}，已剔除动态 overlay）不一致，"
        f"差异键 {v_diff}：\n- " + "\n- ".join(v_details))


def _assert_post_meta_aligned(js_post, js_meta, str_label=""):
    """POST 响应里的**固定元数据**必须与分页读到的一致。

    只对这些字段做"对齐"，不把 POST 响应当成已经没有自己的问题：POST 首页只切片了
    前 `kDefaultQueryLimit` 行，`next_cursor/has_next_page/availability_overlay` 是
    该切片的属性，因此**不**参与此比对（`observed_at` 也全是同一份报告里的固定值，
    但仍随报告字节一起被 `report_sha256` 覆盖）。
    """
    v_bad = []
    for str_key in k_post_fixed_meta_keys:
        if str_key not in js_post:
            v_bad.append(f"POST 缺少固定字段 {str_key}")
            continue
        if js_post.get(str_key) != js_meta.get(str_key):
            v_bad.append(f"{str_key}: POST={js_post.get(str_key)!r} "
                         f"分页={js_meta.get(str_key)!r}")
    if v_bad:
        raise RuntimeError(f"{str_label}: POST 固定元数据与分页不一致：\n- " + "\n- ".join(v_bad))


def _assert_root_aligned(js_post, map_rows, js_request_root, str_label=""):
    """请求的 root 必须**等于**返回的 root，且在四集合里**唯一**匹配到一个节点。

    - 返回 `root` 与**请求** root 不等（或缺失）：查询被改写，必须失败——
      不能只比"返回的 root 与返回的 nodes 自洽"（那样服务端换了根也发现不了）；
    - `nodes` 里与 root 相等的行必须**恰好** 1 条（`node_id = f(ref)`，正常数据不会重复；
      重复即无法确定哪个是根——这是"定位根"的唯一性，与集合内行可合法重复无关）；
    - `gaps` 里 `node_id` 等于该根节点的行不得与之混为一谈（`node_id` 可为 null，
      gap 不是节点）。
    返回该根节点的 `node_id`。
    """
    js_post_root = js_post.get("root")
    if not isinstance(js_post_root, dict):
        raise RuntimeError(f"{str_label}: POST 响应缺少 root，无法核对请求 root")
    if js_post_root != js_request_root:
        raise RuntimeError(
            f"{str_label}: 返回的 root 与请求 root 不等：返回 {js_post_root!r} != "
            f"请求 {js_request_root!r}")
    return _root_node_id({"root": js_post_root, "nodes": map_rows.get("nodes")})


def _read_first_page_bytes(cluster, map_headers, str_node, str_query_id, n_limit):
    """取 GET 首页（`limit=<n_limit>`、无 cursor）的**原始字节**并解析。

    POST 响应在 `_create_trace_report` 里同样按字节解析，这样"POST 首页 vs 同限制
    GET 首页"比较的是两个真实响应体，而不是被 mock 或结构差异掩盖的投影。
    """
    st, by_raw = cm.http_request(
        "GET", cluster.http_url(str_node,
                                f"/v1/lineage/queries/{str_query_id}?limit={int(n_limit)}"),
        map_headers=map_headers, timeout=10, b_binary=True)
    if st != 200:
        raise RuntimeError(f"{str_node}: 首页原始读取失败 {st}: {by_raw!r}")
    try:
        js_page = json.loads(bytes(by_raw).decode("utf-8"))
    except (TypeError, UnicodeDecodeError, json.JSONDecodeError) as exc:
        raise RuntimeError(f"{str_node}: 首页不是合法 JSON: {exc}") from exc
    if not isinstance(js_page, dict):
        raise RuntimeError(f"{str_node}: 首页不是 JSON 对象: {js_page!r}")
    return js_page


def _assert_counts_valid(js_meta, str_label=""):
    """`counts` 必须存在、四字段齐全且为非负整数（缺失不得静默跳过）。"""
    js_counts = js_meta.get("counts") if isinstance(js_meta, dict) else None
    if not isinstance(js_counts, dict):
        raise RuntimeError(f"{str_label}: 报告缺少 counts 对象，无法证明分页完整")
    for str_key in k_page_row_keys:
        if str_key not in js_counts:
            raise RuntimeError(f"{str_label}: counts 缺少字段 {str_key}")
        if not _is_uint(js_counts[str_key]):
            raise RuntimeError(
                f"{str_label}: counts.{str_key} 必须是非负整数，实际 {js_counts[str_key]!r}")
    return js_counts


def _assert_pages_complete(map_rows, js_meta, str_label=""):
    """分页完整性：非空 + 各集合条数与 counts 分项分别相等 + 分项和等于总行数。

    **不做任何"集合内唯一"判定**：`query_report` 的 nodes/edges/gaps/impacts 三个数组
    在 `docs/contracts/lineage-v1.schema.json:5024-5050` 中都**没有** `uniqueItems`；
    gaps 更是逐条 push（`src/engine/lineage_query.cpp:625`，多个事实可累积出完全相同
    的 gap）。因此"全字段相同"是合法数据，不得据此判失败。
    漏页/重复页靠"各页 counts 一致"+"与独立基线按序逐值比对"发现。
    """
    js_counts = _assert_counts_valid(js_meta, str_label)
    n_total = sum(len(map_rows[str_key]) for str_key in k_page_row_keys)
    if n_total == 0:
        raise RuntimeError(f"{str_label}: 报告行集合为空——不得以空集合判通过")
    for str_key in k_page_row_keys:
        n_actual = len(map_rows[str_key])
        if n_actual != int(js_counts[str_key]):
            raise RuntimeError(
                f"{str_label}: 集合 {str_key} 实际 {n_actual} 行与 counts.{str_key}="
                f"{js_counts[str_key]} 不符（漏页/重页/被替换）")
    n_sum = sum(int(js_counts[str_key]) for str_key in k_page_row_keys)
    if n_sum != n_total:
        raise RuntimeError(
            f"{str_label}: counts 分项之和 {n_sum} 与总行数 {n_total} 不符")
    return js_counts


def _assert_pages_match_baseline(map_rows, map_rows_baseline, str_label=""):
    """与独立基线**逐集合、按原序、逐值**比较（不排序、不跨集合合并）。

    - 每集合行数必须相等（防"少一添一"或类别归属变化）；
    - 同一集合内逐位置比较，任何一行被替换都会暴露；
    - 由于服务端对每个集合都有稳定排序（nodes 按 node_id、edges 按 relation_id、
      impacts 按行键），原序一致是可比的前提，不靠排序掩盖差异。
    """
    v_problems = []
    for str_key in k_page_row_keys:
        v_now = map_rows[str_key]
        v_base = map_rows_baseline[str_key]
        if len(v_now) != len(v_base):
            v_problems.append(f"{str_key}: 行数 {len(v_now)} != 基线 {len(v_base)}")
            continue
        for n_index, (js_now, js_base) in enumerate(zip(v_now, v_base)):
            if js_now != js_base:
                v_problems.append(f"{str_key}[{n_index}] 与基线不同: "
                                  f"{json.dumps(js_now, sort_keys=True)[:200]} != "
                                  f"{json.dumps(js_base, sort_keys=True)[:200]}")
    if v_problems:
        raise RuntimeError(f"{str_label}: 分页内容与基线不一致：\n- "
                           + "\n- ".join(v_problems[:10]))

def _fetch_export_bytes(cluster, map_headers, str_node, str_query_id, str_format):
    """取导出正文（json 或 csv）原字节；非 200 抛错。"""
    st, by_body = cm.http_request(
        "GET", cluster.http_url(str_node,
                                f"/v1/lineage/queries/{str_query_id}/export?format={str_format}"),
        map_headers=map_headers, timeout=15, b_binary=True)
    if st != 200:
        raise RuntimeError(f"{str_node}: {str_format} 导出失败 {st}: {by_body!r}")
    if not isinstance(by_body, (bytes, bytearray)) or not by_body:
        raise RuntimeError(f"{str_node}: {str_format} 导出正文为空")
    return bytes(by_body)


def _snapshot_export_baseline(cluster, map_headers, str_node, str_query_id):
    """换主前拍导出基线：CSV 原字节 + JSON 剔除动态 overlay 后的对象。"""
    by_csv = _fetch_export_bytes(cluster, map_headers, str_node, str_query_id, "csv")
    by_json = _fetch_export_bytes(cluster, map_headers, str_node, str_query_id, "json")
    try:
        js_json = json.loads(by_json.decode("utf-8"))
    except (UnicodeDecodeError, json.JSONDecodeError) as exc:
        raise RuntimeError(f"{str_node}: JSON 导出不是合法 JSON: {exc}") from exc
    if not isinstance(js_json, dict) or "report" not in js_json:
        raise RuntimeError(f"{str_node}: JSON 导出不是含 report 的信封: {js_json!r}")
    return {"csv": by_csv, "json": _strip_dynamic_overlay(js_json),
            "report_sha256": js_json.get("report_sha256")}


def _compare_export_against_baseline(cluster, map_headers, v_nodes, str_query_id, js_baseline):
    """逐节点比较：CSV **原字节**相等；JSON 仅剔除动态 overlay 后相等。"""
    v_problems = []
    for str_node in v_nodes:
        try:
            by_csv = _fetch_export_bytes(cluster, map_headers, str_node, str_query_id, "csv")
        except RuntimeError as exc:
            v_problems.append(str(exc))
            continue
        if by_csv != js_baseline["csv"]:
            # CSV 不含 overlay，字节必须完全一致；差异精确指出首个不同字节位置。
            n_diff = next((n_index for n_index, (b_a, b_b)
                           in enumerate(zip(by_csv, js_baseline["csv"])) if b_a != b_b),
                          min(len(by_csv), len(js_baseline["csv"])))
            v_problems.append(
                f"{str_node}: CSV 字节漂移（长度 {len(by_csv)} vs {len(js_baseline['csv'])}，"
                f"首个差异偏移 {n_diff}）")
        try:
            by_json = _fetch_export_bytes(cluster, map_headers, str_node, str_query_id, "json")
        except RuntimeError as exc:
            v_problems.append(str(exc))
            continue
        try:
            js_json = _strip_dynamic_overlay(json.loads(by_json.decode("utf-8")))
        except (UnicodeDecodeError, json.JSONDecodeError) as exc:
            v_problems.append(f"{str_node}: JSON 导出解析失败: {exc}")
            continue
        if js_json.get("report_sha256") != js_baseline["report_sha256"]:
            v_problems.append(
                f"{str_node}: JSON report_sha256 漂移 {js_json.get('report_sha256')!r} != "
                f"{js_baseline['report_sha256']!r}")
        if js_json != js_baseline["json"]:
            v_keys = sorted(set(js_baseline["json"]) | set(js_json))
            v_keys = [str_key for str_key in v_keys
                      if js_baseline["json"].get(str_key) != js_json.get(str_key)]
            v_problems.append(f"{str_node}: JSON 稳定字段与基线不同，差异键 {v_keys}")
    if v_problems:
        raise RuntimeError("导出内容跨节点不一致：\n- " + "\n- ".join(v_problems))


def _find_edge(js_report, str_type, str_from_node_id, str_to_node_id):
    """在报告 edges 中找指定 (type, from, to) 的唯一边；没有返回 None。"""
    v_hits = [js_edge for js_edge in (js_report.get("edges") or [])
              if isinstance(js_edge, dict)
              and js_edge.get("type") == str_type
              and js_edge.get("from_node_id") == str_from_node_id
              and js_edge.get("to_node_id") == str_to_node_id]
    if len(v_hits) > 1:
        raise RuntimeError(f"出现 {len(v_hits)} 条重复的 {str_type} 边 "
                           f"({str_from_node_id} -> {str_to_node_id})")
    return v_hits[0] if v_hits else None


def _assert_edge_present(js_report, str_type, str_from_node_id, str_to_node_id, str_label):
    """断言边存在、两端 id 正确、且该边自己的 `evidence_ids` 非空且为合法 evidence id。"""
    js_edge = _find_edge(js_report, str_type, str_from_node_id, str_to_node_id)
    if js_edge is None:
        raise RuntimeError(f"{str_label}: 缺少 {str_type} 边 "
                           f"({str_from_node_id} -> {str_to_node_id})")
    v_evidence = js_edge.get("evidence_ids")
    if not isinstance(v_evidence, list) or not v_evidence:
        raise RuntimeError(f"{str_label}: {str_type} 边自身 evidence_ids 为空: {js_edge!r}")
    for str_evidence in v_evidence:
        if not _is_evidence_id(str_evidence):
            raise RuntimeError(
                f"{str_label}: {str_type} 边 evidence_ids 含非法 id {str_evidence!r}")
    return js_edge


def _assert_edge_absent(js_report, str_type, str_from_node_id, str_to_node_id, str_label):
    """断言边不存在。**仅**在一份成功返回的报告上使用——404/查询失败不得当作"无边"。"""
    if not isinstance(js_report, dict) or not js_report.get("query_id"):
        raise RuntimeError(f"{str_label}: 报告无效，不能用它证明某条边不存在")
    js_edge = _find_edge(js_report, str_type, str_from_node_id, str_to_node_id)
    if js_edge is not None:
        raise RuntimeError(f"{str_label}: 不应存在的 {str_type} 边却出现了: {js_edge!r}")


def _root_node_id(js_report):
    """按报告 `root` **精确且唯一**匹配根节点的 `node_id`。

    服务端 node id 是 `sha256(canonicalJson({project_id, identity}))[:32]`（RFC 8785
    规范化），测试端**不**复刻该算法以免漂移：直接读报告里与 `root` 相等的那一行。

    注意 `src/engine/lineage_query.cpp:573` 明确 nodes **按 node_id 排序**，根节点
    不保证在首位——因此**绝不**退回 `nodes[0]`：那会把无关节点当成根而假阳性。
    找不到或匹配到多条都必须失败。
    """
    v_nodes = js_report.get("nodes")
    if not isinstance(v_nodes, list):
        raise RuntimeError(f"报告缺少 nodes 数组，无法定位根节点: {js_report!r}")
    js_root_ref = js_report.get("root")
    if not isinstance(js_root_ref, dict):
        raise RuntimeError(f"报告缺少 root 引用，无法定位根节点: {js_report!r}")
    v_hits = [js_node for js_node in v_nodes
              if isinstance(js_node, dict) and js_node.get("ref") == js_root_ref
              and isinstance(js_node.get("node_id"), str) and js_node.get("node_id")]
    if not v_hits:
        raise RuntimeError(f"报告 nodes 中没有与 root 相等的节点: root={js_root_ref!r}")
    if len(v_hits) > 1:
        raise RuntimeError(
            f"报告 nodes 中与 root 相等的节点重复 {len(v_hits)} 条: root={js_root_ref!r}，"
            f"ids={[js_node.get('node_id') for js_node in v_hits]}")
    return v_hits[0]["node_id"]


def _node_id_by_ref(js_report, js_entity_ref):
    """在报告 nodes 里按 `ref` 找到对应 node_id；找不到返回 None（不猜哈希）。"""
    v_nodes = js_report.get("nodes")
    if not isinstance(v_nodes, list):
        return None
    for js_node in v_nodes:
        if isinstance(js_node, dict) and js_node.get("ref") == js_entity_ref:
            str_node_id = js_node.get("node_id")
            if isinstance(str_node_id, str) and str_node_id:
                return str_node_id
    return None


def _training_run_item_evidence_id(v_items, str_record_type, str_record_id):
    """从导入 items 里精确取出该记录的 `evidence_id`。

    按 `record_type` + `record_id` 双重匹配（不是只看 ordinal，也不是随便取一条），
    防止其它记录冒充该边的证据。
    """
    v_hits = [js_item for js_item in v_items
              if isinstance(js_item, dict)
              and js_item.get("record_type") == str_record_type
              and js_item.get("record_id") == str_record_id]
    if len(v_hits) != 1:
        raise RuntimeError(f"导入 items 中 {str_record_type}/{str_record_id} 命中 "
                           f"{len(v_hits)} 条（要求恰好 1 条）")
    str_evidence = v_hits[0].get("evidence_id")
    if not _is_evidence_id(str_evidence):
        raise RuntimeError(
            f"items 中 {str_record_type}/{str_record_id} 的 evidence_id 非法: {str_evidence!r}")
    return str_evidence


def _verify_new_edge_reachable(cluster, map_headers, v_nodes, js_run_root, js_ckpt_ref,
                               str_expect_evidence_id):
    """在**每个存活节点**上验证 run → checkpoint 的 `initialized_from` 边真实可达。

    - trace 以 run 为根（注册表 OUT）：必须出现 `initialized_from` 边；两端 node id 正确。
    - 该边 `evidence_ids` 必须非空、每个都是合法 evidence id、**逐个 GET 200 且响应
      `evidence_id` 与请求一致**；并且**至少有一条等于换主后 training_run 那条 item 的
      evidence_id**——否则"随便一条无关 evidence"也能假通过。
    - impact 以 checkpoint 为根（注册表 IN）：必须反向到达同一个 run 节点。
    - 只用成功返回的报告下结论；查询失败直接抛错（**不**把 404 当"无边"）。
    """
    if not _is_evidence_id(str_expect_evidence_id):
        raise RuntimeError(f"期望 evidence id 非法: {str_expect_evidence_id!r}")
    v_problems = []
    for str_node in v_nodes:
        try:
            js_trace = _create_trace_report(cluster, map_headers, js_run_root, str_node)
        except RuntimeError as exc:
            v_problems.append(f"{str_node}: trace 失败 {exc}")
            continue
        str_run_node = _root_node_id(js_trace)
        str_ckpt_node = _node_id_by_ref(js_trace, js_ckpt_ref)
        if not str_ckpt_node:
            v_problems.append(f"{str_node}: trace 报告里没有 checkpoint 端节点"
                              f"（ref={js_ckpt_ref!r}），边不可达")
            continue
        try:
            js_edge = _assert_edge_present(js_trace, "initialized_from", str_run_node,
                                           str_ckpt_node, f"{str_node} trace")
        except RuntimeError as exc:
            v_problems.append(str(exc))
            continue
        v_evidence = js_edge["evidence_ids"]
        if str_expect_evidence_id not in v_evidence:
            v_problems.append(
                f"{str_node}: 边的 evidence_ids {v_evidence} 不含换主后 training_run 的 "
                f"evidence {str_expect_evidence_id}（不能拿无关 evidence 冒充）")
        for str_evidence in v_evidence:
            st, js_ev = cm.http_request(
                "GET", cluster.http_url(str_node, f"/v1/lineage/evidence/{str_evidence}"),
                map_headers=map_headers, timeout=10)
            if st != 200:
                v_problems.append(
                    f"{str_node}: 边 evidence {str_evidence} GET {st}（要求 200）: {js_ev!r}")
                continue
            # 200 还不够：响应里的 evidence 身份必须就是这一条。
            if not isinstance(js_ev, dict) or js_ev.get("evidence_id") != str_evidence:
                v_problems.append(
                    f"{str_node}: 边 evidence {str_evidence} 响应身份不符: {js_ev!r}")
        if v_problems:
            continue

        try:
            js_impact = _create_trace_report(cluster, map_headers, js_ckpt_ref, str_node,
                                             str_direction="impact")
        except RuntimeError as exc:
            v_problems.append(f"{str_node}: impact 失败 {exc}")
            continue
        str_impact_root = _root_node_id(js_impact)
        if str_impact_root != str_ckpt_node:
            v_problems.append(f"{str_node}: impact 根节点 {str_impact_root!r} "
                              f"与 trace 里的 checkpoint 节点 {str_ckpt_node!r} 不一致")
        str_run_in_impact = _node_id_by_ref(js_impact, js_run_root)
        if str_run_in_impact != str_run_node:
            v_problems.append(f"{str_node}: impact 未反查到 run 节点"
                              f"（got {str_run_in_impact!r}, want {str_run_node!r}）")
    if v_problems:
        raise RuntimeError("新边可达性校验失败：\n- " + "\n- ".join(v_problems))


def _dump_failure_context(cluster, str_reason):
    """把失败现场（目录、各节点日志尾部）打到 stdout，供保留目录后定位。"""
    print(f"FAIL: {str_reason}")
    print(f"现场目录: {cluster.m_path_root}")
    for str_node in cm.k_nodes:
        print(f"{str_node}: alive={cluster.alive(str_node)} ready={cluster.ready(str_node)}")
        for str_suffix in (".log", ".out"):
            path_log = cluster.m_path_root / f"{str_node}{str_suffix}"
            if path_log.exists():
                print(f"--- {str_node}{str_suffix} tail ---")
                try:
                    print("\n".join(path_log.read_text(errors="replace").splitlines()[-20:]))
                except OSError as exc:
                    print(f"(读取失败: {exc})")


def _retain_dir(path_root) -> None:
    """失败时保留现场目录与日志。

    默认保留到 `SP_TEST_RETAIN_DIR`（未设置则用系统临时目录下的
    `sp-lineage-failover-retained/`），避免失败现场被清理掉。
    复制而非移动：即使复制失败，原现场路径也会打印出来。
    """
    str_base = os.environ.get("SP_TEST_RETAIN_DIR", "").strip() or os.path.join(
        tempfile.gettempdir(), "sp-lineage-failover-retained")
    path_dst = os.path.join(str_base, f"lineage-failover-{os.path.basename(path_root)}")
    try:
        os.makedirs(str_base, exist_ok=True)
        if os.path.exists(path_dst):
            path_dst = f"{path_dst}-{time.time_ns()}"
        shutil.copytree(path_root, path_dst)
        print(f"失败现场已保留: {path_dst}")
    except OSError as exc:
        print(f"保留失败现场出错（现场仍在 {path_root}）: {exc}")


def _resolve_bin_or_exit() -> str | None:
    """F0 要求显式 `SP_TEST_SERVER_BIN`：缺失或无效都返回 None（调用方 exit 2）。

    注意这里**不**走 `sp_server.server_bin()` 的回退默认路径语义：即使
    `<repo>/build/storage-server` 存在，只要没有显式配置也判 NOT_EXECUTED，
    避免"以为测的是 build-grpc，实际跑了默认构建"。
    """
    str_explicit = os.environ.get("SP_TEST_SERVER_BIN", "").strip()
    if not str_explicit:
        print("NOT_EXECUTED: 未设置 SP_TEST_SERVER_BIN（F0 要求显式指定服务端二进制；"
              "不回退默认构建）", file=sys.stderr)
        return None
    path_bin = os.path.abspath(str_explicit)
    if not os.path.isfile(path_bin):
        print(f"NOT_EXECUTED: SP_TEST_SERVER_BIN 指向的路径不存在或不是普通文件：{path_bin}",
              file=sys.stderr)
        return None
    if not os.access(path_bin, os.X_OK):
        print(f"NOT_EXECUTED: SP_TEST_SERVER_BIN 指向的文件没有可执行权限：{path_bin}",
              file=sys.stderr)
        return None
    return path_bin


def _leader_of(cluster, v_nodes):
    """读回当前 Leader 身份；任一节点探测失败都返回 None（不猜）。"""
    for str_node in v_nodes:
        js_membership = cluster.probe_membership(str_node)
        if not isinstance(js_membership, dict):
            continue
        str_leader = js_membership.get("leader_id")
        if isinstance(str_leader, str) and str_leader:
            return str_leader
    return None


def main() -> int:
    str_bin = _resolve_bin_or_exit()
    if str_bin is None:
        # F0：缺配置/无效二进制是"未执行"，不是通过。exit 2 与断言失败区分开。
        return 2

    str_tmp = tempfile.mkdtemp(prefix="sp-lineage-failover-")
    b_ok = False
    cluster = None
    try:
        cluster = cm.Cluster(str_tmp, str_bin)
        cluster.bootstrap_all()
        _bootstrap_user(cluster)
        cluster.start_all()
        try:
            if not cluster.wait_ready(cm.k_nodes, 120):
                _dump_failure_context(cluster, "三节点未就绪")
                return 1
            cluster.wait_leader(cm.k_nodes, 90)
            str_active = cm.k_nodes[0]
            global k_headers
            k_headers = _login(cluster, str_active)

            # 1) 功能只启用一次（重复 POST 会 409），之后每次 seed 只是纯导入。
            _enable_lineage(cluster, k_headers, str_active)

            # 2) 导入必须终态 SUCCEEDED 且 evidence 可 GET；seq>0 不能替代这一步。
            #    F1 关键：boot 阶段先用**另一条**记录（training_run，initialization=null）
            #    登记 run 节点——只有 subject + declared_input_of_run，**不产生**
            #    initialized_from。换主后再用同 run_id、不同 record_id 的记录补上该边。
            #    不能换主前对未登记 root 做 trace：服务端对未登记 root 返回 404
            #    （src/engine/engine_lineage.cpp:2617 "根实体未登记"）。
            str_run_id = f"train-failover-{int(time.time_ns()) % 10**12}"
            js_run_root = {"kind": "run", "id": str_run_id}
            str_ckpt_run_id = f"base-{str_run_id}"
            str_ckpt_digest = hashlib.sha256(b"checkpoint-digest-failover").hexdigest()
            js_ckpt_ref = {"kind": "checkpoint", "run_id": str_ckpt_run_id,
                           "attempt_id": "attempt-000", "step": 10, "digest": str_ckpt_digest}
            js_boot_training_run = _mk_training_run_payload(
                str_run_id, "attempt-boot", "snapshot-failover-boot",
                hashlib.sha256(b"snapshot-boot").hexdigest(),
                hashlib.sha256(b"config-boot").hexdigest(),
                str_ckpt_run_id, "attempt-000", 10, str_ckpt_digest,
                js_initialization=None)
            js_seed, v_items = _seed_lineage(cluster, k_headers, "boot", str_active,
                                             js_training_run=js_boot_training_run)
            print(f"PASS: 种子导入 {js_seed['import_id']} SUCCEEDED，items={len(v_items)}，"
                  f"evidence 均 GET 200（run={str_run_id} 已由 boot 记录登记）")

            # 3) 三节点能力一致，且 seq 已反映导入（等待而不是"睡一觉"）。
            try:
                js_seen, _ = _wait_seq_advanced(cluster, cm.k_nodes, 1)
            except ConsistencyError as exc:
                _dump_failure_context(cluster, f"换主前能力一致判定失败: {exc}")
                return 1
            print(f"PASS: 换主前三节点能力一致（enabled={js_seen['enabled']} "
                  f"seq={js_seen['registration_seq']} watermark={js_seen['index_watermark']}）")

            # 4) 固定历史报告基线：用 GET 页（trace POST 响应形状与 GET 页不同）。
            js_created = _create_trace_report(
                cluster, k_headers,
                {"kind": "episode", "id": "robot/failover/boot/attempt-001"}, str_active)
            js_baseline = _snapshot_history_report(cluster, k_headers,
                                                   js_created["query_id"], str_active)
            # F1：换主前严格证明"run 节点**已登记**、但 initialized_from 边**尚不存在**"。
            # 两者都从成功返回的报告得出；未登记 root 会 404 并由 _create_trace_report 抛错，
            # 绝不能被当成"没有边"的证据。
            try:
                js_pre_run_report = _create_trace_report(cluster, k_headers, js_run_root,
                                                         str_active)
                str_pre_run_node = _root_node_id(js_pre_run_report)
            except RuntimeError as exc:
                _dump_failure_context(
                    cluster, f"换主前 run 根必须已登记且可查询（404/失败即失败）: {exc}")
                return 1
            if js_pre_run_report.get("nodes") and not any(
                    isinstance(js_node, dict) and js_node.get("node_id") == str_pre_run_node
                    and js_node.get("state") == "KNOWN"
                    for js_node in js_pre_run_report["nodes"]):
                _dump_failure_context(cluster, "换主前 run 根节点未处于 KNOWN 状态")
                return 1
            # 根存在但该关系尚未出现：预期 checkpoint 端节点不在报告中，边自然不存在。
            if _node_id_by_ref(js_pre_run_report, js_ckpt_ref) is not None:
                _dump_failure_context(cluster, "换主前 checkpoint 端节点已出现在 run 的 trace 中，"
                                               "无法用'边尚不存在'作为正向基线")
                return 1
            print(f"PASS: 换主前历史报告 query_id={js_baseline['query_id']}"
                  f"（sha={js_baseline['report_sha256'][:12]}…），"
                  f"run 根查询成功但 initialized_from 边尚未出现")

            # 4b) F1：换主前拍导出基线（CSV 原字节 + JSON 去 overlay），供换主后与旧 leader 复比。
            js_export_baseline = _snapshot_export_baseline(cluster, k_headers, str_active,
                                                          js_baseline["query_id"])
            # 分页基线：换主前用 limit=1 完整读一遍，作为独立基线与后续逐集合逐值比对。
            map_rows_baseline, js_meta_baseline = _read_all_report_pages(
                cluster, k_headers, str_active, js_baseline["query_id"], 1)
            _assert_pages_complete(map_rows_baseline, js_meta_baseline, "换主前 limit=1")
            n_rows_baseline = sum(len(map_rows_baseline[str_key]) for str_key in k_page_row_keys)
            print(f"PASS: 换主前导出基线已固定（CSV {len(js_export_baseline['csv'])} 字节），"
                  f"分页基线 {n_rows_baseline} 行")

            # 5) 停当前 Leader，剩余两节点选出新 Leader；旧 Leader 离线期间只做读验证。
            str_leader = _leader_of(cluster, cm.k_nodes)
            if not str_leader:
                _dump_failure_context(cluster, "未识别 Leader")
                return 1
            cluster.stop(str_leader)
            v_rest = [str_node for str_node in cm.k_nodes if str_node != str_leader]
            if not cluster.wait_ready(v_rest, 120):
                _dump_failure_context(cluster, "剩余节点未就绪")
                return 1
            str_new_leader = cluster.wait_leader(v_rest, 90)
            if not str_new_leader:
                _dump_failure_context(cluster, "剩余节点未选出新 Leader")
                return 1
            if str_new_leader == str_leader:
                _dump_failure_context(
                    cluster, f"停机节点 {str_leader} 仍被报为 Leader（未真正换主）")
                return 1
            str_active = str_new_leader

            # 6) 换主后（旧 Leader 仍离线）：能力与历史/导出的读连续必须成立。
            #    CV26 起复制边界对全体成员做严格门控：旧 Leader 未回归、peer 版本
            #    不可确认时，普通写入会返回 503 cluster_version_too_old。这里不把
            #    "缺少成员容量时的读通过"冒充成写入成功；写操作留到 5b 成员回归后。
            try:
                js_after, _ = _wait_consistent(cluster, v_rest)
            except ConsistencyError as exc:
                _dump_failure_context(cluster, f"换主后能力一致判定失败: {exc}")
                return 1
            try:
                _compare_history_report(cluster, k_headers, js_baseline, v_rest)
                _compare_export_against_baseline(cluster, k_headers, v_rest,
                                                 js_baseline["query_id"], js_export_baseline)
                map_rows_offline, js_meta_offline = _read_all_report_pages(
                    cluster, k_headers, str_active, js_baseline["query_id"], 1)
                _assert_pages_complete(map_rows_offline, js_meta_offline,
                                       "换主后旧 Leader 离线 limit=1")
                _assert_pages_match_baseline(map_rows_offline, map_rows_baseline,
                                             "换主后旧 Leader 离线 limit=1")
                if js_meta_offline["report_sha256"] != js_baseline["report_sha256"]:
                    raise RuntimeError(
                        f"旧 Leader 离线期间分页读到 report_sha256 "
                        f"{js_meta_offline['report_sha256']!r} 与基线不符")
            except RuntimeError as exc:
                _dump_failure_context(cluster, str(exc))
                return 1
            print(f"PASS: 换主后旧 Leader {str_leader} 仍离线时，新 Leader {str_new_leader} "
                  f"与剩余节点能力一致（seq={js_after['registration_seq']}），"
                  f"历史报告/导出读连续且与换主前基线一致")

            # 5b) 严格全员门控：把旧 Leader 作为 follower 重新拉起，确认 Leader 仍是
            #     换主后的节点（不是旧 Leader 复位），三节点一致后才允许写入。
            cluster.start(str_leader)
            if not cluster.wait_ready([str_leader], 120):
                _dump_failure_context(cluster, "旧 Leader 未重新就绪")
                return 1
            str_leader_after = cluster.wait_leader(cm.k_nodes, 90)
            if not str_leader_after:
                _dump_failure_context(cluster, "旧 Leader 回归后未选出 Leader")
                return 1
            if str_leader_after == str_leader:
                _dump_failure_context(
                    cluster, f"旧 Leader {str_leader} 回归后重新当选，换主结论失效")
                return 1
            if str_leader_after != str_new_leader:
                _dump_failure_context(
                    cluster,
                    f"旧 Leader 回归后 Leader 从 {str_new_leader} 变为 {str_leader_after}")
                return 1
            try:
                js_rejoined, _ = _wait_consistent(cluster, cm.k_nodes)
            except ConsistencyError as exc:
                _dump_failure_context(cluster, f"旧 Leader 回归后三节点一致判定失败: {exc}")
                return 1
            print(f"PASS: 旧 Leader {str_leader} 已作为 follower 回归，Leader 仍为 "
                  f"{str_leader_after}（distinct），三节点能力一致"
                  f"（seq={js_rejoined['registration_seq']}）")

            # F1：新事实里带一条 training_run（initialization checkpoint_ref），
            # 从而在换主后**新增**一条 run → checkpoint 的真实可遍历边。
            js_training_run = _mk_training_run_payload(
                str_run_id, "attempt-001", "snapshot-failover-001",
                hashlib.sha256(b"snapshot-failover").hexdigest(),
                hashlib.sha256(b"config-failover").hexdigest(),
                str_ckpt_run_id, "attempt-000", 10, str_ckpt_digest)
            # 同包补一条 checkpoint 事实：把 initialized_from 的 checkpoint 端点从
            # PENDING_REFERENCE 升为 KNOWN，impact(checkpoint) 才能反查到 run；
            # 只加 training_run 时 trace(run) 的该端点仍是 PENDING_REFERENCE，反查会停住。
            js_checkpoint = {"schema_version": 1, "run_id": str_ckpt_run_id,
                             "attempt_id": "attempt-000", "step": 10,
                             "inventory_file": "inventories/base-checkpoint.json",
                             "inventory_sha256": str_ckpt_digest}
            js_new, v_new_items = _seed_lineage(cluster, k_headers, "failover", str_active,
                                                js_training_run=js_training_run,
                                                js_checkpoint=js_checkpoint)
            n_seq_floor_after = js_after["registration_seq"] + 1
            try:
                js_advanced, _ = _wait_seq_advanced(cluster, cm.k_nodes, n_seq_floor_after)
            except ConsistencyError as exc:
                _dump_failure_context(cluster, f"换主后新事实未落盘: {exc}")
                return 1
            print(f"PASS: 换主后新导入 {js_new['import_id']} SUCCEEDED，"
                  f"items={len(v_new_items)}，三节点 seq 前进到 {js_advanced['registration_seq']}")

            # 6b) F1：新边可达——trace(run) 正向到 checkpoint，impact(checkpoint) 反向到 run，
            #     并校验该边自身的 evidence_ids 确实包含换主后这条 training_run 的证据。
            str_failover_record_id = f"{str_run_id}/failover/training/r1"
            try:
                str_expect_evidence = _training_run_item_evidence_id(
                    v_new_items, "training_run", str_failover_record_id)
            except RuntimeError as exc:
                _dump_failure_context(cluster, str(exc))
                return 1
            try:
                _verify_new_edge_reachable(cluster, k_headers, v_rest, js_run_root,
                                           js_ckpt_ref, str_expect_evidence)
            except RuntimeError as exc:
                _dump_failure_context(cluster, str(exc))
                return 1
            print("PASS: 换主后新增 initialized_from 边在存活节点可达，"
                  "且 evidence 含该 training_run 的记录证据")

            # 6c) F1：历史报告分页完整性（limit 1/2 迭代到终页）与导出固定内容。
            try:
                for n_limit in (1, 2):
                    map_rows, js_meta = _read_all_report_pages(
                        cluster, k_headers, str_active, js_baseline["query_id"], n_limit)
                    _assert_pages_complete(map_rows, js_meta, f"limit={n_limit}")
                    # 与换主前基线**逐类逐值按原序**比：某行被替换且总数不变也会失败。
                    _assert_pages_match_baseline(map_rows, map_rows_baseline,
                                                 f"limit={n_limit}")
                    if js_meta["report_sha256"] != js_baseline["report_sha256"]:
                        raise RuntimeError(
                            f"limit={n_limit} 分页读到 report_sha256 "
                            f"{js_meta['report_sha256']!r} 与基线不符")
                print("PASS: 历史报告分页完整（limit=1/2 到终页，计数逐类相符，"
                      "与换主前基线逐类逐值一致）")
                _compare_export_against_baseline(cluster, k_headers, v_rest,
                                                 js_baseline["query_id"], js_export_baseline)
            except RuntimeError as exc:
                _dump_failure_context(cluster, str(exc))
                return 1
            print("PASS: CSV 原字节与 JSON（去 overlay）导出在剩余节点一致")

            # 7) 历史报告：按固定 query_id 比稳定字段与 report_sha256（剔除动态 overlay）。
            try:
                _compare_history_report(cluster, k_headers, js_baseline, v_rest)
            except RuntimeError as exc:
                _dump_failure_context(cluster, str(exc))
                return 1
            print(f"PASS: 历史报告 {js_baseline['query_id']} 在剩余节点稳定一致")

            # 8) 旧 Leader 已作为 follower 回归（5b 已完成）：三节点再次一致，历史报告仍不变。
            str_leader_final = cluster.wait_leader(cm.k_nodes, 90)
            if not str_leader_final:
                _dump_failure_context(cluster, "旧 Leader 回归后未识别 Leader")
                return 1
            if str_leader_final == str_leader or str_leader_final != str_new_leader:
                _dump_failure_context(
                    cluster,
                    f"旧 Leader 回归后 Leader 不是换主后的节点：old={str_leader} "
                    f"new={str_new_leader} final={str_leader_final}")
                return 1
            try:
                js_final, _ = _wait_consistent(cluster, cm.k_nodes)
            except ConsistencyError as exc:
                _dump_failure_context(cluster, f"旧 Leader 回归后一致判定失败: {exc}")
                return 1
            if js_final["registration_seq"] < js_advanced["registration_seq"]:
                _dump_failure_context(
                    cluster,
                    f"旧 Leader 回归后 seq 回退 {js_advanced['registration_seq']} -> "
                    f"{js_final['registration_seq']}")
                return 1
            try:
                _compare_history_report(cluster, k_headers, js_baseline, cm.k_nodes)
                # F1：旧 Leader 也必须能看到换主后新增的边及其 evidence，并给出相同导出。
                _verify_new_edge_reachable(cluster, k_headers, [str_leader], js_run_root,
                                           js_ckpt_ref, str_expect_evidence)
                _compare_export_against_baseline(cluster, k_headers, [str_leader],
                                                 js_baseline["query_id"], js_export_baseline)
                map_rows_final, js_meta_final = _read_all_report_pages(
                    cluster, k_headers, str_leader, js_baseline["query_id"], 1)
                _assert_pages_complete(map_rows_final, js_meta_final, "旧 leader limit=1")
                # 旧 leader 的分页内容也必须与换主前基线逐集合逐值一致。
                _assert_pages_match_baseline(map_rows_final, map_rows_baseline,
                                             "旧 leader limit=1")
            except RuntimeError as exc:
                _dump_failure_context(cluster, str(exc))
                return 1
            print(f"PASS: 旧 Leader 回归后三节点能力一致（seq={js_final['registration_seq']}），"
                  f"历史报告/导出不变，新边与 evidence 可见")
            print("NOTE: F1 未覆盖 InstallSnapshot（另开独立脚本与阶段）/冲突决定/配额/pin，"
                  "本次不作为强验收结论")
            b_ok = True
            return 0
        finally:
            # 只停本次 Cluster 启动过的进程；不 pkill、不碰他人在跑的实例。
            cluster.stop_all()
    except Exception as exc:  # noqa: BLE001 - 顶层兜底：失败现场必须可保留
        print(f"FAIL: 未预期异常 {type(exc).__name__}: {exc}")
        traceback.print_exc()
        return 1
    finally:
        # Cluster 已创建（含 bootstrap/start 阶段失败）时，兜底收敛所有子进程，
        # 避免 inner finally 尚未挂上就漏清 Popen。
        if cluster is not None:
            try:
                cluster.stop_all()
            except Exception as exc:  # noqa: BLE001 - 清理不得掩盖原始失败
                print(f"WARN: 兜底清理集群进程出错: {exc}")
        if b_ok:
            shutil.rmtree(str_tmp, ignore_errors=True)
        else:
            # 任何失败退出（含上面的 return 1）都保留现场，便于事后定位。
            _retain_dir(str_tmp)


if __name__ == "__main__":
    raise SystemExit(main())
