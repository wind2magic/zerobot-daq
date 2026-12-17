/**
 * @file rpc.cpp
 * @brief 节点间 gRPC 传输：Raft 消息、块复制、快照、修复任务与成员上报。
 *
 * 约束：
 *   - 仅在找到 gRPC/Protobuf 时编译（CMake 选项 SP_ENABLE_NODE_RPC，宏 SP_HAVE_NODE_RPC）；
 *     否则用文件底部的空实现，引擎退化为单节点。
 *   - 身份先于任期：非成员的请求在任何任期处理之前拒绝，任期不会被这类请求抬高。
 *   - 判定输入由请求携带，接收侧不读本机时钟；未确认的失败一律按可重试处理。
 *   - 控制面与数据面用独立连接：块写入不能占用 Raft 心跳的 HTTP/2 写队列与流控窗口。
 */
#include "engine/rpc.h"

#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <exception>
#include <fstream>
#include <sstream>
#include <memory>
#include <mutex>
#include <set>
#include <thread>
#include <unordered_map>
#include <vector>

#include "common/crypto.h"
#include "common/log.h"
#include "common/metrics.h"
#include "engine/lineage_report_ownership.h"

namespace sp {
namespace engine {

bool rpcBodyIdentityMatchesHeader(const std::string &strHeaderNodeId,
                                  const std::string &strBodyNodeId) {
    // 请求体身份字段（candidate_id、leader_id）必须等于请求头 node_id。
    //
    // - 否则声明的动作主体与发起主体不同：可伪造 leader_id 以高 term 下发 AppendEntries
    //   或 InstallSnapshot，覆盖状态机。
    // - 空请求头一律拒绝。
    return !strHeaderNodeId.empty() && strHeaderNodeId == strBodyNodeId;
}

bool rpcPeerIdentityAccepted(const NodeRpcIdentity &identity, bool bRequireCert,
                             std::string &strDetail) {
    // 证书身份与请求头 node_id 一致即放行。
    //
    // - 对端可能带多张证书或多个名字（SAN 域名加 CN），命中任一个即视为绑定成功。
    bool bCertMatches = false;
    for (const std::string &strName : identity.m_vCertNames) {
        if (!strName.empty() && strName == identity.m_strHeaderNodeId) {
            bCertMatches = true;
            break;
        }
    }
    if (identity.m_bPeerAuthenticated && bCertMatches) {
        strDetail.clear();
        return true;
    }
    // 身份未绑定：无证书、未认证，或证书名字与 node_id 不符。
    if (bRequireCert) {
        strDetail = identity.m_bPeerAuthenticated ? "对端证书身份与请求头 node_id 不一致"
                                                   : "对端未提供可核验的证书身份";
        return false;
    }
    // 告警模式：放行，但留下可观测痕迹，便于观察一个周期后再切强制。
    strDetail = identity.m_bPeerAuthenticated ? "证书身份未绑定节点 ID（告警模式放行）"
                                               : "对端无证书身份（告警模式放行）";
    return true;
}

bool rpcRequireCertIdentity() {
    // 本开关让回环明文测试也执行证书身份检查。
    //
    // - 非回环或 TLS 连接由 requestIdentityValid 强制绑定，不依赖本开关。
    // - 结果每进程缓存：运行期不允许翻转，避免同一连接前后判定不一致。
    static const bool s_bRequire = []() {
        const char *pszValue = std::getenv("SP_RPC_REQUIRE_CERT_IDENTITY");
        if (pszValue == nullptr) {
            return false;
        }
        std::string strValue(pszValue);
        for (char &cChar : strValue) {
            cChar = static_cast<char>(std::tolower(static_cast<unsigned char>(cChar)));
        }
        return strValue == "1" || strValue == "true" || strValue == "yes";
    }();
    return s_bRequire;
}

// 未实现分类的后端：删除结果只有成功与明确拒绝两态。
//
// - 失败一律报明确拒绝；发送侧两种状态下都会保留墓碑、下一轮重试。
// - 只有真正能区分"墓碑尚未 apply"的后端才回报 kRetryable。
ReplicaDeleteStatus NodeRpcBackend::onDeleteReplicaChunkClassified(
    const std::string &strChunkId, uint64_t u64Generation, std::string &strDetail) {
    if (onDeleteReplicaChunk(strChunkId, u64Generation)) {
        strDetail.clear();
        return ReplicaDeleteStatus::kDeleted;
    }
    strDetail = "对端未提供删除分类";
    return ReplicaDeleteStatus::kRejected;
}

ChunkRetireOutcome NodeRpcBackend::onRetireChunkGeneration(const std::string &,
                                                          uint64_t, const std::string &,
                                                          std::string &strReason) {
    // 未升级的后端没有接收端退役判据，不能假装处理过。
    //
    // - 唯一保守方向是未确认：任务保留，下一轮重试。
    // - 不把"没实现"当成"已删除"。
    strReason = kChunkRetireReasonNotApplied;
    return ChunkRetireOutcome::kRetry;
}

}  // namespace engine
}  // namespace sp

#ifdef SP_HAVE_NODE_RPC

#include <grpcpp/grpcpp.h>

#include "common/fsutil.h"
#include "engine.grpc.pb.h"
#include "engine.pb.h"

// 生成代码的命名空间是 sp::rpc（见 proto 的 package）。
//
// - 与手写的 sp::engine 隔离，避免与 engine::LogEntry、engine::RaftTransport 同名冲突。
namespace proto = sp::rpc;

namespace sp {
namespace engine {
namespace {

// 读取证书与私钥内容：gRPC 的 SslCredentialsOptions 要 PEM 文本，不要路径。
std::string readFileToString(const std::string &strPath) {
    if (strPath.empty()) {
        return std::string();
    }
    std::ifstream streamIn(strPath, std::ios::binary);
    if (!streamIn) {
        throw std::runtime_error("无法读取证书文件: " + strPath);
    }
    std::ostringstream streamBuffer;
    streamBuffer << streamIn.rdbuf();
    return streamBuffer.str();
}

// 每个 peer 分别缓存控制面与大块数据面的长连接，断连由 gRPC 有界重连。
//
// - 块写入与快照占用的 HTTP/2 写队列、流控窗口不能推迟 Raft 心跳。
// - Raft 截止必须远小于选举超时（300~600ms）：Leader 宕机后，存活节点向死节点发
//   RequestVote 会阻塞到截止；用秒级超时时候选人拿不到应答，每轮重开选举，两个存活
//   节点持续分裂投票、选不出 Leader。
// - 100ms 让一次发往死节点的失败请求不耗尽整个选举窗口，候选人仍能在本轮要到票。
// - 块数据面单块可达 256 MiB，另用长超时。
constexpr int kRaftRpcTimeoutMs = 100;
constexpr int kChunkRpcTimeoutMs = 30000;
// 全量快照安装可能传输 MB 级状态，不能沿用 100ms 的 Raft 常规截止。
constexpr int kSnapshotRpcTimeoutMs = 60000;
constexpr uint64_t kMaxChunkBytes = 256ULL << 20;

grpc::ChannelArguments channelArgs() {
    grpc::ChannelArguments args;
    // 块复制单条消息可达 256 MiB：放大收发上限，并保持长连接。
    args.SetMaxReceiveMessageSize(static_cast<int>(kMaxChunkBytes + (1 << 20)));
    args.SetMaxSendMessageSize(static_cast<int>(kMaxChunkBytes + (1 << 20)));
    args.SetInt(GRPC_ARG_KEEPALIVE_TIME_MS, 30000);
    args.SetInt(GRPC_ARG_KEEPALIVE_TIMEOUT_MS, 10000);
    // 不允许 gRPC 在不同逻辑 channel 之间复用同一个 HTTP/2 subchannel。
    //
    // - 控制面 100ms 截止与块、快照数据面的 30~60s 截止必须由独立连接承载。
    args.SetInt(GRPC_ARG_USE_LOCAL_SUBCHANNEL_POOL, 1);
    return args;
}

std::shared_ptr<grpc::ChannelCredentials> channelCredentials(const Config &config) {
    if (config.m_strNodeCert.empty()) {
        return grpc::InsecureChannelCredentials();
    }
    grpc::SslCredentialsOptions options;
    options.pem_root_certs = readFileToString(config.m_strClusterCaCert);
    options.pem_cert_chain = readFileToString(config.m_strNodeCert);
    options.pem_private_key = readFileToString(config.m_strNodeKey);
    return grpc::SslCredentials(options);
}

std::shared_ptr<grpc::ServerCredentials> serverCredentials(const Config &config) {
    // 未配置节点证书时走明文，仅限 127.0.0.1 的单机与测试集群。
    //
    // - 生产必须配证书；配置校验已强制 CLUSTER_CA_CERT 与 NODE_CERT/NODE_KEY 成对出现。
    if (config.m_strNodeCert.empty()) {
        return grpc::InsecureServerCredentials();
    }
    grpc::SslServerCredentialsOptions options;
    options.pem_root_certs = readFileToString(config.m_strClusterCaCert);
    options.pem_key_cert_pairs.push_back(
        {readFileToString(config.m_strNodeKey), readFileToString(config.m_strNodeCert)});
    // 节点间强制校验对端证书（双向 TLS）。
    options.client_certificate_request =
        GRPC_SSL_REQUEST_AND_REQUIRE_CLIENT_CERTIFICATE_AND_VERIFY;
    return grpc::SslServerCredentials(options);
}

void fillHeader(proto::RequestHeader *pHeader, const Config &config, uint64_t u64Term) {
    pHeader->set_cluster_id(config.m_strClusterId);
    pHeader->set_node_id(config.m_strNodeId);
    pHeader->set_term(u64Term);
    pHeader->set_request_id(randomId());
    const int64_t i64Deadline = std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::system_clock::now().time_since_epoch())
                                    .count() +
                                kRaftRpcTimeoutMs;
    pHeader->set_deadline_ms(i64Deadline);
}

void configureContext(grpc::ClientContext &ctxClient, const Config &config,
                      int nTimeoutMs = kRaftRpcTimeoutMs) {
    ctxClient.set_deadline(std::chrono::system_clock::now() +
                           std::chrono::milliseconds(nTimeoutMs));
    ctxClient.AddMetadata("cluster-id", config.m_strClusterId);
    ctxClient.AddMetadata("node-id", config.m_strNodeId);
}

// 按节点 ID 查配置表端点；查不到返回空串，调用方按对端不可达处理。
std::string resolveEndpoint(const Config &config, const std::string &strPeerId) {
    for (const auto &[strNodeId, strEndpoint] : config.m_vNodeEndpoints) {
        if (strNodeId == strPeerId) {
            return strEndpoint;
        }
    }
    return std::string();
}

}  // namespace

// ---------------------------------------------------------------- 客户端

struct NodeRpcTransport::Impl {
    std::mutex m_mtxChannels;
    std::unordered_map<std::string, std::shared_ptr<grpc::Channel>> m_mapControlChannels;
    std::unordered_map<std::string, std::shared_ptr<grpc::Channel>> m_mapBulkChannels;

    std::shared_ptr<grpc::Channel> channelFor(const Config &config,
                                              const std::string &strPeerId,
                                              bool bBulk = false) {
        const std::string strEndpoint = resolveEndpoint(config, strPeerId);
        if (strEndpoint.empty()) {
            return nullptr;
        }
        std::lock_guard<std::mutex> lkGuard(m_mtxChannels);
        auto &mapChannels = bBulk ? m_mapBulkChannels : m_mapControlChannels;
        const auto iterChannel = mapChannels.find(strPeerId);
        if (iterChannel != mapChannels.end()) {
            return iterChannel->second;
        }
        auto upChannel = grpc::CreateCustomChannel(strEndpoint, channelCredentials(config),
                                                   channelArgs());
        mapChannels[strPeerId] = upChannel;
        return upChannel;
    }
};

NodeRpcTransport::NodeRpcTransport(const Config &pConfig)
    : m_upImpl(std::make_unique<Impl>()), m_config(pConfig) {}

NodeRpcTransport::~NodeRpcTransport() = default;

std::optional<RequestVoteReply> NodeRpcTransport::requestVote(const std::string &strPeerId,
                                                              const RequestVoteArgs &args) {
    auto upChannel = m_upImpl->channelFor(m_config, strPeerId);
    if (upChannel == nullptr) {
        return std::nullopt;
    }
    proto::RaftTransport::Stub stub(upChannel);
    grpc::ClientContext ctxClient;
    configureContext(ctxClient, m_config);
    proto::RequestVoteRequest req;
    fillHeader(req.mutable_header(), m_config, args.m_u64Term);
    req.set_candidate_id(args.m_strCandidateId);
    req.set_last_log_index(args.m_u64LastLogIndex);
    req.set_last_log_term(args.m_u64LastLogTerm);
    proto::RequestVoteResponse res;
    if (!stub.RequestVote(&ctxClient, req, &res).ok()) {
        return std::nullopt;
    }
    RequestVoteReply reply;
    reply.m_u64Term = res.term();
    reply.m_bVoteGranted = res.vote_granted();
    return reply;
}

namespace {

// 压测与回归用的链路延迟注入，由环境变量开关。
//
// - 本机没有 root，无法用 `tc qdisc ... netem` 给单个 peer 加延迟，这里在发往指定 peer
//   的复制 RPC 前 sleep，等价于该 peer 的 RTT 增加 2×delay。
// - 本段不在 SP_ENABLE_FAILPOINTS 之内，任何构建都存在；两个环境变量任一缺失即不注入，
//   因此生产部署不得设置这两个变量。
// - 只影响复制路径（AppendEntries 与副本块写入），不影响 Raft 心跳 tick。
// - 取值 1~2000ms；非法值忽略并告警。
struct BenchDelayConfig {
    int64_t m_i64DelayMs = 0;
    std::set<std::string> m_setPeers;
};

const BenchDelayConfig &benchDelayConfig() {
    static const BenchDelayConfig s_config = []() {
        BenchDelayConfig config;
        const char *pszDelay = std::getenv("SP_RPC_BENCH_DELAY_MS");
        const char *pszPeers = std::getenv("SP_RPC_BENCH_DELAY_PEERS");
        if (pszDelay == nullptr || pszPeers == nullptr) {
            return config;
        }
        char *pszEnd = nullptr;
        const long long llDelay = std::strtoll(pszDelay, &pszEnd, 10);
        if (pszEnd == pszDelay || *pszEnd != '\0' || llDelay <= 0 || llDelay > 2000) {
            logWarn("engine.rpc_bench_delay_invalid", {{"value", std::string(pszDelay)}});
            return config;
        }
        config.m_i64DelayMs = static_cast<int64_t>(llDelay);
        std::stringstream streamPeers(pszPeers);
        std::string strPeer;
        while (std::getline(streamPeers, strPeer, ',')) {
            if (!strPeer.empty()) {
                config.m_setPeers.insert(strPeer);
            }
        }
        if (config.m_setPeers.empty()) {
            config.m_i64DelayMs = 0;
        }
        return config;
    }();
    return s_config;
}

void applyBenchDelay(const std::string &strPeerId) {
    const BenchDelayConfig &config = benchDelayConfig();
    if (config.m_i64DelayMs <= 0 || !config.m_setPeers.contains(strPeerId)) {
        return;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(config.m_i64DelayMs));
}

}  // namespace

std::optional<AppendEntriesReply> NodeRpcTransport::appendEntries(
    const std::string &strPeerId, const AppendEntriesArgs &args) {
    applyBenchDelay(strPeerId);
    auto upChannel = m_upImpl->channelFor(m_config, strPeerId);
    if (upChannel == nullptr) {
        return std::nullopt;
    }
    proto::RaftTransport::Stub stub(upChannel);
    grpc::ClientContext ctxClient;
    configureContext(ctxClient, m_config);
    proto::AppendEntriesRequest req;
    fillHeader(req.mutable_header(), m_config, args.m_u64Term);
    req.set_leader_id(args.m_strLeaderId);
    req.set_prev_log_index(args.m_u64PrevLogIndex);
    req.set_prev_log_term(args.m_u64PrevLogTerm);
    req.set_leader_commit(args.m_u64LeaderCommit);
    for (const LogEntry &entry : args.m_vEntries) {
        proto::LogEntry *pEntry = req.add_entries();
        pEntry->set_term(entry.m_u64Term);
        pEntry->set_index(entry.m_u64Index);
        pEntry->set_payload(entry.m_strPayload);
    }
    proto::AppendEntriesResponse res;
    const auto tpRpcStart = std::chrono::steady_clock::now();
    const grpc::Status status = stub.AppendEntries(&ctxClient, req, &res);
    if (!status.ok()) {
        Metrics::instance().incrementLabeled(
            "sp_raft_append_rpc_failed_total",
            "peer=\"" + strPeerId + "\",status=\"" +
                std::to_string(static_cast<int>(status.error_code())) + "\"");
        logWarn("engine.raft_append_rpc_failed",
                {{"node_id", m_config.m_strNodeId}, {"peer", strPeerId},
                 {"status", static_cast<int>(status.error_code())},
                 {"detail", status.error_message()}, {"term", args.m_u64Term},
                 {"channel_state", static_cast<int>(upChannel->GetState(false))},
                 {"elapsed_ms", std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::steady_clock::now() - tpRpcStart).count()},
                 {"prev_index", args.m_u64PrevLogIndex}});
        return std::nullopt;
    }
    AppendEntriesReply reply;
    reply.m_u64Term = res.term();
    reply.m_bSuccess = res.success();
    reply.m_u64ConflictIndex = res.conflict_index();
    // 冲突快速回退：Leader 读回这两个字段后一轮跳过整个冲突任期。
    //
    // - 旧节点不填这两个字段，proto 默认 0，Leader 自动退化为按 conflict_index 回退。
    reply.m_u64ConflictTerm = res.conflict_term();
    reply.m_u64ConflictFirstIndex = res.conflict_first_index();
    reply.m_bHasAppliedIndex = res.has_applied_index();
    reply.m_u64AppliedIndex = res.applied_index();
    return reply;
}

std::optional<InstallSnapshotReply> NodeRpcTransport::installSnapshot(
    const std::string &strPeerId, uint64_t u64Term, const std::string &strLeaderId,
    uint64_t u64SnapshotIndex, uint64_t u64SnapshotTerm, const std::string &strSnapshot) {
    auto upChannel = m_upImpl->channelFor(m_config, strPeerId, true);
    if (upChannel == nullptr) {
        return std::nullopt;
    }
    proto::RaftTransport::Stub stub(upChannel);
    grpc::ClientContext ctxClient;
    // 快照传输远大于常规 Raft RPC，用专门的截止。
    //
    // - 否则落后节点的快照安装会持续超时，追不上 Leader。
    configureContext(ctxClient, m_config, kSnapshotRpcTimeoutMs);
    proto::InstallSnapshotRequest req;
    fillHeader(req.mutable_header(), m_config, u64Term);
    req.set_leader_id(strLeaderId);
    req.set_snapshot_index(u64SnapshotIndex);
    req.set_snapshot_term(u64SnapshotTerm);
    req.set_snapshot(strSnapshot);
    proto::InstallSnapshotResponse res;
    if (!stub.InstallSnapshot(&ctxClient, req, &res).ok()) {
        return std::nullopt;
    }
    InstallSnapshotReply reply;
    reply.m_u64Term = res.term();
    reply.m_bSuccess = res.success();
    return reply;
}

std::optional<InstallSnapshotReply> NodeRpcTransport::installSnapshotChunked(
    const std::string &strPeerId, const SnapshotChunkMessage &msg) {
    auto upChannel = m_upImpl->channelFor(m_config, strPeerId, true);
    if (upChannel == nullptr) {
        return std::nullopt;
    }
    proto::RaftTransport::Stub stub(upChannel);
    grpc::ClientContext ctxClient;
    // 单块远小于整份快照，但仍给较长截止：单块 2 MiB 在慢链路上也应容忍。
    configureContext(ctxClient, m_config, kSnapshotRpcTimeoutMs);
    proto::InstallSnapshotChunkedRequest req;
    fillHeader(req.mutable_header(), m_config, msg.m_u64Term);
    req.set_leader_id(msg.m_strLeaderId);
    req.set_snapshot_index(msg.m_u64SnapshotIndex);
    req.set_snapshot_term(msg.m_u64SnapshotTerm);
    req.set_total_size(msg.m_u64TotalSize);
    req.set_total_sha256(msg.m_strTotalSha256);
    req.set_offset(msg.m_u64Offset);
    req.set_done(msg.m_bDone);
    req.set_chunk_data(msg.m_strChunkData);
    req.set_format(msg.m_u32Format);
    // 每块重复携带 conf，接收端按会话身份校验一致性。
    req.set_conf(msg.m_strConfJson);
    proto::InstallSnapshotResponse res;
    if (!stub.InstallSnapshotChunked(&ctxClient, req, &res).ok()) {
        // 对端不支持该 RPC（旧二进制返回 UNIMPLEMENTED）时也走这里。
        //
        // - 返回 nullopt，由 RaftNode 中止这次分块传输。
        // - 能力门控本应阻止走到这里。
        return std::nullopt;
    }
    InstallSnapshotReply reply;
    reply.m_u64Term = res.term();
    reply.m_bSuccess = res.success();
    return reply;
}

std::optional<std::pair<uint64_t, std::string>> NodeRpcTransport::propose(
    const std::string &strPeerId, const std::string &strCommand) {
    auto upChannel = m_upImpl->channelFor(m_config, strPeerId);
    if (upChannel == nullptr) {
        return std::nullopt;
    }
    proto::ControlService::Stub stub(upChannel);
    grpc::ClientContext ctxClient;
    // propose 会触发 Leader 的完整复制轮，需要比选举更宽松的截止。
    configureContext(ctxClient, m_config, kChunkRpcTimeoutMs);
    proto::ProposeRequest req;
    fillHeader(req.mutable_header(), m_config, 0);
    req.set_command(strCommand);
    proto::ProposeResponse res;
    if (!stub.Propose(&ctxClient, req, &res).ok()) {
        // 传输失败 / 对端不可达：不确定，交给调用方按 503 处理。
        return std::nullopt;
    }
    if (!res.committed()) {
        // Leader 的确定性业务拒绝会带 committed=false 与 result 里的完整业务错误 JSON。
        //
        // - 当前生产者是提交侧共享预检：命令版本高于集群多数派已上报的版本
        //   （cluster_version_too_old），或新协议 cv=13 观察到在途成员配置
        //   （predecessor_conf_in_flight）。两者都在 append 之前拒绝。
        // - 必须透传给调用方，否则 Follower 入口只能给出笼统的 503 database_unavailable，
        //   运维看不到 cluster_version_too_old 这个可行动的原因。
        // - 判据来自 Leader 端 onPropose 的约定：只有确定拒绝才填 result；未达多数派与
        //   非 Leader 只带 leader_id、result 为空，那才是不确定，仍返回 nullopt。
        if (res.result().empty()) {
            return std::nullopt;
        }
        return std::make_pair(res.index(), res.result());
    }
    return std::make_pair(res.index(), res.result());
}

std::optional<MembershipHandoffResponse> NodeRpcTransport::handoffMembership(
    const std::string &strPeerId, const MembershipHandoffRequest &request) {
    auto upChannel = m_upImpl->channelFor(m_config, strPeerId);
    if (upChannel == nullptr) {
        return std::nullopt;
    }
    proto::ControlService::Stub stub(upChannel);
    grpc::ClientContext ctxClient;
    configureContext(ctxClient, m_config, kChunkRpcTimeoutMs);
    proto::HandoffMembershipRequest req;
    fillHeader(req.mutable_header(), m_config, 0);
    req.set_admin_op_id(request.m_strAdminOpId);
    req.set_op(request.m_strOp);
    for (const std::string &strVoter : request.m_vVoters) {
        req.add_voters(strVoter);
    }
    for (const std::string &strLearner : request.m_vLearners) {
        req.add_learners(strLearner);
    }
    req.set_has_expected_conf_index(request.m_bHasExpectedConfIndex);
    req.set_expected_conf_index(request.m_u64ExpectedConfIndex);
    if (request.m_bHasReplacement) {
        req.mutable_replacement()->set_retired(request.m_strReplacementRetired);
        req.mutable_replacement()->set_target(request.m_strReplacementTarget);
        req.mutable_replacement()->set_expected_conf_index(
            request.m_u64ReplacementExpectedConfIndex);
    }
    proto::HandoffMembershipResponse res;
    if (!stub.HandoffMembership(&ctxClient, req, &res).ok()) {
        return std::nullopt;
    }
    MembershipHandoffResponse response;
    response.m_u64Term = res.term();
    response.m_bAccepted = res.accepted();
    response.m_bRetryable = res.retryable();
    response.m_u64ConfIndex = res.conf_index();
    response.m_strLeaderId = res.leader_id();
    response.m_strErrorCode = res.error_code();
    response.m_strDetail = res.detail();
    return response;
}

std::optional<uint64_t> NodeRpcTransport::readIndex(const std::string &strPeerId) {
    auto upChannel = m_upImpl->channelFor(m_config, strPeerId);
    if (upChannel == nullptr) {
        return std::nullopt;
    }
    proto::ControlService::Stub stub(upChannel);
    grpc::ClientContext ctxClient;
    // ReadIndex 包含有界的状态机追赶（1s），不能套用 AppendEntries 的 100ms 网络截止。
    //
    // - 1000ms 追赶加 500ms 运输余量，合计 1500ms。
    configureContext(ctxClient, m_config, 1500);
    proto::ReadIndexRequest req;
    fillHeader(req.mutable_header(), m_config, 0);
    proto::ReadIndexResponse res;
    if (!stub.ReadIndex(&ctxClient, req, &res).ok() || !res.ok()) {
        return std::nullopt;
    }
    return res.commit_index();
}

std::optional<uint64_t> NodeRpcTransport::membershipCommandVersion(const std::string &strPeerId) {
    // Membership 只是能力查询，幂等且无副作用，用常规 Raft 截止即可。
    auto upChannel = m_upImpl->channelFor(m_config, strPeerId);
    if (upChannel == nullptr) {
        return std::nullopt;
    }
    proto::ControlService::Stub stub(upChannel);
    grpc::ClientContext ctxClient;
    configureContext(ctxClient, m_config);
    proto::MembershipRequest req;
    fillHeader(req.mutable_header(), m_config, 0);
    proto::MembershipResponse res;
    if (!stub.Membership(&ctxClient, req, &res).ok()) {
        return std::nullopt;
    }
    // 旧二进制不回该字段，proto3 默认 0，调用方按基线处理（fail-closed）。
    return res.command_version();
}

std::optional<MembershipCapacitySample> NodeRpcTransport::membershipCapacitySample(
    const std::string &strPeerId) {
    // 容量采样是只读能力查询，与 membershipCommandVersion 一样用常规 Raft 截止。
    auto upChannel = m_upImpl->channelFor(m_config, strPeerId);
    if (upChannel == nullptr) {
        return std::nullopt;
    }
    proto::ControlService::Stub stub(upChannel);
    grpc::ClientContext ctxClient;
    configureContext(ctxClient, m_config, 1500);
    proto::MembershipRequest req;
    fillHeader(req.mutable_header(), m_config, 0);
    proto::MembershipResponse res;
    if (!stub.Membership(&ctxClient, req, &res).ok()) {
        return std::nullopt;
    }
    MembershipCapacitySample sample;
    sample.m_strNodeId = res.capacity_node_id();
    sample.m_u64AvailableBytes = res.capacity_available_bytes();
    sample.m_u64CapacityBytes = res.capacity_capacity_bytes();
    sample.m_strFilesystemId = res.capacity_filesystem_id();
    // 旧二进制不填这些字段：proto3 默认值即"不可用"，调用方 fail-closed。
    sample.m_bValid = res.capacity_valid();
    return sample;
}

std::optional<SnapshotCapabilities> NodeRpcTransport::membershipSnapshotCapabilities(
    const std::string &strPeerId) {
    auto upChannel = m_upImpl->channelFor(m_config, strPeerId);
    if (upChannel == nullptr) {
        return std::nullopt;
    }
    proto::ControlService::Stub stub(upChannel);
    grpc::ClientContext ctxClient;
    configureContext(ctxClient, m_config);
    proto::MembershipRequest req;
    fillHeader(req.mutable_header(), m_config, 0);
    proto::MembershipResponse res;
    if (!stub.Membership(&ctxClient, req, &res).ok()) {
        return std::nullopt;
    }
    // 旧二进制三项都上报 0 或 false，调用方按旧能力处理。
    //
    // - supportsFormat3Chunked() 对全 0 返回 false，即 fail-closed。
    SnapshotCapabilities caps;
    caps.m_u32MaxFormat = res.max_snapshot_format();
    caps.m_bSupportsChunked = res.supports_chunked_snapshot();
    caps.m_u32CfSchemaVersion = res.cf_schema_version();
    return caps;
}

std::optional<std::string> NodeRpcTransport::readChunk(const std::string &strPeerId,
                                                          const std::string &strChunkId,
                                                          uint64_t u64Offset, uint64_t u64Length) {
    auto upChannel = m_upImpl->channelFor(m_config, strPeerId, true);
    if (upChannel == nullptr) {
        return std::nullopt;
    }
    proto::ChunkService::Stub stub(upChannel);
    grpc::ClientContext ctxClient;
    configureContext(ctxClient, m_config, kChunkRpcTimeoutMs);
    proto::ReadChunkRequest req;
    fillHeader(req.mutable_header(), m_config, 0);
    req.set_chunk_id(strChunkId);
    req.set_offset(u64Offset);
    req.set_length(u64Length);
    proto::ReadChunkResponse res;
    if (!stub.ReadChunk(&ctxClient, req, &res).ok() || !res.ok()) {
        return std::nullopt;
    }
    return res.data();
}

ReplicaDeleteStatus NodeRpcTransport::deleteChunkClassified(const std::string &strPeerId,
                                                            const std::string &strChunkId,
                                                            uint64_t u64Generation,
                                                            std::string *pstrDetail, uint64_t u64PlacementEpoch) {
    auto upChannel = m_upImpl->channelFor(m_config, strPeerId, true);
    if (upChannel == nullptr) {
        // 对端不可达不是裁决结果：保留删除意图，下一轮重试。
        if (pstrDetail != nullptr) {
            *pstrDetail = "对端不可达";
        }
        return ReplicaDeleteStatus::kRetryable;
    }
    proto::ChunkService::Stub stub(upChannel);
    grpc::ClientContext ctxClient;
    configureContext(ctxClient, m_config, kChunkRpcTimeoutMs);
    proto::DeleteChunkRequest req;
    fillHeader(req.mutable_header(), m_config, 0);
    req.set_chunk_id(strChunkId);
    req.set_generation(u64Generation);
    req.set_placement_epoch(u64PlacementEpoch);
    proto::DeleteChunkResponse res;
    if (!stub.DeleteChunk(&ctxClient, req, &res).ok()) {
        // RPC 层失败（超时、断连）同样没有对端裁决：按可重试处理，不宣告副本已清除。
        if (pstrDetail != nullptr) {
            *pstrDetail = "RPC 调用失败";
        }
        return ReplicaDeleteStatus::kRetryable;
    }
    if (pstrDetail != nullptr) {
        *pstrDetail = res.detail();
    }
    if (res.ok()) {
        return ReplicaDeleteStatus::kDeleted;
    }
    // 旧接收端不带 retryable 字段，按明确拒绝处理。
    //
    // - 发送侧两种状态下都保留墓碑，行为与旧版一致。
    return res.retryable() ? ReplicaDeleteStatus::kRetryable : ReplicaDeleteStatus::kRejected;
}

bool NodeRpcTransport::deleteChunk(const std::string &strPeerId, const std::string &strChunkId,
                                   uint64_t u64Generation) {
    return deleteChunkClassified(strPeerId, strChunkId, u64Generation) ==
           ReplicaDeleteStatus::kDeleted;
}

ChunkRetireOutcome NodeRpcTransport::retireChunkGeneration(
    const std::string &strPeerId, const std::string &strChunkId, uint64_t u64Generation,
    const std::string &strTaskDigest, std::string *pstrReason) {
    const auto setReason = [pstrReason](const std::string &strValue) {
        if (pstrReason != nullptr) {
            *pstrReason = strValue;
        }
    };
    setReason(std::string());
    auto upChannel = m_upImpl->channelFor(m_config, strPeerId, true);
    if (upChannel == nullptr) {
        // 对端不可达没有裁决：保留任务、下一轮重试。
        setReason(kChunkRetireReasonRpcUnavailable);
        return ChunkRetireOutcome::kRetry;
    }
    proto::ChunkService::Stub stub(upChannel);
    grpc::ClientContext ctxClient;
    configureContext(ctxClient, m_config, kChunkRpcTimeoutMs);
    proto::RetireChunkGenerationRequest req;
    fillHeader(req.mutable_header(), m_config, 0);
    req.set_chunk_id(strChunkId);
    req.set_generation(u64Generation);
    req.set_task_digest(strTaskDigest);
    proto::RetireChunkGenerationResponse res;
    if (!stub.RetireChunkGeneration(&ctxClient, req, &res).ok()) {
        // 旧接收端返回 UNIMPLEMENTED / 超时 / 断连：同样未确认。
        setReason(kChunkRetireReasonRpcUnavailable);
        return ChunkRetireOutcome::kRetry;
    }
    // 应答字段与请求或鉴权节点不符即算未确认。
    //
    // - 目的是把回包绑回这次请求与这个对端。
    // - 防止串话、伪造，或旧实现回填错误字段被误当成"已删除"。
    if (res.chunk_id() != strChunkId || res.generation() != u64Generation ||
        res.task_digest() != strTaskDigest || res.node_id() != strPeerId) {
        setReason(kChunkRetireReasonStateConflict);
        return ChunkRetireOutcome::kRetry;
    }
    switch (res.result()) {
        case proto::CHUNK_RETIRE_RESULT_DELETED:
            return ChunkRetireOutcome::kDeleted;
        case proto::CHUNK_RETIRE_RESULT_ALREADY_ABSENT:
            return ChunkRetireOutcome::kAlreadyAbsent;
        case proto::CHUNK_RETIRE_RESULT_NEWER_PRESERVED:
            return ChunkRetireOutcome::kNewerPreserved;
        case proto::CHUNK_RETIRE_RESULT_RETRY:
            setReason(res.reason().empty() ? kChunkRetireReasonStateConflict
                                           : res.reason());
            return ChunkRetireOutcome::kRetry;
        case proto::CHUNK_RETIRE_RESULT_UNKNOWN:
        default:
            // 未知枚举值（含 0 与未来值）不是确认。
            setReason(kChunkRetireReasonStateConflict);
            return ChunkRetireOutcome::kRetry;
    }
}

ReplicaWriteStatus NodeRpcTransport::writeChunk(const std::string &strPeerId,
                                                const std::string &strChunkId,
                                                uint64_t u64Generation, const char *pData,
                                                uint64_t u64Length) {
    applyBenchDelay(strPeerId);
    if (u64Length > kMaxChunkBytes) {
        return ReplicaWriteStatus::kUnavailable;
    }
    auto upChannel = m_upImpl->channelFor(m_config, strPeerId, true);
    if (upChannel == nullptr) {
        return ReplicaWriteStatus::kUnavailable;
    }
    proto::ChunkService::Stub stub(upChannel);
    grpc::ClientContext ctxClient;
    configureContext(ctxClient, m_config, kChunkRpcTimeoutMs);
    proto::ReplicateChunkRequest req;
    fillHeader(req.mutable_header(), m_config, 0);
    proto::ChunkPayload *pChunk = req.mutable_chunk();
    pChunk->set_chunk_id(strChunkId);
    pChunk->set_length(u64Length);
    pChunk->set_sha256(strChunkId);
    // 代际随块一起下发：副本必须把它与实际文件绑定，删除时才谈得上核对（§11）。
    pChunk->set_generation(u64Generation);
    req.set_data(std::string(pData, static_cast<size_t>(u64Length)));
    proto::ReplicateChunkResponse res;
    if (!stub.ReplicateChunk(&ctxClient, req, &res).ok()) {
        logWarn("engine.node_rpc_replicate_failed",
                {{"peer", strPeerId}, {"chunk_id", strChunkId}});
        return ReplicaWriteStatus::kUnavailable;
    }
    if (res.durable()) {
        return ReplicaWriteStatus::kDurable;
    }
    // 容量不足只认新协议字段。
    //
    // - 旧节点不填该字段，默认 false。
    // - 未知失败按"暂不可达"处理，不误报为已 durable。
    return res.insufficient_storage() ? ReplicaWriteStatus::kInsufficientStorage
                                      : ReplicaWriteStatus::kUnavailable;
}

ReportBlobStageWriteResult NodeRpcTransport::writeReportBlobStageChunk(
    const std::string &strPeerId, const ReportBlobStageWriteRequest &request) {
    ReportBlobStageWriteResult result;
    result.m_strChunkId = request.m_strChunkId;
    result.m_u64Generation = request.m_u64Generation;
    result.m_u64Length = request.m_u64Length;
    if (request.m_strData.size() != request.m_u64Length ||
        request.m_u64Length > lineage_report_ownership::kReportMaxBytes) {
        result.m_eStatus = ReportBlobStageWriteStatus::kConflict;
        result.m_strDetail = "invalid_stage_write_length";
        return result;
    }
    auto upChannel = m_upImpl->channelFor(m_config, strPeerId, true);
    if (upChannel == nullptr) {
        result.m_eStatus = ReportBlobStageWriteStatus::kUnavailable;
        result.m_strDetail = "channel_unavailable";
        return result;
    }
    proto::ChunkService::Stub stub(upChannel);
    grpc::ClientContext ctxClient;
    configureContext(ctxClient, m_config, kChunkRpcTimeoutMs);
    proto::ReportBlobStageWriteRequest req;
    fillHeader(req.mutable_header(), m_config, 0);
    req.set_request_id(request.m_strRequestId);
    req.set_project_id(request.m_strProjectId);
    req.set_query_id(request.m_strQueryId);
    req.set_blob_id(request.m_strBlobId);
    req.set_stage_generation(request.m_u64StageGeneration);
    req.set_chunk_id(request.m_strChunkId);
    req.set_generation(request.m_u64Generation);
    req.set_length(request.m_u64Length);
    req.set_data(request.m_strData);
    req.set_placement_epoch(request.m_u64PlacementEpoch);
    req.set_placement_state(request.m_strPlacementState);
    for (const std::string &strTarget : request.m_vFrozenTargets) {
        req.add_frozen_targets(strTarget);
    }
    proto::ReportBlobStageWriteResponse res;
    if (!stub.WriteReportBlobStageChunk(&ctxClient, req, &res).ok()) {
        logWarn("engine.node_rpc_report_blob_stage_write_failed",
                {{"peer", strPeerId}, {"chunk_id", request.m_strChunkId}});
        result.m_eStatus = ReportBlobStageWriteStatus::kUnavailable;
        result.m_strDetail = "rpc_failed";
        return result;
    }
    switch (res.status()) {
        case proto::ReportBlobStageWriteResponse::STATUS_DURABLE_EXISTING:
            result.m_eStatus = ReportBlobStageWriteStatus::kDurableExisting;
            break;
        case proto::ReportBlobStageWriteResponse::STATUS_DURABLE_FRESH:
            result.m_eStatus = ReportBlobStageWriteStatus::kDurableFresh;
            break;
        case proto::ReportBlobStageWriteResponse::STATUS_CONFLICT:
            result.m_eStatus = ReportBlobStageWriteStatus::kConflict;
            break;
        case proto::ReportBlobStageWriteResponse::STATUS_INSUFFICIENT_STORAGE:
            result.m_eStatus = ReportBlobStageWriteStatus::kInsufficientStorage;
            break;
        case proto::ReportBlobStageWriteResponse::STATUS_UNAVAILABLE:
        case proto::ReportBlobStageWriteResponse::STATUS_UNKNOWN:
        default:
            result.m_eStatus = ReportBlobStageWriteStatus::kUnavailable;
            break;
    }
    result.m_bDurable = res.durable();
    result.m_bFreshCreationProven = res.fresh_creation_proven();
    result.m_bObservedUnderPhysicalLock = res.observed_under_physical_lock();
    result.m_bNoExistingFileOrTagBeforeCreate =
        res.no_existing_file_or_tag_before_create();
    result.m_bFreshCreate = res.fresh_create();
    result.m_bBytesVerified = res.bytes_verified();
    result.m_strChunkId = res.chunk_id();
    result.m_u64Generation = res.generation();
    result.m_u64Length = res.length();
    result.m_strDetail = res.detail();
    return result;
}

// ---------------------------------------------------------------- 修复面

namespace {
// 摘要交换一次最多携带的块数：只传摘要（不传正文），上限保证单条消息有界。
constexpr size_t kMaxRepairDigests = 4096;
}  // namespace

std::optional<std::vector<ChunkDigestInfo>> NodeRpcTransport::exchangeDigest(
    const std::string &strPeerId, uint32_t u32PgId,
    const std::vector<ChunkDigestInfo> &vDigests) {
    if (vDigests.size() > kMaxRepairDigests) {
        return std::nullopt;
    }
    auto upChannel = m_upImpl->channelFor(m_config, strPeerId, true);
    if (upChannel == nullptr) {
        return std::nullopt;
    }
    proto::RepairService::Stub stub(upChannel);
    grpc::ClientContext ctxClient;
    // 摘要交换可能涉及整块校验（哈希），不能沿用 Raft 心跳的 100ms 截止。
    configureContext(ctxClient, m_config, kChunkRpcTimeoutMs);
    proto::ExchangeDigestRequest req;
    fillHeader(req.mutable_header(), m_config, 0);
    req.set_pg_id(u32PgId);
    for (const ChunkDigestInfo &digest : vDigests) {
        proto::ChunkDigest *pDigest = req.add_digests();
        pDigest->set_chunk_id(digest.m_strChunkId);
        pDigest->set_length(digest.m_u64Length);
        pDigest->set_sha256(digest.m_strSha256);
        pDigest->set_generation(digest.m_u64Generation);
    }
    proto::ExchangeDigestResponse res;
    if (!stub.ExchangeDigest(&ctxClient, req, &res).ok()) {
        return std::nullopt;
    }
    std::vector<ChunkDigestInfo> vMissing;
    vMissing.reserve(static_cast<size_t>(res.missing_size()));
    for (const proto::ChunkDigest &item : res.missing()) {
        ChunkDigestInfo digest;
        digest.m_strChunkId = item.chunk_id();
        digest.m_u64Length = item.length();
        digest.m_strSha256 = item.sha256();
        digest.m_u64Generation = item.generation();
        vMissing.push_back(std::move(digest));
    }
    return vMissing;
}

std::optional<RepairClaimResult> NodeRpcTransport::claimRepairTask(
    const std::string &strPeerId, uint32_t u32PgId, const std::string &strChunkId,
    uint64_t u64Generation, const std::string &strSourceNode, bool bResumable) {
    auto upChannel = m_upImpl->channelFor(m_config, strPeerId, true);
    if (upChannel == nullptr) {
        return std::nullopt;
    }
    proto::RepairService::Stub stub(upChannel);
    grpc::ClientContext ctxClient;
    configureContext(ctxClient, m_config, kChunkRpcTimeoutMs);
    proto::RepairTaskRequest req;
    fillHeader(req.mutable_header(), m_config, 0);
    req.set_pg_id(u32PgId);
    req.set_chunk_id(strChunkId);
    req.set_generation(u64Generation);
    req.set_source_node(strSourceNode);
    req.set_resumable(bResumable);
    proto::RepairTaskResponse res;
    if (!stub.ClaimRepairTask(&ctxClient, req, &res).ok()) {
        return std::nullopt;
    }
    RepairClaimResult result;
    result.m_u64CompletedBytes = res.completed_bytes();
    result.m_u64LeaseEpoch = res.lease_epoch();
    result.m_bSupportsResume = res.supports_resume();
    result.m_bAccepted = res.accepted();
    result.m_strTaskId = res.task_id();
    result.m_strSourceNode = res.source_node();
    result.m_strDetail = res.detail();
    result.m_i64LeaseExpiresMs = res.lease_expires_ms();
    result.m_u64Generation = res.generation();
    return result;
}

std::optional<RepairProgressResult> NodeRpcTransport::reportRepairProgress(
    const std::string &strPeerId, const std::string &strTaskId, bool bSuccess,
    const std::string &strDetail, uint64_t u64CompletedBytes, uint64_t u64LeaseEpoch, bool bProgressOnly) {
    auto upChannel = m_upImpl->channelFor(m_config, strPeerId, true);
    if (upChannel == nullptr) {
        return std::nullopt;
    }
    proto::RepairService::Stub stub(upChannel);
    grpc::ClientContext ctxClient;
    configureContext(ctxClient, m_config, kChunkRpcTimeoutMs);
    proto::RepairProgressRequest req;
    fillHeader(req.mutable_header(), m_config, 0);
    req.set_task_id(strTaskId);
    req.set_success(bSuccess);
    req.set_detail(strDetail);
    req.set_completed_bytes(u64CompletedBytes);
    req.set_lease_epoch(u64LeaseEpoch);
    req.set_progress_only(bProgressOnly);
    proto::RepairProgressResponse res;
    if (!stub.ReportRepairProgress(&ctxClient, req, &res).ok()) {
        return std::nullopt;
    }
    RepairProgressResult result;
    result.m_bRecorded = res.recorded();
    result.m_i64NextRetryMs = res.next_retry_ms();
    return result;
}

// ---------------------------------------------------------------- 服务端

namespace {

// 回环判定只认这三个字面量；通配地址（0.0.0.0、::）按非回环处理，要求证书。
bool rpcLoopbackAddress(const std::string &strAddress) {
    return strAddress == "127.0.0.1" || strAddress == "::1" || strAddress == "localhost";
}

// 节点间请求头校验：集群身份必须匹配，发起节点必须有 node_id。
//
// - 集群 ID 不符或 node_id 为空的请求一律拒绝。
// - 内部 RPC 只应在同一集群内发生，避免任意对端驱动本节点的 Raft 与块存储。
bool headerValid(const proto::RequestHeader &header, const Config &config,
                 const NodeRpcBackend *pBackend) {
    (void)pBackend;
    if (!config.m_strClusterId.empty() && header.cluster_id() != config.m_strClusterId) {
        return false;
    }
    if (header.node_id().empty()) {
        return false;
    }
    // 成员身份不在这里判：这一层拿不到 RPC 方法名，而拒绝日志必须指明是哪个方法。
    //
    // - 成员判定统一由 requestIdentityValid 带方法名执行。
    // - 静态 CLUSTER_NODES 兜底只用于副本接收（rpcHeaderNodeAccepted）。
    return true;
}

// 从 gRPC 认证上下文取出对端证书的 SAN 与 CN（双向 TLS 已校验证书链）。
//
// 无 gRPC 实现或明文连接时返回空列表，判定交给 rpcPeerIdentityAccepted。
NodeRpcIdentity peerIdentity(grpc::ServerContext *pCtx, const proto::RequestHeader &header) {
    NodeRpcIdentity identity;
    identity.m_strHeaderNodeId = header.node_id();
    if (pCtx == nullptr) {
        return identity;
    }
    const std::shared_ptr<const grpc::AuthContext> upAuth = pCtx->auth_context();
    if (upAuth == nullptr) {
        return identity;
    }
    identity.m_bPeerAuthenticated = upAuth->IsPeerAuthenticated();
    // SAN 与 CN 都接受：签发流程要求每节点一张证书，节点 ID 通常放在 SAN
    // （GRPC_X509_SAN_PROPERTY_NAME），CN 作为兼容候选。命中任一即绑定成功。
    for (const grpc::string_ref &refName :
         upAuth->FindPropertyValues(GRPC_X509_SAN_PROPERTY_NAME)) {
        identity.m_vCertNames.emplace_back(refName.data(), refName.size());
    }
    for (const grpc::string_ref &refName :
         upAuth->FindPropertyValues(GRPC_X509_CN_PROPERTY_NAME)) {
        identity.m_vCertNames.emplace_back(refName.data(), refName.size());
    }
    return identity;
}

// 证书身份策略（SP_RPC_CERT_IDENTITY_MODE）。
//
// - enforce（默认）：非回环或 TLS 连接要求对端证书 SAN/CN 等于请求头 node_id。
// - warn：非回环连接也只告警放行，供存量证书 SAN 不等于 node_id 的集群在滚动升级期显式
//   选择，先换证书再收紧。warn 是过渡期的显式 opt-out，默认必须 fail-closed。
// - 非法值按 enforce 处理并告警：拼错一个字母就静默放宽，比启动失败更糟。
// - 结果每进程缓存：运行期不允许翻转，否则同一连接前后判定可能不一致。
bool rpcCertIdentityWarnOnly() {
    static const bool s_bWarnOnly = []() {
        const char *pszValue = std::getenv("SP_RPC_CERT_IDENTITY_MODE");
        if (pszValue == nullptr) {
            return false;
        }
        std::string strValue(pszValue);
        for (char &cChar : strValue) {
            cChar = static_cast<char>(std::tolower(static_cast<unsigned char>(cChar)));
        }
        if (strValue.empty() || strValue == "enforce") {
            return false;
        }
        if (strValue == "warn") {
            return true;
        }
        logWarn("engine.node_rpc_cert_identity_mode_invalid",
                {{"value", strValue}, {"applied", "enforce"}});
        return false;  // 非法值一律 enforce（fail-closed）
    }();
    return s_bWarnOnly;
}

// 统一的身份门：集群与节点身份、证书绑定、请求体身份一致。
//
// - 返回 false 时由调用方映射为 PERMISSION_DENIED。
// - 下方先声明成员判定：requestIdentityValid 要带方法名记录拒绝日志，成员判定在后方定义。
bool rpcMemberAccepted(const NodeRpcBackend *pBackend, const std::string &strNodeId,
                       bool bVoterOnly, const char *szMethod, std::string &strDetail);

bool requestIdentityValid(grpc::ServerContext *pCtx, const proto::RequestHeader &header,
                          const Config &config, const NodeRpcBackend *pBackend,
                          const char *szMethod, const std::string &strBodyNodeId,
                          std::string &strDetail) {
    if (!headerValid(header, config, pBackend)) {
        strDetail = "集群身份校验失败";
        return false;
    }
    // 成员身份判定先于任期与负载，拒绝日志带方法名指认被拒的 RPC。
    //
    // - 判据取自后端的成员视图（onIsMember / onIsVoter）；后端没有视图时这一层放行。
    if (!rpcMemberAccepted(pBackend, header.node_id(), false, szMethod, strDetail)) {
        return false;
    }
    // 证书身份绑定默认拒绝身份缺失或不匹配。
    //
    // - 仅回环明文测试保留无证书兼容路径。
    // - 非回环地址由配置层强制要求节点证书；启用 TLS 时即使监听回环也必须绑定。
    // - SP_RPC_CERT_IDENTITY_MODE=warn 只放宽非回环自动强制这一段；显式设置的
    //   SP_RPC_REQUIRE_CERT_IDENTITY=1 仍然收紧，过渡开关不覆盖显式收紧。
    const NodeRpcIdentity identity = peerIdentity(pCtx, header);
    const bool bLoopbackPlaintext = rpcLoopbackAddress(config.m_strNodeRpcAddress) &&
                                    config.m_strNodeCert.empty() &&
                                    config.m_strClusterCaCert.empty();
    const bool bWarnOnly = rpcCertIdentityWarnOnly();
    const bool bRequireCert = (!bLoopbackPlaintext && !bWarnOnly) || rpcRequireCertIdentity();
    if (!rpcPeerIdentityAccepted(identity, bRequireCert, strDetail)) {
        return false;
    }
    if (!strDetail.empty()) {
        // 告警模式：每个 node_id 只告警一次，避免节点间高频 RPC 刷屏，同时留下可观测痕迹。
        static std::mutex s_mtxWarned;
        static std::set<std::string> s_setWarned;
        std::lock_guard<std::mutex> lkGuard(s_mtxWarned);
        if (s_setWarned.insert(header.node_id()).second) {
            logWarn("engine.node_rpc_cert_identity_weak",
                    {{"header_node_id", header.node_id()},
                     {"detail", strDetail},
                     {"cert_identity_mode", bWarnOnly ? "warn" : "enforce"}});
        }
    }
    // 请求体身份字段必须等于请求头 node_id，这一条始终强制，没有开关。
    if (!strBodyNodeId.empty() && !rpcBodyIdentityMatchesHeader(header.node_id(), strBodyNodeId)) {
        strDetail = "请求体身份与请求头 node_id 不一致";
        return false;
    }
    return true;
}

// 成员身份门（raft-membership 设计 §4.10，身份先于任期）。
//
// - 判据取自后端成员视图（onIsVoter 或 onIsMember）；没有视图时这一层放行。
// - 拒绝时记指标与脱敏日志：只记判定类别与来源 node_id，不记命令正文、载荷与凭据。
// - 必须在任何任期处理之前调用：服务端不得因一条非成员请求采纳对端的 term，也不得把该
//   请求转给后端，否则被移除节点可用自增 term 反复逼退现集群。
bool rpcMemberAccepted(const NodeRpcBackend *pBackend, const std::string &strNodeId,
                        bool bVoterOnly, const char *szMethod, std::string &strDetail) {
    const std::optional<bool> optAccepted =
        bVoterOnly ? pBackend->onIsVoter(strNodeId) : pBackend->onIsMember(strNodeId);
    if (!optAccepted.has_value() || *optAccepted) {
        return true;  // 无成员视图时无法判定，按放行处理；或确属成员
    }
    Metrics::instance().increment("sp_raft_non_member_rpc_rejected_total");
    logWarn("engine.raft_non_member_rpc_rejected",
            {{"method", szMethod},
             {"from_node_id", strNodeId},
             {"category", bVoterOnly ? "not_voter" : "not_member"}});
    strDetail = "非本集群成员（成员身份判定先于任期）";
    return false;
}

// ---- gRPC 方法体的异常边界 ----
//
// Raft 路径的持久化失败等于 fail-stop。
//
// - RaftLog::persistMeta（磁盘满或 EIO 时抛 std::runtime_error）与 entryAtLocked（读
//   日志失败抛）的异常会穿过 NodeRpcBackend 回调进入 gRPC 方法体。
// - gRPC C++ 不允许异常越过方法边界，只能 std::terminate，进程消失却没有事件日志与指标。
// - 内存里的 term 与 vote 已改而磁盘未改：带这种分叉继续服务会产生矛盾的持久状态，
//   同一任期重复投票、截断丢掉已提交条目。
// - 因此这里显式终止：尽力记录后 _Exit，由 systemd 按重启策略拉起，重启后从磁盘状态重新
//   收敛。与 ticker 线程的 fail-stop 同型。
[[noreturn]] void raftRpcFailStop(const char *szMethod, const char *szError) {
    try {
        logError("engine.node_rpc_fatal", {{"method", szMethod}, {"error", szError}});
        logShutdown();
    } catch (...) {
        // 记录本身失败（磁盘满时日志也可能写不出去）不改变 fail-stop 语义。
    }
    ::_Exit(EXIT_FAILURE);
}

[[noreturn]] void raftRpcFailStop(const char *szMethod, const std::exception &errorException) {
    raftRpcFailStop(szMethod, errorException.what());
}

// 块数据面的异常不终止进程。
//
// - 块 IO 失败只影响这一次复制、读取或删除，调用方本来就把非 OK 应答映射成可重试或
//   不可用（见 NodeRpcTransport 各方法）。
// - 记录事件后返回可重试状态码，不把一次数据面故障升级成节点 fail-stop。
grpc::Status chunkRpcFailed(const char *szMethod, const std::string &strChunkId,
                            grpc::StatusCode eCode, const char *szError) {
    try {
        logWarn("engine.node_rpc_chunk_failed",
                {{"method", szMethod}, {"chunk_id", strChunkId}, {"error", szError}});
    } catch (...) {
        // 日志失败不改返回值：数据面失败要变成应答，不能从 gRPC 方法体逃逸。
    }
    return grpc::Status(eCode, szError);
}

class RaftTransportService final : public proto::RaftTransport::Service {
public:
    RaftTransportService(const Config &config, NodeRpcBackend *pBackend)
        : m_config(config), m_pBackend(pBackend) {}

    grpc::Status RequestVote(grpc::ServerContext *pCtx,
                             const proto::RequestVoteRequest *pReq,
                             proto::RequestVoteResponse *pRes) override {
        try {
            std::string strDetail;
            // candidate_id 必须等于请求头 node_id，否则对端可冒用他人身份竞选。
            if (!requestIdentityValid(pCtx, pReq->header(), m_config, m_pBackend, "RequestVote", pReq->candidate_id(),
                                      strDetail)) {
                return grpc::Status(grpc::StatusCode::PERMISSION_DENIED, strDetail);
            }
            // 身份先于任期：候选人不是投票成员（被移除节点、learner）时拒绝，且不进入
            // onRequestVote。RaftNode 因此看不到它携带的 term，任期不会被抬高。
            if (!rpcMemberAccepted(m_pBackend, pReq->candidate_id(), true, "RequestVote",
                                   strDetail)) {
                return grpc::Status(grpc::StatusCode::PERMISSION_DENIED, strDetail);
            }
            RequestVoteArgs args;
            args.m_u64Term = pReq->header().term();
            args.m_strCandidateId = pReq->candidate_id();
            args.m_u64LastLogIndex = pReq->last_log_index();
            args.m_u64LastLogTerm = pReq->last_log_term();
            const auto optReply = m_pBackend->onRequestVote(args);
            if (!optReply.has_value()) {
                return grpc::Status(grpc::StatusCode::UNAVAILABLE, "raft 未就绪");
            }
            pRes->set_term(optReply->m_u64Term);
            pRes->set_vote_granted(optReply->m_bVoteGranted);
            return grpc::Status::OK;
        } catch (const std::exception &errorException) {
            raftRpcFailStop("RequestVote", errorException);
        } catch (...) {
            raftRpcFailStop("RequestVote", "unknown");
        }
    }

    grpc::Status AppendEntries(grpc::ServerContext *pCtx,
                               const proto::AppendEntriesRequest *pReq,
                               proto::AppendEntriesResponse *pRes) override {
        try {
            const auto tpStart = std::chrono::steady_clock::now();
            const auto i64RemainingMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                pCtx->deadline() - std::chrono::system_clock::now()).count();
            std::string strDetail;
            // leader_id 必须等于请求头 node_id。
            //
            // - 否则对端可伪造 leader_id 以高 term 下发 AppendEntries 覆盖状态机。
            if (!requestIdentityValid(pCtx, pReq->header(), m_config, m_pBackend, "AppendEntries", pReq->leader_id(),
                                      strDetail)) {
                return grpc::Status(grpc::StatusCode::PERMISSION_DENIED, strDetail);
            }
            // 身份先于任期：非投票成员的 Leader 请求一律拒绝。
            //
            // - 拒绝后不进入 onAppendEntries：不退位、不刷新选举定时器、不追加任何条目。
            if (!rpcMemberAccepted(m_pBackend, pReq->leader_id(), true, "AppendEntries",
                                   strDetail)) {
                return grpc::Status(grpc::StatusCode::PERMISSION_DENIED, strDetail);
            }
            AppendEntriesArgs args;
            args.m_u64Term = pReq->header().term();
            args.m_strLeaderId = pReq->leader_id();
            args.m_u64PrevLogIndex = pReq->prev_log_index();
            args.m_u64PrevLogTerm = pReq->prev_log_term();
            args.m_u64LeaderCommit = pReq->leader_commit();
            for (const proto::LogEntry &entry : pReq->entries()) {
                LogEntry logEntry;
                logEntry.m_u64Term = entry.term();
                logEntry.m_u64Index = entry.index();
                logEntry.m_strPayload = entry.payload();
                args.m_vEntries.push_back(std::move(logEntry));
            }
            const auto tpBackendStart = std::chrono::steady_clock::now();
            const auto optReply = m_pBackend->onAppendEntries(args);
            const auto tpBackendEnd = std::chrono::steady_clock::now();
            Metrics::instance().observeHistogram(
                "sp_node_rpc_handler_seconds", "method=\"AppendEntries\"",
                std::chrono::duration<double>(tpBackendEnd - tpStart).count());
            if (tpBackendEnd - tpStart >= std::chrono::milliseconds(50) || i64RemainingMs < 50) {
                logWarn("engine.raft_append_rpc_slow_handler",
                        {{"node_id", m_config.m_strNodeId},
                         {"prev_index", pReq->prev_log_index()},
                         {"remaining_ms", i64RemainingMs},
                         {"identity_ms", std::chrono::duration_cast<std::chrono::milliseconds>(
                                              tpBackendStart - tpStart).count()},
                         {"backend_ms", std::chrono::duration_cast<std::chrono::milliseconds>(
                                             tpBackendEnd - tpBackendStart).count()}});
            }
            if (!optReply.has_value()) {
                return grpc::Status(grpc::StatusCode::UNAVAILABLE, "raft 未就绪");
            }
            pRes->set_term(optReply->m_u64Term);
            pRes->set_success(optReply->m_bSuccess);
            pRes->set_conflict_index(optReply->m_u64ConflictIndex);
            // 冲突快速回退：回填 conflict_term 与 conflict_first_index。
            //
            // - 对端 Leader 据此一轮跳过整个冲突任期。
            pRes->set_conflict_term(optReply->m_u64ConflictTerm);
            pRes->set_conflict_first_index(optReply->m_u64ConflictFirstIndex);
            pRes->set_has_applied_index(optReply->m_bHasAppliedIndex);
            pRes->set_applied_index(optReply->m_u64AppliedIndex);
            return grpc::Status::OK;
        } catch (const std::exception &errorException) {
            raftRpcFailStop("AppendEntries", errorException);
        } catch (...) {
            raftRpcFailStop("AppendEntries", "unknown");
        }
    }

    grpc::Status InstallSnapshot(grpc::ServerContext *pCtx,
                                 const proto::InstallSnapshotRequest *pReq,
                                 proto::InstallSnapshotResponse *pRes) override {
        try {
            std::string strDetail;
            // leader_id 必须等于请求头 node_id。
            if (!requestIdentityValid(pCtx, pReq->header(), m_config, m_pBackend, "InstallSnapshot", pReq->leader_id(),
                                      strDetail)) {
                return grpc::Status(grpc::StatusCode::PERMISSION_DENIED, strDetail);
            }
            // 身份先于任期，同 RequestVote 与 AppendEntries。
            //
            // - 非投票成员的安装请求一律拒绝，不进入 onInstallSnapshot。
            // - 否则被移除节点可用高 term 的 InstallSnapshot 抬高现集群任期，并截断日志。
            if (!rpcMemberAccepted(m_pBackend, pReq->leader_id(), true, "InstallSnapshot",
                                   strDetail)) {
                return grpc::Status(grpc::StatusCode::PERMISSION_DENIED, strDetail);
            }
            const bool bOk = m_pBackend->onInstallSnapshot(
                pReq->header().term(), pReq->leader_id(), pReq->snapshot_index(),
                pReq->snapshot_term(), pReq->snapshot());
            // 回真实当前任期，不回显请求 term：Leader 收到更高任期才能降级。
            pRes->set_term(m_pBackend->onCurrentTerm());
            pRes->set_success(bOk);
            return grpc::Status::OK;
        } catch (const std::exception &errorException) {
            raftRpcFailStop("InstallSnapshot", errorException);
        } catch (...) {
            raftRpcFailStop("InstallSnapshot", "unknown");
        }
    }

    grpc::Status InstallSnapshotChunked(grpc::ServerContext *pCtx,
                                        const proto::InstallSnapshotChunkedRequest *pReq,
                                        proto::InstallSnapshotResponse *pRes) override {
        try {
            std::string strDetail;
            // leader_id 必须等于请求头 node_id。
            if (!requestIdentityValid(pCtx, pReq->header(), m_config, m_pBackend, "InstallSnapshotChunked", pReq->leader_id(),
                                      strDetail)) {
                return grpc::Status(grpc::StatusCode::PERMISSION_DENIED, strDetail);
            }
            // 分块路径同样先判身份：接收会话会按块推进 term，非成员不得借此抬高任期。
            if (!rpcMemberAccepted(m_pBackend, pReq->leader_id(), true,
                                   "InstallSnapshotChunked", strDetail)) {
                return grpc::Status(grpc::StatusCode::PERMISSION_DENIED, strDetail);
            }
            SnapshotChunkMessage msg;
            msg.m_strLeaderId = pReq->leader_id();
            msg.m_u64Term = pReq->header().term();
            msg.m_u64SnapshotIndex = pReq->snapshot_index();
            msg.m_u64SnapshotTerm = pReq->snapshot_term();
            msg.m_u64TotalSize = pReq->total_size();
            msg.m_strTotalSha256 = pReq->total_sha256();
            msg.m_u64Offset = pReq->offset();
            msg.m_bDone = pReq->done();
            msg.m_strChunkData = pReq->chunk_data();
            msg.m_u32Format = pReq->format();
            msg.m_strConfJson = pReq->conf();
            // 接收端无开关，兼容该请求形状（§5.6.5）。
            // 中间块的 success 只表示该块接收成功，不代表安装完成。
            const bool bOk = m_pBackend->onInstallSnapshotChunked(msg);
            pRes->set_term(m_pBackend->onCurrentTerm());
            pRes->set_success(bOk);
            return grpc::Status::OK;
        } catch (const std::exception &errorException) {
            raftRpcFailStop("InstallSnapshotChunked", errorException);
        } catch (...) {
            raftRpcFailStop("InstallSnapshotChunked", "unknown");
        }
    }

private:
    Config m_config;
    NodeRpcBackend *m_pBackend;
};

class ChunkService final : public proto::ChunkService::Service {
public:
    ChunkService(const Config &config, NodeRpcBackend *pBackend)
        : m_config(config), m_pBackend(pBackend) {}

    grpc::Status PrepareChunk(grpc::ServerContext *pCtx, const proto::PrepareChunkRequest *pReq,
                              proto::PrepareChunkResponse *pRes) override {
        std::string strDetail;
        if (!requestIdentityValid(pCtx, pReq->header(), m_config, m_pBackend, "PrepareChunk", std::string(), strDetail)) {
            return grpc::Status(grpc::StatusCode::PERMISSION_DENIED, strDetail);
        }
        // 该 RPC 只做鉴权，总是回就绪：一致性校验在 ReplicateChunk 落盘时由摘要保证。
        pRes->set_ready(true);
        return grpc::Status::OK;
    }

    grpc::Status ReplicateChunk(grpc::ServerContext *pCtx,
                                const proto::ReplicateChunkRequest *pReq,
                                proto::ReplicateChunkResponse *pRes) override {
        try {
            std::string strDetail;
            if (!requestIdentityValid(pCtx, pReq->header(), m_config, m_pBackend, "ReplicateChunk", std::string(), strDetail)) {
                return grpc::Status(grpc::StatusCode::PERMISSION_DENIED, strDetail);
            }
            // 被移出集群的节点不得再接收副本。
            //
            // - 否则移除只停了投票，数据面仍在往一台已判定不可用的机器写，落盘内容也不会
            //   进入任何合法的副本集。
            // - 以本机 ID 走同一条成员判定：已提交配置说不是成员就拒绝；无成员视图时退回
            //   静态配置，本机必然在自己的配置表里，单节点部署不受影响。
            if (!rpcHeaderNodeAccepted(m_config, m_pBackend, m_config.m_strNodeId)) {
                return grpc::Status(grpc::StatusCode::PERMISSION_DENIED,
                                    "本节点已不是集群成员，拒绝接收副本");
            }
            const std::string &strData = pReq->data();
            const std::string strChunkId = pReq->chunk().chunk_id();
            const std::string strDeclared = pReq->chunk().sha256();
            // 服务端自行校验，不信任发送方声明。
            //
            // - chunk_id 必须是 64 位十六进制；声明长度与 sha256 必须与实际字节一致。
            // - 否则伪造或损坏的数据会被落盘并回报为 durable。
            // - 已有文件是否可信由 ChunkStore 落盘时核对摘要决定。
            if (!isHexSha256(strChunkId)) {
                pRes->set_durable(false);
                pRes->set_detail("非法 chunk_id");
                return grpc::Status::OK;
            }
            if (pReq->chunk().length() != strData.size()) {
                pRes->set_durable(false);
                pRes->set_detail("声明长度与数据不符");
                return grpc::Status::OK;
            }
            if (!strDeclared.empty() && strDeclared != strChunkId) {
                pRes->set_durable(false);
                pRes->set_detail("声明摘要与 chunk_id 不符");
                return grpc::Status::OK;
            }
            if (sha256Hex(strData) != strChunkId) {
                pRes->set_durable(false);
                pRes->set_detail("数据摘要与 chunk_id 不符");
                return grpc::Status::OK;
            }
            std::string strError;
            const ReplicaWriteStatus eStatus = m_pBackend->onStoreReplicaChunk(
                strChunkId, pReq->chunk().generation(), strData.data(), strData.size(), strError);
            pRes->set_durable(eStatus == ReplicaWriteStatus::kDurable);
            // 容量不足单独回报，供发送端把最终 HTTP 区分为 507，不要一律回 503。
            pRes->set_insufficient_storage(eStatus == ReplicaWriteStatus::kInsufficientStorage);
            pRes->set_detail(strError);
            return grpc::Status::OK;
        } catch (const std::exception &errorException) {
            // 落盘与校验异常只影响这一次复制。
            //
            // - 回可重试状态码，发送端映射为 kUnavailable 并保留重试。
            // - 不伪造 durable，也不终止进程。
            return chunkRpcFailed("ReplicateChunk", pReq->chunk().chunk_id(),
                                  grpc::StatusCode::UNAVAILABLE, errorException.what());
        } catch (...) {
            return chunkRpcFailed("ReplicateChunk", pReq->chunk().chunk_id(),
                                  grpc::StatusCode::UNAVAILABLE, "unknown exception");
        }
    }

    grpc::Status WriteReportBlobStageChunk(
        grpc::ServerContext *pCtx, const proto::ReportBlobStageWriteRequest *pReq,
        proto::ReportBlobStageWriteResponse *pRes) override {
        try {
            std::string strDetail;
            if (!requestIdentityValid(pCtx, pReq->header(), m_config, m_pBackend,
                                      "WriteReportBlobStageChunk", std::string(),
                                      strDetail)) {
                return grpc::Status(grpc::StatusCode::PERMISSION_DENIED, strDetail);
            }
            if (!rpcHeaderNodeAccepted(m_config, m_pBackend, m_config.m_strNodeId)) {
                return grpc::Status(grpc::StatusCode::PERMISSION_DENIED,
                                    "本节点已不是集群成员，拒绝接收副本");
            }
            const std::string &strData = pReq->data();
            if (pReq->request_id().empty() ||
                !lineage_report_ownership::detail::isHex32(pReq->project_id()) ||
                !lineage_report_ownership::detail::isHex32(pReq->query_id()) ||
                !lineage_report_ownership::detail::isHex32(pReq->blob_id()) ||
                pReq->stage_generation() == 0 ||
                !isHexSha256(pReq->chunk_id()) || pReq->generation() == 0 ||
                pReq->length() != strData.size() ||
                pReq->length() > lineage_report_ownership::kReportMaxBytes ||
                sha256Hex(strData) != pReq->chunk_id() ||
                pReq->placement_state().empty() || pReq->frozen_targets().empty() ||
                pReq->length() > kMaxChunkBytes ||
                pReq->frozen_targets_size() >
                    static_cast<int>(lineage_report_ownership::kMaxReplicasPerBlock)) {
                pRes->set_status(proto::ReportBlobStageWriteResponse::STATUS_CONFLICT);
                pRes->set_detail("invalid_report_blob_stage_request");
                return grpc::Status::OK;
            }
            ReportBlobStageWriteRequest request;
            request.m_strRequestId = pReq->request_id();
            request.m_strProjectId = pReq->project_id();
            request.m_strQueryId = pReq->query_id();
            request.m_strBlobId = pReq->blob_id();
            request.m_u64StageGeneration = pReq->stage_generation();
            request.m_strChunkId = pReq->chunk_id();
            request.m_u64Generation = pReq->generation();
            request.m_u64Length = pReq->length();
            request.m_strData = strData;
            request.m_u64PlacementEpoch = pReq->placement_epoch();
            request.m_strPlacementState = pReq->placement_state();
            request.m_vFrozenTargets.assign(pReq->frozen_targets().begin(),
                                             pReq->frozen_targets().end());
            const ReportBlobStageWriteResult result =
                m_pBackend->onStoreReportBlobStageChunk(request);
            switch (result.m_eStatus) {
                case ReportBlobStageWriteStatus::kDurableExisting:
                    pRes->set_status(
                        proto::ReportBlobStageWriteResponse::STATUS_DURABLE_EXISTING);
                    break;
                case ReportBlobStageWriteStatus::kDurableFresh:
                    pRes->set_status(
                        proto::ReportBlobStageWriteResponse::STATUS_DURABLE_FRESH);
                    break;
                case ReportBlobStageWriteStatus::kConflict:
                    pRes->set_status(
                        proto::ReportBlobStageWriteResponse::STATUS_CONFLICT);
                    break;
                case ReportBlobStageWriteStatus::kInsufficientStorage:
                    pRes->set_status(
                        proto::ReportBlobStageWriteResponse::STATUS_INSUFFICIENT_STORAGE);
                    break;
                case ReportBlobStageWriteStatus::kUnavailable:
                    pRes->set_status(
                        proto::ReportBlobStageWriteResponse::STATUS_UNAVAILABLE);
                    break;
            }
            pRes->set_durable(result.m_bDurable);
            pRes->set_fresh_creation_proven(result.m_bFreshCreationProven);
            pRes->set_observed_under_physical_lock(
                result.m_bObservedUnderPhysicalLock);
            pRes->set_no_existing_file_or_tag_before_create(
                result.m_bNoExistingFileOrTagBeforeCreate);
            pRes->set_fresh_create(result.m_bFreshCreate);
            pRes->set_bytes_verified(result.m_bBytesVerified);
            pRes->set_chunk_id(result.m_strChunkId);
            pRes->set_generation(result.m_u64Generation);
            pRes->set_length(result.m_u64Length);
            pRes->set_detail(result.m_strDetail);
            return grpc::Status::OK;
        } catch (const std::exception &errorException) {
            return chunkRpcFailed("WriteReportBlobStageChunk", pReq->chunk_id(),
                                  grpc::StatusCode::UNAVAILABLE, errorException.what());
        } catch (...) {
            return chunkRpcFailed("WriteReportBlobStageChunk", pReq->chunk_id(),
                                  grpc::StatusCode::UNAVAILABLE, "unknown exception");
        }
    }

    grpc::Status CommitChunk(grpc::ServerContext *pCtx, const proto::CommitChunkRequest *pReq,
                             proto::CommitChunkResponse *pRes) override {
        std::string strDetail;
        if (!requestIdentityValid(pCtx, pReq->header(), m_config, m_pBackend, "CommitChunk", std::string(), strDetail)) {
            return grpc::Status(grpc::StatusCode::PERMISSION_DENIED, strDetail);
        }
        // 块的可见性只由 Raft 状态机推进。此处只确认收到，不改本地可见性（§3）。
        pRes->set_ok(true);
        return grpc::Status::OK;
    }

    grpc::Status ReadChunk(grpc::ServerContext *pCtx, const proto::ReadChunkRequest *pReq,
                           proto::ReadChunkResponse *pRes) override {
        try {
            std::string strDetail;
            if (!requestIdentityValid(pCtx, pReq->header(), m_config, m_pBackend, "ReadChunk", std::string(), strDetail)) {
                return grpc::Status(grpc::StatusCode::PERMISSION_DENIED, strDetail);
            }
            std::string strOut;
            std::string strError;
            const bool bOk = m_pBackend->onReadReplicaChunk(pReq->chunk_id(), pReq->offset(),
                                                            pReq->length(), strOut, strError);
            pRes->set_ok(bOk);
            pRes->set_data(strOut);
            pRes->set_detail(strError);
            return grpc::Status::OK;
        } catch (const std::exception &errorException) {
            // 本地读盘异常属于服务端故障，不是块不存在。
            //
            // - 回 INTERNAL，调用方按不可用回退到其它副本。
            // - 不把异常降级成正常的 ok=false 应答。
            return chunkRpcFailed("ReadChunk", pReq->chunk_id(), grpc::StatusCode::INTERNAL,
                                  errorException.what());
        } catch (...) {
            return chunkRpcFailed("ReadChunk", pReq->chunk_id(), grpc::StatusCode::INTERNAL,
                                  "unknown exception");
        }
    }

    grpc::Status DeleteChunk(grpc::ServerContext *pCtx, const proto::DeleteChunkRequest *pReq,
                             proto::DeleteChunkResponse *pRes) override {
        try {
            std::string strDetail;
            if (!requestIdentityValid(pCtx, pReq->header(), m_config, m_pBackend, "DeleteChunk", std::string(), strDetail)) {
                return grpc::Status(grpc::StatusCode::PERMISSION_DENIED, strDetail);
            }
            // 删除授权只由接收端状态机裁决，失败必须回报是否可重试。
            //
            // - 落后的 Follower 墓碑尚未 apply，要让发送侧保留意图、追平后重试。
            std::string strVerdict;
            const ReplicaDeleteStatus eVerdict = pReq->placement_epoch() != 0
                ? m_pBackend->onRetirePlacementReplica(pReq->chunk_id(), pReq->generation(), pReq->placement_epoch())
                : m_pBackend->onDeleteReplicaChunkClassified(pReq->chunk_id(), pReq->generation(), strVerdict);
            pRes->set_ok(eVerdict == ReplicaDeleteStatus::kDeleted);
            pRes->set_retryable(eVerdict == ReplicaDeleteStatus::kRetryable ||
                                eVerdict == ReplicaDeleteStatus::kIoError);
            pRes->set_detail(strVerdict);
            return grpc::Status::OK;
        } catch (const std::exception &errorException) {
            // 删除中的异常（锁内文件操作、墓碑解析）没有裁决结果。
            //
            // - 回 UNAVAILABLE，发送端按传输失败处理。
            // - 发送端保留删除意图重试，不会误判为已清除。
            return chunkRpcFailed("DeleteChunk", pReq->chunk_id(),
                                  grpc::StatusCode::UNAVAILABLE, errorException.what());
        } catch (...) {
            return chunkRpcFailed("DeleteChunk", pReq->chunk_id(),
                                  grpc::StatusCode::UNAVAILABLE, "unknown exception");
        }
    }

    grpc::Status RetireChunkGeneration(grpc::ServerContext *pCtx,
                                       const proto::RetireChunkGenerationRequest *pReq,
                                       proto::RetireChunkGenerationResponse *pRes) override {
        try {
            // 鉴权沿用节点鉴权：集群 ID、证书身份、请求头 node_id。
            //
            // - 鉴权失败直接回 PERMISSION_DENIED，发送端按传输错误处理，结果算未确认。
            std::string strDetail;
            if (!requestIdentityValid(pCtx, pReq->header(), m_config, m_pBackend, "RetireChunkGeneration", std::string(), strDetail)) {
                return grpc::Status(grpc::StatusCode::PERMISSION_DENIED, strDetail);
            }
            std::string strReason;
            const ChunkRetireOutcome eOutcome = m_pBackend->onRetireChunkGeneration(
                pReq->chunk_id(), pReq->generation(), pReq->task_digest(), strReason);
            // 应答必须回填请求字段与处理节点：发送端逐字段核对，任一不符即未确认。
            pRes->set_chunk_id(pReq->chunk_id());
            pRes->set_generation(pReq->generation());
            pRes->set_task_digest(pReq->task_digest());
            pRes->set_node_id(m_config.m_strNodeId);
            switch (eOutcome) {
                case ChunkRetireOutcome::kDeleted:
                    pRes->set_result(proto::CHUNK_RETIRE_RESULT_DELETED);
                    break;
                case ChunkRetireOutcome::kAlreadyAbsent:
                    pRes->set_result(proto::CHUNK_RETIRE_RESULT_ALREADY_ABSENT);
                    break;
                case ChunkRetireOutcome::kNewerPreserved:
                    pRes->set_result(proto::CHUNK_RETIRE_RESULT_NEWER_PRESERVED);
                    break;
                case ChunkRetireOutcome::kRetry:
                    pRes->set_result(proto::CHUNK_RETIRE_RESULT_RETRY);
                    pRes->set_reason(strReason);
                    break;
                case ChunkRetireOutcome::kUnknown:
                default:
                    // 后端返回 UNKNOWN 不是确认，明确回 RETRY，不把枚举 0 发出去。
                    pRes->set_result(proto::CHUNK_RETIRE_RESULT_RETRY);
                    pRes->set_reason(kChunkRetireReasonStateConflict);
                    break;
            }
            return grpc::Status::OK;
        } catch (const std::exception &errorException) {
            // 退役过程同样有本地文件 IO：异常即未确认，发送端保留任务重试。
            return chunkRpcFailed("RetireChunkGeneration", pReq->chunk_id(),
                                  grpc::StatusCode::UNAVAILABLE, errorException.what());
        } catch (...) {
            return chunkRpcFailed("RetireChunkGeneration", pReq->chunk_id(),
                                  grpc::StatusCode::UNAVAILABLE, "unknown exception");
        }
    }

private:
    Config m_config;
    NodeRpcBackend *m_pBackend;
};

class ControlService final : public proto::ControlService::Service {
public:
    ControlService(const Config &config, NodeRpcBackend *pBackend)
        : m_config(config), m_pBackend(pBackend) {}

    grpc::Status ReadIndex(grpc::ServerContext *pCtx, const proto::ReadIndexRequest *pReq,
                           proto::ReadIndexResponse *pRes) override {
        std::string strDetail;
        if (!requestIdentityValid(pCtx, pReq->header(), m_config, m_pBackend, "ReadIndex", std::string(), strDetail)) {
            return grpc::Status(grpc::StatusCode::PERMISSION_DENIED, strDetail);
        }
        uint64_t u64CommitIndex = 0;
        std::string strLeaderId;
        const bool bOk = m_pBackend->onReadIndex(u64CommitIndex, strLeaderId);
        pRes->set_ok(bOk);
        pRes->set_commit_index(u64CommitIndex);
        pRes->set_leader_id(strLeaderId);
        return grpc::Status::OK;
    }

    grpc::Status Membership(grpc::ServerContext *pCtx, const proto::MembershipRequest *pReq,
                            proto::MembershipResponse *pRes) override {
        std::string strDetail;
        if (!requestIdentityValid(pCtx, pReq->header(), m_config, m_pBackend, "Membership", std::string(), strDetail)) {
            return grpc::Status(grpc::StatusCode::PERMISSION_DENIED, strDetail);
        }
        std::string strLeaderId;
        for (const NodeRecord &record : m_pBackend->onMembership(strLeaderId)) {
            proto::NodeInfo *pNode = pRes->add_nodes();
            pNode->set_node_id(record.m_strNodeId);
            pNode->set_endpoint(record.m_strEndpoint);
            pNode->set_state(record.m_strState);
            pNode->set_voter(record.m_bVoter);
        }
        pRes->set_leader_id(strLeaderId);
        // 命令版本与滚动升级（§5.8.4）：上报本节点支持的最高命令版本。
        //
        // - Leader 的提交侧门控据此判定新命令能否安全发到所有节点。
        pRes->set_command_version(m_pBackend->onCommandVersion());
        // 快照能力协商：最大快照格式、是否支持分块 RPC、CF schema 版本分别上报。
        //
        // - 与命令版本 cv 独立：cv 只表示命令集，不能代替快照能力协商。
        const SnapshotCapabilities caps = m_pBackend->onSnapshotCapabilities();
        pRes->set_max_snapshot_format(caps.m_u32MaxFormat);
        pRes->set_supports_chunked_snapshot(caps.m_bSupportsChunked);
        pRes->set_cf_schema_version(caps.m_u32CfSchemaVersion);
        // 成员配置只上报已提交配置，无成员视图时不填任何字段。
        //
        // - 未填的字段保持 proto3 默认值 0 与空列表。
        // - 旧字段 nodes 与 leader_id 的语义不受影响。
        // - 旧接收方忽略未知字段。
        const MembershipConfView conf = m_pBackend->onMembershipConf();
        if (conf.m_bAvailable) {
            pRes->set_conf_index(conf.m_u64ConfIndex);
            pRes->set_committed_conf_index(conf.m_u64CommittedConfIndex);
            for (const std::string &strVoter : conf.m_vVoters) {
                pRes->add_voters(strVoter);
            }
            for (const std::string &strLearner : conf.m_vLearners) {
                pRes->add_learners(strLearner);
            }
        }
        // 自动 Placement 容量采样：本节点只报告自己的数据根容量。响应方显式填写自己的
        // node_id，供 Leader 做身份绑定核对；字段不可用时保持 valid=false。
        const MembershipCapacitySample capacity = m_pBackend->onMembershipCapacity();
        pRes->set_capacity_node_id(capacity.m_strNodeId);
        pRes->set_capacity_available_bytes(capacity.m_u64AvailableBytes);
        pRes->set_capacity_capacity_bytes(capacity.m_u64CapacityBytes);
        pRes->set_capacity_valid(capacity.m_bValid);
        pRes->set_capacity_filesystem_id(capacity.m_strFilesystemId);
        return grpc::Status::OK;
    }

    grpc::Status Propose(grpc::ServerContext *pCtx, const proto::ProposeRequest *pReq,
                         proto::ProposeResponse *pRes) override {
        std::string strDetail;
        if (!requestIdentityValid(pCtx, pReq->header(), m_config, m_pBackend, "Propose", std::string(), strDetail)) {
            return grpc::Status(grpc::StatusCode::PERMISSION_DENIED, strDetail);
        }
        // 身份先于任期：非成员（含被移除节点）不得向本节点转发写入。
        //
        // - learner 属成员，仍可转发；learner 不服务客户端写入由引擎侧另行判定。
        if (!rpcMemberAccepted(m_pBackend, pReq->header().node_id(), false, "Propose",
                               strDetail)) {
            return grpc::Status(grpc::StatusCode::PERMISSION_DENIED, strDetail);
        }
        uint64_t u64Index = 0;
        std::string strResult;
        std::string strLeaderId;
        const bool bOk =
            m_pBackend->onPropose(pReq->command(), u64Index, strResult, strLeaderId);
        pRes->set_committed(bOk);
        pRes->set_index(u64Index);
        pRes->set_result(strResult);
        pRes->set_leader_id(strLeaderId);
        return grpc::Status::OK;
    }

    grpc::Status HandoffMembership(grpc::ServerContext *pCtx,
                                     const proto::HandoffMembershipRequest *pReq,
                                     proto::HandoffMembershipResponse *pRes) override {
        std::string strDetail;
        if (!requestIdentityValid(pCtx, pReq->header(), m_config, m_pBackend,
                                  "HandoffMembership", std::string(), strDetail)) {
            return grpc::Status(grpc::StatusCode::PERMISSION_DENIED, strDetail);
        }
        MembershipHandoffRequest request;
        request.m_strAdminOpId = pReq->admin_op_id();
        request.m_strOp = pReq->op();
        request.m_vVoters.assign(pReq->voters().begin(), pReq->voters().end());
        request.m_vLearners.assign(pReq->learners().begin(), pReq->learners().end());
        request.m_bHasExpectedConfIndex = pReq->has_expected_conf_index();
        request.m_u64ExpectedConfIndex = pReq->expected_conf_index();
        request.m_bHasReplacement = pReq->has_replacement();
        if (pReq->has_replacement()) {
            request.m_strReplacementRetired = pReq->replacement().retired();
            request.m_strReplacementTarget = pReq->replacement().target();
            request.m_u64ReplacementExpectedConfIndex =
                pReq->replacement().expected_conf_index();
        }
        const MembershipHandoffResponse response =
            m_pBackend->onHandoffMembership(request);
        pRes->set_term(response.m_u64Term);
        pRes->set_accepted(response.m_bAccepted);
        pRes->set_retryable(response.m_bRetryable);
        pRes->set_conf_index(response.m_u64ConfIndex);
        pRes->set_leader_id(response.m_strLeaderId);
        pRes->set_error_code(response.m_strErrorCode);
        pRes->set_detail(response.m_strDetail);
        return grpc::Status::OK;
    }

    grpc::Status QueryPlacement(grpc::ServerContext *pCtx,
                                const proto::PlacementQueryRequest *pReq,
                                proto::PlacementQueryResponse *pRes) override {
        std::string strDetail;
        if (!requestIdentityValid(pCtx, pReq->header(), m_config, m_pBackend, "QueryPlacement", std::string(), strDetail)) {
            return grpc::Status(grpc::StatusCode::PERMISSION_DENIED, strDetail);
        }
        for (const std::string &strNode : m_pBackend->onQueryPlacement(pReq->pg_id())) {
            pRes->add_replica_nodes(strNode);
        }
        pRes->set_pg_id(pReq->pg_id());
        return grpc::Status::OK;
    }

private:
    Config m_config;
    NodeRpcBackend *m_pBackend;
};

class RepairService final : public proto::RepairService::Service {
public:
    RepairService(const Config &config, NodeRpcBackend *pBackend)
        : m_config(config), m_pBackend(pBackend) {}

    grpc::Status ExchangeDigest(grpc::ServerContext *pCtx,
                                const proto::ExchangeDigestRequest *pReq,
                                proto::ExchangeDigestResponse *pRes) override {
        std::string strDetail;
        if (!requestIdentityValid(pCtx, pReq->header(), m_config, m_pBackend, "ExchangeDigest", std::string(), strDetail)) {
            return grpc::Status(grpc::StatusCode::PERMISSION_DENIED, strDetail);
        }
        if (pReq->digests_size() > static_cast<int>(kMaxRepairDigests)) {
            return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "摘要清单超过上限");
        }
        std::vector<ChunkDigestInfo> vDigests;
        vDigests.reserve(static_cast<size_t>(pReq->digests_size()));
        for (const proto::ChunkDigest &item : pReq->digests()) {
            ChunkDigestInfo digest;
            digest.m_strChunkId = item.chunk_id();
            digest.m_u64Length = item.length();
            digest.m_strSha256 = item.sha256();
            digest.m_u64Generation = item.generation();
            vDigests.push_back(std::move(digest));
        }
        std::vector<ChunkDigestInfo> vMissing;
        if (!m_pBackend->onExchangeDigest(pReq->pg_id(), vDigests, vMissing)) {
            return grpc::Status(grpc::StatusCode::UNAVAILABLE, "摘要交换不可用");
        }
        for (const ChunkDigestInfo &digest : vMissing) {
            proto::ChunkDigest *pDigest = pRes->add_missing();
            pDigest->set_chunk_id(digest.m_strChunkId);
            pDigest->set_length(digest.m_u64Length);
            pDigest->set_sha256(digest.m_strSha256);
            pDigest->set_generation(digest.m_u64Generation);
        }
        pRes->set_term(m_pBackend->onCurrentTerm());
        return grpc::Status::OK;
    }

    grpc::Status ClaimRepairTask(grpc::ServerContext *pCtx,
                                 const proto::RepairTaskRequest *pReq,
                                 proto::RepairTaskResponse *pRes) override {
        std::string strDetail;
        if (!requestIdentityValid(pCtx, pReq->header(), m_config, m_pBackend, "ClaimRepairTask", std::string(), strDetail)) {
            return grpc::Status(grpc::StatusCode::PERMISSION_DENIED, strDetail);
        }
        if (!isHexSha256(pReq->chunk_id()) || pReq->generation() == 0) {
            return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "修复任务参数非法");
        }
        const auto optResult = pReq->resumable()
            ? m_pBackend->onClaimRepairTaskResumable(pReq->pg_id(), pReq->chunk_id(), pReq->generation(), pReq->source_node(), pReq->header().node_id())
            : m_pBackend->onClaimRepairTask(pReq->pg_id(), pReq->chunk_id(), pReq->generation(), pReq->source_node(), pReq->header().node_id());
        if (!optResult.has_value()) {
            // 非 Leader / 引擎未就绪：让调用方重试或重定向，不伪造"已拒绝任务"。
            return grpc::Status(grpc::StatusCode::UNAVAILABLE, "修复任务领取不可用");
        }
        pRes->set_term(m_pBackend->onCurrentTerm());
        pRes->set_accepted(optResult->m_bAccepted);
        pRes->set_detail(optResult->m_strDetail);
        pRes->set_task_id(optResult->m_strTaskId);
        pRes->set_source_node(optResult->m_strSourceNode);
        pRes->set_lease_expires_ms(optResult->m_i64LeaseExpiresMs);
        pRes->set_generation(optResult->m_u64Generation);
        pRes->set_completed_bytes(optResult->m_u64CompletedBytes);
        pRes->set_lease_epoch(optResult->m_u64LeaseEpoch);
        pRes->set_supports_resume(optResult->m_bSupportsResume);
        return grpc::Status::OK;
    }

    grpc::Status ReportRepairProgress(grpc::ServerContext *pCtx,
                                      const proto::RepairProgressRequest *pReq,
                                      proto::RepairProgressResponse *pRes) override {
        std::string strDetail;
        if (!requestIdentityValid(pCtx, pReq->header(), m_config, m_pBackend, "ReportRepairProgress", std::string(), strDetail)) {
            return grpc::Status(grpc::StatusCode::PERMISSION_DENIED, strDetail);
        }
        if (pReq->task_id().empty() || pReq->task_id().size() > 512) {
            return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "修复任务 ID 非法");
        }
        const auto optResult = pReq->lease_epoch() != 0 || pReq->progress_only()
            ? m_pBackend->onReportRepairCheckpoint(pReq->task_id(), pReq->success(), pReq->detail(),
                pReq->header().node_id(), pReq->completed_bytes(), pReq->lease_epoch(), pReq->progress_only())
            : m_pBackend->onReportRepairProgress(pReq->task_id(), pReq->success(), pReq->detail(), pReq->header().node_id());
        if (!optResult.has_value()) {
            return grpc::Status(grpc::StatusCode::UNAVAILABLE, "修复回报不可用");
        }
        pRes->set_term(m_pBackend->onCurrentTerm());
        pRes->set_recorded(optResult->m_bRecorded);
        pRes->set_next_retry_ms(optResult->m_i64NextRetryMs);
        return grpc::Status::OK;
    }

private:
    Config m_config;
    NodeRpcBackend *m_pBackend;
};

}  // namespace

bool rpcHeaderNodeAccepted(const Config &config, const NodeRpcBackend *pBackend,
                           const std::string &strNodeId) {
    // 成员身份的权威来源是已提交的 Raft 配置。
    //
    // - 静态 CLUSTER_NODES 只在后端没有成员视图时兜底。
    // - 否则成员变更后，已进入已提交 conf 的新成员仍会在这一层被拒，读路径持续 503。
    if (pBackend != nullptr) {
        const std::optional<bool> optMember = pBackend->onIsMember(strNodeId);
        if (optMember.has_value()) {
            if (!*optMember) {
                Metrics::instance().increment("sp_raft_non_member_rpc_rejected_total");
                logWarn("engine.raft_non_member_rpc_rejected",
                        {{"method", "header"}, {"from_node_id", strNodeId}});
            }
            return *optMember;
        }
    }
    if (!config.m_vClusterNodes.empty() &&
        std::find(config.m_vClusterNodes.begin(), config.m_vClusterNodes.end(), strNodeId) ==
            config.m_vClusterNodes.end()) {
        logWarn("engine.raft_non_member_rpc_rejected",
                {{"method", "header_config"}, {"from_node_id", strNodeId}});
        return false;
    }
    return true;
}

struct NodeRpcServer::Impl {
    std::unique_ptr<grpc::Server> m_upServer;
    std::unique_ptr<RaftTransportService> m_upRaft;
    std::unique_ptr<ChunkService> m_upChunk;
    std::unique_ptr<ControlService> m_upControl;
    std::unique_ptr<RepairService> m_upRepair;
};

NodeRpcServer::NodeRpcServer(const Config &pConfig, NodeRpcBackend *pBackend)
    : m_upImpl(std::make_unique<Impl>()), m_config(pConfig), m_pBackend(pBackend) {}

NodeRpcServer::~NodeRpcServer() { stop(); }

bool NodeRpcServer::start(std::string &strError) {
    if (m_pBackend == nullptr) {
        strError = "缺少 RPC 后端";
        return false;
    }
    try {
        m_upImpl->m_upRaft = std::make_unique<RaftTransportService>(m_config, m_pBackend);
        m_upImpl->m_upChunk = std::make_unique<ChunkService>(m_config, m_pBackend);
        m_upImpl->m_upControl = std::make_unique<ControlService>(m_config, m_pBackend);
        m_upImpl->m_upRepair = std::make_unique<RepairService>(m_config, m_pBackend);
        grpc::ServerBuilder builder;
        // 服务端收发上限必须与客户端（channelArgs()）一致。
        //
        // - 客户端按 kMaxChunkBytes + 1 MiB 发送，服务端默认只收 4 MiB。
        // - 不一致时大块复制与全量快照会被服务端直接拒收，两侧都显式设置同一个上限。
        builder.SetMaxReceiveMessageSize(static_cast<int>(kMaxChunkBytes + (1 << 20)));
        builder.SetMaxSendMessageSize(static_cast<int>(kMaxChunkBytes + (1 << 20)));
        const std::string strAddress =
            m_config.m_strNodeRpcAddress + ":" + std::to_string(m_config.m_nNodeRpcPort);
        builder.AddListeningPort(strAddress, serverCredentials(m_config));
        builder.RegisterService(m_upImpl->m_upRaft.get());
        builder.RegisterService(m_upImpl->m_upChunk.get());
        builder.RegisterService(m_upImpl->m_upControl.get());
        builder.RegisterService(m_upImpl->m_upRepair.get());
        m_upImpl->m_upServer = builder.BuildAndStart();
        if (m_upImpl->m_upServer == nullptr) {
            strError = "节点 RPC 监听失败: " + strAddress;
            return false;
        }
        logInfo("engine.node_rpc_listen", {{"address", strAddress},
                                           {"tls", m_config.m_strNodeCert.empty() ? "off" : "on"}});
        return true;
    } catch (const std::exception &errorException) {
        strError = errorException.what();
        return false;
    }
}

void NodeRpcServer::stop() {
    if (m_upImpl != nullptr && m_upImpl->m_upServer != nullptr) {
        m_upImpl->m_upServer->Shutdown();
        m_upImpl->m_upServer.reset();
    }
}

bool nodeRpcAvailable() { return true; }

}  // namespace engine
}  // namespace sp

#else  // !SP_HAVE_NODE_RPC

// 无 gRPC 依赖：给出可链接的空实现，引擎退化为单节点（复制直接跳过）。
namespace sp {
namespace engine {

struct NodeRpcTransport::Impl {};

NodeRpcTransport::NodeRpcTransport(const Config &pConfig) : m_config(pConfig) {}
NodeRpcTransport::~NodeRpcTransport() = default;

std::optional<RequestVoteReply> NodeRpcTransport::requestVote(const std::string &,
                                                              const RequestVoteArgs &) {
    return std::nullopt;
}
std::optional<AppendEntriesReply> NodeRpcTransport::appendEntries(const std::string &,
                                                                  const AppendEntriesArgs &) {
    return std::nullopt;
}
std::optional<InstallSnapshotReply> NodeRpcTransport::installSnapshot(
    const std::string &, uint64_t, const std::string &, uint64_t, uint64_t,
    const std::string &) {
    return std::nullopt;
}
std::optional<InstallSnapshotReply> NodeRpcTransport::installSnapshotChunked(
    const std::string &, const SnapshotChunkMessage &) {
    return std::nullopt;
}
std::optional<SnapshotCapabilities> NodeRpcTransport::membershipSnapshotCapabilities(
    const std::string &) {
    return std::nullopt;
}
ReplicaWriteStatus NodeRpcTransport::writeChunk(const std::string &, const std::string &,
                                               uint64_t, const char *, uint64_t) {
    return ReplicaWriteStatus::kUnavailable;
}
std::optional<uint64_t> NodeRpcTransport::readIndex(const std::string &) {
    return std::nullopt;
}
std::optional<uint64_t> NodeRpcTransport::membershipCommandVersion(const std::string &) {
    return std::nullopt;
}
std::optional<MembershipCapacitySample> NodeRpcTransport::membershipCapacitySample(
    const std::string &) {
    return std::nullopt;
}
std::optional<std::pair<uint64_t, std::string>> NodeRpcTransport::propose(
    const std::string &, const std::string &) {
    return std::nullopt;
}
std::optional<MembershipHandoffResponse> NodeRpcTransport::handoffMembership(
    const std::string &, const MembershipHandoffRequest &) {
    return std::nullopt;
}
std::optional<std::string> NodeRpcTransport::readChunk(const std::string &, const std::string &,
                                                       uint64_t, uint64_t) {
    return std::nullopt;
}
std::optional<std::vector<ChunkDigestInfo>> NodeRpcTransport::exchangeDigest(
    const std::string &, uint32_t, const std::vector<ChunkDigestInfo> &) {
    return std::nullopt;
}
std::optional<RepairClaimResult> NodeRpcTransport::claimRepairTask(
    const std::string &, uint32_t, const std::string &, uint64_t, const std::string &, bool) {
    return std::nullopt;
}
std::optional<RepairProgressResult> NodeRpcTransport::reportRepairProgress(
    const std::string &, const std::string &, bool, const std::string &, uint64_t, uint64_t, bool) {
    return std::nullopt;
}
ReplicaDeleteStatus NodeRpcTransport::deleteChunkClassified(const std::string &,
                                                            const std::string &,
                                                            uint64_t,
                                                            std::string *, uint64_t) {
    // 本构建无节点 RPC：删除请求发不出去，调用方必须保留删除意图重试。
    return ReplicaDeleteStatus::kRetryable;
}
bool NodeRpcTransport::deleteChunk(const std::string &, const std::string &, uint64_t) {
    return false;
}
ChunkRetireOutcome NodeRpcTransport::retireChunkGeneration(const std::string &,
                                                           const std::string &, uint64_t,
                                                           const std::string &,
                                                           std::string *pstrReason) {
    // 本构建无节点 RPC：退役请求发不出去，一律按未确认返回。
    //
    // - 调用方必须保留任务，等具备 RPC 的环境再重试；拿不到 RPC 不等于已确认完成。
    if (pstrReason != nullptr) {
        *pstrReason = kChunkRetireReasonRpcUnavailable;
    }
    return ChunkRetireOutcome::kRetry;
}

struct NodeRpcServer::Impl {};

NodeRpcServer::NodeRpcServer(const Config &pConfig, NodeRpcBackend *pBackend)
    : m_config(pConfig), m_pBackend(pBackend) {}
NodeRpcServer::~NodeRpcServer() = default;

bool NodeRpcServer::start(std::string &strError) {
    strError = "构建未启用节点 RPC（SP_ENABLE_NODE_RPC=OFF）";
    return false;
}
void NodeRpcServer::stop() {}

bool nodeRpcAvailable() { return false; }

}  // namespace engine
}  // namespace sp

#endif  // SP_HAVE_NODE_RPC
