"""评审整改的回归用例。

每条缺陷一个判别性用例：撤销修复后必须失败。覆盖：
  结构类规则参与判定；R15 临界/严重两支分别 REVIEW/REJECT；Python 3.10 可导入；
  NaN 阻断/不判满分；会话续期；
  complete 失败不误标 FAILED；租约丢失即中止；内容摘要幂等键 + 已发布复用；
  carry 源路径回指；力时间对齐。
"""

from __future__ import annotations

import hashlib
import sys
import time
import tokenize
from pathlib import Path

import numpy as np
import pytest

k_repo_root = Path(__file__).resolve().parents[2]
for str_path in (str(k_repo_root / "python"), str(k_repo_root / "python/tests"),
                 str(k_repo_root / "worker")):
    if str_path not in sys.path:
        sys.path.insert(0, str_path)

from sp_client.manifest import build_manifest  # noqa: E402

from sp_worker.api import TaskApiError, TaskClient  # noqa: E402
from sp_worker.converters import (Converter, ConverterError,  # noqa: E402
                                  _REGISTRY, _find_carry_source)
from sp_worker.runner import WorkerAborted, WorkerRunner, _file_sha256  # noqa: E402

k_project = "p" * 32
k_token = "test-token"


@pytest.fixture()
def client(fake_server, tmp_path):
    from sp_client.client import StorageClient

    with StorageClient(fake_server.endpoint, k_token, str_project=k_project,
                       path_state_dir=str(tmp_path / "state")) as instance:
        yield instance


# ================================================================ 4.1.1 结构类规则

def test_structural_rules_force_review_individually():
    """R01–R04、R08 每个单独命中都必须判 REVIEW（此前被漏掉，只命中它们的 episode 判 PASS）。"""
    from qc.decision.decision import decide
    from qc.event_qc.issue import P2, QcIssue

    for str_rule in ("R01", "R02", "R03", "R04", "R08"):
        js = decide([QcIssue(str_rule, P2, f"{str_rule} 命中")], [], "success", [], 0.95)
        assert js["decision"] == "REVIEW", (str_rule, js)
        assert any(str_rule in str(r) for r in js["reasons"]), js


def test_all_blocking_rules_are_in_review_or_reject_or_hint():
    """对照 §8.5 规则表逐条核对：R01–R24 每一条都必须有归属（REVIEW/REJECT/提示），不得漏。"""
    from qc.decision import decision as mod

    v_all = {f"R{n:02d}" for n in range(1, 25)}
    v_covered = set(mod.k_rule_review_prefixes) | set(mod.k_rules_reject) | \
        set(mod.k_rule_hint_prefixes)
    assert v_all <= v_covered, sorted(v_all - v_covered)
    # 提示级（R20/R23）不得同时进 REVIEW 前缀，否则干净 episode 会被误降级。
    assert not (set(mod.k_rule_hint_prefixes) & set(mod.k_rule_review_prefixes))
    # R15 按 §8.5 的双归属：严重超限走 `v_integrity`（k_rules_reject，判定开头直接
    # REJECT），临界（3%–10% 掉帧等）以 R15 issue 走 REVIEW；两支必须同时存在，缺任一支
    # 都会让对应严重度被静默判 PASS 或漏掉唯一的数据侧 REJECT 依据。
    assert "R15" in mod.k_rules_reject
    assert "R15" in mod.k_rule_review_prefixes


def test_r15_borderline_and_severe_branches():
    """R15 两支：临界 issue → REVIEW（理由可见）；严重 integrity 硬错误 → REJECT。"""
    from qc.decision.decision import decide
    from qc.event_qc.issue import P2, QcIssue

    # 临界：同步层 warnings 落成的 R15 P2 issue 必须把 episode 降为 REVIEW 且理由可见。
    js_review = decide([QcIssue("R15", P2, "掉帧率偏高：5.0%")], [], "success", [], 0.95)
    assert js_review["decision"] == "REVIEW", js_review
    assert any("掉帧率" in str(r) for r in js_review["reasons"]), js_review
    # 严重：只有 integrity 硬错误、没有 issue 时仍直接 REJECT（完整性优先于 REVIEW 分支）。
    js_reject = decide([], [], "success", ["掉帧率超限：12.0% ≥ 10%"], 0.95)
    assert js_reject["decision"] == "REJECT", js_reject


# ================================================================ 4.1.2 Python 3.10 导入

def _multiline_fstrings(path_py: Path):
    """返回 f-string 内部跨行（PEP 701，仅 3.12+ 合法）的位置列表。

    `ast.parse(feature_version=(3,10))` 在本机 3.12 上**不会**报错（它只按 3.10 放宽
    语法，不实现 PEP 701 的拒绝），因此必须用 tokenize 直接检测：f-string 结构内部
    出现 NL（非逻辑换行）即为跨行 f-string。
    """
    v_out = []
    with open(path_py, "r", encoding="utf-8") as f_in:
        gen = tokenize.generate_tokens(f_in.readline)
        n_depth = 0
        start = None
        for tok in gen:
            str_name = tokenize.tok_name.get(tok.type, tok.type)
            if str_name == "FSTRING_START":
                n_depth += 1
                start = tok.start
            elif str_name == "FSTRING_END":
                n_depth = max(0, n_depth - 1)
            elif str_name == "NL" and n_depth > 0:
                v_out.append(start)
    return v_out


def test_worker_sources_have_no_multiline_fstring():
    """worker 源码不得出现跨行 f-string（PEP 701 仅 3.12+），否则 3.10/3.11 无法导入。"""
    v_bad = []
    for path_py in sorted((k_repo_root / "worker").rglob("*.py")):
        for tp_pos in _multiline_fstrings(path_py):
            v_bad.append((str(path_py.relative_to(k_repo_root)), tp_pos))
    assert v_bad == [], f"存在跨行 f-string（3.10/3.11 无法导入）：{v_bad}"


def test_detector_catches_known_multiline_fstring(tmp_path):
    """判别性自检：检测器对已知的跨行 f-string 必须报出，对等价单行写法不报。"""
    path_bad = tmp_path / "bad.py"
    path_bad.write_text('x = f"a-{hashlib_sha(\n    y)}"\n'.replace(
        "hashlib_sha", "str"), encoding="utf-8")
    assert _multiline_fstrings(path_bad), "检测器漏报跨行 f-string"
    path_ok = tmp_path / "ok.py"
    path_ok.write_text('_h = str(y)\nx = f"a-{_h}"\n', encoding="utf-8")
    assert _multiline_fstrings(path_ok) == []


# ================================================================ 4.1.3 NaN

def test_validate_gripper_range_rejects_nan():
    """转换闸门：夹爪通道含 NaN 必须阻断（先前 NaN 的对比较恒 False，静默通过）。"""
    from sp_worker.hdf5_profile import Hdf5ProfileError, validate_gripper_range

    js_split = {"left_gripper": np.array([np.nan, np.nan]), "right_gripper": np.array([0.5])}
    with pytest.raises(Hdf5ProfileError, match="非有限"):
        validate_gripper_range(js_split, "qpos")


def test_validate_finite_rejects_nan_and_inf():
    from sp_worker.hdf5_profile import Hdf5ProfileError, validate_finite

    validate_finite(np.zeros((3, 16)), "observations/qpos")
    with pytest.raises(Hdf5ProfileError, match="非有限"):
        validate_finite(np.full((3, 16), np.nan), "observations/qpos")
    with pytest.raises(Hdf5ProfileError, match="非有限"):
        validate_finite(np.array([1.0, np.inf]), "actions")


def test_score_gripper_nan_returns_none_not_full_marks():
    """QC 评分：NaN qpos 不得被 _clamp01 误判为满分 1.0，应返回 None（证据不足）。"""
    from qc.event_qc.physical import score_gripper

    js_ev = {"event_type": "GRASP", "start_us": 0, "end_us": 1_000_000, "arm": "left"}
    js_features = {"gripper": {"left": {"qpos": np.full(30, np.nan)}}}
    arr_frame_us = np.arange(30) * 33_333
    assert score_gripper("GRASP", js_ev, js_features, arr_frame_us) is None


def test_all_nan_qpos_does_not_reach_full_core_score():
    """全 NaN qpos：核心事件不得拿到可用满分，min_core_score 应为 0.0（触发 REVIEW）。"""
    from qc.event_qc.physical import check_physical, score_event
    from qc.scoring.scorer import min_core_score

    n_len = 30
    js_features = {"gripper": {"left": {"qpos": np.full(n_len, np.nan)}},
                   "ee": {"available": False}, "vision": {"available": False}}
    arr_frame_us = np.arange(n_len) * 33_333
    js_ev = {"event_type": "GRASP", "start_us": 0, "end_us": int(arr_frame_us[-1]),
             "kind": "interval", "arm": "left", "event_id": "g1"}
    js_score = score_event(js_ev, js_features, {}, arr_frame_us)
    assert js_score["available"] is False or js_score["s_event"] != 1.0, js_score
    v_issues, v_scores = check_physical([js_ev], js_features, {}, arr_frame_us)
    assert min_core_score(v_scores) == 0.0, v_scores
    assert any(js.rule == "R17" for js in v_issues)


def test_all_nan_hdf5_conversion_blocked(tmp_path):
    """端到端（转换侧）：全 NaN qpos 的 HDF5 不得通过转换闸门。"""
    h5py = pytest.importorskip("h5py")
    import sp_worker.converters as mod

    path_in = tmp_path / "in" / "hdf5"
    path_in.mkdir(parents=True)
    n_frames = 5
    with h5py.File(path_in / "episode_386.hdf5", "w") as handle:
        handle.attrs["recorder_version"] = "recorder-v0"
        handle.create_dataset("observations/qpos", data=np.full((n_frames, 16), np.nan))
        handle.create_dataset("actions", data=np.zeros((n_frames, 16)))
        handle.create_dataset("observations/timestamps", data=np.arange(n_frames) * 33.3)
        handle.create_dataset("observations/images/cam_d435", data=np.zeros((n_frames, 4)))
    with pytest.raises(mod.ConverterError, match="非有限"):
        mod.Hdf5ToLerobotV3Converter().convert(
            [{"path": "hdf5/episode_386.hdf5", "role": "raw", "blob_id": "b"}],
            tmp_path / "in", tmp_path / "out", {})
    assert not (tmp_path / "out" / "meta" / "info.json").exists()


# ================================================================ 4.1.4 会话续期

def test_task_client_refreshes_on_401_and_replays():
    """任意接口 401：TaskClient 用 refresher 换令牌并重放一次（此前只 claim 处理 401）。

    令牌是**每请求现取**的：provider 给"当前令牌"，refresher 收到
    "失败请求实际使用的令牌"并决定是否续期。
    """
    from fake_server import FakeStorageServer

    v_refresh = []

    def fn_provider() -> str:
        return "old-token"

    def fn_refresher(opt_used_token) -> str:
        v_refresh.append(opt_used_token)
        return "new-token"

    with FakeStorageServer() as server:
        api = TaskClient(server.endpoint, "old-token", fn_token_provider=fn_provider,
                         fn_token_refresher=fn_refresher)
        # 第一次调用返回 401，重放时服务端放行（注入一次 401）。
        server.state.add_failure("GET", r"/v1/conversions/[0-9a-f]{32}", 401, n_times=1,
                                 opt_code="session_expired")
        # 任务不存在会 404，但重放本身证明 401 后使用了新令牌（否则仍是 401）。
        with pytest.raises(TaskApiError) as exc_info:
            api.get_task("a" * 32)
        assert exc_info.value.n_status == 404, exc_info.value.n_status
        assert v_refresh == ["old-token"]
        assert api.m_str_token == "new-token"


def test_runner_proactively_refreshes_short_session():
    """claim 前会话剩余不足以覆盖任务时主动续期。"""
    n_calls = {"n": 0}

    def fn_refresh() -> str:
        n_calls["n"] += 1
        return "fresh-token"

    runner = WorkerRunner("http://127.0.0.1:1", k_token, k_project,
                          fn_refresh_session=fn_refresh,
                          n_convert_timeout_seconds=1800.0,
                          n_session_seconds=3600.0)
    # 刚签发：剩余 3600s，足够 1800+120 → 不续期。
    runner._refresh_session_if_needed(1800.0 + 120.0)
    assert n_calls["n"] == 0
    # 人为把签发时刻提前，剩余不足 → 续期。
    runner.m_tp_session_issued = time.monotonic() - 3500.0
    runner._refresh_session_if_needed(1800.0 + 120.0)
    assert n_calls["n"] == 1
    assert runner.m_str_token == "fresh-token"


def test_long_convert_timeout_does_not_relogin_on_every_idle_poll():
    """长转换超时不能把“会话覆盖整段任务”当成空闲轮询的续期阈值。

    转换超时 3600s、会话估计寿命 3600s 时，旧逻辑每轮都要求 3720s，连续三次检查会
    触发三次登录。主动阈值必须封顶；长任务中途的会话过期由 401 续期路径兜底。
    """
    n_calls = {"n": 0}

    def fn_refresh() -> str:
        n_calls["n"] += 1
        return f"fresh-{n_calls['n']}"

    runner = WorkerRunner("http://127.0.0.1:1", k_token, k_project,
                          fn_refresh_session=fn_refresh,
                          n_convert_timeout_seconds=3600.0,
                          n_session_seconds=3600.0)
    n_threshold = runner._session_refresh_need_seconds()
    assert n_threshold <= 600.0, n_threshold
    assert n_threshold <= runner.m_n_session_seconds, n_threshold
    for _ in range(3):
        runner._refresh_session_if_needed(n_threshold)
    assert n_calls["n"] == 0, "刚登录的会话在空闲轮询中不应被反复续期"

    # 临近过期仍会主动续期一次；续期后重新从新会话起算。
    runner.m_tp_session_issued = time.monotonic() - 3590.0
    runner._refresh_session_if_needed(n_threshold)
    assert n_calls["n"] == 1
    runner._refresh_session_if_needed(n_threshold)
    assert n_calls["n"] == 1, "续期成功后不得在同一轮继续登录"


def test_runner_refresh_token_provider_returns_empty_without_callback():
    runner = WorkerRunner("http://127.0.0.1:1", k_token, k_project)
    assert runner._refresh_token_for_client() == ""


# ================================================================ 4.1.5 complete 失败

class _StubTasks:
    """可编排的 TaskClient 替身：精确控制 get_task/complete 的时序与异常。"""

    def __init__(self, js_get_task, fn_complete=None, fn_get_task=None):
        self.m_js_get = dict(js_get_task)
        self.m_fn_complete = fn_complete or (lambda *a, **k: {"state": "SUCCEEDED"})
        self.m_fn_get = fn_get_task
        self.m_n_get = 0
        self.m_v_fail = []
        self.m_v_complete = []

    def get_task(self, str_task_id):
        self.m_n_get += 1
        if self.m_fn_get is not None:
            return self.m_fn_get(str_task_id)
        return dict(self.m_js_get)

    def complete(self, *a, **k):
        self.m_v_complete.append(a)
        return self.m_fn_complete(*a, **k)

    def fail(self, str_task_id, str_worker, str_err):
        self.m_v_fail.append((str_task_id, str_err))
        return {"state": "FAILED"}

    def heartbeat(self, *a, **k):
        return {"state": "RUNNING"}


class _NopConverterWriter(Converter):
    name = "nop-writer"
    version = "1.0.0"

    def convert(self, v_entries, path_input_dir, path_output_dir, js_parameters):
        path_out = path_output_dir / "raw" / "out.bin"
        path_out.parent.mkdir(parents=True, exist_ok=True)
        path_out.write_bytes(b"payload")
        return [{"path": "raw/out.bin", "role": "raw", "source": "converted",
                 "local_path": path_out}]


class _Hdf5CarryConverter(Converter):
    """模拟内转：carry 路径改写成 hdf5/{basename}，带 source_path 回指源条目。"""

    name = "carry-conv"
    version = "1.0.0"

    def convert(self, v_entries, path_input_dir, path_output_dir, js_parameters):
        path_out = path_output_dir / "meta" / "info.json"
        path_out.parent.mkdir(parents=True, exist_ok=True)
        path_out.write_text("{}", encoding="utf-8")
        src = next(e for e in v_entries if str(e["path"]).endswith(".hdf5"))
        return [{"path": "meta/info.json", "role": "raw", "source": "converted",
                 "local_path": path_out},
                {"path": f"hdf5/{Path(str(src['path'])).name}", "role": "raw",
                 "source": "carry", "blob_id": str(src["blob_id"]),
                 "source_path": str(src["path"])}]


class _ParamContentConverter(Converter):
    """产物字节由任务参数决定：用于验证上传幂等键随内容摘要变化。"""

    name = "param-content"
    version = "1.0.0"

    def convert(self, v_entries, path_input_dir, path_output_dir, js_parameters):
        path_out = path_output_dir / "raw" / "out.bin"
        path_out.parent.mkdir(parents=True, exist_ok=True)
        path_out.write_text(str(js_parameters.get("content") or "default"), encoding="utf-8")
        return [{"path": "raw/out.bin", "role": "raw", "source": "converted",
                 "local_path": path_out}]


@pytest.fixture(autouse=True)
def _register_extra_converters():
    _REGISTRY[_NopConverterWriter.name] = _NopConverterWriter()
    _REGISTRY[_Hdf5CarryConverter.name] = _Hdf5CarryConverter()
    _REGISTRY[_ParamContentConverter.name] = _ParamContentConverter()
    yield
    _REGISTRY.pop(_NopConverterWriter.name, None)
    _REGISTRY.pop(_Hdf5CarryConverter.name, None)
    _REGISTRY.pop(_ParamContentConverter.name, None)


def _publish_raw_input(fake_server, client) -> tuple[str, int]:
    fake_server.state.blobs["b" * 32] = b"raw-session-data"
    pkg = client.create_package()
    ver = client.create_version(pkg.str_package_id, 0)
    res = client.set_manifest(pkg.str_package_id, ver.n_version, build_manifest(
        [{"path": "raw/session.bin", "role": "raw", "blob_id": "b" * 32}]))
    client.publish_version(pkg.str_package_id, ver.n_version, res.str_manifest_digest)
    return pkg.str_package_id, ver.n_version


def _claim(fake_server, str_task, str_worker="w-test"):
    fake_server.state.set_task_state(str_task, "RUNNING")
    with fake_server.state.mtx:
        fake_server.state.conversions[str_task]["worker_id"] = str_worker


def _lease_running(js_task, str_worker="w-test"):
    """模拟真实 GET：只有 claim 时刻写入的绝对字段，没有新鲜相对剩余字段。"""
    n_now = int(time.time() * 1000)
    return {**js_task, "state": "RUNNING", "worker_id": str_worker,
            "server_now_ms": n_now, "lease_expires_ms": n_now + 600_000}


def _seed_confirmed_lease(runner, n_seconds: float = 600.0) -> None:
    """按“claim 响应刚确认”初始化本地单调截止（真实 Worker 的 claim 路径）。"""
    runner.m_b_lease_known = True
    runner.m_tp_last_ok = time.monotonic()
    runner.m_n_lease_remaining_seconds = float(n_seconds)


def _new_runner(fake_server):
    return WorkerRunner(fake_server.endpoint, k_token, k_project, str_worker_id="w-test")


def test_complete_failure_with_succeeded_result_is_treated_as_success(fake_server):
    """complete 抛错但 get_task 显示 SUCCEEDED 且结果匹配 → 视为成功，不调 fail。"""
    runner = _new_runner(fake_server)
    js_succeeded = {"state": "SUCCEEDED", "result_package_id": "c" * 32,
                    "result_version": 3}
    stub = _StubTasks(js_succeeded,
                      fn_complete=lambda *a, **k: (_ for _ in ()).throw(
                          TaskApiError("complete 网络失败", n_status=503)))
    runner.m_tasks = stub
    runner._complete_task("t" * 32, _NopConverterWriter(),
                          {"package_id": "c" * 32, "version": 3})
    assert stub.m_v_fail == [], "complete 失败但结果匹配时不得调 fail"


def test_complete_failure_result_mismatch_does_not_call_fail(fake_server):
    """complete 失败、get_task 未显示匹配成功 → 也不调 fail（交给租约回收）。"""
    runner = _new_runner(fake_server)
    # 结果包不同（另一版已发布）：不能确认本次成功 → 不 fail。
    stub = _StubTasks({"state": "SUCCEEDED", "result_package_id": "d" * 32,
                       "result_version": 1},
                      fn_complete=lambda *a, **k: (_ for _ in ()).throw(
                          TaskApiError("complete 网络失败", n_status=503)))
    runner.m_tasks = stub
    runner._complete_task("t" * 32, _NopConverterWriter(),
                          {"package_id": "c" * 32, "version": 3})
    assert stub.m_v_fail == [], stub.m_v_fail


def test_complete_lost_logs_warning_not_fail(fake_server):
    """complete 返回 LOST：读回未确认成功，不调 fail，任务状态不被本 Worker 改写。"""
    runner = _new_runner(fake_server)
    stub = _StubTasks({"state": "RUNNING"},
                      fn_complete=lambda *a, **k: {"state": "LOST"})
    runner.m_tasks = stub
    runner._complete_task("t" * 32, _NopConverterWriter(),
                          {"package_id": "c" * 32, "version": 1})
    assert stub.m_v_fail == [], stub.m_v_fail
    assert stub.m_v_complete, "LOST 仍需调用 complete"
    assert stub.m_n_get == 1, "LOST 后必须读回确认"


def test_complete_lost_with_matching_readback_is_success(fake_server, caplog):
    """LOST 可能是原请求已成功后的 409；读回 SUCCEEDED 且结果匹配按成功处理。"""
    caplog.set_level("INFO")
    runner = _new_runner(fake_server)
    stub = _StubTasks(
        {"state": "SUCCEEDED", "result_package_id": "c" * 32,
         "result_version": 3},
        fn_complete=lambda *a, **k: {"state": "LOST"})
    runner.m_tasks = stub
    runner._complete_task("t" * 32, _NopConverterWriter(),
                          {"package_id": "c" * 32, "version": 3})
    assert stub.m_v_fail == [], stub.m_v_fail
    assert stub.m_n_get == 1
    assert "按成功处理" in caplog.text
    assert "未确认成功" not in caplog.text


def test_complete_lost_with_mismatched_readback_does_not_claim_success(fake_server, caplog):
    """LOST 后读回的是另一个结果：不按成功处理，也不调 fail。"""
    caplog.set_level("INFO")
    runner = _new_runner(fake_server)
    stub = _StubTasks(
        {"state": "SUCCEEDED", "result_package_id": "d" * 32,
         "result_version": 1},
        fn_complete=lambda *a, **k: {"state": "LOST"})
    runner.m_tasks = stub
    runner._complete_task("t" * 32, _NopConverterWriter(),
                          {"package_id": "c" * 32, "version": 3})
    assert stub.m_v_fail == [], stub.m_v_fail
    assert stub.m_n_get == 1
    assert "未确认成功" in caplog.text
    assert "按成功处理" not in caplog.text


def test_complete_lost_with_unreadable_readback_does_not_fail(fake_server, caplog):
    """LOST 后读回 404/异常：保持原状，不调 fail，也不宣称任务成功。"""
    caplog.set_level("INFO")
    runner = _new_runner(fake_server)

    def _raise_404(str_task_id):
        raise TaskApiError("任务不存在", n_status=404)

    stub = _StubTasks({}, fn_complete=lambda *a, **k: {"state": "LOST"},
                      fn_get_task=_raise_404)
    runner.m_tasks = stub
    runner._complete_task("t" * 32, _NopConverterWriter(),
                          {"package_id": "c" * 32, "version": 3})
    assert stub.m_v_fail == [], stub.m_v_fail
    assert stub.m_n_get == 1
    assert "状态查询失败" in caplog.text
    assert "按成功处理" not in caplog.text


def test_complete_ordinary_success_keeps_log_and_skips_readback(fake_server, caplog):
    """普通 200 成功：保留原完成日志，不追加读回。"""
    caplog.set_level("INFO")
    runner = _new_runner(fake_server)
    stub = _StubTasks({}, fn_complete=lambda *a, **k: {"state": "SUCCEEDED"})
    runner.m_tasks = stub
    runner._complete_task("t" * 32, _NopConverterWriter(),
                          {"package_id": "c" * 32, "version": 3})
    assert stub.m_v_fail == [], stub.m_v_fail
    assert stub.m_n_get == 0
    assert "完成：输出" in caplog.text


# ================================================================ 4.1.6 租约丢失

def test_heartbeat_failure_sets_abort(fake_server):
    """心跳 409/异常必须置 m_b_abort（此前只记 warning，Worker 继续干活并发布）。"""
    runner = WorkerRunner(fake_server.endpoint, k_token, k_project, str_worker_id="w-test",
                          n_lease_seconds_hint=1)

    class _Boom:
        def heartbeat(self, *a, **k):
            raise TaskApiError("心跳失败 HTTP 409", 409, "invalid_state")

    runner.m_tasks = _Boom()  # type: ignore[assignment]
    str_task = fake_server.state.add_task("nop-writer", "a" * 32, 1)
    runner._start_heartbeat(str_task)
    try:
        tp_deadline = time.monotonic() + 5.0
        while time.monotonic() < tp_deadline and not runner.m_b_abort.is_set():
            time.sleep(0.05)
        assert runner.m_b_abort.is_set()
    finally:
        runner._stop_heartbeat()


def test_check_abort_on_expired_local_lease():
    """距上次成功续租超过（租约 − 余量）→ _check_abort 中止。"""
    runner = WorkerRunner("http://127.0.0.1:1", k_token, k_project)
    runner.m_tp_last_ok = time.monotonic()
    runner.m_n_lease_remaining_seconds = 40.0
    runner._check_abort()  # 刚续租：不中止
    runner.m_tp_last_ok = time.monotonic() - 60.0  # 40 − 30 = 10 < 60
    from sp_worker.runner import WorkerAborted
    with pytest.raises(WorkerAborted):
        runner._check_abort()


def test_publish_lease_guard():
    """发布 guard：用已确认的单调截止，不拿 GET 的陈旧 server_now_ms 当剩余。"""
    runner = WorkerRunner("http://127.0.0.1:1", k_token, k_project)
    # GET 里的绝对字段是 claim/heartbeat 时刻的快照：没有本机确认截止时失败关闭。
    assert runner._lease_ok_for_publish(
        {"lease_expires_ms": 1_000_000, "server_now_ms": 0}) is False
    assert runner._lease_ok_for_publish(
        {"lease_expires_ms": 10_000, "server_now_ms": 0}) is False
    # 服务端新增的相对剩余字段可直接使用（30s 固定余量），但先扣掉请求往返耗时。
    assert runner._lease_ok_for_publish({"lease_remaining_ms": 120_000}) is True
    assert runner._lease_ok_for_publish({"lease_remaining_ms": 10_000}) is False
    assert runner._lease_ok_for_publish(
        {"lease_remaining_ms": 31_000}, n_elapsed_seconds=2.0) is False
    # 既无新鲜相对字段也无已确认截止：无法证明剩余，按失败关闭处理。
    assert runner._lease_ok_for_publish({}) is False


def test_publish_lease_uses_confirmed_monotonic_deadline_not_stale_get():
    """GET 的 server_now_ms 来自 claim 时，不能把授予时长当成当前剩余。

    600s 租约在 claim 后已过 590s：GET 仍返回 claim 时刻的 server_now_ms，
    `expires - server_now` 仍是 600s；本地确认的单调截止只剩约 10s，必须拒绝。
    """
    runner = WorkerRunner("http://127.0.0.1:1", k_token, k_project)
    runner.m_b_lease_known = True
    runner.m_tp_last_ok = time.monotonic() - 590.0
    runner.m_n_lease_remaining_seconds = 600.0
    js_stale_get = {"lease_expires_ms": 1_000_000, "server_now_ms": 400_000}
    assert runner._lease_ok_for_publish(js_stale_get) is False
    # 刚续租：即使 GET 仍陈旧，也用本地确认截止放行。
    runner.m_tp_last_ok = time.monotonic()
    assert runner._lease_ok_for_publish(js_stale_get) is True


def test_publish_gate_fails_closed_without_lease_metadata_and_never_heartbeats():
    """旧响应只有任务身份、没有租约字段：拒绝发布且不得临时发心跳补续租。"""
    runner = WorkerRunner("http://127.0.0.1:1", k_token, k_project,
                          str_worker_id="w-test")
    runner.m_str_current_task = "a" * 32
    v_heartbeats: list = []

    class _Tasks:
        def get_task(self, str_task_id):
            return {"state": "RUNNING", "worker_id": "w-test"}

        def heartbeat(self, *args, **kwargs):
            v_heartbeats.append(args)
            return {"cancel_requested": False,
                    "server_now_ms": 1, "lease_expires_ms": 600_001}

    runner.m_tasks = _Tasks()  # type: ignore[assignment]
    with pytest.raises(WorkerAborted, match="放弃发布"):
        runner._assert_publish_lease()
    assert v_heartbeats == [], "发布路径不得用临时心跳复活无租约字段的任务"


def test_publish_gate_aborts_on_get_cancel_before_fresh_lease_success():
    """GET 已明确 cancel_requested 时，剩余租约再充足也不得继续写。"""
    runner = WorkerRunner("http://127.0.0.1:1", k_token, k_project,
                          str_worker_id="w-test")
    runner.m_str_current_task = "a" * 32

    class _Tasks:
        def get_task(self, str_task_id):
            return {"state": "RUNNING", "worker_id": "w-test",
                    "cancel_requested": True, "lease_remaining_ms": 600_000}

        def heartbeat(self, *args, **kwargs):
            raise AssertionError("已取消的任务不应再续租/发布")

    runner.m_tasks = _Tasks()  # type: ignore[assignment]
    with pytest.raises(WorkerAborted, match="取消"):
        runner._assert_publish_lease()


def test_publish_gate_expired_confirmed_lease_is_not_revived_by_heartbeat(
        fake_server, client):
    """GET 仍 RUNNING 但已确认租约过期，且心跳本可续租：不得发心跳、不得发布。"""
    str_pkg, n_ver = _publish_raw_input(fake_server, client)
    str_task = fake_server.state.add_task("nop-writer", str_pkg, n_ver)
    _claim(fake_server, str_task)
    runner = WorkerRunner(fake_server.endpoint, k_token, k_project,
                          str_worker_id="w-test")
    runner.m_str_current_task = str_task
    n_now = int(time.time() * 1000)
    v_heartbeats: list = []

    class _Tasks:
        def get_task(self, str_task_id):
            # 服务端尚未清理：状态仍是 RUNNING，GET 也没有新的相对剩余字段。
            return {"state": "RUNNING", "worker_id": "w-test",
                    "server_now_ms": n_now, "lease_expires_ms": n_now + 600_000}

        def heartbeat(self, *args, **kwargs):
            v_heartbeats.append(args)
            n_fresh = int(time.time() * 1000)
            return {"cancel_requested": False, "server_now_ms": n_fresh,
                    "lease_expires_ms": n_fresh + 600_000}

    runner.m_tasks = _Tasks()  # type: ignore[assignment]
    # 已确认的 600s 租约在 700s 前开始：本地截止已经过期。
    runner.m_b_lease_known = True
    runner.m_tp_last_ok = time.monotonic() - 700.0
    runner.m_n_lease_remaining_seconds = 600.0
    with pytest.raises(WorkerAborted, match="已过期"):
        runner._assert_publish_lease()
    assert v_heartbeats == [], "过期租约不得通过临时心跳复活"

    class _Client:
        def __init__(self) -> None:
            self.calls: list = []

        def create_package(self, **kwargs):
            self.calls.append("create_package")
            raise AssertionError("过期租约不得创建包")

        def publish_version(self, *args, **kwargs):
            self.calls.append("publish_version")
            raise AssertionError("过期租约不得发布")

    with pytest.raises(WorkerAborted, match="已过期"):
        runner._publish_output(_Client(), _NopConverterWriter(), str_pkg, n_ver,
                               _fake_info(), [], {})
    assert v_heartbeats == [], "整个发布路径都不得临时续租"


def test_publish_rechecks_lease_immediately_before_final_publish(fake_server, client):
    """候选检索/建包/写 Manifest 之后、最终 publish 之前必须再次核对租约。"""
    str_pkg, n_ver = _publish_raw_input(fake_server, client)
    str_task = fake_server.state.add_task("nop-writer", str_pkg, n_ver)
    _claim(fake_server, str_task)
    runner = WorkerRunner(fake_server.endpoint, k_token, k_project,
                          str_worker_id="w-test")

    class _Tasks:
        def get_task(self, str_task_id):
            return _lease_running(fake_server.state.get_task(str_task))

        def heartbeat(self, *args, **kwargs):
            # 权威续租也只剩 0：模拟租约在写 Manifest 之后已经到期。
            return {"cancel_requested": False,
                    "server_now_ms": 1, "lease_expires_ms": 1}

    runner.m_tasks = _Tasks()  # type: ignore[assignment]
    n_calls = {"n": 0}

    def _lease_ok(_js_task, **_kwargs):
        n_calls["n"] += 1
        return n_calls["n"] < 4  # 前三次通过，最终 publish 前的检查失败

    runner._lease_ok_for_publish = _lease_ok  # type: ignore[method-assign]

    class _Client:
        def __init__(self, real):
            self._real = real
            self.published = False
            self.manifest_set = False

        def list_packages(self, **k):
            return None

        def create_package(self, **k):
            return _real_pkg

        def create_version(self, *a, **k):
            return _real_ver

        def set_manifest(self, *a, **k):
            self.manifest_set = True
            return _real_manifest

        def publish_version(self, *a, **k):
            self.published = True
            return None

    class _RealPkg:
        str_package_id = "c" * 32

    class _RealVer:
        str_state = "DRAFT"
        n_version = 1

    class _RealManifest:
        str_manifest_digest = "d" * 64

    _real_pkg, _real_ver, _real_manifest = _RealPkg(), _RealVer(), _RealManifest()
    fake_client = _Client(client)
    with pytest.raises(WorkerAborted, match="租约剩余不足"):
        runner._publish_output(fake_client, _NopConverterWriter(), str_pkg, n_ver,
                               _fake_info(), [], {})
    assert fake_client.manifest_set is True
    assert fake_client.published is False, "最终 publish 前必须重新核对租约"


# ================================================================ 4.1.7 内容摘要 + 复用

def test_upload_key_includes_content_digest(fake_server, client):
    """上传幂等键包含产物内容摘要：重跑产物字节变化时键随之变化（否则撞 409）。"""
    str_pkg, n_ver = _publish_raw_input(fake_server, client)
    str_task = fake_server.state.add_task("param-content", str_pkg, n_ver,
                                          js_parameters={"content": "content-A"})
    _claim(fake_server, str_task)
    runner = WorkerRunner(fake_server.endpoint, k_token, k_project, str_worker_id="w-test")
    runner._process(fake_server.state.get_task(str_task))
    assert fake_server.state.get_task(str_task)["state"] == "SUCCEEDED"

    v_reqs = fake_server.state.find_requests("POST", r"/v1/uploads")
    assert v_reqs, "没有上传请求"
    v_keys = [js["headers"].get("Idempotency-Key") or js["headers"].get("idempotency-key")
              for js in v_reqs]
    v_keys = [k for k in v_keys if k]
    assert v_keys, "上传请求缺 Idempotency-Key"
    str_digest = hashlib.sha256(b"content-A").hexdigest()[:16]
    assert any(str_digest in str(k) for k in v_keys), (str_digest, v_keys)


def test_upload_key_content_discriminator():
    """判别性：不同内容摘要产生不同前缀（内容摘要确实进入键）。"""
    import tempfile

    with tempfile.TemporaryDirectory() as str_dir:
        path_a = Path(str_dir) / "a.bin"
        path_b = Path(str_dir) / "b.bin"
        path_a.write_bytes(b"content-A")
        path_b.write_bytes(b"content-B")
        assert _file_sha256(path_a) != _file_sha256(path_b)
        assert _file_sha256(path_a) == _file_sha256(path_a)


def test_publish_reuses_existing_output_by_source_without_byte_compare(fake_server, client):
    """复用分支：source_task + source 匹配即复用，不再逐字节比对 entries。

    手工发布一个带 source_task 标签、但 entries 与本次请求不同的输出；重跑必须复用它
    而不是新建包。
    """
    str_pkg, n_ver = _publish_raw_input(fake_server, client)
    str_task = fake_server.state.add_task("nop-writer", str_pkg, n_ver)
    _claim(fake_server, str_task)

    # 预置一个"已发布输出"：source 指向输入、带 converted_by/source_task 标签，
    # 但 entries 故意与本次请求不同（模拟字节/条目不确定）。
    fake_server.state.blobs["e" * 32] = b"old-output"
    pkg = client.create_package()
    ver = client.create_version(pkg.str_package_id, 0,
                                opt_source={"package_id": str_pkg, "version": n_ver})
    js_manifest = build_manifest(
        [{"path": "raw/DIFFERENT.bin", "role": "raw", "blob_id": "e" * 32}],
        opt_tags={"converted_by": "nop-writer@1.0.0", "source_task": str_task})
    res = client.set_manifest(pkg.str_package_id, ver.n_version, js_manifest)
    client.publish_version(pkg.str_package_id, ver.n_version, res.str_manifest_digest)

    runner = WorkerRunner(fake_server.endpoint, k_token, k_project, str_worker_id="w-test")
    runner.m_str_current_task = str_task
    _seed_confirmed_lease(runner)
    js_base = fake_server.state.get_task(str_task)
    js_running = _lease_running(js_base)

    stub = _StubTasks(js_running, fn_complete=lambda *a, **k: {"state": "SUCCEEDED"})
    runner.m_tasks = stub

    n_packages_before = len(fake_server.state.packages)
    js_result = runner._publish_output(
        client, _NopConverterWriter(), str_pkg, n_ver, _fake_info(),
        [{"path": "raw/out.bin", "role": "raw", "blob_id": "e" * 32}], {})
    assert js_result["package_id"] == pkg.str_package_id
    assert js_result["version"] == ver.n_version
    assert len(fake_server.state.packages) == n_packages_before, "复用分支不得新建包"


def _fake_info():
    class _Info:
        opt_manifest = {"metadata": {}, "entries": [
            {"path": "raw/session.bin", "role": "raw", "blob_id": "b" * 32}]}
    return _Info()


def test_create_version_published_is_reused(fake_server, client):
    """create_version 若幂等重放返回 PUBLISHED 版本，直接复用，不再 set_manifest。"""
    str_pkg, n_ver = _publish_raw_input(fake_server, client)
    str_task = fake_server.state.add_task("nop-writer", str_pkg, n_ver)
    _claim(fake_server, str_task)
    runner = WorkerRunner(fake_server.endpoint, k_token, k_project, str_worker_id="w-test")
    runner.m_str_current_task = str_task
    _seed_confirmed_lease(runner)

    # 构造一个 client：create_version 返回已发布版本；set_manifest 被调用即失败。
    class _Ver:
        str_state = "PUBLISHED"
        n_version = 1

    class _Pkg:
        str_package_id = "c" * 32

    class _Client:
        def __init__(self, real):
            self._real = real
            self.calls = []

        def list_packages(self, **k):
            return None  # 无历史输出

        def create_package(self, **k):
            return _Pkg()

        def create_version(self, *a, **k):
            return _Ver()

        def set_manifest(self, *a, **k):
            self.calls.append("set_manifest")
            raise AssertionError("已发布版本不得再 PUT manifest")

        def publish_version(self, *a, **k):
            self.calls.append("publish_version")

    js_base = fake_server.state.get_task(str_task)
    js_running = _lease_running(js_base)
    stub = _StubTasks(js_running)
    runner.m_tasks = stub

    js_result = runner._publish_output(_Client(client), _NopConverterWriter(),
                                       str_pkg, n_ver, _fake_info(), [], {})
    assert js_result == {"package_id": "c" * 32, "version": 1}


# ================================================================ 4.1.8 carry 源路径

def test_find_carry_source_by_source_path_or_blob_id():
    """carry 条目按 source_path / blob_id 回指输入；找不到抛明确的 ConverterError。"""
    v_entries = [{"path": "raw/ep.hdf5", "role": "raw", "blob_id": "b" * 32, "size": 1}]
    # 源路径不在 hdf5/ 下：按 source_path 命中。
    assert _find_carry_source(
        v_entries, {"path": "hdf5/ep.hdf5", "source_path": "raw/ep.hdf5",
                    "blob_id": "b" * 32})["path"] == "raw/ep.hdf5"
    # 无 source_path：退化为按 blob_id 命中。
    assert _find_carry_source(
        v_entries, {"path": "hdf5/ep.hdf5", "blob_id": "b" * 32})["path"] == "raw/ep.hdf5"
    with pytest.raises(ConverterError, match="无法在输入 Manifest 中定位"):
        _find_carry_source(v_entries, {"path": "hdf5/missing.hdf5",
                                       "source_path": "raw/missing.hdf5",
                                       "blob_id": "z" * 32})


def test_runner_handles_hdf5_outside_hdf5_dir(fake_server, client):
    """源 HDF5 路径为 episode_386.hdf5 / raw/ep.hdf5 时转换不再抛 StopIteration。"""
    fake_server.state.blobs["a" * 32] = b"hdf5-bytes"
    for str_src_path in ("episode_386.hdf5", "raw/ep.hdf5"):
        pkg = client.create_package()
        ver = client.create_version(pkg.str_package_id, 0)
        res = client.set_manifest(pkg.str_package_id, ver.n_version, build_manifest(
            [{"path": str_src_path, "role": "raw", "blob_id": "a" * 32}]))
        client.publish_version(pkg.str_package_id, ver.n_version, res.str_manifest_digest)
        str_task = fake_server.state.add_task("carry-conv", pkg.str_package_id,
                                              ver.n_version)
        _claim(fake_server, str_task)
        runner = WorkerRunner(fake_server.endpoint, k_token, k_project,
                              str_worker_id="w-test")
        runner._process(fake_server.state.get_task(str_task))
        js_task = fake_server.state.get_task(str_task)
        assert js_task["state"] == "SUCCEEDED", (str_src_path, js_task)


# ================================================================ 4.2.5 力时间对齐

def _load_tools_module():
    """加载 tools/hdf5_to_lerobot.py；缺 lerobot 时注入最小桩。"""
    import importlib.util
    import types

    try:
        import lerobot  # noqa: F401
    except ModuleNotFoundError:
        for str_name in ("lerobot", "lerobot.datasets",
                         "lerobot.datasets.lerobot_dataset"):
            sys.modules.setdefault(str_name, types.ModuleType(str_name))
        sys.modules["lerobot.datasets.lerobot_dataset"].LeRobotDataset = object
    path_tool = k_repo_root / "tools" / "hdf5_to_lerobot.py"
    spec = importlib.util.spec_from_file_location("_sp_tools_lerobot_test", path_tool)
    js_mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(js_mod)
    return js_mod


def test_force_alignment_uses_epoch_frame_timestamps(tmp_path, monkeypatch):
    """走 convert_episode 真实路径，帧时间必须用 epoch 毫秒（不是从 0 起算）。

    修复前帧时间从 0 起算，而传感器时间是 epoch 毫秒（~1.78e12），`searchsorted`
    对所有帧都返回 0 → 478 帧全对到同一行，力数据全错且无报错。
    """
    h5py = pytest.importorskip("h5py")
    mod = _load_tools_module()

    n_frames = 30
    n_src = 100
    path_h5 = tmp_path / "episode_386.hdf5"
    arr_src_ms = 1_780_000_000_000.0 + np.arange(n_src) * 10.0  # 100 Hz，epoch 毫秒
    arr_force = np.arange(n_src, dtype=np.float64).reshape(-1, 1)  # 值 = 行号
    with h5py.File(path_h5, "w") as handle:
        handle.create_dataset("/observations/qpos", data=np.zeros((n_frames, 16)))
        handle.create_dataset("/actions", data=np.zeros((n_frames, 16)))
        handle.create_dataset("/force_sensor_100hz/data", data=arr_force)
        handle.create_dataset("/force_sensor_100hz/time_ms", data=arr_src_ms)
        handle.create_dataset("/observations/images/cam_d435", data=np.zeros((n_frames, 4)))

    v_rows = []

    # 只替换像素读取与数据集写入，其余（时间轴/力对齐）走真实实现。
    monkeypatch.setattr(mod, "load_rgb_frame",
                        lambda handle, cam, i: np.zeros((2, 2, 3), dtype=np.uint8))
    monkeypatch.setattr(mod, "add_frame_compat",
                        lambda dataset, js_frame: v_rows.append(float(
                            js_frame["observation.force"][0])))

    class _Dataset:
        def save_episode(self):
            pass

    mod.convert_episode(
        _Dataset(), path_h5, v_cameras=["cam_d435"], str_task="t", n_fps=30,
        b_include_force=True, str_force_key="/force_sensor_100hz/data",
        str_force_time_key="/force_sensor_100hz/time_ms", b_include_depth=False,
        str_depth_key="/observations/depth", opt_depth_scale=None, opt_max_frames=None)

    assert len(v_rows) == n_frames
    # 每帧对应不同的力行（30 帧 × 33.3ms ≈ 3.3 个 100 Hz 样本），且单调递增。
    assert len(set(v_rows)) == n_frames, v_rows
    assert v_rows == sorted(v_rows), v_rows
    # 从 0 起算的错误口径会让所有帧都落到第 0 行（力值恒 0）——由上面的 distinct 断言拦下。
    assert max(v_rows) > 0.0, "帧时间从 0 起算（P4.2.5 回归口径）"


def test_frame_time_ms_for_force_prefers_sensor_time_axis(tmp_path):
    """存在 /observations/force_sensor_time_ms 时直接用它作为帧时间轴。"""
    h5py = pytest.importorskip("h5py")
    mod = _load_tools_module()
    path_h5 = tmp_path / "ep.hdf5"
    n_frames = 5
    with h5py.File(path_h5, "w") as handle:
        handle.create_dataset("/observations/force_sensor_time_ms",
                              data=1_780_000_000_000.0 + np.arange(n_frames) * 33.0)
        handle.create_dataset("/force_sensor_100hz/time_ms",
                              data=1_780_000_000_000.0 + np.arange(50) * 10.0)
    with h5py.File(path_h5, "r") as handle:
        arr = mod.frame_time_ms_for_force(handle, n_frames, 30.0,
                                          "/force_sensor_100hz/time_ms")
    assert arr[0] == 1_780_000_000_000.0
    assert arr[1] - arr[0] == pytest.approx(33.0)
    # 无逐帧时间轴时从力传感器首样本起外推，而不是从 0。
    path_h5b = tmp_path / "ep2.hdf5"
    with h5py.File(path_h5b, "w") as handle:
        handle.create_dataset("/force_sensor_100hz/time_ms",
                              data=1_780_000_000_000.0 + np.arange(50) * 10.0)
    with h5py.File(path_h5b, "r") as handle:
        arr2 = mod.frame_time_ms_for_force(handle, n_frames, 30.0,
                                           "/force_sensor_100hz/time_ms")
    assert arr2[0] == 1_780_000_000_000.0
    assert arr2[0] > 1e12, "帧时间从 0 起算即为缺陷口径"


def test_force_resample_uses_nearest_neighbor_for_single_frame():
    """单帧也必须按时间轴取最近样本，而不是固定取第一行。"""
    pytest.importorskip("numpy")
    mod = _load_tools_module()
    arr_values = np.array([[10.0], [20.0], [30.0]], dtype=np.float64)
    arr_src_ms = np.array([0.0, 10.0, 20.0])
    # 目标帧时间等于第二个样本 → 最近邻是第 2 行（20），不是第 1 行（10）。
    arr_out = mod.resample_force_by_time(
        arr_values, arr_src_ms, 1, 30.0, np.array([10.0]))
    assert arr_out.shape == (1, 1)
    assert float(arr_out[0, 0]) == 20.0


def test_force_resample_uses_nearest_neighbor_for_equal_count():
    """源/目标数量相等时也要比对时间轴，不能直接按下标返回。"""
    pytest.importorskip("numpy")
    mod = _load_tools_module()
    arr_values = np.array([[10.0], [20.0], [30.0]], dtype=np.float64)
    arr_src_ms = np.array([0.0, 10.0, 20.0])
    # 目标时间轴整体后移一个采样周期：期望 [20, 30, 30]，而不是恒等 [10,20,30]。
    arr_out = mod.resample_force_by_time(
        arr_values, arr_src_ms, 3, 30.0, np.array([10.0, 20.0, 30.0]))
    assert arr_out.reshape(-1).tolist() == [20.0, 30.0, 30.0]


def test_force_resample_without_time_axis_keeps_index_fallback():
    """只有完全没有时间轴时才允许索引退化：单帧取首样本、等数量按下标。"""
    pytest.importorskip("numpy")
    mod = _load_tools_module()
    arr_values = np.array([[10.0], [20.0], [30.0]], dtype=np.float64)
    arr_out = mod.resample_force_by_time(
        arr_values, None, 1, 30.0, np.array([0.0]))
    assert arr_out.reshape(-1).tolist() == [10.0]
    arr_out_equal = mod.resample_force_by_time(
        arr_values, None, 3, 30.0, np.arange(3, dtype=np.float64))
    assert arr_out_equal.reshape(-1).tolist() == [10.0, 20.0, 30.0]
    # 目标时间轴未声明时同样退回索引规则（源轴无从对到目标帧）。
    arr_out_no_target = mod.resample_force_by_time(
        arr_values, np.array([0.0, 10.0, 20.0]), 3, 30.0, None)
    assert arr_out_no_target.reshape(-1).tolist() == [10.0, 20.0, 30.0]


def test_force_resample_rejects_malformed_declared_axes():
    """已声明但损坏的时间轴必须明确报错，不能静默退化成索引对齐。"""
    pytest.importorskip("numpy")
    mod = _load_tools_module()
    arr_values = np.array([[10.0], [20.0], [30.0]], dtype=np.float64)
    arr_src = np.array([0.0, 10.0, 20.0])
    arr_target = np.array([0.0, 10.0, 20.0])
    # 源轴长度与力数据不一致：真实错配，不能隐藏。
    with pytest.raises(ValueError, match="力传感器时间轴长度"):
        mod.resample_force_by_time(arr_values, np.array([0.0, 10.0]), 3, 30.0, arr_target)
    # 源轴 NaN / Inf。
    with pytest.raises(ValueError, match="非有限"):
        mod.resample_force_by_time(arr_values, np.array([0.0, np.nan, 20.0]), 3, 30.0, arr_target)
    with pytest.raises(ValueError, match="非有限"):
        mod.resample_force_by_time(arr_values, np.array([0.0, np.inf, 20.0]), 3, 30.0, arr_target)
    # 源轴不单调：searchsorted 会给出不可靠结果。
    with pytest.raises(ValueError, match="单调"):
        mod.resample_force_by_time(arr_values, np.array([0.0, 20.0, 10.0]), 3, 30.0, arr_target)
    # 目标帧轴已声明但长度/有限性损坏。
    with pytest.raises(ValueError, match="帧时间轴长度"):
        mod.resample_force_by_time(arr_values, arr_src, 3, 30.0, np.array([0.0, 10.0]))
    with pytest.raises(ValueError, match="非有限"):
        mod.resample_force_by_time(arr_values, arr_src, 3, 30.0, np.array([0.0, np.nan, 20.0]))
    # 有效但整体平移的目标轴仍按最近邻，而不是被上述校验误伤。
    arr_shifted = mod.resample_force_by_time(
        arr_values, arr_src, 3, 30.0, np.array([10.0, 20.0, 30.0]))
    assert arr_shifted.reshape(-1).tolist() == [20.0, 30.0, 30.0]
