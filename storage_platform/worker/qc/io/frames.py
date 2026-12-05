"""QC 帧边界解析与流式分片读取（方案 §6.2）。

每条约束都对应一类会静默产出错误结论的退化。

- 边界只能用**完整键对**：LeRobot v3 是 `dataset_from_index/dataset_to_index`，旧式是
  `data_from_index/data_to_index`。混搭前后键会拼出另一段区间；任一半缺或没有完整对时
  若静默退成全量扫描，QC 会把别的 episode 的帧算进本 episode。
- 帧数据必须含全局 `index`：按 `[from,to)` 过滤时先保留 index 再按 `v_columns` 投影；
  顺序颠倒会把筛选依据投影掉，过滤随之失效。
- `episode_index` 是校验列而不是输出列：它可能不在 `v_columns` 里，但数据集实际带该列时，
  内部读取与校验前的投影都必须保留它，否则跨 episode 帧混入永远查不出来；对外裁剪只能
  在 `validate_episode_frames` 通过之后做。
- 段表（分片 row group 的 index 范围）一轮只建一次并在整轮共享；episode 按全局边界顺序
  读取，每个分片顺序解码一次后分发对应片段，不按 episode 重读全仓（原为 O(E×N)）。
- 解码按 row group 进行并按 `k_frame_batch_rows` 分批，进程内只保留当前段与本次请求的
  切片；单 episode 仍需自身帧内存。
- 段范围或请求范围乱序、重叠时直接输入失败：宁可任务失败，也不猜顺序、不重排原始时间戳。
- 缺 pyarrow 明确失败（QcInputError），不退化成全量读或静默跳过。
"""

from __future__ import annotations

from dataclasses import dataclass, field
from pathlib import Path
from typing import Any, Callable, Dict, List, Optional, Sequence, Tuple

from .errors import QcInputError

# 一批最多解码的行数：控制峰值内存（§6.2）。
k_frame_batch_rows = 65536
# 完整键对：v3 优先，旧式兼容；两者都在且不一致即输入错误。
k_bounds_pair_v3 = ("dataset_from_index", "dataset_to_index")
k_bounds_pair_legacy = ("data_from_index", "data_to_index")
k_index_column = "index"
k_episode_column = "episode_index"


def as_index_value(opt_value: Any, str_key: str) -> Optional[int]:
    """把边界键值转成非负整数；None 表示键缺失。

    Args:
        opt_value: 元数据里取到的原始键值。
        str_key: 键名，只用于报错信息。

    Returns:
        非负整数；键缺失时为 None。

    Raises:
        QcInputError: 值为负、非整数、布尔或字符串。

    Note:
        布尔与字符串单独拦下：它们能通过数值转换，会把瞎填的键当成合法边界。
    """
    if opt_value is None:
        return None
    if isinstance(opt_value, (bool, str)):
        raise QcInputError(f"帧边界 {str_key} 必须是整数：{opt_value!r}")
    try:
        f_value = float(opt_value)
    except (TypeError, ValueError) as exc:
        raise QcInputError(f"帧边界 {str_key} 必须是整数：{opt_value!r}") from exc
    if not f_value.is_integer():
        raise QcInputError(f"帧边界 {str_key} 必须是整数：{opt_value!r}")
    n_value = int(f_value)
    if n_value < 0:
        raise QcInputError(f"帧边界 {str_key} 不能为负：{opt_value!r}")
    return n_value


def resolve_frame_bounds(js_meta: Dict[str, Any]) -> Tuple[int, int]:
    """解析该 episode 的全局帧区间 `[from, to)`（§6.2）。

    Args:
        js_meta: episode 元数据。

    Returns:
        全局帧区间 `(from, to)`，右端不含。

    Raises:
        QcInputError: 键对不完整、两套键对并存且不一致、两套都缺，或 to < from。
    """
    map_pairs: Dict[str, Optional[Tuple[int, int]]] = {}
    for str_pair, (str_from_key, str_to_key) in (("v3", k_bounds_pair_v3),
                                                 ("legacy", k_bounds_pair_legacy)):
        opt_from = as_index_value(js_meta.get(str_from_key), str_from_key)
        opt_to = as_index_value(js_meta.get(str_to_key), str_to_key)
        if (opt_from is None) != (opt_to is None):
            str_missing = str_to_key if opt_from is not None else str_from_key
            raise QcInputError(f"帧边界键对不完整（{str_pair}）：缺少 {str_missing}")
        map_pairs[str_pair] = None if opt_from is None else (opt_from, opt_to)
    opt_v3 = map_pairs["v3"]
    opt_legacy = map_pairs["legacy"]
    if opt_v3 is None and opt_legacy is None:
        raise QcInputError(
            "缺少完整的帧边界键对（dataset_from_index/dataset_to_index 或 "
            "data_from_index/data_to_index）：不静默按全量扫描")
    if opt_v3 is not None and opt_legacy is not None and opt_v3 != opt_legacy:
        raise QcInputError(f"两套帧边界键对并存且不一致：v3={opt_v3} legacy={opt_legacy}")
    n_from, n_to = opt_v3 if opt_v3 is not None else opt_legacy
    if n_to < n_from:
        raise QcInputError(f"帧边界 to<from：[{n_from}, {n_to})")
    return n_from, n_to


@dataclass(frozen=True)
class FrameSegment:
    """一个可独立解码的段：分片文件里的一个 row group（index 范围含两端）。"""

    str_source: str
    n_ordinal: int
    n_first_index: int
    n_last_index: int
    map_locator: Dict[str, Any] = field(default_factory=dict)

    def to_locator(self) -> Dict[str, Any]:
        """转成解码器使用的定位字典。

        Returns:
            含 `source`、`ordinal` 与段自带定位键的字典。
        """
        return {"source": self.str_source, "ordinal": self.n_ordinal, **self.map_locator}


def validate_segments(v_segments: Sequence[FrameSegment]) -> None:
    """校验段表严格升序且不重叠，否则请求区间映射不到确定的行（§6.2）。

    Args:
        v_segments: 按解码顺序排列的段。

    Raises:
        QcInputError: 段内 index 区间非法，或段间乱序、重叠。
    """
    n_prev_last: Optional[int] = None
    for js_segment in v_segments:
        if js_segment.n_last_index < js_segment.n_first_index:
            raise QcInputError(f"段的 index 区间非法：{js_segment}")
        if n_prev_last is not None and js_segment.n_first_index <= n_prev_last:
            raise QcInputError(
                f"段区间乱序或重叠：{js_segment.str_source}#{js_segment.n_ordinal} "
                f"[{js_segment.n_first_index}, {js_segment.n_last_index}] 紧跟在末尾 {n_prev_last} 之后")
        n_prev_last = js_segment.n_last_index


class StreamingFrameReader:
    """按全局 index 升序、每次运行独占的流式分片读取器（§6.2）。

    - 请求范围必须严格升序且互不重叠，乱序或重叠即输入错误。
    - 段最多解码一次：跨 episode 的同一 row group 复用已解码行。
    - 调用方按 episode 全局边界顺序请求，读取次数即每个分片顺序解码一次。
    - 实例带游标状态，不能在多次运行之间共享。
    """

    def __init__(self, v_segments: Sequence[FrameSegment],
                 fn_read_segment: Callable[[Dict[str, Any], Optional[List[str]]],
                                           List[Dict[str, Any]]],
                 v_columns: Optional[Sequence[str]] = None) -> None:
        """建立读取器并校验段表。

        Args:
            v_segments: 段表，构造时即校验顺序与重叠。
            fn_read_segment: 解码回调，入参为段定位字典与列投影。
            v_columns: 调用方关心的列；None 表示全部列。

        Raises:
            QcInputError: 段表乱序或重叠。
        """
        self.m_v_segments = list(v_segments)
        validate_segments(self.m_v_segments)
        self.m_fn_read_segment = fn_read_segment
        self.m_v_columns = None if v_columns is None else list(v_columns)
        self.m_n_segment_cursor = 0
        self.m_opt_loaded_ordinal: Optional[int] = None
        self.m_v_loaded_rows: List[Dict[str, Any]] = []
        self.m_opt_prev_to: Optional[int] = None
        self.m_map_decode_counts: Dict[str, int] = {}

    def decode_counts(self) -> Dict[str, int]:
        """返回每段的解码次数，用于诊断与回归；共享段表后每段应为 1。

        Returns:
            段键 `source#ordinal` 到解码次数的映射。
        """
        return dict(self.m_map_decode_counts)

    def read_columns(self) -> Optional[List[str]]:
        """返回传给解码器的列投影：必含 index 与 episode_index，其余按 v_columns 收窄。

        Returns:
            列名列表；`v_columns` 为 None 时返回 None，表示读全部列。

        Note:
            解码器或数据集没有 `episode_index` 时，由 `read_parquet_segment` 按实际
            schema 过滤掉，这里不预先剔除。
        """
        if self.m_v_columns is None:
            return None
        v_read = [k_index_column, k_episode_column]
        v_read.extend(str_name for str_name in self.m_v_columns
                      if str_name not in (k_index_column, k_episode_column))
        return v_read

    def _segment_rows(self, n_ordinal: int) -> List[Dict[str, Any]]:
        """取某段的全部行，必要时解码一次并缓存。

        Args:
            n_ordinal: 段在段表里的序号。

        Returns:
            该段的行；进程内只保留最近一个段。
        """
        if self.m_opt_loaded_ordinal == n_ordinal:
            return self.m_v_loaded_rows
        js_segment = self.m_v_segments[n_ordinal]
        v_rows = list(self.m_fn_read_segment(js_segment.to_locator(), self.read_columns()))
        str_key = f"{js_segment.str_source}#{js_segment.n_ordinal}"
        self.m_map_decode_counts[str_key] = self.m_map_decode_counts.get(str_key, 0) + 1
        # 内存纪律：只保留当前段，换段即释放上一段（§6.2 的"最多两个 row-group"以内）。
        self.m_opt_loaded_ordinal = n_ordinal
        self.m_v_loaded_rows = v_rows
        return v_rows

    def read_range(self, n_from: int, n_to: int) -> List[Dict[str, Any]]:
        """读 `[from, to)` 的帧，范围必须严格升序且与上次不重叠（§6.2）。

        Args:
            n_from: 起始全局 index（含）。
            n_to: 结束全局 index（不含）。

        Returns:
            落在区间内的行，已按 `v_columns` 投影但保留 index 与 episode_index。

        Raises:
            QcInputError: 区间非法（to < from），或与上次请求重叠、乱序。
        """
        n_from = int(n_from)
        n_to = int(n_to)
        if n_to < n_from:
            raise QcInputError(f"请求的帧区间非法：[{n_from}, {n_to})")
        if self.m_opt_prev_to is not None and n_from < self.m_opt_prev_to:
            raise QcInputError(
                f"帧读取乱序或重叠：本次 [{n_from}, {n_to}) 早于上次结束 {self.m_opt_prev_to}；"
                "episode 必须按全局边界顺序处理")
        self.m_opt_prev_to = n_to
        if n_to == n_from:
            return []
        v_out: List[Dict[str, Any]] = []
        n_idx = self.m_n_segment_cursor
        while n_idx < len(self.m_v_segments):
            js_segment = self.m_v_segments[n_idx]
            if js_segment.n_last_index < n_from:
                n_idx += 1
                continue
            if js_segment.n_first_index >= n_to:
                break
            for js_row in self._segment_rows(n_idx):
                opt_index = js_row.get(k_index_column)
                if opt_index is None or not n_from <= int(opt_index) < n_to:
                    continue
                v_out.append(self._project(js_row))
            if js_segment.n_last_index < n_to:
                n_idx += 1
            else:
                # 该段还没用完：保持当前游标，下一次请求继续复用它的解码结果。
                break
        self.m_n_segment_cursor = n_idx
        return v_out

    def _project(self, js_row: Dict[str, Any]) -> Dict[str, Any]:
        """按 v_columns 收窄，但保留 index 与 episode_index。

        Args:
            js_row: 解码得到的一行。

        Returns:
            投影后的行。

        Note:
            调用方还要用这两列做 episode 级校验，最终对外投影由
            `loader.iter_episode_frames` 在校验之后完成（§6.2）。
        """
        if self.m_v_columns is None:
            return dict(js_row)
        set_keep = set(self.m_v_columns) | {k_index_column, k_episode_column}
        return {str_key: js_value for str_key, js_value in js_row.items() if str_key in set_keep}


def import_pyarrow():
    """按需导入 pyarrow，缺依赖时明确失败（§6.2）。

    Returns:
        `pyarrow.parquet` 模块。

    Raises:
        QcInputError: 未安装 pyarrow。
    """
    try:
        import pyarrow.parquet as pq  # noqa: PLC0415
    except ImportError as exc:
        raise QcInputError(
            "缺少 pyarrow：QC 读取 LeRobot parquet 需要它（列投影与 row-group 统计）") from exc
    return pq


def _row_group_index_range(js_row_group) -> Optional[Tuple[int, int]]:
    """取 row group 的 index 范围，优先用统计信息。

    Args:
        js_row_group: pyarrow 的 row group 元数据。

    Returns:
        `(min, max)`；没有 index 列或统计缺失时返回 None，由调用方扫列。
    """
    for n_col in range(js_row_group.num_columns):
        js_column = js_row_group.column(n_col)
        if str(getattr(js_column, "path", "")) != k_index_column:
            continue
        js_stats = getattr(js_column, "statistics", None)
        if js_stats is not None and bool(getattr(js_stats, "has_min_max", False)):
            return int(js_stats.min), int(js_stats.max)
        return None
    return None


def build_parquet_shard_index(path_dir: Path) -> List[FrameSegment]:
    """一次建立段表（§6.2）：优先 row-group 统计，统计缺失时只扫该段的 index 列。

    Args:
        path_dir: 派生包目录，递归查找 `*.parquet`。

    Returns:
        按 index 升序、互不重叠的段列表。

    Raises:
        QcInputError: 没有 parquet 文件、缺全局 index 列，或段表乱序重叠。
    """
    pq = import_pyarrow()
    v_files = sorted(path_dir.rglob("*.parquet"))
    if not v_files:
        raise QcInputError(f"缺少 data/**.parquet：{path_dir}")
    v_segments: List[FrameSegment] = []
    for path_file in v_files:
        js_parquet = pq.ParquetFile(path_file)
        js_metadata = js_parquet.metadata
        # 没有全局 index 就没法把请求区间映射到行；提前拒绝，别等读出来再猜。
        if k_index_column not in {str(name) for name in js_parquet.schema_arrow.names}:
            raise QcInputError(f"帧数据缺少全局 index 列：{path_file}")
        for n_ordinal in range(js_metadata.num_row_groups):
            js_row_group = js_metadata.row_group(n_ordinal)
            if int(js_row_group.num_rows) == 0:
                continue  # 空 row group 不携带帧，跳过不影响段序
            opt_range = _row_group_index_range(js_row_group)
            if opt_range is None:
                # 统计缺失：只读该段的 index 列一次（列投影），不读其它列、也不全表扫描。
                arr_column = js_parquet.read_row_group(
                    n_ordinal, columns=[k_index_column]).column(k_index_column)
                import pyarrow.compute as pc  # noqa: PLC0415

                opt_range = (int(pc.min(arr_column).as_py()), int(pc.max(arr_column).as_py()))
            v_segments.append(FrameSegment(
                str_source=str(path_file.relative_to(path_dir)), n_ordinal=n_ordinal,
                n_first_index=opt_range[0], n_last_index=opt_range[1],
                map_locator={"path": str(path_file)}))
    if not v_segments:
        raise QcInputError(f"data/**.parquet 里没有可定位的 index 段：{path_dir}")
    validate_segments(v_segments)
    return v_segments


def read_parquet_segment(js_locator: Dict[str, Any],
                         v_columns: Optional[List[str]] = None) -> List[Dict[str, Any]]:
    """解码一个 row group，按 k_frame_batch_rows 分批，不物化整表（§6.2）。

    Args:
        js_locator: 段定位字典，含 `path` 与 `ordinal`。
        v_columns: 调用方关心的列；None 表示全部列。

    Returns:
        该段的行列表。

    Raises:
        QcInputError: 缺少全局 index 列（无法按区间过滤）。

    Note:
        列投影必含 index；数据集实际带 episode_index 时也一并保留。
    """
    pq = import_pyarrow()
    str_path = str(js_locator.get("path") or "")
    n_ordinal = int(js_locator.get("ordinal") or 0)
    js_parquet = pq.ParquetFile(str_path)
    set_names = {str(name) for name in js_parquet.schema_arrow.names}
    if k_index_column not in set_names:
        # 没有全局 index 就无法按 [from,to) 过滤；这时更不能"读全量再猜"。
        raise QcInputError(f"帧数据缺少全局 index 列：{str_path}")
    if v_columns is None:
        v_read: Optional[List[str]] = None
    else:
        # 校验列（index/episode_index）与调用方的 v_columns 都要按数据集实际 schema 过滤：
        # 老数据集没有 episode_index 时不能把不存在的列交给 pyarrow，也不能因此失败。
        v_read = []
        for str_name in [k_index_column, k_episode_column, *v_columns]:
            if str_name in set_names and str_name not in v_read:
                v_read.append(str_name)
    v_rows: List[Dict[str, Any]] = []
    for js_batch in js_parquet.iter_batches(batch_size=k_frame_batch_rows,
                                            row_groups=[n_ordinal], columns=v_read):
        v_rows.extend(js_batch.to_pylist())
    return v_rows


def validate_episode_frames(js_meta: Dict[str, Any], v_frames: Sequence[Dict[str, Any]]) -> None:
    """episode 级帧校验：index 唯一、episode_index 一致、帧数符合 meta（§6.2）。

    Args:
        js_meta: episode 元数据，提供 episode_index、length 与帧边界。
        v_frames: 该 episode 的帧。

    Raises:
        QcInputError: 缺 index 列、index 重复、混入别的 episode 的帧，或帧数与 meta 不符。

    Note:
        仅当数据集实际带 episode_index 列时才校验该列。
    """
    n_episode = as_index_value(js_meta.get(k_episode_column), k_episode_column)
    set_index = set()
    for js_row in v_frames:
        opt_index = js_row.get(k_index_column)
        if opt_index is None:
            raise QcInputError(f"episode {n_episode} 的帧缺少全局 index 列")
        n_index = int(opt_index)
        if n_index in set_index:
            raise QcInputError(f"episode {n_episode} 帧区间内 index 重复：{n_index}")
        set_index.add(n_index)
        if n_episode is not None and k_episode_column in js_row:
            opt_episode = js_row[k_episode_column]
            # 列存在就必须能证明归属；空值无法排除混入，按输入错误处理而不是放行。
            if opt_episode is None or int(opt_episode) != n_episode:
                raise QcInputError(
                    f"episode {n_episode} 的帧里混入 episode_index={opt_episode}："
                    "缺帧不得借别的 episode 填满")
    n_from, n_to = resolve_frame_bounds(js_meta)
    opt_length = as_index_value(js_meta.get("length"), "length")
    n_expected = n_to - n_from if opt_length is None else opt_length
    if len(v_frames) != n_expected:
        raise QcInputError(
            f"episode {n_episode} 的帧数 {len(v_frames)} 与 meta length {n_expected} 不一致"
            "（空 episode 只允许在合法 length=0 时出现）")
