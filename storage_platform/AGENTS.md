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
