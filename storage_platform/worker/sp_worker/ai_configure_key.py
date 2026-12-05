"""Operator-local provisioning of the OpenAI Responses API key.

This is a local operator CLI, not an HTTP/API or Web UI path. It reads the key
interactively with a no-echo terminal prompt, requires confirmation, and writes
an owner-only regular file for the accepted transport's
`load_api_key_from_file()` consumer.

Safety rules:

- The key is never accepted from argv or the environment.
- Non-TTY input and getpass echo fallback are rejected.
- The target must be an absolute path in an existing directory owned by the
  current user and not group/world writable.
- The file is published atomically (temp file + hard link) with mode 0600 and
  is verified with `load_api_key_from_file()` before success is reported.
- Existing targets are never replaced; this MVP has no rotation flag.
- No network access, no key logging/echo, and errors carry only generic text.

The `sp_worker` package must be importable, for example after
`pip install -e ./worker` or with `PYTHONPATH=worker`.
"""

from __future__ import annotations

import argparse
import getpass
import os
import secrets
import stat
import sys
import warnings
from typing import Callable, Optional, Tuple

from . import ai_responses_transport as transport

# Mirror the accepted transport consumer contract.
k_max_key_chars = transport.k_max_api_key_chars
k_key_file_mode = 0o600
k_dir_write_mask = 0o022
k_completion_message = "API key file created."
# Only an explicit, documented error message is ever printed.
k_error_prefix = "error: "


class ConfigureKeyError(Exception):
    """Local provisioning error with a fixed, secret-free message."""


def _validate_key(str_key: object) -> str:
    """Apply the accepted transport's API key shape invariants."""
    if not isinstance(str_key, str) or not str_key:
        raise ConfigureKeyError("API key must be a non-empty string")
    if len(str_key) > k_max_key_chars:
        raise ConfigureKeyError("API key exceeds its length limit")
    if any(ord(str_char) < 0x21 or ord(str_char) > 0x7E
           for str_char in str_key):
        raise ConfigureKeyError(
            "API key must contain only visible ASCII without spaces")
    return str_key


def _default_prompt_secret(str_prompt: str) -> str:
    """Read one secret line with no echo; reject non-TTY fallback before read."""
    if sys.stdin is None or not sys.stdin.isatty():
        raise ConfigureKeyError("interactive terminal required")
    if sys.stderr is None:
        raise ConfigureKeyError("interactive terminal required")
    try:
        with warnings.catch_warnings():
            # getpass.fallback_getpass warns BEFORE _raw_input(); escalating the
            # warning to an exception prevents any echoed read fallback.
            warnings.simplefilter("error", getpass.GetPassWarning)
            str_secret = getpass.getpass(str_prompt, stream=sys.stderr)
    except getpass.GetPassWarning:
        raise ConfigureKeyError("no-echo terminal input required") from None
    except (EOFError, KeyboardInterrupt):
        raise ConfigureKeyError("interactive input aborted") from None
    return str_secret


def _read_confirmed_key(fn_prompt: Callable[[str], str]) -> str:
    """Prompt twice, compare, then validate the key shape."""
    str_first = fn_prompt("OpenAI API key: ")
    str_second = fn_prompt("Confirm OpenAI API key: ")
    if str_first != str_second:
        raise ConfigureKeyError("API key confirmation does not match")
    return _validate_key(str_first)


def _split_absolute_path(str_key_file: object) -> Tuple[str, str]:
    """Require an absolute local file path with a non-empty safe basename."""
    try:
        str_path = os.fsdecode(os.fspath(str_key_file))
    except (TypeError, ValueError):
        raise ConfigureKeyError("key file path is invalid") from None
    if not str_path:
        raise ConfigureKeyError("key file path must not be empty")
    if "\x00" in str_path:
        raise ConfigureKeyError("key file path is invalid")
    if not os.path.isabs(str_path):
        raise ConfigureKeyError("key file path must be absolute")
    str_dir = os.path.dirname(str_path)
    str_name = os.path.basename(str_path)
    if not str_dir or not str_name or str_name in (".", ".."):
        raise ConfigureKeyError("key file path is invalid")
    return str_dir, str_name


def _open_owner_dir(str_dir: str) -> int:
    """Open and pin an owner-controlled existing directory without symlinks."""
    try:
        st_link = os.lstat(str_dir)
    except OSError:
        raise ConfigureKeyError(
            "key directory must be an existing owner-controlled directory") from None
    if stat.S_ISLNK(st_link.st_mode):
        raise ConfigureKeyError("key directory must not be a symbolic link")

    n_flags = (os.O_RDONLY
               | getattr(os, "O_DIRECTORY", 0)
               | getattr(os, "O_NOFOLLOW", 0)
               | getattr(os, "O_CLOEXEC", 0))
    try:
        n_dir_fd = os.open(str_dir, n_flags)
    except OSError:
        raise ConfigureKeyError(
            "key directory must be an existing owner-controlled directory") from None
    try:
        st_dir = os.fstat(n_dir_fd)
        if not stat.S_ISDIR(st_dir.st_mode):
            raise ConfigureKeyError("key path parent must be a directory")
        if st_dir.st_uid != os.geteuid():
            raise ConfigureKeyError(
                "key directory must be owned by the current user")
        if st_dir.st_mode & k_dir_write_mask:
            raise ConfigureKeyError(
                "key directory must not be group/world writable")
    except BaseException:
        try:
            os.close(n_dir_fd)
        except OSError:
            pass
        raise
    return n_dir_fd


def _ensure_target_absent(n_dir_fd: int, str_name: str) -> None:
    """Reject any existing target (regular file, symlink, or directory)."""
    try:
        os.stat(str_name, dir_fd=n_dir_fd, follow_symlinks=False)
    except FileNotFoundError:
        return
    except OSError:
        raise ConfigureKeyError("key file path could not be inspected") from None
    raise ConfigureKeyError("key file already exists")


def _write_all(n_fd: int, b_data: bytes) -> None:
    """Write all bytes to a file descriptor."""
    n_offset = 0
    while n_offset < len(b_data):
        n_written = os.write(n_fd, b_data[n_offset:])
        if n_written <= 0:
            raise OSError("short write")
        n_offset += n_written


def _unlink_quiet(n_dir_fd: int, str_name: str) -> None:
    """Best-effort unlink within the pinned directory."""
    try:
        os.unlink(str_name, dir_fd=n_dir_fd)
    except OSError:
        pass


def _create_temp(n_dir_fd: int) -> Tuple[int, str]:
    """Create a unique owner-only temp file in the pinned directory."""
    n_attempt = 0
    while n_attempt < 8:
        n_attempt += 1
        str_tmp = f".sp-ai-key-{secrets.token_hex(16)}.tmp"
        try:
            n_tmp_fd = os.open(
                str_tmp,
                os.O_WRONLY | os.O_CREAT | os.O_EXCL
                | getattr(os, "O_NOFOLLOW", 0)
                | getattr(os, "O_CLOEXEC", 0),
                k_key_file_mode,
                dir_fd=n_dir_fd,
            )
            return n_tmp_fd, str_tmp
        except FileExistsError:
            continue
        except (OSError, ValueError):
            raise ConfigureKeyError("key file could not be created") from None
    raise ConfigureKeyError("key file could not be created")


def _write_key_atomically(n_dir_fd: int, str_name: str, str_key: str) -> None:
    """Publish the key with temp file + hard link; never replace an existing file."""
    # Authoritative absence check: O_EXCL temp creation and link() below still
    # protect against a race; this pre-check only avoids prompting for an
    # obviously existing target.
    _ensure_target_absent(n_dir_fd, str_name)

    b_payload = (str_key + "\n").encode("ascii")
    n_tmp_fd, str_tmp = _create_temp(n_dir_fd)
    try:
        os.fchmod(n_tmp_fd, k_key_file_mode)
        _write_all(n_tmp_fd, b_payload)
        os.fsync(n_tmp_fd)
        st_file = os.fstat(n_tmp_fd)
        if (not stat.S_ISREG(st_file.st_mode)
                or st_file.st_uid != os.geteuid()
                or stat.S_IMODE(st_file.st_mode) != k_key_file_mode):
            raise ConfigureKeyError("key file permissions could not be enforced")
    except BaseException:
        try:
            os.close(n_tmp_fd)
        except OSError:
            pass
        _unlink_quiet(n_dir_fd, str_tmp)
        raise

    try:
        os.close(n_tmp_fd)
    except OSError:
        _unlink_quiet(n_dir_fd, str_tmp)
        raise ConfigureKeyError("key file could not be created") from None

    try:
        os.link(str_tmp, str_name,
                src_dir_fd=n_dir_fd, dst_dir_fd=n_dir_fd)
    except FileExistsError:
        _unlink_quiet(n_dir_fd, str_tmp)
        raise ConfigureKeyError("key file already exists") from None
    except OSError:
        _unlink_quiet(n_dir_fd, str_tmp)
        raise ConfigureKeyError("key file could not be created") from None

    try:
        os.unlink(str_tmp, dir_fd=n_dir_fd)
    except OSError:
        # Do not leave a second copy of the key behind.
        _unlink_quiet(n_dir_fd, str_name)
        raise ConfigureKeyError("key file could not be published safely") from None

    # Directory fsync is best-effort; the key file itself is already fsynced.
    try:
        os.fsync(n_dir_fd)
    except OSError:
        pass


def _verify_published(str_path: str, str_key: str) -> None:
    """Use the accepted transport consumer to prove the file is usable."""
    try:
        str_loaded = transport.load_api_key_from_file(str_path)
    except Exception:
        raise ConfigureKeyError("key file could not be verified") from None
    if str_loaded != str_key:
        raise ConfigureKeyError("key file could not be verified")


def configure_key(str_key_file: object, *,
                  prompt_secret: Optional[Callable[[str], str]] = None) -> None:
    """Interactively write an owner-only OpenAI API key file.

    Args:
        str_key_file: Absolute target path in an existing owner-controlled dir.
        prompt_secret: Optional test seam; must be a no-echo prompt callable.
            Production callers should leave it None so `getpass` is used.

    Raises:
        ConfigureKeyError: Invalid path/key input, non-TTY prompt, existing
            target, unsafe directory, or failed atomic publish/verification.
    """
    str_dir, str_name = _split_absolute_path(str_key_file)
    fn_prompt = _default_prompt_secret if prompt_secret is None else prompt_secret
    if not callable(fn_prompt):
        raise ConfigureKeyError("prompt function is not callable")

    # Validate the directory and target before asking for the secret.
    n_dir_fd = _open_owner_dir(str_dir)
    try:
        _ensure_target_absent(n_dir_fd, str_name)
        str_key = _read_confirmed_key(fn_prompt)
        try:
            _write_key_atomically(n_dir_fd, str_name, str_key)
        except OSError:
            raise ConfigureKeyError("key file could not be created") from None
        try:
            _verify_published(os.path.join(str_dir, str_name), str_key)
        except ConfigureKeyError:
            _unlink_quiet(n_dir_fd, str_name)
            raise
    finally:
        try:
            os.close(n_dir_fd)
        except OSError:
            pass


class _SafetyArgumentParser(argparse.ArgumentParser):
    """Never echo offending argv values, which may accidentally be a key."""

    def error(self, message: str) -> None:
        self.print_usage(sys.stderr)
        self.exit(2, f"{self.prog}: error: invalid arguments\n")


def main(argv: Optional[list] = None) -> int:
    """CLI entry point for `python -m sp_worker.ai_configure_key`."""
    parser = _SafetyArgumentParser(
        prog="python -m sp_worker.ai_configure_key",
        allow_abbrev=False,
        description=("Interactively write an owner-only OpenAI API key file. "
                     "The key is never accepted from argv or the environment; "
                     "existing files are never replaced."),
    )
    parser.add_argument(
        "--key-file",
        required=True,
        metavar="ABS_PATH",
        help="absolute local path in an existing owner-controlled directory",
    )
    args = parser.parse_args(argv)

    try:
        configure_key(args.key_file)
    except ConfigureKeyError as exc:
        print(f"{k_error_prefix}{exc}", file=sys.stderr)
        return 1
    except OSError:
        print(f"{k_error_prefix}key file could not be created", file=sys.stderr)
        return 1

    print(k_completion_message)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())


__all__ = [
    "ConfigureKeyError",
    "configure_key",
    "k_completion_message",
    "k_max_key_chars",
    "main",
]
