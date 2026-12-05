/**
 * @file engine_admin.cpp
 * @brief 账号、会话与凭据；Web 登录鉴权；管理命令 apply 与回收、审计。
 *
 * 约束：
 *   - 所有鉴权入口使用同一套会话判定：撤销标记、墙钟水位与 Raft 顺序水位。
 *   - 管理命令以 admin_op_id 幂等，落首结果与操作审计；同 ID 内容不同即冲突。
 *   - 审计记录不可变，随快照保存；凭据明文与令牌不落审计。
 */

#include "engine/distributed_engine.h"

#include <algorithm>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "common/annotation.h"
#include "common/crypto.h"
#include "common/error.h"
#include "common/jsonutil.h"
#include "common/log.h"
#include "common/metrics.h"
#include "common/textutil.h"
#include "common/timeutil.h"
#include "engine/command.h"
#include "engine/engine_internal.h"
#include "engine/keycodec.h"
#include "engine/metastate.h"
#include "engine/webrecord.h"
#include "common/permissions.h"

// 账号/会话、共享管理命令层与在线管理入口。

#include "engine/distributed_engine.h"

#include <algorithm>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "common/annotation.h"
#include "common/crypto.h"
#include "common/error.h"
#include "common/jsonutil.h"
#include "common/log.h"
#include "common/metrics.h"
#include "common/textutil.h"
#include "common/timeutil.h"
#include "engine/command.h"
#include "engine/engine_internal.h"
#include "engine/keycodec.h"
#include "engine/metastate.h"
#include "engine/webrecord.h"
#include "common/permissions.h"

namespace sp {
namespace engine {
namespace {
constexpr int64_t kWebSessionTouchIntervalMs = 60 * 1000;
constexpr int64_t kLoginAttemptWindowMs = 60 * 1000;
}  // namespace

// 账号与会话（docs/ui-username-password-auth-design.md §5.2）
//
// - 记录存 meta CF，值 JSON；键布局见 keycodec.h，值编码见 engine/webrecord.h
// （与离线引导工具共用）。；apply 必须确定性：时间戳由命令携带（Leader 取值），apply
// 内不读时钟/随机数。
// - 密码明文不进入任何命令，只复制 Argon2id 哈希。

std::optional<WebUserRecord> DistributedEngine::loadUserById(const std::string &strUserId) {
    const auto optRaw = m_meta->getGeneric(MetaState::cfMeta(), keyUser(strUserId));
    if (!optRaw.has_value()) {
        return std::nullopt;
    }
    return decodeWebUser(*optRaw);
}

std::optional<WebUserRecord> DistributedEngine::loadUserByName(
    const std::string &strUsernameNormalized) {
    const auto optRaw = m_meta->getGeneric(MetaState::cfMeta(), keyUserName(strUsernameNormalized));
    if (!optRaw.has_value()) {
        return std::nullopt;
    }
    const auto optUser = decodeWebUser(*optRaw);
    if (!optUser.has_value()) {
        return std::nullopt;
    }
    // - 按名查到的记录是完整副本；仍以 user/<id> 为权威（避免两键不一致）。
    const auto optById = loadUserById(optUser->m_strUserId);
    return optById.has_value() ? optById : optUser;
}

Json DistributedEngine::webSessionJson(const WebSessionRecord &record,
                                       const WebUserRecord &user) {
    Json jsProjects = Json::array();
    Json jsGrants = Json::array();
    if (user.m_bAdmin) {
        for (const std::string &strRaw : m_meta->listProjects()) {
            const Json jsProject = parseJsonStrict(strRaw, "project");
            jsGrants.push_back({{"project_id", jsProject.value("project_id", "")},
                                {"permissions", allProjectPermissions()}, {"can_write", true}});
        }
    } else {
        for (const std::string &strRaw :
             m_meta->scanGeneric(MetaState::cfMeta(), keyUserProjectPrefix(user.m_strUserId))) {
            const auto optGrant = decodeUserProject(strRaw);
            if (optGrant.has_value()) {
                jsGrants.push_back({{"project_id", optGrant->m_strProjectId},
                    {"permissions", projectPermissions(optGrant->m_jsPermissions, optGrant->m_bCanWrite)}});
            }
        }
    }
    Json jsCurrentPermissions = Json::array();
    bool bProjectFound = record.m_strProjectId.empty();
    for (const Json &jsGrant : jsGrants) {
        const std::string strProjectId = jsGrant.value("project_id", "");
        const auto optProject = m_meta->getProjectRecord(strProjectId);
        if (!optProject.has_value()) continue;
        const Json jsProject = parseJsonStrict(*optProject, "project");
        const Json jsPermissions = jsGrant["permissions"];
        if (jsPermissions.empty()) continue;
        if (strProjectId == record.m_strProjectId) {
            jsCurrentPermissions = jsPermissions;
            bProjectFound = true;
        }
        jsProjects.push_back({{"project_id", strProjectId},
            {"name", jsProject.value("project_name", "")},
            {"can_write", jsPermissions.size() > 1}, {"permissions", jsPermissions}});
    }
    return {{"user_id", user.m_strUserId}, {"username", user.m_strUsername},
            {"display_name", user.m_strDisplayName}, {"admin", user.m_bAdmin},
            {"project_id", bProjectFound ? record.m_strProjectId : std::string()},
            {"can_write", user.m_bAdmin || jsCurrentPermissions.size() > 1},
            {"permissions", user.m_bAdmin ? allProjectPermissions() : jsCurrentPermissions},
            {"session_kind", record.m_strKind}, {"scope", record.m_strScope},
            {"csrf_digest", record.m_strCsrfDigest},
            {"expires_at", formatRfc3339(TimePoint(std::chrono::milliseconds(
                 record.i64AbsoluteExpiresMs > 0
                     ? record.i64AbsoluteExpiresMs
                     : webSessionAbsoluteDeadlineMs(record))))},
            {"projects", jsProjects}};
}

std::string DistributedEngine::applyCreateWebUser(const Json &jsCmd) {
    const std::string strUserId = stringOrEmpty(jsCmd, "user_id");
    const std::string strNormalized = stringOrEmpty(jsCmd, "username_normalized");
    // - 唯一性以 user/name/<normalized> 为准；已存在则冲突。
    if (m_meta->getGeneric(MetaState::cfMeta(), keyUserName(strNormalized)).has_value()) {
        return applyResult(false, "username_exists", "用户名已存在", Json::object());
    }
    WebUserRecord record;
    record.m_strUserId = strUserId;
    record.m_strUsername = stringOrEmpty(jsCmd, "username");
    record.m_strUsernameNormalized = strNormalized;
    record.m_strPasswordHash = stringOrEmpty(jsCmd, "password_hash");
    record.m_strDisplayName = stringOrEmpty(jsCmd, "display_name");
    // - 管理员角色（§5.9.3）：存量命令无该字段按 false。
    record.m_bAdmin = jsCmd.value("admin", false);
    // - 时间戳随命令携带（apply 不读本机时钟，保证各节点记录一致）。
    record.i64CreatedAtMs = jsCmd.value("created_at_ms", int64_t{0});
    const std::string strJson = encodeWebUser(record);
    if (!m_meta->applyBatch({MetaState::rawPut(MetaState::cfMeta(), keyUser(strUserId), strJson),
                             MetaState::rawPut(MetaState::cfMeta(), keyUserName(strNormalized),
                                               strJson)})) {
        return applyStorageFailureResult("用户落盘失败");
    }
    return applyResult(true, "ok", "", {{"user_id", strUserId}});
}

std::string DistributedEngine::applySetWebUserProject(const Json &jsCmd) {
    WebUserProjectRecord record;
    record.m_strUserId = stringOrEmpty(jsCmd, "user_id");
    record.m_strProjectId = stringOrEmpty(jsCmd, "project_id");
    record.m_bCanWrite = jsCmd.value("can_write", false);
    if (!m_meta->applyBatch({MetaState::rawPut(
            MetaState::cfMeta(), keyUserProject(record.m_strUserId, record.m_strProjectId),
            encodeUserProject(record))})) {
        return applyStorageFailureResult("授权落盘失败");
    }
    return applyResult(true, "ok", "", Json::object());
}

std::string DistributedEngine::applyCreateWebSession(const Json &jsCmd, uint64_t u64Index) {
    WebSessionRecord record;
    record.m_strUserId = stringOrEmpty(jsCmd, "user_id");
    record.m_strProjectId = stringOrEmpty(jsCmd, "project_id");
    record.m_strKind = jsCmd.value("session_kind", "browser");
    record.m_strScope = stringOrEmpty(jsCmd, "scope");
    record.m_strCsrfDigest = stringOrEmpty(jsCmd, "csrf_digest");
    record.i64AbsoluteExpiresMs = jsCmd.value("absolute_expires_ms", int64_t{0});
    // - 时间戳随命令携带（apply 不读本机时钟，保证各节点记录一致）。
    record.i64CreatedAtMs = jsCmd.value("created_at_ms", int64_t{0});
    record.i64LastSeenAtMs = record.i64CreatedAtMs;
    // §7.1：创建顺序索引由 apply 补（= 本命令的日志索引），命令不携带
    //
    // - 签发方无法预知顺序，"只让 Leader 填时间"也修不了迟到请求与时钟倒退。
    // 标记未启用时不写该字段，存量/历史日志的重放因此逐字节保持旧形状（缺字段 = legacy 索引0）。
    if (credentialOrderEnabled()) {
        record.m_u64CreatedIndex = u64Index;
    }
    if (!m_meta->applyBatch({MetaState::rawPut(
            MetaState::cfMeta(), keyWebSession(stringOrEmpty(jsCmd, "digest")),
            encodeWebSession(record))})) {
        return applyStorageFailureResult("会话落盘失败");
    }
    return applyResult(true, "ok", "", Json::object());
}

std::string DistributedEngine::applyTouchWebSession(const Json &jsCmd) {
    const std::string strDigest = stringOrEmpty(jsCmd, "digest");
    const auto optRaw = m_meta->getGeneric(MetaState::cfMeta(), keyWebSession(strDigest));
    if (!optRaw.has_value()) {
        return applyResult(false, "unauthorized", "会话不存在", Json::object());
    }
    const auto optRecord = decodeWebSession(*optRaw);
    if (!optRecord.has_value()) {
        return applyResult(false, "unauthorized", "会话记录损坏", Json::object());
    }
    WebSessionRecord record = *optRecord;
    const int64_t i64Now = jsCmd.value("now_ms", int64_t{0});
    // - 续期历史语义保持不变（混合版本与历史日志重放必须逐字节得到同一状态）：apply
    //   只按命令携带的 now_ms 推进 last_seen，不读本机时钟/配置。
    // - 并发 touch 不会按 apply 时刻续命：touch 从不修改 absolute_expires_ms，且
    //   last_seen 只被推进到该命令自己的 now_ms，而不是 apply 时刻。
    // - HTTP 边界拒绝的会话不会再签发新 touch；唯一可能在途的 touch 是更早一次**在闲置
    //   窗口内已被接受**的请求留下的。它晚到 apply 时也只会把 last_seen 记为那次请求的
    //   时刻——只是把真实发生过的窗口内活动补记进来，不会凭空产生新的活动，也不会延长
    //   绝对期限。绝对过期后任何 touch 都无法让它重新可用。
    // - 闲置/绝对期限的权威判定在请求边界（webSession），见该函数的实现。
    // - 至少间隔 60 秒才写，避免每个请求写放大（§3.4）。
    if (i64Now - record.i64LastSeenAtMs >= kWebSessionTouchIntervalMs) {
        record.i64LastSeenAtMs = i64Now;
        if (!m_meta->applyBatch({MetaState::rawPut(MetaState::cfMeta(),
                                                   keyWebSession(strDigest),
                                                   encodeWebSession(record))})) {
            return applyStorageFailureResult("会话刷新失败");
        }
    }
    return applyResult(true, "ok", "", Json::object());
}

std::string DistributedEngine::applySelectWebProject(const Json &jsCmd) {
    const std::string strDigest = stringOrEmpty(jsCmd, "digest");
    const std::string strProjectId = stringOrEmpty(jsCmd, "project_id");
    const auto optRaw = m_meta->getGeneric(MetaState::cfMeta(), keyWebSession(strDigest));
    if (!optRaw.has_value()) {
        return applyResult(false, "unauthorized", "会话不存在", Json::object());
    }
    const auto optRecord = decodeWebSession(*optRaw);
    if (!optRecord.has_value()) {
        return applyResult(false, "unauthorized", "会话记录损坏", Json::object());
    }
    // - 旧 `select_web_project`（cv=1）保持历史语义：不按当前状态拒绝，历史日志与
    //   混合版本重放逐字节一致。新增的确定性存在性复核由 cv39 的
    //   `select_web_project_v2`（applySelectWebProjectV2）承担；旧节点会因版本门控
    //   fail-stop，不会把新命令当旧命令静默接受。
    WebSessionRecord record = *optRecord;
    record.m_strProjectId = strProjectId;
    if (!m_meta->applyBatch({MetaState::rawPut(MetaState::cfMeta(), keyWebSession(strDigest),
                                               encodeWebSession(record))})) {
        return applyStorageFailureResult("切换项目落盘失败");
    }
    return applyResult(true, "ok", "", Json::object());
}

std::string DistributedEngine::applySelectWebProjectV2(const Json &jsCmd) {
    const std::string strDigest = stringOrEmpty(jsCmd, "digest");
    const std::string strProjectId = stringOrEmpty(jsCmd, "project_id");
    // - 所有读取都必须区分「确定性不存在」与「本节点读不到」：
    //   MetaState 的点查在 I/O 失败时抛出而不是返回 nullopt，因此整个读取段包在 try 里。
    //   读失败返回 storage_failure（applyCommandChecked 据此不推进 lastApplied），
    //   只有确定不存在才返回 not_found / unauthorized。
    // - 项目存在性走 getProjectRecord：优先规范键 project/<seg>，并保留运行中安装旧快照
    //   后可能只有的历史 package/<id>/meta 回退；两者都在同一 try 内，I/O 失败不会被
    //   误判成「项目不存在」。
    // - 会话同样走 checked 读取；额外复核撤销态（只读复制状态，不读本机配置/时钟）。
    try {
        const auto optRaw =
            m_meta->getGeneric(MetaState::cfMeta(), keyWebSession(strDigest));
        if (!optRaw.has_value()) {
            return applyResult(false, "unauthorized", "会话不存在", Json::object());
        }
        const auto optRecord = decodeWebSession(*optRaw);
        if (!optRecord.has_value()) {
            return applyResult(false, "unauthorized", "会话记录损坏", Json::object());
        }
        if (sessionCredentialRevoked(*optRecord)) {
            return applyResult(false, "unauthorized", "会话已被撤销", Json::object());
        }
        if (!m_meta->getProjectRecord(strProjectId).has_value()) {
            return applyResult(false, "not_found", "对象不存在", Json::object());
        }
        WebSessionRecord record = *optRecord;
        record.m_strProjectId = strProjectId;
        if (!m_meta->applyBatch({MetaState::rawPut(
                MetaState::cfMeta(), keyWebSession(strDigest), encodeWebSession(record))})) {
            return applyStorageFailureResult("切换项目落盘失败");
        }
        return applyResult(true, "ok", "", Json::object());
    } catch (const std::exception &) {
        return applyStorageFailureResult("切换项目读取失败");
    }
}

std::string DistributedEngine::applyRenewWebCsrf(const Json &jsCmd) {
    const std::string strDigest = stringOrEmpty(jsCmd, "digest");
    const auto optRaw = m_meta->getGeneric(MetaState::cfMeta(), keyWebSession(strDigest));
    if (!optRaw.has_value()) {
        return applyResult(false, "unauthorized", "会话不存在", Json::object());
    }
    const auto optRecord = decodeWebSession(*optRaw);
    if (!optRecord.has_value()) {
        return applyResult(false, "unauthorized", "会话记录损坏", Json::object());
    }
    WebSessionRecord record = *optRecord;
    record.m_strCsrfDigest = stringOrEmpty(jsCmd, "csrf_digest");
    if (!m_meta->applyBatch({MetaState::rawPut(MetaState::cfMeta(), keyWebSession(strDigest),
                                               encodeWebSession(record))})) {
        return applyStorageFailureResult("CSRF 更新失败");
    }
    return applyResult(true, "ok", "", Json::object());
}

std::string DistributedEngine::applyRevokeWebSession(const Json &jsCmd) {
    const std::string strDigest = stringOrEmpty(jsCmd, "digest");
    const auto optRaw = m_meta->getGeneric(MetaState::cfMeta(), keyWebSession(strDigest));
    // - 幂等：不存在或已撤销都视为成功（登出幂等，§4.4）。
    if (!optRaw.has_value()) {
        return applyResult(true, "ok", "", Json::object());
    }
    const auto optRecord = decodeWebSession(*optRaw);
    if (!optRecord.has_value()) {
        return applyResult(true, "ok", "", Json::object());
    }
    WebSessionRecord record = *optRecord;
    record.m_bRevoked = true;
    if (!m_meta->applyBatch({MetaState::rawPut(MetaState::cfMeta(), keyWebSession(strDigest),
                                               encodeWebSession(record))})) {
        return applyStorageFailureResult("登出落盘失败");
    }
    return applyResult(true, "ok", "", Json::object());
}

std::string DistributedEngine::applyRecordLoginAttempt(const Json &jsCmd) {
    const std::string strDimension = stringOrEmpty(jsCmd, "dimension");
    const std::string strSubject = stringOrEmpty(jsCmd, "subject");
    const std::string strKey = keyLoginAttempt(strDimension, strSubject);
    const int64_t i64Now = jsCmd.value("now_ms", int64_t{0});
    const int nLimit = jsCmd.value("max_count", 0);
    LoginAttemptRecord record;
    record.m_strDimension = strDimension;
    record.m_strSubject = strSubject;
    record.i64WindowStartMs = i64Now;
    record.m_nCount = 1;
    if (const auto optRaw = m_meta->getGeneric(MetaState::cfMeta(), strKey); optRaw.has_value()) {
        try {
            Json js = parseJsonStrict(*optRaw, "LoginAttemptRecord");
            const int64_t i64WindowStart = js.value("window_start_ms", int64_t{0});
            const int nCount = js.value("count", 0);
            // - 窗口 60 秒；过期则重置。
            if (i64Now - i64WindowStart < kLoginAttemptWindowMs) {
                record.i64WindowStartMs = i64WindowStart;
                record.m_nCount = nCount + 1;
            }
        } catch (const std::exception &) {
        }
    }
    // - §8.3 原子限流：自增与判定都在 apply 内完成。超限时不落盘，直接返回
    // rate_limited；窗口计数保持在上限值，直到窗口过期或成功登录清理。
    if (nLimit > 0 && record.m_nCount > nLimit) {
        return applyResult(false, "rate_limited", "登录尝试过于频繁，请稍后再试", Json::object());
    }
    const std::string strJson = dumpJson({{"dimension", record.m_strDimension},
                                          {"subject", record.m_strSubject},
                                          {"window_start_ms", record.i64WindowStartMs},
                                          {"count", record.m_nCount}});
    if (!m_meta->applyBatch({MetaState::rawPut(MetaState::cfMeta(), strKey, strJson)})) {
        return applyStorageFailureResult("限流落盘失败");
    }
    return applyResult(true, "ok", "", Json::object());
}

std::string DistributedEngine::applyClearLoginAttempt(const Json &jsCmd) {
    const std::string strKey = keyLoginAttempt(stringOrEmpty(jsCmd, "dimension"),
                                                stringOrEmpty(jsCmd, "subject"));
    if (!m_meta->applyBatch({MetaState::rawDelete(MetaState::cfMeta(), strKey)})) {
        return applyStorageFailureResult("限流清理失败");
    }
    return applyResult(true, "ok", "", Json::object());
}

// 登录成功后清零失败计数必须在一条命令的一个 WriteBatch 内完成
//
// - 此前由调用方连发clear_login_attempt + clear_web_login_failures 且不检查返回值
// - 任一失败都会在会话已建立的情况下留下旧限流窗口/失败计数（计数只增不减，
// 锁定到期后一次输错即再锁）。
// - 旧的两个 op 保留，用于重放升级前写入的日志。
std::string DistributedEngine::applyClearLoginState(const Json &jsCmd) {
    const std::string strDimension = stringOrEmpty(jsCmd, "dimension");
    const std::string strSubject = stringOrEmpty(jsCmd, "subject");
    const std::string strUserId = stringOrEmpty(jsCmd, "user_id");
    if (strDimension.empty() || strSubject.empty() || strUserId.empty()) {
        return applyResult(false, "invalid_request", "清理命令字段缺失", Json::object());
    }
    const auto optRaw = m_meta->getGeneric(MetaState::cfMeta(), keyUser(strUserId));
    if (!optRaw.has_value()) {
        return applyResult(false, "not_found", "用户不存在", Json::object());
    }
    const auto optUser = decodeWebUser(*optRaw);
    if (!optUser.has_value()) {
        return applyResult(false, "unauthorized", "用户记录损坏", Json::object());
    }
    WebUserRecord record = *optUser;
    record.m_nFailedAttempts = 0;
    record.i64LockedUntilMs = 0;
    const std::string strJson = encodeWebUser(record);
    if (!m_meta->applyBatch(
            {MetaState::rawDelete(MetaState::cfMeta(),
                                  keyLoginAttempt(strDimension, strSubject)),
             MetaState::rawPut(MetaState::cfMeta(), keyUser(strUserId), strJson),
             MetaState::rawPut(MetaState::cfMeta(), keyUserName(record.m_strUsernameNormalized),
                               strJson)})) {
        return applyStorageFailureResult("登录状态清理落盘失败");
    }
    return applyResult(true, "ok", "", Json::object());
}

std::string DistributedEngine::applyClearWebLoginFailures(const Json &jsCmd) {
    const std::string strUserId = stringOrEmpty(jsCmd, "user_id");
    const auto optRaw = m_meta->getGeneric(MetaState::cfMeta(), keyUser(strUserId));
    if (!optRaw.has_value()) {
        return applyResult(false, "not_found", "用户不存在", Json::object());
    }
    const auto optUser = decodeWebUser(*optRaw);
    if (!optUser.has_value()) {
        return applyResult(false, "unauthorized", "用户记录损坏", Json::object());
    }
    WebUserRecord record = *optUser;
    record.m_nFailedAttempts = 0;
    record.i64LockedUntilMs = 0;
    const std::string strJson = encodeWebUser(record);
    if (!m_meta->applyBatch(
            {MetaState::rawPut(MetaState::cfMeta(), keyUser(strUserId), strJson),
             MetaState::rawPut(MetaState::cfMeta(), keyUserName(record.m_strUsernameNormalized),
                               strJson)})) {
        return applyStorageFailureResult("失败计数清零落盘失败");
    }
    return applyResult(true, "ok", "", Json::object());
}

std::string DistributedEngine::applyDeleteLoginAttempt(const Json &jsCmd) {
    const std::string strDimension = stringOrEmpty(jsCmd, "dimension");
    const std::string strSubject = stringOrEmpty(jsCmd, "subject");
    const std::string strKey = keyLoginAttempt(strDimension, strSubject);
    const int64_t i64ExpectedWindowStart = jsCmd.value("expected_window_start_ms", int64_t{0});
    // - GC 不得删新鲜数据：扫描到提交之间可能有新请求把该键的窗口刷新为当前
    // （window_start_ms 前进）。命令携带扫描时看到的值，不一致即跳过（CAS 语义）。
    if (i64ExpectedWindowStart > 0) {
        if (const auto optRaw = m_meta->getGeneric(MetaState::cfMeta(), strKey);
            optRaw.has_value()) {
            int64_t i64CurrentWindowStart = 0;
            try {
                i64CurrentWindowStart = parseJsonStrict(*optRaw, "LoginAttemptRecord")
                                            .value("window_start_ms", int64_t{0});
            } catch (const std::exception &) {
                i64CurrentWindowStart = 0;
            }
            if (i64CurrentWindowStart != i64ExpectedWindowStart) {
                return applyResult(false, "invalid_state", "限流记录已刷新，跳过回收",
                                   Json::object());
            }
        }
    }
    if (!m_meta->applyBatch({MetaState::rawDelete(MetaState::cfMeta(), strKey)})) {
        return applyStorageFailureResult("限流记录回收失败");
    }
    return applyResult(true, "ok", "", Json::object());
}

std::string DistributedEngine::applyDeleteIdempotency(const Json &jsCmd) {
    const std::string strTenant = stringOrEmpty(jsCmd, "tenant");
    const std::string strKey = stringOrEmpty(jsCmd, "key");
    if (strTenant.empty() || strKey.empty()) {
        return applyResult(false, "invalid_request", "缺少幂等记录标识", Json::object());
    }
    const int64_t i64Expected = jsCmd.value("expected_created_at_ms", int64_t{0});
    const auto optRaw =
        m_meta->getGeneric(MetaState::cfIdempotency(), keyIdempotency(strTenant, strKey));
    if (!optRaw.has_value()) {
        // - 已被别的节点回收：幂等成功，不再重复删。
        return applyResult(true, "ok", "", Json::object());
    }
    int64_t i64Current = 0;
    try {
        i64Current = parseJsonStrict(*optRaw, "ResultRecord").value("created_at_ms", int64_t{0});
    } catch (const std::exception &) {
        i64Current = 0;
    }
    // - GC 不得删新鲜数据：扫描到提交之间记录可能被重写（时间推进），不一致即跳过（CAS）。
    if (i64Expected > 0 && i64Current != i64Expected) {
        return applyResult(false, "invalid_state", "幂等记录已刷新，跳过回收", Json::object());
    }
    if (!m_meta->applyBatch({MetaState::rawDelete(MetaState::cfIdempotency(),
                                                 keyIdempotency(strTenant, strKey))})) {
        return applyStorageFailureResult("幂等记录回收失败");
    }
    return applyResult(true, "ok", "", Json::object());
}
std::string DistributedEngine::applyUpdateWebPasswordHash(const Json &jsCmd) {
    const std::string strUserId = stringOrEmpty(jsCmd, "user_id");
    const std::string strNewHash = stringOrEmpty(jsCmd, "new_hash");
    const std::string strExpectedOldHash = stringOrEmpty(jsCmd, "expected_old_hash");
    if (strUserId.empty() || strNewHash.empty() || strExpectedOldHash.empty()) {
        return applyResult(false, "invalid_request", "缺少账号或哈希字段", Json::object());
    }
    const auto optRaw = m_meta->getGeneric(MetaState::cfMeta(), keyUser(strUserId));
    if (!optRaw.has_value()) {
        return applyResult(false, "not_found", "用户不存在", Json::object());
    }
    const auto optRecord = decodeWebUser(*optRaw);
    if (!optRecord.has_value()) {
        return applyResult(false, "invalid_state", "用户记录不可解析", Json::object());
    }
    // - CAS：期间若已改密（或已由别的登录升级）则跳过，避免用旧口令算出的哈希覆盖新口令。
    if (optRecord->m_strPasswordHash != strExpectedOldHash) {
        return applyResult(false, "invalid_state", "口令哈希已变化，跳过升级", Json::object());
    }
    WebUserRecord record = *optRecord;
    record.m_strPasswordHash = strNewHash;
    // user/<id> 与 user/name/<规范化用户名> 必须同批同值
    //
    // - 登录失败计数（applyRecordWebLoginFailureV2）按name 键的副本比对口令哈希摘要
    // - 只更新 id 键会让副本停在旧哈希；比对永远不匹配，限流计数在窗口内静默失效。
    const std::string strJson = encodeWebUser(record);
    if (!m_meta->applyBatch(
            {MetaState::rawPut(MetaState::cfMeta(), keyUser(strUserId), strJson),
             MetaState::rawPut(MetaState::cfMeta(), keyUserName(record.m_strUsernameNormalized),
                               strJson)})) {
        return applyStorageFailureResult("口令哈希升级失败");
    }
    return applyResult(true, "ok", "", Json::object());
}

std::string DistributedEngine::applyDeleteWebSession(const Json &jsCmd) {
    const std::string strKey = stringOrEmpty(jsCmd, "key");
    if (strKey.rfind(kPrefixWebSession, 0) != 0) {
        return applyResult(false, "invalid_request", "会话键前缀非法", Json::object());
    }
    const int64_t i64Expected = jsCmd.value("expected_last_seen_at_ms", int64_t{0});
    const auto optRaw = m_meta->getGeneric(MetaState::cfMeta(), strKey);
    if (!optRaw.has_value()) {
        // - 已被别的节点回收：幂等成功，不再重复删。
        return applyResult(true, "ok", "", Json::object());
    }
    int64_t i64Current = 0;
    bool bRevoked = false;
    try {
        const Json jsRecord = parseJsonStrict(*optRaw, "WebSessionRecord");
        i64Current = jsRecord.value("last_seen_at_ms", int64_t{0});
        bRevoked = jsRecord.value("revoked", false);
    } catch (const std::exception &) {
        i64Current = 0;
    }
    // - GC 不得删活会话：扫描到提交之间会话可能被续用（last_seen 推进），不一致即跳过（CAS）
    // - 撤销态不会再变，故撤销会话不需要 CAS 比对。
    if (!bRevoked && i64Expected > 0 && i64Current != i64Expected) {
        return applyResult(false, "invalid_state", "会话已续用，跳过回收", Json::object());
    }
    if (!m_meta->applyBatch({MetaState::rawDelete(MetaState::cfMeta(), strKey)})) {
        return applyStorageFailureResult("会话回收失败");
    }
    return applyResult(true, "ok", "", Json::object());
}


// 共用管理命令层
//
// - 严格约束：apply 内不读时钟、不取随机数、不读本机配置；时间戳由命令携带（在线由 Leader 填、
// 离线队列由引导入口写死）。；权限复核、去重、审计与业务更新在同一 MetaState WriteBatch 落盘
// admin_audit/ 与 adminop/ 严禁写入令牌明文/密码/ 会话明文（只记操作者 ID、来源、动作、目标、
// 时间与结果码）。
// - 

DistributedEngine::CredentialRevokeWater DistributedEngine::readTokenRevokeWater(
    const std::string &strProjectId) {
    CredentialRevokeWater water;
    if (strProjectId.empty()) {
        return water;
    }
    const auto optRaw =
        m_meta->getGeneric(MetaState::cfMeta(), keyTokenRevokeWater(strProjectId));
    if (!optRaw.has_value()) {
        return water;
    }
    try {
        const Json js = parseJsonStrict(*optRaw, "token-revoke-water");
        water.m_i64RevokedAtMs = js.value("revoked_at_ms", int64_t{0});
        water.m_u64RevokedThroughIndex = js.value("revoked_through_index", uint64_t{0});
    } catch (const std::exception &) {
        // - 水位键损坏：保守按 0（不误拒），由人工核查。绝不把损坏值当"极高水位"。
        return CredentialRevokeWater{};
    }
    return water;
}

DistributedEngine::CredentialRevokeWater DistributedEngine::readUserSessionRevokeWater(
    const std::string &strUserId) {
    CredentialRevokeWater water;
    if (strUserId.empty()) {
        return water;
    }
    const auto optRaw =
        m_meta->getGeneric(MetaState::cfMeta(), keyUserSessionRevokeWater(strUserId));
    if (!optRaw.has_value()) {
        return water;
    }
    try {
        const Json js = parseJsonStrict(*optRaw, "user-session-revoke-water");
        water.m_i64RevokedAtMs = js.value("revoked_at_ms", int64_t{0});
        water.m_u64RevokedThroughIndex = js.value("revoked_through_index", uint64_t{0});
    } catch (const std::exception &) {
        return CredentialRevokeWater{};
    }
    return water;
}

int64_t DistributedEngine::tokenRevokeWaterMs(const std::string &strProjectId) {
    return readTokenRevokeWater(strProjectId).m_i64RevokedAtMs;
}

int64_t DistributedEngine::userSessionRevokeWaterMs(const std::string &strUserId) {
    return readUserSessionRevokeWater(strUserId).m_i64RevokedAtMs;
}

bool DistributedEngine::credentialOrderEnabled() {
    // - 键缺失/损坏 = 未启用（保守方向：旧墙钟语义，边界之前的日志按旧语义重放）。
    // - 解码只有一处（MetaState::credentialOrderEnabled）：离线 feature status、在线
    // GET /v1/admin/features 与鉴权点读的是同一个键、同一份判定。本方法不缓存，
    // 缓存会让"启用命令 apply 之后本节点仍按旧语义鉴权"的窗口依赖刷新时机。
    return m_meta->credentialOrderEnabled();
}

bool DistributedEngine::tokenCredentialRevoked(const Json &jsToken) {
    // - 单独 revoked_at 字段始终生效（不得因新字段缺失而复活已撤销凭据）。
    if (jsToken.contains("revoked_at") && !jsToken["revoked_at"].is_null()) {
        return true;
    }
    const std::string strProjectId = stringOrEmpty(jsToken, "project_id");
    const CredentialRevokeWater water = readTokenRevokeWater(strProjectId);
    if (water.m_i64RevokedAtMs == 0 && water.m_u64RevokedThroughIndex == 0) {
        return false;
    }
    if (!credentialOrderEnabled()) {
        // - 旧语义：签发时间不晚于墙钟水位即失效。存量令牌无 issued_at（按 0）会被任意
        // 正水位撤销，正是"应急全量吊销"的历史行为。
        return water.m_i64RevokedAtMs > 0 &&
               jsToken.value("issued_at", int64_t{0}) <= water.m_i64RevokedAtMs;
    }
    const uint64_t u64IssuedIndex = jsToken.value("issued_index", uint64_t{0});
    if (u64IssuedIndex == 0) {
        // legacy 迁移（§7.2）：无顺序索引的存量凭据按索引 0 处理
        //
        // - 水位非零（旧的墙钟水位或新的顺序水位）时一律拒绝；0 不大于任何非零水位。
        // - 已有旧撤销水位的范围因此必须重新签发；这是明确的保守迁移：无法从墙钟可靠重建历史 Raft
        // 顺序，宁可让部分此前仍有效的凭据失效，也不放行"不知道位置"的凭据。
        return true;
    }
    // - 带索引的新凭据只与非零顺序水位比较：旧墙钟水位不再误杀启用之后签发的凭据
    // （否则"撤销发生在墙钟之前"的迟到请求或时钟倒退仍会误判）。
    return water.m_u64RevokedThroughIndex > 0 &&
           u64IssuedIndex <= water.m_u64RevokedThroughIndex;
}

std::string DistributedEngine::stampTokenIssuedIndex(const std::string &strDigest,
                                                     const std::string &strTokenJson,
                                                     uint64_t u64Index) {
    if (!credentialOrderEnabled()) {
        // - 未启用：逐字节保持旧形状（旧日志重放、旧快照恢复都不该看到新字段）。
        return strTokenJson;
    }
    Json jsToken;
    try {
        jsToken = parseJsonStrict(strTokenJson, "TokenRecord");
    } catch (const std::exception &) {
        // - 不可解析的记录补不了索引：按 legacy 原样落盘（判定时按索引 0，保守方向）。
        // - 绝不把坏记录改写成"看似已按顺序签发"的形状。
        return strTokenJson;
    }
    // 顺序索引只来自状态机：既有记录的索引优先
    //
    // - 其次才是本命令的日志索引。
    // - 命令自报的 issued_index 一律被覆盖；签发方无法预知顺序，
    // 信任它等于给"重签发把旧凭据挪到撤销之后"留门（批量撤销可被一次幂等重放绕过）。
    uint64_t u64IssuedIndex = 0;
    if (!strDigest.empty()) {
        if (const auto optExisting = m_meta->getToken(strDigest); optExisting.has_value()) {
            try {
                u64IssuedIndex = parseJsonStrict(*optExisting, "TokenRecord")
                                     .value("issued_index", uint64_t{0});
            } catch (const std::exception &) {
                u64IssuedIndex = 0;
            }
        }
    }
    if (u64IssuedIndex == 0) {
        u64IssuedIndex = u64Index;
    }
    jsToken["issued_index"] = u64IssuedIndex;
    return dumpJson(jsToken);
}

Json DistributedEngine::credentialOrderImpactReport() {
    // - 启用前的脱敏影响报告（§7.2）：只给数量。绝不输出摘要、令牌标识、用户/项目
    // 标识或任何凭据正文；报表不能反过来成为新的泄漏面。
    uint64_t u64TokensTotal = 0;
    uint64_t u64TokensRequiringReissue = 0;
    uint64_t u64SessionsTotal = 0;
    uint64_t u64SessionsRequiringReauth = 0;
    // - 旧墙钟水位（revoked_at_ms > 0）划出的 legacy 范围：这些范围里没有顺序索引的凭据
    // 会在激活后被拒绝（保守迁移）。集合只在内存里做归属判定，绝不进报告。
    std::set<std::string> setProjectsWithLegacyTokenWater;
    std::set<std::string> setUsersWithLegacySessionWater;

    // - 有界分页枚举：一次一页，不把整族凭据读进内存（凭证族可能很大）。
    const auto fnScanPrefix =
        [this](const std::string &strPrefix,
               const std::function<void(const std::string &, const std::string &)> &fnVisit) {
            std::string strAfterKey;
            for (;;) {
                const MetaState::ScanPage page = m_meta->scanGenericWithKeysFrom(
                    MetaState::cfMeta(), strPrefix, strAfterKey, 512);
                for (const MetaState::RawEntry &entry : page.m_vEntries) {
                    fnVisit(entry.m_strKey, entry.m_strValue);
                }
                if (!page.m_bTruncated || page.m_vEntries.empty()) {
                    return;
                }
                strAfterKey = page.m_vEntries.back().m_strKey;
            }
        };

    // - 1) 先认出 legacy 范围（两组撤销水位键）。
    fnScanPrefix(kPrefixTokenRevokeWater, [&](const std::string &strKey,
                                                 const std::string &strValue) {
        try {
            if (parseJsonStrict(strValue, "token-revoke-water").value("revoked_at_ms", int64_t{0}) <=
                0) {
                return;
            }
        } catch (const std::exception &) {
            return;
        }
        const auto optProjectId =
            decodeSegment(strKey.substr(std::string(kPrefixTokenRevokeWater).size()));
        if (optProjectId.has_value()) {
            setProjectsWithLegacyTokenWater.insert(*optProjectId);
        }
    });
    fnScanPrefix(kPrefixUserSessionRevokeWater, [&](const std::string &strKey,
                                                       const std::string &strValue) {
        try {
            if (parseJsonStrict(strValue, "user-session-revoke-water")
                    .value("revoked_at_ms", int64_t{0}) <= 0) {
                return;
            }
        } catch (const std::exception &) {
            return;
        }
        const auto optUserId =
            decodeSegment(strKey.substr(std::string(kPrefixUserSessionRevokeWater).size()));
        if (optUserId.has_value()) {
            setUsersWithLegacySessionWater.insert(*optUserId);
        }
    });

    // - 2) 令牌：总数 + "将因保守迁移需要重新签发"的数量（在 legacy 范围里且没有顺序索引）。
    fnScanPrefix(kPrefixToken, [&](const std::string &strKey, const std::string &strValue) {
        (void)strKey;
        ++u64TokensTotal;
        try {
            const Json jsToken = parseJsonStrict(strValue, "TokenRecord");
            if (jsToken.value("issued_index", uint64_t{0}) != 0) {
                return;
            }
            const std::string strProjectId = stringOrEmpty(jsToken, "project_id");
            if (!strProjectId.empty() &&
                setProjectsWithLegacyTokenWater.count(strProjectId) != 0) {
                ++u64TokensRequiringReissue;
            }
        } catch (const std::exception &) {
            // - 坏记录不参与统计（它连"目标凭据"都算不上），也不在此修复。
            return;
        }
    });

    // - 3) 会话：同上（目标用户已有旧墙钟水位且会话没有顺序索引 → 需要重新登录）。
    fnScanPrefix(kPrefixWebSession, [&](const std::string &strKey,
                                           const std::string &strValue) {
        (void)strKey;
        ++u64SessionsTotal;
        try {
            const Json jsSession = parseJsonStrict(strValue, "WebSessionRecord");
            if (jsSession.value("created_index", uint64_t{0}) != 0) {
                return;
            }
            const std::string strUserId = stringOrEmpty(jsSession, "user_id");
            if (!strUserId.empty() &&
                setUsersWithLegacySessionWater.count(strUserId) != 0) {
                ++u64SessionsRequiringReauth;
            }
        } catch (const std::exception &) {
            return;
        }
    });

    return Json{{"tokens_total", u64TokensTotal},
                {"tokens_requiring_reissue", u64TokensRequiringReissue},
                {"sessions_total", u64SessionsTotal},
                {"sessions_requiring_reauth", u64SessionsRequiringReauth},
                {"projects_with_legacy_token_water",
                 static_cast<uint64_t>(setProjectsWithLegacyTokenWater.size())},
                {"users_with_legacy_session_water",
                 static_cast<uint64_t>(setUsersWithLegacySessionWater.size())}};
}

bool DistributedEngine::sessionCredentialRevoked(const WebSessionRecord &record) {
    if (record.m_bRevoked) {
        return true;
    }
    const CredentialRevokeWater water = readUserSessionRevokeWater(record.m_strUserId);
    if (water.m_i64RevokedAtMs == 0 && water.m_u64RevokedThroughIndex == 0) {
        return false;
    }
    if (!credentialOrderEnabled()) {
        return water.m_i64RevokedAtMs > 0 &&
               record.i64CreatedAtMs <= water.m_i64RevokedAtMs;
    }
    if (record.m_u64CreatedIndex == 0) {
        // - legacy 会话：同令牌的保守迁移（见 tokenCredentialRevoked）。重新启用用户
        // 不推进水位，因此也不会让这些会话复活。
        return true;
    }
    return water.m_u64RevokedThroughIndex > 0 &&
           record.m_u64CreatedIndex <= water.m_u64RevokedThroughIndex;
}

int64_t DistributedEngine::webSessionAbsoluteDeadlineMs(const WebSessionRecord &record) const {
    if (record.i64AbsoluteExpiresMs > 0) {
        return record.i64AbsoluteExpiresMs;
    }
    // - 存量记录（升级前浏览器会话写 0）没有绝对期限：按创建的配置租期补界，而不是
    //   把 0 当成"永不过期"或"1970 已过期"。缺创建时间则无法补界，返回 0 由调用方
    //   fail closed。
    if (record.i64CreatedAtMs <= 0) {
        return 0;
    }
    const int64_t i64Seconds =
        record.m_strKind == "program"
            ? static_cast<int64_t>(m_config.m_nWebProgramSessionSeconds)
            : static_cast<int64_t>(m_config.m_nWebSessionAbsoluteSeconds);
    return record.i64CreatedAtMs + i64Seconds * 1000;
}

int64_t DistributedEngine::webSessionIdleDeadlineMs(const WebSessionRecord &record) const {
    const int64_t i64Base =
        record.i64LastSeenAtMs > 0 ? record.i64LastSeenAtMs : record.i64CreatedAtMs;
    if (i64Base <= 0) {
        return 0;
    }
    return i64Base + static_cast<int64_t>(m_config.m_nWebSessionIdleSeconds) * 1000;
}

bool DistributedEngine::webSessionExpired(const WebSessionRecord &record, int64_t i64NowMs,
                                          std::string &strExpiryReason) const {
    if (i64NowMs <= 0) {
        // 没有时间证据（离线重放/旧命令）：不做时间判定，避免用本机时钟制造分歧。
        return false;
    }
    const int64_t i64Absolute = webSessionAbsoluteDeadlineMs(record);
    if (i64Absolute <= 0 || i64NowMs >= i64Absolute) {
        strExpiryReason = "absolute";
        return true;
    }
    const int64_t i64Idle = webSessionIdleDeadlineMs(record);
    if (i64Idle <= 0 || i64NowMs > i64Idle) {
        strExpiryReason = "idle";
        return true;
    }
    return false;
}

bool DistributedEngine::verifyAdminOperator(const Json &jsCmd, std::string &strErrCode,
                                            std::string &strErrMsg) {
    const std::string strSource = jsCmd.value("source", std::string(cmd::kAdminSourceOnline));
    // - 离线队列来源由本机停机引导路径构造（首次管理员引导时无人可登录），不经会话核验
    // - 受信入口约定：HTTP 不得提交该来源。apply 无法辨别提交方，故该来源由构造侧保证。
    if (strSource == cmd::kAdminSourceOfflineQueue) {
        return true;
    }
    if (strSource != cmd::kAdminSourceOnline) {
        strErrCode = "invalid_request";
        strErrMsg = "未知的管理命令来源";
        return false;
    }
    const std::string strOperator = stringOrEmpty(jsCmd, "operator_user_id");
    const std::string strSessionDigest = stringOrEmpty(jsCmd, "session_digest");
    const int64_t i64NowMs = jsCmd.value("now_ms", int64_t{0});
    if (strOperator.empty() || strSessionDigest.empty()) {
        strErrCode = "invalid_request";
        strErrMsg = "管理命令缺少操作者或会话";
        return false;
    }
    // - 复核当前用户仍为管理员且未禁用（Follower 可能读到旧授权；check-after-disable 的
    // 竞态也必须在这里收口，不能只靠网关初检）。
    const auto optUser = loadUserById(strOperator);
    if (!optUser.has_value()) {
        strErrCode = "unauthorized";
        strErrMsg = "操作者不存在";
        return false;
    }
    if (!optUser->m_bAdmin) {
        strErrCode = "forbidden";
        strErrMsg = "需要管理员权限";
        return false;
    }
    if (optUser->m_bDisabled) {
        strErrCode = "forbidden";
        strErrMsg = "操作者已被禁用";
        return false;
    }
    // - 会话复核：存在、未撤销、归属一致、未被会话撤销水位淘汰、未过期（用命令携带的
    // now_ms 判定，apply 不读本机时钟）。
    const auto optRaw = m_meta->getGeneric(MetaState::cfMeta(), keyWebSession(strSessionDigest));
    if (!optRaw.has_value()) {
        strErrCode = "unauthorized";
        strErrMsg = "操作者会话无效";
        return false;
    }
    const auto optSession = decodeWebSession(*optRaw);
    if (!optSession.has_value() || optSession->m_strUserId != strOperator) {
        strErrCode = "unauthorized";
        strErrMsg = "操作者会话无效";
        return false;
    }
    // 与 webSession 完全同一判定（§7.1 要求"所有鉴权入口包括管理员操作者复核使用同一判定"）：
    // 操作者会话的 revoked 字段、旧墙钟水位与（启用后的）Raft 顺序水位都在 sessionCredentialRevoked
    // 里裁决
    //
    // - 这里不另写一套比较。
    if (sessionCredentialRevoked(*optSession)) {
        strErrCode = "unauthorized";
        strErrMsg = "操作者会话已被撤销";
        return false;
    }
    // - apply 只复核记录自带的绝对期限（命令携带 now_ms），保持历史日志/混合版本重放
    //   的确定性；闲置期限由请求入口的 webSession 判定，不在此处读取本机配置。
    // - 存量 absolute_expires_ms=0 的记录在这里仍按历史语义放行：它的补界判定发生在
    //   HTTP 边界，旧命令重放不被改变。
    if (i64NowMs > 0 && optSession->i64AbsoluteExpiresMs > 0 &&
        optSession->i64AbsoluteExpiresMs <= i64NowMs) {
        strErrCode = "session_expired";
        strErrMsg = "操作者会话已过期";
        return false;
    }
    return true;
}

void DistributedEngine::appendAdminOpWrites(std::vector<MetaState::RawWrite> &vWrites,
                                            uint64_t u64Index,
                                            const std::string &strAdminOpId,
                                            const std::string &strFingerprint,
                                            const Json &jsResult, const std::string &strAction,
                                            const std::string &strTarget,
                                            const Json &jsEnvelope) {
    // adminop/<id>：指纹 + 缓存结果 + apply_index
    //
    // - 值里只有业务结果，绝不带令牌/密码/ 会话明文。
    // - apply_index 是保留期回收的唯一边界依据：它记录这条去重记录是由哪个 Raft 日志条目施加的，
    // 回收时据此与快照lastIncludedIndex 比较（见 reclaimAdminOpRecords）。
    // - admin_op_id 一并写入，使回收扫描无需反解键布局即可拿到 id（键仍是唯一权威）。
    const Json jsOpRecord = {{"fingerprint", strFingerprint},
                             {"result", jsResult},
                             {"op", strAction},
                             {"admin_op_id", strAdminOpId},
                             {"apply_index", u64Index},
                             {"created_at_ms", jsEnvelope.value("now_ms", int64_t{0})}};
    vWrites.push_back(MetaState::rawPutAdminOp(strAdminOpId, dumpJson(jsOpRecord)));
    // - admin_audit/<id>：操作者/来源/动作/目标/时间/结果码。专用不可变审计族，随快照保存。
    const Json jsAudit = {
        {"admin_op_id", strAdminOpId},
        {"operator_user_id", jsEnvelope.value("operator_user_id", std::string())},
        {"source", jsEnvelope.value("source", std::string())},
        {"action", strAction},
        {"target", strTarget},
        {"now_ms", jsEnvelope.value("now_ms", int64_t{0})},
        {"result_code", jsResult.value("code", std::string("unknown"))},
        {"ok", jsResult.value("ok", false)}};
    vWrites.push_back(MetaState::rawPutAdminAudit(strAdminOpId, dumpJson(jsAudit)));
}

std::string DistributedEngine::applyAdminCommand(uint64_t u64Index, const Json &jsCmd) {
    const std::string strOp = stringOrEmpty(jsCmd, "op");
    const std::string strAdminOpId = stringOrEmpty(jsCmd, "admin_op_id");
    if (strAdminOpId.empty()) {
        return applyResult(false, "invalid_request", "管理命令缺少 admin_op_id", Json::object());
    }
    // - 权限复核（在线来源）先于去重：非管理员/已禁用/会话已撤销者任何情况下都不得触发
    // 管理动作（判决明确要求 apply 复核当前管理员身份）。
    std::string strErrCode;
    std::string strErrMsg;
    if (!verifyAdminOperator(jsCmd, strErrCode, strErrMsg)) {
        return applyResult(false, strErrCode, strErrMsg, Json::object());
    }
    // 指纹以 apply 侧重新计算为准（不信任命令自报字段）：同键同指纹 → 回放缓存结果
    //
    // - 同键异指纹 → 409 idempotency_conflict
    // - 去重记录的保留期由维护侧按 Raft 日志压缩边界回收（reclaim_adminop），
    // 不在本路径按时间过期（§5.9.4）。
    const std::string strFingerprint = cmd::adminCommandFingerprint(jsCmd);
    const auto optExisting =
        m_meta->getGeneric(MetaState::cfMeta(), keyAdminOp(strAdminOpId));
    if (optExisting.has_value()) {
        // 幂等冲突不经 fnSettle 落盘
        //
        // - adminop/<id> 与 admin_audit/<id> 这两个键已被同一个admin_op_id 的首次命令占用
        // - 改写它们会把首次结果与审计覆盖掉；原命令的重放将不再得到缓存结果，改判 409。
        // - 冲突本身已在下方日志与响应中可见。
        Json jsPrev;
        try {
            jsPrev = parseJsonStrict(*optExisting, "adminop");
        } catch (const std::exception &) {
            return applyResult(false, "idempotency_conflict",
                               "同 admin_op_id 的既有记录不可解析，拒绝执行", Json::object());
        }
        if (jsPrev.value("fingerprint", std::string()) != strFingerprint) {
            // 冲突不能写回 adminop/<id> 或 admin_audit/<id> 那会破坏首次结果的不可变语义
            //
            // - 单独落一条按 fingerprint 分域的冲突审计，既保留证据又不影响原命令的幂等重放
            // 同一冲突重放写入同一键，仍是幂等的。
            const Json jsConflictAudit = {
                {"admin_op_id", strAdminOpId},
                {"operator_user_id", stringOrEmpty(jsCmd, "operator_user_id")},
                {"source", jsCmd.value("source", std::string(cmd::kAdminSourceOnline))},
                {"action", strOp},
                {"event", "idempotency_conflict"},
                {"existing_fingerprint", jsPrev.value("fingerprint", std::string())},
                {"received_fingerprint", strFingerprint},
                {"now_ms", jsCmd.value("now_ms", int64_t{0})},
                {"result_code", "idempotency_conflict"}};
            if (!m_meta->applyBatch({MetaState::rawPutAdminAuditConflict(
                    strAdminOpId, strFingerprint, dumpJson(jsConflictAudit))})) {
                return applyStorageFailureResult("幂等冲突审计落盘失败");
            }
            return applyResult(false, "idempotency_conflict",
                               "同 admin_op_id 携带不同请求指纹", Json::object());
        }
        // - 指纹相同：返回缓存结果（重放/重试幂等，绝不重复施加业务更新）。
        const Json jsCached = jsPrev.value("result", Json::object());
        return dumpJson(jsCached);
    }

    const int64_t i64NowMs = jsCmd.value("now_ms", int64_t{0});
    const std::string strOperator = stringOrEmpty(jsCmd, "operator_user_id");
    const std::string strSource =
        jsCmd.value("source", std::string(cmd::kAdminSourceOnline));
    const Json jsEnvelope = {{"operator_user_id", strOperator},
                             {"source", strSource},
                             {"now_ms", i64NowMs}};

    // - 业务写入单独累积：只有判定为成功时才并入最终批次。失败不施加业务写入因此是结构性
    // 保证（不是"每个分支都记得别 push"的约定）。每个命令只调用一次结果出口，故 std::move
    // 之后无需再读 vBusinessWrites。
    std::vector<MetaState::RawWrite> vBusinessWrites;
    std::string strAction = strOp;
    std::string strTarget;

    // 撤销水位写入（§7.1）：一条有界命令失效整族凭据
    //
    // - 两个字段的职责见 keycodec.h：旧墙钟字段继续按 max 推进（展示与 legacy 范围辨认），
    // 启用后同批写入顺序水位= max(既有, 本命令 apply 索引)。
    // - 标记未启用时也原样保留既有revoked_through_index（绝不让一次旧语义撤销丢掉已经写入的顺序水
    // 位，那会让随后重放的撤销命令在新旧判据之间产生分叉）。
    const auto fnAppendRevokeWater = [&](const std::string &strKey,
                                         const CredentialRevokeWater &water) {
        const int64_t i64NewWater = std::max(water.m_i64RevokedAtMs, i64NowMs);
        Json jsWater = {{"revoked_at_ms", i64NewWater}};
        if (credentialOrderEnabled()) {
            jsWater["revoked_through_index"] =
                std::max(water.m_u64RevokedThroughIndex, u64Index);
        } else if (water.m_u64RevokedThroughIndex > 0) {
            jsWater["revoked_through_index"] = water.m_u64RevokedThroughIndex;
        }
        vBusinessWrites.push_back(
            MetaState::rawPut(MetaState::cfMeta(), strKey, dumpJson(jsWater)));
    };

    // 统一结果出口（§9 第 1/2/3/7 条）：确定性业务判断；成功与失败；一律经此收敛
    //
    // - 绝不提前 return 跳过落盘（"not_found / last-admin 之类确定性失败被提前 return 跳过"
    // 正是本缺陷）。
    // - 成功时业务写入、adminop/<id> 首结果与 admin_audit/<id> 审计在同一 WriteBatch
    // 失败时不施加业务写入，但（复制边界之后）仍在同一批次记录失败首结果与审计。
    // - 落盘失败时整批不落并返回带 storage_failure的结果；它既不是"可缓存的业务失败"
    // （applyCommand 据此拒绝推进 lastApplied），也不会留下写了一半的审计。
    auto fnSettle = [&](bool bOk, const std::string &strCode, const std::string &strMessage,
                        const Json &jsResponse) -> std::string {
        const std::string strResult = applyResult(bOk, strCode, strMessage, jsResponse);
        if (!bOk && !m_meta->adminResultEnabled()) {
            // - 复制边界之前：确定性失败保持历史行为（不落盘失败首结果与审计）。边界之前
            // 那些失败从未被记录，事后无法补造，也绝不声称它们享有首结果保证。
            return strResult;
        }
        std::vector<MetaState::RawWrite> vWrites;
        if (bOk) {
            vWrites = std::move(vBusinessWrites);
        }
        appendAdminOpWrites(vWrites, u64Index, strAdminOpId, strFingerprint,
                            Json{{"ok", bOk},
                                 {"code", strCode},
                                 {"message", strMessage},
                                 {"response", jsResponse}},
                            strAction, strTarget, jsEnvelope);
        if (!m_meta->applyBatch(vWrites)) {
            return applyStorageFailureResult("管理命令落盘失败");
        }
        return strResult;
    };

    if (strOp == cmd::kCreateProject) {
        const std::string strProjectId = stringOrEmpty(jsCmd, "project_id");
        const std::string strProjectName = stringOrEmpty(jsCmd, "project_name");
        strTarget = strProjectId;
        if (strProjectId.empty()) {
            // - 参数校验失败也是确定性业务判断：必须与成功一样经统一出口落盘首结果与
            // 审计（边界之后），否则"首结果唯一对应一条审计"在入口处就断了。
            return fnSettle(false, "invalid_request", "缺少项目 ID", Json::object());
        }
        if (m_meta->getProjectRecord(strProjectId).has_value()) {
            // - 幂等：项目已存在则不改名、返回成功（重放/重复引导无害）。
            return fnSettle(true, "ok", "", {{"project_id", strProjectId}, {"existed", true}});
        }
        const std::string strJson =
            dumpJson({{"project_id", strProjectId}, {"project_name", strProjectName}});
        vBusinessWrites.push_back(
            MetaState::rawPut(MetaState::cfMeta(), keyProject(strProjectId), strJson));
        return fnSettle(true, "ok", "", {{"project_id", strProjectId}, {"existed", false}});
    } else if (strOp == cmd::kRevokeToken) {
        const std::string strDigest = stringOrEmpty(jsCmd, "digest");
        strTarget = strDigest;
        if (strDigest.empty()) {
            return fnSettle(false, "invalid_request", "缺少令牌摘要", Json::object());
        }
        // - 幂等：记录不存在或已吊销都算成功（单令牌吊销保持幂等，§5.9.2）。
        const auto optRaw = m_meta->getToken(strDigest);
        if (!optRaw.has_value()) {
            return fnSettle(true, "ok", "", {{"digest", strDigest}, {"existed", false}});
        }
        Json jsToken;
        try {
            jsToken = parseJsonStrict(*optRaw, "TokenRecord");
        } catch (const std::exception &) {
            jsToken = Json::object();
        }
        if (jsToken.contains("revoked_at") && !jsToken["revoked_at"].is_null()) {
            return fnSettle(true, "ok", "", {{"digest", strDigest}, {"already_revoked", true}});
        }
        jsToken["revoked_at"] = i64NowMs;
        vBusinessWrites.push_back(MetaState::rawPut(MetaState::cfMeta(), keyToken(strDigest),
                                                    dumpJson(jsToken)));
        return fnSettle(true, "ok", "", {{"digest", strDigest}, {"revoked_at_ms", i64NowMs}});
    } else if (strOp == cmd::kRevokeAllTokens) {
        const std::string strProjectId = stringOrEmpty(jsCmd, "project_id");
        strTarget = strProjectId;
        if (strProjectId.empty()) {
            return fnSettle(false, "invalid_request", "缺少项目 ID", Json::object());
        }
        // - 项目级撤销水位（单调不减）：一条有界命令失效整族令牌，绝不扫描/重写无界
        // 令牌集（§5.9.2 明确要求）。未启用顺序标记时鉴权点按 issued_at <= 墙钟水位拒绝
        // - 启用后按 issued_index <= revoked_through_index 拒绝（§7.1），两者都由同一个
        // 判定函数裁决。
        const CredentialRevokeWater water = readTokenRevokeWater(strProjectId);
        fnAppendRevokeWater(keyTokenRevokeWater(strProjectId), water);
        Json jsResponse = {{"project_id", strProjectId},
                           {"revoked_at_ms", std::max(water.m_i64RevokedAtMs, i64NowMs)}};
        if (credentialOrderEnabled()) {
            jsResponse["revoked_through_index"] =
                std::max(water.m_u64RevokedThroughIndex, u64Index);
        }
        return fnSettle(true, "ok", "", jsResponse);
    } else if (strOp == cmd::kSetWebUserDisabled) {
        const std::string strUserId = stringOrEmpty(jsCmd, "user_id");
        const bool bDisabled = jsCmd.value("disabled", false);
        strTarget = strUserId;
        if (strUserId.empty()) {
            return fnSettle(false, "invalid_request", "缺少用户 ID", Json::object());
        }
        const auto optRaw = m_meta->getGeneric(MetaState::cfMeta(), keyUser(strUserId));
        if (!optRaw.has_value()) {
            // - 确定性业务失败：经统一出口落盘失败首结果与审计（边界之后）。
            return fnSettle(false, "not_found", "用户不存在", Json::object());
        }
        const auto optUser = decodeWebUser(*optRaw);
        if (!optUser.has_value()) {
            return fnSettle(false, "invalid_state", "用户记录不可解析", Json::object());
        }
        WebUserRecord record = *optUser;
        // - last-admin 保护（§5.9.4）：禁用自己最后一个管理员不可恢复，apply 明确拒绝。
        if (bDisabled && record.m_bAdmin && !strOperator.empty() && strUserId == strOperator &&
            !hasOtherEnabledAdmin(strUserId)) {
            return fnSettle(false, "cannot_disable_last_admin", "不能禁用最后一个管理员",
                            Json::object());
        }
        record.m_bDisabled = bDisabled;
        const std::string strJson = encodeWebUser(record);
        vBusinessWrites.push_back(
            MetaState::rawPut(MetaState::cfMeta(), keyUser(strUserId), strJson));
        vBusinessWrites.push_back(MetaState::rawPut(
            MetaState::cfMeta(), keyUserName(record.m_strUsernameNormalized), strJson));
        if (bDisabled) {
            // 禁用时同一批次推进该用户的会话撤销水位
            //
            // - 使既有会话立即失效（§5.9.2）。
            // - 启用顺序标记后同批推进顺序水位（= 本命令 apply 索引）：禁用之前创建的会话全部被拒，
            // 之后重新启用不回退水位，因此此前会话不会复活（§7.1）。
            fnAppendRevokeWater(keyUserSessionRevokeWater(strUserId),
                                readUserSessionRevokeWater(strUserId));
        }
        return fnSettle(true, "ok", "", {{"user_id", strUserId}, {"disabled", bDisabled}});
    } else if (strOp == cmd::kRevokeUserSessions) {
        const std::string strUserId = stringOrEmpty(jsCmd, "user_id");
        strTarget = strUserId;
        if (strUserId.empty()) {
            return fnSettle(false, "invalid_request", "缺少用户 ID", Json::object());
        }
        // 一条有界命令原子失效该用户全部会话（会话撤销水位
        //
        // - 绝不扫描无界会话集）。
        // - 启用顺序标记后同批推进顺序水位（= 本命令 apply 索引），
        // 撤销之后新建立的会话（索引更大）仍然有效。
        const CredentialRevokeWater water = readUserSessionRevokeWater(strUserId);
        fnAppendRevokeWater(keyUserSessionRevokeWater(strUserId), water);
        Json jsResponse = {{"user_id", strUserId},
                           {"revoked_at_ms", std::max(water.m_i64RevokedAtMs, i64NowMs)}};
        if (credentialOrderEnabled()) {
            jsResponse["revoked_through_index"] =
                std::max(water.m_u64RevokedThroughIndex, u64Index);
        }
        return fnSettle(true, "ok", "", jsResponse);
    } else if (strOp == cmd::kRevokeUserProject) {
        const std::string strUserId = stringOrEmpty(jsCmd, "user_id");
        const std::string strProjectId = stringOrEmpty(jsCmd, "project_id");
        strTarget = strUserId + "/" + strProjectId;
        if (strUserId.empty() || strProjectId.empty()) {
            return fnSettle(false, "invalid_request", "缺少用户或项目 ID", Json::object());
        }
        // - 裁决明确：撤销授权必须删除 user/project/<user>/<project> 键，而不是把
        // can_write 置 false（那只保留只读授权）。删除不存在键是幂等成功。
        vBusinessWrites.push_back(MetaState::rawDelete(MetaState::cfMeta(),
                                                       keyUserProject(strUserId, strProjectId)));
        return fnSettle(true, "ok", "",
                        {{"user_id", strUserId}, {"project_id", strProjectId}});
    } else if (strOp == cmd::kAdminCreateWebUser) {
        const std::string strUserId = stringOrEmpty(jsCmd, "user_id");
        const std::string strNormalized = stringOrEmpty(jsCmd, "username_normalized");
        strTarget = strUserId;
        if (strUserId.empty() || strNormalized.empty()) {
            return fnSettle(false, "invalid_request", "缺少用户 ID 或规范化用户名",
                            Json::object());
        }
        if (m_meta->getGeneric(MetaState::cfMeta(), keyUserName(strNormalized)).has_value()) {
            return fnSettle(false, "username_exists", "用户名已存在", Json::object());
        }
        WebUserRecord record;
        record.m_strUserId = strUserId;
        record.m_strUsername = stringOrEmpty(jsCmd, "username");
        record.m_strUsernameNormalized = strNormalized;
        record.m_strPasswordHash = stringOrEmpty(jsCmd, "password_hash");
        record.m_strDisplayName = stringOrEmpty(jsCmd, "display_name");
        record.m_bAdmin = jsCmd.value("admin", false);
        record.i64CreatedAtMs = jsCmd.value("created_at_ms", int64_t{0});
        const std::string strJson = encodeWebUser(record);
        vBusinessWrites.push_back(
            MetaState::rawPut(MetaState::cfMeta(), keyUser(strUserId), strJson));
        vBusinessWrites.push_back(
            MetaState::rawPut(MetaState::cfMeta(), keyUserName(strNormalized), strJson));
        return fnSettle(true, "ok", "", {{"user_id", strUserId}, {"admin", record.m_bAdmin}});
    } else if (strOp == cmd::kAdminSetWebUserProject) {
        const std::string strUserId = stringOrEmpty(jsCmd, "user_id");
        const std::string strProjectId = stringOrEmpty(jsCmd, "project_id");
        strTarget = strUserId + "/" + strProjectId;
        if (strUserId.empty() || strProjectId.empty()) {
            return fnSettle(false, "invalid_request", "缺少用户或项目 ID", Json::object());
        }
        // - 前置条件（未决问题 5）：用户与项目都必须存在，否则能给不存在的项目/
        // 用户写授权（旧 bootstrap 直写路径的等价校验，迁到状态机内以覆盖在线与队列两路）。
        if (!m_meta->getGeneric(MetaState::cfMeta(), keyUser(strUserId)).has_value()) {
            return fnSettle(false, "not_found", "用户不存在", Json::object());
        }
        if (!m_meta->getProjectRecord(strProjectId).has_value()) {
            return fnSettle(false, "not_found", "项目不存在", Json::object());
        }
        WebUserProjectRecord record;
        record.m_strUserId = strUserId;
        record.m_strProjectId = strProjectId;
        record.m_bCanWrite = jsCmd.value("can_write", false);
        vBusinessWrites.push_back(MetaState::rawPut(
            MetaState::cfMeta(), keyUserProject(strUserId, strProjectId),
            encodeUserProject(record)));
        return fnSettle(true, "ok", "", {{"user_id", strUserId},
                                         {"project_id", strProjectId},
                                         {"can_write", record.m_bCanWrite}});
    } else if (strOp == cmd::kAdminPutToken) {
        const std::string strDigest = stringOrEmpty(jsCmd, "digest");
        strTarget = strDigest;
        if (strDigest.empty()) {
            return fnSettle(false, "invalid_request", "缺少令牌摘要", Json::object());
        }
        // 只写摘要与非敏感元数据（值 JSON 由受信入口构造
        //
        // - 只含 project_id/can_write/ issued_at 等；绝不含明文）。
        // - 项目必须存在（与旧 bootstrap 签发路径一致；经带回退的读取，迁移后新键优先）。
        const std::string strTokenJson = jsCmd.value("json", "{}");
        std::string strTokenProject;
        try {
            strTokenProject = parseJsonStrict(strTokenJson, "token").value("project_id", "");
        } catch (const std::exception &) {
            return fnSettle(false, "invalid_request", "令牌记录不可解析", Json::object());
        }
        if (!m_meta->getProjectRecord(strTokenProject).has_value()) {
            return fnSettle(false, "not_found", "项目不存在", Json::object());
        }
        // §7.1：在线管理员、bootstrap 与队列封装都走这一条分支顺序索引因此由apply
        // 用本命令的日志索引补一次即可覆盖全部签发路径（命令本身不携带索引）
        //
        // - 幂等重放不会执行到这里（adminop/ 同键同指纹在上面的去重分支直接返回缓存结果），
        // 所以复用幂等结果不会把旧凭据改成新索引；同一摘要的再次真签发也由stampTokenIssuedIndex
        // 保留原索引。
        vBusinessWrites.push_back(
            MetaState::rawPut(MetaState::cfMeta(), keyToken(strDigest),
                              stampTokenIssuedIndex(strDigest, strTokenJson, u64Index)));
        return fnSettle(true, "ok", "", {{"digest", strDigest}});
    } else if (strOp == cmd::kAdminEnableSafeBlobGc ||
               strOp == cmd::kAdminEnableChunkRefIndex ||
               strOp == cmd::kAdminEnableConversionCancelResolution ||
               strOp == cmd::kAdminEnableResumableUploadAssembly ||
               strOp == cmd::kEnableAdminResultV1 ||
               // - §7.1：credential_order_v1 复制边界。两条 op 写同一个标记，
               // 都携带信封并在这里完成权限复核、去重与审计。
               strOp == cmd::kEnableCredentialOrderV1 ||
               strOp == cmd::kAdminEnableCredentialOrderV1) {
        // 功能标记的管理命令层启用
        //
        // - 标记与 adminop/、admin_audit/ 在同一 WriteBatch：
        // 不存在"审计没写成但标记已生效"的中间状态。
        // - 只允许启用：撤销标记会让已写入 cv=3的集群丢掉新判据（admin_result_v1
        // 还会让已落盘的失败首结果失去判据），属回滚流程（§5.8/§3.1 第 5 条）。
        // - 目标名在失败出口也要用，故先按 op 归属填好再判 enabled。
        if (strOp == cmd::kAdminEnableSafeBlobGc) {
            strTarget = "feature/safe_blob_gc";
        } else if (strOp == cmd::kAdminEnableConversionCancelResolution) {
            strTarget = "feature/conversion_cancel_resolution";
        } else if (strOp == cmd::kEnableAdminResultV1) {
            strTarget = "feature/admin_result_v1";
        } else if (strOp == cmd::kAdminEnableResumableUploadAssembly) {
            strTarget = "feature/resumable_upload_assembly";
        } else if (strOp == cmd::kEnableCredentialOrderV1 ||
                   strOp == cmd::kAdminEnableCredentialOrderV1) {
            strTarget = "feature/credential_order_v1";
        } else {
            strTarget = "feature/chunkref_index";
        }
        if (!jsCmd.value("enabled", true)) {
            // - 命令形状错误：统一经结果出口（边界之后留下失败首结果与审计），而不是提前
            // return 跳过落盘；同键重放必须返回同一个拒绝。
            return fnSettle(false, "invalid_state",
                            "功能标记只允许启用；撤销标记属于回滚流程，不在本入口",
                            Json::object());
        }
        if (strOp == cmd::kAdminEnableSafeBlobGc) {
            const bool bAlready = m_meta->safeBlobGcEnabled();
            if (!bAlready) {
                vBusinessWrites.push_back(MetaState::rawPut(
                    MetaState::cfMeta(), keySafeBlobGcFeature(),
                    MetaState::encodeSafeBlobGcFlagValue(true)));
            }
            // - 重复启用是幂等的：不改写键，返回当前状态（重放/重试不产生额外写入）。
            return fnSettle(true, "ok", "", {{"flag", "safe_blob_gc"},
                                             {"enabled", true},
                                             {"already_enabled", bAlready}});
        }
        if (strOp == cmd::kAdminEnableResumableUploadAssembly) {
            // - §6.3：装配所有权语义的复制边界。纯边界命令；只写
            // feature/resumable_upload_assembly = {"enabled":true}，不改任何会话或对象记录
            // - 边界之后的 claim/renew/complete_v3 才带 epoch，旧日志仍按旧语义重放。
            const bool bAlready = m_meta->resumableUploadAssemblyEnabled();
            if (!bAlready) {
                vBusinessWrites.push_back(MetaState::rawPut(
                    MetaState::cfMeta(), keyResumableUploadAssemblyFeature(),
                    MetaState::encodeResumableUploadAssemblyFlagValue(true)));
            }
            // - 重复启用是幂等的：不改写键，返回当前状态（重放/重试不产生额外写入）。
            return fnSettle(true, "ok", "",
                            {{"flag", "resumable_upload_assembly"},
                             {"enabled", true},
                             {"already_enabled", bAlready}});
        }
        if (strOp == cmd::kAdminEnableConversionCancelResolution) {
            // - 第三个标记（§9）：纯边界命令；只写 feature/conversion_cancel_resolution
            // = {"enabled":true}，不改任何任务记录（边界之后由其它 apply 分支按当前记录的
            // cancel_requested 裁决终态与租约回收）。
            const bool bAlready = m_meta->conversionCancelResolutionEnabled();
            if (!bAlready) {
                vBusinessWrites.push_back(MetaState::rawPut(
                    MetaState::cfMeta(), keyConversionCancelResolutionFeature(),
                    MetaState::encodeConversionCancelResolutionFlagValue(true)));
            }
            // - 重复启用是幂等的：不改写键，返回当前状态（重放/重试不产生额外写入）。
            return fnSettle(true, "ok", "",
                            {{"flag", "conversion_cancel_resolution"},
                             {"enabled", true},
                             {"already_enabled", bAlready}});
        }
        if (strOp == cmd::kEnableAdminResultV1) {
            // - §9 第 8 条：admin_result_v1 复制边界。启用本身是纯边界命令：只写
            // 标记（含边界时刻与不可改写的 prior_failures_recorded=false），不改任何业务记录。
            const MetaState::AdminResultFlag flag = m_meta->adminResultFlag();
            if (!flag.m_bEnabled) {
                // - 边界时刻取命令携带的 now_ms（apply 不读时钟）；重复启用不改写它，否则会
                // 把边界往后挪、假装"更晚的失败键也享有首结果保证"。
                vBusinessWrites.push_back(MetaState::rawPut(
                    MetaState::cfMeta(), keyAdminResultFeature(),
                    MetaState::encodeAdminResultFlagValue(true, i64NowMs)));
            }
            // - 历史缺口必须在激活响应与持久化标记里同时明确：边界之前的确定性失败与审计
            // 从未落盘，无法补造，旧失败键不享有首结果保证（§9 第 8 条）。
            return fnSettle(true, "ok", "",
                            {{"flag", "admin_result_v1"},
                             {"enabled", true},
                             {"activated_at_ms", flag.m_bEnabled ? flag.m_i64ActivatedAtMs
                                                                 : i64NowMs},
                             {"already_enabled", flag.m_bEnabled},
                             {"prior_failures_recorded", false},
                             {"history_gap", "prior_failures_unrecorded"}});
        }
        if (strOp == cmd::kEnableCredentialOrderV1 ||
            strOp == cmd::kAdminEnableCredentialOrderV1) {
            // - §7.1：纯复制边界命令；只写 feature/credential_order_v1
            // = {"enabled":true}，不改任何令牌或会话记录（存量凭据的顺序索引无法事后补造：
            // 它们的真实签发位置只有历史日志才知道，直接写一个"当前索引"会让全部存量凭据
            // 越过撤销水位）。边界之后由各创建路径的 apply 补索引。
            // - 启用前的影响评估走 credentialOrderImpactReport（只含数量，不含凭据），
            // 归入 GET /v1/admin/features 的 credential_order_v1.impact。
            const bool bAlready = credentialOrderEnabled();
            if (!bAlready) {
                vBusinessWrites.push_back(MetaState::rawPut(
                    MetaState::cfMeta(), keyCredentialOrderFeature(),
                    dumpJson({{"enabled", true}})));
            }
            // - 重复启用是幂等的：不改写键，返回当前状态（重放/重试不产生额外写入）。
            return fnSettle(true, "ok", "",
                            {{"flag", "credential_order_v1"},
                             {"enabled", true},
                             {"already_enabled", bAlready}});
        }
        const bool bAlready = m_meta->chunkRefIndexEnabled();
        if (!bAlready) {
            // - 显式携带当前的回填完成标志：启用只打开索引维护，绝不代为置位回填完成
            // （回填完成只由回填任务在完整对账后推进）。
            vBusinessWrites.push_back(MetaState::rawPut(
                MetaState::cfMeta(), keyChunkRefIndexFeature(),
                MetaState::encodeChunkRefIndexFlagValue(
                    true, m_meta->chunkRefIndexBackfillComplete())));
        }
        return fnSettle(true, "ok", "",
                        {{"flag", "chunkref_index"},
                         {"enabled", true},
                         {"backfill_complete", m_meta->chunkRefIndexBackfillComplete()},
                         {"already_enabled", bAlready}});
    } else {
        return haltApply(strOp, 0);
    }
}

// 管理记录保留期回收（§5.9.4 遗留）的 apply 分支
//
// - 这两条是内部维护命令：决策（该删哪些键）在 Leader 侧完成，apply 只做确定性复核与删除。
// - 因此 apply 不读时钟、不读本机快照边界、不扫描；所有判定输入都随命令携带，
// 各节点与重放得到同一结果。
namespace {
constexpr char kAdminReclaimKindAdminOp[] = "adminop";
constexpr char kAdminReclaimKindAdminAudit[] = "admin_audit";
}  // namespace

std::string DistributedEngine::adminReclaimSummaryJson(const std::string &strKind,
                                                       uint64_t u64Index,
                                                       const std::vector<std::string> &vDeletedIds,
                                                       const Json &jsEvidence) {
    // 留痕要有界：一条回收命令最多删 kAdminReclaimBatchMax 条
    //
    // - 因此不逐条写 id，而写"排序后的 id 材料摘要"。
    // - 它与边界/截断时刻一起，既能事后核对该批是否正是判据允许的集合，
    // 也不会让留痕族自己长成第二个待回收的大族。
    std::vector<std::string> vSorted = vDeletedIds;
    std::sort(vSorted.begin(), vSorted.end());
    std::string strMaterial;
    for (const std::string &strId : vSorted) {
        strMaterial += strId;
        strMaterial += '\n';
    }
    Json jsOut = {{"format", 1},
                  {"kind", strKind},
                  {"apply_index", u64Index},
                  {"deleted", static_cast<uint64_t>(vDeletedIds.size())},
                  {"deleted_ids_digest", sp::sha256Hex(strMaterial)}};
    for (const auto &[strKey, jsValue] : jsEvidence.items()) {
        jsOut[strKey] = jsValue;
    }
    return dumpJson(jsOut);
}

std::string DistributedEngine::applyReclaimAdminOp(uint64_t u64Index, const Json &js) {
    const uint64_t u64Boundary = js.value("boundary_index", uint64_t{0});
    const uint64_t u64Margin = js.value("safety_margin", uint64_t{0});
    if (!js.contains("admin_op_ids") || !js["admin_op_ids"].is_array()) {
        return applyResult(false, "invalid_request", "缺少 admin_op_ids", Json::object());
    }
    std::vector<std::string> vIds;
    for (const auto &jsId : js["admin_op_ids"]) {
        if (!jsId.is_string() || jsId.get<std::string>().empty()) {
            return applyResult(false, "invalid_request", "admin_op_ids 元素必须是非空字符串",
                               Json::object());
        }
        vIds.push_back(jsId.get<std::string>());
    }
    if (vIds.size() > kAdminReclaimBatchMax) {
        return applyResult(false, "invalid_request", "单条回收命令的条目数超过上限",
                           Json::object());
    }
    std::vector<MetaState::RawWrite> vWrites;
    std::vector<std::string> vDeleted;
    int64_t i64OldestCreatedMs = 0;
    int64_t i64NewestCreatedMs = 0;
    for (const std::string &strId : vIds) {
        const auto optRaw = m_meta->getAdminOpRecord(strId);
        if (!optRaw.has_value()) {
            continue;  // 记录已不存在（上一轮已删 / 重放）：幂等跳过
        }
        Json jsRecord;
        try {
            jsRecord = parseJsonStrict(*optRaw, "adminop");
        } catch (const std::exception &) {
            continue;  // 不可解析：保守保留，等人工核查
        }
        const uint64_t u64ApplyIndex = jsRecord.value("apply_index", uint64_t{0});
        if (u64ApplyIndex == 0) {
            continue;  // 升级前写入的记录没有 apply_index：没有边界依据，永不回收
        }
        // 与 Leader 侧同一判据的第二道复核：即使命令被伪造或过期
        //
        // - 这里也拒绝删除 "尚未被日志压缩越过"的记录；记录被重放重建后 apply_index 变大，
        // 旧的回收命令因此也删不掉它。
        if (u64Boundary <= u64Margin || u64ApplyIndex > u64Boundary - u64Margin) {
            continue;
        }
        vWrites.push_back(MetaState::rawDeleteAdminOp(strId));
        vDeleted.push_back(strId);
        const int64_t i64CreatedMs = jsRecord.value("created_at_ms", int64_t{0});
        if (i64CreatedMs > 0) {
            i64OldestCreatedMs = i64OldestCreatedMs == 0 ? i64CreatedMs
                                                         : std::min(i64OldestCreatedMs, i64CreatedMs);
            i64NewestCreatedMs = std::max(i64NewestCreatedMs, i64CreatedMs);
        }
    }
    if (!vDeleted.empty()) {
        vWrites.push_back(MetaState::rawPutAdminReclaimSummary(
            kAdminReclaimKindAdminOp, u64Index,
            adminReclaimSummaryJson(
                kAdminReclaimKindAdminOp, u64Index, vDeleted,
                Json{{"boundary_index", u64Boundary},
                     {"safety_margin", u64Margin},
                     {"now_ms", js.value("now_ms", int64_t{0})},
                     {"oldest_created_at_ms", i64OldestCreatedMs},
                     {"newest_created_at_ms", i64NewestCreatedMs}})));
    }
    if (!vWrites.empty() && !m_meta->applyBatch(vWrites)) {
        return applyStorageFailureResult("管理记录回收落盘失败");
    }
    return dumpJson({{"deleted", static_cast<uint64_t>(vDeleted.size())},
                     {"kept", static_cast<uint64_t>(vIds.size() - vDeleted.size())}});
}

std::string DistributedEngine::applyPruneAdminAudit(uint64_t u64Index, const Json &js) {
    const int64_t i64RetentionDays = js.value("retention_days", int64_t{0});
    if (i64RetentionDays <= 0) {
        // - 没有显式配置的保留期就不得删审计：0 表示"不回收"，绝不能被解释成"立即过期"。
        return applyResult(false, "invalid_request", "审计回收缺少显式保留期", Json::object());
    }
    const int64_t i64CutoffMs = js.value("cutoff_ms", int64_t{0});
    const int64_t i64NowMs = js.value("now_ms", int64_t{0});
    if (i64CutoffMs <= 0 || i64CutoffMs >= i64NowMs) {
        return applyResult(false, "invalid_request", "审计回收的截断时刻非法", Json::object());
    }
    // 截断时刻必须与保留期一致（允许 ±1 天的时钟/调用抖动）：只校验 cutoff < now 时
    //
    // - 一条携带"很久以前"截断时刻的命令能删掉保留期内的审计。
    // - 保留期本身不读配置；命令携带它就是让 apply 只做确定性复核。
    constexpr int64_t kDayMs = 86400000LL;
    const int64_t i64WindowMs = i64NowMs - i64CutoffMs;
    const int64_t i64ExpectedMs = i64RetentionDays * kDayMs;
    if (i64WindowMs > i64ExpectedMs + kDayMs || i64WindowMs < i64ExpectedMs - kDayMs) {
        return applyResult(false, "invalid_request", "审计回收的截断时刻与保留期不符",
                           Json::object());
    }
    if (!js.contains("admin_op_ids") || !js["admin_op_ids"].is_array()) {
        return applyResult(false, "invalid_request", "缺少 admin_op_ids", Json::object());
    }
    std::vector<std::string> vIds;
    for (const auto &jsId : js["admin_op_ids"]) {
        if (!jsId.is_string() || jsId.get<std::string>().empty()) {
            return applyResult(false, "invalid_request", "admin_op_ids 元素必须是非空字符串",
                               Json::object());
        }
        vIds.push_back(jsId.get<std::string>());
    }
    if (vIds.size() > kAdminReclaimBatchMax) {
        return applyResult(false, "invalid_request", "单条回收命令的条目数超过上限",
                           Json::object());
    }
    std::vector<MetaState::RawWrite> vWrites;
    std::vector<std::string> vDeleted;
    int64_t i64OldestAuditMs = 0;
    int64_t i64NewestAuditMs = 0;
    for (const std::string &strId : vIds) {
        const auto optRaw = m_meta->getAdminAuditRecord(strId);
        if (!optRaw.has_value()) {
            continue;  // 已删 / 重放：幂等跳过
        }
        Json jsRecord;
        try {
            jsRecord = parseJsonStrict(*optRaw, "admin_audit");
        } catch (const std::exception &) {
            continue;
        }
        // 身份核对：记录里的 admin_op_id 必须与要删的 id 一致（键与值不匹配就保留）
        //
        // - 审计键不被任何其它状态引用，因此"仍被引用"的检查就是这一条身份核对 +
        // 按精确键删除（本路径没有前缀删除入口，不会误伤同族其它记录）。
        if (jsRecord.value("admin_op_id", std::string()) != strId) {
            continue;
        }
        const int64_t i64AuditMs = jsRecord.value("now_ms", int64_t{0});
        if (i64AuditMs <= 0 || i64AuditMs > i64CutoffMs) {
            continue;  // 未过期或时间不可判定：保留
        }
        vWrites.push_back(MetaState::rawDeleteAdminAudit(strId));
        vDeleted.push_back(strId);
        i64OldestAuditMs =
            i64OldestAuditMs == 0 ? i64AuditMs : std::min(i64OldestAuditMs, i64AuditMs);
        i64NewestAuditMs = std::max(i64NewestAuditMs, i64AuditMs);
    }
    if (!vDeleted.empty()) {
        vWrites.push_back(MetaState::rawPutAdminReclaimSummary(
            kAdminReclaimKindAdminAudit, u64Index,
            adminReclaimSummaryJson(
                kAdminReclaimKindAdminAudit, u64Index, vDeleted,
                Json{{"cutoff_ms", i64CutoffMs},
                     {"retention_days", i64RetentionDays},
                     {"now_ms", i64NowMs},
                     {"oldest_audit_ms", i64OldestAuditMs},
                     {"newest_audit_ms", i64NewestAuditMs}})));
    }
    if (!vWrites.empty() && !m_meta->applyBatch(vWrites)) {
        return applyStorageFailureResult("审计回收落盘失败");
    }
    return dumpJson({{"deleted", static_cast<uint64_t>(vDeleted.size())},
                     {"kept", static_cast<uint64_t>(vIds.size() - vDeleted.size())}});
}

// - 是否存在除 strUserId 之外仍启用（未禁用）的管理员。仅用于 last-admin 保护的判定，
// 有界（管理员数量远小于会话/令牌规模）。
bool DistributedEngine::hasOtherEnabledAdmin(const std::string &strUserId) {
    const std::string strPrefix = std::string(kPrefixUser) + "name/";
    for (const std::string &strJson : m_meta->scanGeneric(MetaState::cfMeta(), strPrefix)) {
        const auto optUser = decodeWebUser(strJson);
        if (!optUser.has_value() || optUser->m_strUserId == strUserId) {
            continue;
        }
        if (optUser->m_bAdmin && !optUser->m_bDisabled) {
            return true;
        }
    }
    return false;
}

std::string DistributedEngine::applyRecordWebLoginFailure(const Json &jsCmd) {
    const std::string strUserId = stringOrEmpty(jsCmd, "user_id");
    const auto optRaw = m_meta->getGeneric(MetaState::cfMeta(), keyUser(strUserId));
    if (!optRaw.has_value()) {
        return applyResult(false, "unauthorized", "用户不存在", Json::object());
    }
    const auto optUser = decodeWebUser(*optRaw);
    if (!optUser.has_value()) {
        return applyResult(false, "unauthorized", "用户记录损坏", Json::object());
    }
    WebUserRecord record = *optUser;
    const int64_t i64Now = jsCmd.value("now_ms", int64_t{0});
    const int nMaxFailures = jsCmd.value("max_failures", 0);
    // 计数在 apply 内自增：Raft 串行化保证并发失败不丢更新
    //
    // - 也不依赖 Leader的陈旧读。
    // - 上次锁定已到期则重新起算；否则计数只增不减，锁定一到期再错一次就会立刻再锁，
    // 且"成功清零"之外再无清零点。
    if (record.i64LockedUntilMs > 0 && record.i64LockedUntilMs <= i64Now) {
        record.m_nFailedAttempts = 0;
        record.i64LockedUntilMs = 0;
    }
    record.m_nFailedAttempts += 1;
    if (nMaxFailures > 0 && record.m_nFailedAttempts >= nMaxFailures) {
        record.i64LockedUntilMs = i64Now + jsCmd.value("lock_seconds", int64_t{0}) * 1000;
    }
    const std::string strJson = encodeWebUser(record);
    if (!m_meta->applyBatch(
            {MetaState::rawPut(MetaState::cfMeta(), keyUser(strUserId), strJson),
             MetaState::rawPut(MetaState::cfMeta(), keyUserName(record.m_strUsernameNormalized),
                               strJson)})) {
        return applyStorageFailureResult("登录失败计数落盘失败");
    }
    return applyResult(true, "ok", "", Json::object());
}

std::string DistributedEngine::applyRecordWebLoginFailureV2(const Json &jsCmd) {
    // 统一失败路径：命令只带规范化用户名与 expected 身份/口令哈希摘要
    //
    // - 状态机按当前记录核验后决定计数或什么都不做。
    // - 任何"不匹配/已变更/已禁用/仍锁定/ 口令验证通过"都返回成功无操作
    // 调用方据此区分"路径一致"与"存储失败"。
    const std::string strUsername = stringOrEmpty(jsCmd, "username_normalized");
    const std::string strExpectedUserId = stringOrEmpty(jsCmd, "expected_user_id");
    const std::string strExpectedHash = stringOrEmpty(jsCmd, "expected_password_hash_digest");
    const bool bPasswordVerified = jsCmd.value("password_verified", false);
    const int64_t i64Now = jsCmd.value("now_ms", int64_t{0});
    const int nMaxFailures = jsCmd.value("max_failures", 0);
    if (strUsername.empty()) {
        return applyResult(true, "ok", "", Json::object());
    }
    const auto optRaw = m_meta->getGeneric(MetaState::cfMeta(), keyUserName(strUsername));
    if (!optRaw.has_value()) {
        return applyResult(true, "ok", "", Json::object());  // 未知用户：无操作
    }
    const auto optUser = decodeWebUser(*optRaw);
    if (!optUser.has_value()) {
        return applyStorageFailureResult("登录失败计数：用户记录损坏");
    }
    WebUserRecord record = *optUser;
    const bool bIdentityMatches =
        strExpectedUserId.empty() || strExpectedUserId == record.m_strUserId;
    const bool bHashMatches =
        strExpectedHash.empty() || strExpectedHash == sp::sha256Hex(record.m_strPasswordHash);
    const bool bStillLocked = record.i64LockedUntilMs > 0 && record.i64LockedUntilMs > i64Now;
    // - 口令验证通过说明失败原因是禁用/锁定之外的其它判定；此时不追加"口令错误"计数。
    if (!bIdentityMatches || !bHashMatches || record.m_bDisabled || bStillLocked ||
        bPasswordVerified) {
        return applyResult(true, "ok", "", Json::object());
    }
    // - 计数在 apply 内自增（Raft 串行化保证并发失败不丢更新）；上次锁定已到期则重新起算，
    // 否则计数只增不减、锁定一到期再错一次立刻再锁。规则与旧 op 保持一致。
    if (record.i64LockedUntilMs > 0 && record.i64LockedUntilMs <= i64Now) {
        record.m_nFailedAttempts = 0;
        record.i64LockedUntilMs = 0;
    }
    record.m_nFailedAttempts += 1;
    if (nMaxFailures > 0 && record.m_nFailedAttempts >= nMaxFailures) {
        record.i64LockedUntilMs = i64Now + jsCmd.value("lock_seconds", int64_t{0}) * 1000;
    }
    const std::string strJson = encodeWebUser(record);
    if (!m_meta->applyBatch(
            {MetaState::rawPut(MetaState::cfMeta(), keyUser(record.m_strUserId), strJson),
             MetaState::rawPut(MetaState::cfMeta(), keyUserName(record.m_strUsernameNormalized),
                               strJson)})) {
        return applyStorageFailureResult("登录失败计数落盘失败");
    }
    return applyResult(true, "ok", "", Json::object());
}

bool DistributedEngine::recordLoginFailure(const std::string &strUserId) {
    const int64_t i64Now = epochMsNow();
    // 命令只带上限/锁定时长与判定用时间戳：计数在 apply 内自增（原子）
    //
    // - 不再把 Leader 陈旧读出来的"新计数"写进状态机（否则并发失败丢更新、锁定可被绕过）。
    // - §8.3：提交失败必须 fail-closed（调用方据此让本次登录 503）。
    return commit(cmd::encodeRecordWebLoginFailure(
                      strUserId, m_config.m_nWebLoginMaxFailures,
                      m_config.m_nWebLoginLockSeconds, i64Now))
        .has_value();
}

bool DistributedEngine::submitLoginFailure(const std::string &strUsernameNormalized,
                                           const std::string &strUserId,
                                           const std::string &strHashDigest,
                                           bool bPasswordVerified,
                                           bool bLockCountingApplicable) {
    // - 测试缝：四类失败路径一致性的可观测量（提交次数）。状态机条件无操作时，只有提交
    // 次数能证明"没有省略 Raft 往返"。
    ++m_u64TestLoginFailureSubmits;
    const auto optV2 = commit(cmd::encodeRecordLoginFailureV2(
        strUsernameNormalized, epochMsNow(), strUserId, strHashDigest, bPasswordVerified,
        m_config.m_nWebLoginMaxFailures, m_config.m_nWebLoginLockSeconds));
    if (!optV2.has_value()) {
        return false;  // 多数派不可达：fail-closed（调用方 503）。
    }
    if (isClusterVersionRejection(*optV2)) {
        // 混跑窗口（还有成员未上报支持 cv=3）：新 op 一律不发（"未就绪不半启用"）
        //
        // - 回退旧命令。
        // - 旧命令只对"存在且启用未锁定"的用户计数，因此回退期间的行为与升级前逐字一致，
        // 不声称已消除时序差异；新语义要等全体成员支持后才生效。
        if (!bLockCountingApplicable || strUserId.empty()) {
            return true;
        }
        return recordLoginFailure(strUserId);
    }
    try {
        return parseJsonStrict(*optV2, "record_login_failure_v2").value("ok", false);
    } catch (const std::exception &) {
        return false;  // 结果不可解析：按未提交处理，调用方 503。
    }
}


// - 鉴权

EngineResult DistributedEngine::authenticate(const std::string &strToken, bool bRequireWrite) {
    // - 鉴权即令牌查表，属"需要最新结果"的读：先过 ReadIndex 屏障。每个 API 请求
    // 都先鉴权，因此这里一次屏障即可覆盖后续所有读路径（§6.1）。
    if (!ensureFreshRead()) {
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", "元数据未跟上 Leader，请重试"}}}}};
    }
    const std::string strDigest = sp::tokenDigest(strToken);
    const auto optRaw = m_meta->getToken(strDigest);
    if (!optRaw.has_value()) {
        return {401, {{"error", {{"code", "unauthorized"}, {"message", "令牌无效或已吊销"}}}}};
    }
    Json js;
    try {
        js = parseJsonStrict(*optRaw, "TokenRecord");
    } catch (const std::exception &) {
        return {401, {{"error", {{"code", "unauthorized"}, {"message", "令牌无效或已吊销"}}}}};
    }
    // 撤销判定（§5.9.2 + §7.1）
    //
    // - 单条 revoked 字段、项目级撤销水位与（启用后）Raft 顺序水位都在同一个判定函数里裁决，
    // 避免鉴权点各自解释水位
    // - revoked_at / issued_at / 到期时间只承担记录与展示，不再定义撤销的因果顺序。
    if (tokenCredentialRevoked(js)) {
        return {401, {{"error", {{"code", "unauthorized"}, {"message", "令牌无效或已吊销"}}}}};
    }
    const bool bCanWrite = js.value("can_write", 0) != 0;
    if (bRequireWrite && !bCanWrite) {
        return {403, {{"error", {{"code", "forbidden"}, {"message", "需要写权限令牌"}}}}};
    }
    return {200, {{"project_id", stringOrEmpty(js, "project_id")},
                   {"can_write", bCanWrite},
                   {"token_fingerprint", sp::shortFingerprint(strDigest)}}};
}

}  // namespace engine
}  // namespace sp
