/**
 * @file engine_admin_http.cpp
 * @brief 在线管理入口与账号/会话 HTTP 接口：Web 登录、会话、管理列表与变更。
 *
 * 约束：
 *   - 操作者与会话由网关从已解析的管理员会话传入，来源恒为 online。
 *   - 登录失败计数与超限判定在 apply 内原子完成，幂等且跨节点一致。
 *   - 响应只暴露标记状态，不含操作者、会话、令牌或任何摘要。
 */

#include "engine/distributed_engine.h"

#include <algorithm>
#include <chrono>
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
#include "engine/ai_worker_credential.h"
#include "engine/command.h"
#include "engine/engine_internal.h"
#include "engine/keycodec.h"
#include "engine/metastate.h"
#include "engine/webrecord.h"
#include "common/permissions.h"

namespace sp {
namespace engine {
// 账号与会话（docs/ui-username-password-auth-design.md §5.2）

namespace {

// 400/401/403/404/409/429/503 的标准错误体。
engine::EngineResult authError(int nStatus, const std::string &strCode,
                               const std::string &strMessage,
                               const Json &jsAudit = Json::object()) {
    Json jsError = {{"code", strCode}, {"message", strMessage}};
    if (!jsAudit.empty()) {
        // 只给审计用的上下文（§8.5）：网关取出后填 sp::Error::m_vAudit，绝不进响应体。
        jsError["audit"] = jsAudit;
    }
    return {nStatus, {{"error", jsError}}};
}

// 管理结果码 → HTTP 状态（定义在在线管理入口一节，项目切换的 apply 失败也复用）。
int adminErrorStatus(const std::string &strCode);

// 专用 AI Worker 会话的最小 200 形状：
//   - 固定 session_kind=ai_worker、scope=ai.execute；
//   - 只带 pin 定的用户/项目，permissions 显式为空、projects 为空（无通用项目权限）；
//   - can_write=true 仅用于让白名单路由通过写前置判断，实际权限仍由专用范围闸门与
//     引擎将来的 issuance/check 决定；
//   - 不返回普通会话的项目列表、CSRF 或任何令牌/摘要原文，也不触发 last_seen 续期。
Json aiWorkerSessionJson(const ai::AiWorkerCredentialSnapshot &snapshot,
                         const std::string &strSessionDigest) {
    return Json{
        {"user_id", snapshot.m_strUserId},
        {"username", std::string()},
        {"display_name", std::string()},
        {"admin", false},
        {"project_id", snapshot.m_strProjectId},
        {"can_write", true},
        {"permissions", Json::array()},
        {"session_kind", snapshot.m_strSessionKind},
        {"scope", snapshot.m_strScope},
        {"csrf_digest", std::string()},
        {"expires_at",
         formatRfc3339(
             TimePoint(std::chrono::milliseconds(snapshot.m_i64ExpiresAtMs)))},
        {"projects", Json::array()},
        {"session_fingerprint", sp::shortFingerprint(strSessionDigest)}};
}

}  // namespace

EngineResult DistributedEngine::webLogin(const std::string &strUsername,
                                          const std::string &strPassword,
                                          const std::string &strClient,
                                          const std::string &strClientIp) {
    // strClientIp 由接入层解析（对端可信时取 X-Forwarded-For），下面按 §8.3 双维度计数。
    if (!sp::argon2Available()) {
        // §3.4：Argon2 缺失时账号登录整体不可用；必须可观测（告警一次 + 指标），
        // 否则只会表现为"登录每次都 503"。
        Metrics::instance().increment("sp_auth_argon2_unavailable_total");
        static bool bWarnedArgon2Unavailable = false;
        if (!bWarnedArgon2Unavailable) {
            bWarnedArgon2Unavailable = true;
            logWarn("auth.argon2_unavailable", {});
        }
        return authError(503, "service_unavailable", "服务端未编译 Argon2id，账号登录不可用");
    }
    // 会话创建属需要最新结果的读 + 写：先过线性一致屏障，避免在陈旧状态机上
    // 读不到刚创建的用户（§6.1）。
    if (!ensureFreshRead()) {
        return authError(503, "service_unavailable", "元数据未跟上 Leader，请重试");
    }
    const std::string strNormalized = normalizeUsername(strUsername);
    // 限流（§8.3）：按客户端 IP 与规范化用户名双维度计数，任一维度达上限即 429。
    // 先检查再记账；超限的未认证请求在任何 Raft 写入之前就被拒掉。
    const auto bRateLimited = [&](const std::string &strDimension,
                                  const std::string &strSubject) {
        if (strSubject.empty()) {
            return false;
        }
        const auto optAttempt = m_meta->getGeneric(MetaState::cfMeta(),
                                                   keyLoginAttempt(strDimension, strSubject));
        if (!optAttempt.has_value()) {
            return false;
        }
        try {
            const Json js = parseJsonStrict(*optAttempt, "LoginAttemptRecord");
            const int64_t i64WindowStart = js.value("window_start_ms", int64_t{0});
            const int nCount = js.value("count", 0);
            return epochMsNow() - i64WindowStart < 60000 &&
                   nCount >= m_config.m_nWebLoginRateLimit;
        } catch (const std::exception &) {
            return false;
        }
    };
    const bool bLimitedByName = bRateLimited("username", strNormalized);
    const bool bLimitedByIp = bRateLimited("ip", strClientIp);
    if (bLimitedByName || bLimitedByIp) {
        // dimension 只进审计（§8.5），不进响应体。
        return authError(429, "rate_limited", "登录尝试过于频繁，请稍后再试",
                         {{"reason", "rate_limited"},
                          {"dimension", bLimitedByName ? "username" : "ip"}});
    }
    // 记录本次尝试（§8.3 双维度）
    //
    // - 计数与超限判定都在 apply 内原子完成：Leader 侧上面的先检查只是省一次写入的快路径，
    // 不能作为限流依据（并发请求会全部落在同一次递增之前而一起通过）。
    const auto applyAttempt = [&](const std::string &strDimension,
                                  const std::string &strSubject) -> std::string {
        const auto optRecord = commit(cmd::encodeRecordLoginAttempt(
            strDimension, strSubject, epochMsNow(), m_config.m_nWebLoginRateLimit));
        if (!optRecord.has_value()) {
            return "database_unavailable";
        }
        try {
            const Json js = parseJsonStrict(*optRecord, "record_login_attempt");
            if (js.value("ok", false)) {
                return std::string();
            }
            return js.value("code", "database_unavailable");
        } catch (const std::exception &) {
            return "database_unavailable";
        }
    };
    if (const std::string strAttemptCode = applyAttempt("username", strNormalized);
        !strAttemptCode.empty()) {
        if (strAttemptCode == "rate_limited") {
            return authError(429, "rate_limited", "登录尝试过于频繁，请稍后再试",
                             {{"reason", "rate_limited"}, {"dimension", "username"}});
        }
        return authError(503, "service_unavailable", "登录状态未提交，请重试");
    }
    if (!strClientIp.empty()) {
        if (const std::string strAttemptCode = applyAttempt("ip", strClientIp);
            !strAttemptCode.empty()) {
            if (strAttemptCode == "rate_limited") {
                return authError(429, "rate_limited", "登录尝试过于频繁，请稍后再试",
                                 {{"reason", "rate_limited"}, {"dimension", "ip"}});
            }
            return authError(503, "service_unavailable", "登录状态未提交，请重试");
        }
    }

    const auto optUser = loadUserByName(strNormalized);
    // - 无论用户是否存在都在有效参数下完成一次 Argon2id 验证：dummy PHC 使用与策略相同
    // 的 m/t/p 与合法编码长度，走完整 KDF 后必然失败，不用"快速解析失败"当替身（§3.1）。
    static const std::string strDummy =
        "$argon2id$v=19$m=65536,t=3,p=1$AAAAAAAAAAAAAAAAAAAAAA$"
        "0AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA";
    const std::string strHash = optUser.has_value() ? optUser->m_strPasswordHash : strDummy;
    const bool bPasswordOk = sp::passwordVerify(strHash, strPassword);
    const int64_t i64LoginNowMs = epochMsNow();
    const bool bLocked = optUser.has_value() && optUser->i64LockedUntilMs > i64LoginNowMs;
    const bool bOk = optUser.has_value() && bPasswordOk && !optUser->m_bDisabled && !bLocked;
    if (!bOk) {
        // §3.1：未知用户、口令错误、禁用、锁定共用同一条工作路径
        //
        // - 一次可执行的 Argon2id 验证之后都提交一次失败结果命令；未知/禁用/锁定在 apply
        // 内是无操作
        // - 但 Raft 往返不能省（省略会让响应耗时可枚举用户）。
        // - 提交失败必须 fail-closed：宁可 503。
        const std::string strUserId = optUser.has_value() ? optUser->m_strUserId : std::string();
        const std::string strHashDigest =
            optUser.has_value() ? sp::sha256Hex(optUser->m_strPasswordHash) : std::string();
        const bool bLockCountingApplicable =
            optUser.has_value() && !optUser->m_bDisabled && !bLocked && !bPasswordOk;
        if (!submitLoginFailure(strNormalized, strUserId, strHashDigest, bPasswordOk,
                                bLockCountingApplicable)) {
            return authError(503, "service_unavailable", "登录失败计数未提交，请重试");
        }
        // - 失败原因只进审计（§8.5）：响应体对锁定/禁用/口令错误保持完全一致，
        // 原因码经 error.audit 交给网关，不泄漏给客户端。
        std::string strReason = "bad_credentials";
        if (optUser.has_value() && bLocked) {
            strReason = "locked";
        } else if (optUser.has_value() && optUser->m_bDisabled) {
            strReason = "disabled";
        }
        engine::EngineResult resError =
            authError(401, "invalid_credentials", "用户名或密码错误",
                      {{"reason", strReason}});
        // - §4.1/§8：锁定与不存在的用户必须完全不可区分；不附 Retry-After，
        // 也不泄漏剩余锁定时间（曾按存在且锁定的用户单独附 Retry-After，见已知差异）。
        return resError;
    }
    // - §3.3：登录成功且哈希参数低于当前策略时重新哈希写回（best-effort：失败不影响本次
    // 登录，但必须有指标/日志，否则"调高 Argon2 参数后旧哈希永远不升级"且无人察觉）。
    if (sp::passwordNeedsRehash(strHash)) {
        const std::string strNewHash = sp::passwordHash(strPassword);
        if (!strNewHash.empty()) {
            const auto optApplied = commit(cmd::encodeUpdateWebPasswordHash(
                optUser->m_strUserId, strNewHash, strHash));
            bool bRehashed = false;
            if (optApplied.has_value()) {
                try {
                    bRehashed = parseJsonStrict(*optApplied, "update_web_password_hash")
                                    .value("ok", false);
                } catch (const std::exception &) {
                    bRehashed = false;
                }
            }
            if (bRehashed) {
                Metrics::instance().increment("sp_auth_password_rehashed_total");
            } else {
                Json jsFields;
                jsFields["user_id"] = optUser->m_strUserId;
                logWarn("auth.password_rehash_failed", jsFields);
            }
        }
    }


    const std::string strSessionPlain = sp::randomSessionToken();
    const std::string strSessionDigest = sp::tokenDigest(strSessionPlain);
    const std::string strCsrfPlain = sp::randomCsrfToken();
    const std::string strCsrfDigest = sp::tokenDigest(strCsrfPlain);
    // - 会话时间戳由 Leader 取值后写入命令；apply 只读取，不读本机时钟。
    //
    // - 期限按会话类别分开表达（docs/ui-username-password-auth-design.md §3.4）：
    //   浏览器会话写"创建时刻 + WEB_SESSION_ABSOLUTE_SECONDS"的绝对期限，并同时受
    //   WEB_SESSION_IDLE_SECONDS 闲置期限约束；程序会话写"创建时刻 +
    //   WEB_PROGRAM_SESSION_SECONDS"。
    // - 服务端以这里的记录为权威，Cookie 的 Max-Age 只是浏览器侧提示，两者不可互相替代。
    const int64_t i64CreatedAtMs = epochMsNow();
    const int64_t i64ExpiresAtMs =
        i64CreatedAtMs +
        static_cast<int64_t>(strClient == "browser" ? m_config.m_nWebSessionAbsoluteSeconds
                                                    : m_config.m_nWebProgramSessionSeconds) *
            1000;
    // - §8.3：清零失败计数必须在建立会话之前完成
    // 限流窗口记录与用户记录里的连续失败计数/锁定截止时间由一条原子命令（一个WriteBatch）清理
    // 清理未成功提交即返回 503
    //
    // - 绝不出现"会话已建立而旧限流窗口与失败计数残留"的状态（残留会让锁定到期后一次输错即再锁，
    // 且计数只增不减）。
    // - 这与本函数里失败计数自增的 fail-closed 策略一致：登录状态没落定就不发会话。
    // - clear_login_state 落地前这里是两条 commit 且返回值被忽略，清理失败会被静默吞掉。
    const auto optClear =
        commit(cmd::encodeClearLoginState("username", strNormalized, optUser->m_strUserId));
    bool bCleared = false;
    if (optClear.has_value()) {
        try {
            bCleared = parseJsonStrict(*optClear, "clear_login_state").value("ok", false);
        } catch (const std::exception &) {
            bCleared = false;
        }
    }
    if (!bCleared) {
        Metrics::instance().increment("sp_auth_login_state_clear_failed_total");
        logWarn("auth.login_state_clear_failed",
                {{"user_id", optUser->m_strUserId},
                 {"reason", optClear.has_value() ? "apply_rejected" : "commit_unavailable"}});
        return authError(503, "service_unavailable", "登录状态未提交，请重试");
    }
    const auto optCreate = commit(cmd::encodeCreateWebSession(
        strSessionDigest, optUser->m_strUserId, "", strClient, "metadata,transfer",
        i64CreatedAtMs, i64ExpiresAtMs, strCsrfDigest));
    if (!optCreate.has_value()) {
        return authError(503, "service_unavailable", "会话未提交，请重试");
    }

    WebSessionRecord record;
    record.m_strUserId = optUser->m_strUserId;
    record.m_strKind = strClient;
    record.m_strScope = "metadata,transfer";
    record.i64AbsoluteExpiresMs = i64ExpiresAtMs;
    Json jsSession = webSessionJson(record, *optUser);
    Json jsOut = {{"user",
                   {{"id", optUser->m_strUserId},
                    {"username", optUser->m_strUsername},
                    {"display_name", optUser->m_strDisplayName},
                    {"admin", optUser->m_bAdmin}}},
                  {"projects", jsSession["projects"]},
                  {"current_project_id", nullptr},
                  {"csrf_token", strCsrfPlain},
                  {"expires_at", jsSession["expires_at"]},
                  {"session_token", strSessionPlain}};
    return {200, jsOut};
}

EngineResult DistributedEngine::webSession(const std::string &strSessionDigest,
                                           const std::string &strProjectId, bool bTouch) {
    if (!ensureFreshRead()) {
        return authError(503, "service_unavailable", "元数据未跟上 Leader，请重试");
    }
    const int64_t i64Now = epochMsNow();
    // 专用 AI Worker 凭据优先于普通会话读取：
    //   - kAbsent 才继续普通 web-session（普通用户与既有隔离路径不变）；
    //   - 已识别键的任何失败都是终态，绝不回落到普通会话/旧令牌；
    //   - kValid 直接返回最小专用形状，不写 last_seen、不续期、不建通用项目权限。
    const ai::AiWorkerCredentialResolution workerCredential =
        ai::resolveAiWorkerCredential(*m_meta, strSessionDigest, i64Now);
    if (workerCredential.m_eStatus == ai::AiWorkerCredentialStatus::kValid) {
        if (!strProjectId.empty()) {
            return authError(403, "forbidden", "专用会话不接受请求项目覆盖");
        }
        return {200, aiWorkerSessionJson(workerCredential.m_snapshot, strSessionDigest)};
    }
    if (workerCredential.m_eStatus == ai::AiWorkerCredentialStatus::kDenied) {
        if (workerCredential.m_strCode == ai::kAiWorkerCredentialCodeStorageError) {
            return authError(503, "service_unavailable", "会话元数据读取失败，请重试");
        }
        // 终态 generic 403：损坏/撤销/账户不符统一，不泄露具体状态。
        return authError(403, "forbidden", "专用会话无效");
    }
    // no-touch 调用方（CV45 原子激活）必须区分缺键与真实读取失败；普通续期路径保持
    // 既有语义：读取异常上抛，缺键/损坏按 401。
    std::optional<WebSessionRecord> optSession;
    try {
        const auto optRaw =
            m_meta->getGeneric(MetaState::cfMeta(), keyWebSession(strSessionDigest));
        if (!optRaw.has_value()) {
            return authError(401, "unauthorized", "会话无效");
        }
        optSession = decodeWebSession(*optRaw);
    } catch (const std::exception &) {
        if (!bTouch) {
            return authError(503, "service_unavailable", "会话元数据读取失败，请重试");
        }
        throw;
    }
    if (!optSession.has_value()) {
        if (!bTouch) {
            return authError(503, "service_unavailable", "会话记录损坏，请重试");
        }
        return authError(401, "unauthorized", "会话无效");
    }
    // - 已移除的客户端会话类别不能获得浏览器或程序会话权限。
    if (optSession->m_strKind != "browser" && optSession->m_strKind != "program") {
        return authError(401, "unauthorized", "会话无效");
    }
    // 撤销判定（§5.9.2 + §7.1）单独 revoked 字段、用户会话撤销水位与（启用后）Raft
    // 顺序水位在同一判定里裁决
    //
    // - 禁用用户在同一批次推进水位，故禁用后既有会话立即失效；created_at 只用于 TTL/展示，
    // 不再定义撤销顺序。；绝不扫描无界会话集。
    if (sessionCredentialRevoked(*optSession)) {
        return authError(401, "unauthorized", "会话无效");
    }
    // - 浏览器与程序会话都受绝对/闲置期限约束（部署契约 30 分钟闲置、8 小时绝对）。
    //   存量浏览器会话 absolute_expires_ms=0 时按 created_at + 配置租期补界；
    //   缺创建时间等证据不足的情况一律按已过期处理（fail closed）。
    // - 时间来自本次请求的 i64Now；apply 的 touch 只按命令携带的 now 推进 last_seen，
    //   不读本机配置，因此这里不做跨节点配置相关的复制裁决。
    std::string strExpiryReason;
    if (webSessionExpired(*optSession, i64Now, strExpiryReason)) {
        // - 过期类型只进审计（§8.5）：客户端只需知道"请重新登录"。
        return authError(401, "session_expired", "会话已过期，请重新登录",
                         {{"reason", "session_expired"}, {"expiry", strExpiryReason}});
    }
    const auto optUser = loadUserById(optSession->m_strUserId);
    if (!optUser.has_value() || optUser->m_bDisabled) {
        return authError(401, "unauthorized", "会话无效");
    }
    // 按需刷新 last_seen_at（apply 内按 60 秒阈值判断
    //
    // - 避免写放大）。
    // - 刷新也是会话存活证据的一部分：提交失败不能被吞掉后继续返回 200，
    // 否则活跃会话会在旧last_seen_at 上被 GC，客户端却完全不知道续期没有落盘。
    if (bTouch) {
        const auto optTouch = commit(cmd::encodeTouchWebSession(strSessionDigest, i64Now));
        if (!optTouch.has_value()) {
            return authError(503, "service_unavailable", "会话续期未提交，请重试");
        }
        try {
            const Json jsTouch = parseJsonStrict(*optTouch, "touch_web_session 结果");
            if (!jsTouch.value("ok", false)) {
                const std::string strTouchCode = stringOrEmpty(jsTouch, "code");
                if (strTouchCode == "unauthorized") {
                    return authError(401, "unauthorized", "会话无效");
                }
                return authError(503, "service_unavailable", "会话续期失败，请重试");
            }
        } catch (const std::exception &) {
            return authError(503, "service_unavailable", "会话续期结果不可解析，请重试");
        }
    }
    WebSessionRecord record = *optSession;
    if (!strProjectId.empty()) {
        // - 请求项目只影响本次授权视图，不修改会话，避免跨标签页项目切换串任务。
        if (record.m_strKind != "browser") {
            return authError(403, "forbidden", "仅浏览器会话可指定请求项目");
        }
        record.m_strProjectId = strProjectId;
    }
    Json jsSession = webSessionJson(record, *optUser);
    if (!strProjectId.empty() && jsSession.value("project_id", "") != strProjectId) {
        return authError(404, "not_found", "对象不存在");
    }
    jsSession["session_fingerprint"] = sp::shortFingerprint(strSessionDigest);
    return {200, jsSession};
}

EngineResult DistributedEngine::webSelectProject(const std::string &strSessionDigest,
                                                 const std::string &strProjectId) {
    if (!ensureFreshRead()) {
        return authError(503, "service_unavailable", "元数据未跟上 Leader，请重试");
    }
    const auto optRaw = m_meta->getGeneric(MetaState::cfMeta(), keyWebSession(strSessionDigest));
    if (!optRaw.has_value()) {
        return authError(401, "unauthorized", "会话无效");
    }
    const auto optSession = decodeWebSession(*optRaw);
    if (!optSession.has_value()) {
        return authError(401, "unauthorized", "会话无效");
    }
    // - 与 webSession/verifyAdminOperator 同一判定：切换项目同样是会话鉴权入口，撤销水位
    // （含启用后的顺序水位）在这里也必须生效，否则被撤销的会话还能读到项目视图。
    if (sessionCredentialRevoked(*optSession)) {
        return authError(401, "unauthorized", "会话无效");
    }
    // - 切换项目也是会话鉴权入口：与 webSession 同一时间租期判定，过期会话不得续命。
    std::string strExpiryReason;
    if (webSessionExpired(*optSession, epochMsNow(), strExpiryReason)) {
        return authError(401, "session_expired", "会话已过期，请重新登录",
                         {{"reason", "session_expired"}, {"expiry", strExpiryReason}});
    }
    // - 项目必须真实存在：管理员没有逐项目授权键，只做授权检查会让不存在的项目被选中，
    //   下一次读取时 project_id 又变回空（实测复现）。与无授权统一 404，不泄漏存在性。
    // - 读取失败（本节点读不到）不是"不存在"：fail closed 返回可重试的 503，绝不把
    //   I/O 故障当成项目缺失后放行或误报 404。
    bool bProjectExists = false;
    try {
        bProjectExists = m_meta->getProjectRecord(strProjectId).has_value();
    } catch (const std::exception &) {
        return authError(503, "service_unavailable", "项目元数据读取失败，请重试");
    }
    if (!bProjectExists) {
        return authError(404, "not_found", "对象不存在");
    }
    const auto optGrant = m_meta->getGeneric(
        MetaState::cfMeta(), keyUserProject(optSession->m_strUserId, strProjectId));
    const auto optSelectingUser = loadUserById(optSession->m_strUserId);
    if (!optGrant.has_value() && !(optSelectingUser.has_value() && optSelectingUser->m_bAdmin)) {
        // - 无授权统一 404，不泄漏项目存在性（§4.3）。
        return authError(404, "not_found", "对象不存在");
    }
    const auto optProject = optGrant.has_value() ? decodeUserProject(*optGrant) : std::optional<WebUserProjectRecord>();
    const auto optSelect = commit(cmd::encodeSelectWebProjectV2(strSessionDigest, strProjectId));
    if (!optSelect.has_value()) {
        return authError(503, "service_unavailable", "切换项目未提交，请重试");
    }
    // - cv39 命令在 apply 内还会基于复制状态复核项目存在性；预检与 apply 之间项目被
    //   删除时返回 not_found，必须映射为 404，不能被当成 200 静默接受。其它提交失败
    //   同样按统一结果码映射。
    try {
        const Json jsSelect = parseJsonStrict(*optSelect, "select_web_project 结果");
        if (!jsSelect.value("ok", false)) {
            const std::string strCode = jsSelect.value("code", std::string("internal_error"));
            return authError(adminErrorStatus(strCode), strCode,
                             jsSelect.value("message", std::string("切换项目失败")));
        }
    } catch (const std::exception &) {
        return authError(503, "service_unavailable", "切换项目结果不可解析，请重试");
    }
    const auto optUser = loadUserById(optSession->m_strUserId);
    Json jsProjects = Json::array();
    if (optUser.has_value()) {
        WebSessionRecord record = *optSession;
        record.m_strProjectId = strProjectId;
        jsProjects = webSessionJson(record, *optUser)["projects"];
    }
    return {200, {{"current_project_id", strProjectId},
                  {"can_write", (optUser.has_value() && optUser->m_bAdmin) || (optProject.has_value() && projectPermissions(optProject->m_jsPermissions, optProject->m_bCanWrite).size() > 1)},
                  {"projects", jsProjects}}};
}

EngineResult DistributedEngine::webRenewCsrf(const std::string &strSessionDigest,
                                            const std::string &strCsrfDigest) {
    // - §5.2：Leader 不可用或元数据未追上 Leader 时必须 503，而不是在陈旧元数据上
    // 完成 CSRF 轮换（与 login/session/project 一致）。
    if (!ensureFreshRead()) {
        return authError(503, "service_unavailable", "元数据未跟上 Leader，请重试");
    }
    const auto optRenew = commit(cmd::encodeRenewWebCsrf(strSessionDigest, strCsrfDigest));
    if (!optRenew.has_value()) {
        return authError(503, "service_unavailable", "会话更新未提交，请重试");
    }
    return {200, Json::object()};
}

EngineResult DistributedEngine::webLogout(const std::string &strSessionDigest) {
    // - §5.2：登出同样要求元数据已追上 Leader，避免在陈旧视图上完成撤销。
    if (!ensureFreshRead()) {
        return authError(503, "service_unavailable", "元数据未跟上 Leader，请重试");
    }
    const auto optRevoke = commit(cmd::encodeRevokeWebSession(strSessionDigest));
    if (!optRevoke.has_value()) {
        return authError(503, "service_unavailable", "登出未提交，请重试");
    }
    return {204, Json::object()};
}

// 在线管理入口
//
// - 网关把已解析的管理员会话（operator_user_id + session_digest）与按（作用域,
// 幂等键）派生的admin_op_id 传入；来源恒为 online（makeOnlineAdminEnvelope 内部固定），
// 时间戳由本节点（受信入口）取本机时钟填入。
// - 命令经 Raft 提交，apply 内完成权限复核、adminop/ 去重与 admin_audit/ 审计。
// - 明文令牌/口令不进命令：令牌只复制 SHA-256 摘要，口令在本节点哈希（盐 = admin_op_id），
// 因此同键重试得到同一命令指纹。

namespace {

// - 管理命令错误码 → HTTP 状态码。apply 的确定性业务失败与提交侧门控都在此收敛，
// 客户端只需按状态码/码判断（与既有错误格式一致）。
int adminErrorStatus(const std::string &strCode) {
    if (strCode == "invalid_request") {
        return 400;
    }
    if (strCode == "unauthorized") {
        return 401;
    }
    if (strCode == "forbidden") {
        return 403;
    }
    if (strCode == "not_found") {
        return 404;
    }
    if (strCode == "username_exists" || strCode == "idempotency_conflict" ||
        strCode == "invalid_state" || strCode == "cannot_disable_last_admin" ||
        strCode == "version_conflict") {
        return 409;
    }
    // - 多数派不可达 / 命令版本门控 / 落盘失败：集群侧问题，客户端可退避重试。
    if (strCode == "database_unavailable" || strCode == "cluster_version_too_old") {
        return 503;
    }
    // - 未登记码按内部错误处理（绝不静默 200）；同时保留原始 code 供定位。
    return 500;
}

// - apply 结果 JSON（{"ok","code","message","response"}）→ EngineResult。
// - nCreateStatus 为成功时的状态码（创建类 201，其余 200）。
EngineResult adminApplyToResult(const Json &jsApply, int nCreateStatus) {
    if (jsApply.value("ok", false)) {
        EngineResult resOut;
        resOut.m_nStatus = nCreateStatus;
        resOut.m_jsBody = jsApply.value("response", Json::object());
        return resOut;
    }
    const std::string strCode = jsApply.value("code", std::string("internal_error"));
    const std::string strMessage = jsApply.value("message", std::string("管理操作失败"));
    return {adminErrorStatus(strCode), {{"error", {{"code", strCode}, {"message", strMessage}}}}};
}

}  // namespace

EngineResult DistributedEngine::adminListProjects(int nLimit, const std::string &strCursor) {
    if (!ensureFreshRead()) {
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", "元数据未跟上 Leader，请重试"}}}}};
    }
    std::string strAfter;
    if (!strCursor.empty() && !base64UrlDecode(strCursor, strAfter)) {
        return {400, {{"error", {{"code", "invalid_request"}, {"message", "cursor 不合法"}}}}};
    }
    // 键 project/<seg(id)>：键序即编码后 id 的字典序
    //
    // - 取键取值后按 id 归一排序，保证游标语义稳定（不依赖段编码的字节序与 id的自然序一致
    // 极端情况下长度前缀会让两者不同，排序一次即可消除歧义）。
    std::vector<std::pair<std::string, std::string>> vPairs;
    std::string strAfterScan;
    bool bScanDone = false;
    size_t nScanned = 0;
    while (!bScanDone) {
        const MetaState::ScanPage page = m_meta->scanGenericWithKeysFrom(
            MetaState::cfMeta(), std::string(kPrefixProject), strAfterScan, 256);
        if (page.m_bError) {
            return {503, {{"error", {{"code", "database_unavailable"},
                                     {"message", "项目列表读取不完整，请重试"}}}}};
        }
        for (const auto &entry : page.m_vEntries) {
            strAfterScan = entry.m_strKey;
            if (++nScanned > kMaxAdminListScanEntries) {
                return {503, {{"error", {{"code", "resource_limit"},
                                         {"message", "项目列表规模超过单次查询上限"}}}}};
            }
            try {
                const Json js = parseJsonStrict(entry.m_strValue, "project");
                const std::string strId = js.value("project_id", std::string());
                if (!strId.empty()) {
                    vPairs.emplace_back(strId, dumpJson({{"project_id", strId},
                                                         {"name", js.value("project_name", "")}}));
                }
            } catch (const std::exception &) {
                continue;
            }
        }
        if (!page.m_bTruncated || page.m_vEntries.empty()) {
            bScanDone = true;
        }
    }
    std::sort(vPairs.begin(), vPairs.end(),
              [](const auto &left, const auto &right) { return left.first < right.first; });
    Json jsItems = Json::array();
    std::string strLastId;
    bool bHasMore = false;
    for (const auto &[strId, strJson] : vPairs) {
        if (!strAfter.empty() && strId <= strAfter) {
            continue;
        }
        if (static_cast<int>(jsItems.size()) >= nLimit) {
            bHasMore = true;
            break;
        }
        jsItems.push_back(parseJsonStrict(strJson, "project-item"));
        strLastId = strId;
    }
    Json jsNext = nullptr;
    if (bHasMore && !strLastId.empty()) {
        jsNext = base64UrlEncode(strLastId);
    }
    return {200, {{"items", jsItems}, {"next_cursor", jsNext}}};
}

EngineResult DistributedEngine::adminListTokens(const std::string &strProjectId, int nLimit,
                                                const std::string &strCursor) {
    if (!ensureFreshRead()) {
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", "元数据未跟上 Leader，请重试"}}}}};
    }
    if (strProjectId.empty()) {
        return {400, {{"error", {{"code", "invalid_request"}, {"message", "缺少 project_id"}}}}};
    }
    std::string strAfter;
    if (!strCursor.empty() && !base64UrlDecode(strCursor, strAfter)) {
        return {400, {{"error", {{"code", "invalid_request"}, {"message", "cursor 不合法"}}}}};
    }
    std::vector<std::pair<std::string, std::string>> vPairs;
    std::string strAfterScan;
    bool bScanDone = false;
    size_t nScanned = 0;
    while (!bScanDone) {
        const MetaState::ScanPage page = m_meta->scanGenericWithKeysFrom(
            MetaState::cfMeta(), std::string(kPrefixToken), strAfterScan, 256);
        if (page.m_bError) {
            return {503, {{"error", {{"code", "database_unavailable"},
                                     {"message", "令牌列表读取不完整，请重试"}}}}};
        }
        for (const auto &entry : page.m_vEntries) {
            strAfterScan = entry.m_strKey;
            if (++nScanned > kMaxAdminListScanEntries) {
                return {503, {{"error", {{"code", "resource_limit"},
                                         {"message", "令牌列表规模超过单次查询上限"}}}}};
            }
            // - 键 token/<len>:<digest>；取回 digest 作为分页游标与 item 标识。
            const std::string strKey = entry.m_strKey;
            const size_t nColon = strKey.find(':');
            if (nColon == std::string::npos) {
                continue;
            }
            const std::string strDigest = strKey.substr(nColon + 1);
            try {
                const Json js = parseJsonStrict(entry.m_strValue, "token");
                if (js.value("project_id", std::string()) != strProjectId) {
                    continue;
                }
                const bool bRevoked = js.contains("revoked_at") && !js["revoked_at"].is_null();
                vPairs.emplace_back(
                    strDigest,
                    dumpJson({{"digest", strDigest},
                              {"project_id", strProjectId},
                              {"can_write", js.value("can_write", 0) != 0},
                              {"issued_at_ms", js.value("issued_at", int64_t{0})},
                              {"revoked", bRevoked}}));
            } catch (const std::exception &) {
                continue;
            }
        }
        if (!page.m_bTruncated || page.m_vEntries.empty()) {
            bScanDone = true;
        }
    }
    std::sort(vPairs.begin(), vPairs.end(),
              [](const auto &left, const auto &right) { return left.first < right.first; });
    Json jsItems = Json::array();
    std::string strLastId;
    bool bHasMore = false;
    for (const auto &[strId, strJson] : vPairs) {
        if (!strAfter.empty() && strId <= strAfter) {
            continue;
        }
        if (static_cast<int>(jsItems.size()) >= nLimit) {
            bHasMore = true;
            break;
        }
        jsItems.push_back(parseJsonStrict(strJson, "token-item"));
        strLastId = strId;
    }
    Json jsNext = nullptr;
    if (bHasMore && !strLastId.empty()) {
        jsNext = base64UrlEncode(strLastId);
    }
    return {200, {{"items", jsItems}, {"next_cursor", jsNext}}};
}

EngineResult DistributedEngine::adminListUsers(int nLimit, const std::string &strCursor) {
    if (!ensureFreshRead()) {
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", "元数据未跟上 Leader，请重试"}}}}};
    }
    std::string strAfter;
    if (!strCursor.empty() && !base64UrlDecode(strCursor, strAfter)) {
        return {400, {{"error", {{"code", "invalid_request"}, {"message", "cursor 不合法"}}}}};
    }
    // - user/name/<normalized> 每用户一条（与 bootstrap-list-users 同源，避免与
    // user/id/、user/project/ 前缀重叠）；不返回口令哈希等敏感字段。
    const std::string strPrefix = std::string(kPrefixUser) + "name/";
    std::vector<std::pair<std::string, std::string>> vPairs;
    std::string strAfterScan;
    bool bScanDone = false;
    size_t nScanned = 0;
    while (!bScanDone) {
        const MetaState::ScanPage page = m_meta->scanGenericWithKeysFrom(
            MetaState::cfMeta(), strPrefix, strAfterScan, 256);
        if (page.m_bError) {
            return {503, {{"error", {{"code", "database_unavailable"},
                                     {"message", "用户列表读取不完整，请重试"}}}}};
        }
        for (const auto &entry : page.m_vEntries) {
            strAfterScan = entry.m_strKey;
            if (++nScanned > kMaxAdminListScanEntries) {
                return {503, {{"error", {{"code", "resource_limit"},
                                         {"message", "用户列表规模超过单次查询上限"}}}}};
            }
            const auto optUser = decodeWebUser(entry.m_strValue);
            if (!optUser.has_value()) {
                continue;
            }
            vPairs.emplace_back(optUser->m_strUserId,
                                dumpJson({{"user_id", optUser->m_strUserId},
                                          {"username", optUser->m_strUsername},
                                          {"display_name", optUser->m_strDisplayName},
                                          {"disabled", optUser->m_bDisabled},
                                          {"admin", optUser->m_bAdmin}}));
        }
        if (!page.m_bTruncated || page.m_vEntries.empty()) {
            bScanDone = true;
        }
    }
    std::sort(vPairs.begin(), vPairs.end(),
              [](const auto &left, const auto &right) { return left.first < right.first; });
    Json jsItems = Json::array();
    std::string strLastId;
    bool bHasMore = false;
    for (const auto &[strId, strJson] : vPairs) {
        if (!strAfter.empty() && strId <= strAfter) {
            continue;
        }
        if (static_cast<int>(jsItems.size()) >= nLimit) {
            bHasMore = true;
            break;
        }
        jsItems.push_back(parseJsonStrict(strJson, "user-item"));
        strLastId = strId;
    }
    Json jsNext = nullptr;
    if (bHasMore && !strLastId.empty()) {
        jsNext = base64UrlEncode(strLastId);
    }
    return {200, {{"items", jsItems}, {"next_cursor", jsNext}}};
}

EngineResult DistributedEngine::adminCreateProject(const std::string &strOperatorUserId,
                                                   const std::string &strSessionDigest,
                                                   const std::string &strAdminOpId,
                                                   const std::string &strProjectName,
                                                   const std::string &strProjectId) {
    if (strProjectName.empty()) {
        return {400, {{"error", {{"code", "invalid_request"}, {"message", "项目名不能为空"}}}}};
    }
    // - ID 由服务端确定性派生（同 admin_op_id 恒得同一 ID）：重试得到同一命令指纹，
    // 否则会被 adminop/ 判成"同键异指纹"而 409。显式 ID 仅用于引导/测试。
    const std::string strId =
        strProjectId.empty() ? cmd::deriveAdminResourceId(strAdminOpId, "project") : strProjectId;
    const cmd::AdminEnvelope env = cmd::makeOnlineAdminEnvelope(
        strAdminOpId, strOperatorUserId, strSessionDigest, epochMsNow());
    const auto optResult = commit(cmd::encodeCreateProject(strId, strProjectName, env));
    if (!optResult.has_value()) {
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", "项目未提交，写入未达多数派"}}}}};
    }
    Json jsApply;
    try {
        jsApply = parseJsonStrict(*optResult, "create_project 结果");
    } catch (const std::exception &) {
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", "项目未提交，写入未达多数派"}}}}};
    }
    EngineResult resOut = adminApplyToResult(jsApply, 201);
    if (resOut.m_nStatus == 201) {
        // - 统一响应形状（不泄露 existed，重放返回同一缓存结果）。
        resOut.m_jsBody = {{"project_id", strId}, {"name", strProjectName}};
    }
    return resOut;
}

EngineResult DistributedEngine::adminIssueToken(const std::string &strOperatorUserId,
                                                const std::string &strSessionDigest,
                                                const std::string &strAdminOpId,
                                                const std::string &strProjectId, bool bCanWrite,
                                                const std::string &strTokenPlaintext) {
    if (strProjectId.empty() || strTokenPlaintext.empty()) {
        return {400, {{"error", {{"code", "invalid_request"},
                                 {"message", "缺少 project_id 或令牌明文"}}}}};
    }
    // - HTTP 接入层剥离 Bearer 后只接受小写十六进制字符（含上限长度），其它明文签发成功也
    // 永远 401；同时 64 位 hex 才有熵下限。显式令牌可传入，但必须与 randomToken() 同形。
    if (!sp::isHexSha256(strTokenPlaintext)) {
        return {400, {{"error", {{"code", "invalid_request"},
                                 {"message", "令牌必须是 64 位小写十六进制（0-9a-f）"}}}}};
    }
    // - 客户端经 TLS 提供明文；服务端只把摘要与非敏感元数据写 Raft。明文绝不进入命令、
    // adminop/、审计或日志；issued_at 由本节点（受信入口）填入（撤销水位按此比较）。
    const std::string strDigest = sp::tokenDigest(strTokenPlaintext);
    const Json jsToken = {{"project_id", strProjectId},
                          {"can_write", bCanWrite ? 1 : 0},
                          {"issued_at", epochMsNow()}};
    const cmd::AdminEnvelope env = cmd::makeOnlineAdminEnvelope(
        strAdminOpId, strOperatorUserId, strSessionDigest, epochMsNow());
    const auto optResult =
        commit(cmd::encodePutTokenAdmin(strDigest, dumpJson(jsToken), env));
    if (!optResult.has_value()) {
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", "令牌未提交，写入未达多数派"}}}}};
    }
    Json jsApply;
    try {
        jsApply = parseJsonStrict(*optResult, "admin_put_token 结果");
    } catch (const std::exception &) {
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", "令牌未提交，写入未达多数派"}}}}};
    }
    EngineResult resOut = adminApplyToResult(jsApply, 201);
    if (resOut.m_nStatus == 201) {
        // - 只返回摘要、不返回明文（客户端持有原明文）。令牌明文不可从本响应恢复。
        resOut.m_jsBody = {{"digest", strDigest},
                           {"project_id", strProjectId},
                           {"can_write", bCanWrite}};
    }
    return resOut;
}

EngineResult DistributedEngine::adminRevokeToken(const std::string &strOperatorUserId,
                                                 const std::string &strSessionDigest,
                                                 const std::string &strAdminOpId,
                                                 const std::string &strDigest) {
    if (strDigest.empty()) {
        return {400, {{"error", {{"code", "invalid_request"}, {"message", "缺少令牌摘要"}}}}};
    }
    const cmd::AdminEnvelope env = cmd::makeOnlineAdminEnvelope(
        strAdminOpId, strOperatorUserId, strSessionDigest, epochMsNow());
    const auto optResult = commit(cmd::encodeRevokeToken(strDigest, env));
    if (!optResult.has_value()) {
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", "吊销未提交，写入未达多数派"}}}}};
    }
    Json jsApply;
    try {
        jsApply = parseJsonStrict(*optResult, "revoke_token 结果");
    } catch (const std::exception &) {
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", "吊销未提交，写入未达多数派"}}}}};
    }
    EngineResult resOut = adminApplyToResult(jsApply, 200);
    if (resOut.m_nStatus == 200) {
        resOut.m_jsBody = {{"digest", strDigest}, {"revoked", true}};
    }
    return resOut;
}

EngineResult DistributedEngine::adminRevokeAllTokens(const std::string &strOperatorUserId,
                                                     const std::string &strSessionDigest,
                                                     const std::string &strAdminOpId,
                                                     const std::string &strProjectId) {
    if (strProjectId.empty()) {
        return {400, {{"error", {{"code", "invalid_request"}, {"message", "缺少 project_id"}}}}};
    }
    const cmd::AdminEnvelope env = cmd::makeOnlineAdminEnvelope(
        strAdminOpId, strOperatorUserId, strSessionDigest, epochMsNow());
    const auto optResult = commit(cmd::encodeRevokeAllTokens(strProjectId, env));
    if (!optResult.has_value()) {
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", "批量吊销未提交，写入未达多数派"}}}}};
    }
    Json jsApply;
    try {
        jsApply = parseJsonStrict(*optResult, "revoke_all_tokens 结果");
    } catch (const std::exception &) {
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", "批量吊销未提交，写入未达多数派"}}}}};
    }
    EngineResult resOut = adminApplyToResult(jsApply, 200);
    if (resOut.m_nStatus == 200) {
        resOut.m_jsBody = {{"project_id", strProjectId}, {"revoked", "all"}};
    }
    return resOut;
}

EngineResult DistributedEngine::adminCreateUser(const std::string &strOperatorUserId,
                                                const std::string &strSessionDigest,
                                                const std::string &strAdminOpId,
                                                const std::string &strUsername,
                                                const std::string &strPassword,
                                                const std::string &strDisplayName, bool bAdmin) {
    // - 用户名/口令规范校验在服务端统一执行（与 bootstrap/sp_admin 同一套语义）。
    std::string strPolicyError;
    if (!validateCreateUsername(strUsername, strPolicyError)) {
        return {400, {{"error", {{"code", "invalid_request"}, {"message", strPolicyError}}}}};
    }
    if (!validateCreatePassword(strPassword, strPolicyError)) {
        return {400, {{"error", {{"code", "invalid_request"}, {"message", strPolicyError}}}}};
    }
    if (!argon2Available()) {
        return {503, {{"error", {{"code", "service_unavailable"},
                                 {"message", "服务端未编译 Argon2id，账号创建不可用"}}}}};
    }
    // - 确定性盐（= admin_op_id）：同键重试必须得到逐字节相同的命令，否则指纹变化会被
    // 误判成 idempotency_conflict（§5.9.4）。盐材料每次操作唯一，不跨操作复用。
    const std::string strHash = passwordHashDeterministic(strPassword, strAdminOpId);
    if (strHash.empty()) {
        return {500, {{"error", {{"code", "internal_error"}, {"message", "密码哈希失败"}}}}};
    }
    const std::string strUserId = cmd::deriveAdminResourceId(strAdminOpId, "user");
    const std::string strNormalized = normalizeUsername(strUsername);
    const cmd::AdminEnvelope env = cmd::makeOnlineAdminEnvelope(
        strAdminOpId, strOperatorUserId, strSessionDigest, epochMsNow());
    const auto optResult = commit(cmd::encodeCreateWebUserAdmin(
        strUserId, asciiTrim(strUsername), strNormalized, strHash,
        strDisplayName.empty() ? asciiTrim(strUsername) : strDisplayName, bAdmin, epochMsNow(),
        env));
    if (!optResult.has_value()) {
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", "用户未提交，写入未达多数派"}}}}};
    }
    Json jsApply;
    try {
        jsApply = parseJsonStrict(*optResult, "admin_create_web_user 结果");
    } catch (const std::exception &) {
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", "用户未提交，写入未达多数派"}}}}};
    }
    EngineResult resOut = adminApplyToResult(jsApply, 201);
    if (resOut.m_nStatus == 201) {
        resOut.m_jsBody = {{"user_id", strUserId},
                           {"username", asciiTrim(strUsername)},
                           {"display_name", strDisplayName.empty() ? asciiTrim(strUsername)
                                                                   : strDisplayName},
                           {"admin", bAdmin}};
    }
    return resOut;
}

EngineResult DistributedEngine::adminSetUserDisabled(const std::string &strOperatorUserId,
                                                     const std::string &strSessionDigest,
                                                     const std::string &strAdminOpId,
                                                     const std::string &strUserId,
                                                     bool bDisabled) {
    if (strUserId.empty()) {
        return {400, {{"error", {{"code", "invalid_request"}, {"message", "缺少 user_id"}}}}};
    }
    const cmd::AdminEnvelope env = cmd::makeOnlineAdminEnvelope(
        strAdminOpId, strOperatorUserId, strSessionDigest, epochMsNow());
    const auto optResult = commit(cmd::encodeSetWebUserDisabled(strUserId, bDisabled, env));
    if (!optResult.has_value()) {
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", "用户状态未提交，写入未达多数派"}}}}};
    }
    Json jsApply;
    try {
        jsApply = parseJsonStrict(*optResult, "set_web_user_disabled 结果");
    } catch (const std::exception &) {
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", "用户状态未提交，写入未达多数派"}}}}};
    }
    EngineResult resOut = adminApplyToResult(jsApply, 200);
    if (resOut.m_nStatus == 200) {
        resOut.m_jsBody = {{"user_id", strUserId}, {"disabled", bDisabled}};
    }
    return resOut;
}

EngineResult DistributedEngine::adminSetUserProject(const std::string &strOperatorUserId,
                                                    const std::string &strSessionDigest,
                                                    const std::string &strAdminOpId,
                                                    const std::string &strUserId,
                                                    const std::string &strProjectId,
                                                    bool bCanWrite) {
    if (strUserId.empty() || strProjectId.empty()) {
        return {400, {{"error", {{"code", "invalid_request"},
                                 {"message", "缺少 user_id 或 project_id"}}}}};
    }
    const cmd::AdminEnvelope env = cmd::makeOnlineAdminEnvelope(
        strAdminOpId, strOperatorUserId, strSessionDigest, epochMsNow());
    const auto optResult = commit(
        cmd::encodeSetWebUserProjectAdmin(strUserId, strProjectId, bCanWrite, env));
    if (!optResult.has_value()) {
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", "授权未提交，写入未达多数派"}}}}};
    }
    Json jsApply;
    try {
        jsApply = parseJsonStrict(*optResult, "admin_set_web_user_project 结果");
    } catch (const std::exception &) {
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", "授权未提交，写入未达多数派"}}}}};
    }
    EngineResult resOut = adminApplyToResult(jsApply, 200);
    if (resOut.m_nStatus == 200) {
        resOut.m_jsBody = {{"user_id", strUserId},
                           {"project_id", strProjectId},
                           {"can_write", bCanWrite}};
    }
    return resOut;
}

EngineResult DistributedEngine::adminRevokeUserProject(const std::string &strOperatorUserId,
                                                       const std::string &strSessionDigest,
                                                       const std::string &strAdminOpId,
                                                       const std::string &strUserId,
                                                       const std::string &strProjectId) {
    if (strUserId.empty() || strProjectId.empty()) {
        return {400, {{"error", {{"code", "invalid_request"},
                                 {"message", "缺少 user_id 或 project_id"}}}}};
    }
    const cmd::AdminEnvelope env = cmd::makeOnlineAdminEnvelope(
        strAdminOpId, strOperatorUserId, strSessionDigest, epochMsNow());
    const auto optResult = commit(cmd::encodeRevokeUserProject(strUserId, strProjectId, env));
    if (!optResult.has_value()) {
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", "撤权未提交，写入未达多数派"}}}}};
    }
    Json jsApply;
    try {
        jsApply = parseJsonStrict(*optResult, "revoke_user_project 结果");
    } catch (const std::exception &) {
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", "撤权未提交，写入未达多数派"}}}}};
    }
    EngineResult resOut = adminApplyToResult(jsApply, 200);
    if (resOut.m_nStatus == 200) {
        resOut.m_jsBody = {{"user_id", strUserId}, {"project_id", strProjectId}, {"revoked", true}};
    }
    return resOut;
}

EngineResult DistributedEngine::adminRevokeUserSessions(const std::string &strOperatorUserId,
                                                        const std::string &strSessionDigest,
                                                        const std::string &strAdminOpId,
                                                        const std::string &strUserId) {
    if (strUserId.empty()) {
        return {400, {{"error", {{"code", "invalid_request"}, {"message", "缺少 user_id"}}}}};
    }
    const cmd::AdminEnvelope env = cmd::makeOnlineAdminEnvelope(
        strAdminOpId, strOperatorUserId, strSessionDigest, epochMsNow());
    const auto optResult = commit(cmd::encodeRevokeUserSessions(strUserId, env));
    if (!optResult.has_value()) {
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", "会话撤销未提交，写入未达多数派"}}}}};
    }
    Json jsApply;
    try {
        jsApply = parseJsonStrict(*optResult, "revoke_user_sessions 结果");
    } catch (const std::exception &) {
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", "会话撤销未提交，写入未达多数派"}}}}};
    }
    EngineResult resOut = adminApplyToResult(jsApply, 200);
    if (resOut.m_nStatus == 200) {
        resOut.m_jsBody = {{"user_id", strUserId}, {"revoked_sessions", "all"}};
    }
    return resOut;
}

Json DistributedEngine::adminFeatureFlagsBody() {
    // - 只暴露标记状态（§5.9.3 的响应纪律）：不含操作者、会话、令牌或任何摘要。
    const bool bRefEnabled = m_meta->chunkRefIndexEnabled();
    const MetaState::AdminResultFlag resultFlag = m_meta->adminResultFlag();
    return Json{{"safe_blob_gc", {{"enabled", m_meta->safeBlobGcEnabled()}}},
                {"chunkref_index",
                 {{"enabled", bRefEnabled},
                  {"backfill_complete", m_meta->chunkRefIndexBackfillComplete()}}},
                // - 第三个标记没有从属字段：它只表达"取消裁决的复制边界已建立"。
                {"conversion_cancel_resolution",
                 {{"enabled", m_meta->conversionCancelResolutionEnabled()}}},
                // - §6.3：可恢复且有期限的装配语义的复制边界（键缺失 = 未启用 = 旧语义）。
                {"resumable_upload_assembly",
                 {{"enabled", m_meta->resumableUploadAssemblyEnabled()}}},
                // - §9 第 8 条：边界时刻 + 不可改写的历史缺口标记；边界之前的
                // 确定性失败与审计从未落盘，运维据此知道"旧失败键不享有首结果保证"。
                {"admin_result_v1",
                 {{"enabled", resultFlag.m_bEnabled},
                  {"activated_at_ms", resultFlag.m_i64ActivatedAtMs},
                  {"prior_failures_recorded", false}}},
                // §7.1/§7.2：撤销顺序语义的复制边界 + 启用前的脱敏影响报告
                //
                // - 报告只含目标数量（见 credentialOrderImpactReport），
                // 运维据此安排重新登录与令牌替换；启用的判定仍然只看标记本身。
                {"credential_order_v1",
                 {{"enabled", credentialOrderEnabled()},
                  {"impact", credentialOrderImpactReport()}}}};
}

EngineResult DistributedEngine::adminFeatureFlags() {
    // - 与其它管理读一样要求元数据已追上 Leader：否则把 Follower 的陈旧视图当成"标记状态"
    // 展示给运维（启用与否会直接影响 Manifest/发布复核是否生效）。
    if (!ensureFreshRead()) {
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", "元数据未跟上 Leader，请重试"}}}}};
    }
    if (m_meta == nullptr) {
        return {503, {{"error", {{"code", "database_unavailable"}, {"message", "引擎未就绪"}}}}};
    }
    return {200, adminFeatureFlagsBody()};
}

EngineResult DistributedEngine::adminEnableSafeBlobGc(const std::string &strOperatorUserId,
                                                     const std::string &strSessionDigest,
                                                     const std::string &strAdminOpId) {
    // 与其它在线管理入口同构：操作者/会话由网关从已解析的管理员会话传入
    //
    // - 来源恒为 online，时间戳由本节点填入；命令经 Raft 提交并在 apply 内复核当前权限、去重、
    // 审计后再写feature/safe_blob_gc（cv=3，受提交侧多数派门控保护）。
    const cmd::AdminEnvelope env = cmd::makeOnlineAdminEnvelope(
        strAdminOpId, strOperatorUserId, strSessionDigest, epochMsNow());
    const auto optResult = commit(cmd::encodeAdminEnableSafeBlobGc(env));
    if (!optResult.has_value()) {
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", "功能标记未提交，写入未达多数派"}}}}};
    }
    Json jsApply;
    try {
        jsApply = parseJsonStrict(*optResult, "admin_enable_safe_blob_gc 结果");
    } catch (const std::exception &) {
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", "功能标记未提交，写入未达多数派"}}}}};
    }
    EngineResult resOut = adminApplyToResult(jsApply, 200);
    if (resOut.m_nStatus == 200) {
        // 响应以 apply 结果为准
        //
        // - 不回读本地状态机：请求可能落在 Follower 上，转发给 Leader 后拿到的是 Leader的 apply
        // 结果，而本节点施加同一条命令要再晚一刻
        // 回读会给出"尚未启用"的陈旧状态（首轮三节点实测即如此）。
        const Json jsResponse = jsApply.value("response", Json::object());
        resOut.m_jsBody = {{"safe_blob_gc",
                            {{"enabled", jsResponse.value("enabled", true)},
                             {"already_enabled", jsResponse.value("already_enabled", false)}}}};
    }
    return resOut;
}

EngineResult DistributedEngine::adminEnableChunkRefIndex(const std::string &strOperatorUserId,
                                                        const std::string &strSessionDigest,
                                                        const std::string &strAdminOpId) {
    const cmd::AdminEnvelope env = cmd::makeOnlineAdminEnvelope(
        strAdminOpId, strOperatorUserId, strSessionDigest, epochMsNow());
    const auto optResult = commit(cmd::encodeAdminEnableChunkRefIndex(env));
    if (!optResult.has_value()) {
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", "功能标记未提交，写入未达多数派"}}}}};
    }
    Json jsApply;
    try {
        jsApply = parseJsonStrict(*optResult, "admin_enable_chunkref_index 结果");
    } catch (const std::exception &) {
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", "功能标记未提交，写入未达多数派"}}}}};
    }
    EngineResult resOut = adminApplyToResult(jsApply, 200);
    if (resOut.m_nStatus == 200) {
        // - 同 safe_blob_gc：只汇报 apply 结果，不回读本地状态机（可能尚未施加）。
        const Json jsResponse = jsApply.value("response", Json::object());
        resOut.m_jsBody = {{"chunkref_index",
                            {{"enabled", jsResponse.value("enabled", true)},
                             {"backfill_complete", jsResponse.value("backfill_complete", false)},
                             {"already_enabled", jsResponse.value("already_enabled", false)}}}};
    }
    return resOut;
}

EngineResult DistributedEngine::adminEnableResumableUploadAssembly(
    const std::string &strOperatorUserId, const std::string &strSessionDigest,
    const std::string &strAdminOpId) {
    // §6.3：与其它复制标记入口同构；操作者/会话由网关从已解析的管理员会话传入
    //
    // - 来源恒为 online、时间戳由本节点填入；命令经 Raft 提交并在 apply 内复核权限、去重、
    // 审计后再写feature/resumable_upload_assembly（cv=3，受提交侧多数派门控保护：凑不齐支持 cv=3
    // 的多数派时提交侧返回 cluster_version_too_old，边界不会只建在部分节点上）。
    const cmd::AdminEnvelope env = cmd::makeOnlineAdminEnvelope(
        strAdminOpId, strOperatorUserId, strSessionDigest, epochMsNow());
    const auto optResult = commit(cmd::encodeAdminEnableResumableUploadAssembly(env));
    if (!optResult.has_value()) {
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", "功能标记未提交，写入未达多数派"}}}}};
    }
    Json jsApply;
    try {
        jsApply = parseJsonStrict(*optResult, "admin_enable_resumable_upload_assembly 结果");
    } catch (const std::exception &) {
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", "功能标记未提交，写入未达多数派"}}}}};
    }
    EngineResult resOut = adminApplyToResult(jsApply, 200);
    if (resOut.m_nStatus == 200) {
        // - 与其它标记一致：只汇报 apply 结果，不回读本地状态机（本节点可能尚未施加同一条
        // 命令，回读会给出"尚未启用"的陈旧状态）。
        const Json jsResponse = jsApply.value("response", Json::object());
        resOut.m_jsBody = {
            {"resumable_upload_assembly",
             {{"enabled", jsResponse.value("enabled", true)},
              {"already_enabled", jsResponse.value("already_enabled", false)}}}};
    }
    return resOut;
}

EngineResult DistributedEngine::adminEnableCredentialOrderV1(const std::string &strOperatorUserId,
                                                              const std::string &strSessionDigest,
                                                              const std::string &strAdminOpId) {
    // §7.1：与其它复制标记入口同构
    //
    // - 操作者/会话由受信入口传入，来源恒为 online、时间戳由本节点填入；命令经 Raft 提交并在 apply
    // 内复核权限、去重、审计后再写feature/credential_order_v1（cv=3 字面登记，
    // 受提交侧多数派门控保护）。；影响报告在这里先于提交计算（本节点当前状态），
    // 因此它描述的是启用前的目标数量；报告只含数量，不含任何凭据。
    const Json jsImpact = m_meta != nullptr ? credentialOrderImpactReport() : Json::object();
    const cmd::AdminEnvelope env = cmd::makeOnlineAdminEnvelope(
        strAdminOpId, strOperatorUserId, strSessionDigest, epochMsNow());
    const auto optResult = commit(cmd::encodeAdminEnableCredentialOrderV1(env));
    if (!optResult.has_value()) {
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", "功能标记未提交，写入未达多数派"}}}}};
    }
    Json jsApply;
    try {
        jsApply = parseJsonStrict(*optResult, "admin_enable_credential_order_v1 结果");
    } catch (const std::exception &) {
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", "功能标记未提交，写入未达多数派"}}}}};
    }
    EngineResult resOut = adminApplyToResult(jsApply, 200);
    if (resOut.m_nStatus == 200) {
        // - 与其它标记一致：只汇报 apply 结果，不回读本地状态机（本节点可能尚未施加同一条
        // 命令，回读会给出"尚未启用"的陈旧状态）。
        const Json jsResponse = jsApply.value("response", Json::object());
        resOut.m_jsBody = {
            {"credential_order_v1",
             {{"enabled", jsResponse.value("enabled", true)},
              {"already_enabled", jsResponse.value("already_enabled", false)},
              {"impact", jsImpact}}}};
    }
    return resOut;
}

EngineResult DistributedEngine::adminEnableConversionCancelResolution(
    const std::string &strOperatorUserId, const std::string &strSessionDigest,
    const std::string &strAdminOpId) {
    // 与另外两个标记入口同构：操作者/会话由网关从已解析的管理员会话传入
    //
    // - 来源恒为 online，时间戳由本节点填入；命令经 Raft 提交并在 apply 内复核当前权限、去重、
    // 审计后再写feature/conversion_cancel_resolution（cv=3，受提交侧多数派门控保护
    // 这是"全集群明确支持 cv=3 才可能建立取消裁决复制边界"的唯一保证；凑不齐多数派时apply
    // 不会被调用，提交侧返回 cluster_version_too_old，标记保持未启用）。
    const cmd::AdminEnvelope env = cmd::makeOnlineAdminEnvelope(
        strAdminOpId, strOperatorUserId, strSessionDigest, epochMsNow());
    const auto optResult = commit(cmd::encodeAdminEnableConversionCancelResolution(env));
    if (!optResult.has_value()) {
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", "功能标记未提交，写入未达多数派"}}}}};
    }
    Json jsApply;
    try {
        jsApply = parseJsonStrict(*optResult, "admin_enable_conversion_cancel_resolution 结果");
    } catch (const std::exception &) {
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", "功能标记未提交，写入未达多数派"}}}}};
    }
    EngineResult resOut = adminApplyToResult(jsApply, 200);
    if (resOut.m_nStatus == 200) {
        // - 同另外两个标记：只汇报 apply 结果，不回读本地状态机（本节点可能尚未施加同一条
        // 命令，回读会给出"尚未启用"的陈旧状态）。
        const Json jsResponse = jsApply.value("response", Json::object());
        resOut.m_jsBody = {
            {"conversion_cancel_resolution",
             {{"enabled", jsResponse.value("enabled", true)},
              {"already_enabled", jsResponse.value("already_enabled", false)}}}};
    }
    return resOut;
}

EngineResult DistributedEngine::adminEnableAdminResultV1(const std::string &strOperatorUserId,
                                                         const std::string &strSessionDigest,
                                                         const std::string &strAdminOpId) {
    // §9 第 8 条：与其它标记入口同构；操作者/会话由网关从已解析的管理员会话传入
    //
    // - 来源恒为 online、时间戳由本节点填入；命令经 Raft 提交并在 apply 内复核当前权限、去重、
    // 审计后再写feature/admin_result_v1（cv=3 字面登记，受提交侧多数派门控保护；凑不齐支持 cv=3
    // 的多数派时提交侧返回 cluster_version_too_old，标记保持未启用，边界不会只建在部分节点上）。
    const cmd::AdminEnvelope env = cmd::makeOnlineAdminEnvelope(
        strAdminOpId, strOperatorUserId, strSessionDigest, epochMsNow());
    const auto optResult = commit(cmd::encodeEnableAdminResultV1(env));
    if (!optResult.has_value()) {
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", "功能标记未提交，写入未达多数派"}}}}};
    }
    Json jsApply;
    try {
        jsApply = parseJsonStrict(*optResult, "enable_admin_result_v1 结果");
    } catch (const std::exception &) {
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", "功能标记未提交，写入未达多数派"}}}}};
    }
    EngineResult resOut = adminApplyToResult(jsApply, 200);
    if (resOut.m_nStatus == 200) {
        // 同其它标记：只汇报 apply 结果
        //
        // - 不回读本地状态机（本节点可能尚未施加同一条命令）。
        // - prior_failures_recorded / history_gap 必须原样透出：激活时必须记录这一历史缺口，
        // 不能声称边界之前的失败键已享有首结果保证。
        const Json jsResponse = jsApply.value("response", Json::object());
        resOut.m_jsBody = {
            {"admin_result_v1",
             {{"enabled", jsResponse.value("enabled", true)},
              {"activated_at_ms", jsResponse.value("activated_at_ms", int64_t{0})},
              {"already_enabled", jsResponse.value("already_enabled", false)},
              {"prior_failures_recorded",
               jsResponse.value("prior_failures_recorded", false)},
              {"history_gap",
               jsResponse.value("history_gap", std::string("prior_failures_unrecorded"))}}}};
    }
    return resOut;
}
}  // namespace engine
}  // namespace sp
