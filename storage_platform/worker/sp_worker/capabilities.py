"""领取能力声明：把本进程真实具备的转换器、模式与版本暴露给调度。

- 能力只用于调度匹配，不替代服务端的结果核验：伪造或错误声明仍会在报告接收阶段被
  拒绝（docs/ai-annotation-qc-p1-p2-implementation-plan.md §5.1）。
- 默认不声明多模态模式：只有 `SP_QC_MM_MODE=1` 才声明 `annotated_multimodal_v1` 与
  报告 schema `2`，旧 Worker 的请求形状和可领取任务集合保持不变。
- 版本一律取本进程实现的模块常量：读不到就发空列表，宁可领不到新任务，也不声明
  没有实现的能力。
- `config_contract_versions` 只在声明 mm 模式时出现：旧 Worker 的请求形状不变；
  存量任务按契约 0 兼容，同时声明 0 与 1 才能领取两类任务。
"""

from __future__ import annotations

import os
from typing import Any, Dict, List, Mapping, Optional, Tuple

from .converters import list_converters

# 多模态模式开关：只有显式置 1 才声明，其它取值（含空串）一律按关闭处理。
k_mm_mode_env = "SP_QC_MM_MODE"


def _mm_report_constants() -> Tuple[str, str]:
    """读新版报告的模式与 schema 版本常量。

    Returns:
        `(模式, schema 版本)`；QC 报告模块不可用时是两个空串。

    Note:
        不在本模块硬编码这两个值：声明必须与 `qc.report.mm_report` 的实现一致，
        取不到就视为本进程没有该能力，由调用方省略声明。
    """
    try:
        from qc.report.mm_report import (k_mode_annotated_multimodal_v1,
                                         k_schema_version)
    except ImportError:
        return "", ""
    return str(k_mode_annotated_multimodal_v1), str(k_schema_version)


def _implementation_versions() -> Tuple[List[str], List[str]]:
    """读 QC 规则与提取器的版本常量。

    Returns:
        `(qc_rule_versions, extractor_versions)`；模块不可用时两者都是空列表。

    Note:
        常量取自 `qc/versions/cache.py`，是新版检查实际写进报告与缓存键的版本标识。
    """
    try:
        from qc.versions.cache import k_extractor_version, k_qc_rule_version
    except ImportError:
        return [], []
    return [str(k_qc_rule_version)], [str(k_extractor_version)]


def _config_contract_versions() -> List[str]:
    """读本进程支持的配置契约版本常量。

    Returns:
        版本列表；QC 配置契约模块不可用时为空列表（不声明）。

    Note:
        常量取自 `qc.config_contract`：声明必须与摘要校验实际支持的版本一致，
        取不到就视为本进程没有该能力。
    """
    try:
        from qc.config_contract import k_supported_contract_versions
    except ImportError:
        return []
    return [str(str_version) for str_version in k_supported_contract_versions]


def build_capabilities(env: Optional[Mapping[str, str]] = None) -> Dict[str, Any]:
    """构造本次领取的能力集合。

    Args:
        env: 环境变量映射；None 读 `os.environ`。单测可传字典注入，不改进程环境。

    Returns:
        含 `converters` / `modes` / `report_schema_versions` / `qc_rule_versions` /
        `extractor_versions` 的字典；两个模式相关列表默认为空列表。声明 mm 模式时
        另有 `config_contract_versions`。

    Note:
        - `converters` 逐项取注册表，名称与版本都是本进程真实注册的实例。
        - `SP_QC_MM_MODE=1` 才加入模式、schema 与配置契约版本；其它取值按关闭处理，
          此时省略 `config_contract_versions` 键，保持旧请求形状。
        - 空列表表示未声明，服务端据此把带能力要求的新任务留在 QUEUED。
    """
    map_env: Mapping[str, str] = os.environ if env is None else env
    v_modes: List[str] = []
    v_schema_versions: List[str] = []
    if str(map_env.get(k_mm_mode_env) or "") == "1":
        str_mode, str_schema = _mm_report_constants()
        if str_mode and str_schema:
            v_modes.append(str_mode)
            v_schema_versions.append(str_schema)
    v_qc_rule_versions, v_extractor_versions = _implementation_versions()
    js_out: Dict[str, Any] = {
        "converters": list_converters(),
        "modes": v_modes,
        "report_schema_versions": v_schema_versions,
        "qc_rule_versions": v_qc_rule_versions,
        "extractor_versions": v_extractor_versions,
    }
    if v_modes:
        v_contract_versions = _config_contract_versions()
        if v_contract_versions:
            js_out["config_contract_versions"] = v_contract_versions
    return js_out
