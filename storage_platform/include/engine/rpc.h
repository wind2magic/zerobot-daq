#pragma once

/**
 * @file rpc.h
 * @brief 节点间 RPC：RaftTransport / ChunkService / ControlService / RepairService。
 *
 * Protobuf over 长连接，节点证书双向 TLS；契约见 `docs/store-design.md` §5。
 *
 * 分工：
 *   - `NodeRpcTransport`：客户端，被 DistributedEngine 持有。RaftNode 借它把 RequestVote、
 *     AppendEntries、InstallSnapshot 发给对端；复制路径借它把块写到从副本
 *     （Config::m_pWriteChunk）。
 *   - `NodeRpcServer`：服务端，把对端请求回调到 `NodeRpcBackend`（由引擎实现），后者驱动
 *     本地 RaftNode 与 ChunkStore。
 *
 * 未启用 gRPC（构建期缺依赖）时提供空实现：引擎仍可单节点运行，复制跳过。
 */

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "common/config.h"
#include "engine/chunkretire.h"
#include "engine/raftnode.h"
#include "engine/types.h"

namespace sp {
namespace engine {

/**
 * @brief 副本删除的裁决结果。
 *
 * 接收端唯一的删除授权来源是"本节点已 apply 的可解析 `chunkgc/<id>` 墓碑，且请求
 * generation 精确等于墓碑 generation"。失败必须分类：落后的 Follower 只是尚未 apply
 * 墓碑，发送侧要保留删除意图、追平后重试，不能把一次拒绝当成"副本已清除"。
 */
enum class ReplicaDeleteStatus {
    kDeleted,    // 已删除；文件本就不存在时按同墓碑幂等成功
    kRetryable,  // 墓碑尚未在本节点 apply（或对端不可达）：保留意图，追平后重试
    kRejected,   // 明确拒绝：无墓碑 / 墓碑不可解析 / 代际冲突
    kIoError,    // 授权成立但本地删除落盘失败：保留意图，下一轮重试
};

/** @brief typed 报告 Blob stage 副本写请求；不接受通用 raw 写语义。 */
struct ReportBlobStageWriteRequest {
    std::string m_strRequestId;
    std::string m_strProjectId;
    std::string m_strQueryId;
    std::string m_strBlobId;
    uint64_t m_u64StageGeneration = 0;
    std::string m_strChunkId;
    uint64_t m_u64Generation = 0;
    uint64_t m_u64Length = 0;
    std::string m_strData;  // 块字节；长度必须等于 m_u64Length
    uint64_t m_u64PlacementEpoch = 0;
    std::string m_strPlacementState;
    std::vector<std::string> m_vFrozenTargets;
};

/** @brief durable 与 fresh 显式分离；conflict 表示不写。 */
enum class ReportBlobStageWriteStatus {
    kDurableExisting,      // 精确 generation 的既有可复用字节：可计 durable，不是 fresh
    kDurableFresh,         // 锁内观察到无既有文件/tag 后新建：fresh proof
    kConflict,             // 歧义/旧/新/不精确代际/权威上下文不符：不写
    kInsufficientStorage,  // 507
    kUnavailable,          // 传输/后端不可用
};

struct ReportBlobStageWriteResult {
    ReportBlobStageWriteStatus m_eStatus = ReportBlobStageWriteStatus::kUnavailable;
    bool m_bDurable = false;
    bool m_bFreshCreationProven = false;
    bool m_bObservedUnderPhysicalLock = false;
    bool m_bNoExistingFileOrTagBeforeCreate = false;
    bool m_bFreshCreate = false;
    bool m_bBytesVerified = false;
    std::string m_strChunkId;
    uint64_t m_u64Generation = 0;
    uint64_t m_u64Length = 0;
    std::string m_strDetail;
};

/** @brief 修复任务的块摘要：只传摘要，不传块正文；正文由 ChunkService 传输。 */
struct ChunkDigestInfo {
    std::string m_strChunkId;
    uint64_t m_u64Length = 0;
    std::string m_strSha256;
    uint64_t m_u64Generation = 0;
};

struct RepairClaimResult {
    bool m_bAccepted = false;
    std::string m_strTaskId;
    std::string m_strSourceNode;
    std::string m_strDetail;
    int64_t m_i64LeaseExpiresMs = 0;
    uint64_t m_u64Generation = 0;
    uint64_t m_u64CompletedBytes = 0;
    uint64_t m_u64LeaseEpoch = 0;
    bool m_bSupportsResume = false;
};

struct RepairProgressResult {
    bool m_bRecorded = false;
    int64_t m_i64NextRetryMs = 0;
};

/**
 * @brief Membership 响应的显式成员配置视图。
 *
 * - voters/learners 与 committed_conf_index 取已提交配置；conf_index 取当前生效（已持久化）
 *   的配置索引。
 * - `m_bAvailable=false` 表示本节点没有成员配置视图（Raft 未启动、未播种，或测试替身）：
 *   RPC 层据此让新字段保持 proto3 默认值（0/空列表），不用 CLUSTER_NODES 配置表冒充已提交
 *   配置，否则"已启用但尚未变更"与"还没启用"在线上无法区分。
 */
struct MembershipConfView {
    bool m_bAvailable = false;
    uint64_t m_u64ConfIndex = 0;
    uint64_t m_u64CommittedConfIndex = 0;
    std::vector<std::string> m_vVoters;
    std::vector<std::string> m_vLearners;
};

/**
 * @brief Membership 扩展的**单节点**容量采样（自动 Placement P3）。
 *
 * - 响应方只报告自己的容量；Leader 负责把返回的节点身份与查询的 peer ID 核对。
 * - `m_bValid=false`（含旧二进制未填字段）表示采样不可用，调用方必须 fail-closed。
 * - 不包含 CPU 指标：本仓库没有服务端 CPU 遥测契约，CPU 不作为放置判据。
 */
struct MembershipCapacitySample {
    std::string m_strNodeId;
    uint64_t m_u64AvailableBytes = 0;
    uint64_t m_u64CapacityBytes = 0;
    bool m_bValid = false;
    /** @brief 数据根所在文件系统的稳定身份；空串表示不可用/旧二进制。 */
    std::string m_strFilesystemId;
};

/** @brief 成员变更跨 Leader 转交请求（带幂等 ID 与期望配置版本校验）。 */
struct MembershipHandoffRequest {
    std::string m_strAdminOpId;
    std::string m_strOp;
    std::vector<std::string> m_vVoters;
    std::vector<std::string> m_vLearners;
    bool m_bHasExpectedConfIndex = false;
    uint64_t m_u64ExpectedConfIndex = 0;
    bool m_bHasReplacement = false;
    std::string m_strReplacementRetired;
    std::string m_strReplacementTarget;
    uint64_t m_u64ReplacementExpectedConfIndex = 0;
};

struct MembershipHandoffResponse {
    uint64_t m_u64Term = 0;
    bool m_bAccepted = false;
    bool m_bRetryable = true;
    uint64_t m_u64ConfIndex = 0;
    std::string m_strLeaderId;
    std::string m_strErrorCode;
    std::string m_strDetail;
};

// RPC 服务端的后端：由 DistributedEngine 实现，把对端请求转成本地引擎动作。
// 返回值语义与本地调用一致（空 optional 表示对端不可用或未达成）。
class NodeRpcBackend;

// 节点间 RPC 的身份判定（只看成员身份，不看集群或证书）：已提交的 Raft 配置是权威来源，
// 静态 CLUSTER_NODES 只在后端没有成员视图（nullopt）时兜底。独立导出以便单测：成员变更后
// 新成员必须被接受，否则读路径会持续 503。
bool rpcHeaderNodeAccepted(const Config &config, const NodeRpcBackend *pBackend,
                           const std::string &strNodeId);

class NodeRpcBackend {
public:
    virtual ~NodeRpcBackend() = default;

    // ---- Raft（转发给本地 RaftNode）----
    //
    // 约束：Raft 持久化失败等于 fail-stop，不允许继续服务。
    //
    // - 这些方法内部会触碰 RaftLog 的持久化边界（persistMeta 在磁盘满或 EIO 时抛
    //   std::runtime_error，entryAtLocked 读日志失败也抛），异常因此可以穿过 RPC 方法体。
    // - gRPC 服务层（rpc.cpp 的 raftRpcFailStop）捕获后记录事件并 _Exit(EXIT_FAILURE)：
    //   此时内存里的 term/vote 已改而磁盘没改，继续服务会出现同一任期重复投票、截断丢掉
    //   已提交条目等互相矛盾的持久状态。
    // - 先写内存再落盘因此无需回滚，进程即将退出，由 systemd 按既有策略重启后从磁盘状态
    //   重新收敛。
    // - 实现方不要在这里把持久化异常"降级"成普通失败返回值。
    virtual std::optional<RequestVoteReply> onRequestVote(const RequestVoteArgs &args) = 0;
    virtual std::optional<AppendEntriesReply> onAppendEntries(const AppendEntriesArgs &args) = 0;
    virtual bool onInstallSnapshot(uint64_t u64Term, const std::string &strLeaderId,
                                   uint64_t u64SnapshotIndex, uint64_t u64SnapshotTerm,
                                   const std::string &strSnapshot) = 0;
    // 接收分块快照的一块。返回 true 表示本次已被接受（中间块）或安装完成（done 块），
    // false 表示被拒或失败；接收端无开关兼容该请求形状。
    virtual bool onInstallSnapshotChunked(const SnapshotChunkMessage &msg) = 0;
    // 本节点的快照能力，随 Membership 响应上报。接收侧无开关地兼容，
    // 因此这里恒返回本二进制的真实能力（format:3 + 分块 RPC + CF schema 6）。
    virtual SnapshotCapabilities onSnapshotCapabilities() const = 0;
    // 本节点 Raft 当前任期（供 InstallSnapshot 应答回真实任期，让高任期反馈
    // 给 Leader 并使其降级）。
    virtual uint64_t onCurrentTerm() const = 0;

    // ---- 成员身份（raft-membership 设计 §4.10"身份先于任期"）----
    // 服务端在任何任期处理之前用它们拒绝非成员或已移除节点发来的节点间 RPC。
    //
    // - 判定来源必须是本节点采纳的成员配置（RaftNode::isMember/isVoter），不是静态配置表
    //   CLUSTER_NODES；后者只剩播种与诊断用途。否则"已从成员配置移除但仍出现在配置表里"
    //   的节点会被 RPC 层放行，身份门形同虚设。
    // - nullopt 表示本后端没有成员视图（RPC 测试桩、Raft 尚未启动），调用方退回配置表
    //   判定。必须区分 nullopt 与 false：前者是"不知道"，后者是"确定不是成员"。
    virtual std::optional<bool> onIsMember(const std::string & /*strNodeId*/) const {
        return std::nullopt;
    }
    virtual std::optional<bool> onIsVoter(const std::string & /*strNodeId*/) const {
        return std::nullopt;
    }

    // ---- 块数据面（转发给本地 ChunkStore）----
    // 从副本落盘一块：必须走与主副本相同的落盘顺序（临时文件、校验、改名），并把
    // u64Generation 与实际文件绑定，供删除核对（store-design §11 的"副本落盘与旧代际
    // 删除竞态窗口"）。u64Generation 在写文件之前由 Raft 分配。
    // 返回 ReplicaWriteStatus：容量不足与其它失败必须可区分。
    virtual ReplicaWriteStatus onStoreReplicaChunk(const std::string &strChunkId,
                                                   uint64_t u64Generation, const char *pData,
                                                   uint64_t u64Length,
                                                   std::string &strError) = 0;
    /**
     * @brief typed 报告 Blob stage 副本写；必须校验 durable stage/hold/placement 上下文。
     *
     * 默认实现返回 unavailable：旧后端不会把 typed fresh-proof RPC 当成 generic raw write。
     * 实现方只允许读元数据校验后调用 ChunkStore::writeStageChunk，不得写 MetaState。
     */
    virtual ReportBlobStageWriteResult onStoreReportBlobStageChunk(
        const ReportBlobStageWriteRequest &request) {
        (void)request;
        ReportBlobStageWriteResult result;
        result.m_eStatus = ReportBlobStageWriteStatus::kUnavailable;
        result.m_strDetail = "report_blob_stage_write_not_supported";
        return result;
    }
    virtual bool onReadReplicaChunk(const std::string &strChunkId, uint64_t u64Offset,
                                    uint64_t u64Length, std::string &strOut,
                                    std::string &strError) = 0;
    // 兼容入口：只有"成功/失败"两态的调用方（含既有测试替身）继续用它。
    virtual ReplicaDeleteStatus onRetirePlacementReplica(const std::string &, uint64_t, uint64_t) {
        return ReplicaDeleteStatus::kRejected;
    }
    virtual bool onDeleteReplicaChunk(const std::string &strChunkId, uint64_t u64Generation) = 0;
    // 带分类的删除裁决：RPC 层据此回"可重试失败"，发送侧才能区分
    // "对端还没追上墓碑"与"明确拒绝"。默认实现把布尔结果映射为"成功/明确拒绝"，
    // 未实现分类的后端仍可用；真正需要可重试语义的后端必须覆盖它。
    virtual ReplicaDeleteStatus onDeleteReplicaChunkClassified(
        const std::string &strChunkId, uint64_t u64Generation, std::string &strDetail);
    // 逐代退役：接收端必须自行核验"同 digest 的 pending + 自身属于目标副本集合 +
    // max_gc ≥ generation"，才可能在块锁内处理文件。
    //
    // - 任何不符都返回 kRetry 与有界原因；不因为请求者自称 Leader 就放行。
    // - 默认实现（未升级的后端、测试替身）一律 kRetry/not_applied：保守方向是保留任务，
    //   不把"没实现"当成已确认。
    virtual ChunkRetireOutcome onRetireChunkGeneration(const std::string &strChunkId,
                                                       uint64_t u64Generation,
                                                       const std::string &strTaskDigest,
                                                       std::string &strReason);

    // ---- 控制面 ----
    virtual bool onReadIndex(uint64_t &u64CommitIndex, std::string &strLeaderId) = 0;
    // 写转发：把对端转来的命令在本地（Leader）提交。返回 false 表示本节点
    // 不是 Leader 或未达多数派，strLeaderId 供调用方重定向。
    virtual bool onPropose(const std::string &strCommand, uint64_t &u64Index,
                           std::string &strResult, std::string &strLeaderId) = 0;
    virtual MembershipHandoffResponse onHandoffMembership(
        const MembershipHandoffRequest &request) {
        (void)request;
        MembershipHandoffResponse response;
        response.m_bAccepted = false;
        response.m_bRetryable = true;
        response.m_strErrorCode = "not_supported";
        return response;
    }
    virtual std::vector<NodeRecord> onMembership(std::string &strLeaderId) = 0;
    // 已提交成员配置。与 onMembership 的 nodes 列表分开上报：nodes 在未播种的旧库上按
    // CLUSTER_NODES 回退，而这里的字段只反映已提交配置。默认实现报"不可用"（0/空列表），
    // 测试替身与单节点桩无需改动。
    virtual MembershipConfView onMembershipConf() const { return MembershipConfView(); }
    /**
     * @brief 本节点容量采样，随 Membership 响应上报（自动 Placement P3）。
     *
     * 默认返回不可用（valid=false）；单节点桩与测试替身无需改动。RPC 层只把本节点自己的
     * 数据填进响应，不聚合集群视图。
     */
    virtual MembershipCapacitySample onMembershipCapacity() const {
        return MembershipCapacitySample();
    }
    // 命令版本与滚动升级：本节点二进制支持的最高命令版本，
    // 随 Membership 响应上报，供 Leader 的提交侧门控判定。
    virtual uint64_t onCommandVersion() const = 0;
    virtual std::vector<std::string> onQueryPlacement(uint32_t u32PgId) = 0;

    // ---- 修复面 ----
    // ExchangeDigest：比对请求携带的摘要与本节点本地块，把缺失/长度或摘要不符的
    // 块回填到 vMissing。只读，不改任何本地状态；返回 false 表示本节点无法服务。
    virtual bool onExchangeDigest(uint32_t u32PgId,
                                  const std::vector<ChunkDigestInfo> &vDigests,
                                  std::vector<ChunkDigestInfo> &vMissing) {
        (void)u32PgId;
        (void)vDigests;
        (void)vMissing;
        return false;
    }
    // ClaimRepairTask：仅 Leader 可发任务。nullopt = 非 Leader/不可用（对端应重试）；
    // 返回结果里 m_bAccepted=false 表示任务已被他人持有或已完成。
    virtual std::optional<RepairClaimResult> onClaimRepairTask(
        uint32_t u32PgId, const std::string &strChunkId, uint64_t u64Generation,
        const std::string &strSourceNode, const std::string &strRequesterNodeId) {
        (void)u32PgId;
        (void)strChunkId;
        (void)u64Generation;
        (void)strSourceNode;
        (void)strRequesterNodeId;
        return std::nullopt;
    }
    // ReportRepairProgress：只有任务持有者可回报；重复 DONE 幂等。
    virtual std::optional<RepairProgressResult> onReportRepairProgress(
        const std::string &strTaskId, bool bSuccess, const std::string &strDetail,
        const std::string &strRequesterNodeId) {
        (void)strTaskId;
        (void)bSuccess;
        (void)strDetail;
        (void)strRequesterNodeId;
        return std::nullopt;
    }
    virtual std::optional<RepairClaimResult> onClaimRepairTaskResumable(
        uint32_t, const std::string &, uint64_t, const std::string &, const std::string &) {
        return std::nullopt;
    }
    virtual std::optional<RepairProgressResult> onReportRepairCheckpoint(
        const std::string &, bool, const std::string &, const std::string &,
        uint64_t, uint64_t, bool) { return std::nullopt; }
};

// 客户端：对每个对端维持一条长连接（惰性建立，失败不缓存）。
class NodeRpcTransport : public RaftTransport {
public:
    explicit NodeRpcTransport(const Config &pConfig);
    ~NodeRpcTransport() override;
    NodeRpcTransport(const NodeRpcTransport &) = delete;
    NodeRpcTransport &operator=(const NodeRpcTransport &) = delete;

    std::optional<RequestVoteReply> requestVote(const std::string &strPeerId,
                                                const RequestVoteArgs &args) override;
    std::optional<AppendEntriesReply> appendEntries(const std::string &strPeerId,
                                                    const AppendEntriesArgs &args) override;
    std::optional<InstallSnapshotReply> installSnapshot(const std::string &strPeerId,
                                                        uint64_t u64Term,
                                                        const std::string &strLeaderId,
                                                        uint64_t u64SnapshotIndex,
                                                        uint64_t u64SnapshotTerm,
                                                        const std::string &strSnapshot) override;
    // 分块快照单块发送：对端不支持该 RPC（旧二进制）时返回 nullopt，
    // 由 RaftNode 中止并回退旧方法。
    std::optional<InstallSnapshotReply> installSnapshotChunked(const std::string &strPeerId,
                                                               const SnapshotChunkMessage &msg) override;
    // 查询对端快照能力（Membership 扩展字段，§5.6.5）。nullopt 表示不可达或旧二进制未上报。
    std::optional<SnapshotCapabilities> membershipSnapshotCapabilities(
        const std::string &strPeerId) override;

    // 把一块写到从副本；返回其落盘结果（含容量不足分类）。u64Generation 由调用方在
    // 写文件前从 Raft 分配，随 ReplicateChunk 传给副本并与副本文件绑定（§11）。
    ReplicaWriteStatus writeChunk(const std::string &strPeerId, const std::string &strChunkId,
                                  uint64_t u64Generation, const char *pData, uint64_t u64Length);
    /** @brief typed 报告 Blob stage 副本写；返回 durable/fresh/conflict/507 显式分类。 */
    ReportBlobStageWriteResult writeReportBlobStageChunk(
        const std::string &strPeerId, const ReportBlobStageWriteRequest &request);

    // 向 Leader 发起 ReadIndex 屏障（§6.1）：返回 Leader 已提交索引。
    // nullopt 表示对端不可达或非 Leader。
    std::optional<uint64_t> readIndex(const std::string &strPeerId);

    // 查询对端支持的最高命令版本（Membership RPC 响应字段，§5.8.4）。
    // nullopt 表示对端不可达或旧二进制未上报（调用方按基线处理，fail-closed）。
    std::optional<uint64_t> membershipCommandVersion(const std::string &strPeerId);

    /**
     * @brief 查询对端的容量采样（Membership 扩展字段，自动 Placement P3）。
     *
     * @return nullopt = 不可达/无响应；返回的 `m_strNodeId` 由调用方与 `strPeerId`
     *         核对，不符或 valid=false 都按不可用处理。
     */
    std::optional<MembershipCapacitySample> membershipCapacitySample(
        const std::string &strPeerId);

    // 把写命令转发给 Leader 提交；返回 {提交索引, 状态机结果}。
    // nullopt 表示对端不可达或未提交。
    std::optional<std::pair<uint64_t, std::string>> propose(const std::string &strPeerId,
                                                            const std::string &strCommand);

    // 从对端副本按范围读块（§6.2 本地副本不可读时回退）。nullopt 表示对端
    // 不可达或该块不在对端。
    std::optional<std::string> readChunk(const std::string &strPeerId,
                                         const std::string &strChunkId, uint64_t u64Offset,
                                         uint64_t u64Length);

    /**
     * @brief 删除对端的本地副本文件（GC 用；块元数据已由 Raft 移除）。
     * @param pstrDetail 非空时写对端的内部诊断分类（缺墓碑、代际冲突、IO 错误）。
     * @return 分类结果；kRetryable 表示对端墓碑尚未 apply 或对端不可达，调用方必须保留
     *         删除意图、追平后重试，不得据此删除墓碑或宣告所有副本已清除。
     */
    ReplicaDeleteStatus deleteChunkClassified(const std::string &strPeerId,
                                              const std::string &strChunkId,
                                              uint64_t u64Generation,
                                              std::string *pstrDetail = nullptr, uint64_t u64PlacementEpoch = 0);
    // 兼容包装：只关心"成功/失败"的调用方；等价于 deleteChunkClassified(...) == kDeleted。
    bool deleteChunk(const std::string &strPeerId, const std::string &strChunkId,
                     uint64_t u64Generation);

    // 请求对端退役某一代的副本。未编译 gRPC、未配置端点、传输失败、应答字段与请求或鉴权
    // 节点不符、未知枚举值，一律返回 kRetry（调用方必须保留任务）。pstrReason 非空时写
    // 有界原因。
    ChunkRetireOutcome retireChunkGeneration(const std::string &strPeerId,
                                             const std::string &strChunkId,
                                             uint64_t u64Generation,
                                             const std::string &strTaskDigest,
                                             std::string *pstrReason = nullptr);

    // 各节点 RPC 端口是否已配置（未配置则视为单节点，复制跳过）。
    bool configured() const { return !m_config.m_vNodeEndpoints.empty(); }

    // ---- 修复面：本地方法供修复调度与测试使用 ----
    // 摘要交换：返回对端声称缺失/不符的块；nullopt = 对端不可达或未实现。
    std::optional<std::vector<ChunkDigestInfo>> exchangeDigest(
        const std::string &strPeerId, uint32_t u32PgId,
        const std::vector<ChunkDigestInfo> &vDigests);
    // 领取修复任务；nullopt = 对端不可达或非 Leader。
    std::optional<RepairClaimResult> claimRepairTask(const std::string &strPeerId, uint32_t u32PgId,
                                                     const std::string &strChunkId,
                                                     uint64_t u64Generation,
                                                     const std::string &strSourceNode,
                                                     bool bResumable = false);
    // 回报修复进度；nullopt = 对端不可达或不是任务持有者。
    std::optional<RepairProgressResult> reportRepairProgress(const std::string &strPeerId,
                                                             const std::string &strTaskId,
                                                             bool bSuccess,
                                                             const std::string &strDetail,
                                                             uint64_t u64CompletedBytes = 0,
                                                             uint64_t u64LeaseEpoch = 0,
                                                             bool bProgressOnly = false);
    // 将 Follower 管理队列中的成员变更意图转交给当前 Leader 执行。
    std::optional<MembershipHandoffResponse> handoffMembership(
        const std::string &strPeerId, const MembershipHandoffRequest &request);

private:
    struct Impl;
    std::unique_ptr<Impl> m_upImpl;
    Config m_config;
};

// 服务端：监听 NODE_RPC_PORT，提供四个逻辑服务。
class NodeRpcServer {
public:
    NodeRpcServer(const Config &pConfig, NodeRpcBackend *pBackend);
    ~NodeRpcServer();
    NodeRpcServer(const NodeRpcServer &) = delete;
    NodeRpcServer &operator=(const NodeRpcServer &) = delete;

    // 启动监听；失败返回 false 并写 strError。
    bool start(std::string &strError);
    void stop();

private:
    struct Impl;
    std::unique_ptr<Impl> m_upImpl;
    Config m_config;
    NodeRpcBackend *m_pBackend = nullptr;
};

// 构建期是否包含 gRPC 实现（缺依赖时为 false，此时多节点复制不可用）。
bool nodeRpcAvailable();

// ---- 节点 RPC 身份判定 ----
// 身份只来自请求头 node_id 时，持有同一 CA 证书的任何主机都能冒用别的节点 ID。判定拆成
// 纯函数（不依赖 gRPC），使无 gRPC 的构建也能回归身份规则；gRPC 层负责从
// ServerContext::auth_context() 取出对端证书的 SAN/CN 后传入。
struct NodeRpcIdentity {
    std::string m_strHeaderNodeId;         // 请求头里的 node_id
    std::vector<std::string> m_vCertNames;  // 对端证书 SAN/CN 候选（无证书时为空）
    bool m_bPeerAuthenticated = false;      // 双向 TLS 是否已校验证书
};

// 请求体身份字段（candidate_id / leader_id）必须等于请求头 node_id，否则请求
// 声明的动作主体与发起主体不一致（可伪造 leader_id 以高 term 覆盖状态机）。
bool rpcBodyIdentityMatchesHeader(const std::string &strHeaderNodeId,
                                  const std::string &strBodyNodeId);

/**
 * @brief 证书身份判定。
 * @param bRequireCert false 时证书身份缺失或不匹配只告警放行，true 时拒绝。
 * @param strDetail 拒绝原因。
 * @return true 表示放行，false 表示必须拒绝。证书 SAN 或 CN 等于请求头 node_id 时始终放行。
 *
 * 生产调用方默认传 true；只有回环明文测试，或运维显式选择
 * `SP_RPC_CERT_IDENTITY_MODE=warn` 的过渡期（存量证书 SAN 与 node_id 不一致）才传 false。
 */
bool rpcPeerIdentityAccepted(const NodeRpcIdentity &identity, bool bRequireCert,
                             std::string &strDetail);

/**
 * @brief 是否要求回环明文连接也强制证书身份与请求头一致。
 *
 * 默认策略：非回环或已启用 TLS 的连接无条件强制（fail-closed），要求对端证书的 SAN/CN
 * 等于请求头 node_id；只有回环明文（回环地址且未配置节点证书或集群 CA）免检。
 *
 * 环境变量：
 *   - `SP_RPC_REQUIRE_CERT_IDENTITY=1/true/yes` 收紧回环明文测试，优先于下方的 warn。
 *   - `SP_RPC_CERT_IDENTITY_MODE=warn` 把"非回环自动强制"降级为告警放行，仅用于存量证书
 *     SAN 与 node_id 不一致的滚动升级期；enforce（默认）保持强制。未配置、空值或非法值
 *     一律按 enforce 处理并告警，不因配置拼写错误而静默放宽。
 *
 * 两个变量均每进程缓存一次，运行期不可翻转。
 */
bool rpcRequireCertIdentity();

}  // namespace engine
}  // namespace sp
