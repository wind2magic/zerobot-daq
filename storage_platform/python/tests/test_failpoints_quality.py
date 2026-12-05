"""质检流转写命令提交前故障注入（`quality_apply_before_commit:recheck`）。

被测注入点
==========

`src/engine/engine_workflow.cpp:757-763` 定义、`:1503` 调用：在 `workflowRequest` 把
命令 JSON 组装完毕之后、`commit()`（`:1514`）**之前** `_exit(86)`。因此这是
**提交前崩溃**——命令从未进入 Raft，状态机里没有本次 recheck 的任何痕迹。

与"apply 后丢响应"的区别（本模块刻意不混为一谈）：

| | 本注入点 | apply 后丢响应（如 `upload_assembly_after_complete_before_response`） |
|---|---|---|
| 命令是否进 Raft | 否 | 是，已 apply 落盘 |
| 重启后状态机 | 与崩溃前一致 | 含本次操作的全部副作用 |
| 同键重试 | **第一次真正执行** | 幂等重放，返回首次响应原文 |

所以本模块的判别式是 `(崩溃前快照) == (重启后快照)` **且** `同键重试生成预计的那个任务`，
而不是"重试返回与首次相同"。

前置（未满足即跳过，满足后任何不一致都是硬失败）
================================================

    cmake -S . -B build-fp -DSP_ENABLE_FAILPOINTS=ON && cmake --build build-fp -j
    SP_FAILPOINT_TEST=1 SP_TEST_SERVER_BIN=$PWD/build-fp/storage-server \
        python3 -m pytest python/tests/test_failpoints_quality.py -q --override-ini=addopts=

`SP_FAILPOINT_TEST=1` 一旦设置，二进制缺失/路径配错/注入点未编译都是硬错误，不静默跳过。

为什么不复用 `test_quality_workflow.py` 的夹具
===============================================

那边的 `server` fixture 只启用旧总开关，提交走 `submit_annotation_episode_v2`（cv=7），
流转没有 `quality_mode`；而 recheck 在 apply 里硬性要求
`quality_mode == annotated_multimodal_v1`（`engine_workflow.cpp:2140-2145`）。因此本模块
用 `qc_multimodal_flow` 新建并激活项目质量配置，走 `submit_annotation_episode_v3`（cv=10），
先把流转推到 `AWAITING_REVIEW` 再注入。

断言口径
========

本模块**只保留一条必跑用例**（`:recheck` 精确后缀）。泛匹配形态与后缀不匹配形态
不属于本轮验收范围；没有依赖执行顺序、或以 `pytest.skip` 降级的用例。

- 只读**外部可见**的 HTTP 事实：流转详情（`GET /v1/quality/packages/{p}/episodes/{e}`）、
  轮次/动作历史（`.../history`）、任务读取（`GET /v1/conversions/{id}`）。
- `history.actions` 是**对外可见的业务动作历史**（`quality/action/<project>/<sha256(key)>`），
  **不是**内部审计记录（`quality/audit/...` 无 HTTP 读接口，本模块不声称能直读审计）。
- 指标只在**重启后的同一进程基线**上比较：崩溃进程自己累计的计数随进程消失，跨进程
  比较没有意义。
- **执行证据状态**：本模块尚未在本机运行过（缺 `build-fp`）。所有"契约符合"均来自
  源码实读，不是运行结果；具体未验证项见交付说明。
"""

from __future__ import annotations

import os
import time

import pytest
import requests

from sp_server import launch_server, terminate

# 模块级 gate：显式指定的二进制无效 → 硬错误；未开故障注入测试 → 跳过。
from sp_server import server_bin_or_skip  # noqa: E402

server_bin_or_skip()
if os.environ.get("SP_FAILPOINT_TEST", "").strip().lower() not in {"1", "true", "yes", "on"}:
    pytest.skip("未设置 SP_FAILPOINT_TEST=1：故障注入用例需要 -DSP_ENABLE_FAILPOINTS=ON "
                "构建的二进制（见模块 docstring）", allow_module_level=True)

import qc_multimodal_flow as flow_helpers  # noqa: E402
import sp_server  # noqa: E402

k_nFailpointExit = 86
k_pointRecheck = "quality_apply_before_commit:recheck"
k_pointAnyWrite = "quality_apply_before_commit"
k_password = flow_helpers.k_password
k_user = "qc-fp-admin"

# 流转详情里**会随动作自然变化**的字段：快照比较用"身份字段"，不用整份 JSON。
# `updated_at`/`last_action` 是动作时间戳，`revision` 是乐观并发号，都属于身份。
k_flow_identity_fields = (
    "revision", "round", "generation", "attempt", "task_id", "state",
    "submission_id", "quality_mode", "quality_config_id", "quality_config_digest",
    "quality_report_schema_version", "annotation_digest", "annotation_version",
    "qc_ref", "machine_decision", "updated_at",
)


def _flow_identity(js_flow: dict) -> dict:
    """取流转的身份快照（缺省的键按缺省，便于前后逐项比较）。"""

    return {str_field: js_flow.get(str_field) for str_field in k_flow_identity_fields}


def expected_recheck_task_id(str_submission_id: str, n_generation: int) -> str:
    """按公开公式算复检任务 ID：`sha256(submission_id + "/qc/<gen>/1")[:32]`。

    依据 `src/engine/engine_workflow.cpp:2228-2231`（apply 里 `recheck` 分支）。
    把它提到请求之前，才能证明"重试生成的就是预计的那个任务"，而不是事后接受任意 ID。
    """

    import hashlib

    return hashlib.sha256(
        (str_submission_id + "/qc/" + str(n_generation) + "/1").encode()).hexdigest()[:32]

def _metric(str_endpoint: str, str_name: str) -> float:
    """从 `/metrics` 取单个计数器的当前值；缺失按 0。"""

    res = requests.get(f"{str_endpoint}/metrics", timeout=10)
    assert res.status_code == 200, res.text
    for str_line in res.text.splitlines():
        v_parts = str_line.split()
        if len(v_parts) == 2 and v_parts[0] == str_name:
            return float(v_parts[1])
    return 0.0


def _assert_failpoints_enabled(path_root, str_tag: str) -> None:
    """先确认被测二进制**真的**编译了注入点，否则注入永不触发（假通过或卡死）。"""

    proc, endpoint = launch_server(path_root, str_log_tag=f"{str_tag}-probe")
    try:
        res = requests.get(f"{endpoint}/metrics", timeout=10)
        assert res.status_code == 200, res.text
        assert "sp_failpoints_enabled 1" in res.text, (
            "被测二进制未启用故障注入点（sp_failpoints_enabled=0）："
            "请用 -DSP_ENABLE_FAILPOINTS=ON 构建，并用 SP_TEST_SERVER_BIN 指向它")
    finally:
        terminate(proc)


def _wait_exit(proc, n_timeout_seconds: float = 30.0) -> int | None:
    """等注入点把进程打死，返回退出码（超时返回 None）。"""

    tp_deadline = time.monotonic() + n_timeout_seconds
    while time.monotonic() < tp_deadline:
        if proc.poll() is not None:
            return proc.returncode
        time.sleep(0.1)
    return None


@pytest.fixture(scope="module")
def seeded(tmp_path_factory):
    """一次性地把项目造到「新版模式 + AWAITING_REVIEW」，返回 `(path_root, js_seed)`。

    引导与流转全部在**未注入**的进程里完成：只有这样，"崩溃前后一致"的断言才指向
    被注入的那一条 recheck，而不是前置链里的某个副作用。
    """

    path_root = tmp_path_factory.mktemp("qc-fp")
    str_project = sp_server.bootstrap_project("qc-fp", path_root)
    # recheck 的权限是 "admin"（engine_workflow.cpp:334）：账号必须带 --admin，
    # 否则注入前就会 403，看起来像"注入点没命中"。
    sp_server.bootstrap_user(k_user, k_password, [(str_project, True)], path_root,
                             b_admin=True)
    _assert_failpoints_enabled(path_root, "qc-fp")

    proc, endpoint = launch_server(path_root, str_log_tag="qc-fp-seed")
    try:
        server = _server_view(endpoint, path_root, str_project)
        h = flow_helpers.login(server, k_user)
        js_seed = flow_helpers.seed_awaiting_review(server, h)
    finally:
        terminate(proc)
    return path_root, str_project, js_seed


class _server_view:
    """`qc_multimodal_flow` 期望的最小服务端视图（endpoint/root/project）。"""

    def __init__(self, str_endpoint: str, path_root, str_project: str) -> None:
        self.endpoint = str_endpoint
        self.root = path_root
        self.project = str_project


def test_failpoint_quality_recheck_before_commit(seeded) -> None:
    """recheck 在提交前崩溃：重启后状态机未变；同键重试恰好生成**预计的那个**任务。

    判别式（与"apply 后丢响应"不同，见模块 docstring）：

      - 崩溃发生在 `commit()` 之前，所以 T1（重启后）应与 T0（崩溃前）在流转身份、
        **完整的**公开历史（轮次 + 动作，逐字段）、以及"预计新任务不存在"三方面一致；
      - 同键重试是**第一次真正执行**：服务端返回的 `task_id` 必须等于按公开公式
        （`engine_workflow.cpp:2228-2231`）预先算出的任务 ID，且该 ID 从 404 变 200；
      - 同键重放不得再写任何东西：再 GET 一次流转与历史，与 T2 逐项相同。
    """

    path_root, str_project, js_seed = seeded
    str_package = js_seed["package_id"]

    # ---- T0 在注入进程里取：崩溃前后的比较必须来自同一个真实状态 ----
    proc, endpoint = launch_server(path_root,
                                   map_extra_env={"STORAGE_FAILPOINT": k_pointRecheck},
                                   str_log_tag="qc-fp-recheck-armed")
    try:
        server = _server_view(endpoint, path_root, str_project)
        h = flow_helpers.login(server, k_user)
        js_flow_t0 = flow_helpers.flow(server, h, str_package)
        # 前置断言：注入前必须真的是「新版模式 + AWAITING_REVIEW」，否则注入点根本到不了。
        assert js_flow_t0.get("state") == "AWAITING_REVIEW", (
            "注入前流转不在 AWAITING_REVIEW：" + str(js_flow_t0.get("state")))
        assert js_flow_t0.get("quality_mode") == "annotated_multimodal_v1", js_flow_t0
        js_history_t0 = flow_helpers.history(server, h, str_package)

        # 预计的新任务 ID：任务身份按「提交 + 代次 + 尝试」派生（engine_workflow.cpp:2228-2231），
        # 因此 T2 的 task_id 可以在发请求前就确定。
        n_next_generation = int(js_flow_t0["generation"]) + 1
        str_expected_task = expected_recheck_task_id(js_flow_t0["submission_id"],
                                                     n_next_generation)
        assert str_expected_task != js_flow_t0["task_id"], (
            "预计的新任务 ID 不能与当前任务相同，否则下面的 404→200 没有判别力")

        str_key = f"qc-fp-recheck-{os.getpid()}"
        js_body = {"expected_revision": js_flow_t0["revision"],
                   "round": js_flow_t0["round"],
                   "qc_ref": js_flow_t0.get("qc_ref") or {},
                   "reason": "故障注入：提交前崩溃"}
        with pytest.raises(requests.exceptions.RequestException):
            requests.post(f"{endpoint}/v1/quality/packages/{str_package}"
                          "/episodes/0/actions/recheck",
                          headers=flow_helpers.write_headers(h, str_key),
                          json=js_body, timeout=30)
        assert _wait_exit(proc) == k_nFailpointExit, (
            f"注入点 {k_pointRecheck} 应让进程以 {k_nFailpointExit} 退出")
    finally:
        if proc.poll() is None:
            terminate(proc)

    # ---- T1：同根重启（不再注入）后，一切都应停在 T0 ----
    proc, endpoint = launch_server(path_root, str_log_tag="qc-fp-recheck-recover")
    try:
        server = _server_view(endpoint, path_root, str_project)
        h = flow_helpers.login(server, k_user)
        js_flow_t1 = flow_helpers.flow(server, h, str_package)
        js_history_t1 = flow_helpers.history(server, h, str_package)

        assert _flow_identity(js_flow_t1) == _flow_identity(js_flow_t0), (
            "提交前崩溃不得改动流转")
        # 完整公开历史逐字段比较（不做条数归一：任何字段差异都要暴露）。
        assert js_history_t1 == js_history_t0, (
            "提交前崩溃不得改动公开历史（轮次与业务动作）")
        # 预计的新任务此刻**必须**不存在：命令没进 Raft，任务键从未写过。
        res_task_t1 = flow_helpers.conversion_task(server, h, str_expected_task)
        assert res_task_t1.status_code == 404, (
            f"提交前崩溃后不应存在预计任务 {str_expected_task}："
            f"{res_task_t1.status_code} {res_task_t1.text[:300]}")
        # 对照组：当前任务仍可读，证明上面的 404 是"这个任务不存在"而不是接口不可用。
        assert flow_helpers.conversion_task(
            server, h, js_flow_t0["task_id"]).status_code == 200

        # 指标基线取**重启后的同一进程**：崩溃进程的计数已随进程消失。
        n_recheck_base = _metric(endpoint, "sp_quality_recheck_total")

        # ---- T2：同键重试 = 第一次真正执行 ----
        res_retry = requests.post(
            f"{endpoint}/v1/quality/packages/{str_package}/episodes/0/actions/recheck",
            headers=flow_helpers.write_headers(h, str_key), json=js_body, timeout=60)
        assert res_retry.status_code == 200, res_retry.text
        js_flow_t2 = res_retry.json()
        # 响应里的任务身份必须正是 T1 里那个 404 的 ID。
        assert js_flow_t2.get("task_id") == str_expected_task, (
            f"复检任务身份应等于预计值：{js_flow_t2.get('task_id')} != {str_expected_task}")
        assert js_flow_t2.get("state") == "QC_QUEUED", js_flow_t2
        assert int(js_flow_t2["generation"]) == n_next_generation, js_flow_t2
        assert int(js_flow_t2["revision"]) == int(js_flow_t0["revision"]) + 1, js_flow_t2
        assert js_flow_t2["round"] == js_flow_t0["round"], "复检不增加返工轮次"
        assert js_flow_t2["attempt"] == 1

        # 同一个 ID 从 404 变 200：事实层面证明"重试真的执行了一次"。
        res_task_t2 = flow_helpers.conversion_task(server, h, str_expected_task)
        assert res_task_t2.status_code == 200, res_task_t2.text
        assert res_task_t2.json().get("state") == "QUEUED", res_task_t2.text[:400]
        assert res_task_t2.json().get("task_id") == str_expected_task

        js_history_t2 = flow_helpers.history(server, h, str_package)
        assert len(js_history_t2.get("items") or []) == len(js_history_t1.get("items") or []), \
            "复检不新增轮次历史"
        v_actions_t1 = js_history_t1.get("actions") or []
        v_actions_t2 = js_history_t2.get("actions") or []
        assert len(v_actions_t2) == len(v_actions_t1) + 1, (
            f"业务动作历史应恰好 +1：{len(v_actions_t1)} → {len(v_actions_t2)}")
        assert (v_actions_t2[-1].get("action") or {}).get("operation") == "recheck", (
            v_actions_t2[-1])
        # 除新增的那一条外，旧动作逐字段不变。
        assert v_actions_t2[:-1] == v_actions_t1, "复检不得改写既有业务动作记录"

        assert _metric(endpoint, "sp_quality_recheck_total") == n_recheck_base + 1, \
            "首次提交成功后复检指标应 +1"

        # ---- 重放：再发一次同键，事实层面必须没有任何变化 ----
        res_replay = requests.post(
            f"{endpoint}/v1/quality/packages/{str_package}/episodes/0/actions/recheck",
            headers=flow_helpers.write_headers(h, str_key), json=js_body, timeout=60)
        assert res_replay.status_code == 200, res_replay.text
        assert res_replay.json() == js_flow_t2, "同键重放必须返回首次结果原文"

        # 关键：不只看响应，还要 GET 回真实状态——响应相同但底层被写两次也会在这里暴露。
        js_flow_after = flow_helpers.flow(server, h, str_package)
        assert _flow_identity(js_flow_after) == _flow_identity(js_flow_t2), (
            "同键重放后流转身份不得再变")
        assert flow_helpers.history(server, h, str_package) == js_history_t2, (
            "同键重放不得再写轮次或业务动作历史")
        res_task_after = flow_helpers.conversion_task(server, h, str_expected_task)
        assert res_task_after.status_code == 200, res_task_after.text
        assert res_task_after.json().get("state") == "QUEUED"
        assert _metric(endpoint, "sp_quality_recheck_total") == n_recheck_base + 1, \
            "同键重放不得重复计数"
    finally:
        terminate(proc)
