/**
 * @file engine_repair_transfer.cpp
 * @brief 修复任务的可续传执行面：领取、进度回报与分段拉取。
 *
 * 约束：
 *   - 三个入口都要求本节点为 Leader，否则返回 nullopt，由调用方转向 Leader。
 *   - 续传起点取 claim.completed_bytes 与检查点文件长度的较小值；超过块长度则从 0 重来。
 *   - 整块 SHA-256 通过后才写目标块；进度回报失败即中止，检查点留给下次续传。
 */

#include "engine/distributed_engine.h"

#include <algorithm>
#include <cerrno>
#include <fcntl.h>
#include <unistd.h>
#include <fstream>
#include <iterator>
#include <stdexcept>

#include "common/crypto.h"
#include "common/fsutil.h"
#include "common/log.h"
#include "common/metrics.h"
#include "engine/command.h"
#include "engine/engine_internal.h"

namespace sp::engine {

// 以可续传语义领取一个修复任务。
//
// - 非 Leader、commit 失败或 apply 返回 ok=false 时返回 nullopt，调用方按转 Leader 重试。
// - 任务 id 由 chunk_id、代次与请求节点拼成，同一代的同一请求者重复领取得到同一 id。
// - 结果固定标记 m_bSupportsResume；租约到期与已传字节取自 apply 的实际记录。
std::optional<RepairClaimResult> DistributedEngine::onClaimRepairTaskResumable(
    uint32_t u32PgId, const std::string &strChunkId, uint64_t u64Generation,
    const std::string &strSourceNode, const std::string &strRequesterNodeId) {
    if (m_raft == nullptr || !m_raft->isLeader()) return std::nullopt;
    const std::string strTask = "repair/" + strChunkId + "/" + std::to_string(u64Generation) + "/" + strRequesterNodeId;
    const auto optResult = commit(dumpJson(cmd::withCommandVersion({{"op", "claim_repair_task_v2"},
        {"task_id", strTask}, {"pg_id", u32PgId}, {"chunk_id", strChunkId},
        {"generation", u64Generation}, {"source_node", strSourceNode},
        {"node_id", strRequesterNodeId}, {"now_ms", epochMsNow()}})));
    if (!optResult.has_value()) return std::nullopt;
    const Json jsResult = parseJsonStrict(*optResult);
    if (!jsResult.value("ok", false)) return std::nullopt;
    const Json jsResponse = jsResult.at("response");
    RepairClaimResult result;
    result.m_bAccepted = jsResponse.value("accepted", false);
    result.m_bSupportsResume = true;
    result.m_strTaskId = strTask;
    result.m_strSourceNode = strSourceNode;
    result.m_u64Generation = u64Generation;
    result.m_i64LeaseExpiresMs = jsResponse.value("lease_expires_ms", int64_t{0});
    result.m_u64LeaseEpoch = jsResponse.value("lease_epoch", 0ULL);
    result.m_u64CompletedBytes = jsResponse.value("completed_bytes", 0ULL);
    return result;
}

// 上报修复进度或最终结果。
//
// - 非 Leader 或 commit 失败返回 nullopt；apply 拒绝时返回 m_bRecorded=false。
// - progress_only 为 true 表示分段进度，false 表示任务的最终结果。
std::optional<RepairProgressResult> DistributedEngine::onReportRepairCheckpoint(
    const std::string &strTaskId, bool bSuccess, const std::string &strDetail,
    const std::string &strRequesterNodeId, uint64_t u64CompletedBytes,
    uint64_t u64LeaseEpoch, bool bProgressOnly) {
    if (m_raft == nullptr || !m_raft->isLeader()) return std::nullopt;
    const auto optResult = commit(dumpJson(cmd::withCommandVersion({{"op", "report_repair_task_v2"},
        {"task_id", strTaskId}, {"node_id", strRequesterNodeId}, {"success", bSuccess},
        {"detail", strDetail}, {"completed_bytes", u64CompletedBytes}, {"lease_epoch", u64LeaseEpoch},
        {"progress_only", bProgressOnly}, {"now_ms", epochMsNow()}})));
    if (!optResult.has_value()) return std::nullopt;
    const Json jsResult = parseJsonStrict(*optResult);
    RepairProgressResult result;
    if (jsResult.value("ok", false)) result.m_bRecorded = jsResult.at("response").value("recorded", false);
    return result;
}

// 从源节点分段拉取一块并写回本地，支持断点续传。
//
// - 租约不支持续传或 lease_epoch 为 0 时直接返回 false：旧协议没有检查点语义。
// - 检查点路径为 <root>/repair-checkpoints/<sha256(task_id)>/checkpoint.part。
// - 段大小 1 MiB；配置了带宽上限时取 min(1 MiB, 上限/4)，下限 1 字节。
// - 每段落盘后 fsync 并回报进度；回报失败立即返回 false，检查点保留给下次续传。
// - 整块摘要不符即把偏移归 0 并抛出；目标块只在摘要通过后写入。
// - 写入目标块失败或最终回报失败返回 false，由调用方按租约重试。
bool DistributedEngine::executeRepairTransfer(const RepairClaimResult &claim, const ChunkRecord &chunk,
                                             const std::string &strLeader) {
    if (!claim.m_bSupportsResume || claim.m_u64LeaseEpoch == 0) return false;
    const auto report = [&](uint64_t u64Offset, bool bDone, bool bSuccess) {
        const auto optReport = strLeader == m_config.m_strNodeId
            ? onReportRepairCheckpoint(claim.m_strTaskId, bSuccess, "repair_transfer", m_config.m_strNodeId,
                                       u64Offset, claim.m_u64LeaseEpoch, !bDone)
            : m_upRpcTransport->reportRepairProgress(strLeader, claim.m_strTaskId, bSuccess, "repair_transfer",
                                       u64Offset, claim.m_u64LeaseEpoch, !bDone);
        return optReport.has_value() && optReport->m_bRecorded;
    };
    uint64_t u64Offset = 0;
    try {
        const auto pathDir = m_config.m_pathRoot / "repair-checkpoints" / sha256Hex(claim.m_strTaskId);
        ensureDir(pathDir);
        const auto pathPart = pathDir / "checkpoint.part";
        // 同时为续传暂存和最终重写预留空间；异常、取消和停机均释放内存预约。
        auto reserve = m_store->reserveForWrite(chunk.m_u64Length * 2);
        struct RepairFd {
            int m_hFd;
            ~RepairFd() { if (m_hFd >= 0) ::close(m_hFd); }
        } fd{::open(pathPart.c_str(), O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600)};
        if (fd.m_hFd < 0) throw std::runtime_error("无法打开修复检查点");
        const auto nLength = ::lseek(fd.m_hFd, 0, SEEK_END);
        if (nLength < 0) throw std::runtime_error("无法读取修复检查点大小");
        u64Offset = std::min<uint64_t>(claim.m_u64CompletedBytes, static_cast<uint64_t>(nLength));
        if (u64Offset > chunk.m_u64Length) u64Offset = 0;
        if (::ftruncate(fd.m_hFd, static_cast<off_t>(u64Offset)) != 0 ||
            ::lseek(fd.m_hFd, static_cast<off_t>(u64Offset), SEEK_SET) < 0) throw std::runtime_error("修复检查点定位失败");
        fsyncDir(pathDir);
        constexpr uint64_t kRepairSegmentBytes = 1ULL << 20;
        while (u64Offset < chunk.m_u64Length && m_bRunning.load()) {
            const uint64_t u64Rate = m_config.m_u64RepairBandwidthBytesPerSec;
            const uint64_t u64Segment = u64Rate == 0 ? kRepairSegmentBytes
                : std::max<uint64_t>(1, std::min(kRepairSegmentBytes, u64Rate / 4));
            const uint64_t u64Length = std::min(u64Segment, chunk.m_u64Length - u64Offset);
            if (m_upRepairLimiter != nullptr) m_upRepairLimiter->take(u64Length);
            const auto optData = m_upRpcTransport->readChunk(claim.m_strSourceNode, chunk.m_strChunkId, u64Offset, u64Length);
            if (!optData.has_value() || optData->size() != u64Length) throw std::runtime_error("修复分段读取失败");
            size_t nWritten = 0;
            while (nWritten < optData->size()) {
                const ssize_t nCount = ::write(fd.m_hFd, optData->data() + nWritten, optData->size() - nWritten);
                if (nCount < 0 && errno == EINTR) continue;
                if (nCount <= 0) throw std::runtime_error("修复分段落盘失败");
                nWritten += static_cast<size_t>(nCount);
            }
            if (::fsync(fd.m_hFd) != 0) throw std::runtime_error("修复分段同步失败");
            u64Offset += u64Length;
            if (!report(u64Offset, false, false)) return false;
        }
        if (u64Offset != chunk.m_u64Length) return false;
        std::ifstream inData(pathPart, std::ios::binary);
        const std::string strData{std::istreambuf_iterator<char>(inData), std::istreambuf_iterator<char>()};
        if (strData.size() != chunk.m_u64Length || sha256Hex(strData) != chunk.m_strSha256) {
            u64Offset = 0;
            throw std::runtime_error("修复整块摘要不符");
        }
        if (!m_store->overwriteChunk(chunk.m_strChunkId, chunk.m_strChunkId, strData.data(), strData.size(),
                                      chunk.m_u64Generation).m_bOk) throw std::runtime_error("修复块持久化失败");
        if (!report(u64Offset, true, true)) return false;
        removeFileChecked(pathPart);
        fsyncDir(pathDir);
        return true;
    } catch (const std::exception &errorRepair) {
        logWarn("engine.repair_transfer_failed", {{"task_id", claim.m_strTaskId}, {"error", errorRepair.what()}});
        try { (void)report(u64Offset, true, false); }
        catch (const std::exception &) { /* 回报失败保留检查点，由租约到期后重领。 */ }
        return false;
    }
}
}  // namespace sp::engine
