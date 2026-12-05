"""批次 5 剩余条目（§6.6 Worker / QC）回归测试。

一个主题一节；每节先记录基线失败原文，再作为实现后的判据。条目编号与
`docs/code-review-remediation-plan.md` §6.6 对应，判据取自整批设计 §6.1/§6.2/§6.3 与
决策设计 D7 及其 §4 验收矩阵。

B5-6.6-02（§6.1 RELEASE 证据与金标门槛）
    语义目标是"窗口内首次显著上升的左端采样时刻"（`n_lo + v_inc[0]`），最后一次上升
    只作旧算法对照；金标未验收前**不切新生产规则**（门控 G2：无数据不启用），离线对照
    入口给出两算法的有符号误差、R05/R06/R07 迁移与 `verified` 结论。
"""

from __future__ import annotations

import json
import io
import os
import sys
from pathlib import Path

import numpy as np
import pytest

k_repo_root = Path(__file__).resolve().parents[2]
for str_path in (str(k_repo_root / "python"), str(k_repo_root / "worker")):
    if str_path not in sys.path:
        sys.path.insert(0, str_path)

from qc.event_qc import release_golden
from qc.io.errors import QcInputError
from qc.event_qc.temporal import (QcTemporalError, evidence_times_ms,
                                  k_release_rule_first, k_release_rule_legacy,
                                  k_release_rule_active)
from qc.report.sampling_report import (QcOptionError, build_report, k_blind_audit_ratio,
                                       k_high_risk_pass_ratio, k_rule_change_ratio,
                                       ratios_for_stage, resolve_ratio)
from qc.sampling.sampling import k_sampling_pass_ratio, k_sampling_reject_ratio


# ------------------------------------------------------- B5-6.6-02 证据时刻

# 断续/反复上升：上升左端索引 = [1, 3, 4, 6]（首 1、末 6），两算法必须给出不同时刻。
k_repeated_qpos = [0.0, 0.0, 0.2, 0.1, 0.3, 0.5, 0.4, 0.6, 0.6, 0.6, 0.6, 0.6]


def _frame_us(n_count: int, n_dt: int = 33333) -> np.ndarray:
    return np.arange(n_count, dtype=np.int64) * n_dt


def test_release_first_rise_is_the_documented_semantics():
    """§6.1：首次显著上升的左端采样时刻 = `n_lo + v_inc[0]`（阈值 1e-6 不变）。"""
    arr_us = _frame_us(len(k_repeated_qpos))
    js_first = evidence_times_ms(np.asarray(k_repeated_qpos), 0, len(k_repeated_qpos),
                                 arr_us, str_release_rule=k_release_rule_first)
    assert js_first["available"] is True
    assert js_first["release_start_us"] == int(arr_us[1]), js_first


def test_release_legacy_rule_remains_last_rise_control():
    """金标未验收前生产规则不动：默认仍是"最后一次上升"，仅作旧算法对照。"""
    arr_us = _frame_us(len(k_repeated_qpos))
    js_default = evidence_times_ms(np.asarray(k_repeated_qpos), 0, len(k_repeated_qpos), arr_us)
    js_legacy = evidence_times_ms(np.asarray(k_repeated_qpos), 0, len(k_repeated_qpos), arr_us,
                                  str_release_rule=k_release_rule_legacy)
    assert js_default["release_start_us"] == int(arr_us[6]), js_default
    assert js_legacy["release_start_us"] == int(arr_us[6]), js_legacy
    # 门控状态显式可查：生产默认规则仍是旧算法，qc_rule_version 不因本条目变更。
    from qc.versions.cache import k_qc_rule_version

    assert k_release_rule_active == k_release_rule_legacy
    assert k_qc_rule_version == "qc_v2.0"


def test_release_window_offset_applies_left_end_convention():
    """窗口左端偏移后仍是 `n_lo + v_inc[0]`，与 GRASP 首次下降同一 np.diff 左端约定。"""
    arr_us = _frame_us(len(k_repeated_qpos))
    js_first = evidence_times_ms(np.asarray(k_repeated_qpos), 2, 9, arr_us,
                                 str_release_rule=k_release_rule_first)
    assert js_first["release_start_us"] == int(arr_us[3]), js_first


def test_release_without_any_rise_gives_no_evidence():
    """§6.1：无上升不给证据（不是给旧/首之外的兜底值）。"""
    arr_us = _frame_us(6)
    arr_qpos = np.asarray([1.0, 0.9, 0.8, 0.7, 0.6, 0.5])
    for str_rule in (k_release_rule_first, k_release_rule_legacy):
        js_out = evidence_times_ms(arr_qpos, 0, 6, arr_us, str_release_rule=str_rule)
        assert js_out["available"] is True
        assert "release_start_us" not in js_out, js_out


def test_release_length_and_window_mismatch_fail_explicitly():
    """§6.1：时间戳/特征长度不匹配等输入错误明确失败，不静默截断。"""
    arr_us = _frame_us(6)
    arr_qpos = np.asarray([0.0, 0.1, 0.2, 0.3, 0.4, 0.5])
    with pytest.raises(QcTemporalError):
        evidence_times_ms(arr_qpos, 0, 6, arr_us[:5])
    with pytest.raises(QcTemporalError):
        evidence_times_ms(arr_qpos, 0, 7, arr_us)
    with pytest.raises(QcTemporalError):
        evidence_times_ms(arr_qpos, -1, 6, arr_us)


# ------------------------------------------------------- B5-6.6-02 离线对照入口

def _golden_instance(str_id: str, str_category: str, v_qpos, n_label_index: int,
                     v_us=None, d_dt_ms=1000.0 / 30.0, f_sigma_ms=5.0) -> dict:
    """构造一条金标实例（含 §6.1 要求的脱敏 ID/版本/SHA/采样时刻/序列/窗口/边界/误差/标定）。"""
    v_us = list(v_us) if v_us is not None else [int(i * d_dt_ms * 1000) for i in range(len(v_qpos))]
    return {
        "instance_id": str_id,
        "category": str_category,
        "data_id": f"desens-{str_id}",
        "source_version": "pkg/3",
        "source_sha256": "a" * 64,
        "frame_times_us": v_us,
        "gripper_sequence": [float(x) for x in v_qpos],
        "window_us": [0, v_us[-1] + int(d_dt_ms * 1000)],
        "label_us": int(v_us[n_label_index]),
        "label_semantics": "release_open_start",
        "sigma_sync_ms": f_sigma_ms,
        "dt_max_ms": d_dt_ms,
        "b_ms": 0.0,
        "calibration_version": "cal_v1",
    }


def _coverage_instances() -> list:
    """覆盖 §6.1 要求的五类实例：单次、断续/反复上升、噪声、窗口边界、不规则采样。"""
    v_qpos_single = [0.0, 0.0, 0.0, 0.3, 0.6, 0.8, 1.0, 1.0]
    v_qpos_repeated = k_repeated_qpos
    # 噪声：小幅抖动（> 1e-6）在首个真实上升之前就制造上升左端。
    v_qpos_noisy = [0.0, 0.002, 0.0, 0.001, 0.0, 0.4, 0.7, 0.9, 1.0, 1.0]
    # 窗口边界：窗口起点就是上升左端。
    v_qpos_edge = [0.0, 0.5, 0.9, 1.0, 1.0]
    v_us_irregular = [0, 15000, 41000, 90000, 121000, 160000, 205000, 244000]
    v_qpos_irregular = [0.0, 0.0, 0.0, 0.2, 0.6, 0.9, 1.0, 1.0]
    return [
        _golden_instance("g-single", "single", v_qpos_single, 3),
        _golden_instance("g-repeated", "repeated", v_qpos_repeated, 1),
        _golden_instance("g-noisy", "noisy", v_qpos_noisy, 1),
        _golden_instance("g-edge", "window_edge", v_qpos_edge, 1),
        _golden_instance("g-irregular", "irregular", v_qpos_irregular, 3, v_us=v_us_irregular),
    ]


def test_release_golden_verifies_first_rise_and_reports_rule_migration():
    """§6.1 判据：明确标为开度起点的实例，新算法误差在 τ_pass 内且无新增 R07。"""
    js_out = release_golden.compare_release_rules({"instances": _coverage_instances()})
    assert js_out["coverage"]["missing"] == [], js_out["coverage"]
    assert js_out["failures"] == [], js_out["failures"]
    assert js_out["verified"] is True
    map_rows = {js_row["instance_id"]: js_row for js_row in js_out["instances"]}
    # 反复上升：旧算法落在最后一次上升（>τ_pass），新算法落在首次上升（R05）。
    assert map_rows["g-repeated"]["first_rise"]["rule"] == "R05"
    assert map_rows["g-repeated"]["legacy"]["rule"] in ("R06", "R07")
    assert abs(map_rows["g-repeated"]["first_rise"]["start_error_ms"]) <= \
        map_rows["g-repeated"]["first_rise"]["tau_pass_ms"]
    assert map_rows["g-repeated"]["rule_change"] == \
        f'{map_rows["g-repeated"]["legacy"]["rule"]}->R05'


def test_release_golden_rejects_label_at_last_rise():
    """判别性判据：把语义边界标在最后一次上升（旧算法口径）时不得通过。"""
    v_instances = _coverage_instances()
    for js_instance in v_instances:
        if js_instance["instance_id"] == "g-repeated":
            js_instance["label_us"] = js_instance["frame_times_us"][6]
    js_out = release_golden.compare_release_rules({"instances": v_instances})
    assert js_out["verified"] is False
    assert any("g-repeated" in str(s) for s in js_out["failures"]), js_out["failures"]


def test_release_golden_requires_complete_attachments_and_coverage():
    """附件字段缺失或类别未覆盖都只能记"未验收"，不得静默通过。"""
    js_out = release_golden.compare_release_rules({"instances": []})
    assert js_out["verified"] is False
    assert any("开度起点" in str(s) for s in js_out["failures"]), js_out["failures"]

    v_instances = _coverage_instances()
    del v_instances[0]["source_sha256"]
    js_out = release_golden.compare_release_rules({"instances": v_instances})
    assert js_out["verified"] is False
    assert "g-single" in js_out["missing_attachments"], js_out["missing_attachments"]
    assert any("附件" in str(s) for s in js_out["failures"]), js_out["failures"]

    js_out = release_golden.compare_release_rules({"instances": _coverage_instances()[:1]})
    assert js_out["verified"] is False
    assert set(js_out["coverage"]["missing"]) == {"repeated", "noisy", "window_edge",
                                                  "irregular"}


def test_release_golden_cli_writes_report_and_exit_code(tmp_path):
    """离线入口：读金标 JSON、打印对照结论，未通过时非零退出。"""
    path_golden = tmp_path / "golden.json"
    path_golden.write_text(json.dumps({"instances": _coverage_instances()}), encoding="utf-8")
    path_out = tmp_path / "report.json"
    assert release_golden.main([str(path_golden), "--report", str(path_out)]) == 0
    js_report = json.loads(path_out.read_text("utf-8"))
    assert js_report["verified"] is True

    path_bad = tmp_path / "bad.json"
    path_bad.write_text(json.dumps({"instances": []}), encoding="utf-8")
    assert release_golden.main([str(path_bad)]) == 1


# ------------------------------------------------------- B5-6.6-05 抽检比例

def _pass_rows(n_count: int, f_s_event: float = 0.5) -> list:
    """同一分层的 PASS 行：s_event 不贴阈值（0.5 不落在 0.85/0.65 ±0.05 窗内）。"""
    return [{"episode_index": n_index, "decision": "PASS", "s_event": f_s_event,
             "score": 50, "priority": "P2", "task": "t", "robot": "r", "operator": "o",
             "annotation_digest": f"{n_index:064d}"}
            for n_index in range(n_count)]


def test_sampling_ratio_keeps_zero_and_one():
    """§6.3：只在缺键或 None 时取默认；0、1 都保留，不再被 `x or 默认值` 吃掉。"""
    assert resolve_ratio(0, k_sampling_pass_ratio, "pass_ratio") == 0.0
    assert resolve_ratio(0.0, k_sampling_pass_ratio, "pass_ratio") == 0.0
    assert resolve_ratio(1, k_sampling_pass_ratio, "pass_ratio") == 1.0
    assert resolve_ratio(None, k_sampling_pass_ratio, "pass_ratio") == k_sampling_pass_ratio
    assert ratios_for_stage("auto", {"pass_ratio": 0}) == (0.0, k_sampling_reject_ratio)
    assert ratios_for_stage("auto", {"pass_ratio": 1, "reject_ratio": 0}) == (1.0, 0.0)
    assert ratios_for_stage("rule_change", {"pass_ratio": 0}) == (0.0, k_rule_change_ratio)
    assert ratios_for_stage("new_robot_high_risk", {"reject_ratio": 0}) == \
        (k_high_risk_pass_ratio, 0.0)


def test_sampling_ratio_rejects_invalid_values():
    """§6.3：NaN/Inf、非数字（含布尔与数字字符串）及 [0,1] 外值一律拒绝。"""
    for opt_bad in (-0.01, 1.01, 2, float("nan"), float("inf"), float("-inf"),
                    True, False, "0.5", [0.5], {"ratio": 0.5}):
        with pytest.raises(QcOptionError):
            resolve_ratio(opt_bad, k_sampling_pass_ratio, "pass_ratio")
    with pytest.raises(QcOptionError):
        ratios_for_stage("auto", {"reject_ratio": 1.5})
    with pytest.raises(QcOptionError):
        build_report(_pass_rows(3), {}, {"blind_ratio": float("nan")})


def test_sampling_pass_ratio_zero_selects_no_proportional_pass():
    """pass_ratio=0 不再偷偷按默认 5% 抽检；1 保留为全抽（原算法与名单约束不变）。"""
    v_rows = _pass_rows(120)
    # 冷启动（同机器人 × 任务前 100 条）由原规则保留全量，与比例无关。
    js_zero = build_report(v_rows, {}, {"pass_ratio": 0})
    assert js_zero["ratios"]["pass"] == 0.0
    assert sorted(js_zero["selected"]["pass"]) == list(range(100)), js_zero["selected"]["pass"]
    js_full = build_report(v_rows, {}, {"pass_ratio": 1})
    assert js_full["ratios"]["pass"] == 1.0
    assert sorted(js_full["selected"]["pass"]) == list(range(120))
    js_default = build_report(v_rows, {}, {})
    assert js_default["ratios"]["pass"] == k_sampling_pass_ratio
    assert len(js_default["selected"]["pass"]) == 101


def test_sampling_blind_ratio_zero_keeps_authoritative_empty_list():
    """blind_ratio=0 输出权威 `blind: []`，字段不被移除（Web 不得回退成缺失口径）。"""
    v_rows = _pass_rows(20)
    js_report = build_report(v_rows, {}, {"blind_ratio": 0})
    assert js_report["ratios"]["blind"] == 0.0
    assert js_report["blind"] == []
    js_default = build_report(v_rows, {}, {})
    assert js_default["ratios"]["blind"] == k_blind_audit_ratio
    assert len(js_default["blind"]) == 2  # 20 人审 × 10%，向上取整至少 1 条


def test_sampling_acceptance_upper_zero_is_preserved():
    """同一个 `or 默认值` 坑：acceptance_upper=0（零容忍）必须保留，不被换成 0.02。"""
    js_report = build_report(_pass_rows(3), {}, {"acceptance_upper": 0})
    assert js_report["acceptance"]["target_upper"] == 0.0


def test_pipeline_rejects_invalid_ratio_before_reading_dataset(tmp_path):
    """任务 JSON 入口（pipeline）在开工前校验比例：非法值明确失败，不静默取默认。"""
    from qc.io.loader import QcInputError
    from qc.pipeline import run_qc_package

    with pytest.raises(QcOptionError) as exc_info:
        run_qc_package(tmp_path, "", [], {"pass_ratio": -0.5}, {})
    assert "pass_ratio" in str(exc_info.value), str(exc_info.value)
    # 合法比例不拦：仍然走到数据集读取，按输入缺失失败（证明闸门只针对选项）。
    with pytest.raises(QcInputError):
        run_qc_package(tmp_path, "", [], {"pass_ratio": 0}, {})


# ------------------------------------------------------- B5-6.6-04 路径解析

def _write_nonempty_root_dataset(path_input: Path) -> None:
    """非空数据集根（`ds/`）的下载产物：与 runner 的 `下载根 / entry.path` 一致。"""
    (path_input / "ds/meta").mkdir(parents=True)
    (path_input / "ds/meta/info.json").write_text(
        json.dumps({"codebase_version": "v3.0", "fps": 30}), encoding="utf-8")
    (path_input / "ds/annotations/lerobot_events/v2").mkdir(parents=True)
    (path_input / "ds/annotations/lerobot_events/v2/episode-000000.jsonl").write_text(
        json.dumps({"schema_version": 2, "record": "episode", "episode_index": 0,
                    "outcome": "success"}) + "\n", encoding="utf-8")
    (path_input / "ds/conversion").mkdir(parents=True)
    (path_input / "ds/conversion/report.json").write_text(
        json.dumps({"provenance": {"hdf5_digest": "h", "lerobot_digest": "l"}}),
        encoding="utf-8")


def test_manifest_path_resolves_under_root_prefixes():
    """§6.3：输入下载根 + 完整 Manifest 相对路径；空根/多层根/相似前缀都按原样解析。"""
    from qc.io.manifest_path import resolve_manifest_path

    path_root = Path("/tmp/b5-manifest-root")
    assert resolve_manifest_path(path_root, "meta/info.json") == path_root / "meta/info.json"
    assert resolve_manifest_path(path_root, "ds/meta/info.json") == (
        path_root / "ds/meta/info.json")
    assert resolve_manifest_path(path_root, "a/b/data/x.parquet") == (
        path_root / "a/b/data/x.parquet")
    # 相似前缀：根是 ds/ 但条目在 ds2/ 时**不裁剪**，按完整路径解析（否则会读到 ds/ 下）。
    assert resolve_manifest_path(path_root, "ds2/annotations/x.jsonl") == (
        path_root / "ds2/annotations/x.jsonl")


def test_manifest_path_rejects_escape_and_damaged_paths(tmp_path):
    """§6.3：绝对路径、`..`、空段、目录路径与逃逸链接都拒绝，不跟随出根。"""
    from qc.io.manifest_path import ManifestPathError, resolve_manifest_path

    path_root = tmp_path / "input"
    path_root.mkdir()
    path_outside = tmp_path / "outside"
    path_outside.mkdir()
    (path_outside / "secret.json").write_text("{}", encoding="utf-8")
    (path_root / "escape").symlink_to(path_outside, target_is_directory=True)
    v_bad = ["/etc/passwd", "../outside/secret.json", "ds/../../outside/secret.json",
             "", ".", "..", "ds/", "ds//meta/info.json", "escape/secret.json",
             "a\u0000b"]
    for str_bad in v_bad:
        with pytest.raises(ManifestPathError):
            resolve_manifest_path(path_root, str_bad)


def test_annotation_and_report_use_full_manifest_path_under_nonempty_root(tmp_path):
    """B5-6.6-04 主判据：数据集根非空时，标注与转换报告的本地查找与下载路径一致。"""
    from qc.io import loader
    from sp_worker import converters

    path_input = tmp_path / "input"
    _write_nonempty_root_dataset(path_input)

    assert loader.dataset_root([{"path": "ds/meta/info.json", "role": "raw"}]) == "ds/"
    assert loader.load_info(path_input, "ds/")["codebase_version"] == "v3.0"
    js_ann = loader.load_episode_annotations(
        path_input, "ds/", 0,
        {"path": "ds/annotations/lerobot_events/v2/episode-000000.jsonl"})
    assert js_ann["episode"]["episode_index"] == 0, js_ann
    js_report = converters._load_conversion_report(
        [{"path": "ds/conversion/report.json"}], path_input, "ds/")
    assert js_report["provenance"]["hdf5_digest"] == "h", js_report


def test_annotation_and_report_reject_escaping_manifest_path(tmp_path):
    """外部/损坏的 Manifest 路径不得读到下载根之外的文件。"""
    from qc.io import loader
    from sp_worker import converters

    path_input = tmp_path / "input"
    _write_nonempty_root_dataset(path_input)
    (tmp_path / "annotations").mkdir()
    (tmp_path / "annotations/episode-000000.jsonl").write_text("{}\n", encoding="utf-8")

    with pytest.raises(loader.QcInputError):
        loader.load_episode_annotations(
            path_input, "ds/", 0, {"path": "../annotations/episode-000000.jsonl"})
    with pytest.raises(converters.ConverterError):
        converters._load_conversion_report(
            [{"path": "../conversion/report.json"}], path_input, "ds/")


def test_dataset_root_path_escape_rejected(tmp_path):
    """数据集根只用于拼内部路径，且同样走受校验的解析：带 `..` 的根不得越界读。"""
    from qc.io import loader

    path_input = tmp_path / "input"
    path_input.mkdir()
    (tmp_path / "meta").mkdir()
    (tmp_path / "meta/info.json").write_text(
        json.dumps({"codebase_version": "v3.0", "fps": 30}), encoding="utf-8")
    with pytest.raises(loader.QcInputError):
        loader.load_info(path_input, "../")


def test_preview_converter_rejects_escaping_dataset_root(tmp_path):
    """预览转换器的数据集内部路径也走共享解析：根带 `..` 不得越出下载根。"""
    from sp_worker.converters import ConverterError, LeRobotV3PreviewConverter

    path_input = tmp_path / "input"
    path_input.mkdir()
    (tmp_path / "xmeta").mkdir()
    (tmp_path / "xmeta/info.json").write_text(
        json.dumps({"codebase_version": "v3.0"}), encoding="utf-8")
    with pytest.raises(ConverterError) as exc_info:
        LeRobotV3PreviewConverter().convert(
            [{"path": "../xmeta/info.json", "role": "raw", "blob_id": "b"}],
            path_input, tmp_path / "out", {})
    assert "越出" in str(exc_info.value) or "非法段" in str(exc_info.value), str(exc_info.value)


# ------------------------------------------------------- B5-6.6-01 严格沙箱（D7）

k_dumpable_child_script = (
    "import sys\n"
    "pid = sys.argv[1]\n"
    "try:\n"
    "    data = open('/proc/%s/environ' % pid, 'rb').read()\n"
    "    print('READ_OK', len(data))\n"
    "except OSError as exc:\n"
    "    print('DENIED', type(exc).__name__)\n"
)


def _plain_child_env_read(n_pid: int) -> str:
    """同 UID、同 user namespace 的子进程读父进程 environ（不经 unshare）。"""
    import subprocess

    proc = subprocess.run([sys.executable, "-c", k_dumpable_child_script, str(n_pid)],
                          capture_output=True, text=True, timeout=30)
    return f"{proc.stdout.strip()} {proc.stderr.strip()}".strip()


class _FakeConverterProc:
    """替身转换进程：记录 argv，并按需写入/不写入结果文件。

    `run_converter_in_subprocess` 现在用独立的 `_BoundedPipe(proc.stderr)` 排空输出、
    用 `proc.wait()` 等结束；替身必须提供同样的接口（`stderr` 可读流 + `wait`），
    否则会以 AttributeError 冒充转换失败。
    """

    def __init__(self, v_cmd, path_result: Path, n_returncode: int, str_stderr: str) -> None:
        self.args = v_cmd
        self.pid = 4242
        self.returncode = n_returncode
        self.m_str_stderr = str_stderr
        self.m_v_cmd = v_cmd
        self.stderr = io.BytesIO(str_stderr.encode("utf-8"))
        if n_returncode == 0:
            path_result.write_text(json.dumps({"ok": True, "entries": []}), encoding="utf-8")

    def communicate(self, timeout=None):
        return b"", self.m_str_stderr.encode("utf-8")

    def wait(self, timeout=None):
        return self.returncode

    def poll(self):
        return self.returncode


def test_harden_parent_process_hides_environ_from_same_uid(tmp_path):
    """D7：硬化前后必须是可对照的一对——同 UID 子进程先能读、后读不到父进程环境。"""
    import ctypes

    from sp_worker import sandbox

    if os.geteuid() == 0:
        pytest.skip("以 root 运行：/proc 访问不受 dumpable 约束，无法据此验证保护")
    libc = ctypes.CDLL("libc.so.6", use_errno=True)
    # 测试进程先回到默认可转储态，保证"硬化前可读"这一对照真实成立（同一进程内可逆）。
    libc.prctl(sandbox.k_pr_set_dumpable, 1, 0, 0, 0)
    assert sandbox.parent_protection_active() is False
    assert _plain_child_env_read(os.getpid()).startswith("READ_OK")

    sandbox.harden_parent_process()
    assert sandbox.parent_protection_active() is True
    assert _plain_child_env_read(os.getpid()).startswith("DENIED")
    # 幂等：重复调用不改变结论，也不抛错。
    sandbox.harden_parent_process()
    assert sandbox.parent_protection_active() is True


def test_isolation_probe_rejects_missing_tool(monkeypatch):
    """D7：缺 unshare 工具必须非零退出，不告警放行。"""
    from sp_worker import sandbox

    monkeypatch.setattr(sandbox, "_b_isolation_ready", False)
    monkeypatch.setattr(sandbox, "_run_isolation_probe",
                        lambda *a, **k: (_ for _ in ()).throw(FileNotFoundError("unshare")))
    with pytest.raises(sandbox.WorkerSandboxError) as exc_info:
        sandbox.ensure_isolation_ready()
    assert "缺少隔离工具" in str(exc_info.value), str(exc_info.value)


def test_isolation_probe_rejects_denied_and_timeout_and_ineffective(monkeypatch):
    """D7：权限拒绝、探测超时、命名空间没生效（仍有非回环网卡）都不许放行。"""
    import subprocess as _subprocess

    from sp_worker import sandbox

    monkeypatch.setattr(sandbox, "_b_isolation_ready", False)
    monkeypatch.setattr(sandbox, "_run_isolation_probe", lambda *a, **k: _subprocess.CompletedProcess(
        a[0], 1, b"", b"unshare: unshare failed: Operation not permitted\n"))
    with pytest.raises(sandbox.WorkerSandboxError) as exc_info:
        sandbox.ensure_isolation_ready()
    assert "Operation not permitted" in str(exc_info.value), str(exc_info.value)

    monkeypatch.setattr(sandbox, "_b_isolation_ready", False)
    monkeypatch.setattr(sandbox, "_run_isolation_probe", lambda *a, **k: _subprocess.CompletedProcess(
        a[0], 3, b"", b""))
    with pytest.raises(sandbox.WorkerSandboxError):
        sandbox.ensure_isolation_ready()

    monkeypatch.setattr(sandbox, "_b_isolation_ready", False)
    def _timeout(*a, **k):
        raise _subprocess.TimeoutExpired(cmd=a[0], timeout=sandbox.k_probe_timeout_seconds)
    monkeypatch.setattr(sandbox, "_run_isolation_probe", _timeout)
    with pytest.raises(sandbox.WorkerSandboxError) as exc_info:
        sandbox.ensure_isolation_ready()
    assert "超时" in str(exc_info.value), str(exc_info.value)


def test_isolation_probe_uses_cleaned_env_and_real_python(monkeypatch):
    """D7：探测用清理后的环境与真实解释器，凭据不进子进程；成功结果可复用。"""
    import subprocess as _subprocess

    from sp_worker import sandbox

    monkeypatch.setattr(sandbox, "_b_isolation_ready", False)
    monkeypatch.setenv("SP_TOKEN", "super-secret-token")
    v_seen = {}

    def _run(v_cmd, **kwargs):
        v_seen["cmd"] = v_cmd
        v_seen["env"] = kwargs.get("env")
        return _subprocess.CompletedProcess(v_cmd, 0, b"", b"")

    monkeypatch.setattr(sandbox, "_run_isolation_probe", _run)
    sandbox.ensure_isolation_ready()
    sandbox.ensure_isolation_ready()  # 第二次走缓存，不再探测
    assert v_seen["cmd"][:len(sandbox.k_isolation_argv_prefix)] == \
        list(sandbox.k_isolation_argv_prefix)
    assert v_seen["cmd"][len(sandbox.k_isolation_argv_prefix)] == sys.executable
    assert "SP_TOKEN" not in (v_seen["env"] or {})
    monkeypatch.setattr(sandbox, "_b_isolation_ready", False)


def test_converter_refuses_to_launch_without_parent_protection(monkeypatch, tmp_path):
    """D7：父进程保护未生效时拒绝启动转换（不"补一次"），也不会有任何子进程。"""
    from sp_worker import sandbox

    monkeypatch.setattr(sandbox, "parent_protection_active", lambda: False)
    v_spawned = []
    monkeypatch.setattr(sandbox.subprocess, "Popen",
                        lambda *a, **k: v_spawned.append(a) or pytest.fail("不应启动子进程"))
    with pytest.raises(sandbox.WorkerSandboxError) as exc_info:
        sandbox.run_converter_in_subprocess("stub", [], tmp_path / "in", tmp_path / "out",
                                           {}, tmp_path)
    assert "PR_SET_DUMPABLE" in str(exc_info.value), str(exc_info.value)
    assert v_spawned == []


def test_converter_command_always_carries_isolation(monkeypatch, tmp_path):
    """D7：转换命令每次都以同一组 unshare 参数启动，任务参数不能关闭隔离或换宿主网络。"""
    from sp_worker import sandbox

    monkeypatch.setattr(sandbox, "parent_protection_active", lambda: True)
    v_cmds = []
    path_result = tmp_path / sandbox.k_result_filename

    def _popen(v_cmd, **kwargs):
        v_cmds.append(list(v_cmd))
        return _FakeConverterProc(v_cmd, path_result, 0, "")

    monkeypatch.setattr(sandbox.subprocess, "Popen", _popen)
    v_out = sandbox.run_converter_in_subprocess(
        "stub", [], tmp_path / "in", tmp_path / "out",
        {"disable_isolation": True, "network": "host"}, tmp_path)
    assert v_out == []
    assert v_cmds[0][:len(sandbox.k_isolation_argv_prefix)] == list(sandbox.k_isolation_argv_prefix)
    assert "sp_worker.converter_child" in v_cmds[0]


def test_converter_isolation_launch_failure_is_not_a_converter_error(monkeypatch, tmp_path):
    """D7：实际隔离启动失败即沙箱不可用——不执行转换、不产出、不发布、不重试未隔离版本。"""
    from sp_worker import sandbox

    monkeypatch.setattr(sandbox, "parent_protection_active", lambda: True)

    def _popen(v_cmd, **kwargs):
        return _FakeConverterProc(v_cmd, tmp_path / sandbox.k_result_filename, 1,
                                  "unshare: unshare failed: Operation not permitted\n")

    monkeypatch.setattr(sandbox.subprocess, "Popen", _popen)
    with pytest.raises(sandbox.WorkerSandboxError) as exc_info:
        sandbox.run_converter_in_subprocess("stub", [], tmp_path / "in", tmp_path / "out",
                                           {}, tmp_path)
    assert "转换隔离启动失败" in str(exc_info.value), str(exc_info.value)
    assert not (tmp_path / sandbox.k_result_filename).exists()


def test_cli_hardens_before_touching_credentials(monkeypatch, tmp_path):
    """D7：CLI 必须在读密码文件/凭据之前完成父进程保护；保护失败即配置错误退出。"""
    import sp_worker.__main__ as cli
    from sp_worker import sandbox

    v_calls = []

    def _harden():
        v_calls.append("harden")
        raise sandbox.WorkerSandboxError("测试：能力不足")

    monkeypatch.setattr(sandbox, "harden_parent_process", _harden)
    monkeypatch.setattr(cli, "_read_password_file",
                        lambda str_path: v_calls.append("password") or "pw")
    path_pw = tmp_path / "pw"
    path_pw.write_text("pw\n", encoding="utf-8")
    path_pw.chmod(0o600)

    n_rc = cli.main(["--endpoint", "http://127.0.0.1:1", "--project", "p",
                     "--username", "u", "--password-file", str(path_pw)])
    assert n_rc == 2
    assert v_calls == ["harden"], v_calls


def test_cli_refuses_start_when_isolation_unavailable(monkeypatch, tmp_path):
    """D7：能力检查不通过时不得领取任务（也就不该走到读凭据与登录）。"""
    import sp_worker.__main__ as cli
    from sp_worker import sandbox

    v_calls = []
    monkeypatch.setattr(sandbox, "harden_parent_process", lambda: v_calls.append("harden"))
    monkeypatch.setattr(sandbox, "ensure_isolation_ready",
                        lambda: (_ for _ in ()).throw(sandbox.WorkerSandboxError("namespace 被禁")))
    monkeypatch.setattr(cli, "_read_password_file",
                        lambda str_path: v_calls.append("password") or "pw")
    path_pw = tmp_path / "pw"
    path_pw.write_text("pw\n", encoding="utf-8")
    path_pw.chmod(0o600)

    n_rc = cli.main(["--endpoint", "http://127.0.0.1:1", "--project", "p",
                     "--username", "u", "--password-file", str(path_pw)])
    assert n_rc == 2
    assert v_calls == ["harden"], v_calls




# ------------------------------------------------------- B5-6.6-03 帧边界与分片读取

class _CountingDecoder:
    """替身解码器：记录每个段被解码几次，返回确定的行（用于验证"每段只解码一次"）。"""

    def __init__(self, map_ranges):
        self.m_map_ranges = map_ranges
        self.m_v_calls = []

    def __call__(self, js_locator, v_columns=None):
        str_name = str(js_locator["name"])
        self.m_v_calls.append(str_name)
        n_first, n_last = self.m_map_ranges[str_name]
        return [{"index": n_index, "episode_index": n_index // 10,
                 "timestamp": n_index / 30.0} for n_index in range(n_first, n_last + 1)]


def _fake_segments(v_ranges):
    from qc.io.frames import FrameSegment

    return [FrameSegment(str_source=f"f{n_pos}.parquet", n_ordinal=0,
                         n_first_index=n_first, n_last_index=n_last,
                         map_locator={"name": str(n_pos)})
            for n_pos, (n_first, n_last) in enumerate(v_ranges)]


def test_resolve_frame_bounds_requires_complete_and_consistent_pair():
    """§6.2：只用完整键对；混搭/半缺/不一致/负值/非整数/to<from 都是输入错误。"""
    from qc.io.frames import resolve_frame_bounds

    assert resolve_frame_bounds({"dataset_from_index": 0, "dataset_to_index": 30}) == (0, 30)
    assert resolve_frame_bounds({"data_from_index": 5, "data_to_index": 9}) == (5, 9)
    assert resolve_frame_bounds({"dataset_from_index": 0, "dataset_to_index": 30,
                                 "data_from_index": 0, "data_to_index": 30}) == (0, 30)
    assert resolve_frame_bounds({"dataset_from_index": 0.0, "dataset_to_index": 30.0}) == (0, 30)
    for js_bad in (
            {"dataset_from_index": 0, "dataset_to_index": 30,
             "data_from_index": 1, "data_to_index": 30},   # 两对并存且不一致
            {"dataset_from_index": 0},                     # 半缺
            {"dataset_to_index": 30},
            {"dataset_from_index": None, "dataset_to_index": 30},
            {"data_from_index": 0},
            {},                                            # 没有完整对：不得静默全量
            {"dataset_from_index": -1, "dataset_to_index": 30},
            {"dataset_from_index": 0.5, "dataset_to_index": 30},
            {"dataset_from_index": True, "dataset_to_index": 30},
            {"dataset_from_index": "0", "dataset_to_index": 30},
            {"dataset_from_index": 30, "dataset_to_index": 10}):
        with pytest.raises(QcInputError):
            resolve_frame_bounds(js_bad)


def test_streaming_reader_decodes_each_segment_once_in_order():
    """§6.2：episode 按全局边界顺序读取，每个段（row group/分片）只解码一次。"""
    from qc.io.frames import StreamingFrameReader

    js_decoder = _CountingDecoder({"0": (0, 9), "1": (10, 19), "2": (20, 29)})
    js_reader = StreamingFrameReader(_fake_segments([(0, 9), (10, 19), (20, 29)]),
                                     js_decoder, v_columns=["index", "timestamp"])
    v_ranges = [js_reader.read_range(0, 10), js_reader.read_range(10, 20),
                js_reader.read_range(20, 30)]
    assert [len(v_rows) for v_rows in v_ranges] == [10, 10, 10]
    assert [v_rows[0]["index"] for v_rows in v_ranges] == [0, 10, 20]
    assert js_decoder.m_v_calls == ["0", "1", "2"]
    assert set(js_reader.decode_counts().values()) == {1}
    # 读取器保留校验列（index + episode_index）：过滤/校验要用，对外裁剪由 loader 在校验后做。
    assert set(v_ranges[0][0]) == {"index", "episode_index", "timestamp"}


def test_streaming_reader_reuses_decoded_segment_across_episodes():
    """§6.2：跨 episode 的同一 row group 复用解码结果，不重复读。"""
    from qc.io.frames import StreamingFrameReader

    js_decoder = _CountingDecoder({"0": (0, 19)})
    js_reader = StreamingFrameReader(_fake_segments([(0, 19)]), js_decoder, v_columns=None)
    assert len(js_reader.read_range(0, 10)) == 10
    assert len(js_reader.read_range(10, 20)) == 10
    assert js_decoder.m_v_calls == ["0"]
    assert js_reader.decode_counts() == {"f0.parquet#0": 1}


def test_streaming_reader_rejects_out_of_order_and_overlapping_requests():
    """§6.2：请求范围乱序或重叠即输入失败，不悄悄重排、不重复读同一段。"""
    from qc.io.frames import StreamingFrameReader

    for v_calls in ([(10, 20), (0, 10)], [(0, 15), (10, 20)]):
        js_reader = StreamingFrameReader(_fake_segments([(0, 29)]), _CountingDecoder(
            {"0": (0, 29)}), v_columns=None)
        js_reader.read_range(*v_calls[0])
        with pytest.raises(QcInputError):
            js_reader.read_range(*v_calls[1])


def test_streaming_reader_rejects_unprovable_segment_layout():
    """§6.2：段表乱序/重叠时无法把区间映射到确定的行，直接失败。"""
    from qc.io.frames import FrameSegment, StreamingFrameReader

    def _seg(n_ordinal, n_first, n_last):
        return FrameSegment(str_source="f.parquet", n_ordinal=n_ordinal,
                            n_first_index=n_first, n_last_index=n_last)

    with pytest.raises(QcInputError):
        StreamingFrameReader([_seg(0, 0, 9), _seg(1, 9, 19)], _CountingDecoder({}))
    with pytest.raises(QcInputError):
        StreamingFrameReader([_seg(0, 10, 19), _seg(1, 0, 9)], _CountingDecoder({}))
    with pytest.raises(QcInputError):
        StreamingFrameReader([_seg(0, 10, 9)], _CountingDecoder({}))


def test_validate_episode_frames_checks_identity_duplicates_and_length():
    """§6.2：index 唯一、episode_index 一致（如有）、长度符合 meta；空 episode 仅 length=0。"""
    from qc.io.frames import validate_episode_frames

    js_meta = {"episode_index": 1, "length": 2, "dataset_from_index": 2,
               "dataset_to_index": 4}
    validate_episode_frames(js_meta, [{"index": 2, "episode_index": 1},
                                      {"index": 3, "episode_index": 1}])
    with pytest.raises(QcInputError):
        validate_episode_frames(js_meta, [{"index": 2, "episode_index": 1},
                                          {"index": 2, "episode_index": 1}])
    with pytest.raises(QcInputError):
        validate_episode_frames(js_meta, [{"index": 2, "episode_index": 0},
                                          {"index": 3, "episode_index": 1}])
    with pytest.raises(QcInputError):
        validate_episode_frames(js_meta, [{"index": 2, "episode_index": 1}])
    with pytest.raises(QcInputError):
        validate_episode_frames(js_meta, [{"episode_index": 1}, {"index": 3}])
    validate_episode_frames({"episode_index": 2, "length": 0, "dataset_from_index": 4,
                             "dataset_to_index": 4}, [])
    with pytest.raises(QcInputError):
        validate_episode_frames({"episode_index": 2, "length": 3, "dataset_from_index": 4,
                                 "dataset_to_index": 4}, [])


def test_frame_and_meta_readers_fail_explicitly_without_dependencies(monkeypatch, tmp_path):
    """§6.2：缺 pyarrow/pandas 明确依赖失败，不退化成全量读或静默跳过。"""
    from qc.io import frames, loader

    (tmp_path / "data").mkdir()
    (tmp_path / "data/x.parquet").write_bytes(b"not a parquet")
    monkeypatch.setitem(sys.modules, "pyarrow", None)
    with pytest.raises(QcInputError) as exc_pyarrow:
        frames.build_parquet_shard_index(tmp_path / "data")
    assert "pyarrow" in str(exc_pyarrow.value), str(exc_pyarrow.value)

    (tmp_path / "meta/episodes").mkdir(parents=True)
    monkeypatch.setitem(sys.modules, "pandas", None)
    with pytest.raises(QcInputError) as exc_pandas:
        loader.read_episode_meta(tmp_path, "")
    assert "pandas" in str(exc_pandas.value), str(exc_pandas.value)


# ---- 下面是需要 pyarrow/pandas 的真实 parquet 夹具（系统 python 下明确 skip）

def _write_frame_dataset(path_input: Path) -> None:
    """2 分片 / 2 row group / 3 episode：ep0+ep1 共用 chunk-000 的一个 row group。"""
    import pyarrow as pa
    import pyarrow.parquet as pq

    v_rows = [{"index": n_index, "episode_index": n_index // 16, "frame_index": n_index % 16,
               "timestamp": (n_index % 16) / 30.0,
               "observation.state": [float(n_index % 16)] * 16}
              for n_index in range(48)]
    js_table = pa.table({str_key: [js_row[str_key] for js_row in v_rows]
                         for str_key in ("index", "episode_index", "frame_index", "timestamp",
                                         "observation.state")})
    (path_input / "ds/data/chunk-000").mkdir(parents=True)
    (path_input / "ds/data/chunk-001").mkdir(parents=True)
    pq.write_table(js_table.slice(0, 32), path_input / "ds/data/chunk-000/file-000.parquet",
                   row_group_size=32)
    pq.write_table(js_table.slice(32, 16), path_input / "ds/data/chunk-001/file-000.parquet",
                   row_group_size=16)
    (path_input / "ds/meta").mkdir(parents=True)
    (path_input / "ds/meta/info.json").write_text(
        json.dumps({"codebase_version": "v3.0", "fps": 30}), encoding="utf-8")
    _write_episode_meta(path_input, [
        {"episode_index": n_ep, "length": 16, "dataset_from_index": n_ep * 16,
         "dataset_to_index": (n_ep + 1) * 16} for n_ep in range(3)])


def _write_episode_meta(path_input: Path, v_meta_rows: list) -> None:
    import pyarrow as pa
    import pyarrow.parquet as pq

    (path_input / "ds/meta/episodes/chunk-000").mkdir(parents=True, exist_ok=True)
    v_keys = sorted({str_key for js_row in v_meta_rows for str_key in js_row})
    pq.write_table(pa.table({str_key: [js_row.get(str_key) for js_row in v_meta_rows]
                             for str_key in v_keys}),
                   path_input / "ds/meta/episodes/chunk-000/file-000.parquet")


def test_multi_shard_frames_filtered_and_each_segment_decoded_once(tmp_path, monkeypatch):
    """§6.2 主判据：多 episode/多分片夹具下过滤正确，且每个段一轮只解码一次。"""
    pytest.importorskip("pandas")
    pytest.importorskip("pyarrow")
    from qc.io import frames, loader

    path_input = tmp_path / "input"
    _write_frame_dataset(path_input)
    map_meta = loader.read_episode_meta(path_input, "ds/")
    js_decoder = _CountingDecoder({})
    js_real = frames.read_parquet_segment

    def _read(js_locator, v_columns=None):
        js_decoder.m_v_calls.append(f"{js_locator['source']}#{js_locator['ordinal']}")
        return js_real(js_locator, v_columns)

    monkeypatch.setattr(frames, "read_parquet_segment", _read)
    v_items = list(loader.iter_episode_frames(
        path_input, "ds/", map_meta, [0, 1, 2],
        v_columns=["index", "episode_index", "timestamp"]))
    assert [n_ep for n_ep, _v_rows in v_items] == [0, 1, 2]
    assert [len(v_rows) for _n_ep, v_rows in v_items] == [16, 16, 16]
    assert [v_rows[0]["index"] for _n_ep, v_rows in v_items] == [0, 16, 32]
    assert all(js_row["episode_index"] == n_ep
               for n_ep, v_rows in v_items for js_row in v_rows)
    # 2 个 row group、3 个 episode：每个段只解码一次（不是 3×2）。
    assert js_decoder.m_v_calls == ["chunk-000/file-000.parquet#0",
                                    "chunk-001/file-000.parquet#0"]


def test_frame_projection_keeps_index_for_filtering(tmp_path):
    """§6.2 判别性判据：v_columns 不含 index 时也必须先过滤再投影（基线返回全量 48 行）。"""
    pytest.importorskip("pandas")
    pytest.importorskip("pyarrow")
    from qc.io import loader

    path_input = tmp_path / "input"
    _write_frame_dataset(path_input)
    map_meta = loader.read_episode_meta(path_input, "ds/")
    v_items = list(loader.iter_episode_frames(path_input, "ds/", map_meta, [1],
                                              v_columns=["timestamp"]))
    assert [len(v_rows) for _n_ep, v_rows in v_items] == [16]
    assert set(v_items[0][1][0]) == {"timestamp"}, v_items[0][1][0]


def test_pipeline_reads_multi_shard_dataset_with_shared_index(tmp_path, monkeypatch):
    """§6.2：整包 QC 一轮共享段表（解码次数 = row group 数），输出仍按 episode 排序。"""
    pytest.importorskip("pandas")
    pytest.importorskip("pyarrow")
    from qc.io import frames
    from qc.pipeline import run_qc_package

    path_input = tmp_path / "input"
    _write_frame_dataset(path_input)
    # 合法 length=0 的空 episode：允许存在（§6.2），但不读任何行。
    _write_episode_meta(path_input, [
        {"episode_index": 0, "length": 16, "dataset_from_index": 0, "dataset_to_index": 16},
        {"episode_index": 1, "length": 16, "dataset_from_index": 16, "dataset_to_index": 32},
        {"episode_index": 2, "length": 16, "dataset_from_index": 32, "dataset_to_index": 48},
        {"episode_index": 3, "length": 0, "dataset_from_index": 48, "dataset_to_index": 48}])
    v_calls = []
    str_real = frames.read_parquet_segment

    def _read(js_locator, v_columns=None):
        v_calls.append(f"{js_locator['source']}#{js_locator['ordinal']}")
        return str_real(js_locator, v_columns)

    monkeypatch.setattr(frames, "read_parquet_segment", _read)
    js_result = run_qc_package(
        path_input, "ds/",
        [{"path": "ds/meta/info.json", "role": "raw", "blob_id": "b" * 32}],
        {"source_package_id": "p" * 32, "source_version": 1}, {})
    assert [js_row["episode_index"] for js_row in js_result["episode_rows"]] == [0, 1, 2, 3]
    assert len(v_calls) == 2, v_calls


def test_pipeline_rejects_bad_or_overlapping_bounds(tmp_path):
    """§6.2：坏边界（半缺/混搭/重叠 episode 区间）必须让任务失败，不产出一半的 QC。"""
    pytest.importorskip("pandas")
    pytest.importorskip("pyarrow")
    from qc.pipeline import QcError, run_qc_package

    path_input = tmp_path / "input"
    _write_frame_dataset(path_input)
    v_entries = [{"path": "ds/meta/info.json", "role": "raw", "blob_id": "b" * 32}]

    _write_episode_meta(path_input, [
        {"episode_index": 0, "length": 16, "dataset_from_index": 0, "data_to_index": 16}])
    with pytest.raises(QcError) as exc_pair:
        run_qc_package(path_input, "ds/", v_entries, {}, {})
    assert "帧边界" in str(exc_pair.value), str(exc_pair.value)

    _write_episode_meta(path_input, [
        {"episode_index": 0, "length": 16, "dataset_from_index": 0, "dataset_to_index": 16},
        {"episode_index": 1, "length": 16, "dataset_from_index": 8, "dataset_to_index": 24}])
    with pytest.raises(QcError) as exc_overlap:
        run_qc_package(path_input, "ds/", v_entries, {}, {})
    assert "乱序或重叠" in str(exc_overlap.value), str(exc_overlap.value)


def test_qc_converter_publishes_nothing_on_bad_frame_bounds(tmp_path):
    """§6.2：上游边界坏掉时任务明确失败且不产出产物（不静默全量、不改上游数据）。"""
    pytest.importorskip("pandas")
    pytest.importorskip("pyarrow")
    from sp_worker.converters import ConverterError, LeRobotEventQcConverter

    path_input = tmp_path / "input"
    _write_frame_dataset(path_input)
    _write_episode_meta(path_input, [
        {"episode_index": 0, "length": 16, "dataset_from_index": 0}])
    (path_input / "ds/conversion").mkdir(parents=True, exist_ok=True)
    (path_input / "ds/conversion/report.json").write_text(
        json.dumps({"provenance": {"hdf5_digest": "h", "lerobot_digest": "l"}}),
        encoding="utf-8")
    path_out = tmp_path / "output"
    with pytest.raises(ConverterError) as exc_info:
        LeRobotEventQcConverter().convert(
            [{"path": "ds/meta/info.json", "role": "raw", "blob_id": "b" * 32},
             {"path": "ds/conversion/report.json", "role": "auxiliary", "blob_id": "r" * 32}],
            path_input, path_out, {"source_package_id": "p" * 32, "source_version": 1})
    assert "帧边界" in str(exc_info.value), str(exc_info.value)
    assert not path_out.exists() or not list(path_out.rglob("*"))


def test_deploy_unit_forbids_private_network():
    """D7 部署边界：主 Worker 单元不得配置 PrivateNetwork=yes（注释里说明原因不算配置）。"""
    path_unit = k_repo_root / "deploy/sp-worker.service"
    v_lines = path_unit.read_text(encoding="utf-8").splitlines()
    v_directives = [str_line.strip() for str_line in v_lines
                    if str_line.strip() and not str_line.strip().startswith("#")]
    assert not any(str_line.lower().startswith("privatenetwork")
                   for str_line in v_directives), v_directives
    str_text = "\n".join(v_lines)
    assert "PrivateNetwork" in str_text and "map-root-user" in str_text, str_text


def test_real_isolation_blocks_network_out_of_child(monkeypatch):
    """现场探针（本机可执行时）：隔离里的子进程只有回环、连不出去。

    环境不支持严格沙箱时**明确 skip 并说明原因**，不算通过——目标主机的服务账号/
    实际 systemd 单元验收（D7 现场项）仍必须单独执行，不能用本机探测代替。
    """
    import subprocess as _subprocess

    from sp_worker import sandbox

    monkeypatch.setattr(sandbox, "_b_isolation_ready", False)
    try:
        sandbox.ensure_isolation_ready()
    except sandbox.WorkerSandboxError as exc:
        pytest.skip(f"本机不支持严格沙箱，隔离现场探针未执行：{exc}")

    str_script = (
        "import socket, sys\n"
        "names = sorted(n for _, n in socket.if_nameindex())\n"
        "try:\n"
        "    socket.create_connection(('1.1.1.1', 80), timeout=2)\n"
        "    print('CONNECTED', names)\n"
        "except OSError as exc:\n"
        "    print('BLOCKED', names, type(exc).__name__)\n"
    )
    proc = _subprocess.run([*sandbox.k_isolation_argv_prefix, sys.executable, "-c", str_script],
                           capture_output=True, text=True, timeout=30,
                           env=sandbox.cleaned_child_env())
    assert proc.returncode == 0, proc.stderr
    assert proc.stdout.startswith("BLOCKED"), proc.stdout
    assert "['lo']" in proc.stdout, proc.stdout



# ============================================ B5-6.9-06 QC 源检索标签（设计 §8.2）

k_qc_tags_project = "p" * 32
k_qc_tags_token = "test-token"


@pytest.fixture()
def qc_tags_client(fake_server, tmp_path):
    from sp_client.client import StorageClient

    with StorageClient(fake_server.endpoint, k_qc_tags_token,
                       str_project=k_qc_tags_project,
                       path_state_dir=str(tmp_path / "state")) as instance:
        yield instance


class _QcTagsConverter:
    """只给 _publish_output 提供 name/version（转换产物由参数直接给出）。"""

    name = "lerobot-event-qc"
    version = "1.0.0"


class _QcTagsTasks:
    """_publish_output 的发布前租约校验只读 get_task；记录 fail 以便断言不误报失败。"""

    def __init__(self, js_task) -> None:
        self.m_js_task = js_task
        self.m_v_fail: list = []

    def get_task(self, str_task_id):
        return self.m_js_task

    def complete(self, *args, **kwargs):
        return {"state": "SUCCEEDED"}

    def fail(self, *args, **kwargs):
        self.m_v_fail.append((args, kwargs))


def _qc_tags_source_package(client, fake_server):
    """发布一个输入包（作为 QC 派生的 source），返回 (package_id, version)。"""
    from sp_client.manifest import build_manifest

    fake_server.state.blobs["b" * 32] = b"raw-session-data"
    pkg = client.create_package()
    ver = client.create_version(pkg.str_package_id, 0)
    res = client.set_manifest(pkg.str_package_id, ver.n_version, build_manifest(
        [{"path": "raw/session.bin", "role": "raw", "blob_id": "b" * 32}]))
    client.publish_version(pkg.str_package_id, ver.n_version, res.str_manifest_digest)
    return pkg.str_package_id, ver.n_version


def _qc_tags_manifest_tags(client, str_package_id, n_version):
    """读回某版本 Manifest 里的 metadata.tags 与版本详情。"""
    ver = client.get_version(str_package_id, n_version)
    js_tags = (((ver.opt_manifest or {}).get("metadata") or {}).get("tags") or {})
    return js_tags, ver


def _qc_tags_publish(client, fake_server, str_task, str_src, n_ver, js_task):
    """按发布前的真实前置条件跑一次 _publish_output，返回 (结果, stub)。"""
    import time as _time

    from sp_worker.runner import WorkerRunner

    runner = WorkerRunner(fake_server.endpoint, k_qc_tags_token, k_qc_tags_project,
                          str_worker_id="w-test")
    runner.m_str_current_task = str_task
    n_now = int(_time.time() * 1000)
    stub = _QcTagsTasks({**js_task, "state": "RUNNING", "worker_id": "w-test",
                         "server_now_ms": n_now, "lease_expires_ms": n_now + 600_000})
    runner.m_tasks = stub
    # 真实 claim 响应会初始化本地确认截止；GET 本身没有新鲜相对剩余字段。
    runner.m_b_lease_known = True
    runner.m_tp_last_ok = _time.monotonic()
    runner.m_n_lease_remaining_seconds = 600.0

    class _Info:
        opt_manifest = {"metadata": {}, "entries": []}

    js_result = runner._publish_output(
        client, _QcTagsConverter(), str_src, n_ver, _Info(),
        [{"path": "raw/qc.jsonl", "role": "raw", "blob_id": "e" * 32}], {})
    return js_result, stub


def test_publish_writes_qc_source_search_tags(fake_server, qc_tags_client):
    """B5-6.9-06：派发包必须写 source_package/source_version 检索标签（设计 §8.2）。

    基线只写 converted_by/source_task：Web 的严格三标签查询由服务端按
    tags.source_package/tags.source_version（AND 语义）过滤，缺这两个标签时恒无命中，
    生产上只会退化成"仅 converted_by 查询 + 逐候选 getVersion"的扫描，服务端过滤从未
    发挥作用。标签值必须与版本 opt_source 同源，否则严格查询与权威核验指向不同的源。
    """
    str_src, n_ver = _qc_tags_source_package(qc_tags_client, fake_server)
    str_task = fake_server.state.add_task("lerobot-event-qc", str_src, n_ver)
    fake_server.state.blobs["e" * 32] = b"qc-output"

    js_result, stub = _qc_tags_publish(qc_tags_client, fake_server, str_task, str_src, n_ver,
                                       fake_server.state.get_task(str_task))

    js_tags, ver = _qc_tags_manifest_tags(
        qc_tags_client, js_result["package_id"], js_result["version"])
    assert js_tags.get("converted_by") == "lerobot-event-qc@1.0.0", js_tags
    assert js_tags.get("source_task") == str_task, js_tags
    assert js_tags.get("source_package") == str_src, js_tags
    assert js_tags.get("source_version") == str(n_ver), js_tags
    assert ver.opt_source == {"package_id": str_src, "version": n_ver}, ver.opt_source
    assert stub.m_v_fail == [], stub.m_v_fail


def test_republish_reuses_pretag_output_and_keeps_its_tags(fake_server, qc_tags_client):
    """B5-6.9-06：重跑复用旧输出时不得改写它的标签，也不得因新标签而找不到它。

    升级前发布的输出只有 converted_by/source_task。复用检索条件必须继续只用这两个
    标签——把新标签并进检索条件会让这类已有输出再也匹配不到，重跑改为再造一个包
    （旧包与新包同时存在，Web 会看到两个 QC 结果）。复用分支必须在任何写操作之前返回，
    因此旧包标签原样保留，不出现"补写新标签"的半更新状态。
    """
    from sp_client.manifest import build_manifest

    str_src, n_ver = _qc_tags_source_package(qc_tags_client, fake_server)
    str_task = fake_server.state.add_task("lerobot-event-qc", str_src, n_ver)
    fake_server.state.blobs["e" * 32] = b"qc-output"

    # 预置一个"升级前"样式的已发布输出：无 source_package/source_version 标签。
    pkg = qc_tags_client.create_package()
    ver = qc_tags_client.create_version(
        pkg.str_package_id, 0, opt_source={"package_id": str_src, "version": n_ver})
    res = qc_tags_client.set_manifest(pkg.str_package_id, ver.n_version, build_manifest(
        [{"path": "raw/qc.jsonl", "role": "raw", "blob_id": "e" * 32}],
        opt_tags={"converted_by": "lerobot-event-qc@1.0.0", "source_task": str_task}))
    qc_tags_client.publish_version(pkg.str_package_id, ver.n_version, res.str_manifest_digest)

    n_before = len(fake_server.state.packages)
    js_result, _stub = _qc_tags_publish(qc_tags_client, fake_server, str_task, str_src, n_ver,
                                        fake_server.state.get_task(str_task))

    assert js_result["package_id"] == pkg.str_package_id, js_result
    assert js_result["version"] == ver.n_version, js_result
    assert len(fake_server.state.packages) == n_before, "复用分支不得新建包"
    js_tags, _ver_after = _qc_tags_manifest_tags(
        qc_tags_client, pkg.str_package_id, ver.n_version)
    assert js_tags == {"converted_by": "lerobot-event-qc@1.0.0", "source_task": str_task}, js_tags