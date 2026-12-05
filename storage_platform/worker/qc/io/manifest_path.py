"""Manifest 相对路径到下载根内本地文件的唯一解析入口（§6.3）。

- 下载按 `下载根 / entry["path"]` 落盘：按数据集根前缀裁剪或拼接的本地查找会与下载
  路径不一致，数据集根非空（例如 `ds/`）时标注与转换报告必然找不到文件。
- Manifest 条目（标注 JSONL、转换报告等）一律用完整相对路径解析，不剥数据集根。
- 数据集根只用于拼 `meta/`、`data/`、`videos/` 这类内部路径，且同样走本函数，
  否则根自身带 `..` 就能把读取点挪到下载根之外。
- 解析结果用 realpath 校验仍在根内：根内符号链接指向根外时同样拒绝，不跟随逃逸链接。
"""

from __future__ import annotations

import os
from pathlib import Path


class ManifestPathError(RuntimeError):
    """Manifest 路径不能安全映射到下载根内：绝对路径、越界或逃逸链接。"""


def resolve_manifest_path(path_root: Path, str_rel: str) -> Path:
    """把完整 Manifest 相对路径解析到下载根内。

    Args:
        path_root: 下载根；所有读取都必须落在它之内。
        str_rel: Manifest 里的完整相对路径，不得以 `/` 开头。

    Returns:
        逻辑路径 `path_root / str_rel`，不含 symlink 解析结果，因此调用方看到的仍是
        Manifest 里那一条路径，错误信息与对账不会指向别的名字。

    Raises:
        ManifestPathError: 路径为空、含 NUL、是绝对路径、含空段 / `.` / `..`，
            或 realpath 解析后越出下载根。

    Note:
        根内校验用 realpath 完成，返回值本身不是 realpath；安全性由校验保证。
    """
    if not isinstance(str_rel, str) or not str_rel:
        raise ManifestPathError(f"Manifest 路径为空：{str_rel!r}")
    if "\u0000" in str_rel:
        raise ManifestPathError(f"Manifest 路径含 NUL：{str_rel!r}")
    if str_rel.startswith("/") or Path(str_rel).is_absolute():
        raise ManifestPathError(f"Manifest 路径必须是相对路径：{str_rel!r}")
    # 空段（重复 / 或结尾 /）、"." 与 ".." 都可能是目录穿越或目录本身，直接拒绝。
    if any(str_part in ("", ".", "..") for str_part in str_rel.split("/")):
        raise ManifestPathError(f"Manifest 路径含非法段（空段 / . / ..）：{str_rel!r}")

    path_full = path_root / str_rel
    str_root_real = os.path.realpath(str(path_root))
    str_full_real = os.path.realpath(str(path_full))
    if str_full_real != str_root_real and not str_full_real.startswith(str_root_real + os.sep):
        raise ManifestPathError(
            f"Manifest 路径解析后越出下载根：{str_rel!r} -> {str_full_real}（根 {str_root_real}）")
    return path_full
