/**
 * @file error.cpp
 * @brief 接口错误的构造工厂：为每个错误固定 HTTP 状态与稳定 code。
 *
 * 约束：
 *   - 状态与 code 的对应关系见 docs/api.md「状态码、code 与触发条件」；
 *     客户端按 code 分流重试，message 只用于定位。
 *   - 同一状态码下保持多个独立 code（409 区分分片、版本、幂等键、状态机与标注修订），
 *     新增错误不复用泛化名，否则调用方无法区分处置方式。
 *   - 容量不足使用 errcode::kInsufficientStorage：复制侧按该字符串判定容量拒绝。
 */

#include "common/error.h"

namespace sp::err {

Error invalidRequest(const std::string &strMessage) { return Error(400, "invalid_request", strMessage); }
Error invalidPath(const std::string &strMessage) { return Error(400, "invalid_path", strMessage); }
Error unauthorized(const std::string &strMessage) { return Error(401, "unauthorized", strMessage); }
Error forbidden(const std::string &strMessage) { return Error(403, "forbidden", strMessage); }
Error notFound(const std::string &strMessage) { return Error(404, "not_found", strMessage); }
Error partConflict(const std::string &strMessage) { return Error(409, "part_conflict", strMessage); }
Error versionConflict(const std::string &strMessage) { return Error(409, "version_conflict", strMessage); }
Error idempotencyConflict(const std::string &strMessage) { return Error(409, "idempotency_conflict", strMessage); }
Error invalidState(const std::string &strMessage) { return Error(409, "invalid_state", strMessage); }
Error uploadExpired(const std::string &strMessage) { return Error(410, "upload_expired", strMessage); }
Error versionDeleted(const std::string &strMessage) { return Error(410, "version_deleted", strMessage); }
Error blobDeleted(const std::string &strMessage) { return Error(410, "blob_deleted", strMessage); }
Error requestTooLarge(const std::string &strMessage) { return Error(413, "request_too_large", strMessage); }
Error rangeNotSatisfiable(const std::string &strMessage) { return Error(416, "range_not_satisfiable", strMessage); }
Error checksumMismatch(const std::string &strMessage) { return Error(422, "checksum_mismatch", strMessage); }
Error invalidManifest(const std::string &strMessage) { return Error(422, "invalid_manifest", strMessage); }
Error concurrencyLimit(const std::string &strMessage) { return Error(429, "concurrency_limit", strMessage); }
Error databaseUnavailable(const std::string &strMessage) { return Error(503, "database_unavailable", strMessage); }
Error blobUnavailable(const std::string &strMessage) { return Error(503, "blob_unavailable", strMessage); }
Error queueFull(const std::string &strMessage) { return Error(503, "queue_full", strMessage); }
// 507 用 errcode 常量：engine 侧按 code 字符串识别容量不足，两处字面量必须一致。
Error insufficientStorage(const std::string &strMessage) { return Error(507, errcode::kInsufficientStorage, strMessage); }
Error internal(const std::string &strMessage) { return Error(500, "internal_error", strMessage); }

// ---- Web 用户会话与账号登录（docs/ui-username-password-auth-design.md §8.1）----
Error invalidCredentials(const std::string &strMessage) { return Error(401, "invalid_credentials", strMessage); }
Error sessionExpired(const std::string &strMessage) { return Error(401, "session_expired", strMessage); }
Error authAmbiguous(const std::string &strMessage) { return Error(401, "auth_ambiguous", strMessage); }
Error legacyTokenDisabled(const std::string &strMessage) { return Error(401, "legacy_token_disabled", strMessage); }
Error projectRequired(const std::string &strMessage) { return Error(403, "project_required", strMessage); }
Error csrfFailed(const std::string &strMessage) { return Error(403, "csrf_failed", strMessage); }
Error usernameExists(const std::string &strMessage) { return Error(409, "username_exists", strMessage); }
Error rateLimited(const std::string &strMessage) { return Error(429, "rate_limited", strMessage); }
Error serviceUnavailable(const std::string &strMessage) { return Error(503, "service_unavailable", strMessage); }

// ---- 时间标注（docs/lerobot-annotation-design.md §5）----
Error invalidAnnotation(const std::string &strMessage) { return Error(422, "invalid_annotation", strMessage); }
Error labelConflict(const std::string &strMessage) { return Error(409, "label_conflict", strMessage); }
Error leaseConflict(const std::string &strMessage) { return Error(409, "lease_conflict", strMessage); }
Error draftConflict(const std::string &strMessage) { return Error(409, "draft_conflict", strMessage); }
Error episodeConflict(const std::string &strMessage) { return Error(409, "episode_conflict", strMessage); }

}  // namespace sp::err