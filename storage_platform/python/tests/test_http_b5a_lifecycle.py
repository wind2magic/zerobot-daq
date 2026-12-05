"""批次 5 §6.1（HTTP 生命周期与资源边界）回归。

覆盖整批开发设计 §11 的条目：

- **B5-6.1-02 流水线与 BodyStream 余量**：一包两请求、正文拼下一条头必须都在同一
  keep-alive 连接上得到响应（旧实现每轮 `strHeadBuffer.clear()` 丢弃余量）。
- **B5-6.1-05 头值 CTL**：头值内裸 CR/LF/NUL/DEL 一律 400 `invalid_request` 并关闭
  连接；HTAB/可见字节/obs-text 通过。
- **B5-6.1-10 Date IMF-fixdate**：响应 `Date` 为 `Wed, 14 Oct 2026 00:00:00 GMT` 形状，
  不是 RFC3339。
- **B5-6.1-01 响应总预算**：慢速读取仍超过 `RESPONSE_TIMEOUT_SECONDS` 时连接被关闭，
  下载许可随之释放（后续下载成功）。
- **B5-6.1-04 溢写残留清理**：启动时只清受管目录内严格命名的普通溢写文件，不误删
  其它文件、不跟随符号链接。
- **B5-6.1-06 停止/keep-alive/宽限**：`stop` 后空闲连接被 shutdown；停止后不再处理
  下一条 keep-alive 请求。
- **B5-6.1-08 审计 token 摘要字段**：审计里出现可检索的 `token_fingerprint`，且原
  `token` 键不再被脱敏为空。

需要已编译的 storage-server；缺二进制时整模块跳过（与既有 HTTP 测试同约定）。
"""

from __future__ import annotations

import hashlib
import json
import re
import signal
import socket
import threading
import time
from pathlib import Path

import pytest
import requests

import sp_server
from sp_server import launch_server, terminate

# 模块级 gate：缺二进制时跳过；SP_TEST_SERVER_BIN 配错或 SP_REQUIRE_SERVER_BIN=1
#   时为硬错误（语义见 sp_server.server_bin_or_skip）。
sp_server.server_bin_or_skip()

k_imf_fixdate = re.compile(
    r"^(Mon|Tue|Wed|Thu|Fri|Sat|Sun), \d{2} "
    r"(Jan|Feb|Mar|Apr|May|Jun|Jul|Aug|Sep|Oct|Nov|Dec) \d{4} "
    r"\d{2}:\d{2}:\d{2} GMT$")


def _host_port(str_endpoint: str) -> tuple[str, int]:
    str_host, str_port = (str_endpoint.replace("http://", "")
                          .replace("https://", "").split(":"))
    return str_host, int(str_port)


class RawHttp:
    """原始套接字最小客户端：不做 HEAD 特判，完全按服务端行为判断滞留字节。"""

    def __init__(self, str_host: str, n_port: int, n_timeout: float = 15.0) -> None:
        self.m_sock = socket.create_connection((str_host, n_port), timeout=n_timeout)
        self.m_by_buf = b""

    def close(self) -> None:
        self.m_sock.close()

    def send(self, by_data: bytes) -> None:
        self.m_sock.sendall(by_data)

    def send_request(self, str_head: str, by_body: bytes = b"") -> None:
        self.send(str_head.encode("latin-1") + by_body)

    def _recv_more(self) -> bytes:
        by_chunk = self.m_sock.recv(65536)
        if not by_chunk:
            raise AssertionError("连接被服务端关闭，响应不完整")
        self.m_by_buf += by_chunk
        return by_chunk

    def read_head(self) -> tuple[int, str, dict[str, str]]:
        while b"\r\n\r\n" not in self.m_by_buf:
            self._recv_more()
        by_head, _, by_rest = self.m_by_buf.partition(b"\r\n\r\n")
        self.m_by_buf = by_rest
        v_lines = by_head.split(b"\r\n")
        str_status_line = v_lines[0].decode("latin-1")
        assert str_status_line.startswith("HTTP/1.1 "), (
            f"状态行不是 HTTP 响应：{str_status_line[:120]!r}")
        n_status = int(str_status_line.split(" ")[1])
        map_headers: dict[str, str] = {}
        for by_line in v_lines[1:]:
            str_name, _, str_value = by_line.decode("latin-1").partition(":")
            map_headers[str_name.strip().lower()] = str_value.strip()
        return n_status, str_status_line, map_headers

    def read_body(self, n_length: int) -> bytes:
        while len(self.m_by_buf) < n_length:
            self._recv_more()
        by_body, self.m_by_buf = self.m_by_buf[:n_length], self.m_by_buf[n_length:]
        return by_body

    def read_all_until_close(self, n_timeout: float = 8.0) -> bytes:
        """读到 EOF（或超时）为止，返回已收字节。"""
        self.m_sock.settimeout(n_timeout)
        try:
            while True:
                by_chunk = self.m_sock.recv(65536)
                if not by_chunk:
                    break
                self.m_by_buf += by_chunk
        except (socket.timeout, ConnectionResetError):
            pass
        return self.m_by_buf


def _launch_isolated(path_root: Path, map_extra_env: dict, str_log_tag: str) -> tuple:
    path_root.mkdir(parents=True, exist_ok=True)
    return launch_server(path_root, map_extra_env=map_extra_env, str_log_tag=str_log_tag)


@pytest.fixture(scope="module")
def plain_server(tmp_path_factory):
    """无认证即可访问 /health/live；用于流水线、头 CTL、Date、停止等接入层用例。"""
    path_root = tmp_path_factory.mktemp("b5a-plain")
    path_root.mkdir(parents=True, exist_ok=True)
    proc, str_endpoint = launch_server(
        path_root,
        map_extra_env={"RECEIVE_TIMEOUT_SECONDS": "60", "IDLE_TIMEOUT_SECONDS": "60",
                       "HEADER_TIMEOUT_SECONDS": "30", "SHUTDOWN_GRACE_SECONDS": "2"},
        str_log_tag="sp-b5a-plain")
    try:
        yield {"endpoint": str_endpoint, "proc": proc, "root": path_root}
    finally:
        terminate(proc)


# ---------------------------------------------------------------------------
# B5-6.1-02 流水线：一包两请求
# ---------------------------------------------------------------------------

def test_pipeline_two_requests_in_one_packet(plain_server):
    """一个 TCP 包内发两条完整请求：两条都要在**同一连接**上得到响应。

    判别点：旧实现每轮开头 `strHeadBuffer.clear()`，第二条请求的字节随第一条的
    处理一起被丢弃，连接随后空等——本用例读第二个响应会超时/连接无响应。
    """
    str_host, n_port = _host_port(plain_server["endpoint"])
    raw = RawHttp(str_host, n_port)
    try:
        raw.send_request(
            "GET /health/live HTTP/1.1\r\nHost: t\r\n\r\n"
            "GET /health/live HTTP/1.1\r\nHost: t\r\n\r\n")
        for n_expected in (1, 2):
            n_status, str_line, map_heads = raw.read_head()
            assert n_status == 200, f"第 {n_expected} 个响应异常：{str_line}"
            assert map_heads.get("connection", "").lower() == "keep-alive", (
                "两条流水线请求之间应保持连接（Connection: keep-alive）")
            js_body = json.loads(raw.read_body(int(map_heads["content-length"])))
            assert js_body.get("status") == "ok"
    finally:
        raw.close()


def test_pipeline_body_then_next_head_in_one_packet(plain_server):
    """第一个请求的正文与第二个请求的头部同在一个包：正文按 Content-Length 消费，
    超出部分（第二条请求）必须转回缓冲、不能丢。

    判别点：BodyStream 只吃 Content-Length 内的字节，余量若靠析构吞掉，第二条请求
    就永远得不到响应。用 `/v1/auth/login`（缓冲正文、无鉴权）承载正文。
    """
    str_host, n_port = _host_port(plain_server["endpoint"])
    raw = RawHttp(str_host, n_port)
    try:
        by_body = b'{"username":"x","password":"y","client":"program"}'
        str_head = (f"POST /v1/auth/login HTTP/1.1\r\nHost: t\r\n"
                    f"Content-Type: application/json\r\n"
                    f"Content-Length: {len(by_body)}\r\n\r\n")
        # 头部、正文、下一条请求头依次拼在同一段里一次发出。
        raw.send(str_head.encode("latin-1") + by_body +
                 b"GET /health/live HTTP/1.1\r\nHost: t\r\n\r\n")
        n_first, str_line, map_first = raw.read_head()
        assert n_first in (400, 401), f"登录无效请求的响应异常：{str_line}"
        raw.read_body(int(map_first["content-length"]))
        n_second, str_line2, map_second = raw.read_head()
        assert n_second == 200, (
            f"正文之后拼的下一条请求未被处理（余量被丢弃）：{str_line2}")
        assert json.loads(raw.read_body(int(map_second["content-length"])))["status"] == "ok"
    finally:
        raw.close()


def test_pipeline_streamed_part_then_next_request(tmp_path):
    """流式（分片上传）路由读完整段正文后，后续请求仍被处理，验证同一所有权规则。"""
    path_root = tmp_path / "root"
    path_root.mkdir(parents=True, exist_ok=True)
    str_project = sp_server.create_project("b5a-pipe", path_root)
    str_token = sp_server.issue_token(str_project, path_root, b_write=True)
    proc, str_endpoint = launch_server(
        path_root, map_extra_env={"RECEIVE_TIMEOUT_SECONDS": "60"}, str_log_tag="sp-b5a-pipe")
    try:
        str_host, n_port = _host_port(str_endpoint)
        raw = RawHttp(str_host, n_port)
        try:
            by_part = b"hello-pipeline"
            str_head = (f"PUT /v1/uploads/{'0'*32}/parts/0 HTTP/1.1\r\nHost: t\r\n"
                        f"Authorization: Bearer {str_token}\r\n"
                        f"X-Content-SHA256: {hashlib.sha256(by_part).hexdigest()}\r\n"
                        f"Content-Length: {len(by_part)}\r\n\r\n")
            raw.send(str_head.encode("latin-1") + by_part +
                     b"GET /health/live HTTP/1.1\r\nHost: t\r\n\r\n")
            n_first, _str_line, map_first = raw.read_head()
            assert n_first in (200, 404), f"分片响应急异常：{n_first}"
            raw.read_body(int(map_first.get("content-length", "0")))
            n_second, str_line2, map_second = raw.read_head()
            assert n_second == 200, f"流式正文后的下一条请求未被处理：{str_line2}"
            assert json.loads(raw.read_body(int(map_second["content-length"])))["status"] == "ok"
        finally:
            raw.close()
    finally:
        terminate(proc)


# ---------------------------------------------------------------------------
# B5-6.1-05 头值 CTL
# ---------------------------------------------------------------------------

@pytest.mark.parametrize("by_value, str_what", [
    (b"a\rb", "裸 CR"),
    (b"a\nb", "裸 LF"),
    (b"a\x00b", "NUL"),
    (b"a\x7fb", "DEL"),
    (b"a\x01b", "CTL"),
])
def test_header_value_ctl_is_rejected(plain_server, by_value, str_what):
    """头值内的禁止控制字节 → 400 invalid_request 且关闭连接。"""
    str_host, n_port = _host_port(plain_server["endpoint"])
    raw = RawHttp(str_host, n_port)
    try:
        raw.send(b"GET /health/live HTTP/1.1\r\nX-Test: " + by_value + b"\r\n\r\n")
        n_status, _str_line, map_heads = raw.read_head()
        assert n_status == 400, f"{str_what} 未被拒绝：{n_status}"
        assert map_heads.get("connection", "").lower() == "close"
        raw.read_all_until_close()  # 连接应已关闭（读到 EOF 即返回）。
    finally:
        raw.close()


def test_header_value_htab_and_visible_pass(plain_server):
    """HTAB、空格、可打印字符、obs-text（UTF-8）必须通过。"""
    str_host, n_port = _host_port(plain_server["endpoint"])
    raw = RawHttp(str_host, n_port)
    try:
        raw.send(b"GET /health/live HTTP/1.1\r\nX-Ok: a\tb caf\xc3\xa9\r\n\r\n")
        n_status, _str_line, map_heads = raw.read_head()
        assert n_status == 200
        raw.read_body(int(map_heads["content-length"]))
    finally:
        raw.close()


# ---------------------------------------------------------------------------
# B5-6.1-10 Date IMF-fixdate
# ---------------------------------------------------------------------------

def test_date_header_is_imf_fixdate(plain_server):
    """`Date` 头形态为 IMF-fixdate（不是 RFC3339）。"""
    res = requests.get(f"{plain_server['endpoint']}/health/live", timeout=5)
    assert res.status_code == 200
    str_date = res.headers.get("Date", "")
    assert k_imf_fixdate.match(str_date), f"Date 不是 IMF-fixdate：{str_date!r}"
    # IMF-fixdate 的日期与时间之间是空格；RFC3339 用 "T" 分隔（如 2026-10-15T00:30:47Z）。
    # 只认 "数字T数字" 这个分隔形态——周名缩写（Thu/Tue/Sat）与 "GMT" 里都含字母 T，
    # 对整串判 "T" 会误报（该断言曾因此在周三通过、周四失败）。
    assert not re.search(r"\dT\d", str_date), f"Date 含 RFC3339 的 T 分隔符：{str_date!r}"


# ---------------------------------------------------------------------------
# B5-6.1-01 响应总预算
# ---------------------------------------------------------------------------

def _upload_blob(str_endpoint: str, str_token: str, by_data: bytes, str_key: str) -> str:
    res = requests.post(f"{str_endpoint}/v1/uploads",
                        headers={"Authorization": f"Bearer {str_token}",
                                 "Idempotency-Key": str_key},
                        json={"size": len(by_data), "sha256": hashlib.sha256(by_data).hexdigest()},
                        timeout=30)
    assert res.status_code == 201, res.text
    str_upload = res.json()["upload_id"]
    res = requests.put(f"{str_endpoint}/v1/uploads/{str_upload}/parts/0",
                       headers={"Authorization": f"Bearer {str_token}",
                                "X-Content-SHA256": hashlib.sha256(by_data).hexdigest()},
                       data=by_data, timeout=120)
    assert res.status_code == 200, res.text
    res = requests.post(f"{str_endpoint}/v1/uploads/{str_upload}/complete",
                        headers={"Authorization": f"Bearer {str_token}"}, json={}, timeout=120)
    assert res.status_code == 200, res.text
    return res.json()["blob_id"]


def test_slow_reader_hits_response_deadline_and_releases_permit(tmp_path):
    """持续小步读取仍超过 RESPONSE_TIMEOUT_SECONDS：服务端按绝对截止停止发送并释放
    下载许可。

    判别点：`RESPONSE_TIMEOUT_SECONDS=2`、`DOWNLOAD_CONCURRENCY=1`。慢读客户端永不
    读完 32 MiB 正文，且每字节间隔很短（不触发空闲/接收超时）。旧实现 `SO_SNDTIMEO`
    随每次部分进展重新计时——只要客户端持续读取就有"进展"，连接线程长期被占、下载
    许可不释放，第二个下载只能拿到 429 `concurrency_limit`。修复后服务端在 2 秒绝对
    截止切断发送并归还许可，第二个下载在观察窗口内成功。服务端日志的
    `send_deadline_or_io` 事件是截止确实生效的直接痕迹。
    """
    path_root = tmp_path / "root"
    path_log = tmp_path / "server.log"
    path_root.mkdir(parents=True, exist_ok=True)
    str_project = sp_server.create_project("b5a-deadline", path_root)
    str_token = sp_server.issue_token(str_project, path_root, b_write=True)
    proc, str_endpoint = launch_server(
        path_root,
        map_extra_env={"RESPONSE_TIMEOUT_SECONDS": "2", "IDLE_TIMEOUT_SECONDS": "60",
                       "DOWNLOAD_CONCURRENCY": "1", "LOG_PATH": str(path_log)},
        str_log_tag="sp-b5a-deadline")
    try:
        by_data = bytes(32 * 1024 * 1024)  # 32 MiB 全零，远超任何 socket 缓冲
        str_blob = _upload_blob(str_endpoint, str_token, by_data, "b5a-deadline-up")

        str_host, n_port = _host_port(str_endpoint)
        raw = RawHttp(str_host, n_port, n_timeout=10.0)
        raw.send_request(f"GET /v1/blobs/{str_blob} HTTP/1.1\r\nHost: t\r\n"
                         f"Authorization: Bearer {str_token}\r\n\r\n")
        n_status, _str_line, map_heads = raw.read_head()
        assert n_status == 200, f"下载未开始：{n_status}"
        assert int(map_heads["content-length"]) == len(by_data)

        # 慢速读取线程：每次 1 字节、短间隔，持续占用唯一下载许可。
        b_stop = [False]
        n_read = [0]

        def fn_slow() -> None:
            raw.m_sock.settimeout(2.0)
            try:
                while not b_stop[0]:
                    by_chunk = raw.m_sock.recv(1)
                    if not by_chunk:
                        break
                    n_read[0] += 1
                    time.sleep(0.002)
            except (socket.timeout, ConnectionResetError, OSError):
                pass

        thread_slow = threading.Thread(target=fn_slow, daemon=True)
        thread_slow.start()

        # 第二个下载必须在绝对截止（2s）后不久成功（许可已释放）。旧实现下会一直 429。
        tp_start = time.monotonic()
        b_ok = False
        n_last = None
        while time.monotonic() - tp_start < 12.0:
            res = requests.get(f"{str_endpoint}/v1/blobs/{str_blob}",
                               headers={"Authorization": f"Bearer {str_token}"}, timeout=5)
            n_last = res.status_code
            if res.status_code == 200:
                b_ok = True
                break
            time.sleep(0.4)
        b_stop[0] = True
        thread_slow.join(timeout=3)
        raw.close()

        assert b_ok, (
            f"慢读期间下载许可在 12s 内未释放（最后状态 {n_last}）；旧实现 SO_SNDTIMEO "
            f"随进展续期会使连接长期占用")
        # 截止生效的直接痕迹：服务端记录发送阶段失败（不发第二个 JSON 错误）。
        str_log = path_log.read_text(encoding="utf-8", errors="replace")
        assert "send_deadline_or_io" in str_log, (
            f"服务端未记录发送截止事件：{path_log}")
    finally:
        terminate(proc)


# ---------------------------------------------------------------------------
# B5-6.1-04 溢写残留清理
# ---------------------------------------------------------------------------

def test_startup_cleans_only_managed_spill_orphans(tmp_path):
    """启动清理只删受管目录内严格命名的普通溢写文件；其它文件与符号链接保留。"""
    path_root = tmp_path / "root"
    path_http = path_root / "http"
    path_http.mkdir(parents=True, exist_ok=True)
    # 严格命名的残留（模拟 SIGKILL 后的孤儿）。
    path_orphan = path_http / ("body-" + "a" * 32 + ".tmp")
    path_orphan.write_bytes(b"orphan")
    # 名称相近但不匹配（大写/长度/后缀）。
    path_keep_upper = path_http / ("body-" + "A" * 32 + ".tmp")
    path_keep_upper.write_bytes(b"keep-upper")
    path_keep_other = path_http / "notes.txt"
    path_keep_other.write_bytes(b"keep-other")
    path_keep_dir = path_http / ("body-" + "b" * 32 + ".tmp")
    path_keep_dir.mkdir()
    # 符号链接（名字匹配但非普通文件）必须保留，不跟随。
    path_link = path_http / ("body-" + "c" * 32 + ".tmp")
    try:
        path_link.symlink_to("/etc/hostname")
    except OSError:
        path_link = None

    proc, _str_endpoint = launch_server(path_root, str_log_tag="sp-b5a-orphan")
    try:
        assert not path_orphan.exists(), "严格命名的溢写孤儿未被清理"
        assert path_keep_upper.exists(), "大写十六进制名不应被清理"
        assert path_keep_other.exists(), "非受管文件不应被清理"
        assert path_keep_dir.is_dir(), "目录不应被当作文件删除"
        if path_link is not None:
            assert path_link.is_symlink(), "符号链接不应被删除"
    finally:
        terminate(proc)


# ---------------------------------------------------------------------------
# B5-6.1-06 停止 / keep-alive / 宽限
# ---------------------------------------------------------------------------

def test_stop_shuts_down_idle_keepalive_connection(tmp_path):
    """stop（SIGTERM）后空闲 keep-alive 连接立即被 shutdown。"""
    proc, str_endpoint = _launch_isolated(
        tmp_path / "stop-idle", {"SHUTDOWN_GRACE_SECONDS": "2",
                                 "IDLE_TIMEOUT_SECONDS": "60"}, str_log_tag="sp-b5a-stop-idle")
    try:
        str_host, n_port = _host_port(str_endpoint)
        raw = RawHttp(str_host, n_port)
        raw.send_request("GET /health/live HTTP/1.1\r\nHost: t\r\n\r\n")
        n_status, _str_line, map_heads = raw.read_head()
        assert n_status == 200
        raw.read_body(int(map_heads["content-length"]))
        # 空闲 keep-alive：不发下一个请求，连接到此刻仍打开。
        proc.send_signal(signal.SIGTERM)
        raw.m_sock.settimeout(8.0)
        b_eof = False
        try:
            # 严格区分 EOF 与超时：旧实现只置停止标记、不 shutdown 空闲连接，客户端
            # 只会读到 socket.timeout（连接仍开着）；修复后 shutdown 立即返回 EOF。
            b_eof = raw.m_sock.recv(64) == b""
        except ConnectionResetError:
            b_eof = True
        except socket.timeout:
            b_eof = False
        assert b_eof, "停止后空闲 keep-alive 连接未被 shutdown（客户端读到超时而非 EOF）"
        raw.close()
    finally:
        terminate(proc)


def test_stop_rejects_next_keepalive_request(tmp_path):
    """停止标记生效后，同一连接上的下一条请求不再被处理（响应带 close / 连接关闭）。"""
    proc, str_endpoint = _launch_isolated(
        tmp_path / "stop-next", {"SHUTDOWN_GRACE_SECONDS": "0",
                                 "IDLE_TIMEOUT_SECONDS": "60"}, str_log_tag="sp-b5a-stop-next")
    try:
        str_host, n_port = _host_port(str_endpoint)
        raw = RawHttp(str_host, n_port)
        raw.send_request("GET /health/live HTTP/1.1\r\nHost: t\r\n\r\n")
        n_status, _str_line, map_heads = raw.read_head()
        assert n_status == 200
        raw.read_body(int(map_heads["content-length"]))
        proc.send_signal(signal.SIGTERM)
        time.sleep(0.5)
        # 尝试在同一连接发下一条请求：不得得到成功响应（连接已被关闭）。
        try:
            raw.send_request("GET /health/live HTTP/1.1\r\nHost: t\r\n\r\n")
        except OSError:
            pass
        by_tail = raw.read_all_until_close(4.0)
        # 判别：不得再出现新的 200 响应。
        n_ok = by_tail.count(b"HTTP/1.1 200")
        assert n_ok == 0, f"停止后仍处理了 keep-alive 请求：{by_tail[:200]!r}"
        raw.close()
    finally:
        terminate(proc)


def test_repeated_stop_is_idempotent(tmp_path):
    """连续两次 SIGTERM 不崩溃：进程正常退出。"""
    proc, str_endpoint = _launch_isolated(
        tmp_path / "stop-twice", {"SHUTDOWN_GRACE_SECONDS": "1"}, str_log_tag="sp-b5a-stop-twice")
    try:
        assert requests.get(f"{str_endpoint}/health/live", timeout=5).status_code == 200
        proc.send_signal(signal.SIGTERM)
        time.sleep(0.3)
        proc.send_signal(signal.SIGTERM)
        try:
            proc.wait(timeout=15)
        except Exception:
            pass
        assert proc.poll() is not None, "重复停止后进程未退出"
    finally:
        terminate(proc)


# ---------------------------------------------------------------------------
# B5-6.1-08 审计 token 摘要字段
# ---------------------------------------------------------------------------
def test_audit_uses_searchable_token_fingerprint(tmp_path):
    """审计里 `token_fingerprint` 可检索，不再是会被脱敏的 `token` 键。"""
    path_root = tmp_path / "root"
    path_audit = tmp_path / "audit.log"
    path_root.mkdir(parents=True, exist_ok=True)
    str_project = sp_server.create_project("b5a-audit", path_root)
    str_token = sp_server.issue_token(str_project, path_root, b_write=True)
    proc, str_endpoint = launch_server(
        path_root,
        map_extra_env={"AUTH_LEGACY_TOKEN_MODE": "shadow", "AUDIT_LOG_PATH": str(path_audit)},
        str_log_tag="sp-b5a-audit")
    try:
        # 一次认证成功的业务请求（项目上下文 + 旧 Token 认证）→ finish() 写审计。
        res = requests.post(f"{str_endpoint}/v1/packages",
                            headers={"Authorization": f"Bearer {str_token}",
                                     "Idempotency-Key": "b5a-audit-pkg"},
                            json={}, timeout=15)
        assert res.status_code in (201, 409), res.text
        v_lines = [json.loads(x) for x in path_audit.read_text(encoding="utf-8").splitlines()
                   if x.strip().startswith("{")]
        v_with_fp = [row for row in v_lines if "token_fingerprint" in row]
        assert v_with_fp, f"审计未见 token_fingerprint 字段：{path_audit}"
        # 指纹是短摘要（8 位十六进制），不是明文令牌。
        str_fp = str(v_with_fp[-1]["token_fingerprint"])
        assert str_fp and str_fp != "[redacted]"
        assert str_token not in str_fp
        # 不得再以 `token` 键写摘要（该键会被脱敏为空）。
        for row in v_lines:
            assert not (row.get("token") == "[redacted]"), "审计仍有被脱敏的 token 键"
    finally:
        terminate(proc)


# ---------------------------------------------------------------------------
# B5-6.1-09 TLS 错误队列与禁重协商（冒烟）
# ---------------------------------------------------------------------------

def _make_self_signed(tmp_path: Path) -> tuple[Path, Path]:
    import subprocess
    path_cert = tmp_path / "cert.pem"
    path_key = tmp_path / "key.pem"
    subprocess.run(
        ["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes",
         "-keyout", str(path_key), "-out", str(path_cert), "-days", "2",
         "-subj", "/CN=127.0.0.1"],
        check=True, capture_output=True)
    return path_cert, path_key


def test_tls_multiple_requests_and_error_queue_clear(tmp_path):
    """TLS 上同一连接连续多次读写都成功（错误队列清空后不会把正常调用误判为失败），
    互操作握手通过。

    判别点：清空错误队列前，线程级错误队列里上一次 SSL 调用的残留会让
    `SSL_get_error` 返回过期结果；本用例在同一 TLS 连接上连续发多条请求（每条都触发
    多次 SSL_read/write），任何一次误判都会表现为请求失败或连接中断。
    """
    import ssl
    import urllib3
    urllib3.disable_warnings(urllib3.exceptions.InsecureRequestWarning)
    path_cert, path_key = _make_self_signed(tmp_path)
    path_root = tmp_path / "tls-root"
    path_root.mkdir(parents=True, exist_ok=True)
    str_project = sp_server.create_project("b5a-tls", path_root)
    str_token = sp_server.issue_token(str_project, path_root, b_write=True)
    proc, str_endpoint = launch_server(
        path_root,
        map_extra_env={"TLS_CERT": str(path_cert), "TLS_KEY": str(path_key),
                       "HANDSHAKE_TIMEOUT_SECONDS": "5"},
        str_log_tag="sp-b5a-tls", b_tls=True)
    try:
        ctx = ssl.create_default_context()
        ctx.check_hostname = False
        ctx.verify_mode = ssl.CERT_NONE
        n_port = int(str_endpoint.rsplit(":", 1)[1])
        # 同一连接上连续多条请求，反复触发 SSL_read/SSL_write。
        for n_round in range(6):
            with socket.create_connection(("127.0.0.1", n_port), timeout=10) as raw:
                with ctx.wrap_socket(raw, server_hostname="127.0.0.1") as tls:
                    for _ in range(4):
                        tls.sendall(b"GET /health/live HTTP/1.1\r\nHost: t\r\n\r\n")
                        buf = b""
                        while b"\r\n\r\n" not in buf:
                            buf += tls.recv(4096)
                        by_head, _, by_rest = buf.partition(b"\r\n\r\n")
                        assert by_head.startswith(b"HTTP/1.1 200"), (
                            f"TLS 第 {n_round} 轮读写异常：{by_head[:80]!r}")
                        n_len = 0
                        for by_line in by_head.split(b"\r\n"):
                            if by_line.lower().startswith(b"content-length"):
                                n_len = int(by_line.split(b":", 1)[1].strip())
                        while len(by_rest) < n_len:
                            by_rest += tls.recv(4096)
        # 错误队列的鲁棒性：先来一个坏握手（非 TLS ClientHello），随后正常 TLS 连接
        # 必须仍成功——证明坏连接不会污染后续连接的 TLS 状态。
        with socket.create_connection(("127.0.0.1", n_port), timeout=10) as bad:
            bad.sendall(b"NOT-A-TLS-HELLO\r\n\r\n")
        res = requests.get(f"{str_endpoint}/health/live", verify=False, timeout=10)
        assert res.status_code == 200, "坏握手之后的正常 TLS 请求失败"
    finally:
        terminate(proc)
