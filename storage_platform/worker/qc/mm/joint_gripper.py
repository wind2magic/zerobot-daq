"""新版关节与夹爪基础检查（MM-J01 / MM-G01，方案 §6.3）。

- 关节：按左右臂分别检查维度/列映射是否存在、NaN/Inf、缺值；不做限位、环绕与跟随偏差
  判断——这些需要项目确认过的限位与单位，配置契约 v1 可携带，本模块尚未接入。
- 夹爪：按左右侧分别检查取值范围、无效值、覆盖与来源；CR1 约定固定 0 闭合、1 张开。
- 来源只取转换报告 provenance 的显式声明：曲线相等或不等都不能证明是指令代填或
  真实反馈；取不到一律 unknown，不按数据形状推断。
- 缺失信号保持未知：series 为 None 时记 insufficient，不补 0、不给满分。
- 新模式不再据此计算抓取成功分、双臂平均分，也不做“至少两类证据即通过”。
- 问题带 `stream`（`arm/<side>` / `gripper/<side>`）、`measure`（非有限值/越界点数，
  单位 count）与 `attribution="raw"`。
"""

from __future__ import annotations

from typing import Any, Dict, List, Optional, Sequence, Tuple

import numpy as np

from .. import config_contract
from ..event_qc.issue import QcIssue
from ..features import gripper, proprio

k_rule_joint = "MM-J01"
k_rule_gripper = "MM-G01"
k_arm_values = ("left", "right")
# 可信来源只有转换报告明确声明的两种；其余（含缺失、未知取值）一律按 unknown。
k_gripper_sources = ("feedback", "command_filled")
k_source_unknown = "unknown"


def _gripper_source(js_provenance: Optional[Dict[str, Any]], str_side: str) -> str:
    """取某侧夹爪开度的可信来源。

    Args:
        js_provenance: 转换报告的 provenance；其中 `gripper_feedback_source` 可写
            单个字符串（左右共用）或 `{left, right}` 映射。
        str_side: `left` 或 `right`。

    Returns:
        `feedback`、`command_filled` 或 `unknown`。

    Note:
        曲线相等只说明两列数值相同，可能是代填，也可能是反馈恰好跟随指令；曲线不等
        既可能含真实反馈，也可能是指令回放。两者都不能作为来源证据（§6.3）。
    """
    if not isinstance(js_provenance, dict):
        return k_source_unknown
    v_source = js_provenance.get("gripper_feedback_source")
    if isinstance(v_source, dict):
        v_source = v_source.get(str_side)
    if v_source in k_gripper_sources:
        return str(v_source)
    return k_source_unknown


def declared_gripper_source(js_provenance: Optional[Dict[str, Any]],
                            str_side: str) -> str:
    """取某侧夹爪开度的可信来源（MM-G01/MM-G02 共用）。

    Args:
        js_provenance: 转换报告的 provenance；`gripper_feedback_source` 可写单个
            字符串（左右共用）或 `{left, right}` 映射。
        str_side: `left` 或 `right`。

    Returns:
        `feedback`、`command_filled` 或 `unknown`。

    Note:
        只认显式声明；曲线相等或不等都不能作为来源证据（§6.3）。
    """
    return _gripper_source(js_provenance, str_side)


def _finite_count(arr_value: np.ndarray) -> Tuple[int, int]:
    """返回 (有限值个数, 总个数)。"""
    n_total = int(arr_value.size)
    n_finite = int(np.count_nonzero(np.isfinite(arr_value)))
    return n_finite, n_total


def _joint_coverage(str_side: str, opt_series: Optional[np.ndarray],
                    v_issues: List[QcIssue]) -> Dict[str, Any]:
    if opt_series is None:
        return {"stream": f"arm/{str_side}", "rule": k_rule_joint,
                "execution": "insufficient", "result": "unknown",
                "sample_count": None, "reason": "该侧关节列缺失，无法检查"}
    n_frames = int(opt_series.shape[0])
    n_finite, n_total = _finite_count(opt_series)
    if n_finite != n_total:
        v_issues.append(QcIssue(
            k_rule_joint, "P1",
            f"{str_side} 臂关节含 {n_total - n_finite} 个非有限值（NaN/Inf）",
            category="arm", must_handle=True, acceptable_limitation=False,
            training_impact="blocks", unknown_facts=["关节数值真实性"],
            stream=f"arm/{str_side}", attribution="raw",
            measure={"value": n_total - n_finite, "unit": "count"}))
        return {"stream": f"arm/{str_side}", "rule": k_rule_joint,
                "execution": "completed", "result": "finding",
                "sample_count": n_frames,
                "reason": f"{n_total - n_finite} 个非有限值"}
    return {"stream": f"arm/{str_side}", "rule": k_rule_joint,
            "execution": "completed", "result": "clear",
            "sample_count": n_frames,
            "reason": f"{opt_series.shape[1]} 维 × {n_frames} 帧"}


def _gripper_coverage(str_side: str, opt_qpos: Optional[np.ndarray],
                      opt_action: Optional[np.ndarray], str_source: str,
                      v_issues: List[QcIssue]) -> Dict[str, Any]:
    v_stream = f"gripper/{str_side}"
    if opt_qpos is None and opt_action is None:
        return {"stream": v_stream, "rule": k_rule_gripper,
                "execution": "insufficient", "result": "unknown",
                "sample_count": None, "reason": "该侧夹爪记录值与指令值都缺失"}
    n_before = len(v_issues)
    n_finite, n_total = _finite_count(opt_qpos if opt_qpos is not None else opt_action)
    if n_finite != n_total:
        v_issues.append(QcIssue(
            k_rule_gripper, "P1",
            f"{str_side} 夹爪含 {n_total - n_finite} 个非有限值（NaN/Inf）",
            category="gripper", must_handle=True, acceptable_limitation=False,
            training_impact="blocks", unknown_facts=["夹爪开合真实性"],
            stream=f"gripper/{str_side}", attribution="raw",
            measure={"value": n_total - n_finite, "unit": "count"}))
    arr_open = opt_qpos if opt_qpos is not None else opt_action
    if arr_open is not None:
        v_out = arr_open[(arr_open < 0.0) | (arr_open > 1.0)]
        if v_out.size:
            v_issues.append(QcIssue(
                k_rule_gripper, "P1",
                f"{str_side} 夹爪有 {int(v_out.size)} 个值超出 CR1 归一化范围 [0, 1]",
                category="gripper", must_handle=True, acceptable_limitation=False,
                training_impact="blocks", unknown_facts=["夹爪开合语义"],
                stream=f"gripper/{str_side}", attribution="raw",
                measure={"value": int(v_out.size), "unit": "count"},
                threshold={"value": "[0,1]", "unit": "1"}))
    b_finding = len(v_issues) > n_before
    return {"stream": v_stream, "rule": k_rule_gripper,
            "execution": "completed", "result": ("finding" if b_finding else "clear"),
            "sample_count": (int(arr_open.shape[0]) if arr_open is not None else None),
            "reason": f"来源：{str_source}；CR1 0 闭合/1 张开"}


def _object_of(js_value: Any) -> Dict[str, Any]:
    """取对象字段；缺失或类型不符返回空字典。"""
    return dict(js_value) if isinstance(js_value, dict) else {}


def _recorded_map(js_map: Any) -> Optional[Tuple[str, List[int], List[str]]]:
    """校验配置里的 `recorded`/`command` 列映射；不合法返回 None。"""
    js_map = _object_of(js_map)
    str_column = js_map.get("column")
    v_indices = js_map.get("indices")
    v_names = js_map.get("joint_names")
    if not isinstance(str_column, str) or not str_column:
        return None
    if not isinstance(v_indices, list) or not v_indices:
        return None
    if not isinstance(v_names, list) or len(v_names) != len(v_indices):
        return None
    v_checked: List[int] = []
    for v_index in v_indices:
        if isinstance(v_index, bool) or not isinstance(v_index, int) or v_index < 0:
            return None
        if v_checked and v_index <= v_checked[-1]:
            return None
        v_checked.append(v_index)
    v_names_out = [str(v_name) for v_name in v_names
                   if isinstance(v_name, str) and v_name]
    if len(v_names_out) != len(v_checked):
        return None
    return str_column, v_checked, v_names_out


def _normalization(js_norm: Any) -> Optional[Tuple[float, float]]:
    """取 `(closed_value, open_value)`；缺失、非数或相等时返回 None。"""
    js_norm = _object_of(js_norm)
    v_values: List[float] = []
    for str_field in ("closed_value", "open_value"):
        v_value = js_norm.get(str_field)
        if isinstance(v_value, bool) or not isinstance(v_value, (int, float)):
            return None
        f_value = float(v_value)
        if not np.isfinite(f_value):
            return None
        v_values.append(f_value)
    if v_values[0] == v_values[1]:
        return None
    return v_values[0], v_values[1]


def _config_series(v_frames: Sequence[Dict[str, Any]], str_column: str,
                   v_indices: Sequence[int]) -> np.ndarray:
    """按配置列映射取 `(帧数, 维数)` 矩阵；缺列/缺值填 NaN，不补 0。"""
    n_need = int(v_indices[-1]) + 1
    v_rows: List[np.ndarray] = []
    for js_row in v_frames or ():
        arr_row = np.full(len(v_indices), np.nan, dtype=np.float64)
        v_value = js_row.get(str_column) if isinstance(js_row, dict) else None
        if v_value is not None:
            try:
                arr_raw = np.asarray(v_value, dtype=np.float64).reshape(-1)
            except (TypeError, ValueError):
                arr_raw = np.zeros((0,), dtype=np.float64)
            if arr_raw.size >= n_need:
                arr_row = arr_raw[list(v_indices)]
        v_rows.append(arr_row)
    if not v_rows:
        return np.zeros((0, len(v_indices)), dtype=np.float64)
    return np.asarray(v_rows, dtype=np.float64)


def _joint_coverage_config(str_side: str, js_side: Dict[str, Any],
                           v_frames: List[Dict[str, Any]],
                           v_issues: List[QcIssue]) -> Dict[str, Any]:
    """按冻结配置检查单侧关节（MM-J01）。"""
    str_stream = f"arm/{str_side}"
    opt_map = _recorded_map(js_side.get("recorded"))
    if opt_map is None:
        return {"stream": str_stream, "rule": k_rule_joint,
                "execution": "insufficient", "result": "unknown",
                "sample_count": None, "reason": "arm_layout_missing"}
    arr_series = _config_series(v_frames, opt_map[0], opt_map[1])
    if arr_series.shape[0] == 0 or not bool(np.isfinite(arr_series).any()):
        return {"stream": str_stream, "rule": k_rule_joint,
                "execution": "insufficient", "result": "unknown",
                "sample_count": None, "reason": "arm_columns_missing"}
    n_frames = int(arr_series.shape[0])
    n_finite, n_total = _finite_count(arr_series)
    if n_finite != n_total:
        v_issues.append(QcIssue(
            k_rule_joint, "P1",
            f"{str_side} 臂关节含 {n_total - n_finite} 个非有限值（NaN/Inf）",
            category="arm", must_handle=True, acceptable_limitation=False,
            training_impact="blocks", unknown_facts=["关节数值真实性"]))
        return {"stream": str_stream, "rule": k_rule_joint,
                "execution": "completed", "result": "finding",
                "sample_count": n_frames,
                "reason": f"{n_total - n_finite} 个非有限值"}
    return {"stream": str_stream, "rule": k_rule_joint,
            "execution": "completed", "result": "clear",
            "sample_count": n_frames,
            "reason": f"{arr_series.shape[1]} 维 × {n_frames} 帧"}


def _gripper_coverage_config(str_side: str, js_side: Dict[str, Any],
                             v_frames: List[Dict[str, Any]],
                             str_source: str, v_issues: List[QcIssue]
                             ) -> Dict[str, Any]:
    """按冻结配置检查单侧夹爪（MM-G01）。"""
    str_stream = f"gripper/{str_side}"
    opt_recorded = _recorded_map(js_side.get("recorded"))
    opt_command = _recorded_map(js_side.get("command"))
    if opt_recorded is None and opt_command is None:
        return {"stream": str_stream, "rule": k_rule_gripper,
                "execution": "insufficient", "result": "unknown",
                "sample_count": None, "reason": "gripper_layout_missing"}
    opt_norm = _normalization(js_side.get("normalization"))
    if opt_norm is None:
        return {"stream": str_stream, "rule": k_rule_gripper,
                "execution": "insufficient", "result": "unknown",
                "sample_count": None, "reason": "gripper_normalization_missing"}
    arr_recorded = (_config_series(v_frames, opt_recorded[0], opt_recorded[1])
                    if opt_recorded is not None else None)
    arr_command = (_config_series(v_frames, opt_command[0], opt_command[1])
                   if opt_command is not None else None)
    arr_selected: Optional[np.ndarray] = None
    for arr_candidate in (arr_recorded, arr_command):
        if arr_candidate is not None and bool(np.isfinite(arr_candidate).any()):
            arr_selected = arr_candidate
            break
    if arr_selected is None:
        return {"stream": str_stream, "rule": k_rule_gripper,
                "execution": "insufficient", "result": "unknown",
                "sample_count": None, "reason": "gripper_data_missing"}
    f_closed, f_open = opt_norm
    arr_norm = (arr_selected - f_closed) / (f_open - f_closed)
    n_before = len(v_issues)
    n_finite, n_total = _finite_count(arr_norm)
    if n_finite != n_total:
        v_issues.append(QcIssue(
            k_rule_gripper, "P1",
            f"{str_side} 夹爪含 {n_total - n_finite} 个非有限值（NaN/Inf）",
            category="gripper", must_handle=True, acceptable_limitation=False,
            training_impact="blocks", unknown_facts=["夹爪开合真实性"]))
    v_out = arr_norm[np.isfinite(arr_norm)
                     & ((arr_norm < 0.0) | (arr_norm > 1.0))]
    if v_out.size:
        v_issues.append(QcIssue(
            k_rule_gripper, "P1",
            f"{str_side} 夹爪有 {int(v_out.size)} 个值超出归一化范围 [0, 1]",
            category="gripper", must_handle=True, acceptable_limitation=False,
            training_impact="blocks", unknown_facts=["夹爪开合语义"]))
    b_finding = len(v_issues) > n_before
    return {"stream": str_stream, "rule": k_rule_gripper,
            "execution": "completed", "result": ("finding" if b_finding else "clear"),
            "sample_count": int(arr_norm.shape[0]),
            "reason": f"来源：{str_source}；CR1 0 闭合/1 张开"}


def _check_configured(v_frames: List[Dict[str, Any]],
                      js_provenance: Optional[Dict[str, Any]],
                      js_config: Dict[str, Any]) -> Dict[str, Any]:
    """按冻结配置检查 J01/G01；缺失的段/侧记 insufficient，不回落旧列。"""
    js_layout = config_contract.layout_of(js_config)
    js_arms = _object_of(js_layout.get("arms"))
    js_grippers = _object_of(js_layout.get("grippers"))
    v_issues: List[QcIssue] = []
    v_coverage: List[Dict[str, Any]] = []
    if not js_arms:
        v_coverage += [{"stream": f"arm/{str_side}", "rule": k_rule_joint,
                        "execution": "insufficient", "result": "unknown",
                        "sample_count": None, "reason": "config_body_missing"}
                       for str_side in k_arm_values]
    else:
        # 未声明的侧也要留一条：服务端要求四类流都有覆盖，缺侧必须可见。
        for str_side in k_arm_values:
            if str_side in js_arms:
                v_coverage.append(_joint_coverage_config(
                    str_side, _object_of(js_arms.get(str_side)), v_frames, v_issues))
            else:
                # 未声明的侧是"不适用"，不是"证据不足"：单臂机型不能被判成
                # 三路/双侧不完整，也不产生训练阻断。
                v_coverage.append({"stream": f"arm/{str_side}",
                                   "rule": k_rule_joint,
                                   "execution": "not_applicable", "result": "unknown",
                                   "sample_count": None,
                                   "reason": "arm_not_configured"})
    if not js_grippers:
        v_coverage += [{"stream": f"gripper/{str_side}", "rule": k_rule_gripper,
                        "execution": "insufficient", "result": "unknown",
                        "sample_count": None, "reason": "config_body_missing"}
                       for str_side in k_arm_values]
    else:
        for str_side in k_arm_values:
            if str_side in js_grippers:
                v_coverage.append(_gripper_coverage_config(
                    str_side, _object_of(js_grippers.get(str_side)), v_frames,
                    _gripper_source(js_provenance, str_side), v_issues))
            else:
                v_coverage.append({"stream": f"gripper/{str_side}",
                                   "rule": k_rule_gripper,
                                   "execution": "not_applicable", "result": "unknown",
                                   "sample_count": None,
                                   "reason": "gripper_not_configured"})
    return {"issues": v_issues, "coverage": v_coverage}


def check_joint_gripper(v_frames: List[Dict[str, Any]],
                        js_provenance: Optional[Dict[str, Any]] = None,
                        js_config: Optional[Dict[str, Any]] = None
                        ) -> Dict[str, Any]:
    """检查左右臂关节与左右夹爪的基础合法性。

    Args:
        v_frames: 逐帧数据。
        js_provenance: 转换报告的 provenance；只从这个来源读夹爪开度来源声明，
            不按曲线形状推断。None 时来源记 unknown。
        js_config: 冻结配置正文（契约 v1）。传入时按 `layout.arms` 与
            `layout.grippers` 的列映射检查；None 保留旧硬编码入口（仅历史调用方，
            v2 永远传入配置，缺失配置时对应流记 insufficient）。

    Returns:
        `{"issues": [...], "coverage": [...]}`；覆盖项与 `mm_report.make_coverage_item`
        形状一致。关节与夹爪分别输出，不做左右平均。

    Raises:
        无：缺失数据或配置以 insufficient 表达，不抛异常。

    Note:
        传入配置时只检查已声明的侧；契约 0/缺段时对两侧都记 insufficient
        `config_body_missing`，保证缺失可见，同时不生成旧 profile 的列回退。
        来源的可信度只来自转换报告记录方式，配置不参与来源判定。
    """
    if js_config is not None:
        return _check_configured(
            v_frames, js_provenance,
            js_config if isinstance(js_config, dict) else {})
    v_issues: List[QcIssue] = []
    v_coverage: List[Dict[str, Any]] = []
    for str_side in k_arm_values:
        v_coverage.append(_joint_coverage(str_side, proprio.joint_series(v_frames, str_side),
                                          v_issues))
        v_coverage.append(_gripper_coverage(
            str_side, gripper.gripper_series(v_frames, str_side),
            gripper.gripper_action_series(v_frames, str_side),
            _gripper_source(js_provenance, str_side), v_issues))
    return {"issues": v_issues, "coverage": v_coverage}
