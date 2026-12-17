"""队列/在线边界的逐条核验与取证（批次 5 §7.1；审计 B5-6.7-09）。

审计结论是「AGENTS.md 描述 sp_admin 具备迁移、巡检、回收、备份恢复，实际只有
project/token/user 三组子命令」；后经批次 4/5 补齐 feature/queue/gc/cluster 与
backup/restore/export-training。本模块把 §7.1 要求的「队列/在线边界与批次 4 对齐」落成
**可执行的契约**：既钉住 sp_admin 的离线入队面，又在真实二进制上逐条取证在线/离线/无入口
三类边界，并把与批次 4 登记不一致的文档行显式登记为白名单（差异消失不报错，出现**新**差异
就失败）。

逐条核验结论（以实现与批次 4 登记为准）

| 动作 | 入口 | 须停机 | 生效方式 |
|---|---|---|---|
| 建项目 / 签发与吊销令牌 / 建用户 / 禁用启用 / 授权撤权 / 撤销会话 | sp-admin 的 project/token/user；引擎 bootstrap-* | 是（须取到本机 Raft 库 LOCK） | 写本节点队列 admin_queue/<seq>，节点启动后由消费器按序经 Raft 提交（include/engine/bootstrap.h） |
| 启用复制功能标记（safe_blob_gc / chunkref_index / conversion_cancel_resolution） | sp-admin feature（离线入队）；在线 /v1/admin/features/* | 离线入口须停机；在线入口不需 | 同上（离线）／在线 Raft 提交 |
| admin_result_v1 | **只有**在线 POST /v1/admin/features/admin-result-v1 | 否 | 在线（批次 4 已登记「没有停机离线启用入口」，本清单确认属实） |
| 巡检 / 回收 / 快照 / GC | **无 CLI**：由服务端维护循环（main.cpp 的 threadMaintenance → api.runMaintenance）自动执行 | — | 服务端自动 |
| 备份 / 恢复 | sp-admin backup / restore（取同一把实例锁；在线 /v1/admin/* 无入口） | 是 | 文件级冷备份/恢复，不改业务键 |
| 项目记录键空间迁移 | 引擎离线入口 storage-server migrate-state（启动时自动执行同一迁移）；sp-admin **无**入口 | 是 | 本机本地 WriteBatch，不经 Raft（与队列是两回事） |
| 训练导出 | sp-admin export-training（离线封装快照暂存目录 + 只读 ChunkStore；在线 /v1/admin/* 无入口） | 是 | 不写业务键；输出确定性交付包；见 docs/distributed-operations.md「训练交付导出」 |
| 队列失败诊断 / 确认 | **已实现**（批次 4 R08 后半）：离线 inspect-admin-queue（脱敏、--status/--json、运行中 exit 2）与 ack-admin-queue-failure --seq N [--admin-op-id]（幂等；pending/applied 拒绝；回执与移除同批落盘）；sp-admin 侧为 queue inspect / queue ack-failure | 引擎子命令 + sp-admin queue 组 | 已提供 |
"""

from __future__ import annotations

import argparse
import json
import os
import random
import re
import subprocess
import sys
import types
import uuid
from pathlib import Path

import pytest
import requests

import sp_server

k_repo_root = Path(__file__).resolve().parents[2]
k_python_root = k_repo_root / "python"
if str(k_python_root) not in sys.path:
    sys.path.insert(0, str(k_python_root))

from sp_admin import adminqueue, cli, feature, projects, users  # noqa: E402
from sp_admin.common import AdminError  # noqa: E402

# ---------------------------------------------------------------------------
# 契约表：sp_admin 离线面的完整清单（新增/删除子命令必须同时改这里）
# ---------------------------------------------------------------------------

k_leaf_surface = frozenset({
    ("project", "create"), ("project", "list"),
    ("token", "issue"), ("token", "list"), ("token", "revoke"), ("token", "revoke-all"),
    ("user", "create"), ("user", "list"), ("user", "grant-project"),
    ("user", "revoke-project"), ("user", "disable"), ("user", "enable"),
    ("user", "revoke-sessions"),
    ("feature", "status"),
    ("feature", "enable-safe-blob-gc"),
    ("feature", "enable-chunkref-index"),
    ("feature", "enable-conversion-cancel-resolution"),
    ("queue", "inspect"), ("queue", "ack-failure"),
    ("gc", "dispose-tombstone"),
    # §6.3：装配所有权（epoch / 租约 / 总期限）复制边界的启用入口。
    ("feature", "enable-resumable-upload-assembly"),
    # B4-R05：撤销按 Raft 顺序裁决（credential_order_v1）复制边界的启用入口。
    ("feature", "enable-credential-order-v1"),
    # P3-1 W5：Raft 成员配置（只读状态 / 入队单步变更）。add-learner/promote/remove 是
    # 同一底层入口（bootstrap-cluster-membership）的三个语义化形状，按当前已提交配置算出
    # 目标集合后入队；入队成功不等于已生效，回归见 test_cluster_membership_admin.py。
    ("cluster", "status"), ("cluster", "set"),
    ("cluster", "add-learner"), ("cluster", "promote"), ("cluster", "remove"),
    # P5：已退休投票成员用 learner 替换（原生 bootstrap-cluster-promote-replacement）。
    ("cluster", "promote-replacement"),
    # Placement 迁移与修复任务：只入队（须停机），状态查询走本节点已应用状态。
    ("placement", "status"), ("placement", "migrate"),
    ("repair", "status"), ("repair", "retry"), ("repair", "cancel"),
    # 血缘离线工具：check 只读校验，pack 生成新交接目录；不联网、不改平台。
    ("lineage", "check"), ("lineage", "pack"),
    # 采集任务交接/采集/证据导出：unpack-issue/verify/pack-return/export/pack-capture
    # 为纯文件操作；publish-capture 在联网端核验后用 StorageClient 发布两个包
    # （不调用 /returns，也不经离线管理队列）。
    ("collection", "unpack-issue"), ("collection", "verify"),
    ("collection", "pack-return"), ("collection", "export"),
    ("collection", "pack-capture"), ("collection", "publish-capture"),
    # 线上反馈：pack 离线打包；receive 联网接收并发布；receipts 只读本地；
    # migrate-pins 默认试运行，--apply 时联网 adopt 旧 pin。
    ("feedback", "pack"), ("feedback", "receive"),
    ("feedback", "receipts"), ("feedback", "migrate-pins"),
    # 诊断/适配叶子：recorder-facts 由录制方明示事实生成离线采集与反馈描述；
    # aggregate 按固定时间窗汇总线上尝试（仅诊断，不触发复采）。
    ("feedback", "recorder-facts"), ("feedback", "aggregate"),
})

# 十二组：新增 collection（采集交接/证据导出）与 feedback（线上反馈）；两组混合
# 纯文件工具与联网接收/发布子命令，但都不经离线管理队列改状态。
# placement/repair 只入队、须停机。
k_groups = frozenset({"project", "token", "user", "feature", "queue", "gc", "cluster",
                       "placement", "repair", "lineage", "collection", "feedback"})
# 顶层叶子命令（无子解析器）：冷备份/恢复与训练交付导出（都须停机、只读）。
k_top_leaf_commands = frozenset({"backup", "restore", "export-training"})

# 改状态子命令 -> 唯一/收敛的 bootstrap 入队命令；kwargs 是该 handler 需要的参数形状。
k_offline_queue_actions = (
    ("cmd_project_create", "project create", "bootstrap-project", {}),
    ("cmd_token_issue", "token issue", "bootstrap-token", {"project": "a" * 32}),
    ("cmd_token_revoke", "token revoke", "bootstrap-revoke-token", {"digest": "e" * 64}),
    ("cmd_token_revoke_all", "token revoke-all", "bootstrap-revoke-all-tokens",
     {"project": "a" * 32}),
    ("cmd_user_create", "user create", "bootstrap-user", {"project": ["a" * 32]}),
    ("cmd_user_grant_project", "user grant-project", "bootstrap-grant-project",
     {"project": "a" * 32}),
    ("cmd_user_revoke_project", "user revoke-project", "bootstrap-revoke-project",
     {"project": "a" * 32}),
    ("cmd_user_disable", "user disable", "bootstrap-disable-user", {}),
    ("cmd_user_enable", "user enable", "bootstrap-enable-user", {}),
    ("cmd_user_revoke_sessions", "user revoke-sessions", "bootstrap-revoke-user-sessions", {}),
    ("cmd_feature_enable_safe_blob_gc", "feature enable-safe-blob-gc",
     "bootstrap-enable-safe-blob-gc", {}),
    ("cmd_feature_enable_chunkref_index", "feature enable-chunkref-index",
     "bootstrap-enable-chunkref-index", {}),
    ("cmd_feature_enable_conversion_cancel_resolution",
     "feature enable-conversion-cancel-resolution",
     "bootstrap-enable-conversion-cancel-resolution", {}),
    # §6.3：装配所有权语义的复制边界（cv=3 启用命令，离线入队）。
    ("cmd_feature_enable_resumable_upload_assembly",
     "feature enable-resumable-upload-assembly",
     "bootstrap-enable-resumable-upload-assembly", {}),
    # B4-R05：撤销顺序语义的复制边界（cv=3 启用命令，离线入队）。
    ("cmd_feature_enable_credential_order_v1",
     "feature enable-credential-order-v1",
     "bootstrap-enable-credential-order-v1", {}),
)

# 只读子命令：直读本节点 MetaState，不进队列（队列语义只属于改状态命令）。
k_readonly_actions = (
    ("cmd_project_list", "project list", "bootstrap-list-projects", {}),
    ("cmd_token_list", "token list", "bootstrap-list-tokens", {"project": "a" * 32}),
    ("cmd_user_list", "user list", "bootstrap-list-users", {}),
    ("cmd_feature_status", "feature status", "bootstrap-feature-status", {}),
)

# 确实没有入口的动作：不得出现在 sp_admin 的任何一层子命令里。
# repair 现在有入口（status/retry/cancel），不再是"无入口动作"。
k_no_entry_actions = ("migrate", "migration",
                      "inspect-state", "snapshot", "scrub", "compact",
)

# 在线管理入口（含必需的查询参数）：GET 得到 200 即证明入口存在且管理员可用。
k_admin_routes = (("/v1/admin/projects", None), ("/v1/admin/tokens", "project_id"),
                  ("/v1/admin/users", None), ("/v1/admin/features", None))


def _leaf_parsers(parser: argparse.ArgumentParser):
    v_subs = [a for a in parser._actions if isinstance(a, argparse._SubParsersAction)]
    if not v_subs:
        yield parser
        return
    for v_sub in v_subs:
        for v_choice in v_sub.choices.values():
            yield from _leaf_parsers(v_choice)


def _subparsers(parser: argparse.ArgumentParser):
    for action in parser._actions:
        if isinstance(action, argparse._SubParsersAction):
            return action
    return None


def _args(**kwargs) -> types.SimpleNamespace:
    js_base = dict(storage_root=None, server_bin=None, json=False, include_pending=False,
                   name="demo", project_id="a" * 32, write=False, project="a" * 32,
                   digest="e" * 64, username="alice", display_name="Alice",
                   user_id="d" * 32, password="correct-horse-battery")
    js_base.update(kwargs)
    return types.SimpleNamespace(**js_base)


@pytest.fixture()
def queued_calls(monkeypatch):
    """把三个子命令模块的引擎调用换成记录器：既能断言 argv，又不依赖二进制。"""

    v_calls = {"json": [], "plain": []}

    def _fake_json(v_argv, _root, _bin, opt_stdin=None):
        v_calls["json"].append(list(v_argv))
        js_result = {"status": "QUEUED", "admin_op_id": "b" * 64, "queue_seq": 3,
                     "commands": [{"admin_op_id": "b" * 64, "queue_seq": 3,
                                   "action": v_argv[0]}],
                     "targets": {}}
        if v_argv[0] == "bootstrap-token":
            js_result["token"] = "c" * 64
        return js_result, "", ""

    def _fake_plain(v_argv, _root, _bin, opt_stdin=None):
        v_calls["plain"].append(list(v_argv))
        if v_argv[0] == "bootstrap-list-projects":
            return json.dumps({"projects": [{"project_id": "a" * 32, "name": "demo",
                                             "state": "applied", "queue_seq": None}]}) + "\n"
        if v_argv[0] == "bootstrap-list-users":
            return json.dumps({"users": [{"user_id": "d" * 32, "username": "alice",
                                          "name_normalized": "alice", "state": "applied",
                                          "queue_seq": None}]}) + "\n"
        if v_argv[0] == "bootstrap-list-tokens":
            return "e" * 64 + " write active\n"
        if v_argv[0] == "bootstrap-feature-status":
            return ("safe_blob_gc: 未启用\nchunkref_index: 未启用\n"
                    "conversion_cancel_resolution: 未启用\n")
        return ""

    for module in (projects, users, feature):
        monkeypatch.setattr(module, "run_bootstrap_json", _fake_json)
        monkeypatch.setattr(module, "run_bootstrap", _fake_plain)
    return v_calls


# ---------------------------------------------------------------------------
# 第 1 部分：离线 CLI 面（无需二进制）
# ---------------------------------------------------------------------------


def test_cli_surface_is_exactly_the_registered_set():
    """sp_admin 的叶子子命令集合固定为十二组 + backup/restore/export-training；多一条少一条都必须改本契约。"""

    parser = cli.build_parser()
    action = _subparsers(parser)
    assert action is not None
    assert set(action.choices) == k_groups | k_top_leaf_commands
    v_surface = set()
    for str_group, p_group in action.choices.items():
        p_sub = _subparsers(p_group)
        if p_sub is None:
            assert str_group in k_top_leaf_commands, str_group
            v_surface.add((str_group, ""))
            continue
        for str_leaf in p_sub.choices:
            v_surface.add((str_group, str_leaf))
    assert v_surface - {(str_group, "") for str_group in k_top_leaf_commands} == k_leaf_surface
    for p_leaf in _leaf_parsers(parser):
        str_fn = p_leaf._defaults.get("fn")
        assert str_fn and callable(cli.resolve_handler(str_fn)), p_leaf.prog


@pytest.mark.parametrize("str_action", k_no_entry_actions)
def test_no_entry_action_is_not_a_subcommand(str_action):
    """迁移/巡检/回收等没有 CLI 入口：argparse 必须以 2 退出。"""

    path_root = Path(os.environ.get("TMPDIR", "/tmp")) / f"sp-ops-noentry-{uuid.uuid4().hex[:8]}"
    path_root.mkdir(parents=True, exist_ok=True)
    res = _run_cli([str_action], path_root)
    assert res.returncode == 2, (res.returncode, res.stdout, res.stderr)
    assert "invalid choice" in res.stderr, res.stderr
    path_root.rmdir()


def test_mutating_subcommands_only_enqueue_bootstrap_commands(queued_calls, capsys):
    """逐条核验：每个改状态子命令都只走一处 bootstrap-* 入队，退出码 0 只表示入队。"""

    for str_fn, str_label, str_expected, js_kwargs in k_offline_queue_actions:
        queued_calls["json"].clear()
        queued_calls["plain"].clear()
        assert cli.resolve_handler(str_fn)(_args(**js_kwargs)) == 0, str_label
        assert [v[0] for v in queued_calls["json"]] == [str_expected], str_label
        # CLI 只允许调 bootstrap-*：不得自己开服务、调在线接口或引擎的其它子命令。
        assert all(v[0].startswith("bootstrap-") for v in queued_calls["plain"]), str_label
    capsys.readouterr()


def test_readonly_subcommands_never_enqueue(queued_calls, capsys):
    """只读子命令直读本地状态机：不得出现任何改状态入队调用。"""

    for str_fn, str_label, str_expected, js_kwargs in k_readonly_actions:
        queued_calls["json"].clear()
        queued_calls["plain"].clear()
        assert cli.resolve_handler(str_fn)(_args(**js_kwargs)) == 0, str_label
        # 只读子命令可能先解析目标（如 token list 先列项目），末次调用必须是它的读命令。
        assert queued_calls["plain"][-1][0] == str_expected, (str_label, queued_calls["plain"])
        assert all(v[0].startswith("bootstrap-list-") or v[0] == "bootstrap-feature-status"
                   for v in queued_calls["plain"]), str_label
        assert queued_calls["json"] == [], str_label
    capsys.readouterr()


def test_queued_output_never_claims_effective(queued_calls, capsys):
    """退出码 0 的措辞必须只声明"已入队"，不得宣称已生效。"""

    assert cli.resolve_handler("cmd_project_create")(_args(name="explicit")) == 0
    str_out = capsys.readouterr().out
    assert "已入队" in str_out
    assert "经 Raft 提交" in str_out
    assert "不表示已生效" in str_out
    for str_claimed in ("已启用", "已吊销", "已禁用", "已撤销", "已生效："):
        assert str_claimed not in str_out, str_out


# ---------------------------------------------------------------------------
# 第 2 部分：与批次 4 登记的不一致之处（白名单式登记）
# ---------------------------------------------------------------------------

# 每条 = (文件, 该文件里仍然存在的那句话的片段, 为什么不一致)。
# 差异被文档修正后本条会失败，提示把白名单删掉；出现白名单外的新漂移同样失败。
# 2026-10-16 更新：原有 8 条里有 7 条已被文档修正（`AGENTS.md` 由“仅三组子命令”改为四组
# `project`/`token`/`user`/`feature`；`distributed-operations.md` 的“引导不经 Raft / 三节点逐台
# 执行 / 只做一次单键写入”等段落在口径修订中改为队列语义），故从白名单删除——这正是本用例
# 的设计意图：**文档修好后白名单必须跟着收窄**，否则它就成了漂移的“许可证”。
# 2026-10-20：最后一处“仅三组、不含备份恢复”已随 export-training 接线改为完整清单。
k_known_registration_diffs = ()

k_drift_probes = (
    (re.compile(r"三组"), "把 sp-admin 说成三组（实际七组 + 顶层命令）"),
    (re.compile(r"不经 Raft"), "把引导说成不经 Raft（实际入队后经 Raft 提交）"),
)
k_drift_probe_files = ("AGENTS.md", "README.md", "docs/distributed-operations.md")
# 合法的"不经 Raft"：项目记录键空间迁移是启动时本地 WriteBatch，不经 Raft。
k_drift_probe_exempt = (re.compile(r"（旧的未知 op 会被旧二进制静默吞掉"),)


def test_registration_diffs_are_all_known_and_probed():
    """逐条列出并钉住与批次 4 登记不一致的文档行；新漂移必须显式登记。"""

    v_missing = [f"{str_rel}: {str_marker[:24]}..."
                 for str_rel, str_marker, _str_why in k_known_registration_diffs
                 if str_marker not in (k_repo_root / str_rel).read_text(encoding="utf-8")]
    assert v_missing == [], f"登记已修正，请更新 k_known_registration_diffs：{v_missing}"

    v_uncovered = []
    for str_rel in k_drift_probe_files:
        for n_line, str_line in enumerate(
                (k_repo_root / str_rel).read_text(encoding="utf-8").splitlines(), 1):
            for re_probe, str_why in k_drift_probes:
                if not re_probe.search(str_line):
                    continue
                if any(re_exempt.search(str_line) for re_exempt in k_drift_probe_exempt):
                    continue
                if any(str_marker in str_line
                       for _str_rel, str_marker, _str_why in k_known_registration_diffs):
                    continue
                v_uncovered.append(f"{str_rel}:{n_line}: {str_why} -> {str_line.strip()[:80]}")
    assert v_uncovered == [], "出现未登记的新漂移：\n" + "\n".join(v_uncovered)


# ---------------------------------------------------------------------------
# 第 3 部分：真实二进制上的三类边界取证
# ---------------------------------------------------------------------------


def _truthy(str_key: str) -> bool:
    return os.environ.get(str_key, "").strip().lower() in {"1", "true", "yes", "on"}


def _server_bin_or_skip() -> Path:
    try:
        return sp_server.server_bin()
    except FileNotFoundError:
        if _truthy("SP_REQUIRE_SERVER_BIN"):
            raise
        pytest.skip("需要已编译的 build/storage-server（先 cmake --build build，"
                    "或用 SP_TEST_SERVER_BIN 指定）")


def _run_cli(v_args, path_root, opt_bin: Path | None = None,
             opt_stdin: str | None = None) -> subprocess.CompletedProcess:
    map_env = dict(os.environ)
    map_env["STORAGE_ROOT"] = str(path_root)
    map_env["SP_SERVER_BIN"] = str(opt_bin or _server_bin_or_skip())
    map_env["PYTHONPATH"] = str(k_python_root) + os.pathsep + map_env.get("PYTHONPATH", "")
    return subprocess.run([sys.executable, "-m", "sp_admin", *v_args], env=map_env,
                          capture_output=True, text=True, input=opt_stdin, check=False)


def _run_engine(v_args, path_root) -> subprocess.CompletedProcess:
    return subprocess.run([str(_server_bin_or_skip()), *v_args],
                          env=dict(os.environ, STORAGE_ROOT=str(path_root)),
                          capture_output=True, text=True, check=False)


@pytest.fixture(scope="module")
def live_cluster(tmp_path_factory):
    """真实单节点集群：项目令牌 + 管理员账号（供在线/离线边界对照）。"""

    _server_bin_or_skip()
    path_root = tmp_path_factory.mktemp("ops-boundary")
    obj = types.SimpleNamespace()
    obj.root = path_root
    obj.project = sp_server.create_project("ops-boundary", path_root)
    obj.token = sp_server.issue_token(obj.project, path_root, b_write=True)
    obj.admin_username = f"admin-{uuid.uuid4().hex[:8]}"
    obj.admin_password = "ops-boundary-admin-pass"
    sp_server.create_user(obj.admin_username, obj.admin_password, [(obj.project, True)],
                          path_root, b_admin=True)
    obj.proc, obj.endpoint = sp_server.launch_server(
        path_root, map_extra_env={"AUTH_LEGACY_TOKEN_MODE": "shadow"},
        str_log_tag="sp-ops-boundary")
    try:
        yield obj
    finally:
        sp_server.terminate(obj.proc)


def _admin_session(obj) -> dict:
    res_login = requests.post(f"{obj.endpoint}/v1/auth/login", timeout=30,
                              json={"username": obj.admin_username,
                                    "password": obj.admin_password, "client": "program"})
    assert res_login.status_code == 200, res_login.text
    return {"Authorization": f"Bearer {res_login.json()['session_token']}"}


def test_bootstrap_write_is_refused_while_service_runs(live_cluster):
    """离线入队的先决条件：服务在跑时取不到本机 Raft 库 LOCK，改状态引导被拒。"""

    res = _run_cli(["project", "create", "--name", "while-running"], live_cluster.root)
    assert res.returncode == 2, (res.returncode, res.stdout, res.stderr)
    assert "管理命令入队失败" in res.stderr, res.stderr
    assert "Resource temporarily unavailable" in res.stderr, res.stderr
    assert "LOCK" in res.stderr, res.stderr


def test_queued_write_is_pending_then_applied_by_startup_consumer(tmp_path):
    """停机入队 → 启动后由消费器按序经 Raft 提交：入队与生效是两件事。"""

    path_root = tmp_path / "queue-root"
    path_root.mkdir()
    str_id = "%032x" % random.getrandbits(128)

    res_create = _run_cli(["project", "create", "--name", "queued-demo", "--id", str_id],
                          path_root)
    assert res_create.returncode == 0, res_create.stderr
    assert "已入队" in res_create.stdout and "经 Raft 提交" in res_create.stdout
    js_list = json.loads(_run_cli(["project", "list", "--json"], path_root).stdout)
    assert js_list["projects"] == [], js_list          # 尚未生效
    js_pending = json.loads(_run_cli(
        ["project", "list", "--include-pending", "--json"], path_root).stdout)
    assert [(item["project_id"], item["state"]) for item in js_pending["projects"]] == \
        [(str_id, "pending")], js_pending

    proc, _str_endpoint = sp_server.launch_server(path_root, str_log_tag="sp-ops-queue")
    sp_server.terminate(proc)

    js_done = json.loads(_run_cli(["project", "list", "--json"], path_root).stdout)
    assert [(item["project_id"], item["state"]) for item in js_done["projects"]] == \
        [(str_id, "applied")], js_done


def test_online_admin_api_covers_management_and_lacks_backup_migrate_export(live_cluster):
    """在线 /v1/admin/* 无备份/恢复/迁移/训练导出入口；前两者与训练导出由停机 CLI 提供。"""

    map_headers = _admin_session(live_cluster)
    for str_path, str_query in k_admin_routes:
        map_params = {str_query: live_cluster.project} if str_query else None
        res = requests.get(f"{live_cluster.endpoint}{str_path}", headers=map_headers,
                           params=map_params, timeout=30)
        assert res.status_code == 200, (str_path, res.status_code, res.text)
    js_features = requests.get(f"{live_cluster.endpoint}/v1/admin/features",
                               headers=map_headers, timeout=30).json()
    assert set(js_features) >= {"safe_blob_gc", "chunkref_index",
                                "conversion_cancel_resolution", "admin_result_v1"}, js_features

    for str_path in ("/v1/admin/backup", "/v1/admin/restore", "/v1/admin/migrate",
                     "/v1/admin/export-training"):
        res = requests.get(f"{live_cluster.endpoint}{str_path}", headers=map_headers, timeout=30)
        assert res.status_code == 404, (str_path, res.status_code, res.text)
        assert res.json()["error"]["code"] == "not_found", res.text

    # 入口存在但按角色拒绝：项目令牌 401（与"没有入口"的 404 区分）。
    res_token = requests.get(f"{live_cluster.endpoint}/v1/admin/projects",
                             headers={"Authorization": f"Bearer {live_cluster.token}"},
                             timeout=30)
    assert res_token.status_code == 401, res_token.text


def test_admin_result_v1_enable_has_online_entry_only(live_cluster):
    """admin_result_v1 的启用边界只有在线 HTTP 路径（批次 4 登记属实，非缺陷）。"""

    map_headers = dict(_admin_session(live_cluster), **{"Idempotency-Key": uuid.uuid4().hex})
    res_online = requests.post(
        f"{live_cluster.endpoint}/v1/admin/features/admin-result-v1",
        headers=map_headers, json={}, timeout=30)
    assert res_online.status_code == 200, res_online.text

    res_cli = _run_cli(["feature", "enable-admin-result-v1"], live_cluster.root)
    assert res_cli.returncode == 2, (res_cli.returncode, res_cli.stdout, res_cli.stderr)
    assert "invalid choice" in res_cli.stderr


def test_engine_offline_entries_are_engine_only(tmp_path):
    """项目记录键空间迁移只存在于引擎离线入口（migrate-state），sp-admin 无对应子命令。"""

    path_root = tmp_path / "engine-ops"
    path_root.mkdir()

    res_migrate = _run_engine(["migrate-state"], path_root)
    assert res_migrate.returncode == 0, res_migrate.stderr
    assert "migrated:" in res_migrate.stdout

    res_inspect = _run_engine(["inspect-state"], path_root)
    assert res_inspect.returncode in (0, 1), res_inspect.stderr
    assert "overall" in res_inspect.stdout

    res_cli = _run_cli(["migrate-state"], path_root)
    assert res_cli.returncode == 2 and "invalid choice" in res_cli.stderr


# ---- 批次 4 R08 后半：sp-admin queue 组的映射契约（并自 feature/b5d-r08-ack）----
def _queue_args(**kwargs) -> types.SimpleNamespace:
    js_base = dict(storage_root=None, server_bin=None, json=False, include_pending=False,
                   status=None, seq="", admin_op_id="")
    js_base.update(kwargs)
    return types.SimpleNamespace(**js_base)


@pytest.mark.parametrize("b_json", [False, True])
def test_queue_inspect_only_calls_the_offline_inspect_entry(monkeypatch, b_json):
    """queue inspect 只调引擎的 inspect-admin-queue；--status/--json 原样转发。"""

    v_calls = []

    def _fake_run(v_argv, _root, _bin, opt_stdin=None):
        v_calls.append(list(v_argv))
        return '{"status":"OK"}\n'

    monkeypatch.setattr(adminqueue, "run_bootstrap", _fake_run)
    rc = adminqueue.cmd_queue_inspect(_queue_args(json=b_json, status=["blocked"]))
    assert rc == 0
    assert v_calls == [["inspect-admin-queue", "--status", "blocked"] + (["--json"] if b_json else [])]


def test_queue_inspect_never_enqueues_and_rejects_unknown_filter(monkeypatch):
    """只读子命令不得出现任何 bootstrap-* 入队调用；未知状态过滤在 CLI 层即拒绝。"""

    v_calls = []

    def _fake_run(v_argv, _root, _bin, opt_stdin=None):
        v_calls.append(list(v_argv))
        return "{}"

    monkeypatch.setattr(adminqueue, "run_bootstrap", _fake_run)
    assert adminqueue.cmd_queue_inspect(_queue_args()) == 0
    assert all(v[0] == "inspect-admin-queue" for v in v_calls)
    with pytest.raises(AdminError):
        adminqueue.cmd_queue_inspect(_queue_args(status=["bogus"]))


def test_queue_ack_failure_maps_to_engine_ack_entry(monkeypatch):
    """queue ack-failure 只调引擎的 ack-admin-queue-failure，序号经校验后原样转发。"""

    v_calls = []

    def _fake_run(v_argv, _root, _bin, opt_stdin=None):
        v_calls.append(list(v_argv))
        return '{"status":"ACKED","state":"acked"}\n'

    monkeypatch.setattr(adminqueue, "run_bootstrap", _fake_run)
    assert adminqueue.cmd_queue_ack_failure(_queue_args(seq="7")) == 0
    assert v_calls[-1] == ["ack-admin-queue-failure", "--seq", "7"]
    assert adminqueue.cmd_queue_ack_failure(_queue_args(seq="7", admin_op_id="a" * 32)) == 0
    assert v_calls[-1] == ["ack-admin-queue-failure", "--seq", "7", "--admin-op-id", "a" * 32]
    for str_bad in ("", "0", "-1", "abc", "1.5"):
        with pytest.raises(AdminError):
            adminqueue.cmd_queue_ack_failure(_queue_args(seq=str_bad))
