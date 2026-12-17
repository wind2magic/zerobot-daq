/**
 * @file engine_lineage_report_blob_replica_unit.cpp
 * @brief CV47 Phase A 副本结果聚合的聚焦单测（纯规则，不读文件/不写状态）。
 */

#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>

#include "engine/lineage_report_blob_replica.h"

namespace {

using sp::engine::lineage_report_blob::ReplicaProof;
using sp::engine::lineage_report_blob_replica::AggregateRequest;
using sp::engine::lineage_report_blob_replica::AggregateResult;
using sp::engine::lineage_report_blob_replica::AggregateStatus;
using sp::engine::lineage_report_blob_replica::Observation;
using sp::engine::lineage_report_blob_replica::ObservationStatus;

int g_nChecks = 0;

void check(bool bCondition, const std::string &strWhat) {
    ++g_nChecks;
    if (!bCondition) {
        std::cerr << "FAIL: " << strWhat << std::endl;
        std::exit(1);
    }
}

Observation durable(const std::string &strNode, bool bFresh) {
    Observation observation;
    observation.m_strNodeId = strNode;
    observation.m_strChunkId = std::string(64, 'a');
    observation.m_u64Generation = 7;
    observation.m_u64Length = 128;
    observation.m_eStatus = bFresh ? ObservationStatus::kDurableFresh
                                   : ObservationStatus::kDurableExisting;
    observation.m_bDurable = true;
    observation.m_bBytesVerified = true;
    observation.m_bFreshCreationProven = bFresh;
    observation.m_bObservedUnderPhysicalLock = bFresh;
    observation.m_bNoExistingFileOrTagBeforeCreate = bFresh;
    observation.m_bFreshCreate = bFresh;
    return observation;
}

Observation failure(const std::string &strNode, ObservationStatus eStatus,
                    const std::string &strDetail) {
    Observation observation;
    observation.m_strNodeId = strNode;
    observation.m_strChunkId = std::string(64, 'a');
    observation.m_u64Generation = 7;
    observation.m_u64Length = 128;
    observation.m_eStatus = eStatus;
    observation.m_strDetail = strDetail;
    return observation;
}

AggregateRequest request(const std::vector<std::string> &vTargets) {
    AggregateRequest aggregate;
    aggregate.m_vFrozenTargets = vTargets;
    aggregate.m_strChunkId = std::string(64, 'a');
    aggregate.m_u64Generation = 7;
    aggregate.m_u64Length = 128;
    return aggregate;
}

}  // namespace

int main() {
    // 1) 2/3 durable fresh + 1 unavailable -> ready, only actual successes register.
    {
        AggregateRequest aggregate = request({"n1", "n2", "n3"});
        aggregate.m_vObservations = {
            durable("n1", true), durable("n2", true),
            failure("n3", ObservationStatus::kUnavailable, "unavailable")};
        const AggregateResult result =
            sp::engine::lineage_report_blob_replica::aggregateObservations(aggregate);
        check(result.m_eStatus == AggregateStatus::kReady, "missing replica quorum ready");
        check(result.m_vDurable == std::vector<std::string>({"n1", "n2"}),
              "missing replica not registered");
        check(result.m_vProofs.size() == 2, "only durable proofs");
        check(result.m_vProofs[0].m_bFreshCreationProven &&
                  result.m_vProofs[0].m_bObservedUnderPhysicalLock &&
                  result.m_vProofs[0].m_bNoExistingFileOrTagBeforeCreate &&
                  result.m_vProofs[0].m_bFreshCreate,
              "fresh proof bits preserved");
    }

    // 2) 2/3 durable existing + 1 insufficient -> ready, existing never fresh.
    {
        AggregateRequest aggregate = request({"n1", "n2", "n3"});
        aggregate.m_vObservations = {
            durable("n1", false), durable("n2", false),
            failure("n3", ObservationStatus::kInsufficientStorage, "insufficient_storage")};
        const AggregateResult result =
            sp::engine::lineage_report_blob_replica::aggregateObservations(aggregate);
        check(result.m_eStatus == AggregateStatus::kReady, "durable existing quorum ready");
        check(result.m_vProofs.size() == 2 && !result.m_vProofs[0].m_bFreshCreationProven,
              "existing durable not fresh");
    }

    // 3) 1/3 durable + 2 insufficient -> 507, no writes/proofs.
    {
        AggregateRequest aggregate = request({"n1", "n2", "n3"});
        aggregate.m_vObservations = {
            durable("n1", true),
            failure("n2", ObservationStatus::kInsufficientStorage, "insufficient_storage"),
            failure("n3", ObservationStatus::kInsufficientStorage, "insufficient_storage")};
        const AggregateResult result =
            sp::engine::lineage_report_blob_replica::aggregateObservations(aggregate);
        check(result.m_eStatus == AggregateStatus::kInsufficientStorage,
              "insufficient replicas 507");
        check(result.m_vDurable.empty() && result.m_vProofs.empty(), "507 no registration");
    }

    // 4) 1/3 durable + 2 conflict -> conflict, no writes/proofs.
    {
        AggregateRequest aggregate = request({"n1", "n2", "n3"});
        aggregate.m_vObservations = {
            durable("n1", true),
            failure("n2", ObservationStatus::kConflict, "existing_bytes_not_verified"),
            failure("n3", ObservationStatus::kConflict, "stage_not_exact")};
        const AggregateResult result =
            sp::engine::lineage_report_blob_replica::aggregateObservations(aggregate);
        check(result.m_eStatus == AggregateStatus::kConflict, "conflict below quorum");
        check(result.m_vDurable.empty() && result.m_vProofs.empty(),
              "conflict no registration");
    }

    // 5) pause wins over an old-attempt durable quorum.
    {
        AggregateRequest aggregate = request({"n1", "n2", "n3"});
        aggregate.m_vObservations = {
            durable("n1", false), durable("n2", false),
            failure("n3", ObservationStatus::kConflict, "placement_write_paused")};
        const AggregateResult result =
            sp::engine::lineage_report_blob_replica::aggregateObservations(aggregate);
        check(result.m_eStatus == AggregateStatus::kUnavailable,
              "pause not publishable");
        check(result.m_strReason == "placement_write_paused", "pause reason preserved");
        check(result.m_vDurable.empty() && result.m_vProofs.empty(),
              "pause no registration");
    }

    // 6) existing durable carrying fresh bits is a conflict, never a fresh proof.
    {
        AggregateRequest aggregate = request({"n1", "n2", "n3"});
        Observation bad = durable("n1", false);
        bad.m_bFreshCreationProven = true;
        aggregate.m_vObservations = {
            bad, failure("n2", ObservationStatus::kUnavailable, "unavailable"),
            failure("n3", ObservationStatus::kUnavailable, "unavailable")};
        const AggregateResult result =
            sp::engine::lineage_report_blob_replica::aggregateObservations(aggregate);
        check(result.m_eStatus == AggregateStatus::kConflict,
              "existing fresh-bit contradiction conflict");
        check(result.m_vProofs.empty(), "contradiction not registered");
    }

    // 7) all-existing quorum: durable but no fresh proof.
    {
        AggregateRequest aggregate = request({"n1", "n2", "n3"});
        aggregate.m_vObservations = {durable("n1", false), durable("n2", false),
                                     durable("n3", false)};
        const AggregateResult result =
            sp::engine::lineage_report_blob_replica::aggregateObservations(aggregate);
        check(result.m_eStatus == AggregateStatus::kReady, "all existing ready");
        bool bAnyFresh = false;
        for (const ReplicaProof &proof : result.m_vProofs) {
            bAnyFresh = bAnyFresh || proof.m_bFreshCreationProven;
        }
        check(!bAnyFresh, "all existing not fresh");
    }

    // 8) empty observations/targets fail closed.
    {
        AggregateRequest aggregate = request({});
        const AggregateResult result =
            sp::engine::lineage_report_blob_replica::aggregateObservations(aggregate);
        check(result.m_eStatus == AggregateStatus::kConflict, "empty targets fail closed");
    }

    std::cout << "engine_lineage_report_blob_replica_unit: " << g_nChecks
              << " checks passed" << std::endl;
    return 0;
}
