"""新版 QC 项目配置契约（v1）：规范化 JSON、摘要、冻结校验与字段访问。

- 契约与字段语义见 docs/ai-annotation-qc-config-contract.md：配置创建后不可修改，
  提交时随任务冻结正文与摘要，Worker 执行前必须重算摘要并核对。
- 规范化 JSON 与 C++/nlohmann 3.12 的 `dump` 对齐：UTF-8 原样输出、对象键排序、
  紧凑分隔符；跨语言夹具见 worker/tests/fixtures/config_contract_cases.json。
- 本模块只做纯计算：不读文件、不访问网络、不改输入；校验失败抛 `ValueError`，
  由管线转成任务级失败，不静默改用默认配置。

约束：
- 配置字符串拒绝 C0 控制字符（U+0000–U+001F），避免跨语言转义差异。
- 大小上限 128 KiB 按规范化 JSON 的 UTF-8 字节数计算。
- 字段访问缺失时返回空对象/空列表，不猜默认值；唯一例外是
  `evidence.search_padding_us` 缺省 500000（契约 §2.8）。
"""

from __future__ import annotations

import hashlib
import json
import math
from decimal import Decimal
from typing import Any, Dict, List, Optional, Set

# 契约版本：没有 `config_contract_version` 的存量配置按 0 处理（契约 §1）。
k_legacy_contract_version = "0"
k_config_contract_version = "1"
k_supported_contract_versions = (
    k_legacy_contract_version,
    k_config_contract_version,
)

# 上限按规范化 JSON 的 UTF-8 字节数计算；创建与合并校验（契约 §1）。
k_config_size_limit_bytes = 131072

# 证据检索窗口默认值（契约 §2.8）：唯一允许的缺省推断。
k_evidence_search_padding_us_default = 500000
k_evidence_search_padding_us_max = 5000000

k_config_body_key = "quality_config"
k_config_digest_key = "quality_config_digest"
# 报告侧字段名与任务冻结字段同值；仅在没有冻结字段时作为同一值的别名读取。
k_config_digest_alias_key = "config_digest"

_CLOSED = object()


def _format_float(f_value: float) -> str:
    """按 nlohmann 3.12 的浮点文本规则输出。

    Args:
        f_value: 有限浮点数。

    Returns:
        规范化文本。

    Note:
        规则来自 `std::to_chars(chars_format::general)` 的实际输出：十进制指数在
        `[-4, 14]` 用定点（整值补 `.0`），其余用科学计数法（指数至少两位）。
        Python `repr`/`json.dumps` 在 `1e15..1e16` 区间用定点，与 C++ 不一致，因此
        不能直接依赖默认序列化。
    """
    if not math.isfinite(f_value):
        raise ValueError(f"配置不能包含非有限浮点数：{f_value!r}")
    if f_value == 0.0:
        return "-0.0" if math.copysign(1.0, f_value) < 0 else "0.0"
    str_sign = "-" if f_value < 0 else ""
    # repr 给出最短往返数字；用 Decimal 拆出有效数字与十进制指数，去掉尾随零。
    dec_value = Decimal(repr(abs(f_value)))
    digits_tuple = dec_value.as_tuple().digits
    exp_value = Decimal(repr(abs(f_value))).as_tuple().exponent
    v_digits = list(digits_tuple)
    while len(v_digits) > 1 and v_digits[-1] == 0:
        v_digits.pop()
        exp_value += 1
    str_digits = "".join(str(n_digit) for n_digit in v_digits)
    n_exponent = exp_value + len(v_digits) - 1
    if -4 <= n_exponent <= 14:
        if n_exponent >= 0:
            n_int_len = n_exponent + 1
            if len(str_digits) <= n_int_len:
                return f"{str_sign}{str_digits}{'0' * (n_int_len - len(str_digits))}.0"
            return f"{str_sign}{str_digits[:n_int_len]}.{str_digits[n_int_len:]}"
        return f"{str_sign}0.{'0' * (-n_exponent - 1)}{str_digits}"
    str_mantissa = str_digits[0] + (("." + str_digits[1:]) if len(str_digits) > 1 else "")
    str_exp = f"+{n_exponent}" if n_exponent >= 0 else f"-{abs(n_exponent)}"
    if len(str_exp) < 3:
        str_exp = str_exp[0] + "0" + str_exp[1:]
    return f"{str_sign}{str_mantissa}e{str_exp}"


def canonical_json(value: Any) -> str:
    """规范化 JSON 文本：UTF-8 原样、对象键排序、紧凑 `,`/`:` 分隔。

    Args:
        value: 待规范化的 JSON 值。

    Returns:
        规范化文本；非 ASCII 字符不转义。

    Note:
        与 nlohmann 3.12 的 `dump` 结果逐字节对齐：字符串用 Python JSON 转义（控制
        字符按标准 JSON 转义），浮点用 `_format_float`，对象键按字符串排序。
    """
    if value is None:
        return "null"
    if value is True:
        return "true"
    if value is False:
        return "false"
    if isinstance(value, int):
        return str(value)
    if isinstance(value, float):
        return _format_float(value)
    if isinstance(value, str):
        return json.dumps(value, ensure_ascii=False)
    if isinstance(value, (list, tuple)):
        return "[" + ",".join(canonical_json(v_item) for v_item in value) + "]"
    if isinstance(value, dict):
        for v_key in value:
            if not isinstance(v_key, str):
                raise ValueError(f"配置对象的键必须是字符串：{v_key!r}")
        return "{" + ",".join(
            json.dumps(v_key, ensure_ascii=False) + ":" + canonical_json(value[v_key])
            for v_key in sorted(value)) + "}"
    raise ValueError(f"配置包含无法规范化的类型：{type(value).__name__}")


def config_digest(value: Any) -> str:
    """配置摘要：规范化 JSON 的 UTF-8 字节 SHA-256（小写十六进制）。"""
    return hashlib.sha256(canonical_json(value).encode("utf-8")).hexdigest()


def config_size_bytes(value: Any) -> int:
    """规范化 JSON 的 UTF-8 字节数。"""
    return len(canonical_json(value).encode("utf-8"))


def contract_version(config: Any) -> str:
    """配置契约版本：有 `config_contract_version` 返回其字符串，否则 `"0"`。"""
    if not isinstance(config, dict):
        return k_legacy_contract_version
    v_value = config.get("config_contract_version")
    if v_value is None:
        return k_legacy_contract_version
    return str(v_value)


def _frozen_value(js_parameters: Any, str_key: str) -> Any:
    """从任务参数取冻结字段：顶层优先，其次 `parameters`；都没有返回 `_CLOSED`。"""
    if not isinstance(js_parameters, dict):
        return _CLOSED
    v_value = js_parameters.get(str_key)
    if v_value is not None:
        return v_value
    js_nested = js_parameters.get("parameters")
    if isinstance(js_nested, dict):
        v_nested = js_nested.get(str_key)
        if v_nested is not None:
            return v_nested
    return _CLOSED


def _check_config_strings(value: Any, str_path: str = "quality_config") -> None:
    """递归拒绝配置里的 C0 控制字符；字段名同样受限。

    Args:
        value: 配置正文的任意层级。
        str_path: 当前定位，用于错误信息。

    Raises:
        ValueError: 字符串含 U+0000–U+001F，或对象键不是字符串。
    """
    if isinstance(value, str):
        for str_char in value:
            if ord(str_char) < 0x20:
                raise ValueError(
                    f"{str_path} 含 C0 控制字符 U+{ord(str_char):04X}")
        return
    if isinstance(value, dict):
        for v_key, v_item in value.items():
            if not isinstance(v_key, str):
                raise ValueError(f"{str_path} 的字段名必须是字符串：{v_key!r}")
            _check_config_strings(v_key, f"{str_path} 的字段名")
            _check_config_strings(v_item, f"{str_path}.{v_key}")
        return
    if isinstance(value, (list, tuple)):
        for n_index, v_item in enumerate(value):
            _check_config_strings(v_item, f"{str_path}[{n_index}]")


def verify_frozen_config(js_parameters: Dict[str, Any]) -> Dict[str, Any]:
    """校验任务冻结的配置正文与摘要，返回配置对象与契约版本。

    Args:
        js_parameters: 任务参数；读 `quality_config` 与 `quality_config_digest`，
            两者也可位于 `parameters` 对象内。`config_digest` 只作为同一冻结值的
            别名读取，不参与其他推断。

    Returns:
        `{"config": dict, "contract_version": str, "legacy": bool}`：
        - 没有正文：`{}`、`"0"`、True（存量任务按旧契约 0 执行）。
        - 有正文：正文对象、其契约版本、False。

    Raises:
        ValueError: 正文不是对象、含 C0 控制字符、超过 128 KiB、缺少冻结摘要、
            摘要不符，或契约版本高于本 Worker 的支持范围。

    Note:
        - 正文缺失时无法核对摘要：按契约 §1 视为旧契约 0，由报告 limitations 标明，
          不能因为"有 mode 但没正文"就猜一份配置。
        - 摘要不符即任务失败，不回退默认配置：服务端会按冻结摘要核验报告。
        - 本函数不校验完整字段结构：结构合法性在配置创建侧保证，Worker 只按字段
          访问辅助读取，未知或缺失字段不猜默认值。
    """
    v_body = _frozen_value(js_parameters, k_config_body_key)
    if v_body is _CLOSED:
        return {"config": {}, "contract_version": k_legacy_contract_version,
                "legacy": True}
    if not isinstance(v_body, dict):
        raise ValueError(f"quality_config 必须是对象：{type(v_body).__name__}")
    _check_config_strings(v_body)
    try:
        n_size = config_size_bytes(v_body)
        str_actual = config_digest(v_body)
    except (TypeError, ValueError) as exc:
        raise ValueError(f"quality_config 无法规范化为 JSON：{exc}") from exc
    if n_size > k_config_size_limit_bytes:
        raise ValueError(
            f"quality_config 规范化后 {n_size} 字节，超过 "
            f"{k_config_size_limit_bytes} 字节上限")
    v_expected = _frozen_value(js_parameters, k_config_digest_key)
    if v_expected is _CLOSED:
        v_expected = _frozen_value(js_parameters, k_config_digest_alias_key)
    str_expected = "" if v_expected is _CLOSED else str(v_expected or "").strip()
    if not str_expected:
        raise ValueError("quality_config 缺少冻结摘要，无法核验正文")
    if str_actual != str_expected.lower():
        raise ValueError(
            f"quality_config 摘要不符：任务 {str_expected}，正文 {str_actual}")
    str_version = contract_version(v_body)
    if str_version not in k_supported_contract_versions:
        raise ValueError(
            f"quality_config 契约版本 {str_version} 高于 Worker 支持范围"
            f"（{'/'.join(k_supported_contract_versions)}）")
    return {"config": v_body, "contract_version": str_version, "legacy": False}


def _object_of(config: Any, str_key: str) -> Dict[str, Any]:
    """取配置里的对象字段；缺失或类型不符返回空字典，不推断内容。"""
    if not isinstance(config, dict):
        return {}
    v_value = config.get(str_key)
    return dict(v_value) if isinstance(v_value, dict) else {}


def layout_of(config: Any) -> Dict[str, Any]:
    """`layout` 对象：相机与左右臂/夹爪的列映射；缺失返回空字典。"""
    return _object_of(config, "layout")


def time_of(config: Any) -> Dict[str, Any]:
    """`time` 对象：时间列、单位、时钟域与对齐声明；缺失返回空字典。"""
    return _object_of(config, "time")


def thresholds_of(config: Any) -> Dict[str, Any]:
    """`thresholds` 对象：关节与夹爪阈值；缺失返回空字典。"""
    return _object_of(config, "thresholds")


def training_of(config: Any) -> Dict[str, Any]:
    """`training` 对象：训练必需流与规则；缺失返回空字典。"""
    return _object_of(config, "training")


def labels_of(config: Any) -> List[Dict[str, Any]]:
    """`labels` 数组：返回标签对象副本；缺失或类型不符返回空列表。"""
    if not isinstance(config, dict):
        return []
    v_value = config.get("labels")
    if not isinstance(v_value, list):
        return []
    return [dict(js_item) for js_item in v_value if isinstance(js_item, dict)]


def evidence_of(config: Any) -> Dict[str, Any]:
    """`evidence` 对象：证据窗口与分块大小。

    Note:
        `search_padding_us` 是契约 §2.8 允许的唯一缺省值：未声明时返回 500000。
        其余字段缺失保持缺失，不补默认。
    """
    js_out = _object_of(config, "evidence")
    if js_out.get("search_padding_us") is None:
        js_out["search_padding_us"] = k_evidence_search_padding_us_default
    return js_out


def event_label_ids(config: Any) -> Set[str]:
    """配置 `labels` 里可用的稳定标签 ID 集合；缺失返回空集合。

    Note:
        只收 `label_id` 与 `event_kind` 都完整的标签：语义不完整的标签不能算已覆盖，
        否则事件检查会把它当成可用映射放行。
    """
    return set(event_label_bindings(config))


def event_label_bindings(config: Any) -> Dict[str, str]:
    """把配置 `labels` 归一为 `label_id → event_kind` 的可用标签集合。

    Note:
        `label_id` 或 `event_kind` 缺失/非字符串的标签不进入结果：语义不完整的标签
        不能被当成已覆盖，交由事件检查报语义不足。
    """
    map_out: Dict[str, str] = {}
    for js_label in labels_of(config):
        v_label_id = js_label.get("label_id")
        v_kind = js_label.get("event_kind")
        if isinstance(v_label_id, str) and v_label_id \
                and isinstance(v_kind, str) and v_kind:
            map_out[v_label_id] = v_kind
    return map_out


def merge_event_label_bindings(map_bindings: Optional[Dict[str, str]],
                               config: Any) -> Dict[str, str]:
    """合并事件标签绑定：配置 `labels` 非空时以它为准，否则保留原绑定表。

    Args:
        map_bindings: 任务下发的 `label_id → event_type` 绑定（旧任务来源）。
        config: 已校验的配置正文；未冻结正文时是空字典。

    Returns:
        供事件语义覆盖判断使用的绑定表。

    Note:
        配置非空时不能用旧默认六阶段绑定兜底：未被配置覆盖的标签必须被报成语义
        不足，否则新旧规则会同时对同一集给出不同的“已检查”结论。
    """
    map_config = event_label_bindings(config)
    if not map_config:
        return dict(map_bindings or {})
    return map_config
