/**
 * @file webrecord.cpp
 * @brief Web 用户、会话与用户-项目授权的 JSON 编解码。
 *
 * 约束：
 *   - 记录以 JSON 存进 metastate；字段名是跨版本契约，只增不改、不改语义。
 *   - 解码走 parseJsonStrict，结构非法或类型不符返回 nullopt，不做部分恢复。
 *   - 缺字段按存量（legacy）语义取值；“无字段”与“字段为 0”必须判定等价。
 */

#include "engine/webrecord.h"

#include <stdexcept>
#include "common/permissions.h"

namespace sp {
namespace engine {
namespace {

// 取可选字符串字段。
//
// - 缺键、null、非字符串统一返回空串：存量记录里同名字段可能被写成 null。
std::string stringOrEmpty(const Json &jsObject, const char *szKey) {
    const auto iterField = jsObject.find(szKey);
    if (iterField == jsObject.end() || iterField->is_null()) {
        return std::string();
    }
    return iterField->is_string() ? iterField->get<std::string>() : std::string();
}

}  // namespace

// 序列化 Web 用户记录。
//
// - 字段一次写全，缺省值由解码侧补；写出的键名不可删改。
std::string encodeWebUser(const WebUserRecord &record) {
    return dumpJson({{"user_id", record.m_strUserId},
                     {"username", record.m_strUsername},
                     {"username_normalized", record.m_strUsernameNormalized},
                     {"password_hash", record.m_strPasswordHash},
                     {"display_name", record.m_strDisplayName},
                     {"disabled", record.m_bDisabled},
                     {"admin", record.m_bAdmin},
                     {"failed_attempts", record.m_nFailedAttempts},
                     {"locked_until_ms", record.i64LockedUntilMs},
                     {"created_at_ms", record.i64CreatedAtMs}});
}

// 反序列化 Web 用户记录。
//
// - JSON 非法返回 nullopt，调用方按“记录不存在”处理。
std::optional<WebUserRecord> decodeWebUser(const std::string &strJson) {
    Json js;
    try {
        js = parseJsonStrict(strJson, "WebUserRecord");
    } catch (const std::exception &) {
        return std::nullopt;
    }
    WebUserRecord record;
    record.m_strUserId = stringOrEmpty(js, "user_id");
    record.m_strUsername = stringOrEmpty(js, "username");
    record.m_strUsernameNormalized = stringOrEmpty(js, "username_normalized");
    record.m_strPasswordHash = stringOrEmpty(js, "password_hash");
    record.m_strDisplayName = stringOrEmpty(js, "display_name");
    record.m_bDisabled = js.value("disabled", false);
    // 存量记录没有 admin 字段，按 false 处理；缺字段不代表管理员权限。
    record.m_bAdmin = js.value("admin", false);
    record.m_nFailedAttempts = js.value("failed_attempts", 0);
    record.i64LockedUntilMs = js.value("locked_until_ms", int64_t{0});
    record.i64CreatedAtMs = js.value("created_at_ms", int64_t{0});
    return record;
}

// 序列化 Web 会话记录。
//
// - created_index 为 0 时不写出：0 表示启用 credential_order_v1 之前的存量会话。
// - 写回 0 会让“有索引但为 0”与“无索引”混进同一份快照，导出后无法区分。
std::string encodeWebSession(const WebSessionRecord &record) {
    Json js = {{"user_id", record.m_strUserId},
               {"project_id", record.m_strProjectId},
               {"session_kind", record.m_strKind},
               {"scope", record.m_strScope},
               {"csrf_digest", record.m_strCsrfDigest},
               {"created_at_ms", record.i64CreatedAtMs},
               {"last_seen_at_ms", record.i64LastSeenAtMs},
               {"absolute_expires_ms", record.i64AbsoluteExpiresMs},
               {"revoked", record.m_bRevoked}};
    // 缺字段即存量会话；写回 0 会与“无索引”混成同一形状。
    if (record.m_u64CreatedIndex != 0) {
        js["created_index"] = record.m_u64CreatedIndex;
    }
    return dumpJson(js);
}

// 反序列化 Web 会话记录。
//
// - 缺 session_kind 的存量会话按 browser 处理。
std::optional<WebSessionRecord> decodeWebSession(const std::string &strJson) {
    Json js;
    try {
        js = parseJsonStrict(strJson, "WebSessionRecord");
    } catch (const std::exception &) {
        return std::nullopt;
    }
    WebSessionRecord record;
    record.m_strUserId = stringOrEmpty(js, "user_id");
    record.m_strProjectId = stringOrEmpty(js, "project_id");
    record.m_strKind = js.value("session_kind", "browser");
    record.m_strScope = stringOrEmpty(js, "scope");
    record.m_strCsrfDigest = stringOrEmpty(js, "csrf_digest");
    record.i64CreatedAtMs = js.value("created_at_ms", int64_t{0});
    record.i64LastSeenAtMs = js.value("last_seen_at_ms", int64_t{0});
    record.i64AbsoluteExpiresMs = js.value("absolute_expires_ms", int64_t{0});
    record.m_bRevoked = js.value("revoked", false);
    // 缺字段即存量会话，索引记为 0；迁移规则只在对应特性启用后生效。
    record.m_u64CreatedIndex = js.value("created_index", uint64_t{0});
    return record;
}

// 序列化用户-项目授权记录。
//
// - permissions 原样存取，本层不解释其结构。
std::string encodeUserProject(const WebUserProjectRecord &record) {
    return dumpJson({{"user_id", record.m_strUserId},
                     {"project_id", record.m_strProjectId},
                     {"can_write", record.m_bCanWrite},
                     {"permissions", record.m_jsPermissions}});
}

// 反序列化用户-项目授权记录。
//
// - 缺 permissions 时给空对象，读取方按“无额外权限”处理。
std::optional<WebUserProjectRecord> decodeUserProject(const std::string &strJson) {
    Json js;
    try {
        js = parseJsonStrict(strJson, "WebUserProjectRecord");
    } catch (const std::exception &) {
        return std::nullopt;
    }
    WebUserProjectRecord record;
    record.m_strUserId = stringOrEmpty(js, "user_id");
    record.m_strProjectId = stringOrEmpty(js, "project_id");
    record.m_bCanWrite = js.value("can_write", false);
    record.m_jsPermissions = js.value("permissions", Json());
    return record;
}

}  // namespace engine
}  // namespace sp
