#pragma once

/**
 * @file lineage_report_blob_replica.h
 * @brief CV47 Phase A 精确副本结果的纯聚合规则（可单测，不读文件/不写状态）。
 *
 * 物理写入由 `DistributedEngine::lineageWriteReportBlobStageReplicas` 完成（本地复用
 * `onStoreReportBlobStageChunk`，远端走 `NodeRpcTransport::writeReportBlobStageChunk`）。
 * 本文件只决定：
 *   - 哪些冻结目标的实际结果可以登记为 durable（缺席/冲突/容量不足/不可达一律不登记）；
 *   - durable 是否覆盖 `min(kMinDurableReplicas, target_count)`；
 *   - 复用既有 `kDurableExisting` 绝不携带 fresh 位，只有 `kDurableFresh` 才可能携带；
 *   - 写暂停优先于任何旧 attempt 留下的 durable quorum。
 *
 * Phase B 在同一 CV47 chunk-commit apply 批次里消费 proofs 并落 gc eligibility；Phase A
 * 只传输、不落盘 fresh 证明。
 */

#include <cstdint>
#include <string>
#include <vector>

#include "engine/lineage_report_blob.h"

namespace sp::engine::lineage_report_blob_replica {

enum class ObservationStatus {
    kDurableExisting,
    kDurableFresh,
    kConflict,
    kInsufficientStorage,
    kUnavailable,
};

struct Observation {
    std::string m_strNodeId;
    std::string m_strChunkId;
    uint64_t m_u64Generation = 0;
    uint64_t m_u64Length = 0;
    ObservationStatus m_eStatus = ObservationStatus::kUnavailable;
    bool m_bDurable = false;
    bool m_bFreshCreationProven = false;
    bool m_bObservedUnderPhysicalLock = false;
    bool m_bNoExistingFileOrTagBeforeCreate = false;
    bool m_bFreshCreate = false;
    bool m_bBytesVerified = false;
    std::string m_strDetail;
};

struct AggregateRequest {
    std::vector<std::string> m_vFrozenTargets;
    std::string m_strChunkId;
    uint64_t m_u64Generation = 0;
    uint64_t m_u64Length = 0;
    std::vector<Observation> m_vObservations;
};

enum class AggregateStatus {
    kReady,
    kInsufficientStorage,
    kConflict,
    kUnavailable,
};

struct AggregateResult {
    AggregateStatus m_eStatus = AggregateStatus::kUnavailable;
    std::string m_strReason;
    std::vector<std::string> m_vDurable;
    std::vector<lineage_report_blob::ReplicaProof> m_vProofs;
};

AggregateResult aggregateObservations(const AggregateRequest &request);

}  // namespace sp::engine::lineage_report_blob_replica
