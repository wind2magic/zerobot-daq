"""sp_admin \u300auser enable\u300b 与 bootstrap-enable-user 对齐（§7）。

不需要真实服务端：只验证命令行到引擎子命令的接线（argv 与解析出的 user_id）。
"""

from __future__ import annotations

import sys
from pathlib import Path

k_repo_root = Path(__file__).resolve().parents[2]
if str(k_repo_root / "python") not in sys.path:
    sys.path.insert(0, str(k_repo_root / "python"))

import sp_admin.users as users  # noqa: E402


def test_user_enable_calls_bootstrap_enable_user(monkeypatch):
    """改状态命令经结构化入口（B123-R07）：这里模拟"旧二进制没有结果协议"。"""

    v_calls = []

    monkeypatch.setattr(users, "_find_user_id", lambda _args, _name: "a" * 32)
    monkeypatch.setattr(users, "_run", lambda argv, _args: v_calls.append(argv) or {})
    monkeypatch.setattr(users, "run_bootstrap_json",
                        lambda argv, _root, _bin, opt_stdin=None:
                        v_calls.append(list(argv)) or (None, "", ""))

    class _Args:
        username = "alice"

    assert users.cmd_user_enable(_Args()) == 0
    assert v_calls == [["bootstrap-enable-user", "a" * 32]]
