#pragma once

/**
 * @file ai_project_activation.h
 * @brief 单项目 AI 外发启用的持久策略、严格编解码与精确纯门禁（未接入命令/路由）。
 *
 * 边界（`docs/ai-annotation-qc-design.md` §18）：
 *   - 持久键族独立为 `ai/activation/<encodeSegment(project_id)>`，每个项目最多一条记录；
 *     不新增 CF、不改快照格式，记录随 meta CF 快照原样迁移。关闭外发只把 `enabled`
 *     置假，不删除记录，因此停用记录仍可枚举供清理/审计；本模块不读 Blob、不扫描任务、
 *     不启动 Worker。
 *   - 记录是**一个已批准项目的标注专用 Profile 绑定**：项目、CAS revision、
 *     authorization generation（同代际材料不可变，材料变化必须使用严格更大的新代际）、
 *     当前配置 revision + 规范配置 SHA、R4 具名端点上精确的 `chat_completions` /
 *     `prompt_json` / `max_tokens` 契约、已由服务端验证的专用 ai_worker 登记
 *     ID/revision/credential generation、单相机、显式标签白名单、实际窗口与限制
 *     （标注窗口 ≤60 秒、仅图像输入、每次尝试最多 1 次调用、输出 token ≤4096）以及
 *     `enabled` 外发开关。实际凭据的账户/权限/会话
 *     复核由网关调用 `resolveAiWorkerCredential` 完成；本门禁只把激活重新绑定到同一登记
 *     revision 与 credential generation，不替代凭据解析。
 *   - 证据是**本地管理员预置的显式 operator declaration**：`attested_by`、起止时间、
 *     非秘密证据文档的精确 SHA，以及对精确端点/模型/配置 SHA/凭据 generation 的绑定。
 *     记录显式标记 `kind=operator_declaration`，不把操作者声明或时间伪装成 witnessed
 *     probe，也不单独构成上线批准；没有真实应用验收时不得由本模块推导“已就绪”。
 *   - `aiProjectActivationPolicyDigest` 只覆盖需要同意的不可变外发范围事实（项目、
 *     Profile、配置绑定、Worker 绑定、相机、标签白名单、窗口/预算），**不包含**记录
 *     revision、authorization generation、enabled、证据时间/TTL 或证据 artifact SHA；
 *     revision/generation 由 CAS 单独校验。调用方可把该摘要绑进许可，防止材料在冻结后
 *     被同代际静默改写。
 *   - `evaluateProjectAiActivation` 只做精确比较：当前权威配置、当前 Worker 登记与新鲜
 *     证据逐项匹配才返回 allowed；缺记录、记录损坏、已停用、配置/登记/证据漂移、证据
 *     过期一律返回稳定拒绝码。它**不读取** `ai/feature`、任何全局/测试门或隔离夹具，
 *     因此不存在“旧全局门放行”的回退路径。
 *   - 本模块只阻止**新**外发许可：撤销（`enabled=false`）后新的 begin-call/调用判定都会
 *     失败，但无法撤回已经发出的请求、已产生的模型输出或已落盘的结果；回滚是关闭外发，
 *     不是恢复旧数据目录或声明历史事实可撤销。
 *   - 本模块不定义原始令牌存储、认证入口或 HTTP 路由，也不注册命令；调用方/认证/全局
 *     特性门与持久化水位将在 cv31 之后的新注册版本中另行接线。**只部署本模块不会让任何
 *     项目具备生产可见的 AI 外发能力。**
 *
 * 写路径约定：
 *   - `planAiProjectActivationWrite` 是**纯** CAS 计划：从当前原始字节与期望 revision
 *     计算下一版规范编码。initial 写入要求期望 revision=0 且新 revision=1；更新要求
 *     revision 恰好 +1、项目不变。
 *   - **同一 authorization generation**：材料策略摘要必须逐字相等，只允许 (a) 通过
 *     `enabled=false` 撤销，或 (b) 等价 attestation 刷新——source/kind 与端点/模型/配置
 *     SHA/凭据 generation 绑定与证据 artifact 全部不变，只允许 attested_by 与起止时间
 *     更新。改相机/标签/窗口/预算/配置/Worker/Profile 一律返回
 *     `project_activation_write_material_drift`；已停用记录不得在同代际重新启用。
 *   - **新 authorization generation**：必须严格大于当前代际，视为一次全新批准；允许同时
 *     改变材料范围，也允许重新启用已撤销项目。代际回退/重复使用旧代际一律拒绝。
 *   - 本模块不直接写 MetaState，也不提交 Raft 命令；调用方必须把返回的 key/value 放入与
 *     审计/幂等同一批的原子写。计划失败时不得写任何键。本 pass 不注册任何命令或路由；
 *     未来注册版本的 apply 才会使用该计划。
 */

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "common/jsonutil.h"

namespace sp {
namespace engine {
class MetaState;
namespace ai {

/**
 * @brief 激活族：标注（cv33）与独立 QC（cv35）使用不同键族与 Profile kind。
 *
 * 两族共享同一记录 schema/编码，但键族、允许的 `profile.kind` 与窗口预算边界不同；
 * 读取/门禁按 purpose 严格解析，因此标注记录不能被当作 QC 记录使用，反之亦然。
 */
enum class AiProjectActivationPurpose {
    kAnnotation = 0,
    kQc = 1,
};

/** @brief 项目激活记录键族；键 = 前缀 + encodeSegment(project_id)。 */
inline constexpr char kAiProjectActivationPrefix[] = "ai/activation/";
/** @brief 独立 QC 激活键族；与标注键族分离，同一项目可各自最多一条记录。 */
inline constexpr char kAiProjectActivationQcPrefix[] = "ai/activation-qc/";
/** @brief 唯一 schema；没有其它兼容版本，未知 schema 一律拒绝。 */
inline constexpr char kAiProjectActivationSchema[] = "sp_ai_project_activation_v1";
/** @brief 标注激活只允许标注建议 Profile。 */
inline constexpr char kAiProjectActivationProfileKindAnnotation[] = "annotation";
/** @brief 独立 QC 激活必须使用 QC purpose 的 Profile；不能与标注记录互换。 */
inline constexpr char kAiProjectActivationProfileKindQc[] = "qc";
/** @brief 首批只允许图像输入。 */
inline constexpr char kAiProjectActivationInputModeImage[] = "image";
/** @brief QC 首批冻结的模型（与已验收的标注模型逐字相同）。 */
inline constexpr char kAiProjectActivationQcModel[] = "deepseek-v4.1-flash";
/** @brief 证据来源：本地管理员预置，不是合成模型调用证明。 */
inline constexpr char kAiProjectActivationEvidenceSourceLocalAdmin[] =
    "local_admin_provisioned";
/** @brief 证据种类：仅接受显式操作者声明；本版本没有 witnessed probe。 */
inline constexpr char kAiProjectActivationEvidenceKindOperatorDeclaration[] =
    "operator_declaration";

inline constexpr char kAiProjectActivationLabelKindPoint[] = "point";
inline constexpr char kAiProjectActivationLabelKindInterval[] = "interval";

/** @brief 单条记录字节上限；读取按该上限有界，超限即 invalid。 */
inline constexpr std::size_t kAiProjectActivationMaxRecordBytes = 16384;
/** @brief 项目/相机/Profile 等标识字段的字节上限；不接受控制字符或斜杠。 */
inline constexpr std::size_t kAiProjectActivationFieldMaxBytes = 200;
/** @brief 标签白名单条目上限。 */
inline constexpr std::size_t kAiProjectActivationMaxLabels = 64;
/**
 * @brief 首批 QC 短窗上限：5 秒。
 *
 * 该常量仍用于 QC 短窗/整集分类与 opt-in 阈值；标注窗口使用
 * `kAiProjectActivationAnnotationMaxWindowUs`，不要混用。
 */
inline constexpr std::uint64_t kAiProjectActivationMaxWindowUs = 5000000ULL;
/**
 * @brief 标注授权/任务窗口上限：60 秒。
 *
 * 仅用于标注记录校验与标注任务窗口范围；QC 的 5 秒/20 秒阈值保持不变。
 */
inline constexpr std::uint64_t kAiProjectActivationAnnotationMaxWindowUs = 60000000ULL;
/** @brief 首批每次尝试最多一次外发调用。 */
inline constexpr std::uint64_t kAiProjectActivationMaxCallsPerAttempt = 1ULL;
/** @brief 标注单次输出 token 硬上限；不是模型上下文长度，也不是自动放大预算。 */
inline constexpr std::uint64_t kAiProjectActivationMaxOutputTokens = 4096ULL;
/** @brief QC 首批单次输出 token 硬上限（QC 结果更结构化，独立于标注预算）。 */
inline constexpr std::uint64_t kAiProjectActivationQcMaxOutputTokens = 4096ULL;
/** @brief QC 首批单窗最多复核的冻结 segment 数；不是 HTTP 调用次数。 */
inline constexpr std::size_t kAiProjectActivationQcMaxSegments = 3;
/** @brief 整段 Episode QC 显式 opt-in 的单窗上限：20 秒。 */
inline constexpr std::uint64_t kAiProjectActivationQcEpisodeMaxWindowUs = 20000000ULL;
/** @brief 三路同步 QC 固定要求的相机路数；多/少一律拒绝。 */
inline constexpr std::size_t kAiProjectActivationQcSyncCameraCount = 3;
/** @brief 能力投影的 scope 字面量；短窗不输出 episode。 */
inline constexpr char kAiProjectActivationQcScopeEpisode[] = "episode";
inline constexpr char kAiProjectActivationQcScopeSegment[] = "segment";
/** @brief 三路同步整段 QC 的 scope 字面量；只在 camera_keys 记录上输出。 */
inline constexpr char kAiProjectActivationQcScopeEpisodeSync[] = "episode_sync";
/** @brief 证据最长有效期：30 天；过期后必须重新 attestation。 */
inline constexpr std::int64_t kAiProjectActivationMaxEvidenceLifetimeMs =
    30LL * 24LL * 60LL * 60LL * 1000LL;
inline constexpr std::size_t kAiProjectActivationSha256Hex = 64;
inline constexpr std::size_t kAiProjectActivationRegistrationIdHex = 32;
inline constexpr std::size_t kAiProjectActivationGenerationMaxDigits = 20;

/** @brief 稳定拒绝/成功码；调用方按码处理，不依赖文案。 */
inline constexpr char kAiProjectActivationCodeAllowed[] = "project_activation_allowed";
inline constexpr char kAiProjectActivationCodeReadOk[] = "project_activation_read_ok";
inline constexpr char kAiProjectActivationCodeAbsent[] = "project_activation_absent";
inline constexpr char kAiProjectActivationCodeInvalid[] = "project_activation_invalid";
inline constexpr char kAiProjectActivationCodeDisabled[] = "project_activation_disabled";
inline constexpr char kAiProjectActivationCodeContextInvalid[] =
    "project_activation_context_invalid";
inline constexpr char kAiProjectActivationCodeConfigMissing[] =
    "project_activation_config_missing";
inline constexpr char kAiProjectActivationCodeConfigInvalid[] =
    "project_activation_config_invalid";
inline constexpr char kAiProjectActivationCodeConfigDrift[] =
    "project_activation_config_drift";
inline constexpr char kAiProjectActivationCodePolicyDrift[] =
    "project_activation_policy_drift";
inline constexpr char kAiProjectActivationCodeWorkerMissing[] =
    "project_activation_worker_missing";
inline constexpr char kAiProjectActivationCodeWorkerInvalid[] =
    "project_activation_worker_invalid";
inline constexpr char kAiProjectActivationCodeWorkerDisabled[] =
    "project_activation_worker_disabled";
inline constexpr char kAiProjectActivationCodeWorkerDrift[] =
    "project_activation_worker_drift";
inline constexpr char kAiProjectActivationCodeEvidenceNotYetValid[] =
    "project_activation_evidence_not_yet_valid";
inline constexpr char kAiProjectActivationCodeEvidenceExpired[] =
    "project_activation_evidence_expired";
inline constexpr char kAiProjectActivationCodeEvidenceDrift[] =
    "project_activation_evidence_drift";
inline constexpr char kAiProjectActivationCodeStorageError[] =
    "project_activation_storage_error";
inline constexpr char kAiProjectActivationCodeWriteReady[] =
    "project_activation_write_ready";
inline constexpr char kAiProjectActivationCodeWriteConflict[] =
    "project_activation_write_conflict";
inline constexpr char kAiProjectActivationCodeWriteInvalid[] =
    "project_activation_write_invalid";
inline constexpr char kAiProjectActivationCodeWriteForbidden[] =
    "project_activation_write_forbidden";
inline constexpr char kAiProjectActivationCodeWriteMaterialDrift[] =
    "project_activation_write_material_drift";
inline constexpr char kAiProjectActivationCodeRevokeReady[] =
    "project_activation_revoke_ready";
inline constexpr char kAiProjectActivationCodeRevokeNotActive[] =
    "project_activation_revoke_not_active";

/** @brief 单条标签白名单项；kind 固定为 point/interval。 */
struct AiProjectActivationLabel {
    std::string m_strLabelId;
    std::string m_strKind;
};

/**
 * @brief 当前 OpenAI 配置记录的严格快照。
 *
 * `m_strSha256` 由 `aiProjectConfigDigest` 计算，输入只含下列契约字段（不含
 * `updated_at_ms`/`updated_by`/`schema` 等元数据），因此同一语义配置的摘要稳定。
 */
struct AiProjectConfigSnapshot {
    std::uint64_t m_u64Revision = 0;
    std::string m_strSha256;
    std::string m_strBaseUrl;
    std::string m_strProtocol;
    std::string m_strModel;
    std::string m_strExpectedResponseModel;
    std::string m_strOutputMode;
    std::string m_strChatTokenField;
    /** @brief 声明元数据；历史记录按 `default`/未声明解释。 */
    std::string m_strReasoningEffort = "default";
    std::optional<std::uint64_t> m_optContextWindowTokens;
    std::optional<std::uint64_t> m_optMaxOutputWindowTokens;
};

/** @brief 配置绑定：revision、规范摘要与首批冻结的精确契约。 */
struct AiProjectActivationConfigBinding {
    std::uint64_t m_u64Revision = 0;
    std::string m_strSha256;
    std::string m_strBaseUrl;
    std::string m_strProtocol;
    std::string m_strModel;
    std::string m_strExpectedResponseModel;
    std::string m_strOutputMode;
    std::string m_strChatTokenField;
};

/** @brief 已由服务端验证的专用 Worker 登记绑定；不携带令牌或会话摘要。 */
struct AiProjectActivationWorkerBinding {
    std::string m_strRegistrationId;
    std::uint64_t m_u64RegistrationRevision = 0;
    std::string m_strCredentialGeneration;
};

/** @brief 显式 attestation；来源固定为本地管理员预置。 */
struct AiProjectActivationEvidence {
    std::string m_strSource;
    /** @brief 固定 operator_declaration；不把声明伪装成 witnessed probe。 */
    std::string m_strKind = kAiProjectActivationEvidenceKindOperatorDeclaration;
    /** @brief 非秘密证据文档的精确 SHA-256，便于审计声明本身。 */
    std::string m_strArtifactSha256;
    std::string m_strAttestedBy;
    std::int64_t m_i64AttestedAtMs = 0;
    std::int64_t m_i64ExpiresAtMs = 0;
    std::string m_strBaseUrl;
    std::string m_strModel;
    std::string m_strConfigSha256;
    std::string m_strCredentialGeneration;
};

/** @brief 实际外发窗口/限制；首批只接受图像输入与单次调用。 */
struct AiProjectActivationWindow {
    std::uint64_t m_u64WindowUs = 0;
    std::string m_strInputMode;
    std::uint64_t m_u64MaxCallsPerAttempt = 0;
    std::uint64_t m_u64MaxOutputTokens = 0;
};

/** @brief 单项目激活记录；字段全部由受信预置入口填写，客户端不得自报。 */
struct AiProjectActivationRecord {
    std::string m_strProjectId;
    std::uint64_t m_u64Revision = 0;
    /**
     * @brief 授权代际；同一代际材料范围不可变，材料变化或重新启用必须是严格更大的新代际。
     */
    std::string m_strAuthorizationGeneration;
    /** @brief 外发总开关；false 即撤销，阻止新的许可。 */
    bool m_bEnabled = false;
    std::string m_strProfileId;
    std::string m_strProfileKind = kAiProjectActivationProfileKindAnnotation;
    AiProjectActivationConfigBinding m_config;
    AiProjectActivationWorkerBinding m_worker;
    /** @brief 唯一选中的相机 feature 名；三路同步记录必须为空。 */
    std::string m_strCamera;
    /**
     * @brief 三路同步 QC 的相机 feature 名，恰好 3 个且互不相同。
     *
     * 非同步记录必须为空；有值时 JSON 用 `camera_keys` 取代 `camera`，旧记录的
     * 规范 JSON 与策略摘要逐字不变。
     */
    std::vector<std::string> m_vCameraKeys;
    std::vector<AiProjectActivationLabel> m_vLabels;
    AiProjectActivationWindow m_window;
    AiProjectActivationEvidence m_evidence;
};

/** @brief 有界读取状态；`kAbsent` 只表示键不存在。 */
enum class AiProjectActivationReadStatus {
    kAbsent = 0,
    kOk = 1,
    kInvalid = 2,
    kStorageError = 3,
};

/** @brief 单项目读取结果；失败时 record 为空，调用方不得把 kInvalid 当 absent。 */
struct AiProjectActivationReadResult {
    AiProjectActivationReadStatus m_eStatus = AiProjectActivationReadStatus::kAbsent;
    std::string m_strCode;
    std::string m_strMessage;
    AiProjectActivationRecord m_record;
};

/** @brief 精确门禁结果；仅 `m_bAllowed` 为真才产生新的外发许可。 */
struct AiProjectActivationEvaluation {
    bool m_bAllowed = false;
    std::string m_strCode;
    std::string m_strMessage;
    /**
     * @brief 被评估记录的稳定材料策略摘要；供调用方绑定许可/审计。
     *
     * 后续路由必须把该摘要与任务冻结时保存的摘要逐字比较：不同即说明材料范围已变化，
     * 需要新的批准代际；不能用“门禁 allowed”替代任务级冻结摘要比较。
     */
    std::string m_strPolicyDigest;
    AiProjectActivationRecord m_record;
};

/** @brief 纯 CAS 计划；`m_bReady` 为假时不得写任何键。 */
struct AiProjectActivationWritePlan {
    bool m_bReady = false;
    std::string m_strCode;
    std::string m_strMessage;
    std::string m_strKey;
    std::string m_strValue;
    /** @brief 下一版记录的材料策略摘要（仅成功计划填充）。 */
    std::string m_strPolicyDigest;
};

/** @brief 清理枚举摘要；停用记录同样出现。 */
struct AiProjectActivationSummary {
    std::string m_strKey;
    std::string m_strProjectId;
    bool m_bValid = false;
    bool m_bEnabled = false;
    std::uint64_t m_u64Revision = 0;
};

/** @brief 有界枚举页；`m_bOk=false` 表示读取失败，结果不完整。 */
struct AiProjectActivationPage {
    bool m_bOk = false;
    bool m_bHasMore = false;
    std::vector<AiProjectActivationSummary> m_vEntries;
};

/** @brief 项目 ID 是否可编码为单段键（非空、≤200 字节、可打印 ASCII、无斜杠）。 */
bool isAiProjectActivationProjectId(const std::string &strProjectId);

/** @brief 规范无符号十进制：无前导零、非空、≤20 位、可表示为 uint64 且 > 0。 */
bool isCanonicalAiProjectActivationGeneration(const std::string &strValue);

/** @brief 64 位小写十六进制 SHA-256。 */
bool isAiProjectActivationSha256(std::string_view vText);

/** @brief 键 = 前缀 + encodeSegment(project)；项目 ID 非法时返回空串。 */
std::string aiProjectActivationKey(
    const std::string &strProjectId,
    AiProjectActivationPurpose ePurpose = AiProjectActivationPurpose::kAnnotation);

/** @brief purpose 对应的固定 `profile.kind` 字面量（annotation / qc）。 */
const char *aiProjectActivationProfileKind(AiProjectActivationPurpose ePurpose);

/**
 * @brief 规范配置摘要。
 *
 * 仅对 `{base_url, protocol, model, expected_response_model, output_mode,
 * chat_token_field}` 取 canonical JSON 的 SHA-256；revision 单独比较，不混入摘要。
 */
std::string aiProjectConfigDigest(const AiProjectConfigSnapshot &config);

/**
 * @brief 严格解析当前 OpenAI 配置记录（cv27/cv28 形状）。
 *
 * 接受历史 Responses 记录（output_mode 缺省按 json_schema，chat_token_field 为空），
 * 以便门禁把“不是首批 Chat 契约”报为 policy drift 而不是解析损坏；未知键、类型不符、
 * 未知协议/输出模式、非规范模型名与超长记录一律失败。
 */
bool parseAiProjectConfigRecord(const std::string &strValue,
                                AiProjectConfigSnapshot &config, std::string &strMessage);

/** @brief 首批精确策略：R4 具名端点、Chat、prompt_json、max_tokens、有界模型名。 */
bool aiProjectConfigFirstReleaseCompatible(const AiProjectConfigSnapshot &config,
                                           std::string &strMessage);

/**
 * @brief 稳定材料策略摘要：只覆盖需要同意的不可变外发范围事实。
 *
 * 输入为项目、Profile、配置绑定、Worker 绑定、单相机、标签白名单（保持记录顺序）与
 * 窗口/预算。**不包含**记录 revision、authorization generation、enabled、
 * 证据来源/种类/时间/TTL/attested_by/artifact SHA；这些由 CAS 与门禁单独校验。记录结构
 * 不合法时返回空串。调用方可把该摘要冻结进任务/许可，防止同代际材料漂移。
 */
std::string aiProjectActivationPolicyDigest(
    const AiProjectActivationRecord &record,
    AiProjectActivationPurpose ePurpose = AiProjectActivationPurpose::kAnnotation,
    bool bAllowQcEpisode = false, bool bAllowQcSyncEpisode = false);

/**
 * @brief 标注任务窗口是否落在批准记录与集时长内。
 *
 * 要求记录为标注 purpose、批准窗口 1..60 秒，且
 * `0 <= start < end <= episode_duration`、`end - start <= 批准窗口`。该函数只做
 * 窗口范围判定，不要求窗口等于整集，也不改写历史短窗任务。
 */
bool aiProjectActivationAnnotationWindowValid(
    const AiProjectActivationRecord &record, std::uint64_t u64StartUs,
    std::uint64_t u64EndUs, std::uint64_t u64EpisodeDurationUs);

/** @brief 严格记录校验；失败原因写入有界 message。 */
bool validateAiProjectActivationRecord(
    const AiProjectActivationRecord &record, const std::string &strExpectedProjectId,
    std::string &strMessage,
    AiProjectActivationPurpose ePurpose = AiProjectActivationPurpose::kAnnotation,
    bool bAllowQcEpisode = false, bool bAllowQcSyncEpisode = false);

/**
 * @brief 严格解码；未知/缺失/重复键、类型不符、项目不一致、策略字段越界一律失败。
 *
 * 该函数只校验单条记录的形状与冻结策略；证据字段与配置/登记绑定的跨记录一致性由门禁与
 * CAS 计划比较，以便返回可诊断的稳定漂移码。
 */
bool parseAiProjectActivationRecord(
    const std::string &strValue, const std::string &strExpectedProjectId,
    AiProjectActivationRecord &record, std::string &strMessage,
    AiProjectActivationPurpose ePurpose = AiProjectActivationPurpose::kAnnotation,
    bool bAllowQcEpisode = false, bool bAllowQcSyncEpisode = false);

/** @brief 规范 JSON 编码；记录不合法时返回空串。 */
std::string encodeAiProjectActivationRecord(
    const AiProjectActivationRecord &record,
    AiProjectActivationPurpose ePurpose = AiProjectActivationPurpose::kAnnotation,
    bool bAllowQcEpisode = false, bool bAllowQcSyncEpisode = false);

/** @brief 有界只读：键不存在 -> absent；超限/损坏 -> invalid；读取失败 -> storage error。 */
AiProjectActivationReadResult readAiProjectActivation(
    MetaState &meta, const std::string &strProjectId,
    AiProjectActivationPurpose ePurpose = AiProjectActivationPurpose::kAnnotation,
    bool bAllowQcEpisode = false, bool bAllowQcSyncEpisode = false);

/** @brief QC 记录是否为显式整段策略（window_us > 5 秒）。 */
bool aiProjectActivationQcIsEpisodePolicy(const AiProjectActivationRecord &record);

/** @brief QC 记录是否为三路同步整段策略（camera_keys 记录）；标注/短窗不适用。 */
bool aiProjectActivationQcIsSyncPolicy(const AiProjectActivationRecord &record);

/** @brief QC 记录允许的 segment 上限：三路同步 12，整段 4，短窗 3；标注不适用。 */
std::size_t aiProjectActivationQcMaxSegments(const AiProjectActivationRecord &record);

/**
 * @brief 精确纯门禁：比较当前配置、Worker 登记与新鲜证据。
 *
 * @param i64NowMs 可信服务端时间；非正数直接拒绝，避免无时钟证据被当作新鲜。
 * @note 只允许来自本模块激活记录；不读取全局 AI 特性门、旧测试门或隔离夹具。
 */
AiProjectActivationEvaluation evaluateProjectAiActivation(
    MetaState &meta, const std::string &strProjectId, std::int64_t i64NowMs,
    AiProjectActivationPurpose ePurpose = AiProjectActivationPurpose::kAnnotation,
    bool bAllowQcEpisode = false, bool bAllowQcSyncEpisode = false);

/**
 * @brief 纯 CAS 计划：当前原始字节 + 下一版记录 -> 规范键值。
 *
 * 不写 MetaState、不提交命令；失败时返回稳定码，调用方不得写任何键。
 */
AiProjectActivationWritePlan planAiProjectActivationWrite(
    const std::optional<std::string> &optCurrentRaw,
    const AiProjectActivationRecord &next, std::uint64_t u64ExpectedRevision,
    AiProjectActivationPurpose ePurpose = AiProjectActivationPurpose::kAnnotation,
    bool bAllowQcEpisode = false, bool bAllowQcSyncEpisode = false);

/**
 * @brief 纯撤销计划：把当前启用的精确记录 CAS 到 `enabled=false`。
 *
 * 撤销阻止新的外发许可，但不撤回已发出的请求；已停用记录再次撤销返回
 * `revoke_not_active`。本模块不提供同代际重新启用；重新批准必须由严格更大的新代际走
 * `planAiProjectActivationWrite`。
 */
AiProjectActivationWritePlan planAiProjectActivationRevoke(
    const std::optional<std::string> &optCurrentRaw, const std::string &strProjectId,
    std::uint64_t u64ExpectedRevision,
    AiProjectActivationPurpose ePurpose = AiProjectActivationPurpose::kAnnotation,
    bool bAllowQcEpisode = false, bool bAllowQcSyncEpisode = false);

/**
 * @brief 有界枚举全部激活记录（含停用与损坏项），供清理/审计使用。
 *
 * @param strAfterKey 排他游标；空表示从头。
 * @note 不读 Blob、不扫描任务；损坏项 `m_bValid=false` 仍出现在结果中。
 */
AiProjectActivationPage listAiProjectActivations(
    MetaState &meta, const std::string &strAfterKey, std::size_t nMaxEntries,
    AiProjectActivationPurpose ePurpose = AiProjectActivationPurpose::kAnnotation,
    bool bAllowQcEpisode = false, bool bAllowQcSyncEpisode = false);

}  // namespace ai
}  // namespace engine
}  // namespace sp
