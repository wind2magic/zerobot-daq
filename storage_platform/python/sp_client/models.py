"""响应模型：字段名与 docs/api.md 的线上字段严格对应。

- 全部为 frozen dataclass，构造后不可变。
- opt_ 前缀为可缺省字段，v_ 前缀为列表或元组，n_ 前缀为整数。
- from_json 里的必需字段用下标取值，缺失即 KeyError；可选字段缺省为 None 或空集合。
"""

from __future__ import annotations

from dataclasses import dataclass, field
from typing import Any, Optional


@dataclass(frozen=True)
class PartInfo:
    """已完成的分片记录。"""

    n_number: int
    n_size: int
    str_sha256: str

    @classmethod
    def from_json(cls, js_part: dict) -> "PartInfo":
        return cls(
            n_number=int(js_part["number"]),
            n_size=int(js_part["size"]),
            str_sha256=str(js_part["sha256"]),
        )


@dataclass(frozen=True)
class BlobRef:
    """就绪 Blob 的引用；opt_etag 仅来自响应头。"""

    str_blob_id: str
    n_size: int
    str_sha256: str
    opt_etag: Optional[str] = None

    def to_dict(self) -> dict:
        return {"blob_id": self.str_blob_id, "size": self.n_size, "sha256": self.str_sha256}


@dataclass(frozen=True)
class UploadSession:
    """上传会话状态。"""

    str_upload_id: str
    str_blob_id: str
    n_size: int
    str_sha256: str
    n_part_size: int
    str_state: str
    opt_expires_at: Optional[str] = None
    opt_completed_at: Optional[str] = None
    v_parts: tuple[PartInfo, ...] = ()

    @property
    def n_part_count(self) -> int:
        """按会话固定的分片大小推导分片总数；零字节文件为 0。"""

        if self.n_size <= 0 or self.n_part_size <= 0:
            return 0
        return (self.n_size + self.n_part_size - 1) // self.n_part_size

    @property
    def b_complete(self) -> bool:
        return self.str_state == "COMPLETE"

    def set_of_part_numbers(self) -> set:
        """返回已完成分片号的集合。"""

        return {part.n_number for part in self.v_parts}

    @classmethod
    def from_json(cls, js_body: dict) -> "UploadSession":
        v_parts = tuple(PartInfo.from_json(js_part) for js_part in js_body.get("parts") or ())
        return cls(
            str_upload_id=str(js_body["upload_id"]),
            str_blob_id=str(js_body["blob_id"]),
            n_size=int(js_body["size"]),
            str_sha256=str(js_body["sha256"]),
            n_part_size=int(js_body["part_size"]),
            str_state=str(js_body["state"]),
            opt_expires_at=js_body.get("expires_at"),
            opt_completed_at=js_body.get("completed_at"),
            v_parts=v_parts,
        )


@dataclass(frozen=True)
class PackageInfo:
    """项目包摘要：package_id 与最新版本号。"""

    str_package_id: str
    n_latest_version: int
    opt_created_at: Optional[str] = None

    @classmethod
    def from_json(cls, js_body: dict) -> "PackageInfo":
        return cls(
            str_package_id=str(js_body["package_id"]),
            n_latest_version=int(js_body.get("latest_version") or 0),
            opt_created_at=js_body.get("created_at"),
        )


@dataclass(frozen=True)
class VersionInfo:
    """版本详情。

    Note:
        opt_manifest 是服务端返回的完整 Manifest，条目已带 size 与 sha256。
    """

    str_package_id: str
    n_version: int
    str_state: str
    n_expected_parent_version: int = 0
    opt_latest_version: Optional[int] = None
    opt_note: Optional[str] = None
    opt_source: Optional[dict] = None
    opt_manifest_digest: Optional[str] = None
    opt_created_at: Optional[str] = None
    opt_published_at: Optional[str] = None
    opt_manifest: Optional[dict] = None

    @classmethod
    def from_json(cls, js_body: dict) -> "VersionInfo":
        return cls(
            str_package_id=str(js_body["package_id"]),
            n_version=int(js_body["version"]),
            str_state=str(js_body.get("state") or ""),
            n_expected_parent_version=int(js_body.get("expected_parent_version") or 0),
            opt_latest_version=js_body.get("latest_version"),
            opt_note=js_body.get("note"),
            opt_source=js_body.get("source"),
            opt_manifest_digest=js_body.get("manifest_digest"),
            opt_created_at=js_body.get("created_at"),
            opt_published_at=js_body.get("published_at"),
            opt_manifest=js_body.get("manifest"),
        )

    def entries(self) -> list[dict]:
        if not isinstance(self.opt_manifest, dict):
            return []
        return list(self.opt_manifest.get("entries") or ())


@dataclass(frozen=True)
class ManifestResult:
    """set_manifest 的结果：版本状态、清单摘要与条目数。"""

    str_package_id: str
    n_version: int
    str_state: str
    str_manifest_digest: str
    n_entry_count: int

    @classmethod
    def from_json(cls, js_body: dict) -> "ManifestResult":
        return cls(
            str_package_id=str(js_body["package_id"]),
            n_version=int(js_body["version"]),
            str_state=str(js_body.get("state") or ""),
            str_manifest_digest=str(js_body["manifest_digest"]),
            n_entry_count=int(js_body.get("entry_count") or 0),
        )


@dataclass(frozen=True)
class PublishResult:
    """publish 的结果：版本状态与最新版本号。"""

    str_package_id: str
    n_version: int
    str_state: str
    n_latest_version: int
    opt_published_at: Optional[str] = None

    @classmethod
    def from_json(cls, js_body: dict) -> "PublishResult":
        return cls(
            str_package_id=str(js_body["package_id"]),
            n_version=int(js_body["version"]),
            str_state=str(js_body.get("state") or ""),
            n_latest_version=int(js_body.get("latest_version") or 0),
            opt_published_at=js_body.get("published_at"),
        )


@dataclass(frozen=True)
class PackageSummary:
    """GET /v1/packages 的单项。

    Note:
        n_version 与 n_latest_version 可能不同。
    """

    str_package_id: str
    n_version: int
    n_latest_version: int
    opt_device: Optional[str] = None
    opt_task: Optional[str] = None
    opt_captured_at: Optional[str] = None
    map_tags: dict = field(default_factory=dict)
    opt_published_at: Optional[str] = None

    @classmethod
    def from_json(cls, js_body: dict) -> "PackageSummary":
        return cls(
            str_package_id=str(js_body["package_id"]),
            n_version=int(js_body["version"]),
            n_latest_version=int(js_body["latest_version"]),
            opt_device=js_body.get("device"),
            opt_task=js_body.get("task"),
            opt_captured_at=js_body.get("captured_at"),
            map_tags=dict(js_body.get("tags") or {}),
            opt_published_at=js_body.get("published_at"),
        )


@dataclass(frozen=True)
class PackagePage:
    """GET /v1/packages 的一页：items 与下一页游标。"""

    v_items: tuple[PackageSummary, ...]
    opt_next_cursor: Optional[str] = None

    @classmethod
    def from_json(cls, js_body: dict) -> "PackagePage":
        return cls(
            v_items=tuple(PackageSummary.from_json(js_item) for js_item in js_body.get("items") or ()),
            opt_next_cursor=js_body.get("next_cursor"),
        )


@dataclass(frozen=True)
class DownloadResult:
    """单个 Blob 的下载结果：落盘路径、大小、摘要与恢复信息。"""

    str_blob_id: str
    str_path: str
    n_size: int
    str_sha256: str
    b_resumed: bool = False
    b_already_present: bool = False
    n_bytes_from_server: int = 0

    def to_dict(self) -> dict:
        return {
            "blob_id": self.str_blob_id,
            "path": self.str_path,
            "size": self.n_size,
            "sha256": self.str_sha256,
            "resumed": self.b_resumed,
            "already_present": self.b_already_present,
            "bytes_from_server": self.n_bytes_from_server,
        }


@dataclass(frozen=True)
class PackageDownloadResult:
    """整包下载结果：目标目录、写入路径与本地完成标记。"""

    str_package_id: str
    n_version: int
    str_dest_dir: str
    v_paths: tuple[str, ...]
    opt_manifest_digest: Optional[str] = None
    opt_manifest_file: Optional[str] = None
    opt_complete_marker: Optional[str] = None

    def to_dict(self) -> dict:
        return {
            "package_id": self.str_package_id,
            "version": self.n_version,
            "dest_dir": self.str_dest_dir,
            "paths": list(self.v_paths),
            "manifest_digest": self.opt_manifest_digest,
            "manifest_file": self.opt_manifest_file,
            "complete_marker": self.opt_complete_marker,
        }


def to_jsonable(js_value: Any) -> Any:
    """把模型或容器递归转换为可序列化的普通对象。"""

    if hasattr(js_value, "to_dict"):
        return js_value.to_dict()
    if isinstance(js_value, (list, tuple)):
        return [to_jsonable(js_item) for js_item in js_value]
    if isinstance(js_value, dict):
        return {str(js_key): to_jsonable(js_item) for js_key, js_item in js_value.items()}
    return js_value