"""Public-API invariants for source grouping and shared frozen references."""
from __future__ import annotations

import json

import pytest
import sp_server

from test_quality_workflow import (
    _complete_qc, _evidence, _flow, _request, _review, _source, _submit, server,
)


def _freeze(server, v_members):
    js_draft = _request(server, "POST", "/v1/training/snapshots",
                        {"name": "grouping regression", "members": v_members}).json()
    str_id = js_draft["snapshot_id"]
    js_frozen = _request(server, "POST", f"/v1/training/snapshots/{str_id}/freeze",
                         {"expected_revision": js_draft["revision"]}).json()
    js_export = _request(server, "GET", f"/v1/training/snapshots/{str_id}/export").json()
    return js_frozen, js_export


def _purge(server, js_frozen):
    str_id = js_frozen["snapshot_id"]
    _request(server, "POST", f"/v1/training/snapshots/{str_id}/withdraw",
             {"expected_revision": js_frozen["revision"], "reason": "验证共享引用释放"})
    _request(server, "POST", f"/v1/training/snapshots/{str_id}/purge", {})


@pytest.mark.parametrize("v_batches,v_sources", [
    (["batch-a", "batch-a", "batch-b", "batch-c"],
     ["raw-a", "raw-b", "raw-c", "raw-d"]),
    (["alias-a", "alias-b", "batch-c", "batch-d"],
     ["same-raw", "same-raw", "raw-c", "raw-d"]),
], ids=["same-batch", "same-source-different-batches"])
def test_split_identity_and_shared_pins_survive_purge_and_restart(server, v_batches, v_sources):
    v_members = []
    v_versions = []
    for str_batch, str_source in zip(v_batches, v_sources):
        str_package, _ = _source(server, str_recording=str_source)
        _submit(server, str_package)
        _complete_qc(server, str_package)
        _review(server, str_package, "ACCEPT")
        _evidence(server, str_package, str_batch)
        v_members.append({"package_id": str_package, "episode_index": 0})
        v_versions.append(_flow(server, str_package)["annotation_version"])
    js_first, js_export1 = _freeze(server, v_members)
    js_second, js_export2 = _freeze(server, list(reversed(v_members)))
    js_split1 = json.loads(js_export1["files"]["splits.json"])
    js_split2 = json.loads(js_export2["files"]["splits.json"])
    assert js_split1["batch_assignment"] == js_split2["batch_assignment"]
    assert js_split1["batch_assignment"][v_batches[0]] == js_split1["batch_assignment"][v_batches[1]]
    v_sets = [set(js_split1[str_split]) for str_split in ("train", "val", "test")]
    assert all(v_sets)
    assert not (v_sets[0] & v_sets[1] or v_sets[0] & v_sets[2] or v_sets[1] & v_sets[2])
    assert set.union(*v_sets) == {js_member["package_id"] + "/0" for js_member in v_members}

    str_package = v_members[0]["package_id"]
    n_version = v_versions[0]
    str_version_path = f"/v1/packages/{str_package}/versions/{n_version}"
    js_version = _request(server, "GET", str_version_path).json()
    js_annotation = next(js_entry for js_entry in js_version["manifest"]["entries"]
                         if js_entry["role"] == "annotation")
    str_blob_path = f"/v1/blobs/{js_annotation['blob_id']}"
    by_before = _request(server, "GET", str_blob_path).content
    _request(server, "POST", "/v1/admin/quality/config", {"config": {"purge_retention_days": 0}})
    _purge(server, js_first)
    _request(server, "DELETE", str_version_path, n_expected=409)
    sp_server.terminate(server.proc)
    server.proc, server.endpoint = sp_server.launch_distributed_server(server.root)
    assert _request(server, "GET", str_blob_path).content == by_before
    assert _request(server, "GET", f"/v1/training/snapshots/{js_second['snapshot_id']}/export").json()["files"] == js_export2["files"]
    _request(server, "DELETE", str_version_path, n_expected=409)

    js_third, js_export3 = _freeze(server, v_members[1:] + v_members[:1])
    assert json.loads(js_export3["files"]["splits.json"])["batch_assignment"] == js_split1["batch_assignment"]
    _purge(server, js_second)
    _request(server, "DELETE", str_version_path, n_expected=409)
    _purge(server, js_third)
    res_protected = _request(server, "DELETE", str_version_path, n_expected=409)
    assert res_protected.json()["error"]["code"] == "referenced_by_quality_flow"
    # A new submission supersedes the approved flow's reference to this annotation version.
    _submit(server, str_package, "supersede the released annotation")
    assert _flow(server, str_package)["annotation_version"] > n_version
    _request(server, "DELETE", str_version_path, n_expected=204)
