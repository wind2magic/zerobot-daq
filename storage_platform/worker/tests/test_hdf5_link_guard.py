"""用户上传的 HDF5 不得经外链/VDS/external dataset 读出 Worker 主机文件。

判别性：撤销
`assert_no_external_links` 的调用后，external dataset 用例必须失败——哨兵文件内容会被
当作帧数据读出（多数用例用 h5py.Dataset 读取探针断言"目标内容从未被读出"）。
"""

from __future__ import annotations

import importlib.util
import sys
import types
from pathlib import Path
from typing import List

import pytest

k_repo_root = Path(__file__).resolve().parents[2]
k_tools_path = k_repo_root / "tools" / "hdf5_to_lerobot.py"
k_sample_hdf5 = k_repo_root / "data" / "episode_386.hdf5"
# 真实样本不入库（data/ 被 .gitignore 忽略）；干净检出用合成 fixture 覆盖同一检查。
k_fixture_hdf5 = (k_repo_root / "python" / "tests" / "fixtures" / "hdf5"
                  / "episode_386_synthetic.hdf5")

# 哨兵：若被拒绝的文件仍能读出主机文件，该串的字节会出现在 (4,16) float32 数据里。
k_sentinel_prefix = b"SP-P0-5-SENTINEL-HOST-SECRET-"
k_sentinel_n_bytes = 4 * 16 * 4  # 与 (4,16) float32 外部数据集等长


def _h5py_np():
    h5py = pytest.importorskip("h5py")
    np = pytest.importorskip("numpy")
    return h5py, np


def _write_sentinel(path_target: Path) -> Path:
    by = k_sentinel_prefix * (k_sentinel_n_bytes // len(k_sentinel_prefix) + 1)
    path_target.write_bytes(by[:k_sentinel_n_bytes])
    return path_target


@pytest.fixture()
def read_spy(monkeypatch):
    """记录 `h5py.Dataset` 的每一次读取（名字）；用于断言被拒文件的内容未被读出。

    两条 Python 读路径都覆盖：`ds[...]`（`__getitem__`）与 `np.asarray(ds)`（`__array__`
    → `read_direct`）。
    """
    h5py = pytest.importorskip("h5py")
    v_reads: List[str] = []
    fn_get = h5py.Dataset.__getitem__
    fn_direct = h5py.Dataset.read_direct

    def _spy_get(self, *args, **kwargs):
        v_reads.append(str(self.name))
        return fn_get(self, *args, **kwargs)

    def _spy_direct(self, *args, **kwargs):
        v_reads.append(str(self.name))
        return fn_direct(self, *args, **kwargs)

    monkeypatch.setattr(h5py.Dataset, "__getitem__", _spy_get)
    monkeypatch.setattr(h5py.Dataset, "read_direct", _spy_direct)
    return v_reads


def _write_common_streams(handle, np) -> None:
    """写入能让 `detect_recorder_profile` 判为 recorder-v0 的完整正常流。"""
    handle.attrs["recorder_version"] = "recorder-v0"
    handle.create_dataset("observations/timestamps", data=np.arange(4, dtype=np.float64) * 33.0)
    handle.create_dataset("actions", data=np.zeros((4, 16), dtype=np.float32))
    handle.create_dataset("observations/images/cam_d435", data=np.zeros((4, 8), dtype=np.uint8))


def _make_external_dataset_file(path_h5: Path, path_target: Path,
                                str_ds: str = "observations/qpos") -> None:
    h5py, np = _h5py_np()
    with h5py.File(path_h5, "w") as handle:
        _write_common_streams(handle, np)
        # 绝对路径：libhdf5 对外部条目按 cwd 解析相对名；绝对路径完整复现"读主机任意
        # 文件"的攻击面（攻击者本就可在上传文件里写绝对路径）。
        handle.create_dataset(str_ds, shape=(4, 16), dtype="f4",
                              external=[(str(path_target), 0, k_sentinel_n_bytes)])


def _make_vds_file(path_h5: Path, path_src: Path) -> None:
    h5py, np = _h5py_np()
    with h5py.File(path_src, "w") as handle_src:
        handle_src.create_dataset("data", data=np.arange(64, dtype=np.float32).reshape(4, 16))
    with h5py.File(path_h5, "w") as handle:
        _write_common_streams(handle, np)
        layout = h5py.VirtualLayout(shape=(4, 16), dtype="f4")
        layout[:] = h5py.VirtualSource(str(path_src), "data", shape=(4, 16))
        handle.create_virtual_dataset("observations/qpos", layout)


def _make_link_file(path_h5: Path, str_link_path: str, js_link) -> None:
    h5py, np = _h5py_np()
    with h5py.File(path_h5, "w") as handle:
        _write_common_streams(handle, np)
        handle.create_dataset("observations/qpos", data=np.zeros((4, 16), dtype=np.float32))
        str_parent, _, str_name = str_link_path.rpartition("/")
        obj_parent = handle
        for str_segment in (str_parent.split("/") if str_parent else ()):
            obj_parent = obj_parent.create_group(str_segment)
        obj_parent[str_name] = js_link


# ---------------------------------------------------------------- 校验函数（单元）


def test_guard_rejects_external_dataset_without_reading_target(tmp_path, read_spy):
    """external dataset：拒绝、指明对象路径、不泄露目标路径，且未读取任何数据。"""
    h5py, _ = _h5py_np()
    from sp_worker.hdf5_profile import Hdf5ProfileError, assert_no_external_links

    path_target = _write_sentinel(tmp_path / "sentinel_host_secret.bin")
    path_h5 = tmp_path / "evil_external.hdf5"
    _make_external_dataset_file(path_h5, path_target)

    with h5py.File(path_h5, "r") as handle:
        with pytest.raises(Hdf5ProfileError) as exc_info:
            assert_no_external_links(handle)
    str_msg = str(exc_info.value)
    assert "外部存储数据集" in str_msg, str_msg
    assert "observations/qpos" in str_msg, str_msg
    # 错误信息只记对象名，不得原样带回链接目标（可能泄露主机路径）。
    assert path_target.name not in str_msg, str_msg
    assert read_spy == [], f"被拒文件不得触发任何数据读取，实际读到 {read_spy}"


def test_guard_rejects_virtual_dataset(tmp_path, read_spy):
    """VDS：拒绝并指明对象路径；不得读取虚拟数据集（否则就读到源文件字节）。"""
    h5py, _ = _h5py_np()
    from sp_worker.hdf5_profile import Hdf5ProfileError, assert_no_external_links

    path_h5 = tmp_path / "evil_vds.hdf5"
    _make_vds_file(path_h5, tmp_path / "source_other_file.h5")
    with h5py.File(path_h5, "r") as handle:
        with pytest.raises(Hdf5ProfileError) as exc_info:
            assert_no_external_links(handle)
    str_msg = str(exc_info.value)
    assert "虚拟数据集" in str_msg and "observations/qpos" in str_msg, str_msg
    assert read_spy == [], f"被拒文件不得触发任何数据读取，实际读到 {read_spy}"


def test_guard_rejects_nested_external_and_soft_links(tmp_path):
    """链接类型用 `get(name, getlink=True)` 判定（不能靠 `get(name)`：那会透明解引用）。"""
    h5py, _ = _h5py_np()
    from sp_worker.hdf5_profile import Hdf5ProfileError, assert_no_external_links

    path_src = tmp_path / "link_target_source.h5"
    with h5py.File(path_src, "w") as handle_src:
        handle_src.create_dataset("data", data=[1.0, 2.0])

    path_ext = tmp_path / "evil_external_link.hdf5"
    _make_link_file(path_ext, "extra/deep/leak", h5py.ExternalLink(str(path_src), "data"))
    with h5py.File(path_ext, "r") as handle:
        with pytest.raises(Hdf5ProfileError) as exc_info:
            assert_no_external_links(handle)
    str_msg = str(exc_info.value)
    assert "外部链接" in str_msg and "extra/deep/leak" in str_msg, str_msg
    assert path_src.name not in str_msg, str_msg

    path_soft = tmp_path / "evil_soft_link.hdf5"
    _make_link_file(path_soft, "extra/alias", h5py.SoftLink("/observations/qpos"))
    with h5py.File(path_soft, "r") as handle:
        with pytest.raises(Hdf5ProfileError) as exc_info:
            assert_no_external_links(handle)
    str_msg = str(exc_info.value)
    assert "软链接" in str_msg and "extra/alias" in str_msg, str_msg


def test_guard_rejects_dangling_links_without_dereferencing(tmp_path):
    """悬空链接同样拒绝：判定发生在解引用之前，不依赖目标是否存在。"""
    h5py, _ = _h5py_np()
    from sp_worker.hdf5_profile import Hdf5ProfileError, assert_no_external_links

    path_h5 = tmp_path / "dangling.hdf5"
    _make_link_file(path_h5, "extra/dangling", h5py.ExternalLink("nope_missing.h5", "data"))
    with h5py.File(path_h5, "r") as handle:
        with pytest.raises(Hdf5ProfileError) as exc_info:
            assert_no_external_links(handle)
    assert "外部链接" in str(exc_info.value), str(exc_info.value)


def test_guard_rejects_external_dataset_reachable_only_via_hard_link(tmp_path):
    """删掉原名、只剩硬链接的 external dataset 也必须被拒（查的是 Dataset 属性）。"""
    h5py, np = _h5py_np()
    from sp_worker.hdf5_profile import Hdf5ProfileError, assert_no_external_links

    path_target = _write_sentinel(tmp_path / "sentinel_host_secret.bin")
    path_h5 = tmp_path / "hardlinked_external.hdf5"
    with h5py.File(path_h5, "w") as handle:
        _write_common_streams(handle, np)
        dataset = handle.create_dataset(
            "tmp_name", shape=(4, 16), dtype="f4",
            external=[(str(path_target), 0, k_sentinel_n_bytes)])
        handle["observations/qpos"] = dataset
        del handle["tmp_name"]
    with h5py.File(path_h5, "r") as handle:
        with pytest.raises(Hdf5ProfileError) as exc_info:
            assert_no_external_links(handle)
    assert "外部存储数据集" in str(exc_info.value), str(exc_info.value)


# ---------------------------------------------------------------- 合法文件不误拦


def test_guard_accepts_clean_file_with_hardlinks_and_cycles(tmp_path):
    """无外链的正常文件（含硬链接重复名与硬链接自环）必须通过，遍历要能终止。"""
    h5py, np = _h5py_np()
    from sp_worker.hdf5_profile import assert_no_external_links, detect_recorder_profile

    path_h5 = tmp_path / "clean.hdf5"
    with h5py.File(path_h5, "w") as handle:
        _write_common_streams(handle, np)
        handle.create_dataset("observations/qpos", data=np.zeros((4, 16), dtype=np.float32))
        handle["actions_duplicate"] = handle["actions"]  # 硬链接重复名
        obj_a = handle.create_group("cycle_a")
        obj_b = obj_a.create_group("cycle_b")
        obj_b["back_to_a"] = obj_a  # 组硬链接成环
    with h5py.File(path_h5, "r") as handle:
        assert_no_external_links(handle)
        str_version, str_source = detect_recorder_profile(handle)
    assert (str_version, str_source) == ("recorder-v0", "attribute")


def test_guard_accepts_real_recording_sample():
    """真实样本（无链接）必须通过校验，避免把合法文件误拦。

    缺真实样本时用 scripts/make_hdf5_fixture.py 生成的合成 fixture：它同样是无
    外链/软链/VDS 的 recorder-v0-force 文件，足以覆盖"合法文件不被误拦"这一断言。
    """
    h5py, _ = _h5py_np()
    from sp_worker.hdf5_profile import assert_no_external_links

    path_sample = k_sample_hdf5 if k_sample_hdf5.is_file() else k_fixture_hdf5
    if not path_sample.is_file():
        pytest.skip(f"缺少样本 {k_sample_hdf5}（可运行 scripts/make_hdf5_fixture.py 生成合成 fixture）")
    with h5py.File(path_sample, "r") as handle:
        assert_no_external_links(handle)


# ---------------------------------------------------------------- 转换入口（阻断）


def test_converter_blocks_external_dataset_and_never_reads_target(tmp_path, read_spy):
    """端到端：ConverterError（任务 FAILED），不发布产物，哨兵内容未被读出。"""
    import sp_worker.converters as mod

    path_in = tmp_path / "in" / "hdf5"
    path_in.mkdir(parents=True)
    path_target = _write_sentinel(tmp_path / "in" / "sentinel_host_secret.bin")
    _make_external_dataset_file(path_in / "episode_0.hdf5", path_target)

    with pytest.raises(mod.ConverterError) as exc_info:
        mod.Hdf5ToLerobotV3Converter().convert(
            [{"path": "hdf5/episode_0.hdf5", "role": "raw", "blob_id": "b"}],
            tmp_path / "in", tmp_path / "out", {})
    str_msg = str(exc_info.value)
    assert "外部存储数据集" in str_msg, str_msg
    assert not (tmp_path / "out" / "meta" / "info.json").exists(), "阻断后不得留下可发布产物"
    assert not any("observations/qpos" in str(name) for name in read_spy), read_spy


def test_converter_blocks_virtual_dataset(tmp_path, read_spy):
    import sp_worker.converters as mod

    path_in = tmp_path / "in" / "hdf5"
    path_in.mkdir(parents=True)
    _make_vds_file(path_in / "episode_0.hdf5", path_in / "source_other_file.h5")
    with pytest.raises(mod.ConverterError) as exc_info:
        mod.Hdf5ToLerobotV3Converter().convert(
            [{"path": "hdf5/episode_0.hdf5", "role": "raw", "blob_id": "b"}],
            tmp_path / "in", tmp_path / "out", {})
    assert "虚拟数据集" in str(exc_info.value), str(exc_info.value)
    assert read_spy == [], read_spy


def test_converter_blocks_link_objects(tmp_path, read_spy):
    h5py = pytest.importorskip("h5py")
    import sp_worker.converters as mod

    path_in = tmp_path / "in" / "hdf5"
    path_in.mkdir(parents=True)
    _make_link_file(path_in / "episode_0.hdf5", "extra/leak",
                    h5py.ExternalLink("nope_missing.h5", "data"))
    with pytest.raises(mod.ConverterError) as exc_info:
        mod.Hdf5ToLerobotV3Converter().convert(
            [{"path": "hdf5/episode_0.hdf5", "role": "raw", "blob_id": "b"}],
            tmp_path / "in", tmp_path / "out", {})
    assert "外部链接" in str(exc_info.value), str(exc_info.value)


# ---------------------------------------------------------------- 离线工具入口


def _import_tools_module(monkeypatch):
    """加载 tools/hdf5_to_lerobot.py；缺 lerobot 时注入最小桩以便检查入口守卫。"""
    if importlib.util.find_spec("lerobot") is None:
        for str_name in ("lerobot", "lerobot.datasets", "lerobot.datasets.lerobot_dataset"):
            monkeypatch.setitem(sys.modules, str_name, types.ModuleType(str_name))
        sys.modules["lerobot.datasets.lerobot_dataset"].LeRobotDataset = object
    spec = importlib.util.spec_from_file_location("_sp_tools_hdf5_to_lerobot", k_tools_path)
    js_module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(js_module)
    return js_module


def test_tools_convert_episode_applies_guard(tmp_path, monkeypatch):
    """tools 的 convert_episode 必须在碰任何数据/数据集对象之前拒绝外链文件。"""
    from sp_worker.hdf5_profile import Hdf5ProfileError

    mod = _import_tools_module(monkeypatch)
    path_target = _write_sentinel(tmp_path / "sentinel_host_secret.bin")
    path_h5 = tmp_path / "episode_1.hdf5"
    _make_external_dataset_file(path_h5, path_target)

    with pytest.raises(Hdf5ProfileError) as exc_info:
        mod.convert_episode(
            None, path_h5, v_cameras=["cam_d435"], str_task="t", n_fps=30,
            b_include_force=False, str_force_key="/force_sensor_100hz/data",
            str_force_time_key="/force_sensor_100hz/time_ms", b_include_depth=False,
            str_depth_key="/observations/depths/cam_d435", opt_depth_scale=None,
            opt_max_frames=None)
    assert "外部存储数据集" in str(exc_info.value), str(exc_info.value)


def test_tools_main_schema_probe_applies_guard(tmp_path, monkeypatch):
    """tools 的 main 在 schema 探测（build_features 会读第 0 帧）之前也必须拒绝。"""
    from sp_worker.hdf5_profile import Hdf5ProfileError

    mod = _import_tools_module(monkeypatch)
    path_target = _write_sentinel(tmp_path / "sentinel_host_secret.bin")
    path_h5 = tmp_path / "episode_1.hdf5"
    _make_external_dataset_file(path_h5, path_target)

    with pytest.raises(Hdf5ProfileError) as exc_info:
        mod.main(["--input", str(path_h5), "--output-dir", str(tmp_path / "out"),
                  "--repo-id", "repo", "--task", "t"])
    assert "外部存储数据集" in str(exc_info.value), str(exc_info.value)
    assert not (tmp_path / "out" / "repo").exists()
