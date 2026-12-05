"""SHA-256 计算工具：全程按固定大小缓冲流式处理。

- 内存占用与文件大小无关，默认缓冲 1 MiB（k_default_chunk_size）。
- 整文件摘要与分片摘要必须来自同一次读取（hash_file_parts），否则源文件变化会让两者
  不一致。
- 摘要一律为 64 位小写十六进制。
"""

from __future__ import annotations

import hashlib
from pathlib import Path
from typing import BinaryIO

k_default_chunk_size = 1 << 20  # 1 MiB


def hash_bytes(by_data: bytes) -> str:
    """返回字节串的 64 位小写十六进制 SHA-256。"""

    return hashlib.sha256(by_data).hexdigest()


def hash_text(str_text: str) -> str:
    """返回 UTF-8 编码后的 SHA-256。"""

    return hash_bytes(str_text.encode("utf-8"))


def hash_stream(h_stream: BinaryIO, n_chunk_size: int = k_default_chunk_size) -> tuple[str, int]:
    """流式计算 (sha256, size)。

    Args:
        h_stream: 可读二进制流；从当前位置读到 EOF。
        n_chunk_size: 每次读取字节数。

    Returns:
        (64 位小写十六进制摘要, 总字节数)。

    Raises:
        ValueError: n_chunk_size 不为正。
    """

    if n_chunk_size <= 0:
        raise ValueError("n_chunk_size 必须为正")
    h_digest = hashlib.sha256()
    n_size = 0
    while True:
        by_chunk = h_stream.read(n_chunk_size)
        if not by_chunk:
            break
        h_digest.update(by_chunk)
        n_size += len(by_chunk)
    return h_digest.hexdigest(), n_size


def hash_file(path_file, n_chunk_size: int = k_default_chunk_size) -> tuple[str, int]:
    """分块计算文件 (sha256, size)。"""

    with open(Path(path_file), "rb") as h_file:
        return hash_stream(h_file, n_chunk_size)


def hash_file_slice(path_file, n_offset: int, n_length: int, n_chunk_size: int = k_default_chunk_size) -> str:
    """计算文件某区间的 SHA-256，供分片上传的 X-Content-SHA256 使用。

    Args:
        path_file: 源文件。
        n_offset: 起始偏移（字节）。
        n_length: 区间长度（字节）。
        n_chunk_size: 每次读取字节数。

    Returns:
        64 位小写十六进制摘要。

    Raises:
        ValueError: 偏移或长度为负、缓冲大小非正，或文件短于所请求区间。
    """

    if n_offset < 0 or n_length < 0:
        raise ValueError("区间偏移与长度不能为负")
    if n_chunk_size <= 0:
        raise ValueError("n_chunk_size 必须为正")
    h_digest = hashlib.sha256()
    n_remaining = n_length
    with open(Path(path_file), "rb") as h_file:
        h_file.seek(n_offset)
        while n_remaining > 0:
            by_chunk = h_file.read(min(n_chunk_size, n_remaining))
            if not by_chunk:
                break
            h_digest.update(by_chunk)
            n_remaining -= len(by_chunk)
    if n_remaining != 0:
        raise ValueError(f"文件短于预期区间，缺少 {n_remaining} 字节")
    return h_digest.hexdigest()


def hash_file_parts(
    path_file,
    n_part_size: int,
    n_chunk_size: int = k_default_chunk_size,
) -> tuple[str, int, list[tuple[int, int, str]]]:
    """一次流式遍历同时得到整文件 hash、大小与每个分片的摘要。

    Args:
        path_file: 源文件。
        n_part_size: 分片大小（字节）。
        n_chunk_size: 每次读取字节数。

    Returns:
        (整文件 sha256, 总字节数, [(分片号, 长度, sha256), ...])。

    Raises:
        ValueError: n_part_size 或 n_chunk_size 不为正。

    Note:
        整体 hash 与分片 hash 必须来自同一次读取，否则源文件变化会造成两者不一致。
    """

    if n_part_size <= 0:
        raise ValueError("n_part_size 必须为正")
    if n_chunk_size <= 0:
        raise ValueError("n_chunk_size 必须为正")
    h_overall = hashlib.sha256()
    h_part = hashlib.sha256()
    v_parts: list[tuple[int, int, str]] = []
    n_number = 0
    n_filled = 0
    n_size = 0
    with open(Path(path_file), "rb") as h_file:
        while True:
            n_want = min(n_chunk_size, n_part_size - n_filled)
            by_chunk = h_file.read(n_want)
            if not by_chunk:
                if n_filled > 0:
                    v_parts.append((n_number, n_filled, h_part.hexdigest()))
                break
            h_overall.update(by_chunk)
            h_part.update(by_chunk)
            n_size += len(by_chunk)
            n_filled += len(by_chunk)
            if n_filled == n_part_size:
                v_parts.append((n_number, n_filled, h_part.hexdigest()))
                n_number += 1
                n_filled = 0
                h_part = hashlib.sha256()
    return h_overall.hexdigest(), n_size, v_parts


class BoundedFileReader:
    """把文件的连续区间暴露成有长度、可重复读取的请求体。

    - 只读取当前请求的部分，内存占用受每次读取长度限制。
    - __len__ 让 requests 使用 Content-Length 而不用分块传输，服务端可据此做请求体上限
      检查。
    - 实例持有文件句柄，用完须 close() 或放入 with。
    """

    def __init__(self, path_file, n_offset: int, n_length: int) -> None:
        self.m_h_file = open(Path(path_file), "rb")
        self.m_h_file.seek(n_offset)
        self.m_n_remaining = int(n_length)

    def __len__(self) -> int:
        return self.m_n_remaining

    def read(self, n_size: int = -1) -> bytes:
        if self.m_n_remaining <= 0:
            return b""
        if n_size is None or n_size < 0:
            n_size = self.m_n_remaining
        n_size = min(n_size, self.m_n_remaining)
        by_data = self.m_h_file.read(n_size)
        self.m_n_remaining -= len(by_data)
        return by_data

    def close(self) -> None:
        try:
            self.m_h_file.close()
        except OSError:
            pass

    def __enter__(self) -> "BoundedFileReader":
        return self

    def __exit__(self, opt_exc_type, opt_exc, opt_tb) -> None:
        self.close()


def make_bounded_reader(path_file, n_offset: int, n_length: int) -> BoundedFileReader:
    """构造 BoundedFileReader；调用方负责关闭。"""

    return BoundedFileReader(path_file, n_offset, n_length)


def part_offsets(n_size: int, n_part_size: int) -> list[tuple[int, int, int]]:
    """按固定分片大小切分文件长度。

    Returns:
        [(分片号, 偏移, 长度), ...]；零字节文件返回空列表。

    Raises:
        ValueError: n_part_size 不为正。
    """

    if n_part_size <= 0:
        raise ValueError("n_part_size 必须为正")
    v_parts: list[tuple[int, int, int]] = []
    n_number = 0
    n_offset = 0
    while n_offset < n_size:
        n_length = min(n_part_size, n_size - n_offset)
        v_parts.append((n_number, n_offset, n_length))
        n_offset += n_length
        n_number += 1
    return v_parts