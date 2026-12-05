"""HDF5（采集端录制）转 LeRobot v3 内转（阶段 0-1/0-5/0-6）。

- 契约：`docs/annotation-data-contract.md` §3.0/§4.0/§4.2/§4.3、
  `docs/superpowers/specs/2026-09-25-client-architecture-design.md` §3.3/§4.3。
- 平台结构硬要求（`src/common/annotation.cpp::detectLeRobotV3DatasetRoot`）：恰好一个
  `role=="raw"` 条目以 `meta/info.json` 结尾（其前缀即数据集根），所有 raw 条目都在该根
  下，且分别存在 `meta/episodes/**.parquet`、`data/**.parquet`、`videos/<相机键>/**.mp4`。
  因此内转产出的 LeRobot 文件必须打成 `role="raw"`。
- 帧时间轴必须来自原始数据（§4.2）：真实毫秒时间轴经 `hdf5_profile` 取出后换算成自起点
  计的整数微秒，并在 `add_frame` 之后逐帧改写 episode buffer 的 timestamp。
- LeRobot 0.6.x 自行按 `frame_index/fps` 计算时间戳且禁止调用方传入；私有字段不可用时抛
  阻断级错误，不静默落成 fps 网格。
- LeRobot 只在真正写数据集时才导入，纯逻辑（时间轴、映射、摘要、结构自检）可在没有
  LeRobot 的环境里被单测覆盖。
"""

from __future__ import annotations

import hashlib
import importlib
import inspect
import json
import re
import shutil
from pathlib import Path
from typing import Any, Dict, List, Optional, Sequence, Tuple

import numpy as np

from .hdf5_profile import (assert_no_external_links,
                           check_required_datasets,
                           check_stream_lengths, detect_recorder_profile, frame_time_ms,
                           frame_time_us, read_episode_metadata, split_state_16,
                           timeline_stats, validate_finite, validate_gripper_range)

k_converter_name = "hdf5-to-lerobot-v3"
k_converter_version = "1.0.0"
k_mapping_config_version = "1"

k_report_rel_path = "conversion/report.json"
k_hdf5_carry_prefix = "hdf5/"
k_info_rel_path = "meta/info.json"
k_robot_type_default = "dr02_pro"
k_video_files_size_mb = 1000
k_vcodec = "h264"

# 采集端相机名 → LeRobot 特征名（相机名与序列号硬编码在采集代码里，文件内不含相机身份）。
k_camera_features: Dict[str, str] = {
    "cam_d435": "observation.images.base_0_rgb",
    "cam_d405_left": "observation.images.left_wrist_0_rgb",
    "cam_d405_right": "observation.images.right_wrist_0_rgb",
}
k_episode_re = re.compile(r"episode[_-]?(\d+)", re.IGNORECASE)


class Hdf5ConversionError(RuntimeError):
    """内转的阻断级失败（§3.0）：不发布任何可标注版本。"""


# ---------------------------------------------------------------- 纯逻辑（可单测）


def find_hdf5_entries(v_entries: Sequence[Dict]) -> List[Dict]:
    """挑出输入版本里的 HDF5 归档文件（role=raw，.hdf5/.h5）。

    Args:
        v_entries: 输入版本条目。

    Returns:
        按路径排序的 HDF5 条目。
    """
    v_out: List[Dict] = []
    for js_entry in v_entries:
        str_path = str(js_entry.get("path") or "")
        if not str_path.lower().endswith((".hdf5", ".h5")):
            continue
        if str(js_entry.get("role") or "") != "raw":
            continue
        v_out.append(js_entry)
    return sorted(v_out, key=lambda item: str(item.get("path")))


def hdf5_episode_key(str_path: str) -> str:
    """由 HDF5 条目路径派生稳定的 episode 标识。

    Args:
        str_path: HDF5 条目路径。

    Returns:
        形如 `episode_<n>` 的标识；文件名里没有编号时退回文件名主干。

    Note:
        标识用于固定映射表，须与运行环境无关。
    """
    str_name = Path(str_path).name
    js_match = k_episode_re.search(str_name)
    if js_match:
        return f"episode_{js_match.group(1)}"
    return Path(str_name).stem


def build_episode_map(v_entries: Sequence[Dict],
                      js_parameters: Optional[Dict] = None) -> List[Dict[str, Any]]:
    """固定 HDF5 条目到 episode_index 的映射（0-5），重跑不得重新编号。

    Args:
        v_entries: 输入版本条目。
        js_parameters: 转换参数；`episode_map` 可显式给出映射。

    Returns:
        按 episode_index 升序的映射行，每行含 `path`、`hdf5_episode` 与 `episode_index`。

    Raises:
        Hdf5ConversionError: 没有 HDF5 条目、`episode_map` 结构非法、episode_index 重复，
            或编号不是从 0 起的连续整数（LeRobot v3 要求）。

    Note:
        `episode_map` 可为 `{path: index}` 或 `[{"path": ..., "episode_index": ...}]`；
        未给出时按路径排序顺序编号并记入报告。
    """
    v_hdf5 = find_hdf5_entries(v_entries)
    if not v_hdf5:
        raise Hdf5ConversionError("输入版本里没有 HDF5 归档文件（role=raw, .hdf5/.h5）")
    js_override = (js_parameters or {}).get("episode_map")
    map_override: Dict[str, int] = {}
    if isinstance(js_override, dict):
        map_override = {str(k): int(v) for k, v in js_override.items()}
    elif isinstance(js_override, list):
        for js_item in js_override:
            if isinstance(js_item, dict) and js_item.get("path") is not None:
                map_override[str(js_item["path"])] = int(js_item["episode_index"])
    elif js_override is not None:
        raise Hdf5ConversionError("episode_map 必须是 {path: index} 或 [{path, episode_index}]")

    v_map: List[Dict[str, Any]] = []
    v_used: List[int] = []
    for n_seq, js_entry in enumerate(v_hdf5):
        str_path = str(js_entry["path"])
        n_index = map_override.get(str_path, n_seq)
        if n_index in v_used:
            raise Hdf5ConversionError(f"episode_index 重复：{n_index}")
        v_used.append(n_index)
        v_map.append({"path": str_path, "hdf5_episode": hdf5_episode_key(str_path),
                      "episode_index": n_index})
    v_map.sort(key=lambda item: int(item["episode_index"]))
    for n_expect, js_item in enumerate(v_map):
        if int(js_item["episode_index"]) != n_expect:
            raise Hdf5ConversionError(
                "episode_index 必须是从 0 起的连续编号（LeRobot v3 要求），"
                f"实际 {[item['episode_index'] for item in v_map]}")
    return v_map


def camera_feature_name(str_camera: str) -> str:
    """取相机名对应的 LeRobot 特征名。

    Args:
        str_camera: 采集端相机名。

    Returns:
        映射表里的特征名；未登记的相机按 `<相机>_rgb` 拼接。

    Note:
        相机名与序列号硬编码在采集代码里，文件内不含相机身份。
    """
    return k_camera_features.get(str_camera, f"observation.images.{str_camera}_rgb")


def sha256_file(path_file: Path) -> str:
    """算文件字节的 SHA-256。

    Args:
        path_file: 文件路径。

    Returns:
        十六进制摘要；按 1 MiB 分块读，不整文件载入内存。
    """
    h_hash = hashlib.sha256()
    with open(path_file, "rb") as h_in:
        for by_chunk in iter(lambda: h_in.read(1 << 20), b""):
            h_hash.update(by_chunk)
    return h_hash.hexdigest()


def sha256_tree(path_root: Path) -> Tuple[str, List[Dict[str, Any]]]:
    """算产物目录的字节完整性摘要（`lerobot_digest`）。

    Args:
        path_root: 产物根目录。

    Returns:
        `(digest, files)`；`files` 每项含 `path`、`size` 与 `sha256`。

    Note:
        对 `(相对路径, 字节数, sha256)` 的规范序列做 SHA-256。§3.0 以规范化后的内容摘要
        判定可复现性，不要求编码容器里非语义元数据逐字节相同。
    """
    v_files: List[Dict[str, Any]] = []
    for path_file in sorted(p for p in path_root.rglob("*") if p.is_file()):
        str_rel = path_file.relative_to(path_root).as_posix()
        v_files.append({"path": str_rel, "size": path_file.stat().st_size,
                        "sha256": sha256_file(path_file)})
    str_canonical = json.dumps(v_files, ensure_ascii=False, separators=(",", ":"),
                               sort_keys=True)
    return hashlib.sha256(str_canonical.encode("utf-8")).hexdigest(), v_files


def _digest_parquet(path_file: Path) -> Dict[str, Any]:
    """取 parquet 的表内容素材：列名与按 frame_index 排序的行。

    Args:
        path_file: parquet 文件。

    Returns:
        `{kind, columns, rows}`；行内数值转 float，其余转字符串。
    """
    import pandas as pd  # 延迟导入：只有写/读数据集的环境才有 pandas

    df = pd.read_parquet(path_file)
    if "frame_index" in df.columns:
        df = df.sort_values("frame_index").reset_index(drop=True)
    v_rows = [[float(v) if isinstance(v, (int, float, np.floating)) else str(v) for v in row]
              for row in df.itertuples(index=False)]
    return {"kind": "parquet", "columns": [str(c) for c in df.columns], "rows": v_rows}


def _digest_video(path_file: Path) -> Dict[str, Any]:
    """取视频的语义摘要素材：编码、分辨率与帧数。

    Args:
        path_file: mp4 文件。

    Returns:
        `{kind, codec, width, height, nb_frames}`。
    """
    import subprocess

    res = subprocess.run(
        ["ffprobe", "-v", "error", "-select_streams", "v:0", "-show_entries",
         "stream=codec_name,width,height,nb_frames", "-of", "json", str(path_file)],
        capture_output=True, text=True, check=True)
    js_stream = (json.loads(res.stdout).get("streams") or [{}])[0]
    return {"kind": "video", "codec": js_stream.get("codec_name"),
            "width": int(js_stream.get("width") or 0), "height": int(js_stream.get("height") or 0),
            "nb_frames": int(js_stream.get("nb_frames") or 0)}


def content_digest_tree(path_root: Path) -> Tuple[str, List[Dict[str, Any]]]:
    """算规范化后的语义内容摘要（`lerobot_content_digest`，§3.0 的可复现性口径）。

    Args:
        path_root: 产物根目录。

    Returns:
        `(digest, items)`；`items` 为参与摘要的逐文件素材。

    Note:
        - 参与：parquet 的表内容（按 frame_index 排序）、JSON 的规范 JSON、视频的
          `(codec, width, height, nb_frames)`。
        - 不参与：文件字节、容器非语义元数据、编码时间基与 mtime。
        - 因此同一输入与配置重跑应得到相同摘要；`sha256_tree` 这类字节完整性摘要允许因
          编码器线程或时间基而不同。
    """
    v_items: List[Dict[str, Any]] = []
    for path_file in sorted(p for p in path_root.rglob("*") if p.is_file()):
        str_rel = path_file.relative_to(path_root).as_posix()
        if str_rel == k_report_rel_path:
            continue
        if path_file.suffix == ".json":
            v_items.append({"path": str_rel, "kind": "json",
                            "value": json.loads(path_file.read_text(encoding="utf-8"))})
        elif path_file.suffix == ".parquet":
            v_items.append(dict(_digest_parquet(path_file), path=str_rel))
        elif path_file.suffix == ".mp4":
            v_items.append(dict(_digest_video(path_file), path=str_rel))
        else:
            v_items.append({"path": str_rel, "kind": "other",
                            "value": hashlib.sha256(path_file.read_bytes()).hexdigest()})
    str_canonical = json.dumps(v_items, ensure_ascii=False, separators=(",", ":"), sort_keys=True)
    return hashlib.sha256(str_canonical.encode("utf-8")).hexdigest(), v_items


def verify_platform_shape(path_root: Path) -> List[str]:
    """镜像 `detectLeRobotV3DatasetRoot` 的结构要求，产出前自检。

    Args:
        path_root: 产物根目录。

    Returns:
        问题列表；空列表表示结构满足平台要求。
    """
    v_problems: List[str] = []
    path_info = path_root / k_info_rel_path
    if not path_info.is_file():
        v_problems.append(f"缺少 {k_info_rel_path}")
    if not list((path_root / "meta" / "episodes").rglob("*.parquet")):
        v_problems.append("缺少 meta/episodes/**.parquet（v3 需要元数据分片）")
    if not list((path_root / "data").rglob("*.parquet")):
        v_problems.append("缺少 data/**.parquet")
    v_videos = list((path_root / "videos").rglob("*.mp4"))
    if not v_videos:
        v_problems.append("缺少 videos/<相机键>/**.mp4")
    for path_video in v_videos:
        str_rel = path_video.relative_to(path_root / "videos").as_posix()
        str_camera = str_rel.split("/", 1)[0]
        if not re.fullmatch(r"[A-Za-z0-9_.\-]+", str_camera):
            v_problems.append(f"非法相机键：{str_camera}")
    if path_info.is_file():
        try:
            js_info = json.loads(path_info.read_text(encoding="utf-8"))
        except ValueError as exc:
            v_problems.append(f"{k_info_rel_path} 不是合法 JSON：{exc}")
            return v_problems
        str_codebase = str(js_info.get("codebase_version") or "")
        if not str_codebase.startswith("v3"):
            v_problems.append(f"codebase_version 必须以 v3 开头，实际 {str_codebase!r}")
    return v_problems


def collect_output_entries(path_root: Path) -> List[Dict[str, Any]]:
    """把产物目录打成转化条目。

    Args:
        path_root: 产物根目录。

    Returns:
        条目列表：LeRobot 文件 role=raw，报告 role=auxiliary。
    """
    v_entries: List[Dict[str, Any]] = []
    for path_file in sorted(p for p in path_root.rglob("*") if p.is_file()):
        str_rel = path_file.relative_to(path_root).as_posix()
        str_role = "auxiliary" if str_rel == k_report_rel_path else "raw"
        v_entries.append({"path": str_rel, "role": str_role, "source": "converted",
                          "local_path": path_file})
    return v_entries


# ---------------------------------------------------------------- HDF5 读取（沿用工具口径）


def _load_rgb_frame(handle, str_camera: str, n_frame: int) -> np.ndarray:
    """读第 n 帧 RGB。

    Args:
        handle: 文件对象。
        str_camera: 相机键。
        n_frame: 帧序号。

    Returns:
        `(H, W, 3)` 的 uint8 RGB 数组。

    Raises:
        Hdf5ConversionError: 缺 Pillow、JPEG 长度非法，或帧形状不受支持。

    Note:
        采集端存定长 uint8 JPEG 缓冲，真实长度在 `{cam}_len`；长度非法时不截断猜测。
    """
    try:
        from PIL import Image  # 延迟导入：纯逻辑与结构自检不需要 Pillow
    except ImportError as exc:  # 缺依赖必须可定位，不能抛裸 ImportError
        raise Hdf5ConversionError(
            "缺少 Pillow（RGB 帧解码依赖）：请在装有 LeRobot 依赖的 python 下运行 Worker") from exc

    str_image_key = f"observations/images/{str_camera}"
    str_len_key = f"{str_image_key}_len"
    if str_len_key in handle:
        arr_padded = handle[str_image_key][n_frame]
        n_valid = int(handle[str_len_key][n_frame])
        if n_valid <= 0 or n_valid > arr_padded.shape[0]:
            raise Hdf5ConversionError(
                f"JPEG 长度非法：camera={str_camera} frame={n_frame} len={n_valid}")
        import io

        with Image.open(io.BytesIO(arr_padded[:n_valid].tobytes())) as image:
            return np.asarray(image.convert("RGB"), dtype=np.uint8)
    arr_frame = np.asarray(handle[str_image_key][n_frame])
    if arr_frame.ndim == 3 and arr_frame.shape[-1] == 3:
        return arr_frame.astype(np.uint8, copy=False)
    raise Hdf5ConversionError(f"不支持的 RGB 帧形状 {str_camera}: {arr_frame.shape}")


def available_cameras(handle) -> List[str]:
    """列出可用的相机键，排除 `_len` 辅助数据集。

    Args:
        handle: 文件对象。

    Returns:
        相机键列表，已排序。
    """
    group = handle["observations/images"]
    return sorted(k for k in group.keys() if not k.endswith("_len"))


def resolve_cameras(handle, js_parameters: Dict) -> List[str]:
    """按任务参数挑选相机，并校验请求的相机都存在。

    Args:
        handle: 文件对象。
        js_parameters: 转换参数；`cameras` 为逗号分隔的相机键。

    Returns:
        选中的相机键；未指定时返回全部可用相机。

    Raises:
        Hdf5ConversionError: 请求了不存在的相机。
    """
    v_available = available_cameras(handle)
    str_raw = (js_parameters or {}).get("cameras")
    if str_raw:
        v_wanted = [x.strip() for x in str(str_raw).split(",") if x.strip()]
        v_missing = [c for c in v_wanted if c not in v_available]
        if v_missing:
            raise Hdf5ConversionError(f"请求的相机不存在：{v_missing}；可用 {v_available}")
        return v_wanted
    return v_available


# ---------------------------------------------------------------- 数据集写入


def _import_lerobot_dataset():
    """延迟导入 LeRobot 的写入口（不同版本模块路径不同）。

    Returns:
        `LeRobotDataset` 类。

    Raises:
        Hdf5ConversionError: 未安装 LeRobot 或版本过低（需 >= 0.6）。
    """
    try:
        try:
            module = importlib.import_module("lerobot.datasets.lerobot_dataset")
        except ModuleNotFoundError:  # 兼容旧包路径
            module = importlib.import_module("lerobot.common.datasets.lerobot_dataset")
    except ImportError as exc:  # 缺依赖必须可定位
        raise Hdf5ConversionError(
            "缺少 LeRobot（数据集写入依赖，需 >=0.6）：请在装有 LeRobot 的 python 下运行 "
            "Worker（本机 ~/opt/lerobot-venv）") from exc
    return module.LeRobotDataset


def _lerobot_version() -> str:
    """取 LeRobot 版本号，供转换报告记录。

    Returns:
        版本字符串；未安装或读取失败时返回 `unknown`。
    """
    try:
        import lerobot  # noqa: PLC0415

        return str(getattr(lerobot, "__version__", "unknown"))
    except Exception:  # noqa: BLE001
        return "unknown"


def _create_dataset(*, str_repo_id: str, path_root: Path, str_robot_type: str, n_fps: int,
                    js_features: Dict[str, Dict[str, Any]]):
    """创建 LeRobot 数据集，适配不同版本的 create 签名。

    Args:
        str_repo_id: 数据集标识。
        path_root: 输出根目录。
        str_robot_type: 机器人型号。
        n_fps: 整数帧率。
        js_features: 特征定义。

    Returns:
        LeRobotDataset 实例。

    Note:
        0.6.x 的编码器由配置对象给出（默认 AV1），预览链路按 H.264 转码；只传 create
        签名里存在的参数，避免版本差异直接报错。视频切分阈值不写 0：0.6.x 读回时要求
        该值必须为正数。
    """
    LeRobotDataset = _import_lerobot_dataset()
    js_kwargs: Dict[str, Any] = {
        "repo_id": str_repo_id, "root": path_root, "robot_type": str_robot_type,
        "fps": n_fps, "features": js_features, "use_videos": True,
        # 视频切分阈值给足余量；不要写 0（0.6.x 读回时校验必须为正数）。
        "video_files_size_in_mb": k_video_files_size_mb,
        "image_writer_threads": 0, "image_writer_processes": 0, "vcodec": k_vcodec,
    }
    try:  # 0.6.x：编码器由配置对象给出，默认 AV1（预览链路按 H.264 转码）
        from lerobot.configs.video import RGBEncoderConfig  # noqa: PLC0415

        signature = inspect.signature(LeRobotDataset.create)
        if "rgb_encoder" in signature.parameters and "vcodec" not in signature.parameters:
            js_kwargs.pop("vcodec", None)
            js_kwargs["rgb_encoder"] = RGBEncoderConfig(vcodec=k_vcodec, pix_fmt="yuv420p")
    except Exception:  # noqa: BLE001  旧版没有该配置模块
        pass
    signature = inspect.signature(LeRobotDataset.create)
    js_kwargs = {k: v for k, v in js_kwargs.items() if k in signature.parameters}
    return LeRobotDataset.create(**js_kwargs)


def _overwrite_last_timestamp(dataset, f_timestamp_s: float) -> bool:
    """把刚加入的那帧时间戳改写为真实值（0-3）。

    Args:
        dataset: LeRobotDataset 实例。
        f_timestamp_s: 真实时间戳（秒）。

    Returns:
        True 表示改写成功；buffer 不可用时返回 False，由调用方抛阻断级错误。
    """
    writer = getattr(dataset, "writer", None)
    buffer = getattr(writer, "episode_buffer", None)
    if not isinstance(buffer, dict):
        return False
    v_ts = buffer.get("timestamp")
    if not isinstance(v_ts, list) or not v_ts:
        return False
    v_ts[-1] = float(f_timestamp_s)
    return True


def instruction_source_label(str_task: Optional[str]) -> Optional[str]:
    """取任务文本的来源标签。

    Args:
        str_task: 任务文本。

    Returns:
        `task_parameters`；文本为空时返回 None。

    Note:
        文本取自转换任务的 parameters，不是工位 sidecar，来源标记不能写成 sidecar。
    """
    return "task_parameters" if str_task else None


def build_features(handle, v_cameras: Sequence[str], *, b_include_force: bool,
                   b_include_depth: bool, str_depth_key: str) -> Dict[str, Dict[str, Any]]:
    """按相机与可选流构造 LeRobot 特征定义。

    Args:
        handle: 文件对象，用于取首帧形状与深度形状。
        v_cameras: 相机键。
        b_include_force: 是否包含力数据。
        b_include_depth: 是否包含深度。
        str_depth_key: 深度数据集路径。

    Returns:
        特征名到定义（dtype、shape、names）的字典。
    """
    js_features: Dict[str, Dict[str, Any]] = {}
    for str_camera in v_cameras:
        arr = _load_rgb_frame(handle, str_camera, 0)
        js_features[camera_feature_name(str_camera)] = {
            "dtype": "video", "shape": tuple(int(x) for x in arr.shape),
            "names": ["height", "width", "channel"]}
    js_features["observation.state"] = {"dtype": "float32", "shape": (16,), "names": ["state"]}
    js_features["action"] = {"dtype": "float32", "shape": (16,), "names": ["action"]}
    if b_include_force:
        js_features["observation.force"] = {"dtype": "float32", "shape": (6,),
                                            "names": ["force"]}
    if b_include_depth:
        arr_shape = tuple(int(x) for x in handle[str_depth_key].shape[1:])
        js_features["observation.depth"] = {
            "dtype": "float32", "shape": arr_shape,
            "names": ["height", "width"] if len(arr_shape) == 2 else None}
    return js_features


def _force_per_frame(handle, n_frames: int, arr_ms: np.ndarray,
                     b_include_force: bool) -> Optional[np.ndarray]:
    """把力数据按真实时间轴对齐到帧。

    Args:
        handle: 文件对象。
        n_frames: 帧数。
        arr_ms: 帧时间轴（毫秒）。
        b_include_force: 是否包含力数据；False 时直接返回 None。

    Returns:
        `(n_frames, 6)` 的 float32 数组；不含力数据时为 None。

    Raises:
        Hdf5ConversionError: 请求力数据但文件里没有，或力采样缺少 time_ms。

    Note:
        优先用逐帧匹配值；否则按 100 Hz 时间戳取最近邻，用真实时间轴对齐而不是按帧序号。
    """
    if not b_include_force:
        return None
    if "observations/force_sensor" in handle:
        return np.asarray(handle["observations/force_sensor"][:n_frames, :6], dtype=np.float32)
    if "force_sensor_100hz/data" not in handle:
        raise Hdf5ConversionError("请求包含力数据，但文件里没有力传感器")
    arr_values = np.asarray(handle["force_sensor_100hz/data"], dtype=np.float64)
    arr_src_ms = (np.asarray(handle["force_sensor_100hz/time_ms"], dtype=np.float64)
                  if "force_sensor_100hz/time_ms" in handle else None)
    if arr_src_ms is None or arr_src_ms.shape[0] != arr_values.shape[0]:
        raise Hdf5ConversionError("力采样缺少 time_ms，无法按真实时间轴对齐")
    n_src = int(arr_values.shape[0])
    n_next = np.clip(np.searchsorted(arr_src_ms, arr_ms), 0, n_src - 1)
    n_prev = np.clip(n_next - 1, 0, n_src - 1)
    b_take_prev = np.abs(arr_src_ms[n_prev] - arr_ms) <= np.abs(arr_src_ms[n_next] - arr_ms)
    n_index = np.where(b_take_prev, n_prev, n_next)
    return arr_values[n_index][:, :6].astype(np.float32)


# ---------------------------------------------------------------- 内转主流程


def convert_hdf5_to_lerobot_v3(path_input_dir: Path, path_output_dir: Path,
                               js_parameters: Optional[Dict] = None,
                               v_entries: Optional[Sequence[Dict]] = None,
                               path_hdf5: Optional[Path] = None) -> Dict[str, Any]:
    """把单个 HDF5 录制成 LeRobot v3 数据集，返回报告字典。

    Args:
        path_input_dir: 输入目录。
        path_output_dir: 输出目录。
        js_parameters: 转换参数，含 cameras、task、episode_map 等。
        v_entries: 输入版本条目；`path_hdf5` 为 None 时用于定位唯一 HDF5。
        path_hdf5: 直接指定 HDF5 路径；None 时从 v_entries 解析。

    Returns:
        报告字典，同时写入 `conversion/report.json`。

    Raises:
        Hdf5ConversionError: 输入不是单个 HDF5、产物结构不符、无法写入真实时间戳，或
            力数据帧数不一致。
        Hdf5ProfileError: 采集端 schema 不合法（缺流、长度不一致、含外链等）。

    Note:
        阻断级问题必须让调用方把任务置为 FAILED，且不发布任何可标注版本。
    """
    import h5py  # 延迟导入：纯逻辑单测不需要 h5py

    js_params = dict(js_parameters or {})
    if path_hdf5 is None:
        v_hdf5 = find_hdf5_entries(list(v_entries or []))
        if len(v_hdf5) != 1:
            raise Hdf5ConversionError(
                f"本转换器一次只处理一个 HDF5（实际 {len(v_hdf5)} 个）："
                f"{[e.get('path') for e in v_hdf5]}")
        path_hdf5 = path_input_dir / str(v_hdf5[0]["path"])

    str_digest_hdf5 = sha256_file(path_hdf5)
    v_warnings: List[str] = []
    with h5py.File(path_hdf5, "r") as handle:
        # 在读任何数据之前拒绝外链/软链/VDS/external dataset，避免把 Worker 主机
        # 上的任意文件字节当作帧数据写进可发布的派生包。
        assert_no_external_links(handle)
        str_profile, str_profile_source = detect_recorder_profile(handle)
        v_warnings += check_required_datasets(handle, str_profile)
        n_frames, v_len_warnings = check_stream_lengths(handle)
        v_warnings += v_len_warnings
        arr_ms, js_time_prov = frame_time_ms(handle, str_profile, n_frames)
        arr_us = frame_time_us(arr_ms)
        js_meta = read_episode_metadata(handle)
        f_fps = float(js_meta.get("fps") or 30.0)
        js_stats = timeline_stats(arr_ms, f_fps)
        v_warnings += list(js_time_prov.get("warnings") or [])

        v_cameras = resolve_cameras(handle, js_params)
        b_include_force = bool(js_params.get("include_force", "force_sensor_100hz/data" in handle))
        b_include_depth = bool(js_params.get("include_depth", False))
        str_depth_key = str(js_params.get("depth_key", "observations/depths/cam_d435"))

        arr_qpos = np.asarray(handle["observations/qpos"][:n_frames, :16], dtype=np.float32)
        arr_actions = np.asarray(handle["actions"][:n_frames, :16], dtype=np.float32)
        # 非有限值（NaN/Inf）在此阻断：范围检查只覆盖夹爪两路，手臂关节 NaN 同样
        # 不可解释，会流进产物并被 QC 当满分。
        validate_finite(arr_qpos, "observations/qpos")
        validate_finite(arr_actions, "actions")
        js_split_qpos = split_state_16(arr_qpos.astype(np.float64))
        v_warnings += validate_gripper_range(js_split_qpos, "qpos")
        js_split_action = split_state_16(arr_actions.astype(np.float64))
        v_warnings += validate_gripper_range(js_split_action, "action")
        arr_force = _force_per_frame(handle, n_frames, arr_ms, b_include_force)
        if arr_force is not None and arr_force.shape[0] != n_frames:
            raise Hdf5ConversionError("力数据帧数与图像/状态不一致")

        js_features = build_features(handle, v_cameras, b_include_force=b_include_force,
                                     b_include_depth=b_include_depth,
                                     str_depth_key=str_depth_key)

        str_task = str(js_params.get("task") or "")
        if not str_task:
            v_warnings.append("未提供任务文本，`instruction` 留空占位（R23 提示级，不阻断）")

        dataset = _create_dataset(str_repo_id=str(js_params.get("repo_id")
                                                 or f"hdf5-{hdf5_episode_key(path_hdf5.name)}"),
                                  path_root=path_output_dir,
                                  str_robot_type=str(js_params.get("robot_type")
                                                     or k_robot_type_default),
                                  n_fps=int(round(f_fps)), js_features=js_features)
        b_timestamp_written = True
        for n_index in range(n_frames):
            js_frame: Dict[str, Any] = {
                "task": str_task,
                "observation.state": arr_qpos[n_index],
                "action": arr_actions[n_index],
            }
            for str_camera in v_cameras:
                js_frame[camera_feature_name(str_camera)] = _load_rgb_frame(handle, str_camera,
                                                                            n_index)
            if arr_force is not None:
                js_frame["observation.force"] = arr_force[n_index]
            if b_include_depth:
                f_scale = float(handle[str_depth_key].attrs.get("depth_scale_m", 1.0))
                js_frame["observation.depth"] = (
                    np.asarray(handle[str_depth_key][n_index], dtype=np.float32) * f_scale)
            dataset.add_frame(js_frame)
            if not _overwrite_last_timestamp(dataset, float(arr_us[n_index]) / 1e6):
                b_timestamp_written = False
        dataset.save_episode()
        # LeRobot 在 finalize（或 writer.close）时才写出 meta/episodes/ 与 stats.json；
        # 不调用就会得到缺 meta/episodes/.parquet 的树，平台 detectLeRobotV3DatasetRoot 直接拒。
        if hasattr(dataset, "finalize"):
            dataset.finalize()
        else:
            writer = getattr(dataset, "writer", None)
            if writer is not None and hasattr(writer, "close"):
                writer.close()
        # 图像编码中间目录（videos 才是正式产物）：不进派生包，避免把临时帧当数据发布。
        path_images = path_output_dir / "images"
        if path_images.is_dir():
            shutil.rmtree(path_images)
        if not b_timestamp_written:
            raise Hdf5ConversionError(
                "当前 LeRobot 版本无法写入真实帧时间戳（writer.episode_buffer 不可用）；"
                "拒绝发布按 fps 网格重建时间轴的数据（§4.2）")

    v_problems = verify_platform_shape(path_output_dir)
    if v_problems:
        raise Hdf5ConversionError("产物结构不符合平台要求：" + "；".join(v_problems))

    str_digest_lerobot, v_files = sha256_tree(path_output_dir)
    str_digest_content, v_content = content_digest_tree(path_output_dir)
    js_report: Dict[str, Any] = {
        "converter": {"name": k_converter_name, "version": k_converter_version,
                      "lerobot_version": _lerobot_version()},
        "source": {"hdf5_path": path_hdf5.name if path_hdf5.parent == path_input_dir
                   else str(path_hdf5), "hdf5_digest": str_digest_hdf5,
                   "hdf5_size": path_hdf5.stat().st_size},
        "provenance": {
            "hdf5_digest": str_digest_hdf5,
            # 字节完整性摘要（编码容器逐字节）与语义内容摘要（跨重跑稳定）分列，§3.0
            "lerobot_digest": str_digest_lerobot,
            "lerobot_content_digest": str_digest_content,
            "recorder_profile": str_profile,
            "profile_source": str_profile_source,
            "mapping_config_version": k_mapping_config_version,
            "time_axis": dict(js_time_prov, stats=js_stats, frame_time_us=arr_us.tolist()),
            "episode_map": build_episode_map(v_entries or [], js_params) if v_entries
            else [{"hdf5_episode": hdf5_episode_key(path_hdf5.name), "episode_index": 0}],
            "camera_features": {c: camera_feature_name(c) for c in v_cameras},
            "features": {k: {"dtype": v.get("dtype"), "shape": list(v.get("shape") or [])}
                         for k, v in js_features.items()},
            "fps": f_fps,
            "robot_type": str(js_params.get("robot_type") or k_robot_type_default),
            "task_text": str_task or None,
            # 来源审计：任务文本来自转换任务的 parameters（`params.task`），
            # 不是工位 sidecar；谎报来源会让"指令从哪来"的追查失真。接入 sidecar 解析后
            # 再按实际来源标记（sidecar 存在时应为 `station_sidecar`）。
            "instruction_source": instruction_source_label(str_task),
            "include_force": b_include_force,
            "include_depth": b_include_depth,
            "records": js_meta,
        },
        "outputs": v_files,
        "content_items": len(v_content),
        "warnings": v_warnings,
    }
    path_report = path_output_dir / k_report_rel_path
    path_report.parent.mkdir(parents=True, exist_ok=True)
    path_report.write_text(json.dumps(js_report, ensure_ascii=False, indent=1),
                           encoding="utf-8")
    return js_report
