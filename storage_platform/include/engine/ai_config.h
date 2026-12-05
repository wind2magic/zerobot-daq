#pragma once

/**
 * @file ai_config.h
 * @brief OpenAI 官方端点配置的纯校验/命令辅助（Pass 2，未接入任务执行）。
 *
 * 边界：
 *   - 允许的根只有两个：默认官方 `https://api.openai.com/v1`（保留等价写法归一化）与
 *     用户明确批准的具名合成网关 `https://api.r4.codes/v1`（只接受逐字节精确值，不做
 *     大小写/尾斜杠/端口归一化，以便 Worker 的 approved_base_url 在任何 DNS 之前精确
 *     比较）。两者都必须在 `normalizeOpenAiBaseUrl` 这一处白名单内；不解析重定向，也不
 *     发起任何网络请求。任意 URL、其它主机/端口/路径、凭据、查询与片段一律拒绝。
 *   - PUT 只是管理员元数据动作，**不是**运行时调用批准。运行时仍需部署绑定的凭据与
 *     端点批准，由后续阶段独立提供；apply 不读本地部署配置，也不因本元数据放行调用。
 *   - 协议固定为 `openai_response`；模型与期望响应模型都只保存名称，不保存密钥。
 *   - 本模块不读写 MetaState、不读时钟；命令时间与操作者由受信入口写入。
 */

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

#include "common/jsonutil.h"

namespace sp::engine::ai {

inline constexpr char kOpenAiProtocol[] = "openai_response";
// 与 Worker 冻结字面量一致（worker/sp_worker/ai_chat_completions_protocol.py::k_protocol）。
inline constexpr char kOpenAiChatCompletionsProtocol[] = "chat_completions";
inline constexpr char kOpenAiCanonicalBaseUrl[] = "https://api.openai.com/v1";
inline constexpr char kOpenAiNamedBaseUrl[] = "https://api.r4.codes/v1";
inline constexpr std::size_t kOpenAiBaseUrlMaxBytes = 256;
inline constexpr std::size_t kOpenAiModelMaxBytes = 200;
inline constexpr char kOpenAiConfigCurrentKey[] = "ai/config/openai/current";
inline constexpr char kOpenAiConfigRevisionPrefix[] = "ai/config/openai/revision/";

// 显式可选输出契约（Profile 选定后不自动切换）。`json_schema` / `json_object` 要求模型
// 支持结构化输出；`prompt_json` 只靠提示词约束，不承诺 response_format。
inline constexpr char kOpenAiOutputModeJsonSchema[] = "json_schema";
inline constexpr char kOpenAiOutputModeJsonObject[] = "json_object";
inline constexpr char kOpenAiOutputModePromptJson[] = "prompt_json";

// Chat 运行时冻结的 token 预算字段名；必须由 Profile 显式固定，不做别名/自动翻译。
inline constexpr char kOpenAiChatTokenFieldMaxTokens[] = "max_tokens";
inline constexpr char kOpenAiChatTokenFieldMaxCompletionTokens[] = "max_completion_tokens";

// 配置元数据：推理等级是封闭枚举；缺省/历史记录按 `default` 解释。
inline constexpr char kOpenAiReasoningEffortDefault[] = "default";
inline constexpr char kOpenAiReasoningEffortNone[] = "none";
inline constexpr char kOpenAiReasoningEffortLow[] = "low";
inline constexpr char kOpenAiReasoningEffortMedium[] = "medium";
inline constexpr char kOpenAiReasoningEffortHigh[] = "high";
// 上下文/最大输出窗口声明上限。只是声明的元数据，不代表服务端能做精确 token 化。
inline constexpr std::uint64_t kOpenAiWindowTokensMax = 10000000ULL;

// 当前节点真正能执行任务的协议集合。Chat 任务的冻结 Profile 与执行切片尚未落地，
// 因此能力只对 Responses 报告 enabled；配置可以显式保存 Chat 选择，但不会据此声称就绪。
inline constexpr char kAiExecutableProtocol[] = "openai_response";

// 全局 AI 能力开关与项目 Worker 登记的复制键（cv28）。
inline constexpr char kAiFeatureKey[] = "ai/feature";
inline constexpr char kAiFeatureSchema[] = "sp_ai_feature_v1";
inline constexpr char kAiWorkerRegistrationPrefix[] = "ai/worker/reg/";
inline constexpr char kAiWorkerRegistrationUserPrefix[] = "ai/worker/reg-user/";
inline constexpr char kAiWorkerRegistrationSchema[] = "sp_ai_worker_registration_v1";

/** @brief PUT 请求体经严格校验后的规范化值。 */
/** @brief 白名单分类；写入 revision 元数据，供下一阶段运行时批准判定使用。 */
enum class OpenAiEndpointClass {
    kOfficial = 0,
    kNamedSynthetic = 1,
};

inline constexpr char kOpenAiEndpointClassOfficial[] = "official";
inline constexpr char kOpenAiEndpointClassNamedSynthetic[] = "named_synthetic";

struct OpenAiConfigPutInput {
    std::uint64_t m_u64ExpectedRevision = 0;
    std::string m_strBaseUrl;
    std::string m_strProtocol;
    std::string m_strModel;
    std::string m_strExpectedResponseModel;
};

/**
 * @brief 归一化官方根地址。
 *
 * 接受 `https://api.openai.com`、`/v1`、`/v1/` 及大小写/默认 443 端口的等价形式，统一输出
 * `https://api.openai.com/v1`；其它主机、协议、路径、查询、片段、用户信息与端口一律拒绝。
 */
bool normalizeOpenAiBaseUrl(std::string_view vInput, std::string &strCanonical);

/** @brief 对已归一化根分类；未知值返回 nullopt。 */
std::optional<OpenAiEndpointClass> classifyOpenAiBaseUrl(const std::string &strCanonical);

/** @brief 端点类别编码（official / named_synthetic）。 */
const char *openAiEndpointClassCode(OpenAiEndpointClass eClass);

/**
 * @brief 校验 PUT 请求体并归一化。
 *
 * 白名单严格为 `{expected_revision,base_url,protocol,model,expected_response_model}`；
 * `apikey` / `api_key` 等任何未知字段都拒绝，请求中不允许出现密钥。
 */
bool validateOpenAiConfigPutBody(const Json &jsBody, OpenAiConfigPutInput &input,
                                 std::string &strMessage);

/** @brief 规范化请求指纹（包含 op 与五个 PUT 字段，不含操作者/时间/幂等键）。 */
std::string openAiConfigFingerprint(const OpenAiConfigPutInput &input);

/** @brief 构造 cv27 的 `ai_config_set_v1` 命令（含 apply 侧管理员复核上下文）。 */
std::string encodeAiConfigSetCommand(const OpenAiConfigPutInput &input,
                                     const std::string &strActorUserId,
                                     const std::string &strSessionDigest, std::int64_t i64NowMs,
                                     const std::string &strIdempotencyKey);

/** @brief 不可变 revision 键：`ai/config/openai/revision/<be64 revision>`。 */
std::string openAiConfigRevisionKey(std::uint64_t u64Revision);

// ---- cv28：显式 protocol / output_mode 的配置写入 ----

/** @brief cv28 PUT 请求体经严格校验后的规范化值。 */
struct OpenAiConfigPutInputV2 {
    std::uint64_t m_u64ExpectedRevision = 0;
    std::string m_strBaseUrl;
    std::string m_strProtocol;
    std::string m_strModel;
    std::string m_strExpectedResponseModel;
    std::string m_strOutputMode;
    /** @brief 请求体是否显式给出 output_mode（显式给 null 不合法的区分位）。 */
    bool m_bOutputModeExplicit = false;
    /** @brief Chat 协议的 token 预算字段；openai_response 时为空。 */
    std::string m_strChatTokenField;
};

/**
 * @brief 校验 cv28 PUT 请求体并归一化。
 *
 * 白名单：`{expected_revision,base_url,protocol,model,expected_response_model,output_mode?}`。
 * - protocol 只接受 `openai_response` / `chat_completions`，必须显式给出。
 * - output_mode 只接受 json_schema / json_object / prompt_json。
 * - 省略 output_mode 时：沿用当前记录的 output_mode（若协议未变且记录已有值），否则
 *   `openai_response` 默认 `json_schema`；切换到 `chat_completions` 必须显式给出
 *   output_mode，绝不静默替操作者挑选输出契约。
 */
bool validateOpenAiConfigPutBodyV2(const Json &jsBody, bool bHasCurrentRecord,
                                   const std::string &strCurrentProtocol,
                                   const std::string &strCurrentOutputMode,
                                   OpenAiConfigPutInputV2 &input, std::string &strMessage);

/** @brief cv28 配置请求指纹（含 output_mode）。 */
std::string openAiConfigFingerprintV2(const OpenAiConfigPutInputV2 &input);

/** @brief 构造 cv28 `ai_config_set_v2` 命令。 */
std::string encodeAiConfigSetV2Command(const OpenAiConfigPutInputV2 &input,
                                       const std::string &strActorUserId,
                                       const std::string &strSessionDigest,
                                       std::int64_t i64NowMs,
                                       const std::string &strIdempotencyKey);

// ---- cv34：追加 reasoning / context / max output window 的配置元数据 ----

/** @brief cv34 PUT 请求体经严格校验后的规范化值（在 cv28 字段上追加三个可选元数据）。 */
struct OpenAiConfigPutInputV3 {
    std::uint64_t m_u64ExpectedRevision = 0;
    std::string m_strBaseUrl;
    std::string m_strProtocol;
    std::string m_strModel;
    std::string m_strExpectedResponseModel;
    std::string m_strOutputMode;
    bool m_bOutputModeExplicit = false;
    std::string m_strChatTokenField;
    /** @brief 封闭枚举；请求省略时按 `default`。 */
    std::string m_strReasoningEffort = kOpenAiReasoningEffortDefault;
    /** @brief 声明的上下文窗口；nullopt 表示未声明。 */
    std::optional<std::uint64_t> m_optContextWindowTokens;
    /** @brief 声明的最大输出窗口；nullopt 表示未声明。 */
    std::optional<std::uint64_t> m_optMaxOutputWindowTokens;
};

/** @brief reasoning_effort 是否为受支持的封闭枚举值。 */
bool isSupportedOpenAiReasoningEffort(const std::string &strReasoningEffort);

/**
 * @brief 校验 cv34 PUT 请求体并归一化。
 *
 * 基础字段与 cv28 完全一致（复用同一套 protocol/output_mode/chat_token_field 规则）；
 * 额外白名单：`reasoning_effort?` / `context_window_tokens?` / `max_output_window_tokens?`。
 * token 字段必须是 null（表示未声明）或正整数且不超过 10,000,000；两者都给出时输出不得
 * 超过上下文。任何密钥字段与未知字段一律拒绝。
 */
bool validateOpenAiConfigPutBodyV3(const Json &jsBody, bool bHasCurrentRecord,
                                   const std::string &strCurrentProtocol,
                                   const std::string &strCurrentOutputMode,
                                   OpenAiConfigPutInputV3 &input, std::string &strMessage);

/** @brief cv34 配置请求指纹（含三个元数据字段）。 */
std::string openAiConfigFingerprintV3(const OpenAiConfigPutInputV3 &input);

/** @brief 构造 cv34 `ai_config_set_v3` 命令。 */
std::string encodeAiConfigSetV3Command(const OpenAiConfigPutInputV3 &input,
                                       const std::string &strActorUserId,
                                       const std::string &strSessionDigest,
                                       std::int64_t i64NowMs,
                                       const std::string &strIdempotencyKey);

// ---- cv28：全局 AI 能力开关 ----

/** @brief `POST /v1/admin/features/ai` 的规范化请求体。 */
struct AiFeatureSetInput {
    std::uint64_t m_u64ExpectedRevision = 0;
    bool m_bProfileEnabled = false;
    bool m_bAnnotationEnabled = false;
    bool m_bQcEnabled = false;
};

bool validateAiFeatureSetBody(const Json &jsBody, AiFeatureSetInput &input,
                             std::string &strMessage);
std::string aiFeatureFingerprint(const AiFeatureSetInput &input);
std::string encodeAiFeatureSetCommand(const AiFeatureSetInput &input,
                                      const std::string &strActorUserId,
                                      const std::string &strSessionDigest,
                                      std::int64_t i64NowMs,
                                      const std::string &strIdempotencyKey);

// ---- cv28：项目 AI Worker 登记 ----

/** @brief `POST /v1/admin/ai-workers` 的规范化请求体。 */
struct AiWorkerRegisterInput {
    std::string m_strUserId;
    std::string m_strProjectId;
    bool m_bEnabled = false;
    bool m_bCanCheckProfiles = false;
};

/** @brief `PUT /v1/admin/ai-workers/{id}` 的规范化请求体。 */
struct AiWorkerUpdateInput {
    std::uint64_t m_u64ExpectedRevision = 0;
    bool m_bEnabled = false;
    /** @brief 是否显式提交 can_check_profiles；省略时保留旧值。 */
    bool m_bCanCheckProfilesPresent = false;
    bool m_bCanCheckProfiles = false;
};

bool validateAiWorkerRegisterBody(const Json &jsBody, AiWorkerRegisterInput &input,
                                  std::string &strMessage);
bool validateAiWorkerUpdateBody(const Json &jsBody, AiWorkerUpdateInput &input,
                                std::string &strMessage);
/** @brief 服务端确定性派生登记 ID（同 project+user+幂等键重试稳定）。 */
std::string aiWorkerRegistrationId(const std::string &strProjectId,
                                   const std::string &strUserId,
                                   const std::string &strIdempotencyKey);
std::string aiWorkerRegisterFingerprint(const AiWorkerRegisterInput &input);
std::string aiWorkerUpdateFingerprint(const std::string &strWorkerId,
                                      const AiWorkerUpdateInput &input);
std::string encodeAiWorkerRegisterCommand(const AiWorkerRegisterInput &input,
                                          const std::string &strWorkerId,
                                          const std::string &strActorUserId,
                                          const std::string &strSessionDigest,
                                          std::int64_t i64NowMs,
                                          const std::string &strIdempotencyKey);
std::string encodeAiWorkerUpdateCommand(const std::string &strWorkerId,
                                        const AiWorkerUpdateInput &input,
                                        const std::string &strActorUserId,
                                        const std::string &strSessionDigest,
                                        std::int64_t i64NowMs,
                                        const std::string &strIdempotencyKey);

/** @brief 不可变登记记录（`ai/worker/reg/<id>`）；读取失败即视为不可用。 */
struct AiWorkerRegistrationRecord {
    std::string m_strId;
    std::string m_strUserId;
    std::string m_strProjectId;
    bool m_bEnabled = false;
    bool m_bCanCheckProfiles = false;
    std::uint64_t m_u64Revision = 0;
    std::int64_t m_i64UpdatedAtMs = 0;
    std::string m_strUpdatedBy;
};

bool parseAiWorkerRegistrationRecord(const std::string &strValue,
                                     AiWorkerRegistrationRecord &record);
Json aiWorkerRegistrationJson(const AiWorkerRegistrationRecord &record);
std::string aiWorkerRegistrationKey(const std::string &strId);
std::string aiWorkerRegistrationUserKey(const std::string &strProjectId,
                                        const std::string &strUserId);

/** @brief 协议/输出模式是否为受支持的枚举值。 */
bool isSupportedOpenAiProtocol(const std::string &strProtocol);
bool isSupportedOpenAiOutputMode(const std::string &strOutputMode);

}  // namespace sp::engine::ai
