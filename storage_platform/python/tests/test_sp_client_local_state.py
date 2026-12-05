"""SDK 本地状态安全（批次 5 §7.4，验收矩阵 B5-6.7-03 / B5-6.7-06）。

覆盖：受管目录逐层 O_DIRECTORY|O_NOFOLLOW（父/叶符号链接逃逸被拒）、状态目录
0700 与不安全共享目录拒绝、JSON 原子写创建即 0600、并发临时名独占、断点文件
hardlink 拒绝、外部哨兵文件不被触碰；断点提交在不允许覆盖时用原子 no-clobber 安装，
目标在存在性检查之后出现也不会被替换（含无 hardlink 的目标盘）。
"""

from __future__ import annotations

import errno
import json
import os
import stat
import threading

import pytest

from sp_client import state as state_module
from sp_client.errors import SpDestinationExistsError, SpLocalPathError


def _mode(path) -> int:
    return stat.S_IMODE(os.stat(path).st_mode)


# ---------------------------------------------------------------------------
# 目录句柄：符号链接逃逸
# ---------------------------------------------------------------------------


def test_state_dir_symlink_rejected(tmp_path):
    """状态目录被预置为符号链接：拒绝使用，外部真实目录不被写入。"""

    path_outside = tmp_path / "outside_state"
    path_outside.mkdir()
    path_link = tmp_path / "state_link"
    path_link.symlink_to(path_outside, target_is_directory=True)

    with pytest.raises(SpLocalPathError):
        state_module.ResumeStore(path_link)
    assert not any(path_outside.iterdir())


def test_atomic_write_parent_symlink_escape_rejected(tmp_path):
    """父目录是符号链接时原子写必须失败，不得把文件写到目录外。"""

    path_outside = tmp_path / "outside"
    path_outside.mkdir()
    path_sentinel = path_outside / "sentinel.json"
    path_sentinel.write_text('{"keep": true}', encoding="utf-8")

    path_bad_parent = tmp_path / "pkg"
    path_bad_parent.symlink_to(path_outside, target_is_directory=True)
    path_target = path_bad_parent / "state.json"

    with pytest.raises(SpLocalPathError):
        state_module.atomic_write_json(path_target, {"x": 1})
    assert path_sentinel.read_text(encoding="utf-8") == '{"keep": true}'
    assert sorted(p.name for p in path_outside.iterdir()) == ["sentinel.json"]


def test_atomic_write_replaces_leaf_symlink_without_following(tmp_path):
    """叶文件是符号链接：replace 只替换链接本身，不写穿到链接目标。"""

    path_outside = tmp_path / "outside.txt"
    path_outside.write_text("precious", encoding="utf-8")

    path_dir = tmp_path / "state"
    state_module.ensure_state_dir(path_dir)
    path_leaf = path_dir / "record.json"
    path_leaf.symlink_to(path_outside)

    state_module.atomic_write_json(path_leaf, {"ok": True})
    assert path_outside.read_text(encoding="utf-8") == "precious"  # 目标未被写穿
    assert not path_leaf.is_symlink()  # 链接被常规文件替换
    assert json.loads(path_leaf.read_text(encoding="utf-8")) == {"ok": True}


def test_json_file_symlink_not_followed_on_read(tmp_path):
    """叶文件名是符号链接时读取不跟随（按缺失处理），不泄漏目标内容。"""

    path_outside = tmp_path / "secret.json"
    path_outside.write_text('{"secret": "leak"}', encoding="utf-8")

    path_dir = tmp_path / "state"
    state_module.ensure_state_dir(path_dir)
    path_leaf = path_dir / "record.json"
    path_leaf.symlink_to(path_outside)

    assert state_module.read_json_file(path_leaf) is None


# ---------------------------------------------------------------------------
# 权限：创建时 0600 / 目录 0700 / 共享目录拒绝
# ---------------------------------------------------------------------------


@pytest.mark.parametrize("n_umask", [0o000, 0o002, 0o022])
def test_state_dir_created_0700(tmp_path, n_umask):
    path_dir = tmp_path / "state"
    n_previous = os.umask(n_umask)
    try:
        state_module.ResumeStore(path_dir)
    finally:
        os.umask(n_previous)
    assert _mode(path_dir) == 0o700


def test_atomic_write_creates_0600(tmp_path):
    path_dir = tmp_path / "state"
    state_module.ensure_state_dir(path_dir)
    path_file = path_dir / "record.json"
    state_module.atomic_write_json(path_file, {"x": 1})
    assert _mode(path_file) == 0o600


def test_atomic_write_0600_under_umask_000(tmp_path, monkeypatch):
    """umask=000 场景：创建即 0600，不留宽权限窗口。

    判别性：把 chmod 打成空操作。若实现依赖"先 open 再 chmod"，umask=000 下最终会是
    0666（本用例即失败）；只有创建时即 0600 才通过。
    """

    monkeypatch.setattr(os, "chmod", lambda *a, **k: None)
    path_dir = tmp_path / "state"
    state_module.ensure_state_dir(path_dir)
    path_file = path_dir / "record.json"
    n_old = os.umask(0o000)
    try:
        state_module.atomic_write_json(path_file, {"x": 1})
        n_mode = _mode(path_file)
    finally:
        os.umask(n_old)
    assert n_mode == 0o600


def test_shared_state_dir_rejected(tmp_path):
    """允许其他账号写入的状态目录不安全，拒绝使用。"""

    path_dir = tmp_path / "shared"
    path_dir.mkdir()
    os.chmod(path_dir, 0o777)
    with pytest.raises(SpLocalPathError):
        state_module.ResumeStore(path_dir)


def test_open_partial_creates_0600(tmp_path):
    path_dest = tmp_path / "out" / "data.bin"
    path_partial, _ = state_module.partial_paths(path_dest)
    with state_module.open_partial(path_partial, False) as h_out:
        h_out.write(b"abc")
    assert _mode(path_partial) == 0o600


# ---------------------------------------------------------------------------
# 断点文件：hardlink 拒绝
# ---------------------------------------------------------------------------


def test_partial_hardlink_rejected(tmp_path):
    """多链接（hardlink）的断点文件被拒绝，避免普通写覆盖别名指向的内容。"""

    path_outside = tmp_path / "outside.bin"
    path_outside.write_bytes(b"secret-outside")
    path_dest = tmp_path / "out" / "data.bin"
    path_partial, _ = state_module.partial_paths(path_dest)
    state_module.ensure_state_dir(path_partial.parent)
    os.link(path_outside, path_partial)

    with pytest.raises(SpLocalPathError):
        state_module.open_partial(path_partial, False)
    with pytest.raises(SpLocalPathError):
        state_module.partial_size(path_dest)
    assert path_outside.read_bytes() == b"secret-outside"


# ---------------------------------------------------------------------------
# 并发：同一路径原子写不撕裂，临时名独占
# ---------------------------------------------------------------------------


def test_atomic_write_concurrent_never_tears(tmp_path):
    path_file = tmp_path / "state" / "record.json"
    v_payloads = [{"n": n, "pad": "y" * 4096} for n in range(8)]
    v_errors: list[str] = []

    def _worker(n: int) -> None:
        try:
            for _ in range(25):
                state_module.atomic_write_json(path_file, v_payloads[n])
        except Exception as exc:  # noqa: BLE001
            v_errors.append(repr(exc))

    v_threads = [threading.Thread(target=_worker, args=(n,)) for n in range(8)]
    for t in v_threads:
        t.start()
    for t in v_threads:
        t.join()
    assert not v_errors
    assert json.loads(path_file.read_text(encoding="utf-8")) in v_payloads


def test_unique_tmp_suffix_no_temp_left_behind(tmp_path):
    """原子写结束后不残留临时名（finally 清理未提交临时文件）。"""

    path_dir = tmp_path / "state"
    path_file = path_dir / "record.json"
    state_module.atomic_write_json(path_file, {"x": 1})
    assert sorted(p.name for p in path_dir.iterdir()) == ["record.json"]


# ---------------------------------------------------------------------------
# 下载：受管句柄阻断父目录链接逃逸
# ---------------------------------------------------------------------------


def test_download_parent_symlink_escape_rejected(fake_server, make_client, tmp_path):
    """目标父目录是符号链接：单文件下载必须拒绝，外部目录不被写入。"""

    from sp_client.hashing import hash_bytes

    client = make_client(fake_server)
    by_data = b"payload-bytes" * 8  # 104 字节 → 64 + 40 两片
    session = client.create_upload(len(by_data), hash_bytes(by_data))
    client.put_part(session.str_upload_id, 0, by_data[:64], hash_bytes(by_data[:64]))
    client.put_part(session.str_upload_id, 1, by_data[64:], hash_bytes(by_data[64:]))
    blob = client.complete_upload(session.str_upload_id)

    path_outside = tmp_path / "outside"
    path_outside.mkdir()
    path_sentinel = path_outside / "sentinel.bin"
    path_sentinel.write_bytes(b"precious")

    path_link = tmp_path / "out"
    path_link.symlink_to(path_outside, target_is_directory=True)

    # 目标名在链接目标里尚不存在：会走到创建断点状态时才发现父目录是链接。
    with pytest.raises(SpLocalPathError):
        client.download_blob(blob.str_blob_id, path_link / "data.bin")
    assert path_sentinel.read_bytes() == b"precious"
    assert sorted(p.name for p in path_outside.iterdir()) == ["sentinel.bin"]


# ---------------------------------------------------------------------------
# 断点提交：覆盖策略贯穿到安装
# ---------------------------------------------------------------------------


def _write_partial(path_dest, by_bytes: bytes):
    path_partial, _ = state_module.partial_paths(path_dest)
    state_module.ensure_state_dir(path_partial.parent)
    path_partial.write_bytes(by_bytes)
    return path_partial


def test_commit_partial_no_clobber_keeps_existing_target(tmp_path):
    """b_overwrite=False：目标已存在时冲突，既有内容与断点都保留。"""

    path_dest = tmp_path / "out" / "data.bin"
    path_dest.parent.mkdir(parents=True)
    path_dest.write_bytes(b"local-precious")
    path_partial = _write_partial(path_dest, b"downloaded-payload")

    with pytest.raises(SpDestinationExistsError):
        state_module.commit_partial(path_dest, b_overwrite=False)

    assert path_dest.read_bytes() == b"local-precious"
    assert path_partial.read_bytes() == b"downloaded-payload"  # 可重试/续传，不丢断点


def test_commit_partial_no_clobber_installs_when_target_absent(tmp_path):
    """b_overwrite=False 且目标不存在：内容安装到位，断点文件不残留。"""

    path_dest = tmp_path / "out" / "data.bin"
    path_partial = _write_partial(path_dest, b"downloaded-payload")

    state_module.commit_partial(path_dest, b_overwrite=False)

    assert path_dest.read_bytes() == b"downloaded-payload"
    assert not path_partial.exists()


def test_commit_partial_overwrite_replaces_existing_target(tmp_path):
    """显式覆盖（默认值）保持既有语义：直接替换目标。"""

    path_dest = tmp_path / "out" / "data.bin"
    path_dest.parent.mkdir(parents=True)
    path_dest.write_bytes(b"stale")
    _write_partial(path_dest, b"downloaded-payload")

    state_module.commit_partial(path_dest)
    assert path_dest.read_bytes() == b"downloaded-payload"


def test_commit_partial_no_clobber_rejects_symlink_target(tmp_path):
    """不允许覆盖时目标名是符号链接：拒绝安装，链接与其指向的文件都不被动。"""

    path_outside = tmp_path / "victim.bin"
    path_outside.write_bytes(b"precious")
    path_dest = tmp_path / "out" / "data.bin"
    path_dest.parent.mkdir(parents=True)
    path_dest.symlink_to(path_outside)
    _write_partial(path_dest, b"downloaded-payload")

    with pytest.raises(SpLocalPathError):
        state_module.commit_partial(path_dest, b_overwrite=False)

    assert path_outside.read_bytes() == b"precious"
    assert path_dest.is_symlink()


def test_commit_partial_no_clobber_survives_check_then_install_window(tmp_path, monkeypatch):
    """目标在"检查不存在"之后、安装之前出现：仍必须冲突，不能落入 replace 的覆盖。

    这里把那道窗口钉死：目标名第一次被 stat 之后立刻创建同名文件。任何"检查后 rename"
    的实现都会踩到它（rename 覆盖既有文件），只有原子 no-clobber 安装能挡住。
    """

    path_dest = tmp_path / "out" / "raced.bin"
    path_dest.parent.mkdir(parents=True)
    by_local = b"local-precious"
    js_state = {"b_created": False}
    fn_real_stat = os.stat

    def _stat_with_race(path_stat, *v_args, **js_kwargs):
        try:
            return fn_real_stat(path_stat, *v_args, **js_kwargs)
        finally:
            if not js_state["b_created"] and os.fspath(path_stat) == path_dest.name:
                js_state["b_created"] = True
                path_dest.write_bytes(by_local)

    _write_partial(path_dest, b"downloaded-payload")
    monkeypatch.setattr(os, "stat", _stat_with_race)

    with pytest.raises(SpDestinationExistsError):
        state_module.commit_partial(path_dest, b_overwrite=False)

    assert js_state["b_created"] is True  # 竞态确实发生过，不是空跑
    assert path_dest.read_bytes() == by_local


def test_commit_partial_no_clobber_without_hardlink_support(tmp_path, monkeypatch):
    """目标盘不支持 hardlink（如 exFAT）：换等价的无覆盖安装，冲突语义不变。"""

    def _no_hardlink(*_v_args, **_js_kwargs):
        raise OSError(errno.EPERM, "hardlink not supported")

    monkeypatch.setattr(os, "link", _no_hardlink)

    path_dest = tmp_path / "out" / "data.bin"
    path_dest.parent.mkdir(parents=True)
    path_dest.write_bytes(b"local-precious")
    path_partial = _write_partial(path_dest, b"downloaded-payload")
    with pytest.raises(SpDestinationExistsError):
        state_module.commit_partial(path_dest, b_overwrite=False)
    assert path_dest.read_bytes() == b"local-precious"
    assert path_partial.read_bytes() == b"downloaded-payload"

    path_dest_ok = tmp_path / "out" / "fresh.bin"
    path_partial_ok = _write_partial(path_dest_ok, b"downloaded-payload")
    state_module.commit_partial(path_dest_ok, b_overwrite=False)
    assert path_dest_ok.read_bytes() == b"downloaded-payload"
    assert not path_partial_ok.exists()


def test_commit_partial_no_clobber_without_hardlink_survives_install_window(tmp_path,
                                                                          monkeypatch):
    """无 hardlink 的兜底也必须是原子 no-replace：stat 之后出现的用户文件不得被覆盖。

    旧实现先 O_CREAT|O_EXCL 建空占位、再 os.replace；用户（或另一个进程）在两步之间
    删掉占位并重建自己的文件时，replace 会把那个新 inode 换成下载内容。这里把兜底
    也钉在同一道窗口上：stat 返回后立刻创建用户文件，安装必须以冲突失败。
    """

    def _no_hardlink(*_v_args, **_js_kwargs):
        raise OSError(errno.EOPNOTSUPP, "hardlink not supported")

    monkeypatch.setattr(os, "link", _no_hardlink)

    path_dest = tmp_path / "out" / "raced-fallback.bin"
    path_dest.parent.mkdir(parents=True)
    by_user = b"user-created-during-install"
    js_state = {"b_created": False}
    fn_real_stat = os.stat

    def _stat_with_race(path_stat, *v_args, **js_kwargs):
        try:
            return fn_real_stat(path_stat, *v_args, **js_kwargs)
        finally:
            # 首次 stat 目标名后立刻创建用户文件：即使这次 stat 因"目标不存在"失败，
            # finally 也会执行，精确覆盖"检查之后、安装之前"的窗口。
            if not js_state["b_created"] and os.fspath(path_stat) == path_dest.name:
                js_state["b_created"] = True
                path_dest.write_bytes(by_user)

    path_partial = _write_partial(path_dest, b"downloaded-payload")
    monkeypatch.setattr(os, "stat", _stat_with_race)

    with pytest.raises(SpDestinationExistsError):
        state_module.commit_partial(path_dest, b_overwrite=False)

    assert js_state["b_created"] is True  # 竞态确实发生过，不是空跑
    assert path_dest.read_bytes() == by_user
    assert path_partial.read_bytes() == b"downloaded-payload"  # 断点保留便于重试


def test_commit_partial_no_clobber_fails_closed_without_atomic_rename(tmp_path, monkeypatch):
    """无 hardlink 且平台没有原子 no-replace 改名：安全失败，不退回占位 + replace。"""

    def _no_hardlink(*_v_args, **_js_kwargs):
        raise OSError(errno.EOPNOTSUPP, "hardlink not supported")

    monkeypatch.setattr(os, "link", _no_hardlink)
    monkeypatch.setattr(state_module, "_load_renameat2", lambda: None)

    path_dest = tmp_path / "out" / "data.bin"
    path_partial = _write_partial(path_dest, b"downloaded-payload")

    with pytest.raises(SpLocalPathError):
        state_module.commit_partial(path_dest, b_overwrite=False)

    assert not path_dest.exists()  # 不留下 0 字节占位，也不安装未验证的退路
    assert path_partial.read_bytes() == b"downloaded-payload"
