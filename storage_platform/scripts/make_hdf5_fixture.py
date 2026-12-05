#!/usr/bin/env python3
"""生成 HDF5 合成 fixture：让 recorder-v0-force 的解析/时间轴/夹爪用例在没有真实样本时也能跑。

为什么需要它：真实录制样本 `data/episode_386.hdf5`（约 143 MB）是输入数据，被
`.gitignore` 忽略、不入库，CI 的干净检出上没有它；而
`worker/tests/test_converters.py` 的两条 profile 用例与
`worker/tests/test_hdf5_link_guard.py` 的样本用例原先在缺样本时整片跳过，等于长期
不执行（隐性覆盖缺口）。本脚本按这些用例的**断言反推**最小结构，生成一个确定性、
可重复、远小于 1 MB 的 HDF5。

结构（recorder-v0-force，见 `worker/sp_worker/hdf5_profile.py` 的版本注册表）：

- 无版本声明属性、无对齐键 `observations/timestamps`，但有力传感器结构标记
  `force_sensor_100hz/data` ⇒ `detect_recorder_profile` 判为
  `("recorder-v0-force", "structure")`。
- 时间轴走替代源 `force_sensor_time_ms + force_sensor_age_ms`：478 帧、跨度
  15.949 s、与 33.333 ms 理想网格的最大**间隔**偏差 25.7 ms、最小/最大间隔
  33.33/59.03 ms（对应真实样本的统计口径）。
- `observations/qpos` 的 16 维状态：左夹爪最小值 0.407、右夹爪 0.377（两次闭合都
  夹到物体、未回到 0）；`actions` 的夹爪通道只有 0/1（张开/闭合）。
- `result=success`、`fps=30.0` 由 `read_episode_metadata` 原样搬运。

生成是幂等的：每次都完整重写目标文件，所有数据集用 `track_times=False`，同一环境
下重复运行得到逐字节相同的文件；默认写入
`python/tests/fixtures/hdf5/episode_386_synthetic.hdf5`，先写临时文件再原子替换，
中途失败不会留下半个 fixture。

用法：
  python3 scripts/make_hdf5_fixture.py                 # 生成默认 fixture
  python3 scripts/make_hdf5_fixture.py --output /tmp/x.hdf5
  python3 scripts/make_hdf5_fixture.py --qc-e2e --output /tmp/qc.hdf5
  python3 scripts/make_hdf5_fixture.py --check         # 只校验已有 fixture 是否逐字节一致

退出码：0 成功；1 `--check` 不一致或写入失败。
"""

from __future__ import annotations

import argparse
import os
import sys
import tempfile
from pathlib import Path

k_repo_root = Path(__file__).resolve().parents[1]
k_default_output = (k_repo_root / "python" / "tests" / "fixtures" / "hdf5"
                    / "episode_386_synthetic.hdf5")

# 与真实样本一致的统计口径（test_converters 的断言写死这些数）。
k_n_frames = 478
k_fps = 30.0
k_span_ms = 15949.0
k_max_gap_deviation_ms = 25.7
k_age_min_ms = 18.0
k_age_step_ms = 0.1
k_age_values = 64
# 上限约束：fixture 是测试输入，必须小到能随手生成、能随仓库分发（远小于真实样本 143 MB）。
k_max_fixture_bytes = 1024 * 1024


def _frame_gaps_ms():
    """构造 477 个帧间隔：两个 25.7 ms 超差间隔 + 其余略低于理想网格。

    两个超差间隔把累计偏差推到 2×25.7=51.4 ms（> 50 ms 的断言），其余间隔比理想
    网格略短，把末帧拉回 15.949 s 的总跨度。
    """
    n_gaps = k_n_frames - 1
    f_ideal_ms = 1000.0 / k_fps
    f_big_gap_ms = f_ideal_ms + k_max_gap_deviation_ms
    f_regular_gap_ms = (k_span_ms - 2.0 * f_big_gap_ms) / (n_gaps - 2)
    return [f_big_gap_ms, f_big_gap_ms] + [f_regular_gap_ms] * (n_gaps - 2)


def build_fixture(path_output: Path, *, b_qc_e2e: bool = False) -> None:
    import h5py  # 延迟导入：仅在真正生成时才需要 h5py
    import numpy as np

    n_frames = k_n_frames
    v_gaps_ms = _frame_gaps_ms()
    arr_ms = np.concatenate([[0.0], np.cumsum(v_gaps_ms, dtype=np.float64)])

    # 替代时间源：力采样墙钟时刻 + 观测与力的偏差（偏差绝对值即误差上界）。
    arr_age_ms = np.array([k_age_min_ms + (n_i % k_age_values) * k_age_step_ms
                           for n_i in range(n_frames)], dtype=np.float64)
    arr_force_time_ms = arr_ms - arr_age_ms

    # 16 维状态：左臂/右臂给确定性的小幅值，夹爪按真实样本的两次闭合值。
    arr_qpos = np.zeros((n_frames, 16), dtype=np.float64)
    for n_col in range(16):
        arr_qpos[:, n_col] = 0.01 * n_col + np.arange(n_frames, dtype=np.float64) * 1e-5
    arr_qpos[:, 7] = 1.0
    arr_qpos[:, 15] = 1.0
    arr_qpos[100, 7] = 0.407
    arr_qpos[200, 15] = 0.377

    # 动作：夹爪通道只有 0/1（1 = 张开，0 = 闭合）。
    arr_actions = np.zeros((n_frames, 16), dtype=np.float64)
    arr_actions[:, 7] = (np.arange(n_frames) % 2).astype(np.float64)
    arr_actions[:, 15] = ((np.arange(n_frames) + 1) % 2).astype(np.float64)

    with h5py.File(path_output, "w") as handle:
        # 版本判定只靠结构标记：不写版本属性、不写对齐键 observations/timestamps。
        handle.attrs["result"] = "success"
        handle.attrs["fps"] = k_fps

        handle.create_dataset("observations/qpos", data=arr_qpos, track_times=False)
        handle.create_dataset("actions", data=arr_actions, track_times=False)
        handle.create_dataset("observations/images/cam_d435",
                              data=np.zeros((n_frames, 8, 8, 3), dtype=np.uint8),
                              track_times=False)

        # 结构标记（force profile 必需）与替代时间源。
        handle.create_dataset("force_sensor_100hz/data",
                              data=np.zeros((n_frames, 6), dtype=np.float32),
                              track_times=False)
        if b_qc_e2e:
            # 整链转换需要力采样的真实时间轴；解析层 fixture 则保持已有字节基线。
            handle.create_dataset("force_sensor_100hz/time_ms",
                                  data=arr_force_time_ms, track_times=False)
        handle.create_dataset("observations/force_sensor_time_ms",
                              data=arr_force_time_ms, track_times=False)
        handle.create_dataset("observations/force_sensor_age_ms",
                              data=arr_age_ms, track_times=False)


def write_fixture_atomically(path_output: Path, *, b_qc_e2e: bool = False) -> None:
    path_output.parent.mkdir(parents=True, exist_ok=True)
    handle_tmp = tempfile.NamedTemporaryFile(
        prefix=f".{path_output.name}.", suffix=".tmp", dir=path_output.parent, delete=False)
    path_tmp = Path(handle_tmp.name)
    handle_tmp.close()
    try:
        build_fixture(path_tmp, b_qc_e2e=b_qc_e2e)
        n_bytes = path_tmp.stat().st_size
        if n_bytes >= k_max_fixture_bytes:
            raise RuntimeError(
                f"生成的 fixture 过大（{n_bytes} 字节 >= {k_max_fixture_bytes}）；"
                "请削减帧数/图像尺寸，不要把大样本提交进仓库")
        os.replace(path_tmp, path_output)
    finally:
        if path_tmp.exists():
            path_tmp.unlink()


def _same_bytes(path_a: Path, path_b: Path) -> bool:
    return path_a.read_bytes() == path_b.read_bytes()


def main(v_argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description="生成 HDF5 合成 fixture（recorder-v0-force）")
    parser.add_argument("--output", type=Path, default=k_default_output,
                        help=f"输出路径（默认 {k_default_output}）")
    parser.add_argument("--check", action="store_true",
                        help="只校验已有 fixture 与当前生成逻辑逐字节一致，不覆盖")
    parser.add_argument("--qc-e2e", action="store_true",
                        help="补齐力采样时间戳，供真实 Worker 内转与 QC 整链使用")
    js_args = parser.parse_args(v_argv[1:])
    path_output = js_args.output.expanduser()

    if js_args.check:
        if not path_output.is_file():
            print(f"错误：fixture 不存在：{path_output}", file=sys.stderr)
            return 1
        with tempfile.TemporaryDirectory(prefix="sp-hdf5-fixture-") as str_dir:
            path_tmp = Path(str_dir) / path_output.name
            build_fixture(path_tmp, b_qc_e2e=js_args.qc_e2e)
            if not _same_bytes(path_tmp, path_output):
                print(f"错误：fixture 与生成逻辑不一致（非幂等或已过期）：{path_output}",
                      file=sys.stderr)
                return 1
        print(f"OK fixture 与生成逻辑逐字节一致：{path_output}")
        return 0

    write_fixture_atomically(path_output, b_qc_e2e=js_args.qc_e2e)
    print(f"已生成 HDF5 合成 fixture：{path_output}（{path_output.stat().st_size} 字节）")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
