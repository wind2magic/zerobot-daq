/**
 * @file active_learning_selection.cpp
 * @brief `batch_round_robin_v1` 的确定性选择实现。
 *
 * 约束：
 *   - 只处理输入中的固定身份；不读取文件、时钟、配置或环境。
 *   - 任何缺失、矛盾、歧义或范围不完整都显式输出，绝不静默换候选或放宽资格。
 *   - 选中/复用都按稳定键（批次、源时间、episode、输入下标）排序；轮转不按额度
 *     分配数组，批次内游标只前进一次。
 */

#include "engine/active_learning_selection.h"

#include <algorithm>
#include <map>
#include <set>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace sp::engine {
namespace {

constexpr std::size_t kNoIndex = static_cast<std::size_t>(-1);

using GroupKey = std::pair<std::string, std::string>;

bool hasText(const std::string &strValue) { return !strValue.empty(); }

bool sameCoreIdentity(const EpisodeRecord &left, const EpisodeRecord &right) {
    return left.m_strTaskId == right.m_strTaskId && left.m_strSceneId == right.m_strSceneId &&
           left.m_strCollectionBatchId == right.m_strCollectionBatchId &&
           left.m_strSourceGroupId == right.m_strSourceGroupId &&
           left.m_optStartedAt == right.m_optStartedAt;
}

bool sameRecord(const EpisodeRecord &left, const EpisodeRecord &right) {
    return left.m_strEpisodeId == right.m_strEpisodeId && sameCoreIdentity(left, right) &&
           left.m_evidence == right.m_evidence &&
           left.m_eReviewEligibility == right.m_eReviewEligibility;
}

bool hasFixedIdentity(const FixedEvidenceIdentity &refIdentity) {
    return hasText(refIdentity.m_strPackageId) && hasText(refIdentity.m_strManifestDigest);
}

bool hasSourceEvidence(const SourceEvidenceRef &refEvidence) {
    return hasText(refEvidence.m_strPath) && hasText(refEvidence.m_strSha256);
}

// 原始与派生包都必须固定版本（§3.2）；两边的版本还参与同 episode 歧义比对。
ExclusionReason missingEvidenceReason(const EpisodeRecord &record) {
    const FixedEvidenceIdentity &original = record.m_evidence.m_original;
    const FixedEvidenceIdentity &derived = record.m_evidence.m_derived;
    if (!hasFixedIdentity(original) || !hasFixedIdentity(derived)) {
        return ExclusionReason::kMissingEvidenceIdentity;
    }
    if (!original.m_optVersion.has_value() || !derived.m_optVersion.has_value()) {
        return ExclusionReason::kMissingPinnedVersion;
    }
    if (!derived.m_optEpisodeIndex.has_value()) {
        return ExclusionReason::kMissingEvidenceIdentity;
    }
    if (!hasSourceEvidence(record.m_evidence.m_sourceEvidence)) {
        return ExclusionReason::kMissingSourceEvidenceRef;
    }
    return ExclusionReason::kNone;
}

ExclusionReason intrinsicExclusion(const EpisodeRecord &record) {
    if (!hasText(record.m_strEpisodeId)) {
        return ExclusionReason::kMissingEpisodeIdentity;
    }
    if (!hasText(record.m_strTaskId) || !hasText(record.m_strSceneId)) {
        return ExclusionReason::kMissingTaskOrScene;
    }
    if (!hasText(record.m_strCollectionBatchId)) {
        return ExclusionReason::kMissingCollectionBatch;
    }
    if (!hasText(record.m_strSourceGroupId)) {
        return ExclusionReason::kMissingSourceGroup;
    }
    if (!record.m_optStartedAt.has_value() || !hasText(*record.m_optStartedAt)) {
        return ExclusionReason::kMissingStartedAt;
    }
    return missingEvidenceReason(record);
}

struct ResolvedProtection {
    bool m_bComplete = true;
    std::unordered_set<std::string> m_setEpisodeIds;
    std::unordered_set<std::string> m_setSourceGroupIds;
    std::unordered_set<std::string> m_setCollectionBatchIds;
};

bool isProtected(const EpisodeRecord &record, const ResolvedProtection &protection) {
    return (hasText(record.m_strEpisodeId) &&
            protection.m_setEpisodeIds.contains(record.m_strEpisodeId)) ||
           (hasText(record.m_strSourceGroupId) &&
            protection.m_setSourceGroupIds.contains(record.m_strSourceGroupId)) ||
           (hasText(record.m_strCollectionBatchId) &&
            protection.m_setCollectionBatchIds.contains(record.m_strCollectionBatchId));
}

// 把上游已解析的 protected episode 三元组展开到 episode/batch/source 三个集合，
// 并独立核对冻结库存中的同 ID 记录。任何不可解析或与库存不一致都使隔离范围
// 不完整；这里不把共享 batch 猜成共享 source。
ResolvedProtection resolveProtection(const ProtectedMembership &protectedMembership,
                                     const std::vector<EpisodeRecord> &inventory) {
    ResolvedProtection resolved;
    std::map<std::string, ProtectedEpisodeTuple> mapEpisodeToTuple;
    for (const ProtectedEpisodeTuple &tuple : protectedMembership.m_vecProtectedEpisodes) {
        if (!hasText(tuple.m_strEpisodeId) || !hasText(tuple.m_strCollectionBatchId) ||
            !hasText(tuple.m_strSourceGroupId)) {
            resolved.m_bComplete = false;
            continue;
        }
        const auto [iterTuple, bInserted] = mapEpisodeToTuple.emplace(tuple.m_strEpisodeId, tuple);
        if (!bInserted) {
            if (!(iterTuple->second == tuple)) {
                // 同一 episode 的重复保护元组给出不同批次/同源身份：待核对。
                resolved.m_bComplete = false;
            }
            continue;
        }
        resolved.m_setEpisodeIds.insert(tuple.m_strEpisodeId);
        resolved.m_setCollectionBatchIds.insert(tuple.m_strCollectionBatchId);
        resolved.m_setSourceGroupIds.insert(tuple.m_strSourceGroupId);
    }

    std::map<std::string, std::vector<std::size_t>> mapEpisodeToInventory;
    for (std::size_t nIndex = 0; nIndex < inventory.size(); ++nIndex) {
        const EpisodeRecord &record = inventory[nIndex];
        if (hasText(record.m_strEpisodeId)) {
            mapEpisodeToInventory[record.m_strEpisodeId].push_back(nIndex);
        }
    }
    for (const auto &[strEpisodeId, tuple] : mapEpisodeToTuple) {
        const auto iterInventory = mapEpisodeToInventory.find(strEpisodeId);
        if (iterInventory == mapEpisodeToInventory.end()) {
            // 上游已完整解析但当前库存没有该 episode：允许作为整批/整源保护声明。
            continue;
        }
        for (const std::size_t nIndex : iterInventory->second) {
            const EpisodeRecord &record = inventory[nIndex];
            if (record.m_strCollectionBatchId != tuple.m_strCollectionBatchId ||
                record.m_strSourceGroupId != tuple.m_strSourceGroupId) {
                resolved.m_bComplete = false;
            }
        }
    }

    return resolved;
}

bool isReserved(const EpisodeRecord &record, const ReservationIndex &reservations) {
    return (hasText(record.m_strEpisodeId) &&
            reservations.m_setEpisodeIds.contains(record.m_strEpisodeId)) ||
           (hasText(record.m_strSourceGroupId) &&
            reservations.m_setSourceGroupIds.contains(record.m_strSourceGroupId));
}

// 权威消费记录是唯一 used 依据；snapshot 成员集合不参与。范围不完整时，未命中
// 的 episode 只能是 unknown，而不是 not_used。
UsageStatus deriveUsageStatus(const EpisodeRecord &record, const InventoryEvidenceScope &scope,
                              const ActualUseEvidence &useEvidence) {
    if (hasText(record.m_strEpisodeId) &&
        useEvidence.m_setConsumedEpisodeIds.contains(record.m_strEpisodeId)) {
        return UsageStatus::kUsed;
    }
    if (hasText(record.m_strSourceGroupId) &&
        useEvidence.m_setConsumedSourceGroupIds.contains(record.m_strSourceGroupId)) {
        return UsageStatus::kUsed;
    }
    if (scope.m_bActualTrainUseScopeComplete) {
        return UsageStatus::kNotUsed;
    }
    return UsageStatus::kUnknown;
}

struct GlobalAnalysis {
    std::vector<ExclusionReason> m_vecConflictReason;
    std::vector<std::size_t> m_vecDuplicateOf;
};

GlobalAnalysis analyzeInventory(const std::vector<EpisodeRecord> &inventory) {
    const std::size_t nSize = inventory.size();
    GlobalAnalysis analysis;
    analysis.m_vecConflictReason.assign(nSize, ExclusionReason::kNone);
    analysis.m_vecDuplicateOf.assign(nSize, kNoIndex);

    std::map<std::string, std::vector<std::size_t>> mapEpisodeToIndices;
    for (std::size_t nIndex = 0; nIndex < nSize; ++nIndex) {
        if (hasText(inventory[nIndex].m_strEpisodeId)) {
            mapEpisodeToIndices[inventory[nIndex].m_strEpisodeId].push_back(nIndex);
        }
    }

    for (const auto &[strEpisodeId, vecIndices] : mapEpisodeToIndices) {
        (void)strEpisodeId;
        if (vecIndices.size() <= 1) {
            continue;
        }
        const EpisodeRecord &recordFirst = inventory[vecIndices.front()];
        const bool bAllSame =
            std::all_of(vecIndices.begin() + 1, vecIndices.end(), [&](std::size_t nIndex) {
                return sameRecord(recordFirst, inventory[nIndex]);
            });
        if (bAllSame) {
            const std::size_t nCanonical =
                *std::min_element(vecIndices.begin(), vecIndices.end());
            for (const std::size_t nIndex : vecIndices) {
                if (nIndex != nCanonical) {
                    analysis.m_vecDuplicateOf[nIndex] = nCanonical;
                }
            }
            continue;
        }
        const bool bAllCoreSame =
            std::all_of(vecIndices.begin() + 1, vecIndices.end(), [&](std::size_t nIndex) {
                return sameCoreIdentity(recordFirst, inventory[nIndex]);
            });
        const bool bAllEvidenceSame =
            std::all_of(vecIndices.begin() + 1, vecIndices.end(), [&](std::size_t nIndex) {
                return recordFirst.m_evidence == inventory[nIndex].m_evidence;
            });
        ExclusionReason eReason = ExclusionReason::kContradictoryEpisodeIdentity;
        if (bAllCoreSame && !bAllEvidenceSame) {
            eReason = ExclusionReason::kAmbiguousEpisodeVersion;
        } else if (bAllCoreSame && bAllEvidenceSame) {
            eReason = ExclusionReason::kConflictingReviewEvidence;
        }
        for (const std::size_t nIndex : vecIndices) {
            analysis.m_vecConflictReason[nIndex] = eReason;
        }
    }

    std::map<std::string, std::set<GroupKey>> mapSourceToGroups;
    for (const EpisodeRecord &record : inventory) {
        if (hasText(record.m_strSourceGroupId) && hasText(record.m_strTaskId) &&
            hasText(record.m_strSceneId)) {
            mapSourceToGroups[record.m_strSourceGroupId].insert(
                {record.m_strTaskId, record.m_strSceneId});
        }
    }
    for (std::size_t nIndex = 0; nIndex < nSize; ++nIndex) {
        const EpisodeRecord &record = inventory[nIndex];
        if (!hasText(record.m_strSourceGroupId)) {
            continue;
        }
        const auto iterSource = mapSourceToGroups.find(record.m_strSourceGroupId);
        if (iterSource != mapSourceToGroups.end() && iterSource->second.size() > 1 &&
            analysis.m_vecConflictReason[nIndex] == ExclusionReason::kNone) {
            analysis.m_vecConflictReason[nIndex] = ExclusionReason::kCrossGroupSourceConflict;
        }
    }

    return analysis;
}

struct GroupItem {
    std::size_t m_nRecordIndex = 0;
    std::string m_strEpisodeId;
    std::string m_strCollectionBatchId;
    std::string m_strSourceGroupId;
    std::optional<std::string> m_optStartedAt;
    ReviewEligibility m_eReviewEligibility = ReviewEligibility::kPendingEvidence;
    UsageStatus m_eUsageStatus = UsageStatus::kUnknown;
    SelectionDisposition m_eDisposition = SelectionDisposition::kNotSelected;
    ExclusionReason m_eExclusionReason = ExclusionReason::kQuotaExhausted;
    std::optional<std::uint64_t> m_optSelectionRank;
    std::string m_strReason;
};

GroupItem makeGroupItem(std::size_t nRecordIndex, const EpisodeRecord &record,
                        UsageStatus eUsage) {
    GroupItem item;
    item.m_nRecordIndex = nRecordIndex;
    item.m_strEpisodeId = record.m_strEpisodeId;
    item.m_strCollectionBatchId = record.m_strCollectionBatchId;
    item.m_strSourceGroupId = record.m_strSourceGroupId;
    item.m_optStartedAt = record.m_optStartedAt;
    item.m_eReviewEligibility = record.m_eReviewEligibility;
    item.m_eUsageStatus = eUsage;
    item.m_eDisposition = SelectionDisposition::kNotSelected;
    item.m_eExclusionReason = ExclusionReason::kQuotaExhausted;
    item.m_strReason = exclusionReasonCode(ExclusionReason::kQuotaExhausted);
    return item;
}

void markExcluded(GroupItem &item, ExclusionReason eReason) {
    item.m_eDisposition = SelectionDisposition::kExcluded;
    item.m_eExclusionReason = eReason;
    item.m_optSelectionRank.reset();
    item.m_strReason = exclusionReasonCode(eReason);
}

void markNotSelected(GroupItem &item, ExclusionReason eReason) {
    item.m_eDisposition = SelectionDisposition::kNotSelected;
    item.m_eExclusionReason = eReason;
    item.m_optSelectionRank.reset();
    item.m_strReason = exclusionReasonCode(eReason);
}

void markNotEvaluated(GroupItem &item, ExclusionReason eReason) {
    item.m_eDisposition = SelectionDisposition::kNotEvaluated;
    item.m_eExclusionReason = eReason;
    item.m_optSelectionRank.reset();
    item.m_strReason = exclusionReasonCode(eReason);
}

bool candidateLess(const GroupItem &left, const GroupItem &right) {
    // 跨批次复用建议也遵循与名单一致的稳定键：批次 ID，再源时间，再 episode。
    if (left.m_strCollectionBatchId != right.m_strCollectionBatchId) {
        return left.m_strCollectionBatchId < right.m_strCollectionBatchId;
    }
    if (left.m_optStartedAt != right.m_optStartedAt) {
        return left.m_optStartedAt < right.m_optStartedAt;
    }
    if (left.m_strEpisodeId != right.m_strEpisodeId) {
        return left.m_strEpisodeId < right.m_strEpisodeId;
    }
    return left.m_nRecordIndex < right.m_nRecordIndex;
}

SelectionItem toSelectionItem(const GroupItem &item) {
    SelectionItem output;
    output.m_nRecordIndex = item.m_nRecordIndex;
    output.m_strEpisodeId = item.m_strEpisodeId;
    output.m_strCollectionBatchId = item.m_strCollectionBatchId;
    output.m_strSourceGroupId = item.m_strSourceGroupId;
    output.m_eReviewEligibility = item.m_eReviewEligibility;
    output.m_eUsageStatus = item.m_eUsageStatus;
    output.m_eDisposition = item.m_eDisposition;
    output.m_eExclusionReason = item.m_eExclusionReason;
    output.m_optSelectionRank = item.m_optSelectionRank;
    output.m_strReason = item.m_strReason;
    return output;
}

SelectedEpisode toSelectedEpisode(const GroupItem &item) {
    SelectedEpisode output;
    output.m_nRecordIndex = item.m_nRecordIndex;
    output.m_strEpisodeId = item.m_strEpisodeId;
    output.m_strCollectionBatchId = item.m_strCollectionBatchId;
    output.m_strSourceGroupId = item.m_strSourceGroupId;
    output.m_optStartedAt = item.m_optStartedAt;
    output.m_u64SelectionRank = item.m_optSelectionRank.value_or(0);
    output.m_strReason = kBatchRoundRobinSelectionReason;
    output.m_eUsageStatus = item.m_eUsageStatus;
    output.m_eReviewEligibility = item.m_eReviewEligibility;
    return output;
}

ReuseRecommendation toReuseRecommendation(const GroupItem &item) {
    ReuseRecommendation output;
    output.m_nRecordIndex = item.m_nRecordIndex;
    output.m_strEpisodeId = item.m_strEpisodeId;
    output.m_strCollectionBatchId = item.m_strCollectionBatchId;
    output.m_strSourceGroupId = item.m_strSourceGroupId;
    output.m_eReviewEligibility = item.m_eReviewEligibility;
    output.m_eUsageStatus = item.m_eUsageStatus;
    output.m_strReason = kApprovedUnusedReuseReason;
    return output;
}

GroupStatus scopeStatus(const InventoryEvidenceScope &scope,
                        const ResolvedProtection &protection) {
    const bool bInventoryIncomplete = !scope.m_bInventoryScanComplete;
    const bool bIsolationIncomplete =
        !scope.m_bIsolationCheckComplete || !protection.m_bComplete;
    if (bInventoryIncomplete && bIsolationIncomplete) {
        return GroupStatus::kBothScopesIncomplete;
    }
    if (bInventoryIncomplete) {
        return GroupStatus::kInventoryScopeIncomplete;
    }
    if (bIsolationIncomplete) {
        return GroupStatus::kIsolationScopeIncomplete;
    }
    return GroupStatus::kComplete;
}

ExclusionReason scopeExclusionReason(GroupStatus eStatus) {
    switch (eStatus) {
        case GroupStatus::kInventoryScopeIncomplete:
            return ExclusionReason::kInventoryScopeIncomplete;
        case GroupStatus::kIsolationScopeIncomplete:
            return ExclusionReason::kIsolationScopeIncomplete;
        case GroupStatus::kBothScopesIncomplete:
            return ExclusionReason::kBothScopesIncomplete;
        default:
            return ExclusionReason::kNone;
    }
}

}  // namespace

const char *exclusionReasonCode(ExclusionReason eReason) {
    switch (eReason) {
        case ExclusionReason::kNone:
            return "none";
        case ExclusionReason::kInventoryScopeIncomplete:
            return "inventory_scope_incomplete";
        case ExclusionReason::kIsolationScopeIncomplete:
            return "isolation_scope_incomplete";
        case ExclusionReason::kBothScopesIncomplete:
            return "both_scopes_incomplete";
        case ExclusionReason::kDuplicateGroupRequest:
            return "duplicate_group_request";
        case ExclusionReason::kMissingEpisodeIdentity:
            return "missing_episode_identity";
        case ExclusionReason::kMissingTaskOrScene:
            return "missing_task_or_scene";
        case ExclusionReason::kMissingCollectionBatch:
            return "missing_collection_batch";
        case ExclusionReason::kMissingSourceGroup:
            return "missing_source_group";
        case ExclusionReason::kMissingStartedAt:
            return "missing_started_at";
        case ExclusionReason::kMissingPinnedVersion:
            return "missing_pinned_version";
        case ExclusionReason::kMissingEvidenceIdentity:
            return "missing_evidence_identity";
        case ExclusionReason::kMissingSourceEvidenceRef:
            return "missing_source_evidence_ref";
        case ExclusionReason::kContradictoryEpisodeIdentity:
            return "contradictory_episode_identity";
        case ExclusionReason::kAmbiguousEpisodeVersion:
            return "ambiguous_episode_version";
        case ExclusionReason::kConflictingReviewEvidence:
            return "conflicting_review_evidence";
        case ExclusionReason::kCrossGroupSourceConflict:
            return "cross_group_source_conflict";
        case ExclusionReason::kProtectedMembership:
            return "protected_membership";
        case ExclusionReason::kReserved:
            return "reserved_by_other_plan";
        case ExclusionReason::kPendingEvidence:
            return "pending_evidence";
        case ExclusionReason::kReviewRejected:
            return "review_rejected";
        case ExclusionReason::kReviewInvalid:
            return "review_invalid";
        case ExclusionReason::kApprovedNotReusable:
            return "approved_not_reusable";
        case ExclusionReason::kDuplicateRecord:
            return "duplicate_record";
        case ExclusionReason::kAlreadyUsed:
            return "already_used";
        case ExclusionReason::kUsageUnknown:
            return "usage_unknown";
        case ExclusionReason::kReuseSourcePreferred:
            return "reuse_source_preferred";
        case ExclusionReason::kReuseSourceDeduplicated:
            return "reuse_source_deduplicated";
        case ExclusionReason::kSameSourceAlreadySelected:
            return "same_source_already_selected";
        case ExclusionReason::kQuotaExhausted:
            return "quota_exhausted";
    }
    return "unknown_reason";
}

const char *groupStatusCode(GroupStatus eStatus) {
    switch (eStatus) {
        case GroupStatus::kComplete:
            return "complete";
        case GroupStatus::kInventoryScopeIncomplete:
            return "inventory_scope_incomplete";
        case GroupStatus::kIsolationScopeIncomplete:
            return "isolation_scope_incomplete";
        case GroupStatus::kBothScopesIncomplete:
            return "both_scopes_incomplete";
        case GroupStatus::kActualUseScopeIncomplete:
            return "actual_use_scope_incomplete";
        case GroupStatus::kDuplicateGroupRequest:
            return "duplicate_group_request";
        case GroupStatus::kInvalidGroupRequest:
            return "invalid_group_request";
    }
    return "unknown_status";
}

ActiveLearningSelectionPlan selectBatchRoundRobinV1(const ActiveLearningSelectionInput &input) {
    ActiveLearningSelectionPlan plan;
    plan.m_strPolicyId = kBatchRoundRobinPolicyId;

    const GlobalAnalysis analysis = analyzeInventory(input.m_vecInventory);
    const std::size_t nInventorySize = input.m_vecInventory.size();

    std::vector<UsageStatus> vecUsage(nInventorySize, UsageStatus::kUnknown);
    for (std::size_t nIndex = 0; nIndex < nInventorySize; ++nIndex) {
        vecUsage[nIndex] = deriveUsageStatus(input.m_vecInventory[nIndex], input.m_scope,
                                             input.m_useEvidence);
    }

    // 保护声明在分组之前解析/展开；任一不可解析项都会 override 上游 COMPLETE 标志。
    const ResolvedProtection protection =
        resolveProtection(input.m_protected, input.m_vecInventory);

    std::map<GroupKey, std::size_t> mapGroupCounts;
    for (const AnnotationGroupRequest &group : input.m_vecGroups) {
        ++mapGroupCounts[{group.m_strTaskId, group.m_strSceneId}];
    }

    // 一次按 (task, scene) 归组，避免每个分组重新扫描全库存；各分组仍独立选择。
    std::map<GroupKey, std::vector<std::size_t>> mapGroupToIndices;
    for (std::size_t nIndex = 0; nIndex < nInventorySize; ++nIndex) {
        const EpisodeRecord &record = input.m_vecInventory[nIndex];
        mapGroupToIndices[{record.m_strTaskId, record.m_strSceneId}].push_back(nIndex);
    }

    plan.m_vecGroups.reserve(input.m_vecGroups.size());

    for (const AnnotationGroupRequest &group : input.m_vecGroups) {
        AnnotationGroupSelection result;
        result.m_strTaskId = group.m_strTaskId;
        result.m_strSceneId = group.m_strSceneId;
        result.m_u64AnnotationQuota = group.m_u64AnnotationQuota;

        const auto iterGroupIndices =
            mapGroupToIndices.find({group.m_strTaskId, group.m_strSceneId});
        const std::vector<std::size_t> vecNoIndices;
        const std::vector<std::size_t> &vecGroupIndices =
            iterGroupIndices == mapGroupToIndices.end() ? vecNoIndices : iterGroupIndices->second;

        std::vector<GroupItem> vecItems;
        vecItems.reserve(vecGroupIndices.size());
        std::unordered_map<std::size_t, std::size_t> mapRecordToItem;
        mapRecordToItem.reserve(vecGroupIndices.size());
        for (const std::size_t nIndex : vecGroupIndices) {
            mapRecordToItem[nIndex] = vecItems.size();
            vecItems.push_back(makeGroupItem(nIndex, input.m_vecInventory[nIndex], vecUsage[nIndex]));
        }

        const auto iterCount = mapGroupCounts.find({group.m_strTaskId, group.m_strSceneId});
        const bool bDuplicateGroup =
            iterCount != mapGroupCounts.end() && iterCount->second > 1;
        const bool bInvalidGroup = !hasText(group.m_strTaskId) || !hasText(group.m_strSceneId);

        if (bInvalidGroup) {
            result.m_eStatus = GroupStatus::kInvalidGroupRequest;
            for (GroupItem &item : vecItems) {
                markNotEvaluated(item, ExclusionReason::kMissingTaskOrScene);
            }
        } else if (bDuplicateGroup) {
            result.m_eStatus = GroupStatus::kDuplicateGroupRequest;
            for (GroupItem &item : vecItems) {
                markNotEvaluated(item, ExclusionReason::kDuplicateGroupRequest);
            }
        } else {
            const GroupStatus eScopeStatus = scopeStatus(input.m_scope, protection);
            if (eScopeStatus != GroupStatus::kComplete) {
                result.m_eStatus = eScopeStatus;
                const ExclusionReason eScopeReason = scopeExclusionReason(eScopeStatus);
                for (GroupItem &item : vecItems) {
                    markNotEvaluated(item, eScopeReason);
                }
            } else {
                result.m_eStatus = GroupStatus::kComplete;

                std::vector<std::size_t> vecReuseCandidates;
                std::vector<std::size_t> vecAnnotationCandidates;

                // 先处理每个 logical episode 的 canonical 记录；重复项在 canonical
                // 状态确定后复制排除原因，绝不重复占额度。
                for (std::size_t nPos = 0; nPos < vecItems.size(); ++nPos) {
                    GroupItem &item = vecItems[nPos];
                    const std::size_t nIndex = item.m_nRecordIndex;
                    if (analysis.m_vecDuplicateOf[nIndex] != kNoIndex) {
                        continue;
                    }
                    const EpisodeRecord &record = input.m_vecInventory[nIndex];
                    const bool bProtected = isProtected(record, protection);
                    if (analysis.m_vecConflictReason[nIndex] != ExclusionReason::kNone) {
                        // 已解析的保护来源可能天然跨组出现；此时保护声明优先于
                        // 跨组同源提示，仍以 protected_membership 排除。
                        if (analysis.m_vecConflictReason[nIndex] ==
                                ExclusionReason::kCrossGroupSourceConflict &&
                            bProtected) {
                            markExcluded(item, ExclusionReason::kProtectedMembership);
                        } else {
                            markExcluded(item, analysis.m_vecConflictReason[nIndex]);
                        }
                        continue;
                    }
                    const ExclusionReason eIntrinsic = intrinsicExclusion(record);
                    if (eIntrinsic != ExclusionReason::kNone) {
                        markExcluded(item, eIntrinsic);
                        continue;
                    }
                    if (bProtected) {
                        markExcluded(item, ExclusionReason::kProtectedMembership);
                        continue;
                    }
                    if (isReserved(record, input.m_reservations)) {
                        markExcluded(item, ExclusionReason::kReserved);
                        continue;
                    }
                    switch (record.m_eReviewEligibility) {
                        case ReviewEligibility::kPendingEvidence:
                            markExcluded(item, ExclusionReason::kPendingEvidence);
                            break;
                        case ReviewEligibility::kApproved:
                            if (item.m_eUsageStatus == UsageStatus::kNotUsed) {
                                vecReuseCandidates.push_back(nPos);
                            } else {
                                markExcluded(item, ExclusionReason::kApprovedNotReusable);
                            }
                            break;
                        case ReviewEligibility::kEligibleAwaitingAnnotation:
                            if (item.m_eUsageStatus == UsageStatus::kUsed) {
                                markExcluded(item, ExclusionReason::kAlreadyUsed);
                            } else if (item.m_eUsageStatus == UsageStatus::kUnknown) {
                                // 实际使用范围不完整时，未消费不等于确认未使用；
                                // 待标注候选不能把 unknown 当作可新增数据。
                                markExcluded(item, ExclusionReason::kUsageUnknown);
                            } else {
                                vecAnnotationCandidates.push_back(nPos);
                            }
                            break;
                        case ReviewEligibility::kRejected:
                            markExcluded(item, ExclusionReason::kReviewRejected);
                            break;
                        case ReviewEligibility::kInvalid:
                            markExcluded(item, ExclusionReason::kReviewInvalid);
                            break;
                        default:
                            markExcluded(item, ExclusionReason::kReviewInvalid);
                            break;
                    }
                }

                for (std::size_t nPos = 0; nPos < vecItems.size(); ++nPos) {
                    GroupItem &item = vecItems[nPos];
                    const std::size_t nIndex = item.m_nRecordIndex;
                    const std::size_t nCanonical = analysis.m_vecDuplicateOf[nIndex];
                    if (nCanonical == kNoIndex) {
                        continue;
                    }
                    const auto iterCanonical = mapRecordToItem.find(nCanonical);
                    if (iterCanonical == mapRecordToItem.end()) {
                        markExcluded(item, ExclusionReason::kDuplicateRecord);
                        continue;
                    }
                    const GroupItem &canonical = vecItems[iterCanonical->second];
                    if (canonical.m_eDisposition == SelectionDisposition::kSelected ||
                        canonical.m_eDisposition == SelectionDisposition::kReuseRecommended ||
                        canonical.m_eDisposition == SelectionDisposition::kNotSelected) {
                        markExcluded(item, ExclusionReason::kDuplicateRecord);
                    } else {
                        item.m_eDisposition = canonical.m_eDisposition;
                        item.m_eExclusionReason = canonical.m_eExclusionReason;
                        item.m_optSelectionRank.reset();
                        item.m_strReason = canonical.m_strReason;
                    }
                }

                std::sort(vecReuseCandidates.begin(), vecReuseCandidates.end(),
                          [&](std::size_t nLeft, std::size_t nRight) {
                              return candidateLess(vecItems[nLeft], vecItems[nRight]);
                          });

                std::unordered_set<std::string> setReuseSources;
                for (const std::size_t nPos : vecReuseCandidates) {
                    GroupItem &item = vecItems[nPos];
                    if (setReuseSources.insert(item.m_strSourceGroupId).second) {
                        item.m_eDisposition = SelectionDisposition::kReuseRecommended;
                        item.m_eExclusionReason = ExclusionReason::kNone;
                        item.m_optSelectionRank.reset();
                        item.m_strReason = kApprovedUnusedReuseReason;
                        result.m_vecReuseRecommendations.push_back(
                            toReuseRecommendation(item));
                    } else {
                        markExcluded(item, ExclusionReason::kReuseSourceDeduplicated);
                    }
                }

                std::vector<std::size_t> vecEligible;
                vecEligible.reserve(vecAnnotationCandidates.size());
                for (const std::size_t nPos : vecAnnotationCandidates) {
                    GroupItem &item = vecItems[nPos];
                    if (setReuseSources.contains(item.m_strSourceGroupId)) {
                        markExcluded(item, ExclusionReason::kReuseSourcePreferred);
                    } else {
                        vecEligible.push_back(nPos);
                    }
                }

                std::map<std::string, std::vector<std::size_t>> mapBatchToCandidates;
                for (const std::size_t nPos : vecEligible) {
                    mapBatchToCandidates[vecItems[nPos].m_strCollectionBatchId].push_back(nPos);
                }

                struct BatchQueue {
                    std::vector<std::size_t> m_vecItems;
                    std::size_t m_nCursor = 0;
                };
                std::vector<BatchQueue> vecQueues;
                vecQueues.reserve(mapBatchToCandidates.size());
                for (auto &[strBatchId, vecPositions] : mapBatchToCandidates) {
                    (void)strBatchId;
                    std::sort(vecPositions.begin(), vecPositions.end(),
                              [&](std::size_t nLeft, std::size_t nRight) {
                                  return candidateLess(vecItems[nLeft], vecItems[nRight]);
                              });
                    vecQueues.push_back(BatchQueue{std::move(vecPositions), 0});
                }

                std::unordered_set<std::string> setSelectedSources;
                std::uint64_t nSelectedCount = 0;
                std::uint64_t nNextRank = 1;
                while (nSelectedCount < group.m_u64AnnotationQuota && !vecQueues.empty()) {
                    bool bSelectedInRound = false;
                    const std::size_t nQueueCount = vecQueues.size();
                    for (std::size_t nQueue = 0; nQueue < nQueueCount; ++nQueue) {
                        BatchQueue &queue = vecQueues[nQueue];
                        while (queue.m_nCursor < queue.m_vecItems.size()) {
                            const std::size_t nPos = queue.m_vecItems[queue.m_nCursor];
                            GroupItem &item = vecItems[nPos];
                            if (setSelectedSources.contains(item.m_strSourceGroupId)) {
                                markExcluded(item, ExclusionReason::kSameSourceAlreadySelected);
                                ++queue.m_nCursor;
                                continue;
                            }
                            item.m_eDisposition = SelectionDisposition::kSelected;
                            item.m_eExclusionReason = ExclusionReason::kNone;
                            item.m_optSelectionRank = nNextRank;
                            item.m_strReason = kBatchRoundRobinSelectionReason;
                            setSelectedSources.insert(item.m_strSourceGroupId);
                            ++queue.m_nCursor;
                            ++nSelectedCount;
                            ++nNextRank;
                            bSelectedInRound = true;
                            break;
                        }
                        if (nSelectedCount >= group.m_u64AnnotationQuota) {
                            break;
                        }
                    }
                    // 每轮结束稳定压缩一次，避免从 vector 中间 erase 造成 O(B²)。
                    std::size_t nWrite = 0;
                    for (std::size_t nRead = 0; nRead < vecQueues.size(); ++nRead) {
                        if (vecQueues[nRead].m_nCursor < vecQueues[nRead].m_vecItems.size()) {
                            if (nWrite != nRead) {
                                vecQueues[nWrite] = std::move(vecQueues[nRead]);
                            }
                            ++nWrite;
                        }
                    }
                    vecQueues.resize(nWrite);
                    if (!bSelectedInRound || nSelectedCount >= group.m_u64AnnotationQuota) {
                        break;
                    }
                }

                for (const std::size_t nPos : vecEligible) {
                    GroupItem &item = vecItems[nPos];
                    if (item.m_eDisposition == SelectionDisposition::kNotSelected &&
                        !item.m_optSelectionRank.has_value()) {
                        markNotSelected(item, ExclusionReason::kQuotaExhausted);
                    }
                }

                for (const GroupItem &item : vecItems) {
                    if (item.m_eDisposition == SelectionDisposition::kSelected) {
                        result.m_vecSelected.push_back(toSelectedEpisode(item));
                    }
                }
                std::sort(result.m_vecSelected.begin(), result.m_vecSelected.end(),
                          [](const SelectedEpisode &left, const SelectedEpisode &right) {
                              return left.m_u64SelectionRank < right.m_u64SelectionRank;
                          });

                result.m_u64SelectedCount = nSelectedCount;
                // 消费命中仍是确定性 used；但正额度下使用范围不完整时，未命中项
                // 只能是 unknown 并已排除，因此不把"选不满"表述成数量短缺。
                const bool bUseScopeGap = !input.m_scope.m_bActualTrainUseScopeComplete &&
                                          group.m_u64AnnotationQuota > 0;
                if (bUseScopeGap) {
                    result.m_eStatus = GroupStatus::kActualUseScopeIncomplete;
                    result.m_optAnnotationShortfall.reset();
                } else if (group.m_u64AnnotationQuota >= nSelectedCount) {
                    result.m_optAnnotationShortfall =
                        group.m_u64AnnotationQuota - nSelectedCount;
                } else {
                    result.m_optAnnotationShortfall = 0;
                }
            }
        }

        result.m_vecItems.reserve(vecItems.size());
        for (const GroupItem &item : vecItems) {
            result.m_vecItems.push_back(toSelectionItem(item));
        }
        result.m_u64SelectedCount = static_cast<std::uint64_t>(result.m_vecSelected.size());
        plan.m_vecGroups.push_back(std::move(result));
    }

    return plan;
}

}  // namespace sp::engine
