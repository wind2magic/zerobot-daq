// 引擎单测通用 fixture（P0-6 纯机械搬移，函数体逐字未改）。
// 内容：等待 Leader / 受控 Raft transport / 桩 RPC 后端 / 块与 chunkref 种子 / 管理队列种子。

#ifndef SP_TESTS_SUPPORT_ENGINE_UNIT_FIXTURES_H
#define SP_TESTS_SUPPORT_ENGINE_UNIT_FIXTURES_H

#include "engine_unit_support.h"

// Leader 门控（reclaimOrphans 等提交 Raft 命令的维护入口只在 Leader 上跑，
// 条件与 sweepIdempotency 逐字一致）要求调用前已选出 Leader，且 nLimit>0（0 表示不工作，
// 与 sweepIdempotency 一致）。单节点选举需 300ms 以上，这里显式等待，避免用例依赖
// commit() 内部的"等 Leader"重试把未当选窗口盖过去。
inline void waitEngineLeader(sp::engine::DistributedEngine &engine, const std::string &strWhat) {
           std::string strDetail;
    for (int nWait = 0; nWait < 200 && !engine.ready(strDetail); ++nWait) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    check(engine.ready(strDetail), strWhat + "：选举完成后就绪");
}

// 从版本详情里取出第 n 个条目的 path；形状不符合契约时返回空串（断言失败而不是抛异常，
// 用例必须在"实现缺失"的基线上也能跑完并逐条报 FAIL，不能中途 abort）。
inline std::string manifestPathOf(const sp::Json &jsVersionBody, size_t nIndex) {
           if (!jsVersionBody.is_object() || !jsVersionBody.contains("manifest") ||
               !jsVersionBody["manifest"].is_object() ||
               !jsVersionBody["manifest"].contains("entries") ||
               !jsVersionBody["manifest"]["entries"].is_array()) {
        return std::string();
    }
    const sp::Json &jsEntries = jsVersionBody["manifest"]["entries"];
    if (!jsEntries.is_array() || jsEntries.size() <= nIndex || !jsEntries[nIndex].is_object() ||
        !jsEntries[nIndex].contains("path") || !jsEntries[nIndex]["path"].is_string()) {
        return std::string();
    }
    return jsEntries[nIndex]["path"].get<std::string>();
}

// 终审要求：GC 的完整生命周期——真实文件、迟到删除、写入复活、失败重试与幂等。
// 这些路径都在**始终编译**的代码里（apply / reclaimOrphans / onDeleteReplicaChunk），
// 不依赖 gRPC。

using namespace sp::engine;

// 块文件路径与 ChunkStore::chunkPath 一致：<data_dir>/chunks/<id[0:2]>/<id[2:4]>/<id>.chunk
inline fs::path gcChunkFilePath(const sp::Config &config, const std::string &strChunkId) {
           fs::path pathBase = config.m_pathRoot / "chunks";
    pathBase /= strChunkId.substr(0, 2);
    pathBase /= strChunkId.substr(2, 2);
    return pathBase / (strChunkId + ".chunk");
}

// 造一个"老得可以回收"的孤儿块：元数据 + 真实本地文件 + 文件 mtime 也回拨（否则兜底
// 保护会因文件太新而跳过）。
inline void makeReclaimableOrphan(DistributedEngine &engine, const fs::path &pathRoot,
                                  const sp::Config &config, const std::string &strChunkId,
                                  const std::string &strBody,
                                  const std::vector<std::string> &vReplicas,
                                  int64_t i64CreatedAtMs) {
    (void)pathRoot;  // 路径由 config 推导，保留参数便于调用方语义清晰

    const fs::path pathFile = gcChunkFilePath(config, strChunkId);
    fs::create_directories(pathFile.parent_path());
    {
        std::FILE *pFile = std::fopen(pathFile.string().c_str(), "wb");
        check(pFile != nullptr, "GC 生命周期：写入块文件");
        if (pFile != nullptr) {
            (void)std::fwrite(strBody.data(), 1, strBody.size(), pFile);
            (void)std::fclose(pFile);
        }
    }
    const auto tpOld = fs::file_time_type::clock::now() - std::chrono::seconds(3600);
    std::error_code ecMtime;
    fs::last_write_time(pathFile, tpOld, ecMtime);

    ChunkRecord chunk;
    chunk.m_strChunkId = strChunkId;
    chunk.m_u64Length = strBody.size();
    chunk.m_strSha256 = strChunkId;
    chunk.m_u32PgId = 0;
    chunk.m_nDesiredReplicas = 1;
    chunk.m_vReplicaNodes = vReplicas;
    chunk.m_u64Generation = 1;
    chunk.m_i64CreatedAtMs = i64CreatedAtMs;
    (void)applyCommandForTest(engine, cmd::encodePutChunk(chunk));
}

// 造一个已提交块记录（代际由状态机分配），返回该记录**原始存储值**的 SHA-256
//（delete_chunks_v2 的 expected_record_digest）。失败返回空串。
inline std::string seedChunkRecordForGcTest(MetaState &state, const std::string &strChunkId,
                                            const std::vector<std::string> &vNodes) {
    ChunkRecord chunk;
    chunk.m_strChunkId = strChunkId;
    chunk.m_eState = ChunkState::kCommitted;
    chunk.m_u64Length = 16;
    chunk.m_strSha256 = strChunkId;
    chunk.m_nDesiredReplicas = static_cast<int32_t>(vNodes.size());
    chunk.m_vReplicaNodes = vNodes;
    if (!state.putChunkAllocatingGeneration(chunk)) {
        return std::string();
    }
    const auto optDigest = state.chunkRecordValueDigest(strChunkId);
    return optDigest.has_value() ? *optDigest : std::string();
}

inline std::string expectedTombstoneForTest(const std::string &strChunkId, uint64_t u64Generation,
                                            const std::vector<std::string> &vNodes,
                                            int64_t i64DeletedAtMs) {
    return "{\"chunk_id\":\"" + strChunkId + "\",\"deleted_at_ms\":" +
           std::to_string(i64DeletedAtMs) + ",\"generation\":" +
           std::to_string(u64Generation) + ",\"replica_nodes\":[" +
           [&vNodes]() {
               std::string strOut;
               for (size_t i = 0; i < vNodes.size(); ++i) {
                   if (i != 0) {
                       strOut += ",";
                   }
                   strOut += "\"" + vNodes[i] + "\"";
               }
               return strOut;
           }() +
           "]}";
}

// D4 第二波：造一个"已落盘且带代际标记"的块，并写入对应 committed 记录。
inline void seedRetireChunkForTest(DistributedEngine &engine, const std::string &strChunkId,
                                   const std::string &strBody, uint64_t u64Generation,
                                   const std::vector<std::string> &vReplicas) {
    std::string strError;
    check(engine.onStoreReplicaChunk(strChunkId, u64Generation, strBody.data(),
                                     strBody.size(), strError) ==
              sp::ReplicaWriteStatus::kDurable,
          "D4 退役：块副本落盘（带代际标记）");
    ChunkRecord record;
    record.m_strChunkId = strChunkId;
    record.m_u64Length = strBody.size();
    record.m_strSha256 = strChunkId;
    record.m_u32PgId = 0;
    record.m_nDesiredReplicas = static_cast<int>(vReplicas.size());
    record.m_vReplicaNodes = vReplicas;
    record.m_u64Generation = u64Generation;
    record.m_i64CreatedAtMs = 1780006000000;
    (void)applyCommandForTest(engine, cmd::encodePutChunk(record));
}

// 以 delete_chunks_v2 产生"墓碑 + pending"（apply 内同一批），返回该代任务值。
inline std::string deleteChunkForRetireTest(DistributedEngine &engine, MetaState &meta,
                                            const std::string &strChunkId,
                                            uint64_t u64Generation, int64_t i64NowMs) {
    const std::string strDigest = meta.chunkRecordValueDigest(strChunkId).value_or("");
    check(!strDigest.empty(), "D4 退役：删除前可取记录摘要");
    const sp::Json jsApplied = sp::parseJsonStrict(
        applyCommandForTest(engine, cmd::encodeDeleteChunksV2(
                                {{strChunkId, u64Generation, strDigest}}, i64NowMs)),
        "D4 退役：delete_chunks_v2");
    check(jsApplied.value("ok", false) && jsApplied["response"]["applied"].size() == 1,
          "D4 退役：删除产生墓碑与 pending 任务");
    return meta.getChunkGcPending(strChunkId, u64Generation).value_or("");
}

// 判别性用例：复制轮次必须是**独立结果**，且任期/领导代际变化后旧响应
// 不得改写复制进度，也不得充当新读取的多数派确认。
//
// 做法：一个可控的假 transport，把 appendEntries 的应答暂存，由用例在"发起下一轮
// 之后"再释放旧响应。旧实现用共享 m_nRoundAck/无条件更新 nextIndex，会在释放旧响应
// 后污染新轮；修复后旧轮的应答因代际/任期不匹配被整体丢弃（m_bStale）。

// 可控 transport：默认把所有对端视为可达、投票并接受日志；可开关"暂存应答"，
// 并可在 appendEntries 期间执行一次性回调（用于在"复制进行中"制造退位/重选，
// 检验读取与 propose 是否绑定同一次领导身份）。
class ControlledTransport : public sp::engine::RaftTransport {
public:
    // 每轮 AppendEntries 是否携带 raft_conf 条目及其索引（驱逐窗口用例）。
    struct AppendRecord {
        std::string m_strPeer;
        size_t m_nEntries = 0;
        bool m_bHasConf = false;
        uint64_t m_u64ConfIndex = 0;
    };

    // P0-1 步骤 2 之后，复制 RPC 由 RaftNode 的复制工作线程发起：本夹具的所有可变
    // 状态必须加锁或用原子量。否则 TSan 会把夹具自身的"测试线程写开关 / 工作线程读
    // 开关"判成数据竞争，生产实现的竞争也会被噪音淹没。语义不变——开关仍是测试侧写、
    // 发送侧读，只是读写之间有明确同步点。
    std::optional<sp::engine::RequestVoteReply> requestVote(
        const std::string &, const sp::engine::RequestVoteArgs &args) override {
        sp::engine::RequestVoteReply reply;
        reply.m_u64Term = args.m_u64Term;
        // 拒票开关（check-quorum 用例）：Leader 退位后会立刻重新竞选，
        // 若不拒票，退位与当选会在采样间隙振荡，使"是否退位"的断言不稳定。
        reply.m_bVoteGranted = !m_bDenyVotes.load();
        return reply;
    }
    std::optional<sp::engine::AppendEntriesReply> appendEntries(
        const std::string &strPeerId, const sp::engine::AppendEntriesArgs &args) override {
        AppendRecord record;
        record.m_strPeer = strPeerId;
        record.m_nEntries = args.m_vEntries.size();
        // 记录本轮是否携带配置条目（驱逐窗口用例）：收尾复制的判据不是"发过心跳"，
        // 而是被移除节点确实收到了那条 raft_conf 条目。
        for (const sp::engine::LogEntry &entry : args.m_vEntries) {
            if (entry.m_strPayload.find("raft_conf") != std::string::npos) {
                record.m_bHasConf = true;
                record.m_u64ConfIndex = entry.m_u64Index;
                break;
            }
        }
        std::function<void()> fnOnAppendOnce;
        bool bHoldReplies = false;
        bool bDropReplies = false;
        bool bDropPeer = false;
        bool bConflictPeer = false;
        uint64_t u64ConflictTerm = 0;
        uint64_t u64ConflictFirstIndex = 0;
        uint64_t u64ConflictIndex = 0;
        {
            std::lock_guard<std::mutex> lkGuard(m_mtx);
            ++m_nAppendCalls;
            m_vSeenPeers.push_back(strPeerId);
            // 记录本轮的携带条数（字节预算接线用例）。
            m_vAppendEntryCounts.emplace_back(strPeerId,
                                              static_cast<uint64_t>(args.m_vEntries.size()));
            m_vAppendRecords.push_back(record);
            // 复制进行中（本函数不在持锁路径上）执行一次性回调：制造"期间退位"。
            fnOnAppendOnce = std::move(m_fnOnAppend);
            m_fnOnAppend = nullptr;
            bHoldReplies = m_bHoldReplies;
            bDropReplies = m_bDropReplies;
            bDropPeer = m_setDropPeers.contains(strPeerId);
            bConflictPeer = !m_strConflictPeer.empty() && strPeerId == m_strConflictPeer;
            u64ConflictTerm = m_u64ForcedConflictTerm;
            u64ConflictFirstIndex = m_u64ForcedConflictFirstIndex;
            u64ConflictIndex = m_u64ForcedConflictIndex;
        }
        // 回调在锁外执行：回调里会重新进入节点（tick/handleRequestVote），
        // 持夹具锁调用会与工作线程的记账互等。
        if (fnOnAppendOnce) {
            fnOnAppendOnce();
        }
        // 并行复制用例：模拟指定 peer 的链路/对端延迟。sleep 在夹具锁外，
        // 不影响其它 peer 的并发 RPC（正是要验证的性质）。
        int64_t i64PeerDelayMs = 0;
        {
            std::lock_guard<std::mutex> lkGuard(m_mtx);
            const auto iterDelay = m_mapPeerDelayMs.find(strPeerId);
            if (iterDelay != m_mapPeerDelayMs.end()) {
                i64PeerDelayMs = iterDelay->second;
            }
        }
        if (i64PeerDelayMs > 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(i64PeerDelayMs));
        }
        if (bHoldReplies) {
            std::lock_guard<std::mutex> lkGuard(m_mtx);
            m_vHeldPeers.push_back(strPeerId);
            return std::nullopt;  // 暂不回复（模拟被屏障挡住）
        }
        // 丢弃应答开关（check-quorum）：能发出请求但收不到任何回复，
        // 模拟被分区隔离在少数派。区别于 m_bHoldReplies（只暂存、之后可释放）。
        if (bDropReplies || bDropPeer) {
            return std::nullopt;
        }
        sp::engine::AppendEntriesReply reply;
        reply.m_u64Term = args.m_u64Term;
        reply.m_bSuccess = true;
        // 手工构造冲突应答（冲突快速回退）：对指定 peer 回拒绝 + 冲突任期/
        // 首索引，验证 Leader 一轮跳过整个冲突任期。
        if (bConflictPeer) {
            reply.m_bSuccess = false;
            reply.m_u64ConflictTerm = u64ConflictTerm;
            reply.m_u64ConflictFirstIndex = u64ConflictFirstIndex;
            reply.m_u64ConflictIndex = u64ConflictIndex;
        }
        return reply;
    }
    std::optional<sp::engine::InstallSnapshotReply> installSnapshot(
        const std::string &strPeerId, uint64_t u64Term, const std::string &, uint64_t,
        uint64_t, const std::string &) override {
        {
            std::lock_guard<std::mutex> lkGuard(m_mtx);
            ++m_nSnapshotCalls;
            m_vSnapshotPeers.push_back(strPeerId);
        }
        // 可让某个 peer 的快照发送阻塞（验证"一个慢 peer 不阻塞其它 peer 心跳"，§5.10.6）；
        // 也可只阻塞指定 peer（P1-6：多 learner 并行发送）。
        bool bPeerBlocked = false;
        {
            std::lock_guard<std::mutex> lkGuard(m_mtx);
            bPeerBlocked = m_setBlockedSnapshotPeers.contains(strPeerId);
        }
        m_bSnapshotStarted.store(true);
        while (m_bBlockSnapshot.load() || (bPeerBlocked && [&] {
                   std::lock_guard<std::mutex> lkGuard(m_mtx);
                   return m_setBlockedSnapshotPeers.contains(strPeerId);
               }())) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        sp::engine::InstallSnapshotReply reply;
        reply.m_u64Term = u64Term;
        reply.m_bSuccess = true;
        return reply;
    }
    // 分块快照单块发送：记录调用/偏移，可阻塞、可失败第 k 次调用，
    // 可在首块时执行一次性回调（用于在发送中途制造换任）。
    std::optional<sp::engine::InstallSnapshotReply> installSnapshotChunked(
        const std::string &strPeerId, const sp::engine::SnapshotChunkMessage &msg) override {
        int64_t nCall = 0;
        std::function<void()> fnOnChunkedOnce;
        {
            std::lock_guard<std::mutex> lkGuard(m_mtx);
            nCall = ++m_nChunkedCalls;
            m_vChunkedPeers.push_back(strPeerId);
            m_vChunkedOffsets.push_back(msg.m_u64Offset);
            fnOnChunkedOnce = std::move(m_fnOnChunked);
            m_fnOnChunked = nullptr;
        }
        m_bChunkedStarted.store(true);
        if (fnOnChunkedOnce) {
            fnOnChunkedOnce();
        }
        while (m_bBlockChunked.load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        // 失败第 k 次分块调用（1 起）：模拟"第 k 块失败 → 中止本次"。
        const int64_t nFailChunkCall = m_nFailChunkCall.load();
        if (nFailChunkCall > 0 && nCall == nFailChunkCall) {
            return std::nullopt;
        }
        sp::engine::InstallSnapshotReply reply;
        reply.m_u64Term = msg.m_u64Term;
        reply.m_bSuccess = true;
        return reply;
    }
    // 能力上报：默认 nullopt（旧能力，走旧方法）；开启后回本二进制能力。
    // setDropPeers/分区模拟同样作用于能力查询，避免“Append 不可达但能力 RPC 仍可达”的
    // 伪离线；测试据此验证真正离线成员不阻断健康目标。
    std::optional<sp::engine::SnapshotCapabilities> membershipSnapshotCapabilities(
        const std::string &strPeerId) override {
        std::lock_guard<std::mutex> lkGuard(m_mtx);
        if (!m_bReportCapabilities) {
            return std::nullopt;
        }
        if (m_bDropReplies || m_setDropPeers.contains(strPeerId)) {
            return std::nullopt;
        }
        return m_capsReported;
    }

    // ---- 测试侧访问器（全部加锁/原子；并行复制下唯一允许的读写方式）----
    int64_t appendCalls() const {
        std::lock_guard<std::mutex> lkGuard(m_mtx);
        return m_nAppendCalls;
    }
    int64_t snapshotCalls() const {
        std::lock_guard<std::mutex> lkGuard(m_mtx);
        return m_nSnapshotCalls;
    }
    std::vector<std::string> snapshotPeers() const {
        std::lock_guard<std::mutex> lkGuard(m_mtx);
        return m_vSnapshotPeers;
    }
    // P1-6：只阻塞指定 peer 的快照发送，其余 peer 必须能并行推进。
    void setBlockSnapshotPeer(const std::string &strPeer, bool bBlock) {
        std::lock_guard<std::mutex> lkGuard(m_mtx);
        if (bBlock) {
            m_setBlockedSnapshotPeers.insert(strPeer);
        } else {
            m_setBlockedSnapshotPeers.erase(strPeer);
        }
    }
    int64_t chunkedCalls() const {
        std::lock_guard<std::mutex> lkGuard(m_mtx);
        return m_nChunkedCalls;
    }
    // 分块发送目标快照：用于断言“仅发给确认支持 v3 的目标”。
    std::vector<std::string> chunkedPeers() const {
        std::lock_guard<std::mutex> lkGuard(m_mtx);
        return m_vChunkedPeers;
    }
    void resetChunkedPeers() {
        std::lock_guard<std::mutex> lkGuard(m_mtx);
        m_vChunkedPeers.clear();
    }
    void resetSnapshotCalls() {
        std::lock_guard<std::mutex> lkGuard(m_mtx);
        m_nSnapshotCalls = 0;
    }
    void resetAppendCalls() {
        std::lock_guard<std::mutex> lkGuard(m_mtx);
        m_nAppendCalls = 0;
    }
    void resetChunkedCalls() {
        std::lock_guard<std::mutex> lkGuard(m_mtx);
        m_nChunkedCalls = 0;
    }
    void setFailChunkCall(int64_t nCall) { m_nFailChunkCall.store(nCall); }
    void setHoldReplies(bool bValue) {
        std::lock_guard<std::mutex> lkGuard(m_mtx);
        m_bHoldReplies = bValue;
    }
    void setDropReplies(bool bValue) {
        std::lock_guard<std::mutex> lkGuard(m_mtx);
        m_bDropReplies = bValue;
    }
    void setDenyVotes(bool bValue) { m_bDenyVotes.store(bValue); }
    // 让指定 peer 的 AppendEntries 在返回前 sleep（<=0 表示清除）。
    void setPeerDelayMs(const std::string &strPeer, int64_t i64DelayMs) {
        std::lock_guard<std::mutex> lkGuard(m_mtx);
        if (i64DelayMs <= 0) {
            m_mapPeerDelayMs.erase(strPeer);
        } else {
            m_mapPeerDelayMs[strPeer] = i64DelayMs;
        }
    }
    void setDropPeers(std::set<std::string> setPeers) {
        std::lock_guard<std::mutex> lkGuard(m_mtx);
        m_setDropPeers = std::move(setPeers);
    }
    void clearDropPeers() {
        std::lock_guard<std::mutex> lkGuard(m_mtx);
        m_setDropPeers.clear();
    }
    // 快速回退用例：对指定 peer 回手工 conflict_term/conflict_first_index/conflict_index。
    void setConflictReply(const std::string &strPeer, uint64_t u64Term,
                          uint64_t u64FirstIndex, uint64_t u64ConflictIndex) {
        std::lock_guard<std::mutex> lkGuard(m_mtx);
        m_strConflictPeer = strPeer;
        m_u64ForcedConflictTerm = u64Term;
        m_u64ForcedConflictFirstIndex = u64FirstIndex;
        m_u64ForcedConflictIndex = u64ConflictIndex;
    }
    void setOnAppendHook(std::function<void()> fnHook) {
        std::lock_guard<std::mutex> lkGuard(m_mtx);
        m_fnOnAppend = std::move(fnHook);
    }
    void setOnChunkedHook(std::function<void()> fnHook) {
        std::lock_guard<std::mutex> lkGuard(m_mtx);
        m_fnOnChunked = std::move(fnHook);
    }
    std::vector<AppendRecord> appendRecords() const {
        std::lock_guard<std::mutex> lkGuard(m_mtx);
        return m_vAppendRecords;
    }
    std::vector<std::pair<std::string, uint64_t>> appendEntryCounts() const {
        std::lock_guard<std::mutex> lkGuard(m_mtx);
        return m_vAppendEntryCounts;
    }
    void clearAppendEntryCounts() {
        std::lock_guard<std::mutex> lkGuard(m_mtx);
        m_vAppendEntryCounts.clear();
    }
    std::vector<uint64_t> chunkedOffsets() const {
        std::lock_guard<std::mutex> lkGuard(m_mtx);
        return m_vChunkedOffsets;
    }
    void clearChunkedOffsets() {
        std::lock_guard<std::mutex> lkGuard(m_mtx);
        m_vChunkedOffsets.clear();
    }
    void setReportCapabilities(bool bReport, sp::engine::SnapshotCapabilities caps) {
        std::lock_guard<std::mutex> lkGuard(m_mtx);
        m_bReportCapabilities = bReport;
        m_capsReported = caps;
    }

    // 快照发送可阻塞（§5.10.6）/分块发送可阻塞：已是原子量，直接读写。
    std::atomic<bool> m_bBlockSnapshot{false};
    // P1-6：按 peer 阻塞（受 m_mtx 保护）。
    std::set<std::string> m_setBlockedSnapshotPeers;
    std::atomic<bool> m_bSnapshotStarted{false};
    std::atomic<bool> m_bBlockChunked{false};
    std::atomic<bool> m_bChunkedStarted{false};

private:
    mutable std::mutex m_mtx;
    int64_t m_nAppendCalls = 0;
    bool m_bHoldReplies = false;
    // check-quorum 用例：丢弃全部/指定 peer 的应答（模拟被隔离在少数派），并拒票避免
    // 退位后立刻重选导致采样振荡。
    bool m_bDropReplies = false;
    std::atomic<bool> m_bDenyVotes{false};
    std::set<std::string> m_setDropPeers;
    std::map<std::string, int64_t> m_mapPeerDelayMs;
    // 冲突快速回退用例：对指定 peer 回手工 conflict_term/conflict_first_index。
    std::string m_strConflictPeer;
    uint64_t m_u64ForcedConflictTerm = 0;
    uint64_t m_u64ForcedConflictFirstIndex = 0;
    uint64_t m_u64ForcedConflictIndex = 0;
    // 每轮 AppendEntries 的携带条数（peer, count），用于字节预算接线断言。
    std::vector<std::pair<std::string, uint64_t>> m_vAppendEntryCounts;
    std::vector<AppendRecord> m_vAppendRecords;
    std::function<void()> m_fnOnAppend;  // 一次性，在 appendEntries 内触发
    std::vector<std::string> m_vSeenPeers;
    std::vector<std::string> m_vHeldPeers;
    int64_t m_nSnapshotCalls = 0;
    std::vector<std::string> m_vSnapshotPeers;
    // 分块快照测试控制。
    int64_t m_nChunkedCalls = 0;
    std::atomic<int64_t> m_nFailChunkCall{0};  // >0 时第 k 次分块调用失败（1 起）
    std::vector<std::string> m_vChunkedPeers;
    std::vector<uint64_t> m_vChunkedOffsets;
    std::function<void()> m_fnOnChunked;  // 一次性，在分块发送内触发（制造换任）
    // 快照能力上报：默认 nullopt（旧能力）。
    bool m_bReportCapabilities = false;
    sp::engine::SnapshotCapabilities m_capsReported;
};

// ---- 驱逐窗口（raft-membership 设计 §4.8 / Q6）----
// 被移除的投票成员在配置提交后已不在复制目标里，因此永远学不到自己已被移除：它仍按
// 投票成员身份竞选/计票（集群侧的"幽灵成员"）。设计要求：提交后对它做**有界**的最佳
// 努力收尾复制，直到配置条目被 ACK（delivered）或窗口到期（expired）；窗口不承担
// 正确性——即使它永远不知道，也无法形成多数派。

// 驱逐窗口计数器读数（render() 的 "name value" 行；缺行按 0）。用增量断言，避免
// 与同进程其它用例的计数互相干扰。
inline int64_t evictionMetricCounter(const std::string &strName) {
           const std::string strText = sp::Metrics::instance().render();
    const std::string strPrefix = strName + " ";
    size_t nPos = 0;
    while ((nPos = strText.find(strPrefix, nPos)) != std::string::npos) {
        if (nPos == 0 || strText[nPos - 1] == '\n') {
            return std::strtoll(strText.c_str() + nPos + strPrefix.size(), nullptr, 10);
        }
        nPos += strPrefix.size();
    }
    return 0;
}

// 用例内临时设置环境变量并在析构时恢复：驱逐窗口是 RaftNode 构造时读取的配置，
// 用例必须能在同一进程里把它压到毫秒级，且只影响本用例。
class ScopedEnvVar {
public:
    ScopedEnvVar(const std::string &strName, const std::string &strValue)
        : m_strName(strName) {
        if (const char *szOld = std::getenv(strName.c_str())) {
            m_bHadOld = true;
            m_strOld = szOld;
        }
        (void)setenv(m_strName.c_str(), strValue.c_str(), 1);
    }
    ~ScopedEnvVar() {
        if (m_bHadOld) {
            (void)setenv(m_strName.c_str(), m_strOld.c_str(), 1);
        } else {
            (void)unsetenv(m_strName.c_str());
        }
    }
    ScopedEnvVar(const ScopedEnvVar &) = delete;
    ScopedEnvVar &operator=(const ScopedEnvVar &) = delete;

private:
    std::string m_strName;
    std::string m_strOld;
    bool m_bHadOld = false;
};

// 某个 peer 收到的、携带指定配置索引的 AppendEntries 次数（收尾复制的判据不是
// "发过心跳"，而是配置条目确实被发出）。
inline size_t countConfAppendsTo(const ControlledTransport &transport, const std::string &strPeer,
                                 uint64_t u64ConfIndex) {
    size_t nCount = 0;
    for (const ControlledTransport::AppendRecord &record : transport.appendRecords()) {
        if (record.m_strPeer == strPeer && record.m_bHasConf &&
            record.m_u64ConfIndex == u64ConfIndex) {
            ++nCount;
        }
    }
    return nCount;
}

inline size_t countAppendsTo(const ControlledTransport &transport, const std::string &strPeer) {
           size_t nCount = 0;
    for (const ControlledTransport::AppendRecord &record : transport.appendRecords()) {
        if (record.m_strPeer == strPeer) {
            ++nCount;
        }
    }
    return nCount;
}

// rpc.cpp 接线：AppendEntriesResponse 的 conflict_term / conflict_first_index
// 必须经真实 gRPC 往返（NodeRpcServer 填充 → NodeRpcTransport 解析），否则 Leader 永远
// 收不到冲突任期、快速回退退化回逐任期探测。单元测试其余用例走进程内 ControlledTransport，
// 覆盖不到该接线；这里起一个真实监听端口做一次往返。
// 判别性：删除服务端 set_conflict_* 或客户端 res.conflict_term() 解析后，本用例失败。
class StubAppendBackend : public sp::engine::NodeRpcBackend {
public:
    std::atomic<bool> m_bAppliedSupported{true};
    std::optional<sp::engine::RequestVoteReply> onRequestVote(
        const sp::engine::RequestVoteArgs &) override {
        return std::nullopt;
    }
    std::optional<sp::engine::AppendEntriesReply> onAppendEntries(
        const sp::engine::AppendEntriesArgs &) override {
        sp::engine::AppendEntriesReply reply;
        reply.m_u64Term = 9;
        reply.m_bSuccess = false;
        reply.m_u64ConflictIndex = 77;
        reply.m_u64ConflictTerm = 5;
        reply.m_u64ConflictFirstIndex = 55;
        reply.m_bHasAppliedIndex = m_bAppliedSupported.load();
        reply.m_u64AppliedIndex = reply.m_bHasAppliedIndex ? 42 : 0;
        return reply;
    }
    bool onInstallSnapshot(uint64_t, const std::string &, uint64_t, uint64_t,
                           const std::string &) override {
        return false;
    }
    bool onInstallSnapshotChunked(const sp::engine::SnapshotChunkMessage &) override {
        return false;
    }
    sp::engine::SnapshotCapabilities onSnapshotCapabilities() const override {
        return sp::engine::SnapshotCapabilities{};
    }
    uint64_t onCurrentTerm() const override { return 9; }
    sp::ReplicaWriteStatus onStoreReplicaChunk(const std::string &, uint64_t, const char *,
                                               uint64_t, std::string &) override {
        return sp::ReplicaWriteStatus::kUnavailable;
    }
    bool onReadReplicaChunk(const std::string &, uint64_t, uint64_t, std::string &,
                            std::string &) override {
        return false;
    }
    bool onDeleteReplicaChunk(const std::string &, uint64_t) override { return false; }
    bool onReadIndex(uint64_t &, std::string &) override { return false; }
    bool onPropose(const std::string &, uint64_t &, std::string &, std::string &) override {
        return false;
    }
    std::vector<sp::engine::NodeRecord> onMembership(std::string &) override { return {}; }
    uint64_t onCommandVersion() const override { return 1; }
    std::vector<std::string> onQueryPlacement(uint32_t) override { return {}; }
};

// P3-3：RepairService 三个 RPC 的真实回环往返。后端用最小替身，只验证服务注册、
// 身份校验、字段映射与应答语义；任务租约/重试判定由 testRepairTaskApply 覆盖。
class StubRepairBackend : public StubAppendBackend {
public:
    bool onExchangeDigest(uint32_t u32PgId, const std::vector<sp::engine::ChunkDigestInfo> &vDigests,
                          std::vector<sp::engine::ChunkDigestInfo> &vMissing) override {
        if (u32PgId != 9) {
            return false;
        }
        for (const auto &digest : vDigests) {
            if (digest.m_strChunkId.rfind("bbbb", 0) == 0) {
                vMissing.push_back(digest);
            }
        }
        return true;
    }
    std::optional<sp::engine::RepairClaimResult> onClaimRepairTask(
        uint32_t, const std::string &strChunkId, uint64_t u64Generation,
        const std::string &strSourceNode, const std::string &strRequesterNodeId) override {
        sp::engine::RepairClaimResult result;
        result.m_bAccepted = true;
        result.m_strTaskId = "repair/" + strChunkId + "/" + std::to_string(u64Generation);
        result.m_strSourceNode = strSourceNode;
        result.m_strDetail = "ok:" + strRequesterNodeId;
        result.m_i64LeaseExpiresMs = 123456;
        result.m_u64Generation = u64Generation;
        return result;
    }
    std::optional<sp::engine::RepairProgressResult> onReportRepairProgress(
        const std::string &strTaskId, bool bSuccess, const std::string &strDetail,
        const std::string &strRequesterNodeId) override {
        sp::engine::RepairProgressResult result;
        result.m_bRecorded = strTaskId.rfind("repair/", 0) == 0 && !strRequesterNodeId.empty();
        result.m_i64NextRetryMs = bSuccess ? 0 : (strDetail == "retry" ? 5000 : 0);
        return result;
    }
};

// 节点 RPC 边界，方案 §5 末段 + §12.2「副本墓碑授权」：
//   * 墓碑尚未在本节点 apply 时必须先**拒绝**删除，追平后同一请求成功；
//   * 新副本以更大代际落盘（含并发复制）时，携带旧墓碑代际的删除不得把它删掉。
// 后端把 DeleteChunk 转发给**真实 DistributedEngine 状态机**（落后/追平由投喂 Raft 命令
// 模拟），服务端与客户端都是真实 gRPC 实现，因此覆盖 proto 字段与回环传输的整条接线。
class EngineDeleteBackend : public sp::engine::NodeRpcBackend {
public:
    explicit EngineDeleteBackend(sp::engine::DistributedEngine &engineRef)
        : m_pEngine(&engineRef) {}

    std::optional<sp::engine::RequestVoteReply> onRequestVote(
        const sp::engine::RequestVoteArgs &) override {
        return std::nullopt;
    }
    std::optional<sp::engine::AppendEntriesReply> onAppendEntries(
        const sp::engine::AppendEntriesArgs &) override {
        return std::nullopt;
    }
    bool onInstallSnapshot(uint64_t, const std::string &, uint64_t, uint64_t,
                           const std::string &) override {
        return false;
    }
    bool onInstallSnapshotChunked(const sp::engine::SnapshotChunkMessage &) override {
        return false;
    }
    sp::engine::SnapshotCapabilities onSnapshotCapabilities() const override {
        return sp::engine::SnapshotCapabilities{};
    }
    uint64_t onCurrentTerm() const override { return 0; }
    sp::ReplicaWriteStatus onStoreReplicaChunk(const std::string &, uint64_t, const char *,
                                               uint64_t, std::string &) override {
        return sp::ReplicaWriteStatus::kUnavailable;
    }
    bool onReadReplicaChunk(const std::string &, uint64_t, uint64_t, std::string &,
                            std::string &) override {
        return false;
    }
    // 删除裁决来自真实状态机：本替身只负责把 RPC 参数转过去，不改判定。
    bool onDeleteReplicaChunk(const std::string &strChunkId, uint64_t u64Generation) override {
        return m_pEngine != nullptr && m_pEngine->onDeleteReplicaChunk(strChunkId, u64Generation);
    }
    sp::engine::ReplicaDeleteStatus onDeleteReplicaChunkClassified(
        const std::string &strChunkId, uint64_t u64Generation, std::string &strDetail) override {
        if (m_pEngine == nullptr) {
            strDetail = "io_error: 状态机未就绪";
            return sp::engine::ReplicaDeleteStatus::kIoError;
        }
        return m_pEngine->onDeleteReplicaChunkClassified(strChunkId, u64Generation, strDetail);
    }
    bool onReadIndex(uint64_t &, std::string &) override { return false; }
    bool onPropose(const std::string &, uint64_t &, std::string &, std::string &) override {
        return false;
    }
    std::vector<sp::engine::NodeRecord> onMembership(std::string &) override { return {}; }
    uint64_t onCommandVersion() const override { return 1; }
    std::vector<std::string> onQueryPlacement(uint32_t) override { return {}; }

private:
    sp::engine::DistributedEngine *m_pEngine = nullptr;
};

// 取一个空闲回环端口（bind 0 读回端口后立即关闭）。
inline int pickFreeLoopbackPort() {
           const int nFd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (nFd < 0) {
        return 0;
    }
    sockaddr_in addrProbe{};
    addrProbe.sin_family = AF_INET;
    addrProbe.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addrProbe.sin_port = 0;
    (void)::bind(nFd, reinterpret_cast<sockaddr *>(&addrProbe), sizeof(addrProbe));
    socklen_t nLen = sizeof(addrProbe);
    (void)::getsockname(nFd, reinterpret_cast<sockaddr *>(&addrProbe), &nLen);
    const int nPort = ntohs(addrProbe.sin_port);
    (void)::close(nFd);
    return nPort;
}

// ============================ 「listPackageMeta 前缀与二级索引」============================
//
// 全部用例针对 metasate 的 pkgidx/convidx 二级索引、索引驱动分页、幂等清扫续扫与自愈。

using namespace sp::engine;

inline std::string pkgMetaJson(const std::string &strProjectId, const std::string &strPackageId,
                               uint64_t u64Latest) {
    return sp::dumpJson({{"package_id", strPackageId},
                         {"project_id", strProjectId},
                         {"next_version", u64Latest + 1},
                         {"latest_version", u64Latest},
                         {"created_at", "2026-01-01T00:00:00Z"}});
}

inline std::string publishedVersionJson(const std::string &strPackageId, uint64_t u64Version,
                                        const std::string &strDevice, const std::string &strTask,
                                        const std::string &strCapturedAt) {
    return sp::dumpJson(
        {{"package_id", strPackageId},
         {"version", u64Version},
         {"state", "PUBLISHED"},
         {"manifest_digest", "digest-" + strPackageId},
         {"created_at", "2026-01-01T00:00:00Z"},
         {"published_at", "2026-01-01T00:00:00Z"},
         {"manifest",
          {{"metadata",
            {{"device", strDevice}, {"task", strTask}, {"captured_at", strCapturedAt}}},
           {"entries", sp::Json::array()}}}});
}

// 造一个包：主记录（写 pkgidx）+ 一个已发布版本。
inline void seedPublishedPackage(DistributedEngine &engine, const std::string &strProjectId,
                                 const std::string &strPackageId, const std::string &strDevice,
                                 const std::string &strTask) {
    (void)applyCommandForTest(
        engine, cmd::encodePutPackageMeta(strPackageId,
                                          pkgMetaJson(strProjectId, strPackageId, 1)));
    (void)applyCommandForTest(
        engine, cmd::encodePutPackageVersion(strPackageId, 1,
                                             publishedVersionJson(strPackageId, 1, strDevice,
                                                                  strTask,
                                                                  "2026-01-02T00:00:00Z")));
}

// ============================================================================
// Blob 反向索引 / chunkrefs 独立 CF（2026-10-14 设计裁决）。
// ============================================================================

// 造一个已提交块 + 引用它的已提交对象，返回块 sha。索引维护受功能标记门控。
inline std::string seedChunkAndObject(DistributedEngine &engine, const std::string &strBody,
                                      const std::string &strObjectId, int64_t i64NowMs) {
    using namespace sp::engine;
    const std::string strSha = sp::sha256Hex(strBody);
    ChunkRecord chunk;
    chunk.m_strChunkId = strSha;
    chunk.m_u64Length = strBody.size();
    chunk.m_strSha256 = strSha;
    chunk.m_u32PgId = 0;
    chunk.m_nDesiredReplicas = 1;
    chunk.m_vReplicaNodes = {"node-1"};
    chunk.m_u64Generation = 1;
    chunk.m_i64CreatedAtMs = i64NowMs;
    (void)applyCommandForTest(engine, cmd::encodePutChunk(chunk));

    ObjectRecord object;
    object.m_strObjectId = strObjectId;
    object.m_strTenant = "proj-cf";
    object.m_u64Size = strBody.size();
    object.m_u32ChunkCount = 1;
    object.m_u64Version = 1;
    object.m_strSha256 = strSha;
    object.m_vChunks = {{0, strSha, strBody.size()}};
    object.i64CreatedAtMs = i64NowMs;
    (void)applyCommandForTest(engine, cmd::encodePutObject(object));
    return strSha;
}

// 驱动审计/回填 N 轮。 之后"一轮"= 一页（键数/owner/字节/修复命令大小都有界），
// 阶段推进是跨轮的；旧用例"一次调用即完成全量对账"的假设正是缺陷，因此这里显式
// 按轮驱动。返回累计补写条数。
inline int runChunkRefAuditRounds(DistributedEngine &engine, int nLimit, int nRounds) {
           using namespace sp::engine;
    int nTotal = 0;
    for (int nRound = 0; nRound < nRounds; ++nRound) {
        nTotal += auditChunkRefsForTest(engine, nLimit);
    }
    return nTotal;
}

// ============================================================================
// 完整引用回填与可推进审计。
//
// 本组用例**先于实现落地**：v2 命令按协议字段名手工构造（op/cv/generation），v2 标记也按
// 键名 feature/chunkref_index_v2 直接读。修复前它们仍能编译，失败是功能性的（新 op 不存在
// → apply_halted；审计遗漏来源 → 索引缺；游标每轮重回头部 → 无法收敛），不是编译错误。
// 字段名与键名属于本协议规格，显式写出同时验证了 wire 契约（不依赖被测编码器自证）。
// ============================================================================

constexpr char kChunkRefIndexV2Key[] = "feature/chunkref_index_v2";

constexpr char kEnableChunkRefIndexV2[] = "enable_chunkref_index_v2";

constexpr char kCompleteChunkRefBackfillV2[] = "complete_chunkref_backfill_v2";

constexpr char kRepairChunkRefsV2[] = "repair_chunk_refs_v2";

// 按 wire 形状构造 v2 命令；cv=3 由 §3.1 的登记表规定，这里显式带上。
inline std::string chunkRefV2Cmd(const std::string &strOp, sp::Json jsFields) {
           jsFields["op"] = strOp;
    jsFields["cv"] = 3;
    return sp::dumpJson(jsFields);
}

inline sp::Json chunkRefV2FlagForTest(DistributedEngine &engine) {
           using namespace sp::engine;
    const auto optRaw = metaStateForTest(engine)->getGeneric(MetaState::cfMeta(),
                                                             kChunkRefIndexV2Key);
    if (!optRaw.has_value()) {
        return sp::Json::object();
    }
    try {
        return sp::parseJsonStrict(*optRaw, "chunkref_index_v2 flag");
    } catch (const std::exception &) {
        return sp::Json::object();
    }
}

inline bool chunkRefV2EnabledForTest(DistributedEngine &engine) {
           return chunkRefV2FlagForTest(engine).value("enabled", false);
}

inline uint64_t chunkRefV2GenerationForTest(DistributedEngine &engine) {
           return chunkRefV2FlagForTest(engine).value("generation", 0ULL);
}

inline bool chunkRefV2CompleteForTest(DistributedEngine &engine) {
           return chunkRefV2FlagForTest(engine).value("backfill_complete", false);
}

// 存量块记录：直接写状态机，不经 put_chunk 命令（模拟"索引启用之前"的现场）。
inline std::string seedLegacyChunkOnly(DistributedEngine &engine, const std::string &strBody,
                                       int64_t i64NowMs) {
    using namespace sp::engine;
    const std::string strSha = sp::sha256Hex(strBody);
    ChunkRecord chunk;
    chunk.m_strChunkId = strSha;
    chunk.m_u64Length = strBody.size();
    chunk.m_strSha256 = strSha;
    chunk.m_u32PgId = 0;
    chunk.m_nDesiredReplicas = 1;
    chunk.m_vReplicaNodes = {"node-1"};
    chunk.m_u64Generation = 1;
    chunk.m_i64CreatedAtMs = i64NowMs;
    static_cast<void>(metaStateForTest(engine)->putChunk(chunk));
    return strSha;
}

// 存量对象记录：直接写状态机，**不写任何索引键**——正是"主记录在、索引缺"的升级现场。
inline void seedLegacyObject(DistributedEngine &engine, const std::string &strObjectId,
                             const std::string &strChunkId, uint64_t u64Length, ObjectState eState) {
    using namespace sp::engine;
    ObjectRecord record;
    record.m_strObjectId = strObjectId;
    record.m_strTenant = "proj-cf";
    record.m_u64Size = u64Length;
    record.m_u32ChunkCount = 1;
    record.m_u64Version = 1;
    record.m_strSha256 = strChunkId;
    record.m_eState = eState;
    record.m_vChunks = {{0, strChunkId, u64Length}};
    record.i64CreatedAtMs = 1780002000000;
    static_cast<void>(metaStateForTest(engine)->putObject(record));
}

// 独立对象块引用记录 object/<obj>/chunk/<index>：装配中间阶段也存在，不要求对象记录。
inline void seedStandaloneChunkRef(DistributedEngine &engine, const std::string &strObjectId,
                                   uint32_t u32Index, const std::string &strChunkId, uint64_t u64Length) {
    using namespace sp::engine;
    static_cast<void>(metaStateForTest(engine)->putGeneric(
        MetaState::cfMeta(), keyObjectChunk(strObjectId, u32Index),
        sp::dumpJson({{"index", u32Index}, {"chunk_id", strChunkId}, {"length", u64Length}})));
}

inline bool objectChunkRefIndexPresent(DistributedEngine &engine, const std::string &strChunkId,
                                       const std::string &strObjectId, uint32_t u32Index) {
    using namespace sp::engine;
    return metaStateForTest(engine)
        ->getGeneric(MetaState::cfChunkRefs(),
                     keyChunkRefObject(strChunkId, strObjectId, u32Index))
        .has_value();
}

inline bool sessionChunkRefIndexPresent(DistributedEngine &engine, const std::string &strChunkId,
                                        const std::string &strProjectId, const std::string &strUploadId,
                                        uint32_t u32Index) {
    using namespace sp::engine;
    return metaStateForTest(engine)
        ->getGeneric(MetaState::cfChunkRefs(),
                     keyChunkRefSession(strChunkId, strProjectId, strUploadId, u32Index))
        .has_value();
}

// 驱动审计直到 v2 完成标记置位；返回轮数（0 = 轮数耗尽仍未完成）。
inline int drainChunkRefAuditV2(DistributedEngine &engine, int nLimit, int nMaxRounds) {
           for (int nRound = 1; nRound <= nMaxRounds; ++nRound) {
        static_cast<void>(auditChunkRefsForTest(engine, nLimit));
        if (chunkRefV2CompleteForTest(engine)) {
            return nRound;
        }
    }
    return 0;
}

// ==================== 「管理操作的在线化」（引擎侧）====================
//
// 覆盖：共用管理命令层（create_project/revoke_token/revoke_all_tokens/
// set_web_user_disabled/revoke_user_sessions/revoke_user_project + 三条复用业务封装）、
// adminop/ 去重、admin_audit/ 审计、权限复核、撤销水位（令牌/会话）、队列消费与
// 就绪门控。全部用例通过 applyCommandForTest 直接投喂命令（确定性、无网络）。

// 造一个管理员用户 + 一个在线浏览器会话，返回 (user_id, session_digest)。
// 直接投喂 create_web_user（admin=true）与 create_web_session，模拟"首管引导 + 登录"。
inline std::pair<std::string, std::string> seedAdminAndSession(DistributedEngine &engine,
                                                               const std::string &strUserId,
                                                               const std::string &strUsername,
                                                               int64_t i64CreatedAtMs,
                                                               int64_t i64ExpiresAtMs) {
    (void)applyCommandForTest(engine, cmd::encodeCreateWebUser(
        strUserId, strUsername, strUsername, "unused-hash", strUsername, i64CreatedAtMs,
        /*bAdmin=*/true));
    const std::string strDigest = sp::sha256Hex("ws-" + strUserId);
    (void)applyCommandForTest(engine, cmd::encodeCreateWebSession(
        strDigest, strUserId, "", "browser", "metadata,transfer", i64CreatedAtMs,
        i64ExpiresAtMs, sp::sha256Hex("csrf-" + strUserId)));
    return {strUserId, strDigest};
}

inline cmd::AdminEnvelope onlineEnv(const std::string &strAdminOpId, const std::string &strOperator,
                                    const std::string &strSessionDigest, int64_t i64NowMs) {
    cmd::AdminEnvelope env;
    env.m_strAdminOpId = strAdminOpId;
    env.m_strOperatorUserId = strOperator;
    env.m_strSessionDigest = strSessionDigest;
    env.m_strSource = cmd::kAdminSourceOnline;
    env.m_i64NowMs = i64NowMs;
    return env;
}

// ---- §5.9.4 遗留：adminop/ 与 admin_audit/ 的保留期回收 ----
//
// adminop/ 是幂等去重记录：同键同指纹回放要跳过、异指纹 409，并且它进快照。初版刻意
// 不自动过期（重放可能在任何时刻发生），所以回收判据必须**可证明**：这里把它绑定在
// Raft 日志压缩边界上——记录携带 apply_index，只有 apply_index + 安全余量 <= 当前快照
// lastIncludedIndex（日志中 <= 该索引的条目已被压缩、不可能再作为日志条目重放）才允许删。
// 时间不参与判定：下面的用例里记录再旧，只要边界没越过就一条都不删。

using namespace sp::engine;

inline cmd::AdminEnvelope reclaimOfflineEnv(const std::string &strAdminOpId, int64_t i64NowMs) {
           cmd::AdminEnvelope env;
    env.m_strAdminOpId = strAdminOpId;
    env.m_strOperatorUserId = "offline-queue";
    env.m_strSource = cmd::kAdminSourceOfflineQueue;
    env.m_i64NowMs = i64NowMs;
    return env;
}

inline uint64_t reclaimApplyIndexOf(DistributedEngine &engine, const std::string &strAdminOpId) {
           const auto optRecord = adminOpForTest(engine, strAdminOpId);
    if (!optRecord.has_value()) {
        return 0;
    }
    return sp::parseJsonStrict(*optRecord, "adminop").value("apply_index", uint64_t{0});
}

// 回收留痕（独立族 admin_reclaim/<kind>/）：按索引升序返回记录内容。
inline std::vector<sp::Json> reclaimTrailOf(DistributedEngine &engine, const std::string &strKind) {
           std::vector<sp::Json> vOut;
    const std::string strPrefix = std::string(kPrefixAdminReclaim) + strKind + "/";
    for (const auto &entry :
         metaStateForTest(engine)->scanGenericWithKeys(MetaState::cfMeta(), strPrefix)) {
        vOut.push_back(sp::parseJsonStrict(entry.m_strValue, "admin_reclaim"));
    }
    return vOut;
}

// 读一个计数器的当前值（Prometheus 文本样本行 "name value"）：不存在按 0 计。
// 进程内指标是全局单例、跨用例累积，因此断言一律比较"前后差值"，不比较绝对值。
inline int64_t reclaimMetricValue(const std::string &strName) {
           const std::string strText = sp::Metrics::instance().render();
    const std::string strNeedle = strName + " ";
    size_t nPos = 0;
    while ((nPos = strText.find(strNeedle, nPos)) != std::string::npos) {
        // 跳过 "# TYPE <name> gauge" 类型行：只有样本行后面才是数值。
        const size_t nStart = nPos + strNeedle.size();
        const size_t nEnd = strText.find('\n', nStart);
        const std::string strValue = strText.substr(nStart, nEnd - nStart);
        try {
            return std::stoll(strValue);
        } catch (const std::exception &) {
            if (nEnd == std::string::npos) {
                break;
            }
            nPos = nEnd;
        }
    }
    return 0;
}

inline size_t reclaimRecordCount(DistributedEngine &engine) {
           return metaStateForTest(engine)
               ->scanGenericWithKeys(MetaState::cfMeta(), kPrefixAdminOp)
               .size();
}

inline int64_t reclaimEpochMsNow() {
           return std::chrono::duration_cast<std::chrono::milliseconds>(
                      std::chrono::system_clock::now().time_since_epoch())
               .count();
}

// 运维闸门（ADMIN_RETENTION_ENABLED）的测试开关：默认关闭时不得提交任何回收命令。
inline void setAdminRetentionEnabledForTest(bool bEnabled) {
           if (bEnabled) {
        setenv("ADMIN_RETENTION_ENABLED", "1", 1);
    } else {
        unsetenv("ADMIN_RETENTION_ENABLED");
    }
}

// ============================================================================
// format:3 文件式快照的格式与存储（2026-10-14 裁决，不含分块 RPC 传输）。
// ============================================================================

// 读一个 CF 的全部键值（用于逐 CF 比对源与恢复目标）。
inline std::vector<std::pair<std::string, std::string>> readCfForTest(MetaState &state,
                                                                      const std::string &strCf) {
    std::vector<std::pair<std::string, std::string>> vOut;
    for (const auto &entry : state.scanGenericWithKeys(strCf, std::string())) {
        vOut.emplace_back(entry.m_strKey, entry.m_strValue);
    }
    return vOut;
}

// 六 CF 键值集合一致（源 vs 恢复目标）。返回不一致的 CF 名（空 = 全一致）。
inline std::string compareAllCfsForTest(MetaState &src, MetaState &dst) {
           const std::vector<std::string> vCfs = {MetaState::cfMeta(), MetaState::cfChunks(),
                                           MetaState::cfTasks(), MetaState::cfIdempotency(),
                                           MetaState::cfChunkRefs(), "placement"};
    for (const std::string &strCf : vCfs) {
        if (readCfForTest(src, strCf) != readCfForTest(dst, strCf)) {
            return strCf;
        }
    }
    return std::string();
}

// 读一个文件为字节串（篡改用例用）。
inline std::string readFileBytesForTest(const std::string &strPath) {
           std::ifstream inStream(strPath, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(inStream)),
                       std::istreambuf_iterator<char>());
}

// 写一个文件为字节串（篡改用例用）。
inline void writeFileBytesForTest(const std::string &strPath, const std::string &strBytes) {
           std::ofstream outStream(strPath, std::ios::binary | std::ios::trunc);
    outStream.write(strBytes.data(), static_cast<std::streamsize>(strBytes.size()));
    outStream.flush();
}

// 构造一个"六 CF 全有数据"的源状态机，供往返/篡改用例复用。调用方持有 outState
//（MetaState 不可拷贝/赋值，故由调用方在外部构造）。
inline void seedSnapshotSourceContentsForTest(MetaState &outState) {
           outState.putGeneric(MetaState::cfMeta(), "k1", "v1");
    outState.putGeneric(MetaState::cfMeta(), "chunkgen/xx",
                        sp::dumpJson({{"generation", 4}, {"last_index", 2}, {"max_gc", 1}}));
    outState.putGeneric(MetaState::cfMeta(), keyMaxCommandVersion(),
                        sp::dumpJson({{"max_command_version", 2}}));
    outState.putGeneric(MetaState::cfChunks(), keyChunk("chunk-a"), "chunk-value-a");
    outState.putGeneric(MetaState::cfChunks(), "chunkgc/chunk-a", "tombstone-a");
    outState.putGeneric(MetaState::cfTasks(), keyTask("task-a"), "task-value-a");
    outState.putGeneric(MetaState::cfIdempotency(), keyIdempotency("t1", "k/1"), "idem-1");
    outState.putGeneric(MetaState::cfChunkRefs(), keyChunkRefObject("chunk-a", "obj-a", 0),
                        sp::dumpJson({{"owner_kind", "o"}, {"owner_id", "obj-a"}}));
    outState.setCommitIndex(7);
    outState.setTerm(3);
}

// ============================================================================
// 分块 RPC 传输与能力门控（2026-10-14 裁决）。
// ============================================================================

// 把一段 format:3 文件字节按固定块大小切成 SnapshotChunkMessage 序列（模拟发送线程）。
inline std::vector<sp::engine::SnapshotChunkMessage> makeChunkMessagesForTest(
           const std::string &strBytes, const sp::engine::SnapshotFileDescriptor &desc,
           uint64_t u64ChunkBytes, const std::string &strLeaderId, uint64_t u64Term) {
    std::vector<sp::engine::SnapshotChunkMessage> vMsgs;
    uint64_t u64Offset = 0;
    while (u64Offset < strBytes.size()) {
        const uint64_t u64Len =
            std::min<uint64_t>(u64ChunkBytes, strBytes.size() - u64Offset);
        sp::engine::SnapshotChunkMessage msg;
        msg.m_strLeaderId = strLeaderId;
        msg.m_u64Term = u64Term;
        msg.m_u64SnapshotIndex = desc.m_u64Index;
        msg.m_u64SnapshotTerm = desc.m_u64Term;
        msg.m_u64TotalSize = strBytes.size();
        msg.m_strTotalSha256 = desc.m_strSha256;
        msg.m_u64Offset = u64Offset;
        msg.m_u32Format = static_cast<uint32_t>(sp::engine::kSnapshotFormat);
        msg.m_strChunkData = strBytes.substr(u64Offset, u64Len);
        u64Offset += u64Len;
        msg.m_bDone = u64Offset >= strBytes.size();
        vMsgs.push_back(std::move(msg));
    }
    return vMsgs;
}

// 造一个可被分块接收的源：导出 format:3 文件字节并返回描述符。
inline std::string exportV3BytesForTest(const fs::path &pathSrc,
                                        sp::engine::SnapshotFileDescriptor *pDesc) {
    fs::remove_all(pathSrc);
    sp::engine::MetaState src(makeEngineConfig(pathSrc), "src");
    src.open();
    seedSnapshotSourceContentsForTest(src);
    src.setCommitIndex(7);
    src.setTerm(3);
    const bool bOk = src.exportSnapshotFile(7, 3, pDesc);
    check(bOk, "分块：导出源 format:3 文件");
    src.close();
    return readFileBytesForTest(pDesc->m_strPath);
}

// 构造一个带文件式安装回调的接收端 RaftNode（回调落在 outState 上）。调用方持有 outState。
inline std::unique_ptr<sp::engine::RaftNode> makeReceiverNodeForTest(sp::Config config,
                                                                     sp::engine::MetaState &outState) {
    auto upNode = std::make_unique<sp::engine::RaftNode>(
        config, config.m_strNodeId, nullptr,
        [](uint64_t, const std::string &) { return std::string("{}"); },
        [&outState]() { return outState.snapshotJson(); },
        [&outState](const std::string &strJson) { return outState.restoreSnapshotJson(strJson); },
        [&outState](uint64_t u64Index, uint64_t u64Term) {
            return outState.beginSnapshotExport(u64Index, u64Term);
        },
        [&outState](const std::shared_ptr<sp::engine::SnapshotExportHandle> &handle,
                    sp::engine::SnapshotFileDescriptor *pDesc) {
            return outState.finishSnapshotExport(handle, pDesc);
        },
        [&outState](const sp::engine::SnapshotFileDescriptor &desc, uint64_t u64Index,
                    uint64_t u64Term) {
            return outState.restoreSnapshotFile(desc, u64Index, u64Term);
        },
        [&outState](const std::string &strKeep) {
            return outState.cleanupOrphanSnapshotFiles(strKeep);
        });
    upNode->setPeers({config.m_strNodeId});
    // 与引擎装配一致：注入不可变快照文件的引用登记表（§5.2 在线回收）。
    upNode->setSnapshotFileRegistry(&outState.snapshotFileRegistry());
    return upNode;
}

// ============================================================================
// §5.2（R10）：v3 历史快照文件的在线回收。
//
// 判据（§4 矩阵 R10 行）：连续产生三代文件快照，修复前三个文件在运行中均被保留；
// 修复后必须在**不重启**的前提下收敛到"最新一代 + 仍有引用者"。
// ============================================================================

// 快照目录内的不可变快照文件（.sp3），按路径排序。
inline std::vector<std::string> listSnapshotFilesForTest(const fs::path &pathDir) {
           std::vector<std::string> vOut;
    std::error_code resEc;
    if (!fs::is_directory(pathDir, resEc)) {
        return vOut;
    }
    for (const auto &entry : fs::directory_iterator(pathDir, resEc)) {
        if (!entry.is_regular_file(resEc)) {
            continue;
        }
        if (entry.path().extension() != ".sp3") {
            continue;
        }
        vOut.push_back(entry.path().string());
    }
    std::sort(vOut.begin(), vOut.end());
    return vOut;
}

inline int64_t reclaimNowMsForTest() {
           return std::chrono::duration_cast<std::chrono::milliseconds>(
                      std::chrono::steady_clock::now().time_since_epoch())
               .count();
}

// 发一条命令并等它被提交/施加，返回施加后的已应用索引。
inline uint64_t advanceAppliedForTest(sp::engine::RaftNode &node, const std::string &strOp,
                                      uint64_t u64From) {
    (void)node.propose("{\"op\":\"" + strOp + "\"}");
    for (int nWaited = 0; nWaited < 600 && node.appliedIndex() <= u64From; nWaited += 5) {
        node.tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return node.appliedIndex();
}

// ---- B5-6.3-02：校验缓存键（期望 SHA/长度/代际）与验证前后身份一致 ----

// 把文件 mtime 往后拨（utimensat 同时更新 ctime）：内容不变、inode 不变，只有身份
// 时间戳变化——用于确定性构造"验证前后身份不一致"（§4.1 要求重试一次）。
inline void bumpFileMtimeForTest(const fs::path &pathFile, int64_t i64AddSeconds) {
           struct stat resStat {};
    if (::stat(pathFile.c_str(), &resStat) != 0) {
        return;
    }
    struct timespec arrTimes[2];
    arrTimes[0] = resStat.st_atim;
    arrTimes[1] = resStat.st_mtim;
    arrTimes[1].tv_sec += i64AddSeconds;
    (void)::utimensat(AT_FDCWD, pathFile.c_str(), arrTimes, 0);
}

inline ChunkVerifyRequest verifyRequestForTest(ChunkStore &store, const std::string &strChunkId,
                                               uint64_t u64ExpectedLength) {
    ChunkVerifyRequest request;
    request.m_strChunkId = strChunkId;
    request.m_strExpectedSha256 = strChunkId;
    request.m_u64ExpectedLength = u64ExpectedLength;
    request.m_u64Generation = store.readChunkTag(strChunkId).value_or(0);
    request.m_pCache = &store.verifyCache();
    return request;
}

// ---- B5-6.3-06 / B5-6.5-01：common 层共用 WriteBudget 与错误码分类 ----

// 当前盘上"到 MIN_FREE_RATIO 为止还能承诺多少字节"（测试用来构造确定性的容量边界：
// 不实际写盘，只做预约）。
// 安全取响应错误码：没有 error 字段时返回空串（判别性检查里响应可能不是错误结构）。
inline std::string errorCodeForTest(const sp::engine::EngineResult &res) {
           if (!res.m_jsBody.is_object() || !res.m_jsBody.contains("error") ||
               !res.m_jsBody["error"].is_object()) {
        return {};
    }
    return res.m_jsBody["error"].value("code", std::string());
}

inline uint64_t budgetAllowanceForTest(const sp::Config &config) {
           const sp::SpaceInfo info = sp::spaceInfo(config.m_pathRoot);
    const double dThreshold =
        static_cast<double>(info.m_u64Capacity) * config.m_dMinFreeRatio;
    const uint64_t u64Threshold = static_cast<uint64_t>(dThreshold);
    return info.m_u64Available > u64Threshold ? info.m_u64Available - u64Threshold : 0;
}

// 从"当前时刻"的可用空间算出：预约这么多字节后恰好只剩 u64Headroom（阈值之上）。
// 必须在预约前立刻取，因为同进程的引擎写盘会让可用空间继续下降。
inline uint64_t budgetDemandLeavingForTest(const sp::Config &config, uint64_t u64Headroom) {
           const uint64_t u64Allowance = budgetAllowanceForTest(config);
    return u64Allowance > u64Headroom ? u64Allowance - u64Headroom : 0;
}

// ---- B5-6.3-04：putPart 直接对调用方缓冲取摘要，不构造等长副本 ----

// 进程**当前**虚拟内存（VmSize，KiB→字节）；读不到返回 0。
// 用 VmSize 而不是 VmPeak：VmPeak 是进程启动以来的高水位，同进程其它用例可能早已把
// 它抬高，128 MiB 的临时副本会被"淹没"；活值才能在哈希时刻直接量出增量。
inline uint64_t liveVirtualBytesForTest() {
           std::ifstream inStatus("/proc/self/status");
    std::string strLine;
    while (std::getline(inStatus, strLine)) {
        if (strLine.rfind("VmSize:", 0) != 0) {
            continue;
        }
        const char *szValue = strLine.c_str() + 7;
        while (*szValue == ' ' || *szValue == '\t') {
            ++szValue;
        }
        return static_cast<uint64_t>(std::strtoull(szValue, nullptr, 10)) * 1024;
    }
    return 0;
}

using namespace sp::engine;

// Blob 回收结构化结果（§4.1）：取 apply 结果的 response 对象。
inline sp::Json blobGcOutcome(const std::string &strResult) {
           return sp::parseJsonStrict(strResult, "blob gc result").value("response", sp::Json::object());
}

// 版本记录 JSON（墓碑/草稿，可声明是否引用目标 Blob）。
inline std::string blobGcVersionJson(const std::string &strPkg, const std::string &strBlobId,
                                     const std::string &strState, bool bRefersBlob,
                                     const std::string &strDeletedAt = std::string(),
                                     uint64_t u64ExpectedParent = 0, uint64_t u64Version = 1) {
    sp::Json jsEntries = sp::Json::array();
    if (bRefersBlob) {
        jsEntries.push_back(sp::Json{{"path", "raw/shared.bin"},
                                     {"role", "raw"},
                                     {"blob_id", strBlobId}});
    }
    sp::Json js = {{"package_id", strPkg},
                   {"version", u64Version},
                   {"state", strState},
                   {"expected_parent_version", u64ExpectedParent},
                   {"created_at", "2020-01-01T00:00:00Z"},
                   {"manifest_digest", "digest-" + strPkg},
                   {"manifest", {{"metadata", sp::Json::object()}, {"entries", jsEntries}}}};
    if (!strDeletedAt.empty()) {
        js["deleted_at"] = strDeletedAt;
    }
    return sp::dumpJson(js);
}

// ==================：管理结果、去重和审计原子落盘（§9）==================
//
// 缺陷：确定性业务判断（not_found / invalid_state / cannot_disable_last_admin …）此前用
// 提前 return applyResult(false, ...) 的方式返回，于是这些"首结果"既没有 adminop/<id>
// 首结果缓存、也没有 admin_audit/<id> 审计——同键重试会再判一次业务（前置条件被修好后甚至
// 转成成功），"每个首结果只有一条审计"与"失败不施加业务写入"两条不变量因此都无法成立。
//
// 本组用例逐条钉住 §9 的判据：
//   ① 确定性失败也写首结果缓存与审计，且只写一条；
//   ② 先失败 → 修复前置条件 → 同键重试仍返回**首失败**（失败缓存不因目标后来创建而改变）；
//   ③ 业务条件修正后必须换新 admin_op_id 才生效；同键异指纹仍是 409 且不改写首结果；
//   ④ 当前操作者鉴权先于缓存读取（会话被撤销/操作者被禁用后重放被拒，不返回旧缓存）；
//   ⑤ 业务参数校验失败（invalid_request）同样落首结果与审计；操作者认证失败仍是边界
//      （未通过 verifyAdminOperator 就没有信封，属于入口拒绝，不写任何 adminop/audit）；
//   ⑥ 复制边界（feature/admin_result_v1）之前的失败保持历史行为，之后才落盘；
//   ⑦ 整批落盘失败时不部分提交，且结果带 storage_failure（不冒充可缓存的业务失败）。
//
// 判别性：把任一分支的失败判断改回提前 return applyResult(...) → 对应的"首结果/审计已落盘"
// 与"同键重试仍返回首失败"断言失败；把 verifyAdminOperator 挪到去重读取之后 → ④ 失败；
// 去掉边界门控（无条件下行）→ ⑥ 的"边界前不落盘"断言失败。

// §9 第 8 条：复制边界键与值布局。用例直接写该键作为"边界已建立"的前置条件，因此它同时
// 钉住键名与 enabled 语义——实现若换了键名或读别的标记，门控不会打开，"确定性失败也落盘
// 首结果"的断言立即失败。
constexpr char kAdminResultFeatureKeyForTest[] = "feature/admin_result_v1";

inline bool seedAdminResultBoundaryForTest(sp::engine::DistributedEngine &engine, int64_t i64NowMs) {
           return sp::engine::metaStateForTest(engine)->putGeneric(
               sp::engine::MetaState::cfMeta(), kAdminResultFeatureKeyForTest,
               sp::dumpJson({{"enabled", true},
                      {"activated_at_ms", i64NowMs},
                      {"prior_failures_recorded", false}}));
}

// admin_audit/ 家族的条目数：每个首结果只能产生**一条**审计，重放不得新增或改写。
inline int64_t adminAuditCountForTest(sp::engine::DistributedEngine &engine) {
           return static_cast<int64_t>(
               sp::engine::metaStateForTest(engine)
                   ->scanGeneric(sp::engine::MetaState::cfMeta(), sp::engine::kPrefixAdminAudit)
                   .size());
}

// ==================== 「根据当前取消标记裁决失败终态」====================
//
// 基线（修复前）：apply 只按命令携带的 state 落盘，终态由 Leader 预读时的
// cancel_requested 决定命令内容。因此"取消已提交、随后一条基于更早快照的 fail 或回收
// 命令"会把任务记成 FAILED、甚至重新排队给下一个 Worker——与停止语义（停止请求之后的
// 终态是 CANCELED）矛盾，而且同一份日志在不同时刻/不同 Leader 上会得到不同结果。
//
// 判据（§9）：conversion_cancel_resolution 启用后，终态由**当前记录的 cancel_requested**
// 裁决：(1) RUNNING→FAILED 实际写 CANCELED、清空失败 error、保留完成时间；(2) 租约回收
// 在租约 CAS / 时间检查通过后不得把已请求取消的任务重新排队，而是推进 CANCELED；(3) 原有
// worker 归属、租约与结果包校验一律**先执行**，不因改写为 CANCELED 而绕过；(4) 响应与指标
// 按 apply 的实际终态分类（不用 Leader 预读的快照）。启用边界之前的日志仍按旧语义重放。

// 启用 / 停用命令的 wire 形态（op 名 + 显式 cv=3）。用字面量而不是编码器，使本组回归在
// "只撤销状态机判据"的判别性检查里仍能编译并失败，同时把 op 名与命令版本一起钉住。
constexpr char kEnableCancelResolution[] =
    R"({"cv":3,"enabled":true,"op":"enable_conversion_cancel_resolution"})";

constexpr char kDisableCancelResolution[] =
    R"({"cv":3,"enabled":false,"op":"enable_conversion_cancel_resolution"})";

// 功能标记的落盘位置（§3.1 第 3 条）：meta CF 的 feature/conversion_cancel_resolution，
// 键缺失 = 未启用，随 v2/v3 快照原样迁移（不新增 CF、不改快照格式）。
constexpr char kCancelResolutionFeature[] ="feature/conversion_cancel_resolution";

// 直接读标记原值：既验证"键缺失 = 未启用"，也不依赖被测 accessor（判据本身要能失败）。
inline bool cancelResolutionFlag(MetaState &state) {
           const auto optRaw = state.getGeneric(MetaState::cfMeta(), kCancelResolutionFeature);
    if (!optRaw.has_value()) {
        return false;
    }
    try {
        return sp::parseJsonStrict(*optRaw, "cancel flag").value("enabled", false);
    } catch (const std::exception &) {
        return false;
    }
}

inline bool cancelResolutionFlag(DistributedEngine &engine) {
           return cancelResolutionFlag(*metaStateForTest(engine));
}

// 指标计数器（render() 的 "name value" 行；缺行按 0）。用增量断言，避免与同进程其它
// 用例的计数互相干扰。
inline int64_t metricCounter(const std::string &strName) {
           const std::string strText = sp::Metrics::instance().render();
    const std::string strPrefix = strName + " ";
    size_t nPos = 0;
    while ((nPos = strText.find(strPrefix, nPos)) != std::string::npos) {
        if (nPos == 0 || strText[nPos - 1] == '\n') {
            return std::strtoll(strText.c_str() + nPos + strPrefix.size(), nullptr, 10);
        }
        nPos += strPrefix.size();
    }
    return 0;
}

inline sp::Json applied(const std::string &strResult) {
           return sp::parseJsonStrict(strResult, "apply result");
}

inline sp::Json responseOf(const std::string &strResult) {
           return applied(strResult).value("response", sp::Json::object());
}

// 转换任务主记录（直接投喂 put_conversion，不依赖包/版本现场）。
inline std::string conversionRecordJson(const std::string &strProject, const std::string &strTaskId,
                                        const std::string &strState, const std::string &strWorker,
                                        bool bCancelRequested, int64_t i64LeaseMs, int nProgress) {
    sp::Json js = {{"task_id", strTaskId},
                   {"project_id", strProject},
                   {"state", strState},
                   {"worker_id", strWorker},
                   {"lease_expires_ms", i64LeaseMs},
                   {"attempts", 1},
                   {"progress", nProgress}};
    if (bCancelRequested) {
        js["cancel_requested"] = true;
    }
    return sp::dumpJson(js);
}

// 流转命令（旧格式：不带 recovery/CAS/now_ms 时与升级前日志逐字节同形）。
inline std::string transitionCommand(const std::string &strProject, const std::string &strTaskId,
                                     const std::string &strState, const std::string &strWorker,
                                     const char *pszError = nullptr,
                                     const std::string &strCompletedAt = std::string(),
                                     bool bRecovery = false, int64_t i64ExpectedLeaseMs = -1,
                                     const std::string &strExpectedWorkerId = std::string(),
                                     int64_t i64NowMs = -1) {
    sp::Json jsNext = {{"task_id", strTaskId},
                       {"project_id", strProject},
                       {"state", strState},
                       {"worker_id", strWorker}};
    if (pszError != nullptr) {
        jsNext["error"] = pszError;
    }
    if (!strCompletedAt.empty()) {
        jsNext["completed_at"] = strCompletedAt;
    }
    return cmd::encodeTransitionConversion(strProject, strTaskId, sp::dumpJson(jsNext), bRecovery,
                                           i64ExpectedLeaseMs, strExpectedWorkerId, i64NowMs);
}

// ---- 「存量数据处置」情况 D：repair-snapshot ----

// 目录只读清单（相对路径 → 内容 sha256；目录记空串）：断言"拒绝/dry-run 不改动现场"。
inline std::map<std::string, std::string> snapshotRepairInventory(const fs::path &pathDir) {
           std::map<std::string, std::string> mapOut;
    if (!fs::is_directory(pathDir)) {
        return mapOut;
    }
    for (const auto &entry : fs::recursive_directory_iterator(pathDir)) {
        const std::string strRelative = fs::relative(entry.path(), pathDir).string();
        if (entry.is_directory()) {
            mapOut[strRelative] = std::string();
            continue;
        }
        std::ifstream inStream(entry.path(), std::ios::binary);
        const std::string strBytes((std::istreambuf_iterator<char>(inStream)),
                                   std::istreambuf_iterator<char>());
        mapOut[strRelative] = sp::sha256Hex(strBytes);
    }
    return mapOut;
}

// 复现根因（测试侧）：旧 snapshotJson 把原始 RocksDB 键直接当 JSON 对象的键，
// dumpJson 用 error_handler_t::replace 把 >=0x80 的字节替换成 U+FFFD——两个不同的原始键
// 因此可能序列化成**同一段键文本**（文本里同名键出现两次，nlohmann 对象持有两个不同的
// 原始键）。生产路径已不再这样导出（v2 一律 base64），所以只有测试需要重建这份文本。
inline std::string legacySnapshotBody(const std::vector<std::pair<std::string, std::string>> &vEntries,
                                     uint64_t u64CommitIndex, uint64_t u64Term) {
    sp::Json jsMeta = sp::Json::object();
    for (const auto &[strKey, strValue] : vEntries) {
        jsMeta[strKey] = strValue;
    }
    sp::Json jsData = sp::Json::object();
    jsData["meta"] = jsMeta;
    return sp::dumpJson({{"commit_index", u64CommitIndex}, {"term", u64Term}, {"data", jsData}});
}

// 与 dumpJson(error_handler_t::replace) 同一替换规则：每个 >=0x80 的字节 → U+FFFD。
inline std::string polluteKeyBytes(const std::string &strKey) {
           std::string strOut;
    for (const char chByte : strKey) {
        if (static_cast<unsigned char>(chByte) >= 0x80U) {
            strOut += "\xEF\xBF\xBD";
        } else {
            strOut.push_back(chByte);
        }
    }
    return strOut;
}

inline size_t countOccurrences(const std::string &strText, const std::string &strNeedle) {
           size_t nCount = 0;
    size_t nAt = strText.find(strNeedle);
    while (nAt != std::string::npos) {
        ++nCount;
        nAt = strText.find(strNeedle, nAt + strNeedle.size());
    }
    return nCount;
}

// ============================================================================
// B4-R08 §10.1「离线管理队列的消费规则、blocked 诊断与 readiness」。
//
// 队列项落在本节点 Raft 库（admin_queue/<seq>）；诊断/归档族（admin_queue_status/<seq>、
// admin_queue_archive/<seq>）与之**同库**：不写 MetaState、不复制、不随业务快照迁移。
// 测试因此用**自己的只读句柄**读键：这样"诊断布局/内容"用例在实现之前也能编译，并如实
// 报"键不存在"（基线失败证据）。调用方必须已 engine.stop()（RocksDB 实例锁）。
// ============================================================================

// 只读读本节点 Raft 库的一个键；库不可读/键不存在返回 nullopt。
inline std::optional<std::string> raftRawKeyForTest(const sp::Config &config, const std::string &strKey) {
           rocksdb::Options options;
    options.create_if_missing = false;
    options.atomic_flush = true;
    options.use_fsync = true;
    rocksdb::DB *pDb = nullptr;
    if (!rocksdb::DB::OpenForReadOnly(options, (config.m_pathRoot / "raft").string(), &pDb).ok()) {
        return std::nullopt;
    }
    std::unique_ptr<rocksdb::DB> upDb(pDb);
    std::string strValue;
    if (!upDb->Get(rocksdb::ReadOptions(), strKey, &strValue).ok()) {
        return std::nullopt;
    }
    return strValue;
}

// 只读列举本节点 Raft 库里某前缀下的（键, 值），按字典序——用于断言"原队列载荷逐字保留"。
inline std::vector<std::pair<std::string, std::string>> raftRawPrefixForTest(
           const sp::Config &config, const std::string &strPrefix) {
    std::vector<std::pair<std::string, std::string>> vOut;
    rocksdb::Options options;
    options.create_if_missing = false;
    options.atomic_flush = true;
    options.use_fsync = true;
    rocksdb::DB *pDb = nullptr;
    if (!rocksdb::DB::OpenForReadOnly(options, (config.m_pathRoot / "raft").string(), &pDb).ok()) {
        return vOut;
    }
    std::unique_ptr<rocksdb::DB> upDb(pDb);
    std::unique_ptr<rocksdb::Iterator> upIter(upDb->NewIterator(rocksdb::ReadOptions()));
    for (upIter->Seek(strPrefix); upIter->Valid(); upIter->Next()) {
        const rocksdb::Slice key = upIter->key();
        if (key.ToString().compare(0, strPrefix.size(), strPrefix) != 0) {
            break;
        }
        vOut.emplace_back(key.ToString(), upIter->value().ToString());
    }
    return vOut;
}

// 诊断 JSON（键不存在或不可解析返回 nullopt）。
inline std::optional<sp::Json> adminQueueStatusJsonForTest(const sp::Config &config, uint64_t u64Seq) {
           const auto optRaw = raftRawKeyForTest(config, "admin_queue_status/" + encodeUint64(u64Seq));
    if (!optRaw.has_value()) {
        return std::nullopt;
    }
    try {
        return sp::parseJsonStrict(*optRaw, "admin_queue_status");
    } catch (const std::exception &) {
        return std::nullopt;
    }
}

#endif  // SP_TESTS_SUPPORT_ENGINE_UNIT_FIXTURES_H
