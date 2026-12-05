"""多流同步：校验采集端时间戳，给出周期、掉帧与同步偏移证据。

- 只校验与分组，不重建时间轴（§4.2）。
"""

from __future__ import annotations
