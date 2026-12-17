#pragma once

/**
 * @file raftnode.h
 * @brief 单地域三节点 Raft 的节点实现。
 *
 * 多数派继续服务，少数派拒绝写入；元数据线性一致（Leader 的 ReadIndex 或当前任期确认）。
 * 日志驱动状态机（engine/metastate），条目提交后才可读。协议见
 * `docs/store-architecture.md` §2/§5。
 *
 * 约束：
 *   - 协议状态由 m_mtxRaft 串行保护；复制与状态机施加使用独立工作线程，避免磁盘施加阻塞
 *     心跳与复制确认。读写返回仍等待各自的提交与施加边界。
 *   - 状态机接口 `apply(std::string strCommand)` 返回命令的确定性结果（JSON 文本），命令
 *     语义由 service 层定义。
 */

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "common/config.h"
#include "engine/lineage_probe_append_fixture.h"
#include "engine/raftlog.h"
#include "engine/snapshotchunk.h"
#include "engine/snapshotfile.h"

namespace sp {
namespace engine {

class MetaState;

// propose 对本地日志追加结果的保守分类。
//
// - kKnownNotAppended：本次调用从未进入 RaftLog::append，调用方可安全重试/转发。
// - kMaybeAppended：已进入 append 但未确认成功（append 返回 false 或抛异常）；
//   磁盘结果不确定，调用方不得重发。
// - kAppended：append 已返回 true（本地 durable）；即使后续身份变化/超时返回 nullopt，
//   条目已在本机日志中，调用方不得重发。
enum class ProposeAppendDisposition {
    kKnownNotAppended = 0,
    kMaybeAppended = 1,
    kAppended = 2,
};

enum class RaftRole { kFollower, kCandidate, kLeader };

// 前向声明：B2.3 的测试only recheck 只读该结构，不在头文件引入纯逻辑探测库。
namespace lineage_activation_probe {
struct ProbeToken;
}  // namespace lineage_activation_probe

// 前向声明：P4 B3.6 的**测试专用**运行期证据观测器（在测试 TU 内实现）。它需要以
// std::try_to_lock 非阻塞地试探 m_mtxApply/m_mtxRaft 并读取少量发布状态；仅为它授予友元，
// 不新增任何生产公开访问器，也不改变锁/生命周期语义。
namespace lineage_evidence_fixture {
class RunningEvidenceHarness;
/**
 * @brief P4 完成阶段 1a 的**测试专用**提交后施加夹具（在测试 TU 内实现）。
 *
 * 只被授予"在 `start()` 之前装配 `m_fnCommittedActivationApply`"的友元权限：
 * 没有公开 setter，也没有默认/构造/RPC 接线；运行期不可再改。
 */
class CommittedActivationApplyHarness;
/**
 * @brief P4 2B2b 的**测试专用**入站激活栅栏夹具（在测试 TU 内实现）。
 *
 * 只被授予在 `start()` 之前设置 `m_pActivationInstallFenceMetaForTest` 的窄友元权限：
 * 该指针必须指向与 restore 回调同一个、由夹具独占持有的 MetaState；无生产接线、
 * 公开 setter、配置项或运行期开关，默认 null 完全保持既有分支。
 */
class InboundActivationFenceHarness;
/**
 * @brief P4 2C1 的**测试专用**自动 format2 本地快照发布夹具（在测试 TU 内实现）。
 *
 * 只被授予在 `start()` 之前把 `m_bActivationInlineSnapshotWitnessForTest` 置为 true 的窄
 * 友元权限：无生产接线、公开 setter、配置项或运行期开关；默认 false 完全保持既有分支。
 */
class AutomaticActivationSnapshotHarness;
}  // namespace lineage_evidence_fixture

/**
 * @brief 命令应用函数：把已提交命令施加到 MetaState，返回 JSON 结果字符串。
 * @param u64Index 该命令的 Raft 日志索引；状态机据此对"已施加、lastApplied 未持久化"
 *                 的重放做幂等判定（同一索引重放只返回存量结果，不再产生副作用）。
 *
 * 必须在所有节点上确定性执行：相同日志得到相同状态与相同结果。
 */
using ApplyFn = std::function<std::string(uint64_t u64Index, const std::string &strCommand)>;
using ApplyFnWithTerm =
    std::function<std::string(uint64_t u64Index, uint64_t u64EntryTerm,
                              const std::string &strCommand)>;
// 快照函数：导出状态机全量状态（JSON）。
using SnapshotFn = std::function<std::string()>;
using FinishJsonSnapshotFn =
    std::function<std::string(const std::shared_ptr<SnapshotExportHandle> &)>;
// 恢复函数：从快照恢复状态机。
using RestoreFn = std::function<bool(const std::string &strSnapshot)>;
// format:3 文件式快照：两阶段导出。begin 在持有 m_mtxRaft 时调用
//（捕获边界与同一个 RocksDB Snapshot），finish 在锁外序列化落盘。空表示该节点不支持
// 文件式导出（回退旧 JSON 路径）。
using BeginFileSnapshotFn = std::function<std::shared_ptr<SnapshotExportHandle>(
    uint64_t u64SnapshotIndex, uint64_t u64SnapshotTerm)>;
using FinishFileSnapshotFn = std::function<bool(const std::shared_ptr<SnapshotExportHandle> &,
                                                SnapshotFileDescriptor *)>;
// 按描述符安装 format:3 快照（分批清空并重建六个 CF）。空表示不支持。
using RestoreFileFn = std::function<bool(const SnapshotFileDescriptor &, uint64_t, uint64_t)>;
// 孤儿快照文件清理（启动时，保留当前描述符路径）。
using CleanupSnapshotFn = std::function<uint64_t(const std::string &strKeepPath)>;

struct RequestVoteArgs {
    uint64_t m_u64Term = 0;
    std::string m_strCandidateId;
    uint64_t m_u64LastLogIndex = 0;
    uint64_t m_u64LastLogTerm = 0;
};

struct RequestVoteReply {
    uint64_t m_u64Term = 0;
    bool m_bVoteGranted = false;
};

struct AppendEntriesArgs {
    uint64_t m_u64Term = 0;
    std::string m_strLeaderId;
    uint64_t m_u64PrevLogIndex = 0;
    uint64_t m_u64PrevLogTerm = 0;
    std::vector<LogEntry> m_vEntries;
    uint64_t m_u64LeaderCommit = 0;
};

struct AppendEntriesReply {
    uint64_t m_u64Term = 0;
    bool m_bSuccess = false;
    // 冲突回退提示：Leader 据此快速收敛 NextIndex，不回退一格一格试。
    uint64_t m_u64ConflictIndex = 0;
    // 冲突位置的本端任期（0 表示无信息：日志过短，或旧节点未回填该字段），以及本端日志中
    // 该任期的首个索引。
    //
    // Leader 据 conflict_term 一轮跳过整个冲突任期（Raft §5.3：术语上收敛到 O(1~2) 轮）。
    uint64_t m_u64ConflictTerm = 0;
    uint64_t m_u64ConflictFirstIndex = 0;
    bool m_bHasAppliedIndex = false;
    uint64_t m_u64AppliedIndex = 0;
};

/**
 * @brief 安装快照的应答：服务端当前任期与是否安装成功。
 *
 * 应答带服务端任期，收到更高任期的 Leader 据此降级。
 */
struct InstallSnapshotReply {
    uint64_t m_u64Term = 0;
    bool m_bSuccess = false;
};

// 节点间 RPC 发送器：由 service 层注入（Protobuf over TLS 长连接）。
// 初版用进程内直达或本地回环实现；契约与 docs/store-design.md §5 一致。
class RaftTransport {
public:
    virtual ~RaftTransport() = default;
    virtual std::optional<RequestVoteReply> requestVote(const std::string &strPeerId,
                                                        const RequestVoteArgs &args) = 0;
    virtual std::optional<AppendEntriesReply> appendEntries(const std::string &strPeerId,
                                                           const AppendEntriesArgs &args) = 0;
    // 安装快照（日志压缩后追赶落后节点，§8）。返回对端应答（含其当前任期）；
    // nullopt 表示对端不可达。
    virtual std::optional<InstallSnapshotReply> installSnapshot(
        const std::string &strPeerId, uint64_t u64Term, const std::string &strLeaderId,
        uint64_t u64SnapshotIndex, uint64_t u64SnapshotTerm,
        const std::string &strSnapshot) = 0;
    // 分块快照：发送单块到对端，返回对端应答。默认返回 nullopt，
    // 表示该传输实现不支持分块路径（旧 transport 或不支持的对端），调用方据此
    // 停止本次分块传输并回退，绝不因"方法不存在"而崩溃。装好 gRPC 的实现覆写它。
    virtual std::optional<InstallSnapshotReply> installSnapshotChunked(
        const std::string & /*strPeerId*/, const SnapshotChunkMessage & /*msg*/) {
        return std::nullopt;
    }
    // 查询对端快照能力（Membership RPC 扩展字段）。默认 nullopt 表示
    // 未上报（旧二进制）时，发送侧按旧能力处理，继续用旧方法。
    virtual std::optional<SnapshotCapabilities> membershipSnapshotCapabilities(
        const std::string & /*strPeerId*/) {
        return std::nullopt;
    }
};

class RaftNode {
public:
    RaftNode(Config pConfig, const std::string &strNodeId, RaftTransport *pTransport,
              ApplyFn fnApply, SnapshotFn fnSnapshot, RestoreFn fnRestore);
    // format:3 文件式快照的扩展构造：额外注入两阶段导出/按描述符安装/
    // 孤儿清理。留空则退化为旧 JSON 路径（混跑期用）。
    RaftNode(Config pConfig, const std::string &strNodeId, RaftTransport *pTransport,
              ApplyFn fnApply, SnapshotFn fnSnapshot, RestoreFn fnRestore,
              BeginFileSnapshotFn fnBeginFile, FinishFileSnapshotFn fnFinishFile,
              RestoreFileFn fnRestoreFile, CleanupSnapshotFn fnCleanup);
    ~RaftNode();
    RaftNode(const RaftNode &) = delete;
    RaftNode &operator=(const RaftNode &) = delete;

    void start();
    void stop();

    // 以下访问器由 ticker 线程与请求线程并发读取，必须加锁；按值返回避免
    // 调用方持有已解锁的引用（§5 单线程驱动状态机）。
    RaftRole role() const;
    std::string leaderId() const;
    uint64_t currentTerm() const;
    bool isLeader() const;
    // 成员配置：持久化投票集与 learner 集；首次启动由 CLUSTER_NODES 播种。
    RaftConfState confState() const;
    // 已提交与已应用索引：读路径据此判断本地是否已跟上 Leader（§6.1 ReadIndex）。
    uint64_t commitIndex() const;
    uint64_t appliedIndex() const;
    // 快照边界（lastIncludedIndex）：日志中 <= 该索引的条目已被压缩。
    //
    // - 只读访问器，供维护侧判定"某条已施加命令的日志条目是否还可能被重放"（管理记录
    //   保留期回收）。
    // - 0 表示还没有快照、日志未压缩：此状态下不能证明任何条目不会被重放。
    uint64_t snapshotIndex() const;

    // 集群成员（含自身）；成员变更由 ControlService 驱动（§5）。
    void setPeers(const std::vector<std::string> &vPeerIds);
    // ---- 成员变更 ----
    // 当前生效（已追加）与已提交的投票集、learner 集。Leader 发起一次单步变更：一次只允许
    // 一条未完成配置条目；成功返回日志索引。
    std::vector<std::string> voters() const;
    std::vector<std::string> learners() const;
    RaftConfState committedConf() const;
    // 血缘接入：一次 m_mtxRaft 内的只读取样。纯内存，无 MetaState / 日志库 / 时钟访问。
    //
    // - 返回冻结的 role/term/epoch 与成员配置事实，供调用方在同一快照上判定能否 append。
    // - 不做判断、不改字段、不取第二把锁：调用方不得假定本调用后集群状态未变。
    struct LineageAppendContext {
        RaftRole m_eRole = RaftRole::kFollower;
        bool m_bIsLeader = false;
        uint64_t m_u64Term = 0;         // 本机当前任期
        uint64_t m_u64LeaderEpoch = 0;  // 本机领导代际（非 Leader 时无意义，仅诊断）
        std::int64_t m_i64LeaderTermStartedMonotonicMs = 0;
        // 已提交成员配置整份快照（启动播种 / 配置提交 / 快照采纳）。
        //
        // - 同一把锁内一次取全：voters/learners 与 conf_index/committed_index 来自同一次
        //   采样，接入侧不得再单独调 committedConf() 拼装（那会与 term/epoch 跨采样）。
        // - m_bSeeded=false 表示本地还没有任何已提交配置视图，其余字段均为默认值；
        //   不能把"没有配置视图"误读成"conf_index=0 的已提交配置"。
        // - 已提交时恒有 m_u64CommittedIndex == m_u64ConfIndex。
        RaftConfState m_confCommitted;
        bool m_bHaveActiveConf = false;
        // 生效中但可能尚未提交的配置（只给 conf_index；不复制成员表）。
        uint64_t m_u64ActiveConfIndex = 0;
        // 在途配置条目索引（0 表示无）。
        uint64_t m_u64ConfPendingIndex = 0;
        // 快照安装是否在途（含"恢复已中断"状态）；在途时配置/任期取样不可作为 append 依据。
        bool m_bSnapshotInstallPending = false;
        uint64_t m_u64SnapshotInstallIndex = 0;
    };
    LineageAppendContext lineageAppendContext() const;
    /**
     * @brief 定向替换（retired → target）的调用侧守卫，随单次 proposeMembership 传入。
     *
     * 只表达"把已提交 learner 提升为 voter、并移除指定已提交投票者"这一种精确变更；
     * 不改变 proposeMembership 的其余准入与追加路径。
     */
    struct MembershipReplacementGuard {
        std::string m_strRetired;        // 本次要移除的已提交投票成员
        std::string m_strTarget;         // 本次要提升的已提交 learner
        uint64_t m_u64ExpectedConfIndex = 0;  // 调用方观察到的已提交配置索引
    };
    struct MembershipHandoffMeta {
        std::string m_strAdminOpId;
        std::string m_strPayloadDigest;
    };
    std::optional<uint64_t> proposeMembership(const std::vector<std::string> &vVoters,
                                              const std::vector<std::string> &vLearners,
                                              std::string &strError,
                                              const MembershipReplacementGuard *pReplacement = nullptr,
                                              const uint64_t *pExpectedConfIndex = nullptr,
                                              const MembershipHandoffMeta *pHandoff = nullptr);
    // 本节点是否仍是成员（投票或 learner）；非成员不竞选、不服务写。
    bool isMember() const;
    // 是否仍为投票成员：readiness 与写入口据此拒绝被移除节点。
    bool isVoter() const;

    // 按 node_id 判定成员身份（节点 RPC 的身份门）：判定必须早于任期处理。
    //
    // 被移除的节点只要送出一串自增 term 的 RequestVote 就能让现集群反复 becomeFollower
    // （disruptive server），把变更完成变成变更引发的故障转移。身份不成立时不得按更高
    // term 调用 becomeFollower，也不得重置选举定时器。
    bool isMember(const std::string &strNodeId) const;
    bool isVoter(const std::string &strNodeId) const;
    // 按值返回快照：setPeers 会整体替换成员表，返回内部引用会和替换并发冲突
    // （与本文件"访问器必须加锁、按值返回"的约定一致）。
    std::vector<std::string> peers() const;

    // Leader 提交一条命令：多数派持久化后返回其提交索引与结果（§2 写确认）。
    // 非 Leader 返回 nullopt（由上层重定向或拒绝）。
    //
    // pDisposition（可选）在返回前写出本次命令的本地追加分类，供调用方区分
    // “确定未进日志”与“可能/已经 durable”。任何进入 RaftLog::append 的调用都至少是
    // kMaybeAppended；只有 append 返回 true 才升级为 kAppended。调用方在后者不得重发。
    // bReconcileExactEntry（opt-in）仅在本地 durable 后身份变化导致等待失败时，按
    // 原 index/term/payload 在有限窗口内核对原条目并返回其原 apply 结果；默认关闭，
    // 不改变既有 propose 的返回语义与超时行为。
    /**
     * @brief 追加时身份（可选）：term、领导代际与已提交配置索引。
     *
     * 只由自动 Placement 的 CV44 状态转移使用。`propose` 在 `m_mtxRaft` 内、紧邻
     * durable append 的同一临界区核对；不匹配的条目被拒绝、不占索引、不派发，调用方
     * 得到 nullopt。其它命令传空指针，行为逐字节不变。
     */
    struct AppendIdentity {
        uint64_t m_u64Term = 0;
        uint64_t m_u64LeaderEpoch = 0;
        uint64_t m_u64ConfIndex = 0;
    };
    std::optional<std::pair<uint64_t, std::string>> propose(
        const std::string &strCommand,
        ProposeAppendDisposition *pDisposition = nullptr,
        bool bReconcileExactEntry = false,
        const AppendIdentity *pAppendIdentity = nullptr);
    /**
     * @brief **测试 only**：凭一次性凭证追加一条固定形状的测试命令（B2.4；无真实 cv13 入口）。
     *
     * - 命令字节**只**取自凭证；`upPermit` 为空即返回 `nullopt`。
     * - 凭证在入口即被消费（成功、失败、拒绝都算消耗），所有权移入排队项，调用方不再持有。
     * - 锁外：校验 owner 指针、令牌形状与命令字节边界（≤16 KiB、严格 JSON、恰为
     *   `cmd::kPutNode`、显式整数 `cv == 1`）；不合规直接失败，不排队。
     * - 锁内：在既有 `appendProposeBatch` 的同一临界区内、紧邻索引分配与持久追加处，用
     *   `lineageProbeTokenMatchesLockedForTest` 复核本地 Leader 状态与截止；不通过则与 P3
     *   的守卫一致地"被拒绝条目不占索引/不派发"。
     * - 其余全部复用既有排队、持久化、复制、提交与施加路径；不新增路由、版本或指标语义。
     * - 这是本地测试权限，**不**证明证书身份，也不是生产授权或准入结论。
     */
    std::optional<std::pair<uint64_t, std::string>> proposeWithLineageProbeForTest(
        std::unique_ptr<LineageProbeAppendPermitForTest> upPermit);
    size_t proposeWaitingForTest() const { return m_nProposeWaiting.load(); }

    // 线性一致读（§5）：Leader 在当前任期确认多数派后返回 true（ReadIndex）。
    bool readIndex(uint64_t *pu64ReadBoundary = nullptr);
    void setTestLastAppliedBeforePersist(std::function<void()> fnHook) {
        m_pRaftLog->setLastAppliedBeforePersistForTest(std::move(fnHook));
    }
    void setTestAppendBeforePersist(std::function<bool()> fnHook) {
        m_pRaftLog->setAppendBeforePersistForTest(std::move(fnHook));
    }
    // 快照安装是否处于"未完成"恢复状态：Raft 库已持久化安装记录与标记，
    // 但 MetaState 恢复尚未收尾。此期间节点不竞选、不服务读写、readiness 失败。
    bool snapshotInstallPending() const {
        std::lock_guard<std::mutex> lkGuard(m_mtxRaft);
        return m_bSnapshotInstallPending;
    }
    // ---- 引导命令队列 ----
    // 队列与本节点 Raft 库同库、独立键空间，不参与日志复制与快照导出/恢复。
    //
    // 引擎在"启动、可转发 Leader、无快照安装 pending"时按序提交，成功后 sync 删除队列项。
    // 本类透传 RaftLog 的键读写 API（RaftLog 只被 RaftNode 持有）。
    std::vector<std::pair<uint64_t, std::string>> listAdminQueueEntries(int nMaxCount) const {
        return m_pRaftLog->listAdminQueueEntries(nMaxCount);
    }
    bool putAdminQueueEntry(uint64_t u64Seq, const std::string &strPayload) {
        return m_pRaftLog->putAdminQueueEntry(u64Seq, strPayload);
    }
    uint64_t nextAdminQueueSeq() const { return m_pRaftLog->nextAdminQueueSeq(); }
    bool removeAdminQueueEntry(uint64_t u64Seq) { return m_pRaftLog->removeAdminQueueEntry(u64Seq); }
    // 队列诊断与失败归档族、原子清理的透传（§10.1）：诊断与队列一样只属于本节点，不进
    // MetaState、不复制、不随业务快照迁移。
    bool putAdminQueueStatus(uint64_t u64Seq, const std::string &strPayload) {
        return m_pRaftLog->putAdminQueueStatus(u64Seq, strPayload);
    }
    std::optional<std::string> getAdminQueueStatus(uint64_t u64Seq) const {
        return m_pRaftLog->getAdminQueueStatus(u64Seq);
    }
    std::vector<std::pair<uint64_t, std::string>> listAdminQueueStatuses(int nMaxCount) const {
        return m_pRaftLog->listAdminQueueStatuses(nMaxCount);
    }
    bool putAdminQueueArchive(uint64_t u64Seq, const std::string &strPayload) {
        return m_pRaftLog->putAdminQueueArchive(u64Seq, strPayload);
    }
    std::optional<std::string> getAdminQueueArchive(uint64_t u64Seq) const {
        return m_pRaftLog->getAdminQueueArchive(u64Seq);
    }
    std::vector<std::pair<uint64_t, std::string>> listAdminQueueArchives(int nMaxCount) const {
        return m_pRaftLog->listAdminQueueArchives(nMaxCount);
    }
    bool removeAdminQueueEntryAndStatus(uint64_t u64Seq) {
        return m_pRaftLog->removeAdminQueueEntryAndStatus(u64Seq);
    }
    std::optional<RaftLog::MembershipHandoffEntry> lookupMembershipHandoff(
        const std::string &strAdminOpId) const {
        return m_pRaftLog->lookupMembershipHandoff(strAdminOpId);
    }
    bool recordMembershipHandoff(const std::string &strAdminOpId,
                                 const std::string &strPayloadDigest,
                                 uint64_t u64AssignedConfIndex) {
        return m_pRaftLog->recordMembershipHandoff(strAdminOpId, strPayloadDigest,
                                                   u64AssignedConfIndex);
    }
    void failNextAdminQueueStatusPutForTest() {
        m_pRaftLog->failNextAdminQueueStatusPutForTest();
    }
    void failNextAdminQueueRemoveForTest() {
        m_pRaftLog->failNextAdminQueueRemoveForTest();
    }
    // 测试专用（§5.9.4）：强制置"快照安装 pending"，用于确定性验证队列消费在 pending
    // 安装期间暂停。生产不调用。
    void setSnapshotInstallPendingForTest(bool bPending) {
        std::lock_guard<std::mutex> lkGuard(m_mtxRaft);
        m_bSnapshotInstallPending = bPending;
    }
    // 命令版本与滚动升级：状态机 apply 命中未知命令或版本不匹配时由引擎回调置位。
    //
    // - 此后 applyCommitted 直接返回 false（与 snapshotInstallPending 同型短路），不再尝试
    //   推进 lastApplied。
    // - 无自动清除路径：重启后重放同一条会再次置位（确定性），只有升级到认识该命令的
    //   二进制才可能前进。
    // - 用无锁原子：本方法由 apply 回调调用；步骤 3 后 apply 已在 Raft 锁外执行，回调绝不应
    //   依赖 Raft 锁，否则会与 apply 的持锁边界成环。
    void markApplyHalted() { m_bApplyHalted.store(true); }
    bool applyHalted() const { return m_bApplyHalted.load(); }
    /**
     * @brief **测试 only**：在 Raft 互斥量内复核探测令牌与本地角色的自洽性（B2.3）。
     *
     * 只读、无网络/磁盘/回调/指标/等待/日志追加/提交/施加；释放锁即返回，因此**不是** CAS，
     * 也不证明中间没有 pending+rollback 的 ABA 或跨进程相等。
     *
     * 要求（同一把 `m_mtxRaft` 内的同一快照，任一不满足即 false）：
     * 1. 本节点是 Leader；Raft 日志对象存在；当前任期与领导代际均非 0。
     * 2. 已提交与生效配置均已播种；`committed.conf_index == active.conf_index`
     *    （index 0 的播种夹具允许）；已提交配置自带的提交口径自洽；无在途成员变更、
     *    无快照安装（含索引非 0 的模糊态）；apply 未 halt。
     * 3. 本节点在已提交 voters 内；令牌的角色集合与已提交配置**集合相等**（voters 与
     *    learners 分别相等，不因顺序不同而接受、也不因重复项而放宽）。
     * 4. 令牌的 term/epoch 与本地当前任期/领导代际相等；`conf_index` 相等。
     * 5. 截止在本函数**临近返回**处读取：已过期或剩余 > 5s 即拒绝。
     *
     * @note 令牌形状只作为复核输入；本函数不产生身份证据、不构成授权或准入结论。
     * @note 不调用 `lastIndex()`（取日志锁、首次可能全量迭代触及磁盘），因此本函数只读
     *       内存快照，不做任何 IO。
     */
    bool lineageProbeTokenMatchesForTest(
        const lineage_activation_probe::ProbeToken &token,
        std::chrono::steady_clock::time_point tpDeadline) const;
    // 只读确认（无副作用）：Leader 确认多数派仍认可本节点；Follower 在
    // 得知 Leader 后由调用方决定是否等待本地日志追上 Leader 的提交索引。
    bool confirmLeader() const;

    // §5.2：注入不可变快照文件的引用登记表。引擎在 MetaState 打开之后、start() 之前注入，
    // 使启动即登记当前描述符的根持有。未注入时退化为"不回收"：不替代正确性，只是稳态
    // 文件数不收敛。
    void setSnapshotFileRegistry(SnapshotFileRegistry *pRegistry);
    // 启动前注入：format:2 同样复用 MVCC 视图，在 Raft 锁外序列化。
    void setJsonSnapshotExporter(FinishJsonSnapshotFn fnFinish) {
        m_fnFinishJsonSnapshot = std::move(fnFinish);
    }
    // 测试只读：锁外回收队列长度（稳态收敛的观察点）。
    size_t snapshotFileReclaimQueueSizeForTest() const;

    // 上层定时驱动：tick 推进选举/心跳，处理收到的 RPC。
    void tick();
    // 维护：检查是否需要生成快照（已应用条数超过阈值且距上次足够久）。
    // 返回 true 表示已生成并持久化快照（调用方应据此压缩日志）。
    bool maybeSnapshot();
    std::optional<RequestVoteReply> handleRequestVote(const RequestVoteArgs &args);
    std::optional<AppendEntriesReply> handleAppendEntries(const AppendEntriesArgs &args);
    // P4 2B2b 测试栅栏（默认 null 不变）：inline 路径先在锁外做有界 classifyInboundInline，
    // 随后按 apply→Raft 锁序 try_lock apply（忙即失败关闭，不持 Raft 等 apply），只准入
    // legacy 入站 + 本地 absent/legacy 成对键、无 pending/标记；file/chunk 入口在变更/暂存前
    // 直接拒绝。apply 忙时该 fixture 路径显式不处理更高 term（其余可处理路径仍按原规则）。
    bool handleInstallSnapshot(uint64_t u64Term, const std::string &strLeaderId,
                               uint64_t u64SnapshotIndex, uint64_t u64SnapshotTerm,
                               const std::string &strSnapshot);
    // 接收分块快照的一块（独立 InstallSnapshotChunked 方法）。
    //
    // - 接收侧无开关兼容该请求形状：过期索引直接 ACK 且不覆盖本地状态。
    // - 身份不符或 offset 不连续的块被拒（返回 false，Leader 从 0 重发）。
    // - done 块校验通过后走不可变文件安装（installSnapshotFile）。
    // - 返回 true 表示本次已被接受（中间块）或安装完成（done 块）。
    bool handleInstallSnapshotChunked(const SnapshotChunkMessage &msg);
    // 接收端按描述符安装 format:3 快照。文件已由调用方 stage 到本地不可变文件（即
    // stageSnapshotFileBytes 的输出）；分块 RPC 传输走 handleInstallSnapshotChunked。
    //
    // 与 handleInstallSnapshot 同协议：拒绝过期快照、先收尾上次 pending、持久化描述符与
    // 安装标记（同一 sync 批次）、重入分批恢复。返回 true 表示安装完成（可 ACK）。
    bool installSnapshotFile(const SnapshotFileDescriptor &desc, uint64_t u64Term,
                             const std::string &strLeaderId, uint64_t u64SnapshotIndex,
                             uint64_t u64SnapshotTerm);
    // 便捷：把一段完整 v3 文件字节 stage 到 <root>/snapshots 后按描述符安装。供后续
    // 分块 RPC 组装完最后一块时调用，也供测试直接构造。
    bool stageAndInstallSnapshotFile(const std::string &strBody, uint64_t u64Term,
                                     const std::string &strLeaderId,
                                     uint64_t u64SnapshotIndex, uint64_t u64SnapshotTerm);

    // 测试专用（确定性回归）：注册一个在 readIndex"本任期提交检查通过"
    // 之后、最终 quorum 轮之前触发一次的回调，用于在该窗口内制造退位/重选。
    void setTestReadAfterCommitCheck(std::function<void()> fnHook) {
        std::lock_guard<std::mutex> lkGuard(m_mtxRaft);
        m_fnTestReadAfterCommitCheck = std::move(fnHook);
    }
    // 测试专用（确定性回归）：注册一个在 readIndex 捕获"本次读取的作业序号屏障"
    // 之后、投递 quorum 轮之前触发一次的回调，用于让测试在该窗口内释放一条读取开始前
    // 派发的迟到应答，验证它不能充当本次读取的多数派确认。
    void setTestReadAfterBarrier(std::function<void()> fnHook) {
        std::lock_guard<std::mutex> lkGuard(m_mtxRaft);
        m_fnTestReadAfterBarrier = std::move(fnHook);
    }
    // 测试专用：已完成施加与落盘、尚未发布边界的确定性窗口。
    void setTestApplyBeforePublish(std::function<void()> fnHook) {
        std::lock_guard<std::mutex> lkGuard(m_mtxRaft);
        m_fnTestApplyBeforePublish = std::move(fnHook);
    }
    // 测试专用：日志已落盘、尚未派发复制；回调不持 Raft 锁。
    void setTestProposeBeforeDispatch(std::function<void()> fnHook) {
        std::lock_guard<std::mutex> lkGuard(m_mtxRaft);
        m_fnTestProposeBeforeDispatch = std::move(fnHook);
    }
    // 测试专用：同步追加后、配置收尾前触发一次；回调持有 Raft 锁。
    void setTestFollowerAfterAppend(std::function<void()> fnHook) {
        std::lock_guard<std::mutex> lkGuard(m_mtxRaft);
        m_fnTestFollowerAfterAppend = std::move(fnHook);
    }
    // 测试专用：tick 已决定竞选、尚未再次取锁执行；回调不持 Raft 锁。
    void setTestBeforeElection(std::function<void()> fnHook) {
        std::lock_guard<std::mutex> lkGuard(m_mtxRaft);
        m_fnTestBeforeElection = std::move(fnHook);
    }
    // 测试专用：直接交错复制入队，验证锁外入队不允许旧序号覆盖新序号。
    uint64_t enqueueReplicationSeqForTest(const std::string &strPeer, uint64_t u64Seq) {
        enqueueReplicationJob(strPeer, 0, 0, {}, false, u64Seq);
        const auto spSender = replicationSenderFor(strPeer);
        std::lock_guard<std::mutex> lkSender(spSender->m_mtx);
        return spSender->m_u64LatestQueuedSeq;
    }
    // 测试专用：在当前任期直接当选 Leader（递增领导代际、追加本任期 no-op），
    // 用于在确定性用例里构造"读取窗口内重新当选"。
    void forceBecomeLeaderForTest() {
        std::lock_guard<std::mutex> lkGuard(m_mtxRaft);
        becomeLeader();
    }
    // 测试专用（§5.10.6）：注册"快照发送前后触发一次"的回调，用于让受控
    // 传输里某个 peer 的发送阻塞，验证一个慢 peer 不阻塞其它 peer 的心跳。
    void setTestSnapshotSendHookForTest(std::function<void()> fnHook) {
        // 发送按 peer 并行：钩子由发送线程消费，必须与入队、出队用同一把队列锁保护。
        std::lock_guard<std::mutex> lkGuard(m_mtxSnapshotQueue);
        m_fnTestSnapshotSendHook = std::move(fnHook);
    }
    // 测试专用（等待环回归）：在 format:3 导出 finish 返回之后、释放导出
    // 句柄/重新取得 Raft 锁之前触发一次，用于确定性地固定"导出已完成、安装线程已持
    // Raft 锁并等待导出门"这一交错。生产为空。
    void setTestAfterExportFinishHookForTest(std::function<void()> fnHook) {
        m_fnTestAfterExportFinish = std::move(fnHook);
    }
    // 测试专用：当前选举截止时刻（steady_clock 毫秒）。用于断言
    // "有效块续期、非法块不续期"，不依赖退位这一有副作用的可观测行为。
    int64_t electionDeadlineForTest() const {
        std::lock_guard<std::mutex> lkGuard(m_mtxRaft);
        return m_i64ElectionDeadlineMs;
    }
    // 测试专用：某 peer 的当前 matchIndex（只读；不存在返回 0）。用于断言"安装失败
    // 时 Leader 不把 matchIndex 推进到该边界"。
    uint64_t matchIndexForTest(const std::string &strPeer) const {
        std::lock_guard<std::mutex> lkGuard(m_mtxRaft);
        const auto iter = m_mapMatchIndex.find(strPeer);
        return iter == m_mapMatchIndex.end() ? 0 : iter->second;
    }
    // 测试专用：当前在途快照发送的 peer 数（只读），用于验证"同一 peer 不重复入队"。
    size_t snapshotInFlightCountForTest() const {
        std::lock_guard<std::mutex> lkGuard(m_mtxRaft);
        return m_setSnapshotInFlight.size();
    }
    // 指标采集用（只读）：在途快照发送的 peer 数与发送队列深度。与 *ForTest 同值，
    // 但这里是生产观测点：容量规划需要它，不能只存在于测试接口里。
    // 锁序：只取各自一把锁，不与其它锁嵌套（raft 与 queue 的固定方向不在此处引入环）。
    size_t snapshotInFlightCount() const {
        std::lock_guard<std::mutex> lkGuard(m_mtxRaft);
        return m_setSnapshotInFlight.size();
    }
    size_t snapshotQueueDepth() const {
        std::lock_guard<std::mutex> lkGuard(m_mtxSnapshotQueue);
        return m_dequeSnapshotJobs.size();
    }
    // 测试专用（§5.10.6）：把某个 peer 的 nextIndex 压到快照边界内，使下一轮复制判定
    // 它"需要快照"，从而走到快照发送路径（正常运行时由复制回退自然产生）。
    void forcePeerNextIndexForTest(const std::string &strPeer, uint64_t u64NextIndex) {
        std::lock_guard<std::mutex> lkGuard(m_mtxRaft);
        m_mapNextIndex[strPeer] = u64NextIndex;
    }
    // 测试专用（冲突快速回退）：读某 peer 的当前 nextIndex，用于断言
    // Leader 一轮跳过整个冲突任期（旧实现逐任期探测，需要多轮）。不存在返回 0。
    uint64_t nextIndexForTest(const std::string &strPeer) const {
        std::lock_guard<std::mutex> lkGuard(m_mtxRaft);
        const auto iter = m_mapNextIndex.find(strPeer);
        return iter == m_mapNextIndex.end() ? 0 : iter->second;
    }
    // 测试专用（check-quorum）：当前是否满足"窗口内多数派应答"。用于直接
    // 判定判定窗口与在途快照 peer 剔除逻辑，不依赖退位这一有副作用的外部可观测行为。
    bool hasRecentQuorumForTest() const {
        std::lock_guard<std::mutex> lkGuard(m_mtxRaft);
        return hasRecentQuorumLocked(nowMs());
    }
    // 测试专用（check-quorum）：某 peer 的最近应答时刻（从未应答返回 0）。
    // 用于断言 InstallSnapshot 应答确实刷新了时间戳（否则快照完成后该 peer 会被误判失联）。
    int64_t lastAckMsForTest(const std::string &strPeer) const {
        std::lock_guard<std::mutex> lkGuard(m_mtxRaft);
        const auto iter = m_mapLastAckMs.find(strPeer);
        return iter == m_mapLastAckMs.end() ? 0 : iter->second;
    }
    // 测试专用（ReadIndex 新鲜性）：某 peer 已合并的最新复制作业序号（从未应答返回 0）。
    uint64_t lastAckSeqForTest(const std::string &strPeer) const {
        std::lock_guard<std::mutex> lkGuard(m_mtxRaft);
        const auto iter = m_mapLastAckSeq.find(strPeer);
        return iter == m_mapLastAckSeq.end() ? 0 : iter->second;
    }
    // 测试专用：当前快照边界索引（只读）。
    uint64_t snapshotIndexForTest() const {
        std::lock_guard<std::mutex> lkGuard(m_mtxRaft);
        return m_pRaftLog->snapshotIndex();
    }
    // 测试专用：当前保留日志的末条索引/任期（只读，用于构造合法的 AppendEntries 前缀）。
    uint64_t lastLogIndexForTest() const {
        std::lock_guard<std::mutex> lkGuard(m_mtxRaft);
        return m_pRaftLog == nullptr ? 0 : m_pRaftLog->lastIndex();
    }
    uint64_t lastLogTermForTest() const {
        std::lock_guard<std::mutex> lkGuard(m_mtxRaft);
        return m_pRaftLog == nullptr ? 0 : m_pRaftLog->lastTerm();
    }
    // 测试专用：调 applyCommitted，断言 halt 后它短路返回 false。
    bool applyCommittedForTest() {
        // applyCommitted 的契约是不得持 m_mtxRaft（内部会取 m_mtxApply）。
        return applyCommitted();
    }
    // 测试专用：覆盖已持久化快照正文（保留标记与边界），用于构造"正文与标记 sha256
    // 不一致"的损坏现场。返回是否写入成功。
    bool corruptPersistedSnapshotForTest(const std::string &strNewBody) {
        std::lock_guard<std::mutex> lkGuard(m_mtxRaft);
        return m_pRaftLog->saveSnapshot(strNewBody, m_pRaftLog->snapshotIndex(),
                                        m_pRaftLog->snapshotTerm());
    }
    // 测试专用：是否存在未完成安装标记。
    bool hasPendingInstallMarkerForTest() {
        return m_pRaftLog->pendingSnapshotInstall().has_value();
    }
    // 测试专用：分块接收器句柄（仅用于注入接收窗口内的测试缝）。
    SnapshotChunkReceiver *chunkReceiverForTest() { return m_upChunkReceiver.get(); }

    // 测试专用（能力门控）：注入某 peer 上报的快照能力，模拟"该节点尚未
    // 升级"或"已确认支持 v3"。生产由 refreshPeerSnapshotCapabilities 经 Membership 刷新。
    void setPeerSnapshotCapabilitiesForTest(const std::string &strPeer,
                                            const SnapshotCapabilities &caps) {
        std::lock_guard<std::mutex> lkGuard(m_mtxRaft);
        m_mapPeerSnapshotCapabilities[strPeer] = caps;
    }
    // 测试专用：调整新快照生成格式，用于覆盖“生成门关闭但已有 v3 描述符仍可发送”的分支。
    void setSnapshotSendFormatForTest(uint32_t u32Format) {
        std::lock_guard<std::mutex> lkGuard(m_mtxRaft);
        m_config.m_u32SnapshotSendFormat = u32Format;
    }
    // 测试专用：当前是否满足"全体远端 peer 已确认支持 v3 分块快照且开关允许"。
    bool chunkedSnapshotSendEnabledForTest() const {
        std::lock_guard<std::mutex> lkGuard(m_mtxRaft);
        return chunkedSnapshotSendEnabledLocked();
    }
    // 测试专用：已有 v3 描述符是否可发给指定目标（只看该目标能力）。
    bool snapshotV3SendableForTest(const std::string &strPeer) const {
        std::lock_guard<std::mutex> lkGuard(m_mtxRaft);
        return snapshotV3SendableToPeerLocked(strPeer);
    }
    // 测试专用：分块传输被调用的块数（每次 installSnapshotChunked 记一次）。
    size_t snapshotChunkSendCountForTest() const {
        std::lock_guard<std::mutex> lkGuard(m_mtxRaft);
        return m_nSnapshotChunkSendCount;
    }
    // 测试专用（驱逐窗口）：窗口毫秒数（构造时由运行期配置决定，默认 30 s）与某个
    // peer 是否仍在待送达集合里。生产不调用。
    int64_t evictionWindowMsForTest() const {
        std::lock_guard<std::mutex> lkGuard(m_mtxRaft);
        return m_i64EvictionWindowMs;
    }
    bool evictionPendingForTest(const std::string &strPeer) const {
        std::lock_guard<std::mutex> lkGuard(m_mtxRaft);
        return m_mapEvictionPending.contains(strPeer);
    }
    // 周期性刷新 peer 快照能力（Membership 扩展字段）。发送格式为 3，或本地已有 format:3
    // 描述符时刷新；串行、有界（每个 peer 一次带截止的只读 RPC）。结果只在同一 Leader
    // 任期/代际内发布，身份变化则清空陈旧 cache。由上层 ticker 线程按间隔调用，不进入
    // 提交热路径。
    void refreshPeerSnapshotCapabilities();

private:
    // 快照发送任务（定义见文件后部）。前置声明供分块发送方法的签名引用。
    struct SnapshotJob;
    void becomeFollower(uint64_t u64Term);
    void becomeCandidate();
    void becomeLeader();
    void resetElectionTimer();
    // ---- 并行复制 ----
    // 每个 peer 一个常驻发送线程：发送线程在锁外发 RPC、在锁内逐条校验任期、领导代际与
    // 身份后合并（迟到的应答可能跨越退位或换任，不能只在批次头校验一次）。
    //
    // - 调用方不再等待"自己那一轮"的应答：propose 等提交边界
    //   （原子量 m_u64CommitIndexPublished）越过自己的索引；readIndex 只认"读取屏障之后
    //   派发"的作业的应答（按作业序号计数，见 readIndex 注释）。
    // - 慢 peer 或过载只影响吞吐，不会让并发调用方集体误判"未达多数派"。
    struct ReplicationJob {
        uint64_t m_u64Term = 0;         // 发送时的任期（合并前逐条复核）
        uint64_t m_u64LeaderEpoch = 0;  // 发送时的领导代际
        // 派发序号（持 m_mtxRaft 分配，单调递增）。ReadIndex 以"读取屏障之后派发"
        // 为新鲜性判据：应答合并时刻（nowMs）不能证明请求是在读取开始后发出的，
        // 响应产生后、发送线程合并前的本地调度延迟可以任意长。
        uint64_t m_u64Seq = 0;
        std::string m_strPeer;
        AppendEntriesArgs m_args;
        bool m_bEviction = false;       // 被移除成员的收尾复制：不进 quorum/check-quorum
    };
    struct ReplicationSender {
        std::thread m_thread;
        // 只保留最新一作业：覆盖式合并（同一 peer 的旧参数已被新参数取代）。
        // 调用方不依赖单轮应答，因此合并/覆盖不会让任何调用方超时。
        std::deque<ReplicationJob> m_dequeJobs;
        // 组装在 Raft 锁内、入队在锁外，线程调度可把它们倒序。即使最新作业
        // 已出队，也不能再接纳更旧参数；序号跨领导任期单调递增。
        uint64_t m_u64LatestQueuedSeq = 0;
        std::mutex m_mtx;
        std::condition_variable m_cv;
        bool m_bRunning = false;
    };
    void startReplicationWorkers();
    void stopReplicationWorkers();
    std::shared_ptr<ReplicationSender> replicationSenderFor(const std::string &strPeer);
    void replicationWorkerLoop(std::shared_ptr<ReplicationSender> spSender);
    // 组装并向每个 peer 的发送线程投递一轮复制（锁内取状态、锁外入队）。
    void dispatchReplication(bool bProgressed = false);
    // 合并单个 peer 的应答（锁内逐条校验任期/代际/身份），成功时推进提交边界。
    void mergeReplicationReply(const ReplicationJob &job,
                               const std::optional<AppendEntriesReply> &optReply);
    // 冲突回退的单调应用：见 .cpp 的说明（按方向单调，不按轮次过滤）。
    void applyConflictBackoffLocked(const std::string &strPeer, uint64_t u64PrevLogIndex,
                                    const AppendEntriesReply &reply);
    // 发布提交边界并唤醒复制进度等待者（须持 m_mtxRaft）。
    void publishReplicationProgressLocked();
    // 投递一个 peer 的最新作业（覆盖该 peer 尚未发送的旧作业）。
    void enqueueReplicationJob(const std::string &strPeer, uint64_t u64Term,
                               uint64_t u64LeaderEpoch, AppendEntriesArgs args,
                               bool bEviction, uint64_t u64Seq);
    // 推进 commitIndex（仅 Leader）：多数派匹配后才提交，且只提交当前任期的条目。
    void advanceCommitIndex();
    void appendProposeBatch();
    /**
     * @brief **测试 only / 私有友元**：P4 3A1 激活候选入队（唯一签发方的不透明凭证）。
     *
     * - 凭证在入口即被消费；mode/checked 回调/owner/≤16 KiB/可用令牌/cv13 严格规范候选与
     *   令牌的正 `conf_index` + 角色逐项相等全部在**排队之前**判完。
     * - 入队项标记为激活候选（P3 guarded=true），实际追加准入在 `appendProposeBatch` 的同一
     *   Raft 临界区内完成；失败不占索引、不派发，也不设置一次性闩锁。
     * - 仅测试接线；无生产 selector、启动/传输/版本/法定人数变化。
     */
    std::optional<std::pair<uint64_t, std::string>> proposeActivationWithLineageProbeForTest(
        std::unique_ptr<LineageProbeAppendPermitForTest> upPermit);
    /**
     * @brief 批次追加前的固定预检：该命令字节是否是受成员配置在途约束的 cv13。
     *
     * - 纯函数式的静态分类：严格 JSON 解析，只认顶层 `cv` 恰为**整数值 13**
     *   （字符串 `"13"`、浮点、负数、缺省都不算）；不读指标标签、不做子串匹配、
     *   不看调用方标记。
     * - 13 是 P3 的私有选择器，**不是**已登记/已广播的命令版本
     *   （`kCurrentCommandVersion` 与 `kLineageCommandVersion` 仍为 11，没有任何编码侧写出它）。
     * - 必须在 `m_mtxRaft` 之外完成：解析失败与异常只影响分类结果，不进入互斥区。
     * @return true 表示该条命令在存在未决成员配置时必须被拒绝。
     */
    static bool isPredecessorConfGuardedCommand(const std::string &strCommand);
    struct PendingPropose;
    /**
     * @brief **须持 `m_mtxRaft`**：P4 3A1 激活候选的追加前准入（密封预激活前缀）。
     *
     * 单条批次、未消耗的一次性闩锁、固定三 voter/无 learner 的已提交配置（conf_index>0 且
     * 严格早于本候选）、无 endpoints/快照阈值 0、精确尾部==durable commit==durable
     * lastApplied==内存 commit/applied==completed、无 in-flight/publish/apply-failure/raw
     * snapshot/pending 证据，且同一夹具 Meta 的原始 proof 缺失、水位缺失或严格 legacy ≤11。
     * 只读；不做 append/回调/网络，也不取 apply 锁。
     */
    bool activationProbeAdmissionLocked(const PendingPropose &proposal, bool bSingleEntry,
                                        uint64_t u64ProposedIndex) const;
    /**
     * @brief `propose` 与 `proposeWithLineageProbeForTest` 的共享实现（P4 B2.4）。
     *
     * @param spProposal 已构造好的待提交项（命令字节、P3 分类已就位；测试路径另带一次性凭证）。
     *                   所有权移交队列，本函数不再复制命令；P3 分类在调用方**锁外**完成。
     * @param tpProposeStart 计时起点：由入口在同一时刻采样（普通 `propose` 与原口径一致）。
     * @param strOpLabel 有界指标标签（op 名来自命令表），由入口在锁外算好。
     * @param pDisposition（可选）返回本地追加分类；入口先写 kKnownNotAppended，
     *                     排队完成后按 PendingPropose 上的真实分类覆盖。
     * @param bReconcileExactEntry（opt-in）身份变化失败后按原 index/term/payload 核账。
     * @return 与 `propose` 相同的 (index, result)；未持久化/未提交时为 `std::nullopt`。
     */
    std::optional<std::pair<uint64_t, std::string>> proposeImpl(
        std::shared_ptr<PendingPropose> spProposal,
        std::chrono::steady_clock::time_point tpProposeStart, const std::string &strOpLabel,
        ProposeAppendDisposition *pDisposition = nullptr, bool bReconcileExactEntry = false);
    /**
     * @brief **须持 `m_mtxRaft`**：B2.3 的同一套判据，供追加临界区内的测试凭证复核复用。
     *
     * 与公开的 `lineageProbeTokenMatchesForTest` 共用同一私有实现（该公开方法只做锁外形状
     * 预检后转调本函数）；不得在持锁路径中调用任何会再取锁的公开读取接口。
     */
    bool lineageProbeTokenMatchesLockedForTest(
        const lineage_activation_probe::ProbeToken &token,
        std::chrono::steady_clock::time_point tpDeadline) const;
    // 异步快照发送（§5.10）：复制循环只入队，由专用工作线程发送。
    //
    // - 不在复制循环里同步发送：持 m_mtxRaft 读出整份快照（可能数百 MiB）并按 peer 顺序
    //   串行发送（各 60 s 截止）会让心跳停滞，其它节点发起选举、Leader 被反复推翻。
    // - 每 peer 同时最多一个在途（去重，避免多轮重发整份快照）；心跳轮次跳过在途 peer。
    // - §5.10.2 把"异步任务"列为与 per-peer 线程并列的等价形态。
    void startSnapshotWorker();
    void stopSnapshotWorker();
    void snapshotWorkerLoop();
    // 单个 peer 的快照发送（在独立线程里执行；dispatcher 线程只负责出队与回收）。
    void snapshotSendJob(SnapshotJob job);
    // 入队一次快照发送（调用方须已持有 m_mtxRaft，并已把 peer 记入 m_setSnapshotInFlight）。
    void enqueueSnapshotSendLocked(const std::string &strPeer, uint64_t u64Term,
                                   uint64_t u64LeaderEpoch, uint64_t u64SnapshotIndex,
                                   uint64_t u64SnapshotTerm, bool bChunked,
                                   const SnapshotFileDescriptor &desc,
                                   const std::string &strSnapshot);
    // 快照生成门控（须持 m_mtxRaft）：仅当配置允许（SNAPSHOT_SEND_FORMAT=3）
    // 且全体远端 peer 已上报支持 format:3 分块快照时为真。否则继续旧格式与旧方法。
    // 注意：这只是**新快照生成**的全局门；已有 format:3 描述符的发送按目标节点单独判定，
    // 见 snapshotV3SendableToPeerLocked，避免无关离线成员阻断健康节点追赶。
    bool chunkedSnapshotSendEnabledLocked() const;
    // 已有 format:3 描述符能否发给该目标（须持 m_mtxRaft）：只看该目标显式上报的
    // 最大格式/分块 RPC/CF schema 能力。不读取当前生成门，也不要求其它成员可达。
    bool snapshotV3SendableToPeerLocked(const std::string &strPeer) const;
    // 分块发送一次快照（工作线程内、锁外调用）：逐块读取同一代不可变文件，每块独立 RPC；
    // 每块之间核对任期/领导代际，失配或任一块失败即中止（下一轮从 offset 0 重传）。
    // 仅最后一块（done）收到成功应答才算安装完成。返回 true 表示对端已安装。
    bool sendChunkedSnapshotJob(const SnapshotJob &job);
    // 从不可变快照文件按 offset 读取 [offset, offset+len) 字节；越界/IO 失败返回 false。
    bool readSnapshotChunkAt(const std::string &strPath, uint64_t u64Offset, uint64_t u64Len,
                             std::string *pstrOut) const;
    // 把已提交条目施加到状态机。
    //
    // - 调用方不得持 m_mtxRaft：本函数在不持全局锁的情况下执行 m_fnApply 与
    //   setLastApplied（每次 fsync 数十到数百毫秒），只在取条目与发布边界时短暂加锁。
    // - 同一时刻只允许一个 apply 批次（m_mtxApply 串行化，状态机确定性要求）。
    // - 返回 false 表示状态机落盘失败，本次推进停止（lastApplied 不前移，后续重放同一条），
    //   调用方不得据此认为已提交。
    bool applyCommitted();
    void startApplyWorker();
    void stopApplyWorker();
    void requestApply();
    // 快照导出/安装前的静止点：等待正在施加的那一条完成，并（bReplaceStateMachine 时）
    // 递增状态机代次，使该条跨代次时不发布 lastApplied/结果。
    // 调用方须持 m_mtxRaft；apply 方完成条目后不取锁先递减在飞计数，故不成环。
    void quiesceApplyLocked(bool bReplaceStateMachine);
    // 复制目标 = 投票集 ∪ learner 集（含自身，调用方跳过自身）。
    std::vector<std::string> replicationPeersLocked() const;
    // 配置条目：已追加即切换 active；提交后持久化 committed。
    bool isConfPayload(const std::string &strPayload, RaftConfState *pConf) const;
    bool adoptConfEntryLocked(uint64_t u64Index, const RaftConfState &conf);
    bool commitConfLocked();
    bool rollbackConfLocked(uint64_t u64FromIndex);
    // 启动期成员配置重建（须持 m_mtxRaft）：
    // - validatePersistedConfAgainstRetainedLogLocked：持久化 conf 声称的配置条目若仍被保留，
    //   必须能在实际日志后缀中读到且逐项一致；其 conf/committed 索引必须被 durable 提交
    //   （或快照边界）支撑；越界、缺失、不匹配一律失败关闭。
    // - replayRetainedConfEntriesLocked：以当前 authoritative base（快照携带配置或保留下来的
    //   更新已提交配置）为起点，重放实际保留的配置条目；只在 durable 提交边界内提交。
    // - adoptStartupSnapshotConfLocked：启动期采纳快照配置；inline 与 file 共享同一基线合并
    //   核心，仅“同索引 0 冲突时谁胜”不同，避免两套逻辑漂移。
    bool validatePersistedConfAgainstRetainedLogLocked(const RaftConfState &conf) const;
    bool replayRetainedConfEntriesLocked(uint64_t u64CommittedBoundary);
    bool adoptStartupSnapshotConfLocked(const std::string &strConfJson, bool bFileDescriptor);
    // 安装/恢复共用的快照配置基线合并（须持 m_mtxRaft；conf 已解析）。
    // - 快照配置更旧：保留持久化已提交配置；
    // - 同索引同内容：保留本地已提交口径；
    // - 同索引 0 异内容：bSnapshotWinsAtEqualSeed 时采纳快照本身的 cluster baseline；
    // - 同索引 >0 异内容：视为损坏，失败关闭。
    bool applySnapshotConfBaselineLocked(const RaftConfState &conf, bool bSnapshotWinsAtEqualSeed);
    // 安装前检查：即将落盘的快照配置若比持久化已提交配置旧，且安装会丢弃承载该配置条目的
    // 日志后缀，则必须在任何落盘前拒绝；不能仅按索引保留一个条目已消失的 conf。
    bool installSnapshotWouldDropPersistedConfLocked(uint64_t u64SnapshotIndex,
                                                     uint64_t u64SnapshotTerm,
                                                     const std::string &strConfJson) const;
    // 须持 m_mtxRaft：lineageAppendContext() 的主体（锁外副本语义，纯读）。
    void fillLineageAppendContextLocked(LineageAppendContext *pOut) const;
    size_t majority() const;

    // 须持 m_mtxRaft：成员表查询（持锁路径内不得再取 m_mtxRaft，非递归锁）。
    bool isVoterLocked(const std::string &strNodeId) const;
    // 须持 m_mtxRaft：本节点作为**本地资格（office fence）**是否可竞选/当选。
    //
    // - 同时要求"生效（active）投票集含自身"与"已提交（committed）投票集含自身"：只存在
    //   于未提交配置里的本地投票者（或仅 learner）不得自举当选，也不得给候选授票。
    // - 只约束本节点的竞选/当选/授票**发起侧**；对端 isVoter(id)、check-quorum、复制集合、
    //   提交规则与快照规则一概不改，法定多数门槛由专门的工作流另行落实。
    bool localEligibleForElectionLocked() const;
    // 仅在真正未播种时使用（调用方已确认 `!m_bSeeded`）：按 RAFT_SEED_MODE 给出本次启动
    // 要播种的 voters/learners。返回 false 表示拒绝启动，原因写入 strError（含可行动提示）。
    bool resolveSeedRoles(const RaftConfState &confState, std::vector<std::string> *pVoters,
                          std::vector<std::string> *pLearners, std::string &strError) const;
    // 须持 m_mtxRaft：非成员请求被拒的可观测痕迹：指标与脱敏日志（只记判定
    // 类别与来源 node_id，绝不记命令正文、凭据或载荷）。
    void noteNonMemberRejectedLocked(const char *szMethod, const std::string &strNodeId);
    int64_t nowMs() const;
    // check-quorum（须持 m_mtxRaft）：Leader 是否存在"窗口内应答过的多数派
    // 子集"。自身恒计且视为永久新鲜；多数派恒按当前投票配置计算，在途快照不是
    // 退出投票集，只能说明该 peer 此刻没有新鲜应答（长时间收不到任何确认就应退位）。
    // 窗口 = 2 × 本节点选举超时。
    bool hasRecentQuorumLocked(int64_t i64Now) const;
    // 冲突快速回退（须持 m_mtxRaft）：在 Leader 日志中查找指定任期的最后
    // 索引（任期沿日志单调不减，故可二分）。不存在返回 nullopt。用于把 nextIndex 一轮
    // 跳过整个冲突任期（Raft §5.3）。
    std::optional<uint64_t> lastIndexOfTermLocked(uint64_t u64Term) const;
    // 统一的可重入安装恢复：完成"读标记 → 读快照 → 校验 sha256 →
    // restore → failpoint → complete → 推进内存边界"。三处（start / handleInstallSnapshot
    // pending 分支 / tick 的本地重试）都调用它，避免各写一份而漂移（正是
    // handleInstallSnapshot 漏掉 sha256 校验的结果）。调用方须已持有 m_mtxRaft。
    // 返回 false 表示恢复失败（保持 pending）；无 pending 视为成功。
    // `bValidatedActivationFenceInstall` 只由**同一新** inline/file 栅栏安装调用在其门已通过、
    // 且刚写入自己的安装标记后传 true；其它调用默认 false，栅栏启用时对任何遗留 pending 失败关闭。
    bool resumePendingInstallLocked(bool bValidatedActivationFenceInstall = false);
    /**
     * @brief P4 2B2b/2B2c：激活栅栏放行判定（**须持 m_mtxRaft；inline/file 栅栏路径还须持 m_mtxApply**）。
     *
     * 要求夹具 MetaState 与 RaftLog 可用、入站分类为 legacy、无 in-memory/index pending、
     * 无 DURABLE 安装标记；本地原始成对读两键均“成功读取”（非 read-error/超限），且
     * `pair::classify` 为 absent 或 strict legacy 1..11。任何不满足都失败关闭。
     */
    bool activationInstallFenceAllowsLocked(bool bFenceInboundLegacy) const;
    /**
     * @brief 已持 `m_mtxRaft`（inline 栅栏路径同时已持 `m_mtxApply`）的安装主体。
     *
     * 默认路径与旧行为逐字节一致；`bActivationFenceInline=true` 时在 pending 恢复/过期 ACK/
     * 快照变更之前执行激活栅栏判定，并只允许同一新 inline 请求使用已验证恢复参数。
     */
    bool handleInstallSnapshotLocked(uint64_t u64Term, const std::string &strLeaderId,
                                     uint64_t u64SnapshotIndex, uint64_t u64SnapshotTerm,
                                     const std::string &strSnapshot,
                                     bool bActivationFenceInline, bool bFenceInboundLegacy);
    /**
     * @brief 已持 `m_mtxRaft`（file 栅栏路径同时已持 `m_mtxApply`）的文件安装主体。
     *
     * 默认路径完全保留既有文件安装语义；栅栏路径在 pending 恢复/过期 ACK/描述符与标记写入
     * 之前执行激活栅栏判定，并只允许同一新 file 请求使用已验证恢复参数。恢复本身仍按既有
     * 行为在 Raft 锁内执行；本函数不执行新的文件扫描。
     * @param pbCompletedSuccess [out] 仅当原实现到达“安装完成”终点（retain 成功且 reset 选举
     *        计时器，返回 true）时置 true；stale ACK/早退失败均保持 false，供 wrapper 保持
     *        原 reclaim cadence（只有完成成功才 drain）。
     */
    bool installSnapshotFileLocked(const SnapshotFileDescriptor &desc, uint64_t u64Term,
                                   const std::string &strLeaderId, uint64_t u64SnapshotIndex,
                                   uint64_t u64SnapshotTerm,
                                   bool bActivationFenceFile, bool bFenceInboundLegacy,
                                   bool *pbCompletedSuccess);
    // 采纳快照携带的已提交成员配置。
    //
    // - 空 conf 且本地尚未发生过成员变更（conf_index=0）：按旧快照接受。
    // - 已变更节点拒绝缺少 conf 的旧快照。
    bool adoptSnapshotConfLocked(const std::string &strConfJson);
    // 本地重试恢复：pending 期间由 tick 调用，从 Raft 库读取已持久化快照
    // 重入恢复，不依赖 Leader 重发。按 m_i64NextInstallRetryMs 限速（有上限的重试间隔）。
    // 成功返回 true 并清除 pending；失败返回 false（保持 pending，继续限速重试）。
    bool retryPendingSnapshotInstall();
    /**
     * @brief P4 2C1/2C2b 私有测试路径：两阶段快照 + 自动激活见证发布。
     *
     * 两个测试选择器互斥，置位任一即由 `maybeSnapshot` 分派（同时置位则两者都拒绝）：
     * - `m_bActivationInlineSnapshotWitnessForTest`：固定 format 2，只用既有
     *   `m_fnBeginFileSnapshot`/`m_fnFinishJsonSnapshot` 与
     *   `RaftLog::saveSnapshotWithActivationWitness`。
     * - `m_fnFinishActivationFileSnapshotForTest`：固定 format 3，必须配合同一夹具 Meta 的
     *   registry/begin，导出独立 `activation-export-*.sp3` 后经 RaftLog prepare/publish
     *   两阶段发布；不回落 ordinary file/JSON export。
     *
     * 任何不支持/pending/不可读/halted/非单例或待配置/有后缀/检查点不一致/锁忙/状态被取代
     * 都失败关闭，且不回退到 legacy/ordinary save。默认 false + 空调不回进入本函数。
     */
    bool maybeSnapshotWithActivationWitness();

    // ---- 驱逐窗口 ----
    // 成员变更的选主与提交边界见 docs/store-design.md §5。
    //
    // - 被移除的投票成员已不在复制目标里（"幽灵成员"的来源）：它不知道配置已变更，仍会
    //   竞选、计票。
    // - 配置提交后由 Leader 对它做有界的最佳努力收尾复制，直到配置条目送达（ACK 且
    //   matchIndex 覆盖 conf_index）或窗口到期。
    // - 窗口只服务于"被移除者自知"（可诊断、可停机），不承担正确性：它无论是否知情都不
    //   是投票成员，也无法形成多数派。
    struct EvictionTarget {
        uint64_t m_u64ConfIndex = 0;  // 必须送达的配置条目索引
        int64_t m_i64StartedMs = 0;   // 登记时刻（仅日志）
        int64_t m_i64DeadlineMs = 0;  // 放弃时刻
    };
    // 须持 m_mtxRaft：登记本次提交移除的投票成员（仅 Leader；空操作即"行为不变"）。
    void recordEvictionTargetsLocked(const RaftConfState &confOld,
                                     const RaftConfState &confNew);
    // 须持 m_mtxRaft：到期未送达 → 移出集合并计入 expired（放弃）。
    void expireEvictionTargetsLocked(int64_t i64Now);
    // 须持 m_mtxRaft：送达判定（成功应答且 matchIndex 覆盖 conf_index）→ 移出并计入
    // delivered。未覆盖时保留，下一轮继续补发。
    void noteEvictionDeliveredLocked(const std::string &strPeer, uint64_t u64MatchIndex);

    // ---- §5.2 不可变快照文件的引用持有与在线回收 ----
    // 以下三个函数按"是否持 m_mtxRaft"分组：登记表锁是叶子锁，方向固定为
    // raft→registry（登记/释放），绝不在持登记表锁时取 Raft 锁或 MetaState 锁。
    //
    // 须持 m_mtxRaft：把 desc 的路径升为唯一根持有，旧根持有转为待删除并进入锁外回收
    // 队列。
    //
    // - 调用点必须已成功持久化新描述符（保存失败时继续保留旧快照）。
    // - 返回 false 时调用方必须把本次操作作为失败处理，不能只记录日志继续发布一个没有
    //   可回收保护的路径。
    bool retainSnapshotFileLocked(const SnapshotFileDescriptor &desc);
    // 根保护失败后重新保留安装标记，保证 staging/安装调用方释放临时引用时不会把
    // 描述符文件当作孤儿回收；后续 tick 或 Leader 重试可再次恢复。
    bool preserveSnapshotInstallPendingLocked(const SnapshotFileDescriptor &desc);
    // 须持 m_mtxRaft：pending 安装刚收尾时，把标记里的描述符（如果本次是文件安装）
    // 登记为根持有。v2 正文安装没有文件，视为无事可做。
    bool retainPendingInstallFileLocked();
    // 锁外驱动回收队列（按退避到期执行 unlink）。不得持 m_mtxRaft 或 MetaState 锁调用：
    // unlink 可能阻塞。
    void drainSnapshotFileReclaimQueue();
    // 接收 staging 窗口（done 落盘到交给安装之间）的保留引用：期间文件也必须被引用
    // 保护，否则一次锁外回收就会删掉即将安装的文件。安装成功后由
    // retainSnapshotFileLocked 接管。
    SnapshotFileLease guardStagedSnapshotFile(const SnapshotFileDescriptor &desc);
    // 结束 staging 窗口引用：没有描述符会接管（安装失败且没有 pending 标记）时转为
    // 待删除，否则只归还引用。不得持 m_mtxRaft 调用。
    void releaseStagedSnapshotFile(SnapshotFileLease lease, bool bInstallOk);

    // P4 B3.6：测试专用观测器友元（仅声明；定义在测试 TU）。授予对以下私有的只读/非阻塞试探
    // 访问：m_mtxApply、m_mtxRaft、m_pRaftLog、m_bApplyHalted、m_u64ApplyFailedIndex、
    // m_bApplyPublishPending、m_bSnapshotInstallPending、m_u64LastApplied。无生产公开访问器。
    friend class lineage_evidence_fixture::RunningEvidenceHarness;
    // P4 完成阶段 1a：**仅**授予测试夹具在 start() 之前装配提交后激活回调的权限。
    // 无公开 setter/构造参数/RPC 接线；运行期不允许再改（由夹具自行约束）。
    friend class lineage_evidence_fixture::CommittedActivationApplyHarness;
    // P4 2B2b：**仅**授予测试夹具在 start() 之前设置入站激活栅栏 MetaState 指针的权限。
    // 该指针必须与 restore 回调使用同一 MetaState 并覆盖其生命周期；无生产接线/公开开关。
    friend class lineage_evidence_fixture::InboundActivationFenceHarness;
    // P4 2C1：**仅**授予测试夹具在 start() 之前置位自动 inline 见证发布开关的权限。
    // 无生产 setter/构造参数/RPC 接线；运行期不允许再改（由夹具自行约束）。
    friend class lineage_evidence_fixture::AutomaticActivationSnapshotHarness;
    /**
     * @brief 测试专用自动 format2 本地快照见证发布开关（默认 false = 所有既有分支不变）。
     *
     * 由夹具在 `start()` 之前置位；无生产 setter、配置项或运行期开关，也不参与快照格式/
     * 版本登记。置位后仅扩展 maybeSnapshot 的两阶段 JSON 路径，不改变 format3/legacy 分支。
     * 夹具必须独占持有与导出/接口匹配的 MetaState；本开关不引入外部写者或 RPC 暴露。
     */
    bool m_bActivationInlineSnapshotWitnessForTest = false;
    /**
     * @brief 测试专用固定 format3 自动激活快照 finish 回调（默认空 = 不启用 file 模式）。
     *
     * 由夹具在 `start()` 之前安装一次；它是 file 模式的**唯一选择器**，非空时走独立
     * `activation-export-*.sp3` 导出/lease 路径，不回落 JSON/legacy/ordinary export。
     * 夹具接线前提：与 `m_fnBeginFileSnapshot` 使用同一 MetaState，并通过
     * `setSnapshotFileRegistry` 注入该 MetaState 的 registry（本类只做非空/引用一致性
     * 复核，不证明 registry 身份）。
     * 无生产 setter、配置项或 RPC 接线；与 2C1 inline bool 同时置位时两者都拒绝。
     */
    FinishFileSnapshotFn m_fnFinishActivationFileSnapshotForTest;
    /**
     * @brief 测试专用入站激活栅栏（默认 null = 所有既有分支不变）。
     *
     * 由测试夹具在 `start()` 之前设置，指向与 restore 回调同一个、夹具独占持有的 MetaState；
     * 无生产 setter、配置项或运行期开关，也不参与快照格式/版本登记。
     */
    MetaState *m_pActivationInstallFenceMetaForTest = nullptr;
    /**
     * @brief P4 3A1 测试 only：与 checked-apply 同一 MetaState 的激活成对键只读缝。
     *
     * 由 `lineage_evidence_fixture::CommittedActivationApplyHarness` 在 `start()` 之前设置，
     * 指向该夹具独占、无其他写者的同一个 MetaState；生命周期覆盖节点。默认 null 完全保持
     * 既有分支；无生产 setter、配置项或 RPC 接线。夹具生命周期排除外部写者、模式切换、
     * 任意直接入站 Raft 与本机/重启期配置切换。
     */
    MetaState *m_pActivationProbeMetaForTest = nullptr;
    /**
     * @brief P4 3A1 测试 only：一次性 durable append 闩锁（`m_mtxRaft` 保护）。
     *
     * 仅在**已通过全部准入**且紧邻唯一一次 durable append 之前置位（含写入失败）；准入失败
     * 不置位。按存活对象计一次，无重试/重置/重用语义；无生产接线。
     */
    bool m_bActivationProbeAppendLatched = false;
    // P4 完成阶段 2A：**仅**授予引擎在 start() 之前装配上面已有的测试回调，并在 start()
    // 之后按既有 m_mtxApply→m_mtxRaft 顺序复核同一内部 RaftLog。无公开访问器，也不改变
    // 运行期语义。
    friend class DistributedEngine;
    /**
     * @brief 提交后激活施加回调：`(index, payload, evidenceOrNull)`，返回既有 result JSON 形状。
     *
     * 仅供测试装配；默认空 = 完全走既有 `m_fnApply` 路径。选择只按"载荷是否可能承载
     * cv13 激活op"的成本提示，绝不被当作授权或版本推断。
     */
    using CommittedActivationApplyFn =
        std::function<std::string(uint64_t, const std::string &,
                                  const RaftLog::HistoricalApplyEvidence *)>;
    CommittedActivationApplyFn m_fnCommittedActivationApply;

    Config m_config;
    std::string m_strNodeId;
    RaftTransport *m_pTransport = nullptr;
    ApplyFn m_fnApply;
    ApplyFnWithTerm m_fnApplyWithTerm;
    void setApplyWithTerm(ApplyFnWithTerm fn) { m_fnApplyWithTerm = std::move(fn); }
    SnapshotFn m_fnSnapshot;
    RestoreFn m_fnRestore;
    BeginFileSnapshotFn m_fnBeginFileSnapshot;
    FinishJsonSnapshotFn m_fnFinishJsonSnapshot;
    FinishFileSnapshotFn m_fnFinishFileSnapshot;
    RestoreFileFn m_fnRestoreFileSnapshot;
    CleanupSnapshotFn m_fnCleanupSnapshots;

    std::unique_ptr<RaftLog> m_pRaftLog;
    RaftRole m_eRole = RaftRole::kFollower;
    std::string m_strLeaderId;
    std::string m_strVotedFor;
    std::vector<std::string> m_vPeers;   // 含自身（当前生效的投票集）
    // 当前生效、已提交的成员配置与唯一在途配置变更。
    std::vector<std::string> m_vLearners;
    RaftConfState m_confActive;
    RaftConfState m_confCommitted;
    uint64_t m_u64ConfPendingIndex = 0;
    RaftConfState m_confPrevious;
    std::map<std::string, uint64_t> m_mapNextIndex;
    std::map<std::string, uint64_t> m_mapMatchIndex;
    // 活跃投票副本的施加反馈只约束入口容量，不改变复制确认/提交条件。
    // 追赶中的新副本、旧版本及停止推进的副本不持有入口容量。
    static constexpr uint64_t kPeerApplyAdmissionWindow = 16;
    static constexpr int64_t kPeerApplyProgressTimeoutMs = 500;
    struct PeerApplyProgress {
        uint64_t m_u64Applied = 0;
        int64_t m_i64ProgressMs = 0;
        bool m_bActive = false;
    };
    std::map<std::string, PeerApplyProgress> m_mapPeerApplyProgress;
    // 领导代际：每次 becomeLeader 递增。异步复制的过期结果据此丢弃，
    // 避免旧轮次的应答在新任期/新领导下改写 nextIndex/matchIndex。
    uint64_t m_u64LeaderEpoch = 0;
    int64_t m_i64LeaderTermStartedMonotonicMs = 0;
    uint64_t m_u64CommitIndex = 0;
    uint64_t m_u64LastApplied = 0;
    // 最近一次未成功施加的索引（m_mtxRaft 保护）；等待者不得把落盘失败吞成重试成功。
    uint64_t m_u64ApplyFailedIndex = 0;
    // 快照进度：上次快照覆盖到的已应用索引与时间，避免每轮维护重复快照。
    uint64_t m_u64SnapshotApplied = 0;
    int64_t m_i64LastSnapshotMs = 0;
    int64_t m_i64ElectionDeadlineMs = 0;
    int m_nElectionTimeoutMs = 0;
    int64_t m_i64LastHeartbeatMs = 0;
    // check-quorum：peer → 最近一次有效应答的 steady_clock 毫秒时刻。
    // "有效应答"沿用 m_setAcknowledged 口径（同任期、本轮收到应答，无论 success）。
    // 仅内存、不入持久化（活性机制非安全机制）：becomeLeader 时每 peer 记满额初始
    // 窗口，重启/换任重新累计。多数派恒按完整投票集计算：在途快照 peer 没有新鲜应答
    // 时按未确认计入，其应答（含 InstallSnapshot 成功）由 snapshotWorkerLoop 合并处刷新。
    std::map<std::string, int64_t> m_mapLastAckMs;
    // ReadIndex 新鲜性：peer → 最近合并的复制作业派发序号（只增不减）。
    // 与 m_mapLastAckMs 分开：check-quorum 需要墙钟窗口（任意近期应答），ReadIndex
    // 需要"请求确实在读取开始之后派发"的充分条件，二者不能互相替代（调度延迟会让
    // 合并时刻晚于读取起点，但作业派发序号仍早于屏障）。
    std::map<std::string, uint64_t> m_mapLastAckSeq;
    // 复制作业派发序号计数器（持 m_mtxRaft 分配；becomeLeader 不清零，跨任期单调）。
    uint64_t m_u64ReplicationSeq = 0;
    std::map<uint64_t, std::string> m_mapResults;  // 提交索引 -> 结果
    // 驱逐窗口（§4.8/Q6）：被移除投票成员 → 必须送达的配置条目与截止时刻。仅 Leader
    // 登记、仅内存（收尾复制是尽力而为，不承担正确性，也不跨重启/换任恢复）；空集合时
    // 复制路径与未实现该机制时逐字节一致。窗口毫秒数由构造时的运行期配置决定。
    std::map<std::string, EvictionTarget> m_mapEvictionPending;
    int64_t m_i64EvictionWindowMs = 30000;
    // 快照安装未完成：Raft 库已持久化安装记录与标记，但 MetaState
    // 恢复尚未收尾。此期间暂停读取与 apply，直到安装完成（或启动路径重入恢复）。
    // 不持久化：重启后由 RaftLog 的安装标记重建该状态。
    bool m_bSnapshotInstallPending = false;
    // 命令版本与滚动升级（§5.8.3）：apply 已因未知命令/版本不匹配 fail-stop。
    // 与 m_bSnapshotInstallPending 相同语义的短路点，但由引擎 apply 回调置位（见
    // markApplyHalted）。不持久化：重启后从 lastApplied 重放同一条会再次置位。
    std::atomic<bool> m_bApplyHalted{false};
    uint64_t m_u64SnapshotInstallIndex = 0;
    // pending 期间本地恢复的限速：下一次允许重试恢复的时刻（ms）。
    // 避免每个 tick 都做一次全量恢复；恢复成功后此值不再使用。
    int64_t m_i64NextInstallRetryMs = 0;
    // 测试缝（确定性回归）：在 readIndex 通过"本任期提交检查"之后、
    // 发起最终 quorum 轮之前调用一次。生产运行时为空；仅由测试 setter 设定，用于在
    // 该窗口内制造退位/重选，验证读取必须失败。设此缝是为了让本不可控的并发窗口
    // 可确定复现，不改变正常路径。
    std::function<void()> m_fnTestReadAfterCommitCheck;
    // 测试缝（确定性回归）：在 readIndex 捕获"作业序号屏障"之后、投递 quorum 轮
    // 之前调用一次。生产为空；用于让测试在确定性窗口内释放一条读取开始前派发的
    // 迟到应答，验证它不能确认本次读取。
    std::function<void()> m_fnTestReadAfterBarrier;
    std::function<void()> m_fnTestApplyBeforePublish;
    std::function<void()> m_fnTestProposeBeforeDispatch;
    std::function<void()> m_fnTestFollowerAfterAppend;
    std::function<void()> m_fnTestBeforeElection;

    // ---- 异步快照发送（§5.10） ----
    struct SnapshotJob {        std::string m_strPeer;
        uint64_t m_u64Term = 0;          // 发起时的任期
        uint64_t m_u64LeaderEpoch = 0;   // 发起时的领导代际
        uint64_t m_u64SnapshotIndex = 0;
        uint64_t m_u64SnapshotTerm = 0;
        // 旧路径（v2）：整份正文快照，入队时持有、锁外发送。
        std::string m_strSnapshot;
        // 分块路径（format:3）：队列只携带文件句柄与描述符（不持正文）；
        // 工作线程按偏移逐块读取同一代不可变文件。bChunked=false 时走旧正文。
        bool m_bChunked = false;
        SnapshotFileDescriptor m_desc;
        // 这一代文件的保留引用（§5.2）：慢 Follower 的在途期间该文件绝不能被在线回收
        // 删掉；任务结束（job 析构，此时不持 Raft 锁）即归还，最后一个持有者释放时
        // 才进入锁外回收队列。
        SnapshotFileLease m_lease;
    };
    // 在途快照的 peer（已入队未完成）：心跳轮次跳过它们，且同一 peer 不重复入队。
    // 仅由 m_mtxRaft 保护。
    std::set<std::string> m_setSnapshotInFlight;
    // 待发送队列与其专用工作线程。队列由 m_mtxSnapshotQueue 单独保护。锁序固定为
    // raft→queue（入队）与 queue→raft（发送完成后合并结果），不发生环。
    std::deque<SnapshotJob> m_dequeSnapshotJobs;
    // ---- 并行复制 ----
    // 每 peer 一个发送者：慢 peer 只阻塞自己的线程，不占满公共工作线程让快 peer 的应答
    // 停滞。
    //
    // 共享线程池在"一个 peer 慢 200 ms、多个写并发"时会让快 peer 的作业排队，多数派凑不
    // 齐（实测暴露的饥饿形态）。
    std::mutex m_mtxReplicationSenders;
    std::map<std::string, std::shared_ptr<ReplicationSender>> m_mapReplicationSenders;
    std::atomic<bool> m_bReplicationWorkersRunning{false};
    // 复制进度（等待者读原子量/短临界区）：提交边界由任何一轮的成功合并发布；
    // m_i64LastQuorumAckMs 记录"多数派最近一次有效应答"的时刻，供 check-quorum 展示。
    std::mutex m_mtxReplicationProgress;
    std::condition_variable m_cvReplicationProgress;
    std::atomic<uint64_t> m_u64CommitIndexPublished{0};
    // ---- apply 移出全局锁 ----
    // 串行化 apply 批次（状态机确定性要求同一时刻只有一条命令在施加）。在不持 m_mtxRaft
    // 时获取；持有期间只短暂取 m_mtxRaft 取条目与发布边界。
    //
    // 锁序：m_mtxApply → m_mtxRaft，绝不反向。任何持 m_mtxRaft 的路径都不得等 m_mtxApply
    // （快照与安装改用下面的原子计数做静止点）。
    std::mutex m_mtxApply;
    // 正在施加的条目数（0/1）。快照导出/安装恢复前持 m_mtxRaft 等待它归零：
    // 恢复会整体替换状态机，绝不能与一条正在施加的命令并发。
    std::atomic<int> m_nApplyInFlight{0};
    // 状态机替换代次：安装/恢复开始时自增。apply 条目跨代次时不发布边界（该条的
    // 施加减会被恢复整体覆盖，由安装后的重放重建）。
    std::atomic<uint64_t> m_u64ApplyGeneration{0};
    // 已落盘完成、但可能尚未发布到 m_u64LastApplied 的最大索引。apply 在锁外
    // 完成 setLastApplied 后先原子发布它、再释放在飞计数；快照导出的边界必须取
    // max(m_u64LastApplied, 本值)，否则"已施加未发布"的那条会进入快照内容却不在
    // 记录的边界里，恢复时被重复施加。
    std::atomic<uint64_t> m_u64ApplyCompletedIndex{0};
    // lastApplied 前进通知（配 m_mtxRaft 使用；丢失通知只会多等一个短超时）。
    std::condition_variable m_cvApplied;
    // 派发节流（由 m_mtxRaft 保护）：等待提交的 propose 每 20ms 调用一次
    // dispatchReplication，但日志没有新条目时重复组装 AppendEntries（每个 peer 最多
    // 64 条/1MiB）纯属浪费。节流条件 = "已派发过同一个 lastIndex 且距上次派发不足
    // 20ms"；心跳（100ms 一轮）与新增条目始终能通过。
    int64_t m_i64LastDispatchMs = 0;
    uint64_t m_u64LastDispatchedLastIndex = UINT64_MAX;
    // ---- 异步快照发送（§5.10）----
    // dispatcher（m_threadSnapshotWorker）只从队列取任务并回收已完成的发送线程；每个 peer
    // 一个发送线程：多个 learner 同时追赶时并行推进，慢 learner 不拖住其它 learner（单线程
    // 串行时用时约为 N×T）。
    //
    // 同一 peer 的并发由 m_setSnapshotInFlight 去重（入队前检查），因此发送线程数有界
    // （<= 投票成员数 + 驱逐目标数）。
    struct SnapshotSendTask {
        std::thread m_thread;
        std::atomic<bool> m_bDone{false};
    };
    mutable std::mutex m_mtxSnapshotQueue;
    std::condition_variable m_cvSnapshotQueue;
    std::thread m_threadSnapshotWorker;
    std::atomic<bool> m_bSnapshotWorkerRunning{false};
    // 在途发送线程表：由 m_mtxSnapshotQueue 保护；dispatcher 出队时 join 已完成的，
    // 停止时统一 join（join 不持锁，避免与发送线程的回锁合并互等）。
    std::vector<std::shared_ptr<SnapshotSendTask>> m_vSnapshotSenderTasks;
    // 测试缝：工作线程发送快照前后调用，用于在受控传输里让某个 peer 的发送阻塞，
    // 验证"一个慢 peer 不阻塞其它 peer 的心跳"（§5.10.6）。生产为空。
    std::function<void()> m_fnTestSnapshotSendHook;
    // 测试缝（§5.1）：format:3 导出 finish 返回后、释放导出门与重取 Raft 锁之前调用
    // 一次。生产为空。
    std::function<void()> m_fnTestAfterExportFinish;

    // ---- §5.2 不可变快照文件的生命周期（在线回收） ----
    // 引用登记表由引擎注入；为空时只做导出/安装，不做在线回收。
    SnapshotFileRegistry *m_pRegistry = nullptr;
    // 当前持久化描述符（current）的根持有：描述符引用的文件绝不能被回收。仅在持
    // m_mtxRaft 时改写（登记表锁为叶子锁，释放也只减计数，不删文件）。
    SnapshotFileLease m_leaseSnapshotFile;

    // ---- 分块快照能力协商 ----
    // peer → 其上报的快照能力（Membership 扩展字段）。缺失的 peer 按旧能力处理
    //（fail-closed），因此在发送侧门控中只要有一个远端 peer 缺失/不达标就走旧方法。
    // 仅当 SNAPSHOT_SEND_FORMAT=3 时由 refreshSnapshotCapabilities 刷新；由 m_mtxRaft 保护。
    std::map<std::string, SnapshotCapabilities> m_mapPeerSnapshotCapabilities;
    // 接收端分块会话（§5.6.2）：无开关兼容两种请求形状，故恒存在。
    std::unique_ptr<SnapshotChunkReceiver> m_upChunkReceiver;
    // 测试只读：分块传输累计发送块数（每次 installSnapshotChunked 记一次）。
    size_t m_nSnapshotChunkSendCount = 0;

    // Raft 状态被两类线程共享：定时器线程（tick/选举/心跳）与请求线程（propose/
    // readIndex/RPC）。所有状态变更都在此互斥量保护下进行，否则 Role、term 与日志索引会
    // 出现数据竞争与丢失更新。
    //
    // maybeSnapshot 在持本锁时导出状态机：快照覆盖的索引与内容因此落在同一一致性边界。
    // 非成员请求被拒的累计计数（本节点）。指标 sp_raft_non_member_rpc_rejected_total
    // 是进程级的，这里额外保留节点级读数，供多节点同进程的单测断言拒绝次数。
    std::atomic<uint64_t> m_u64NonMemberRejected{0};
    mutable std::mutex m_mtxRaft;
    // 追加本来就由 Raft 锁串行；先在独立入口排队，避免大量 fsync 写者
    // 连续抢占 Raft 锁、饿死 apply 发布和心跳。串行范围包含锁外复制派发，
    // 保证本条派发后才允许下一次追加；不等待网络。不得持 Raft 锁再取本锁。
    std::mutex m_mtxProposeAppend;
    struct PendingPropose {
        std::string m_strCommand;
        // P3：入队前按命令字节判定的"受未决成员配置约束"标记（通常为 false）。
        bool m_bGuarded = false;
        // 自动 Placement：可选追加身份；在 m_mtxRaft 内紧邻 append 与真实 term/epoch/
        // committed conf 核对，不匹配则不占索引、不派发。
        bool m_bHasAppendIdentity = false;
        uint64_t m_u64ExpectedTerm = 0;
        uint64_t m_u64ExpectedLeaderEpoch = 0;
        uint64_t m_u64ExpectedConfIndex = 0;
        // P4 B2.4（测试 only）：一次性追加凭证；为空表示普通提交。
        // 逐条接受/拒绝结果**不**存在这里：批次内只有一份本地掩码。
        std::unique_ptr<LineageProbeAppendPermitForTest> m_upProbePermit;
        // P4 3A1（测试 only）：严格 cv13 激活候选；与 B2.4 的固定 cv1 形状凭证区分。
        bool m_bActivationProbe = false;
        uint64_t m_u64Index = 0;
        uint64_t m_u64Term = 0;
        uint64_t m_u64Epoch = 0;
        // append 时捕获的状态机替换代次：用于拒绝快照恢复后的陈旧 m_mapResults。
        uint64_t m_u64ApplyGeneration = 0;
        ProposeAppendDisposition m_eDisposition = ProposeAppendDisposition::kKnownNotAppended;
        std::chrono::steady_clock::time_point m_tpApplyDeadline;
        bool m_bCompleted = false;
        bool m_bPersisted = false;
    };
    std::mutex m_mtxProposeQueue;
    std::condition_variable m_cvProposeQueue;
    std::deque<std::shared_ptr<PendingPropose>> m_dequeProposeQueue;
    bool m_bProposeBatchRunning = false;
    std::atomic<size_t> m_nProposeWaiting{0};
    // apply 在取 Raft 锁前公布待发布状态；新的 fsync 追加必须让它先发布。
    // 与在飞计数分离：快照安装等在飞归零时仍持 Raft 锁，不能等待此标记。
    std::atomic<bool> m_bApplyPublishPending{false};
    // 单一唤醒位合并提交通知，不累计作业。协议线程不得等待状态机磁盘施加。
    std::mutex m_mtxApplyWake;
    std::condition_variable m_cvApplyWake;
    bool m_bApplyWorkerRunning = false;
    bool m_bApplyRequested = false;
    std::thread m_threadApplyWorker;
};

}  // namespace engine
}  // namespace sp
