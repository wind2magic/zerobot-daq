/**
 * @file command.cpp
 * @brief 命令编码器：把写入动作拼成带 cv 字段的 JSON 命令。
 *
 * 约束：
 *   - 所有 encode* 经 encodeCommand 序列化，cv 由 withCommandVersion 统一注入；
 *     命令里已有的 cv 原样保留。
 *   - 判定输入（时间、边界、预期值）由 Leader 写进命令，apply 不读本机时钟与配置。
 *   - 可选字段缺省时不写入，表示"命令没有显式给出"；apply 据此拒绝臆造，旧日志得以逐
 *     字节重放。
 *   - 管理命令的 cv 取该操作的最低所需版本，不由编码器统一抬高。
 */
#include "engine/command.h"

#include "common/crypto.h"

namespace sp {
namespace engine {
namespace cmd {
namespace {

// 命令的唯一序列化出口。
//
// - 全部 encode* 都经过这里，因此不会有命令漏写 cv，也不必给每个编码器加参数。
// - 命令里已有的 cv 原样保留（§5.8.4）。
std::string encodeCommand(const Json &jsCommand) {
    return dumpJson(withCommandVersion(jsCommand));
}

}  // namespace

std::string encodePutObject(const ObjectRecord &record) {
    Json jsChunks = Json::array();
    for (const ChunkRef &ref : record.m_vChunks) {
        jsChunks.push_back({{"index", ref.m_u32Index},
                            {"chunk_id", ref.m_strChunkId},
                            {"length", ref.m_u64Length}});
    }
    return encodeCommand({{"op", kPutObject},
                     {"object_id", record.m_strObjectId},
                     {"tenant", record.m_strTenant},
                     {"size", record.m_u64Size},
                     {"chunk_count", record.m_u32ChunkCount},
                     {"version", record.m_u64Version},
                     {"sha256", record.m_strSha256},
                     {"created_at_ms", record.i64CreatedAtMs},
                     {"chunks", jsChunks}});
}

std::string encodeDeleteObject(const std::string &strObjectId, uint64_t u64CommitIndex) {
    return encodeCommand({{"op", kDeleteObject},
                     {"object_id", strObjectId},
                     {"commit_index", u64CommitIndex}});
}

std::string encodePutChunk(const ChunkRecord &record, const std::string &strChunkRefObjectId,
                           int nChunkRefIndex, const std::string &strUploadProjectId,
                           const std::string &strUploadId, int nUploadPartNumber) {
    Json js = {{"op", kPutChunk},
               {"chunk_id", record.m_strChunkId},
               {"length", record.m_u64Length},
               {"sha256", record.m_strSha256},
               {"pg_id", record.m_u32PgId},
               {"desired_replicas", record.m_nDesiredReplicas},
               {"placement_epoch", record.m_u64PlacementEpoch},
               {"generation", record.m_u64Generation},
               {"reservation", record.m_u64Reservation},
               {"created_at_ms", record.m_i64CreatedAtMs},
               {"replica_nodes", record.m_vReplicaNodes}};
    // 装配路径额外写 `object/<id>/chunk/<index>` ChunkRef 记录，GC 在 ASSEMBLING 期间
    // 因此把已提交的装配块算作引用。缺省不写字段，保持既有命令形状。
    if (!strChunkRefObjectId.empty() && nChunkRefIndex >= 0) {
        js["chunk_ref_object_id"] = strChunkRefObjectId;
        js["chunk_ref_index"] = nChunkRefIndex;
    }
    if (!strUploadProjectId.empty() && !strUploadId.empty() && nUploadPartNumber >= 0) {
        js["op"] = kPutUploadPartV2;
        js["upload_project_id"] = strUploadProjectId;
        js["upload_id"] = strUploadId;
        js["upload_part_number"] = nUploadPartNumber;
    }
    return encodeCommand(js);
}

std::string encodeAllocChunkGenerations(const std::vector<std::string> &vChunkIds) {
    Json jsIds = Json::array();
    for (const std::string &strChunkId : vChunkIds) {
        jsIds.push_back(strChunkId);
    }
    return encodeCommand({{"op", kAllocChunkGenerations}, {"chunk_ids", jsIds}});
}

std::string encodePutPackageVersion(const std::string &strPackageId, uint64_t u64Version,
                                    const std::string &strJson) {
    return encodeCommand({{"op", kPutPackageVersion},
                     {"package_id", strPackageId},
                     {"version", u64Version},
                     {"json", strJson}});
}

std::string encodeDeletePackageVersion(const std::string &strProjectId,
                                       const std::string &strPackageId, uint64_t u64Version,
                                       const std::string &strDeletedAt) {
    // 命令里没有版本正文：apply 以当前记录为底写墓碑，位置参数与时间戳是仅有的输入。
    return encodeCommand({{"op", kDeletePackageVersion},
                          {"project_id", strProjectId},
                          {"package_id", strPackageId},
                          {"version", u64Version},
                          {"deleted_at", strDeletedAt}});
}

std::string encodePublishVersionV2(const std::string &strProjectId,
                                   const std::string &strPackageId, int nVersion,
                                   const std::string &strManifestDigest,
                                   const std::string &strVersionJson,
                                   const std::string &strPackageJson,
                                   const std::string &strIdempotencyKey) {
    return encodeCommand({{"op", kPublishVersionV2},
                          {"project_id", strProjectId},
                          {"package_id", strPackageId},
                          {"version", nVersion},
                          {"manifest_digest", strManifestDigest},
                          {"version_json", strVersionJson},
                          {"package_json", strPackageJson},
                          {"idempotency_key", strIdempotencyKey}});
}

std::string encodePublishVersionV3(const std::string &strProjectId,
                                   const std::string &strPackageId, int nVersion,
                                   const std::string &strManifestDigest,
                                   const std::string &strVersionJson,
                                   const std::string &strPackageJson,
                                   const std::string &strIdempotencyKey) {
    return encodePublishVersionV3WithOutbox(strProjectId, strPackageId, nVersion,
                                            strManifestDigest, strVersionJson, strPackageJson,
                                            strIdempotencyKey, Json::array());
}

std::string encodePublishVersionV3WithOutbox(const std::string &strProjectId,
                                             const std::string &strPackageId, int nVersion,
                                             const std::string &strManifestDigest,
                                             const std::string &strVersionJson,
                                             const std::string &strPackageJson,
                                             const std::string &strIdempotencyKey,
                                             const Json &jsLineageOutbox) {
    Json js = {{"op", kPublishVersionV3},
               {"project_id", strProjectId},
               {"package_id", strPackageId},
               {"version", nVersion},
               {"manifest_digest", strManifestDigest},
               {"version_json", strVersionJson},
               {"package_json", strPackageJson},
               {"idempotency_key", strIdempotencyKey}};
    if (!jsLineageOutbox.empty()) {
        js["lineage_outbox"] = jsLineageOutbox;
    }
    return encodeCommand(js);
}

std::string encodePutPackageVersionIfState(const std::string &strPackageId, uint64_t u64Version,
                                           const std::string &strJson,
                                           const std::string &strRequireState) {
    return encodeCommand({{"op", kPutPackageVersion},
                     {"package_id", strPackageId},
                     {"version", u64Version},
                     {"json", strJson},
                     {"require_state", strRequireState}});
}

std::string encodePutPackageMeta(const std::string &strPackageId, const std::string &strJson,
                                 const std::string &strIdempotencyTenant,
                                 const std::string &strIdempotencyKey,
                                 int nIdempotencyStatus,
                                 const std::string &strIdempotencyResponse) {
    return encodeCommand({{"op", kPutPackageMeta},
                     {"package_id", strPackageId},
                     {"json", strJson},
                     {"idempotency_tenant", strIdempotencyTenant},
                     {"idempotency_key", strIdempotencyKey},
                     {"idempotency_status", nIdempotencyStatus},
                     {"idempotency_response", strIdempotencyResponse}});
}

std::string encodePutToken(const std::string &strDigest, const std::string &strJson) {
    return encodeCommand({{"op", kPutToken}, {"digest", strDigest}, {"json", strJson}});
}

std::string encodePutIdempotency(const std::string &strTenant, const std::string &strKey,
                                 int nStatus, const std::string &strResponse) {
    return encodeCommand({{"op", kPutIdempotency},
                     {"tenant", strTenant},
                     {"key", strKey},
                     {"status", nStatus},
                     {"response", strResponse}});
}

std::string encodePutTask(const TaskRecord &record) {
    return encodeCommand({{"op", kPutTask},
                     {"task_id", record.m_strTaskId},
                     {"kind", record.m_strKind},
                     {"pg_id", record.m_u32PgId},
                     {"chunk_id", record.m_strChunkId},
                     {"generation", record.m_u64Generation},
                     {"state", taskStateName(record.m_eState)},
                     {"owner_node", record.m_strOwnerNode},
                     {"source_node", record.m_strSourceNode},
                     {"attempts", record.m_nAttempts},
                     {"last_error", record.m_strLastError},
                     {"lease_expires_ms", record.i64LeaseExpiresMs},
                     {"updated_at_ms", record.i64UpdatedAtMs}});
}

std::string encodePutConversion(const std::string &strTaskId, const std::string &strJson,
                                const std::string &strIdempotencyTenant,
                                const std::string &strIdempotencyKey, int nIdempotencyStatus,
                                const std::string &strIdempotencyResponse) {
    return encodeCommand({{"op", kPutConversion},
                     {"task_id", strTaskId},
                     {"json", strJson},
                     {"idempotency_tenant", strIdempotencyTenant},
                     {"idempotency_key", strIdempotencyKey},
                     {"idempotency_status", nIdempotencyStatus},
                     {"idempotency_response", strIdempotencyResponse}});
}

std::string encodePutUpload(const std::string &strUploadId, const std::string &strProjectId,
                            const std::string &strJson, const std::string &strIdempotencyTenant,
                            const std::string &strIdempotencyKey, int nIdempotencyStatus,
                            const std::string &strIdempotencyResponse) {
    return encodeCommand({{"op", kPutUpload},
                     {"upload_id", strUploadId},
                     {"project_id", strProjectId},
                     {"json", strJson},
                     {"idempotency_tenant", strIdempotencyTenant},
                     {"idempotency_key", strIdempotencyKey},
                     {"idempotency_status", nIdempotencyStatus},
                     {"idempotency_response", strIdempotencyResponse}});
}

std::string encodeDeleteTask(const std::string &strTaskId) {
    return encodeCommand({{"op", kDeleteTask}, {"task_id", strTaskId}});
}

std::string encodePutUploadPart(const std::string &strUploadId, const std::string &strProjectId,
                                int nPartNumber, uint64_t u64PartSize,
                                const std::string &strPartSha256) {
    return encodeCommand({{"op", kPutUploadPart},
                     {"upload_id", strUploadId},
                     {"project_id", strProjectId},
                     {"part_number", nPartNumber},
                     {"part_size", u64PartSize},
                     {"part_sha256", strPartSha256}});
}

std::string encodePutNode(const NodeRecord &record) {
    return encodeCommand({{"op", kPutNode},
                     {"node_id", record.m_strNodeId},
                     {"endpoint", record.m_strEndpoint},
                     {"state", record.m_strState},
                     {"voter", record.m_bVoter ? 1 : 0}});
}

std::string encodeDeleteChunk(const std::string &strChunkId) {
    return encodeCommand({{"op", kDeleteChunk}, {"chunk_id", strChunkId}});
}

std::string encodeDeleteChunks(const std::vector<std::pair<std::string, uint64_t>> &vChunks,
                               int64_t i64NowMs) {
    Json jsChunks = Json::array();
    for (const auto &[strChunkId, u64Generation] : vChunks) {
        jsChunks.push_back({{"chunk_id", strChunkId}, {"generation", u64Generation}});
    }
    return encodeCommand({{"op", kDeleteChunks}, {"chunks", jsChunks}, {"now_ms", i64NowMs}});
}

std::string encodePurgeChunkGc(const std::string &strChunkId) {
    return encodeCommand({{"op", kPurgeChunkGc}, {"chunk_id", strChunkId}});
}

// ---- 跨节点 GC 的启用与裁决命令（cv=3） ----
// cv 显式写 3，与 minimumCommandVersionForOp 的登记一致。
//
// - 只有全集群明确支持 cv=3 时提交侧门控才放行，启用标记不会落在还不认识 pending 键
//   的节点上。
// - 命令只携带 Leader 观察到的预期值与时刻；apply 不读时钟与文件状态。
std::string encodeEnableChunkGcV2() {
    return encodeCommand({{"op", kEnableChunkGcV2}, {"cv", 3}});
}

std::string encodeDeleteChunksV2(const std::vector<ChunkGcDeleteItem> &vItems,
                                 int64_t i64DeletedAtMs) {
    Json jsItems = Json::array();
    for (const ChunkGcDeleteItem &item : vItems) {
        jsItems.push_back({{"chunk_id", item.m_strChunkId},
                           {"expected_generation", item.m_u64Generation},
                           {"expected_record_digest", item.m_strRecordDigest}});
    }
    return encodeCommand({{"op", kDeleteChunksV2},
                          {"items", jsItems},
                          {"deleted_at_ms", i64DeletedAtMs},
                          {"cv", 3}});
}

std::string encodeBackfillChunkGcPending(
    const std::vector<std::pair<std::string, std::string>> &vItems) {
    Json jsItems = Json::array();
    for (const auto &[strChunkId, strTombstoneJson] : vItems) {
        jsItems.push_back({{"chunk_id", strChunkId},
                           {"expected_tombstone_json", strTombstoneJson}});
    }
    return encodeCommand({{"op", kBackfillChunkGcPending}, {"items", jsItems}, {"cv", 3}});
}

std::string encodeCompleteChunkGcPending(const std::string &strChunkId, uint64_t u64Generation,
                                         const std::string &strExpectedTaskJson,
                                         const std::string &strTaskDigest) {
    return encodeCommand({{"op", kCompleteChunkGcPending},
                          {"chunk_id", strChunkId},
                          {"generation", u64Generation},
                          {"expected_task_json", strExpectedTaskJson},
                          {"task_digest", strTaskDigest},
                          {"cv", 3}});
}
std::string encodeDisposeChunkGcTombstone(const std::vector<ChunkGcDisposalItem> &vItems,
                                          int64_t i64DisposedAtMs) {
    Json jsItems = Json::array();
    for (const ChunkGcDisposalItem &item : vItems) {
        jsItems.push_back({{"action", item.m_strAction},
                           {"chunk_id", item.m_strChunkId},
                           {"expected_tombstone_json", item.m_strExpectedTombstone},
                           {"reason", item.m_strReason}});
    }
    return encodeCommand({{"op", kDisposeChunkGcTombstone},
                          {"items", jsItems},
                          {"now_ms", i64DisposedAtMs},
                          {"cv", 3}});
}
std::string encodePurgeObject(const std::string &strObjectId) {
    return encodeCommand({{"op", kPurgeObject}, {"object_id", strObjectId}});
}

// safe_blob_gc 的启用与在 apply 内裁决引用的删除、回收命令（cv=3）。
//
// - cv 显式写 3，与 minimumCommandVersionForOp 的登记一致。
// - 三条命令只有在全集群支持 cv=3 时才可能通过提交侧门控，启用边界是同一份复制规格。
std::string encodeEnableSafeBlobGc(bool bEnabled) {
    return encodeCommand({{"op", kEnableSafeBlobGc}, {"enabled", bEnabled}, {"cv", 3}});
}

// conversion_cancel_resolution 的启用命令（cv=3）。
//
// - cv 显式写 3，与 minimumCommandVersionForOp 的登记一致。
// - 与 safe_blob_gc 共用同一份复制规格：全集群支持 cv=3 时才放行。
std::string encodeEnableConversionCancelResolution(bool bEnabled) {
    return encodeCommand({{"op", kEnableConversionCancelResolution},
                          {"enabled", bEnabled},
                          {"cv", 3}});
}

std::string encodeDeleteObjectIfUnreferenced(const std::string &strObjectId,
                                             const std::string &strSourcePackageId,
                                             uint64_t u64SourceVersion) {
    return encodeCommand({{"op", kDeleteObjectIfUnreferenced},
                          {"object_id", strObjectId},
                          {"source_package_id", strSourcePackageId},
                          {"source_version", u64SourceVersion},
                          {"cv", 3}});
}

std::string encodePurgeObjectIfUnreferenced(const std::string &strObjectId,
                                            const std::string &strSourcePackageId,
                                            uint64_t u64SourceVersion) {
    return encodeCommand({{"op", kPurgeObjectIfUnreferenced},
                          {"object_id", strObjectId},
                          {"source_package_id", strSourcePackageId},
                          {"source_version", u64SourceVersion},
                          {"cv", 3}});
}

// 翻转 chunkref 反向索引功能标记（cv=2）。
//
// - 显式写 cv=2：该标记也会经 Raft 日志中转，不依赖 encodeCommand 的注入路径。
std::string encodeSetChunkRefIndexEnabled(bool bEnabled, bool bBackfillComplete) {
    return encodeCommand({{"op", kSetChunkRefIndexEnabled},
                          {"enabled", bEnabled},
                          {"backfill_complete", bBackfillComplete},
                          {"cv", 2}});
}

std::string encodeRepairChunkRefs(const std::vector<ChunkRefOwner> &vOwners) {
    // 索引补偿写：每条 owner 一个对象，apply 据 kind 重建索引键并幂等重写。
    Json jsOwners = Json::array();
    for (const ChunkRefOwner &owner : vOwners) {
        Json js = {{"chunk_id", owner.m_strChunkId},
                   {"owner_kind", owner.m_strOwnerKind},
                   {"index", owner.m_u32Index}};
        if (owner.m_strOwnerKind == "s") {
            js["project_id"] = owner.m_strProjectId;
            js["upload_id"] = owner.m_strUploadId;
        } else {
            js["owner_id"] = owner.m_strOwnerId;
        }
        jsOwners.push_back(js);
    }
    return encodeCommand({{"op", kRepairChunkRefs}, {"owners", jsOwners}, {"cv", 2}});
}

// 索引 schema v2 的启用、代次补偿写与代次完成标记（cv=3）。
//
// - cv 显式写 3，与 minimumCommandVersionForOp 的登记一致，启用边界是同一份复制规格。
std::string encodeEnableChunkRefIndexV2(uint64_t u64Generation) {
    return encodeCommand({{"op", kEnableChunkRefIndexV2},
                          {"generation", u64Generation},
                          {"cv", 3}});
}

std::string encodeRepairChunkRefsV2(uint64_t u64Generation,
                                    const std::vector<ChunkRefOwner> &vOwners) {
    // 每条 owner 携带预期主引用（chunk_id）。
    //
    // - apply 用它复核当前复制状态；不匹配或 owner 已不存在即跳过。
    // - 跳过是必需的：否则会把扫描之后的陈旧意图写成孤立索引。
    Json jsOwners = Json::array();
    for (const ChunkRefOwner &owner : vOwners) {
        Json js = {{"chunk_id", owner.m_strChunkId},
                   {"owner_kind", owner.m_strOwnerKind},
                   {"index", owner.m_u32Index}};
        if (owner.m_strOwnerKind == "s") {
            js["project_id"] = owner.m_strProjectId;
            js["upload_id"] = owner.m_strUploadId;
        } else {
            js["owner_id"] = owner.m_strOwnerId;
        }
        jsOwners.push_back(js);
    }
    return encodeCommand({{"op", kRepairChunkRefsV2},
                          {"generation", u64Generation},
                          {"owners", jsOwners},
                          {"cv", 3}});
}

std::string encodeCompleteChunkRefBackfillV2(uint64_t u64Generation) {
    return encodeCommand({{"op", kCompleteChunkRefBackfillV2},
                          {"generation", u64Generation},
                          {"cv", 3}});
}

std::string encodeExpireUpload(const std::string &strUploadId, const std::string &strProjectId,
                               const std::string &strNowRfc3339, int64_t i64NowMs,
                               int64_t i64AssemblingTtlMs, bool bForce,
                               const std::string &strReason) {
    Json js = {{"op", kExpireUpload},
               {"upload_id", strUploadId},
               {"project_id", strProjectId},
               {"now_rfc3339", strNowRfc3339}};
    // ASSEMBLING 会话的过期判定需要 now_ms 与 TTL，两者由 Leader 写进命令。
    //
    // - apply 不读时钟、不读本机配置，否则副本之间会分叉。
    // - 缺省（负值）不写字段：旧命令只处理 OPEN 会话，逐字节重放要保持兼容。
    if (i64NowMs >= 0) {
        js["now_ms"] = i64NowMs;
    }
    if (i64AssemblingTtlMs >= 0) {
        js["assembling_ttl_ms"] = i64AssemblingTtlMs;
    }
    // 强制结束会话用于不可恢复的校验失败。
    //
    // - 只在复制边界之后被 apply 采纳；边界之前的旧二进制忽略未知字段，历史日志形状不变。
    if (bForce) {
        js["force"] = true;
        if (!strReason.empty()) {
            js["reason"] = strReason;
        }
    }
    return encodeCommand(js);
}

std::string encodeBeginAssemble(const std::string &strUploadId, const std::string &strProjectId,
                                int64_t i64NowMs, const std::string &strAssemblerNodeId) {
    return encodeCommand({{"op", kBeginAssemble},
                     {"upload_id", strUploadId},
                     {"project_id", strProjectId},
                     {"now_ms", i64NowMs},
                     {"assembler_node_id", strAssemblerNodeId}});
}

std::string encodeCompleteUpload(const std::string &strUploadId, const std::string &strProjectId,
                                 const std::string &strCompletedAt) {
    Json js = {{"op", kCompleteUpload},
               {"upload_id", strUploadId},
               {"project_id", strProjectId}};
    if (!strCompletedAt.empty()) {
        js["completed_at"] = strCompletedAt;
    }
    return encodeCommand(js);
}

std::string encodeDeleteUpload(const std::string &strProjectId,
                               const std::string &strUploadId) {
    return encodeCommand({{"op", kDeleteUpload},
                          {"project_id", strProjectId},
                          {"upload_id", strUploadId}});
}

std::string encodeMergeUploadSession(const std::string &strUploadId,
                                     const std::string &strProjectId,
                                     const std::string &strFieldsJson) {
    return encodeCommand({{"op", kMergeUploadSession},
                     {"upload_id", strUploadId},
                     {"project_id", strProjectId},
                     {"fields", strFieldsJson}});
}

// ---- 可恢复且有期限的上传装配（cv=3，docs/store-design.md §6.1-§6.3） ----
// 时间与时长都由 Leader 写入命令；apply 只比较命令里的数字，不读本机时钟与配置，
// 同一条日志在任何节点得到同一结果。
std::string encodeEnableResumableUploadAssembly(bool bEnabled) {
    return encodeCommand({{"op", kEnableResumableUploadAssembly}, {"enabled", bEnabled}});
}

std::string encodeClaimUploadAssembly(const std::string &strProjectId,
                                      const std::string &strUploadId, uint64_t u64ExpectedEpoch,
                                      const std::string &strOwner, int64_t i64NowMs,
                                      int64_t i64LeaseDurationMs, int64_t i64AssemblyTtlMs) {
    return encodeCommand({{"op", kClaimUploadAssembly},
                          {"project_id", strProjectId},
                          {"upload_id", strUploadId},
                          {"expected_epoch", u64ExpectedEpoch},
                          {"owner", strOwner},
                          {"now_ms", i64NowMs},
                          {"lease_duration_ms", i64LeaseDurationMs},
                          {"assembly_ttl_ms", i64AssemblyTtlMs}});
}

std::string encodeRenewUploadAssembly(const std::string &strProjectId,
                                      const std::string &strUploadId, uint64_t u64ExpectedEpoch,
                                      const std::string &strOwner, int64_t i64NowMs,
                                      int64_t i64LeaseDurationMs) {
    return encodeCommand({{"op", kRenewUploadAssembly},
                          {"project_id", strProjectId},
                          {"upload_id", strUploadId},
                          {"expected_epoch", u64ExpectedEpoch},
                          {"owner", strOwner},
                          {"now_ms", i64NowMs},
                          {"lease_duration_ms", i64LeaseDurationMs}});
}

std::string encodeCompleteUploadV3(const std::string &strProjectId,
                                   const std::string &strUploadId, uint64_t u64ExpectedEpoch,
                                   const std::string &strOwner, int64_t i64NowMs) {
    return encodeCommand({{"op", kCompleteUploadV3},
                          {"project_id", strProjectId},
                          {"upload_id", strUploadId},
                          {"expected_epoch", u64ExpectedEpoch},
                          {"owner", strOwner},
                          {"now_ms", i64NowMs}});
}

std::string encodeMigrateUploadAssembly(const std::string &strProjectId,
                                        const std::string &strUploadId, int64_t i64NowMs,
                                        int64_t i64AssemblyTtlMs, int64_t i64AssemblingStartedMs,
                                        const std::string &strExpiresAt) {
    Json js = {{"op", kMigrateUploadAssembly},
               {"project_id", strProjectId},
               {"upload_id", strUploadId},
               {"now_ms", i64NowMs},
               {"assembly_ttl_ms", i64AssemblyTtlMs}};
    // 缺省 -1 / 空串表示命令没有显式给出该值。
    //
    // - apply 据此拒绝臆造时间，不把未知装配起点当成"刚刚开始"，否则等于给出无限续期。
    if (i64AssemblingStartedMs >= 0) {
        js["assembling_started_ms"] = i64AssemblingStartedMs;
    }
    if (!strExpiresAt.empty()) {
        js["expires_at"] = strExpiresAt;
    }
    return encodeCommand(js);
}

std::string encodePutChunkV3(const ChunkRecord &record, const std::string &strChunkRefObjectId,
                             int nChunkRefIndex, const std::string &strProjectId,
                             const std::string &strUploadId, uint64_t u64AssemblyEpoch,
                             int64_t i64NowMs) {
    // 与 put_chunk 同一 apply 语义（含代际分配与预约复核），另带装配身份。
    //
    // - 字段名与 put_object_v3、complete_upload_v3 一致：三处 apply 用同一个复核函数。
    Json js = {{"op", kPutChunkV3},
          {"placement_epoch", record.m_u64PlacementEpoch},
          {"chunk_id", record.m_strChunkId},
          {"length", record.m_u64Length},
          {"sha256", record.m_strSha256},
          {"pg_id", record.m_u32PgId},
          {"desired_replicas", record.m_nDesiredReplicas},
          {"generation", record.m_u64Generation},
          {"reservation", record.m_u64Reservation},
          {"created_at_ms", record.m_i64CreatedAtMs},
          {"replica_nodes", record.m_vReplicaNodes},
          {"project_id", strProjectId},
          {"upload_id", strUploadId},
          {"assembly_epoch", u64AssemblyEpoch},
          {"now_ms", i64NowMs}};
    if (!strChunkRefObjectId.empty() && nChunkRefIndex >= 0) {
        js["chunk_ref_object_id"] = strChunkRefObjectId;
        js["chunk_ref_index"] = nChunkRefIndex;
    }
    return encodeCommand(js);
}

std::string encodePutObjectV3(const ObjectRecord &record, const std::string &strProjectId,
                              const std::string &strUploadId, uint64_t u64AssemblyEpoch,
                              int64_t i64NowMs) {
    Json jsChunks = Json::array();
    for (const ChunkRef &ref : record.m_vChunks) {
        jsChunks.push_back({{"index", ref.m_u32Index},
                            {"chunk_id", ref.m_strChunkId},
                            {"length", ref.m_u64Length}});
    }
    return encodeCommand({{"op", kPutObjectV3},
                          {"object_id", record.m_strObjectId},
                          {"tenant", record.m_strTenant},
                          {"size", record.m_u64Size},
                          {"chunk_count", record.m_u32ChunkCount},
                          {"version", record.m_u64Version},
                          {"sha256", record.m_strSha256},
                          {"created_at_ms", record.i64CreatedAtMs},
                          {"chunks", jsChunks},
                          {"project_id", strProjectId},
                          {"upload_id", strUploadId},
                          {"assembly_epoch", u64AssemblyEpoch},
                          {"now_ms", i64NowMs}});
}

std::string encodeAllocVersion(const std::string &strProjectId, const std::string &strPackageId,
                               int nExpectedParentVersion, const std::string &strVersionJson,
                               const std::string &strIdempotencyKey) {
    return encodeCommand({{"op", kAllocVersion},
                     {"project_id", strProjectId},
                     {"package_id", strPackageId},
                     {"expected_parent_version", nExpectedParentVersion},
                     {"version_json", strVersionJson},
                     {"idempotency_key", strIdempotencyKey}});
}

std::string encodePublishVersion(const std::string &strProjectId, const std::string &strPackageId,
                                 int nVersion, const std::string &strManifestDigest,
                                 const std::string &strVersionJson,
                                 const std::string &strPackageJson,
                                 const std::string &strIdempotencyKey) {
    return encodeCommand({{"op", kPublishVersion},
                     {"project_id", strProjectId},
                     {"package_id", strPackageId},
                     {"version", nVersion},
                     {"manifest_digest", strManifestDigest},
                     {"version_json", strVersionJson},
                     {"package_json", strPackageJson},
                     {"idempotency_key", strIdempotencyKey}});
}

std::string encodeClaimConversion(const std::string &strProjectId, const std::string &strTaskId,
                                  const std::string &strWorkerId, const std::string &strTaskJson) {
    return encodeCommand({{"op", kClaimConversion},
                     {"project_id", strProjectId},
                     {"task_id", strTaskId},
                     {"worker_id", strWorkerId},
                     {"task_json", strTaskJson}});
}

std::string encodeClaimConversionV2(const std::string &strProjectId, const std::string &strTaskId,
                                    const std::string &strWorkerId, const std::string &strTaskJson,
                                    const Json &jsCapabilities) {
    // cv 显式写成 10，与 minimumCommandVersionForOp 的登记一致，不随最高版本漂移。
    return encodeCommand({{"op", kClaimConversionV2},
                          {"project_id", strProjectId},
                          {"task_id", strTaskId},
                          {"worker_id", strWorkerId},
                          {"task_json", strTaskJson},
                          {"capabilities", jsCapabilities},
                          {"cv", kClaimConversionCapabilityCommandVersion}});
}

std::string encodeTransitionConversion(const std::string &strProjectId,
                                       const std::string &strTaskId,
                                       const std::string &strTaskJson, bool bRecovery,
                                       int64_t i64ExpectedLeaseExpiresMs,
                                       const std::string &strExpectedWorkerId, int64_t i64NowMs,
                                       bool bClearStaleFailure,
                                       bool bIssueSetExceededReviewLimit,
                                       const Json &jsLineageFacts,
                                       uint64_t u64CommandVersion) {
    Json js = {{"op", kTransitionConversion},
               {"project_id", strProjectId},
               {"task_id", strTaskId},
               {"recovery", bRecovery},
               {"task_json", strTaskJson}};
    // 只有回收路径显式给出期望值时才带 CAS 条件。
    //
    // - 缺省不写字段：与升级前的命令逐字节兼容，跨版本节点重放同一日志得到相同状态。
    if (i64ExpectedLeaseExpiresMs >= 0) {
        js["expected_lease_expires_ms"] = i64ExpectedLeaseExpiresMs;
        js["expected_worker_id"] = strExpectedWorkerId;
    }
    // 回收命令携带 Leader 取得 now_ms，apply 内据此要求租约确已到期。
    // 缺省（-1）不写字段，保持旧格式命令的重放兼容。
    if (i64NowMs >= 0) {
        js["now_ms"] = i64NowMs;
    }
    // 清理上一代失败事实是新语义：只在调用方要求时写字段，旧命令保持逐字节形状。
    if (bClearStaleFailure) {
        js["clear_stale_failure"] = true;
    }
    // 超限结论同理：只有质检完成回报命中审核上限才写字段。apply 依据它（而非任务正文里的
    // 自报错误码）决定是否把精确错误码补进流转，旧命令不带该字段即保持原投影。
    if (bIssueSetExceededReviewLimit) {
        js["quality_issue_set_exceeded_review_limit"] = true;
    }
    // cv26 成功转换携带至多两条已物化血缘事实，由 apply 在同一写批内复核并写 outbox。
    // 字段缺省保持历史命令逐字节形状；失败/心跳/回收路径不携带。
    if (!jsLineageFacts.empty()) {
        js["lineage_facts"] = jsLineageFacts;
    }
    if (u64CommandVersion != 0) {
        js["cv"] = u64CommandVersion;
    }
    return encodeCommand(js);
}

std::string encodeCreateWebUser(const std::string &strUserId, const std::string &strUsername,
                                const std::string &strUsernameNormalized,
                                const std::string &strPasswordHash,
                                const std::string &strDisplayName, int64_t i64CreatedAtMs,
                                bool bAdmin) {
    return encodeCommand({{"op", kCreateWebUser},
                     {"user_id", strUserId},
                     {"username", strUsername},
                     {"username_normalized", strUsernameNormalized},
                     {"password_hash", strPasswordHash},
                     {"display_name", strDisplayName},
                     {"admin", bAdmin},
                     {"created_at_ms", i64CreatedAtMs}});
}

std::string encodeSetWebUserProject(const std::string &strUserId, const std::string &strProjectId,
                                    bool bCanWrite) {
    return encodeCommand({{"op", kSetWebUserProject},
                     {"user_id", strUserId},
                     {"project_id", strProjectId},
                     {"can_write", bCanWrite}});
}

std::string encodeUpdateWebPasswordHash(const std::string &strUserId,
                                        const std::string &strNewHash,
                                        const std::string &strExpectedOldHash) {
    // expected_old_hash：apply 据此做 CAS，避免用旧口令算出的哈希覆盖并发改密的结果。
    return encodeCommand({{"op", kUpdateWebPasswordHash},
                     {"user_id", strUserId},
                     {"new_hash", strNewHash},
                     {"expected_old_hash", strExpectedOldHash}});
}

std::string encodeCreateWebSession(const std::string &strDigest, const std::string &strUserId,
                                   const std::string &strProjectId, const std::string &strKind,
                                   const std::string &strScope, int64_t i64CreatedAtMs,
                                   int64_t i64AbsoluteExpiresMs, const std::string &strCsrfDigest) {
    return encodeCommand({{"op", kCreateWebSession},
                     {"digest", strDigest},
                     {"user_id", strUserId},
                     {"project_id", strProjectId},
                     {"session_kind", strKind},
                     {"scope", strScope},
                     {"created_at_ms", i64CreatedAtMs},
                     {"absolute_expires_ms", i64AbsoluteExpiresMs},
                     {"csrf_digest", strCsrfDigest}});
}

std::string encodeTouchWebSession(const std::string &strDigest, int64_t i64NowMs) {
    return encodeCommand({{"op", kTouchWebSession}, {"digest", strDigest}, {"now_ms", i64NowMs}});
}

std::string encodeSelectWebProject(const std::string &strDigest, const std::string &strProjectId) {
    return encodeCommand({{"op", kSelectWebProject},
                     {"digest", strDigest},
                     {"project_id", strProjectId}});
}

std::string encodeSelectWebProjectV2(const std::string &strDigest,
                                     const std::string &strProjectId) {
    // - 新 op 名 + 登记 cv39：旧二进制先被版本门控/fail-stop 挡住，不会把缺少存在性复核的
    //   旧命令当成同一条记录静默施加。
    return encodeCommand({{"op", kSelectWebProjectV2},
                     {"digest", strDigest},
                     {"project_id", strProjectId}});
}

std::string encodeRenewWebCsrf(const std::string &strDigest, const std::string &strCsrfDigest) {
    return encodeCommand({{"op", kRenewWebCsrf},
                     {"digest", strDigest},
                     {"csrf_digest", strCsrfDigest}});
}

std::string encodeRevokeWebSession(const std::string &strDigest) {
    return encodeCommand({{"op", kRevokeWebSession}, {"digest", strDigest}});
}

std::string encodeRecordLoginAttempt(const std::string &strDimension, const std::string &strSubject,
                                     int64_t i64NowMs, int nMaxCount) {
    // 上限随命令下发：自增与超限判定都在 apply 内完成（§8.3 原子限流）。
    return encodeCommand({{"op", kRecordLoginAttempt},
                     {"dimension", strDimension},
                     {"subject", strSubject},
                     {"now_ms", i64NowMs},
                     {"max_count", nMaxCount}});
}

std::string encodeClearLoginAttempt(const std::string &strDimension,
                                    const std::string &strSubject) {
    return encodeCommand({{"op", kClearLoginAttempt},
                     {"dimension", strDimension},
                     {"subject", strSubject}});
}

std::string encodeClearLoginState(const std::string &strDimension, const std::string &strSubject,
                                  const std::string &strUserId) {
    return encodeCommand({{"op", kClearLoginState},
                     {"dimension", strDimension},
                     {"subject", strSubject},
                     {"user_id", strUserId}});
}

std::string encodeRecordWebLoginFailure(const std::string &strUserId, int nMaxFailures,
                                        int64_t i64LockSeconds, int64_t i64NowMs) {
    return encodeCommand({{"op", kRecordWebLoginFailure},
                     {"user_id", strUserId},
                     {"max_failures", nMaxFailures},
                     {"lock_seconds", i64LockSeconds},
                     {"now_ms", i64NowMs}});
}

std::string encodeRecordLoginFailureV2(const std::string &strUsernameNormalized, int64_t i64NowMs,
                                       const std::string &strExpectedUserId,
                                       const std::string &strExpectedPasswordHashDigest,
                                       bool bPasswordVerified, int nMaxFailures,
                                       int64_t i64LockSeconds) {
    // expected_* 只在 Leader 侧读到用户记录时非空：apply 用它们做 CAS，避免在身份已变或
    // 口令已改的记录上追加失败计数。因此口令哈希本身不需要进日志。
    return encodeCommand({{"op", kRecordWebLoginFailureV2},
                     {"username_normalized", strUsernameNormalized},
                     {"now_ms", i64NowMs},
                     {"expected_user_id", strExpectedUserId},
                     {"expected_password_hash_digest", strExpectedPasswordHashDigest},
                     {"password_verified", bPasswordVerified},
                     {"max_failures", nMaxFailures},
                     {"lock_seconds", i64LockSeconds}});
}

std::string encodeClearWebLoginFailures(const std::string &strUserId) {
    return encodeCommand({{"op", kClearWebLoginFailures}, {"user_id", strUserId}});
}

std::string encodeDeleteLoginAttempt(const std::string &strDimension, const std::string &strSubject,
                                     int64_t i64ExpectedWindowStartMs) {
    // expected_window_start_ms：扫描与提交之间该键可能被新请求刷出新窗口，
    // apply 据此做 CAS，避免 GC 删掉新鲜计数。
    return encodeCommand({{"op", kDeleteLoginAttempt},
                     {"dimension", strDimension},
                     {"subject", strSubject},
                     {"expected_window_start_ms", i64ExpectedWindowStartMs}});
}

std::string encodeDeleteIdempotency(const std::string &strTenant, const std::string &strKey,
                                    int64_t i64ExpectedCreatedAtMs) {
    // expected_created_at_ms：扫描与提交之间记录可能被重写（时间推进），apply 据此做 CAS。
    return encodeCommand({{"op", kDeleteIdempotency},
                     {"tenant", strTenant},
                     {"key", strKey},
                     {"expected_created_at_ms", i64ExpectedCreatedAtMs}});
}

// 管理记录保留期回收（内部维护命令，cv=3）。
//
// - 两条命令会删除去重与审计记录，必须全集群支持 cv=3 才放行。
// - 旧二进制没有对应的 apply 分支，重放未知 op 会 fail-stop，不能让它在日志里遇到这两条
//   命令。
std::string encodeReclaimAdminOp(const std::vector<std::string> &vAdminOpIds,
                                 uint64_t u64BoundaryIndex, uint64_t u64SafetyMargin,
                                 int64_t i64NowMs) {
    Json jsIds = Json::array();
    for (const std::string &strId : vAdminOpIds) {
        jsIds.push_back(strId);
    }
    // boundary_index 与 safety_margin 是判定输入。
    //
    // - apply 用它们复核记录里的 apply_index，绝不读本机快照边界，否则各节点结果不同。
    return encodeCommand({{"op", kReclaimAdminOp},
                          {"admin_op_ids", jsIds},
                          {"boundary_index", u64BoundaryIndex},
                          {"safety_margin", u64SafetyMargin},
                          {"now_ms", i64NowMs},
                          {"cv", 3}});
}

std::string encodePruneAdminAudit(const std::vector<std::string> &vAdminOpIds, int64_t i64CutoffMs,
                                  int64_t i64RetentionDays, int64_t i64NowMs) {
    Json jsIds = Json::array();
    for (const std::string &strId : vAdminOpIds) {
        jsIds.push_back(strId);
    }
    // cutoff_ms 由 Leader 的时钟与显式保留期算出，随命令一起走。
    //
    // - retention_days 一并携带：apply 据此拒绝没有显式保留期的删除，<= 0 一律拒绝。
    return encodeCommand({{"op", kPruneAdminAudit},
                          {"admin_op_ids", jsIds},
                          {"cutoff_ms", i64CutoffMs},
                          {"retention_days", i64RetentionDays},
                          {"now_ms", i64NowMs},
                          {"cv", 3}});
}

std::string encodeDeleteWebSession(const std::string &strSessionKey,
                                   int64_t i64ExpectedLastSeenAtMs) {
    // 键用完整键而不是裸摘要。
    //
    // - 变长段按「十进制长度:字节」编码（keycodec.h）；拼错会删到不存在的键并静默报成功。
    // - apply 侧再校验前缀，防止删任意元数据。
    // - expected_last_seen_at_ms：扫描到提交之间会话可能被续用，apply 据此做 CAS。
    return encodeCommand({{"op", kDeleteWebSession},
                     {"key", strSessionKey},
                     {"expected_last_seen_at_ms", i64ExpectedLastSeenAtMs}});
}

std::string encodePutAnnotationWorkspace(const std::string &strProjectId,
                                         const std::string &strPackageId,
                                         const std::string &strWorkspaceJson,
                                         const std::string &strExpectedRawDigest,
                                         uint64_t u64ExpectedPrepRevision) {
    // expected_prep_revision 是条件更新（§4.4）。
    //
    // - apply 拒绝更旧的快照，并禁止同一 revision 内的状态回退。
    // - 并发 GET 的懒推进曾经能把 READY 写回 RUNNING。
    return encodeCommand({{"op", kPutAnnotationWorkspace},
                     {"project_id", strProjectId},
                     {"package_id", strPackageId},
                     {"workspace_json", strWorkspaceJson},
                     {"expected_raw_digest", strExpectedRawDigest},
                     {"expected_prep_revision", u64ExpectedPrepRevision}});
}

std::string encodeRebindAnnotationPreviewV1(
    const std::string &strProjectId, const std::string &strPackageId,
    const std::string &strPreviewPackageId, uint64_t u64ExpectedPreviewVersion,
    uint64_t u64PreviewVersion, const std::string &strExpectedIndexBlobId,
    const std::string &strNewIndexBlobId, uint64_t u64ExpectedPrepRevision,
    const std::string &strExpectedRawDigest, const std::string &strSourcePackageId,
    uint64_t u64SourceVersion, const std::string &strOldManifestDigest,
    const std::string &strNewManifestDigest, const std::string &strOldIndexSha256,
    const std::string &strNewIndexSha256, int64_t i64NowMs) {
    // 显式写 cv=38：该 op 是新的复制边界，不随最高支持版本漂移；apply 只接受精确 38。
    // 所有判定输入（期望版本/索引、摘要与时间）由 Leader 携带，apply 不读时钟、不读 Blob。
    return encodeCommand({{"op", kRebindAnnotationPreviewV1},
                          {"project_id", strProjectId},
                          {"package_id", strPackageId},
                          {"preview_package_id", strPreviewPackageId},
                          {"expected_preview_version", u64ExpectedPreviewVersion},
                          {"preview_version", u64PreviewVersion},
                          {"expected_index_blob_id", strExpectedIndexBlobId},
                          {"new_index_blob_id", strNewIndexBlobId},
                          {"expected_prep_revision", u64ExpectedPrepRevision},
                          {"expected_raw_digest", strExpectedRawDigest},
                          {"source_package_id", strSourcePackageId},
                          {"source_version", u64SourceVersion},
                          {"old_manifest_digest", strOldManifestDigest},
                          {"new_manifest_digest", strNewManifestDigest},
                          {"old_index_sha256", strOldIndexSha256},
                          {"new_index_sha256", strNewIndexSha256},
                          {"now_ms", i64NowMs},
                          {"cv", kAnnotationRebindPreviewCommandVersion}});
}

std::string encodePutAnnotationLabels(const std::string &strProjectId, uint64_t u64ExpectedRevision,
                                      const std::string &strLabelsJson) {
    return encodeCommand({{"op", kPutAnnotationLabels},
                     {"project_id", strProjectId},
                     {"expected_revision", u64ExpectedRevision},
                     {"labels_json", strLabelsJson}});
}

std::string encodeClaimAnnotationEpisode(const std::string &strProjectId,
                                         const std::string &strPackageId, uint64_t u64EpisodeIndex,
                                         const std::string &strUserId,
                                         const std::string &strLeaseDigest,
                                         int64_t i64LeaseExpiresMs, int64_t i64NowMs,
                                         const std::string &strEpisodeJson) {
    return encodeCommand({{"op", kClaimAnnotationEpisode},
                     {"project_id", strProjectId},
                     {"package_id", strPackageId},
                     {"episode_index", u64EpisodeIndex},
                     {"user_id", strUserId},
                     {"lease_digest", strLeaseDigest},
                     {"lease_expires_ms", i64LeaseExpiresMs},
                     {"now_ms", i64NowMs},
                     {"episode_json", strEpisodeJson}});
}

std::string encodeRenewAnnotationLease(const std::string &strProjectId,
                                       const std::string &strPackageId, uint64_t u64EpisodeIndex,
                                       const std::string &strLeaseDigest,
                                       int64_t i64LeaseExpiresMs, int64_t i64NowMs) {
    // now_ms 由 Leader 携带：apply 据此判定"续租时租约是否已过期"（§4.2），不读本机时钟。
    return encodeCommand({{"op", kRenewAnnotationLease},
                     {"project_id", strProjectId},
                     {"package_id", strPackageId},
                     {"episode_index", u64EpisodeIndex},
                     {"lease_digest", strLeaseDigest},
                     {"lease_expires_ms", i64LeaseExpiresMs},
                     {"now_ms", i64NowMs}});
}

std::string encodeReleaseAnnotationLease(const std::string &strProjectId,
                                         const std::string &strPackageId, uint64_t u64EpisodeIndex,
                                         const std::string &strLeaseDigest) {
    return encodeCommand({{"op", kReleaseAnnotationLease},
                     {"project_id", strProjectId},
                     {"package_id", strPackageId},
                     {"episode_index", u64EpisodeIndex},
                     {"lease_digest", strLeaseDigest}});
}

std::string encodePutAnnotationDraft(const std::string &strProjectId,
                                     const std::string &strPackageId, uint64_t u64EpisodeIndex,
                                     const std::string &strLeaseDigest, uint64_t u64ExpectedRevision,
                                     const std::string &strEventsJson,
                                     const std::string &strEpisodeJson, int64_t i64NowMs) {
    return encodeCommand({{"op", kPutAnnotationDraft},
                     {"project_id", strProjectId},
                     {"package_id", strPackageId},
                     {"episode_index", u64EpisodeIndex},
                     {"lease_digest", strLeaseDigest},
                     {"expected_revision", u64ExpectedRevision},
                     {"events_json", strEventsJson},
                     {"episode_json", strEpisodeJson},
                     {"now_ms", i64NowMs}});
}

std::string encodeAiAnnotationImport(
    const std::string &strProjectId, const std::string &strPackageId,
    uint64_t u64EpisodeIndex, const std::string &strLeaseDigest, uint64_t u64ExpectedRevision,
    const std::string &strTaskId, const std::vector<std::string> &vSuggestionIds,
    uint64_t u64MaxEvents, uint64_t u64MaxNoteBytes, uint64_t u64MaxDraftBytes,
    uint64_t u64EpisodeDurationUs, const std::string &strIdempotencyKey,
    const std::string &strFingerprint, int64_t i64IdempotencyCreatedAtMs, int64_t i64NowMs) {
    return encodeCommand({{"op", kAiAnnotationImportV1},
                          {"project_id", strProjectId},
                          {"package_id", strPackageId},
                          {"episode_index", u64EpisodeIndex},
                          {"lease_digest", strLeaseDigest},
                          {"expected_revision", u64ExpectedRevision},
                          {"task_id", strTaskId},
                          {"suggestion_ids", vSuggestionIds},
                          {"max_events", u64MaxEvents},
                          {"max_note_bytes", u64MaxNoteBytes},
                          {"max_draft_bytes", u64MaxDraftBytes},
                          {"episode_duration_us", u64EpisodeDurationUs},
                          {"idempotency_tenant", strProjectId},
                          {"idempotency_key", strIdempotencyKey},
                          {"idempotency_fingerprint", strFingerprint},
                          {"idempotency_created_at_ms", i64IdempotencyCreatedAtMs},
                          {"now_ms", i64NowMs}});
}

std::string encodePutAnnotationDraftAi(
    const std::string &strProjectId, const std::string &strPackageId,
    uint64_t u64EpisodeIndex, const std::string &strLeaseDigest, uint64_t u64ExpectedRevision,
    const std::string &strEventsJson, const std::string &strEpisodeJson,
    const std::string &strEditReasonsJson, uint64_t u64MaxEvents, uint64_t u64MaxNoteBytes,
    uint64_t u64MaxDraftBytes, uint64_t u64EpisodeDurationUs, int64_t i64NowMs) {
    return encodeCommand({{"op", kPutAnnotationDraftAi},
                          {"project_id", strProjectId},
                          {"package_id", strPackageId},
                          {"episode_index", u64EpisodeIndex},
                          {"lease_digest", strLeaseDigest},
                          {"expected_revision", u64ExpectedRevision},
                          {"events_json", strEventsJson},
                          {"episode_json", strEpisodeJson},
                          {"ai_edit_reasons_json", strEditReasonsJson},
                          {"max_events", u64MaxEvents},
                          {"max_note_bytes", u64MaxNoteBytes},
                          {"max_draft_bytes", u64MaxDraftBytes},
                          {"episode_duration_us", u64EpisodeDurationUs},
                          {"now_ms", i64NowMs}});
}

std::string encodePutAnnotationReview(const std::string &strProjectId,                                      const std::string &strPackageId, uint64_t u64EpisodeIndex,
                                      const std::string &strLeaseDigest,
                                      const std::string &strAnnotationPath,
                                      const std::string &strLegacyAnnotationPath,
                                      const std::string &strReviewJson,
                                      const std::string &strIdempotencyKey,
                                      const std::string &strFingerprint,
                                      int64_t i64IdempotencyCreatedAtMs, int64_t i64NowMs) {
    return encodeCommand({{"op", kPutAnnotationReview},
                     {"project_id", strProjectId},
                     {"package_id", strPackageId},
                     {"episode_index", u64EpisodeIndex},
                     {"lease_digest", strLeaseDigest},
                     {"annotation_path", strAnnotationPath},
                     {"legacy_annotation_path", strLegacyAnnotationPath},
                     {"review_json", strReviewJson},
                     {"idempotency_tenant", strProjectId},
                     {"idempotency_key", strIdempotencyKey},
                     {"idempotency_fingerprint", strFingerprint},
                     {"idempotency_created_at_ms", i64IdempotencyCreatedAtMs},
                     {"now_ms", i64NowMs}});
}

std::string encodeSubmitAnnotationEpisode(const std::string &strProjectId,
                                          const std::string &strPackageId,
                                          uint64_t u64EpisodeIndex,
                                          const std::string &strLeaseDigest,
                                          uint64_t u64DraftRevision,
                                          uint64_t u64BasePublishedVersion,
                                          uint64_t u64ExpectedLatestVersion,
                                          const std::string &strExpectedRawDigest,
                                          const std::string &strAnnotationPath,
                                          const std::string &strLegacyAnnotationPath,
                                          const std::string &strReviewJson,
                                          const std::string &strAnnotatorId,
                                          const std::string &strBlobId, uint64_t u64BlobSize,
                                          const std::string &strBlobSha256,
                                          const std::string &strPublishedAt,
                                          const std::string &strCreatedAt,
                                          const std::string &strSubmissionId,
                                          uint64_t u64MaxManifestEntries,
                                          const std::string &strIdempotencyKey,
                                          const std::string &strFingerprint,
                                          int64_t i64IdempotencyCreatedAtMs, int64_t i64NowMs) {
    return encodeCommand({{"op", kSubmitAnnotationEpisode},
                     {"project_id", strProjectId},
                     {"package_id", strPackageId},
                     {"episode_index", u64EpisodeIndex},
                     {"lease_digest", strLeaseDigest},
                     {"draft_revision", u64DraftRevision},
                     {"base_published_version", u64BasePublishedVersion},
                     {"expected_latest_version", u64ExpectedLatestVersion},
                     {"expected_raw_digest", strExpectedRawDigest},
                     {"annotation_path", strAnnotationPath},
                     {"legacy_annotation_path", strLegacyAnnotationPath},
                     {"review_json", strReviewJson},
                     {"annotator_id", strAnnotatorId},
                     {"blob_id", strBlobId},
                     {"blob_size", u64BlobSize},
                     {"blob_sha256", strBlobSha256},
                     {"published_at", strPublishedAt},
                     {"created_at", strCreatedAt},
                     {"submission_id", strSubmissionId},
                     {"max_manifest_entries", u64MaxManifestEntries},
                     {"idempotency_key", strIdempotencyKey},
                     {"idempotency_fingerprint", strFingerprint},
                     {"idempotency_created_at_ms", i64IdempotencyCreatedAtMs},
                     {"now_ms", i64NowMs}});
}

// ---- 共用管理命令层（cv=2） ----

// 计算管理命令的请求指纹。
//
// - 指纹取业务体的 canonicalJson SHA-256，信封字段与服务端生成字段都先剔除。
// - 去重按 admin_op_id 索引，指纹只需在同键重放时可比。
// - 剔除的字段共同点是客户端未提交、由服务端填充；重试会重新生成，计入指纹会把同键同请求
//   的重试误判成异指纹冲突（409）。
//   - 信封字段：now_ms、去重键、操作者、会话摘要与来源。
//   - 业务命令里的服务端时间戳：create_web_user 的 created_at_ms，put_token 的
//     json.issued_at。
// - 客户端字段（项目、摘要、can_write、用户名、口令哈希）全部保留，同键异请求仍判冲突。
std::string adminCommandFingerprint(const Json &jsCommand) {
    Json jsBody = jsCommand;
    if (jsBody.is_object()) {
        for (const char *szField : {"cv", "admin_op_id", "operator_user_id", "session_digest",
                                    "source", "now_ms", "fingerprint", "created_at_ms"}) {
            jsBody.erase(szField);
        }
        // put_token 的令牌正文里 issued_at 也是服务端时间戳，剔除后重新序列化。
        //
        // - 重新序列化是必需的：canonicalJson 对对象键排序，指纹才稳定。
        if (const auto iterJson = jsBody.find("json");
            iterJson != jsBody.end() && iterJson->is_string()) {
            try {
                Json jsToken = parseJsonStrict(iterJson->get<std::string>(), "token");
                if (jsToken.is_object()) {
                    jsToken.erase("issued_at");
                    jsBody["json"] = dumpJson(jsToken);
                }
            } catch (const std::exception &) {
                // 正文不可解析时原样保留：指纹仍稳定，不会因此产生假冲突。
            }
        }
    }
    return jsonDigest(jsBody);
}

// 由作用域与幂等键派生 admin_op_id。
//
// - 作用域各段用 '\n' 分隔：该字符不会出现在方法、资源或用户 ID 中，不会与键内容混淆。
// - 整体取 SHA-256 的前 32 位十六进制，与其它资源 ID 同形；碰撞概率远低于运维规模。
// - 同一操作者用同一键重试必然得到同一 ID，去重才有依据。
std::string adminOpIdForOnline(const std::string &strOperatorUserId,
                               const std::string &strMethod, const std::string &strResource,
                               const std::string &strIdempotencyKey) {
    std::string strMaterial = strOperatorUserId;
    strMaterial += '\n';
    strMaterial += strMethod;
    strMaterial += '\n';
    strMaterial += strResource;
    strMaterial += '\n';
    strMaterial += strIdempotencyKey;
    return sp::sha256Hex(strMaterial).substr(0, 32);
}

AdminEnvelope makeOnlineAdminEnvelope(const std::string &strAdminOpId,
                                      const std::string &strOperatorUserId,
                                      const std::string &strSessionDigest, int64_t i64NowMs) {
    AdminEnvelope env;
    env.m_strAdminOpId = strAdminOpId;
    env.m_strOperatorUserId = strOperatorUserId;
    env.m_strSessionDigest = strSessionDigest;
    // 来源是在线入口的常量，调用方无法指定。
    //
    // - 这是"HTTP 不得提交 offline_queue"在构造侧的类型级保证。
    // - apply 的 verifyAdminOperator 信任命令里的 source。
    env.m_strSource = kAdminSourceOnline;
    env.m_i64NowMs = i64NowMs;
    return env;
}

std::string deriveAdminResourceId(const std::string &strAdminOpId, const std::string &strKind) {
    return sp::sha256Hex(strAdminOpId + "/" + strKind).substr(0, 32);
}

// 注入管理命令信封并计算指纹。
//
// - 业务字段由调用方拼；此处只保证信封形状一致并标注 cv。
// - 指纹基于剔除信封后的业务体。
// - cv 由调用方按该操作的最低所需版本给出：§5.9 的管理 op 是 cv=2，safe_blob_gc 启用与
//   复制边界命令同批为 cv=3。写死 2 会让 cv=3 命令在混跑门控下被误判为已支持。
// - 不放进匿名命名空间：离线引导队列（bootstrap.cpp）也要生成同形信封，并按 bootstrap
//   命令族自行给出 cv；复制一份形状必然漂移。
Json withAdminEnvelopeVersion(Json jsCommand, const AdminEnvelope &env,
                              uint64_t u64CommandVersion) {
    jsCommand["cv"] = u64CommandVersion;
    jsCommand["admin_op_id"] = env.m_strAdminOpId;
    jsCommand["operator_user_id"] = env.m_strOperatorUserId;
    jsCommand["session_digest"] = env.m_strSessionDigest;
    jsCommand["source"] = env.m_strSource;
    jsCommand["now_ms"] = env.m_i64NowMs;
    jsCommand["fingerprint"] = adminCommandFingerprint(jsCommand);
    return jsCommand;
}

namespace {

// §5.9 的既有管理 op 都是 cv=2 命令集（minimumCommandVersionForOp 的登记值一致）。
Json withAdminEnvelope(Json jsCommand, const AdminEnvelope &env) {
    return withAdminEnvelopeVersion(std::move(jsCommand), env, kAdminIndexCommandVersion);
}

}  // namespace

std::string encodeCreateProject(const std::string &strProjectId, const std::string &strProjectName,
                                const AdminEnvelope &env) {
    Json js = {{"op", kCreateProject},
               {"project_id", strProjectId},
               {"project_name", strProjectName}};
    return dumpJson(withAdminEnvelope(std::move(js), env));
}

std::string encodeRevokeToken(const std::string &strDigest, const AdminEnvelope &env) {
    Json js = {{"op", kRevokeToken}, {"digest", strDigest}};
    return dumpJson(withAdminEnvelope(std::move(js), env));
}

std::string encodeRevokeAllTokens(const std::string &strProjectId, const AdminEnvelope &env) {
    Json js = {{"op", kRevokeAllTokens}, {"project_id", strProjectId}};
    return dumpJson(withAdminEnvelope(std::move(js), env));
}

std::string encodeSetWebUserDisabled(const std::string &strUserId, bool bDisabled,
                                     const AdminEnvelope &env) {
    Json js = {{"op", kSetWebUserDisabled}, {"user_id", strUserId}, {"disabled", bDisabled}};
    return dumpJson(withAdminEnvelope(std::move(js), env));
}

std::string encodeRevokeUserSessions(const std::string &strUserId, const AdminEnvelope &env) {
    Json js = {{"op", kRevokeUserSessions}, {"user_id", strUserId}};
    return dumpJson(withAdminEnvelope(std::move(js), env));
}

std::string encodeRevokeUserProject(const std::string &strUserId, const std::string &strProjectId,
                                    const AdminEnvelope &env) {
    Json js = {{"op", kRevokeUserProject},
               {"user_id", strUserId},
               {"project_id", strProjectId}};
    return dumpJson(withAdminEnvelope(std::move(js), env));
}

std::string encodeCreateWebUserAdmin(const std::string &strUserId, const std::string &strUsername,
                                     const std::string &strUsernameNormalized,
                                     const std::string &strPasswordHash,
                                     const std::string &strDisplayName, bool bAdmin,
                                     int64_t i64CreatedAtMs, const AdminEnvelope &env) {
    Json js = {{"op", kAdminCreateWebUser},
               {"user_id", strUserId},
               {"username", strUsername},
               {"username_normalized", strUsernameNormalized},
               {"password_hash", strPasswordHash},
               {"display_name", strDisplayName},
               {"admin", bAdmin},
               {"created_at_ms", i64CreatedAtMs}};
    return dumpJson(withAdminEnvelope(std::move(js), env));
}

std::string encodeSetWebUserProjectAdmin(const std::string &strUserId,
                                         const std::string &strProjectId, bool bCanWrite,
                                         const AdminEnvelope &env) {
    Json js = {{"op", kAdminSetWebUserProject},
               {"user_id", strUserId},
               {"project_id", strProjectId},
               {"can_write", bCanWrite}};
    return dumpJson(withAdminEnvelope(std::move(js), env));
}

std::string encodePutTokenAdmin(const std::string &strDigest, const std::string &strJson,
                                const AdminEnvelope &env) {
    Json js = {{"op", kAdminPutToken}, {"digest", strDigest}, {"json", strJson}};
    return dumpJson(withAdminEnvelope(std::move(js), env));
}

// 两个功能标记的管理命令层启用入口。
//
// - cv 用登记表里的字面值：safe_blob_gc 是 cv=3 的复制边界（与 enable_safe_blob_gc 同批），
//   chunkref 索引标记属 §5.3 的 cv=2 命令集。
// - 这两个管理入口只构造 enabled=true：在线撤销会让已写入 cv=3 的集群失去新判据，
//   撤销走回滚流程（§5.8/§3.1 第 5 条）。业务编码器 encodeEnableSafeBlobGc 仍带
//   enabled 参数，用于日志重放与回滚场景。
std::string encodeAdminEnableSafeBlobGc(const AdminEnvelope &env) {
    Json js = {{"op", kAdminEnableSafeBlobGc}, {"enabled", true}};
    return dumpJson(withAdminEnvelopeVersion(std::move(js), env, kBlobGcCommandVersion));
}

std::string encodeLineageReportBlobRetireGateActivate(
    const std::string &strExpectedMode, const std::string &strExpectedValue,
    const std::string &strActivationId, const std::string &strFingerprint,
    int64_t i64NowMs, uint64_t u64Term, uint64_t u64LeaderEpoch,
    uint64_t u64ConfIndex, const std::string &strIdemTenant,
    const std::string &strIdemKey) {
    Json js = {{"op", kLineageReportBlobRetireGateActivateV1},
               {"cv", kReportBlobCommandVersion},
               {"expected_mode", strExpectedMode},
               {"activation_id", strActivationId},
               {"activation_fingerprint", strFingerprint},
               {"now_ms", i64NowMs},
               {"leader_term", u64Term},
               {"leader_epoch", u64LeaderEpoch},
               {"expected_conf_index", u64ConfIndex}};
    if (!strExpectedValue.empty()) {
        js["expected_value"] = strExpectedValue;
    }
    if (!strIdemTenant.empty() && !strIdemKey.empty()) {
        js["idempotency_tenant"] = strIdemTenant;
        js["idempotency_key"] = strIdemKey;
    }
    return encodeCommand(js);
}

std::string encodeAdminEnableChunkRefIndex(const AdminEnvelope &env) {
    Json js = {{"op", kAdminEnableChunkRefIndex}};
    return dumpJson(withAdminEnvelopeVersion(std::move(js), env, kAdminIndexCommandVersion));
}

std::string encodeAdminEnableResumableUploadAssembly(const AdminEnvelope &env) {
    // §6.3 的装配所有权语义是复制边界。
    //
    // - 显式写 enabled=true：撤销标记会让已按新语义写入的集群失去"迟到旧装配者被挡住"
    //   的判据，撤销属回滚流程（§3.1 第 5 条）。
    Json js = {{"op", kAdminEnableResumableUploadAssembly}, {"enabled", true}};
    return dumpJson(
        withAdminEnvelopeVersion(std::move(js), env, kUploadAssemblyCommandVersion));
}

std::string encodeAdminEnableConversionCancelResolution(const AdminEnvelope &env) {
    // 显式写 enabled=true：本入口只表达启用，与 safe_blob_gc 的构造同形。
    //
    // - 撤销标记会让已写入 cv=3 的集群失去新判据，撤销属回滚流程（§3.1 第 5 条）。
    Json js = {{"op", kAdminEnableConversionCancelResolution}, {"enabled", true}};
    return dumpJson(
        withAdminEnvelopeVersion(std::move(js), env, kCancelResolutionCommandVersion));
}

// admin_result_v1 复制边界的启用入口（§9 第 8 条）。
//
// - cv 用登记表里的字面 3（kAdminResultCommandVersion）：复制语义只跟这条边界绑定，二进制
//   最高支持版本升高不得把它一起抬高。
// - 显式写 enabled=true：撤销标记会让已落盘的失败首结果失去判据，撤销属回滚流程。
std::string encodeEnableAdminResultV1(const AdminEnvelope &env) {
    Json js = {{"op", kEnableAdminResultV1}, {"enabled", true}};
    return dumpJson(withAdminEnvelopeVersion(std::move(js), env, kAdminResultCommandVersion));
}

// credential_order_v1 复制边界的两个启用命令。
//
// - cv 用登记表里的字面 3（kCredentialOrderCommandVersion）：撤销的顺序语义只跟这条边界
//   绑定，二进制最高支持版本升高不得把它一起抬高。
// - 显式写 enabled=true：撤销会让已按顺序语义写入的集群失去判据，旧墙钟水位重新成为判据，
//   撤销属回滚流程；本入口没有 enabled=false 的构造原语。
std::string encodeEnableCredentialOrderV1(const AdminEnvelope &env) {
    Json js = {{"op", kEnableCredentialOrderV1}, {"enabled", true}};
    return dumpJson(
        withAdminEnvelopeVersion(std::move(js), env, kCredentialOrderCommandVersion));
}

std::string encodeAdminEnableCredentialOrderV1(const AdminEnvelope &env) {
    Json js = {{"op", kAdminEnableCredentialOrderV1}, {"enabled", true}};
    return dumpJson(
        withAdminEnvelopeVersion(std::move(js), env, kCredentialOrderCommandVersion));
}

// cv=10：不可变项目质量配置与项目激活的编码器。
//
// - cv 由登记表注入（kQualityProjectConfigCommandVersion=10），调用方不显式写。
// - 配置正文原样携带：摘要与 config_id 由 apply 对规范化配置重算，命令不预先声明 ID，
//   避免"命令里的 ID 与正文不符"的分叉。
// - 时间与操作者来自受信入口，apply 不读时钟。
namespace {
void appendIdempotencyFields(Json &js, const std::string &strTenant, const std::string &strKey,
                             const std::string &strFingerprint, int64_t i64NowMs) {
    if (strTenant.empty() || strKey.empty()) {
        return;
    }
    js["idempotency_tenant"] = strTenant;
    js["idempotency_key"] = strKey;
    js["idempotency_fingerprint"] = strFingerprint;
    js["idempotency_status"] = 200;
    js["idempotency_created_at_ms"] = i64NowMs;
}
}  // namespace

std::string encodeCreateQualityProjectConfig(const std::string &strProjectId, const Json &jsConfig,
                                             const std::string &strActorId,
                                             const std::string &strSessionDigest,
                                             const std::string &strCreatedAt, int64_t i64NowMs,
                                             const std::string &strIdempotencyTenant,
                                             const std::string &strIdempotencyKey,
                                             const std::string &strIdempotencyFingerprint) {
    Json js = {{"op", kCreateQualityProjectConfig},
               {"project_id", strProjectId},
               {"actor_id", strActorId},
               {"session_digest", strSessionDigest},
               {"config", jsConfig},
               {"created_at", strCreatedAt},
               {"now_ms", i64NowMs}};
    appendIdempotencyFields(js, strIdempotencyTenant, strIdempotencyKey, strIdempotencyFingerprint,
                            i64NowMs);
    return encodeCommand(js);
}

std::string encodeSetQualityProjectActivation(
    const std::string &strProjectId, uint64_t u64ExpectedRevision, bool bEnabled,
    const std::string &strConfigId, const std::string &strConfigDigest,
    const std::string &strActorId, const std::string &strSessionDigest,
    const std::string &strUpdatedAt, int64_t i64NowMs, const std::string &strIdempotencyTenant,
    const std::string &strIdempotencyKey, const std::string &strIdempotencyFingerprint) {
    Json js = {{"op", kSetQualityProjectActivation},
               {"project_id", strProjectId},
               {"actor_id", strActorId},
               {"session_digest", strSessionDigest},
               {"expected_revision", u64ExpectedRevision},
               {"enabled", bEnabled},
               {"config_id", strConfigId},
               {"config_digest", strConfigDigest},
               {"updated_at", strUpdatedAt},
               {"now_ms", i64NowMs}};
    appendIdempotencyFields(js, strIdempotencyTenant, strIdempotencyKey, strIdempotencyFingerprint,
                            i64NowMs);
    return encodeCommand(js);
}

}  // namespace cmd
}  // namespace engine
}  // namespace sp

namespace sp::engine::cmd {

std::string encodeLineageAdmin(bool bEnabled, uint64_t u64ExpectedRevision,
                               const std::string &strUpdatedAt, int64_t i64NowMs,
                               const std::string &strIdempotencyTenant,
                               const std::string &strIdempotencyKey,
                               const std::string &strIdempotencyFingerprint) {
    Json js = {{"op", kLineageAdmin},
               {"enabled", bEnabled},
               {"expected_revision", u64ExpectedRevision},
               {"updated_at", strUpdatedAt},
               {"now_ms", i64NowMs}};
    if (!strIdempotencyTenant.empty() && !strIdempotencyKey.empty()) {
        js["idempotency_tenant"] = strIdempotencyTenant;
        js["idempotency_key"] = strIdempotencyKey;
        js["idempotency_fingerprint"] = strIdempotencyFingerprint;
        js["idempotency_status"] = 200;
    }
    return encodeCommand(js);
}

std::string encodeLineageAtomicOutboxActivate(
    bool bEnabled, uint64_t u64ExpectedRevision, const std::string &strUpdatedAt,
    int64_t i64NowMs, uint64_t u64LeaderTerm, uint64_t u64LeaderEpoch,
    uint64_t u64ExpectedConfIndex, const std::string &strIdempotencyTenant,
    const std::string &strIdempotencyKey, const std::string &strIdempotencyFingerprint) {
    // 显式 cv45；不能依赖 minimumCommandVersionForOp 的回退，也不能让普通 lineage_admin
    // 借用该版本。Leader 身份/配置索引随命令固化，供最终 append 围栏复核。
    Json js = {{"op", kLineageAtomicOutboxActivateV1},
               {"cv", kAtomicOutboxCommandVersion},
               {"enabled", bEnabled},
               {"expected_revision", u64ExpectedRevision},
               {"atomic_outbox", true},
               {"updated_at", strUpdatedAt},
               {"now_ms", i64NowMs},
               {"leader_term", u64LeaderTerm},
               {"leader_epoch", u64LeaderEpoch},
               {"expected_conf_index", u64ExpectedConfIndex}};
    if (!strIdempotencyTenant.empty() && !strIdempotencyKey.empty()) {
        js["idempotency_tenant"] = strIdempotencyTenant;
        js["idempotency_key"] = strIdempotencyKey;
        js["idempotency_fingerprint"] = strIdempotencyFingerprint;
        js["idempotency_status"] = 200;
    }
    return encodeCommand(js);
}

std::string encodeLineageReportBlobGateActivate(
    const std::string &strExpectedMode, const std::string &strExpectedValue,
    const std::string &strActivationId, const std::string &strFingerprint, int64_t i64NowMs,
    uint64_t u64LeaderTerm, uint64_t u64LeaderEpoch, uint64_t u64ExpectedConfIndex,
    const std::string &strIdempotencyTenant, const std::string &strIdempotencyKey) {
    Json js = {{"op", kLineageReportBlobGateActivateV1},
               {"cv", kLineageReportBlobCommandVersion},
               {"expected_mode", strExpectedMode},
               {"activation_id", strActivationId},
               {"activation_fingerprint", strFingerprint},
               {"now_ms", i64NowMs},
               {"leader_term", u64LeaderTerm},
               {"leader_epoch", u64LeaderEpoch},
               {"expected_conf_index", u64ExpectedConfIndex}};
    if (!strExpectedValue.empty()) {
        js["expected_value"] = strExpectedValue;
    }
    if (!strIdempotencyTenant.empty() && !strIdempotencyKey.empty()) {
        js["idempotency_tenant"] = strIdempotencyTenant;
        js["idempotency_key"] = strIdempotencyKey;
    }
    return encodeCommand(js);
}

std::string encodeLineageReportBlobStage(Json jsFields) {
    jsFields["op"] = kLineageReportBlobStageV1;
    jsFields["cv"] = kLineageReportBlobCommandVersion;
    return encodeCommand(jsFields);
}

std::string encodeLineageReportBlobChunkCommit(Json jsFields) {
    jsFields["op"] = kLineageReportBlobChunkCommitV1;
    jsFields["cv"] = kLineageReportBlobCommandVersion;
    return encodeCommand(jsFields);
}

std::string encodeLineageReportBlobPublish(Json jsFields) {
    jsFields["op"] = kLineageReportBlobPublishV1;
    jsFields["cv"] = kLineageReportBlobCommandVersion;
    return encodeCommand(jsFields);
}

std::string encodeLineageReportBlobPurge(Json jsFields) {
    jsFields["op"] = kLineageReportBlobPurgeV1;
    jsFields["cv"] = kLineageReportBlobCommandVersion;
    return encodeCommand(jsFields);
}

std::string encodeLineageIngest(const std::string &strProjectId, const std::vector<Json> &vFacts,
                                const std::string &strCreatedAt,
                                uint64_t u64CommandVersion) {
    Json js = {{"op", kLineageIngest},
               {"project_id", strProjectId},
               {"facts", vFacts},
               {"created_at", strCreatedAt}};
    // 只有显式一致语义才写 cv26；缺省保持 cv11，历史重放/旧调用点形状不变。
    if (u64CommandVersion != kLineageCommandVersion) {
        js["cv"] = u64CommandVersion;
    }
    return encodeCommand(js);
}

std::string encodeLineageImportTransition(const std::string &strProjectId,
                                          const std::string &strImportId,
                                          const std::string &strAction,
                                          uint64_t u64ExpectedRevision,
                                          uint64_t u64ExpectedEpoch,
                                          const std::string &strActorId, const std::string &strNow) {
    // 新写方显式 cv26：apply 必须同时 CAS 公开 revision 与私有 import_meta.epoch。
    Json js = {{"op", kLineageImportTransition},
               {"cv", kStateConsistencyCommandVersion},
               {"project_id", strProjectId},
               {"import_id", strImportId},
               {"action", strAction},
               {"expected_revision", u64ExpectedRevision},
               {"expected_epoch", u64ExpectedEpoch},
               {"actor_id", strActorId},
               {"now", strNow}};
    return encodeCommand(js);
}

std::string encodeLineageImportState(const std::string &strProjectId,
                                     const std::string &strImportId,
                                     const std::string &strAction, const Json &jsTask,
                                     const Json &jsRecords, const Json &jsItems,
                                     uint64_t u64ExpectedEpoch,
                                     uint64_t u64CommandVersion) {
    Json js = {{"op", kLineageImportState},
               {"project_id", strProjectId},
               {"import_id", strImportId},
               {"action", strAction},
               {"expected_epoch", u64ExpectedEpoch}};
    if (u64CommandVersion != kLineageCommandVersion) {
        js["cv"] = u64CommandVersion;
    }
    if (!jsTask.is_null()) {
        js["task"] = jsTask;
    }
    if (!jsRecords.is_null()) {
        js["records"] = jsRecords;
    }
    if (!jsItems.is_null()) {
        js["items"] = jsItems;
    }
    return encodeCommand(js);
}

std::string encodeLineageReviewDrain(const std::string &strProjectId, size_t nLimit,
                                     const std::string &strNow) {
    // 新写方显式 cv26：apply 走"只结清实际裁决项 + 同批进度"的 consistent 路径。
    Json js = {{"op", kLineageReviewDrain},
               {"cv", kStateConsistencyCommandVersion},
               {"project_id", strProjectId},
               {"limit", nLimit},
               {"now", strNow}};
    return encodeCommand(js);
}

std::string encodeLineageOutboxAck(const std::string &strProjectId, const Json &vOutboxIds) {
    Json js = {{"op", kLineageOutboxAck}, {"project_id", strProjectId}, {"outbox_ids", vOutboxIds}};
    return encodeCommand(js);
}

std::string encodeLineageBackfillTask(const std::string &strProjectId, const Json &jsTask) {
    Json js = {{"op", kLineageBackfillTask}, {"project_id", strProjectId}, {"task", jsTask}};
    return encodeCommand(js);
}

std::string encodeLineageRebuildPhase(const std::string &strProjectId,
                                      const std::string &strRebuildId,
                                      const std::string &strPhase, uint64_t u64Cursor,
                                      uint64_t u64Batch, const std::string &strNow) {
    Json js = {{"op", kLineageRebuild},
               {"project_id", strProjectId},
               {"rebuild_id", strRebuildId},
               {"phase", strPhase},
               {"cursor", u64Cursor},
               {"batch", u64Batch},
               {"now", strNow}};
    return encodeCommand(js);
}

std::string encodeLineageRebuild(const std::string &strProjectId, const std::string &strRebuildId,
                                 const std::string &strCreatedAt,
                                 const std::string &strCompletedAt) {
    Json js = {{"op", kLineageRebuild},
               {"project_id", strProjectId},
               {"rebuild_id", strRebuildId},
               {"created_at", strCreatedAt},
               {"completed_at", strCompletedAt}};
    return encodeCommand(js);
}

std::string encodeLineageConflictResolve(const std::string &strProjectId,
                                         const std::string &strConflictId,
                                         uint64_t u64ExpectedRevision,
                                         const std::string &strDecision,
                                         const Json &jsSelectedSha256,
                                         const std::string &strReason,
                                         const std::string &strActorId,
                                         const std::string &strRecordedAt) {
    Json js = {{"op", kLineageConflictResolve},
               {"project_id", strProjectId},
               {"conflict_id", strConflictId},
               {"expected_revision", u64ExpectedRevision},
               {"decision", strDecision},
               {"selected_record_sha256", jsSelectedSha256},
               {"reason", strReason},
               {"actor_id", strActorId},
               {"recorded_at", strRecordedAt}};
    return encodeCommand(js);
}

std::string encodeLineageImportCommit(const std::string &strProjectId,
                                      const std::string &strImportId,
                                      const std::string &strTransferId, const Json &jsSourceRef,
                                      const std::string &strCreatedAt, const Json &vRecords,
                                      const Json &vItems,
                                      uint64_t u64ExpectedEpoch) {
    Json js = {{"op", kLineageImportCommit},
               {"project_id", strProjectId},
               {"import_id", strImportId},
               {"transfer_id", strTransferId},
               {"source_ref", jsSourceRef},
               {"created_at", strCreatedAt},
               {"records", vRecords},
               {"items", vItems}};
    if (u64ExpectedEpoch > 0) {
        js["expected_epoch"] = u64ExpectedEpoch;
    }
    return encodeCommand(js);
}

std::string encodeLineageQueryPublishBlob(const std::string &strProjectId,
                                          const std::string &strQueryId,
                                          const std::string &strReportBlobId,
                                          const std::string &strReportSha256,
                                          const Json &jsHeader, const std::string &strObservedAt) {
    Json js = {{"op", kLineageQueryPublish},
               {"project_id", strProjectId},
               {"query_id", strQueryId},
               {"report_blob_id", strReportBlobId},
               {"report_sha256", strReportSha256},
               {"report_header", jsHeader},
               {"observed_at", strObservedAt}};
    return encodeCommand(js);
}

std::string encodeLineageQueryPublish(const std::string &strProjectId,
                                      const std::string &strQueryId, const Json &jsReport,
                                      const std::string &strObservedAt) {
    Json js = {{"op", kLineageQueryPublish},
               {"project_id", strProjectId},
               {"query_id", strQueryId},
               {"report", jsReport},
               {"observed_at", strObservedAt}};
    return encodeCommand(js);
}

std::string encodeLineageQueryPurge(const std::string &strProjectId,
                                    const std::string &strQueryId,
                                    uint64_t u64ExpectedRevision, const std::string &strReason,
                                    const std::string &strPurgedAt) {
    Json js = {{"op", kLineageQueryPurge},
               {"project_id", strProjectId},
               {"query_id", strQueryId},
               {"expected_revision", u64ExpectedRevision},
               {"reason", strReason},
               {"purged_at", strPurgedAt}};
    return encodeCommand(js);
}

std::string encodeLineageQueryPurgeV2(const std::string &strProjectId,
                                      const std::string &strQueryId,
                                      uint64_t u64ExpectedRevision, const std::string &strReason,
                                      const std::string &strPurgedAt) {
    return encodeCommand({{"op", kLineageQueryPurgeV2},
                          {"project_id", strProjectId},
                          {"query_id", strQueryId},
                          {"expected_revision", u64ExpectedRevision},
                          {"reason", strReason},
                          {"purged_at", strPurgedAt}});
}

std::string encodeLineageReportBlobAdoptScan(uint64_t u64Limit) {
    return encodeCommand({{"op", kLineageReportBlobAdoptScan}, {"limit", u64Limit}});
}

std::string encodeLineageReportBlobRetireScan(uint64_t u64Limit, int64_t i64NowMs) {
    return encodeCommand({{"op", kLineageReportBlobRetireScan},
                          {"limit", u64Limit},
                          {"now_ms", i64NowMs}});
}

std::string encodeLineageReportBlobRetire(const std::string &strProjectId,
                                          const std::string &strQueryId,
                                          const std::string &strBlobId, int64_t i64NowMs) {
    return encodeCommand({{"op", kLineageReportBlobRetire},
                          {"project_id", strProjectId},
                          {"query_id", strQueryId},
                          {"blob_id", strBlobId},
                          {"now_ms", i64NowMs}});
}

std::string encodeLineageReportBlobRetireComplete(
    const std::string &strProjectId, const std::string &strBlobId,
    const std::string &strChunkId, uint64_t u64ChunkGeneration,
    uint64_t u64OwnerGeneration, const std::string &strExpectedRetireValue,
    const std::string &strExpectedOwnerValue, const std::vector<Json> &vReplicaOutcomes) {
    return encodeCommand({{"op", kLineageReportBlobRetireComplete},
                          {"project_id", strProjectId},
                          {"blob_id", strBlobId},
                          {"chunk_id", strChunkId},
                          {"chunk_generation", u64ChunkGeneration},
                          {"owner_generation", u64OwnerGeneration},
                          {"expected_retire_value", strExpectedRetireValue},
                          {"expected_owner_value", strExpectedOwnerValue},
                          {"replica_outcomes", vReplicaOutcomes}});
}

std::string encodeLineageReconcileReportQuota(const std::string &strProjectId,
                                              const std::string &strNow,
                                              const std::string &strReason) {
    return encodeCommand({{"op", kLineageMaintenanceV1},
                          {"action", "reconcile_report_quota"},
                          {"project_id", strProjectId},
                          {"now", strNow},
                          {"reason", strReason}});
}

std::string encodeLineageRenewImportLease(const std::string &strProjectId,
                                          const std::string &strImportId, uint64_t u64ExpectedEpoch,
                                          uint64_t u64ExpectedAttempt, uint64_t u64Term,
                                          uint64_t u64NowMs, uint64_t u64LeaseMs) {
    return encodeCommand({{"op", kLineageMaintenanceV1},
                          {"action", "renew_import_lease"},
                          {"project_id", strProjectId},
                          {"import_id", strImportId},
                          {"expected_epoch", u64ExpectedEpoch},
                          {"expected_attempt", u64ExpectedAttempt},
                          {"term", u64Term},
                          {"now_ms", u64NowMs},
                          {"lease_ms", u64LeaseMs}});
}

std::string encodeLineageCompleteImportLease(const std::string &strProjectId,
                                             const std::string &strImportId,
                                             const std::string &strOutcome, const Json &jsTask,
                                             const Json &jsRecords, const Json &jsItems,
                                             uint64_t u64ExpectedEpoch, uint64_t u64ExpectedAttempt,
                                             uint64_t u64Term, uint64_t u64ExpectedLeaseUntilMs,
                                             uint64_t u64NowMs) {
    // 新写方显式 cv26：续租后的终结复用同一围栏，但 finish 主体按实际逐项裁决落盘。
    // 历史 cv24 日志保持旧 finish 语义（见 engine_lineage.cpp 的内层版本分支）。
    Json js = {{"op", kLineageMaintenanceV1},
               {"cv", kStateConsistencyCommandVersion},
               {"action", "complete_import_lease"},
               {"project_id", strProjectId},
               {"import_id", strImportId},
               {"outcome", strOutcome},
               {"expected_epoch", u64ExpectedEpoch},
               {"expected_attempt", u64ExpectedAttempt},
               {"term", u64Term},
               {"expected_lease_until_ms", u64ExpectedLeaseUntilMs},
               {"now_ms", u64NowMs}};
    if (!jsTask.is_null()) {
        js["task"] = jsTask;
    }
    if (!jsRecords.is_null()) {
        js["records"] = jsRecords;
    }
    if (!jsItems.is_null()) {
        js["items"] = jsItems;
    }
    return encodeCommand(js);
}

std::string encodeLineageReclaimGeneration(const std::string &strProjectId,
                                           uint64_t u64TargetGeneration, uint64_t u64ExpectedActive,
                                           uint64_t u64ExpectedBuilding, uint64_t u64Term,
                                           uint64_t u64MaxKeys, const std::string &strNow) {
    return encodeCommand({{"op", kLineageMaintenanceV1},
                          {"action", "reclaim_generation"},
                          {"project_id", strProjectId},
                          {"target_generation", u64TargetGeneration},
                          {"expected_active", u64ExpectedActive},
                          {"expected_building", u64ExpectedBuilding},
                          {"term", u64Term},
                          {"max_keys", u64MaxKeys},
                          {"now", strNow}});
}


}  // namespace sp::engine::cmd

