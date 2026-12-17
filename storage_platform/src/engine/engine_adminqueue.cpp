/**
 * @file engine_adminqueue.cpp
 * @brief 提交入口、命令版本门控与离线管理队列的消费实现。
 *
 * 约束：
 *   - 提交侧门控与 apply 侧 fail-stop 是两条独立防线，缺一不可。
 *   - 命令版本由提交入口统一注入，日志、快照与转发三种载体都带 cv。
 *   - 门控只在能作出判定的节点上施加；Follower 转发后由 Leader 以同一门控裁决。
 *   - apply 结果确定：不读时钟与随机数，时间戳由命令携带。
 */

#include "engine/distributed_engine.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "common/error.h"
#include "common/fsutil.h"
#include "common/jsonutil.h"
#include "common/log.h"
#include "common/metrics.h"
#include "common/timeutil.h"
#include "engine/adminqueue.h"
#include "engine/command.h"
#include "engine/engine_internal.h"
#include "engine/keycodec.h"
#include "engine/request_authorization.h"
#include "engine/workflow.h"

namespace sp {
namespace engine {

// ---- 内部：提交与上传状态 ----

// 校验对象提交记录的结构、块布局与块登记信息。
//
// - 失败返回 false 并把原因写进 strError，调用方据此拒绝提交。
// - 校验项：ID 与租户非空、块数等于块列表长度、块序号与位置对齐、非末块长度为满块、
// 末块不超过固定块大小、块 ID 为小写十六进制、块长度非零。
// - 非空对象的块长度之和必须等于对象大小；空对象允许零块零长度。
// - 每个块的登记摘要、长度与提交状态必须与引用一致，且至少有一个副本节点。
bool DistributedEngine::validateObjectCommit(const ObjectRecord &record, std::string &strError) {
    if (record.m_strObjectId.empty() || record.m_strTenant.empty()) {
        strError = "对象缺少 ID 或租户";
        return false;
    }
    if (record.m_u32ChunkCount != record.m_vChunks.size()) {
        strError = "块数与块列表长度不一致";
        return false;
    }
    uint64_t u64Sum = 0;
    for (size_t nPos = 0; nPos < record.m_vChunks.size(); ++nPos) {
        const ChunkRef &ref = record.m_vChunks[nPos];
        // 块位置与长度布局：读路径按位置乘 kChunkSize 定位块内偏移，拼装与续传也按位置
        // 对齐。
        // - 序号错位或非末块不是满块时，跨块拼接会静默错位，而长度之和与逐块摘要仍可自洽。
        // - 因此这里 fail-closed，不依赖下游发现。
        if (static_cast<uint64_t>(ref.m_u32Index) != static_cast<uint64_t>(nPos)) {
            strError = "块序号与位置不符";
            return false;
        }
        const bool bLast = nPos + 1 == record.m_vChunks.size();
        if (!bLast && ref.m_u64Length != kChunkSize) {
            strError = "非末块长度必须等于固定块大小";
            return false;
        }
        if (bLast && ref.m_u64Length > kChunkSize) {
            strError = "末块长度超过固定块大小";
            return false;
        }
        if (!isHexSha256(ref.m_strChunkId)) {
            strError = "块 ID 非法";
            return false;
        }
        if (ref.m_u64Length == 0) {
            strError = "块长度为零";
            return false;
        }
        u64Sum += ref.m_u64Length;
    }
    // 非空对象的所有块长度之和必须等于对象大小；空对象允许零块零长度。
    if (!record.m_vChunks.empty() && u64Sum != record.m_u64Size) {
        strError = "块长度之和与对象大小不符";
        return false;
    }
    for (const ChunkRef &ref : record.m_vChunks) {
        const auto optChunk = m_meta->getChunk(ref.m_strChunkId);
        if (!optChunk.has_value()) {
            strError = "引用的块未登记: " + ref.m_strChunkId;
            return false;
        }
        // 内容寻址：chunk_id 即块的 SHA-256，登记值必须一致。
        if (optChunk->m_strSha256 != ref.m_strChunkId) {
            strError = "块摘要与 ID 不符: " + ref.m_strChunkId;
            return false;
        }
        if (optChunk->m_u64Length != ref.m_u64Length) {
            strError = "块长度与登记值不符: " + ref.m_strChunkId;
            return false;
        }
        if (optChunk->m_eState != ChunkState::kCommitted) {
            strError = "块未提交: " + ref.m_strChunkId;
            return false;
        }
        if (optChunk->m_vReplicaNodes.empty()) {
            strError = "块无副本节点: " + ref.m_strChunkId;
            return false;
        }
    }
    return true;
}

// 条件业务命令的 apply 契约。
//
// - 返回 {"ok":bool,"code":...,"message":...,"response":{...}}；ok=false 时 response 为 {}。
// - Leader 预检只做快速失败，裁决以 apply 为准。
// - 所有节点重放同一日志得到同一结果：不读时钟与随机数，时间戳由命令携带。



std::optional<std::string> DistributedEngine::commit(const std::string &strCommand) {
    // 被移除的节点不得再接受写请求，readiness 同时为 false。
    if (m_raft != nullptr && !m_raft->isVoter()) {
        return dumpJson({{"ok", false},
                         {"code", "node_not_member"},
                         {"message", "本节点已不在集群投票集中，拒绝写入"},
                         {"response", Json::object()}});
    }
    // 命令版本在唯一的提交入口统一补 cv 字段，不改各 encode* 函数的签名。
    // 命令经此处进入 Raft 日志与转发路径，日志、快照、转发三种载体都带版本号。
    // 存量日志没有 cv 字段，apply 侧按基线处理。
    // encode* 侧也已注入 cv，此处幂等：已有 cv 保留，使测试直接投喂 encode* 命令时同样带版本。
    std::string strVersioned = strCommand;
    try {
        Json jsCommand = cmd::withCommandVersion(parseJsonStrict(strCommand, "command"));
        if (s_optRequestAuthorization.has_value() && s_optRequestAuthorization->m_pEngine == this &&
            (workflow::enabled(*m_meta) || workflow::read(*m_meta, "feature/project_permissions_v1").value("enabled", false))) {
            const RequestAuthorization &authorization = *s_optRequestAuthorization;
            jsCommand["request_authorization"] = {{"project_id", authorization.m_strProject}, {"user_id", authorization.m_strUser},
                {"session_digest", authorization.m_strSessionDigest}, {"permission", authorization.m_strPermission},
                {"purpose", authorization.m_strPurpose}, {"now_ms", epochMsNow()}};
            jsCommand["cv"] = std::max(jsCommand.value("cv", uint64_t{1}), uint64_t{7});
        }
        strVersioned = dumpJson(jsCommand);
    } catch (const std::exception &) {
        // 非 JSON 或非对象：原样提交，apply 侧解析失败会 fail-stop（不会静默成功）。
    }
    // 提交侧门控（第一防线）：命令版本高于任一 peer 已上报的版本时拒绝提交。
    // - 这是“新命令在旧集群禁提交”的判定点；apply 侧 fail-stop 是最后防线，
    // Raft 不能拒收日志，两层缺一不可。
    // - 返回业务错误 cluster_version_too_old 而非 nullopt，便于区分版本门控与多数派不可达。
    // - 只在能作出判定的节点上施加：只有 Leader 周期刷新 peer 版本表，Follower 的表恒为空，
    // 按基线处理会把一切 cv>1 命令误拒，包括 Follower 自己队列里的管理命令。
    // - 因此 Follower 本地不判定，转发给 Leader 由其 onPropose 入口以同一门控裁决。
    // - m_raft 为空（未启动或纯门控测试）时保守施加本地门控。
    uint64_t u64CommandVersion = cmd::kCommandVersionBaseline;
    try {
        const Json jsCommand = parseJsonStrict(strVersioned, "command");
        u64CommandVersion = commandVersionOf(jsCommand);
    } catch (const std::exception &) {
        // 保持基线：无法判定版本的命令不因此被额外放行或拒绝，交由 apply 侧裁决。
    }
    std::unique_lock<std::mutex> lkTopology(m_mtxTopologyControl, std::defer_lock);
    Json jsTopologyCommand = Json::object();
    try { jsTopologyCommand = parseJsonStrict(strVersioned, "command"); } catch (const std::exception &) {}
    if (!jsTopologyCommand.is_object()) jsTopologyCommand = Json::object();
    const std::string strTopologyOp = stringOrEmpty(jsTopologyCommand, "op");
    const bool bQcReadiness = strTopologyOp == cmd::kQcWorkerReadinessSetV1 ||
                              strTopologyOp == cmd::kQcWorkerHeartbeatV1;
    // cv45 激活只在当前 Leader 的 HTTP 路径完成 fresh voter+learner 探测后本地提交；
    // 任何非 Leader 的通用 commit 都不得把它转发出去。
    if ((strTopologyOp == cmd::kLineageAtomicOutboxActivateV1 ||
         strTopologyOp == cmd::kLineageReportBlobGateActivateV1 ||
         strTopologyOp == cmd::kLineageReportBlobRetireGateActivateV1) &&
        (m_raft == nullptr || !m_raft->isLeader())) {
        return dumpJson({{"ok", false},
                         {"code", strTopologyOp == cmd::kLineageAtomicOutboxActivateV1
                                      ? "lineage_atomic_outbox_activation_not_forwardable"
                                      : (strTopologyOp ==
                                                 cmd::kLineageReportBlobRetireGateActivateV1
                                             ? "lineage_report_blob_retire_gate_activation_not_forwardable"
                                             : "lineage_report_blob_gate_activation_not_forwardable")},
                         {"message",
                          "全局激活必须由当前 Leader 同步探测后直接提交，拒绝转发"},
                         {"response", Json::object()}});
    }
    if (bQcReadiness && (m_raft == nullptr || !m_raft->isLeader())) {
        return dumpJson({{"ok", false},
                         {"code", "not_leader"},
                         {"message", "QC Worker 就绪命令只在当前 Leader 本地提交，拒绝转发"},
                         {"response", Json::object()}});
    }
    const bool bAutoTransition = strTopologyOp == cmd::kPlacementAutoBegin ||
                                 strTopologyOp == cmd::kPlacementAutoStart ||
                                 strTopologyOp == cmd::kPlacementAutoAbort;
    const bool bAllowAutoAbortAttestation =
        strTopologyOp == cmd::kPlacementAutoAbort;
    const bool bAtomicActivation =
        strTopologyOp == cmd::kLineageAtomicOutboxActivateV1 ||
        strTopologyOp == cmd::kLineageReportBlobGateActivateV1 ||
        strTopologyOp == cmd::kLineageReportBlobRetireGateActivateV1;
    RaftNode::AppendIdentity appendIdentity;
    const RaftNode::AppendIdentity *pAppendIdentity = nullptr;
    if (bAutoTransition || bAtomicActivation || bQcReadiness) {
        appendIdentity.m_u64Term = jsTopologyCommand.value("leader_term", 0ULL);
        appendIdentity.m_u64LeaderEpoch =
            jsTopologyCommand.value("leader_epoch", 0ULL);
        appendIdentity.m_u64ConfIndex =
            bAtomicActivation
                ? jsTopologyCommand.value("expected_conf_index", 0ULL)
                : jsTopologyCommand.value("conf_index", 0ULL);
        pAppendIdentity = &appendIdentity;
    }
    const bool bAtomicPart = u64CommandVersion == cmd::kUploadPartAtomicCommandVersion &&
                            jsTopologyCommand.value("op", "") == cmd::kPutUploadPartV2;
    // 旧版 begin_assemble 是同一 session 条件 CAS：若本条已 durable 但身份变化导致
    // propose 无法确认，允许按原 index/term/payload 精确核账一次，避免同进程重选后
    // 把同一 begin_assemble 追加到新索引、让首条进 ASSEMBLING、后续返回 wrong_state。
    // 其它命令保持历史 unknown 返回语义，不做核账。
    const bool bReconcileBeginAssemble =
        stringOrEmpty(jsTopologyCommand, "op") == cmd::kBeginAssemble;
    const bool bCanGateLocally = (m_raft == nullptr) || m_raft->isLeader();
    // 共享提交预检（P2）：与转发入口同一顺序、同一文案来源。
    // - 只在能作出判定的节点上施加：Follower 的 peer 版本表恒为空，本地判定会把一切
    //   cv>1 命令误拒；Follower 仍按原样转发，由 Leader 的 onPropose 以同一预检裁决。
    // - 锁外预检先做一次快速失败；持锁后在拓扑检查之后重查，覆盖等锁期间的配置变化。
    if (bCanGateLocally) {
        const SubmissionPreflight preflight =
            submissionPreflight(u64CommandVersion,
                                "命令版本高于集群内节点已上报的命令版本，拒绝提交",
                                bAllowAutoAbortAttestation);
        if (preflight.m_eOutcome == SubmissionPreflightOutcome::kVersionGateRejected) {
            // 保留原第一道门的日志事件与字段，不随预检重构改变。
            logWarn("engine.command_version_rejected",
                    {{"node_id", m_config.m_strNodeId},
                     {"command_version", u64CommandVersion},
                     {"supported_command_version", cmd::kCurrentCommandVersion}});
            return preflight.m_strRejection;
        }
        if (preflight.m_eOutcome == SubmissionPreflightOutcome::kPredecessorConfInFlight) {
            logWarn("engine.command_predecessor_conf_in_flight",
                    {{"node_id", m_config.m_strNodeId},
                     {"command_version", u64CommandVersion}});
            return preflight.m_strRejection;
        }
    }
    if (bAutoTransition && (m_raft == nullptr || !m_raft->isLeader())) {
        // 自动 Placement 转移携带发起时的 term/leader_epoch，不能经通用转发交给新 Leader
        // 代提；失去领导权就放弃本次决定，由新 Leader 从持久化 PLANNING 恢复。
        return dumpJson({{"ok", false},
                         {"code", "not_leader"},
                         {"message", "自动 Placement 转移只在当前 Leader 提交，不转发"},
                         {"response", Json::object()}});
    }
    if (m_raft == nullptr) {
        return std::nullopt;
    }
    // 启动竞态：节点从 Follower 起步，选举需 300~600ms。在途写入若此刻到达，
    // propose 会因非 Leader 返回 nullopt，直接 503 会把短暂的启动窗口暴露成
    // 客户端错误。这里在有界时间内等待 Leader 确定后重试；超时仍按未提交处理。
    constexpr int nMaxWaitMs = 2000;
    constexpr int nStepMs = 20;
    for (int nWaited = 0; nWaited <= nMaxWaitMs; nWaited += nStepMs) {
        // 新协议提交与成员准入互斥；锁内重查版本，覆盖初次判定后的配置变化。
        if (m_raft->isLeader()) {
            if (u64CommandVersion >= 5) {
                // 原子分片只有首次激活改变协议下界，需要与成员准入互斥到 apply 完成。
                // 已应用水位单调，且准入检查所有目标成员。
                // 后续普通分片不再持全局锁等待复制与落盘，否则 c64 会被串行化。
                // cv=5/6/7 与其它 op 不持锁。
                if (!lkTopology.owns_lock() &&
                    (!bAtomicPart || m_meta->maxCommandVersion() < cmd::kUploadPartAtomicCommandVersion)) {
                    lkTopology.lock();
                }
                // 等锁期间可能由另一请求完成首次激活；及时释放已无必要的排他锁。
                if (bAtomicPart && lkTopology.owns_lock() &&
                    m_meta->maxCommandVersion() >= cmd::kUploadPartAtomicCommandVersion) {
                    lkTopology.unlock();
                }
                if (jsTopologyCommand.value("op", "") == "placement_begin" &&
                    !placementBeginAllowed(jsTopologyCommand)) return dumpJson({{"ok", false},
                    {"code", "placement_conflict"}, {"message", "成员变更在途或与迁移入队时不一致"},
                    {"response", Json::object()}});
                if (bAutoTransition) {
                    // 与成员变更相同顺序（拓扑锁内取 Raft 快照）：权威核对 term/
                    // leader_epoch/committed conf 与持久化规划身份。
                    std::string strAutoReason;
                    if (!placementAutoTransitionAllowed(jsTopologyCommand, strAutoReason)) {
                        return dumpJson({{"ok", false},
                                         {"code", "placement_conflict"},
                                         {"message", "自动迁移前预检失败: " + strAutoReason},
                                         {"response", Json::object()}});
                    }
                }
            }
            // 初始为 Follower 的请求也可能在等待期间当选；所有 cv 都必须重查。
            // 持锁后按同一共享预检重查：既覆盖版本门控，也在拓扑检查之后复核在途成员配置。
            // 此处拒绝同样发生在 append 之前，未写入任何日志（原第二道门本就不记版本日志）。
            const SubmissionPreflight preflight =
                submissionPreflight(u64CommandVersion, "成员能力尚未达到命令版本要求",
                                    bAllowAutoAbortAttestation);
            if (preflight.m_eOutcome == SubmissionPreflightOutcome::kPredecessorConfInFlight) {
                logWarn("engine.command_predecessor_conf_in_flight",
                        {{"node_id", m_config.m_strNodeId},
                         {"command_version", u64CommandVersion}});
                return preflight.m_strRejection;
            }
            if (preflight.m_eOutcome == SubmissionPreflightOutcome::kVersionGateRejected) {
                return preflight.m_strRejection;
            }
        }
        if (m_fnTestBeforeVersionedPropose) m_fnTestBeforeVersionedPropose();
        ProposeAppendDisposition eAppendDisposition =
            ProposeAppendDisposition::kKnownNotAppended;
        const auto optPropose = m_raft->propose(
            strVersioned, &eAppendDisposition, bReconcileBeginAssemble, pAppendIdentity);
        if (optPropose.has_value()) {
            // 本地 commit 成功 = 本机确实完成了 propose：归属标记在这里计一次。
            // 复用上面已解析的 jsTopologyCommand，不再重复解析命令正文。
            // 下面的 Follower 转发分支（m_upRpcTransport->propose）不计数，
            // 归属由真正提交的 Leader 在 onPropose 里记。
            countLeaderOwnedQualityMetric(jsTopologyCommand, optPropose->second);
            return optPropose->second;
        }
        // 本地 append 已 durable 或磁盘结果不确定：绝不再发/转发同一命令。
        // 同进程重选时重发会得到新索引，首个 begin_assemble 已进 ASSEMBLING，第二个
        // 只能返回 session_wrong_state，客户端随后 409 stranded。只有“确定未进
        // append”的失败才允许下面的转发/等待重试。
        if (eAppendDisposition != ProposeAppendDisposition::kKnownNotAppended) {
            return std::nullopt;
        }
        // 已是 Leader 仍失败 => 多数派不可达，即时返回，不做无谓等待。
        if (m_raft->isLeader()) {
            return std::nullopt;
        }
        // 自动 Placement 转移与 CV45 激活绝不转发：前者携带发起时身份，后者的 fresh
        // voter+learner 探测只属于当前 Leader 的 HTTP 路径；换主后必须由新 Leader 重做，
        // 不能让降级节点的通用 Propose 把旧决定交给新 Leader。
        if (bAutoTransition || bAtomicActivation || bQcReadiness) {
            return std::nullopt;
        }
        // 已知 Leader 但不是自身：本节点是 Follower，把命令转发给 Leader
        // 提交（客户端只会连一个 endpoint，不能要求它自行发现 Leader）。
        const std::string strLeader = m_raft->leaderId();
        if (!strLeader.empty()) {
            if (m_upRpcTransport != nullptr) {
                const auto optForward = m_upRpcTransport->propose(strLeader, strVersioned);
                if (optForward.has_value()) {
                    return optForward->second;
                }
            }
            return std::nullopt;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(nStepMs));
    }
    return std::nullopt;
}

// 判断命令版本是否被投票成员多数派接受。
//
// - 同意门槛是投票成员多数派，不是全体成员：命令生效本就只需多数派复制并 apply，
// 全体确认比 Raft 提交门槛更严。
// - 一个永远无法参与的投票成员（证书被拒、长期下线、已废弃）会在门控处否决整个集群的
// 引导：离线 admin_queue 无限重试，/health/ready 永不返回 200。
//
// 计票规则（含本节点）：
// - 判定集合为全部投票成员；m_raft 为空时沿用配置的集群成员表。
// - 需要票数为 N/2 + 1，与 Raft quorum 相同。
// - 已上报且上报值不小于命令 cv 的成员计 1 票。
// - 未上报成员计 0 票：不按基线虚报，也不视为支持；旧二进制上报 0 同样计 0 票。
// - 凑不齐多数时仍然 fail-closed：拒绝提交，队列按既有短退避重试。
//
// 安全底线：apply 侧 fail-stop 独立存在。多数派计数即使误判，最坏结果是该节点 apply 到
// 不认识的 op 时立即 halt，而不是静默应用坏命令。成员与投票集不在这里改动。
//
// 基线命令（cv ≤ 1）短路放行：
// - 基线是定义上的下界，任何能参与 Raft 的二进制都支持全部 cv=1 业务 op，
// 无 cv 字段的存量日志也按基线处理。
// - 若对它也套用未上报计 0 票，3 节点集群在新 Leader 上任、peer 版本表尚未收敛的窗口里
// 连普通业务写入都会拿到 cluster_version_too_old，属可用性回归。
bool DistributedEngine::commandVersionAcceptedByPeers(
    uint64_t u64CommandVersion, bool bAllowAutoAbortAttestation) const {
    if (u64CommandVersion <= cmd::kCommandVersionBaseline) {
        return true;
    }
    std::vector<std::string> vVoters;
    if (m_raft != nullptr) {
        // 用已提交配置：active 配置可能已含一条尚未提交的成员变更，它用于复制该配置条目，
        // 但不能提前改变当前业务命令的能力门控集合。
        vVoters = m_raft->committedConf().m_vVoters;
    } else {
        vVoters = m_config.m_vClusterNodes;
    }
    // abort-only 证明：持久化 CV44 计划 + 已应用水位>=44 说明 begin 已在完整已提交成员集
    // 上通过 cv44 门控；changeMembership 又要求新成员上报 >= 当前水位。因此未知能力的已
    // 提交成员在本计划内可视为已证明支持 44。
    const bool bAutoAbortAttested =
        bAllowAutoAbortAttestation &&
        u64CommandVersion == cmd::kPlacementAutoCommandVersion && m_meta != nullptr &&
        m_meta->maxCommandVersion() >= cmd::kPlacementAutoCommandVersion &&
        [this]() {
            const Json jsState = placementState();
            return jsState.value("auto", false) &&
                   jsState.value("state", std::string()) == "PLANNING" &&
                   jsState.value("auto_plan_seq", 0ULL) != 0 &&
                   !jsState.value("auto_attempt_id", std::string()).empty();
        }();
    const std::vector<std::string> vCommittedVoters = vVoters;
    if (u64CommandVersion >= 5 && m_raft != nullptr) {
        // 未提交的成员变更已进入 active 配置以便复制，但仍不是业务命令的生效复制集合。
        // 能力门控只看已提交 learner；提交后的 learner 仍会被严格检查。
        const bool bIncludeLearners =
            u64CommandVersion != cmd::kUploadPartAtomicCommandVersion ||
            (m_meta != nullptr &&
             m_meta->maxCommandVersion() >= cmd::kUploadPartAtomicCommandVersion);
        if (bIncludeLearners) {
            const auto vLearners = m_raft->committedConf().m_vLearners;
            vVoters.insert(vVoters.end(), vLearners.begin(), vLearners.end());
        }
    }
    std::set<std::string> setMembers(vVoters.begin(), vVoters.end());
    setMembers.insert(m_config.m_strNodeId);
    std::set<std::string> setAbortVoters(vCommittedVoters.begin(), vCommittedVoters.end());
    setAbortVoters.insert(m_config.m_strNodeId);
    // 普通路径保持原口径：cv>=5 全员、cv2-4 多数派。abort 证明路径只要求投票成员多数派，
    // 但任何显式低版本成员（含 learner）都会让整条 abort 被拒。
    const size_t nVoters = bAutoAbortAttested ? setAbortVoters.size() : setMembers.size();
    const size_t nQuorum = bAutoAbortAttested
                               ? nVoters / 2 + 1
                               : (u64CommandVersion >= 5 ? nVoters : nVoters / 2 + 1);
    const bool bAtomicPartActivated = u64CommandVersion == 8 && m_meta != nullptr &&
                                      m_meta->maxCommandVersion() >= 8;
    const bool bSelectV2Attested =
        u64CommandVersion == cmd::kSelectWebProjectV2CommandVersion && m_meta != nullptr &&
        m_meta->maxCommandVersion() >= cmd::kSelectWebProjectV2CommandVersion;
    size_t nVotes = 0;
    bool bExplicitLowAbortVoter = false;
    {
        std::lock_guard<std::mutex> lkGuard(m_mtxPeerVersions);
        if (bAutoAbortAttested) {
            // 显式低报告：voter 或 learner 任一成员上报 <44 都拒绝，未知能力不拒绝。
            for (const std::string &strMember : setMembers) {
                uint64_t u64Version = 0;
                bool bKnown = false;
                if (strMember == m_config.m_strNodeId) {
                    u64Version = onCommandVersion();
                    bKnown = true;
                } else if (const auto iter = m_mapPeerCommandVersions.find(strMember);
                           iter != m_mapPeerCommandVersions.end()) {
                    u64Version = iter->second;
                    bKnown = true;
                }
                if (bKnown && u64Version < u64CommandVersion) {
                    bExplicitLowAbortVoter = true;
                    break;
                }
            }
        }
        const std::set<std::string> &setCounted =
            bAutoAbortAttested ? setAbortVoters : setMembers;
        for (const std::string &strMember : setCounted) {
            uint64_t u64VoterVersion = 0;
            bool bKnown = false;
            if (strMember == m_config.m_strNodeId) {
                u64VoterVersion = onCommandVersion();
                bKnown = true;
            } else if (const auto iter = m_mapPeerCommandVersions.find(strMember);
                       iter != m_mapPeerCommandVersions.end()) {
                u64VoterVersion = iter->second;
                bKnown = true;
            }
            if (!bKnown) {
                // 未知能力：仅当对应协议已由持久化水位证明在完整旧成员集上激活时计票。
                // abort 证明路径同样把未知能力视为已证明支持 44；显式低报告已在上面拒绝。
                if (bAtomicPartActivated || bSelectV2Attested || bAutoAbortAttested) {
                    ++nVotes;
                }
                continue;
            }
            if (u64VoterVersion >= u64CommandVersion) {
                ++nVotes;
            }
        }
    }
    if (bExplicitLowAbortVoter) {
        return false;
    }
    return nVotes >= nQuorum;
}

// 提交侧版本门控的对外判定，必要时刷新 peer 版本后重判。
//
// - 非 Leader 直接返回 true：领导变化由 propose 与转发路径处理，不伪装成版本业务拒绝。
// - 首判失败后刷新一次 peer 版本表：每个成员最多一次 Membership RPC，
// 不重试命令、不放宽票数。
bool DistributedEngine::commandVersionAcceptedForSubmission(
    uint64_t u64CommandVersion, bool bAllowAutoAbortAttestation) {
    // 领导变化由 Raft 的 propose/转发路径处理，不能伪装成确定性的版本业务拒绝。
    if (m_raft != nullptr && !m_raft->isLeader()) return true;
    if (commandVersionAcceptedByPeers(u64CommandVersion, bAllowAutoAbortAttestation)) {
        return true;
    }
    if (m_raft == nullptr) return false;
    // 每个成员最多一次 Membership RPC（各有常规 RPC 截止）；不重试命令、不放宽票数。
    refreshPeerCommandVersions();
    return !m_raft->isLeader() ||
           commandVersionAcceptedByPeers(u64CommandVersion, bAllowAutoAbortAttestation);
}

// ---- 共享提交预检（P2） ----

namespace {
// 在途成员配置预检的**休眠选择器**：只用来决定何时读取成员配置快照。
//
// - 它不是已支持或已登记的命令版本：`cmd::kCurrentCommandVersion` 与
//   `cmd::kLineageCommandVersion` 都仍是 11，正常编码侧不会把命令写成 13。
// - 启用 cv13 之前**没有正常生产者**，但手工构造的请求仍可能带该版本并命中此分支；
//   命中只表示会多读一次成员配置快照，不表示该版本被接受——版本门控照常裁决。
constexpr uint64_t kPredecessorPrecheckCommandVersion = 13;
// 在途成员配置拒绝时分给调用方的业务码。
constexpr char kPredecessorConfInFlightCode[] = "predecessor_conf_in_flight";
// 该拒绝的固定保守说明：不区分 pending 是否已确认提交，也不声称与 append 原子。
constexpr char kPredecessorConfInFlightMessage[] =
    "成员配置变更在途，拒绝新协议命令提交（保守处理，队列会重试）";
}  // namespace

// 共享提交预检：先看休眠选择器的在途成员配置，再走既有版本门控（各一次）。
//
// - 拒绝结果只保留 `ok/code/message/response` 四个既有字段，`response` 恒为空对象。
// - 版本门控文案由调用方按入口传入（静态存储期，legacy 路径不新建字符串）。
SubmissionPreflight DistributedEngine::submissionPreflight(
    uint64_t u64CommandVersion, const char *szLegacyVersionMessage,
    bool bAllowAutoAbortAttestation) {
    SubmissionPreflight preflight;
    // 1) 仅在休眠选择器命中且存在 Raft 时取样一次；不做判断、不 append、不改字段。
    //    只以快照自身的 m_bIsLeader 判定，避免"先判 Leader 再取样"的跨锁窗口。
    //
    // cv=14（主动学习）、cv=15（类型化结果）、cv=16（复采现行有效性复核）、
    // cv=17（采集任务与执行单）、cv=18（任务修订模型）、cv=19（计划来源/反馈）
    // 是**已启用**的新协议，同样要求"没有在途成员配置"：成员变更可能引入尚未上报
    // 能力的新成员，先放行会在该成员加入后才发现不认识新命令。12/13 仍保持休眠。
    // cv=26 是状态一致性评审整改族的固定复制边界（反馈接管新编码、Raft 锁定追加守卫等），
    // 同样在版本门控之前拒绝在途成员配置，避免边界命令落在能力未确认的新成员上。
    // cv=27 是 OpenAI 配置写入边界，要求全体已提交 voter+learner 明确支持后才提交。
    const bool bNeedsConfPrecheck = u64CommandVersion == kPredecessorPrecheckCommandVersion ||
                                    u64CommandVersion == cmd::kActiveLearningCommandVersion ||
                                    u64CommandVersion ==
                                        cmd::kActiveLearningTypedResultCommandVersion ||
                                    u64CommandVersion ==
                                        cmd::kActiveLearningRecollectionRecheckCommandVersion ||
                                    u64CommandVersion == cmd::kCollectionTaskCommandVersion ||
                                    u64CommandVersion == cmd::kCollectionTaskV2CommandVersion ||
                                    u64CommandVersion == cmd::kCollectionTaskPlanCommandVersion ||
                                    u64CommandVersion ==
                                        cmd::kCollectionTaskAttributionCommandVersion ||
                                    u64CommandVersion ==
                                        cmd::kCollectionTaskAttributionV2CommandVersion ||
                                    u64CommandVersion ==
                                        cmd::kCollectionTaskOrderReportCommandVersion ||
                                    u64CommandVersion ==
                                        cmd::kCollectionTaskCompletionCommandVersion ||
                                    u64CommandVersion ==
                                        cmd::kLineageMaintenanceCommandVersion ||
                                    u64CommandVersion ==
                                        cmd::kFeedbackReservationCommandVersion ||
                                    u64CommandVersion ==
                                        cmd::kStateConsistencyCommandVersion ||
                                    u64CommandVersion == cmd::kAiOpenAiCommandVersion ||
                                    u64CommandVersion == cmd::kAiControlCommandVersion ||
                                    u64CommandVersion ==
                                        cmd::kAiFrozenTaskCommandVersion ||
                                    u64CommandVersion ==
                                        cmd::kAiAnnotationProvenanceCommandVersion ||
                                    u64CommandVersion ==
                                        cmd::kAiAnnotationDraftCommandVersion ||
                                    u64CommandVersion ==
                                        cmd::kAiAnnotationSubmitCommandVersion ||
                                    u64CommandVersion ==
                                        cmd::kAiProductionCommandVersion ||
                                    u64CommandVersion ==
                                        cmd::kAiConfigMetadataCommandVersion ||
                                    u64CommandVersion ==
                                        cmd::kAiQcActivationCommandVersion ||
                                    u64CommandVersion ==
                                        cmd::kAiQcEpisodeCommandVersion ||
                                    u64CommandVersion ==
                                        cmd::kAiQcSyncEpisodeCommandVersion ||
                                    u64CommandVersion ==
                                        cmd::kAnnotationRebindPreviewCommandVersion ||
                                    // cv39：切换项目存在性复核。与 cv38 同属在途成员配置
                                    // 之前必须放行的协议边界，避免命令落在能力未确认的新成员上。
                                    u64CommandVersion ==
                                        cmd::kSelectWebProjectV2CommandVersion ||
                                    // cv40：训练冻结逐集来源唯一性（quality_workflow/snapshot-freeze）。
                                     u64CommandVersion ==
                                         cmd::kTrainingFreezeUniqueSourceCommandVersion ||
                                     u64CommandVersion == cmd::kActiveLearningProposalCommandVersion ||
                                     u64CommandVersion == cmd::kRecollectionSettlementCommandVersion ||
                                     u64CommandVersion ==
                                         cmd::kActiveLearningAnnotationProposalCommandVersion ||
                                     u64CommandVersion == cmd::kPlacementAutoCommandVersion ||
                                     // cv45：所有 CV45 命令（一次性激活与普通 producer）
                                     // 都在版本门控前拒绝在途成员配置；这是版本谓词，
                                     // 不是在说只有激活 op 经过此处。
                                     u64CommandVersion == cmd::kAtomicOutboxCommandVersion ||
                                     u64CommandVersion ==
                                         cmd::kRecollectionStrictCloseCommandVersion;
    if (bNeedsConfPrecheck && m_raft != nullptr) {
        const RaftNode::LineageAppendContext context = m_raft->lineageAppendContext();
        // 保守判据：只要存在在途配置索引就拒绝，不区分 pending 是否已确认提交。
        // 仅快照安装中或只有已生效/播种视图本身不构成在途配置，此时的 0 不被误读成在途。
        if (context.m_bIsLeader && context.m_u64ConfPendingIndex != 0) {
            preflight.m_eOutcome = SubmissionPreflightOutcome::kPredecessorConfInFlight;
            preflight.m_strRejection = dumpJson({{"ok", false},
                                                 {"code", kPredecessorConfInFlightCode},
                                                 {"message", kPredecessorConfInFlightMessage},
                                                 {"response", Json::object()}});
            return preflight;
        }
    }
    // 2) 既有版本门控恰调用一次，判据、票数与副作用均不变。
    if (!commandVersionAcceptedForSubmission(u64CommandVersion,
                                              bAllowAutoAbortAttestation)) {
        preflight.m_eOutcome = SubmissionPreflightOutcome::kVersionGateRejected;
        preflight.m_strRejection = dumpJson({{"ok", false},
                                             {"code", "cluster_version_too_old"},
                                             {"message", szLegacyVersionMessage},
                                             {"response", Json::object()}});
        return preflight;
    }
    // 3) 两者都未阻断才允许继续走到 append；这不表达业务成功。
    return preflight;
}

// 由拒绝结果得到队列重试类别（单次解析）。
//
// - 版本门控一项沿用既有"只认错误码"的口径（同 isClusterVersionRejection 的判据），
//   但在这里独立实现：不调用、也不扩大 isClusterVersionRejection（它仍服务登录失败等路径）。
// - 在途成员配置一项只认自己的错误码，与版本门控一样是"命令未进 Raft"的保守拒绝。
AdminQueueGateRetry classifyAdminQueueGateRetry(const std::string &strResult) {
    try {
        const Json js = parseJsonStrict(strResult, "commit result");
        if (!js.is_object()) {
            return AdminQueueGateRetry::kNone;
        }
        const std::string strCode = js.value("code", std::string());
        if (strCode == "cluster_version_too_old") {
            return AdminQueueGateRetry::kVersionGate;
        }
        if (strCode == kPredecessorConfInFlightCode) {
            return AdminQueueGateRetry::kPredecessorConfInFlight;
        }
        return AdminQueueGateRetry::kNone;
    } catch (const std::exception &) {
        return AdminQueueGateRetry::kNone;
    }
}

// 刷新 peer 命令版本表。
//
// - 维护线程周期调用；仅多节点且本节点为 Leader 时刷新。
// - 非 Leader 不发 RPC，也不保留旧表：降级为 Follower 后不参与提交门控。
void DistributedEngine::refreshPeerCommandVersions() {
    // 维护线程周期性调用：仅多节点且本节点为 Leader 时刷新。非 Leader 不发 RPC，
    // 也不保留旧表（降级为 Follower 后不参与提交门控）。
    if (m_upRpcTransport == nullptr || m_raft == nullptr || !m_raft->isLeader()) {
        return;
    }
    std::map<std::string, uint64_t> mapVersions;
    auto vPeers = m_raft->peers();
    const auto vLearners = m_raft->learners();
    vPeers.insert(vPeers.end(), vLearners.begin(), vLearners.end());
    for (const std::string &strPeer : vPeers) {
        if (strPeer == m_config.m_strNodeId) {
            continue;
        }
        const auto optVersion = m_upRpcTransport->membershipCommandVersion(strPeer);
        if (optVersion.has_value()) {
            mapVersions[strPeer] = *optVersion;
        }
    }
    std::lock_guard<std::mutex> lkGuard(m_mtxPeerVersions);
    // 整体替换：不可达或未上报的 peer 从表里消失，门控按 0 票处理，不按基线虚报支持。
    m_mapPeerCommandVersions = std::move(mapVersions);
}

// ---- 引导命令队列消费 ----

namespace {
// 队列单项提交失败后的退避上限（毫秒）：有上限的指数退避，避免极端场景无限增长。
constexpr int64_t kAdminQueueMaxBackoffMs = 30000;
// 每次消费轮最多处理的队列项数：按序提交但一轮有界，避免长时间占用 ticker。
constexpr int kAdminQueueBatch = 64;
// 提交侧版本门控拒绝后的固定短退避（毫秒）：这是启动瞬态（peer 版本上报约 1s 收敛），
// 用固定短退避而非指数退避，避免启动期几次拒绝就把退避推到 30s 上限、ready 门控误判。
constexpr int64_t kAdminQueueVersionGateRetryMs = 100;
// 解析成员变更命令的 voters/learners 绝对目标集合（两者都必须存在且是字符串数组）。
//
// - 供通用成员变更与替换式升票共用；只做形状校验，不改调用方顺序（Raft 比较按集合语义）。
// - 任一项非字符串或空串即失败，失败时两集合内容无意义，由调用方丢弃。
bool parseMembershipTargetSets(const Json &jsCommand, std::vector<std::string> &vVoters,
                               std::vector<std::string> &vLearners) {
    bool bShapeOk = jsCommand.contains("voters") && jsCommand.at("voters").is_array();
    if (bShapeOk) {
        for (const Json &item : jsCommand.at("voters")) {
            if (!item.is_string() || item.get<std::string>().empty()) {
                bShapeOk = false;
                break;
            }
            vVoters.push_back(item.get<std::string>());
        }
    }
    if (bShapeOk && jsCommand.contains("learners")) {
        if (!jsCommand.at("learners").is_array()) {
            bShapeOk = false;
        } else {
            for (const Json &item : jsCommand.at("learners")) {
                if (!item.is_string() || item.get<std::string>().empty()) {
                    bShapeOk = false;
                    break;
                }
                vLearners.push_back(item.get<std::string>());
            }
        }
    }
    return bShapeOk;
}

// 解析替换式升票的嵌套守卫字段 `replacement:{retired,target,expected_conf_index}`。
//
// - 严格形状：`retired`/`target` 必须是非空字符串且互不相同；`expected_conf_index` 必须是
//   精确的非负无符号整数（不接受浮点、负号、字符串或缺失）——与离线入队口径一致。
// - target 必须在目标 voters 内、不在 learners；retired 不得出现在任何目标集合内。
//   这几项由入队侧已经校验，这里再校验一次是防本地被篡改的条目把非法目标送去追加。
// - 任一不满足即视为 `membership_replace_invalid`（确定性失败），不推断成功、不追加。
bool parseMembershipReplacementGuard(const Json &jsCommand,
                                     const std::vector<std::string> &vVoters,
                                     const std::vector<std::string> &vLearners,
                                     RaftNode::MembershipReplacementGuard &guard) {
    if (!jsCommand.contains("replacement") || !jsCommand.at("replacement").is_object()) {
        return false;
    }
    const Json &jsReplacement = jsCommand.at("replacement");
    if (!jsReplacement.contains("retired") || !jsReplacement.at("retired").is_string() ||
        !jsReplacement.contains("target") || !jsReplacement.at("target").is_string()) {
        return false;
    }
    guard.m_strRetired = jsReplacement.at("retired").get<std::string>();
    guard.m_strTarget = jsReplacement.at("target").get<std::string>();
    if (guard.m_strRetired.empty() || guard.m_strTarget.empty() ||
        guard.m_strRetired == guard.m_strTarget) {
        return false;
    }
    // expected_conf_index 必须是精确非负整数：先无符号、再整数（拒绝负值）。
    if (!jsReplacement.contains("expected_conf_index") ||
        !jsReplacement.at("expected_conf_index").is_number_unsigned()) {
        return false;
    }
    guard.m_u64ExpectedConfIndex = jsReplacement.at("expected_conf_index").get<uint64_t>();
    // 目标集合语义：target 是本步新升票的 voter 且不是 learner；retired 已不在任何集合内。
    if (std::find(vVoters.begin(), vVoters.end(), guard.m_strTarget) == vVoters.end() ||
        std::find(vLearners.begin(), vLearners.end(), guard.m_strTarget) != vLearners.end() ||
        std::find(vVoters.begin(), vVoters.end(), guard.m_strRetired) != vVoters.end() ||
        std::find(vLearners.begin(), vLearners.end(), guard.m_strRetired) != vLearners.end()) {
        return false;
    }
    return true;
}

bool sameMemberSet(const std::vector<std::string> &vLeft,
                   const std::vector<std::string> &vRight) {
    std::set<std::string> setLeft(vLeft.begin(), vLeft.end());
    std::set<std::string> setRight(vRight.begin(), vRight.end());
    return setLeft.size() == vLeft.size() && setRight.size() == vRight.size() &&
           setLeft == setRight;
}

bool isTransientMembershipError(const std::string &strError) {
    return strError == "not_leader" ||
           strError == "raft_unavailable" ||
           strError == "cluster_version_too_old" ||
           strError == "membership_change_in_flight" ||
           strError == "membership_learner_not_caught_up";
}
}  // namespace

// 队列中是否还有待消费的条目。
//
// - 只读、常数开销：一次前缀定位。readiness 每次探测都会调用。
bool DistributedEngine::adminQueuePending() const {
    // 只读、常数开销：一次前缀定位。队列空是常态，本方法在 readiness 每次探测被调用。
    if (m_raft == nullptr) {
        return false;
    }
    return !m_raft->listAdminQueueEntries(1).empty();
}

// 消费一轮管理队列，测试可暂停。
void DistributedEngine::drainAdminQueue() {
    if (m_bTestPauseAdminQueueDrain.load()) {
        return;  // 测试钩子：暂停 ticker 消费，供测试确定性驱动
    }
    drainAdminQueueImpl();
}

// 管理队列的实际消费实现。
//
// - 仅在进程启动且能转发 Leader 时消费；快照安装 pending 期间暂停，此时 MetaState 可能
// 半恢复，apply 结果不可信。
// - 非 Leader 时 commit() 会转发给 Leader，因此 Follower 也可消费本节点队列；
// 队列项只存在于本节点。
// - 等待首轮选举时 leaderId 为空，直接返回，等下一轮。
void DistributedEngine::drainAdminQueueImpl() {
    if (m_raft == nullptr || m_meta == nullptr || !m_bRunning.load()) {
        return;
    }
    if (m_raft->snapshotInstallPending()) {
        return;  // 安装快照期间暂停消费
    }
    if (!m_raft->isLeader() && m_raft->leaderId().empty()) {
        return;  // 尚无 Leader：无法提交，等下一轮
    }
    const int64_t i64NowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                 std::chrono::steady_clock::now().time_since_epoch())
                                 .count();
    // 判定为确定性业务失败或无法解析后停止自动重试：不再提交、不再重放同一确定失败，
    // 也不越过该序号。
    // 恢复消费的唯一途径是把该条目移出队列：离线处置入口归档失败并原子删除条目与诊断后，
    // 这里以“队首是否仍是该序号”为判据自动恢复，无需重启。
    const uint64_t u64BlockedSeq = adminQueueBlockedSeq();
    if (u64BlockedSeq != 0) {
        const auto vHeadBlocked = m_raft->listAdminQueueEntries(1);
        if (!vHeadBlocked.empty() && vHeadBlocked.front().first == u64BlockedSeq) {
            return;
        }
        clearAdminQueueBlocked();
    }
    if (i64NowMs < m_i64AdminQueueBackoffUntilMs) {
        return;  // 退避中
    }
    const auto vEntries = m_raft->listAdminQueueEntries(kAdminQueueBatch);
    if (vEntries.empty()) {
        m_nAdminQueueFailStreak = 0;
        return;
    }
    // 队列长度用于诊断与指标；序号单调，首项即最老待办。
    Metrics::instance().setGauge("sp_admin_queue_pending", static_cast<int64_t>(vEntries.size()));
    bool bAnyFailure = false;
    bool bVersionGated = false;
    // 仅用于日志区分：两种预检拒绝走同一短退避与保留策略。
    bool bPredecessorConfInFlight = false;
    bool bHandoffAwaitingCommit = false;
    bool bBlockedNow = false;
    for (const auto &[u64Seq, strPayload] : vEntries) {
        // 条目本身必须先可判定：无法解析的条目不得提交。
        // 基线会把空 op 送进 apply 直接 fail-stop，而猜测语义会把垃圾当成功，因此就地阻断。
        Json jsCommand;
        bool bCommandParsed = false;
        try {
            jsCommand = parseJsonStrict(strPayload, "admin queue entry");
            bCommandParsed = jsCommand.is_object();
        } catch (const std::exception &) {
            bCommandParsed = false;
        }
        if (!bCommandParsed) {
            (void)blockAdminQueueEntry(
                u64Seq, Json::object(), "anomaly", "unparseable_entry",
                "队列条目不是 JSON 对象，无法判定命令语义（不推断成功）", Json::object(), 0);
            bBlockedNow = true;
            break;
        }
        // 重启恢复：已落盘的 blocked 与异常诊断优先于重新提交。
        // 进程重启不自动解除 blocked，也不重放已确认的确定失败。
        // 诊断缺失（上次落盘失败）时才重新提交，由失败缓存给出同一首个失败并重新落盘诊断。
        const auto optStatus = m_raft->getAdminQueueStatus(u64Seq);
        if (optStatus.has_value()) {
            Json jsStatus;
            bool bStatusParsed = false;
            try {
                jsStatus = parseJsonStrict(*optStatus, "admin queue status");
                bStatusParsed = jsStatus.is_object();
            } catch (const std::exception &) {
                bStatusParsed = false;
            }
            const std::string strState =
                bStatusParsed ? jsStatus.value("state", std::string()) : std::string();
            // 序号会复用（nextAdminQueueSeq 取现存最大加 1），因此还要确认诊断属于同一条命令。
            // 不是同一条则视为陈旧诊断，走正常提交并由结果重新裁决。
            const bool bSameOp =
                bStatusParsed && jsStatus.value("admin_op_id", std::string()) ==
                                     stringOrEmpty(jsCommand, "admin_op_id");
            if (bSameOp && (strState == "blocked" || strState == "anomaly")) {
                restoreAdminQueueBlocked(u64Seq, jsStatus);
                return;
            }
        }
        // 成员变更不是状态机命令，直接调到 Raft 配置层。
        // 入队项只在 committed 配置与目标一致后删除：入队成功不等于已生效。
        // 同一目标在途时保留并等待。
        //
        // 两个 op 走同一成员变更分支：`cluster_change_membership`（普通）与
        // `cluster_promote_replacement`（替换式升票，带嵌套 replacement 守卫）。专用 op 的
        // 存在意义是：旧队列消费者不认识它，必须显式失败而不是把它当普通 promote 静默执行；
        // 这里新二进制把它路由到**同一**成员分支，并把守卫透传给 Raft 做原子校验，绝不走
        // 通用 commit（那会以未知 op 进状态机）。
        const std::string strMembershipOp = jsCommand.value("op", std::string());
        const bool bReplacement = strMembershipOp == "cluster_promote_replacement";
        if (strMembershipOp == "cluster_change_membership" || bReplacement) {
            std::vector<std::string> vVoters;
            std::vector<std::string> vLearners;
            const bool bShapeOk = parseMembershipTargetSets(jsCommand, vVoters, vLearners);
            if (!bShapeOk || vVoters.empty()) {
                (void)blockAdminQueueEntry(u64Seq, jsCommand, "blocked",
                                            "membership_payload_invalid",
                                            "成员变更命令缺少/损坏 voters 或 learners",
                                            Json::object(), 0);
                bBlockedNow = true;
                break;
            }
            // 替换式升票的守卫形状：不合法的形状按确定性失败阻断，绝不走"已观测等价"的
            // 清理捷径（否则畸形条目可能被当作已完成而静默丢弃）。
            RaftNode::MembershipReplacementGuard guard;
            if (bReplacement && !parseMembershipReplacementGuard(jsCommand, vVoters, vLearners,
                                                                 guard)) {
                (void)blockAdminQueueEntry(u64Seq, jsCommand, "blocked",
                                            "membership_replace_invalid",
                                            "替换式成员变更的 replacement 守卫形状非法",
                                            Json::object(), 0);
                bBlockedNow = true;
                break;
            }
            bool bHasExpectedConfIndex = false;
            uint64_t u64ExpectedConfIndex = 0;
            if (!bReplacement && jsCommand.contains("expected_conf_index")) {
                if (!jsCommand.at("expected_conf_index").is_number_unsigned()) {
                    (void)blockAdminQueueEntry(u64Seq, jsCommand, "blocked",
                                               "membership_payload_invalid",
                                               "成员变更命令 expected_conf_index 非法",
                                               Json::object(), 0);
                    bBlockedNow = true;
                    break;
                }
                bHasExpectedConfIndex = true;
                u64ExpectedConfIndex = jsCommand.at("expected_conf_index").get<uint64_t>();
            }
            MembershipHandoffRequest req;
            req.m_strAdminOpId = stringOrEmpty(jsCommand, "admin_op_id");
            if (req.m_strAdminOpId.empty()) {
                req.m_strAdminOpId = "admin-seq-" + std::to_string(u64Seq);
            }
            req.m_strOp = strMembershipOp;
            req.m_vVoters = vVoters;
            req.m_vLearners = vLearners;
            if (bReplacement) {
                req.m_bHasReplacement = true;
                req.m_strReplacementRetired = guard.m_strRetired;
                req.m_strReplacementTarget = guard.m_strTarget;
                req.m_u64ReplacementExpectedConfIndex = guard.m_u64ExpectedConfIndex;
            } else if (bHasExpectedConfIndex) {
                req.m_bHasExpectedConfIndex = true;
                req.m_u64ExpectedConfIndex = u64ExpectedConfIndex;
            }
            const std::string strPayloadDigest = membershipHandoffPayloadDigest(req);
            const auto optExistingHandoff = m_raft->lookupMembershipHandoff(req.m_strAdminOpId);
            if (optExistingHandoff.has_value() &&
                optExistingHandoff->m_strPayloadDigest != strPayloadDigest) {
                (void)blockAdminQueueEntry(u64Seq, jsCommand, "blocked",
                                           "membership_handoff_conflict",
                                           "成员变更 admin_op_id 与历史载荷冲突",
                                           Json::object(), 0);
                bBlockedNow = true;
                break;
            }
            const RaftConfState committed = m_raft->committedConf();
            const bool bTargetSetsEqual =
                sameMemberSet(committed.m_vVoters, vVoters) &&
                sameMemberSet(committed.m_vLearners, vLearners);
            const bool bReplacementSatisfied =
                bReplacement &&
                committed.m_bSeeded &&
                committed.m_u64ConfIndex == committed.m_u64CommittedIndex &&
                committed.m_u64CommittedIndex > guard.m_u64ExpectedConfIndex &&
                bTargetSetsEqual &&
                std::find(committed.m_vVoters.begin(), committed.m_vVoters.end(),
                          guard.m_strRetired) == committed.m_vVoters.end() &&
                std::find(committed.m_vLearners.begin(), committed.m_vLearners.end(),
                          guard.m_strRetired) == committed.m_vLearners.end() &&
                std::find(committed.m_vVoters.begin(), committed.m_vVoters.end(),
                          guard.m_strTarget) != committed.m_vVoters.end();
            const bool bThisOpCommitted =
                optExistingHandoff.has_value() &&
                optExistingHandoff->m_u64AssignedConfIndex > 0 &&
                optExistingHandoff->m_u64AssignedConfIndex <= committed.m_u64CommittedIndex &&
                bTargetSetsEqual;
            const bool bExpectedMatchesCommitted =
                !bHasExpectedConfIndex ||
                (committed.m_bSeeded &&
                 committed.m_u64ConfIndex == committed.m_u64CommittedIndex &&
                 committed.m_u64CommittedIndex == u64ExpectedConfIndex);
            const bool bNonReplacementSatisfied =
                !bReplacement &&
                (bThisOpCommitted || (bTargetSetsEqual && bExpectedMatchesCommitted));
            if (bReplacement ? bReplacementSatisfied : bNonReplacementSatisfied) {
                if (!optExistingHandoff.has_value()) {
                    (void)m_raft->recordMembershipHandoff(req.m_strAdminOpId, strPayloadDigest,
                                                          committed.m_u64CommittedIndex);
                }
                if (!m_raft->removeAdminQueueEntryAndStatus(u64Seq)) {
                    bAnyFailure = true;
                    break;
                }
                m_u64AdminQueueLastDrainedSeq = u64Seq;
                m_nAdminQueueAttempts = 0;
                continue;
            }
            const auto fnTryHandoff = [&](const std::string &strLeader) {
                const auto optHandoff = m_upRpcTransport->handoffMembership(strLeader, req);
                if (!optHandoff.has_value()) {
                    bAnyFailure = true;
                    return;
                }
                if (optHandoff->m_bAccepted) {
                    // Leader 已接收并追加（或已提交）；等待已提交配置复制到本节点后在上面收敛删除。
                    bHandoffAwaitingCommit = true;
                    bAnyFailure = true;
                    return;
                }
                if (optHandoff->m_bRetryable) {
                    if (optHandoff->m_strErrorCode == "cluster_version_too_old") {
                        bVersionGated = true;
                    }
                    bAnyFailure = true;
                    return;
                }
                (void)blockAdminQueueEntry(
                    u64Seq, jsCommand, "blocked", optHandoff->m_strErrorCode,
                    "Leader 拒绝成员变更转交: " + optHandoff->m_strErrorCode,
                    Json::object(), 0);
                bBlockedNow = true;
            };
            // Follower 未维护 peer 命令版本表，不能先走本地 changeMembership 门控（会误判
            // cluster_version_too_old 而绕开 Leader 转交）。
            if (!m_raft->isLeader() && m_upRpcTransport != nullptr) {
                const std::string strLeader = m_raft->leaderId();
                if (strLeader.empty() || strLeader == m_config.m_strNodeId) {
                    bAnyFailure = true;
                } else {
                    fnTryHandoff(strLeader);
                }
                break;
            }
            const RaftNode::MembershipHandoffMeta handoffMeta{req.m_strAdminOpId, strPayloadDigest};
            std::string strMembershipError;
            const auto optIndex = changeMembership(
                vVoters, vLearners, strMembershipError,
                bReplacement ? &guard : nullptr,
                (!bReplacement && bHasExpectedConfIndex) ? &u64ExpectedConfIndex : nullptr,
                &handoffMeta);
            if (!optIndex.has_value()) {
                const std::string strLeader = m_raft->leaderId();
                if (strMembershipError == "not_leader" &&
                    !strLeader.empty() && strLeader != m_config.m_strNodeId &&
                    m_upRpcTransport != nullptr) {
                    fnTryHandoff(strLeader);
                    break;
                }
                // 保留并重试：包括 not_leader、raft_unavailable、cluster_version_too_old、
                // in_flight 与 learner 未追平，避免瞬态故障持久化为人工阻断。
                if (isTransientMembershipError(strMembershipError)) {
                    bAnyFailure = true;
                    break;
                }
                (void)blockAdminQueueEntry(u64Seq, jsCommand, "blocked", strMembershipError,
                                            "成员变更被拒绝: " + strMembershipError,
                                            Json::object(), 0);
                bBlockedNow = true;
                break;
            }
            // 已追加但未提交：保留队列项，等待 committed == 目标后收敛清理。
            bHandoffAwaitingCommit = true;
            bAnyFailure = true;
            break;
        }
        // 提交：commit() 含 cv 注入与提交侧门控；非 Leader 会转发给 Leader。
        if (m_u64AdminQueueAttemptSeq != u64Seq) {
            m_u64AdminQueueAttemptSeq = u64Seq;
            m_nAdminQueueAttempts = 0;
        }
        ++m_nAdminQueueAttempts;
        const auto optResult = commit(strPayload);
        if (!optResult.has_value()) {
            bAnyFailure = true;
            break;  // 未提交/多数派不可达：按序，前一项未提交就不处理后续
        }
        // 提交侧门控拒绝（cluster_version_too_old）：命令未进 Raft，混装窗口里还有节点
        // 未上报支持。
        // 共享预检的成员配置在途拒绝（predecessor_conf_in_flight）：同样未进 Raft。
        // 两者都是未提交，必须保留队列并重试：当成功删掉会永久丢失该管理操作。
        // 该条件是启动瞬态，Leader 当选后约 1 s 内 peer 版本表收敛，因此用短固定退避：
        // 指数退避会把上限推到 30 s，队列迟迟不清空，ready 门控误判超时。
        // 判据用本地分类器（单次解析）：不放宽 isClusterVersionRejection（它仍服务登录失败等路径）。
        const AdminQueueGateRetry eGateRetry = classifyAdminQueueGateRetry(*optResult);
        if (eGateRetry != AdminQueueGateRetry::kNone) {
            bAnyFailure = true;
            bVersionGated = true;
            bPredecessorConfInFlight = eGateRetry == AdminQueueGateRetry::kPredecessorConfInFlight;
            break;
        }
        const AdminQueueOutcome eOutcome = classifyAdminQueueOutcome(*optResult);
        if (eOutcome == AdminQueueOutcome::kSuccess) {
            // 确定性业务成功或命中成功缓存：同步删除队列项与本地诊断状态。
            // 删除落盘失败则保留原条目，下一轮重放；同键同指纹命中成功缓存，不二次施加。
            if (!m_raft->removeAdminQueueEntryAndStatus(u64Seq)) {
                bAnyFailure = true;
                break;
            }
            m_u64AdminQueueLastDrainedSeq = u64Seq;
            m_nAdminQueueAttempts = 0;
            continue;  // 删除成功后按序继续
        }
        if (eOutcome == AdminQueueOutcome::kTransientRetry) {
            // storage_failure：本节点未真正施加，Raft 不推进 lastApplied。
            // 既不是业务成功也不是确定性失败，保留并退避重试。
            bAnyFailure = true;
            break;
        }
        // 确定性业务失败（含命中失败缓存）或无法解析的响应：保留原条目、落盘 blocked 诊断、
        // 停止自动重试。提交成功不等于业务成功：ok=false 绝不能走删除路径。
        Json jsResult = Json::object();
        bool bResultParsed = false;
        try {
            jsResult = parseJsonStrict(*optResult, "admin queue commit result");
            bResultParsed = jsResult.is_object();
        } catch (const std::exception &) {
            bResultParsed = false;
        }
        const bool bDeterministic = eOutcome == AdminQueueOutcome::kBlocked && bResultParsed;
        // 诊断只保留失败码与白名单业务字段：不复制命令原文，不落原始结果正文。
        // 原命令可能带口令哈希等敏感字段，诊断族不得成为它们的旁路副本。
        const std::string strCode =
            bDeterministic ? jsResult.value("code", std::string("unknown")) : "unparseable_response";
        const std::string strMessage =
            bDeterministic ? stringOrEmpty(jsResult, "message")
                           : "提交结果不是可判定的 JSON 对象，无法确认业务结果（不推断成功）";
        const Json jsResponse = bDeterministic ? jsResult.value("response", Json::object())
                                               : Json::object();
        (void)blockAdminQueueEntry(u64Seq, jsCommand,
                                   bDeterministic ? "blocked" : "anomaly", strCode, strMessage,
                                   jsResponse, m_nAdminQueueAttempts);
        bBlockedNow = true;
        break;
    }
    if (bBlockedNow) {
        // blocked 与异常不是稍后重试的失败：不动退避与连续失败计数，否则指标会把已停止
        // 自动重试报成仍在重试。条目保留，readiness 由诊断门控。
        return;
    }
    if (bAnyFailure) {
        int64_t i64BackoffMs = 0;
        if (bVersionGated || bHandoffAwaitingCommit) {
            // 版本门控与成员变更转交等待提交均是短瞬态：固定短退避，不作指数放大与失败计数增长。
            i64BackoffMs = kAdminQueueVersionGateRetryMs;
            if (bVersionGated) {
                logWarn("engine.admin_queue_version_gated",
                        {{"node_id", m_config.m_strNodeId},
                         {"queue_len", static_cast<int64_t>(vEntries.size())},
                         {"oldest_seq", vEntries.front().first},
                         {"reason", bPredecessorConfInFlight ? "predecessor_conf_in_flight"
                                                            : "cluster_version_too_old"}});
            }
        } else {
            ++m_nAdminQueueFailStreak;
            // 有上限的指数退避：20ms * 2^(streak-1)，封顶 30s。
            int64_t i64Backoff = 20;
            for (int nShift = 1;
                 nShift < m_nAdminQueueFailStreak && i64Backoff < kAdminQueueMaxBackoffMs;
                 ++nShift) {
                i64Backoff *= 2;
            }
            i64BackoffMs = std::min(i64Backoff, kAdminQueueMaxBackoffMs);
            Metrics::instance().setGauge("sp_admin_queue_consecutive_failures",
                                         m_nAdminQueueFailStreak);
            logWarn("engine.admin_queue_drain_failed",
                    {{"node_id", m_config.m_strNodeId},
                     {"queue_len", static_cast<int64_t>(vEntries.size())},
                     {"fail_streak", m_nAdminQueueFailStreak},
                     {"oldest_seq", vEntries.front().first}});
        }
        m_i64AdminQueueBackoffUntilMs = i64NowMs + i64BackoffMs;
        return;
    }
    // 全部成功：清零失败计数与指标。
    m_nAdminQueueFailStreak = 0;
    m_nAdminQueueAttempts = 0;
    Metrics::instance().setGauge("sp_admin_queue_consecutive_failures", 0);
    if (m_raft->listAdminQueueEntries(1).empty()) {
        Metrics::instance().setGauge("sp_admin_queue_pending", 0);
    }
}

// 单条队列项消费结果的分类纯函数，四类判据只在这里定义。
//
// - 未提交（propose 超时、多数派不可达、Leader 未知）返回 kTransientRetry。
// - 响应不是 JSON 对象返回 kAnomaly：无法判定业务结果，绝不推断成功。
// - storage_failure 属于未确定提交，返回 kTransientRetry，不写 blocked 诊断。
// - ok 字段缺失或类型不符返回 kAnomaly。
// - ok=false 是确定性业务失败，与 ok=true 的删除路径严格分开。
AdminQueueOutcome classifyAdminQueueOutcome(const std::optional<std::string> &optResult) {
    // 未提交：commit 返回 nullopt。
    if (!optResult.has_value()) {
        return AdminQueueOutcome::kTransientRetry;
    }
    Json js;
    bool bParsed = false;
    try {
        js = parseJsonStrict(*optResult, "admin queue commit result");
        bParsed = js.is_object();
    } catch (const std::exception &) {
        bParsed = false;
    }
    if (!bParsed) {
        // 不是 JSON 对象：无法判定业务结果，绝不推断成功。
        // 基线按“非 JSON 即成功”处理，正是把提交成功当业务成功的另一种形态。
        return AdminQueueOutcome::kAnomaly;
    }
    // 落盘失败（storage_failure）：本节点未真正施加该命令，applyCommandChecked 抛异常，
    // Raft 也不推进 lastApplied。
    // 属于未确定提交：保留并退避重试，不写 blocked 诊断。
    if (js.value("storage_failure", false)) {
        return AdminQueueOutcome::kTransientRetry;
    }
    // ok 必须是布尔：缺失或类型不符时不得推断成功。
    const auto iterOk = js.find("ok");
    if (iterOk == js.end() || !iterOk->is_boolean()) {
        return AdminQueueOutcome::kAnomaly;
    }
    // ok=false 是确定性业务失败：同 ID 的失败不可变，目标后来修好也不能靠重试转成功。
    // 它绝不能与 ok=true 共用删除条目的路径，否则就是把提交成功当业务成功。
    return iterOk->get<bool>() ? AdminQueueOutcome::kSuccess : AdminQueueOutcome::kBlocked;
}

namespace {
// 装配在途计数的 RAII 作用域。
//
// - 装配是流式合并，内存上界是一个对象块加一个分片。
// - sp_upload_assembly_bytes 记录在途会话声明大小之和，是在途内存上界的口径，
// 不是进程 RSS；口径写在 docs/distributed-operations.md 的指标表里。
// - 用原子计数而非互斥锁：装配路径每写一块都会走到这里，锁会成为新的争用点。
class AssemblyGaugeScope {
public:
    AssemblyGaugeScope(std::atomic<int64_t> &nInflight, std::atomic<uint64_t> &u64Bytes,
                       uint64_t u64SessionBytes)
        : m_nInflight(nInflight), m_u64Bytes(u64Bytes), m_u64SessionBytes(u64SessionBytes) {
        m_nInflight.fetch_add(1);
        m_u64Bytes.fetch_add(m_u64SessionBytes);
        publish();
    }
    ~AssemblyGaugeScope() {
        m_nInflight.fetch_sub(1);
        m_u64Bytes.fetch_sub(m_u64SessionBytes);
        publish();
    }
    AssemblyGaugeScope(const AssemblyGaugeScope &) = delete;
    AssemblyGaugeScope &operator=(const AssemblyGaugeScope &) = delete;

private:
    void publish() const {
        Metrics::instance().setGauge("sp_upload_assembly_inflight", m_nInflight.load());
        Metrics::instance().setGauge("sp_upload_assembly_bytes",
                                     static_cast<int64_t>(m_u64Bytes.load()));
    }
    std::atomic<int64_t> &m_nInflight;
    std::atomic<uint64_t> &m_u64Bytes;
    uint64_t m_u64SessionBytes;
};

// 从命令的标识性字段按 op 白名单派生诊断目标。
//
// - 只取白名单字段，绝不 dump 整个命令对象：命令里带 password_hash 等敏感字段，
// 整体复制会让诊断族成为它们的旁路副本。
std::string adminQueueDiagnosticTarget(const Json &jsCommand) {
    const std::string strOp = stringOrEmpty(jsCommand, "op");
    const std::string strUserId = stringOrEmpty(jsCommand, "user_id");
    const std::string strProjectId = stringOrEmpty(jsCommand, "project_id");
    const std::string strDigest = stringOrEmpty(jsCommand, "digest");
    if (strOp == cmd::kAdminCreateWebUser || strOp == cmd::kSetWebUserDisabled ||
        strOp == cmd::kRevokeUserSessions) {
        return "user:" + strUserId;
    }
    if (strOp == cmd::kAdminSetWebUserProject || strOp == cmd::kRevokeUserProject) {
        return "user:" + strUserId + "/project:" + strProjectId;
    }
    if (strOp == cmd::kCreateProject || strOp == cmd::kRevokeAllTokens) {
        return "project:" + strProjectId;
    }
    if (strOp == cmd::kAdminPutToken || strOp == cmd::kRevokeToken) {
        // 摘要不是凭据正文（不可逆、且审计族同口径只记摘要）；明文从不进入命令。
        return "token:" + strDigest;
    }
    if (strOp == cmd::kAdminEnableSafeBlobGc || strOp == cmd::kAdminEnableChunkRefIndex ||
        strOp == cmd::kAdminEnableConversionCancelResolution ||
        strOp == cmd::kEnableAdminResultV1) {
        return "feature:" + strOp;
    }
    // 未知 op：只记 op 名，不带任何字段（宁可少记，也不复制未知语义的载荷）。
    return "op:" + strOp;
}

// 诊断里保留的"必要结果"字段白名单：业务标识与状态位，绝不含凭据/会话/口令字段。
Json adminQueueSafeResultFields(const Json &jsResponse) {
    static const std::set<std::string> kSetSafeKeys = {
        "project_id",       "user_id",         "digest",       "flag",
        "existed",          "already_revoked", "already_enabled", "disabled",
        "can_write",        "admin",           "backfill_complete", "revoked_at_ms",
        "activated_at_ms",  "prior_failures_recorded", "history_gap", "enabled",
        "project_name",     "username"};
    Json jsOut = Json::object();
    if (!jsResponse.is_object()) {
        return jsOut;
    }
    for (const auto &[strKey, jsValue] : jsResponse.items()) {
        if (kSetSafeKeys.count(strKey) != 0) {
            jsOut[strKey] = jsValue;
        }
    }
    return jsOut;
}

// 可读诊断串（readiness 输出）：含序号/动作/脱敏目标/失败码，长度有界。
std::string adminQueueDetailString(uint64_t u64Seq, const std::string &strState,
                                   const std::string &strCode, const std::string &strAction,
                                   const std::string &strTarget) {
    const std::string strKind = strState == "anomaly" ? "异常条目" : "失败条目";
    std::string strOut = "管理命令队列存在" + strKind + "：seq=" + std::to_string(u64Seq) +
                         " code=" + strCode + " action=" + strAction + " target=" + strTarget +
                         "；已停止自动重试，需人工处置后才能继续（后续条目不执行）";
    constexpr size_t kMaxDetailLen = 320;
    if (strOut.size() > kMaxDetailLen) {
        strOut.resize(kMaxDetailLen);
    }
    return strOut;
}
}  // namespace

bool DistributedEngine::blockAdminQueueEntry(uint64_t u64Seq, const Json &jsCommand,
                                             const std::string &strState,
                                             const std::string &strCode,
                                             const std::string &strMessage,
                                             const Json &jsResponse, int nAttempts) {
    const std::string strAction = stringOrEmpty(jsCommand, "op");
    const std::string strAdminOpId = stringOrEmpty(jsCommand, "admin_op_id");
    const std::string strTarget = adminQueueDiagnosticTarget(jsCommand);
    const int64_t i64NowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                 std::chrono::system_clock::now().time_since_epoch())
                                 .count();
    // 已存在同一条目的诊断时保留首见时刻（重启/重试后仍是同一次失败，不假装是新问题）。
    int64_t i64FirstSeenMs = i64NowMs;
    if (const auto optPrev = m_raft->getAdminQueueStatus(u64Seq); optPrev.has_value()) {
        try {
            const Json jsPrev = parseJsonStrict(*optPrev, "admin queue status");
            if (jsPrev.is_object() &&
                jsPrev.value("admin_op_id", std::string()) == strAdminOpId) {
                i64FirstSeenMs = jsPrev.value("first_seen_ms", i64NowMs);
            }
        } catch (const std::exception &) {
            // 旧诊断不可解析：按新诊断覆盖（保守方向：宁可重记时刻，也不保留坏值）。
        }
    }
    // 诊断载荷：序号/去重键/动作/脱敏目标/失败码/必要结果/尝试次数/时刻/节点。诊断由本节点
    // 消费器生成本机时钟（受信本地路径，不参与 Raft 复制、不进业务快照、不写 MetaState），
    // 因此读时钟不影响任何 apply 确定性约束。
    const Json jsDiagnostic = {
        {"format", 1},
        {"seq", u64Seq},
        {"admin_op_id", strAdminOpId},
        {"action", strAction},
        {"target", strTarget},
        {"state", strState},
        {"code", strCode},
        {"message", strMessage},
        {"response", adminQueueSafeResultFields(jsResponse)},
        {"attempts", nAttempts},
        {"first_seen_ms", i64FirstSeenMs},
        {"updated_at_ms", i64NowMs},
        {"node_id", m_config.m_strNodeId}};
    const bool bPersisted = m_raft->putAdminQueueStatus(u64Seq, dumpJson(jsDiagnostic));
    {
        // 内存快照必须无条件置位：诊断落盘失败时条目仍保留、消费仍停止、readiness 仍未就绪。
        // 诊断只是持久化证据，不是恢复消费的开关。
        std::lock_guard<std::mutex> lkGuard(m_mtxAdminQueueBlocked);
        m_u64AdminQueueBlockedSeq = u64Seq;
        m_strAdminQueueBlockedDetail =
            adminQueueDetailString(u64Seq, strState, strCode, strAction, strTarget);
    }
    Metrics::instance().setGauge("sp_admin_queue_blocked", 1);
    // 日志只记脱敏字段（序号/动作/目标/失败码），绝不记命令原文。
    logWarn("engine.admin_queue_blocked",
            {{"node_id", m_config.m_strNodeId},
             {"seq", u64Seq},
             {"state", strState},
             {"action", strAction},
             {"target", strTarget},
             {"code", strCode},
             {"diagnostic_persisted", bPersisted},
             {"attempts", nAttempts}});
    return bPersisted;
}

// 恢复队列条目的 blocked 诊断状态。
//
// - 只继承诊断口径，不解除阻断：进程重启后条目仍然 blocked。
// - attempts 一并恢复，重启不重置“这条命令试过几次”。
void DistributedEngine::restoreAdminQueueBlocked(uint64_t u64Seq, const Json &jsDiagnostic) {
    const std::string strState = jsDiagnostic.value("state", std::string("blocked"));
    const std::string strCode = jsDiagnostic.value("code", std::string("unknown"));
    const std::string strAction = jsDiagnostic.value("action", std::string());
    const std::string strTarget = jsDiagnostic.value("target", std::string());
    {
        std::lock_guard<std::mutex> lkGuard(m_mtxAdminQueueBlocked);
        m_u64AdminQueueBlockedSeq = u64Seq;
        m_strAdminQueueBlockedDetail =
            adminQueueDetailString(u64Seq, strState, strCode, strAction, strTarget);
    }
    Metrics::instance().setGauge("sp_admin_queue_blocked", 1);
    // 恢复 attempts 只是诊断口径的继承（重启不重置"这条命令试过几次"）。
    m_u64AdminQueueAttemptSeq = u64Seq;
    m_nAdminQueueAttempts = jsDiagnostic.value("attempts", 0);
}

// 清除队列阻断状态与对应指标。
void DistributedEngine::clearAdminQueueBlocked() {
    {
        std::lock_guard<std::mutex> lkGuard(m_mtxAdminQueueBlocked);
        m_u64AdminQueueBlockedSeq = 0;
        m_strAdminQueueBlockedDetail.clear();
    }
    Metrics::instance().setGauge("sp_admin_queue_blocked", 0);
}

// 当前的阻断序号，0 表示没有阻断。
uint64_t DistributedEngine::adminQueueBlockedSeq() const {
    std::lock_guard<std::mutex> lkGuard(m_mtxAdminQueueBlocked);
    return m_u64AdminQueueBlockedSeq;
}

// 阻断诊断文本，供 readiness 与运维查询。
//
// - 没有阻断时返回 nullopt。
std::optional<std::string> DistributedEngine::adminQueueBlockedDetail() const {
    std::lock_guard<std::mutex> lkGuard(m_mtxAdminQueueBlocked);
    if (m_u64AdminQueueBlockedSeq == 0) {
        return std::nullopt;
    }
    return m_strAdminQueueBlockedDetail;
}


// 判断提交结果是否算成功，只用于维护路径。
//
// - 未提交返回 false。
// - 结果不是 JSON 时按成功处理：旧式命令结果不带 ok 字段。
// - 结果带 ok 字段时以该布尔为准。
bool DistributedEngine::commitSucceeded(const std::optional<std::string> &optResult) {
    if (!optResult.has_value()) {
        return false;
    }
    Json js;
    try {
        js = parseJsonStrict(*optResult, "commit result");
    } catch (const std::exception &) {
        return true;  // 非 JSON（旧式命令结果）按成功处理
    }
    if (js.is_object() && js.contains("ok")) {
        return js.value("ok", false);
    }
    return true;
}

// 序列化上传会话状态。
//
// - 字段名是跨版本契约，只增不改。
// - 装配所有权字段缺失时解码成 0，表示 epoch=0 与时间未知；未知期限不会被当作无限续期。
std::string DistributedEngine::packUploadState(const UploadState &state) const {
    Json jsParts = Json::array();
    for (const UploadPartRecord &part : state.m_vParts) {
        jsParts.push_back({{"number", part.m_nNumber},
                           {"size", part.m_u64Size},
                           {"sha256", part.m_strSha256}});
    }
    return dumpJson({{"upload_id", state.m_strUploadId},
                     {"blob_id", state.m_strBlobId},
                     {"project_id", state.m_strProjectId},
                     {"size", state.m_u64Size},
                     {"sha256", state.m_strSha256},
                     {"part_size", state.m_u64PartSize},
                     {"state", state.m_strState},
                     {"expires_at", state.m_strExpiresAt},
                     {"parts", jsParts},
                     // 装配起点与发起节点：旧快照或旧会话缺这两个字段时解码成 0 与空串，
                     // 视为未装配。
                     {"assembling_started_ms", state.m_i64AssemblingStartedMs},
                     {"assembler_node_id", state.m_strAssemblerNodeId},
                     // 装配所有权：旧快照或旧会话缺这些字段时解码成 0 与空串，即 epoch=0 与
                     // 时间未知。未知期限不会被当作无限续期，接管被拒绝并要求显式迁移命令
                     // 补齐可证明的字段。
                     {"assembly_epoch", state.m_u64AssemblyEpoch},
                     {"assembly_lease_expires_ms", state.m_i64AssemblyLeaseExpiresMs},
                     {"assembly_deadline_ms", state.m_i64AssemblyDeadlineMs},
                     {"assembly_owner", state.m_strAssemblyOwner},
                     {"expire_reason", state.m_strExpireReason},
                     // 展示用元数据：文件名、创建与完成时刻、上传者身份；旧记录缺失时为空。
                     {"filename", state.m_strFilename},
                     {"created_at", state.m_strCreatedAt},
                     {"uploaded_by_id", state.m_strUploadedById},
                     {"uploaded_by_name", state.m_strUploadedByName},
                     {"completed_at", state.m_strCompletedAt}});
}

UploadState DistributedEngine::unpackUploadState(const std::string &strJson) const {
    UploadState state;
    Json js;
    try {
        js = parseJsonStrict(strJson, "UploadState");
    } catch (const std::exception &) {
        return state;
    }
    state.m_strUploadId = stringOrEmpty(js, "upload_id");
    state.m_strBlobId = stringOrEmpty(js, "blob_id");
    state.m_strProjectId = stringOrEmpty(js, "project_id");
    state.m_u64Size = js.value("size", 0ULL);
    state.m_strSha256 = stringOrEmpty(js, "sha256");
    state.m_u64PartSize = js.value("part_size", 0ULL);
    state.m_strState = stringOrEmpty(js, "state");
    state.m_strExpiresAt = stringOrEmpty(js, "expires_at");
    // 缺失字段（旧快照或升级前写入的会话）按未装配处理：0 表示装配起点未知。
    state.m_i64AssemblingStartedMs = js.value("assembling_started_ms", int64_t{0});
    state.m_strAssemblerNodeId = stringOrEmpty(js, "assembler_node_id");
    // 装配所有权字段缺失或类型不符时回落到 0，绝不臆造成“刚刚开始”。
    state.m_u64AssemblyEpoch = js.value("assembly_epoch", uint64_t{0});
    state.m_i64AssemblyLeaseExpiresMs = js.value("assembly_lease_expires_ms", int64_t{0});
    state.m_i64AssemblyDeadlineMs = js.value("assembly_deadline_ms", int64_t{0});
    state.m_strAssemblyOwner = stringOrEmpty(js, "assembly_owner");
    state.m_strExpireReason = stringOrEmpty(js, "expire_reason");
    // 展示用元数据：旧快照或旧会话缺失时为空，列表按无文件名、无创建时刻处理。
    state.m_strFilename = stringOrEmpty(js, "filename");
    state.m_strCreatedAt = stringOrEmpty(js, "created_at");
    state.m_strUploadedById = stringOrEmpty(js, "uploaded_by_id");
    state.m_strUploadedByName = stringOrEmpty(js, "uploaded_by_name");
    state.m_strCompletedAt = stringOrEmpty(js, "completed_at");
    if (js.contains("parts") && js["parts"].is_array()) {
        for (const auto &jsPart : js["parts"]) {
            UploadPartRecord part;
            part.m_nNumber = jsPart.value("number", 0);
            part.m_u64Size = jsPart.value("size", 0ULL);
            part.m_strSha256 = stringOrEmpty(jsPart, "sha256");
            state.m_vParts.push_back(part);
        }
    }
    return state;
}

UploadState DistributedEngine::loadUploadState(const std::string &strProjectId,
                                                const std::string &strUploadId) const {
    const auto optRaw = m_meta->getUploadSession(strProjectId, strUploadId);
    if (!optRaw.has_value()) {
        return UploadState();
    }
    return unpackUploadState(*optRaw);
}

bool DistributedEngine::persistUploadState(const UploadState &state) {
    // 持久化走字段级合并命令，不整份覆盖会话 JSON。
    // - 只更新允许变化的元数据：到期时间、装配起点与发起节点、摘要。
    // - 状态字段一律忽略，状态流转只由专用条件命令推进：begin_assemble、complete_upload、
    // expire_upload 与 put_upload_part。
    // - 整份覆盖会把已提交的 EXPIRED 改回 COMPLETE，并覆盖并发写入的新分片进度。
    // - 保留本函数只用于会话元数据更新这一合法用途。
    Json jsFields = {{"expires_at", state.m_strExpiresAt},
                     {"sha256", state.m_strSha256}};
    // 装配起点只在调用方显式给出（>0）时才合并，避免用 0 抹掉已记录的值。
    if (state.m_i64AssemblingStartedMs > 0) {
        jsFields["assembling_started_ms"] = state.m_i64AssemblingStartedMs;
    }
    if (!state.m_strAssemblerNodeId.empty()) {
        jsFields["assembler_node_id"] = state.m_strAssemblerNodeId;
    }
    const auto optResult = commit(cmd::encodeMergeUploadSession(
        state.m_strUploadId, state.m_strProjectId, dumpJson(jsFields)));
    if (!optResult.has_value()) {
        return false;
    }
    try {
        return parseJsonStrict(*optResult, "merge_upload_session 结果").value("ok", false);
    } catch (const std::exception &) {
        return true;  // 非 JSON（旧式结果）按成功处理
    }
}

// 跨节点读块：先读本地，再按该块所属 PG 的副本列表回退。
//
// - 每 PG 固定三副本，只有这些节点可能持有该块；节点集合变大后不得向非副本节点索取。
// - 块记录缺失时不做远端回退（fail-closed）：对象可见性由元数据决定，没有记录就无从判定
// 该去哪几个副本读。
// - offset 为 0 且请求覆盖整块时额外核对摘要：乱序内容或损坏副本不得当作有效数据返回。
// - 返回分类结果：真损坏报 422；这次读不到（不可达、未就绪、IO 错误且无完整副本）报
// 可重试的 503。
DistributedEngine::ChunkReadStatus DistributedEngine::readChunkAnywhereClassified(
    const std::string &strChunkId, uint64_t u64Offset, uint64_t u64Length,
    std::string &strOut) const {
    const bool bWholeRead = (u64Offset == 0);
    // 分别记录“声明长度内容但摘要不符”（真损坏）与“存在读不到的目标”（可能有可补救副本）。
    // 只在确有损坏且无未决不可达副本时才判 corrupt。
    bool bSawCorrupt = false;
    bool bSawUnreachable = false;
    if (m_store != nullptr && m_store->readChunk(strChunkId, u64Offset, u64Length, strOut).m_bOk) {
        if (!bWholeRead || sha256Hex(strOut) == strChunkId) {
            return ChunkReadStatus::kOk;
        }
        // 本地副本读出了声明长度内容但摘要不符：真损坏，隔离后尝试其它副本。
        bSawCorrupt = true;
        m_store->quarantineChunk(strChunkId);
        Metrics::instance().increment("sp_chunks_scrub_corrupt_total");
        // 摘要不符是 Blob 级完整性问题：巡检告警依赖该计数。
        Metrics::instance().increment("sp_blobs_inconsistent_total");
        logWarn("engine.chunk_corrupt_local",
                {{"chunk_id", strChunkId}, {"node", m_config.m_strNodeId}});
    } else if (m_store != nullptr && !m_store->hasChunk(strChunkId)) {
        // 本地没有这份副本：不是损坏证据，只是本节点不持有（可能由远端提供）。
        bSawUnreachable = true;
    } else if (m_store != nullptr) {
        // 存在但读失败（IO 错误/长度不符）：瞬时/本地故障，不判损坏，可能有可补救副本。
        bSawUnreachable = true;
    }
    if (m_fnTestRemoteRead == nullptr && (m_upRpcTransport == nullptr || m_placement == nullptr)) {
        // 无远端可用：有损坏证据即判损坏，否则按不可达（可重试）。
        return bSawCorrupt ? ChunkReadStatus::kCorrupt : ChunkReadStatus::kUnavailable;
    }
    const auto optChunk = m_meta->getChunk(strChunkId);
    if (!optChunk.has_value()) {
        return bSawCorrupt ? ChunkReadStatus::kCorrupt : ChunkReadStatus::kUnavailable;
    }
    for (const std::string &strNode : optChunk->m_vReplicaNodes) {
        if (strNode == m_config.m_strNodeId) {
            continue;
        }
        const auto optRemote =
            m_fnTestRemoteRead != nullptr
                ? m_fnTestRemoteRead(strNode, strChunkId, u64Offset, u64Length)
                : m_upRpcTransport->readChunk(strNode, strChunkId, u64Offset, u64Length);
        if (!optRemote.has_value()) {
            bSawUnreachable = true;  // 连接失败/超时/对端未持有：可能可补救
            continue;
        }
        if (optRemote->size() != u64Length) {
            bSawUnreachable = true;  // 长度不符：视为该副本未就绪，不判损坏
            continue;
        }
        if (bWholeRead && sha256Hex(*optRemote) != strChunkId) {
            // 该副本已读出声明长度内容但摘要不符：与本地一样是损坏证据，继续试别的副本。
            bSawCorrupt = true;
            continue;
        }
        strOut = *optRemote;
        Metrics::instance().increment("sp_blobs_replica_fallback_total");
        return ChunkReadStatus::kOk;
    }
    // 没有可用完整副本：只有确有损坏且没有未决不可达副本时才判真损坏。
    // 只要还有不可达副本可能补救，就报可重试的 503，不谎报数据损坏。
    if (bSawCorrupt && !bSawUnreachable) {
        return ChunkReadStatus::kCorrupt;
    }
    return ChunkReadStatus::kUnavailable;
}

// 写对象：分块、主副本落盘、复制、2 durable、Raft 提交。
EngineResult DistributedEngine::writeObjectChunks(const std::string &strProjectId,
                                                  const std::string &strObjectId,
                                                  const std::string &strSha256,
                                                  const std::string &strData) {
    const uint64_t u64Size = strData.size();
    const uint64_t u64ChunkCount =
        u64Size == 0 ? 0 : (u64Size + kChunkSize - 1) / kChunkSize;
    // 对象正文已在内存里，因此可以先把全部块的代际一次性分配，一条 Raft 命令摊薄往返。
    // 代际必须在写文件之前确定：它随 ReplicateChunk 交给副本并与文件绑定，
    // 删除时才能拒绝旧代际删除新副本。
    std::vector<std::string> vChunkIds;
    vChunkIds.reserve(static_cast<size_t>(u64ChunkCount));
    for (uint64_t u64Index = 0; u64Index < u64ChunkCount; ++u64Index) {
        const uint64_t u64Offset = u64Index * kChunkSize;
        const uint64_t u64Length = std::min<uint64_t>(kChunkSize, u64Size - u64Offset);
        vChunkIds.push_back(sha256Hex(strData.substr(static_cast<size_t>(u64Offset),
                                                     static_cast<size_t>(u64Length))));
    }
    const auto optGenerations = allocChunkGenerations(vChunkIds);
    if (!optGenerations.has_value()) {
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", "块代际分配未提交，写入未达多数派"}}}}};
    }
    std::vector<ChunkRef> vChunks;
    vChunks.reserve(static_cast<size_t>(u64ChunkCount));
    for (uint64_t u64Index = 0; u64Index < u64ChunkCount; ++u64Index) {
        const uint64_t u64Offset = u64Index * kChunkSize;
        const uint64_t u64Length = std::min<uint64_t>(kChunkSize, u64Size - u64Offset);
        const std::string strChunkData = strData.substr(static_cast<size_t>(u64Offset),
                                                        static_cast<size_t>(u64Length));
        const std::string strChunkId = vChunkIds[static_cast<size_t>(u64Index)];
        const auto iterGeneration = optGenerations->find(strChunkId);
        if (iterGeneration == optGenerations->end()) {
            return {503, {{"error", {{"code", "database_unavailable"},
                                     {"message", "块代际未分配，写入未达多数派"}}}}};
        }
        const uint32_t u32PgId = m_placement->pgForObject(strObjectId);
        const std::vector<std::string> vReplicas =
            m_placement->groupForPg(u32PgId).m_vReplicaNodes;
        // 单块写入（分配/复核/落盘/复制/提交 + 预约冲突重试）走共用 helper。
        ChunkWriteRequest writeRequest;
        writeRequest.m_strObjectId = strObjectId;
        writeRequest.m_u32Index = static_cast<uint32_t>(u64Index);
        writeRequest.m_strChunkId = strChunkId;
        writeRequest.m_pData = strChunkData.data();
        writeRequest.m_u64Length = u64Length;
        writeRequest.m_u32PgId = u32PgId;
        writeRequest.m_vReplicas = vReplicas;
        writeRequest.m_u64Reservation = iterGeneration->second;  // 批量预先分配的值
        const ChunkWriteResult writeResult = writeChunkWithReservationRetry(writeRequest);
        if (writeResult.m_eOutcome == ChunkWriteOutcome::kStorageError) {
            return {500, {{"error", {{"code", "internal_error"},
                                     {"message", "块落盘失败: " + writeResult.m_strError}}}}};
        }
        // 容量不足：本地或副本写门槛未达且原因确为容量 → 507，
        // 客户端应等待容量恢复而非盲目重试。
        if (writeResult.m_eOutcome == ChunkWriteOutcome::kInsufficientStorage) {
            return {507, {{"error", {{"code", "insufficient_storage"},
                                     {"message", "容量不足，写入被拒绝"}}}}};
        }
        // 预约代际与状态机下界持续冲突（并发 alloc 交错）——可区分的错误码，便于客户端
        // 明确重试，而不是笼统的"未达多数派"。
        if (writeResult.m_eOutcome == ChunkWriteOutcome::kGenerationStale) {
            return {503, {{"error", {{"code", "chunk_generation_conflict"},
                                     {"message", "块代际预约持续冲突，请重试"}}}}};
        }
        if (writeResult.m_eOutcome != ChunkWriteOutcome::kOk) {
            // 未达多数派/副本持久化不足：不得继续推进对象可见性，否则会出现"对象已提交
            // 但块记录缺失"，修复巡检与删除 GC 都会漏掉这块数据。
            return {503, {{"error", {{"code", "database_unavailable"},
                                     {"message", "块元数据未提交，写入未达多数派"}}}}};
        }
        vChunks.push_back({static_cast<uint32_t>(u64Index), strChunkId, u64Length});
    }
    // 对象提交：全部块完成后提交 COMMITTED。
    ObjectRecord record;
    record.m_strObjectId = strObjectId;
    record.m_strTenant = strProjectId;
    record.m_u64Size = u64Size;
    record.m_u32ChunkCount = static_cast<uint32_t>(u64ChunkCount);
    record.m_u64Version = 1;
    record.m_strSha256 = strSha256;
    record.m_vChunks = vChunks;
    record.i64CreatedAtMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                               std::chrono::system_clock::now().time_since_epoch())
                               .count();
    const auto optResult = commit(cmd::encodePutObject(record));
    if (!commitSucceeded(optResult)) {
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", "元数据未提交，写入未达多数派"}}}}};
    }
    return {200, {{"object_id", strObjectId}, {"size", u64Size}, {"sha256", strSha256}}};
}

// 流式装配上传对象：按分片顺序把字节填入固定大小的对象块，逐块落盘、复制与提交，
// 同时增量计算整文件 SHA-256。
//
// - 内存上界是一个对象块加一个分片。
// - 每次块提交都携带装配所有权，租约失效即中止。
EngineResult DistributedEngine::assembleUploadToObject(const std::string &strProjectId,
                                                       const UploadState &state, uint64_t u64Epoch,
                                                       const std::string &strOwner) {
    // 在途量从函数入口计入，所有返回与异常路径由析构结算。
    AssemblyGaugeScope assemblyGauge(m_nAssemblyInflight, m_u64AssemblyBytes, state.m_u64Size);
    // 复制边界之后（resumable_upload_assembly 启用），装配期间每次块提交都携带装配身份
    // （put_chunk_v3），并在块之间按节奏续期租约。
    // - 续期失败立即停手。
    // - 提交结果未知不等于所有权已失效，必须与确定的代次、租约、终态拒绝区分。
    const bool bAssembly = resumableUploadAssemblyEnabled();
    int64_t i64LastRenewMs = epochMsNow();
    std::vector<UploadPartRecord> vParts = state.m_vParts;
    std::sort(vParts.begin(), vParts.end(),
              [](const UploadPartRecord &left, const UploadPartRecord &right) {
                  return left.m_nNumber < right.m_nNumber;
              });
    const uint32_t u32PgId = m_placement->pgForObject(state.m_strBlobId);
    const std::vector<std::string> vReplicas =
        m_placement->groupForPg(u32PgId).m_vReplicaNodes;

    Sha256 hashWhole;
    std::vector<ChunkRef> vChunks;
    // 装配拒绝码（epoch 不匹配、租约失效、期限已到）：用局部变量，避免并发完成两次装配时
    // 互相覆盖。空串表示不是装配拒绝。
    std::string strEmitRejectCode;
    std::string strAssemble;
    strAssemble.reserve(static_cast<size_t>(kChunkSize));
    uint64_t u64Total = 0;
    uint32_t u32ChunkIndex = 0;

    auto emitChunk = [&]() -> ChunkWriteOutcome {
        if (strAssemble.empty()) {
            return ChunkWriteOutcome::kOk;
        }
        const std::string strChunkId = sha256Hex(strAssemble);
        const uint64_t u64Length = strAssemble.size();
        // 流式装配时块内容按分片到达，无法像整块上传那样一次批量分配：
        // 逐块提前分配委托给共用 helper，内部含分配、复核、落盘、复制、提交与冲突重试。
        ChunkWriteRequest writeRequest;
        writeRequest.m_strObjectId = state.m_strBlobId;
        writeRequest.m_u32Index = u32ChunkIndex;
        writeRequest.m_strChunkId = strChunkId;
        writeRequest.m_pData = strAssemble.data();
        writeRequest.m_u64Length = u64Length;
        writeRequest.m_u32PgId = u32PgId;
        writeRequest.m_vReplicas = vReplicas;
        // 逐块提交时同时登记 object/<blob_id>/chunk/<index> 引用记录，与 put_chunk 在同一次
        // apply 内落盘。
        // 这样 GC 在会话 ASSEMBLING 期间把已提交的装配块算作引用，装配超过 GC 宽限也不会被
        // reclaimOrphans 误删。
        writeRequest.m_strChunkRefObjectId = state.m_strBlobId;
        writeRequest.m_nChunkRefIndex = static_cast<int>(u32ChunkIndex);
        // 装配身份只在复制边界之后带上：apply 据此要求会话仍为 ASSEMBLING、epoch 匹配、
        // 期限与租约未过。迟到的旧装配者在块登记这一步就被挡住。
        if (bAssembly) {
            writeRequest.m_strAssemblyProjectId = state.m_strProjectId;
            writeRequest.m_strAssemblyUploadId = state.m_strUploadId;
            writeRequest.m_u64AssemblyEpoch = u64Epoch;
            writeRequest.m_i64AssemblyNowMs = epochMsNow();
        }
        // m_u64Reservation 为 0：由 helper 逐块现分配，这是本路径的既有语义。
        const ChunkWriteResult writeResult = writeChunkWithReservationRetry(writeRequest);
        if (writeResult.m_eOutcome != ChunkWriteOutcome::kOk) {
            strEmitRejectCode = writeResult.m_strRejectCode;  // 供 makeEmitFailure 映射 409/410
            return writeResult.m_eOutcome;
        }
        vChunks.push_back({u32ChunkIndex, strChunkId, u64Length});
        ++u32ChunkIndex;
        strAssemble.clear();
        // 故障注入点（仅 build-fp）：部分装配块已提交、对象尚未提交。
        // 只在第一块之后命中，使“部分”的语义确定，而不是任意位置上的一半。
        if (u32ChunkIndex == 1) {
            failpoint("upload_assembly_after_partial_chunks");
        }
        // 每块之后按节奏续期：把续期失败落在块边界上，避免装配跑到一半才发现所有权已被接管。
        if (bAssembly &&
            !renewAssemblyIfDue(strProjectId, state, u64Epoch, strOwner, i64LastRenewMs,
                                /*bForce=*/false, &strEmitRejectCode)) {
            return ChunkWriteOutcome::kAssemblyRejected;
        }
        return ChunkWriteOutcome::kOk;
    };

    // 把 emitChunk 的结果映射为 HTTP 结果：代次冲突用可区分错误码，容量不足用 507，
    // 其余按“未达多数派”处理，与既有行为一致。
    const auto makeEmitFailure = [&strEmitRejectCode, this](ChunkWriteOutcome eOutcome) -> EngineResult {
        if (eOutcome == ChunkWriteOutcome::kAssemblyRejected) {
            // 按实际拒绝码分类；未知续租结果是 503，真实业务拒绝不得转为可重试错误。
            return assemblyRejectionResult(strEmitRejectCode, "装配提交或续期失败，本次装配中止");
        }
        if (eOutcome == ChunkWriteOutcome::kGenerationStale) {
            return {503, {{"error", {{"code", "chunk_generation_conflict"},
                                     {"message", "块代际预约持续冲突，请重试"}}}}};
        }
        if (eOutcome == ChunkWriteOutcome::kInsufficientStorage) {
            return {507, {{"error", {{"code", "insufficient_storage"},
                                     {"message", "容量不足，写入被拒绝"}}}}};
        }
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", "对象块持久化不足，写入未达多数派"}}}}};
    };

    for (const UploadPartRecord &part : vParts) {
        std::string strPartData;
        // 分片读取按分类结果映射 HTTP：真损坏（已取得声明长度内容但摘要不符，且无未决
        // 不可达副本）返回 422 checksum_mismatch。
        // 副本不可达、未就绪或 IO 错误改写为可重试的 503，不再一律报校验失败。
        const ChunkReadStatus eRead =
            readChunkAnywhereClassified(part.m_strSha256, 0, part.m_u64Size, strPartData);
        if (eRead == ChunkReadStatus::kCorrupt) {
            return {422, {{"error", {{"code", "checksum_mismatch"},
                                     {"message", "整文件校验失败，已记录分片不可替换"}}}}};
        }
        if (eRead != ChunkReadStatus::kOk) {
            return {503, {{"error", {{"code", "service_unavailable"},
                                     {"message", "分片副本暂不可读，请重试"}}}}};
        }
        hashWhole.update(strPartData);
        uint64_t u64Offset = 0;
        while (u64Offset < strPartData.size()) {
            const size_t nTake = static_cast<size_t>(
                std::min<uint64_t>(kChunkSize - strAssemble.size(),
                                   strPartData.size() - u64Offset));
            strAssemble.append(strPartData, static_cast<size_t>(u64Offset), nTake);
            u64Offset += nTake;
            u64Total += nTake;
            if (strAssemble.size() == kChunkSize) {
                const ChunkWriteOutcome eOutcome = emitChunk();
                if (eOutcome != ChunkWriteOutcome::kOk) {
                    return makeEmitFailure(eOutcome);
                }
            }
        }
    }
    {
        const ChunkWriteOutcome eOutcome = emitChunk();
        if (eOutcome != ChunkWriteOutcome::kOk) {
            return makeEmitFailure(eOutcome);
        }
    }
    if (u64Total != state.m_u64Size || hashWhole.hex() != state.m_strSha256) {
        return {422, {{"error", {{"code", "checksum_mismatch"},
                                 {"message", "整文件 SHA-256 不匹配"}}}}};
    }
    // 对象提交前强制续期一次：块可能很多、耗时接近租约长度，最后一次所有权确认必须发生在
    // 把对象变可见之前，否则当前装配可能以过期租约提交对象。
    if (bAssembly &&
        !renewAssemblyIfDue(strProjectId, state, u64Epoch, strOwner, i64LastRenewMs,
                            /*bForce=*/true, &strEmitRejectCode)) {
        return assemblyRejectionResult(strEmitRejectCode, "装配续期失败，本次装配中止");
    }
    ObjectRecord record;
    record.m_strObjectId = state.m_strBlobId;
    record.m_strTenant = strProjectId;
    record.m_u64Size = u64Total;
    record.m_u32ChunkCount = static_cast<uint32_t>(vChunks.size());
    record.m_u64Version = 1;
    record.m_strSha256 = state.m_strSha256;
    record.m_vChunks = std::move(vChunks);
    record.i64CreatedAtMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                               std::chrono::system_clock::now().time_since_epoch())
                               .count();
    // 对象提交：装配路径带装配身份（put_object_v3），apply 复核 epoch 与会话一致性；
    // 普通路径保持原契约。两条路径都必须成功才算对象可见。
    const auto optPut = bAssembly
                            ? commit(cmd::encodePutObjectV3(record, state.m_strProjectId,
                                                            state.m_strUploadId, u64Epoch,
                                                            epochMsNow()))
                            : commit(cmd::encodePutObject(record));
    if (!optPut.has_value() || !commitSucceeded(optPut)) {
        if (optPut.has_value()) {
            try {
                const Json jsPut = parseJsonStrict(*optPut, "put_object 结果");
                if (!jsPut.value("ok", true)) {
                    // 装配身份拒绝（过期 / 被接管 / 会话不一致）：按 409/410 回答，
                    // 不能报"未达多数派"——那会让客户端一直重试同一份已被拒的提交。
                    const std::string strCode = stringOrEmpty(jsPut, "code");
                    if (!strCode.empty()) {
                        return assemblyRejectionResult(strCode, stringOrEmpty(jsPut, "message"));
                    }
                }
            } catch (const std::exception &) {
                // 非 JSON 结果按提交失败处理（与旧实现一致）。
            }
        }
        return {503, {{"error", {{"code", "database_unavailable"},
                                 {"message", "元数据未提交，写入未达多数派"}}}}};
    }
    // 测试钩子：对象已提交、complete 之前崩溃或退出，仅测试构建可用。
    failpoint("upload_assembly_after_object_commit");
    return {200, {{"object_id", state.m_strBlobId}, {"size", u64Total},
                  {"sha256", state.m_strSha256}}};
}
}  // namespace engine
}  // namespace sp
