"""特征层：从逐帧 state/action 提取 G/F/P 类物理证据。

- 证据缺失返回 None 或 `available=False`，不返回 0 分（方案 §7.3）。
- 本文件只做包声明；各特征模块按证据类别独立导入。
"""

from __future__ import annotations
