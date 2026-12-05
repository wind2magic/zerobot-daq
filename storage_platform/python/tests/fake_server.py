"""单元测试用的最小假服务端：按 docs/api.md 实现 SDK 依赖的端点。

只服务于测试：支持分片上传、Range/If-Range 下载、包与版本流程，以及可编程的失败
注入（含 Retry-After）和请求记录，用于验证重试分类、幂等键复用与续传行为。
"""

from __future__ import annotations

import hashlib
import json
import re
import threading
import time
import uuid
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from typing import Any, Optional
from urllib.parse import parse_qs, unquote, urlparse

k_error_messages = {
    400: ("invalid_request", "请求不合法"),
    401: ("unauthorized", "凭据无效"),
    403: ("forbidden", "权限不足"),
    404: ("not_found", "对象不存在"),
    409: ("version_conflict", "版本冲突"),
    410: ("upload_expired", "上传会话已过期"),
    413: ("request_too_large", "请求体过大"),
    416: ("range_not_satisfiable", "范围不可满足"),
    422: ("checksum_mismatch", "校验失败"),
    429: ("concurrency_limit", "并发受限"),
    500: ("internal_error", "内部错误"),
    503: ("database_unavailable", "数据库不可用"),
    507: ("insufficient_storage", "容量不足"),
}

_re_content_range = re.compile(r"^\s*bytes\s+(\d+)-(\d+)/(\d+|\*)\s*$")


def _hex32() -> str:
    return uuid.uuid4().hex


def _strip_weak(str_value: str) -> str:
    """去掉弱校验前缀 W/ 与首尾引号，与服务端 stripWeak 一致。"""
    str_value = str_value.strip()
    if str_value[:2] in ("W/", "w/"):
        str_value = str_value[2:]
    if len(str_value) >= 2 and str_value[0] == '"' and str_value[-1] == '"':
        str_value = str_value[1:-1]
    return str_value


def _etag_matches(str_if_none: str, str_etag: str) -> bool:
    """If-None-Match 语义：* 命中；逗号列表任一命中；弱前缀参与比较。
    与服务端 common/range.h 的 etagMatches 保持一致。"""
    str_candidate = str_if_none.strip()
    if not str_candidate:
        return False
    if str_candidate == "*":
        return True
    str_wanted = _strip_weak(str_etag)
    return any(_strip_weak(str_part) == str_wanted
               for str_part in str_candidate.split(",") if str_part.strip())


def _strong_etag_matches(str_if_range: str, str_etag: str) -> bool:
    """If-Range 只接受匹配的强 ETag；弱校验（W/）一律视为不匹配。"""
    str_candidate = str_if_range.strip()
    if str_candidate[:2] in ("W/", "w/"):
        return False
    return _strip_weak(str_candidate) == _strip_weak(str_etag)


def _now_iso() -> str:
    return time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime())


def _canonical(js_value: Any) -> str:
    return json.dumps(js_value, sort_keys=True, separators=(",", ":"), ensure_ascii=False)


class FakeState:
    """跨请求共享的服务端状态与测试钩子。"""

    def __init__(self, n_part_size: int = 64) -> None:
        self.mtx = threading.Lock()
        self.n_part_size = int(n_part_size)
        self.uploads: dict[str, dict] = {}
        self.blobs: dict[str, bytes] = {}
        self.packages: dict[str, dict] = {}
        self.idempotency: dict[str, tuple] = {}
        self.requests: list[dict] = []
        self.v_part_puts: list[tuple] = []
        self.v_failures: list[dict] = []
        self.fn_on_part = None
        self.str_redirect_location: Optional[str] = None
        self.n_inflight = 0
        self.n_inflight_max = 0
        # 转换任务状态：task_queue 维持 QUEUED 的 FIFO 领取顺序。
        self.conversions: dict[str, dict] = {}
        self.task_queue: list[str] = []
        # 程序会话令牌集合（login/logout 用）。
        self.sessions: set[str] = set()
        self.current_project: Optional[str] = None
        # 授权门（评审 B123-R04 的"真实 HTTP 授权校验"用）：默认关闭，开启后除
        # /v1/auth/login 与 /v1/auth/logout 外的请求都必须带 state.sessions 里的有效
        # Bearer 令牌，否则 401 session_expired。默认关闭以免影响既有用例。
        self.b_require_auth = False
        # 成功登录次数：并发 401 只允许续期一次，用例按它断言。
        self.n_logins = 0

    # -- 转换任务辅助 ------------------------------------------------------

    def add_task(self, str_converter: str, str_source_package: str, n_source_version: int,
                 js_parameters: Optional[dict] = None) -> str:
        """直接注册一个 QUEUED 任务（测试无需走幂等创建接口）。"""
        str_task = _hex32()
        with self.mtx:
            self.conversions[str_task] = {
                "task_id": str_task,
                "source_package_id": str_source_package,
                "source_version": n_source_version,
                "converter": str_converter,
                "parameters": js_parameters or {},
                "state": "QUEUED",
                "progress": 0,
                "cancel_requested": False,
                "result_package_id": None,
                "result_version": None,
                "error": None,
                "worker_id": "",
                "attempts": 0,
            }
            self.task_queue.append(str_task)
        return str_task

    def expire_sessions(self) -> None:
        """让全部程序会话立即失效（模拟会话到期）。"""
        with self.mtx:
            self.sessions.clear()

    def get_task(self, str_task: str) -> dict:
        with self.mtx:
            return json.loads(json.dumps(self.conversions[str_task]))

    def set_task_state(self, str_task: str, str_state: str) -> None:
        with self.mtx:
            self.conversions[str_task]["state"] = str_state

    def add_failure(
        self,
        str_method: str,
        str_path_pattern: str,
        n_status: int,
        n_times: int = 1,
        opt_retry_after: Optional[str] = None,
        opt_code: Optional[str] = None,
    ) -> None:
        with self.mtx:
            self.v_failures.append(
                {
                    "method": str_method.upper(),
                    "re": re.compile(str_path_pattern),
                    "status": n_status,
                    "left": n_times,
                    "retry_after": opt_retry_after,
                    "code": opt_code,
                }
            )

    def take_failure(self, str_method: str, str_path: str) -> Optional[dict]:
        with self.mtx:
            for js_failure in self.v_failures:
                if js_failure["left"] > 0 and js_failure["method"] == str_method.upper() and js_failure["re"].search(str_path):
                    js_failure["left"] -= 1
                    return dict(js_failure)
        return None

    def record(self, js_request: dict) -> None:
        with self.mtx:
            self.requests.append(js_request)

    def find_requests(self, str_method: str, str_path_pattern: str) -> list[dict]:
        re_pattern = re.compile(str_path_pattern)
        return [
            js_req
            for js_req in self.requests
            if js_req["method"] == str_method.upper() and re_pattern.search(js_req["path"])
        ]

    def enter(self) -> None:
        with self.mtx:
            self.n_inflight += 1
            self.n_inflight_max = max(self.n_inflight_max, self.n_inflight)

    def leave(self) -> None:
        with self.mtx:
            self.n_inflight -= 1


class FakeStorageServer:
    """在 127.0.0.1 的临时端口上运行假服务端。"""

    def __init__(self, n_part_size: int = 64) -> None:
        self.state = FakeState(n_part_size)
        self.m_server = ThreadingHTTPServer(("127.0.0.1", 0), _make_handler(self.state))
        self.m_server.daemon_threads = True
        self.m_thread = threading.Thread(target=self.m_server.serve_forever, daemon=True)

    @property
    def endpoint(self) -> str:
        str_host, n_port = self.m_server.server_address[:2]
        return f"http://{str_host}:{n_port}"

    def start(self) -> "FakeStorageServer":
        self.m_thread.start()
        return self

    def stop(self) -> None:
        self.m_server.shutdown()
        self.m_server.server_close()
        self.m_thread.join(timeout=5)

    def __enter__(self) -> "FakeStorageServer":
        return self.start()

    def __exit__(self, opt_exc_type, opt_exc, opt_tb) -> None:
        self.stop()


def _make_handler(state: FakeState):
    class _Handler(BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"
        server_version = "FakeSP/1.0"

        # 测试期间保持安静
        def log_message(self, *args: Any) -> None:
            pass

        # ------------------------------------------------------------------
        # 路由
        # ------------------------------------------------------------------

        def do_GET(self) -> None:
            self._handle("GET")

        def do_HEAD(self) -> None:
            self._handle("HEAD")

        def do_POST(self) -> None:
            self._handle("POST")

        def do_PUT(self) -> None:
            self._handle("PUT")

        def do_DELETE(self) -> None:
            self._handle("DELETE")

        def _handle(self, str_method: str) -> None:
            state.enter()
            try:
                v_url = urlparse(self.path)
                str_path = v_url.path
                map_query = parse_qs(v_url.query, keep_blank_values=True)
                by_body = self._read_body()
                state.record(
                    {
                        "method": str_method,
                        "path": str_path,
                        "query": map_query,
                        "headers": {str_key: str_value for str_key, str_value in self.headers.items()},
                        "n_body": len(by_body),
                        "time": time.time(),
                    }
                )
                js_failure = state.take_failure(str_method, str_path)
                if js_failure:
                    str_code = js_failure["code"] or k_error_messages.get(js_failure["status"], ("internal_error", ""))[0]
                    map_headers = {}
                    if js_failure["retry_after"]:
                        map_headers["Retry-After"] = js_failure["retry_after"]
                    self._send_error(js_failure["status"], str_code, "注入的失败", map_headers)
                    return
                self._route(str_method, str_path, map_query, by_body)
            finally:
                state.leave()

        def _route(self, str_method: str, str_path: str, map_query: dict, by_body: bytes) -> None:
            # 授权门（默认关闭）：开启后数据面请求必须携带有效会话令牌。用它验证
            # "旧会话过期 → 401 → 续期并重放"，而不是只断言令牌属性。
            if state.b_require_auth and str_path not in ("/v1/auth/login", "/v1/auth/logout"):
                str_auth = self.headers.get("Authorization") or ""
                str_token = str_auth.split(" ", 1)[1] if str_auth.startswith("Bearer ") else ""
                with state.mtx:
                    b_valid = bool(str_token) and str_token in state.sessions
                if not b_valid:
                    return self._send_error(401, "session_expired", "会话已过期")
            if str_method == "POST" and str_path == "/v1/uploads":
                return self._create_upload(by_body)
            m = re.match(r"^/v1/uploads/([0-9a-f]{32})$", str_path)
            if str_method == "GET" and m:
                return self._get_upload(m.group(1))
            m = re.match(r"^/v1/uploads/([0-9a-f]{32})/parts/(\d+)$", str_path)
            if str_method == "PUT" and m:
                return self._put_part(m.group(1), int(m.group(2)), by_body)
            m = re.match(r"^/v1/uploads/([0-9a-f]{32})/complete$", str_path)
            if str_method == "POST" and m:
                return self._complete_upload(m.group(1))
            m = re.match(r"^/v1/blobs/([0-9a-f]{32})$", str_path)
            if str_method in ("GET", "HEAD") and m:
                return self._get_blob(str_method, m.group(1))
            if str_method == "POST" and str_path == "/v1/packages":
                return self._create_package(by_body)
            if str_method == "GET" and str_path == "/v1/packages":
                return self._list_packages(map_query)
            m = re.match(r"^/v1/packages/([0-9a-f]{32})/versions$", str_path)
            if str_method == "POST" and m:
                return self._create_version(m.group(1), by_body)
            m = re.match(r"^/v1/packages/([0-9a-f]{32})/versions/(\d+)$", str_path)
            if str_method == "GET" and m:
                return self._get_version(m.group(1), int(m.group(2)))
            if str_method == "DELETE" and m:
                return self._delete_version(m.group(1), int(m.group(2)))
            m = re.match(r"^/v1/packages/([0-9a-f]{32})/versions/(\d+)/manifest$", str_path)
            if str_method == "PUT" and m:
                return self._put_manifest(m.group(1), int(m.group(2)), by_body)
            m = re.match(r"^/v1/packages/([0-9a-f]{32})/versions/(\d+)/publish$", str_path)
            if str_method == "POST" and m:
                return self._publish(m.group(1), int(m.group(2)), by_body)
            # ---- 转换任务（SP-CLIENT-ARCH-001 §4）：供 Worker runner 测试使用 ----
            if str_method == "POST" and str_path == "/v1/conversions":
                return self._create_task(by_body)
            if str_method == "POST" and str_path == "/v1/conversions/claim":
                return self._claim_task(by_body)
            m = re.match(r"^/v1/conversions/([0-9a-f]{32})$", str_path)
            if str_method == "GET" and m:
                return self._get_task(m.group(1))
            m = re.match(r"^/v1/conversions/([0-9a-f]{32})/(heartbeat|complete|fail)$", str_path)
            if str_method == "POST" and m:
                return self._task_action(m.group(1), m.group(2), by_body)
            # ---- 账号会话（SDK login/logout；语义见 docs/ui-username-password-auth-design.md）----
            if str_method == "POST" and str_path == "/v1/auth/login":
                return self._login(by_body)
            if str_method == "POST" and str_path == "/v1/auth/logout":
                return self._logout()
            if str_method == "POST" and str_path == "/v1/auth/project":
                return self._select_project(by_body)
            self._send_error(404, "not_found", f"未知路径 {str_method} {str_path}")

        # ------------------------------------------------------------------
        # 基础工具
        # ------------------------------------------------------------------

        def _read_body(self) -> bytes:
            n_length = int(self.headers.get("Content-Length") or 0)
            if n_length <= 0:
                return b""
            return self.rfile.read(n_length)

        def _send_json(self, n_status: int, js_body: Any, map_extra: Optional[dict] = None, b_head: bool = False) -> None:
            by_body = json.dumps(js_body, ensure_ascii=False).encode("utf-8")
            self.send_response(n_status)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(by_body)))
            self.send_header("X-Request-ID", _hex32())
            for str_key, str_value in (map_extra or {}).items():
                self.send_header(str_key, str_value)
            self.end_headers()
            if not b_head:
                self.wfile.write(by_body)

        def _send_error(
            self, n_status: int, str_code: str, str_message: str, map_extra: Optional[dict] = None
        ) -> None:
            self._send_json(
                n_status,
                {"error": {"code": str_code, "message": str_message, "request_id": _hex32()}},
                map_extra,
            )

        def _require_key(self, str_method: str, str_path: str, js_body: Any):
            """幂等键处理：同键同指纹返回原结果，同键不同指纹返回 409。"""

            str_key = self.headers.get("Idempotency-Key")
            if not str_key:
                self._send_error(400, "invalid_request", "缺少 Idempotency-Key")
                return None
            str_scoped_key = f"{str_method} {str_path} {str_key}"
            str_fingerprint = f"{str_method} {str_path} {_canonical(js_body)}"
            with state.mtx:
                js_prev = state.idempotency.get(str_scoped_key)
            if js_prev is None:
                return ("new", str_scoped_key, str_fingerprint)
            if js_prev[0] != str_fingerprint:
                self._send_error(409, "idempotency_conflict", "同一 key 对应不同请求")
                return None
            self._send_json(js_prev[1], js_prev[2])
            return None

        def _remember(self, str_key: str, str_fingerprint: str, n_status: int, js_body: Any) -> None:
            with state.mtx:
                state.idempotency[str_key] = (str_fingerprint, n_status, js_body)

        # ------------------------------------------------------------------
        # 上传
        # ------------------------------------------------------------------

        def _create_upload(self, by_body: bytes) -> None:
            try:
                js_body = json.loads(by_body.decode("utf-8"))
            except ValueError:
                return self._send_error(400, "invalid_request", "请求体不是 JSON")
            js_idem = self._require_key("POST", "/v1/uploads", js_body)
            if js_idem is None:
                return
            _, str_key, str_fingerprint = js_idem
            n_size = int(js_body["size"])
            str_sha256 = str(js_body["sha256"])
            js_session = {
                "upload_id": _hex32(),
                "blob_id": _hex32(),
                "size": n_size,
                "sha256": str_sha256,
                "part_size": state.n_part_size,
                "state": "OPEN",
                "expires_at": "2026-12-31T00:00:00Z",
                "completed_at": None,
                "parts": {},
            }
            with state.mtx:
                state.uploads[js_session["upload_id"]] = js_session
            js_body_out = {k: js_session[k] for k in ("upload_id", "blob_id", "size", "sha256", "part_size", "state", "expires_at")}
            self._remember(str_key, str_fingerprint, 201, js_body_out)
            self._send_json(201, js_body_out)

        def _get_upload(self, str_upload_id: str) -> None:
            with state.mtx:
                js_session = state.uploads.get(str_upload_id)
                if js_session is None:
                    js_out = None
                elif js_session["state"] == "EXPIRED":
                    js_out = "expired"
                else:
                    js_out = {
                        str_key: js_session[str_key]
                        for str_key in ("upload_id", "blob_id", "size", "sha256", "part_size", "state", "expires_at", "completed_at")
                    }
                    js_out["parts"] = [
                        {"number": n_number, "size": js_part["size"], "sha256": js_part["sha256"]}
                        for n_number, js_part in sorted(js_session["parts"].items())
                    ]
            if js_out is None:
                return self._send_error(404, "not_found", "会话不存在")
            if js_out == "expired":
                return self._send_error(410, "upload_expired", "会话已过期")
            self._send_json(200, js_out)

        def _put_part(self, str_upload_id: str, n_number: int, by_body: bytes) -> None:
            str_declared = self.headers.get("X-Content-SHA256")
            if not str_declared:
                return self._send_error(400, "invalid_request", "缺少 X-Content-SHA256")
            str_actual = hashlib.sha256(by_body).hexdigest()
            if str_actual != str_declared:
                return self._send_error(422, "checksum_mismatch", "分片 hash 不匹配")
            with state.mtx:
                js_session = state.uploads.get(str_upload_id)
                js_error = None
                js_out = None
                fn_on_part = state.fn_on_part
                if js_session is None:
                    js_error = (404, "not_found", "会话不存在")
                elif js_session["state"] != "OPEN":
                    js_error = (409, "invalid_state", "会话不接受新分片")
                else:
                    n_count = max(1, (js_session["size"] + js_session["part_size"] - 1) // js_session["part_size"])
                    n_offset = n_number * js_session["part_size"]
                    n_expect = min(js_session["part_size"], js_session["size"] - n_offset)
                    js_prev = js_session["parts"].get(n_number)
                    if js_session["size"] == 0 or n_number >= n_count:
                        js_error = (400, "invalid_request", "分片号越界")
                    elif len(by_body) != n_expect:
                        js_error = (422, "checksum_mismatch", "分片长度不符")
                    elif js_prev is not None and js_prev["sha256"] != str_actual:
                        js_error = (409, "part_conflict", "分片内容冲突")
                    elif js_prev is not None:
                        js_out = {"number": n_number, "size": js_prev["size"], "sha256": js_prev["sha256"]}
                    else:
                        js_session["parts"][n_number] = {"size": len(by_body), "sha256": str_actual, "data": by_body}
                        state.v_part_puts.append((str_upload_id, n_number))
                        js_out = {"number": n_number, "size": len(by_body), "sha256": str_actual}
            if js_error is not None:
                return self._send_error(*js_error)
            if fn_on_part is not None:
                fn_on_part(str_upload_id, n_number)
            self._send_json(200, js_out)

        def _complete_upload(self, str_upload_id: str) -> None:
            with state.mtx:
                js_session = state.uploads.get(str_upload_id)
                js_error = None
                if js_session is None:
                    js_error = (404, "not_found", "会话不存在")
                elif js_session["state"] == "EXPIRED":
                    js_error = (410, "upload_expired", "会话已过期")
                elif js_session["state"] == "COMPLETE":
                    pass
                else:
                    n_count = 0 if js_session["size"] == 0 else (js_session["size"] + js_session["part_size"] - 1) // js_session["part_size"]
                    if len(js_session["parts"]) != n_count:
                        js_error = (409, "invalid_state", "分片不连续")
                    else:
                        by_data = b"".join(js_session["parts"][n_index]["data"] for n_index in range(n_count))
                        str_actual = hashlib.sha256(by_data).hexdigest()
                        if len(by_data) != js_session["size"] or str_actual != js_session["sha256"]:
                            js_error = (422, "checksum_mismatch", "整文件校验失败")
                        else:
                            js_session["state"] = "COMPLETE"
                            js_session["completed_at"] = _now_iso()
                            state.blobs[js_session["blob_id"]] = by_data
                if js_error is None:
                    js_out = {
                        "blob_id": js_session["blob_id"],
                        "size": js_session["size"],
                        "sha256": js_session["sha256"],
                        "state": "COMPLETE",
                    }
            if js_error is not None:
                return self._send_error(*js_error)
            self._send_json(200, js_out)

        # ------------------------------------------------------------------
        # Blob 读取
        # ------------------------------------------------------------------

        def _get_blob(self, str_method: str, str_blob_id: str) -> None:
            with state.mtx:
                by_data = state.blobs.get(str_blob_id)
            if by_data is None:
                return self._send_error(404, "not_found", "Blob 不存在")
            if state.str_redirect_location:
                self.send_response(302)
                self.send_header("Location", state.str_redirect_location)
                self.send_header("Content-Length", "0")
                self.send_header("X-Request-ID", _hex32())
                self.end_headers()
                return
            str_sha = hashlib.sha256(by_data).hexdigest()
            str_etag = f'"{str_sha}"'
            map_headers = {
                "Accept-Ranges": "bytes",
                "ETag": str_etag,
                "X-Content-SHA256": str_sha,
                "Content-Type": "application/octet-stream",
            }
            str_if_none = self.headers.get("If-None-Match")
            if str_if_none and _etag_matches(str_if_none, str_etag):
                self.send_response(304)
                for str_key, str_value in map_headers.items():
                    self.send_header(str_key, str_value)
                self.send_header("X-Request-ID", _hex32())
                self.send_header("Content-Length", "0")
                self.end_headers()
                return
            str_range = self.headers.get("Range")
            str_if_range = self.headers.get("If-Range")
            if str_method == "HEAD" or str_range is None:
                v_range = None
            elif str_if_range is not None and not _strong_etag_matches(str_if_range, str_etag):
                # 弱 ETag、日期形式或不匹配 → 忽略 Range 返回完整文件
                v_range = None
            else:
                v_range = _parse_range(str_range, len(by_data))
                if v_range is None:
                    self._send_error(
                        416,
                        "range_not_satisfiable",
                        "范围不可满足",
                        {"Content-Range": f"bytes */{len(by_data)}"},
                    )
                    return
            if v_range is None:
                n_status = 200
                by_out = by_data
            else:
                n_start, n_end = v_range
                n_status = 206
                by_out = by_data[n_start : n_end + 1]
                map_headers["Content-Range"] = f"bytes {n_start}-{n_end}/{len(by_data)}"
            self.send_response(n_status)
            for str_key, str_value in map_headers.items():
                self.send_header(str_key, str_value)
            self.send_header("X-Request-ID", _hex32())
            self.send_header("Content-Length", str(len(by_out)))
            self.end_headers()
            if str_method != "HEAD":
                self.wfile.write(by_out)

        # ------------------------------------------------------------------
        # 包与版本
        # ------------------------------------------------------------------

        def _create_package(self, by_body: bytes) -> None:
            js_body = json.loads(by_body.decode("utf-8") or "{}")
            js_idem = self._require_key("POST", "/v1/packages", js_body)
            if js_idem is None:
                return
            _, str_key, str_fingerprint = js_idem
            str_package_id = _hex32()
            js_package = {"package_id": str_package_id, "latest_version": 0, "next_version": 1, "versions": {}}
            with state.mtx:
                state.packages[str_package_id] = js_package
            js_out = {"package_id": str_package_id, "latest_version": 0, "created_at": _now_iso()}
            self._remember(str_key, str_fingerprint, 201, js_out)
            self._send_json(201, js_out)

        def _create_version(self, str_package_id: str, by_body: bytes) -> None:
            js_body = json.loads(by_body.decode("utf-8") or "{}")
            js_idem = self._require_key("POST", f"/v1/packages/{str_package_id}/versions", js_body)
            if js_idem is None:
                return
            _, str_key, str_fingerprint = js_idem
            with state.mtx:
                js_package = state.packages.get(str_package_id)
                if js_package is None:
                    return self._send_error(404, "not_found", "包不存在")
                n_expected = int(js_body.get("expected_parent_version", 0))
                if n_expected != js_package["latest_version"]:
                    return self._send_error(409, "version_conflict", "父版本不一致")
                n_version = js_package["next_version"]
                js_package["next_version"] = n_version + 1
                js_package["versions"][n_version] = {
                    "version": n_version,
                    "state": "DRAFT",
                    "expected_parent_version": n_expected,
                    "note": js_body.get("note") or "",
                    "source": js_body.get("source"),
                    "manifest": None,
                    "manifest_digest": None,
                    "created_at": _now_iso(),
                    "published_at": None,
                    "deleted_at": None,
                }
            js_out = {
                "package_id": str_package_id,
                "version": n_version,
                "state": "DRAFT",
                "expected_parent_version": n_expected,
            }
            self._remember(str_key, str_fingerprint, 201, js_out)
            self._send_json(201, js_out)

        def _put_manifest(self, str_package_id: str, n_version: int, by_body: bytes) -> None:
            js_manifest = json.loads(by_body.decode("utf-8"))
            with state.mtx:
                js_version = state.packages.get(str_package_id, {}).get("versions", {}).get(n_version)
                if js_version is None:
                    return self._send_error(404, "not_found", "版本不存在")
                if js_version["state"] != "DRAFT":
                    return self._send_error(409, "invalid_state", "非草稿不可修改")
                js_version["manifest"] = js_manifest
                js_version["manifest_digest"] = hashlib.sha256(_canonical(js_manifest).encode("utf-8")).hexdigest()
                str_digest = js_version["manifest_digest"]
            self._send_json(
                200,
                {
                    "package_id": str_package_id,
                    "version": n_version,
                    "state": "DRAFT",
                    "manifest_digest": str_digest,
                    "entry_count": len(js_manifest.get("entries") or []),
                },
            )

        def _publish(self, str_package_id: str, n_version: int, by_body: bytes) -> None:
            js_body = json.loads(by_body.decode("utf-8") or "{}")
            js_idem = self._require_key("POST", f"/v1/packages/{str_package_id}/versions/{n_version}/publish", js_body)
            if js_idem is None:
                return
            _, str_key, str_fingerprint = js_idem
            with state.mtx:
                js_package = state.packages.get(str_package_id)
                if js_package is None:
                    return self._send_error(404, "not_found", "包不存在")
                js_version = js_package["versions"].get(n_version)
                if js_version is None:
                    return self._send_error(404, "not_found", "版本不存在")
                if js_version["state"] != "DRAFT":
                    return self._send_error(409, "invalid_state", "非草稿不可发布")
                if js_version["manifest"] is None:
                    return self._send_error(409, "invalid_state", "缺少清单")
                if js_body.get("manifest_digest") != js_version["manifest_digest"]:
                    return self._send_error(409, "version_conflict", "manifest_digest 不一致")
                if js_version["expected_parent_version"] != js_package["latest_version"]:
                    return self._send_error(409, "version_conflict", "发布头已变化")
                v_entries = js_version["manifest"].get("entries") or []
                if not any(js_entry.get("role") == "raw" for js_entry in v_entries):
                    return self._send_error(422, "invalid_manifest", "至少需要一个 raw 条目")
                for js_entry in v_entries:
                    if js_entry.get("blob_id") not in state.blobs:
                        return self._send_error(422, "invalid_manifest", "引用了未就绪 Blob")
                js_version["state"] = "PUBLISHED"
                js_version["published_at"] = _now_iso()
                js_package["latest_version"] = n_version
            js_out = {
                "package_id": str_package_id,
                "version": n_version,
                "state": "PUBLISHED",
                "latest_version": n_version,
                "published_at": js_version["published_at"],
            }
            self._remember(str_key, str_fingerprint, 200, js_out)
            self._send_json(200, js_out)

        def _create_task(self, by_body: bytes) -> None:
            js_body = json.loads(by_body.decode("utf-8") or "{}")
            js_idem = self._require_key("POST", "/v1/conversions", js_body)
            if js_idem is None:
                return
            _, str_key, str_fingerprint = js_idem
            str_task = _hex32()
            js_task = {
                "task_id": str_task,
                "source_package_id": js_body.get("source_package_id"),
                "source_version": int(js_body.get("source_version") or 0),
                "converter": js_body.get("converter"),
                "converter_version": None,
                "parameters": js_body.get("parameters") or {},
                "state": "QUEUED",
                "progress": 0,
                "attempts": 0,
                "worker_id": "",
                "cancel_requested": False,
                "result_package_id": None,
                "result_version": None,
                "error": None,
                "created_at": _now_iso(),
                "started_at": None,
                "completed_at": None,
            }
            with state.mtx:
                state.conversions[str_task] = js_task
                state.task_queue.append(str_task)
            js_out = json.loads(json.dumps(js_task))
            self._remember(str_key, str_fingerprint, 201, js_out)
            self._send_json(201, js_out)

        def _task_out(self, js_task: dict) -> dict:
            return json.loads(json.dumps(js_task))

        def _claim_task(self, by_body: bytes) -> None:
            js_body = json.loads(by_body.decode("utf-8") or "{}")
            str_worker = str(js_body.get("worker_id") or _hex32())
            with state.mtx:
                str_task = next((t for t in state.task_queue
                                 if state.conversions[t]["state"] == "QUEUED"), None)
                if str_task is None:
                    self.send_response(204)
                    self.end_headers()
                    return
                js_task = state.conversions[str_task]
                js_task["state"] = "RUNNING"
                js_task["worker_id"] = str_worker
                js_task["attempts"] += 1
                js_task["started_at"] = _now_iso()
                # 与真实服务端一致：租约到期时间与 server_now_ms **同源**下发，
                # Worker 只做差值（不得用本机墙钟减服务端绝对时间）。
                n_now_ms = int(time.time() * 1000)
                js_task["server_now_ms"] = n_now_ms
                js_task["lease_expires_ms"] = n_now_ms + 600 * 1000
            self._send_json(200, self._task_out(js_task))

        def _get_task(self, str_task: str) -> None:
            with state.mtx:
                js_task = state.conversions.get(str_task)
                if js_task is None:
                    return self._send_error(404, "not_found", "任务不存在")
                js_out = self._task_out(js_task)
            self._send_json(200, js_out)

        def _task_action(self, str_task: str, str_action: str, by_body: bytes) -> None:
            js_body = json.loads(by_body.decode("utf-8") or "{}")
            str_worker = str(js_body.get("worker_id") or "")
            with state.mtx:
                js_task = state.conversions.get(str_task)
                if js_task is None:
                    return self._send_error(404, "not_found", "任务不存在")
                if js_task["state"] != "RUNNING" or js_task["worker_id"] != str_worker:
                    return self._send_error(409, "invalid_state", "任务不在运行状态或由其他 Worker 持有")
                if str_action == "heartbeat":
                    js_task["progress"] = int(js_body.get("progress") or 0)
                    n_now_ms = int(time.time() * 1000)
                    js_task["server_now_ms"] = n_now_ms
                    js_task["lease_expires_ms"] = n_now_ms + 600 * 1000
                elif str_action == "complete":
                    js_task["state"] = "SUCCEEDED"
                    js_task["progress"] = 100
                    js_task["result_package_id"] = js_body.get("result_package_id")
                    js_task["result_version"] = int(js_body.get("result_version") or 0)
                    js_task["converter_version"] = js_body.get("converter_version")
                    js_task["completed_at"] = _now_iso()
                elif str_action == "fail":
                    js_task["state"] = "CANCELED" if js_task["cancel_requested"] else "FAILED"
                    js_task["error"] = js_body.get("error")
                    js_task["completed_at"] = _now_iso()
                js_out = self._task_out(js_task)
            self._send_json(200, js_out)

        def _get_version(self, str_package_id: str, n_version: int) -> None:
            with state.mtx:
                js_package = state.packages.get(str_package_id)
                if js_package is None:
                    return self._send_error(404, "not_found", "包不存在")
                js_version = js_package["versions"].get(n_version)
                if js_version is None:
                    return self._send_error(404, "not_found", "版本不存在")
                if js_version["deleted_at"]:
                    return self._send_error(410, "version_deleted", "版本已删除")
                js_out = json.loads(json.dumps(js_version))
                js_out["package_id"] = str_package_id
                js_out["latest_version"] = js_package["latest_version"]
                if js_out["manifest"]:
                    for js_entry in js_out["manifest"].get("entries") or []:
                        by_data = state.blobs.get(js_entry["blob_id"])
                        if by_data is not None:
                            js_entry["size"] = len(by_data)
                            js_entry["sha256"] = hashlib.sha256(by_data).hexdigest()
            self._send_json(200, js_out)

        def _delete_version(self, str_package_id: str, n_version: int) -> None:
            with state.mtx:
                js_package = state.packages.get(str_package_id)
                if js_package is None:
                    return self._send_error(404, "not_found", "包不存在")
                js_version = js_package["versions"].get(n_version)
                if js_version is None:
                    return self._send_error(404, "not_found", "版本不存在")
                js_version["deleted_at"] = _now_iso()
            self.send_response(204)
            self.send_header("X-Request-ID", _hex32())
            self.send_header("Content-Length", "0")
            self.end_headers()

        def _login(self, by_body: bytes) -> None:
            js_body = json.loads(by_body.decode("utf-8") or "{}")
            str_password = str(js_body.get("password") or "")
            if not str_password:
                return self._send_error(401, "invalid_credentials", "用户名或密码错误")
            str_session = "sess-" + _hex32()
            with state.mtx:
                state.sessions.add(str_session)
                state.n_logins += 1
            self._send_json(200, {
                "session_token": str_session,
                "current_project_id": str(state.current_project),
                "expires_at": "2026-12-31T00:00:00Z",
            })

        def _select_project(self, by_body: bytes) -> None:
            js_body = json.loads(by_body.decode("utf-8") or "{}")
            str_project = str(js_body.get("project_id") or "")
            if not str_project:
                return self._send_error(400, "invalid_request", "缺少 project_id")
            with state.mtx:
                state.current_project = str_project
            self._send_json(200, {"current_project_id": str_project})

        def _logout(self) -> None:
            str_auth = self.headers.get("Authorization") or ""
            str_token = str_auth.split(" ", 1)[1] if str_auth.startswith("Bearer ") else ""
            with state.mtx:
                b_known = str_token in state.sessions
                state.sessions.discard(str_token)
            if not b_known:
                return self._send_error(401, "unauthorized", "会话无效或已登出")
            self.send_response(204)
            self.send_header("X-Request-ID", _hex32())
            self.send_header("Content-Length", "0")
            self.end_headers()

        def _list_packages(self, map_query: dict) -> None:
            str_device = (map_query.get("device") or [None])[0]
            str_task = (map_query.get("task") or [None])[0]
            str_from = (map_query.get("from") or [None])[0]
            str_to = (map_query.get("to") or [None])[0]
            n_limit = int((map_query.get("limit") or ["50"])[0])
            str_cursor = (map_query.get("cursor") or [None])[0]
            map_tags = {
                str_key[len("tags.") :]: str_value[0]
                for str_key, str_value in map_query.items()
                if str_key.startswith("tags.")
            }
            v_items = []
            with state.mtx:
                for str_package_id in sorted(state.packages):
                    if str_cursor and str_package_id <= str_cursor:
                        continue
                    js_package = state.packages[str_package_id]
                    js_best = None
                    for n_version in sorted(js_package["versions"], reverse=True):
                        js_version = js_package["versions"][n_version]
                        if js_version["state"] != "PUBLISHED" or js_version["deleted_at"]:
                            continue
                        js_metadata = (js_version["manifest"] or {}).get("metadata") or {}
                        if str_device is not None and js_metadata.get("device") != str_device:
                            continue
                        if str_task is not None and js_metadata.get("task") != str_task:
                            continue
                        str_captured = js_metadata.get("captured_at")
                        if (str_from or str_to) and not str_captured:
                            continue
                        if str_from and str_captured < str_from:
                            continue
                        if str_to and str_captured >= str_to:
                            continue
                        map_version_tags = js_metadata.get("tags") or {}
                        if any(map_version_tags.get(str_key) != str_value for str_key, str_value in map_tags.items()):
                            continue
                        js_best = (n_version, js_metadata, js_version)
                        break
                    if js_best is None:
                        continue
                    n_version, js_metadata, js_version = js_best
                    v_items.append(
                        {
                            "package_id": str_package_id,
                            "version": n_version,
                            "latest_version": js_package["latest_version"],
                            "device": js_metadata.get("device"),
                            "task": js_metadata.get("task"),
                            "captured_at": js_metadata.get("captured_at"),
                            "tags": js_metadata.get("tags") or {},
                            "published_at": js_version["published_at"],
                        }
                    )
            opt_next = None
            if len(v_items) > n_limit:
                opt_next = v_items[n_limit - 1]["package_id"]
                v_items = v_items[:n_limit]
            self._send_json(200, {"items": v_items, "next_cursor": opt_next})

    return _Handler


def _parse_range(str_header: str, n_size: int) -> Optional[tuple[int, int]]:
    """解析单区间 Range，返回闭区间 (start, end)；不可满足返回 None。"""

    if not str_header.startswith("bytes="):
        return None
    str_spec = str_header[len("bytes=") :].strip()
    if "," in str_spec:
        return None
    m = re.match(r"^(\d*)-(\d*)$", str_spec)
    if not m:
        return None
    str_start, str_end = m.group(1), m.group(2)
    if str_start == "" and str_end == "":
        return None
    if str_start == "":
        n_suffix = int(str_end)
        if n_suffix == 0 or n_size == 0:
            return None
        n_start = max(0, n_size - n_suffix)
        return (n_start, n_size - 1)
    n_start = int(str_start)
    if n_start >= n_size:
        return None
    n_end = n_size - 1 if str_end == "" else min(int(str_end), n_size - 1)
    if n_end < n_start:
        return None
    return (n_start, n_end)