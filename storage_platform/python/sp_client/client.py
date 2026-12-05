"""Storage Platform Python 客户端。

- 实现 docs/store-design.md §7 的公开能力。
- 上传前分块计算 SHA-256，不整文件读入内存；分片按会话返回的 part_size 顺序上传。
- 下载先写 ``.partial``，用 Range + If-Range 续传；服务端返回 200 时重置临时文件，
  不向旧内容追加。
- 创建与发布的重试复用同一 Idempotency-Key；401/403/409/410/413/416/422/507 不自动
  重试。
- 令牌只从构造参数或环境变量读取，不写入恢复记录，不写日志。
"""

from __future__ import annotations

import hashlib
import logging
import os
import re
import threading
import time
import uuid
from concurrent.futures import ThreadPoolExecutor, as_completed
from pathlib import Path
from typing import Any, Optional

import requests

from . import state as state_module
from .errors import (
    SpChecksumMismatchError,
    SpConflictError,
    SpDestinationExistsError,
    SpError,
    SpGoneError,
    SpInvalidRequestError,
    SpLocalChecksumError,
    SpLocalFileChangedError,
    SpLocalError,
    SpLocalPathError,
    SpNotFoundError,
    SpPackageDownloadError,
    SpStateError,
    SpTransportError,
)
from .hashing import hash_file, hash_file_slice, k_default_chunk_size, make_bounded_reader
from .manifest import manifest_entries, validate_manifest
from .models import (
    BlobRef,
    DownloadResult,
    ManifestResult,
    PackageDownloadResult,
    PackageInfo,
    PackagePage,
    PublishResult,
    UploadSession,
    VersionInfo,
)
from .paths import manifest_state_dir, plan_target_paths, resolve_target_path
from .retry import RetryPolicy
from .state import ResumeStore, atomic_write_json, fsync_dir
from .transport import Transport

logger = logging.getLogger("sp_client")

k_default_concurrency = 4
k_default_list_limit = 50
k_max_list_limit = 200
k_min_list_limit = 1
k_local_manifest_name = "manifest.json"
k_local_complete_name = "complete.json"
k_max_idempotency_key_len = 128

_re_idempotency_key = re.compile(r"^[ -~]{1,128}$")
_re_content_range = re.compile(r"^\s*bytes\s+(\d+)-(\d+)/(\d+|\*)\s*$")
_re_ai_task_id = re.compile(r"^[0-9a-f]{32}$")
_re_sha256_digest = re.compile(r"^[0-9a-f]{64}$")
k_max_ai_lease_token_len = 4096


def _utc_now() -> str:
    return time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime())


def _file_has_sha256(path_file: Path, str_sha256: str) -> bool:
    """判断目标文件内容是否已是期望的这份内容。

    Returns:
        sha256 相同返回 True；文件读不到按"无法证明相同"处理，返回 False。

    Note:
        只在提交冲突后用于区分"并发下载了同一份数据"（幂等成功）与"目标被改成别的内容"
        （必须报冲突），保守取值只会多报一次冲突，不会掩盖数据差异。
    """

    try:
        return hash_file(path_file)[0] == str_sha256
    except OSError:
        return False


def _validate_ai_task_blob_inputs(
    str_blob_id: Any,
    str_task_id: Any,
    str_lease_token: Any,
    str_expected_sha256: Any,
    opt_root_dir: Any,
) -> None:
    """在发起任何网络请求前校验 AI 任务读取凭据。

    Raises:
        ValueError: ID 不是 32 位小写十六进制、令牌不可作 HTTP 头值、摘要不是
            64 位小写十六进制，或 root_dir 缺失/不可用。

    Note:
        错误信息只描述字段格式，绝不回显令牌或任务凭据值。
    """

    if not isinstance(str_blob_id, str) or _re_ai_task_id.fullmatch(str_blob_id) is None:
        raise ValueError("blob_id 必须是 32 位小写十六进制")
    if not isinstance(str_task_id, str) or _re_ai_task_id.fullmatch(str_task_id) is None:
        raise ValueError("task_id 必须是 32 位小写十六进制")
    if (
        not isinstance(str_lease_token, str)
        or not str_lease_token
        or len(str_lease_token) > k_max_ai_lease_token_len
        # 只允许可见 ASCII：阻止 CR/LF/空白等把头值拆成额外请求头或截断字段。
        or any(ord(c_char) < 0x21 or ord(c_char) > 0x7E for c_char in str_lease_token)
    ):
        raise ValueError(
            f"lease_token 必须是 1–{k_max_ai_lease_token_len} 个可见 ASCII 字符"
        )
    if (
        not isinstance(str_expected_sha256, str)
        or _re_sha256_digest.fullmatch(str_expected_sha256) is None
    ):
        raise ValueError("expected_sha256 必须是 64 位小写十六进制")
    # 任务输入必须限定在显式根目录内；缺省不做"无根目录"的普通下载回退。
    if opt_root_dir is None or (
        isinstance(opt_root_dir, str) and not opt_root_dir.strip()
    ):
        raise ValueError("root_dir 不能为空")
    try:
        Path(opt_root_dir).expanduser()
    except TypeError as exc:
        raise ValueError("root_dir 必须是有效路径") from exc


class StorageClient:
    """Storage Platform 客户端。

    - 支持 with 语句；close() 关闭底层传输与会话。
    - 恢复记录默认写在 ~/.cache/sp_client，可由 SP_CLIENT_STATE_DIR 覆盖。

    典型用法::

        with StorageClient("https://storage.example", token="...") as client:
            blob = client.upload_file("raw/session.mcap")
            client.download_blob(blob.str_blob_id, "restored/session.mcap")
    """

    def __init__(
        self,
        str_endpoint: Optional[str] = None,
        opt_token: Optional[str] = None,
        *,
        str_project: Optional[str] = None,
        path_state_dir: Optional[str] = None,
        n_max_concurrency: int = k_default_concurrency,
        n_max_retries: int = 5,
        d_base_delay: float = 0.5,
        n_connect_timeout: float = 10.0,
        n_read_timeout: float = 60.0,
        n_transfer_read_timeout: float = 300.0,
        b_allow_same_host_redirects: bool = False,
        opt_transport: Optional[Transport] = None,
        opt_retry_policy: Optional[RetryPolicy] = None,
        opt_token_provider: Optional[Any] = None,
        opt_token_refresher: Optional[Any] = None,
    ) -> None:
        str_endpoint = str_endpoint or os.environ.get("SP_ENDPOINT") or ""
        if not str_endpoint:
            raise ValueError("必须提供 str_endpoint 或设置 SP_ENDPOINT 环境变量")
        if opt_token is None:
            opt_token = os.environ.get("SP_TOKEN") or os.environ.get("SP_API_TOKEN")
        if str_project is None:
            str_project = os.environ.get("SP_PROJECT") or ""
        if path_state_dir is None:
            path_state_dir = os.environ.get("SP_CLIENT_STATE_DIR") or str(
                Path.home() / ".cache" / "sp_client"
            )
        self.m_str_endpoint = str_endpoint.rstrip("/")
        self.m_opt_token = opt_token
        self.m_str_project = str_project
        self.m_n_max_concurrency = max(1, int(n_max_concurrency))
        self.m_n_transfer_read_timeout = float(n_transfer_read_timeout)
        self.m_retry_policy = opt_retry_policy or RetryPolicy(n_max_retries=n_max_retries, d_base_delay=d_base_delay)
        # 令牌来源：provider 让每个请求取当前令牌，refresher 在 401 时决定是否续期。
        # 两者都可省略，省略时保持静态令牌且不续期的既有行为。
        self.m_transport = opt_transport or Transport(
            self.m_str_endpoint,
            self.m_opt_token,
            opt_retry_policy=self.m_retry_policy,
            n_connect_timeout=n_connect_timeout,
            n_read_timeout=n_read_timeout,
            n_transfer_read_timeout=n_transfer_read_timeout,
            b_allow_same_host_redirects=b_allow_same_host_redirects,
            opt_token_provider=opt_token_provider,
            opt_token_refresher=opt_token_refresher,
        )
        self.m_store = ResumeStore(path_state_dir)

    # ------------------------------------------------------------------
    # 基础属性与生命周期
    # ------------------------------------------------------------------

    @property
    def endpoint(self) -> str:
        return self.m_str_endpoint

    @property
    def project(self) -> str:
        return self.m_str_project

    @property
    def transport(self) -> Transport:
        return self.m_transport

    @property
    def state_store(self) -> ResumeStore:
        return self.m_store

    @property
    def n_max_concurrency(self) -> int:
        return self.m_n_max_concurrency

    @property
    def token_fingerprint(self) -> str:
        """令牌的不可逆短标识；用于隔离不同令牌的本地恢复记录。"""

        return state_module.token_fingerprint(self.m_opt_token)

    def close(self) -> None:
        self.m_transport.close()

    def __enter__(self) -> "StorageClient":
        return self

    def __exit__(self, opt_exc_type, opt_exc, opt_tb) -> None:
        self.close()

    def __repr__(self) -> str:  # 不输出令牌：repr 会进日志与异常链
        return f"StorageClient(endpoint={self.m_str_endpoint!r}, project={self.m_str_project!r})"

    # ------------------------------------------------------------------
    # 账号登录（docs/ui-username-password-auth-design.md §6.5）
    # ------------------------------------------------------------------

    def login(self, str_username: str, str_password: str) -> dict:
        """以用户名密码登录，取得程序会话并在内存保存会话令牌。

        Args:
            str_username: 用户名。
            str_password: 密码，只用于本次请求。

        Returns:
            登录响应体（含 session_token 与当前项目）。

        Raises:
            ValueError: 用户名或密码为空。
            SpStateError: 响应缺少 session_token。

        Note:
            密码不写入任何本地状态。登录后 SDK 用 Authorization: Bearer
            <session_token> 发请求，不再用项目 Token。登录不做通用重试
            （b_retry=False）：连接失败、429、503 都只尝试一次，避免凭据请求被退避放大
            成多次认证。
        """
        if not str_username or not str_password:
            raise ValueError("用户名与密码不能为空")
        js_body = self.m_transport.request_json(
            "POST", "/v1/auth/login",
            opt_json={"username": str_username, "password": str_password, "client": "program"},
            b_retry=False)
        str_session = js_body.get("session_token")
        if not str_session:
            raise SpStateError("登录响应缺少 session_token")
        self.m_opt_token = str_session
        self.m_transport.set_token(str_session)
        self.m_str_project = js_body.get("current_project_id") or self.m_str_project
        return js_body

    def select_project(self, str_project_id: str) -> dict:
        """选择当前项目；项目切换由服务端校验授权（无权限返回 404）。"""
        js_body = self.m_transport.request_json(
            "POST", "/v1/auth/project", opt_json={"project_id": str_project_id})
        self.m_str_project = js_body.get("current_project_id") or str_project_id
        return js_body

    def session(self) -> dict:
        """查询当前会话（含项目列表与新的 CSRF Token；只读）。"""
        return self.m_transport.request_json("GET", "/v1/auth/session")

    def logout(self) -> None:
        """撤销当前会话；无论服务端结果如何都清除本地令牌。

        Raises:
            SpError: 除 401 之外的失败（网络、5xx）向调用方传播。

        Note:
            - 登出不做通用重试（b_retry=False）。
            - 401 unauthorized/session_expired 表示凭据本已失效，视为登出完成。
            - 本地凭据与 transport Token 在 finally 清除，避免留下已撤销或失效的会话
              继续使用。
        """
        try:
            self.m_transport.request("POST", "/v1/auth/logout", opt_json={}, b_retry=False)
        except SpError as exc:
            if getattr(exc, "opt_status", None) != 401:
                raise
        finally:
            self.m_opt_token = None
            self.m_transport.set_token(None)

    # ------------------------------------------------------------------
    # 上传
    # ------------------------------------------------------------------

    def create_upload(
        self,
        n_size: int,
        str_sha256: str,
        *,
        opt_idempotency_key: Optional[str] = None,
    ) -> UploadSession:
        """POST /v1/uploads；创建接口必须带 Idempotency-Key。"""

        str_key = self._make_idempotency_key(opt_idempotency_key)
        js_body = {"size": int(n_size), "sha256": str(str_sha256)}
        js_res = self.m_transport.request_json(
            "POST", "/v1/uploads", opt_json=js_body, map_headers={"Idempotency-Key": str_key}
        )
        return UploadSession.from_json(js_res)

    def get_upload(self, str_upload_id: str) -> UploadSession:
        """GET /v1/uploads/{id}：以服务端记录为准判断缺哪些分片。"""

        js_res = self.m_transport.request_json("GET", f"/v1/uploads/{str_upload_id}")
        return UploadSession.from_json(js_res)

    def put_part(
        self,
        str_upload_id: str,
        n_number: int,
        by_data,
        str_sha256: str,
        *,
        n_read_timeout: Optional[float] = None,
    ) -> dict:
        """上传单个分片；每片必须带 X-Content-SHA256。

        Raises:
            ValueError: 分片号为负。
        """

        if n_number < 0:
            raise ValueError("分片号不能为负")
        return self.m_transport.request_json(
            "PUT",
            f"/v1/uploads/{str_upload_id}/parts/{int(n_number)}",
            opt_data=by_data,
            map_headers={
                "X-Content-SHA256": str(str_sha256),
                "Content-Type": "application/octet-stream",
            },
            n_read_timeout=n_read_timeout or self.m_n_transfer_read_timeout,
        )

    def complete_upload(self, str_upload_id: str) -> BlobRef:
        """POST /v1/uploads/{id}/complete；该接口天然幂等，重试安全。"""

        js_res = self.m_transport.request_json(
            "POST", f"/v1/uploads/{str_upload_id}/complete", opt_json={}
        )
        return BlobRef(
            str_blob_id=str(js_res["blob_id"]),
            n_size=int(js_res["size"]),
            str_sha256=str(js_res["sha256"]),
        )

    def upload_file(
        self,
        path,
        *,
        opt_idempotency_key: Optional[str] = None,
        b_resume: bool = True,
        b_restart_on_expired: bool = False,
        fn_progress: Optional[Any] = None,
    ) -> BlobRef:
        """上传一个本地文件并返回 Blob 引用。

        Args:
            path: 本地文件路径。
            opt_idempotency_key: 显式幂等键；缺省按本次操作随机生成。
            b_resume: 是否复用本地恢复记录。
            b_restart_on_expired: 恢复的会话已回收（410/404）时是否新建。
            fn_progress: 每个分片完成后的回调 fn_progress(n_done, n_total)。

        Returns:
            就绪 Blob 的引用。

        Raises:
            SpLocalPathError: 文件不存在、是符号链接或不是普通文件。
            SpLocalFileChangedError: 源文件在上传期间变化。
            SpChecksumMismatchError: 服务端完成的 Blob 与会话声明不一致。

        Note:
            源文件在上传期间变化会被主动检测并报错：分片顺序、整体 hash 与源文件属性
            三者必须一致，否则即使服务端校验通过，结果也不能对应调用方看到的内容。
            回调抛出的异常会终止上传。
        """

        path_file = Path(path).expanduser()
        self._require_regular_file(path_file)
        st_before = path_file.stat()
        str_digest, n_size = hash_file(path_file)
        str_record_key = self.m_store.record_key(
            self.m_str_endpoint, self.m_str_project, self.token_fingerprint, path_file
        )
        str_key = self._make_idempotency_key(opt_idempotency_key)

        if b_resume:
            js_record = self.m_store.load(str_record_key)
            if js_record and self._record_matches_file(js_record, n_size, str_digest, st_before):
                # 复用原幂等键：同一逻辑会话的重试必须命中同一结果。
                str_key = js_record.get("idempotency_key") or str_key
                try:
                    return self._resume_with_record(path_file, js_record, st_before,
                                                    str_record_key, fn_progress=fn_progress)
                except (SpGoneError, SpNotFoundError):
                    if not b_restart_on_expired:
                        raise
                    # 会话已被回收或删除（410 upload_expired、404 not_found），不可恢复：
                    # 新建是新的逻辑操作，换新随机幂等键（复用旧键会重放已回收会话的创建
                    # 缓存），并原子覆盖本地记录。
                    logger.warning("上传会话不可恢复，按请求重建会话: %s", path_file)
                    self.m_store.remove(str_record_key)
                    str_key = self._make_idempotency_key(None)

        session = self.create_upload(n_size, str_digest, opt_idempotency_key=str_key)
        js_record = self._build_record(path_file, n_size, str_digest, st_before, session.str_upload_id, str_key)
        self.m_store.save(str_record_key, js_record)
        return self._upload_parts_and_complete(path_file, session, st_before, str_record_key,
                                               fn_progress=fn_progress)

    def upload_files(self, v_paths, **kwargs: Any) -> list:
        """并发上传多个文件；并发上限由 n_max_concurrency 控制（默认 4）。

        Args:
            v_paths: 本地文件路径列表。
            kwargs: 透传给 upload_file；opt_idempotency_key 按文件序号派生。

        Returns:
            与 v_paths 同序的 BlobRef 列表。

        Raises:
            ValueError: base 幂等键不合法。

        Note:
            幂等键按"操作 + 资源"分域，但 POST /v1/uploads 的资源是新建会话本身，多个
            文件共用同一个键会被引擎判为同键异内容（409 idempotency_conflict），第二个
            文件即失败。

            输入列表的顺序即批次身份：派生只依赖 base 与序号，重放同一批次必须保持相同
            顺序与内容；改变列表（顺序或内容）要用新的 base。
        """

        v_paths = [Path(path) for path in v_paths]
        v_results: list = [None] * len(v_paths)
        opt_base_key = kwargs.pop("opt_idempotency_key", None)
        if opt_base_key is not None:
            # base 必须是合法键（1–128 个可打印 ASCII 字符）。
            self._make_idempotency_key(opt_base_key)
        with ThreadPoolExecutor(max_workers=self.m_n_max_concurrency, thread_name_prefix="sp_upload") as ex:
            map_futures = {
                ex.submit(
                    self.upload_file,
                    path,
                    opt_idempotency_key=(
                        self._derive_batch_key(opt_base_key, n_index) if opt_base_key else None
                    ),
                    **kwargs,
                ): n_index
                for n_index, path in enumerate(v_paths)
            }
            for fut_done in as_completed(map_futures):
                v_results[map_futures[fut_done]] = fut_done.result()
        return v_results

    def resume_upload(
        self,
        opt_upload_id: Optional[str] = None,
        opt_path=None,
        *,
        b_restart_on_expired: bool = False,
        opt_idempotency_key: Optional[str] = None,
        fn_progress: Optional[Any] = None,
    ) -> BlobRef:
        """续传：按 upload_id 或本地恢复记录继续。

        Args:
            opt_upload_id: 会话 ID；与 opt_path 同时给出时以它为准。
            opt_path: 本地文件路径，用于定位恢复记录。
            b_restart_on_expired: 会话已回收时是否重建。
            opt_idempotency_key: 显式幂等键；重建时若等于已回收会话的键会被换掉。
            fn_progress: 进度回调，语义同 upload_file。

        Returns:
            就绪 Blob 的引用。

        Raises:
            SpStateError: 既没有恢复记录，也没有可用的 upload_id 或文件路径。
            SpLocalFileChangedError: 本地文件与记录或会话不一致。
            SpGoneError: 会话已回收（410），且未开启重建。
            SpNotFoundError: 会话不存在（404），且未开启重建。

        Note:
            先 GET 会话，再校验本地文件未变化（大小、mtime、最终 hash），只补传缺失
            分片，最后 complete。

            会话回收后可能返回 410 upload_expired 或 404 not_found，两者默认都向调用方
            传播，不隐式新建；只有 b_restart_on_expired=True 才重建，且重建前核验本地
            文件与恢复记录一致（身份不符失败，不跨文件或项目重建）。重建用新随机幂等
            键：复用旧会话的键会命中它的创建缓存、回放已 EXPIRED 的 upload_id，opt-in
            随即失效且该文件再次卡死。显式传入的键若恰好等于已回收会话的键同样被换掉。

            GET 成功后若分片或 complete 明确返回 410 upload_expired，也按此规则重建；
            每次调用最多重建一次，其它传输错误原样传播。fn_progress 在续传路径上也被
            传输任务用于检查取消请求与更新进度。
        """

        path_file: Optional[Path] = Path(opt_path).expanduser() if opt_path is not None else None
        js_record: Optional[dict] = None
        str_record_key: Optional[str] = None
        # 按 path 命中的记录所指会话用过的幂等键。即使该记录随后因"显式 ID 不是同一
        # 会话"被丢弃，重建也不能用这个键创建——服务端的创建缓存不随会话回收而清除。
        str_recycled_key = ""
        if path_file is not None:
            self._require_regular_file(path_file)
            str_record_key = self.m_store.record_key(
                self.m_str_endpoint, self.m_str_project, self.token_fingerprint, path_file
            )
            js_record = self.m_store.load(str_record_key)
            str_recycled_key = str((js_record or {}).get("idempotency_key") or "")
        if opt_upload_id is None:
            if not js_record:
                raise SpStateError("没有本地恢复记录，续传必须提供 opt_upload_id 或 opt_path")
            opt_upload_id = str(js_record["upload_id"])
        elif js_record is not None and str(js_record.get("upload_id")) != str(opt_upload_id):
            # 显式 upload_id 与按 path 命中的恢复记录不是同一会话：以参数为准，丢弃旧
            # 记录；否则会把旧 upload_id 写回 str_record_key，覆盖正确的会话。
            js_record = None
        if path_file is None:
            js_record = js_record or self.m_store.find_by_upload_id(opt_upload_id)
            if not js_record:
                raise SpStateError(f"缺少本地文件路径：未找到 upload_id={opt_upload_id} 的恢复记录")
            path_file = Path(str(js_record["file_path"]))
            str_record_key = js_record.get("record_key") or self.m_store.record_key(
                self.m_str_endpoint, self.m_str_project, self.token_fingerprint, path_file
            )
            str_recycled_key = str(js_record.get("idempotency_key") or "")

        def restart_expired_upload() -> BlobRef:
            # GET/分片/完成阶段共用同一重建入口；身份校验与新随机键规则保持一致。
            st_now = path_file.stat()
            str_digest, n_size = hash_file(path_file)
            if js_record and not self._record_matches_file(js_record, n_size, str_digest, st_now):
                raise SpLocalFileChangedError(
                    f"本地文件与恢复记录不一致，拒绝跨文件/项目重建: {path_file}")
            logger.warning("上传会话已回收，按请求重建会话: %s", path_file)
            if str_record_key:
                self.m_store.remove(str_record_key)
            str_new_key = self._make_idempotency_key(opt_idempotency_key)
            set_old_keys = {str_recycled_key, str((js_record or {}).get("idempotency_key") or "")}
            if str_new_key in set_old_keys:
                # 复用已回收会话的键会命中它的创建缓存：服务端回放原 201（含已
                # EXPIRED 的 upload_id），随后分片 409、复核会话 410，opt-in 等于没有
                # 生效。
                logger.warning("重建不复用已回收会话的幂等键，改用新随机键: %s", path_file)
                str_new_key = self._make_idempotency_key(None)
            return self.upload_file(path_file, opt_idempotency_key=str_new_key,
                                    b_resume=False, fn_progress=fn_progress)

        try:
            session = self.get_upload(opt_upload_id)
        except (SpGoneError, SpNotFoundError):
            if not b_restart_on_expired:
                raise
            return restart_expired_upload()

        st_now = path_file.stat()
        str_digest, n_size = hash_file(path_file)
        if n_size != session.n_size or str_digest != session.str_sha256:
            raise SpLocalFileChangedError(
                f"本地文件与会话不一致（会话 size={session.n_size} sha256={session.str_sha256}，"
                f"本地 size={n_size} sha256={str_digest}）: {path_file}"
            )
        if js_record and not self._record_matches_file(js_record, n_size, str_digest, st_now):
            raise SpLocalFileChangedError(f"本地文件自上次上传后已变化: {path_file}")

        if str_record_key is None:
            str_record_key = self.m_store.record_key(
                self.m_str_endpoint, self.m_str_project, self.token_fingerprint, path_file
            )
        if not js_record:
            str_key = self._make_idempotency_key(opt_idempotency_key)
            js_record = self._build_record(path_file, n_size, str_digest, st_now, session.str_upload_id, str_key)
        self.m_store.save(str_record_key, js_record)
        try:
            return self._upload_parts_and_complete(path_file, session, st_now, str_record_key,
                                                   fn_progress=fn_progress)
        except SpGoneError as error:
            # GET 200/OPEN 不是传输租约：cv8 分片或装配可在随后明确拒绝到期会话。
            # 不把其它 410/404、冲突、认证或服务失败误判为允许重建的过期。
            if (not b_restart_on_expired or error.opt_status != 410 or
                    error.opt_code != "upload_expired"):
                raise
            # 重建走 b_resume=False，若新会话再次到期则直接传播，不循环重建。
            return restart_expired_upload()

    # ------------------------------------------------------------------
    # 下载
    # ------------------------------------------------------------------

    def head_blob(self, str_blob_id: str) -> BlobRef:
        """HEAD /v1/blobs/{id}：取长度、ETag 与 SHA-256，不下载正文。"""

        return self._head_blob_with_headers(str_blob_id, None)

    def _head_blob_with_headers(
        self,
        str_blob_id: str,
        opt_headers: Optional[dict],
        *,
        b_ai_task_scope: bool = False,
    ) -> BlobRef:
        """HEAD Blob；opt_headers 只由受控调用方构造（AI 任务凭据）。

        Note:
            AI 任务范围显式关闭重试与重定向，并要求服务端返回真实的
            ``X-Content-SHA256``：缺摘要时不能用 ETag 兜底。普通 HEAD 保持原有行为。
        """

        js_request: dict = {"map_headers": opt_headers}
        if b_ai_task_scope:
            js_request["b_retry"] = False
            js_request["b_allow_redirects"] = False
        res = self.m_transport.request("HEAD", f"/v1/blobs/{str_blob_id}", **js_request)
        try:
            str_etag = res.headers.get("ETag")
            opt_sha = res.headers.get("X-Content-SHA256")
            if b_ai_task_scope and not opt_sha:
                # 任务固定摘要校验依赖真实内容摘要；ETag 可能是任意 opaque 值。
                raise SpLocalChecksumError(
                    f"AI 任务 Blob HEAD 缺少 X-Content-SHA256 摘要: {str_blob_id}")
            str_sha = opt_sha or (str_etag or "").strip('"')
            return BlobRef(
                str_blob_id=str_blob_id,
                n_size=int(res.headers.get("Content-Length") or 0),
                str_sha256=str_sha,
                opt_etag=str_etag,
            )
        finally:
            res.close()

    def download_blob(
        self,
        str_blob_id: str,
        dest,
        *,
        b_overwrite: bool = False,
        b_resume: bool = True,
        opt_expected_sha256: Optional[str] = None,
        opt_root_dir=None,
        fn_progress: Optional[Any] = None,
    ) -> DownloadResult:
        """下载 Blob 到 dest。

        Args:
            str_blob_id: Blob ID。
            dest: 目标文件路径。
            b_overwrite: 目标已存在且内容不同时是否覆盖。
            b_resume: 是否复用 .partial 断点。
            opt_expected_sha256: Manifest 记录的摘要，与响应头不一致时报错。
            opt_root_dir: 整包下载的目标根目录，用于符号链接逃逸检查。
            fn_progress: 按收到字节块的回调 fn_progress(n_done, n_total)。

        Returns:
            DownloadResult；目标已是同一份内容、或并发安装同一份内容时
            b_already_present=True。

        Raises:
            SpLocalPathError: 目标是符号链接或目录，或不在 opt_root_dir 内。
            SpLocalChecksumError: Manifest 摘要不符，或下载后大小/摘要不符（丢弃断点）。
            SpDestinationExistsError: 目标已存在且内容不同，且未显式覆盖。
            SpTransportError: 流式读取中途断连或超时（保留断点供续传）。

        Note:
            先写 <dest>.partial 并记录 ETag；续传用 Range + If-Range，服务端返回 200 时
            重置临时文件；长度与 SHA-256 校验通过后才原子安装到目标。"不覆盖"同样约束
            最终安装，下载期间才出现的同名目标不会被替换。

            同一目标路径的整个下载过程由 <目标父>/.sp_client/locks 的跨进程 flock
            串行化：断点文件、摘要计算与安装不可被另一个客户端或进程交错改写，否则会
            出现响应摘要正确、落盘内容却是另一个 Blob 的假成功。
        """

        return self._download_blob_impl(
            str_blob_id,
            dest,
            b_overwrite=b_overwrite,
            b_resume=b_resume,
            opt_expected_sha256=opt_expected_sha256,
            opt_root_dir=opt_root_dir,
            fn_progress=fn_progress,
        )

    def download_ai_task_blob(
        self,
        blob_id: str,
        dest,
        *,
        task_id: str,
        lease_token: str,
        expected_sha256: str,
        root_dir,
    ) -> DownloadResult:
        """按 AI 任务租约读取受任务授权的 Blob（docs/ai-annotation-qc-design.md §2）。

        Args:
            blob_id: 任务清单内固定引用的 Blob ID（32 位小写十六进制）。
            dest: 目标文件路径，必须位于 root_dir 内。
            task_id: 当前 AI 任务 ID；作为 ``X-AI-Task-ID`` 发送。
            lease_token: 领取时下发的租约令牌；作为 ``X-AI-Lease-Token`` 发送。
            expected_sha256: 任务固定的文件摘要（64 位小写十六进制）；必须与服务端
                HEAD 返回的摘要完全一致。
            root_dir: 任务输入根目录；目标路径的符号链接逃逸检查以此为准。

        Returns:
            DownloadResult；断点续传、幂等安装语义与 :meth:`download_blob` 相同。

        Raises:
            ValueError: 任一凭据/摘要格式非法，或 root_dir 缺失/无效；在发出任何网络
                请求前抛出。
            SpLocalPathError: 目标不在 root_dir 内，或是符号链接/目录。
            SpLocalChecksumError: HEAD 缺少真实 X-Content-SHA256、服务端摘要不等于
                expected_sha256，或下载后大小/摘要不符（丢弃断点）。
            SpAuthError: 任务、租约或授权不符（401/403）；不降级为普通 Blob 下载。

        Note:
            请求头只由本方法根据具名参数构造，调用方不能传入任意头，令牌与任务凭据
            不写入日志、异常文本或本地恢复记录。HEAD、首次 GET 与 Range 续传 GET 都
            携带同一组任务头，并显式关闭自动重试与重定向；收到 401/403 直接抛出，
            绝不回退到普通 :meth:`download_blob`。
        """

        _validate_ai_task_blob_inputs(
            blob_id, task_id, lease_token, expected_sha256, root_dir)
        return self._download_blob_impl(
            blob_id,
            dest,
            b_overwrite=False,
            b_resume=True,
            opt_expected_sha256=expected_sha256,
            opt_root_dir=root_dir,
            fn_progress=None,
            opt_task_headers={
                "X-AI-Task-ID": task_id,
                "X-AI-Lease-Token": lease_token,
            },
            b_require_expected_sha256=True,
        )

    @state_module.serialized_download
    def _download_blob_impl(
        self,
        str_blob_id: str,
        dest,
        *,
        b_overwrite: bool,
        b_resume: bool,
        opt_expected_sha256: Optional[str],
        opt_root_dir,
        fn_progress: Optional[Any],
        opt_task_headers: Optional[dict] = None,
        b_require_expected_sha256: bool = False,
    ) -> DownloadResult:
        path_dest = Path(dest).expanduser()
        if opt_root_dir is not None:
            path_root = Path(opt_root_dir).expanduser()
            str_rel = os.path.relpath(str(path_dest), str(path_root))
            if str_rel == ".." or str_rel.startswith(".." + os.sep):
                raise SpLocalPathError(f"目标路径不在目标目录内: {path_dest}")
            path_dest = resolve_target_path(path_root, str_rel.replace(os.sep, "/"), b_create_parent=True)
        else:
            if path_dest.is_symlink():
                raise SpLocalPathError(f"目标文件是符号链接，拒绝写入: {path_dest}")
        # 目标父目录不在此处用 Path.mkdir 创建（会跟随符号链接）：改由 state 层的受管
        # 目录句柄逐组件创建，父目录或叶文件被预置为链接时拒绝，而不是覆盖目录外文件。
        # 普通下载保持可被 head_blob 覆盖的既有顺序；AI 任务读取必须携带任务头。
        if opt_task_headers:
            blob = self._head_blob_with_headers(
                str_blob_id, opt_task_headers, b_ai_task_scope=True)
        else:
            blob = self.head_blob(str_blob_id)
        if opt_expected_sha256:
            if b_require_expected_sha256:
                # 任务固定摘要必须精确命中：服务端缺失摘要也视为不可信，不能用 ETag 兜底。
                if blob.str_sha256 != opt_expected_sha256:
                    raise SpLocalChecksumError(
                        f"Blob 内容与任务固定摘要不一致: {str_blob_id} "
                        f"expected={opt_expected_sha256} server={blob.str_sha256}"
                    )
            elif blob.str_sha256 and opt_expected_sha256 != blob.str_sha256:
                raise SpLocalChecksumError(
                    f"Blob 内容与 Manifest 记录不一致: {str_blob_id} manifest={opt_expected_sha256} server={blob.str_sha256}"
                )
        if path_dest.exists():
            if path_dest.is_dir():
                raise SpLocalPathError(f"目标路径是目录: {path_dest}")
            if not b_overwrite:
                str_local = hash_file(path_dest)[0]
                if str_local == blob.str_sha256:
                    return DownloadResult(
                        str_blob_id=str_blob_id,
                        str_path=str(path_dest),
                        n_size=blob.n_size,
                        str_sha256=blob.str_sha256,
                        b_already_present=True,
                    )
                raise SpDestinationExistsError(
                    f"目标已存在且内容不同（本地 {str_local}，服务端 {blob.str_sha256}）: {path_dest}；"
                    "覆盖需显式指定 b_overwrite=True"
                )

        path_partial, _ = state_module.partial_paths(path_dest)
        # 断点文件的读写/替换/删除都相对受管目录句柄完成：父目录或叶文件被预置为符号
        # 链接时由 state 层抛 SpLocalPathError，不沿链接覆盖目录外文件。
        n_have = state_module.partial_size(path_dest)
        js_prev = state_module.load_partial_state(path_dest) if b_resume else None
        b_can_resume = bool(
            b_resume
            and js_prev
            and blob.opt_etag
            and js_prev.get("blob_id") == str_blob_id
            and js_prev.get("etag") == blob.opt_etag
            and js_prev.get("sha256") == blob.str_sha256
            and 0 < n_have < blob.n_size
        )
        if not b_can_resume:
            n_have = 0
        # 任务头从 HEAD 到首次 GET、再到 Range 续传 GET 全程保持一致。
        map_headers: dict = dict(opt_task_headers) if opt_task_headers else {}
        if n_have:
            map_headers["Range"] = f"bytes={n_have}-"
            map_headers["If-Range"] = str(blob.opt_etag)

        n_from_server = 0
        js_get: dict = {
            "map_headers": map_headers,
            "b_stream": True,
            "n_read_timeout": self.m_n_transfer_read_timeout,
        }
        if opt_task_headers:
            # 任务租约请求不做自动重试、不跟随重定向：避免令牌在会话轮换或跳转后被重放。
            js_get["b_retry"] = False
            js_get["b_allow_redirects"] = False
        with self.m_transport.request(
            "GET",
            f"/v1/blobs/{str_blob_id}",
            **js_get,
        ) as res:
            n_status = int(res.status_code)
            n_start = n_have
            if n_status == 206:
                v_match = _re_content_range.match(res.headers.get("Content-Range") or "")
                n_start = int(v_match.group(1)) if v_match else -1
                if n_start != n_have:
                    # 服务端给的范围与本地已有前缀不对应，只能从头写。
                    n_start = 0
            else:
                n_start = 0
            if n_start == 0:
                n_have = 0
            h_digest = hashlib.sha256()
            if n_have:
                # 以实际断点长度重算 SHA，不依赖未 fsync 的乐观状态长度。
                with state_module.open_partial_reader(path_partial) as h_exist:
                    for by_chunk in iter(lambda: h_exist.read(k_default_chunk_size), b""):
                        h_digest.update(by_chunk)
            state_module.save_partial_state(
                path_dest,
                {
                    "blob_id": str_blob_id,
                    "etag": blob.opt_etag,
                    "sha256": blob.str_sha256,
                    "size": blob.n_size,
                    "endpoint": self.m_str_endpoint,
                    "updated_at": _utc_now(),
                },
            )
            n_written = n_have
            with state_module.open_partial(path_partial, bool(n_have)) as h_out:
                try:
                    for by_chunk in res.iter_content(chunk_size=k_default_chunk_size):
                        if not by_chunk:
                            continue
                        h_out.write(by_chunk)
                        h_digest.update(by_chunk)
                        n_written += len(by_chunk)
                        n_from_server += len(by_chunk)
                        if fn_progress is not None:
                            fn_progress(n_written, blob.n_size)
                except requests.exceptions.RequestException as exc:
                    # 流式读取中途断连或超时：这是可重试的网络错误，必须包装成
                    # SpTransportError，否则调用方的重试分类（b_retryable）失效。已写
                    # 部分是一个合法前缀，保留 .partial 与断点状态供续传。
                    raise SpTransportError(
                        f"下载 {str_blob_id} 过程中网络中断: {type(exc).__name__}",
                        opt_cause=exc,
                    ) from exc
                h_out.flush()
                os.fsync(h_out.fileno())

        str_digest = h_digest.hexdigest()
        if n_written != blob.n_size or str_digest != blob.str_sha256:
            # 内容不可信：丢弃临时文件，避免下次把坏数据当断点继续。
            state_module.discard_partial(path_dest)
            raise SpLocalChecksumError(
                f"下载校验失败: {str_blob_id} 期望 size={blob.n_size} sha256={blob.str_sha256}，"
                f"实际 size={n_written} sha256={str_digest}"
            )
        # 覆盖策略必须贯穿到最终安装：下载开始时目标不存在，不代表结束时仍不存在。
        # 不允许覆盖时由 state 层做原子 no-clobber 安装，冲突以
        # SpDestinationExistsError 出现；此时目标内容若正好是本次下载的内容（并发重复
        # 下载），按幂等成功收尾。
        try:
            state_module.commit_partial(path_dest, b_overwrite=b_overwrite)
        except SpDestinationExistsError:
            if b_overwrite or not _file_has_sha256(path_dest, str_digest):
                raise
            state_module.discard_partial(path_dest)
            return DownloadResult(
                str_blob_id=str_blob_id,
                str_path=str(path_dest),
                n_size=blob.n_size,
                str_sha256=blob.str_sha256,
                b_resumed=bool(n_have),
                b_already_present=True,
                n_bytes_from_server=n_from_server,
            )
        state_module.remove_partial_state(path_dest)
        return DownloadResult(
            str_blob_id=str_blob_id,
            str_path=str(path_dest),
            n_size=blob.n_size,
            str_sha256=blob.str_sha256,
            b_resumed=bool(n_have),
            n_bytes_from_server=n_from_server,
        )

    def download_package(
        self,
        str_package_id: str,
        n_version: int,
        dest_dir,
        *,
        b_overwrite: bool = False,
        b_resume: bool = True,
        n_concurrency: Optional[int] = None,
        fn_progress: Optional[Any] = None,
    ) -> PackageDownloadResult:
        """整包下载：先固定版本、校验全部目标路径，再并发下载。

        Args:
            str_package_id: 项目包 ID。
            n_version: 版本号。
            dest_dir: 目标目录。
            b_overwrite: 已存在的目标文件是否覆盖。
            b_resume: 是否复用断点。
            n_concurrency: 并发下载数；缺省用客户端的 n_max_concurrency。
            fn_progress: 按累计完成字节的回调。

        Returns:
            PackageDownloadResult，含本地 manifest 与完成标记路径。

        Raises:
            SpInvalidRequestError: 版本不是 PUBLISHED，或没有可下载条目。
            SpLocalPathError: 任一目标路径不合法或越界。
            SpPackageDownloadError: 至少一个条目失败；断点保留且不写完成标记。

        Note:
            任一条目失败时保留恢复信息（.partial 与断点状态），并且不写"整包完成"
            标记；全部成功后原子写入本地 manifest 与完成标记。
        """

        info = self.get_version(str_package_id, n_version)
        if info.str_state != "PUBLISHED":
            raise SpInvalidRequestError(
                f"只能下载已发布版本: {str_package_id} v{n_version} state={info.str_state}"
            )
        v_entries = manifest_entries(info.opt_manifest or {})
        if not v_entries:
            raise SpInvalidRequestError(f"版本没有可下载条目: {str_package_id} v{n_version}")
        path_base = Path(dest_dir).expanduser()
        path_base.mkdir(parents=True, exist_ok=True)
        # 目录级锁覆盖“撤销旧完成标记 → 文件改写 → 写新标记”的整个窗口。锁在目标
        # 目录内，跨客户端/跨进程共用；没有它，覆盖下载 A→B 失败时旧 A 的 complete.json
        # 会留下，把实际属于 B 的字节声明成 A 完整。
        with state_module.package_lock(path_base):
            v_targets = plan_target_paths(
                path_base, [str(js_entry["path"]) for js_entry in v_entries])
            path_state = manifest_state_dir(path_base)
            # 第一条目标文件被改写前先撤销旧的整包完成标记；新标记只在全部条目成功
            # 且本地校验通过后由 _write_package_markers 原子写入。严格删除：只容忍标记
            # 确实不存在；unlink/父目录 fsync 失败必须中止，绝不在旧标记仍有效时改写文件。
            state_module.remove_file_strict(path_state / k_local_complete_name)

            n_workers = max(1, int(n_concurrency or self.m_n_max_concurrency))
            v_errors: list[tuple[str, BaseException]] = []
            map_futures = {}
            n_total = sum(int(js_entry.get("size") or 0) for js_entry in v_entries)
            map_last: dict[str, int] = {str(js_entry["path"]): 0 for js_entry in v_entries}
            n_lock = threading.Lock()

            def _entry_progress(str_path: str, n_bytes: int) -> None:
                if fn_progress is None:
                    return
                with n_lock:
                    map_last[str_path] = n_bytes
                    n_done = sum(map_last.values())
                fn_progress(min(n_done, n_total), n_total)

            with ThreadPoolExecutor(max_workers=n_workers, thread_name_prefix="sp_download") as ex:
                for js_entry, path_target in zip(v_entries, v_targets):
                    str_path = str(js_entry["path"])
                    fut = ex.submit(
                        self._download_entry,
                        js_entry,
                        path_target,
                        path_base,
                        b_overwrite=b_overwrite,
                        b_resume=b_resume,
                        fn_progress=(lambda n_bytes, _p=str_path: _entry_progress(_p, n_bytes))
                        if fn_progress is not None
                        else None,
                    )
                    map_futures[fut] = str_path
                for fut_done in as_completed(map_futures):
                    str_rel = map_futures[fut_done]
                    try:
                        fut_done.result()
                    except BaseException as exc:  # 收集全部失败，避免只报第一个
                        v_errors.append((str_rel, exc))
            if v_errors:
                str_detail = "; ".join(f"{str_rel}: {exc}" for str_rel, exc in sorted(v_errors))
                raise SpPackageDownloadError(
                    f"整包下载未完成（{len(v_errors)}/{len(v_entries)} 个文件失败），"
                    f"已保留断点信息且不写完成标记: {str_detail}",
                    v_errors=v_errors,
                )

            path_manifest, path_marker = self._write_package_markers(
                path_base, str_package_id, n_version, info, v_entries, v_targets
            )
        return PackageDownloadResult(
            str_package_id=str_package_id,
            n_version=n_version,
            str_dest_dir=str(path_base),
            v_paths=tuple(str(js_entry["path"]) for js_entry in v_entries),
            opt_manifest_digest=info.opt_manifest_digest,
            opt_manifest_file=str(path_manifest),
            opt_complete_marker=str(path_marker),
        )

    # ------------------------------------------------------------------
    # 数据包与版本
    # ------------------------------------------------------------------

    def create_package(self, *, opt_idempotency_key: Optional[str] = None) -> PackageInfo:
        """POST /v1/packages。"""

        str_key = self._make_idempotency_key(opt_idempotency_key)
        js_res = self.m_transport.request_json(
            "POST", "/v1/packages", opt_json={}, map_headers={"Idempotency-Key": str_key}
        )
        return PackageInfo.from_json(js_res)

    def create_version(
        self,
        str_package_id: str,
        n_expected_parent_version: int,
        opt_note: Optional[str] = None,
        opt_source: Optional[dict] = None,
        *,
        opt_idempotency_key: Optional[str] = None,
    ) -> VersionInfo:
        """创建草稿版本；expected_parent_version=0 表示首个发布。"""

        js_body: dict = {"expected_parent_version": int(n_expected_parent_version)}
        if opt_note is not None:
            js_body["note"] = opt_note
        if opt_source is not None:
            js_body["source"] = {"package_id": str(opt_source["package_id"]), "version": int(opt_source["version"])}
        str_key = self._make_idempotency_key(opt_idempotency_key)
        js_res = self.m_transport.request_json(
            "POST",
            f"/v1/packages/{str_package_id}/versions",
            opt_json=js_body,
            map_headers={"Idempotency-Key": str_key},
        )
        return VersionInfo.from_json(js_res)

    def set_manifest(self, str_package_id: str, n_version: int, js_manifest: dict) -> ManifestResult:
        """PUT .../manifest：完整替换草稿清单，返回规范化 digest。"""

        validate_manifest(js_manifest)
        js_res = self.m_transport.request_json(
            "PUT", f"/v1/packages/{str_package_id}/versions/{int(n_version)}/manifest", opt_json=js_manifest
        )
        return ManifestResult.from_json(js_res)

    def publish_version(
        self,
        str_package_id: str,
        n_version: int,
        str_manifest_digest: str,
        *,
        opt_idempotency_key: Optional[str] = None,
    ) -> PublishResult:
        """POST .../publish；重试必须复用同一 Idempotency-Key。"""

        str_key = self._make_idempotency_key(opt_idempotency_key)
        js_res = self.m_transport.request_json(
            "POST",
            f"/v1/packages/{str_package_id}/versions/{int(n_version)}/publish",
            opt_json={"manifest_digest": str(str_manifest_digest)},
            map_headers={"Idempotency-Key": str_key},
        )
        return PublishResult.from_json(js_res)

    def get_version(self, str_package_id: str, n_version: int) -> VersionInfo:
        """GET .../versions/{version}：固定版本号读取，不依赖 latest。"""

        js_res = self.m_transport.request_json(
            "GET", f"/v1/packages/{str_package_id}/versions/{int(n_version)}"
        )
        return VersionInfo.from_json(js_res)

    def reserve_feedback_raw(self, js_request: dict, *,
                             opt_idempotency_key: Optional[str] = None) -> dict:
        """POST /v1/feedback/episodes/reserve：复制预留/接管已发布旧包。

        返回服务端固定的包、草稿版本、规范原始路径与发布意图；同一身份同字节在
        不同 state-dir、重启与幂等 TTL 到期后仍返回同一 pin，同身份异字节返回 409。
        调用方不得在失败时回退到通用 create_package。
        """

        map_headers = {}
        if opt_idempotency_key:
            map_headers["Idempotency-Key"] = str(opt_idempotency_key)
        return self.m_transport.request_json(
            "POST", "/v1/feedback/episodes/reserve",
            opt_json=js_request, map_headers=map_headers,
        )

    def list_annotation_reviews(self, str_package_id: str, n_episode: int,
                                n_limit: int = 200) -> list:
        """拉取某个 episode 的全部审核记录，按 review_seq 升序。

        Note:
            QC Worker 经此读取并导出 QC 包快照；分页游标遍历取全量，游标重复或超过
            10000 页即报错，不返回不完整列表。
        """
        v_items: list = []
        str_cursor: Optional[str] = None
        set_seen_cursors: set[str] = set()
        n_page_count = 0
        while True:
            n_page_count += 1
            if n_page_count > 10000:
                raise SpLocalError("审核记录分页超过保护上限，列表不完整")
            str_path = (
                f"/v1/packages/{str_package_id}/annotation/episodes/{int(n_episode)}"
                f"/reviews?limit={int(n_limit)}"
            )
            if str_cursor:
                str_path += f"&cursor={str_cursor}"
            js_res = self.m_transport.request_json("GET", str_path)
            v_items.extend(js_res.get("items") or [])
            str_cursor = js_res.get("next_cursor")
            if not str_cursor:
                break
            if str_cursor in set_seen_cursors:
                raise SpLocalError("审核记录分页游标重复，列表不完整")
            set_seen_cursors.add(str_cursor)
        return v_items

    def list_annotation_episodes(self, str_package_id: str, n_limit: int = 200) -> list:
        """列出标注状态（含未领取者），按 episode_index 升序。

        Note:
            审核队列与抽检分层都以此为数据源；分页游标遍历取全量，游标重复或超过
            10000 页即报错。
        """
        v_items: list = []
        str_cursor: Optional[str] = None
        set_seen_cursors: set[str] = set()
        n_page_count = 0
        while True:
            n_page_count += 1
            if n_page_count > 10000:
                raise SpLocalError("Episode 分页超过保护上限，列表不完整")
            str_path = (f"/v1/packages/{str_package_id}/annotation/episodes?limit="
                        f"{int(n_limit)}")
            if str_cursor:
                str_path += f"&cursor={str_cursor}"
            js_res = self.m_transport.request_json("GET", str_path)
            v_items.extend(js_res.get("items") or [])
            str_cursor = js_res.get("next_cursor")
            if not str_cursor:
                break
            if str_cursor in set_seen_cursors:
                raise SpLocalError("Episode 分页游标重复，列表不完整")
            set_seen_cursors.add(str_cursor)
        return v_items

    def delete_version(self, str_package_id: str, n_version: int) -> None:
        """DELETE .../versions/{version}；重复删除同样返回成功。"""

        res = self.m_transport.request(
            "DELETE", f"/v1/packages/{str_package_id}/versions/{int(n_version)}"
        )
        res.close()

    def list_packages(
        self,
        *,
        str_device: Optional[str] = None,
        str_task: Optional[str] = None,
        str_from: Optional[str] = None,
        str_to: Optional[str] = None,
        map_tags: Optional[dict] = None,
        n_limit: int = k_default_list_limit,
        opt_cursor: Optional[str] = None,
    ) -> PackagePage:
        """GET /v1/packages：过滤 + 游标分页，返回 items 与 next_cursor。

        Raises:
            ValueError: limit 超出 1..200。
        """

        if not k_min_list_limit <= int(n_limit) <= k_max_list_limit:
            raise ValueError(f"limit 必须在 {k_min_list_limit}..{k_max_list_limit} 之间")
        map_params: dict = {}
        if str_device is not None:
            map_params["device"] = str_device
        if str_task is not None:
            map_params["task"] = str_task
        if str_from is not None:
            map_params["from"] = str_from
        if str_to is not None:
            map_params["to"] = str_to
        for str_key, str_value in (map_tags or {}).items():
            map_params[f"tags.{str_key}"] = str_value
        map_params["limit"] = int(n_limit)
        if opt_cursor:
            map_params["cursor"] = opt_cursor
        js_res = self.m_transport.request_json("GET", "/v1/packages", opt_params=map_params)
        return PackagePage.from_json(js_res)

    # ------------------------------------------------------------------
    # 内部实现
    # ------------------------------------------------------------------

    def _require_regular_file(self, path_file: Path) -> None:
        """确认路径是普通文件。

        Raises:
            SpLocalPathError: 文件不存在、是符号链接，或不是普通文件。
        """

        if not path_file.exists():
            raise SpLocalPathError(f"本地文件不存在: {path_file}")
        if path_file.is_symlink():
            raise SpLocalPathError(f"拒绝上传符号链接: {path_file}")
        if not path_file.is_file():
            raise SpLocalPathError(f"不是普通文件: {path_file}")

    def _make_idempotency_key(self, opt_idempotency_key: Optional[str]) -> str:
        """校验并返回幂等键；缺省时生成随机键。

        Raises:
            ValueError: 键不是 1–128 个可打印 ASCII 字符。
        """

        str_key = opt_idempotency_key or uuid.uuid4().hex
        if not _re_idempotency_key.match(str_key):
            raise ValueError("Idempotency-Key 必须是 1–128 个可打印 ASCII 字符")
        return str_key

    def _derive_batch_key(self, str_base_key: str, n_index: int) -> str:
        """upload_files 按文件序号派生键。

        Returns:
            派生键；base 未超限时为 "<base>-<index>"，否则为固定长度的摘要形式。

        Note:
            直接拼 f"{base}-{index}" 在 base 接近 128 字符时会超过服务端 1–128 的上限
            （400）；固定长度派生（sp-upload- + SHA256(base + NUL + decimal(index))）
            保持 74 字符且无截断碰撞。未超限的旧格式保持不变，以保留既有重放。
        """

        str_plain = f"{str_base_key}-{n_index}"
        if len(str_plain) <= k_max_idempotency_key_len:
            return str_plain
        str_seed = f"{str_base_key}\x00{n_index}"
        return "sp-upload-" + hashlib.sha256(str_seed.encode("utf-8")).hexdigest()

    def _build_record(
        self,
        path_file: Path,
        n_size: int,
        str_digest: str,
        st_file: os.stat_result,
        str_upload_id: str,
        str_key: str,
    ) -> dict:
        """构造恢复记录；只保存指纹，不保存令牌本身。"""

        return {
            "endpoint": self.m_str_endpoint,
            "project": self.m_str_project,
            "token_fingerprint": self.token_fingerprint,
            "file_path": str(path_file),
            "file_size": int(n_size),
            "file_mtime_ns": int(st_file.st_mtime_ns),
            "file_sha256": str_digest,
            "upload_id": str_upload_id,
            "idempotency_key": str_key,
            "created_at": _utc_now(),
        }

    def _record_matches_file(
        self,
        js_record: dict,
        n_size: int,
        str_digest: str,
        st_file: os.stat_result,
    ) -> bool:
        """恢复前必须确认本地文件没有变化：大小、mtime 与最终 hash 三者一致。"""

        return (
            js_record.get("endpoint") == self.m_str_endpoint
            and js_record.get("project", "") == self.m_str_project
            and js_record.get("token_fingerprint", "") == self.token_fingerprint
            and int(js_record.get("file_size", -1)) == int(n_size)
            and int(js_record.get("file_mtime_ns", -1)) == int(st_file.st_mtime_ns)
            and js_record.get("file_sha256") == str_digest
        )

    def _resume_with_record(
        self,
        path_file: Path,
        js_record: dict,
        st_file: os.stat_result,
        str_record_key: str,
        fn_progress: Optional[Any] = None,
    ) -> BlobRef:
        """按恢复记录续传：先取会话，再核对大小与摘要后补传。

        Raises:
            SpLocalFileChangedError: 记录与会话的 size 或 sha256 不一致。
        """

        session = self.get_upload(str(js_record["upload_id"]))
        if session.n_size != int(js_record["file_size"]) or session.str_sha256 != js_record["file_sha256"]:
            raise SpLocalFileChangedError(f"本地恢复记录与会话不一致: {path_file}")
        return self._upload_parts_and_complete(path_file, session, st_file, str_record_key,
                                               fn_progress=fn_progress)

    def _upload_parts_and_complete(
        self,
        path_file: Path,
        session: UploadSession,
        st_before: os.stat_result,
        str_record_key: str,
        fn_progress: Optional[Any] = None,
    ) -> BlobRef:
        """只补传缺失分片（顺序、单文件串行），再 complete 并校验最终 hash。

        Returns:
            就绪 Blob 的引用；会话已完成时直接返回并清理恢复记录。

        Raises:
            SpChecksumMismatchError: 服务端完成的 Blob 与会话声明不一致。
            SpLocalFileChangedError: 源文件在上传过程中变化。

        Note:
            分片 409 后先读当前状态再决策：幂等重放返回的创建结果停留在 OPEN，而服务端
            会话可能已经 COMPLETE，这不是可盲目重试的冲突。
        """

        def _report(n_done: int) -> None:
            if fn_progress is not None:
                fn_progress(min(n_done, session.n_size), session.n_size)

        set_have = session.set_of_part_numbers()
        if session.b_complete:
            blob = BlobRef(
                str_blob_id=session.str_blob_id, n_size=session.n_size, str_sha256=session.str_sha256
            )
            self.m_store.remove(str_record_key)
            _report(session.n_size)
            return blob
        n_done = sum(
            min(session.n_part_size, session.n_size - n_number * session.n_part_size)
            for n_number in set_have
            if n_number < session.n_part_count
        )
        _report(n_done)
        n_count = session.n_part_count
        for n_number in range(n_count):
            if n_number in set_have:
                continue
            n_offset = n_number * session.n_part_size
            n_length = min(session.n_part_size, session.n_size - n_offset)
            try:
                self._put_part_from_file(session, n_number, path_file, n_offset, n_length)
            except SpConflictError:
                # 409 后先读当前状态再决策：幂等重放返回的创建结果停留在 OPEN，而
                # 服务端会话可能已经 COMPLETE；这不是可盲目重试的冲突。
                session_now = self.get_upload(session.str_upload_id)
                if session_now.b_complete:
                    blob = self.complete_upload(session.str_upload_id)
                    self.m_store.remove(str_record_key)
                    return blob
                raise
            n_done += n_length
            _report(n_done)
            self._check_source_unchanged(path_file, st_before)
        self._check_source_unchanged(path_file, st_before)
        blob = self.complete_upload(session.str_upload_id)
        if blob.n_size != session.n_size or blob.str_sha256 != session.str_sha256:
            raise SpChecksumMismatchError(
                f"服务端完成的 Blob 与会话声明不一致: blob={blob.str_sha256}/{blob.n_size} "
                f"session={session.str_sha256}/{session.n_size}"
            )
        self.m_store.remove(str_record_key)
        return blob

    def _put_part_from_file(
        self,
        session: UploadSession,
        n_number: int,
        path_file: Path,
        n_offset: int,
        n_length: int,
    ) -> None:
        """计算分片摘要并上传；每次尝试都重建请求体。"""

        str_digest = hash_file_slice(path_file, n_offset, n_length)
        # 每次尝试都重建请求体：重试不能重复发送已被消费的流。
        self.put_part(
            session.str_upload_id,
            n_number,
            lambda: make_bounded_reader(path_file, n_offset, n_length),
            str_digest,
        )

    def _check_source_unchanged(self, path_file: Path, st_before: os.stat_result) -> None:
        """源文件大小或 mtime 变化即拒绝继续。

        Raises:
            SpLocalFileChangedError: 大小或 mtime_ns 与上传开始时不同。
        """

        st_now = path_file.stat()
        if int(st_now.st_size) != int(st_before.st_size) or int(st_now.st_mtime_ns) != int(st_before.st_mtime_ns):
            raise SpLocalFileChangedError(
                f"源文件在上传过程中发生变化: {path_file}（size {st_before.st_size}->{st_now.st_size}）"
            )

    def _download_entry(
        self,
        js_entry: dict,
        path_target: Path,
        path_root: Path,
        *,
        b_overwrite: bool,
        b_resume: bool,
        fn_progress: Optional[Any] = None,
    ) -> DownloadResult:
        """单条目下载：写入前按目标根目录再校验一次，防止中途出现符号链接。"""

        return self.download_blob(
            str(js_entry["blob_id"]),
            path_target,
            b_overwrite=b_overwrite,
            b_resume=b_resume,
            opt_expected_sha256=js_entry.get("sha256"),
            opt_root_dir=path_root,
            fn_progress=fn_progress,
        )

    def _write_package_markers(
        self,
        path_base: Path,
        str_package_id: str,
        n_version: int,
        info: VersionInfo,
        v_entries: list[dict],
        v_targets: list[Path],
    ) -> tuple[Path, Path]:
        """全部文件成功后才写本地 manifest 与完成标记（原子 replace）。

        Returns:
            (本地 manifest 路径, 完成标记路径)。

        Raises:
            SpLocalChecksumError: 本地文件与清单的 size 或 sha256 不符。

        Note:
            写完成标记前逐条比对本地文件：下游依据 complete.json 信任这份数据，文件被
            换掉或截断却标成完成，错误会一路传播。
        """

        path_dir = manifest_state_dir(path_base)
        # 不在此处 Path.mkdir（会跟随符号链接）；atomic_write_json 经受管目录句柄创建。
        v_local_entries = []
        for js_entry, path_target in zip(v_entries, v_targets):
            str_local_sha, n_local_size = hash_file(path_target)
            str_want_sha = js_entry.get("sha256")
            n_want_size = js_entry.get("size")
            if (str_want_sha is not None and str_local_sha != str_want_sha) or (
                n_want_size is not None and n_local_size != int(n_want_size)
            ):
                raise SpLocalChecksumError(
                    f"整包完成前校验失败: {js_entry['path']} "
                    f"期望 size={n_want_size} sha256={str_want_sha}，"
                    f"实际 size={n_local_size} sha256={str_local_sha}"
                )
            v_local_entries.append(
                {
                    "path": js_entry["path"],
                    "role": js_entry["role"],
                    "blob_id": js_entry["blob_id"],
                    "size": js_entry.get("size"),
                    "sha256": js_entry.get("sha256"),
                    "local_size": n_local_size,
                    "local_sha256": str_local_sha,
                }
            )
        js_manifest = {
            "package_id": str_package_id,
            "version": int(n_version),
            "state": info.str_state,
            "manifest_digest": info.opt_manifest_digest,
            "downloaded_at": _utc_now(),
            "metadata": (info.opt_manifest or {}).get("metadata"),
            "entries": v_local_entries,
        }
        path_manifest = path_dir / k_local_manifest_name
        atomic_write_json(path_manifest, js_manifest)
        js_marker = {
            "package_id": str_package_id,
            "version": int(n_version),
            "manifest_digest": info.opt_manifest_digest,
            "entry_count": len(v_local_entries),
            "completed_at": _utc_now(),
            "manifest_file": f"{path_dir.name}/{k_local_manifest_name}",
        }
        path_marker = path_dir / k_local_complete_name
        atomic_write_json(path_marker, js_marker)
        fsync_dir(path_dir)
        fsync_dir(path_base)
        return path_manifest, path_marker
