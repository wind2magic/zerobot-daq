"""Storage Platform Python 客户端 SDK。

- 公开能力见 docs/store-design.md §7：upload_file、resume_upload、download_blob、
  create_package、create_version、set_manifest、publish_version、list_packages、
  download_package。
- 显式客户端（推荐）：StorageClient(endpoint, token)，可控制并发、超时与状态目录。
- 模块级函数：不传 client 时按 SP_ENDPOINT / SP_TOKEN / SP_PROJECT /
  SP_CLIENT_STATE_DIR 构造并缓存默认客户端。
- 令牌只从构造参数或环境变量读取，不写入本地恢复记录，不写日志。
"""

from __future__ import annotations

import os
import threading
from typing import Any, Optional

from . import errors, manifest, models, paths, retry, state
from .client import StorageClient, k_default_concurrency, k_default_list_limit, k_max_list_limit
from .errors import (
    SpApiError,
    SpAuthError,
    SpChecksumMismatchError,
    SpConcurrencyLimitError,
    SpConflictError,
    SpDestinationExistsError,
    SpError,
    SpGoneError,
    SpInsufficientStorageError,
    SpInvalidManifestError,
    SpLegacyTokenDisabledError,
    SpProjectForbiddenError,
    SpSessionExpiredError,
    SpInvalidRequestError,
    SpLocalChecksumError,
    SpLocalError,
    SpLocalFileChangedError,
    SpLocalPathError,
    SpNodeNotMemberError,
    SpNotFoundError,
    SpPackageDownloadError,
    SpRangeNotSatisfiableError,
    SpRedirectError,
    SpRequestTooLargeError,
    SpServerError,
    SpStateError,
    SpTransportError,
    SpUnavailableError,
)
from .hashing import hash_bytes, hash_file, hash_file_parts, hash_file_slice
from .lineage import LineageClient
from .manifest import build_manifest, validate_manifest
from .models import (
    BlobRef,
    DownloadResult,
    ManifestResult,
    PackageDownloadResult,
    PackageInfo,
    PackagePage,
    PackageSummary,
    PartInfo,
    PublishResult,
    UploadSession,
    VersionInfo,
)
from .retry import RetryPolicy, is_retryable_error, is_retryable_status, parse_retry_after
from .transport import Transport

__version__ = "0.1.0"

_mtx_default = threading.Lock()
_map_default_clients: dict = {}


def default_client() -> StorageClient:
    """按环境变量构造默认客户端，并按四个变量缓存。

    Returns:
        进程内共享的 StorageClient 实例。

    Note:
        缓存键是 (endpoint, token, project, state_dir)；任一变量变化都会得到新实例。
        构造在模块锁内完成，多线程首次调用不会重复创建。
    """

    str_key = (
        os.environ.get("SP_ENDPOINT", ""),
        os.environ.get("SP_TOKEN") or os.environ.get("SP_API_TOKEN") or "",
        os.environ.get("SP_PROJECT", ""),
        os.environ.get("SP_CLIENT_STATE_DIR", ""),
    )
    with _mtx_default:
        client = _map_default_clients.get(str_key)
        if client is None:
            client = StorageClient(str_key[0], str_key[1] or None)
            _map_default_clients[str_key] = client
        return client


def _resolve_client(opt_client: Optional[StorageClient]) -> StorageClient:
    """返回显式传入的客户端；为 None 时取默认客户端。"""

    return opt_client if opt_client is not None else default_client()


# ---------------------------------------------------------------------------
# 模块级便捷函数：与 StorageClient 的同名方法一一对应。
# ---------------------------------------------------------------------------


def upload_file(path, *, client: Optional[StorageClient] = None, **kwargs: Any) -> BlobRef:
    return _resolve_client(client).upload_file(path, **kwargs)


def upload_files(v_paths, *, client: Optional[StorageClient] = None, **kwargs: Any) -> list:
    return _resolve_client(client).upload_files(v_paths, **kwargs)


def resume_upload(
    opt_upload_id: Optional[str] = None,
    opt_path=None,
    *,
    client: Optional[StorageClient] = None,
    **kwargs: Any,
) -> BlobRef:
    return _resolve_client(client).resume_upload(opt_upload_id, opt_path, **kwargs)


def download_blob(str_blob_id: str, dest, *, client: Optional[StorageClient] = None, **kwargs: Any) -> DownloadResult:
    return _resolve_client(client).download_blob(str_blob_id, dest, **kwargs)


def create_package(*, client: Optional[StorageClient] = None, **kwargs: Any) -> PackageInfo:
    return _resolve_client(client).create_package(**kwargs)


def create_version(
    str_package_id: str,
    n_expected_parent_version: int,
    opt_note: Optional[str] = None,
    opt_source: Optional[dict] = None,
    *,
    client: Optional[StorageClient] = None,
    **kwargs: Any,
) -> VersionInfo:
    return _resolve_client(client).create_version(
        str_package_id, n_expected_parent_version, opt_note, opt_source, **kwargs
    )


def set_manifest(
    str_package_id: str,
    n_version: int,
    js_manifest: dict,
    *,
    client: Optional[StorageClient] = None,
) -> ManifestResult:
    return _resolve_client(client).set_manifest(str_package_id, n_version, js_manifest)


def publish_version(
    str_package_id: str,
    n_version: int,
    str_manifest_digest: str,
    *,
    client: Optional[StorageClient] = None,
    **kwargs: Any,
) -> PublishResult:
    return _resolve_client(client).publish_version(str_package_id, n_version, str_manifest_digest, **kwargs)


def list_packages(*, client: Optional[StorageClient] = None, **kwargs: Any) -> PackagePage:
    return _resolve_client(client).list_packages(**kwargs)


def download_package(
    str_package_id: str,
    n_version: int,
    dest_dir,
    *,
    client: Optional[StorageClient] = None,
    **kwargs: Any,
) -> PackageDownloadResult:
    return _resolve_client(client).download_package(str_package_id, n_version, dest_dir, **kwargs)


__all__ = [
    "__version__",
    "StorageClient",
    "LineageClient",
    "Transport",
    "RetryPolicy",
    "default_client",
    "upload_file",
    "upload_files",
    "resume_upload",
    "download_blob",
    "create_package",
    "create_version",
    "set_manifest",
    "publish_version",
    "list_packages",
    "download_package",
    "is_retryable_status",
    "is_retryable_error",
    "parse_retry_after",
    "hash_bytes",
    "hash_file",
    "hash_file_parts",
    "hash_file_slice",
    "build_manifest",
    "validate_manifest",
    "BlobRef",
    "DownloadResult",
    "ManifestResult",
    "PackageDownloadResult",
    "PackageInfo",
    "PackagePage",
    "PackageSummary",
    "PartInfo",
    "PublishResult",
    "UploadSession",
    "VersionInfo",
    "SpError",
    "SpApiError",
    "SpTransportError",
    "SpAuthError",
    "SpSessionExpiredError",
    "SpProjectForbiddenError",
    "SpLegacyTokenDisabledError",
    "SpNotFoundError",
    "SpConflictError",
    "SpGoneError",
    "SpInvalidRequestError",
    "SpRequestTooLargeError",
    "SpRangeNotSatisfiableError",
    "SpChecksumMismatchError",
    "SpInvalidManifestError",
    "SpConcurrencyLimitError",
    "SpServerError",
    "SpUnavailableError",
    "SpNodeNotMemberError",
    "SpInsufficientStorageError",
    "SpRedirectError",
    "SpLocalError",
    "SpLocalPathError",
    "SpLocalFileChangedError",
    "SpLocalChecksumError",
    "SpDestinationExistsError",
    "SpStateError",
    "SpPackageDownloadError",
    "errors",
    "manifest",
    "models",
    "paths",
    "retry",
    "state",
    "k_default_concurrency",
    "k_default_list_limit",
    "k_max_list_limit",
]
