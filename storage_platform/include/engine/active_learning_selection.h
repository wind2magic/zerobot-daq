#pragma once

/**
 * @file active_learning_selection.h
 * @brief 主动学习固定库存上的纯选择策略 `batch_round_robin_v1`。
 *
 * 边界（与 `docs/active-learning-design.md` §3 对齐）：
 *   - 本模块只消费**已由平台核验、归一化并固定时点**的库存/使用/隔离证据，
 *     不解析外部报告，不读取 HTTP/Raft/RocksDB，不写计划、预留或结果。
 *   - 输入不是公开请求结构；调用方必须在进入本模块前完成 schema、权限、文件
 *     可读性、成功/纯遥操作等语义核验。本模块不会从 `result=success`、
 *     `control_mode`、`snapshot_contains` 等自填布尔值推导事实。
 *   - 每个 episode 只使用输入中已固定的原始/派生版本；没有"取最新版本"逻辑。
 *     同一 episode 出现不同版本或矛盾身份时保守排除，而不是挑选一个。
 *   - 生成过程不修改输入，也不写入/升级预留。调用方传入的 reservation 只作为
 *     只读排除依据。
 */

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <unordered_set>
#include <vector>

namespace sp::engine {

/// 固定算法标识；输出与设计文档 §3.3 一致。
inline constexpr char kBatchRoundRobinPolicyId[] = "batch_round_robin_v1";

/// 选择结果的稳定理由码（供可读输出与测试使用，不随 UI 文案变化）。
inline constexpr char kBatchRoundRobinSelectionReason[] = "batch_round_robin";
inline constexpr char kApprovedUnusedReuseReason[] = "approved_unused_source_deduplicated";

/**
 * @brief 评审资格。
 *
 * `kPendingEvidence` 是默认值：缺少可核对依据时不进入自动名单。
 * 待标注候选只要求 `kEligibleAwaitingAnnotation`，**不要求**已有最终标注版本
 * 的 QC PASS；最终准入仍由既有 QC/审核流程决定。
 */
enum class ReviewEligibility {
    kPendingEvidence = 0,
    kEligibleAwaitingAnnotation,
    kApproved,
    kRejected,
    kInvalid,
};

/**
 * @brief 相对参考 DR02 检查点的实际训练使用状态。
 *
 * 只依据权威消费记录（含可追溯父运行/恢复历史）判定；`snapshot_contains`
 * 不参与判定。使用范围不完整且未出现在消费记录中时为 `kUnknown`，该状态不能
 * 进入待标注名单；消费命中在范围不完整时仍确定性判为 `kUsed`。
 */
enum class UsageStatus {
    kUsed = 0,
    kNotUsed,
    kUnknown,
};

/// 固定包/版本身份。版本与 episode 索引用 optional 表示"是否提供了固定值"。
struct FixedEvidenceIdentity {
    std::string m_strPackageId;
    std::optional<std::uint64_t> m_optVersion;
    std::string m_strManifestDigest;
    std::optional<std::uint64_t> m_optEpisodeIndex;

    bool operator==(const FixedEvidenceIdentity &) const = default;
};

/// 承载原始/派生身份、成功/控制来源与隔离检查的固定源证据引用。
struct SourceEvidenceRef {
    std::string m_strPath;
    std::string m_strSha256;

    bool operator==(const SourceEvidenceRef &) const = default;
};

/// 一个 episode 的原始/派生固定证据闭包。
struct EpisodeEvidence {
    FixedEvidenceIdentity m_original;
    FixedEvidenceIdentity m_derived;
    SourceEvidenceRef m_sourceEvidence;

    bool operator==(const EpisodeEvidence &) const = default;
};

/**
 * @brief 固定时点库存中的一条 episode 记录。
 *
 * 字段都由上游可信归一化填充。`m_optStartedAt` 是归一化后的源时间；缺省表示
 * 源时间未知，不能用文件 mtime 代替，故本策略保守排除该类记录。
 */
struct EpisodeRecord {
    std::string m_strEpisodeId;
    std::string m_strTaskId;
    std::string m_strSceneId;
    std::string m_strCollectionBatchId;
    std::string m_strSourceGroupId;
    std::optional<std::string> m_optStartedAt;
    EpisodeEvidence m_evidence;
    ReviewEligibility m_eReviewEligibility = ReviewEligibility::kPendingEvidence;
};

/// 固定库存的完整性声明；缺一即不能给出确定性名单或数量短缺结论。
struct InventoryEvidenceScope {
    /// 同一水位下的库存分页/扫描已完整读完。
    bool m_bInventoryScanComplete = false;
    /// val/test、诊断保留集及其同批次/同源派生片段的隔离检查已完成。
    /// 选择器还会独立复核 `ProtectedMembership` 三元组的完整性与库存一致性；
    /// 即使本标志为 true，保护声明不可解析时仍按隔离不完整失败关闭。
    bool m_bIsolationCheckComplete = false;
    /// 参考 DR02 检查点（含可追溯父运行/恢复来源）的实际 train 消费证据完整。
    bool m_bActualTrainUseScopeComplete = false;
};

/**
 * @brief 上游已解析的受保护 episode 三元组。
 *
 * 三个身份必须都已解析且非空。上游在声明 `m_bIsolationCheckComplete` 前，必须
 * 完成规范 source 别名/派生血缘解析，并枚举受保护评估数据集中的**每一个固定
 * 成员**。若上游只掌握整批/整源保护证据，必须解析出其中实际成员的三元组；
 * 无法解析时保持范围不完整，不能构造合成 tuple 或提前声明 scope complete。
 * 选择器不根据共享批次推断同源，也不会因为两个分组共享未受保护批次而冲突。
 */
struct ProtectedEpisodeTuple {
    std::string m_strEpisodeId;
    std::string m_strCollectionBatchId;
    std::string m_strSourceGroupId;

    bool operator==(const ProtectedEpisodeTuple &) const = default;
};

/**
 * @brief 受保护成员声明；只接受已解析的 episode 三元组。
 *
 * 不再接受独立的 batch/source hold 集合：它们可能只覆盖受保护关系的一半，
 * 让同源或同批次邻居从另一维度泄漏。选择器会把每个三元组展开到内部的
 * episode、batch、source 三个查找集合，防止任一维度遗漏。任一三元组身份
 * 缺失/为空、重复冲突或与固定库存中的同 ID 记录不一致时，隔离范围视为
 * 不完整并整体失败关闭。
 */
struct ProtectedMembership {
    std::vector<ProtectedEpisodeTuple> m_vecProtectedEpisodes;
};

/// 权威实际使用证据。`m_setSnapshotContainsEpisodeIds` 仅作诊断，绝不参与使用判定。
struct ActualUseEvidence {
    std::unordered_set<std::string> m_setConsumedEpisodeIds;
    std::unordered_set<std::string> m_setConsumedSourceGroupIds;
    std::unordered_set<std::string> m_setSnapshotContainsEpisodeIds;
};

/// 其他已确认计划占用的工作项；只读输入，本模块绝不新增预留。
struct ReservationIndex {
    std::unordered_set<std::string> m_setEpisodeIds;
    std::unordered_set<std::string> m_setSourceGroupIds;
};

/// 每个任务/场景分组独立的人工标注额度，类型为非负整数；0 是有效值。
struct AnnotationGroupRequest {
    std::string m_strTaskId;
    std::string m_strSceneId;
    std::uint64_t m_u64AnnotationQuota = 0;
};

/// 一次固定库存选择所需的全部可信输入。
struct ActiveLearningSelectionInput {
    std::vector<AnnotationGroupRequest> m_vecGroups;
    std::vector<EpisodeRecord> m_vecInventory;
    InventoryEvidenceScope m_scope;
    ProtectedMembership m_protected;
    ActualUseEvidence m_useEvidence;
    ReservationIndex m_reservations;
};

/// 分组结果状态。库存/隔离范围不完整时显式失败，不给出数量短缺。
enum class GroupStatus {
    kComplete = 0,
    kInventoryScopeIncomplete,
    /// 隔离标志缺失、或受保护三元组缺失/冲突/与库存不一致；不选中且无 shortfall。
    kIsolationScopeIncomplete,
    kBothScopesIncomplete,
    /// 正额度下实际使用范围不完整：可输出逐项 unknown 分类，但不声称数量短缺。
    kActualUseScopeIncomplete,
    kDuplicateGroupRequest,
    kInvalidGroupRequest,
};

/// 逐条分类：选中、复用建议、明确排除、或合格但未进入本次名单。
enum class SelectionDisposition {
    kNotEvaluated = 0,
    kSelected,
    kReuseRecommended,
    kExcluded,
    kNotSelected,
};

/// 稳定的排除/未选理由码。`kNone` 只用于选中或复用建议。
enum class ExclusionReason {
    kNone = 0,
    kInventoryScopeIncomplete,
    kIsolationScopeIncomplete,
    kBothScopesIncomplete,
    kDuplicateGroupRequest,
    kMissingEpisodeIdentity,
    kMissingTaskOrScene,
    kMissingCollectionBatch,
    kMissingSourceGroup,
    kMissingStartedAt,
    kMissingPinnedVersion,
    kMissingEvidenceIdentity,
    kMissingSourceEvidenceRef,
    kContradictoryEpisodeIdentity,
    kAmbiguousEpisodeVersion,
    kConflictingReviewEvidence,
    kCrossGroupSourceConflict,
    kProtectedMembership,
    kReserved,
    kPendingEvidence,
    kReviewRejected,
    kReviewInvalid,
    kApprovedNotReusable,
    kDuplicateRecord,
    kAlreadyUsed,
    kUsageUnknown,
    kReuseSourcePreferred,
    kReuseSourceDeduplicated,
    kSameSourceAlreadySelected,
    kQuotaExhausted,
};

/// 返回理由码的稳定可读字符串；未知枚举值返回 `unknown_reason`。
const char *exclusionReasonCode(ExclusionReason eReason);
/// 返回分组状态的稳定可读字符串；未知枚举值返回 `unknown_status`。
const char *groupStatusCode(GroupStatus eStatus);

/// 逐条保留的输入记录分类。`m_nRecordIndex` 指向输入 `m_vecInventory` 的下标。
struct SelectionItem {
    std::size_t m_nRecordIndex = 0;
    std::string m_strEpisodeId;
    std::string m_strCollectionBatchId;
    std::string m_strSourceGroupId;
    ReviewEligibility m_eReviewEligibility = ReviewEligibility::kPendingEvidence;
    UsageStatus m_eUsageStatus = UsageStatus::kUnknown;
    SelectionDisposition m_eDisposition = SelectionDisposition::kNotEvaluated;
    ExclusionReason m_eExclusionReason = ExclusionReason::kNone;
    std::optional<std::uint64_t> m_optSelectionRank;
    std::string m_strReason;
};

/// 标注名单中的一条；rank 从 1 开始，顺序由批次轮转确定。
struct SelectedEpisode {
    std::size_t m_nRecordIndex = 0;
    std::string m_strEpisodeId;
    std::string m_strCollectionBatchId;
    std::string m_strSourceGroupId;
    std::optional<std::string> m_optStartedAt;
    std::uint64_t m_u64SelectionRank = 0;
    std::string m_strReason;
    UsageStatus m_eUsageStatus = UsageStatus::kUnknown;
    ReviewEligibility m_eReviewEligibility = ReviewEligibility::kPendingEvidence;
};

/// 复用建议：已审核、权威证据确认未使用，且同源只保留一条。不占标注额度。
struct ReuseRecommendation {
    std::size_t m_nRecordIndex = 0;
    std::string m_strEpisodeId;
    std::string m_strCollectionBatchId;
    std::string m_strSourceGroupId;
    ReviewEligibility m_eReviewEligibility = ReviewEligibility::kApproved;
    UsageStatus m_eUsageStatus = UsageStatus::kNotUsed;
    std::string m_strReason;
};

/// 一个任务/场景分组的确定性选择结果。
struct AnnotationGroupSelection {
    std::string m_strTaskId;
    std::string m_strSceneId;
    std::uint64_t m_u64AnnotationQuota = 0;
    GroupStatus m_eStatus = GroupStatus::kComplete;
    std::vector<SelectedEpisode> m_vecSelected;
    std::vector<ReuseRecommendation> m_vecReuseRecommendations;
    std::vector<SelectionItem> m_vecItems;
    std::uint64_t m_u64SelectedCount = 0;
    /// 完整范围下固定为 `max(annotation_quota - selected_count, 0)`。库存/隔离
    /// 范围不完整、正额度下实际使用范围不完整或请求无效时为 nullopt，避免把未知
    /// 范围当成数量短缺；额度 0 仍显式返回 0。
    std::optional<std::uint64_t> m_optAnnotationShortfall;
};

/// 一次生成结果；调用方可将其作为草稿输入，本模块不写回/不预留。
struct ActiveLearningSelectionPlan {
    std::string m_strPolicyId = kBatchRoundRobinPolicyId;
    std::vector<AnnotationGroupSelection> m_vecGroups;
};

/**
 * @brief 在固定库存上执行 `batch_round_robin_v1`。
 *
 * 复杂度以 O(N log N) 的排序为主；轮转只推进每个批次的下标，不按额度分配数组。
 * 选中 episode 的顺序只由批次 ID、批次内归一化源时间、episode ID 决定，与输入
 * 记录排列顺序无关。输入不被修改，也不产生任何预留副作用。
 */
ActiveLearningSelectionPlan selectBatchRoundRobinV1(const ActiveLearningSelectionInput &input);

}  // namespace sp::engine
