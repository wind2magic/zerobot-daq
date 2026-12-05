"""P5：sp-admin cluster promote-replacement 的纯单元契约（无二进制、无服务）。

只桩掉引擎调用（sp_admin.cluster.run_bootstrap / run_bootstrap_json），核验命令的行为：

1. 正向：5 票集群里 retired 已不在、target 只在 learner，期望索引取 committed_conf_index，
   目标投票集 = 旧 voters + target（保序），target 从 learners 移除；argv 走独立的原生
   bootstrap-cluster-promote-replacement，且带 --expected-conf-index。
2. 反向（必须拒绝，且绝不进入入队）：
   - retired 与 target 相同、任一为空；
   - retired 仍在 voters 或 learners（未移除的旧成员）；
   - target 不在 learners / 已是 voter；
   - quorum 会变（如旧 3 票 + target → 4 票，floor(N/2)+1 从 2 跳到 3）；
   - committed_conf_index 缺失、布尔、负数、非整数；
   - source 不是 conf（已提交配置不可用）；
   - 本节点队列已有未完成变更。
3. 结果协议：引擎没给结构化结果、或 status 不是 QUEUED 时一律报错，不推定成功。

判别性：
- 把 retired 是否仍在校验去掉 → 未移除旧成员用例返回 0，断言失败；
- 用 CLUSTER_NODES / 字段回退代替 committed_conf_index → 缺失索引用例不再报错；
- 把 acquire 的 op 收窄回只有 cluster_change_membership → 新 op 在途用例不再被拦；
- 改用通用 bootstrap-cluster-membership → argv[0] 断言失败。
"""

from __future__ import annotations

import json
import sys
from pathlib import Path

import pytest

k_python_root = Path(__file__).resolve().parents[1]
if str(k_python_root) not in sys.path:
    sys.path.insert(0, str(k_python_root))

from sp_admin import cluster  # noqa: E402
from sp_admin.common import AdminError  # noqa: E402


# 构造函数默认值哨兵：与显式 None（"引擎无结构化结果"）区分开，避免后者被误当成默认成功。
k_default_result = object()


class _FakeEngine:
    """记录引擎调用并按现场返回 inspect-state / 队列 / 入队结果。"""

    def __init__(self, js_membership: dict, v_queue_entries=(),
                 obj_result=k_default_result):
        self.js_membership = js_membership
        self.v_queue_entries = list(v_queue_entries)
        # 只有未显式传参（哨兵）才用默认成功结果；显式 None 原样保留为"无结构化结果"。
        self.obj_result = ({
            "status": "QUEUED", "admin_op_id": "b" * 64, "queue_seq": 4,
            "commands": [{"admin_op_id": "b" * 64, "queue_seq": 4,
                          "action": "bootstrap-cluster-promote-replacement"}],
            "targets": {}} if obj_result is k_default_result else obj_result)
        self.v_json = []
        self.v_plain = []

    def plain(self, v_argv, _root, _bin, n_allow_exit=0):
        self.v_plain.append(list(v_argv))
        if v_argv[:1] == ["inspect-state"]:
            return "membership: " + json.dumps(self.js_membership) + "\n"
        if v_argv[:1] == ["inspect-admin-queue"]:
            return json.dumps({"entries": self.v_queue_entries}) + "\n"
        return ""

    def json(self, v_argv, _root, _bin, opt_stdin=None):
        self.v_json.append(list(v_argv))
        if self.obj_result is None:
            return None, "", ""
        return self.obj_result, json.dumps(self.obj_result), ""


def _membership(v_voters, v_learners, n_committed=7, str_source="conf"):
    js = {"source": str_source, "conf_index": n_committed, "drift": True,
          "voters": list(v_voters), "learners": list(v_learners)}
    if n_committed is not None:
        js["committed_conf_index"] = n_committed
    return js


def _args(**kwargs):
    import types

    js_base = dict(storage_root="/tmp/x", server_bin="/tmp/bin", json=True,
                   retired="node-5", target="node-6")
    js_base.update(kwargs)
    return types.SimpleNamespace(**js_base)


@pytest.fixture()
def install(monkeypatch):
    """把假引擎装进 cluster 模块，返回安装函数。"""

    def _install(engine: _FakeEngine) -> _FakeEngine:
        monkeypatch.setattr(cluster, "run_bootstrap", engine.plain)
        monkeypatch.setattr(cluster, "run_bootstrap_json", engine.json)
        return engine

    return _install


def _six_voters():
    # 6 票 quorum=floor(6/2)+1=4；补齐到 7 票 quorum=floor(7/2)+1=4 不变（合法替换上限）。
    return ["node-1", "node-2", "node-3", "node-4", "node-5", "node-7"]


def test_positive_builds_native_argv_and_target_sets(install, capsys):
    engine = install(_FakeEngine(_membership(
        ["node-1", "node-2", "node-3", "node-4"], ["node-6", "node-7"])))

    assert cluster.cmd_cluster_promote_replacement(_args()) == 0
    assert len(engine.v_json) == 1, engine.v_json
    v_argv = engine.v_json[0]
    assert v_argv[0] == "bootstrap-cluster-promote-replacement"
    assert v_argv[1:3] == ["--retired", "node-5"]
    assert v_argv[3:5] == ["--target", "node-6"]
    assert v_argv[5:7] == ["--expected-conf-index", "7"]
    assert v_argv[7:9] == ["--voters", "node-1,node-2,node-3,node-4,node-6"]
    assert v_argv[9:11] == ["--learners", "node-7"]
    # 必须以显式 status=QUEUED 作为成功判据；--json 输出结构化结果。
    js_out = json.loads(capsys.readouterr().out)
    assert js_out["status"] == "QUEUED"
    # 只读一次已提交现场：voters/learners/expected index 必须来自同一快照。
    v_inspect = [v for v in engine.v_plain if v[:1] == ["inspect-state"]]
    assert len(v_inspect) == 1, engine.v_plain


def test_positive_six_voter_replacement_keeps_quorum(install, capsys):
    # 旧 6 票 quorum=4；换入 +1 后 7 票 quorum 仍是 4。
    # retired 必须是已不在基线六票里的节点（默认 node-5 仍在 _six_voters 中，不能复用）。
    engine = install(_FakeEngine(_membership(_six_voters(), ["node-6"])))
    assert cluster.cmd_cluster_promote_replacement(_args(retired="retired-absent")) == 0
    v_argv = engine.v_json[0]
    assert v_argv[1:3] == ["--retired", "retired-absent"]
    assert v_argv[7:9] == ["--voters",
                           "node-1,node-2,node-3,node-4,node-5,node-7,node-6"]
    capsys.readouterr()


def test_positive_without_learners_omits_flag(install, capsys):
    engine = install(_FakeEngine(_membership(["node-1", "node-2"], ["node-6"])))
    assert cluster.cmd_cluster_promote_replacement(_args()) == 0
    v_argv = engine.v_json[0]
    assert "--learners" not in v_argv, v_argv
    capsys.readouterr()


@pytest.mark.parametrize("kwargs", [
    {"retired": "node-5", "target": "node-5"},
    {"retired": "", "target": "node-6"},
    {"retired": "node-5", "target": "  "},
])
def test_rejects_bad_ids(install, kwargs, capsys):
    engine = install(_FakeEngine(_membership(["node-1", "node-2"], ["node-6"])))
    with pytest.raises(AdminError):
        cluster.cmd_cluster_promote_replacement(_args(**kwargs))
    assert engine.v_json == []
    capsys.readouterr()


@pytest.mark.parametrize("v_voters, v_learners", [
    (["node-1", "node-5"], ["node-6"]),           # retired 仍是 voter
    (["node-1"], ["node-5", "node-6"]),           # retired 仍是 learner
])
def test_rejects_unremoved_retired(install, v_voters, v_learners, capsys):
    engine = install(_FakeEngine(_membership(v_voters, v_learners)))
    with pytest.raises(AdminError):
        cluster.cmd_cluster_promote_replacement(_args())
    assert engine.v_json == []
    capsys.readouterr()


@pytest.mark.parametrize("v_voters, v_learners", [
    (["node-1", "node-2"], ["node-7"]),           # target 不在 learners
    (["node-1", "node-2", "node-6"], ["node-6"]),  # target 已是 voter
    ([], ["node-6"]),                              # voters 为空
])
def test_rejects_non_learner_target(install, v_voters, v_learners, capsys):
    engine = install(_FakeEngine(_membership(v_voters, v_learners)))
    with pytest.raises(AdminError):
        cluster.cmd_cluster_promote_replacement(_args())
    assert engine.v_json == []
    capsys.readouterr()


def test_rejects_quorum_change_three_to_four(install, capsys):
    # 旧 3 票 quorum=floor(3/2)+1=2；补齐为 4 票 quorum=floor(4/2)+1=3 → 拒绝。
    engine = install(_FakeEngine(_membership(["node-1", "node-2", "node-3"], ["node-6"])))
    with pytest.raises(AdminError):
        cluster.cmd_cluster_promote_replacement(_args())
    assert engine.v_json == []
    capsys.readouterr()


@pytest.mark.parametrize("js_override", [
    {"committed_conf_index": None},
    {"committed_conf_index": True},
    {"committed_conf_index": False},
    {"committed_conf_index": -1},
    {"committed_conf_index": "7"},
    {"committed_conf_index": 3.0},
])
def test_rejects_malformed_committed_index(install, js_override, capsys):
    js_membership = _membership(["node-1", "node-2"], ["node-6"])
    js_membership.update(js_override)
    engine = install(_FakeEngine(js_membership))
    with pytest.raises(AdminError):
        cluster.cmd_cluster_promote_replacement(_args())
    assert engine.v_json == []
    capsys.readouterr()


def test_rejects_missing_committed_index(install, capsys):
    # 只回退到 CLUSTER_NODES/字段别名不算数：缺 committed_conf_index 必须报错。
    engine = install(_FakeEngine(_membership(["node-1", "node-2"], ["node-6"],
                                             n_committed=None)))
    with pytest.raises(AdminError):
        cluster.cmd_cluster_promote_replacement(_args())
    assert engine.v_json == []
    capsys.readouterr()


def test_rejects_non_conf_source(install, capsys):
    engine = install(_FakeEngine(_membership(["node-1", "node-2"], ["node-6"],
                                             str_source="legacy_config")))
    with pytest.raises(AdminError):
        cluster.cmd_cluster_promote_replacement(_args())
    assert engine.v_json == []
    capsys.readouterr()


@pytest.mark.parametrize("js_roles", [
    {"voters": "node-1,node-2", "learners": ["node-6"]},       # voters 不是数组
    {"voters": ["node-1", "node-2"], "learners": None},        # learners 缺失
    {"voters": ["node-1", "node-1"], "learners": ["node-6"]},  # voters 重复
    {"voters": ["node-1", "node-2"], "learners": ["node-6", "node-6"]},  # learners 重复
    {"voters": ["node-1", ""], "learners": ["node-6"]},        # 空串 ID
    {"voters": ["node-1", "node-2"], "learners": [6]},         # 非字符串 ID
    {"voters": ["node-1", " node-2"], "learners": ["node-6"]},  # 首尾空白
    {"voters": ["node-1", "node-2,"], "learners": ["node-6"]},  # 逗号
    {"voters": ["node-1", "node-2"], "learners": ["node-6", "node-1"]},  # 角色重叠
])
def test_rejects_malformed_role_arrays(install, js_roles, capsys):
    # 角色数组不做任何规范化：任何需要修正的取值都 fail-closed。
    js_membership = _membership(["node-1", "node-2"], ["node-6"])
    js_membership.update(js_roles)
    engine = install(_FakeEngine(js_membership))
    with pytest.raises(AdminError):
        cluster.cmd_cluster_promote_replacement(_args())
    assert engine.v_json == []
    capsys.readouterr()


def test_rejects_index_over_uint64(install, capsys):
    engine = install(_FakeEngine(_membership(["node-1", "node-2"], ["node-6"],
                                             n_committed=(1 << 64))))
    with pytest.raises(AdminError):
        cluster.cmd_cluster_promote_replacement(_args())
    assert engine.v_json == []
    capsys.readouterr()


@pytest.mark.parametrize("str_op", ["cluster_change_membership",
                                    "cluster_promote_replacement"])
def test_rejects_pending_change_either_op(install, str_op, capsys):
    engine = install(_FakeEngine(
        _membership(["node-1", "node-2"], ["node-6"]),
        v_queue_entries=[{"op": str_op, "state": "pending", "seq": 9}]))
    with pytest.raises(AdminError):
        cluster.cmd_cluster_promote_replacement(_args())
    assert engine.v_json == []
    capsys.readouterr()


def test_pending_blocks_even_with_other_op_states(install, capsys):
    # acked 不阻塞：只有 pending/applied/failed/blocked 才算未完成。
    engine = install(_FakeEngine(
        _membership(["node-1", "node-2"], ["node-6"]),
        v_queue_entries=[{"op": "cluster_promote_replacement", "state": "acked", "seq": 1}]))
    assert cluster.cmd_cluster_promote_replacement(_args()) == 0
    assert len(engine.v_json) == 1
    capsys.readouterr()


def test_rejects_unparseable_result(install, capsys):
    # 旧二进制没有结构化结果：不得把空/不可解析输出当成成功。
    engine = _FakeEngine(_membership(["node-1", "node-2"], ["node-6"]), obj_result=None)
    install(engine)
    with pytest.raises(AdminError):
        cluster.cmd_cluster_promote_replacement(_args())
    capsys.readouterr()


@pytest.mark.parametrize("str_status", ["PENDING", "COMMITTED", "", "queued"])
def test_rejects_non_queued_status(install, str_status, capsys):
    engine = _FakeEngine(_membership(["node-1", "node-2"], ["node-6"]),
                         obj_result={"status": str_status, "admin_op_id": "b" * 64})
    install(engine)
    with pytest.raises(AdminError):
        cluster.cmd_cluster_promote_replacement(_args())
    capsys.readouterr()


def test_text_output_only_claims_queued(install, capsys):
    install(_FakeEngine(_membership(["node-1", "node-2"], ["node-6"])))
    assert cluster.cmd_cluster_promote_replacement(_args(json=False)) == 0
    str_out = capsys.readouterr().out
    assert "已入队" in str_out
    assert "经 Raft 提交" in str_out
    # 生产文案是"入队成功不等于已生效"；断言语义（不宣称已生效），不绑定同义措辞。
    assert "不等于已生效" in str_out
