/**
 * @file blobstore.cpp
 * @brief Blob 与上传临时目录的路径布局、容量预约与残留清理。
 *
 * 约束：
 *   - tmp 与 blobs 必须位于同一文件系统，否则 rename 不原子；prepareRoot 直接拒绝。
 *   - 写入前先向共享 WriteBudget 预约空间，同盘 ChunkStore 的预约一起扣减。
 *   - 路径只由 blobId/uploadId 拼出，id 先过 validateId，不接受调用方给的路径。
 *   - 清理失败只记日志并返回 false，不影响 Blob 正确性。
 */

#include "common/blobstore.h"

#include <sys/stat.h>
#include <unistd.h>

#include <stdexcept>

#include "common/error.h"
#include "common/fsutil.h"
#include "common/log.h"
#include "common/metrics.h"
#include "common/pathcheck.h"
#include "common/writebudget.h"

namespace sp {

BlobStore::BlobStore(Config config)
    : m_config(std::move(config)),
      m_spWriteBudget(WriteBudget::sharedForPath(m_config.m_pathRoot)) {}

// 按 id 前 2 位分桶返回 Blob 路径；id 必须是 32 位小写十六进制。
fs::path BlobStore::blobPath(const std::string &strBlobId) const {
    validateId(strBlobId);
    return m_config.m_pathRoot / "blobs" / strBlobId.substr(0, 2) / strBlobId;
}

fs::path BlobStore::uploadDir(const std::string &strUploadId) const {
    validateId(strUploadId);
    return m_config.m_pathRoot / "tmp" / strUploadId;
}

fs::path BlobStore::partPath(const std::string &strUploadId, int nPartNumber) const {
    return uploadDir(strUploadId) / (std::to_string(nPartNumber) + ".part");
}

fs::path BlobStore::assembledPath(const std::string &strUploadId) const {
    return uploadDir(strUploadId) / "assembled.tmp";
}

fs::path BlobStore::quarantineDir() const { return m_config.m_pathRoot / "quarantine"; }

fs::path BlobStore::httpTempDir() const { return m_config.m_pathRoot / "http"; }

fs::path BlobStore::instanceLockPath() const { return m_config.m_pathRoot / "instance.lock"; }

// 创建数据目录骨架，并校验 tmp 与 blobs 位于同一文件系统。
void BlobStore::prepareRoot() {
    ensureDir(m_config.m_pathRoot);
    ensureDir(m_config.m_pathRoot / "tmp");
    ensureDir(m_config.m_pathRoot / "blobs");
    ensureDir(httpTempDir());
    ensureDir(quarantineDir());

    struct stat resTmp {};
    struct stat resBlobs {};
    if (::stat((m_config.m_pathRoot / "tmp").c_str(), &resTmp) != 0 ||
        ::stat((m_config.m_pathRoot / "blobs").c_str(), &resBlobs) != 0) {
        throw std::runtime_error("数据目录不可访问: " + m_config.m_pathRoot.string());
    }
    if (resTmp.st_dev != resBlobs.st_dev) {
        throw std::runtime_error("tmp 与 blobs 必须位于同一文件系统，否则无法原子 rename");
    }
}

// 返回可用量与总容量的比值；容量读不到时返回 0。
double BlobStore::freeRatio() const {
    const SpaceInfo infoSpace = spaceInfo(m_config.m_pathRoot);
    if (infoSpace.m_u64Capacity == 0) {
        return 0.0;
    }
    return static_cast<double>(infoSpace.m_u64Available) /
           static_cast<double>(infoSpace.m_u64Capacity);
}

// 计入在途预约后校验剩余空间，不足即抛 insufficientStorage。
//
// - 可用比例低于告警阈值时写一条 storage.low_space，失败不阻断写入。
void BlobStore::checkSpace(uint64_t u64Bytes) const {
    const SpaceInfo infoSpace = spaceInfo(m_config.m_pathRoot);
    if (infoSpace.m_u64Capacity != 0) {
        const double dRatio = static_cast<double>(infoSpace.m_u64Available) /
                              static_cast<double>(infoSpace.m_u64Capacity);
        Metrics::instance().setGaugeDouble("sp_disk_available_ratio", dRatio);
        if (dRatio < m_config.m_dWarnFreeRatio) {
            logWarn("storage.low_space", {{"free_ratio", dRatio},
                                          {"warn_ratio", m_config.m_dWarnFreeRatio}});
        }
    }
    // 计入在途写入预约：这些字节的磁盘占用已经确定，只是尚未落盘。预算按文件系统
    // 共享（§4.3），同一块盘上 ChunkStore 的预约也在这里一起扣减。
    assertFreeCapacity(infoSpace, u64Bytes + m_spWriteBudget->reservedBytes(),
                       m_config.m_dMinFreeRatio);
}

// 登记一笔写入预约，返回在析构或 release 时归还的句柄。
//
// - 空间校验与预约登记在同一把预算锁内完成，并发预约无法同时通过检查。
BlobStore::WriteReserve BlobStore::reserveForWrite(uint64_t u64Bytes) {
    // 检查与计入必须原子：分成两步时，两个并发预留会同时看到足够空间。
    const SpaceInfo infoSpace = spaceInfo(m_config.m_pathRoot);
    if (infoSpace.m_u64Capacity != 0) {
        const double dRatio = static_cast<double>(infoSpace.m_u64Available) /
                              static_cast<double>(infoSpace.m_u64Capacity);
        Metrics::instance().setGaugeDouble("sp_disk_available_ratio", dRatio);
        if (dRatio < m_config.m_dWarnFreeRatio) {
            logWarn("storage.low_space", {{"free_ratio", dRatio},
                                          {"warn_ratio", m_config.m_dWarnFreeRatio}});
        }
    }
    m_spWriteBudget->reserve(m_config.m_pathRoot, u64Bytes, m_config.m_dMinFreeRatio);
    return WriteReserve(this, u64Bytes);
}

BlobStore::WriteReserve::WriteReserve(BlobStore *pStore, uint64_t u64Bytes)
    : m_pStore(pStore), m_u64Bytes(u64Bytes) {}

BlobStore::WriteReserve::WriteReserve(WriteReserve &&other) noexcept
    : m_pStore(other.m_pStore), m_u64Bytes(other.m_u64Bytes) {
    other.m_pStore = nullptr;
    other.m_u64Bytes = 0;
}

BlobStore::WriteReserve &BlobStore::WriteReserve::operator=(WriteReserve &&other) noexcept {
    if (this != &other) {
        release();
        m_pStore = other.m_pStore;
        m_u64Bytes = other.m_u64Bytes;
        other.m_pStore = nullptr;
        other.m_u64Bytes = 0;
    }
    return *this;
}

void BlobStore::WriteReserve::release() noexcept {
    if (m_pStore != nullptr) {
        m_pStore->m_spWriteBudget->release(m_u64Bytes);
        m_pStore = nullptr;
        m_u64Bytes = 0;
    }
}

BlobStore::WriteReserve::~WriteReserve() { release(); }

// 删除上传临时目录，忽略失败。
//
// - 用于调用方不关心删除成败的场景（如 complete 之后的尽力清理）。
void BlobStore::removeUploadDir(const std::string &strUploadId) {
    (void)tryRemoveUploadDir(strUploadId);
}

// 删除上传临时目录并复核结果，成功返回 true。
//
// - remove_all 对不存在的路径不报错，因此仍要复核目录是否真的消失，
//   部分删除（如权限受限的子项）不能被当成成功。
bool BlobStore::tryRemoveUploadDir(const std::string &strUploadId) {
    std::error_code resEc;
    const fs::path pathDir = uploadDir(strUploadId);
    fs::remove_all(pathDir, resEc);
    if (resEc) {
        // 清理失败只影响空间，不影响 Blob 正确性；但必须让调用方知道，
        // 否则会被永久标记为已清理而不再重试，磁盘占用持续累积。
        logWarn("storage.cleanup_failed",
                {{"upload_id", strUploadId}, {"error", resEc.message()}});
        return false;
    }
    // remove_all 对不存在的路径不报错，因此再确认一次删除结果，
    // 避免部分失败（例如权限受限的子项）被当成清理完成。
    std::error_code resCheckEc;
    const bool bGone = !fs::exists(pathDir, resCheckEc);
    if (resCheckEc) {
        logWarn("storage.cleanup_failed",
                {{"upload_id", strUploadId}, {"error", resCheckEc.message()}});
        return false;
    }
    if (!bGone) {
        logWarn("storage.cleanup_incomplete", {{"upload_id", strUploadId}});
    }
    return bGone;
}

// 统计临时数据总量（字节），含 HTTP 请求体溢写目录。
//
// - 两处都只算普通文件的逻辑字节数。
// - 任一路径采集失败即抛异常，不返回部分总量。
uint64_t BlobStore::tmpBytes() const {
    return directoryBytesStrict(m_config.m_pathRoot / "tmp") +
           directoryBytesStrict(httpTempDir());
}

// 检查数据目录可写；strDetail 输出 "ok" 或失败原因。
bool BlobStore::checkReady(std::string &strDetail) const {
    if (::access(m_config.m_pathRoot.c_str(), W_OK) != 0) {
        strDetail = "数据目录不可写";
        return false;
    }
    strDetail = "ok";
    return true;
}

// 启动时删除 HTTP 请求体溢写目录的残留文件。
//
// - 只处理 isHttpSpillFileName 认定的名字，其它文件一律不动。
// - 只删普通文件；用 symlink_status 判断自身类型，不跟随符号链接。
// - 删除失败时记录并结束本次清理，剩余文件留到下次启动。
void BlobStore::cleanupHttpOrphans() const {
    const fs::path pathHttpDir = httpTempDir();
    std::error_code resExistsEc;
    if (!fs::exists(pathHttpDir, resExistsEc)) {
        return;  // 目录不存在：无残留，正常继续启动。
    }
    if (resExistsEc) {
        logWarn("storage.http_orphan_scan_failed",
                {{"error", resExistsEc.message()}, {"dir", pathHttpDir.string()}});
        return;
    }
    std::error_code resIterEc;
    fs::directory_iterator iterDir(pathHttpDir, fs::directory_options::skip_permission_denied,
                                   resIterEc);
    if (resIterEc) {
        logWarn("storage.http_orphan_scan_failed",
                {{"error", resIterEc.message()}, {"dir", pathHttpDir.string()}});
        return;
    }
    for (const fs::directory_entry &entry : iterDir) {
        const std::string strName = entry.path().filename().string();
        if (!isHttpSpillFileName(strName)) {
            continue;  // 只处理自己管理的严格命名；其它类型文件一律不动。
        }
        // 不跟随符号链接：只删普通文件（symlink_status 检查自身类型）。
        std::error_code resTypeEc;
        const fs::file_status statusType = entry.symlink_status(resTypeEc);
        if (resTypeEc) {
            logWarn("storage.http_orphan_scan_failed",
                    {{"error", resTypeEc.message()}, {"path", entry.path().string()}});
            return;
        }
        if (!fs::is_regular_file(statusType)) {
            continue;
        }
        std::error_code resRemoveEc;
        fs::remove(entry.path(), resRemoveEc);
        if (resRemoveEc) {
            // 删除失败：记录后结束本次清理，启动仍可继续。
            logWarn("storage.http_orphan_cleanup_failed",
                    {{"error", resRemoveEc.message()}, {"path", entry.path().string()}});
            return;
        }
        logInfo("storage.http_orphan_removed", {{"path", entry.path().string()}});
    }
}

BlobStore::ReadGuard::ReadGuard(BlobStore *pStore, std::string strBlobId)
    : m_pStore(pStore), m_strBlobId(std::move(strBlobId)) {}

BlobStore::ReadGuard::ReadGuard(ReadGuard &&other) noexcept
    : m_pStore(other.m_pStore), m_strBlobId(std::move(other.m_strBlobId)) {
    other.m_pStore = nullptr;
}

BlobStore::ReadGuard &BlobStore::ReadGuard::operator=(ReadGuard &&other) noexcept {
    if (this != &other) {
        if (m_pStore != nullptr) {
            std::lock_guard<std::mutex> lkProtect(m_pStore->m_mtxProtect);
            const auto iterEntry = m_pStore->m_mapProtected.find(m_strBlobId);
            if (iterEntry != m_pStore->m_mapProtected.end() && --iterEntry->second <= 0) {
                m_pStore->m_mapProtected.erase(iterEntry);
            }
        }
        m_pStore = other.m_pStore;
        m_strBlobId = std::move(other.m_strBlobId);
        other.m_pStore = nullptr;
    }
    return *this;
}

BlobStore::ReadGuard::~ReadGuard() {
    if (m_pStore == nullptr) {
        return;
    }
    std::lock_guard<std::mutex> lkProtect(m_pStore->m_mtxProtect);
    const auto iterEntry = m_pStore->m_mapProtected.find(m_strBlobId);
    if (iterEntry != m_pStore->m_mapProtected.end() && --iterEntry->second <= 0) {
        m_pStore->m_mapProtected.erase(iterEntry);
    }
}

// 登记一次读取保护，句柄存活期间该 Blob 不得被回收。
//
// - 计数在 m_mtxProtect 下增减，减到 0 即从表里删除。
// - 回收方只处理 isProtected 为 false 的 Blob。
BlobStore::ReadGuard BlobStore::protect(const std::string &strBlobId) {
    {
        std::lock_guard<std::mutex> lkProtect(m_mtxProtect);
        ++m_mapProtected[strBlobId];
    }
    return ReadGuard(this, strBlobId);
}

// 报告该 Blob 当前是否有读取保护。
bool BlobStore::isProtected(const std::string &strBlobId) const {
    std::lock_guard<std::mutex> lkProtect(m_mtxProtect);
    return m_mapProtected.contains(strBlobId);
}

}  // namespace sp
