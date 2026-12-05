"""多模态物理一致性检查（R10–R13、R17，方案 §7.3/§7.7、§8.1）。

- `S_event = Σ_c w_c·S_c / Σ_c w_c`，c 只取可用的物理证据类别（G/P/V），权重在可用
  类别上重新归一化。
- 时间边界与序列逻辑不进 `S_event`（§8.1）。
- 自动 PASS 要求每个核心事件至少 2 类独立证据可用，不足即降级 REVIEW（R17）。
- 本环境缺 URDF 与标定，P/V 均不可用：核心事件只剩 G 一类，R17 常态命中。
"""

from __future__ import annotations

from typing import Any, Dict, List, Optional

import numpy as np

from ..features import proprio
from .issue import P0, P2, QcIssue

# 事件类型的物理证据权重（本体声明；金标集标定后写进 qc_rule_version）。
k_event_weights: Dict[str, Dict[str, float]] = {
    "APPROACH": {"G": 0.2, "P": 0.5, "V": 0.3},
    "GRASP": {"G": 0.6, "P": 0.2, "V": 0.2},
    "LIFT": {"G": 0.3, "P": 0.4, "V": 0.3},
    "TRANSPORT": {"G": 0.3, "P": 0.4, "V": 0.3},
    "PLACE": {"G": 0.3, "P": 0.4, "V": 0.3},
    "RELEASE": {"G": 0.6, "P": 0.2, "V": 0.2},
    "DONE": {"G": 0.3, "P": 0.3, "V": 0.4},
}
# 核心事件（§7.7/§8.3：核心事件取 min，不取平均）。
k_core_events = {"GRASP", "LIFT", "PLACE", "RELEASE"}
k_s_threshold_pass = 0.85
k_s_threshold_conflict = 0.65
# R10–R13 规则码映射。
k_rule_by_event = {"GRASP": "R10", "LIFT": "R11", "PLACE": "R12", "RELEASE": "R13"}


def _clamp01(v: float) -> float:
    """把分数夹到 [0, 1]；非有限值的处理在 `_finite_slice`，不在这里兜底。"""
    return max(0.0, min(1.0, v))


def _finite_slice(arr: np.ndarray) -> Optional[np.ndarray]:
    """返回 float64 切片；含 NaN/Inf 时返回 None，表示证据不足。

    Args:
        arr: 待评分的一段序列。

    Returns:
        float64 数组，或 None。

    Note:
        `_clamp01(nan)` 在 Python 比较语义下恒得 1.0：全 NaN 的 qpos 会让 GRASP 的
        G 类证据拿到满分，S_event 随之为 1.0，episode 误判 PASS。非有限值无法据此
        评分，必须交回上层按证据不足处理。
    """
    arr_f = np.asarray(arr, dtype=np.float64)
    if arr_f.size and not bool(np.all(np.isfinite(arr_f))):
        return None
    return arr_f



def score_gripper(str_event: str, js_ev: Dict[str, Any],
                  js_features: Dict[str, Any], n_frame_from_us: np.ndarray) -> Optional[float]:
    """给单个事件打 G 类证据分。

    Args:
        str_event: 事件类型；GRASP/RELEASE 用平台期，LIFT/TRANSPORT/PLACE 用保持抓持。
        js_ev: 事件，含 `start_us` / `end_us`（微秒）与 `arm`。
        js_features: 特征字典，取 `gripper.<side>.qpos`。
        n_frame_from_us: 单调递增的帧时间轴（微秒），用于把事件区间映射到帧下标。

    Returns:
        0–1 的分数；该侧无 qpos、区间映射为空或分段含非有限值时返回 None。

    Note:
        `arm=both` 时分别按左右臂评分，只对可用分取均值。GRASP 平台 ≥0.5 即记满分，
        LIFT/TRANSPORT/PLACE 用区间最小值，夹爪中途松开会被下限拉低。
    """
    str_arm = js_ev.get("arm") or "left"
    if str_arm == "both":
        v_scores = [score_gripper(str_event, {**js_ev, "arm": side}, js_features, n_frame_from_us)
                    for side in ("left", "right")]
        v_ok = [s for s in v_scores if s is not None]
        return float(np.mean(v_ok)) if v_ok else None
    str_side = "left" if str_arm == "left" else "right"
    arr_q = (js_features.get("gripper") or {}).get(str_side, {}).get("qpos")
    if arr_q is None:
        return None
    n_start = int(np.searchsorted(n_frame_from_us, int(js_ev.get("start_us") or 0)))
    n_end = int(np.searchsorted(n_frame_from_us, int(js_ev.get("end_us") or 0)))
    n_end = max(n_end, n_start + 1)
    n_end = min(n_end, arr_q.size)
    if n_start >= n_end:
        return None
    arr_seg = _finite_slice(arr_q[n_start:n_end])
    if arr_seg is None or arr_seg.size == 0:
        # 分段含 NaN/Inf：无法评分（不得把非有限值当满分）。
        return None
    if str_event == "GRASP":
        f_plateau = float(np.mean(arr_seg[len(arr_seg) // 2:]))
        # 闭合且平台明显 >0（夹到物体）得高分；空抓闭合（≈0）低分。
        return _clamp01(f_plateau / 0.5)  # 0.5 以上平台即 1.0
    if str_event == "RELEASE":
        f_plateau = float(np.mean(arr_seg[len(arr_seg) // 2:]))
        return _clamp01(f_plateau)  # 完全打开 ≈1 得高分
    if str_event in ("LIFT", "TRANSPORT", "PLACE"):
        # 期间应保持抓持：平台值持续明显 >0。
        f_min = float(np.min(arr_seg))
        return _clamp01(f_min / 0.3)
    return None


def score_event(js_ev: Dict[str, Any], js_features: Dict[str, Any],
                js_profile: Dict[str, Any], n_frame_from_us: np.ndarray) -> Dict[str, Any]:
    """计算单个事件的事件分、可用证据类别与是否核心事件（§7.7/§8.1）。

    Args:
        js_ev: 事件，含 `event_type` / `start_us` / `end_us` / `arm`。
        js_features: 特征字典；G 取 `gripper`，P 取 `ee`，V 取 `vision`。
        js_profile: robot profile；URDF 缺失时 P 类不可用。
        n_frame_from_us: 帧时间轴（微秒）。

    Returns:
        `{available, s_event, classes_available, core}`，可用时另带 `s_by_class`。
        无任何可用类别时 `s_event` 为 None，`core` 仍按事件类型给出。

    Note:
        类别必须在“有真实数值”时才算可用：只看 profile 里的 URDF 路径会把占位 P 当成
        第二类独立证据，使 R17 数到两类而误判 PASS。
    """
    str_event = str(js_ev.get("event_type") or "")
    if not str_event:
        return {"available": False, "s_event": None, "classes_available": [],
                "core": False}
    map_scores: Dict[str, float] = {}
    f_g = score_gripper(str_event, js_ev, js_features, n_frame_from_us)
    if f_g is not None:
        map_scores["G"] = f_g
    # P 类：URDF 缺失、复算求解器未接入、或没有真实轨迹 → 不可用（§7.3）。
    # 只看 profile 里的 URDF 路径存在会把占位 P 当成第二类独立证据，使 R17 数到两类而误 PASS。
    js_ee = js_features.get("ee") or {}
    b_ee_traj = any((js_ee.get(str_side) or {}).get("positions") is not None
                    for str_side in ("left", "right"))
    if js_ee.get("available") and b_ee_traj and proprio.k_proprio_scorer_available:
        map_scores["P"] = _score_proprio(str_event, js_ev, js_features, n_frame_from_us)
    # V 类：无标定 → 不可用。
    if (js_features.get("vision") or {}).get("available"):
        map_scores["V"] = 0.5  # 占位：接入检测后替换
    v_available = [c for c in ("G", "P", "V") if c in map_scores]
    if not v_available:
        return {"available": False, "s_event": None, "classes_available": [],
                "core": str_event in k_core_events}
    map_w = k_event_weights.get(str_event, {"G": 1.0})
    f_num = sum(map_w.get(c, 1.0) * map_scores[c] for c in v_available)
    f_den = sum(map_w.get(c, 1.0) for c in v_available)
    f_s = f_num / f_den if f_den else 0.0
    return {
        "available": True,
        "s_event": f_s,
        "classes_available": v_available,
        "s_by_class": map_scores,
        "core": str_event in k_core_events,
    }


def _score_proprio(str_event: str, js_ev: Dict[str, Any], js_features: Dict[str, Any],
                   n_frame_from_us: np.ndarray) -> float:
    """P 类证据分占位值。

    Note:
        求解器未接入，返回值固定 0.5；调用点还受 `proprio.k_proprio_scorer_available`
        把关，当前不可达。接入同源 URDF 复算后在这里实现评分。
    """
    return 0.5


def check_physical(v_events: List[Dict[str, Any]], js_features: Dict[str, Any],
                   js_profile: Dict[str, Any], n_frame_from_us: np.ndarray) -> (List[QcIssue], List[Dict[str, Any]]):
    """对全部事件做物理一致性检查。

    Args:
        v_events: 解析后的事件；`SUBTASK` 与无类型事件跳过。
        js_features: 特征字典。
        js_profile: robot profile。
        n_frame_from_us: 帧时间轴（微秒）。

    Returns:
        `(问题列表, 逐事件评分)`。逐事件评分已附加 `event_id` / `event_type` / `arm`，
        直接进报告。

    Note:
        R17：核心事件可用证据类别 < 2 → REVIEW；零证据的核心事件同样报 R17，否则
        `continue` 会让“没有任何可用证据”的 episode 没有任何 REVIEW 原因。
        R10–R13：核心事件 `S_event` < 0.65 → REVIEW，严重度 P0（物理冲突）。
    """
    v_issues: List[QcIssue] = []
    v_scores: List[Dict[str, Any]] = []
    for js_ev in v_events:
        str_event = str(js_ev.get("event_type") or "")
        if str_event in (None, "", "SUBTASK"):
            continue
        js_score = score_event(js_ev, js_features, js_profile, n_frame_from_us)
        js_score = {**js_score, "event_id": js_ev.get("event_id"), "event_type": str_event,
                    "arm": js_ev.get("arm")}
        v_scores.append(js_score)
        if not js_score.get("available"):
            # 零证据的核心事件同样要 REVIEW：直接 continue 会连 R17 都不产生，
            # 使"无任何可用证据"的 episode 没有 REVIEW 原因。
            if js_score.get("core"):
                v_issues.append(QcIssue(
                    "R17", P2, "核心事件没有任何可用证据类别（当前 0）"))
            continue
        f_s = js_score.get("s_event")
        b_core = js_score.get("core")
        # R17：核心事件可用证据类别 < 2。
        if b_core and len(js_score.get("classes_available") or []) < 2:
            v_issues.append(QcIssue(
                "R17", P2, f"核心事件可用证据类别不足 2 类（当前 {len(js_score['classes_available'])}）",
                event_id=js_ev.get("event_id"), event_type=str_event,
                s_event=f_s, arm=js_ev.get("arm"),
                jump_to_us=int(js_ev.get("start_us") or 0)))
        # R10–R13：核心事件物理冲突。
        if b_core and f_s is not None and f_s < k_s_threshold_conflict:
            v_issues.append(QcIssue(
                k_rule_by_event.get(str_event, "R10"), P0,
                f"核心事件物理一致性冲突（S_event={f_s:.2f} < {k_s_threshold_conflict}）",
                event_id=js_ev.get("event_id"), event_type=str_event, s_event=f_s,
                arm=js_ev.get("arm"), jump_to_us=int(js_ev.get("start_us") or 0)))
    return v_issues, v_scores
