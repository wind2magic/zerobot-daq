/**
 * @file raftnode.cpp
 * @brief Raft 节点核心：构造与启停、状态访问、配置与成员、选举、追加与提交推进。
 *
 * 约束：
 *   - 持有 m_mtxRaft 期间不发起 RPC、不取 MetaState 锁，避免跨进程锁环。
 *   - 启动路径先恢复快照再重放日志，缺口检查只放行瞬时故障，真正的日志缺口必须失败启动。
 *   - 成员配置以持久化 conf 为权威；单步变更的 |Δ|=1 是安全性前提。
 *   - 快照文件的根持有与孤儿清理依赖持有时序，删除一律在锁外执行。
 */
#include "engine/raftnode_internal.h"

#include "engine/command.h"

#include "engine/lineage_activation_probe.h"  // 纯逻辑探测结构（测试only recheck 的入参）
#include "engine/lineage_cv13.h"              // kMaxRoleEntries / kMaxNodeIdBytes（共享上限）

namespace sp {
namespace engine {

using namespace raftnode_internal;


RaftNode::RaftNode(Config pConfig, const std::string &strNodeId, RaftTransport *pTransport,
                    ApplyFn fnApply, SnapshotFn fnSnapshot, RestoreFn fnRestore)
    : RaftNode(std::move(pConfig), strNodeId, pTransport, std::move(fnApply),
               std::move(fnSnapshot), std::move(fnRestore), nullptr, nullptr, nullptr,
               nullptr) {}

RaftNode::RaftNode(Config pConfig, const std::string &strNodeId, RaftTransport *pTransport,
                   ApplyFn fnApply, SnapshotFn fnSnapshot, RestoreFn fnRestore,
                   BeginFileSnapshotFn fnBeginFile, FinishFileSnapshotFn fnFinishFile,
                   RestoreFileFn fnRestoreFile, CleanupSnapshotFn fnCleanup)
    : m_config(std::move(pConfig)), m_strNodeId(strNodeId), m_pTransport(pTransport),
      m_fnApply(std::move(fnApply)), m_fnSnapshot(std::move(fnSnapshot)),
      m_fnRestore(std::move(fnRestore)), m_fnBeginFileSnapshot(std::move(fnBeginFile)),
      m_fnFinishFileSnapshot(std::move(fnFinishFile)),
      m_fnRestoreFileSnapshot(std::move(fnRestoreFile)),
      m_fnCleanupSnapshots(std::move(fnCleanup)) {
    m_pRaftLog = std::make_unique<RaftLog>(m_config, m_strNodeId);
    // 分块快照接收端：接收侧无开关兼容两种请求形状，故恒构造。
    m_upChunkReceiver = std::make_unique<SnapshotChunkReceiver>(m_config.m_pathRoot);
    // 驱逐窗口在构造时取一次运行期配置（见 evictionWindowMsFromEnv 的默认值与范围）。
    m_i64EvictionWindowMs = evictionWindowMsFromEnv();
    std::random_device randomDevice;
    m_nElectionTimeoutMs = kElectionTimeoutMinMs +
                           static_cast<int>(randomDevice() %
                                            static_cast<unsigned>(
                                                kElectionTimeoutMaxMs -
                                                kElectionTimeoutMinMs + 1));
}

RaftNode::~RaftNode() { stop(); }

int64_t RaftNode::nowMs() const {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

void RaftNode::setSnapshotFileRegistry(SnapshotFileRegistry *pRegistry) {
    std::lock_guard<std::mutex> lkGuard(m_mtxRaft);
    m_pRegistry = pRegistry;
}

size_t RaftNode::snapshotFileReclaimQueueSizeForTest() const {
    if (m_pRegistry == nullptr) {
        return 0;
    }
    return m_pRegistry->reclaimQueueSize();
}

bool RaftNode::retainSnapshotFileLocked(const SnapshotFileDescriptor &desc) {
    if (m_pRegistry == nullptr || desc.m_strPath.empty()) {
        // 嵌入式与单元测试模式没有回收设施，快照正文由 RaftLog 描述符持有。
        // 这里只能跳过登记，不能把该模式判成保护失败。
        return true;
    }
    SnapshotFileLease leaseNew = m_pRegistry->protectRoot(desc.m_strPath);
    if (!leaseNew.valid()) {
        // 取不到根持有说明该路径正在被锁外删除。宁肯多留一代，也不让回收删掉描述符
        // 正在引用的文件：旧根保持不动，等下一次换代再收敛。
        logWarn("engine.raft_snapshot_file_protect_failed",
                {{"node_id", m_strNodeId}, {"path", desc.m_strPath}});
        return false;
    }
    SnapshotFileLease leaseOld = std::move(m_leaseSnapshotFile);
    m_leaseSnapshotFile = std::move(leaseNew);
    // 调用点保证新描述符已持久化成功才走到这里，现在才允许解除旧描述的持有。
    //
    // - 旧代转为待删除并进入锁外回收队列。
    // - 它若仍被在途发送任务引用，就由最后一个持有者释放时再入队，引用归零后才 unlink。
    (void)leaseOld.release(true);
    return true;
}

bool RaftNode::preserveSnapshotInstallPendingLocked(const SnapshotFileDescriptor &desc) {
    if (m_pRaftLog == nullptr || desc.m_strPath.empty()) {
        return false;
    }
    m_bSnapshotInstallPending = true;
    m_u64SnapshotInstallIndex = desc.m_u64Index;
    return m_pRaftLog->saveSnapshotFile(desc, true);
}

bool RaftNode::retainPendingInstallFileLocked() {
    if (m_pRegistry == nullptr || m_pRaftLog == nullptr) {
        return true;
    }
    const auto optRecord = m_pRaftLog->loadSnapshotFile();
    if (optRecord.has_value()) {
        if (retainSnapshotFileLocked(optRecord->m_desc)) {
            return true;
        }
        (void)preserveSnapshotInstallPendingLocked(optRecord->m_desc);
        return false;
    }
    return true;
}

void RaftNode::drainSnapshotFileReclaimQueue() {
    if (m_pRegistry == nullptr) {
        return;
    }
    // unlink 在这里执行（可能阻塞）：调用点必须已释放 Raft 锁与 MetaState 锁。
    const uint64_t u64Removed = m_pRegistry->drainReclaimQueue(nowMs());
    if (u64Removed > 0) {
        logInfo("engine.raft_snapshot_files_reclaimed",
                {{"node_id", m_strNodeId},
                 {"count", u64Removed},
                 {"queued", m_pRegistry->reclaimQueueSize()}});
    }
}

SnapshotFileLease RaftNode::guardStagedSnapshotFile(const SnapshotFileDescriptor &desc) {
    if (m_pRegistry == nullptr || desc.m_strPath.empty()) {
        return SnapshotFileLease();
    }
    return m_pRegistry->protectRoot(desc.m_strPath);
}

void RaftNode::releaseStagedSnapshotFile(SnapshotFileLease lease, bool bInstallOk) {
    if (!lease.valid()) {
        return;
    }
    bool bInstallPending = false;
    {
        std::lock_guard<std::mutex> lkGuard(m_mtxRaft);
        bInstallPending = m_bSnapshotInstallPending;
    }
    // 安装失败但安装标记已落盘时不允许删：该路径会被重启后的重入恢复接管。
    // 没有标记说明没有描述符会接管它，转为待删除，否则要到重启才被清。
    (void)lease.release(!bInstallOk && !bInstallPending);
    drainSnapshotFileReclaimQueue();
}

bool RaftNode::hasRecentQuorumLocked(int64_t i64Now) const {
    // check-quorum：窗口内收到过有效应答的成员数（含自身）达到多数派即可继续自认 Leader，
    // 否则视为被隔离在少数派，由 tick 主动退位。
    //
    // 窗口取 2 × 本节点选举超时。
    // - 下界：要容忍若干轮心跳与 AppendEntries 全部超时（心跳 100ms、Raft 截止 100ms）。
    // - 上界：不能比 Follower 选举超时下界大太多倍，否则旧 Leader 在 LB 上停留过久，会
    //   把持续 503 暴露给用户。
    const int64_t i64WindowMs = 2 * static_cast<int64_t>(m_nElectionTimeoutMs);
    // 多数派恒按当前投票配置计算，在途快照不改变 quorum。
    //
    // - 快照发送只说明该 peer 此刻不产生应答，不说明它退出了投票集。
    // - 把在途 peer 从分母剔除会让三节点多数派从 2 降到 1，Leader 仅凭自身就能通过
    //   check-quorum；其余 voter 早已选出新 Leader 时，旧 Leader 仍会自认合法继续服务。
    // - 因此没有窗口内新鲜应答的 peer 按未确认计入；多数 voter 同时长时间无确认时，
    //   Leader 正确地失去多数派并同任期退位，这是安全性要求而非误判。
    const size_t nMajority = m_vPeers.size() / 2 + 1;
    // 自身恒计且永久新鲜：单节点（多数派为 1）恒不退位。
    size_t nRecent = 1;
    for (const std::string &strPeer : m_vPeers) {
        if (strPeer == m_strNodeId) {
            continue;
        }
        const auto iter = m_mapLastAckMs.find(strPeer);
        if (iter != m_mapLastAckMs.end() && i64Now - iter->second <= i64WindowMs) {
            ++nRecent;
        }
    }
    return nRecent >= nMajority;
}

std::optional<uint64_t> RaftNode::lastIndexOfTermLocked(uint64_t u64Term) const {
    // 冲突快速回退（Raft §5.3）：在本端日志中找指定任期的最后索引。
    //
    // - 任期沿日志单调不减，可以二分：先定位首个 term >= u64Term 的位置。
    // - 该位置任期等于 u64Term 时，再在这段起始区间内二分到任期最后一条。
    // - 不存在该任期返回 nullopt。
    const uint64_t u64Snapshot = m_pRaftLog->snapshotIndex();
    const uint64_t u64Last = m_pRaftLog->lastIndex();
    if (u64Last < u64Snapshot) {
        return std::nullopt;
    }
    const auto optLast = m_pRaftLog->termAt(u64Last);
    if (!optLast.has_value() || *optLast < u64Term) {
        return std::nullopt;  // 日志末条任期更小：本端根本没有该任期。
    }
    uint64_t u64Lo = u64Snapshot;
    uint64_t u64Hi = u64Last;
    while (u64Lo < u64Hi) {
        const uint64_t u64Mid = u64Lo + (u64Hi - u64Lo) / 2;
        const auto optMid = m_pRaftLog->termAt(u64Mid);
        if (optMid.has_value() && *optMid < u64Term) {
            u64Lo = u64Mid + 1;
        } else {
            u64Hi = u64Mid;
        }
    }
    const auto optFirst = m_pRaftLog->termAt(u64Lo);
    if (!optFirst.has_value() || *optFirst != u64Term) {
        return std::nullopt;  // 首个 >= 处任期更大：本端没有该任期。
    }
    uint64_t u64Left = u64Lo;
    uint64_t u64Right = u64Last;
    uint64_t u64Result = u64Lo;
    while (u64Left <= u64Right) {
        const uint64_t u64Mid = u64Left + (u64Right - u64Left) / 2;
        const auto optMid = m_pRaftLog->termAt(u64Mid);
        if (optMid.has_value() && *optMid == u64Term) {
            u64Result = u64Mid;
            u64Left = u64Mid + 1;
        } else {
            if (u64Mid == 0) {
                break;
            }
            u64Right = u64Mid - 1;
        }
    }
    return u64Result;
}

bool RaftNode::resolveSeedRoles(const RaftConfState &confState,
                                std::vector<std::string> *pVoters,
                                std::vector<std::string> *pLearners,
                                std::string &strError) const {
    // 仅在真正未播种时调用；已播种一律以持久化 conf 为权威（不重写、不改角色）。
    if (confState.m_bSeeded) {
        return true;
    }
    // kJoinLearner 只允许从**真正空**的 Raft 状态加入：保留日志、快照、任期、投票、
    // 提交/施加边界或快照安装标记都表示该库已经属于某个集群，不能当新 learner 重播种。
    // 既有已播种配置仍由上面的短路保持权威（此处不会被执行）。
    if (m_config.m_eRaftSeedMode == RaftSeedMode::kJoinLearner && m_pRaftLog != nullptr) {
        const bool bHasResidual =
            m_pRaftLog->lastIndex() != 0 || m_pRaftLog->snapshotIndex() != 0 ||
            m_pRaftLog->currentTerm() != 0 || m_pRaftLog->commitIndex() != 0 ||
            m_pRaftLog->lastApplied() != 0 || !m_pRaftLog->votedFor().empty() ||
            m_pRaftLog->pendingSnapshotInstall().has_value();
        if (bHasResidual) {
            strError = "RAFT_SEED_MODE=join-learner 只允许从真正空的 Raft 状态加入；"
                       "检测到已有日志/快照/任期/提交或安装标记，请改用既有集群成员流程";
            return false;
        }
    }
    strError.clear();
    const std::vector<std::string> vConfigured =
        m_config.m_vClusterNodes.empty() ? std::vector<std::string>{m_strNodeId}
                                         : m_config.m_vClusterNodes;
    const auto fnContains = [](const std::vector<std::string> &vNodes,
                               const std::string &strNode) {
        return std::find(vNodes.begin(), vNodes.end(), strNode) != vNodes.end();
    };
    switch (m_config.m_eRaftSeedMode) {
        case RaftSeedMode::kLegacyEmbedded:
            // 既有嵌入式行为（测试夹具直接构造 Config）：CLUSTER_NODES 即投票集，
            // 空表播种为仅自身。
            *pVoters = vConfigured;
            pLearners->clear();
            return true;
        case RaftSeedMode::kBootstrap:
            // 显式播种：当前 CLUSTER_NODES 投票集（含自身）原样写入。
            if (!fnContains(vConfigured, m_strNodeId)) {
                strError = "RAFT_SEED_MODE=bootstrap 要求 CLUSTER_NODES 含本节点 " + m_strNodeId;
                return false;
            }
            *pVoters = vConfigured;
            pLearners->clear();
            return true;
        case RaftSeedMode::kJoinLearner: {
            // 以唯一 learner 加入：CLUSTER_NODES 必须含自身与至少一个既有投票者，自身不在
            // 投票集里，其余均为投票者。用于真正空库的首次加入。
            if (!fnContains(vConfigured, m_strNodeId)) {
                strError = "RAFT_SEED_MODE=join-learner 要求 CLUSTER_NODES 含本节点 " +
                           m_strNodeId;
                return false;
            }
            std::vector<std::string> vOtherVoters;
            for (const std::string &strNode : vConfigured) {
                if (strNode == m_strNodeId) continue;
                vOtherVoters.push_back(strNode);
            }
            if (vOtherVoters.empty()) {
                strError = "RAFT_SEED_MODE=join-learner 要求 CLUSTER_NODES 至少含一个现有投票者";
                return false;
            }
            *pVoters = std::move(vOtherVoters);
            *pLearners = {m_strNodeId};
            return true;
        }
        case RaftSeedMode::kAutomatic:
            break;  // 外部默认：只允许单节点自举，多节点见下方拒绝。
    }
    // 真正未播种的外部默认（kAutomatic）：允许单节点自举；多节点必须由操作者选择模式。
    if (vConfigured.size() <= 1) {
        *pVoters = {m_strNodeId};
        pLearners->clear();
        return true;
    }
    strError = "RAFT_SEED_MODE 未选择而 CLUSTER_NODES 含多台节点（多节点必须先显式选择 "
               "bootstrap 或 join-learner）；当前 " + std::to_string(vConfigured.size()) +
               " 台";
    return false;
}

void RaftNode::start() {
    m_pRaftLog->open();
    // 成员配置首次启动时播种（conf_index 为 0）；之后以持久化 conf 为唯一权威。
    //
    // - 已播种：绝不被 CLUSTER_NODES 或 RAFT_SEED_MODE 覆盖（播种只发生一次）。
    // - 真正未播种：按 RAFT_SEED_MODE 选择 voters/learners；非法/不安全组合拒绝启动并给出
    //   可行动提示，而不是悄悄退化成单节点自举。
    const RaftConfState confInitial = m_pRaftLog->confState();
    if (!confInitial.m_bSeeded) {
        std::vector<std::string> vSeedVoters;
        std::vector<std::string> vSeedLearners;
        std::string strSeedError;
        if (!resolveSeedRoles(confInitial, &vSeedVoters, &vSeedLearners, strSeedError)) {
            logError("engine.raft_seed_refused",
                     {{"node_id", m_strNodeId},
                      {"seed_mode", static_cast<int>(m_config.m_eRaftSeedMode)},
                      {"reason", strSeedError}});
            throw std::runtime_error("Raft 成员配置播种被拒绝: " + strSeedError);
        }
        if (!m_pRaftLog->seedConfState(vSeedVoters, vSeedLearners)) {
            throw std::runtime_error("Raft 成员配置播种失败");
        }
    }
    // 持久化 conf 是唯一权威；启动时先与快照边界/实际保留后缀交叉核对：
    // - 它声称的配置条目若仍被保留，必须能在实际日志后缀中读到且逐项一致；
    // - 声称索引超过实际日志且未被快照覆盖时属于损坏，失败启动而不是带着错误投票集服务。
    //
    // 先以持久化 conf 建立当前视图；快照携带的配置稍后按基线规则采纳，绝不直接覆盖更新
    // 的已提交配置。
    const RaftConfState confPersisted = m_pRaftLog->confState();
    if (!validatePersistedConfAgainstRetainedLogLocked(confPersisted)) {
        logWarn("engine.raft_conf_persisted_inconsistent", {{"node_id", m_strNodeId}});
        throw std::runtime_error("Raft 持久化成员配置与快照边界/日志后缀不一致，拒绝启动");
    }
    m_confCommitted = confPersisted;
    m_confActive = confPersisted;
    m_confPrevious = confPersisted;
    m_confPrevious.m_bSeeded = true;
    m_u64ConfPendingIndex = 0;
    if (m_confCommitted.m_bSeeded) {
        m_vPeers = m_confCommitted.m_vVoters;
        m_vLearners = m_confCommitted.m_vLearners;
    }
    // 分块快照接收的残留清理：incoming 目录里的半份文件从不被安装标记引用。
    //
    // - 启动时整体清除，下一次传输从 offset 0 重收。
    // - 放在最前，任何启动分支（含 pending 安装的提前返回）都执行。
    if (m_upChunkReceiver != nullptr) {
        (void)SnapshotChunkReceiver::cleanupResidual(m_config.m_pathRoot);
    }
    // 快照安装协议：重启时若发现未完成的安装标记，先据 Raft 库中的持久化快照重入恢复
    // MetaState，再推进边界并清标记。
    //
    // - 这一步在正常日志重放与对外服务之前完成。
    // - 快照不可用或校验失败时失败启动，不回退到旧日志继续运行：否则会以旧日志施加到新
    //   快照状态的分叉状态服务。
    if (const auto optMarkerStart = m_pRaftLog->pendingSnapshotInstall();
        optMarkerStart.has_value()) {
        // 用标记重建安装未完成的内存状态，再走统一入口（标记校验、sha256 校验、restore、
        // failpoint、complete）。恢复失败即失败启动，不以半恢复状态对外服务。
        m_bSnapshotInstallPending = true;
        m_u64SnapshotInstallIndex = optMarkerStart->m_u64Index;
        if (!resumePendingInstallLocked()) {
            logWarn("engine.raft_snapshot_install_resume_failed", {{"node_id", m_strNodeId}});
            throw std::runtime_error("Raft 快照安装恢复失败，拒绝启动");
        }
        m_strVotedFor = m_pRaftLog->votedFor();
        // §5.2：恢复收尾后描述符成为 current，启动即登记根持有。
        // 此后任何路径级删除（含在线回收与下次启动清理）都不允许碰它。
        {
            std::lock_guard<std::mutex> lkGuard(m_mtxRaft);
            if (!retainPendingInstallFileLocked()) {
                throw std::runtime_error("Raft 快照文件保护失败，拒绝启动");
            }
        }
        resetElectionTimer();
        // pending 安装恢复已把状态机与 lastApplied 推进到快照边界，但 Leader 可能在这期间
        // 继续提交了日志。
        //
        // 恢复分支也必须启动 apply worker 才能追平边界之后的条目；漏启时节点虽然 ready，
        // 却会在 Follower ReadIndex 上持续返回元数据未跟上 Leader。
        startApplyWorker();
        startSnapshotWorker();  // 异步快照发送线程（§5.10）
    startReplicationWorkers();  // 并行复制工作线程
        logInfo("engine.raft_start",
                {{"node_id", m_strNodeId}, {"term", m_pRaftLog->currentTerm()},
                 {"commit_index", m_u64CommitIndex}});
        return;
    }
    // 从快照恢复状态机（本地重启）：快照是 Raft 边界，必须先于日志重放。
    //
    // - 恢复失败必须失败启动：带着未恢复或半恢复的状态机继续服务，会让节点以陈旧或错误
    //   状态加入集群并参与投票与提交。
    // - 只有 snapshotIndex 非 0 时才恢复：损坏或空快照若照样恢复，会把仍在正常运行的
    //   状态机整体替换成空状态。
    bool bRestored = false;
    // 快照携带的成员配置：恢复后作为基线候选，但必须先校验边界、再与持久化已提交配置比较；
    // 旧内联快照可能携带早于已提交成员变更的配置，不能直接覆盖。
    std::string strSnapshotConfJson;
    bool bHaveSnapshotConf = false;
    bool bInlineSnapshotLoaded = false;
    // format:3 优先：有文件描述符时按描述符恢复，分批传输并按 total_sha256 校验。
    // 无描述符则回退旧 JSON 正文（v2 与旧格式），保证混跑期与回滚限制下仍可恢复。
    if (const auto optFile = m_pRaftLog->loadSnapshotFile(); optFile.has_value()) {
        if (m_pRaftLog->snapshotIndex() == 0) {
            logWarn("engine.raft_snapshot_empty_ignored", {{"node_id", m_strNodeId}});
        } else if (!m_fnRestoreFileSnapshot ||
                   !m_fnRestoreFileSnapshot(optFile->m_desc, m_pRaftLog->snapshotIndex(),
                                            m_pRaftLog->snapshotTerm())) {
            logWarn("engine.raft_snapshot_file_restore_failed", {{"node_id", m_strNodeId}});
            throw std::runtime_error("Raft 文件快照恢复失败，拒绝启动");
        } else {
            strSnapshotConfJson = optFile->m_desc.m_strConfJson;
            bHaveSnapshotConf = !strSnapshotConfJson.empty();
            bRestored = true;
        }
    } else if (const auto optSnapshot = m_pRaftLog->loadSnapshot(); optSnapshot.has_value()) {
        if (m_pRaftLog->snapshotIndex() == 0) {
            logWarn("engine.raft_snapshot_empty_ignored", {{"node_id", m_strNodeId}});
        } else if (!m_fnRestore || !m_fnRestore(*optSnapshot)) {
            logWarn("engine.raft_snapshot_restore_failed", {{"node_id", m_strNodeId}});
            throw std::runtime_error("Raft 快照恢复失败，拒绝启动");
        } else {
            std::string strConfError;
            if (!extractSnapshotConf(*optSnapshot, strSnapshotConfJson, strConfError)) {
                logWarn("engine.raft_snapshot_conf_invalid",
                        {{"node_id", m_strNodeId}, {"error", strConfError}});
                throw std::runtime_error("Raft 快照成员配置恢复失败，拒绝启动");
            }
            bHaveSnapshotConf = !strSnapshotConfJson.empty();
            bInlineSnapshotLoaded = true;
            bRestored = true;
        }
    }
    // 校验并采纳快照携带的配置基线。inline/file 共享同一合并核心：
    // - inline 保持历史 fail-closed：已变更节点（本地 conf_index>0）的快照缺 membership_conf
    //   时拒绝启动；
    // - file 启动仍以持久化 conf 为权威（历史路径不采纳描述符 conf）；
    // - 任何路径都不把更旧的快照配置覆盖到持久化已提交配置上。
    if (bHaveSnapshotConf) {
        if (!adoptStartupSnapshotConfLocked(strSnapshotConfJson, /*bFileDescriptor=*/!bInlineSnapshotLoaded)) {
            throw std::runtime_error("Raft 快照成员配置恢复失败，拒绝启动");
        }
    } else if (bInlineSnapshotLoaded) {
        const RaftConfState confLocal = m_pRaftLog->confState();
        if (confLocal.m_bSeeded && confLocal.m_u64ConfIndex > 0) {
            logWarn("engine.raft_snapshot_conf_missing", {{"node_id", m_strNodeId}});
            throw std::runtime_error("Raft 快照成员配置恢复失败，拒绝启动");
        }
    }
    m_confPrevious = m_confCommitted;
    m_confPrevious.m_bSeeded = true;
    // 重放实际保留的配置条目：从 authoritative base（快照配置或保留的更新已提交配置）与
    // 快照边界中较后者之后起步，只在 durable 提交边界内收尾；未提交尾部保留为单条 pending，
    // 并保留 previous（含回滚依据）。
    {
        const uint64_t u64RecoveredCommit =
            std::min(m_pRaftLog->commitIndex(), m_pRaftLog->lastIndex());
        m_u64CommitIndex = u64RecoveredCommit;
        if (!replayRetainedConfEntriesLocked(u64RecoveredCommit)) {
            throw std::runtime_error("Raft 成员配置日志恢复失败");
        }
    }
    // 启动清理未被当前描述符引用的孤儿快照文件，即提交描述符前崩溃留下的文件。
    //
    // 放在恢复之后：描述符已加载，保留它引用的文件；启动失败时本步不执行，孤儿留给下次。
    if (m_fnCleanupSnapshots) {
        const auto optKeep = m_pRaftLog->loadSnapshotFile();
        (void)m_fnCleanupSnapshots(optKeep.has_value() ? optKeep->m_desc.m_strPath
                                                       : std::string());
    }
    // §5.2：恢复完成后登记当前描述符的根持有。
    //
    // 顺序是先清理孤儿、再登记根持有：启动清理只保留描述符路径，运行期的在线回收则始终受
    // 根持有保护。
    {
        std::lock_guard<std::mutex> lkGuard(m_mtxRaft);
        if (!retainPendingInstallFileLocked()) {
            logWarn("engine.raft_snapshot_pending_file_protect_failed",
                    {{"node_id", m_strNodeId}});
            throw std::runtime_error("Raft 快照文件保护失败，拒绝启动");
        }
    }
    // 重放快照之后已提交的日志。
    //
    // - 只恢复到快照边界时，上一次快照之后提交的全部业务变更会在重启后静默消失，表现为
    //   已发布的版本回退成草稿。
    // - applyCommitted 只在 Raft 收到报文时推进，启动路径必须显式调用一次。
    // - 起点由是否发生恢复决定：restore 会整体替换状态机（先删旧键再写快照），把状态机
    //   重置到 snapshotIndex，(snapshotIndex, lastApplied] 的条目已被抹去，必须从
    //   snapshotIndex 重放才能重建。
    // - 未恢复时 RocksDB 活过了重启，已应用的条目不能重放：重放会覆盖更新后的状态，并让
    //   后续条目因前置条件（expected_parent、版本状态）失效而被丢弃。
    const uint64_t u64ReplayFrom =
        bRestored ? m_pRaftLog->snapshotIndex() : m_pRaftLog->lastApplied();
    m_u64LastApplied = u64ReplayFrom;
    m_u64ApplyFailedIndex = 0;
    m_u64ApplyCompletedIndex.store(u64ReplayFrom, std::memory_order_release);
    m_u64CommitIndex = u64ReplayFrom;
    const uint64_t u64Commit = std::max(m_pRaftLog->commitIndex(), u64ReplayFrom);
    if (u64Commit > u64ReplayFrom) {
        // 提交索引最多推进到本地实际拥有的最后一条日志。
        //
        // commit 大于 lastIndex 只发生在数据被外部删改时，按本地日志为准，不凭空推进。
        m_u64CommitIndex = std::min(u64Commit, m_pRaftLog->lastIndex());
    }
    // bReplayOk 区分重放已走完只是日志缺口，与重放中途状态机落盘失败。
    //
    // 前者是数据缺失，后者是瞬时故障；只有前者可以失败启动。
    bool bReplayOk = true;
    if (m_u64CommitIndex > m_u64LastApplied) {
        bReplayOk = applyCommitted();
        if (!bReplayOk) {
            // 重放期间状态机落盘失败（apply 抛异常、setLastApplied 失败）：不推进
            // lastApplied，服务起来后由后续心跳与复制重试同一条。
            //
            // - 不静默跳过，也不当成日志缺口失败启动。
            // - 一次 EIO 或磁盘满不该把节点永久 brick，缺口检查必须放行这条瞬时路径。
            logWarn("engine.raft_replay_incomplete", {{"node_id", m_strNodeId}});
        } else {
            logInfo("engine.raft_replay",
                    {{"node_id", m_strNodeId},
                     {"from", u64ReplayFrom},
                     {"to", m_u64CommitIndex}});
        }
    }
    // 日志缺口必须失败启动。
    //
    // - 判据：applyCommitted 返回 true（本地拥有的条目都已施加）后，lastApplied 仍落后于
    //   可重建的提交边界，说明中间条目缺失，已提交状态无法重建。
    // - 照常起服务会以陈旧状态参与投票与提交，后续依赖该缺口的复制也永远无法收敛。
    // - 只在 bReplayOk 时判缺口：applyCommitted 返回 false 表示重放被瞬时失败中断，
    //   lastApplied 落后是预期现象，由心跳重试。
    // - 可重建边界默认是 min(commitIndex, lastIndex)：commit 大于 lastIndex 只发生在数据
    //   被外部删改时。
    // - restore 之后还要至少重建到持久化的 lastApplied：状态机已被整体重置到
    //   snapshotIndex，若日志连节点曾应用过的条目都缺失，就是真正的缺口。只看 lastIndex
    //   会把 lastApplied 为 2、日志止于 1 这种丢失误判为可接受。
    uint64_t u64GapTarget = std::min(m_pRaftLog->commitIndex(), m_pRaftLog->lastIndex());
    if (bRestored) {
        u64GapTarget = std::max(
            u64GapTarget, std::min(m_pRaftLog->commitIndex(), m_pRaftLog->lastApplied()));
    }
    if (bReplayOk && m_u64LastApplied < u64GapTarget) {
        logWarn("engine.raft_replay_gap",
                {{"node_id", m_strNodeId},
                 {"last_applied", m_u64LastApplied},
                 {"commit_index", m_pRaftLog->commitIndex()}});
        throw std::runtime_error("Raft 日志缺口，拒绝启动");
    }
    m_strVotedFor = m_pRaftLog->votedFor();
    resetElectionTimer();
    startApplyWorker();
    startSnapshotWorker();  // 异步快照发送线程（§5.10）
    startReplicationWorkers();  // 并行复制工作线程
    logInfo("engine.raft_start",
            {{"node_id", m_strNodeId}, {"term", m_pRaftLog->currentTerm()},
             {"commit_index", m_u64CommitIndex}});
}

void RaftNode::stop() {
    // 先停复制工作线程。
    //
    // - 它们可能在 transport 上阻塞（100ms 截止兜底），也可能正要取 m_mtxRaft 合并应答。
    // - 必须在关闭 RaftLog 之前 join，否则会访问已关闭的日志。
    stopReplicationWorkers();
    // 再停快照工作线程，它可能正阻塞在一次 installSnapshot 上，join 会等它返回（由
    // transport 的 60s 截止兜底）。最后关日志，否则线程可能访问已关闭的 RaftLog。
    stopSnapshotWorker();
    stopApplyWorker();
    if (m_pRaftLog != nullptr) {
        m_pRaftLog->close();
    }
}

void RaftNode::setPeers(const std::vector<std::string> &vPeerIds) {
    std::lock_guard<std::mutex> lkGuard(m_mtxRaft);
    m_vPeers = vPeerIds;
    std::sort(m_vPeers.begin(), m_vPeers.end());
    m_vPeers.erase(std::unique(m_vPeers.begin(), m_vPeers.end()), m_vPeers.end());
}

std::vector<std::string> RaftNode::voters() const {
    std::lock_guard<std::mutex> lkGuard(m_mtxRaft);
    return m_vPeers;
}

std::vector<std::string> RaftNode::learners() const {
    std::lock_guard<std::mutex> lkGuard(m_mtxRaft);
    return m_vLearners;
}

RaftConfState RaftNode::committedConf() const {
    std::lock_guard<std::mutex> lkGuard(m_mtxRaft);
    return m_confCommitted;
}

bool RaftNode::isMember() const {
    std::lock_guard<std::mutex> lkGuard(m_mtxRaft);
    return std::find(m_vPeers.begin(), m_vPeers.end(), m_strNodeId) != m_vPeers.end() ||
           std::find(m_vLearners.begin(), m_vLearners.end(), m_strNodeId) !=
               m_vLearners.end();
}

bool RaftNode::isVoter() const {
    std::lock_guard<std::mutex> lkGuard(m_mtxRaft);
    // 本地资格（office fence）：只有生效与已提交投票集都含自身时才算"本地投票成员"。
    return localEligibleForElectionLocked();
}

std::vector<std::string> RaftNode::replicationPeersLocked() const {
    std::vector<std::string> vOut = m_vPeers;
    vOut.insert(vOut.end(), m_vLearners.begin(), m_vLearners.end());
    std::sort(vOut.begin(), vOut.end());
    vOut.erase(std::unique(vOut.begin(), vOut.end()), vOut.end());
    return vOut;
}

bool RaftNode::isConfPayload(const std::string &strPayload, RaftConfState *pConf) const {
    // 快速排除：普通业务命令不含该字面量，避免启动扫描/每次 apply 都解析 JSON。
    if (strPayload.find("raft_conf") == std::string::npos) {
        return false;
    }
    Json js;
    try {
        js = parseJsonStrict(strPayload, "raft entry");
    } catch (const std::exception &) {
        return false;
    }
    if (js.value("op", std::string()) != "raft_conf") {
        return false;
    }
    RaftConfState conf;
    std::string strError;
    if (!js.contains("conf") || !js.at("conf").is_object() ||
        !parseConfStateJson(canonicalJson(js.at("conf")), &conf, &strError)) {
        logWarn("engine.raft_conf_entry_invalid",
                {{"node_id", m_strNodeId}, {"error", strError}});
        return false;
    }
    if (pConf != nullptr) {
        *pConf = std::move(conf);
    }
    return true;
}

bool RaftNode::adoptConfEntryLocked(uint64_t u64Index, const RaftConfState &conf) {
    if (conf.m_u64ConfIndex != u64Index) {
        logWarn("engine.raft_conf_index_mismatch",
                {{"node_id", m_strNodeId}, {"entry", u64Index}, {"conf", conf.m_u64ConfIndex}});
        return false;
    }
    // 重放已提交前缀或当前 pending 均幂等；不能覆盖回滚所需的 previous 配置。
    if (u64Index <= m_confCommitted.m_u64ConfIndex || u64Index == m_u64ConfPendingIndex) {
        return true;
    }
    // 一次只允许一条未完成配置条目（Raft §4.1 单步变更）。
    if (m_u64ConfPendingIndex != 0 && m_u64ConfPendingIndex != u64Index) {
        logWarn("engine.raft_conf_change_in_flight",
                {{"node_id", m_strNodeId}, {"pending", m_u64ConfPendingIndex}});
        return false;
    }
    m_confPrevious = m_confActive;
    m_confPrevious.m_bSeeded = true;
    m_u64ConfPendingIndex = u64Index;
    m_confActive = conf;
    m_confActive.m_u64CommittedIndex = 0;
    m_confActive.m_bSeeded = true;
    m_vPeers = conf.m_vVoters;
    m_vLearners = conf.m_vLearners;
    // 新加入的复制目标必须初始化 next/match，否则 operator[] 的 0 会让
    // prevLogIndex 下溢。
    const uint64_t u64Next = m_pRaftLog->lastIndex() + 1;
    for (const std::string &strPeer : replicationPeersLocked()) {
        if (m_mapNextIndex.find(strPeer) == m_mapNextIndex.end()) {
            m_mapNextIndex[strPeer] = u64Next;
            m_mapMatchIndex[strPeer] = 0;
        }
    }
    return true;
}

bool RaftNode::commitConfLocked() {
    if (m_u64ConfPendingIndex == 0 || m_u64CommitIndex < m_u64ConfPendingIndex) {
        return true;
    }
    RaftConfState committed = m_confActive;
    committed.m_u64CommittedIndex = m_u64ConfPendingIndex;
    committed.m_bSeeded = true;
    if (!m_pRaftLog->saveConfState(committed)) {
        logWarn("engine.raft_conf_commit_persist_failed", {{"node_id", m_strNodeId}});
        return false;
    }
    // 驱逐窗口（§4.8）：本次提交若移除了投票成员，Leader 记下待送达集合。
    //
    // - 登记必须在 m_confCommitted 更新之前：差异要以旧已提交投票集为基准。
    // - 只有 Leader 登记，因为只有 Leader 会做收尾复制；Follower 的配置视图由下一次心跳
    //   或快照推进。
    if (m_eRole == RaftRole::kLeader) {
        recordEvictionTargetsLocked(m_confCommitted, committed);
    }
    m_confCommitted = committed;
    m_u64ConfPendingIndex = 0;
    // 被移除的投票节点在配置提交后退位，不再竞选。
    if (std::find(m_vPeers.begin(), m_vPeers.end(), m_strNodeId) == m_vPeers.end() &&
        m_eRole != RaftRole::kFollower) {
        // 故障注入点：移除自身的那条配置已提交并落盘，进程尚未完成退位。
        //
        // 重启后必须依据 conf_state 认定自己不是投票成员：readiness 为 false，写入返回
        // 503 node_not_member，且不再竞选（竞选会被立刻拒绝）。
        failpoint("membership_after_commit_before_stepdown");
        logWarn("engine.raft_conf_self_removed", {{"node_id", m_strNodeId}});
        m_eRole = RaftRole::kFollower;
        m_strLeaderId.clear();
        resetElectionTimer();
    }
    return true;
}

bool RaftNode::validatePersistedConfAgainstRetainedLogLocked(const RaftConfState &conf) const {
    if (!conf.m_bSeeded || conf.m_u64ConfIndex == 0) {
        return true;  // 播种配置没有日志条目可核对
    }
    // 已持久化配置的 committed 索引必须自洽且被 durable 提交（或快照边界）支撑：
    // - committed 不能晚于产生它的 conf 条目；
    // - conf 条目不能被 durable 提交/快照边界之外的状态声称已提交。
    const uint64_t u64DurableCommitted =
        std::max(m_pRaftLog->commitIndex(), m_pRaftLog->snapshotIndex());
    if (conf.m_u64CommittedIndex > conf.m_u64ConfIndex ||
        (conf.m_u64CommittedIndex != 0 &&
         conf.m_u64CommittedIndex != conf.m_u64ConfIndex) ||
        conf.m_u64ConfIndex > u64DurableCommitted) {
        logWarn("engine.raft_conf_committed_unsupported",
                {{"node_id", m_strNodeId},
                 {"conf_index", conf.m_u64ConfIndex},
                 {"committed_index", conf.m_u64CommittedIndex},
                 {"durable_committed", u64DurableCommitted}});
        return false;
    }
    const uint64_t u64SnapshotIndex = m_pRaftLog->snapshotIndex();
    // 已压进快照的配置条目不再保留，快照携带的配置才是该前缀的权威；下面按基线规则核对。
    if (conf.m_u64ConfIndex <= u64SnapshotIndex) {
        return true;
    }
    // 声称在快照之后：必须仍能在实际保留后缀中读到完全一致的配置条目。否则 conf_state
    // 与日志已经分叉，不能据此恢复投票集。
    const auto optEntry = m_pRaftLog->entryAt(conf.m_u64ConfIndex);
    if (!optEntry.has_value()) {
        logWarn("engine.raft_conf_entry_missing",
                {{"node_id", m_strNodeId}, {"conf_index", conf.m_u64ConfIndex}});
        return false;
    }
    RaftConfState entryConf;
    if (!isConfPayload(optEntry->m_strPayload, &entryConf) ||
        entryConf.m_u64ConfIndex != conf.m_u64ConfIndex ||
        entryConf.m_vVoters != conf.m_vVoters ||
        entryConf.m_vLearners != conf.m_vLearners) {
        logWarn("engine.raft_conf_entry_mismatch",
                {{"node_id", m_strNodeId}, {"conf_index", conf.m_u64ConfIndex}});
        return false;
    }
    return true;
}

bool RaftNode::replayRetainedConfEntriesLocked(uint64_t u64CommittedBoundary) {
    // 不高于快照边界的日志已被压缩，成员配置由快照基线（或保留的更新已提交配置）带回。
    // 从真实未压缩边界起步，不能逐个点读已不存在的历史索引。
    const uint64_t u64Start =
        std::max(m_confCommitted.m_u64ConfIndex, m_pRaftLog->snapshotIndex()) + 1;
    for (uint64_t u64Index = u64Start; u64Index <= m_pRaftLog->lastIndex(); ++u64Index) {
        const auto optEntry = m_pRaftLog->entryAt(u64Index);
        if (!optEntry.has_value()) {
            // 已施加区间允许存在与配置无关的历史空位（例如夹具保留 lastApplied 但删掉该
            // 条正文）；配置扫描不据此失败。待重放区间的真实缺口由既有业务重放/缺口检查
            // 负责，保持原有可恢复性判据，不能在这里放宽或改写错误类型。
            continue;
        }
        RaftConfState conf;
        if (!isConfPayload(optEntry->m_strPayload, &conf)) {
            continue;
        }
        if (!adoptConfEntryLocked(u64Index, conf)) {
            return false;
        }
        if (u64Index <= u64CommittedBoundary && !commitConfLocked()) {
            return false;
        }
    }
    return true;
}

bool RaftNode::applySnapshotConfBaselineLocked(const RaftConfState &conf,
                                               bool bSnapshotWinsAtEqualSeed) {
    if (conf.m_u64ConfIndex > m_pRaftLog->snapshotIndex()) {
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
    const RaftConfState confLocal = m_pRaftLog->confState();
    if (confLocal.m_bSeeded && conf.m_u64ConfIndex < confLocal.m_u64ConfIndex) {
        // 快照携带的是历史配置；持久化已提交配置已推进到更新索引。绝不把更旧的配置写回
        // conf_state，否则重启后会以旧投票集拒绝合法新 Leader 的复制。
        logWarn("engine.raft_snapshot_conf_stale_ignored",
                {{"node_id", m_strNodeId},
                 {"snapshot_conf_index", conf.m_u64ConfIndex},
                 {"persisted_conf_index", confLocal.m_u64ConfIndex}});
        m_confCommitted = confLocal;
        m_confActive = confLocal;
        m_confPrevious = confLocal;
        m_confPrevious.m_bSeeded = true;
        m_vPeers = confLocal.m_vVoters;
        m_vLearners = confLocal.m_vLearners;
        m_u64ConfPendingIndex = 0;
        return true;
    }
    if (confLocal.m_bSeeded && conf.m_u64ConfIndex == confLocal.m_u64ConfIndex) {
        // 同一配置索引必须逐项一致。
        if (conf.m_vVoters == confLocal.m_vVoters &&
            conf.m_vLearners == confLocal.m_vLearners) {
            m_confCommitted = confLocal;
            m_confActive = confLocal;
            m_confPrevious = confLocal;
            m_confPrevious.m_bSeeded = true;
            m_vPeers = confLocal.m_vVoters;
            m_vLearners = confLocal.m_vLearners;
            m_u64ConfPendingIndex = 0;
            return true;
        }
        // index 0 是播种/集群基线，没有对应日志条目。安装/合法接收时快照基线必须胜出，
        // 不能被本地 join-learner 的 provisional seed 静默覆盖；启动 file 路径保留持久化
        // 权威。index >0 的异内容只能是损坏。
        if (conf.m_u64ConfIndex != 0) {
            logWarn("engine.raft_snapshot_conf_mismatch",
                    {{"node_id", m_strNodeId}, {"conf_index", conf.m_u64ConfIndex}});
            return false;
        }
        if (!bSnapshotWinsAtEqualSeed) {
            logWarn("engine.raft_snapshot_seed_conf_mismatch_keep_local",
                    {{"node_id", m_strNodeId}});
            m_confCommitted = confLocal;
            m_confActive = confLocal;
            m_confPrevious = confLocal;
            m_confPrevious.m_bSeeded = true;
            m_vPeers = confLocal.m_vVoters;
            m_vLearners = confLocal.m_vLearners;
            m_u64ConfPendingIndex = 0;
            return true;
        }
        // fallthrough: 采纳快照的 index-0 cluster baseline
    }
    // 快照配置更新（或同索引 0 时快照基线胜出）：它覆盖日志被压缩的前缀，作为新的
    // authoritative base。
    if (!m_pRaftLog->saveConfState(conf)) {
        logWarn("engine.raft_snapshot_conf_persist_failed", {{"node_id", m_strNodeId}});
        return false;
    }
    m_confCommitted = conf;
    m_confActive = conf;
    m_confPrevious = conf;
    m_confPrevious.m_bSeeded = true;
    m_vPeers = conf.m_vVoters;
    m_vLearners = conf.m_vLearners;
    m_u64ConfPendingIndex = 0;
    return true;
}

bool RaftNode::adoptStartupSnapshotConfLocked(const std::string &strConfJson,
                                              bool bFileDescriptor) {
    if (strConfJson.empty()) {
        return true;  // 旧快照无配置：由调用方按 inline/file 既有语义决定是否失败关闭
    }
    RaftConfState conf;
    std::string strConfError;
    if (!parseConfStateJson(strConfJson, &conf, &strConfError)) {
        logWarn("engine.raft_snapshot_conf_invalid",
                {{"node_id", m_strNodeId}, {"error", strConfError}});
        return false;
    }
    // inline 启动沿用历史：同索引 0 冲突时以快照基线为准；file 启动以持久化 conf 为权威
    // （历史 file 路径不采纳描述符 conf），共享同一合并核心避免两套逻辑漂移。
    return applySnapshotConfBaselineLocked(conf, /*bSnapshotWinsAtEqualSeed=*/!bFileDescriptor);
}

bool RaftNode::installSnapshotWouldDropPersistedConfLocked(
    uint64_t u64SnapshotIndex, uint64_t u64SnapshotTerm, const std::string &strConfJson) const {
    if (strConfJson.empty()) {
        return false;  // 缺 conf 的拒绝由既有检查负责
    }
    RaftConfState confSnapshot;
    std::string strConfError;
    if (!parseConfStateJson(strConfJson, &confSnapshot, &strConfError)) {
        return false;  // 形状错误由调用方先拒绝
    }
    const RaftConfState confLocal = m_pRaftLog->confState();
    if (!confLocal.m_bSeeded || confLocal.m_u64ConfIndex == 0 ||
        confSnapshot.m_u64ConfIndex >= confLocal.m_u64ConfIndex) {
        // 同索引 >0 的异内容是损坏：在落盘前拒绝；index 0 的基线与本地 provisional seed
        // 不同是合法接收场景，交给共享合并核心采纳快照基线。
        if (confLocal.m_bSeeded && confSnapshot.m_u64ConfIndex == confLocal.m_u64ConfIndex &&
            confSnapshot.m_u64ConfIndex != 0 &&
            (confSnapshot.m_vVoters != confLocal.m_vVoters ||
             confSnapshot.m_vLearners != confLocal.m_vLearners)) {
            logWarn("engine.raft_snapshot_conf_mismatch_before_install",
                    {{"node_id", m_strNodeId}, {"conf_index", confSnapshot.m_u64ConfIndex}});
            return true;
        }
        return false;  // 快照携带同等或更新的可信配置
    }
    // 快照配置更旧：只能依赖保留的本地配置条目。若快照边界覆盖该条目、条目已缺失，
    // 或安装会丢弃承载它的后缀，则拒绝——不能仅按索引保留一个条目已消失的 conf。
    if (confLocal.m_u64ConfIndex <= u64SnapshotIndex) {
        logWarn("engine.raft_snapshot_conf_would_drop_committed",
                {{"node_id", m_strNodeId},
                 {"snapshot_index", u64SnapshotIndex},
                 {"persisted_conf_index", confLocal.m_u64ConfIndex}});
        return true;
    }
    if (!m_pRaftLog->entryAt(confLocal.m_u64ConfIndex).has_value()) {
        logWarn("engine.raft_snapshot_conf_entry_missing_before_install",
                {{"node_id", m_strNodeId},
                 {"persisted_conf_index", confLocal.m_u64ConfIndex}});
        return true;
    }
    const auto optTermAtBoundary = m_pRaftLog->termAt(u64SnapshotIndex);
    if (!optTermAtBoundary.has_value() || *optTermAtBoundary != u64SnapshotTerm) {
        logWarn("engine.raft_snapshot_conf_suffix_would_drop",
                {{"node_id", m_strNodeId},
                 {"snapshot_index", u64SnapshotIndex},
                 {"persisted_conf_index", confLocal.m_u64ConfIndex}});
        return true;
    }
    return false;
}

namespace {
// 只回答"顶层 cv 是否恰为受约束的数值"。
//
// - 只接受整数值（无符号或有符号且为正）：字符串 "13"、13.5、负数、缺省都不算。
// - 与 apply 侧边界的数值语义一致（那条路径只在数字时才比较版本），但不复制它的回落表。
// - 13 是 P3 的历史私有选择器；24 是已登记的 cv24 血缘维护族；26 是状态一致性族；
//   27 是 OpenAI 配置写入；30 是草稿 AI 来源写入。它们共用同一把追加锁内的在途成员配置
//   复核，避免"命令版本检查通过、真正追加前成员配置才在途"的竞态。
bool predecessorConfCvIsGuarded(const Json &jsCommand) {
    const auto iterCv = jsCommand.find("cv");
    if (iterCv == jsCommand.end()) {
        return false;
    }
    const auto fnIsNumber = [&iterCv](uint64_t u64Expected) -> bool {
        if (iterCv->is_number_unsigned()) {
            return iterCv->get<uint64_t>() == u64Expected;
        }
        if (iterCv->is_number_integer()) {
            return iterCv->get<int64_t>() == static_cast<int64_t>(u64Expected);
        }
        return false;
    };
    return fnIsNumber(13) || fnIsNumber(cmd::kLineageMaintenanceCommandVersion) ||
           fnIsNumber(cmd::kFeedbackReservationCommandVersion) ||
           fnIsNumber(cmd::kStateConsistencyCommandVersion) ||
           fnIsNumber(cmd::kAiOpenAiCommandVersion) ||
           fnIsNumber(cmd::kAiControlCommandVersion) ||
           fnIsNumber(cmd::kAiFrozenTaskCommandVersion) ||
           fnIsNumber(cmd::kAiAnnotationProvenanceCommandVersion) ||
           fnIsNumber(cmd::kAiAnnotationDraftCommandVersion) ||
           fnIsNumber(cmd::kAiAnnotationSubmitCommandVersion) ||
           fnIsNumber(cmd::kAiProductionCommandVersion) ||
           fnIsNumber(cmd::kAiConfigMetadataCommandVersion) ||
           fnIsNumber(cmd::kAiQcActivationCommandVersion) ||
           fnIsNumber(cmd::kAiQcEpisodeCommandVersion) ||
           fnIsNumber(cmd::kAiQcSyncEpisodeCommandVersion) ||
           fnIsNumber(cmd::kAnnotationRebindPreviewCommandVersion) ||
           // cv39：切换项目存在性复核，与 cv38 同一把追加锁内的在途配置复核。
           fnIsNumber(cmd::kSelectWebProjectV2CommandVersion) ||
           // cv40：训练冻结逐集来源唯一性（quality_workflow/snapshot-freeze）。
           fnIsNumber(cmd::kTrainingFreezeUniqueSourceCommandVersion) ||
           fnIsNumber(cmd::kActiveLearningProposalCommandVersion) ||
           fnIsNumber(cmd::kRecollectionSettlementCommandVersion) ||
           fnIsNumber(cmd::kActiveLearningAnnotationProposalCommandVersion) ||
           // cv45：原子 outbox 激活与 producer 边界共用追加锁内的在途配置复核。
           fnIsNumber(cmd::kAtomicOutboxCommandVersion);
}
}  // namespace

// 批次追加前的固定预检分类（P3）：只认"严格解析成功、为 JSON 对象、cv 恰为 13 或 24"。
//
// - 严格解析：截断/非 JSON/非对象一律不是受约束命令，交由既有路径按原样处理。
// - 数值语义与 apply/RPC 完全一致（`commandVersionOf`：缺省或非法回落基线），
//   因此 `"13"`（字符串）、13.5（浮点）、-13 都不会被蒙混成 13。
// - 不使用指标标签、不做子串匹配、不看调用方声明的版本：判定只来自命令字节本身。
// - 13 是 P3 的私有选择器，不是已登记/已广播版本；正常编码器永不写出它。
// - 解析异常只影响分类结果（按"不受约束"处理），且调用方保证在 m_mtxRaft 之外执行。
bool RaftNode::isPredecessorConfGuardedCommand(const std::string &strCommand) {
    try {
        const Json jsCommand = parseJsonStrict(strCommand, "raft command");
        if (!jsCommand.is_object()) {
            return false;
        }
        return predecessorConfCvIsGuarded(jsCommand);
    } catch (const std::exception &) {
        return false;
    }
}

// 血缘接入的只读接缝：只把 m_mtxRaft 保护下的既有字段复制出来，不做任何判断。
//
// - commitConfLocked：提交时 committed=active 且 m_u64CommittedIndex=pending，
//   故已提交配置恒有 committedIndex == confIndex。
// - adoptConfEntryLocked：在途配置主动把 m_confActive.m_u64CommittedIndex 置 0，
//   所以 active 的 0 是"已生效未提交"，不能当成"已提交到 0"。
// - m_confCommitted 读取时可能仍是默认值（尚未播种/未提交任何配置），调用方须以
//   返回快照自身的 m_bSeeded 判别，不能把"没有配置视图"误读成"conf_index=0 的已提交配置"。
void RaftNode::fillLineageAppendContextLocked(LineageAppendContext *pOut) const {
    pOut->m_eRole = m_eRole;
    pOut->m_bIsLeader = (m_eRole == RaftRole::kLeader);
    // RaftNode 不持有任期副本：任期只在 RaftLog 的内存字段里，currentTerm() 是
    // raftlog.h:138 的内联纯内存读取，不再取 RaftLog 的锁，也不触发任何持久化 IO。
    // 它与下面的成员配置快照在同一次 m_mtxRaft 内采样，故 term/index/voters 互相一致。
    pOut->m_u64Term = m_pRaftLog == nullptr ? 0 : m_pRaftLog->currentTerm();
    pOut->m_u64LeaderEpoch = m_u64LeaderEpoch;
    pOut->m_i64LeaderTermStartedMonotonicMs = m_i64LeaderTermStartedMonotonicMs;
    pOut->m_u64ConfPendingIndex = m_u64ConfPendingIndex;
    pOut->m_bSnapshotInstallPending = m_bSnapshotInstallPending;
    pOut->m_u64SnapshotInstallIndex = m_u64SnapshotInstallIndex;
    // 已提交配置整份复制（voters/learners 与 conf_index/committed_index 同一次采样）：
    // m_bSeeded 由启动播种（经 RaftLog::confState）与 commitConfLocked 置位，
    // 快照采纳路径经 parseConfStateJson 同样恒置位，故它随快照一起交回调用方判别。
    pOut->m_confCommitted = m_confCommitted;
    if (m_confActive.m_bSeeded) {
        pOut->m_bHaveActiveConf = true;
        pOut->m_u64ActiveConfIndex = m_confActive.m_u64ConfIndex;
    }
}

RaftNode::LineageAppendContext RaftNode::lineageAppendContext() const {
    LineageAppendContext ctxOut;
    std::lock_guard<std::mutex> lkGuard(m_mtxRaft);
    fillLineageAppendContextLocked(&ctxOut);
    return ctxOut;
}

bool RaftNode::rollbackConfLocked(uint64_t u64FromIndex) {
    if (m_u64ConfPendingIndex == 0 || u64FromIndex > m_u64ConfPendingIndex) {
        return true;
    }
    m_vPeers = m_confPrevious.m_vVoters;
    m_vLearners = m_confPrevious.m_vLearners;
    m_confActive = m_confPrevious;
    m_u64ConfPendingIndex = 0;
    return true;
}

void RaftNode::recordEvictionTargetsLocked(const RaftConfState &confOld,
                                           const RaftConfState &confNew) {
    // 重新成为成员的节点不再需要收尾，正常复制路径会追上它。
    // 先清掉这类残留，再登记这次真正被移除的投票成员。
    for (auto iter = m_mapEvictionPending.begin(); iter != m_mapEvictionPending.end();) {
        const bool bVoterAgain =
            std::find(confNew.m_vVoters.begin(), confNew.m_vVoters.end(), iter->first) !=
            confNew.m_vVoters.end();
        const bool bLearnerAgain =
            std::find(confNew.m_vLearners.begin(), confNew.m_vLearners.end(), iter->first) !=
            confNew.m_vLearners.end();
        if (bVoterAgain || bLearnerAgain) {
            iter = m_mapEvictionPending.erase(iter);
        } else {
            ++iter;
        }
    }
    for (const std::string &strRemoved : confOld.m_vVoters) {
        // 移除自身：本节点已 step-down，没有收尾复制对象。
        if (strRemoved == m_strNodeId) {
            continue;
        }
        if (std::find(confNew.m_vVoters.begin(), confNew.m_vVoters.end(), strRemoved) !=
            confNew.m_vVoters.end()) {
            continue;  // 仍在投票集：本次不是移除
        }
        // 降为 learner 仍是复制目标（replicationPeersLocked 含 learners），配置条目会走
        // 正常复制路径送达，因此不需要驱逐窗口。
        if (std::find(confNew.m_vLearners.begin(), confNew.m_vLearners.end(), strRemoved) !=
            confNew.m_vLearners.end()) {
            continue;
        }
        EvictionTarget target;
        target.m_u64ConfIndex = confNew.m_u64CommittedIndex;
        target.m_i64StartedMs = nowMs();
        target.m_i64DeadlineMs = target.m_i64StartedMs + m_i64EvictionWindowMs;
        // 收尾复制必须至少包含配置条目本身。
        //
        // - nextIndex 已存在时不得越过 conf_index：越过意味着这一批不含配置条目，即使 ACK
        //   也学不到已被移除。
        // - nextIndex 缺失时从日志末尾之后起步，由冲突回退收敛。
        const uint64_t u64LastIndex = m_pRaftLog->lastIndex();
        if (!m_mapNextIndex.contains(strRemoved)) {
            m_mapNextIndex[strRemoved] = u64LastIndex + 1;
        }
        m_mapNextIndex[strRemoved] =
            std::min(m_mapNextIndex[strRemoved], target.m_u64ConfIndex);
        if (!m_mapMatchIndex.contains(strRemoved)) {
            m_mapMatchIndex[strRemoved] = 0;
        }
        logInfo("engine.raft_eviction_window_start",
                {{"node_id", m_strNodeId},
                 {"peer", strRemoved},
                 {"conf_index", target.m_u64ConfIndex},
                 {"window_ms", m_i64EvictionWindowMs}});
        m_mapEvictionPending[strRemoved] = target;
    }
}

void RaftNode::expireEvictionTargetsLocked(int64_t i64Now) {
    for (auto iter = m_mapEvictionPending.begin(); iter != m_mapEvictionPending.end();) {
        if (i64Now < iter->second.m_i64DeadlineMs) {
            ++iter;
            continue;
        }
        const std::string strPeer = iter->first;
        const EvictionTarget target = iter->second;
        iter = m_mapEvictionPending.erase(iter);
        // 放弃与送达是两个可区分的结局：指标与日志都必须能让运维分辨。
        Metrics::instance().increment("sp_raft_eviction_window_expired_total");
        logWarn("engine.raft_eviction_window_expired",
                {{"node_id", m_strNodeId},
                 {"peer", strPeer},
                 {"conf_index", target.m_u64ConfIndex},
                 {"window_ms", m_i64EvictionWindowMs}});
    }
}

void RaftNode::noteEvictionDeliveredLocked(const std::string &strPeer, uint64_t u64MatchIndex) {
    const auto iter = m_mapEvictionPending.find(strPeer);
    if (iter == m_mapEvictionPending.end() || u64MatchIndex < iter->second.m_u64ConfIndex) {
        return;
    }
    const EvictionTarget target = iter->second;
    m_mapEvictionPending.erase(iter);
    Metrics::instance().increment("sp_raft_eviction_window_delivered_total");
    logInfo("engine.raft_eviction_window_delivered",
            {{"node_id", m_strNodeId},
             {"peer", strPeer},
             {"conf_index", target.m_u64ConfIndex},
             {"elapsed_ms", nowMs() - target.m_i64StartedMs}});
}

std::optional<uint64_t> RaftNode::proposeMembership(
    const std::vector<std::string> &vVoters, const std::vector<std::string> &vLearners,
    std::string &strError, const MembershipReplacementGuard *pReplacement,
    const uint64_t *pExpectedConfIndex, const MembershipHandoffMeta *pHandoff) {
    std::unique_lock<std::mutex> lkGuard(m_mtxRaft);
    if (m_eRole != RaftRole::kLeader) {
        strError = "not_leader";
        return std::nullopt;
    }
    if (vVoters.empty()) {
        strError = "membership_voters_empty";
        return std::nullopt;
    }
    // 保守判定：只要还存在未决成员配置就拒绝，不区分它是否已提交到日志。
    //
    // - 日志索引已提交但配置落盘失败的 pending 同样是"未决"，也仍然只有一条在途变更。
    // - 这是 proposeMembership 自身的准入判据；commitConfLocked 的提交资格另有一套更松的
    //   条件（提交本身就是把 pending 收尾），改这里不会放宽/收紧那条路径。
    if (m_u64ConfPendingIndex != 0) {
        strError = "membership_change_in_flight";
        return std::nullopt;
    }
    // 定向替换守卫（可选）：只在本次提供 guard 时施加，fail-closed，错误码稳定且非瞬态。
    //
    // - stale：调用方观察到的已提交配置索引已变（或已提交视图未播种/未自洽），必须先刷新；
    // - invalid：不是"移除一个已提交 voter 并提升一个已提交 learner"的精确变更（含重复项、
    //   角色集不匹配、目标不是 learner、被移除者仍在集合里等）；
    // - quorum_would_rise：替换后法定多数门槛会上升（只允许持平或下降）。
    // 全局不施加"多数门槛不得上升"的限制；这里只在声明式替换路径上判定。
    if (pReplacement != nullptr) {
        const auto fnHasDuplicate = [](const std::vector<std::string> &vNodes) {
            std::set<std::string> setSeen;
            for (const std::string &strNode : vNodes) {
                if (!setSeen.insert(strNode).second) return true;
            }
            return false;
        };
        const auto fnContains = [](const std::vector<std::string> &vNodes,
                                   const std::string &strNode) {
            return std::find(vNodes.begin(), vNodes.end(), strNode) != vNodes.end();
        };
        const auto fnSameSet = [](const std::vector<std::string> &vLeft,
                                  const std::vector<std::string> &vRight) {
            if (vLeft.size() != vRight.size()) return false;
            std::set<std::string> setLeft(vLeft.begin(), vLeft.end());
            return setLeft == std::set<std::string>(vRight.begin(), vRight.end());
        };
        const std::vector<std::string> &vCommittedVoters = m_confCommitted.m_vVoters;
        const std::vector<std::string> &vCommittedLearners = m_confCommitted.m_vLearners;
        if (!m_confCommitted.m_bSeeded ||
            pReplacement->m_u64ExpectedConfIndex != m_confCommitted.m_u64CommittedIndex ||
            m_confCommitted.m_u64CommittedIndex != m_confCommitted.m_u64ConfIndex) {
            strError = "membership_replace_stale";
            return std::nullopt;
        }
        const bool bActiveMatchesCommitted =
            fnSameSet(m_vPeers, vCommittedVoters) && fnSameSet(m_vLearners, vCommittedLearners);
        // retired 是**已经提交的独立退役**：它必须已不在任何已提交角色集里。本次替换只把
        // 已提交 learner（target）提升为投票者。
        const bool bGuardShapeOk =
            !pReplacement->m_strRetired.empty() && !pReplacement->m_strTarget.empty() &&
            pReplacement->m_strRetired != pReplacement->m_strTarget &&
            !fnHasDuplicate(vVoters) && !fnHasDuplicate(vLearners) &&
            bActiveMatchesCommitted &&
            !fnContains(vCommittedVoters, pReplacement->m_strRetired) &&
            !fnContains(vCommittedLearners, pReplacement->m_strRetired) &&
            fnContains(vCommittedLearners, pReplacement->m_strTarget) &&
            !fnContains(vCommittedVoters, pReplacement->m_strTarget);
        // 供给的目标角色集必须恰好是"已提交投票集原样 + target"，学习者集原样去掉 target
        // （集合比较，顺序无关）。retired 的移除不属于本次变更，因此不出现在期望集合里。
        if (bGuardShapeOk) {
            std::vector<std::string> vExpectedVoters = vCommittedVoters;
            vExpectedVoters.push_back(pReplacement->m_strTarget);
            std::vector<std::string> vExpectedLearners;
            for (const std::string &strNode : vCommittedLearners) {
                if (strNode != pReplacement->m_strTarget) vExpectedLearners.push_back(strNode);
            }
            if (!fnSameSet(vVoters, vExpectedVoters) ||
                !fnSameSet(vLearners, vExpectedLearners)) {
                strError = "membership_replace_invalid";
                return std::nullopt;
            }
        }
        if (!bGuardShapeOk) {
            strError = "membership_replace_invalid";
            return std::nullopt;
        }
        // 法定多数门槛 floor(N/2)+1：替换只允许持平或下降，上升则拒绝。
        const uint64_t u64OldQuorum = vCommittedVoters.size() / 2 + 1;
        const uint64_t u64NewQuorum = vVoters.size() / 2 + 1;
        if (u64NewQuorum > u64OldQuorum) {
            strError = "membership_quorum_would_rise";
            return std::nullopt;
        }
    } else if (pExpectedConfIndex != nullptr) {
        if (!m_confCommitted.m_bSeeded ||
            m_confCommitted.m_u64ConfIndex != m_confCommitted.m_u64CommittedIndex ||
            m_confCommitted.m_u64CommittedIndex != *pExpectedConfIndex) {
            strError = "membership_handoff_stale";
            return std::nullopt;
        }
    }
    for (const std::string &strLearner : vLearners) {
        if (std::find(vVoters.begin(), vVoters.end(), strLearner) != vVoters.end()) {
            strError = "membership_learner_is_voter";
            return std::nullopt;
        }
    }

    // 单节点变更的安全性论证依赖 |Δ| 为 1：任意旧多数派与任意新多数派必然相交。
    //
    // - 一次改两台会破坏该前提：两个不相交的多数派可能同时成立，分裂脑由此可达。
    // - 因此做硬校验：每类角色各最多一增一删，且同一集合内不得既增又删（两台换位
    //   |Δ| 为 2）。
    // - 放开复合变更必须先做联合共识。
    {
        // 本函数已持有 m_mtxRaft：只能读内部状态，不能再调 voters() 或 learners()，否则自锁。
        const std::vector<std::string> &vCurVoters = m_vPeers;
        const std::vector<std::string> &vCurLearners = m_vLearners;
        const auto countDelta = [](const std::vector<std::string> &vFrom,
                                   const std::vector<std::string> &vTo) {
            size_t u64Added = 0;
            size_t u64Removed = 0;
            for (const std::string &strNode : vTo) {
                if (std::find(vFrom.begin(), vFrom.end(), strNode) == vFrom.end()) {
                    ++u64Added;
                }
            }
            for (const std::string &strNode : vFrom) {
                if (std::find(vTo.begin(), vTo.end(), strNode) == vTo.end()) {
                    ++u64Removed;
                }
            }
            return std::make_pair(u64Added, u64Removed);
        };
        const auto pairVoters = countDelta(vCurVoters, vVoters);
        const auto pairLearners = countDelta(vCurLearners, vLearners);
        const bool bVoterSwap = pairVoters.first > 0 && pairVoters.second > 0;
        const bool bLearnerSwap = pairLearners.first > 0 && pairLearners.second > 0;
        if (pairVoters.first > 1 || pairVoters.second > 1 ||
            pairLearners.first > 1 || pairLearners.second > 1 ||
            bVoterSwap || bLearnerSwap) {
            strError = "membership_change_not_single_node";
            return std::nullopt;
        }
    }
    // 升票前必须证明目标已复制到已提交配置的日志索引。
    //
    // - matchIndex 是 Leader 侧唯一可观测的复制进度；未达门槛就升票，会让还没复制到配置
    //   条目的节点立刻计入多数派分母（§4.6）。
    // - 判据对所有这次新增的投票成员生效：直接以 voter 身份加入同样必须先追平，否则
    //   learner 的两阶段约束可以被绕过。
    // - 已提交配置索引为 0（仅播种、从未变更）时门槛为 0。
    const uint64_t u64CaughtUpBoundary = m_confCommitted.m_u64CommittedIndex;
    for (const std::string &strVoter : vVoters) {
        if (std::find(m_vPeers.begin(), m_vPeers.end(), strVoter) != m_vPeers.end()) {
            continue;  // 已在投票集：不是本次新增，无需重新追平
        }
        const auto iterMatch = m_mapMatchIndex.find(strVoter);
        const uint64_t u64Match = iterMatch == m_mapMatchIndex.end() ? 0 : iterMatch->second;
        if (u64Match < u64CaughtUpBoundary) {
            strError = "membership_learner_not_caught_up";
            return std::nullopt;
        }
    }
    RaftConfState conf;
    conf.m_u64ConfIndex = m_pRaftLog->lastIndex() + 1;
    conf.m_u64CommittedIndex = 0;
    conf.m_vVoters = vVoters;
    conf.m_vLearners = vLearners;
    conf.m_bSeeded = true;
    Json jsEntryPayload = {
        {"op", "raft_conf"},
        {"cv", 4},
        {"conf", parseJsonStrict(encodeConfStateJson(conf), "conf")}};
    if (pHandoff != nullptr && !pHandoff->m_strAdminOpId.empty() &&
        !pHandoff->m_strPayloadDigest.empty()) {
        jsEntryPayload["handoff"] = {{"admin_op_id", pHandoff->m_strAdminOpId},
                                     {"payload_digest", pHandoff->m_strPayloadDigest},
                                     {"conf_index", conf.m_u64ConfIndex}};
    }
    const std::string strPayload = dumpJson(jsEntryPayload);
    LogEntry entry;
    entry.m_u64Term = m_pRaftLog->currentTerm();
    entry.m_u64Index = conf.m_u64ConfIndex;
    entry.m_strPayload = strPayload;
    if (!m_pRaftLog->append({entry})) {
        strError = "membership_append_failed";
        return std::nullopt;
    }
    // 故障注入点（仅 SP_ENABLE_FAILPOINTS 构建）：配置条目已随日志落盘但尚未提交，
    // conf_state 仍指向上一条已提交配置。
    //
    // 重启后 start() 会从日志恢复 active 配置，committed 配置保持旧值。两种结局（新
    // Leader 提交它、日志截断丢弃它）都必须让 conf_index 不小于 committed_index，且两个
    // 视图各自自洽。
    failpoint("membership_after_append_before_commit");
    if (!adoptConfEntryLocked(entry.m_u64Index, conf)) {
        strError = "membership_adopt_failed";
        return std::nullopt;
    }
    m_mapMatchIndex[m_strNodeId] = entry.m_u64Index;
    // 单节点/已追上多数派时立即提交；多节点由随后一轮复制推进。
    advanceCommitIndex();
    const uint64_t u64Index = entry.m_u64Index;
    strError.clear();
    lkGuard.unlock();
    dispatchReplication();
    return u64Index;
}

std::vector<std::string> RaftNode::peers() const {
    std::lock_guard<std::mutex> lkGuard(m_mtxRaft);
    return m_vPeers;
}

bool RaftNode::isMember(const std::string &strNodeId) const {
    std::lock_guard<std::mutex> lkGuard(m_mtxRaft);
    // 成员 = 投票成员与 learner。
    //
    // - learner 也必须能收发 Raft RPC（AppendEntries、Propose、ReadIndex），否则永远复制
    //   不到配置条目、永远追不平，升票前必须追平的判据就永远满足不了，管理队列会一直
    //   blocked，节点也不就绪。
    // - 不是投票成员是另一个判定（isVoter），不能混在这里。
    return std::find(m_vPeers.begin(), m_vPeers.end(), strNodeId) != m_vPeers.end() ||
           std::find(m_vLearners.begin(), m_vLearners.end(), strNodeId) != m_vLearners.end();
}

bool RaftNode::isVoter(const std::string &strNodeId) const {
    std::lock_guard<std::mutex> lkGuard(m_mtxRaft);
    return isVoterLocked(strNodeId);
}

bool RaftNode::isVoterLocked(const std::string &strNodeId) const {
    // 成员表是排序去重的（setPeers 内保证）；这里只判投票集，learner 由 isMember 单独放行。
    // 这是**对端**身份判定（决定是否接受该 peer 的 RPC），与本地竞选资格分开。
    return std::find(m_vPeers.begin(), m_vPeers.end(), strNodeId) != m_vPeers.end();
}

bool RaftNode::localEligibleForElectionLocked() const {
    // 本地资格（office fence）：生效投票集与已提交投票集都必须含自身。
    //
    // - 只在未提交配置里的本地投票成员（例如刚被追加、尚未提交的 voter）不得自举当选；
    // - 纯 learner（只在 learners 里）同样不得竞选/当选/授票；
    // - 只约束本地发起侧：对端 isVoter(id)、check-quorum、复制集合、提交与快照规则不变。
    return std::find(m_vPeers.begin(), m_vPeers.end(), m_strNodeId) != m_vPeers.end() &&
           std::find(m_confCommitted.m_vVoters.begin(), m_confCommitted.m_vVoters.end(),
                     m_strNodeId) != m_confCommitted.m_vVoters.end();
}

void RaftNode::noteNonMemberRejectedLocked(const char *szMethod,
                                           const std::string &strFromNodeId) {
    m_u64NonMemberRejected.fetch_add(1, std::memory_order_relaxed);
    Metrics::instance().increment("sp_raft_non_member_rpc_rejected_total");
    // 脱敏：只记判定类别与来源 node_id。命令正文、载荷与凭据一律不进日志。
    logWarn("engine.raft_non_member_rejected",
            {{"node_id", m_strNodeId},
             {"method", szMethod},
             {"from_node_id", strFromNodeId},
             {"category", "not_voter"}});
}

size_t RaftNode::majority() const {
    return m_vPeers.size() / 2 + 1;
}

RaftRole RaftNode::role() const {
    std::lock_guard<std::mutex> lkGuard(m_mtxRaft);
    return m_eRole;
}

std::string RaftNode::leaderId() const {
    std::lock_guard<std::mutex> lkGuard(m_mtxRaft);
    return m_strLeaderId;
}

uint64_t RaftNode::currentTerm() const {
    std::lock_guard<std::mutex> lkGuard(m_mtxRaft);
    return m_pRaftLog->currentTerm();
}

bool RaftNode::isLeader() const {
    std::lock_guard<std::mutex> lkGuard(m_mtxRaft);
    return m_eRole == RaftRole::kLeader;
}

RaftConfState RaftNode::confState() const {
    // RaftLog 自身持锁；这里不额外持 m_mtxRaft，避免与日志锁形成嵌套。
    return m_pRaftLog->confState();
}

uint64_t RaftNode::commitIndex() const {
    std::lock_guard<std::mutex> lkGuard(m_mtxRaft);
    return m_u64CommitIndex;
}

bool RaftNode::lineageProbeTokenMatchesLockedForTest(
    const lineage_activation_probe::ProbeToken &token,
    std::chrono::steady_clock::time_point tpDeadline) const {
    // **调用方必须已持有 m_mtxRaft**；本函数只读内存快照，无 IO/回调/指标/追加。
    if (m_eRole != RaftRole::kLeader || m_pRaftLog == nullptr) {
        return false;
    }
    const uint64_t u64Term = m_pRaftLog->currentTerm();
    if (u64Term == 0 || m_u64LeaderEpoch == 0) {
        return false;
    }
    // 无在途成员变更、无快照安装（含"安装索引非 0"的模糊态）、未 apply halt。
    if (m_u64ConfPendingIndex != 0 || m_bSnapshotInstallPending ||
        m_u64SnapshotInstallIndex != 0 || m_bApplyHalted.load()) {
        return false;
    }
    constexpr std::size_t kMaxRoleEntries = lineage_cv13::kMaxRoleEntries;
    constexpr std::size_t kMaxIdBytes = lineage_cv13::kMaxNodeIdBytes;
    // 单向量比较：计数必须相等、本地每项有界；直接相等即过，否则只排序**本地副本**
    // 再与不可变的 canonical 令牌向量比较（不与另一角色混合，不吞掉重复项）。
    const auto fnRolesMatch = [](const std::vector<std::string> &vLocal,
                                 const std::vector<std::string> &vCanonical) {
        if (vLocal.size() != vCanonical.size()) return false;
        if (vLocal.size() > kMaxRoleEntries) return false;
        for (const std::string &strId : vLocal) {
            if (strId.empty() || strId.size() > kMaxIdBytes) return false;
        }
        if (vLocal == vCanonical) return true;
        std::vector<std::string> vSortedLocal = vLocal;
        std::sort(vSortedLocal.begin(), vSortedLocal.end());
        return vSortedLocal == vCanonical;
    };
    // 单个配置快照是否与令牌一致：角色逐向量比较；合计计数门槛在比较前先判。
    const auto fnConfigMatches = [&fnRolesMatch](const RaftConfState &conf,
                                                 const lineage_activation_probe::ProbeToken &tok) {
        if (conf.m_vVoters.size() > kMaxRoleEntries ||
            conf.m_vLearners.size() > kMaxRoleEntries - conf.m_vVoters.size()) {
            return false;
        }
        return fnRolesMatch(conf.m_vVoters, tok.m_vVoters) &&
               fnRolesMatch(conf.m_vLearners, tok.m_vLearners);
    };
    // 已提交配置：必须已播种、committed == conf（index 0 的播种夹具同样要求相等）、
    // 角色与令牌一致、且本节点在其 voters 内。
    if (!m_confCommitted.m_bSeeded ||
        m_confCommitted.m_u64CommittedIndex != m_confCommitted.m_u64ConfIndex) {
        return false;
    }
    if (!fnConfigMatches(m_confCommitted, token)) {
        return false;
    }
    if (std::find(m_confCommitted.m_vVoters.begin(), m_confCommitted.m_vVoters.end(),
                  m_strNodeId) == m_confCommitted.m_vVoters.end()) {
        return false;
    }
    // 生效配置：必须已播种、索引与已提交相同、角色也与同一令牌一致。
    // - active 的 committed_index 在真实提交后**仍可能为 0**（commitConfLocked 只给
    //   committed 副本写水位），因此这里允许 0 或等于其 conf_index，**不**要求与
    //   committed.committed_index 相等。
    if (!m_confActive.m_bSeeded ||
        m_confActive.m_u64ConfIndex != m_confCommitted.m_u64ConfIndex ||
        (m_confActive.m_u64CommittedIndex != 0 &&
         m_confActive.m_u64CommittedIndex != m_confActive.m_u64ConfIndex)) {
        return false;
    }
    if (!fnConfigMatches(m_confActive, token)) {
        return false;
    }
    // 令牌描述的本地身份必须与当前快照一致。
    if (token.m_u64LeaderTerm != u64Term || token.m_u64LeaderEpoch != m_u64LeaderEpoch ||
        token.m_u64ConfIndex != m_confCommitted.m_u64ConfIndex) {
        return false;
    }
    // ---- 截止：同一 Clock::now 下比较，避免攻击者输入触发减法溢出 ----
    const auto tpNow = std::chrono::steady_clock::now();
    if (!(tpDeadline > tpNow) || !(tpDeadline <= tpNow + std::chrono::seconds(5))) {
        return false;
    }
    return true;
}

bool RaftNode::lineageProbeTokenMatchesForTest(
    const lineage_activation_probe::ProbeToken &token,
    std::chrono::steady_clock::time_point tpDeadline) const {
    // ---- 锁外：令牌形状与大小预算（不复制、不取锁）----
    // 复用 B1.1/B2 的同一判据：term/epoch 非零、角色集合非空/排序唯一/不交叠/合计 ≤512，
    // 每个 ID 走 cv13 的安全边缘（长度/UTF-8/无逗号/无首尾空白）。
    if (!lineage_activation_probe::detail::isUsableToken(token)) {
        return false;
    }
    std::lock_guard<std::mutex> lkGuard(m_mtxRaft);
    return lineageProbeTokenMatchesLockedForTest(token, tpDeadline);
}

uint64_t RaftNode::appliedIndex() const {
    std::lock_guard<std::mutex> lkGuard(m_mtxRaft);
    return m_u64LastApplied;
}

uint64_t RaftNode::snapshotIndex() const {
    std::lock_guard<std::mutex> lkGuard(m_mtxRaft);
    return m_pRaftLog == nullptr ? 0 : m_pRaftLog->snapshotIndex();
}

bool RaftNode::confirmLeader() const {
    std::lock_guard<std::mutex> lkGuard(m_mtxRaft);
    // Leader 自身；或已从 Leader 心跳得知其身份且仍在选举窗口内。
    return m_eRole == RaftRole::kLeader || !m_strLeaderId.empty();
}

void RaftNode::resetElectionTimer() {
    // 选举超时必须让各节点错开足够远，否则会永久分裂投票。
    //
    // - Leader 宕机后，两个存活节点若几乎同时超时，会在同一任期各自投自己、互相拒票。
    // - 一轮投票还要向死节点发 RPC（阻塞到 Raft 截止约 100ms），于是每轮撞车，任期不断
    //   攀升却选不出 Leader。
    // - 仅靠随机数不够：std::random_device 在多进程下可能给出接近的值。
    // - 这里按节点在排序成员表里的名次做确定性错开，步长 200ms 大于一轮投票的耗时；
    //   再叠加小幅随机扰动，避免长期同步。
    const int nSpreadMs = 200;
    int nRank = 0;
    {
        std::vector<std::string> vSorted = m_vPeers;
        std::sort(vSorted.begin(), vSorted.end());
        const auto iterSelf = std::find(vSorted.begin(), vSorted.end(), m_strNodeId);
        if (iterSelf != vSorted.end()) {
            nRank = static_cast<int>(std::distance(vSorted.begin(), iterSelf));
        }
    }
    std::random_device randomDevice;
    const int nJitter = static_cast<int>(randomDevice() % 100);
    const int nTimeout = kElectionTimeoutMinMs + nRank * nSpreadMs + nJitter;
    m_i64ElectionDeadlineMs = nowMs() + nTimeout;
}

void RaftNode::becomeFollower(uint64_t u64Term) {
    if (u64Term > m_pRaftLog->currentTerm()) {
        // 进入更高任期必须同时清空内存与持久化的投票记录。
        //
        // - 只清 RaftLog 会留下陈旧的 m_strVotedFor，而 handleRequestVote 的 bCanVote 读的
        //   正是它：节点投过的候选人一旦宕机，本节点在后续任期永远拒票，集群再也选不出
        //   Leader。
        // - 涨任期与清投票合并为一次 setTermAndVote：单次 persistMeta，两次 fsync 减为一次。
        m_strVotedFor.clear();
        m_pRaftLog->setTermAndVote(u64Term, "");
    }
    m_eRole = RaftRole::kFollower;
    m_strLeaderId.clear();
    resetElectionTimer();
}

void RaftNode::becomeCandidate() {
    // 三阶段：锁内改状态并取快照，锁外发 RPC，锁内校验并计票。
    //
    // 关键约束：绝不在持有 m_mtxRaft 时发起 RPC。两个节点同时竞选时，各自持锁等待对端
    // 的 RPC 处理（其入口也要同一把锁），会形成跨进程锁环，选举永久卡死。
    RequestVoteArgs argsTemplate;
    std::vector<std::string> vPeers;
    {
        std::lock_guard<std::mutex> lkGuard(m_mtxRaft);
        // 快照安装未完成：节点处于恢复状态，仍带半恢复的 MetaState，不得参与竞选并当选，
        // 否则会以未恢复的状态服务与投票。
        //
        // tick 已在决策前检查；这里再查一次，防止决定竞选之后、真正执行之前状态变化
        // （例如并发安装失败）。
        if (m_bSnapshotInstallPending) {
            return;
        }
        // tick 决策后会释放锁，其间可能收到有效心跳与投票并续期，或已有另一次竞选成功。
        // 必须在执行前重检，不能凭过期决定抬高任期。
        if (m_eRole == RaftRole::kLeader || nowMs() < m_i64ElectionDeadlineMs) {
            return;
        }
        // 非投票成员（被移除或纯 learner）不得竞选；本地资格（office fence）要求生效与
        // 已提交投票集都含自身，尚未提交的本节点投票成员也不得自举当选。
        if (!localEligibleForElectionLocked()) {
            return;
        }
        // 只有真正发起的竞选计一次。
        //
        // 被移除节点在上一行已返回，因此被移除节点重启后该计数恒为 0，可以直接证明它没有
        // 参与竞选，不必依赖日志文本。
        Metrics::instance().increment("sp_raft_election_attempts_total");
        logInfo("engine.raft_election_started",
                {{"node_id", m_strNodeId}, {"term", m_pRaftLog->currentTerm()},
                 {"deadline_overdue_ms", nowMs() - m_i64ElectionDeadlineMs}});
        m_eRole = RaftRole::kCandidate;
        // 竞选期间没有确定的 Leader，必须清空 m_strLeaderId。
        // 否则 ready() 会依据陈旧的 Leader 值报告就绪，把写流量放给一个尚未选出 Leader 的集群。
        m_strLeaderId.clear();
        // 涨任期与自投合并为一次 setTermAndVote：只做一次 persistMeta。
        m_strVotedFor = m_strNodeId;
        m_pRaftLog->setTermAndVote(m_pRaftLog->currentTerm() + 1, m_strNodeId);
        resetElectionTimer();
        argsTemplate.m_u64Term = m_pRaftLog->currentTerm();
        argsTemplate.m_strCandidateId = m_strNodeId;
        argsTemplate.m_u64LastLogIndex = m_pRaftLog->lastIndex();
        argsTemplate.m_u64LastLogTerm = m_pRaftLog->lastTerm();
        vPeers = m_vPeers;
    }

    size_t nVotes = 1;  // 自投已计入
    for (const std::string &strPeer : vPeers) {
        if (strPeer == m_strNodeId || m_pTransport == nullptr) {
            continue;
        }
        const auto optReply = m_pTransport->requestVote(strPeer, argsTemplate);
        if (!optReply.has_value()) {
            continue;
        }
        std::lock_guard<std::mutex> lkGuard(m_mtxRaft);
        if (optReply->m_u64Term > m_pRaftLog->currentTerm()) {
            becomeFollower(optReply->m_u64Term);
            return;
        }
        // 任期已变（例如收到更高任期的 AppendEntries）时本次竞选作废。
        if (m_pRaftLog->currentTerm() != argsTemplate.m_u64Term ||
            m_eRole != RaftRole::kCandidate) {
            return;
        }
        if (optReply->m_bVoteGranted) {
            ++nVotes;
        }
    }

    std::lock_guard<std::mutex> lkGuard(m_mtxRaft);
    if (m_eRole != RaftRole::kCandidate ||
        m_pRaftLog->currentTerm() != argsTemplate.m_u64Term) {
        return;
    }
    // 最终当选前的本地资格复核：竞选期间配置可能变化（例如本节点生效但未提交）。
    if (!localEligibleForElectionLocked()) {
        return;
    }
    if (nVotes >= majority()) {
        becomeLeader();
    }
}

void RaftNode::becomeLeader() {
    // 守卫最终领导转换：本地资格（office fence）不成立的节点绝不进入 Leader 角色。
    // 调用方必须持 m_mtxRaft（tick/becomeCandidate/forceBecomeLeaderForTest 均如此）。
    // 合法播种投票者的 forceBecomeLeaderForTest 语义不变；被移除或未提交的本地 voter 会
    // 保持原角色，不追加 no-op、不广播成为 Leader。
    if (!localEligibleForElectionLocked()) {
        return;
    }
    m_eRole = RaftRole::kLeader;
    m_strLeaderId = m_strNodeId;
    // 领导代际递增：异步复制的过期结果据此丢弃。
    ++m_u64LeaderEpoch;
    m_mapPeerApplyProgress.clear();
    // 新领导代际必须丢弃上一任期/上一届领导的能力缓存；否则没有 refresh 在途时，
    // 再次当选会沿用旧表。测试注入应在当选后完成。
    m_mapPeerSnapshotCapabilities.clear();
    // 新 Leader 必须在本任期追加一条空条目（Raft §5/§6）。
    //
    // - advanceCommitIndex 只提交当前任期且多数派已匹配的条目。
    // - 选举刚结束时日志里全是旧任期的条目；不追加 no-op，从当选到第一条客户端写入之间
    //   commitIndex 无法前进，已复制到多数派却未提交的条目也一直不施加。
    // - 于是这个窗口内的读即使 ReadIndex 确认通过，也可能返回旧状态。
    LogEntry entryNoop;
    entryNoop.m_u64Term = m_pRaftLog->currentTerm();
    entryNoop.m_u64Index = m_pRaftLog->lastIndex() + 1;
    entryNoop.m_strPayload = kStrNoopCommand;
    const bool bNoopAppended = m_pRaftLog->append({entryNoop});
    // 追加失败时不谎报 matchIndex：沿用当前 lastIndex。
    const uint64_t u64NoopIndex = bNoopAppended ? entryNoop.m_u64Index : m_pRaftLog->lastIndex();
    const uint64_t u64Next = u64NoopIndex + 1;
    for (const std::string &strPeer : replicationPeersLocked()) {
        m_mapNextIndex[strPeer] = u64Next;
        m_mapMatchIndex[strPeer] = 0;
    }
    m_mapNextIndex[m_strNodeId] = u64Next;
    m_mapMatchIndex[m_strNodeId] = u64NoopIndex;
    // check-quorum 重新开始累计：每个 peer 记满额初始窗口，视为刚刚应答过。
    //
    // 给新 Leader 一个完整窗口去建立联系，避免当选即误判失联而立刻退位。
    m_mapLastAckMs.clear();
    // ReadIndex 的序号屏障清空，避免被移除 peer 的旧条目长期滞留。
    //
    // 清空不影响正确性：任何新读取的屏障都不小于清空前的计数器值。
    m_mapLastAckSeq.clear();
    const int64_t i64Now = nowMs();
    m_i64LeaderTermStartedMonotonicMs = i64Now;
    for (const std::string &strPeer : m_vPeers) {
        m_mapLastAckMs[strPeer] = i64Now;
    }
    m_i64LastHeartbeatMs = 0;  // 立即触发一次心跳
    logInfo("engine.raft_leader", {{"node_id", m_strNodeId},
                                    {"term", m_pRaftLog->currentTerm()},
                                    {"noop_index", u64NoopIndex}});
}

}  // namespace engine
}  // namespace sp
