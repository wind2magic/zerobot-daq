/**
 * @file engine_ai_project_activation.cpp
 * @brief cv33 生产单项目 AI 激活与专用 Worker 凭据的管理入口与 apply。
 *
 * 默认关闭：没有激活记录的项目一律拒绝；本文件不自动启用任何项目，也不访问模型。
 * 凭据明文只在签发成功的第一次 HTTP 响应返回；Raft 命令、快照和 MetaState 只保存 SHA-256
 * 摘要。所有写请求要求在线管理员会话、幂等键和精确 cv33。
 */

#include "engine/distributed_engine.h"

#include <cstdint>
#include <exception>
#include <limits>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "common/crypto.h"
#include "common/jsonutil.h"
#include "common/permissions.h"
#include "common/timeutil.h"
#include "engine/ai_config.h"
#include "engine/ai_project_activation.h"
#include "engine/ai_worker_credential.h"
#include "engine/command.h"
#include "engine/engine_internal.h"
#include "engine/keycodec.h"
#include "engine/metastate.h"
#include "engine/webrecord.h"

namespace sp {
namespace engine {
namespace {

constexpr char kActivationTenantPrefix[] = "ai_project_activation_v1:";
constexpr char kActivationDisableTenantPrefix[] = "ai_project_activation_disable_v1:";
constexpr char kCredentialIssueTenantPrefix[] = "ai_worker_credential_issue_v1:";
constexpr char kCredentialIssueQcTenantPrefix[] = "ai_worker_credential_issue_qc_v1:";
constexpr char kCredentialIssueQcEpisodeTenantPrefix[] =
    "ai_worker_credential_issue_qc_episode_v1:";
constexpr char kCredentialIssueQcSyncEpisodeTenantPrefix[] =
    "ai_worker_credential_issue_qc_sync_episode_v1:";
constexpr char kCredentialRevokeTenantPrefix[] = "ai_worker_credential_revoke_v1:";

bool isIdempotencyKeyShape(const std::string &strKey) {
    if (strKey.empty() || strKey.size() > 128) return false;
    for (unsigned char byValue : strKey) {
        if (byValue < 0x20 || byValue > 0x7E) return false;
    }
    return true;
}

bool readString(const Json &jsObject, const char *szKey, std::string &strOut) {
    const auto iter = jsObject.find(szKey);
    if (iter == jsObject.end() || !iter->is_string()) return false;
    strOut = iter->get<std::string>();
    return true;
}

bool readUint64(const Json &jsObject, const char *szKey, std::uint64_t &u64Out) {
    const auto iter = jsObject.find(szKey);
    if (iter == jsObject.end()) return false;
    if (iter->is_number_unsigned()) {
        u64Out = iter->get<std::uint64_t>();
        return true;
    }
    if (iter->is_number_integer()) {
        const std::int64_t i64Value = iter->get<std::int64_t>();
        if (i64Value < 0) return false;
        u64Out = static_cast<std::uint64_t>(i64Value);
        return true;
    }
    return false;
}

bool readInt64(const Json &jsObject, const char *szKey, std::int64_t &i64Out) {
    const auto iter = jsObject.find(szKey);
    if (iter == jsObject.end()) return false;
    if (iter->is_number_unsigned()) {
        const std::uint64_t u64Value = iter->get<std::uint64_t>();
        if (u64Value > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
            return false;
        }
        i64Out = static_cast<std::int64_t>(u64Value);
        return true;
    }
    if (iter->is_number_integer()) {
        i64Out = iter->get<std::int64_t>();
        return true;
    }
    return false;
}

bool exactKeys(const Json &jsObject, const std::vector<std::string> &vAllowed) {
    if (!jsObject.is_object() || jsObject.size() != vAllowed.size()) return false;
    for (const auto &item : jsObject.items()) {
        bool bFound = false;
        for (const auto &strKey : vAllowed) {
            if (item.key() == strKey) {
                bFound = true;
                break;
            }
        }
        if (!bFound) return false;
    }
    return true;
}

constexpr std::size_t kOpenAiConfigRecordMaxBytesLocal = 4096;

/**
 * @brief 绑定摘要是否正好等于旧版六字段（无元数据）的规范摘要。
 *
 * 命中时保持历史 apply 的接受语义：不读取配置键，混合版本节点对旧命令得到同一结果。
 */
bool legacyConfigBindingDigestMatches(const ai::AiProjectActivationConfigBinding &binding) {
    ai::AiProjectConfigSnapshot snapshot;
    snapshot.m_u64Revision = binding.m_u64Revision;
    snapshot.m_strBaseUrl = binding.m_strBaseUrl;
    snapshot.m_strProtocol = binding.m_strProtocol;
    snapshot.m_strModel = binding.m_strModel;
    snapshot.m_strExpectedResponseModel = binding.m_strExpectedResponseModel;
    snapshot.m_strOutputMode = binding.m_strOutputMode;
    snapshot.m_strChatTokenField = binding.m_strChatTokenField;
    return binding.m_strSha256 == ai::aiProjectConfigDigest(snapshot);
}

/**
 * @brief 非旧版摘要必须精确引用绑定 revision 的权威配置记录。
 *
 * 只有配置记录已解析出非 default/non-null 元数据时才允许非旧版摘要；revision、摘要与
 * 全部旧版契约字段必须逐字一致。读取失败/缺失/不一致一律确定性拒绝，避免 apply 写入
 * 无法由当前权威状态复核的激活绑定。
 */
bool activationConfigBindingMatchesLedger(
    MetaState &meta, const ai::AiProjectActivationConfigBinding &binding,
    std::string &strMessage) {
    if (legacyConfigBindingDigestMatches(binding)) return true;
    std::optional<std::string> optRaw;
    try {
        optRaw = meta.getGeneric(MetaState::cfMeta(),
                                 ai::openAiConfigRevisionKey(binding.m_u64Revision));
    } catch (const std::exception &) {
        strMessage = "配置 revision 读取失败";
        return false;
    }
    if (!optRaw.has_value()) {
        strMessage = "绑定的非旧版配置 revision 不存在";
        return false;
    }
    if (optRaw->size() > kOpenAiConfigRecordMaxBytesLocal) {
        strMessage = "配置记录超过字节上限";
        return false;
    }
    ai::AiProjectConfigSnapshot config;
    if (!ai::parseAiProjectConfigRecord(*optRaw, config, strMessage)) return false;
    const bool bHasMetadata =
        (!config.m_strReasoningEffort.empty() &&
         config.m_strReasoningEffort != ai::kOpenAiReasoningEffortDefault) ||
        config.m_optContextWindowTokens.has_value() ||
        config.m_optMaxOutputWindowTokens.has_value();
    if (!bHasMetadata) {
        strMessage = "非旧版配置摘要必须引用已声明元数据的配置";
        return false;
    }
    if (config.m_u64Revision != binding.m_u64Revision ||
        config.m_strSha256 != binding.m_strSha256 ||
        config.m_strBaseUrl != binding.m_strBaseUrl ||
        config.m_strProtocol != binding.m_strProtocol ||
        config.m_strModel != binding.m_strModel ||
        config.m_strExpectedResponseModel != binding.m_strExpectedResponseModel ||
        config.m_strOutputMode != binding.m_strOutputMode ||
        config.m_strChatTokenField != binding.m_strChatTokenField) {
        strMessage = "配置绑定与权威配置 revision/摘要/契约不一致";
        return false;
    }
    return true;
}

Json idempotencyRecordJson(const std::string &strTenant, const std::string &strKey,
                           const std::string &strFingerprint, std::int64_t i64NowMs,
                           const Json &jsResponse, int nStatus) {
    return Json{{"status", nStatus},
                {"response", jsResponse},
                {"fingerprint", strFingerprint},
                {"created_at_ms", i64NowMs},
                {"tenant", strTenant},
                {"key", strKey}};
}

EngineResult translateCommit(const std::optional<std::string> &optResult,
                             int nSuccessStatus = 200) {
    if (!optResult.has_value()) {
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", "提交失败，请重试"}}}}};
    }
    try {
        const Json jsResult = parseJsonStrict(*optResult, "ai production result");
        if (jsResult.value("ok", false)) {
            return {nSuccessStatus, jsResult.value("response", Json::object())};
        }
        const std::string strCode =
            jsResult.value("code", std::string("ai_production_command_failed"));
        int nStatus = 500;
        if (strCode == "invalid_request") {
            nStatus = 400;
        } else if (strCode == "unauthorized") {
            nStatus = 401;
        } else if (strCode == "forbidden") {
            nStatus = 403;
        } else if (strCode == "not_found") {
            nStatus = 404;
        } else if (strCode == "ai_revision_conflict" ||
                   strCode == "ai_invalid_state" ||
                   strCode == "ai_material_drift" ||
                   strCode == "ai_evidence_drift" ||
                   strCode == "idempotency_conflict") {
            nStatus = 409;
        } else if (strCode == "cluster_version_too_old" ||
                   strCode == "predecessor_conf_in_flight" ||
                   strCode == "database_unavailable" ||
                   strCode == "storage_failure") {
            nStatus = 503;
        }
        Json jsError = {{"code", strCode},
                        {"message", jsResult.value("message", std::string())}};
        if (jsResult.contains("response") && jsResult["response"].is_object() &&
            !jsResult["response"].empty()) {
            jsError["details"] = jsResult["response"];
        }
        return {nStatus, {{"error", std::move(jsError)}}};
    } catch (const std::exception &) {
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", "提交结果不可解析"}}}}};
    }
}

bool parseActivationBody(const Json &jsBody, const std::string &strProjectId,
                         Json &jsRecord, std::uint64_t &u64ExpectedRevision,
                         std::string &strMessage,
                         ai::AiProjectActivationPurpose ePurpose,
                         bool bAllowQcEpisode, bool bAllowQcSyncEpisode) {
    const bool bSyncBody = jsBody.contains("camera_keys");
    if (bSyncBody && !bAllowQcSyncEpisode) {
        strMessage = "camera_keys 需要显式 episode_sync 写入通道";
        return false;
    }
    std::vector<std::string> vAllowed = {
        "expected_revision", "authorization_generation", "profile", "config",
        "worker", "labels", "window", "evidence"};
    vAllowed.push_back(bSyncBody ? "camera_keys" : "camera");
    if (!exactKeys(jsBody, vAllowed)) {
        strMessage = "激活请求字段不在白名单内";
        return false;
    }
    if (!readUint64(jsBody, "expected_revision", u64ExpectedRevision)) {
        strMessage = "expected_revision 必须是非负整数";
        return false;
    }
    jsRecord = Json::object();
    for (const char *szKey : {"authorization_generation", "profile", "config", "worker",
                              "labels", "window", "evidence"}) {
        jsRecord[szKey] = jsBody.at(szKey);
    }
    jsRecord[bSyncBody ? "camera_keys" : "camera"] =
        jsBody.at(bSyncBody ? "camera_keys" : "camera");
    // purpose 由路由/命令选择，不信任请求体自报的 kind：QC 路由只能写 QC Profile；
    // 标注路由保持历史行为（body 必须自带合法的 annotation kind），字节语义不变。
    if (!jsRecord["profile"].is_object()) {
        strMessage = "profile 形状不符";
        return false;
    }
    if (ePurpose == ai::AiProjectActivationPurpose::kQc) {
        jsRecord["profile"]["kind"] = ai::aiProjectActivationProfileKind(ePurpose);
    }
    Json jsCandidate = {
        {"schema", ai::kAiProjectActivationSchema},
        {"project_id", strProjectId},
        {"revision", 1},
        {"enabled", true},
    };
    for (const auto &item : jsRecord.items()) jsCandidate[item.key()] = item.value();
    ai::AiProjectActivationRecord record;
    return ai::parseAiProjectActivationRecord(
        canonicalJson(jsCandidate), strProjectId, record, strMessage, ePurpose,
        bAllowQcEpisode, bAllowQcSyncEpisode);
}

Json activationPublicJson(const ai::AiProjectActivationRecord &record,
                          ai::AiProjectActivationPurpose ePurpose,
                          bool bAllowQcEpisode, bool bAllowQcSyncEpisode) {
    std::string strEncoded = ai::encodeAiProjectActivationRecord(
        record, ePurpose, bAllowQcEpisode, bAllowQcSyncEpisode);
    if (strEncoded.empty()) return Json::object();
    try {
        Json js = parseJsonStrict(strEncoded, "activation response");
        js["policy_digest"] = ai::aiProjectActivationPolicyDigest(
            record, ePurpose, bAllowQcEpisode, bAllowQcSyncEpisode);
        return js;
    } catch (const std::exception &) {
        return Json::object();
    }
}

ai::AiProjectActivationPurpose activationPurposeForCommand(const Json &jsCmd) {
    std::string strOp;
    (void)readString(jsCmd, "op", strOp);
    if (strOp == cmd::kAiProjectActivationSetQcV1 ||
        strOp == cmd::kAiProjectActivationDisableQcV1 ||
        strOp == cmd::kAiProjectActivationSetQcEpisodeV1 ||
        strOp == cmd::kAiProjectActivationDisableQcEpisodeV1 ||
        strOp == cmd::kAiProjectActivationSetQcSyncEpisodeV1 ||
        strOp == cmd::kAiProjectActivationDisableQcSyncEpisodeV1) {
        return ai::AiProjectActivationPurpose::kQc;
    }
    std::uint64_t u64Cv = 0;
    if (readUint64(jsCmd, "cv", u64Cv) &&
        (u64Cv == cmd::kAiQcActivationCommandVersion ||
         u64Cv == cmd::kAiQcEpisodeCommandVersion ||
         u64Cv == cmd::kAiQcSyncEpisodeCommandVersion)) {
        return ai::AiProjectActivationPurpose::kQc;
    }
    return ai::AiProjectActivationPurpose::kAnnotation;
}

/** @brief 命令/记录是否属于整段 Episode QC（cv36 或 cv37 同步整段）。 */
bool activationAllowsEpisodeForCommand(const Json &jsCmd) {
    std::string strOp;
    (void)readString(jsCmd, "op", strOp);
    if (strOp == cmd::kAiProjectActivationSetQcEpisodeV1 ||
        strOp == cmd::kAiProjectActivationDisableQcEpisodeV1 ||
        strOp == cmd::kAiProjectActivationSetQcSyncEpisodeV1 ||
        strOp == cmd::kAiProjectActivationDisableQcSyncEpisodeV1) {
        return true;
    }
    std::uint64_t u64Cv = 0;
    return readUint64(jsCmd, "cv", u64Cv) &&
           (u64Cv == cmd::kAiQcEpisodeCommandVersion ||
            u64Cv == cmd::kAiQcSyncEpisodeCommandVersion);
}

/** @brief 命令是否属于三路同步整段 QC（cv37）；只有它允许 camera_keys。 */
bool activationAllowsSyncEpisodeForCommand(const Json &jsCmd) {
    std::string strOp;
    (void)readString(jsCmd, "op", strOp);
    if (strOp == cmd::kAiProjectActivationSetQcSyncEpisodeV1 ||
        strOp == cmd::kAiProjectActivationDisableQcSyncEpisodeV1) {
        return true;
    }
    std::uint64_t u64Cv = 0;
    return readUint64(jsCmd, "cv", u64Cv) &&
           u64Cv == cmd::kAiQcSyncEpisodeCommandVersion;
}

/** @brief 激活 PUT body 声明的 window_us；缺失/非法返回 0。 */
std::uint64_t activationBodyWindowUs(const Json &jsBody) {
    const auto iter = jsBody.find("window");
    if (iter == jsBody.end() || !iter->is_object()) return 0;
    std::uint64_t u64WindowUs = 0;
    if (!readUint64(*iter, "window_us", u64WindowUs)) return 0;
    return u64WindowUs;
}

/**
 * @brief apply 诊断用的最宽当前记录解析：同时接受短窗、整段与三路同步形状。
 *
 * 只用于在 CAS 前区分“真正损坏”与“并发提交的新策略”。调用方随后必须用命令自身的
 * 窄门再做一次解析；窄门失败时返回稳定 ai_revision_conflict，绝不让 cv35/36 命令把
 * 新记录当作可写目标或把 sync scope 写回历史命令。
 */
bool parseCurrentActivationBroad(const std::string &strRaw,
                                 const std::string &strProjectId,
                                 ai::AiProjectActivationPurpose ePurpose,
                                 ai::AiProjectActivationRecord &record,
                                 std::string &strMessage) {
    return ai::parseAiProjectActivationRecord(strRaw, strProjectId, record, strMessage,
                                              ePurpose, /*bAllowQcEpisode=*/true,
                                              /*bAllowQcSyncEpisode=*/true);
}

Json credentialPublicJson(const ai::AiWorkerCredentialRecord &record) {
    return Json{{"session_digest", record.m_strSessionDigest},
                {"user_id", record.m_strUserId},
                {"project_id", record.m_strProjectId},
                {"worker_registration_id", record.m_strWorkerRegistrationId},
                {"credential_generation", record.m_strCredentialGeneration},
                {"scope", record.m_strScope},
                {"issued_at_ms", record.m_i64IssuedAtMs},
                {"expires_at_ms", record.m_i64ExpiresAtMs},
                {"revoked", record.m_bRevoked},
                {"revoked_at_ms",
                 record.m_bHasRevokedAtMs ? Json(record.m_i64RevokedAtMs)
                                          : Json(nullptr)}};
}

bool idempotencyReplay(MetaState &meta, const Json &jsCmd, std::string &strTenant,
                       std::string &strKey, std::string &strFingerprint,
                       std::optional<Json> &optResponse, std::string &strError) {
    strTenant = stringOrEmpty(jsCmd, "idempotency_tenant");
    strKey = stringOrEmpty(jsCmd, "idempotency_key");
    strFingerprint = stringOrEmpty(jsCmd, "idempotency_fingerprint");
    if (strTenant.empty() || strKey.empty() || strFingerprint.empty()) {
        strError = "缺少幂等上下文";
        return false;
    }
    // MetaState::getIdempotencyRecord 在损坏/读取失败时不可区分；调用方按未命中处理会
    // 重复签发。这里用 getIdempotencyRecord，记录存在时严格比对指纹。
    const auto optExisting = meta.getIdempotencyRecord(strTenant, strKey);
    if (optExisting.has_value()) {
        std::string strStored;
        if (!readString(*optExisting, "fingerprint", strStored)) {
            strError = "既有幂等记录不可解析";
            return false;
        }
        if (strStored != strFingerprint) {
            strError = "同幂等键的请求内容不同";
            return false;
        }
        optResponse = (*optExisting).value("response", Json::object());
    }
    return true;
}

}  // namespace

bool DistributedEngine::aiProductionAdminContext(const Json &jsCmd, std::string &strUser,
                                                 std::string &strSession,
                                                 std::int64_t &i64NowMs,
                                                 std::string &strCode,
                                                 std::string &strMessage) {
    const auto iterAuth = jsCmd.find("request_authorization");
    if (iterAuth == jsCmd.end() || !iterAuth->is_object()) {
        strCode = "forbidden";
        strMessage = "缺少管理员会话上下文";
        return false;
    }
    const Json &jsAuth = *iterAuth;
    std::string strProject;
    std::string strPermission;
    if (!readString(jsAuth, "project_id", strProject) ||
        !readString(jsAuth, "user_id", strUser) ||
        !readString(jsAuth, "session_digest", strSession) ||
        !readString(jsAuth, "permission", strPermission) ||
        !readInt64(jsAuth, "now_ms", i64NowMs) || !strProject.empty() ||
        strUser.empty() || strSession.empty() || strPermission != "admin") {
        strCode = "invalid_request";
        strMessage = "管理员授权上下文非法";
        return false;
    }
    if (!workflowActorAllowed("", strUser, strSession, "admin", i64NowMs)) {
        strCode = "forbidden";
        strMessage = "需要当前有效的管理员会话";
        return false;
    }
    return true;
}

EngineResult DistributedEngine::aiProjectActivationGet(const std::string &strProjectId,
                                                       bool bQc) {
    const ai::AiProjectActivationPurpose ePurpose =
        bQc ? ai::AiProjectActivationPurpose::kQc
            : ai::AiProjectActivationPurpose::kAnnotation;
    const bool bAllowQcEpisode = bQc;
    const bool bAllowQcSyncEpisode = bQc;
    if (!ensureFreshRead()) {
        return {503, {{"error", {{"code", "service_unavailable"},
                                 {"message", "元数据未跟上 Leader，请重试"}}}}};
    }
    const auto read = ai::readAiProjectActivation(
        *m_meta, strProjectId, ePurpose, bAllowQcEpisode, bAllowQcSyncEpisode);
    if (read.m_eStatus == ai::AiProjectActivationReadStatus::kAbsent) {
        if (!m_meta->getProjectRecord(strProjectId).has_value()) {
            return {404, {{"error", {{"code", "not_found"}, {"message", "项目不存在"}}}}};
        }
        return {200, {{"project_id", strProjectId}, {"revision", 0},
                      {"enabled", false}, {"effective", false}}};
    }
    if (read.m_eStatus != ai::AiProjectActivationReadStatus::kOk) {
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", read.m_strMessage}}}}};
    }
    Json jsResponse = activationPublicJson(read.m_record, ePurpose, bAllowQcEpisode,
                                           bAllowQcSyncEpisode);
    if (!read.m_record.m_bEnabled) {
        jsResponse["effective"] = false;
    } else {
        const auto evaluation = ai::evaluateProjectAiActivation(
            *m_meta, strProjectId, epochMsNow(), ePurpose, bAllowQcEpisode,
            bAllowQcSyncEpisode);
        if (evaluation.m_bAllowed && evaluation.m_record.m_u64Revision != read.m_record.m_u64Revision) {
            return {409, {{"error", {{"code", "ai_revision_conflict"},
                                     {"message", "项目授权已更新，请重新读取"}}}}};
        }
        const bool bSupportedModel = read.m_record.m_config.m_strModel == "deepseek-v4.1-flash" &&
            read.m_record.m_config.m_strExpectedResponseModel == "deepseek-v4.1-flash";
        jsResponse["effective"] = evaluation.m_bAllowed && bSupportedModel;
        if (!evaluation.m_bAllowed) {
            jsResponse["execution_blocker"] = {{"code", evaluation.m_strCode},
                                              {"message", evaluation.m_strMessage}};
        } else if (!bSupportedModel) {
            jsResponse["execution_blocker"] = {{"code", "ai_protocol_execution_not_implemented"},
                                              {"message", "项目试点仅支持 deepseek-v4.1-flash"}};
        }
    }
    return {200, std::move(jsResponse)};
}

EngineResult DistributedEngine::aiProjectActivationPut(
    const std::string &strUserId, const std::string &strSessionDigest,
    const std::string &strProjectId, const Json &jsRequest,
    const std::string &strIdempotencyKey, bool bQc) {
    const ai::AiProjectActivationPurpose ePurpose =
        bQc ? ai::AiProjectActivationPurpose::kQc
            : ai::AiProjectActivationPurpose::kAnnotation;
    const bool bBodySync = bQc && jsRequest.contains("camera_keys");
    bool bCurrentQcSync = false;
    bool bCurrentQcEpisode = false;
    if (bQc) {
        // 读取当前记录时同时允许 cv36/cv37 形状，只用于选择能解析它的写通道；新记录的
        // 策略仍只由请求体决定，不会因为“当前是同步记录”而隐式放大范围。
        const auto read = ai::readAiProjectActivation(
            *m_meta, strProjectId, ai::AiProjectActivationPurpose::kQc,
            /*bAllowQcEpisode=*/true, /*bAllowQcSyncEpisode=*/true);
        if (read.m_eStatus == ai::AiProjectActivationReadStatus::kOk) {
            bCurrentQcSync = ai::aiProjectActivationQcIsSyncPolicy(read.m_record);
            bCurrentQcEpisode =
                ai::aiProjectActivationQcIsEpisodePolicy(read.m_record);
        }
    }
    const bool bSyncChannel = bBodySync || bCurrentQcSync;
    const bool bAllowQcEpisode =
        bQc && (bSyncChannel || bCurrentQcEpisode ||
                activationBodyWindowUs(jsRequest) >
                    ai::kAiProjectActivationMaxWindowUs);
    const bool bAllowQcSyncEpisode = bQc && bSyncChannel;
    if (strUserId.empty() || strSessionDigest.empty()) {
        return {401, {{"error", {{"code", "unauthorized"},
                                 {"message", "需要管理员登录会话"}}}}};
    }
    if (!isIdempotencyKeyShape(strIdempotencyKey)) {
        return {400, {{"error", {{"code", "invalid_request"},
                                 {"message", "Idempotency-Key 必须是 1–128 个可打印 ASCII"}}}}};
    }
    Json jsRecord;
    std::uint64_t u64Expected = 0;
    std::string strMessage;
    if (!parseActivationBody(jsRequest, strProjectId, jsRecord, u64Expected,
                              strMessage, ePurpose, bAllowQcEpisode,
                              bAllowQcSyncEpisode)) {
        return {400, {{"error", {{"code", "invalid_request"}, {"message", strMessage}}}}};
    }
    // Attribute the declaration to the authenticated administrator, not a name
    // supplied by the request body.
    jsRecord["evidence"]["attested_by"] = strUserId;
    Json jsFingerprint =
        Json{{"project_id", strProjectId},
             {"expected_revision", u64Expected},
             {"record", jsRecord}};
    if (bQc) {
        jsFingerprint["purpose"] =
            ai::aiProjectActivationProfileKind(ePurpose);
        // scope 只来自不可变请求意图（camera_keys 或 window_us>5s），不能来自“当前
        // 是否宽/同步记录”的过渡状态：降级请求的指纹必须由新记录本身决定。
        if (bBodySync) {
            jsFingerprint["scope"] =
                ai::kAiProjectActivationQcScopeEpisodeSync;
        } else if (activationBodyWindowUs(jsRecord) >
                   ai::kAiProjectActivationMaxWindowUs) {
            jsFingerprint["scope"] = ai::kAiProjectActivationQcScopeEpisode;
        }
    }
    const std::string strFingerprint = sha256Hex(canonicalJson(jsFingerprint));
    const std::string strTenant = std::string(kActivationTenantPrefix) + strUserId +
                                  ":" + strProjectId +
                                  (bQc ? ":" + std::string(ai::aiProjectActivationProfileKind(ePurpose))
                                       : std::string());
    Json jsCmd = {{"op", bQc ? (bSyncChannel
                                    ? cmd::kAiProjectActivationSetQcSyncEpisodeV1
                                    : (bAllowQcEpisode
                                           ? cmd::kAiProjectActivationSetQcEpisodeV1
                                           : cmd::kAiProjectActivationSetQcV1))
                             : cmd::kAiProjectActivationSetV1},
                  {"cv", bQc ? (bSyncChannel
                                    ? cmd::kAiQcSyncEpisodeCommandVersion
                                    : (bAllowQcEpisode
                                           ? cmd::kAiQcEpisodeCommandVersion
                                           : cmd::kAiQcActivationCommandVersion))
                             : cmd::kAiProductionCommandVersion},
                  {"project_id", strProjectId},
                  {"expected_revision", u64Expected},
                  {"record", jsRecord},
                  {"idempotency_key", strIdempotencyKey},
                  {"idempotency_tenant", strTenant},
                  {"idempotency_fingerprint", strFingerprint},
                  {"request_authorization",
                   Json{{"project_id", ""},
                        {"user_id", strUserId},
                        {"session_digest", strSessionDigest},
                        {"permission", "admin"},
                        {"now_ms", epochMsNow()}}}};
    return translateCommit(commit(dumpJson(jsCmd)));
}

EngineResult DistributedEngine::aiProjectActivationDisable(
    const std::string &strUserId, const std::string &strSessionDigest,
    const std::string &strProjectId, std::uint64_t u64ExpectedRevision,
    const std::string &strIdempotencyKey, bool bQc) {
    const ai::AiProjectActivationPurpose ePurpose =
        bQc ? ai::AiProjectActivationPurpose::kQc
            : ai::AiProjectActivationPurpose::kAnnotation;
    bool bAllowQcEpisode = false;
    bool bAllowQcSyncEpisode = false;
    if (bQc) {
        const auto read = ai::readAiProjectActivation(
            *m_meta, strProjectId, ai::AiProjectActivationPurpose::kQc,
            /*bAllowQcEpisode=*/true, /*bAllowQcSyncEpisode=*/true);
        if (read.m_eStatus == ai::AiProjectActivationReadStatus::kOk) {
            bAllowQcSyncEpisode =
                ai::aiProjectActivationQcIsSyncPolicy(read.m_record);
            bAllowQcEpisode = bAllowQcSyncEpisode ||
                              ai::aiProjectActivationQcIsEpisodePolicy(read.m_record);
        }
    }
    if (strUserId.empty() || strSessionDigest.empty()) {
        return {401, {{"error", {{"code", "unauthorized"},
                                 {"message", "需要管理员登录会话"}}}}};
    }
    if (!isIdempotencyKeyShape(strIdempotencyKey)) {
        return {400, {{"error", {{"code", "invalid_request"},
                                 {"message", "Idempotency-Key 必须是 1–128 个可打印 ASCII"}}}}};
    }
    const std::string strTenant = std::string(kActivationDisableTenantPrefix) +
                                  strUserId + ":" + strProjectId +
                                  (bQc ? ":" + std::string(ai::aiProjectActivationProfileKind(ePurpose))
                                       : std::string());
    Json jsFingerprint =
        Json{{"project_id", strProjectId},
             {"expected_revision", u64ExpectedRevision}};
    if (bQc) {
        // Disable 请求没有“期望 scope”；保持 cv35 历史指纹形状，op/version 可不同。
        jsFingerprint["purpose"] =
            ai::aiProjectActivationProfileKind(ePurpose);
    }
    const std::string strFingerprint = sha256Hex(canonicalJson(jsFingerprint));
    Json jsCmd = {{"op",
                   bQc ? (bAllowQcSyncEpisode
                              ? cmd::kAiProjectActivationDisableQcSyncEpisodeV1
                              : (bAllowQcEpisode
                                     ? cmd::kAiProjectActivationDisableQcEpisodeV1
                                     : cmd::kAiProjectActivationDisableQcV1))
                        : cmd::kAiProjectActivationDisableV1},
                  {"cv",
                   bQc ? (bAllowQcSyncEpisode
                              ? cmd::kAiQcSyncEpisodeCommandVersion
                              : (bAllowQcEpisode
                                     ? cmd::kAiQcEpisodeCommandVersion
                                     : cmd::kAiQcActivationCommandVersion))
                        : cmd::kAiProductionCommandVersion},
                  {"project_id", strProjectId},
                  {"expected_revision", u64ExpectedRevision},
                  {"idempotency_key", strIdempotencyKey},
                  {"idempotency_tenant", strTenant},
                  {"idempotency_fingerprint", strFingerprint},
                  {"request_authorization",
                   Json{{"project_id", ""},
                        {"user_id", strUserId},
                        {"session_digest", strSessionDigest},
                        {"permission", "admin"},
                        {"now_ms", epochMsNow()}}}};
    return translateCommit(commit(dumpJson(jsCmd)));
}

EngineResult DistributedEngine::aiWorkerCredentialIssue(
    const std::string &strUserId, const std::string &strSessionDigest,
    const std::string &strWorkerId, const Json &jsRequest,
    const std::string &strIdempotencyKey) {
    if (strUserId.empty() || strSessionDigest.empty()) {
        return {401, {{"error", {{"code", "unauthorized"},
                                 {"message", "需要管理员登录会话"}}}}};
    }
    if (!isIdempotencyKeyShape(strIdempotencyKey)) {
        return {400, {{"error", {{"code", "invalid_request"},
                                 {"message", "Idempotency-Key 必须是 1–128 个可打印 ASCII"}}}}};
    }
    if (!exactKeys(jsRequest,
                   {"expected_registration_revision", "expires_at_ms", "purpose"})) {
        if (!exactKeys(jsRequest,
                       {"expected_registration_revision", "expires_at_ms"})) {
            return {400, {{"error", {{"code", "invalid_request"},
                                     {"message", "签发请求字段必须恰为 expected_registration_revision/expires_at_ms[/purpose]"}}}}};
        }
    }
    std::string strPurpose = "annotation";
    if (jsRequest.contains("purpose") &&
        (!readString(jsRequest, "purpose", strPurpose) ||
         (strPurpose != "annotation" && strPurpose != "qc"))) {
        return {400, {{"error", {{"code", "invalid_request"},
                                 {"message", "purpose 只接受 annotation/qc"}}}}};
    }
    const bool bQcIssue = strPurpose == "qc";
    bool bQcEpisode = false;
    bool bQcSyncEpisode = false;
    if (bQcIssue) {
        const auto optRegRaw = m_meta->getGeneric(
            MetaState::cfMeta(), ai::aiWorkerRegistrationKey(strWorkerId));
        ai::AiWorkerRegistrationRecord registration;
        if (optRegRaw.has_value() &&
            ai::parseAiWorkerRegistrationRecord(*optRegRaw, registration)) {
            const auto read = ai::readAiProjectActivation(
                *m_meta, registration.m_strProjectId,
                ai::AiProjectActivationPurpose::kQc,
                /*bAllowQcEpisode=*/true, /*bAllowQcSyncEpisode=*/true);
            if (read.m_eStatus == ai::AiProjectActivationReadStatus::kOk) {
                bQcSyncEpisode =
                    ai::aiProjectActivationQcIsSyncPolicy(read.m_record);
                bQcEpisode = bQcSyncEpisode ||
                             ai::aiProjectActivationQcIsEpisodePolicy(read.m_record);
            }
        }
    }
    std::uint64_t u64Expected = 0;
    std::int64_t i64Expires = 0;
    if (!readUint64(jsRequest, "expected_registration_revision", u64Expected) ||
        !readInt64(jsRequest, "expires_at_ms", i64Expires) ||
        u64Expected == 0 || i64Expires <= 0) {
        return {400, {{"error", {{"code", "invalid_request"},
                                 {"message", "expected_registration_revision/expires_at_ms 非法"}}}}};
    }
    // 专用 bearer 必须是 128 位小写十六进制（两个独立 64hex randomToken 拼接），与
    // owner-only ai_task_cli.py 的严格读取器一致；发给网关的只有 SHA-256 摘要。
    const std::string strToken = randomToken() + randomToken();
    const std::string strDigest = tokenDigest(strToken);
    const std::int64_t i64Issued = epochMsNow();
    const std::string strTenant =
        std::string(bQcIssue
                        ? (bQcSyncEpisode
                               ? kCredentialIssueQcSyncEpisodeTenantPrefix
                               : (bQcEpisode
                                      ? kCredentialIssueQcEpisodeTenantPrefix
                                      : kCredentialIssueQcTenantPrefix))
                        : kCredentialIssueTenantPrefix) +
        strUserId + ":" + strWorkerId;
    Json jsFingerprint =
        bQcIssue
            ? Json{{"worker_registration_id", strWorkerId},
                   {"session_digest", strDigest},
                   {"expected_registration_revision", u64Expected},
                   {"issued_at_ms", i64Issued},
                   {"expires_at_ms", i64Expires},
                   {"purpose", "qc"}}
            : Json{{"worker_registration_id", strWorkerId},
                   {"session_digest", strDigest},
                   {"expected_registration_revision", u64Expected},
                   {"issued_at_ms", i64Issued},
                   {"expires_at_ms", i64Expires}};
    if (bQcSyncEpisode) {
        jsFingerprint["scope"] = ai::kAiProjectActivationQcScopeEpisodeSync;
    } else if (bQcEpisode) {
        jsFingerprint["scope"] = ai::kAiProjectActivationQcScopeEpisode;
    }
    const std::string strFingerprint = sha256Hex(canonicalJson(jsFingerprint));
    Json jsCmd = {{"op", bQcIssue
                              ? (bQcSyncEpisode
                                     ? cmd::kAiWorkerCredentialIssueQcSyncEpisodeV1
                                     : (bQcEpisode
                                            ? cmd::kAiWorkerCredentialIssueQcEpisodeV1
                                            : cmd::kAiWorkerCredentialIssueQcV1))
                              : cmd::kAiWorkerCredentialIssueV1},
                  {"cv", bQcIssue
                             ? (bQcSyncEpisode
                                    ? cmd::kAiQcSyncEpisodeCommandVersion
                                    : (bQcEpisode
                                           ? cmd::kAiQcEpisodeCommandVersion
                                           : cmd::kAiQcActivationCommandVersion))
                             : cmd::kAiProductionCommandVersion},
                  {"worker_registration_id", strWorkerId},
                  {"session_digest", strDigest},
                  {"expected_registration_revision", u64Expected},
                  {"issued_at_ms", i64Issued},
                  {"expires_at_ms", i64Expires},
                  {"idempotency_key", strIdempotencyKey},
                  {"idempotency_tenant", strTenant},
                  {"idempotency_fingerprint", strFingerprint},
                  {"request_authorization",
                   Json{{"project_id", ""},
                        {"user_id", strUserId},
                        {"session_digest", strSessionDigest},
                        {"permission", "admin"},
                        {"now_ms", i64Issued}}}};
    EngineResult result = translateCommit(commit(dumpJson(jsCmd)), 201);
    if (result.m_nStatus == 201 && result.m_jsBody.is_object()) {
        result.m_jsBody["token"] = strToken;
    }
    return result;
}

EngineResult DistributedEngine::aiWorkerCredentialRevoke(
    const std::string &strUserId, const std::string &strSessionDigest,
    const std::string &strWorkerId, const Json &jsRequest,
    const std::string &strIdempotencyKey) {
    if (strUserId.empty() || strSessionDigest.empty()) {
        return {401, {{"error", {{"code", "unauthorized"},
                                 {"message", "需要管理员登录会话"}}}}};
    }
    if (!isIdempotencyKeyShape(strIdempotencyKey)) {
        return {400, {{"error", {{"code", "invalid_request"},
                                 {"message", "Idempotency-Key 必须是 1–128 个可打印 ASCII"}}}}};
    }
    if (!exactKeys(jsRequest, {"session_digest", "expected_generation"})) {
        return {400, {{"error", {{"code", "invalid_request"},
                                 {"message", "撤销请求字段必须恰为 session_digest/expected_generation"}}}}};
    }
    std::string strDigest;
    std::uint64_t u64Expected = 0;
    if (!readString(jsRequest, "session_digest", strDigest) ||
        !readUint64(jsRequest, "expected_generation", u64Expected) ||
        !ai::isAiWorkerCredentialDigest(strDigest) || u64Expected == 0) {
        return {400, {{"error", {{"code", "invalid_request"},
                                 {"message", "session_digest/expected_generation 非法"}}}}};
    }
    const std::int64_t i64Revoked = epochMsNow();
    const std::string strTenant = std::string(kCredentialRevokeTenantPrefix) + strUserId +
                                  ":" + strDigest;
    const std::string strFingerprint = sha256Hex(canonicalJson(
        Json{{"worker_registration_id", strWorkerId},
             {"session_digest", strDigest},
             {"expected_generation", u64Expected},
             {"revoked_at_ms", i64Revoked}}));
    Json jsCmd = {{"op", cmd::kAiWorkerCredentialRevokeV1},
                  {"cv", cmd::kAiProductionCommandVersion},
                  {"worker_registration_id", strWorkerId},
                  {"session_digest", strDigest},
                  {"expected_generation", u64Expected},
                  {"revoked_at_ms", i64Revoked},
                  {"idempotency_key", strIdempotencyKey},
                  {"idempotency_tenant", strTenant},
                  {"idempotency_fingerprint", strFingerprint},
                  {"request_authorization",
                   Json{{"project_id", ""},
                        {"user_id", strUserId},
                        {"session_digest", strSessionDigest},
                        {"permission", "admin"},
                        {"now_ms", i64Revoked}}}};
    return translateCommit(commit(dumpJson(jsCmd)));
}

std::string DistributedEngine::applyAiProjectActivationSetV1(const Json &jsCmd) {
    const ai::AiProjectActivationPurpose ePurpose = activationPurposeForCommand(jsCmd);
    const bool bAllowQcEpisode = activationAllowsEpisodeForCommand(jsCmd);
    const bool bAllowQcSyncEpisode = activationAllowsSyncEpisodeForCommand(jsCmd);
    std::string strUser;
    std::string strSession;
    std::int64_t i64NowMs = 0;
    std::string strCode;
    std::string strMessage;
    if (!aiProductionAdminContext(jsCmd, strUser, strSession, i64NowMs, strCode,
                                  strMessage)) {
        return applyResult(false, strCode, strMessage, Json::object());
    }
    if (!exactKeys(jsCmd,
                   {"op", "cv", "project_id", "expected_revision", "record",
                    "idempotency_key", "idempotency_tenant",
                    "idempotency_fingerprint", "request_authorization"})) {
        return applyResult(false, "invalid_request", "激活命令字段不在白名单内",
                           Json::object());
    }
    std::string strProjectId;
    std::uint64_t u64Expected = 0;
    const auto iterRecord = jsCmd.find("record");
    if (!readString(jsCmd, "project_id", strProjectId) ||
        !readUint64(jsCmd, "expected_revision", u64Expected) ||
        iterRecord == jsCmd.end() || !iterRecord->is_object() ||
        !ai::isAiProjectActivationProjectId(strProjectId)) {
        return applyResult(false, "invalid_request", "激活命令字段缺失或非法",
                           Json::object());
    }
    std::string strTenant;
    std::string strKey;
    std::string strFingerprint;
    std::optional<Json> optReplay;
    if (!idempotencyReplay(*m_meta, jsCmd, strTenant, strKey, strFingerprint,
                           optReplay, strMessage)) {
        return applyResult(false, "idempotency_conflict", strMessage, Json::object());
    }
    if (optReplay.has_value()) {
        return applyResult(true, std::string(), std::string(), *optReplay);
    }
    if (!m_meta->getProjectRecord(strProjectId).has_value()) {
        return applyResult(false, "not_found", "项目不存在", Json::object());
    }
    const std::string strProjectSegment = encodeSegment(strProjectId);
    if (m_meta->getGeneric(MetaState::cfMeta(), "ai/admission/" + strProjectSegment).has_value() ||
        m_meta->getGeneric(MetaState::cfMeta(), "ai/isolated/" + strProjectSegment).has_value()) {
        return applyResult(false, "ai_invalid_state", "隔离试验项目不能转换为正式外发项目",
                           Json::object());
    }
    Json jsCandidate = {
        {"schema", ai::kAiProjectActivationSchema},
        {"project_id", strProjectId},
        {"revision", 1},
        {"enabled", true},
    };
    for (const auto &item : iterRecord->items()) jsCandidate[item.key()] = item.value();
    if (!jsCandidate["profile"].is_object()) {
        return applyResult(false, "invalid_request", "profile 形状不符", Json::object());
    }
    if (ePurpose == ai::AiProjectActivationPurpose::kQc) {
        jsCandidate["profile"]["kind"] = ai::aiProjectActivationProfileKind(ePurpose);
    }
    ai::AiProjectActivationRecord next;
    if (!ai::parseAiProjectActivationRecord(canonicalJson(jsCandidate), strProjectId,
                                            next, strMessage, ePurpose,
                                            bAllowQcEpisode,
                                            bAllowQcSyncEpisode)) {
        return applyResult(false, "invalid_request", strMessage, Json::object());
    }
    // cv36 是整段/回退短窗的过渡写入通道；记录的有效 policy 由 window_us 决定。
    // 旧版摘要保持历史接受语义；非旧版摘要必须精确绑定到绑定 revision 的权威配置记录。
    if (!activationConfigBindingMatchesLedger(*m_meta, next.m_config, strMessage)) {
        return applyResult(false, "invalid_request", strMessage, Json::object());
    }
    const std::string strRecordKey = ai::aiProjectActivationKey(strProjectId, ePurpose);
    std::optional<std::string> optCurrent;
    try {
        optCurrent = m_meta->getGeneric(MetaState::cfMeta(), strRecordKey);
    } catch (const std::exception &) {
        return applyStorageFailureResult("激活记录读取失败");
    }
    std::uint64_t u64CurrentRevision = 0;
    if (optCurrent.has_value()) {
        if (optCurrent->size() > ai::kAiProjectActivationMaxRecordBytes) {
            return applyStorageFailureResult("激活记录超过字节上限");
        }
        // 用最宽形状诊断当前记录：合法但比本命令更新的策略（例如并发 cv37 sync）
        // 不是损坏；窄门解析失败必须返回稳定冲突，避免 apply 以 storage failure
        // 进入确定性重试。命令的 next 仍只用本命令的窄门解析，历史 cv35/36 不能写
        // sync scope。
        ai::AiProjectActivationRecord current;
        if (!parseCurrentActivationBroad(*optCurrent, strProjectId, ePurpose, current,
                                         strMessage)) {
            return applyStorageFailureResult("激活记录损坏");
        }
        ai::AiProjectActivationRecord currentNarrow;
        if (!ai::parseAiProjectActivationRecord(*optCurrent, strProjectId, currentNarrow,
                                                strMessage, ePurpose, bAllowQcEpisode,
                                                bAllowQcSyncEpisode)) {
            return applyResult(false, "ai_revision_conflict",
                               "当前激活策略比该命令更新，请重新读取后使用对应版本重试",
                               Json{{"current_revision", current.m_u64Revision}});
        }
        u64CurrentRevision = current.m_u64Revision;
        next.m_u64Revision = current.m_u64Revision + 1;
    } else {
        next.m_u64Revision = 1;
    }
    const ai::AiProjectActivationWritePlan plan =
        ai::planAiProjectActivationWrite(optCurrent, next, u64Expected, ePurpose,
                                         bAllowQcEpisode, bAllowQcSyncEpisode);
    if (!plan.m_bReady) {
        std::string strApplyCode = "ai_invalid_state";
        if (plan.m_strCode == ai::kAiProjectActivationCodeWriteConflict) {
            strApplyCode = "ai_revision_conflict";
        } else if (plan.m_strCode == ai::kAiProjectActivationCodeWriteInvalid) {
            strApplyCode = "invalid_request";
        } else if (plan.m_strCode ==
                   ai::kAiProjectActivationCodeWriteMaterialDrift) {
            strApplyCode = "ai_material_drift";
        } else if (plan.m_strCode ==
                   ai::kAiProjectActivationCodeEvidenceDrift) {
            strApplyCode = "ai_evidence_drift";
        }
        return applyResult(false, strApplyCode, plan.m_strMessage,
                           Json{{"current_revision", u64CurrentRevision}});
    }
    const Json jsResponse = activationPublicJson(next, ePurpose, bAllowQcEpisode,
                                                 bAllowQcSyncEpisode);
    std::vector<MetaState::RawWrite> vWrites;
    vWrites.push_back(MetaState::rawPut(MetaState::cfMeta(), plan.m_strKey,
                                        plan.m_strValue));
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfIdempotency(), keyIdempotency(strTenant, strKey),
        canonicalJson(idempotencyRecordJson(strTenant, strKey, strFingerprint,
                                            i64NowMs, jsResponse, 200))));
    if (!m_meta->applyBatch(vWrites)) {
        return applyStorageFailureResult("激活记录落盘失败");
    }
    return applyResult(true, std::string(), std::string(), jsResponse);
}

std::string DistributedEngine::applyAiProjectActivationDisableV1(const Json &jsCmd) {
    const ai::AiProjectActivationPurpose ePurpose = activationPurposeForCommand(jsCmd);
    const bool bAllowQcEpisode = activationAllowsEpisodeForCommand(jsCmd);
    const bool bAllowQcSyncEpisode = activationAllowsSyncEpisodeForCommand(jsCmd);
    std::string strUser;
    std::string strSession;
    std::int64_t i64NowMs = 0;
    std::string strCode;
    std::string strMessage;
    if (!aiProductionAdminContext(jsCmd, strUser, strSession, i64NowMs, strCode,
                                  strMessage)) {
        return applyResult(false, strCode, strMessage, Json::object());
    }
    if (!exactKeys(jsCmd,
                   {"op", "cv", "project_id", "expected_revision",
                    "idempotency_key", "idempotency_tenant",
                    "idempotency_fingerprint", "request_authorization"})) {
        return applyResult(false, "invalid_request", "停用命令字段不在白名单内",
                           Json::object());
    }
    std::string strProjectId;
    std::uint64_t u64Expected = 0;
    if (!readString(jsCmd, "project_id", strProjectId) ||
        !readUint64(jsCmd, "expected_revision", u64Expected) ||
        !ai::isAiProjectActivationProjectId(strProjectId)) {
        return applyResult(false, "invalid_request", "停用命令字段缺失或非法",
                           Json::object());
    }
    std::string strTenant;
    std::string strKey;
    std::string strFingerprint;
    std::optional<Json> optReplay;
    if (!idempotencyReplay(*m_meta, jsCmd, strTenant, strKey, strFingerprint,
                           optReplay, strMessage)) {
        return applyResult(false, "idempotency_conflict", strMessage, Json::object());
    }
    if (optReplay.has_value()) {
        return applyResult(true, std::string(), std::string(), *optReplay);
    }
    std::optional<std::string> optCurrent;
    try {
        optCurrent = m_meta->getGeneric(
            MetaState::cfMeta(), ai::aiProjectActivationKey(strProjectId, ePurpose));
    } catch (const std::exception &) {
        return applyStorageFailureResult("激活记录读取失败");
    }
    if (!optCurrent.has_value()) {
        return applyResult(false, "not_found", "项目 AI 激活不存在", Json::object());
    }
    if (optCurrent->size() > ai::kAiProjectActivationMaxRecordBytes) {
        return applyStorageFailureResult("激活记录超过字节上限");
    }
    // 先用最宽形状确认记录本身仍可解析：真正损坏才是 storage failure。若记录是并发
    // 提交的更新策略（例如 cv37 sync）而该 cv35/36 命令无法解析它，必须返回稳定业务
    // 冲突让客户端重读，而不是把合法记录误报为损坏并触发无限重试。
    ai::AiProjectActivationRecord currentBroad;
    if (!parseCurrentActivationBroad(*optCurrent, strProjectId, ePurpose, currentBroad,
                                     strMessage)) {
        return applyStorageFailureResult("激活记录损坏");
    }
    ai::AiProjectActivationRecord currentNarrow;
    if (!ai::parseAiProjectActivationRecord(*optCurrent, strProjectId, currentNarrow,
                                            strMessage, ePurpose, bAllowQcEpisode,
                                            bAllowQcSyncEpisode)) {
        return applyResult(false, "ai_revision_conflict",
                           "当前激活策略比该命令更新，请重新读取后使用对应版本重试",
                           Json{{"current_revision", currentBroad.m_u64Revision}});
    }
    const ai::AiProjectActivationWritePlan plan =
        ai::planAiProjectActivationRevoke(optCurrent, strProjectId, u64Expected, ePurpose,
                                          bAllowQcEpisode, bAllowQcSyncEpisode);
    if (!plan.m_bReady) {
        std::string strApplyCode = "ai_invalid_state";
        if (plan.m_strCode == ai::kAiProjectActivationCodeWriteConflict) {
            strApplyCode = "ai_revision_conflict";
        } else if (plan.m_strCode ==
                   ai::kAiProjectActivationCodeWriteInvalid) {
            strApplyCode = "invalid_request";
        } else if (plan.m_strCode ==
                   ai::kAiProjectActivationCodeRevokeNotActive) {
            strApplyCode = "ai_invalid_state";
        }
        ai::AiProjectActivationRecord current;
        if (ai::parseAiProjectActivationRecord(*optCurrent, strProjectId, current,
                                               strMessage, ePurpose,
                                               bAllowQcEpisode,
                                               bAllowQcSyncEpisode)) {
            return applyResult(false, strApplyCode, plan.m_strMessage,
                               Json{{"current_revision", current.m_u64Revision}});
        }
        return applyResult(false, strApplyCode, plan.m_strMessage, Json::object());
    }
    ai::AiProjectActivationRecord next;
    if (!ai::parseAiProjectActivationRecord(plan.m_strValue, strProjectId, next,
                                            strMessage, ePurpose, bAllowQcEpisode,
                                            bAllowQcSyncEpisode)) {
        return applyStorageFailureResult("停用记录编码失败");
    }
    const Json jsResponse = activationPublicJson(next, ePurpose, bAllowQcEpisode,
                                                 bAllowQcSyncEpisode);
    std::vector<MetaState::RawWrite> vWrites;
    vWrites.push_back(MetaState::rawPut(MetaState::cfMeta(), plan.m_strKey,
                                        plan.m_strValue));
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfIdempotency(), keyIdempotency(strTenant, strKey),
        canonicalJson(idempotencyRecordJson(strTenant, strKey, strFingerprint,
                                            i64NowMs, jsResponse, 200))));
    if (!m_meta->applyBatch(vWrites)) {
        return applyStorageFailureResult("停用记录落盘失败");
    }
    return applyResult(true, std::string(), std::string(), jsResponse);
}

std::string DistributedEngine::applyAiWorkerCredentialIssueV1(const Json &jsCmd) {
    std::string strOperator;
    std::string strSession;
    std::int64_t i64NowMs = 0;
    std::string strCode;
    std::string strMessage;
    if (!aiProductionAdminContext(jsCmd, strOperator, strSession, i64NowMs, strCode,
                                  strMessage)) {
        return applyResult(false, strCode, strMessage, Json::object());
    }
    if (!exactKeys(jsCmd,
                   {"op", "cv", "worker_registration_id", "session_digest",
                    "expected_registration_revision", "issued_at_ms",
                    "expires_at_ms", "idempotency_key", "idempotency_tenant",
                    "idempotency_fingerprint", "request_authorization"})) {
        return applyResult(false, "invalid_request", "凭据签发命令字段不在白名单内",
                           Json::object());
    }
    std::string strWorkerId;
    std::string strDigest;
    std::uint64_t u64Expected = 0;
    std::int64_t i64Issued = 0;
    std::int64_t i64Expires = 0;
    if (!readString(jsCmd, "worker_registration_id", strWorkerId) ||
        !readString(jsCmd, "session_digest", strDigest) ||
        !readUint64(jsCmd, "expected_registration_revision", u64Expected) ||
        !readInt64(jsCmd, "issued_at_ms", i64Issued) ||
        !readInt64(jsCmd, "expires_at_ms", i64Expires) ||
        !ai::isAiWorkerCredentialDigest(strDigest) || u64Expected == 0 ||
        i64Issued <= 0 || i64Expires <= i64Issued) {
        return applyResult(false, "invalid_request", "凭据签发字段缺失或非法",
                           Json::object());
    }
    std::string strTenant;
    std::string strKey;
    std::string strFingerprint;
    std::optional<Json> optReplay;
    if (!idempotencyReplay(*m_meta, jsCmd, strTenant, strKey, strFingerprint,
                           optReplay, strMessage)) {
        return applyResult(false, "idempotency_conflict", strMessage, Json::object());
    }
    if (optReplay.has_value()) {
        return applyResult(true, std::string(), std::string(), *optReplay);
    }
    const auto optRegRaw = m_meta->getGeneric(
        MetaState::cfMeta(), ai::aiWorkerRegistrationKey(strWorkerId));
    if (!optRegRaw.has_value()) {
        return applyResult(false, "not_found", "AI Worker 登记不存在", Json::object());
    }
    ai::AiWorkerRegistrationRecord registration;
    if (!ai::parseAiWorkerRegistrationRecord(*optRegRaw, registration)) {
        return applyStorageFailureResult("AI Worker 登记记录损坏");
    }
    if (!registration.m_bEnabled) {
        return applyResult(false, "ai_invalid_state", "AI Worker 登记已停用",
                           Json::object());
    }
    if (registration.m_strId != strWorkerId ||
        registration.m_u64Revision != u64Expected) {
        return applyResult(false, "ai_revision_conflict",
                           "Worker 登记 revision 与期望不一致",
                           Json{{"current_revision", registration.m_u64Revision}});
    }
    if (!m_meta->getProjectRecord(registration.m_strProjectId).has_value()) {
        return applyResult(false, "not_found", "项目不存在", Json::object());
    }
    // purpose 由独立 op 固定：cv33 只接受标注激活，cv35/cv36/cv37 只接受 QC 激活；
    // 混合版本不会因“任一激活可用”而错误签发另一种 purpose/scope 的凭据。
    const std::string strOp = stringOrEmpty(jsCmd, "op");
    const bool bQcSyncEpisode =
        strOp == cmd::kAiWorkerCredentialIssueQcSyncEpisodeV1;
    const bool bQcEpisode =
        bQcSyncEpisode ||
        strOp == cmd::kAiWorkerCredentialIssueQcEpisodeV1;
    const bool bQcIssue =
        bQcEpisode || strOp == cmd::kAiWorkerCredentialIssueQcV1;
    const ai::AiProjectActivationPurpose ePurpose =
        bQcIssue ? ai::AiProjectActivationPurpose::kQc
                 : ai::AiProjectActivationPurpose::kAnnotation;
    const auto optActivation = ai::readAiProjectActivation(
        *m_meta, registration.m_strProjectId, ePurpose,
        /*bAllowQcEpisode=*/bQcEpisode,
        /*bAllowQcSyncEpisode=*/bQcSyncEpisode);
    if (optActivation.m_eStatus != ai::AiProjectActivationReadStatus::kOk ||
        !optActivation.m_record.m_bEnabled) {
        return applyResult(false, "ai_invalid_state",
                           bQcIssue ? "项目没有启用中的 QC 激活"
                                    : "项目没有启用中的 AI 激活",
                           Json::object());
    }
    const auto gate = ai::evaluateProjectAiActivation(
        *m_meta, registration.m_strProjectId, i64Issued, ePurpose,
        /*bAllowQcEpisode=*/bQcEpisode,
        /*bAllowQcSyncEpisode=*/bQcSyncEpisode);
    if (!gate.m_bAllowed) {
        return applyResult(false, "ai_invalid_state",
                           "AI 激活/配置/证据未通过门禁： " + gate.m_strCode,
                           Json::object());
    }
    if (optActivation.m_record.m_worker.m_strRegistrationId != strWorkerId ||
        optActivation.m_record.m_worker.m_u64RegistrationRevision !=
            registration.m_u64Revision ||
        optActivation.m_record.m_worker.m_strCredentialGeneration !=
            std::to_string(registration.m_u64Revision)) {
        return applyResult(false, "ai_invalid_state",
                           "Worker 登记与激活绑定不一致", Json::object());
    }
    const auto optUser = loadUserById(registration.m_strUserId);
    if (!optUser.has_value() || optUser->m_bDisabled || optUser->m_bAdmin) {
        return applyResult(false, "ai_invalid_state",
                           "凭据目标账户必须是启用的非管理员", Json::object());
    }
    const auto optGrant = m_meta->getGeneric(
        MetaState::cfMeta(),
        keyUserProject(registration.m_strUserId, registration.m_strProjectId));
    if (!optGrant.has_value()) {
        return applyResult(false, "ai_invalid_state", "目标账户缺少项目授权",
                           Json::object());
    }
    const auto optProject = decodeUserProject(*optGrant);
    if (!optProject.has_value() ||
        !hasProjectPermission(projectPermissions(optProject->m_jsPermissions,
                                                 optProject->m_bCanWrite),
                              "data.convert")) {
        return applyResult(false, "ai_invalid_state",
                           "目标账户缺少 data.convert", Json::object());
    }
    if (m_meta->getGeneric(MetaState::cfMeta(),
                           ai::aiWorkerCredentialKey(strDigest))
            .has_value()) {
        return applyResult(false, "ai_invalid_state",
                           "该凭据摘要已存在", Json::object());
    }
    ai::AiWorkerCredentialRecord record;
    record.m_strSessionDigest = strDigest;
    record.m_strUserId = registration.m_strUserId;
    record.m_strProjectId = registration.m_strProjectId;
    record.m_strWorkerRegistrationId = registration.m_strId;
    record.m_strCredentialGeneration = std::to_string(registration.m_u64Revision);
    record.m_i64IssuedAtMs = i64Issued;
    record.m_i64ExpiresAtMs = i64Expires;
    const std::string strEncoded = ai::encodeAiWorkerCredentialRecord(record);
    if (strEncoded.empty()) {
        return applyResult(false, "invalid_request", "凭据记录不合法", Json::object());
    }
    const Json jsResponse = credentialPublicJson(record);
    std::vector<MetaState::RawWrite> vWrites;
    vWrites.push_back(MetaState::rawPut(MetaState::cfMeta(),
                                        ai::aiWorkerCredentialKey(strDigest),
                                        strEncoded));
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfIdempotency(), keyIdempotency(strTenant, strKey),
        canonicalJson(idempotencyRecordJson(strTenant, strKey, strFingerprint,
                                            i64NowMs, jsResponse, 201))));
    if (!m_meta->applyBatch(vWrites)) {
        return applyStorageFailureResult("凭据记录落盘失败");
    }
    return applyResult(true, std::string(), std::string(), jsResponse);
}

std::string DistributedEngine::applyAiWorkerCredentialRevokeV1(const Json &jsCmd) {
    std::string strOperator;
    std::string strSession;
    std::int64_t i64NowMs = 0;
    std::string strCode;
    std::string strMessage;
    if (!aiProductionAdminContext(jsCmd, strOperator, strSession, i64NowMs, strCode,
                                  strMessage)) {
        return applyResult(false, strCode, strMessage, Json::object());
    }
    if (!exactKeys(jsCmd,
                   {"op", "cv", "worker_registration_id", "session_digest",
                    "expected_generation", "revoked_at_ms", "idempotency_key",
                    "idempotency_tenant", "idempotency_fingerprint",
                    "request_authorization"})) {
        return applyResult(false, "invalid_request", "凭据撤销命令字段不在白名单内",
                           Json::object());
    }
    std::string strWorkerId;
    std::string strDigest;
    std::uint64_t u64Expected = 0;
    std::int64_t i64Revoked = 0;
    if (!readString(jsCmd, "worker_registration_id", strWorkerId) ||
        !readString(jsCmd, "session_digest", strDigest) ||
        !readUint64(jsCmd, "expected_generation", u64Expected) ||
        !readInt64(jsCmd, "revoked_at_ms", i64Revoked) ||
        !ai::isAiWorkerCredentialDigest(strDigest) || u64Expected == 0 ||
        i64Revoked <= 0) {
        return applyResult(false, "invalid_request", "凭据撤销字段缺失或非法",
                           Json::object());
    }
    std::string strTenant;
    std::string strKey;
    std::string strFingerprint;
    std::optional<Json> optReplay;
    if (!idempotencyReplay(*m_meta, jsCmd, strTenant, strKey, strFingerprint,
                           optReplay, strMessage)) {
        return applyResult(false, "idempotency_conflict", strMessage, Json::object());
    }
    if (optReplay.has_value()) {
        return applyResult(true, std::string(), std::string(), *optReplay);
    }
    const auto optRaw = m_meta->getGeneric(MetaState::cfMeta(),
                                           ai::aiWorkerCredentialKey(strDigest));
    if (!optRaw.has_value()) {
        return applyResult(false, "not_found", "凭据不存在", Json::object());
    }
    ai::AiWorkerCredentialRecord record;
    if (!ai::parseAiWorkerCredentialRecord(*optRaw, strDigest, record, strMessage)) {
        return applyStorageFailureResult("凭据记录损坏");
    }
    if (record.m_strWorkerRegistrationId != strWorkerId) {
        return applyResult(false, "invalid_request", "凭据不属于该 Worker",
                           Json::object());
    }
    if (record.m_strCredentialGeneration != std::to_string(u64Expected)) {
        return applyResult(false, "ai_revision_conflict",
                           "凭据 generation 与期望不一致", Json::object());
    }
    if (!record.m_bRevoked) {
        record.m_bRevoked = true;
        record.m_bHasRevokedAtMs = true;
        record.m_i64RevokedAtMs = i64Revoked;
    }
    const std::string strEncoded = ai::encodeAiWorkerCredentialRecord(record);
    if (strEncoded.empty()) {
        return applyResult(false, "invalid_request", "凭据记录不合法", Json::object());
    }
    const Json jsResponse = credentialPublicJson(record);
    std::vector<MetaState::RawWrite> vWrites;
    vWrites.push_back(MetaState::rawPut(MetaState::cfMeta(),
                                        ai::aiWorkerCredentialKey(strDigest),
                                        strEncoded));
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfIdempotency(), keyIdempotency(strTenant, strKey),
        canonicalJson(idempotencyRecordJson(strTenant, strKey, strFingerprint,
                                            i64NowMs, jsResponse, 200))));
    if (!m_meta->applyBatch(vWrites)) {
        return applyStorageFailureResult("凭据撤销落盘失败");
    }
    return applyResult(true, std::string(), std::string(), jsResponse);
}

}  // namespace engine
}  // namespace sp
