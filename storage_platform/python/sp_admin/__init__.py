"""sp-admin：采集数据存储平台运维命令行工具。

- 后端为分布式引擎（Raft + RocksDB + ChunkStore），本工具不直接读 RocksDB。
- 管理命令经 storage-server 的离线引导子命令操作引擎本地状态机。
- 命令范围见设计文档 §4（项目/令牌管理）与 §12（管理工具）。
"""

kToolVersion = "0.1.0"

__tool_version__ = kToolVersion

__all__ = ["kToolVersion", "__tool_version__"]
