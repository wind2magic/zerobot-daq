"""公共工具：错误类型、标识校验、摘要、日志与数据目录解析。

- 本模块与调用方都不打印令牌明文或密码；令牌摘要不可逆，引擎只保存摘要值。
- 后端为分布式引擎，不涉及数据库 DSN。
- 标识与摘要的取值格式（32 位 / 64 位小写十六进制）在本模块统一给出。
"""

from __future__ import annotations

import hashlib
import logging
import os
import re
import sys
from pathlib import Path
from typing import Optional

kToolVersion = "0.1.0"

kInstanceLockName = "instance.lock"

kIdPattern = re.compile(r"^[0-9a-f]{32}$")
kDigestPattern = re.compile(r"^[0-9a-f]{64}$")

kLoggerName = "sp_admin"


class AdminError(RuntimeError):
    """面向操作者的可读错误；cli 捕获后打印到 stderr 并返回非零退出码。"""


def token_digest(str_token: str) -> str:
    """令牌摘要 = SHA-256(明文令牌文本)。引擎只保存该值，不保存明文。"""
    return hashlib.sha256(str_token.encode("ascii")).hexdigest()


def resolve_storage_root(opt_storage_root: Optional[str]) -> Path:
    """数据目录：--storage-root > STORAGE_ROOT > 服务默认值。"""
    str_root = opt_storage_root or os.environ.get("STORAGE_ROOT") or "/var/lib/storage-platform"
    return Path(str_root).expanduser().resolve()


# ---------------------------------------------------------------------------
# 日志
# ---------------------------------------------------------------------------

def setup_logging(str_level: str = "info") -> logging.Logger:
    """按名字取 sp-admin logger，首次调用时装上 stderr 处理器。

    Args:
        str_level: 日志级别名，大小写不敏感；无法识别时按 info。

    Returns:
        已配置的 logger；重复调用不会叠加处理器。

    Note:
        关闭向上传播，日志不会重复出现在根 logger 的输出里。
    """
    logger = logging.getLogger(kLoggerName)
    logger.setLevel(getattr(logging, str_level.upper(), logging.INFO))
    if not logger.handlers:
        h_handler = logging.StreamHandler(sys.stderr)
        h_handler.setFormatter(logging.Formatter("%(levelname)s sp-admin: %(message)s"))
        logger.addHandler(h_handler)
    logger.propagate = False
    return logger


def get_logger() -> logging.Logger:
    """取 sp-admin logger，不改变已配置的级别与处理器。"""
    return logging.getLogger(kLoggerName)
