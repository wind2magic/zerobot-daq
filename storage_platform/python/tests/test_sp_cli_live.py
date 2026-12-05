"""Live CLI coverage against the real loopback ``storage-server``.

The tests use ``python -m sp_cli`` as an installed-equivalent process boundary.
The fixture bootstraps an admin account and a regular account before the server
starts (the engine holds the RocksDB lock while running), then exercises:

- admin project list/create without a selected project and idempotent replay;
- login/project/upload/package publish/download round trips;
- an unauthorized project switch leaving the session blocked, never falling
  back to the previous project;
- resuming an upload by explicit ``--upload-id`` after re-login changed the
  SDK token fingerprint;
- two concurrent ``auth project`` processes serialized by the stable session
  lock.

The training snapshot ZIP writer is covered by the unit suite; producing a
frozen snapshot requires the full quality workflow and is out of this lane.
"""

from __future__ import annotations

import hashlib
import json
import os
import subprocess
import sys
import types
import uuid
from pathlib import Path

import pytest

import sp_server
from sp_client.client import StorageClient
from sp_client.manifest import build_manifest

sp_server.server_bin_or_skip()

k_password = "sp-cli-live-password"


def _write_private(path_file: Path, str_text: str) -> Path:
    path_file.write_text(str_text, encoding="utf-8")
    os.chmod(path_file, 0o600)
    return path_file


def _write_json_private(path_file: Path, js_value) -> Path:
    return _write_private(path_file, json.dumps(js_value, ensure_ascii=False))


@pytest.fixture(scope="module")
def live(tmp_path_factory):
    path_root = tmp_path_factory.mktemp("sp-cli-live")
    suffix = uuid.uuid4().hex[:8]
    project_main = sp_server.create_project(f"cli-main-{suffix}", path_root)
    project_other = sp_server.create_project(f"cli-other-{suffix}", path_root)
    str_admin = f"cli-admin-{suffix}"
    str_user = f"cli-user-{suffix}"
    sp_server.create_user(str_admin, k_password,
                          [(project_main, True), (project_other, True)],
                          path_root, b_admin=True)
    sp_server.create_user(str_user, k_password, [(project_main, True)], path_root)
    proc, str_endpoint = sp_server.launch_server(
        path_root,
        map_extra_env={"AUTH_LEGACY_TOKEN_MODE": "reject"},
        str_log_tag="sp-cli-live")
    obj = types.SimpleNamespace(
        root=path_root, endpoint=str_endpoint, proc=proc,
        project_main=project_main, project_other=project_other,
        admin=str_admin, user=str_user,
        password_file=_write_private(
            tmp_path_factory.mktemp("sp-cli-live-secret") / "password", k_password))
    try:
        yield obj
    finally:
        sp_server.terminate(obj.proc)


def _env(tmp_path: Path) -> dict:
    return dict(
        os.environ,
        PYTHONPATH=str(sp_server.k_python_root) + os.pathsep + os.environ.get("PYTHONPATH", ""),
        SP_CLIENT_STATE_DIR=str(tmp_path / "sp-client-state"),
        NO_PROXY="*",
        no_proxy="*",
    )


def _run_cli(tmp_path: Path, v_argv: list[str], session_file: Path):
    return subprocess.run(
        [sys.executable, "-m", "sp_cli", "--session-file", str(session_file), *v_argv],
        env=_env(tmp_path), capture_output=True, text=True, timeout=120)


def _run_json(tmp_path: Path, v_argv: list[str], session_file: Path) -> dict:
    res = _run_cli(tmp_path, v_argv, session_file)
    assert res.returncode == 0, (res.returncode, res.stdout, res.stderr)
    return json.loads(res.stdout)


def _login(tmp_path: Path, live, session_file: Path, str_username: str,
           opt_project: str | None = None) -> dict:
    res = _run_cli(
        tmp_path,
        ["--endpoint", live.endpoint, "auth", "login",
         "--username", str_username,
         "--password-file", str(live.password_file), "--json"],
        session_file)
    assert res.returncode == 0, (res.returncode, res.stdout, res.stderr)
    js_state = json.loads(session_file.read_text(encoding="utf-8"))
    assert js_state["token"] not in (res.stdout + res.stderr)
    assert "csrf" not in (res.stdout + res.stderr).lower()
    if opt_project:
        assert _run_cli(tmp_path, ["auth", "project", "--id", opt_project, "--json"],
                        session_file).returncode == 0
    return js_state


def test_live_admin_without_project_and_idempotent_create(live, tmp_path):
    session_file = tmp_path / "admin-session.json"
    js_state = _login(tmp_path, live, session_file, live.admin)
    assert js_state["project"] is None

    js_list = _run_json(tmp_path, ["admin", "project-list"], session_file)
    assert live.project_main in {item["project_id"] for item in js_list["items"]}

    path_body = _write_json_private(tmp_path / "project-body.json",
                                    {"name": f"cli-created-{uuid.uuid4().hex[:8]}"})
    str_key = f"cli-project-{uuid.uuid4().hex}"
    res_first = _run_json(
        tmp_path,
        ["admin", "project-create", "--body-file", str(path_body),
         "--idempotency-key", str_key],
        session_file)
    res_replay = _run_json(
        tmp_path,
        ["admin", "project-create", "--body-file", str(path_body),
         "--idempotency-key", str_key],
        session_file)
    assert res_first["project_id"] == res_replay["project_id"]

    # Deprecated project tokens stay disabled in reject mode, but the admin
    # session itself can still read the session view without a project.
    js_session = _run_json(tmp_path, ["auth", "session", "--json"], session_file)
    assert "csrf_token" not in js_session
    assert "session_token" not in js_session
    assert js_session["user"]["username"] == live.admin


def test_live_transfer_roundtrip_and_no_cross_project_fallback(live, tmp_path):
    session_file = tmp_path / "user-session.json"
    _login(tmp_path, live, session_file, live.user, live.project_main)

    by_payload = b"sp-cli-live-payload-" + os.urandom(64)
    path_input = tmp_path / "input.bin"
    path_input.write_bytes(by_payload)
    js_upload = _run_json(tmp_path, ["upload", "file", "--input", str(path_input)],
                          session_file)
    str_blob = js_upload["blob"]["blob_id"]
    assert js_upload["blob"]["sha256"] == hashlib.sha256(by_payload).hexdigest()

    js_package = _run_json(
        tmp_path, ["package", "create", "--idempotency-key",
                   f"cli-pkg-{uuid.uuid4().hex}"], session_file)
    str_package = js_package["package_id"]
    path_version_body = _write_json_private(
        tmp_path / "version-body.json", {"expected_parent_version": 0})
    js_version = _run_json(
        tmp_path,
        ["package", "version-create", "--id", str_package,
         "--body-file", str(path_version_body),
         "--idempotency-key", f"cli-ver-{uuid.uuid4().hex}"],
        session_file)
    n_version = int(js_version["version"])

    js_manifest = build_manifest([
        {"path": "payload.bin", "role": "raw", "blob_id": str_blob}])
    path_manifest = _write_json_private(tmp_path / "manifest.json", js_manifest)
    js_set = _run_json(
        tmp_path,
        ["package", "manifest-set", "--id", str_package,
         "--version", str(n_version), "--body-file", str(path_manifest)],
        session_file)
    str_digest = js_set["manifest_digest"]

    path_publish_body = _write_json_private(
        tmp_path / "publish-body.json", {"manifest_digest": str_digest})
    res_publish = _run_json(
        tmp_path,
        ["package", "publish", "--id", str_package, "--version", str(n_version),
         "--body-file", str(path_publish_body),
         "--idempotency-key", f"cli-pub-{uuid.uuid4().hex}"],
        session_file)
    assert res_publish["state"] == "PUBLISHED", res_publish

    path_out = tmp_path / "package-out"
    js_download = _run_json(
        tmp_path,
        ["package", "download", "--id", str_package, "--version", str(n_version),
         "--output", str(path_out)],
        session_file)
    assert js_download["download"]["paths"] == ["payload.bin"]
    assert (path_out / "payload.bin").read_bytes() == by_payload

    path_blob = tmp_path / "blob-out.bin"
    _run_json(tmp_path, ["blob", "download", "--id", str_blob,
                         "--output", str(path_blob)], session_file)
    assert path_blob.read_bytes() == by_payload

    # The regular user is not authorized for the second project.  The switch
    # fails after the durable pending marker, so the old project must not be
    # reused by the next transfer.
    res_bad = _run_cli(tmp_path, ["auth", "project", "--id", live.project_other,
                                  "--json"], session_file)
    assert res_bad.returncode == 1
    js_state = json.loads(session_file.read_text(encoding="utf-8"))
    assert js_state["project"] is None
    assert js_state["pending_project"] == live.project_other
    res_blocked = _run_cli(tmp_path, ["upload", "file", "--input", str(path_input)],
                           session_file)
    assert res_blocked.returncode == 2
    assert "unconfirmed" in res_blocked.stderr

    # Remediation is a fresh login on a new bearer, not a reselect on the
    # pending one.  The stale session must never be used for another switch.
    res_blocked_project = _run_cli(
        tmp_path, ["auth", "project", "--id", live.project_main, "--json"],
        session_file)
    assert res_blocked_project.returncode == 2
    assert "fresh session" in res_blocked_project.stderr
    js_state = json.loads(session_file.read_text(encoding="utf-8"))
    assert js_state["pending_project"] == live.project_other

    _login(tmp_path, live, session_file, live.user, live.project_main)
    js_state = json.loads(session_file.read_text(encoding="utf-8"))
    assert js_state["project"] == live.project_main
    assert js_state["pending_project"] is None
    js_again = _run_json(tmp_path, ["upload", "file", "--input", str(path_input)],
                         session_file)
    assert js_again["project"] == live.project_main


def test_live_resume_explicit_upload_id_after_relogin(live, tmp_path):
    session_file = tmp_path / "resume-session.json"
    js_state = _login(tmp_path, live, session_file, live.user, live.project_main)
    by_payload = b"sp-cli-resume-" + os.urandom(1024 * 1024)
    path_input = tmp_path / "resume.bin"
    path_input.write_bytes(by_payload)

    client = StorageClient(
        live.endpoint, js_state["token"], str_project=live.project_main,
        path_state_dir=str(tmp_path / "sdk-state"))
    try:
        obj_session = client.create_upload(
            len(by_payload), hashlib.sha256(by_payload).hexdigest())
    finally:
        client.close()

    # A fresh login issues a different session token, so the SDK's local record
    # fingerprint (which includes the token) would no longer match.  The
    # explicit --upload-id + --input path must still resume successfully.
    js_relogin = _login(tmp_path, live, session_file, live.user, live.project_main)
    assert js_relogin["token"] != js_state["token"]

    res_resume = _run_cli(
        tmp_path,
        ["upload", "resume", "--input", str(path_input),
         "--upload-id", obj_session.str_upload_id, "--json"],
        session_file)
    assert res_resume.returncode == 0, (res_resume.stdout, res_resume.stderr)
    js_resume = json.loads(res_resume.stdout)
    assert js_resume["blob"]["sha256"] == hashlib.sha256(by_payload).hexdigest()


def test_live_concurrent_project_switches_stay_consistent(live, tmp_path):
    session_file = tmp_path / "concurrent-session.json"
    _login(tmp_path, live, session_file, live.admin, live.project_main)

    env = _env(tmp_path)
    v_commands = [
        [sys.executable, "-m", "sp_cli", "--session-file", str(session_file),
         "auth", "project", "--id", live.project_main, "--json"],
        [sys.executable, "-m", "sp_cli", "--session-file", str(session_file),
         "auth", "project", "--id", live.project_other, "--json"],
    ]
    v_procs = [subprocess.Popen(argv, env=env, stdout=subprocess.PIPE,
                                stderr=subprocess.PIPE, text=True)
               for argv in v_commands]
    try:
        v_results = [proc.communicate(timeout=120) for proc in v_procs]
    finally:
        for proc in v_procs:
            if proc.poll() is None:
                proc.kill()
    assert all(proc.returncode == 0 for proc in v_procs), v_results

    js_state = json.loads(session_file.read_text(encoding="utf-8"))
    assert js_state["pending_project"] is None
    assert js_state["project"] in (live.project_main, live.project_other)
    js_session = _run_json(tmp_path, ["auth", "session", "--json"], session_file)
    assert js_session["project_id"] == js_state["project"]
