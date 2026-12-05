"""robot profile 包：采集端信号映射、夹爪/力语义与末端 frame 的版本化事实。

- 未登记的采集器版本抛 QcProfileError，不按列名猜测（方案 §7.2）。
- 本文件只做包声明；profile 构造在 `robot_profile.build_robot_profile`。
"""

from __future__ import annotations
