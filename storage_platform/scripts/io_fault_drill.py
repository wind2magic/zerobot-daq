#!/usr/bin/env python3
"""IO 故障演练：写文件失败时**报错而不是假成功**，重启后没有半提交可见。

注入手段按当前环境自动选择（都不可用时明确 SKIP 并 exit 2，绝不用 exit 0 冒充通过）：

  readonly-dir   就绪后把数据根目录树 chmod 0555，新块文件的 open(O_CREAT) 得到 EACCES，
                 服务端应返回 5xx 而不是 200。可逆（校验前 chmod 回 0755）、不需要 root、
                 不碰宿主文件系统，是最小且最干净的"文件系统错误"注入。
  rlimit-fsize   以 RLIMIT_FSIZE 限制服务端写文件大小；PART_SIZE 设为上限的 2 倍，所以
                 单个分片必然越过上限。注意 storage-server 没有忽略 SIGXFSZ：命中上限
                 时进程会被 SIGXFSZ 终止（src/main.cpp 只处理 SIGINT/SIGTERM 并忽略
                 SIGPIPE），因此该模式实际是"写中断 → 崩溃"，客户端得到连接错误而不是 200。

两条路径判据一致：

  1. 写请求不得返回成功。返回 2xx 且字节能完整读回 = 注入没命中（SKIP，exit 2）；
     返回 2xx 但字节读不回/不一致 = **假成功**（FAIL，exit 1）。
  2. 去掉注入重启后：上传会话不得变成 COMPLETE 且对象可读；对残留会话调用 complete
     不得拼出完整对象（拼出来就是"半提交可见"，FAIL）。
  3. 重启后的小对象上传必须成功：证明随后检查的"无半提交"不是靠一个起不来的服务
     得到的假阳性。

`--dry-run` 只打印计划与各注入模式可用性，不启动任何进程，exit 0。
`--self-check` 只跑注入能力探测（不启动服务端），有可用模式且找到二进制才 exit 0。

用法：

    python3 scripts/io_fault_drill.py --dry-run
    SP_TEST_SERVER_BIN=$PWD/build-grpc/storage-server \\
        python3 scripts/io_fault_drill.py --mode auto --out /tmp/io_fault.json

退出码：0 注入命中且无假成功/半提交；1 发现假成功、半提交或步骤失败；2 SKIP（缺二进制、
没有可用的注入点，或注入未命中写路径——均给出明确前置条件）。
"""

from __future__ import annotations

import argparse
import hashlib
import json
import secrets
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
from dataclasses import dataclass, field
from datetime import datetime, timezone
from pathlib import Path

try:  # 只有 POSIX 有 resource；导入失败时 rlimit-fsize 注入模式在探测阶段即判不可用。
    import resource as opt_resource
except ImportError:  # pragma: no cover - Windows 下走 readonly-dir 或 SKIP
    opt_resource = None

# 复用夜间编排的子进程入口（超时杀进程组）与服务端二进制解析，避免两份实现漂移。
from nightly_drills import repo_root, resolve_server_bin, run_command

k_exit_pass = 0
k_exit_fail = 1
k_exit_skip = 2

K_PROJECT_ID = "c" * 32
K_TOKEN = "d" * 64
K_SMALL_BYTES = 256 * 1024
K_PART_SIZE_DEFAULT = 64 << 20


class DrillError(RuntimeError):
    """演练过程中的可预期失败（未就绪、引导失败等），转成 FAIL 而不是 traceback。"""


# ---------------------------------------------------------------------------
# 注入能力探测（不启动服务端）
# ---------------------------------------------------------------------------

k_probe_code = r"""
import resource
import sys
import tempfile

n_limit = int(sys.argv[1])
resource.setrlimit(resource.RLIMIT_FSIZE, (n_limit, n_limit))
try:
    with tempfile.TemporaryFile() as h_file:
        h_file.write(b"x" * (n_limit * 2))
        h_file.flush()
    print("LIMIT_NOT_HIT")
except OSError as error:
    print("LIMIT_HIT", error.errno)
"""


def probe_rlimit_fsize(n_limit: int = 4096) -> tuple[bool, str]:
    """用子进程探测当前环境能否用 RLIMIT_FSIZE 让写文件失败。"""
    if opt_resource is None:
        return False, "当前平台没有 resource 模块，RLIMIT_FSIZE 不可用"
    try:
        proc = subprocess.run([sys.executable, "-c", k_probe_code, str(n_limit)],
                              capture_output=True, text=True, timeout=60)
    except (OSError, subprocess.TimeoutExpired) as error:
        return False, f"RLIMIT_FSIZE 探测无法执行：{error}"
    if "LIMIT_HIT" in (proc.stdout or ""):
        return True, ""
    if proc.returncode == -signal.SIGXFSZ:
        return True, ""
    if "LIMIT_NOT_HIT" in (proc.stdout or ""):
        return False, "RLIMIT_FSIZE 探测下仍能写超限文件（文件系统/内核未生效）"
    return False, (f"RLIMIT_FSIZE 探测结果无法判定（rc={proc.returncode}，"
                   f"stdout={(proc.stdout or '').strip()[:200]!r}，"
                   f"stderr={(proc.stderr or '').strip()[:200]!r}）")


def probe_readonly_dir() -> tuple[bool, str]:
    """探测只读目录能否拒绝新建文件（root 会绕过 DAC，故 root 下直接判不可用）。"""
    if hasattr(os, "geteuid") and os.geteuid() == 0:
        return False, "以 root 运行：chmod 0555 不能阻止 root 写入，改用 rlimit-fsize"
    try:
        with tempfile.TemporaryDirectory(prefix="sp-iofault-probe-") as str_dir:
            path_dir = Path(str_dir) / "readonly"
            path_dir.mkdir()
            path_dir.chmod(0o555)
            try:
                try:
                    (path_dir / "probe").write_text("x", encoding="utf-8")
                except OSError:
                    return True, ""
                return False, "只读目录下仍能创建文件（挂载选项或权限模型不支持）"
            finally:
                path_dir.chmod(0o755)
    except OSError as error:
        return False, f"只读目录探测无法执行：{error}"


@dataclass(frozen=True)
class ModeSpec:
    str_name: str
    str_title: str
    str_mechanism: str


K_MODES: dict[str, ModeSpec] = {
    "rlimit-fsize": ModeSpec("rlimit-fsize", "RLIMIT_FSIZE 写超限",
                             "服务端写文件超过上限 → EFBIG / SIGXFSZ 终止"),
    "readonly-dir": ModeSpec("readonly-dir", "数据目录只读",
                             "数据根目录 chmod 0555 → 新建块文件 EACCES"),
}


def available_modes() -> list[dict]:
    v_modes: list[dict] = []
    b_ok, str_reason = probe_rlimit_fsize()
    v_modes.append({"mode": "rlimit-fsize", "title": K_MODES["rlimit-fsize"].str_title,
                    "mechanism": K_MODES["rlimit-fsize"].str_mechanism,
                    "available": b_ok, "reason": str_reason})
    b_ok, str_reason = probe_readonly_dir()
    v_modes.append({"mode": "readonly-dir", "title": K_MODES["readonly-dir"].str_title,
                    "mechanism": K_MODES["readonly-dir"].str_mechanism,
                    "available": b_ok, "reason": str_reason})
    return v_modes


# ---------------------------------------------------------------------------
# HTTP / 服务端
# ---------------------------------------------------------------------------

def http_call(str_method: str, str_url: str, by_body: bytes | None = None,
              map_headers: dict | None = None, n_timeout: float = 30.0) -> tuple[int, bytes]:
    req = urllib.request.Request(str_url, data=by_body, method=str_method,
                                 headers=dict(map_headers or {}))
    # 演练只访问 127.0.0.1；宿主 http_proxy 会把崩溃场景变成代理 502，掩盖真实连接错误。
    h_opener = urllib.request.build_opener(urllib.request.ProxyHandler({}))
    try:
        with h_opener.open(req, timeout=n_timeout) as res:
            return int(res.status), res.read()
    except urllib.error.HTTPError as exc:
        return int(exc.code), exc.read()


def free_port() -> int:
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        return int(sock.getsockname()[1])


def _make_fsize_limit(n_limit_bytes: int):
    """返回 preexec_fn：子进程 exec 前设 RLIMIT_FSIZE（resource 已在模块层导入）。"""
    def _apply_limit() -> None:
        opt_resource.setrlimit(opt_resource.RLIMIT_FSIZE, (n_limit_bytes, n_limit_bytes))
    return _apply_limit


@dataclass
class ServerHandle:
    proc: subprocess.Popen
    base_url: str
    n_port: int
    path_root: Path
    n_limit_bytes: int | None = None
    str_log_path: str = ""
    map_env: dict = field(default_factory=dict)

    def alive(self) -> bool:
        return self.proc.poll() is None

    def stop(self, n_timeout: float = 10.0) -> None:
        if self.proc.poll() is not None:
            return
        self.proc.terminate()
        try:
            self.proc.wait(timeout=n_timeout)
        except subprocess.TimeoutExpired:
            self.proc.kill()
            try:
                self.proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                pass


def bootstrap_project(path_bin: Path, path_root: Path, str_token: str) -> None:
    """离线引导项目与写令牌（不经过 HTTP，不产生块写入）。"""
    map_env = dict(os.environ, STORAGE_ROOT=str(path_root), SP_BOOTSTRAP_TOKEN=str_token)
    for v_argv in (["bootstrap-project", "io-fault-drill", "--id", K_PROJECT_ID],
                   ["bootstrap-token", K_PROJECT_ID, "--write"]):
        result = run_command([str(path_bin), *v_argv], 120.0, repo_root(), map_env)
        if result.b_timed_out or result.n_code != 0:
            raise DrillError(f"引导失败（{'超时' if result.b_timed_out else result.n_code}）："
                             f"{' '.join(v_argv)}；{(result.str_stderr or '')[-600:]}")


def launch_server(path_bin: Path, path_root: Path, str_log_path: str,
                  n_limit_bytes: int | None = None,
                  n_part_size: int = K_PART_SIZE_DEFAULT) -> ServerHandle:
    n_port = free_port()
    map_env = dict(os.environ)
    map_env.update({
        "STORAGE_ROOT": str(path_root),
        "NODE_ID": "node-1",
        "CLUSTER_NODES": "node-1",
        "LISTEN_ADDRESS": "127.0.0.1",
        "PORT": str(n_port),
        # 日志放在数据根之外：readonly-dir 注入只该拦住数据写，不该被日志写失败干扰。
        "LOG_PATH": str(str_log_path),
        "AUTH_LEGACY_TOKEN_MODE": "shadow",
        "PART_SIZE": str(n_part_size),
        # PART_SIZE 一旦调小，服务端会按 MAX_FILE_SIZE/MAX_PARTS 复核分片配置：
        # 保持默认 1 TiB 会让 4 MiB 分片 × 16384 不足 1 TiB，启动直接被拒。
        # 取分片大小的 16 倍（仍远大于演练上传量），既满足校验又不改变注入边界。
        "MAX_FILE_SIZE": str(max(n_part_size * 16, 64 << 20)),
        "METRICS_REFRESH_SECONDS": "1",
        "WEB_LOGIN_RATE_LIMIT": "600/min",
    })
    Path(str_log_path).parent.mkdir(parents=True, exist_ok=True)
    opt_preexec = _make_fsize_limit(n_limit_bytes) if n_limit_bytes else None
    h_log = open(str_log_path, "w", encoding="utf-8")
    proc = subprocess.Popen([str(path_bin)], env=map_env, stdout=h_log,
                            stderr=subprocess.STDOUT, preexec_fn=opt_preexec)
    return ServerHandle(proc=proc, base_url=f"http://127.0.0.1:{n_port}", n_port=n_port,
                        path_root=path_root, n_limit_bytes=n_limit_bytes,
                        str_log_path=str_log_path, map_env=map_env)


def wait_ready(handle: ServerHandle, n_timeout: float) -> None:
    tp_deadline = time.monotonic() + n_timeout
    while time.monotonic() < tp_deadline:
        if not handle.alive():
            raise DrillError(f"storage-server 提前退出（code={handle.proc.poll()}），"
                             f"日志 {handle.str_log_path}")
        try:
            n_code, _ = http_call("GET", handle.base_url + "/health/ready", n_timeout=2.0)
            if n_code == 200:
                return
        except OSError:
            pass
        time.sleep(0.2)
    raise DrillError(f"{n_timeout:.0f}s 内未就绪（日志 {handle.str_log_path}）")


def get_session(str_base: str, str_token: str, str_upload_id: str) -> tuple[int, dict]:
    try:
        n_code, by_body = http_call(
            "GET", f"{str_base}/v1/uploads/{str_upload_id}",
            map_headers={"Authorization": f"Bearer {str_token}"}, n_timeout=10.0)
    except OSError:
        return 0, {}
    try:
        js_data = json.loads(by_body) if by_body else {}
    except json.JSONDecodeError:
        js_data = {}
    return n_code, js_data if isinstance(js_data, dict) else {}


def fetch_blob(str_base: str, str_token: str, str_blob_id: str) -> tuple[int, bytes]:
    try:
        return http_call("GET", f"{str_base}/v1/blobs/{str_blob_id}",
                         map_headers={"Authorization": f"Bearer {str_token}"}, n_timeout=30.0)
    except OSError:
        return 0, b""


def upload_object(str_base: str, str_token: str, by_data: bytes) -> dict:
    """完整上传一个小对象；任何阶段失败都返回结构化错误（不抛异常、不重试）。"""
    str_sha = hashlib.sha256(by_data).hexdigest()
    map_auth = {"Authorization": f"Bearer {str_token}"}
    js_result: dict = {"ok": False, "stage": "", "status": None, "error": "",
                       "upload_id": "", "blob_id": "", "parts": 0}
    try:
        n_code, by_body = http_call(
            "POST", str_base + "/v1/uploads",
            json.dumps({"size": len(by_data), "sha256": str_sha}).encode(),
            {**map_auth, "Content-Type": "application/json",
             "Idempotency-Key": "io-fault-" + secrets.token_hex(16)})
    except OSError as error:
        return {**js_result, "stage": "create", "error": f"连接错误：{error}"}
    if n_code != 201:
        return {**js_result, "stage": "create", "status": n_code,
                "error": by_body[:400].decode(errors="replace")}
    try:
        js_create = json.loads(by_body)
        str_upload = str(js_create["upload_id"])
        n_part = int(js_create.get("part_size") or len(by_data) or 1)
    except (json.JSONDecodeError, KeyError, TypeError, ValueError) as error:
        return {**js_result, "stage": "create", "status": n_code,
                "error": f"创建响应不可解析：{error}"}
    js_result["upload_id"] = str_upload
    n_offset = 0
    n_number = 0
    while n_offset < len(by_data):
        by_part = by_data[n_offset:n_offset + n_part]
        try:
            n_code, by_body = http_call(
                "PUT", f"{str_base}/v1/uploads/{str_upload}/parts/{n_number}", by_part,
                {**map_auth, "X-Content-SHA256": hashlib.sha256(by_part).hexdigest()})
        except OSError as error:
            return {**js_result, "stage": f"part-{n_number}", "parts": n_number,
                    "error": f"连接错误：{error}"}
        if n_code != 200:
            return {**js_result, "stage": f"part-{n_number}", "status": n_code,
                    "parts": n_number, "error": by_body[:400].decode(errors="replace")}
        n_offset += n_part
        n_number += 1
        js_result["parts"] = n_number
    try:
        n_code, by_body = http_call(
            "POST", f"{str_base}/v1/uploads/{str_upload}/complete", b"{}", map_auth)
    except OSError as error:
        return {**js_result, "stage": "complete", "error": f"连接错误：{error}"}
    if n_code != 200:
        return {**js_result, "stage": "complete", "status": n_code,
                "error": by_body[:400].decode(errors="replace")}
    try:
        js_complete = json.loads(by_body)
        js_result["blob_id"] = str(js_complete["blob_id"])
    except (json.JSONDecodeError, KeyError, TypeError) as error:
        return {**js_result, "stage": "complete", "status": n_code,
                "error": f"complete 响应不可解析：{error}"}
    js_result["ok"] = True
    js_result["stage"] = "complete"
    return js_result


def set_tree_mode(path_root: Path, n_mode: int) -> None:
    for str_dir, _v_dirs, _v_files in os.walk(path_root):
        try:
            os.chmod(str_dir, n_mode)
        except OSError:
            pass


# ---------------------------------------------------------------------------
# 单个注入模式
# ---------------------------------------------------------------------------

def _add_check(js_run: dict, str_name: str, b_ok: bool, str_detail: str,
               str_kind: str = "fail") -> None:
    js_run["steps"].append({"name": str_name, "ok": bool(b_ok), "kind": str_kind,
                            "detail": str_detail})


def _failures(js_run: dict) -> list[dict]:
    return [js_step for js_step in js_run["steps"]
            if not js_step["ok"] and js_step["kind"] == "fail"]


def run_mode(str_mode: str, args: argparse.Namespace, path_bin: Path,
             path_work: Path) -> dict:
    tp_start = time.monotonic()
    js_run: dict = {"mode": str_mode, "title": K_MODES[str_mode].str_title,
                    "mechanism": K_MODES[str_mode].str_mechanism,
                    "status": "not_run", "steps": [], "upload": {},
                    "write_error": {}, "elapsed_seconds": 0.0}
    path_root = path_work / str_mode
    path_root.mkdir(parents=True, exist_ok=True)
    n_limit = int(args.limit_mib * (1 << 20)) if str_mode == "rlimit-fsize" else None
    n_part = max(n_limit * 2, 1 << 20) if n_limit else K_PART_SIZE_DEFAULT
    n_upload = n_part * 2 if n_limit else int(args.upload_mib * (1 << 20))
    n_upload = max(n_upload, n_part + 64 * 1024)
    by_payload = hashlib.sha256(str_mode.encode()).digest() * (n_upload // 32)
    path_log = path_work / "logs" / f"{str_mode}.log"
    handle: ServerHandle | None = None
    handle_clean: ServerHandle | None = None
    try:
        bootstrap_project(path_bin, path_root, K_TOKEN)
        _add_check(js_run, "bootstrap", True, f"项目 {K_PROJECT_ID} 与写令牌已引导")
        handle = launch_server(path_bin, path_root, str(path_log), n_limit, n_part)
        wait_ready(handle, args.ready_timeout)
        _add_check(js_run, "ready", True,
                   f"端口 {handle.n_port} 就绪"
                   + (f"，RLIMIT_FSIZE={n_limit} 字节" if n_limit else "，无写入上限"))
        if str_mode == "readonly-dir":
            set_tree_mode(path_root, 0o555)
            _add_check(js_run, "inject", True, f"数据根 {path_root} 目录树已置为 0555")
        else:
            _add_check(js_run, "inject", True,
                       f"子进程 RLIMIT_FSIZE={n_limit} 字节，PART_SIZE={n_part} 字节")
        try:
            js_upload = upload_object(handle.base_url, K_TOKEN, by_payload)
        finally:
            if str_mode == "readonly-dir":
                set_tree_mode(path_root, 0o755)
        js_run["upload"] = {str_key: js_upload[str_key]
                            for str_key in ("ok", "stage", "status", "error",
                                            "upload_id", "blob_id", "parts")}
        b_server_died = not handle.alive()
        if js_upload["ok"]:
            n_code, by_read = fetch_blob(handle.base_url, K_TOKEN, js_upload["blob_id"])
            if n_code == 200 and by_read == by_payload:
                # 注入没有命中写路径：写成功且字节完全一致。前置条件问题，不是通过。
                _add_check(js_run, "injection_effective", False,
                           "注入未命中：上传成功且字节可完整读回（写路径未越过注入点）",
                           str_kind="skip")
                js_run["status"] = "ineffective"
                return js_run
            _add_check(js_run, "no_fake_success", False,
                       f"假成功：上传返回 2xx，但读回 status={n_code}、"
                       f"长度={len(by_read)}（期望 {len(by_payload)} 或读不到）")
            js_run["status"] = "failed"
            return js_run
        if js_upload["stage"] == "create" and not js_upload["upload_id"]:
            # 连接错误且服务端已退出：写失败以连接错误暴露（rlimit 模式的预期形态）。
            _add_check(js_run, "no_fake_success", True,
                       f"写请求未返回成功：stage={js_upload['stage']} "
                       f"status={js_upload['status']} error={js_upload['error'][:200]}")
        else:
            _add_check(js_run, "no_fake_success", True,
                       f"写请求报错而非成功：stage={js_upload['stage']} "
                       f"status={js_upload['status']} "
                       f"error={js_upload['error'][:200]}")
        js_run["write_error"] = {"stage": js_upload["stage"], "status": js_upload["status"],
                                 "error": js_upload["error"],
                                 "server_died": b_server_died}
        if b_server_died:
            _add_check(js_run, "crash_after_write_error", True,
                       f"服务端在写失败后退出（code={handle.proc.poll()}）；"
                       f"重启后继续检查半提交（日志 {path_log}）")
        handle.stop()
        handle = None
        # 去掉注入重启：同一数据根，检查是否留下可见的半提交。
        path_log_clean = path_work / "logs" / f"{str_mode}-restart.log"
        handle_clean = launch_server(path_bin, path_root, str(path_log_clean), None, n_part)
        wait_ready(handle_clean, args.ready_timeout)
        _add_check(js_run, "restart_clean", True,
                   f"无注入重启后端口 {handle_clean.n_port} 就绪"
                   f"（日志 {path_log_clean}）")
        str_upload = js_upload["upload_id"]
        js_visible = {"checked": False, "visible": False, "state": "", "blob_id": ""}
        if str_upload:
            n_code, js_session = get_session(handle_clean.base_url, K_TOKEN, str_upload)
            js_visible.update({"checked": True, "state": str(js_session.get("state", "")),
                               "blob_id": str(js_session.get("blob_id") or ""),
                               "status": n_code})
            str_blob = str(js_session.get("blob_id") or "")
            if str_blob:
                n_blob_code, by_blob = fetch_blob(handle_clean.base_url, K_TOKEN, str_blob)
                js_visible["visible"] = n_blob_code == 200
                _add_check(js_run, "no_half_commit_visible", n_blob_code != 200,
                           (f"重启后对象 {str_blob} 仍可见（status={n_blob_code}，"
                            f"长度={len(by_blob)}）：写请求报错却提交了对象")
                           if n_blob_code == 200 else
                           (f"对象 {str_blob} 不可读（status={n_blob_code}）"))
            else:
                _add_check(js_run, "no_half_commit_visible", True,
                           f"重启后无可见对象（会话 state={js_visible['state']!r}，"
                           "没有 blob_id）")
            if js_visible["state"] != "COMPLETE":
                # 半提交的会话若还能被 complete 拼成对象，就是"半提交可见"的另一半。
                n_code, by_body = 0, b""
                try:
                    n_code, by_body = http_call(
                        "POST", f"{handle_clean.base_url}/v1/uploads/{str_upload}/complete",
                        b"{}", {"Authorization": f"Bearer {K_TOKEN}"}, n_timeout=30.0)
                except OSError as error:
                    _add_check(js_run, "complete_after_restart", True,
                               f"complete 连接错误（视为拒绝）：{error}")
                else:
                    if n_code == 200:
                        try:
                            str_blob = str(json.loads(by_body)["blob_id"])
                        except (json.JSONDecodeError, KeyError, TypeError):
                            str_blob = ""
                        n_blob_code, by_blob = (fetch_blob(handle_clean.base_url, K_TOKEN,
                                                           str_blob)
                                                if str_blob else (0, b""))
                        _add_check(js_run, "complete_after_restart", False,
                                   f"残缺会话在重启后被 complete 成对象 {str_blob or '?'}"
                                   f"（读回 status={n_blob_code}，长度={len(by_blob)}）；"
                                   "半提交被拼成可见对象")
                    else:
                        _add_check(js_run, "complete_after_restart", True,
                                   f"残缺会话 complete 被拒绝（status={n_code}）")
        else:
            _add_check(js_run, "no_half_commit_visible", True,
                       "创建阶段即失败，没有上传会话可残留")
        js_run["after_restart"] = js_visible
        js_upload_small = upload_object(handle_clean.base_url, K_TOKEN,
                                        hashlib.sha256(b"small").digest()
                                        * (K_SMALL_BYTES // 32))
        if not js_upload_small["ok"]:
            _add_check(js_run, "healthy_after_restart", False,
                       f"重启后小对象上传失败：stage={js_upload_small['stage']} "
                       f"status={js_upload_small['status']} {js_upload_small['error'][:200]}")
        else:
            n_code, by_read = fetch_blob(handle_clean.base_url, K_TOKEN,
                                         js_upload_small["blob_id"])
            _add_check(js_run, "healthy_after_restart",
                       n_code == 200 and len(by_read) == K_SMALL_BYTES,
                       f"重启后小对象上传并读回（status={n_code}，长度={len(by_read)}）")
        js_run["status"] = "failed" if _failures(js_run) else "passed"
        return js_run
    except (DrillError, OSError) as error:
        js_run["status"] = "failed"
        _add_check(js_run, "drill", False, f"{type(error).__name__}: {error}")
        return js_run
    finally:
        for opt_handle in (handle, handle_clean):
            if opt_handle is not None:
                try:
                    opt_handle.stop()
                except OSError:
                    pass
        if str_mode == "readonly-dir":
            set_tree_mode(path_root, 0o755)
        js_run["elapsed_seconds"] = round(time.monotonic() - tp_start, 3)


# ---------------------------------------------------------------------------
# 汇总
# ---------------------------------------------------------------------------

def decide_verdict(v_runs: list[dict], v_modes: list[dict]) -> tuple[str, int, str]:
    if any(js_run["status"] == "failed" for js_run in v_runs):
        return "fail", k_exit_fail, ""
    if any(js_run["status"] == "passed" for js_run in v_runs):
        return "pass", k_exit_pass, ""
    if not v_runs:
        str_reason = "；".join(f"{js_mode['mode']}={js_mode['reason']}" for js_mode in v_modes
                              if not js_mode["available"])
        return "skip", k_exit_skip, f"没有可用的注入点：{str_reason}"
    v_ineffective = [js_run["mode"] for js_run in v_runs if js_run["status"] == "ineffective"]
    return ("skip", k_exit_skip,
            f"注入未命中写路径（前置条件不满足）：{v_ineffective}；"
            "需确认服务端写路径会创建新文件（PART_SIZE/上传大小）")


def _new_report(args: argparse.Namespace) -> dict:
    return {"tool": "io_fault_drill", "schema": 1,
            "started_at": datetime.now(timezone.utc).isoformat(timespec="seconds"),
            "finished_at": "", "elapsed_seconds": 0.0, "dry_run": bool(args.dry_run),
            "mode": args.mode, "server_bin": "", "server_bin_reason": "",
            "injection_modes": [], "runs": [], "skip_reason": "", "verdict": "not_run"}


def write_report(js_report: dict, args: argparse.Namespace) -> None:
    js_report["finished_at"] = datetime.now(timezone.utc).isoformat(timespec="seconds")
    if args.out:
        path_out = Path(args.out)
        if path_out.parent and not path_out.parent.exists():
            path_out.parent.mkdir(parents=True, exist_ok=True)
        path_out.write_text(json.dumps(js_report, ensure_ascii=False, indent=2) + "\n",
                            encoding="utf-8")
        print(f"报告写入 {path_out}")
    else:
        print(json.dumps(js_report, ensure_ascii=False, indent=2))


def print_run(js_run: dict) -> None:
    str_tag = {"passed": "PASS", "failed": "FAIL", "ineffective": "SKIP",
               "not_run": "NOTRUN"}.get(js_run["status"], js_run["status"])
    print(f"{str_tag:7s} [{js_run['mode']}] {js_run['title']}", flush=True)
    for js_step in js_run["steps"]:
        str_mark = "ok" if js_step["ok"] else ("SKIP" if js_step["kind"] == "skip" else "FAIL")
        print(f"        {str_mark:4s} {js_step['name']}: {js_step['detail']}", flush=True)


def parse_args(v_argv: list[str] | None = None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--mode", default="auto",
                        choices=["auto", "rlimit-fsize", "readonly-dir"],
                        help="注入模式（auto=运行所有可用模式）")
    parser.add_argument("--server-bin", default="",
                        help="storage-server 路径（缺省按 SP_TEST_SERVER_BIN → build-grpc → build）")
    parser.add_argument("--root", default="", help="演练工作根（缺省 mkdtemp）")
    parser.add_argument("--keep", action="store_true", help="保留工作根（含数据目录与日志）")
    parser.add_argument("--limit-mib", type=float, default=2.0,
                        help="rlimit-fsize 模式的单文件上限（MiB，默认 2）")
    parser.add_argument("--upload-mib", type=float, default=8.0,
                        help="readonly-dir 模式的上传大小（MiB，默认 8）")
    parser.add_argument("--ready-timeout", type=float, default=30.0,
                        help="服务端就绪超时（秒，默认 30）")
    parser.add_argument("--out", default="", help="JSON 报告路径（缺省打印到 stdout）")
    parser.add_argument("--dry-run", action="store_true",
                        help="只打印计划与注入能力探测结果，不启动服务端（exit 0）")
    parser.add_argument("--self-check", action="store_true",
                        help="只做前置探测（二进制/注入能力），不启动服务端")
    parser.add_argument("--require-bin", action="store_true",
                        help="缺 storage-server 时按失败（exit 1）而不是 SKIP（exit 2），供 CI 接线")
    args = parser.parse_args(v_argv)
    if args.limit_mib <= 0 or args.upload_mib <= 0 or args.ready_timeout <= 0:
        parser.error("--limit-mib/--upload-mib/--ready-timeout 必须为正")
    return args


def main(v_argv: list[str] | None = None) -> int:
    args = parse_args(v_argv)
    tp_start = time.monotonic()
    js_report = _new_report(args)
    if args.server_bin:
        path_bin = Path(args.server_bin)
        str_bin_reason = "" if path_bin.is_file() and os.access(path_bin, os.X_OK) else (
            f"--server-bin 不可用：{path_bin}")
        path_bin = path_bin if not str_bin_reason else None
    else:
        path_bin, str_bin_reason = resolve_server_bin()
    js_report["server_bin"] = str(path_bin) if path_bin else ""
    js_report["server_bin_reason"] = str_bin_reason
    v_modes = available_modes()
    js_report["injection_modes"] = v_modes
    v_targets = ([js_mode for js_mode in v_modes if js_mode["available"]]
                 if args.mode == "auto" else
                 [js_mode for js_mode in v_modes if js_mode["mode"] == args.mode])

    if args.dry_run:
        print(f"io_fault_drill dry-run：服务端={path_bin or '缺失'}（{str_bin_reason or '可用'}）")
        for js_mode in v_modes:
            print(f"  注入 {js_mode['mode']:<13s} "
                  f"{'可用' if js_mode['available'] else '不可用'}："
                  f"{js_mode['mechanism']}"
                  + ("" if js_mode["available"] else f"（{js_mode['reason']}）"))
        for js_mode in v_targets:
            if js_mode["mode"] == "rlimit-fsize":
                n_limit = int(args.limit_mib * (1 << 20))
                print(f"  [{js_mode['mode']}] 引导 → 启动（RLIMIT_FSIZE={n_limit} 字节，"
                      f"PART_SIZE={n_limit * 2}）→ 上传 {n_limit * 4} 字节 → 期望报错/崩溃")
            else:
                print(f"  [{js_mode['mode']}] 引导 → 启动 → chmod 0555 数据根 → "
                      f"上传 {int(args.upload_mib * (1 << 20))} 字节 → 期望 5xx")
            print("       → 去掉注入重启 → 会话不得 COMPLETE/不可读 → complete 应被拒绝 "
                  "→ 小对象上传成功")
        print(f"  引导命令：{path_bin or '<server-bin>'} bootstrap-project io-fault-drill "
              f"--id {K_PROJECT_ID}")
        print("dry-run：未启动任何进程（exit 0）。")
        js_report["verdict"] = "planned"
        js_report["elapsed_seconds"] = round(time.monotonic() - tp_start, 3)
        write_report(js_report, args)
        return k_exit_pass

    if args.self_check:
        b_ok = path_bin is not None and bool(v_targets)
        print(f"self-check：server_bin={path_bin or '缺失'}，"
              f"可用注入模式={[js_mode['mode'] for js_mode in v_targets]}")
        for js_mode in v_modes:
            if not js_mode["available"]:
                print(f"  不可用 {js_mode['mode']}：{js_mode['reason']}")
        js_report["verdict"] = "self_check"
        js_report["elapsed_seconds"] = round(time.monotonic() - tp_start, 3)
        write_report(js_report, args)
        if not b_ok:
            print("self-check 失败：缺二进制或没有可用注入点", file=sys.stderr)
            return k_exit_fail if (args.require_bin and path_bin is None) else k_exit_skip
        return k_exit_pass

    if path_bin is None:
        str_reason = f"缺 storage-server：{str_bin_reason}"
        print(f"SKIP {str_reason}", file=sys.stderr)
        js_report["verdict"] = "skip"
        js_report["skip_reason"] = str_reason
        js_report["elapsed_seconds"] = round(time.monotonic() - tp_start, 3)
        write_report(js_report, args)
        return k_exit_fail if args.require_bin else k_exit_skip
    if not v_targets:
        str_reason = ("没有可用的注入点："
                      + "；".join(f"{js_mode['mode']}={js_mode['reason']}" for js_mode in v_modes
                                 if js_mode["mode"] == args.mode or args.mode == "auto"))
        print(f"SKIP {str_reason}", file=sys.stderr)
        js_report["verdict"] = "skip"
        js_report["skip_reason"] = str_reason
        js_report["elapsed_seconds"] = round(time.monotonic() - tp_start, 3)
        write_report(js_report, args)
        return k_exit_skip

    b_created_work = False
    if args.root:
        path_work = Path(args.root)
        path_work.mkdir(parents=True, exist_ok=True)
    else:
        path_work = Path(tempfile.mkdtemp(prefix="sp-iofault-"))
        b_created_work = True
    try:
        for js_mode in v_targets:
            js_run = run_mode(js_mode["mode"], args, path_bin, path_work)
            js_report["runs"].append(js_run)
            print_run(js_run)
        str_verdict, n_code, str_reason = decide_verdict(js_report["runs"], v_modes)
        js_report["verdict"] = str_verdict
        js_report["skip_reason"] = str_reason
        print(f"结论：{str_verdict}"
              + (f"（{str_reason}）" if str_reason else "")
              + f"；工作根 {path_work}")
        js_report["elapsed_seconds"] = round(time.monotonic() - tp_start, 3)
        write_report(js_report, args)
        return n_code
    finally:
        if b_created_work and not args.keep:
            shutil.rmtree(path_work, ignore_errors=True)
        elif args.keep or args.root:
            print(f"保留工作根 {path_work}")


if __name__ == "__main__":
    raise SystemExit(main())
