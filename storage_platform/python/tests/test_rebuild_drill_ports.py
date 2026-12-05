"""The rebuild drill must never assign the same port to RPC and HTTP."""
import importlib.util
from pathlib import Path

import pytest


def _module():
    path = Path(__file__).resolve().parents[2] / "scripts/rebuild_empty_node_drill.py"
    spec = importlib.util.spec_from_file_location("rebuild_ports", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def test_cluster_ports_remain_reserved_until_all_are_selected(monkeypatch):
    module = _module()
    active = set()

    class Socket:
        def __enter__(self):
            return self

        def __exit__(self, *args):
            self.close()

        def bind(self, address):
            # Reuse the lowest free port, deterministically exposing early close.
            self.port = next(port for port in range(47000, 47010) if port not in active)
            active.add(self.port)

        def getsockname(self):
            return "127.0.0.1", self.port

        def close(self):
            active.remove(self.port)

    monkeypatch.setattr(module.socket, "socket", Socket)
    drill = module.DrillCase("log-only", Path("unused"), False, False, 90, 90)
    ports = [*drill.m_mapRpc.values(), *drill.m_mapHttp.values()]
    assert len(ports) == len(set(ports)) == 6
    assert not active


def test_failed_allocation_releases_every_socket(monkeypatch):
    module = _module()
    sockets = []

    class Socket:
        def __init__(self):
            self.closed = False
            sockets.append(self)

        def bind(self, address):
            if len(sockets) == 3:
                raise OSError("allocation failed")

        def close(self):
            self.closed = True

    monkeypatch.setattr(module.socket, "socket", Socket)
    with pytest.raises(OSError, match="allocation failed"):
        module.free_ports(6)
    assert len(sockets) == 3 and all(sock.closed for sock in sockets)
