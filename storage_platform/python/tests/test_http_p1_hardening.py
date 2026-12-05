"""批次 2（服务端 P1）回归：HEAD 错误响应正文、慢速连接与单 IP 上限、XFF 多行头。

覆盖 `docs/code-review-remediation-plan.md` §3.11/§3.12/§3.13：

- **3.11**：HEAD 只在引擎成功路径置 `m_bHeadOnly`，404/401/405 与错误 JSON 路径
  仍写出正文；keep-alive 连接上客户端按 HEAD 语义不读正文，JSON 被当作下一个响应
  的状态行（SDK 报 BadStatusLine）。用**原始套接字**读到响应头后检查流里没有滞留
  字节，再在同一连接上发下一个请求并断言其状态行正确（判别性核心）。
- **3.12**：请求头阶段此前只受 RECEIVE_TIMEOUT_SECONDS（默认 900s）约束，慢速
  客户端逐字节续期即可占满固定连接线程池；且没有按来源 IP 的连接上限。用
  HEADER_TIMEOUT_SECONDS（数秒级）验证慢速头被切断、期间正常请求不受影响；用
  MAX_CONNECTIONS_PER_IP 验证超限的新连接被服务端立即关闭。
- **3.13**：`findHeader("x-forwarded-for")` 只取第一行；追加式前置代理（HAProxy
  `option forwardfor`）把真实来源写在后面，只读第一行会采信客户端伪造值。发两个
  XFF 头，通过审计日志 client_ip 与登录限流桶验证服务端取的是**最后一个可信跳**。

需要已编译的 storage-server（分布式引擎，无需数据库）。
未满足时本模块整体跳过（与 test_integration_smoke.py 相同约定）。
"""

from __future__ import annotations

import json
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

k_blob_missing = "0" * 32   # 合法格式但不存在 → 404
k_xff_faked = "198.51.100.77"    # 客户端伪造的第一行（追加式代理会原样保留）
k_xff_real_a = "203.0.113.55"    # 真实客户端（代理追加在最后一行）
k_xff_real_b = "203.0.113.99"    # 第二个真实客户端（验证限流桶按最后一跳分开）


def _host_port(str_endpoint: str) -> tuple[str, int]:
    str_host, str_port = (str_endpoint.replace("http://", "")
                          .replace("https://", "").split(":"))
    return str_host, int(str_port)


def _count_log_event(path_log: Path, str_event: str) -> int:
    return path_log.read_text(encoding="utf-8", errors="replace").count(str_event)


def _launch_isolated(path_root: Path, map_extra_env: dict, str_log_tag: str) -> tuple:
    """先建好存储根再启动：引擎打开实例锁要求目录已存在（launch_server 不代建）。"""
    path_root.mkdir(parents=True, exist_ok=True)
    return launch_server(path_root, map_extra_env=map_extra_env, str_log_tag=str_log_tag)


class RawHttp:
    """原始套接字上的最小 HTTP 客户端。

    刻意**不做** HEAD 语义特判（不像 http.client）：读到响应头后，流里是否还有
    滞留字节完全由服务端行为决定。这正是 3.11 判别点——服务端多发正文时，滞留
    字节会成为下一个响应的前缀。
    """

    def __init__(self, str_host: str, n_port: int, n_timeout: float = 15.0) -> None:
        self.m_sock = socket.create_connection((str_host, n_port), timeout=n_timeout)
        self.m_by_buf = b""

    def close(self) -> None:
        self.m_sock.close()

    def send(self, by_data: bytes) -> None:
        self.m_sock.sendall(by_data)

    def send_request(self, str_head: str, by_body: bytes = b"") -> None:
        self.send(str_head.encode("ascii") + by_body)

    def _recv_more(self) -> bytes:
        by_chunk = self.m_sock.recv(65536)
        if not by_chunk:
            raise AssertionError("连接被服务端关闭，响应不完整")
        self.m_by_buf += by_chunk
        return by_chunk

    def read_head(self) -> tuple[int, str, dict[str, str]]:
        """读到 \\r\\n\\r\\n 为止；返回 (状态码, 状态行, 头字典)。"""
        while b"\r\n\r\n" not in self.m_by_buf:
            self._recv_more()
        by_head, _, by_rest = self.m_by_buf.partition(b"\r\n\r\n")
        self.m_by_buf = by_rest
        v_lines = by_head.split(b"\r\n")
        str_status_line = v_lines[0].decode("latin-1")
        # 旧实现多发正文时，这里解析出的"状态行"会是 JSON 正文片段。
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

    def drain_pending(self, d_pause: float = 0.2) -> bytes:
        """等待片刻后把套接字上已经到达的字节全部收进缓冲；返回缓冲内容。

        用于断言"服务端在响应头之后不再发送任何字节"。暂停是给同一次响应里
        后写的正文留出到达时间（旧实现头/正文分两次 writeAll）。
        """
        time.sleep(d_pause)
        self.m_sock.setblocking(False)
        try:
            while True:
                try:
                    by_chunk = self.m_sock.recv(65536)
                except BlockingIOError:
                    break
                if not by_chunk:
                    break
                self.m_by_buf += by_chunk
        finally:
            self.m_sock.setblocking(True)
        return self.m_by_buf


@pytest.fixture(scope="module")
def head_server(tmp_path_factory):
    """3.11 用：带项目令牌的一般服务端（HEAD /v1/blobs 需要认证）。"""
    path_root = tmp_path_factory.mktemp("head-p1")
    str_project = sp_server.create_project("head-p1", path_root)
    str_token = sp_server.issue_token(str_project, path_root)
    proc, str_endpoint = launch_server(path_root, str_log_tag="sp-head-p1")
    try:
        yield {"endpoint": str_endpoint, "token": str_token}
    finally:
        terminate(proc)


# ---------------------------------------------------------------------------
# 3.11 HEAD 错误响应带了正文
# ---------------------------------------------------------------------------

def _assert_head_error_has_no_body(head_server, str_path: str, map_headers: dict,
                                   n_expected: int) -> int:
    """发 HEAD 错误请求：断言无滞留正文、Content-Length 存在，且同连接下一请求状态行正确。

    返回该响应声明的 Content-Length。
    """
    str_host, n_port = _host_port(head_server["endpoint"])
    raw = RawHttp(str_host, n_port)
    try:
        str_head = f"HEAD {str_path} HTTP/1.1\r\nHost: test\r\n"
        for str_name, str_value in map_headers.items():
            str_head += f"{str_name}: {str_value}\r\n"
        str_head += "\r\n"
        raw.send_request(str_head)
        n_status, str_status_line, map_heads = raw.read_head()
        assert n_status == n_expected, f"{str_path} 期望 {n_expected}，实际 {str_status_line}"
        assert "content-length" in map_heads, "HEAD 也必须给出 Content-Length"
        n_length = int(map_heads["content-length"])
        assert n_length > 0, "错误响应应当声明非空正文长度（HEAD 给出真实长度）"

        # 判别性核心 1：响应头之后流里不得有任何滞留字节（旧实现是错误 JSON 正文）。
        assert raw.drain_pending() == b"", (
            f"HEAD {str_path} 的响应带了正文（应只发头部）：{raw.m_by_buf[:120]!r}")

        # 判别性核心 2：同一 keep-alive 连接上的下一个请求，状态行必须正确。
        # 旧实现里滞留的 JSON 会被读成"下一个响应"，这里会解析失败。
        raw.send_request("GET /health/live HTTP/1.1\r\nHost: test\r\n\r\n")
        n_status_next, str_status_next, map_heads_next = raw.read_head()
        assert n_status_next == 200, (
            f"HEAD 之后同一连接的下一个响应错位：{str_status_next!r}")
        n_len_next = int(map_heads_next["content-length"])
        js_next = json.loads(raw.read_body(n_len_next))
        assert js_next.get("status") == "ok"
        return n_length
    finally:
        raw.close()


def _body_length_of(head_server, str_method: str, str_path: str, map_headers: dict) -> tuple[int, bytes]:
    """在新连接上发一个请求，返回 (状态码, 真实正文)。"""
    str_host, n_port = _host_port(head_server["endpoint"])
    raw = RawHttp(str_host, n_port)
    try:
        str_head = f"{str_method} {str_path} HTTP/1.1\r\nHost: test\r\n"
        for str_name, str_value in map_headers.items():
            str_head += f"{str_name}: {str_value}\r\n"
        str_head += "\r\n"
        raw.send_request(str_head)
        n_status, str_status_line, map_heads = raw.read_head()
        by_body = raw.read_body(int(map_heads.get("content-length", "0")))
        return n_status, by_body
    finally:
        raw.close()


def test_head_404_error_response_has_no_body(head_server):
    """HEAD /v1/blobs/<不存在>：404 无正文、Content-Length 等于等价 GET 的真实正文长度。"""
    map_headers = {"Authorization": f"Bearer {head_server['token']}"}
    str_path = f"/v1/blobs/{k_blob_missing}"
    n_length = _assert_head_error_has_no_body(head_server, str_path, map_headers, 404)

    # Content-Length 正确性：与等价 GET 的真实正文长度逐一比对。
    n_get_status, by_get_body = _body_length_of(head_server, "GET", str_path, map_headers)
    assert n_get_status == 404
    assert len(by_get_body) == n_length, (
        f"HEAD 的 Content-Length={n_length} 与 GET 正文长度 {len(by_get_body)} 不一致")
    assert json.loads(by_get_body)["error"]["code"] == "not_found"

    # 回归护栏：普通 GET 的错误正文不能被"顺手去掉"。
    assert by_get_body, "GET 错误响应必须带正文"


def test_head_401_error_response_has_no_body(head_server):
    """HEAD 缺认证 → 401：同样只发头部，且后续请求不错位。"""
    str_path = f"/v1/blobs/{k_blob_missing}"
    n_length = _assert_head_error_has_no_body(head_server, str_path, {}, 401)

    n_get_status, by_get_body = _body_length_of(head_server, "GET", str_path, {})
    assert n_get_status == 401
    assert len(by_get_body) == n_length, (
        f"HEAD 的 Content-Length={n_length} 与 GET 正文长度 {len(by_get_body)} 不一致")
    assert json.loads(by_get_body)["error"]["code"] == "unauthorized"


def test_head_405_error_response_has_no_body(head_server):
    """HEAD 命中只注册了 GET 的路径 → 405：无正文且连接不错位。

    405 走的是 `bMethodMismatch` 分支，不是引擎成功路径（旧的 m_bHeadOnly 覆盖不到）。
    Content-Length 用同一分支的 PUT 405 正文长度比对（同一错误体，长度一致）。
    """
    n_length = _assert_head_error_has_no_body(head_server, "/health/live", {}, 405)

    n_put_status, by_put_body = _body_length_of(head_server, "PUT", "/health/live", {})
    assert n_put_status == 405
    assert len(by_put_body) == n_length, (
        f"HEAD 的 Content-Length={n_length} 与同分支 405 正文长度 {len(by_put_body)} 不一致")
    assert json.loads(by_put_body)["error"]["code"] == "invalid_request"


# ---------------------------------------------------------------------------
# 3.12 慢速连接可占满连接线程（请求头阶段截止 + 单 IP 连接上限）
# ---------------------------------------------------------------------------

def test_slow_header_client_is_cut_and_normal_requests_survive(tmp_path):
    """慢速发头在 HEADER_TIMEOUT_SECONDS 内被断开，期间并发正常请求仍成功。

    判别点：RECEIVE_TIMEOUT_SECONDS 配成 900s、IDLE_TIMEOUT_SECONDS 配成 300s，
    每 0.15s 发 1 字节既不会触发空闲超时也不会超过接收总时限——旧实现下这些连接
    要挂到 900s（远超本用例观察窗口），只有头阶段截止能终结它们。日志事件
    `http.request_timeout`（phase=head）是服务端确实按头阶段截止切断的痕迹。
    """
    path_log = tmp_path / "server.log"
    proc, str_endpoint = _launch_isolated(
        tmp_path / "slow-header",
        {
            "RECEIVE_TIMEOUT_SECONDS": "900",
            "IDLE_TIMEOUT_SECONDS": "300",
            "HEADER_TIMEOUT_SECONDS": "2",
            "CONNECTION_LIMIT": "6",
            "LOG_PATH": str(path_log),
        },
        str_log_tag="sp-header-timeout")
    try:
        str_host, n_port = _host_port(str_endpoint)
        v_socks = [socket.create_connection((str_host, n_port), timeout=5)
                   for _ in range(3)]  # 占住一半连接线程
        map_closed: dict[int, float] = {}
        tp_start = time.monotonic()

        def fn_drip(n_index: int, sock: socket.socket) -> None:
            """持续逐字节发送（请求头始终不完整）；记录服务端断开（EOF/RST）的时刻。"""
            sock.setblocking(False)
            try:
                for _ in range(80):  # 最坏情况 12 秒，远小于旧实现的 900s 上限
                    try:
                        if sock.recv(64) == b"":
                            map_closed[n_index] = time.monotonic() - tp_start
                            break
                    except (ConnectionResetError, BrokenPipeError):
                        map_closed[n_index] = time.monotonic() - tp_start
                        break
                    except BlockingIOError:
                        pass
                    try:
                        sock.send(b"G")  # 请求行未完成（没有 \r\n\r\n）
                    except OSError:
                        break
                    time.sleep(0.15)
            finally:
                try:
                    sock.close()
                except OSError:
                    pass

        v_threads = [threading.Thread(target=fn_drip, args=(n_index, sock))
                     for n_index, sock in enumerate(v_socks)]
        for thread in v_threads:
            thread.start()

        # 慢速连接占用期间，正常请求必须照常成功（连接池未被饥饿）。
        v_failures: list[str] = []
        for n_round in range(5):
            time.sleep(0.4)
            try:
                res = requests.get(f"{str_endpoint}/health/live", timeout=5)
                if res.status_code != 200:
                    v_failures.append(f"轮 {n_round}: 状态 {res.status_code}")
            except requests.RequestException as pError:
                v_failures.append(f"轮 {n_round}: {pError!r}")
        assert not v_failures, f"慢速连接期间正常请求失败：{v_failures[:3]}"

        for thread in v_threads:
            thread.join(timeout=15)
        for sock in v_socks:
            try:
                sock.close()
            except OSError:
                pass

        # 判别性核心：全部慢速连接都必须在头阶段截止（2s，留余量 < 8s）内被断开。
        assert len(map_closed) == len(v_socks), (
            f"慢速请求头连接未被头阶段截止断开：仅 {len(map_closed)}/{len(v_socks)} 关闭")
        for n_index, d_elapsed in map_closed.items():
            assert d_elapsed < 8.0, (
                f"连接 {n_index} 在 {d_elapsed:.1f}s 后才断开，头阶段截止未生效")

        # 可观测性：头阶段截止以 http.request_timeout（phase=head）落日志。
        n_count = _count_log_event(path_log, '"phase":"head"')
        assert n_count > 0, f"日志缺少头阶段超时事件（phase=head）：{path_log}"
    finally:
        terminate(proc)


def test_stalled_header_client_is_cut(tmp_path):
    """发了半个请求头后停住的客户端（不发数据、不关连接）也必须在头阶段截止前被断开。

    这是"慢速但持续"之外的另一半 : 只在首字节到达时启动头阶段计时，之后完全不发
    数据同样会被切断——SO_RCVTIMEO 到点即关闭，客户端读到 EOF。
    """
    proc, str_endpoint = _launch_isolated(
        tmp_path / "stalled-header",
        {
            "RECEIVE_TIMEOUT_SECONDS": "900",
            "IDLE_TIMEOUT_SECONDS": "300",
            "HEADER_TIMEOUT_SECONDS": "2",
        },
        str_log_tag="sp-stalled-header")
    try:
        str_host, n_port = _host_port(str_endpoint)
        sock = socket.create_connection((str_host, n_port), timeout=5)
        try:
            sock.send(b"GET /health/live HTTP/1.1\r\nHost: test\r\nX-Partial: 1\r\n")  # 无结尾 CRLF
            tp_start = time.monotonic()
            sock.settimeout(8)
            b_closed = False
            try:
                b_closed = sock.recv(64) == b""
            except ConnectionResetError:
                b_closed = True
            except socket.timeout:
                b_closed = False
            d_elapsed = time.monotonic() - tp_start
            assert b_closed, (
                f"停滞在请求头中的连接 {d_elapsed:.1f}s 后仍未被断开（头阶段截止未生效）")
            assert d_elapsed < 6.0, f"断开过慢：{d_elapsed:.1f}s"
        finally:
            sock.close()
    finally:
        terminate(proc)


def test_idle_connection_is_cut_by_header_budget(tmp_path):
    """建连后不发任何字节：连接必须在 min(IDLE, HEADER) 内被断开，即复用头阶段预算。

    判别点：IDLE_TIMEOUT_SECONDS 配成 300s、HEADER_TIMEOUT_SECONDS 配成 2s。旧实现
    首个字节前只受 IDLE_TIMEOUT_SECONDS 约束，这条连接会挂到 300s（远超观察窗口）；
    修复后空闲上限被压到 2s，连接在数秒内 EOF。这是 3.12"keep-alive 空闲上限缩短"
    的判别性用例。
    """
    proc, str_endpoint = _launch_isolated(
        tmp_path / "idle-cap",
        {
            "RECEIVE_TIMEOUT_SECONDS": "900",
            "IDLE_TIMEOUT_SECONDS": "300",
            "HEADER_TIMEOUT_SECONDS": "2",
        },
        str_log_tag="sp-idle-cap")
    try:
        str_host, n_port = _host_port(str_endpoint)
        sock = socket.create_connection((str_host, n_port), timeout=5)
        try:
            # 完全不发数据；服务端应把空闲等待压到 HEADER_TIMEOUT_SECONDS。
            tp_start = time.monotonic()
            sock.settimeout(8)
            b_closed = False
            try:
                b_closed = sock.recv(64) == b""
            except ConnectionResetError:
                b_closed = True
            except socket.timeout:
                b_closed = False
            d_elapsed = time.monotonic() - tp_start
            assert b_closed, (
                f"空闲连接 {d_elapsed:.1f}s 后仍未被断开（空闲上限未复用头阶段预算）")
            assert d_elapsed < 6.0, (
                f"空闲连接断开过慢：{d_elapsed:.1f}s（应接近 HEADER_TIMEOUT_SECONDS=2s，"
                f"而非 IDLE_TIMEOUT_SECONDS=300s）")
        finally:
            sock.close()
    finally:
        terminate(proc)


def _wait_release(n_seconds: float = 0.5) -> None:
    """等连接线程处理完刚关闭的连接并归还单 IP 名额。"""
    time.sleep(n_seconds)


def test_per_ip_connection_limit_rejects_new_connection(tmp_path):
    """同一来源 IP 超过 MAX_CONNECTIONS_PER_IP 时，新连接被服务端立即关闭。

    判别点：旧实现没有单 IP 上限，第 3 条连接会一直被接受并挂起（本用例的
    recv 只能超时）；修复后服务端 accept 即关闭，客户端立刻读到 EOF，且日志
    出现 http.ip_connection_limit。
    """
    path_log = tmp_path / "server.log"
    proc, str_endpoint = _launch_isolated(
        tmp_path / "ip-limit",
        {
            "MAX_CONNECTIONS_PER_IP": "2",
            "CONNECTION_LIMIT": "16",
            "IDLE_TIMEOUT_SECONDS": "60",
            "HEADER_TIMEOUT_SECONDS": "60",
            "LOG_PATH": str(path_log),
        },
        str_log_tag="sp-ip-limit")
    try:
        str_host, n_port = _host_port(str_endpoint)
        _wait_release()  # 就绪探测的连接关闭后名额才会归还

        sock_held = [socket.create_connection((str_host, n_port), timeout=5)
                     for _ in range(2)]
        _wait_release(0.3)
        try:
            sock_extra = socket.create_connection((str_host, n_port), timeout=5)
            try:
                sock_extra.settimeout(5)
                try:
                    by_data = sock_extra.recv(64)
                    b_rejected = by_data == b""
                except ConnectionResetError:
                    b_rejected = True
                assert b_rejected, (
                    "第 3 条连接未被单 IP 上限拒绝（第 2 个名额仍被占用时应立即关闭）")
            finally:
                sock_extra.close()
            _wait_release(0.3)
            assert _count_log_event(path_log, "http.ip_connection_limit") >= 1, (
                f"日志缺少单 IP 连接上限事件：{path_log}")

            # 释放一个名额后，新连接（含正常请求）必须立刻恢复可用。
            sock_held.pop().close()
            _wait_release()
            res = requests.get(f"{str_endpoint}/health/live", timeout=5)
            assert res.status_code == 200, res.text
        finally:
            for sock in sock_held:
                sock.close()
    finally:
        terminate(proc)


def test_per_ip_limit_disabled_when_zero(tmp_path):
    """MAX_CONNECTIONS_PER_IP=0 表示不限：多条连接照常服务（只排查问题时使用）。"""
    proc, str_endpoint = _launch_isolated(
        tmp_path / "ip-limit-off",
        {"MAX_CONNECTIONS_PER_IP": "0", "CONNECTION_LIMIT": "16"},
        str_log_tag="sp-ip-limit-off")
    try:
        str_host, n_port = _host_port(str_endpoint)
        v_socks = [socket.create_connection((str_host, n_port), timeout=5)
                   for _ in range(5)]
        try:
            for sock in v_socks:
                sock.sendall(b"GET /health/live HTTP/1.1\r\nHost: test\r\n\r\n")
                sock.settimeout(5)
                assert sock.recv(64).startswith(b"HTTP/1.1 200"), "连接被误拒"
        finally:
            for sock in v_socks:
                sock.close()
    finally:
        terminate(proc)


# ---------------------------------------------------------------------------
# 3.13 X-Forwarded-For 只取第一行（追加式代理）
# ---------------------------------------------------------------------------

def _login_with_two_xff(str_endpoint: str, str_first: str, str_second: str | None,
                        str_username: str) -> tuple[int, bytes]:
    """发 X-Forwarded-For 头（追加式代理场景：第一行是客户端伪造值）。

    `str_second` 非 None 时发**两个**同名 XFF 头——模拟追加式前置代理；
    `requests` 的头字典会把同名头折叠成一个，因此这里用原始套接字构造。
    """
    str_host, n_port = _host_port(str_endpoint)
    raw = RawHttp(str_host, n_port, n_timeout=30.0)
    try:
        by_body = json.dumps({"username": str_username,
                              "password": "wrong-password-1",
                              "client": "program"}).encode()
        str_head = (f"POST /v1/auth/login HTTP/1.1\r\nHost: test\r\n"
                    f"Content-Type: application/json\r\n"
                    f"Content-Length: {len(by_body)}\r\n"
                    f"X-Forwarded-For: {str_first}\r\n")
        if str_second is not None:
            str_head += f"X-Forwarded-For: {str_second}\r\n"
        str_head += "Connection: close\r\n\r\n"
        raw.send_request(str_head, by_body)
        n_status, _str_status_line, map_heads = raw.read_head()
        by_res_body = raw.read_body(int(map_heads.get("content-length", "0")))
        return n_status, by_res_body
    finally:
        raw.close()


def _launch_xff_server(tmp_path: Path, map_extra: dict) -> tuple:
    """TRUSTED_PROXIES=127.0.0.1 的服务端：对端可信，XFF 才会被采信。"""
    path_root = tmp_path / "xff"
    path_root.mkdir(parents=True, exist_ok=True)
    map_env = {"TRUSTED_PROXIES": "127.0.0.1"}
    map_env.update(map_extra)
    return launch_server(path_root, map_extra_env=map_env, str_log_tag="sp-xff")


def _audit_client_ips(path_audit: Path, str_event: str) -> list[str]:
    v_ips: list[str] = []
    for str_line in (path_audit.read_text(encoding="utf-8", errors="replace")
                     .splitlines()):
        if not str_line.strip():
            continue
        try:
            js_line = json.loads(str_line)
        except ValueError:
            continue
        if js_line.get("event") == str_event and "client_ip" in js_line:
            v_ips.append(str(js_line["client_ip"]))
    return v_ips


def test_xff_appended_headers_take_the_last_hop(tmp_path):
    """两个 XFF 头（伪造在前、真实在后）：审计 client_ip 必须取最后一跳。

    旧实现只读第一行 → client_ip 是 k_xff_faked（伪造值）；修复后是 k_xff_reaл
    （最右不可信跳）。
    """
    path_audit = tmp_path / "audit.log"
    proc, str_endpoint = _launch_xff_server(
        tmp_path, {"AUDIT_LOG_PATH": str(path_audit), "WEB_LOGIN_RATE_LIMIT": "600/min"})
    try:
        n_status, by_body = _login_with_two_xff(
            str_endpoint, k_xff_faked, k_xff_real_a, "xff-audit-user")
        assert n_status == 401, by_body[:200]

        v_ips = _audit_client_ips(path_audit, "auth.login")
        assert v_ips, f"审计未见登录事件：{path_audit}"
        assert v_ips[-1] == k_xff_real_a, (
            f"审计 client_ip={v_ips[-1]!r}，未取追加式代理写在最后的真实来源"
            f"（期望 {k_xff_real_a}，伪造值 {k_xff_faked}）")
        assert v_ips[-1] != k_xff_faked
    finally:
        terminate(proc)


def test_xff_appended_headers_drive_login_rate_limit_buckets(tmp_path):
    """追加式 XFF 下，登录限流的 IP 维度按最后一跳分桶。"""
    proc, str_endpoint = _launch_xff_server(
        tmp_path, {"WEB_LOGIN_RATE_LIMIT": "2/min"})
    try:
        # 同一真实来源 A 两次失败 → A 桶记满 2。
        for str_user in ("xff-u1", "xff-u2"):
            n_status, by_body = _login_with_two_xff(
                str_endpoint, k_xff_faked, k_xff_real_a, str_user)
            assert n_status == 401, by_body[:200]

        # 换一个真实来源 B（伪造的第一行不变）：B 桶是空的，必须仍是 401。
        # 旧实现只看第一行 → 三次都记到 k_xff_faked 桶，这里会是 429。
        n_status, by_body = _login_with_two_xff(
            str_endpoint, k_xff_faked, k_xff_real_b, "xff-u3")
        assert n_status == 401, (
            f"第 3 次尝试（真实来源换成 {k_xff_real_b}）应计入新桶，"
            f"实际 {n_status}: {by_body[:200]}")

        # 回到 A：A 桶已满 → 429。证明被计数的确实是最后一跳。
        n_status, by_body = _login_with_two_xff(
            str_endpoint, k_xff_faked, k_xff_real_a, "xff-u4")
        assert n_status == 429, by_body[:200]
        assert json.loads(by_body)["error"]["code"] == "rate_limited"
    finally:
        terminate(proc)


def test_xff_single_header_still_works(tmp_path):
    """回归护栏：只有一行 XFF 时行为不变（取该行）。"""
    path_audit = tmp_path / "audit.log"
    proc, str_endpoint = _launch_xff_server(
        tmp_path, {"AUDIT_LOG_PATH": str(path_audit), "WEB_LOGIN_RATE_LIMIT": "600/min"})
    try:
        n_status, by_body = _login_with_two_xff(
            str_endpoint, k_xff_real_a, None, "xff-single-user")
        assert n_status == 401, by_body[:200]
        v_ips = _audit_client_ips(path_audit, "auth.login")
        assert v_ips and v_ips[-1] == k_xff_real_a
    finally:
        terminate(proc)
