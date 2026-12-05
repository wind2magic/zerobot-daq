"""QC 输入不可用错误类型（§6.2、§6.3）。

单独成模块，供帧边界解析（`frames`）与加载器（`loader`）共用同一个异常类。

- 错误类型放进加载器会形成 `loader → frames → loader` 的循环导入。
- `loader.QcInputError` 仍是同一个类（从本模块再导出），既有调用方不受影响。
- 抛出即输入不可用：任务失败，不产出可发布的 QC 包。
"""

from __future__ import annotations


class QcInputError(RuntimeError):
    """QC 输入不可用（结构缺失/边界不合法/路径越界）：任务失败，不产出可发布 QC 包。"""
