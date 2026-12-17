"""Coverage tests for the static unified-CLI operation registry.

The C++ router table is the source of truth for every accepted HTTP
method/path pair.  These tests parse ``src/api/handlers.cpp`` (including
registrations split across lines) and hold ``sp_cli.operations`` to it.
"""

from __future__ import annotations

import re
from dataclasses import FrozenInstanceError
from pathlib import Path

import pytest

from sp_cli.operations import (
    QUALITY_ACTION_CHOICES,
    ROUTES,
    TRAINING_ACTION_CHOICES,
    WORKER_ROUTES,
    Operation,
)

k_repo_root = Path(__file__).resolve().parents[2]
k_handlers = k_repo_root / "src" / "api" / "handlers.cpp"

# router.add({ "METHOD", "path", ... }); method and path may be split over
# several lines by clang-format.
k_route_pattern = re.compile(
    r'router\.add\(\{\s*"(?P<method>GET|POST|PUT|DELETE|PATCH|HEAD)",\s*'
    r'"(?P<path>[^"]+)"',
    re.DOTALL,
)

k_worker_routes = {
    ("POST", "/v1/conversions/claim"): "worker conversion",
    ("POST", "/v1/conversions/{id}/heartbeat"): "worker conversion",
    ("POST", "/v1/conversions/{id}/complete"): "worker conversion",
    ("POST", "/v1/conversions/{id}/fail"): "worker conversion",
    ("POST", "/v1/ai-tasks/{id}/claim"): "worker ai",
    ("POST", "/v1/ai-tasks/{id}/windows/{window}/begin-call"): "worker ai",
    ("POST", "/v1/ai-tasks/{id}/windows/{window}/result"): "worker ai",
    ("GET", "/v1/ai-tasks/next-qc"): "worker ai",
    ("POST", "/v1/quality/worker-heartbeat"): "worker quality",
}

k_groups = {
    "auth",
    "upload",
    "blob",
    "package",
    "conversion",
    "annotation",
    "quality",
    "training",
    "lineage",
    "collection",
    "feedback",
    "active-learning",
    "ai",
    "admin",
    "status",
}

k_quality_actions = {
    "review",
    "recheck",
    "rework",
    "assign",
    "escalate",
    "retry",
    "restore",
    "evidence-save",
    "evidence-confirm",
}

k_training_actions = {"update", "freeze", "withdraw", "purge"}

k_non_default_responses = {
    ("GET", "/metrics"): "text",
    ("GET", "/v1/blobs/{id}"): "binary",
    ("HEAD", "/v1/blobs/{id}"): "headers",
    ("GET", "/v1/lineage/queries/{id}/export"): "text",
    ("HEAD", "/v1/annotation-previews/{preview}/versions/{version}/episodes/"
             "{episode}/cameras/{camera}"): "headers",
    ("GET", "/v1/annotation-previews/{preview}/versions/{version}/episodes/"
            "{episode}/cameras/{camera}"): "binary",
}

k_secret_output = {
    ("POST", "/v1/packages/{id}/annotation/episodes/{episode}/claim"),
    ("POST", "/v1/admin/ai-workers/{id}/credential"),
}


def _parse_router() -> dict[tuple[str, str], str]:
    """Return {(method, path): body mode} for every router.add registration."""
    source = k_handlers.read_text(encoding="utf-8")
    matches = list(k_route_pattern.finditer(source))
    routes: dict[tuple[str, str], str] = {}
    for index, match in enumerate(matches):
        end = matches[index + 1].start() if index + 1 < len(matches) else len(source)
        segment = source[match.start():end]
        body_match = re.search(r"BodyMode::(kBuffered|kStreamed|kNone)", segment)
        if body_match is None:
            raise AssertionError(f"router block lacks BodyMode: {segment[:120]!r}")
        mode = body_match.group(1)
        path = match.group("path")
        if mode == "kBuffered":
            body = "json"
        elif mode == "kStreamed":
            body = "binary" if path.endswith("/parts/{number}") else "json"
        else:
            body = "none"
        key = (match.group("method"), path)
        assert key not in routes, f"duplicate router registration: {key}"
        routes[key] = body
    return routes


def _by_command() -> dict[tuple[str, ...], Operation]:
    return {operation.command: operation for operation in ROUTES}


def test_router_parse_handles_wrapped_registrations() -> None:
    routes = _parse_router()
    assert len(routes) == 198
    # These registrations are deliberately wrapped over multiple lines.
    assert ("GET", "/v1/collection-tasks/{id}/closures/{closure_id}/"
                   "plan-feedback/template") in routes
    assert ("GET", "/v1/packages/{id}/versions/{version}/annotation/"
                   "episodes/{episode}/preview") in routes
    assert ("HEAD", "/v1/annotation-previews/{preview}/versions/{version}/"
                    "episodes/{episode}/cameras/{camera}") in routes


def test_registry_covers_every_operator_route() -> None:
    source = _parse_router()
    operator_routes = set(source) - set(k_worker_routes)
    registered_routes = {(operation.method, operation.path) for operation in ROUTES}

    assert registered_routes == operator_routes
    assert len(source) == 198
    assert len(operator_routes) == 189
    assert len(ROUTES) == 189
    assert len(registered_routes) == len(ROUTES)
    assert {operation.command for operation in ROUTES} == set(_by_command())
    assert len({operation.command for operation in ROUTES}) == len(ROUTES)


def test_registry_paths_and_bodies_match_router() -> None:
    source = _parse_router()
    for operation in ROUTES:
        key = (operation.method, operation.path)
        assert key in source, f"{operation.command} does not match a router path"
        assert operation.path.startswith("/")
        assert operation.body == source[key], f"body mismatch for {operation.command}"
        assert operation.body in {"none", "json", "binary"}
        assert operation.response in {"json", "text", "binary", "headers"}
        assert operation.help


def test_response_metadata_matches_source_contract() -> None:
    for operation in ROUTES:
        key = (operation.method, operation.path)
        assert operation.response == k_non_default_responses.get(key, "json"), key


def test_secret_output_is_limited_to_one_time_credentials() -> None:
    by_key = {(operation.method, operation.path): operation for operation in ROUTES}
    for operation in ROUTES:
        key = (operation.method, operation.path)
        assert operation.secret_output is (key in k_secret_output), key

    # The admin token endpoint accepts caller plaintext and only echoes a digest.
    assert by_key[("POST", "/v1/admin/tokens")].secret_output is False


def test_worker_routes_are_explicit_and_separate() -> None:
    assert WORKER_ROUTES == k_worker_routes
    operator_routes = {(operation.method, operation.path) for operation in ROUTES}
    assert not (set(WORKER_ROUTES) & operator_routes)
    assert list(WORKER_ROUTES.values()).count("worker conversion") == 4
    assert list(WORKER_ROUTES.values()).count("worker ai") == 4

    # Operator task creation is not a worker pickup route.
    task_create = _by_command()[("ai", "task-create")]
    assert (task_create.method, task_create.path) == ("POST", "/v1/ai-tasks")
    assert ("POST", "/v1/ai-tasks") not in WORKER_ROUTES


def test_mandatory_operator_integration_names() -> None:
    expected = {
        ("package", "create"): ("POST", "/v1/packages"),
        ("package", "version-create"): ("POST", "/v1/packages/{id}/versions"),
        ("package", "manifest-set"): (
            "PUT", "/v1/packages/{id}/versions/{version}/manifest"),
        ("package", "publish"): (
            "POST", "/v1/packages/{id}/versions/{version}/publish"),
        ("package", "version-get"): (
            "GET", "/v1/packages/{id}/versions/{version}"),
        ("upload", "part-put"): ("PUT", "/v1/uploads/{id}/parts/{number}"),
        ("blob", "get"): ("GET", "/v1/blobs/{id}"),
        ("status", "metrics"): ("GET", "/metrics"),
    }
    by_command = _by_command()
    for command, route in expected.items():
        assert command in by_command, command
        operation = by_command[command]
        assert (operation.method, operation.path) == route


def test_command_groups_and_auth_commands() -> None:
    assert {operation.command[0] for operation in ROUTES} == k_groups
    auth_commands = {operation.command for operation in ROUTES
                     if operation.command[0] == "auth"}
    assert auth_commands == {
        ("auth", "login"),
        ("auth", "session"),
        ("auth", "project"),
        ("auth", "logout"),
    }
    for operation in ROUTES:
        assert len(operation.command) >= 2, operation.command
        assert all(part and " " not in part for part in operation.command), operation.command


def test_action_choices_metadata() -> None:
    by_command = _by_command()
    quality = by_command[("quality", "episode-action")]
    training = by_command[("training", "snapshot-action")]

    assert quality.action_choices == QUALITY_ACTION_CHOICES
    assert training.action_choices == TRAINING_ACTION_CHOICES
    assert set(quality.action_choices) == k_quality_actions
    assert set(training.action_choices) == k_training_actions
    assert quality.path.endswith("/actions/{action}")
    assert training.path.endswith("/{action}")

    action_routes = {operation.path for operation in ROUTES if operation.action_choices}
    assert action_routes == {quality.path, training.path}
    for operation in ROUTES:
        if operation not in (quality, training):
            assert operation.action_choices == ()


def test_operation_dataclass_is_frozen() -> None:
    assert Operation.__dataclass_params__.frozen is True
    operation = Operation(("status", "live"), "GET", "/health/live", "Liveness.")
    with pytest.raises(FrozenInstanceError):
        operation.method = "POST"  # type: ignore[misc]
