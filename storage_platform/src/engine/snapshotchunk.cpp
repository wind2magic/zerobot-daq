/**
 * @file snapshotchunk.cpp
 * @brief 分块快照接收：单会话串行落盘、增量 SHA-256 与安装前头部复核。
 *
 * 约束：
 *   - 同一时刻只允许一个在途会话；offset 0 无条件开启新会话，会话代次加一。
 *   - 后续块的 leader / 任期 / 快照索引 / 快照任期 / 总长 / 摘要 / 配置必须与会话一致，
 *     不一致只拒绝本块，不替换会话，避免乱序或串号的块混入。
 *   - 空转超过 kSnapshotChunkIdleTimeoutMs 丢弃会话，Leader 下一轮从 offset 0 重发。
 *   - 仅 done 块且在总长、total_sha256、头部索引与任期全部吻合时才置安装就绪。
 */

#include "engine/snapshotchunk.h"

#include <cerrno>
#include <chrono>
#include <sys/stat.h>
#include <system_error>
#include <utility>

#include "common/crypto.h"
#include "common/fsutil.h"
#include "common/log.h"
#include "engine/snapshotfile.h"

namespace sp {
namespace engine {
namespace {

// 最终不可变文件名：边界（索引、任期）加摘要前 16 位十六进制。
//
// - 与 stageSnapshotFileBytes的命名规则一致，同内容重发落到同一路径，天然幂等。
std::string snapshotChunkFileName(uint64_t u64Index, uint64_t u64Term,
                                  const std::string &strSha256) {
    return "snapshot-" + std::to_string(u64Index) + "-" + std::to_string(u64Term) + "-" +
           strSha256.substr(0, 16) + ".sp3";
}

}  // namespace

fs::path snapshotIncomingDirForRoot(const fs::path &pathRoot) {
    return snapshotDirForRoot(pathRoot) / "incoming";
}

SnapshotChunkReceiver::SnapshotChunkReceiver(fs::path pathRoot) : m_pathRoot(std::move(pathRoot)) {}

int64_t SnapshotChunkReceiver::nowMs() const {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

bool SnapshotChunkReceiver::hasSessionForTest() const {
    std::lock_guard<std::mutex> lkGuard(m_mtx);
    return m_bActive;
}

void SnapshotChunkReceiver::closeSessionLocked() {
    if (m_upTemp != nullptr) {
        m_upTemp->discard();
        m_upTemp.reset();
    }
    m_upHasher.reset();
    m_bActive = false;
    m_strLeaderId.clear();
    m_u64Term = 0;
    m_u64SnapshotIndex = 0;
    m_u64SnapshotTerm = 0;
    m_u64TotalSize = 0;
    m_strTotalSha256.clear();
    m_i64LastActivityMs = 0;
    m_u64ReceivedBytes.store(0);
}

void SnapshotChunkReceiver::reset() {
    std::lock_guard<std::mutex> lkGuard(m_mtx);
    closeSessionLocked();
}

uint64_t SnapshotChunkReceiver::sessionEpoch() const {
    std::lock_guard<std::mutex> lkGuard(m_mtx);
    return m_u64SessionEpoch;
}

void SnapshotChunkReceiver::setReceiveBeforeWriteHookForTest(std::function<void()> fnHook) {
    std::lock_guard<std::mutex> lkGuard(m_mtx);
    m_fnBeforeWriteHook = std::move(fnHook);
}

uint64_t SnapshotChunkReceiver::cleanupResidual(const fs::path &pathRoot) {
    // - 启动清理：incoming 目录中的文件从不被安装标记引用，整目录可直接删除。
    // - 崩溃或中断留下的半份接收文件由此清除，下一次传输从 offset 0 重收。
    const fs::path pathIncoming = snapshotIncomingDirForRoot(pathRoot);
    std::error_code resEc;
    if (!fs::is_directory(pathIncoming, resEc)) {
        return 0;
    }
    uint64_t u64Removed = 0;
    for (const auto &entry : fs::directory_iterator(pathIncoming, resEc)) {
        if (resEc) {
            break;
        }
        std::error_code resRemoveEc;
        if (fs::remove(entry.path(), resRemoveEc) && !resRemoveEc) {
            ++u64Removed;
        }
    }
    if (u64Removed > 0) {
        logInfo("engine.snapshot_chunk_residual_removed", {{"count", u64Removed}});
    }
    return u64Removed;
}

SnapshotChunkOutcome SnapshotChunkReceiver::receive(const SnapshotChunkMessage &msg) {
    // 默认/生产路径：既有命名与行为逐字节不变。
    return receiveImpl(msg, /*bUniqueFinalPath=*/false);
}

SnapshotChunkOutcome SnapshotChunkReceiver::receiveFenced(const SnapshotChunkMessage &msg) {
    // 仅私有栅栏：done 块发布到每次完成收据独立的 .sp3 路径。
    return receiveImpl(msg, /*bUniqueFinalPath=*/true);
}

SnapshotChunkOutcome SnapshotChunkReceiver::receiveImpl(const SnapshotChunkMessage &msg,
                                                        bool bUniqueFinalPath) {
    SnapshotChunkOutcome outcome;
    // 先校验形状与资源上限，不信任对端配置。
    //
    // - format 固定为 3；总长须落在 [kSnapshotHeaderBytes + kSnapshotTrailerBytes,
    // kSnapshotMaxFileBytes] 内。
    // - total_sha256 为 64 位小写十六进制；单块不超过 kSnapshotChunkBytesMax。
    // - 任一条件不满足即拒绝本次，Leader 从 offset 0 重发。
    if (msg.m_u32Format != static_cast<uint32_t>(kSnapshotFormat)) {
        outcome.m_strError = "分块快照 format 非 3";
        return outcome;
    }
    if (msg.m_strLeaderId.empty() || msg.m_u64SnapshotIndex == 0) {
        outcome.m_strError = "分块快照身份字段缺失";
        return outcome;
    }
    if (msg.m_u64TotalSize == 0 || msg.m_u64TotalSize > kSnapshotMaxFileBytes ||
        msg.m_u64TotalSize < kSnapshotHeaderBytes + kSnapshotTrailerBytes) {
        outcome.m_strError = "分块快照总长非法";
        return outcome;
    }
    if (!isHexSha256(msg.m_strTotalSha256)) {
        outcome.m_strError = "分块快照 total_sha256 非法";
        return outcome;
    }
    if (msg.m_strChunkData.size() > kSnapshotChunkBytesMax) {
        outcome.m_strError = "分块快照单块超上限";
        return outcome;
    }
    if (msg.m_u64Offset > msg.m_u64TotalSize ||
        msg.m_strChunkData.size() > msg.m_u64TotalSize - msg.m_u64Offset) {
        outcome.m_strError = "分块快照块越过声明总长";
        return outcome;
    }

    std::lock_guard<std::mutex> lkGuard(m_mtx);
    const int64_t i64Now = nowMs();
    if (msg.m_u64Offset == 0) {
        // - offset 0 无条件新建会话：替换旧会话，保证同一时刻只有一个在途会话。
        closeSessionLocked();
        ++m_u64SessionEpoch;  // 会话代次单调递增，替换会话也递增（§6.1）
        outcome.m_bSessionStarted = true;
        m_bActive = true;
        m_strLeaderId = msg.m_strLeaderId;
        m_u64Term = msg.m_u64Term;
        m_u64SnapshotIndex = msg.m_u64SnapshotIndex;
        m_u64SnapshotTerm = msg.m_u64SnapshotTerm;
        m_u64TotalSize = msg.m_u64TotalSize;
        m_strTotalSha256 = msg.m_strTotalSha256;
        m_strConfJson = msg.m_strConfJson;
        m_i64LastActivityMs = i64Now;
        try {
            m_upTemp = std::make_unique<sp::TempFile>(snapshotIncomingDirForRoot(m_pathRoot),
                                                      ".part");
        } catch (const std::exception &ex) {
            closeSessionLocked();
            outcome.m_strError = std::string("创建接收临时文件失败: ") + ex.what();
            return outcome;
        }
        m_upHasher = std::make_unique<sp::Sha256>();
    } else {
        // - 后续块必须有在途会话，且身份七项全部不变：leader、任期、快照索引、
        // 快照任期、总长、摘要、配置。
        // - 身份不符只拒绝本块，不替换会话，避免乱序或串号的块污染在途数据。
        if (!m_bActive) {
            outcome.m_strError = "无在途接收会话";
            return outcome;
        }
        if (msg.m_strLeaderId != m_strLeaderId || msg.m_u64Term != m_u64Term ||
            msg.m_u64SnapshotIndex != m_u64SnapshotIndex ||
            msg.m_u64SnapshotTerm != m_u64SnapshotTerm ||
            msg.m_u64TotalSize != m_u64TotalSize ||
            msg.m_strTotalSha256 != m_strTotalSha256 ||
            msg.m_strConfJson != m_strConfJson) {
            outcome.m_strError = "分块快照会话身份不符";
            return outcome;
        }
        if (i64Now - m_i64LastActivityMs > kSnapshotChunkIdleTimeoutMs) {
            closeSessionLocked();  // 空转超时：丢弃半份文件，Leader 下一轮从 offset 0 重发
            outcome.m_strError = "分块快照会话超时";
            return outcome;
        }
        if (msg.m_u64Offset != m_u64ReceivedBytes.load()) {
            outcome.m_strError = "分块快照 offset 不连续";
            return outcome;
        }
    }

    // - 本块落盘并累计增量 SHA-256；写入失败丢弃会话，不保留半份状态。
    if (m_fnBeforeWriteHook) {
        auto fnHook = std::move(m_fnBeforeWriteHook);
        m_fnBeforeWriteHook = nullptr;
        fnHook();  // 测试缝：在锁外写盘窗口内制造换任场景（§6.1）
    }
    try {
        m_upTemp->writeAll(msg.m_strChunkData);
    } catch (const std::exception &ex) {
        closeSessionLocked();
        outcome.m_strError = std::string("写入接收文件失败: ") + ex.what();
        return outcome;
    }
    m_upHasher->update(msg.m_strChunkData);
    m_u64ReceivedBytes.store(msg.m_u64Offset + msg.m_strChunkData.size());
    m_i64LastActivityMs = i64Now;

    if (!msg.m_bDone) {
        // - 中途块的 success 只表示本块接收成功，未提交，也不跨重启持久化。
        outcome.m_bAccepted = true;
        return outcome;
    }

    // - done 块：累计总长与 total_sha256 必须与声明一致，否则丢弃会话。
    if (m_u64ReceivedBytes.load() != m_u64TotalSize) {
        closeSessionLocked();
        outcome.m_strError = "分块快照总长度不符";
        return outcome;
    }
    const std::string strActual = m_upHasher->hex();
    if (strActual != m_strTotalSha256) {
        closeSessionLocked();
        outcome.m_strError = "分块快照 total_sha256 不符";
        return outcome;
    }
    // - 头部边界复核：临时文件的快照索引与任期必须与会话一致，否则按 fail-closed 丢弃。
    SnapshotFileHeader header;
    std::string strHeaderError;
    const fs::path pathTemp = m_upTemp->path();
    if (!readSnapshotFileHeaderFromPath(pathTemp.string(), &header, &strHeaderError)) {
        closeSessionLocked();
        outcome.m_strError = "分块快照头部非法: " + strHeaderError;
        return outcome;
    }
    if (header.m_u64SnapshotIndex != m_u64SnapshotIndex ||
        header.m_u64SnapshotTerm != m_u64SnapshotTerm) {
        closeSessionLocked();
        outcome.m_strError = "分块快照头部边界与请求不一致";
        return outcome;
    }
    // - TempFile::commit 一次完成三步：fsync 临时文件、原子改名、fsync 目标目录。
    fs::path pathFinal;
    if (bUniqueFinalPath) {
        // 每次完成收据使用自己的随机 basename + 模式前缀，发布到 snapshots/ 下的 .sp3；
        // 与 legacy snapshot-/stage/export 命名区分，且另一接收会话不会复用该名字。
        const std::string strTempStem = m_upTemp->path().stem().string();
        if (strTempStem.empty()) {
            closeSessionLocked();
            outcome.m_strError = "分块快照临时文件名为空";
            return outcome;
        }
        pathFinal = snapshotDirForRoot(m_pathRoot) /
                    ("activation-chunk-" + strTempStem + ".sp3");
        // 单把接收器锁内显式拒绝已存在目标（含符号链接）；外部写者不在本 slice 的保证内。
        struct stat resStat {};
        if (::lstat(pathFinal.c_str(), &resStat) == 0) {
            closeSessionLocked();
            outcome.m_strError = "分块快照最终路径已存在，拒绝替换";
            return outcome;
        }
        if (errno != ENOENT) {
            const int nErrno = errno;
            closeSessionLocked();
            outcome.m_strError = "分块快照最终路径检查失败 errno=" + std::to_string(nErrno);
            return outcome;
        }
    } else {
        pathFinal = snapshotDirForRoot(m_pathRoot) / snapshotChunkFileName(
                                                         m_u64SnapshotIndex,
                                                         m_u64SnapshotTerm, m_strTotalSha256);
    }
    SnapshotFileDescriptor desc;
    desc.m_strPath = pathFinal.string();
    desc.m_u64Bytes = m_u64TotalSize;
    desc.m_strSha256 = m_strTotalSha256;
    desc.m_u64Index = m_u64SnapshotIndex;
    desc.m_u64Term = m_u64SnapshotTerm;
    desc.m_u64CommitIndex = header.m_u64CommitIndex;
    desc.m_strConfJson = m_strConfJson;
    try {
        m_upTemp->commit(pathFinal);
    } catch (const std::exception &ex) {
        // 唯一栅栏路径在 rename 后/目录 fsync 失败时可能残留；它不是任何描述的接管对象，
        // 尽力删除自己的唯一文件（默认路径保持既有行为不变）。
        if (bUniqueFinalPath) {
            std::error_code resRemoveEc;
            fs::remove(pathFinal, resRemoveEc);
        }
        closeSessionLocked();
        outcome.m_strError = std::string("分块快照落盘失败: ") + ex.what();
        return outcome;
    }
    closeSessionLocked();
    outcome.m_bAccepted = true;
    outcome.m_bInstallReady = true;
    outcome.m_desc = std::move(desc);
    return outcome;
}

}  // namespace engine
}  // namespace sp
