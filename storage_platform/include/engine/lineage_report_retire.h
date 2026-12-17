#pragma once

/**
 * @file lineage_report_retire.h
 * @brief §13.3.1 Phase B 报告 Blob 的有界退役/完成规划器。
 *
 * 本文件只规划/施加新键，不修改共享 command/apply/chunk 头。Phase B 的硬前提：
 *   - owner 必须是 `PURGED`、`gc_eligible=true`、`adopted=false`，且墓碑 revision 与
 *     owner 的 `purged_revision` 一致；
 *   - 每个冻结目标副本都必须有显式的 **affirmative fresh creation** 证明：在持有该目标
 *     的 per-chunk 物理锁时观察到“创建前无既有文件/侧车 tag”，随后以 stage reservation
 *     精确创建并逐字节核验。普通 `writeChunk` 成功、复用既有文件、恢复/重试后的猜测都
 *     不是证明；缺证明时整对象与 hold 保留。
 *   - 权威引用检查、GC v2 启用与既有 pending 判据全部通过后，才在同一批交换
 *     tombstone/max_gc/pending/删除记录/owner RETIRING。
 *
 * 完成（completion）只在所有冻结目标的退役结果都被现有 `ChunkRetireOutcome` 判据确认，
 * 且该块的 pending 已清空时，才把 retire 记录与 owner 推进到 RETIRED。
 *
 * ownership 的共享解码器目前只认 HELD/PURGED；本模块的 RETIRING/RETIRED 形状需要由
 * ownership 所属 lane 扩展后才能被通用审计读取。此边界在最终报告中列为接入点。
 */

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "common/jsonutil.h"
#include "engine/chunkretire.h"
#include "engine/lineage_report_ownership.h"
#include "engine/metastate.h"

namespace sp::engine::lineage_report_retire {

inline constexpr char kRetireKeyPrefix[] = "lineage/report-retire/";
inline constexpr char kRetireByChunkKeyPrefix[] = "lineage/report-retire-by-chunk/";
inline constexpr char kRetireCmdLastApplyKey[] = "lineage/report-retire-cmd-apply";
inline constexpr char kRetireCompleteLastApplyKey[] = "lineage/report-retire-complete-apply";
inline constexpr char kFreshProofKeyPrefix[] = "lineage/report-fresh/";
inline constexpr uint64_t kFreshProofSchema = 1;
inline constexpr char kReportBlobRetireGateFeatureKey[] =
    "feature/report_blob_retire_v1";
inline constexpr uint64_t kRetireSchema = 1;
inline constexpr char kOwnerStateRetiring[] = "RETIRING";
inline constexpr char kOwnerStateRetired[] = "RETIRED";

std::string retireKey(const std::string &strBlobId);
/** @brief exact (chunk, generation) -> retire identity point index. */
std::string retireByChunkKey(const std::string &strChunkId, uint64_t u64Generation);
/** @brief Phase B 独立 opt-in gate 的严格状态（激活 id/fingerprint 用于 CAS/回放）。 */
struct RetireGateState {
    bool m_bPresent = false;
    bool m_bEnabled = false;
    uint64_t m_u64Schema = 0;
    int64_t m_i64ActivatedAtMs = 0;
    std::string m_strActivationId;
    std::string m_strFingerprint;
    std::string m_strRaw;
};

bool readReportBlobRetireGateState(MetaState &meta, RetireGateState &state,
                                   std::string &strError);
std::string encodeReportBlobRetireGateMarker(int64_t i64ActivatedAtMs,
                                             const std::string &strActivationId,
                                             const std::string &strFingerprint);
/** @brief 简化读取；缺键=false，损坏=false 且 pbOk=false。 */
bool readReportBlobRetireGate(MetaState &meta, bool *pbOk);

/** @brief 单目标副本的 fresh-creation 证明；由未来 stage 专用写入口在块锁内产生。 */
struct FreshReplicaProof {
    std::string m_strProjectId;
    std::string m_strQueryId;
    std::string m_strBlobId;
    std::string m_strReplica;
    std::string m_strChunkId;
    /** @brief 精确 stage epoch；证明与哪个 STAGE 绑定。 */
    uint64_t m_u64StageGeneration = 0;
    uint64_t m_u64Generation = 0;
    uint64_t m_u64Length = 0;
    bool m_bObservedUnderPhysicalLock = false;
    bool m_bNoExistingFileOrTagBeforeCreate = false;
    bool m_bFreshCreate = false;
    bool m_bBytesVerified = false;
};

/** @brief 授权结果由现有 engine 授权路径算出；本层不读请求体身份。 */
struct RetireAuthorization {
    std::string m_strProjectId;
    bool m_bCanWrite = false;
};

struct RetireRequest {
    std::string m_strProjectId;
    std::string m_strQueryId;
    std::string m_strBlobId;
    uint64_t m_u64ApplyIndex = 0;
    int64_t m_i64NowMs = 0;
    /** @brief 完整 owner 值 CAS；必须等于当前 durable owner 原始字节。 */
    std::string m_strExpectedOwnerValue;
    /** @brief 权威引用扫描的硬上限；触顶 fail closed（保留对象/hold）。 */
    uint64_t m_u64AuthorityMaxEntries = 100000;
    uint64_t m_u64AuthorityPageSize = 256;
    RetireAuthorization m_auth;
};

/** @brief 每个 (blob, chunk generation, replica) 的持久 fresh-creation 证明键。 */
std::string freshProofKey(const std::string &strBlobId, uint64_t u64Generation,
                          const std::string &strReplica);
std::string encodeFreshReplicaProof(const FreshReplicaProof &proof);
std::optional<FreshReplicaProof> decodeFreshReplicaProof(std::string_view vRaw,
                                                         std::string *pstrReason = nullptr);
/** @brief 供 stage 专用写路径与测试在同一批追加 proof 记录（无 CAS，仅构造写入）。 */
MetaState::RawWrite buildFreshReplicaProofWrite(const FreshReplicaProof &proof);

/** @brief 条件 fresh-proof 写入：已有同值幂等、异值/坏值冲突；重试不得覆盖。 */
enum class FreshProofWriteStatus { kReady, kExistingSame, kConflict, kStorageFailure };
struct FreshProofWriteOutcome {
    FreshProofWriteStatus m_eStatus = FreshProofWriteStatus::kConflict;
    std::string m_strReason;
    MetaState::RawWrite m_write;
};

FreshProofWriteOutcome planFreshProofWrite(MetaState &meta,
                                          const FreshReplicaProof &proof);

/** @brief `lineage/report-retire/<seg(blob)>` 的精确值。 */
struct RetireRecord {
    std::string m_strProjectId;
    std::string m_strQueryId;
    std::string m_strBlobId;
    std::string m_strReportSha256;
    uint64_t m_u64SizeBytes = 0;
    uint64_t m_u64OwnerGeneration = 0;
    uint64_t m_u64PurgedRevision = 0;
    std::string m_strChunkId;
    uint64_t m_u64ChunkGeneration = 0;
    uint64_t m_u64ChunkLength = 0;
    int64_t m_i64DeletedAtMs = 0;
    std::vector<std::string> m_vTargetReplicas;
    std::string m_strState;
};

std::string encodeRetireRecord(const RetireRecord &record);
std::optional<RetireRecord> decodeRetireRecord(std::string_view vRaw,
                                               std::string *pstrReason = nullptr);

enum class RetireStatus {
    kOk,
    kNotEligible,
    kOwnerConflict,
    kTombstoneConflict,
    kObjectConflict,
    kHoldConflict,
    kChunkConflict,
    kChunkGenerationConflict,
    kChunkRefConflict,
    kStageConflict,
    kAuthorityIncomplete,
    kFreshProofMissing,
    kFreshProofConflict,
    kGcV2Disabled,
    kPendingConflict,
    kPendingNotDrained,
    kCompletionProofMissing,
    kStorageFailure,
    kInvalidRequest,
};

struct RetireOutcome {
    RetireStatus m_eStatus = RetireStatus::kInvalidRequest;
    std::string m_strReason;
    RetireRecord m_record;
    std::vector<MetaState::RawWrite> m_vWrites;
};

/** @brief 只规划，不落盘；失败时 `m_vWrites` 为空。 */
RetireOutcome planRetire(MetaState &meta, const RetireRequest &request);

/** @brief 规划并原子 apply；失败时状态不变。 */
RetireOutcome retire(MetaState &meta, const RetireRequest &request);

/** @brief 单个冻结目标的完成证明；generation 必须等于 retire 记录中的精确代际。 */
struct ReplicaRetireOutcome {
    std::string m_strReplica;
    uint64_t m_u64Generation = 0;
    ChunkRetireOutcome m_eOutcome = ChunkRetireOutcome::kUnknown;
};

struct RetireCompletionRequest {
    std::string m_strProjectId;
    std::string m_strBlobId;
    std::string m_strChunkId;
    uint64_t m_u64ChunkGeneration = 0;
    uint64_t m_u64OwnerGeneration = 0;
    /** @brief 完整 retire 记录值与 owner 值 CAS。 */
    std::string m_strExpectedRetireValue;
    std::string m_strExpectedOwnerValue;
    std::vector<ReplicaRetireOutcome> m_vReplicaOutcomes;
};

struct RetireCompletionOutcome {
    RetireStatus m_eStatus = RetireStatus::kInvalidRequest;
    std::string m_strReason;
    std::vector<MetaState::RawWrite> m_vWrites;
};

/** @brief 只规划；pending 未清空、缺任一目标确认或 owner 不是 RETIRING 时不写。 */
RetireCompletionOutcome planRetireCompletion(MetaState &meta,
                                             const RetireCompletionRequest &request);

/** @brief 规划并原子 apply。 */
RetireCompletionOutcome completeRetire(MetaState &meta,
                                       const RetireCompletionRequest &request);

/** @brief apply 分支的无状态结果；applyLineageCommand 负责 auth/idempotency/watermark。 */
struct CommandApplyOutcome {
    bool m_bOk = false;
    bool m_bStorageFailure = false;
    std::string m_strCode;
    std::string m_strMessage;
    Json m_jsResponse = Json::object();
};

CommandApplyOutcome applyRetireCommand(MetaState &meta, const Json &jsCmd,
                                       uint64_t u64ApplyIndex);
CommandApplyOutcome applyRetireCompletionCommand(MetaState &meta, const Json &jsCmd,
                                                 uint64_t u64ApplyIndex);

/** @brief CV47 apply 幂等检查点读写：同一 write batch 内原子落盘 response。 */
bool readApplyCheckpoint(MetaState &meta, const std::string &strKey,
                         uint64_t u64ApplyIndex, bool &bMatched,
                         Json &jsCachedResponse, std::string &strError);
MetaState::RawWrite makeApplyCheckpointWrite(const std::string &strKey,
                                             uint64_t u64ApplyIndex,
                                             const Json &jsResponse);

}  // namespace sp::engine::lineage_report_retire
