"""拓扑 CLI 的 argv、JSON 和“入队不等于完成”契约。"""
from __future__ import annotations
import argparse
import json

from sp_admin import topology


def test_placement_migrate_is_queued(monkeypatch, capsys):
    calls = []
    def invoke(v_argv, path_root, path_binary):
        calls.append((v_argv, path_root, path_binary))
        return json.dumps({"status": "queued", "admin_op_id": "operation", "seq": 8})
    monkeypatch.setattr(topology, "run_bootstrap", invoke)
    args = argparse.Namespace(command="placement", subcommand="migrate", nodes="n1,n2,n3,n4",
        base_nodes="n1,n2,n3", storage_root="/isolated", server_bin="/bin/server", json=True)
    assert topology.cmd_topology(args) == 0
    assert calls == [(["bootstrap-topology", "--action", "placement-migrate", "--nodes", "n1,n2,n3,n4",
                      "--base-nodes", "n1,n2,n3"], "/isolated", "/bin/server")]
    assert json.loads(capsys.readouterr().out)["status"] == "queued"


def test_repair_status_cursor_forwarded(monkeypatch, capsys):
    calls = []
    monkeypatch.setattr(topology, "run_bootstrap", lambda v_argv, *_: calls.append(v_argv) or '{"items":[],"next_cursor":null}')
    args = argparse.Namespace(command="repair", subcommand="status", task="opaque-cursor",
        storage_root="/isolated", server_bin=None, json=True)
    assert topology.cmd_topology(args) == 0
    assert calls[0][-2:] == ["--task", "opaque-cursor"]
    assert json.loads(capsys.readouterr().out)["items"] == []
