#!/usr/bin/env python3
"""真实标注链路端到端驱动：HDF5 归档 → **内转派生包** → **真实 Worker 预览转换**。

与 `python/tests/test_annotation_smoke.py` 的区别：那里的预览包是伪造的（用例直接
发布一个"已发布的预览包"并把转换任务回报为 SUCCEEDED）；这里预览包由真正的
`sp-worker` 跑 `lerobot-v3-preview` 转换器生成（需要装了 LeRobot + ffmpeg 的 python）。

全流程都走公开接口（SDK + HTTP），不碰状态机内部：
  1. 离线引导项目/账号 → 启动 storage-server（单节点）
  2. 上传 HDF5 归档包并发布；创建 `hdf5-to-lerobot-v3` 内转任务，由真实 Worker 转出
     派生包（真实帧时间轴 + 转换报告 + 双摘要）
  3. 以派生包为候选做能力识别（0-7 闸门：非内转产物一律 enabled=false）：
     `enabled=true`、`preparation.state=UNPREPARED`
  4. 标签 CAS 写入
  5. 标注准备 → 创建 `lerobot-v3-preview` 转换任务（QUEUED）
  6. 启动真实 Worker：领取任务 → 选择性下载输入 → 真实转换 → 发布预览包 → complete
  7. 轮询能力直到 `READY`，校验 `preview_package_id` 与预览产物（index + 每路相机 mp4）
  8. 领取 episode → 保存草稿 → 提交（发布新版本）
  9. 校验历史读取（事件 + label_name）与媒体 Range 语义（200 / 206 / HEAD / 未知相机 404）

用法（转换用 venv python，驱动本身只用系统 python3）：

    ~/opt/lerobot-venv/bin/python tools/hdf5_to_lerobot.py --input data/episode_386.hdf5 \
      --output-dir out/lerobot --repo-id chatou_ep386 --task "Plug the plug into the socket" \
      --include-force --emit-manifest out/ep386-raw-entries.json

    python3 tools/annotation_e2e_real.py --dataset-dir out/lerobot/chatou_ep386 \
      --worker-python ~/opt/lerobot-venv/bin/python --keep
"""

from __future__ import annotations

import argparse
import json
import os
import shutil
import sys
import tempfile
import time
from pathlib import Path
from typing import Any, Dict, List, Optional

import requests

k_repo_root = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(k_repo_root / "python"))
sys.path.insert(0, str(k_repo_root / "python" / "tests"))

import sp_server  # noqa: E402  复用启动/引导逻辑，保证与集成用例一致
from sp_client.client import StorageClient  # noqa: E402
from sp_client.manifest import build_manifest  # noqa: E402

k_username = "e2e-annotator"
# 仅用于临时目录里自建的自举账号（bootstrap_user 写入本地 RocksDB），不是真实凭据；
# 服务端每次运行都用新的临时 STORAGE_ROOT，不会与任何既有环境共用。
k_password = "e2e-annotator-pw-01"


class StepFailed(RuntimeError):
    pass


def log(str_msg: str) -> None:
    print(f"[e2e] {str_msg}", flush=True)


def _expect(condition: bool, str_what: str, js_body: Any = None) -> None:
    if condition:
        log(f"  ok  {str_what}")
        return
    raise StepFailed(f"{str_what} 失败；响应={json.dumps(js_body, ensure_ascii=False)[:800]}"
                     if js_body is not None else str_what)


def program_session(str_endpoint: str, str_project: str) -> Dict[str, str]:
    res = requests.post(f"{str_endpoint}/v1/auth/login", timeout=60,
                        json={"username": k_username, "password": k_password,
                              "client": "program"})
    _expect(res.status_code == 200, "账号登录（程序会话）", res.text)
    str_token = res.json()["session_token"]
    res_project = requests.post(f"{str_endpoint}/v1/auth/project", timeout=60,
                                headers={"Authorization": f"Bearer {str_token}"},
                                json={"project_id": str_project})
    _expect(res_project.status_code == 200, "选择项目", res_project.text)
    return {"Authorization": f"Bearer {str_token}"}


def publish_dataset(str_endpoint: str, str_token: str, str_project: str,
                    path_dataset: Path) -> Dict[str, Any]:
    """把转换好的 LeRobot v3 目录整体上传并发布为源包（数据集根 = 目录本身）。"""
    v_files = sorted(str(p.relative_to(path_dataset)) for p in path_dataset.rglob("*")
                     if p.is_file())
    if not v_files:
        raise StepFailed(f"{path_dataset} 下没有文件")
    log(f"上传 {len(v_files)} 个数据集文件…")
    n_total = 0
    with StorageClient(str_endpoint, str_token, str_project=str_project) as client:
        v_entries: List[Dict[str, Any]] = []
        for str_rel in v_files:
            path_file = path_dataset / str_rel
            blob = client.upload_file(path_file)
            n_total += int(getattr(blob, "n_size", 0) or 0)
            v_entries.append({"path": str_rel, "role": "raw", "blob_id": blob.str_blob_id})
        package = client.create_package()
        version = client.create_version(package.str_package_id, 0, opt_note="chatou ep386")
        js_manifest = build_manifest(v_entries, opt_device="chatou", opt_task="plug",
                                     opt_captured_at="2026-09-12T00:40:11Z",
                                     opt_tags={"source": "episode_386", "cameras": "3"})
        res_manifest = client.set_manifest(package.str_package_id, version.n_version, js_manifest)
        client.publish_version(package.str_package_id, version.n_version,
                               res_manifest.str_manifest_digest)
    log(f"已发布源包 {package.str_package_id} v{version.n_version}（{n_total/1e6:.1f} MB）")
    return {"package_id": package.str_package_id, "version": version.n_version,
            "manifest_digest": res_manifest.str_manifest_digest, "entries": len(v_entries)}


def publish_hdf5_archive(str_endpoint: str, str_token: str, str_project: str,
                         path_hdf5: Path) -> Dict[str, Any]:
    """把原始 HDF5 录制作为**归档源包**上传发布（§3.0：HDF5 先入库，不直接进标注）。"""
    log(f"上传 HDF5 归档 {path_hdf5.name}（{path_hdf5.stat().st_size / 1e6:.1f} MB）…")
    with StorageClient(str_endpoint, str_token, str_project=str_project) as client:
        blob = client.upload_file(path_hdf5)
        package = client.create_package()
        version = client.create_version(package.str_package_id, 0, opt_note="hdf5 archive")
        js_manifest = build_manifest(
            [{"path": f"hdf5/{path_hdf5.name}", "role": "raw", "blob_id": blob.str_blob_id}],
            opt_device="chatou", opt_task="plug", opt_captured_at="2026-09-12T00:40:11Z",
            opt_tags={"source": "episode_386", "kind": "hdf5-archive"})
        res_manifest = client.set_manifest(package.str_package_id, version.n_version, js_manifest)
        client.publish_version(package.str_package_id, version.n_version,
                               res_manifest.str_manifest_digest)
    log(f"  已发布 HDF5 归档源包 {package.str_package_id} v{version.n_version}")
    return {"package_id": package.str_package_id, "version": version.n_version, "entries": 1}


def create_internal_conversion(str_endpoint: str, h: Dict[str, str], str_package: str,
                               n_version: int, str_key: str) -> str:
    """创建 `hdf5-to-lerobot-v3` 转换任务（阶段 0-1：走既有转换队列，不新框架）。"""
    res = requests.post(f"{str_endpoint}/v1/conversions",
                        headers={**h, "Idempotency-Key": str_key}, timeout=60,
                        json={"source_package_id": str_package, "source_version": n_version,
                              "converter": "hdf5-to-lerobot-v3", "parameters": {}})
    _expect(res.status_code == 201, "创建内转任务 201", res.text)
    js_task = res.json()
    _expect(js_task.get("state") == "QUEUED",
            f"内转任务 QUEUED（task={js_task.get('task_id')}）", js_task)
    return str(js_task["task_id"])


def wait_internal_conversion(str_endpoint: str, h: Dict[str, str], str_task: str,
                             d_timeout_seconds: float) -> Dict[str, Any]:
    """轮询内转任务直到成功，返回派生包（即标注候选：{package_id, version, task_id}）。"""
    d_end = time.time() + d_timeout_seconds
    while time.time() < d_end:
        res = requests.get(f"{str_endpoint}/v1/conversions/{str_task}", headers=h, timeout=60)
        _expect(res.status_code == 200, "读取内转任务", res.text)
        js_task = res.json()
        str_state = str(js_task.get("state"))
        if str_state == "SUCCEEDED":
            _expect(bool(js_task.get("result_package_id")) and
                    int(js_task.get("result_version") or 0) > 0, "内转任务带结果包", js_task)
            log(f"  内转完成：派生包 {js_task['result_package_id']} "
                f"v{js_task['result_version']}")
            return {"package_id": str(js_task["result_package_id"]),
                    "version": int(js_task["result_version"]), "task_id": str_task}
        if str_state in ("FAILED", "CANCELED"):
            raise StepFailed(f"内转任务 {str_state}：{js_task.get('error')}")
        time.sleep(3.0)
    raise StepFailed(f"内转任务 {str_task} 在 {d_timeout_seconds:.0f}s 内未完成")


def capability(str_endpoint: str, h: Dict[str, str], str_package: str, n_version: int) -> Dict:
    res = requests.get(f"{str_endpoint}/v1/packages/{str_package}/versions/{n_version}/annotation",
                       headers=h, timeout=60)
    if res.status_code != 200:
        raise StepFailed(f"能力查询 HTTP {res.status_code}: {res.text[:400]}")
    return res.json()


def put_labels(str_endpoint: str, h: Dict[str, str]) -> List[Dict[str, Any]]:
    js_labels = requests.get(f"{str_endpoint}/v1/annotation-labels", headers=h,
                             timeout=60).json()
    _expect(js_labels.get("revision") == 0, "标签初始修订号为 0", js_labels)
    res = requests.put(f"{str_endpoint}/v1/annotation-labels", headers=h, timeout=60, json={
        "expected_revision": 0,
        "labels": [{"name": "接近插座", "color": "#ff8800", "active": True},
                   {"name": "插入", "color": "#00aa55", "active": True},
                   {"name": "回撤", "color": "#3366ff", "active": True}]})
    _expect(res.status_code == 200, "标签写入（CAS revision=0）", res.text)
    js_out = res.json()
    _expect(js_out.get("revision") == 1 and len(js_out.get("labels") or []) == 3,
            "标签修订号推进到 1 且 3 个标签", js_out)
    return js_out["labels"]


def write_password_file(path_password: Path, str_password: str) -> Path:
    """独占创建密码文件（0600）并写入，不先 open 再 chmod。

    先按 umask 普通创建再 chmod 会留下一个宽权限窗口（umask=000 时同组/其他用户可读）。
    O_CREAT|O_EXCL|O_NOFOLLOW 与创建时即 0600 消除该窗口；已存在的文件拒绝覆盖，避免
    复用/跟随旧文件（可能是他人预置的符号链接）。
    """
    flags = os.O_WRONLY | os.O_CREAT | os.O_EXCL | getattr(os, "O_CLOEXEC", 0)
    if hasattr(os, "O_NOFOLLOW"):
        flags |= os.O_NOFOLLOW
    n_fd = os.open(str(path_password), flags, 0o600)
    with os.fdopen(n_fd, "w", encoding="utf-8") as h_file:
        h_file.write(str_password + "\n")
    return path_password


def start_worker(str_worker_python: str, str_endpoint: str, str_project: str,
                 path_workdir: Path) -> Dict[str, Any]:
    path_password = path_workdir / "worker.pass"
    write_password_file(path_password, k_password)
    path_log = path_workdir / "worker.log"
    env = dict(os.environ)
    env.update({
        "SP_ENDPOINT": str_endpoint,
        "SP_USERNAME": k_username,
        "SP_PASSWORD_FILE": str(path_password),
        "SP_PROJECT_ID": str_project,
        "SP_WORKER_ID": "e2e-worker-1",
        "SP_POLL_SECONDS": "1",
        "SP_CONVERT_TIMEOUT_SECONDS": "1200",
        # worker 包与 SDK 都在仓库里，直接挂 PYTHONPATH（无需安装）。
        "PYTHONPATH": os.pathsep.join([str(k_repo_root / "worker"), str(k_repo_root / "python")]),
    })
    import subprocess

    h_log = open(path_log, "w", encoding="utf-8")
    proc = subprocess.Popen([str_worker_python, "-m", "sp_worker"], env=env, cwd=str(path_workdir),
                            stdout=h_log, stderr=subprocess.STDOUT)
    log(f"已启动真实 Worker（pid={proc.pid}，日志 {path_log}）")
    return {"proc": proc, "log": path_log, "handle": h_log}


def wait_ready(str_endpoint: str, h: Dict[str, str], str_package: str, n_version: int,
               d_worker: Optional[Dict[str, Any]], n_timeout: float) -> Dict[str, Any]:
    tp_deadline = time.monotonic() + n_timeout
    js_last: Dict[str, Any] = {}
    while time.monotonic() < tp_deadline:
        js_last = capability(str_endpoint, h, str_package, n_version)
        js_prep = js_last.get("preparation") or {}
        str_state = str(js_prep.get("state") or "")
        if str_state == "READY":
            log(f"  转换完成，准备状态 READY（preview={js_prep.get('preview_package_id')}）")
            return js_last
        if str_state == "FAILED":
            raise StepFailed(f"预览准备失败：{json.dumps(js_prep, ensure_ascii=False)}")
        if d_worker is not None and d_worker["proc"].poll() is not None:
            raise StepFailed(f"Worker 提前退出（code={d_worker['proc'].returncode}）："
                             f"{Path(d_worker['log']).read_text(encoding='utf-8')[-1500:]}")
        time.sleep(3)
    str_tail = ""
    if d_worker is not None:
        str_tail = Path(d_worker["log"]).read_text(encoding="utf-8")[-2000:]
    raise StepFailed(f"等待 READY 超时（{n_timeout:.0f}s）；最后状态="
                     f"{json.dumps(js_last.get('preparation'), ensure_ascii=False)}\n"
                     f"worker 日志尾部：\n{str_tail}")


def annotate(str_endpoint: str, h: Dict[str, str], str_package: str, n_version: int,
             v_labels: List[Dict[str, Any]], n_episode: int) -> Dict[str, Any]:
    str_label_id = next(item["label_id"] for item in v_labels if item["name"] == "插入")
    str_label_id2 = next(item["label_id"] for item in v_labels if item["name"] == "接近插座")

    res_claim = requests.post(
        f"{str_endpoint}/v1/packages/{str_package}/annotation/episodes/{n_episode}/claim",
        headers=h, json={}, timeout=60)
    _expect(res_claim.status_code == 201, "领取 episode（201）", res_claim.text)
    js_claim = res_claim.json()
    str_lease = js_claim["lease_token"]
    log(f"  租约令牌已取得；草稿修订号={js_claim.get('draft_revision')}")

    v_events = [
        {"event_id": "e1", "kind": "interval", "label_id": str_label_id2,
         "start_us": 500000, "end_us": 3000000, "note": "手部接近插座"},
        {"event_id": "e2", "kind": "interval", "label_id": str_label_id,
         "start_us": 3200000, "end_us": 6000000, "note": "插入插头"},
        {"event_id": "e3", "kind": "point", "label_id": str_label_id,
         "start_us": 6100000, "end_us": 6100000},
    ]
    res_draft = requests.put(
        f"{str_endpoint}/v1/packages/{str_package}/annotation/episodes/{n_episode}/draft",
        headers=h, timeout=60,
        json={"lease_token": str_lease, "expected_revision": 0, "events": v_events})
    _expect(res_draft.status_code == 200, "保存草稿（revision 0→1）", res_draft.text)

    res_submit = requests.post(
        f"{str_endpoint}/v1/packages/{str_package}/annotation/episodes/{n_episode}/submit",
        headers={**h, "Idempotency-Key": "e2e-submit-1"}, timeout=60,
        json={"lease_token": str_lease, "draft_revision": 1,
              "base_episode_published_version": 0})
    _expect(res_submit.status_code == 201, "提交标注（发布新版本）", res_submit.text)
    js_submit = res_submit.json()
    n_new_version = int(js_submit["version"])
    _expect(n_new_version == n_version + 1, f"新版本号 = {n_version + 1}", js_submit)
    _expect(bool(js_submit.get("submission_id")) and bool(js_submit.get("published_at")),
            "响应含 submission_id 与 published_at", js_submit)

    res_eps = requests.get(
        f"{str_endpoint}/v1/packages/{str_package}/versions/{n_new_version}"
        f"/annotation/episodes/{n_episode}", headers=h, timeout=60)
    _expect(res_eps.status_code == 200, "读取新版本标注历史", res_eps.text)
    js_eps = res_eps.json()
    _expect(len(js_eps.get("events") or []) == 3, "历史里 3 条事件", js_eps)
    _expect(js_eps["events"][1].get("label_name") == "插入", "标签名固化正确", js_eps)
    _expect(js_eps.get("published_version") == n_new_version, "published_version 指向新版本",
            js_eps)
    return {"new_version": n_new_version, "submission_id": js_submit["submission_id"],
            "events": len(js_eps["events"])}


def verify_media(str_endpoint: str, h: Dict[str, str], str_preview: str, n_preview_version: int,
                 n_episode: int, str_camera: str) -> Dict[str, Any]:
    str_url = (f"{str_endpoint}/v1/annotation-previews/{str_preview}/versions/"
               f"{n_preview_version}/episodes/{n_episode}/cameras/{str_camera}")
    res_full = requests.get(str_url, headers=h, timeout=120)
    _expect(res_full.status_code == 200 and res_full.headers.get("Content-Type") == "video/mp4",
            "预览媒体 200 + video/mp4", dict(res_full.headers))
    _expect(res_full.headers.get("Accept-Ranges") == "bytes", "支持 Range", dict(res_full.headers))
    n_size = len(res_full.content)
    _expect(n_size > 1024, f"媒体非空（{n_size} 字节）", None)
    res_range = requests.get(str_url, headers={**h, "Range": "bytes=16-31"}, timeout=60)
    _expect(res_range.status_code == 206 and res_range.content == res_full.content[16:32],
            "Range 206 且字节一致", res_range.status_code)
    res_head = requests.head(str_url, headers=h, timeout=60)
    _expect(res_head.status_code == 200 and res_head.content == b"", "HEAD 200 无正文",
            res_head.status_code)
    res_missing = requests.get(
        f"{str_endpoint}/v1/annotation-previews/{str_preview}/versions/{n_preview_version}"
        f"/episodes/{n_episode}/cameras/nope", headers=h, timeout=60)
    _expect(res_missing.status_code == 404, "未知相机 404", res_missing.status_code)
    return {"camera": str_camera, "bytes": n_size}


def run_qc_conversion(str_endpoint: str, h: Dict[str, str], str_package: str, n_version: int,
                      str_key: str, d_timeout_seconds: float, n_episode: int) -> Dict[str, Any]:
    """阶段 B（B-1/B-3）：对带标注的派生版本创建 `lerobot-event-qc` 任务，产出独立 QC 派生包。

    断言：任务是独立包（不推进源包版本）、QC 包内含 `qc/index.json` 与逐 episode 报告，
    且索引里给出判定与分数（PASS/REVIEW/REJECT 三态聚合的输入）。
    """
    res = requests.post(f"{str_endpoint}/v1/conversions",
                        headers={**h, "Idempotency-Key": str_key}, timeout=60,
                        json={"source_package_id": str_package, "source_version": n_version,
                              "converter": "lerobot-event-qc", "parameters": {}})
    _expect(res.status_code == 201, "创建 QC 任务 201", res.text)
    js_task = res.json()
    _expect(js_task.get("state") == "QUEUED", "QC 任务 QUEUED", js_task)
    str_task = str(js_task["task_id"])
    d_end = time.time() + d_timeout_seconds
    while time.time() < d_end:
        res = requests.get(f"{str_endpoint}/v1/conversions/{str_task}", headers=h, timeout=60)
        _expect(res.status_code == 200, "读取 QC 任务", res.text)
        js_task = res.json()
        str_state = str(js_task.get("state"))
        if str_state == "SUCCEEDED":
            _expect(bool(js_task.get("result_package_id")) and
                    int(js_task.get("result_version") or 0) > 0, "QC 任务带结果包", js_task)
            break
        if str_state in ("FAILED", "CANCELED"):
            raise StepFailed(f"QC 任务 {str_state}：{js_task.get('error')}")
        time.sleep(3.0)
    else:
        raise StepFailed(f"QC 任务 {str_task} 在 {d_timeout_seconds:.0f}s 内未完成")
    str_qc_package = str(js_task["result_package_id"])
    n_qc_version = int(js_task["result_version"])
    _expect(str_qc_package != str_package, "QC 产出独立派生包（不推进源包版本）", js_task)
    log(f"  QC 完成：派生包 {str_qc_package} v{n_qc_version}")

    res = requests.get(f"{str_endpoint}/v1/packages/{str_qc_package}/versions/{n_qc_version}",
                       headers=h, timeout=60)
    _expect(res.status_code == 200, "读取 QC 派生包版本", res.text)
    js_qc = res.json()
    v_paths = [e.get("path") for e in (js_qc.get("manifest") or {}).get("entries") or []]
    _expect(any(str(p) == "qc/index.json" for p in v_paths), "QC 包含 qc/index.json", v_paths)
    str_episode_path = f"qc/episodes/{n_episode:06d}.json"
    _expect(any(str(p) == str_episode_path for p in v_paths),
            f"QC 包含 {str_episode_path}", v_paths)
    # 下载并解析 QC 索引：判定与分数必须齐备（供人工审核队列/抽检报表消费）。
    js_entry = next(e for e in js_qc["manifest"]["entries"] if e.get("path") == "qc/index.json")
    res_blob = requests.get(f"{str_endpoint}/v1/blobs/{js_entry['blob_id']}", headers=h, timeout=60)
    _expect(res_blob.status_code == 200, "下载 QC 索引", res_blob.text)
    js_index = json.loads(res_blob.content.decode("utf-8"))
    _expect(int(js_index.get("schema_version") or 0) >= 1, "QC 索引带 schema_version", js_index)
    v_episodes = js_index.get("episodes") or []
    _expect(len(v_episodes) >= 1 and v_episodes[0].get("decision"),
            "QC 索引含逐 episode 判定", js_index)
    log(f"  QC 判定：{v_episodes[0].get('decision')} "
        f"score={v_episodes[0].get('score')}")
    return {"package_id": str_qc_package, "version": n_qc_version, "task_id": str_task,
            "entries": v_paths, "index": js_index,
            "decision": v_episodes[0].get("decision"), "score": v_episodes[0].get("score")}


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--hdf5", type=Path, default=None,
                        help="原始 HDF5 归档（默认 <repo>/data/episode_386.hdf5）；阶段 0 起 "
                             "HDF5 先入库，再由 hdf5-to-lerobot-v3 内转为标注源包")
    parser.add_argument("--dataset-dir", type=Path, default=None,
                        help="可选：已转好的 LeRobot v3 目录，仅用于对照/校验（不再是标注源包）")
    parser.add_argument("--server-bin", type=Path, default=None)
    parser.add_argument("--worker-python", default=None,
                        help="装了 lerobot 的 python；给了就启动真实 Worker")
    parser.add_argument("--port", type=int, default=0, help="0 = 自动挑空闲端口")
    parser.add_argument("--episode", type=int, default=0)
    parser.add_argument("--timeout-seconds", type=float, default=1800.0,
                        help="等待准备 READY 的上限（真实转换需要时间）")
    parser.add_argument("--workdir", type=Path, default=None,
                        help="工作目录（默认临时目录；--keep 时保留）")
    parser.add_argument("--keep", action="store_true", help="保留工作目录与日志")
    return parser.parse_args()


def main() -> int:
    args = parse_args()
    path_hdf5 = (args.hdf5 or (k_repo_root / "data" / "episode_386.hdf5")).resolve()
    if not path_hdf5.is_file():
        raise StepFailed(f"缺少 HDF5 归档：{path_hdf5}（用 --hdf5 指定）")
    path_dataset = args.dataset_dir.resolve() if args.dataset_dir else None
    if path_dataset is not None and not (path_dataset / "meta" / "info.json").is_file():
        raise StepFailed(f"{path_dataset} 不是 LeRobot 数据集根（缺 meta/info.json）")

    path_workdir = (args.workdir or Path(tempfile.mkdtemp(prefix="sp-e2e-"))).resolve()
    path_workdir.mkdir(parents=True, exist_ok=True)
    path_root = path_workdir / "storage"
    log(f"工作目录 {path_workdir}")

    js_summary: Dict[str, Any] = {
        "hdf5": str(path_hdf5),
        "dataset_dir": str(path_dataset) if path_dataset else None,
        "workdir": str(path_workdir)}
    proc_server = None
    d_worker = None
    try:
        log("① 离线引导项目与账号")
        str_project = sp_server.bootstrap_project("e2e-annot", path_root)
        sp_server.bootstrap_user(k_username, k_password, [(str_project, True)], path_root)
        _expect(len(str_project) == 32, f"project_id={str_project}", None)

        log("② 启动 storage-server（单节点）")
        map_extra = {"LOG_PATH": str(path_workdir / "server.log")}
        if args.port:
            map_extra["PORT"] = str(args.port)
        proc_server, str_endpoint = sp_server.launch_distributed_server(
            path_root, map_extra_env=map_extra, path_bin=args.server_bin,
            str_log_tag="sp-e2e-server")
        log(f"  endpoint {str_endpoint}")

        h = program_session(str_endpoint, str_project)
        log("③ 上传 HDF5 归档源包（阶段 0：HDF5 先入库，不直接进标注）")
        js_archive = publish_hdf5_archive(str_endpoint, h["Authorization"].split(" ", 1)[1],
                                          str_project, path_hdf5)
        js_summary["hdf5_archive"] = js_archive

        log("③b 创建 hdf5-to-lerobot-v3 内转任务，并由真实 Worker 执行")
        str_task = create_internal_conversion(str_endpoint, h, js_archive["package_id"],
                                              js_archive["version"], "e2e-hdf5-conv-1")
        if args.worker_python:
            d_worker = start_worker(args.worker_python, str_endpoint, str_project, path_workdir)
        js_derived = wait_internal_conversion(str_endpoint, h, str_task, args.timeout_seconds)
        js_summary["internal_conversion"] = js_derived
        str_source = js_derived["package_id"]
        n_version = js_derived["version"]
        js_summary["source"] = {
            "package_id": str_source, "version": n_version,
            "kind": "hdf5-to-lerobot-v3 派生包",
            "archive_package_id": js_archive["package_id"],
            "archive_version": js_archive["version"]}

        log("④ 能力识别")
        js_cap = capability(str_endpoint, h, str_source, n_version)
        _expect(js_cap.get("enabled") is True, "enabled=true（被识别为 LeRobot v3 数据集）",
                js_cap)
        _expect((js_cap.get("preparation") or {}).get("state") == "UNPREPARED",
                "初始 preparation=UNPREPARED", js_cap)
        js_summary["capability"] = {"enabled": js_cap.get("enabled"),
                                   "reason": js_cap.get("reason"),
                                   "episodes": js_cap.get("episodes"),
                                   "cameras": js_cap.get("cameras")}

        log("⑤ 写入标签（CAS）")
        v_labels = put_labels(str_endpoint, h)

        log("⑥ 标注准备（创建 lerobot-v3-preview 转换任务）")
        res_prep = requests.post(
            f"{str_endpoint}/v1/packages/{str_source}/versions/{n_version}/annotation/prepare",
            headers={**h, "Idempotency-Key": "e2e-prep-1"}, json={}, timeout=60)
        _expect(res_prep.status_code == 202, "prepare 202", res_prep.text)
        js_prep = res_prep.json()
        _expect(js_prep.get("state") == "QUEUED" and js_prep.get("task_id"),
                f"转换任务 QUEUED（task={js_prep.get('task_id')}）", js_prep)
        js_summary["prepare"] = js_prep

        log("⑦ 同一个真实 Worker 继续执行预览转换")
        if d_worker is None:
            log("  （未给 --worker-python：只等待 READY，需外部 Worker）")
        js_ready = wait_ready(str_endpoint, h, str_source, n_version, d_worker,
                              args.timeout_seconds)
        js_prep_ready = js_ready["preparation"]
        str_preview = js_prep_ready["preview_package_id"]
        n_preview_version = int(js_prep_ready.get("preview_version") or 0)
        js_summary["preparation"] = js_prep_ready

        # 预览产物校验：manifest 里应含 previews/index.json 与每路相机 mp4。
        res_pv = requests.get(f"{str_endpoint}/v1/packages/{str_preview}/versions/"
                              f"{n_preview_version}", headers=h, timeout=60)
        _expect(res_pv.status_code == 200, "读取预览包版本", res_pv.text)
        js_pv = res_pv.json()
        v_paths = [e.get("path") for e in (js_pv.get("manifest") or {}).get("entries") or []]
        v_mp4 = sorted(p for p in v_paths if str(p).endswith(".mp4"))
        _expect(any(str(p) == "previews/index.json" for p in v_paths),
                "预览包含 previews/index.json", v_paths)
        _expect(len(v_mp4) >= 1, f"预览包含 {len(v_mp4)} 个 mp4：{v_mp4}", v_paths)
        js_summary["preview"] = {"package_id": str_preview, "version": n_preview_version,
                                 "entries": v_paths, "mp4_count": len(v_mp4)}

        log("⑧ 标注 episode（领取 → 草稿 → 提交）")
        js_summary["annotation"] = annotate(str_endpoint, h, str_source, n_version,
                                            v_labels, args.episode)

        log("⑨ 预览媒体 Range 语义")
        m = __import__("re").search(r"previews/episodes/\d+/([A-Za-z0-9_.\-]+)\.mp4", v_mp4[0])
        str_camera = m.group(1) if m else "base_0_rgb"
        js_summary["media"] = verify_media(str_endpoint, h, str_preview, n_preview_version,
                                           args.episode, str_camera)

        log("⑩ 自动化 QC（阶段 B：lerobot-event-qc → 独立 QC 派生包）")
        if d_worker is None:
            # 没有真实 Worker 时 QC 任务永远不会完成：明确跳过，不让整条链路假装通过。
            log("  （未给 --worker-python：无法执行 QC 任务，跳过该步）")
            js_summary["qc"] = {"skipped": "no worker"}
        else:
            js_summary["qc"] = run_qc_conversion(
                str_endpoint, h, str_source, int(js_summary["annotation"]["new_version"]),
                "e2e-qc-1", args.timeout_seconds, args.episode)

        js_summary["result"] = "PASS"
        log("全链路通过 ✅")
        return 0
    except Exception as exc:  # noqa: BLE001
        js_summary["result"] = "FAIL"
        js_summary["error"] = f"{type(exc).__name__}: {exc}"
        print(f"\n[e2e] 失败：{type(exc).__name__}: {exc}", file=sys.stderr)
        return 1
    finally:
        if d_worker is not None:
            d_worker["proc"].terminate()
            try:
                d_worker["proc"].wait(timeout=15)
            except Exception:  # noqa: BLE001
                d_worker["proc"].kill()
            d_worker["handle"].close()
        if proc_server is not None:
            sp_server.terminate(proc_server)
        path_summary = path_workdir / "e2e-summary.json"
        path_summary.write_text(json.dumps(js_summary, ensure_ascii=False, indent=2),
                                encoding="utf-8")
        print(f"[e2e] 结果摘要：{path_summary}")
        if not args.keep:
            shutil.rmtree(path_workdir, ignore_errors=True)
            print("[e2e] 已清理工作目录（加 --keep 可保留日志）")


if __name__ == "__main__":
    raise SystemExit(main())
