/**
 * @file raftnode_replication.cpp
 * @brief Leader 侧的日志复制与快照发送：派发、合并、冲突回退、驱逐收尾。
 *
 * 约束：
 *   - 网络 I/O 一律在锁外；持 m_mtxRaft 时只组装参数、推进索引。
 *   - 每个 peer 一个发送线程，作业按 peer 覆盖式合并，只保留最新参数。
 *   - 作业带派发序号与领导代际；发 RPC 前与合并答复时都要复核，过期作业直接丢弃。
 *   - 冲突回退按方向单调应用：落在 prev 之前只降，大于 prev 只升。
 *   - nextIndex/matchIndex 只前进，取 max，不因迟到或更旧一轮的应答回退。
 *   - 同一 peer 同时最多一个在途快照任务；分块路径逐块核对任期与快照代次。
 */

#include "engine/raftnode_internal.h"

namespace sp {
namespace engine {

using namespace raftnode_internal;

void RaftNode::publishReplicationProgressLocked() {
    m_u64CommitIndexPublished.store(m_u64CommitIndex, std::memory_order_release);
    // 唤醒复制进度等待者：propose/readIndex 用短超时等待，丢一次通知只多等一个轮询间隔。
    // 通知不需要持 progress 锁。
    m_cvReplicationProgress.notify_all();
}

void RaftNode::dispatchReplication(bool bProgressed) {
    // 锁内组装每个 peer 最新的 AppendEntries 参数，锁外覆盖式入队。
    // 网络 I/O 一律在锁外。
    struct PeerRequest {
        std::string m_strPeer;
        AppendEntriesArgs m_args;
        bool m_bEviction = false;
        bool m_bNeedSnapshot = false;
        // 派发序号：随作业带到合并端；ReadIndex 只认屏障之后派发的作业。
        uint64_t m_u64Seq = 0;
    };
    std::vector<PeerRequest> vRequests;
    std::string strSnapshot;
    uint64_t u64SnapIndex = 0;
    uint64_t u64SnapTerm = 0;
    SnapshotFileDescriptor descFileSnapshot;
    bool bStoredV3Snapshot = false;
    uint64_t u64TermAtStart = 0;
    uint64_t u64EpochAtStart = 0;
    {
        TimedRaftLock lkGuard(m_mtxRaft, "replicate_dispatch");
        if (m_pRaftLog == nullptr || m_eRole != RaftRole::kLeader) {
            return;
        }
        // 派发节流：等待提交的调用方会高频调用本函数，没有新条目时不必重复组装
        // （一次 AppendEntries 最多 64 条 / 1MiB）。
        // 20ms 窗口同时保证冲突回退后的重试足够及时。
        constexpr int64_t kDispatchMinIntervalMs = 20;
        const int64_t i64NowMs = nowMs();
        const uint64_t u64LastIndexNow = m_pRaftLog->lastIndex();
        if (!bProgressed && u64LastIndexNow == m_u64LastDispatchedLastIndex &&
            i64NowMs - m_i64LastDispatchMs < kDispatchMinIntervalMs) {
            return;
        }
        m_i64LastDispatchMs = i64NowMs;
        m_u64LastDispatchedLastIndex = u64LastIndexNow;
        u64TermAtStart = m_pRaftLog->currentTerm();
        u64EpochAtStart = m_u64LeaderEpoch;
        const uint64_t u64SnapshotIndex = m_pRaftLog->snapshotIndex();
        bool bAnySnapshot = false;
        for (const std::string &strPeer : replicationPeersLocked()) {
            if (strPeer == m_strNodeId) {
                continue;
            }
            // 该 peer 正在异步接收快照（§5.10）：本轮跳过，它正被快照覆盖。
            // 完成后工作线程把 nextIndex 跳到快照边界，下一轮自然恢复。
            if (m_setSnapshotInFlight.contains(strPeer)) {
                continue;
            }
            const uint64_t u64Next = m_mapNextIndex[strPeer];
            PeerRequest request;
            request.m_strPeer = strPeer;
            // nextIndex 已落进快照区间，发日志无从谈起：转快照追赶。
            if (u64Next <= u64SnapshotIndex && u64SnapshotIndex > 0) {
                request.m_bNeedSnapshot = true;
                bAnySnapshot = true;
                vRequests.push_back(std::move(request));
                continue;
            }
            const uint64_t u64PrevIndex = u64Next - 1;
            const auto optPrevTerm = m_pRaftLog->termAt(u64PrevIndex);
            request.m_args.m_u64Term = u64TermAtStart;
            request.m_args.m_strLeaderId = m_strNodeId;
            request.m_args.m_u64PrevLogIndex = u64PrevIndex;
            request.m_args.m_u64PrevLogTerm = optPrevTerm.value_or(0);
            request.m_args.m_u64LeaderCommit = m_u64CommitIndex;
            // 单批最多 64 条，并受累计载荷字节预算约束（与 100ms Raft 截止相容）。
            request.m_args.m_vEntries =
                m_pRaftLog->entriesFrom(u64Next, 64, kAppendEntriesByteBudget);
            // 序号在持 m_mtxRaft 时分配：领到该序号的作业必然在本次派发之后才可能
            // 发出 RPC，合并端因此能用序号证明请求晚于读取屏障。
            request.m_u64Seq = ++m_u64ReplicationSeq;
            vRequests.push_back(std::move(request));
        }
        // 驱逐窗口（§4.8/Q6）：被移除的投票成员只做最佳努力收尾复制，不进多数派。
        if (!m_mapEvictionPending.empty()) {
            expireEvictionTargetsLocked(nowMs());
            for (const auto &pairPending : m_mapEvictionPending) {
                const std::string &strPeer = pairPending.first;
                if (m_setSnapshotInFlight.contains(strPeer)) {
                    continue;
                }
                if (m_mapNextIndex[strPeer] == 0) {
                    m_mapNextIndex[strPeer] = 1;
                }
                const uint64_t u64Next = m_mapNextIndex[strPeer];
                PeerRequest request;
                request.m_strPeer = strPeer;
                request.m_bEviction = true;
                if (u64Next <= u64SnapshotIndex && u64SnapshotIndex > 0) {
                    request.m_bNeedSnapshot = true;
                    bAnySnapshot = true;
                    vRequests.push_back(std::move(request));
                    continue;
                }
                const uint64_t u64PrevIndex = u64Next - 1;
                const auto optPrevTerm = m_pRaftLog->termAt(u64PrevIndex);
                request.m_args.m_u64Term = u64TermAtStart;
                request.m_args.m_strLeaderId = m_strNodeId;
                request.m_args.m_u64PrevLogIndex = u64PrevIndex;
                request.m_args.m_u64PrevLogTerm = optPrevTerm.value_or(0);
                request.m_args.m_u64LeaderCommit = m_u64CommitIndex;
                request.m_args.m_vEntries =
                    m_pRaftLog->entriesFrom(u64Next, 64, kAppendEntriesByteBudget);
                request.m_u64Seq = ++m_u64ReplicationSeq;
                vRequests.push_back(std::move(request));
            }
        }
        // 有对端需要快照时，在同一锁内成组捕获快照来源。已有 format:3 描述符优先；
        // 只有没有描述符时才读取旧内联正文。绝不把描述符“转换/发明”成内联快照。
        if (bAnySnapshot) {
            u64SnapIndex = m_pRaftLog->snapshotIndex();
            u64SnapTerm = m_pRaftLog->snapshotTerm();
            if (const auto optRecord = m_pRaftLog->loadSnapshotFile();
                optRecord.has_value() && !optRecord->m_desc.m_strPath.empty() &&
                optRecord->m_desc.m_u64Index == u64SnapIndex &&
                optRecord->m_desc.m_u64Term == u64SnapTerm) {
                descFileSnapshot = optRecord->m_desc;
                bStoredV3Snapshot = true;
            } else {
                const auto optSnapshot = m_pRaftLog->loadSnapshot();
                if (optSnapshot.has_value()) {
                    strSnapshot = *optSnapshot;
                }
            }
        }
        // 快照追赶异步入队：同一 peer 同时最多一个在途任务。
        for (PeerRequest &request : vRequests) {
            if (!request.m_bNeedSnapshot) {
                continue;
            }
            if (m_setSnapshotInFlight.contains(request.m_strPeer)) {
                continue;
            }
            // 已有 v3 描述符没有内联正文：只发给该目标明确确认支持 v3 的节点；
            // 其它目标（未升级/未知）不得收到 v3，也绝不为此发明内联快照。
            const bool bChunked = bStoredV3Snapshot &&
                                  snapshotV3SendableToPeerLocked(request.m_strPeer);
            if (bStoredV3Snapshot && !bChunked) {
                continue;
            }
            if (!bStoredV3Snapshot && strSnapshot.empty()) {
                continue;
            }
            m_setSnapshotInFlight.insert(request.m_strPeer);
            enqueueSnapshotSendLocked(request.m_strPeer, u64TermAtStart, u64EpochAtStart,
                                      u64SnapIndex, u64SnapTerm, bChunked, descFileSnapshot,
                                      bStoredV3Snapshot ? std::string() : strSnapshot);
        }
    }
    // 锁外覆盖式入队：每 peer 只保留最新参数，被覆盖的旧参数已被新状态取代。
    for (PeerRequest &request : vRequests) {
        if (request.m_bNeedSnapshot) {
            continue;  // 快照已在锁内入队
        }
        enqueueReplicationJob(request.m_strPeer, u64TermAtStart, u64EpochAtStart,
                              std::move(request.m_args), request.m_bEviction,
                              request.m_u64Seq);
    }
}

void RaftNode::startSnapshotWorker() {
    // 专用工作线程：快照发送是长阻塞 RPC（截止 60s）。
    // 它不能占住 tick/propose/readIndex，也不能让其它 peer 的心跳等它（§5.10）。
    m_bSnapshotWorkerRunning.store(true);
    m_threadSnapshotWorker = std::thread([this] { snapshotWorkerLoop(); });
}

void RaftNode::stopSnapshotWorker() {
    if (!m_bSnapshotWorkerRunning.exchange(false)) {
        return;
    }
    {
        std::lock_guard<std::mutex> lkGuard(m_mtxSnapshotQueue);
        m_dequeSnapshotJobs.clear();
    }
    m_cvSnapshotQueue.notify_all();
    if (m_threadSnapshotWorker.joinable()) {
        m_threadSnapshotWorker.join();
    }
    // dispatcher 已停止，不会再有新任务入表；这里等在途发送线程结束。
    // 各线程受 transport 60s 截止约束，停机上界与旧实现一致；join 不持队列锁。
    std::vector<std::shared_ptr<SnapshotSendTask>> vTasks;
    {
        std::lock_guard<std::mutex> lkGuard(m_mtxSnapshotQueue);
        vTasks.swap(m_vSnapshotSenderTasks);
        Metrics::instance().setGauge("sp_raft_snapshot_send_active", 0);
    }
    for (const auto &spTask : vTasks) {
        if (spTask->m_thread.joinable()) {
            spTask->m_thread.join();
        }
    }
}

void RaftNode::startReplicationWorkers() {
    // 发送线程按 peer 惰性创建（见 replicationSenderFor），这里只置运行标志。
    // 三节点场景启动时 m_vPeers 还没从 conf 恢复，提前建线程会对着空 peer 集空转。
    m_bReplicationWorkersRunning.store(true);
}

void RaftNode::stopReplicationWorkers() {
    if (!m_bReplicationWorkersRunning.exchange(false)) {
        return;
    }
    std::map<std::string, std::shared_ptr<ReplicationSender>> mapSenders;
    {
        std::lock_guard<std::mutex> lkSenders(m_mtxReplicationSenders);
        mapSenders.swap(m_mapReplicationSenders);
    }
    for (auto &pairSender : mapSenders) {
        const std::shared_ptr<ReplicationSender> &spSender = pairSender.second;
        {
            std::lock_guard<std::mutex> lkSender(spSender->m_mtx);
            spSender->m_bRunning = false;
            spSender->m_dequeJobs.clear();
        }
        spSender->m_cv.notify_all();
    }
    for (auto &pairSender : mapSenders) {
        if (pairSender.second->m_thread.joinable()) {
            pairSender.second->m_thread.join();
        }
    }
}

std::shared_ptr<RaftNode::ReplicationSender> RaftNode::replicationSenderFor(
    const std::string &strPeer) {
    std::lock_guard<std::mutex> lkSenders(m_mtxReplicationSenders);
    if (!m_bReplicationWorkersRunning.load()) {
        return nullptr;
    }
    const auto iterSender = m_mapReplicationSenders.find(strPeer);
    if (iterSender != m_mapReplicationSenders.end()) {
        return iterSender->second;
    }
    auto spSender = std::make_shared<ReplicationSender>();
    spSender->m_bRunning = true;
    spSender->m_thread = std::thread([this, spSender] { replicationWorkerLoop(spSender); });
    m_mapReplicationSenders[strPeer] = spSender;
    return spSender;
}

void RaftNode::enqueueReplicationJob(const std::string &strPeer, uint64_t u64Term,
                                     uint64_t u64LeaderEpoch, AppendEntriesArgs args,
                                     bool bEviction, uint64_t u64Seq) {
    std::shared_ptr<ReplicationSender> spSender = replicationSenderFor(strPeer);
    if (spSender == nullptr) {
        return;  // 停机窗口：不再投递
    }
    ReplicationJob job;
    job.m_u64Term = u64Term;
    job.m_u64LeaderEpoch = u64LeaderEpoch;
    job.m_u64Seq = u64Seq;
    job.m_strPeer = strPeer;
    job.m_args = std::move(args);
    job.m_bEviction = bEviction;
    {
        std::lock_guard<std::mutex> lkSender(spSender->m_mtx);
        if (job.m_u64Seq <= spSender->m_u64LatestQueuedSeq) {
            return;  // 锁外迟到的旧派发不得覆盖更新、甚至已经发出的参数
        }
        spSender->m_u64LatestQueuedSeq = job.m_u64Seq;
        // 覆盖式合并：同一 peer 只保留最新参数，旧参数已被更新的 nextIndex 取代。
        // 调用方不依赖单轮应答，覆盖不会造成调用方超时。
        spSender->m_dequeJobs.clear();
        spSender->m_dequeJobs.push_back(std::move(job));
    }
    spSender->m_cv.notify_one();
}

void RaftNode::replicationWorkerLoop(std::shared_ptr<ReplicationSender> spSender) {
    for (;;) {
        ReplicationJob job;
        {
            std::unique_lock<std::mutex> lkSender(spSender->m_mtx);
            spSender->m_cv.wait(lkSender, [&spSender] {
                return !spSender->m_bRunning || !spSender->m_dequeJobs.empty();
            });
            if (!spSender->m_bRunning) {
                return;
            }
            if (spSender->m_dequeJobs.empty()) {
                continue;
            }
            job = std::move(spSender->m_dequeJobs.back());
            spSender->m_dequeJobs.clear();
        }
        // 发送前复核身份：作业可能是退位或换任前入队的。
        //
        // - 过期作业不得再发 RPC：失联或已移除的旧 Leader 会用旧任期发 AppendEntries，既浪费带宽，
        // 也会收到更高任期的应答。
        // - 那样的应答会让本节点被动采纳 term，污染"移除后不再抬 term"的观测。
        bool bStillValid = false;
        {
            TimedRaftLock lkRaft(m_mtxRaft, "replicate_prepare");
            bStillValid = m_pRaftLog != nullptr && m_eRole == RaftRole::kLeader &&
                          m_pRaftLog->currentTerm() == job.m_u64Term &&
                          m_u64LeaderEpoch == job.m_u64LeaderEpoch;
        }
        if (!bStillValid) {
            continue;  // 过期作业：直接丢弃，没有等待者依赖单轮应答
        }
        std::optional<AppendEntriesReply> optReply;
        if (m_pTransport != nullptr) {
            // - 锁外 RPC：每个 peer 各自计时，P99 用于定位是哪个 peer 慢。
            const auto tpReplicateStart = std::chrono::steady_clock::now();
            optReply = m_pTransport->appendEntries(job.m_strPeer, job.m_args);
            Metrics::instance().observeHistogram("sp_raft_replicate_duration_seconds",
                                                 peerLabel(job.m_strPeer),
                                                 elapsedSeconds(tpReplicateStart));
            if (!optReply.has_value()) {
                // - 传输层只暴露 optional，无法区分超时与不可达，统一记 unreachable。
                // - stale 与 rejected 在合并阶段按应答语义分类。
                Metrics::instance().incrementLabeled(
                    "sp_raft_replicate_failed_total",
                    peerLabel(job.m_strPeer) + ",reason=\"unreachable\"");
            }
        }
        mergeReplicationReply(job, optReply);
        if (!optReply.has_value()) {
            // - 本轮失败后用当前任期与 nextIndex 重新组装参数。
            // - 只等新业务请求或较慢的 ticker，会让一次 100ms RPC 失败耗尽 300ms 提交窗口。
            // - 派发自身的 20ms 节流避免立即失败时忙重试。
            dispatchReplication();
        }
    }
}

void RaftNode::mergeReplicationReply(const ReplicationJob &job,
                                     const std::optional<AppendEntriesReply> &optReply) {
    bool bHigherTerm = false;
    bool bNeedApply = false;
    bool bNeedCatchup = false;
    uint64_t u64CatchupNext = 0;
    uint64_t u64CatchupTail = 0;
    {
        TimedRaftLock lkGuard(m_mtxRaft, "replicate_merge");
        if (m_pRaftLog == nullptr) {
            return;
        }
        // - 每个应答各自校验：只在批次头校验一次不够，迟到的应答可能跨越退位或换任。
        if (m_eRole != RaftRole::kLeader || m_pRaftLog->currentTerm() != job.m_u64Term ||
            m_u64LeaderEpoch != job.m_u64LeaderEpoch) {
            return;
        }
        if (!optReply.has_value()) {
            return;  // 本轮未收到应答：不计入任何推进
        }
        const AppendEntriesReply &reply = *optReply;
        if (reply.m_u64Term < job.m_u64Term) {
            // - 低任期应答不能证明当前任期的复制或领导身份，也不能续容量反馈。
            Metrics::instance().incrementLabeled("sp_raft_replicate_failed_total",
                peerLabel(job.m_strPeer) + ",reason=\"stale\"");
            logWarn("engine.raft_replication_stale_reply",
                    {{"node_id", m_strNodeId}, {"peer", job.m_strPeer},
                     {"request_term", job.m_u64Term}, {"reply_term", reply.m_u64Term},
                     {"sequence", job.m_u64Seq}, {"prev_index", job.m_args.m_u64PrevLogIndex}});
            return;
        }
        if (reply.m_u64Term > m_pRaftLog->currentTerm()) {
            // - 对端任期更高 = 本 Leader 已过期；被移除节点的收尾复制不据此退位。
            // - 它可能自行竞选抬高 term，见驱逐窗口的 term inflation 说明。
            if (!job.m_bEviction) {
                Metrics::instance().incrementLabeled(
                    "sp_raft_replicate_failed_total",
                    peerLabel(job.m_strPeer) + ",reason=\"stale\"");
                becomeFollower(reply.m_u64Term);
                bHigherTerm = true;
            }
        } else if (job.m_bEviction) {
            // - 被移除节点的应答只用于判定配置条目是否送达，不进 quorum 与 check-quorum。
            if (reply.m_bSuccess) {
                const uint64_t u64Match = job.m_args.m_u64PrevLogIndex +
                                          job.m_args.m_vEntries.size();
                m_mapMatchIndex[job.m_strPeer] =
                    std::max(m_mapMatchIndex[job.m_strPeer], u64Match);
                m_mapNextIndex[job.m_strPeer] =
                    std::max(m_mapNextIndex[job.m_strPeer], u64Match + 1);
                noteEvictionDeliveredLocked(job.m_strPeer, u64Match);
            } else {
                applyConflictBackoffLocked(job.m_strPeer, job.m_args.m_u64PrevLogIndex, reply);
            }
        } else {
            const uint64_t u64NextBefore = m_mapNextIndex[job.m_strPeer];
            // - 同任期有效应答即可确认领导身份（无论是否接受日志）：刷新 check-quorum
            // 时间戳，并记录应答所属作业的派发序号。
            // - ReadIndex 的新鲜性证明必须是序号而非合并时刻：响应已在本地排队时，
            // 合并时刻可以晚于读取起点，而请求其实早于读取就已发出。
            m_mapLastAckMs[job.m_strPeer] = nowMs();
            m_mapLastAckSeq[job.m_strPeer] =
                std::max(m_mapLastAckSeq[job.m_strPeer], job.m_u64Seq);
            if (!reply.m_bSuccess) {
                // - 同任期但被拒（prev 日志不匹配或冲突回退）记 rejected，与 unreachable 分开。
                // - 前者是正常追赶，后者才是链路或对端故障。
                Metrics::instance().incrementLabeled(
                    "sp_raft_replicate_failed_total",
                    peerLabel(job.m_strPeer) + ",reason=\"rejected\"");
                applyConflictBackoffLocked(job.m_strPeer, job.m_args.m_u64PrevLogIndex, reply);
            } else {
                // - matchIndex 与 nextIndex 只能前进：并发轮次与迟到应答都取 max，
                // 不因更旧一轮的应答把进度拉回。
                const uint64_t u64Match = job.m_args.m_u64PrevLogIndex +
                                          job.m_args.m_vEntries.size();
                m_mapMatchIndex[job.m_strPeer] =
                    std::max(m_mapMatchIndex[job.m_strPeer], u64Match);
                m_mapNextIndex[job.m_strPeer] =
                    std::max(m_mapNextIndex[job.m_strPeer], u64Match + 1);
                advanceCommitIndex();
                if (reply.m_bHasAppliedIndex && isVoterLocked(job.m_strPeer)) {
                    const int64_t i64Now = nowMs();
                    auto [iter, bInserted] = m_mapPeerApplyProgress.try_emplace(job.m_strPeer);
                    auto &progress = iter->second;
                    if (progress.m_bActive && i64Now - progress.m_i64ProgressMs >=
                            kPeerApplyProgressTimeoutMs) {
                        progress.m_bActive = false;
                        Metrics::instance().increment("sp_raft_peer_apply_capacity_expired_total");
                        logWarn("engine.raft_peer_apply_capacity_expired",
                                {{"node_id", m_strNodeId}, {"peer", job.m_strPeer},
                                 {"term", job.m_u64Term}, {"last_index", m_pRaftLog->lastIndex()},
                                 {"peer_applied", progress.m_u64Applied},
                                 {"progress_idle_ms", i64Now - progress.m_i64ProgressMs},
                                 {"action", "release_soft_capacity"}});
                    }
                    const uint64_t u64Applied =
                        std::min(reply.m_u64AppliedIndex, m_mapMatchIndex[job.m_strPeer]);
                    if (bInserted || u64Applied > progress.m_u64Applied) {
                        progress.m_u64Applied = std::max(progress.m_u64Applied, u64Applied);
                        progress.m_i64ProgressMs = i64Now;
                    }
                    const uint64_t u64Last = m_pRaftLog->lastIndex();
                    if (!progress.m_bActive &&
                        u64Last - std::min(u64Last, progress.m_u64Applied) <=
                            kPeerApplyAdmissionWindow &&
                        i64Now - progress.m_i64ProgressMs < kPeerApplyProgressTimeoutMs) {
                        progress.m_bActive = true;
                        Metrics::instance().increment("sp_raft_peer_apply_capacity_activations_total");
                    }
                    m_cvApplied.notify_all();
                } else {
                    // - 升降级或成员角色变更后缺少能力位时，立即回到原入口行为。
                    m_mapPeerApplyProgress.erase(job.m_strPeer);
                }
                // - 提交推进后立即施加，保持"已提交即可读"。apply 的契约是不得持
                // m_mtxRaft，因此这里只置标志，出临界区后再施加。
                bNeedApply = true;
            }
            // - 一次派发最多 64 条 / 1MiB，排队作业也可能在本轮 ACK 之前组装。
            // - nextIndex 已变化而尾部尚未追平时必须主动续传，不能空等 ticker 或后续写入。
            // - 只在进度改变时绕过 20ms 节流，重复拒绝不会忙循环。
            u64CatchupNext = m_mapNextIndex[job.m_strPeer];
            u64CatchupTail = m_pRaftLog->lastIndex();
            bNeedCatchup = u64CatchupNext != u64NextBefore &&
                           u64CatchupNext <= u64CatchupTail;
        }
        // - 任意有效应答都可能满足等待者：提交边界，或"读取起点之后多数派已应答"。
        m_cvReplicationProgress.notify_all();
    }
    if (bNeedCatchup) {
        // - 已排队的作业若前缀有效且覆盖整个剩余尾部，发送线程下一轮即可继续，
        // 无须重新组装全 peer 参数。
        // - 冲突回退后 prevIndex 过大的作业不能复用；只覆盖前一批的作业也不能吞掉后续派发。
        bool bAlreadyQueued = false;
        const auto spSender = replicationSenderFor(job.m_strPeer);
        if (spSender != nullptr) {
            std::lock_guard<std::mutex> lkSender(spSender->m_mtx);
            if (!spSender->m_dequeJobs.empty()) {
                const ReplicationJob &queued = spSender->m_dequeJobs.back();
                bAlreadyQueued = queued.m_u64Term == job.m_u64Term &&
                                 queued.m_u64LeaderEpoch == job.m_u64LeaderEpoch &&
                                 queued.m_args.m_u64PrevLogIndex < u64CatchupNext &&
                                 queued.m_args.m_u64PrevLogIndex +
                                         queued.m_args.m_vEntries.size() >= u64CatchupTail;
            }
        }
        if (bAlreadyQueued) {
            Metrics::instance().increment("sp_raft_replication_catchup_coalesced_total");
        } else {
            Metrics::instance().increment("sp_raft_replication_catchup_dispatch_total");
            dispatchReplication(true);
        }
    }
    if (bNeedApply) {
        // - 复制发送线程只处理持久化 ACK，不等待状态机 fsync 或其它施加者。
        requestApply();
    }
    if (bHigherTerm) {
        m_cvReplicationProgress.notify_all();
    }
}

// 冲突回退的单调应用。
//
// - 并发复制下，一轮答复可能已被更新一轮取代，但"该 prev 处日志不匹配"的证据仍然成立，
// 因此回退提示不按轮次过滤，而是按方向单调应用：提示落在 prev 之前（通常是冲突任期或前缀）：
// 只降不升，取 min 当前值。
// - 重复应用不会把已收敛的 nextIndex 再拉高，也不会被并发轮次互相抵消。
// - 提示大于 prev（对端已压缩该区间，要求"从我这里重试"）：只升不降，取 max。
// - 否则会回到"发快照 → 过期 ACK → 改发日志"的死循环。
// - 成功应答仍按 max 前进，因此两个方向都不会把复制进度永久卡死。
void RaftNode::applyConflictBackoffLocked(const std::string &strPeer, uint64_t u64PrevLogIndex,
                                         const AppendEntriesReply &reply) {
    if (reply.m_u64ConflictTerm > 0) {
        const auto optLastOfTerm = lastIndexOfTermLocked(reply.m_u64ConflictTerm);
        const uint64_t u64Desired =
            optLastOfTerm.has_value()
                ? *optLastOfTerm + 1
                : std::max<uint64_t>(1, reply.m_u64ConflictFirstIndex);
        m_mapNextIndex[strPeer] =
            std::max<uint64_t>(1, std::min(m_mapNextIndex[strPeer], u64Desired));
        return;
    }
    const uint64_t u64ConflictIndex = reply.m_u64ConflictIndex;
    if (u64ConflictIndex > u64PrevLogIndex) {
        // 压缩区前进提示：只升不降。
        m_mapNextIndex[strPeer] = std::max(m_mapNextIndex[strPeer], u64ConflictIndex);
        return;
    }
    m_mapNextIndex[strPeer] =
        std::max<uint64_t>(1, std::min(m_mapNextIndex[strPeer], u64ConflictIndex));
}

void RaftNode::enqueueSnapshotSendLocked(const std::string &strPeer, uint64_t u64Term,
                                         uint64_t u64LeaderEpoch, uint64_t u64SnapshotIndex,
                                         uint64_t u64SnapshotTerm, bool bChunked,
                                         const SnapshotFileDescriptor &desc,
                                         const std::string &strSnapshot) {
    // 调用方须已持 m_mtxRaft，并已把 strPeer 记入 m_setSnapshotInFlight。
    // 这里只取队列锁入队：raft→queue（入队）与 queue→raft（完成后合并）不会成环。
    // 分块路径只携带描述符与文件句柄，旧路径携带整份正文。
    SnapshotJob job;
    job.m_strPeer = strPeer;
    job.m_u64Term = u64Term;
    job.m_u64LeaderEpoch = u64LeaderEpoch;
    job.m_u64SnapshotIndex = u64SnapshotIndex;
    job.m_u64SnapshotTerm = u64SnapshotTerm;
    job.m_bChunked = bChunked;
    job.m_desc = desc;
    job.m_strSnapshot = strSnapshot;
    if (bChunked && m_pRegistry != nullptr && !desc.m_strPath.empty()) {
        // 运行中的发送任务持有自己那一代文件的保留引用。
        // 登记表锁是叶子锁，raft→registry 是允许的固定方向。
        job.m_lease = m_pRegistry->acquire(desc.m_strPath);
    }
    {
        std::lock_guard<std::mutex> lkGuard(m_mtxSnapshotQueue);
        m_dequeSnapshotJobs.push_back(std::move(job));
        // 队列深度在入队与出队两处维护：只看入队会漏掉消费，看不出积压。
        Metrics::instance().setGauge(
            "sp_raft_snapshot_send_queue_depth",
            static_cast<int64_t>(m_dequeSnapshotJobs.size()));
    }
    m_cvSnapshotQueue.notify_one();
}

bool RaftNode::readSnapshotChunkAt(const std::string &strPath, uint64_t u64Offset,
                                   uint64_t u64Len, std::string *pstrOut) const {
    if (pstrOut == nullptr) {
        return false;
    }
    pstrOut->assign(static_cast<size_t>(u64Len), '\0');
    if (u64Len == 0) {
        return true;
    }
    const int hFd = ::open(strPath.c_str(), O_RDONLY | O_CLOEXEC);
    if (hFd < 0) {
        return false;
    }
    size_t nDone = 0;
    bool bOk = true;
    while (nDone < u64Len) {
        const ssize_t nRead =
            ::pread(hFd, pstrOut->data() + nDone, u64Len - nDone,
                    static_cast<off_t>(u64Offset + nDone));
        if (nRead < 0) {
            if (errno == EINTR) {
                continue;
            }
            bOk = false;
            break;
        }
        if (nRead == 0) {
            bOk = false;  // 文件在发送期间被截断或被替换：中止本次
            break;
        }
        nDone += static_cast<size_t>(nRead);
    }
    ::close(hFd);
    if (!bOk) {
        pstrOut->clear();
    }
    return bOk;
}

bool RaftNode::sendChunkedSnapshotJob(const SnapshotJob &job) {
    // 分块发送：逐块读取同一代不可变文件，每块一次独立 RPC。
    // 任一块失败即中止本次，下一轮从 offset 0 重传；每块之间核对任期与快照代次。
    // 只有最后一块收到成功应答才返回 true，此时才推进 nextIndex 与 matchIndex。
    const uint64_t u64ChunkBytes = std::max<uint64_t>(1, m_config.m_u64SnapshotChunkBytes);
    uint64_t u64Offset = 0;
    while (u64Offset < job.m_desc.m_u64Bytes) {
        // 停机检查：stopSnapshotWorker 先 exchange(false)，再清队列并 join。
        // 工作线程只有在每块边界观察该标志才能及时退出。
        // 否则 stop() 会阻塞到整份快照发完（大快照数十秒乘 N 个 peer），
        // 而掉电或换主期间继续发剩余块本来就没有意义。
        if (!m_bSnapshotWorkerRunning.load()) {
            return false;
        }
        // 每块之间核对身份（任期与领导代际）：换任或换代即中止，剩余块不再发。
        {
            std::lock_guard<std::mutex> lkGuard(m_mtxRaft);
            if (m_eRole != RaftRole::kLeader || m_u64LeaderEpoch != job.m_u64LeaderEpoch ||
                m_pRaftLog->currentTerm() != job.m_u64Term) {
                return false;
            }
        }
        const uint64_t u64Remaining = job.m_desc.m_u64Bytes - u64Offset;
        const uint64_t u64Len = std::min(u64ChunkBytes, u64Remaining);
        SnapshotChunkMessage msg;
        msg.m_strLeaderId = m_strNodeId;
        msg.m_u64Term = job.m_u64Term;
        msg.m_u64SnapshotIndex = job.m_u64SnapshotIndex;
        msg.m_u64SnapshotTerm = job.m_u64SnapshotTerm;
        msg.m_u64TotalSize = job.m_desc.m_u64Bytes;
        msg.m_strTotalSha256 = job.m_desc.m_strSha256;
        msg.m_u64Offset = u64Offset;
        msg.m_u32Format = static_cast<uint32_t>(kSnapshotFormat);
        msg.m_strConfJson = job.m_desc.m_strConfJson;
        if (!readSnapshotChunkAt(job.m_desc.m_strPath, u64Offset, u64Len, &msg.m_strChunkData)) {
            logWarn("engine.raft_snapshot_chunk_read_failed",
                    {{"node_id", m_strNodeId}, {"peer", job.m_strPeer},
                     {"offset", u64Offset}, {"path", job.m_desc.m_strPath}});
            return false;  // 读文件失败：中止本次，下一轮从 offset 0 重传
        }
        u64Offset += u64Len;
        msg.m_bDone = u64Offset >= job.m_desc.m_u64Bytes;
        const auto optReply = m_pTransport->installSnapshotChunked(job.m_strPeer, msg);
        {
            std::lock_guard<std::mutex> lkGuard(m_mtxRaft);
            ++m_nSnapshotChunkSendCount;
            if (optReply.has_value() && optReply->m_u64Term > m_pRaftLog->currentTerm()) {
                becomeFollower(optReply->m_u64Term);  // 对端回更高任期：降级并中止本次
                return false;
            }
        }
        if (!optReply.has_value() || !optReply->m_bSuccess) {
            // 任一块失败（不可达或被拒）即中止本次。
            // 已发的块未获 done 确认，接收端不会推进本地状态；下一轮从 offset 0 重传。
            return false;
        }
    }
    // 走到这里（含 done 块）才认为对端安装完成；零字节快照不会出现，总长有下界。
    return true;
}

void RaftNode::snapshotWorkerLoop() {
    // dispatcher：只出队并回收已结束的发送线程，发送本身在独立线程执行（可能数十秒）。
    // 每个 peer 一个发送线程，多个 learner 并行追赶。
    while (m_bSnapshotWorkerRunning.load()) {
        SnapshotJob job;
        {
            std::unique_lock<std::mutex> lkGuard(m_mtxSnapshotQueue);
            m_cvSnapshotQueue.wait(lkGuard, [this] {
                return !m_bSnapshotWorkerRunning.load() || !m_dequeSnapshotJobs.empty();
            });
            if (!m_bSnapshotWorkerRunning.load()) {
                return;
            }
            if (m_dequeSnapshotJobs.empty()) {
                continue;
            }
            job = std::move(m_dequeSnapshotJobs.front());
            m_dequeSnapshotJobs.pop_front();
            Metrics::instance().setGauge(
                "sp_raft_snapshot_send_queue_depth",
                static_cast<int64_t>(m_dequeSnapshotJobs.size()));
        }
        auto spTask = std::make_shared<SnapshotSendTask>();
        {
            std::lock_guard<std::mutex> lkGuard(m_mtxSnapshotQueue);
            m_vSnapshotSenderTasks.push_back(spTask);
            Metrics::instance().setGauge(
                "sp_raft_snapshot_send_active",
                static_cast<int64_t>(m_vSnapshotSenderTasks.size()));
        }
        spTask->m_thread = std::thread([this, job = std::move(job), spTask]() mutable {
            snapshotSendJob(std::move(job));
            spTask->m_bDone.store(true);
            m_cvSnapshotQueue.notify_all();
        });
        // 回收已完成的发送线程：摘下后在锁外 join。
        // 发送线程结束时会取 m_mtxRaft，不应与队列锁嵌套；此处 m_bDone 已为真，join 即返回。
        std::vector<std::shared_ptr<SnapshotSendTask>> vDone;
        {
            std::lock_guard<std::mutex> lkGuard(m_mtxSnapshotQueue);
            for (auto iter = m_vSnapshotSenderTasks.begin();
                 iter != m_vSnapshotSenderTasks.end();) {
                if ((*iter) != spTask && (*iter)->m_bDone.load()) {
                    vDone.push_back(*iter);
                    iter = m_vSnapshotSenderTasks.erase(iter);
                } else {
                    ++iter;
                }
            }
            Metrics::instance().setGauge(
                "sp_raft_snapshot_send_active",
                static_cast<int64_t>(m_vSnapshotSenderTasks.size()));
        }
        for (const auto &spDone : vDone) {
            if (spDone->m_thread.joinable()) {
                spDone->m_thread.join();
            }
        }
    }
}

void RaftNode::snapshotSendJob(SnapshotJob job) {
    // 测试缝（§5.10.6）：让受控传输在此阻塞，验证一个慢 peer 不阻塞其它 peer 的心跳。
    // 本函数在多线程执行：钩子的取用与 setter 共用队列锁。
    std::function<void()> fnHook;
    {
        std::lock_guard<std::mutex> lkGuard(m_mtxSnapshotQueue);
        fnHook = std::move(m_fnTestSnapshotSendHook);
        m_fnTestSnapshotSendHook = nullptr;
    }
    if (fnHook) {
        fnHook();
    }
    // 锁外发送（可能数十秒）；transport 为空视为不可达，直接清理在途标记。
    bool bInstalled = false;
    uint64_t u64HighestTerm = 0;
    if (m_pTransport != nullptr) {
        if (job.m_bChunked) {
            bInstalled = sendChunkedSnapshotJob(job);
        } else {
            const auto optReply =
                m_pTransport->installSnapshot(job.m_strPeer, job.m_u64Term, m_strNodeId,
                                              job.m_u64SnapshotIndex, job.m_u64SnapshotTerm,
                                              job.m_strSnapshot);
            if (optReply.has_value()) {
                u64HighestTerm = optReply->m_u64Term;
                bInstalled = optReply->m_bSuccess;
            }
        }
    }
    // 合并结果：回锁校验任期与领导代际仍与发起时一致，否则整体丢弃，不更新索引。
    // 无论成败都清除在途标记，使下一轮可重试（不可达则下轮重发）。
    std::lock_guard<std::mutex> lkGuard(m_mtxRaft);
    m_setSnapshotInFlight.erase(job.m_strPeer);
    if (m_eRole != RaftRole::kLeader || m_u64LeaderEpoch != job.m_u64LeaderEpoch ||
        m_pRaftLog->currentTerm() != job.m_u64Term) {
        return;  // 已退位或换任期：本任务结果作废
    }
    if (u64HighestTerm > m_pRaftLog->currentTerm() &&
        !m_mapEvictionPending.contains(job.m_strPeer)) {
        becomeFollower(u64HighestTerm);
        return;  // 已降级：本任务作废
    }
    // 驱逐窗口内的节点已不是投票成员，它可能自行竞选抬高 term。
    // 该 term 不得逼退本节点（与"身份先于任期"同一理由）；它的安装应答仍按成功与否处理。
    if (!bInstalled) {
        return;  // 未安装完成（不可达或中止）：保持 nextIndex，下一轮重试
    }
    // check-quorum：InstallSnapshot 的有效应答同样刷新该 peer 的最近应答时刻。
    // 快照发送可持续数十秒，在途期间心跳轮已跳过该 peer；不刷新的话，快照一完成、
    // 在途标记清除，其时间戳会立刻超窗而被误判失联（尤其当它与另一个真失联 peer 并存）。
    // 此处已完成任期校验，旧应答不刷新。
    m_mapLastAckMs[job.m_strPeer] = nowMs();
    // 对端已追到至少快照边界：nextIndex 与 matchIndex 只能前进到该边界下一轮走日志复制。
    //
    // - 不能直接赋值：快照发送期间另一轮复制可能已发出日志并推进 matchIndex（网络 I/O 在锁外）。
    // - 对端也可能回"过期成功"ACK，它已在该边界之后。
    // - 直接赋值会把已确认的进度拉回 snapshotIndex+1，下一轮 AppendEntries的 prev
    // 落在对端已压缩区间，触发"发快照 → 过期 ACK → 改发日志 → 再回退"的循环。
    // - matchIndex 在 Raft 中单调不减，取 max 与协议约束一致。
    m_mapNextIndex[job.m_strPeer] =
        std::max(m_mapNextIndex[job.m_strPeer], job.m_u64SnapshotIndex + 1);
    const uint64_t u64InstalledMatch =
        std::max(m_mapMatchIndex[job.m_strPeer], job.m_u64SnapshotIndex);
    m_mapMatchIndex[job.m_strPeer] = u64InstalledMatch;
    // - 该 peer 可能仍在驱逐窗口内（移除时恰好在接收快照）。
    // - 快照携带已提交配置，安装成功等价于配置条目送达，与日志复制的送达判定同一口径。
    noteEvictionDeliveredLocked(job.m_strPeer, u64InstalledMatch);
    logInfo("engine.raft_snapshot_installed_remote",
            {{"node_id", m_strNodeId}, {"peer", job.m_strPeer},
             {"snapshot_index", job.m_u64SnapshotIndex},
             {"chunked", job.m_bChunked}});
}
}  // namespace engine
}  // namespace sp
