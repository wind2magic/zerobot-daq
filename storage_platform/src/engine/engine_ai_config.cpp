/**
 * @file engine_ai_config.cpp
 * @brief OpenAI 官方端点配置的纯校验辅助、cv27 apply 分支与管理员读写入口。
 *
 * 本文件不调用模型、不访问网络、不启动 Worker，也不创建任何 AI 任务。PUT 只把已归一化
 * 的官方根地址、协议与模型名写入 MetaState；密钥不进命令、存储、查询或日志。
 */

#include "engine/ai_config.h"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <exception>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "common/crypto.h"
#include "common/jsonutil.h"
#include "common/permissions.h"
#include "engine/command.h"
#include "engine/distributed_engine.h"
#include "engine/engine_internal.h"
#include "engine/ai_project_activation.h"
#include "engine/keycodec.h"
#include "engine/metastate.h"
#include "engine/webrecord.h"

namespace sp::engine::ai {
namespace {

constexpr char kConfigRecordSchema[] = "sp_ai_openai_config_v1";
constexpr char kConfigTenantPrefix[] = "ai_openai_config_v1:";
// 与 engine_ai_tasks.cpp 一致；父级在 command.h 登记后切换为引用。
constexpr std::uint64_t kAiProductionCommandVersion = 33;

bool isBoundedPrintable(const std::string &strValue, std::size_t nMaxBytes) {
    if (strValue.empty() || strValue.size() > nMaxBytes) return false;
    for (unsigned char byValue : strValue) {
        if (byValue < 0x21 || byValue > 0x7E) return false;
    }
    return true;
}

bool isIdempotencyKeyShape(const std::string &strKey) {
    if (strKey.empty() || strKey.size() > 128) return false;
    for (unsigned char byValue : strKey) {
        if (byValue < 0x20 || byValue > 0x7E) return false;
    }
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

bool readString(const Json &jsObject, const char *szKey, std::string &strOut) {
    const auto iter = jsObject.find(szKey);
    if (iter == jsObject.end() || !iter->is_string()) return false;
    strOut = iter->get<std::string>();
    return true;
}

bool readInt64(const Json &jsObject, const char *szKey, std::int64_t &i64Out) {
    const auto iter = jsObject.find(szKey);
    if (iter == jsObject.end()) return false;
    if (iter->is_number_integer()) {
        i64Out = iter->get<std::int64_t>();
        return true;
    }
    if (iter->is_number_unsigned()) {
        const std::uint64_t u64Value = iter->get<std::uint64_t>();
        if (u64Value > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
            return false;
        }
        i64Out = static_cast<std::int64_t>(u64Value);
        return true;
    }
    return false;
}

bool exactKeys(const Json &jsObject, const std::vector<std::string> &vAllowed) {
    if (!jsObject.is_object() || jsObject.size() != vAllowed.size()) return false;
    for (const auto &item : jsObject.items()) {
        if (std::find(vAllowed.begin(), vAllowed.end(), item.key()) == vAllowed.end()) {
            return false;
        }
    }
    return true;
}

std::string lowerAscii(std::string strValue) {
    for (char &chValue : strValue) {
        chValue = static_cast<char>(
            std::tolower(static_cast<unsigned char>(chValue)));
    }
    return strValue;
}

struct StoredConfig {
    std::uint64_t m_u64Revision = 0;
    std::string m_strBaseUrl;
    std::string m_strProtocol;
    std::string m_strModel;
    std::string m_strExpectedResponseModel;
    std::string m_strOutputMode;
    /** @brief Chat 冻结的 token 预算字段；Responses 记录为空。 */
    std::string m_strChatTokenField;
    /** @brief 推理等级；历史/缺省记录按 `default`。 */
    std::string m_strReasoningEffort = kOpenAiReasoningEffortDefault;
    /** @brief 声明的上下文窗口；nullopt 表示未声明（历史记录）。 */
    std::optional<std::uint64_t> m_optContextWindowTokens;
    /** @brief 声明的最大输出窗口；nullopt 表示未声明（历史记录）。 */
    std::optional<std::uint64_t> m_optMaxOutputWindowTokens;
    std::int64_t m_i64UpdatedAtMs = 0;
    std::string m_strUpdatedBy;
    OpenAiEndpointClass m_eEndpointClass = OpenAiEndpointClass::kOfficial;
};

bool readOptionalPositiveWindow(const Json &js, const char *szKey,
                                std::optional<std::uint64_t> &optOut,
                                std::string &strMessage) {
    optOut.reset();
    const auto iter = js.find(szKey);
    if (iter == js.end() || iter->is_null()) return true;
    std::uint64_t u64Value = 0;
    if (!readUint64(js, szKey, u64Value) || u64Value == 0 ||
        u64Value > kOpenAiWindowTokensMax) {
        strMessage = std::string(szKey) + " 必须是正整数且不超过 " +
                     std::to_string(kOpenAiWindowTokensMax);
        return false;
    }
    optOut = u64Value;
    return true;
}

bool validateWindowRelationship(const std::optional<std::uint64_t> &optContext,
                                const std::optional<std::uint64_t> &optOutput,
                                std::string &strMessage) {
    if (optContext.has_value() && optOutput.has_value() &&
        *optOutput > *optContext) {
        strMessage = "max_output_window_tokens 不得大于 context_window_tokens";
        return false;
    }
    return true;
}

bool parseStoredConfig(const std::string &strValue, StoredConfig &config) {
    Json js;
    try {
        js = parseJsonStrict(strValue, "ai_openai_config");
    } catch (const std::exception &) {
        return false;
    }
    // 兼容各代记录：cv27 八字段、endpoint_class、cv28 output_mode/chat_token_field，
    // cv34 再追加三个可选元数据字段。
    static const std::vector<std::string> kAllowed = {
        "schema", "revision", "base_url", "protocol", "model",
        "expected_response_model", "updated_at_ms", "updated_by", "endpoint_class",
        "output_mode", "chat_token_field", "reasoning_effort",
        "context_window_tokens", "max_output_window_tokens"};
    if (!js.is_object() || js.size() < 8 || js.size() > kAllowed.size()) return false;
    for (const auto &item : js.items()) {
        if (std::find(kAllowed.begin(), kAllowed.end(), item.key()) == kAllowed.end()) {
            return false;
        }
    }
    std::string strSchema;
    if (!readString(js, "schema", strSchema) || strSchema != kConfigRecordSchema) {
        return false;
    }
    if (!readUint64(js, "revision", config.m_u64Revision) ||
        !readString(js, "base_url", config.m_strBaseUrl) ||
        !readString(js, "protocol", config.m_strProtocol) ||
        !readString(js, "model", config.m_strModel) ||
        !readString(js, "expected_response_model", config.m_strExpectedResponseModel) ||
        !readInt64(js, "updated_at_ms", config.m_i64UpdatedAtMs) ||
        !readString(js, "updated_by", config.m_strUpdatedBy)) {
        return false;
    }
    std::string strCanonical;
    if (!normalizeOpenAiBaseUrl(config.m_strBaseUrl, strCanonical) ||
        strCanonical != config.m_strBaseUrl) {
        return false;
    }
    const std::optional<OpenAiEndpointClass> optClass =
        classifyOpenAiBaseUrl(config.m_strBaseUrl);
    if (!optClass.has_value()) return false;
    config.m_eEndpointClass = *optClass;
    if (js.contains("endpoint_class")) {
        std::string strClass;
        if (!readString(js, "endpoint_class", strClass) ||
            strClass != openAiEndpointClassCode(*optClass)) {
            return false;
        }
    }
    if (!isSupportedOpenAiProtocol(config.m_strProtocol)) return false;
    if (js.contains("output_mode")) {
        if (!readString(js, "output_mode", config.m_strOutputMode) ||
            !isSupportedOpenAiOutputMode(config.m_strOutputMode)) {
            return false;
        }
    } else {
        // 历史 cv27 记录没有输出契约字段：Responses 记录按默认 json_schema 解释；
        // Chat 记录必须显式带 output_mode（写入方不会省略），缺失即视为损坏。
        if (config.m_strProtocol != kOpenAiProtocol) return false;
        config.m_strOutputMode = kOpenAiOutputModeJsonSchema;
    }
    if (js.contains("chat_token_field")) {
        if (!readString(js, "chat_token_field", config.m_strChatTokenField) ||
            (!config.m_strChatTokenField.empty() &&
             config.m_strChatTokenField != kOpenAiChatTokenFieldMaxTokens &&
             config.m_strChatTokenField != kOpenAiChatTokenFieldMaxCompletionTokens)) {
            return false;
        }
    }
    if (config.m_strProtocol == kOpenAiProtocol) {
        // Responses 记录不得携带 Chat token 字段。
        if (!config.m_strChatTokenField.empty()) return false;
    } else if (config.m_strChatTokenField.empty()) {
        return false;
    }
    if (js.contains("reasoning_effort")) {
        if (!readString(js, "reasoning_effort", config.m_strReasoningEffort) ||
            !isSupportedOpenAiReasoningEffort(config.m_strReasoningEffort)) {
            return false;
        }
    }
    std::string strWindowMessage;
    if (!readOptionalPositiveWindow(js, "context_window_tokens",
                                    config.m_optContextWindowTokens,
                                    strWindowMessage) ||
        !readOptionalPositiveWindow(js, "max_output_window_tokens",
                                    config.m_optMaxOutputWindowTokens,
                                    strWindowMessage) ||
        !validateWindowRelationship(config.m_optContextWindowTokens,
                                    config.m_optMaxOutputWindowTokens,
                                    strWindowMessage)) {
        return false;
    }
    return config.m_u64Revision > 0 &&
           isBoundedPrintable(config.m_strModel, kOpenAiModelMaxBytes) &&
           isBoundedPrintable(config.m_strExpectedResponseModel, kOpenAiModelMaxBytes);
}

Json optionalWindowJson(const std::optional<std::uint64_t> &optValue) {
    return optValue.has_value() ? Json(*optValue) : Json(nullptr);
}

// bIncludeMetadata 只影响 cv34 新增的三个字段。cv27/cv28 的 apply 响应会随命令写入
// Raft 幂等状态，必须逐字节保持旧形状；GET 与 cv34 apply 才包含元数据。
Json publicConfigJson(const StoredConfig &config, bool bIncludeMetadata = true) {
    Json js{{"configured", true},
            {"revision", config.m_u64Revision},
            {"base_url", config.m_strBaseUrl},
            {"protocol", config.m_strProtocol},
            {"model", config.m_strModel},
            {"expected_response_model", config.m_strExpectedResponseModel},
            {"output_mode", config.m_strOutputMode},
            {"chat_token_field",
             config.m_strChatTokenField.empty() ? Json(nullptr)
                                               : Json(config.m_strChatTokenField)}};
    if (bIncludeMetadata) {
        js["reasoning_effort"] = config.m_strReasoningEffort;
        js["context_window_tokens"] = optionalWindowJson(config.m_optContextWindowTokens);
        js["max_output_window_tokens"] =
            optionalWindowJson(config.m_optMaxOutputWindowTokens);
    }
    return js;
}

Json defaultConfigJson() {
    return Json{{"configured", false},
                {"revision", 0},
                {"base_url", kOpenAiCanonicalBaseUrl},
                {"protocol", kOpenAiProtocol},
                {"model", nullptr},
                {"expected_response_model", nullptr},
                {"output_mode", nullptr},
                {"chat_token_field", nullptr},
                {"reasoning_effort", kOpenAiReasoningEffortDefault},
                {"context_window_tokens", nullptr},
                {"max_output_window_tokens", nullptr}};
}

Json idempotencyRecordJson(const std::string &strTenant, const std::string &strKey,
                           const std::string &strFingerprint, std::int64_t i64NowMs,
                           const Json &jsResponse) {
    return Json{{"status", 200},
                {"response", jsResponse},
                {"fingerprint", strFingerprint},
                {"created_at_ms", i64NowMs},
                {"tenant", strTenant},
                {"key", strKey}};
}

EngineResult aiConfigError(int nStatus, const std::string &strCode,
                           const std::string &strMessage) {
    return {nStatus, Json{{"error", {{"code", strCode}, {"message", strMessage}}}}};
}

EngineResult translateAiConfigCommit(const std::optional<std::string> &optResult,
                                    int nSuccessStatus = 200) {
    if (!optResult.has_value()) {
        return aiConfigError(503, "database_unavailable", "配置提交失败，请重试");
    }
    try {
        const Json jsResult = parseJsonStrict(*optResult, "ai_config result");
        if (jsResult.value("ok", false)) {
            return {nSuccessStatus, jsResult.value("response", Json::object())};
        }
        const std::string strCode =
            jsResult.value("code", std::string("ai_config_command_failed"));
        int nStatus = 500;
        if (strCode == "invalid_request") {
            nStatus = 400;
        } else if (strCode == "forbidden") {
            nStatus = 403;
        } else if (strCode == "unauthorized") {
            nStatus = 401;
        } else if (strCode == "not_found") {
            nStatus = 404;
        } else if (strCode == "idempotency_conflict" ||
                   strCode == "ai_revision_conflict" ||
                   strCode == "ai_invalid_state" ||
                   strCode == "ai_disabled") {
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
        return {nStatus, Json{{"error", std::move(jsError)}}};
    } catch (const std::exception &) {
        return aiConfigError(503, "database_unavailable", "配置结果不可解析");
    }
}

// ---- cv28 记录与能力判定（文件内共享） ----

constexpr char kConfigV2TenantPrefix[] = "ai_openai_config_v2:";
constexpr char kConfigV3TenantPrefix[] = "ai_openai_config_v3:";
constexpr char kFeatureTenantPrefix[] = "ai_feature_v1:";
constexpr char kWorkerTenantPrefix[] = "ai_worker_register_v1:";
constexpr char kWorkerUpdateTenantPrefix[] = "ai_worker_update_v1:";

Json workerRecordJson(const AiWorkerRegistrationRecord &record) {
    return Json{{"schema", kAiWorkerRegistrationSchema},
                {"worker_registration_id", record.m_strId},
                {"user_id", record.m_strUserId},
                {"project_id", record.m_strProjectId},
                {"enabled", record.m_bEnabled},
                {"can_check_profiles", record.m_bCanCheckProfiles},
                {"revision", record.m_u64Revision},
                {"updated_at_ms", record.m_i64UpdatedAtMs},
                {"updated_by", record.m_strUpdatedBy}};
}

struct StoredFeature {
    std::uint64_t m_u64Revision = 0;
    bool m_bProfileEnabled = false;
    bool m_bAnnotationEnabled = false;
    bool m_bQcEnabled = false;
    std::int64_t m_i64UpdatedAtMs = 0;
    std::string m_strUpdatedBy;
};

bool parseStoredFeature(const std::string &strValue, StoredFeature &feature) {
    Json js;
    try {
        js = parseJsonStrict(strValue, "ai_feature");
    } catch (const std::exception &) {
        return false;
    }
    if (!exactKeys(js, {"schema", "revision", "profile_enabled", "annotation_enabled",
                        "qc_enabled", "updated_at_ms", "updated_by"})) {
        return false;
    }
    std::string strSchema;
    if (!readString(js, "schema", strSchema) || strSchema != kAiFeatureSchema) {
        return false;
    }
    const auto optProfile = js.find("profile_enabled");
    const auto optAnnotation = js.find("annotation_enabled");
    const auto optQc = js.find("qc_enabled");
    if (optProfile == js.end() || !optProfile->is_boolean() ||
        optAnnotation == js.end() || !optAnnotation->is_boolean() ||
        optQc == js.end() || !optQc->is_boolean()) {
        return false;
    }
    feature.m_bProfileEnabled = optProfile->get<bool>();
    feature.m_bAnnotationEnabled = optAnnotation->get<bool>();
    feature.m_bQcEnabled = optQc->get<bool>();
    return readUint64(js, "revision", feature.m_u64Revision) &&
           readInt64(js, "updated_at_ms", feature.m_i64UpdatedAtMs) &&
           readString(js, "updated_by", feature.m_strUpdatedBy);
}

Json featureRecordJson(const StoredFeature &feature) {
    return Json{{"schema", kAiFeatureSchema},
                {"revision", feature.m_u64Revision},
                {"profile_enabled", feature.m_bProfileEnabled},
                {"annotation_enabled", feature.m_bAnnotationEnabled},
                {"qc_enabled", feature.m_bQcEnabled},
                {"updated_at_ms", feature.m_i64UpdatedAtMs},
                {"updated_by", feature.m_strUpdatedBy}};
}

Json featurePublicJson(const StoredFeature &feature) {
    return Json{{"revision", feature.m_u64Revision},
                {"profile_enabled", feature.m_bProfileEnabled},
                {"annotation_enabled", feature.m_bAnnotationEnabled},
                {"qc_enabled", feature.m_bQcEnabled},
                {"updated_at_ms", feature.m_i64UpdatedAtMs},
                {"updated_by", feature.m_strUpdatedBy}};
}

bool readFeatureRecord(MetaState &meta, StoredFeature &feature) {
    const auto optRaw = meta.getGeneric(MetaState::cfMeta(), kAiFeatureKey);
    if (!optRaw.has_value()) {
        feature = StoredFeature{};
        return true;
    }
    return parseStoredFeature(*optRaw, feature);
}

// 任务级 blob 读取闸门已实现，但只在“隔离执行闸门”（仅测试/隔离服务直写、无 HTTP
// 入口）开启时可用；生产永远没有该键，因此能力继续 disabled。
constexpr char kAiIsolatedGatePrefix[] = "ai/isolated/";
constexpr char kAiBlockerFeatureDisabled[] = "ai_feature_disabled";
constexpr char kAiBlockerProfileMissing[] = "ai_endpoint_profile_not_configured";
constexpr char kAiBlockerWorkerMissing[] = "ai_worker_not_registered";
constexpr char kAiBlockerProtocol[] = "ai_protocol_execution_not_implemented";
constexpr char kAiBlockerIsolated[] = "ai_isolated_execution_not_enabled";

}  // namespace

// 官方根白名单集中在此一处。下一批的具名第三方网关必须新增显式 operator-approved
// host/TLS 白名单，不能把本函数放宽为任意 URL。
bool normalizeOpenAiBaseUrl(std::string_view vInput, std::string &strCanonical) {
    strCanonical.clear();
    if (vInput.empty() || vInput.size() > kOpenAiBaseUrlMaxBytes) return false;
    // 具名合成网关只接受**逐字节精确**的规范值；不做大小写、尾斜杠或端口归一化，
    // 以便 Worker 的 approved_base_url 精确比较在任何 DNS 之前成立。
    if (vInput == kOpenAiNamedBaseUrl) {
        strCanonical = kOpenAiNamedBaseUrl;
        return true;
    }
    for (unsigned char byValue : vInput) {
        if (byValue <= 0x20 || byValue == 0x7F) return false;
    }
    const std::size_t nScheme = vInput.find("://");
    if (nScheme == std::string_view::npos) return false;
    if (lowerAscii(std::string(vInput.substr(0, nScheme))) != "https") return false;
    std::string_view vRest = vInput.substr(nScheme + 3);
    if (vRest.empty() || vRest.find('@') != std::string_view::npos ||
        vRest.find('?') != std::string_view::npos ||
        vRest.find('#') != std::string_view::npos ||
        vRest.find('\\') != std::string_view::npos) {
        return false;
    }
    const std::size_t nSlash = vRest.find('/');
    std::string_view vAuthority =
        nSlash == std::string_view::npos ? vRest : vRest.substr(0, nSlash);
    std::string_view vPath =
        nSlash == std::string_view::npos ? std::string_view() : vRest.substr(nSlash);
    const std::string strAuthority = lowerAscii(std::string(vAuthority));
    if (strAuthority == "api.openai.com" || strAuthority == "api.openai.com:443") {
        if (vPath.empty() || vPath == "/" || vPath == "/v1" || vPath == "/v1/") {
            strCanonical = kOpenAiCanonicalBaseUrl;
            return true;
        }
        return false;
    }
    return false;
}

std::optional<OpenAiEndpointClass> classifyOpenAiBaseUrl(const std::string &strCanonical) {
    if (strCanonical == kOpenAiCanonicalBaseUrl) return OpenAiEndpointClass::kOfficial;
    if (strCanonical == kOpenAiNamedBaseUrl) return OpenAiEndpointClass::kNamedSynthetic;
    return std::nullopt;
}

const char *openAiEndpointClassCode(OpenAiEndpointClass eClass) {
    return eClass == OpenAiEndpointClass::kNamedSynthetic
               ? kOpenAiEndpointClassNamedSynthetic
               : kOpenAiEndpointClassOfficial;
}

bool validateOpenAiConfigPutBody(const Json &jsBody, OpenAiConfigPutInput &input,
                                 std::string &strMessage) {
    if (!exactKeys(jsBody,
                   {"expected_revision", "base_url", "protocol", "model",
                    "expected_response_model"})) {
        strMessage = "字段必须恰为 expected_revision/base_url/protocol/model/"
                     "expected_response_model，且不得包含 apikey 或其它未知字段";
        return false;
    }
    if (!readUint64(jsBody, "expected_revision", input.m_u64ExpectedRevision)) {
        strMessage = "expected_revision 必须是非负整数";
        return false;
    }
    std::string strBaseUrl;
    if (!readString(jsBody, "base_url", strBaseUrl) ||
        !normalizeOpenAiBaseUrl(strBaseUrl, input.m_strBaseUrl)) {
        strMessage = "base_url 只接受官方 https://api.openai.com/v1";
        return false;
    }
    if (!readString(jsBody, "protocol", input.m_strProtocol) ||
        input.m_strProtocol != kOpenAiProtocol) {
        strMessage = "protocol 只接受 openai_response";
        return false;
    }
    if (!readString(jsBody, "model", input.m_strModel) ||
        !isBoundedPrintable(input.m_strModel, kOpenAiModelMaxBytes)) {
        strMessage = "model 必须是非空有界可打印 ASCII";
        return false;
    }
    if (!readString(jsBody, "expected_response_model",
                    input.m_strExpectedResponseModel) ||
        !isBoundedPrintable(input.m_strExpectedResponseModel, kOpenAiModelMaxBytes)) {
        strMessage = "expected_response_model 必须是非空有界可打印 ASCII";
        return false;
    }
    return true;
}

std::string openAiConfigFingerprint(const OpenAiConfigPutInput &input) {
    return jsonDigest(Json{{"op", cmd::kAiConfigSetV1},
                           {"expected_revision", input.m_u64ExpectedRevision},
                           {"base_url", input.m_strBaseUrl},
                           {"protocol", input.m_strProtocol},
                           {"model", input.m_strModel},
                           {"expected_response_model", input.m_strExpectedResponseModel}});
}

std::string encodeAiConfigSetCommand(const OpenAiConfigPutInput &input,
                                     const std::string &strActorUserId,
                                     const std::string &strSessionDigest, std::int64_t i64NowMs,
                                     const std::string &strIdempotencyKey) {
    Json js = {{"op", cmd::kAiConfigSetV1},
               {"cv", cmd::kAiOpenAiCommandVersion},
               {"expected_revision", input.m_u64ExpectedRevision},
               {"base_url", input.m_strBaseUrl},
               {"protocol", input.m_strProtocol},
               {"model", input.m_strModel},
               {"expected_response_model", input.m_strExpectedResponseModel},
               {"idempotency_key", strIdempotencyKey},
               {"request_authorization",
                Json{{"project_id", ""},
                     {"user_id", strActorUserId},
                     {"session_digest", strSessionDigest},
                     {"permission", "admin"},
                     {"purpose", "ai.openai.config"},
                     {"now_ms", i64NowMs}}}};
    return dumpJson(cmd::withCommandVersion(js));
}

std::string openAiConfigRevisionKey(std::uint64_t u64Revision) {
    return std::string(kOpenAiConfigRevisionPrefix) + encodeUint64(u64Revision);
}

bool isSupportedOpenAiProtocol(const std::string &strProtocol) {
    return strProtocol == kOpenAiProtocol ||
           strProtocol == kOpenAiChatCompletionsProtocol;
}

bool isSupportedOpenAiOutputMode(const std::string &strOutputMode) {
    return strOutputMode == kOpenAiOutputModeJsonSchema ||
           strOutputMode == kOpenAiOutputModeJsonObject ||
           strOutputMode == kOpenAiOutputModePromptJson;
}

bool isSupportedOpenAiReasoningEffort(const std::string &strReasoningEffort) {
    return strReasoningEffort == kOpenAiReasoningEffortDefault ||
           strReasoningEffort == kOpenAiReasoningEffortNone ||
           strReasoningEffort == kOpenAiReasoningEffortLow ||
           strReasoningEffort == kOpenAiReasoningEffortMedium ||
           strReasoningEffort == kOpenAiReasoningEffortHigh;
}

bool validateOpenAiConfigPutBodyV2(const Json &jsBody, bool bHasCurrentRecord,
                                   const std::string &strCurrentProtocol,
                                   const std::string &strCurrentOutputMode,
                                   OpenAiConfigPutInputV2 &input, std::string &strMessage) {
    if (!jsBody.is_object()) {
        strMessage = "配置请求体必须是 JSON 对象";
        return false;
    }
    static const std::vector<std::string> kAllowed = {
        "expected_revision", "base_url", "protocol", "model",
        "expected_response_model", "output_mode", "chat_token_field"};
    if (jsBody.size() < 5 || jsBody.size() > kAllowed.size()) {
        strMessage = "字段必须为 expected_revision/base_url/protocol/model/"
                     "expected_response_model（可选 output_mode），不得包含密钥或未知字段";
        return false;
    }
    for (const auto &item : jsBody.items()) {
        if (std::find(kAllowed.begin(), kAllowed.end(), item.key()) == kAllowed.end()) {
            strMessage = "配置请求体含未知字段: " + item.key();
            return false;
        }
    }
    if (!readUint64(jsBody, "expected_revision", input.m_u64ExpectedRevision)) {
        strMessage = "expected_revision 必须是非负整数";
        return false;
    }
    std::string strBaseUrl;
    if (!readString(jsBody, "base_url", strBaseUrl) ||
        !normalizeOpenAiBaseUrl(strBaseUrl, input.m_strBaseUrl)) {
        strMessage = "base_url 只接受批准的具名端点";
        return false;
    }
    if (!readString(jsBody, "protocol", input.m_strProtocol) ||
        !isSupportedOpenAiProtocol(input.m_strProtocol)) {
        strMessage = "protocol 只接受 openai_response 或 chat_completions";
        return false;
    }
    if (!readString(jsBody, "model", input.m_strModel) ||
        !isBoundedPrintable(input.m_strModel, kOpenAiModelMaxBytes)) {
        strMessage = "model 必须是非空有界可打印 ASCII";
        return false;
    }
    if (!readString(jsBody, "expected_response_model",
                    input.m_strExpectedResponseModel) ||
        !isBoundedPrintable(input.m_strExpectedResponseModel, kOpenAiModelMaxBytes)) {
        strMessage = "expected_response_model 必须是非空有界可打印 ASCII";
        return false;
    }
    const auto iterOutputMode = jsBody.find("output_mode");
    const auto iterTokenField = jsBody.find("chat_token_field");
    if (iterTokenField != jsBody.end()) {
        if (!iterTokenField->is_string() ||
            (iterTokenField->get<std::string>() != kOpenAiChatTokenFieldMaxTokens &&
             iterTokenField->get<std::string>() !=
                 kOpenAiChatTokenFieldMaxCompletionTokens)) {
            strMessage = "chat_token_field 只接受 max_tokens/max_completion_tokens";
            return false;
        }
    }
    if (input.m_strProtocol == kOpenAiProtocol) {
        // Responses 不消费 chat token 字段；显式提交即拒绝，避免被误读为 Chat 就绪。
        if (iterTokenField != jsBody.end()) {
            strMessage = "openai_response 不接受 chat_token_field";
            return false;
        }
        input.m_strChatTokenField.clear();
    } else {
        // Chat 必须显式冻结 token 预算字段；R4 兼容默认 max_tokens，不自动翻译别名。
        input.m_strChatTokenField =
            iterTokenField != jsBody.end()
                ? iterTokenField->get<std::string>()
                : std::string(kOpenAiChatTokenFieldMaxTokens);
    }
    if (iterOutputMode != jsBody.end()) {
        if (!iterOutputMode->is_string() ||
            !isSupportedOpenAiOutputMode(iterOutputMode->get<std::string>())) {
            strMessage = "output_mode 只接受 json_schema/json_object/prompt_json";
            return false;
        }
        input.m_strOutputMode = iterOutputMode->get<std::string>();
        input.m_bOutputModeExplicit = true;
        return true;
    }
    // 省略 output_mode：协议未变时沿用当前记录；Responses 默认 json_schema；
    // 切到 Chat 必须显式选择输出契约，绝不静默替操作者决定。
    if (bHasCurrentRecord && strCurrentProtocol == input.m_strProtocol &&
        !strCurrentOutputMode.empty()) {
        input.m_strOutputMode = strCurrentOutputMode;
        input.m_bOutputModeExplicit = true;
        return true;
    }
    if (input.m_strProtocol == kOpenAiProtocol) {
        input.m_strOutputMode = kOpenAiOutputModeJsonSchema;
        return true;
    }
    strMessage = "切换到 chat_completions 时必须显式给出 output_mode";
    return false;
}

std::string openAiConfigFingerprintV2(const OpenAiConfigPutInputV2 &input) {
    return jsonDigest(Json{{"op", cmd::kAiConfigSetV2},
                           {"expected_revision", input.m_u64ExpectedRevision},
                           {"base_url", input.m_strBaseUrl},
                           {"protocol", input.m_strProtocol},
                           {"model", input.m_strModel},
                           {"expected_response_model", input.m_strExpectedResponseModel},
                           {"output_mode", input.m_strOutputMode},
                           {"chat_token_field", input.m_strChatTokenField}});
}

std::string encodeAiConfigSetV2Command(const OpenAiConfigPutInputV2 &input,
                                       const std::string &strActorUserId,
                                       const std::string &strSessionDigest,
                                       std::int64_t i64NowMs,
                                       const std::string &strIdempotencyKey) {
    Json js = {{"op", cmd::kAiConfigSetV2},
               {"cv", cmd::kAiControlCommandVersion},
               {"expected_revision", input.m_u64ExpectedRevision},
               {"base_url", input.m_strBaseUrl},
               {"protocol", input.m_strProtocol},
               {"model", input.m_strModel},
               {"expected_response_model", input.m_strExpectedResponseModel},
               {"output_mode", input.m_strOutputMode},
               {"chat_token_field", input.m_strChatTokenField},
               {"idempotency_key", strIdempotencyKey},
               {"request_authorization",
                Json{{"project_id", ""},
                     {"user_id", strActorUserId},
                     {"session_digest", strSessionDigest},
                     {"permission", "admin"},
                     {"purpose", "ai.openai.config"},
                     {"now_ms", i64NowMs}}}};
    return dumpJson(cmd::withCommandVersion(js));
}

bool validateOpenAiConfigPutBodyV3(const Json &jsBody, bool bHasCurrentRecord,
                                   const std::string &strCurrentProtocol,
                                   const std::string &strCurrentOutputMode,
                                   OpenAiConfigPutInputV3 &input, std::string &strMessage) {
    if (!jsBody.is_object()) {
        strMessage = "配置请求体必须是 JSON 对象";
        return false;
    }
    // 基础字段复用 cv28 的精确白名单/协议/output_mode 规则，只先剥掉本版本新增的三个键。
    Json jsBase = jsBody;
    for (const char *szKey : {"reasoning_effort", "context_window_tokens",
                              "max_output_window_tokens"}) {
        jsBase.erase(szKey);
    }
    OpenAiConfigPutInputV2 base;
    if (!validateOpenAiConfigPutBodyV2(jsBase, bHasCurrentRecord, strCurrentProtocol,
                                       strCurrentOutputMode, base, strMessage)) {
        return false;
    }
    input.m_u64ExpectedRevision = base.m_u64ExpectedRevision;
    input.m_strBaseUrl = base.m_strBaseUrl;
    input.m_strProtocol = base.m_strProtocol;
    input.m_strModel = base.m_strModel;
    input.m_strExpectedResponseModel = base.m_strExpectedResponseModel;
    input.m_strOutputMode = base.m_strOutputMode;
    input.m_bOutputModeExplicit = base.m_bOutputModeExplicit;
    input.m_strChatTokenField = base.m_strChatTokenField;

    const auto iterReason = jsBody.find("reasoning_effort");
    if (iterReason == jsBody.end()) {
        input.m_strReasoningEffort = kOpenAiReasoningEffortDefault;
    } else {
        if (!iterReason->is_string() ||
            !isSupportedOpenAiReasoningEffort(iterReason->get<std::string>())) {
            strMessage =
                "reasoning_effort 只接受 default/none/low/medium/high";
            return false;
        }
        input.m_strReasoningEffort = iterReason->get<std::string>();
    }
    std::string strWindowMessage;
    if (!readOptionalPositiveWindow(jsBody, "context_window_tokens",
                                    input.m_optContextWindowTokens,
                                    strWindowMessage) ||
        !readOptionalPositiveWindow(jsBody, "max_output_window_tokens",
                                    input.m_optMaxOutputWindowTokens,
                                    strWindowMessage) ||
        !validateWindowRelationship(input.m_optContextWindowTokens,
                                    input.m_optMaxOutputWindowTokens,
                                    strWindowMessage)) {
        strMessage = strWindowMessage;
        return false;
    }
    return true;
}

std::string openAiConfigFingerprintV3(const OpenAiConfigPutInputV3 &input) {
    return jsonDigest(Json{{"op", cmd::kAiConfigSetV3},
                           {"expected_revision", input.m_u64ExpectedRevision},
                           {"base_url", input.m_strBaseUrl},
                           {"protocol", input.m_strProtocol},
                           {"model", input.m_strModel},
                           {"expected_response_model", input.m_strExpectedResponseModel},
                           {"output_mode", input.m_strOutputMode},
                           {"chat_token_field", input.m_strChatTokenField},
                           {"reasoning_effort", input.m_strReasoningEffort},
                           {"context_window_tokens",
                            optionalWindowJson(input.m_optContextWindowTokens)},
                           {"max_output_window_tokens",
                            optionalWindowJson(input.m_optMaxOutputWindowTokens)}});
}

std::string encodeAiConfigSetV3Command(const OpenAiConfigPutInputV3 &input,
                                       const std::string &strActorUserId,
                                       const std::string &strSessionDigest,
                                       std::int64_t i64NowMs,
                                       const std::string &strIdempotencyKey) {
    Json js = {{"op", cmd::kAiConfigSetV3},
               {"cv", cmd::kAiConfigMetadataCommandVersion},
               {"expected_revision", input.m_u64ExpectedRevision},
               {"base_url", input.m_strBaseUrl},
               {"protocol", input.m_strProtocol},
               {"model", input.m_strModel},
               {"expected_response_model", input.m_strExpectedResponseModel},
               {"output_mode", input.m_strOutputMode},
               {"chat_token_field", input.m_strChatTokenField},
               {"reasoning_effort", input.m_strReasoningEffort},
               {"context_window_tokens",
                optionalWindowJson(input.m_optContextWindowTokens)},
               {"max_output_window_tokens",
                optionalWindowJson(input.m_optMaxOutputWindowTokens)},
               {"idempotency_key", strIdempotencyKey},
               {"request_authorization",
                Json{{"project_id", ""},
                     {"user_id", strActorUserId},
                     {"session_digest", strSessionDigest},
                     {"permission", "admin"},
                     {"purpose", "ai.openai.config"},
                     {"now_ms", i64NowMs}}}};
    return dumpJson(cmd::withCommandVersion(js));
}

bool validateAiFeatureSetBody(const Json &jsBody, AiFeatureSetInput &input,
                             std::string &strMessage) {
    if (!exactKeys(jsBody, {"expected_revision", "profile_enabled",
                            "annotation_enabled", "qc_enabled"})) {
        strMessage = "字段必须恰为 expected_revision/profile_enabled/"
                     "annotation_enabled/qc_enabled";
        return false;
    }
    if (!readUint64(jsBody, "expected_revision", input.m_u64ExpectedRevision)) {
        strMessage = "expected_revision 必须是非负整数";
        return false;
    }
    const auto optProfile = jsBody.find("profile_enabled");
    const auto optAnnotation = jsBody.find("annotation_enabled");
    const auto optQc = jsBody.find("qc_enabled");
    if (optProfile == jsBody.end() || !optProfile->is_boolean() ||
        optAnnotation == jsBody.end() || !optAnnotation->is_boolean() ||
        optQc == jsBody.end() || !optQc->is_boolean()) {
        strMessage = "三个开关必须是布尔值";
        return false;
    }
    input.m_bProfileEnabled = optProfile->get<bool>();
    input.m_bAnnotationEnabled = optAnnotation->get<bool>();
    input.m_bQcEnabled = optQc->get<bool>();
    return true;
}

std::string aiFeatureFingerprint(const AiFeatureSetInput &input) {
    return jsonDigest(Json{{"op", cmd::kAiFeatureSetV1},
                           {"expected_revision", input.m_u64ExpectedRevision},
                           {"profile_enabled", input.m_bProfileEnabled},
                           {"annotation_enabled", input.m_bAnnotationEnabled},
                           {"qc_enabled", input.m_bQcEnabled}});
}

std::string encodeAiFeatureSetCommand(const AiFeatureSetInput &input,
                                      const std::string &strActorUserId,
                                      const std::string &strSessionDigest,
                                      std::int64_t i64NowMs,
                                      const std::string &strIdempotencyKey) {
    Json js = {{"op", cmd::kAiFeatureSetV1},
               {"cv", cmd::kAiControlCommandVersion},
               {"expected_revision", input.m_u64ExpectedRevision},
               {"profile_enabled", input.m_bProfileEnabled},
               {"annotation_enabled", input.m_bAnnotationEnabled},
               {"qc_enabled", input.m_bQcEnabled},
               {"idempotency_key", strIdempotencyKey},
               {"request_authorization",
                Json{{"project_id", ""},
                     {"user_id", strActorUserId},
                     {"session_digest", strSessionDigest},
                     {"permission", "admin"},
                     {"purpose", "ai.feature"},
                     {"now_ms", i64NowMs}}}};
    return dumpJson(cmd::withCommandVersion(js));
}

bool validateAiWorkerRegisterBody(const Json &jsBody, AiWorkerRegisterInput &input,
                                  std::string &strMessage) {
    if (!jsBody.is_object()) {
        strMessage = "登记请求体必须是 JSON 对象";
        return false;
    }
    static const std::vector<std::string> kAllowed = {
        "user_id", "project_id", "enabled", "can_check_profiles"};
    if (jsBody.size() < 3 || jsBody.size() > kAllowed.size()) {
        strMessage = "字段必须为 user_id/project_id/enabled（可选 can_check_profiles）";
        return false;
    }
    for (const auto &item : jsBody.items()) {
        if (std::find(kAllowed.begin(), kAllowed.end(), item.key()) == kAllowed.end()) {
            strMessage = "登记请求体含未知字段: " + item.key();
            return false;
        }
    }
    if (!readString(jsBody, "user_id", input.m_strUserId) ||
        !isBoundedPrintable(input.m_strUserId, kOpenAiModelMaxBytes)) {
        strMessage = "user_id 必须是受信账户 ID";
        return false;
    }
    if (!readString(jsBody, "project_id", input.m_strProjectId) ||
        !isBoundedPrintable(input.m_strProjectId, kOpenAiModelMaxBytes) ||
        input.m_strProjectId.find('/') != std::string::npos) {
        strMessage = "project_id 非法";
        return false;
    }
    const auto iterEnabled = jsBody.find("enabled");
    if (iterEnabled == jsBody.end() || !iterEnabled->is_boolean()) {
        strMessage = "enabled 必须是布尔值";
        return false;
    }
    input.m_bEnabled = iterEnabled->get<bool>();
    const auto iterCheck = jsBody.find("can_check_profiles");
    if (iterCheck != jsBody.end()) {
        if (!iterCheck->is_boolean()) {
            strMessage = "can_check_profiles 必须是布尔值";
            return false;
        }
        input.m_bCanCheckProfiles = iterCheck->get<bool>();
    }
    return true;
}

bool validateAiWorkerUpdateBody(const Json &jsBody, AiWorkerUpdateInput &input,
                                std::string &strMessage) {
    if (!jsBody.is_object()) {
        strMessage = "更新请求体必须是 JSON 对象";
        return false;
    }
    static const std::vector<std::string> kAllowed = {
        "expected_revision", "enabled", "can_check_profiles"};
    if (jsBody.size() < 2 || jsBody.size() > kAllowed.size()) {
        strMessage = "字段必须为 expected_revision/enabled（可选 can_check_profiles）";
        return false;
    }
    for (const auto &item : jsBody.items()) {
        if (std::find(kAllowed.begin(), kAllowed.end(), item.key()) == kAllowed.end()) {
            strMessage = "更新请求体含未知字段: " + item.key();
            return false;
        }
    }
    if (!readUint64(jsBody, "expected_revision", input.m_u64ExpectedRevision)) {
        strMessage = "expected_revision 必须是非负整数";
        return false;
    }
    const auto iterEnabled = jsBody.find("enabled");
    if (iterEnabled == jsBody.end() || !iterEnabled->is_boolean()) {
        strMessage = "enabled 必须是布尔值";
        return false;
    }
    input.m_bEnabled = iterEnabled->get<bool>();
    const auto iterCheck = jsBody.find("can_check_profiles");
    if (iterCheck != jsBody.end()) {
        if (!iterCheck->is_boolean()) {
            strMessage = "can_check_profiles 必须是布尔值";
            return false;
        }
        input.m_bCanCheckProfiles = iterCheck->get<bool>();
        input.m_bCanCheckProfilesPresent = true;
    }
    return true;
}

std::string aiWorkerRegistrationId(const std::string &strProjectId,
                                   const std::string &strUserId,
                                   const std::string &strIdempotencyKey) {
    return sha256Hex(canonicalJson(Json{{"kind", "sp_ai_worker_registration_v1"},
                                        {"project_id", strProjectId},
                                        {"user_id", strUserId},
                                        {"idempotency_key", strIdempotencyKey}}))
        .substr(0, 32);
}

std::string aiWorkerRegisterFingerprint(const AiWorkerRegisterInput &input) {
    return jsonDigest(Json{{"op", cmd::kAiWorkerRegisterV1},
                           {"user_id", input.m_strUserId},
                           {"project_id", input.m_strProjectId},
                           {"enabled", input.m_bEnabled},
                           {"can_check_profiles", input.m_bCanCheckProfiles}});
}

std::string aiWorkerUpdateFingerprint(const std::string &strWorkerId,
                                      const AiWorkerUpdateInput &input) {
    return jsonDigest(Json{{"op", cmd::kAiWorkerUpdateV1},
                           {"worker_registration_id", strWorkerId},
                           {"expected_revision", input.m_u64ExpectedRevision},
                           {"enabled", input.m_bEnabled},
                           {"can_check_profiles_present",
                            input.m_bCanCheckProfilesPresent},
                           {"can_check_profiles", input.m_bCanCheckProfiles}});
}

std::string encodeAiWorkerRegisterCommand(const AiWorkerRegisterInput &input,
                                          const std::string &strWorkerId,
                                          const std::string &strActorUserId,
                                          const std::string &strSessionDigest,
                                          std::int64_t i64NowMs,
                                          const std::string &strIdempotencyKey) {
    Json js = {{"op", cmd::kAiWorkerRegisterV1},
               {"cv", cmd::kAiControlCommandVersion},
               {"worker_registration_id", strWorkerId},
               {"user_id", input.m_strUserId},
               {"project_id", input.m_strProjectId},
               {"enabled", input.m_bEnabled},
               {"can_check_profiles", input.m_bCanCheckProfiles},
               {"idempotency_key", strIdempotencyKey},
               {"request_authorization",
                Json{{"project_id", ""},
                     {"user_id", strActorUserId},
                     {"session_digest", strSessionDigest},
                     {"permission", "admin"},
                     {"purpose", "ai.worker.register"},
                     {"now_ms", i64NowMs}}}};
    return dumpJson(cmd::withCommandVersion(js));
}

std::string encodeAiWorkerUpdateCommand(const std::string &strWorkerId,
                                        const AiWorkerUpdateInput &input,
                                        const std::string &strActorUserId,
                                        const std::string &strSessionDigest,
                                        std::int64_t i64NowMs,
                                        const std::string &strIdempotencyKey) {
    Json js = {{"op", cmd::kAiWorkerUpdateV1},
               {"cv", cmd::kAiControlCommandVersion},
               {"worker_registration_id", strWorkerId},
               {"expected_revision", input.m_u64ExpectedRevision},
               {"enabled", input.m_bEnabled},
               {"can_check_profiles_present", input.m_bCanCheckProfilesPresent},
               {"can_check_profiles", input.m_bCanCheckProfiles},
               {"idempotency_key", strIdempotencyKey},
               {"request_authorization",
                Json{{"project_id", ""},
                     {"user_id", strActorUserId},
                     {"session_digest", strSessionDigest},
                     {"permission", "admin"},
                     {"purpose", "ai.worker.update"},
                     {"now_ms", i64NowMs}}}};
    return dumpJson(cmd::withCommandVersion(js));
}

bool parseAiWorkerRegistrationRecord(const std::string &strValue,
                                     AiWorkerRegistrationRecord &record) {
    Json js;
    try {
        js = parseJsonStrict(strValue, "ai worker registration");
    } catch (const std::exception &) {
        return false;
    }
    if (!exactKeys(js, {"schema", "worker_registration_id", "user_id", "project_id",
                        "enabled", "can_check_profiles", "revision", "updated_at_ms",
                        "updated_by"})) {
        return false;
    }
    std::string strSchema;
    if (!readString(js, "schema", strSchema) || strSchema != kAiWorkerRegistrationSchema ||
        !readString(js, "worker_registration_id", record.m_strId) ||
        !readString(js, "user_id", record.m_strUserId) ||
        !readString(js, "project_id", record.m_strProjectId) ||
        !readUint64(js, "revision", record.m_u64Revision) ||
        !readInt64(js, "updated_at_ms", record.m_i64UpdatedAtMs) ||
        !readString(js, "updated_by", record.m_strUpdatedBy)) {
        return false;
    }
    const auto optEnabled = js.find("enabled");
    const auto optCheck = js.find("can_check_profiles");
    if (optEnabled == js.end() || !optEnabled->is_boolean() ||
        optCheck == js.end() || !optCheck->is_boolean()) {
        return false;
    }
    record.m_bEnabled = optEnabled->get<bool>();
    record.m_bCanCheckProfiles = optCheck->get<bool>();
    return !record.m_strId.empty() && !record.m_strUserId.empty() &&
           !record.m_strProjectId.empty();
}

Json aiWorkerRegistrationJson(const AiWorkerRegistrationRecord &record) {
    return Json{{"worker_registration_id", record.m_strId},
                {"user_id", record.m_strUserId},
                {"project_id", record.m_strProjectId},
                {"enabled", record.m_bEnabled},
                {"can_check_profiles", record.m_bCanCheckProfiles},
                {"revision", record.m_u64Revision},
                {"updated_at_ms", record.m_i64UpdatedAtMs},
                {"updated_by", record.m_strUpdatedBy}};
}

std::string aiWorkerRegistrationKey(const std::string &strId) {
    return std::string(kAiWorkerRegistrationPrefix) + encodeSegment(strId);
}

std::string aiWorkerRegistrationUserKey(const std::string &strProjectId,
                                        const std::string &strUserId) {
    return std::string(kAiWorkerRegistrationUserPrefix) + encodeSegment(strProjectId) +
           "/" + encodeSegment(strUserId);
}

}  // namespace sp::engine::ai

namespace sp::engine {

std::string DistributedEngine::applyAiConfigSetV1(const Json &jsCmd) {
    using namespace ai;
    const auto iterAuth = jsCmd.find("request_authorization");
    if (iterAuth == jsCmd.end() || !iterAuth->is_object()) {
        return applyResult(false, "forbidden", "缺少管理员会话上下文", Json::object());
    }
    const Json &jsAuth = *iterAuth;
    std::string strProject;
    std::string strUser;
    std::string strSession;
    std::string strPermission;
    std::int64_t i64NowMs = 0;
    if (!readString(jsAuth, "project_id", strProject) ||
        !readString(jsAuth, "user_id", strUser) ||
        !readString(jsAuth, "session_digest", strSession) ||
        !readString(jsAuth, "permission", strPermission) ||
        !readInt64(jsAuth, "now_ms", i64NowMs) ||
        !strProject.empty() || strUser.empty() || strSession.empty() ||
        strPermission != "admin") {
        return applyResult(false, "invalid_request", "管理员授权上下文非法",
                           Json::object());
    }
    if (!workflowActorAllowed("", strUser, strSession, "admin", i64NowMs)) {
        return applyResult(false, "forbidden", "需要当前有效的管理员会话", Json::object());
    }

    if (jsCmd.contains("apikey") || jsCmd.contains("api_key")) {
        return applyResult(false, "invalid_request", "配置命令不得包含密钥字段",
                           Json::object());
    }
    OpenAiConfigPutInput input;
    std::string strBaseUrl;
    std::string strProtocol;
    std::string strModel;
    std::string strExpectedResponseModel;
    if (!readUint64(jsCmd, "expected_revision", input.m_u64ExpectedRevision) ||
        !readString(jsCmd, "base_url", strBaseUrl) ||
        !readString(jsCmd, "protocol", strProtocol) ||
        !readString(jsCmd, "model", strModel) ||
        !readString(jsCmd, "expected_response_model", strExpectedResponseModel)) {
        return applyResult(false, "invalid_request", "配置字段缺失或类型错误",
                           Json::object());
    }
    std::string strCanonical;
    if (!normalizeOpenAiBaseUrl(strBaseUrl, strCanonical) || strCanonical != strBaseUrl ||
        strProtocol != kOpenAiProtocol ||
        !isBoundedPrintable(strModel, kOpenAiModelMaxBytes) ||
        !isBoundedPrintable(strExpectedResponseModel, kOpenAiModelMaxBytes)) {
        return applyResult(false, "invalid_request", "配置字段未归一化或超出白名单",
                           Json::object());
    }
    const std::optional<OpenAiEndpointClass> optEndpointClass =
        classifyOpenAiBaseUrl(strBaseUrl);
    if (!optEndpointClass.has_value()) {
        return applyResult(false, "invalid_request", "base_url 不在批准白名单内",
                           Json::object());
    }
    input.m_strBaseUrl = strBaseUrl;
    input.m_strProtocol = strProtocol;
    input.m_strModel = strModel;
    input.m_strExpectedResponseModel = strExpectedResponseModel;

    const std::string strIdempotencyKey = stringOrEmpty(jsCmd, "idempotency_key");
    if (!isIdempotencyKeyShape(strIdempotencyKey)) {
        return applyResult(false, "invalid_request", "幂等键必须是 1–128 个可打印 ASCII",
                           Json::object());
    }
    const std::string strTenant = std::string(kConfigTenantPrefix) + strUser;
    const std::string strFingerprint = openAiConfigFingerprint(input);
    const auto optExisting = m_meta->getIdempotencyRecord(strTenant, strIdempotencyKey);
    if (optExisting.has_value()) {
        std::string strStoredFingerprint;
        if (!readString(*optExisting, "fingerprint", strStoredFingerprint)) {
            return applyResult(false, "idempotency_conflict",
                               "既有幂等记录不可解析，拒绝执行", Json::object());
        }
        if (strStoredFingerprint != strFingerprint) {
            return applyResult(false, "idempotency_conflict",
                               "同幂等键的请求内容不同", Json::object());
        }
        return applyResult(true, std::string(), std::string(),
                           optExisting->value("response", Json::object()));
    }

    StoredConfig current;
    const auto optRaw = m_meta->getGeneric(MetaState::cfMeta(), kOpenAiConfigCurrentKey);
    if (optRaw.has_value()) {
        if (!parseStoredConfig(*optRaw, current)) {
            return applyStorageFailureResult("OpenAI 配置记录损坏");
        }
    }
    if (input.m_u64ExpectedRevision != current.m_u64Revision) {
        return applyResult(false, "ai_revision_conflict",
                           "配置已被其他请求修改，请刷新后重试",
                           Json{{"current_revision", current.m_u64Revision}});
    }

    StoredConfig next;
    next.m_u64Revision = current.m_u64Revision + 1;
    next.m_strBaseUrl = input.m_strBaseUrl;
    next.m_strProtocol = input.m_strProtocol;
    next.m_strModel = input.m_strModel;
    next.m_strExpectedResponseModel = input.m_strExpectedResponseModel;
    next.m_eEndpointClass = *optEndpointClass;
    next.m_i64UpdatedAtMs = i64NowMs;
    next.m_strUpdatedBy = strUser;
    const Json jsStored = {{"schema", kConfigRecordSchema},
                           {"revision", next.m_u64Revision},
                           {"base_url", next.m_strBaseUrl},
                           {"protocol", next.m_strProtocol},
                           {"model", next.m_strModel},
                           {"expected_response_model", next.m_strExpectedResponseModel},
                           {"updated_at_ms", next.m_i64UpdatedAtMs},
                           {"updated_by", next.m_strUpdatedBy},
                           {"endpoint_class", openAiEndpointClassCode(next.m_eEndpointClass)}};
    // cv27 的 apply 响应必须保持旧字节形状：不追加 cv34 元数据字段。
    const Json jsResponse = publicConfigJson(next, false);

    std::vector<MetaState::RawWrite> vWrites;
    vWrites.push_back(MetaState::rawPut(MetaState::cfMeta(), kOpenAiConfigCurrentKey,
                                        canonicalJson(jsStored)));
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfMeta(), openAiConfigRevisionKey(next.m_u64Revision),
        canonicalJson(jsStored)));
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfIdempotency(), keyIdempotency(strTenant, strIdempotencyKey),
        canonicalJson(idempotencyRecordJson(strTenant, strIdempotencyKey, strFingerprint,
                                            i64NowMs, jsResponse))));
    if (!m_meta->applyBatch(vWrites)) {
        return applyStorageFailureResult("OpenAI 配置落盘失败");
    }
    return applyResult(true, std::string(), std::string(), jsResponse);
}

std::string DistributedEngine::applyAiConfigSetV2(const Json &jsCmd) {
    using namespace ai;
    const auto iterAuth = jsCmd.find("request_authorization");
    if (iterAuth == jsCmd.end() || !iterAuth->is_object()) {
        return applyResult(false, "forbidden", "缺少管理员会话上下文", Json::object());
    }
    const Json &jsAuth = *iterAuth;
    std::string strProject;
    std::string strUser;
    std::string strSession;
    std::string strPermission;
    std::int64_t i64NowMs = 0;
    if (!readString(jsAuth, "project_id", strProject) ||
        !readString(jsAuth, "user_id", strUser) ||
        !readString(jsAuth, "session_digest", strSession) ||
        !readString(jsAuth, "permission", strPermission) ||
        !readInt64(jsAuth, "now_ms", i64NowMs) ||
        !strProject.empty() || strUser.empty() || strSession.empty() ||
        strPermission != "admin") {
        return applyResult(false, "invalid_request", "管理员授权上下文非法",
                           Json::object());
    }
    if (!workflowActorAllowed("", strUser, strSession, "admin", i64NowMs)) {
        return applyResult(false, "forbidden", "需要当前有效的管理员会话", Json::object());
    }
    if (jsCmd.contains("apikey") || jsCmd.contains("api_key")) {
        return applyResult(false, "invalid_request", "配置命令不得包含密钥字段",
                           Json::object());
    }
    OpenAiConfigPutInputV2 input;
    std::string strBaseUrl;
    std::string strProtocol;
    std::string strModel;
    std::string strExpectedResponseModel;
    std::string strOutputMode;
    std::string strChatTokenField;
    if (!readUint64(jsCmd, "expected_revision", input.m_u64ExpectedRevision) ||
        !readString(jsCmd, "base_url", strBaseUrl) ||
        !readString(jsCmd, "protocol", strProtocol) ||
        !readString(jsCmd, "model", strModel) ||
        !readString(jsCmd, "expected_response_model", strExpectedResponseModel) ||
        !readString(jsCmd, "output_mode", strOutputMode) ||
        !readString(jsCmd, "chat_token_field", strChatTokenField)) {
        return applyResult(false, "invalid_request", "配置字段缺失或类型错误",
                           Json::object());
    }
    std::string strCanonical;
    if (!normalizeOpenAiBaseUrl(strBaseUrl, strCanonical) || strCanonical != strBaseUrl ||
        !isSupportedOpenAiProtocol(strProtocol) ||
        !isSupportedOpenAiOutputMode(strOutputMode) ||
        !isBoundedPrintable(strModel, kOpenAiModelMaxBytes) ||
        !isBoundedPrintable(strExpectedResponseModel, kOpenAiModelMaxBytes)) {
        return applyResult(false, "invalid_request", "配置字段未归一化或超出白名单",
                           Json::object());
    }
    // Chat 协议必须显式带输出契约；命令里出现 chat + 空/缺省模式一律拒绝。
    if (strProtocol == kOpenAiChatCompletionsProtocol && strOutputMode.empty()) {
        return applyResult(false, "invalid_request", "Chat 协议必须显式给出 output_mode",
                           Json::object());
    }
    if (strProtocol == kOpenAiProtocol) {
        if (!strChatTokenField.empty()) {
            return applyResult(false, "invalid_request",
                               "openai_response 不接受 chat_token_field", Json::object());
        }
    } else if (strChatTokenField != kOpenAiChatTokenFieldMaxTokens &&
               strChatTokenField != kOpenAiChatTokenFieldMaxCompletionTokens) {
        return applyResult(false, "invalid_request",
                           "chat_token_field 只接受 max_tokens/max_completion_tokens",
                           Json::object());
    }
    const std::optional<OpenAiEndpointClass> optEndpointClass =
        classifyOpenAiBaseUrl(strBaseUrl);
    if (!optEndpointClass.has_value()) {
        return applyResult(false, "invalid_request", "base_url 不在批准白名单内",
                           Json::object());
    }
    input.m_strBaseUrl = strBaseUrl;
    input.m_strProtocol = strProtocol;
    input.m_strModel = strModel;
    input.m_strExpectedResponseModel = strExpectedResponseModel;
    input.m_strOutputMode = strOutputMode;
    input.m_strChatTokenField = strChatTokenField;

    const std::string strIdempotencyKey = stringOrEmpty(jsCmd, "idempotency_key");
    if (!isIdempotencyKeyShape(strIdempotencyKey)) {
        return applyResult(false, "invalid_request", "幂等键必须是 1–128 个可打印 ASCII",
                           Json::object());
    }
    const std::string strTenant = std::string(kConfigV2TenantPrefix) + strUser;
    const std::string strFingerprint = openAiConfigFingerprintV2(input);
    const auto optExisting = m_meta->getIdempotencyRecord(strTenant, strIdempotencyKey);
    if (optExisting.has_value()) {
        std::string strStoredFingerprint;
        if (!readString(*optExisting, "fingerprint", strStoredFingerprint)) {
            return applyResult(false, "idempotency_conflict",
                               "既有幂等记录不可解析，拒绝执行", Json::object());
        }
        if (strStoredFingerprint != strFingerprint) {
            return applyResult(false, "idempotency_conflict",
                               "同幂等键的请求内容不同", Json::object());
        }
        return applyResult(true, std::string(), std::string(),
                           optExisting->value("response", Json::object()));
    }

    StoredConfig current;
    const auto optRaw = m_meta->getGeneric(MetaState::cfMeta(), kOpenAiConfigCurrentKey);
    if (optRaw.has_value()) {
        if (!parseStoredConfig(*optRaw, current)) {
            return applyStorageFailureResult("OpenAI 配置记录损坏");
        }
    }
    if (input.m_u64ExpectedRevision != current.m_u64Revision) {
        return applyResult(false, "ai_revision_conflict",
                           "配置已被其他请求修改，请刷新后重试",
                           Json{{"current_revision", current.m_u64Revision}});
    }
    StoredConfig next;
    next.m_u64Revision = current.m_u64Revision + 1;
    next.m_strBaseUrl = input.m_strBaseUrl;
    next.m_strProtocol = input.m_strProtocol;
    next.m_strModel = input.m_strModel;
    next.m_strExpectedResponseModel = input.m_strExpectedResponseModel;
    next.m_strOutputMode = input.m_strOutputMode;
    next.m_strChatTokenField = input.m_strChatTokenField;
    next.m_eEndpointClass = *optEndpointClass;
    next.m_i64UpdatedAtMs = i64NowMs;
    next.m_strUpdatedBy = strUser;
    const Json jsStored = {{"schema", kConfigRecordSchema},
                           {"revision", next.m_u64Revision},
                           {"base_url", next.m_strBaseUrl},
                           {"protocol", next.m_strProtocol},
                           {"model", next.m_strModel},
                           {"expected_response_model", next.m_strExpectedResponseModel},
                           {"updated_at_ms", next.m_i64UpdatedAtMs},
                           {"updated_by", next.m_strUpdatedBy},
                           {"endpoint_class", openAiEndpointClassCode(next.m_eEndpointClass)},
                           {"output_mode", next.m_strOutputMode},
                           {"chat_token_field", next.m_strChatTokenField}};
    // cv28 的 apply 响应同样保持旧字节形状；元数据只在 cv34 与 GET 出现。
    const Json jsResponse = publicConfigJson(next, false);
    std::vector<MetaState::RawWrite> vWrites;
    vWrites.push_back(MetaState::rawPut(MetaState::cfMeta(), kOpenAiConfigCurrentKey,
                                        canonicalJson(jsStored)));
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfMeta(), openAiConfigRevisionKey(next.m_u64Revision),
        canonicalJson(jsStored)));
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfIdempotency(), keyIdempotency(strTenant, strIdempotencyKey),
        canonicalJson(idempotencyRecordJson(strTenant, strIdempotencyKey, strFingerprint,
                                            i64NowMs, jsResponse))));
    if (!m_meta->applyBatch(vWrites)) {
        return applyStorageFailureResult("OpenAI 配置落盘失败");
    }
    return applyResult(true, std::string(), std::string(), jsResponse);
}

std::string DistributedEngine::applyAiConfigSetV3(const Json &jsCmd) {
    using namespace ai;
    const auto iterAuth = jsCmd.find("request_authorization");
    if (iterAuth == jsCmd.end() || !iterAuth->is_object()) {
        return applyResult(false, "forbidden", "缺少管理员会话上下文", Json::object());
    }
    const Json &jsAuth = *iterAuth;
    std::string strProject;
    std::string strUser;
    std::string strSession;
    std::string strPermission;
    std::int64_t i64NowMs = 0;
    if (!readString(jsAuth, "project_id", strProject) ||
        !readString(jsAuth, "user_id", strUser) ||
        !readString(jsAuth, "session_digest", strSession) ||
        !readString(jsAuth, "permission", strPermission) ||
        !readInt64(jsAuth, "now_ms", i64NowMs) ||
        !strProject.empty() || strUser.empty() || strSession.empty() ||
        strPermission != "admin") {
        return applyResult(false, "invalid_request", "管理员授权上下文非法",
                           Json::object());
    }
    if (!workflowActorAllowed("", strUser, strSession, "admin", i64NowMs)) {
        return applyResult(false, "forbidden", "需要当前有效的管理员会话", Json::object());
    }
    if (jsCmd.contains("apikey") || jsCmd.contains("api_key")) {
        return applyResult(false, "invalid_request", "配置命令不得包含密钥字段",
                           Json::object());
    }
    OpenAiConfigPutInputV3 input;
    std::string strBaseUrl;
    std::string strProtocol;
    std::string strModel;
    std::string strExpectedResponseModel;
    std::string strOutputMode;
    std::string strChatTokenField;
    std::string strReasoningEffort;
    std::string strWindowMessage;
    if (!readUint64(jsCmd, "expected_revision", input.m_u64ExpectedRevision) ||
        !readString(jsCmd, "base_url", strBaseUrl) ||
        !readString(jsCmd, "protocol", strProtocol) ||
        !readString(jsCmd, "model", strModel) ||
        !readString(jsCmd, "expected_response_model", strExpectedResponseModel) ||
        !readString(jsCmd, "output_mode", strOutputMode) ||
        !readString(jsCmd, "chat_token_field", strChatTokenField) ||
        !readString(jsCmd, "reasoning_effort", strReasoningEffort) ||
        !readOptionalPositiveWindow(jsCmd, "context_window_tokens",
                                    input.m_optContextWindowTokens,
                                    strWindowMessage) ||
        !readOptionalPositiveWindow(jsCmd, "max_output_window_tokens",
                                    input.m_optMaxOutputWindowTokens,
                                    strWindowMessage) ||
        !validateWindowRelationship(input.m_optContextWindowTokens,
                                    input.m_optMaxOutputWindowTokens,
                                    strWindowMessage)) {
        return applyResult(false, "invalid_request", "配置字段缺失或类型错误",
                           Json::object());
    }
    std::string strCanonical;
    if (!normalizeOpenAiBaseUrl(strBaseUrl, strCanonical) || strCanonical != strBaseUrl ||
        !isSupportedOpenAiProtocol(strProtocol) ||
        !isSupportedOpenAiOutputMode(strOutputMode) ||
        !isSupportedOpenAiReasoningEffort(strReasoningEffort) ||
        !isBoundedPrintable(strModel, kOpenAiModelMaxBytes) ||
        !isBoundedPrintable(strExpectedResponseModel, kOpenAiModelMaxBytes)) {
        return applyResult(false, "invalid_request", "配置字段未归一化或超出白名单",
                           Json::object());
    }
    if (strProtocol == kOpenAiChatCompletionsProtocol && strOutputMode.empty()) {
        return applyResult(false, "invalid_request", "Chat 协议必须显式给出 output_mode",
                           Json::object());
    }
    if (strProtocol == kOpenAiProtocol) {
        if (!strChatTokenField.empty()) {
            return applyResult(false, "invalid_request",
                               "openai_response 不接受 chat_token_field", Json::object());
        }
    } else if (strChatTokenField != kOpenAiChatTokenFieldMaxTokens &&
               strChatTokenField != kOpenAiChatTokenFieldMaxCompletionTokens) {
        return applyResult(false, "invalid_request",
                           "chat_token_field 只接受 max_tokens/max_completion_tokens",
                           Json::object());
    }
    const std::optional<OpenAiEndpointClass> optEndpointClass =
        classifyOpenAiBaseUrl(strBaseUrl);
    if (!optEndpointClass.has_value()) {
        return applyResult(false, "invalid_request", "base_url 不在批准白名单内",
                           Json::object());
    }
    input.m_strBaseUrl = strBaseUrl;
    input.m_strProtocol = strProtocol;
    input.m_strModel = strModel;
    input.m_strExpectedResponseModel = strExpectedResponseModel;
    input.m_strOutputMode = strOutputMode;
    input.m_strChatTokenField = strChatTokenField;
    input.m_strReasoningEffort = strReasoningEffort;

    const std::string strIdempotencyKey = stringOrEmpty(jsCmd, "idempotency_key");
    if (!isIdempotencyKeyShape(strIdempotencyKey)) {
        return applyResult(false, "invalid_request", "幂等键必须是 1–128 个可打印 ASCII",
                           Json::object());
    }
    const std::string strTenant = std::string(kConfigV3TenantPrefix) + strUser;
    const std::string strFingerprint = openAiConfigFingerprintV3(input);
    const auto optExisting = m_meta->getIdempotencyRecord(strTenant, strIdempotencyKey);
    if (optExisting.has_value()) {
        std::string strStoredFingerprint;
        if (!readString(*optExisting, "fingerprint", strStoredFingerprint)) {
            return applyResult(false, "idempotency_conflict",
                               "既有幂等记录不可解析，拒绝执行", Json::object());
        }
        if (strStoredFingerprint != strFingerprint) {
            return applyResult(false, "idempotency_conflict",
                               "同幂等键的请求内容不同", Json::object());
        }
        return applyResult(true, std::string(), std::string(),
                           optExisting->value("response", Json::object()));
    }

    StoredConfig current;
    const auto optRaw = m_meta->getGeneric(MetaState::cfMeta(), kOpenAiConfigCurrentKey);
    if (optRaw.has_value()) {
        if (!parseStoredConfig(*optRaw, current)) {
            return applyStorageFailureResult("OpenAI 配置记录损坏");
        }
    }
    if (input.m_u64ExpectedRevision != current.m_u64Revision) {
        return applyResult(false, "ai_revision_conflict",
                           "配置已被其他请求修改，请刷新后重试",
                           Json{{"current_revision", current.m_u64Revision}});
    }
    StoredConfig next;
    next.m_u64Revision = current.m_u64Revision + 1;
    next.m_strBaseUrl = input.m_strBaseUrl;
    next.m_strProtocol = input.m_strProtocol;
    next.m_strModel = input.m_strModel;
    next.m_strExpectedResponseModel = input.m_strExpectedResponseModel;
    next.m_strOutputMode = input.m_strOutputMode;
    next.m_strChatTokenField = input.m_strChatTokenField;
    next.m_strReasoningEffort = input.m_strReasoningEffort;
    next.m_optContextWindowTokens = input.m_optContextWindowTokens;
    next.m_optMaxOutputWindowTokens = input.m_optMaxOutputWindowTokens;
    next.m_eEndpointClass = *optEndpointClass;
    next.m_i64UpdatedAtMs = i64NowMs;
    next.m_strUpdatedBy = strUser;
    const Json jsStored = {{"schema", kConfigRecordSchema},
                           {"revision", next.m_u64Revision},
                           {"base_url", next.m_strBaseUrl},
                           {"protocol", next.m_strProtocol},
                           {"model", next.m_strModel},
                           {"expected_response_model", next.m_strExpectedResponseModel},
                           {"updated_at_ms", next.m_i64UpdatedAtMs},
                           {"updated_by", next.m_strUpdatedBy},
                           {"endpoint_class", openAiEndpointClassCode(next.m_eEndpointClass)},
                           {"output_mode", next.m_strOutputMode},
                           {"chat_token_field", next.m_strChatTokenField},
                           {"reasoning_effort", next.m_strReasoningEffort},
                           {"context_window_tokens",
                            optionalWindowJson(next.m_optContextWindowTokens)},
                           {"max_output_window_tokens",
                            optionalWindowJson(next.m_optMaxOutputWindowTokens)}};
    const Json jsResponse = publicConfigJson(next);
    std::vector<MetaState::RawWrite> vWrites;
    vWrites.push_back(MetaState::rawPut(MetaState::cfMeta(), kOpenAiConfigCurrentKey,
                                        canonicalJson(jsStored)));
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfMeta(), openAiConfigRevisionKey(next.m_u64Revision),
        canonicalJson(jsStored)));
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfIdempotency(), keyIdempotency(strTenant, strIdempotencyKey),
        canonicalJson(idempotencyRecordJson(strTenant, strIdempotencyKey, strFingerprint,
                                            i64NowMs, jsResponse))));
    if (!m_meta->applyBatch(vWrites)) {
        return applyStorageFailureResult("OpenAI 配置落盘失败");
    }
    return applyResult(true, std::string(), std::string(), jsResponse);
}

std::string DistributedEngine::applyAiFeatureSetV1(const Json &jsCmd) {
    using namespace ai;
    const auto iterAuth = jsCmd.find("request_authorization");
    if (iterAuth == jsCmd.end() || !iterAuth->is_object()) {
        return applyResult(false, "forbidden", "缺少管理员会话上下文", Json::object());
    }
    const Json &jsAuth = *iterAuth;
    std::string strProject;
    std::string strUser;
    std::string strSession;
    std::string strPermission;
    std::int64_t i64NowMs = 0;
    if (!readString(jsAuth, "project_id", strProject) ||
        !readString(jsAuth, "user_id", strUser) ||
        !readString(jsAuth, "session_digest", strSession) ||
        !readString(jsAuth, "permission", strPermission) ||
        !readInt64(jsAuth, "now_ms", i64NowMs) ||
        !strProject.empty() || strUser.empty() || strSession.empty() ||
        strPermission != "admin") {
        return applyResult(false, "invalid_request", "管理员授权上下文非法",
                           Json::object());
    }
    if (!workflowActorAllowed("", strUser, strSession, "admin", i64NowMs)) {
        return applyResult(false, "forbidden", "需要当前有效的管理员会话", Json::object());
    }
    std::uint64_t u64Expected = 0;
    const auto iterProfile = jsCmd.find("profile_enabled");
    const auto iterAnnotation = jsCmd.find("annotation_enabled");
    const auto iterQc = jsCmd.find("qc_enabled");
    if (!readUint64(jsCmd, "expected_revision", u64Expected) ||
        iterProfile == jsCmd.end() || !iterProfile->is_boolean() ||
        iterAnnotation == jsCmd.end() || !iterAnnotation->is_boolean() ||
        iterQc == jsCmd.end() || !iterQc->is_boolean()) {
        return applyResult(false, "invalid_request", "能力开关字段缺失或类型错误",
                           Json::object());
    }
    AiFeatureSetInput input;
    input.m_u64ExpectedRevision = u64Expected;
    input.m_bProfileEnabled = iterProfile->get<bool>();
    input.m_bAnnotationEnabled = iterAnnotation->get<bool>();
    input.m_bQcEnabled = iterQc->get<bool>();
    const std::string strIdempotencyKey = stringOrEmpty(jsCmd, "idempotency_key");
    if (!isIdempotencyKeyShape(strIdempotencyKey)) {
        return applyResult(false, "invalid_request", "幂等键必须是 1–128 个可打印 ASCII",
                           Json::object());
    }
    const std::string strTenant = std::string(kFeatureTenantPrefix) + strUser;
    const std::string strFingerprint = aiFeatureFingerprint(input);
    const auto optExisting = m_meta->getIdempotencyRecord(strTenant, strIdempotencyKey);
    if (optExisting.has_value()) {
        std::string strStoredFingerprint;
        if (!readString(*optExisting, "fingerprint", strStoredFingerprint)) {
            return applyResult(false, "idempotency_conflict",
                               "既有幂等记录不可解析，拒绝执行", Json::object());
        }
        if (strStoredFingerprint != strFingerprint) {
            return applyResult(false, "idempotency_conflict",
                               "同幂等键的请求内容不同", Json::object());
        }
        return applyResult(true, std::string(), std::string(),
                           optExisting->value("response", Json::object()));
    }
    StoredFeature current;
    if (!readFeatureRecord(*m_meta, current)) {
        return applyStorageFailureResult("AI 能力记录损坏");
    }
    if (u64Expected != current.m_u64Revision) {
        return applyResult(false, "ai_revision_conflict",
                           "能力开关已被其他请求修改，请刷新后重试",
                           Json{{"current_revision", current.m_u64Revision}});
    }
    StoredFeature next = current;
    next.m_u64Revision = current.m_u64Revision + 1;
    next.m_bProfileEnabled = input.m_bProfileEnabled;
    next.m_bAnnotationEnabled = input.m_bAnnotationEnabled;
    next.m_bQcEnabled = input.m_bQcEnabled;
    next.m_i64UpdatedAtMs = i64NowMs;
    next.m_strUpdatedBy = strUser;
    const Json jsResponse = featurePublicJson(next);
    std::vector<MetaState::RawWrite> vWrites;
    vWrites.push_back(MetaState::rawPut(MetaState::cfMeta(), kAiFeatureKey,
                                        canonicalJson(featureRecordJson(next))));
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfIdempotency(), keyIdempotency(strTenant, strIdempotencyKey),
        canonicalJson(idempotencyRecordJson(strTenant, strIdempotencyKey, strFingerprint,
                                            i64NowMs, jsResponse))));
    if (!m_meta->applyBatch(vWrites)) {
        return applyStorageFailureResult("AI 能力开关落盘失败");
    }
    return applyResult(true, std::string(), std::string(), jsResponse);
}

std::string DistributedEngine::applyAiWorkerRegisterV1(const Json &jsCmd) {
    using namespace ai;
    const auto iterAuth = jsCmd.find("request_authorization");
    if (iterAuth == jsCmd.end() || !iterAuth->is_object()) {
        return applyResult(false, "forbidden", "缺少管理员会话上下文", Json::object());
    }
    const Json &jsAuth = *iterAuth;
    std::string strAuthProject;
    std::string strUser;
    std::string strSession;
    std::string strPermission;
    std::int64_t i64NowMs = 0;
    if (!readString(jsAuth, "project_id", strAuthProject) ||
        !readString(jsAuth, "user_id", strUser) ||
        !readString(jsAuth, "session_digest", strSession) ||
        !readString(jsAuth, "permission", strPermission) ||
        !readInt64(jsAuth, "now_ms", i64NowMs) ||
        !strAuthProject.empty() || strUser.empty() || strSession.empty() ||
        strPermission != "admin") {
        return applyResult(false, "invalid_request", "管理员授权上下文非法",
                           Json::object());
    }
    if (!workflowActorAllowed("", strUser, strSession, "admin", i64NowMs)) {
        return applyResult(false, "forbidden", "需要当前有效的管理员会话", Json::object());
    }
    if (!exactKeys(jsCmd, {"op", "cv", "worker_registration_id", "user_id", "project_id",
                           "enabled", "can_check_profiles", "idempotency_key",
                           "request_authorization"})) {
        return applyResult(false, "invalid_request", "登记字段不在白名单内", Json::object());
    }
    AiWorkerRegisterInput input;
    std::string strWorkerId;
    const auto iterEnabled = jsCmd.find("enabled");
    const auto iterCheck = jsCmd.find("can_check_profiles");
    if (!readString(jsCmd, "worker_registration_id", strWorkerId) ||
        !readString(jsCmd, "user_id", input.m_strUserId) ||
        !readString(jsCmd, "project_id", input.m_strProjectId) ||
        iterEnabled == jsCmd.end() || !iterEnabled->is_boolean() ||
        iterCheck == jsCmd.end() || !iterCheck->is_boolean()) {
        return applyResult(false, "invalid_request", "登记字段缺失或类型错误",
                           Json::object());
    }
    input.m_bEnabled = iterEnabled->get<bool>();
    input.m_bCanCheckProfiles = iterCheck->get<bool>();
    const std::string strIdempotencyKey = stringOrEmpty(jsCmd, "idempotency_key");
    if (!isIdempotencyKeyShape(strIdempotencyKey) ||
        strWorkerId != aiWorkerRegistrationId(input.m_strProjectId, input.m_strUserId,
                                              strIdempotencyKey)) {
        return applyResult(false, "invalid_request", "登记 ID 不是服务端派生值",
                           Json::object());
    }
    const std::string strTenant = std::string(kWorkerTenantPrefix) + strUser;
    const std::string strFingerprint = aiWorkerRegisterFingerprint(input);
    const auto optExisting = m_meta->getIdempotencyRecord(strTenant, strIdempotencyKey);
    if (optExisting.has_value()) {
        std::string strStoredFingerprint;
        if (!readString(*optExisting, "fingerprint", strStoredFingerprint)) {
            return applyResult(false, "idempotency_conflict",
                               "既有幂等记录不可解析，拒绝执行", Json::object());
        }
        if (strStoredFingerprint != strFingerprint) {
            return applyResult(false, "idempotency_conflict",
                               "同幂等键的请求内容不同", Json::object());
        }
        return applyResult(true, std::string(), std::string(),
                           optExisting->value("response", Json::object()));
    }
    if (!m_meta->getProjectRecord(input.m_strProjectId).has_value()) {
        return applyResult(false, "not_found", "项目不存在", Json::object());
    }
    const auto optTarget = loadUserById(input.m_strUserId);
    if (!optTarget.has_value() || optTarget->m_bDisabled) {
        return applyResult(false, "invalid_request", "目标账户不存在或已禁用",
                           Json::object());
    }
    if (!optTarget->m_bAdmin) {
        const auto optGrant = m_meta->getGeneric(
            MetaState::cfMeta(),
            keyUserProject(input.m_strUserId, input.m_strProjectId));
        if (!optGrant.has_value()) {
            return applyResult(false, "ai_invalid_state",
                               "目标账户没有该项目的 data.convert", Json::object());
        }
        const auto optProject = decodeUserProject(*optGrant);
        if (!optProject.has_value() ||
            !hasProjectPermission(projectPermissions(optProject->m_jsPermissions,
                                                     optProject->m_bCanWrite),
                                  "data.convert")) {
            return applyResult(false, "ai_invalid_state",
                               "目标账户没有该项目的 data.convert", Json::object());
        }
    }
    const auto optExistingIndex = m_meta->getGeneric(
        MetaState::cfMeta(),
        aiWorkerRegistrationUserKey(input.m_strProjectId, input.m_strUserId));
    if (optExistingIndex.has_value() && *optExistingIndex != strWorkerId) {
        return applyResult(false, "ai_invalid_state",
                           "该账户在此项目已有 AI Worker 登记", Json::object());
    }
    AiWorkerRegistrationRecord record;
    record.m_strId = strWorkerId;
    record.m_strUserId = input.m_strUserId;
    record.m_strProjectId = input.m_strProjectId;
    record.m_bEnabled = input.m_bEnabled;
    record.m_bCanCheckProfiles = input.m_bCanCheckProfiles;
    record.m_u64Revision = 1;
    record.m_i64UpdatedAtMs = i64NowMs;
    record.m_strUpdatedBy = strUser;
    const Json jsResponse = aiWorkerRegistrationJson(record);
    std::vector<MetaState::RawWrite> vWrites;
    vWrites.push_back(MetaState::rawPut(MetaState::cfMeta(),
                                        aiWorkerRegistrationKey(strWorkerId),
                                        canonicalJson(workerRecordJson(record))));
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfMeta(),
        aiWorkerRegistrationUserKey(input.m_strProjectId, input.m_strUserId), strWorkerId));
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfIdempotency(), keyIdempotency(strTenant, strIdempotencyKey),
        canonicalJson(idempotencyRecordJson(strTenant, strIdempotencyKey, strFingerprint,
                                            i64NowMs, jsResponse))));
    if (!m_meta->applyBatch(vWrites)) {
        return applyStorageFailureResult("AI Worker 登记落盘失败");
    }
    return applyResult(true, std::string(), std::string(), jsResponse);
}

std::string DistributedEngine::applyAiWorkerUpdateV1(const Json &jsCmd) {
    using namespace ai;
    const auto iterAuth = jsCmd.find("request_authorization");
    if (iterAuth == jsCmd.end() || !iterAuth->is_object()) {
        return applyResult(false, "forbidden", "缺少管理员会话上下文", Json::object());
    }
    const Json &jsAuth = *iterAuth;
    std::string strAuthProject;
    std::string strUser;
    std::string strSession;
    std::string strPermission;
    std::int64_t i64NowMs = 0;
    if (!readString(jsAuth, "project_id", strAuthProject) ||
        !readString(jsAuth, "user_id", strUser) ||
        !readString(jsAuth, "session_digest", strSession) ||
        !readString(jsAuth, "permission", strPermission) ||
        !readInt64(jsAuth, "now_ms", i64NowMs) ||
        !strAuthProject.empty() || strUser.empty() || strSession.empty() ||
        strPermission != "admin") {
        return applyResult(false, "invalid_request", "管理员授权上下文非法",
                           Json::object());
    }
    if (!workflowActorAllowed("", strUser, strSession, "admin", i64NowMs)) {
        return applyResult(false, "forbidden", "需要当前有效的管理员会话", Json::object());
    }
    if (!exactKeys(jsCmd, {"op", "cv", "worker_registration_id", "expected_revision",
                           "enabled", "can_check_profiles_present",
                           "can_check_profiles", "idempotency_key",
                           "request_authorization"})) {
        return applyResult(false, "invalid_request", "更新字段不在白名单内", Json::object());
    }
    std::string strWorkerId;
    std::uint64_t u64Expected = 0;
    bool bEnabled = false;
    bool bCheckPresent = false;
    bool bCheck = false;
    const auto iterEnabled = jsCmd.find("enabled");
    const auto iterPresent = jsCmd.find("can_check_profiles_present");
    const auto iterCheck = jsCmd.find("can_check_profiles");
    if (!readString(jsCmd, "worker_registration_id", strWorkerId) ||
        !readUint64(jsCmd, "expected_revision", u64Expected) ||
        iterEnabled == jsCmd.end() || !iterEnabled->is_boolean() ||
        iterPresent == jsCmd.end() || !iterPresent->is_boolean() ||
        iterCheck == jsCmd.end() || !iterCheck->is_boolean()) {
        return applyResult(false, "invalid_request", "更新字段缺失或类型错误",
                           Json::object());
    }
    bEnabled = iterEnabled->get<bool>();
    bCheckPresent = iterPresent->get<bool>();
    bCheck = iterCheck->get<bool>();
    const std::string strIdempotencyKey = stringOrEmpty(jsCmd, "idempotency_key");
    if (!isIdempotencyKeyShape(strIdempotencyKey)) {
        return applyResult(false, "invalid_request", "幂等键必须是 1–128 个可打印 ASCII",
                           Json::object());
    }
    const std::string strTenant =
        std::string(kWorkerUpdateTenantPrefix) + strUser + ":" + strWorkerId;
    std::string strFingerprint;
    {
        AiWorkerUpdateInput fpInput;
        fpInput.m_u64ExpectedRevision = u64Expected;
        fpInput.m_bEnabled = bEnabled;
        fpInput.m_bCanCheckProfilesPresent = bCheckPresent;
        fpInput.m_bCanCheckProfiles = bCheck;
        strFingerprint = aiWorkerUpdateFingerprint(strWorkerId, fpInput);
    }
    const auto optExisting = m_meta->getIdempotencyRecord(strTenant, strIdempotencyKey);
    if (optExisting.has_value()) {
        std::string strStoredFingerprint;
        if (!readString(*optExisting, "fingerprint", strStoredFingerprint)) {
            return applyResult(false, "idempotency_conflict",
                               "既有幂等记录不可解析，拒绝执行", Json::object());
        }
        if (strStoredFingerprint != strFingerprint) {
            return applyResult(false, "idempotency_conflict",
                               "同幂等键的请求内容不同", Json::object());
        }
        return applyResult(true, std::string(), std::string(),
                           optExisting->value("response", Json::object()));
    }
    const auto optRaw = m_meta->getGeneric(MetaState::cfMeta(),
                                           aiWorkerRegistrationKey(strWorkerId));
    if (!optRaw.has_value()) {
        return applyResult(false, "not_found", "AI Worker 登记不存在", Json::object());
    }
    AiWorkerRegistrationRecord record;
    if (!parseAiWorkerRegistrationRecord(*optRaw, record)) {
        return applyStorageFailureResult("AI Worker 登记记录损坏");
    }
    if (u64Expected != record.m_u64Revision) {
        return applyResult(false, "ai_revision_conflict",
                           "AI Worker 登记已被其他请求修改，请刷新后重试",
                           Json{{"current_revision", record.m_u64Revision}});
    }
    record.m_u64Revision = record.m_u64Revision + 1;
    record.m_bEnabled = bEnabled;
    if (bCheckPresent) record.m_bCanCheckProfiles = bCheck;
    record.m_i64UpdatedAtMs = i64NowMs;
    record.m_strUpdatedBy = strUser;
    const Json jsResponse = aiWorkerRegistrationJson(record);
    std::vector<MetaState::RawWrite> vWrites;
    vWrites.push_back(MetaState::rawPut(MetaState::cfMeta(),
                                        aiWorkerRegistrationKey(strWorkerId),
                                        canonicalJson(workerRecordJson(record))));
    vWrites.push_back(MetaState::rawPut(
        MetaState::cfIdempotency(), keyIdempotency(strTenant, strIdempotencyKey),
        canonicalJson(idempotencyRecordJson(strTenant, strIdempotencyKey, strFingerprint,
                                            i64NowMs, jsResponse))));
    if (!m_meta->applyBatch(vWrites)) {
        return applyStorageFailureResult("AI Worker 登记更新落盘失败");
    }
    return applyResult(true, std::string(), std::string(), jsResponse);
}

EngineResult DistributedEngine::aiOpenAiConfigGet() {
    using namespace ai;
    const auto optRaw = m_meta->getGeneric(MetaState::cfMeta(), kOpenAiConfigCurrentKey);
    if (!optRaw.has_value()) {
        return {200, defaultConfigJson()};
    }
    StoredConfig config;
    if (!parseStoredConfig(*optRaw, config)) {
        return aiConfigError(503, "database_unavailable", "OpenAI 配置记录损坏");
    }
    Json jsConfig = publicConfigJson(config);
    AiProjectConfigSnapshot activationConfig;
    std::string strMessage;
    if (parseAiProjectConfigRecord(*optRaw, activationConfig, strMessage)) {
        jsConfig["activation_sha256"] = activationConfig.m_strSha256;
    }
    return {200, std::move(jsConfig)};
}

EngineResult DistributedEngine::aiOpenAiConfigPut(const std::string &strUserId,
                                                  const std::string &strSessionDigest,
                                                  const Json &jsRequest,
                                                  const std::string &strIdempotencyKey) {
    using namespace ai;
    if (strUserId.empty() || strSessionDigest.empty()) {
        return aiConfigError(401, "unauthorized", "需要管理员登录会话");
    }
    if (!isIdempotencyKeyShape(strIdempotencyKey)) {
        return aiConfigError(400, "invalid_request",
                             "Idempotency-Key 必须是 1–128 个可打印 ASCII 字符");
    }
    // 省略 output_mode 时沿用当前记录：只读取当前头用于默认化，最终 CAS 仍在 apply。
    bool bHasCurrent = false;
    std::string strCurrentProtocol;
    std::string strCurrentOutputMode;
    const auto optRaw = m_meta->getGeneric(MetaState::cfMeta(), kOpenAiConfigCurrentKey);
    if (optRaw.has_value()) {
        StoredConfig current;
        if (parseStoredConfig(*optRaw, current)) {
            bHasCurrent = true;
            strCurrentProtocol = current.m_strProtocol;
            strCurrentOutputMode = current.m_strOutputMode;
        }
    }
    // 显式携带任一新增元数据字段 -> cv34；否则保持既有 cv28 字节语义。
    const bool bHasMetadataFields =
        jsRequest.is_object() &&
        (jsRequest.contains("reasoning_effort") ||
         jsRequest.contains("context_window_tokens") ||
         jsRequest.contains("max_output_window_tokens"));
    if (bHasMetadataFields) {
        OpenAiConfigPutInputV3 input;
        std::string strMessage;
        if (!validateOpenAiConfigPutBodyV3(jsRequest, bHasCurrent, strCurrentProtocol,
                                           strCurrentOutputMode, input, strMessage)) {
            return aiConfigError(400, "invalid_request", strMessage);
        }
        const std::string strCommand = encodeAiConfigSetV3Command(
            input, strUserId, strSessionDigest, epochMsNow(), strIdempotencyKey);
        return translateAiConfigCommit(commit(strCommand));
    }
    OpenAiConfigPutInputV2 input;
    std::string strMessage;
    if (!validateOpenAiConfigPutBodyV2(jsRequest, bHasCurrent, strCurrentProtocol,
                                       strCurrentOutputMode, input, strMessage)) {
        return aiConfigError(400, "invalid_request", strMessage);
    }
    const std::string strCommand = encodeAiConfigSetV2Command(
        input, strUserId, strSessionDigest, epochMsNow(), strIdempotencyKey);
    return translateAiConfigCommit(commit(strCommand));
}

// ---- cv28：能力开关与 Worker 登记入口（管理员身份由认证层派生） ----

EngineResult DistributedEngine::aiSetFeatures(const std::string &strUserId,
                                              const std::string &strSessionDigest,
                                              const Json &jsRequest,
                                              const std::string &strIdempotencyKey) {
    using namespace ai;
    if (strUserId.empty() || strSessionDigest.empty()) {
        return aiConfigError(401, "unauthorized", "需要管理员登录会话");
    }
    if (!isIdempotencyKeyShape(strIdempotencyKey)) {
        return aiConfigError(400, "invalid_request",
                             "Idempotency-Key 必须是 1–128 个可打印 ASCII 字符");
    }
    AiFeatureSetInput input;
    std::string strMessage;
    if (!validateAiFeatureSetBody(jsRequest, input, strMessage)) {
        return aiConfigError(400, "invalid_request", strMessage);
    }
    return translateAiConfigCommit(
        commit(encodeAiFeatureSetCommand(input, strUserId, strSessionDigest,
                                         epochMsNow(), strIdempotencyKey)));
}

EngineResult DistributedEngine::aiGetFeatures() {
    using namespace ai;
    StoredFeature feature;
    if (!readFeatureRecord(*m_meta, feature)) {
        return aiConfigError(503, "database_unavailable", "AI 能力记录损坏");
    }
    return {200, featurePublicJson(feature)};
}

EngineResult DistributedEngine::aiRegisterWorker(const std::string &strUserId,
                                                 const std::string &strSessionDigest,
                                                 const Json &jsRequest,
                                                 const std::string &strIdempotencyKey) {
    using namespace ai;
    if (strUserId.empty() || strSessionDigest.empty()) {
        return aiConfigError(401, "unauthorized", "需要管理员登录会话");
    }
    if (!isIdempotencyKeyShape(strIdempotencyKey)) {
        return aiConfigError(400, "invalid_request",
                             "Idempotency-Key 必须是 1–128 个可打印 ASCII 字符");
    }
    AiWorkerRegisterInput input;
    std::string strMessage;
    if (!validateAiWorkerRegisterBody(jsRequest, input, strMessage)) {
        return aiConfigError(400, "invalid_request", strMessage);
    }
    const std::string strWorkerId =
        aiWorkerRegistrationId(input.m_strProjectId, input.m_strUserId, strIdempotencyKey);
    return translateAiConfigCommit(
        commit(encodeAiWorkerRegisterCommand(input, strWorkerId, strUserId,
                                             strSessionDigest, epochMsNow(),
                                             strIdempotencyKey)),
        201);
}

EngineResult DistributedEngine::aiUpdateWorker(const std::string &strUserId,
                                               const std::string &strSessionDigest,
                                               const std::string &strWorkerId,
                                               const Json &jsRequest,
                                               const std::string &strIdempotencyKey) {
    using namespace ai;
    if (strUserId.empty() || strSessionDigest.empty()) {
        return aiConfigError(401, "unauthorized", "需要管理员登录会话");
    }
    if (!isIdempotencyKeyShape(strIdempotencyKey)) {
        return aiConfigError(400, "invalid_request",
                             "Idempotency-Key 必须是 1–128 个可打印 ASCII 字符");
    }
    if (strWorkerId.empty() || strWorkerId.size() > 64) {
        return aiConfigError(404, "not_found", "AI Worker 登记不存在");
    }
    AiWorkerUpdateInput input;
    std::string strMessage;
    if (!validateAiWorkerUpdateBody(jsRequest, input, strMessage)) {
        return aiConfigError(400, "invalid_request", strMessage);
    }
    return translateAiConfigCommit(
        commit(encodeAiWorkerUpdateCommand(strWorkerId, input, strUserId,
                                           strSessionDigest, epochMsNow(),
                                           strIdempotencyKey)));
}

EngineResult DistributedEngine::aiGetWorker(const std::string &strWorkerId) {
    using namespace ai;
    if (strWorkerId.empty() || strWorkerId.size() > 64) {
        return aiConfigError(404, "not_found", "AI Worker 登记不存在");
    }
    const auto optRaw = m_meta->getGeneric(MetaState::cfMeta(),
                                           aiWorkerRegistrationKey(strWorkerId));
    if (!optRaw.has_value()) {
        return aiConfigError(404, "not_found", "AI Worker 登记不存在");
    }
    AiWorkerRegistrationRecord record;
    if (!parseAiWorkerRegistrationRecord(*optRaw, record)) {
        return aiConfigError(503, "database_unavailable", "AI Worker 登记记录损坏");
    }
    return {200, aiWorkerRegistrationJson(record)};
}

EngineResult DistributedEngine::aiListWorkers(const std::string &strProjectId, int nLimit) {
    using namespace ai;
    const int nBound = nLimit <= 0 ? 50 : std::min(nLimit, 200);
    Json jsItems = Json::array();
    const auto vEntries =
        m_meta->scanGenericWithKeys(MetaState::cfMeta(), kAiWorkerRegistrationPrefix);
    std::size_t nSeen = 0;
    for (const auto &entry : vEntries) {
        if (++nSeen > 1000) break;
        AiWorkerRegistrationRecord record;
        if (!parseAiWorkerRegistrationRecord(entry.m_strValue, record)) continue;
        if (!strProjectId.empty() && record.m_strProjectId != strProjectId) continue;
        if (static_cast<int>(jsItems.size()) >= nBound) continue;
        jsItems.push_back(aiWorkerRegistrationJson(record));
    }
    return {200, Json{{"items", std::move(jsItems)},
                      {"next_cursor", nullptr},
                      {"truncated", nSeen > 1000}}};
}

bool DistributedEngine::aiHasUsableWorker(const std::string &strProjectId,
                                          bool bRequireProfileCheck) {
    using namespace ai;
    const auto vEntries =
        m_meta->scanGenericWithKeys(MetaState::cfMeta(), kAiWorkerRegistrationPrefix);
    std::size_t nSeen = 0;
    for (const auto &entry : vEntries) {
        if (++nSeen > 1000) break;
        AiWorkerRegistrationRecord record;
        if (!parseAiWorkerRegistrationRecord(entry.m_strValue, record)) continue;
        if (record.m_strProjectId != strProjectId || !record.m_bEnabled) continue;
        if (bRequireProfileCheck && !record.m_bCanCheckProfiles) continue;
        const auto optUser = loadUserById(record.m_strUserId);
        if (!optUser.has_value() || optUser->m_bDisabled) continue;
        if (optUser->m_bAdmin) return true;
        const auto optGrant = m_meta->getGeneric(
            MetaState::cfMeta(), keyUserProject(record.m_strUserId, strProjectId));
        if (!optGrant.has_value()) continue;
        const auto optProject = decodeUserProject(*optGrant);
        if (!optProject.has_value()) continue;
        if (hasProjectPermission(projectPermissions(optProject->m_jsPermissions,
                                                    optProject->m_bCanWrite),
                                 "data.convert")) {
            return true;
        }
    }
    return false;
}

Json DistributedEngine::aiCapabilityRecord(const std::string &strProjectId) {
    using namespace ai;
    StoredFeature feature;
    const bool bFeatureRead = readFeatureRecord(*m_meta, feature);
    bool bProfileFlag = false;
    bool bAnnotationFlag = false;
    bool bQcFlag = false;
    if (bFeatureRead) {
        bProfileFlag = feature.m_bProfileEnabled;
        bAnnotationFlag = feature.m_bAnnotationEnabled;
        bQcFlag = feature.m_bQcEnabled;
    }
    // 配置/Profile：当前头存在且已归一化、协议与输出模式都在受支持枚举内。
    bool bConfigured = false;
    std::string strProtocol;
    std::string strOutputMode;
    std::string strBaseUrl;
    std::string strModel;
    std::string strExpectedModel;
    std::string strChatTokenField;
    std::uint64_t u64ConfigRevision = 0;
    const auto optRaw = m_meta->getGeneric(MetaState::cfMeta(), kOpenAiConfigCurrentKey);
    if (optRaw.has_value()) {
        StoredConfig config;
        if (parseStoredConfig(*optRaw, config)) {
            bConfigured = true;
            strProtocol = config.m_strProtocol;
            strOutputMode = config.m_strOutputMode;
            strBaseUrl = config.m_strBaseUrl;
            strModel = config.m_strModel;
            strExpectedModel = config.m_strExpectedResponseModel;
            strChatTokenField = config.m_strChatTokenField;
            u64ConfigRevision = config.m_u64Revision;
        }
    }
    const bool bWorkerAny = aiHasUsableWorker(strProjectId, false);
    const bool bWorkerProfile = aiHasUsableWorker(strProjectId, true);
    bool bIsolated = false;
    {
        const auto optGate = m_meta->getGeneric(
            MetaState::cfMeta(),
            std::string(kAiIsolatedGatePrefix) + encodeSegment(strProjectId));
        if (optGate.has_value()) {
            try {
                const Json jsGate = parseJsonStrict(*optGate, "ai isolated gate");
                bIsolated = jsGate.value("schema", std::string()) == "sp_ai_isolated_v1" &&
                            jsGate.value("enabled", false);
            } catch (const std::exception &) {
                bIsolated = false;
            }
        }
    }
    // 隔离 pilot 只认精确的 R4 Chat 冻结 Profile；不把任意 Chat 配置当成 ready。
    const bool bPilotWire =
        strProtocol == kOpenAiChatCompletionsProtocol &&
        strBaseUrl == kOpenAiNamedBaseUrl && strModel == "deepseek-v4.1-flash" &&
        strExpectedModel == "deepseek-v4.1-flash" &&
        strOutputMode == kOpenAiOutputModePromptJson &&
        strChatTokenField == kOpenAiChatTokenFieldMaxTokens;
    // 生产：只认项目激活记录（项目、Profile kind、精确 R4 Chat 契约与配置摘要）。
    // 不新增 readiness/客户端导入标志，只收敛既有 capability 字段。
    const AiProjectActivationEvaluation production =
        evaluateProjectAiActivation(*m_meta, strProjectId, epochMsNow());
    const bool bProductionActive =
        production.m_bAllowed &&
        production.m_record.m_strProfileKind ==
            kAiProjectActivationProfileKindAnnotation &&
        production.m_record.m_window.m_strInputMode ==
            kAiProjectActivationInputModeImage;
    bool bProductionWire = false;
    if (bProductionActive && bConfigured) {
        const AiProjectActivationConfigBinding &binding = production.m_record.m_config;
        bProductionWire =
            strProtocol == kOpenAiChatCompletionsProtocol &&
            strBaseUrl == binding.m_strBaseUrl && strModel == binding.m_strModel &&
            strModel == "deepseek-v4.1-flash" && strExpectedModel == strModel &&
            strExpectedModel == binding.m_strExpectedResponseModel &&
            strOutputMode == binding.m_strOutputMode &&
            strChatTokenField == binding.m_strChatTokenField;
    }
    // 独立 QC 激活：与标注记录分开读取；QC-only 项目也必须有完整全局端点/模型字段。
    const AiProjectActivationEvaluation qcProduction =
        evaluateProjectAiActivation(*m_meta, strProjectId, epochMsNow(),
                                     AiProjectActivationPurpose::kQc,
                                     /*bAllowQcEpisode=*/true,
                                     /*bAllowQcSyncEpisode=*/true);
    const bool bQcProductionActive =
        qcProduction.m_bAllowed &&
        qcProduction.m_record.m_strProfileKind == kAiProjectActivationProfileKindQc &&
        qcProduction.m_record.m_window.m_strInputMode ==
            kAiProjectActivationInputModeImage;
    // 同步策略必须先于整段判断：camera_keys 记录即使 window_us>5s 也只能投影为
    // episode_sync，不能被降级成普通 episode。
    const bool bQcSyncPolicy =
        bQcProductionActive &&
        aiProjectActivationQcIsSyncPolicy(qcProduction.m_record);
    const bool bQcEpisodePolicy =
        bQcProductionActive && !bQcSyncPolicy &&
        aiProjectActivationQcIsEpisodePolicy(qcProduction.m_record);
    bool bQcProductionWire = false;
    if (bQcProductionActive && bConfigured) {
        const AiProjectActivationConfigBinding &binding = qcProduction.m_record.m_config;
        bQcProductionWire =
            strProtocol == kOpenAiChatCompletionsProtocol &&
            strBaseUrl == binding.m_strBaseUrl && strModel == binding.m_strModel &&
            strModel == kAiProjectActivationQcModel && strExpectedModel == strModel &&
            strExpectedModel == binding.m_strExpectedResponseModel &&
            strOutputMode == binding.m_strOutputMode &&
            strChatTokenField == binding.m_strChatTokenField;
    }
    if (bProductionWire) {
        bProfileFlag = true;
        bAnnotationFlag = true;
        bQcFlag = false;
    }
    if (bQcProductionWire) {
        // QC 激活不隐含 annotation_enabled；反之亦然。
        bProfileFlag = true;
        bQcFlag = true;
    }
    const bool bProtocolExecutable =
        bConfigured && (strProtocol == kAiExecutableProtocol ||
                        (bIsolated && bPilotWire) || bProductionWire ||
                        bQcProductionWire);

    const char *szBlocker = nullptr;
    if (!(bProfileFlag || bAnnotationFlag || bQcFlag)) {
        szBlocker = kAiBlockerFeatureDisabled;
    } else if (!bConfigured) {
        szBlocker = kAiBlockerProfileMissing;
    } else if (!bWorkerAny) {
        szBlocker = kAiBlockerWorkerMissing;
    } else if (!bProtocolExecutable) {
        szBlocker = kAiBlockerProtocol;
    } else if (!bIsolated) {
        szBlocker = kAiBlockerIsolated;
    }
    if (bProductionWire || bQcProductionWire) szBlocker = nullptr;
    const bool bExecutionReady = szBlocker == nullptr;

    const bool bAnnotationReady =
        bExecutionReady && bAnnotationFlag && (bProductionActive || bIsolated);
    const bool bQcReady =
        bQcProductionWire ||
        (bExecutionReady && bQcFlag && !bProductionActive && bIsolated);

    Json jsProtocols = Json::array({kOpenAiProtocol, kOpenAiChatCompletionsProtocol});
    Json jsOutputModes = Json::array({kOpenAiOutputModeJsonSchema,
                                      kOpenAiOutputModeJsonObject,
                                      kOpenAiOutputModePromptJson});
    Json jsCapability = Json{
        {"enabled", bExecutionReady},
        {"feature_enabled", (bProfileFlag || bAnnotationFlag || bQcFlag) && bConfigured &&
                                bWorkerAny},
        {"profile_enabled",
         bExecutionReady && bProfileFlag &&
             (bWorkerProfile || bProductionActive || bQcProductionActive)},
        {"annotation_enabled", bAnnotationReady},
        {"qc_enabled", bQcReady},
        {"draft_import_enabled", bProductionWire},
        {"command_version",
         bQcProductionWire
             ? (bQcSyncPolicy
                    ? cmd::kAiQcSyncEpisodeCommandVersion
                    : (bQcEpisodePolicy ? cmd::kAiQcEpisodeCommandVersion
                                        : cmd::kAiQcActivationCommandVersion))
             : (bProductionWire
                    ? kAiProductionCommandVersion
                    : (bExecutionReady ? cmd::kAiFrozenTaskCommandVersion
                                       : cmd::kAiControlCommandVersion))},
        {"protocols", std::move(jsProtocols)},
        {"protocol", bConfigured ? Json(strProtocol) : Json(nullptr)},
        {"output_modes", std::move(jsOutputModes)},
        {"output_mode", bConfigured ? Json(strOutputMode) : Json(nullptr)},
        {"execution_supported", bExecutionReady},
        {"execution_blocker", szBlocker == nullptr ? Json(nullptr) : Json(szBlocker)},
        {"limits", Json::object()},
        {"config_revision", bConfigured ? Json(u64ConfigRevision) : Json(nullptr)},
        {"base_url", bConfigured ? Json(strBaseUrl) : Json(nullptr)},
        {"model", bConfigured ? Json(strModel) : Json(nullptr)},
        {"max_window_us",
         bProductionWire
             ? Json(production.m_record.m_window.m_u64WindowUs)
             : (bQcProductionWire
                    ? Json(qcProduction.m_record.m_window.m_u64WindowUs)
                    : (bIsolated ? Json(std::uint64_t{5000000}) : Json(nullptr)))},
        {"modalities", (bProductionWire || bQcProductionWire || bIsolated)
                           ? Json::array({"image"})
                           : Json::array()},
        // QC window 可包含多条冻结 segment（本 pilot 三条）：max_items 是 segment 上限，
        // 不是 HTTP 调用次数；一次调用仍只发放一次。两者同时有效时，公共 max_* 保留
        // 标注语义，QC 自己的上限只走 qc_max_*，避免标注 UI 误用 QC 窗口。
        {"max_items",
         bProductionWire
             ? Json(production.m_record.m_window.m_u64MaxCallsPerAttempt)
             : (bQcProductionWire
                    ? Json(static_cast<std::uint64_t>(
                          aiProjectActivationQcMaxSegments(qcProduction.m_record)))
                    : (bIsolated ? Json(std::uint64_t{3}) : Json(nullptr)))},
        {"feature_revision", feature.m_u64Revision}};
    if (bProductionWire) {
        jsCapability["activation_policy_digest"] = production.m_strPolicyDigest;
        jsCapability["activation_generation"] = production.m_record.m_strAuthorizationGeneration;
        jsCapability["camera_key"] = production.m_record.m_strCamera;
    }
    if (bQcProductionWire) {
        jsCapability["qc_activation_policy_digest"] = qcProduction.m_strPolicyDigest;
        jsCapability["qc_activation_generation"] =
            qcProduction.m_record.m_strAuthorizationGeneration;
        if (bQcSyncPolicy) {
            // 同步 scope 必须发布三路 camera_keys；不得同时保留单相机字段，避免客户端
            // 误以为只需检查一路相机。
            jsCapability["qc_camera_keys"] =
                Json(qcProduction.m_record.m_vCameraKeys);
        } else {
            jsCapability["qc_camera_key"] = qcProduction.m_record.m_strCamera;
        }
        jsCapability["qc_max_window_us"] =
            qcProduction.m_record.m_window.m_u64WindowUs;
        jsCapability["qc_max_items"] = static_cast<std::uint64_t>(
            aiProjectActivationQcMaxSegments(qcProduction.m_record));
        if (bQcSyncPolicy) {
            jsCapability["qc_scope"] =
                kAiProjectActivationQcScopeEpisodeSync;
        } else if (bQcEpisodePolicy) {
            jsCapability["qc_scope"] = kAiProjectActivationQcScopeEpisode;
        }
    }
    return jsCapability;
}

EngineResult DistributedEngine::aiCapability(const std::string &strProjectId) {
    return {200, aiCapabilityRecord(strProjectId)};
}

}  // namespace sp::engine
