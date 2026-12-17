/**
 * @file placement_auto.cpp
 * @brief 自动 Placement 的纯确定性容量判定与投影计算。
 */

#include "engine/placement_auto.h"

#include <algorithm>
#include <limits>
#include <set>

namespace sp {
namespace engine {
namespace {

// 严格小于 80%：used * 5 < capacity * 4。先做溢出检查，溢出即 fail-closed。
bool usedStrictlyBelow80(uint64_t u64UsedBytes, uint64_t u64CapacityBytes) {
    if (u64CapacityBytes == 0) {
        return false;
    }
    if (u64UsedBytes > std::numeric_limits<uint64_t>::max() / 5 ||
        u64CapacityBytes > std::numeric_limits<uint64_t>::max() / 4) {
        return false;
    }
    return u64UsedBytes * 5 < u64CapacityBytes * 4;
}

}  // namespace

uint64_t effectiveAutoBandwidthBytesPerSec(uint64_t u64BudgetBytesPerSec,
                                           uint64_t u64RepairCapBytesPerSec) {
    // floor(budget * 30 / 100)，拆成 div/mod 避免乘法溢出。
    const uint64_t u64Whole = u64BudgetBytesPerSec / 100;
    const uint64_t u64Remainder = u64BudgetBytesPerSec % 100;
    uint64_t u64Effective = u64Whole * 30 + (u64Remainder * 30) / 100;
    if (u64RepairCapBytesPerSec > 0) {
        u64Effective = std::min(u64Effective, u64RepairCapBytesPerSec);
    }
    return u64Effective;
}

uint64_t effectiveAutoLocalCap(uint64_t u64FrozenBudgetBytesPerSec,
                               uint64_t u64LiveRepairCapBytesPerSec) {
    // 从冻结预算重算：floor(预算*30%)，仅当前修复 cap>0 时再取较小值。前任 repair 派生
    // 的更严格 effective 不沿用；预算 1..3 派生 0 由调用方 fail-closed。
    return effectiveAutoBandwidthBytesPerSec(u64FrozenBudgetBytesPerSec,
                                             u64LiveRepairCapBytesPerSec);
}

bool eligibilityUsedRatioStrictlyBelow80(const CapacitySample &sample) {
    if (!sample.m_bValid || sample.m_u64CapacityBytes == 0 ||
        sample.m_u64AvailableBytes > sample.m_u64CapacityBytes) {
        return false;
    }
    const uint64_t u64Used = sample.m_u64CapacityBytes - sample.m_u64AvailableBytes;
    return usedStrictlyBelow80(u64Used, sample.m_u64CapacityBytes);
}

bool sampleEligibleForPlacement(const CapacitySample &sample) {
    return eligibilityUsedRatioStrictlyBelow80(sample);
}

bool collectionWindowWithinFiveSeconds(int64_t i64PhaseStartMonotonicMs,
                                       int64_t i64PhaseEndMonotonicMs) {
    constexpr int64_t kMaxCollectionWindowMs = 5000;
    if (i64PhaseStartMonotonicMs < 0 || i64PhaseEndMonotonicMs < 0 ||
        i64PhaseEndMonotonicMs < i64PhaseStartMonotonicMs) {
        return false;
    }
    return i64PhaseEndMonotonicMs - i64PhaseStartMonotonicMs <= kMaxCollectionWindowMs;
}

bool sampleWithinCollectionWindow(const CapacitySample &sample,
                                  int64_t i64PhaseStartMonotonicMs,
                                  int64_t i64PhaseEndMonotonicMs) {
    if (!collectionWindowWithinFiveSeconds(i64PhaseStartMonotonicMs,
                                           i64PhaseEndMonotonicMs)) {
        return false;
    }
    constexpr int64_t kMaxSampleAgeMs = 5000;
    if (sample.m_i64ReceiptMonotonicMs < i64PhaseStartMonotonicMs ||
        sample.m_i64ReceiptMonotonicMs > i64PhaseEndMonotonicMs) {
        return false;
    }
    return i64PhaseEndMonotonicMs - sample.m_i64ReceiptMonotonicMs <= kMaxSampleAgeMs;
}

AutoPlacementDecision evaluateAutoPlacementTargets(
    const std::vector<std::string> &vCommittedVoters,
    const std::vector<CapacitySample> &vSamples, int64_t i64PhaseStartMonotonicMs,
    int64_t i64PhaseEndMonotonicMs, size_t nReplicaCount) {
    AutoPlacementDecision decision;
    if (vCommittedVoters.empty()) {
        decision.m_strReason = "no_committed_voters";
        return decision;
    }
    if (nReplicaCount == 0) {
        decision.m_strReason = "invalid_replica_count";
        return decision;
    }
    if (!collectionWindowWithinFiveSeconds(i64PhaseStartMonotonicMs,
                                           i64PhaseEndMonotonicMs)) {
        decision.m_strReason = "sample_window_exceeded";
        return decision;
    }

    std::set<std::string> setVoters;
    for (const std::string &strVoter : vCommittedVoters) {
        if (strVoter.empty() || !setVoters.insert(strVoter).second) {
            decision.m_strReason = "invalid_committed_voters";
            return decision;
        }
    }

    // 按节点 ID 建索引；同一 ID 出现两次说明响应/采集循环有歧义，直接失败。
    std::map<std::string, const CapacitySample *> mapSamples;
    for (const CapacitySample &sample : vSamples) {
        if (sample.m_strNodeId.empty() ||
            mapSamples.find(sample.m_strNodeId) != mapSamples.end()) {
            decision.m_strReason = "duplicate_or_empty_sample_identity";
            return decision;
        }
        mapSamples.emplace(sample.m_strNodeId, &sample);
    }

    std::vector<std::string> vTargets;
    vTargets.reserve(vCommittedVoters.size());
    for (const std::string &strVoter : vCommittedVoters) {
        const auto iter = mapSamples.find(strVoter);
        if (iter == mapSamples.end()) {
            // 缺样本或返回身份与查询的 peer 不符（身份不符只会让该 voter 找不到对应样本）。
            decision.m_strReason = "missing_or_identity_mismatch_sample";
            return decision;
        }
        const CapacitySample &sample = *iter->second;
        if (!sampleWithinCollectionWindow(sample, i64PhaseStartMonotonicMs,
                                          i64PhaseEndMonotonicMs)) {
            decision.m_strReason = "stale_sample";
            return decision;
        }
        if (!sample.m_bValid || sample.m_u64CapacityBytes == 0 ||
            sample.m_u64AvailableBytes > sample.m_u64CapacityBytes) {
            decision.m_strReason = "invalid_capacity_sample";
            return decision;
        }
        const uint64_t u64Used = sample.m_u64CapacityBytes - sample.m_u64AvailableBytes;
        if (u64Used > std::numeric_limits<uint64_t>::max() / 5 ||
            sample.m_u64CapacityBytes > std::numeric_limits<uint64_t>::max() / 4) {
            decision.m_strReason = "capacity_overflow";
            return decision;
        }
        if (u64Used * 5 >= sample.m_u64CapacityBytes * 4) {
            // 已用 >=80%：该 voter 不进入目标集合（只有这一种"排除"情形）。
            continue;
        }
        vTargets.push_back(strVoter);
    }

    std::sort(vTargets.begin(), vTargets.end());
    vTargets.erase(std::unique(vTargets.begin(), vTargets.end()), vTargets.end());
    if (vTargets.size() < nReplicaCount) {
        decision.m_strReason = "insufficient_eligible_targets";
        return decision;
    }
    // 共用同一物理文件系统：按节点分别比较容量会低估合计占用，保守 fail-closed。
    std::set<std::string> setFilesystemIds;
    for (const std::string &strTarget : vTargets) {
        const CapacitySample &sample = *mapSamples.find(strTarget)->second;
        if (sample.m_strFilesystemId.empty()) {
            decision.m_strReason = "missing_filesystem_identity";
            return decision;
        }
        if (!setFilesystemIds.insert(sample.m_strFilesystemId).second) {
            decision.m_strReason = "shared_filesystem_risk";
            return decision;
        }
    }
    decision.m_bOk = true;
    decision.m_vTargets = std::move(vTargets);
    return decision;
}

bool projectedTargetCapacityOk(const CapacitySample &sample, uint64_t u64PeakAdditionalBytes,
                               double dMinFreeRatio) {
    if (!sampleEligibleForPlacement(sample)) {
        return false;
    }
    if (u64PeakAdditionalBytes > sample.m_u64AvailableBytes) {
        return false;  // 投影后可用量为负
    }
    const uint64_t u64Used = sample.m_u64CapacityBytes - sample.m_u64AvailableBytes;
    if (u64Used > std::numeric_limits<uint64_t>::max() - u64PeakAdditionalBytes) {
        return false;
    }
    const uint64_t u64ProjectedUsed = u64Used + u64PeakAdditionalBytes;
    if (!usedStrictlyBelow80(u64ProjectedUsed, sample.m_u64CapacityBytes)) {
        return false;
    }
    const uint64_t u64ProjectedAvailable =
        sample.m_u64AvailableBytes - u64PeakAdditionalBytes;
    // 现有 MIN_FREE_RATIO 语义：写入后可用比例不得低于阈值。用 long double 比较，
    // 不做除法截断；非法比例（<0 或 >1）由调用方配置层保证，这里对 >1 自然失败。
    const long double dRatio =
        static_cast<long double>(u64ProjectedAvailable) /
        static_cast<long double>(sample.m_u64CapacityBytes);
    return dRatio >= static_cast<long double>(dMinFreeRatio);
}

bool autoBandwidthPolicyValid(uint64_t u64BudgetBytesPerSec,
                              uint64_t u64EffectiveBytesPerSec) {
    if (u64BudgetBytesPerSec == 0 || u64EffectiveBytesPerSec == 0) {
        return false;
    }
    return u64EffectiveBytesPerSec <=
           effectiveAutoBandwidthBytesPerSec(u64BudgetBytesPerSec, 0);
}

bool addChunkPeakBytes(const Placement &target, const ChunkPlacementInput &chunk,
                       std::map<std::string, uint64_t> &mapPeak, std::string &strReason) {
    if (chunk.m_u32PgId >= kPlacementGroupCount) {
        strReason = "invalid_pg_id";
        return false;
    }
    std::set<std::string> setReplicas;
    if (chunk.m_vReplicaNodes.empty()) {
        strReason = "missing_replica_nodes";
        return false;
    }
    for (const std::string &strNode : chunk.m_vReplicaNodes) {
        if (strNode.empty() || !setReplicas.insert(strNode).second) {
            strReason = "invalid_replica_nodes";
            return false;
        }
    }
    const PlacementGroup group = target.groupForPg(chunk.m_u32PgId);
    if (group.m_vReplicaNodes.empty()) {
        strReason = "empty_target_group";
        return false;
    }
    // worker 会向 group 内每个目标重写一份文件，rename 前旧文件仍在。对每个目标各计一次
    // length 即峰值上界：缺失副本是新增，已存在副本是临时覆盖峰值。
    for (const std::string &strTargetNode : group.m_vReplicaNodes) {
        auto iter = mapPeak.find(strTargetNode);
        const uint64_t u64Existing = iter == mapPeak.end() ? 0 : iter->second;
        if (u64Existing > std::numeric_limits<uint64_t>::max() - chunk.m_u64Length) {
            strReason = "peak_bytes_overflow";
            return false;
        }
        mapPeak[strTargetNode] = u64Existing + chunk.m_u64Length;
    }
    return true;
}

}  // namespace engine
}  // namespace sp
