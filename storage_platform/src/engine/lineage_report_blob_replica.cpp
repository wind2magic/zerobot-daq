/**
 * @file lineage_report_blob_replica.cpp
 * @brief CV47 Phase A 精确副本结果的纯聚合实现。
 */

#include "engine/lineage_report_blob_replica.h"

#include <algorithm>
#include <cstddef>
#include <utility>

#include "engine/types.h"

namespace sp::engine::lineage_report_blob_replica {

namespace {

bool hasFreshBits(const Observation &observation) {
    return observation.m_bFreshCreationProven ||
           observation.m_bObservedUnderPhysicalLock ||
           observation.m_bNoExistingFileOrTagBeforeCreate || observation.m_bFreshCreate;
}

}  // namespace

AggregateResult aggregateObservations(const AggregateRequest &request) {
    AggregateResult result;
    const auto reject = [&result](AggregateStatus eStatus, std::string strReason) {
        result.m_eStatus = eStatus;
        result.m_strReason = std::move(strReason);
        result.m_vDurable.clear();
        result.m_vProofs.clear();
        return result;
    };
    if (request.m_vFrozenTargets.empty() || request.m_vObservations.empty()) {
        return reject(AggregateStatus::kConflict, "replica_observations_empty");
    }
    bool bConflict = false;
    bool bInsufficient = false;
    bool bUnavailable = false;
    bool bPlacementPaused = false;
    for (const std::string &strTarget : request.m_vFrozenTargets) {
        const auto iter = std::find_if(
            request.m_vObservations.begin(), request.m_vObservations.end(),
            [&strTarget](const Observation &observation) {
                return observation.m_strNodeId == strTarget;
            });
        if (iter == request.m_vObservations.end()) {
            bUnavailable = true;
            continue;
        }
        const Observation &observation = *iter;
        if (observation.m_eStatus == ObservationStatus::kConflict) {
            if (observation.m_strDetail == "placement_write_paused" ||
                observation.m_strDetail == "placement_context_mismatch") {
                bPlacementPaused = true;
            }
            bConflict = true;
            continue;
        }
        if (observation.m_eStatus == ObservationStatus::kInsufficientStorage) {
            bInsufficient = true;
            continue;
        }
        if (observation.m_eStatus == ObservationStatus::kUnavailable) {
            bUnavailable = true;
            continue;
        }
        const bool bFresh = observation.m_eStatus == ObservationStatus::kDurableFresh;
        if (!observation.m_bDurable || !observation.m_bBytesVerified ||
            observation.m_strChunkId != request.m_strChunkId ||
            observation.m_u64Generation != request.m_u64Generation ||
            observation.m_u64Length != request.m_u64Length) {
            bConflict = true;
            continue;
        }
        if (bFresh) {
            if (!observation.m_bFreshCreationProven ||
                !observation.m_bObservedUnderPhysicalLock ||
                !observation.m_bNoExistingFileOrTagBeforeCreate ||
                !observation.m_bFreshCreate) {
                bConflict = true;
                continue;
            }
        } else if (hasFreshBits(observation)) {
            // kDurableExisting/复用结果绝不能携带 fresh 位。
            bConflict = true;
            continue;
        }
        result.m_vDurable.push_back(strTarget);
        lineage_report_blob::ReplicaProof proof;
        proof.m_strNodeId = observation.m_strNodeId;
        proof.m_strChunkId = observation.m_strChunkId;
        proof.m_u64Generation = observation.m_u64Generation;
        proof.m_u64Length = observation.m_u64Length;
        proof.m_bDurable = true;
        proof.m_bBytesVerified = true;
        proof.m_bFreshCreationProven = bFresh;
        if (bFresh) {
            proof.m_bObservedUnderPhysicalLock =
                observation.m_bObservedUnderPhysicalLock;
            proof.m_bNoExistingFileOrTagBeforeCreate =
                observation.m_bNoExistingFileOrTagBeforeCreate;
            proof.m_bFreshCreate = observation.m_bFreshCreate;
        }
        result.m_vProofs.push_back(std::move(proof));
    }
    std::sort(result.m_vDurable.begin(), result.m_vDurable.end());
    result.m_vDurable.erase(
        std::unique(result.m_vDurable.begin(), result.m_vDurable.end()),
        result.m_vDurable.end());
    std::sort(result.m_vProofs.begin(), result.m_vProofs.end(),
              [](const lineage_report_blob::ReplicaProof &left,
                 const lineage_report_blob::ReplicaProof &right) {
                  return left.m_strNodeId < right.m_strNodeId;
              });
    // 写暂停优先于旧 attempt 留下的任何 durable quorum。
    if (bPlacementPaused) {
        return reject(AggregateStatus::kUnavailable, "placement_write_paused");
    }
    const std::size_t nQuorum = std::min<std::size_t>(
        static_cast<std::size_t>(kMinDurableReplicas),
        request.m_vFrozenTargets.size());
    if (result.m_vDurable.size() >= nQuorum) {
        result.m_eStatus = AggregateStatus::kReady;
        result.m_strReason = "durable_quorum_met";
        return result;
    }
    if (bInsufficient) {
        return reject(AggregateStatus::kInsufficientStorage, "insufficient_storage");
    }
    if (bConflict) {
        return reject(AggregateStatus::kConflict, "stage_replica_conflict");
    }
    return reject(AggregateStatus::kUnavailable,
                  bUnavailable ? "stage_replica_unavailable"
                               : "durable_quorum_not_reached");
}

}  // namespace sp::engine::lineage_report_blob_replica
