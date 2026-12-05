"""MM-C01..C04 相机检查的单元测试（实施计划 §6.2）。

- 用 OpenCV 生成合成视频：默认 `mp4v`；重复画面/极亮需要无损像素或 `Y>250` 边界，
  这两类用例改用无损编码（FFV1/HFYU/png），不可用时 skip。
- 覆盖正常、重复、极暗/极亮、目标段无帧、提前结束、坏文件、计划缺失、越界路径、
  缺配置、帧数预算与共享 MP4 只解码一次。
"""

from __future__ import annotations

import sys
from pathlib import Path

import pytest

k_repo_root = Path(__file__).resolve().parents[2]
for str_path in (str(k_repo_root / "python"), str(k_repo_root / "worker")):
    if str_path not in sys.path:
        sys.path.insert(0, str_path)

from qc.mm import camera
from qc.report import mm_report

k_feature_head = "observation.images.head_0_rgb"
k_feature_left = "observation.images.left_wrist_0_rgb"
k_feature_right = "observation.images.right_wrist_0_rgb"
k_stream_head = "cameras/head"
k_stream_left = "cameras/left_wrist"
k_stream_right = "cameras/right_wrist"


# ---------------------------------------------------------------- fixtures

def _try_write_video(path_file: Path, v_frames, str_codec: str,
                     fps: float = 30.0) -> bool:
    """尝试用指定编码写视频；编码器不可用或写入失败时返回 False。"""
    cv2 = pytest.importorskip("cv2")
    n_height, n_width = v_frames[0].shape[:2]
    writer = cv2.VideoWriter(str(path_file), cv2.VideoWriter_fourcc(*str_codec),
                             float(fps), (int(n_width), int(n_height)))
    if not writer.isOpened():
        writer.release()
        return False
    try:
        for arr_frame in v_frames:
            writer.write(arr_frame)
    finally:
        writer.release()
    return path_file.is_file() and path_file.stat().st_size > 0


def _write_video(path_file: Path, v_frames, fps: float = 30.0,
                 str_codec: str = "mp4v") -> None:
    """把 BGR 帧写成视频；编码器不可用时 skip 整个用例。"""
    if not _try_write_video(path_file, v_frames, str_codec, fps=fps):
        pytest.skip(f"编码器不可用：{str_codec}")


def _write_lossless(path_file: Path, v_frames, fps: float = 30.0) -> None:
    """用无损编码写视频：重复帧的字节相等与 `Y>250` 边界依赖无损像素。

    Note:
        `mp4v` 是有限范围有损编码：255 解码后约为 250，`Y>250` 的极亮边界无法构造；
        重复帧的量化漂移也会让“逐字节相同”的窗口缩短。两类用例因此改用无损编码。
    """
    for str_codec in ("FFV1", "HFYU", "png"):
        path_attempt = path_file.with_name(f"{path_file.stem}-{str_codec}.avi")
        if _try_write_video(path_attempt, v_frames, str_codec, fps=fps):
            path_attempt.replace(path_file)
            return
    pytest.skip("没有可用的无损编码器（FFV1/HFYU/png）")


def _frames(n_count: int = 30, n_seed: int = 0):
    """生成逐帧不同的随机噪声帧（48x64）。"""
    numpy = pytest.importorskip("numpy")
    rng = numpy.random.RandomState(n_seed)
    return [rng.randint(0, 255, (48, 64, 3), dtype=numpy.uint8)
            for _ in range(n_count)]


def _constant_frames(n_count: int, v_value) -> list:
    """生成 n_count 帧同一常量色。"""
    numpy = pytest.importorskip("numpy")
    return [numpy.full((48, 64, 3), v_value, numpy.uint8)
            for _ in range(n_count)]


def _camera(role: str, feature: str) -> dict:
    return {"role": role, "feature": feature, "required": True}


def _config(v_cameras=None) -> dict:
    return {"layout": {"cameras": v_cameras if v_cameras is not None else [
        _camera("head", k_feature_head),
        _camera("left_wrist", k_feature_left),
        _camera("right_wrist", k_feature_right),
    ]}}


def _video_item(str_path: str, str_feature: str, v_range) -> dict:
    return {"path": str_path, "kind": "video", "feature": str_feature,
            "range_us": list(v_range)}


def _plan(v_items, v_insufficient=None) -> dict:
    return {"episode_index": 0, "items": v_items,
            "insufficient": v_insufficient or []}


def _coverage_map(js_out) -> dict:
    """按 (stream, rule) 索引覆盖项。"""
    return {(js_item["stream"], js_item["rule"]): js_item
            for js_item in js_out["coverage"]}


def _issues(js_out, str_rule: str) -> list:
    return [js_issue for js_issue in js_out["issues"] if js_issue.rule == str_rule]


# --------------------------------------------------------------- 正常路径

def test_cameras_clear_on_normal_videos(tmp_path):
    """三路正常 30 帧/1 秒视频：MM-C01 全部 clear，无问题，模糊记未知。"""
    for n_index, str_name in enumerate(("head", "left", "right")):
        _write_video(tmp_path / f"{str_name}.mp4", _frames(30, n_seed=n_index))
    js_out = camera.check_cameras(_config(), _plan([
        _video_item("head.mp4", k_feature_head, [0, 1_000_000]),
        _video_item("left.mp4", k_feature_left, [0, 1_000_000]),
        _video_item("right.mp4", k_feature_right, [0, 1_000_000]),
    ]), tmp_path)

    assert js_out["issues"] == []
    map_cov = _coverage_map(js_out)
    for str_stream in (k_stream_head, k_stream_left, k_stream_right):
        js_cov = map_cov[(str_stream, "MM-C01")]
        assert js_cov["execution"] == "completed"
        assert js_cov["result"] == "clear"
        assert js_cov["sample_count"] == 30
        assert js_cov["valid_start_us"] == 0
        assert js_cov["valid_end_us"] == 966667
        assert js_cov["gaps_us"] == []
        assert map_cov[(str_stream, "MM-C02")]["result"] == "clear"
        assert map_cov[(str_stream, "MM-C03")]["result"] == "clear"
        js_blur = map_cov[(str_stream, "MM-C04")]
        assert js_blur["execution"] == "not_applicable"
        assert js_blur["result"] == "unknown"
        assert js_blur["reason"] == camera.k_reason_blur_reference
    assert js_out["stats"]["decoded_file_count"] == 3
    assert len(js_out["stats"]["decoded_paths"]) == 3


def test_cameras_duplicate_frames_issue(tmp_path):
    """连续 0.6s 完全相同的帧：一条 MM-C02，可接受限制、训练影响 none。"""
    v_frames = _frames(30, n_seed=1)
    for n_index in range(5, 23):
        v_frames[n_index] = _constant_frames(1, (40, 80, 120))[0]
    _write_lossless(tmp_path / "dup.avi", v_frames)
    js_out = camera.check_cameras(_config([_camera("head", k_feature_head)]), _plan([
        _video_item("dup.avi", k_feature_head, [0, 1_000_000])]), tmp_path)

    v_dup = _issues(js_out, "MM-C02")
    assert len(v_dup) == 1, [js_issue.reason for js_issue in js_out["issues"]]
    js_issue = v_dup[0]
    assert js_issue.severity == "P2"
    assert js_issue.category == "camera"
    assert js_issue.acceptable_limitation is True
    assert js_issue.training_impact == "none"
    assert js_issue.must_handle is False
    assert js_issue.hard_reject is False
    assert js_issue.window_us is not None
    assert js_issue.window_us[1] - js_issue.window_us[0] >= 500_000
    # 相同帧从第 5 帧开始，窗口起点是该帧 PTS。
    assert js_issue.window_us[0] == 166667
    map_cov = _coverage_map(js_out)
    assert map_cov[(k_stream_head, "MM-C01")]["result"] == "clear"
    assert map_cov[(k_stream_head, "MM-C02")]["result"] == "finding"
    assert map_cov[(k_stream_head, "MM-C03")]["result"] == "clear"


def test_cameras_static_white_tabletop_is_advisory_not_data_loss(tmp_path):
    """T07：静止白桌面 + 暗色物体/低纹理只给候选提示，不伪造数据损坏或硬拒绝。

    场景本身是合法采集：白色桌面按契约超过 90% 像素 Y>250，只应触发可接受限制的
    极亮提示；静止低纹理逐字节相同，只应触发 MM-C02 可接受限制提示；暗色物体面积
    远小于 90%，不产生极暗或数据损坏。
    判别性：
    - 旧/错误实现若把静止低纹理当解码损坏或硬拒绝，MM-C01 与 decision 断言失败；
    - 若把白桌面/静止画面升级成硬拒绝或丢失候选提示，MM-C02/C03 advisory 断言失败；
    - 若内部按阈值“不提示”而静默通过，MM-C02/C03 finding 断言失败。
    """
    numpy = pytest.importorskip("numpy")
    arr_frame = numpy.full((48, 64, 3), 255, dtype=numpy.uint8)
    arr_frame[16:32, 28:40] = 20  # 暗色物体约 6.25% 面积，远低于 90% 极暗线。
    v_frames = [arr_frame.copy() for _ in range(30)]
    _write_lossless(tmp_path / "static-tabletop.avi", v_frames)
    js_out = camera.check_cameras(
        _config([_camera("head", k_feature_head)]),
        _plan([_video_item("static-tabletop.avi", k_feature_head,
                           [0, 1_000_000])]), tmp_path)

    # 没有解码/结束/尺寸类派生产物问题：不得把静止低纹理说成数据损坏。
    assert _issues(js_out, "MM-C01") == []
    assert all(camera.k_reason_derived_artifact not in js_issue.reason
               for js_issue in js_out["issues"])
    map_cov = _coverage_map(js_out)
    assert map_cov[(k_stream_head, "MM-C01")]["result"] == "clear"
    assert map_cov[(k_stream_head, "MM-C01")]["sample_count"] == 30
    # 白桌面只触发可接受限制的极亮提示；少量暗物体不得被写成极暗/数据损坏。
    v_bright = _issues(js_out, "MM-C03")
    assert len(v_bright) == 1, [js_issue.reason for js_issue in js_out["issues"]]
    assert "极亮" in v_bright[0].reason and "Y>250" in v_bright[0].reason
    assert "极暗" not in v_bright[0].reason
    assert v_bright[0].acceptable_limitation is True
    assert v_bright[0].training_impact == "none"
    assert v_bright[0].must_handle is False
    assert v_bright[0].hard_reject is False
    assert map_cov[(k_stream_head, "MM-C03")]["result"] == "finding"
    assert map_cov[(k_stream_head, "MM-C04")]["execution"] == "not_applicable"

    # 契约定义的正向提示：相同画面连续 ≥0.5s → 一条 MM-C02 可接受限制。
    v_dup = _issues(js_out, "MM-C02")
    assert len(v_dup) == 1, [js_issue.reason for js_issue in js_out["issues"]]
    js_dup = v_dup[0]
    assert js_dup.severity == "P2"
    assert js_dup.category == "camera"
    assert js_dup.acceptable_limitation is True
    assert js_dup.training_impact == "none"
    assert js_dup.must_handle is False
    assert js_dup.hard_reject is False
    assert js_dup.window_us is not None
    assert js_dup.window_us[1] - js_dup.window_us[0] >= 500_000
    assert map_cov[(k_stream_head, "MM-C02")]["result"] == "finding"

    # 聚合结论是 REVIEW（可审核的候选提示），不是 REJECT/QC_FAILED。
    str_decision, v_reasons = mm_report.aggregate_decision(
        js_out["coverage"], [js_issue.to_json() for js_issue in js_out["issues"]])
    assert str_decision == mm_report.k_decision_review, (str_decision, v_reasons)
    assert all("硬损坏" not in str_reason for str_reason in v_reasons)


def test_cameras_dark_frames_issue(tmp_path):
    """连续 0.6s 全黑：MM-C03 极暗，原因含方向与占比。"""
    v_frames = _frames(30, n_seed=2)
    for n_index in range(5, 23):
        v_frames[n_index] = _constant_frames(1, 0)[0]
    _write_lossless(tmp_path / "dark.avi", v_frames)
    js_out = camera.check_cameras(_config([_camera("head", k_feature_head)]), _plan([
        _video_item("dark.avi", k_feature_head, [0, 1_000_000])]), tmp_path)

    v_dark = _issues(js_out, "MM-C03")
    assert len(v_dark) == 1, [js_issue.reason for js_issue in js_out["issues"]]
    js_issue = v_dark[0]
    assert "极暗" in js_issue.reason and "Y<5" in js_issue.reason
    assert "100%" in js_issue.reason
    assert js_issue.acceptable_limitation is True
    assert js_issue.training_impact == "none"
    assert js_issue.window_us[1] - js_issue.window_us[0] >= 500_000
    assert _coverage_map(js_out)[(k_stream_head, "MM-C03")]["result"] == "finding"


def test_cameras_bright_frames_issue(tmp_path):
    """连续 0.6s 全白（无损）：MM-C03 极亮，阈值 Y>250 可被命中。"""
    v_frames = _frames(30, n_seed=3)
    for n_index in range(5, 23):
        v_frames[n_index] = _constant_frames(1, 255)[0]
    _write_lossless(tmp_path / "bright.avi", v_frames)
    js_out = camera.check_cameras(_config([_camera("head", k_feature_head)]), _plan([
        _video_item("bright.avi", k_feature_head, [0, 1_000_000])]), tmp_path)

    v_bright = _issues(js_out, "MM-C03")
    assert len(v_bright) == 1, [js_issue.reason for js_issue in js_out["issues"]]
    assert "极亮" in v_bright[0].reason and "Y>250" in v_bright[0].reason


def test_cameras_range_filter_and_seek(tmp_path):
    """目标段只保留窗口内帧；seek 从起点前 1 秒开始但前置帧不计入样本。"""
    _write_video(tmp_path / "long.mp4", _frames(90, n_seed=4))
    js_out = camera.check_cameras(_config([_camera("head", k_feature_head)]), _plan([
        _video_item("long.mp4", k_feature_head, [2_000_000, 2_500_000])]), tmp_path)

    js_cov = _coverage_map(js_out)[(k_stream_head, "MM-C01")]
    assert js_cov["execution"] == "completed"
    assert js_cov["result"] == "clear"
    assert 15 <= js_cov["sample_count"] <= 16
    assert js_cov["valid_start_us"] >= 2_000_000
    assert js_cov["valid_end_us"] <= 2_500_000
    assert js_out["issues"] == []
    js_stats = js_out["stats"]["cameras"]["head"]
    assert js_stats["decoded_frames"] > js_stats["retained_frames"]
    assert js_stats["retained_frames"] == js_cov["sample_count"]


# ------------------------------------------------------- 解码异常与规划不足

def test_cameras_no_frames_in_range_is_finding(tmp_path):
    """目标段在文件范围之外：MM-C01 finding，样本数为 0。"""
    _write_video(tmp_path / "short.mp4", _frames(30, n_seed=5))
    js_out = camera.check_cameras(_config([_camera("head", k_feature_head)]), _plan([
        _video_item("short.mp4", k_feature_head, [2_000_000, 3_000_000])]), tmp_path)

    assert len(_issues(js_out, "MM-C01")) == 1
    js_issue = _issues(js_out, "MM-C01")[0]
    assert camera.k_reason_no_frames in js_issue.reason
    assert camera.k_reason_derived_artifact in js_issue.reason
    js_cov = _coverage_map(js_out)[(k_stream_head, "MM-C01")]
    assert js_cov["execution"] == "completed"
    assert js_cov["result"] == "finding"
    assert js_cov["sample_count"] == 0


def test_cameras_early_end_is_finding(tmp_path):
    """文件在目标段结束前失效（末帧早于止点超过 100ms）：MM-C01 finding。"""
    _write_video(tmp_path / "tiny.mp4", _frames(10, n_seed=6))
    js_out = camera.check_cameras(_config([_camera("head", k_feature_head)]), _plan([
        _video_item("tiny.mp4", k_feature_head, [0, 1_000_000])]), tmp_path)

    v_decode = _issues(js_out, "MM-C01")
    assert len(v_decode) == 1
    assert "结束前失效" in v_decode[0].reason
    assert camera.k_reason_derived_artifact in v_decode[0].reason
    assert v_decode[0].acceptable_limitation is False
    assert v_decode[0].window_us == [300000, 1_000_000]
    assert _coverage_map(js_out)[(k_stream_head, "MM-C01")]["result"] == "finding"


def test_cameras_unopenable_file_raises_value_error(tmp_path):
    """文件存在但打不开：解码能力不可用，按执行失败抛 ValueError。"""
    (tmp_path / "broken.mp4").write_bytes(b"not a video" * 100)
    with pytest.raises(ValueError, match=camera.k_reason_open_failed):
        camera.check_cameras(_config([_camera("head", k_feature_head)]), _plan([
            _video_item("broken.mp4", k_feature_head, [0, 1_000_000])]), tmp_path)


def test_cameras_decoder_unavailable_raises_value_error(tmp_path, monkeypatch):
    """cv2 不可用：任务失败，不产生 insufficient 与相机阻断。"""
    _write_video(tmp_path / "head.mp4", _frames(30, n_seed=20))
    monkeypatch.setattr(camera, "_import_cv2", lambda: None)
    with pytest.raises(ValueError, match=camera.k_reason_decoder_unavailable):
        camera.check_cameras(_config([_camera("head", k_feature_head)]), _plan([
            _video_item("head.mp4", k_feature_head, [0, 1_000_000])]), tmp_path)


def test_cameras_truncated_file_is_not_clear(tmp_path):
    """截断的 MP4：容器打不开按执行失败；能打开则记派生产物问题。"""
    path_video = tmp_path / "truncated.mp4"
    _write_video(path_video, _frames(30, n_seed=9))
    by_body = path_video.read_bytes()
    path_video.write_bytes(by_body[:len(by_body) // 2])
    try:
        js_out = camera.check_cameras(
            _config([_camera("head", k_feature_head)]), _plan([
                _video_item("truncated.mp4", k_feature_head, [0, 1_000_000])]),
            tmp_path)
    except ValueError as exc:
        assert camera.k_reason_open_failed in str(exc)
        return
    js_cov = _coverage_map(js_out)[(k_stream_head, "MM-C01")]
    assert js_cov["result"] == "finding", js_cov
    assert camera.k_reason_derived_artifact in js_cov["reason"]


def test_cameras_plan_item_missing_is_insufficient(tmp_path):
    """计划缺该路视频：MM-C01 insufficient/unknown；规划原因原样落进 reason。"""
    js_out = camera.check_cameras(_config(), _plan(
        [],
        v_insufficient=[
            {"stream": k_stream_left, "code": "config_body_missing", "reason": "缺配置"},
        ]), tmp_path)

    map_cov = _coverage_map(js_out)
    assert map_cov[(k_stream_left, "MM-C01")]["execution"] == "insufficient"
    assert map_cov[(k_stream_left, "MM-C01")]["result"] == "unknown"
    assert map_cov[(k_stream_left, "MM-C01")]["reason"] == "config_body_missing"
    assert map_cov[(k_stream_right, "MM-C01")]["reason"] == \
        camera.k_reason_video_plan_missing


def test_cameras_missing_file_raises_value_error(tmp_path):
    """计划条目存在但文件没下载：执行失败抛 ValueError，不伪造解码结果。"""
    with pytest.raises(ValueError, match=camera.k_reason_video_file_missing):
        camera.check_cameras(_config([_camera("head", k_feature_head)]), _plan([
            _video_item("absent.mp4", k_feature_head, [0, 1_000_000])]), tmp_path)


def test_cameras_invalid_range_is_insufficient(tmp_path):
    """计划窗口非法：insufficient，不解码。"""
    js_out = camera.check_cameras(_config([_camera("head", k_feature_head)]), _plan([
        _video_item("head.mp4", k_feature_head, [1_000_000, 1_000_000])]), tmp_path)
    js_cov = _coverage_map(js_out)[(k_stream_head, "MM-C01")]
    assert js_cov["execution"] == "insufficient"
    assert js_cov["reason"] == camera.k_reason_video_range_invalid


@pytest.mark.parametrize("str_path", ["../escape.mp4", "/etc/passwd"])
def test_cameras_rejects_path_outside_input_dir(tmp_path, str_path):
    """计划路径解析后越出输入目录：ValueError（上层转 QC_FAILED）。"""
    with pytest.raises(ValueError, match="越出输入目录"):
        camera.check_cameras(_config([_camera("head", k_feature_head)]), _plan([
            _video_item(str_path, k_feature_head, [0, 1_000_000])]), tmp_path)


# ------------------------------------------------------------ 配置与预算

def test_cameras_missing_config_cameras_is_insufficient(tmp_path):
    """配置缺 cameras：按计划 insufficient 逐路记 unknown。"""
    js_out = camera.check_cameras({}, _plan([], v_insufficient=[
        {"stream": f"cameras/{k_feature_head}", "code": "config_body_missing",
         "reason": "缺配置"},
        {"stream": f"cameras/{k_feature_left}", "code": "config_body_missing",
         "reason": "缺配置"},
    ]), tmp_path)
    map_cov = {(js_item["stream"], js_item["rule"]): js_item
               for js_item in js_out["coverage"]}
    for str_feature in (k_feature_head, k_feature_left):
        js_cov = map_cov[(f"cameras/{str_feature}", "MM-C01")]
        assert js_cov["execution"] == "insufficient"
        assert js_cov["result"] == "unknown"
        assert js_cov["reason"] == "config_body_missing"
    assert js_out["issues"] == []


def test_cameras_missing_config_with_video_items_is_insufficient(tmp_path):
    """配置缺 cameras 但计划有视频：按 feature 逐路记 config_body_missing。"""
    js_out = camera.check_cameras({}, _plan([
        _video_item("head.mp4", k_feature_head, [0, 1_000_000]),
    ]), tmp_path)
    assert [(js_item["stream"], js_item["reason"]) for js_item in js_out["coverage"]] \
        == [(f"cameras/{k_feature_head}", "config_body_missing")]


def test_cameras_frame_budget_raises(tmp_path, monkeypatch):
    """单路保留帧数超过预算：ValueError，不抽样。"""
    _write_video(tmp_path / "head.mp4", _frames(30, n_seed=7))
    monkeypatch.setenv(camera.k_env_max_camera_frames, "5")
    with pytest.raises(ValueError, match=camera.k_env_max_camera_frames):
        camera.check_cameras(_config([_camera("head", k_feature_head)]), _plan([
            _video_item("head.mp4", k_feature_head, [0, 1_000_000])]), tmp_path)


@pytest.mark.parametrize("str_value", ["abc", "0", "-3"])
def test_cameras_rejects_invalid_budget(str_value):
    """预算环境变量非法：ValueError，不回落默认值。"""
    with pytest.raises(ValueError, match=camera.k_env_max_camera_frames):
        camera.max_camera_frames({camera.k_env_max_camera_frames: str_value})


# ------------------------------------------------------- 共享文件与连续段

def test_cameras_shared_mp4_decoded_once(tmp_path):
    """两路相机引用同一 MP4：只打开/解码一次，按各自窗口保留。"""
    _write_video(tmp_path / "shared.mp4", _frames(30, n_seed=8))
    js_out = camera.check_cameras(_config([
        _camera("head", k_feature_head), _camera("left_wrist", k_feature_left),
    ]), _plan([
        _video_item("shared.mp4", k_feature_head, [0, 500_000]),
        _video_item("shared.mp4", k_feature_left, [500_000, 1_000_000]),
    ]), tmp_path)

    assert js_out["stats"]["decoded_file_count"] == 1
    assert js_out["stats"]["decoded_paths"] == [str((tmp_path / "shared.mp4").resolve())]
    map_cov = _coverage_map(js_out)
    assert map_cov[(k_stream_head, "MM-C01")]["sample_count"] == 16
    assert map_cov[(k_stream_left, "MM-C01")]["sample_count"] == 15
    assert map_cov[(k_stream_head, "MM-C01")]["result"] == "clear"


def test_camera_state_detects_frame_size_change():
    """同一路相机帧尺寸变化：MM-C01 finding，窗口落在变化帧。"""
    numpy = pytest.importorskip("numpy")
    js_state = camera._CameraState({"role": "head", "feature": k_feature_head},
                                   0, 1_000_000, Path("x.mp4"), "x.mp4")
    js_state.add_frame(0, numpy.zeros((48, 64, 3), numpy.uint8))
    js_state.add_frame(33_333, numpy.zeros((24, 32, 3), numpy.uint8))
    js_state.n_last_pts = 33_333
    camera._analyze_state(js_state)
    v_decode = [js_issue for js_issue in js_state.v_issues
                if js_issue.rule == "MM-C01"]
    v_size = [js_issue for js_issue in v_decode
              if camera.k_reason_frame_size_changed in js_issue.reason]
    assert len(v_size) == 1


def test_camera_state_records_gaps_in_coverage():
    """相邻保留帧间隔超过阈值：缺口写进 MM-C01 覆盖，不单独造问题。"""
    js_state = camera._CameraState({"role": "head", "feature": k_feature_head},
                                   0, 533_333, Path("x.mp4"), "x.mp4")
    js_state.v_pts = [0, 33_333, 500_000, 533_333]
    js_state.v_duplicate = [False, False, False, False]
    js_state.v_dark_ratio = [0.0, 0.0, 0.0, 0.0]
    js_state.v_bright_ratio = [0.0, 0.0, 0.0, 0.0]
    js_state.n_retained_frames = 4
    js_state.n_last_pts = 533_333
    v_coverage, v_issues = camera._finish_state(js_state)
    map_cov = {(js_item["stream"], js_item["rule"]): js_item
               for js_item in v_coverage}
    assert map_cov[("cameras/head", "MM-C01")]["gaps_us"] == [[33_333, 500_000]]
    assert map_cov[("cameras/head", "MM-C01")]["result"] == "clear"
    assert v_issues == []


def test_camera_runs_break_at_gaps():
    """缺口与时间倒退都中断连续段：区段窗口不会跨缺口。"""
    v_pts = [0, 33_333, 66_667, 400_000, 433_333]
    v_flags = [True, True, True, True, True]
    assert camera._runs(v_flags, v_pts, 100_000.0) == [(0, 2), (3, 4)]
    assert camera._runs(v_flags[:4], [0, 33_333, 33_333, 66_667],
                        100_000.0) == [(0, 1), (2, 3)]


# ------------------------------------------- P3：连续时长补一帧与缺口阈值来源

def _synthetic_state(n_frames: int, n_interval_us: int = 33_300,
                     opt_expected_interval_us=None,
                     b_duplicate: bool = False, b_dark: bool = False,
                     v_pts=None) -> "camera._CameraState":
    """构造只含逐帧摘要的相机状态（不解码视频），供边界用例直接分析。"""
    js_state = camera._CameraState(
        {"role": "head", "feature": k_feature_head},
        0, max(n_interval_us * n_frames, 1), Path("x.mp4"), "x.mp4",
        opt_expected_interval_us)
    if v_pts is None:
        v_pts = [n_index * n_interval_us for n_index in range(n_frames)]
    js_state.v_pts = list(v_pts)
    js_state.v_duplicate = ([False] + [True] * (len(v_pts) - 1)
                            if b_duplicate else [False] * len(v_pts))
    js_state.v_dark_ratio = [1.0 if b_dark else 0.0] * len(v_pts)
    js_state.v_bright_ratio = [0.0] * len(v_pts)
    js_state.n_retained_frames = len(v_pts)
    js_state.n_last_pts = js_state.v_pts[-1]
    camera._analyze_state(js_state)
    return js_state


def test_duplicate_sixteen_frames_at_33_3ms_triggers():
    """16 帧 @33.3ms（15 个间隔 499.5ms）：补一帧后达 533ms，必须触发。"""
    js_state = _synthetic_state(16, b_duplicate=True)
    assert js_state.n_duplicate_runs == 1
    js_issue = [js for js in js_state.v_issues if js.rule == "MM-C02"][0]
    assert "533ms" in js_issue.reason
    assert js_issue.measure == {"value": 532_800.0, "unit": "us"}
    assert js_issue.threshold == {"value": camera.k_min_run_span_us,
                                  "unit": "us"}
    assert js_issue.stream == k_stream_head
    assert js_issue.camera == "head"
    assert js_issue.attribution == "derived"


def test_duplicate_fifteen_frames_stays_below_window():
    """15 帧 @33.3ms 补一帧后仍为 499.5ms：不到 0.5s，不触发（边界以下）。"""
    js_state = _synthetic_state(15, b_duplicate=True)
    assert js_state.n_duplicate_runs == 0
    assert [js for js in js_state.v_issues if js.rule == "MM-C02"] == []


def test_dark_sixteen_frames_at_33_3ms_triggers():
    """极暗连续段同样补一帧：16 帧 @33.3ms 触发，测量值/阈值带百分比单位。"""
    js_state = _synthetic_state(16, b_dark=True)
    assert js_state.n_dark_runs == 1
    js_issue = [js for js in js_state.v_issues if js.rule == "MM-C03"][0]
    assert "533ms" in js_issue.reason
    assert js_issue.measure is not None and js_issue.measure["unit"] == "%"
    assert js_issue.measure["value"] == pytest.approx(100.0)
    assert js_issue.threshold == {"value": camera.k_extreme_ratio * 100.0,
                                  "unit": "%"}


def test_gap_threshold_prefers_config_expected_rate():
    """有配置预期频率时缺口阈值按配置算，回退实测中位只在缺配置时发生。"""
    v_pts = [0, 10_000, 20_000, 320_000]
    js_state = _synthetic_state(4, v_pts=v_pts,
                                opt_expected_interval_us=500_000.0)
    assert js_state.opt_gap_threshold_us == pytest.approx(1_500_000.0)
    assert js_state.str_gap_threshold_source == camera.k_gap_source_config
    assert js_state.v_gaps == []
    v_coverage, _v_issues = camera._finish_state(js_state)
    js_cov = [js for js in v_coverage if js["rule"] == "MM-C01"][0]
    assert "gap_threshold=1500000µs（配置预期频率）" in js_cov["reason"]
    js_stats = camera._state_stats(js_state)
    assert js_stats["gap_threshold_source"] == camera.k_gap_source_config
    assert js_stats["expected_interval_us"] == pytest.approx(500_000.0)


def test_gap_threshold_falls_back_to_measured_median():
    """配置没有预期频率：回退实测中位间隔，并在原因里注明依据。"""
    v_pts = [0, 10_000, 20_000, 320_000]
    js_state = _synthetic_state(4, v_pts=v_pts)
    assert js_state.opt_gap_threshold_us == pytest.approx(camera.k_gap_floor_us)
    assert js_state.str_gap_threshold_source == camera.k_gap_source_median
    assert js_state.v_gaps == [[20_000, 320_000]]
    v_coverage, _v_issues = camera._finish_state(js_state)
    js_cov = [js for js in v_coverage if js["rule"] == "MM-C01"][0]
    assert "gap_threshold=100000µs（实测中位间隔）" in js_cov["reason"]
    js_stats = camera._state_stats(js_state)
    assert js_stats["gap_threshold_source"] == camera.k_gap_source_median


@pytest.mark.parametrize("js_config, opt_expected", [
    ({"time": {"streams": {"state": {"expected_rate_hz": 30.0}},
               "alignment": {"reference_stream": "state"}}},
     1_000_000.0 / 30.0),
    ({"time": {"streams": {"state": {"expected_rate_hz": 0}},
               "alignment": {"reference_stream": "state"}}}, None),
    ({"time": {"streams": {"state": {}},
               "alignment": {"reference_stream": "state"}}}, None),
    ({"time": {"streams": {"state": {"expected_rate_hz": 30.0}}}}, None),
    ({}, None),
])
def test_expected_interval_from_config_only(js_config, opt_expected):
    """预期间隔只认配置的参考流 expected_rate_hz；非法/缺失都不猜默认值。"""
    opt_value = camera._expected_interval_us(js_config)
    if opt_expected is None:
        assert opt_value is None
    else:
        assert opt_value == pytest.approx(opt_expected)
