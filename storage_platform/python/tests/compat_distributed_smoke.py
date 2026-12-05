"""distributed 后端的 §7 兼容层语义：条件请求、幂等重放、分页游标。

这些语义是 SDK/Web 依赖的 HTTP 契约（store-design §7：新旧后端路径/状态码/
鉴权头/分页/幂等一致）。本脚本对这些客户端依赖的语义逐条断言。
"""

from __future__ import annotations

import hashlib
import json
import os
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.request
from pathlib import Path

import sp_server  # 同目录（脚本所在目录即 sys.path[0]）

# 二进制路径统一由 sp_server 解析：缺失时打印 SKIP 并以 0 退出（本地未编译可跳过），
# 显式 SP_TEST_SERVER_BIN 无效或 SP_REQUIRE_SERVER_BIN=1 时以 2 退出（CI 不得静默跳过）。
k_bin = sp_server.require_server_bin_for_script()
k_root = Path(os.environ.get("SP_CLUSTER_IT_ROOT") or tempfile.mkdtemp(prefix="sp-compat-dist-"))


def free_port() -> int:
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        return int(sock.getsockname()[1])


def request(str_method, str_url, js_body=None, map_headers=None, timeout=30,
            b_binary=False):
    by_data = json.dumps(js_body).encode() if js_body is not None else None
    map_h = dict(map_headers or {})
    if by_data is not None:
        map_h["Content-Type"] = "application/json"
    req = urllib.request.Request(str_url, data=by_data, method=str_method, headers=map_h)
    try:
        with urllib.request.urlopen(req, timeout=timeout) as res:
            raw = res.read()
            body = raw if b_binary else (json.loads(raw) if raw else {})
            return res.status, body, dict(res.headers)
    except urllib.error.HTTPError as exc:
        raw = exc.read()
        if b_binary:
            return exc.code, raw, dict(exc.headers)
        try:
            return exc.code, json.loads(raw), dict(exc.headers)
        except Exception:
            return exc.code, {"raw": raw.decode(errors="replace")}, dict(exc.headers)


def main() -> int:
    if k_root.exists():
        shutil.rmtree(k_root)
    k_root.mkdir(parents=True)
    v_failures: list[str] = []

    def check(b_cond, str_what):
        print(("PASS " if b_cond else "FAIL ") + str_what)
        if not b_cond:
            v_failures.append(str_what)

    project = "9" * 32
    env_boot = dict(os.environ, STORAGE_ROOT=str(k_root))
    subprocess.run([str(k_bin), "bootstrap-project", "compat", "--id", project],
                   env=env_boot, check=True, capture_output=True)
    # 账号会话（docs/ui-username-password-auth-design.md）：创建账号（密码经 stdin），
    # 登录换取程序会话；旧项目 Token 在 reject 模式下已不可用。
    str_password = "compat-smoke-password"
    subprocess.run([str(k_bin), "bootstrap-user", "compat-admin",
                    "--project", project, "--write", "--id", "7" * 32],
                   env=env_boot, input=str_password + "\n", check=True,
                   capture_output=True, text=True)

    n_port = free_port()
    env = dict(os.environ, STORAGE_ROOT=str(k_root),
               NODE_ID="node-1", CLUSTER_NODES="node-1", LISTEN_ADDRESS="127.0.0.1",
               PORT=str(n_port), LOG_PATH=str(k_root / "server.log"), PART_SIZE=str(1 << 20),
               MAX_PARTS=str(1 << 20), MAX_FILE_SIZE=str(64 << 30))
    proc = subprocess.Popen([str(k_bin)], env=env,
                            stdout=open(k_root / "server.out", "w"), stderr=subprocess.STDOUT)
    ep = f"http://127.0.0.1:{n_port}"
    try:
        tp_deadline = time.monotonic() + 30
        while time.monotonic() < tp_deadline:
            try:
                if request("GET", ep + "/health/ready", timeout=1)[0] == 200:
                    break
            except Exception:
                pass
            time.sleep(0.3)
        # 登录取得程序会话，并绑定项目。
        st_login, js_login, _ = request(
            "POST", ep + "/v1/auth/login",
            {"username": "compat-admin", "password": str_password, "client": "program"})
        check(st_login == 200, "账号登录 200")
        token = js_login["session_token"]
        request("POST", ep + "/v1/auth/project", {"project_id": project},
                {"Authorization": f"Bearer {token}"})
        h = {"Authorization": f"Bearer {token}"}

        # 上传一个已知内容的 blob。
        by_data = bytes(range(256)) * 20
        sha = hashlib.sha256(by_data).hexdigest()
        st, js, _ = request("POST", ep + "/v1/uploads", {"size": len(by_data), "sha256": sha},
                            {**h, "Idempotency-Key": "cp-up"})
        check(st == 201, "创建上传 201")
        str_up = js["upload_id"]
        req = urllib.request.Request(f"{ep}/v1/uploads/{str_up}/parts/0", data=by_data,
                                     method="PUT", headers={**h, "X-Content-SHA256": sha})
        urllib.request.urlopen(req, timeout=30).read()
        st, js, _ = request("POST", f"{ep}/v1/uploads/{str_up}/complete", {}, h)
        blob = js["blob_id"]
        etag = f'"{sha}"'

        # 条件请求：ETag / If-None-Match => 304。
        st, _, hdrs = request("GET", f"{ep}/v1/blobs/{blob}", None, h, b_binary=True)
        check(st == 200 and hdrs.get("ETag") == etag, "GET 返回 ETag")
        check(hdrs.get("Accept-Ranges") == "bytes", "GET 带 Accept-Ranges")
        st, body, _ = request("GET", f"{ep}/v1/blobs/{blob}", None,
                              {**h, "If-None-Match": etag}, b_binary=True)
        check(st == 304, "If-None-Match 命中返回 304")
        # Range => 206 + Content-Range。
        st, body, hdrs = request("GET", f"{ep}/v1/blobs/{blob}", None,
                                 {**h, "Range": "bytes=10-19"}, b_binary=True)
        check(st == 206 and body == by_data[10:20], "Range 返回 206 且字节正确")
        check(hdrs.get("Content-Range", "").startswith("bytes 10-19/"), "带 Content-Range")
        # 非法 Range => 416 带 Content-Range: bytes */size。
        st, _, hdrs = request("GET", f"{ep}/v1/blobs/{blob}", None,
                              {**h, "Range": "bytes=999999-1000000"}, b_binary=True)
        check(st == 416 and hdrs.get("Content-Range") == f"bytes */{len(by_data)}",
              "越界 Range 返回 416 + Content-Range")

        # 幂等重放：同键同体 => 同一结果（同 blob_id）。
        st2, js2, _ = request("POST", ep + "/v1/uploads",
                              {"size": len(by_data), "sha256": sha},
                              {**h, "Idempotency-Key": "cp-up"})
        check(st2 == 201 and js2["upload_id"] == str_up, "同幂等键重放返回同一 upload_id")

        # 分页游标：造 3 个带已发布版本的包，limit=2 取第一页并带 next_cursor，
        # 第二页取余下（检索只列出有已发布版本的包，见 search.cpp / distributed_engine）。
        v_pkgs = []
        for n_i in range(3):
            st, js, _ = request("POST", ep + "/v1/packages", {},
                                {**h, "Idempotency-Key": f"cp-pkg-{n_i}"})
            str_pkg = js["package_id"]
            st, js, _ = request("POST", ep + f"/v1/packages/{str_pkg}/versions",
                                {"expected_parent_version": 0},
                                {**h, "Idempotency-Key": f"cp-ver-{n_i}"})
            js_manifest = {"metadata": {"device": "d1", "task": "t1",
                                        "captured_at": "2026-01-01T00:00:00Z"},
                           "entries": [{"path": "a.bin", "role": "raw",
                                        "blob_id": blob}]}
            st, js, _ = request(
                "PUT", ep + f"/v1/packages/{str_pkg}/versions/{js['version']}/manifest",
                js_manifest, h)
            request("POST", ep + f"/v1/packages/{str_pkg}/versions/{js['version']}/publish",
                    {"manifest_digest": js["manifest_digest"]},
                    {**h, "Idempotency-Key": f"cp-pub-{n_i}"})
            v_pkgs.append(str_pkg)
        st, js, _ = request("GET", ep + "/v1/packages?limit=2", None, h)
        check(st == 200 and len(js.get("items", [])) == 2, "第一页返回 2 条")
        cursor = js.get("next_cursor")
        check(bool(cursor), "第一页返回 next_cursor")
        st, js2, _ = request("GET", ep + f"/v1/packages?limit=2&cursor={cursor}", None, h)
        check(st == 200 and len(js2.get("items", [])) == 1, "第二页返回余下 1 条")
        check(len({*[p["package_id"] for p in js["items"]],
                   *[p["package_id"] for p in js2["items"]]}) == 3, "两页合计不重不漏 3 条")

        # 鉴权：无令牌 / 无效令牌 => 401。
        st, _, _ = request("GET", ep + "/v1/packages", None, {})
        check(st == 401, "缺令牌返回 401")
        st, _, _ = request("GET", ep + "/v1/packages", None,
                           {"Authorization": "Bearer deadbeef"})
        check(st == 401, "无效令牌返回 401")
    finally:
        proc.send_signal(signal.SIGTERM)
        try:
            proc.wait(timeout=10)
        except Exception:
            proc.kill()

    print(f"\n{'ALL PASS' if not v_failures else 'FAILURES: ' + '; '.join(v_failures)}")
    return 1 if v_failures else 0


if __name__ == "__main__":
    sys.exit(main())
