/**
 * @file engine_placement_auto.cpp
 * @brief 自动 Placement（P3）的 Leader 侧采集、规划、扫描与 CV44 状态转移驱动。
 *
 * 约束：
 *   - 决策只用已复制的输入与 Leader 采集并盖章的容量样本；不读本机资源指标来改变
 *     `Placement::groupForPg` 的确定性映射。
 *   - PLANNING 是权威写暂停：apply 侧拒绝 put_chunk/put_chunk_v3，Leader 在此窗口内
 *     完整扫描 committed 块并重新采样。
 *   - 任何缺样本、身份不符、过期、非法容量、扫描错误、溢出或目标集合变化都 fail-closed
 *     到 abort，绝不把未验证的计划推进到 RUNNING。
 */

#include "engine/distributed_engine.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <map>
#include <set>

#include "common/crypto.h"
#include "common/fsutil.h"
#include "common/log.h"
#include "common/metrics.h"
#include "engine/command.h"
#include "engine/engine_internal.h"
#include "engine/keycodec.h"

namespace sp {
namespace engine {
namespace {

int64_t monotonicMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

// 自动规划的最长重试间隔：维护循环每轮尝试；失败时下一轮再试，不做忙等。
constexpr int64_t kAutoPlacementRetryMs = 1000;
// 单次规划扫描的安全上限：超过即视为无法在有界内存/时间内完成，abort 而非截断扫描。
constexpr uint64_t kAutoPlacementMaxChunks = 1'000'000;
constexpr size_t kAutoPlacementScanPage = 512;

bool jsonStringArray(const Json &js, const char *szKey, std::vector<std::string> &vOut) {
    const auto iter = js.find(szKey);
    if (iter == js.end() || !iter->is_array()) return false;
    vOut.clear();
    for (const Json &jsItem : *iter) {
        if (!jsItem.is_string()) return false;
        vOut.push_back(jsItem.get<std::string>());
    }
    return true;
}

std::vector<std::string> sortedCopy(const std::vector<std::string> &vIn) {
    std::vector<std::string> vOut = vIn;
    std::sort(vOut.begin(), vOut.end());
    vOut.erase(std::unique(vOut.begin(), vOut.end()), vOut.end());
    return vOut;
}

// 规范样本摘要：只包含容量事实与身份，不含接收时刻（同一容量事实重采样得到同一摘要，
// attempt ID 因此稳定）。CPU 咨询值不进入摘要，也不进入判定。
std::string capacitySampleDigest(const std::vector<CapacitySample> &vSamples) {
    std::vector<const CapacitySample *> vSorted;
    vSorted.reserve(vSamples.size());
    for (const CapacitySample &sample : vSamples) vSorted.push_back(&sample);
    std::sort(vSorted.begin(), vSorted.end(),
              [](const CapacitySample *pLeft, const CapacitySample *pRight) {
                  return pLeft->m_strNodeId < pRight->m_strNodeId;
              });
    Json jsSamples = Json::array();
    for (const CapacitySample *pSample : vSorted) {
        jsSamples.push_back({{"node_id", pSample->m_strNodeId},
                             {"available_bytes", pSample->m_u64AvailableBytes},
                             {"capacity_bytes", pSample->m_u64CapacityBytes},
                             {"valid", pSample->m_bValid},
                             {"filesystem_id", pSample->m_strFilesystemId}});
    }
    return sha256Hex(dumpJson(jsSamples));
}

std::string attemptIdFor(uint64_t u64Epoch, uint64_t u64ConfIndex,
                         const std::string &strDigest) {
    return "auto-" + std::to_string(u64Epoch) + "-" + std::to_string(u64ConfIndex) + "-" +
           strDigest.substr(0, 16);
}

bool jsonUnsignedField(const Json &js, const char *szKey, uint64_t &u64Out) {
    const auto iter = js.find(szKey);
    if (iter == js.end() || !iter->is_number_unsigned()) return false;
    u64Out = iter->get<uint64_t>();
    return true;
}

bool jsonStringField(const Json &js, const char *szKey, std::string &strOut) {
    const auto iter = js.find(szKey);
    if (iter == js.end() || !iter->is_string()) return false;
    strOut = iter->get<std::string>();
    return true;
}

bool validAttemptId(const std::string &strAttempt) {
    return !strAttempt.empty() && strAttempt.size() <= 160 &&
           std::all_of(strAttempt.begin(), strAttempt.end(), [](unsigned char cChar) {
               return (cChar >= 'a' && cChar <= 'z') || (cChar >= 'A' && cChar <= 'Z') ||
                      (cChar >= '0' && cChar <= '9') || cChar == '-' || cChar == '_' ||
                      cChar == '.';
           });
}

bool validSha256Hex(const std::string &strHex) {
    if (strHex.size() != 64) return false;
    return std::all_of(strHex.begin(), strHex.end(), [](unsigned char cChar) {
        return (cChar >= '0' && cChar <= '9') || (cChar >= 'a' && cChar <= 'f');
    });
}

bool validNodeList(const std::vector<std::string> &vNodes) {
    if (vNodes.empty() || vNodes.size() > 256) return false;
    std::set<std::string> setNodes;
    for (const std::string &strNode : vNodes) {
        if (strNode.empty() || strNode.size() > 128 || !setNodes.insert(strNode).second) {
            return false;
        }
        if (!std::all_of(strNode.begin(), strNode.end(), [](unsigned char cChar) {
                return (cChar >= 'a' && cChar <= 'z') || (cChar >= 'A' && cChar <= 'Z') ||
                       (cChar >= '0' && cChar <= '9') || cChar == '-' || cChar == '_' ||
                       cChar == '.';
            })) {
            return false;
        }
    }
    return true;
}

bool isAutoPlacementOp(const std::string &strOp) {
    return strOp == cmd::kPlacementAutoBegin || strOp == cmd::kPlacementAutoStart ||
           strOp == cmd::kPlacementAutoAbort;
}

}  // namespace

bool DistributedEngine::collectAutoPlacementCapacity(
    const std::vector<std::string> &vVoters, std::vector<CapacitySample> &vSamples,
    int64_t &i64PhaseStartMs, int64_t &i64PhaseEndMs, std::string &strReason) {
    vSamples.clear();
    i64PhaseStartMs = monotonicMs();
    for (const std::string &strVoter : vVoters) {
        std::optional<MembershipCapacitySample> optSample;
        if (m_fnTestCapacitySample) {
            optSample = m_fnTestCapacitySample(strVoter);
        } else if (strVoter == m_config.m_strNodeId) {
            optSample = onMembershipCapacity();
        } else if (m_upRpcTransport != nullptr) {
            optSample = m_upRpcTransport->membershipCapacitySample(strVoter);
        }
        if (!optSample.has_value()) {
            // 不可达/无响应：不伪造样本，判定函数按 missing 处理。
            continue;
        }
        CapacitySample sample;
        sample.m_strNodeId = optSample->m_strNodeId;
        sample.m_u64AvailableBytes = optSample->m_u64AvailableBytes;
        sample.m_u64CapacityBytes = optSample->m_u64CapacityBytes;
        sample.m_bValid = optSample->m_bValid;
        sample.m_strFilesystemId = optSample->m_strFilesystemId;
        sample.m_i64ReceiptMonotonicMs = monotonicMs();
#ifdef SP_ENABLE_FAILPOINTS
        // 窄测试缝（仅注入构建）：显式构造缺样本、身份不符、过期样本的现场。生产没有
        // 任何调用方可控的容量指标端点或参数。
        const char *szDropNode = std::getenv("SP_TEST_PLACEMENT_DROP_SAMPLE_NODE");
        const char *szStaleNode = std::getenv("SP_TEST_PLACEMENT_STALE_SAMPLE_NODE");
        const char *szMismatchNode = std::getenv("SP_TEST_PLACEMENT_IDENTITY_MISMATCH_NODE");
        const char *szIneligibleNode = std::getenv("SP_TEST_PLACEMENT_INELIGIBLE_NODE");
        if (m_bTestInflateCapacityAfterScan &&
            strVoter == m_strTestInflateCapacityNode &&
            sample.m_u64CapacityBytes != 0) {
            // 扫描期间使用量上升：post-scan 重采样把该节点压到 98% 已用。
            sample.m_u64AvailableBytes = sample.m_u64CapacityBytes / 50;
        }
        if (std::getenv("SP_TEST_PLACEMENT_DISTINCT_FS") != nullptr) {
            // 本机多进程集成测试的所有节点数据根通常在同一物理文件系统；真实生产会因
            // 文件系统身份相同而保守拒绝。测试缝只替换身份，不改变容量/判定规则。
            sample.m_strFilesystemId = "test-fs-" + strVoter;
        }
        if (szDropNode != nullptr && strVoter == szDropNode) {
            continue;
        }
        if (szStaleNode != nullptr && strVoter == szStaleNode) {
            sample.m_i64ReceiptMonotonicMs = i64PhaseStartMs - 6000;
        }
        if (szMismatchNode != nullptr && strVoter == szMismatchNode) {
            sample.m_strNodeId = "identity-mismatch";
        }
        if (szIneligibleNode != nullptr && strVoter == szIneligibleNode &&
            sample.m_u64CapacityBytes != 0) {
            // 构造"该 voter 已用 90%"的受控现场：目标集合因此排除它，便于在真实磁盘上空
            // 验证自动放置的 begin/扫描/退休闭环。
            sample.m_u64AvailableBytes = sample.m_u64CapacityBytes / 10;
        }
#endif
        vSamples.push_back(std::move(sample));
    }
    i64PhaseEndMs = monotonicMs();
    if (!collectionWindowWithinFiveSeconds(i64PhaseStartMs, i64PhaseEndMs)) {
        strReason = "sample_window_exceeded";
        return false;
    }
    return true;
}

bool DistributedEngine::captureAutoPlacementOrigin(
    uint64_t &u64Term, uint64_t &u64LeaderEpoch, uint64_t &u64ConfIndex,
    std::vector<std::string> &vVoters, std::string &strReason) const {
    if (m_raft == nullptr) {
        strReason = "raft_unavailable";
        return false;
    }
    // 与成员变更相同的原子取样：同一把 Raft 锁内取 role/term/leader_epoch/committed conf。
    const RaftNode::LineageAppendContext ctx = m_raft->lineageAppendContext();
    if (!ctx.m_bIsLeader) {
        strReason = "not_leader";
        return false;
    }
    if (ctx.m_bSnapshotInstallPending) {
        strReason = "snapshot_install_pending";
        return false;
    }
    if (ctx.m_u64ConfPendingIndex != 0) {
        strReason = "membership_change_in_flight";
        return false;
    }
    if (!ctx.m_confCommitted.m_bSeeded) {
        strReason = "membership_not_seeded";
        return false;
    }
    if (ctx.m_confCommitted.m_u64ConfIndex !=
        ctx.m_confCommitted.m_u64CommittedIndex) {
        strReason = "membership_conf_changed";
        return false;
    }
    if (ctx.m_bHaveActiveConf &&
        ctx.m_u64ActiveConfIndex != ctx.m_confCommitted.m_u64CommittedIndex) {
        strReason = "membership_change_in_flight";
        return false;
    }
    u64Term = ctx.m_u64Term;
    u64LeaderEpoch = ctx.m_u64LeaderEpoch;
    u64ConfIndex = ctx.m_confCommitted.m_u64CommittedIndex;
    vVoters = ctx.m_confCommitted.m_vVoters;
    return true;
}

bool DistributedEngine::placementAutoTransitionAllowed(const Json &jsCommand,
                                                        std::string &strReason) const {
    if (m_raft == nullptr) {
        strReason = "raft_unavailable";
        return false;
    }
    const std::string strOp = jsCommand.value("op", std::string());
    if (!isAutoPlacementOp(strOp)) {
        strReason = "not_auto_transition";
        return false;
    }
    uint64_t u64CmdTerm = 0;
    uint64_t u64CmdLeaderEpoch = 0;
    uint64_t u64CmdConfIndex = 0;
    uint64_t u64CmdPlanSeq = 0;
    uint64_t u64CmdExpectedEpoch = 0;
    std::string strAttempt;
    if (!jsonUnsignedField(jsCommand, "leader_term", u64CmdTerm) ||
        !jsonUnsignedField(jsCommand, "leader_epoch", u64CmdLeaderEpoch) ||
        !jsonUnsignedField(jsCommand, "conf_index", u64CmdConfIndex) ||
        !jsonUnsignedField(jsCommand, "plan_seq", u64CmdPlanSeq) ||
        !jsonUnsignedField(jsCommand, "expected_epoch", u64CmdExpectedEpoch) ||
        !jsonStringField(jsCommand, "attempt_id", strAttempt) ||
        !validAttemptId(strAttempt)) {
        strReason = "invalid_auto_identity";
        return false;
    }
    uint64_t u64Term = 0;
    uint64_t u64LeaderEpoch = 0;
    uint64_t u64ConfIndex = 0;
    std::vector<std::string> vVoters;
    if (!captureAutoPlacementOrigin(u64Term, u64LeaderEpoch, u64ConfIndex, vVoters,
                                    strReason)) {
        return false;
    }
    if (u64CmdTerm != u64Term || u64CmdLeaderEpoch != u64LeaderEpoch) {
        strReason = "leadership_changed";
        return false;
    }
    if (u64CmdConfIndex != u64ConfIndex) {
        strReason = "membership_conf_changed";
        return false;
    }
    const Json jsState = placementState();
    const std::string strState = jsState.value("state", "IDLE");
    const bool bAuto = jsState.value("auto", false);
    if (strOp == cmd::kPlacementAutoBegin) {
        if (strState == "PLANNING" && bAuto &&
            jsState.value("auto_attempt_id", "") == strAttempt &&
            jsState.value("auto_plan_seq", 0ULL) == u64CmdPlanSeq) {
            return true;  // 同 attempt 重试：apply 幂等
        }
        if (strState != "IDLE" && strState != "COMPLETE") {
            strReason = "placement_not_idle";
            return false;
        }
        if (u64CmdExpectedEpoch != jsState.value("epoch", 0ULL)) {
            strReason = "epoch_changed";
            return false;
        }
        if (u64CmdPlanSeq <= jsState.value("auto_plan_seq", 0ULL)) {
            strReason = "stale_plan_sequence";
            return false;
        }
        uint64_t u64Budget = 0;
        uint64_t u64Effective = 0;
        std::string strDigest;
        if (!jsonUnsignedField(jsCommand, "budget_bytes_per_sec", u64Budget) ||
            !jsonUnsignedField(jsCommand, "effective_bandwidth_bytes_per_sec", u64Effective) ||
            !jsonStringField(jsCommand, "sample_digest", strDigest) ||
            !validSha256Hex(strDigest) ||
            !autoBandwidthPolicyValid(u64Budget, u64Effective)) {
            strReason = "invalid_auto_policy_or_evidence";
            return false;
        }
        std::vector<std::string> vTarget;
        if (!jsonStringArray(jsCommand, "target_nodes", vTarget) ||
            vTarget.size() < static_cast<size_t>(kReplicaCount) ||
            !std::is_sorted(vTarget.begin(), vTarget.end())) {
            strReason = "invalid_target_nodes";
            return false;
        }
        for (const std::string &strNode : vTarget) {
            if (std::find(vVoters.begin(), vVoters.end(), strNode) == vVoters.end()) {
                strReason = "target_not_committed_voter";
                return false;
            }
        }
        std::vector<std::string> vCommandNodes;
        if (!jsonStringArray(jsCommand, "nodes", vCommandNodes) ||
            !validNodeList(vCommandNodes)) {
            strReason = "invalid_source_nodes";
            return false;
        }
        // 有持久化记录时源节点必须精确匹配；无记录（epoch=0）时以命令携带值为准，
        // 不读本机 CLUSTER_NODES 默认值。
        if (m_meta != nullptr &&
            m_meta->getGeneric("placement", "state/placement_v1").has_value()) {
            std::vector<std::string> vPersistedNodes;
            if (!jsonStringArray(jsState, "nodes", vPersistedNodes) ||
                vPersistedNodes != vCommandNodes) {
                strReason = "source_nodes_changed";
                return false;
            }
        }
        std::vector<std::string> vSortedCurrent = vCommandNodes;
        std::sort(vSortedCurrent.begin(), vSortedCurrent.end());
        vSortedCurrent.erase(std::unique(vSortedCurrent.begin(), vSortedCurrent.end()),
                             vSortedCurrent.end());
        if (vSortedCurrent == vTarget) {
            strReason = "target_same_as_current";
            return false;
        }
        return true;
    }
    // start / abort 只能作用于同一持久化规划。
    if (strState != "PLANNING" || !bAuto) {
        strReason = "placement_not_planning";
        return false;
    }
    if (jsState.value("auto_attempt_id", "") != strAttempt ||
        jsState.value("auto_plan_seq", 0ULL) != u64CmdPlanSeq ||
        jsState.value("auto_conf_index", 0ULL) != u64CmdConfIndex ||
        u64CmdExpectedEpoch != jsState.value("epoch", 0ULL)) {
        strReason = "auto_plan_identity_changed";
        return false;
    }
    if (strOp == cmd::kPlacementAutoStart) {
        std::string strPostDigest;
        uint64_t u64Effective = 0;
        if (!jsonStringField(jsCommand, "post_sample_digest", strPostDigest) ||
            !validSha256Hex(strPostDigest) ||
            !jsonUnsignedField(jsCommand, "effective_bandwidth_bytes_per_sec", u64Effective) ||
            !autoBandwidthPolicyValid(
                jsState.value("auto_budget_bytes_per_sec", 0ULL), u64Effective) ||
            u64Effective !=
                jsState.value("auto_effective_bandwidth_bytes_per_sec", 0ULL)) {
            strReason = "invalid_start_evidence";
            return false;
        }
        std::vector<std::string> vTarget;
        std::vector<std::string> vStoredTarget;
        if (!jsonStringArray(jsCommand, "target_nodes", vTarget) ||
            !jsonStringArray(jsState, "target_nodes", vStoredTarget) ||
            vTarget != vStoredTarget) {
            strReason = "target_set_changed";
            return false;
        }
    }
    return true;
}

RateLimiter *DistributedEngine::autoPlacementLimiter(const Json &jsState) {
    // 用冻结计划预算 + 当前 Leader 的修复 cap 重算；不沿用前任已经 min 过的 effective。
    const uint64_t u64Cap = effectiveAutoLocalCap(
        jsState.value("auto_budget_bytes_per_sec", 0ULL),
        m_config.m_u64RepairBandwidthBytesPerSec);
    if (u64Cap == 0) {
        return nullptr;  // 自动模式绝不创建"0=不限速"的限速器
    }
    std::lock_guard<std::mutex> lkGuard(m_mtxAutoPlacementLimiter);
    if (!m_bAutoPlacementLimiterInitialized ||
        m_u64AutoPlacementLimiterCapBytesPerSec != u64Cap) {
        m_upAutoPlacementLimiter = std::make_unique<RateLimiter>(u64Cap);
        m_u64AutoPlacementLimiterCapBytesPerSec = u64Cap;
        m_bAutoPlacementLimiterInitialized = true;
    }
    return m_upAutoPlacementLimiter.get();
}

void DistributedEngine::resetAutoPlacementLimiter() {
    std::lock_guard<std::mutex> lkGuard(m_mtxAutoPlacementLimiter);
    m_upAutoPlacementLimiter.reset();
    m_u64AutoPlacementLimiterCapBytesPerSec = 0;
    m_bAutoPlacementLimiterInitialized = false;
}

bool DistributedEngine::scanAutoPlacementPeak(
    const std::vector<std::string> &vTargets, std::map<std::string, uint64_t> &mapPeak,
    uint64_t &u64ScannedChunks, std::string &strReason) {
    mapPeak.clear();
    u64ScannedChunks = 0;
    Placement target;
    target.setNodes(vTargets);
    std::string strCursor;
    [[maybe_unused]] bool bFirstPage = true;
    while (true) {
        if (!m_bRunning.load() || m_raft == nullptr || !m_raft->isLeader()) {
            strReason = "not_leader";
            return false;
        }
        const MetaState::ScanPage page = m_meta->scanGenericWithKeysFrom(
            "chunks", "chunk/", strCursor, kAutoPlacementScanPage);
        if (page.m_bError) {
            strReason = "chunk_scan_error";
            return false;
        }
        if (page.m_vEntries.empty()) {
            if (page.m_bTruncated) {
                strReason = "chunk_scan_no_progress";
                return false;
            }
            return true;
        }
#ifdef SP_ENABLE_FAILPOINTS
        if (bFirstPage) {
            if (const char *szInflateNode =
                    std::getenv("SP_TEST_PLACEMENT_INFLATE_DURING_SCAN_NODE");
                szInflateNode != nullptr && *szInflateNode != '\0') {
                m_bTestInflateCapacityAfterScan = true;
                m_strTestInflateCapacityNode = szInflateNode;
            }
            bFirstPage = false;
        }
#endif
        for (const MetaState::RawEntry &entry : page.m_vEntries) {
            ++u64ScannedChunks;
            if (u64ScannedChunks > kAutoPlacementMaxChunks) {
                strReason = "chunk_scan_cap_exhausted";
                return false;
            }
            Json jsChunk;
            try {
                jsChunk = parseJsonStrict(entry.m_strValue, "auto placement chunk");
            } catch (const std::exception &) {
                strReason = "chunk_record_malformed";
                return false;
            }
            if (!jsChunk.is_object()) {
                strReason = "chunk_record_malformed";
                return false;
            }
            const auto iterChunkId = jsChunk.find("chunk_id");
            const auto iterLength = jsChunk.find("length");
            const auto iterPg = jsChunk.find("pg_id");
            if (iterChunkId == jsChunk.end() || !iterChunkId->is_string() ||
                iterLength == jsChunk.end() || !iterLength->is_number_unsigned() ||
                iterPg == jsChunk.end() || !iterPg->is_number_unsigned()) {
                strReason = "chunk_record_malformed";
                return false;
            }
            const std::string strChunkId = iterChunkId->get<std::string>();
            // chunk/ 键使用 keyChunk() 的长度前缀段，不是裸 "chunk/"+id。
            if (entry.m_strKey != keyChunk(strChunkId)) {
                strReason = "chunk_key_mismatch";
                return false;
            }
            ChunkPlacementInput chunk;
            const uint64_t u64PgId = iterPg->get<uint64_t>();
            if (u64PgId >= kPlacementGroupCount) {
                strReason = "invalid_pg_id";
                return false;
            }
            chunk.m_u32PgId = static_cast<uint32_t>(u64PgId);
            chunk.m_u64Length = iterLength->get<uint64_t>();
            if (!jsonStringArray(jsChunk, "replica_nodes", chunk.m_vReplicaNodes)) {
                strReason = "chunk_replica_nodes_malformed";
                return false;
            }
            if (!addChunkPeakBytes(target, chunk, mapPeak, strReason)) {
                return false;
            }
        }
        const std::string strNext = page.m_vEntries.back().m_strKey;
        if (strNext <= strCursor) {
            strReason = "chunk_scan_cursor_no_progress";
            return false;
        }
        strCursor = strNext;
        if (!page.m_bTruncated) {
            return true;
        }
    }
}

void DistributedEngine::advanceAutoPlacement() {
#ifdef SP_ENABLE_FAILPOINTS
    // 仅注入构建的测试缝：给"崩溃后同时拉起全部 voter"留出稳定窗口，避免新 Leader 在
    // 旧 Leader 尚未重启时因缺样本把持久化计划 abort。生产无此路径。
    static int64_t s_i64FirstAutoTickMs = 0;
    if (s_i64FirstAutoTickMs == 0) s_i64FirstAutoTickMs = monotonicMs();
    if (const char *szHold = std::getenv("SP_TEST_PLACEMENT_HOLD_OFF_MS");
        szHold != nullptr && *szHold != '\0') {
        try {
            const int64_t i64HoldMs = std::stoll(szHold);
            if (i64HoldMs > 0 &&
                monotonicMs() - s_i64FirstAutoTickMs < i64HoldMs) {
                return;
            }
        } catch (const std::exception &) {
            // 非法注入值：不改变生产语义
        }
    }
#endif
    if (m_raft == nullptr || m_meta == nullptr || !m_raft->isLeader() ||
        !m_bRunning.load()) {
        return;
    }
    const int64_t i64NowMs = monotonicMs();
    if (i64NowMs < m_i64NextAutoPlacementAttemptMs) {
        return;
    }
    const Json jsState = placementState();
    const std::string strState = jsState.value("state", "IDLE");
    if (strState == "PLANNING" && jsState.value("auto", false)) {
        m_i64NextAutoPlacementAttemptMs = i64NowMs + kAutoPlacementRetryMs;
        // 持久化规划身份必须字段齐全；损坏时不猜测转移。
        uint64_t u64PlanSeq = 0;
        uint64_t u64Epoch = 0;
        uint64_t u64ConfIndex = 0;
        uint64_t u64Budget = 0;
        uint64_t u64Effective = 0;
        std::string strAttempt;
        std::vector<std::string> vPersistedTargets;
        if (!jsonUnsignedField(jsState, "auto_plan_seq", u64PlanSeq) ||
            !jsonUnsignedField(jsState, "epoch", u64Epoch) ||
            !jsonUnsignedField(jsState, "auto_conf_index", u64ConfIndex) ||
            !jsonUnsignedField(jsState, "auto_budget_bytes_per_sec", u64Budget) ||
            !jsonUnsignedField(jsState, "auto_effective_bandwidth_bytes_per_sec", u64Effective) ||
            !jsonStringField(jsState, "auto_attempt_id", strAttempt) ||
            !validAttemptId(strAttempt) ||
            !jsonStringArray(jsState, "target_nodes", vPersistedTargets) ||
            vPersistedTargets.size() < static_cast<size_t>(kReplicaCount) ||
            !std::is_sorted(vPersistedTargets.begin(), vPersistedTargets.end())) {
            return;
        }
        // 进入 PLANNING 恢复时捕获一次不可变 origin。所有 abort 决策只使用这份 origin；
        // 若之后 term/leader_epoch/conf 变化，绝不把旧扫描/旧样本的决定重标到新任期，
        // 直接返回让下一维护轮（或新 Leader）独立恢复。
        uint64_t u64EntryTerm = 0;
        uint64_t u64EntryLeaderEpoch = 0;
        uint64_t u64EntryConf = 0;
        std::vector<std::string> vEntryVoters;
        std::string strOriginReason;
        if (!captureAutoPlacementOrigin(u64EntryTerm, u64EntryLeaderEpoch, u64EntryConf,
                                        vEntryVoters, strOriginReason)) {
            return;
        }
        const auto fnAbort = [&](const std::string &strReason) {
            logWarn("engine.placement_auto_abort",
                    {{"node_id", m_config.m_strNodeId},
                     {"attempt_id", strAttempt},
                     {"reason", strReason}});
            const Json jsCommand = cmd::withCommandVersion(
                {{"op", cmd::kPlacementAutoAbort},
                 {"attempt_id", strAttempt},
                 {"expected_epoch", u64Epoch},
                 {"conf_index", u64ConfIndex},
                 {"plan_seq", u64PlanSeq},
                 {"leader_term", u64EntryTerm},
                 {"leader_epoch", u64EntryLeaderEpoch},
                 {"reason", strReason}});
            const auto optResult = commit(dumpJson(jsCommand));
            if (optResult.has_value()) {
                const Json jsAbortResult = parseJsonStrict(*optResult);
                if (jsAbortResult.value("ok", false)) {
                    if (jsAbortResult.value("first_execution", false)) {
                        Metrics::instance().increment("sp_placement_auto_abort_total");
                    }
                    resetAutoPlacementLimiter();
                    failpoint("placement_auto_after_abort_commit");
                } else {
                    logWarn("engine.placement_auto_abort_unconfirmed",
                            {{"node_id", m_config.m_strNodeId}, {"attempt_id", strAttempt}});
                }
            } else {
                logWarn("engine.placement_auto_abort_unconfirmed",
                        {{"node_id", m_config.m_strNodeId}, {"attempt_id", strAttempt}});
            }
        };
        if (m_config.m_u64PlacementBandwidthBudgetBytesPerSec == 0) {
            fnAbort("auto_disabled");
            return;
        }
        if (!autoBandwidthPolicyValid(u64Budget, u64Effective) ||
            u64Budget != m_config.m_u64PlacementBandwidthBudgetBytesPerSec) {
            fnAbort("invalid_persisted_policy");
            return;
        }
        // 拓扑/apply 不变量：begin 只在无在途配置且 active==committed 时提交；PLANNING 期间
        // changeMembership 拒绝任何非 IDLE/COMPLETE 状态。因此持久化计划期间已提交配置
        // 不能改变。若仍观测到变化，不能用 persisted conf 伪造成当前 append 身份；返回并
        // 记录，让新 Leader 或人工处置，绝不重标旧尝试。
        if (u64EntryConf != u64ConfIndex) {
            logWarn("engine.placement_auto_persisted_conf_changed",
                    {{"node_id", m_config.m_strNodeId},
                     {"attempt_id", strAttempt},
                     {"persisted_conf_index", u64ConfIndex},
                     {"actual_conf_index", u64EntryConf}});
            return;
        }
        for (const std::string &strTarget : vPersistedTargets) {
            if (std::find(vEntryVoters.begin(), vEntryVoters.end(), strTarget) ==
                vEntryVoters.end()) {
                logWarn("engine.placement_auto_target_not_committed_voter",
                        {{"node_id", m_config.m_strNodeId},
                         {"attempt_id", strAttempt},
                         {"target", strTarget}});
                return;
            }
        }
        // 1) 先用**持久化目标集合**扫描，决策只依赖复制状态（不依赖扫描前的旧样本）。
        std::map<std::string, uint64_t> mapPeak;
        uint64_t u64Scanned = 0;
        std::string strScanReason;
        if (!scanAutoPlacementPeak(vPersistedTargets, mapPeak, u64Scanned, strScanReason)) {
            if (strScanReason == "not_leader") {
                return;  // 新 Leader 从头恢复 PLANNING
            }
            fnAbort(strScanReason);
            return;
        }
        // 2) 扫描后再采集新样本，并复核 origin 未变。origin 变化时不做 abort 决定。
        uint64_t u64TermAfterScan = 0;
        uint64_t u64LeaderEpochAfterScan = 0;
        uint64_t u64ConfAfterScan = 0;
        std::vector<std::string> vVotersAfterScan;
        if (!captureAutoPlacementOrigin(u64TermAfterScan, u64LeaderEpochAfterScan,
                                        u64ConfAfterScan, vVotersAfterScan,
                                        strOriginReason)) {
            return;
        }
        if (u64TermAfterScan != u64EntryTerm ||
            u64LeaderEpochAfterScan != u64EntryLeaderEpoch ||
            u64ConfAfterScan != u64EntryConf) {
            logWarn("engine.placement_auto_origin_changed_after_scan",
                    {{"node_id", m_config.m_strNodeId},
                     {"attempt_id", strAttempt},
                     {"entry_term", u64EntryTerm},
                     {"current_term", u64TermAfterScan},
                     {"entry_epoch", u64EntryLeaderEpoch},
                     {"current_epoch", u64LeaderEpochAfterScan},
                     {"entry_conf", u64EntryConf},
                     {"current_conf", u64ConfAfterScan}});
            return;  // 旧扫描决定作废；新 Leader/下一轮独立恢复
        }
        std::vector<CapacitySample> vSamples;
        int64_t i64Start = 0;
        int64_t i64End = 0;
        std::string strCollectReason;
        if (!collectAutoPlacementCapacity(vVotersAfterScan, vSamples, i64Start, i64End,
                                          strCollectReason)) {
            fnAbort(strCollectReason);
            return;
        }
        const AutoPlacementDecision decision = evaluateAutoPlacementTargets(
            vVotersAfterScan, vSamples, i64Start, i64End,
            static_cast<size_t>(kReplicaCount));
        if (!decision.m_bOk) {
            fnAbort(decision.m_strReason);
            return;
        }
        if (decision.m_vTargets != vPersistedTargets) {
            fnAbort("target_set_changed");
            return;
        }
        std::map<std::string, const CapacitySample *> mapSamples;
        for (const CapacitySample &sample : vSamples) mapSamples[sample.m_strNodeId] = &sample;
        for (const std::string &strTarget : vPersistedTargets) {
            const auto iterSample = mapSamples.find(strTarget);
            if (iterSample == mapSamples.end()) {
                fnAbort("missing_sample_at_projection");
                return;
            }
            const uint64_t u64Peak = mapPeak.count(strTarget) == 0 ? 0 : mapPeak[strTarget];
            if (!projectedTargetCapacityOk(*iterSample->second, u64Peak,
                                           m_config.m_dMinFreeRatio)) {
                fnAbort("projected_capacity_exceeded");
                return;
            }
        }
        const std::string strPostDigest = capacitySampleDigest(vSamples);
        // 3) 提交 start 前再次在同一 Raft 锁内核对 origin；append 前守卫还会做最终裁决。
        uint64_t u64StartTerm = 0;
        uint64_t u64StartLeaderEpoch = 0;
        uint64_t u64StartConf = 0;
        std::vector<std::string> vStartVoters;
        if (!captureAutoPlacementOrigin(u64StartTerm, u64StartLeaderEpoch, u64StartConf,
                                        vStartVoters, strOriginReason)) {
            return;
        }
        if (u64StartTerm != u64EntryTerm ||
            u64StartLeaderEpoch != u64EntryLeaderEpoch ||
            u64StartConf != u64EntryConf) {
            logWarn("engine.placement_auto_origin_changed_before_start",
                    {{"node_id", m_config.m_strNodeId},
                     {"attempt_id", strAttempt},
                     {"entry_term", u64EntryTerm},
                     {"current_term", u64StartTerm}});
            return;  // 旧决定作废；不 abort、不 start
        }
        Metrics::instance().setGauge("sp_placement_auto_scanned_chunks",
                                     static_cast<int64_t>(u64Scanned));
        Metrics::instance().setGauge(
            "sp_placement_auto_effective_bandwidth_bytes_per_sec",
            static_cast<int64_t>(u64Effective));
        const Json jsStart = cmd::withCommandVersion(
            {{"op", cmd::kPlacementAutoStart},
             {"attempt_id", strAttempt},
             {"expected_epoch", u64Epoch},
             {"conf_index", u64ConfIndex},
             {"plan_seq", u64PlanSeq},
             {"leader_term", u64StartTerm},
             {"leader_epoch", u64StartLeaderEpoch},
             {"target_nodes", vPersistedTargets},
             {"post_sample_digest", strPostDigest},
             {"effective_bandwidth_bytes_per_sec", u64Effective},
             {"transition", "start"}});
        const auto optStart = commit(dumpJson(jsStart));
        if (!optStart.has_value()) {
            logWarn("engine.placement_auto_start_unconfirmed",
                    {{"node_id", m_config.m_strNodeId}, {"attempt_id", strAttempt}});
            return;
        }
        const Json jsStartResult = parseJsonStrict(*optStart);
        if (!jsStartResult.value("ok", false)) {
            logWarn("engine.placement_auto_start_unconfirmed",
                    {{"node_id", m_config.m_strNodeId}, {"attempt_id", strAttempt}});
            return;
        }
        if (jsStartResult.value("first_execution", false)) {
            Metrics::instance().increment("sp_placement_auto_start_total");
        }
        failpoint("placement_auto_after_start_commit");
        return;
    }
    if (strState != "IDLE" && strState != "COMPLETE") {
        return;  // 手动迁移或退休在途
    }
    if (m_config.m_u64PlacementBandwidthBudgetBytesPerSec == 0) {
        return;  // 默认关闭
    }
    const uint64_t u64Effective = effectiveAutoBandwidthBytesPerSec(
        m_config.m_u64PlacementBandwidthBudgetBytesPerSec,
        m_config.m_u64RepairBandwidthBytesPerSec);
    if (u64Effective == 0) {
        // 预算 <4 时 floor(30%) = 0；不得退化成"0=不限速"，也不得启动。
        logWarn("engine.placement_auto_zero_effective_bandwidth",
                {{"node_id", m_config.m_strNodeId},
                 {"budget", m_config.m_u64PlacementBandwidthBudgetBytesPerSec}});
        return;
    }
    m_i64NextAutoPlacementAttemptMs = i64NowMs + kAutoPlacementRetryMs;
    uint64_t u64Term = 0;
    uint64_t u64LeaderEpoch = 0;
    uint64_t u64ConfIndex = 0;
    std::vector<std::string> vVoters;
    std::string strOriginReason;
    if (!captureAutoPlacementOrigin(u64Term, u64LeaderEpoch, u64ConfIndex, vVoters,
                                    strOriginReason)) {
        return;
    }
    std::vector<CapacitySample> vSamples;
    int64_t i64Start = 0;
    int64_t i64End = 0;
    std::string strCollectReason;
    if (!collectAutoPlacementCapacity(vVoters, vSamples, i64Start, i64End,
                                      strCollectReason)) {
        return;
    }
    const AutoPlacementDecision decision = evaluateAutoPlacementTargets(
        vVoters, vSamples, i64Start, i64End, static_cast<size_t>(kReplicaCount));
    if (!decision.m_bOk) {
        logWarn("engine.placement_auto_no_eligible_plan",
                {{"node_id", m_config.m_strNodeId}, {"reason", decision.m_strReason}});
        return;
    }
    std::vector<std::string> vCurrentNodes;
    if (!jsonStringArray(jsState, "nodes", vCurrentNodes)) {
        vCurrentNodes = m_config.m_vClusterNodes;
    }
    if (decision.m_vTargets == sortedCopy(vCurrentNodes)) {
        return;  // 与当前活动节点相同：没有可迁移的 PG
    }
    const uint64_t u64PlanSeq = jsState.value("auto_plan_seq", 0ULL) + 1;
    const std::string strDigest = capacitySampleDigest(vSamples);
    const std::string strAttempt = attemptIdFor(jsState.value("epoch", 0ULL),
                                                u64ConfIndex, strDigest);
    const Json jsBegin = cmd::withCommandVersion(
        {{"op", cmd::kPlacementAutoBegin},
         {"expected_epoch", jsState.value("epoch", 0ULL)},
         {"conf_index", u64ConfIndex},
         {"plan_seq", u64PlanSeq},
         {"leader_term", u64Term},
         {"leader_epoch", u64LeaderEpoch},
         {"attempt_id", strAttempt},
         {"nodes", vCurrentNodes},
         {"target_nodes", decision.m_vTargets},
         {"sample_digest", strDigest},
         {"budget_bytes_per_sec", m_config.m_u64PlacementBandwidthBudgetBytesPerSec},
         {"effective_bandwidth_bytes_per_sec", u64Effective}});
    const auto optResult = commit(dumpJson(jsBegin));
    if (!optResult.has_value()) {
        logWarn("engine.placement_auto_begin_unconfirmed",
                {{"node_id", m_config.m_strNodeId}, {"attempt_id", strAttempt}});
        return;
    }
    const Json jsBeginResult = parseJsonStrict(*optResult);
    if (!jsBeginResult.value("ok", false)) {
        logWarn("engine.placement_auto_begin_rejected_or_unconfirmed",
                {{"node_id", m_config.m_strNodeId}, {"attempt_id", strAttempt}});
        return;
    }
    if (jsBeginResult.value("first_execution", false)) {
        Metrics::instance().increment("sp_placement_auto_begin_total");
    }
    Metrics::instance().setGauge("sp_placement_auto_effective_bandwidth_bytes_per_sec",
                                 static_cast<int64_t>(u64Effective));
    logInfo("engine.placement_auto_planning",
            {{"node_id", m_config.m_strNodeId},
             {"attempt_id", strAttempt},
             {"targets", static_cast<int64_t>(decision.m_vTargets.size())}});
    failpoint("placement_auto_after_begin_commit");
}

}  // namespace engine
}  // namespace sp
