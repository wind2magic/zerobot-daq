# Repository Guidelines

## Project Structure & Module Organization

- `src/`: C++20 service sources; `common/` utilities, `http/` transport, `api/` gateway, and `engine/` Raft/RocksDB storage.
- `include/`: public headers, sibling to `src/` and mirroring its module subdirectories (`common/`, `http/`, `api/`, `engine/`); includes stay module-qualified, e.g. `#include "engine/command.h"`.
- `python/sp_client/` and `python/sp_admin/`: SDK and administration CLI.
- `worker/sp_worker/` and `worker/qc/`: conversion workers and quality checks.
- `web/src/`: React/TypeScript UI, components, and styles; built independently with Vite.
- `tests/`, `python/tests/`, `worker/tests/`, and `web/test_*.mjs`: automated tests.
- `proto/`, `docs/`, `deploy/`, and `scripts/`: RPC contracts, specifications, deployment examples, and tooling. Keep generated `build*/` and `web/dist/` artifacts out of commits.

## Build, Test, and Development Commands

Run from the repository root unless indicated:

```bash
cmake -S . -B build && cmake --build build -j
ctest --test-dir build --output-on-failure
python3 -m pip install -e '.[dev]' -e ./worker
python3 -m pytest python/tests/ worker/tests/ -q
cd web && npm ci && npm run dev
```

CMake builds the backend; CTest runs C++ tests; pytest covers SDK, worker, and integration behavior. In `web/`, use `npm run build` for TypeScript checking/production output and `npm test` for contract tests. Node.js 20+ is required. Run `./build/storage-server` after configuring and bootstrapping a local store as described in `README.md`.

## Coding Style & Naming Conventions

Use four spaces in C++/Python and two in TypeScript/TSX. Follow `docs/coding-style.md`: C++ variables use type prefixes (`strName`, `m_strName`), functions lowerCamelCase, types PascalCase, and constants `kPascalCase`. Python uses snake_case with prefixes (`str_url`); Python/TypeScript function locals may use plain descriptive names. Preserve existing interfaces. Keep compiler warnings clean; no standalone formatter/linter is configured.

## Testing Guidelines

Add regression coverage for changed behavior: C++ `*_unit.cpp`, pytest `test_*.py`, or Web `test_*.mjs`; browser smoke tests use Playwright. Set `SP_TEST_SERVER_BIN` to an absolute backend path and `SP_REQUIRE_SERVER_BIN=1` to prevent missing-binary skips. C++ coverage uses `SP_ENABLE_COVERAGE=ON` and the `coverage` target with gcovr; no numeric threshold is enforced. Report skipped checks explicitly.

## Commit & Pull Request Guidelines

History uses `web: ...` and `fix(scope): ...`, often with Chinese descriptions. Keep each commit focused. PRs should explain behavior, link relevant issues/design sections, report validation commands/results, and include screenshots for UI changes. Update affected API, architecture, and operations documents alongside code.

## Architecture & Configuration

Keep API gateways on `StorageEngine` interfaces; do not read RocksDB keys directly. Consult `docs/api.md` for shared HTTP/SDK/UI contracts. Read configuration defaults in `include/common/config.h`; keep credentials out of commits.

## Multi-Agent Collaboration

- The main agent owns task decomposition, shared contracts, integration, and final verification. Subagents do not start automatically; dispatch them explicitly with the task tool when the rules below call for it.
- Delegate only when work has independent file/module boundaries and enough scope to benefit from parallel work. Keep small, single-file, sequential, or tightly coupled changes with the main agent. Use the smallest useful batch; do not spawn agents just to fill roles.
- Before dispatch, assign each worker exclusive paths and state the goal, relevant interfaces, non-goals, acceptance criteria, and focused check. Do not let multiple workers edit the same file. The main agent owns shared contracts and resolves conflicts.
- Use `scout` for read-only investigation when a subsystem or call path is not yet mapped. Give findings and file references to the implementation owner; do not ask scout to implement.
- Use `task` for a substantial, isolated implementation slice. Use `sonic` only for mechanical edits or bounded data collection that needs little reasoning.
- Use `reviewer` after a meaningful implementation when correctness, API compatibility, storage behavior, or concurrency risks warrant an independent review. Provide the relevant diff and contract. Reviewers report findings; the main agent decides and integrates fixes.
- Use `security-reviewer` when changes cross authentication, authorization, credentials, untrusted input, file transfer, or worker trust boundaries. Do not treat a general code review as a substitute for security review.
- For frontend work, do not assume the `ui` model role routes work automatically. Use a discovered UI-specific agent or explicitly selected Minimax model only when the current session exposes it; otherwise keep the work with the main agent or a normal `task` worker and state the actual model limitation.
- Keep coordination shallow: the main agent is the default dispatcher. Do not let workers create more workers unless an explicitly scoped review needs read-only `scout` research and the agent policy permits it.
- Each worker runs only fast, focused checks for its owned slice. After all edits are complete, the main agent runs the narrowest checks covering the integrated change, including named edge cases, and reports skipped checks. Never run checks while edits are still arriving.
- Do not parallelize work that shares an API/proto/config contract until the main agent has defined that contract. The contract owner updates its callers and tests; other workers implement against the agreed interface.
- A model role or model override selects a model only; it does not dispatch an agent. Agent selection remains an explicit scheduling decision.
