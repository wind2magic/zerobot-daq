"""Static HTTP operation registry for the unified ``sp`` CLI.

Each accepted HTTP method/path pair is declared exactly once.  The
registry is intentionally hand-maintained instead of parsed from the C++
router at runtime: the CLI contract stays readable and reviewable, and
``test_sp_cli_coverage`` guards it against drift.
"""

from __future__ import annotations

from dataclasses import dataclass


@dataclass(frozen=True)
class Operation:
    """One operator-addressable HTTP operation."""

    command: tuple[str, ...]
    method: str
    path: str
    help: str
    body: str = "none"
    response: str = "json"
    secret_output: bool = False
    action_choices: tuple[str, ...] = ()


QUALITY_ACTION_CHOICES: tuple[str, ...] = (
    "review",
    "recheck",
    "rework",
    "assign",
    "escalate",
    "retry",
    "restore",
    "evidence-save",
    "evidence-confirm",
)

TRAINING_ACTION_CHOICES: tuple[str, ...] = (
    "update",
    "freeze",
    "withdraw",
    "purge",
)

# Operator routes. Worker leases are deliberately separate below.
ROUTES: tuple[Operation, ...] = (

    # auth
    Operation(("auth", "login"), "POST", "/v1/auth/login", "Log in and obtain a user session.", body="json"),
    Operation(("auth", "session"), "GET", "/v1/auth/session", "Show the current session and refresh its CSRF token."),
    Operation(("auth", "project"), "POST", "/v1/auth/project", "Select the active project for the current session.", body="json"),
    Operation(("auth", "logout"), "POST", "/v1/auth/logout", "End the current user session.", body="json"),

    # admin
    Operation(("admin", "project-list"), "GET", "/v1/admin/projects", "List projects."),
    Operation(("admin", "project-create"), "POST", "/v1/admin/projects", "Create a project.", body="json"),
    Operation(("admin", "token-list"), "GET", "/v1/admin/tokens", "List issued project token digests."),
    Operation(("admin", "token-revoke-all"), "POST", "/v1/admin/tokens/revoke-all", "Revoke all project tokens.", body="json"),
    Operation(("admin", "token-issue"), "POST", "/v1/admin/tokens", "Record a caller-supplied project token by digest.", body="json"),
    Operation(("admin", "token-revoke"), "DELETE", "/v1/admin/tokens/{digest}", "Revoke one project token."),
    Operation(("admin", "user-list"), "GET", "/v1/admin/users", "List users."),
    Operation(("admin", "user-create"), "POST", "/v1/admin/users", "Create a user.", body="json"),
    Operation(("admin", "user-update"), "PATCH", "/v1/admin/users/{id}", "Update a user.", body="json"),
    Operation(("admin", "user-project-grant"), "PUT", "/v1/admin/users/{id}/projects/{pid}", "Grant a user access to a project.", body="json"),
    Operation(("admin", "user-project-revoke"), "DELETE", "/v1/admin/users/{id}/projects/{pid}", "Revoke a user's project access."),
    Operation(("admin", "user-sessions-revoke"), "POST", "/v1/admin/users/{id}/revoke-sessions", "Revoke all sessions for a user.", body="json"),
    Operation(("admin", "user-project-list"), "GET", "/v1/admin/users/{id}/projects", "List a user's projects."),
    Operation(("admin", "feature-list"), "GET", "/v1/admin/features", "List feature flags."),
    Operation(("admin", "feature-safe-blob-gc"), "POST", "/v1/admin/features/safe-blob-gc", "Enable safe blob garbage collection.", body="json"),
    Operation(("admin", "feature-chunkref-index"), "POST", "/v1/admin/features/chunkref-index", "Enable chunk reference indexing.", body="json"),
    Operation(("admin", "feature-conversion-cancel-resolution"), "POST", "/v1/admin/features/conversion-cancel-resolution", "Enable conversion cancel resolution.", body="json"),
    Operation(("admin", "feature-admin-result-v1"), "POST", "/v1/admin/features/admin-result-v1", "Enable admin result v1.", body="json"),
    Operation(("admin", "feature-resumable-upload-assembly"), "POST", "/v1/admin/features/resumable-upload-assembly", "Enable resumable upload assembly.", body="json"),
    Operation(("admin", "feature-credential-order-v1"), "POST", "/v1/admin/features/credential-order-v1", "Enable credential ordering v1.", body="json"),
    Operation(("admin", "feature-ai-get"), "GET", "/v1/admin/features/ai", "Show AI feature state."),
    Operation(("admin", "feature-ai-enable"), "POST", "/v1/admin/features/ai", "Enable the AI feature.", body="json"),
    Operation(("admin", "feature-quality-workflow"), "POST", "/v1/admin/features/quality-workflow", "Enable the quality workflow.", body="json"),
    Operation(("admin", "feature-lineage"), "POST", "/v1/admin/features/lineage", "Enable lineage.", body="json"),
    Operation(("admin", "ai-openai-config-get"), "GET", "/v1/admin/ai/openai-config", "Show the OpenAI endpoint configuration."),
    Operation(("admin", "ai-openai-config-set"), "PUT", "/v1/admin/ai/openai-config", "Update the OpenAI endpoint configuration.", body="json"),
    Operation(("admin", "ai-openai-models"), "POST", "/v1/admin/ai/openai-models", "List upstream AI models from a JSON streamed request.", body="json"),
    Operation(("admin", "ai-worker-list"), "GET", "/v1/admin/ai-workers", "List AI workers."),
    Operation(("admin", "ai-worker-create"), "POST", "/v1/admin/ai-workers", "Register an AI worker.", body="json"),
    Operation(("admin", "ai-worker-get"), "GET", "/v1/admin/ai-workers/{id}", "Show an AI worker."),
    Operation(("admin", "ai-worker-update"), "PUT", "/v1/admin/ai-workers/{id}", "Update an AI worker.", body="json"),
    Operation(("admin", "ai-worker-credential-issue"), "POST", "/v1/admin/ai-workers/{id}/credential", "Issue a one-time AI worker credential.", body="json", secret_output=True),
    Operation(("admin", "ai-worker-credential-revoke"), "POST", "/v1/admin/ai-workers/{id}/credential/revoke", "Revoke an AI worker credential.", body="json"),
    Operation(("admin", "project-ai-activation-get"), "GET", "/v1/admin/projects/{id}/ai-activation", "Show a project's AI activation."),
    Operation(("admin", "project-annotation-labels-get"), "GET", "/v1/admin/projects/{id}/annotation-labels", "List a project's annotation labels."),
    Operation(("admin", "project-ai-activation-set"), "PUT", "/v1/admin/projects/{id}/ai-activation", "Set a project's AI activation.", body="json"),
    Operation(("admin", "project-ai-activation-disable"), "POST", "/v1/admin/projects/{id}/ai-activation/disable", "Disable a project's AI activation.", body="json"),
    Operation(("admin", "project-ai-qc-activation-get"), "GET", "/v1/admin/projects/{id}/ai-qc-activation", "Show a project's AI QC activation."),
    Operation(("admin", "project-ai-qc-activation-set"), "PUT", "/v1/admin/projects/{id}/ai-qc-activation", "Set a project's AI QC activation.", body="json"),
    Operation(("admin", "project-ai-qc-activation-disable"), "POST", "/v1/admin/projects/{id}/ai-qc-activation/disable", "Disable a project's AI QC activation.", body="json"),
    Operation(("admin", "project-annotation-preview-rebind"), "POST", "/v1/admin/projects/{id}/annotation-preview-rebind", "Rebind a project's annotation preview.", body="json"),
    Operation(("admin", "quality-backfill"), "POST", "/v1/admin/quality/backfill", "Backfill quality state.", body="json"),
    Operation(("admin", "quality-config"), "POST", "/v1/admin/quality/config", "Update quality configuration.", body="json"),
    Operation(("admin", "quality-project-config-create"), "POST", "/v1/admin/quality/project-configs", "Create a project quality configuration.", body="json"),
    Operation(("admin", "quality-project-config-list"), "GET", "/v1/admin/quality/project-configs", "List project quality configurations."),
    Operation(("admin", "quality-project-config-get"), "GET", "/v1/admin/quality/project-configs/{config_id}", "Show a project quality configuration."),
    Operation(("admin", "quality-activation-set"), "POST", "/v1/admin/quality/activation", "Set project quality activation.", body="json"),
    Operation(("admin", "quality-activation-get"), "GET", "/v1/admin/quality/activation", "Show project quality activation."),
    Operation(("admin", "lineage-rebuild-create"), "POST", "/v1/admin/lineage/rebuilds", "Start a lineage rebuild.", body="json"),
    Operation(("admin", "lineage-rebuild-get"), "GET", "/v1/admin/lineage/rebuilds/{id}", "Show a lineage rebuild."),
    Operation(("admin", "project-qc-worker-readiness-get"), "GET", "/v1/admin/projects/{id}/qc-worker-readiness", "Show project QC worker readiness."),
    Operation(("admin", "project-qc-worker-readiness-set"), "PUT", "/v1/admin/projects/{id}/qc-worker-readiness", "Update project QC worker readiness.", body="json"),
    Operation(("admin", "lineage-report-blob-gate-enable"), "POST", "/v1/admin/lineage/report-blob-gate/enable", "Enable the lineage report blob gate.", body="json"),
    Operation(("admin", "lineage-report-blob-retire-gate-enable"), "POST", "/v1/admin/lineage/report-blob-retire-gate/enable", "Enable lineage report blob retirement.", body="json"),

    # active-learning
    Operation(("active-learning", "capability"), "GET", "/v1/active-learning/capability", "Show active-learning capability."),
    Operation(("active-learning", "feedback-inspect"), "GET", "/v1/active-learning/feedback/inspect", "Inspect active-learning feedback."),
    Operation(("active-learning", "feedback-create"), "POST", "/v1/active-learning/feedback", "Submit active-learning feedback.", body="json"),
    Operation(("active-learning", "feedback-list"), "GET", "/v1/active-learning/feedback", "List active-learning feedback."),
    Operation(("active-learning", "inventory-create"), "POST", "/v1/active-learning/inventories", "Create an active-learning inventory.", body="json"),
    Operation(("active-learning", "inventory-list"), "GET", "/v1/active-learning/inventories", "List active-learning inventories."),
    Operation(("active-learning", "recollection-preview"), "POST", "/v1/active-learning/recollection-preview", "Preview a recollection request from training feedback.", body="json"),
    Operation(("active-learning", "plan-create"), "POST", "/v1/active-learning/plans", "Create an active-learning plan.", body="json"),
    Operation(("active-learning", "plan-list"), "GET", "/v1/active-learning/plans", "List active-learning plans."),
    Operation(("active-learning", "plan-export"), "GET", "/v1/active-learning/plans/{plan_id}/export", "Export an active-learning plan."),
    Operation(("active-learning", "plan-get"), "GET", "/v1/active-learning/plans/{plan_id}", "Show an active-learning plan."),
    Operation(("active-learning", "plan-revision-create"), "POST", "/v1/active-learning/plans/{plan_id}/revisions", "Create an active-learning plan revision.", body="json"),
    Operation(("active-learning", "plan-confirm"), "POST", "/v1/active-learning/plans/{plan_id}/confirm", "Confirm an active-learning plan.", body="json"),
    Operation(("active-learning", "plan-cancel"), "POST", "/v1/active-learning/plans/{plan_id}/cancel", "Cancel an active-learning plan.", body="json"),
    Operation(("active-learning", "plan-record-create"), "POST", "/v1/active-learning/plans/{plan_id}/records", "Record active-learning plan results.", body="json"),

    # collection
    Operation(("collection", "capability"), "GET", "/v1/collection-tasks/capability", "Show collection-task capability."),
    Operation(("collection", "list"), "GET", "/v1/collection-tasks", "List collection tasks."),
    Operation(("collection", "get"), "GET", "/v1/collection-tasks/{id}", "Show a collection task."),
    Operation(("collection", "revision-list"), "GET", "/v1/collection-tasks/{id}/revisions", "List a collection task's revisions."),
    Operation(("collection", "closure-export"), "GET", "/v1/collection-tasks/{id}/closures/{closure_id}/export", "Export a collection closure."),
    Operation(("collection", "observation-export"), "GET", "/v1/collection-tasks/{id}/observation/export", "Export collection observation."),
    Operation(("collection", "plan-feedback-template"), "GET", "/v1/collection-tasks/{id}/closures/{closure_id}/plan-feedback/template", "Fetch the collection plan-feedback template."),
    Operation(("collection", "plan-feedback-get"), "GET", "/v1/collection-tasks/{id}/closures/{closure_id}/plan-feedback", "Show collection plan feedback."),
    Operation(("collection", "plan-feedback-create"), "POST", "/v1/collection-tasks/{id}/closures/{closure_id}/plan-feedback", "Submit collection plan feedback.", body="json"),
    Operation(("collection", "assignment-differences-get"), "GET", "/v1/collection-tasks/{id}/assignment-differences", "Show collection assignment differences."),
    Operation(("collection", "assignment-differences-create"), "POST", "/v1/collection-tasks/{id}/assignment-differences", "Record collection assignment differences.", body="json"),
    Operation(("collection", "attribution-correction-create"), "POST", "/v1/collection-tasks/{id}/attribution-corrections", "Record a collection attribution correction.", body="json"),
    Operation(("collection", "create"), "POST", "/v1/collection-tasks", "Create a collection task.", body="json"),
    Operation(("collection", "confirm"), "POST", "/v1/collection-tasks/{id}/confirm", "Confirm a collection task.", body="json"),
    Operation(("collection", "order-create"), "POST", "/v1/collection-tasks/{id}/orders", "Create a collection execution order.", body="json"),
    Operation(("collection", "order-revision-list"), "GET", "/v1/collection-tasks/{id}/orders/{order_id}/revisions", "List execution-order revisions."),
    Operation(("collection", "order-revision-create"), "POST", "/v1/collection-tasks/{id}/orders/{order_id}/revisions", "Create an execution-order revision.", body="json"),
    Operation(("collection", "order-cancel-request"), "POST", "/v1/collection-tasks/{id}/orders/{order_id}/cancel-request", "Request an execution-order cancellation.", body="json"),
    Operation(("collection", "order-cancel-confirm"), "POST", "/v1/collection-tasks/{id}/orders/{order_id}/cancel-confirm", "Confirm an execution-order cancellation.", body="json"),
    Operation(("collection", "episode-create"), "POST", "/v1/collection-tasks/{id}/episodes", "Add episodes to a collection task.", body="json"),
    Operation(("collection", "refresh"), "POST", "/v1/collection-tasks/{id}/refresh", "Refresh a collection task.", body="json"),
    Operation(("collection", "disposition-create"), "POST", "/v1/collection-tasks/{id}/dispositions", "Record a collection disposition.", body="json"),
    Operation(("collection", "close"), "POST", "/v1/collection-tasks/{id}/close", "Close a collection task.", body="json"),
    Operation(("collection", "reopen"), "POST", "/v1/collection-tasks/{id}/reopen", "Reopen a collection task.", body="json"),
    Operation(("collection", "pending-acceptance"), "POST", "/v1/collection-tasks/{id}/pending-acceptance", "Move a collection task to pending acceptance.", body="json"),
    Operation(("collection", "resume"), "POST", "/v1/collection-tasks/{id}/resume", "Resume a collection task.", body="json"),
    Operation(("collection", "cancel"), "POST", "/v1/collection-tasks/{id}/cancel", "Cancel a collection task.", body="json"),
    Operation(("collection", "revision-create"), "POST", "/v1/collection-tasks/{id}/revisions", "Create a collection task revision.", body="json"),
    Operation(("collection", "revision-activate"), "POST", "/v1/collection-tasks/{id}/revisions/{revision}/activate", "Activate a collection task revision.", body="json"),
    Operation(("collection", "revision-discard"), "POST", "/v1/collection-tasks/{id}/revisions/{revision}/discard", "Discard a collection task revision.", body="json"),
    Operation(("collection", "handover-list"), "GET", "/v1/collection-tasks/{id}/handovers", "List collection handovers."),
    Operation(("collection", "return-list"), "GET", "/v1/collection-tasks/{id}/returns", "List collection returns."),
    Operation(("collection", "handover-get"), "GET", "/v1/collection-tasks/{id}/handovers/{transfer_id}", "Show a collection handover."),
    Operation(("collection", "handover-create"), "POST", "/v1/collection-tasks/{id}/handovers", "Create a collection handover.", body="json"),
    Operation(("collection", "return-get"), "GET", "/v1/collection-tasks/{id}/returns/{transfer_id}", "Show a collection return."),
    Operation(("collection", "return-create"), "POST", "/v1/collection-tasks/{id}/returns", "Create a collection return.", body="json"),

    # lineage
    Operation(("lineage", "capability"), "GET", "/v1/lineage/capability", "Show lineage capability."),
    Operation(("lineage", "parsers"), "GET", "/v1/lineage/parsers", "List lineage parsers."),
    Operation(("lineage", "collection-trace"), "GET", "/v1/lineage/collection-trace", "Trace collection lineage."),
    Operation(("lineage", "import-create"), "POST", "/v1/lineage/imports", "Create a lineage import.", body="json"),
    Operation(("lineage", "import-list"), "GET", "/v1/lineage/imports", "List lineage imports."),
    Operation(("lineage", "import-get"), "GET", "/v1/lineage/imports/{id}", "Show a lineage import."),
    Operation(("lineage", "import-items"), "GET", "/v1/lineage/imports/{id}/items", "List items in a lineage import."),
    Operation(("lineage", "import-cancel"), "POST", "/v1/lineage/imports/{id}/cancel", "Cancel a lineage import.", body="json"),
    Operation(("lineage", "import-retry"), "POST", "/v1/lineage/imports/{id}/retry", "Retry a lineage import.", body="json"),
    Operation(("lineage", "trace"), "POST", "/v1/lineage/trace", "Run a lineage trace query.", body="json"),
    Operation(("lineage", "impact"), "POST", "/v1/lineage/impact", "Run a lineage impact query.", body="json"),
    Operation(("lineage", "query-export"), "GET", "/v1/lineage/queries/{id}/export", "Export a persisted lineage query report (JSON or CSV).", response="text"),
    Operation(("lineage", "query-get"), "GET", "/v1/lineage/queries/{id}", "Show a persisted lineage query report."),
    Operation(("lineage", "query-purge"), "POST", "/v1/lineage/queries/{id}/purge", "Purge a persisted lineage query report.", body="json"),
    Operation(("lineage", "evidence-get"), "GET", "/v1/lineage/evidence/{id}", "Show lineage evidence."),
    Operation(("lineage", "conflict-list"), "GET", "/v1/lineage/conflicts", "List lineage conflicts."),
    Operation(("lineage", "conflict-get"), "GET", "/v1/lineage/conflicts/{id}", "Show a lineage conflict."),
    Operation(("lineage", "conflict-resolve"), "POST", "/v1/lineage/conflicts/{id}/resolve", "Resolve a lineage conflict.", body="json"),
    Operation(("lineage", "backfill-create"), "POST", "/v1/lineage/backfills", "Create a lineage backfill.", body="json"),
    Operation(("lineage", "backfill-get"), "GET", "/v1/lineage/backfills/{id}", "Show a lineage backfill."),

    # ai
    Operation(("ai", "capability"), "GET", "/v1/ai/capability", "Show AI task execution capability."),
    Operation(("ai", "task-get"), "GET", "/v1/ai-tasks/{id}", "Show an AI task."),
    Operation(("ai", "task-result"), "GET", "/v1/ai-tasks/{id}/result", "Show an AI task result."),
    Operation(("ai", "task-create"), "POST", "/v1/ai-tasks", "Create an AI task.", body="json"),

    # quality
    Operation(("quality", "capability"), "GET", "/v1/quality/capability", "Show quality capability."),
    Operation(("quality", "episodes"), "GET", "/v1/quality/episodes", "List quality episodes."),
    Operation(("quality", "episode-get"), "GET", "/v1/quality/packages/{id}/episodes/{episode}", "Show a quality episode."),
    Operation(("quality", "episode-history"), "GET", "/v1/quality/packages/{id}/episodes/{episode}/history", "Show quality episode history."),
    Operation(("quality", "episode-issues"), "GET", "/v1/quality/packages/{id}/episodes/{episode}/issues", "List quality episode issues."),
    Operation(("quality", "episode-action"), "POST", "/v1/quality/packages/{id}/episodes/{episode}/actions/{action}", "Apply a quality workflow action; choose --action from the choices.", body="json", action_choices=QUALITY_ACTION_CHOICES),

    # training
    Operation(("training", "episodes"), "GET", "/v1/training/episodes", "List training-eligible episodes."),
    Operation(("training", "snapshot-list"), "GET", "/v1/training/snapshots", "List training snapshots."),
    Operation(("training", "snapshot-create"), "POST", "/v1/training/snapshots", "Create a training snapshot.", body="json"),
    Operation(("training", "snapshot-export"), "GET", "/v1/training/snapshots/{id}/export", "Export a training snapshot."),
    Operation(("training", "snapshot-get"), "GET", "/v1/training/snapshots/{id}", "Show a training snapshot."),
    Operation(("training", "snapshot-action"), "POST", "/v1/training/snapshots/{id}/{action}", "Apply a training snapshot action; choose --action from the choices.", body="json", action_choices=TRAINING_ACTION_CHOICES),

    # upload
    Operation(("upload", "create"), "POST", "/v1/uploads", "Create a resumable upload.", body="json"),
    Operation(("upload", "options"), "GET", "/v1/uploads/options", "Show upload options."),
    Operation(("upload", "list"), "GET", "/v1/uploads", "List uploads."),
    Operation(("upload", "cancel"), "DELETE", "/v1/uploads/{id}", "Cancel an upload."),
    Operation(("upload", "get"), "GET", "/v1/uploads/{id}", "Show an upload."),
    Operation(("upload", "part-put"), "PUT", "/v1/uploads/{id}/parts/{number}", "Upload one binary part.", body="binary"),
    Operation(("upload", "complete"), "POST", "/v1/uploads/{id}/complete", "Complete an upload.", body="json"),

    # blob
    Operation(("blob", "head"), "HEAD", "/v1/blobs/{id}", "Read blob headers.", response="headers"),
    Operation(("blob", "get"), "GET", "/v1/blobs/{id}", "Download blob bytes.", response="binary"),

    # package
    Operation(("package", "create"), "POST", "/v1/packages", "Create a package.", body="json"),
    Operation(("package", "version-create"), "POST", "/v1/packages/{id}/versions", "Create a package version.", body="json"),
    Operation(("package", "manifest-set"), "PUT", "/v1/packages/{id}/versions/{version}/manifest", "Set a version manifest.", body="json"),
    Operation(("package", "publish"), "POST", "/v1/packages/{id}/versions/{version}/publish", "Publish a package version.", body="json"),
    Operation(("package", "list"), "GET", "/v1/packages", "List packages."),
    Operation(("package", "version-list"), "GET", "/v1/packages/{id}/versions", "List package versions."),
    Operation(("package", "version-get"), "GET", "/v1/packages/{id}/versions/{version}", "Show a package version."),
    Operation(("package", "version-delete"), "DELETE", "/v1/packages/{id}/versions/{version}", "Delete a package version."),

    # feedback
    Operation(("feedback", "reserve"), "POST", "/v1/feedback/episodes/reserve", "Reserve online feedback for a full raw episode.", body="json"),

    # conversion
    Operation(("conversion", "create"), "POST", "/v1/conversions", "Create a conversion task.", body="json"),
    Operation(("conversion", "list"), "GET", "/v1/conversions", "List conversion tasks."),
    Operation(("conversion", "get"), "GET", "/v1/conversions/{id}", "Show a conversion task."),
    Operation(("conversion", "cancel"), "POST", "/v1/conversions/{id}/cancel", "Cancel a conversion task.", body="json"),

    # annotation
    Operation(("annotation", "get"), "GET", "/v1/packages/{id}/versions/{version}/annotation", "Show version annotation."),
    Operation(("annotation", "preview-get"), "GET", "/v1/packages/{id}/versions/{version}/annotation/preview", "Show version annotation preview."),
    Operation(("annotation", "episode-preview-get"), "GET", "/v1/packages/{id}/versions/{version}/annotation/episodes/{episode}/preview", "Show an annotation episode preview."),
    Operation(("annotation", "labels-get"), "GET", "/v1/annotation-labels", "List annotation labels."),
    Operation(("annotation", "labels-set"), "PUT", "/v1/annotation-labels", "Replace annotation labels.", body="json"),
    Operation(("annotation", "prepare"), "POST", "/v1/packages/{id}/versions/{version}/annotation/prepare", "Prepare a version annotation workspace.", body="json"),
    Operation(("annotation", "episode-get"), "GET", "/v1/packages/{id}/versions/{version}/annotation/episodes/{episode}", "Show an annotation episode."),
    Operation(("annotation", "claim"), "POST", "/v1/packages/{id}/annotation/episodes/{episode}/claim", "Claim an annotation episode lease and receive its one-time token.", body="json", secret_output=True),
    Operation(("annotation", "claim-renew"), "POST", "/v1/packages/{id}/annotation/episodes/{episode}/claim/renew", "Renew an annotation episode lease.", body="json"),
    Operation(("annotation", "claim-release"), "DELETE", "/v1/packages/{id}/annotation/episodes/{episode}/claim", "Release an annotation episode lease.", body="json"),
    Operation(("annotation", "draft-save"), "PUT", "/v1/packages/{id}/annotation/episodes/{episode}/draft", "Save an annotation draft.", body="json"),
    Operation(("annotation", "ai-import"), "POST", "/v1/packages/{id}/annotation/episodes/{episode}/ai-import", "Import AI annotations into a draft.", body="json"),
    Operation(("annotation", "submit"), "POST", "/v1/packages/{id}/annotation/episodes/{episode}/submit", "Submit an annotation episode.", body="json"),
    Operation(("annotation", "review-submit"), "POST", "/v1/packages/{id}/annotation/episodes/{episode}/reviews", "Submit an annotation review.", body="json"),
    Operation(("annotation", "review-list"), "GET", "/v1/packages/{id}/annotation/episodes/{episode}/reviews", "List annotation reviews."),
    Operation(("annotation", "episode-list"), "GET", "/v1/packages/{id}/annotation/episodes", "List annotation episodes."),
    Operation(("annotation", "camera-head"), "HEAD", "/v1/annotation-previews/{preview}/versions/{version}/episodes/{episode}/cameras/{camera}", "Read annotation preview camera headers.", response="headers"),
    Operation(("annotation", "camera-get"), "GET", "/v1/annotation-previews/{preview}/versions/{version}/episodes/{episode}/cameras/{camera}", "Download annotation preview camera bytes.", response="binary"),

    # status
    Operation(("status", "live"), "GET", "/health/live", "Show process liveness."),
    Operation(("status", "ready"), "GET", "/health/ready", "Show readiness details."),
    Operation(("status", "metrics"), "GET", "/metrics", "Read Prometheus metrics.", response="text"),
    Operation(("status", "summary"), "GET", "/v1/summary", "Show a storage summary."),
)

# Work picked up by long-running processes rather than an operator.
WORKER_ROUTES: dict[tuple[str, str], str] = {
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
