#pragma once

/**
 * @file lineage_report_blob.h
 * @brief §13.3.1 report Blob 的生产接入核心：STAGE、精确代际落盘/提交、PUBLISH、逻辑 purge。
 *
 * 本文件与实现是**新文件**，不修改共享 command/apply/chunk 头或 CMake。它把已有纯规划层
 * （`lineage_report_stage.h` / `lineage_report_publish.h`）串成一个有界运行时入口：
 *
 *   1. `stage()`：校验 gate 与 placement fence，分配项目内单调 stage generation，构造
 *      stage 行、hold、chunkgen、staging 计数，并同批写入新的 stage-fence 记录。
 *   2. `writeAndCommitLocalChunkForTest()`：测试/开发专用，在 fence 仍精确一致时用真实
 *      ChunkStore 落本地副本并本地 applyBatch。生产必须由 fixed-CV47 replicated apply
 *      安装精确 chunk record；本函数不得用于生产，也不构成 Phase B owned-fresh 证明。
 *   3. `publish()`：再次核对 stage-fence（placement epoch/state/frozen targets），调用
 *      checked PUBLISH 规划器，同一批安装 object/hold/receipt/owner/quota。
 *   4. `purgeLogical()`：只写墓碑、配额递减与 typed owner PURGED；不物理删除对象/块。
 *
 * 授权与幂等沿用现有引擎风格：调用方必须传入已通过现有 engine 授权路径的项目/写权限；
 * 本层不信任请求体里的身份。幂等沿用 `appendIdempotencyWrite` 与同指纹回放。
 *
 * CV 预留：报告 Blob 使用 **CV47**（CV46 投影、CV48 readiness 由其它 lane 持有）。
 *
 * ## 重启重试与 blob 发现
 *
 * - STAGE 在 identity.blob_id 为空时使用 domain-separated project/query/report SHA 派生
 *   确定性 32hex；调用方重复给不同随机 blob 也不会新建 stage。
 * - 每次成功 STAGE 在同一批写 `lineage/report-stage-index/<seg(project)>/<query>` 点索引，
 *   指向已提交 stage 的 blob/generation/fence。重启后的 route 先查该索引，再读精确 stage /
 *   fence，按持久 reservation 恢复；不依赖全局扫描。
 * - 同 query 但 report digest/size/targets/placement epoch 不同 → 安全保留旧 stage 并拒绝，
 *   不换 blob 重开、不覆盖旧字节。
 * - 同 query 已有未登记索引的旧 stage → `kStageIndexMissing`，不新建；legacy 路径另行处理。
 * - 先查同指纹幂等回执与墓碑；命中墓碑返回 410，命中同指纹回执回放，不复活、不新建。
 * - 若当前水位新查询得到不同 digest 且旧字节不可恢复，保留旧 stage/hold 作为安全残留；本层
 *   不合成新 stage 覆盖。
 */

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "common/jsonutil.h"
#include "engine/chunkstore.h"
#include "engine/lineage_report_ownership.h"
#include "engine/lineage_report_publish.h"
#include "engine/lineage_report_stage.h"
#include "engine/metastate.h"

namespace sp::engine::lineage_report_blob {

/** @brief §13.3.1 报告 Blob 命令版本预留；不改共享命令表。 */
inline constexpr uint64_t kLineageReportBlobCommandVersion = 47;

inline constexpr char kStageFenceKeyPrefix[] = "lineage/report-stage-fence/";
inline constexpr char kStageIndexKeyPrefix[] = "lineage/report-stage-index/";
inline constexpr char kStageGenerationKeyPrefix[] = "lineage/report-stage-generation/";
inline constexpr char kReportBlobGateFeatureKey[] = "feature/report_blob_gate";

inline constexpr uint64_t kStageFenceSchema = 1;
inline constexpr uint64_t kStageGenerationSchema = 1;

std::string stageFenceKey(const std::string &strBlobId);
/** @brief 精确点查索引：project/query -> 已提交 stage 的 blob/generation/fence。 */
std::string stageIndexKey(const std::string &strProjectId, const std::string &strQueryId);
std::string stageGenerationKey(const std::string &strProjectId);
/**
 * @brief CV47 确定性 opaque 32hex blob ID：domain-separated project/query/report SHA。
 *
 * 同一 project/query/report digest 的重试必须得到同一 blob ID；调用方也可以传空 blob_id
 * 让 STAGE 自动派生。已提交 stage 仍以 point index 为权威发现路径，不依赖全局扫描。
 */
std::string deriveBlobId(const std::string &strProjectId, const std::string &strQueryId,
                         const std::string &strReportSha256);

/** @brief 调用方从现有 placement 状态读到的精确 fence；本层不猜 placement。 */
struct PlacementFence {
    uint64_t m_u64Epoch = 0;
    std::string m_strState;
    std::vector<std::string> m_vFrozenTargets;
};

/** @brief STAGE 冻结记录：placement epoch/state、目标副本、PG 与 stage 身份。 */
struct StageFenceRecord {
    std::string m_strProjectId;
    std::string m_strQueryId;
    std::string m_strBlobId;
    std::string m_strReportSha256;
    uint64_t m_u64SizeBytes = 0;
    uint64_t m_u64StageGeneration = 0;
    /** @brief STAGE 冻结的报告时间与水位；重试必须使用这组值重算。 */
    std::string m_strObservedAt;
    uint64_t m_u64AsOfRegistrationSeq = 0;
    uint64_t m_u64PlacementEpoch = 0;
    uint64_t m_u64PgId = 0;
    std::string m_strPlacementState;
    std::vector<std::string> m_vFrozenTargets;
};

std::string encodeStageFenceRecord(const StageFenceRecord &record);
std::optional<StageFenceRecord> decodeStageFenceRecord(std::string_view vRaw,
                                                       std::string *pstrReason = nullptr);

enum class BlobStatus {
    kOk,
    kReplayExisting,
    kAlreadyReceived,
    kAlreadyPurged,
    kNotFound,
    kGateDisabled,
    kPlacementPaused,
    kPlacementFenceConflict,
    kStageMissing,
    kStageConflict,
    kStageCorrupt,
    kStageFenceMissing,
    kStageFenceCorrupt,
    kStageIndexMissing,
    kStageIndexCorrupt,
    kChunkWriteFailed,
    kInsufficientStorage,
    kChunkTagMismatch,
    kChunkRecordConflict,
    kChunkNotCommitted,
    kOwnerConflict,
    kQuotaCorrupt,
    kQuotaExceeded,
    kRevisionConflict,
    kIdempotencyConflict,
    kInvalidRequest,
    kUnauthorized,
    kStorageFailure,
    kInternalError,
};

struct BlobResult {
    BlobStatus m_eStatus = BlobStatus::kInvalidRequest;
    std::string m_strReason;
    Json m_jsResponse = Json::object();
    std::vector<MetaState::RawWrite> m_vWrites;
};

/** @brief 授权结果由现有 engine 授权路径算出；本层不读请求体身份。 */
struct RequestAuthorization {
    std::string m_strProjectId;
    bool m_bCanWrite = false;
};

struct StageRequest {
    lineage_report_ownership::StageIdentity m_identity;
    /** @brief STAGE 的单块 hold；reservation 必须为 0，由 STAGE 规划器填入。 */
    lineage_report_ownership::BlockHold m_block;
    PlacementFence m_fence;
    uint64_t m_u64PgId = 0;
    uint64_t m_u64ApplyIndex = 0;
    /** @brief 调用方在 apply 内读到的精确项目报告数；0 表示由本层严格读取。 */
    uint64_t m_u64ProjectReports = 0;
    bool m_bReadProjectReports = true;
    /** @brief 报告时间与水位；由 Leader 在提交前确定，apply 不读墙钟。 */
    std::string m_strObservedAt;
    uint64_t m_u64AsOfRegistrationSeq = 0;
    /** @brief 可选 stage 幂等回执；同指纹命中时优先回放，不新建 stage。 */
    lineage_report_publish::PublishIdempotency m_idempotency;
    RequestAuthorization m_auth;
};

struct StageOutcome {
    BlobStatus m_eStatus = BlobStatus::kInvalidRequest;
    std::string m_strReason;
    lineage_report_ownership::StageRecord m_stage;
    StageFenceRecord m_fence;
    Json m_jsResponse = Json::object();
    std::vector<MetaState::RawWrite> m_vWrites;
};

StageOutcome stage(MetaState &meta, const StageRequest &request);

/**
 * @brief STAGE 的 plan-only 形式：返回与 `stage()` 完全相同的校验结果与待写入键。
 *
 * `kOk` 表示写集已通过全部读取/闸门/CAS 检查但**尚未落盘**；调用方必须把
 * `m_vWrites` 并入同一 apply 批次（applyBatch 会附带命令版本水位）。CV47 生产 apply
 * 分支使用本函数；`stage()` 只是 `planStage()` + `applyBatch()` 的测试/直连包装。
 */
StageOutcome planStage(MetaState &meta, const StageRequest &request);

/** @brief 防超时重试重复 STAGE 的冻结绑定；由 idempotency receipt 恢复。 */
struct StageRetryBinding {
    std::string m_strProjectId;
    std::string m_strQueryId;
    std::string m_strReportSha256;
    std::string m_strBlobId;
    uint64_t m_u64SizeBytes = 0;
    uint64_t m_u64StageGeneration = 0;
    std::string m_strObservedAt;
    uint64_t m_u64AsOfRegistrationSeq = 0;
    uint64_t m_u64PlacementEpoch = 0;
    std::string m_strPlacementState;
    uint64_t m_u64PgId = 0;
    std::vector<std::string> m_vFrozenTargets;
};

enum class StageRetryLookupStatus {
    kNotFound,
    kReady,
    kAlreadyReceived,
    kAlreadyPurged,
    kConflict,
    kStageMissing,
    kStorageFailure,
};

struct StageRetryLookupOutcome {
    StageRetryLookupStatus m_eStatus = StageRetryLookupStatus::kNotFound;
    std::string m_strReason;
    StageRetryBinding m_binding;
};

/**
 * @brief 在 recompute/buildReport 之前按 scoped Idempotency-Key+fingerprint 查找持久绑定。
 *
 * 先读同指纹幂等回执；命中后检查 report tombstone/visible v2，再读精确 stage/fence。返回
 * 冻结 observed_at/as_of/query_id/report_sha/blob/stage generation，route 必须用这组值重算，
 * 不要生成新的 blob_id。过期/缺失 stage 返回 `kStageMissing` 并保留绑定。
 */
StageRetryLookupOutcome lookupStageRetry(MetaState &meta, const std::string &strProjectId,
                                         const lineage_report_publish::PublishIdempotency &idem);

/** @brief 重算后核对字节长度与摘要必须等于冻结绑定。 */
bool verifyFrozenReportMatch(const StageRetryBinding &binding, std::string_view vBytes,
                             std::string *pstrReason = nullptr);

struct ExactChunkWriteRequest {
    std::string m_strProjectId;
    std::string m_strBlobId;
    std::string m_strChunkId;
    std::string m_strLocalNodeId;
    const char *m_pData = nullptr;
    uint64_t m_u64Length = 0;
    uint64_t m_u64Reservation = 0;
    uint64_t m_u64ApplyIndex = 0;
    int64_t m_i64NowMs = 0;
    std::string m_strRequestId;
    /** @brief 必须显式为 true；生产不得使用本地 unreplicated commit。 */
    bool m_bTestOnlyLocalUnreplicatedCommit = false;
    /** @brief 当前 placement fence；必须与 STAGE 冻结值逐项相等。 */
    PlacementFence m_fence;
    RequestAuthorization m_auth;
};

struct ExactChunkWriteOutcome {
    BlobStatus m_eStatus = BlobStatus::kInvalidRequest;
    std::string m_strReason;
    /** @brief 本路径永不置 true：普通 writeChunk 成功不是 owned-fresh 证明。 */
    bool m_bFreshCreationProven = false;
    std::vector<MetaState::RawWrite> m_vWrites;
};

/**
 * @brief **测试/开发专用**：本地写一个副本、以本地 applyBatch 安装精确 ChunkRecord。
 *
 * 生产**不得**调用：普通 publication 的精确 chunk record 必须由 fixed-CV47 replicated apply
 * 安装；本函数只写本地副本，绝不能把冻结目标集伪造成已确认 durable 副本集。测试用它验证
 * 精确 reservation 与 507/fence 路径。
 */
ExactChunkWriteOutcome writeAndCommitLocalChunkForTest(MetaState &meta, ChunkStore &store,
                                                      const ExactChunkWriteRequest &request);

/**
 * @brief CV47 精确 chunk inventory 登记（plan-only，不写副本文件、不分配新代际）。
 *
 * 生产 replica RPC/ChunkStore 写入由独立 fixer 提供；本层只接受调用方显式给出的已持久化
 * 副本集合（必须是 STAGE 冻结目标的子集且覆盖 durable quorum），并把最终 `ChunkRecord`
 * 以 STAGE 的精确 reservation 代际登记。普通 `putChunkAllocatingGeneration` 会再抬一代，
 * 不得用于本路径。
 *
 * 本层不校验字节内容（不读文件）；`m_vDurableReplicas` 的字节证明来自独立 fixer 的
 * 锁内 fresh/verify 结果。调用方必须已确认每个副本按精确代际持久化并通过摘要校验。
 */
/**
 * @brief 单个冻结目标的物理写入证明（Phase A 传输、Phase B 确定性 apply 消费）。
 *
 * `m_bDurable` 只表示该节点有精确代际的可复用字节；`m_bFreshCreationProven` 只有在
 * 同一按块锁内观察到无既有文件/tag 后新建并核验时才为 true。`kDurableExisting` 必须
 * 全部 fresh 位为 false。Phase A 只做 transport/校验，不写 gc_eligible。
 */
struct ReplicaProof {
    std::string m_strNodeId;
    std::string m_strChunkId;
    uint64_t m_u64Generation = 0;
    uint64_t m_u64Length = 0;
    bool m_bDurable = false;
    bool m_bFreshCreationProven = false;
    bool m_bObservedUnderPhysicalLock = false;
    bool m_bNoExistingFileOrTagBeforeCreate = false;
    bool m_bFreshCreate = false;
    bool m_bBytesVerified = false;
};

struct ChunkCommitRequest {
    std::string m_strProjectId;
    std::string m_strBlobId;
    std::string m_strChunkId;
    uint64_t m_u64Length = 0;
    uint64_t m_u64Reservation = 0;
    uint64_t m_u64PgId = 0;
    int64_t m_i64CreatedAtMs = 0;
    /** @brief 当前 placement fence；必须与 STAGE 冻结值逐项相等。 */
    PlacementFence m_fence;
    /** @brief 已持久化且逐字节核验的副本节点；排序去重后必须是冻结目标子集。 */
    std::vector<std::string> m_vDurableReplicas;
    /**
     * @brief 与 `m_vDurableReplicas` 一一对应的逐目标证明。
     *
     * Phase B 在同一 CV47 chunk-commit apply 批次里消费这些位并调用
     * `planFreshProofWrite`；Phase A 只校验形状/身份，不落 gc eligibility。
     */
    std::vector<ReplicaProof> m_vReplicaProofs;
    RequestAuthorization m_auth;
};

struct ChunkCommitOutcome {
    BlobStatus m_eStatus = BlobStatus::kInvalidRequest;
    std::string m_strReason;
    /** @brief 本路径永不置 true：普通 durable 写入不是 Phase B owned-fresh 证明。 */
    bool m_bFreshCreationProven = false;
    /** @brief kOk/kReplayExisting 时权威 chunk 记录的副本集；PUBLISH 必须使用这一组。 */
    std::vector<std::string> m_vCommittedReplicas;
    std::vector<MetaState::RawWrite> m_vWrites;
};

ChunkCommitOutcome planChunkCommit(MetaState &meta, const ChunkCommitRequest &request);

struct PublishRequest {
    lineage_report_publish::PublishBuildRequest m_publish;
    /** @brief 当前 placement fence；必须与 STAGE 冻结值逐项相等。 */
    PlacementFence m_fence;
    RequestAuthorization m_auth;
};

struct PublishOutcome {
    BlobStatus m_eStatus = BlobStatus::kInvalidRequest;
    std::string m_strReason;
    Json m_jsReceipt = Json::object();
    std::vector<MetaState::RawWrite> m_vWrites;
};

PublishOutcome publish(MetaState &meta, const PublishRequest &request);

/** @brief PUBLISH 的 plan-only 形式；`kOk` 时 `m_vWrites` 尚未落盘。 */
PublishOutcome planPublish(MetaState &meta, const PublishRequest &request);

struct PurgeRequest {
    std::string m_strProjectId;
    std::string m_strQueryId;
    uint64_t m_u64ExpectedRevision = 0;
    std::string m_strPurgedAt;
    std::string m_strReason;
    uint64_t m_u64ApplyIndex = 0;
    lineage_report_publish::PublishIdempotency m_idempotency;
    RequestAuthorization m_auth;
};

struct PurgeOutcome {
    BlobStatus m_eStatus = BlobStatus::kInvalidRequest;
    std::string m_strReason;
    Json m_jsTombstone = Json::object();
    /** @brief kRevisionConflict/kAlreadyPurged 时的权威 revision，用于公开 409/410 详情。 */
    uint64_t m_u64CurrentRevision = 0;
    std::vector<MetaState::RawWrite> m_vWrites;
};

PurgeOutcome purgeLogical(MetaState &meta, const PurgeRequest &request);

/** @brief 逻辑 PURGE 的 plan-only 形式；`kOk` 时 `m_vWrites` 尚未落盘。 */
PurgeOutcome planPurgeLogical(MetaState &meta, const PurgeRequest &request);

/** @brief 严格读取 replicated report_blob_gate；缺键=false，损坏=false 且 pbOk=false。 */
bool readReportBlobGate(MetaState &meta, bool *pbOk);

}  // namespace sp::engine::lineage_report_blob
