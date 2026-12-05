// 引擎单测离线/快照/装配/凭据 fixture（P0-6 纯机械搬移，函数体逐字未改）。
// 内容：快照文件与分块种子、校验/预算工具、离线 repair/rebuild 现场、管理队列与装配/凭据工具。

#ifndef SP_TESTS_SUPPORT_ENGINE_UNIT_OFFLINE_FIXTURES_H
#define SP_TESTS_SUPPORT_ENGINE_UNIT_OFFLINE_FIXTURES_H

#include "engine_unit_fixtures.h"

// B4-R08：等本节点当选，但**不看 readiness**——队列非空或 blocked 时 readiness 恒为 false，
// 而本组用例恰恰要驱动一个"未就绪"节点的队列消费。判据是 Raft 领导身份。
inline void waitAdminQueueLeaderForTest(DistributedEngine &engine, const std::string &strWhat) {
           for (int nWait = 0; nWait < 200 && !raftIsLeaderForTest(engine); ++nWait) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    check(raftIsLeaderForTest(engine), strWhat + "：选举完成后本节点为 Leader");
}

// 停机引导入队的信封：与 bootstrap.cpp 的 offlineEnvelope 同形（来源 offline_queue、
// 操作者 offline-queue，无人可登录故无会话），admin_op_id 由调用方写死——重试仍是同一命令。
inline cmd::AdminEnvelope offlineQueueEnvForTest(const std::string &strAdminOpId, int64_t i64NowMs) {
           cmd::AdminEnvelope env;
    env.m_strAdminOpId = strAdminOpId;
    env.m_strOperatorUserId = "offline-queue";
    env.m_strSource = cmd::kAdminSourceOfflineQueue;
    env.m_i64NowMs = i64NowMs;
    return env;
}

// 预置队列（等价停机 bootstrap-* 入队）：先建目录，再按序号 1..N 写入，返回占用序号。
inline std::vector<uint64_t> seedAdminQueueForTest(const sp::Config &config,
                                                   const std::vector<std::string> &vPayloads) {
    std::vector<uint64_t> vSeqs;
    {
        MetaState state(config, "seed");
        state.open();
        state.close();
    }
    RaftLog log(config, "seed");
    log.open();
    for (const std::string &strPayload : vPayloads) {
        const uint64_t u64Seq = log.nextAdminQueueSeq();
        if (!log.putAdminQueueEntry(u64Seq, strPayload)) {
            vSeqs.clear();
            break;
        }
        vSeqs.push_back(u64Seq);
    }
    log.close();
    return vSeqs;
}

// ============================================================================
// B4-R08 §10.2「队列失败的离线诊断与确认处置」。
//
// 离线入口只操作本节点 Raft 库里的队列键族（admin_queue/、admin_queue_status/、
// admin_queue_archive/）：不写 MetaState、不经 Raft、不进业务快照。用例用与生产同一
// 入口（inspectOfflineAdminQueue / ackOfflineAdminQueueFailure）直接驱动，并在停机后用
// 自己的只读句柄核对键：确认处置必须"归档 + 移除条目 + 移除诊断"同批生效。
// ============================================================================

// 报告里按 seq 找一条 entry（不存在 = nullopt）。
inline std::optional<sp::Json> adminQueueInspectEntry(const sp::Json &jsReport, uint64_t u64Seq) {
           const auto iterEntries = jsReport.find("entries");
    if (iterEntries == jsReport.end() || !iterEntries->is_array()) {
        return std::nullopt;
    }
    for (const auto &jsEntry : *iterEntries) {
        if (jsEntry.value("seq", uint64_t{0}) == u64Seq) {
            return jsEntry;
        }
    }
    return std::nullopt;
}

// ---- §6.1–§6.4：可恢复且有期限的上传装配（B5-R03/R08） ----

// 固定命令时间：装配裁决只比较命令里的数字（apply 不读时钟），因此这些用例与真实
// 时钟无关，可以精确覆盖"恰好到期"等边界。1800000000000ms = 2027-01-15T08:00:00Z。
constexpr int64_t kAsmNowMs = 1800000000000;

constexpr int64_t kAsmLeaseMs = 30000;

constexpr int64_t kAsmTtlMs = 3600000;

// 会话记录：直接投喂 put_upload（状态机是唯一权威，测试不经本地缓存）。
inline std::string uploadSessionJsonForTest(const std::string &strUploadId, const std::string &strBlobId,
                                            const std::string &strProjectId, uint64_t u64Size,
                                            const std::string &strSha256, const std::string &strState,
                                            const std::string &strExpiresAt, const sp::Json &jsParts,
                                            int64_t i64StartedMs, uint64_t u64Epoch = 0,
                                            int64_t i64LeaseMs = 0, int64_t i64DeadlineMs = 0) {
    return sp::dumpJson({{"upload_id", strUploadId},
                         {"blob_id", strBlobId},
                         {"project_id", strProjectId},
                         {"size", u64Size},
                         {"sha256", strSha256},
                         {"part_size", u64Size == 0 ? 1 : u64Size},
                         {"state", strState},
                         {"expires_at", strExpiresAt},
                         {"parts", jsParts},
                         {"assembling_started_ms", i64StartedMs},
                         {"assembly_epoch", u64Epoch},
                         {"assembly_lease_expires_ms", i64LeaseMs},
                         {"assembly_deadline_ms", i64DeadlineMs}});
}

// 读整个 blob 正文（生产里由接入层逐块拉取；这里把 m_spChunked 全量读出来）。
inline std::string readWholeBlobForTest(const sp::engine::EngineResult &res) {
           std::string strOut;
    if (res.m_spChunked == nullptr || !res.m_optChunkedLength.has_value()) {
        return strOut;
    }
    uint64_t u64Offset = 0;
    const uint64_t u64Total = *res.m_optChunkedLength;
    while (u64Offset < u64Total) {
        const uint64_t u64Wanted = std::min<uint64_t>(u64Total - u64Offset, 64 * 1024);
        std::string strBlock;
        if (!res.m_spChunked->readRange(u64Offset, u64Wanted, strBlock) ||
            strBlock.size() != u64Wanted) {
            return std::string();
        }
        strOut += strBlock;
        u64Offset += u64Wanted;
    }
    return strOut;
}

inline sp::Json singlePartJsonForTest(const std::string &strSha, uint64_t u64Size) {
           sp::Json jsParts = sp::Json::array();
    jsParts.push_back({{"number", 0}, {"size", u64Size}, {"sha256", strSha}});
    return jsParts;
}

// ==================== batch4 §7：以 Raft 顺序定义批量撤销 ====================
//
// 权威规格：docs/batch4-review-remediation-plan.md §7.1/§7.2 与 §4 矩阵的 R05 行。
// 语义：撤销命令 **apply 之前**已生效的目标凭据失效，**之后**新签发的有效；因果顺序来自
// apply 的 u64Index（令牌 issued_index / 会话 created_index 与水位 revoked_through_index），
// 不是墙钟。§4 矩阵 R05 行是头号判别用例：签发时间 2000、撤销命令携带 now_ms 1000，撤销后
// 鉴权必须拒绝（旧实现比墙钟会误判为有效）。

// 离线管理信封：与 bootstrap-* 同形（source=offline_queue，apply 不做在线会话核验），
// 使撤销/启用用例不必先造管理员会话就能驱动同一批 apply 分支。
inline cmd::AdminEnvelope offlineOrderEnv(const std::string &strAdminOpId, int64_t i64NowMs) {
           cmd::AdminEnvelope env;
    env.m_strAdminOpId = strAdminOpId;
    env.m_strOperatorUserId = "offline-queue";
    env.m_strSource = cmd::kAdminSourceOfflineQueue;
    env.m_i64NowMs = i64NowMs;
    return env;
}

inline int64_t orderRealNowMs() {
           return std::chrono::duration_cast<std::chrono::milliseconds>(
                      std::chrono::system_clock::now().time_since_epoch())
               .count();
}

inline sp::Json orderJsonOf(const std::optional<std::string> &optRaw, const char *szWhat) {
           if (!optRaw.has_value()) {
        return sp::Json::object();
    }
    try {
        return sp::parseJsonStrict(*optRaw, szWhat);
    } catch (const std::exception &) {
        return sp::Json::object();
    }
}

inline sp::Json credentialOrderFlagForTest(DistributedEngine &engine) {
           return orderJsonOf(metaStateForTest(engine)->getGeneric(MetaState::cfMeta(),
                                                                   keyCredentialOrderFeature()),
                              "feature/credential_order_v1");
}

inline bool credentialOrderOnForTest(DistributedEngine &engine) {
           return credentialOrderFlagForTest(engine).value("enabled", false);
}

inline sp::Json orderTokenForTest(DistributedEngine &engine, const std::string &strDigest) {
           return orderJsonOf(tokenForTest(engine, strDigest), "TokenRecord");
}

inline sp::Json orderTokenWaterForTest(DistributedEngine &engine, const std::string &strProjectId) {
           return orderJsonOf(
               metaStateForTest(engine)->getGeneric(MetaState::cfMeta(), keyTokenRevokeWater(strProjectId)),
               "token-revoke-water");
}

inline sp::Json orderSessionWaterForTest(DistributedEngine &engine, const std::string &strUserId) {
           return orderJsonOf(metaStateForTest(engine)->getGeneric(
                                  MetaState::cfMeta(), keyUserSessionRevokeWater(strUserId)),
                              "user-session-revoke-water");
}

inline sp::Json orderSessionForTest(DistributedEngine &engine, const std::string &strDigest) {
           return orderJsonOf(metaStateForTest(engine)->getGeneric(MetaState::cfMeta(),
                                                                   keyWebSession(strDigest)),
                              "WebSessionRecord");
}

// 签发一个项目令牌（经共用管理命令层：在线管理员、bootstrap 与队列封装都走这条分支）。
inline std::string orderIssueToken(DistributedEngine &engine, const std::string &strOpId,
                                   const std::string &strDigest, const std::string &strProjectId,
                                   bool bCanWrite, int64_t i64IssuedAtMs) {
    return applyCommandForTest(
        engine, cmd::encodePutTokenAdmin(
                    strDigest,
                    sp::dumpJson({{"project_id", strProjectId},
                                  {"can_write", bCanWrite ? 1 : 0},
                                  {"issued_at", i64IssuedAtMs}}),
                    offlineOrderEnv(strOpId, i64IssuedAtMs)));
}

// ==================== 全量评审剩余修复的回归（令牌形状/列表读失败/块布局/租约上界） ====================

// 起一个单节点引擎并等到 Leader（本组用例的统一前置）。
inline sp::Config unitNodeConfig(const fs::path &pathRoot) {
           sp::Config config = makeEngineConfig(pathRoot);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    return config;
}

// P3-1 W0：节点间 RPC 的身份判定必须以**已提交的成员配置**为准，静态 CLUSTER_NODES
// 只是后端没有成员视图时的兜底。成员变更后新成员若仍被静态表拒，读路径会持续 503
// （实测：node-3 已在已提交 conf 中，ReadIndex 却被拒 1525 次）。
// 判别性：把 rpcHeaderNodeAccepted 改回只看静态表，第一条断言立即失败。
class StubMemberBackend : public StubAppendBackend {
public:
    explicit StubMemberBackend(std::optional<bool> optMember) : m_optMember(optMember) {}
    std::optional<bool> onIsMember(const std::string &) const override { return m_optMember; }

private:
    std::optional<bool> m_optMember;
};

#endif  // SP_TESTS_SUPPORT_ENGINE_UNIT_OFFLINE_FIXTURES_H
