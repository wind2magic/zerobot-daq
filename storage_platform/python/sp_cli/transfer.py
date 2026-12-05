"""Data-plane commands for the unified ``sp`` CLI.

This lane owns the file/blob/package transfer commands that map directly onto
:class:`sp_client.StorageClient`.  The static HTTP registry in
:mod:`sp_cli.operations` covers the raw online operations; these commands add
the resumable, locally verified paths:

- ``sp upload file --input PATH``
- ``sp upload resume --input PATH [--upload-id ID]``
- ``sp blob download --id BLOB --output PATH``
- ``sp package download --id PACKAGE --version N --output DIR``
- ``sp training snapshot-download --id SNAPSHOT --output archive.zip``

The training command talks to ``GET /v1/training/snapshots/{id}/export`` (the
same JSON ``files`` map the web UI turns into a ZIP) and writes a deterministic
stored ZIP.  Entry paths use the SDK's manifest path rules, and the archive is
published with a no-clobber link only after it is complete.
"""

from __future__ import annotations

import argparse
import contextlib
import dataclasses
import hashlib
import io
import json
import os
import secrets
import sys
import urllib.parse
import zipfile
from pathlib import Path
from typing import Any, Callable, Iterator

from sp_client import state as client_state
from sp_client.client import StorageClient
from sp_client.errors import SpError
from sp_client.paths import check_manifest_path_set

from . import session as cli_session

k_training_zip_date = (1980, 1, 1, 0, 0, 0)
k_training_zip_flag = 0x0800


def _jsonable(value: Any) -> Any:
    """Convert SDK models/dataclasses (recursively) into JSON values."""

    if hasattr(value, "to_dict") and callable(value.to_dict):
        return _jsonable(value.to_dict())
    if dataclasses.is_dataclass(value):
        return {
            field.name: _jsonable(getattr(value, field.name))
            for field in dataclasses.fields(value)
        }
    if isinstance(value, dict):
        return {str(key): _jsonable(item) for key, item in value.items()}
    if isinstance(value, (list, tuple)):
        return [_jsonable(item) for item in value]
    if isinstance(value, Path):
        return str(value)
    return value


def _emit(js_value: Any) -> int:
    json.dump(_jsonable(js_value), sys.stdout, ensure_ascii=False, indent=2,
              sort_keys=False)
    sys.stdout.write("\n")
    return 0


def _safe_error_text(exc: BaseException) -> str:
    if isinstance(exc, cli_session.CliError):
        return str(exc)
    if isinstance(exc, SpError):
        return cli_session._safe_error_text(exc)
    return f"transfer failed ({type(exc).__name__})"


def _run(fn: Callable[[Any], int], args: Any) -> int:
    try:
        return fn(args)
    except cli_session.CliError as exc:
        print(f"error: {exc}", file=sys.stderr)
        return int(exc.exit_code)
    except SpError as exc:
        print(f"error: {_safe_error_text(exc)}", file=sys.stderr)
        return 1
    except (OSError, ValueError) as exc:
        print(f"error: {_safe_error_text(exc)}", file=sys.stderr)
        return 1


@contextlib.contextmanager
def _client_scope(args: Any, *, b_require_project: bool = True) -> Iterator[tuple[StorageClient, cli_session.SessionState]]:
    with cli_session.open_session(args) as obj_session:
        if b_require_project:
            cli_session.require_project(obj_session)
        client = cli_session.make_client(
            obj_session.endpoint,
            obj_session.token,
            str_project=obj_session.project or "",
        )
        try:
            yield client, obj_session
        finally:
            client.close()


# ---------------------------------------------------------------------------
# Registered commands
# ---------------------------------------------------------------------------


def register_commands(add_command: Callable[..., Any]) -> None:
    """Register this lane's commands on the shared CLI tree.

    ``add_command(path_tuple, help_text)`` is supplied by the CLI assembler and
    returns the leaf :class:`argparse.ArgumentParser`.
    """

    p_upload_file = add_command(
        ("upload", "file"),
        "Upload a local file with SDK resume support and print its blob reference.")
    p_upload_file.add_argument("--input", required=True,
                               help="local file to upload")
    p_upload_file.add_argument("--idempotency-key", dest="idempotency_key",
                               default=None,
                               help="reuse one idempotency key when retrying the same upload")
    p_upload_file.add_argument("--no-resume", dest="no_resume", action="store_true",
                               help="ignore the local upload recovery record")
    p_upload_file.add_argument("--json", action="store_true", default=argparse.SUPPRESS,
                               help="print JSON (transfer commands always do)")
    p_upload_file.set_defaults(handler=cmd_upload_file)

    p_upload_resume = add_command(
        ("upload", "resume"),
        "Resume an upload by --upload-id and/or the local recovery record for --input.")
    p_upload_resume.add_argument("--input", required=True,
                                 help="local file whose bytes are being resumed")
    p_upload_resume.add_argument("--upload-id", dest="upload_id", default=None,
                                 help="explicit upload session ID; works across re-login "
                                      "because no local token fingerprint is required")
    p_upload_resume.add_argument("--idempotency-key", dest="idempotency_key",
                                 default=None,
                                 help="explicit idempotency key (used only when restarting)")
    p_upload_resume.add_argument("--restart-on-expired", dest="restart_on_expired",
                                 action="store_true",
                                 help="recreate the upload session once if the server expired it")
    p_upload_resume.add_argument("--json", action="store_true", default=argparse.SUPPRESS,
                                 help="print JSON (transfer commands always do)")
    p_upload_resume.set_defaults(handler=cmd_upload_resume)

    p_blob = add_command(
        ("blob", "download"),
        "Download a blob to a local file with resume and checksum validation.")
    p_blob.add_argument("--id", dest="blob_id", required=True, help="blob ID")
    p_blob.add_argument("--output", required=True, help="local output file")
    p_blob.add_argument("--overwrite", action="store_true",
                        help="replace an existing different output file")
    p_blob.add_argument("--no-resume", dest="no_resume", action="store_true",
                        help="discard an existing partial download")
    p_blob.add_argument("--json", action="store_true", default=argparse.SUPPRESS,
                        help="print JSON (transfer commands always do)")
    p_blob.set_defaults(handler=cmd_blob_download)

    p_package = add_command(
        ("package", "download"),
        "Download a published package version into a destination directory.")
    p_package.add_argument("--id", dest="package_id", required=True, help="package ID")
    p_package.add_argument("--version", dest="version", type=int, required=True,
                           help="published version number")
    p_package.add_argument("--output", required=True, help="destination directory")
    p_package.add_argument("--overwrite", action="store_true",
                           help="replace existing different destination files")
    p_package.add_argument("--no-resume", dest="no_resume", action="store_true",
                           help="discard existing partial downloads")
    p_package.add_argument("--json", action="store_true", default=argparse.SUPPRESS,
                           help="print JSON (transfer commands always do)")
    p_package.set_defaults(handler=cmd_package_download)

    p_training = add_command(
        ("training", "snapshot-download"),
        "Download a frozen training snapshot export as a deterministic ZIP archive.")
    p_training.add_argument("--id", dest="snapshot_id", required=True,
                            help="training snapshot ID")
    p_training.add_argument("--output", required=True,
                            help="destination .zip (must not already exist)")
    p_training.add_argument("--json", action="store_true", default=argparse.SUPPRESS,
                            help="print JSON (transfer commands always do)")
    p_training.set_defaults(handler=cmd_training_snapshot_download)


# ---------------------------------------------------------------------------
# Upload / download handlers
# ---------------------------------------------------------------------------


def cmd_upload_file(args: Any) -> int:
    def _do(_args: Any) -> int:
        with _client_scope(args) as (client, obj_session):
            blob = client.upload_file(
                _args.input,
                b_resume=not getattr(_args, "no_resume", False),
                opt_idempotency_key=getattr(_args, "idempotency_key", None),
            )
        return _emit({
            "command": "upload.file",
            "endpoint": obj_session.endpoint,
            "project": obj_session.project,
            "blob": blob,
        })

    return _run(_do, args)


def cmd_upload_resume(args: Any) -> int:
    def _do(_args: Any) -> int:
        with _client_scope(args) as (client, obj_session):
            blob = client.resume_upload(
                getattr(_args, "upload_id", None),
                _args.input,
                b_restart_on_expired=bool(getattr(_args, "restart_on_expired", False)),
                opt_idempotency_key=getattr(_args, "idempotency_key", None),
            )
        return _emit({
            "command": "upload.resume",
            "endpoint": obj_session.endpoint,
            "project": obj_session.project,
            "upload_id": getattr(_args, "upload_id", None),
            "input": _args.input,
            "blob": blob,
        })

    return _run(_do, args)


def cmd_blob_download(args: Any) -> int:
    def _do(_args: Any) -> int:
        with _client_scope(args) as (client, obj_session):
            result = client.download_blob(
                _args.blob_id,
                _args.output,
                b_overwrite=bool(getattr(_args, "overwrite", False)),
                b_resume=not getattr(_args, "no_resume", False),
            )
        return _emit({
            "command": "blob.download",
            "endpoint": obj_session.endpoint,
            "project": obj_session.project,
            "download": result,
        })

    return _run(_do, args)


def cmd_package_download(args: Any) -> int:
    def _do(_args: Any) -> int:
        with _client_scope(args) as (client, obj_session):
            result = client.download_package(
                _args.package_id,
                int(_args.version),
                _args.output,
                b_overwrite=bool(getattr(_args, "overwrite", False)),
                b_resume=not getattr(_args, "no_resume", False),
            )
        return _emit({
            "command": "package.download",
            "endpoint": obj_session.endpoint,
            "project": obj_session.project,
            "download": result,
        })

    return _run(_do, args)


# ---------------------------------------------------------------------------
# Training snapshot archive
# ---------------------------------------------------------------------------


def build_training_archive(map_files: dict) -> bytes:
    """Build a deterministic stored ZIP from an export ``files`` mapping.

    The web UI's ``stagingArchive`` uses the same layout: entries sorted by
    path, fixed 1980 timestamp, no compression, UTF-8 flag, no extra fields.
    """

    if not isinstance(map_files, dict):
        raise cli_session.CliError("training export `files` must be an object")
    v_paths = list(map_files.keys())
    if not v_paths:
        raise cli_session.CliError("training export contains no files")
    for str_path in v_paths:
        if not isinstance(str_path, str):
            raise cli_session.CliError("training export path must be a string")
        if not isinstance(map_files[str_path], str):
            raise cli_session.CliError(
                f"training export content for {str_path!r} must be text")
    # Reuse the SDK's manifest rules: no absolute paths, no '..', no reserved
    # segment, no duplicate/prefix conflicts.  The archive is just a different
    # container for the same staging tree.
    try:
        check_manifest_path_set(v_paths)
    except Exception as exc:
        raise cli_session.CliError(f"training export path is unsafe: {exc}") from exc

    by_buffer = io.BytesIO()
    with zipfile.ZipFile(by_buffer, "w", compression=zipfile.ZIP_STORED) as archive:
        for str_path in sorted(v_paths):
            info = zipfile.ZipInfo(str_path, date_time=k_training_zip_date)
            info.compress_type = zipfile.ZIP_STORED
            info.create_system = 0
            info.create_version = 20
            info.extract_version = 20
            info.external_attr = 0
            info.internal_attr = 0
            info.flag_bits = k_training_zip_flag
            archive.writestr(info, map_files[str_path].encode("utf-8"))
    return by_buffer.getvalue()


def write_no_clobber(path_output: Any, by_data: bytes) -> Path:
    """Publish complete bytes at ``path_output`` without ever replacing a file."""

    path_output = Path(path_output).expanduser()
    if path_output.name in ("", ".", ".."):
        raise cli_session.CliError("invalid output path")
    try:
        n_fd_dir = client_state.open_managed_dir(
            path_output.parent, b_create=True, n_mode=0o777, b_check_owner=False)
    except Exception as exc:  # noqa: BLE001
        raise cli_session.CliError(
            f"output directory is not safe: {path_output.parent}") from exc
    str_tmp = f".{path_output.name}.tmp.{secrets.token_hex(8)}"
    try:
        try:
            n_fd = os.open(
                str_tmp,
                os.O_WRONLY | os.O_CREAT | os.O_EXCL
                | getattr(os, "O_NOFOLLOW", 0) | getattr(os, "O_CLOEXEC", 0),
                0o600,
                dir_fd=n_fd_dir,
            )
        except OSError as exc:
            raise cli_session.CliError(
                f"cannot create temporary output for {path_output}") from exc
        try:
            view = memoryview(by_data)
            while view:
                n_written = os.write(n_fd, view)
                if n_written <= 0:
                    raise cli_session.CliError("cannot write complete output")
                view = view[n_written:]
            os.fsync(n_fd)
        finally:
            os.close(n_fd)
        try:
            os.link(str_tmp, path_output.name,
                    src_dir_fd=n_fd_dir, dst_dir_fd=n_fd_dir)
        except FileExistsError as exc:
            raise cli_session.CliError(
                f"output already exists; refusing to overwrite: {path_output}") from exc
        except OSError as exc:
            raise cli_session.CliError(
                f"cannot publish output atomically: {path_output}") from exc
        os.fsync(n_fd_dir)
    finally:
        try:
            os.unlink(str_tmp, dir_fd=n_fd_dir)
        except OSError:
            pass
        os.close(n_fd_dir)
    return path_output


def cmd_training_snapshot_download(args: Any) -> int:
    def _do(_args: Any) -> int:
        str_id = str(_args.snapshot_id)
        str_segment = urllib.parse.quote(str_id, safe="")
        if str_segment in ("", ".", ".."):
            raise cli_session.CliError("invalid snapshot ID")
        with _client_scope(_args) as (client, obj_session):
            js_export = client.transport.request_json(
                "GET", f"/v1/training/snapshots/{str_segment}/export")
        if not isinstance(js_export, dict):
            raise cli_session.CliError("training export response is not an object")
        map_files = js_export.get("files")
        if not isinstance(map_files, dict):
            raise cli_session.CliError("training export response has no `files` map")
        by_archive = build_training_archive(map_files)
        path_output = write_no_clobber(_args.output, by_archive)
        return _emit({
            "command": "training.snapshot-download",
            "endpoint": obj_session.endpoint,
            "project": obj_session.project,
            "snapshot_id": str_id,
            "output": str(path_output),
            "entry_count": len(map_files),
            "size": len(by_archive),
            "sha256": hashlib.sha256(by_archive).hexdigest(),
        })

    return _run(_do, args)
