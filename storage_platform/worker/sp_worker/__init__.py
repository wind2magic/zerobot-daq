"""存储平台 Linux 转换 Worker（SP-CLIENT-ARCH-001 §3.3）。

- 独立进程：经任务 API 领取转换任务，经公开 API 读取输入与写回输出。
- 不直接访问数据库或服务端文件系统。
- 转换始终产生新 Blob 与新版本（§4.3）。
"""

import logging

__version__ = "0.1.0"

# 统一在工作进程的顶层 logger 上恢复传播。
# ROS 2 的 launch.logging 会通过 logging.setLoggerClass() 注册一个在 __init__
# 中把 propagate 置为 False 的 Logger 子类；只要测试/宿主环境先导入过它，随后
# 创建的 sp_worker logger 就会静默关闭传播，导致日志绕过 root handler（生产上
# 基础配置失效，测试里 caplog 抓不到）。这里显式恢复标准传播行为。
logger = logging.getLogger("sp_worker")
logger.propagate = True

__all__ = ["__version__"]
