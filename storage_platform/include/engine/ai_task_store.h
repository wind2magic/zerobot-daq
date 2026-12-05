#pragma once

/**
 * @file ai_task_store.h
 * @brief AI 模型辅助审核/标注任务的单次调用持久化原语（Pass-1，未接入公开服务）。
 *
 * 边界（docs/ai-annotation-qc-design.md §5–§9、§13）：
 *   - 只实现一个固定 Episode/单窗口的持久化任务、租约、单次 begin-call 授权与结构化结果
 *     引用；不实现 HTTP 路由、命令登记、apply 分支、Raft 接线、配置管理、Worker 协议或
 *     模型流量。公开服务在 cv27 门控、鉴权与 source pin 接入完成前不得调用本模块。
 *   - 所有键都落在 MetaState 的 meta CF，写入一律经同一次 `applyBatch`（WriteBatch）；读取
 *     经 `getGeneric`，不直接访问 RocksDB。写入失败只表示本节点未确认施加、持久效果未确认；
 *     调用方重试前先核对存量，模型 send 必须有本次 fresh authorized response。
 *   - 命令与状态类型严格有界：32 位小写十六进制 ID、64 位小写十六进制摘要、规范十进制
 *     episode_id，以及一个 `[start_us,end_us)` 窗口必须落在命令携带且已由调用方核验的
 *     Episode 时长内。窗口 ID 由固定 JCS 摘要前 32 位派生，不接受任意值。
 *   - 每个任务在 MVP 只有一次模型调用：`max_http_calls=1` 且 `max_attempts=1`。begin-call
 *     先持久化 call marker 并扣记预算，重放同 key/request_digest 只回放既有事实、不再授权；
 *     不存在退款。存储中不保存 bearer 令牌原文，只保存 lease 摘要；查询输出也不返回 lease
 *     摘要、请求正文或模型正文。
 *   - 结果与终态都校验项目、owner、未过期 lease 与当前 attempt；成功结果只持久化不可变
 *     包引用与摘要，并 pin 结果包；失败结果只保存有界错误码。终态历史为追加记录。
 *   - 本模块假定调用发生在 MetaState 的单一 apply 串行上下文中；不做跨进程并发控制。
 */

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "common/jsonutil.h"
#include "engine/metastate.h"

namespace sp::engine::ai {

class AiTaskStoreIo;

/** @brief AI 任务键族前缀；所有键均落在 meta CF。 */
inline constexpr char kAiTaskStorePrefix[] = "ai/";
/** @brief 单集元数据时长上限 24 小时；仅作服务端有界校验。 */
inline constexpr std::uint64_t kAiTaskStoreMaxEpisodeDurationUs = 24ULL * 60 * 60 * 1000000;
/** @brief 单窗口硬上限 60 秒；与设计 §4.2 的 `window_us=1..60` 秒一致。 */
inline constexpr std::uint64_t kAiTaskStoreMaxWindowDurationUs = 60ULL * 1000000;
/** @brief 租约上限 600 秒；命令携带 now/expiry，apply 不读时钟。 */
inline constexpr std::int64_t kAiTaskStoreMaxLeaseMs = 600000;
/** @brief MVP 固定一次 HTTP 调用、一次执行尝试。 */
inline constexpr std::uint64_t kAiTaskStoreMaxHttpCalls = 1;
inline constexpr std::uint64_t kAiTaskStoreMaxAttempts = 1;
/** @brief 单次历史读取上限；调用方必须显式给 1..100。 */
inline constexpr std::size_t kAiTaskStoreMaxHistoryPage = 100;
/** @brief 单个版本 pin 的有限引用集合上限。 */
inline constexpr std::size_t kAiTaskStoreMaxPinRefs = 32;
/** @brief 单个 QC 窗口冻结的标注 segment 上限。 */
inline constexpr std::size_t kAiTaskStoreMaxQcSegments = 200;
/** @brief pilot 任务默认到期时长；命令可携带同一 deadline 触发确定性过期。 */
inline constexpr std::int64_t kAiTaskStoreDefaultExpiresMs = 30LL * 60 * 1000;
/** @brief 成功结果短 TTL；默认长于任务期限，过期命令在 TTL 内只能返回 retained。 */
inline constexpr std::int64_t kAiTaskStoreResultRetainMs = 60LL * 60 * 1000;
/** @brief 到期候选单页行数硬上限；调用方不得请求无界扫描。 */
inline constexpr std::size_t kAiTaskExpireScanMaxRows = 256;
/** @brief 到期候选单页读取字节硬上限（键+值）；防单页把整项目物化到内存。 */
inline constexpr std::uint64_t kAiTaskExpireScanMaxBytes = 256ULL * 1024;

/** @brief QC 复核的冻结标注 segment；事件 ID 与窗口内绝对时间。 */
struct AiQcSegment {
    std::string m_strEventId;
    std::uint64_t m_u64StartUs = 0;
    std::uint64_t m_u64EndUs = 0;

    bool operator==(const AiQcSegment &) const = default;
};


enum class AiTaskKind {
    kAnnotationCandidate = 0,
    kQcAdvisory = 1,
};

enum class AiTaskState {
    kQueued = 0,
    kRunning = 1,
    kSucceeded = 2,
    kFailed = 3,
    kExpired = 4,
};

enum class AiWindowState {
    kPending = 0,
    kRunning = 1,
    kSucceeded = 2,
    kRetryable = 3,
    kInvalid = 4,
    kMissing = 5,
    kConflict = 6,
    kExpired = 7,
};

/** @brief 结果异常分类；MVP 不再发起第二次调用。 */
enum class AiWindowOutcome {
    kSucceeded = 0,
    kRetryable = 1,
    kInvalid = 2,
    kMissing = 3,
};

enum class AiTaskOutcome {
    kSucceeded = 0,
    kFailed = 1,
};

/**
 * @brief 持久化/业务结果分类。
 *
 * `kStorageFailure` 只表示本节点未确认成功，持久效果未确认；重试前先核对存量。其余
 * 拒绝按类型明确不产生写入。`failNextBatchForTest` 可证 prewrite 无写，但不模拟真实
 * I/O 故障或崩溃。
 */
enum class AiStoreStatus {
    kApplied = 0,
    kReplayed,
    kFound,
    kNotFound,
    kConflict,
    kInvalidRequest,
    kLeaseConflict,
    kLeaseExpired,
    kBudgetExhausted,
    kResultConflict,
    kStateConflict,
    kCapacityExceeded,
    kNotExpired,
    kResultRetained,
    kStorageFailure,
};

const char *aiTaskKindCode(AiTaskKind eKind);
const char *aiTaskStateCode(AiTaskState eState);
const char *aiWindowStateCode(AiWindowState eState);
const char *aiStoreStatusCode(AiStoreStatus eStatus);

/** @brief 服务端生成的 32 位小写十六进制 ID；本模块只校验，不生成。 */
bool isAiStoreId(const std::string &strValue);
/** @brief 规范小写 SHA-256 十六进制。 */
bool isAiStoreDigest(const std::string &strValue);

/** @brief 固定源包版本引用；三个字段都不可为空且摘要必须精确匹配。 */
struct AiSourceRef {
    std::string m_strPackageId;
    std::uint64_t m_u64Version = 0;
    std::string m_strManifestDigest;

    bool operator==(const AiSourceRef &) const = default;
};

/**
 * @brief 冻结执行描述符的模型 Profile 段（worker 闭键契约 ai_task_plan.py）。
 *
 * 只保存配置冻结值，不含密钥；`chat_token_field` 必须显式给出，R4 Chat 只允许
 * `max_tokens`（`chat_completions` + `https://api.r4.codes/v1`）。
 */
struct AiFrozenModelProfile {
    std::string m_strProtocol;
    std::string m_strOutputMode;
    std::string m_strBaseUrl;
    std::string m_strModel;
    std::string m_strExpectedResponseModel;
    std::uint64_t m_u64MaxOutputTokens = 0;
    std::optional<double> m_optTemperature;
    std::string m_strChatTokenField;

    bool operator==(const AiFrozenModelProfile &) const = default;
};

/** @brief 预览包/版本身份（与 source 分开：preview_source_version 可不同于 source.version）。 */
struct AiFrozenPreviewRef {
    std::string m_strPackageId;
    std::uint64_t m_u64Version = 0;
    std::string m_strManifestDigest;

    bool operator==(const AiFrozenPreviewRef &) const = default;
};

/** @brief 冻结的预览索引 Blob 身份。 */
struct AiFrozenPreviewIndexRef {
    std::string m_strBlobId;
    std::string m_strSha256;

    bool operator==(const AiFrozenPreviewIndexRef &) const = default;
};

/** @brief 单一冻结相机：camera_key 与预览包内的 MP4 Blob 身份。 */
struct AiFrozenCameraRef {
    std::string m_strCameraKey;
    std::string m_strPreviewBlobId;
    std::string m_strPreviewSha256;

    bool operator==(const AiFrozenCameraRef &) const = default;
};

/** @brief 三路同步整集 QC 的固定相机数；顺序即授权顺序与证据三元组顺序。 */
inline constexpr std::size_t kAiFrozenSyncCameraCount = 3;
/** @brief 同步证据清单最多帧数（20 组三元组）。 */
inline constexpr std::size_t kAiFrozenSyncEvidenceMaxFrames = 60;
/** @brief 同一三元组源时间与目标采样时间、以及两两之间的最大偏差（微秒）。 */
inline constexpr std::uint64_t kAiFrozenSyncMaxTimeSkewUs = 50000ULL;

/** @brief QC 窗口内一条完整语义 segment（kind/label/attrs 一起冻结）。 */
struct AiFrozenQcSegment {
    std::string m_strEventId;
    std::string m_strKind;      // interval | point
    std::string m_strLabelId;
    std::string m_strLabelName;
    std::uint64_t m_u64StartUs = 0;
    std::uint64_t m_u64EndUs = 0;
    std::optional<std::string> m_optArm;       // null | left | right | both
    std::optional<std::string> m_optObjectId;  // null | [A-Za-z0-9_.:-]{1,64}

    bool operator==(const AiFrozenQcSegment &) const = default;
};

/** @brief QC 任务的冻结标注工件引用。 */
struct AiFrozenQcAnnotation {
    std::string m_strPath;
    std::string m_strBlobId;
    std::string m_strSha256;

    bool operator==(const AiFrozenQcAnnotation &) const = default;
};

/**
 * @brief 与 worker `parse_execution_snapshot` 完全一致的冻结执行描述符。
 *
 * 这是任务创建时一次性冻结、随任务/窗口/pin 同批写入的规范对象；apply 只读 MetaState
 * 校验，不读 Blob/时钟。旧任务没有该字段（解码为 `std::nullopt`），不得重建或补造。
 */
struct AiFrozenExecutionDescriptor {
    std::string m_strTaskId;
    std::string m_strWindowId;
    AiTaskKind m_eKind = AiTaskKind::kAnnotationCandidate;
    std::string m_strEpisodeId;
    std::uint64_t m_u64StartUs = 0;
    std::uint64_t m_u64EndUs = 0;
    AiSourceRef m_source;
    AiFrozenPreviewRef m_preview;
    std::uint64_t m_u64PreviewSourceVersion = 0;
    AiFrozenPreviewIndexRef m_previewIndex;
    /**
     * @brief 旧单路相机；`m_vCameras` 非空（同步整集）时必须为空。
     */
    AiFrozenCameraRef m_camera;
    /**
     * @brief 三路同步整集相机；按授权顺序恰好三项，旧单路描述符保持为空。
     *
     * 编码时同步描述符用 `cameras` 数组替换旧 `camera` 对象，旧形状与摘要逐字节不变。
     */
    std::vector<AiFrozenCameraRef> m_vCameras;
    std::string m_strInputManifestDigest;
    std::string m_strWorkspaceRawDigest;
    AiFrozenModelProfile m_model;
    std::vector<std::string> m_vIntervalLabelIds;
    std::vector<std::string> m_vPointLabelIds;
    /// label_id → 显示名；按 id 升序、唯一、覆盖 interval∪point。
    std::vector<std::pair<std::string, std::string>> m_vLabelNames;
    std::vector<std::string> m_vArms;
    std::vector<AiFrozenQcSegment> m_vQcSegments;
    std::optional<AiFrozenQcAnnotation> m_optQcAnnotation;

    bool operator==(const AiFrozenExecutionDescriptor &) const = default;
};

/** @brief 规范（JCS）描述符对象；键集合与 worker 契约逐字一致。 */
Json aiFrozenDescriptorJson(const AiFrozenExecutionDescriptor &descriptor);
/** @brief 是否为三路同步整集描述符（`m_vCameras` 非空）。 */
bool aiFrozenDescriptorIsSync(const AiFrozenExecutionDescriptor &descriptor);
/** @brief 严格闭键解析；任何缺失/多余键、类型或语义越界都返回 false。 */
bool parseAiFrozenDescriptorJson(const Json &jsDescriptor,
                                 AiFrozenExecutionDescriptor &descriptor);
/** @brief 描述符语义校验（与解析共用同一套边界）；失败时给出稳定原因。 */
bool validateAiFrozenDescriptor(const AiFrozenExecutionDescriptor &descriptor,
                                std::string &strMessage);
/** @brief 规范对象摘要（SHA-256 of canonical JSON）。 */
std::string aiFrozenDescriptorDigest(const AiFrozenExecutionDescriptor &descriptor);

/** @brief 标注任务的不可变目标：正式基准可缺省，但两个基准字段必须同时为 null 或同时存在。 */
struct AiAnnotationTarget {
    std::optional<std::string> m_optBaseSubmissionId;
    std::optional<std::string> m_optBaseAnnotationDigest;
    std::uint64_t m_u64LabelRevision = 0;
};

/** @brief 已完成的规则 QC 包/版本、标注摘要与规则版本；均须存在。 */
struct AiQcRef {
    std::string m_strPackageId;
    std::uint64_t m_u64Version = 0;
    std::string m_strManifestDigest;
    std::string m_strAnnotationDigest;
    std::string m_strRulesVersion;
    /// 规则 QC 报告正文摘要；新任务由输入读取器冻结，旧记录可为空。
    std::string m_strReportSha256;

    AiQcRef() = default;
    AiQcRef(std::string strPackageId, std::uint64_t u64Version,
            std::string strManifestDigest, std::string strAnnotationDigest,
            std::string strRulesVersion, std::string strReportSha256 = std::string())
        : m_strPackageId(std::move(strPackageId)),
          m_u64Version(u64Version),
          m_strManifestDigest(std::move(strManifestDigest)),
          m_strAnnotationDigest(std::move(strAnnotationDigest)),
          m_strRulesVersion(std::move(strRulesVersion)),
          m_strReportSha256(std::move(strReportSha256)) {}

    bool operator==(const AiQcRef &) const = default;
};

/** @brief AI QC 任务的不可变目标：当前 submission/round 与规则 QC 报告指针。 */
struct AiQualityTarget {
    std::string m_strSubmissionId;
    std::string m_strAnnotationDigest;
    std::uint64_t m_u64Round = 0;
    AiQcRef m_qcRef;
};

/** @brief 按 kind 只使用一种 target；另一分支必须保持默认空值。 */
struct AiTargetCommand {
    AiTaskKind m_eKind = AiTaskKind::kAnnotationCandidate;
    AiAnnotationTarget m_annotation;
    AiQualityTarget m_quality;
};

/** @brief 创建任务命令；窗口 ID 必须等于 `aiWindowId(...)`。 */
struct AiTaskCreateCommand {
    std::string m_strProjectId;
    std::string m_strTaskId;
    std::string m_strWindowId;
    std::string m_strCreatedBy;
    std::int64_t m_i64CreatedAtMs = 0;
    AiTaskKind m_eKind = AiTaskKind::kAnnotationCandidate;
    AiSourceRef m_source;
    std::string m_strInputManifestDigest;
    /// 预览包/版本与 Manifest 摘要；用于 preview pin 与过期释放。旧任务可为空。
    std::string m_strPreviewPackageId;
    std::uint64_t m_u64PreviewVersion = 0;
    std::string m_strPreviewManifestDigest;
    std::string m_strEpisodeId;
    std::uint64_t m_u64EpisodeDurationUs = 0;
    std::uint64_t m_u64StartUs = 0;
    std::uint64_t m_u64EndUs = 0;
    AiTargetCommand m_target;
    std::string m_strModelProfileId;
    std::uint64_t m_u64ModelProfileRevision = 0;
    std::string m_strPromptId;
    std::uint64_t m_u64PromptRevision = 0;
    std::string m_strServiceConfigDigest;
    std::string m_strRequestParametersDigest;
    std::string m_strConsentDigest;
    /// QC 标注工件：冻结的 annotation Manifest 条目与正文摘要；标注任务为空。
    std::string m_strQcAnnotationBlobId;
    std::string m_strQcAnnotationPath;
    std::string m_strQcAnnotationSha256;
    /// QC 窗口内完整覆盖的冻结事件；标注任务为空。
    std::vector<AiQcSegment> m_vQcSegments;
    /**
     * @brief 可选冻结执行描述符；仅新版本创建命令携带。
     *
     * 缺省表示旧任务/cv27 创建路径：记录按 v1 形状落盘，不补造描述符。
     */
    std::optional<AiFrozenExecutionDescriptor> m_optFrozenDescriptor;
};

struct AiTaskCreateResult {
    AiStoreStatus m_eStatus = AiStoreStatus::kStorageFailure;
    std::string m_strCode;
    std::string m_strMessage;
    std::string m_strProjectId;
    std::string m_strTaskId;
    std::string m_strWindowId;
    std::uint64_t m_u64Revision = 0;
};

/** @brief 领取任务：生成新 attempt，持久化 owner、lease 摘要与到期时刻。 */
struct AiTaskClaimCommand {
    std::string m_strProjectId;
    std::string m_strTaskId;
    std::string m_strOwnerUserId;
    std::uint64_t m_u64ExpectedAttempt = 0;
    std::string m_strLeaseDigest;
    /// 领取时的精确 program 会话摘要；与 attempt 同批落盘，供范围读取/续期严格绑定。
    std::string m_strSessionDigest;
    std::int64_t m_i64LeaseExpiresMs = 0;
    std::int64_t m_i64NowMs = 0;
};

struct AiTaskClaimResult {
    AiStoreStatus m_eStatus = AiStoreStatus::kStorageFailure;
    std::string m_strCode;
    std::string m_strMessage;
    std::uint64_t m_u64Revision = 0;
    std::uint64_t m_u64Attempt = 0;
};

/**
 * @brief 单次模型调用授权命令。
 *
 * `call_key` 是 Worker 生成的 32hex，同时作为 call_id；`request_digest` 覆盖本次外部请求
 * 的规范化摘要。相同 key+digest 重放只回放既有授权事实，`m_bAuthorized=false`。
 */
struct AiWindowCallCommand {
    std::string m_strProjectId;
    std::string m_strTaskId;
    std::string m_strWindowId;
    std::string m_strOwnerUserId;
    std::uint64_t m_u64Attempt = 0;
    std::string m_strLeaseDigest;
    std::string m_strCallKey;
    std::string m_strRequestDigest;
    /// 可选的预发送证据清单摘要；新 begin-call apply 强制要求，store 兼容旧记录。
    std::string m_strEvidenceManifestDigest;
    /// 可选的规范 JSON Worker evidence_manifest 原文（不含 JPEG/原始请求）。
    std::string m_strEvidenceManifestJson;
    std::int64_t m_i64NowMs = 0;
};

struct AiWindowCallResult {
    AiStoreStatus m_eStatus = AiStoreStatus::kStorageFailure;
    std::string m_strCode;
    std::string m_strMessage;
    std::string m_strCallId;
    std::uint64_t m_u64CallNumber = 0;
    bool m_bAuthorized = false;
    std::uint64_t m_u64Revision = 0;
};

/** @brief 已校验结构化结果的不可变引用；不保存模型正文或原始 HTTP 响应。 */
struct AiResultRef {
    std::string m_strPackageId;
    std::uint64_t m_u64Version = 0;
    std::string m_strManifestDigest;
    std::string m_strResultDigest;

    bool operator==(const AiResultRef &) const = default;
};

struct AiWindowResultCommand {
    std::string m_strProjectId;
    std::string m_strTaskId;
    std::string m_strWindowId;
    std::string m_strOwnerUserId;
    std::uint64_t m_u64Attempt = 0;
    std::string m_strLeaseDigest;
    std::string m_strCallKey;
    std::int64_t m_i64NowMs = 0;
    AiWindowOutcome m_eOutcome = AiWindowOutcome::kInvalid;
    /// 成功结果必须回显 begin-call 已提交的请求摘要与证据清单摘要。
    std::string m_strRequestDigest;
    std::string m_strEvidenceManifestDigest;
    /// 仅 SUCCEEDED 必填且非 null；其它 outcome 必须为 null。
    /// 内联成功结果路径不使用该引用；旧包引用路径仅在 store 层兼容。
    std::optional<AiResultRef> m_optResult;
    /// 非 SUCCEEDED 必填且有界；SUCCEEDED 必须为空。
    std::string m_strErrorCode;
    /// SUCCEEDED 时由 C++ validator 生成的规范化 envelope（canonical JSON）。
    std::string m_strResultJson;
    std::string m_strResultDigest;
    /// SUCCEEDED 时稳定的 suggestion/finding 投影与 evidence locator。
    std::string m_strProjectionJson;
};

struct AiWindowSuccessResult {
    AiStoreStatus m_eStatus = AiStoreStatus::kStorageFailure;
    std::string m_strCode;
    std::string m_strMessage;
    std::uint64_t m_u64Revision = 0;
    AiTaskState m_eTaskState = AiTaskState::kQueued;
    std::string m_strResultDigest;
};

struct AiWindowStoredResult {
    std::string m_strProjectId;
    std::string m_strTaskId;
    std::string m_strWindowId;
    std::uint64_t m_u64Attempt = 0;
    std::string m_strCallId;
    std::string m_strRequestDigest;
    std::string m_strEvidenceDigest;
    std::string m_strResultDigest;
    Json m_jsResult = Json::object();
    Json m_jsProjection = Json::array();
};

struct AiWindowResultRead {
    bool m_bOk = false;
    bool m_bFound = false;
    std::string m_strCode;
    std::string m_strMessage;
    AiWindowStoredResult m_result;
};

/** @brief 已授权 call marker 的只读快照；含 begin-call 时提交的证据锚。 */
struct AiWindowCallSnapshot {
    std::string m_strProjectId;
    std::string m_strTaskId;
    std::string m_strWindowId;
    std::uint64_t m_u64Attempt = 0;
    std::string m_strCallKey;
    std::string m_strRequestDigest;
    std::string m_strEvidenceManifestDigest;
    std::string m_strEvidenceManifestJson;
};

struct AiWindowCallRead {
    bool m_bOk = false;
    bool m_bFound = false;
    std::string m_strCode;
    std::string m_strMessage;
    AiWindowCallSnapshot m_call;
};

struct AiWindowResultResult {
    AiStoreStatus m_eStatus = AiStoreStatus::kStorageFailure;
    std::string m_strCode;
    std::string m_strMessage;
    std::uint64_t m_u64Revision = 0;
    AiWindowState m_eWindowState = AiWindowState::kPending;
    std::optional<AiResultRef> m_optResult;
};

/** @brief 确定性过期/释放命令；deadline 必须等于任务创建时冻结的到期时刻。 */
struct AiTaskExpireCommand {
    std::string m_strProjectId;
    std::string m_strTaskId;
    std::uint64_t m_u64ExpectedRevision = 0;
    std::int64_t m_i64DeadlineMs = 0;
    std::int64_t m_i64NowMs = 0;
};

struct AiTaskExpireResult {
    AiStoreStatus m_eStatus = AiStoreStatus::kStorageFailure;
    std::string m_strCode;
    std::string m_strMessage;
    std::uint64_t m_u64Revision = 0;
    AiTaskState m_eTaskState = AiTaskState::kQueued;
    std::size_t m_nReleasedRefs = 0;
};

/**
 * @brief 到期候选扫描的单页请求；显式项目、显式时间，绝不读时钟。
 *
 * 只扫描 `ai/task/<seg(project)>/` 前缀；游标是上一页返回的 `m_strNextCursor`，排他续扫。
 * 行数与键值字节都受限，且不得超过取值为硬上限的常量。生产实现按 RocksDB Slice 长度在
 * 复制之前判定字节预算：首条记录本身超过预算时返回 `kByteLimitExceeded`、空页且不前进，
 * 不会为超预算记录分配/复制正文。生产清扫器应只对显式启用（或曾经启用）的项目逐页调用
 * 本接口，成功后另行提交 `expireAiTask`。
 */
struct AiTaskExpireScanRequest {
    std::string m_strProjectId;
    std::string m_strAfterKey;
    std::size_t m_nMaxRows = 64;
    std::uint64_t m_u64MaxBytes = kAiTaskExpireScanMaxBytes;
    std::int64_t m_i64NowMs = 0;
};

/** @brief 扫描结果状态；存储不可用与记录损坏都 fail-closed，不返回部分候选。 */
enum class AiTaskExpireScanStatus {
    kOk = 0,
    kInvalidRequest,
    kScanFailure,
    kCorruptRecord,
    /// 首条任务记录本身超过请求字节预算：空页、不前进；调用方必须提高预算或报告超限。
    kByteLimitExceeded,
};

const char *aiTaskExpireScanStatusCode(AiTaskExpireScanStatus eStatus);

struct AiTaskExpireScanResult {
    AiTaskExpireScanStatus m_eStatus = AiTaskExpireScanStatus::kScanFailure;
    std::string m_strCode;
    std::string m_strMessage;
    /**
     * @brief 仅含可由既有 `expireAiTask` 直接复核的候选。
     *
     * `m_u64ExpectedRevision` / `m_i64DeadlineMs` 精确取自扫描到的任务记录，`m_i64NowMs`
     * 回显请求值；本接口不写任何键、不释放 pin、不推进状态。
     */
    std::vector<AiTaskExpireCommand> m_vCandidates;
    /// 已检查到的最后一条键；下一页原样作为 `m_strAfterKey`，空表示从头。
    std::string m_strNextCursor;
    bool m_bHasMore = false;
    /// 本页实际复制/检查的键值字节数（严格模式下不超过请求预算）。
    std::uint64_t m_u64BytesRead = 0;
};

/** @brief 项目任务键前缀：`ai/task/<seg(project)>/`；不跨项目扫描。 */
std::string aiTaskProjectPrefix(const std::string &strProjectId);

/**
 * @brief 只读、有界、可分页地找出已到冻结期限的 AI 任务候选。
 *
 * 语义与 `expireAiTask` 的权威门槛一致，并在候选选择侧额外避免抢占活跃租约：
 *   - QUEUED / FAILED：`now_ms >= expires_at_ms`；
 *   - RUNNING：`now_ms >= expires_at_ms` 且 `now_ms >= lease_expires_ms`；
 *   - SUCCEEDED：`now_ms >= expires_at_ms` 且 `now_ms >= retain_until_ms`；
 *   - EXPIRED：跳过；其它状态或无法严格解码/键值身份不一致：整页 fail-closed。
 *
 * 只返回精确的 `AiTaskExpireCommand`，不修改任务、不调度；调用方必须用既有 `expireAiTask`
 * 做 CAS 复核（revision 或 deadline 变化即冲突）。扫描失败、页内任一记录损坏或首条记录
 * 本身超过字节预算时不返回任何候选，并保持游标不变。
 */
AiTaskExpireScanResult scanAiTaskExpireCandidates(AiTaskStoreIo &io,
                                                  const AiTaskExpireScanRequest &request);

/** @brief 只读 AI pin 检查；存储错误必须 fail-closed。 */
enum class AiVersionPinStatus {
    kNotPinned = 0,
    kPinned,
    kStorageFailure,
};

struct AiVersionPinResult {
    AiVersionPinStatus m_eStatus = AiVersionPinStatus::kStorageFailure;
    std::string m_strCode;
    std::string m_strMessage;
    std::string m_strHolder;
};

/** @brief 终态命令；只允许在窗口已到终态后提交，SUCCEEDED 要求窗口成功。 */
struct AiTaskFinalizeCommand {
    std::string m_strProjectId;
    std::string m_strTaskId;
    std::string m_strOwnerUserId;
    std::uint64_t m_u64Attempt = 0;
    std::string m_strLeaseDigest;
    std::int64_t m_i64NowMs = 0;
    AiTaskOutcome m_eOutcome = AiTaskOutcome::kFailed;
};

struct AiTaskFinalizeResult {
    AiStoreStatus m_eStatus = AiStoreStatus::kStorageFailure;
    std::string m_strCode;
    std::string m_strMessage;
    std::uint64_t m_u64Revision = 0;
    AiTaskState m_eTaskState = AiTaskState::kQueued;
};

/** @brief 查询用任务快照；**不包含** lease 摘要、call marker 或任何请求/模型正文。 */
struct AiTaskSnapshot {
    std::string m_strProjectId;
    std::string m_strTaskId;
    std::string m_strWindowId;
    AiTaskKind m_eKind = AiTaskKind::kAnnotationCandidate;
    AiTaskState m_eState = AiTaskState::kQueued;
    AiSourceRef m_source;
    std::string m_strInputManifestDigest;
    /// 预览包/版本与 Manifest 摘要；用于 preview pin 与过期释放。旧任务可为空。
    std::string m_strPreviewPackageId;
    std::uint64_t m_u64PreviewVersion = 0;
    std::string m_strPreviewManifestDigest;
    std::string m_strEpisodeId;
    std::uint64_t m_u64StartUs = 0;
    std::uint64_t m_u64EndUs = 0;
    AiTargetCommand m_target;
    std::string m_strModelProfileId;
    std::uint64_t m_u64ModelProfileRevision = 0;
    std::string m_strPromptId;
    std::uint64_t m_u64PromptRevision = 0;
    std::string m_strServiceConfigDigest;
    std::string m_strRequestParametersDigest;
    std::string m_strConsentDigest;
    /// QC 标注工件与冻结 segment；标注任务为空。
    std::string m_strQcAnnotationBlobId;
    std::string m_strQcAnnotationPath;
    std::string m_strQcAnnotationSha256;
    std::vector<AiQcSegment> m_vQcSegments;
    std::string m_strCreatedBy;
    std::int64_t m_i64CreatedAtMs = 0;
    std::uint64_t m_u64Attempt = 0;
    std::uint64_t m_u64MaxAttempts = 0;
    std::uint64_t m_u64CallsUsed = 0;
    std::uint64_t m_u64MaxHttpCalls = 0;
    std::string m_strOwnerUserId;
    bool m_bHasStartedAt = false;
    std::int64_t m_i64StartedAtMs = 0;
    bool m_bHasCompletedAt = false;
    std::int64_t m_i64CompletedAtMs = 0;
    std::uint64_t m_u64Revision = 0;
    std::uint64_t m_u64HistorySeq = 0;
    /// 任务到期与成功结果短保留期限；apply 只比较命令携带的 deadline。
    std::int64_t m_i64ExpiresAtMs = 0;
    std::int64_t m_i64RetainUntilMs = 0;
    /// 冻结执行描述符；旧记录为 nullopt，读取时不重建。
    std::optional<AiFrozenExecutionDescriptor> m_optFrozenDescriptor;
};

struct AiTaskReadResult {
    bool m_bOk = false;
    bool m_bFound = false;
    std::string m_strCode;
    std::string m_strMessage;
    AiTaskSnapshot m_task;
};

/** @brief 查询用窗口快照；成功结果只含不可变引用/摘要，不含模型正文。 */
struct AiWindowSnapshot {
    std::string m_strProjectId;
    std::string m_strTaskId;
    std::string m_strWindowId;
    std::string m_strEpisodeId;
    std::uint64_t m_u64StartUs = 0;
    std::uint64_t m_u64EndUs = 0;
    AiWindowState m_eState = AiWindowState::kPending;
    std::uint64_t m_u64Attempt = 0;
    std::string m_strCallId;
    std::optional<AiResultRef> m_optResult;
    std::string m_strResultDigest;
    std::string m_strErrorCode;
    std::uint64_t m_u64Revision = 0;
};

struct AiWindowReadResult {
    bool m_bOk = false;
    bool m_bFound = false;
    std::string m_strCode;
    std::string m_strMessage;
    AiWindowSnapshot m_window;
};

/** @brief 版本 pin 的有限引用；kind 只允许 task/result。 */
struct AiPinRef {
    std::string m_strKind;
    std::string m_strTaskId;
    std::string m_strWindowId;

    bool operator==(const AiPinRef &) const = default;
};

struct AiPinRecord {
    std::string m_strProjectId;
    std::string m_strPackageId;
    std::uint64_t m_u64Version = 0;
    std::vector<AiPinRef> m_vRefs;
};

struct AiPinReadResult {
    bool m_bOk = false;
    bool m_bFound = false;
    std::string m_strCode;
    std::string m_strMessage;
    AiPinRecord m_pin;
};

/** @brief 追加历史条目；只含身份、状态、摘要与有界错误码。 */
struct AiHistoryEntry {
    std::uint64_t m_u64Seq = 0;
    std::string m_strEvent;
    std::uint64_t m_u64Revision = 0;
    std::int64_t m_i64AtMs = 0;
    std::uint64_t m_u64Attempt = 0;
    std::string m_strWindowId;
    std::string m_strCallId;
    std::string m_strState;
    std::string m_strErrorCode;
    std::string m_strResultDigest;
};

struct AiHistoryReadResult {
    bool m_bOk = false;
    bool m_bTruncated = false;
    std::string m_strCode;
    std::string m_strMessage;
    std::vector<AiHistoryEntry> m_vEntries;
};

/** @brief 单键读取结果；`m_bOk=false` 表示读取失败，而不是不存在。 */
struct AiTaskStoreRead {
    bool m_bOk = false;
    bool m_bFound = false;
    std::string m_strValue;
};

/** @brief 有界前缀扫描的一个键值对。 */
struct AiTaskStoreScanEntry {
    std::string m_strKey;
    std::string m_strValue;
};

/**
 * @brief 有界前缀扫描的一页。
 *
 * `m_bOk=false` 表示读取失败（结果不完整）；`m_bTruncated=true` 表示达到行数上限且前缀
 * 后面还有键。生产实现必须把迭代器错误映射为 `m_bOk=false`，绝不能当成"扫完了"。
 */
struct AiTaskStoreScanPage {
    std::vector<AiTaskStoreScanEntry> m_vEntries;
    bool m_bOk = false;
    bool m_bTruncated = false;
    /// 严格字节模式下首条记录本身超过预算：空页、游标不前进、不是 EOF。
    bool m_bOversizedFirst = false;
    std::uint64_t m_u64BytesRead = 0;
};

/**
 * @brief 存储缝：生产实现落到 MetaState，测试可注入失败与内存状态。
 *
 * `read` 只读单键；`writeBatch` 必须整批原子施加。返回 false 表示本节点不确认成功，
 * 持久效果未确认；调用方应先核对存量。模型 send 必须依赖本次 fresh authorized response。
 */
class AiTaskStoreIo {
public:
    virtual ~AiTaskStoreIo() = default;
    virtual AiTaskStoreRead read(const std::string &strKey) = 0;
    virtual bool writeBatch(const std::vector<MetaState::RawWrite> &vWrites) = 0;
    /**
     * @brief 有界前缀扫描；`strAfterKey` 为排他续扫游标。
     *
     * `bStrictByteBound=true` 时必须在复制键值之前用切片长度判定预算；首条记录本身超预算
     * 必须返回空页 + `m_bOversizedFirst=true`，游标不前进，绝不能当成 EOF 或接受该记录。
     * 默认实现 fail-closed（`m_bOk=false`），避免未实现扫描的测试存储缝被误当成"没有
     * 候选"。生产实现必须传播迭代器错误，不得把失败当成空页。
     */
    virtual AiTaskStoreScanPage scanPrefixFrom(const std::string &strPrefix,
                                               const std::string &strAfterKey,
                                               std::size_t nMaxEntries,
                                               std::uint64_t u64MaxBytes,
                                               bool bStrictByteBound);
};

/** @brief `AiTaskStoreIo` 的 MetaState 适配；读取用 getGeneric，写入用 applyBatch。 */
class MetaStateAiTaskStoreIo final : public AiTaskStoreIo {
public:
    explicit MetaStateAiTaskStoreIo(MetaState &meta);

    AiTaskStoreRead read(const std::string &strKey) override;
    bool writeBatch(const std::vector<MetaState::RawWrite> &vWrites) override;
    AiTaskStoreScanPage scanPrefixFrom(const std::string &strPrefix,
                                       const std::string &strAfterKey,
                                       std::size_t nMaxEntries,
                                       std::uint64_t u64MaxBytes,
                                       bool bStrictByteBound) override;

private:
    MetaState &m_meta;
};

/**
 * @brief 固定 JCS 摘要把任务/Episode/区间绑成窗口 ID 的前 32 个十六进制字符。
 *
 * 创建时服务端复算；命令里的 window_id 必须与返回值逐字节相同。
 */
std::string aiWindowId(const std::string &strTaskId, const std::string &strEpisodeId,
                       std::uint64_t u64StartUs, std::uint64_t u64EndUs);

/**
 * @brief 由（project, Idempotency-Key）确定性派生任务 ID。
 *
 * 同 key 同正文重放得到同一任务并走 store 重放/冲突；同 key 异正文不会被当成新任务。
 */
std::string aiTaskCreateId(const std::string &strProjectId,
                           const std::string &strActorUserId,
                           const std::string &strIdempotencyKey);

/** @brief 幂等回执键：`ai/receipt/<seg(project)>/<seg(task)>`。 */
std::string aiTaskReceiptKey(const std::string &strProjectId,
                             const std::string &strTaskId);

/** @brief 规范化 modalities：仅 action/image/state/text，1..4 个、排序去重后返回。 */
bool aiNormalizeModalities(const Json &jsModalities, std::vector<std::string> &vOut);

/** @brief 外发同意摘要：绑定 actor/project/config/source/episode/window/kind/modalities。 */
std::string aiTaskConsentDigest(const std::string &strProjectId, const std::string &strActor,
                                std::uint64_t u64ConfigRevision,
                                const std::string &strConfigDigest,
                                const AiSourceRef &source, std::uint64_t u64EpisodeIndex,
                                std::uint64_t u64StartUs, std::uint64_t u64EndUs,
                                AiTaskKind eKind,
                                const std::vector<std::string> &vModalities);

/** @brief 创建意图指纹：用于幂等回执的精确重放/冲突判定。 */
std::string aiTaskIntentFingerprint(
    const std::string &strProjectId, const std::string &strActor,
    const std::string &strTaskId, const std::string &strWindowId, AiTaskKind eKind,
    const AiSourceRef &source, std::uint64_t u64EpisodeIndex, std::uint64_t u64StartUs,
    std::uint64_t u64EndUs, const std::string &strInputDigest,
    std::uint64_t u64ConfigRevision, const std::string &strConfigDigest,
    const std::string &strConsentDigest, const std::vector<std::string> &vModalities);

/** @brief 源引用与 target 的 JSON 编解码；供 apply 命令与测试共用。 */
Json aiSourceRefJson(const AiSourceRef &source);
bool parseAiSourceRefJson(const Json &jsSource, AiSourceRef &source);
Json aiTargetCommandJson(const AiTargetCommand &target);
bool parseAiTargetCommandJson(const Json &jsTarget, AiTargetCommand &target);

/** @brief 原子创建 task、window、source pin 与首条历史；同身份重放不写盘。 */
AiTaskCreateResult createAiTask(
    AiTaskStoreIo &io, const AiTaskCreateCommand &command,
    const std::vector<MetaState::RawWrite> &vExtraWrites = {});

/** @brief 原子领取任务：task + attempt 记录 + 历史，一次 WriteBatch。 */
AiTaskClaimResult claimAiTask(AiTaskStoreIo &io, const AiTaskClaimCommand &command);

/** @brief 单次 begin-call 授权与预算扣记；同 key+digest 重放不再授权。 */
AiWindowCallResult beginAiWindowCall(AiTaskStoreIo &io, const AiWindowCallCommand &command);

/** @brief 记录一次已校验窗口结果；成功结果同时 pin 结果包。 */
AiWindowResultResult recordAiWindowResult(AiTaskStoreIo &io,
                                          const AiWindowResultCommand &command);
/** @brief 成功结果 + window/task/history 同一 WriteBatch 终结。 */
AiWindowSuccessResult recordAiWindowSuccessAndFinalize(
    AiTaskStoreIo &io, const AiWindowResultCommand &command);
/** @brief 读取单窗口成功结果；不存在/损坏/存储失败区分。 */
AiWindowResultRead getAiWindowResult(AiTaskStoreIo &io, const std::string &strProjectId,
                                     const std::string &strTaskId,
                                     const std::string &strWindowId);
/** @brief 读取已授权 call marker（含证据锚）；不存在/损坏/存储失败区分。 */
AiWindowCallRead getAiWindowCall(AiTaskStoreIo &io, const std::string &strProjectId,
                                 const std::string &strTaskId,
                                 const std::string &strCallKey);
/** @brief 成功结果键：`ai/result/<seg(project)>/<seg(task)>/<seg(window)>`。 */
std::string aiWindowResultKey(const std::string &strProjectId,
                              const std::string &strTaskId,
                              const std::string &strWindowId);

/** @brief 在窗口终态后提交任务终态；同终态重放不重复写历史。 */
AiTaskFinalizeResult finalizeAiTask(AiTaskStoreIo &io,
                                    const AiTaskFinalizeCommand &command);

/** @brief 确定性过期：任务/窗口/历史/tombstone/全部 pin 释放同一 WriteBatch。 */
AiTaskExpireResult expireAiTask(AiTaskStoreIo &io, const AiTaskExpireCommand &command);

/** @brief 只读检查某一 (project,package,version) 是否仍被 AI pin 引用。 */
AiVersionPinResult checkAiVersionPinned(MetaState &meta, const std::string &strProjectId,
                                        const std::string &strPackageId,
                                        std::uint64_t u64Version);

/** @brief tombstone 键：`ai/tombstone/<seg(project)>/<seg(task)>`。 */
std::string aiTaskTombstoneKey(const std::string &strProjectId, const std::string &strTaskId);

/**
 * @brief 任务级租约绑定的只读复核（供隔离执行/受范围 Blob 读取使用）。
 *
 * 只读 MetaState：要求任务存在、owner/attempt/lease 摘要精确匹配、lease 未过期；可选要求
 * RUNNING 状态。成功返回快照（含冻结描述符），调用方据此限定可读 Blob 集合。
 */
struct AiTaskLeaseReadResult {
    AiStoreStatus m_eStatus = AiStoreStatus::kStorageFailure;
    std::string m_strCode;
    std::string m_strMessage;
    AiTaskSnapshot m_task;
};

AiTaskLeaseReadResult checkAiTaskLease(AiTaskStoreIo &io, const std::string &strProjectId,
                                       const std::string &strTaskId,
                                       const std::string &strOwnerUserId,
                                       const std::string &strLeaseDigest,
                                       const std::string &strSessionDigest,
                                       std::int64_t i64NowMs, bool bRequireRunning);

AiTaskReadResult getAiTask(AiTaskStoreIo &io, const std::string &strProjectId,
                           const std::string &strTaskId);
AiWindowReadResult getAiWindow(AiTaskStoreIo &io, const std::string &strProjectId,
                               const std::string &strTaskId, const std::string &strWindowId);
AiPinReadResult getAiPin(AiTaskStoreIo &io, const std::string &strProjectId,
                         const std::string &strPackageId, std::uint64_t u64Version);

/** @brief 从 `u64AfterSeq` 之后读取连续历史，最多 `nLimit` 条；缺失即视为列表结束。 */
AiHistoryReadResult listAiTaskHistory(AiTaskStoreIo &io, const std::string &strProjectId,
                                      const std::string &strTaskId, std::uint64_t u64AfterSeq,
                                      std::size_t nLimit);

}  // namespace sp::engine::ai
