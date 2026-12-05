"""Benchmark integrity gates must reject corrupt or incomplete audits."""
from __future__ import annotations

import hashlib
import io
import json
from pathlib import Path
from types import SimpleNamespace

import pytest


@pytest.fixture
def bench(monkeypatch):
    monkeypatch.syspath_prepend(str(Path(__file__).resolve().parents[2] / "scripts"))
    import bench_write_path
    return bench_write_path


def _response(status, body):
    return SimpleNamespace(status=status, read=lambda: body, getheader=lambda key: None)


def test_multipart_uses_ordered_negotiated_boundaries(bench):
    payload = b"abcdefghij"
    digest = hashlib.sha256(payload).hexdigest()
    responses = iter([_response(201, b'{"upload_id":"upload"}'),
        *[_response(200, b"{}") for _ in range(3)],
        _response(200, json.dumps({"blob_id": "blob", "size": len(payload),
                                    "sha256": digest}).encode())])
    sent = []

    class Connection:
        def request(self, method, route, body, headers):
            sent.append((method, route, body, headers))

        def getresponse(self):
            return next(responses)

    evidence = []
    assert bench.do_write(Connection(), "token", payload, digest, 1, evidence, part_size=4) == (True, 200, "")
    parts = [item for item in sent if item[0] == "PUT"]
    assert [item[1] for item in parts] == [f"/v1/uploads/upload/parts/{index}" for index in range(3)]
    assert [item[2] for item in parts] == [b"abcd", b"efgh", b"ij"]
    assert all(item[3]["X-Content-SHA256"] == hashlib.sha256(item[2]).hexdigest() for item in parts)
    assert evidence[-1]["acknowledged"] == {"blob_id": "blob", "size": 10, "sha256": digest, "parts": 3}


@pytest.mark.parametrize("failure", ["none", "corrupt", "truncated", "missing", "transport"])
def test_all_acknowledged_objects_are_checked_on_every_node(bench, monkeypatch, failure):
    payloads = {"one": b"first object", "two": b"second object"}
    objects = [{"blob_id": key, "size": len(body), "sha256": hashlib.sha256(body).hexdigest(),
                "parts": 2 if key == "two" else 1} for key, body in payloads.items()]
    visited = []

    class Connection:
        def __init__(self, host, timeout):
            self.host = host

        def request(self, method, route, headers):
            self.key = route.rsplit("/", 1)[1]
            visited.append((self.host, self.key))
            if self.host == "node-b" and self.key == "one" and failure == "transport":
                raise ConnectionResetError("injected disconnect")

        def getresponse(self):
            body = payloads[self.key]
            status = 200
            if self.host == "node-b" and self.key == "one":
                if failure == "corrupt":
                    body = b"X" * len(body)
                elif failure == "truncated":
                    body = body[:-1]
                elif failure == "missing":
                    status, body = 404, b'{"error":{"code":"not_found"}}'
            return _response(status, body)

        def close(self):
            pass

    monkeypatch.setattr(bench.http.client, "HTTPConnection", Connection)
    output = io.StringIO()
    result = bench.audit_acknowledged({"a": "http://node-a", "b": "http://node-b"}, "token", objects, output)
    assert visited == [("node-a", "one"), ("node-a", "two"), ("node-b", "one"), ("node-b", "two")]
    assert result["checked"] == 4 and result["multipart_objects"] == 1
    assert result["failed"] == int(failure != "none")
    assert result["complete"] is (failure == "none")
    records = [json.loads(line) for line in output.getvalue().splitlines()]
    assert len(records) == 4
    if failure in ("corrupt", "truncated"):
        assert records[2]["code"] == "read_integrity_mismatch"


def test_empty_audit_cannot_pass(bench):
    assert not bench.audit_acknowledged({"a": "http://unused"}, "token", [])["complete"]
    assert not bench.audit_acknowledged({}, "token", [
        {"blob_id": "one", "parts": 1, "size": 1, "sha256": "0" * 64}])["complete"]
