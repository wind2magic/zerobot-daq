"""MM-C01..C04 相机检查（实施计划 §6.2）。

- 消费两阶段输入计划：每路相机按冻结配置的 `layout.cameras[].feature` 找到目标集的
  视频条目与解码窗口，只解码该窗口覆盖的帧。
- 时间以 `CAP_PROP_POS_MSEC` 的真实 PTS 为准；仅当该值失效或相对上一有效 PTS
  非递增、且帧序号/FPS 能给出严格递增的合成 PTS 时做有界回退（OpenCV 4.6 对
  mp4v/avi 末尾若干帧会把 PTS 退回 0），不按标称 FPS 整体重建；同一文件被多路
  相机引用时只解码一次，按各自窗口分别过滤。
- 只产出问题、逐流覆盖与统计：不判定相机掉线、遮挡或整集无效，也不做训练阻断。
  极暗/极亮与重复画面只触发复核，可在人工确认后作为可接受限制。
- 本模块不做模糊判断：契约还没有“已确认参考”字段，MM-C04 只记
  `blur_reference_not_confirmed`，不拿启发式阈值报模糊。

约束：
- 视频路径必须解析在输入目录内，越界抛 `ValueError`（由上层转 QC_FAILED）。
- 单路解码帧数超过 `SP_QC_MAX_CAMERA_FRAMES`（默认 200000）抛 `ValueError`，不抽样。
- 缺口与连续段都按实测 PTS 计算：阈值优先取配置 `time.streams.<reference_stream>
  .expected_rate_hz` 换算的预期间隔（`max(3 × 预期, 100ms)`）；配置未给出时回退实测
  中位间隔，并在覆盖原因与 stats 里注明依据。
- 连续段时长补一个帧间隔（`末帧 - 首帧 + 一帧间隔`）：一帧代表 `[pts, 下一帧)` 的
  显示时间，否则 N 帧连续会被少算一帧、恰好在 0.5s 边界漏报。
"""

from __future__ import annotations

import math
import os
from pathlib import Path
from typing import Any, Dict, List, Optional, Sequence, Tuple

import numpy as np

from .. import config_contract
from ..event_qc.issue import (P2, QcIssue, k_category_camera,
                              k_training_impact_none)
from ..report import mm_report

k_rule_decode = "MM-C01"
k_rule_duplicate = "MM-C02"
k_rule_exposure = "MM-C03"
k_rule_blur = "MM-C04"

k_stream_prefix = "cameras/"
k_plan_kind_video = "video"

# 单路解码帧数上限：超过即任务失败，不抽样。
k_env_max_camera_frames = "SP_QC_MAX_CAMERA_FRAMES"
k_default_max_camera_frames = 200000

# 从前置关键帧开始解码的回看量：seek 到目标段起点前 1 秒，保证关键帧落在其之前。
k_seek_back_us = 1_000_000
# 连续重复/极暗/极亮的判定窗口下限。
k_min_run_span_us = 500_000
# 缺口阈值下限与相对中位间隔的倍数（与时间轴 MM-T02 同口径）。
k_gap_ratio = 3.0
k_gap_floor_us = 100_000
# 缺口阈值来源：配置预期频率优先，其次实测中位间隔；都没有时无法评估缺口。
k_gap_source_config = "config_expected_rate"
k_gap_source_median = "measured_median"
k_gap_source_labels = {
    k_gap_source_config: "配置预期频率",
    k_gap_source_median: "实测中位间隔",
}
# 目标段“提前结束”的容差：最后一帧 PTS 早于段止点超过该值才算。
k_end_tolerance_us = 100_000
# 极暗/极亮的灰度阈值与像素占比。
k_dark_threshold = 5
k_bright_threshold = 250
k_extreme_ratio = 0.90

# 覆盖项/统计里表示“未检查”的原因。
k_reason_video_plan_missing = "video_plan_missing"
k_reason_video_file_missing = "video_file_missing"
k_reason_video_range_invalid = "video_range_invalid"
k_reason_config_missing = "config_body_missing"
k_reason_camera_feature_missing = "camera_feature_missing"
k_reason_decoder_unavailable = "video_decoder_unavailable"
k_reason_open_failed = "video_open_failed"
k_reason_no_frames = "video_no_frames"
k_reason_ends_early = "video_ends_early"
k_reason_frame_size_changed = "video_frame_size_changed"
k_reason_bad_pts = "video_bad_pts"
k_reason_derived_artifact = "derived_artifact"
k_reason_blur_reference = "blur_reference_not_confirmed"


def max_camera_frames(env: Optional[Dict[str, str]] = None) -> int:
    """读取单路解码帧数上限。

    Args:
        env: 环境变量映射；None 读 `os.environ`。单测可传字典注入。

    Returns:
        正整数上限。

    Raises:
        ValueError: 取值不是正整数。

    Note:
        非法值直接失败而不是回落默认值：静默换一个预算会让同一任务在不同主机上
        行为不同，也会让“超限不抽样”的约束失效。
    """
    map_env = dict(os.environ) if env is None else dict(env)
    str_raw = str(map_env.get(k_env_max_camera_frames) or "").strip()
    if not str_raw:
        return int(k_default_max_camera_frames)
    try:
        n_value = int(str_raw)
    except (TypeError, ValueError) as exc:
        raise ValueError(
            f"{k_env_max_camera_frames} 必须是正整数：{str_raw!r}") from exc
    if n_value <= 0:
        raise ValueError(f"{k_env_max_camera_frames} 必须大于 0：{n_value}")
    return n_value


def _import_cv2() -> Optional[Any]:
    """导入 OpenCV；不可用时返回 None。

    Note:
        解码器缺失按 insufficient 处理，不把“本机没装 opencv”伪装成检查通过，也不让
        整个 QC 任务因为可选依赖缺失直接崩溃。
    """
    try:
        import cv2  # noqa: F401
    except Exception:  # noqa: BLE001 - 缺库/缺系统依赖都按解码器不可用处理
        return None
    return cv2


def _layout_cameras(js_config: Any) -> List[Dict[str, Any]]:
    """取冻结配置里的相机布局；缺失或旧契约返回空列表。"""
    js_layout = config_contract.layout_of(js_config)
    v_cameras = js_layout.get("cameras")
    if not isinstance(v_cameras, list):
        return []
    v_out: List[Dict[str, Any]] = []
    for js_camera in v_cameras:
        if not isinstance(js_camera, dict):
            continue
        str_role = str(js_camera.get("role") or "").strip()
        str_feature = str(js_camera.get("feature") or "").strip()
        v_out.append({"role": str_role or str_feature, "feature": str_feature,
                      "required": bool(js_camera.get("required", False))})
    return v_out


def _plan_video_items(js_input_plan: Any) -> List[Dict[str, Any]]:
    """取计划里的视频条目；计划缺失或形状不符时返回空列表。"""
    if not isinstance(js_input_plan, dict):
        return []
    v_items = js_input_plan.get("items")
    if not isinstance(v_items, list):
        return []
    return [js_item for js_item in v_items
            if isinstance(js_item, dict)
            and js_item.get("kind") == k_plan_kind_video]


def _plan_insufficient(js_input_plan: Any) -> List[Dict[str, Any]]:
    """取计划里的 insufficient 记录；计划缺失或形状不符时返回空列表。"""
    if not isinstance(js_input_plan, dict):
        return []
    v_items = js_input_plan.get("insufficient")
    if not isinstance(v_items, list):
        return []
    return [js_item for js_item in v_items if isinstance(js_item, dict)]


def _insufficient_reason(v_insufficient: Sequence[Dict[str, Any]],
                         v_streams: Sequence[str]) -> str:
    """按流名查规划给出的不足原因；查不到返回空串。"""
    set_streams = {str_stream for str_stream in v_streams if str_stream}
    for js_item in v_insufficient:
        if str(js_item.get("stream") or "") in set_streams:
            return str(js_item.get("code") or "plan_insufficient")
    return ""


def _derived_reason(str_text: str) -> str:
    """给读取中断/提前结束/尺寸变化的原因加上派生产物标记。"""
    return (f"{str_text}（{k_reason_derived_artifact}："
            f"派生产物损坏，需重新生成后复核）")


def _camera_issue(str_rule: str, str_reason: str,
                  opt_window_us: Optional[Sequence[int]] = None,
                  opt_acceptable_limitation: Optional[bool] = None,
                  js_state: Optional[Any] = None,
                  opt_measure: Optional[Dict[str, Any]] = None,
                  opt_threshold: Optional[Dict[str, Any]] = None) -> QcIssue:
    """构造一条相机问题：P2、必须人工处理、不判硬拒绝。

    Args:
        str_rule: 规则码，`MM-C01`..`MM-C03`。
        str_reason: 可读原因，含位置/占比等定位信息。
        opt_window_us: 影响窗口 `[起, 止]`（微秒）。
        opt_acceptable_limitation: 显式的可接受限制标记；None 表示不标注。
            重复/极暗极亮为 True；派生产物损坏为 False（必须修复，不能接受限制）。
        js_state: 产生该问题的相机状态；提供时填 `stream`/`camera` 与派生归因。
        opt_measure: 测量值 `{value, unit}`；无测量时省略。
        opt_threshold: 阈值 `{value, unit}`；无阈值时省略。

    Returns:
        `QcIssue`；可接受限制的规则同时把训练影响标为 none。

    Note:
        解码异常只触发复核：§6.2 明确不得据此判定相机掉线、遮挡或整集无效，
        因此这里不设 `hard_reject`。相机问题读的是解码后的派生产物，归因固定为
        derived；原始文件打不开属于执行失败，不在这里构造问题。
    """
    v_window: Optional[List[int]] = None
    if opt_window_us is not None:
        v_window = [int(opt_window_us[0]), int(opt_window_us[1])]
    return QcIssue(
        str_rule, P2, str_reason, window_us=v_window,
        category=k_category_camera, hard_reject=False,
        acceptable_limitation=opt_acceptable_limitation,
        # 可接受限制（重复画面/亮暗）属于可批量处置的提示；派生损坏仍逐条处理。
        must_handle=(not bool(opt_acceptable_limitation)),
        training_impact=(k_training_impact_none
                         if opt_acceptable_limitation else None),
        stream=(js_state.str_stream if js_state is not None else None),
        camera=(str(js_state.camera.get("role") or "")
                if js_state is not None else None),
        measure=opt_measure, threshold=opt_threshold,
        attribution=("derived" if js_state is not None else None))


def _expected_interval_us(js_config: Any) -> Optional[float]:
    """从冻结配置取参考流的预期帧间隔（微秒）；未配置或非法时返回 None。

    Note:
        只认 `time.streams.<reference_stream>.expected_rate_hz`，不回落标称 FPS 或
        旧 profile；取不到时由调用方回退实测中位间隔并在原因里注明。
    """
    js_time = config_contract.time_of(js_config)
    js_alignment = js_time.get("alignment")
    if not isinstance(js_alignment, dict):
        return None
    str_reference = str(js_alignment.get("reference_stream") or "")
    js_streams = js_time.get("streams")
    if not str_reference or not isinstance(js_streams, dict):
        return None
    js_stream = js_streams.get(str_reference)
    if not isinstance(js_stream, dict):
        return None
    try:
        f_rate = float(js_stream.get("expected_rate_hz"))
    except (TypeError, ValueError):
        return None
    if not math.isfinite(f_rate) or f_rate <= 0:
        return None
    return 1_000_000.0 / f_rate


def _run_interval_us(js_state: "_CameraState", n_end: int) -> float:
    """取区段末帧的显示间隔：优先下一帧间距，其次实测中位间隔。"""
    v_pts = js_state.v_pts
    if n_end + 1 < len(v_pts) and int(v_pts[n_end + 1]) > int(v_pts[n_end]):
        return float(v_pts[n_end + 1] - v_pts[n_end])
    if js_state.opt_median_interval_us is not None \
            and js_state.opt_median_interval_us > 0:
        return float(js_state.opt_median_interval_us)
    return 0.0


def _run_duration_us(js_state: "_CameraState", n_start: int, n_end: int) -> float:
    """区段显示时长（微秒）：首末 PTS 差 + 一个帧间隔。

    Note:
        一帧代表 `[pts, 下一帧)` 的显示时间；只算首末差会少算最后一帧，恰好在
        0.5 秒边界的连续段会被漏报（15/16 帧 @30fps）。
    """
    return (float(js_state.v_pts[n_end]) - float(js_state.v_pts[n_start])
            + _run_interval_us(js_state, n_end))


def _gap_basis_text(js_state: "_CameraState") -> str:
    """缺口阈值的依据文本：阈值微秒 + 来源；未评估时返回空串。"""
    if js_state.opt_gap_threshold_us is None:
        return ""
    str_label = k_gap_source_labels.get(js_state.str_gap_threshold_source, "")
    return (f"gap_threshold={js_state.opt_gap_threshold_us:.0f}µs"
            + (f"（{str_label}）" if str_label else ""))


def _coverage(str_stream: str, str_rule: str, str_execution: str, str_result: str,
              opt_start_us: Optional[int], opt_end_us: Optional[int],
              opt_gaps_us: Optional[List[List[int]]], opt_sample_count: Optional[int],
              str_reason: str) -> Dict[str, Any]:
    """按报告模型构造一条相机覆盖项。"""
    return mm_report.make_coverage_item(
        str_stream, str_rule, str_execution, str_result, opt_start_us, opt_end_us,
        opt_gaps_us, opt_sample_count, str_reason)


def _insufficient_coverage(str_stream: str, str_rule: str,
                           str_reason: str) -> Dict[str, Any]:
    """构造一条“该路相机未检查”的覆盖项：执行不足、结果未知。"""
    return _coverage(str_stream, str_rule, mm_report.k_execution_insufficient,
                     mm_report.k_result_unknown, None, None, None, None, str_reason)


def _blur_coverage(str_stream: str) -> Dict[str, Any]:
    """模糊检查在当前契约下不可配置参考值：记“不适用”，不冒充证据不足。"""
    return _coverage(str_stream, k_rule_blur, mm_report.k_execution_not_applicable,
                     mm_report.k_result_unknown, None, None, None, None,
                     k_reason_blur_reference)


def _runs(v_flags: Sequence[bool], v_pts: Sequence[int],
          opt_gap_threshold_us: Optional[float],
          n_index_shift: int = 0) -> List[Tuple[int, int]]:
    """找出连续为真的区段，并在缺口或时间倒退处断开。

    Args:
        v_flags: 逐帧条件；`True` 表示该帧满足条件。
        v_pts: 与 `v_flags` 等长的逐帧 PTS（微秒）。
        opt_gap_threshold_us: 相邻帧间隔超过该值即断开；None 表示不按缺口断开。
        n_index_shift: 只作用于区段起点；重复画面用 -1（标志 i 表示帧 `i-1` 与
            `i` 相同，区段起点回退一帧，止点仍是最后一帧的标志下标本身）。

    Returns:
        `[(起下标, 止下标)]`，已应用起点偏移，按出现顺序排列。

    Note:
        时间不递增同样断开：同一段的窗口必须单调，否则 `window_us` 会倒置。
        重复画面调用方需先把“跨缺口仍相同”的帧标记为 False，保证区段连续。
    """
    v_out: List[Tuple[int, int]] = []
    n_start: Optional[int] = None
    for n_index, b_flag in enumerate(v_flags):
        if not b_flag:
            if n_start is not None:
                v_out.append((n_start, n_index - 1))
                n_start = None
            continue
        if n_start is None:
            n_start = n_index
            continue
        n_prev = int(v_pts[n_index - 1])
        n_cur = int(v_pts[n_index])
        if n_cur <= n_prev:
            v_out.append((n_start, n_index - 1))
            n_start = n_index
            continue
        if opt_gap_threshold_us is not None \
                and float(n_cur - n_prev) > float(opt_gap_threshold_us):
            v_out.append((n_start, n_index - 1))
            n_start = n_index
    if n_start is not None:
        v_out.append((n_start, len(v_flags) - 1))
    return [(n_start + n_index_shift, n_end) for n_start, n_end in v_out]


def _gray_ratios(frame: np.ndarray) -> Tuple[float, float]:
    """计算该帧的极暗与极亮像素占比。

    Args:
        frame: BGR 图像。

    Returns:
        `(暗占比, 亮占比)`：`Y = round(0.299R + 0.587G + 0.114B)`；
        暗为 `Y<5`，亮为 `Y>250`。

    Note:
        一次换算同时算两个占比：同一帧的重复计算会让相机检查的解码成本翻倍。
    """
    arr = frame.astype(np.float32)
    arr_y = np.rint(0.299 * arr[:, :, 2] + 0.587 * arr[:, :, 1]
                    + 0.114 * arr[:, :, 0])
    f_total = float(arr_y.size)
    return (float(np.count_nonzero(arr_y < k_dark_threshold)) / f_total,
            float(np.count_nonzero(arr_y > k_bright_threshold)) / f_total)


class _CameraState:
    """单路相机一次解码的累计状态与逐帧摘要。

    只保留逐帧摘要（PTS、重复标志、灰度占比），不缓存帧数组：单路最多 20 万帧，
    缓存原图会超出 Worker 内存。
    """

    def __init__(self, js_camera: Dict[str, Any], n_start_us: int, n_end_us: int,
                 path_video: Path, str_rel_path: str,
                 opt_expected_interval_us: Optional[float] = None) -> None:
        """初始化窗口、路径与累计容器。

        Args:
            js_camera: 相机布局 `{role, feature, required}`。
            n_start_us: 目标段起点（微秒）。
            n_end_us: 目标段止点（微秒）。
            path_video: 视频绝对路径。
            str_rel_path: 计划里的相对路径。
            opt_expected_interval_us: 配置预期帧间隔（微秒）；None 时缺口阈值
                回退实测中位间隔。
        """
        self.camera = js_camera
        self.str_stream = f"{k_stream_prefix}{js_camera['role']}"
        self.n_start_us = int(n_start_us)
        self.n_end_us = int(n_end_us)
        self.path_video = path_video
        self.str_rel_path = str_rel_path
        self.opt_expected_interval_us = opt_expected_interval_us
        self.str_gap_threshold_source = ""
        self.n_read_frames = 0
        self.n_retained_frames = 0
        self.n_bad_pts_frames = 0
        self.opt_size: Optional[Tuple[int, int]] = None
        self.n_size_changes = 0
        self.n_last_pts: Optional[int] = None
        self.v_pts: List[int] = []
        self.v_duplicate: List[bool] = []
        self.v_dark_ratio: List[float] = []
        self.v_bright_ratio: List[float] = []
        self.prev_frame: Optional[np.ndarray] = None
        self.v_issues: List[QcIssue] = []
        self.v_gaps: List[List[int]] = []
        self.opt_gap_threshold_us: Optional[float] = None
        self.opt_median_interval_us: Optional[float] = None
        self.n_duplicate_runs = 0
        self.n_dark_runs = 0
        self.n_bright_runs = 0

    def add_frame(self, n_pts_us: int, frame: np.ndarray) -> None:
        """把一帧纳入该相机的窗口统计；调用方已确认 PTS 落在窗口内。

        Args:
            n_pts_us: 该帧真实 PTS（微秒）。
            frame: BGR 图像（只读；仅保留上一帧引用用于逐字节比较）。
        """
        self.n_retained_frames += 1
        n_height, n_width = int(frame.shape[0]), int(frame.shape[1])
        if self.opt_size is None:
            self.opt_size = (n_width, n_height)
        elif self.opt_size != (n_width, n_height):
            self.n_size_changes += 1
            if self.n_size_changes == 1:
                self.v_issues.append(_camera_issue(
                    k_rule_decode,
                    _derived_reason(
                        f"帧尺寸发生 {self.opt_size[0]}x{self.opt_size[1]} → "
                        f"{n_width}x{n_height} 的变化（{k_reason_frame_size_changed}）"),
                    [n_pts_us, n_pts_us], opt_acceptable_limitation=False,
                    js_state=self,
                    opt_measure={"value": (f"{self.opt_size[0]}x{self.opt_size[1]}"
                                           f"→{n_width}x{n_height}"),
                                 "unit": "px"}))
        self.v_duplicate.append(
            self.prev_frame is not None and np.array_equal(self.prev_frame, frame))
        self.v_pts.append(int(n_pts_us))
        f_dark_ratio, f_bright_ratio = _gray_ratios(frame)
        self.v_dark_ratio.append(f_dark_ratio)
        self.v_bright_ratio.append(f_bright_ratio)
        self.prev_frame = frame


def _analyze_state(js_state: _CameraState) -> None:
    """按实测 PTS 计算缺口、重复与极暗/极亮区段，并生成问题。

    Args:
        js_state: 已完成解码的单路相机状态。

    Note:
        - 缺口阈值优先用配置预期间隔（`max(3 × 预期, 100ms)`），未配置时回退实测
          中位间隔；连续区段在缺口或 PTS 倒退处中断。
        - 重复画面要求连续帧逐字节相同，显示时长（首末跨度 + 一帧间隔）≥ 0.5 秒；
          跨缺口的相同帧不算连续。
        - 极暗/极亮分别统计，窗口取首末帧，显示时长同样补一帧且必须 ≥ 0.5 秒。
    """
    v_pts = js_state.v_pts
    v_diffs = [v_pts[n_index] - v_pts[n_index - 1]
               for n_index in range(1, len(v_pts))]
    if v_diffs:
        js_state.opt_median_interval_us = float(np.median(v_diffs))
    # 阈值来源优先级：配置预期频率 > 实测中位间隔 > 无法评估。
    if js_state.opt_expected_interval_us is not None \
            and js_state.opt_expected_interval_us > 0:
        js_state.opt_gap_threshold_us = max(
            k_gap_ratio * js_state.opt_expected_interval_us,
            float(k_gap_floor_us))
        js_state.str_gap_threshold_source = k_gap_source_config
    elif js_state.opt_median_interval_us is not None \
            and js_state.opt_median_interval_us > 0:
        js_state.opt_gap_threshold_us = max(
            k_gap_ratio * js_state.opt_median_interval_us, float(k_gap_floor_us))
        js_state.str_gap_threshold_source = k_gap_source_median
    else:
        js_state.str_gap_threshold_source = ""
    opt_gap_threshold = js_state.opt_gap_threshold_us
    if opt_gap_threshold is not None:
        js_state.v_gaps = [[v_pts[n_index - 1], v_pts[n_index]]
                           for n_index in range(1, len(v_pts))
                           if float(v_pts[n_index] - v_pts[n_index - 1])
                           > opt_gap_threshold]

    if js_state.n_bad_pts_frames > 0:
        js_state.v_issues.append(_camera_issue(
            k_rule_decode,
            _derived_reason(
                f"存在 {js_state.n_bad_pts_frames} 帧无法读取有效 PTS"
                f"（{k_reason_bad_pts}）"), opt_acceptable_limitation=False,
            js_state=js_state,
            opt_measure={"value": js_state.n_bad_pts_frames, "unit": "count"}))

    # MM-C02：先把跨缺口/时间倒退的“相同”帧排除，保证区段连续。
    v_duplicate_effective = [False]
    for n_index in range(1, len(v_pts)):
        b_continuous = v_pts[n_index] > v_pts[n_index - 1]
        if opt_gap_threshold is not None:
            b_continuous = b_continuous and (
                float(v_pts[n_index] - v_pts[n_index - 1]) <= opt_gap_threshold)
        v_duplicate_effective.append(
            bool(js_state.v_duplicate[n_index]) and b_continuous)
    for n_start, n_end in _runs(v_duplicate_effective, v_pts, None,
                                n_index_shift=-1):
        f_duration = _run_duration_us(js_state, n_start, n_end)
        if f_duration < k_min_run_span_us:
            continue
        js_state.n_duplicate_runs += 1
        js_state.v_issues.append(_camera_issue(
            k_rule_duplicate,
            f"连续 {f_duration / 1000.0:.0f}ms 画面完全重复"
            f"（{n_end - n_start + 1} 帧，{v_pts[n_start]}µs→{v_pts[n_end]}µs）",
            [v_pts[n_start], v_pts[n_end]], opt_acceptable_limitation=True,
            js_state=js_state,
            opt_measure={"value": round(f_duration, 3), "unit": "us"},
            opt_threshold={"value": k_min_run_span_us, "unit": "us"}))

    # MM-C03：极暗/极亮分别统计，方向与占比写进原因。
    for b_dark, v_ratios, str_label, str_threshold in (
            (True, js_state.v_dark_ratio, "极暗", f"Y<{k_dark_threshold}"),
            (False, js_state.v_bright_ratio, "极亮", f"Y>{k_bright_threshold}")):
        v_flags = [f_ratio > k_extreme_ratio for f_ratio in v_ratios]
        for n_start, n_end in _runs(v_flags, v_pts, opt_gap_threshold):
            f_duration = _run_duration_us(js_state, n_start, n_end)
            if f_duration < k_min_run_span_us:
                continue
            v_run_ratios = v_ratios[n_start:n_end + 1]
            f_mean_ratio = float(np.mean(v_run_ratios)) if v_run_ratios else 0.0
            if b_dark:
                js_state.n_dark_runs += 1
            else:
                js_state.n_bright_runs += 1
            js_state.v_issues.append(_camera_issue(
                k_rule_exposure,
                f"连续 {f_duration / 1000.0:.0f}ms {str_label}：平均 "
                f"{f_mean_ratio * 100:.0f}% 像素 {str_threshold}"
                f"（{v_pts[n_start]}µs→{v_pts[n_end]}µs）",
                [v_pts[n_start], v_pts[n_end]], opt_acceptable_limitation=True,
                js_state=js_state,
                opt_measure={"value": round(f_mean_ratio * 100.0, 4), "unit": "%"},
                opt_threshold={"value": k_extreme_ratio * 100.0, "unit": "%"}))

    # 提前结束：最后一帧 PTS 明显早于窗口止点。无帧的情况单独记 finding。
    if js_state.n_retained_frames == 0:
        js_state.v_issues.append(_camera_issue(
            k_rule_decode,
            _derived_reason(
                f"目标段 [{js_state.n_start_us}, {js_state.n_end_us}] "
                f"内没有可解码帧（{k_reason_no_frames}）"),
            [js_state.n_start_us, js_state.n_end_us],
            opt_acceptable_limitation=False, js_state=js_state,
            opt_measure={"value": 0, "unit": "count"}))
    elif js_state.n_last_pts is not None \
            and js_state.n_last_pts < js_state.n_end_us - k_end_tolerance_us:
        js_state.v_issues.append(_camera_issue(
            k_rule_decode,
            _derived_reason(
                f"视频在目标段结束前失效：最后一帧 {js_state.n_last_pts}µs，"
                f"目标止点 {js_state.n_end_us}µs（{k_reason_ends_early}）"),
            [js_state.n_last_pts, js_state.n_end_us],
            opt_acceptable_limitation=False, js_state=js_state,
            opt_measure={"value": js_state.n_end_us - js_state.n_last_pts,
                         "unit": "us"},
            opt_threshold={"value": k_end_tolerance_us, "unit": "us"}))


def _fallback_pts_us(js_cv2: Any, cap: Any, f_fps: float,
                     opt_prev_pts: Optional[int]) -> Optional[int]:
    """按帧序号与 FPS 合成 PTS；无法给出严格递增的值时返回 None。

    Note:
        OpenCV 4.6 对部分 mp4v/avi 会在文件末尾若干帧把 `CAP_PROP_POS_MSEC`
        退回 0。这里只做兜底：合成值基于帧序号（seek 后为绝对序号），且必须严格
        大于上一有效 PTS，否则返回 None 交由调用方保留原 PTS/坏 PTS 行为，避免
        篡改正常 PTS 或帧序号错位时产生倒序时间轴。
    """
    if not math.isfinite(f_fps) or f_fps <= 0:
        return None
    n_prop = getattr(js_cv2, "CAP_PROP_POS_FRAMES", None)
    if n_prop is None:
        return None
    try:
        f_frame_seq = float(cap.get(n_prop))
    except (AttributeError, TypeError, ValueError):
        return None
    # 读完一帧后 POS_FRAMES 是 1 基计数，帧序号从 0 起算。
    if not math.isfinite(f_frame_seq) or f_frame_seq < 1.0:
        return None
    n_pts = int(round((f_frame_seq - 1.0) * 1_000_000.0 / f_fps))
    if opt_prev_pts is not None and n_pts <= opt_prev_pts:
        return None
    return n_pts


def _decode_group(js_cv2: Any, path_video: Path,
                  v_states: List[_CameraState], n_max_frames: int) -> None:
    """一个文件只解码一次，供所有引用它的相机按各自窗口过滤。

    Args:
        js_cv2: 已导入的 cv2 模块。
        path_video: 视频绝对路径。
        v_states: 共用该文件的相机状态。
        n_max_frames: 单路保留帧数上限。

    Raises:
        ValueError: 任一路保留帧数超过上限。

    Note:
        解码从 `min(窗口起点) - 1 秒` 开始；每帧按相机窗口分别保留。读到超过所有
        窗口止点即停止，不为“看完整段”继续解码文件尾部。
    """
    cap = js_cv2.VideoCapture(str(path_video))
    if not cap.isOpened():
        cap.release()
        # 文件存在但无法建立解码：属于执行能力/输入损坏，按任务失败处理，不记相机
        # finding，也不产生训练阻断。
        raise ValueError(f"{k_reason_open_failed}: {path_video.name}")
    n_union_start = min(js_state.n_start_us for js_state in v_states)
    n_union_end = max(js_state.n_end_us for js_state in v_states)
    f_seek_ms = max(0.0, (n_union_start - k_seek_back_us) / 1000.0)
    try:
        f_fps = float(cap.get(js_cv2.CAP_PROP_FPS))
    except (AttributeError, TypeError, ValueError):
        f_fps = 0.0
    if not math.isfinite(f_fps) or f_fps <= 0:
        f_fps = 0.0
    # 上一有效 PTS 按文件累计（多路共享同一次解码），仅用于判定是否回退。
    opt_prev_pts: Optional[int] = None
    try:
        cap.set(js_cv2.CAP_PROP_POS_MSEC, f_seek_ms)
        while True:
            b_ok, arr_frame = cap.read()
            if not b_ok:
                break
            f_msec = float(cap.get(js_cv2.CAP_PROP_POS_MSEC))
            opt_pts = (int(round(f_msec * 1000.0))
                       if math.isfinite(f_msec) and f_msec >= 0 else None)
            # PTS 失效或相对上一有效 PTS 非递增时才尝试合成；合成值必须严格递增。
            if opt_prev_pts is not None and (
                    opt_pts is None or opt_pts <= opt_prev_pts):
                opt_synth = _fallback_pts_us(js_cv2, cap, f_fps, opt_prev_pts)
                if opt_synth is not None:
                    opt_pts = opt_synth
            if opt_pts is not None and (opt_prev_pts is None
                                        or opt_pts > opt_prev_pts):
                opt_prev_pts = opt_pts
            for js_state in v_states:
                js_state.n_read_frames += 1
                if opt_pts is None:
                    js_state.n_bad_pts_frames += 1
                    continue
                js_state.n_last_pts = opt_pts
                if opt_pts < js_state.n_start_us or opt_pts > js_state.n_end_us:
                    continue
                # 预算按“单路保留帧数”计：共享文件也只算各自窗口内的帧。
                if js_state.n_retained_frames >= n_max_frames:
                    raise ValueError(
                        f"相机 {js_state.str_stream} 目标段解码帧数超过 "
                        f"{k_env_max_camera_frames}={n_max_frames}，禁止抽样")
                js_state.add_frame(opt_pts, arr_frame)
            if opt_pts is not None and opt_pts > n_union_end:
                break
    finally:
        cap.release()


def _resolve_camera(js_camera: Dict[str, Any], v_video_items: List[Dict[str, Any]],
                    v_insufficient: List[Dict[str, Any]], path_root: Path
                    ) -> Dict[str, Any]:
    """把一路相机解析成待解码任务或不足原因。

    Args:
        js_camera: `{role, feature, required}`。
        v_video_items: 计划里的视频条目。
        v_insufficient: 计划的不足记录。
        path_root: 已 resolve 的输入根目录。

    Returns:
        `{"ok": True, "path", "rel_path", "range_us"}` 或
        `{"ok": False, "reason"}`。

    Raises:
        ValueError: 计划条目缺 path，或解析后的视频路径不在输入目录内。

    Note:
        计划缺失、条目缺失、文件缺失与规划给出的不足原因都记 insufficient；
        路径越界不是数据不足，按输入计划非法失败。
    """
    str_role = str(js_camera.get("role") or "")
    str_feature = str(js_camera.get("feature") or "")
    str_stream = f"{k_stream_prefix}{str_role}"
    if not str_feature:
        return {"ok": False, "reason": k_reason_camera_feature_missing}
    js_item: Optional[Dict[str, Any]] = None
    for js_candidate in v_video_items:
        if str(js_candidate.get("feature") or "") == str_feature:
            js_item = js_candidate
            break
    if js_item is None:
        # 计划器可能按 role 或 feature 记流名；两种都认。
        str_reason = _insufficient_reason(
            v_insufficient, [str_stream, f"{k_stream_prefix}{str_feature}"])
        return {"ok": False,
                "reason": str_reason or k_reason_video_plan_missing}

    str_path = js_item.get("path")
    if not isinstance(str_path, str) or not str_path.strip():
        raise ValueError(f"相机 {str_stream} 的计划条目缺少 path")
    path_video = (path_root / str_path).resolve()
    try:
        path_video.relative_to(path_root)
    except ValueError as exc:
        raise ValueError(
            f"相机 {str_stream} 的视频路径越出输入目录：{str_path!r}") from exc
    v_range = js_item.get("range_us")
    if not isinstance(v_range, (list, tuple)) or len(v_range) != 2:
        return {"ok": False, "reason": k_reason_video_range_invalid}
    n_start, n_end = v_range
    if isinstance(n_start, bool) or isinstance(n_end, bool) \
            or not isinstance(n_start, int) or not isinstance(n_end, int) \
            or n_start < 0 or n_start >= n_end:
        return {"ok": False, "reason": k_reason_video_range_invalid}
    if not path_video.is_file():
        # 父进程按计划下载并校验摘要；文件缺失属于执行失败，不是数据不足。
        raise ValueError(f"{k_reason_video_file_missing}: {str_path}")
    return {"ok": True, "path": path_video, "rel_path": str_path,
            "range_us": (int(n_start), int(n_end))}


def _collect_reason(v_issues: Sequence[QcIssue], str_rule: str) -> str:
    """把同一规则的问题原因去重后拼成覆盖项原因。"""
    return "；".join(dict.fromkeys(
        js_issue.reason for js_issue in v_issues if js_issue.rule == str_rule))


def _finish_state(js_state: _CameraState) -> Tuple[List[Dict[str, Any]],
                                                   List[QcIssue]]:
    """把一路相机的解码结果整理成覆盖项与问题列表。

    Args:
        js_state: 已尝试解码的单路相机状态。

    Returns:
        `(coverage 列表, issues 列表)`；覆盖项顺序固定为 MM-C01、MM-C02、MM-C03、
        MM-C04，便于报告 diff。

    Note:
        MM-C04 始终记 not_applicable/unknown：契约没有“确认参考”字段，不能用启发式
        阈值冒充模糊结论；它不是“证据不足”，也不阻断未配置该参考的项目通过。
    """
    v_coverage: List[Dict[str, Any]] = []

    def _append_blur() -> None:
        """追加 MM-C04 的未知覆盖。"""
        v_coverage.append(_blur_coverage(js_state.str_stream))

    _analyze_state(js_state)
    v_issues = list(js_state.v_issues)
    opt_start = js_state.v_pts[0] if js_state.v_pts else None
    opt_end = js_state.v_pts[-1] if js_state.v_pts else None
    opt_gaps = list(js_state.v_gaps) if js_state.v_pts else None
    n_samples = js_state.n_retained_frames
    v_reason_parts: List[str] = []
    str_decode_reason = _collect_reason(v_issues, k_rule_decode)
    if str_decode_reason:
        v_reason_parts.append(str_decode_reason)
    str_gap_basis = _gap_basis_text(js_state)
    if str_gap_basis:
        v_reason_parts.append(str_gap_basis)
    v_coverage.append(_coverage(
        js_state.str_stream, k_rule_decode, mm_report.k_execution_completed,
        (mm_report.k_result_finding
         if any(js_issue.rule == k_rule_decode for js_issue in v_issues)
         else mm_report.k_result_clear),
        opt_start, opt_end, opt_gaps, n_samples, "；".join(v_reason_parts)))
    if n_samples > 0:
        for str_rule, str_reason in (
                (k_rule_duplicate, _collect_reason(v_issues, k_rule_duplicate)),
                (k_rule_exposure, _collect_reason(v_issues, k_rule_exposure))):
            v_coverage.append(_coverage(
                js_state.str_stream, str_rule, mm_report.k_execution_completed,
                (mm_report.k_result_finding if str_reason
                 else mm_report.k_result_clear),
                opt_start, opt_end, opt_gaps, n_samples, str_reason))
    _append_blur()
    return v_coverage, v_issues


def _state_stats(js_state: _CameraState) -> Dict[str, Any]:
    """把单路解码统计整理成可写入报告的字典。"""
    return {
        "status": "decoded",
        "reason": "",
        "path": js_state.str_rel_path,
        "range_us": [js_state.n_start_us, js_state.n_end_us],
        "decoded_frames": js_state.n_read_frames,
        "retained_frames": js_state.n_retained_frames,
        "bad_pts_frames": js_state.n_bad_pts_frames,
        "width": js_state.opt_size[0] if js_state.opt_size else None,
        "height": js_state.opt_size[1] if js_state.opt_size else None,
        "valid_start_us": js_state.v_pts[0] if js_state.v_pts else None,
        "valid_end_us": js_state.v_pts[-1] if js_state.v_pts else None,
        "median_interval_us": js_state.opt_median_interval_us,
        "expected_interval_us": js_state.opt_expected_interval_us,
        "gap_threshold_us": js_state.opt_gap_threshold_us,
        "gap_threshold_source": js_state.str_gap_threshold_source or None,
        "gap_count": len(js_state.v_gaps),
        "duplicate_runs": js_state.n_duplicate_runs,
        "dark_runs": js_state.n_dark_runs,
        "bright_runs": js_state.n_bright_runs,
    }


def check_cameras(js_config: Dict[str, Any], js_input_plan: Dict[str, Any],
                  path_input_dir: Path) -> Dict[str, Any]:
    """检查三路相机的解码、重复画面与极暗/极亮覆盖。

    Args:
        js_config: 冻结的项目质量配置（契约 v1）；按 `layout.cameras[]` 逐路检查。
        js_input_plan: 两阶段输入计划；视频条目取 `kind="video"` 与 `range_us`。
        path_input_dir: 已下载输入根目录；视频路径相对它解析。

    Returns:
        `{"issues": [QcIssue...], "coverage": [...], "stats": {...}}`：
        - issues 只含相机问题；重复/极暗极亮标为可接受限制、训练影响 none。
        - coverage 每路至少一条 `cameras/{role}` 的 MM-C01；视频已解码时再给
          MM-C02/C03 各一条，MM-C04 记 insufficient/unknown。
        - stats 记录逐路解码帧数、尺寸、有效区间、缺口阈值及其来源（配置预期频率/
          实测中位间隔）、共享文件解码计数。

    Raises:
        ValueError: 视频路径越出输入目录、计划条目的视频文件缺失、`cv2` 不可用、
            `VideoCapture` 打不开、单路解码帧数超过 `SP_QC_MAX_CAMERA_FRAMES`，
            或该环境变量取值非法。上述情况按执行失败处理（上层转 QC_FAILED），
            不降级为 insufficient，也不产生相机 finding。

    Note:
        - 配置没有 cameras（旧契约 0）时，按计划的 `insufficient` 逐路记 unknown；
          计划也没有记录时给一条 `cameras` 兜底覆盖。
        - 文件存在且父进程已按计划校验摘要、`VideoCapture` 能打开，但读帧中断、
          提前结束或帧尺寸变化时，记 `derived_artifact` 派生产物问题（REVIEW，
          需重新生成后复核），并保留窗口与覆盖。
        - 同一 MP4 被多路相机引用时只解码一次：按各窗口过滤，`stats.decoded_paths`
          按路径去重。
    """
    n_max_frames = max_camera_frames()
    path_root = Path(path_input_dir).resolve()
    v_cameras = _layout_cameras(js_config)
    opt_expected_interval_us = _expected_interval_us(js_config)
    v_insufficient = _plan_insufficient(js_input_plan)
    js_stats: Dict[str, Any] = {
        "episode_index": (js_input_plan.get("episode_index")
                          if isinstance(js_input_plan, dict) else None),
        "cameras": {},
        "decoded_paths": [],
        "decoded_file_count": 0,
        "max_frames_per_camera": n_max_frames,
        "expected_interval_us": opt_expected_interval_us,
    }
    v_issues: List[QcIssue] = []
    v_coverage: List[Dict[str, Any]] = []

    if not v_cameras:
        # 没有相机布局：计划里的相机流逐路记未知；计划只有视频条目时按 feature 逐路；
        # 两者都没有时保留一条兜底覆盖。
        v_camera_insufficient = [
            js_item for js_item in v_insufficient
            if str(js_item.get("stream") or "").startswith(k_stream_prefix)]
        if v_camera_insufficient:
            for js_item in v_camera_insufficient:
                v_coverage.append(_insufficient_coverage(
                    str(js_item.get("stream")), k_rule_decode,
                    str(js_item.get("code") or k_reason_config_missing)))
        else:
            v_features = [str(js_item.get("feature") or "")
                          for js_item in _plan_video_items(js_input_plan)]
            v_features = list(dict.fromkeys(
                str_feature for str_feature in v_features if str_feature))
            for str_feature in v_features:
                v_coverage.append(_insufficient_coverage(
                    f"{k_stream_prefix}{str_feature}", k_rule_decode,
                    k_reason_config_missing))
            if not v_features:
                v_coverage.append(_insufficient_coverage(
                    "cameras", k_rule_decode, k_reason_config_missing))
        return {"issues": v_issues, "coverage": v_coverage, "stats": js_stats}

    v_video_items = _plan_video_items(js_input_plan)
    v_states: List[_CameraState] = []
    for js_camera in v_cameras:
        str_role = str(js_camera.get("role") or "")
        str_stream = f"{k_stream_prefix}{str_role}"
        js_resolved = _resolve_camera(js_camera, v_video_items, v_insufficient,
                                      path_root)
        if not js_resolved["ok"]:
            js_stats["cameras"][str_role] = {
                "feature": js_camera.get("feature"),
                "required": bool(js_camera.get("required")),
                "status": "insufficient",
                "reason": js_resolved["reason"],
            }
            v_coverage.append(_insufficient_coverage(
                str_stream, k_rule_decode, js_resolved["reason"]))
            v_coverage.append(_blur_coverage(str_stream))
            continue
        js_state = _CameraState(js_camera, js_resolved["range_us"][0],
                               js_resolved["range_us"][1], js_resolved["path"],
                               js_resolved["rel_path"],
                               opt_expected_interval_us)
        v_states.append(js_state)
        js_stats["cameras"][str_role] = {
            "feature": js_camera.get("feature"),
            "required": bool(js_camera.get("required")),
            "path": js_resolved["rel_path"],
            "range_us": list(js_resolved["range_us"]),
        }

    if v_states:
        js_cv2 = _import_cv2()
        if js_cv2 is None:
            # 没有解码能力就无法执行相机检查：任务失败，不降级为 insufficient。
            raise ValueError(k_reason_decoder_unavailable)
        # 按解析后的绝对路径分组：同一 MP4 只打开/解码一次。
        map_groups: Dict[str, List[_CameraState]] = {}
        for js_state in v_states:
            map_groups.setdefault(str(js_state.path_video), []).append(js_state)
        for str_path, v_group in map_groups.items():
            _decode_group(js_cv2, Path(str_path), v_group, n_max_frames)
        for js_state in v_states:
            v_state_coverage, v_state_issues = _finish_state(js_state)
            v_coverage.extend(v_state_coverage)
            v_issues.extend(v_state_issues)
            js_stats["cameras"][str(js_state.camera["role"])].update(
                _state_stats(js_state))
    js_stats["decoded_paths"] = sorted({str(js_state.path_video)
                                       for js_state in v_states})
    js_stats["decoded_file_count"] = len(js_stats["decoded_paths"])
    return {"issues": v_issues, "coverage": v_coverage, "stats": js_stats}
