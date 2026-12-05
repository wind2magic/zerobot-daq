/**
 * @file engine_rpc_backend.cpp
 * @brief NodeRpcBackend 的实现：把对端 RPC 转成本地引擎动作。
 *
 * 约束：
 *   - 返回 nullopt / false 表示本节点当前无法服务（未选出 Leader、本地不可读等），RPC 层
 *     映射为 UNAVAILABLE，由对端重试。
 *   - 接收侧授权只来自本节点已 apply 的状态（墓碑、pending、成员表），请求者自称 Leader
 *     不构成授权。
 *   - 判定用的时间与边界由请求携带，本文件不读本机时钟。
 *   - 转发到 Leader 的 propose 与本地提交走同一套命令版本门控。
 */
#include "engine/distributed_engine.h"

#include <algorithm>
#include <optional>
#include <string>

#include "common/error.h"
#include "common/jsonutil.h"
#include "common/log.h"
#include "common/metrics.h"
#include "engine/command.h"
#include "engine/engine_internal.h"
#include "engine/snapshotchunk.h"

namespace sp {
namespace engine {

/**
 * @brief 成功提交后按信封标记计"Leader 归属"指标：只对**本机真正完成 propose** 的节点计一次。
 *
 * - 入参 `jsCommand` 是**调用方已解析**的命令对象（commit 的 jsTopologyCommand、
 *   onPropose 的 jsForward）：本函数不再第三次解析命令正文，热路径上没有额外解析成本。
 * - 先用 op（必要时 operation）字符串短路，非目标命令在读结果前就返回。
 * - 结果只认**严格 JSON 且 ok == true** 的成功信封；空/非 JSON/非对象/ok 非 true 一律静默返回，
 *   指标异常不得改变业务返回值与原业务路径。
 * - 幂等重放的信封不带这些标记（标记只在首次执行写进 apply 外层），重放不会重复计数；
 *   Follower 转发返回的分支也不会调用本函数，因此不会在转发节点上重复计。
 */
/* static */ void DistributedEngine::countLeaderOwnedQualityMetric(const Json &jsCommand,
                                                                  const std::string &strResult) {
    if (strResult.empty() || !jsCommand.is_object()) return;
    // 安全读字符串：字段缺失或类型不符一律按空串处理，不抛异常。
    const auto fnText = [](const Json &js, const char *szKey) -> std::string {
        const auto iterField = js.find(szKey);
        return (iterField != js.end() && iterField->is_string())
                   ? iterField->get<std::string>()
                   : std::string();
    };
    const std::string strOp = fnText(jsCommand, "op");
    const bool bRecheck =
        strOp == std::string("quality_workflow") && fnText(jsCommand, "operation") == "recheck";
    const bool bTransition = strOp == std::string(cmd::kTransitionConversion);
    if (!bRecheck && !bTransition) return;
    try {
        const Json jsResult = parseJsonStrict(strResult, "commit result");
        if (!jsResult.is_object()) return;
        // 只认成功信封：ok 必须是 JSON true（字符串 "true"、数字 1 都不算）。
        if (jsResult.value("ok", Json()) != Json(true)) return;
        if (bRecheck && jsResult.value("recheck_created", Json()) == Json(true))
            Metrics::instance().increment("sp_quality_recheck_total");
        if (bTransition && jsResult.value("late_result", Json()) == Json(true))
            Metrics::instance().increment("sp_quality_late_result_total");
    } catch (const std::exception &) {
        // 解析失败只吞掉：指标不得改变业务路径。
    }
}

// ---- 对端 RPC 入口：把远端动作转成本地引擎调用 ----
// 返回值约定：
//
// - nullopt / false 表示本节点当前无法服务，RPC 层映射为 UNAVAILABLE 让对端重试。
// - 成功时携带本地结果，状态由 apply 的日志条目决定，接收侧不改本地状态。

std::optional<RequestVoteReply> DistributedEngine::onRequestVote(const RequestVoteArgs &args) {
    if (m_raft == nullptr) {
        return std::nullopt;
    }
    return m_raft->handleRequestVote(args);
}

std::optional<AppendEntriesReply> DistributedEngine::onAppendEntries(
    const AppendEntriesArgs &args) {
    if (m_raft == nullptr) {
        return std::nullopt;
    }
    return m_raft->handleAppendEntries(args);
}

bool DistributedEngine::onInstallSnapshot(uint64_t u64Term, const std::string &strLeaderId,
                                          uint64_t u64SnapshotIndex, uint64_t u64SnapshotTerm,
                                          const std::string &strSnapshot) {
    if (m_raft == nullptr) {
        return false;
    }
    return m_raft->handleInstallSnapshot(u64Term, strLeaderId, u64SnapshotIndex,
                                         u64SnapshotTerm, strSnapshot);
}

bool DistributedEngine::onInstallSnapshotChunked(const SnapshotChunkMessage &msg) {
    if (m_raft == nullptr) {
        return false;
    }
    // 接收端无开关，两种请求形状都兼容；中间块接收成功与 done 块安装完成都返回 true，
    // 被拒或失败返回 false。
    return m_raft->handleInstallSnapshotChunked(msg);
}

SnapshotCapabilities DistributedEngine::onSnapshotCapabilities() const {
    // 本二进制支持 format:3、独立分块 RPC 与固定六 CF（§5.6.3/§5.6.5）。
    //
    // - 接收侧无开关，能力恒为真。
    // - 发送侧是否使用由 SNAPSHOT_SEND_FORMAT 与全体成员协商决定。
    SnapshotCapabilities caps;
    caps.m_u32MaxFormat = kSnapshotLocalMaxFormat;
    caps.m_bSupportsChunked = true;
    caps.m_u32CfSchemaVersion = kSnapshotCfSchemaVersion;
    return caps;
}

uint64_t DistributedEngine::onCurrentTerm() const {
    return m_raft != nullptr ? m_raft->currentTerm() : 0;
}

ReplicaWriteStatus DistributedEngine::onStoreReplicaChunk(const std::string &strChunkId,
                                                          uint64_t u64Generation,
                                                          const char *pData, uint64_t u64Length,
                                                          std::string &strError) {
    if (m_store == nullptr) {
        strError = "ChunkStore 未就绪";
        return ReplicaWriteStatus::kUnavailable;
    }
    // 副本侧在写文件前复核预约代际，挡住 false-durable（store-design §11）。
    //
    // - 判据是预约那一代已被实际回收（u64Generation <= max_gc）。
    // - 普通 alloc 与并发提交不使在途预约失效；旧判据用 chunkGenerationFloor >
    //   u64Generation 会误拒同内容的并发上传，副本复制白做。
    // - ChunkStore::writeChunk 的标记核对只在本节点已持有该块文件且标记更大时触发。
    //   对尚无该块文件的全新副本，被 GC 取代的旧预约会被照单全收并报告 durable，随后
    //   带新代际的删除把它清掉，即假 durable。这里在写文件前按 max_gc 拒绝，与本地有无
    //   文件无关。
    // - u64Generation == 0 保留历史与未分配记录的旁路语义。
    //
    // 启用 chunk_gc_v2 后不再有零代际运行期旁路。
    //
    // - 零代写会绕过 max_gc，把已确认回收的旧副本放回在线目录。
    // - 写入入口一律要求非零预约；块锁内 ChunkStore 的代际闸门会再复核一次，这里只是
    //   入口处的明确拒绝。
    const bool bChunkGcV2 = m_meta != nullptr && m_meta->chunkGcV2Enabled();
    if (bChunkGcV2 && u64Generation == 0) {
        strError = "启用 chunk_gc_v2 后要求非零预约代际，需重新分配";
        Metrics::instance().increment("sp_chunk_gc_zero_generation_write_rejected_total");
        return ReplicaWriteStatus::kUnavailable;
    }
    if (u64Generation != 0 && m_meta != nullptr &&
        u64Generation <= m_meta->chunkMaxGcGeneration(strChunkId)) {
        strError = "预约已被回收，需重新分配代际";
        return ReplicaWriteStatus::kUnavailable;
    }
    // 副本写入在实际新增字节前检查空间。
    //
    // - 复用完整的同内容文件不新增字节，无需检查。
    // - 空间不足报告 kInsufficientStorage，发送端据此把最终 HTTP 区分为 507。
    // - 不允许把该情况报告成 durable：否则会写满磁盘，并拖垮同盘的 Raft 与 Meta RocksDB。
    if (!m_store->hasChunk(strChunkId)) {
        ChunkStore::WriteReserve reserveReplica;
        try {
            reserveReplica = m_store->reserveForWrite(u64Length);
        } catch (const std::exception &errorException) {
            strError = std::string("容量不足: ") + errorException.what();
            return ReplicaWriteStatus::kInsufficientStorage;
        }
        // 从副本落盘复用主副本路径：内容寻址、临时文件、fsync、原子改名。
        //
        // - 成功即 durable（§4）；请求 ID 用 chunk_id 本身，重放幂等。
        // - 代际同时落盘为文件标记，删除核对靠它（store-design §11）。
        const ChunkIoResult resWrite =
            m_store->writeChunk(strChunkId, strChunkId, pData, u64Length, u64Generation);
        if (!resWrite.m_bOk) {
            strError = resWrite.m_strError;
            // 按稳定错误码分类，不匹配错误文本：含"空间"字样的 IO 故障不是容量不足。
            if (resWrite.m_strCode == sp::errcode::kInsufficientStorage) {
                return ReplicaWriteStatus::kInsufficientStorage;
            }
            return ReplicaWriteStatus::kUnavailable;
        }
        return ReplicaWriteStatus::kDurable;
    }
    const ChunkIoResult resWrite =
        m_store->writeChunk(strChunkId, strChunkId, pData, u64Length, u64Generation);
    if (!resWrite.m_bOk) {
        strError = resWrite.m_strError;
        if (resWrite.m_strCode == sp::errcode::kInsufficientStorage) {
            return ReplicaWriteStatus::kInsufficientStorage;
        }
        return ReplicaWriteStatus::kUnavailable;
    }
    return ReplicaWriteStatus::kDurable;
}

bool DistributedEngine::onReadReplicaChunk(const std::string &strChunkId, uint64_t u64Offset,
                                           uint64_t u64Length, std::string &strOut,
                                           std::string &strError) {
    if (m_store == nullptr) {
        strError = "ChunkStore 未就绪";
        return false;
    }
    const ChunkIoResult resRead = m_store->readChunk(strChunkId, u64Offset, u64Length, strOut);
    if (!resRead.m_bOk) {
        strError = resRead.m_strError;
        return false;
    }
    return true;
}

bool DistributedEngine::onDeleteReplicaChunk(const std::string &strChunkId,
                                             uint64_t u64Generation) {
    std::string strDetail;
    return onDeleteReplicaChunkClassified(strChunkId, u64Generation, strDetail) ==
           ReplicaDeleteStatus::kDeleted;
}

ReplicaDeleteStatus DistributedEngine::onDeleteReplicaChunkClassified(
    const std::string &strChunkId, uint64_t u64Generation, std::string &strDetail) {
    strDetail.clear();
    if (m_store == nullptr) {
        strDetail = "io_error: ChunkStore 未就绪";
        return ReplicaDeleteStatus::kIoError;
    }
    // 删除授权的唯一来源是本节点已 apply 的可解析 chunkgc/<id> 墓碑。
    //
    // - 请求 generation 必须精确等于墓碑 generation。
    // - 不回退到活跃块记录、本地文件标签、缺省 0 或 UINT64_MAX：落后节点若按块记录授权，
    //   会真删健康副本，追平后墓碑又被判过时清掉，副本永久缺失。
    if (m_meta == nullptr) {
        // 状态机尚未就绪：无法判定墓碑，保留删除意图由发送侧重试。
        strDetail = "tombstone_missing: 状态机未就绪";
        Metrics::instance().increment("sp_replica_delete_retryable_total");
        return ReplicaDeleteStatus::kRetryable;
    }
    const auto optTombstone = m_meta->getChunkGc(strChunkId);
    if (!optTombstone.has_value()) {
        // 落后的 Follower：墓碑还在 Raft 日志里没 apply。
        //
        // - 这是可重试失败，不代表副本已清除。
        // - 发送侧必须保留墓碑，等本节点追平后重试。
        strDetail = "tombstone_missing: chunkgc 尚未在本节点 apply";
        Metrics::instance().increment("sp_replica_delete_retryable_total");
        return ReplicaDeleteStatus::kRetryable;
    }
    uint64_t u64TombstoneGen = 0;
    try {
        const Json jsGc = parseJsonStrict(*optTombstone, "ChunkGc");
        // 缺 generation 字段不是"缺省 0"：无法判定代际的墓碑不构成任何授权。
        if (!jsGc.is_object() || !jsGc.contains("generation") ||
            !jsGc["generation"].is_number_unsigned()) {
            strDetail = "tombstone_invalid: 墓碑缺 generation 字段";
            Metrics::instance().increment("sp_replica_delete_rejected_total");
            logWarn("engine.delete_replica_chunk_rejected",
                    {{"node_id", m_config.m_strNodeId},
                     {"chunk_id", strChunkId},
                     {"reason", "tombstone_invalid"}});
            return ReplicaDeleteStatus::kRejected;
        }
        u64TombstoneGen = jsGc["generation"].get<uint64_t>();
    } catch (const std::exception &) {
        strDetail = "tombstone_invalid: 墓碑不可解析";
        Metrics::instance().increment("sp_replica_delete_rejected_total");
        logWarn("engine.delete_replica_chunk_rejected",
                {{"node_id", m_config.m_strNodeId},
                 {"chunk_id", strChunkId},
                 {"reason", "tombstone_invalid"}});
        return ReplicaDeleteStatus::kRejected;
    }
    if (u64Generation != u64TombstoneGen) {
        strDetail = "generation_conflict: 请求代际 " + std::to_string(u64Generation) +
                    " 不等于墓碑代际 " + std::to_string(u64TombstoneGen);
        Metrics::instance().increment("sp_replica_delete_rejected_total");
        logWarn("engine.delete_replica_chunk_rejected",
                {{"node_id", m_config.m_strNodeId},
                 {"chunk_id", strChunkId},
                 {"reason", "generation_mismatch"},
                 {"generation", u64Generation},
                 {"tombstone_generation", u64TombstoneGen}});
        return ReplicaDeleteStatus::kRejected;
    }
    // 活跃块记录代际更新于墓碑：墓碑已被新写入取代，旧删除不得动新副本。
    //
    // - 记录代际允许高于本地文件标签，因此这一条与文件标记各自独立判定（§11）。
    if (const auto optChunk = m_meta->getChunk(strChunkId);
        optChunk.has_value() && optChunk->m_u64Generation > u64TombstoneGen) {
        strDetail = "generation_conflict: 活跃块记录代际 " +
                    std::to_string(optChunk->m_u64Generation) + " 更新于墓碑代际 " +
                    std::to_string(u64TombstoneGen);
        Metrics::instance().increment("sp_replica_delete_rejected_total");
        logWarn("engine.delete_replica_chunk_rejected",
                {{"node_id", m_config.m_strNodeId},
                 {"chunk_id", strChunkId},
                 {"reason", "superseded_by_record"},
                 {"record_generation", optChunk->m_u64Generation},
                 {"tombstone_generation", u64TombstoneGen}});
        return ReplicaDeleteStatus::kRejected;
    }
    // 本地文件标记高于墓碑代际：这份文件由更新的一次写入产生。
    //
    // - 典型现场是新上传已落盘、元数据尚未提交。
    // - 这里只给诊断；权威核对在 ChunkStore::deleteChunk 的按块锁内完成，避免核对通过后
    //   删除时已被新写入替换的 TOCTOU。
    if (const auto optTag = m_store->readChunkTag(strChunkId);
        optTag.has_value() && *optTag > u64TombstoneGen) {
        strDetail = "generation_conflict: 本地文件标记 " + std::to_string(*optTag) +
                    " 更新于墓碑代际 " + std::to_string(u64TombstoneGen);
        Metrics::instance().increment("sp_replica_delete_rejected_total");
        logWarn("engine.delete_replica_chunk_rejected",
                {{"node_id", m_config.m_strNodeId},
                 {"chunk_id", strChunkId},
                 {"reason", "superseded_by_file_tag"},
                 {"file_tag", *optTag},
                 {"tombstone_generation", u64TombstoneGen}});
        return ReplicaDeleteStatus::kRejected;
    }
    const ChunkIoResult resDelete = m_store->deleteChunk(strChunkId, u64Generation);
    if (!resDelete.m_bOk) {
        // 授权成立但落盘失败：保留删除意图（可重试），绝不报告"已清除"。
        strDetail = "io_error: " + resDelete.m_strError;
        Metrics::instance().increment("sp_replica_delete_io_error_total");
        logWarn("engine.delete_replica_chunk_io_error",
                {{"node_id", m_config.m_strNodeId},
                 {"chunk_id", strChunkId},
                 {"generation", u64Generation},
                 {"error", resDelete.m_strError}});
        return ReplicaDeleteStatus::kIoError;
    }
    // 文件本就不存在时 deleteChunk 返回成功：按同墓碑幂等成功（重复删除不报错）。
    return ReplicaDeleteStatus::kDeleted;
}

ChunkRetireOutcome DistributedEngine::onRetireChunkGeneration(
    const std::string &strChunkId, uint64_t u64Generation, const std::string &strTaskDigest,
    std::string &strReason) {
    strReason.clear();
    if (m_meta == nullptr || m_store == nullptr) {
        // 状态机/存储未就绪：无可核对的 pending 也没有可处理的本地副本。
        strReason = kChunkRetireReasonNotApplied;
        Metrics::instance().increment("sp_chunk_gc_retire_retry_total");
        return ChunkRetireOutcome::kRetry;
    }
    // 接收端授权的三个判据都来自本节点已 apply 的复制状态。
    //
    // - 读到同一 digest 的 pending。
    // - 本节点属于目标副本集合。
    // - max_gc 不低于请求代际。
    // - 请求者自称 Leader 不构成任何授权。
    const auto optPending = m_meta->getChunkGcPending(strChunkId, u64Generation);
    const ChunkRetireGrant grant =
        chunkRetireGrant(m_config.m_strNodeId, strChunkId, u64Generation, strTaskDigest,
                         optPending, m_meta->chunkMaxGcGeneration(strChunkId));
    if (!grant.m_bGranted) {
        strReason = grant.m_strReason;
        Metrics::instance().increment("sp_chunk_gc_retire_retry_total");
        logWarn("engine.chunk_gc_retire_retry",
                {{"node_id", m_config.m_strNodeId},
                 {"chunk_id", strChunkId},
                 {"generation", u64Generation},
                 {"reason", strReason}});
        return ChunkRetireOutcome::kRetry;
    }
    // 块锁内复核同一组判据，并补上 committed 记录代际。
    //
    // - 加锁顺序只允许块锁到短 MetaState 读取；禁止在 MetaState 锁内等块锁、RPC 或哈希。
    // - 任务可能在授权通过与取得块锁之间被其他线程完成，此时重读得到"不存在任务"，
    //   按 not_applied 重试，不以 RPC 404 代替确认。
    const auto fnGate = [this, &strChunkId, u64Generation, &strTaskDigest]() {
        ChunkRetireGrant result = chunkRetireGrant(
            m_config.m_strNodeId, strChunkId, u64Generation, strTaskDigest,
            m_meta->getChunkGcPending(strChunkId, u64Generation),
            m_meta->chunkMaxGcGeneration(strChunkId));
        if (result.m_bGranted) {
            if (const auto optChunk = m_meta->getChunk(strChunkId); optChunk.has_value()) {
                result.m_optRecordGeneration = optChunk->m_u64Generation;
            }
        }
        return result;
    };
    std::string strError;
    const ChunkRetireOutcome eOutcome = m_store->retireChunkGeneration(
        strChunkId, u64Generation, fnGate, strReason, strError);
    switch (eOutcome) {
        case ChunkRetireOutcome::kDeleted:
            Metrics::instance().increment("sp_chunk_gc_retire_deleted_total");
            break;
        case ChunkRetireOutcome::kAlreadyAbsent:
            Metrics::instance().increment("sp_chunk_gc_retire_already_absent_total");
            break;
        case ChunkRetireOutcome::kNewerPreserved:
            // 保留新代际不是物理删除：单独计数，绝不并入"已删除"。
            Metrics::instance().increment("sp_chunk_gc_retire_newer_preserved_total");
            break;
        case ChunkRetireOutcome::kRetry:
        case ChunkRetireOutcome::kUnknown:
        default:
            if (strReason.empty()) {
                strReason = kChunkRetireReasonStateConflict;
            }
            Metrics::instance().increment("sp_chunk_gc_retire_retry_total");
            if (!strError.empty()) {
                Metrics::instance().increment("sp_chunk_gc_retire_io_error_total");
                logWarn("engine.chunk_gc_retire_io_error",
                        {{"node_id", m_config.m_strNodeId},
                         {"chunk_id", strChunkId},
                         {"generation", u64Generation},
                         {"error", strError}});
            }
            break;
    }
    return eOutcome;
}

bool DistributedEngine::onReadIndex(uint64_t &u64CommitIndex, std::string &strLeaderId) {
    if (m_raft == nullptr) {
        return false;
    }
    // 线性一致读：必须由 Leader 在当前任期确认多数派（§5）。非 Leader 返回
    // false 并带上已知 Leader，便于调用方重定向。
    if (!m_raft->isLeader()) {
        strLeaderId = m_raft->leaderId();
        return false;
    }
    if (!m_raft->readIndex(&u64CommitIndex)) {
        strLeaderId = m_raft->leaderId();
        return false;
    }
    // 返回该读取已经确认并施加的边界，不夹带期间无关写入的较新提交索引。
    strLeaderId = m_raft->leaderId();
    return true;
}

bool DistributedEngine::onPropose(const std::string &strCommand, uint64_t &u64Index,
                                    std::string &strResult, std::string &strLeaderId) {
    if (m_raft == nullptr) {
        return false;
    }
    strResult.clear();
    if (!m_raft->isLeader()) {
        strLeaderId = m_raft->leaderId();
        return false;
    }
    // 提交侧门控（§5.8.4）：对端转发到本 Leader 的 propose 入口与本地 commit() 同样把关。
    //
    // - Follower 的 peer 版本表可能为空，只有 Leader 会刷新，因此不能依赖对端已判定。
    // - 命令版本高于任一 peer 上报版本时拒绝，返回业务错误，不落日志。
    uint64_t u64CommandVersion = cmd::kCommandVersionBaseline;
    try {
        u64CommandVersion = commandVersionOf(parseJsonStrict(strCommand, "command"));
    } catch (const std::exception &) {
        // 非 JSON：交由 apply 侧 fail-stop 裁决（不在此额外放行/拒绝）。
    }
    // 共享提交预检（P2）：先看休眠选择器的在途成员配置，再走既有版本门控。文案沿用本入口原文。
    const SubmissionPreflight preflight =
        submissionPreflight(u64CommandVersion,
                            "命令版本高于集群内节点已上报的命令版本，拒绝提交");
    if (preflight.m_eOutcome == SubmissionPreflightOutcome::kVersionGateRejected) {
        // 保留原第一道门的日志事件与字段，不随预检重构改变。
        logWarn("engine.command_version_rejected",
                {{"node_id", m_config.m_strNodeId},
                 {"command_version", u64CommandVersion},
                 {"supported_command_version", cmd::kCurrentCommandVersion}});
        strResult = preflight.m_strRejection;
        strLeaderId = m_raft->leaderId();
        // 拒绝语义：返回 false 让对端不重试，业务错误放在 strResult 里。
        return false;
    }
    if (preflight.m_eOutcome == SubmissionPreflightOutcome::kPredecessorConfInFlight) {
        logWarn("engine.command_predecessor_conf_in_flight",
                {{"node_id", m_config.m_strNodeId}, {"command_version", u64CommandVersion}});
        strResult = preflight.m_strRejection;
        strLeaderId = m_raft->leaderId();
        return false;
    }
    std::unique_lock<std::mutex> lkTopology(m_mtxTopologyControl, std::defer_lock);
    Json jsForward = Json::object();
    try { jsForward = parseJsonStrict(strCommand, "command"); } catch (const std::exception &) {}
    if (!jsForward.is_object()) jsForward = Json::object();
    const bool bAtomicPart = u64CommandVersion == cmd::kUploadPartAtomicCommandVersion &&
                            jsForward.value("op", "") == cmd::kPutUploadPartV2;
    if (u64CommandVersion >= 5) {
        // 与本地提交一致：只有首次激活原子分片时才持锁等待 apply。
        //
        // - 之后复用持久化水位与成员准入，避免转发请求把普通分片全局串行化。
        if (!bAtomicPart || m_meta->maxCommandVersion() < cmd::kUploadPartAtomicCommandVersion) {
            lkTopology.lock();
        }
        if (bAtomicPart && lkTopology.owns_lock() &&
            m_meta->maxCommandVersion() >= cmd::kUploadPartAtomicCommandVersion) {
            lkTopology.unlock();
        }
        // 首次激活在锁内重查；已激活分片仍重查明确低版本，不放宽能力门控。
        // 持锁后同样走共享预检：版本 + 在途成员配置，均在 append 之前拒绝。
        // 原第二道门只返回结果、不记日志，也不带 leader ID；这里保持一致。
        const SubmissionPreflight recheck =
            submissionPreflight(u64CommandVersion, "全体成员尚未支持拓扑协议");
        if (recheck.m_eOutcome == SubmissionPreflightOutcome::kPredecessorConfInFlight) {
            logWarn("engine.command_predecessor_conf_in_flight",
                    {{"node_id", m_config.m_strNodeId}, {"command_version", u64CommandVersion}});
            strResult = recheck.m_strRejection;
            strLeaderId = m_raft->leaderId();
            return false;
        }
        if (recheck.m_eOutcome == SubmissionPreflightOutcome::kVersionGateRejected) {
            // 与旧实现一致：只填 result 并返回 false，不赋 leader ID。
            strResult = recheck.m_strRejection;
            return false;
        }
        if (jsForward.value("op", "") == "placement_begin" && !placementBeginAllowed(jsForward)) {
            strResult = dumpJson({{"ok", false}, {"code", "placement_conflict"}, {"message", "成员配置在途或已改变"}, {"response", Json::object()}});
            return false;
        }
    }
    if (m_fnTestBeforeVersionedPropose) m_fnTestBeforeVersionedPropose();
    // 与本地 commit 相同的 legacy begin_assemble opt-in：仅该条件 CAS 在 append 已
    // durable 后、身份变化时按原 index/term/payload 核账一次。授权、版本与拓扑门控
    // 均已在此之前完成。
    const bool bReconcileBeginAssemble =
        stringOrEmpty(jsForward, "op") == cmd::kBeginAssemble;
    const auto optPropose = m_raft->propose(strCommand, nullptr, bReconcileBeginAssemble);
    if (!optPropose.has_value()) {
        // 非 Leader 或未达多数派：带上已知 Leader 供对端重定向/重试。
        strLeaderId = m_raft->leaderId();
        return false;
    }
    u64Index = optPropose->first;
    strResult = optPropose->second;
    // 本机就是 Leader 且已真正完成 propose：信封上的归属标记只在这里计一次。
    // 复用上面已解析的 jsForward，不再重复解析命令正文。
    countLeaderOwnedQualityMetric(jsForward, strResult);
    return true;
}

std::vector<NodeRecord> DistributedEngine::onMembership(std::string &strLeaderId) {
    strLeaderId = m_raft != nullptr ? m_raft->leaderId() : std::string();
    // 成员列表以持久化 conf 为权威；旧库未播种时退回 CLUSTER_NODES。
    RaftConfState conf;
    if (m_raft != nullptr) {
        conf = m_raft->confState();
    }
    const std::vector<std::string> vVoters =
        conf.m_bSeeded ? conf.m_vVoters : m_config.m_vClusterNodes;

    std::vector<NodeRecord> vOut;
    const auto appendNode = [&](const std::string &strNodeId, const char *szState, bool bVoter) {
        NodeRecord record;
        record.m_strNodeId = strNodeId;
        record.m_strState = szState;
        record.m_bVoter = bVoter;
        for (const auto &[strId, strEndpoint] : m_config.m_vNodeEndpoints) {
            if (strId == strNodeId) {
                record.m_strEndpoint = strEndpoint;
                break;
            }
        }
        vOut.push_back(std::move(record));
    };
    for (const std::string &strNodeId : vVoters) {
        appendNode(strNodeId, "ACTIVE", true);
    }
    for (const std::string &strNodeId : conf.m_vLearners) {
        appendNode(strNodeId, "LEARNING", false);
    }

    // 漂移：CLUSTER_NODES 只用于首次播种与诊断；不一致时投票集仍以 conf 为准。
    std::vector<std::string> vConfigured = m_config.m_vClusterNodes;
    std::vector<std::string> vPersisted = vVoters;
    std::sort(vConfigured.begin(), vConfigured.end());
    std::sort(vPersisted.begin(), vPersisted.end());
    const bool bDrift = vConfigured != vPersisted;
    Metrics::instance().setGauge("sp_membership_conf_index",
                                 static_cast<int64_t>(conf.m_u64ConfIndex));
    Metrics::instance().setGauge("sp_membership_committed_conf_index",
                                 static_cast<int64_t>(conf.m_u64CommittedIndex));
    Metrics::instance().setGauge("sp_membership_drift", bDrift ? 1 : 0);
    if (bDrift && !m_bMembershipDriftLogged.exchange(true)) {
        logWarn("engine.membership_drift",
                {{"node_id", m_config.m_strNodeId},
                 {"configured", static_cast<int64_t>(vConfigured.size())},
                 {"persisted", static_cast<int64_t>(vPersisted.size())}});
    }
    return vOut;
}

MembershipConfView DistributedEngine::onMembershipConf() const {
    // 对外口径是已提交配置。
    //
    // - raft/conf_state 只在配置条目提交时落盘，当前生效与已提交由同一份持久化状态给出。
    // - 两个索引仍分别上报：上层契约将来把在途配置（m_confActive）纳入上报时不必改协议。
    MembershipConfView view;
    if (m_raft == nullptr) {
        return view;  // Raft 未启动：返回 0 与空列表
    }
    const RaftConfState committed = m_raft->committedConf();
    if (!committed.m_bSeeded) {
        // 旧库尚未播种：绝不用 CLUSTER_NODES 配置表冒充已提交配置。
        return view;
    }
    view.m_bAvailable = true;
    view.m_u64ConfIndex = m_raft->confState().m_u64ConfIndex;
    view.m_u64CommittedConfIndex = committed.m_u64CommittedIndex;
    view.m_vVoters = committed.m_vVoters;
    view.m_vLearners = committed.m_vLearners;
    return view;
}

std::vector<std::string> DistributedEngine::onQueryPlacement(uint32_t u32PgId) {
    if (m_placement == nullptr) {
        return {};
    }
    return m_placement->groupForPg(u32PgId).m_vReplicaNodes;
}

std::optional<uint64_t> DistributedEngine::changeMembership(
    const std::vector<std::string> &vVoters, const std::vector<std::string> &vLearners,
    std::string &strError, const RaftNode::MembershipReplacementGuard *pReplacement) {
    if (m_raft == nullptr) {
        strError = "raft_unavailable";
        return std::nullopt;
    }
    std::lock_guard<std::mutex> lkTopology(m_mtxTopologyControl);
    // 错误优先级：先核对保留的投票成员能力，再裁决 Leadership 与多数派。
    if (cmd::kCurrentCommandVersion < 4) {
        strError = "cluster_version_too_old";
        return std::nullopt;
    }
    // 未上报按旧版本拒绝，但移出的离线节点不在目标集内，不让它永久阻止替换。
    std::map<std::string, uint64_t> mapVersions;
    {
        std::lock_guard<std::mutex> lkVersions(m_mtxPeerVersions);
        mapVersions = m_mapPeerCommandVersions;
    }
    for (const std::string &strVoter : m_raft->voters()) {
        if (strVoter == m_config.m_strNodeId) {
            continue;
        }
        if (std::find(vVoters.begin(), vVoters.end(), strVoter) == vVoters.end()) {
            continue;  // 本次变更要移除它：不再要求它上报
        }
        const auto iter = mapVersions.find(strVoter);
        if (iter == mapVersions.end() || iter->second < 4) {
            strError = "cluster_version_too_old";
            return std::nullopt;
        }
    }
    // 新 Leader 必须先施加此前的已提交迁移命令，才能以本地状态裁决成员变更。
    if (!m_raft->readIndex()) {
        strError = m_raft->isLeader() ? "raft_unavailable" : "not_leader";
        return std::nullopt;
    }
    const Json jsPlacement = placementState();
    const std::string strPlacementState = jsPlacement.value("state", "IDLE");
    if (strPlacementState != "IDLE" && strPlacementState != "COMPLETE") {
        strError = "placement_migration_active";
        return std::nullopt;
    }
    if (jsPlacement.value("epoch", 0ULL) != 0) {
        for (const auto &strNode : jsPlacement.at("nodes").get<std::vector<std::string>>()) {
            if (std::find(vVoters.begin(), vVoters.end(), strNode) == vVoters.end()) {
                strError = "placement_node_still_required";
                return std::nullopt;
            }
        }
    }
    // 既有最高已应用版本水位也随快照持久化，后续准入不能再引入旧协议节点。
    const uint64_t u64RequiredVersion = m_meta->maxCommandVersion();
    if (u64RequiredVersion >= 5) {
        auto vTargets = vVoters;
        vTargets.insert(vTargets.end(), vLearners.begin(), vLearners.end());
        for (const auto &strNode : vTargets) {
            const auto optVersion = strNode == m_config.m_strNodeId
                ? std::optional<uint64_t>{onCommandVersion()}
                : (m_upRpcTransport != nullptr ? m_upRpcTransport->membershipCommandVersion(strNode)
                                               : std::nullopt);
            if (!optVersion.has_value() || *optVersion < u64RequiredVersion) {
                strError = "cluster_version_too_old";
                return std::nullopt;
            }
        }
    }
    // 替换式升票（cluster_promote_replacement）的目标能力下限：只额外核对被守卫的 target。
    //
    // - cv>=5 时上面已对全部目标做整表能力核对（含 target），此分支不再重复。
    // - cv<5 时普通路径不做整表核对，但替换式升票的 target 必须能承载替换后的配置：
    //   要求其上报能力 >= max(4, 当前已应用命令版本水位)，未知或不足即按版本过旧拒绝。
    // - 只检查 target，不改变普通成员变更的行为，也不做任何陈旧/非法/门槛抬升的规划期判定：
    //   这些由 Raft 守卫在同一把锁内以原子方式权威裁决（守卫经 pReplacement 透传）。
    if (pReplacement != nullptr && u64RequiredVersion < 5) {
        const RaftNode::MembershipReplacementGuard &guard = *pReplacement;
        const uint64_t u64TargetRequired =
            std::max<uint64_t>(4, m_meta->maxCommandVersion());
        const auto optTargetVersion =
            guard.m_strTarget == m_config.m_strNodeId
                ? std::optional<uint64_t>{onCommandVersion()}
                : (m_upRpcTransport != nullptr
                       ? m_upRpcTransport->membershipCommandVersion(guard.m_strTarget)
                       : std::nullopt);
        if (!optTargetVersion.has_value() || *optTargetVersion < u64TargetRequired) {
            strError = "cluster_version_too_old";
            return std::nullopt;
        }
    }
    // 只由 Leader 发起；Follower 直接返回 not_leader，由调用方重试/重定向。
    // 替换式升票把守卫原样透传给 Raft；权威的原子校验（陈旧/非法/投票门槛抬升）在
    // proposeMembership 的同一把锁内完成，本函数不做不经追加的预判。
    return m_raft->proposeMembership(vVoters, vLearners, strError, pReplacement);
}

// ---- 修复面：摘要核对与修复任务 ----

bool DistributedEngine::onExchangeDigest(uint32_t u32PgId,
                                        const std::vector<ChunkDigestInfo> &vDigests,
                                        std::vector<ChunkDigestInfo> &vMissing) {
    (void)u32PgId;
    if (m_store == nullptr) {
        return false;
    }
    // 只读：不隔离、不删除。返回本节点缺失或内容不符的块，后续动作由调用方决定。
    for (const ChunkDigestInfo &digest : vDigests) {
        bool bMissing = !isHexSha256(digest.m_strChunkId) ||
                        !m_store->hasChunk(digest.m_strChunkId);
        if (!bMissing && digest.m_u64Length != 0 &&
            m_store->chunkLength(digest.m_strChunkId) != digest.m_u64Length) {
            bMissing = true;
        }
        // 内容寻址：声明的 sha256 必须等于 chunk_id；不等即摘要不符。
        if (!bMissing && !digest.m_strSha256.empty()) {
            bMissing = digest.m_strSha256 != digest.m_strChunkId ||
                       !m_store->verifyChunk(digest.m_strChunkId);
        }
        if (bMissing) {
            vMissing.push_back(digest);
        }
    }
    return true;
}

std::optional<RepairClaimResult> DistributedEngine::onClaimRepairTask(
    uint32_t u32PgId, const std::string &strChunkId, uint64_t u64Generation,
    const std::string &strSourceNode, const std::string &strRequesterNodeId) {
    if (m_raft == nullptr || !m_raft->isLeader()) {
        return std::nullopt;
    }
    if (!commandVersionAcceptedByPeers(cmd::kRepairTaskCommandVersion)) return std::nullopt;
    // 保留旧协议任务 ID；可续传协议使用包含目标节点的新 ID。
    const std::string strTaskId =
        "repair/" + strChunkId + "/" + std::to_string(u64Generation);
    const Json jsCommand = cmd::withCommandVersion(
        {{"op", cmd::kClaimRepairTask},
         {"task_id", strTaskId},
         {"pg_id", u32PgId},
         {"chunk_id", strChunkId},
         {"generation", u64Generation},
         {"source_node", strSourceNode},
         {"node_id", strRequesterNodeId},
         {"now_ms", epochMsNow()},
         {"lease_ms", 60000}});
    const auto optProposal = m_raft->propose(dumpJson(jsCommand));
    if (!optProposal.has_value()) {
        return std::nullopt;
    }
    RepairClaimResult result;
    result.m_strTaskId = strTaskId;
    result.m_u64Generation = u64Generation;
    result.m_strSourceNode = strSourceNode;
    try {
        const Json jsEnvelope = parseJsonStrict(optProposal->second, "修复任务领取结果");
        if (!jsEnvelope.value("ok", false)) {
            result.m_strDetail = jsEnvelope.value("code", "repair_task_error");
            return result;
        }
        const Json jsResponse = jsEnvelope.value("response", Json::object());
        result.m_bAccepted = jsResponse.value("accepted", false);
        result.m_strTaskId = jsResponse.value("task_id", strTaskId);
        result.m_strDetail = jsResponse.value("detail", "");
        result.m_i64LeaseExpiresMs = jsResponse.value("lease_expires_ms", int64_t{0});
    } catch (const std::exception &) {
        return std::nullopt;
    }
    return result;
}

std::optional<RepairProgressResult> DistributedEngine::onReportRepairProgress(
    const std::string &strTaskId, bool bSuccess, const std::string &strDetail,
    const std::string &strRequesterNodeId) {
    if (m_raft == nullptr || !m_raft->isLeader()) {
        // 少数派分区不猜测任务状态：调用方按可重试处理。
        return std::nullopt;
    }
    if (!commandVersionAcceptedByPeers(cmd::kRepairTaskCommandVersion)) return std::nullopt;
    const Json jsCommand = cmd::withCommandVersion(
        {{"op", cmd::kReportRepairTask},
         {"task_id", strTaskId},
         {"node_id", strRequesterNodeId},
         {"success", bSuccess},
         {"detail", strDetail},
         {"now_ms", epochMsNow()}});
    const auto optProposal = m_raft->propose(dumpJson(jsCommand));
    if (!optProposal.has_value()) {
        return std::nullopt;
    }
    RepairProgressResult result;
    try {
        const Json jsEnvelope = parseJsonStrict(optProposal->second, "修复任务回报结果");
        if (!jsEnvelope.value("ok", false)) {
            return result;
        }
        const Json jsResponse = jsEnvelope.value("response", Json::object());
        result.m_bRecorded = jsResponse.value("recorded", false);
        if (result.m_bRecorded && !bSuccess) {
            const std::string strState = jsResponse.value("state", "");
            result.m_i64NextRetryMs = strState == "PENDING" ? 5000 : 0;
        }
    } catch (const std::exception &) {
        return std::nullopt;
    }
    return result;
}

// 上报本节点二进制支持的最高命令版本（§5.8.4）。
//
// - halt 不影响本字段：它描述这份二进制认识哪些命令，与状态机是否可推进无关。
// - 两个测试缝都只允许下调，用于构造"集群中存在只会 cv=2 的旧成员"的拓扑。
//   - 内存测试缝：任何构建可用，C++ 单测写 m_u64TestCommandVersionReport，生产路径不写。
//   - 环境变量 SP_REPORT_COMMAND_VERSION：仅 SP_ENABLE_FAILPOINTS 构建存在，生产二进制
//     没有"用环境变量改变集群门控结果"的开关（AGENTS.md 要求注入点在生产构建关闭）。
// - 上报更高的版本会让集群在成员并不支持新命令时放行提交，因此等于或高于本二进制的值、
//   0 与非法取值一律忽略，保持真实上报。
// - 环境变量命中时只记一次 WARN：该字段随 Membership 周期性上报，重复记录会刷日志。
// - apply 侧的 fail-stop（§5.8.4 第二防线）与这两个测试缝无关，不受影响。
uint64_t DistributedEngine::onCommandVersion() const {
    if (m_u64TestCommandVersionReport > 0 &&
        m_u64TestCommandVersionReport < cmd::kCurrentCommandVersion) {
        return m_u64TestCommandVersionReport;
    }
#ifdef SP_ENABLE_FAILPOINTS
    if (const char *szOverride = std::getenv("SP_REPORT_COMMAND_VERSION")) {
        try {
            const uint64_t u64Override = std::stoull(szOverride);
            if (u64Override > 0 && u64Override < cmd::kCurrentCommandVersion) {
                static std::atomic<bool> s_bOverrideLogged{false};
                if (!s_bOverrideLogged.exchange(true)) {
                    logWarn("engine.command_version_report_override",
                            {{"node_id", m_config.m_strNodeId},
                             {"reported", u64Override},
                             {"supported", cmd::kCurrentCommandVersion}});
                }
                return u64Override;
            }
        } catch (const std::exception &) {
            // 非法取值：保持真实能力上报（不做任何降级）。
        }
    }
#endif  // SP_ENABLE_FAILPOINTS
    return cmd::kCurrentCommandVersion;
}

// 成员身份判定（节点 RPC 的身份门）。
//
// - Raft 未装配时返回 nullopt，由 RPC 层回退到静态配置表。
// - 装配后以 Raft 视图为准：被移除节点在任期比较之前就被拒绝，不会靠自增 term 的
//   RequestVote 或 AppendEntries 把在位 Leader 反复逼退。
std::optional<bool> DistributedEngine::onIsMember(const std::string &strNodeId) const {
    if (m_raft == nullptr) {
        return std::nullopt;
    }
    return m_raft->isMember(strNodeId);
}

std::optional<bool> DistributedEngine::onIsVoter(const std::string &strNodeId) const {
    if (m_raft == nullptr) {
        return std::nullopt;
    }
    return m_raft->isVoter(strNodeId);
}

bool DistributedEngine::isClusterVoter() const {
    // 无 Raft（单节点/未装配）时视为投票成员：行为与引入成员变更前一致。
    return m_raft == nullptr || m_raft->isVoter();
}
}  // namespace engine
}  // namespace sp
