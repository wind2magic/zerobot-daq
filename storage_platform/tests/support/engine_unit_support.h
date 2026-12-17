// 分布式存储引擎单元测试的共享基础设施（P0-6 结构重构，纯机械搬移）。
// 来源：tests/engine_unit.cpp 的共享 include、引擎测试钩子与跨域 fixture；函数体逐字未改，
// 仅按新的多文件布局搬运。引擎单测已按域拆分到 tests/engine_<域>_unit.cpp，每个域是
// 独立的 ctest 目标（各进程独立、SP_ENGINE_UNIT_ROOT 各用各的根目录）。
#ifndef SP_TESTS_SUPPORT_ENGINE_UNIT_SUPPORT_H
#define SP_TESTS_SUPPORT_ENGINE_UNIT_SUPPORT_H

// 分布式存储引擎基础层单元测试：键编码、放置、ChunkStore 落盘、RocksDB 状态机。
// 这些是引擎其余部分的基石，必须独立于网络与集群可验证。

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <mutex>
#include <netinet/in.h>
#include <set>
#include <string>
#include <sys/resource.h>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <vector>
#include <rocksdb/db.h>
#include <rocksdb/options.h>
#include "common/blobstore.h"
#include "common/crypto.h"
#include "common/error.h"
#include "common/jsonutil.h"
#include "common/log.h"
#include "common/metrics.h"
#include "common/ratelimit.h"
#include "common/textutil.h"
#include "common/timeutil.h"
#include "api/gateway.h"
#include "common/annotation.h"
#include "common/fsutil.h"
#include "engine/adminqueue.h"
#include "engine/annotationrec.h"
#include "engine/bootstrap.h"
#include "engine/chunkstore.h"
#include "engine/command.h"
#include "engine/distributed_engine.h"
#include "engine/inspect.h"
#include "engine/keycodec.h"
#include "engine/metastate.h"
#include "engine/placement.h"
#include "engine/raftnode.h"
#include "engine/rebuildsnapshot.h"
#include "engine/repairsnapshot.h"
#include "engine/raftlog.h"
#include "engine/rpc.h"
#include "engine/snapshotchunk.h"
#include "engine/snapshotfile.h"
#include "engine/types.h"
#include "engine/webrecord.h"

// 测试钩子（distributed_engine.h 内声明为 friend）：绕过 Raft 把同一条命令直接投喂给
// 状态机。多文件布局下统一 inline 定义，每个测试可执行文件只保留一份实体。
namespace sp {
namespace engine {

// 文件级自增索引：applyCommandForTest 的两参版本用它给每条直接投喂的命令分配一个
// 单调递增的 Raft 日志索引（从 1 起）。代际分配/put_chunk 现在按索引去重，若沿用固定
// 索引会让"本该不同的命令"被误判为重放；自增索引保证普通调用点仍严格前进。
inline sp::engine::EngineComponents manualMetricsComponentsForTest() {
    sp::engine::EngineComponents components;
    components.m_bBackgroundMetrics = false;
    return components;
}

inline void refreshStorageMetricsForTest(DistributedEngine &engine) {
    auto result = engine.sampleStorageMetrics();
    result.m_jsBody["sampled_at_ms"] = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    std::lock_guard<std::mutex> lkMetrics(engine.m_mtxStorageMetrics);
    engine.m_resStorageMetrics = std::move(result);
    engine.m_i64StorageMetricsSampleSteadyMs = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

inline uint64_t g_u64ApplyTestIndex = 0;

// 测试钩子（distributed_engine.h 内声明为 friend）：绕过 Raft 把同一条命令直接
// 投喂给状态机，用于确定性重放比对。索引自增（见 g_u64ApplyTestIndex）。
inline std::string applyCommandForTest(DistributedEngine &engine, const std::string &strCommand) {
           return engine.applyCommand(++g_u64ApplyTestIndex, strCommand);
}

// 显式索引版本：同一条命令以**指定**索引重复投喂，用于验证重放幂等（同索引不重复
// 分配代际）。
inline std::string applyCommandForTest(DistributedEngine &engine, const std::string &strCommand,
                                       uint64_t u64Index) {
    return engine.applyCommand(u64Index, strCommand);
}

// 测试钩子：直接调用质检报告核验（只读元数据与 Blob），不必构造转换任务链路。
//
// @param strReportedConverter 本次完成回报携带的转换器版本；空串表示回报未携带。
//        第三腿核对照常执行：schema=2 缺少该值即拒收。
inline sp::Json verifyWorkflowQcForTest(DistributedEngine &engine, const sp::Json &jsTask,
                                        const std::string &strResultPackage,
                                        uint64_t u64ResultVersion,
                                        const std::string &strReportedConverter = std::string()) {
    return engine.verifyWorkflowQc(jsTask, strResultPackage, u64ResultVersion,
                                   strReportedConverter);
}

inline std::string annotationWorkspaceForTest(DistributedEngine &engine, const std::string &strProjectId,
                                              const std::string &strPackageId) {
    const auto optWorkspace = engine.loadAnnotationWorkspace(strProjectId, strPackageId);
    return optWorkspace.has_value() ? encodeAnnotationWorkspace(*optWorkspace) : std::string();
}

// 测试钩子：读块记录（只读）。代际分配的回归用例需要看到状态机里真正生效的代际。
inline std::optional<ChunkRecord> chunkRecordForTest(DistributedEngine &engine,
                                                     const std::string &strChunkId) {
    return engine.m_meta->getChunk(strChunkId);
}

// 测试钩子：读块回收墓碑（只读）。
inline std::optional<std::string> chunkGcForTest(DistributedEngine &engine,
                                                 const std::string &strChunkId) {
    return engine.m_meta->getChunkGc(strChunkId);
}

// 测试钩子：Raft 已应用索引（只读）。用于验证"apply 幂等则 lastApplied 前进、
// 卡死则不前进"。
inline uint64_t raftAppliedIndexForTest(DistributedEngine &engine) {
           return engine.m_raft != nullptr ? engine.m_raft->appliedIndex() : 0;
}

// 测试钩子：Raft 已提交索引（只读）。apply 失败时提交边界应前进而 applied 停在失败
// 条目之前；用于断言"committed 但未施加"的窗口确实存在。
inline uint64_t raftCommitIndexForTest(DistributedEngine &engine) {
           return engine.m_raft != nullptr ? engine.m_raft->commitIndex() : 0;
}

// 测试钩子：本地领导身份（只读）。用于验证维护门控的非 Leader 早退。
inline bool raftIsLeaderForTest(DistributedEngine &engine) {
           return engine.m_raft != nullptr && engine.m_raft->isLeader();
}

inline void stopEngineBackgroundForTest(DistributedEngine &engine) {
    engine.m_bRunning.store(false);
    if (engine.m_threadTicker.joinable()) engine.m_threadTicker.join();
    if (engine.m_threadStorageMetrics.joinable()) engine.m_threadStorageMetrics.join();
    if (engine.m_threadScrub.joinable()) engine.m_threadScrub.join();
    if (engine.m_threadAssemblyRecovery.joinable()) engine.m_threadAssemblyRecovery.join();
}

// 测试钩子：停掉导入 worker 并 join（唤醒其 2s 条件变量等待），让测试可以确定性
// 直驱一轮 lineageImportSweep，不与后台线程竞争扫描/物化。
inline void stopLineageImportWorkerForTest(DistributedEngine &engine) {
    engine.m_bRunning.store(false);
    engine.m_cvLineageImport.notify_all();
    if (engine.m_threadLineageImport.joinable()) engine.m_threadLineageImport.join();
}

inline bool lineageImportSweepForTest(DistributedEngine &engine) {
    return engine.lineageImportSweep();
}

// 测试钩子：替换 QC Worker presence 的时钟来源（生产为空）。用于精确验证 300s
// 窗口边界，不等待真实时间。
inline void setWorkerPresenceClockForTest(DistributedEngine &engine,
                                          std::function<int64_t()> fnNowMs) {
    std::lock_guard<std::mutex> lkPresence(engine.m_qualityWorkerPresence.m_mtx);
    engine.m_qualityWorkerPresence.m_fnNowMsForTest = std::move(fnNowMs);
}

// 测试钩子：直接喂入一次 claim 轮询观察，使用与生产相同的 observeQualityWorkerClaim。
inline void observeQualityWorkerClaimForTest(DistributedEngine &engine,
                                             const std::string &strProjectId,
                                             const std::string &strWorkerId,
                                             const sp::Json &jsCapabilities,
                                             uint64_t u64LeaderTerm) {
    engine.observeQualityWorkerClaim(strProjectId, strWorkerId, jsCapabilities, u64LeaderTerm);
}

// 测试钩子：直接读取 presence 建议字段，使用与生产相同的 qualityWorkerPresenceAdvisory。
inline sp::Json qualityWorkerPresenceAdvisoryForTest(
    DistributedEngine &engine, const std::string &strProjectId, bool bLocalLeader,
    uint64_t u64LeaderTerm, const sp::Json &jsRequiredCapabilities) {
    return engine.qualityWorkerPresenceAdvisory(strProjectId, bLocalLeader, u64LeaderTerm,
                                                jsRequiredCapabilities);
}

// 测试钩子：线性一致读屏障是否可用（只读）。apply 追平提交边界后才为真；
// 卡死时读也失败。
inline bool readIndexForTest(DistributedEngine &engine) {
           return engine.m_raft != nullptr && engine.m_raft->readIndex();
}

// 测试钩子：对象状态字符串（只读；记录不存在返回空串）。
inline std::string objectStateForTest(DistributedEngine &engine, const std::string &strObjectId) {
           const auto optRecord = engine.m_meta->getObject(strObjectId);
    if (!optRecord.has_value()) {
        return std::string();
    }
    return optRecord->m_eState == ObjectState::kDeleted ? "DELETED" : "COMMITTED";
}

// 测试钩子：包版本记录的 state 字段（只读；记录不存在或字段缺失返回空串）。
// 判别器：维护门控生效时 DELETED 墓碑不得被推进为 PURGED（那需要真的提交 Raft 命令）。
inline std::string packageVersionStateForTest(DistributedEngine &engine,
                                              const std::string &strPackageId, uint64_t u64Version) {
    const auto optRaw = engine.m_meta->getPackageVersion(strPackageId, u64Version);
    if (!optRaw.has_value()) {
        return std::string();
    }
    try {
        const sp::Json js = sp::parseJsonStrict(*optRaw, "VersionStore");
        const auto iter = js.find("state");
        return iter != js.end() && iter->is_string() ? iter->get<std::string>() : std::string();
    } catch (const std::exception &) {
        return std::string();
    }
}

// 测试钩子：读本地副本的侧车代际标记（只读）。用于验证过期预约写入被拒后标记
// 未被回退、以及恢复写入拿到的是新代际（store-design §11）。
inline std::optional<uint64_t> readChunkTagForTest(DistributedEngine &engine,
                                                   const std::string &strChunkId) {
    if (engine.m_store == nullptr) {
        return std::nullopt;
    }
    return engine.m_store->readChunkTag(strChunkId);
}

// 测试钩子：直接调私有的写入预约复核，确定性单线程覆盖"水位已推进则
// 重新分配"分支。
inline std::optional<uint64_t> revalidateChunkGenerationForTest(DistributedEngine &engine,
                                                                const std::string &strChunkId,
                                                                uint64_t u64Generation) {
    return engine.revalidateChunkGeneration(strChunkId, u64Generation);
}

// 测试钩子：驱动共用单块写入（含预约冲突重试）。返回 ChunkWriteOutcome 的整数值：
// 0=OK, 1=StorageError, 2=NotDurable, 3=GenerationStale。用于验证"并发 alloc 使预约
// 过期时，写入不再直接误报未达多数派，而是重试成功"。
inline int writeChunkWithReservationForTest(DistributedEngine &engine,
                                            const std::string &strChunkId,
                                            const std::string &strData,
                                            uint64_t u64Reservation) {
    DistributedEngine::ChunkWriteRequest request;
    request.m_strObjectId = "test-req-" + strChunkId.substr(0, 8);
    request.m_strChunkId = strChunkId;
    request.m_pData = strData.data();
    request.m_u64Length = strData.size();
    request.m_u32PgId = 0;
    request.m_vReplicas = {"node-1"};
    request.m_u64Reservation = u64Reservation;
    return static_cast<int>(engine.writeChunkWithReservationRetry(request).m_eOutcome);
}

// 测试钩子：以指定副本集驱动共用单块写入，验证非 PG 接入不落本地块。
inline int writeChunkWithReplicasForTest(DistributedEngine &engine, const std::string &strChunkId,
                                         const std::string &strData,
                                         const std::vector<std::string> &vReplicas) {
    DistributedEngine::ChunkWriteRequest request;
    request.m_strObjectId = "test-req-" + strChunkId.substr(0, 8);
    request.m_strChunkId = strChunkId;
    request.m_pData = strData.data();
    request.m_u64Length = strData.size();
    request.m_u32PgId = 0;
    request.m_vReplicas = vReplicas;
    return static_cast<int>(engine.writeChunkWithReservationRetry(request).m_eOutcome);
}

// 测试钩子：设置"复核后、提交前"的测试缝（生产不设置即为空）。
inline void setChunkWriteBeforeCommitHookForTest(DistributedEngine &engine,
                                                 std::function<void()> fnHook) {
    engine.m_fnTestChunkWriteBeforeCommit = std::move(fnHook);
}

// 测试钩子：直接读某块"已被实际回收的最大代际"（max_gc）。
inline uint64_t chunkMaxGcForTest(DistributedEngine &engine, const std::string &strChunkId) {
           return engine.m_meta->chunkMaxGcGeneration(strChunkId);
}

// 测试钩子：直接驱动旧的墓碑驱动 GC 循环（不经维护线程）。
inline int retryPendingChunkGcForTest(DistributedEngine &engine, int nLimit) {
           return engine.processPendingChunkGc(nLimit);
}

// 测试钩子：直接驱动 pending 驱动的完成循环（D4 第二波）。
inline int retirePendingChunkGcForTest(DistributedEngine &engine, int nLimit) {
           return engine.processPendingChunkGcV2(nLimit);
}

// 测试钩子：直接驱动回填驱动（D4 第三波，不经维护线程），返回报告供断言
// "每页 ≤128 / 多页 / 换 Leader 续做 / 全量扫描后未迁移为 0"。
inline ChunkGcBackfillReport backfillChunkGcPendingForTest(DistributedEngine &engine,
                                                            int nMaxPages) {
    return engine.backfillChunkGcPending(nMaxPages);
}

inline std::string chunkGcBackfillCursorForTest(DistributedEngine &engine) {
           std::lock_guard<std::mutex> lkCursor(engine.m_mtxChunkGcBackfill);
    return engine.m_strChunkGcBackfillCursor;
}

inline void resetChunkGcBackfillCursorForTest(DistributedEngine &engine) {
           engine.resetChunkGcBackfillCursor();
}

inline MetaState::ChunkGcMigrationCounts chunkGcMigrationCountsForTest(DistributedEngine &engine) {
           return engine.m_meta->countChunkGcMigration();
}

inline void setChunkGcBackfillAfterPageReadHookForTest(DistributedEngine &engine,
                                                       std::function<void()> fnHook) {
    engine.m_fnChunkGcBackfillAfterPageReadForTest = std::move(fnHook);
}

inline void setChunkGcBeforeCompleteCommitHookForTest(DistributedEngine &engine,
                                                      std::function<bool()> fnHook) {
    engine.m_fnChunkGcBeforeCompleteCommitForTest = std::move(fnHook);
}

// 测试钩子：直接驱动一页 scrub（不经后台线程），确定性验证坏块隔离、
// 热缓存强制重验与游标推进。
inline size_t scrubLocalChunksForTest(DistributedEngine &engine, size_t nMax) {
           return engine.scrubLocalChunks(nMax);
}

inline void resetScrubCursorForTest(DistributedEngine &engine) {
           std::lock_guard<std::mutex> lkCursor(engine.m_mtxScrubCursor);
    engine.m_strScrubAfterChunkId.clear();
}

inline std::string scrubCursorForTest(DistributedEngine &engine) {
           std::lock_guard<std::mutex> lkCursor(engine.m_mtxScrubCursor);
    return engine.m_strScrubAfterChunkId;
}

inline ChunkStore *chunkStoreForTest(DistributedEngine &engine) { return engine.m_store.get(); }

inline void setReplicaWriteCallbackForTest(
           DistributedEngine &engine,
           std::function<ReplicaWriteStatus(const std::string &, const std::string &, uint64_t,
                                            const char *, uint64_t)> fn) {
    engine.m_config.m_pWriteChunk = std::move(fn);
}

// 测试钩子：直接调用私有的复制函数，返回结构含 durable 数与容量拒绝标志。
inline DistributedEngine::ReplicaCopyResult replicateChunkForTest(
           DistributedEngine &engine, const std::string &strChunkId, uint64_t u64Generation,
           const std::string &strData, const std::vector<std::string> &vReplicas) {
    return engine.replicateChunk(strChunkId, u64Generation, strData.data(), strData.size(),
                                 vReplicas);
}

// 测试钩子：注入 ChunkStore 目录同步失败，验证 trash/隔离目录 fsync
// 失败不得报告 durable 删除。
inline void setChunkStoreDirSyncFailureForTest(DistributedEngine &engine, bool bFail) {
           if (engine.m_store == nullptr) {
        return;
    }
    if (bFail) {
        engine.m_store->setDirSyncHookForTest(
            [](const fs::path &) { throw std::runtime_error("injected dir sync failure"); });
    } else {
        engine.m_store->setDirSyncHookForTest(nullptr);
    }
}

// 测试钩子：直接驱动 readObjectCached（Range/GET 的放大点），
// 用验证读字节计数断言"热缓存区间读不整块哈希"。
inline bool readObjectLocalForTest(DistributedEngine &engine, const ObjectRecord &record,
                                   uint64_t u64Offset, uint64_t u64Length, std::string &strOut) {
    return engine.readObjectLocal(record, u64Offset, u64Length, strOut);
}

// 测试钩子：暴露读块三态分类，用于断言损坏/不可达的区分。
inline int readChunkAnywhereClassifiedForTest(DistributedEngine &engine, const std::string &strChunkId,
                                              uint64_t u64Length, std::string &strOut) {
    return static_cast<int>(
        engine.readChunkAnywhereClassified(strChunkId, 0, u64Length, strOut));
}

// 测试钩子：暴露纯解析函数，断言"坏 put_chunk 结果不当成功"。
inline int parsePutChunkResultForTest(const std::string &strResult) {
           return static_cast<int>(DistributedEngine::parsePutChunkResult(strResult));
}

// 测试钩子：暴露释放结果分类（0=kReleased/1=kLeaseConflictNoop/2=kFailure），
// 断言"坏结果、缺字段、未知失败码不得当成功"。
inline int parseReleaseAnnotationResultForTest(const std::string &strResult) {
           return static_cast<int>(DistributedEngine::parseReleaseAnnotationResult(strResult));
}

// 测试钩子：替换释放路径取到的 apply 结果串（生产不调用；空 = 走真实提交）。
inline void setReleaseApplyResultForTest(DistributedEngine &engine, const std::string &strResult) {
           engine.m_optTestReleaseApplyResult = strResult;
}

inline void clearReleaseApplyResultForTest(DistributedEngine &engine) {
           engine.m_optTestReleaseApplyResult.reset();
}

// 测试钩子：覆盖主副本本地写入结果（生产不调用）。用于确定性断言容量
// 分类按**错误码**而非中文错误串。
inline void setLocalWriteResultForTest(DistributedEngine &engine, bool bOk,
                                       const std::string &strError, const std::string &strCode) {
    ChunkIoResult result;
    result.m_bOk = bOk;
    result.m_strError = strError;
    result.m_strCode = strCode;
    engine.m_optTestLocalWriteResult = result;
}

inline void clearLocalWriteResultForTest(DistributedEngine &engine) {
           engine.m_optTestLocalWriteResult.reset();
}

// 测试钩子：注入远程读块实现与副本节点集合（生产不调用）。
inline void setRemoteReadForTest(
           DistributedEngine &engine,
           std::function<std::optional<std::string>(const std::string &, const std::string &, uint64_t,
                                                    uint64_t)> fnRead) {
    engine.m_fnTestRemoteRead = std::move(fnRead);
}

inline void setPlacementNodesForTest(DistributedEngine &engine,
                                     const std::vector<std::string> &vNodes) {
    // 引擎在 start() 里装了 nodeProvider（节点状态来自复制元数据），groupForPg 优先用它；
    // 只调 setNodes 会被覆盖，派生副本集仍是配置里的节点——必须替换 Provider 才生效。
    engine.m_placement->setNodeProvider([vNodes] { return vNodes; });
}

// 测试钩子：分片摘要计算之前触发一次（生产不调用）。
inline void setBeforePartHashHookForTest(DistributedEngine &engine, std::function<void()> fnHook) {
           engine.m_fnTestBeforePartHash = std::move(fnHook);
}

inline void setPutPartBeforeProgressHookForTest(DistributedEngine &engine,
                                               std::function<void()> fnHook) {
    engine.m_fnTestPutPartBeforeProgress = std::move(fnHook);
}

// 编译期 + 运行期双重防回归（B5-6.3-08）：DistributedEngine 不得重新引入
// m_u64CommitIndex 这类"只写不读"的提交索引镜像（权威索引只在 raftlog/snapshotchunk，
// 由 RaftNode/MetaState 各自同步维护）。成员被加回时这里的 static_assert 直接编译失败。
template <typename TEngine>
bool hasCommitIndexMemberForTest(TEngine &engine) {
    (void)engine;
    static_assert(!requires(TEngine &eRef) { eRef.m_u64CommitIndex; },
                  "DistributedEngine 不得保留冗余提交索引镜像成员 m_u64CommitIndex："
                  "权威提交索引只在 raftlog/snapshotchunk，引擎层镜像会被多线程无同步写入");
    return requires(TEngine &eRef) { eRef.m_u64CommitIndex; };
}

// 测试钩子：捕获 ticker fail-stop（替代 _Exit）并直接触发该路径。
inline void setTickerFailStopHookForTest(DistributedEngine &engine,
                                         std::function<void(const std::string &)> fnHook) {
    engine.m_fnTestFailStop = std::move(fnHook);
}

inline void triggerTickerFailStopForTest(DistributedEngine &engine, const std::string &strDetail) {
           engine.tickerFailStop(strDetail);
}

// 测试钩子：直接调 persistUploadState（字段级合并），用于验证即便
// 传入 state=COMPLETE 的会话对象也不会把已 EXPIRED 的会话改回 COMPLETE。
inline bool persistUploadStateForTest(DistributedEngine &engine, const UploadState &state) {
           return engine.persistUploadState(state);
}

// B5-6.3-06：onStoreReplicaChunk 现返回三态 ReplicaWriteStatus，
// 既有断言只关心"是否 durable"，用它保持调用点简洁并显式区分容量不足。
inline bool replicaStored(const ReplicaWriteStatus eStatus) {
           return eStatus == ReplicaWriteStatus::kDurable;
}

// 测试钩子：直接读会话记录（只读）。
inline UploadState uploadStateForTest(DistributedEngine &engine, const std::string &strProjectId,
                                      const std::string &strUploadId) {
    return engine.loadUploadState(strProjectId, strUploadId);
}

// 测试钩子：设置 completeUpload"begin_assemble 之后、装配之前"的测试缝。
//
// 同一入口也用于把一个“下一次 propose 已 durable、尚未 dispatch”的确定性钩子装到
// 本地 Raft 节点：调用方先设置 pending 钩子，再调用本函数（见下方 arm helper）。
// 这样复用本函数的既有 friend 访问，无需为测试新增生产友元或公开 m_raft。
inline std::function<void(RaftNode &)> &pendingProposeDispatchNodeHookForTest() {
    static std::function<void(RaftNode &)> fnHook;
    return fnHook;
}

inline void setCompleteUploadBeforeAssembleHookForTest(DistributedEngine &engine,
                                                       std::function<void()> fnHook) {
    engine.m_fnTestCompleteBeforeAssemble = std::move(fnHook);
    auto &fnPending = pendingProposeDispatchNodeHookForTest();
    if (fnPending && engine.m_raft != nullptr) {
        auto fnInstall = std::move(fnPending);
        fnPending = nullptr;
        RaftNode *pNode = engine.m_raft.get();
        engine.m_raft->setTestProposeBeforeDispatch(
            [pNode, fnInstall = std::move(fnInstall)] { fnInstall(*pNode); });
    }
}

// 测试 helper：在下一次 propose 完成 durable append、尚未 dispatch 时调用一次 fnHook。
// 复用上面的 friend setter 安装到 RaftNode；仅测试使用，生产无对应钩子。
inline void armNextProposeDispatchNodeHookForTest(
    DistributedEngine &engine, std::function<void(RaftNode &)> fnHook) {
    pendingProposeDispatchNodeHookForTest() = std::move(fnHook);
    setCompleteUploadBeforeAssembleHookForTest(engine, nullptr);
}

// 测试钩子：直接读 package/<id>/meta 原始值。
inline std::optional<std::string> packageMetaRawForTest(DistributedEngine &engine,
                                                        const std::string &strPackageId) {
    return engine.m_meta->getPackageMeta(strPackageId);
}

// 测试钩子：直接读 annotation episode 原始值。
inline std::optional<std::string> annotationEpisodeRawForTest(DistributedEngine &engine,
                                                              const std::string &strProjectId,
                                                              const std::string &strPackageId,
                                                              uint64_t u64EpisodeIndex) {
    return engine.m_meta->getGeneric(
        MetaState::cfMeta(), keyAnnotationEpisode(strProjectId, strPackageId, u64EpisodeIndex));
}

// 测试钩子：直接读转换任务原始 JSON。
inline std::optional<std::string> conversionRawForTest(DistributedEngine &engine,
                                                       const std::string &strTaskId) {
    return engine.m_meta->getConversion(strTaskId);
}

// 测试钩子：暴露状态机，用于断言索引键布局、扫描条目计数与自愈/回退。
inline MetaState *metaStateForTest(DistributedEngine &engine) { return engine.m_meta.get(); }

// 测试钩子：驱动一次有界 CV46 投影维护续跑（与 leader ticker 的 lineageImportLoop 同入口）。
inline bool lineageMaintenanceSweepForTest(DistributedEngine &engine) {
    return engine.lineageMaintenanceSweep();
}

// ---- 测试钩子（管理命令层与队列） ----
// 驱动队列消费直至清空或超时：ticker 线程的消费可能因"选举前提交失败"留下的指数退避
// 而暂停，这里在每次尝试前清退避（friend 可直接访问私有成员），使测试确定性。
inline bool drainAdminQueueForTest(DistributedEngine &engine) {
           for (int nTry = 0; nTry < 200; ++nTry) {
        engine.m_i64AdminQueueBackoffUntilMs = 0;
        engine.drainAdminQueue();
        if (!engine.adminQueuePending()) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return engine.adminQueuePending();
}

// 单轮消费：直接调消费主体（**不解冻** ticker，"暂停"标志保持 true）。消费状态
//（退避/失败计数/尝试次数）仍是"仅 ticker 线程访问"，因此测试驱动必须与后台互斥——
// 临时解冻会让两个线程并发进入同一份状态，故障注入的现场也就不再可断言。
inline void drainAdminQueueOnceForTest(DistributedEngine &engine) {
           engine.m_i64AdminQueueBackoffUntilMs = 0;
    engine.drainAdminQueueImpl();
}

inline bool adminQueuePendingForTest(DistributedEngine &engine) {
           return engine.adminQueuePending();
}

inline bool putAdminQueueEntryForTest(DistributedEngine &engine, uint64_t u64Seq,
                                      const std::string &strPayload) {
    return engine.m_raft != nullptr && engine.m_raft->putAdminQueueEntry(u64Seq, strPayload);
}

inline std::optional<std::string> adminOpForTest(DistributedEngine &engine,
                                                 const std::string &strAdminOpId) {
    return engine.m_meta->getGeneric(MetaState::cfMeta(), keyAdminOp(strAdminOpId));
}

inline std::optional<std::string> tokenForTest(DistributedEngine &engine,
                                               const std::string &strDigest) {
    return engine.m_meta->getToken(strDigest);
}

inline int64_t tokenRevokeWaterForTest(DistributedEngine &engine, const std::string &strProjectId) {
           return engine.tokenRevokeWaterMs(strProjectId);
}

inline int64_t userSessionRevokeWaterForTest(DistributedEngine &engine, const std::string &strUserId) {
           return engine.userSessionRevokeWaterMs(strUserId);
}

inline void setAdminQueueDrainPausedForTest(DistributedEngine &engine, bool bPaused) {
           engine.m_bTestPauseAdminQueueDrain.store(bPaused);
}

inline void setRaftSnapshotInstallPendingForTest(DistributedEngine &engine, bool bPending) {
           if (engine.m_raft != nullptr) {
        engine.m_raft->setSnapshotInstallPendingForTest(bPending);
    }
}

// ---- 测试钩子（B4-R08 §10.1 队列诊断与 blocked）----
inline std::optional<std::string> adminQueueStatusForTest(DistributedEngine &engine, uint64_t u64Seq) {
           return engine.m_raft == nullptr ? std::nullopt : engine.m_raft->getAdminQueueStatus(u64Seq);
}

inline std::optional<std::string> adminQueueArchiveForTest(DistributedEngine &engine, uint64_t u64Seq) {
           return engine.m_raft == nullptr ? std::nullopt : engine.m_raft->getAdminQueueArchive(u64Seq);
}

inline uint64_t adminQueueBlockedSeqForTest(DistributedEngine &engine) {
           return engine.adminQueueBlockedSeq();
}

inline std::optional<std::string> adminQueueBlockedDetailForTest(DistributedEngine &engine) {
           return engine.adminQueueBlockedDetail();
}

inline bool removeAdminQueueEntryAndStatusForTest(DistributedEngine &engine, uint64_t u64Seq) {
           return engine.m_raft != nullptr && engine.m_raft->removeAdminQueueEntryAndStatus(u64Seq);
}

inline void failNextAdminQueueStatusPutForTest(DistributedEngine &engine) {
           if (engine.m_raft != nullptr) {
        engine.m_raft->failNextAdminQueueStatusPutForTest();
    }
}

inline void failNextAdminQueueRemoveForTest(DistributedEngine &engine) {
           if (engine.m_raft != nullptr) {
        engine.m_raft->failNextAdminQueueRemoveForTest();
    }
}

inline void adminQueuePutArchiveForTest(DistributedEngine &engine, uint64_t u64Seq,
                                       const std::string &strPayload) {
    if (engine.m_raft != nullptr) {
        (void)engine.m_raft->putAdminQueueArchive(u64Seq, strPayload);
    }
}

// 测试钩子（评审 5.3）：暴露审计/回填任务（Leader 门控在方法内）。
inline int auditChunkRefsForTest(DistributedEngine &engine, int nLimit) {
           return engine.auditChunkRefs(nLimit);
}

// 测试钩子（2026-10-15 门控裁决）：下调本节点自报的命令版本（只允许下调）。单进程单测用它
// 构造"集群里存在只会旧版本的成员"；生产二进制不含任何可改变门控结果的环境开关。
inline void setCommandVersionReportForTest(DistributedEngine &engine, uint64_t u64Version) {
           engine.m_u64TestCommandVersionReport = u64Version;
}

// 测试钩子（§4.1）：把审计单页的累计读取字节预算压到极小——用于验证"单条记录
// 本身就超过预算"时游标仍能前进（大对象/大会话内部必须能分段，不得停在同一键上）。
inline void setChunkRefPageByteBudgetForTest(DistributedEngine &engine, uint64_t u64Bytes) {
           engine.m_u64TestChunkRefPageMaxBytes = u64Bytes;
}

// 测试钩子（§4.3）：设置 purgeDeletedVersions 的"候选集合已取得、删除尚未
// 提交"交错点回调（生产为空）。回调在线程内同步执行，测试可在其中插入新引用。
inline void setPurgeAfterCandidatesHookForTest(DistributedEngine &engine,
                                               std::function<void()> fnHook) {
    engine.m_fnPurgeAfterCandidatesForTest = std::move(fnHook);
}

// 测试钩子：手工删除某块某对象的反向索引键，构造"主记录在、索引缺"。
inline void deleteChunkRefIndexForTest(DistributedEngine &engine, const std::string &strChunkId,
                                       const std::string &strObjectId, uint32_t u32Index) {
    engine.m_meta->applyBatch({MetaState::rawDelete(
        MetaState::cfChunkRefs(), keyChunkRefObject(strChunkId, strObjectId, u32Index))});
}

// 测试钩子：走私有的"整块读取已提交 Blob"路径，验证读取前的大小上限（P2）。
inline bool readBlobFromMetadataForTest(DistributedEngine &engine, const std::string &strProjectId,
                                        const std::string &strBlobId, uint64_t u64MaxBytes,
                                        bool *pbTooLarge, std::string &strData) {
    return engine.readBlobFromMetadata(strProjectId, strBlobId, strData, u64MaxBytes, pbTooLarge);
}

// 测试钩子：以只读观察模式读取整份 Blob（不隔离/不覆盖本地副本）。
inline bool readBlobFromMetadataNoLocalPersistenceForTest(
    DistributedEngine &engine, const std::string &strProjectId, const std::string &strBlobId,
    bool *pbTooLarge, std::string &strData) {
    return engine.readBlobFromMetadata(strProjectId, strBlobId, strData, 0, pbTooLarge,
                                       DistributedEngine::BlobReadMode::kNoLocalPersistence);
}

// 测试钩子：以显式路径调私有摘要助手，验证其只依赖命令携带的路径与状态机内容。
inline std::string annotationDigestForTest(DistributedEngine &engine, const std::string &strProjectId,
                                           const std::string &strPackageId, uint64_t u64EpisodeIndex,
                                           const std::string &strAnnotationPath,
                                           const std::string &strLegacyPath) {
    return engine.currentPublishedAnnotationDigest(strProjectId, strPackageId, u64EpisodeIndex,
                                                   strAnnotationPath, strLegacyPath);
}

// 测试钩子：直接调 commit()（含 cv 注入与提交侧门控），用于确定性验证
// "peer 版本过旧时新命令被拒为 cluster_version_too_old"。
// 测试钩子：登录失败结果命令的提交次数。四类认证失败的状态机条件无操作时，
// 只有提交次数能证明"没有省略 Raft 往返"。
inline uint64_t loginFailureSubmitsForTest(DistributedEngine &engine) {
           return engine.m_u64TestLoginFailureSubmits.load();
}

inline std::optional<std::string> commitForTest(DistributedEngine &engine,
                                                const std::string &strCommand) {
    return engine.commit(strCommand);
}

// 测试钩子（管理记录保留期回收）：注入"当前快照 lastIncludedIndex"。只替换**边界来源**，
// 判据本身（记录里的 apply_index + 安全余量 <= 边界）与被测实现完全一致，因此可以精确
// 构造"越过/未越过"两侧，而不必真的提交到足够大的索引。
inline int reclaimAdminOpRecordsAtBoundaryForTest(DistributedEngine &engine, uint64_t u64BoundaryIndex,
                                                  int nLimit) {
    return engine.reclaimAdminOpRecordsAtBoundary(u64BoundaryIndex, nLimit);
}

// 测试钩子（审计保留期）：注入"截断时刻"。保留期配置（ADMIN_AUDIT_RETENTION_DAYS）仍由
// 真实配置参与判定——钩子只替换时钟来源。
inline int pruneAdminAuditRecordsAtCutoffForTest(DistributedEngine &engine, int64_t i64CutoffMs,
                                                 int nLimit) {
    return engine.pruneAdminAuditRecordsAtCutoff(i64CutoffMs, nLimit);
}

// 测试钩子：注入某 peer 已上报的命令版本，模拟混跑窗口里"该节点尚未升级"。
inline void setPeerCommandVersionForTest(DistributedEngine &engine, const std::string &strPeerId,
                                         uint64_t u64Version) {
    std::lock_guard<std::mutex> lkGuard(engine.m_mtxPeerVersions);
    if (u64Version == 0) engine.m_mapPeerCommandVersions.erase(strPeerId);
    else engine.m_mapPeerCommandVersions[strPeerId] = u64Version;
}

inline void setBeforeVersionedProposeHookForTest(DistributedEngine &engine,
                                                 std::function<void()> fnHook) {
    engine.m_fnTestBeforeVersionedPropose = std::move(fnHook);
}

inline bool commandVersionAcceptedByPeersForTest(const DistributedEngine &engine,
                                                  uint64_t u64Version) {
    return engine.commandVersionAcceptedByPeers(u64Version);
}

inline void setPublishAfterReadHookForTest(DistributedEngine &engine,
                                          std::function<void(const std::string &)> fnHook) {
    engine.m_fnTestPublishAfterRead = std::move(fnHook);
}

// 测试钩子：替换自动 Placement 的容量采样来源（生产为空）。用于确定性构造
// eligible/missing/stale/identity-mismatch 现场，不启动真实多节点 RPC。
inline void setPlacementCapacitySampleForTest(
    DistributedEngine &engine,
    std::function<std::optional<MembershipCapacitySample>(const std::string &)> fnSample) {
    engine.m_fnTestCapacitySample = std::move(fnSample);
}

// 测试钩子：捕获自动 Placement 的 Raft 起始身份，并直接调用 append 前守卫。生产由
// commit/onPropose 在拓扑锁内调用；单线程单测可直接调用以覆盖 term/conf 不匹配。
inline bool captureAutoPlacementOriginForTest(
    DistributedEngine &engine, uint64_t &u64Term, uint64_t &u64LeaderEpoch,
    uint64_t &u64ConfIndex, std::vector<std::string> &vVoters, std::string &strReason) {
    return engine.captureAutoPlacementOrigin(u64Term, u64LeaderEpoch, u64ConfIndex, vVoters,
                                              strReason);
}

inline bool placementAutoTransitionAllowedForTest(DistributedEngine &engine,
                                                  const sp::Json &jsCommand,
                                                  std::string &strReason) {
    return engine.placementAutoTransitionAllowed(jsCommand, strReason);
}

// 测试钩子：调 Raft 层 applyCommitted，断言 halt 后短路返回 false。
inline bool raftApplyCommittedForTest(DistributedEngine &engine) {
           return engine.m_raft != nullptr && engine.m_raft->applyCommittedForTest();
}

}  // namespace engine
}  // namespace sp

namespace fs = std::filesystem;

inline int g_nEngineFailures = 0;

inline int g_nEngineChecks = 0;

inline void check(bool bCondition, const std::string &strWhat) {
           ++g_nEngineChecks;
    if (!bCondition) {
        ++g_nEngineFailures;
        std::cout << "FAIL[engine]: " << strWhat << "\n";
    }
}

inline sp::Config makeEngineConfig(const fs::path &pathRoot) {
           sp::Config config;
    config.m_pathRoot = pathRoot;
    return config;
}

#endif  // SP_TESTS_SUPPORT_ENGINE_UNIT_SUPPORT_H
