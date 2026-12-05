"""执行 ``operations.ROUTES`` 登记的一次 HTTP 操作。

安全边界：

- 路径变量在联网前百分号编码，并拒绝 ``.``/``..``、斜杠、反斜杠、NUL 与控制字符；
- JSON 正文使用 ``--body-file``（``-`` 为 stdin），空请求默认 ``{}``；含凭据的正文只
  接受 stdin 或属主私有（0600）文件；
- 二进制上传用 SDK 的流式摘要计算长度与 ``X-Content-SHA256``；
- 二进制下载与秘密响应先在目标目录保留最终文件名，再写临时文件并原子替换；中断时
  删除空占位文件，不会覆盖既有文件，也不会在最终发布失败时删除唯一的秘密暂存；
- 读请求保留 SDK 的重试，写请求禁用自动重试；诊断只打印状态、稳定错误码和受约束的
  request id，不打印服务端消息或任何正文。
"""

from __future__ import annotations

import contextlib
import json
import os
import re
import stat
import sys
import uuid
from pathlib import Path
from typing import Any, Iterable, Optional
from urllib.parse import quote

from sp_client import state as client_state
from sp_client.errors import SpDestinationExistsError, SpError, SpLocalPathError
from sp_client.hashing import hash_file, make_bounded_reader

from . import session

k_chunk_size = 1 << 20
k_max_idempotency_key_len = 128
_PATH_VAR = re.compile(r"\{([A-Za-z_][A-Za-z0-9_]*)\}")
_WRITE_METHODS = frozenset({"POST", "PUT", "PATCH", "DELETE"})
_SAFE_CODE = re.compile(r"[A-Za-z0-9_.:-]{1,128}")
_SAFE_REQUEST_ID = re.compile(r"[ -~]{1,64}")
_SAFE_RESPONSE_HEADERS = frozenset({
    "content-length", "content-type", "content-range", "etag",
    "x-content-sha256", "accept-ranges", "retry-after", "x-request-id",
    "last-modified", "cache-control", "date", "location",
})
_SECRET_KEYS = frozenset({
    "password", "passwd", "token", "session_token", "lease_token",
    "api_key", "apikey", "secret", "credential", "authorization",
})
_ALWAYS_PRIVATE_JSON = frozenset({
    ("POST", "/v1/admin/tokens"),
    ("POST", "/v1/admin/users"),
    ("POST", "/v1/admin/ai/openai-models"),
})
_PRIVATE_ANNOTATION_SUFFIXES = (
    "/claim/renew", "/draft", "/submit", "/reviews", "/ai-import")
_RESERVED_PATH_VALUES = {
    ("/v1/uploads/{id}", "id"): frozenset({"options"}),
    ("/v1/collection-tasks/{id}", "id"): frozenset({"capability"}),
    ("/v1/ai-tasks/{id}", "id"): frozenset({"next-qc"}),
}
_NO_RETRY_PROBES = frozenset({"/health/live", "/health/ready", "/metrics"})
_READINESS_FIELDS = (
    "status", "database", "storage", "database_detail", "storage_detail",
    "disk_free_ratio")
_AI_CREDENTIAL_PATH = "/v1/admin/ai-workers/{id}/credential"
_AI_TOKEN = re.compile(r"[0-9a-f]{128}")

# 除强制保护的管理接口外，只有正文确实含这些键时才要求私有文件。POST claim 的正文
# 是空对象，响应里才带 lease_token，因此不在输入保护列表里。
class HttpCliError(Exception):
    """可直接展示的 CLI 错误；文本不得包含秘密或服务端正文。"""


def safe_error_text(exc: BaseException) -> str:
    """只输出状态、受约束的稳定码与 request id；绝不输出服务端消息。"""

    if isinstance(exc, HttpCliError):
        return str(exc)
    if not isinstance(exc, SpError):
        return f"请求失败（{type(exc).__name__}）"
    v_parts: list[str] = []
    opt_status = getattr(exc, "opt_status", None)
    if isinstance(opt_status, int):
        v_parts.append(f"status={opt_status}")
    opt_code = getattr(exc, "opt_code", None)
    if isinstance(opt_code, str) and _SAFE_CODE.fullmatch(opt_code):
        v_parts.append(f"code={opt_code}")
    opt_request_id = getattr(exc, "opt_request_id", None)
    if isinstance(opt_request_id, str) and _SAFE_REQUEST_ID.fullmatch(opt_request_id):
        v_parts.append(f"request_id={opt_request_id}")
    return "请求失败" + (("：" + " ".join(v_parts)) if v_parts else "")


def path_variable_names(template: str) -> list[str]:
    return [match.group(1) for match in _PATH_VAR.finditer(template)]


def path_option(name: str) -> str:
    return "--" + name.replace("_", "-")


def path_dest(name: str) -> str:
    return "path_" + name


def quote_path_value(value: Any) -> str:
    """编码一个路径段；拒绝会改变路由结构的字符。"""

    str_value = str(value)
    if str_value == "":
        raise HttpCliError("路径参数不能为空")
    if str_value in (".", ".."):
        raise HttpCliError("路径参数不能是 '.' 或 '..'")
    for str_char in str_value:
        n_code = ord(str_char)
        if str_char in ("/", "\\") or n_code == 0 or n_code < 0x20 or n_code == 0x7F:
            raise HttpCliError("路径参数包含不允许的字符")
    return quote(str_value, safe="")


def build_path(template: str, args: Any) -> str:
    """用命名空间中的路径变量替换模板。"""

    def fn_replace(match: re.Match) -> str:
        str_name = match.group(1)
        value = getattr(args, path_dest(str_name), None)
        if value is None:
            raise HttpCliError(f"缺少路径参数 --{str_name.replace('_', '-')}")
        str_value = str(value)
        if str_value in _RESERVED_PATH_VALUES.get((template, str_name), ()):
            raise HttpCliError(
                f"路径参数 --{str_name.replace('_', '-')} 不能使用保留字 {str_value}")
        return quote_path_value(str_value)

    return _PATH_VAR.sub(fn_replace, template)


def _strict_json_object(pairs: list[tuple[str, Any]]) -> dict:
    """拒绝重复键：服务端严格 JSON 不会把后者静默覆盖到前者。"""

    js_object: dict = {}
    for str_key, value in pairs:
        if str_key in js_object:
            raise ValueError("duplicate JSON key")
        js_object[str_key] = value
    return js_object


def _strict_json_constant(value: str):
    """拒绝非标准 JSON 的 NaN/Infinity。"""

    raise ValueError("non-finite JSON number")


def _parse_strict_json(str_text: str) -> Any:
    """按服务端严格 JSON 规则解析请求正文。"""

    try:
        return json.loads(
            str_text,
            object_pairs_hook=_strict_json_object,
            parse_constant=_strict_json_constant,
        )
    except (ValueError, json.JSONDecodeError) as exc:
        raise HttpCliError("JSON 文件必须是不含重复键的合法 JSON") from exc


def parse_query_pairs(values: Optional[Iterable[str]]) -> list[tuple[str, str]]:
    """解析可重复的 ``--query NAME=VALUE``，保留同名重复项。"""

    pairs: list[tuple[str, str]] = []
    for str_raw in values or ():
        if "=" not in str_raw:
            raise HttpCliError("--query 需要 NAME=VALUE 形式")
        str_name, str_value = str_raw.split("=", 1)
        if not str_name:
            raise HttpCliError("--query 的名称不能为空")
        pairs.append((str_name, str_value))
    return pairs


def _read_private_text(path: Any) -> str:
    """只调用 session 的私有读取；把非稳定异常收敛为安全 CLI 文本。"""

    try:
        return session.read_private_text(str(path))
    except session.CliError:
        raise
    except Exception as exc:  # noqa: BLE001 不把底层路径/内容带进错误文本
        raise HttpCliError("无法读取私有文件（要求 0600 且为普通文件）") from exc


def _contains_secret(value: Any) -> bool:
    if isinstance(value, dict):
        for key, child in value.items():
            str_key = str(key).strip().lower()
            if (str_key in _SECRET_KEYS or str_key.endswith("_token")
                    or str_key.endswith("_secret") or _contains_secret(child)):
                return True
    elif isinstance(value, list):
        return any(_contains_secret(item) for item in value)
    return False


def _forced_private_body(method: str, template: str) -> bool:
    if (method, template) in _ALWAYS_PRIVATE_JSON:
        return True
    return ("/annotation/episodes/" in template
            and template.endswith(_PRIVATE_ANNOTATION_SUFFIXES))


def load_json_body(route: Any, args: Any) -> Any:
    """读取 JSON 正文；空请求返回 ``{}``，含凭据时只接受 stdin/0600 文件。"""

    str_source = getattr(args, "body_file", None)
    b_forced = _forced_private_body(route.method, route.path)
    if not str_source:
        if b_forced:
            raise HttpCliError("该请求包含凭据：请用 --body-file -（stdin）或 0600 文件")
        return {}

    if str_source == "-":
        try:
            str_text = sys.stdin.read()
        except OSError as exc:
            raise HttpCliError("无法读取 stdin") from exc
    elif b_forced:
        str_text = _read_private_text(str_source)
    else:
        try:
            str_text = Path(str_source).expanduser().read_text(encoding="utf-8")
        except (OSError, UnicodeDecodeError) as exc:
            raise HttpCliError("无法读取 JSON 文件") from exc

    js_body = _parse_strict_json(str_text)

    if not b_forced and str_source != "-" and _contains_secret(js_body):
        # 先用私有读取强制权限，再以该次内容为准，避免普通可读文件中的凭据被发送。
        str_private_text = _read_private_text(str_source)
        js_body = _parse_strict_json(str_private_text)
    return js_body


def _load_binary_body(route: Any, args: Any) -> Optional[dict]:
    """计算上传正文长度与摘要，不在内存保存整个文件。"""

    if route.body != "binary":
        return None
    str_path = getattr(args, "input", None)
    if not str_path:
        raise HttpCliError("二进制上传需要 --input")
    path_file = Path(str_path).expanduser()
    try:
        st_file = os.stat(path_file, follow_symlinks=False)
    except OSError as exc:
        raise HttpCliError("无法读取上传文件") from exc
    if stat.S_ISLNK(st_file.st_mode) or not stat.S_ISREG(st_file.st_mode):
        raise HttpCliError("上传文件必须是普通文件（不能是符号链接）")

    str_sha = getattr(args, "sha256", None)
    if str_sha:
        str_sha = str(str_sha).strip().lower()
        if not re.fullmatch(r"[0-9a-f]{64}", str_sha):
            raise HttpCliError("--sha256 必须是 64 位小写十六进制")
        n_size = st_file.st_size
    else:
        try:
            str_sha, n_size = hash_file(path_file)
        except OSError as exc:
            raise HttpCliError("无法读取上传文件") from exc
    return {"path": path_file, "size": n_size, "sha256": str_sha}


class _ExclusiveSink:
    """安全父目录句柄 + 私有暂存 + 无覆盖 hardlink 发布。

    - 父目录通过 SDK ``open_managed_dir`` 逐层 ``O_NOFOLLOW`` 打开，后续读写都用
      ``dir_fd``，不跟随中途替换的目录/符号链接；
    - 联网前用 ``dir_fd`` 预检目标名不存在；响应正文写入同目录的 0600 私有暂存文件；
    - 发布使用 SDK 已有的 no-clobber hardlink 阶段：目标在期间被其它进程创建时以
      ``EEXIST`` 原子失败，绝不覆盖或删除别人的文件；完整私有暂存会保留并报告路径；
    - 发布前 fsync 文件，成功后由 SDK 发布函数 fsync 父目录；中断只清理自己的暂存。
    """

    def __init__(self, path: str, *, private: bool) -> None:
        self.path_target = Path(path).expanduser()
        if not self.path_target.name:
            raise HttpCliError("输出文件路径无效")
        self._b_private = bool(private)
        self._n_fd_dir = -1
        self._n_fd_stage = -1
        self._stage_name = ""
        self._path_stage: Optional[Path] = None
        self._b_done = False

        try:
            self._n_fd_dir = client_state.open_managed_dir(
                self.path_target.parent, b_create=False,
                b_check_owner=self._b_private)
        except (SpLocalPathError, OSError) as exc:
            raise HttpCliError("输出目录不存在、不安全或不可独占") from exc

        try:
            try:
                os.stat(self.path_target.name, dir_fd=self._n_fd_dir,
                        follow_symlinks=False)
            except FileNotFoundError:
                pass
            else:
                raise HttpCliError("输出文件已存在（拒绝覆盖）")

            n_mode = 0o600 if self._b_private else 0o644
            n_flags = (os.O_WRONLY | os.O_CREAT | os.O_EXCL
                       | getattr(os, "O_NOFOLLOW", 0)
                       | getattr(os, "O_CLOEXEC", 0))
            for _ in range(16):
                str_stage = f".{self.path_target.name}.{uuid.uuid4().hex}.tmp"
                try:
                    self._n_fd_stage = os.open(
                        str_stage, n_flags, n_mode, dir_fd=self._n_fd_dir)
                except FileExistsError:
                    continue
                self._stage_name = str_stage
                self._path_stage = self.path_target.parent / str_stage
                break
            if self._n_fd_stage < 0:
                raise HttpCliError("无法创建输出暂存文件")
        except BaseException:
            if self._n_fd_stage >= 0:
                os.close(self._n_fd_stage)
                self._n_fd_stage = -1
            self._close_dir()
            raise

    def _close_dir(self) -> None:
        if self._n_fd_dir >= 0:
            try:
                os.close(self._n_fd_dir)
            except OSError:
                pass
            self._n_fd_dir = -1

    def write_bytes(self, by_data: bytes) -> None:
        n_view = memoryview(by_data)
        while n_view:
            n_written = os.write(self._n_fd_stage, n_view)
            n_view = n_view[n_written:]

    def write_stream(self, v_chunks: Iterable[bytes]) -> None:
        for by_chunk in v_chunks:
            if by_chunk:
                self.write_bytes(by_chunk)

    def commit(self) -> None:
        if self._b_done:
            return
        try:
            os.fsync(self._n_fd_stage)
            os.close(self._n_fd_stage)
            self._n_fd_stage = -1
        except OSError as exc:
            if self._n_fd_stage >= 0:
                try:
                    os.close(self._n_fd_stage)
                except OSError:
                    pass
                self._n_fd_stage = -1
            self._b_done = True
            self._close_dir()
            raise HttpCliError(
                f"无法同步输出文件；内容保留在 {self._path_stage}") from exc

        try:
            # 复用 SDK 已有的无覆盖安装阶段：link 在目标已存在时原子 EEXIST，成功后
            # 才删除暂存并 fsync 目录；不支持 hardlink 时由 SDK 走原子 no-replace。
            client_state._install_no_clobber(  # noqa: SLF001 - 同仓库既有安全发布原语
                self._n_fd_dir, self._n_fd_dir,
                Path(self._stage_name), self.path_target)
        except (SpDestinationExistsError, SpLocalPathError, OSError) as exc:
            self._b_done = True
            # 目标可能是在响应返回后才被别人创建的；绝不能删除/覆盖它。
            try:
                os.stat(self._stage_name, dir_fd=self._n_fd_dir,
                        follow_symlinks=False)
                b_stage_exists = True
            except FileNotFoundError:
                b_stage_exists = False
            except OSError:
                b_stage_exists = True
            if not b_stage_exists:
                # 不根据“目标恰好存在”推断 link 成功：可能是别人创建的目标，或 link
                # 后目录 fsync 失败。只报告失败，不声称成功，也不删除目标。
                self._close_dir()
                if self._b_private:
                    raise HttpCliError(
                        "无法发布输出文件；暂存不可恢复（未确认发布成功）") from exc
                raise HttpCliError("无法发布输出文件（未确认发布成功）") from exc
            if not self._b_private:
                try:
                    os.unlink(self._stage_name, dir_fd=self._n_fd_dir)
                except OSError:
                    pass
                self._close_dir()
                raise HttpCliError("无法发布输出文件") from exc
            path_stage = self._path_stage
            self._close_dir()
            raise HttpCliError(
                f"无法发布输出文件；完整内容保留在 {path_stage}") from exc
        self._b_done = True
        self._close_dir()

    def abort(self) -> None:
        if self._b_done:
            return
        self._b_done = True
        if self._n_fd_stage >= 0:
            try:
                os.close(self._n_fd_stage)
            except OSError:
                pass
            self._n_fd_stage = -1
        if self._n_fd_dir >= 0 and self._stage_name:
            try:
                os.unlink(self._stage_name, dir_fd=self._n_fd_dir)
            except OSError:
                pass
        self._close_dir()


def _check_header_value(name: str, value: Any) -> str:
    """拒绝会拆成额外请求头或无法按 HTTP 头发送的字符。"""

    str_value = str(value)
    if not str_value:
        raise HttpCliError(f"{name} 不能为空")
    for str_char in str_value:
        n_code = ord(str_char)
        if n_code < 0x20 or n_code > 0x7E:
            raise HttpCliError(f"{name} 必须是可打印 ASCII 字符")
    return str_value


def _expects_project_header(path: str) -> bool:
    # 只有服务端把 X-Project-ID 当预期值（collection）或允许项目作用域
    # （quality/training）的路由才携带；程序会话从不通过该头切换项目。
    return (path == "/v1/collection-tasks"
            or path.startswith("/v1/collection-tasks/")
            or path.startswith("/v1/quality/")
            or path.startswith("/v1/training/"))


def _build_headers(route: Any, args: Any, project: Optional[str]) -> dict:
    map_headers: dict[str, str] = {}
    str_request_id = getattr(args, "request_id", None)
    if str_request_id:
        map_headers["X-Request-ID"] = _check_header_value("--request-id", str_request_id)
        if len(map_headers["X-Request-ID"]) > 64:
            raise HttpCliError("--request-id 最长 64 个可打印字符")

    if route.method in _WRITE_METHODS:
        str_key = getattr(args, "idempotency_key", None) or ("sp-" + uuid.uuid4().hex)
        str_key = _check_header_value("--idempotency-key", str_key)
        if len(str_key) > k_max_idempotency_key_len:
            raise HttpCliError("--idempotency-key 最长 128 个可打印 ASCII 字符")
        map_headers["Idempotency-Key"] = str_key

    if project and _expects_project_header(route.path):
        map_headers["X-Project-ID"] = str(project)

    if route.response == "binary" or route.method == "HEAD":
        if route.path.startswith("/v1/blobs/"):
            map_headers["Accept"] = "application/octet-stream"
        elif "/cameras/" in route.path:
            map_headers["Accept"] = "video/mp4"
        else:
            map_headers["Accept"] = "*/*"
    elif route.response == "text":
        map_headers["Accept"] = "text/plain"

    for str_arg, str_header in (
            ("range", "Range"),
            ("if_range", "If-Range"),
            ("if_none_match", "If-None-Match")):
        str_value = getattr(args, str_arg, None)
        if str_value:
            map_headers[str_header] = _check_header_value(
                f"--{str_arg.replace('_', '-')}", str_value)
    return map_headers


def _safe_headers(res: Any) -> dict:
    return {
        str_name: str_value
        for str_name, str_value in res.headers.items()
        if str_name.lower() in _SAFE_RESPONSE_HEADERS
    }


def _emit_json(value: Any) -> None:
    json.dump(value, sys.stdout, ensure_ascii=False, indent=2, sort_keys=False)
    sys.stdout.write("\n")


def _read_metrics_token(args: Any) -> Optional[str]:
    str_path = getattr(args, "metrics_token_file", None)
    if not str_path:
        return None
    str_token = _read_private_text(str_path).strip()
    if not str_token:
        raise HttpCliError("--metrics-token-file 为空")
    return str_token


@contextlib.contextmanager
def _transport_scope(route: Any, args: Any):
    """health/metrics 不发送账号令牌；业务只打开一次程序会话。"""

    if route.path in ("/health/live", "/health/ready"):
        with session.make_transport(session.endpoint(args), None) as transport:
            yield transport, None
        return
    if route.path == "/metrics":
        with session.make_transport(
                session.endpoint(args), _read_metrics_token(args)) as transport:
            yield transport, None
        return
    with session.open_session(args) as obj_session:
        # 业务路径只读取 open_session 返回的对象，不再单独解析 endpoint，避免同一份
        # 本地状态被读两次并产生竞态。
        with session.make_transport(
                obj_session.endpoint, obj_session.token) as transport:
            yield transport, getattr(obj_session, "project", None)


def _emit_binary_response(res: Any, opt_sink: Optional[_ExclusiveSink]) -> None:
    if opt_sink is not None:
        opt_sink.write_stream(res.iter_content(k_chunk_size))
        opt_sink.commit()
        return
    fn_write = getattr(sys.stdout, "buffer", sys.stdout)
    for by_chunk in res.iter_content(k_chunk_size):
        if by_chunk:
            fn_write.write(by_chunk)
    fn_write.flush()


def _consume_ai_credential(res: Any, opt_secret_sink: _ExclusiveSink) -> int:
    """AI Worker 凭据：秘密文件只写 ``token + newline``，stdout 返回去掉 token 的元数据。

    首次签发响应含 128 位小写十六进制 token；幂等重放不再返回 token。重放时不得创建
    空秘密文件，并以非零退出提示操作者改用 metadata/撤销信息。
    """

    try:
        js_body = json.loads(res.content.decode("utf-8"))
    except (UnicodeDecodeError, json.JSONDecodeError) as exc:
        opt_secret_sink.abort()
        raise HttpCliError("AI 凭据响应不是合法 JSON") from exc
    if not isinstance(js_body, dict):
        opt_secret_sink.abort()
        raise HttpCliError("AI 凭据响应形状不合法")

    js_safe = dict(js_body)
    opt_token = js_safe.pop("token", None)
    if opt_token is None:
        # 幂等重放：服务端不再返回明文；不能留下空秘密文件。
        opt_secret_sink.abort()
        _emit_json(js_safe)
        print("sp: AI 凭据重放未返回新 token；未写入 --secret-output", file=sys.stderr)
        return 1
    if not isinstance(opt_token, str) or not _AI_TOKEN.fullmatch(opt_token):
        opt_secret_sink.abort()
        _emit_json(js_safe)
        raise HttpCliError("AI 凭据 token 不是 128 位小写十六进制；未写入 --secret-output")

    opt_secret_sink.write_bytes((opt_token + "\n").encode("ascii"))
    opt_secret_sink.commit()
    _emit_json(js_safe)
    return 0


def _consume_response(route: Any, res: Any,
                      opt_output_sink: Optional[_ExclusiveSink],
                      opt_secret_sink: Optional[_ExclusiveSink]) -> int:
    try:
        if res.status_code == 304:
            if route.response == "headers" or route.method == "HEAD":
                _emit_json(_safe_headers(res))
            return 0
        if route.response == "binary":
            if route.method == "HEAD":
                _emit_json(_safe_headers(res))
                return 0
            _emit_binary_response(res, opt_output_sink)
            return 0
        if route.response == "headers":
            _emit_json(_safe_headers(res))
            return 0

        by_data = res.content
        if opt_secret_sink is not None:
            if route.path == _AI_CREDENTIAL_PATH:
                return _consume_ai_credential(res, opt_secret_sink)
            if not by_data:
                raise HttpCliError("秘密响应为空，未写入 --secret-output")
            opt_secret_sink.write_bytes(by_data)
            opt_secret_sink.commit()
            print(f"secret written to {opt_secret_sink.path_target}", file=sys.stderr)
            return 0
        if not by_data or res.status_code == 204:
            return 0
        if route.response == "text":
            sys.stdout.write(by_data.decode("utf-8", "replace"))
            return 0
        try:
            js_body = json.loads(by_data.decode("utf-8"))
        except (UnicodeDecodeError, json.JSONDecodeError) as exc:
            raise HttpCliError("服务端响应不是合法 JSON") from exc
        _emit_json(js_body)
        return 0
    finally:
        try:
            res.close()
        except Exception:  # noqa: BLE001
            pass


def _readiness_diagnostic(exc: BaseException) -> Optional[dict]:
    """从 readiness 503 的 opt_payload 中保留已声明的诊断字段。"""

    if not isinstance(exc, SpError) or getattr(exc, "opt_status", None) != 503:
        return None
    js_body = getattr(exc, "opt_payload", None)
    if not isinstance(js_body, dict):
        return None
    if js_body.get("status") not in ("ok", "unavailable"):
        return None
    if not isinstance(js_body.get("database"), bool) or not isinstance(js_body.get("storage"), bool):
        return None
    return {str_key: js_body[str_key] for str_key in _READINESS_FIELDS if str_key in js_body}


def run_route(route: Any, args: Any) -> int:
    """执行一个登记路由；返回进程退出码。"""

    str_path = build_path(route.path, args)
    v_query = parse_query_pairs(getattr(args, "query", None))
    js_body = load_json_body(route, args) if route.body == "json" else None
    opt_binary = _load_binary_body(route, args) if route.body == "binary" else None

    v_sinks: list[_ExclusiveSink] = []
    try:
        opt_output_sink: Optional[_ExclusiveSink] = None
        opt_secret_sink: Optional[_ExclusiveSink] = None
        if route.response == "binary" and getattr(args, "output", None):
            opt_output_sink = _ExclusiveSink(str(args.output), private=False)
            v_sinks.append(opt_output_sink)
        if route.secret_output:
            str_secret_path = getattr(args, "secret_output", None)
            if not str_secret_path:
                raise HttpCliError("该响应包含秘密：必须指定 --secret-output")
            opt_secret_sink = _ExclusiveSink(str(str_secret_path), private=True)
            v_sinks.append(opt_secret_sink)

        with _transport_scope(route, args) as (transport, opt_project):
            map_headers = _build_headers(route, args, opt_project)
            if opt_binary is not None:
                map_headers["X-Content-SHA256"] = opt_binary["sha256"]
                map_headers["Content-Type"] = "application/octet-stream"
                map_headers["Content-Length"] = str(opt_binary["size"])

            h_reader = None
            if opt_binary is not None:
                h_reader = make_bounded_reader(
                    opt_binary["path"], 0, opt_binary["size"])
            try:
                try:
                    res = transport.request(
                        route.method, str_path,
                        opt_params=v_query or None,
                        opt_json=js_body,
                        opt_data=h_reader,
                        map_headers=map_headers,
                        b_stream=route.response == "binary",
                        b_retry=(route.method in ("GET", "HEAD")
                                 and str_path not in _NO_RETRY_PROBES))
                    return _consume_response(
                        route, res, opt_output_sink, opt_secret_sink)
                except SpError as exc:
                    if str_path == "/health/ready":
                        js_ready = _readiness_diagnostic(exc)
                        if js_ready is not None:
                            _emit_json(js_ready)
                            return 1
                    raise
            finally:
                if h_reader is not None:
                    h_reader.close()
    finally:
        # 成功提交的 sink 里 abort 是空操作；304/HEAD/异常都会清掉占位与临时文件。
        for sink in v_sinks:
            sink.abort()
