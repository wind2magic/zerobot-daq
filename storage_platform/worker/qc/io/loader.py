"""QC 输入加载与 schema 校验（B-1，方案 §7.0、§11.2）。

- QC 只读已发布的 LeRobot 派生包（`raw` 条目）与该版本的标注 JSONL，不直接读 HDF5，
  不访问数据库或 ChunkStore（§7）。
- 本模块把包内文件读成纯 Python 结构，规则层可在无 pandas/LeRobot 的环境里单测。
- 产物结构（LeRobot v3）：
  - `meta/info.json`：数据集信息（fps、features、codebase_version）
  - `meta/episodes/**/*.parquet`：每 episode 的长度与各相机视频段位置
  - `data/**/*.parquet`：逐帧 state/action/timestamp
  - `annotations/lerobot_events/v{1,2}/episode-{index:06d}.jsonl`：人工事件与 episode 记录
- 所有本地读取都走 `resolve_local_path`：越出下载根（含逃逸链接）按输入错误失败（§6.3）。
"""

from __future__ import annotations

import hashlib
import json
from pathlib import Path
from typing import Any, Dict, List, Optional

from . import frames
from .errors import QcInputError
from .manifest_path import ManifestPathError, resolve_manifest_path

# 再导出：既有调用方（pipeline 等）仍按 `loader.QcInputError` 使用同一类型。
__all__ = ["QcInputError", "canvas_digest", "dataset_root", "find_annotation_entries",
           "iter_episode_frames", "load_episode_annotations", "load_info",
           "parse_annotation_jsonl", "read_episode_frames", "read_episode_meta",
           "resolve_local_path"]


def resolve_local_path(path_input_dir: Path, str_rel: str) -> Path:
    """把 Manifest 相对路径解析到下载根内的本地文件。

    Args:
        path_input_dir: 下载根。
        str_rel: Manifest 里记录的完整相对路径。

    Returns:
        下载根内的逻辑路径。

    Raises:
        QcInputError: 路径越出下载根、是绝对路径或含非法段（§6.3）。

    Note:
        下载按 `下载根 / entry["path"]` 落盘，这里不做数据集根裁剪；越界必须拒绝，
        否则 QC 会读到任务目录之外的文件。
    """
    try:
        return resolve_manifest_path(path_input_dir, str_rel)
    except ManifestPathError as exc:
        raise QcInputError(str(exc)) from exc


def dataset_root(v_entries: List[Dict[str, Any]]) -> str:
    """识别唯一的 LeRobot v3 数据集根。

    Args:
        v_entries: Manifest 条目。

    Returns:
        以 `meta/info.json` 结尾、`role=raw` 的路径去掉该后缀后的前缀，可能为空串。

    Raises:
        QcInputError: 候选根不是恰好一个。
    """
    v_roots = set()
    for js_entry in v_entries:
        str_path = str(js_entry.get("path") or "")
        if str(js_entry.get("role") or "raw") != "raw":
            continue
        if str_path.endswith("meta/info.json"):
            v_roots.add(str_path[: -len("meta/info.json")])
    if len(v_roots) != 1:
        raise QcInputError(f"无法识别唯一的数据集根（role=raw 的 meta/info.json）：{sorted(v_roots)}")
    return next(iter(v_roots))


def load_info(path_input_dir: Path, str_root: str) -> Dict[str, Any]:
    """读取并校验 `meta/info.json`。

    Args:
        path_input_dir: 下载根。
        str_root: 数据集根前缀，可为空串。

    Returns:
        info.json 的内容。

    Raises:
        QcInputError: 文件缺失、不是合法 JSON，或 `codebase_version` 不是 v3.x。

    Note:
        数据集根只用于拼数据集内部路径，但仍经 `resolve_local_path`：根自身带 `..`
        时不得把读取点挪到下载根之外。
    """
    path_info = resolve_local_path(path_input_dir, str_root + "meta/info.json")
    if not path_info.is_file():
        raise QcInputError("缺少 meta/info.json")
    try:
        js_info = json.loads(path_info.read_text(encoding="utf-8"))
    except ValueError as exc:
        raise QcInputError(f"meta/info.json 不是合法 JSON：{exc}") from exc
    str_codebase = str(js_info.get("codebase_version") or "")
    if not str_codebase.startswith("v3"):
        raise QcInputError(f"仅支持 LeRobot v3.x，当前 codebase_version={str_codebase!r}")
    return js_info


def find_annotation_entries(v_entries: List[Dict[str, Any]]) -> Dict[int, Dict[str, Any]]:
    """挑出标注 JSONL 条目，按 episode 序号索引。

    Args:
        v_entries: Manifest 条目。

    Returns:
        `{episode_index: 条目}`；同一 episode 同时有 v1 与 v2 时取 v2。

    Note:
        v2 路径是 `annotations/lerobot_events/v2/episode-NNNNNN.jsonl`，v1 同结构。
        提交写 v2 并移除 v1 入口，旧包可能仍有 v1，需要时由读取侧上转换。
    """
    import re

    map_v2: Dict[int, Dict[str, Any]] = {}
    map_v1: Dict[int, Dict[str, Any]] = {}
    re_ep = re.compile(r"episode-(\d+)\.jsonl$")
    for js_entry in v_entries:
        str_path = str(js_entry.get("path") or "")
        if "/lerobot_events/" not in str_path or not str_path.endswith(".jsonl"):
            continue
        js_match = re_ep.search(str_path)
        if not js_match:
            continue
        n_index = int(js_match.group(1))
        if "/v2/" in str_path:
            map_v2[n_index] = js_entry
        elif "/v1/" in str_path:
            map_v1[n_index] = js_entry
    js_out = dict(map_v1)
    js_out.update(map_v2)  # v2 覆盖 v1
    return js_out


def parse_annotation_jsonl(str_text: str) -> Dict[str, Any]:
    """解析标注 JSONL 文本。

    Args:
        str_text: 整个 JSONL 文件的内容；空行被忽略。

    Returns:
        `{episode, events, schema_version}`。v2 首行是 episode 记录，其后是事件；
        v1 没有 episode 记录，`episode` 为 None。

    Raises:
        QcInputError: 存在非法 JSON 行。

    Note:
        只有首行允许是 episode 记录，其余一律按事件收集；`schema_version` 取最后一次
        出现的值，缺省沿用上一行的值。
    """
    js_episode: Optional[Dict[str, Any]] = None
    v_events: List[Dict[str, Any]] = []
    n_schema = 1
    b_first = True
    for str_line in str_text.splitlines():
        str_line = str_line.strip()
        if not str_line:
            continue
        try:
            js_line = json.loads(str_line)
        except ValueError as exc:
            raise QcInputError(f"标注 JSONL 存在非法 JSON 行：{exc}") from exc
        n_schema = int(js_line.get("schema_version") or n_schema)
        if b_first and str(js_line.get("record") or "") == "episode":
            js_episode = js_line
            b_first = False
            continue
        b_first = False
        v_events.append(js_line)
    return {"episode": js_episode, "events": v_events, "schema_version": n_schema}


def load_episode_annotations(path_input_dir: Path, str_root: str, n_episode: int,
                             js_entry: Optional[Dict[str, Any]]) -> Dict[str, Any]:
    """读某 episode 的标注。

    Args:
        path_input_dir: 下载根。
        str_root: 数据集根前缀。保留形参：标注条目按自身完整路径解析，不拼数据集根。
        n_episode: 保留形参：错误信息里给出的是条目路径，本函数不再引用序号。
        js_entry: `find_annotation_entries` 给出的条目；None 表示该 episode 未标注。

    Returns:
        `parse_annotation_jsonl` 的结果；未标注时 `{episode: None, events: [],
        schema_version: 2}`。

    Raises:
        QcInputError: 条目在本地缺失，或内容不是合法 JSONL。

    Note:
        标注条目用完整 Manifest 相对路径：剥掉数据集根会与下载路径
        （下载根 / entry.path）不一致，数据集根非空时必然找不到文件（§6.3）。
    """
    if js_entry is None:
        return {"episode": None, "events": [], "schema_version": 2}
    # 标注条目按完整 Manifest 相对路径解析，不拼数据集根：否则与下载路径不一致。
    str_rel = str(js_entry.get("path") or "")
    path_jsonl = resolve_local_path(path_input_dir, str_rel)
    if not path_jsonl.is_file():
        raise QcInputError(f"标注条目在本地缺失：{str_rel}")
    return parse_annotation_jsonl(path_jsonl.read_text(encoding="utf-8"))


def canvas_digest(v_items: List[Any]) -> str:
    """对任意 JSON 可序列化结构做规范摘要（用于 annotation_digest 的本地复算）。

    Args:
        v_items: 待摘要的结构。

    Returns:
        小写十六进制 SHA-256；键排序、UTF-8、无多余空白，因此与字段顺序无关。
    """
    str_canonical = json.dumps(v_items, sort_keys=True, ensure_ascii=False, separators=(",", ":"))
    return hashlib.sha256(str_canonical.encode("utf-8")).hexdigest()


def read_episode_meta(path_input_dir: Path, str_root: str) -> Dict[int, Dict[str, Any]]:
    """读 `meta/episodes` 分片，按 episode 序号返回元数据行。

    Args:
        path_input_dir: 下载根。
        str_root: 数据集根前缀。

    Returns:
        `{episode_index: {列名: 标量}}`，含 `length`、`data_from_index`、
        `data_to_index` 与各相机的视频段列。

    Raises:
        QcInputError: 缺 pandas、缺分片文件或分片不可读。

    Note:
        pandas 延迟导入：只有真正读数据集的环境才需要它，缺依赖即报错，不静默跳过。
    """
    try:
        import pandas as pd  # noqa: PLC0415
    except ImportError as exc:
        raise QcInputError("缺少 pandas：QC 读取 LeRobot parquet 需要它") from exc
    path_dir = resolve_local_path(path_input_dir, str_root + "meta/episodes")
    v_files = sorted(path_dir.rglob("*.parquet"))
    if not v_files:
        raise QcInputError("缺少 meta/episodes/**.parquet")
    map_out: Dict[int, Dict[str, Any]] = {}
    for path_file in v_files:
        df = pd.read_parquet(path_file)
        for rec in df.to_dict(orient="records"):
            n_index = int(rec.get("episode_index"))
            map_out[n_index] = {str(k): _scalar(v) for k, v in rec.items()}
    return map_out


def iter_episode_frames(path_input_dir: Path, str_root: str,
                        map_meta: Dict[int, Dict[str, Any]],
                        v_episodes: List[int],
                        v_columns: Optional[List[str]] = None):
    """按全局边界顺序逐个产出 episode 的逐帧数据（§6.2）。

    Args:
        path_input_dir: 下载根。
        str_root: 数据集根前缀。
        map_meta: `read_episode_meta` 的结果，提供每个 episode 的全局帧区间。
        v_episodes: 要产出的 episode 序号。
        v_columns: 对外投影的列；None 表示全部保留。投影发生在全部校验之后，
            `index` 与 `episode_index` 在校验阶段始终保留。

    Yields:
        `(episode_index, frames)`，frames 是逐帧字典列表。

    Raises:
        QcInputError: 分片缺失、布局无法证明，或 episode 帧数与元数据不一致。

    Note:
        整轮只建一次段表，每个分片顺序解码一次后分发对应片段，调用方逐个消费，不会把
        整仓 DataFrame 留在内存里。顺序按全局边界（起点相同再按序号），乱序或重叠直接
        报错，不猜顺序、不重排时间戳。
    """
    path_dir = resolve_local_path(path_input_dir, str_root + "data")
    v_bounds = [(frames.resolve_frame_bounds(map_meta.get(n_ep) or {}), n_ep)
                for n_ep in v_episodes]
    v_bounds.sort(key=lambda js_item: (js_item[0][0], js_item[1]))
    v_segments = frames.build_parquet_shard_index(path_dir)
    reader = frames.StreamingFrameReader(v_segments, frames.read_parquet_segment, v_columns)
    for js_bounds, n_ep in v_bounds:
        v_rows = reader.read_range(js_bounds[0], js_bounds[1])
        frames.validate_episode_frames(map_meta.get(n_ep) or {}, v_rows)
        # 过滤/校验都用到 index 与 episode_index；对外按 v_columns 投影放在全部校验之后
        # （§6.2 的"先保留校验列筛选，再按 v_columns 投影"），调用方不请求时不外泄。
        if v_columns is not None:
            set_keep = {str_name for str_name in v_columns}
            v_rows = [{str_key: js_value for str_key, js_value in js_row.items()
                       if str_key in set_keep} for js_row in v_rows]
        yield n_ep, v_rows


def read_episode_frames(path_input_dir: Path, str_root: str, js_meta: Dict[str, Any],
                        v_columns: Optional[List[str]] = None) -> List[Dict[str, Any]]:
    """读单个 episode 的逐帧数据（timestamp/state/action 等）。

    Args:
        path_input_dir: 下载根。
        str_root: 数据集根前缀。
        js_meta: 该 episode 的元数据行，需含 `episode_index` 与全局帧区间。
        v_columns: 对外投影的列；None 表示全部保留。

    Returns:
        逐帧字典列表；元数据里读不到区间时返回空列表。

    Note:
        单条便捷入口：建一次段表、读一个全局区间。批量场景用 `iter_episode_frames`，
        否则每个 episode 都要重扫一遍分片目录（O(E×N)）。
    """
    n_episode = int(js_meta.get("episode_index") or 0)
    for _n_ep, v_rows in iter_episode_frames(path_input_dir, str_root, {n_episode: js_meta},
                                             [n_episode], v_columns):
        return v_rows
    return []


def _scalar(v: Any) -> Any:
    """把 numpy 标量/数组还原成 Python 原生值，便于 JSON 序列化与比较。"""
    import numpy as np

    if isinstance(v, np.generic):
        return v.item()
    if isinstance(v, np.ndarray):
        return v.tolist()
    return v



