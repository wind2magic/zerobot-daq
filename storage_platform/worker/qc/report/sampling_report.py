"""抽检与置信区间报表：产出 QC 包里的 `qc/sampling.json`（C-3）。

- 分层按（任务 × 机器人 × 操作员），并对 `S_event` 贴近阈值的样本过采样。
- 漏检率（PASS 池）与误杀率（REJECT 池）取 Wilson 95% 上界，与验收上限比较；`REVIEW`
  全量进人工队列，不计入这两个池。
- 比例口径（§10.2 表）：冷启动按（机器人 × 任务）分组的首 100 条全量；稳定期 PASS 5% /
  REJECT 20%；新机器人或高风险任务 PASS 20% / REJECT 30%；规则版本变更后临时 20%。
  四档都允许任务参数覆盖（`pass_ratio` / `reject_ratio` / `new_robot` / `high_risk` /
  `rule_change`）。
- 比例解析按 §6.3：只在缺键或 None 时取默认，0 与 1 都保留；NaN/Inf、非数字（含布尔与
  数字字符串）及 [0,1] 外的值一律拒绝（`QcOptionError`），不静默换成默认值。
- 校验在两处发生：pipeline 的 `validate_options` 开工前拦一次，`ratios_for_stage` /
  `build_report` 再拦一次。将来新增命令行入口必须复用 `resolve_ratio`，不能各写一份
  `x or 默认值`。
- 审计与误差只认人工审核记录（权威在引擎状态，Worker 经 API 读到后经 `review_snapshots`
  传入）：PASS 池误差 = 最新决策 ∈ `{ADJUST, RELABEL, REJECT_DATA}`；REJECT 池误差 =
  最新决策 == `ACCEPT`。
- 同一 episode 可能有多轮审核记录：只有 `review_seq` 最大的那条参与决策、误差与
  `adjust_basis`，否则旧轮或自审会与新结论一起重复贡献统计。
- `adjust_basis` 记录修正依据；训练边界模型只用其中的 `visual`。
- 本模块只做确定性选择与统计，便于复现与对账；随机性由调用方在更大画布上实现。
"""

from __future__ import annotations

import hashlib
import math

from typing import Any, Dict, List, Optional, Sequence, Tuple

from ..sampling.sampling import (blind_audit_flags, build_sampling_report, is_near_threshold,
                                 k_blind_audit_ratio, k_coldstart_episodes,
                                 k_sampling_pass_ratio, k_sampling_reject_ratio, stratify,
                                 wilson_upper_bound)

k_sampling_report_schema_version = 1
k_default_acceptance_upper = 0.02
k_high_risk_pass_ratio = 0.20
k_high_risk_reject_ratio = 0.30
k_rule_change_ratio = 0.20

# 比例类选项的统一键名（任务 JSON/将来的 CLI 用它做开工前校验）。
k_ratio_option_keys = ("pass_ratio", "reject_ratio", "blind_ratio", "acceptance_upper")


class QcOptionError(ValueError):
    """抽样或验收比例不合法：拒绝执行，不静默取默认值。

    0 是合法取值（不抽检）；把它当成缺省会让“明确要求不抽”的任务反而按默认比例抽检。
    """

# 保留既有再导出：其他模块/测试可继续从这里取公共函数。
__all__ = ["wilson_upper_bound", "stratify", "blind_audit_flags", "build_sampling_report",
           "build_report", "latest_review_decision", "is_pass_pool_error",
           "is_reject_pool_error", "resolve_ratio", "validate_options", "QcOptionError"]


def resolve_ratio(opt_value: Any, f_default: float, str_name: str) -> float:
    """解析一个比例选项（§6.3）：只有缺键或 None 取默认，其余一律校验。

    Args:
        opt_value: 任务参数里取到的原值；None 表示未提供。
        f_default: 未提供时的默认比例。
        str_name: 选项名，只用于错误信息。

    Returns:
        落在 [0, 1] 的比例；0 与 1 原样保留。

    Raises:
        QcOptionError: 布尔值、字符串、非数字类型、NaN/Inf 或越界值。

    Note:
        `float(x or 默认值)` 会把 0 当成缺省值，所以 0 必须单独放行。
    """
    if opt_value is None:
        return float(f_default)
    if isinstance(opt_value, bool):
        raise QcOptionError(f"{str_name} 不能是布尔值：{opt_value!r}")
    if isinstance(opt_value, str):
        raise QcOptionError(f"{str_name} 必须是 JSON 数字，收到字符串 {opt_value!r}")
    if not isinstance(opt_value, (int, float)):
        raise QcOptionError(f"{str_name} 必须是数字，收到 {type(opt_value).__name__}")
    f_value = float(opt_value)
    if not math.isfinite(f_value):
        raise QcOptionError(f"{str_name} 必须是有限数：{opt_value!r}")
    if not 0.0 <= f_value <= 1.0:
        raise QcOptionError(f"{str_name} 必须落在 [0,1]：{opt_value!r}")
    return f_value


def validate_options(js_options: Optional[Dict[str, Any]] = None) -> None:
    """开工前校验所有比例选项（§6.3）。

    Args:
        js_options: 任务参数；None 视为只含默认值。

    Raises:
        QcOptionError: 任一项不合法。

    Note:
        在产出任何报告之前调用，非法值让任务带明确原因失败，不留半份报表。
    """
    js_opts = dict(js_options or {})
    resolve_ratio(js_opts.get("pass_ratio"), k_sampling_pass_ratio, "pass_ratio")
    resolve_ratio(js_opts.get("reject_ratio"), k_sampling_reject_ratio, "reject_ratio")
    resolve_ratio(js_opts.get("blind_ratio"), k_blind_audit_ratio, "blind_ratio")
    resolve_ratio(js_opts.get("acceptance_upper"), k_default_acceptance_upper,
                  "acceptance_upper")


def select_review_record(v_records: Optional[Sequence[Dict[str, Any]]]
                         ) -> Optional[Dict[str, Any]]:
    """选出该 episode 唯一被采纳的审核记录。

    Args:
        v_records: 该 episode 的全部审核记录；None 或空列表返回 None。

    Returns:
        `review_seq` 最大的那条；`review_seq` 非法或缺失按 0 计。序号相同时取列表中
        靠前的一条（`max` 保留首个最大值）。

    Note:
        选条与有效性判定必须共用这一个入口：列表里其余记录都是历史，再参与决策、误差或
        `adjust_basis` 统计会让同一 episode 按历史条数重复贡献。
    """
    v_records = list(v_records or [])
    if not v_records:
        return None

    def _seq(js_rec: Dict[str, Any]) -> int:
        """取排序键 `review_seq`；非整数按 0 计。"""
        try:
            return int(js_rec.get("review_seq") or 0)
        except (TypeError, ValueError):
            return 0

    return max(v_records, key=_seq)


def latest_review_decision(v_records: Optional[Sequence[Dict[str, Any]]]) -> Optional[str]:
    """该 episode 最新审核记录的决策。

    Args:
        v_records: 该 episode 的审核记录。

    Returns:
        决策字符串；无记录或最新记录缺 `decision` 时返回 None。

    Note:
        只看 `select_review_record` 选中的那一条，不回退到更早的结论。
    """
    js_latest = select_review_record(v_records)
    if js_latest is None or js_latest.get("decision") is None:
        return None
    return str(js_latest["decision"])


# 已终结的审核决策（计入审计与误差）；ESCALATE 属未决，单列不计。
k_terminal_decisions = ("ACCEPT", "ADJUST", "RELABEL", "REJECT_DATA")
k_pending_decisions = ("ESCALATE",)


def classify_review(v_records: Optional[Sequence[Dict[str, Any]]],
                    str_annotation_digest: Optional[str]) -> Dict[str, Any]:
    """该 episode 的审核是否本轮有效。

    Args:
        v_records: 该 episode 的审核记录。
        str_annotation_digest: 当前标注摘要，用于校验 `qc_ref.annotation_digest`。

    Returns:
        `{valid, decision, reason, record}`。`reason` 取 `none` / `escalate` /
        `unbound` / `self_review` / `unknown` / `terminal`；`record` 是唯一被选中的
        记录，无记录为 None。

    Note:
        判定顺序固定：先取 `review_seq` 最大的记录（与 `latest_review_decision` 同一条），
        再依次检查未决（`ESCALATE`）、摘要绑定、自审（`reviewer_id == annotator_id`
        且均非空）与终态决策。只有终态且绑定的结论计入审计与误差，其余按原因单列。
        统计 `adjust_basis` 必须用返回的 `record`，不要遍历原始历史列表。
    """
    js_latest = select_review_record(v_records)
    if js_latest is None:
        return {"valid": False, "decision": None, "reason": "none", "record": None}
    str_decision = str(js_latest.get("decision") or "")
    if not str_decision:
        return {"valid": False, "decision": None, "reason": "none", "record": js_latest}
    if str_decision in k_pending_decisions:
        return {"valid": False, "decision": str_decision, "reason": "escalate",
                "record": js_latest}
    str_ref = str((js_latest.get("qc_ref") or {}).get("annotation_digest") or "")
    if not str_annotation_digest or str_ref != str_annotation_digest:
        return {"valid": False, "decision": str_decision, "reason": "unbound",
                "record": js_latest}
    str_reviewer = str(js_latest.get("reviewer_id") or "")
    str_annotator = str(js_latest.get("annotator_id") or "")
    if str_reviewer and str_reviewer == str_annotator:
        return {"valid": False, "decision": str_decision, "reason": "self_review",
                "record": js_latest}
    if str_decision not in k_terminal_decisions:
        return {"valid": False, "decision": str_decision, "reason": "unknown",
                "record": js_latest}
    return {"valid": True, "decision": str_decision, "reason": "terminal",
            "record": js_latest}


def is_pass_pool_error(opt_decision: Optional[str]) -> bool:
    """PASS 池的误差（漏检）：人工修正或判数据不可用。

    Args:
        opt_decision: 该 episode 最新审核决策。

    Returns:
        决策为 `ADJUST` / `RELABEL` / `REJECT_DATA` 时为 True。
    """
    return opt_decision in ("ADJUST", "RELABEL", "REJECT_DATA")


def is_reject_pool_error(opt_decision: Optional[str]) -> bool:
    """REJECT 池的误差（误杀）：人工 ACCEPT，表示数据其实可用。

    Args:
        opt_decision: 该 episode 最新审核决策。

    Returns:
        决策为 `ACCEPT` 时为 True；其余（含 None）为 False。
    """
    return opt_decision == "ACCEPT"


# 自动池 → 该池自己的误差谓词。两池谓词互斥且合起来覆盖全部有效终态，所以判断误差必须
# 先按样本所属池选谓词；取并集会把每个已审样本都算成误差。
map_pool_error = {"PASS": is_pass_pool_error, "REJECT": is_reject_pool_error}


def resolve_stage(js_options: Optional[Dict[str, Any]] = None) -> str:
    """抽检档位：规则变更 > 新机器人 / 高风险 > 默认。

    Args:
        js_options: 任务参数，读 `rule_change` / `new_robot` / `high_risk` 开关。

    Returns:
        `rule_change`、`new_robot_high_risk` 或 `auto`。冷启动不体现在档位上，
        由分层内的位置决定。
    """
    js_opts = dict(js_options or {})
    if js_opts.get("rule_change"):
        return "rule_change"
    if js_opts.get("new_robot") or js_opts.get("high_risk"):
        return "new_robot_high_risk"
    return "auto"


def ratios_for_stage(str_stage: str,
                     js_options: Optional[Dict[str, Any]] = None) -> Tuple[float, float]:
    """按档位返回 PASS 与 REJECT 的抽检比例（§10.2 表）。

    Args:
        str_stage: `resolve_stage` 给出的档位。
        js_options: 任务参数；显式给出的 `pass_ratio` / `reject_ratio` 优先。

    Returns:
        `(PASS 比例, REJECT 比例)`。

    Raises:
        QcOptionError: 覆盖值不合法。
    """
    js_opts = dict(js_options or {})
    if str_stage == "rule_change":
        return (resolve_ratio(js_opts.get("pass_ratio"), k_rule_change_ratio, "pass_ratio"),
                resolve_ratio(js_opts.get("reject_ratio"), k_rule_change_ratio,
                              "reject_ratio"))
    if str_stage == "new_robot_high_risk":
        return (resolve_ratio(js_opts.get("pass_ratio"), k_high_risk_pass_ratio, "pass_ratio"),
                resolve_ratio(js_opts.get("reject_ratio"), k_high_risk_reject_ratio,
                              "reject_ratio"))
    return (resolve_ratio(js_opts.get("pass_ratio"), k_sampling_pass_ratio, "pass_ratio"),
            resolve_ratio(js_opts.get("reject_ratio"), k_sampling_reject_ratio,
                          "reject_ratio"))


def coldstart_episodes(v_rows: Sequence[Dict[str, Any]]) -> set:
    """冷启动 episode 集合：每组前 `k_coldstart_episodes` 条。

    Args:
        v_rows: 逐 episode 行，需 `episode_index`，以及可选的 `robot` / `task`。

    Returns:
        episode 序号集合。分组键是（机器人 × 任务），缺失时用 `unknown` 占位；
        组内按 episode 序号升序取前若干条。
    """
    set_cold = set()
    map_pos: Dict[str, int] = {}
    for js_row in sorted(v_rows, key=lambda js: int(js.get("episode_index") or 0)):
        str_key = "|".join([str(js_row.get("robot") or "unknown"),
                            str(js_row.get("task") or "unknown")])
        n_pos = map_pos.get(str_key, 0)
        map_pos[str_key] = n_pos + 1
        if n_pos < k_coldstart_episodes:
            set_cold.add(int(js_row.get("episode_index") or 0))
    return set_cold


def select_audit_samples(v_rows: Sequence[Dict[str, Any]], f_ratio: float,
                         set_cold: Optional[set] = None) -> List[Dict[str, Any]]:
    """确定性抽检：冷启动全量、贴阈值过采样、其余按比例（§10.2）。

    Args:
        v_rows: 待抽样的 episode 行，需 `episode_index` 与 `s_event`。
        f_ratio: 稳定期抽样比例，0 表示不抽。
        set_cold: 冷启动 episode 集合；None 时按 `coldstart_episodes` 现算。

    Returns:
        选中的行，顺序为分层顺序内先冷启动、再贴阈值、再按比例取的前若干条。

    Note:
        每个（任务 × 机器人 × 操作员）分层内：冷启动全量；`s_event` 贴近阈值
        （0.85 / 0.65 的 ±0.05）的样本全部纳入，阈值附近最容易漏检；其余按比例抽取，
        非零比例时每层至少 1 条。选择不引入随机性，同一输入得到同一结果。
    """
    set_cold_start = coldstart_episodes(v_rows) if set_cold is None else set(set_cold)
    v_out: List[Dict[str, Any]] = []
    for _str_layer, v_layer in stratify(list(v_rows)).items():
        v_sorted = sorted(v_layer, key=lambda js: (not is_near_threshold(js.get("s_event")),
                                                   int(js.get("episode_index") or 0)))
        v_cold = [js for js in v_sorted
                  if int(js.get("episode_index") or 0) in set_cold_start]
        v_rest = [js for js in v_sorted
                  if int(js.get("episode_index") or 0) not in set_cold_start]
        v_taken = list(v_cold)
        if v_rest:
            # 过采样：贴阈值的全部进抽检；其余按比例。
            v_near = [js for js in v_rest if is_near_threshold(js.get("s_event"))]
            v_far = [js for js in v_rest if not is_near_threshold(js.get("s_event"))]
            v_taken.extend(v_near)
            if v_far and f_ratio > 0:
                n_take = int(round(len(v_far) * f_ratio))
                if n_take == 0:
                    n_take = 1  # 每层稳定期至少抽 1 条（非零比例时）
                v_taken.extend(v_far[:n_take])
        v_out.extend(v_taken)
    return v_out


def build_report(v_rows: Sequence[Dict[str, Any]],
                 map_reviews: Optional[Dict[str, Any]] = None,
                 js_options: Optional[Dict[str, Any]] = None) -> Dict[str, Any]:
    """构造 `qc/sampling.json` 的内容（C-3）。

    Args:
        v_rows: 逐 episode 行，每项 `{episode_index, decision, score, s_event, priority,
            task, robot, operator}`；缺 `robot` 时取 `js_options["robot"]`。
        map_reviews: `{episode_index: [审核记录]}`，即 Worker 经 API 读到的快照。
        js_options: `robot`、`acceptance_upper`、`pass_ratio` / `reject_ratio`、档位开关
            与可选的 `blind_seed`。

    Returns:
        报表字典：档位、两臂计数、比例、池大小、已审与误差计数、Wilson 上界、验收结论、
        抽中与盲审名单、`adjust_basis` 统计、分层统计与逐 episode 明细。

    Raises:
        QcOptionError: 任一比例或 `acceptance_upper` 不合法。

    Note:
        误差按样本所属自动池的谓词统计，两池互斥；分臂计数是同一已审集合按盲审标记的
        划分，两者误差之和必须等于总池误差。`acceptance_upper=0` 表示零容忍，不能被
        `or` 换成默认值。盲审种子默认由本批标注摘要派生，同一输入可复现，对审核员
        不可预测；`blind_seed` 可显式覆盖。
    """
    js_opts = dict(js_options or {})
    v_rows_all = [dict(js_row) for js_row in v_rows]
    for js_row in v_rows_all:
        js_row.setdefault("task", None)
        js_row.setdefault("robot", js_opts.get("robot"))
        js_row.setdefault("operator", None)
    str_stage = resolve_stage(js_opts)
    f_pass_ratio, f_reject_ratio = ratios_for_stage(str_stage, js_opts)
    set_cold = coldstart_episodes(v_rows_all)

    map_digest: Dict[int, str] = {
        int(js_row.get("episode_index") or 0): str(js_row.get("annotation_digest") or "")
        for js_row in v_rows_all}
    map_latest: Dict[int, Optional[str]] = {}
    map_valid: Dict[int, bool] = {}
    map_pending: Dict[str, int] = {}
    map_valid_records: Dict[int, Dict[str, Any]] = {}
    for str_ep, v_records in (map_reviews or {}).items():
        try:
            n_episode = int(str_ep)
        except (TypeError, ValueError):
            continue
        js_class = classify_review(v_records, map_digest.get(n_episode))
        map_latest[n_episode] = js_class.get("decision")
        map_valid[n_episode] = bool(js_class.get("valid"))
        if js_class.get("valid"):
            map_valid_records[n_episode] = js_class
        elif str(js_class.get("reason")) not in ("none",):
            # 未决/未绑定/自审单列，既不进 audited 也不进 errors。
            str_key = str(js_class.get("reason"))
            map_pending[str_key] = map_pending.get(str_key, 0) + 1

    v_pass = [js for js in v_rows_all if js.get("decision") == "PASS"]
    v_reject = [js for js in v_rows_all if js.get("decision") == "REJECT"]
    v_review = [js for js in v_rows_all if js.get("decision") == "REVIEW"]

    def _audited(v_pool: Sequence[Dict[str, Any]]) -> int:
        """该池里本轮有有效审核结论的样本数。"""
        return sum(1 for js in v_pool
                   if map_valid.get(int(js.get("episode_index") or 0)))

    def _pool_error(js_row: Dict[str, Any]) -> bool:
        """该样本在所属自动池里是否计为一次误差。

        Note:
            两池谓词互斥，不能取并集；谓词由样本的自动决策选中，与总池统计共用
            `map_pool_error`。分臂只是把同一集合按盲审标记再分组。
        """
        n_ep = int(js_row.get("episode_index") or 0)
        if not map_valid.get(n_ep):
            return False
        fn_error = map_pool_error.get(str(js_row.get("decision") or ""))
        return bool(fn_error is not None and fn_error(map_latest.get(n_ep)))

    n_audited_pass = _audited(v_pass)
    n_audited_reject = _audited(v_reject)
    n_errors_pass = sum(1 for js in v_pass if _pool_error(js))
    n_errors_reject = sum(1 for js in v_reject if _pool_error(js))

    f_miss_upper = wilson_upper_bound(n_errors_pass, n_audited_pass)
    f_kill_upper = wilson_upper_bound(n_errors_reject, n_audited_reject)
    # acceptance_upper=0 表示零容忍：与抽检比例同一口径，不能被 `or` 换成默认 0.02。
    f_target = resolve_ratio(js_opts.get("acceptance_upper"), k_default_acceptance_upper,
                             "acceptance_upper")
    f_blind_ratio = resolve_ratio(js_opts.get("blind_ratio"), k_blind_audit_ratio,
                                  "blind_ratio")

    v_selected_pass = select_audit_samples(v_pass, f_pass_ratio, set_cold)
    v_selected_reject = select_audit_samples(v_reject, f_reject_ratio, set_cold)
    set_selected = {int(js.get("episode_index") or 0)
                    for js in list(v_selected_pass) + list(v_selected_reject)}
    # 人工审核面 = 队列（REVIEW 全量）+ 抽中的 PASS/REJECT；盲审在其上按 10% 标记（§9.5）。
    v_human = sorted([int(js.get("episode_index") or 0) for js in v_review] +
                     sorted(set_selected))
    # 盲审种子默认由本批标注摘要派生：同一输入可复现，便于对账；对审核员不可预测，
    # 因为固定步长会把“谁被盲审”变成可绕过的规律。`blind_seed` 可显式覆盖。
    if js_opts.get("blind_seed") is not None:
        n_blind_seed = int(js_opts["blind_seed"])
    else:
        str_seed_src = "|".join(sorted(str(js.get("annotation_digest") or "")
                                       for js in v_rows_all))
        n_blind_seed = int(hashlib.sha256(str_seed_src.encode()).hexdigest()[:12], 16)
    v_blind_flags = blind_audit_flags(len(v_human), f_blind_ratio, n_blind_seed)
    set_blind = {int(n_ep) for n_ep, b_flag in zip(v_human, v_blind_flags) if b_flag}

    # 两臂偏差比较：盲审臂隐藏了自动证据，开放臂没有。两臂误差率差异显著，说明自动证据
    # 影响了评审结论；这是检验盲审是否起作用的依据。
    def _arm_counts(b_blind: bool) -> Dict[str, int]:
        """某个臂（盲审或开放）的已审数与误差数。"""
        n_audited = 0
        n_errors = 0
        for js_row in list(v_pass) + list(v_reject):
            n_ep = int(js_row.get("episode_index") or 0)
            if not map_valid.get(n_ep) or (n_ep in set_blind) != b_blind:
                continue
            n_audited += 1
            if _pool_error(js_row):
                n_errors += 1
        return {"audited": n_audited, "errors": n_errors}

    map_arms = {"blind": _arm_counts(True), "open": _arm_counts(False)}
    # 两臂是同一已审集合按盲审标记的划分：分臂误差之和必须等于总池误差，否则两处口径
    # 已经不一致。
    assert (map_arms["blind"]["errors"] + map_arms["open"]["errors"]
            == n_errors_pass + n_errors_reject), map_arms

    # adjust_basis 只统计本轮有效审核的那条选中记录：同一 episode 的旧轮、自审与更早
    # review_seq 不再贡献，修正依据与 decision 同源。
    map_basis: Dict[str, int] = {}
    for n_episode in map_valid_records:
        js_rec = map_valid_records[n_episode].get("record") or {}
        str_basis = js_rec.get("adjust_basis")
        if str_basis:
            map_basis[str(str_basis)] = map_basis.get(str(str_basis), 0) + 1

    map_layers: Dict[str, Dict[str, Any]] = {}
    for str_layer, v_layer in stratify(v_rows_all).items():
        map_layers[str_layer] = {
            "pool": len(v_layer),
            "pass": sum(1 for js in v_layer if js.get("decision") == "PASS"),
            "reject": sum(1 for js in v_layer if js.get("decision") == "REJECT"),
            "review": sum(1 for js in v_layer if js.get("decision") == "REVIEW"),
            "coldstart": sum(1 for js in v_layer
                             if int(js.get("episode_index") or 0) in set_cold),
            "selected": sum(1 for js in v_layer
                            if int(js.get("episode_index") or 0) in set_selected),
            "audited": sum(1 for js in v_layer
                           if map_valid.get(int(js.get("episode_index") or 0))),
        }

    v_per_episode = []
    for js_row in sorted(v_rows_all, key=lambda js: int(js.get("episode_index") or 0)):
        n_episode = int(js_row.get("episode_index") or 0)
        v_per_episode.append({
            "episode_index": n_episode,
            "decision": js_row.get("decision"),
            "score": js_row.get("score"),
            "s_event": js_row.get("s_event"),
            "priority": js_row.get("priority"),
            "task": js_row.get("task"),
            "robot": js_row.get("robot"),
            "operator": js_row.get("operator"),
            "coldstart": n_episode in set_cold,
            "selected_for_audit": n_episode in set_selected,
            "blind": n_episode in set_blind,
            "reviewed_decision": map_latest.get(n_episode),
            "review_valid": bool(map_valid.get(n_episode)),
        })

    return {
        "schema_version": k_sampling_report_schema_version,
        "stage": str_stage,
        "blind_seed": n_blind_seed,
        "arms": map_arms,
        # blind 与 ratios.blind 同源：0 时给权威空名单（`[]`），字段不删、不改写口径。
        "ratios": {"pass": f_pass_ratio, "reject": f_reject_ratio, "blind": f_blind_ratio},
        "pools": {"pass": len(v_pass), "reject": len(v_reject), "review": len(v_review)},
        "audited": {"pass": n_audited_pass, "reject": n_audited_reject},
        # 未计入统计的审核按原因单列（escalate 未决 / unbound 非本轮绑定 / self_review 自审）。
        "pending": dict(sorted(map_pending.items())),
        "errors": {"pass": n_errors_pass, "reject": n_errors_reject},
        "miss_rate_upper_95": f_miss_upper,
        "false_kill_rate_upper_95": f_kill_upper,
        "acceptance": {
            "target_upper": f_target,
            "miss_rate_ok": (None if f_miss_upper is None else f_miss_upper <= f_target),
            "false_kill_rate_ok": (None if f_kill_upper is None
                                   else f_kill_upper <= f_target),
        },
        "selected": {"pass": sorted(int(js.get("episode_index") or 0)
                                    for js in v_selected_pass),
                     "reject": sorted(int(js.get("episode_index") or 0)
                                      for js in v_selected_reject)},
        "blind": sorted(set_blind),
        "adjust_basis": map_basis,
        "layers": map_layers,
        "episodes": v_per_episode,
    }
