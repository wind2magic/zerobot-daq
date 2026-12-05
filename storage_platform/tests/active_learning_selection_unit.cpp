/**
 * @file active_learning_selection_unit.cpp
 * @brief `batch_round_robin_v1` 纯策略的确定性 / 保守性单测。
 *
 * 用例只构造内存中的可信输入，不启动引擎、不读 RocksDB、不访问网络/时钟。
 */

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "engine/active_learning_selection.h"

namespace {

using namespace sp::engine;

int g_nChecks = 0;
int g_nFailures = 0;

void check(bool bOk, const std::string &strWhat) {
    ++g_nChecks;
    if (!bOk) {
        ++g_nFailures;
        std::cerr << "FAIL: " << strWhat << "\n";
    }
}

EpisodeRecord makeRecord(const std::string &strEpisodeId, const std::string &strBatchId,
                         const std::string &strSourceGroupId,
                         const std::string &strStartedAt,
                         const std::string &strTaskId = "pick_cup",
                         const std::string &strSceneId = "table_01") {
    EpisodeRecord record;
    record.m_strEpisodeId = strEpisodeId;
    record.m_strTaskId = strTaskId;
    record.m_strSceneId = strSceneId;
    record.m_strCollectionBatchId = strBatchId;
    record.m_strSourceGroupId = strSourceGroupId;
    record.m_optStartedAt = strStartedAt;
    record.m_evidence.m_original.m_strPackageId = "orig-" + strEpisodeId;
    record.m_evidence.m_original.m_optVersion = 1;
    record.m_evidence.m_original.m_strManifestDigest = "orig-digest-" + strEpisodeId;
    record.m_evidence.m_original.m_optEpisodeIndex = 0;
    record.m_evidence.m_derived.m_strPackageId = "derived-" + strEpisodeId;
    record.m_evidence.m_derived.m_optVersion = 1;
    record.m_evidence.m_derived.m_strManifestDigest = "derived-digest-" + strEpisodeId;
    record.m_evidence.m_derived.m_optEpisodeIndex = 0;
    record.m_evidence.m_sourceEvidence.m_strPath = "source/" + strEpisodeId + ".json";
    record.m_evidence.m_sourceEvidence.m_strSha256 = "source-sha-" + strEpisodeId;
    record.m_eReviewEligibility = ReviewEligibility::kEligibleAwaitingAnnotation;
    return record;
}

ActiveLearningSelectionInput makeInput(std::vector<EpisodeRecord> vecInventory,
                                       std::uint64_t u64Quota,
                                       const std::string &strTaskId = "pick_cup",
                                       const std::string &strSceneId = "table_01") {
    ActiveLearningSelectionInput input;
    input.m_vecInventory = std::move(vecInventory);
    input.m_vecGroups.push_back(AnnotationGroupRequest{strTaskId, strSceneId, u64Quota});
    input.m_scope.m_bInventoryScanComplete = true;
    input.m_scope.m_bIsolationCheckComplete = true;
    input.m_scope.m_bActualTrainUseScopeComplete = true;
    return input;
}

const SelectionItem *findItem(const AnnotationGroupSelection &group, std::size_t nRecordIndex) {
    for (const SelectionItem &item : group.m_vecItems) {
        if (item.m_nRecordIndex == nRecordIndex) {
            return &item;
        }
    }
    return nullptr;
}

std::vector<std::string> selectedIds(const AnnotationGroupSelection &group) {
    std::vector<std::string> vecIds;
    vecIds.reserve(group.m_vecSelected.size());
    for (const SelectedEpisode &episode : group.m_vecSelected) {
        vecIds.push_back(episode.m_strEpisodeId);
    }
    return vecIds;
}

void checkSelectedIds(const AnnotationGroupSelection &group,
                      const std::vector<std::string> &vecExpected,
                      const std::string &strWhat) {
    check(selectedIds(group) == vecExpected, strWhat);
}

void checkRanksSequential(const AnnotationGroupSelection &group, const std::string &strWhat) {
    bool bOk = true;
    for (std::size_t nPos = 0; nPos < group.m_vecSelected.size(); ++nPos) {
        if (group.m_vecSelected[nPos].m_u64SelectionRank != nPos + 1) {
            bOk = false;
        }
    }
    check(bOk, strWhat);
}

void checkShortfall(const AnnotationGroupSelection &group, std::uint64_t u64Expected,
                    const std::string &strWhat) {
    check(group.m_optAnnotationShortfall.has_value() &&
              *group.m_optAnnotationShortfall == u64Expected,
          strWhat);
}

void checkItem(const AnnotationGroupSelection &group, std::size_t nRecordIndex,
               SelectionDisposition eDisposition, ExclusionReason eReason,
               const std::string &strWhat) {
    const SelectionItem *pItem = findItem(group, nRecordIndex);
    if (pItem == nullptr) {
        check(false, strWhat + "（记录未分类）");
        return;
    }
    check(pItem->m_eDisposition == eDisposition && pItem->m_eExclusionReason == eReason,
          strWhat);
}

void testMultipleBatchRanks() {
    std::vector<EpisodeRecord> vecInventory;
    vecInventory.push_back(makeRecord("e-a2", "batch-a", "src-a2", "2026-10-14T08:01:00Z"));
    vecInventory.push_back(makeRecord("e-b2", "batch-b", "src-b2", "2026-10-14T08:01:00Z"));
    vecInventory.push_back(makeRecord("e-a1", "batch-a", "src-a1", "2026-10-14T08:00:00Z"));
    vecInventory.push_back(makeRecord("e-b1", "batch-b", "src-b1", "2026-10-14T08:00:00Z"));
    vecInventory.push_back(makeRecord("e-c1", "batch-c", "src-c1", "2026-10-14T08:00:00Z"));

    const ActiveLearningSelectionPlan plan =
        selectBatchRoundRobinV1(makeInput(std::move(vecInventory), 5));
    check(plan.m_strPolicyId == kBatchRoundRobinPolicyId, "多批次：算法标识固定");
    check(plan.m_vecGroups.size() == 1, "多批次：一个分组结果");
    const AnnotationGroupSelection &group = plan.m_vecGroups.front();
    check(group.m_eStatus == GroupStatus::kComplete, "多批次：范围完整");
    checkSelectedIds(group, {"e-a1", "e-b1", "e-c1", "e-a2", "e-b2"},
                     "多批次：每轮按批次字典序取一条");
    checkRanksSequential(group, "多批次：rank 连续从 1 开始");
    checkShortfall(group, 0, "多批次：额度正好满足");
    check(group.m_u64SelectedCount == 5, "多批次：selected_count=5");
}

void testTiesAndShuffledInput() {
    std::vector<EpisodeRecord> vecInventory;
    vecInventory.push_back(makeRecord("e-b", "batch-a", "src-b", "2026-10-14T08:00:00Z"));
    vecInventory.push_back(makeRecord("e-a", "batch-a", "src-a", "2026-10-14T08:00:00Z"));
    vecInventory.push_back(makeRecord("e-c", "batch-a", "src-c", "2026-10-14T08:00:00Z"));

    const std::vector<std::string> vecExpected = {"e-a", "e-b", "e-c"};
    const AnnotationGroupSelection group =
        selectBatchRoundRobinV1(makeInput(vecInventory, 3)).m_vecGroups.front();
    checkSelectedIds(group, vecExpected, "同时间：批次内按 episode_id 字典序");

    std::reverse(vecInventory.begin(), vecInventory.end());
    const AnnotationGroupSelection reversed =
        selectBatchRoundRobinV1(makeInput(std::move(vecInventory), 3)).m_vecGroups.front();
    checkSelectedIds(reversed, vecExpected, "同时间：输入倒序后选中 ID 顺序不变");
    check(reversed.m_vecSelected.front().m_u64SelectionRank == 1,
          "同时间：倒序后 rank 仍从 1 开始");
}

void testDuplicatesAndConflicts() {
    {
        std::vector<EpisodeRecord> vecInventory;
        vecInventory.push_back(makeRecord("e-dup", "batch-a", "src-dup", "2026-10-14T08:00:00Z"));
        vecInventory.push_back(makeRecord("e-dup", "batch-a", "src-dup", "2026-10-14T08:00:00Z"));
        vecInventory.push_back(makeRecord("e-other", "batch-b", "src-other", "2026-10-14T08:00:00Z"));
        const AnnotationGroupSelection group =
            selectBatchRoundRobinV1(makeInput(std::move(vecInventory), 3)).m_vecGroups.front();
        checkSelectedIds(group, {"e-dup", "e-other"}, "重复记录：同 episode 只选一次");
        checkItem(group, 1, SelectionDisposition::kExcluded, ExclusionReason::kDuplicateRecord,
                  "重复记录：第二条保留为 duplicate_record");
        checkShortfall(group, 1, "重复记录：不重复占额度");
    }
    {
        std::vector<EpisodeRecord> vecInventory;
        vecInventory.push_back(makeRecord("e-amb", "batch-a", "src-a", "2026-10-14T08:00:00Z"));
        EpisodeRecord second = makeRecord("e-amb", "batch-a", "src-a", "2026-10-14T08:00:00Z");
        second.m_evidence.m_derived.m_optVersion = 2;
        second.m_evidence.m_derived.m_strManifestDigest = "derived-digest-v2";
        vecInventory.push_back(second);
        const AnnotationGroupSelection group =
            selectBatchRoundRobinV1(makeInput(std::move(vecInventory), 2)).m_vecGroups.front();
        check(group.m_vecSelected.empty(), "歧义版本：不选中");
        checkItem(group, 0, SelectionDisposition::kExcluded,
                  ExclusionReason::kAmbiguousEpisodeVersion, "歧义版本：第一条排除");
        checkItem(group, 1, SelectionDisposition::kExcluded,
                  ExclusionReason::kAmbiguousEpisodeVersion, "歧义版本：第二条排除");
        checkShortfall(group, 2, "歧义版本：不静默换成其他版本");
    }
    {
        std::vector<EpisodeRecord> vecInventory;
        vecInventory.push_back(makeRecord("e-con", "batch-a", "src-a", "2026-10-14T08:00:00Z"));
        vecInventory.push_back(makeRecord("e-con", "batch-b", "src-a", "2026-10-14T08:00:00Z"));
        const AnnotationGroupSelection group =
            selectBatchRoundRobinV1(makeInput(std::move(vecInventory), 2)).m_vecGroups.front();
        check(group.m_vecSelected.empty(), "矛盾身份：不选中");
        checkItem(group, 0, SelectionDisposition::kExcluded,
                  ExclusionReason::kContradictoryEpisodeIdentity, "矛盾身份：第一条排除");
        checkItem(group, 1, SelectionDisposition::kExcluded,
                  ExclusionReason::kContradictoryEpisodeIdentity, "矛盾身份：第二条排除");
    }
    {
        std::vector<EpisodeRecord> vecInventory;
        vecInventory.push_back(makeRecord("e-review", "batch-a", "src-a", "2026-10-14T08:00:00Z"));
        EpisodeRecord second = makeRecord("e-review", "batch-a", "src-a", "2026-10-14T08:00:00Z");
        second.m_eReviewEligibility = ReviewEligibility::kApproved;
        vecInventory.push_back(second);
        const AnnotationGroupSelection group =
            selectBatchRoundRobinV1(makeInput(std::move(vecInventory), 2)).m_vecGroups.front();
        check(group.m_vecSelected.empty(), "矛盾评审证据：不选中");
        checkItem(group, 0, SelectionDisposition::kExcluded,
                  ExclusionReason::kConflictingReviewEvidence, "矛盾评审证据：第一条排除");
        checkItem(group, 1, SelectionDisposition::kExcluded,
                  ExclusionReason::kConflictingReviewEvidence, "矛盾评审证据：第二条排除");
    }
}

void testUsageStatuses() {
    {
        std::vector<EpisodeRecord> vecInventory;
        vecInventory.push_back(makeRecord("e-used-ep", "batch-a", "src-ue", "2026-10-14T08:00:00Z"));
        vecInventory.push_back(makeRecord("e-used-src", "batch-b", "src-used", "2026-10-14T08:00:00Z"));
        vecInventory.push_back(makeRecord("e-notused", "batch-c", "src-nu", "2026-10-14T08:00:00Z"));
        vecInventory.push_back(makeRecord("e-snapshot", "batch-d", "src-snap", "2026-10-14T08:00:00Z"));
        ActiveLearningSelectionInput input = makeInput(std::move(vecInventory), 4);
        input.m_useEvidence.m_setConsumedEpisodeIds.insert("e-used-ep");
        input.m_useEvidence.m_setConsumedSourceGroupIds.insert("src-used");
        input.m_useEvidence.m_setSnapshotContainsEpisodeIds.insert("e-snapshot");
        const AnnotationGroupSelection group =
            selectBatchRoundRobinV1(input).m_vecGroups.front();
        check(findItem(group, 0)->m_eUsageStatus == UsageStatus::kUsed,
              "使用状态：episode 消费记录判 used");
        check(findItem(group, 1)->m_eUsageStatus == UsageStatus::kUsed,
              "使用状态：source 消费记录判 used");
        check(findItem(group, 2)->m_eUsageStatus == UsageStatus::kNotUsed,
              "使用状态：完整范围未消费判 not_used");
        check(findItem(group, 3)->m_eUsageStatus == UsageStatus::kNotUsed,
              "使用状态：snapshot 成员不改变权威 not_used");
        checkSelectedIds(group, {"e-notused", "e-snapshot"},
                         "使用状态：已使用不重复选作新数据");
        checkItem(group, 0, SelectionDisposition::kExcluded, ExclusionReason::kAlreadyUsed,
                  "使用状态：episode 已使用排除");
        checkItem(group, 1, SelectionDisposition::kExcluded, ExclusionReason::kAlreadyUsed,
                  "使用状态：source 已使用排除");
        checkShortfall(group, 2, "使用状态：已使用不补足额度");
    }
    {
        std::vector<EpisodeRecord> vecInventory;
        vecInventory.push_back(makeRecord("e-used-ep", "batch-a", "src-ue", "2026-10-14T08:00:00Z"));
        vecInventory.push_back(makeRecord("e-unknown", "batch-b", "src-unk", "2026-10-14T08:00:00Z"));
        EpisodeRecord approved =
            makeRecord("e-approved-unknown", "batch-c", "src-app", "2026-10-14T08:00:00Z");
        approved.m_eReviewEligibility = ReviewEligibility::kApproved;
        vecInventory.push_back(approved);
        ActiveLearningSelectionInput input = makeInput(std::move(vecInventory), 3);
        input.m_scope.m_bActualTrainUseScopeComplete = false;
        input.m_useEvidence.m_setConsumedEpisodeIds.insert("e-used-ep");
        input.m_useEvidence.m_setSnapshotContainsEpisodeIds.insert("e-unknown");
        const AnnotationGroupSelection group =
            selectBatchRoundRobinV1(input).m_vecGroups.front();
        check(findItem(group, 0)->m_eUsageStatus == UsageStatus::kUsed,
              "使用状态：范围不完整时消费命中仍判 used");
        check(findItem(group, 1)->m_eUsageStatus == UsageStatus::kUnknown,
              "使用状态：范围不完整且未命中判 unknown（snapshot 不推断）");
        check(findItem(group, 2)->m_eUsageStatus == UsageStatus::kUnknown,
              "使用状态：approved 未命中在范围不完整时为 unknown");
        check(group.m_eStatus == GroupStatus::kActualUseScopeIncomplete,
              "使用状态：正额度下使用范围不完整显式状态");
        check(group.m_vecSelected.empty(), "使用状态：unknown 不进入待标注名单");
        check(!group.m_optAnnotationShortfall.has_value(),
              "使用状态：使用范围不完整不声称数量短缺");
        checkItem(group, 1, SelectionDisposition::kExcluded,
                  ExclusionReason::kUsageUnknown,
                  "使用状态：待标注 unknown 显式排除");
        checkItem(group, 2, SelectionDisposition::kExcluded,
                  ExclusionReason::kApprovedNotReusable,
                  "使用状态：approved unknown 不生成复用建议");
    }
    {
        ActiveLearningSelectionInput zeroQuota = makeInput(
            {makeRecord("e-unknown", "batch-a", "src-unk", "2026-10-14T08:00:00Z")}, 0);
        zeroQuota.m_scope.m_bActualTrainUseScopeComplete = false;
        const AnnotationGroupSelection group =
            selectBatchRoundRobinV1(zeroQuota).m_vecGroups.front();
        check(group.m_eStatus == GroupStatus::kComplete,
              "使用状态：额度 0 在使用范围不完整时仍是有效零额度");
        checkShortfall(group, 0, "使用状态：额度 0 显式 shortfall=0");
        check(group.m_vecSelected.empty(), "使用状态：额度 0 不选中");
        checkItem(group, 0, SelectionDisposition::kExcluded,
                  ExclusionReason::kUsageUnknown,
                  "使用状态：额度 0 仍不把 unknown 当作可新增");
    }
}

void testProtectionReservationAndScopes() {
    std::vector<EpisodeRecord> vecInventory;
    vecInventory.push_back(makeRecord("e-prot-ep", "batch-a", "src-1", "2026-10-14T08:00:00Z"));
    vecInventory.push_back(makeRecord("e-prot-src", "batch-b", "src-prot", "2026-10-14T08:00:00Z"));
    vecInventory.push_back(makeRecord("e-prot-batch", "batch-prot", "src-3", "2026-10-14T08:00:00Z"));
    vecInventory.push_back(makeRecord("e-res-ep", "batch-d", "src-4", "2026-10-14T08:00:00Z"));
    vecInventory.push_back(makeRecord("e-res-src", "batch-e", "src-res", "2026-10-14T08:00:00Z"));
    vecInventory.push_back(makeRecord("e-ok", "batch-f", "src-ok", "2026-10-14T08:00:00Z"));

    ActiveLearningSelectionInput input = makeInput(std::move(vecInventory), 6);
    input.m_protected.m_vecProtectedEpisodes.push_back(
        ProtectedEpisodeTuple{"e-prot-ep", "batch-a", "src-1"});
    input.m_protected.m_vecProtectedEpisodes.push_back(
        ProtectedEpisodeTuple{"e-prot-src", "batch-b", "src-prot"});
    input.m_protected.m_vecProtectedEpisodes.push_back(
        ProtectedEpisodeTuple{"e-prot-batch", "batch-prot", "src-3"});
    input.m_reservations.m_setEpisodeIds.insert("e-res-ep");
    input.m_reservations.m_setSourceGroupIds.insert("src-res");
    const auto setReservedEpisodesBefore = input.m_reservations.m_setEpisodeIds;
    const auto setReservedSourcesBefore = input.m_reservations.m_setSourceGroupIds;

    const AnnotationGroupSelection group =
        selectBatchRoundRobinV1(input).m_vecGroups.front();
    checkSelectedIds(group, {"e-ok"}, "隔离/预留：仅未受保护项被选");
    checkItem(group, 0, SelectionDisposition::kExcluded,
              ExclusionReason::kProtectedMembership, "隔离：episode 受保护");
    checkItem(group, 1, SelectionDisposition::kExcluded,
              ExclusionReason::kProtectedMembership, "隔离：source 受保护");
    checkItem(group, 2, SelectionDisposition::kExcluded,
              ExclusionReason::kProtectedMembership, "隔离：batch 受保护");
    checkItem(group, 3, SelectionDisposition::kExcluded, ExclusionReason::kReserved,
              "预留：episode 已被其他计划占用");
    checkItem(group, 4, SelectionDisposition::kExcluded, ExclusionReason::kReserved,
              "预留：source 已被其他计划占用");
    checkShortfall(group, 5, "隔离/预留：不借其他数据补额度");
    check(input.m_reservations.m_setEpisodeIds == setReservedEpisodesBefore &&
              input.m_reservations.m_setSourceGroupIds == setReservedSourcesBefore,
          "预留：生成过程不修改输入预留");

    {
        ActiveLearningSelectionInput incomplete =
            makeInput({makeRecord("e-ok", "batch-a", "src-ok", "2026-10-14T08:00:00Z")}, 1);
        incomplete.m_scope.m_bIsolationCheckComplete = false;
        const AnnotationGroupSelection result =
            selectBatchRoundRobinV1(incomplete).m_vecGroups.front();
        check(result.m_eStatus == GroupStatus::kIsolationScopeIncomplete,
              "隔离范围不完整：显式状态");
        check(result.m_vecSelected.empty(), "隔离范围不完整：不选中");
        check(!result.m_optAnnotationShortfall.has_value(),
              "隔离范围不完整：不声称数量短缺");
        checkItem(result, 0, SelectionDisposition::kNotEvaluated,
                  ExclusionReason::kIsolationScopeIncomplete,
                  "隔离范围不完整：逐项未评估");
    }
    {
        ActiveLearningSelectionInput incomplete =
            makeInput({makeRecord("e-ok", "batch-a", "src-ok", "2026-10-14T08:00:00Z")}, 1);
        incomplete.m_scope.m_bInventoryScanComplete = false;
        const AnnotationGroupSelection result =
            selectBatchRoundRobinV1(incomplete).m_vecGroups.front();
        check(result.m_eStatus == GroupStatus::kInventoryScopeIncomplete,
              "库存范围不完整：显式状态");
        check(!result.m_optAnnotationShortfall.has_value(),
              "库存范围不完整：不声称数量短缺");
    }
    {
        ActiveLearningSelectionInput incomplete =
            makeInput({makeRecord("e-ok", "batch-a", "src-ok", "2026-10-14T08:00:00Z")}, 1);
        incomplete.m_scope.m_bInventoryScanComplete = false;
        incomplete.m_scope.m_bIsolationCheckComplete = false;
        const AnnotationGroupSelection result =
            selectBatchRoundRobinV1(incomplete).m_vecGroups.front();
        check(result.m_eStatus == GroupStatus::kBothScopesIncomplete,
              "双范围不完整：显式状态");
    }
}

void testProtectedTupleExpansionAndValidation() {
    {
        // 受保护 episode 的 batch/source 全局展开：同批次、同源邻居即使属于
        // 不同分组和不同 ID，也不能从另一个分组泄漏。
        std::vector<EpisodeRecord> vecInventory;
        vecInventory.push_back(makeRecord("e-prot", "batch-shared", "src-shared",
                                          "2026-10-14T08:00:00Z", "pick_cup", "table_01"));
        vecInventory.push_back(makeRecord("e-neighbor-batch", "batch-shared", "src-other",
                                          "2026-10-14T08:00:00Z", "pick_cup", "table_02"));
        vecInventory.push_back(makeRecord("e-neighbor-source", "batch-other", "src-shared",
                                          "2026-10-14T08:00:00Z", "pick_cup", "table_02"));
        vecInventory.push_back(makeRecord("e-unrelated", "batch-u", "src-u",
                                          "2026-10-14T08:00:00Z", "pick_cup", "table_02"));

        ActiveLearningSelectionInput input =
            makeInput(std::move(vecInventory), 1, "pick_cup", "table_01");
        input.m_vecGroups.push_back(AnnotationGroupRequest{"pick_cup", "table_02", 2});
        input.m_protected.m_vecProtectedEpisodes.push_back(
            ProtectedEpisodeTuple{"e-prot", "batch-shared", "src-shared"});

        const ActiveLearningSelectionPlan plan = selectBatchRoundRobinV1(input);
        const AnnotationGroupSelection &first = plan.m_vecGroups[0];
        const AnnotationGroupSelection &second = plan.m_vecGroups[1];
        check(first.m_vecSelected.empty(), "保护展开：原分组不选受保护 episode");
        checkItem(first, 0, SelectionDisposition::kExcluded,
                  ExclusionReason::kProtectedMembership,
                  "保护展开：episode 本身受保护");
        checkShortfall(first, 1, "保护展开：原分组显示短缺");

        checkSelectedIds(second, {"e-unrelated"},
                         "保护展开：同批次/同源邻居不泄漏，仅无关项可选中");
        checkItem(second, 1, SelectionDisposition::kExcluded,
                  ExclusionReason::kProtectedMembership,
                  "保护展开：不同分组同批次邻居受保护");
        checkItem(second, 2, SelectionDisposition::kExcluded,
                  ExclusionReason::kProtectedMembership,
                  "保护展开：不同分组同源邻居受保护");
        checkShortfall(second, 1, "保护展开：邻居不补足额度");
    }
    {
        ActiveLearningSelectionInput input =
            makeInput({makeRecord("e-ok", "batch-a", "src-a", "2026-10-14T08:00:00Z")}, 1);
        input.m_protected.m_vecProtectedEpisodes.push_back(
            ProtectedEpisodeTuple{"e-ok", "", "src-a"});
        const AnnotationGroupSelection group =
            selectBatchRoundRobinV1(input).m_vecGroups.front();
        check(group.m_eStatus == GroupStatus::kIsolationScopeIncomplete,
              "保护完整性：空白三元组即使 flag=true 仍失败关闭");
        check(group.m_vecSelected.empty(), "保护完整性：空白三元组不选中");
        check(!group.m_optAnnotationShortfall.has_value(),
              "保护完整性：空白三元组不声称短缺");
        checkItem(group, 0, SelectionDisposition::kNotEvaluated,
                  ExclusionReason::kIsolationScopeIncomplete,
                  "保护完整性：空白三元组逐项未评估");
    }
    {
        ActiveLearningSelectionInput input =
            makeInput({makeRecord("e-ok", "batch-a", "src-a", "2026-10-14T08:00:00Z")}, 1);
        input.m_protected.m_vecProtectedEpisodes.push_back(
            ProtectedEpisodeTuple{"", "batch-a", "src-a"});
        const AnnotationGroupSelection group =
            selectBatchRoundRobinV1(input).m_vecGroups.front();
        check(group.m_eStatus == GroupStatus::kIsolationScopeIncomplete,
              "保护完整性：缺失 episode 身份失败关闭");
    }
    {
        ActiveLearningSelectionInput input =
            makeInput({makeRecord("e-ok", "batch-a", "src-a", "2026-10-14T08:00:00Z")}, 1);
        input.m_protected.m_vecProtectedEpisodes.push_back(
            ProtectedEpisodeTuple{"e-ok", "batch-a", "src-a"});
        input.m_protected.m_vecProtectedEpisodes.push_back(
            ProtectedEpisodeTuple{"e-ok", "batch-b", "src-a"});
        const AnnotationGroupSelection group =
            selectBatchRoundRobinV1(input).m_vecGroups.front();
        check(group.m_eStatus == GroupStatus::kIsolationScopeIncomplete,
              "保护完整性：重复三元组冲突失败关闭");
    }
    {
        ActiveLearningSelectionInput input =
            makeInput({makeRecord("e-ok", "batch-a", "src-a", "2026-10-14T08:00:00Z")}, 1);
        input.m_protected.m_vecProtectedEpisodes.push_back(
            ProtectedEpisodeTuple{"e-ok", "batch-x", "src-a"});
        const AnnotationGroupSelection group =
            selectBatchRoundRobinV1(input).m_vecGroups.front();
        check(group.m_eStatus == GroupStatus::kIsolationScopeIncomplete,
              "保护完整性：与库存批次不一致失败关闭");
    }
    {
        ActiveLearningSelectionInput input =
            makeInput({makeRecord("e-ok", "batch-a", "src-a", "2026-10-14T08:00:00Z")}, 1);
        input.m_protected.m_vecProtectedEpisodes.push_back(
            ProtectedEpisodeTuple{"e-absent", "batch-absent", "src-absent"});
        const AnnotationGroupSelection group =
            selectBatchRoundRobinV1(input).m_vecGroups.front();
        check(group.m_eStatus == GroupStatus::kComplete,
              "保护完整性：已解析但不在当前库存的保护身份允许");
        checkSelectedIds(group, {"e-ok"}, "保护完整性：未命中的保护项不误伤库存");
        checkShortfall(group, 0, "保护完整性：允许项正常计额度");
    }
    {
        // 两个分组共享未受保护批次但 source 不同：不得仅因共享 batch 制造冲突。
        std::vector<EpisodeRecord> vecInventory;
        vecInventory.push_back(makeRecord("e-shared-batch-a", "batch-shared", "src-s1",
                                          "2026-10-14T08:00:00Z", "pick_cup", "table_01"));
        vecInventory.push_back(makeRecord("e-shared-batch-b", "batch-shared", "src-s2",
                                          "2026-10-14T08:00:00Z", "pick_cup", "table_02"));
        ActiveLearningSelectionInput input =
            makeInput(std::move(vecInventory), 1, "pick_cup", "table_01");
        input.m_vecGroups.push_back(AnnotationGroupRequest{"pick_cup", "table_02", 1});
        const ActiveLearningSelectionPlan plan = selectBatchRoundRobinV1(input);
        checkSelectedIds(plan.m_vecGroups[0], {"e-shared-batch-a"},
                         "保护边界：共享非保护批次不误判冲突（组 1）");
        checkSelectedIds(plan.m_vecGroups[1], {"e-shared-batch-b"},
                         "保护边界：共享非保护批次不误判冲突（组 2）");
    }
}

void testProtectedRelationshipExpansion() {
    std::vector<EpisodeRecord> vecInventory;
    vecInventory.push_back(makeRecord("e-protected", "batch-a", "source-s",
                                      "2026-10-14T08:00:00Z"));
    vecInventory.push_back(makeRecord("e-await-src", "batch-b", "source-s",
                                      "2026-10-14T08:00:00Z"));
    EpisodeRecord approvedSource =
        makeRecord("e-approved-src", "batch-c", "source-s", "2026-10-14T08:00:00Z");
    approvedSource.m_eReviewEligibility = ReviewEligibility::kApproved;
    vecInventory.push_back(approvedSource);
    vecInventory.push_back(makeRecord("e-same-batch", "batch-a", "source-other",
                                      "2026-10-14T08:00:00Z"));
    vecInventory.push_back(makeRecord("e-unrelated", "batch-u", "source-u",
                                      "2026-10-14T08:00:00Z"));
    EpisodeRecord approvedOk =
        makeRecord("e-approved-ok", "batch-v", "source-v", "2026-10-14T08:00:00Z");
    approvedOk.m_eReviewEligibility = ReviewEligibility::kApproved;
    vecInventory.push_back(approvedOk);

    ActiveLearningSelectionInput input = makeInput(std::move(vecInventory), 2);
    input.m_protected.m_vecProtectedEpisodes.push_back(
        ProtectedEpisodeTuple{"e-protected", "batch-a", "source-s"});

    const AnnotationGroupSelection group =
        selectBatchRoundRobinV1(input).m_vecGroups.front();
    checkSelectedIds(group, {"e-unrelated"},
                     "保护关系展开：同源/同批次邻居不进入名单，无关项可选");
    checkItem(group, 0, SelectionDisposition::kExcluded,
              ExclusionReason::kProtectedMembership, "保护关系展开：受保护成员排除");
    checkItem(group, 1, SelectionDisposition::kExcluded,
              ExclusionReason::kProtectedMembership,
              "保护关系展开：另一批次同源待标注邻居排除");
    checkItem(group, 2, SelectionDisposition::kExcluded,
              ExclusionReason::kProtectedMembership,
              "保护关系展开：另一批次同源 approved 邻居排除且不复用");
    checkItem(group, 3, SelectionDisposition::kExcluded,
              ExclusionReason::kProtectedMembership,
              "保护关系展开：同批次不同源邻居排除");
    check(group.m_vecReuseRecommendations.size() == 1 &&
              group.m_vecReuseRecommendations.front().m_strEpisodeId == "e-approved-ok",
          "保护关系展开：仅无关 approved 项生成复用建议");
    checkShortfall(group, 1, "保护关系展开：不借受保护邻居补额度");
}

void testLargeOnePerBatchOrder() {
    constexpr std::size_t kBatchCount = 256;
    std::vector<EpisodeRecord> vecInventory;
    std::vector<std::string> vecExpected;
    vecInventory.reserve(kBatchCount);
    vecExpected.reserve(kBatchCount);
    for (std::size_t nIndex = 0; nIndex < kBatchCount; ++nIndex) {
        std::string strSuffix = std::to_string(nIndex);
        if (nIndex < 10) {
            strSuffix = "00" + strSuffix;
        } else if (nIndex < 100) {
            strSuffix = "0" + strSuffix;
        }
        const std::string strBatch = "batch-" + strSuffix;
        vecExpected.push_back("e-" + strBatch);
        vecInventory.push_back(makeRecord("e-" + strBatch, strBatch, "src-" + strBatch,
                                          "2026-10-14T08:00:00Z"));
    }
    std::reverse(vecInventory.begin(), vecInventory.end());

    const AnnotationGroupSelection group =
        selectBatchRoundRobinV1(makeInput(std::move(vecInventory), kBatchCount))
            .m_vecGroups.front();
    checkSelectedIds(group, vecExpected, "大规模单条批次：按批次 ID 精确轮转");
    checkRanksSequential(group, "大规模单条批次：rank 连续");
    checkShortfall(group, 0, "大规模单条批次：额度满足");
}

void testReviewEligibilityAndReuse() {
    std::vector<EpisodeRecord> vecInventory;
    vecInventory.push_back(makeRecord("e-app-unused", "batch-a", "src-app", "2026-10-14T08:00:00Z"));
    EpisodeRecord approvedDup = makeRecord("e-app-dup", "batch-b", "src-app", "2026-10-14T08:00:00Z");
    approvedDup.m_eReviewEligibility = ReviewEligibility::kApproved;
    vecInventory.push_back(approvedDup);
    EpisodeRecord approvedUsed =
        makeRecord("e-app-used", "batch-c", "src-used", "2026-10-14T08:00:00Z");
    approvedUsed.m_eReviewEligibility = ReviewEligibility::kApproved;
    vecInventory.push_back(approvedUsed);
    EpisodeRecord approvedPriority =
        makeRecord("e-app-priority", "batch-d", "src-priority", "2026-10-14T08:00:00Z");
    approvedPriority.m_eReviewEligibility = ReviewEligibility::kApproved;
    vecInventory.push_back(approvedPriority);
    vecInventory.push_back(
        makeRecord("e-eligible-priority", "batch-e", "src-priority", "2026-10-14T08:00:00Z"));
    EpisodeRecord pending =
        makeRecord("e-pending", "batch-f", "src-pending", "2026-10-14T08:00:00Z");
    pending.m_eReviewEligibility = ReviewEligibility::kPendingEvidence;
    vecInventory.push_back(pending);
    EpisodeRecord rejected =
        makeRecord("e-rejected", "batch-g", "src-rejected", "2026-10-14T08:00:00Z");
    rejected.m_eReviewEligibility = ReviewEligibility::kRejected;
    vecInventory.push_back(rejected);
    EpisodeRecord invalid =
        makeRecord("e-invalid", "batch-h", "src-invalid", "2026-10-14T08:00:00Z");
    invalid.m_eReviewEligibility = ReviewEligibility::kInvalid;
    vecInventory.push_back(invalid);
    vecInventory.push_back(makeRecord("e-eligible-ok", "batch-i", "src-ok", "2026-10-14T08:00:00Z"));

    // e-app-unused is approved unused；其它 approved 均需显式设成 approved。
    vecInventory[0].m_eReviewEligibility = ReviewEligibility::kApproved;

    ActiveLearningSelectionInput input = makeInput(std::move(vecInventory), 5);
    input.m_useEvidence.m_setConsumedEpisodeIds.insert("e-app-used");

    const AnnotationGroupSelection group =
        selectBatchRoundRobinV1(input).m_vecGroups.front();
    check(group.m_vecReuseRecommendations.size() == 2, "复用：同源去重后两条建议");
    check(group.m_vecReuseRecommendations[0].m_strEpisodeId == "e-app-unused",
          "复用：第一条按批次/时间稳定排序");
    check(group.m_vecReuseRecommendations[1].m_strEpisodeId == "e-app-priority",
          "复用：第二条按批次/时间稳定排序");
    checkSelectedIds(group, {"e-eligible-ok"}, "复用/评审：approved 不占标注额度");
    checkItem(group, 1, SelectionDisposition::kExcluded,
              ExclusionReason::kReuseSourceDeduplicated, "复用：同源只保留一条建议");
    checkItem(group, 2, SelectionDisposition::kExcluded,
              ExclusionReason::kApprovedNotReusable, "复用：approved 已使用不生成建议");
    checkItem(group, 4, SelectionDisposition::kExcluded,
              ExclusionReason::kReuseSourcePreferred, "复用：同源待标注让位于复用");
    checkItem(group, 5, SelectionDisposition::kExcluded, ExclusionReason::kPendingEvidence,
              "评审：待补证不进名单");
    checkItem(group, 6, SelectionDisposition::kExcluded, ExclusionReason::kReviewRejected,
              "评审：拒绝不进名单");
    checkItem(group, 7, SelectionDisposition::kExcluded, ExclusionReason::kReviewInvalid,
              "评审：无效不进名单");
    checkShortfall(group, 4, "复用/评审：不把复用或 approved 计入额度");
    check(group.m_u64SelectedCount == 1, "复用/评审：selected_count 只计标注选中");

    {
        ActiveLearningSelectionInput approvedOnly = makeInput(
            {makeRecord("e-app", "batch-a", "src-app", "2026-10-14T08:00:00Z")}, 2);
        approvedOnly.m_vecInventory[0].m_eReviewEligibility = ReviewEligibility::kApproved;
        const AnnotationGroupSelection result =
            selectBatchRoundRobinV1(approvedOnly).m_vecGroups.front();
        check(result.m_vecSelected.empty(), "approved-only：不占标注额度");
        check(result.m_vecReuseRecommendations.size() == 1,
              "approved-only：生成复用建议");
        checkShortfall(result, 2, "approved-only：额度仍显示全额短缺");
    }
}

void testZeroQuotaShortfallAndSameSource() {
    {
        std::vector<EpisodeRecord> vecInventory;
        vecInventory.push_back(makeRecord("e-a", "batch-a", "src-a", "2026-10-14T08:00:00Z"));
        vecInventory.push_back(makeRecord("e-b", "batch-b", "src-b", "2026-10-14T08:00:00Z"));
        const AnnotationGroupSelection group =
            selectBatchRoundRobinV1(makeInput(std::move(vecInventory), 0)).m_vecGroups.front();
        check(group.m_vecSelected.empty(), "零额度：不选中");
        checkShortfall(group, 0, "零额度：shortfall=0");
        checkItem(group, 0, SelectionDisposition::kNotSelected,
                  ExclusionReason::kQuotaExhausted, "零额度：合格项标未选");
        checkItem(group, 1, SelectionDisposition::kNotSelected,
                  ExclusionReason::kQuotaExhausted, "零额度：第二条标未选");
    }
    {
        std::vector<EpisodeRecord> vecInventory;
        vecInventory.push_back(makeRecord("e-a", "batch-a", "src-a", "2026-10-14T08:00:00Z"));
        vecInventory.push_back(makeRecord("e-b", "batch-b", "src-b", "2026-10-14T08:00:00Z"));
        const AnnotationGroupSelection group =
            selectBatchRoundRobinV1(makeInput(std::move(vecInventory), 3)).m_vecGroups.front();
        checkSelectedIds(group, {"e-a", "e-b"}, "额度不足：选中全部合格项");
        checkShortfall(group, 1, "额度不足：固定差额 1");
    }
    {
        std::vector<EpisodeRecord> vecInventory;
        vecInventory.push_back(makeRecord("e-s1", "batch-a", "shared", "2026-10-14T08:00:00Z"));
        vecInventory.push_back(makeRecord("e-s2", "batch-b", "shared", "2026-10-14T08:00:00Z"));
        vecInventory.push_back(makeRecord("e-other", "batch-c", "other", "2026-10-14T08:00:00Z"));
        const AnnotationGroupSelection group =
            selectBatchRoundRobinV1(makeInput(std::move(vecInventory), 3)).m_vecGroups.front();
        checkSelectedIds(group, {"e-s1", "e-other"}, "同源：跨批次也只选一条");
        checkItem(group, 1, SelectionDisposition::kExcluded,
                  ExclusionReason::kSameSourceAlreadySelected,
                  "同源：后到批次标 same_source_already_selected");
        checkShortfall(group, 1, "同源：不重复占额度");
    }
}

void testMissingEvidence() {
    std::vector<EpisodeRecord> vecInventory;
    vecInventory.push_back(makeRecord("e-missing-evidence", "batch-a", "src-1",
                                      "2026-10-14T08:00:00Z"));
    vecInventory.back().m_evidence.m_derived.m_strPackageId.clear();
    vecInventory.push_back(makeRecord("e-missing-version", "batch-b", "src-2",
                                      "2026-10-14T08:00:00Z"));
    vecInventory.back().m_evidence.m_derived.m_optVersion.reset();
    vecInventory.push_back(makeRecord("e-missing-source-evidence", "batch-c", "src-3",
                                      "2026-10-14T08:00:00Z"));
    vecInventory.back().m_evidence.m_sourceEvidence.m_strSha256.clear();
    vecInventory.push_back(makeRecord("e-missing-time", "batch-d", "src-4",
                                      "2026-10-14T08:00:00Z"));
    vecInventory.back().m_optStartedAt.reset();
    vecInventory.push_back(makeRecord("e-missing-source", "batch-e", "",
                                      "2026-10-14T08:00:00Z"));
    vecInventory.push_back(makeRecord("e-missing-batch", "", "src-6",
                                      "2026-10-14T08:00:00Z"));
    vecInventory.push_back(makeRecord("e-missing-original-version", "batch-g", "src-7",
                                      "2026-10-14T08:00:00Z"));
    vecInventory.back().m_evidence.m_original.m_optVersion.reset();

    const AnnotationGroupSelection group =
        selectBatchRoundRobinV1(makeInput(std::move(vecInventory), 7)).m_vecGroups.front();
    check(group.m_vecSelected.empty(), "缺失证据：全部不选中");
    checkItem(group, 0, SelectionDisposition::kExcluded,
              ExclusionReason::kMissingEvidenceIdentity, "缺失证据：派生身份缺失");
    checkItem(group, 1, SelectionDisposition::kExcluded,
              ExclusionReason::kMissingPinnedVersion, "缺失证据：固定版本缺失");
    checkItem(group, 2, SelectionDisposition::kExcluded,
              ExclusionReason::kMissingSourceEvidenceRef, "缺失证据：源证据引用缺失");
    checkItem(group, 3, SelectionDisposition::kExcluded, ExclusionReason::kMissingStartedAt,
              "缺失证据：源时间缺失不用 mtime 代替");
    checkItem(group, 4, SelectionDisposition::kExcluded, ExclusionReason::kMissingSourceGroup,
              "缺失证据：同源身份缺失");
    checkItem(group, 5, SelectionDisposition::kExcluded,
              ExclusionReason::kMissingCollectionBatch, "缺失证据：批次身份缺失");
    checkItem(group, 6, SelectionDisposition::kExcluded,
              ExclusionReason::kMissingPinnedVersion,
              "缺失证据：原始包固定版本缺失");
    checkShortfall(group, 7, "缺失证据：不补足额度");
}

void testCrossGroupSourceConflict() {
    std::vector<EpisodeRecord> vecInventory;
    vecInventory.push_back(makeRecord("e-g1", "batch-a", "shared-source",
                                      "2026-10-14T08:00:00Z", "pick_cup", "table_01"));
    vecInventory.push_back(makeRecord("e-g2", "batch-b", "shared-source",
                                      "2026-10-14T08:00:00Z", "pick_cup", "table_02"));
    ActiveLearningSelectionInput input =
        makeInput(std::move(vecInventory), 1, "pick_cup", "table_01");
    input.m_vecGroups.push_back(AnnotationGroupRequest{"pick_cup", "table_02", 1});

    const ActiveLearningSelectionPlan plan = selectBatchRoundRobinV1(input);
    check(plan.m_vecGroups.size() == 2, "跨组同源：两个分组结果");
    for (const AnnotationGroupSelection &group : plan.m_vecGroups) {
        check(group.m_vecSelected.empty(), "跨组同源：不选中任一组");
        checkShortfall(group, 1, "跨组同源：分别显示额度短缺");
        check(group.m_vecItems.size() == 1, "跨组同源：每组一条记录");
        if (!group.m_vecItems.empty()) {
            checkItem(group, group.m_vecItems.front().m_nRecordIndex,
                      SelectionDisposition::kExcluded,
                      ExclusionReason::kCrossGroupSourceConflict,
                      "跨组同源：显式冲突排除");
        }
    }
}

}  // namespace

int main() {
    testMultipleBatchRanks();
    testTiesAndShuffledInput();
    testDuplicatesAndConflicts();
    testUsageStatuses();
    testProtectionReservationAndScopes();
    testProtectedTupleExpansionAndValidation();
    testProtectedRelationshipExpansion();
    testLargeOnePerBatchOrder();
    testReviewEligibilityAndReuse();
    testZeroQuotaShortfallAndSameSource();
    testMissingEvidence();
    testCrossGroupSourceConflict();

    std::cout << "主动学习选择策略：" << g_nChecks << " 项检查，失败 " << g_nFailures
              << " 项\n";
    return g_nFailures == 0 ? 0 : 1;
}
