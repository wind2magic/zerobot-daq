/**
 * @file ai_project_activation.cpp
 * @brief 单项目 AI 外发启用的严格编解码、CAS 计划、有界读取与精确纯门禁。
 *
 * 不生成/持久化令牌、不访问网络/模型、不读 Blob、不提交命令、不注册路由；所有时间来自
 * 调用方传入的可信服务端时钟。只部署本模块不会让任何项目具备生产外发能力。
 */

#include "engine/ai_project_activation.h"

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <initializer_list>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "common/jsonutil.h"
#include "engine/ai_config.h"
#include "engine/ai_task_store.h"
#include "engine/keycodec.h"
#include "engine/metastate.h"

namespace sp {
namespace engine {
namespace ai {
namespace {

constexpr char kOpenAiConfigRecordSchema[] = "sp_ai_openai_config_v1";
constexpr std::size_t kOpenAiConfigRecordMaxBytes = 4096;
constexpr std::size_t kOpenAiBaseUrlMaxBytesLocal = 256;
constexpr std::size_t kOpenAiModelMaxBytesLocal = 200;

bool isLowerHex(std::string_view vText, std::size_t nLength) {
    if (vText.size() != nLength) return false;
    for (char chValue : vText) {
        const bool bDigit = chValue >= '0' && chValue <= '9';
        const bool bLower = chValue >= 'a' && chValue <= 'f';
        if (!bDigit && !bLower) return false;
    }
    return true;
}

bool isBoundedPrintable(const std::string &strValue, std::size_t nMaxBytes) {
    if (strValue.empty() || strValue.size() > nMaxBytes) return false;
    for (unsigned char byValue : strValue) {
        if (byValue < 0x21 || byValue > 0x7E) return false;
    }
    return true;
}

bool isField(const std::string &strValue) {
    if (strValue.empty() || strValue.size() > kAiProjectActivationFieldMaxBytes) return false;
    for (unsigned char byValue : strValue) {
        if (byValue < 0x21 || byValue > 0x7E || byValue == '/') return false;
    }
    return true;
}

/**
 * @brief 三路同步 camera_keys 的授权语法：与冻结描述符的 descriptorCameraKey 逐字一致。
 *
 * - 非空、≤64 字节、可打印 ASCII（0x21..0x7E）。
 * - 禁止 `/`、`\\`、`:`、`?`、`#`，且整体不得出现 `..` 路径片段。
 * - 只用于 sync 分支；历史单相机仍是既有的 isField（≤200、仅禁 `/`），字节语义不变。
 */
bool isDescriptorCameraKey(const std::string &strValue) {
    if (strValue.empty() || strValue.size() > 64) return false;
    for (unsigned char byValue : strValue) {
        if (byValue < 0x21 || byValue > 0x7E) return false;
        if (byValue == '/' || byValue == '\\' || byValue == ':' || byValue == '?' ||
            byValue == '#') {
            return false;
        }
    }
    return strValue.find("..") == std::string::npos;
}

bool isRegistrationId(const std::string &strValue) {
    return isLowerHex(strValue, kAiProjectActivationRegistrationIdHex);
}

bool isCanonicalGeneration(const std::string &strValue) {
    if (strValue.empty() || strValue.size() > kAiProjectActivationGenerationMaxDigits) {
        return false;
    }
    if (strValue.front() == '0') return false;
    for (char chValue : strValue) {
        if (chValue < '0' || chValue > '9') return false;
    }
    std::uint64_t u64Value = 0;
    const auto result =
        std::from_chars(strValue.data(), strValue.data() + strValue.size(), u64Value);
    return result.ec == std::errc() &&
           result.ptr == strValue.data() + strValue.size() && u64Value > 0;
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

bool readBool(const Json &jsObject, const char *szKey, bool &bOut) {
    const auto iter = jsObject.find(szKey);
    if (iter == jsObject.end() || !iter->is_boolean()) return false;
    bOut = iter->get<bool>();
    return true;
}

/** @brief 可选窗口声明：缺失/null 视为未声明；否则必须是 (0, 10,000,000] 的整数。 */
bool readOptionalWindow(const Json &jsObject, const char *szKey,
                        std::optional<std::uint64_t> &optOut) {
    optOut.reset();
    const auto iter = jsObject.find(szKey);
    if (iter == jsObject.end() || iter->is_null()) return true;
    std::uint64_t u64Value = 0;
    if (!readUint64(jsObject, szKey, u64Value) || u64Value == 0 ||
        u64Value > kOpenAiWindowTokensMax) {
        return false;
    }
    optOut = u64Value;
    return true;
}

bool hasExactKeys(const Json &jsObject, const std::vector<std::string> &vAllowed) {
    if (!jsObject.is_object() || jsObject.size() != vAllowed.size()) return false;
    for (const auto &item : jsObject.items()) {
        if (std::find(vAllowed.begin(), vAllowed.end(), item.key()) == vAllowed.end()) {
            return false;
        }
    }
    return true;
}

bool readExactObject(const Json &jsParent, const char *szKey,
                     const std::vector<std::string> &vAllowed, Json &jsOut) {
    const auto iter = jsParent.find(szKey);
    if (iter == jsParent.end() || !hasExactKeys(*iter, vAllowed)) return false;
    jsOut = *iter;
    return true;
}

void setMessage(std::string &strMessage, const char *szMessage) {
    strMessage = szMessage;
}

const char *activationProfileKind(AiProjectActivationPurpose ePurpose) {
    return ePurpose == AiProjectActivationPurpose::kQc
               ? kAiProjectActivationProfileKindQc
               : kAiProjectActivationProfileKindAnnotation;
}

bool validateConfigBinding(const AiProjectActivationConfigBinding &config,
                           std::string &strMessage,
                           AiProjectActivationPurpose ePurpose) {
    if (config.m_u64Revision == 0) {
        setMessage(strMessage, "配置 revision 必须为正");
        return false;
    }
    if (!isAiProjectActivationSha256(config.m_strSha256)) {
        setMessage(strMessage, "配置 SHA 必须是 64 位小写十六进制");
        return false;
    }
    if (config.m_strBaseUrl != kOpenAiNamedBaseUrl) {
        setMessage(strMessage, "首批只允许 R4 具名端点");
        return false;
    }
    if (config.m_strProtocol != kOpenAiChatCompletionsProtocol) {
        setMessage(strMessage, "首批只允许 chat_completions");
        return false;
    }
    if (config.m_strOutputMode != kOpenAiOutputModePromptJson) {
        setMessage(strMessage, "首批只允许 prompt_json");
        return false;
    }
    if (config.m_strChatTokenField != kOpenAiChatTokenFieldMaxTokens) {
        setMessage(strMessage, "首批只允许 max_tokens");
        return false;
    }
    if (!isBoundedPrintable(config.m_strModel, kOpenAiModelMaxBytesLocal) ||
        !isBoundedPrintable(config.m_strExpectedResponseModel,
                            kOpenAiModelMaxBytesLocal)) {
        setMessage(strMessage, "模型名必须非空、有界且可打印");
        return false;
    }
    // QC 首批冻结与已验收标注完全相同的模型；不允许管理员用其它模型开启 QC。
    if (ePurpose == AiProjectActivationPurpose::kQc &&
        (config.m_strModel != kAiProjectActivationQcModel ||
         config.m_strExpectedResponseModel != kAiProjectActivationQcModel)) {
        setMessage(strMessage, "QC 首批只允许 deepseek-v4.1-flash");
        return false;
    }
    // 绑定只携带旧版六字段；新增 reasoning/context/output 元数据由配置摘要（sha256）
    // 覆盖。写时无法从绑定重建完整摘要（UI 不重复发送新增字段），因此这里只校验摘要
    // 形状；evaluation 会用当前权威配置快照重新计算摘要并逐字比较，缺失绑定字段不会
    // 被误判为漂移。
    return true;
}

bool configBindingMatches(const AiProjectActivationConfigBinding &binding,
                          const AiProjectConfigSnapshot &config) {
    return binding.m_u64Revision == config.m_u64Revision &&
           binding.m_strSha256 == config.m_strSha256 &&
           binding.m_strBaseUrl == config.m_strBaseUrl &&
           binding.m_strProtocol == config.m_strProtocol &&
           binding.m_strModel == config.m_strModel &&
           binding.m_strExpectedResponseModel == config.m_strExpectedResponseModel &&
           binding.m_strOutputMode == config.m_strOutputMode &&
           binding.m_strChatTokenField == config.m_strChatTokenField;
}

bool evidenceMatchesBinding(const AiProjectActivationRecord &record) {
    return record.m_evidence.m_strBaseUrl == record.m_config.m_strBaseUrl &&
           record.m_evidence.m_strModel == record.m_config.m_strModel &&
           record.m_evidence.m_strConfigSha256 == record.m_config.m_strSha256 &&
           record.m_evidence.m_strCredentialGeneration ==
               record.m_worker.m_strCredentialGeneration;
}

bool evidenceMatchesCurrent(const AiProjectActivationRecord &record,
                            const AiProjectConfigSnapshot &config) {
    return record.m_evidence.m_strSource ==
               kAiProjectActivationEvidenceSourceLocalAdmin &&
           record.m_evidence.m_strKind ==
               kAiProjectActivationEvidenceKindOperatorDeclaration &&
           record.m_evidence.m_strBaseUrl == config.m_strBaseUrl &&
           record.m_evidence.m_strModel == config.m_strModel &&
           record.m_evidence.m_strConfigSha256 == config.m_strSha256 &&
           record.m_evidence.m_strCredentialGeneration ==
               record.m_worker.m_strCredentialGeneration;
}

/** @brief 同代际刷新只允许时间/by 变化；证据身份、artifact 与绑定必须逐字不变。 */
bool evidenceBindingsEqual(const AiProjectActivationEvidence &current,
                           const AiProjectActivationEvidence &next) {
    return current.m_strSource == next.m_strSource &&
           current.m_strKind == next.m_strKind &&
           current.m_strArtifactSha256 == next.m_strArtifactSha256 &&
           current.m_strBaseUrl == next.m_strBaseUrl &&
           current.m_strModel == next.m_strModel &&
           current.m_strConfigSha256 == next.m_strConfigSha256 &&
           current.m_strCredentialGeneration == next.m_strCredentialGeneration;
}

/** @brief 规范十进制代际比较；两者已由校验保证无前导零、非空、≤20 位。 */
int compareCanonicalGenerations(const std::string &strA, const std::string &strB) {
    if (strA.size() != strB.size()) return strA.size() < strB.size() ? -1 : 1;
    if (strA == strB) return 0;
    return strA < strB ? -1 : 1;
}

struct BoundedRead {
    bool m_bOk = false;
    bool m_bAbsent = false;
    bool m_bOversize = false;
    std::string m_strValue;
};

/** @brief 精确单键有界读取；严格字节模式下超限不复制值。 */
BoundedRead readBoundedExact(MetaState &meta, const std::string &strKey,
                             std::size_t nMaxValueBytes) {
    BoundedRead out;
    const std::uint64_t u64Budget = static_cast<std::uint64_t>(strKey.size()) +
                                    static_cast<std::uint64_t>(nMaxValueBytes);
    const MetaState::BoundedScanResult page = meta.scanPrefixBounded(
        MetaState::cfMeta(), strKey, strKey, 1, u64Budget, false, true);
    if (!page.m_bOk) {
        out.m_bOversize = page.m_bOversizedFirst;
        return out;
    }
    if (page.m_vEntries.empty()) {
        out.m_bOk = true;
        out.m_bAbsent = true;
        return out;
    }
    if (page.m_vEntries.front().m_strKey != strKey) return out;
    out.m_bOk = true;
    out.m_strValue = page.m_vEntries.front().m_strValue;
    return out;
}

AiProjectActivationWritePlan planError(const char *szCode, const char *szMessage) {
    AiProjectActivationWritePlan plan;
    plan.m_strCode = szCode;
    plan.m_strMessage = szMessage;
    return plan;
}

AiProjectActivationReadResult readError(AiProjectActivationReadStatus eStatus,
                                        const char *szCode, const char *szMessage) {
    AiProjectActivationReadResult result;
    result.m_eStatus = eStatus;
    result.m_strCode = szCode;
    result.m_strMessage = szMessage;
    return result;
}

}  // namespace

bool isAiProjectActivationProjectId(const std::string &strProjectId) {
    return isField(strProjectId);
}

bool isCanonicalAiProjectActivationGeneration(const std::string &strValue) {
    return isCanonicalGeneration(strValue);
}

bool isAiProjectActivationSha256(std::string_view vText) {
    return isLowerHex(vText, kAiProjectActivationSha256Hex);
}

std::string aiProjectActivationKey(const std::string &strProjectId,
                                   AiProjectActivationPurpose ePurpose) {
    if (!isAiProjectActivationProjectId(strProjectId)) return std::string();
    const char *szPrefix = ePurpose == AiProjectActivationPurpose::kQc
                               ? kAiProjectActivationQcPrefix
                               : kAiProjectActivationPrefix;
    return std::string(szPrefix) + encodeSegment(strProjectId);
}

const char *aiProjectActivationProfileKind(AiProjectActivationPurpose ePurpose) {
    return activationProfileKind(ePurpose);
}

bool aiProjectActivationQcIsEpisodePolicy(const AiProjectActivationRecord &record) {
    return record.m_strProfileKind == kAiProjectActivationProfileKindQc &&
           record.m_window.m_u64WindowUs > kAiProjectActivationMaxWindowUs;
}

bool aiProjectActivationQcIsSyncPolicy(const AiProjectActivationRecord &record) {
    return record.m_strProfileKind == kAiProjectActivationProfileKindQc &&
           !record.m_vCameraKeys.empty();
}

std::size_t aiProjectActivationQcMaxSegments(
    const AiProjectActivationRecord &record) {
    if (record.m_strProfileKind != kAiProjectActivationProfileKindQc) return 0;
    return (aiProjectActivationQcIsSyncPolicy(record) ||
            aiProjectActivationQcIsEpisodePolicy(record))
               ? kAiTaskStoreMaxQcSegments
               : kAiProjectActivationQcMaxSegments;
}

bool aiProjectActivationAnnotationWindowValid(
    const AiProjectActivationRecord &record, std::uint64_t u64StartUs,
    std::uint64_t u64EndUs, std::uint64_t u64EpisodeDurationUs) {
    if (record.m_strProfileKind != kAiProjectActivationProfileKindAnnotation) {
        return false;
    }
    if (record.m_window.m_u64WindowUs == 0 ||
        record.m_window.m_u64WindowUs > kAiProjectActivationAnnotationMaxWindowUs) {
        return false;
    }
    if (u64StartUs >= u64EndUs || u64EndUs > u64EpisodeDurationUs) return false;
    return u64EndUs - u64StartUs <= record.m_window.m_u64WindowUs;
}

std::string aiProjectConfigDigest(const AiProjectConfigSnapshot &config) {
    Json js = {
        {"base_url", config.m_strBaseUrl},
        {"chat_token_field", config.m_strChatTokenField},
        {"expected_response_model", config.m_strExpectedResponseModel},
        {"model", config.m_strModel},
        {"output_mode", config.m_strOutputMode},
        {"protocol", config.m_strProtocol},
    };
    // 只有显式声明（reasoning 非 default 或窗口非空）才纳入摘要：历史记录继续得到与
    // cv27/cv28 完全相同的摘要，不因升级 read-only parser 而漂移。
    if (!config.m_strReasoningEffort.empty() &&
        config.m_strReasoningEffort != kOpenAiReasoningEffortDefault) {
        js["reasoning_effort"] = config.m_strReasoningEffort;
    }
    if (config.m_optContextWindowTokens.has_value()) {
        js["context_window_tokens"] = *config.m_optContextWindowTokens;
    }
    if (config.m_optMaxOutputWindowTokens.has_value()) {
        js["max_output_window_tokens"] = *config.m_optMaxOutputWindowTokens;
    }
    return jsonDigest(js);
}

bool parseAiProjectConfigRecord(const std::string &strValue,
                                AiProjectConfigSnapshot &config, std::string &strMessage) {
    config = AiProjectConfigSnapshot{};
    if (strValue.empty() || strValue.size() > kOpenAiConfigRecordMaxBytes) {
        setMessage(strMessage, "配置记录为空或超过字节上限");
        return false;
    }
    Json js;
    try {
        js = parseJsonStrict(strValue, "ai_project_openai_config");
    } catch (const std::exception &) {
        setMessage(strMessage, "配置记录不是合法 JSON");
        return false;
    }
    const std::vector<std::string> vAllowed = {
        "schema", "revision", "base_url", "protocol", "model",
        "expected_response_model", "updated_at_ms", "updated_by", "endpoint_class",
        "output_mode", "chat_token_field", "reasoning_effort",
        "context_window_tokens", "max_output_window_tokens"};
    if (!js.is_object() || js.size() < 8 || js.size() > vAllowed.size()) {
        setMessage(strMessage, "配置字段数量或形状不符");
        return false;
    }
    for (const auto &item : js.items()) {
        if (std::find(vAllowed.begin(), vAllowed.end(), item.key()) == vAllowed.end()) {
            setMessage(strMessage, "配置字段不在白名单内");
            return false;
        }
    }
    std::string strSchema;
    std::int64_t i64UpdatedAtMs = 0;
    std::string strUpdatedBy;
    if (!readString(js, "schema", strSchema) || strSchema != kOpenAiConfigRecordSchema ||
        !readUint64(js, "revision", config.m_u64Revision) ||
        !readString(js, "base_url", config.m_strBaseUrl) ||
        !readString(js, "protocol", config.m_strProtocol) ||
        !readString(js, "model", config.m_strModel) ||
        !readString(js, "expected_response_model", config.m_strExpectedResponseModel) ||
        !readInt64(js, "updated_at_ms", i64UpdatedAtMs) ||
        !readString(js, "updated_by", strUpdatedBy)) {
        setMessage(strMessage, "配置字段缺失或类型不符");
        return false;
    }
    if (config.m_u64Revision == 0 ||
        !isBoundedPrintable(config.m_strBaseUrl, kOpenAiBaseUrlMaxBytesLocal) ||
        !isSupportedOpenAiProtocol(config.m_strProtocol) ||
        !isBoundedPrintable(config.m_strModel, kOpenAiModelMaxBytesLocal) ||
        !isBoundedPrintable(config.m_strExpectedResponseModel,
                            kOpenAiModelMaxBytesLocal)) {
        setMessage(strMessage, "配置端点/协议/模型不合法");
        return false;
    }
    if (js.contains("endpoint_class")) {
        std::string strClass;
        if (!readString(js, "endpoint_class", strClass) ||
            (strClass != kOpenAiEndpointClassOfficial &&
             strClass != kOpenAiEndpointClassNamedSynthetic)) {
            setMessage(strMessage, "endpoint_class 不合法");
            return false;
        }
    }
    if (js.contains("output_mode")) {
        if (!readString(js, "output_mode", config.m_strOutputMode) ||
            !isSupportedOpenAiOutputMode(config.m_strOutputMode)) {
            setMessage(strMessage, "output_mode 不合法");
            return false;
        }
    } else if (config.m_strProtocol != kOpenAiProtocol) {
        setMessage(strMessage, "Chat 配置必须显式给出 output_mode");
        return false;
    } else {
        config.m_strOutputMode = kOpenAiOutputModeJsonSchema;
    }
    if (js.contains("chat_token_field")) {
        if (!readString(js, "chat_token_field", config.m_strChatTokenField) ||
            (!config.m_strChatTokenField.empty() &&
             config.m_strChatTokenField != kOpenAiChatTokenFieldMaxTokens &&
             config.m_strChatTokenField != kOpenAiChatTokenFieldMaxCompletionTokens)) {
            setMessage(strMessage, "chat_token_field 不合法");
            return false;
        }
    }
    if (config.m_strProtocol == kOpenAiProtocol) {
        if (!config.m_strChatTokenField.empty()) {
            setMessage(strMessage, "Responses 配置不得携带 Chat token 字段");
            return false;
        }
    } else if (config.m_strChatTokenField.empty()) {
        setMessage(strMessage, "Chat 配置必须显式给出 chat_token_field");
        return false;
    }
    if (js.contains("reasoning_effort")) {
        if (!readString(js, "reasoning_effort", config.m_strReasoningEffort) ||
            !isSupportedOpenAiReasoningEffort(config.m_strReasoningEffort)) {
            setMessage(strMessage, "reasoning_effort 不合法");
            return false;
        }
    }
    if (!readOptionalWindow(js, "context_window_tokens",
                            config.m_optContextWindowTokens) ||
        !readOptionalWindow(js, "max_output_window_tokens",
                            config.m_optMaxOutputWindowTokens)) {
        setMessage(strMessage, "context/output window 必须是正整数且不超过上限");
        return false;
    }
    if (config.m_optContextWindowTokens.has_value() &&
        config.m_optMaxOutputWindowTokens.has_value() &&
        *config.m_optMaxOutputWindowTokens > *config.m_optContextWindowTokens) {
        setMessage(strMessage, "max_output_window_tokens 不得大于 context_window_tokens");
        return false;
    }
    config.m_strSha256 = aiProjectConfigDigest(config);
    return true;
}

bool aiProjectConfigFirstReleaseCompatible(const AiProjectConfigSnapshot &config,
                                           std::string &strMessage) {
    if (config.m_strBaseUrl != kOpenAiNamedBaseUrl) {
        setMessage(strMessage, "首批只允许 R4 具名端点");
        return false;
    }
    if (config.m_strProtocol != kOpenAiChatCompletionsProtocol) {
        setMessage(strMessage, "首批只允许 Chat Completions");
        return false;
    }
    if (config.m_strOutputMode != kOpenAiOutputModePromptJson) {
        setMessage(strMessage, "首批只允许 prompt_json 输出");
        return false;
    }
    if (config.m_strChatTokenField != kOpenAiChatTokenFieldMaxTokens) {
        setMessage(strMessage, "首批只允许 max_tokens 预算字段");
        return false;
    }
    if (!isBoundedPrintable(config.m_strModel, kOpenAiModelMaxBytesLocal) ||
        !isBoundedPrintable(config.m_strExpectedResponseModel,
                            kOpenAiModelMaxBytesLocal)) {
        setMessage(strMessage, "模型名必须非空、有界且可打印");
        return false;
    }
    if (!isAiProjectActivationSha256(config.m_strSha256) ||
        config.m_strSha256 != aiProjectConfigDigest(config)) {
        setMessage(strMessage, "配置摘要不是规范配置摘要");
        return false;
    }
    return true;
}

bool validateAiProjectActivationRecord(const AiProjectActivationRecord &record,
                                       const std::string &strExpectedProjectId,
                                       std::string &strMessage,
                                       AiProjectActivationPurpose ePurpose,
                                       bool bAllowQcEpisode,
                                       bool bAllowQcSyncEpisode) {
    if (!isAiProjectActivationProjectId(record.m_strProjectId)) {
        setMessage(strMessage, "项目 ID 为空、超长或含非法字符");
        return false;
    }
    if (record.m_strProjectId != strExpectedProjectId) {
        setMessage(strMessage, "记录项目与期望项目不一致");
        return false;
    }
    if (record.m_u64Revision == 0) {
        setMessage(strMessage, "revision 必须为正");
        return false;
    }
    if (!isCanonicalGeneration(record.m_strAuthorizationGeneration)) {
        setMessage(strMessage, "authorization generation 必须是正的规范十进制");
        return false;
    }
    if (!isField(record.m_strProfileId) ||
        record.m_strProfileKind != activationProfileKind(ePurpose)) {
        setMessage(strMessage, ePurpose == AiProjectActivationPurpose::kQc
                                   ? "只允许非空 QC 专用 Profile"
                                   : "只允许非空标注专用 Profile");
        return false;
    }
    if (!validateConfigBinding(record.m_config, strMessage, ePurpose)) return false;
    if (!isRegistrationId(record.m_worker.m_strRegistrationId) ||
        record.m_worker.m_u64RegistrationRevision == 0) {
        setMessage(strMessage, "Worker 登记 ID/revision 不合法");
        return false;
    }
    if (record.m_worker.m_strCredentialGeneration !=
        std::to_string(record.m_worker.m_u64RegistrationRevision)) {
        setMessage(strMessage, "凭据 generation 必须等于登记 revision 规范十进制");
        return false;
    }
    if (!record.m_vCameraKeys.empty()) {
        if (ePurpose != AiProjectActivationPurpose::kQc || !bAllowQcSyncEpisode) {
            setMessage(strMessage, "三路同步相机只允许在显式 QC episode_sync 策略中");
            return false;
        }
        if (!record.m_strCamera.empty()) {
            setMessage(strMessage, "三路同步记录不得同时声明单个相机");
            return false;
        }
        if (record.m_vCameraKeys.size() !=
            kAiProjectActivationQcSyncCameraCount) {
            setMessage(strMessage, "三路同步必须恰好声明 3 个相机");
            return false;
        }
        for (std::size_t nIndex = 0; nIndex < record.m_vCameraKeys.size();
             ++nIndex) {
            if (!isDescriptorCameraKey(record.m_vCameraKeys[nIndex])) {
                setMessage(strMessage,
                           "同步相机名称必须符合描述符 camera key 语法"
                           "（非空、≤64 字节、无 /\\\\:?# 与 ..）");
                return false;
            }
            for (std::size_t nPrev = 0; nPrev < nIndex; ++nPrev) {
                if (record.m_vCameraKeys[nPrev] == record.m_vCameraKeys[nIndex]) {
                    setMessage(strMessage, "同步相机名称不得重复");
                    return false;
                }
            }
        }
    } else if (!isField(record.m_strCamera)) {
        setMessage(strMessage, "必须选择单个合法相机");
        return false;
    }
    // 标注白名单可为空（未提升 clip 标签以 note 表达）；QC 规则不变，均受上限约束。
    if (record.m_vLabels.size() > kAiProjectActivationMaxLabels) {
        setMessage(strMessage, "标签白名单不超过上限");
        return false;
    }
    for (std::size_t nIndex = 0; nIndex < record.m_vLabels.size(); ++nIndex) {
        const AiProjectActivationLabel &label = record.m_vLabels[nIndex];
        if (!isField(label.m_strLabelId)) {
            setMessage(strMessage, "标签 ID 为空、超长或含非法字符");
            return false;
        }
        if (label.m_strKind != kAiProjectActivationLabelKindPoint &&
            label.m_strKind != kAiProjectActivationLabelKindInterval) {
            setMessage(strMessage, "标签 kind 只允许 point/interval");
            return false;
        }
        for (std::size_t nPrev = 0; nPrev < nIndex; ++nPrev) {
            if (record.m_vLabels[nPrev].m_strLabelId == label.m_strLabelId) {
                setMessage(strMessage, "标签 ID 不得重复");
                return false;
            }
        }
    }
    const bool bQcPurpose = ePurpose == AiProjectActivationPurpose::kQc;
    const bool bSyncPolicy = !record.m_vCameraKeys.empty();
    const bool bQcWideWindowAllowed =
        bQcPurpose && (bAllowQcEpisode || (bSyncPolicy && bAllowQcSyncEpisode));
    const std::uint64_t u64QcMaxWindowUs =
        bQcWideWindowAllowed ? kAiProjectActivationQcEpisodeMaxWindowUs
                             : kAiProjectActivationMaxWindowUs;
    const std::uint64_t u64MaxWindowUs =
        bQcPurpose ? u64QcMaxWindowUs : kAiProjectActivationAnnotationMaxWindowUs;
    if (record.m_window.m_u64WindowUs == 0 ||
        record.m_window.m_u64WindowUs > u64MaxWindowUs) {
        setMessage(strMessage,
                   bQcPurpose
                       ? (bSyncPolicy
                              ? "QC 三路同步整段窗口必须为正且不超过 20 秒"
                              : (bAllowQcEpisode
                                     ? "QC 整段策略窗口必须为正且不超过 20 秒"
                                     : "QC 窗口必须为正且不超过 5 秒"))
                       : "标注窗口必须为正且不超过 60 秒");
        return false;
    }
    if (record.m_window.m_strInputMode != kAiProjectActivationInputModeImage) {
        setMessage(strMessage, "首批只允许图像输入");
        return false;
    }
    if (record.m_window.m_u64MaxCallsPerAttempt !=
        kAiProjectActivationMaxCallsPerAttempt) {
        setMessage(strMessage, "首批每次尝试最多一次外发调用");
        return false;
    }
    const std::uint64_t u64MaxOutputTokens =
        ePurpose == AiProjectActivationPurpose::kQc
            ? kAiProjectActivationQcMaxOutputTokens
            : kAiProjectActivationMaxOutputTokens;
    if (record.m_window.m_u64MaxOutputTokens == 0 ||
        record.m_window.m_u64MaxOutputTokens > u64MaxOutputTokens) {
        setMessage(strMessage, ePurpose == AiProjectActivationPurpose::kQc
                                   ? "QC 输出 token 预算必须为正且不超过 4096"
                                   : "首批输出 token 预算必须为正且不超过上限");
        return false;
    }
    if (record.m_evidence.m_strSource !=
            kAiProjectActivationEvidenceSourceLocalAdmin ||
        record.m_evidence.m_strKind !=
            kAiProjectActivationEvidenceKindOperatorDeclaration ||
        !isField(record.m_evidence.m_strAttestedBy)) {
        setMessage(strMessage, "证据必须是本地管理员显式 operator declaration");
        return false;
    }
    if (!isAiProjectActivationSha256(record.m_evidence.m_strArtifactSha256)) {
        setMessage(strMessage, "证据 artifact SHA 必须是 64 位小写十六进制");
        return false;
    }
    if (record.m_evidence.m_i64AttestedAtMs <= 0 ||
        record.m_evidence.m_i64ExpiresAtMs <= record.m_evidence.m_i64AttestedAtMs) {
        setMessage(strMessage, "证据起止时间非法");
        return false;
    }
    if (record.m_evidence.m_i64ExpiresAtMs - record.m_evidence.m_i64AttestedAtMs >
        kAiProjectActivationMaxEvidenceLifetimeMs) {
        setMessage(strMessage, "证据有效期超过上限");
        return false;
    }
    if (record.m_evidence.m_strBaseUrl != kOpenAiNamedBaseUrl ||
        !isBoundedPrintable(record.m_evidence.m_strModel, kOpenAiModelMaxBytesLocal) ||
        !isAiProjectActivationSha256(record.m_evidence.m_strConfigSha256) ||
        !isCanonicalGeneration(record.m_evidence.m_strCredentialGeneration)) {
        setMessage(strMessage, "证据端点/模型/配置摘要/凭据 generation 不合法");
        return false;
    }
    return true;
}

bool parseAiProjectActivationRecord(const std::string &strValue,
                                    const std::string &strExpectedProjectId,
                                    AiProjectActivationRecord &record,
                                    std::string &strMessage,
                                    AiProjectActivationPurpose ePurpose,
                                    bool bAllowQcEpisode,
                                    bool bAllowQcSyncEpisode) {
    record = AiProjectActivationRecord{};
    if (strValue.empty() || strValue.size() > kAiProjectActivationMaxRecordBytes) {
        setMessage(strMessage, "记录为空或超过字节上限");
        return false;
    }
    Json js;
    try {
        js = parseJsonStrict(strValue, "ai_project_activation");
    } catch (const std::exception &) {
        setMessage(strMessage, "记录不是合法 JSON");
        return false;
    }
    const bool bHasCameraKeys = js.contains("camera_keys");
    if (bHasCameraKeys && !bAllowQcSyncEpisode) {
        setMessage(strMessage, "camera_keys 需要显式 episode_sync 解析门");
        return false;
    }
    std::vector<std::string> vAllowedKeys = {
        "schema", "project_id", "revision", "authorization_generation", "enabled",
        "profile", "config", "worker", "labels", "window", "evidence"};
    vAllowedKeys.push_back(bHasCameraKeys ? "camera_keys" : "camera");
    if (!hasExactKeys(js, vAllowedKeys)) {
        setMessage(strMessage, "记录字段不在白名单内");
        return false;
    }
    std::string strSchema;
    if (!readString(js, "schema", strSchema) || strSchema != kAiProjectActivationSchema) {
        setMessage(strMessage, "schema 不符");
        return false;
    }
    if (!readString(js, "project_id", record.m_strProjectId) ||
        !readUint64(js, "revision", record.m_u64Revision) ||
        !readString(js, "authorization_generation",
                    record.m_strAuthorizationGeneration) ||
        !readBool(js, "enabled", record.m_bEnabled)) {
        setMessage(strMessage, "记录字段缺失或类型不符");
        return false;
    }
    if (bHasCameraKeys) {
        const Json &jsCameraKeys = js.at("camera_keys");
        if (!jsCameraKeys.is_array()) {
            setMessage(strMessage, "camera_keys 必须是数组");
            return false;
        }
        for (const auto &jsKey : jsCameraKeys) {
            if (!jsKey.is_string()) {
                setMessage(strMessage, "camera_keys 条目必须是字符串");
                return false;
            }
            record.m_vCameraKeys.push_back(jsKey.get<std::string>());
        }
    } else if (!readString(js, "camera", record.m_strCamera)) {
        setMessage(strMessage, "记录字段缺失或类型不符");
        return false;
    }

    Json jsProfile;
    if (!readExactObject(js, "profile", {"id", "kind"}, jsProfile) ||
        !readString(jsProfile, "id", record.m_strProfileId) ||
        !readString(jsProfile, "kind", record.m_strProfileKind)) {
        setMessage(strMessage, "profile 形状不符");
        return false;
    }
    Json jsConfig;
    if (!readExactObject(js, "config",
                         {"revision", "sha256", "base_url", "protocol", "model",
                          "expected_response_model", "output_mode", "chat_token_field"},
                         jsConfig) ||
        !readUint64(jsConfig, "revision", record.m_config.m_u64Revision) ||
        !readString(jsConfig, "sha256", record.m_config.m_strSha256) ||
        !readString(jsConfig, "base_url", record.m_config.m_strBaseUrl) ||
        !readString(jsConfig, "protocol", record.m_config.m_strProtocol) ||
        !readString(jsConfig, "model", record.m_config.m_strModel) ||
        !readString(jsConfig, "expected_response_model",
                    record.m_config.m_strExpectedResponseModel) ||
        !readString(jsConfig, "output_mode", record.m_config.m_strOutputMode) ||
        !readString(jsConfig, "chat_token_field",
                    record.m_config.m_strChatTokenField)) {
        setMessage(strMessage, "config 形状不符");
        return false;
    }
    Json jsWorker;
    if (!readExactObject(js, "worker",
                         {"registration_id", "registration_revision",
                          "credential_generation"},
                         jsWorker) ||
        !readString(jsWorker, "registration_id",
                    record.m_worker.m_strRegistrationId) ||
        !readUint64(jsWorker, "registration_revision",
                    record.m_worker.m_u64RegistrationRevision) ||
        !readString(jsWorker, "credential_generation",
                    record.m_worker.m_strCredentialGeneration)) {
        setMessage(strMessage, "worker 形状不符");
        return false;
    }

    const auto iterLabels = js.find("labels");
    if (iterLabels == js.end() || !iterLabels->is_array()) {
        setMessage(strMessage, "labels 必须是数组");
        return false;
    }
    for (const auto &jsLabel : *iterLabels) {
        if (!hasExactKeys(jsLabel, {"label_id", "kind"})) {
            setMessage(strMessage, "标签字段不在白名单内");
            return false;
        }
        AiProjectActivationLabel label;
        if (!readString(jsLabel, "label_id", label.m_strLabelId) ||
            !readString(jsLabel, "kind", label.m_strKind)) {
            setMessage(strMessage, "标签字段缺失或类型不符");
            return false;
        }
        record.m_vLabels.push_back(std::move(label));
    }

    Json jsWindow;
    if (!readExactObject(js, "window",
                         {"window_us", "input_mode", "max_calls_per_attempt",
                          "max_output_tokens"},
                         jsWindow) ||
        !readUint64(jsWindow, "window_us", record.m_window.m_u64WindowUs) ||
        !readString(jsWindow, "input_mode", record.m_window.m_strInputMode) ||
        !readUint64(jsWindow, "max_calls_per_attempt",
                    record.m_window.m_u64MaxCallsPerAttempt) ||
        !readUint64(jsWindow, "max_output_tokens",
                    record.m_window.m_u64MaxOutputTokens)) {
        setMessage(strMessage, "window 形状不符");
        return false;
    }

    Json jsEvidence;
    if (!readExactObject(js, "evidence",
                         {"source", "kind", "artifact_sha256", "attested_by",
                          "attested_at_ms", "expires_at_ms", "base_url", "model",
                          "config_sha256", "credential_generation"},
                         jsEvidence) ||
        !readString(jsEvidence, "source", record.m_evidence.m_strSource) ||
        !readString(jsEvidence, "kind", record.m_evidence.m_strKind) ||
        !readString(jsEvidence, "artifact_sha256",
                    record.m_evidence.m_strArtifactSha256) ||
        !readString(jsEvidence, "attested_by", record.m_evidence.m_strAttestedBy) ||
        !readInt64(jsEvidence, "attested_at_ms", record.m_evidence.m_i64AttestedAtMs) ||
        !readInt64(jsEvidence, "expires_at_ms", record.m_evidence.m_i64ExpiresAtMs) ||
        !readString(jsEvidence, "base_url", record.m_evidence.m_strBaseUrl) ||
        !readString(jsEvidence, "model", record.m_evidence.m_strModel) ||
        !readString(jsEvidence, "config_sha256", record.m_evidence.m_strConfigSha256) ||
        !readString(jsEvidence, "credential_generation",
                    record.m_evidence.m_strCredentialGeneration)) {
        setMessage(strMessage, "evidence 形状不符");
        return false;
    }
    return validateAiProjectActivationRecord(record, strExpectedProjectId, strMessage,
                                             ePurpose, bAllowQcEpisode,
                                             bAllowQcSyncEpisode);
}

std::string encodeAiProjectActivationRecord(const AiProjectActivationRecord &record,
                                            AiProjectActivationPurpose ePurpose,
                                            bool bAllowQcEpisode,
                                            bool bAllowQcSyncEpisode) {
    std::string strMessage;
    if (!validateAiProjectActivationRecord(record, record.m_strProjectId, strMessage,
                                           ePurpose, bAllowQcEpisode,
                                           bAllowQcSyncEpisode)) {
        return std::string();
    }
    Json jsLabels = Json::array();
    for (const auto &label : record.m_vLabels) {
        jsLabels.push_back(Json{{"label_id", label.m_strLabelId},
                                {"kind", label.m_strKind}});
    }
    Json js = {
        {"schema", kAiProjectActivationSchema},
        {"project_id", record.m_strProjectId},
        {"revision", record.m_u64Revision},
        {"authorization_generation", record.m_strAuthorizationGeneration},
        {"enabled", record.m_bEnabled},
        {"profile", Json{{"id", record.m_strProfileId},
                         {"kind", record.m_strProfileKind}}},
        {"config", Json{{"revision", record.m_config.m_u64Revision},
                        {"sha256", record.m_config.m_strSha256},
                        {"base_url", record.m_config.m_strBaseUrl},
                        {"protocol", record.m_config.m_strProtocol},
                        {"model", record.m_config.m_strModel},
                        {"expected_response_model",
                         record.m_config.m_strExpectedResponseModel},
                        {"output_mode", record.m_config.m_strOutputMode},
                        {"chat_token_field", record.m_config.m_strChatTokenField}}},
        {"worker", Json{{"registration_id", record.m_worker.m_strRegistrationId},
                        {"registration_revision",
                         record.m_worker.m_u64RegistrationRevision},
                        {"credential_generation",
                         record.m_worker.m_strCredentialGeneration}}},
        {"labels", std::move(jsLabels)},
        {"window", Json{{"window_us", record.m_window.m_u64WindowUs},
                        {"input_mode", record.m_window.m_strInputMode},
                        {"max_calls_per_attempt",
                         record.m_window.m_u64MaxCallsPerAttempt},
                        {"max_output_tokens", record.m_window.m_u64MaxOutputTokens}}},
        {"evidence", Json{{"source", record.m_evidence.m_strSource},
                          {"kind", record.m_evidence.m_strKind},
                          {"artifact_sha256", record.m_evidence.m_strArtifactSha256},
                          {"attested_by", record.m_evidence.m_strAttestedBy},
                          {"attested_at_ms", record.m_evidence.m_i64AttestedAtMs},
                          {"expires_at_ms", record.m_evidence.m_i64ExpiresAtMs},
                          {"base_url", record.m_evidence.m_strBaseUrl},
                          {"model", record.m_evidence.m_strModel},
                          {"config_sha256", record.m_evidence.m_strConfigSha256},
                          {"credential_generation",
                           record.m_evidence.m_strCredentialGeneration}}},
    };
    if (record.m_vCameraKeys.empty()) {
        js["camera"] = record.m_strCamera;
    } else {
        Json jsCameraKeys = Json::array();
        for (const auto &strKey : record.m_vCameraKeys) {
            jsCameraKeys.push_back(strKey);
        }
        js["camera_keys"] = std::move(jsCameraKeys);
    }
    return canonicalJson(js);
}

std::string aiProjectActivationPolicyDigest(const AiProjectActivationRecord &record,
                                            AiProjectActivationPurpose ePurpose,
                                            bool bAllowQcEpisode,
                                            bool bAllowQcSyncEpisode) {
    std::string strMessage;
    if (!validateAiProjectActivationRecord(record, record.m_strProjectId, strMessage,
                                           ePurpose, bAllowQcEpisode,
                                           bAllowQcSyncEpisode)) {
        return std::string();
    }
    Json jsLabels = Json::array();
    for (const auto &label : record.m_vLabels) {
        jsLabels.push_back(Json{{"label_id", label.m_strLabelId},
                                {"kind", label.m_strKind}});
    }
    Json js = {
        {"project_id", record.m_strProjectId},
        {"profile", Json{{"id", record.m_strProfileId},
                         {"kind", record.m_strProfileKind}}},
        {"config", Json{{"revision", record.m_config.m_u64Revision},
                        {"sha256", record.m_config.m_strSha256},
                        {"base_url", record.m_config.m_strBaseUrl},
                        {"protocol", record.m_config.m_strProtocol},
                        {"model", record.m_config.m_strModel},
                        {"expected_response_model",
                         record.m_config.m_strExpectedResponseModel},
                        {"output_mode", record.m_config.m_strOutputMode},
                        {"chat_token_field", record.m_config.m_strChatTokenField}}},
        {"worker", Json{{"registration_id", record.m_worker.m_strRegistrationId},
                        {"registration_revision",
                         record.m_worker.m_u64RegistrationRevision},
                        {"credential_generation",
                         record.m_worker.m_strCredentialGeneration}}},
        {"labels", std::move(jsLabels)},
        {"window", Json{{"window_us", record.m_window.m_u64WindowUs},
                        {"input_mode", record.m_window.m_strInputMode},
                        {"max_calls_per_attempt",
                         record.m_window.m_u64MaxCallsPerAttempt},
                        {"max_output_tokens", record.m_window.m_u64MaxOutputTokens}}},
    };
    if (record.m_vCameraKeys.empty()) {
        js["camera"] = record.m_strCamera;
    } else {
        js["camera_keys"] = Json(record.m_vCameraKeys);
    }
    return jsonDigest(js);
}

AiProjectActivationReadResult readAiProjectActivation(MetaState &meta,
                                                      const std::string &strProjectId,
                                                      AiProjectActivationPurpose ePurpose,
                                                      bool bAllowQcEpisode, bool bAllowQcSyncEpisode) {
    AiProjectActivationReadResult result;
    if (!isAiProjectActivationProjectId(strProjectId)) {
        return readError(AiProjectActivationReadStatus::kInvalid,
                         kAiProjectActivationCodeInvalid, "项目 ID 不合法");
    }
    try {
        if (!meta.opened()) {
            return readError(AiProjectActivationReadStatus::kStorageError,
                             kAiProjectActivationCodeStorageError, "元数据未打开");
        }
        const BoundedRead read = readBoundedExact(
            meta, aiProjectActivationKey(strProjectId, ePurpose),
            kAiProjectActivationMaxRecordBytes);
        if (!read.m_bOk) {
            if (read.m_bOversize) {
                return readError(AiProjectActivationReadStatus::kInvalid,
                                 kAiProjectActivationCodeInvalid,
                                 "激活记录超过字节上限");
            }
            return readError(AiProjectActivationReadStatus::kStorageError,
                             kAiProjectActivationCodeStorageError, "激活记录读取失败");
        }
        if (read.m_bAbsent) {
            result.m_eStatus = AiProjectActivationReadStatus::kAbsent;
            result.m_strCode = kAiProjectActivationCodeAbsent;
            return result;
        }
        std::string strMessage;
        if (!parseAiProjectActivationRecord(read.m_strValue, strProjectId,
                                            result.m_record, strMessage, ePurpose,
                                            bAllowQcEpisode, bAllowQcSyncEpisode)) {
            return readError(AiProjectActivationReadStatus::kInvalid,
                             kAiProjectActivationCodeInvalid, strMessage.c_str());
        }
        result.m_eStatus = AiProjectActivationReadStatus::kOk;
        result.m_strCode = kAiProjectActivationCodeReadOk;
        return result;
    } catch (const std::exception &) {
        return readError(AiProjectActivationReadStatus::kStorageError,
                         kAiProjectActivationCodeStorageError, "激活记录读取异常");
    }
}

AiProjectActivationEvaluation evaluateProjectAiActivation(MetaState &meta,
                                                          const std::string &strProjectId,
                                                          std::int64_t i64NowMs,
                                                          AiProjectActivationPurpose ePurpose,
                                                          bool bAllowQcEpisode,
                                                          bool bAllowQcSyncEpisode) {
    AiProjectActivationEvaluation evaluation;
    if (i64NowMs <= 0) {
        evaluation.m_strCode = kAiProjectActivationCodeContextInvalid;
        evaluation.m_strMessage = "缺少可信服务端时间";
        return evaluation;
    }
    try {
        const AiProjectActivationReadResult read =
            readAiProjectActivation(meta, strProjectId, ePurpose, bAllowQcEpisode,
                                    bAllowQcSyncEpisode);
        if (read.m_eStatus == AiProjectActivationReadStatus::kAbsent) {
            evaluation.m_strCode = kAiProjectActivationCodeAbsent;
            return evaluation;
        }
        if (read.m_eStatus == AiProjectActivationReadStatus::kInvalid) {
            evaluation.m_strCode = kAiProjectActivationCodeInvalid;
            evaluation.m_strMessage = read.m_strMessage;
            return evaluation;
        }
        if (read.m_eStatus == AiProjectActivationReadStatus::kStorageError) {
            evaluation.m_strCode = kAiProjectActivationCodeStorageError;
            evaluation.m_strMessage = read.m_strMessage;
            return evaluation;
        }
        evaluation.m_record = read.m_record;
        evaluation.m_strPolicyDigest =
            aiProjectActivationPolicyDigest(evaluation.m_record, ePurpose,
                                            bAllowQcEpisode, bAllowQcSyncEpisode);
        if (!evaluation.m_record.m_bEnabled) {
            evaluation.m_strCode = kAiProjectActivationCodeDisabled;
            evaluation.m_strMessage = "项目 AI 外发已被撤销/停用";
            return evaluation;
        }

        const auto optConfigRaw =
            meta.getGeneric(MetaState::cfMeta(), kOpenAiConfigCurrentKey);
        if (!optConfigRaw.has_value()) {
            evaluation.m_strCode = kAiProjectActivationCodeConfigMissing;
            evaluation.m_strMessage = "当前 OpenAI 配置不存在";
            return evaluation;
        }
        if (optConfigRaw->size() > kOpenAiConfigRecordMaxBytes) {
            evaluation.m_strCode = kAiProjectActivationCodeConfigInvalid;
            evaluation.m_strMessage = "当前配置记录超过字节上限";
            return evaluation;
        }
        AiProjectConfigSnapshot config;
        std::string strMessage;
        if (!parseAiProjectConfigRecord(*optConfigRaw, config, strMessage)) {
            evaluation.m_strCode = kAiProjectActivationCodeConfigInvalid;
            evaluation.m_strMessage = strMessage;
            return evaluation;
        }
        if (!aiProjectConfigFirstReleaseCompatible(config, strMessage)) {
            evaluation.m_strCode = kAiProjectActivationCodePolicyDrift;
            evaluation.m_strMessage = strMessage;
            return evaluation;
        }
        if (!configBindingMatches(evaluation.m_record.m_config, config)) {
            evaluation.m_strCode = kAiProjectActivationCodeConfigDrift;
            evaluation.m_strMessage = "当前配置 revision/摘要/契约与激活绑定不一致";
            return evaluation;
        }
        // 声明的最大输出窗口是能力上界：实际单任务预算超过它时必须拒绝，而不是把
        // 声明的上界悄悄改写成实际预算。null 表示历史配置未声明，沿用既有 256 校验。
        if (config.m_optMaxOutputWindowTokens.has_value() &&
            evaluation.m_record.m_window.m_u64MaxOutputTokens >
                *config.m_optMaxOutputWindowTokens) {
            evaluation.m_strCode = kAiProjectActivationCodePolicyDrift;
            evaluation.m_strMessage =
                "激活窗口的单任务输出预算超过配置声明的 max_output_window_tokens";
            return evaluation;
        }

        const auto optWorkerRaw = meta.getGeneric(
            MetaState::cfMeta(),
            aiWorkerRegistrationKey(evaluation.m_record.m_worker.m_strRegistrationId));
        if (!optWorkerRaw.has_value()) {
            evaluation.m_strCode = kAiProjectActivationCodeWorkerMissing;
            evaluation.m_strMessage = "绑定的 AI Worker 登记不存在";
            return evaluation;
        }
        if (optWorkerRaw->size() > kOpenAiConfigRecordMaxBytes) {
            evaluation.m_strCode = kAiProjectActivationCodeWorkerInvalid;
            evaluation.m_strMessage = "AI Worker 登记超过字节上限";
            return evaluation;
        }
        AiWorkerRegistrationRecord worker;
        if (!parseAiWorkerRegistrationRecord(*optWorkerRaw, worker)) {
            evaluation.m_strCode = kAiProjectActivationCodeWorkerInvalid;
            evaluation.m_strMessage = "AI Worker 登记不可解析";
            return evaluation;
        }
        if (!worker.m_bEnabled) {
            evaluation.m_strCode = kAiProjectActivationCodeWorkerDisabled;
            evaluation.m_strMessage = "绑定的 AI Worker 登记已停用";
            return evaluation;
        }
        if (worker.m_strId != evaluation.m_record.m_worker.m_strRegistrationId ||
            worker.m_strProjectId != evaluation.m_record.m_strProjectId ||
            worker.m_u64Revision !=
                evaluation.m_record.m_worker.m_u64RegistrationRevision ||
            evaluation.m_record.m_worker.m_strCredentialGeneration !=
                std::to_string(worker.m_u64Revision)) {
            evaluation.m_strCode = kAiProjectActivationCodeWorkerDrift;
            evaluation.m_strMessage = "Worker 登记项目/ID/revision/generation 与绑定不一致";
            return evaluation;
        }

        if (i64NowMs < evaluation.m_record.m_evidence.m_i64AttestedAtMs) {
            evaluation.m_strCode = kAiProjectActivationCodeEvidenceNotYetValid;
            evaluation.m_strMessage = "证据尚未到生效时间";
            return evaluation;
        }
        if (i64NowMs >= evaluation.m_record.m_evidence.m_i64ExpiresAtMs) {
            evaluation.m_strCode = kAiProjectActivationCodeEvidenceExpired;
            evaluation.m_strMessage = "证据已过期，必须重新 attestation";
            return evaluation;
        }
        if (!evidenceMatchesCurrent(evaluation.m_record, config)) {
            evaluation.m_strCode = kAiProjectActivationCodeEvidenceDrift;
            evaluation.m_strMessage = "证据端点/模型/配置摘要/凭据 generation 与当前事实不一致";
            return evaluation;
        }

        evaluation.m_bAllowed = true;
        evaluation.m_strCode = kAiProjectActivationCodeAllowed;
        return evaluation;
    } catch (const std::exception &) {
        evaluation.m_bAllowed = false;
        evaluation.m_strCode = kAiProjectActivationCodeStorageError;
        evaluation.m_strMessage = "读取当前权威状态失败";
        return evaluation;
    }
}

AiProjectActivationWritePlan planAiProjectActivationWrite(
    const std::optional<std::string> &optCurrentRaw,
    const AiProjectActivationRecord &next, std::uint64_t u64ExpectedRevision,
    AiProjectActivationPurpose ePurpose, bool bAllowQcEpisode,
    bool bAllowQcSyncEpisode) {
    std::string strMessage;
    if (!validateAiProjectActivationRecord(next, next.m_strProjectId, strMessage,
                                           ePurpose, bAllowQcEpisode,
                                           bAllowQcSyncEpisode)) {
        return planError(kAiProjectActivationCodeWriteInvalid, strMessage.c_str());
    }
    if (!evidenceMatchesBinding(next)) {
        return planError(kAiProjectActivationCodeEvidenceDrift,
                         "证据未绑定记录的端点/模型/配置摘要/凭据 generation");
    }
    if (!optCurrentRaw.has_value()) {
        if (u64ExpectedRevision != 0) {
            return planError(kAiProjectActivationCodeWriteConflict,
                             "记录不存在但期望 revision 非零");
        }
        if (next.m_u64Revision != 1) {
            return planError(kAiProjectActivationCodeWriteForbidden,
                             "首次写入 revision 必须为 1");
        }
    } else {
        AiProjectActivationRecord current;
        if (!parseAiProjectActivationRecord(*optCurrentRaw, next.m_strProjectId, current,
                                            strMessage, ePurpose, bAllowQcEpisode,
                                            bAllowQcSyncEpisode)) {
            return planError(kAiProjectActivationCodeWriteInvalid, strMessage.c_str());
        }
        if (current.m_u64Revision != u64ExpectedRevision) {
            return planError(kAiProjectActivationCodeWriteConflict,
                             "当前 revision 与期望不一致");
        }
        if (next.m_u64Revision != current.m_u64Revision + 1) {
            return planError(kAiProjectActivationCodeWriteForbidden,
                             "revision 必须恰好前进 1");
        }
        const bool bSameGeneration =
            next.m_strAuthorizationGeneration == current.m_strAuthorizationGeneration;
        if (bSameGeneration) {
            if (!current.m_bEnabled && next.m_bEnabled) {
                return planError(
                    kAiProjectActivationCodeWriteForbidden,
                    "同代际不得重新启用已撤销记录；重新启用必须是严格更大的新代际");
            }
            const std::string strCurrentDigest =
                aiProjectActivationPolicyDigest(current, ePurpose, bAllowQcEpisode,
                                                bAllowQcSyncEpisode);
            const std::string strNextDigest =
                aiProjectActivationPolicyDigest(next, ePurpose, bAllowQcEpisode,
                                                bAllowQcSyncEpisode);
            if (strCurrentDigest.empty() || strNextDigest.empty()) {
                return planError(kAiProjectActivationCodeWriteInvalid,
                                 "材料策略摘要不可计算");
            }
            if (strCurrentDigest != strNextDigest) {
                return planError(
                    kAiProjectActivationCodeWriteMaterialDrift,
                    "同代际不得改变相机/标签/窗口/预算/配置/Worker/Profile；"
                    "材料变化必须使用严格更大的 authorization generation");
            }
            if (!evidenceBindingsEqual(current.m_evidence, next.m_evidence)) {
                return planError(
                    kAiProjectActivationCodeEvidenceDrift,
                    "同代际刷新只允许时间/by 变化，证据来源/artifact 与绑定必须逐字不变");
            }
        } else if (compareCanonicalGenerations(next.m_strAuthorizationGeneration,
                                               current.m_strAuthorizationGeneration) <=
                   0) {
            return planError(
                kAiProjectActivationCodeWriteForbidden,
                "新 authorization generation 必须严格大于当前代际");
        }
    }
    const std::string strValue =
        encodeAiProjectActivationRecord(next, ePurpose, bAllowQcEpisode,
                                        bAllowQcSyncEpisode);
    if (strValue.empty()) {
        return planError(kAiProjectActivationCodeWriteInvalid, "记录编码失败");
    }
    AiProjectActivationWritePlan plan;
    plan.m_bReady = true;
    plan.m_strCode = kAiProjectActivationCodeWriteReady;
    plan.m_strKey = aiProjectActivationKey(next.m_strProjectId, ePurpose);
    plan.m_strValue = strValue;
    plan.m_strPolicyDigest =
        aiProjectActivationPolicyDigest(next, ePurpose, bAllowQcEpisode,
                                        bAllowQcSyncEpisode);
    return plan;
}

AiProjectActivationWritePlan planAiProjectActivationRevoke(
    const std::optional<std::string> &optCurrentRaw, const std::string &strProjectId,
    std::uint64_t u64ExpectedRevision, AiProjectActivationPurpose ePurpose,
    bool bAllowQcEpisode, bool bAllowQcSyncEpisode) {
    if (!optCurrentRaw.has_value()) {
        return planError(kAiProjectActivationCodeWriteConflict, "记录不存在");
    }
    AiProjectActivationRecord current;
    std::string strMessage;
    if (!parseAiProjectActivationRecord(*optCurrentRaw, strProjectId, current, strMessage,
                                        ePurpose, bAllowQcEpisode,
                                        bAllowQcSyncEpisode)) {
        return planError(kAiProjectActivationCodeWriteInvalid, strMessage.c_str());
    }
    if (current.m_u64Revision != u64ExpectedRevision) {
        return planError(kAiProjectActivationCodeWriteConflict,
                         "当前 revision 与期望不一致");
    }
    if (!current.m_bEnabled) {
        return planError(kAiProjectActivationCodeRevokeNotActive, "记录已停用");
    }
    if (current.m_u64Revision == std::numeric_limits<std::uint64_t>::max()) {
        return planError(kAiProjectActivationCodeWriteForbidden, "revision 已耗尽");
    }
    AiProjectActivationRecord next = current;
    next.m_u64Revision = current.m_u64Revision + 1;
    next.m_bEnabled = false;
    const std::string strValue =
        encodeAiProjectActivationRecord(next, ePurpose, bAllowQcEpisode,
                                        bAllowQcSyncEpisode);
    if (strValue.empty()) {
        return planError(kAiProjectActivationCodeWriteInvalid, "记录编码失败");
    }
    AiProjectActivationWritePlan plan;
    plan.m_bReady = true;
    plan.m_strCode = kAiProjectActivationCodeRevokeReady;
    plan.m_strKey = aiProjectActivationKey(strProjectId, ePurpose);
    plan.m_strValue = strValue;
    plan.m_strPolicyDigest =
        aiProjectActivationPolicyDigest(next, ePurpose, bAllowQcEpisode,
                                        bAllowQcSyncEpisode);
    return plan;
}

AiProjectActivationPage listAiProjectActivations(MetaState &meta,
                                                 const std::string &strAfterKey,
                                                 std::size_t nMaxEntries,
                                                 AiProjectActivationPurpose ePurpose,
                                                 bool bAllowQcEpisode,
                                                 bool bAllowQcSyncEpisode) {
    AiProjectActivationPage page;
    if (nMaxEntries == 0) {
        page.m_bOk = true;
        return page;
    }
    try {
        if (!meta.opened()) {
            page.m_bOk = false;
            page.m_vEntries.clear();
            page.m_bHasMore = false;
            return page;
        }
        constexpr std::uint64_t kPageByteBudget = 64ULL * 1024ULL * 1024ULL;
        const char *szPrefix = ePurpose == AiProjectActivationPurpose::kQc
                                   ? kAiProjectActivationQcPrefix
                                   : kAiProjectActivationPrefix;
        const MetaState::BoundedScanResult scan = meta.scanPrefixBounded(
            MetaState::cfMeta(), szPrefix, strAfterKey, nMaxEntries,
            kPageByteBudget, !strAfterKey.empty(), false);
        page.m_bOk = scan.m_bOk;
        page.m_bHasMore = scan.m_bHasMore;
        if (!scan.m_bOk) return page;
        for (const auto &entry : scan.m_vEntries) {
            AiProjectActivationSummary summary;
            summary.m_strKey = entry.m_strKey;
            const std::size_t nPrefixLen = std::char_traits<char>::length(szPrefix);
            if (entry.m_strKey.size() > nPrefixLen) {
                const std::string strRest = entry.m_strKey.substr(nPrefixLen);
                const std::optional<std::string> optProject = decodeSegment(strRest);
                if (optProject.has_value() &&
                    aiProjectActivationKey(*optProject, ePurpose) == entry.m_strKey) {
                    summary.m_strProjectId = *optProject;
                    AiProjectActivationRecord record;
                    std::string strMessage;
                    if (parseAiProjectActivationRecord(entry.m_strValue, *optProject,
                                                       record, strMessage, ePurpose,
                                                       bAllowQcEpisode,
                                                       bAllowQcSyncEpisode)) {
                        summary.m_bValid = true;
                        summary.m_bEnabled = record.m_bEnabled;
                        summary.m_u64Revision = record.m_u64Revision;
                    }
                }
            }
            page.m_vEntries.push_back(std::move(summary));
        }
        return page;
    } catch (const std::exception &) {
        page.m_bOk = false;
        page.m_vEntries.clear();
        page.m_bHasMore = false;
        return page;
    }
}

}  // namespace ai
}  // namespace engine
}  // namespace sp
