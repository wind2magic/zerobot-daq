"""AI 解码子进程数据-only IPC 的边界测试。

重点：父进程读取子进程结果时不使用 pickle；只接受普通、owner-only 路径上的有限
JSON 文档，字段类型/大小不符一律拒绝。
"""

from __future__ import annotations

import json
import os
import threading
from pathlib import Path

import pytest

from sp_worker import ai_media_ipc as ipc


def test_read_document_rejects_symlink_and_oversize(tmp_path: Path) -> None:
    path_real = tmp_path / "real.json"
    path_real.write_text('{"ok": true}', encoding="utf-8")
    path_link = tmp_path / "link.json"
    path_link.symlink_to(path_real)
    with pytest.raises(ValueError):
        ipc.read_document(str(path_link))
    with pytest.raises(ValueError):
        ipc.read_document(str(path_real), n_max_bytes=4)


def test_read_document_rejects_fifo_without_blocking(tmp_path: Path) -> None:
    """结果路径被换成 FIFO 时必须非阻塞拒绝，不能卡住父进程的 open。"""
    path_fifo = tmp_path / "result.fifo"
    os.mkfifo(path_fifo)
    js_result: dict = {}

    def _read() -> None:
        try:
            ipc.read_document(str(path_fifo))
        except ValueError:
            js_result["rejected"] = True

    # daemon 线程：若将来回退成阻塞 open，测试失败而不是挂住整个 pytest 进程。
    thread = threading.Thread(target=_read, daemon=True)
    thread.start()
    thread.join(2.0)
    assert not thread.is_alive(), "FIFO open 阻塞了父进程"
    assert js_result.get("rejected") is True


def test_decode_result_rejects_unexpected_shapes_without_pickle(tmp_path: Path) -> None:
    """子进程结果必须是已知 JSON schema；任意结构不得触发父进程重建代码。"""
    for payload in (
            {"schema": 1, "kind": "single", "result": "not-a-dict"},
            {"schema": 1, "kind": "single", "result": {"frames": "x"}},
            {"schema": 1, "kind": "single", "result": {}},
            {"schema": 999, "kind": "single", "result": {}},
    ):
        with pytest.raises(ValueError):
            ipc.decode_result(payload)


def test_parent_result_reader_does_not_import_pickle() -> None:
    """父进程侧模块不得保留 pickle 读取路径。"""
    from sp_worker import ai_task_run  # noqa: F401

    assert "pickle" not in ipc.__dict__
    assert not hasattr(ai_task_run, "pickle")


def test_write_document_is_owner_only(tmp_path: Path) -> None:
    path_out = tmp_path / "out.json"
    ipc.write_document(str(path_out), {"schema": 1, "ok": True})
    assert path_out.stat().st_mode & 0o777 == 0o600
    assert json.loads(path_out.read_text(encoding="utf-8"))["ok"] is True
