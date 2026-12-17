"""线上反馈摆渡批次的真实接收、发布与血缘验收。

本文件只验证公开契约：``sp_admin feedback receive`` CLI、
``sp_admin.feedback.receive_feedback`` 公共 API、现有上传/发布 API、现有
``/v1/lineage`` 查询接口，以及 ``hdf5-to-lerobot-v3`` 成功任务的真实报告形状。

夹具是**合成**的便携批次：HDF5 字节只用于字节核验，不包含真实机器人数据。
所有真实调用都必须先由 ``SP_TEST_SERVER_BIN``（或仓库默认构建）提供后端；
没有后端时按 ``sp_server`` 的唯一入口跳过，配置错误则硬失败。

覆盖：
- §4.2 完整 HDF5 + 配套元数据 + 成功摘要 + logs_only + pending_full + 缺失 +
  摘要不符，逐项 ``receipt_status`` 与证据包路径/摘要；
- 同 transfer 修复承诺字节后重试；已登记 transfer 换清单必须冲突且不覆盖；
- 新 transfer 复用同一 raw 时幂等引用，同 episode 换内容时冲突；
- ``--skip-lineage`` 后再次接收补齐血缘；项目预检拒绝会话项目不符与静态令牌；
- 原生标签 ``online_feedback_episode_id`` / ``online_feedback_raw_sha256`` 驱动
  ``stored_as``，真实 Worker 形状转换报告驱动 ``converted_to`` / ``derived_from``；
- 声称 verified 的完整 session 建立 ``used_by_episode``，历史 missing 显式缺口，
  未使用模型的 not_applicable 不建推测边。
"""

from __future__ import annotations

import json
import time
import uuid
from pathlib import Path
from types import SimpleNamespace

import pytest
import requests

import sp_server
from sp_client.client import StorageClient
from sp_client.manifest import build_manifest
from sp_admin import cli as admin_cli
from test_feedback_bundle import (
    _episode,
    _metadata_row,
    _sha,
    _summary_row,
    _verified_binding,
    _write_bundle,
)

sp_server.server_bin_or_skip()

k_password = "feedback-receipt-password"
k_project_a_name = "feedback-receipt-a"
k_project_b_name = "feedback-receipt-b"


# ---------------------------------------------------------------------------
# 服务端夹具与通用 HTTP
# ---------------------------------------------------------------------------

def _login(str_endpoint: str, str_user: str, str_project: str) -> SimpleNamespace:
    for _ in range(60):
        res = requests.post(
            str_endpoint + "/v1/auth/login",
            json={"username": str_user, "password": k_password, "client": "program"},
            timeout=30,
        )
        if res.status_code != 503:
            break
        time.sleep(0.2)
    assert res.status_code == 200, res.text
    str_token = res.json()["session_token"]
    headers = {
        "Authorization": "Bearer " + str_token,
        "X-Project-ID": str_project,
    }
    res_project = requests.post(
        str_endpoint + "/v1/auth/project",
        headers=headers,
        json={"project_id": str_project},
        timeout=30,
    )
    assert res_project.status_code == 200, res_project.text
    return SimpleNamespace(token=str_token, headers=headers)


@pytest.fixture(scope="module")
def server(tmp_path_factory):
    path_root = tmp_path_factory.mktemp("feedback-receipt")
    str_project_a = sp_server.create_project(k_project_a_name, path_root)
    str_project_b = sp_server.create_project(k_project_b_name, path_root)
    sp_server.create_user(
        "feedback-admin", k_password,
        [(str_project_a, True), (str_project_b, True)],
        path_root, b_admin=True,
    )
    sp_server.create_user(
        "feedback-dedicated", k_password, [(str_project_a, True)], path_root,
    )
    str_static_token_b = sp_server.issue_token(str_project_b, path_root, b_write=True)
    proc, str_endpoint = sp_server.launch_distributed_server(
        path_root, str_log_tag="sp-feedback-receipt",
    )
    try:
        obj = SimpleNamespace(
            root=path_root,
            endpoint=str_endpoint,
            project=str_project_a,
            project_b=str_project_b,
            static_token_b=str_static_token_b,
            admin=_login(str_endpoint, "feedback-admin", str_project_a),
            dedicated=_login(str_endpoint, "feedback-dedicated", str_project_a),
            proc=proc,
        )
        res = requests.post(
            str_endpoint + "/v1/admin/features/lineage",
            headers={**obj.admin.headers, "Idempotency-Key": "feedback-receipt-lineage"},
            json={"enabled": True, "expected_revision": 0},
            timeout=30,
        )
        assert res.status_code == 200, res.text
        yield obj
    finally:
        sp_server.terminate(proc)


def _fresh_login_token(server: SimpleNamespace, str_project: str) -> str:
    """独立程序会话，避免测试辅助函数修改共享 session 的当前项目。"""

    return _login(server.endpoint, "feedback-admin", str_project).token


def _storage_client(server: SimpleNamespace, opt_token: str | None = None,
                    opt_project: str | None = None,
                    path_state_dir: Path | None = None,
                    b_select: bool = True) -> StorageClient:
    str_project = opt_project or server.project
    if opt_token is None:
        # 新登录会话已选中项目；不碰 server.admin 的共享令牌。
        str_token = _fresh_login_token(server, str_project)
        b_select = False
    else:
        str_token = opt_token
    client = StorageClient(
        server.endpoint, str_token, str_project=str_project,
        path_state_dir=str(path_state_dir or
                           (server.root / ("sp-client-" + uuid.uuid4().hex[:8]))),
    )
    if b_select:
        client.select_project(str_project)
    return client


def _trace(server: SimpleNamespace, str_kind: str, str_id: str,
           **fields) -> dict | None:
    body = {"root": {"kind": str_kind, "id": str_id, **fields}}
    res = requests.post(
        server.endpoint + "/v1/lineage/trace",
        headers={**server.admin.headers,
                 "Idempotency-Key": "feedback-trace-" + uuid.uuid4().hex},
        json=body,
        timeout=60,
    )
    if res.status_code == 404:
        return None
    assert res.status_code == 200, res.text
    return res.json()


def _wait_trace(server: SimpleNamespace, str_kind: str, str_id: str,
                fn_predicate, *, d_seconds: float = 20.0, **fields):
    deadline = time.time() + d_seconds
    while time.time() < deadline:
        page = _trace(server, str_kind, str_id, **fields)
        if page is not None and fn_predicate(page):
            return page
        time.sleep(0.2)
    page = _trace(server, str_kind, str_id, **fields)
    raise AssertionError(f"血缘查询未在 {d_seconds:.0f}s 内满足条件：{page!r}")


_TERMINAL_IMPORT_STATES = {"SUCCEEDED", "PARTIAL", "FAILED", "CANCELED"}


def _retryable_import_503(res: requests.Response) -> bool:
    """503 是否为文档化的可重试形状：``error.code == service_unavailable``。

    只认通用错误结构 ``{"error":{"code":"service_unavailable",...}}``（包含会话
    续期未提交这类观测到的失败）。非 JSON、结构不符或其它 503 业务码
    （``database_unavailable``/``node_not_member`` 等）一律返回 False，由调用方
    立即断言失败，避免真实故障被拖到 30s 截止后才暴露。
    """

    try:
        js_body = res.json()
    except ValueError:
        return False
    if not isinstance(js_body, dict):
        return False
    js_error = js_body.get("error")
    if not isinstance(js_error, dict):
        return False
    return js_error.get("code") == "service_unavailable"


def _wait_import_terminal(server: SimpleNamespace, str_import_id: str) -> dict:
    """轮询异步血缘导入到终态；接收登记返回的 import_id 不能直接当成功。

    导入队列由 Leader 的独立维护 worker 每 2s sweep 一次；创建本身只入队，
    QUEUED 任务最小年龄 1s 后即可被正常领取。故整体轮询窗口取 30s（2s sweep
    周期 + 1s 最小年龄 + 解析/终态余量），用单调时钟计量总耗时。

    GET 仅在 503 且错误码为 ``service_unavailable``（如会话续期未提交）时按服务端
    契约重试，避免瞬时 503 导致偶发失败；其它 503（含非 JSON/畸形正文与
    ``database_unavailable`` 等业务码）立即断言失败，不在 30s 截止内拖住真实故障。
    """

    deadline = time.monotonic() + 30.0
    js_task = {}
    str_last_retry = ""
    while time.monotonic() < deadline:
        res = requests.get(
            server.endpoint + f"/v1/lineage/imports/{str_import_id}",
            headers=server.admin.headers,
            timeout=30,
        )
        if res.status_code == 503 and _retryable_import_503(res):
            # 仅文档化的 503 service_unavailable 可重试；记下最近一次响应便于超时诊断。
            str_last_retry = res.text
            time.sleep(0.5)
            continue
        assert res.status_code == 200, res.text
        js_task = res.json()
        if js_task.get("state") in _TERMINAL_IMPORT_STATES:
            break
        time.sleep(0.2)
    str_diag = "" if not str_last_retry else f"（最近一次可重试 503：{str_last_retry}）"
    assert js_task.get("state") in _TERMINAL_IMPORT_STATES, f"{js_task!r}{str_diag}"
    assert js_task["state"] == "SUCCEEDED", js_task
    return js_task


def _import_items(server: SimpleNamespace, str_import_id: str) -> list[dict]:
    res = requests.get(
        server.endpoint + f"/v1/lineage/imports/{str_import_id}/items",
        headers=server.admin.headers,
        timeout=30,
    )
    assert res.status_code == 200, res.text
    return res.json()["items"]


def _summary_record_id(str_episode_id: str) -> str:
    """接收器为 summary 生成的稳定 record_id（用于把证据定位回具体 episode）。"""

    str_prefix, str_attempt = str_episode_id.rsplit("/attempt-", 1)
    str_canonical = f"{str_prefix}/attempt-{int(str_attempt)}"
    return "online-feedback/summary/" + _sha(str_canonical.encode())[:32]


def _get_evidence(server: SimpleNamespace, str_evidence_id: str) -> dict:
    res = requests.get(
        server.endpoint + f"/v1/lineage/evidence/{str_evidence_id}",
        headers=server.admin.headers,
        timeout=30,
    )
    assert res.status_code == 200, res.text
    js_evidence = res.json()
    assert js_evidence["evidence_id"] == str_evidence_id, js_evidence
    assert js_evidence["availability"]["state"] == "available", js_evidence
    assert js_evidence["consistency"] == "consistent", js_evidence
    return js_evidence


def _settle_lineage(server: SimpleNamespace, js_root: dict) -> dict:
    """接收输出中的 lineage 对象可能是 submitted/queued；按 import_id 收敛。"""

    lineage = js_root.get("lineage") or {}
    import_id = lineage.get("import_id")
    if import_id:
        _wait_import_terminal(server, import_id)
    return lineage


def _publish_lineage_records(server: SimpleNamespace, str_tag: str,
                             v_records: list[tuple[str, str, dict]]) -> dict:
    """经现有公开上传/发布/导入 API 登记外部记录；返回 import task 与 items。"""

    path_tmp = server.root / ("lineage-records-" + str_tag)
    path_tmp.mkdir(parents=True, exist_ok=True)
    (path_tmp / "records").mkdir(exist_ok=True)
    v_index_records = []
    v_files = []
    for n_ordinal, (str_type, str_record_id, js_payload) in enumerate(v_records):
        by_line = (json.dumps(js_payload, ensure_ascii=False) + "\n").encode()
        str_rel = f"records/{str_tag}-{n_ordinal}.jsonl"
        path_line = path_tmp / str_rel
        path_line.write_bytes(by_line)
        v_files.append((str_rel, by_line))
        v_index_records.append({
            "record_type": str_type,
            "payload_schema_version": 1,
            "record_id": str_record_id,
            "producer": {"component": "robot-fb/collector", "version": "fixture-1"},
            "occurred_at": js_payload["observed_at"],
            "event_seq": js_payload["event_seq"],
            "source": {
                "path": str_rel,
                "sha256": _sha(by_line),
                "locator": {"kind": "jsonl_line", "value": 1},
            },
            "correction": None,
        })
    js_index = {
        "schema_version": 1,
        "transfer_id": f"transfer-lineage-{str_tag}",
        "created_at": "2026-11-27T00:00:00Z",
        "records": v_index_records,
    }
    by_index = (json.dumps(js_index, ensure_ascii=False) + "\n").encode()
    path_index = path_tmp / "lineage-index.json"
    path_index.write_bytes(by_index)
    lst_files = [
        {"path": str_rel, "size_bytes": len(by_data), "sha256": _sha(by_data)}
        for str_rel, by_data in v_files
    ] + [{"path": "lineage-index.json", "size_bytes": len(by_index),
          "sha256": _sha(by_index)}]
    js_manifest = {
        "schema_version": 1,
        "transfer_id": f"transfer-lineage-{str_tag}",
        "created_at": "2026-11-27T00:00:00Z",
        "files": lst_files,
        "external_refs": [],
    }
    by_manifest = (json.dumps(js_manifest, ensure_ascii=False) + "\n").encode()
    path_manifest = path_tmp / "manifest.json"
    path_manifest.write_bytes(by_manifest)

    with _storage_client(server, path_state_dir=path_tmp / "sp_client") as client:
        blob_index = client.upload_file(path_index)
        blob_manifest = client.upload_file(path_manifest)
        v_entries = []
        for str_rel, _by_data in v_files:
            blob = client.upload_file(path_tmp / str_rel)
            v_entries.append({"path": str_rel, "role": "raw",
                              "blob_id": blob.str_blob_id})
        pkg = client.create_package()
        ver = client.create_version(pkg.str_package_id, 0, opt_note="lineage fixture")
        js_pkg_manifest = build_manifest(
            v_entries + [
                {"path": "lineage-index.json", "role": "auxiliary",
                 "blob_id": blob_index.str_blob_id},
                {"path": "manifest.json", "role": "auxiliary",
                 "blob_id": blob_manifest.str_blob_id},
            ],
            opt_device="robot-fb", opt_task="lineage-fixture",
        )
        res_manifest = client.set_manifest(pkg.str_package_id, ver.n_version,
                                           js_pkg_manifest)
        client.publish_version(pkg.str_package_id, ver.n_version,
                               res_manifest.str_manifest_digest)

    res_import = requests.post(
        server.endpoint + "/v1/lineage/imports",
        headers={**server.admin.headers,
                 "Idempotency-Key": "feedback-lineage-" + str_tag},
        json={
            "source_ref": {
                "package_id": pkg.str_package_id,
                "version": ver.n_version,
                "manifest_digest": res_manifest.str_manifest_digest,
            },
            "index_path": "lineage-index.json",
            "index_sha256": _sha(by_index),
            "transfer_manifest_path": "manifest.json",
            "transfer_manifest_sha256": _sha(by_manifest),
            "transfer_id": f"transfer-lineage-{str_tag}",
        },
        timeout=60,
    )
    assert res_import.status_code == 202, res_import.text
    str_import_id = res_import.json()["import_id"]
    js_task = _wait_import_terminal(server, str_import_id)
    return {"task": js_task, "items": _import_items(server, str_import_id),
            "import_id": str_import_id}


def _runtime_loaded_payload(str_suffix: str, str_service_run: str) -> dict:
    return {
        "schema_version": 1,
        "event_type": "loaded",
        "event_seq": 1,
        "robot_id": "robot-fb",
        "deployment_id": f"deployment-{str_suffix}",
        "service_run_id": str_service_run,
        "boot_id": str(uuid.uuid4()),
        "systemd_invocation_id": uuid.uuid4().hex,
        "release_id": f"release-{str_suffix}",
        "release_sha256": "a" * 64,
        "runtime_id": f"runtime-{str_suffix}",
        "runtime_manifest_sha256": "b" * 64,
        "model_inventory_sha256": _sha(("model-" + str_suffix).encode()),
        "normalization_sha256": "c" * 64,
        "io_mapping_sha256": "d" * 64,
        "inference_config_sha256": "e" * 64,
        "load_status": "succeeded",
        "selftest": "passed",
        "ready": True,
        "observed_at": "2026-11-27T09:00:00Z",
        "failure_reason": None,
    }


def _receiver():
    try:
        from sp_admin import feedback
    except ImportError as exc:  # pragma: no cover - 依赖实现未落地时给出明确原因
        pytest.fail(f"接收器 API 尚未可用（sp_admin.feedback）: {exc}", pytrace=False)
    if not hasattr(feedback, "receive_feedback"):
        pytest.fail("sp_admin.feedback 缺少 receive_feedback", pytrace=False)
    return feedback


def _receive(server: SimpleNamespace, path_bundle: Path, path_state: Path,
             *, b_register_lineage: bool = True, opt_client=None):
    feedback = _receiver()
    if opt_client is not None:
        return feedback.receive_feedback(
            path_bundle, path_state, client=opt_client,
            received_by="receiver-001", handed_over_by="operator-007",
            register_lineage=b_register_lineage,
        )
    with _storage_client(server, path_state_dir=path_state / "sp_client") as client:
        return feedback.receive_feedback(
            path_bundle, path_state, client=client,
            received_by="receiver-001", handed_over_by="operator-007",
            register_lineage=b_register_lineage,
        )


def _run_cli(capsys, v_args: list[str]) -> tuple[int, dict | None, str]:
    capsys.readouterr()
    rc = admin_cli.main(["feedback", "receive", *v_args])
    captured = capsys.readouterr()
    text = captured.out.strip()
    js_report = None
    if text:
        try:
            js_report = json.loads(text)
        except ValueError:
            js_report = None
    return rc, js_report, (captured.err or "")


# ---------------------------------------------------------------------------
# 合成批次
# ---------------------------------------------------------------------------

def _episode_id(str_suffix: str, n_attempt: int) -> str:
    return f"robot-fb/batch-{str_suffix}/attempt-{n_attempt:06d}"


def _verified_fields(str_suffix: str, str_service: str | None = None) -> dict:
    binding = _verified_binding("")
    binding["service_run_id"] = str_service or f"service-run-{str_suffix}"
    binding["release_id"] = f"release-{str_suffix}"
    binding["deployment_id"] = f"deployment-{str_suffix}"
    binding["runtime_id"] = f"runtime-{str_suffix}"
    return {
        "deployment_ref": binding,
        "model_sha256": _sha(("model-" + str_suffix).encode()),
        "model_digest_scope": "deployment_model_file_inventory",
    }


def _legacy_fields() -> dict:
    return {
        "deployment_ref": {
            "identity_status": "missing",
            "missing_reason": "legacy_record_without_runtime_session",
        },
        "model_sha256": None,
        "model_digest_scope": None,
    }


def _not_applicable_fields() -> dict:
    return {
        "deployment_ref": {"identity_status": "not_applicable"},
        "model_version": None,
        "model_sha256": None,
        "model_digest_scope": None,
    }


def _write_mixed_bundle(path_root: Path, str_transfer_id: str, str_suffix: str) -> dict:
    """§4.1 混合批次：完整异常、成功摘要、未保存日志、pending、缺失、摘要不符。"""

    str_full = _episode_id(str_suffix, 1)
    str_summary = _episode_id(str_suffix, 2)
    str_logs = _episode_id(str_suffix, 3)
    str_pending = _episode_id(str_suffix, 4)
    str_missing = _episode_id(str_suffix, 5)
    str_bad = _episode_id(str_suffix, 6)

    js_full_fields = _verified_fields(str_suffix)
    js_summary_fields = {
        **_legacy_fields(),
        "model_version": "robotic-policy-v2.3.0",
    }
    js_logs_fields = _not_applicable_fields()
    js_missing_fields = _legacy_fields()
    js_bad_fields = _legacy_fields()

    by_full_raw = b"\x89HDF\r\n\x1a\nfeedback-full-" + str_suffix.encode()
    by_missing_raw = b"\x89HDF\r\n\x1a\nfeedback-missing-" + str_suffix.encode()
    by_bad_raw = b"\x89HDF\r\n\x1a\nfeedback-bad-" + str_suffix.encode()

    lst_episodes = [
        _episode(str_full, "full", f"metadata/attempt-000001.json",
                 f"raw/episode_{str_suffix}_1.hdf5",
                 log_paths=["logs/events.jsonl.gz"], priority="urgent"),
        _episode(str_summary, "summary_only", priority="normal"),
        _episode(str_logs, "logs_only", log_paths=["logs/events.jsonl.gz"],
                 priority="urgent"),
        _episode(str_pending, "pending_full", priority="normal"),
        _episode(str_missing, "full", f"metadata/attempt-000005.json",
                 f"raw/episode_{str_suffix}_5.hdf5", priority="normal"),
        _episode(str_bad, "full", f"metadata/attempt-000006.json",
                 f"raw/episode_{str_suffix}_6.hdf5", priority="normal"),
    ]
    lst_rows = [
        _summary_row(str_full, delivery_mode="full", **js_full_fields),
        _summary_row(
            str_summary, delivery_mode="summary_only", outcome="success",
            events=[], **js_summary_fields,
        ),
        _summary_row(
            str_logs, delivery_mode="logs_only", recording_status="not_saved",
            outcome="ambiguous", outcome_source=None, marked_by=None, marked_at=None,
            events=[{"type": "recorder_error", "at": "2026-10-14T08:20:30Z",
                     "source": "runtime_log"}],
            **js_logs_fields,
        ),
        _summary_row(str_pending, delivery_mode="pending_full"),
        _summary_row(str_missing, delivery_mode="full", **js_missing_fields),
        _summary_row(str_bad, delivery_mode="full", **js_bad_fields),
    ]
    dict_metadata = {
        "metadata/attempt-000001.json": _metadata_row(str_full, **js_full_fields),
        "metadata/attempt-000005.json": _metadata_row(str_missing, **js_missing_fields),
        "metadata/attempt-000006.json": _metadata_row(str_bad, **js_bad_fields),
    }
    dict_raw = {
        f"raw/episode_{str_suffix}_1.hdf5": by_full_raw,
        f"raw/episode_{str_suffix}_5.hdf5": by_missing_raw,
        f"raw/episode_{str_suffix}_6.hdf5": by_bad_raw,
    }
    js_manifest = _write_bundle(
        path_root,
        lst_episodes,
        lst_rows,
        dict_metadata=dict_metadata,
        dict_raw=dict_raw,
        dict_logs={"logs/events.jsonl.gz": b"feedback-log-bytes\n"},
        dict_extra={"README.txt": ("test batch " + str_transfer_id + "\n").encode()},
        js_manifest_patch={
            "transfer_id": str_transfer_id,
            "created_at": "2026-11-27T10:00:00Z",
        },
        opt_delete=(f"raw/episode_{str_suffix}_5.hdf5",),
        dict_corrupt={f"raw/episode_{str_suffix}_6.hdf5": b"corrupted-" + b"x" * 32},
    )
    return {
        "manifest": js_manifest,
        "episode_ids": {
            "full": str_full,
            "summary": str_summary,
            "logs": str_logs,
            "pending": str_pending,
            "missing": str_missing,
            "bad": str_bad,
        },
        "raw_bytes": by_full_raw,
        "summary_bytes": (path_root / "episode_summaries.jsonl").read_bytes(),
    }


def _write_single_full_bundle(path_root: Path, str_transfer_id: str, str_suffix: str,
                              *, b_write_raw: bool = True,
                              by_raw: bytes | None = None,
                              str_service: str | None = None) -> dict:
    str_episode = _episode_id(str_suffix, 1)
    js_fields = _verified_fields(str_suffix, str_service)
    by_raw = by_raw if by_raw is not None else (
        b"\x89HDF\r\n\x1a\nfeedback-single-" + str_suffix.encode())
    str_raw_rel = f"raw/episode_{str_suffix}.hdf5"
    str_meta_rel = f"metadata/attempt-{str_suffix}.json"
    _write_bundle(
        path_root,
        [_episode(str_episode, "full", str_meta_rel, str_raw_rel,
                  log_paths=["logs/events.jsonl.gz"], priority="urgent")],
        [_summary_row(str_episode, delivery_mode="full", **js_fields)],
        dict_metadata={str_meta_rel: _metadata_row(str_episode, **js_fields)},
        dict_raw={str_raw_rel: by_raw},
        dict_logs={"logs/events.jsonl.gz": b"feedback-log-bytes\n"},
        dict_extra={"README.txt": b"single full batch\n"},
        js_manifest_patch={
            "transfer_id": str_transfer_id,
            "created_at": "2026-11-27T10:00:00Z",
        },
        opt_delete=() if b_write_raw else (str_raw_rel,),
    )
    return {
        "episode_id": str_episode,
        "raw_path": str_raw_rel,
        "metadata_path": str_meta_rel,
        "raw_bytes": by_raw,
        "service_run_id": js_fields["deployment_ref"]["service_run_id"],
        "release_id": js_fields["deployment_ref"]["release_id"],
    }


# ---------------------------------------------------------------------------
# 证据包与血缘断言
# ---------------------------------------------------------------------------

def _manifest_entries(client: StorageClient, js_pin: dict) -> dict[str, dict]:
    info = client.get_version(js_pin["package_id"], int(js_pin["version"]))
    assert info.str_state == "PUBLISHED", info
    assert info.opt_manifest_digest == js_pin["manifest_digest"], (
        info.opt_manifest_digest, js_pin["manifest_digest"])
    return {entry["path"]: entry for entry in info.entries()}


def _item_by_episode(js_result: dict, str_episode_id: str) -> dict:
    v_items = [item for item in js_result["items"]
               if item.get("episode_id") == str_episode_id]
    assert len(v_items) == 1, js_result
    return v_items[0]


def _assert_evidence_entry(client: StorageClient, js_evidence: dict,
                           str_path: str, str_sha256: str,
                           opt_size: int | None = None) -> dict:
    entries = _manifest_entries(client, js_evidence)
    assert str_path in entries, (str_path, sorted(entries))
    entry = entries[str_path]
    assert entry["sha256"] == str_sha256, (entry, str_sha256)
    if opt_size is not None:
        assert entry["size"] == opt_size, (entry, opt_size)
    return entry


def _assert_raw_publication(server: SimpleNamespace, js_item: dict,
                            str_episode_id: str, by_raw: bytes) -> dict:
    raw = js_item.get("raw")
    assert raw is not None, js_item
    assert raw["sha256"] == _sha(by_raw), raw
    assert raw["size_bytes"] == len(by_raw), raw
    with _storage_client(server, path_state_dir=server.root / "verify-client") as client:
        info = client.get_version(raw["package_id"], int(raw["version"]))
        assert info.str_state == "PUBLISHED", info
        assert info.opt_manifest_digest == raw["manifest_digest"], info
        entries = {entry["path"]: entry for entry in info.entries()}
        assert raw["package_path"] in entries, (raw, sorted(entries))
        v_raw_entries = [entry for entry in info.entries()
                         if entry.get("role") == "raw"]
        assert len(v_raw_entries) == 1, v_raw_entries
        entry = entries[raw["package_path"]]
        assert entry["role"] == "raw", entry
        assert entry["sha256"] == raw["sha256"], entry
        # GET version 的线上条目字段是 size（不是 size_bytes）。
        assert entry["size"] == raw["size_bytes"], entry
        tags = (info.opt_manifest or {}).get("metadata", {}).get("tags", {})
        assert tags.get("online_feedback_episode_id") == str_episode_id, tags
        assert tags.get("online_feedback_raw_sha256") == raw["sha256"], tags
    return raw


def _hdf5_raw_package_ids(server: SimpleNamespace) -> set[str]:
    """只统计含 HDF5 role=raw 的包，避免把冲突回执/证据包算成新原始包。"""

    v_ids: set[str] = set()
    with _storage_client(server) as client:
        for pkg in client.list_packages(n_limit=200).v_items:
            if pkg.n_latest_version <= 0:
                continue
            info = client.get_version(pkg.str_package_id, pkg.n_latest_version)
            if info.str_state != "PUBLISHED":
                continue
            if any(entry.get("role") == "raw"
                   and str(entry.get("path", "")).lower().endswith((".hdf5", ".h5"))
                   for entry in info.entries()):
                v_ids.add(pkg.str_package_id)
    return v_ids


def _node_by_ref(page: dict, str_kind: str, str_id: str, **fields) -> dict | None:
    for node in page.get("nodes") or []:
        ref = node.get("ref") or {}
        if ref.get("kind") != str_kind or ref.get("id") != str_id:
            continue
        if any(ref.get(key) != value for key, value in fields.items()):
            continue
        return node
    return None


def _require_node(page: dict, str_kind: str, str_id: str, **fields) -> dict:
    node = _node_by_ref(page, str_kind, str_id, **fields)
    assert node is not None, (
        f"缺少节点 {str_kind}:{str_id} {fields}，实际={page.get('nodes')!r}")
    return node


def _edges_between(page: dict, str_type: str, str_from: str, str_to: str) -> list[dict]:
    return [edge for edge in page.get("edges") or []
            if edge.get("type") == str_type
            and edge.get("from_node_id") == str_from
            and edge.get("to_node_id") == str_to]


def _assert_service_link(page: dict, str_episode_id: str, str_service_run: str) -> None:
    js_episode = _require_node(page, "episode", str_episode_id)
    js_service = _require_node(page, "service", str_service_run)
    v_edges = _edges_between(page, "used_by_episode",
                             js_service["node_id"], js_episode["node_id"])
    assert len(v_edges) == 1, (
        "缺少 used_by_episode service -> episode，实际边="
        + json.dumps(page.get("edges"), ensure_ascii=False))
    assert v_edges[0].get("evidence_ids"), v_edges[0]


def _assert_no_service_link(page: dict, str_episode_id: str) -> None:
    js_episode = _require_node(page, "episode", str_episode_id)
    v_edges = [edge for edge in page.get("edges") or []
               if edge.get("type") == "used_by_episode"
               and edge.get("to_node_id") == js_episode["node_id"]]
    assert v_edges == [], v_edges


def _assert_evidence_pin(server: SimpleNamespace, js_result: dict,
                         path_tmp: Path) -> dict:
    evidence = js_result["evidence"]
    assert evidence["path"] == "receipt.json", evidence
    path_tmp.mkdir(parents=True, exist_ok=True)
    with _storage_client(server, path_state_dir=path_tmp / "evidence-client") as client:
        entries = _manifest_entries(client, evidence)
        entry = entries["receipt.json"]
        assert entry["sha256"] == evidence["receipt_sha256"], (entry, evidence)
        path_receipt = path_tmp / "receipt.json"
        client.download_blob(entry["blob_id"], path_receipt)
    by_receipt = path_receipt.read_bytes()
    assert _sha(by_receipt) == evidence["receipt_sha256"], evidence
    js_receipt = json.loads(by_receipt)
    assert js_receipt["transfer_id"] == js_result["transfer_id"], js_receipt
    assert js_receipt["batch_status"] == js_result["batch_status"], js_receipt
    map_receipt = {item["episode_id"]: item for item in js_receipt.get("items", [])}
    for js_item in js_result["items"]:
        assert map_receipt[js_item["episode_id"]]["receipt_status"] == \
            js_item["receipt_status"], js_receipt
    return js_receipt


def _assert_item_evidence(server: SimpleNamespace, js_evidence: dict,
                          js_item: dict, path_tmp: Path) -> None:
    with _storage_client(server, path_state_dir=path_tmp / "item-evidence") as client:
        summary = js_item.get("summary")
        if summary is not None:
            _assert_evidence_entry(client, js_evidence, summary["evidence_path"],
                                   summary["sha256"], summary.get("size_bytes"))
        metadata = js_item.get("metadata")
        if metadata is not None:
            _assert_evidence_entry(client, js_evidence, metadata["evidence_path"],
                                   metadata["sha256"], metadata.get("size_bytes"))
        for js_log in js_item.get("logs") or []:
            if isinstance(js_log, dict) and js_log.get("evidence_path"):
                _assert_evidence_entry(client, js_evidence, js_log["evidence_path"],
                                       js_log["sha256"], js_log.get("size_bytes"))


# ---------------------------------------------------------------------------
# 用例
# ---------------------------------------------------------------------------

def test_receive_mixed_portable_batch_and_evidence(server, tmp_path):
    """完整/摘要/日志/pending/缺失/摘要不符逐项登记，并核对证据与真实发布。"""

    str_suffix = "mixed"
    str_transfer = "transfer-feedback-mixed-001"
    path_bundle = tmp_path / ("online_feedback_" + str_transfer)
    fixture = _write_mixed_bundle(path_bundle, str_transfer, str_suffix)
    path_state = tmp_path / "state-mixed"
    str_service_run = f"service-run-{str_suffix}"

    # 先登记真实契约形状的运行加载事实，验证后续 summary 的 service 连接确实汇聚到
    # 同一 service，而不是只检查一个孤立占位节点。
    js_runtime_task = _publish_lineage_records(
        server, "runtime-" + str_suffix,
        [("runtime_loaded", f"{str_service_run}/loaded/1",
          _runtime_loaded_payload(str_suffix, str_service_run))],
    )
    js_runtime_item = next(
        item for item in js_runtime_task["items"]
        if item["record_type"] == "runtime_loaded")
    assert js_runtime_item["status"] == "accepted", js_runtime_item

    js_result = _receive(server, path_bundle, path_state)
    lineage = _settle_lineage(server, js_result)
    assert lineage.get("import_id"), lineage

    assert js_result["transfer_id"] == str_transfer
    assert js_result["batch_status"] == "partial", js_result
    assert isinstance(js_result["batch_issues"], list), js_result
    assert js_result["replayed"] is False, js_result
    assert js_result["evidence"]["path"] == "receipt.json"

    map_items = {item["episode_id"]: item for item in js_result["items"]}
    assert set(map_items) == set(fixture["episode_ids"].values())

    # 完整异常：唯一 raw 包发布，标签驱动 stored_as；summary/metadata/log 进证据包。
    js_full = map_items[fixture["episode_ids"]["full"]]
    assert js_full["receipt_status"] == "imported", js_full
    assert js_full["issues"] == [], js_full
    raw = _assert_raw_publication(server, js_full, fixture["episode_ids"]["full"],
                                  fixture["raw_bytes"])
    assert raw["transfer_path"] == f"raw/episode_{str_suffix}_1.hdf5", raw
    assert js_full["summary"]["transfer_path"] == "episode_summaries.jsonl"
    assert js_full["summary"]["line"] >= 1
    assert js_full["metadata"]["transfer_path"] == "metadata/attempt-000001.json"

    # 成功摘要与未保存日志不冒充原始包。
    js_summary = map_items[fixture["episode_ids"]["summary"]]
    assert js_summary["receipt_status"] == "summary_received", js_summary
    assert js_summary["raw"] is None, js_summary
    assert js_summary["summary"] is not None
    js_logs = map_items[fixture["episode_ids"]["logs"]]
    assert js_logs["receipt_status"] == "logs_received", js_logs
    assert js_logs["raw"] is None, js_logs
    assert js_logs["logs"], js_logs

    # 容量原因 pending_full 不得被算作 imported/missing。
    js_pending = map_items[fixture["episode_ids"]["pending"]]
    assert js_pending["receipt_status"] == "pending_full", js_pending
    assert js_pending["raw"] is None, js_pending

    # 承诺文件缺失与摘要不符必须逐项登记，且不发布原始包。
    js_missing = map_items[fixture["episode_ids"]["missing"]]
    assert js_missing["receipt_status"] == "missing", js_missing
    assert js_missing["raw"] is None, js_missing
    assert any(issue.get("status") == "missing" for issue in js_missing["issues"]), js_missing
    js_bad = map_items[fixture["episode_ids"]["bad"]]
    assert js_bad["receipt_status"] == "checksum_failed", js_bad
    assert js_bad["raw"] is None, js_bad
    assert any(issue.get("status") == "checksum_failed" for issue in js_bad["issues"]), js_bad

    _assert_evidence_pin(server, js_result, tmp_path)
    _assert_item_evidence(server, js_result["evidence"], js_full, tmp_path)

    # 状态目录必须持久化可重放事实（只核对包含 transfer 的 JSON，不绑定内部文件名）。
    v_state_files = [path for path in path_state.rglob("*") if path.is_file()]
    assert v_state_files, path_state
    assert any(str_transfer in path.read_text("utf-8", errors="replace")
               for path in v_state_files), v_state_files

    # 同批重放：同一证据/包，不新增原始 HDF5 包（回执证据不混入原始包计数）。
    v_raw_before = _hdf5_raw_package_ids(server)
    js_again = _receive(server, path_bundle, path_state)
    assert js_again["replayed"] is True, js_again
    assert js_again["evidence"]["package_id"] == js_result["evidence"]["package_id"]
    assert js_again["evidence"]["version"] == js_result["evidence"]["version"]
    assert _hdf5_raw_package_ids(server) == v_raw_before

    # 血缘：运行加载与 episode 使用必须汇聚到同一 service 节点。
    page_full = _wait_trace(
        server, "episode", fixture["episode_ids"]["full"],
        lambda page: _node_by_ref(page, "service", str_service_run) is not None,
    )
    _assert_service_link(page_full, fixture["episode_ids"]["full"], str_service_run)
    js_service = _require_node(page_full, "service", str_service_run)
    js_release = _require_node(page_full, "release", f"release-{str_suffix}")
    v_loaded = _edges_between(page_full, "loaded_by_service",
                              js_release["node_id"], js_service["node_id"])
    v_used = _edges_between(page_full, "used_by_episode",
                            js_service["node_id"],
                            _require_node(page_full, "episode",
                                          fixture["episode_ids"]["full"])["node_id"])
    assert len(v_loaded) == 1, page_full.get("edges")
    assert len(v_used) == 1, page_full.get("edges")
    assert js_runtime_item["evidence_id"] in v_loaded[0]["evidence_ids"], v_loaded[0]
    assert v_used[0]["evidence_ids"], v_used[0]
    # 接收导入的 episode_summary evidence 必须精确落在 used_by_episode 上。
    v_import_items = _import_items(server, lineage["import_id"])
    set_used_evidence = set(v_used[0]["evidence_ids"])
    v_summary_items = [js_item for js_item in v_import_items
                       if js_item["record_type"] == "episode_summary"
                       and js_item.get("evidence_id") in set_used_evidence]
    assert len(v_summary_items) == 1, (
        "used_by_episode evidence 应恰有一条 summary 记录: "
        + json.dumps(v_used, ensure_ascii=False))

    # 历史 missing：先固定到具体 episode 的 episode_summary 证据，再核对精确 gap。
    # 这样不会因为同一批次中其他未锚定缺口而假通过。
    str_legacy_record_id = _summary_record_id(fixture["episode_ids"]["summary"])
    v_legacy_items = [js_item for js_item in v_import_items
                      if js_item["record_type"] == "episode_summary"
                      and js_item["record_id"] == str_legacy_record_id]
    assert len(v_legacy_items) == 1, v_import_items
    js_legacy_item = v_legacy_items[0]
    assert js_legacy_item["status"] == "accepted", js_legacy_item
    js_legacy_evidence = _get_evidence(server, js_legacy_item["evidence_id"])
    assert js_legacy_evidence["record_type"] == "episode_summary"
    assert js_legacy_evidence["record_id"] == str_legacy_record_id
    assert js_legacy_evidence["record_sha256"] == js_legacy_item["record_sha256"]
    assert js_legacy_evidence["source"]["path"].startswith("lineage/summary-")

    page_legacy = _trace(server, "episode", fixture["episode_ids"]["summary"])
    assert page_legacy is not None, "历史 missing 摘要应保留 episode 节点与缺口"
    _require_node(page_legacy, "episode", fixture["episode_ids"]["summary"])
    _assert_no_service_link(page_legacy, fixture["episode_ids"]["summary"])
    assert {"field": "deployment_ref.service_run_id",
            "reason": "REFERENCE_MISSING"} in (page_legacy.get("gaps") or []), \
        page_legacy
    page_not_applicable = _trace(server, "episode", fixture["episode_ids"]["logs"])
    assert page_not_applicable is not None
    _assert_no_service_link(page_not_applicable, fixture["episode_ids"]["logs"])


def test_retry_restored_bytes_then_changed_manifest_conflict(server, tmp_path):
    """缺失 raw 恢复为承诺字节后可导入；同 transfer 换清单必须冲突且不覆盖。"""

    str_suffix = "retry"
    str_transfer = "transfer-feedback-retry-001"
    path_bundle = tmp_path / ("online_feedback_" + str_transfer)
    fixture = _write_single_full_bundle(
        path_bundle, str_transfer, str_suffix, b_write_raw=False)
    path_state = tmp_path / "state-retry"

    js_first = _receive(server, path_bundle, path_state)
    _settle_lineage(server, js_first)
    js_item = _item_by_episode(js_first, fixture["episode_id"])
    assert js_item["receipt_status"] == "missing", js_item
    assert js_item["raw"] is None, js_item
    v_raw_before = _hdf5_raw_package_ids(server)

    # 恢复清单承诺的精确字节；同一 manifest 重试必须成功且只建一个 raw 包。
    path_raw = path_bundle / fixture["raw_path"]
    path_raw.parent.mkdir(parents=True, exist_ok=True)
    path_raw.write_bytes(fixture["raw_bytes"])
    js_second = _receive(server, path_bundle, path_state)
    _settle_lineage(server, js_second)
    js_item = _item_by_episode(js_second, fixture["episode_id"])
    assert js_item["receipt_status"] == "imported", js_item
    raw = _assert_raw_publication(server, js_item, fixture["episode_id"],
                                  fixture["raw_bytes"])
    v_raw_after_ok = _hdf5_raw_package_ids(server)
    assert v_raw_after_ok - v_raw_before == {raw["package_id"]}, (
        v_raw_before, v_raw_after_ok)

    # 同一 transfer 换清单（不同原始字节、内部仍自洽）：返回 rejected/conflict，
    # 冻结的原始 pin 与 HDF5 原始包集合都不变。
    path_bundle_changed = tmp_path / ("online_feedback_" + str_transfer + "_changed")
    fixture_changed = _write_single_full_bundle(
        path_bundle_changed, str_transfer, str_suffix,
        by_raw=b"\x89HDF\r\n\x1a\nchanged-promised-bytes-" + str_suffix.encode(),
    )
    js_conflict = _receive(server, path_bundle_changed, path_state)
    assert js_conflict["batch_status"] in {"rejected", "partial"}, js_conflict
    changed_item = next(
        item for item in js_conflict["items"]
        if item["episode_id"] == fixture_changed["episode_id"])
    assert changed_item["receipt_status"] == "conflict", changed_item
    assert changed_item["raw"] is None, changed_item
    assert js_conflict["evidence"]["path"] == "receipt.json"
    _assert_evidence_pin(server, js_conflict, tmp_path / "conflict-evidence")
    with _storage_client(server) as client:
        info = client.get_version(raw["package_id"], int(raw["version"]))
        assert info.opt_manifest_digest == raw["manifest_digest"]
    assert _hdf5_raw_package_ids(server) == v_raw_after_ok


def test_new_transfer_reuses_raw_and_changed_raw_conflicts(server, tmp_path):
    """新 transfer 同内容引用原包；同 episode 不同内容登记冲突，不覆盖。"""

    str_suffix = "reuse"
    fixture = _write_single_full_bundle(
        tmp_path / "bundle-reuse-1", "transfer-feedback-reuse-001", str_suffix)
    js_first = _receive(server, tmp_path / "bundle-reuse-1", tmp_path / "state-reuse")
    _settle_lineage(server, js_first)
    js_item = _item_by_episode(js_first, fixture["episode_id"])
    assert js_item["receipt_status"] == "imported", js_item
    raw_first = js_item["raw"]
    assert raw_first is not None
    v_raw_first = _hdf5_raw_package_ids(server)

    fixture_again = _write_single_full_bundle(
        tmp_path / "bundle-reuse-2", "transfer-feedback-reuse-002", str_suffix)
    # 不同的 state-dir / transfer：服务端预留索引必须返回同一固定 pin，不能因本地
    # 目录没有历史而新建第二个 raw 包。
    js_second = _receive(server, tmp_path / "bundle-reuse-2",
                         tmp_path / "state-reuse-2")
    _settle_lineage(server, js_second)
    js_again = _item_by_episode(js_second, fixture_again["episode_id"])
    assert js_again["receipt_status"] == "already_received", js_again
    assert js_again["raw"]["package_id"] == raw_first["package_id"], js_again
    assert js_again["raw"]["version"] == raw_first["version"], js_again
    assert js_again["raw"]["manifest_digest"] == raw_first["manifest_digest"], js_again
    assert _hdf5_raw_package_ids(server) == v_raw_first

    fixture_changed = _write_single_full_bundle(
        tmp_path / "bundle-reuse-3", "transfer-feedback-reuse-003", str_suffix,
        by_raw=b"\x89HDF\r\n\x1a\nfeedback-changed-raw-" + str_suffix.encode(),
    )
    js_conflict = _receive(server, tmp_path / "bundle-reuse-3",
                           tmp_path / "state-reuse-3")
    assert js_conflict["batch_status"] in {"rejected", "partial"}, js_conflict
    js_changed = _item_by_episode(js_conflict, fixture_changed["episode_id"])
    assert js_changed["receipt_status"] == "conflict", js_changed
    assert js_changed["raw"] is None, js_changed
    assert js_conflict["evidence"]["path"] == "receipt.json"
    js_receipt = _assert_evidence_pin(server, js_conflict,
                                      tmp_path / "reuse-conflict-evidence")
    map_receipt = {item["episode_id"]: item for item in js_receipt["items"]}
    assert map_receipt[fixture_changed["episode_id"]]["receipt_status"] == "conflict"
    assert _hdf5_raw_package_ids(server) == v_raw_first
    with _storage_client(server) as client:
        info = client.get_version(raw_first["package_id"], int(raw_first["version"]))
        assert info.opt_manifest_digest == raw_first["manifest_digest"]


def test_skip_lineage_then_register_link(server, tmp_path, capsys):
    """--skip-lineage 先只发布；再次接收补齐血缘，不重复建包。"""

    str_suffix = "skiplineage"
    str_transfer = "transfer-feedback-skip-001"
    fixture = _write_single_full_bundle(
        tmp_path / "bundle-skip", str_transfer, str_suffix)
    path_state = tmp_path / "state-skip"
    path_token = tmp_path / "session.token"
    path_token.write_text(server.admin.token + "\n", encoding="utf-8")

    v_base = [
        "--input", str(tmp_path / "bundle-skip"),
        "--state-dir", str(path_state),
        "--endpoint", server.endpoint,
        "--project", server.project,
        "--received-by", "receiver-001",
        "--handed-over-by", "operator-007",
        "--token-file", str(path_token),
        "--json",
    ]
    rc, js_skip, str_err = _run_cli(capsys, [*v_base, "--skip-lineage"])
    assert rc == 0, (rc, str_err)
    assert js_skip is not None, str_err
    js_item = _item_by_episode(js_skip, fixture["episode_id"])
    assert js_item["receipt_status"] == "imported", js_item
    assert js_skip["lineage"]["status"] == "skipped", js_skip["lineage"]
    page_skipped = _trace(server, "episode", fixture["episode_id"])
    assert page_skipped is None or _node_by_ref(
        page_skipped, "service", fixture["service_run_id"]) is None

    v_raw_before = _hdf5_raw_package_ids(server)
    rc, js_link, str_err = _run_cli(capsys, v_base)
    assert rc == 0, (rc, str_err)
    assert js_link is not None, str_err
    lineage = js_link["lineage"]
    assert lineage.get("import_id"), lineage
    _wait_import_terminal(server, lineage["import_id"])
    assert _hdf5_raw_package_ids(server) == v_raw_before

    page = _wait_trace(
        server, "episode", fixture["episode_id"],
        lambda value: _node_by_ref(value, "service", fixture["service_run_id"])
        is not None,
    )
    _assert_service_link(page, fixture["episode_id"], fixture["service_run_id"])


def test_project_mismatch_and_static_token_preflight(server, tmp_path, capsys):
    """StorageClient.project 只是本地值：会话项目不符/静态令牌不得发布。"""

    str_suffix = "preflight"
    _write_single_full_bundle(
        tmp_path / "bundle-preflight", "transfer-feedback-preflight-001", str_suffix)
    with _storage_client(server, opt_project=server.project) as client_a:
        v_before_a = {item.str_package_id
                      for item in client_a.list_packages(n_limit=200).v_items}
    with _storage_client(server, opt_project=server.project_b) as client_b:
        v_before_b = {item.str_package_id
                      for item in client_b.list_packages(n_limit=200).v_items}

    # API：程序会话当前项目是 A，但 client.project 被写成 B。
    with _storage_client(server, opt_token=server.dedicated.token,
                         opt_project=server.project_b, b_select=False,
                         path_state_dir=tmp_path / "api-state") as client:
        with pytest.raises(Exception) as exc_info:
            _receive(server, tmp_path / "bundle-preflight",
                     tmp_path / "state-preflight-api", opt_client=client)
    str_message = str(exc_info.value)
    assert "项目" in str_message or "project" in str_message.lower() or \
        "session" in str_message.lower(), str_message

    # CLI：会话令牌属于 A，--project 指向 B。
    path_token_a = tmp_path / "dedicated.token"
    path_token_a.write_text(server.dedicated.token + "\n", encoding="utf-8")
    rc, js_report, str_err = _run_cli(capsys, [
        "--input", str(tmp_path / "bundle-preflight"),
        "--state-dir", str(tmp_path / "state-preflight-cli-a"),
        "--endpoint", server.endpoint,
        "--project", server.project_b,
        "--received-by", "receiver-001",
        "--handed-over-by", "operator-007",
        "--token-file", str(path_token_a),
        "--json",
    ])
    assert rc != 0, (rc, js_report, str_err)
    assert js_report is None or js_report.get("batch_status") in (None, "rejected"), \
        js_report

    # CLI：静态项目令牌没有 /v1/auth/session 的项目选择，也不得发布。
    path_static = tmp_path / "static.token"
    path_static.write_text(server.static_token_b + "\n", encoding="utf-8")
    rc, js_report, str_err = _run_cli(capsys, [
        "--input", str(tmp_path / "bundle-preflight"),
        "--state-dir", str(tmp_path / "state-preflight-cli-static"),
        "--endpoint", server.endpoint,
        "--project", server.project_b,
        "--received-by", "receiver-001",
        "--handed-over-by", "operator-007",
        "--token-file", str(path_static),
        "--json",
    ])
    assert rc != 0, (rc, js_report, str_err)

    with _storage_client(server, opt_project=server.project) as client_a:
        v_after_a = {item.str_package_id
                     for item in client_a.list_packages(n_limit=200).v_items}
    with _storage_client(server, opt_project=server.project_b) as client_b:
        v_after_b = {item.str_package_id
                     for item in client_b.list_packages(n_limit=200).v_items}
    assert v_after_a == v_before_a, (v_before_a, v_after_a)
    assert v_after_b == v_before_b, (v_before_b, v_after_b)


def test_conversion_lineage_stored_converted_derived(server, tmp_path):
    """原生标签 + 成功任务 + 真实 Worker 报告形状：三条关系精确成立。"""

    str_suffix = "convert"
    str_transfer = "transfer-feedback-convert-001"
    path_bundle = tmp_path / ("online_feedback_" + str_transfer)
    fixture = _write_single_full_bundle(path_bundle, str_transfer, str_suffix)
    js_result = _receive(server, path_bundle, tmp_path / "state-convert")
    _settle_lineage(server, js_result)
    js_item = _item_by_episode(js_result, fixture["episode_id"])
    assert js_item["receipt_status"] == "imported", js_item
    raw = js_item["raw"]
    assert raw is not None

    # 建立成功转换任务并自行领取（不运行真实 HDF5/LeRobot 负载）。
    res_task = requests.post(
        server.endpoint + "/v1/conversions",
        headers={**server.admin.headers, "Idempotency-Key": "feedback-convert-task"},
        json={
            "source_package_id": raw["package_id"],
            "source_version": int(raw["version"]),
            "converter": "hdf5-to-lerobot-v3",
            "parameters": {},
        },
        timeout=30,
    )
    assert res_task.status_code == 201, res_task.text
    js_task = res_task.json()
    str_task_id = js_task["task_id"]
    for _ in range(50):
        res_claim = requests.post(
            server.endpoint + "/v1/conversions/claim",
            headers=server.admin.headers,
            json={"worker_id": "feedback-conversion-worker"},
            timeout=30,
        )
        if res_claim.status_code == 204:
            time.sleep(0.1)
            continue
        assert res_claim.status_code == 200, res_claim.text
        if res_claim.json().get("task_id") == str_task_id:
            break
        time.sleep(0.1)
    else:
        raise AssertionError("未能领取本用例创建的转换任务")

    by_placeholder = b"derived-placeholder\n"
    js_report = {
        "converter": {
            "name": "hdf5-to-lerobot-v3",
            "version": "1.0.0",
            "lerobot_version": "test",
        },
        # 实际 Worker 只写 hdf5_path/digest/size，不写 package_id/version。
        "source": {
            "hdf5_path": Path(raw["package_path"]).name,
            "hdf5_digest": raw["sha256"],
            "hdf5_size": raw["size_bytes"],
        },
        "provenance": {
            "hdf5_digest": raw["sha256"],
            "lerobot_digest": _sha(b"lerobot-derived-bytes"),
            "lerobot_content_digest": _sha(b"lerobot-content"),
            "recorder_profile": "recorder-v0",
            "profile_source": "test",
            "mapping_config_version": "1",
            "time_axis": {"time_axis": "source_timestamps"},
            "episode_map": [{
                "path": raw["package_path"],
                "hdf5_episode": Path(raw["package_path"]).stem,
                "episode_index": 0,
            }],
            "robot_type": "test",
            "task_text": None,
        },
        "outputs": [],
        "content_items": 0,
        "warnings": [],
    }
    by_report = (json.dumps(js_report, ensure_ascii=False, indent=1) + "\n").encode()

    with _storage_client(server, path_state_dir=tmp_path / "conversion-client") as client:
        path_placeholder = tmp_path / "derived-placeholder.bin"
        path_placeholder.write_bytes(by_placeholder)
        path_report = tmp_path / "conversion-report.json"
        path_report.write_bytes(by_report)
        blob_placeholder = client.upload_file(path_placeholder)
        blob_report = client.upload_file(path_report)
        pkg = client.create_package()
        ver = client.create_version(pkg.str_package_id, 0, opt_note="feedback conversion")
        js_manifest = build_manifest(
            [
                {"path": "raw/derived-placeholder.bin", "role": "raw",
                 "blob_id": blob_placeholder.str_blob_id},
                {"path": "conversion/report.json", "role": "auxiliary",
                 "blob_id": blob_report.str_blob_id},
            ],
            opt_device="robot-fb",
            opt_task="feedback-conversion",
            opt_tags={"converted_by": "hdf5-to-lerobot-v3@1.0.0"},
        )
        res_manifest = client.set_manifest(pkg.str_package_id, ver.n_version, js_manifest)
        client.publish_version(pkg.str_package_id, ver.n_version,
                               res_manifest.str_manifest_digest)

    res_complete = requests.post(
        server.endpoint + f"/v1/conversions/{str_task_id}/complete",
        headers=server.admin.headers,
        json={
            "worker_id": "feedback-conversion-worker",
            "result_package_id": pkg.str_package_id,
            "result_version": ver.n_version,
            "converter_version": "1.0.0",
        },
        timeout=60,
    )
    assert res_complete.status_code == 200, res_complete.text
    assert res_complete.json().get("state") == "SUCCEEDED", res_complete.text

    def _has_all_links(page: dict) -> bool:
        js_episode = _node_by_ref(page, "episode", fixture["episode_id"])
        js_raw = _node_by_ref(page, "package", raw["package_id"],
                              version=int(raw["version"]))
        js_derived = _node_by_ref(page, "package", pkg.str_package_id,
                                  version=int(ver.n_version))
        js_derived_episode = _node_by_ref(
            page, "derived_episode", pkg.str_package_id, version=int(ver.n_version),
            episode_index=0, digest=res_manifest.str_manifest_digest)
        return bool(
            js_episode and js_raw and js_derived and js_derived_episode
            and _edges_between(page, "stored_as", js_episode["node_id"],
                               js_raw["node_id"])
            and _edges_between(page, "converted_to", js_raw["node_id"],
                               js_derived["node_id"])
            and _edges_between(page, "derived_from",
                               js_derived_episode["node_id"],
                               js_episode["node_id"])
        )

    # 关系方向要求从 derived_episode 根出发：materialized_in → 结果包 →
    # converted_to 反向 → 原始包 → stored_as 反向，另外展开 derived_from。
    page = _wait_trace(
        server, "derived_episode", pkg.str_package_id, _has_all_links,
        d_seconds=30.0, version=ver.n_version, episode_index=0,
        digest=res_manifest.str_manifest_digest,
    )
    js_episode = _require_node(page, "episode", fixture["episode_id"])
    js_raw = _require_node(page, "package", raw["package_id"],
                           version=int(raw["version"]))
    js_derived = _require_node(page, "package", pkg.str_package_id,
                               version=int(ver.n_version))
    js_derived_episode = _require_node(
        page, "derived_episode", pkg.str_package_id, version=int(ver.n_version),
        episode_index=0, digest=res_manifest.str_manifest_digest)

    v_stored = _edges_between(page, "stored_as", js_episode["node_id"],
                              js_raw["node_id"])
    assert len(v_stored) == 1 and v_stored[0].get("evidence_ids"), page.get("edges")
    v_converted = _edges_between(page, "converted_to", js_raw["node_id"],
                                 js_derived["node_id"])
    assert len(v_converted) == 1 and v_converted[0].get("evidence_ids"), \
        page.get("edges")
    v_derived = _edges_between(page, "derived_from",
                               js_derived_episode["node_id"],
                               js_episode["node_id"])
    assert len(v_derived) == 1 and v_derived[0].get("evidence_ids"), \
        page.get("edges")

    # 转换报告仍按发布字节可读，未被补齐副本改写。
    with _storage_client(server, path_state_dir=tmp_path / "conversion-verify") as client:
        info = client.get_version(pkg.str_package_id, ver.n_version)
        entries = {entry["path"]: entry for entry in info.entries()}
        path_downloaded = tmp_path / "downloaded-report.json"
        client.download_blob(entries["conversion/report.json"]["blob_id"],
                             path_downloaded)
    assert path_downloaded.read_bytes() == by_report
    js_downloaded = json.loads(path_downloaded.read_bytes())
    assert "package_id" not in js_downloaded["source"]
    assert "version" not in js_downloaded["source"]
