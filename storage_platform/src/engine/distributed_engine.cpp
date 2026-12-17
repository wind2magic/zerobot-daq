/**
 * @file distributed_engine.cpp
 * @brief 分布式引擎的装配、启动与就绪判定：ChunkStore、MetaState、Raft 与节点 RPC。
 *
 * 约束：
 *   - 启动顺序固定：存储与元数据打开、检查持久化命令版本水位、Raft 启动、键空间迁移、
 *     二级索引重建，最后才开 RPC 服务端。
 *   - 持久化水位高于本二进制支持版本时拒绝启动，不参与选举也不对外服务。
 *   - 多节点配置在构建未启用节点 RPC 时拒绝启动，不形成无法服务的半开集群。
 *   - ticker 线程遇到异常 fail-stop，由编排器按重启策略恢复。
 */

#include "engine/distributed_engine.h"

#include "common/range.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <fcntl.h>
#include <functional>
#include <limits>
#include <set>
#include <stdexcept>
#include <thread>
#include <tuple>
#include <unistd.h>

#include "common/annotation.h"
#include "common/crypto.h"
#include "common/error.h"
#include "common/fsutil.h"
#include "common/jsonutil.h"
#include "common/log.h"
#include "common/ratelimit.h"
#include "common/metrics.h"
#include "common/pathcheck.h"
#include "common/textutil.h"
#include "common/timeutil.h"
#include "engine/command.h"
#include "engine/engine_internal.h"
#include "engine/lineage_activation_binding.h"
#include "engine/lineage_activation_pair.h"
#include "engine/lineage_cv13.h"
#include "engine/annotationrec.h"
#include "engine/chunkgctask.h"
#include "engine/chunkretire.h"
#include "engine/keycodec.h"
#include "engine/snapshotfile.h"
#include "engine/webrecord.h"

namespace sp {
namespace engine {

namespace {

// 在线安装快照的命令版本闸门：12/13 是保留但从未启用的协议；高于当前最高版本同样
// 不认识。检查只读快照自身的版本证据，拒绝发生在 MetaState 恢复替换状态之前。
bool isRejectedOnlineCommandVersion(uint64_t u64Version) {
    return u64Version == 12 || u64Version == 13 ||
           u64Version > cmd::kCurrentCommandVersion;
}

bool parseWatermarkVersion(const std::string &strValue, uint64_t &u64Out) {
    try {
        const Json jsValue = parseJsonStrict(strValue, "online snapshot watermark");
        if (!jsValue.is_object() || !jsValue.contains("max_command_version") ||
            !jsValue["max_command_version"].is_number_unsigned()) {
            return false;
        }
        u64Out = jsValue["max_command_version"].get<uint64_t>();
        return true;
    } catch (const std::exception &) {
        return false;
    }
}

// JSON 快照：只在 meta CF 的 state/max_command_version 上判定。畸形快照交给正式恢复
// 路径统一 fail-closed，本函数不改变其错误分类。
bool jsonSnapshotHasRejectedVersion(const std::string &strSnapshot, std::string &strReason) {
    Json jsSnapshot;
    try {
        jsSnapshot = parseJsonStrict(strSnapshot, "online snapshot");
    } catch (const std::exception &) {
        return false;
    }
    if (!jsSnapshot.is_object() || !jsSnapshot.contains("data") ||
        !jsSnapshot["data"].is_object()) {
        return false;
    }
    const auto iterMeta = jsSnapshot["data"].find("meta");
    if (iterMeta == jsSnapshot["data"].end()) return false;
    const Json &jsMeta = iterMeta.value();
    if (jsMeta.is_array()) {
        for (const Json &jsEntry : jsMeta) {
            if (!jsEntry.is_object() || !jsEntry.contains("k") ||
                !jsEntry.contains("v") || !jsEntry["k"].is_string() ||
                !jsEntry["v"].is_string()) {
                continue;
            }
            std::string strKey;
            std::string strValue;
            if (!base64UrlDecode(jsEntry["k"].get<std::string>(), strKey) ||
                !base64UrlDecode(jsEntry["v"].get<std::string>(), strValue)) {
                continue;
            }
            if (strKey != keyMaxCommandVersion()) continue;
            uint64_t u64Version = 0;
            if (parseWatermarkVersion(strValue, u64Version) &&
                isRejectedOnlineCommandVersion(u64Version)) {
                strReason = "rejected_command_version";
                return true;
            }
        }
    } else if (jsMeta.is_object()) {
        for (auto iterEntry = jsMeta.begin(); iterEntry != jsMeta.end(); ++iterEntry) {
            if (!iterEntry.value().is_string()) continue;
            if (iterEntry.key() != keyMaxCommandVersion()) continue;
            uint64_t u64Version = 0;
            if (parseWatermarkVersion(iterEntry.value().get<std::string>(), u64Version) &&
                isRejectedOnlineCommandVersion(u64Version)) {
                strReason = "rejected_command_version";
                return true;
            }
        }
    }
    return false;
}

// format:3 文件快照：头部已携带 max_command_version，只读头部即可在清空/写入任何本地
// 状态之前拒绝；不做整份快照的重复扫描。
bool fileSnapshotHeaderHasRejectedVersion(const SnapshotFileDescriptor &desc,
                                          std::string &strReason) {
    const int hFd = ::open(desc.m_strPath.c_str(), O_RDONLY | O_CLOEXEC);
    if (hFd < 0) return false;  // 交给正式恢复路径报告不可读
    struct HeaderFdGuard {
        int m_hFd;
        ~HeaderFdGuard() {
            if (m_hFd >= 0) ::close(m_hFd);
        }
    } resFd{hFd};
    SnapshotFileReader reader(hFd, desc.m_u64Bytes);
    SnapshotFileHeader header;
    std::string strError;
    if (!reader.readHeader(&header, &strError)) return false;
    if (isRejectedOnlineCommandVersion(header.m_u64MaxCommandVersion)) {
        strReason = "rejected_command_version";
        return true;
    }
    return false;
}

}  // namespace

DistributedEngine::DistributedEngine(const Config &pConfig)
    : DistributedEngine(pConfig, EngineComponents{}) {}

DistributedEngine::DistributedEngine(const Config &pConfig, EngineComponents components)
    : DistributedEngine(pConfig, std::move(components), ActivationStartupMode::kDisabled) {}

DistributedEngine::DistributedEngine(const Config &pConfig, EngineComponents components,
                                     ActivationStartupMode eMode)
    : m_components(std::move(components)),
      m_config(pConfig),
      m_eActivationStartupMode(eMode) {
    // 进程启动时刻与 node_id 一起构成装配者标识，只用于诊断。
    // 同 node_id 重启的旧实例与接管者只能靠 epoch 区分。
    m_i64EngineBootMs = epochMsNow();
}

DistributedEngine::~DistributedEngine() { stop(); }

bool DistributedEngine::preflightRetainedActivationStart(std::string &strProofBytes,
                                                         std::string &strWatermarkBytes,
                                                         std::string &strStage) {
    strProofBytes.clear();
    strWatermarkBytes.clear();
    strStage.clear();
    if (m_meta == nullptr) {
        strStage = "meta_absent";
        return false;
    }
    // 单节点自指配置、至多一个端点（没有对端 RPC 可走）。
    if (m_config.m_vClusterNodes.size() != 1 ||
        m_config.m_vClusterNodes.front() != m_config.m_strNodeId ||
        m_config.m_vNodeEndpoints.size() > 1) {
        strStage = "config_not_single_node_self";
        return false;
    }
    // 成对键必须真实存在且可读：缺键、超限、读错误一律失败关闭。
    const MetaState::ActivationPairRead pair = m_meta->readActivationPairEvidence();
    if (pair.m_proof.m_eState != MetaState::ActivationKeyReadState::kPresent) {
        strStage = "proof_not_readable_present";
        return false;
    }
    if (pair.m_watermark.m_eState != MetaState::ActivationKeyReadState::kPresent) {
        strStage = "watermark_not_readable_present";
        return false;
    }
    // 水位必须是精确的规范 13 字节（不是"能解析成 13"的任意等价字节）。
    const std::string strCanonicalWatermark =
        canonicalJson(Json{{"max_command_version", lineage_cv13::kActivationCommandVersion}});
    if (pair.m_watermark.m_strBytes != strCanonicalWatermark) {
        strStage = "watermark_not_canonical_13";
        return false;
    }
    // B3.3：类型化成对检查。malformed/oversize/read error 都在此之前被拒绝。
    namespace pair_ns = lineage_activation_pair;
    const pair_ns::RawKey rawProof{pair_ns::KeyReadState::kPresent, pair.m_proof.m_strBytes};
    const pair_ns::RawKey rawWatermark{pair_ns::KeyReadState::kPresent,
                                       pair.m_watermark.m_strBytes};
    const pair_ns::PairInspection inspection = pair_ns::inspect(rawProof, rawWatermark);
    if (inspection.m_eVerdict != pair_ns::PairVerdict::kActivationPairShapeValid ||
        !inspection.m_optRecord.has_value()) {
        strStage = "pair_not_shape_valid";
        return false;
    }
    const uint64_t u64TargetIndex = inspection.m_optRecord->m_u64EntryIndex;
    if (u64TargetIndex == 0) {
        // 纯形状层已拒绝 0；这里显式保留，确保下面的 index-1 分支不会下溢。
        strStage = "activation_target_index_zero";
        return false;
    }

    // 只读 Raft 库：全部历史核对在可写节点构造/打开之前完成；句柄在返回前关闭。
    // 快照证据用原始键存在性否定检查：边界/任期必须为 0，且内联正文、文件描述符与安装标记
    // 三键都必须是 IsNotFound；不解析、不复制正文，也不做任何磁盘写入。
    std::unique_ptr<RaftLog> upLogRead;
    try {
        upLogRead = std::make_unique<RaftLog>(m_config, m_config.m_strNodeId);
        upLogRead->openReadOnly();
    } catch (const std::exception &) {
        strStage = "raft_read_only_open_failed";
        return false;
    }
    try {
        const RaftConfState conf = upLogRead->confState();
        if (!conf.m_bSeeded || conf.m_vVoters.size() != 1 ||
            conf.m_vVoters.front() != m_config.m_strNodeId || !conf.m_vLearners.empty() ||
            conf.m_u64CommittedIndex != conf.m_u64ConfIndex) {
            strStage = "raft_conf_not_solo_self";
            return false;
        }
        // 原始存在性否定检查：snapshotIndex/term 必须为 0，且 snapshot / snapshot_file /
        // snapshot_install_marker 三键都必须 IsNotFound。只做有界状态读取，不解析正文。
        if (!upLogRead->hasNoSnapshotEvidenceForRetainedStartup()) {
            strStage = "raft_snapshot_evidence_present_or_unreadable";
            return false;
        }
        // 目标必须正好是已提交末端；lastApplied 恰为下一条检查点或已经到达。
        const uint64_t u64LastApplied = upLogRead->lastApplied();
        const bool bAtTarget = (u64LastApplied == u64TargetIndex);
        const bool bAtNextCheckpoint =
            (u64TargetIndex > 0 && u64LastApplied == u64TargetIndex - 1);
        if (upLogRead->commitIndex() != u64TargetIndex ||
            upLogRead->lastIndex() != u64TargetIndex || (!bAtTarget && !bAtNextCheckpoint)) {
            strStage = "raft_tail_not_target_tip";
            return false;
        }
        const std::optional<RaftLog::HistoricalApplyEvidence> optEvidence =
            upLogRead->historicalApplyEvidence(u64TargetIndex);
        if (!optEvidence.has_value()) {
            strStage = "raft_historical_evidence_unavailable";
            return false;
        }
        // 历史前置配置也必须仅自己：排除通过历史重放发生的成员变更。
        const RaftConfState &predecessor = optEvidence->m_context.m_predecessorConf;
        if (!predecessor.m_bSeeded || predecessor.m_vVoters.size() != 1 ||
            predecessor.m_vVoters.front() != m_config.m_strNodeId ||
            !predecessor.m_vLearners.empty()) {
            strStage = "raft_predecessor_not_solo_self";
            return false;
        }
        // B3.3 成对检查 + B3.4 证据绑定（索引/任期/载荷/前置配置逐项一致）。
        if (lineage_activation_binding::verify(rawProof, rawWatermark, &optEvidence->m_entry,
                                               &optEvidence->m_context) !=
            lineage_activation_binding::BindingVerdict::kMatchesRetainedEntry) {
            strStage = "pair_binding_mismatch";
            return false;
        }
    } catch (const std::exception &) {
        strStage = "raft_read_only_inspection_failed";
        return false;
    }
    upLogRead->close();
    upLogRead.reset();
    strProofBytes = pair.m_proof.m_strBytes;
    strWatermarkBytes = pair.m_watermark.m_strBytes;
    return true;
}

bool DistributedEngine::verifyRetainedActivationAfterStart(const std::string &strProofBytes,
                                                           const std::string &strWatermarkBytes,
                                                           std::string &strStage) {
    strStage.clear();
    if (m_raft == nullptr || m_meta == nullptr) {
        strStage = "runtime_missing";
        return false;
    }
    // 既有锁序：m_mtxApply → m_mtxRaft。本夹具的 Raft workers 已存在但处于受限无网络空转；
    // 取锁后做一次成对/证据复核，作用域退出即释放，之后才允许清理。
    std::lock_guard<std::mutex> lkApply(m_raft->m_mtxApply);
    std::lock_guard<std::mutex> lkRaft(m_raft->m_mtxRaft);
    if (m_raft->m_pRaftLog == nullptr) {
        strStage = "raft_log_absent_after_start";
        return false;
    }
    if (m_bApplyHalted.load() || m_raft->m_bApplyHalted.load() ||
        m_raft->m_u64ApplyFailedIndex != 0 || m_raft->m_bSnapshotInstallPending ||
        m_raft->m_u64SnapshotInstallIndex != 0 || m_raft->m_bApplyPublishPending.load() ||
        m_raft->m_nApplyInFlight.load(std::memory_order_acquire) != 0) {
        strStage = "raft_apply_state_not_clean_after_start";
        return false;
    }
    // 成对原始字节必须与前置核对完全一致（不得被重写）。
    const MetaState::ActivationPairRead pair = m_meta->readActivationPairEvidence();
    if (pair.m_proof.m_eState != MetaState::ActivationKeyReadState::kPresent ||
        pair.m_watermark.m_eState != MetaState::ActivationKeyReadState::kPresent ||
        pair.m_proof.m_strBytes != strProofBytes ||
        pair.m_watermark.m_strBytes != strWatermarkBytes) {
        strStage = "pair_bytes_changed_after_start";
        return false;
    }
    namespace pair_ns = lineage_activation_pair;
    const pair_ns::RawKey rawProof{pair_ns::KeyReadState::kPresent, pair.m_proof.m_strBytes};
    const pair_ns::RawKey rawWatermark{pair_ns::KeyReadState::kPresent,
                                       pair.m_watermark.m_strBytes};
    const pair_ns::PairInspection inspection = pair_ns::inspect(rawProof, rawWatermark);
    if (inspection.m_eVerdict != pair_ns::PairVerdict::kActivationPairShapeValid ||
        !inspection.m_optRecord.has_value()) {
        strStage = "pair_not_shape_valid_after_start";
        return false;
    }
    const uint64_t u64TargetIndex = inspection.m_optRecord->m_u64EntryIndex;
    RaftLog &log = *m_raft->m_pRaftLog;
    const RaftConfState conf = log.confState();
    if (!conf.m_bSeeded || conf.m_vVoters.size() != 1 ||
        conf.m_vVoters.front() != m_config.m_strNodeId || !conf.m_vLearners.empty() ||
        conf.m_u64CommittedIndex != conf.m_u64ConfIndex) {
        strStage = "raft_conf_not_solo_self_after_start";
        return false;
    }
    if (!log.hasNoSnapshotEvidenceForRetainedStartup()) {
        strStage = "raft_snapshot_evidence_present_or_unreadable_after_start";
        return false;
    }
    if (log.commitIndex() != u64TargetIndex || log.lastIndex() != u64TargetIndex ||
        log.lastApplied() != u64TargetIndex || m_raft->m_u64LastApplied != u64TargetIndex) {
        strStage = "checkpoint_not_reached";
        return false;
    }
    const std::optional<RaftLog::HistoricalApplyEvidence> optEvidence =
        log.historicalApplyEvidence(u64TargetIndex);
    if (!optEvidence.has_value()) {
        strStage = "historical_evidence_unavailable_after_start";
        return false;
    }
    const RaftConfState &predecessor = optEvidence->m_context.m_predecessorConf;
    if (!predecessor.m_bSeeded || predecessor.m_vVoters.size() != 1 ||
        predecessor.m_vVoters.front() != m_config.m_strNodeId ||
        !predecessor.m_vLearners.empty()) {
        strStage = "predecessor_not_solo_self_after_start";
        return false;
    }
    if (lineage_activation_binding::verify(rawProof, rawWatermark, &optEvidence->m_entry,
                                           &optEvidence->m_context) !=
        lineage_activation_binding::BindingVerdict::kMatchesRetainedEntry) {
        strStage = "binding_mismatch_after_start";
        return false;
    }
    return true;
}

bool DistributedEngine::verifyLocalSnapshotActivationWitnessOnLog(
    RaftLog &log, const std::string &strProofBytes,
    const std::string &strWatermarkBytes) const {
    // 两种本地见证格式各自独立排他：inline-v1 要求无描述符，file-v1 要求无 inline body。
    // 先试 inline（有界、无文件流），失败再试 file（可能流式扫描多 MiB）。
    if (log.verifyLocalActivationSnapshotWitness(strProofBytes, strWatermarkBytes)) {
        return true;
    }
    return log.verifyLocalActivationSnapshotFileWitness(strProofBytes, strWatermarkBytes);
}

bool DistributedEngine::preflightLocalSnapshotActivationStart(
    std::string &strProofBytes, std::string &strWatermarkBytes, uint64_t &u64SnapshotIndex,
    uint64_t &u64SnapshotTerm, std::string &strStage) {
    strProofBytes.clear();
    strWatermarkBytes.clear();
    u64SnapshotIndex = 0;
    u64SnapshotTerm = 0;
    strStage.clear();
    if (m_meta == nullptr) {
        strStage = "meta_absent";
        return false;
    }
    // 单节点自指配置、至多一个端点（没有对端 RPC）。
    if (m_config.m_vClusterNodes.size() != 1 ||
        m_config.m_vClusterNodes.front() != m_config.m_strNodeId ||
        m_config.m_vNodeEndpoints.size() > 1) {
        strStage = "config_not_single_node_self";
        return false;
    }
    // 两把原始键必须真实存在且可读；缺键/超限/读错误一律失败关闭。
    const MetaState::ActivationPairRead pair = m_meta->readActivationPairEvidence();
    if (pair.m_proof.m_eState != MetaState::ActivationKeyReadState::kPresent) {
        strStage = "proof_not_readable_present";
        return false;
    }
    if (pair.m_watermark.m_eState != MetaState::ActivationKeyReadState::kPresent) {
        strStage = "watermark_not_readable_present";
        return false;
    }
    // 精确规范 13 字节与形状自洽（不做 MetaState 镜像/正文单腿推断）。
    const std::string strCanonicalWatermark =
        canonicalJson(Json{{"max_command_version", lineage_cv13::kActivationCommandVersion}});
    if (pair.m_watermark.m_strBytes != strCanonicalWatermark) {
        strStage = "watermark_not_canonical_13";
        return false;
    }
    namespace pair_ns = lineage_activation_pair;
    const pair_ns::PairInspection inspection = pair_ns::inspect(
        pair_ns::RawKey{pair_ns::KeyReadState::kPresent, pair.m_proof.m_strBytes},
        pair_ns::RawKey{pair_ns::KeyReadState::kPresent, pair.m_watermark.m_strBytes});
    if (inspection.m_eVerdict != pair_ns::PairVerdict::kActivationPairShapeValid ||
        !inspection.m_optRecord.has_value()) {
        strStage = "pair_not_shape_valid";
        return false;
    }

    // 只读 Raft 库：全部核对在可写节点构造/打开之前完成；句柄在返回前关闭。
    std::unique_ptr<RaftLog> upLogRead;
    try {
        upLogRead = std::make_unique<RaftLog>(m_config, m_config.m_strNodeId);
        upLogRead->openReadOnly();
    } catch (const std::exception &) {
        strStage = "raft_read_only_open_failed";
        return false;
    }
    try {
        const uint64_t u64Snapshot = upLogRead->snapshotIndex();
        const uint64_t u64SnapshotT = upLogRead->snapshotTerm();
        if (u64Snapshot == 0 || u64SnapshotT == 0) {
            strStage = "raft_snapshot_coords_not_positive";
            return false;
        }
        // 安装标记（含损坏/读失败）一律拒绝。
        if (upLogRead->pendingSnapshotInstall().has_value()) {
            strStage = "raft_snapshot_install_marker_present";
            return false;
        }
        const RaftConfState conf = upLogRead->confState();
        if (!conf.m_bSeeded || conf.m_vVoters.size() != 1 ||
            conf.m_vVoters.front() != m_config.m_strNodeId || !conf.m_vLearners.empty() ||
            conf.m_u64CommittedIndex != conf.m_u64ConfIndex) {
            strStage = "raft_conf_not_solo_self";
            return false;
        }
        // 本切片无后缀/重放：已提交、已应用、日志末端都必须正好等于快照边界。
        if (upLogRead->commitIndex() != u64Snapshot ||
            upLogRead->lastApplied() != u64Snapshot ||
            upLogRead->lastIndex() != u64Snapshot) {
            strStage = "raft_snapshot_tail_or_checkpoint_mismatch";
            return false;
        }
        // 完整本地见证：inline-v1 或 file-v1 至少一个通过；两者各自独立排他。
        if (!verifyLocalSnapshotActivationWitnessOnLog(*upLogRead, pair.m_proof.m_strBytes,
                                                       pair.m_watermark.m_strBytes)) {
            strStage = "local_snapshot_witness_invalid";
            return false;
        }
        u64SnapshotIndex = u64Snapshot;
        u64SnapshotTerm = u64SnapshotT;
    } catch (const std::exception &) {
        strStage = "raft_read_only_inspection_failed";
        return false;
    }
    // 必须在调用实际 Raft::start() 之前关闭只读句柄。
    upLogRead->close();
    upLogRead.reset();
    strProofBytes = pair.m_proof.m_strBytes;
    strWatermarkBytes = pair.m_watermark.m_strBytes;
    return true;
}

bool DistributedEngine::verifyLocalSnapshotActivationAfterStart(
    const std::string &strProofBytes, const std::string &strWatermarkBytes,
    uint64_t u64ExpectedSnapshotIndex, uint64_t u64ExpectedSnapshotTerm,
    std::string &strStage) {
    strStage.clear();
    if (m_raft == nullptr || m_meta == nullptr) {
        strStage = "runtime_missing";
        return false;
    }
    std::string strPairProof;
    std::string strPairWatermark;
    {
        // 既有锁序：m_mtxApply → m_mtxRaft；此处只做廉价状态/原始字节采样。
        std::lock_guard<std::mutex> lkApply(m_raft->m_mtxApply);
        std::lock_guard<std::mutex> lkRaft(m_raft->m_mtxRaft);
        if (m_raft->m_pRaftLog == nullptr) {
            strStage = "raft_log_absent_after_start";
            return false;
        }
        if (m_bApplyHalted.load() || m_raft->m_bApplyHalted.load() ||
            m_raft->m_u64ApplyFailedIndex != 0 || m_raft->m_bSnapshotInstallPending ||
            m_raft->m_u64SnapshotInstallIndex != 0 || m_raft->m_bApplyPublishPending.load() ||
            m_raft->m_nApplyInFlight.load(std::memory_order_acquire) != 0) {
            strStage = "raft_apply_state_not_clean_after_start";
            return false;
        }
        RaftLog &log = *m_raft->m_pRaftLog;
        try {
            if (log.pendingSnapshotInstall().has_value()) {
                strStage = "raft_snapshot_install_marker_present_after_start";
                return false;
            }
            if (log.snapshotIndex() != u64ExpectedSnapshotIndex ||
                log.snapshotTerm() != u64ExpectedSnapshotTerm ||
                u64ExpectedSnapshotIndex == 0 || u64ExpectedSnapshotTerm == 0) {
                strStage = "raft_snapshot_coords_changed_after_start";
                return false;
            }
            const RaftConfState conf = log.confState();
            if (!conf.m_bSeeded || conf.m_vVoters.size() != 1 ||
                conf.m_vVoters.front() != m_config.m_strNodeId || !conf.m_vLearners.empty() ||
                conf.m_u64CommittedIndex != conf.m_u64ConfIndex) {
                strStage = "raft_conf_not_solo_self_after_start";
                return false;
            }
            if (log.commitIndex() != u64ExpectedSnapshotIndex ||
                log.lastIndex() != u64ExpectedSnapshotIndex ||
                log.lastApplied() != u64ExpectedSnapshotIndex ||
                m_raft->m_u64LastApplied != u64ExpectedSnapshotIndex) {
                strStage = "raft_snapshot_tail_or_checkpoint_mismatch_after_start";
                return false;
            }
        } catch (const std::exception &) {
            strStage = "raft_log_inspection_failed_after_start";
            return false;
        }
        const MetaState::ActivationPairRead pair = m_meta->readActivationPairEvidence();
        if (pair.m_proof.m_eState != MetaState::ActivationKeyReadState::kPresent ||
            pair.m_watermark.m_eState != MetaState::ActivationKeyReadState::kPresent ||
            pair.m_proof.m_strBytes != strProofBytes ||
            pair.m_watermark.m_strBytes != strWatermarkBytes) {
            strStage = "pair_bytes_changed_after_start";
            return false;
        }
        strPairProof = pair.m_proof.m_strBytes;
        strPairWatermark = pair.m_watermark.m_strBytes;
    }
    // 不持外层 RaftNode 锁：file-v1 见证可能流式扫描多 MiB；内部 RaftLog 自带锁。
    if (!verifyLocalSnapshotActivationWitnessOnLog(*m_raft->m_pRaftLog, strPairProof,
                                                   strPairWatermark)) {
        strStage = "local_snapshot_witness_invalid_after_start";
        return false;
    }
    {
        // 扫描后重新取同一锁序，复核原始字节、快照坐标与运行状态未变。
        std::lock_guard<std::mutex> lkApply(m_raft->m_mtxApply);
        std::lock_guard<std::mutex> lkRaft(m_raft->m_mtxRaft);
        if (m_raft->m_pRaftLog == nullptr) {
            strStage = "raft_log_absent_during_recheck";
            return false;
        }
        if (m_bApplyHalted.load() || m_raft->m_bApplyHalted.load() ||
            m_raft->m_u64ApplyFailedIndex != 0 || m_raft->m_bSnapshotInstallPending ||
            m_raft->m_u64SnapshotInstallIndex != 0 || m_raft->m_bApplyPublishPending.load() ||
            m_raft->m_nApplyInFlight.load(std::memory_order_acquire) != 0) {
            strStage = "raft_apply_state_changed_during_verify";
            return false;
        }
        RaftLog &log = *m_raft->m_pRaftLog;
        try {
            if (log.pendingSnapshotInstall().has_value()) {
                strStage = "raft_snapshot_install_marker_present_during_recheck";
                return false;
            }
            if (log.snapshotIndex() != u64ExpectedSnapshotIndex ||
                log.snapshotTerm() != u64ExpectedSnapshotTerm ||
                log.commitIndex() != u64ExpectedSnapshotIndex ||
                log.lastIndex() != u64ExpectedSnapshotIndex ||
                log.lastApplied() != u64ExpectedSnapshotIndex ||
                m_raft->m_u64LastApplied != u64ExpectedSnapshotIndex) {
                strStage = "raft_snapshot_state_changed_during_verify";
                return false;
            }
            const RaftConfState conf = log.confState();
            if (!conf.m_bSeeded || conf.m_vVoters.size() != 1 ||
                conf.m_vVoters.front() != m_config.m_strNodeId || !conf.m_vLearners.empty() ||
                conf.m_u64CommittedIndex != conf.m_u64ConfIndex) {
                strStage = "raft_conf_changed_during_verify";
                return false;
            }
        } catch (const std::exception &) {
            strStage = "raft_log_inspection_failed_during_recheck";
            return false;
        }
        const MetaState::ActivationPairRead pair = m_meta->readActivationPairEvidence();
        if (pair.m_proof.m_eState != MetaState::ActivationKeyReadState::kPresent ||
            pair.m_watermark.m_eState != MetaState::ActivationKeyReadState::kPresent ||
            pair.m_proof.m_strBytes != strProofBytes ||
            pair.m_watermark.m_strBytes != strWatermarkBytes ||
            pair.m_proof.m_strBytes != strPairProof ||
            pair.m_watermark.m_strBytes != strPairWatermark) {
            strStage = "pair_bytes_changed_during_verify";
            return false;
        }
    }
    return true;
}

bool DistributedEngine::start() {
    // P4 阶段 2A/2B1d：默认路径完全不变；仅测试夹具经私有构造可进入"保留证明重启"或
    // "本地快照见证启动"。
    const bool bRetainedOnly =
        (m_eActivationStartupMode == ActivationStartupMode::kRetainedOnlyFixture);
    const bool bLocalSnapshot =
        (m_eActivationStartupMode == ActivationStartupMode::kLocalSnapshotFixture);
    std::string strRetainedProofBytes;
    std::string strRetainedWatermarkBytes;
    std::string strLocalProofBytes;
    std::string strLocalWatermarkBytes;
    uint64_t u64LocalSnapshotIndex = 0;
    uint64_t u64LocalSnapshotTerm = 0;
    m_store = m_components.m_fnChunkStore(m_config);
    if (m_store == nullptr) throw std::invalid_argument("ChunkStore 工厂返回空对象");
    m_store->prepare();
    m_placement = m_components.m_fnPlacement();
    if (m_placement == nullptr) throw std::invalid_argument("Placement 工厂返回空对象");
    m_placement->setNodes(m_config.m_vClusterNodes);
    m_meta = m_components.m_fnMetaState(m_config);
    if (m_meta == nullptr) throw std::invalid_argument("MetaState 工厂返回空对象");
    m_meta->open();
    // 保留证明重启：在构造可写 Raft 节点、任何 Raft 变更/恢复之前做只读前置核对。
    // 失败只清理本函数已打开的资源，并记录精确阶段；不进入默认版本检查（其水位 13 会被
    // 既有 >11 拒绝，本模式由成对证明+13 的专属判据替代）。
    if (bRetainedOnly) {
        std::string strStage;
        bool bPreflightOk = false;
        try {
            bPreflightOk = preflightRetainedActivationStart(
                strRetainedProofBytes, strRetainedWatermarkBytes, strStage);
        } catch (const std::exception &) {
            strStage = "exception";
            bPreflightOk = false;
        }
        if (!bPreflightOk) {
            logError("engine.activation_retained_refused",
                     {{"node_id", m_config.m_strNodeId},
                      {"phase", "preflight"},
                      {"stage", strStage}});
            m_meta->close();
            m_meta.reset();
            m_store.reset();
            return false;
        }
    }
    // P4 2B1d：只接受明确的本地快照现场 + 完整本地见证；同样在任何可写 Raft 打开/恢复之前。
    if (bLocalSnapshot) {
        std::string strStage;
        bool bPreflightOk = false;
        try {
            bPreflightOk = preflightLocalSnapshotActivationStart(
                strLocalProofBytes, strLocalWatermarkBytes, u64LocalSnapshotIndex,
                u64LocalSnapshotTerm, strStage);
        } catch (const std::exception &) {
            strStage = "exception";
            bPreflightOk = false;
        }
        if (!bPreflightOk) {
            logError("engine.activation_local_snapshot_refused",
                     {{"node_id", m_config.m_strNodeId},
                      {"phase", "preflight"},
                      {"stage", strStage}});
            m_meta->close();
            m_meta.reset();
            m_store.reset();
            return false;
        }
    }
    // 普通启动（含 Raft start 前后的水位复核）仍拒绝休眠 12/13。只有经过上面专属
    // preflight 核对的单节点激活证明实验路径可以绕过在线安装回调的版本闸门；该布尔只在
    // preflight 成功后才可能为 true。
    const bool bExperimentalActivationVerified = bRetainedOnly || bLocalSnapshot;
    // 已应用命令不一定在启动时重放，lastApplied 已落盘。
    // 因此仅靠 apply 的 cv 检查不能阻止把旧二进制放回已升级的数据目录；
    // 必须在恢复与启动 RPC 之前检查持久化水位，避免不支持的状态机参与选举或对外服务。
    const auto fnIncompatibleState = [this]() {
        const uint64_t u64RequiredVersion = m_meta->maxCommandVersion();
        // cv=12/13 是保留但从未启用的协议，数值上虽小于当前的 14 也绝不能被当作
        // "已知状态"接受。普通启动必须继续拒绝这类水位，避免把休眠协议的状态机
        // 静默带入服务；单节点激活证明实验路径（bRetainedOnly/bLocalSnapshot）另行
        // 处理，不受本分支影响。
        const bool bDormantReservedVersion =
            u64RequiredVersion == 12 || u64RequiredVersion == 13;
        if (u64RequiredVersion <= cmd::kCurrentCommandVersion &&
            !bDormantReservedVersion) {
            return false;
        }
        logError("engine.command_version_rejected",
                 {{"node_id", m_config.m_strNodeId},
                  {"required_command_version", u64RequiredVersion},
                  {"supported_command_version", cmd::kCurrentCommandVersion},
                  {"phase", "startup"}});
        return true;
    };
    if (!bRetainedOnly && !bLocalSnapshot && fnIncompatibleState()) {
        m_meta->close();
        m_meta.reset();
        m_store.reset();
        return false;
    }
    m_placement->setNodeProvider([this] {
        const Json jsState = placementState();
        return jsState.value("nodes", m_config.m_vClusterNodes);
    });
    // 写入入口的块代际闸门。
    // - 启用 chunk_gc_v2 后，在线副本写入与修复入口都要求非零预约，并在块锁内重读 max_gc
    // 复核。闸门由 ChunkStore 持块锁时调用，块锁到短 MetaState 读取是允许的方向。
    // - 零代际在启用后一律拒绝，否则零代写会绕过 max_gc，把已确认回收的旧副本放回在线目录。
    // - 标记未启用时放行，既有语义不变。
    m_store->setGenerationWriteGate([this](const std::string &strChunkId,
                                          uint64_t u64Generation) {
        if (m_meta == nullptr) return true;
        const Json jsPlacement = placementState();
        if (jsPlacement.value("epoch", 0ULL) != 0 && jsPlacement.value("state", "") != "RUNNING") {
            const auto optChunk = m_meta->getChunk(strChunkId);
            if (optChunk.has_value() && std::find(optChunk->m_vReplicaNodes.begin(), optChunk->m_vReplicaNodes.end(),
                m_config.m_strNodeId) == optChunk->m_vReplicaNodes.end()) return false;
        }
        if (!m_meta->chunkGcV2Enabled()) return true;
        if (u64Generation == 0) {
            return false;
        }
        return u64Generation > m_meta->chunkMaxGcGeneration(strChunkId);
    });
    // 后台修复限速器，单位为字节每秒；0 表示不限速。
    m_upRepairLimiter = std::make_unique<RateLimiter>(m_config.m_u64RepairBandwidthBytesPerSec);
    // scrub 限速器：与修复带宽独立，一次一块按分段取用令牌。
    m_upScrubLimiter = std::make_unique<RateLimiter>(m_config.m_u64ScrubBandwidthBytesPerSec);
    // 多节点时建立 RPC 传输并注入；单节点跳过，Raft 以自身为唯一成员提交。
    const bool bMultiNode =
        m_config.m_vNodeEndpoints.size() > 1 || m_config.m_vClusterNodes.size() > 1;
    if (bMultiNode && !nodeRpcAvailable()) {
        // 构建期未启用节点 RPC：多节点 Raft 没有心跳与复制传输，永远选不出 Leader。
        // 这里拒绝多节点配置，要求改用启用 gRPC 的构建或改为单节点，
        // 不以看似成功的方式启动一个无法服务的集群。
        logError("engine.multi_node_requires_rpc",
                 {{"nodes", m_config.m_vClusterNodes.size()},
                  {"hint", "构建未启用节点 RPC（gRPC / SP_ENABLE_NODE_RPC=OFF）；"
                           "多节点配置必须启用节点 RPC，请改用启用 gRPC 的构建或改为单节点"}});
        // 启动即失败，进程不会提供 /metrics；计数用于单测/嵌入调用方与日志对账。
        Metrics::instance().increment("sp_multi_node_requires_rpc_total");
        return false;
    }
    if (bMultiNode) {
        m_upRpcTransport = std::make_unique<NodeRpcTransport>(m_config);
        m_pRaftTransport = m_upRpcTransport.get();
        // 复制回调：把从副本写入交给 RPC 层，返回三态结果，含容量不足分类。
        m_config.m_pWriteChunk = [this](const std::string &strNodeId,
                                        const std::string &strChunkId, uint64_t u64Generation,
                                        const char *pData, uint64_t u64Length) {
            if (m_upRpcTransport == nullptr) {
                return ReplicaWriteStatus::kUnavailable;
            }
            return m_upRpcTransport->writeChunk(strNodeId, strChunkId, u64Generation, pData,
                                                u64Length);
        };
    }
    m_raft = std::make_unique<RaftNode>(
        m_config, m_config.m_strNodeId, m_pRaftTransport,
        [this](uint64_t u64Index, const std::string &strCommand) {
            return applyCommandChecked(u64Index, strCommand);
        },
        [this]() { return m_meta->snapshotJson(); },
        [this, bExperimentalActivationVerified](const std::string &strSnapshot) {
            if (!bExperimentalActivationVerified) {
                std::string strReason;
                if (jsonSnapshotHasRejectedVersion(strSnapshot, strReason)) {
                    logError("engine.snapshot_install_command_version_rejected",
                             {{"node_id", m_config.m_strNodeId},
                              {"phase", "online_json_restore"},
                              {"reason", strReason}});
                    return false;
                }
            }
            m_mapBlobProtectionIndex.clear();
            m_bBlobProtectionIndexValid = false;
            return m_meta->restoreSnapshotJson(strSnapshot);
        },
        // format:3 文件式快照：两阶段导出、按描述符分批安装与孤儿清理。
        // - begin 持锁捕获边界与同一 RocksDB Snapshot。
        // - finish 在锁外序列化落盘。
        [this](uint64_t u64Index, uint64_t u64Term) {
            return m_meta->beginSnapshotExport(u64Index, u64Term);
        },
        [this](const std::shared_ptr<SnapshotExportHandle> &handle, SnapshotFileDescriptor *pDesc) {
            return m_meta->finishSnapshotExport(handle, pDesc);
        },
        [this, bExperimentalActivationVerified](const SnapshotFileDescriptor &desc,
                                                uint64_t u64Index, uint64_t u64Term) {
            if (!bExperimentalActivationVerified) {
                std::string strReason;
                if (fileSnapshotHeaderHasRejectedVersion(desc, strReason)) {
                    logError("engine.snapshot_install_command_version_rejected",
                             {{"node_id", m_config.m_strNodeId},
                              {"phase", "online_file_restore"},
                              {"reason", strReason}});
                    return false;
                }
            }
            m_mapBlobProtectionIndex.clear();
            m_bBlobProtectionIndexValid = false;
            return m_meta->restoreSnapshotFile(desc, u64Index, u64Term);
        },
        [this](const std::string &strKeepPath) {
            return m_meta->cleanupOrphanSnapshotFiles(strKeepPath);
        });
    m_raft->setJsonSnapshotExporter(
        [this](const std::shared_ptr<SnapshotExportHandle> &handle) {
            return m_meta->finishSnapshotJsonExport(handle);
        });
    m_raft->setPeers(m_config.m_vClusterNodes);
    // 注入不可变快照文件的引用登记表，必须在 start() 之前。
    // 启动即登记当前描述符的根持有，此后的在线回收才有权威的“谁在用这个文件”视图。
    m_raft->setSnapshotFileRegistry(&m_meta->snapshotFileRegistry());
    // 带任期回调必须走 checked 包装：未知命令/落盘失败返回的是结构化结果而不是业务裁决，
    // 若直接返回普通 apply 结果，Raft 层会把它当成功并持久化 lastApplied（重启后不再重放、
    // 不再 halt）。checked 包装把这些形状转成异常，Raft 停在本条之前；同时把真实条目任期
    // 透传给 CV48 心跳的任期校验。
    m_raft->setApplyWithTerm(
        [this](uint64_t u64Index, uint64_t u64EntryTerm, const std::string &strCommand) {
            return applyCommandChecked(u64Index, strCommand, u64EntryTerm);
        });
    if (bRetainedOnly) {
        // 在 start() 之前装配既有测试回调：重放该条激活命令（lastApplied==index-1 时）与
        // 任何候选都必须经过严格检查的引擎路径，而不是普通 apply。
        m_raft->m_fnCommittedActivationApply =
            [this](uint64_t u64Index, const std::string &strCommand,
                   const RaftLog::HistoricalApplyEvidence *pEvidence) {
                return applyCommittedActivationChecked(u64Index, strCommand, pEvidence);
            };
        try {
            m_raft->start();
        } catch (const std::exception &) {
            logError("engine.activation_retained_refused",
                     {{"node_id", m_config.m_strNodeId},
                      {"phase", "raft_start"},
                      {"stage", "raft_start_exception"}});
            m_raft->stop();
            m_raft.reset();
            m_meta->close();
            m_meta.reset();
            m_store.reset();
            return false;
        }
    } else if (bLocalSnapshot) {
        // 本地快照模式无后缀/重放，不装配激活回调；实际 start() 使用真实 RestoreFn。
        try {
            m_raft->start();
        } catch (const std::exception &) {
            logError("engine.activation_local_snapshot_refused",
                     {{"node_id", m_config.m_strNodeId},
                      {"phase", "raft_start"},
                      {"stage", "raft_start_exception"}});
            m_raft->stop();
            m_raft.reset();
            m_meta->close();
            m_meta.reset();
            m_store.reset();
            return false;
        }
    } else {
        // 普通启动同样必须把 Raft 的"拒绝启动"收敛为 start() 失败：
        // - 恢复前的命令版本闸门（cv 高于本二进制、12/13 休眠版本）在恢复回调里拒绝，
        //   Raft 层按设计抛出"快照恢复失败，拒绝启动"；不接住会从 bool start() 逃逸成
        //   std::terminate（嵌入式调用方与单测都无法按启动失败处理）。
        // - 拒绝仍发生在服务任何流量之前：这里与上面两条实验路径一样只清理本函数已打开
        //   的资源并返回 false，不置 ready、不启动 RPC/ticker。
        try {
            m_raft->start();
        } catch (const std::exception &errorException) {
            logError("engine.raft_start_refused",
                     {{"node_id", m_config.m_strNodeId},
                      {"phase", "raft_start"},
                      {"error", errorException.what()}});
            m_raft->stop();
            m_raft.reset();
            m_meta->close();
            m_meta.reset();
            m_store.reset();
            return false;
        }
    }
    // 保留证明重启：start() 之后、RPC/ticker 之前，用同一已打开的内部 RaftLog 复核。
    if (bRetainedOnly) {
        std::string strStage;
        bool bPostOk = false;
        try {
            bPostOk = verifyRetainedActivationAfterStart(
                strRetainedProofBytes, strRetainedWatermarkBytes, strStage);
        } catch (const std::exception &) {
            strStage = "exception";
            bPostOk = false;
        }
        if (!bPostOk) {
            logError("engine.activation_retained_refused",
                     {{"node_id", m_config.m_strNodeId},
                      {"phase", "post_start"},
                      {"stage", strStage}});
            m_raft->stop();
            m_raft.reset();
            m_meta->close();
            m_meta.reset();
            m_store.reset();
            return false;
        }
        // 保留证明的隔离启动：核对通过后立即返回，不发布成员观测、不做键空间迁移/索引重建、
        // 不启动 RPC/ticker/scrub/指标等后台服务，也不置 ready/running 标志。Raft 自身的
        // 空闲 worker 已存在，由调用方随后 stop() 收尾。
        return true;
    }
    // P4 2B1d：实际 restore 之后、任何 Engine 服务之前做完整本地快照见证复核。
    if (bLocalSnapshot) {
        std::string strStage;
        bool bPostOk = false;
        try {
            bPostOk = verifyLocalSnapshotActivationAfterStart(
                strLocalProofBytes, strLocalWatermarkBytes, u64LocalSnapshotIndex,
                u64LocalSnapshotTerm, strStage);
        } catch (const std::exception &) {
            strStage = "exception";
            bPostOk = false;
        }
        if (!bPostOk) {
            logError("engine.activation_local_snapshot_refused",
                     {{"node_id", m_config.m_strNodeId},
                      {"phase", "post_start"},
                      {"stage", strStage}});
            m_raft->stop();
            m_raft.reset();
            m_meta->close();
            m_meta.reset();
            m_store.reset();
            return false;
        }
        // 与 2A 相同的隔离返回：不发布成员观测、不迁移、不启动 RPC/ticker/后台服务，
        // 不置 ready/running；Raft 空闲 worker 由调用方 stop()。
        return true;
    }
    // 快照恢复可能把水位提高；此时 ticker/RPC 尚未启动，同样禁止服务该状态。
    if (!bRetainedOnly && fnIncompatibleState()) {
        m_raft->stop();
        m_raft.reset();
        m_meta->close();
        m_meta.reset();
        m_store.reset();
        return false;
    }
    // 启动即发布成员配置观测值，不依赖对端 Membership 轮询。
    {
        const RaftConfState conf = m_raft->confState();
        std::vector<std::string> vConfigured = m_config.m_vClusterNodes;
        std::vector<std::string> vPersisted = conf.m_bSeeded ? conf.m_vVoters
                                                              : m_config.m_vClusterNodes;
        std::sort(vConfigured.begin(), vConfigured.end());
        std::sort(vPersisted.begin(), vPersisted.end());
        const bool bDrift = vConfigured != vPersisted;
        Metrics::instance().setGauge("sp_membership_conf_index",
                                     static_cast<int64_t>(conf.m_u64ConfIndex));
        Metrics::instance().setGauge("sp_membership_committed_conf_index",
                                     static_cast<int64_t>(conf.m_u64CommittedIndex));
        Metrics::instance().setGauge("sp_membership_drift", bDrift ? 1 : 0);
        if (bDrift && !m_bMembershipDriftLogged.exchange(true)) {
            logWarn("engine.membership_drift",
                    {{"node_id", m_config.m_strNodeId},
                     {"configured", static_cast<int64_t>(vConfigured.size())},
                     {"persisted", static_cast<int64_t>(vPersisted.size())}});
        }
    }
    // 项目记录键空间迁移：package/<id>/meta 改为 project/<id>。
    // - 时机在 Raft 恢复之后、对外服务读之前：快照恢复可能带回旧键，
    // 迁移是当前状态的确定性函数。
    // - 不经 Raft：未知 op 会被旧二进制静默吞掉，造成确定性分叉。
    // - 幂等：再跑一遍时旧键已不存在，扫描为空、零写入。
    // - 此处无并发写入：ticker 线程尚未启动，RPC 服务端尚未收请求。
    if (const auto migration = m_meta->migrateProjectKeys(false); !migration.m_bOk) {
        // 落盘失败（瞬时 EIO 或磁盘满）不阻止启动：读取路径有旧键回退，功能等价。
        // 记录错误日志，下次启动或离线 migrate-state 会重跑。
        logError("engine.keyspace_migration_failed", {{"node_id", m_config.m_strNodeId}});
    } else if (migration.m_u64Migrated > 0) {
        logInfo("engine.keyspace_migrated",
                {{"count", migration.m_u64Migrated},
                 {"projects", migration.m_vProjectIds.size()}});
        Metrics::instance().increment("sp_project_keys_migrated_total",
                                      static_cast<int64_t>(migration.m_u64Migrated));
    }
    // 二级索引的全量重建，与键空间迁移同一时机：Raft 恢复之后、对外服务读之前。
    // - 先删 pkgidx/ 与 convidx/ 旧键，再按主记录重写，幂等。
    // - 由此治愈旧快照恢复、历史漏写与回滚后的陈旧索引。
    // - 索引键纯附加、可降级，失败不阻止启动：读取路径在索引为空时回退扫 meta。
    if (const int64_t i64Indexed = m_meta->rebuildIndexes(); i64Indexed < 0) {
        logError("engine.pkgidx_rebuild_failed", {{"node_id", m_config.m_strNodeId}});
    } else if (i64Indexed > 0) {
        logInfo("engine.pkgidx_rebuilt", {{"count", static_cast<uint64_t>(i64Indexed)}});
    }
    // RPC 服务端在 Raft 就绪后启动：其处理器会回调本对象，需要 m_raft 非空。
    if (m_upRpcTransport != nullptr) {
        m_upRpcServer = std::make_unique<NodeRpcServer>(m_config, this);
        std::string strError;
        if (!m_upRpcServer->start(strError)) {
            logError("engine.node_rpc_start_failed", {{"error", strError},
                                                       {"node_id", m_config.m_strNodeId}});
            m_upRpcServer.reset();
            // 多节点模式下没有入站 RPC 就没有完整的 Raft 成员。
            // 继续启动会让该节点带半开拓扑参与选举与就绪判定，造成单向复制与不可预测的
            // 故障转移。这里 fail-closed 并释放已打开的本地资源，让上层按启动失败处理。
            if (m_raft != nullptr) {
                m_raft->stop();
                m_raft.reset();
            }
            if (m_meta != nullptr) {
                m_meta->close();
                m_meta.reset();
            }
            m_upRpcTransport.reset();
            m_pRaftTransport = nullptr;
            m_store.reset();
            return false;
        }
    }
    m_bRunning.store(true);
    if (m_components.m_bBackgroundMetrics) {
        m_threadStorageMetrics = std::thread([this] { storageMetricsLoop(); });
    }
    m_threadScrub = std::thread([this] {
        // 周期 scrub：独立于维护主循环的线程。
        // - 按 chunk_id 分页校验本地应存副本，强制完整读取，不被热校验缓存跳过。
        // - 使用独立带宽限速；修复维护只做存在性与长度检查，不被整块 SHA 阻塞。
        scrubLoop();
    });
    m_threadTicker = std::thread([this] {
        // ticker 线程 fail-stop：外层捕获 std::exception 与未知异常，尽力记录节点与故障
        // 类别后以 EXIT_FAILURE 执行 _Exit。
        // - 不继续 tick，也不在故障线程里递归 stop 或 join，避免在持锁或半销毁状态下二次故障。
        // - 系统由编排器按既有重启策略恢复；恢复后同一失败命令的 lastApplied 不推进。
        try {
            tickerLoop();
        } catch (const std::exception &errorException) {
            tickerFailStop("std::exception: " + std::string(errorException.what()));
        } catch (...) {
            tickerFailStop("unknown exception");
        }
    });
    // 导入物化独立线程：ticker 只负责 Raft tick/管理队列/outbox，长导入读不得阻塞选举。
    m_threadLineageImport = std::thread([this] {
        try {
            lineageImportLoop();
        } catch (const std::exception &errorLoop) {
            logWarn("engine.lineage_import_worker_failed",
                    {{"node_id", m_config.m_strNodeId}, {"error", errorLoop.what()}});
        } catch (...) {
            logWarn("engine.lineage_import_worker_failed",
                    {{"node_id", m_config.m_strNodeId}, {"error", "unknown"}});
        }
    });
    logInfo("engine.distributed_start",
            {{"node_id", m_config.m_strNodeId}, {"nodes", m_config.m_vClusterNodes.size()}});
    return true;
}

void DistributedEngine::tickerFailStop(const std::string &strDetail) {
    // 尽力记录节点/故障类别（日志本身也可能失败，磁盘满）；失败也必须退出。
    try {
        logError("engine.ticker_fatal",
                 {{"node_id", m_config.m_strNodeId}, {"detail", strDetail}});
        logShutdown();
    } catch (...) {
        // 记录失败不改变 fail-stop 语义：继续退出。
    }
    // 测试钩子：允许单测在进程内断言故障将导致退出，而不真的终止测试进程。
    if (m_fnTestFailStop) {
        m_fnTestFailStop(strDetail);
        return;
    }
    ::_Exit(EXIT_FAILURE);
}

void DistributedEngine::tickerLoop() {
    // 命令版本上报刷新：提交侧门控依赖 peer 上报的版本，Raft 心跳不携带该信息。
    // - 借 ticker 线程按固定间隔查一次 Membership，幂等只读 RPC，不进入提交热路径。
    // - 提交侧缓存不足时会补查一次。
    // - 非 Leader 与单节点为空操作。
    int64_t i64NextVersionRefreshMs = 0;
    // 血缘待复核兜底扫描：每 60 秒一次，仅 Leader；应对进程通知丢失。
    int64_t i64NextLineageReviewMs = 0;
    // 血缘 outbox 后台排空：每 2 秒（仅 Leader），覆盖发布之外的来源与失败重试。
    int64_t i64NextLineageOutboxMs = 0;
    auto tpPreviousTick = std::chrono::steady_clock::now();
    while (m_bRunning.load()) {
        const auto tpTickStart = std::chrono::steady_clock::now();
        const auto i64GapMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                  tpTickStart - tpPreviousTick).count();
        tpPreviousTick = tpTickStart;
        Metrics::instance().observeHistogram(
            "sp_raft_tick_interval_seconds", "", static_cast<double>(i64GapMs) / 1000.0);
        if (i64GapMs >= 250) {
            logWarn("engine.ticker_delayed",
                    {{"node_id", m_config.m_strNodeId}, {"interval_ms", i64GapMs}});
        }
        m_raft->tick();
        const auto tpTickEnd = std::chrono::steady_clock::now();
        // 队列消费：每轮 tick 尝试推进一次。
        // 内部有指数退避与就绪、pending、Leader 门控；队列为空时是常数开销。
        drainAdminQueue();
        const auto tpAdminEnd = std::chrono::steady_clock::now();
        const int64_t i64NowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                     std::chrono::steady_clock::now().time_since_epoch())
                                     .count();
        if (i64NowMs >= i64NextLineageOutboxMs) {
            i64NextLineageOutboxMs = i64NowMs + 2000;
            if (m_raft != nullptr && m_raft->isLeader()) {
                try {
                    (void)lineageOutboxSweep();
                } catch (const std::exception &errorOutbox) {
                    logWarn("engine.lineage_outbox_sweep_failed",
                            {{"node_id", m_config.m_strNodeId},
                             {"error", errorOutbox.what()}});
                }
            }
        }
        if (i64NowMs >= i64NextLineageReviewMs) {
            i64NextLineageReviewMs = i64NowMs + 60000;
            if (m_raft != nullptr && m_raft->isLeader()) {
                (void)lineageReviewSweep();
            }
        }
        if (i64NowMs >= i64NextVersionRefreshMs) {
            i64NextVersionRefreshMs = i64NowMs + kVersionRefreshIntervalMs;
            refreshPeerCommandVersions();
            // 快照能力协商，与命令版本同周期刷新，供发送侧判断全体成员是否已支持
            // format:3 分块快照。仅发送格式为 3 时才实际发 RPC。
            m_raft->refreshPeerSnapshotCapabilities();
        }
        const auto tpWorkEnd = std::chrono::steady_clock::now();
        if (tpWorkEnd - tpTickStart >= std::chrono::milliseconds(250)) {
            const auto fnMillis = [](auto duration) {
                return std::chrono::duration_cast<std::chrono::milliseconds>(duration).count();
            };
            logWarn("engine.ticker_slow_work",
                    {{"node_id", m_config.m_strNodeId},
                     {"tick_ms", fnMillis(tpTickEnd - tpTickStart)},
                     {"admin_ms", fnMillis(tpAdminEnd - tpTickEnd)},
                     {"capabilities_ms", fnMillis(tpWorkEnd - tpAdminEnd)}});
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
}

void DistributedEngine::lineageImportLoop() {
    int64_t i64NextMaintenanceMs = 0;
    while (m_bRunning.load()) {
        {
            std::unique_lock<std::mutex> lkGuard(m_mtxLineageImport);
            m_cvLineageImport.wait_for(lkGuard, std::chrono::seconds(2),
                                       [this] { return !m_bRunning.load(); });
        }
        if (!m_bRunning.load()) {
            break;
        }
        if (m_raft == nullptr || !m_raft->isLeader()) {
            continue;
        }
        // 单线程串行：本函数是该 worker 的唯一调用者，不存在重叠 sweep/物化。
        try {
            (void)lineageImportSweep();
        } catch (const std::exception &errorSweep) {
            logWarn("engine.lineage_import_sweep_failed",
                    {{"node_id", m_config.m_strNodeId}, {"error", errorSweep.what()}});
        } catch (...) {
            logWarn("engine.lineage_import_sweep_failed",
                    {{"node_id", m_config.m_strNodeId}, {"error", "unknown"}});
        }
        const int64_t i64NowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                     std::chrono::steady_clock::now().time_since_epoch())
                                     .count();
        if (i64NowMs >= i64NextMaintenanceMs) {
            i64NextMaintenanceMs = i64NowMs + 60000;
            // 退役 staging 代回收：独立于 ticker；版本门控拒绝时静默跳过。
            try {
                (void)lineageMaintenanceSweep();
            } catch (const std::exception &errorMaintenance) {
                logWarn("engine.lineage_maintenance_sweep_failed",
                        {{"node_id", m_config.m_strNodeId},
                         {"error", errorMaintenance.what()}});
            } catch (...) {
                logWarn("engine.lineage_maintenance_sweep_failed",
                        {{"node_id", m_config.m_strNodeId}, {"error", "unknown"}});
            }
        }
    }
}

void DistributedEngine::stop() {
    m_bRunning.store(false);
    m_cvLineageImport.notify_all();
    if (m_threadStorageMetrics.joinable()) {
        m_threadStorageMetrics.join();
    }
    if (m_threadTicker.joinable()) {
        m_threadTicker.join();
    }
    if (m_threadLineageImport.joinable()) {
        m_threadLineageImport.join();
    }
    if (m_threadScrub.joinable()) {
        m_threadScrub.join();
    }
    if (m_threadAssemblyRecovery.joinable()) {
        m_threadAssemblyRecovery.join();
    }
    if (m_upRpcServer != nullptr) {
        m_upRpcServer->stop();
        m_upRpcServer.reset();
    }
    if (m_raft != nullptr) {
        m_raft->stop();
    }
    if (m_meta != nullptr) {
        m_meta->close();
    }
}

bool DistributedEngine::ready(std::string &strDetail) {
    // 就绪表示元数据可线性一致地服务，前提是已有 Leader：写路径经 Leader 提交，
    // 读路径的 ReadIndex 也依赖它。
    // - 刚启动的节点先是 Follower，需 300 到 600 ms 完成选举。
    // - 此前就绪会误导负载均衡把写流量打给 candidate，表现为首个写入 503（未达多数派）。
    // - 因此这里等待 Leader 确定：自身当选，或经心跳得知 Leader。
    if (m_raft == nullptr || m_meta == nullptr) {
        strDetail = "引擎未启动";
        return false;
    }
    // 被移除的节点与纯 learner 不得对外声称就绪；投票集仍以已提交配置为准。
    if (!m_raft->isVoter()) {
        strDetail = "node_not_member";
        return false;
    }
    // 两种不可服务状态只让 readiness 失败，liveness 保持不变。
    // - 快照安装未完成：节点处于恢复中，MetaState 可能半恢复，读路径也会拒绝。
    // - apply 已因未知命令或版本不匹配 fail-stop：状态机停在故障条目前，已应用前缀仍
    // 一致，持续读安全，但写流量打到该节点永远不会推进。
    // liveness 不受影响可避免编排器反复重启一个仍在自愈或必然停在同一条日志上的节点。
    if (m_bApplyHalted.load()) {
        strDetail = "apply 已因未知命令停止";
        return false;
    }
    if (m_raft->snapshotInstallPending()) {
        strDetail = "快照安装恢复中";
        return false;
    }
    // 队列里存在已判定的失败或异常条目时必须给出可读诊断，而不是笼统的待提交。
    // 运维据此定位是哪一条、失败码是什么；离线处置需要序号与 admin_op_id。
    // 诊断在内存里已脱敏，长度有界。
    if (const auto optBlocked = adminQueueBlockedDetail(); optBlocked.has_value()) {
        strDetail = *optBlocked;
        return false;
    }
    // 队列门控：本节点队列非空表示有已受理但尚未经 Raft 生效的管理命令（吊销、禁用等）。
    // 清空之前不得对外声称就绪，保证应急吊销先生效。
    if (adminQueuePending()) {
        strDetail = "管理命令队列待提交";
        return false;
    }
    if (!m_raft->isLeader() && m_raft->leaderId().empty()) {
        strDetail = "尚未选出 Leader";
        return false;
    }
    strDetail = "ok";
    return true;
}

bool DistributedEngine::ensureFreshRead() {
    // 需要最新结果的读走 ReadIndex。
    // - Leader 自身提交索引即权威。
    // - Follower 必须先问 Leader 的已提交索引，再等本地状态机追平，
    // 否则会返回陈旧元数据，典型现象是刚写完的对象在从节点读 404。
    if (m_raft == nullptr) {
        return false;
    }
    if (m_raft->isLeader()) {
        return m_raft->readIndex();  // 当前任期多数派确认
    }
    const std::string strLeader = m_raft->leaderId();
    if (strLeader.empty() || m_upRpcTransport == nullptr) {
        // 单节点不会走到这里，自身就是 Leader。
        // 无 Leader 或未接线 RPC 时退化为本地读：单节点语义正确，多节点下由 ready() 拦截流量。
        return m_upRpcTransport == nullptr;
    }
    const auto optLeaderCommit = m_upRpcTransport->readIndex(strLeader);
    if (!optLeaderCommit.has_value()) {
        return false;
    }
    constexpr int nMaxWaitMs = 2000;
    constexpr int nStepMs = 10;
    for (int nWaited = 0; nWaited <= nMaxWaitMs; nWaited += nStepMs) {
        if (m_raft->appliedIndex() >= *optLeaderCommit) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(nStepMs));
    }
    return false;
}

std::string DistributedEngine::backendName() const { return "distributed"; }





// ============================================================================
// 数据包、版本、检索、鉴权与转换任务
// 记录以 JSON 存于 RocksDB，字段与 HTTP 契约逐一对齐，使 SDK 与 Web 不感知后端差异。
// 具体实现分布在 engine_package.cpp、engine_annotation.cpp 等按域拆分的文件里。
// ============================================================================

namespace {

// 版本记录（package_versions 的等价表示）。

// 读取 package/<id>/meta 时必须校验记录里的 package_id 等于期望值。
//
// 项目记录与数据包记录共用该键：bootstrap 用 putPackageMeta 写入
// {"project_id":...,"project_name":...}，没有 package_id 字段。
// packageFromJson 会解出空串，而项目归属校验只比对 m_strProjectId，因此能通过。
// 持写令牌的用户对自己的 project_id 建版本时，apply 用 packageToJson 覆盖该键，
// 项目名丢失、package_id 变空，会话列表里的项目名随之变空，
// bootstrap list-projects 也不再列出该项目。

}  // namespace





}  // namespace engine
}  // namespace sp
