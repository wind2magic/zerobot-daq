/**
 * @file raftnode_runtime.cpp
 * @brief Raft 节点运行时：apply 与快照导出、tick、RPC 处理、快照安装、propose 与 ReadIndex。
 *
 * 约束：
 *   - 状态机施加在 Raft 锁外执行；导出快照与替换状态机前必须等在飞 apply 结束。
 *   - 判定用的时间、边界与任期由请求或日志携带，apply 不读本机时钟。
 *   - 快照安装按标记重入：采纳 conf、恢复 MetaState、推进边界三步顺序不可颠倒。
 *   - 未确认的失败一律按可重试处理，不谎报成功边界。
 */
#include "engine/raftnode_internal.h"

#include "engine/command.h"  // cmd::kPutNode / kCommandVersionBaseline（B2.4 形状校验）
#include "engine/lineage_cv13.h"  // 激活 op 字面量与 Stage A 载荷上限（候选成本提示）
#include "engine/lineage_activation_pair.h"  // P4 3A1 原始成对键的 absent/legacy 判定
#include "engine/lineage_activation_snapshot.h"  // P4 2B2b 入站分类（纯形状）
#include "engine/lineage_probe_append_fixture.h"  // 测试凭证类型（所有权在此移动）
#include "engine/metastate.h"  // P4 2B2b 测试栅栏读取本地成对键

#include <algorithm>
#include <array>

namespace sp {
namespace engine {

using namespace raftnode_internal;

namespace {
constexpr size_t kApplyAdmissionWindow = 8;
constexpr size_t kMaxProposeBatch = kApplyAdmissionWindow / 2;
}  // namespace

void RaftNode::advanceCommitIndex() {
    // 多数派可确认的最大索引只由投票成员的 matchIndex 决定，learner 不计票。
    //
    // 先从 matchIndex 求这个边界，不要从本地日志尾部逐条查任期：大量尚未复制的尾部不可能
    // 提交，逐条点读会在 Raft 锁内放大等待轮询、回包合并与心跳的成本。
    std::vector<uint64_t> vMatched;
    vMatched.reserve(m_vPeers.size());
    for (const std::string &strVoter : m_vPeers) {
        const auto iter = m_mapMatchIndex.find(strVoter);
        vMatched.push_back(iter == m_mapMatchIndex.end() ? 0 : iter->second);
    }
    const size_t nQuorum = majority();
    if (nQuorum > vMatched.size()) {
        return;
    }
    std::nth_element(vMatched.begin(), vMatched.begin() + (nQuorum - 1), vMatched.end(),
                     std::greater<uint64_t>());
    const uint64_t u64Index = std::min(vMatched[nQuorum - 1], m_pRaftLog->lastIndex());
    if (u64Index <= m_u64CommitIndex) {
        return;
    }
    // 合法 Raft 日志的任期随索引不减：最高多数派边界仍属旧任期时，其前缀不能凭数量直接
    // 提交。必须等本任期条目被多数派确认（§5）。
    const auto optTerm = m_pRaftLog->termAt(u64Index);
    if (!optTerm.has_value() || *optTerm != m_pRaftLog->currentTerm()) {
        return;
    }
    // 提交位置先 durable 再发布；失败时维持旧边界，后续轮次继续重试。
    if (!m_pRaftLog->setCommitIndex(u64Index)) {
        logWarn("engine.raft_commit_advance_failed",
                {{"node_id", m_strNodeId}, {"index", u64Index}});
        return;
    }
    m_u64CommitIndex = u64Index;
    publishReplicationProgressLocked();
    (void)commitConfLocked();
}

void RaftNode::quiesceApplyLocked(bool bReplaceStateMachine) {
    // 调用方持 m_mtxRaft。apply 方完成一条后先原子递减在飞计数、不取锁，因此这里
    // 等待不会与它成环（它随后的发布要取 m_mtxRaft，会等本次恢复结束）。
    int nSpin = 0;
    while (m_nApplyInFlight.load(std::memory_order_acquire) > 0) {
        if (++nSpin >= 1000) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            nSpin = 0;
        } else {
            std::this_thread::yield();
        }
    }
    if (bReplaceStateMachine) {
        // 递增代次：本条之后开始的 apply 必须等本次恢复结束（取条目要 m_mtxRaft，
        // 而本函数持有到恢复完成）；在飞条目跨代次则不发布边界。
        m_u64ApplyGeneration.fetch_add(1, std::memory_order_acq_rel);
    }
}

void RaftNode::startApplyWorker() {
    {
        std::lock_guard<std::mutex> lkWake(m_mtxApplyWake);
        m_bApplyWorkerRunning = true;
        m_bApplyRequested = false;
    }
    m_threadApplyWorker = std::thread([this] {
        for (;;) {
            {
                std::unique_lock<std::mutex> lkWake(m_mtxApplyWake);
                m_cvApplyWake.wait(lkWake, [this] {
                    return !m_bApplyWorkerRunning || m_bApplyRequested;
                });
                if (!m_bApplyWorkerRunning) {
                    return;
                }
                m_bApplyRequested = false;
            }
            // 失败停在原条目；后续心跳通知重试，不在工作线程忙等坏盘或未知命令。
            (void)applyCommitted();
        }
    });
}

void RaftNode::stopApplyWorker() {
    {
        std::lock_guard<std::mutex> lkWake(m_mtxApplyWake);
        m_bApplyWorkerRunning = false;
    }
    m_cvApplyWake.notify_all();
    if (m_threadApplyWorker.joinable()) {
        m_threadApplyWorker.join();
    }
}

void RaftNode::requestApply() {
    {
        std::lock_guard<std::mutex> lkWake(m_mtxApplyWake);
        if (!m_bApplyWorkerRunning) {
            return;
        }
        m_bApplyRequested = true;
    }
    m_cvApplyWake.notify_one();
}

bool RaftNode::applyCommitted() {
    // 状态机施加入口。本函数不得在持 m_mtxRaft 时调用。
    //
    // - 状态机施加与 lastApplied 落盘（每次 fsync 数十到数百毫秒）在锁外执行。
    // - 只在取条目与发布边界时短暂持锁。
    // - 同一时刻只允许一个批次（m_mtxApply），状态机的确定性依赖这一点。
    std::lock_guard<std::mutex> lkApply(m_mtxApply);
    uint64_t u64BatchBoundary = 0;
    {
        std::lock_guard<std::mutex> lkGuard(m_mtxRaft);
        u64BatchBoundary = m_u64CommitIndex;
    }
    for (;;) {
        uint64_t u64Index = 0;
        uint64_t u64Generation = 0;
        uint64_t u64EntryTerm = 0;
        std::string strPayload;
        bool bConfEntry = false;
        RaftConfState conf;
        std::function<void()> fnBeforePublish;
        // P4 阶段 1a（测试 only）：候选选择与证据都在**同一次** Raft 锁内取得。
        // - `bActivationCandidate` 只是"载荷可能承载激活op"的**成本提示**，不是授权/版本判断。
        // - 只在回调已装配时才会去取证据；禁用路径不产生任何额外历史读取。
        bool bActivationCandidate = false;
        std::optional<RaftLog::HistoricalApplyEvidence> optActivationEvidence;
        {
            std::lock_guard<std::mutex> lkGuard(m_mtxRaft);
            if (m_pRaftLog == nullptr) {
                return true;
            }
            // 快照安装未完成：两库可能不一致，暂停 apply 直到安装收尾。
            if (m_bSnapshotInstallPending) {
                return false;
            }
            // 命令版本与滚动升级 fail-stop：不再推进 lastApplied（重放只会再次命中）。
            if (m_bApplyHalted.load()) {
                return false;
            }
            if (m_u64LastApplied >= u64BatchBoundary) {
                return true;
            }
            u64Index = m_u64LastApplied + 1;
            const auto optEntry = m_pRaftLog->entryAt(u64Index);
            if (!optEntry.has_value()) {
                // 本地日志缺口：不推进边界，等复制补齐。
                return true;
            }
            strPayload = optEntry->m_strPayload;
            u64EntryTerm = optEntry->m_u64Term;
            bConfEntry = isConfPayload(strPayload, &conf);
            if (bConfEntry && conf.m_u64ConfIndex != u64Index) {
                logWarn("engine.raft_conf_entry_index_mismatch",
                        {{"node_id", m_strNodeId}, {"index", u64Index}});
                return false;
            }
            // 候选提示：非配置条目、载荷有界且含激活 op 字面量。仅决定"是否值得取证据"。
            if (!bConfEntry && m_fnCommittedActivationApply &&
                strPayload.size() <= lineage_cv13::kMaxEncodedBytes &&
                strPayload.find(lineage_cv13::kActivationOp) != std::string::npos) {
                bActivationCandidate = true;
                optActivationEvidence = m_pRaftLog->historicalApplyEvidence(u64Index);
                // 交叉核对：索引/任期/载荷必须与本次选中的条目逐项相同；否则不提供证据。
                if (!optActivationEvidence.has_value() ||
                    optActivationEvidence->m_entry.m_u64Index != optEntry->m_u64Index ||
                    optActivationEvidence->m_entry.m_u64Term != optEntry->m_u64Term ||
                    optActivationEvidence->m_entry.m_strPayload != optEntry->m_strPayload) {
                    optActivationEvidence.reset();  // 缺失或不一致：回调收到 nullptr
                }
            }
            u64Generation = m_u64ApplyGeneration.load(std::memory_order_acquire);
            fnBeforePublish = m_fnTestApplyBeforePublish;
            m_nApplyInFlight.fetch_add(1, std::memory_order_acq_rel);
        }
        // ---- 锁外：状态机施加与 lastApplied 落盘 ----
        const std::string strOp = bConfEntry ? "raft_conf" : commandOpLabel(strPayload);
        std::string strResult;
        bool bApplyOk = true;
        try {
            // 配置条目只推进 Raft 成员状态，不进入业务状态机。
            //
            // apply 时长按单条命令观测：它与 lastApplied 的 fsync 分开记录，才能判断滞后
            // 来自状态机逻辑还是持久化，组提交评估也依赖这个区分。
            const auto tpApplyStart = std::chrono::steady_clock::now();
            ApplyStageTimer stageTimer(m_strNodeId, u64Index, strOp, "state_machine");
            // P4 阶段 1a（测试 only）：已装配回调且本条被选为候选时，改走该回调。
            // - 只对候选调用；非候选（含普通业务命令与 raft_conf）完全保持既有路径。
            // - 选择本身不是授权：回调内部严格解码 op/cv/规范形式，否则自行退回检查路径。
            if (!bConfEntry && bActivationCandidate && m_fnCommittedActivationApply) {
                strResult = m_fnCommittedActivationApply(
                    u64Index, strPayload,
                    optActivationEvidence.has_value() ? &*optActivationEvidence : nullptr);
            } else if (bConfEntry) {
                strResult = std::string("{}");
            } else if (m_fnApplyWithTerm) {
                strResult = m_fnApplyWithTerm(u64Index, u64EntryTerm, strPayload);
            } else {
                strResult = m_fnApply ? m_fnApply(u64Index, strPayload) : std::string();
            }
            Metrics::instance().observeHistogram("sp_raft_apply_duration_seconds", "",
                                                 elapsedSeconds(tpApplyStart));
        } catch (const std::exception &errorException) {
            logWarn("engine.raft_apply_failed",
                    {{"node_id", m_strNodeId}, {"index", u64Index},
                     {"error", errorException.what()}});
            bApplyOk = false;
        }
        bool bPersisted = false;
        if (bApplyOk) {
            // 故障注入点（SP_ENABLE_FAILPOINTS=ON 时生效）：状态机已施加但
            // lastApplied 尚未持久化就崩溃。重启后该条会被重放，考验 apply 的幂等性
            // 与"提交后不丢、不重复产生副作用"（§12 崩溃恢复）。
            failpoint("raft_apply_before_last_applied");
            // 已应用索引必须与状态机一同持久化：重启时据此跳过已施加的条目。
            // RaftLog 先落盘再更新内存，失败时它自己的边界不会前进。
            ApplyStageTimer stageTimer(m_strNodeId, u64Index, strOp, "last_applied_sync");
            bPersisted = m_pRaftLog->setLastApplied(u64Index);
        }
        if (bApplyOk && bPersisted) {
            // 已落盘完成：先原子发布边界（快照导出据此取 max），再释放在飞计数。
            m_u64ApplyCompletedIndex.store(u64Index, std::memory_order_release);
        }
        // 先归零在飞计数、再取锁发布：快照/安装持 m_mtxRaft 等待该计数时不会与本线程
        // 的发布互等；失败路径同样归零。
        m_nApplyInFlight.fetch_sub(1, std::memory_order_acq_rel);
        m_bApplyPublishPending.store(true, std::memory_order_release);
        if (fnBeforePublish) {
            fnBeforePublish();
        }
        if (!bApplyOk || !bPersisted) {
            // 状态机落盘失败必须停在本条之前：绝不出现"索引前进但状态未落盘"。
            std::lock_guard<std::mutex> lkGuard(m_mtxRaft);
            m_bApplyPublishPending.store(false, std::memory_order_release);
            if (m_u64ApplyGeneration.load(std::memory_order_acquire) == u64Generation) {
                m_u64ApplyFailedIndex = u64Index;
            }
            m_cvApplied.notify_all();
            return false;
        }
        {
            TimedRaftLock lkGuard(m_mtxRaft, "apply_publish");
            m_bApplyPublishPending.store(false, std::memory_order_release);
            if (m_u64ApplyGeneration.load(std::memory_order_acquire) != u64Generation) {
                // 本条的施加减已被快照恢复整体覆盖：不发布边界（安装会把边界设为
                // 快照边界，之后的日志由复制重放重建）。
                m_cvApplied.notify_all();
                return true;
            }
            m_mapResults[u64Index] = strResult;
            m_u64LastApplied = u64Index;
            if (m_u64ApplyFailedIndex <= u64Index) {
                m_u64ApplyFailedIndex = 0;
            }
            // 配置条目跨过提交边界：持久化 committed 配置（失败不影响本次边界，
            // 下一轮重试即可）。
            (void)commitConfLocked();
            // m_mapResults 只服务 propose 的调用方：保留最近一段窗口，避免每个已提交
            // 命令的结果字符串常驻内存。
            constexpr uint64_t kKeepResults = 4096;
            if (m_u64LastApplied > kKeepResults) {
                const uint64_t u64Cutoff = m_u64LastApplied - kKeepResults;
                for (auto iter = m_mapResults.begin();
                     iter != m_mapResults.end() && iter->first <= u64Cutoff;) {
                    iter = m_mapResults.erase(iter);
                }
            }
            // 每条仍立即发布真实结果，但全局广播按批次合并。
            //
            // - 逐条 broadcast 会让所有等待者反复争抢 Raft 锁，施加积压反过来触发业务
            //   超时。
            // - propose 与 ReadIndex 的 20ms 有界等待仍能发现批次中途完成的结果。
            // - 有追加排队时，每释放半个容量窗口就唤醒下一批，复制可与后半批施加重叠。
            // - 批次末尾、磁盘失败与代次变化仍然广播。
            if (m_u64LastApplied >= u64BatchBoundary ||
                (m_u64LastApplied % kMaxProposeBatch == 0 && m_nProposeWaiting.load() > 0)) {
                m_cvApplied.notify_all();
            }
        }
    }
}

bool RaftNode::maybeSnapshotWithActivationWitness() {
    // P4 2C1/2C2b（默认关闭的测试路径）：共享 apply→Raft 的 try_lock 捕获/校验；inline 固定
    // format2，file 固定 format3。两种选择器互斥，默认二者皆空/假时不进入本函数。
    const bool bFileMode = static_cast<bool>(m_fnFinishActivationFileSnapshotForTest);
    const bool bInlineMode = m_bActivationInlineSnapshotWitnessForTest;
    if (bFileMode == bInlineMode) {
        return false;  // 同时选中或都未选中：拒绝
    }
    std::unique_lock<std::mutex> lkApply(m_mtxApply, std::defer_lock);
    if (!lkApply.try_lock()) {
        return false;  // busy：不等待，不写任何键
    }
    std::unique_lock<std::mutex> lkRaft(m_mtxRaft, std::defer_lock);
    if (!lkRaft.try_lock()) {
        return false;
    }
    const auto fnConfStableSingletonLocked = [this]() {
        const auto fnSingleton = [this](const RaftConfState &conf) {
            return conf.m_bSeeded && conf.m_vVoters.size() == 1 &&
                   conf.m_vVoters.front() == m_strNodeId && conf.m_vLearners.empty();
        };
        if (m_pRaftLog == nullptr) {
            return false;
        }
        // 不要求 committed-index 字段相等；只要求 active/committed/persisted 角色集均为
        // singleton self 且没有 learner/未提交配置。
        return fnSingleton(m_confActive) && fnSingleton(m_confCommitted) &&
               fnSingleton(m_pRaftLog->confState()) && m_u64ConfPendingIndex == 0;
    };
    const auto fnPendingFreeLocked = [this]() -> bool {
        if (m_pRaftLog == nullptr || m_bSnapshotInstallPending ||
            m_u64SnapshotInstallIndex != 0) {
            return false;
        }
        try {
            return !m_pRaftLog->pendingSnapshotInstall().has_value();
        } catch (const std::exception &) {
            return false;  // durable marker 读失败：失败关闭
        }
    };
    const auto fnNoSuffixAt = [this](uint64_t u64Boundary) {
        return m_pRaftLog != nullptr && m_pRaftLog->commitIndex() == u64Boundary &&
               m_pRaftLog->lastIndex() == u64Boundary &&
               m_pRaftLog->lastApplied() == u64Boundary &&
               m_u64LastApplied == u64Boundary &&
               m_u64ApplyCompletedIndex.load(std::memory_order_acquire) <= u64Boundary;
    };
    if (m_pRaftLog == nullptr || !m_fnBeginFileSnapshot || m_bApplyHalted.load()) {
        return false;  // 缺 begin 回调或已 halt：不回退 legacy/ordinary save
    }
    if (bInlineMode) {
        // 固定 format2：缺 JSON finish 或选中 format3 都失败关闭。
        if (!m_fnFinishJsonSnapshot) {
            return false;
        }
        if (m_fnFinishFileSnapshot && chunkedSnapshotSendEnabledLocked()) {
            return false;
        }
    } else {
        // 固定 format3 fixture：实际 registry、begin、config 选择与能力门控（单例时门控
        // 对流言为空集）；缺任一都失败关闭，不回落 JSON/ordinary export。
        if (m_pRegistry == nullptr || !m_fnFinishActivationFileSnapshotForTest ||
            m_config.m_u32SnapshotSendFormat < kSnapshotLocalMaxFormat ||
            !chunkedSnapshotSendEnabledLocked()) {
            return false;
        }
    }
    if (!fnPendingFreeLocked() || !fnConfStableSingletonLocked()) {
        return false;
    }
    const uint64_t u64Threshold = m_config.m_u64SnapshotThreshold;
    if (u64Threshold == 0 || m_u64LastApplied < m_u64SnapshotApplied + u64Threshold) {
        return false;
    }
    const int64_t i64Now = nowMs();
    if (i64Now - m_i64LastSnapshotMs <
        static_cast<int64_t>(m_config.m_u64SnapshotMinIntervalMs)) {
        return false;
    }
    quiesceApplyLocked(false);
    const uint64_t u64Completed = m_u64ApplyCompletedIndex.load(std::memory_order_acquire);
    if (u64Completed > m_u64LastApplied) {
        return false;  // completed apply 不得领先于捕获检查点
    }
    const uint64_t u64Boundary = m_u64LastApplied;
    if (!fnNoSuffixAt(u64Boundary)) {
        return false;  // 无后缀：commit==lastIndex==lastApplied==durable lastApplied==边界
    }
    const std::optional<uint64_t> optTerm = m_pRaftLog->termAt(u64Boundary);
    if (!optTerm.has_value()) {
        return false;
    }
    const uint64_t u64Term = *optTerm;
    // 同一把锁内先捕获精确实例与 format3 旧描述符/root/扫描 lease，再获取 begin 句柄；
    // 任何捕获失败都发生在创建导出句柄之前，不会泄漏 gate。
    RaftLog *pLog = m_pRaftLog.get();
    // 旧代坐标来自 RaftLog 自身（RaftNode 不另存边界），与随后 finalize 复核同一来源。
    const uint64_t u64PrevBoundary = m_pRaftLog->snapshotIndex();
    const uint64_t u64PrevTerm = m_pRaftLog->snapshotTerm();
    std::string strPrevPath;
    SnapshotFileLease leaseOldScan;
    std::optional<std::string_view> optRequiredCarryPath;
    if (bFileMode) {
        try {
            if (u64PrevBoundary > 0) {
                const std::optional<RaftLog::SnapshotFileRecord> optPrev =
                    m_pRaftLog->loadSnapshotFile();
                if (!optPrev.has_value() || optPrev->m_desc.m_u64Index != u64PrevBoundary ||
                    optPrev->m_desc.m_u64Term != u64PrevTerm ||
                    optPrev->m_desc.m_strPath.empty()) {
                    return false;
                }
                if (!m_leaseSnapshotFile.valid() ||
                    m_leaseSnapshotFile.path() != optPrev->m_desc.m_strPath) {
                    return false;  // 旧 root 缺失/别名：拒绝
                }
                strPrevPath = optPrev->m_desc.m_strPath;
                leaseOldScan = m_pRegistry->acquire(strPrevPath);
                if (!leaseOldScan.valid() || leaseOldScan.path() != strPrevPath) {
                    return false;  // 旧扫描 lease 缺失：拒绝
                }
                optRequiredCarryPath = std::string_view(strPrevPath);
            } else {
                // 无旧路径：engaged 空串显式拒绝任何 carry。
                optRequiredCarryPath = std::string_view{};
            }
        } catch (const std::exception &) {
            (void)leaseOldScan.release(false);
            return false;
        }
    }
    auto handle = m_fnBeginFileSnapshot(u64Boundary, u64Term);
    if (handle == nullptr) {
        (void)leaseOldScan.release(false);
        return false;
    }
    const uint64_t u64Generation = m_u64ApplyGeneration.load(std::memory_order_acquire);
    const uint64_t u64SnapshotIndexAtExport = m_pRaftLog->snapshotIndex();
    const RaftConfState conf = m_pRaftLog->confState();
    const bool bIncludeConf = conf.m_bSeeded && conf.m_u64ConfIndex <= u64Boundary &&
        (conf.m_u64ConfIndex == 0 || conf.m_u64CommittedIndex >= conf.m_u64ConfIndex);

    if (bInlineMode) {
        // ---- 2C1 inline JSON 路径（保持不变）----
        lkRaft.unlock();
        lkApply.unlock();
        std::string strSnapshot;
        try {
            strSnapshot = m_fnFinishJsonSnapshot(handle);
        } catch (...) {
            handle->releaseExportGate();
            handle.reset();
            throw;
        }
        if (!strSnapshot.empty() && bIncludeConf && !injectSnapshotConf(strSnapshot, conf)) {
            strSnapshot.clear();
        }
        handle->releaseExportGate();
        handle.reset();
        if (strSnapshot.empty()) {
            return false;
        }
        failpoint("raft_snapshot_after_export");
        if (m_fnTestAfterExportFinish) {
            auto fnHook = std::move(m_fnTestAfterExportFinish);
            m_fnTestAfterExportFinish = nullptr;
            fnHook();
        }
        if (!lkApply.try_lock()) {
            return false;
        }
        if (!lkRaft.try_lock()) {
            return false;
        }
        if (m_pRaftLog == nullptr || m_bApplyHalted.load() || !fnPendingFreeLocked() ||
            !fnConfStableSingletonLocked()) {
            return false;
        }
        if (m_u64ApplyGeneration.load(std::memory_order_acquire) != u64Generation ||
            m_pRaftLog->snapshotIndex() != u64SnapshotIndexAtExport ||
            !fnNoSuffixAt(u64Boundary)) {
            return false;
        }
        const std::optional<uint64_t> optTermAtPublish = m_pRaftLog->termAt(u64Boundary);
        if (!optTermAtPublish.has_value() || *optTermAtPublish != u64Term) {
            return false;
        }
        if (!m_pRaftLog->saveSnapshotWithActivationWitness(strSnapshot, u64Boundary, u64Term)) {
            return false;
        }
        m_u64SnapshotApplied = u64Boundary;
        m_i64LastSnapshotMs = nowMs();
        logInfo("engine.raft_snapshot", {{"node_id", m_strNodeId},
                                         {"index", u64Boundary}, {"term", u64Term}});
        return true;
    }

    // ---- 2C2b format3 fixture 路径 ----
    // 旧描述符/root/扫描 lease 已在 begin 之前于同一把锁内捕获；现在释放两把锁执行 finish。
    lkRaft.unlock();
    lkApply.unlock();

    SnapshotFileDescriptor desc;
    bool bFinished = false;
    try {
        bFinished = m_fnFinishActivationFileSnapshotForTest(handle, &desc);
    } catch (...) {
        handle->releaseExportGate();
        handle.reset();
        (void)leaseOldScan.release(false);
        throw;
    }
    // 先转出实际 lease，再释放导出 gate（之后才允许任何重取锁）。
    SnapshotFileLease leaseExport = handle->takeFileRetention();
    handle->releaseExportGate();
    handle.reset();
    if (!bFinished) {
        // 导出方失败后可能已把 post-rename 交接失败的路径登记进本 registry；先归还
        // 本地引用（不标删未知文件），再在锁外驱动回收，避免队列条目滞留。
        (void)leaseExport.release(false);
        (void)leaseOldScan.release(false);
        drainSnapshotFileReclaimQueue();
        return false;
    }
    const std::string strNewPath = desc.m_strPath;
    const auto fnReclaimNewUnpublished = [&]() {
        if (leaseExport.valid()) {
            (void)leaseExport.release(true);
            drainSnapshotFileReclaimQueue();
        }
    };
    if (!leaseExport.valid() || strNewPath.empty() ||
        leaseExport.path() != strNewPath) {
        if (leaseExport.valid()) {
            (void)leaseExport.release(false);
        }
        (void)leaseOldScan.release(false);
        return false;  // 缺实际 lease/路径不符：不回退，不删未知文件
    }
    if (!strPrevPath.empty() && strNewPath == strPrevPath) {
        // 新旧别名：必须在任何删除判定之前拒绝，绝不把旧 current 视作可回收导出。
        (void)leaseExport.release(false);
        (void)leaseOldScan.release(false);
        return false;
    }
    if (m_pRegistry->refCount(strNewPath) == 0) {
        // 一致性检查（非身份证明）：valid 的导出 lease 必然在自身 registry 里至少占一个
        // 引用，因此 0 说明它不来自 RaftNode 注入的同一 Meta registry。same-registry 是
        // 夹具接线前提；这里只做必要条件复核。失败时仅回收本次唯一导出，不碰旧 current。
        (void)leaseExport.release(true);
        (void)leaseExport.reclaim();
        (void)leaseOldScan.release(false);
        return false;
    }
    if (desc.m_u64Index != u64Boundary || desc.m_u64Term != u64Term ||
        desc.m_u64CommitIndex == 0 || desc.m_u64CommitIndex != u64Boundary ||
        desc.m_u64Bytes == 0 ||
        desc.m_u64Bytes > lineage_activation_snapshot::kMaxFilePairScanBytes ||
        !isHexSha256(desc.m_strSha256)) {
        fnReclaimNewUnpublished();
        (void)leaseOldScan.release(false);
        return false;
    }
    if (bIncludeConf) {
        desc.m_strConfJson = encodeConfStateJson(conf);
    } else {
        desc.m_strConfJson.clear();
    }
    // 锁外 prepare：新旧文件都由 lease 钉住；显式旧路径交给 carry 校验。
    std::unique_ptr<RaftLog::PreparedActivationFileSnapshot> upPrepared;
    try {
        upPrepared = pLog->prepareActivationFileSnapshotPublication(
            std::move(desc), optRequiredCarryPath);
    } catch (...) {
        fnReclaimNewUnpublished();
        (void)leaseOldScan.release(false);
        throw;
    }
    if (upPrepared == nullptr) {
        fnReclaimNewUnpublished();
        (void)leaseOldScan.release(false);
        return false;
    }
    // 私有测试 hook：两把锁均未持有、gate 已释放，旧/新文件都被 lease 钉住。
    failpoint("raft_snapshot_after_export");
    if (m_fnTestAfterExportFinish) {
        auto fnHook = std::move(m_fnTestAfterExportFinish);
        m_fnTestAfterExportFinish = nullptr;
        try {
            fnHook();
        } catch (...) {
            fnReclaimNewUnpublished();
            (void)leaseOldScan.release(false);
            throw;
        }
    }
    // 重取 apply→Raft；任一失败都在写前关闭。
    SnapshotFileLease leaseNewRoot;
    SnapshotFileLease leaseOldRoot;
    bool bPublished = false;
    if (lkApply.try_lock() && lkRaft.try_lock()) {
        bool bExact = m_pRaftLog.get() == pLog && !m_bApplyHalted.load() &&
                      fnPendingFreeLocked() && fnConfStableSingletonLocked() &&
                      m_u64ApplyGeneration.load(std::memory_order_acquire) == u64Generation &&
                      m_pRaftLog->snapshotIndex() == u64SnapshotIndexAtExport &&
                      fnNoSuffixAt(u64Boundary);
        if (bExact) {
            const std::optional<uint64_t> optTermAtPublish =
                m_pRaftLog->termAt(u64Boundary);
            bExact = optTermAtPublish.has_value() && *optTermAtPublish == u64Term;
        }
        if (bExact && u64PrevBoundary > 0) {
            try {
                const std::optional<RaftLog::SnapshotFileRecord> optPrevNow =
                    m_pRaftLog->loadSnapshotFile();
                bExact = optPrevNow.has_value() &&
                         optPrevNow->m_desc.m_u64Index == u64PrevBoundary &&
                         optPrevNow->m_desc.m_u64Term == u64PrevTerm &&
                         optPrevNow->m_desc.m_strPath == strPrevPath &&
                         m_pRaftLog->snapshotIndex() == u64PrevBoundary &&
                         m_pRaftLog->snapshotTerm() == u64PrevTerm &&
                         m_leaseSnapshotFile.valid() &&
                         m_leaseSnapshotFile.path() == strPrevPath;
            } catch (const std::exception &) {
                bExact = false;
            }
        } else if (bExact && u64PrevBoundary == 0) {
            bExact = m_pRaftLog->snapshotIndex() == 0 &&
                     m_pRaftLog->snapshotTerm() == 0;
        }
        if (bExact) {
            // 先取得新独立 root（不删文件、无文件 IO），再 finalize。
            leaseNewRoot = m_pRegistry->protectRoot(strNewPath);
            if (!leaseNewRoot.valid() || leaseNewRoot.path() != strNewPath ||
                strNewPath == strPrevPath) {
                bExact = false;
            }
        }
        if (bExact) {
            bPublished = pLog->publishPreparedActivationFileSnapshot(std::move(upPrepared));
            if (bPublished) {
                leaseOldRoot = std::move(m_leaseSnapshotFile);
                m_leaseSnapshotFile = std::move(leaseNewRoot);
                m_u64SnapshotApplied = u64Boundary;
                m_i64LastSnapshotMs = nowMs();
            }
        }
    }
    if (lkRaft.owns_lock()) {
        lkRaft.unlock();
    }
    if (lkApply.owns_lock()) {
        lkApply.unlock();
    }
    if (!bPublished) {
        // 只回收本次唯一、未发布的导出；绝不退休旧 current/pending 文件。
        if (leaseNewRoot.valid()) {
            (void)leaseNewRoot.release(true);
            (void)leaseExport.release(false);
        } else {
            (void)leaseExport.release(true);
        }
        (void)leaseOldScan.release(false);
        drainSnapshotFileReclaimQueue();
        return false;
    }
    // 成功：先替换 root（锁内已完成），锁外释放旧 root（标删）、旧扫描 lease 与新导出 lease。
    (void)leaseOldRoot.release(true);
    (void)leaseOldScan.release(false);
    (void)leaseExport.release(false);
    drainSnapshotFileReclaimQueue();
    logInfo("engine.raft_snapshot", {{"node_id", m_strNodeId},
                                     {"index", u64Boundary}, {"term", u64Term}});
    return true;
}

bool RaftNode::maybeSnapshot() {
    // P4 2C1/2C2b：默认两个测试选择器皆假/空，完全走既有分支与锁序；置位任一时只分派到
    // 固定的两阶段见证发布路径（inline 固定 format2，file 固定 format3）。不改变普通
    // format3/legacy 分支。
    if (m_bActivationInlineSnapshotWitnessForTest ||
        static_cast<bool>(m_fnFinishActivationFileSnapshotForTest)) {
        return maybeSnapshotWithActivationWitness();
    }
    // 自动快照：已应用条数超过上次快照覆盖加阈值，且距上次快照超过最小间隔时才生成。
    //
    // 一致性边界：
    // - apply 在全局锁外执行，导出前先 quiesceApplyLocked() 等在飞条目的状态机写入结束。
    // - 边界取 u64Applied = max(m_u64LastApplied, 已落盘完成边界)。
    // - 导出期间仍持 m_mtxRaft，新的 apply 批次拿不到条目（取条目要这把锁），因此快照
    //   内容与记录的索引严格对应，恢复时不会重复施加快照已包含的条目。
    // - 本函数由定时器线程调用且不持锁进入；quiesce 只用原子计数，不取 m_mtxApply，
    //   不会与 apply 侧形成持锁互等。
    const auto tpSnapshotWaitStart = std::chrono::steady_clock::now();
    std::unique_lock<std::mutex> lkGuard(m_mtxRaft);
    const auto tpSnapshotLocked = std::chrono::steady_clock::now();
    Metrics::instance().observeHistogram(
        "sp_raft_lock_wait_seconds", siteLabel("snapshot"),
        std::chrono::duration<double>(tpSnapshotLocked - tpSnapshotWaitStart).count());
    RaftHoldTimer snapshotHoldTimer("snapshot", tpSnapshotLocked);
    if (m_pRaftLog == nullptr || (!m_fnSnapshot && !m_fnBeginFileSnapshot)) {
        return false;
    }
    // 快照安装未完成时状态机可能处于半恢复状态，导出会生成错误快照。
    // 安装期间正常读取与 apply 都已暂停。
    if (m_bSnapshotInstallPending) {
        return false;
    }
    const uint64_t u64Threshold = m_config.m_u64SnapshotThreshold;
    if (u64Threshold == 0 || m_u64LastApplied < m_u64SnapshotApplied + u64Threshold) {
        return false;
    }
    const int64_t i64Now = nowMs();
    if (i64Now - m_i64LastSnapshotMs <
        static_cast<int64_t>(m_config.m_u64SnapshotMinIntervalMs)) {
        return false;
    }
    // apply 在锁外执行，导出快照前必须等在飞条目结束。
    //
    // 否则快照内容可能包含 u64Applied 之后的命令，恢复时会被重复施加。这里不替换状态机，
    // 只做静止等待。
    quiesceApplyLocked(false);
    // 在飞条目已结束，但已施加、尚未发布 m_u64LastApplied 的那条效果已进入状态机。
    // 快照边界必须取两者较大值，否则恢复时会把该条重复施加。
    const uint64_t u64Applied =
        std::max(m_u64LastApplied, m_u64ApplyCompletedIndex.load(std::memory_order_acquire));
    // 快照边界的 term 必须是 lastApplied 所在日志的任期（Raft §8）。
    //
    // Follower 用 prevLogTerm 与该 term 比对追赶。误用 currentTerm 会造成 term 不一致，
    // 追赶停滞。
    const auto optTerm = m_pRaftLog->termAt(u64Applied);
    if (!optTerm.has_value()) {
        return false;
    }
    const uint64_t u64Term = *optTerm;
    // format:3 文件式导出：锁内 begin 捕获边界与同一个 RocksDB Snapshot，锁外 finish 逐记录
    // 序列化落盘。
    //
    // - 这样导出整份快照不持 m_mtxRaft，长耗时的序列化与写盘被移出锁。
    // - 导出格式受发送能力门控：全体成员确认支持 format:3 且开关允许时才导出 v3 文件。
    //   v3 会清除旧 v2 正文键，若仍有节点只走旧 InstallSnapshot，它将无法被追上。
    // - 否则导出 v2 JSON，保持旧方法与混跑期可发送。
    const bool bUseFileExport =
        m_fnBeginFileSnapshot && m_fnFinishFileSnapshot && chunkedSnapshotSendEnabledLocked();
    if (bUseFileExport) {
        auto handle = m_fnBeginFileSnapshot(u64Applied, u64Term);
        if (handle == nullptr) {
            return false;  // 有导出/恢复在途：本轮跳过
        }
        // 导出开始时捕获发布与安装代次（§5.1），回锁后据此判断这次导出是否已被更新
        // 的安装或发布取代。
        //
        // 边界 term 与当前 term 的差异不是失效判据：换任不改变已应用状态，按两者不同
        // 误弃会丢掉仍然有效的导出。
        const uint64_t u64SnapshotIndexAtExport = m_pRaftLog->snapshotIndex();
        // ---- 锁外：序列化与落盘 ----
        // 先结算持有时长再解锁：序列化/落盘不持锁，不能计入 lock_hold。
        snapshotHoldTimer.stop();
        lkGuard.unlock();
        SnapshotFileDescriptor desc;
        const bool bExported = m_fnFinishFileSnapshot(handle, &desc);
        // 故障注入点：快照文件已导出、但描述符尚未发布就崩溃。
        // 重启后描述符未变（仍指向上一代或没有），导出的文件成为孤儿、由启动清理。
        if (bExported) {
            failpoint("raft_snapshot_after_export");
        }
        if (m_fnTestAfterExportFinish) {
            auto fnHook = std::move(m_fnTestAfterExportFinish);
            m_fnTestAfterExportFinish = nullptr;
            fnHook();
        }
        // §5.1 打断等待环：必须在重新取得 Raft 锁之前结束导出在途状态并交出句柄。
        //
        // - 否则安装线程持 Raft 锁等导出门，导出线程持门等 Raft 锁，两者互等且都不释放。
        // - 成功、失败与异常路径都经过这里。
        // - takeFileRetention 与 releaseExportGate 对无效句柄是空操作。
        SnapshotFileLease lease = handle->takeFileRetention();
        handle->releaseExportGate();
        handle.reset();
        lkGuard.lock();
        snapshotHoldTimer.restart(std::chrono::steady_clock::now());
        bool bPublished = false;
        bool bSuperseded = false;
        if (bExported) {
            // 回锁后确认本次导出未被取代：没有 pending 安装、没有更新的安装开始、没有
            // 更新的描述符发布（快照 index 不倒退）、已应用边界未回退。
            bSuperseded = m_bSnapshotInstallPending || m_u64SnapshotInstallIndex != 0 ||
                          m_pRaftLog->snapshotIndex() != u64SnapshotIndexAtExport ||
                          m_u64LastApplied < u64Applied;
            // 描述符携带边界内的已提交配置。
            //
            // 配置未提交（conf_index 大于 committed）或超出快照边界时省略，由安装侧按
            // 本地 conf 保守处理。
            const RaftConfState conf = m_pRaftLog->confState();
            if (conf.m_bSeeded && conf.m_u64ConfIndex <= u64Applied &&
                (conf.m_u64ConfIndex == 0 ||
                 conf.m_u64CommittedIndex >= conf.m_u64ConfIndex)) {
                desc.m_strConfJson = encodeConfStateJson(conf);
            }
            if (!bSuperseded && m_pRaftLog->saveSnapshotFile(desc, false)) {
                m_u64SnapshotApplied = u64Applied;
                m_i64LastSnapshotMs = nowMs();
                bPublished = true;
                // 描述符已持久化：把本代路径升为根持有，旧代转为待删除（其 unlink 在
                // 锁外由回收队列执行）。保存失败时不动旧根，继续保留旧快照。
                if (!retainSnapshotFileLocked(desc)) {
                    // 描述符已落盘但根保护失败：保留导出句柄的普通引用，避免本轮
                    // 锁外回收删掉描述符正在引用的文件；下轮快照再尝试升级为根保护。
                    SnapshotFileLease leaseOld = std::move(m_leaseSnapshotFile);
                    m_leaseSnapshotFile = std::move(lease);
                    (void)leaseOld.release(true);
                    logWarn("engine.raft_snapshot_publish_protect_failed",
                            {{"node_id", m_strNodeId}, {"path", desc.m_strPath}});
                    return false;
                }
                logInfo("engine.raft_snapshot_file",
                        {{"node_id", m_strNodeId},
                         {"index", u64Applied},
                         {"term", u64Term},
                         {"bytes", desc.m_u64Bytes}});
            }
        }
        // 引用交还与回收（§5.1/§5.2）：unlink 一律在锁外执行。
        //
        // - 只回收这次导出自己产出、且未被任何描述符或安装接管的文件。
        // - 被取代的迟到导出只能释放自己的引用：同名文件可能正是当前描述符或 pending
        //   安装持有的那一份。
        lkGuard.unlock();
        (void)lease.release(bExported && !bPublished && !bSuperseded);
        drainSnapshotFileReclaimQueue();
        return bPublished;
    }
    // format:2 同样把全量 JSON 构造与配置注入移出 Raft 锁。
    //
    // - 数据量增长时这些 CPU 工作可超过选举期限，持锁导出会同时挡住心跳、ACK 与 apply
    //   边界发布。
    // - 与 format:3 共用同一个 MVCC 视图，不暂停后续 apply，也不改变发送格式。
    if (m_fnBeginFileSnapshot && m_fnFinishJsonSnapshot) {
        auto handle = m_fnBeginFileSnapshot(u64Applied, u64Term);
        if (handle == nullptr) {
            return false;
        }
        const uint64_t u64Generation = m_u64ApplyGeneration.load(std::memory_order_acquire);
        const uint64_t u64SnapshotIndexAtExport = m_pRaftLog->snapshotIndex();
        const RaftConfState conf = m_pRaftLog->confState();
        const bool bIncludeConf = conf.m_bSeeded && conf.m_u64ConfIndex <= u64Applied &&
            (conf.m_u64ConfIndex == 0 || conf.m_u64CommittedIndex >= conf.m_u64ConfIndex);
        snapshotHoldTimer.stop();
        lkGuard.unlock();
        std::string strSnapshot = m_fnFinishJsonSnapshot(handle);
        if (!strSnapshot.empty() && bIncludeConf &&
            !injectSnapshotConf(strSnapshot, conf)) {
            strSnapshot.clear();
        }
        // 安装可能持 Raft 锁等待导出门：先释放门，再重新取得 Raft 锁。
        handle->releaseExportGate();
        handle.reset();
        if (strSnapshot.empty()) {
            return false;
        }
        failpoint("raft_snapshot_after_export");
        if (m_fnTestAfterExportFinish) {
            auto fnHook = std::move(m_fnTestAfterExportFinish);
            m_fnTestAfterExportFinish = nullptr;
            fnHook();
        }
        lkGuard.lock();
        snapshotHoldTimer.restart(std::chrono::steady_clock::now());
        if (m_bSnapshotInstallPending || m_u64SnapshotInstallIndex != 0 ||
            m_u64ApplyGeneration.load(std::memory_order_acquire) != u64Generation ||
            m_pRaftLog->snapshotIndex() != u64SnapshotIndexAtExport ||
            m_u64LastApplied < u64Applied) {
            return false;  // 恢复/更新发布已取代本次视图，不得覆盖较新的快照。
        }
        if (!m_pRaftLog->saveSnapshot(strSnapshot, u64Applied, u64Term)) {
            return false;
        }
        m_u64SnapshotApplied = u64Applied;
        m_i64LastSnapshotMs = nowMs();
        logInfo("engine.raft_snapshot", {{"node_id", m_strNodeId},
                                         {"index", u64Applied}, {"term", u64Term}});
        return true;
    }
    // 无两阶段导出回调的嵌入式/历史测试调用方保持旧 JSON 路径。
    if (!m_fnSnapshot) {
        return false;
    }
    const std::string strRawSnapshot = m_fnSnapshot();
    if (strRawSnapshot.empty()) {
        return false;
    }
    std::string strSnapshot = strRawSnapshot;
    // 旧 JSON 路径同样携带边界内的已提交配置：作为额外顶层键，旧恢复器会忽略。
    {
        const RaftConfState conf = m_pRaftLog->confState();
        if (conf.m_bSeeded && conf.m_u64ConfIndex <= u64Applied &&
            (conf.m_u64ConfIndex == 0 ||
             conf.m_u64CommittedIndex >= conf.m_u64ConfIndex) &&
            !injectSnapshotConf(strSnapshot, conf)) {
            return false;
        }
    }
    // 故障注入点：快照已从状态机导出、但尚未原子落盘就崩溃。重启后必须仍与日志一致
    // （要么用旧快照+日志重放，要么用新快照，不允许出现"半份快照"）。
    failpoint("raft_snapshot_after_export");
    if (!m_pRaftLog->saveSnapshot(strSnapshot, u64Applied, u64Term)) {
        return false;
    }
    m_u64SnapshotApplied = u64Applied;
    m_i64LastSnapshotMs = nowMs();
    logInfo("engine.raft_snapshot", {{"node_id", m_strNodeId},
                                     {"index", u64Applied},
                                     {"term", u64Term}});
    return true;
}

void RaftNode::tick() {
    // §5.2：锁外回收队列的驱动点，放在取锁之前。
    //
    // unlink 不得在持 Raft 锁时执行。队列为空（常态）时只是一次空转，退避未到期的条目
    // 也不会重试。
    drainSnapshotFileReclaimQueue();
    // 决策在锁内，动作（网络 I/O 与竞选）在锁外。
    //
    // dispatchReplication 在锁内取状态、锁外入队；becomeCandidate 也会发 RPC。持锁调用会
    // 自锁死。
    bool bHeartbeat = false;
    bool bElection = false;
    bool bRetryInstall = false;
    bool bPending = false;
    bool bResign = false;
    std::function<void()> fnBeforeElection;
    {
        TimedRaftLock lkGuard(m_mtxRaft, "tick");
        const int64_t i64Now = nowMs();
        // 驱逐窗口：到期未送达即放弃，移出集合并记 expired 指标与告警日志。
        //
        // 放在 tick 的公共入口而不是只在 Leader 心跳里：期间退位或装快照时窗口也不会被
        // 无限期保留。集合为空时是常数开销。
        expireEvictionTargetsLocked(i64Now);
        // 快照安装未完成：节点处于恢复中，不竞选、不推进业务。
        //
        // 改为限速地本地重试恢复，不依赖 Leader 重发；恢复完成后才回到正常的竞选与服务。
        if (m_bSnapshotInstallPending) {
            bPending = true;
            if (i64Now >= m_i64NextInstallRetryMs) {
                bRetryInstall = true;
            }
        } else if (m_eRole == RaftRole::kLeader) {
            // check-quorum：Leader 超过判定窗口仍拿不到多数派应答，说明自己很可能被隔离
            // 在少数派。
            //
            // - 必须主动退位，让 readiness 与 confirmLeader 撤销就绪，写流量尽快切到新
            //   Leader，而不是持续接受 propose 却永远拿不到多数派。
            // - 退位是同任期角色切换，term 不涨，不做日志截断，不动 commitIndex。
            if (!hasRecentQuorumLocked(i64Now)) {
                logWarn("engine.raft_quorum_expired",
                        {{"node_id", m_strNodeId},
                         {"term", m_pRaftLog->currentTerm()},
                         {"heartbeat_age_ms", i64Now - m_i64LastHeartbeatMs}});
                bResign = true;
            } else if (i64Now - m_i64LastHeartbeatMs >= kHeartbeatIntervalMs) {
                m_i64LastHeartbeatMs = i64Now;
                bHeartbeat = true;
            }
        } else if (i64Now >= m_i64ElectionDeadlineMs) {
            bElection = true;
            fnBeforeElection = m_fnTestBeforeElection;
        }
        if (bResign) {
            // becomeFollower 在同任期只做角色切换：清 leaderId 并 resetElectionTimer，
            // 正合"退位但不涨任期"的需要。锁内调用（becomeFollower 不加锁）。
            becomeFollower(m_pRaftLog->currentTerm());
        }
    }
    if (bPending) {
        if (bRetryInstall) {
            // 本地重试恢复：retryPendingSnapshotInstall 自行加锁，因此在上面的锁作用域外调用。
            (void)retryPendingSnapshotInstall();
        }
        return;  // pending 期间不竞选、不发心跳
    }
    if (bHeartbeat) {
        dispatchReplication();
        bool bNeedApply = false;
        {
            // site=apply：推进提交仍在锁内，真正的状态机施加在锁外。
            TimedRaftLock lkGuard(m_mtxRaft, "apply");
            if (m_eRole == RaftRole::kLeader) {
                advanceCommitIndex();
                bNeedApply = m_u64LastApplied < m_u64CommitIndex;
            }
        }
        if (bNeedApply) {
            requestApply();  // 不让状态机施加延迟下一轮心跳
        }
        return;
    }
    if (bElection) {
        if (fnBeforeElection) {
            fnBeforeElection();
        }
        becomeCandidate();
    }
}

bool RaftNode::retryPendingSnapshotInstall() {
    // 本地重试恢复：走统一入口 resumePendingInstallLocked，不依赖 Leader 重发。
    //
    // - 入口内含标记校验、sha256 校验、restore、failpoint 与 complete。
    // - 持锁执行不会自锁：restore 内部不取 m_mtxRaft，handleInstallSnapshot 也在持锁下
    //   调用。
    // - 与其它路径的并发由 m_bSnapshotInstallPending 与索引一致性在统一入口内处理。
    bool bRecovered = false;
    uint64_t u64Index = 0;
    {
        std::lock_guard<std::mutex> lkGuard(m_mtxRaft);
        if (!m_bSnapshotInstallPending) {
            return true;  // 已被其它路径完成
        }
        u64Index = m_u64SnapshotInstallIndex;
        if (!resumePendingInstallLocked()) {
            m_i64NextInstallRetryMs = nowMs() + kInstallRetryIntervalMs;
            return false;  // 恢复失败：保持 pending，限速重试
        }
        // 恢复完成：标记里的描述符成为 current，登记根持有；被取代的旧代转为待删除。
        if (!retainPendingInstallFileLocked()) {
            m_i64NextInstallRetryMs = nowMs() + kInstallRetryIntervalMs;
            return false;
        }
        resetElectionTimer();  // 恢复完成：重新进入正常竞选节奏
        bRecovered = true;
    }
    // 锁外回收（unlink 不得在持 Raft 锁时执行）。
    drainSnapshotFileReclaimQueue();
    logInfo("engine.raft_snapshot_install_recovered",
            {{"node_id", m_strNodeId}, {"index", u64Index}});
    return bRecovered;
}

std::optional<RequestVoteReply> RaftNode::handleRequestVote(const RequestVoteArgs &args) {
    TimedRaftLock lkGuard(m_mtxRaft, "rpc");
    RequestVoteReply reply;
    reply.m_u64Term = m_pRaftLog->currentTerm();
    reply.m_bVoteGranted = false;
    // 身份先于任期（raft-membership 设计 §4.10）：候选人不是投票成员时一律拒票。
    //
    // - 不更新任期、不清投票记录、不重置选举定时器。
    // - 反例：先按更高 term 调 becomeFollower 的话，被移除节点只要送出一串自增 term 的
    //   RequestVote 就能把现集群反复逼退，任期被一个非成员单方面抬高。
    // - 顺序固定为身份、任期、日志新旧。
    if (!isVoterLocked(args.m_strCandidateId)) {
        noteNonMemberRejectedLocked("RequestVote", args.m_strCandidateId);
        return reply;
    }
    if (args.m_u64Term < m_pRaftLog->currentTerm()) {
        return reply;
    }
    if (args.m_u64Term > m_pRaftLog->currentTerm()) {
        // 高任期必须持久化并退位；未授票不能推迟选举，否则落后日志的候选人能
        // 用连续高任期请求饿死较新节点的竞选。授票时再按协议重置计时器。
        const int64_t i64ElectionDeadline = m_i64ElectionDeadlineMs;
        becomeFollower(args.m_u64Term);
        m_i64ElectionDeadlineMs = i64ElectionDeadline;
        reply.m_u64Term = m_pRaftLog->currentTerm();
    }
    // 安装未收尾时状态机与日志边界尚未一致：只采纳任期，不授票、不续期。
    // 安装恢复完成后，tick() 才恢复正常竞选。
    if (m_bSnapshotInstallPending) {
        return reply;
    }
    // 本地资格（office fence）：本节点不是"生效且已提交"的投票成员（被移除、纯 learner、
    // 或仅存在于未提交配置）时不授票。放在既有身份/任期/日志校验之后、投票写入之前，
    // 不改变对端 isVoter(id) 判定、不改变任期处理与投票记录语义。
    if (!localEligibleForElectionLocked()) {
        return reply;
    }
    const bool bCanVote =
        m_strVotedFor.empty() || m_strVotedFor == args.m_strCandidateId;
    const uint64_t u64LastIndex = m_pRaftLog->lastIndex();
    const uint64_t u64LastTerm = m_pRaftLog->lastTerm();
    // 候选人的日志必须至少一样新（§5：term 更大，或 term 相同但 index 更大）。
    const bool bUpToDate =
        args.m_u64LastLogTerm > u64LastTerm ||
        (args.m_u64LastLogTerm == u64LastTerm &&
         args.m_u64LastLogIndex >= u64LastIndex);
    if (bCanVote && bUpToDate) {
        m_strVotedFor = args.m_strCandidateId;
        m_pRaftLog->setVotedFor(args.m_strCandidateId);
        reply.m_bVoteGranted = true;
        resetElectionTimer();
    }
    return reply;
}

std::optional<AppendEntriesReply> RaftNode::handleAppendEntries(const AppendEntriesArgs &args) {
    TimedRaftLock lkGuard(m_mtxRaft, "rpc");
    AppendEntriesReply reply;
    reply.m_u64Term = m_pRaftLog->currentTerm();
    reply.m_bSuccess = false;
    // 仅反馈已经同步落盘且已发布的边界；ACK 本身仍不等待状态机施加。
    reply.m_bHasAppliedIndex = true;
    reply.m_u64AppliedIndex = m_u64LastApplied;
    // 身份先于任期（同上）：非投票成员永远不是合法 Leader，其 AppendEntries 一律
    // 拒绝，且不因它携带更高 term 而退位、不重置选举定时器。否则被移除节点可用
    // 伪造的高 term 心跳反复逼退在位 Leader（与 RequestVote 同一条 term inflation 通道）。
    if (!isVoterLocked(args.m_strLeaderId)) {
        noteNonMemberRejectedLocked("AppendEntries", args.m_strLeaderId);
        return reply;
    }
    if (args.m_u64Term < m_pRaftLog->currentTerm()) {
        return reply;
    }
    becomeFollower(args.m_u64Term);
    reply.m_u64Term = m_pRaftLog->currentTerm();
    m_strLeaderId = args.m_strLeaderId;
    resetElectionTimer();

    // 一致性检查：PrevLogIndex/Term 必须匹配（§5）。
    if (args.m_u64PrevLogIndex > m_pRaftLog->lastIndex()) {
        // 日志过短：conflict_term 为 0（没有任期信息），按 conflict_index 回退。
        // 旧 Leader 读到 0 会自动走兼容分支。
        reply.m_u64ConflictIndex = m_pRaftLog->lastIndex() + 1;
        return reply;
    }
    const auto optPrevTerm = m_pRaftLog->termAt(args.m_u64PrevLogIndex);
    if (!optPrevTerm.has_value() || *optPrevTerm != args.m_u64PrevLogTerm) {
        // prevLogIndex 落在本地已压缩区（小于快照边界）时，本端无法校验该位置，但能证明
        // 自己至少拥有到 lastIndex 为止的全部日志与快照。
        //
        // - 必须把前进提示交给 Leader。回 prevLogIndex 会让兼容回退把 nextIndex 停在压缩区
        //   内：Leader 要么永远重发同一段日志，要么改发比本端已应用边界更旧的快照，收到
        //   过期 ACK 后再改发日志，形成发快照、过期 ACK、改发日志、再回退的循环。
        // - 回 lastIndex 加 1 与日志过短同一语义：Leader 下一轮用 prev=lastIndex 重试，该
        //   位置一定是本端可校验的（日志条目或快照边界本身）。
        if (!optPrevTerm.has_value() &&
            args.m_u64PrevLogIndex < m_pRaftLog->snapshotIndex()) {
            reply.m_u64ConflictIndex = m_pRaftLog->lastIndex() + 1;
            return reply;
        }
        reply.m_u64ConflictIndex = args.m_u64PrevLogIndex;
        // 冲突快速回退（Raft §5.3）：回填冲突位置的本端任期与该任期首索引，
        // 让 Leader 一轮跳过整个冲突任期。
        if (optPrevTerm.has_value()) {
            reply.m_u64ConflictTerm = *optPrevTerm;
            // 从 prevLogIndex 向前线性扫描该任期的首个索引；撞到已压缩区（termAt 无值）
            // 或快照边界则保守返回快照索引（线性扫描起步，量大后再实测二分）。
            uint64_t u64First = args.m_u64PrevLogIndex;
            const uint64_t u64Snapshot = m_pRaftLog->snapshotIndex();
            while (u64First > u64Snapshot) {
                const auto optTerm = m_pRaftLog->termAt(u64First - 1);
                if (!optTerm.has_value() || *optTerm != *optPrevTerm) {
                    break;
                }
                --u64First;
            }
            reply.m_u64ConflictFirstIndex = u64First;
        }
        return reply;
    }
    // 在写日志前校验整个配置序列；拒绝的多 pending 后缀不能污染重启现场。
    // 先模拟冲突截断，实际配置回滚只在 append 成功之后发布。
    bool bRollbackPending = false;
    if (m_u64ConfPendingIndex != 0) {
        for (const LogEntry &entry : args.m_vEntries) {
            const auto optLocal = m_pRaftLog->entryAt(entry.m_u64Index);
            if (optLocal.has_value() && optLocal->m_u64Term != entry.m_u64Term &&
                entry.m_u64Index <= m_u64ConfPendingIndex) {
                bRollbackPending = true;
                break;
            }
        }
    }
    const uint64_t u64VerifiedCommit = std::min(args.m_u64LeaderCommit,
        args.m_u64PrevLogIndex + static_cast<uint64_t>(args.m_vEntries.size()));
    if (!args.m_vEntries.empty()) {
        uint64_t u64Pending = bRollbackPending ? 0 : m_u64ConfPendingIndex;
        for (const LogEntry &entry : args.m_vEntries) {
            RaftConfState conf;
            if (!isConfPayload(entry.m_strPayload, &conf)) {
                continue;
            }
            if (conf.m_u64ConfIndex != entry.m_u64Index) {
                reply.m_u64ConflictIndex = entry.m_u64Index;
                return reply;
            }
            if (entry.m_u64Index <= m_confCommitted.m_u64ConfIndex ||
                (u64Pending != 0 && entry.m_u64Index <= u64Pending)) {
                continue;
            }
            if (u64Pending != 0 && u64Pending > u64VerifiedCommit) {
                reply.m_u64ConflictIndex = entry.m_u64Index;
                return reply;
            }
            u64Pending = entry.m_u64Index;
        }
        // 包含历史配置的追平也必须把 Leader 已证明的提交前缀与日志同批落盘。
        //
        // 否则追加后崩溃会把多条已提交配置误恢复成多个 pending 并拒绝启动。conf_state 仍
        // 逐条收尾，启动按 durable commit 重建，不推断未经证明的提交。
        const uint64_t u64BatchCommit = u64VerifiedCommit;
        if (!m_pRaftLog->append(args.m_vEntries, u64BatchCommit)) {
            // 日志落盘失败时不能回复成功。
            //
            // 否则 Leader 会把它计入多数派并提交本节点并未持久化的条目，重启后这些已提交
            // 日志丢失，破坏 RPO。
            logWarn("engine.raft_append_persist_failed", {{"node_id", m_strNodeId}});
            return reply;  // m_bSuccess 保持 false，且不推进 commitIndex
        }
        m_u64CommitIndex = std::max(m_u64CommitIndex, u64BatchCommit);
        if (bRollbackPending) {
            (void)rollbackConfLocked(m_u64ConfPendingIndex);
        }
        if (m_fnTestFollowerAfterAppend) {
            auto fnHook = std::move(m_fnTestFollowerAfterAppend);
            m_fnTestFollowerAfterAppend = nullptr;
            fnHook();
        }
        // 配置条目“追加即生效”（Raft §4.1 单步变更）。一次追日志可以带上
        // 多条历史配置；采纳下一条前，仅允许收尾 Leader 已证明提交的当前 pending。
        // 边界仍受本消息已验证的复制前缀限制，不能用本地未经确认的尾部扩张。
        for (const LogEntry &entry : args.m_vEntries) {
            RaftConfState conf;
            if (!isConfPayload(entry.m_strPayload, &conf)) {
                continue;
            }
            if (m_u64ConfPendingIndex != 0 && m_u64ConfPendingIndex != entry.m_u64Index &&
                m_u64ConfPendingIndex <= u64VerifiedCommit) {
                if (m_u64ConfPendingIndex > m_u64CommitIndex) {
                    if (!m_pRaftLog->setCommitIndex(m_u64ConfPendingIndex)) {
                        logWarn("engine.raft_follower_commit_advance_failed",
                                {{"node_id", m_strNodeId}, {"leader", args.m_strLeaderId},
                                 {"commit_index", m_u64ConfPendingIndex}});
                        reply.m_u64ConflictIndex = entry.m_u64Index;
                        return reply;
                    }
                    m_u64CommitIndex = m_u64ConfPendingIndex;
                }
                if (!commitConfLocked()) {
                    return reply;
                }
            }
            if (!adoptConfEntryLocked(entry.m_u64Index, conf)) {
                reply.m_u64ConflictIndex = entry.m_u64Index;
                return reply;
            }
        }
    }
    // 提交索引不得超过本消息已验证复制的边界（§5，Raft Figure 2 的 index of last new
    // entry）。
    //
    // - 用 min(leaderCommit, lastIndex()) 会把本地尾部一段未经本消息确认、来自已被推翻旧
    //   Leader 的未提交后缀（甚至即将被截断的条目）当作已提交施加，使状态机与 Leader 永久
    //   分叉。
    // - 这里只收紧边界：未随本消息复制来的条目等下次携带时再推进。心跳 100ms 一轮，活性
    //   不受损。
    // - 提交边界只增不减：乱序或重发的旧消息其 prevLogIndex 加条数可能小于当前
    //   commitIndex，此时不得回退，否则已提交已施加的条目会被重新标为未提交。
    if (args.m_u64LeaderCommit > m_u64CommitIndex) {
        const uint64_t u64NewCommit = std::min(
            args.m_u64LeaderCommit,
            args.m_u64PrevLogIndex + static_cast<uint64_t>(args.m_vEntries.size()));
        if (u64NewCommit > m_u64CommitIndex) {
            // 先落盘、成功才推进内存，与 advanceCommitIndex 同一条约束。
            //
            // 内存先走会让 setCommitIndex 的 <= 短路吞掉后续重试，磁盘边界永久停在旧值。
            if (!m_pRaftLog->setCommitIndex(u64NewCommit)) {
                // 日志条目已持久化，但提交边界没有落盘，因此不能回复成功。
                //
                // - 否则 Leader 会以为本节点已跟上提交位置并据此推进多数派。
                // - 回复失败让 Leader 重发同一批，重发幂等。
                // - 同时把已复制边界填进 conflict_index：避免 conflict_term 为 0 的兼容分支
                //   把 nextIndex 拉回 1，让本 peer 长期重传已被压缩的历史。
                logWarn("engine.raft_follower_commit_advance_failed",
                        {{"node_id", m_strNodeId},
                         {"leader", args.m_strLeaderId},
                         {"commit_index", u64NewCommit}});
                reply.m_u64ConflictIndex =
                    args.m_u64PrevLogIndex + static_cast<uint64_t>(args.m_vEntries.size());
                return reply;  // m_bSuccess 保持 false；内存 commitIndex 不前进
            }
            m_u64CommitIndex = u64NewCommit;
        }
    }
    // 配置条目跨过提交边界：持久化 committed 配置（失败则不推进 ACK）。
    if (!commitConfLocked()) {
        reply.m_bSuccess = false;
        return reply;
    }
    // ACK 只证明日志与提交边界已持久化，不要求状态机已经施加。
    //
    // 磁盘施加独立调度，避免 apply 队列把复制回包与下一轮心跳一起阻塞；新鲜读仍等待
    // applied 边界。
    lkGuard.unlock();
    requestApply();
    reply.m_bSuccess = true;
    return reply;
}

bool RaftNode::activationInstallFenceAllowsLocked(bool bFenceInboundLegacy) const {
    if (m_pActivationInstallFenceMetaForTest == nullptr || m_pRaftLog == nullptr) {
        return false;
    }
    // 本 slice 只准入 legacy 入站分类；kActivationPresent 是“必要非充分”，在没有 seal 的
    // 接收片上不当作准入。
    if (!bFenceInboundLegacy) {
        return false;
    }
    // pending 的 in-memory/index 状态或 DURABLE 标记都必须不存在；读失败/损坏失败关闭。
    if (m_bSnapshotInstallPending || m_u64SnapshotInstallIndex != 0) {
        return false;
    }
    try {
        if (m_pRaftLog->pendingSnapshotInstall().has_value()) {
            return false;
        }
    } catch (const std::exception &) {
        return false;
    }
    // 本地原始成对读：两键都必须“成功读取”（非 read-error/超限）；proof 必须 absent，
    // 水位 absent 或严格 legacy 1..11（复用 B3.1 classify）。
    const MetaState::ActivationPairRead pair =
        m_pActivationInstallFenceMetaForTest->readActivationPairEvidence();
    const auto fnMapState = [](MetaState::ActivationKeyReadState eState) {
        switch (eState) {
            case MetaState::ActivationKeyReadState::kPresent:
                return lineage_activation_pair::KeyReadState::kPresent;
            case MetaState::ActivationKeyReadState::kAbsent:
                return lineage_activation_pair::KeyReadState::kAbsent;
            default:
                return lineage_activation_pair::KeyReadState::kReadError;
        }
    };
    const lineage_activation_pair::PairVerdict verdict = lineage_activation_pair::classify(
        lineage_activation_pair::RawKey{fnMapState(pair.m_proof.m_eState),
                                        pair.m_proof.m_strBytes},
        lineage_activation_pair::RawKey{fnMapState(pair.m_watermark.m_eState),
                                        pair.m_watermark.m_strBytes});
    return verdict == lineage_activation_pair::PairVerdict::kAbsent ||
           verdict == lineage_activation_pair::PairVerdict::kLegacyWatermark;
}

bool RaftNode::handleInstallSnapshot(uint64_t u64Term, const std::string &strLeaderId,
                                      uint64_t u64SnapshotIndex, uint64_t u64SnapshotTerm,
                                      const std::string &strSnapshot) {
    // P4 2B2b：测试栅栏启用时，先在锁外做有界入站分类；随后按既有 apply→Raft 锁序，
    // 用 try_lock 获取 apply（忙即失败关闭，不在持 Raft 时等待 apply），并持 apply 穿过
    // 本地判定与整个既有安装路径。默认 null 完全走原分支。
    if (m_pActivationInstallFenceMetaForTest != nullptr) {
        const lineage_activation_snapshot::SnapshotActivationClass eClass =
            lineage_activation_snapshot::classifyInboundInline(strSnapshot, u64SnapshotIndex,
                                                               u64SnapshotTerm);
        const bool bFenceInboundLegacy =
            (eClass == lineage_activation_snapshot::SnapshotActivationClass::kLegacy);
        std::unique_lock<std::mutex> lkApply(m_mtxApply, std::defer_lock);
        if (!lkApply.try_lock()) {
            // 显式让步：apply 忙时不在持 Raft 后再等 apply，因此本分支不处理更高 term。
            logWarn("engine.raft_snapshot_install_fence_busy",
                    {{"node_id", m_strNodeId}, {"index", u64SnapshotIndex}});
            return false;
        }
        TimedRaftLock lkGuard(m_mtxRaft, "rpc");
        return handleInstallSnapshotLocked(u64Term, strLeaderId, u64SnapshotIndex,
                                           u64SnapshotTerm, strSnapshot,
                                           /*bActivationFenceInline=*/true, bFenceInboundLegacy);
    }
    TimedRaftLock lkGuard(m_mtxRaft, "rpc");
    return handleInstallSnapshotLocked(u64Term, strLeaderId, u64SnapshotIndex, u64SnapshotTerm,
                                       strSnapshot, /*bActivationFenceInline=*/false,
                                       /*bFenceInboundLegacy=*/false);
}

bool RaftNode::handleInstallSnapshotLocked(uint64_t u64Term, const std::string &strLeaderId,
                                           uint64_t u64SnapshotIndex, uint64_t u64SnapshotTerm,
                                           const std::string &strSnapshot,
                                           bool bActivationFenceInline, bool bFenceInboundLegacy) {
    if (u64Term < m_pRaftLog->currentTerm()) {
        return false;
    }
    becomeFollower(u64Term);
    m_strLeaderId = strLeaderId;
    // 栅栏门在 pending 恢复、过期 ACK 与任何快照变更之前：本地成对键必须 absent/legacy，
    // 无内存/索引 pending、无 DURABLE 标记，且入站分类必须为 legacy（非准入类一律拒绝）。
    if (bActivationFenceInline) {
        if (!activationInstallFenceAllowsLocked(bFenceInboundLegacy)) {
            logWarn("engine.raft_snapshot_install_fence_refused",
                    {{"node_id", m_strNodeId}, {"index", u64SnapshotIndex}, {"kind", "inline"}});
            return false;
        }
    }
    // 上一次安装未收尾（收尾落盘失败或恢复失败）时，必须先把它完成，不能因快照边界
    // 已推进而提前 ACK。
    //
    // 否则该节点会带着半恢复状态对 Leader 谎报安装成功，而 MetaState 永远停在旧状态。
    // 收尾成功后也不直接返回，不得拿旧安装成功替代这次请求：
    // - 这次不新于已恢复状态时按过期确认。
    // - 这次更新时继续完整的安装协议。
    // - 这次安装失败时必须返回失败。
    if (m_bSnapshotInstallPending) {
        if (!resumePendingInstallLocked()) {
            logWarn("engine.raft_snapshot_install_resume_failed", {{"node_id", m_strNodeId}});
            return false;  // 仍未完成：绝不 ACK
        }
        // 上一次可能是文件安装：其描述符成为 current，登记根持有（本函数全程持锁，
        // 锁外回收由下一次 tick 驱动）。
        if (!retainPendingInstallFileLocked()) {
            logWarn("engine.raft_snapshot_pending_file_protect_failed",
                    {{"node_id", m_strNodeId}});
            return false;
        }
        resetElectionTimer();
    }
    // 拒绝过期快照：索引不高于已应用/已快照边界时，本节点状态不比快照旧。
    // 直接 ACK（返回 true）让 Leader 停止重发，但绝不覆盖更新后的本地状态。
    if (u64SnapshotIndex <= m_u64LastApplied ||
        u64SnapshotIndex <= m_pRaftLog->snapshotIndex()) {
        return true;
    }
    // 校验快照内容（可解析、索引/任期有效）。内容非法不得进入安装流程。
    if (strSnapshot.empty() || u64SnapshotIndex == 0) {
        logWarn("engine.raft_snapshot_invalid", {{"node_id", m_strNodeId}});
        return false;
    }
    // 旧 JSON 路径：不携带 conf 的旧快照在已变更节点上拒绝；携带时校验形状与边界，
    // 安装或恢复后再采纳。
    std::string strConfJson;
    std::string strConfError;
    if (!extractSnapshotConf(strSnapshot, strConfJson, strConfError)) {
        logWarn("engine.raft_snapshot_conf_invalid",
                {{"node_id", m_strNodeId}, {"error", strConfError}});
        return false;
    }
    if (strConfJson.empty()) {
        if (m_pRaftLog->confState().m_u64ConfIndex > 0) {
            logWarn("engine.raft_snapshot_conf_missing", {{"node_id", m_strNodeId}});
            return false;
        }
    } else {
        RaftConfState conf;
        if (!parseConfStateJson(strConfJson, &conf, &strConfError)) {
            logWarn("engine.raft_snapshot_conf_invalid",
                    {{"node_id", m_strNodeId}, {"error", strConfError}});
            return false;
        }
        if (conf.m_u64ConfIndex > u64SnapshotIndex) {
            logWarn("engine.raft_snapshot_conf_beyond_index", {{"node_id", m_strNodeId}});
            return false;
        }
        // 与完成入口相同的窄形状判据：committed_index 非 0 时必须等于 conf_index。
        // 在预落盘前拒绝，避免写入一个必然无法完成的 pending。
        if (conf.m_u64CommittedIndex != 0 &&
            conf.m_u64CommittedIndex != conf.m_u64ConfIndex) {
            logWarn("engine.raft_snapshot_conf_committed_unsupported",
                    {{"node_id", m_strNodeId},
                     {"conf_index", conf.m_u64ConfIndex},
                     {"committed_index", conf.m_u64CommittedIndex}});
            return false;
        }
    }
    // 先验证：若快照配置比持久化已提交配置旧，且安装会丢弃承载该配置条目的日志后缀，
    // 必须在这里拒绝，不能落盘后再按索引保留一个条目已消失的 conf。
    if (installSnapshotWouldDropPersistedConfLocked(u64SnapshotIndex, u64SnapshotTerm,
                                                    strConfJson)) {
        logWarn("engine.raft_snapshot_install_conf_rejected", {{"node_id", m_strNodeId}});
        return false;
    }
    // 安装协议：两个 RocksDB 库的写入不是原子事务，用持久化安装标记加可重入恢复跨越
    // 两库之间的时间窗口。
    //
    // 第一步：Raft 库同一批次持久化快照正文、边界、冲突后缀处理结果与安装未完成标记。
    // 此后无论是否崩溃，重启都能据标记重建。
    if (!m_pRaftLog->saveSnapshotForInstall(strSnapshot, u64SnapshotIndex, u64SnapshotTerm)) {
        logWarn("engine.raft_snapshot_save_failed", {{"node_id", m_strNodeId}});
        return false;
    }
    // 安装记录（正文、边界、冲突后缀截断、标记）已落盘，先进入 pending 状态，再采纳快照
    // 携带的已提交配置。
    //
    // 顺序不能颠倒：采纳失败（conf_state 落盘失败）必须保持 pending，由 tick 重试或重启
    // 按标记重入恢复。否则会带着旧 conf 继续服务，把重发的同一快照当成过期而 ACK，
    // MetaState 再也追不上。
    m_bSnapshotInstallPending = true;
    m_u64SnapshotInstallIndex = u64SnapshotIndex;
    if (!adoptSnapshotConfLocked(strConfJson)) {
        return false;
    }
    // 故障注入点：Raft 安装记录已落盘、MetaState 恢复之前崩溃。
    failpoint("snapshot_install_after_raft_record_before_restore");
    // 故障注入点：快照携带的 conf 已落盘、MetaState 尚未恢复。
    //
    // 重启后 conf_state 必须已等于快照携带值，而不是安装前的旧配置，并由安装标记重入
    // 恢复 MetaState。conf 与安装记录是同一持久化窗口的产物，不允许只出现一半。
    failpoint("membership_install_conf_before_restore");
    // 后续步骤：恢复 MetaState、收尾并发布内存边界，走统一入口并含 sha256 校验。
    // 仅本次栅栏 inline 请求在其门已通过、且刚刚在同一调用内写入安装标记后，才允许恢复；
    // 之前遗留的 pending 一律由 resume 的栅栏守卫拒绝。
    if (!resumePendingInstallLocked(bActivationFenceInline)) {
        // 安装未完成：保持 m_bSnapshotInstallPending，暂停读取与 apply，由后续重试或
        // 重启路径的标记重入恢复。绝不 ACK（返回 false）。
        return false;
    }
    resetElectionTimer();
    return true;
}

bool RaftNode::installSnapshotFile(const SnapshotFileDescriptor &desc, uint64_t u64Term,
                                   const std::string &strLeaderId, uint64_t u64SnapshotIndex,
                                   uint64_t u64SnapshotTerm) {
    // P4 2B2c 栅栏：真实的本地不可变文件路径。先在**两把锁之外**取得一个有效的
    // 非删除 inner lease，再对**同一描述符**做有界 classifyInboundFile；随后按 apply→Raft
    // 锁序 try_lock apply、取 Raft，在栅栏门通过后复用既有文件安装主体。
    if (m_pActivationInstallFenceMetaForTest != nullptr) {
        if (m_pRegistry == nullptr || desc.m_strPath.empty()) {
            logWarn("engine.raft_snapshot_install_fence_refused",
                    {{"node_id", m_strNodeId}, {"kind", "file-no-registry"},
                     {"index", u64SnapshotIndex}});
            return false;
        }
        SnapshotFileLease lease = m_pRegistry->acquire(desc.m_strPath);
        if (!lease.valid()) {
            logWarn("engine.raft_snapshot_install_fence_refused",
                    {{"node_id", m_strNodeId}, {"kind", "file-no-lease"},
                     {"index", u64SnapshotIndex}});
            return false;
        }
        // 栅栏文件路径要求显式 commit==boundary；stageSnapshotFileBytes 已从头部回填，
        // 直接调用方也必须提供有效描述符（本路径不回退读头）。
        if (desc.m_u64Index != u64SnapshotIndex || desc.m_u64Term != u64SnapshotTerm ||
            desc.m_u64CommitIndex == 0 || desc.m_u64CommitIndex != u64SnapshotIndex) {
            logWarn("engine.raft_snapshot_install_fence_refused",
                    {{"node_id", m_strNodeId}, {"kind", "file-coords"},
                     {"index", u64SnapshotIndex}});
            (void)lease.release(false);  // inner 只归还引用，不删除调用方文件
            return false;
        }
        const lineage_activation_snapshot::SnapshotActivationClass eClass =
            lineage_activation_snapshot::classifyInboundFile(desc);
        const bool bFenceInboundLegacy =
            (eClass == lineage_activation_snapshot::SnapshotActivationClass::kLegacy);
        std::unique_lock<std::mutex> lkApply(m_mtxApply, std::defer_lock);
        if (!lkApply.try_lock()) {
            // 私有让步：apply 忙时本 fixture 路径不在持 Raft 后再等 apply，故不处理更高 term。
            logWarn("engine.raft_snapshot_install_fence_busy",
                    {{"node_id", m_strNodeId}, {"index", u64SnapshotIndex}, {"kind", "file"}});
            (void)lease.release(false);
            return false;
        }
        bool bInstalled = false;
        bool bCompletedSuccess = false;
        {
            TimedRaftLock lkGuard(m_mtxRaft, "rpc");
            bInstalled = installSnapshotFileLocked(desc, u64Term, strLeaderId, u64SnapshotIndex,
                                                   u64SnapshotTerm,
                                                   /*bActivationFenceFile=*/true,
                                                   bFenceInboundLegacy, &bCompletedSuccess);
        }
        // 安装主体已结束：先释放 apply，再做引用归还与锁外 drain（不得在持锁时 unlink）。
        lkApply.unlock();
        // inner lease 不标记删除，直接调用方的文件仍归其所有；self-staged 路径由外层
        // leaseStage 按安装结果决定删除。
        (void)lease.release(false);
        if (bCompletedSuccess) {
            drainSnapshotFileReclaimQueue();
        }
        return bInstalled;
    }
    bool bInstalled = false;
    bool bCompletedSuccess = false;
    {
        std::lock_guard<std::mutex> lkGuard(m_mtxRaft);
        bInstalled = installSnapshotFileLocked(desc, u64Term, strLeaderId, u64SnapshotIndex,
                                               u64SnapshotTerm,
                                               /*bActivationFenceFile=*/false,
                                               /*bFenceInboundLegacy=*/false,
                                               &bCompletedSuccess);
    }
    // 保持原 reclaim cadence：仅原实现到达“安装完成”终点时才 drain；stale ACK/早退不 drain。
    if (bCompletedSuccess) {
        drainSnapshotFileReclaimQueue();
    }
    return bInstalled;
}

bool RaftNode::installSnapshotFileLocked(const SnapshotFileDescriptor &desc, uint64_t u64Term,
                                         const std::string &strLeaderId, uint64_t u64SnapshotIndex,
                                         uint64_t u64SnapshotTerm, bool bActivationFenceFile,
                                         bool bFenceInboundLegacy, bool *pbCompletedSuccess) {
    if (pbCompletedSuccess != nullptr) {
        *pbCompletedSuccess = false;
    }
    if (u64Term < m_pRaftLog->currentTerm()) {
        return false;
    }
    becomeFollower(u64Term);
    m_strLeaderId = strLeaderId;
    if (bActivationFenceFile) {
        if (!activationInstallFenceAllowsLocked(bFenceInboundLegacy)) {
            logWarn("engine.raft_snapshot_install_fence_refused",
                    {{"node_id", m_strNodeId}, {"index", u64SnapshotIndex}, {"kind", "file"}});
            return false;
        }
    }
        // 上一次安装未收尾：先完成它，绝不因"边界已推进"而提前 ACK。
        if (m_bSnapshotInstallPending) {
            if (!resumePendingInstallLocked()) {
                logWarn("engine.raft_snapshot_install_resume_failed",
                        {{"node_id", m_strNodeId}});
                return false;
            }
            // 上一代安装已收尾：其描述符引用的文件成为 current，旧代转为待删除。
            if (!retainPendingInstallFileLocked()) {
                logWarn("engine.raft_snapshot_pending_file_protect_failed",
                        {{"node_id", m_strNodeId}});
                return false;
            }
            resetElectionTimer();
        }
        // 拒绝过期快照：索引不高于已应用或已快照边界时直接 ACK，不覆盖更新后的本地状态。
        if (u64SnapshotIndex <= m_u64LastApplied ||
            u64SnapshotIndex <= m_pRaftLog->snapshotIndex()) {
            return true;
        }
        // 描述符必须与请求边界一致（§5.6.3：边界不一致一律拒绝）。
        if (u64SnapshotIndex == 0 || desc.m_strPath.empty() || desc.m_u64Bytes == 0 ||
            desc.m_strSha256.empty() || desc.m_u64Index != u64SnapshotIndex ||
            desc.m_u64Term != u64SnapshotTerm) {
            logWarn("engine.raft_snapshot_file_invalid", {{"node_id", m_strNodeId}});
            return false;
        }
        if (!m_fnRestoreFileSnapshot) {
            logWarn("engine.raft_snapshot_file_restore_unavailable",
                    {{"node_id", m_strNodeId}});
            return false;
        }
        // 先校验描述符里 conf 的形状，不落盘；非法即拒收。
        if (!desc.m_strConfJson.empty()) {
            RaftConfState conf;
            std::string strConfError;
            if (!parseConfStateJson(desc.m_strConfJson, &conf, &strConfError)) {
                logWarn("engine.raft_snapshot_conf_invalid",
                        {{"node_id", m_strNodeId}, {"error", strConfError}});
                return false;
            }
            if (conf.m_u64ConfIndex > u64SnapshotIndex) {
                logWarn("engine.raft_snapshot_conf_beyond_index",
                        {{"node_id", m_strNodeId}, {"conf_index", conf.m_u64ConfIndex}});
                return false;
            }
            if (conf.m_u64CommittedIndex != 0 &&
                conf.m_u64CommittedIndex != conf.m_u64ConfIndex) {
                logWarn("engine.raft_snapshot_conf_committed_unsupported",
                        {{"node_id", m_strNodeId},
                         {"conf_index", conf.m_u64ConfIndex},
                         {"committed_index", conf.m_u64CommittedIndex}});
                return false;
            }
        } else {
            const RaftConfState localConf = m_pRaftLog->confState();
            if (localConf.m_u64ConfIndex > 0) {
                logWarn("engine.raft_snapshot_conf_missing", {{"node_id", m_strNodeId}});
                return false;
            }
        }
        // 先验证：快照配置更旧且安装会丢弃承载其条目的后缀时拒绝，绝不先落盘再按索引保留。
        if (installSnapshotWouldDropPersistedConfLocked(u64SnapshotIndex, u64SnapshotTerm,
                                                        desc.m_strConfJson)) {
            logWarn("engine.raft_snapshot_install_conf_rejected", {{"node_id", m_strNodeId}});
            return false;
        }
        // 第一步：Raft 库在同一 sync 批次持久化文件描述符、边界、冲突后缀处理结果与安装
        // 标记。
        //
        // 正文已由调用方先 durable（stageSnapshotFileBytes）；commit_index 由描述符从文件
        // 头部回填，在 saveSnapshotFile 内完成。
        if (!m_pRaftLog->saveSnapshotFile(desc, true)) {
            logWarn("engine.raft_snapshot_file_save_failed", {{"node_id", m_strNodeId}});
            return false;
        }
        // 描述符与安装标记已同批落盘：先进入 pending，再采纳 conf，崩溃后由 resume 从标记
        // 重入。
        //
        // 采纳失败必须保持 pending，不能被后续重发当成过期而 ACK。
        m_bSnapshotInstallPending = true;
        m_u64SnapshotInstallIndex = u64SnapshotIndex;
        if (!adoptSnapshotConfLocked(desc.m_strConfJson)) {
            return false;
        }
        // 故障注入点：Raft 安装记录已落盘、MetaState 恢复之前崩溃。
        failpoint("snapshot_install_after_raft_record_before_restore");
        // 故障注入点：快照携带的 conf 已落盘（在安装记录之后、MetaState 恢复之前），安装
        // 标记同时存在。
        //
        // 重启后 conf_state 必须已等于快照携带值，并由标记重入恢复 MetaState。不允许出现
        // conf 已切换但安装记录丢失，或记录在而 conf 未切换。
        failpoint("membership_install_conf_before_restore");
        // 仅同一新 file 栅栏请求在其门已通过、且刚写入自己的标记后允许 resume；
        // 之前遗留的 pending 一律由 resume 的栅栏守卫拒绝。
        if (!resumePendingInstallLocked(bActivationFenceFile)) {
            return false;  // 安装未完成：保持 pending，绝不 ACK
        }
        // 描述符已持久化且恢复收尾：新文件升为根持有，被取代的旧代转为待删除。
        //
        // unlink 必须等持有者释放 Raft 锁之后执行；wrapper 在锁外 drain。
        if (!retainSnapshotFileLocked(desc)) {
            logWarn("engine.raft_snapshot_install_protect_failed",
                    {{"node_id", m_strNodeId}, {"path", desc.m_strPath}});
            (void)preserveSnapshotInstallPendingLocked(desc);
            return false;
        }
        resetElectionTimer();
        if (pbCompletedSuccess != nullptr) {
            *pbCompletedSuccess = true;  // 仅原实现到达完成终点：wrapper 才 drain
        }
        return true;
}

bool RaftNode::stageAndInstallSnapshotFile(const std::string &strBody, uint64_t u64Term,
                                           const std::string &strLeaderId,
                                           uint64_t u64SnapshotIndex, uint64_t u64SnapshotTerm) {
    // P4 2B2c 栅栏：self-staged 文件路径允许真实安装，但必须存在可用的 SnapshotFileRegistry
    // （外层 staging 引用与内层非删除引用都要求有效）；chunk ingress 仍在本 slice 之前拒绝。
    const bool bActivationFenceFile = (m_pActivationInstallFenceMetaForTest != nullptr);
    if (bActivationFenceFile && m_pRegistry == nullptr) {
        logWarn("engine.raft_snapshot_install_fence_refused",
                {{"node_id", m_strNodeId}, {"kind", "stage-file-no-registry"},
                 {"index", u64SnapshotIndex}});
        return false;
    }
    // 把完整正文写入本地不可变文件（分块 RPC 的接收端在最后一块后、fsync/改名完成后
    // 走这一步；该入口由测试或后续接收线程调用）。
    SnapshotFileDescriptor desc;
    std::string strError;
    if (!stageSnapshotFileBytes(snapshotDirForRoot(m_config.m_pathRoot), strBody,
                                u64SnapshotIndex, u64SnapshotTerm, &desc, &strError)) {
        logWarn("engine.raft_snapshot_file_stage_failed",
                {{"node_id", m_strNodeId}, {"error", strError}});
        return false;
    }
    // done 落盘到交给安装之间的 staging 窗口：文件也必须由引用保护，否则期间一次
    // 锁外回收就会删掉即将安装的文件（安装成功后由描述符的根持有接管）。
    SnapshotFileLease leaseStage = guardStagedSnapshotFile(desc);
    if (m_pRegistry != nullptr && !leaseStage.valid()) {
        logWarn("engine.raft_snapshot_stage_protect_failed",
                {{"node_id", m_strNodeId}, {"path", desc.m_strPath}});
        if (m_pRegistry != nullptr) {
            (void)m_pRegistry->discardUnprotected(desc.m_strPath);
            drainSnapshotFileReclaimQueue();
        }
        return false;
    }
    const bool bInstalled =
        installSnapshotFile(desc, u64Term, strLeaderId, u64SnapshotIndex, u64SnapshotTerm);
    releaseStagedSnapshotFile(std::move(leaseStage), bInstalled);
    return bInstalled;
}

bool RaftNode::handleInstallSnapshotChunked(const SnapshotChunkMessage &msg) {
    // P4 2B2d：私有栅栏模式允许真实分块 staging，并在 done 块复用既有的受保护
    // `installSnapshotFile` 文件安装路径；默认 null 完全走原分支/原顺序。
    //
    // 早退边界（在任何 term 处理/staging 之前）：无 registry 或声明的 total bytes 为 0/超过
    // scanner 上限时直接拒绝。该早退不推进 term，也不创建/修改接收会话；报告为事实性让步。
    const bool bActivationFenceChunk = (m_pActivationInstallFenceMetaForTest != nullptr);
    if (bActivationFenceChunk) {
        if (m_pRegistry == nullptr) {
            logWarn("engine.raft_snapshot_install_fence_refused",
                    {{"node_id", m_strNodeId}, {"kind", "chunk-no-registry"},
                     {"index", msg.m_u64SnapshotIndex}});
            return false;
        }
        if (msg.m_u64TotalSize == 0 ||
            msg.m_u64TotalSize > lineage_activation_snapshot::kMaxFilePairScanBytes) {
            logWarn("engine.raft_snapshot_install_fence_refused",
                    {{"node_id", m_strNodeId}, {"kind", "chunk-overbudget"},
                     {"index", msg.m_u64SnapshotIndex}, {"bytes", msg.m_u64TotalSize}});
            return false;
        }
    }
    // 接收端无开关兼容该请求形状。协议按 §6.1 的两阶段进行：
    // ① 锁内：任期裁决（低 term 拒绝；更高 term 按统一 Raft 规则持久化 term 并转
    // Follower）→ 过期判定（已发布边界）；
    // ② 锁外：接收器内部校验与 IO（身份/元数据/大小/offset/会话一致性）；
    // ③ 回锁：复核 term 与会话代次未变，才确认本块并（done 块）进入安装。
    //
    // 锁序：接收器内部锁与 Raft 锁不得互相等待。①不调用接收器方法，②不取 Raft 锁
    // （接收器内的测试缝回调也只允许 receiver→raft 一个方向），③读会话代次在取
    // Raft 锁之前完成；因此不存在环。
    if (m_upChunkReceiver == nullptr) {
        return false;
    }
    bool bStale = false;
    {
        TimedRaftLock lkGuard(m_mtxRaft, "rpc");
        if (msg.m_u64Term < m_pRaftLog->currentTerm()) {
            return false;  // 低任期：不确认，让 Leader 收到失败后自行降级/重试
        }
        if (msg.m_u64Term > m_pRaftLog->currentTerm()) {
            // 更高 term 按统一 Raft 规则处理：持久化 term 并转 Follower。
            //
            // 正文校验与任期推进是两件事：不能因正文非法继续以旧 term 当 Leader 运行，也
            // 不能因任期推进而跳过正文校验。
            becomeFollower(msg.m_u64Term);
        }
        // pending 优先于过期成功（§6.2）：合法请求必须先检查并恢复 pending。
        //
        // 恢复或收尾落盘失败时继续返回失败。不能凭这次索引不新就把半恢复状态 ACK 成已
        // 安装：Leader 会据此推进 matchIndex，而本节点的状态机永远停在旧状态。
        //
        // P4 2B2d 栅栏：禁止 opportunistic resume；任何 in-memory/index/durable pending
        //（含读取失败/损坏）都失败关闭，且发生在 receiver mutation/stale ACK 之前。
        if (bActivationFenceChunk) {
            if (m_bSnapshotInstallPending || m_u64SnapshotInstallIndex != 0) {
                logWarn("engine.raft_snapshot_install_fence_refused",
                        {{"node_id", m_strNodeId}, {"kind", "chunk-pending"},
                         {"index", msg.m_u64SnapshotIndex}});
                return false;
            }
            try {
                if (m_pRaftLog->pendingSnapshotInstall().has_value()) {
                    logWarn("engine.raft_snapshot_install_fence_refused",
                            {{"node_id", m_strNodeId}, {"kind", "chunk-durable-marker"},
                             {"index", msg.m_u64SnapshotIndex}});
                    return false;
                }
            } catch (const std::exception &) {
                logWarn("engine.raft_snapshot_install_fence_refused",
                        {{"node_id", m_strNodeId}, {"kind", "chunk-marker-read"},
                         {"index", msg.m_u64SnapshotIndex}});
                return false;
            }
        } else if (m_bSnapshotInstallPending) {
            const uint64_t u64PendingIndex = m_u64SnapshotInstallIndex;
            if (!resumePendingInstallLocked()) {
                logWarn("engine.raft_snapshot_install_resume_failed",
                        {{"node_id", m_strNodeId}, {"index", u64PendingIndex}});
                Metrics::instance().increment("sp_snapshot_install_recovery_failed_total");
                return false;
            }
            // 上一次可能是文件安装：其描述符成为 current，登记根持有（本作用域持锁，
            // 锁外回收由下一次 tick 驱动）。
            if (!retainPendingInstallFileLocked()) {
                logWarn("engine.raft_snapshot_pending_file_protect_failed",
                        {{"node_id", m_strNodeId}});
                return false;
            }
            resetElectionTimer();
        }
        // 过期索引直接确认且不覆盖本地状态（§5.6.2）。
        //
        // - 过期快照不值得接收整份正文，直接 ACK 让 Leader 停止重发。
        // - 会话丢弃在锁外做，不得持 Raft 锁去等接收器锁。
        // - 过期块不构成 Leader 联系，因此不续期。
        // - 只有 pending 已完成，才能依据已发布的 lastApplied 与已完成的快照边界做这个
        //   判定。
        bStale = msg.m_u64SnapshotIndex <= m_u64LastApplied ||
                 msg.m_u64SnapshotIndex <= m_pRaftLog->snapshotIndex();
    }
    const uint64_t u64EpochBefore = m_upChunkReceiver->sessionEpoch();
    if (bStale) {
        // 栅栏模式不在分类/安装之前对过期正文 ACK；保守拒绝且不触碰接收会话。
        if (bActivationFenceChunk) {
            logWarn("engine.raft_snapshot_install_fence_refused",
                    {{"node_id", m_strNodeId}, {"kind", "chunk-stale"},
                     {"index", msg.m_u64SnapshotIndex}});
            return false;
        }
        m_upChunkReceiver->reset();  // 丢弃可能存在的在途会话（该快照已过期）
        return true;                 // 过期：确认且不覆盖本地状态
    }
    const SnapshotChunkOutcome outcome =
        bActivationFenceChunk ? m_upChunkReceiver->receiveFenced(msg)
                              : m_upChunkReceiver->receive(msg);
    const uint64_t u64EpochAfter = m_upChunkReceiver->sessionEpoch();
    if (!outcome.m_bAccepted) {
        // 被拒（身份、元数据、大小、offset、会话不符）：既不确认也不续期。
        //
        // 非法块不能靠重试无限阻止选举；Leader 会从 offset 0 重发。
        logWarn("engine.raft_snapshot_chunk_rejected",
                {{"node_id", m_strNodeId},
                 {"index", msg.m_u64SnapshotIndex},
                 {"error", outcome.m_strError}});
        // 失败分类与"过期已成功"分开计数：分块接收失败、恢复失败、完成标记落盘失败
        // 是三种不同的未完成原因，合并会把缺陷掩盖成正常路径。
        Metrics::instance().increment("sp_snapshot_chunk_rejected_total");
        return false;
    }
    // 栅栏专用：post-receive 拒绝时回收**本次完成收据自己的唯一** .sp3 文件；必须在
    // Raft/接收器锁之外、且在返回前完成。discardUnprotected 对仍被引用/根持有的路径拒绝，
    // 因而不会删除 current/pending 文件。
    const auto fnReclaimFencedOutcome = [this, bActivationFenceChunk](
                                            const SnapshotChunkOutcome &fencedOutcome) {
        if (!bActivationFenceChunk || !fencedOutcome.m_bInstallReady ||
            m_pRegistry == nullptr || fencedOutcome.m_desc.m_strPath.empty()) {
            return;
        }
        if (m_pRegistry->discardUnprotected(fencedOutcome.m_desc.m_strPath)) {
            drainSnapshotFileReclaimQueue();
        }
    };
    bool bPostReceiveOk = true;
    {
        TimedRaftLock lkGuard(m_mtxRaft, "rpc");
        // 锁外 IO 期间任期已推进（换任/收到更高 term）：本次是迟到块，不得确认；新
        // Leader 会用新任期从 offset 0 重发。
        if (msg.m_u64Term != m_pRaftLog->currentTerm()) {
            logWarn("engine.raft_snapshot_chunk_late_term",
                    {{"node_id", m_strNodeId},
                     {"msg_term", msg.m_u64Term},
                     {"current_term", m_pRaftLog->currentTerm()}});
            bPostReceiveOk = false;
        } else {
            // 会话代次复核：本次接收只应让代次前进 0（续块）或 1（新建会话）。不一致说明
            // 锁外 IO 期间会话已被其它块替换，本次确认不属于当前会话。
            const uint64_t u64EpochExpected =
                u64EpochBefore + (outcome.m_bSessionStarted ? 1U : 0U);
            if (u64EpochAfter != u64EpochExpected) {
                logWarn("engine.raft_snapshot_chunk_session_replaced",
                        {{"node_id", m_strNodeId},
                         {"epoch_before", u64EpochBefore},
                         {"epoch_after", u64EpochAfter}});
                bPostReceiveOk = false;
            } else if (bActivationFenceChunk) {
                // P4 2B2d：锁外 receive 期间若有 pending（内存/索引/durable）出现，绝不在
                // 栅栏下 ACK 或派发 done 安装；读取失败/损坏同样失败关闭。
                if (m_bSnapshotInstallPending || m_u64SnapshotInstallIndex != 0) {
                    logWarn("engine.raft_snapshot_install_fence_refused",
                            {{"node_id", m_strNodeId}, {"kind", "chunk-pending-after-receive"},
                             {"index", msg.m_u64SnapshotIndex}});
                    bPostReceiveOk = false;
                } else {
                    try {
                        if (m_pRaftLog->pendingSnapshotInstall().has_value()) {
                            logWarn("engine.raft_snapshot_install_fence_refused",
                                    {{"node_id", m_strNodeId},
                                     {"kind", "chunk-marker-after-receive"},
                                     {"index", msg.m_u64SnapshotIndex}});
                            bPostReceiveOk = false;
                        }
                    } catch (const std::exception &) {
                        logWarn("engine.raft_snapshot_install_fence_refused",
                                {{"node_id", m_strNodeId},
                                 {"kind", "chunk-marker-read-after-receive"},
                                 {"index", msg.m_u64SnapshotIndex}});
                        bPostReceiveOk = false;
                    }
                }
                // 锁外接收期间快照可能被本地已应用边界追上：栅栏下不在分类/安装之前 ACK
                // 过期正文，保守拒绝并回收本次唯一文件。
                if (bPostReceiveOk &&
                    (msg.m_u64SnapshotIndex <= m_u64LastApplied ||
                     msg.m_u64SnapshotIndex <= m_pRaftLog->snapshotIndex())) {
                    logWarn("engine.raft_snapshot_install_fence_refused",
                            {{"node_id", m_strNodeId},
                             {"kind", "chunk-stale-after-receive"},
                             {"index", msg.m_u64SnapshotIndex}});
                    bPostReceiveOk = false;
                }
            }
        }
        if (bPostReceiveOk) {
            // 只有通过校验的块才构成 Leader 联系并重置选举期限（§6.1）：发送侧据"接收块
            // 能续期"才可跳过该 peer 的普通心跳。
            m_strLeaderId = msg.m_strLeaderId;
            resetElectionTimer();
        }
    }
    if (!bPostReceiveOk) {
        fnReclaimFencedOutcome(outcome);
        return false;
    }
    if (!outcome.m_bInstallReady) {
        // 中间块：ACK 只表示本块这次被接受，不承诺跨重启。
        // 安装是否完成由 done 块的成功 ACK 表示。
        return true;
    }
    // done 块：文件已 fsync、原子改名，目录也已 fsync 到不可变路径。
    //
    // - 随后进入安装（描述符、标记、分批恢复），与旧路径共用 installSnapshotFile 的协议
    //   语义。
    // - staging 窗口（会话已关闭到安装接管之间）同样持保留引用：这期间没有任何描述符
    //   引用该文件，不能靠它恰好还没被标记待删除来保证存活。
    SnapshotFileLease leaseStage = guardStagedSnapshotFile(outcome.m_desc);
    if (m_pRegistry != nullptr && !leaseStage.valid()) {
        logWarn("engine.raft_snapshot_stage_protect_failed",
                {{"node_id", m_strNodeId}, {"path", outcome.m_desc.m_strPath}});
        bool bDurablePending = false;
        if (bActivationFenceChunk) {
            TimedRaftLock lkGuard(m_mtxRaft, "rpc");
            try {
                bDurablePending = m_pRaftLog->pendingSnapshotInstall().has_value();
            } catch (const std::exception &) {
                bDurablePending = true;  // 读失败：保守保留现场
            }
        }
        if (m_pRegistry != nullptr && !bDurablePending) {
            (void)m_pRegistry->discardUnprotected(outcome.m_desc.m_strPath);
            drainSnapshotFileReclaimQueue();
        }
        return false;
    }
    const bool bInstalled = installSnapshotFile(outcome.m_desc, msg.m_u64Term, msg.m_strLeaderId,
                                               msg.m_u64SnapshotIndex, msg.m_u64SnapshotTerm);
    if (bActivationFenceChunk && !bInstalled) {
        // 失败后若已有 durable 安装标记（可能来自本次文件安装的 retain 失败或并发现场），
        // 只归还外层引用、不标记删除；该文件可能正被 pending 恢复接管。
        bool bDurablePending = false;
        {
            TimedRaftLock lkGuard(m_mtxRaft, "rpc");
            try {
                bDurablePending = m_pRaftLog->pendingSnapshotInstall().has_value();
            } catch (const std::exception &) {
                bDurablePending = true;
            }
        }
        if (bDurablePending) {
            (void)leaseStage.release(false);
            drainSnapshotFileReclaimQueue();
            return false;
        }
    }
    releaseStagedSnapshotFile(std::move(leaseStage), bInstalled);
    return bInstalled;
}

bool RaftNode::chunkedSnapshotSendEnabledLocked() const {
    // 生成门控：① 配置允许（SNAPSHOT_SEND_FORMAT=3）；② 全体远端 peer 已
    // 上报支持 format:3 分块快照（最大格式/新 RPC/CF schema 三项）。缺一即走旧格式与旧
    // 方法。未上报的 peer 缺失于表 → 不达标 → fail-closed 继续旧路径。
    //
    // 这只决定**新快照的导出格式**：已有 format:3 描述符的发送按目标单独判定，
    // 不能被一个离线/旧版本成员阻断健康节点追赶。
    if (m_config.m_u32SnapshotSendFormat < kSnapshotLocalMaxFormat) {
        return false;
    }
    for (const std::string &strPeer : replicationPeersLocked()) {
        if (strPeer == m_strNodeId) {
            continue;
        }
        const auto iter = m_mapPeerSnapshotCapabilities.find(strPeer);
        if (iter == m_mapPeerSnapshotCapabilities.end() || !iter->second.supportsFormat3Chunked()) {
            return false;
        }
    }
    return true;
}

bool RaftNode::snapshotV3SendableToPeerLocked(const std::string &strPeer) const {
    // 已有 format:3 描述符没有内联正文；能否发送只取决于**该目标**显式上报的能力。
    // 不读取当前生成门（SNAPSHOT_SEND_FORMAT）也不要求其它成员可达：生成策略与已有
    // 描述符的可发送性必须分开。
    const auto iter = m_mapPeerSnapshotCapabilities.find(strPeer);
    return iter != m_mapPeerSnapshotCapabilities.end() && iter->second.supportsFormat3Chunked();
}

void RaftNode::refreshPeerSnapshotCapabilities() {
    // 需要能力表的两种情况：配置允许生成 format:3；或本地已有 format:3 描述符（可能来自
    // 回滚前/旧配置）。后者不读取当前生成门——已有描述符的可发送性不应被生成策略限制。
    bool bNeedCapabilities = m_config.m_u32SnapshotSendFormat >= kSnapshotFormat;
    if (!bNeedCapabilities) {
        std::lock_guard<std::mutex> lkGuard(m_mtxRaft);
        if (m_pRaftLog != nullptr) {
            try {
                const auto optRecord = m_pRaftLog->loadSnapshotFile();
                bNeedCapabilities =
                    optRecord.has_value() && !optRecord->m_desc.m_strPath.empty() &&
                    optRecord->m_desc.m_u64Index == m_pRaftLog->snapshotIndex() &&
                    optRecord->m_desc.m_u64Term == m_pRaftLog->snapshotTerm();
            } catch (const std::exception &) {
                bNeedCapabilities = false;
            }
        }
    }
    if (!bNeedCapabilities || m_pTransport == nullptr) {
        return;
    }
    // 捕获 Leader 身份与任期：结果只在同一 eRole/leaderEpoch/term 内发布，避免跨任期
    // 把旧应答写进新领导代际的能力表。
    uint64_t u64LeaderEpoch = 0;
    uint64_t u64Term = 0;
    std::vector<std::string> vPeers;
    {
        std::lock_guard<std::mutex> lkGuard(m_mtxRaft);
        if (m_eRole != RaftRole::kLeader || m_pRaftLog == nullptr) {
            return;
        }
        u64LeaderEpoch = m_u64LeaderEpoch;
        u64Term = m_pRaftLog->currentTerm();
        for (const std::string &strPeer : replicationPeersLocked()) {
            if (strPeer != m_strNodeId) {
                vPeers.push_back(strPeer);
            }
        }
    }
    // 串行、有界：每个 peer 一次带 transport 自身截止的只读 RPC，不新增无界线程。
    std::map<std::string, SnapshotCapabilities> mapCaps;
    for (const std::string &strPeer : vPeers) {
        try {
            const auto optCaps = m_pTransport->membershipSnapshotCapabilities(strPeer);
            if (optCaps.has_value()) {
                mapCaps[strPeer] = *optCaps;
            }
        } catch (const std::exception &) {
            // 该目标本轮按未上报处理；不放弃其它目标。
        } catch (...) {
        }
    }
    {
        std::lock_guard<std::mutex> lkGuard(m_mtxRaft);
        // 领导身份/任期/代际已变化：丢弃本轮结果。不要清空能力表——可能已有新任期
        // 的 refresh 先完成并发布了新 cache；清空会把新结果误删。新领导代际在
        // becomeLeader 时已清空旧表。
        if (m_eRole != RaftRole::kLeader || m_u64LeaderEpoch != u64LeaderEpoch ||
            m_pRaftLog == nullptr || m_pRaftLog->currentTerm() != u64Term) {
            return;
        }
        // 整体替换：不可达/未上报的 peer 从表中消失（fail-closed 按旧能力）。已有 v3
        // 描述符仍只按存活目标的能力发送，不因这个成员缺失而阻断其它目标。
        m_mapPeerSnapshotCapabilities = std::move(mapCaps);
    }
}

bool RaftNode::adoptSnapshotConfLocked(const std::string &strConfJson) {
    if (strConfJson.empty()) {
        const RaftConfState localConf = m_pRaftLog->confState();
        if (localConf.m_u64ConfIndex > 0) {
            logWarn("engine.raft_snapshot_conf_missing", {{"node_id", m_strNodeId}});
            return false;
        }
        return true;
    }
    RaftConfState conf;
    std::string strConfError;
    if (!parseConfStateJson(strConfJson, &conf, &strConfError)) {
        logWarn("engine.raft_snapshot_conf_invalid",
                {{"node_id", m_strNodeId}, {"error", strConfError}});
        return false;
    }
    // 安装/恢复的边界由快照决定：同索引 0 冲突时快照 cluster baseline 必须胜出，不能
    // 被本地 join-learner provisional seed 覆盖；同索引 >0 异内容或更旧快照配置的降级由
    // 共享合并核心统一裁决。
    return applySnapshotConfBaselineLocked(conf, /*bSnapshotWinsAtEqualSeed=*/true);
}

bool RaftNode::resumePendingInstallLocked(bool bValidatedActivationFenceInstall) {
    // P4 2B2b：栅栏启用时，任何**先前遗留**的 pending（start/tick/历史请求）都必须失败关闭：
    // 保留标记、不做 restore；只有同一新 inline 请求在其门已通过并刚写入标记后传入
    // `true` 才允许继续。
    if (m_pActivationInstallFenceMetaForTest != nullptr && !bValidatedActivationFenceInstall) {
        bool bHavePending = m_bSnapshotInstallPending || m_u64SnapshotInstallIndex != 0;
        if (!bHavePending && m_pRaftLog != nullptr) {
            try {
                bHavePending = m_pRaftLog->pendingSnapshotInstall().has_value();
            } catch (const std::exception &) {
                return false;
            }
        }
        if (bHavePending) {
            logWarn("engine.raft_snapshot_install_fence_refused",
                    {{"node_id", m_strNodeId}, {"kind", "resume"}, {"pending", 1}});
            return false;  // 保留标记/现场，绝不据此恢复
        }
        return true;  // 无 pending：无事可做
    }
    // 统一的可重入恢复：三处调用点此前各写一份，handleInstallSnapshot
    // 那一份漏了 sha256 校验，使"JSON 能解析但正文损坏"的快照被静默恢复。
    // 这里集中实现，全部走同一套校验与收尾。
    if (!m_bSnapshotInstallPending) {
        return true;
    }
    const uint64_t u64Index = m_u64SnapshotInstallIndex;
    const auto optMarker = m_pRaftLog->pendingSnapshotInstall();
    if (!optMarker.has_value() || optMarker->m_u64Index == 0 ||
        optMarker->m_strSha256.empty()) {
        logWarn("engine.raft_snapshot_install_marker_invalid", {{"node_id", m_strNodeId}});
        return false;  // 标记损坏：不据此恢复
    }
    if (optMarker->isFile()) {
        // format:3：标记引用已校验的不可变文件。
        //
        // - 先校验文件存在且大小一致，代价 O(1)，不读整份正文。
        // - 随后按描述符安装：用有界 WriteBatch 清空并重建全部六个 CF。
        // - 恢复必须可重复执行，崩溃后依标记从头清空重建；过程中不暴露半份 MetaState。
        if (!m_fnRestoreFileSnapshot) {
            logWarn("engine.raft_snapshot_file_restore_unavailable", {{"node_id", m_strNodeId}});
            return false;
        }
        if (!m_pRaftLog->snapshotMatchesMarker(*optMarker)) {
            logWarn("engine.raft_snapshot_install_corrupt",
                    {{"node_id", m_strNodeId}, {"index", u64Index}});
            return false;  // 文件缺失/大小不符：拒绝，绝不据此"恢复成功"
        }
        // 标记已在盘上；若持久化配置更新且承载它的后缀已被本次安装丢弃，fail-closed，
        // 不进入恢复/ACK（保留标记与现场）。
        if (installSnapshotWouldDropPersistedConfLocked(optMarker->m_u64Index,
                                                        optMarker->m_u64Term,
                                                        optMarker->m_desc.m_strConfJson)) {
            logWarn("engine.raft_snapshot_install_conf_rejected", {{"node_id", m_strNodeId}});
            return false;
        }
        // 恢复会整体替换 MetaState，必须等在飞 apply 结束并递增代次。
        //
        // 在飞条目跨代次时不发布边界，其施加减本就会被恢复覆盖。
        quiesceApplyLocked(true);
        // 文件安装内部会重新核对头部边界与 total_sha256；失败保留标记与文件（保持 pending）。
        if (!m_fnRestoreFileSnapshot(optMarker->m_desc, optMarker->m_u64Index,
                                     optMarker->m_u64Term)) {
            logWarn("engine.raft_snapshot_file_restore_failed",
                    {{"node_id", m_strNodeId}, {"index", u64Index}});
            return false;
        }
        // 恢复成功后采纳快照携带的 conf：在写完成标记之前落盘，崩溃重入时重复采纳是幂等的。
        if (!adoptSnapshotConfLocked(optMarker->m_desc.m_strConfJson)) {
            return false;
        }
        // 共同完成入口：在清标记/ACK/服务前，按真实 retained suffix 与 durable commit
        // 重建同源配置尾（已有 pending 或已提交的新配置都恢复）。失败保持标记。
        {
            const uint64_t u64ConfBoundary =
                std::min(std::max(m_pRaftLog->commitIndex(), optMarker->m_u64Index),
                         m_pRaftLog->lastIndex());
            m_u64CommitIndex = std::max(m_u64CommitIndex, u64ConfBoundary);
            if (!replayRetainedConfEntriesLocked(u64ConfBoundary)) {
                logWarn("engine.raft_snapshot_conf_replay_failed", {{"node_id", m_strNodeId}});
                return false;
            }
        }
        // 故障注入点：MetaState 已恢复、完成标记清除之前崩溃。
        failpoint("snapshot_install_after_restore_before_complete");
        if (!m_pRaftLog->completeSnapshotInstall(optMarker->m_u64Index)) {
            logWarn("engine.raft_snapshot_install_complete_failed", {{"node_id", m_strNodeId}});
            Metrics::instance().increment("sp_snapshot_install_complete_persist_failed_total");
            return false;
        }
        m_u64CommitIndex = std::max(m_u64CommitIndex, optMarker->m_u64Index);
        m_u64LastApplied = optMarker->m_u64Index;
        m_u64ApplyCompletedIndex.store(optMarker->m_u64Index, std::memory_order_release);
        m_bSnapshotInstallPending = false;
        m_u64SnapshotInstallIndex = 0;
        return true;
    }
    const auto optSnapshot = m_pRaftLog->loadSnapshot();
    if (!optSnapshot.has_value()) {
        logWarn("engine.raft_snapshot_install_unavailable", {{"node_id", m_strNodeId}});
        return false;  // 安装依据不可用：保持 pending、持续拒绝服务
    }
    if (!m_pRaftLog->snapshotMatchesMarker(*optMarker)) {
        // 快照正文与标记 sha256 不一致（损坏或位翻转）：拒绝，不据此恢复成功。
        logWarn("engine.raft_snapshot_install_corrupt",
                {{"node_id", m_strNodeId}, {"index", u64Index}});
        return false;
    }
    // 先解析快照携带的 conf 并在恢复前做落盘前语义检查：更新已提交配置的承载条目若
    // 已随安装丢失，则 fail-closed（保留标记，不 ACK/服务）。
    std::string strConfJson;
    std::string strConfError;
    if (!extractSnapshotConf(*optSnapshot, strConfJson, strConfError)) {
        logWarn("engine.raft_snapshot_conf_invalid",
                {{"node_id", m_strNodeId}, {"error", strConfError}});
        return false;
    }
    if (installSnapshotWouldDropPersistedConfLocked(optMarker->m_u64Index, optMarker->m_u64Term,
                                                    strConfJson)) {
        logWarn("engine.raft_snapshot_install_conf_rejected", {{"node_id", m_strNodeId}});
        return false;
    }
    // 恢复整体替换 MetaState，必须先等在飞 apply 结束。
    quiesceApplyLocked(true);
    // 用已持久化的快照恢复 MetaState。恢复必须可重复执行：restoreSnapshotJson 是
    // 整体替换（先删旧键再写快照），重复恢复得到同一状态。
    if (!m_fnRestore || !m_fnRestore(*optSnapshot)) {
        logWarn("engine.raft_snapshot_restore_failed", {{"node_id", m_strNodeId}});
        return false;
    }
    // 恢复成功后采纳快照正文携带的 conf：崩溃重入重复采纳是幂等的。
    if (!adoptSnapshotConfLocked(strConfJson)) {
        logWarn("engine.raft_snapshot_conf_restore_failed",
                {{"node_id", m_strNodeId}, {"error", strConfError}});
        return false;
    }
    // 共同完成入口：清标记/ACK/服务前重建同源配置尾（见文件分支同段）。
    {
        const uint64_t u64ConfBoundary =
            std::min(std::max(m_pRaftLog->commitIndex(), optMarker->m_u64Index),
                     m_pRaftLog->lastIndex());
        m_u64CommitIndex = std::max(m_u64CommitIndex, u64ConfBoundary);
        if (!replayRetainedConfEntriesLocked(u64ConfBoundary)) {
            logWarn("engine.raft_snapshot_conf_replay_failed", {{"node_id", m_strNodeId}});
            return false;
        }
    }
    // 故障注入点：MetaState 已恢复、完成标记清除之前崩溃。
    failpoint("snapshot_install_after_restore_before_complete");
    // 同步推进 lastApplied 与提交边界并清除安装标记。
    //
    // 失败则安装仍未完成，内存边界不发布，避免两库停在不一致状态。
    if (!m_pRaftLog->completeSnapshotInstall(optMarker->m_u64Index)) {
        logWarn("engine.raft_snapshot_install_complete_failed", {{"node_id", m_strNodeId}});
        Metrics::instance().increment("sp_snapshot_install_complete_persist_failed_total");
        return false;
    }
    // commitIndex 只增不减：pending 期间可能已收过 AppendEntries 把
    // commitIndex 推高（apply 被挡但边界已持久化），此处不得回退。
    m_u64CommitIndex = std::max(m_u64CommitIndex, optMarker->m_u64Index);
    m_u64LastApplied = optMarker->m_u64Index;
    m_u64ApplyCompletedIndex.store(optMarker->m_u64Index, std::memory_order_release);
    m_bSnapshotInstallPending = false;
    m_u64SnapshotInstallIndex = 0;
    return true;
}

void RaftNode::appendProposeBatch() {
    // 一个调用者代其余等待者追加，只合并已经排队的命令，不增加批量等待时间。
    //
    // 此锁覆盖 durable append 到锁外派发，后续批次不得抢先 fsync。
    TimedRaftLock lkAppend(m_mtxProposeAppend, "propose_append");
    // 控制尚未施加的本地日志窗口，避免批量追加远超单线程施加能力。
    //
    // - 等待时释放 Raft 锁，不阻塞心跳、复制确认与施加发布。
    // - 容量等待与本条结果共用 1s 施加预算，不套用尚未开始的复制 300ms 预算。
    // - 半窗口批次允许下一批的复制与前一批的施加重叠，避免每次都等窗口完全排空。
    std::vector<std::shared_ptr<PendingPropose>> vBatch;
    vBatch.reserve(kMaxProposeBatch);
    {
        std::lock_guard<std::mutex> lkQueue(m_mtxProposeQueue);
        uint64_t u64Bytes = 0;
        while (!m_dequeProposeQueue.empty() && vBatch.size() < kMaxProposeBatch) {
            const uint64_t u64NextBytes = m_dequeProposeQueue.front()->m_strCommand.size();
            if (!vBatch.empty() && (u64Bytes >= kAppendEntriesByteBudget ||
                u64NextBytes > kAppendEntriesByteBudget - u64Bytes)) {
                break;
            }
            vBatch.push_back(std::move(m_dequeProposeQueue.front()));
            m_dequeProposeQueue.pop_front();
            u64Bytes += u64NextBytes;
        }
        m_nProposeWaiting.fetch_sub(vBatch.size());
    }
    if (vBatch.empty()) {
        return;
    }
    const auto tpBatchStart = std::chrono::steady_clock::now();
    const auto tpApplyDeadline = tpBatchStart + std::chrono::milliseconds(kApplyWaitMs);
    bool bPersisted = false;
    uint64_t u64FirstIndex = 0;
    uint64_t u64Term = 0;
    uint64_t u64Epoch = 0;
    // P3：是否按"未决成员配置"过滤了本批的受约束命令；只在最终 Raft 锁内取样后置位。
    bool bRejectGuarded = false;
    // 本批是否含有 P3 受约束命令（逐条分类结果存在 PendingPropose 上）。
    const bool bHasGuarded =
        std::any_of(vBatch.begin(), vBatch.end(),
                    [](const std::shared_ptr<PendingPropose> &proposal) {
                        return proposal->m_bGuarded;
                    });
    const bool bHasAppendIdentity =
        std::any_of(vBatch.begin(), vBatch.end(),
                    [](const std::shared_ptr<PendingPropose> &proposal) {
                        return proposal->m_bHasAppendIdentity;
                    });
    // 唯一的完成路径：按原批顺序写入元数据，接受者用连续索引。
    //
    // - 被掩码拒绝的条目：标记完成但不持久化（propose 返回既有 nullopt）。
    // - 其余条目：写回连续索引；只有 append 成功才标记已持久化。
    // - 只在调用方已释放 Raft 锁之后执行；锁内绝不取队列锁或派发。
    // **唯一**的逐条接受掩码：P3 受约束拒绝与 B2.4 凭证拒绝都写进同一组槽位，
    // emission 与完成路径只读同一份数据，避免多处镜像漂移。
    // - 固定容量覆盖本批上限（kMaxProposeBatch），因此不需要额外堆分配。
    // - 在 `fnComplete` **之外**初始化与填充；默认 1＝接受。
    std::array<unsigned char, kMaxProposeBatch> vAccepted{};
    vAccepted.fill(1);
    const auto fnAccepted = [&vAccepted](size_t nIndex) { return vAccepted[nIndex] != 0; };
    // append 时捕获的状态机代次：随条目写回等待项，供 opt-in 精确核账拒绝快照代次替换。
    uint64_t u64ApplyGeneration = 0;
    const auto fnComplete = [&](bool bSuccess) {
        size_t nAcceptedIndex = 0;
        {
            std::lock_guard<std::mutex> lkQueue(m_mtxProposeQueue);
            for (size_t n = 0; n < vBatch.size(); ++n) {
                auto &proposal = *vBatch[n];
                if (!fnAccepted(n)) {
                    proposal.m_bPersisted = false;  // 与 P3 同型：完成但不持久化、不占索引
                    proposal.m_bCompleted = true;
                    continue;
                }
                proposal.m_u64Index = u64FirstIndex + nAcceptedIndex;
                proposal.m_u64Term = u64Term;
                proposal.m_u64Epoch = u64Epoch;
                proposal.m_u64ApplyGeneration = u64ApplyGeneration;
                proposal.m_tpApplyDeadline = tpApplyDeadline;
                proposal.m_bPersisted = bSuccess;
                proposal.m_bCompleted = true;
                ++nAcceptedIndex;
            }
        }
        m_cvProposeQueue.notify_all();
    };
    try {
        std::function<void()> fnBeforeDispatch;
        const auto fnHasRoomLocked = [&] {
            const uint64_t u64Last = m_pRaftLog->lastIndex();
            const uint64_t u64Pending = u64Last - std::min(u64Last, m_u64LastApplied);
            if (u64Pending > kApplyAdmissionWindow - vBatch.size()) return false;
            const int64_t i64Now = nowMs();
            for (auto &[strPeer, progress] : m_mapPeerApplyProgress) {
                if (!progress.m_bActive || !isVoterLocked(strPeer)) continue;
                if (i64Now - progress.m_i64ProgressMs >= kPeerApplyProgressTimeoutMs) {
                    progress.m_bActive = false;
                    Metrics::instance().increment("sp_raft_peer_apply_capacity_expired_total");
                    logWarn("engine.raft_peer_apply_capacity_expired",
                            {{"node_id", m_strNodeId}, {"peer", strPeer},
                             {"term", m_pRaftLog->currentTerm()}, {"last_index", u64Last},
                             {"peer_applied", progress.m_u64Applied},
                             {"progress_idle_ms", i64Now - progress.m_i64ProgressMs},
                             {"action", "release_soft_capacity"}});
                    continue;
                }
                const uint64_t u64PeerPending =
                    u64Last - std::min(u64Last, progress.m_u64Applied);
                if (u64PeerPending > kPeerApplyAdmissionWindow - vBatch.size()) {
                    Metrics::instance().increment("sp_raft_peer_apply_capacity_blocked_checks_total");
                    return false;
                }
            }
            return true;
        };
        bool bAdmitted = true;
        {
            std::unique_lock<std::mutex> lkWait(m_mtxRaft);
            bool bProgressStarted = false;
            bool bWaitLogged = false;
            while (!m_bSnapshotInstallPending && m_eRole == RaftRole::kLeader &&
                   !m_bApplyHalted.load() &&
                   (m_bApplyPublishPending.load(std::memory_order_acquire) || !fnHasRoomLocked())) {
                if (!bProgressStarted) {
                    // 新 Leader 可能继承未派发的长前缀；不能等施加容量却不
                    // 启动已有日志的复制（无 ticker 的嵌入式用法也必须前进）。
                    lkWait.unlock();
                    dispatchReplication();
                    {
                        TimedRaftLock lkProgress(m_mtxRaft, "propose");
                        if (m_eRole == RaftRole::kLeader && !m_bSnapshotInstallPending) {
                            advanceCommitIndex();
                        }
                    }
                    requestApply();
                    lkWait.lock();
                    bProgressStarted = true;
                    continue;
                }
                // 超时返回前也要重新检查条件：被调度/取锁延迟的等待者
                // 不能把已释放的容量误报为失败。虚假唤醒不延长固定期限。
                // 定期复核停止推进副本的软容量租约；不延长原来的施加期限。
                const auto tpWake = std::min(tpApplyDeadline,
                    std::chrono::steady_clock::now() + std::chrono::milliseconds(20));
                const bool bReady = m_cvApplied.wait_until(lkWait, tpWake, [&] {
                    return m_bSnapshotInstallPending || m_eRole != RaftRole::kLeader ||
                        m_bApplyHalted.load() ||
                        (!m_bApplyPublishPending.load(std::memory_order_acquire) &&
                         fnHasRoomLocked());
                });
                // 每批等待至多记录一次；给出可关联的边界，避免只看总体延迟猜根因。
                if (!bWaitLogged && elapsedSeconds(tpBatchStart) >= 0.05) {
                    bWaitLogged = true;
                    Json jsPeers = Json::array();
                    const int64_t i64Now = nowMs();
                    for (const auto &[strPeer, progress] : m_mapPeerApplyProgress) {
                        if (!isVoterLocked(strPeer)) continue;
                        jsPeers.push_back({{"peer", strPeer}, {"applied", progress.m_u64Applied},
                            {"active", progress.m_bActive},
                            {"progress_idle_ms", i64Now - progress.m_i64ProgressMs}});
                    }
                    logWarn("engine.raft_peer_apply_admission_slow",
                            {{"node_id", m_strNodeId}, {"term", m_pRaftLog->currentTerm()},
                             {"last_index", m_pRaftLog->lastIndex()},
                             {"commit_index", m_u64CommitIndex}, {"last_applied", m_u64LastApplied},
                             {"batch_size", vBatch.size()}, {"peer_window", kPeerApplyAdmissionWindow},
                             {"publish_pending", m_bApplyPublishPending.load()},
                             {"capacity_ready", bReady}, {"peers", jsPeers},
                             {"elapsed_ms", elapsedSeconds(tpBatchStart) * 1000.0}});
                }
                if (!bReady) {
                    if (std::chrono::steady_clock::now() < tpApplyDeadline) {
                        // 背压期间仍发送受原 20ms 节流约束的复制/心跳，取得
                        // 新 applied 反馈；不能等新业务追加才刷新容量。
                        lkWait.unlock();
                        dispatchReplication();
                        lkWait.lock();
                        continue;
                    }
                    bAdmitted = false;
                    Metrics::instance().incrementLabeled("sp_raft_propose_failed_total",
                        "reason=\"admission_timeout\"", static_cast<int64_t>(vBatch.size()));
                    logWarn("engine.raft_propose_timeout",
                            {{"node_id", m_strNodeId}, {"phase", "admission"},
                             {"batch_size", vBatch.size()},
                             {"last_index", m_pRaftLog->lastIndex()},
                             {"commit_index", m_u64CommitIndex},
                             {"last_applied", m_u64LastApplied},
                             {"elapsed_ms", elapsedSeconds(tpBatchStart) * 1000.0}});
                    break;
                }
            }
        }
        {
            TimedRaftLock lkGuard(m_mtxRaft, "propose");
            // 重新取锁后复核；等待期间换任或进入安装/故障状态绝不能继续追加。
            if (bAdmitted && !m_bSnapshotInstallPending && m_eRole == RaftRole::kLeader &&
                !m_bApplyHalted.load() && fnHasRoomLocked()) {
                // P3：与追加同一次 m_mtxRaft 内取样一次成员配置（不调 lineageAppendContext()/
                // confState()）。非零即未决（含"日志已提交但配置落盘失败"），保守拒绝受约束命令。
                // 自动 Placement 追加身份也在同一次取样内核对；快照安装/未决配置/租约代际
                // 任一变化都拒绝，不等待、不重试、不降级。
                RaftNode::LineageAppendContext ctxAppend;
                bool bHaveAppendContext = false;
                if (bHasGuarded || bHasAppendIdentity) {
                    fillLineageAppendContextLocked(&ctxAppend);
                    bHaveAppendContext = true;
                    if (bHasGuarded) {
                        bRejectGuarded = ctxAppend.m_u64ConfPendingIndex != 0;
                    }
                }
                u64Term = m_pRaftLog->currentTerm();
                u64Epoch = m_u64LeaderEpoch;
                u64ApplyGeneration = m_u64ApplyGeneration.load(std::memory_order_acquire);
                u64FirstIndex = m_pRaftLog->lastIndex() + 1;
                // 接受者保持原相对顺序，索引连续；被拒绝的 cv13 不占索引。
                // 本地追加分类（QC 语义）：只在真正进入 RaftLog::append 的接受条目上
                // 保守推进 kKnownNotAppended → kMaybeAppended → kAppended；被掩码拒绝的
                // 条目从未触达日志，保持 kKnownNotAppended 以便调用方安全重试/转发。
                std::vector<LogEntry> vEntries;
                vEntries.reserve(vBatch.size());
                // 在同一个锁定临界区内（readiness 门已通过）填满**唯一**的接受掩码：
                // 先按 P3 的未决配置结果排除受约束条目，再按凭证（owner/命令字节/令牌/截止）
                // 排除未通过复核的测试条目。普通提交在两者下都保持接受。
                bool bActivationAdmitted = false;
                size_t nActivationSlot = vBatch.size();
                size_t nAppendIdentityRejected = 0;
                for (size_t n = 0; n < vBatch.size(); ++n) {
                    const auto &proposal = *vBatch[n];
                    if (bRejectGuarded && proposal.m_bGuarded) {
                        vAccepted[n] = 0;
                        continue;
                    }
                    if (proposal.m_bHasAppendIdentity) {
                        const bool bIdentityOk =
                            bHaveAppendContext && ctxAppend.m_bIsLeader &&
                            !ctxAppend.m_bSnapshotInstallPending &&
                            ctxAppend.m_u64ConfPendingIndex == 0 &&
                            ctxAppend.m_confCommitted.m_bSeeded &&
                            ctxAppend.m_confCommitted.m_u64ConfIndex ==
                                ctxAppend.m_confCommitted.m_u64CommittedIndex &&
                            (!ctxAppend.m_bHaveActiveConf ||
                             ctxAppend.m_u64ActiveConfIndex ==
                                 ctxAppend.m_confCommitted.m_u64CommittedIndex) &&
                            proposal.m_u64ExpectedTerm == u64Term &&
                            proposal.m_u64ExpectedLeaderEpoch == u64Epoch &&
                            proposal.m_u64ExpectedConfIndex ==
                                ctxAppend.m_confCommitted.m_u64CommittedIndex;
                        if (!bIdentityOk) {
                            vAccepted[n] = 0;
                            ++nAppendIdentityRejected;
                            continue;
                        }
                    }
                    if (proposal.m_upProbePermit == nullptr) continue;  // 普通提交不受影响
                    const bool bOk =
                        proposal.m_upProbePermit->m_pOwner == this &&
                        proposal.m_upProbePermit->m_strCommand == proposal.m_strCommand &&
                        lineageProbeTokenMatchesLockedForTest(
                            proposal.m_upProbePermit->m_token,
                            proposal.m_upProbePermit->m_tpDeadline);
                    if (!bOk) {
                        vAccepted[n] = 0;
                        continue;
                    }
                    if (!proposal.m_bActivationProbe) continue;  // B2.4 固定 cv1 路径不变
                    // P4 3A1：激活候选必须在同一临界区内通过密封预激活准入。
                    if (!activationProbeAdmissionLocked(proposal, vBatch.size() == 1,
                                                        u64FirstIndex)) {
                        vAccepted[n] = 0;
                        continue;
                    }
                    bActivationAdmitted = true;
                    nActivationSlot = n;
                }
                for (size_t n = 0; n < vBatch.size(); ++n) {
                    if (!fnAccepted(n)) continue;  // 被拒：不占索引
                    vEntries.push_back(
                        {u64Term, u64FirstIndex + vEntries.size(), vBatch[n]->m_strCommand});
                }
                if (nAppendIdentityRejected > 0) {
                    Metrics::instance().increment(
                        "sp_raft_propose_append_identity_rejected_total",
                        static_cast<int64_t>(nAppendIdentityRejected));
                }
                if (bActivationAdmitted) {
                    // P4 3A1 最终截止复核：本批次此前已完成本地 Raft+Meta 读取与 LogEntry
                    // 构造；这里在同一 m_mtxRaft 内、紧邻 latch/append，且中间无任何 I/O。
                    // 拒绝时清空接受掩码与已构造条目：不占索引、不派发、不记指标、不置闩锁。
                    const auto tpDeadlineNow =
                        vBatch[nActivationSlot]->m_upProbePermit->m_tpDeadline;
                    const auto tpNow = std::chrono::steady_clock::now();
                    if (!(tpDeadlineNow > tpNow) ||
                        !(tpDeadlineNow <= tpNow + std::chrono::seconds(5))) {
                        vAccepted[nActivationSlot] = 0;
                        bActivationAdmitted = false;
                        // 激活准入只允许独占单条批次；此时 vEntries 仅含该激活条目。
                        vEntries.clear();
                    }
                }
                if (!vEntries.empty()) {
                    // 进入 append 前先保守标记“可能已追加”：append 返回 false 或抛异常时
                    // 磁盘结果不确定，调用方不得把本次失败当成确定未追加而重发。
                    // 只标记本批最终接受、真正进入 vEntries 的条目；被掩码拒绝的条目
                    // 从未触达日志，保持 kKnownNotAppended。
                    for (size_t n = 0; n < vBatch.size(); ++n) {
                        if (!fnAccepted(n)) continue;
                        vBatch[n]->m_eDisposition = ProposeAppendDisposition::kMaybeAppended;
                    }
                    // 一次性闩锁只在本条通过全部准入、且紧邻唯一 durable append 之前置位；
                    // 写入失败也算已尝试（不得重试/重置）。
                    if (bActivationAdmitted) {
                        m_bActivationProbeAppendLatched = true;
                    }
                    bPersisted = m_pRaftLog->append(vEntries);
                    if (bPersisted) {
                        // append 已返回 true：这些接受条目在本机日志中已 durable，即使
                        // 后续身份变化/超时返回 nullopt，调用方也不得重发。
                        for (size_t n = 0; n < vBatch.size(); ++n) {
                            if (!fnAccepted(n)) continue;
                            vBatch[n]->m_eDisposition = ProposeAppendDisposition::kAppended;
                        }
                        m_mapMatchIndex[m_strNodeId] = vEntries.back().m_u64Index;
                        fnBeforeDispatch = m_fnTestProposeBeforeDispatch;
                        Metrics::instance().increment("sp_raft_propose_append_batches_total");
                        Metrics::instance().increment("sp_raft_propose_appended_entries_total",
                                                      static_cast<int64_t>(vEntries.size()));
                    }
                }
                // 整批都被拒绝时 vEntries 为空：不追加、不派发、不记追加计数。
            }
        }
        if (bRejectGuarded) {
            // 只统计真正被 P3 拒绝的条目（每次拒绝一条）；为零时不记指标。
            const auto nRejected = static_cast<int64_t>(std::count_if(
                vBatch.begin(), vBatch.end(),
                [](const std::shared_ptr<PendingPropose> &proposal) {
                    return proposal->m_bGuarded;
                }));
            if (nRejected != 0) {
                Metrics::instance().increment("sp_raft_propose_predecessor_conf_in_flight_total",
                                              nRejected);
            }
        }
        if (bPersisted) {
            if (fnBeforeDispatch) {
                fnBeforeDispatch();
            }
            dispatchReplication();
        }
    } catch (...) {
        // 批次出错也必须唤醒所有请求；不得把已写入日志当作已获多数派确认。
        // 然后继续向上抛：批次执行者的异常必须传播，等待者由上面的完成路径得到失败结果。
        fnComplete(false);
        throw;
    }
    // 成功路径：先按原顺序执行既有测试钩子与派发（均在 Raft 锁外），再统一完成。
    fnComplete(bPersisted);
}

bool RaftNode::activationProbeAdmissionLocked(const PendingPropose &proposal,
                                              bool bSingleEntry,
                                              uint64_t u64ProposedIndex) const {
    // 调用方必须已持有 m_mtxRaft。本函数只做本地只读判定与同一夹具 Meta 的成对键点读；
    // 不做 append、不调用回调、不取 apply 锁、不触网。
    if (!proposal.m_bActivationProbe || proposal.m_upProbePermit == nullptr) {
        return false;
    }
    if (m_pActivationProbeMetaForTest == nullptr || !m_fnCommittedActivationApply) {
        return false;
    }
    if (!bSingleEntry) return false;  // 激活候选只允许独占单条批次
    if (m_bActivationProbeAppendLatched) return false;  // 一次性：已尝试不再准入
    if (m_pRaftLog == nullptr) return false;
    const lineage_activation_probe::ProbeToken &token = proposal.m_upProbePermit->m_token;
    if (!lineage_activation_probe::detail::isUsableToken(token) ||
        token.m_u64ConfIndex == 0 || token.m_vVoters.size() != 3 ||
        !token.m_vLearners.empty()) {
        return false;
    }
    // 已提交（非 provisional）固定三 voter 配置：正 conf_index 且严格早于本候选。
    //
    // 正向 conf_index 来自启动时装载/审计的独立播种 retained prefix；本追加准入**不**从
    // 历史重新推导它（不扩展 RaftLog 历史 API），也不把该前提推广到非夹具启动。
    const RaftConfState &conf = m_confCommitted;
    if (!conf.m_bSeeded || conf.m_u64ConfIndex == 0 ||
        conf.m_u64ConfIndex != conf.m_u64CommittedIndex ||
        conf.m_u64ConfIndex >= u64ProposedIndex ||
        conf.m_u64ConfIndex != token.m_u64ConfIndex ||
        conf.m_vVoters.size() != 3 || !conf.m_vLearners.empty()) {
        return false;
    }
    if (m_confActive.m_u64ConfIndex != conf.m_u64ConfIndex ||
        m_confActive.m_vVoters.size() != 3 || !m_confActive.m_vLearners.empty()) {
        return false;
    }
    if (std::find(conf.m_vVoters.begin(), conf.m_vVoters.end(), m_strNodeId) ==
        conf.m_vVoters.end()) {
        return false;
    }
    // 夹具固定 trio 配置：无 endpoints、快照阈值 0，且配置成员与已提交角色集一致。
    if (m_config.m_strNodeId != m_strNodeId || m_config.m_vClusterNodes.size() != 3 ||
        !m_config.m_vNodeEndpoints.empty() || m_config.m_u64SnapshotThreshold != 0) {
        return false;
    }
    {
        std::vector<std::string> vCfg = m_config.m_vClusterNodes;
        std::vector<std::string> vConf = conf.m_vVoters;
        std::sort(vCfg.begin(), vCfg.end());
        std::sort(vConf.begin(), vConf.end());
        if (vCfg != vConf) return false;
    }
    // 静默检查点：无 in-flight/publish/apply failure、无安装/快照/标记证据。
    //
    // 顺序有意：先拒绝非静默态，避免在 Raft 锁内读取可能正被 apply 回调改写的 Meta。
    // 持有 m_mtxRaft 时新的 apply 无法开始（它需先取同一把锁才能发布 in-flight）。
    if (m_bApplyHalted.load(std::memory_order_acquire) || m_u64ApplyFailedIndex != 0 ||
        m_bSnapshotInstallPending || m_u64SnapshotInstallIndex != 0 ||
        m_bApplyPublishPending.load(std::memory_order_acquire) ||
        m_nApplyInFlight.load(std::memory_order_acquire) != 0) {
        return false;
    }
    uint64_t u64Tail = 0;
    try {
        // 原始快照证据（正文/文件描述符/安装标记键）必须全部不存在；
        // 该检查已覆盖 pending 标记键，故此处不重复点读。
        if (!m_pRaftLog->hasNoSnapshotEvidenceForRetainedStartup()) return false;
        u64Tail = m_pRaftLog->lastIndex();
        if (u64Tail >= 64) return false;  // 夹具工作量上界：严格小于 64
        if (u64Tail != m_pRaftLog->commitIndex() ||
            u64Tail != m_pRaftLog->lastApplied() || u64Tail != m_u64CommitIndex ||
            u64Tail != m_u64LastApplied ||
            u64Tail != m_u64ApplyCompletedIndex.load(std::memory_order_acquire)) {
            return false;  // 无后缀、durable/in-memory 检查点完全一致
        }
    } catch (const std::exception &) {
        return false;
    }
    if (u64Tail + 1 != u64ProposedIndex) return false;
    // 同一夹具 MetaState 的原始成对键：证明必须缺失；水位缺失或严格 legacy ≤11。
    const MetaState::ActivationPairRead pair =
        m_pActivationProbeMetaForTest->readActivationPairEvidence();
    if (pair.m_proof.m_eState != MetaState::ActivationKeyReadState::kAbsent) {
        return false;  // 已有证明（或不可读/超限）：不是预激活前缀
    }
    const MetaState::ActivationKeyReadState eWmState = pair.m_watermark.m_eState;
    if (eWmState == MetaState::ActivationKeyReadState::kReadError ||
        eWmState == MetaState::ActivationKeyReadState::kTooLarge) {
        return false;
    }
    if (eWmState == MetaState::ActivationKeyReadState::kPresent) {
        const auto verdict = lineage_activation_pair::classify(
            lineage_activation_pair::RawKey{lineage_activation_pair::KeyReadState::kAbsent, {}},
            lineage_activation_pair::RawKey{lineage_activation_pair::KeyReadState::kPresent,
                                            pair.m_watermark.m_strBytes});
        if (verdict != lineage_activation_pair::PairVerdict::kAbsent &&
            verdict != lineage_activation_pair::PairVerdict::kLegacyWatermark) {
            return false;  // 12/13/未来/畸形/无证明的 13 水位一律拒绝
        }
    }
    return true;
}

std::optional<std::pair<uint64_t, std::string>>
RaftNode::proposeActivationWithLineageProbeForTest(
    std::unique_ptr<LineageProbeAppendPermitForTest> upPermit) {
    // 凭证在**入口**即被消费：成功、失败、拒绝都算消耗；调用方不再持有。
    if (!upPermit) return std::nullopt;
    // mode 与真实 checked apply 回调必须同时就位；默认（未接线）完全不可用。
    if (m_pActivationProbeMetaForTest == nullptr || !m_fnCommittedActivationApply) {
        return std::nullopt;
    }
    if (upPermit->m_pOwner != this) return std::nullopt;
    const std::string &strCommand = upPermit->m_strCommand;
    if (strCommand.empty() ||
        strCommand.size() > kMaxLineageProbeFixtureCommandBytes) {
        return std::nullopt;
    }
    const lineage_activation_probe::ProbeToken &token = upPermit->m_token;
    if (!lineage_activation_probe::detail::isUsableToken(token)) return std::nullopt;
    // 严格 cv13 解码 + 规范再编码逐字节相同：拒绝非规范/畸形/其它版本。
    const std::optional<lineage_cv13::ActivationPayload> optPayload =
        lineage_cv13::decodeActivationPayload(strCommand);
    if (!optPayload.has_value()) return std::nullopt;
    const std::optional<std::string> optCanonical =
        lineage_cv13::encodeActivationPayload(*optPayload);
    if (!optCanonical.has_value() || *optCanonical != strCommand) return std::nullopt;
    // 正 conf_index 与角色集合必须与令牌逐项一致（在排队**之前**）。
    if (optPayload->m_u64ConfIndex == 0 ||
        optPayload->m_u64ConfIndex != token.m_u64ConfIndex ||
        optPayload->m_vVoters != token.m_vVoters ||
        optPayload->m_vLearners != token.m_vLearners) {
        return std::nullopt;
    }
    const auto tpProposeStart = std::chrono::steady_clock::now();
    const std::string strOpLabel = "op=\"" + commandOpLabel(strCommand) + "\"";
    const auto spProposal = std::make_shared<PendingPropose>();
    spProposal->m_strCommand = strCommand;  // 唯一一次复制（全部校验之后）
    spProposal->m_bGuarded = true;          // P3：受未决成员配置约束
    spProposal->m_bActivationProbe = true;  // P4 3A1 激活候选（追加准入另判）
    spProposal->m_upProbePermit = std::move(upPermit);
    return proposeImpl(std::move(spProposal), tpProposeStart, strOpLabel);
}

namespace {

// B2.4：测试命令的固定形状。只允许既有 `put_node`，且必须显式写 cv=1：
// - 不收 cv≥12（含预留 12 与未启用的 13），也不接受缺省 cv 的省略写法。
// - 长度上限与签发方共享同一常量（`kMaxLineageProbeFixtureCommandBytes`）。
// - 解析前先做有界预扫：原始 NUL、未配平引号/转义、超深容器一律拒绝，避免损坏输入
//   驱动递归解析。
constexpr int kMaxProbeFixtureCommandDepth = 8;
bool isPreparseableProbeFixtureCommand(std::string_view vCommand) {
    if (vCommand.empty() || vCommand.find('\0') != std::string_view::npos) return false;
    bool bInString = false;
    bool bEscaped = false;
    int nDepth = 0;
    for (const char ch : vCommand) {
        if (bInString) {
            if (bEscaped) bEscaped = false;
            else if (ch == '\\') bEscaped = true;
            else if (ch == '"') bInString = false;
            continue;
        }
        if (ch == '"') bInString = true;
        else if (ch == '{' || ch == '[') {
            if (++nDepth > kMaxProbeFixtureCommandDepth) return false;
        } else if ((ch == '}' || ch == ']') && nDepth > 0) {
            --nDepth;
        }
    }
    return !bInString && !bEscaped;
}

bool isWellFormedProbeFixtureCommand(const std::string &strCommand) {
    if (strCommand.empty() ||
        strCommand.size() > kMaxLineageProbeFixtureCommandBytes ||
        !isPreparseableProbeFixtureCommand(strCommand)) {
        return false;
    }
    try {
        const Json jsCommand = parseJsonStrict(strCommand, "probe fixture command");
        if (!jsCommand.is_object()) return false;
        if (jsCommand.value("op", std::string()) != cmd::kPutNode) return false;
        const auto iterCv = jsCommand.find("cv");
        if (iterCv == jsCommand.end() || !iterCv->is_number_unsigned()) return false;
        return iterCv->get<uint64_t>() == cmd::kCommandVersionBaseline;
    } catch (const std::exception &) {
        return false;
    }
}

// P4 3A1（测试 only）：普通 propose 在激活探测模式下的候选拒识。
//
// - 仅由夹具把 `m_pActivationProbeMetaForTest` 置为非空时启用；默认/P3/cv1 完全不变。
// - 解析成功：op 精确等于激活 op（无论 cv 缺失/错误）或 `cv` 恰为整数 13 即拒绝。
//   两判据独立：op 为错误类型时不得跳过数值 cv13 的判定；转义写法按解析后的字符串判等。
// - 私有模式只处理有界且可分类的 JSON 对象；超过预算或无法解析时拒绝，以免在无法判定
//   op/cv 时走普通通道。默认未接线路径完全不受影响。
bool rejectOrdinaryProposeInActivationProbeFixture(const std::string &strCommand) {
    if (strCommand.size() > lineage_cv13::kMaxEncodedBytes ||
        !isPreparseableProbeFixtureCommand(strCommand)) {
        return true;
    }
    try {
        const Json jsCommand = parseJsonStrict(strCommand, "activation probe candidate");
        if (!jsCommand.is_object()) return true;
        const auto iterOp = jsCommand.find("op");
        if (iterOp != jsCommand.end() && iterOp->is_string() &&
            iterOp->get_ref<const std::string &>() == lineage_cv13::kActivationOp) {
            return true;  // 可解析的激活 op 尝试（含缺失/错误 cv、转义写法）
        }
        const auto iterCv = jsCommand.find("cv");
        if (iterCv != jsCommand.end()) {
            if (iterCv->is_number_unsigned()) {
                return iterCv->get<uint64_t>() == lineage_cv13::kActivationCommandVersion;
            }
            if (iterCv->is_number_integer()) {
                return iterCv->get<int64_t>() ==
                       static_cast<int64_t>(lineage_cv13::kActivationCommandVersion);
            }
        }
        return false;
    } catch (const std::exception &) {
        return true;
    }
}

}  // namespace

std::optional<std::pair<uint64_t, std::string>> RaftNode::propose(
    const std::string &strCommand, ProposeAppendDisposition *pDisposition,
    bool bReconcileExactEntry, const AppendIdentity *pAppendIdentity) {
    // 默认保守：函数入口尚未触碰日志。所有提前返回路径都必须把真实分类写到 out。
    if (pDisposition != nullptr) {
        *pDisposition = ProposeAppendDisposition::kKnownNotAppended;
    }
    // P4 3A1 测试 only：激活探测模式不接受经普通 propose 的激活候选（含精确 cv13）。
    // 默认未接线时完全跳过，P3 与其它 cv1 行为不变。
    if (m_pActivationProbeMetaForTest != nullptr &&
        rejectOrdinaryProposeInActivationProbeFixture(strCommand)) {
        return std::nullopt;
    }
    // 端到端时延起点取**原入口**：与重构前同口径（含排队 + 批次同步追加 + 派发）。
    const auto tpProposeStart = std::chrono::steady_clock::now();
    const std::string strOpLabel = "op=\"" + commandOpLabel(strCommand) + "\"";
    const auto spProposal = std::make_shared<PendingPropose>();
    // 命令字节复制一次；P3 分类在锁外完成。
    spProposal->m_strCommand = strCommand;
    spProposal->m_bGuarded = isPredecessorConfGuardedCommand(strCommand);
    if (pAppendIdentity != nullptr) {
        spProposal->m_bHasAppendIdentity = true;
        spProposal->m_u64ExpectedTerm = pAppendIdentity->m_u64Term;
        spProposal->m_u64ExpectedLeaderEpoch = pAppendIdentity->m_u64LeaderEpoch;
        spProposal->m_u64ExpectedConfIndex = pAppendIdentity->m_u64ConfIndex;
    }
    return proposeImpl(std::move(spProposal), tpProposeStart, strOpLabel, pDisposition,
                       bReconcileExactEntry);
}

std::optional<std::pair<uint64_t, std::string>> RaftNode::proposeWithLineageProbeForTest(
    std::unique_ptr<LineageProbeAppendPermitForTest> upPermit) {
    // 凭证在**入口**即被消费：成功、失败、拒绝都算消耗；调用方不再持有。
    if (!upPermit) {
        return std::nullopt;
    }
    // 1) 锁外：owner、令牌形状、命令字节边界与固定形状，全部在排队**且复制之前**判完。
    if (upPermit->m_pOwner != this) {
        return std::nullopt;  // 凭证不属于本节点
    }
    // 直接引用凭证内的命令，先做有界/形状校验，通过后才复制一次。
    const std::string &strPermitCommand = upPermit->m_strCommand;
    if (!lineage_activation_probe::detail::isUsableToken(upPermit->m_token) ||
        !isWellFormedProbeFixtureCommand(strPermitCommand)) {
        return std::nullopt;
    }
    const auto tpProposeStart = std::chrono::steady_clock::now();
    const std::string strOpLabel = "op=\"" + commandOpLabel(strPermitCommand) + "\"";
    const auto spProposal = std::make_shared<PendingPropose>();
    spProposal->m_strCommand = strPermitCommand;  // 唯一一次复制（校验之后）
    // 测试命令被强制为显式 cv=1：P3 的 cv13 选择器不可能命中，故不再做那次解析。
    spProposal->m_bGuarded = false;
    // 凭证随排队项一起移动（unique_ptr），调用方的指针在移动后为空。
    spProposal->m_upProbePermit = std::move(upPermit);
    return proposeImpl(std::move(spProposal), tpProposeStart, strOpLabel);
}

std::optional<std::pair<uint64_t, std::string>> RaftNode::proposeImpl(
    std::shared_ptr<PendingPropose> spProposal,
    std::chrono::steady_clock::time_point tpProposeStart, const std::string &strOpLabel,
    ProposeAppendDisposition *pDisposition, bool bReconcileExactEntry) {
    // 默认保守：函数入口尚未触碰日志。所有提前返回路径都必须把真实分类写到 out。
    if (pDisposition != nullptr) {
        *pDisposition = ProposeAppendDisposition::kKnownNotAppended;
    }
    // 计时起点由入口传入：普通 `propose` 与原实现完全同口径（进入即采样）。
    // 追加日志在锁内，复制在锁外，提交判定再回锁内；全程不在持锁时做网络 I/O。
    //
    // - 追加时保留本条的索引、任期与领导代际。
    // - 复制返回后先核验角色、任期与领导代际仍与追加时相同，再推进提交、apply 并返回
    //   结果。
    // - 期间身份变化则返回失败，交给现有幂等机制重试；不能把同索引上被替换成的另一条
    //   命令的结果当成本次命令的成功确认。
    uint64_t u64Index = 0;
    uint64_t u64TermAtAppend = 0;
    uint64_t u64EpochAtAppend = 0;
    uint64_t u64ApplyGenerationAtAppend = 0;
    std::chrono::steady_clock::time_point tpApplyDeadline;
    {
        std::unique_lock<std::mutex> lkQueue(m_mtxProposeQueue);
        m_dequeProposeQueue.push_back(spProposal);
        m_nProposeWaiting.fetch_add(1);
        while (!spProposal->m_bCompleted) {
            if (m_bProposeBatchRunning) {
                m_cvProposeQueue.wait(lkQueue, [&] {
                    return spProposal->m_bCompleted || !m_bProposeBatchRunning;
                });
                continue;
            }
            m_bProposeBatchRunning = true;
            lkQueue.unlock();
            try {
                appendProposeBatch();
            } catch (...) {
                lkQueue.lock();
                m_bProposeBatchRunning = false;
                lkQueue.unlock();
                m_cvProposeQueue.notify_all();
                if (pDisposition != nullptr) {
                    *pDisposition = spProposal->m_eDisposition;
                }
                throw;
            }
            lkQueue.lock();
            m_bProposeBatchRunning = false;
            m_cvProposeQueue.notify_all();
        }
        if (pDisposition != nullptr) {
            *pDisposition = spProposal->m_eDisposition;
        }
        if (!spProposal->m_bPersisted) {
            return std::nullopt;  // 含被凭证复核拒绝的测试条目：不占索引、不派发
        }
        u64Index = spProposal->m_u64Index;
        u64TermAtAppend = spProposal->m_u64Term;
        u64EpochAtAppend = spProposal->m_u64Epoch;
        u64ApplyGenerationAtAppend = spProposal->m_u64ApplyGeneration;
        tpApplyDeadline = spProposal->m_tpApplyDeadline;
    }
    // 仅 opt-in 的精确条目核账：本地 append 已 durable、但 commit/post-commit 身份检查
    // 失败时，原 index 仍可能被新任期安全提交。只在原条目 identity 完整、状态机代次
    // 未替换、commit/applied 均已越过且结果仍在时返回原结果；任何缺失、截断、压缩、
    // 快照代次变化、apply halt/fail 都失败关闭。纯超时路径不调用本 helper。
    const auto fnReconcileExactEntry =
        [&]() -> std::optional<std::pair<uint64_t, std::string>> {
        if (!bReconcileExactEntry ||
            spProposal->m_eDisposition != ProposeAppendDisposition::kAppended) {
            return std::nullopt;
        }
        // 与 raftnode_internal.h 的 kProposeReconcileWaitMs 同一取值：覆盖一次完整
        // 选举上限、复制窗口与本地施加。此处显式展开，避免核账依赖尚未随叠加层
        // 落地的共享常量（语义不变）。
        const auto tpDeadline = std::chrono::steady_clock::now() +
                                std::chrono::milliseconds(
                                    2 * static_cast<int64_t>(kElectionTimeoutMaxMs) +
                                    kReplicationWaitMs + kApplyWaitMs);
        for (;;) {
            std::unique_lock<std::mutex> lkGuard(m_mtxRaft);
            if (m_bApplyHalted.load() || m_bSnapshotInstallPending) {
                return std::nullopt;
            }
            if (m_u64ApplyGeneration.load(std::memory_order_acquire) !=
                u64ApplyGenerationAtAppend) {
                return std::nullopt;
            }
            if (m_u64ApplyFailedIndex != 0 && m_u64ApplyFailedIndex <= u64Index) {
                return std::nullopt;
            }
            // 只在 commit+applied 均越过时，才在同一把锁内读取持久条目与结果；
            // 等待期间不在每个 20ms 周期做 RocksDB entryAt，避免阻塞 Raft 锁。
            if (m_u64CommitIndex >= u64Index && m_u64LastApplied >= u64Index) {
                const auto optEntry = m_pRaftLog->entryAt(u64Index);
                if (!optEntry.has_value() || optEntry->m_u64Term != u64TermAtAppend ||
                    optEntry->m_strPayload != spProposal->m_strCommand) {
                    // 缺失/被截断/被压缩替换：拒绝用同索引上的另一条命令或空条目充数。
                    return std::nullopt;
                }
                const auto iterResult = m_mapResults.find(u64Index);
                if (iterResult == m_mapResults.end()) {
                    return std::nullopt;
                }
                logInfo("engine.raft_propose_reconciled",
                        {{"node_id", m_strNodeId},
                         {"index", u64Index},
                         {"term", u64TermAtAppend}});
                return std::make_pair(u64Index, iterResult->second);
            }
            if (std::chrono::steady_clock::now() >= tpDeadline) {
                return std::nullopt;
            }
            m_cvApplied.wait_for(lkGuard, std::chrono::milliseconds(20));
        }
    };
    // 含排队、批次同步追加和派发；不把该阶段误称为单次磁盘写耗时。
    Metrics::instance().observeHistogram("sp_raft_propose_append_duration_seconds", strOpLabel,
                                         elapsedSeconds(tpProposeStart));
    // 每条仍分别验证领导代际、等待真实多数派提交和自己的施加结果。
    {
        const auto tpCommitDeadline = std::chrono::steady_clock::now() +
                                      std::chrono::milliseconds(kReplicationWaitMs);
        bool bCommitted = false;
        for (;;) {
            {
                std::unique_lock<std::mutex> lkGuard(m_mtxRaft);
                // 复制期间身份必须未变：角色/任期/领导代际任一变化，本次结果不可信
                // （可能已退位、重新当选，同索引被替换成别的命令）。
                if (m_eRole != RaftRole::kLeader || m_bSnapshotInstallPending ||
                    m_pRaftLog->currentTerm() != u64TermAtAppend ||
                    m_u64LeaderEpoch != u64EpochAtAppend) {
                    // 先释放 Raft 锁再核账：核账需要重新取同一把锁，不能在持锁时调用。
                    // 原条目已 durable；只有 opt-in 的 begin_assemble 才按原身份核对。
                    // 非 opt-in 保持历史返回 nullopt（unknown），但调用方据 disposition
                    // 不得重发；这里不能拿新任期同索引结果冒充原命令。
                    lkGuard.unlock();
                    return fnReconcileExactEntry();
                }
                advanceCommitIndex();
                if (m_u64CommitIndex >= u64Index) {
                    bCommitted = true;
                    break;
                }
            }
            if (std::chrono::steady_clock::now() >= tpCommitDeadline) {
                break;
            }
            {
                std::unique_lock<std::mutex> lkProgress(m_mtxReplicationProgress);
                (void)m_cvReplicationProgress.wait_for(lkProgress,
                                                       std::chrono::milliseconds(20));
            }
            // 不在等待循环里重复投递：本轮已投递过（发送者会持续重发最新参数），
            // 心跳/其它调用方也会继续推进；这里的重复投递只会把"一次尝试"放大成
            // 多次重试，改变重试语义（单轮一次尝试 → 上层可控的重试节奏）。
        }
        if (!bCommitted) {
            std::lock_guard<std::mutex> lkGuard(m_mtxRaft);
            Metrics::instance().incrementLabeled("sp_raft_propose_failed_total",
                                                 "reason=\"commit_timeout\"");
            logWarn("engine.raft_propose_timeout",
                    {{"node_id", m_strNodeId}, {"phase", "commit"}, {"index", u64Index},
                     {"commit_index", m_u64CommitIndex}, {"last_applied", m_u64LastApplied},
                     {"elapsed_ms", elapsedSeconds(tpProposeStart) * 1000.0}});
            return std::nullopt;
        }
    }
    TimedRaftLock lkGuard(m_mtxRaft, "propose");
    // 提交边界复核（等待期间可能退位/重选）：身份必须仍是本次追加时的。
    if (m_eRole != RaftRole::kLeader || m_bSnapshotInstallPending ||
        m_pRaftLog->currentTerm() != u64TermAtAppend || m_u64LeaderEpoch != u64EpochAtAppend) {
        // 同上：核账要重新取 m_mtxRaft，必须先释放当前锁。
        lkGuard.unlock();
        return fnReconcileExactEntry();
    }
    // 条目未被快照截断时，额外核验该索引仍对应追加时的任期与命令，防止同索引同任期但
    // 载荷被替换的极端情形。
    //
    // 已被压缩（entryAt 返回 nullopt）时不强求：并发快照压缩是正常路径，核心约束是上面
    // 的领导代际未变。
    if (const auto optEntry = m_pRaftLog->entryAt(u64Index); optEntry.has_value()) {
        if (optEntry->m_u64Term != u64TermAtAppend ||
            optEntry->m_strPayload != spProposal->m_strCommand) {
            return std::nullopt;
        }
    }
    advanceCommitIndex();
    // 未经 advanceCommitIndex 确认 u64Index 已提交前，不得直接把 commitIndex 赋值为
    // u64Index。
    //
    // 多数派可能只复制了更早的条目或旧任期条目（§5 只提交当前任期条目）。此处要求
    // u64Index 本身已被多数派匹配并提交。
    if (m_u64CommitIndex < u64Index) {
        return std::nullopt;
    }
    // 提交已确认，记录端到端时延：从 propose 入口到该索引被 commit。
    //
    // apply 与返回结果的耗时不在此列，apply 另有 sp_raft_apply_duration_seconds。
    Metrics::instance().observeHistogram("sp_raft_propose_to_commit_seconds", strOpLabel,
                                         elapsedSeconds(tpProposeStart));
    // apply 在锁外执行，等待本条被施加用条件变量，不自旋。
    lkGuard.unlock();
    // 期限在批次开始等待本地容量时捕获，不能在追加/复制后重开 1s。
    requestApply();
    for (;;) {
        // 只等本条的 applied 结果，不争抢整批施加锁。
        //
        // 工作线程未能落盘时边界不动，到期仍返回失败，不把 commit 当作业务成功。
        std::unique_lock<std::mutex> lkWait(m_mtxRaft);
        // 返回状态机对该命令的确定性结果（applyCommitted 已写入 m_mapResults）。
        const auto optResult = m_mapResults.find(u64Index);
        if (optResult != m_mapResults.end()) {
            return std::optional<std::pair<uint64_t, std::string>>(
                std::make_pair(u64Index, optResult->second));
        }
        if (m_bApplyHalted.load() || m_bSnapshotInstallPending) {
            return std::nullopt;
        }
        if (m_u64ApplyFailedIndex != 0 && m_u64ApplyFailedIndex <= u64Index &&
            m_u64LastApplied < m_u64ApplyFailedIndex) {
            return std::nullopt;
        }
        if (std::chrono::steady_clock::now() >= tpApplyDeadline) {
            // 已提交但未能施加：交给幂等重试，不返回空结果冒充成功。
            Metrics::instance().incrementLabeled("sp_raft_propose_failed_total",
                                                 "reason=\"apply_timeout\"");
            logWarn("engine.raft_propose_timeout",
                    {{"node_id", m_strNodeId}, {"phase", "apply"}, {"index", u64Index},
                     {"commit_index", m_u64CommitIndex}, {"last_applied", m_u64LastApplied},
                     {"apply_completed_index", m_u64ApplyCompletedIndex.load()},
                     {"elapsed_ms", elapsedSeconds(tpProposeStart) * 1000.0}});
            return std::nullopt;
        }
        (void)m_cvApplied.wait_for(lkWait, std::chrono::milliseconds(20));
    }
}

bool RaftNode::readIndex(uint64_t *pu64ReadBoundary) {
    // ReadIndex 的完整条件（Raft §8）。
    //
    // - 前置：本节点是 Leader，且当前任期已有条目被提交。这是新 Leader 已获知前任全部
    //   提交的前提；commitIndex 停在旧任期条目上时，本节点可能还没看到前任已向客户端
    //   确认的最后一条日志，直接读会返回旧状态。
    // - 确认：取得属于这次读取的 quorum 确认。应答必须来自读取屏障之后派发，且属于绑定
    //   的任期、领导代际与成员配置。仅凭应答合并时刻或任期未变不能证明新鲜性：一条在
    //   读取开始前发出、对端换任后才被本地线程合并的旧应答，时间戳晚于读取起点，却属于
    //   旧多数派已失去领导权的时刻。
    // - 收尾：取得读取边界并把状态机 apply 到该边界。
    // - 本任期尚无已提交条目时，驱动复制已追加的 no-op 并推进提交；有界期限内未达成则
    //   返回失败由调用方重试，不放行读取。不再追加新日志，no-op 已由 becomeLeader 追加。
    //
    // 整个读取流程绑定同一次领导身份。
    //
    // - 进入时在锁内捕获任期、领导代际与生效成员配置。
    // - 此后的提交检查与 quorum 确认都必须属于这几个值。
    // - 每次网络等待后重新核对角色、任期、代际、配置与快照安装状态。
    // - 最终确认后再核对 termAt(commitIndex) 仍是该任期。
    // - 任一次身份变化都返回可重试失败，不允许一次读取跨过重新当选或成员变更继续成功。
    //
    // 新鲜性屏障：进入 quorum 轮前在锁内记录当前复制作业序号屏障，只有序号大于屏障的
    // 应答才能计入多数派，即作业在读取开始之后才被派发。派发序号在组装 AppendEntries 时
    // （持 m_mtxRaft）单调分配并随作业带到合并端，旧作业即使延迟任意长时间才合并，也不
    // 可能越过屏障。
    constexpr int64_t kReadDeadlineMs = 1000;
    const int64_t i64Deadline = nowMs() + kReadDeadlineMs;
    // 进入时捕获本次读取所属的领导身份与成员配置。
    uint64_t u64TermBound = 0;
    uint64_t u64EpochBound = 0;
    uint64_t u64ConfBound = 0;
    {
        TimedRaftLock lkGuard(m_mtxRaft, "readindex");
        if (m_bSnapshotInstallPending) {
            return false;  // 两库可能不一致：暂停读取直到安装收尾
        }
        if (m_eRole != RaftRole::kLeader) {
            return false;
        }
        u64TermBound = m_pRaftLog->currentTerm();
        u64EpochBound = m_u64LeaderEpoch;
        u64ConfBound = m_confActive.m_u64ConfIndex;
    }
    // 判定"本次领导身份仍有效"的统一谓词（须持锁调用）。
    const auto fnIdentityValid = [&]() {
        return m_eRole == RaftRole::kLeader && !m_bSnapshotInstallPending &&
               m_pRaftLog->currentTerm() == u64TermBound && m_u64LeaderEpoch == u64EpochBound &&
               m_confActive.m_u64ConfIndex == u64ConfBound;
    };
    for (;;) {
        bool bCommitConditionMet = false;
        std::function<void()> fnTestHook;
        {
            std::lock_guard<std::mutex> lkGuard(m_mtxRaft);
            if (!fnIdentityValid()) {
                return false;
            }
            // (a) 本任期提交条件：commitIndex 必须对应本次绑定任期的条目。
            const auto optCommitTerm = m_pRaftLog->termAt(m_u64CommitIndex);
            bCommitConditionMet =
                m_u64CommitIndex > 0 && optCommitTerm.has_value() &&
                *optCommitTerm == u64TermBound;
            if (bCommitConditionMet) {
                // 通过 (a)：取出测试缝，在锁外调用（缝会重新加锁，不能持锁调用）。
                fnTestHook = std::move(m_fnTestReadAfterCommitCheck);
                m_fnTestReadAfterCommitCheck = nullptr;
            }
        }
        if (bCommitConditionMet) {
            if (!fnTestHook) {
                break;  // 本任期已有已提交条目，进入 quorum 确认
            }
            // 测试缝：在"(a) 通过 → 最终 quorum 轮"之间的窗口内执行一次（生产为空）。
            fnTestHook();
            // 缝执行后必须重检身份：若缝内发生退位/重选，本次读取作废。
            std::lock_guard<std::mutex> lkGuard(m_mtxRaft);
            if (!fnIdentityValid()) {
                return false;
            }
            break;
        }
        // 本任期尚无已提交条目：投递复制 + 推进提交，然后重试（有界）。
        dispatchReplication();
        {
            std::lock_guard<std::mutex> lkGuard(m_mtxRaft);
            // 网络等待后必须重新核对身份（不得跨过重新当选继续）。
            if (!fnIdentityValid()) {
                return false;
            }
            advanceCommitIndex();
        }
        // apply 契约：不得持 m_mtxRaft（失败由后续循环/心跳重试）。
        requestApply();
        if (nowMs() >= i64Deadline) {
            // 读取期限已到仍无本任期提交：返回可重试失败，绝不放行读取。
            return false;
        }
        {
            std::unique_lock<std::mutex> lkProgress(m_mtxReplicationProgress);
            (void)m_cvReplicationProgress.wait_for(lkProgress,
                                                   std::chrono::milliseconds(10));
        }
    }

    // 这次读取的 quorum 确认只统计读取屏障之后派发的作业应答。
    //
    // - 并发等待者共享屏障之后的任一轮应答即可，慢 peer 或作业合并不让某次读取空等。
    // - 读取开始前派发、之后才合并的旧应答一律不计；应答仍逐条校验任期与代际，见
    //   mergeReplicationReply。
    uint64_t u64AckBarrier = 0;
    uint64_t u64ReadBoundary = 0;
    std::function<void()> fnBarrierHook;
    {
        std::lock_guard<std::mutex> lkGuard(m_mtxRaft);
        // 捕获屏障前重检身份：从 (a) 通过到这里之间可能已退位/换任/换配置。
        if (!fnIdentityValid()) {
            return false;
        }
        u64AckBarrier = m_u64ReplicationSeq;
        // 读取起点之前已提交的状态是这次必须覆盖的边界。
        //
        // quorum 只确认领导身份，不把等待期间无关写入的新提交纳入读取目标。
        u64ReadBoundary = m_u64CommitIndex;
        fnBarrierHook = std::move(m_fnTestReadAfterBarrier);
        m_fnTestReadAfterBarrier = nullptr;
    }
    if (fnBarrierHook) {
        // 测试缝：在屏障已捕获、quorum 轮尚未派发的窗口内执行一次，生产为空。
        fnBarrierHook();
    }
    // quorum 与提交前置条件、apply 共用入口的 1s 总预算。
    //
    // 写复制的 300ms 窗口不是读取期限：副本短暂持久化停顿后可以恢复，不应在总预算内
    // 提前拒读。
    dispatchReplication();
    for (;;) {
        bool bQuorum = false;
        {
            std::lock_guard<std::mutex> lkGuard(m_mtxRaft);
            if (!fnIdentityValid()) {
                return false;
            }
            // 口径与 check-quorum 一致：多数派恒按当前投票配置计算，快照在途不改变
            // quorum。
            //
            // 在途快照 peer 只是本轮没有新鲜应答，不能因此从分母剔除：否则三节点只剩自身
            // 确认时多数派会降到 1，ReadIndex 在其余 voter 已选出新 Leader 之后仍放行读取，
            // 返回过期状态。拿不到多数派就拒绝这次读取。
            const size_t nMajority = m_vPeers.size() / 2 + 1;
            size_t nRecent = 1;  // 自身恒计
            for (const std::string &strPeer : m_vPeers) {
                if (strPeer == m_strNodeId) {
                    continue;
                }
                const auto iterAck = m_mapLastAckSeq.find(strPeer);
                // 严格大于屏障：序号不大于屏障的作业都在读取开始前组装完成，其应答不能
                // 证明对端在读取开始后仍认可本 Leader。
                if (iterAck != m_mapLastAckSeq.end() && iterAck->second > u64AckBarrier) {
                    ++nRecent;
                }
            }
            bQuorum = nRecent >= nMajority;
        }
        if (bQuorum) {
            break;
        }
        if (nowMs() >= i64Deadline) {
            Metrics::instance().incrementLabeled(
                "sp_raft_read_index_failed_total", "reason=\"quorum_timeout\"");
            return false;  // 多数派确认失败：绝不能放行读取
        }
        {
            std::unique_lock<std::mutex> lkProgress(m_mtxReplicationProgress);
            (void)m_cvReplicationProgress.wait_for(lkProgress,
                                                   std::chrono::milliseconds(5));
        }
        dispatchReplication();
    }
    {
        std::lock_guard<std::mutex> lkGuard(m_mtxRaft);
        // 最终复核：quorum 证明必须属于进入时绑定的领导身份。
        if (!fnIdentityValid() || m_pRaftLog->currentTerm() != u64TermBound ||
            m_u64LeaderEpoch != u64EpochBound) {
            return false;
        }
        // 最终确认：提交边界对应的条目仍属于这次绑定的任期。
        // 防止确认期间 commitIndex 被旧任期条目推进，那虽然合法，但不应作为这次读取的边界。
        const auto optBoundaryTerm = m_pRaftLog->termAt(u64ReadBoundary);
        // 已确认过的边界可能被期间生成的较新快照压缩，这不撤销已提交证明。
        // 未被快照覆盖的缺失条目仍须拒绝；已存在条目的任期仍须匹配。
        if (u64ReadBoundary > 0 &&
            (optBoundaryTerm.has_value() ? *optBoundaryTerm != u64TermBound
                                        : u64ReadBoundary > m_pRaftLog->snapshotIndex())) {
            return false;
        }
    }
    // 读取边界取 quorum 轮开始之前捕获的 commitIndex，要求状态机至少应用到该边界。
    //
    // apply 在锁外执行；瞬时失败（抛异常、setLastApplied 落盘失败）或等待期间身份变化时
    // 拒绝这次读取，由调用方重试。
    for (;;) {
        requestApply();
        std::unique_lock<std::mutex> lkGuard(m_mtxRaft);
        if (!fnIdentityValid() || m_pRaftLog->currentTerm() != u64TermBound ||
            m_u64LeaderEpoch != u64EpochBound) {
            return false;
        }
        if (m_u64LastApplied >= u64ReadBoundary) {
            if (pu64ReadBoundary != nullptr) {
                *pu64ReadBoundary = u64ReadBoundary;
            }
            return true;
        }
        // 三个阶段共享入口声明的 1s 读取期限，不能各自重新开始计时。
        if (nowMs() >= i64Deadline) {
            Metrics::instance().incrementLabeled(
                "sp_raft_read_index_failed_total", "reason=\"apply_timeout\"");
            logWarn("engine.raft_read_index_timeout",
                    {{"node_id", m_strNodeId}, {"boundary", u64ReadBoundary},
                     {"last_applied", m_u64LastApplied}, {"commit_index", m_u64CommitIndex}});
            return false;
        }
        (void)m_cvApplied.wait_for(lkGuard, std::chrono::milliseconds(20));
    }
}

}  // namespace engine
}  // namespace sp
