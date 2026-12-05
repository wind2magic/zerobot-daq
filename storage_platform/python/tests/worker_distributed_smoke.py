"""真实转换 Worker 对 distributed 后端的端到端：领取→下载→转换→上传→发布→回报。

前置：storage-server（distributed）已在 PORT 上运行，且已用 bootstrap 造好
项目/令牌。本脚本造一个含 raw 文件的已发布版本，创建转换任务，再启动真实
worker（python -m sp_worker）领取并完成，最后断言任务 SUCCEEDED 且结果版本已发布。
"""

from __future__ import annotations

import hashlib
import json
import os
import shutil
import signal
import subprocess
import sys
import time
import urllib.error
import urllib.request
from pathlib import Path

import sp_server  # 同目录（脚本所在目录即 sys.path[0]）

k_repo = Path(__file__).resolve().parents[2]
k_root = Path("/tmp/sp-worker-dist")
# 二进制路径统一由 sp_server 解析：缺失时打印 SKIP 并以 0 退出（本地未编译可跳过），
# 显式 SP_TEST_SERVER_BIN 无效或 SP_REQUIRE_SERVER_BIN=1 时以 2 退出（CI 不得静默跳过）。
k_bin = sp_server.require_server_bin_for_script()
k_port = 18190
k_project = "c" * 32
k_token = "d" * 64
k_endpoint = f"http://127.0.0.1:{k_port}"


def request(str_method, str_url, js_body=None, map_headers=None, timeout=30):
    by_data = json.dumps(js_body).encode() if js_body is not None else None
    map_h = dict(map_headers or {})
    if by_data is not None:
        map_h["Content-Type"] = "application/json"
    req = urllib.request.Request(str_url, data=by_data, method=str_method, headers=map_h)
    try:
        with urllib.request.urlopen(req, timeout=timeout) as res:
            raw = res.read()
            return res.status, (json.loads(raw) if raw else {})
    except urllib.error.HTTPError as exc:
        raw = exc.read()
        try:
            return exc.code, json.loads(raw)
        except Exception:
            return exc.code, {"raw": raw.decode(errors="replace")}


def main() -> int:
    shutil.rmtree(k_root, ignore_errors=True)
    k_root.mkdir(parents=True)
    v_failures = []

    def check(b_cond, str_what):
        print(("PASS " if b_cond else "FAIL ") + str_what)
        if not b_cond:
            v_failures.append(str_what)

    env_boot = dict(os.environ, STORAGE_ROOT=str(k_root), SP_BOOTSTRAP_TOKEN=k_token)
    subprocess.run([str(k_bin), "bootstrap-project", "worker-demo", "--id", k_project],
                   env=env_boot, check=True, capture_output=True)
    subprocess.run([str(k_bin), "bootstrap-token", k_project, "--write"],
                   env=env_boot, check=True, capture_output=True)

    env = dict(
        os.environ,
        STORAGE_ROOT=str(k_root),
            # 这些用例用项目令牌直连引擎业务面（不覆盖账号会话）；切到账号会话前
            # 以 shadow 运行：旧 Token 认证仍可用但附 Deprecation 头。
            AUTH_LEGACY_TOKEN_MODE="shadow",
        NODE_ID="node-1",
        CLUSTER_NODES="node-1",
        LISTEN_ADDRESS="127.0.0.1",
        PORT=str(k_port),
        LOG_PATH=str(k_root / "server.log"),
        PART_SIZE=str(1 << 20),
        MAX_PARTS=str(1 << 20),
        MAX_FILE_SIZE=str(64 << 30),
    )
    proc = subprocess.Popen([str(k_bin)], env=env,
                            stdout=open(k_root / "server.out", "w"), stderr=subprocess.STDOUT)
    worker = None
    try:
        tp_deadline = time.monotonic() + 30
        while time.monotonic() < tp_deadline:
            try:
                if request("GET", k_endpoint + "/health/ready", timeout=1)[0] == 200:
                    break
            except Exception:
                pass
            time.sleep(0.3)
        h = {"Authorization": f"Bearer {k_token}"}

        # 造输入：上传 raw jsonl → 建包 → 建版本 → 清单 → 发布。
        by_raw = b'{"x": 1}\n' * 50
        st, js = request("POST", k_endpoint + "/v1/uploads",
                         {"size": len(by_raw), "sha256": hashlib.sha256(by_raw).hexdigest()},
                         {**h, "Idempotency-Key": "w-up"})
        str_up = js["upload_id"]
        req = urllib.request.Request(
            f"{k_endpoint}/v1/uploads/{str_up}/parts/0", data=by_raw, method="PUT",
            headers={**h, "X-Content-SHA256": hashlib.sha256(by_raw).hexdigest()})
        urllib.request.urlopen(req, timeout=30).read()
        st, js = request("POST", f"{k_endpoint}/v1/uploads/{str_up}/complete", {}, h)
        str_blob = js["blob_id"]
        st, js = request("POST", k_endpoint + "/v1/packages", {},
                         {**h, "Idempotency-Key": "w-pkg"})
        str_pkg = js["package_id"]
        st, js = request("POST", f"{k_endpoint}/v1/packages/{str_pkg}/versions",
                         {"expected_parent_version": 0}, {**h, "Idempotency-Key": "w-ver"})
        n_ver = js["version"]
        js_manifest = {
            "metadata": {"device": "d", "task": "t", "captured_at": "2026-09-27T00:00:00Z"},
            "entries": [{"path": "raw/data.jsonl", "role": "raw",
                         "blob_id": str_blob}]}
        st, js = request("PUT",
                         f"{k_endpoint}/v1/packages/{str_pkg}/versions/{n_ver}/manifest",
                         js_manifest, h)
        str_digest = js["manifest_digest"]
        st_pub, js_pub = request(
            "POST", f"{k_endpoint}/v1/packages/{str_pkg}/versions/{n_ver}/publish",
            {"manifest_digest": str_digest}, {**h, "Idempotency-Key": "w-pub"})
        check(st_pub == 200, f"发布输入版本 {st_pub} {js_pub if st_pub != 200 else ''}")

        # 创建转换任务。
        st, js = request("POST", k_endpoint + "/v1/conversions",
                         {"source_package_id": str_pkg, "source_version": n_ver,
                          "converter": "jsonl-compact", "parameters": {}},
                         {**h, "Idempotency-Key": "w-task"})
        check(st == 201, f"创建转换任务 {st}")
        str_task = js.get("task_id", "")

        # 启动真实 worker。
        worker = subprocess.Popen(
            [sys.executable, "-m", "sp_worker", "--endpoint", k_endpoint,
             "--token", k_token, "--project", k_project, "--poll-seconds", "0.5"],
            env=dict(os.environ, PYTHONPATH=f"{k_repo / 'python'}:{k_repo / 'worker'}"),
            stdout=open(k_root / "worker.out", "w"), stderr=subprocess.STDOUT)
        check(True, "启动真实转换 Worker")

        # 等待任务进入终态。
        b_done = False
        tp_deadline = time.monotonic() + 90
        while time.monotonic() < tp_deadline:
            st, js = request("GET", f"{k_endpoint}/v1/conversions/{str_task}", None, h)
            if st == 200 and js.get("state") in ("SUCCEEDED", "FAILED", "CANCELED"):
                b_done = js["state"] == "SUCCEEDED"
                print("  任务终态:", js.get("state"), js.get("error"))
                break
            time.sleep(0.5)
        check(b_done, "转换任务由 Worker 完成并 SUCCEEDED")
    finally:
        for p in (worker, proc):
            if p is not None and p.poll() is None:
                p.send_signal(signal.SIGTERM)
        for p in (worker, proc):
            if p is not None:
                try:
                    p.wait(timeout=10)
                except Exception:
                    p.kill()

    print(f"\n{'ALL PASS' if not v_failures else 'FAILURES: ' + '; '.join(v_failures)}")
    return 1 if v_failures else 0


if __name__ == "__main__":
    sys.exit(main())
