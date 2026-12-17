# Product

<!-- impeccable:product-schema 1 -->

## Platform

web

## Stack

Existing codebase, not greenfield: C++20 service backend + React 18 / TypeScript / Vite frontend in `web/` (Node 20+). The UI is built independently from the backend and deployed as `dist/` behind a web server that reverse-proxies `/v1` and `/health`.

## Users

Internal robot-data collection team, desktop browser first (in-product UI is Chinese; mixed CJK/Latin). Confirmed roles:

- **采集操作员 (collection operator)** — uploads MCAP / HDF5 / MP4 raw captures and JSONL-annotated chunk packages, tracks transfers, starts conversions.
- **标注员 (annotator)** — claims episodes, labels cameras / joints / grippers in the LeRobot v3 event workbench, saves drafts, submits for review.
- **审核员 (reviewer)** — runs rule-based and AI-assisted QC, reviews segment-level conclusions and evidence, requests rework, gates training admission.
- **管理员 (admin)** — bootstrap accounts, project creation and grants, per-project feature activation (annotation, QC), AI model endpoints, system status.
- **外部外包标注团队 (external contractor annotators)** — same annotation surface, reaching the platform from outside the company network through a partner/external network path.
- **算法/训练工程师 (ML/training engineers)** — read-only consumers: browse packages and versions, read QC conclusions and sampling reports, freeze training lists and export training deliverables.

## Product Purpose

Store, annotate, quality-check and deliver robot collection data as one traceable pipeline, so that annotation, QC and review connect end to end and people no longer hand off work by word of mouth.

Success means: a reviewer can trace any annotation or QC conclusion back to the exact data version that produced it, and training teams can consume data that has passed a recorded gate — without asking a colleague what state something is in.

## Positioning

What a neighboring "file share + scripts + spreadsheet" workflow could not truthfully copy: **immutable versions with lineage plus recorded execution lineage**, enforced by the storage engine (Raft + RocksDB state machine, three-replica ChunkStore, single-region three-node, RPO=0, linear-consistent metadata) and surfaced in the UI as version timelines, manifests, and a work queue. Every result an annotator or reviewer sees is attached to a specific package + version, never to a mutable folder.

## Operating Context

- Single-region three-node cluster; majority keeps serving, RPO=0, linear-consistent metadata, chunk triple replication, follower read fallback, failover.
- Web UI runs against the C++ service over the shared contract (`/v1`): same paths, status codes, auth headers, pagination and idempotency semantics as the Python SDK and Linux Conversion Worker.
- Auth: username/password account sessions — browsers use an HttpOnly session cookie; SDK/Worker use short-lived program sessions. Legacy project tokens only exist inside an `AUTH_LEGACY_TOKEN_MODE=shadow` switch window.
- Project-scoped permissions: `data.read`, `data.manage`, `data.convert`, `annotation.edit`, `quality.review`, `training.deliver`; admins bypass. The UI only decides whether to show an entry point — the server re-checks every request.
- AI assistance is off by default and must be activated per project; annotators confirm outbound sending before an AI task runs, reviewers launch AI QC independently.
- Deploy and rollback follow versioned Raft command boundaries (CV26 / CV39 / CV40 / CV41 / CV42 / CV43); the UI is upgraded together with the services.

## Capabilities and Constraints

Confirmed today:

- Package browsing and search (filter + cursor pagination), version timeline and manifest, browser-side upload/download (chunked, resumable, idempotent uploads; Range/ETag/conditional reads), conversion center, LeRobot v3 event annotation workbench, review queue and review workbench, sampling reports, training delivery, active learning, system status, users and project grants.
- Constraints that future UI work must preserve:
  - **AI results never replace rule-based QC or human review, and never change training admission.** The UI must not imply otherwise.
  - **Server is the authority.** Permission checks in the UI are entry-point hints only.
  - **Version-bound state.** Annotation, review and QC surfaces are meaningless without a package + version; the resource page remounts per `endpoint | user | project` key so stale local state never leaks across sessions.
  - **Breakpoint contract is fixed:** global layout uses only `640px` / `720px` / `900px`; the annotation workbench's `1180px` is the single component-level exception.
  - **Bundle budget:** entry chunk ≤300 KB uncompressed hard cap, ≤120 KB first-screen target; heavy pages (annotation, review queue, sampling, transfers, conversions, create, status) stay behind route-level `React.lazy`.
  - Terminology is Chinese for users, English for code; API field names and status codes are shared verbatim with SDK and Worker.
- Explicitly undecided / out of scope: public internet deployment and mobile-first layouts; coverage tooling for the web test suite (documented as deliberately not done this round).

## Brand Commitments

- **Visual language is a deliberate, non-reversible decision: macOS platform-native ("平台原生台"), Apple HIG.** Semi-transparent material for chrome only, opaque surfaces for content, three ranked real shadows, one accent — system blue `rgb(0, 88, 224)` measured from `macos_ui` v2.2.3 (`#007AFF` is explicitly not used). No serif, no gradients, no second accent, no decorative illustration. The reversal reasons are recorded in `storage_platform/DESIGN.md`; do not quietly revert them.
- In-product copy is Chinese; the product name shown to users is 采集数据存储平台 (repository name: zerobot-daq / storage_platform).
- Voice: precise and factual, engineering register. State boundaries out loud (what AI does not do, what a success exit code does and does not mean), never market-speak.
- Hard bans carried by the design system: no web fonts, no `rgba` in `--accent-selected`, no 12px-or-smaller body/label/button text, no fourth shadow tier, no `backdrop-filter` on content surfaces, no state conveyed by color alone.

## Evidence on Hand

- Complete design system with measured token provenance: `storage_platform/DESIGN.md` (tokens, contrast table recomputed with the WCAG relative-luminance formula, material budget, breakpoint contract), `web/src/styles/tokens.css`.
- Executable evidence rather than prose: 20+ contract tests under `web/test_*.mjs`, Playwright browser smokes (`web/smoke_*.mjs`), JSON layout baseline (16 states) and pixel baseline (32 light/dark × 4 width states), an accessibility audit with self-test, a reduced-motion computed-style test.
- Real product contracts: `docs/api.md` (HTTP contract), `docs/store-architecture.md`, `docs/store-design.md`, `docs/distributed-operations.md`, `docs/cli.md`.
- Real data samples where relevant (`storage_platform/data/episode_386.hdf5`).

Absences future work must not fabricate: no customer logos, testimonials, press, benchmark numbers, pricing, or deployment claims exist; do not invent them, and do not invent measured performance figures beyond what a test actually records.

## Product Principles

1. **Every conclusion is bound to a version.** If a screen cannot say which package version it is judging, it is not finished.
2. **The record outranks the recollection.** State lives in the system (versions, drafts, review outcomes, transfer records), not in chat or in someone's head; the UI's job is to make the current state legible without asking a colleague.
3. **The machine advises, the human decides.** AI assists; rule QC and human review gate. No affordance may blur that line.
4. **Native quiet over expressive loudness.** This is an instrument panel someone uses for hours: maclike precision, single accent, hierarchy from material and elevation rank — expression appears in exactness, never in decoration.
5. **Say the boundary.** Success states state what they do and do not mean (enqueued vs. applied, AI candidate vs. accepted label). Unstated limits are a defect.

## Accessibility & Inclusion

Baseline is WCAG AA, verified rather than asserted: all text ≥4.5:1 recomputed against the worst landing surface (the danger × sunken pair at 4.50:1 is the tightest, so danger chips are restricted to card surfaces); full keyboard operation with visible focus and focus traps in dialogs and drawers; `role="alert"` on login errors; the ≤900px sidebar drawer is a real dialog with inert background; a reduced-motion test asserts computed styles, not intent; state is never communicated by color alone.
