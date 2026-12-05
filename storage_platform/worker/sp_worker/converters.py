"""转换器插件接口与内置转换器（SP-CLIENT-ARCH-001 阶段 4）。

- 插件约定：实现 `convert(input_entries, input_dir, output_dir, parameters)`，返回输出
  条目列表。可选实现 `required_input_paths(entries, parameters)` 声明只下载哪些输入；
  需要按集精确下载时再实现 `initial_input_paths` 与 `plan_inputs`（契约见
  docs/ai-annotation-qc-input-plan.md）。
- 条目形态：

    {"path": 相对路径, "role": raw|annotation|auxiliary,
     "source": "converted"|"carry",
     "local_path": 转换产物本地路径（converted 必填；carry 无需）,
     "blob_id": 复用输入 Blob（carry 必填）}

- carry 条目直接引用输入版本的 Blob：同一 Blob 可被多包多路径引用，不复制字节。
  converted 条目由 Worker 上传后回填 blob_id/size/sha256。
- 发布要求至少一个 raw（§4.3/§7.1）：内置转换器通过 carry 输入包的 raw 文件满足；
  没有 raw 可携带时插件应抛 ConverterError。
- 转换器在子进程内运行，返回值按不可信输入处理：路径只能是 output 工作目录内的普通
  文件，carry 的 Blob 身份必须与源 Manifest 一致。
- 失败一律抛 ConverterError，任务以明确原因 FAILED，不发布任何版本（§3.0）。
"""

from __future__ import annotations

import hashlib
import json
import importlib.util
import math
import os
import re
import shutil
import statistics
import subprocess
from pathlib import Path
from typing import Any, Callable, Dict, List, Optional, Sequence, Set, Tuple
from .hdf5_lerobot import (Hdf5ConversionError, collect_output_entries,
                           convert_hdf5_to_lerobot_v3, find_hdf5_entries, k_hdf5_carry_prefix, k_report_rel_path)
from .hdf5_profile import Hdf5ProfileError

# LeRobot v3 预览产物的固定命名空间（docs/lerobot-annotation-design.md §3.2）。
k_preview_index_path = "previews/index.json"
k_preview_index_schema_version = 1
# 需要的 raw 元数据/数据/视频前缀（只下载这些，§3.2 选择性下载）。
# 必须整体带上 `meta/`：LeRobot 的 `LeRobotDatasetMetadata._load_metadata()` 除
# `meta/info.json` 还要读 `meta/tasks.parquet` 与 `meta/stats.json` 才能本地打开数据集；
# 缺任一个都会回退到 HuggingFace Hub 拉 `meta/`，离线或内网环境直接 SSL 失败，整个标注
# 准备任务被标 FAILED（只下 info.json + episodes 时即如此）。
k_lerobot_required_prefixes = ("meta/", "data/", "videos/")
# 预览索引单次读取/提交上限：服务端按 ANNOTATION_PREVIEW_INDEX_MAX_BYTES
# 在读取前比大小，生成侧用同名语义的 SP_PREVIEW_INDEX_MAX_BYTES 把关，避免产出服务端
# 必然拒绝（或被读爆内存）的索引。默认 8 MiB，与服务端默认值一致。
k_preview_index_default_max_bytes = 8 * 1024 * 1024
# 线上反馈首个 raw 发布时保留的唯一辅助证据路径；与 sp_admin.feedback 的常量一致。
# 只作为 producer 声明的不可变辅助条目携带，不据此生成任务文本、训练准入或服务状态。
k_source_metadata_path = "online-feedback/source.json"
k_source_metadata_schema_version = 1
k_source_metadata_max_bytes = 8 * 1024 * 1024
k_online_feedback_marker_key = "online_feedback_source"
k_online_feedback_marker_schema_version = 1
# P0 历史 raw 包也有 kind/episode/raw_sha 标签；只有额外 schema 标签才代表侧车格式。
k_online_feedback_source_schema_tag = "online_feedback_source_schema"
k_online_feedback_source_schema_tag_value = "1"
k_re_sha256 = re.compile(r"[0-9a-f]{64}")


def _find_carry_source(v_entries: Sequence[Dict], js_item: Dict) -> Dict:
    """把 carry 条目回指到输入 Manifest 条目。

    Args:
        v_entries: 输入版本的 Manifest 条目。
        js_item: 转换器返回的 carry 条目。

    Returns:
        对应的输入条目。

    Raises:
        ConverterError: 两个键都定位不到。

    Note:
        carry 路径可能被转换器改写成 `hdf5/{basename}`（原路径可能是 `episode_386.hdf5`
        或 `raw/ep.hdf5`），不能用改写后的 path 比对输入。`source_path` 优先，其次
        `blob_id`（carry 复用源 Blob，必然一致）。找不到时报明确错误，不让裸
        `StopIteration` 冒到任务错误里。
    """
    str_source_path = str(js_item.get("source_path") or "")
    str_blob_id = str(js_item.get("blob_id") or "")
    for js_entry in v_entries:
        if str_source_path and str(js_entry.get("path")) == str_source_path:
            return js_entry
    if str_blob_id:
        for js_entry in v_entries:
            if str(js_entry.get("blob_id")) == str_blob_id:
                return js_entry
    raise ConverterError(
        f"carry 条目 {js_item.get('path')} 无法在输入 Manifest 中定位"
        f"（source_path={str_source_path or '-'} blob_id={str_blob_id or '-'}）")



def preview_index_max_bytes() -> int:
    """预览索引的字节上限，读 `SP_PREVIEW_INDEX_MAX_BYTES`。

    Returns:
        上限（字节）；未设置时用 8 MiB 默认值。

    Raises:
        ConverterError: 取值不是整数或不是正整数。

    Note:
        非法值必须显式失败，不能静默退回默认值：否则生成侧放宽上限、服务端仍会拒绝，
        失败点被推到任务后段。
    """
    str_raw = os.environ.get("SP_PREVIEW_INDEX_MAX_BYTES", "").strip()
    if not str_raw:
        return k_preview_index_default_max_bytes
    try:
        n_bytes = int(str_raw)
    except ValueError as exc:
        raise ConverterError("SP_PREVIEW_INDEX_MAX_BYTES 不是整数：" + str_raw) from exc
    if n_bytes <= 0:
        raise ConverterError("SP_PREVIEW_INDEX_MAX_BYTES 必须为正整数：" + str_raw)
    return n_bytes


def encode_preview_index(js_index: dict, n_max_bytes=None) -> str:
    """序列化为紧凑 JSON 并校验字节数。

    Args:
        js_index: 预览索引对象。
        n_max_bytes: 上限（字节）；None 时读 `preview_index_max_bytes()`。

    Returns:
        紧凑 JSON 文本（无多余空白，保留非 ASCII 字符）。

    Raises:
        ConverterError: 序列化结果超过上限。

    Note:
        索引在服务端能力查询、草稿与媒体等热路径上必须整读整解析，所以生成侧就限大小：
        超限直接失败。默认值 8 MiB 与服务端 `ANNOTATION_PREVIEW_INDEX_MAX_BYTES` 一致。
    """
    if n_max_bytes is None:
        n_max_bytes = preview_index_max_bytes()
    str_json = json.dumps(js_index, ensure_ascii=False, separators=(",", ":"))
    n_bytes = len(str_json.encode("utf-8"))
    if n_bytes > n_max_bytes:
        raise ConverterError("预览索引超出上限：" + str(n_bytes) + " 字节 > " + str(n_max_bytes) + " 字节")
    return str_json

class ConverterError(RuntimeError):
    """转换失败：任务以明确原因标记 FAILED（§7），不发布任何版本。"""


class Converter:
    """转换器基类：定义名字、版本与唯一的转换入口。"""

    name: str = ""
    version: str = ""

    def convert(self, v_entries: List[Dict], path_input_dir: Path, path_output_dir: Path,
                js_parameters: Dict) -> List[Dict]:
        """把输入版本转成输出条目列表；子类必须实现。

        Args:
            v_entries: 输入 Manifest 条目。
            path_input_dir: 已下载输入的根目录。
            path_output_dir: 产物写出的根目录。
            js_parameters: 任务参数（含来源绑定）。

        Returns:
            输出条目列表，形态见模块文档。

        Raises:
            NotImplementedError: 基类未实现。
        """
        raise NotImplementedError

    def initial_input_paths(self, v_entries: List[Dict],
                            js_parameters: Dict) -> Optional[List[str]]:
        """两阶段下载的 phase-A 路径；None 表示沿用 `required_input_paths`。

        Args:
            v_entries: 输入 Manifest 条目。
            js_parameters: 任务参数（含唯一目标 episode）。

        Returns:
            第一阶段需要下载的路径；None 表示转换器不区分阶段。

        Note:
            只在任务冻结新版质检模式时生效：实现本方法的转换器必须同时保证
            `plan_inputs` 能补齐其余输入，否则执行阶段会缺文件。
        """
        return None

    def plan_inputs(self, v_entries: List[Dict], js_parameters: Dict,
                    path_input_dir: Path) -> Dict:
        """按 phase-A 已下载内容规划第二阶段输入；契约见
        docs/ai-annotation-qc-input-plan.md。

        Args:
            v_entries: 输入 Manifest 条目（含 size/sha256）。
            js_parameters: 任务参数；读冻结配置与唯一目标 episode。
            path_input_dir: phase-A 下载后的输入根目录。

        Returns:
            `{episode_index, items, insufficient}`。

        Raises:
            NotImplementedError: 转换器不支持逐集规划。
        """
        raise NotImplementedError



class JsonlCompactConverter(Converter):
    """把 `.jsonl` 输入压成紧凑 JSON，作为最小可用的转换器示例。

    - 逐行解析后重新序列化（去空白、保持 UTF-8、行尾统一为 `\\n`）。
    - 非 `.jsonl` 条目按原 Blob 携带，不复制字节。
    - 输入没有 raw 条目时无法发布；没有可转换行时同样失败，不产出空包。
    """

    name = "jsonl-compact"
    version = "1.0.0"

    def convert(self, v_entries: List[Dict], path_input_dir: Path, path_output_dir: Path,
                js_parameters: Dict) -> List[Dict]:
        """逐条转换或携带，返回输出条目列表。

        Args:
            v_entries: 输入 Manifest 条目。
            path_input_dir: 输入根目录。
            path_output_dir: 产物根目录；目录按需创建。
            js_parameters: 本转换器不读参数。

        Returns:
            输出条目列表；`.jsonl` 为 converted，其余为 carry。

        Raises:
            ConverterError: 某行不是合法 JSON、没有可转换的 `.jsonl`，或输出里没有 raw。
        """
        v_output: List[Dict] = []
        n_converted = 0
        for js_entry in v_entries:
            str_path = str(js_entry["path"])
            str_role = str(js_entry.get("role") or "auxiliary")
            if not str_path.endswith(".jsonl"):
                v_output.append({"path": str_path, "role": str_role, "source": "carry",
                                 "blob_id": str(js_entry["blob_id"]),
                                 "source_path": str_path})
                continue
            path_src = path_input_dir / str_path
            path_dst = path_output_dir / str_path
            path_dst.parent.mkdir(parents=True, exist_ok=True)
            with open(path_src, "r", encoding="utf-8") as h_in, \
                    open(path_dst, "w", encoding="utf-8", newline="\n") as h_out:
                for str_line in h_in:
                    str_line = str_line.strip()
                    if not str_line:
                        continue
                    try:
                        js_value = json.loads(str_line)
                    except ValueError as exc:
                        raise ConverterError(f"{str_path} 存在非法 JSON 行：{exc}") from exc
                    h_out.write(json.dumps(js_value, ensure_ascii=False,
                                           separators=(",", ":")) + "\n")
            v_output.append({"path": str_path, "role": str_role, "source": "converted",
                             "local_path": path_dst})
            n_converted += 1
        if n_converted == 0:
            raise ConverterError("输入版本没有 .jsonl 文件，jsonl-compact 无事可做")
        if not any(item["role"] == "raw" for item in v_output):
            raise ConverterError("输出 Manifest 至少需要一个 raw 条目（输入缺少 raw）")
        return v_output


def _camera_key(str_camera: str) -> str:
    """把相机名映射成文件名安全、稳定的标识（§3.2）。

    Args:
        str_camera: info.json 里的相机键。

    Returns:
        字母数字与 `_` / `-` 原样保留，其余字符替换为 `_`；结果里没有任何字母数字时
        返回固定名 `camera`。

    Note:
        不裁首尾下划线：`_front` 与 `front` 必须是两个文件名，否则转换阶段会静默覆盖
        同一 episode 的视频。替换后产生的同名碰撞由调用方显式拒绝。
    """
    v_out = []
    for str_char in str_camera:
        if str_char.isalnum() or str_char in ("_", "-"):
            v_out.append(str_char)
        else:
            v_out.append("_")
    str_key = "".join(v_out)
    if not any(str_char.isalnum() for str_char in str_key):
        return "camera"
    return str_key


def _dataset_root(v_entries: Sequence[Dict]) -> Optional[str]:
    """识别唯一的 LeRobot v3 数据集根（§3.1）。

    Args:
        v_entries: Manifest 条目。

    Returns:
        `role=raw` 且以 `meta/info.json` 结尾的路径去掉该后缀后的前缀；候选不是恰好
        一个时返回 None。
    """
    v_roots: Set[str] = set()
    for js_entry in v_entries:
        str_path = str(js_entry.get("path") or "")
        if str(js_entry.get("role") or "raw") != "raw":
            continue
        if str_path.endswith("meta/info.json"):
            v_roots.add(str_path[: -len("meta/info.json")])
    if len(v_roots) != 1:
        return None
    return next(iter(v_roots))


def select_required_inputs(v_entries: Sequence[Dict], js_parameters: Dict) -> List[str]:
    """选出 v3 必需的 raw 条目路径（§3.2）。

    Args:
        v_entries: Manifest 条目。
        js_parameters: 保留形参：选择规则与任务参数无关，只看角色与路径前缀。

    Returns:
        需要下载的路径：数据集根内的 `meta/**`、`data/**`、`videos/**`，以及
        `meta/info.json` 本身。

    Note:
        `meta/` 必须整体带上（info.json / tasks.parquet / stats.json / episodes/**）：
        LeRobot 元数据加载要求前三个都在本地，否则会转去访问 Hub。其余 raw / annotation
        /** auxiliary 条目不读，不下载，避免把整份原始数据拉到 Worker。
    """
    str_root = _dataset_root(v_entries) or ""
    v_paths: List[str] = []
    for js_entry in v_entries:
        str_path = str(js_entry.get("path") or "")
        if str(js_entry.get("role") or "raw") != "raw":
            continue
        str_rel = str_path[len(str_root):] if str_path.startswith(str_root) else str_path
        if str_path == str_root + "meta/info.json" or \
                any(str_rel.startswith(str_pre) for str_pre in k_lerobot_required_prefixes):
            v_paths.append(str_path)
    return v_paths


class LeRobotV3PreviewConverter(Converter):
    """把 LeRobot v3 数据集的每路相机裁成可播放预览。

    - 设计见 `docs/lerobot-annotation-design.md` §3.2。
    - 产物：`meta/info.json`（carry 源 Blob）、`previews/index.json`、每个 episode 每路
      相机一个 `previews/episodes/NNNNNN/{camera_key}.mp4`（H.264 / yuv420p、faststart、
      无音轨、时间戳从零开始）。
    - 依赖官方 LeRobot v3 解析库与 FFmpeg：任一缺失或格式不支持都以明确原因失败，
      不猜 v2 布局、不静默降级（§3.1）。
    - 索引里的路径必须精确对应输出 Manifest，不接受外部 URL。
    """

    name = "lerobot-v3-preview"
    version = "1.0.0"

    def required_input_paths(self, v_entries: Sequence[Dict], js_parameters: Dict) -> List[str]:
        """只下载 v3 必需的 raw 条目，见 `select_required_inputs`。"""
        return select_required_inputs(v_entries, js_parameters)

    def convert(self, v_entries: List[Dict], path_input_dir: Path, path_output_dir: Path,
                js_parameters: Dict) -> List[Dict]:
        """生成预览视频与 `previews/index.json`。

        Args:
            v_entries: 输入 Manifest 条目。
            path_input_dir: 已下载输入的根目录。
            path_output_dir: 产物根目录。
            js_parameters: 任务参数，读 `source_package_id` / `source_version` /
                `raw_digest`（写进索引的 source）与 `max_episodes`（首期规模上限）。

        Returns:
            输出条目列表：`meta/info.json`（carry）、每段预览 mp4 与索引（converted）。

        Raises:
            ConverterError: 数据集根不唯一、info.json 缺失或不是 v3、相机键非法或映射
                撞名、缺 LeRobot 解析库或 ffmpeg、episode 数超上限、相机视频缺失、
                帧时间戳校验失败、转码失败。

        Note:
            episode 数在转码前就与 `max_episodes` 比较，超限直接失败，不浪费一次完整
            转换。相机缺帧时不生成视频，索引里该路留空，由前端保持末帧。
        """
        str_root = _dataset_root(v_entries)
        if str_root is None:
            raise ConverterError("无法识别唯一的数据集根（meta/info.json）")
        # 数据集根只用于拼数据集内部路径；仍经共享解析，根自身带 `..` 时不得越出下载根。
        try:
            from qc.io.manifest_path import ManifestPathError, resolve_manifest_path
        except ImportError as exc:  # qc 只在真正读数据集时按需导入，其他转换器不依赖它
            raise ConverterError(f"缺少 QC 路径解析模块（worker/qc/io/manifest_path.py）：{exc}") from exc
        try:
            path_info = resolve_manifest_path(path_input_dir, str_root + "meta/info.json")
        except ManifestPathError as exc:
            raise ConverterError(str(exc)) from exc
        if not path_info.is_file():
            raise ConverterError("缺少 meta/info.json")
        try:
            js_info = json.loads(path_info.read_text(encoding="utf-8"))
        except ValueError as exc:
            raise ConverterError(f"meta/info.json 不是合法 JSON：{exc}") from exc
        str_codebase = str(js_info.get("codebase_version") or "")
        if not str_codebase.startswith("v3"):
            raise ConverterError(f"仅支持 LeRobot v3.x，当前 codebase_version={str_codebase!r}")
        v_cameras = _camera_keys_from_info(js_info)
        map_camera_keys: Dict[str, str] = {}
        for str_camera in v_cameras:
            str_key = _camera_key(str_camera)
            str_previous = map_camera_keys.get(str_key)
            if str_previous is not None and str_previous != str_camera:
                raise ConverterError(
                    f"相机名映射到同一预览文件名：{str_previous!r} 与 {str_camera!r}")
            map_camera_keys[str_key] = str_camera

        # 官方解析库是“帧时间戳与 episode 位置”的权威来源（§3.1）：缺失即失败。
        if importlib.util.find_spec("lerobot") is None:
            raise ConverterError(
                "缺少 LeRobot v3 解析库（pip install lerobot），无法确定帧时间戳")
        str_ffmpeg = shutil.which("ffmpeg")
        if not str_ffmpeg:
            raise ConverterError("缺少 ffmpeg，无法生成预览视频")
        # §3.1：索引记录本次实际使用的解析库与 FFmpeg 版本，用于回溯同一数据集在不同
        # 宿主上产出不同预览的原因；取不到就留空串，不因此失败。
        str_lerobot_version = _module_version("lerobot")
        str_ffmpeg_version = _command_version(str_ffmpeg)

        v_episodes = _load_episode_timeline(path_input_dir, str_root, js_info)
        if not v_episodes:
            raise ConverterError("episodes 元数据为空，无法准备预览")
        # 首期规模上限由服务端随任务下发（max_episodes）。超出即在转码前失败，不浪费一次
        # 完整转换；原因经任务错误进入 preparation.error（状态 FAILED）。
        n_max_episodes = int(js_parameters.get("max_episodes") or 0)
        if n_max_episodes > 0 and len(v_episodes) > n_max_episodes:
            raise ConverterError(
                f"episode 数 {len(v_episodes)} 超过首期上限 {n_max_episodes}"
                "（ANNOTATION_MAX_EPISODES）")

        v_output: List[Dict] = []
        # meta/info.json 引用源 Blob（不复制字节，§3.2）。
        for js_entry in v_entries:
            if str(js_entry.get("path")) == str_root + "meta/info.json" and \
                    str(js_entry.get("role") or "raw") == "raw" and js_entry.get("blob_id"):
                v_output.append({"path": str(js_entry["path"]), "role": "raw",
                                 "source": "carry", "blob_id": str(js_entry["blob_id"]),
                                 "source_path": str(js_entry["path"])})
        if not any(item["role"] == "raw" for item in v_output):
            raise ConverterError("输出 Manifest 至少需要一个 raw 条目（源包含 meta/info.json）")

        js_index = {
            "schema_version": k_preview_index_schema_version,
            "source": {
                "package_id": str(js_parameters.get("source_package_id") or ""),
                "version": int(js_parameters.get("source_version") or 0),
                "raw_digest": str(js_parameters.get("raw_digest") or ""),
            },
            "converter": {"name": self.name, "version": self.version},
            # §3.1：解析库与 FFmpeg 的实际版本（可观测；字段缺失不改变索引语义）。
            "runtime": {"lerobot_version": str_lerobot_version,
                        "ffmpeg_version": str_ffmpeg_version},
            "cameras": v_cameras,
            # 任务文本与标称 fps 进索引顶层：采集端未写任务文本时 tasks 为空、
            # task_pending=true，QC 按 R23 只提示，不阻断。
            "fps": float(js_info.get("fps") or 0.0),
            "tasks": [],
            "task_pending": True,
            "episodes": [],
        }
        for js_episode in v_episodes:
            n_index = int(js_episode["episode_index"])
            js_cam_map: Dict[str, str] = {}
            js_cam_durations: Dict[str, int] = {}
            for str_camera in v_cameras:
                str_key = _camera_key(str_camera)
                str_rel = f"previews/episodes/{n_index:06d}/{str_key}.mp4"
                path_dst = path_output_dir / str_rel
                path_dst.parent.mkdir(parents=True, exist_ok=True)
                js_video = js_episode["videos"].get(str_camera)
                if not js_video:
                    # 相机缺帧：不生成视频，索引标记该路不可用（§3.2），前端保持末帧。
                    continue
                path_src = path_input_dir / js_video["path"]
                if not path_src.is_file():
                    raise ConverterError(f"缺少相机视频文件：{js_video['path']}")
                _transcode_clip(str_ffmpeg, path_src, js_video, path_dst)
                js_cam_map[str_camera] = str_rel
                v_output.append({"path": str_rel, "role": "auxiliary",
                                 "source": "converted", "local_path": path_dst})
            # 每路可播放范围：只保留本 episode 实际生成视频的相机（§3.2）。
            for str_camera, n_dur in js_episode.get("camera_durations_us", {}).items():
                if str_camera in js_cam_map:
                    js_cam_durations[str_camera] = int(n_dur)
            n_task_index = js_episode.get("task_index")
            str_task = js_episode.get("task")
            v_episode_tasks = list(js_episode.get("tasks") or [])
            if str_task and str_task not in js_index["tasks"]:
                js_index["tasks"].append(str_task)
            js_index["episodes"].append({
                "episode_index": n_index,
                "frame_count": int(js_episode["frame_count"]),
                "duration_us": int(js_episode["duration_us"]),
                "frame_timestamps_us": js_episode["frame_timestamps_us"],
                "camera_durations_us": js_cam_durations,
                "cameras": js_cam_map,
                # episode 元数据：任务文本缺失为 null，等采集端补齐。
                "fps": js_episode.get("fps"),
                "task_index": int(n_task_index) if n_task_index is not None else None,
                "task": str_task,
                "tasks": v_episode_tasks,
            })
        js_index["task_pending"] = not js_index["tasks"]
        path_index = path_output_dir / k_preview_index_path
        path_index.parent.mkdir(parents=True, exist_ok=True)
        path_index.write_text(encode_preview_index(js_index), encoding="utf-8")
        v_output.append({"path": k_preview_index_path, "role": "auxiliary",
                         "source": "converted", "local_path": path_index})
        return v_output


def _camera_keys_from_info(js_info: Dict) -> List[str]:
    """从 info.json 的 `observation.images.*` 特征键取相机名。

    Args:
        js_info: `meta/info.json` 内容。

    Returns:
        排好序的相机名列表（1–3 路）。

    Raises:
        ConverterError: 相机键含非法字符、没有声明任何相机，或超过 3 路。
    """
    v_cameras: List[str] = []
    js_features = js_info.get("features")
    if isinstance(js_features, dict):
        for str_feature in js_features:
            if str_feature.startswith("observation.images."):
                str_camera = str_feature[len("observation.images."):]
                if str_camera and all(c.isalnum() or c in ("_", "-") for c in str_camera):
                    v_cameras.append(str_camera)
                else:
                    raise ConverterError(f"非法相机键：{str_camera!r}")
    if not v_cameras:
        raise ConverterError("info.json 未声明任何相机（observation.images.*）")
    if len(v_cameras) > 3:
        raise ConverterError(f"首期仅支持 1–3 路相机，当前 {len(v_cameras)}")
    return sorted(v_cameras)


def _video_prefix_for(js_row: Dict, str_camera: str) -> Tuple[str, str]:
    """返回该相机的（视频目录名, episodes 元数据列前缀）。

    Args:
        js_row: 一行 episodes 元数据。
        str_camera: 相机名。

    Returns:
        `(目录名, 列前缀)`。真实 v3 用完整特征键作目录
        （`videos/observation.images.<相机>/chunk-000/file-000.mp4`），旧式裸相机键也兼容。

    Note:
        按 episodes 元数据里实际存在的列来判断布局，不按版本号猜。
    """
    str_video_dir = f"observation.images.{str_camera}"
    str_prefix = f"videos/{str_video_dir}/"
    if any(str(str_key).startswith(str_prefix) for str_key in js_row):
        return str_video_dir, str_prefix
    return str_camera, f"videos/{str_camera}/"


def _single_target_episode(js_parameters: Dict) -> Optional[int]:
    """取任务唯一目标 episode；不是恰好一个时返回 None。"""
    v_episodes = js_parameters.get("episodes") or []
    try:
        if len(v_episodes) == 1:
            return int(v_episodes[0])
    except (TypeError, ValueError):
        return None
    return None


def _match_target_annotation(str_path: str, opt_target: Optional[int]) -> bool:
    """判断标注 JSONL 是否属于目标集。

    Args:
        str_path: 条目路径。
        opt_target: 唯一目标集；None 表示无法筛选。

    Returns:
        True 表示应作为 phase-A 下载：目标集命中，或文件名不是 `episode-NNNNNN.jsonl`
        的标准形态（无法判断时保留，避免漏下载）。

    Note:
        标注文件名约定见 worker/qc/io/loader.py：`episode-{index:06d}.jsonl`。
    """
    if opt_target is None:
        return True
    js_match = re.search(r"episode-(\d+)\.jsonl$", str_path)
    if not js_match:
        return True
    return int(js_match.group(1)) == int(opt_target)


def _manifest_size_sha(js_entry: Dict) -> Optional[Tuple[int, str]]:
    """取 Manifest 条目的 `(size, sha256)`；缺任一项返回 None，不补默认值。"""
    try:
        n_size = int(js_entry.get("size"))
    except (TypeError, ValueError):
        return None
    str_sha = str(js_entry.get("sha256") or "").strip()
    if n_size < 0 or not str_sha:
        return None
    return n_size, str_sha


def _plan_insufficient(str_stream: str, str_code: str, str_reason: str) -> Dict[str, str]:
    """构造一条“该流无法规划”的记录，供执行阶段写覆盖与训练阻断。"""
    return {"stream": str_stream, "code": str_code, "reason": str_reason}


def _video_prefix_for_feature(js_row: Dict, str_feature: str) -> Tuple[str, str]:
    """返回该视频特征的（目录名, episodes 元数据列前缀）。

    Args:
        js_row: 一行 episodes 元数据。
        str_feature: 冻结配置里的 LeRobot 视频特征名。

    Returns:
        `(目录名, 列前缀)`：优先 `videos/{feature}/`，旧目录（裸相机键）按
        `_video_prefix_for` 兼容。
    """
    str_prefix = f"videos/{str_feature}/"
    if any(str(str_key).startswith(str_prefix) for str_key in js_row):
        return str_feature, str_prefix
    if str_feature.startswith("observation.images."):
        return _video_prefix_for(js_row, str_feature[len("observation.images."):])
    return str_feature, str_prefix


def _info_camera_features(path_root: Path) -> List[str]:
    """从 `meta/info.json` 取相机视频特征名，用于无配置时逐路记 insufficient。

    Args:
        path_root: 数据集根目录（phase-A 已下载）。

    Returns:
        排序后的 `observation.images.*` 特征名；info.json 没有声明时为空列表。

    Raises:
        ConverterError: info.json 缺失或不是合法 JSON。

    Note:
        只用于列出“配置缺失时有哪些相机流无法定位”，不据此下载任何视频。
    """
    path_info = path_root / "meta" / "info.json"
    try:
        js_info = json.loads(path_info.read_text(encoding="utf-8"))
    except (OSError, ValueError) as exc:
        raise ConverterError(f"读取 meta/info.json 失败，无法规划相机输入：{exc}") from exc
    v_features: List[str] = []
    js_features = js_info.get("features")
    if isinstance(js_features, dict):
        v_features = [str(str_key) for str_key in js_features
                      if str(str_key).startswith("observation.images.")]
    return sorted(v_features)


def _layout_camera_features(js_parameters: Dict) -> Tuple[List[str], str]:
    """取冻结配置里的相机视频特征列表。

    Args:
        js_parameters: 任务参数，读 `quality_config`。

    Returns:
        `(features, 缺项代码)`：配置不存在（旧契约 0）为 `config_body_missing`，
        配置存在但没有可用 cameras 为 `camera_layout_missing`，正常时缺项代码为空串。

    Note:
        不校验配置摘要：摘要核对由执行阶段按契约完成；规划只需要相机特征名。
    """
    try:
        from qc import config_contract
    except ImportError:
        return [], "config_body_missing"
    v_config = js_parameters.get("quality_config")
    if not isinstance(v_config, dict) or not v_config:
        return [], "config_body_missing"
    js_layout = config_contract.layout_of(v_config)
    v_cameras = js_layout.get("cameras")
    if not isinstance(v_cameras, list):
        return [], "camera_layout_missing"
    v_features: List[str] = []
    for js_camera in v_cameras:
        if not isinstance(js_camera, dict):
            continue
        str_feature = str(js_camera.get("feature") or "").strip()
        if str_feature:
            v_features.append(str_feature)
    v_features = list(dict.fromkeys(v_features))
    if not v_features:
        return [], "camera_layout_missing"
    return v_features, ""


def _read_target_episode_row(path_root: Path, n_target: int) -> Dict:
    """读取目标 episode 在 `meta/episodes/**` 中的元数据行。

    Args:
        path_root: 数据集根目录。
        n_target: 目标 episode 序号。

    Returns:
        该集的一行元数据（列名到值）。

    Raises:
        ConverterError: 缺 parquet、读取失败、缺 `episode_index` 列或找不到目标集。

    Note:
        必须按 `episode_index` 列取行，不能按行序：元数据行序不保证与集号一致。
    """
    try:
        import pandas as pd
    except ImportError as exc:
        raise ConverterError(f"缺少 pandas，无法解析 episodes 元数据：{exc}") from exc
    path_episodes = path_root / "meta" / "episodes"
    v_files = sorted(path_episodes.rglob("*.parquet"))
    if not v_files:
        raise ConverterError("meta/episodes 缺少 parquet，无法规划目标集输入")
    v_frames = []
    for path_file in v_files:
        try:
            v_frames.append(pd.read_parquet(path_file))
        except Exception as exc:  # noqa: BLE001 - 统一转成任务级失败原因
            raise ConverterError(
                f"读取 episodes 元数据失败：{path_file.name}：{exc}") from exc
    js_frame = pd.concat(v_frames, ignore_index=True)
    if "episode_index" not in js_frame.columns:
        raise ConverterError("episodes 元数据缺少 episode_index 列")
    js_match = js_frame[js_frame["episode_index"] == int(n_target)]
    if js_match.empty:
        raise ConverterError(f"episodes 元数据找不到目标集 {int(n_target)}")
    return {str(str_key): v_value for str_key, v_value in
            js_match.iloc[0].to_dict().items()}


def _episode_data_relpath(js_row: Dict) -> Optional[str]:
    """从 episodes 元数据行取目标集的 data parquet 相对路径。

    Args:
        js_row: 该集的一行元数据。

    Returns:
        `data/chunk-XXX/file-YYY.parquet`；缺列或值不可解析时返回 None。

    Note:
        LeRobot v3 的数据文件按 chunk/file 分片，路径由两列直接确定，不扫描全目录。
    """
    n_chunk = js_row.get("data/chunk_index")
    n_file = js_row.get("data/file_index")
    if n_chunk is None or n_file is None:
        return None
    try:
        n_chunk_value = int(n_chunk)
        n_file_value = int(n_file)
    except (TypeError, ValueError):
        return None
    return f"data/chunk-{n_chunk_value:03d}/file-{n_file_value:03d}.parquet"


def _episode_video_relpath(js_row: Dict, str_feature: str
                           ) -> Optional[Tuple[str, int, int]]:
    """从 episodes 元数据行取该相机在目标集的视频段。

    Args:
        js_row: 该集的一行元数据。
        str_feature: 冻结配置里的 LeRobot 视频特征名。

    Returns:
        `(相对路径, 起微秒, 止微秒)`；缺列、值不可解析或时间戳非有限时返回 None。

    Note:
        `from_timestamp`/`to_timestamp` 是该集在 MP4 内的秒数；转微秒用四舍五入。
        MP4 可跨集共享，路径本身不表示整集，范围只作为解码窗口。
    """
    str_dir, str_prefix = _video_prefix_for_feature(js_row, str_feature)
    n_chunk = js_row.get(str_prefix + "chunk_index")
    n_file = js_row.get(str_prefix + "file_index")
    d_from = js_row.get(str_prefix + "from_timestamp")
    d_to = js_row.get(str_prefix + "to_timestamp")
    if n_chunk is None or n_file is None or d_from is None or d_to is None:
        return None
    try:
        n_chunk_value = int(n_chunk)
        n_file_value = int(n_file)
        f_from = float(d_from)
        f_to = float(d_to)
    except (TypeError, ValueError):
        return None
    if not (math.isfinite(f_from) and math.isfinite(f_to)):
        return None
    str_rel = (f"videos/{str_dir}/chunk-{n_chunk_value:03d}/"
               f"file-{n_file_value:03d}.mp4")
    return str_rel, int(round(f_from * 1e6)), int(round(f_to * 1e6))


def _module_version(str_module: str) -> str:
    """取已安装模块的版本号。

    Args:
        str_module: 模块名。

    Returns:
        版本字符串；取不到时为空串。

    Note:
        版本只写进索引作为可观测信息，取不到不影响转换，也不因此失败。
    """
    try:
        import importlib.metadata as md
        return str(md.version(str_module))
    except Exception:  # noqa: BLE001
        try:
            return str(getattr(__import__(str_module), "__version__", ""))
        except Exception:  # noqa: BLE001
            return ""


def _command_version(str_command: str) -> str:
    """取外部命令的版本号。

    Args:
        str_command: 可执行文件路径。

    Returns:
        `-version` 输出首行里 `version` 之后的一个词；取不到时退回首行，再取不到为空串。

    Note:
        调用失败（不存在、超时、非零退出）返回空串：版本只作观测信息，不让转换失败。
    """
    try:
        res = subprocess.run([str_command, "-version"], capture_output=True, text=True,
                             timeout=10, check=False)
        v_lines = (res.stdout or "").strip().splitlines()
    except Exception:  # noqa: BLE001
        return ""
    if not v_lines:
        return ""
    v_tokens = v_lines[0].split()
    if "version" in v_tokens:
        n_pos = v_tokens.index("version")
        if n_pos + 1 < len(v_tokens):
            return v_tokens[n_pos + 1]
    return v_lines[0]


def frame_timestamps_us_from_seconds(v_seconds: Sequence[float], n_index: int, n_length: int,
                                     d_fps: float) -> List[int]:
    """把真实帧时间戳（秒，起点任意）转成相对 episode 起点的整数微秒并校验（§3.1）。

    Args:
        v_seconds: 数据里记录的帧时间戳（秒），按帧序排列。
        n_index: episode 序号，只用于错误信息。
        n_length: episodes 元数据声明的帧数。
        d_fps: 标称帧率，<=0 时跳过间隔量级校验。

    Returns:
        相对首帧的整数微秒列表，首元素为 0。

    Raises:
        ConverterError: 数量与 `n_length` 不符、含非有限值、非严格递增、中位帧间隔不在
            标称 `1/fps` 的 [0.5, 2] 倍内，或单个间隔超过标称的 4 倍。

    Note:
        只用相对首帧的差值，不重排、不平滑。fps 只是标称编码率，真实采样间隔不等于
        1/fps，所以不能拿 `(n-1)/fps` 当上界（§4.2 要求帧轴取采集端源时间戳，间隔
        抖动与系统性偏差都属合法）；这里只校验量级与荒谬间隔。
    """
    if len(v_seconds) != n_length:
        raise ConverterError(
            f"episode {n_index} 的帧时间戳数量 {len(v_seconds)} 与 length {n_length} 不一致")
    if not v_seconds:
        raise ConverterError(f"episode {n_index} 没有帧时间戳")
    v_out: List[int] = []
    d_base = float(v_seconds[0])
    d_prev: Optional[float] = None
    for n_frame, d_value in enumerate(v_seconds):
        d_now = float(d_value)
        if not math.isfinite(d_now):
            raise ConverterError(f"episode {n_index} 第 {n_frame} 帧时间戳不是有限数")
        if d_prev is not None and d_now <= d_prev:
            raise ConverterError(
                f"episode {n_index} 帧时间戳乱序或重复：第 {n_frame} 帧 {d_now} ≤ 前一帧 {d_prev}")
        d_prev = d_now
        v_out.append(int(round((d_now - d_base) * 1_000_000.0)))
    # fps 只是标称编码率：真实采样间隔不等于 1/fps，不能用 (n-1)/fps 作上界，否则末帧
    # 略超标称时长的合法数据会被判为损坏。这里只校验量级与荒谬间隔。
    if n_length > 2 and d_fps > 0:
        v_gaps = [float(v_seconds[n_i + 1]) - float(v_seconds[n_i])
                  for n_i in range(len(v_seconds) - 1)]
        d_nominal = 1.0 / d_fps
        d_median = statistics.median(v_gaps)
        if not (0.5 * d_nominal <= d_median <= 2.0 * d_nominal):
            raise ConverterError(
                f"episode {n_index} 中位帧间隔 {d_median:.6f}s 与标称 1/fps="
                f"{d_nominal:.6f}s 不符")
        if max(v_gaps) > 4.0 * d_nominal:
            raise ConverterError(
                f"episode {n_index} 最大帧间隔 {max(v_gaps):.6f}s 超过标称间隔的 4 倍")
    return v_out


def read_frame_timestamps_seconds(ds, js_row: Dict, n_index: int, n_length: int) -> List[float]:
    """按 episodes 元数据里的全局帧区间读取该 episode 的真实帧时间戳（§3.1）。

    Args:
        ds: 官方解析库构造的数据集对象。
        js_row: 该 episode 的元数据行，需 `dataset_from_index` / `dataset_to_index`。
        n_index: episode 序号，只用于错误信息。
        n_length: 期望帧数。

    Returns:
        float 秒值列表。

    Raises:
        ConverterError: 缺全局区间、读取失败，或读到的数量与 `n_length` 不符。

    Note:
        `hf_dataset` 的 `timestamp` 列是数据文件里写下的值，不按 fps 合成。
    """
    n_from = js_row.get("dataset_from_index")
    n_to = js_row.get("dataset_to_index")
    if n_from is None or n_to is None:
        raise ConverterError(
            f"episode {n_index} 缺少 dataset_from_index/dataset_to_index，无法读取真实帧时间戳")
    try:
        v_col = ds.hf_dataset[int(n_from):int(n_to)]["timestamp"]
    except Exception as exc:  # noqa: BLE001
        raise ConverterError(f"读取 episode {n_index} 的真实帧时间戳失败：{exc}") from exc
    v_out = [float(x) for x in v_col]
    if len(v_out) != n_length:
        raise ConverterError(
            f"episode {n_index} 读到的帧时间戳数量 {len(v_out)} 与 length {n_length} 不一致")
    return v_out


def _load_episode_timeline(path_input_dir: Path, str_root: str, js_info: Dict) -> List[Dict]:
    """用官方 LeRobot v3 解析库读出每个 episode 的帧时间戳与视频段位置（§3.1）。

    Args:
        path_input_dir: 输入根目录。
        str_root: 数据集根前缀。
        js_info: `meta/info.json` 内容，取 `fps` 与相机键。

    Returns:
        逐 episode 的字典列表，按 episode 序号升序，含帧数、相对帧时间戳（微秒）、
        相机视频路径与可播放范围、任务文本。

    Raises:
        ConverterError: 解析库缺失或构造失败、fps 非法、episodes 元数据缺失或形态不支持、
        长度非正、帧时间戳缺失或校验失败。

    Note:
        官方库负责把共享 Parquet / MP4 的位置解析成每个 episode 的段
        （episodes 元数据的 `videos/{camera}/` 列给出 chunk/file 与起止时间戳），本函数
        不自行猜布局。元数据行序不保证有序，这里读真实 `episode_index` 再排序，避免
        序号与实际 episode 错位。
    """
    try:
        from lerobot.datasets.lerobot_dataset import LeRobotDataset  # type: ignore
    except Exception as exc:  # noqa: BLE001
        raise ConverterError(f"无法导入 LeRobot 数据集接口：{exc}") from exc
    str_root_dir = str(path_input_dir / str_root) if str_root else str(path_input_dir)
    try:
        ds = LeRobotDataset(repo_id="local", root=str_root_dir)
    except Exception as exc:  # noqa: BLE001
        raise ConverterError(f"解析 LeRobot 数据集失败：{exc}") from exc
    f_fps = float(js_info.get("fps") or 0.0)
    if f_fps <= 0:
        raise ConverterError("info.json 的 fps 非法，无法确定帧时间戳")
    v_cameras = _camera_keys_from_info(js_info)
    # 官方解析结果：meta.episodes 给出每个 episode 的长度与各相机的视频段位置。
    try:
        episodes = ds.meta.episodes
    except Exception as exc:  # noqa: BLE001
        raise ConverterError(f"解析库未提供 episodes 元数据：{exc}") from exc
    try:
        v_rows = options_rows(episodes)
    except Exception as exc:  # noqa: BLE001
        raise ConverterError(f"episodes 元数据形态不受支持：{exc}") from exc
    if not v_rows:
        raise ConverterError("episodes 元数据为空，无法准备预览")
    v_out: List[Dict] = []
    # 索引携带任务文本与 episode 元数据，`instruction.source=dataset` 需要。
    # 任务文本来自派生包 `meta/tasks`；采集器暂无该字段时为空表（逐 episode 显式 null）。
    try:
        js_task_registry = task_registry_rows(ds.meta.tasks)
    except Exception:  # noqa: BLE001
        js_task_registry = {}
    # 索引要求 episodes 按 episode_index 升序（§3.2）：元数据行序不保证有序，这里读真实列
    # 再排序，避免 episode_index 与实际 episode 错位。
    v_sorted: List[Tuple[int, Dict]] = []
    for n_pos, js_row in enumerate(v_rows):
        n_episode = js_row.get("episode_index")
        v_sorted.append((int(n_episode) if n_episode is not None else n_pos, js_row))
    v_sorted.sort(key=lambda item: item[0])
    for n_index, js_row in v_sorted:
        n_length = int(js_row.get("length") or 0)
        if n_length <= 0:
            raise ConverterError(f"episode {n_index} 长度为 0 或缺失")
        # §3.1：帧时间戳以数据里记录的真实值为准（不按 fps 合成），并校验乱序/缺失/越界。
        v_frames_us = frame_timestamps_us_from_seconds(
            read_frame_timestamps_seconds(ds, js_row, n_index, n_length), n_index, n_length, f_fps)
        js_videos: Dict[str, str] = {}
        js_camera_durations: Dict[str, int] = {}
        for str_camera in v_cameras:
            # 真实 v3 用完整特征键作视频目录，旧式裸相机键也兼容（见 _video_prefix_for）。
            str_video_dir, str_prefix = _video_prefix_for(js_row, str_camera)
            n_chunk = js_row.get(str_prefix + "chunk_index")
            n_file = js_row.get(str_prefix + "file_index")
            d_from = js_row.get(str_prefix + "from_timestamp")
            d_to = js_row.get(str_prefix + "to_timestamp")
            if n_chunk is None or n_file is None:
                continue
            str_rel = (f"{str_root}videos/{str_video_dir}/chunk-{int(n_chunk):03d}/"
                       f"file-{int(n_file):03d}.mp4")
            d_duration = float((d_to or 0.0) - (d_from or 0.0))
            js_videos[str_camera] = {
                "path": str_rel,
                "start_seconds": float(d_from or 0.0),
                "duration_seconds": d_duration,
            }
            # 该路可播放范围（§3.2）：相机缺帧或末帧早于 episode 终点时，前端据此在超出
            # 范围后保持末帧，不去 seek 没有内容的时间点。
            js_camera_durations[str_camera] = int(round(d_duration * 1_000_000.0))
        n_task_index, str_task, v_tasks = episode_tasks(js_row, js_task_registry)
        v_out.append({
            "episode_index": n_index,
            "frame_count": n_length,
            "duration_us": v_frames_us[-1] if v_frames_us else 0,
            "frame_timestamps_us": v_frames_us,
            "camera_durations_us": js_camera_durations,
            "videos": js_videos,
            # episode 元数据：任务文本缺失为 null，表示待采集端补齐；同时给出标称 fps。
            "task_index": n_task_index,
            "task": str_task,
            "tasks": v_tasks,
            "fps": f_fps,
        })
    return v_out


def task_registry_rows(js_tasks) -> Dict[int, str]:
    """把官方 tasks 元数据归一为 `{task_index: 文本}`。

    Args:
        js_tasks: DataFrame、HF Dataset、dict、列表或 None。

    Returns:
        任务序号到文本的映射；无法解析或为空时返回空字典。

    Note:
        `meta/tasks.parquet` 是派生包内的权威任务文本来源；采集器 `recorder-v0` 暂不写
        任务文本时该表为空。空映射不阻断流程，QC 按 R23 只提示。
    """
    if js_tasks is None:
        return {}
    v_rows: List[Dict] = []
    try:
        if isinstance(js_tasks, list):
            if all(isinstance(item, str) for item in js_tasks):
                v_rows = [{"task_index": n_pos, "task": item}
                          for n_pos, item in enumerate(js_tasks)]
            else:
                v_rows = [dict(item) for item in js_tasks]
        elif isinstance(js_tasks, dict):
            if js_tasks and all(isinstance(item, str) for item in js_tasks.values()):
                v_rows = [{"task_index": int(str_key), "task": str_value}
                          for str_key, str_value in js_tasks.items()]
            else:
                v_rows = options_rows(js_tasks)
        else:
            v_rows = options_rows(js_tasks)
    except Exception:  # noqa: BLE001
        return {}
    js_out: Dict[int, str] = {}
    for n_pos, js_row in enumerate(v_rows):
        try:
            n_index = int(js_row.get("task_index", n_pos))
        except (TypeError, ValueError):
            n_index = n_pos
        str_text = js_row.get("task")
        if isinstance(str_text, bytes):
            str_text = str_text.decode("utf-8", "replace")
        if str_text is None:
            continue
        js_out[n_index] = str(str_text)
    return js_out


def episode_tasks(js_row: Dict, js_registry: Dict[int, str]) -> Tuple[Optional[int], Optional[str], List[str]]:
    """解析单个 episode 的任务文本。

    Args:
        js_row: episodes 元数据行，可能有 `task_index` 与 `tasks`。
        js_registry: `task_registry_rows` 的结果。

    Returns:
        `(task_index, task 文本, task 文本列表)`。采集端未写任务文本时为
        `(None, None, [])`，索引里显式为 null，表示待采集端补齐。

    Note:
        文本优先取 episode 行自带的 `tasks`（字符串或字节序列先各自解码）；为空时回退到
        `task_index` 在注册表里的文本。
    """
    n_index: Optional[int] = None
    try:
        if js_row.get("task_index") is not None:
            n_index = int(js_row["task_index"])
    except (TypeError, ValueError):
        n_index = None
    v_texts: List[str] = []
    v_raw = js_row.get("tasks")
    if v_raw is not None and not isinstance(v_raw, (str, bytes)):
        try:
            v_items = list(v_raw)
        except TypeError:
            v_items = []
        for item in v_items:
            if isinstance(item, bytes):
                item = item.decode("utf-8", "replace")
            if item is not None and str(item):
                v_texts.append(str(item))
    elif isinstance(v_raw, (str, bytes)):
        str_single = v_raw.decode("utf-8", "replace") if isinstance(v_raw, bytes) else v_raw
        if str_single:
            v_texts.append(str_single)
    if not v_texts and n_index is not None and n_index in js_registry:
        v_texts.append(js_registry[n_index])
    str_task = v_texts[0] if v_texts else None
    return n_index, str_task, v_texts


def options_rows(episodes) -> List[Dict]:
    """把官方 episodes 元数据统一成行字典列表。

    Args:
        episodes: DataFrame、HuggingFace `datasets.Dataset`、以列为键的 dict、字典列表
            或 None。

    Returns:
        行字典列表；无法识别形态时返回空列表。

    Note:
        `ds.meta.episodes` 可能是 `datasets.Dataset`：既不是 dict，`to_dict()` 也不接受
        orient。这里先归一成 DataFrame，再按 orient 取行；归一失败才交给下面的分支。
    """
    if episodes is None:
        return []
    if hasattr(episodes, "to_pandas"):  # HuggingFace datasets.Dataset
        try:
            episodes = episodes.to_pandas()
        except Exception:  # noqa: BLE001  归一失败就交给下面的分支判断
            pass
    if hasattr(episodes, "to_dict"):  # pandas DataFrame
        try:
            return list(episodes.to_dict(orient="records"))
        except TypeError:
            pass
    if isinstance(episodes, dict):
        # {column: {episode_index: value}} 形态。
        v_keys = list(episodes.keys())
        if not v_keys:
            return []
        v_rows: List[Dict] = []
        n_len = None
        for str_col in v_keys:
            if isinstance(episodes[str_col], (list, tuple)):
                n_len = len(episodes[str_col]) if n_len is None else min(n_len, len(episodes[str_col]))
        if n_len is None:
            return [episodes]
        for n_index in range(n_len):
            v_rows.append({str_col: episodes[str_col][n_index] for str_col in v_keys
                           if isinstance(episodes[str_col], (list, tuple))})
        return v_rows
    if isinstance(episodes, (list, tuple)):
        return [js_row for js_row in episodes if isinstance(js_row, dict)]
    return []


def _transcode_clip(str_ffmpeg: str, path_src: Path, js_video: Dict, path_dst: Path) -> None:
    """把一个相机片段裁切并重编码成可播放预览。

    Args:
        str_ffmpeg: ffmpeg 可执行文件路径。
        path_src: 源视频（共享 MP4）。
        js_video: 段信息，含 `start_seconds` 与 `duration_seconds`。
        path_dst: 输出 mp4 路径。

    Raises:
        ConverterError: 时长非正或 ffmpeg 返回非零（错误信息带 stderr 最后一行）。

    Note:
        必须重编码：只按关键帧 seek 会得不到精确起点。输出无音轨、H.264 / yuv420p、
        faststart，`-reset_timestamps 1` 让每个片段从 0 开始，前端才能按 episode 对齐。
    """
    d_start = float(js_video.get("start_seconds") or 0.0)
    d_duration = float(js_video.get("duration_seconds") or 0.0)
    if d_duration <= 0:
        raise ConverterError(f"片段时长非法：{path_src}")
    v_cmd = [
        str_ffmpeg, "-y", "-nostdin",
        "-ss", f"{d_start:.6f}", "-t", f"{d_duration:.6f}",
        "-i", str(path_src),
        "-an", "-c:v", "libx264", "-pix_fmt", "yuv420p",
        "-movflags", "+faststart", "-reset_timestamps", "1",
        str(path_dst),
    ]
    res = subprocess.run(v_cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, check=False)
    if res.returncode != 0:
        str_tail = (res.stderr or b"").decode("utf-8", "replace").strip().splitlines()
        raise ConverterError(
            f"ffmpeg 转码失败（{path_src.name}）：{str_tail[-1] if str_tail else res.returncode}")



def _online_feedback_source_marker(js_parameters: Dict) -> Optional[Dict]:
    """读取 runner 从已发布源 Manifest 标签生成的内部门控标记。

    Returns:
        标记对象；没有标记时 None（历史/普通包，预留路径不得作为侧车携带）。

    Raises:
        ConverterError: 显式标记结构非法，必须 fail closed。
    """

    if not isinstance(js_parameters, dict) or \
            k_online_feedback_marker_key not in js_parameters:
        return None
    js_marker = js_parameters.get(k_online_feedback_marker_key)
    if not isinstance(js_marker, dict):
        raise ConverterError("线上反馈来源标记不是对象")
    n_schema = js_marker.get("schema_version")
    if isinstance(n_schema, bool) or not isinstance(n_schema, int) or \
            n_schema != k_online_feedback_marker_schema_version:
        raise ConverterError("线上反馈来源标记 schema_version 不受支持")
    if js_marker.get("kind") != "online_feedback_raw":
        raise ConverterError("线上反馈来源标记 kind 不受支持")
    str_episode_id = js_marker.get("episode_id")
    if not isinstance(str_episode_id, str) or not str_episode_id:
        raise ConverterError("线上反馈来源标记缺少 episode_id")
    str_raw_sha = js_marker.get("raw_sha256")
    if not isinstance(str_raw_sha, str) or \
            k_re_sha256.fullmatch(str_raw_sha) is None:
        raise ConverterError("线上反馈来源标记缺少合法 raw_sha256")
    return js_marker


def _find_source_metadata_entry(v_entries: Sequence[Dict]) -> Optional[Dict]:
    """定位预留的线上反馈辅助证据条目；角色必须明确为 auxiliary。"""

    for js_entry in v_entries:
        if str(js_entry.get("path") or "") != k_source_metadata_path:
            continue
        if str(js_entry.get("role") or "") != "auxiliary":
            raise ConverterError(
                f"{k_source_metadata_path} 的角色必须是 auxiliary，"
                f"实际 {js_entry.get('role')!r}")
        return js_entry
    return None


def _load_source_metadata_sidecar(
        js_entry: Dict, path_input_dir: Path, js_hdf5_entry: Dict,
        str_hdf5_sha: str, opt_hdf5_size: Optional[int],
        js_marker: Dict) -> Tuple[Dict, str, int]:
    """读取并核对线上元数据侧车与本次 HDF5 转换输出是否精确对应。

    Returns:
        `(wrapper, sha256, size_bytes)`。

    Raises:
        ConverterError: 文件缺失/超限、Manifest 缺少合法 SHA/大小、字节/大小不符、
            schema/长度类型非法，或侧车声明的 HDF5 路径/SHA/大小与转换输出不一致。

    Note:
        预留路径来自用户可上传的输入包，不能信任其内容：先按原始 Manifest 的受限大小与
        SHA 校验，再按上限读取（多读 1 字节识别 stat 竞态/增长），最后解析并核对身份。
        侧车里的 producer 元数据保持声明状态，不升级为平台确认，也不据此改写任务文本
        或训练资格。
    """

    str_entry_sha = js_entry.get("sha256")
    if not isinstance(str_entry_sha, str) or \
            k_re_sha256.fullmatch(str_entry_sha) is None:
        raise ConverterError(
            f"线上元数据侧车在 Manifest 中缺少合法 sha256：{k_source_metadata_path}")
    opt_entry_size = js_entry.get("size")
    if opt_entry_size is None:
        opt_entry_size = js_entry.get("size_bytes")
    if isinstance(opt_entry_size, bool) or \
            not isinstance(opt_entry_size, int) or \
            opt_entry_size <= 0 or opt_entry_size > k_source_metadata_max_bytes:
        raise ConverterError(
            f"线上元数据侧车在 Manifest 中缺少合法受限 size："
            f"{k_source_metadata_path}")
    path_sidecar = Path(path_input_dir) / k_source_metadata_path
    try:
        with path_sidecar.open("rb") as h_in:
            by_data = h_in.read(k_source_metadata_max_bytes + 1)
    except OSError as exc:
        raise ConverterError(
            f"线上元数据侧车在本地缺失：{k_source_metadata_path}：{exc}") from exc
    if len(by_data) > k_source_metadata_max_bytes:
        raise ConverterError(
            f"线上元数据侧车超过上限：{k_source_metadata_path}")
    str_sha = hashlib.sha256(by_data).hexdigest()
    n_size = len(by_data)
    if str_entry_sha != str_sha:
        raise ConverterError(
            f"线上元数据侧车摘要与 Manifest 不一致：{k_source_metadata_path}")
    if int(opt_entry_size) != n_size:
        raise ConverterError(
            f"线上元数据侧车大小与 Manifest 不一致：{k_source_metadata_path}")
    try:
        js_doc = json.loads(by_data.decode("utf-8"))
    except (UnicodeDecodeError, ValueError) as exc:
        raise ConverterError(
            f"线上元数据侧车不是合法 JSON：{k_source_metadata_path}") from exc
    n_schema = js_doc.get("schema_version") if isinstance(js_doc, dict) else None
    if isinstance(n_schema, bool) or not isinstance(n_schema, int) or \
            n_schema != k_source_metadata_schema_version:
        raise ConverterError("线上元数据侧车 schema_version 不受支持")
    str_episode_id = js_doc.get("episode_id")
    if not isinstance(str_episode_id, str) or not str_episode_id:
        raise ConverterError("线上元数据侧车缺少 episode_id")
    if str_episode_id != js_marker.get("episode_id"):
        raise ConverterError("线上元数据侧车 episode_id 与源包标记不一致")
    js_raw = js_doc.get("raw")
    if not isinstance(js_raw, dict):
        raise ConverterError("线上元数据侧车缺少 raw 身份")
    if js_raw.get("path") != str(js_hdf5_entry.get("path") or ""):
        raise ConverterError(
            "线上元数据侧车指向的 HDF5 路径与本次转换输入不一致")
    n_raw_size = js_raw.get("size_bytes")
    if isinstance(n_raw_size, bool) or not isinstance(n_raw_size, int) or \
            n_raw_size <= 0:
        raise ConverterError("线上元数据侧车缺少合法 raw.size_bytes")
    if js_raw.get("sha256") != js_marker.get("raw_sha256"):
        raise ConverterError(
            "线上元数据侧车指向的 HDF5 摘要与源包标记不一致")
    if js_raw.get("sha256") != str_hdf5_sha:
        raise ConverterError(
            "线上元数据侧车指向的 HDF5 摘要与本次转换输出不一致")
    if opt_hdf5_size is not None:
        if isinstance(opt_hdf5_size, bool) or not isinstance(opt_hdf5_size, int) or \
                opt_hdf5_size <= 0:
            raise ConverterError("转换报告中的 HDF5 大小非法")
        if n_raw_size != opt_hdf5_size:
            raise ConverterError(
                "线上元数据侧车指向的 HDF5 大小与本次转换输出不一致")
    opt_entry_hdf5_sha = js_hdf5_entry.get("sha256")
    if not isinstance(opt_entry_hdf5_sha, str) or \
            k_re_sha256.fullmatch(opt_entry_hdf5_sha) is None:
        raise ConverterError("输入 Manifest 的 HDF5 缺少合法 sha256")
    if opt_entry_hdf5_sha != str_hdf5_sha:
        raise ConverterError(
            "输入 Manifest 的 HDF5 摘要与转换输出不一致")
    opt_hdf5_entry_size = js_hdf5_entry.get("size")
    if opt_hdf5_entry_size is None:
        opt_hdf5_entry_size = js_hdf5_entry.get("size_bytes")
    if opt_hdf5_entry_size is not None:
        if isinstance(opt_hdf5_entry_size, bool) or \
                not isinstance(opt_hdf5_entry_size, int) or \
                opt_hdf5_entry_size <= 0:
            raise ConverterError("输入 Manifest 的 HDF5 大小非法")
        if n_raw_size != opt_hdf5_entry_size:
            raise ConverterError(
                "输入 Manifest 的 HDF5 大小与侧车声明不一致")
    return js_doc, str_sha, n_size


def _record_source_metadata_report(path_report: Path, js_report: Dict,
                                   js_sidecar: Dict,
                                   str_sha: str, n_size: int) -> None:
    """把固定辅助路径与摘要写入已读取的转换报告。"""

    if not isinstance(js_report, dict):
        raise ConverterError("转换报告不是对象，无法登记线上元数据侧车")
    js_report["source_metadata"] = {
        "path": k_source_metadata_path,
        "sha256": str_sha,
        "size_bytes": n_size,
        "episode_id": js_sidecar["episode_id"],
        "raw": {
            "path": js_sidecar["raw"]["path"],
            "sha256": js_sidecar["raw"]["sha256"],
        },
        "verification": "producer_declared",
    }
    path_report.write_text(
        json.dumps(js_report, ensure_ascii=False, indent=1), encoding="utf-8")


class Hdf5ToLerobotV3Converter(Converter):
    """HDF5 归档源转 LeRobot v3 派生包（真实帧时间轴 + 转换报告）。

    - 产物结构必须满足 `detectLeRobotV3DatasetRoot`：`role="raw"` 的 `meta/info.json`
      唯一，且有 `meta/episodes/**.parquet`、`data/**.parquet`、`videos/<相机键>/**.mp4`，
      所以 LeRobot 文件一律打成 `role="raw"`。
    - HDF5 归档以 carry 条目随包携带，复用输入 Blob，不复制字节。
    - 阻断级问题（版本无法判定、时间戳缺失或乱序、必需流长度不一致、结构自检不过）
      抛 ConverterError，任务 FAILED 且不发布任何版本（§3.0）。
    """

    name = "hdf5-to-lerobot-v3"
    version = "1.0.0"

    def required_input_paths(self, v_entries: Sequence[Dict], js_parameters: Dict) -> List[str]:
        """只下载 HDF5 归档；仅当源包标记确认格式时再下载预留线上元数据侧车。"""
        v_paths = [str(item["path"]) for item in find_hdf5_entries(v_entries)]
        if _online_feedback_source_marker(js_parameters) is not None:
            if _find_source_metadata_entry(v_entries) is None:
                raise ConverterError(
                    f"源包标记为线上反馈原始包但缺少 {k_source_metadata_path}")
            v_paths.append(k_source_metadata_path)
        return v_paths

    def convert(self, v_entries: List[Dict], path_input_dir: Path, path_output_dir: Path,
                js_parameters: Dict) -> List[Dict]:
        """转换 HDF5 并补齐 carry 条目与角色修正。

        Args:
            v_entries: 输入 Manifest 条目，含待携带的 HDF5 归档。
            path_input_dir: 输入根目录。
            path_output_dir: 产物根目录。
            js_parameters: 内转参数，原样传给 `convert_hdf5_to_lerobot_v3`。

        Returns:
            输出条目列表：LeRobot 文件为 converted/raw，HDF5 为 carry/raw，转换报告为
            auxiliary；如果输入带有预留的 `online-feedback/source.json`，它按 carry/
            auxiliary 原样携带，并在报告中登记固定路径与摘要。

        Raises:
            ConverterError: 内转失败（`Hdf5ConversionError` / `Hdf5ProfileError`），产物
                里没有 `role=raw` 的 `meta/info.json`，或预留辅助证据与输入字节/转换
                输出的 HDF5 身份不一致。
        """
        try:
            convert_hdf5_to_lerobot_v3(path_input_dir, path_output_dir, js_parameters, v_entries)
        except (Hdf5ConversionError, Hdf5ProfileError) as exc:
            raise ConverterError(str(exc)) from exc

        v_output = collect_output_entries(path_output_dir)
        b_has_info_raw = False
        for js_item in v_output:
            if js_item["role"] == "raw" and str(js_item["path"]).endswith("meta/info.json"):
                b_has_info_raw = True
        if not b_has_info_raw:
            raise ConverterError("产物缺少 role=raw 的 meta/info.json，平台无法识别数据集根")

        v_hdf5_entries = find_hdf5_entries(v_entries)
        js_marker = _online_feedback_source_marker(js_parameters)
        js_sidecar_entry = None
        if js_marker is not None:
            js_sidecar_entry = _find_source_metadata_entry(v_entries)
            if js_sidecar_entry is None:
                raise ConverterError(
                    f"源包标记为线上反馈原始包但缺少 {k_source_metadata_path}")
        if js_sidecar_entry is not None:
            if len(v_hdf5_entries) != 1:
                raise ConverterError(
                    "线上元数据侧车只能对应一个 HDF5 输入，"
                    f"实际 {len(v_hdf5_entries)} 个")
            if any(str(item["path"]) == k_source_metadata_path for item in v_output):
                raise ConverterError(
                    f"转换产物与预留辅助路径冲突：{k_source_metadata_path}")
            path_report = path_output_dir / k_report_rel_path
            try:
                js_report = json.loads(path_report.read_text(encoding="utf-8"))
            except (OSError, ValueError) as exc:
                raise ConverterError(
                    f"无法读取转换报告以核对线上元数据侧车：{exc}") from exc
            if not isinstance(js_report, dict):
                raise ConverterError("转换报告不是对象，无法核对线上元数据侧车")
            js_prov = js_report.get("provenance")
            js_source = js_report.get("source")
            if not isinstance(js_prov, dict) or not isinstance(js_source, dict):
                raise ConverterError(
                    "转换报告缺少 provenance/source，无法核对线上元数据侧车")
            str_hdf5_sha = js_prov.get("hdf5_digest")
            if not isinstance(str_hdf5_sha, str) or \
                    k_re_sha256.fullmatch(str_hdf5_sha) is None:
                raise ConverterError(
                    "转换报告缺少合法 hdf5_digest，无法核对线上元数据侧车")
            opt_hdf5_size = js_source.get("hdf5_size")
            js_sidecar, str_sidecar_sha, n_sidecar_size = _load_source_metadata_sidecar(
                js_sidecar_entry, path_input_dir, v_hdf5_entries[0],
                str_hdf5_sha, opt_hdf5_size, js_marker)
            if not js_sidecar_entry.get("blob_id"):
                raise ConverterError(
                    f"线上元数据侧车缺少 blob_id，无法作为 carry 条目携带")
            v_output.append({
                "path": k_source_metadata_path,
                "role": "auxiliary",
                "source": "carry",
                "blob_id": str(js_sidecar_entry["blob_id"]),
                "source_path": k_source_metadata_path,
            })
            _record_source_metadata_report(
                path_report, js_report, js_sidecar, str_sidecar_sha,
                n_sidecar_size)

        for js_entry in v_hdf5_entries:
            # carry 条目额外带 `source_path`：源 HDF5 可能不在 `hdf5/` 目录下
            # （如 `episode_386.hdf5`、`raw/ep.hdf5`），改写后的 path 与原路径不同，
            # runner 必须能按 `source_path` 回指输入条目。
            v_output.append({"path": f"{k_hdf5_carry_prefix}{Path(str(js_entry['path'])).name}",
                             "role": "raw", "source": "carry",
                             "blob_id": str(js_entry["blob_id"]),
                             "source_path": str(js_entry["path"])})
        for js_item in v_output:
            if js_item["path"] == k_report_rel_path or str(js_item["path"]).endswith(
                    "/conversion/report.json"):
                js_item["role"] = "auxiliary"
        return v_output


def _safe_attachment_rel_path(str_path: Any) -> str:
    """校验证据/候选附件路径是包内相对路径。

    Args:
        str_path: 待校验路径。

    Returns:
        原路径字符串。

    Raises:
        ConverterError: 路径为空、是绝对路径、含 URL 或包含 `..` 段。

    Note:
        报告由 QC 模块生成，但转换器不能无条件信任它：写包前再拒绝一次越界路径，
        避免一个有缺陷的插件把附件写到包外。
    """
    if not isinstance(str_path, str) or not str_path.strip():
        raise ConverterError(f"附件路径必须是非空字符串：{str_path!r}")
    if "://" in str_path:
        raise ConverterError(f"附件路径不允许 URL：{str_path!r}")
    if str_path.startswith(("/", "\\")):
        raise ConverterError(f"附件路径不允许绝对路径：{str_path!r}")
    if ".." in str_path.split("/"):
        raise ConverterError(f"附件路径不允许包含 '..'：{str_path!r}")
    return str_path


def _verify_attachment_ref(js_ref: Dict, map_attachments: Dict[str, Dict]) -> Dict:
    """核对一条附件引用的路径、摘要与大小，返回对应附件。"""
    str_path = js_ref.get("path")
    js_attachment = map_attachments.get(str(str_path))
    if js_attachment is None:
        raise ConverterError(f"QC 报告引用的附件未写出：{str_path!r}")
    if str(js_attachment.get("sha256")) != str(js_ref.get("sha256")) \
            or int(js_attachment.get("size") or -1) != int(js_ref.get("size") or -2):
        raise ConverterError(f"QC 报告与附件摘要不一致：{str_path!r}")
    return js_attachment


def _verify_issues_ref(js_ref: Dict,
                       map_attachments: Dict[str, Dict]) -> None:
    """核对问题分块的索引、分片与计数自洽。

    Args:
        js_ref: 报告的 `issues_ref`。
        map_attachments: 已写出的附件，键为包内路径。

    Raises:
        ConverterError: 索引不可解析、count/parts 与报告或附件不一致、分片缺失或超限。

    Note:
        报告与索引都声明 parts：任一处对不上都说明产物被改写，不能发布；分片的
        摘要/大小按原样写出的文本核对。
    """
    js_index_attachment = _verify_attachment_ref(js_ref, map_attachments)
    try:
        js_index = json.loads(str(js_index_attachment.get("text") or ""))
    except (TypeError, ValueError) as exc:
        raise ConverterError("问题分块索引不是合法 JSON") from exc
    b_ref_merged = js_ref.get("issues_merged") is True
    if bool(js_index.get("issues_merged")) != b_ref_merged:
        raise ConverterError("问题分块索引与 issues_ref 的 issues_merged 不一致")
    n_ref_count = int(js_ref.get("count") or 0)
    if int(js_index.get("count") or -1) != n_ref_count:
        raise ConverterError("问题分块索引 count 与 issues_ref 不一致")
    v_index_parts = js_index.get("parts")
    v_ref_parts = js_ref.get("parts")
    if not isinstance(v_index_parts, list) or not isinstance(v_ref_parts, list):
        raise ConverterError("问题分块索引缺少 parts")
    if v_index_parts != v_ref_parts:
        raise ConverterError("问题分块 issues_ref.parts 与索引不一致")
    n_sum = 0
    for js_part in v_index_parts:
        if not isinstance(js_part, dict):
            raise ConverterError("问题分块 parts 元素必须是对象")
        _verify_attachment_ref(js_part, map_attachments)
        n_sum += int(js_part.get("count") or 0)
    if n_sum != n_ref_count:
        raise ConverterError(
            f"问题分块 count 与分片合计不一致：{n_ref_count} != {n_sum}")


def _verify_attachment_refs(v_reports: Sequence[Dict],
                            map_attachments: Dict[str, Dict]) -> None:
    """核对报告引用的附件都已写出且摘要/大小一致。

    Args:
        v_reports: 逐集报告；读 `evidence_index`、`candidates_ref`、`issues_ref`
            与新增的可选 `curves_ref` / `curves_unavailable_reason`。
        map_attachments: 已写出的附件，键为包内路径。

    Raises:
        ConverterError: 问题内联与分块字段不互斥、引用的附件未写出、摘要/大小或
            分块计数不一致，或曲线 ref/reason 互斥/类型错误。

    Note:
        摘要由附件文本唯一一次计算，转换器原样写入；不一致说明产物被重新格式化或
        引用了别的附件，属于程序错误，不能带着它发布。`issues` 与 `issues_ref`
        默认只能有一个承载问题：分块后 `issues` 必须为空数组，未分块时不得出现
        `issues_ref`。区间合并是唯一例外：`issues_merged=true` 时允许内联非空
        （合并后的投影）并带 `issues_ref`（原始明细），两者必须同时出现且标记一致。
        曲线 ref/reason 同样互斥；历史报告两者都缺仍有效。曲线正文的 schema/coverage
        由服务端/读取端严格校验，转换器只核对附件本体是否缺失或摘要/大小不符。
    """
    for js_rep in v_reports or ():
        js_curves_ref = js_rep.get("curves_ref")
        js_curves_reason = js_rep.get("curves_unavailable_reason")
        if js_curves_ref is not None and not isinstance(js_curves_ref, dict):
            raise ConverterError("QC 报告 curves_ref 必须是对象")
        if js_curves_reason is not None and not isinstance(js_curves_reason, str):
            raise ConverterError("QC 报告 curves_unavailable_reason 必须是字符串")
        if js_curves_ref is not None and js_curves_reason is not None:
            raise ConverterError(
                "QC 报告 curves_ref 与 curves_unavailable_reason 不能同时出现")
        js_issues_ref = js_rep.get("issues_ref")
        if js_issues_ref is not None and not isinstance(js_issues_ref, dict):
            raise ConverterError("QC 报告 issues_ref 必须是对象")
        # `issues` 与 `issues_ref` 至少要出现一个：分块报告必须留空数组做互斥标记，
        # 未分块报告必须有内联数组（空数组表示没有问题）。
        if "issues" not in js_rep and js_issues_ref is None:
            raise ConverterError("QC 报告 issues 与 issues_ref 不能同时缺失")
        v_inline_issues = js_rep.get("issues")
        if not isinstance(v_inline_issues, list):
            raise ConverterError("QC 报告 issues 必须是数组")
        b_issues_merged = js_rep.get("issues_merged") is True
        if b_issues_merged:
            if not v_inline_issues:
                raise ConverterError("issues_merged 报告缺少内联合并问题")
            if not isinstance(js_issues_ref, dict):
                raise ConverterError("issues_merged 报告缺少 issues_ref 明细")
            if js_issues_ref.get("issues_merged") is not True:
                raise ConverterError("issues_merged 报告的 issues_ref 缺少标记")
        elif v_inline_issues and isinstance(js_issues_ref, dict):
            raise ConverterError("QC 报告 issues 与 issues_ref 不能同时非空")
        v_refs: List[Dict[str, Any]] = []
        for js_item in js_rep.get("evidence_index") or ():
            if isinstance(js_item, dict):
                v_refs.append(js_item)
        js_candidates_ref = js_rep.get("candidates_ref")
        if isinstance(js_candidates_ref, dict):
            v_refs.append(js_candidates_ref)
        if isinstance(js_curves_ref, dict):
            v_refs.append(js_curves_ref)
        if isinstance(js_issues_ref, dict):
            v_refs.append(js_issues_ref)
        for js_ref in v_refs:
            _verify_attachment_ref(js_ref, map_attachments)
        if isinstance(js_issues_ref, dict):
            _verify_issues_ref(js_issues_ref, map_attachments)


class LeRobotEventQcConverter(Converter):
    """把 READY 的 LeRobot 派生包 + 该版本标注 JSONL 跑成独立 QC 派生包。

    - 输入：HDF5 内转产生的 READY LeRobot 派生包与该版本标注 JSONL。
    - 输出：独立 QC 派生包（索引、报告、审核快照、抽检报表、provenance），`source` 指向
      被检的 LeRobot 版本；不推进源包版本（§11.2）。
    - QC 只读 raw 与标注 JSONL，不直接读 HDF5、不访问数据库。
    - 前置闸门（§7.0）在任务创建前由服务端校验（能力接口的 checkUpstreamDerivation）；
      转换器侧再复核转换报告的双摘要，缺一即失败。
    """

    name = "lerobot-event-qc"
    version = "1.0.0"

    def required_input_paths(self, v_entries: Sequence[Dict], js_parameters: Dict) -> List[str]:
        """LeRobot v3 必需条目 + 标注 JSONL + 转换报告。

        Note:
            转换报告必须下载：沙箱内没有它就无法复核上游闸门。
            旧任务（没有规划器）仍走本方法一次下载全部 v3 输入。
        """
        v_paths = list(select_required_inputs(v_entries, js_parameters))
        for js_entry in v_entries:
            str_path = str(js_entry.get("path") or "")
            if str_path.endswith("conversion/report.json"):
                v_paths.append(str_path)
            elif "/lerobot_events/" in str_path and str_path.endswith(".jsonl"):
                v_paths.append(str_path)
        return v_paths

    def initial_input_paths(self, v_entries: Sequence[Dict],
                            js_parameters: Dict) -> List[str]:
        """phase-A：只下载元数据、目标标注与转换报告，不含 data/videos。

        Args:
            v_entries: 输入 Manifest 条目。
            js_parameters: 任务参数，读唯一目标 episode 以筛选标注 JSONL。

        Returns:
            数据集根内 `meta/**`、目标标注 JSONL 与 `conversion/report.json` 的路径。

        Note:
            `meta/` 必须整体带上（info/episodes/tasks/stats）：规划器要靠 episodes
            元数据定位目标集，执行阶段也要求元数据齐全才能打开数据集。
        """
        str_root = _dataset_root(v_entries) or ""
        opt_target = _single_target_episode(js_parameters)
        v_paths: List[str] = []
        for js_entry in v_entries:
            str_path = str(js_entry.get("path") or "")
            str_role = str(js_entry.get("role") or "raw")
            str_rel = str_path[len(str_root):] if str_path.startswith(str_root) else str_path
            if str_role == "raw" and (
                    str_path == str_root + "meta/info.json" or str_rel.startswith("meta/")):
                v_paths.append(str_path)
            elif str_path.endswith("conversion/report.json"):
                v_paths.append(str_path)
            elif "/lerobot_events/" in str_path and str_path.endswith(".jsonl") \
                    and _match_target_annotation(str_path, opt_target):
                v_paths.append(str_path)
        return v_paths

    def plan_inputs(self, v_entries: List[Dict], js_parameters: Dict,
                    path_input_dir: Path) -> Dict:
        """规划目标集的数据 parquet 与逐路相机视频段。

        Args:
            v_entries: 输入 Manifest 条目（含 size/sha256）。
            js_parameters: 任务参数，读唯一目标 `episodes` 与 `quality_config`。
            path_input_dir: phase-A 下载后的输入根目录。

        Returns:
            `{episode_index, items, insufficient}`：
            - items 逐项 `{path, kind, feature, range_us, size, sha256}`，按 path 去重；
              data parquet 的 `feature=""`、`range_us=null`，视频的 `range_us` 是解码窗口。
            - insufficient 逐项 `{stream, code, reason}`，不阻断其他流。

        Raises:
            ConverterError: 目标集不唯一、数据集根不唯一、元数据缺失/不可解析，
                或数据集根越出输入目录。

        Note:
            - 无冻结配置（旧契约 0）时不选任何视频，按 info.json 的相机逐路写
              `config_body_missing`。
            - Manifest 里没有对应条目或缺少 size/sha256 时写 insufficient，不编造摘要。
            - 共享 MP4（同一路径服务多集）只出现一次：range 按目标集记录，下载按文件。
            - 只读 `path_input_dir` 下的 `meta/**`，不访问网络，也不读输入目录之外的路径。
        """
        opt_target = _single_target_episode(js_parameters)
        if opt_target is None:
            raise ConverterError("输入规划需要任务指定唯一目标 episode")
        str_root = _dataset_root(v_entries)
        if str_root is None:
            raise ConverterError("无法识别唯一的数据集根（meta/info.json）")
        path_input_root = Path(path_input_dir).resolve()
        path_root = (Path(path_input_dir) / str_root).resolve()
        try:
            path_root.relative_to(path_input_root)
        except ValueError as exc:
            raise ConverterError("数据集根越出输入目录，拒绝规划") from exc

        map_entries = {str(js_entry.get("path") or ""): js_entry
                       for js_entry in v_entries}
        js_row = _read_target_episode_row(path_root, opt_target)
        v_items: List[Dict] = []
        v_insufficient: List[Dict[str, str]] = []
        set_paths: Set[str] = set()

        def _append_item(js_item: Dict) -> None:
            """按路径去重后追加计划条目：同一文件只下载一次。"""
            str_path = str(js_item["path"])
            if str_path in set_paths:
                return
            set_paths.add(str_path)
            v_items.append(js_item)

        def _plan_stream(str_stream: str, str_relpath: str, str_kind: str,
                         str_feature: str, opt_range: Optional[List[int]]) -> None:
            """把一路流映射成计划条目；缺条目或摘要时记 insufficient。

            Args:
                str_stream: 覆盖项流名（`data` 或 `cameras/<feature>`）。
                str_relpath: 包内相对路径（不含数据集根前缀）。
                str_kind: `parquet` 或 `video`。
                str_feature: 视频特征名；parquet 为空串。
                opt_range: 视频解码窗口（微秒）；parquet 为 None。
            """
            str_path = f"{str_root}{str_relpath}"
            js_entry = map_entries.get(str_path)
            if js_entry is None:
                v_insufficient.append(_plan_insufficient(
                    str_stream, "manifest_entry_missing",
                    f"Manifest 没有登记 {str_path}"))
                return
            js_meta = _manifest_size_sha(js_entry)
            if js_meta is None:
                v_insufficient.append(_plan_insufficient(
                    str_stream, "manifest_metadata_missing",
                    f"Manifest 条目 {str_path} 缺少 size 或 sha256"))
                return
            _append_item({
                "path": str_path, "kind": str_kind, "feature": str_feature,
                "range_us": opt_range, "size": js_meta[0], "sha256": js_meta[1],
            })

        # 1) 目标集 data parquet：episodes 元数据给 chunk/file，路径布局由 LeRobot v3 固定。
        opt_data_rel = _episode_data_relpath(js_row)
        if opt_data_rel is None:
            v_insufficient.append(_plan_insufficient(
                "data", "episode_metadata_missing",
                "episodes 元数据缺少 data chunk/file 列"))
        else:
            _plan_stream("data", opt_data_rel, "parquet", "", None)

        # 2) 相机视频：配置缺失时逐路记 insufficient，不选视频。
        v_features, str_config_code = _layout_camera_features(js_parameters)
        if not v_features:
            str_reason = ("任务未冻结 cameras 布局配置（旧契约 0），无法定位逐集视频"
                          if str_config_code == "config_body_missing"
                          else "冻结配置缺少可用的 cameras 布局，无法定位逐集视频")
            for str_feature in _info_camera_features(path_root):
                v_insufficient.append(_plan_insufficient(
                    f"cameras/{str_feature}", str_config_code, str_reason))
        else:
            for str_feature in v_features:
                opt_video = _episode_video_relpath(js_row, str_feature)
                if opt_video is None:
                    v_insufficient.append(_plan_insufficient(
                        f"cameras/{str_feature}", "episode_metadata_missing",
                        "episodes 元数据缺少该相机的 chunk/file/时间戳列"))
                    continue
                str_video_rel, n_start, n_end = opt_video
                if n_start < 0 or n_start >= n_end:
                    v_insufficient.append(_plan_insufficient(
                        f"cameras/{str_feature}", "video_range_invalid",
                        f"视频段 [{n_start}, {n_end}) 不是有效的正区间"))
                    continue
                _plan_stream(f"cameras/{str_feature}", str_video_rel, "video",
                             str_feature, [n_start, n_end])
        return {"episode_index": int(opt_target), "items": v_items,
                "insufficient": v_insufficient}

    def convert(self, v_entries: List[Dict], path_input_dir: Path, path_output_dir: Path,
                js_parameters: Dict) -> List[Dict]:
        """跑 QC 并写出 QC 派生包。

        Args:
            v_entries: 输入 Manifest 条目（LeRobot 派生包 + 标注 + 转换报告）。
            path_input_dir: 输入根目录。
            path_output_dir: 产物根目录。
            js_parameters: 任务参数；读 `review_snapshots`、`review_snapshot_errors`、
                `annotator_by_episode`、抽检选项，以及任务顶层冻结后注入的
                `quality_mode`（决定索引与报告写 schema=2 还是保持 schema=1）。

        Returns:
            输出条目列表：`meta/info.json`（carry）、`qc/**` 产物（converted）。

        Raises:
            ConverterError: 数据集根不唯一、QC 转换器版本为空、转换报告缺失或摘要不全、
                QC 模块缺失、`run_qc_package` 报错，或输出里没有 raw。

        Note:
            - 审核记录的权威在引擎状态，包内只是快照；读取失败把结构化错误写进
              `qc/reviews/status.json`，与“确实没有审核记录”区分开，保证可复现性与血缘
              检查能识别缺失证据。
            - 报告与索引的 `execution.converter_version` 只取本实例声明的版本；为空时
              整个任务失败：服务端用它和结果包 `converted_by` 标签、任务 `converter_version`
              做三方核对，缺失（或回落上游转换器版本）会让核对失去依据并把 QC 身份指错。
        """
        str_version = str(self.version or "").strip()
        if not str_version:
            raise ConverterError(
                f"QC 转换器 {type(self).name or type(self).__name__} 没有声明 version，"
                "无法填写报告的 execution.converter_version")
        str_root = _dataset_root(v_entries)
        if str_root is None:
            raise ConverterError("无法识别唯一的数据集根（meta/info.json）")
        # 转换报告：必须存在且带 hdf5_digest/lerobot_digest（§7.0 上游闸门复核）。
        js_report = _load_conversion_report(v_entries, path_input_dir, str_root)
        js_prov = js_report.get("provenance") or {}
        if not js_prov.get("hdf5_digest") or not js_prov.get("lerobot_digest"):
            raise ConverterError("转换报告缺少 hdf5_digest 或 lerobot_digest（未完成标准化）")

        try:
            from qc.pipeline import QcError, run_qc_package
        except ImportError as exc:  # 缺 worker/qc 包必须可定位
            raise ConverterError(f"缺少 QC 模块（worker/qc）：{exc}") from exc

        try:
            js_result = run_qc_package(
                path_input_dir, str_root, v_entries, js_parameters, js_report,
                str_quality_mode=str(js_parameters.get("quality_mode") or ""),
                str_converter_version=str_version)
        except QcError as exc:
            raise ConverterError(str(exc)) from exc
        except (ValueError, KeyError) as exc:
            raise ConverterError(f"QC 输入不合法：{exc}") from exc

        v_output: List[Dict] = []
        # meta/info.json 引用源 Blob 作锚点（§11.2）。
        for js_entry in v_entries:
            if str(js_entry.get("path")) == str_root + "meta/info.json" and \
                    str(js_entry.get("role") or "raw") == "raw" and js_entry.get("blob_id"):
                v_output.append({"path": str(js_entry["path"]), "role": "raw",
                                 "source": "carry", "blob_id": str(js_entry["blob_id"]),
                                 "source_path": str(js_entry["path"])})
        if not any(item["role"] == "raw" for item in v_output):
            raise ConverterError("输出 Manifest 至少需要一个 raw 条目（源包含 meta/info.json）")

        def _write(str_rel: str, js_value) -> None:
            """按相对路径写产物并登记输出条目。

            Args:
                str_rel: 包内相对路径，父目录按需创建。
                js_value: 字符串按原文写入；其它对象按 UTF-8 JSON（缩进 1、末尾换行）。
            """
            path_out = path_output_dir / str_rel
            path_out.parent.mkdir(parents=True, exist_ok=True)
            if isinstance(js_value, str):
                path_out.write_text(js_value, encoding="utf-8")
            else:
                import json as _json
                path_out.write_text(_json.dumps(js_value, ensure_ascii=False, indent=1) + "\n",
                                    encoding="utf-8")
            v_output.append({"path": str_rel, "role": "auxiliary", "source": "converted",
                             "local_path": path_out})

        _write(qc_index_path(), js_result["index"])
        for js_rep in js_result["reports"]:
            # schema=2 报告把集号放在 identity 里，schema=1 才有顶层 episode_index；
            # 报告文件名两种格式都按同一集号定位。
            js_ident = js_rep.get("identity") or {}
            n_episode = int(js_ident.get("episode_index",
                                         js_rep.get("episode_index") or 0))
            _write(qc_episode_path(n_episode), js_rep)
        # 证据与候选附件（契约 §1–§4）：文本原样写入，不追加换行、不重新格式化，
        # 保证 Manifest 的 sha256/size 与报告里的 evidence_index/candidates_ref 一致。
        map_attachments: Dict[str, Dict] = {}
        for js_attachment in js_result.get("attachments") or ():
            str_att_path = _safe_attachment_rel_path(js_attachment.get("path"))
            str_text = js_attachment.get("text")
            if not isinstance(str_text, str):
                raise ConverterError(f"附件缺少文本：{str_att_path!r}")
            by_text = str_text.encode("utf-8")
            if hashlib.sha256(by_text).hexdigest() != str(js_attachment.get("sha256")) \
                    or len(by_text) != int(js_attachment.get("size") or -1):
                raise ConverterError(f"附件文本与声明摘要不一致：{str_att_path!r}")
            _write(str_att_path, str_text)
            map_attachments[str_att_path] = js_attachment
        # 报告只能引用已写出的附件；半包不发布。
        _verify_attachment_refs(js_result.get("reports") or (), map_attachments)
        # 审核记录快照（§11.2）：权威在引擎状态，这里是 Worker 经 API 读取后导出的快照
        # （runner 在父进程取得后随参数传入），供 QC 包自包含与离线分析。
        map_reviews = js_parameters.get("review_snapshots") or {}
        for str_episode, v_records in map_reviews.items():
            n_ep = int(str_episode)
            str_lines = "".join(
                json.dumps(js_rec, ensure_ascii=False, separators=(",", ":")) + "\n"
                for js_rec in v_records)
            _write(qc_reviews_path(n_ep), str_lines)
        # 读取审核记录失败不能与“确实没有审核记录”共用空数组：保留结构化错误摘要，
        # 让 QC 包的可复现性与血缘检查能区分缺失证据与空结果。
        _write("qc/reviews/status.json", {
            "schema_version": 1,
            "errors": js_parameters.get("review_snapshot_errors") or {},
        })
        from qc.report.json_report import render_html
        _write("qc/report.html", render_html(js_result["index"], js_result["reports"]))
        # 抽检报表（C-3，§10.2）：分层 + 四档比例（可被任务参数覆盖）+ 漏检/误杀率的
        # Wilson 95% 上界 + 盲审标记 + adjust_basis 统计。
        from qc.report.sampling_report import build_report
        v_rows_sampling = [dict(js_row) for js_row in (js_result.get("sampling_rows") or [])]
        map_annotator = js_parameters.get("annotator_by_episode") or {}
        for js_row in v_rows_sampling:
            js_row["operator"] = map_annotator.get(str(js_row.get("episode_index")))
        js_opts_sampling = dict(js_parameters)
        js_opts_sampling["robot"] = (js_report.get("provenance") or {}).get("recorder_profile")
        _write(qc_sampling_path(), build_report(v_rows_sampling, map_reviews, js_opts_sampling))
        # provenance：内转报告原样随 QC 包携带（血缘可追到 HDF5 源，§11.2/§12）。
        _write(qc_provenance_path(), {"conversion_report": js_report,
                                      "qc": {"qc_rule_version": js_result["index"].get("qc_rule_version"),
                                             "robot_profile_version": js_result["index"].get("robot_profile_version"),
                                             "robot_profile": js_result.get("profile")}})
        return v_output


def _load_conversion_report(v_entries: Sequence[Dict], path_input_dir: Path,
                            str_root: str) -> Dict:
    """读取 HDF5 内转写入的 `conversion/report.json`。

    Args:
        v_entries: 输入 Manifest 条目。
        path_input_dir: 输入根目录。
        str_root: 保留形参：报告按自己的 Manifest 路径查找，不拼数据集前缀。

    Returns:
        报告对象。

    Raises:
        ConverterError: 输入里没有报告、报告在本地缺失或不是合法 JSON，或路径越界。

    Note:
        报告是按 auxiliary 条目随派生包发布的。加减数据集前缀都会与下载路径
        （下载根 / entry.path）不一致（§6.3），所以这里不用 `str_root`。
    """
    import json as _json

    # qc 是下层包，按需导入以保持其他转换器不依赖它。
    try:
        from qc.io.manifest_path import ManifestPathError, resolve_manifest_path
    except ImportError as exc:
        raise ConverterError(f"缺少 QC 路径解析模块（worker/qc/io/manifest_path.py）：{exc}") from exc

    v_candidates: List[str] = []
    for js_entry in v_entries:
        str_path = str(js_entry.get("path") or "")
        if str_path.endswith("conversion/report.json"):
            v_candidates.append(str_path)
    if not v_candidates:
        raise ConverterError("输入版本不含转换报告（conversion/report.json）：非内转产生的包")
    str_rel = v_candidates[0]
    try:
        path_report = resolve_manifest_path(path_input_dir, str_rel)
    except ManifestPathError as exc:
        raise ConverterError(str(exc)) from exc
    if not path_report.is_file():
        raise ConverterError(f"转换报告在本地缺失：{str_rel}")
    try:
        return _json.loads(path_report.read_text(encoding="utf-8"))
    except ValueError as exc:
        raise ConverterError(f"转换报告不是合法 JSON：{exc}") from exc


def qc_index_path() -> str:
    """QC 索引在 QC 派生包内的相对路径。"""
    return "qc/index.json"


def qc_episode_path(n_episode: int) -> str:
    """单 episode QC 报告的相对路径；序号补零到 6 位。"""
    return f"qc/episodes/{n_episode:06d}.json"


def qc_reviews_path(n_episode: int) -> str:
    """审核记录快照的相对路径（JSONL）。"""
    return f"qc/reviews/{n_episode:06d}.jsonl"


def qc_sampling_path() -> str:
    """抽检与置信区间报表的相对路径（C-3，方案 §10.2/§11.2）。"""
    return "qc/sampling.json"


def qc_provenance_path() -> str:
    """provenance 条目的相对路径。"""
    return "meta/storage-platform/provenance.json"


_REGISTRY: Dict[str, Converter] = {}


def register(fn_register: Callable[[Dict[str, Converter]], None]) -> None:
    """把注册函数应用到内置注册表。

    Args:
        fn_register: 接收注册表字典、往里写转换器实例的函数。
    """
    fn_register(_REGISTRY)


def _builtin(registry: Dict[str, Converter]) -> None:
    """登记全部内置转换器；同名后者覆盖前者。"""
    for cls in (JsonlCompactConverter, LeRobotV3PreviewConverter,
                Hdf5ToLerobotV3Converter, LeRobotEventQcConverter):
        instance = cls()
        registry[instance.name] = instance


register(_builtin)


def get_converter(str_name: str) -> Converter:
    """按名字取转换器实例。

    Args:
        str_name: 任务里声明的转换器名。

    Returns:
        已登记的实例；实例在模块导入时创建，进程内共享。

    Raises:
        ConverterError: 名字未登记。
    """
    instance = _REGISTRY.get(str_name)
    if instance is None:
        raise ConverterError(f"未知转换器：{str_name}")
    return instance


def list_converters() -> List[Dict[str, str]]:
    """列出已登记转换器的名称与版本，供领取时的能力声明使用。

    Returns:
        按名称排序的 `{"name", "version"}` 列表；版本为空串表示实例没有声明版本。

    Note:
        每次调用都新建字典：调用方改返回值不会改动共享的注册表实例。
    """
    v_items = [{"name": str(instance.name), "version": str(instance.version)}
               for instance in _REGISTRY.values()]
    v_items.sort(key=lambda js_item: js_item["name"])
    return v_items
