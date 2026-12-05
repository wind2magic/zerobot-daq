#!/usr/bin/env python3
"""HDF5（chatou 遥操作录制）→ LeRobot v3 数据集目录。

用途：把**单个 episode 的 HDF5**（如 `data/episode_386.hdf5`）转成 `storage_platform`
标注流程能识别的 LeRobot v3 目录，供「上传 → 发布 → 标注准备（真实预览转换）」使用。

平台侧的硬性结构要求（`src/common/annotation.cpp::detectLeRobotV3DatasetRoot`）：
  * 恰好一个 raw 条目以 `meta/info.json` 结尾（其前缀即数据集根，可以是 ""）；
  * `meta/episodes/chunk-<N>/<file>.parquet`、`data/chunk-<N>/<file>.parquet`；
  * `videos/<相机键>/chunk-<N>/<file>.mp4`，相机键只允许 [A-Za-z0-9_.-]；
  * `meta/info.json` 的 `codebase_version` 必须以 `v3` 开头——**这是 Worker 侧
    `lerobot-v3-preview` 转换器的要求**；服务端能力识别只凭 Manifest 结构判定，不检查
    该字段（见 docs/lerobot-annotation-design.md §3.1 的两类不支持原因）。
转换完成后脚本会**自检**上述结构（默认开启，`--no-strict-platform-shape` 可关），
不满足即非零退出，避免上传后才发现 `enabled:false`。

与 HDF5 相关的实现要点（相对"简洁版"参考脚本的差异）：
  1. 帧数取 `episode_len` 属性与各数据集行数的**最小值**，避免越界；
  2. 力传感器是 100 Hz（`/force_sensor_100hz/*`），与数据集 fps（30）不同，按
     `time_ms` 做**最近时间对齐**；参考脚本按帧号直接索引会让力与帧错位约 3.3 倍；
  3. 深度默认**不写**：`(478,480,640) uint16` 展开成 float32 ≈ 587 MB/路，会撑爆
     parquet；需要时用 `--include-depth` 显式打开；
  4. 相机 → 特征名映射沿用参考脚本（`*_rgb`），Worker 侧据此推导相机键；
  5. LeRobot 版本适配（实测差异）：
     * 0.6.x：创建用 `rgb_encoder=RGBEncoderConfig(...)`（**默认编码器是 AV1**，本平台
       预览链路按 H.264 转码，所以显式指定 h264），`add_frame(frame)` 单参；
     * 0.3.x：创建用 `vcodec=`，`add_frame(frame, task)` 双参，且写出的是 **v2.1** 布局
       （本平台不认），因此必须用 0.6.x；
     * `video_files_size_in_mb` 必须为正数：写 0 会在**读回时**报
       `video_files_size_in_mb must be positive`（0.3.x 时代的 0 写法已失效）。

依赖：`h5py`、`numpy`、`Pillow`、`lerobot>=0.6`。建议用装了 LeRobot 的 venv 运行：

    ~/opt/lerobot-venv/bin/python tools/hdf5_to_lerobot.py \
      --input data/episode_386.hdf5 \
      --output-dir out/lerobot --repo-id chatou_ep386 \
      --task "Plug the plug into the socket" --include-force \
      --emit-manifest out/ep386-raw-entries.json

输出：`<output-dir>/<repo-id>/` 即数据集根；`--emit-manifest` 写出该根下全部文件的
`{"path": ..., "role": "raw"}` 列表（路径相对数据集根，可直接用于建包清单）。
"""

from __future__ import annotations

import argparse
import inspect
import io
import json
import re
import shutil
import sys
from pathlib import Path
from typing import Any, Dict, List, Optional, Sequence, Tuple

import h5py
import numpy as np
from PIL import Image

# 用户上传的 HDF5 可能含外链/VDS/external dataset，必须与 Worker 用同一份校验。
k_repo_root = Path(__file__).resolve().parents[1]
if str(k_repo_root / "worker") not in sys.path:
    sys.path.insert(0, str(k_repo_root / "worker"))
from sp_worker.hdf5_profile import assert_no_external_links  # noqa: E402

try:  # LeRobot v3 布局
    from lerobot.datasets.lerobot_dataset import LeRobotDataset
except ModuleNotFoundError:  # 兼容更旧的包路径
    from lerobot.common.datasets.lerobot_dataset import LeRobotDataset


EPISODE_RE = re.compile(r"episode_(\d+)(?:_.*)?\.hdf5$")

# 相机键 → 特征名（Worker 侧取 "observation.images." 之后的部分作为相机键）。
DEFAULT_CAMERA_FEATURES = {
    "cam_d435": "observation.images.base_0_rgb",
    "cam_d405_left": "observation.images.left_wrist_0_rgb",
    "cam_d405_right": "observation.images.right_wrist_0_rgb",
}
DEFAULT_CAMERA_ORDER = ["cam_d435", "cam_d405_left", "cam_d405_right"]

DEFAULT_FORCE_KEY = "/force_sensor_100hz/data"
DEFAULT_FORCE_TIME_KEY = "/force_sensor_100hz/time_ms"
DEFAULT_DEPTH_KEY = "/observations/depths/cam_d435"

k_info_suffix = "meta/info.json"
# 视频切分阈值（MB）：给足余量，避免同一 episode 的视频被拆成多个文件。
k_video_files_size_mb = 1000


# ---------------------------------------------------------------- HDF5 读取


def decode_jpeg(by_jpeg: bytes) -> np.ndarray:
    with Image.open(io.BytesIO(by_jpeg)) as image:
        return np.asarray(image.convert("RGB"), dtype=np.uint8)


def load_rgb_frame(handle: h5py.File, str_camera: str, n_frame: int) -> np.ndarray:
    """读第 n_frame 帧 RGB（HDF5 存定长 uint8 缓冲，真实长度在 `{cam}_len`）。"""
    str_image_key = f"/observations/images/{str_camera}"
    str_len_key = f"{str_image_key}_len"
    if str_len_key in handle:
        arr_padded = handle[str_image_key][n_frame]
        n_valid = int(handle[str_len_key][n_frame])
        if n_valid <= 0 or n_valid > arr_padded.shape[0]:
            raise ValueError(f"JPEG 长度非法：camera={str_camera} frame={n_frame} "
                             f"len={n_valid} max={arr_padded.shape[0]}")
        return decode_jpeg(arr_padded[:n_valid].tobytes())
    arr_frame = np.asarray(handle[str_image_key][n_frame])
    if arr_frame.ndim == 3 and arr_frame.shape[-1] == 3:
        return arr_frame.astype(np.uint8, copy=False)
    if arr_frame.ndim == 3 and arr_frame.shape[0] == 3:
        return np.transpose(arr_frame, (1, 2, 0)).astype(np.uint8, copy=False)
    raise ValueError(f"不支持的 RGB 帧形状 {str_camera}: {arr_frame.shape}")


def available_cameras(handle: h5py.File) -> List[str]:
    group = handle["/observations/images"]
    return sorted(key for key in group.keys() if not key.endswith("_len"))


def parse_camera_keys(str_raw: Optional[str], handle: h5py.File) -> List[str]:
    v_available = available_cameras(handle)
    if str_raw:
        v_cameras = [item.strip() for item in str_raw.split(",") if item.strip()]
    else:
        v_cameras = [key for key in DEFAULT_CAMERA_ORDER if key in v_available]
        v_cameras += [key for key in v_available if key not in v_cameras]
    v_missing = [key for key in v_cameras if key not in v_available]
    if v_missing:
        raise KeyError(f"缺少相机 {v_missing}；可用：{v_available}")
    if not v_cameras:
        raise ValueError(f"/observations/images 下没有相机：{v_available}")
    return v_cameras


def camera_feature_name(str_camera: str) -> str:
    return DEFAULT_CAMERA_FEATURES.get(str_camera, f"observation.images.{str_camera}_rgb")


def infer_rgb_shape(handle: h5py.File, str_camera: str) -> Tuple[int, int, int]:
    arr = load_rgb_frame(handle, str_camera, 0)
    return int(arr.shape[0]), int(arr.shape[1]), int(arr.shape[2])


def episode_frame_count(handle: h5py.File, v_cameras: Sequence[str]) -> int:
    """帧数 = `episode_len` 属性（若有）与各数据集行数的最小值。"""
    v_lengths = [int(handle["/observations/qpos"].shape[0]), int(handle["/actions"].shape[0])]
    for str_camera in v_cameras:
        v_lengths.append(int(handle[f"/observations/images/{str_camera}"].shape[0]))
        str_len_key = f"/observations/images/{str_camera}_len"
        if str_len_key in handle:
            v_lengths.append(int(handle[str_len_key].shape[0]))
    if "episode_len" in handle.attrs:
        v_lengths.append(int(handle.attrs["episode_len"]))
    return min(v_lengths)


def resample_force_by_time(arr_values: np.ndarray, arr_time_ms: Optional[np.ndarray],
                           n_frames: int, f_fps: float,
                           arr_frame_ms: Optional[np.ndarray]) -> np.ndarray:
    """把 100 Hz 力数据按时间对齐到 n_frames 帧（最近邻）。

    `arr_frame_ms` 是**帧的真实时间戳（epoch 毫秒）**，由调用方按来源给出：
    有 `/observations/force_sensor_time_ms` 时直接用；否则用
    `arr_src_ms[0] + arange(n_frames)*(1000/f_fps)` 从传感器时间轴起点外推。
    **不能**用从 0 开始的 `arange(n_frames)*(1000/f_fps)`——传感器时间是 epoch
    毫秒（约 1.78e12），`searchsorted` 会对所有帧都返回 0，实测 478 帧全对到同一行。
    只要时间轴可用，即使只有 1 帧或源/目标数量相等也逐帧取最近邻（平局取靠前者，
    首尾钳制）；只有完全没有时间轴时才退化为按下标/比例取样本。已声明的时间轴若
    长度不符、含 NaN/Inf 或非单调，直接报错而不是静默按索引对齐（那会掩盖错配）。
    """
    n_source = int(arr_values.shape[0])
    if n_source == 0:
        raise ValueError("力数据为空")
    if n_frames <= 0:
        raise ValueError("帧数必须为正")
    # 只要时间轴可用，就必须按最近邻对齐：单帧、等数量也不能退化为“取第一帧/按下标”。
    # 否则目标时间轴整体平移（例如起始相位不同）时，样本会被静默错配。
    if arr_time_ms is None or arr_frame_ms is None:
        # 没有可利用的时间轴：才退化为索引规则（单帧取首样本、等数量按下标、其余按比例）。
        if n_frames == 1:
            return arr_values[:1].astype(np.float32)
        if n_source == n_frames:
            return arr_values.astype(np.float32)
        print("  [warn] 力数据缺少有效时间轴，按索引比例重采样 "
              f"{n_source} → {n_frames}", file=sys.stderr)
        f_scale = (n_source - 1) / (n_frames - 1) if n_frames > 1 else 0.0
        n_index = np.clip(np.round(np.arange(n_frames) * f_scale).astype(int), 0, n_source - 1)
        return arr_values[n_index].astype(np.float32)
    arr_src_ms = np.asarray(arr_time_ms, dtype=np.float64).reshape(-1)
    if arr_src_ms.shape[0] != n_source:
        # 长度不符说明时间轴与力数据不是同一条序列；静默退回索引会掩盖真实错配。
        raise ValueError(
            f"力传感器时间轴长度 {arr_src_ms.shape[0]} 与力数据 {n_source} 不一致")
    if not np.all(np.isfinite(arr_src_ms)):
        raise ValueError("力传感器时间轴含非有限值（NaN/Inf），无法可靠对齐")
    if arr_src_ms.size > 1 and np.any(np.diff(arr_src_ms) < 0):
        raise ValueError("力传感器时间轴不是单调非递减，无法可靠对齐")
    arr_query_ms = np.asarray(arr_frame_ms, dtype=np.float64).reshape(-1)
    if arr_query_ms.shape[0] != n_frames:
        raise ValueError(
            f"帧时间轴长度 {arr_query_ms.shape[0]} 与帧数 {n_frames} 不一致")
    if not np.all(np.isfinite(arr_query_ms)):
        raise ValueError("帧时间轴含非有限值（NaN/Inf），拒绝静默对齐")
    n_next = np.clip(np.searchsorted(arr_src_ms, arr_query_ms), 0, n_source - 1)
    n_prev = np.clip(n_next - 1, 0, n_source - 1)
    # 平局取靠前者，边界钳制在首/末样本，保证同输入同输出。
    b_take_prev = (np.abs(arr_src_ms[n_prev] - arr_query_ms) <=
                   np.abs(arr_src_ms[n_next] - arr_query_ms))
    n_index = np.where(b_take_prev, n_prev, n_next)
    return arr_values[n_index].astype(np.float32)


def frame_time_ms_for_force(handle: "h5py.File", n_frames: int, f_fps: float,
                            str_force_time_key: str) -> np.ndarray:
    """帧的真实时间戳（毫秒）：优先用传感器时间轴起点外推，否则从 0 起算。

    存在 `/observations/force_sensor_time_ms` 时**直接用它**作为时间轴（逐帧匹配值）；
    否则以力传感器 `time_ms` 的首个采样为起点，按标称 fps 外推 n_frames 帧。
    两者都是 epoch 或至少与传感器同源的毫秒，不能是孤立从 0 的网格。
    """
    if "/observations/force_sensor_time_ms" in handle:
        arr = np.asarray(handle["/observations/force_sensor_time_ms"], dtype=np.float64).reshape(-1)
        if arr.size >= n_frames:
            return arr[:n_frames].copy()
    if str_force_time_key in handle:
        arr_src = np.asarray(handle[str_force_time_key], dtype=np.float64).reshape(-1)
        if arr_src.size:
            return arr_src[0] + np.arange(n_frames, dtype=np.float64) * (1000.0 / f_fps)
    return np.arange(n_frames, dtype=np.float64) * (1000.0 / f_fps)


# ---------------------------------------------------------------- 数据集构建


def build_features(handle: h5py.File, v_cameras: Sequence[str], *, b_include_force: bool,
                   str_force_key: str, b_include_depth: bool,
                   str_depth_key: str) -> Dict[str, Dict[str, Any]]:
    js_features: Dict[str, Dict[str, Any]] = {}
    for str_camera in v_cameras:
        js_features[camera_feature_name(str_camera)] = {
            "dtype": "video", "shape": infer_rgb_shape(handle, str_camera),
            "names": ["height", "width", "channel"]}
    js_features["observation.state"] = {"dtype": "float32", "shape": (16,), "names": ["state"]}
    js_features["action"] = {"dtype": "float32", "shape": (16,), "names": ["action"]}
    if b_include_force:
        if str_force_key not in handle:
            raise KeyError(f"--include-force 打开但缺少 {str_force_key}")
        js_features["observation.force"] = {"dtype": "float32", "shape": (6,), "names": ["force"]}
    if b_include_depth:
        if str_depth_key not in handle:
            raise KeyError(f"--include-depth 打开但缺少 {str_depth_key}")
        tuple_shape = tuple(int(v) for v in handle[str_depth_key].shape[1:])
        js_features["observation.depth"] = {
            "dtype": "float32", "shape": tuple_shape,
            "names": ["height", "width"] if len(tuple_shape) == 2 else None}
    return js_features


def create_dataset(*, str_repo_id: str, path_root: Path, str_robot_type: str, n_fps: int,
                   js_features: Dict[str, Dict[str, Any]], str_vcodec: str,
                   n_image_writer_threads: int, n_image_writer_processes: int):
    """按当前 LeRobot 版本的签名建数据集（0.6.x 用 rgb_encoder，旧版用 vcodec）。"""
    js_kwargs: Dict[str, Any] = {
        "repo_id": str_repo_id, "root": path_root, "robot_type": str_robot_type,
        "fps": n_fps, "features": js_features, "use_videos": True,
        # 视频切分阈值给足余量；**不要写 0**——0.6.x 读回时会校验必须为正数。
        "video_files_size_in_mb": k_video_files_size_mb,
        "image_writer_threads": n_image_writer_threads,
        "image_writer_processes": n_image_writer_processes,
        "vcodec": str_vcodec,
    }
    try:  # 0.6.x：编码器由配置对象给出，且默认是 AV1（预览链路按 H.264 转码）。
        from lerobot.configs.video import RGBEncoderConfig

        signature = inspect.signature(LeRobotDataset.create)
        if "rgb_encoder" in signature.parameters and "vcodec" not in signature.parameters:
            js_kwargs.pop("vcodec", None)
            js_kwargs["rgb_encoder"] = RGBEncoderConfig(vcodec=str_vcodec, pix_fmt="yuv420p")
    except Exception:  # noqa: BLE001  旧版没有该配置模块：保持 vcodec 参数
        pass

    signature = inspect.signature(LeRobotDataset.create)
    js_kwargs = {k: v for k, v in js_kwargs.items() if k in signature.parameters}
    dataset = LeRobotDataset.create(**js_kwargs)
    if hasattr(dataset, "meta") and hasattr(dataset.meta, "info") and \
            not dataset.meta.info.get("video_files_size_in_mb"):
        dataset.meta.info["video_files_size_in_mb"] = k_video_files_size_mb
    return dataset


def add_frame_compat(dataset, js_frame: Dict[str, Any]) -> None:
    """兼容两种 LeRobot 签名：`add_frame(frame)`（0.5+）与 `add_frame(frame, task)`（0.3 及更早）。

    签名不匹配时 TypeError 在函数体执行前抛出，因此不会插入重复帧。
    """
    try:
        dataset.add_frame(js_frame)
        return
    except TypeError:
        js_payload = {k: v for k, v in js_frame.items() if k != "task"}
        dataset.add_frame(js_payload, str(js_frame.get("task") or ""))


def convert_episode(dataset, path_hdf5: Path, *, v_cameras: Sequence[str], str_task: str,
                    n_fps: int, b_include_force: bool, str_force_key: str,
                    str_force_time_key: str, b_include_depth: bool, str_depth_key: str,
                    opt_depth_scale: Optional[float], opt_max_frames: Optional[int]) -> int:
    with h5py.File(path_hdf5, "r") as handle:
        # 与 Worker 同一份校验，拒绝外链/软链/VDS/external dataset。
        assert_no_external_links(handle)
        n_frames = episode_frame_count(handle, v_cameras)
        if n_frames <= 0:
            raise ValueError(f"{path_hdf5} 没有帧")
        if opt_max_frames is not None:
            n_frames = min(n_frames, int(opt_max_frames))

        arr_qpos = np.asarray(handle["/observations/qpos"][:n_frames, :16], dtype=np.float32)
        arr_actions = np.asarray(handle["/actions"][:n_frames, :16], dtype=np.float32)
        arr_force: Optional[np.ndarray] = None
        if b_include_force:
            arr_time = (np.asarray(handle[str_force_time_key])
                        if str_force_time_key in handle else None)
            arr_frame_ms = frame_time_ms_for_force(handle, n_frames, float(n_fps),
                                                   str_force_time_key)
            arr_force = resample_force_by_time(np.asarray(handle[str_force_key]),
                                              arr_time, n_frames, float(n_fps),
                                              arr_frame_ms)
        f_scale = opt_depth_scale
        if b_include_depth and f_scale is None:
            f_scale = float(handle[str_depth_key].attrs.get("depth_scale_m", 1.0))

        for n_index in range(n_frames):
            js_frame: Dict[str, Any] = {
                "task": str_task,
                "observation.state": arr_qpos[n_index],
                "action": arr_actions[n_index],
            }
            for str_camera in v_cameras:
                js_frame[camera_feature_name(str_camera)] = load_rgb_frame(
                    handle, str_camera, n_index)
            if arr_force is not None:
                js_frame["observation.force"] = arr_force[n_index]
            if b_include_depth:
                arr_depth = np.asarray(handle[str_depth_key][n_index],
                                       dtype=np.float32) * float(f_scale)
                js_frame["observation.depth"] = arr_depth
            add_frame_compat(dataset, js_frame)

    dataset.save_episode()
    return n_frames


# ---------------------------------------------------------------- 平台结构自检


def _matches_chunk_file(str_rel: str, str_prefix: str, str_extension: str) -> bool:
    if not str_rel.startswith(str_prefix + "chunk-"):
        return False
    n_slash = str_rel.find("/", len(str_prefix))
    if n_slash < 0:
        return False
    str_chunk = str_rel[len(str_prefix):n_slash]
    return str_chunk[len("chunk-"):].isdigit() and str_rel.endswith(str_extension)


def verify_platform_shape(path_root: Path, js_info: Dict[str, Any]) -> List[str]:
    """按 detectLeRobotV3DatasetRoot 的规则自检；返回问题列表（空 = 通过）。"""
    v_issues: List[str] = []
    v_files = sorted(str(p.relative_to(path_root)) for p in path_root.rglob("*") if p.is_file())
    if k_info_suffix not in v_files:
        v_issues.append(f"缺少 {k_info_suffix}")
    str_codebase = str(js_info.get("codebase_version") or "")
    if not str_codebase.startswith("v3"):
        v_issues.append(f"codebase_version 必须以 v3 开头（Worker 的预览转换器要求；"
                        f"服务端不检查该字段），实际 {str_codebase!r}")
    v_cameras = [k[len("observation.images."):] for k in (js_info.get("features") or {})
                 if k.startswith("observation.images.")]
    if not v_cameras:
        v_issues.append("features 未声明任何 observation.images.* 相机")
    if not any(_matches_chunk_file(p, "meta/episodes/", ".parquet") for p in v_files):
        v_issues.append("缺少 meta/episodes/chunk-<N>/*.parquet")
    if not any(_matches_chunk_file(p, "data/", ".parquet") for p in v_files):
        v_issues.append("缺少 data/chunk-<N>/*.parquet")
    # 真实 LeRobot v3 把视频目录写成**完整特征键**（videos/observation.images.<相机>/...）；
    # 平台按 videos/<段>/chunk-<N>/*.mp4 判定且段允许 '.'，两种写法都能通过，故都接受。
    for str_camera in v_cameras:
        v_candidates = [f"videos/{str_camera}/", f"videos/observation.images.{str_camera}/"]
        b_found = False
        for str_prefix in v_candidates:
            if any(p.startswith(str_prefix) and
                   _matches_chunk_file(p[len(str_prefix):], "", ".mp4") for p in v_files):
                b_found = True
                break
        if not b_found:
            v_issues.append(f"缺少 {v_candidates[0]}（或 {v_candidates[1]}）下 chunk-<N>/*.mp4")
    return v_issues


# ---------------------------------------------------------------- CLI


def parse_args(v_argv: Optional[Sequence[str]] = None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--input", type=Path, required=True,
                        help="单个 episode HDF5，或含 episode_*.hdf5 的目录")
    parser.add_argument("--output-dir", type=Path, required=True, help="输出父目录")
    parser.add_argument("--repo-id", required=True, help="repo id；数据集根为 output-dir/repo-id")
    parser.add_argument("--task", required=True, help="写入每帧的 task 文本")
    parser.add_argument("--robot-type", default="chatou")
    parser.add_argument("--fps", type=int, default=30)
    parser.add_argument("--vcodec", default="h264",
                        help="h264（默认）或 h264_nvenc（有 NVENC 时）")
    parser.add_argument("--camera-keys", default=None, help="逗号分隔；缺省用 HDF5 里的全部相机")
    parser.add_argument("--include-force", action="store_true", help="写入 observation.force")
    parser.add_argument("--force-key", default=DEFAULT_FORCE_KEY)
    parser.add_argument("--force-time-key", default=DEFAULT_FORCE_TIME_KEY)
    parser.add_argument("--include-depth", action="store_true",
                        help="写入 observation.depth（体积很大，默认关闭）")
    parser.add_argument("--depth-key", default=DEFAULT_DEPTH_KEY)
    parser.add_argument("--depth-scale", type=float, default=None,
                        help="depth 乘的系数；缺省读 HDF5 attr depth_scale_m")
    parser.add_argument("--max-episodes", type=int, default=None)
    parser.add_argument("--max-frames-per-episode", type=int, default=None)
    parser.add_argument("--skip-bad-files", action="store_true")
    parser.add_argument("--overwrite", action="store_true")
    parser.add_argument("--image-writer-threads", type=int, default=4)
    parser.add_argument("--image-writer-processes", type=int, default=0)
    parser.add_argument("--emit-manifest", type=Path, default=None,
                        help="写出 {'path','role'} 列表（路径相对数据集根）")
    parser.add_argument("--strict-platform-shape", dest="b_strict", action="store_true",
                        default=True, help="结构自检失败即非零退出（默认开启）")
    parser.add_argument("--no-strict-platform-shape", dest="b_strict", action="store_false")
    return parser.parse_args(v_argv)


def _collect_inputs(path_input: Path) -> List[Path]:
    if path_input.is_file():
        return [path_input]
    return sorted(path_input.glob("episode_*.hdf5"),
                  key=lambda p: (int(EPISODE_RE.match(p.name).group(1))
                                 if EPISODE_RE.match(p.name) else 10 ** 12, p.name))


def main(v_argv: Optional[Sequence[str]] = None) -> int:
    args = parse_args(v_argv)
    v_hdf5 = _collect_inputs(args.input)
    if not v_hdf5:
        raise FileNotFoundError(f"{args.input} 下没有 episode_*.hdf5")
    if args.max_episodes is not None:
        v_hdf5 = v_hdf5[: args.max_episodes]

    path_root = args.output_dir / args.repo_id
    if path_root.exists():
        if not args.overwrite:
            raise FileExistsError(f"输出已存在：{path_root}；加 --overwrite 覆盖")
        shutil.rmtree(path_root)

    # 用最后一条 episode 推断相机与特征形状（同一批数据应同构）。
    with h5py.File(v_hdf5[-1], "r") as handle_schema:
        # schema 探测同样不得读外链/外部数据集（build_features 会读第 0 帧像素）。
        assert_no_external_links(handle_schema)
        v_cameras = parse_camera_keys(args.camera_keys, handle_schema)
        js_features = build_features(
            handle_schema, v_cameras, b_include_force=args.include_force,
            str_force_key=args.force_key, b_include_depth=args.include_depth,
            str_depth_key=args.depth_key)

    dataset = create_dataset(
        str_repo_id=args.repo_id, path_root=path_root, str_robot_type=args.robot_type,
        n_fps=args.fps, js_features=js_features, str_vcodec=args.vcodec,
        n_image_writer_threads=args.image_writer_threads,
        n_image_writer_processes=args.image_writer_processes)

    print(f"input      : {args.input}")
    print(f"数据集根   : {path_root}")
    print(f"episodes   : {len(v_hdf5)}")
    print(f"cameras    : {v_cameras} → {[camera_feature_name(c) for c in v_cameras]}")
    print(f"force/depth: {args.include_force} / {args.include_depth}")
    print(f"vcodec/fps : {args.vcodec} / {args.fps}")

    n_converted = 0
    n_total_frames = 0
    for path_episode in v_hdf5:
        try:
            n_frames = convert_episode(
                dataset, path_episode, v_cameras=v_cameras, str_task=args.task, n_fps=args.fps,
                b_include_force=args.include_force, str_force_key=args.force_key,
                str_force_time_key=args.force_time_key, b_include_depth=args.include_depth,
                str_depth_key=args.depth_key, opt_depth_scale=args.depth_scale,
                opt_max_frames=args.max_frames_per_episode)
            n_converted += 1
            n_total_frames += n_frames
            print(f"  转换 {path_episode.name}: {n_frames} 帧")
        except Exception as exc:  # noqa: BLE001
            print(f"  失败 {path_episode}: {type(exc).__name__}: {exc}", file=sys.stderr)
            try:
                dataset.clear_episode_buffer(delete_images=True)
            except Exception:
                pass
            if not args.skip_bad_files:
                raise

    if hasattr(dataset, "finalize"):
        dataset.finalize()
    else:
        writer = getattr(dataset, "writer", None)
        if writer is not None and hasattr(writer, "close"):
            writer.close()

    path_info = path_root / k_info_suffix
    if not path_info.is_file():
        print(f"错误：转换后仍缺少 {path_info}", file=sys.stderr)
        return 1
    js_info = json.loads(path_info.read_text(encoding="utf-8"))
    v_files = sorted(str(p.relative_to(path_root)) for p in path_root.rglob("*") if p.is_file())
    print(f"数据集根下 {len(v_files)} 个文件，codebase_version="
          f"{js_info.get('codebase_version')!r}")

    v_issues = verify_platform_shape(path_root, js_info)
    if v_issues:
        print("平台结构自检未通过：", file=sys.stderr)
        for str_issue in v_issues:
            print(f"  - {str_issue}", file=sys.stderr)
        if args.b_strict:
            return 2
    else:
        print("平台结构自检通过（meta/info.json + episodes/data parquet + videos mp4）")

    if args.emit_manifest is not None:
        args.emit_manifest.parent.mkdir(parents=True, exist_ok=True)
        args.emit_manifest.write_text(
            json.dumps([{"path": p, "role": "raw"} for p in v_files],
                       ensure_ascii=False, indent=2), encoding="utf-8")
        print(f"已写出 raw 条目清单：{args.emit_manifest}（{len(v_files)} 条，相对数据集根）")

    print(f"完成：{n_converted} 个 episode、{n_total_frames} 帧 → {path_root}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
