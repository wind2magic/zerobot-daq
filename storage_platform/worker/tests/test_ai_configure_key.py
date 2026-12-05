"""`ai_configure_key` operator CLI tests: offline, synthetic key, TMP dirs.

Covered:

- interactive two-step prompt with injectable no-echo seam; non-TTY and
  getpass echo fallback are rejected;
- owner-only 0600 regular file created atomically in an owner-controlled dir;
- existing targets (file/symlink/dir) are never replaced;
- temporary files are cleaned up on write/link/verification failure;
- key never accepted from argv/env and never appears in output/exceptions;
- the accepted transport's `load_api_key_from_file()` reads the result.
"""

from __future__ import annotations

import getpass
import os
import socket
import stat
import sys
import warnings
from pathlib import Path

import pytest

k_repo_root = Path(__file__).resolve().parents[2]
for str_path in (str(k_repo_root / "python"), str(k_repo_root / "worker")):
    if str_path not in sys.path:
        sys.path.insert(0, str_path)

from sp_worker import ai_configure_key as configure
from sp_worker import ai_responses_transport as transport

# Clearly synthetic, visible-ASCII keys.
k_key = "sk-test-SYNTHETIC-0123456789abcdef"
k_other_key = "sk-test-SYNTHETIC-fedcba9876543210"


@pytest.fixture(autouse=True)
def _forbid_real_network(monkeypatch):
    """Local provisioning must never touch the network."""
    def _fail(*args, **kwargs):
        raise AssertionError("offline test attempted real network access")

    monkeypatch.setattr(socket, "getaddrinfo", _fail)
    monkeypatch.setattr(socket, "socket", _fail)


class _Prompt:
    """Injectable no-echo prompt seam that records calls."""

    def __init__(self, *values: str) -> None:
        self.values = list(values)
        self.calls: list = []

    def __call__(self, str_prompt: str) -> str:
        self.calls.append(str_prompt)
        if not self.values:
            raise AssertionError("unexpected extra prompt")
        return self.values.pop(0)


@pytest.fixture()
def safe_dir(tmp_path: Path) -> Path:
    """Owner-controlled test directory for key files."""
    tmp_path.chmod(0o700)
    return tmp_path


def _configure(path: Path, *values: str) -> _Prompt:
    prompt = _Prompt(*values)
    configure.configure_key(str(path), prompt_secret=prompt)
    return prompt


def _assert_no_temp_files(path_dir: Path) -> None:
    lst_names = [obj_path.name for obj_path in path_dir.iterdir()]
    assert not [str_name for str_name in lst_names
                if str_name.startswith(".sp-ai-key-")]


# ---------------------------------------------------------------------------
# Happy path
# ---------------------------------------------------------------------------

def test_creates_owner_only_file_and_transport_reads_it(safe_dir):
    """0600 regular file is created and accepted by the real consumer."""
    path = safe_dir / "openai.key"

    prompt = _configure(path, k_key, k_key)

    assert prompt.calls == ["OpenAI API key: ", "Confirm OpenAI API key: "]
    st_file = path.stat()
    assert stat.S_ISREG(st_file.st_mode)
    assert stat.S_IMODE(st_file.st_mode) == 0o600
    assert st_file.st_uid == os.geteuid()
    assert path.read_bytes() == (k_key + "\n").encode("ascii")
    assert transport.load_api_key_from_file(str(path)) == k_key
    assert list(safe_dir.iterdir()) == [path]
    _assert_no_temp_files(safe_dir)


def test_accepts_pathlib_target(safe_dir):
    """PathLike inputs are accepted, not only str."""
    path = safe_dir / "pathlike.key"
    configure.configure_key(path, prompt_secret=_Prompt(k_key, k_key))
    assert transport.load_api_key_from_file(str(path)) == k_key


def test_restrictive_umask_still_forces_0600(safe_dir):
    """fchmod makes the file 0600 even under a hostile umask."""
    path = safe_dir / "umask.key"
    n_old_umask = os.umask(0o777)
    try:
        _configure(path, k_key, k_key)
    finally:
        os.umask(n_old_umask)
    assert stat.S_IMODE(path.stat().st_mode) == 0o600


# ---------------------------------------------------------------------------
# Existing target: create-only MVP
# ---------------------------------------------------------------------------

def test_rejects_existing_file_and_preserves_it(safe_dir):
    """Existing file is untouched and prompting never starts."""
    path = safe_dir / "existing.key"
    path.write_bytes(b"old-key\n")
    path.chmod(0o600)
    prompt = _Prompt(k_key, k_key)

    with pytest.raises(configure.ConfigureKeyError):
        configure.configure_key(str(path), prompt_secret=prompt)

    assert path.read_bytes() == b"old-key\n"
    assert stat.S_IMODE(path.stat().st_mode) == 0o600
    assert prompt.calls == []


def test_rejects_existing_symlink_target(safe_dir):
    """Dangling/existing symlink target is not followed or replaced."""
    path_real = safe_dir / "real.key"
    path_link = safe_dir / "link.key"
    path_link.symlink_to(path_real)
    prompt = _Prompt(k_key, k_key)

    with pytest.raises(configure.ConfigureKeyError):
        configure.configure_key(str(path_link), prompt_secret=prompt)

    assert path_link.is_symlink()
    assert not path_real.exists()
    assert prompt.calls == []


def test_rejects_existing_directory_target(safe_dir):
    """Directory target is not replaced."""
    path = safe_dir / "target-dir"
    path.mkdir()
    prompt = _Prompt(k_key, k_key)

    with pytest.raises(configure.ConfigureKeyError):
        configure.configure_key(str(path), prompt_secret=prompt)

    assert path.is_dir()
    assert prompt.calls == []


# ---------------------------------------------------------------------------
# Key confirmation and shape
# ---------------------------------------------------------------------------

def test_confirmation_mismatch_does_not_create(safe_dir):
    """Two different prompts never touch the filesystem."""
    path = safe_dir / "mismatch.key"
    prompt = _Prompt(k_key, k_other_key)

    with pytest.raises(configure.ConfigureKeyError) as exc_info:
        configure.configure_key(str(path), prompt_secret=prompt)

    assert not path.exists()
    assert k_key not in str(exc_info.value)
    assert k_other_key not in str(exc_info.value)
    assert prompt.calls == ["OpenAI API key: ", "Confirm OpenAI API key: "]


@pytest.mark.parametrize("str_bad_key", [
    "",
    " ",
    "bad key",
    "sk-\nkey",
    "sk-\tkey",
    "sk-\u00e9key",
    "a" * (configure.k_max_key_chars + 1),
])
def test_invalid_keys_do_not_create(safe_dir, str_bad_key):
    """Empty/space/control/non-ASCII/too-long keys are rejected."""
    path = safe_dir / "invalid.key"
    prompt = _Prompt(str_bad_key, str_bad_key)

    with pytest.raises(configure.ConfigureKeyError) as exc_info:
        configure.configure_key(str(path), prompt_secret=prompt)

    assert not path.exists()
    if str_bad_key and str_bad_key.strip():
        assert str_bad_key not in str(exc_info.value)


# ---------------------------------------------------------------------------
# Path and directory safety
# ---------------------------------------------------------------------------

@pytest.mark.parametrize("str_path", [
    "relative.key",
    "",
    "/tmp/\x00key",
])
def test_rejects_invalid_paths_before_prompt(safe_dir, str_path):
    """Relative, empty, or NUL paths fail without prompting."""
    prompt = _Prompt(k_key, k_key)

    with pytest.raises(configure.ConfigureKeyError):
        configure.configure_key(str_path, prompt_secret=prompt)

    assert prompt.calls == []


def test_rejects_trailing_slash_path_before_prompt(safe_dir):
    """A trailing slash has no file basename."""
    prompt = _Prompt(k_key, k_key)
    with pytest.raises(configure.ConfigureKeyError):
        configure.configure_key(str(safe_dir) + "/", prompt_secret=prompt)
    assert prompt.calls == []


def test_rejects_missing_parent_before_prompt(safe_dir):
    """Missing owner-controlled directory fails before prompting."""
    path = safe_dir / "missing" / "key"
    prompt = _Prompt(k_key, k_key)

    with pytest.raises(configure.ConfigureKeyError):
        configure.configure_key(str(path), prompt_secret=prompt)

    assert prompt.calls == []
    assert not path.exists()


def test_rejects_group_or_world_writable_directory(tmp_path):
    """Group/world-writable parent is not owner-controlled."""
    path_dir = tmp_path / "open-dir"
    path_dir.mkdir()
    path_dir.chmod(0o777)
    prompt = _Prompt(k_key, k_key)

    with pytest.raises(configure.ConfigureKeyError):
        configure.configure_key(
            str(path_dir / "key"), prompt_secret=prompt)

    assert prompt.calls == []


def test_rejects_symlink_parent_before_prompt(tmp_path):
    """Symlinked parent directory is rejected without following it."""
    path_real = tmp_path / "real-dir"
    path_real.mkdir()
    path_real.chmod(0o700)
    path_link = tmp_path / "link-dir"
    path_link.symlink_to(path_real)
    prompt = _Prompt(k_key, k_key)

    with pytest.raises(configure.ConfigureKeyError):
        configure.configure_key(
            str(path_link / "key"), prompt_secret=prompt)

    assert prompt.calls == []
    assert not (path_real / "key").exists()


# ---------------------------------------------------------------------------
# Atomicity and cleanup
# ---------------------------------------------------------------------------

def test_write_failure_leaves_no_final_or_temp(safe_dir, monkeypatch):
    """A write failure cleans up the temp file and creates no target."""
    path = safe_dir / "write-fail.key"

    def fn_fail(n_fd, b_data):
        raise OSError("simulated write failure")

    monkeypatch.setattr(configure, "_write_all", fn_fail)

    with pytest.raises(configure.ConfigureKeyError):
        _configure(path, k_key, k_key)

    assert not path.exists()
    assert list(safe_dir.iterdir()) == []


def test_link_failure_leaves_no_final_or_temp(safe_dir, monkeypatch):
    """A publish/link failure cleans up the temp file."""
    path = safe_dir / "link-fail.key"

    def fn_fail(*args, **kwargs):
        raise OSError("simulated link failure")

    monkeypatch.setattr(configure.os, "link", fn_fail)

    with pytest.raises(configure.ConfigureKeyError):
        _configure(path, k_key, k_key)

    assert not path.exists()
    assert list(safe_dir.iterdir()) == []


def test_verification_failure_removes_published_file(safe_dir, monkeypatch):
    """If the transport consumer cannot read it, the published file is removed."""
    path = safe_dir / "verify-fail.key"

    def fn_fail(str_path):
        raise RuntimeError("simulated consumer failure")

    monkeypatch.setattr(transport, "load_api_key_from_file", fn_fail)

    with pytest.raises(configure.ConfigureKeyError):
        _configure(path, k_key, k_key)

    assert not path.exists()
    assert list(safe_dir.iterdir()) == []


# ---------------------------------------------------------------------------
# No TTY / no echo fallback
# ---------------------------------------------------------------------------

def test_default_prompt_rejects_non_tty_without_reading(monkeypatch):
    """Non-TTY input fails before getpass is ever called."""
    class _FakeStdin:
        @staticmethod
        def isatty() -> bool:
            return False

    lst_called = []

    def fn_getpass(*args, **kwargs):
        lst_called.append(1)
        raise AssertionError("getpass must not be called")

    monkeypatch.setattr(configure.sys, "stdin", _FakeStdin())
    monkeypatch.setattr(configure.getpass, "getpass", fn_getpass)

    with pytest.raises(configure.ConfigureKeyError):
        configure._default_prompt_secret("OpenAI API key: ")

    assert lst_called == []


def test_default_prompt_rejects_getpass_echo_warning(monkeypatch):
    """Fallback warning becomes an error before any read/echo step."""
    class _FakeStdin:
        @staticmethod
        def isatty() -> bool:
            return True

    lst_after_warning = []

    def fn_getpass(str_prompt, stream=None):
        warnings.warn("fallback", getpass.GetPassWarning)
        # Regression sentry: must never be reached once the warning is escalated.
        lst_after_warning.append("read_attempt")
        raise AssertionError("getpass fallback read was attempted")

    monkeypatch.setattr(configure.sys, "stdin", _FakeStdin())
    monkeypatch.setattr(configure.getpass, "getpass", fn_getpass)

    with pytest.raises(configure.ConfigureKeyError) as exc_info:
        configure._default_prompt_secret("OpenAI API key: ")

    assert lst_after_warning == []
    assert k_key not in str(exc_info.value)


# ---------------------------------------------------------------------------
# CLI surface
# ---------------------------------------------------------------------------

def test_main_success_prints_generic_completion(safe_dir, monkeypatch, capsys):
    """Success prints only the fixed completion line."""
    path = safe_dir / "main.key"
    monkeypatch.setattr(
        configure, "_default_prompt_secret", _Prompt(k_key, k_key))

    n_rc = configure.main(["--key-file", str(path)])

    captured = capsys.readouterr()
    assert n_rc == 0
    assert captured.out == configure.k_completion_message + "\n"
    assert captured.err == ""
    assert k_key not in captured.out + captured.err
    assert transport.load_api_key_from_file(str(path)) == k_key


def test_main_mismatch_prints_generic_error(safe_dir, monkeypatch, capsys):
    """Failure prints a generic error without either secret."""
    path = safe_dir / "main-mismatch.key"
    monkeypatch.setattr(
        configure, "_default_prompt_secret", _Prompt(k_key, k_other_key))

    n_rc = configure.main(["--key-file", str(path)])

    captured = capsys.readouterr()
    assert n_rc == 1
    assert "error:" in captured.err
    assert k_key not in captured.out + captured.err
    assert k_other_key not in captured.out + captured.err
    assert not path.exists()


def test_main_rejects_api_key_argv_without_echoing_it(safe_dir, capsys):
    """Unknown --api-key argv is rejected without echoing its value."""
    path = safe_dir / "argv.key"

    with pytest.raises(SystemExit) as exc_info:
        configure.main(["--key-file", str(path), "--api-key", k_key])

    captured = capsys.readouterr()
    assert exc_info.value.code == 2
    assert k_key not in captured.out + captured.err
    assert not path.exists()


def test_main_requires_key_file(capsys):
    """--key-file is required."""
    with pytest.raises(SystemExit) as exc_info:
        configure.main([])
    assert exc_info.value.code == 2


def test_environment_key_is_ignored(safe_dir, monkeypatch):
    """An environment variable is not a key source."""
    path = safe_dir / "env.key"
    monkeypatch.setenv("OPENAI_API_KEY", "sk-environment-secret")

    prompt = _Prompt(k_key, k_key)
    configure.configure_key(str(path), prompt_secret=prompt)

    assert transport.load_api_key_from_file(str(path)) == k_key
    assert b"sk-environment-secret" not in path.read_bytes()


def test_write_error_does_not_echo_key(safe_dir, monkeypatch):
    """Underlying OSError text never reaches the public exception."""
    path = safe_dir / "error.key"

    def fn_fail(n_fd, b_data):
        raise OSError(f"device error for {k_key}")

    monkeypatch.setattr(configure, "_write_all", fn_fail)

    with pytest.raises(configure.ConfigureKeyError) as exc_info:
        _configure(path, k_key, k_key)

    assert k_key not in str(exc_info.value)
    assert not path.exists()
    assert list(safe_dir.iterdir()) == []
