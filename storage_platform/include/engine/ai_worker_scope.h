#pragma once

/**
 * @file ai_worker_scope.h
 * @brief AI Worker 生产入口范围的纯 deny-by-default 判定（header-only，未接线）。
 *
 * 边界与来源（docs/ai-annotation-qc-design.md §2、§5）：
 *   - 只做**确定性分类**：不读 MetaState/RocksDB/Blob，不提交命令，不读时钟，不访问
 *     网络或模型。调用方把已解析的会话/登记/请求事实传入，本模块只返回稳定决定码。
 *   - 生产入口只接受**显式专用**的 AI Worker 会话（`session_kind=ai_worker`）。绝不从
 *     `program` 会话类别、`data.convert` 权限、管理员身份或旧隔离登记（
 *     `sp_ai_worker_v1` / provisional fixture）推导生产外发权限。
 *   - 专用会话的范围是封闭白名单：QC 队列取下一任务、按 ID 的 claim / begin-call / result，以及携带
 *     **两个**有效绑定头的精确 `GET|HEAD /v1/blobs/{32hex}`。其它读取、全部写入、全部
 *     管理路由一律拒绝；识别到专用凭据后不存在任何普通 API 回退。
 *   - 会话必须非管理员、未撤销、未过期；项目必须与请求认证项目、会话固定项目和登记
 *     项目一致；登记的 ID 与 credential generation 必须与会话固定的值一致。任一项
 *     缺失或不符即失败关闭。
 *   - `aiWorkerRecheckBeforeSpend` 是 begin-call/模型花费前的二次判定：直接复用同一
 *     策略，确保准入后被撤销、停用、过期或 generation 变化立即生效。
 *   - 旧隔离夹具只在 `kIsolatedFixture` 模式、且登记显式标记为 legacy fixture 时可用；
 *     该模式只允许 `program` 会话，且**绝不可**用于生产装配。
 *   - 头名称与 `x-ai-task-id` / `x-ai-lease-token` 一致；租约 token 是 claim v2 下发的
 *     一次性 64 位小写十六进制值，绑定头只校验形状与可选的固定 task，真实租约/范围
 *     成员由引擎按任务存储复核。
 *
 * 接线说明（本 pass 只提供纯策略，未启用任何生产路由；以下为后续最小集成面）：
 *   1. 会话记录：`WebSessionRecord` 增加固定字段 `worker_registration_id` 与
 *      `credential_generation`，并允许显式 `session_kind=ai_worker`。该类别只能由
 *      管理员登记/专用签发入口产生，不能由 `/v1/auth/login` 的 `client` 自报。
 *   2. 会话读取：`DistributedEngine::webSession` 的类别白名单需接受 `ai_worker`，同时
 *      仍拒绝管理员账户与未绑定登记；普通项目 API 不得把它当 `program` 放行。
 *   3. 登记记录：`AiWorkerRegistrationRecord`（cv28）增加可选
 *      `credential_generation` 与撤销/停用水位；保持旧记录可解析，缺省 generation 的
 *      专用会话按失败关闭处理（本策略已要求 generation 非空）。
 *   4. 网关：`EngineGateway` 在识别到专用凭据时先构造本模块的会话/登记快照并调用
 *      `evaluateAiWorkerScope`；拒绝决定直接映射 4xx，**不得**回落到普通 handler。
 *      begin-call 在扣预算前调用 `recheckAiWorkerScopeBeforeSpend`。
 *   5. Blob：`handleBlobs` 的双头分支改由专用范围判定守门，不再依赖旧
 *      `aiIsolatedEnabled` + `aiWorkerIdentityAllowed(program)` 路径；旧路径仅保留在
 *      隔离测试夹具。
 * 上述 1–5 涉及 gateway/会话 schema 与 `engine_ai_tasks.cpp`，不属于本文件改动范围。
 */

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace sp::engine::ai {

/** @brief 显式专用 AI Worker 会话类别；区别于普通 `program`。 */
inline constexpr char kAiWorkerDedicatedSessionKind[] = "ai_worker";
inline constexpr char kAiWorkerSessionKindProgram[] = "program";
inline constexpr char kAiWorkerSessionKindBrowser[] = "browser";
/** @brief 专用会话必须携带的固定权限名（不是项目 `data.convert`）。 */
inline constexpr char kAiWorkerPermissionAiExecute[] = "ai.execute";
/** @brief 任务范围 Blob 读取头；两者必须同时出现。 */
inline constexpr char kAiWorkerTaskIdHeader[] = "x-ai-task-id";
inline constexpr char kAiWorkerLeaseTokenHeader[] = "x-ai-lease-token";
inline constexpr char kAiWorkerQueueAfterHeader[] = "x-ai-queue-after";
/** @brief QC 领取 schema opt-in 头；值 3 才允许发现/领取三路同步整集任务。 */
inline constexpr char kAiWorkerClaimSchemaHeader[] = "x-ai-claim-schema";
/** @brief credential generation（非秘密部署版本字符串）字节上限。 */
inline constexpr std::size_t kAiWorkerGenerationMaxBytes = 128;
/** @brief 入口路径字节上限；最长精确路由约 97 字节，128 留余量并在解析前拒绝。 */
inline constexpr std::size_t kAiWorkerIngressMaxPathBytes = 128;
/** @brief 入口路径段上限；最长精确路由为六段，先于分配拒绝。 */
inline constexpr std::size_t kAiWorkerIngressMaxSegments = 6;

/** @brief 判定模式；生产装配只允许 `kProduction`。 */
enum class AiWorkerScopeMode {
    kProduction = 0,
    /** @brief 仅隔离测试夹具：允许显式 legacy fixture，绝不可用于生产。 */
    kIsolatedFixture = 1,
};

/** @brief 请求身份类别；必须显式区分，不得从权限或管理员身份推断。 */
enum class AiWorkerIdentityKind {
    kNone = 0,
    kBrowserSession = 1,
    kProgramSession = 2,
    kDedicatedWorker = 3,
    kUnknown = 4,
};

/** @brief 封闭白名单路由。 */
enum class AiWorkerRouteKind {
    kDenied = 0,
    kClaim = 1,
    kBeginCall = 2,
    kWindowResult = 3,
    kLeaseScopedBlob = 4,
    kNextQcTask = 5,
};

/** @brief 稳定决定码；调用方按码处理，不依赖文案。 */
enum class AiWorkerScopeDecision {
    kAllow = 0,
    kDenyContextInvalid,
    kDenyNoIdentity,
    kDenyNotDedicated,
    kDenyRouteNotAllowed,
    kDenyMethodNotAllowed,
    kDenyProjectMismatch,
    kDenyRegistrationMissing,
    kDenyRegistrationDisabled,
    kDenyRegistrationMismatch,
    kDenyGenerationMismatch,
    kDenySessionRevoked,
    kDenySessionExpired,
    kDenyAdminNotAllowed,
    kDenyLeaseMissing,
    kDenyLeaseInvalid,
    kDenyLeaseTaskMismatch,
    kDenyUnexpectedLeaseHeader,
    kDenyLegacyFixtureInProduction,
};

/** @brief 1..N 个路径段的精确解析结果；任何可疑路径直接判非法。 */
struct AiWorkerIngressRoute {
    AiWorkerRouteKind m_eKind = AiWorkerRouteKind::kDenied;
    /** @brief 形状匹配已知路由但方法/ID 不合法时为真（用于区分 400/405）。 */
    bool m_bPathRecognized = false;
    std::string m_strTaskId;
    std::string m_strWindowId;
    std::string m_strBlobId;
};

/** @brief 已认证的 HTTP 请求事实；路径不含 query/fragment。 */
struct AiWorkerIngressRequest {
    std::string m_strMethod;
    std::string m_strPath;
    /** @brief 原始查询串；专用路由不得携带任何 query。 */
    std::string m_strQuery;
    /** @brief 认证层派生的当前项目；不从请求体或客户端自报字段读取。 */
    std::string m_strProjectId;
    bool m_bHasTaskHeader = false;
    std::string m_strTaskIdHeader;
    bool m_bHasLeaseHeader = false;
    std::string m_strLeaseTokenHeader;
    /**
     * @brief 可选：已绑定 claim 的 task；非空时 Blob 头与生命周期路径的 task 都必须
     * 逐字相等，否则用同一 stable code `ai_worker_scope_lease_task_mismatch` 拒绝。
     */
    std::string m_strExpectedTaskId;
};

/** @brief 已解析会话事实；只保存会话摘要，不含明文令牌。 */
struct AiWorkerSessionSnapshot {
    std::string m_strSessionKind;
    std::string m_strUserId;
    std::string m_strSessionDigest;
    /** @brief 会话选定的当前项目；空表示未选择。 */
    std::string m_strProjectId;
    bool m_bRevoked = false;
    std::int64_t m_i64AbsoluteExpiresMs = 0;
    bool m_bAdmin = false;
    /** @brief 会话固定的 Worker 登记 ID；不得由请求自报。 */
    std::string m_strWorkerRegistrationId;
    /** @brief 会话固定的 credential generation。 */
    std::string m_strCredentialGeneration;
};

/** @brief 已解析登记事实；legacy fixture 只允许出现在隔离模式。 */
struct AiWorkerRegistrationSnapshot {
    bool m_bFound = false;
    std::string m_strId;
    std::string m_strUserId;
    std::string m_strProjectId;
    bool m_bEnabled = false;
    std::string m_strCredentialGeneration;
    /** @brief 旧 `sp_ai_worker_v1` / provisional 夹具登记。 */
    bool m_bLegacyFixture = false;
};

/** @brief 纯判定输入；时间由调用方以可信服务端时间提供。 */
struct AiWorkerScopeInput {
    AiWorkerScopeMode m_eMode = AiWorkerScopeMode::kProduction;
    std::int64_t m_i64NowMs = 0;
    AiWorkerIngressRequest m_request;
    AiWorkerSessionSnapshot m_session;
    AiWorkerRegistrationSnapshot m_registration;
};

namespace detail {

inline bool isLowerHex(std::string_view vText, std::size_t nLength) {
    if (vText.size() != nLength) return false;
    for (char chValue : vText) {
        const bool bDigit = chValue >= '0' && chValue <= '9';
        const bool bLower = chValue >= 'a' && chValue <= 'f';
        if (!bDigit && !bLower) return false;
    }
    return true;
}

inline bool isBoundedGeneration(const std::string &strValue) {
    if (strValue.empty() || strValue.size() > kAiWorkerGenerationMaxBytes) return false;
    for (unsigned char byValue : strValue) {
        if (byValue < 0x20 || byValue > 0x7E) return false;
    }
    return true;
}

// 精确分段：只接受单个前导 '/'，拒绝空段、尾斜杠、query/fragment、点段、百分号编码
// 与反斜杠。白名单固定段与 32hex ID 之后不再需要任何归一化。
inline bool splitExactPath(const std::string &strPath, std::vector<std::string> &vSegments) {
    vSegments.clear();
    // 先做无分配的字节上界检查：超长路径不进入分段/分配。
    if (strPath.size() < 2 || strPath.size() > kAiWorkerIngressMaxPathBytes) return false;
    if (strPath.front() != '/') return false;
    if (strPath.back() == '/') return false;
    if (strPath.find('?') != std::string::npos ||
        strPath.find('#') != std::string::npos ||
        strPath.find('%') != std::string::npos ||
        strPath.find('\\') != std::string::npos) {
        return false;
    }
    std::size_t nStart = 1;
    while (nStart <= strPath.size()) {
        const std::size_t nSlash = strPath.find('/', nStart);
        const std::size_t nEnd = nSlash == std::string::npos ? strPath.size() : nSlash;
        if (nEnd == nStart) return false;
        std::string strSegment = strPath.substr(nStart, nEnd - nStart);
        if (strSegment == "." || strSegment == "..") return false;
        for (unsigned char byValue : strSegment) {
            if (byValue < 0x21 || byValue == 0x7F) return false;
        }
        // 超过最长精确路由的段数：在 push 前拒绝，保持分段向量有界。
        if (vSegments.size() >= kAiWorkerIngressMaxSegments) return false;
        vSegments.push_back(std::move(strSegment));
        if (nSlash == std::string::npos) break;
        nStart = nSlash + 1;
    }
    return !vSegments.empty();
}

inline bool isExactId(const std::string &strValue) {
    return isLowerHex(strValue, 32);
}

inline bool isExactLeaseToken(const std::string &strValue) {
    return isLowerHex(strValue, 64);
}

}  // namespace detail

/** @brief 32 位小写十六进制 ID（task/window/blob/登记）。 */
inline bool isAiWorkerScopeId(std::string_view vText) {
    return detail::isLowerHex(vText, 32);
}

/** @brief 64 位小写十六进制摘要（会话摘要 / 租约 token）。 */
inline bool isAiWorkerScopeDigest(std::string_view vText) {
    return detail::isLowerHex(vText, 64);
}

/** @brief 会话类别到显式身份类别；未知值不匹配任何普通类别。 */
inline AiWorkerIdentityKind classifyAiWorkerIdentityKind(const std::string &strSessionKind) {
    if (strSessionKind.empty()) return AiWorkerIdentityKind::kNone;
    if (strSessionKind == kAiWorkerDedicatedSessionKind) {
        return AiWorkerIdentityKind::kDedicatedWorker;
    }
    if (strSessionKind == kAiWorkerSessionKindProgram) {
        return AiWorkerIdentityKind::kProgramSession;
    }
    if (strSessionKind == kAiWorkerSessionKindBrowser) {
        return AiWorkerIdentityKind::kBrowserSession;
    }
    return AiWorkerIdentityKind::kUnknown;
}

/** @brief 稳定文本码；未知枚举返回 `ai_worker_scope_unknown`。 */
inline const char *aiWorkerIdentityKindCode(AiWorkerIdentityKind eKind) {
    switch (eKind) {
        case AiWorkerIdentityKind::kNone:
            return "none";
        case AiWorkerIdentityKind::kBrowserSession:
            return "browser";
        case AiWorkerIdentityKind::kProgramSession:
            return "program";
        case AiWorkerIdentityKind::kDedicatedWorker:
            return "ai_worker";
        case AiWorkerIdentityKind::kUnknown:
            return "unknown";
    }
    return "unknown";
}

inline const char *aiWorkerRouteKindCode(AiWorkerRouteKind eKind) {
    switch (eKind) {
        case AiWorkerRouteKind::kDenied:
            return "denied";
        case AiWorkerRouteKind::kClaim:
            return "claim";
        case AiWorkerRouteKind::kBeginCall:
            return "begin_call";
        case AiWorkerRouteKind::kWindowResult:
            return "window_result";
        case AiWorkerRouteKind::kLeaseScopedBlob:
            return "lease_scoped_blob";
        case AiWorkerRouteKind::kNextQcTask:
            return "next_qc_task";
    }
    return "denied";
}

inline const char *aiWorkerScopeDecisionCode(AiWorkerScopeDecision eDecision) {
    switch (eDecision) {
        case AiWorkerScopeDecision::kAllow:
            return "allow";
        case AiWorkerScopeDecision::kDenyContextInvalid:
            return "ai_worker_scope_context_invalid";
        case AiWorkerScopeDecision::kDenyNoIdentity:
            return "ai_worker_scope_no_identity";
        case AiWorkerScopeDecision::kDenyNotDedicated:
            return "ai_worker_scope_not_dedicated";
        case AiWorkerScopeDecision::kDenyRouteNotAllowed:
            return "ai_worker_scope_route_not_allowed";
        case AiWorkerScopeDecision::kDenyMethodNotAllowed:
            return "ai_worker_scope_method_not_allowed";
        case AiWorkerScopeDecision::kDenyProjectMismatch:
            return "ai_worker_scope_project_mismatch";
        case AiWorkerScopeDecision::kDenyRegistrationMissing:
            return "ai_worker_scope_registration_missing";
        case AiWorkerScopeDecision::kDenyRegistrationDisabled:
            return "ai_worker_scope_registration_disabled";
        case AiWorkerScopeDecision::kDenyRegistrationMismatch:
            return "ai_worker_scope_registration_mismatch";
        case AiWorkerScopeDecision::kDenyGenerationMismatch:
            return "ai_worker_scope_generation_mismatch";
        case AiWorkerScopeDecision::kDenySessionRevoked:
            return "ai_worker_scope_session_revoked";
        case AiWorkerScopeDecision::kDenySessionExpired:
            return "ai_worker_scope_session_expired";
        case AiWorkerScopeDecision::kDenyAdminNotAllowed:
            return "ai_worker_scope_admin_not_allowed";
        case AiWorkerScopeDecision::kDenyLeaseMissing:
            return "ai_worker_scope_lease_missing";
        case AiWorkerScopeDecision::kDenyLeaseInvalid:
            return "ai_worker_scope_lease_invalid";
        case AiWorkerScopeDecision::kDenyLeaseTaskMismatch:
            return "ai_worker_scope_lease_task_mismatch";
        case AiWorkerScopeDecision::kDenyUnexpectedLeaseHeader:
            return "ai_worker_scope_unexpected_lease_header";
        case AiWorkerScopeDecision::kDenyLegacyFixtureInProduction:
            return "ai_worker_scope_legacy_fixture_in_production";
    }
    return "ai_worker_scope_unknown";
}

inline bool aiWorkerScopeAllowed(AiWorkerScopeDecision eDecision) {
    return eDecision == AiWorkerScopeDecision::kAllow;
}

/**
 * @brief 精确解析已知 Worker 路由；任何其它形状返回 `kDenied`。
 *
 * 只接受：`GET /v1/ai-tasks/next-qc`、`POST /v1/ai-tasks/{32hex}/claim`、
 * `POST /v1/ai-tasks/{32hex}/windows/{32hex}/begin-call`、
 * `POST /v1/ai-tasks/{32hex}/windows/{32hex}/result`、
 * `GET|HEAD /v1/blobs/{32hex}`。大小写、尾斜杠、额外段、query 均不匹配。
 */
inline AiWorkerIngressRoute parseAiWorkerIngressRoute(const std::string &strMethod,
                                                      const std::string &strPath) {
    AiWorkerIngressRoute route;
    std::vector<std::string> vSegments;
    if (!detail::splitExactPath(strPath, vSegments)) return route;
    const bool bPost = strMethod == "POST";
    const bool bGet = strMethod == "GET";
    const bool bHead = strMethod == "HEAD";

    if (vSegments.size() == 3 && vSegments[0] == "v1" && vSegments[1] == "ai-tasks" &&
        vSegments[2] == "next-qc") {
        route.m_bPathRecognized = true;
        if (bGet) route.m_eKind = AiWorkerRouteKind::kNextQcTask;
        return route;
    }
    if (vSegments.size() == 4 && vSegments[0] == "v1" && vSegments[1] == "ai-tasks" &&
        vSegments[3] == "claim" && detail::isExactId(vSegments[2])) {
        route.m_bPathRecognized = true;
        route.m_strTaskId = vSegments[2];
        if (bPost) route.m_eKind = AiWorkerRouteKind::kClaim;
        return route;
    }
    if (vSegments.size() == 6 && vSegments[0] == "v1" && vSegments[1] == "ai-tasks" &&
        vSegments[3] == "windows" && detail::isExactId(vSegments[2]) &&
        detail::isExactId(vSegments[4]) &&
        (vSegments[5] == "begin-call" || vSegments[5] == "result")) {
        route.m_bPathRecognized = true;
        route.m_strTaskId = vSegments[2];
        route.m_strWindowId = vSegments[4];
        if (bPost) {
            route.m_eKind = vSegments[5] == "begin-call" ? AiWorkerRouteKind::kBeginCall
                                                         : AiWorkerRouteKind::kWindowResult;
        }
        return route;
    }
    if (vSegments.size() == 3 && vSegments[0] == "v1" && vSegments[1] == "blobs" &&
        detail::isExactId(vSegments[2])) {
        route.m_bPathRecognized = true;
        route.m_strBlobId = vSegments[2];
        if (bGet || bHead) route.m_eKind = AiWorkerRouteKind::kLeaseScopedBlob;
        return route;
    }
    return route;
}

namespace detail {

// 专用 Worker：显式类别 + 未撤销/未过期/非管理员 + 项目、登记、generation 全绑定。
inline AiWorkerScopeDecision validateDedicatedWorker(const AiWorkerScopeInput &input) {
    const AiWorkerSessionSnapshot &session = input.m_session;
    const AiWorkerRegistrationSnapshot &registration = input.m_registration;
    if (session.m_strUserId.empty() || !isAiWorkerScopeDigest(session.m_strSessionDigest)) {
        return AiWorkerScopeDecision::kDenyNoIdentity;
    }
    if (session.m_bRevoked) return AiWorkerScopeDecision::kDenySessionRevoked;
    if (input.m_i64NowMs <= 0) return AiWorkerScopeDecision::kDenyContextInvalid;
    // 绝对到期必须为正且晚于当前可信时间；缺失 0 与负值一律失败关闭。
    if (session.m_i64AbsoluteExpiresMs <= input.m_i64NowMs) {
        return AiWorkerScopeDecision::kDenySessionExpired;
    }
    if (session.m_bAdmin) return AiWorkerScopeDecision::kDenyAdminNotAllowed;
    if (session.m_strProjectId.empty() ||
        session.m_strProjectId != input.m_request.m_strProjectId) {
        return AiWorkerScopeDecision::kDenyProjectMismatch;
    }
    if (!registration.m_bFound) {
        return AiWorkerScopeDecision::kDenyRegistrationMissing;
    }
    // 专用凭据绝不能建立在旧隔离夹具登记上。
    if (registration.m_bLegacyFixture) {
        return AiWorkerScopeDecision::kDenyLegacyFixtureInProduction;
    }
    if (!registration.m_bEnabled) {
        return AiWorkerScopeDecision::kDenyRegistrationDisabled;
    }
    if (registration.m_strProjectId != input.m_request.m_strProjectId) {
        return AiWorkerScopeDecision::kDenyProjectMismatch;
    }
    if (!isAiWorkerScopeId(registration.m_strId) ||
        session.m_strWorkerRegistrationId.empty() ||
        session.m_strWorkerRegistrationId != registration.m_strId ||
        session.m_strUserId != registration.m_strUserId) {
        return AiWorkerScopeDecision::kDenyRegistrationMismatch;
    }
    // generation 必须显式固定且逐字一致；缺省即失败关闭。
    if (!isBoundedGeneration(session.m_strCredentialGeneration) ||
        session.m_strCredentialGeneration != registration.m_strCredentialGeneration) {
        return AiWorkerScopeDecision::kDenyGenerationMismatch;
    }
    return AiWorkerScopeDecision::kAllow;
}

// 隔离夹具：只允许显式 legacy fixture + program 会话，且在非生产模式。
inline AiWorkerScopeDecision validateIsolatedFixture(const AiWorkerScopeInput &input) {
    const AiWorkerSessionSnapshot &session = input.m_session;
    const AiWorkerRegistrationSnapshot &registration = input.m_registration;
    if (session.m_strUserId.empty() || !isAiWorkerScopeDigest(session.m_strSessionDigest)) {
        return AiWorkerScopeDecision::kDenyNoIdentity;
    }
    if (session.m_bRevoked) return AiWorkerScopeDecision::kDenySessionRevoked;
    if (input.m_i64NowMs <= 0) return AiWorkerScopeDecision::kDenyContextInvalid;
    // 隔离夹具同样要求正且未来的绝对到期；测试显式设置，不保留缺失即放行。
    if (session.m_i64AbsoluteExpiresMs <= input.m_i64NowMs) {
        return AiWorkerScopeDecision::kDenySessionExpired;
    }
    if (session.m_strProjectId.empty() ||
        session.m_strProjectId != input.m_request.m_strProjectId) {
        return AiWorkerScopeDecision::kDenyProjectMismatch;
    }
    if (!registration.m_bFound) {
        return AiWorkerScopeDecision::kDenyRegistrationMissing;
    }
    if (!registration.m_bLegacyFixture) {
        return AiWorkerScopeDecision::kDenyNotDedicated;
    }
    if (!registration.m_bEnabled) {
        return AiWorkerScopeDecision::kDenyRegistrationDisabled;
    }
    if (registration.m_strProjectId != input.m_request.m_strProjectId ||
        registration.m_strUserId != session.m_strUserId) {
        return AiWorkerScopeDecision::kDenyRegistrationMismatch;
    }
    return AiWorkerScopeDecision::kAllow;
}

// 任务范围 Blob 的双头绑定；生命周期调用不得携带这两个头。
inline AiWorkerScopeDecision validateLeaseHeaders(const AiWorkerIngressRequest &request,
                                                  const AiWorkerIngressRoute &route) {
    if (route.m_eKind == AiWorkerRouteKind::kLeaseScopedBlob) {
        if (!request.m_bHasTaskHeader || !request.m_bHasLeaseHeader) {
            return AiWorkerScopeDecision::kDenyLeaseMissing;
        }
        if (!detail::isExactId(request.m_strTaskIdHeader) ||
            !detail::isExactLeaseToken(request.m_strLeaseTokenHeader)) {
            return AiWorkerScopeDecision::kDenyLeaseInvalid;
        }
        if (!request.m_strExpectedTaskId.empty() &&
            request.m_strTaskIdHeader != request.m_strExpectedTaskId) {
            return AiWorkerScopeDecision::kDenyLeaseTaskMismatch;
        }
        return AiWorkerScopeDecision::kAllow;
    }
    if (request.m_bHasTaskHeader || request.m_bHasLeaseHeader) {
        return AiWorkerScopeDecision::kDenyUnexpectedLeaseHeader;
    }
    return AiWorkerScopeDecision::kAllow;
}

}  // namespace detail

/**
 * @brief 认证入口的纯表面闸门：只判 query、精确路由/方法、固定 task 与绑定头。
 *
 * 不读身份/登记/时间，供认证层在解析凭据后立即拒绝专用范围之外的请求；它与
 * `evaluateAiWorkerScope` 共用同一路由与头规则，避免两处各写一份。
 */
inline AiWorkerScopeDecision classifyAiWorkerIngressSurface(
    const AiWorkerIngressRequest &request) {
    // 专用路由不接受任何 query（包括 project_id 等覆盖参数）。
    if (!request.m_strQuery.empty()) return AiWorkerScopeDecision::kDenyRouteNotAllowed;
    const AiWorkerIngressRoute route =
        parseAiWorkerIngressRoute(request.m_strMethod, request.m_strPath);
    if (route.m_eKind == AiWorkerRouteKind::kDenied) {
        return route.m_bPathRecognized ? AiWorkerScopeDecision::kDenyMethodNotAllowed
                                       : AiWorkerScopeDecision::kDenyRouteNotAllowed;
    }
    // 已绑定 claim 的 task 对生命周期路径同样生效：claim/begin-call/result 的路径 task
    // 必须逐字相等；Blob 路由的 task 在双头校验里比较，使用同一 stable code。
    if (!request.m_strExpectedTaskId.empty() && !route.m_strTaskId.empty() &&
        request.m_strExpectedTaskId != route.m_strTaskId) {
        return AiWorkerScopeDecision::kDenyLeaseTaskMismatch;
    }
    return detail::validateLeaseHeaders(request, route);
}

/**
 * @brief deny-by-default 入口范围判定。
 *
 * 路由先于身份：不在封闭白名单内的任意路径/方法立即拒绝，识别到专用凭据后也不会
 * 回落到普通 API。随后显式区分专用 Worker / 普通 program / browser；生产模式只允许
 * 已通过项目、登记与 generation 绑定的专用 Worker；隔离模式另外允许 legacy fixture。
 */
inline AiWorkerScopeDecision evaluateAiWorkerScope(const AiWorkerScopeInput &input) {
    const AiWorkerScopeDecision eSurface =
        classifyAiWorkerIngressSurface(input.m_request);
    if (eSurface != AiWorkerScopeDecision::kAllow) return eSurface;

    const AiWorkerIdentityKind eIdentity =
        classifyAiWorkerIdentityKind(input.m_session.m_strSessionKind);
    if (eIdentity == AiWorkerIdentityKind::kNone) {
        return AiWorkerScopeDecision::kDenyNoIdentity;
    }
    if (eIdentity == AiWorkerIdentityKind::kUnknown) {
        return AiWorkerScopeDecision::kDenyNoIdentity;
    }

    if (eIdentity == AiWorkerIdentityKind::kDedicatedWorker) {
        return detail::validateDedicatedWorker(input);
    }
    if (parseAiWorkerIngressRoute(input.m_request.m_strMethod, input.m_request.m_strPath)
            .m_eKind == AiWorkerRouteKind::kNextQcTask) {
        return AiWorkerScopeDecision::kDenyNotDedicated;
    }

    // 普通 program/browser 不得进入生产 Worker 范围；识别到 legacy fixture 时给出
    // 明确的生产拒绝码，而不是静默放行。
    if (input.m_eMode != AiWorkerScopeMode::kIsolatedFixture) {
        if (input.m_registration.m_bLegacyFixture) {
            return AiWorkerScopeDecision::kDenyLegacyFixtureInProduction;
        }
        return AiWorkerScopeDecision::kDenyNotDedicated;
    }
    // 隔离模式只允许 program 会话 + 显式 legacy fixture；browser 仍拒绝。
    if (eIdentity != AiWorkerIdentityKind::kProgramSession) {
        return AiWorkerScopeDecision::kDenyNotDedicated;
    }
    return detail::validateIsolatedFixture(input);
}

/**
 * @brief begin-call / 模型花费前的二次判定。
 *
 * 只对 begin-call 路由返回 allow；其余路由拒绝。它复用同一策略，因此准入后发生的
 * 会话撤销、登记停用、过期或 generation 变化会立即阻止花费。
 */
inline AiWorkerScopeDecision recheckAiWorkerScopeBeforeSpend(
    const AiWorkerScopeInput &input) {
    const AiWorkerIngressRoute route =
        parseAiWorkerIngressRoute(input.m_request.m_strMethod, input.m_request.m_strPath);
    if (route.m_eKind != AiWorkerRouteKind::kBeginCall) {
        return AiWorkerScopeDecision::kDenyRouteNotAllowed;
    }
    return evaluateAiWorkerScope(input);
}

}  // namespace sp::engine::ai
