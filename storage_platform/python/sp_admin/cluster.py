"""Raft 成员配置查询与单步变更入队。

- 四组语义见 docs/distributed-operations.md 的「成员变更运维」。
- status 只读当前持久化成员配置（须停机），输出 conf_index、committed_conf_index、
  voters、learners 与漂移判定。
- add-learner / promote / remove 按当前已提交配置算出目标集合，写入本节点
  admin_queue，由节点启动后的消费器经 Raft 提交。
- set 直接入队一个完整目标集合，是前三条的底层入口。
- 退出码 0 只表示已入队；生效须启动节点让 Leader 提交，之后停机用 status 复查
  （voters/learners 与更大的 conf_index）。
- promote-replacement 用已追平的 learner 替换已退休的投票成员（原生
  bootstrap-cluster-promote-replacement，下发已提交配置索引，保持 quorum 不变）。
- 一次只允许一条未完成的成员变更：入队前检查本节点队列，已有未完成变更时拒绝，
  避免后一条按旧 base 算出的绝对集合覆盖前一条；cluster_change_membership 与
  cluster_promote_replacement 两个 op 共用这个名额。
- 投票成员不能原地降级为 learner，只能 remove 后重新 add-learner。
"""

from __future__ import annotations

import json

from .common import AdminError
from .engine import run_bootstrap, run_bootstrap_json

# 队列里表示成员变更的命令 op，与引擎写入的值一致。
# - cluster_change_membership：add-learner / promote / remove / set 经
#   bootstrap-cluster-membership 写入（旧路径）。
# - cluster_promote_replacement：promote-replacement 经
#   bootstrap-cluster-promote-replacement 写入（新路径，原生子命令）。
# 两者都占用同一个"未完成变更"名额，任一在途都必须拦住后续入队。
k_membership_op = "cluster_change_membership"
k_promote_replacement_op = "cluster_promote_replacement"
k_membership_ops = (k_membership_op, k_promote_replacement_op)
# 仍占用未完成变更名额的状态：applied 表示已施加但尚未清理，同样不能放行；
# acked 是已人工确认处置的归档条目，不再阻塞。
k_blocking_states = ("pending", "applied", "failed", "blocked")


def _split_nodes(str_csv: str) -> list:
    """按逗号切分节点列表，丢弃空项与两侧空白。"""

    return [str_item.strip() for str_item in str_csv.split(",") if str_item.strip()]


def _read_membership(args) -> dict:
    """读取 inspect-state 的 membership 分项，返回解析后的字典。"""

    # 漂移（CLUSTER_NODES 与已提交 conf 不一致）时 inspect-state 以退出码 2 结束，但
    # membership 分项仍完整；成员变更后这是预期现场，只读查询不能因此失败。
    # 退出码 1 表示检测未完成，没有可信分项，run_bootstrap 仍会抛错。
    str_out = run_bootstrap(["inspect-state"], args.storage_root, args.server_bin,
                            n_allow_exit=2)
    for str_line in str_out.splitlines():
        if str_line.startswith("membership: "):
            return json.loads(str_line[len("membership: "):])
    raise AdminError("inspect-state 未输出 membership 分项（旧二进制或检测未完成）")


def _current_sets(args):
    """返回当前已提交的 voters、learners 与完整 membership 报告。"""

    js_membership = _read_membership(args)
    return (list(js_membership.get("voters") or []),
            list(js_membership.get("learners") or []), js_membership)


def _parse_queue_report(str_stdout: str) -> dict:
    """取 inspect-admin-queue 输出里第一个成行的 JSON 对象。

    Args:
        str_stdout: 子命令 stdout。

    Returns:
        解析出的字典。

    Raises:
        AdminError: 没有整行 JSON 对象（多为旧二进制）。
    """

    for str_line in str_stdout.splitlines():
        str_line = str_line.strip()
        if not str_line.startswith("{"):
            continue
        try:
            js_report = json.loads(str_line)
        except json.JSONDecodeError:
            continue
        if isinstance(js_report, dict):
            return js_report
    raise AdminError("inspect-admin-queue 未输出可解析的队列报告（旧二进制？）")


def _ensure_no_pending_change(args) -> None:
    """拒绝在已有未完成成员变更时入队（Raft 单步变更约束的入口侧防线）。

    Args:
        args: 命令行参数，读取 storage_root 与 server_bin。

    Raises:
        AdminError: 队列里存在 pending/applied/failed/blocked 的成员变更条目。

    Note:
        离线连续入队时，后一条按旧已提交配置算出的绝对集合会覆盖前一条的效果。引擎侧的
        membership_change_in_flight 只在条目真的被执行时才拦得住，因此入口必须先拦。
        两条成员变更 op（cluster_change_membership 与 cluster_promote_replacement）
        共用同一个名额：任一 op 的在途条目都会拦住后续入队。
    """

    str_out = run_bootstrap(["inspect-admin-queue", "--json"], args.storage_root,
                            args.server_bin)
    js_report = _parse_queue_report(str_out)
    for js_entry in js_report.get("entries") or []:
        if js_entry.get("op") not in k_membership_ops:
            continue
        str_state = str(js_entry.get("state", ""))
        if str_state not in k_blocking_states:
            continue
        n_seq = js_entry.get("seq")
        if str_state in ("failed", "blocked"):
            raise AdminError(
                f"本节点队列里的成员变更已被判定为 {str_state}（seq={n_seq}）："
                "先用 queue inspect 查看原因，再用 queue ack-failure --seq "
                f"{n_seq} 处置，然后重新入队；未处置前不接受新的成员变更")
        raise AdminError(
            f"本节点队列里已有未完成的成员变更（seq={n_seq}, state={str_state}）："
            "一次只允许一条未完成变更。先启动节点让它经 Raft 提交，"
            "再用 cluster status 复查，然后才能入队下一条")


def _require_node(args) -> str:
    """取必填的 <node> 位置参数，去空白后返回。

    Raises:
        AdminError: 取值为空。
    """

    str_node = str(getattr(args, "node", "") or "").strip()
    if not str_node:
        raise AdminError("<node> 不能为空")
    return str_node


def _enqueue_target(v_voters, v_learners, args) -> int:
    """把目标成员集合写入本节点队列。

    Args:
        v_voters: 目标投票成员列表，不得为空。
        v_learners: 目标 learner 列表，可为空。
        args: 命令行参数，读取 storage_root、server_bin 与 json。

    Returns:
        进程退出码。0 表示已入队，不代表已生效；旧二进制不提供结果协议且 stdout 为空时
        返回 2。

    Raises:
        AdminError: 目标投票集为空，或引导子命令失败。
    """

    if not v_voters:
        raise AdminError("目标投票集为空：集群必须至少保留一个投票成员")
    v_argv = ["bootstrap-cluster-membership", "--voters", ",".join(v_voters)]
    if v_learners:
        v_argv.extend(["--learners", ",".join(v_learners)])
    obj_result, str_stdout, _ = run_bootstrap_json(
        v_argv, args.storage_root, args.server_bin)
    if obj_result is None:
        # 旧二进制没有结构化结果协议，不推定成功。
        print("无法确认生效状态（旧二进制不提供入队结果协议）")
        return 0 if str_stdout.strip() else 2
    if args.json:
        print(json.dumps(obj_result, ensure_ascii=False, sort_keys=True))
        return 0
    print(f"已入队（status={obj_result.get('status')}，"
          f"admin_op_id={obj_result.get('admin_op_id')}）；"
          "服务启动后由 Leader 经 Raft 提交，入队成功不等于已生效。")
    if obj_result.get("warning"):
        print(str(obj_result["warning"]))
    return 0


def cmd_cluster_status(args) -> int:
    """打印已持久化的成员配置；drift=True 时追加漂移说明。"""

    js_membership = _read_membership(args)
    if args.json:
        print(json.dumps({"membership": js_membership}, ensure_ascii=False, sort_keys=True))
        return 0
    print(f"source={js_membership.get('source')} "
          f"conf_index={js_membership.get('conf_index')} "
          f"committed_conf_index={js_membership.get('committed_conf_index')} "
          f"drift={js_membership.get('drift')}")
    print("voters: " + ",".join(js_membership.get("voters") or []))
    print("learners: " + ",".join(js_membership.get("learners") or []))
    if js_membership.get("drift"):
        print("drift=True：CLUSTER_NODES 只用于首次播种与诊断，投票集以已提交 conf 为准；"
              "完成成员变更后应同步更新 CLUSTER_NODES（否则 inspect-state 以退出码 2 报告）")
    return 0


def cmd_cluster_set(args) -> int:
    """入队一个完整目标集合；--voters 为空时拒绝。"""

    v_voters = _split_nodes(args.voters)
    v_learners = _split_nodes(args.learners or "")
    if not v_voters:
        raise AdminError("--voters 不能为空")
    _ensure_no_pending_change(args)
    return _enqueue_target(v_voters, v_learners, args)


def cmd_cluster_add_learner(args) -> int:
    """把节点加入 learner 集并入队；已是投票成员时拒绝。"""

    str_node = _require_node(args)
    _ensure_no_pending_change(args)
    v_voters, v_learners, _ = _current_sets(args)
    if str_node in v_voters:
        raise AdminError(f"{str_node} 已是投票成员：成员变更不支持原地降级（voter → learner）；"
                         "如需把它变回 learner，只能先 remove 再重新 add-learner")
    if str_node in v_learners:
        raise AdminError(f"{str_node} 已在 learner 集：无需重复加入")
    v_learners.append(str_node)
    return _enqueue_target(v_voters, v_learners, args)


def cmd_cluster_promote(args) -> int:
    """把 learner 升为投票成员并入队；不在 learner 集时拒绝。"""

    str_node = _require_node(args)
    _ensure_no_pending_change(args)
    v_voters, v_learners, _ = _current_sets(args)
    if str_node in v_voters:
        raise AdminError(f"{str_node} 已是投票成员：无需 promote")
    if str_node not in v_learners:
        raise AdminError(f"{str_node} 不在 learner 集：只有 learner 可以 promote 为投票成员")
    v_voters.append(str_node)
    v_learners.remove(str_node)
    return _enqueue_target(v_voters, v_learners, args)


# committed_conf_index 是 Raft 日志索引（uint64）：超过上界即视为不可信现场。
k_max_conf_index = (1 << 64) - 1


def _expected_conf_index(js_membership: dict) -> int:
    """从单次 inspect-state 的 membership 报告取 committed_conf_index。

    Args:
        js_membership: 一次 _current_sets 调用得到的 membership 分项，调用方不得再用别的
            快照。

    Returns:
        已提交配置索引（0 <= i <= uint64 上界）。

    Raises:
        AdminError: 字段缺失/布尔/非整数/负数/超 uint64 上界，或不是已提交配置来源。

    Note:
        只认 inspect-state 的 committed_conf_index，绝不用 CLUSTER_NODES 或其它字段回退：
        目标是让引擎在期望索引不符时拒绝，避免按过期现场入队。
    """

    if js_membership.get("source") != "conf":
        raise AdminError("已提交成员配置不可用（source="
                         f"{js_membership.get('source')}）：替换投票成员需要 source=conf 的"
                         "已提交配置，请先让节点播种并提交成员配置")
    js_index = js_membership.get("committed_conf_index")
    # bool 是 int 的子类：必须显式排除，否则 True/False 会被当成 1/0。
    if isinstance(js_index, bool) or not isinstance(js_index, int):
        raise AdminError("inspect-state 的 committed_conf_index 缺失或不是整数："
                         "无法确认期望配置索引（旧二进制？）")
    if js_index < 0:
        raise AdminError(f"committed_conf_index 不能为负（得到 {js_index}）")
    if js_index > k_max_conf_index:
        raise AdminError(f"committed_conf_index 超出 uint64 上界（得到 {js_index}）：现场不可信")
    return js_index


def _validate_role_ids(v_ids, str_role: str) -> list:
    """校验 membership 里的一个角色数组，返回其副本；失败即拒绝，不做任何规范化。

    Args:
        v_ids: inspect-state 给出的角色数组（voters 或 learners）。
        str_role: 角色名，仅用于报错。

    Returns:
        与输入等序的字符串 ID 列表（未 strip、未去重）。

    Raises:
        AdminError: 不是 JSON 数组、含非字符串/空串、有重复、含逗号或首尾空白。

    Note:
        这些 ID 会拼进 --voters/--learners 的逗号分隔 CSV 并交给引擎：任何需要规范化
        （去空白、转字符串）的取值都说明现场不可信，因此一律 fail-closed 而不是修正。
    """

    if not isinstance(v_ids, list):
        raise AdminError(f"inspect-state 的 {str_role} 不是 JSON 数组：现场不可信，拒绝入队")
    v_result = []
    set_seen = set()
    for js_id in v_ids:
        if not isinstance(js_id, str) or not js_id:
            raise AdminError(f"inspect-state 的 {str_role} 含非字符串或空 ID：拒绝入队")
        if js_id != js_id.strip() or "," in js_id:
            raise AdminError(f"inspect-state 的 {str_role} 含带逗号或首尾空白的 ID "
                             f"{js_id!r}：会破坏 CSV 解析，拒绝入队")
        if js_id in set_seen:
            raise AdminError(f"inspect-state 的 {str_role} 含重复 ID {js_id!r}：现场不可信")
        set_seen.add(js_id)
        v_result.append(js_id)
    return v_result


def _require_node_arg(args, str_attr: str, str_flag: str) -> str:
    """取必填的 --<flag> 参数，拒绝为空的节点 ID。

    Raises:
        AdminError: 取值为空。
    """

    str_node = str(getattr(args, str_attr, "") or "").strip()
    if not str_node:
        raise AdminError(f"{str_flag} 不能为空")
    return str_node


def cmd_cluster_promote_replacement(args) -> int:
    """入队一条替换投票成员的变更：退休 <retired>，把 learner <target> 升为投票成员。

    Checks（除防空/队列检查外，全部取自**同一次** _current_sets 的已提交配置现场）：

    - 退役与目标 ID 必须不同且非空；
    - voters/learners 是合法 JSON 角色数组（唯一、非空字符串、无逗号/首尾空白，不做规范化）；
    - 已提交配置可用（source=conf，committed_conf_index 为严格非负 uint64 整数）；
    - retired 不得出现在 voters 或 learners；
    - target 必须只在 learners（不能已是 voter/其它身份）；
    - 本节点队列里无未完成的成员变更；
    - 晋升后投票集 quorum（floor(N/2)+1）必须与旧投票集相同，替换不改变多数派门槛。

    Raises:
        AdminError: 任一检查失败。
    """

    str_retired = _require_node_arg(args, "retired", "--retired")
    str_target = _require_node_arg(args, "target", "--target")
    if str_retired == str_target:
        raise AdminError("--retired 与 --target 不能是同一节点")
    _ensure_no_pending_change(args)
    # 只读一次：voters/learners/token 与期望索引必须来自同一快照。
    _, _, js_membership = _current_sets(args)
    v_voters = _validate_role_ids(js_membership.get("voters"), "voters")
    v_learners = _validate_role_ids(js_membership.get("learners"), "learners")
    set_learners = set(v_learners)
    if not v_voters:
        raise AdminError("inspect-state 的 voters 为空：没有可替换的投票集，拒绝入队")
    if set(v_voters) & set_learners:
        raise AdminError("inspect-state 的 voters 与 learners 重叠：现场不可信，拒绝入队")
    n_conf_index = _expected_conf_index(js_membership)
    if str_retired in v_voters or str_retired in set_learners:
        raise AdminError(f"{str_retired} 仍是当前成员（voter 或 learner）：退休须是已被移除的"
                         "节点；替换的前提是旧成员已经不在已提交配置里")
    if str_target in v_voters:
        raise AdminError(f"{str_target} 已是投票成员：无需作为替换目标晋升")
    if str_target not in set_learners:
        raise AdminError(f"{str_target} 不在 learner 集：替换目标必须先 add-learner 并追平，"
                         "再 promote-replacement")
    v_target_voters = [*v_voters, str_target]
    n_old_quorum = len(v_voters) // 2 + 1
    n_new_quorum = len(v_target_voters) // 2 + 1
    if n_old_quorum != n_new_quorum:
        raise AdminError(
            f"本替换会把投票集从 {len(v_voters)} 票扩到 {len(v_target_voters)} 票，quorum "
            f"从 {n_old_quorum} 升到 {n_new_quorum}：该替换序列不满足“多数派门槛不变”条件，"
            "拒绝入队；普通扩容是另一条独立流程，不在 promote-replacement 内进行")
    v_target_learners = [str_other for str_other in v_learners if str_other != str_target]
    return _enqueue_replacement(v_target_voters, v_target_learners, str_retired,
                                str_target, n_conf_index, args)


def _enqueue_replacement(v_voters, v_learners, str_retired, str_target, n_conf_index,
                         args) -> int:
    """把替换成员的变更写入本节点队列（原生 bootstrap-cluster-promote-replacement）。

    Args:
        v_voters: 目标投票成员（已含 target）。
        v_learners: 目标 learner（已移除 target）。
        str_retired: 被替换的已退役节点 ID。
        str_target: 新晋升的节点 ID。
        n_conf_index: 期望的已提交配置索引。
        args: 命令行参数，读取 storage_root、server_bin 与 json。

    Returns:
        进程退出码。0 表示已入队（status=QUEUED），不代表已生效。

    Raises:
        AdminError: 原生命令失败，或未返回显式的 status=QUEUED（旧二进制/协议不符）。

    Note:
        使用独立的原生子命令而非 bootstrap-cluster-membership：不做新旧二进制语义
        混用，未知该命令的旧二进制会以非 0 退出被 run_bootstrap_json 报出；即便旧二进制
        忽略未知参数，也绝不把不可解析/空输出当成成功——必须显式 status=QUEUED。
    """

    if not v_voters:
        raise AdminError("目标投票集为空：集群必须至少保留一个投票成员")
    v_argv = ["bootstrap-cluster-promote-replacement",
              "--retired", str_retired,
              "--target", str_target,
              "--expected-conf-index", str(n_conf_index),
              "--voters", ",".join(v_voters)]
    if v_learners:
        v_argv.extend(["--learners", ",".join(v_learners)])
    obj_result, _, _ = run_bootstrap_json(v_argv, args.storage_root, args.server_bin)
    if obj_result is None:
        raise AdminError("无法确认生效状态：引擎未返回结构化入队结果（不提供 "
                         "bootstrap-cluster-promote-replacement 的旧二进制？）")
    if str(obj_result.get("status", "")) != "QUEUED":
        raise AdminError(f"引擎未确认已入队（status={obj_result.get('status')!r}）："
                         "不推定成功，请用 queue inspect 排查")
    if args.json:
        print(json.dumps(obj_result, ensure_ascii=False, sort_keys=True))
        return 0
    print(f"已入队（status={obj_result.get('status')}，"
          f"admin_op_id={obj_result.get('admin_op_id')}）；"
          "服务启动后由 Leader 经 Raft 提交，入队成功不等于已生效。")
    if obj_result.get("warning"):
        print(str(obj_result["warning"]))
    return 0


def cmd_cluster_remove(args) -> int:
    """从投票集或 learner 集移除节点并入队；不能移除最后一个投票成员。"""

    str_node = _require_node(args)
    _ensure_no_pending_change(args)
    v_voters, v_learners, _ = _current_sets(args)
    if str_node in v_voters:
        v_target = [str_other for str_other in v_voters if str_other != str_node]
        if not v_target:
            raise AdminError(f"{str_node} 是最后一个投票成员：移除会让集群失去 quorum，拒绝入队")
        return _enqueue_target(v_target, v_learners, args)
    if str_node in v_learners:
        return _enqueue_target(
            v_voters, [str_other for str_other in v_learners if str_other != str_node], args)
    raise AdminError(f"{str_node} 不在投票集也不在 learner 集：没有可移除的成员身份")
